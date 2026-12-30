// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// scaling.output: Test-build-only hybrid scaler arms (Claude Order B, Entry #43).
// Header-only, C++14, zero libplacebo dependency, zero GPU texture allocation.
// Shared single source of truth between AdaptiveDownscale.cpp and verification tests.
//
// Authoritative formulas:
//   - Arm 1 (FixedShrink): hybrid-scaler-03/s5.py + s3.py + hybrid-scaler-02/lib.py + model.py
//       S1.15 stretched Lanczos3 (r = 3 * 1.15 = 3.45), both-sides 0.2 * t SSIM blend BEFORE
//       giveback, speck-light give-back (r = 1, s3 = [0.25, 0.5, 0.25], clamp [-0.5, 3.0]),
//       local linear range rng(p, h, w, rad=1.5), BTB/WTW carry via area box shrink,
//       motion strength forced to 0 (no vectors).
//   - Arm 2 (Kaiser8EnlargeHybrid, "stN") & Arm 3 (Kaiser8EnlargePure, "k4ar"):
//       hybrid-scaler-02/r5.py:15-16 + lib.py:6-7 + model.py:31-40
//       Sharp: separable ks4@.95,5 (Kaiser-windowed sinc, radius 4 = 8 taps, cut 0.95, beta 5.0),
//              half anti-ringing (ar = 0.5) on nearest-2 taps per axis.
//       Safe:  separable Catmull-Rom (B = 0, C = 0.5, radius 2 = 4 taps), ar = 0.5 per axis.
//       Hybrid: C_luma + w * (K4ar_luma - C_luma), w = clamp(1 - (1 - e)*(1 - g), 0, 1).
//       Pure:   K4ar_luma directly (w = 1).
//       Both preserve chroma, preserve BTB/WTW unclipped, and force motion strength to 0.
//
// PQ normalization:
//   ST 2084 PQ maps code [0, 1] <-> linear [0, 1] where 1.0 = 10000 nits.
//   libplacebo PL_COLOR_TRC_LINEAR maps 203 nits (ITU-R BT.2408 diffuse white) <-> 1.0.
//   Scaling factor: kPqRefWhiteScale = 203.0 / 10000.0 (exact, matches HybridBlend.h & AdaptiveDownscale.cpp).
//
// Test-build transfer & domain notes:
//   - Transfer assumption: test-build arms explicitly handle SDR sRGB and HDR ST 2084 PQ only; any other
//     input transfer (e.g. HLG, BT.1886, linear-camera) is treated as sRGB in this test-build harness.
//   - Linear-mode Kaiser8Enlarge* asymmetry: code-space ringing is evaluated in [0, 1] (with out-of-range
//     BTB/WTW carried separately via exact area resampling matching model.py:116), and hs_lin_val clamps
//     negative code-space ringing at 0.0 when converting back to linear light. Signal/gamma mode runs
//     directly on unclipped code values and therefore keeps negative ringing unclamped for BTB.
#pragma once

#include <VP-V/modules/scaling/shared/KernelTable.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace AdaptiveDownscale
{
	enum class TestArm : uint8_t
	{
		Off = 0,
		FixedShrink = 1,
		Kaiser8EnlargeHybrid = 2,
		Kaiser8EnlargePure = 3,
	};

	namespace HybridScalerArm
	{
		// Exact constants from hybrid-scaler-03/s5.py, s3.py, hybrid-scaler-02/lib.py, model.py, r5.py.
		constexpr int kFixedShrinkLanczosRadius = 3;
		constexpr double kFixedShrinkLanczosStretch = 1.15;
		constexpr double kFixedShrinkSsimWeight = 0.2;
		constexpr double kFixedShrinkRangeRadius = 1.5;
		constexpr int kFixedShrinkGivebackBlurPasses = 1;
		constexpr double kFixedShrinkGivebackEps = 1e-5;
		constexpr double kFixedShrinkGivebackLo = -0.5;
		constexpr double kFixedShrinkGivebackHi = 3.0;

		constexpr int kKaiser8Radius = 4;
		constexpr double kKaiser8Cut = 0.95;
		constexpr double kKaiser8Beta = 5.0;
		constexpr double kEnlargeAntiring = 0.5;

		constexpr int kMaxOrthoTaps = 64;

		// ITU-R BT.2408 diffuse white (203 nits) relative to ST 2084 peak (10000 nits).
		constexpr double kPqRefWhiteScale = 203.0 / 10000.0;
		constexpr double kPqM1 = 2610.0 / 16384.0;             // 0.1593017578125
		constexpr double kPqM2 = (2523.0 / 4096.0) * 128.0;    // 78.84375
		constexpr double kPqC1 = 3424.0 / 4096.0;              // 0.8359375
		constexpr double kPqC2 = (2413.0 / 4096.0) * 32.0;     // 18.8515625
		constexpr double kPqC3 = (2392.0 / 4096.0) * 32.0;     // 18.6875

		// IEC 61966-2-1 sRGB EOTF / OETF (matches model.py:78-81).
		inline double LinearSrgb(double v)
		{
			if (!std::isfinite(v) || v <= 0.0)
				return 0.0;
			return v > 0.04045 ? std::pow((v + 0.055) / 1.055, 2.4) : v / 12.92;
		}

		inline double EncodeSrgb(double v)
		{
			if (!std::isfinite(v) || v <= 0.0)
				return 0.0;
			return v >= 0.0031308 ? 1.055 * std::pow(v, 1.0 / 2.4) - 0.055 : 12.92 * v;
		}

		// SMPTE ST 2084 PQ EOTF / OETF normalized to [0, 1] (1.0 = 10000 nits).
		// Upper clamp at 1.0 keeps the denominator (c2 - c3 * e >= 21/128 = 0.1640625) strictly positive.
		inline double LinearPq(double v)
		{
			if (!std::isfinite(v) || v <= 0.0)
				return 0.0;
			const double c = (std::min)(v, 1.0);
			const double e = std::pow(c, 1.0 / kPqM2);
			const double num = (std::max)(e - kPqC1, 0.0);
			const double den = (std::max)(kPqC2 - kPqC3 * e, 1e-6);
			return std::pow(num / den, 1.0 / kPqM1);
		}

		inline double EncodePq(double v)
		{
			if (!std::isfinite(v) || v <= 0.0)
				return 0.0;
			const double c = (std::min)(v, 1.0);
			const double p = std::pow(c, kPqM1);
			const double num = kPqC1 + kPqC2 * p;
			const double den = 1.0 + kPqC3 * p;
			return std::pow((std::max)(num / den, 0.0), kPqM2);
		}

		// Speck light give-back (hybrid-scaler-03/s5.py:6):
		//   H = max(G_clip - lo, 0)
		//   out = clamp(G_clip + H * clamp(eBlur / max(sBlur, 1e-5), -0.5, 3.0), lo, hi)
		inline double GivebackPixel(double gClip, double eBlur, double sBlur, double lo, double hi)
		{
			const double h = (std::max)(gClip - lo, 0.0);
			const double denom = (std::max)(sBlur, kFixedShrinkGivebackEps);
			const double ratio = (std::max)(kFixedShrinkGivebackLo, (std::min)(kFixedShrinkGivebackHi, eBlur / denom));
			return (std::max)(lo, (std::min)(hi, gClip + h * ratio));
		}

		// Half anti-ringing on nearest-2 taps per axis (hybrid-scaler-02/model.py:31-38).
		inline double ApplyAntiringHalf(double out, double p, double q, double ar = kEnlargeAntiring)
		{
			const double lo = (std::min)(p, q);
			const double hi = (std::max)(p, q);
			const double clamped = (std::max)(lo, (std::min)(hi, out));
			return out + ar * (clamped - out);
		}

		// Local range index bounds per axis (hybrid-scaler-02/model.py:41-50).
		inline void LocalRange1DBounds(int outIdx, int srcDim, int dstDim, double rad, int& i0, int& i1)
		{
			const double scale = static_cast<double>(srcDim) / static_cast<double>((std::max)(1, dstDim));
			const double b = (std::max)(scale, 1.0);
			const double r = (srcDim > dstDim) ? (rad * b / 1.5) : 1.0;
			const double c = (static_cast<double>(outIdx) + 0.5) * scale - 0.5;
			i0 = static_cast<int>(std::ceil(c - r + 1e-6));
			i1 = static_cast<int>(std::floor(c + r - 1e-6));
			if (i1 < i0)
			{
				const int mid = static_cast<int>(std::floor(c + 0.5));
				i0 = mid;
				i1 = mid;
			}
		}

		inline ScalerKernels::Spec FixedShrinkKernelSpec()
		{
			ScalerKernels::Spec s;
			s.kind = ScalerKernels::Kind::Lanczos;
			s.radius = kFixedShrinkLanczosRadius;
			s.blur = kFixedShrinkLanczosStretch;
			return s;
		}

		inline ScalerKernels::Spec EnlargeSharpKernelSpec()
		{
			ScalerKernels::Spec s;
			s.kind = ScalerKernels::Kind::KaiserSinc;
			s.radius = kKaiser8Radius;
			s.cut = kKaiser8Cut;
			s.beta = kKaiser8Beta;
			s.blur = 1.0;
			return s;
		}

		inline ScalerKernels::Spec EnlargeSafeKernelSpec()
		{
			ScalerKernels::Spec s;
			s.kind = ScalerKernels::Kind::CatmullRom;
			s.radius = 2;
			s.B = 0.0;
			s.C = 0.5;
			s.blur = 1.0;
			return s;
		}

		// Shared GLSL transfer helpers for AdaptiveDownscale test-arm shaders.
		// Keeps exact ST 2084 / IEC 61966-2-1 constants in a single header.
		inline const char* TransferGlsl()
		{
			return R"GLSL(
float hs_lin_srgb(float v)
{
    v = max(v, 0.0);
    return v > 0.04045 ? pow((v + 0.055) / 1.055, 2.4) : v / 12.92;
}
float hs_enc_srgb(float v)
{
    v = max(v, 0.0);
    return v >= 0.0031308 ? 1.055 * pow(v, 1.0 / 2.4) - 0.055 : 12.92 * v;
}
float hs_lin_pq(float v)
{
    float c = clamp(v, 0.0, 1.0);
    float e = c > 0.0 ? pow(c, 1.0 / 78.84375) : 0.0;
    float num = max(e - 0.8359375, 0.0);
    float den = max(18.8515625 - 18.6875 * e, 1e-6);
    return pow(num / den, 1.0 / 0.1593017578125);
}
float hs_enc_pq(float v)
{
    float c = clamp(v, 0.0, 1.0);
    float p = c > 0.0 ? pow(c, 0.1593017578125) : 0.0;
    float num = 0.8359375 + 18.8515625 * p;
    float den = 1.0 + 18.6875 * p;
    return pow(max(num / den, 0.0), 78.84375);
}
float hs_lin_val(float v, int is_hdr_pq)
{
    return is_hdr_pq != 0 ? hs_lin_pq(v) : hs_lin_srgb(v);
}
float hs_enc_val(float v, int is_hdr_pq)
{
    return is_hdr_pq != 0 ? hs_enc_pq(v) : hs_enc_srgb(v);
}
vec3 hs_lin_rgb(vec3 v, int is_hdr_pq)
{
    return vec3(hs_lin_val(v.r, is_hdr_pq), hs_lin_val(v.g, is_hdr_pq), hs_lin_val(v.b, is_hdr_pq));
}
vec3 hs_enc_rgb(vec3 v, int is_hdr_pq)
{
    return vec3(hs_enc_val(v.r, is_hdr_pq), hs_enc_val(v.g, is_hdr_pq), hs_enc_val(v.b, is_hdr_pq));
}
)GLSL";
		}

		// Shared GLSL 1D FIR kernel helpers matching model.py:13-40, lib.py:6-7, s3.py:10.
		// kind: 0 = Lanczos3 (with stretch via u_inv_b), 1 = Catmull-Rom, 2 = KaiserSinc, 3 = Area box.
		inline const char* OrthoKernelGlsl()
		{
			return R"GLSL(
float hs_sinc(float x)
{
    float ax = abs(x);
    if (ax < 1e-6)
        return 1.0;
    float px = 3.14159265358979323846 * ax;
    return sin(px) / px;
}
float hs_bessel_i0(float x)
{
    float ax = abs(x);
    float t = 0.25 * ax * ax;
    float sum = 1.0;
    float term = 1.0;
    for (int k = 1; k <= 24; ++k) {
        float kd = float(k);
        term *= t / (kd * kd);
        sum += term;
        if (term <= 1e-8 * sum)
            break;
    }
    return sum;
}
float hs_catmull(float x)
{
    float ax = abs(x);
    if (ax < 1.0)
        return (1.5 * ax * ax * ax - 2.5 * ax * ax + 1.0);
    if (ax < 2.0)
        return (-0.5 * ax * ax * ax + 2.5 * ax * ax - 4.0 * ax + 2.0);
    return 0.0;
}
float hs_weight(int kind, float radius, float cut, float beta, float x)
{
    float ax = abs(x);
    if (ax >= radius)
        return 0.0;
    if (kind == 0)
        return hs_sinc(ax) * hs_sinc(ax / radius);
    if (kind == 1)
        return hs_catmull(ax);
    if (kind == 2) {
        float u = ax / radius;
        float arg = max(0.0, 1.0 - u * u);
        float i0b = hs_bessel_i0(beta);
        float win = i0b > 0.0 ? (hs_bessel_i0(beta * sqrt(arg)) / i0b) : 0.0;
        return hs_sinc(ax * cut) * win;
    }
    return 0.0;
}
)GLSL";
		}
	}
}
