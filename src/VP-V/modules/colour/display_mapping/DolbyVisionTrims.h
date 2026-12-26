// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "DvMath.h"
#include <VP-V/modules/colour/extended_range/ExtendedRange.h>   // GEM-008: the output transfer (TransferKind, ToLinear)

#include <VP-V/modules/input/signal/VpvDolbyVisionMetadata.h>

#include <cmath>
#include <cstdint>
#include <string>

// DV extension item 3 (owner 2026-10-17, dv_trims: off by default): Dolby
// Vision Level 2 display trims applied by VP after libplacebo's tone mapping.
//
// NOT Dolby display management and NOT certified: an independent
// reimplementation from the published L2 field semantics (12-bit codes,
// 2048 = neutral) of what a trim means, applied to VP's own tone-mapped
// output.
namespace DolbyVisionTrims
{
	struct Params
	{
		double slope = 1.0;
		double offset = 0.0;
		double power = 1.0;
		double chromaWeight = 0.0;
		double saturationGain = 1.0;
	};

	inline bool Neutral(const Params& p)
	{
		return p.slope == 1.0 && p.offset == 0.0 && p.power == 1.0 &&
			p.chromaWeight == 0.0 && p.saturationGain == 1.0;
	}

	// The pass's constants (the shader uses the same values).
	constexpr double kOffsetFadePq = 16.0 / 4095.0;   // the offset fades in over 16 PQ codes
	constexpr double kNearBlackPq = 64.0 / 4095.0;    // below its luminance the change is additive
	constexpr double kMaxChromaRatio = 4.0;           // the luminance ratio chroma may follow

	// Review C3: every L2 field is a 12-bit code; a block with any field out
	// of range (a corrupt transport) is skipped, never decoded.
	inline bool Valid(const VpvDolbyVisionMetadata::Trim& trim)
	{
		return trim.level == 2 && trim.targetMaxPq <= 4095 && trim.slope <= 4095 && trim.offset <= 4095 &&
			trim.power <= 4095 && trim.chromaWeight <= 4095 && trim.saturationGain <= 4095;
	}

	inline double Clamp(double v, double lo, double hi) { return v < lo ? lo : (v > hi ? hi : v); }

	// Decoded within the 12-bit spec ranges (codes clamped to 0..4095).
	Params Decode(const VpvDolbyVisionMetadata::Trim& trim);
	Params Lerp(const Params& a, const Params& b, double w);

	// SMPTE ST 2084: nits <-> PQ signal (0..1); the one implementation is DvMath.h (CF-1 P2).
	inline double PqFromNits(double nits) { return DvMath::PqFromNits(nits); }
	inline double NitsFromPq(double pq) { return DvMath::NitsFromPq(pq); }

	struct Selection
	{
		bool apply = false;          // a non-neutral trim was chosen
		Params params;
		int lowerIndex = -1;         // trims[] index at or below the display (-1 none)
		int upperIndex = -1;         // trims[] index at or above the display
		double weight = 0.0;         // toward upper (0 = lower only)
		double displayPq = 0.0;      // 12-bit PQ code of the display peak
		const char* reason = "";
	};

	// The trim for a display peak in nits (> 0).
	Selection Select(const VpvDolbyVisionMetadata& dm, double displayPeakNits);

	// The output signal the trim works in.
	struct Signal
	{
		bool pq = true;              // PQ output (HDR); else a gamma signal
		double gamma = 2.2;          // gamma output: linear = v^gamma x peak nits
		// GEM-008 (Gemini colour-dv-hdr SHOULD-3): a BT.1886 or sRGB output uses its own curve
		// (ExtendedRange::DescribeTransfer, piecewise; BT.1886 b from libplacebo's linearize), not the pure power.
		// Power (the default) keeps the gamma above, bit-identical.
		ExtendedRange::Transfer transfer = { ExtendedRange::TransferKind::Power, 0.0f };
		double peakNits = 1000.0;    // the display peak (the trims' reference)
		double kr = 0.2627, kg = 0.6780, kb = 0.0593;   // luminance coefficients
	};

	// Review C4: the luminance coefficients of RGB primaries (CIE xy of red,
	// green, blue and white): row Y of the RGB -> XYZ matrix.
	void LuminanceWeights(const double red[2], const double green[2], const double blue[2],
		const double white[2], double& kr, double& kg, double& kb);

	double ToNits(double v, const Signal& s);
	double FromNits(double nits, const Signal& s);

	// The shoulder (review S3): x unchanged up to k = 2 - xMax, then
	// k + (1 - k)(2u - u^2), u = (x - k) / (2 (1 - k)): C1 at k, exactly 1 at
	// xMax (the value at the peak) with slope 0. xMax <= 1: identity.
	double Shoulder(double x, double xMax);

	// The CDL on t (PQ of the luminance over PQ of the peak). fadeT: the
	// offset's fade-in width in t (kOffsetFadePq / PQ(peak)). Continuous
	// through 0 (f(0) = 0), monotonic, continued with slope 1 above the peak.
	double Curve(double t, const Params& p, double fadeT);

	// One pixel of the output signal (r, g, b in place).
	void ApplyPixel(double rgb[3], const Params& p, const Signal& s, bool wtwExcessGamutCap = true, bool peakChannelGuard = true);

	std::string Describe(const Selection& s);
}
