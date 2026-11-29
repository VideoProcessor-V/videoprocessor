// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// CF-2 B1 (refs/123 v2 N1.2): THE hybrid blend law, written once for both placements (B1: the end placement in
// scaling/output/AdaptiveDownscale's upscale form; B2: scaling/route_4k). Header-only, C++14, no libplacebo.
//
//   out = sharp + (1 - w) (alias_safe - sharp)            on luma; the sharp branch's chroma stays
//   w   = clamp(w_base x b x eg, 0, 1) x m
//   eg  = 1 - (1 - e)(1 - g)                               the edge-grain term
//
//   sharp       separable Lanczos (N1.2): at the end placement libplacebo's main scaler via the VP-V override of `upscaler`
//               (upscale_sharp); at the entrance a ScalerPass of the same kernel
//   alias_safe  a soft, non-ringing ScalerPass (upscale_safe: Catmull-Rom, Mitchell or hermite)
//   w_base      the setting (adaptive_upscale_w_base)
//   b           the bitrate term (AdaptiveDownscale::BitrateScale of the shared quality reading; 1 when clean)
//   e           the edge ramp (edge_lo .. edge_hi) of kEdgeMap at the output pixel's source position
//   g           the grain term (kP10gGrainLevel through the grain ramp; grain_floor when not published)
//   m           the motion term (MotionTerm); motion_floor when the vectors are absent or invalid (N1.4: the alias-safe lean)
//
// Polarity (audit 2026-11-28 H4; brief s1 "where it leans sharp: still detail and clean edges; where it leans safe: fast
// motion, grain and coded noise"): the upscale's edge term LIFTS the grain lean on edges (eg = 1 on a clean edge, = g off
// edges), so an edge leans SHARP. It never lifts the motion lean (shimmer on pans sits on edges) nor the bitrate lean
// (coded noise rings on edges too). The v1 law inherited the DOWNSCALE's polarity (edge_term = 1 - e: hard edges lean
// faithful), which drew every strong edge with the soft branch once B1 made that branch truly soft. The downscale form keeps
// its own law (w = w_base (1 - e) g, SSIM weight off edges) in AdaptiveDownscale.cpp: a different blend direction.
//
// The motion term multiplies AFTER the clamp (motion on / off never moves an in-range weight). No clamp of the output: codes
// below black and above white (BTB / WTW) pass exactly as the branches give them. WeightGlsl() is the same law for the
// shaders; the CPU functions below are its mirror (tests, the M1 harness model).
//
// Grain domain (audit H1): kP10gGrainLevel's N_b is measured in SOURCE codes. The grain ramp (grain_lo .. grain_hi) is defined
// in 8-bit codes of the 2.2 reference domain the measure thresholds were tuned in (MeasureDomain.h). The grain-domain slope is
// the factor from one source code to one reference code at the pixel's level (CPU AdaptiveDownscale::GrainDomainSlope, GLSL
// below): 1 when the hooked picture is in source codes, the source transfer's own slope otherwise. Converted, never refused.

#include <VP-V/core/Ramp.h>   // RampMath::Clamp01: the shared clamp (U25)

#include <algorithm>
#include <cmath>

namespace HybridBlend
{
	struct Terms
	{
		float wBase = 1.0f;   // the setting
		float edge = 0.0f;    // e, the edge ramp 0..1
		float grain = 1.0f;   // g, the grain term
		float motion = 1.0f;  // the motion term (MotionTerm)
		float bitrate = 1.0f; // b, the bitrate term
	};

	// Fail-safe unit-range clamp: non-finite values (NaN, +/-Inf) map to 0 (alias-safe / off).
	inline float SanitizeUnit(float x)
	{
		return std::isfinite(x) ? RampMath::Clamp01(x) : 0.0f;
	}

	// The edge-grain term: 1 - (1 - e)(1 - g). A clean edge (e = 1) leans sharp whatever the grain reading; off edges the
	// grain term alone. Non-finite inputs fail safe (e -> 0, g -> 0: the alias-safe lean).
	inline float EdgeGrainTerm(float e, float g)
	{
		const float es = SanitizeUnit(e), gs = SanitizeUnit(g);
		return 1.0f - (1.0f - es) * (1.0f - gs);
	}

	// Valid vectors: the map's factor; absent / invalid (no estimate, resync, a drop): the floor (the alias-safe lean).
	// motionStrength (0..1): the owner's continuum (OD 2026-11-23) from the standard blend (0 -> factor 1) to the full motion
	// factor (1 -> raw).
	inline float MotionTerm(bool vectorsValid, float mapFactor, float motionFloor, float motionStrength = 1.0f)
	{
		const float raw = SanitizeUnit(vectorsValid ? mapFactor : motionFloor);
		const float s = SanitizeUnit(motionStrength);
		return 1.0f - s * (1.0f - raw);
	}

	inline float Weight(const Terms& t)
	{
		return SanitizeUnit(t.wBase * SanitizeUnit(t.bitrate) * EdgeGrainTerm(t.edge, t.grain)) * SanitizeUnit(t.motion);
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

	// The law as GLSL (one function, the same order as Weight). Non-finite inputs fail safe as SanitizeUnit does (the IEEE
	// bit pattern, not isnan, which a non-strict compile may fold).
	inline const char* WeightGlsl()
	{
		return "float hb_unit(float x)\n"
			"{\n"
			"    return ((floatBitsToUint(x) & 0x7fffffffu) >= 0x7f800000u) ? 0.0 : clamp(x, 0.0, 1.0);\n"
			"}\n"
			"float hb_weight(float w_base, float e, float g, float m, float b)\n"
			"{\n"
			"    float eg = 1.0 - (1.0 - hb_unit(e)) * (1.0 - hb_unit(g));\n"
			"    return hb_unit(w_base * hb_unit(b) * eg) * hb_unit(m);\n"
			"}\n";
	}

	// ---- Edge term (waiver check 11-29 U25: ONE edge-ramp law for both placements) -------------------------------------------
	// e = smoothstep(edge_lo, edge_hi, grad) over the shared kEdgeMap gradient (8-bit reference codes). GLSL smoothstep is
	// undefined for lo >= hi: then the ramp is a step at hi (e = 1 at or above it). The CPU twin is EdgeTerm below.
	inline const char* EdgeTermGlsl()
	{
		return R"GLSL(float hb_edge_term(float grad, float lo, float hi)
{
    return (lo < hi) ? smoothstep(lo, hi, grad) : step(hi, grad);
}
)GLSL";
	}

	inline float EdgeTerm(float grad, float lo, float hi)
	{
		if (!(lo < hi))
			return grad >= hi ? 1.0f : 0.0f;
		const float t = (std::min)(1.0f, (std::max)(0.0f, (grad - lo) / (hi - lo)));
		return t * t * (3.0f - 2.0f * t);
	}

	// ---- Grain domain (audit H1) -------------------------------------------------------------------------------------------
	// d(reference code) / d(source code) at a pixel: the CPU law is AdaptiveDownscale::GrainDomainSlope (it reuses GuardLinear /
	// GuardCode, the one transfer law); the GLSL twin below calls gd_lin / gd_code from VpMeasure::TransferGlsl("gd"), which a
	// caller puts in its header first. gd_mode = MeasureDomain::mode (0 = the hooked picture is in source codes: slope 1).
	constexpr float kGrainSlopeMin = 1.0f / 16.0f;
	constexpr float kGrainSlopeMax = 16.0f;
	constexpr double kGrainSlopeStep = 1.0 / 16384.0;   // the central-difference half step in source code units

	// The grain term of ONE kP10gGrainLevel block (both placements; rule 24): a finite, non-negative N_b through the ramp
	// grain_lo .. grain_hi (8-bit reference energy = sqrt(N_b) x scale x the domain slope) -> grain_floor .. 1; anything else
	// the floor (fail safe).
	inline const char* GrainTermGlsl()
	{
		return R"GLSL(float hb_grain_block(float nb, float lo, float hi, float fl, float scale)
{
    return (!((floatBitsToUint(nb) & 0x7fffffffu) >= 0x7f800000u) && nb >= 0.0)
        ? mix(fl, 1.0, 1.0 - smoothstep(lo, hi, sqrt(max(nb, 0.0)) * scale)) : fl;
}
)GLSL";
	}

	inline const char* GrainDomainGlsl()
	{
		return R"GLSL(float hb_grain_slope(float hooked_luma)
{
    if (gd_mode < 0.5)
        return 1.0;
    float c = (gd_mode < 1.5) ? gd_code(hooked_luma) : hooked_luma;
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
