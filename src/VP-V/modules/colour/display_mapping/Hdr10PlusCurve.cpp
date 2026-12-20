// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
/*
 * This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 3.
 * This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 * You should have received a copy of the GNU General Public License along with this program. If not, see < https://www.gnu.org/licenses/>.
 */

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <VP-V/modules/colour/display_mapping/Hdr10PlusCurve.h>
#include <VP-V/core/Ramp.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace Hdr10PlusCurve
{
	namespace
	{
		bool InUnit(double v)
		{
			return std::isfinite(v) && v >= 0.0 && v <= 1.0;
		}

		// C1 slope-matching first Bezier control point P[1] at the knee (mirrors
		// libplacebo st2094_intercept): equates linear slope Ky/Kx with the Bezier
		// right derivative ((1 - Ky) / (1 - Kx)) * N * P[1], clamped to [0, 1].
		double BezierIntercept(int degree, double kx, double ky)
		{
			if (degree <= 0)
				return 1.0;
			if (kx <= 0.0 || ky >= 1.0)
				return 1.0 / static_cast<double>(degree);
			const double slope = (ky / kx) * ((1.0 - kx) / (1.0 - ky));
			return RampMath::Clamp01(slope / static_cast<double>(degree));
		}

		// Derives smooth positive continuation slopes at x = 0 (BTB) and x = 1 (WTW)
		// from the piecewise-linear + Bernstein-Bezier derivatives.
		void ComputeBoundarySlopes(Curve& c)
		{
			const int degree = static_cast<int>(c.numAnchors) + 1;
			const double p1 = c.numAnchors > 0 ? c.anchors[0] : 1.0;
			const double pPrev = c.numAnchors > 0 ? c.anchors[c.numAnchors - 1] : 0.0;

			double s0 = 1.0;
			if (c.kneeX > 0.0)
				s0 = c.kneeY / c.kneeX;
			else
				s0 = (1.0 - c.kneeY) * static_cast<double>(degree) * p1;
			// Guard flat zero slope so sub-black (BTB) remains strictly ordered.
			c.slopeAtZero = (std::isfinite(s0) && s0 > 0.0) ? s0 : 1.0;

			double s1 = 1.0;
			if (c.kneeX < 1.0)
				s1 = ((1.0 - c.kneeY) / (1.0 - c.kneeX)) * static_cast<double>(degree) * (1.0 - pPrev);
			// Guard flat top (e.g. final anchor == 1.0) with degree-derived positive slope 1/N
			// so above-white (WTW) excursions stay strictly ordered without clipping.
			c.slopeAtOne = (std::isfinite(s1) && s1 > 0.0) ? s1 : (1.0 / static_cast<double>(degree));
		}

		// Enforces non-decreasing control-point order in [0, 1] after target adaptation
		// so Bernstein monotonicity B'(u) >= 0 holds unconditionally for every display peak.
		void EnforceMonotonicAnchors(double* anchors, uint8_t numAnchors)
		{
			double prev = 0.0;
			for (uint8_t i = 0; i < numAnchors; ++i)
			{
				anchors[i] = RampMath::Clamp01(anchors[i]);
				if (anchors[i] < prev)
					anchors[i] = prev;
				prev = anchors[i];
			}
		}

		// Builds a monotonic derived linear-luminance fallback Bezier OOTF when no
		// transmitted OOTF is present (or when transmitted OOTF was rejected).
		// Preserves exact 1:1 linear luminance up to the elementary display midpoint
		// (Ky = 1/2, Kx = (1/2) * D / S) and chooses Bezier degree N = clamp(ceil(slope), 2, 16)
		// with C1-matched P[1] = BezierIntercept(N, Kx, Ky) and P[2..N] = 1 (matching
		// libplacebo's st2094_40 fallback construction; zero arbitrary constants).
		void BuildDerivedFallbackOotf(Curve& c)
		{
			const double effSceneMin = c.displayMinNits > 0.0 ? c.sceneMinNits : 0.0;
			const double srcSpan = c.sceneMaxNits - effSceneMin;
			const double dstSpan = c.displayPeakNits - c.displayMinNits;
			const double ratio = (srcSpan > 0.0 && dstSpan > 0.0)
				? RampMath::Clamp01(dstSpan / srcSpan) : 1.0;

			c.kneeY = 0.5;
			c.kneeX = RampMath::Clamp01(c.kneeY * ratio);
			const double slope = (c.kneeX > 0.0 && c.kneeY < 1.0)
				? ((c.kneeY / c.kneeX) * ((1.0 - c.kneeX) / (1.0 - c.kneeY))) : 1.0;
			constexpr int kMaxDegree = static_cast<int>(SceneHdr10PlusOotf::kMaxAnchors) + 1;
			const double ceilSlope = std::isfinite(slope) ? std::ceil(slope) : 2.0;
			const int degree = !(ceilSlope > 2.0)
				? 2
				: (ceilSlope < static_cast<double>(kMaxDegree)
					? static_cast<int>(ceilSlope)
					: kMaxDegree);

			c.numAnchors = static_cast<uint8_t>(degree - 1);
			c.anchors[0] = BezierIntercept(degree, c.kneeX, c.kneeY);
			for (uint8_t i = 1; i < c.numAnchors; ++i)
				c.anchors[i] = 1.0;
			EnforceMonotonicAnchors(c.anchors, c.numAnchors);
			ComputeBoundarySlopes(c);
		}

		// Algebraically identical SMPTE ST 2084 PQ encoding rewritten so the argument p = (L/10000)^m1
		// appears only in the denominator: (c1 + c2*p)/(1 + c3*p) == a - b/(1 + c3*p) with a = c2/c3,
		// b = (c2 - c1*c3)/c3 > 0. This eliminates IEEE-754 quotient ULP reversals near flat Bezier
		// plateaus where both numerator and denominator grow simultaneously.
		double MonotonicPqFromNits(double nits)
		{
			if (!(nits > 0.0))
				return 0.0;
			constexpr double m1 = 2610.0 / 16384.0;
			constexpr double m2 = 2523.0 / 4096.0 * 128.0;
			constexpr double c1 = 3424.0 / 4096.0;
			constexpr double c2 = 2413.0 / 4096.0 * 32.0;
			constexpr double c3 = 2392.0 / 4096.0 * 32.0;
			constexpr double a = c2 / c3;
			constexpr double b = (c2 - c1 * c3) / c3;
			const double p = std::pow(nits / 10000.0, m1);
			const double r = a - b / (1.0 + c3 * p);
			return std::pow(r > 0.0 ? r : 0.0, m2);
		}
	}

	bool ValidateOotf(const SceneHdr10PlusOotf& ootf, std::string* reason)
	{
		auto fail = [&](const char* msg) {
			if (reason)
				*reason = msg;
			return false;
		};
		if (!ootf.present)
			return fail("ST 2094-40 OOTF not present");
		if (ootf.numAnchors > SceneHdr10PlusOotf::kMaxAnchors)
			return fail("num_bezier_curve_anchors exceeds 15");
		if (!std::isfinite(ootf.targetLuma) || ootf.targetLuma <= 0.0f || ootf.targetLuma > 10000.0f)
			return fail("targeted_system_display_maximum_luminance out of [0, 10000] nits");
		if (!InUnit(ootf.kneeX) || !InUnit(ootf.kneeY))
			return fail("knee_point out of [0, 1]");
		if (ootf.kneeX == 0.0f && ootf.kneeY > 0.0f)
			return fail("knee_point_x == 0 with non-zero knee_point_y violates OOTF(0) == 0");
		if (ootf.kneeX >= 1.0f && ootf.kneeY < 1.0f)
			return fail("knee_point_x == 1 with knee_point_y < 1 violates OOTF(1) == 1");

		double prev = 0.0;
		for (uint8_t i = 0; i < ootf.numAnchors; ++i)
		{
			const double a = static_cast<double>(ootf.anchors[i]);
			if (!InUnit(a))
				return fail("bezier_curve_anchors value out of [0, 1]");
			if (i > 0 && a < prev)
				return fail("non-monotonic Bezier control points");
			prev = a;
		}
		if (!ootf.monotonic)
			return fail("non-monotonic Bezier control points");
		if (reason)
			reason->clear();
		return true;
	}

	double EvaluateBezier(double u, const double* anchors, uint8_t numAnchors)
	{
		if (std::isnan(u) || u <= 0.0)
			return 0.0;
		if (u >= 1.0)
			return 1.0;

		const uint8_t count = !anchors ? 0
			: (numAnchors <= SceneHdr10PlusOotf::kMaxAnchors
				? numAnchors : SceneHdr10PlusOotf::kMaxAnchors);
		const int degree = static_cast<int>(count) + 1;

		// de Casteljau's algorithm on P_0 = 0, P_1..P_M = anchors[0..M-1], P_{M+1} = 1.
		double pts[SceneHdr10PlusOotf::kMaxAnchors + 2];
		pts[0] = 0.0;
		for (uint8_t i = 0; i < count; ++i)
			pts[i + 1] = anchors[i];
		pts[degree] = 1.0;

		const double oneMinusU = 1.0 - u;
		for (int r = 1; r <= degree; ++r)
		{
			for (int i = 0; i <= degree - r; ++i)
				pts[i] = oneMinusU * pts[i] + u * pts[i + 1];
		}
		return RampMath::Clamp01(pts[0]);
	}

	double Curve::EvaluateOotf(double x) const
	{
		// Non-finite NaN / -inf clamp to black 0.0; +inf passes through; finite BTB (< 0.0) and WTW (> 1.0) headroom stay intact.
		if (std::isnan(x) || (!std::isfinite(x) && x < 0.0))
			return 0.0;
		if (!std::isfinite(x))
			return x;
		if (identity)
			return x;
		if (x == 0.0)
			return 0.0;
		if (x == 1.0)
			return 1.0;
		if (x < 0.0)
			return slopeAtZero * x;
		if (x > 1.0)
			return 1.0 + slopeAtOne * (x - 1.0);
		if (kneeX > 0.0 && x < kneeX)
			return (kneeY / kneeX) * x;
		if (kneeX >= 1.0)
			return x;
		const double u = (x - kneeX) / (1.0 - kneeX);
		return kneeY + (1.0 - kneeY) * EvaluateBezier(u, anchors, numAnchors);
	}

	double Curve::MapNits(double nits) const
	{
		// Non-finite NaN / -inf clamp to black 0.0; finite BTB (< 0.0) and WTW (> sceneMaxNits) headroom stay intact.
		if (std::isnan(nits) || (!std::isfinite(nits) && nits < 0.0))
			return 0.0;
		if (!std::isfinite(nits))
			return nits;
		if (identity)
			return nits;
		// When the display black floor is 0 (infinite contrast), normalize from 0 so
		// dark values in [0, sceneMinNits) are never crushed flat to 0.
		const double effSceneMin = displayMinNits > 0.0 ? sceneMinNits : 0.0;
		const double srcSpan = sceneMaxNits - effSceneMin;
		const double dstSpan = displayPeakNits - displayMinNits;
		if (!(srcSpan > 0.0) || !(dstSpan > 0.0))
			return nits;

		if (nits < effSceneMin)
		{
			if (effSceneMin > 0.0)
			{
				// Both effSceneMin > 0 and displayMinNits > 0: strictly positive slope maps
				// [0, effSceneMin) smoothly to [0, displayMinNits) and preserves BTB (< 0).
				return nits * (displayMinNits / effSceneMin);
			}
			// BTB continuation below 0 cd/m^2 (CR:CO-C14).
			return displayMinNits + nits * (slopeAtZero * (dstSpan / srcSpan));
		}
		if (nits > sceneMaxNits)
		{
			// WTW continuation above sceneMaxNits (CR:CO-C14).
			return displayPeakNits + (nits - sceneMaxNits) * (slopeAtOne * (dstSpan / srcSpan));
		}
		const double x = (nits - effSceneMin) / srcSpan;
		return displayMinNits + dstSpan * EvaluateOotf(x);
	}

	double Curve::MapPq(double pq) const
	{
		// Non-finite NaN / -inf clamp to black 0.0; +inf passes through; finite BTB (< 0.0) and WTW (> 1.0) headroom stay intact.
		if (std::isnan(pq) || (!std::isfinite(pq) && pq < 0.0))
			return 0.0;
		if (!std::isfinite(pq))
			return pq;
		if (identity)
			return pq;
		const double nitsIn = pq < 0.0 ? -DvMath::NitsFromPq(-pq) : DvMath::NitsFromPq(pq);
		const double nitsOut = MapNits(nitsIn);
		if (nitsOut == 0.0)
			return 0.0;
		return nitsOut < 0.0 ? -MonotonicPqFromNits(-nitsOut) : MonotonicPqFromNits(nitsOut);
	}

	Curve Build(double sceneMinNits, double sceneMaxNits, const SceneHdr10PlusOotf* ootf,
		double displayMinNits, double displayPeakNits)
	{
		Curve c;
		c.sceneMinNits = sceneMinNits;
		c.sceneMaxNits = sceneMaxNits;
		c.displayMinNits = displayMinNits;
		c.displayPeakNits = displayPeakNits;

		// Validate any supplied OOTF first so malformed/non-monotonic control points
		// are always flagged visibly, even when the display peak covers the scene.
		bool hasValidOotf = false;
		if (ootf && ootf->present)
		{
			std::string ootfError;
			if (ValidateOotf(*ootf, &ootfError))
			{
				hasValidOotf = true;
				c.authoredTargetNits = static_cast<double>(ootf->targetLuma);
			}
			else
			{
				c.metadataValid = false;
				c.diagnosticReason = "HDR10+ OOTF invalid (" + ootfError + "): using derived monotonic fallback curve";
			}
		}

		if (!std::isfinite(sceneMinNits) || !std::isfinite(sceneMaxNits) ||
			!std::isfinite(displayMinNits) || !std::isfinite(displayPeakNits) ||
			sceneMinNits < 0.0 || sceneMaxNits < 0.0 || displayMinNits < 0.0 ||
			!(displayPeakNits > displayMinNits))
		{
			c.identity = true;
			c.metadataValid = false;
			if (c.diagnosticReason.empty())
				c.diagnosticReason = "degenerate scene or target display luminance bounds";
			return c;
		}

		c.sMin = DvMath::PqFromNits(sceneMinNits);
		c.sMax = DvMath::PqFromNits(sceneMaxNits);
		c.tMin = DvMath::PqFromNits(displayMinNits);
		c.tMax = DvMath::PqFromNits(displayPeakNits);

		// Identity guarantee: when target display peak >= scene peak (including valid
		// ultra-dark / fade-to-black frames where 0 <= sceneMaxNits <= sceneMinNits),
		// no highlight compression is needed (zero unnecessary darkening).
		if (displayPeakNits >= sceneMaxNits)
		{
			c.identity = true;
			return c;
		}

		if (!(sceneMaxNits > sceneMinNits))
		{
			c.identity = true;
			c.metadataValid = false;
			if (c.diagnosticReason.empty())
				c.diagnosticReason = "degenerate scene luminance bounds";
			return c;
		}

		if (!(c.sMax > c.sMin) || !(c.tMax > c.tMin))
		{
			c.identity = true;
			return c;
		}

		c.identity = false;

		if (hasValidOotf)
		{
			double kx = static_cast<double>(ootf->kneeX);
			double ky = static_cast<double>(ootf->kneeY);
			const uint8_t n = ootf->numAnchors;
			const int degree = static_cast<int>(n) + 1;
			const double D = displayPeakNits;
			const double S = sceneMaxNits;
			const double rawTarget = static_cast<double>(ootf->targetLuma);
			const double T = (rawTarget > 0.0)
				? (rawTarget < sceneMinNits ? sceneMinNits : (rawTarget > S ? S : rawTarget))
				: D;

			c.usedTransmittedOotf = true;
			c.numAnchors = n;
			for (uint8_t i = 0; i < n; ++i)
				c.anchors[i] = static_cast<double>(ootf->anchors[i]);

			// Target-display adaptation in LINEAR LUMINANCE (cd/m^2) per SMPTE ST 2094-40
			// s10.2 / Annex A-B and libplacebo st2094_40:
			//   - D == T: exact transmitted Basis OOTF.
			//   - D < T: scale down knee by u = D / T, raise knee slope toward 1:1 bounded
			//     by beta / (beta + 1) so P[1] <= 1, and adapt P[1] via C1 BezierIntercept
			//     (matching the kx -> 0+ limit continuously when kx == 0).
			//   - D > T (with kx < 1): linearly interpolate in remaining headroom
			//     w = (S - D) / (S - T) from Basis OOTF (w = 1) to linear identity (w = 0 at D == S),
			//     weighting the normalized Bernstein span by physical above-knee ratio
			//     wSpan = w * T * (1 - kyBasis) / (D * (1 - ky)) and preserving any Basis C1 offset.
			if (D < T && T > 0.0)
			{
				const double u = RampMath::Clamp01(D / T);
				const double kxBasis = kx;
				const double kyBasis = ky;
				kx *= u;
				ky *= u;
				const double beta = kx < 1.0 ? (static_cast<double>(degree) * kx / (1.0 - kx)) : static_cast<double>(degree);
				const double kxy = (std::min)(kx * (S / D), beta / (beta + 1.0));
				ky = RampMath::Mix(kxy, ky, u);
				if (kxBasis >= 1.0)
				{
					const double p1 = kx > 0.0 ? BezierIntercept(degree, kx, ky) : RampMath::Clamp01((S / D) / degree);
					for (uint8_t i = 0; i < n; ++i)
						c.anchors[i] = p1 + (1.0 - p1) * (static_cast<double>(i) / n);
				}
				for (uint8_t i = 1; kxBasis < 1.0 && i < n; ++i)
					c.anchors[i] = RampMath::Mix(1.0, c.anchors[i], u);
				if (kxBasis < 1.0 && n > 0)
				{
					if (kx > 0.0)
					{
						const double p1BasisC1 = BezierIntercept(degree, kxBasis, kyBasis);
						const double p1TargetC1 = BezierIntercept(degree, kx, ky);
						c.anchors[0] = RampMath::Clamp01(p1TargetC1 + u * (c.anchors[0] - p1BasisC1));
					}
					else
					{
						c.anchors[0] = RampMath::Mix(RampMath::Clamp01((S / D) / static_cast<double>(degree)), c.anchors[0], u);
					}
				}
				EnforceMonotonicAnchors(c.anchors, n);
			}
			else if (D > T && S > T && kx < 1.0)
			{
				const double w = RampMath::Clamp01((S - D) / (S - T));
				const double kyBasis = ky;
				const double kyScaled = ky * (T / D);
				const double beta = static_cast<double>(degree) * kx / (1.0 - kx);
				const double kxy = RampMath::Clamp01((std::min)(kx * (S / D), beta / (beta + 1.0)));
				ky = RampMath::Mix(kxy, kyScaled, w);
				const double denom = D * (1.0 - ky);
				const double wSpan = denom > 0.0
					? RampMath::Clamp01((w * T * (1.0 - kyBasis)) / denom) : 0.0;
				for (uint8_t i = 1; i < n; ++i)
				{
					const double linAnchor = static_cast<double>(i + 1) / static_cast<double>(degree);
					c.anchors[i] = RampMath::Mix(linAnchor, c.anchors[i], wSpan);
				}
				if (n > 0)
				{
					const double p1BasisC1 = BezierIntercept(degree, kx, kyBasis);
					const double p1TargetC1 = BezierIntercept(degree, kx, ky);
					c.anchors[0] = RampMath::Clamp01(p1TargetC1 + wSpan * (c.anchors[0] - p1BasisC1));
				}
				EnforceMonotonicAnchors(c.anchors, n);
			}

			c.kneeX = RampMath::Clamp01(kx);
			c.kneeY = RampMath::Clamp01(ky);
			ComputeBoundarySlopes(c);
		}
		else
		{
			BuildDerivedFallbackOotf(c);
		}
		return c;
	}

	Curve ForMetadata(const Hdr10PlusMetadata& meta, double displayMinNits, double displayPeakNits,
		double masteringMinNits, double masteringPeakNits)
	{
		SceneDescriptor staticBase;
		if (masteringPeakNits > 0.0)
			staticBase.mastering.peak = SceneLuminance::FromNits(static_cast<float>(masteringPeakNits));
		if (masteringMinNits > 0.0)
			staticBase.mastering.min = SceneLuminance::FromNits(static_cast<float>(masteringMinNits));
		const SceneDescriptor scene = SceneDescriptorParsers::FromHdr10Plus(meta, staticBase);
		return ForScene(scene, displayMinNits, displayPeakNits);
	}

	Curve ForScene(const SceneDescriptor& scene, double displayMinNits, double displayPeakNits)
	{
		const double sceneMinNits = scene.mastering.min.present
			? static_cast<double>(scene.mastering.min.nits) : 0.0;
		double sceneMaxNits = 0.0;
		bool peakFromStaticFallback = false;
		if (scene.valid && scene.sceneMax.present && scene.sceneMax.nits > 0.0f)
		{
			sceneMaxNits = static_cast<double>(scene.sceneMax.nits);
		}
		else
		{
			if (scene.source == SceneMetadataSource::Hdr10Plus && scene.valid)
				peakFromStaticFallback = true;
			if (scene.maxCll.present && scene.maxCll.nits > 0.0f)
				sceneMaxNits = static_cast<double>(scene.maxCll.nits);
			else if (scene.mastering.peak.present && scene.mastering.peak.nits > 0.0f)
				sceneMaxNits = static_cast<double>(scene.mastering.peak.nits);
		}

		const SceneHdr10PlusOotf* ootf = (scene.valid && scene.hdr10PlusOotf.present)
			? &scene.hdr10PlusOotf : nullptr;
		Curve c = Build(sceneMinNits, sceneMaxNits, ootf, displayMinNits, displayPeakNits);
		if (!scene.valid)
		{
			c.metadataValid = false;
			if (c.diagnosticReason.empty())
				c.diagnosticReason = "HDR10+ dynamic metadata invalid";
		}
		else if (!scene.hdr10PlusOotf.monotonic)
		{
			c.metadataValid = false;
			if (c.diagnosticReason.empty())
				c.diagnosticReason = "HDR10+ OOTF invalid (out-of-range or non-monotonic control points): using derived monotonic fallback curve";
		}
		else if (peakFromStaticFallback)
		{
			c.metadataValid = false;
			if (c.diagnosticReason.empty())
				c.diagnosticReason = sceneMaxNits > 0.0
					? "HDR10+ maxSCL and percentiles are all zero: falling back to static mastering peak"
					: "HDR10+ maxSCL, percentiles, and static mastering peak are all zero";
		}
		return c;
	}

	double LutInterpolationError(const Curve& curve, size_t size)
	{
		if (curve.identity || size < 2 ||
			!std::isfinite(curve.sMin) || !std::isfinite(curve.sMax) ||
			!std::isfinite(curve.tMin) || !std::isfinite(curve.tMax) ||
			!(curve.sMax > curve.sMin))
			return 0.0;
		// Match Hdr10PlusCurve::Function() which declares g.scaling = PL_HDR_NITS:
		// libplacebo samples the 1D LUT uniformly in linear nits, not PQ.
		const double nMin = DvMath::NitsFromPq(curve.sMin);
		const double nMax = DvMath::NitsFromPq(curve.sMax);
		const double nSpan = nMax - nMin;
		if (!std::isfinite(nMin) || !std::isfinite(nMax) || !std::isfinite(nSpan) || !(nSpan > 0.0))
			return 0.0;
		std::vector<double> lut(size);
		for (size_t i = 0; i < size; ++i)
		{
			const double nits = nMin + nSpan * static_cast<double>(i) / static_cast<double>(size - 1);
			lut[i] = DvMath::NitsFromPq(curve.MapPq(DvMath::PqFromNits(nits)));
			if (!std::isfinite(lut[i]))
				return 0.0;
		}
		const double firstRaw = std::ceil(curve.sMin * DmCurve::kCodeScale);
		const double lastRaw = std::floor(curve.sMax * DmCurve::kCodeScale);
		if (!std::isfinite(firstRaw) || !std::isfinite(lastRaw))
			return 0.0;
		const long maxCode = static_cast<long>(DmCurve::kCodeScale);
		const long first = firstRaw < 0.0 ? 0L : (firstRaw > DmCurve::kCodeScale ? maxCode + 1L : static_cast<long>(firstRaw));
		const long last = lastRaw < 0.0 ? -1L : (lastRaw > DmCurve::kCodeScale ? maxCode : static_cast<long>(lastRaw));
		double worst = 0.0;
		for (long code = first; code <= last; ++code)
		{
			const double x = static_cast<double>(code) / DmCurve::kCodeScale;
			const double xNits = DvMath::NitsFromPq(x);
			double pos = (xNits - nMin) / nSpan * static_cast<double>(size - 1);
			if (pos < 0.0) pos = 0.0;
			size_t i = static_cast<size_t>(pos);
			if (i >= size - 1) i = size - 2;
			const double f = pos - static_cast<double>(i);
			const double interpNits = lut[i] + (lut[i + 1] - lut[i]) * f;
			const double interpolated = DvMath::PqFromNits(interpNits);
			const double exact = curve.MapPq(x);
			if (std::isfinite(interpolated) && std::isfinite(exact))
				worst = (std::max)(worst, std::fabs(interpolated - exact) * DmCurve::kCodeScale);
		}
		return worst;
	}

	DmCurve::LutChoice ChooseLutSize(const Curve& curve, double maxErrorCodes)
	{
		DmCurve::LutChoice choice;
		if (curve.identity ||
			!std::isfinite(curve.sMin) || !std::isfinite(curve.sMax) ||
			!std::isfinite(curve.tMin) || !std::isfinite(curve.tMax) ||
			!(curve.sMax > curve.sMin))
			return choice;
		const double span = curve.sMax - curve.sMin;
		if (!std::isfinite(span) || !(span > 0.0))
			return choice;
		for (size_t size : DmCurve::Candidates())
		{
			choice.size = size;
			choice.errorCodes = LutInterpolationError(curve, size);
			if (choice.errorCodes <= maxErrorCodes)
				return choice;
		}
		choice.withinBudget = false;
		return choice;
	}
}
