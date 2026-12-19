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

#include <algorithm>
#include <cmath>
#include <limits>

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
			"    if ((floatBitsToUint(w_base) & 0x7fffffffu) >= 0x7f800000u) w_base = 0.0;\n"
			"    if ((floatBitsToUint(e) & 0x7fffffffu) >= 0x7f800000u) e = 0.0;\n"
			"    if ((floatBitsToUint(g) & 0x7fffffffu) >= 0x7f800000u) g = 0.0;\n"
			"    if ((floatBitsToUint(m) & 0x7fffffffu) >= 0x7f800000u) m = 0.0;\n"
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
    if ((floatBitsToUint(grad) & 0x7fffffffu) >= 0x7f800000u ||
        (floatBitsToUint(edge_lo) & 0x7fffffffu) >= 0x7f800000u ||
        (floatBitsToUint(edge_hi) & 0x7fffffffu) >= 0x7f800000u)
        return 1.0;
    if (!(edge_hi > edge_lo))
        return grad < edge_lo ? 0.0 : 1.0;
    float span = edge_hi - edge_lo;
    if ((floatBitsToUint(span) & 0x7fffffffu) >= 0x7f800000u)
        return 1.0;
    float t = clamp((grad - edge_lo) / span, 0.0, 1.0);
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
    float fl = ((floatBitsToUint(grain_floor) & 0x7fffffffu) >= 0x7f800000u) ? 0.0 : clamp(grain_floor, 0.0, 1.0);
    if ((floatBitsToUint(nb) & 0x7fffffffu) >= 0x7f800000u || nb < 0.0 ||
        (floatBitsToUint(energy_scale) & 0x7fffffffu) >= 0x7f800000u || energy_scale < 0.0)
        return fl;
    float energy = sqrt(max(nb, 0.0)) * energy_scale;
    float r = hb_edge_ramp(energy, grain_lo, grain_hi);
    return mix(fl, 1.0, 1.0 - r);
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
		{
			const double cb = c + static_cast<double>(b);
			return static_cast<double>(a) * (cb > 0.0 ? std::pow(cb, static_cast<double>(g)) : 0.0);
		}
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
    if (gd_trc < 0.5) {
        float cb = c + gd_b;
        return gd_a * (cb > 0.0 ? pow(cb, gd_g) : 0.0);
    }
    if (gd_trc < 1.5) {
        float e = c > 0.0 ? pow(c, 1.0 / 78.84375) : 0.0;
        float n = max(e - 0.8359375, 0.0) / max(18.8515625 - 18.6875 * e, 1e-6);
        return (n > 0.0 ? pow(n, 1.0 / 0.1593017578125) : 0.0) * (10000.0 / 203.0);
    }
    float x = (1.0 - gd_b) * c + gd_b;
    float s = (x <= 0.5 ? 4.0 * x * x : exp((x - 0.55991073) / 0.17883277) + 0.28466892) / 12.0;
    return gd_a * (s > 0.0 ? pow(s, gd_g) : 0.0);
}
float gd_code(float y)
{
    y = max(y, 0.0);
    if (gd_trc < 0.5) {
        float b = y / max(gd_a, 1e-6);
        return max((b > 0.0 ? pow(b, 1.0 / (gd_g > 1e-6 ? gd_g : 2.2)) : 0.0) - gd_b, 0.0);
    }
    if (gd_trc < 1.5) {
        float pq_y = y * (203.0 / 10000.0);
        float v = pq_y > 0.0 ? pow(pq_y, 0.1593017578125) : 0.0;
        float pq_r = (0.8359375 + 18.8515625 * v) / (1.0 + 18.6875 * v);
        return pq_r > 0.0 ? pow(pq_r, 78.84375) : 0.0;
    }
    float hlg_b = y / max(gd_a, 1e-6);
    float v = (hlg_b > 0.0 ? pow(hlg_b, 1.0 / (gd_g > 1e-6 ? gd_g : 1.2)) : 0.0) * 12.0;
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
    float lhi = gd_lin(hi);
    float llo = gd_lin(lo);
    float s = ((lhi > 0.0 ? pow(lhi, 1.0 / 2.2) : 0.0) - (llo > 0.0 ? pow(llo, 1.0 / 2.2) : 0.0)) / (hi - lo);
    if ((floatBitsToUint(s) & 0x7fffffffu) >= 0x7f800000u)
        s = 1.0;
    return clamp(s, 1.0 / 16.0, 16.0);
}
)GLSL";
	}

	// ---- Wave-2 Physics-Derived Spatio-Temporal Motion, MTF & Anti-Ringing Laws (zero empirical constants) ----

	// Fundamental polyphase gain modulation variance across sub-pixel phase shift:
	// Symmetric 1-periodic polyphase transfer |H(f; phi)| = A_0(f) + A_1(f) cos(2*pi*phi) + ... has exact
	// mean-square frame-to-frame jump E_phi[(|H_1(f; phi + v)| - |H_1(f; phi)|)^2] = 2 A_1(f)^2 sin^2(pi * delta_v),
	// where delta_v = v - round(v) in [-0.5, 0.5] (source px/frame). Range reduction before pi avoids large-v precision loss.
	// Returns survival cos^2(pi * delta_v) = 1 - sin^2(pi * delta_v) in [0, 1]; non-finite vPerp -> 0 (alias-safe).
	inline float PhaseShimmerSurvival(float vPerpPx)
	{
		if (!std::isfinite(vPerpPx))
			return 0.0f;
		const double delta = static_cast<double>(vPerpPx) - std::floor(static_cast<double>(vPerpPx) + 0.5);
		const double c = std::cos(3.14159265358979323846 * delta);
		return RampMath::Clamp01(static_cast<float>(c * c));
	}

	// Physical camera exposure MTF squared power envelope along motion:
	// Finite exposure integration over tau_e = shutterDuty * dt multiplies optical spectrum by sinc(u),
	// u = min(1, shutterDuty * criticalFreq * |vPerpPx|), monotonically zeroed at and past the first shutter spectral null u = 1.
	// shutterDuty in [0, 1] (0.5 = 180-deg cinema shutter, 0.0 = zero-blur CG/strobe); criticalFreq in cyc/src_px (0.5 = source Nyquist).
	inline float ShutterMtfEnvelope(float vPerpPx, float shutterDuty = 0.5f, float criticalFreq = 0.5f)
	{
		if (!std::isfinite(vPerpPx) || !std::isfinite(shutterDuty) || !std::isfinite(criticalFreq))
			return 0.0f;
		const double duty = (std::max)(0.0, (std::min)(1.0, static_cast<double>(shutterDuty)));
		const double fCrit = (std::max)(0.0, static_cast<double>(criticalFreq));
		const double u = (std::min)(1.0, duty * fCrit * std::fabs(static_cast<double>(vPerpPx)));
		if (u <= 1e-8)
			return 1.0f;
		if (u >= 1.0)
			return 0.0f;
		const double x = 3.14159265358979323846 * u;
		const double s = std::sin(x) / x;
		return RampMath::Clamp01(static_cast<float>(s * s));
	}

	// Anisotropic structure-normal velocity projection with MMSE Wiener gradient-orientation weight:
	// On a directional edge G = (gx, gy), only the normal velocity component v_perp = |G . v| / |G| causes polyphase
	// edge shimmer and shutter smearing across the edge; tangent motion (G . v == 0) leaves edge phase invariant.
	// When |G| approaches the noise gradient floor sigmaG (>= 0), eta = |G|^2 / (|G|^2 + sigmaG^2) smoothly blends
	// toward isotropic speed |v| so unoriented fine textures remain protected. Non-finite velocity -> +Inf (fails closed downstream).
	inline float NormalProjectedVelocity(float vx, float vy, float gx, float gy, float sigmaGradFloor = 0.0f)
	{
		if (!std::isfinite(vx) || !std::isfinite(vy))
			return std::numeric_limits<float>::infinity();
		const double vMax = (std::max)(std::fabs(static_cast<double>(vx)), std::fabs(static_cast<double>(vy)));
		const double vIso = (vMax > 0.0)
			? (vMax * std::hypot(static_cast<double>(vx) / vMax, static_cast<double>(vy) / vMax))
			: 0.0;
		if (!std::isfinite(gx) || !std::isfinite(gy) || !std::isfinite(sigmaGradFloor))
			return static_cast<float>(vIso);
		const double gMax = (std::max)(std::fabs(static_cast<double>(gx)), std::fabs(static_cast<double>(gy)));
		if (!(gMax > 0.0))
			return static_cast<float>(vIso);
		const double gnx = static_cast<double>(gx) / gMax;
		const double gny = static_cast<double>(gy) / gMax;
		const double gn2 = gnx * gnx + gny * gny;
		const double gnNorm = std::sqrt(gn2);
		const double vPerp = std::fabs(gnx * static_cast<double>(vx) + gny * static_cast<double>(vy)) / gnNorm;
		const double sClean = static_cast<double>((std::max)(0.0f, sigmaGradFloor));
		const double sRatio = sClean / gMax;
		const double eta = (std::isfinite(sRatio) && sRatio < 1e150) ? (gn2 / (gn2 + sRatio * sRatio)) : 0.0;
		return static_cast<float>(eta * vPerp + (1.0 - eta) * vIso);
	}

	// Zero-extra-tap 2nd-order affine-invariant motion-boundary discontinuity (source px/frame):
	// For any affine camera velocity field v(x) = v_0 + J x (rigid pan, radial zoom, camera roll/rotation, affine tilt),
	// v(b - e) + v(b + e) - 2 v(b) == 0 identically, eliminating false shear on camera zoom and rotation.
	// At a step occlusion boundary (v_L = v_C, v_R = v_C + dv), ||v_L + v_R - 2 v_C||_2 == ||dv||_2 (1:1 step sensitivity).
	inline float AffineInvariantDiscontinuity(
		float vxC, float vyC,
		float vxL, float vyL, float confL,
		float vxR, float vyR, float confR,
		float vxU, float vyU, float confU,
		float vxD, float vyD, float confD)
	{
		if (!std::isfinite(vxC) || !std::isfinite(vyC))
			return std::numeric_limits<float>::infinity();
		auto axisResidual = [&](float ax, float ay, float ca, float bx, float by, float cb) -> float {
			if (!std::isfinite(ax) || !std::isfinite(ay) || !std::isfinite(bx) || !std::isfinite(by))
				return 0.0f;
			const float w = (std::min)(SanitizeUnit(ca), SanitizeUnit(cb));
			if (!(w > 0.0f))
				return 0.0f;
			const double rx = static_cast<double>(ax) + static_cast<double>(bx) - 2.0 * static_cast<double>(vxC);
			const double ry = static_cast<double>(ay) + static_cast<double>(by) - 2.0 * static_cast<double>(vyC);
			const double mag = std::sqrt(rx * rx + ry * ry);
			return std::isfinite(mag) ? static_cast<float>(static_cast<double>(w) * mag) : 0.0f;
		};
		const float dx = axisResidual(vxL, vyL, confL, vxR, vyR, confR);
		const float dy = axisResidual(vxU, vyU, confU, vxD, vyD, confD);
		return (std::max)(dx, dy);
	}

	// Combined physics-derived motion map factor in [0, 1]:
	//   m_phys = floor + (1 - floor) * conf * PhaseShimmerSurvival(vEff) * ShutterMtfEnvelope(vEff) / (1 + disc^2)
	// Lorentzian boundary factor 1 / (1 + disc^2) halves at 1.0 source px/frame discontinuity (1 Nyquist cycle mismatch).
	inline float PhysicsMotionFactor(bool frameTrusted, float vEffPx, float discontinuityPx, float confidence,
		float motionFloor, float shutterDuty = 0.5f, float criticalFreq = 0.5f)
	{
		const float fl = SanitizeUnit(motionFloor);
		const float c = frameTrusted ? SanitizeUnit(confidence) : 0.0f;
		if (!(c > 0.0f) || !std::isfinite(vEffPx) || !std::isfinite(discontinuityPx))
			return fl;
		const float sPhase = PhaseShimmerSurvival(vEffPx);
		const float sShutter = ShutterMtfEnvelope(vEffPx, shutterDuty, criticalFreq);
		const float d = discontinuityPx > 0.0f ? discontinuityPx : 0.0f;
		const float sOcc = 1.0f / (1.0f + d * d);
		return RampMath::Clamp01(fl + (1.0f - fl) * c * sPhase * sShutter * sOcc);
	}

	// P14g (kSourceGeometry) true-Nyquist stopband gate in [0, 1]:
	// For coded-to-current raster ratios rhoX, rhoY in (0, 1] and an R-lobe sharp Lanczos kernel (R >= 2),
	// differential sharp-vs-safe passband boost lies above f_lo = 1 / (2 R) cyc/px. When true source Nyquist
	// f_Nyq = 0.5 * min(rhoX, rhoY) <= f_lo (i.e. rho <= 1 / R), < 1% of differential energy is true signal;
	// Hermite smoothstep across [1 / R, 1] prevents amplifying an empty stopband when SourceRebase is inactive/deferred.
	inline float SourceNyquistGate(float codedRatioX, float codedRatioY, int sharpKernelRadius = 3)
	{
		if (!std::isfinite(codedRatioX) || !std::isfinite(codedRatioY))
			return 0.0f;
		const int r = (std::max)(2, sharpKernelRadius);
		const float rho = RampMath::Clamp01((std::min)(codedRatioX, codedRatioY));
		const float rhoLo = 1.0f / static_cast<float>(r);
		return RampMath::Smoothstep(rhoLo, 1.0f, rho);
	}

	// P17 (kFocusMap) optical Circle-of-Confusion defocus gate in [0, 1]:
	// defocus d in [0, 1] (0 = sharp focus, 1 = optical bokeh where R_edge = 0.6 / sigma_b^2 -> 0) weighted by
	// confidence c in [0, 1]; untrusted or absent P17 (c == 0) returns 1.0 (neutral no-op).
	inline float OpticalDefocusGate(float defocus, float confidence)
	{
		const float d = SanitizeUnit(defocus);
		const float c = SanitizeUnit(confidence);
		return 1.0f - c * d;
	}

	// P10g + P14 (q_eff) noise/quantization-aware anti-ringing slack and clamp:
	// Quadrature union of Gaussian film-grain median excursion sqrt(2 * ln(2)) * sigma_grain (where N_b = sigma_grain^2,
	// preserving 100% interquartile grain variance without rectification) and uniform quantization half-bin 0.5 * q_eff.
	inline float PhysicsAntiringSlack(float grainVarianceNb, float quantStep)
	{
		const double nb = (std::isfinite(grainVarianceNb) && grainVarianceNb > 0.0f)
			? static_cast<double>(grainVarianceNb) : 0.0;
		const double q = (std::isfinite(quantStep) && quantStep > 0.0f)
			? static_cast<double>(quantStep) : 0.0;
		const double kTwoLn2 = 1.38629436111989061883;   // exact 2 * ln(2)
		return static_cast<float>(std::sqrt(kTwoLn2 * nb + 0.25 * q * q));
	}

	inline float PhysicsAntiringClamp(float acc, float nearLo, float nearHi, float grainVarianceNb,
		float quantStep, float antiringStrength)
	{
		if (!std::isfinite(acc))
			return 0.0f;
		if (!std::isfinite(nearLo) || !std::isfinite(nearHi))
			return acc;
		const float lo = (std::min)(nearLo, nearHi);
		const float hi = (std::max)(nearLo, nearHi);
		const float slack = PhysicsAntiringSlack(grainVarianceNb, quantStep);
		const float clamped = (std::max)(lo - slack, (std::min)(hi + slack, acc));
		const float ar = SanitizeUnit(antiringStrength);
		return acc + ar * (clamped - acc);
	}

	inline const char* PhysicsMotionAndGatesGlsl()
	{
		return R"GLSL(
float hb_phase_shimmer_survival(float v_perp)
{
    if ((floatBitsToUint(v_perp) & 0x7fffffffu) >= 0x7f800000u)
        return 0.0;
    float delta = v_perp - floor(v_perp + 0.5);
    float c = cos(3.14159265358979323846 * delta);
    return clamp(c * c, 0.0, 1.0);
}
bool hb_phys_is_finite(float x)
{
    return (floatBitsToUint(x) & 0x7fffffffu) < 0x7f800000u;
}
float hb_shutter_mtf_envelope(float v_perp, float shutter_duty, float critical_freq)
{
    if (!hb_phys_is_finite(v_perp) || !hb_phys_is_finite(shutter_duty) || !hb_phys_is_finite(critical_freq))
        return 0.0;
    float duty = clamp(shutter_duty, 0.0, 1.0);
    float fcrit = max(critical_freq, 0.0);
    if (!(duty > 0.0) || !(fcrit > 0.0))
        return 1.0;
    float u = min(1.0, duty * fcrit * abs(v_perp));
    if (u <= 1e-6)
        return 1.0;
    if (u >= 1.0)
        return 0.0;
    float x = 3.14159265358979323846 * u;
    float s = sin(x) / x;
    return clamp(s * s, 0.0, 1.0);
}
float hb_normal_projected_velocity(vec2 v, vec2 g, float sigma_g)
{
    if (!hb_phys_is_finite(v.x) || !hb_phys_is_finite(v.y))
        return uintBitsToFloat(0x7f800000u);
    float v_max = max(abs(v.x), abs(v.y));
    float v_iso = (v_max > 0.0) ? (v_max * length(v / v_max)) : 0.0;
    if (!hb_phys_is_finite(v_iso))
        return uintBitsToFloat(0x7f800000u);
    if (!hb_phys_is_finite(g.x) || !hb_phys_is_finite(g.y) || !hb_phys_is_finite(sigma_g))
        return v_iso;
    float g_max = max(abs(g.x), abs(g.y));
    if (!(g_max > 0.0))
        return v_iso;
    vec2 gn = g / g_max;
    float gn2 = dot(gn, gn);
    float v_perp = abs(dot(gn, v)) * inversesqrt(gn2);
    float s = max(sigma_g, 0.0);
    float s_ratio = s / g_max;
    float eta = (hb_phys_is_finite(s_ratio) && s_ratio < 1e18) ? (gn2 / (gn2 + s_ratio * s_ratio)) : 0.0;
    if (!hb_phys_is_finite(eta))
        eta = 1.0;
    return mix(v_iso, v_perp, clamp(eta, 0.0, 1.0));
}
float hb_affine_invariant_discontinuity(vec2 vc, vec2 vl, float cl, vec2 vr, float cr,
    vec2 vu, float cu, vec2 vd, float cd)
{
    if (!hb_phys_is_finite(vc.x) || !hb_phys_is_finite(vc.y))
        return 1e6;
    float disc = 0.0;
    if (hb_phys_is_finite(cl) && hb_phys_is_finite(cr) && cl > 0.0 && cr > 0.0 &&
        hb_phys_is_finite(vl.x) && hb_phys_is_finite(vl.y) && hb_phys_is_finite(vr.x) && hb_phys_is_finite(vr.y))
    {
        float wx = min(clamp(cl, 0.0, 1.0), clamp(cr, 0.0, 1.0));
        disc = max(disc, wx * length(vl + vr - 2.0 * vc));
    }
    if (hb_phys_is_finite(cu) && hb_phys_is_finite(cd) && cu > 0.0 && cd > 0.0 &&
        hb_phys_is_finite(vu.x) && hb_phys_is_finite(vu.y) && hb_phys_is_finite(vd.x) && hb_phys_is_finite(vd.y))
    {
        float wy = min(clamp(cu, 0.0, 1.0), clamp(cd, 0.0, 1.0));
        disc = max(disc, wy * length(vu + vd - 2.0 * vc));
    }
    return hb_phys_is_finite(disc) ? disc : 1e6;
}
float hb_physics_motion_factor(bool frame_ok, float v_eff, float disc, float conf,
    float motion_floor, float shutter_duty, float critical_freq)
{
    float fl = hb_phys_is_finite(motion_floor) ? clamp(motion_floor, 0.0, 1.0) : 0.0;
    if (!frame_ok || !hb_phys_is_finite(conf))
        return fl;
    float c = clamp(conf, 0.0, 1.0);
    if (!(c > 0.0))
        return fl;
    if (!hb_phys_is_finite(v_eff) || !hb_phys_is_finite(disc))
        return fl;
    float sp = hb_phase_shimmer_survival(v_eff);
    float ss = hb_shutter_mtf_envelope(v_eff, shutter_duty, critical_freq);
    float d = max(disc, 0.0);
    float d2 = d * d;
    float so = !hb_phys_is_finite(d2) ? 0.0 : (1.0 / (1.0 + d2));
    return clamp(fl + (1.0 - fl) * c * sp * ss * so, 0.0, 1.0);
}
float hb_source_nyquist_gate(vec2 coded_ratio, float sharp_radius)
{
    if (!hb_phys_is_finite(coded_ratio.x) || !hb_phys_is_finite(coded_ratio.y))
        return 0.0;
    float rho = clamp(min(coded_ratio.x, coded_ratio.y), 0.0, 1.0);
    float r_eff = hb_phys_is_finite(sharp_radius) ? max(sharp_radius, 2.0) : 2.0;
    float r_lo = 1.0 / r_eff;
    if (1.0 <= r_lo)
        return (rho >= r_lo) ? 1.0 : 0.0;
    float t = clamp((rho - r_lo) / (1.0 - r_lo), 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}
float hb_optical_defocus_gate(float defocus, float conf)
{
    if (!hb_phys_is_finite(defocus) || !hb_phys_is_finite(conf))
        return 1.0;
    return 1.0 - clamp(conf, 0.0, 1.0) * clamp(defocus, 0.0, 1.0);
}
float hb_physics_antiring_clamp(float acc, float near0, float near1, float nb, float q_eff, float strength)
{
    if (!hb_phys_is_finite(acc))
        return 0.0;
    if (!hb_phys_is_finite(near0) || !hb_phys_is_finite(near1))
        return acc;
    float s = hb_phys_is_finite(strength) ? clamp(strength, 0.0, 1.0) : 0.0;
    if (!(s > 0.0))
        return acc;
    float nb_clean = (hb_phys_is_finite(nb) && nb > 0.0) ? nb : 0.0;
    float q_clean = (hb_phys_is_finite(q_eff) && q_eff > 0.0) ? q_eff : 0.0;
    float lo = min(near0, near1);
    float hi = max(near0, near1);
    float slack = sqrt(1.3862943611198906 * nb_clean + 0.25 * q_clean * q_clean);
    if (!hb_phys_is_finite(slack))
        slack = 0.0;
    float cl = clamp(acc, lo - slack, hi + slack);
    return mix(acc, cl, s);
}
)GLSL";
	}
}
