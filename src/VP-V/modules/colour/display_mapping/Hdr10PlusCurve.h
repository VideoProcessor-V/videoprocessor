// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
/*
 * This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 3.
 * This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 * You should have received a copy of the GNU General Public License along with this program. If not, see < https://www.gnu.org/licenses/>.
 */

#pragma once

// C++14/17 compatible SMPTE ST 2094-40 (HDR10+) linear-luminance Bezier OOTF
// evaluator and target-display adaptation (SMPTE ST 2094-40 s6.2.4, s10.2,
// Annex A & B), reusing DvMath.h PQ conversions and DmCurve.h LUT-size measurement.
//
// Per SMPTE ST 2094-40 and libplacebo's pl_tone_map_st2094_40 (PL_HDR_NITS),
// knee_point_x, knee_point_y, and bezier_curve_anchors[0..M-1] are normalized
// linear-luminance coordinates (x = L_in / L_sceneMax, y = L_out / L_target).
//
// Invariants:
//   - EvaluateOotf(0) == 0, EvaluateOotf(1) == 1, strictly non-decreasing on [0, 1].
//   - Non-monotonic or out-of-range Bezier control points are explicitly flagged
//     (metadataValid == false, non-empty diagnosticReason) and never applied raw.
//   - Reduces to exact identity when displayPeakNits >= sceneMaxNits.
//   - Smooth positive-slope BTB (< 0) and WTW (> 1) continuation outside [0, 1]
//     (preserves extended range per CR:CO-C14).

#include <VP-V/core/lib/Hdr10PlusMetadata.h>
#include <VP-V/core/lib/SceneDescriptor.h>
#include <VP-V/modules/colour/display_mapping/DmCurve.h>
#include <VP-V/modules/colour/display_mapping/DvMath.h>

#include <cstddef>
#include <cstdint>
#include <string>

namespace Hdr10PlusCurve
{
	struct Curve
	{
		bool identity = true;
		bool metadataValid = true;
		bool usedTransmittedOotf = false;
		std::string diagnosticReason;

		double sMin = 0.0;              // source black floor (PQ, 0..1)
		double sMax = 1.0;              // source scene peak (PQ, 0..1)
		double tMin = 0.0;              // target display black floor (PQ, 0..1)
		double tMax = 1.0;              // target display peak (PQ, 0..1)
		double sceneMinNits = 0.0;      // source black floor (cd/m^2)
		double sceneMaxNits = 0.0;      // source scene peak (cd/m^2)
		double displayMinNits = 0.0;    // target display black floor (cd/m^2)
		double displayPeakNits = 0.0;   // target display peak (cd/m^2)
		double authoredTargetNits = 0.0;

		// Adapted ST 2094-40 normalized linear-luminance OOTF on [0, 1].
		double kneeX = 0.0;
		double kneeY = 0.0;
		uint8_t numAnchors = 0;
		double anchors[SceneHdr10PlusOotf::kMaxAnchors] = {};
		double slopeAtZero = 1.0;       // smooth positive BTB extension slope
		double slopeAtOne = 1.0;        // smooth positive WTW extension slope

		// Evaluates the normalized linear-luminance OOTF f(x): f(0) == 0, f(1) == 1,
		// non-decreasing on [0, 1], with smooth positive-slope linear continuation
		// for x < 0 (BTB) and x > 1 (WTW).
		double EvaluateOotf(double x) const;

		// Maps linear luminance in cd/m^2 (including BTB < 0 and WTW > sceneMaxNits).
		double MapNits(double nits) const;

		// Maps an ST 2084 PQ code value (including BTB < 0 and WTW > sMax) to target PQ
		// by converting PQ -> linear cd/m^2 -> MapNits -> PQ via DvMath.
		double MapPq(double pq) const;
	};

	// Validates an ST 2094-40 Bezier OOTF (bounds, finiteness, anchor count <= 15,
	// and non-decreasing control-point order guaranteeing Bernstein monotonicity).
	// Returns false with a human-readable diagnostic reason on any violation.
	bool ValidateOotf(const SceneHdr10PlusOotf& ootf, std::string* reason = nullptr);

	// Exact de Casteljau evaluation of the 1-D Bernstein-Bezier curve of degree
	// N = numAnchors + 1 with P_0 = 0, P_k = anchors[k - 1], P_N = 1 on u in [0, 1].
	double EvaluateBezier(double u, const double* anchors, uint8_t numAnchors);

	// Builds an adapted linear-luminance ST 2094-40 tone-mapping curve from scene
	// luminance bounds, optional transmitted Bezier OOTF, and target display bounds (cd/m^2).
	Curve Build(double sceneMinNits, double sceneMaxNits, const SceneHdr10PlusOotf* ootf,
		double displayMinNits, double displayPeakNits);

	// Convenience builder directly from Hdr10PlusMetadata.
	Curve ForMetadata(const Hdr10PlusMetadata& meta, double displayMinNits, double displayPeakNits,
		double masteringMinNits = 0.0, double masteringPeakNits = 0.0);

	// Convenience builder directly from a SceneDescriptor (Hdr10Plus or Measured).
	Curve ForScene(const SceneDescriptor& scene, double displayMinNits, double displayPeakNits);

	// Measures worst-case 12-bit code LUT interpolation error (reusing DmCurve::kCodeScale).
	double LutInterpolationError(const Curve& curve, size_t size);

	// Selects the smallest DmCurve::Candidates() LUT size meeting maxErrorCodes.
	DmCurve::LutChoice ChooseLutSize(const Curve& curve, double maxErrorCodes = DmCurve::kMaxErrorCodes);
}

#if defined(LIBPLACEBO_TONE_MAPPING_H_) && defined(LIBPLACEBO_SHADERS_COLORSPACE_H_)
namespace Hdr10PlusCurve
{
	void MapLut(float* lut, const struct pl_tone_map_params* params);
	const pl_tone_map_function& Function();
}
#endif
