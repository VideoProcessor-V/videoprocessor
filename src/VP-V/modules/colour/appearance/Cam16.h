// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// colour.appearance: CPU reference CAM16 (CIE 2016 colour appearance model, Li et al. 2017).
// This is the reference the appearance shader (CAM-3) is checked against; nothing here runs in the
// picture path and the switch that would use it defaults OFF (CAM-4).
//
// Scale: XYZ is relative to the white of the conditions it is measured under, Y of that white
// = 100 (the CIE convention). The absolute level enters only through the adapting luminance La
// (cd/m2), which is how the reference (large Lw_ref) and screen (own Lw_screen) conditions differ
// (the Stevens and Hunt effects come out of FL and D). Linear RGB -> XYZ is done by the caller's primaries.
//
// General, not fixed: every number is a parameter (white point, La, Yb, surround F/c/Nc); the CIE
// surround constants below are the published ones and the surround is interpolated by the caller.

#include <array>
#include <cmath>

namespace Cam16
{
	using Vec3 = std::array<double, 3>;

	constexpr double kPi = 3.14159265358979323846;
	// Rule 1 derivation: half-step denominator floor (2^-15 = 1/32768) for CAM16 hyperbolic
	// post-adaptation inversion (400 - |ra - 0.1|). Keeps the pole finite for float32/double
	// CPU-GPU parity at near-saturation values (ra -> 400.1) before the 1e30 clamp.
	constexpr double kUncompressDenomFloor = 1.0 / 32768.0;

	// CIE 2016 surround constants (dark / dim / average).
	struct Surround
	{
		double F;
		double c;
		double Nc;
	};
	constexpr Surround kSurroundDark = { 0.8, 0.525, 0.8 };
	constexpr Surround kSurroundDim = { 0.9, 0.59, 0.9 };
	constexpr Surround kSurroundAverage = { 1.0, 0.69, 1.0 };

	// The viewing conditions of one side (reference or screen).
	struct Conditions
	{
		Vec3 whiteXyz = { { 95.047, 100.0, 108.883 } }; // D65, Y = 100
		double adaptingNits = 20.0;                     // La (0.2 x the white's luminance in the usual case)
		double backgroundY = 20.0;                      // Yb, relative to Yw = 100
		Surround surround = kSurroundAverage;
		double discount = -1.0;                         // < 0: computed from F and La; else the explicit D (0..1)
	};

	// Everything derived from the conditions once (per settings / room step, never per pixel).
	struct Prepared
	{
		Vec3 dc = { { 1, 1, 1 } }; // D Yw / Rw + 1 - D, per CAT16 channel
		double fl = 1.0;
		double n = 0.2;
		double z = 1.9;
		double nbb = 1.0;          // = Ncb
		double aw = 1.0;
		double c = 0.69;
		double nc = 1.0;
	};

	struct Appearance
	{
		double J = 0, C = 0, M = 0, h = 0; // h in degrees [0, 360)
	};

	Vec3 Mul3(const double m[3][3], const Vec3& v);

	// CAT16 matrix and its inverse (published CIE 2016 values).
	Vec3 XyzToM16(const Vec3& xyz);
	Vec3 M16ToXyz(const Vec3& rgb);

	// Post-adaptation compression and its inverse (Ra' = 400 sgn(x) p / (27.13 + p) + 0.1, p = (FL |x| / 100)^0.42).
	double Compress(double fl, double x);
	double Uncompress(double fl, double ra);

	Prepared Prepare(const Conditions& cond);

	inline double Eccentricity(double hRad) { return 0.25 * (std::cos(hRad + 2.0) + 3.8); }

	Appearance Forward(const Prepared& p, const Vec3& xyz);

	// Inverse from (J, M, h); M (not C) so a soft M compression can sit between the two halves.
	Vec3 Inverse(const Prepared& p, double J, double M, double hDeg);

	// Trim/Hunt cap (doc 115 B13): a DV trim already applied a saturation gain T; the model's own M gain H
	// is reduced so that T x H never exceeds the larger of the two alone. A gain <= 1 is never capped
	// (a product with a gain <= 1 cannot pass the larger factor).
	double CappedHuntGain(double trimSatGain, double huntGain);
}
