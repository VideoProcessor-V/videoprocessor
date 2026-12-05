// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// SW-COLOUR SCO-C-8 test support (tests only): the frozen e25669215 DV trims CPU mirrors (DvDisplayMapping.cpp
// DolbyVisionTrims::ApplyPixel :155-208, DvTrimSelection::ApplyPixel :597-663, DvDolbyStyle::ApplyPixelIctcp
// :881-960) and the owner-approved above-white rule (OQ-1 YES, sw-colour-spec.md), shared by the CPU mirror tests
// (DvTrimsAboveWhiteTests.cpp) and the WARP shader test (SdrToneShapeHookTests.cpp). Helpers the contract leaves
// unchanged are called from production.
#include <VP-V/modules/colour/display_mapping/DolbyVisionTrims.h>
#include <VP-V/modules/colour/display_mapping/DvDolbyStyle.h>
#include <VP-V/modules/colour/display_mapping/DvHostFidelity.h>
#include <VP-V/modules/colour/display_mapping/DvTrimSelection.h>
#include <VP-V/modules/input/signal/DvFidelityMetadata.h>

#include <cmath>

namespace DvTrimsContractRef
{
	using DolbyVisionTrims::Params;
	using DolbyVisionTrims::Signal;

	// ---- frozen base (e25669215), L2 RGB: DvDisplayMapping.cpp DolbyVisionTrims::Shoulder / Curve / ApplyPixel
	namespace BaseL2
	{
		inline double Shoulder(double x, double xMax)
		{
			if (xMax <= 1.0)
				return x;
			const double k = 2.0 - xMax;
			if (x <= k)
				return x;
			const double u = DolbyVisionTrims::Clamp((x - k) / (2.0 * (1.0 - k)), 0.0, 1.0);
			return k + (1.0 - k) * (2.0 * u - u * u);
		}

		inline double Curve(double t, const Params& p, double fadeT)
		{
			const double inside = t < 1.0 ? t : 1.0;
			const double fade = fadeT > 0.0 ? DolbyVisionTrims::Clamp(inside / fadeT, 0.0, 1.0) : 1.0;
			double v = inside * p.slope + p.offset * fade;
			v = Shoulder(v < 0.0 ? 0.0 : v, p.slope + p.offset);
			v = std::pow(DolbyVisionTrims::Clamp(v, 0.0, 1.0), p.power);
			return t > 1.0 ? v + (t - 1.0) : v;
		}

		inline void ApplyPixel(double rgb[3], const Params& p, const Signal& s)
		{
			using namespace DolbyVisionTrims;
			double L[3];
			for (int c = 0; c < 3; ++c)
				L[c] = ToNits(rgb[c], s);
			const double Y = s.kr * L[0] + s.kg * L[1] + s.kb * L[2];
			if (!(Y > 0.0))
				return;
			const double peakPq = PqFromNits(s.peakNits);
			const double t = PqFromNits(Y) / peakPq;
			const double t2 = BaseL2::Curve(t, p, kOffsetFadePq / peakPq);   // qualified: ADL would also find production's
			const double Y2 = NitsFromPq(t2 * peakPq);
			const double r = Y2 / Y;
			double chromaScale = 1.0;
			if (p.chromaWeight != 0.0)
				chromaScale = std::pow(r > 1e-6 ? r : 1e-6, p.chromaWeight);
			const double sat = Clamp(p.saturationGain * chromaScale, 0.0, 2.0);
			const double yNear = NitsFromPq(kNearBlackPq);
			const double w = Clamp((Y - yNear) / yNear, 0.0, 1.0);
			const double additive = 1.0 + (sat - 1.0) * Clamp(Y / yNear, 0.0, 1.0);
			const double multiplicative = sat * (r < kMaxChromaRatio ? r : kMaxChromaRatio);
			double gain = additive + (multiplicative - additive) * w;
			for (int c = 0; c < 3; ++c)
				if (gain > 1.0 && L[c] >= 0.0 && L[c] < Y)
				{
					const double limit = Y2 / (Y - L[c]);
					gain = gain < limit ? gain : (limit > 1.0 ? limit : 1.0);
				}
			for (int c = 0; c < 3; ++c)
				rgb[c] = FromNits(Y2 + gain * (L[c] - Y), s);
		}
	}

	// ---- frozen base (e25669215), L8 RGB: DvDisplayMapping.cpp DvTrimSelection::ApplyPixel (helpers from production)
	namespace BaseL8
	{
		inline void ApplyPixel(double rgb[3], const DvTrimSelection::ExtParams& p, const Signal& s)
		{
			using namespace DvTrimSelection;
			if (ExtrasNeutral(p))
			{
				BaseL2::ApplyPixel(rgb, p.base, s);
				return;
			}
			double L[3];
			for (int c = 0; c < 3; ++c)
				L[c] = DolbyVisionTrims::ToNits(rgb[c], s);
			const double Y = s.kr * L[0] + s.kg * L[1] + s.kb * L[2];
			if (!(Y > 0.0))
				return;
			const double peakPq = DolbyVisionTrims::PqFromNits(s.peakNits);
			const double t = DolbyVisionTrims::PqFromNits(Y) / peakPq;
			const double t2 = Curve(t, p, DolbyVisionTrims::kOffsetFadePq / peakPq);
			const double Y2 = DolbyVisionTrims::NitsFromPq(t2 * peakPq);
			const double r = Y2 / Y;
			double C[3] = { L[0] - Y, L[1] - Y, L[2] - Y };
			double hueSat = 1.0;
			const bool rotate = !HueVectorNeutral(p);
			bool rotated = false;
			double x = 0.0, y = 0.0, degrees = 0.0;
			if ((rotate || !SatVectorNeutral(p)) && HueOf(C, x, y, degrees))
			{
				if (!SatVectorNeutral(p))
					hueSat = HueInterp(p.saturation, degrees);
				const double turn = rotate ? HueInterp(p.hueDegrees, degrees) : 0.0;
				if (turn != 0.0)
				{
					const double a = turn * kPi / 180.0, ca = std::cos(a), sa = std::sin(a);
					const double x2 = x * ca - y * sa, y2 = x * sa + y * ca;
					const double m = (C[0] + C[1] + C[2]) / 3.0;
					C[0] = m + 2.0 / 3.0 * x2;
					C[1] = m - x2 / 3.0 + y2 / 1.73205080756887729353;
					C[2] = m - x2 / 3.0 - y2 / 1.73205080756887729353;
					const double d = s.kr * C[0] + s.kg * C[1] + s.kb * C[2];
					for (int c = 0; c < 3; ++c)
						C[c] -= d;
					rotated = true;
				}
			}
			double chromaScale = 1.0;
			if (p.base.chromaWeight != 0.0)
				chromaScale = std::pow(r > 1e-6 ? r : 1e-6, p.base.chromaWeight);
			const double sat = DolbyVisionTrims::Clamp(p.base.saturationGain * hueSat * chromaScale, 0.0, 2.0);
			const double yNear = DolbyVisionTrims::NitsFromPq(DolbyVisionTrims::kNearBlackPq);
			const double w = DolbyVisionTrims::Clamp((Y - yNear) / yNear, 0.0, 1.0);
			const double additive = 1.0 + (sat - 1.0) * DolbyVisionTrims::Clamp(Y / yNear, 0.0, 1.0);
			const double multiplicative = sat * (r < DolbyVisionTrims::kMaxChromaRatio ? r : DolbyVisionTrims::kMaxChromaRatio);
			double gain = additive + (multiplicative - additive) * w;
			for (int c = 0; c < 3; ++c)
				if (L[c] >= 0.0 && C[c] < 0.0)
				{
					const double limit = Y2 / -C[c];
					if (rotated)
						gain = gain < limit ? gain : limit;
					else if (gain > 1.0)
						gain = gain < limit ? gain : (limit > 1.0 ? limit : 1.0);
				}
			for (int c = 0; c < 3; ++c)
				rgb[c] = DolbyVisionTrims::FromNits(Y2 + gain * C[c], s);
		}
	}

	// ---- frozen base (e25669215), ICtCp: DvDisplayMapping.cpp DvDolbyStyle::ApplyPixelIctcp (helpers from production).
	// `remainder`: false = the base; true = the contract above white ((Ct, Cp) / t trimmed, the rest unchanged).
	// `bisected` (optional) reports whether the out-of-gamut bisection ran.
	inline void IctcpPixel(double rgb[3], const DvTrimSelection::ExtParams& p, const DvDolbyStyle::IctcpSignal& is,
		const DvDolbyStyle::Curve* toneCurve, bool ictcpHue, bool remainder, bool* bisected = nullptr)
	{
		const Signal& s = is.signal;
		double L[3], pos[3], carry[3];
		for (int c = 0; c < 3; ++c)
		{
			L[c] = DolbyVisionTrims::ToNits(rgb[c], s);
			pos[c] = L[c] > 0.0 ? L[c] : 0.0;
			carry[c] = L[c] - pos[c];
		}
		if (bisected)
			*bisected = false;
		if (!(pos[0] + pos[1] + pos[2] > 0.0))
			return;
		double ictcp[3];
		DvDolbyStyle::ToIctcp(pos, is.toLms, ictcp);
		if (!(ictcp[0] > 0.0))
			return;
		const double peakPq = DolbyVisionTrims::PqFromNits(s.peakNits);
		const double t = ictcp[0] / peakPq;
		const double t2 = DvTrimSelection::Curve(t, p, DolbyVisionTrims::kOffsetFadePq / peakPq);
		const double I2 = t2 * peakPq;
		double hueSat = 1.0, deltaRad = 0.0;
		const bool sat = !DvTrimSelection::SatVectorNeutral(p), rotate = !DvTrimSelection::HueVectorNeutral(p);
		if (ictcpHue)
			DvFidelity::IctcpHueEval(ictcp[1], ictcp[2], p.saturation, p.hueDegrees, sat, rotate, hueSat, deltaRad);
		else
			DvHostFidelity::RgbHexagonHueEval(pos, s.kr, s.kg, s.kb, p.saturation, p.hueDegrees, sat, rotate, hueSat, deltaRad);
		double ratio = I2 / ictcp[0];
		if (toneCurve)
		{
			const DvFidelity::ToneCurveParams tc = toneCurve->ToToneCurveParams();
			ratio = DvFidelity::ChromaWeightRatio(ictcp[0], I2, &tc);
		}
		double chromaScale = 1.0;
		if (p.base.chromaWeight != 0.0)
			chromaScale = std::pow(ratio > 1e-6 ? ratio : 1e-6, p.base.chromaWeight);
		const double gain = DolbyVisionTrims::Clamp(p.base.saturationGain * hueSat * chromaScale, 0.0, 2.0);
		// The split only above white; at or below it every expression is the base's own (no "+ 0.0", which could
		// turn a -0.0 into +0.0 and break the bit-identity comparison).
		const bool split = remainder && t > 1.0;
		const double ctIn = split ? ictcp[1] / t : ictcp[1], cpIn = split ? ictcp[2] / t : ictcp[2];
		const double exCt = split ? ictcp[1] - ctIn : 0.0, exCp = split ? ictcp[2] - cpIn : 0.0;
		const double ca = std::cos(deltaRad), sa = std::sin(deltaRad);
		const double ct = ctIn * ca - cpIn * sa, cp = ctIn * sa + cpIn * ca;
		auto chroma = [split](double c, double scale, double excess) { return split ? c * scale + excess : c * scale; };
		double k = gain, out[3];
		{
			const double v[3] = { I2, chroma(ct, k, exCt), chroma(cp, k, exCp) };
			DvDolbyStyle::FromIctcp(v, is.fromLms, out);
		}
		const double tolerance = -DvDolbyStyle::kBelowTolerance * (pos[0] + pos[1] + pos[2]);
		auto outOfGamut = [tolerance](const double* o)
		{
			bool below = false;
			for (int c = 0; c < 3; ++c)
				below = below || !(o[c] >= tolerance);
			return below;
		};
		if (outOfGamut(out))
		{
			if (bisected)
				*bisected = true;
			double lo = 0.0, hi = k, best[3], cand[3];
			{
				const double g[3] = { I2, exCt, exCp };
				DvDolbyStyle::FromIctcp(g, is.fromLms, best);
			}
			for (int iter = 0; iter < 10; ++iter)
			{
				const double mid = 0.5 * (lo + hi);
				const double v[3] = { I2, chroma(ct, mid, exCt), chroma(cp, mid, exCp) };
				DvDolbyStyle::FromIctcp(v, is.fromLms, cand);
				if (!outOfGamut(cand))
				{
					lo = mid;
					for (int c = 0; c < 3; ++c) best[c] = cand[c];
				}
				else
					hi = mid;
			}
			for (int c = 0; c < 3; ++c) out[c] = best[c];
		}
		for (int c = 0; c < 3; ++c)
			rgb[c] = DolbyVisionTrims::FromNits((out[c] > 0.0 ? out[c] : 0.0) + carry[c], s);
	}

	// ---- the contract above white, RGB (L2 and L8 share it for unrotated pixels): Y2 + gain * C_in + C_ex.
	// `gain` is the base's own gain without the limit loop; `loopIdle` reports that the loop could not change it
	// under either reading (C or C_in), i.e. the expected value does not depend on how the loop is written.
	struct RgbSplit
	{
		double L[3] = {};
		double Y = 0.0, Y2 = 0.0, t = 0.0, Yw = 0.0, gain = 0.0;
		bool loopIdle = true;
	};

	inline RgbSplit Analyse(const double rgb[3], const Signal& s, double satTimesHue, double chromaWeight,
		double (*curve)(double, const void*, double), const void* params)
	{
		RgbSplit a;
		for (int c = 0; c < 3; ++c)
			a.L[c] = DolbyVisionTrims::ToNits(rgb[c], s);
		a.Y = s.kr * a.L[0] + s.kg * a.L[1] + s.kb * a.L[2];
		const double peakPq = DolbyVisionTrims::PqFromNits(s.peakNits);
		a.Yw = DolbyVisionTrims::NitsFromPq(peakPq);
		a.t = DolbyVisionTrims::PqFromNits(a.Y) / peakPq;
		a.Y2 = DolbyVisionTrims::NitsFromPq(curve(a.t, params, DolbyVisionTrims::kOffsetFadePq / peakPq) * peakPq);
		const double r = a.Y2 / a.Y;
		const double chromaScale = chromaWeight != 0.0 ? std::pow(r > 1e-6 ? r : 1e-6, chromaWeight) : 1.0;
		const double sat = DolbyVisionTrims::Clamp(satTimesHue * chromaScale, 0.0, 2.0);
		const double yNear = DolbyVisionTrims::NitsFromPq(DolbyVisionTrims::kNearBlackPq);
		const double w = DolbyVisionTrims::Clamp((a.Y - yNear) / yNear, 0.0, 1.0);
		const double additive = 1.0 + (sat - 1.0) * DolbyVisionTrims::Clamp(a.Y / yNear, 0.0, 1.0);
		const double multiplicative = sat * (r < DolbyVisionTrims::kMaxChromaRatio ? r : DolbyVisionTrims::kMaxChromaRatio);
		a.gain = additive + (multiplicative - additive) * w;
		const double share = a.Yw / a.Y;
		for (int c = 0; c < 3; ++c)
		{
			const double C = a.L[c] - a.Y;
			if (a.gain > 1.0 && a.L[c] >= 0.0 && C < 0.0)
				a.loopIdle = a.loopIdle && a.Y2 / -C >= a.gain && a.Y2 / -(C * share) >= a.gain;
		}
		return a;
	}

	inline void ContractRgbNits(const RgbSplit& a, double outNits[3])
	{
		const double share = a.Yw / a.Y;
		for (int c = 0; c < 3; ++c)
		{
			const double C = a.L[c] - a.Y;
			const double cIn = C * share;
			outNits[c] = a.Y2 + a.gain * cIn + (C - cIn);
		}
	}

	inline double L2CurveThunk(double t, const void* p, double fadeT)
	{
		return BaseL2::Curve(t, *static_cast<const Params*>(p), fadeT);
	}

	inline double L8CurveThunk(double t, const void* p, double fadeT)
	{
		return DvTrimSelection::Curve(t, *static_cast<const DvTrimSelection::ExtParams*>(p), fadeT);
	}

	inline Signal PqSignal(double peakNits)
	{
		Signal s;
		s.pq = true;
		s.peakNits = peakNits;
		s.kr = 0.2627;
		s.kg = 0.6780;
		s.kb = 0.0593;
		return s;
	}

	inline Signal GammaSignal(double peakNits)
	{
		Signal s;
		s.pq = false;
		s.gamma = 2.4;
		s.peakNits = peakNits;
		s.kr = 0.2126;
		s.kg = 0.7152;
		s.kb = 0.0722;
		return s;
	}
}
