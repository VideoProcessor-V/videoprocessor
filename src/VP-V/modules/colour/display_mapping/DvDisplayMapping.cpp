// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Out-of-line implementations for DolbyVisionTrims, DvTrimSelection, DvDolbyStyle,
// DmCurve, and DvHostStage.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <pch.h>
#include <VP-V/core/LumaWeights.h>
#include <VP-V/modules/colour/display_mapping/DvHostStage.h>
#include <VP-V/modules/input/signal/DvFallbacks.h>
#include <vprenderer/DolbyVisionLuminancePolicy.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace DolbyVisionTrims
{
	Params Decode(const VpvDolbyVisionMetadata::Trim& trim)
	{
		auto code = [](uint16_t c) { return static_cast<double>(c > 4095 ? 4095 : c); };
		Params p;
		p.slope = Clamp(code(trim.slope) / 4096.0 + 0.5, 0.5, 1.5);
		p.offset = Clamp(code(trim.offset) / 4096.0 - 0.5, -0.5, 0.5);
		p.power = Clamp(code(trim.power) / 4096.0 + 0.5, 0.5, 1.5);
		p.chromaWeight = Clamp(code(trim.chromaWeight) / 4096.0 - 0.5, -0.5, 0.5);
		p.saturationGain = Clamp(code(trim.saturationGain) / 4096.0 + 0.5, 0.5, 1.5);
		return p;
	}

	Params Lerp(const Params& a, const Params& b, double w)
	{
		Params p;
		p.slope = a.slope + (b.slope - a.slope) * w;
		p.offset = a.offset + (b.offset - a.offset) * w;
		p.power = a.power + (b.power - a.power) * w;
		p.chromaWeight = a.chromaWeight + (b.chromaWeight - a.chromaWeight) * w;
		p.saturationGain = a.saturationGain + (b.saturationGain - a.saturationGain) * w;
		return p;
	}

	Selection Select(const VpvDolbyVisionMetadata& dm, double displayPeakNits)
	{
		Selection s;
		if (!dm.valid) {
			s.reason = "no DM";
			return s;
		}
		if (!(std::isfinite(displayPeakNits) && displayPeakNits > 0.0)) {
			s.reason = "no display peak";
			return s;
		}
		s.displayPq = PqFromNits(displayPeakNits) * 4095.0;
		for (int i = 0; i < dm.trimCount && i < VpvDolbyVisionMetadata::kMaxTrims; ++i)
		{
			const auto& t = dm.trims[i];
			if (!Valid(t))
				continue;
			if (t.targetMaxPq <= s.displayPq &&
				(s.lowerIndex < 0 || t.targetMaxPq > dm.trims[s.lowerIndex].targetMaxPq))
				s.lowerIndex = i;
			if (t.targetMaxPq >= s.displayPq &&
				(s.upperIndex < 0 || t.targetMaxPq < dm.trims[s.upperIndex].targetMaxPq))
				s.upperIndex = i;
		}
		if (s.lowerIndex < 0 && s.upperIndex < 0) {
			s.reason = "no L2 trim";
			return s;
		}
		const bool sourcePeak = dm.sourceMaxPq > dm.sourceMinPq && dm.sourceMaxPq <= 4095;
		if (sourcePeak && s.displayPq >= static_cast<double>(dm.sourceMaxPq) - 0.5)   // 12-bit RPU integer rounding <= 0.5 code
		{
			s.lowerIndex = s.upperIndex = -1;
			s.reason = "display at or above the mastering peak (identity)";
			return s;
		}
		// W23-C2-S3-M2: trims at/above mastering peak anchor to neutral at sourceMaxPq so displayPq -> sourceMaxPq- is C0.
		auto trimParams = [&](int i) { return (sourcePeak && dm.trims[i].targetMaxPq >= dm.sourceMaxPq) ? Params() : Decode(dm.trims[i]); };
		auto trimTarget = [&](int i) { return static_cast<double>((sourcePeak && dm.trims[i].targetMaxPq >= dm.sourceMaxPq) ? dm.sourceMaxPq : dm.trims[i].targetMaxPq); };
		if (s.lowerIndex >= 0 && s.upperIndex >= 0)
		{
			const double lo = trimTarget(s.lowerIndex), hi = trimTarget(s.upperIndex);
			s.weight = hi > lo ? (s.displayPq - lo) / (hi - lo) : 0.0;
			s.params = Lerp(trimParams(s.lowerIndex), trimParams(s.upperIndex), s.weight);
			s.reason = s.lowerIndex == s.upperIndex || hi <= lo ? "trim at the display peak" : "interpolated between two trims";
		}
		else if (s.upperIndex >= 0)
		{
			s.params = trimParams(s.upperIndex);
			s.reason = "display below every trim target: the lowest-target trim";
		}
		else
		{
			const double lo = trimTarget(s.lowerIndex);
			if (sourcePeak && dm.sourceMaxPq > lo)
			{
				s.weight = (s.displayPq - lo) / (dm.sourceMaxPq - lo);
				s.params = Lerp(trimParams(s.lowerIndex), Params(), s.weight);
				s.reason = "above every trim target: fading to neutral at the mastering peak";
			}
			else
			{
				s.params = trimParams(s.lowerIndex);
				s.reason = "above every trim target: the highest-target trim";
			}
		}
		s.apply = !Neutral(s.params);
		return s;
	}

	void LuminanceWeights(const double red[2], const double green[2], const double blue[2],
		const double white[2], double& kr, double& kg, double& kb)
	{
		if (!red || !green || !blue || !white ||
			!std::isfinite(red[0]) || !std::isfinite(red[1]) ||
			!std::isfinite(green[0]) || !std::isfinite(green[1]) ||
			!std::isfinite(blue[0]) || !std::isfinite(blue[1]) ||
			!std::isfinite(white[0]) || !std::isfinite(white[1]) ||
			!(red[1] > 1e-12) || !(green[1] > 1e-12) ||
			!(blue[1] > 1e-12) || !(white[1] > 1e-12))
		{
			kr = 0.2126; kg = 0.7152; kb = 0.0722;
			return;
		}
		auto xyz = [](const double c[2], double v[3]) {
			v[0] = c[0] / c[1];
			v[1] = 1.0;
			v[2] = (1.0 - c[0] - c[1]) / c[1];
		};
		double R[3]{}, G[3]{}, B[3]{}, W[3]{};
		xyz(red, R);
		xyz(green, G);
		xyz(blue, B);
		xyz(white, W);
		// Solve [R G B] * S = W for the channel scales S (Cramer's rule).
		auto det = [](const double a[3], const double b[3], const double c[3]) {
			return a[0] * (b[1] * c[2] - b[2] * c[1]) - b[0] * (a[1] * c[2] - a[2] * c[1]) + c[0] * (a[1] * b[2] - a[2] * b[1]);
		};
		const double d = det(R, G, B);
		if (!std::isfinite(d) || !(std::fabs(d) > 1e-12))
		{
			kr = 0.2126; kg = 0.7152; kb = 0.0722;
			return;
		}
		kr = det(W, G, B) / d * R[1];
		kg = det(R, W, B) / d * G[1];
		kb = det(R, G, W) / d * B[1];
		if (!std::isfinite(kr) || !std::isfinite(kg) || !std::isfinite(kb) ||
			!(kr > 0.0) || !(kg > 0.0) || !(kb > 0.0))
		{
			kr = LumaCoeff::kBt709Kr; kg = LumaCoeff::kBt709Kg; kb = LumaCoeff::kBt709Kb;
		}
	}

	double ToNits(double v, const Signal& s)
	{
		if (!std::isfinite(v))
			return 0.0;
		if (s.pq)
			return v < 0.0 ? -NitsFromPq(-v) : NitsFromPq(v);   // below-black kept
		const double peak = (std::isfinite(s.peakNits) && s.peakNits > 0.0) ? s.peakNits : 100.0;
		if (s.transfer.kind == ExtendedRange::TransferKind::Bt1886 || s.transfer.kind == ExtendedRange::TransferKind::Srgb)
			return ExtendedRange::ToLinear(s.transfer, v) * peak;   // GEM-008: sign-preserving (below-black kept)
		const double gamma = (std::isfinite(s.gamma) && s.gamma > 0.0) ? s.gamma : 2.4;
		const double a = std::pow(std::fabs(v), gamma) * peak;
		return v < 0.0 ? -a : a;
	}

	double FromNits(double nits, const Signal& s)
	{
		if (!std::isfinite(nits))
			return 0.0;
		if (s.pq)
			return nits < 0.0 ? -PqFromNits(-nits) : PqFromNits(nits);
		const double peak = (std::isfinite(s.peakNits) && s.peakNits > 0.0) ? s.peakNits : 100.0;
		if (s.transfer.kind == ExtendedRange::TransferKind::Bt1886 || s.transfer.kind == ExtendedRange::TransferKind::Srgb)
			return ExtendedRange::FromLinear(s.transfer, nits / peak);   // GEM-008
		const double gamma = (std::isfinite(s.gamma) && s.gamma > 0.0) ? s.gamma : 2.4;
		const double a = std::pow(std::fabs(nits) / peak, 1.0 / gamma);
		return nits < 0.0 ? -a : a;
	}

	double Shoulder(double x, double xMax)
	{
		if (xMax <= 1.0)
			return x;
		const double k = 2.0 - xMax;   // xMax <= 2 (slope <= 1.5, offset <= 0.5)
		if (x <= k)
			return x;
		const double u = Clamp((x - k) / (2.0 * (1.0 - k)), 0.0, 1.0);
		return k + (1.0 - k) * (2.0 * u - u * u);
	}

	double Curve(double t, const Params& p, double fadeT)
	{
		// Non-finite NaN / -inf clamp to black 0.0; +inf and finite BTB (< 0.0) / WTW (> 1.0) stay intact.
		if (std::isnan(t) || (!std::isfinite(t) && t < 0.0))
			return 0.0;
		const double inside = t < 1.0 ? t : 1.0;
		const double fade = fadeT > 0.0 ? Clamp(inside / fadeT, 0.0, 1.0) : 1.0;
		double v = inside * p.slope + p.offset * fade;
		v = Shoulder(v < 0.0 ? 0.0 : v, p.slope + p.offset);
		const double vc = Clamp(v, 0.0, 1.0);
		v = p.power <= 0.0 ? 1.0 : (vc > 0.0 ? std::pow(vc, p.power) : 0.0);
		return t > 1.0 ? v + (t - 1.0) : v;
	}

	void ApplyPixel(double rgb[3], const Params& p, const Signal& s, bool wtwExcessGamutCap, bool peakChannelGuard)
	{
		double L[3];
		for (int c = 0; c < 3; ++c)
		{
			if (!std::isfinite(rgb[c]))
				rgb[c] = 0.0;
			L[c] = ToNits(rgb[c], s);
		}
		const double Y = s.kr * L[0] + s.kg * L[1] + s.kb * L[2];
		if (!(Y > 0.0))
			return;
		const double safePeak = (std::isfinite(s.peakNits) && s.peakNits > 0.0) ? s.peakNits : 100.0;
		const double peakPq = PqFromNits(safePeak);
		const double t = PqFromNits(Y) / peakPq;
		const double t2 = Curve(t, p, kOffsetFadePq / peakPq);
		const double Y2 = NitsFromPq(t2 * peakPq);
		const double r = Y2 / Y;
		// SCO-C-8: above the trims' peak (t > 1) the chroma splits into the part that belongs to the white
		// (C_in = C * Yw / Y: trimmed and saturated) and the above-white excess (C_ex: passes unchanged, mirroring
		// `v += t - 1`). t <= 1: C_in = C and the code below is the base's, bit for bit.
		double Cin[3] = { L[0] - Y, L[1] - Y, L[2] - Y }, Cex[3] = { 0.0, 0.0, 0.0 };
		if (t > 1.0)
		{
			const double inScale = NitsFromPq(peakPq) / Y;
			for (int c = 0; c < 3; ++c)
			{
				const double chroma = Cin[c];
				Cin[c] = chroma * inScale;
				Cex[c] = chroma - Cin[c];
			}
		}
		double chromaScale = 1.0;
		if (p.chromaWeight != 0.0)
			chromaScale = std::pow(r > 1e-6 ? r : 1e-6, p.chromaWeight);
		const double sat = Clamp(p.saturationGain * chromaScale, 0.0, 2.0);
		// Chroma gain: multiplicative (sat x r, r capped) from twice the
		// near-black luminance, additive (sat, fading to 1 at Y = 0) below it.
		const double yNear = NitsFromPq(kNearBlackPq);
		const double w = Clamp((Y - yNear) / yNear, 0.0, 1.0);
		const double additive = 1.0 + (sat - 1.0) * Clamp(Y / yNear, 0.0, 1.0);
		const double multiplicative = sat * (r < kMaxChromaRatio ? r : kMaxChromaRatio);
		double gain = additive + (multiplicative - additive) * w;
		// Gamut: a gain above 1 never pushes a channel that was at or above
		// black below it (it would be clipped, shifting hue): capped at
		// Y' / (Y - L) over the channels with 0 <= L < Y.
		if (wtwExcessGamutCap && t > 1.0)
		{
			const double wtwFadeT = (kOffsetFadePq / peakPq > 1e-6) ? (kOffsetFadePq / peakPq) : 1e-6;
			const double wtwBlend = Clamp((t - 1.0) / wtwFadeT, 0.0, 1.0);
			const double floorGain = 1.0 - wtwBlend;
			for (int c = 0; c < 3; ++c)
				if (gain > floorGain && L[c] >= 0.0 && Cin[c] < 0.0)
				{
					const double avail = (Y2 + Cex[c] > 0.0) ? (Y2 + Cex[c]) : 0.0;
					const double limit = avail / -Cin[c];
					const double capped = limit > floorGain ? limit : floorGain;
					if (capped < gain)
						gain = capped;
				}
		}
		else
		{
			for (int c = 0; c < 3; ++c)
				if (gain > 1.0 && L[c] >= 0.0 && Cin[c] < 0.0)
				{
					const double limit = Y2 / -Cin[c];
					gain = gain < limit ? gain : (limit > 1.0 ? limit : 1.0);
				}
			// F57: brightening trim peak-channel guard — scale chroma uniformly at constant luminance Y2
			// and constant hue so no in-range channel is ever pushed above safePeak.
			// Smoothly fade out above safePeak over existing kOffsetFadePq so 599 vs 601 nits has zero hard step.
			if (peakChannelGuard && t <= 1.0)
			{
				const double head = (safePeak > Y2) ? (safePeak - Y2) : 0.0;
				const double fadeW = (kOffsetFadePq / peakPq) > 1e-6 ? (kOffsetFadePq / peakPq) : 1e-6;
				for (int c = 0; c < 3; ++c)
					if (Cin[c] > 0.0)
					{
						const double tc = PqFromNits(L[c] > 0.0 ? L[c] : 0.0) / peakPq;
						double cFade = (tc - 1.0) / fadeW;
						if (cFade < 0.0) cFade = 0.0;
						if (cFade > 1.0) cFade = 1.0;
						if (cFade < 1.0)
						{
							const double limit = head / Cin[c];
							const double guarded = (limit < gain) ? limit : gain;
							gain = guarded + (gain - guarded) * cFade;
						}
					}
			}
		}
		for (int c = 0; c < 3; ++c)
		{
			double ch = t > 1.0 ? Y2 + gain * Cin[c] + Cex[c] : Y2 + gain * Cin[c];
			if (peakChannelGuard && t <= 1.0)
			{
				const double fadeW = (kOffsetFadePq / peakPq) > 1e-6 ? (kOffsetFadePq / peakPq) : 1e-6;
				const double tc = PqFromNits(L[c] > 0.0 ? L[c] : 0.0) / peakPq;
				double cFade = (tc - 1.0) / fadeW;
				if (cFade < 0.0) cFade = 0.0;
				if (cFade > 1.0) cFade = 1.0;
				if (cFade < 1.0 && ch > safePeak)
					ch = safePeak + (ch - safePeak) * cFade;
			}
			rgb[c] = FromNits(ch, s);
		}
	}

	std::string Describe(const Selection& s)
	{
		char text[256];
		std::snprintf(text, sizeof(text), "%s (display %.0f PQ code, slope %.3f offset %.3f power %.3f chroma_weight %.3f saturation %.3f)",
			s.reason, s.displayPq, s.params.slope, s.params.offset, s.params.power, s.params.chromaWeight,
			s.params.saturationGain);
		return text;
	}
}

namespace DvTrimSelection
{
	double PeakSaturationGain(const ExtParams& p)
	{
		double hue = p.saturation[0];
		for (int k = 1; k < kHues; ++k)
			hue = p.saturation[k] > hue ? p.saturation[k] : hue;
		const double g = p.base.saturationGain * hue;
		return g < 0.0 ? 0.0 : (g > 2.0 ? 2.0 : g);
	}

	bool HueVectorNeutral(const ExtParams& p)
	{
		for (int k = 0; k < kHues; ++k)
			if (p.hueDegrees[k] != 0.0)
				return false;
		return true;
	}

	bool SatVectorNeutral(const ExtParams& p)
	{
		for (int k = 0; k < kHues; ++k)
			if (p.saturation[k] != 1.0)
				return false;
		return true;
	}

	bool ExtrasNeutral(const ExtParams& p)
	{
		return p.midContrast == 0.0 && p.clipTrim == 0.0 && HueVectorNeutral(p) && SatVectorNeutral(p);
	}

	bool Neutral(const ExtParams& p)
	{
		return DolbyVisionTrims::Neutral(p.base) && ExtrasNeutral(p);
	}

	bool ValidL8(const Trim& t)
	{
		return t.level == 8 && t.slope <= 4095 && t.offset <= 4095 && t.power <= 4095 && t.chromaWeight <= 4095 &&
			t.saturationGain <= 4095 && (!t.hasMidContrastAndClip || (t.midContrast <= 4095 && t.clipTrim <= 4095));
	}

	ExtParams FromL2(const Trim& t)
	{
		ExtParams p;
		p.base = DolbyVisionTrims::Decode(t);
		return p;
	}

	ExtParams DecodeL8(const Trim& t)
	{
		ExtParams p;
		p.base = DolbyVisionTrims::Decode(t);   // the same five fields and scale as L2
		if (t.hasMidContrastAndClip)
		{
			p.midContrast = DolbyVisionTrims::Clamp((t.midContrast > 4095 ? 4095 : t.midContrast) / 4096.0 - 0.5, -0.5, 0.5);
			p.clipTrim = DolbyVisionTrims::Clamp((t.clipTrim > 4095 ? 4095 : t.clipTrim) / 4096.0 - 0.5, -0.5, 0.5);
		}
		for (int k = 0; k < kHues; ++k)
		{
			if (t.hasSaturationVector)
				p.saturation[k] = 1.0 + (static_cast<double>(t.saturationVector[k]) - 128.0) / 128.0 * kSatVectorRange;
			if (t.hasHueVector)
				p.hueDegrees[k] = (static_cast<double>(t.hueVector[k]) - 128.0) / 128.0 * kHueVectorDegrees;
		}
		return p;
	}

	ExtParams Lerp(const ExtParams& a, const ExtParams& b, double w)
	{
		ExtParams p;
		p.base = DolbyVisionTrims::Lerp(a.base, b.base, w);
		p.midContrast = a.midContrast + (b.midContrast - a.midContrast) * w;
		p.clipTrim = a.clipTrim + (b.clipTrim - a.clipTrim) * w;
		for (int k = 0; k < kHues; ++k)
		{
			p.saturation[k] = a.saturation[k] + (b.saturation[k] - a.saturation[k]) * w;
			p.hueDegrees[k] = a.hueDegrees[k] + (b.hueDegrees[k] - a.hueDegrees[k]) * w;
		}
		return p;
	}

	int PredefinedTargetMaxPq(uint8_t index, bool cmv40)
	{
		if (cmv40)
			return DvFidelity::PredefinedTargetMaxPq(index);
		return index == 1 ? 2081 : -1;
	}

	DvFidelity::GamutClass PredefinedTargetPrimaries(uint8_t index)
	{
		return DvFidelity::PredefinedTargetPrimaries(index);
	}

	int ResolveL8TargetPq(const VpvDolbyVisionMetadata& dm, uint8_t index, const char** from, bool cmv40)
	{
		if (const auto* t = DvSignalLevels::FindTarget(dm, index))
		{
			if (from)
				*from = "L10";
			return t->maxPq;
		}
		const int predefined = PredefinedTargetMaxPq(index, cmv40);
		if (from)
			*from = predefined >= 0 ? "predefined" : "unknown";
		return predefined;
	}

	DvFidelity::GamutClass ResolveL8TargetPrimaries(const VpvDolbyVisionMetadata& dm, uint8_t index)
	{
		if (const auto* t = DvSignalLevels::FindTarget(dm, index))
			return DvFidelity::GamutFromL10PrimaryIndex(t->primaryIndex);
		return PredefinedTargetPrimaries(index);
	}

	CandidateList Candidates(const VpvDolbyVisionMetadata& dm, Level level,
		int* l8Present, int* l8Unresolved, int* firstUnresolved,
		const DvFidelity::FrameExtension* ext, const DvFidelity::Switches* sw)
	{
		CandidateList out;
		const bool cmv40 = sw != nullptr && sw->l8Targets;   // R2-FIX-DVFID: off = the base
		const bool gamut = sw != nullptr && sw->l8GamutMatch;
		const bool useExtL8 = level == Level::L8 && cmv40 && ext != nullptr && ext->l8TrimCount > 0;
		const Trim* srcTrims = useExtL8 ? ext->l8Trims : dm.trims;
		const int srcCount = useExtL8
			? static_cast<int>(ext->l8TrimCount < DvFidelity::FrameExtension::kMaxL8Trims ? ext->l8TrimCount : DvFidelity::FrameExtension::kMaxL8Trims)
			: static_cast<int>(dm.trimCount < VpvDolbyVisionMetadata::kMaxTrims ? dm.trimCount : VpvDolbyVisionMetadata::kMaxTrims);
		for (int i = 0; i < srcCount; ++i)
		{
			const Trim& t = srcTrims[i];
			Candidate c;
			c.trimIndex = i;
			c.msWeight = (t.msWeight >= 0 && t.msWeight <= 4095) ? static_cast<int>(t.msWeight) : -1;
			if (level == Level::L2)
			{
				if (!DolbyVisionTrims::Valid(t))
					continue;
				c.targetPq = t.targetMaxPq;
				c.params = FromL2(t);
			}
			else
			{
				if (!ValidL8(t))
					continue;
				if (l8Present)
					++*l8Present;
				c.targetPq = ResolveL8TargetPq(dm, t.targetDisplayIndex, nullptr, cmv40);
				if (c.targetPq < 0)
				{
					if (l8Unresolved)
						++*l8Unresolved;
					if (firstUnresolved && *firstUnresolved < 0)
						*firstUnresolved = t.targetDisplayIndex;
					continue;
				}
				c.targetGamut = gamut ? ResolveL8TargetPrimaries(dm, t.targetDisplayIndex) : DvFidelity::GamutClass::Unknown;
				c.params = DecodeL8(t);
			}
			out.push_back(c);
		}
		return out;
	}

	double Coverage(const CandidateList& cands, double displayPq)
	{
		bool below = false, above = false;
		double nearest = 1e9;
		for (const Candidate& c : cands)
		{
			below = below || c.targetPq <= displayPq;
			above = above || c.targetPq >= displayPq;
			const double d = std::fabs(c.targetPq - displayPq);
			nearest = d < nearest ? d : nearest;
		}
		return below && above ? 0.0 : nearest;
	}

	void SelectAmong(const VpvDolbyVisionMetadata& dm, const CandidateList& cands, Selection& s,
		DvFidelity::GamutClass displayGamut)
	{
		s.lowerIndex = -1;
		s.upperIndex = -1;
		s.msWeight = -1;
		if (!std::isfinite(s.displayPq))
		{
			s.reason = "no display peak";
			return;
		}
		int lower = -1, upper = -1;   // indices into cands
		for (int k = 0; k < static_cast<int>(cands.size()); ++k)
		{
			const double target = cands[k].targetPq;
			if (target <= s.displayPq &&
				(lower < 0 || target > cands[lower].targetPq ||
				 (target == cands[lower].targetPq &&
				  DvFidelity::GamutMatchRank(cands[k].targetGamut, displayGamut) >
				  DvFidelity::GamutMatchRank(cands[lower].targetGamut, displayGamut))))
				lower = k;
			if (target >= s.displayPq &&
				(upper < 0 || target < cands[upper].targetPq ||
				 (target == cands[upper].targetPq &&
				  DvFidelity::GamutMatchRank(cands[k].targetGamut, displayGamut) >
				  DvFidelity::GamutMatchRank(cands[upper].targetGamut, displayGamut))))
				upper = k;
		}
		if (lower < 0 && upper < 0)
		{
			s.reason = "no usable trim";
			return;
		}
		s.lowerIndex = lower >= 0 ? cands[lower].trimIndex : -1;
		s.upperIndex = upper >= 0 ? cands[upper].trimIndex : -1;
		const bool sourcePeak = dm.sourceMaxPq > dm.sourceMinPq && dm.sourceMaxPq <= 4095;
		if (sourcePeak && s.displayPq >= static_cast<double>(dm.sourceMaxPq) - 0.5)   // 12-bit RPU integer rounding <= 0.5 code
		{
			s.lowerIndex = s.upperIndex = -1;
			s.reason = "display at or above the mastering peak (identity)";
			return;
		}
		// W23-C2-S3-M2: trims at/above mastering peak anchor to neutral at sourceMaxPq so displayPq -> sourceMaxPq- is C0.
		auto candParams = [&](int i) { return (sourcePeak && cands[i].targetPq >= dm.sourceMaxPq) ? ExtParams() : cands[i].params; };
		auto candTarget = [&](int i) { return static_cast<double>((sourcePeak && cands[i].targetPq >= dm.sourceMaxPq) ? dm.sourceMaxPq : cands[i].targetPq); };
		auto candMs = [&](int i) { return (sourcePeak && cands[i].targetPq >= dm.sourceMaxPq) ? 0 : cands[i].msWeight; };
		if (lower >= 0 && upper >= 0)
		{
			const double lo = candTarget(lower), hi = candTarget(upper);
			s.weight = hi > lo ? (s.displayPq - lo) / (hi - lo) : 0.0;
			s.params = Lerp(candParams(lower), candParams(upper), s.weight);
			s.targetMaxNits = DolbyVisionTrims::NitsFromPq((lo + (hi - lo) * s.weight) / 4095.0);
			s.msWeight = DvFidelity::InterpolateMsWeight(candMs(lower), candMs(upper), s.weight, lower == upper || hi <= lo);
			s.reason = lower == upper || hi <= lo ? "trim at the display peak" : "interpolated between two trims";
		}
		else if (upper >= 0)
		{
			s.params = candParams(upper);
			s.targetMaxNits = DolbyVisionTrims::NitsFromPq(candTarget(upper) / 4095.0);
			s.msWeight = candMs(upper);
			s.reason = "display below every trim target: the lowest-target trim";
		}
		else
		{
			const double lo = candTarget(lower);
			if (sourcePeak && dm.sourceMaxPq > lo)
			{
				s.weight = (s.displayPq - lo) / (dm.sourceMaxPq - lo);
				s.params = Lerp(candParams(lower), ExtParams(), s.weight);
				// W23-REG-L2: interpolate targetMaxNits smoothly toward sourceMaxPq during fade-to-neutral.
				s.targetMaxNits = DolbyVisionTrims::NitsFromPq((lo + (dm.sourceMaxPq - lo) * s.weight) / 4095.0);
				s.msWeight = DvFidelity::FadeMsWeight(candMs(lower), s.weight);
				s.reason = "above every trim target: fading to neutral at the mastering peak";
			}
			else
			{
				s.params = candParams(lower);
				s.targetMaxNits = DolbyVisionTrims::NitsFromPq(lo / 4095.0);
				s.msWeight = candMs(lower);
				s.reason = "above every trim target: the highest-target trim";
			}
		}
		s.apply = !Neutral(s.params);
	}

	Selection Select(const VpvDolbyVisionMetadata& dm, double displayPeakNits,
		DvFidelity::GamutClass displayGamut,
		const DvFidelity::FrameExtension* ext, const DvFidelity::Switches* sw,
		bool sceneStartedOnLateTableFallback)
	{
		if (sw == nullptr || !sw->l8GamutMatch) displayGamut = DvFidelity::GamutClass::Unknown;   // R2-FIX-DVFID: sw null = base
		const bool preferL2 = sw != nullptr && sw->l254Level && DvFidelity::PreferL2FromL254(ext);
		Selection s;
		s.sceneStartedOnLateTableFallback = sceneStartedOnLateTableFallback;
		if (!dm.valid) {
			s.reason = "no DM";
			return s;
		}
		if (!(std::isfinite(displayPeakNits) && displayPeakNits > 0.0)) {
			s.reason = "no display peak";
			return s;
		}
		s.displayPq = DolbyVisionTrims::PqFromNits(displayPeakNits) * 4095.0;
		s.l8Cmv40 = sw != nullptr && sw->l8Targets;
		const bool l8Ext = sw != nullptr && sw->l8Targets && ext != nullptr && ext->l8TrimCount > 0;
		const CandidateList l8 = Candidates(dm, Level::L8, &s.l8Present, &s.l8Unresolved, &s.firstUnresolvedIndex, ext, sw);
		const CandidateList l2 = Candidates(dm, Level::L2);
		// F59: per-scene late-table fallback latch chooses placement (LegacyTrimsPass vs GamutTable)
		// for the entire scene so placement never jumps mid-scene; NEVER suppresses trims ("no trims").
		s.placement = s.sceneStartedOnLateTableFallback ? Placement::LegacyTrimsPass : Placement::GamutTable;
		// F59 (Dolby order, approved): always prefer L8 whenever L8 trims exist and L2 is not explicitly forced.
		if (!l8.empty() && !preferL2)
		{
			s.level = Level::L8;
			s.l8FromExtension = l8Ext;
			s.l8CoveredWorse = false;
			SelectAmong(dm, l8, s, displayGamut);
			if (s.reason == nullptr || s.reason[0] == '\0')
				s.reason = "L8 preferred (Dolby order)";
			else if (std::strcmp(s.reason, "trim at the display peak") == 0)
				s.reason = "L8 preferred (Dolby order): trim at the display peak";
			else if (std::strcmp(s.reason, "interpolated between two trims") == 0)
				s.reason = "L8 preferred (Dolby order): interpolated between two trims";
			else if (std::strcmp(s.reason, "display below every trim target: the lowest-target trim") == 0)
				s.reason = "L8 preferred (Dolby order): display below every trim target: the lowest-target trim";
			else if (std::strcmp(s.reason, "above every trim target: fading to neutral at the mastering peak") == 0)
				s.reason = "L8 preferred (Dolby order): above every trim target: fading to neutral at the mastering peak";
			else if (std::strcmp(s.reason, "above every trim target: the highest-target trim") == 0)
				s.reason = "L8 preferred (Dolby order): above every trim target: the highest-target trim";
			else if (std::strcmp(s.reason, "display at or above the mastering peak (identity)") == 0)
				s.reason = "L8 preferred (Dolby order): display at or above the mastering peak (identity)";
			return s;
		}
		if (!l2.empty())
		{
			s.level = Level::L2;
			s.l8CoveredWorse = false;
			SelectAmong(dm, l2, s, displayGamut);
			return s;
		}
		s.reason = s.l8Unresolved ? "no L2 trim; L8 targets unknown" : "no L2/L8 trim";
		return s;
	}

	double MidContrast(double v, double mc)
	{
		// Non-finite NaN / -inf clamp to black 0.0; +inf and finite values stay intact.
		if (std::isnan(v) || (!std::isfinite(v) && v < 0.0))
			return 0.0;
		if (mc == 0.0 || !(v > 0.0) || !(v < 1.0))
			return v;
		return v + mc * (v - 0.5) * 4.0 * v * (1.0 - v);
	}

	double ClipTrim(double v, double ct)
	{
		// Non-finite NaN / -inf clamp to black 0.0; +inf and finite values stay intact.
		if (std::isnan(v) || (!std::isfinite(v) && v < 0.0))
			return 0.0;
		if (ct == 0.0)
			return v;
		const double u = DolbyVisionTrims::Clamp((v - 0.5) / 0.5, 0.0, 1.0);
		return v + ct * u * u * (1.0 - u);
	}

	double Curve(double t, const ExtParams& p, double fadeT)
	{
		// Non-finite NaN / -inf clamp to black 0.0; +inf and finite BTB (< 0.0) / WTW (> 1.0) stay intact.
		if (std::isnan(t) || (!std::isfinite(t) && t < 0.0))
			return 0.0;
		const double inside = t < 1.0 ? t : 1.0;
		const double fade = fadeT > 0.0 ? DolbyVisionTrims::Clamp(inside / fadeT, 0.0, 1.0) : 1.0;
		double v = inside * p.base.slope + p.base.offset * fade;
		v = DolbyVisionTrims::Shoulder(v < 0.0 ? 0.0 : v, p.base.slope + p.base.offset);
		const double vc = DolbyVisionTrims::Clamp(v, 0.0, 1.0);
		v = p.base.power <= 0.0 ? 1.0 : (vc > 0.0 ? std::pow(vc, p.base.power) : 0.0);
		v = ClipTrim(MidContrast(v, p.midContrast), p.clipTrim);
		return t > 1.0 ? v + (t - 1.0) : v;
	}

	bool HueOf(const double C[3], double& x, double& y, double& degrees)
	{
		if (!C || !std::isfinite(C[0]) || !std::isfinite(C[1]) || !std::isfinite(C[2]))
			return false;
		x = C[0] - 0.5 * (C[1] + C[2]);
		y = 0.86602540378443864676 * (C[1] - C[2]);
		if (!std::isfinite(x) || !std::isfinite(y) || (x == 0.0 && y == 0.0))
			return false;
		degrees = std::atan2(y, x) * 180.0 / kPi;
		if (degrees < 0.0)
			degrees += 360.0;
		return std::isfinite(degrees);
	}

	double HueInterp(const double v[kHues], double degrees)
	{
		if (!std::isfinite(degrees))
			return v[0];
		double pos = degrees / 60.0;
		if (!(pos >= 0.0 && pos < static_cast<double>(kHues)))
		{
			pos = std::fmod(pos, static_cast<double>(kHues));
			if (pos < 0.0)
				pos += static_cast<double>(kHues);
			if (!(pos < static_cast<double>(kHues)))
				pos = 0.0;
		}
		const double fl = std::floor(pos);
		const int i0 = static_cast<int>(fl) % kHues;
		const int i1 = (i0 + 1) % kHues;
		const double f = pos - fl;
		return v[i0] * (1.0 - f) + v[i1] * f;
	}

	void ApplyPixel(double rgb[3], const ExtParams& p, const Signal& s, bool wtwExcessGamutCap, bool peakChannelGuard)
	{
		for (int c = 0; c < 3; ++c)
			if (!std::isfinite(rgb[c]))
				rgb[c] = 0.0;
		if (ExtrasNeutral(p))
		{
			DolbyVisionTrims::ApplyPixel(rgb, p.base, s, wtwExcessGamutCap, peakChannelGuard);
			return;
		}
		double L[3];
		for (int c = 0; c < 3; ++c)
			L[c] = DolbyVisionTrims::ToNits(rgb[c], s);
		const double Y = s.kr * L[0] + s.kg * L[1] + s.kb * L[2];
		if (!(Y > 0.0))
			return;
		const double safePeak = (std::isfinite(s.peakNits) && s.peakNits > 0.0) ? s.peakNits : 100.0;
		const double peakPq = DolbyVisionTrims::PqFromNits(safePeak);
		const double t = DolbyVisionTrims::PqFromNits(Y) / peakPq;
		const double t2 = Curve(t, p, DolbyVisionTrims::kOffsetFadePq / peakPq);
		const double Y2 = DolbyVisionTrims::NitsFromPq(t2 * peakPq);
		const double r = Y2 / Y;
		// Chroma, its hue, the per-hue saturation and rotation (luminance kept).
		double C[3] = { L[0] - Y, L[1] - Y, L[2] - Y };
		// SCO-C-8: C becomes the in-range part C_in (the hue, saturation, rotation and gamut cap act on it); the
		// above-white excess C_ex (t > 1 only) is added back unchanged. t <= 1: C untouched.
		double Cex[3] = { 0.0, 0.0, 0.0 };
		if (t > 1.0)
		{
			const double inScale = DolbyVisionTrims::NitsFromPq(peakPq) / Y;
			for (int c = 0; c < 3; ++c)
			{
				const double chroma = C[c];
				C[c] = chroma * inScale;
				Cex[c] = chroma - C[c];
			}
		}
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
		const double sat = DolbyVisionTrims::Clamp(
			p.base.saturationGain * hueSat * chromaScale, 0.0, 2.0);
		const double yNear = DolbyVisionTrims::NitsFromPq(DolbyVisionTrims::kNearBlackPq);
		const double w = DolbyVisionTrims::Clamp((Y - yNear) / yNear, 0.0, 1.0);
		const double additive = 1.0 + (sat - 1.0) * DolbyVisionTrims::Clamp(Y / yNear, 0.0, 1.0);
		const double multiplicative = sat * (r < DolbyVisionTrims::kMaxChromaRatio ? r : DolbyVisionTrims::kMaxChromaRatio);
		double gain = additive + (multiplicative - additive) * w;
		// Gamut: no channel at or above black is pushed below it. Unrotated: as L2 (a gain
		// above 1 is capped, never below 1). Rotated: the rotation itself may need a gain
		// below 1, so the cap applies at any gain.
		if (wtwExcessGamutCap && t > 1.0)
		{
			if (rotated)
			{
				for (int c = 0; c < 3; ++c)
					if (L[c] >= 0.0 && C[c] < 0.0)
					{
						const double avail = (Y2 + Cex[c] > 0.0) ? (Y2 + Cex[c]) : 0.0;
						const double limit = avail / -C[c];
						gain = gain < limit ? gain : limit;
					}
			}
			else
			{
				const double wtwFadeT = (DolbyVisionTrims::kOffsetFadePq / peakPq > 1e-6)
					? (DolbyVisionTrims::kOffsetFadePq / peakPq) : 1e-6;
				const double wtwBlend = DolbyVisionTrims::Clamp((t - 1.0) / wtwFadeT, 0.0, 1.0);
				const double floorGain = 1.0 - wtwBlend;
				for (int c = 0; c < 3; ++c)
					if (gain > floorGain && L[c] >= 0.0 && C[c] < 0.0)
					{
						const double avail = (Y2 + Cex[c] > 0.0) ? (Y2 + Cex[c]) : 0.0;
						const double limit = avail / -C[c];
						const double capped = limit > floorGain ? limit : floorGain;
						if (capped < gain)
							gain = capped;
					}
			}
		}
		else
		{
			for (int c = 0; c < 3; ++c)
				if (L[c] >= 0.0 && C[c] < 0.0)
				{
					const double limit = Y2 / -C[c];
					if (rotated)
						gain = gain < limit ? gain : limit;
					else if (gain > 1.0)
						gain = gain < limit ? gain : (limit > 1.0 ? limit : 1.0);
				}
			// F57: brightening trim peak-channel guard — scale chroma uniformly at constant luminance Y2
			// and constant hue so no in-range channel is ever pushed above safePeak.
			// Smoothly fade out above safePeak over existing kOffsetFadePq so 599 vs 601 nits has zero hard step.
			if (peakChannelGuard && t <= 1.0)
			{
				const double head = (safePeak > Y2) ? (safePeak - Y2) : 0.0;
				const double fadeW = (DolbyVisionTrims::kOffsetFadePq / peakPq) > 1e-6 ? (DolbyVisionTrims::kOffsetFadePq / peakPq) : 1e-6;
				for (int c = 0; c < 3; ++c)
					if (C[c] > 0.0)
					{
						const double tc = DolbyVisionTrims::PqFromNits(L[c] > 0.0 ? L[c] : 0.0) / peakPq;
						double cFade = (tc - 1.0) / fadeW;
						if (cFade < 0.0) cFade = 0.0;
						if (cFade > 1.0) cFade = 1.0;
						if (cFade < 1.0)
						{
							const double limit = head / C[c];
							const double guarded = (limit < gain) ? limit : gain;
							gain = guarded + (gain - guarded) * cFade;
						}
					}
			}
		}
		for (int c = 0; c < 3; ++c)
		{
			double ch = t > 1.0 ? Y2 + gain * C[c] + Cex[c] : Y2 + gain * C[c];
			if (peakChannelGuard && t <= 1.0)
			{
				const double fadeW = (DolbyVisionTrims::kOffsetFadePq / peakPq) > 1e-6 ? (DolbyVisionTrims::kOffsetFadePq / peakPq) : 1e-6;
				const double tc = DolbyVisionTrims::PqFromNits(L[c] > 0.0 ? L[c] : 0.0) / peakPq;
				double cFade = (tc - 1.0) / fadeW;
				if (cFade < 0.0) cFade = 0.0;
				if (cFade > 1.0) cFade = 1.0;
				if (cFade < 1.0 && ch > safePeak)
					ch = safePeak + (ch - safePeak) * cFade;
			}
			rgb[c] = DolbyVisionTrims::FromNits(ch, s);
		}
	}

	std::string StatusText(bool enabled, const Selection& s)
	{
		if (!enabled)
			return "DV trims: off";
		std::string text = std::string("DV trims: ") + (s.apply ? LevelName(s.level) : "none");
		if (s.l8CoveredWorse)
			text += " (L2 targets cover the display better than the known L8 targets)";
		if (s.l8Unresolved)
		{
			char extra[96];
			std::snprintf(extra, sizeof(extra), " (%d L8 target%s unknown, e.g. index %d)", s.l8Unresolved,
				s.l8Unresolved == 1 ? "" : "s", s.firstUnresolvedIndex);
			text += extra;
		}
		return text;
	}

	std::string Describe(const Selection& s)
	{
		char text[512];
		std::snprintf(text, sizeof(text), "%s, %s (display %.0f PQ code, slope %.3f offset %.3f power %.3f chroma_weight %.3f saturation %.3f"
			" mid_contrast %.3f clip_trim %.3f sat_vector %.2f/%.2f/%.2f/%.2f/%.2f/%.2f hue_vector %.1f/%.1f/%.1f/%.1f/%.1f/%.1f)",
			LevelName(s.level), s.reason, s.displayPq, s.params.base.slope, s.params.base.offset, s.params.base.power,
			s.params.base.chromaWeight, s.params.base.saturationGain, s.params.midContrast, s.params.clipTrim,
			s.params.saturation[0], s.params.saturation[1], s.params.saturation[2], s.params.saturation[3],
			s.params.saturation[4], s.params.saturation[5], s.params.hueDegrees[0], s.params.hueDegrees[1],
			s.params.hueDegrees[2], s.params.hueDegrees[3], s.params.hueDegrees[4], s.params.hueDegrees[5]);
		return text;
	}

	void AppendShaderParameters(const ExtParams& p, std::vector<std::pair<const char*, double>>& out)
	{
		static const char* const sat[kHues] = { "dv_sat_r", "dv_sat_y", "dv_sat_g", "dv_sat_c", "dv_sat_b", "dv_sat_m" };
		static const char* const hue[kHues] = { "dv_hue_r", "dv_hue_y", "dv_hue_g", "dv_hue_c", "dv_hue_b", "dv_hue_m" };
		out.emplace_back("dv_slope", p.base.slope);
		out.emplace_back("dv_offset", p.base.offset);
		out.emplace_back("dv_power", p.base.power);
		out.emplace_back("dv_chroma_weight", p.base.chromaWeight);
		out.emplace_back("dv_sat_gain", p.base.saturationGain);
		out.emplace_back("dv_ext", ExtrasNeutral(p) ? 0.0 : 1.0);
		out.emplace_back("dv_rotate", HueVectorNeutral(p) ? 0.0 : 1.0);
		out.emplace_back("dv_mid_contrast", p.midContrast);
		out.emplace_back("dv_clip_trim", p.clipTrim);
		for (int k = 0; k < kHues; ++k)
			out.emplace_back(sat[k], p.saturation[k]);
		for (int k = 0; k < kHues; ++k)
			out.emplace_back(hue[k], p.hueDegrees[k]);
	}

	std::vector<std::pair<const char*, double>> ShaderParameters(const ExtParams& p)
	{
		std::vector<std::pair<const char*, double>> out;
		AppendShaderParameters(p, out);
		return out;
	}
}

namespace DvDolbyStyle
{
	DvFidelity::ToneCurveParams Curve::ToToneCurveParams() const
	{
		return { !identity, sMin, sMax, tMin, tMax, c1, c2, c3, Slope(sMin), Slope(sMax) };
	}

	double Curve::InverseMap(double y) const
	{
		return DvFidelity::InverseToneMapIntensity(ToToneCurveParams(), y);
	}

	double Curve::Map(double x) const
	{
		// Non-finite NaN / -inf clamp to black 0.0; +inf passes through; finite BTB (< 0.0) and WTW (> 1.0) headroom stay intact.
		if (std::isnan(x) || (!std::isfinite(x) && x < 0.0))
			return 0.0;
		if (!std::isfinite(x))
			return x;
		if (identity)
			return x;
		if (x < sMin)
			return sMin > 0.0 ? tMin * (x / sMin) : tMin + (x - sMin) * Slope(sMin);   // to black through 0
		if (x > sMax)
			return tMax + (x - sMax) * Slope(sMax);   // above the scene peak: the end slope (WTW ordered)
		return Core(x);
	}

	bool Solve(double x1, double y1, double x2, double y2, double x3, double y3, double& c1, double& c2, double& c3)
	{
		// (c1 + c2 x) = y (1 + c3 x)  ->  c1 + c2 x - c3 x y = y, three equations (Cramer).
		const double a[3][3] = { { 1.0, x1, -x1 * y1 }, { 1.0, x2, -x2 * y2 }, { 1.0, x3, -x3 * y3 } };
		const double b[3] = { y1, y2, y3 };
		auto det3 = [](const double m[3][3]) {
			return m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
				m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
		};
		const double d = det3(a);
		if (!(std::fabs(d) > 1e-15))
			return false;
		double out[3];
		for (int k = 0; k < 3; ++k)
		{
			double m[3][3];
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
					m[r][c] = c == k ? b[r] : a[r][c];
			out[k] = det3(m) / d;
		}
		c1 = out[0];
		c2 = out[1];
		c3 = out[2];
		return true;
	}

	Curve Build(double sMin, double sAvg, double sMax, double tMin, double tMax)
	{
		Curve c;
		if (!std::isfinite(sMin) || !std::isfinite(sAvg) || !std::isfinite(sMax) ||
			!std::isfinite(tMin) || !std::isfinite(tMax))
			return c;
		// GEM-006 (Gemini colour-dv-hdr SHOULD-1, as written): a dark scene (sMax < tMax) is never expanded up to the
		// target peak when tMin > sMin fails the fit test: the upper anchor is the lower of the two peaks. libplacebo
		// 7.360.1's pl_tone_map_params_infer already limits output_max to input_max for a function without map_inverse
		// (this one), so MapLut is bit-identical; direct callers (ForDm, DmCurve) get the clamp.
		// Gate G1 MUST-4: clamped BEFORE the usability (degeneracy) test, as Gemini wrote: a scene whose peak is at or
		// below the display black (effTMax <= tMin) is "nothing usable" (identity), never a decreasing chord.
		const double effTMax = (std::min)(tMax, sMax);
		constexpr double kMinSourceSpanPq = 1.0 / 4095.0;   // one 12-bit PQ code
		if (!(sMax - sMin >= kMinSourceSpanPq) || !(effTMax > tMin))
			return c;   // nothing usable: identity
		c.sMin = sMin;
		c.sMax = sMax;
		c.tMin = tMin;
		c.tMax = effTMax;
		if (sMax <= effTMax + 1e-6 && sMin >= tMin - 1e-5)   // PQ(0 nits) is 7e-7, not 0: a tolerance
		{
			c.sMid = c.tMid = sAvg > 0.0 ? sAvg : DolbyVisionTrims::Clamp(sMin + (sMax - sMin) * kDefaultMidShare, sMin, sMax);
			return c;   // the scene fits the target: no compression, no expansion
		}
		const double mid = sAvg > 0.0 ? sAvg : sMin + (sMax - sMin) * kDefaultMidShare;
		c.sMid = DolbyVisionTrims::Clamp(mid, sMin + (sMax - sMin) * kMidMinShare, sMin + (sMax - sMin) * kMidMaxShare);
		const double proportional = tMin + (c.sMid - sMin) * (effTMax - tMin) / (sMax - sMin);
		const double ceiling = tMin + (effTMax - tMin) * kMidCeiling;
		const double goal = c.sMid < ceiling ? c.sMid : ceiling;
		// The target mid moves from the chord toward the source mid (never below the chord:
		// the curve stays concave or straight, so it has no pole in range and is monotonic).
		c.tMid = goal > proportional ? proportional + kMidAdaptation * (goal - proportional) : proportional;
		if (!Solve(sMin, tMin, c.sMid, c.tMid, sMax, effTMax, c.c1, c.c2, c.c3) || !(c.c2 - c.c1 * c.c3 > 0.0) ||
			!(1.0 + c.c3 * sMin > 0.0) || !(1.0 + c.c3 * sMax > 0.0))
		{
			// Degenerate: the straight chord (still hits min / max).
			c.tMid = proportional;
			c.c3 = 0.0;
			c.c2 = (effTMax - tMin) / (sMax - sMin);
			c.c1 = tMin - c.c2 * sMin;
		}
		if (!std::isfinite(c.c1) || !std::isfinite(c.c2) || !std::isfinite(c.c3))
			return Curve();
		c.identity = false;
		return c;
	}

	double BoundedSceneMinPq(const VpvDolbyVisionMetadata& dm, const DvFidelity::FrameExtension* ext)
	{
		return DvFidelity::ComputeBoundedSceneMinPq(dm, ext);
	}

	Curve ForDm(const VpvDolbyVisionMetadata& dm, double targetMinNits, double targetMaxNits, const DvFidelity::FrameExtension* ext, bool sceneMin)
	{
		if (!dm.valid)
			return Curve();
		const uint16_t rawMin = dm.sourceMinPq <= 4095 ? dm.sourceMinPq : 4095;
		const uint16_t rawMax = dm.sourceMaxPq <= 4095 ? dm.sourceMaxPq : 4095;
		const DvFidelity::EffectiveL1 eff = DvSignalLevels::ComputeEffectiveL1(dm, sceneMin ? ext : nullptr);
		const int rawL1Min = static_cast<int>(dm.sceneMinPq) +
			((sceneMin && ext && ext->hasL3) ? ext->l3MinPqOffset : 0);
		const int rawL1Max = static_cast<int>(dm.sceneMaxPq) +
			((sceneMin && ext && ext->hasL3) ? ext->l3MaxPqOffset : 0);
		const bool l1Ordered = !eff.valid || rawL1Max >= rawL1Min;
		const double sMin = (sceneMin && l1Ordered) ? BoundedSceneMinPq(dm, ext) : rawMin / 4095.0;
		double sMax = rawMax / 4095.0, sAvg = 0.0;
		if (eff.valid && l1Ordered && eff.maxPq > 0 && eff.maxPq / 4095.0 > sMin)
		{
			sMax = eff.maxPq / 4095.0;
			sAvg = eff.avgPq > 0 ? (eff.avgPq / 4095.0) : DolbyVisionTrims::PqFromNits(PL_COLOR_HDR_BLACK);
		}
		return Build(sMin, sAvg, sMax, DolbyVisionTrims::PqFromNits(targetMinNits), DolbyVisionTrims::PqFromNits(targetMaxNits));
	}

	void OutputToLms(const double red[2], const double green[2], const double blue[2], const double white[2], double m[3][3])
	{
		static const double r2020[2] = { 0.708, 0.292 }, g2020[2] = { 0.170, 0.797 }, b2020[2] = { 0.131, 0.046 }, d65[2] = { 0.3127, 0.3290 };
		double outXyz[3][3]{}, bt2020Xyz[3][3]{}, xyzTo2020[3][3]{};
		RgbToXyz(r2020, g2020, b2020, d65, bt2020Xyz);
		Invert(bt2020Xyz, xyzTo2020);
		if (!RgbToXyz(red, green, blue, white, outXyz))
			std::memcpy(outXyz, bt2020Xyz, sizeof(outXyz));
		double outTo2020[3][3];
		for (int r = 0; r < 3; ++r)
			for (int c = 0; c < 3; ++c)
				outTo2020[r][c] = xyzTo2020[r][0] * outXyz[0][c] + xyzTo2020[r][1] * outXyz[1][c] + xyzTo2020[r][2] * outXyz[2][c];
		for (int r = 0; r < 3; ++r)
			for (int c = 0; c < 3; ++c)
				m[r][c] = kRgb2020ToLms[r][0] * outTo2020[0][c] + kRgb2020ToLms[r][1] * outTo2020[1][c] + kRgb2020ToLms[r][2] * outTo2020[2][c];
	}

	void ToIctcp(const double nits[3], const double toLms[3][3], double ictcp[3])
	{
		double lin[3] = { nits[0] / 10000.0, nits[1] / 10000.0, nits[2] / 10000.0 }, lms[3], pq[3];
		Mul(toLms, lin, lms);
		for (int k = 0; k < 3; ++k)
			pq[k] = DolbyVisionTrims::PqFromNits(lms[k] * 10000.0);   // negative cones clamp to 0 (in-range input only)
		Mul(kLmsToIctcp, pq, ictcp);
	}

	void FromIctcp(const double ictcp[3], const double fromLms[3][3], double nits[3])
	{
		static double inv[3][3];
		static bool ready = Invert(kLmsToIctcp, inv);
		(void)ready;
		double pq[3], lms[3], lin[3];
		Mul(inv, ictcp, pq);
		for (int k = 0; k < 3; ++k)
			lms[k] = DolbyVisionTrims::NitsFromPq(pq[k]) / 10000.0;
		Mul(fromLms, lms, lin);
		for (int k = 0; k < 3; ++k)
			nits[k] = lin[k] * 10000.0;
	}

	IctcpSignal MakeSignal(const DolbyVisionTrims::Signal& s, const double red[2], const double green[2],
		const double blue[2], const double white[2])
	{
		IctcpSignal out;
		out.signal = s;
		OutputToLms(red, green, blue, white, out.toLms);
		if (!Invert(out.toLms, out.fromLms))
		{
			static const double r2020[2] = { 0.708, 0.292 }, g2020[2] = { 0.170, 0.797 }, b2020[2] = { 0.131, 0.046 }, d65[2] = { 0.3127, 0.3290 };
			OutputToLms(r2020, g2020, b2020, d65, out.toLms);
			Invert(out.toLms, out.fromLms);
		}
		return out;
	}

	void ApplyPixelIctcp(double rgb[3], const DvTrimSelection::ExtParams& p, const IctcpSignal& is,
		const Curve* toneCurve, bool ictcpHue, bool coneSpaceExtendedCarry, bool peakChannelGuard)
	{
		const DolbyVisionTrims::Signal& s = is.signal;
		double L[3];
		for (int c = 0; c < 3; ++c)
		{
			if (!std::isfinite(rgb[c]))
				rgb[c] = 0.0;
			L[c] = DolbyVisionTrims::ToNits(rgb[c], s);
		}
		const double lin[3] = { L[0] / 10000.0, L[1] / 10000.0, L[2] / 10000.0 };
		double lms[3];
		Mul(is.toLms, lin, lms);
		if (coneSpaceExtendedCarry &&
			(L[0] < 0.0 || L[1] < 0.0 || L[2] < 0.0 || lms[0] < 0.0 || lms[1] < 0.0 || lms[2] < 0.0))
		{
			double lmsPos[3], lmsCarry[3];
			for (int k = 0; k < 3; ++k)
			{
				lmsPos[k] = lms[k] > 0.0 ? lms[k] : 0.0;
				lmsCarry[k] = lms[k] - lmsPos[k];
			}
			const double lmsPosSum = lmsPos[0] + lmsPos[1] + lmsPos[2];
			if (!(lmsPosSum > 0.0))
				return;
			double pqPos[3], ictcp[3];
			for (int k = 0; k < 3; ++k)
				pqPos[k] = DolbyVisionTrims::PqFromNits(lmsPos[k] * 10000.0);
			Mul(kLmsToIctcp, pqPos, ictcp);
			if (!(ictcp[0] > 0.0))
				return;
			const double safePeak = (std::isfinite(s.peakNits) && s.peakNits > 0.0) ? s.peakNits : 100.0;
			const double peakPq = DolbyVisionTrims::PqFromNits(safePeak);
			const double t = ictcp[0] / peakPq;
			const double t2 = DvTrimSelection::Curve(t, p, DolbyVisionTrims::kOffsetFadePq / peakPq);
			const double I2 = t2 * peakPq;
			double linPos[3], posRgb[3];
			Mul(is.fromLms, lmsPos, linPos);
			for (int c = 0; c < 3; ++c)
				posRgb[c] = linPos[c] * 10000.0;
			double hueSat = 1.0, deltaRad = 0.0;
			const bool sat = !DvTrimSelection::SatVectorNeutral(p), rotate = !DvTrimSelection::HueVectorNeutral(p);
			if (ictcpHue)
				DvFidelity::IctcpHueEval(ictcp[1], ictcp[2], p.saturation, p.hueDegrees, sat, rotate, hueSat, deltaRad);
			else
				DvHostFidelity::RgbHexagonHueEval(posRgb, s.kr, s.kg, s.kb, p.saturation, p.hueDegrees, sat, rotate, hueSat, deltaRad);
			double ratio = I2 / ictcp[0];
			if (toneCurve)
			{
				const DvFidelity::ToneCurveParams tc = toneCurve->ToToneCurveParams();
				ratio = DvFidelity::ChromaWeightRatio(ictcp[0], I2, &tc);
			}
			double chromaScale = 1.0;
			if (p.base.chromaWeight != 0.0)
				chromaScale = std::pow(ratio > 1e-6 ? ratio : 1e-6, p.base.chromaWeight);
			const double gain = DolbyVisionTrims::Clamp(
				p.base.saturationGain * hueSat * chromaScale, 0.0, 2.0);
			const double ca = std::cos(deltaRad), sa = std::sin(deltaRad);
			const bool above = t > 1.0;
			const double ctIn = above ? ictcp[1] / t : ictcp[1], cpIn = above ? ictcp[2] / t : ictcp[2];
			const double ctEx = above ? ictcp[1] - ctIn : 0.0, cpEx = above ? ictcp[2] - cpIn : 0.0;
			const double ct = ctIn * ca - cpIn * sa, cp = ctIn * sa + cpIn * ca;
			auto chromaAt = [&](double scale, double v[3])
			{
				v[0] = I2;
				v[1] = above ? ct * scale + ctEx : ct * scale;
				v[2] = above ? cp * scale + cpEx : cp * scale;
			};
			const double i1Nits = DolbyVisionTrims::NitsFromPq(ictcp[0]);
			const double i2Nits = DolbyVisionTrims::NitsFromPq(I2);
			const double lumScale = (i1Nits > 1e-6 && (i2Nits / i1Nits) > 1.0) ? (i2Nits / i1Nits) : 1.0;
			const double posClampedSum =
				(posRgb[0] > 0.0 ? posRgb[0] : 0.0) +
				(posRgb[1] > 0.0 ? posRgb[1] : 0.0) +
				(posRgb[2] > 0.0 ? posRgb[2] : 0.0);
			const double tolerance = -kBelowTolerance * posClampedSum;
			double floorNits[3], chanFloor[3];
			for (int c = 0; c < 3; ++c)
			{
				floorNits[c] = (posRgb[c] < 0.0 ? posRgb[c] : 0.0) * lumScale;
				chanFloor[c] = floorNits[c] + tolerance;
			}
			// F57: smoothly fade peak-channel guard out over existing kOffsetFadePq above safePeak
			// so pixels crossing the display peak have zero hard step (mirrored in DV trims.glsl).
			double peakFadeExt = 1.0;
			if (peakChannelGuard && !above)
			{
				const double maxPos = (std::max)((std::max)(posRgb[0], posRgb[1]), posRgb[2]);
				const double maxPosPq = DolbyVisionTrims::PqFromNits(maxPos > 0.0 ? maxPos : 0.0);
				peakFadeExt = (maxPosPq - peakPq) / DolbyVisionTrims::kOffsetFadePq;
				if (peakFadeExt < 0.0) peakFadeExt = 0.0;
				if (peakFadeExt > 1.0) peakFadeExt = 1.0;
			}
			auto bisectExt = [&](bool applyPeakCap, double dst[3])
			{
				auto outOfGamutExt = [&](const double o[3])
				{
					for (int c = 0; c < 3; ++c)
					{
						if (!std::isfinite(o[c]) || !(o[c] >= chanFloor[c]) || (applyPeakCap && !(o[c] <= safePeak)))
							return true;
					}
					return false;
				};
				double v[3];
				chromaAt(gain, v);
				FromIctcp(v, is.fromLms, dst);
				if (outOfGamutExt(dst))
				{
					double lo = 0.0, hi = gain, best[3], cand[3];
					{
						double g[3] = { I2, 0.0, 0.0 };
						if (above)
							chromaAt(0.0, g);
						FromIctcp(g, is.fromLms, best);
					}
					for (int iter = 0; iter < 10; ++iter)
					{
						const double mid = 0.5 * (lo + hi);
						chromaAt(mid, v);
						FromIctcp(v, is.fromLms, cand);
						if (!outOfGamutExt(cand))
						{
							lo = mid;
							for (int c = 0; c < 3; ++c) best[c] = cand[c];
						}
						else
							hi = mid;
					}
					for (int c = 0; c < 3; ++c) dst[c] = best[c];
				}
			};
			double baseOutArr[3];
			if (peakFadeExt <= 0.0)
			{
				double outG[3];
				bisectExt(true, outG);
				for (int c = 0; c < 3; ++c)
				{
					double b = outG[c] > floorNits[c] ? outG[c] : floorNits[c];
					baseOutArr[c] = b > safePeak ? safePeak : b;
				}
			}
			else if (peakFadeExt >= 1.0)
			{
				double outU[3];
				bisectExt(false, outU);
				for (int c = 0; c < 3; ++c)
					baseOutArr[c] = outU[c] > floorNits[c] ? outU[c] : floorNits[c];
			}
			else
			{
				double outG[3], outU[3];
				bisectExt(true, outG);
				bisectExt(false, outU);
				for (int c = 0; c < 3; ++c)
				{
					double bG = outG[c] > floorNits[c] ? outG[c] : floorNits[c];
					if (bG > safePeak) bG = safePeak;
					const double bU = outU[c] > floorNits[c] ? outU[c] : floorNits[c];
					baseOutArr[c] = bG + (bU - bG) * peakFadeExt;
				}
			}
			double carryLin[3];
			Mul(is.fromLms, lmsCarry, carryLin);
			const double carryScale = (I2 < ictcp[0] && i1Nits > 1e-6)
				? (i2Nits / i1Nits) : 1.0;
			for (int c = 0; c < 3; ++c)
			{
				const double carryRgb = carryLin[c] * 10000.0 * carryScale;
				rgb[c] = DolbyVisionTrims::FromNits(baseOutArr[c] + carryRgb, s);
			}
			return;
		}
		double pos[3], carry[3];
		for (int c = 0; c < 3; ++c)
		{
			pos[c] = L[c] > 0.0 ? L[c] : 0.0;
			carry[c] = L[c] - pos[c];
		}
		if (!(pos[0] + pos[1] + pos[2] > 0.0))
			return;
		double ictcp[3];
		ToIctcp(pos, is.toLms, ictcp);
		if (!(ictcp[0] > 0.0))
			return;
		const double safePeak = (std::isfinite(s.peakNits) && s.peakNits > 0.0) ? s.peakNits : 100.0;
		const double peakPq = DolbyVisionTrims::PqFromNits(safePeak);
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
		const double gain = DolbyVisionTrims::Clamp(
			p.base.saturationGain * hueSat * chromaScale, 0.0, 2.0);
		const double ca = std::cos(deltaRad), sa = std::sin(deltaRad);
		// SCO-C-8: above the trims' peak (t > 1) the saturation and rotation act on (Ct, Cp) / t and the remainder
		// (Ct, Cp) * (1 - 1/t) passes unchanged. t <= 1: the base's expressions, bit for bit.
		const bool above = t > 1.0;
		const double ctIn = above ? ictcp[1] / t : ictcp[1], cpIn = above ? ictcp[2] / t : ictcp[2];
		const double ctEx = above ? ictcp[1] - ctIn : 0.0, cpEx = above ? ictcp[2] - cpIn : 0.0;
		const double ct = ctIn * ca - cpIn * sa, cp = ctIn * sa + cpIn * ca;
		auto chromaAt = [&](double scale, double v[3])
		{
			v[0] = I2;
			v[1] = above ? ct * scale + ctEx : ct * scale;
			v[2] = above ? cp * scale + cpEx : cp * scale;
		};
		double k = gain;
		// GEM-W1B V1 colour-dv-hdr MUST-1 / MUST-2 + F57: bisection on the chroma scale k in [0, gain] (10 steps), keeping the
		// last in-gamut result; the grey of the same intensity is the in-gamut floor. Halving dropped chroma 50% at the
		// first step. A non-finite round trip counts as out of gamut (negated comparison). Mirrored in DV trims.glsl.
		// Rounding of the round trip is not a gamut excursion: a relative tolerance.
		// Smoothly fade the peak-channel guard out over existing kOffsetFadePq above safePeak so 599..601 nits has zero hard step.
		const double tolerance = -kBelowTolerance * (pos[0] + pos[1] + pos[2]);
		double peakFade = 1.0;
		if (peakChannelGuard && !above)
		{
			const double maxPos = (std::max)((std::max)(pos[0], pos[1]), pos[2]);
			const double maxPosPq = s.pq
				? (std::max)((std::max)(rgb[0], rgb[1]), rgb[2])
				: DolbyVisionTrims::PqFromNits(maxPos > 0.0 ? maxPos : 0.0);
			peakFade = ((maxPosPq > 0.0 ? maxPosPq : 0.0) - peakPq) / DolbyVisionTrims::kOffsetFadePq;
			if (peakFade < 0.0) peakFade = 0.0;
			if (peakFade > 1.0) peakFade = 1.0;
		}
		auto bisect = [&](bool applyPeakCap, double dst[3])
		{
			auto outOfGamut = [tolerance, applyPeakCap, safePeak](const double* o)
			{
				for (int c = 0; c < 3; ++c)
					if (!std::isfinite(o[c]) || !(o[c] >= tolerance) || (applyPeakCap && !(o[c] <= safePeak)))
						return true;
				return false;
			};
			double v[3];
			chromaAt(k, v);
			FromIctcp(v, is.fromLms, dst);
			if (outOfGamut(dst))
			{
				double lo = 0.0, hi = k, best[3], cand[3];
				{
					double g[3] = { I2, 0.0, 0.0 };   // the grey; above white the unchanged remainder rides on it
					if (above)
						chromaAt(0.0, g);
					FromIctcp(g, is.fromLms, best);
				}
				for (int iter = 0; iter < 10; ++iter)
				{
					const double mid = 0.5 * (lo + hi);
					chromaAt(mid, v);
					FromIctcp(v, is.fromLms, cand);
					if (!outOfGamut(cand))
					{
						lo = mid;
						for (int c = 0; c < 3; ++c) best[c] = cand[c];
					}
					else
						hi = mid;
				}
				for (int c = 0; c < 3; ++c) dst[c] = best[c];
			}
		};
		if (peakFade <= 0.0)
		{
			double outG[3];
			bisect(true, outG);
			for (int c = 0; c < 3; ++c)
			{
				double ch = (outG[c] > 0.0 ? outG[c] : 0.0) + carry[c];
				if (ch > safePeak)
					ch = safePeak;
				rgb[c] = DolbyVisionTrims::FromNits(ch, s);   // in-range part in [0, safePeak]
			}
		}
		else if (peakFade >= 1.0)
		{
			double outU[3];
			bisect(false, outU);
			for (int c = 0; c < 3; ++c)
			{
				const double ch = (outU[c] > 0.0 ? outU[c] : 0.0) + carry[c];
				rgb[c] = DolbyVisionTrims::FromNits(ch, s);
			}
		}
		else
		{
			double outG[3], outU[3];
			bisect(true, outG);
			bisect(false, outU);
			for (int c = 0; c < 3; ++c)
			{
				double chG = (outG[c] > 0.0 ? outG[c] : 0.0) + carry[c];
				if (chG > safePeak)
					chG = safePeak;
				const double chU = (outU[c] > 0.0 ? outU[c] : 0.0) + carry[c];
				rgb[c] = DolbyVisionTrims::FromNits(chG + (chU - chG) * peakFade, s);
			}
		}
	}

	Mode ParseMode(const std::string& value)
	{
		return value == "dolby_style" ? Mode::DolbyStyle : Mode::Libplacebo;
	}

	std::string FallbackName(bool trimsOn, const std::string& libplaceboCurve)
	{
		return trimsOn ? libplaceboCurve + " + trims" : libplaceboCurve;
	}

	std::string StatusText(Mode requested, bool running, const std::string& libplaceboCurve, const std::string& fallbackReason,
		bool trimsOn, bool l1Missing)
	{
		if (requested == Mode::DolbyStyle && running)
			return std::string("DV tone mapping: Dolby-style (approx.)") + (l1Missing ? "; L1 missing -> mid-range fallback" : "");
		if (requested == Mode::DolbyStyle)
			return "DV tone mapping: " + FallbackName(trimsOn, libplaceboCurve) + " (Dolby-style could not run: " + fallbackReason + ")";
		return "DV tone mapping: libplacebo (" + libplaceboCurve + ")";
	}

	ReferenceConditions Conditions(const VpvDolbyVisionMetadata& dm, const DvTrimSelection::Selection& trims,
		bool dolbyStyle, const std::string& curveName, const DvFidelity::FrameExtension* ext)
	{
		ReferenceConditions r;
		r.valid = dm.valid;
		if (!dm.valid)
			return r;
		r.trimLevel = trims.level;
		r.trimApplied = trims.apply;
		auto targetOf = [&](int index, double& minNits, double& maxNits)
		{
			const bool fromExt = trims.l8FromExtension && ext != nullptr;
			const int limit = fromExt ? static_cast<int>(ext->l8TrimCount) : static_cast<int>(dm.trimCount);
			if (index < 0 || index >= limit)
				return false;
			const auto& t = fromExt ? ext->l8Trims[index] : dm.trims[index];
			if (t.level == 2)
			{
				maxNits = DolbyVisionTrims::NitsFromPq(t.targetMaxPq / 4095.0);
				minNits = 0.0;
				return true;
			}
			if (const auto* td = DvSignalLevels::FindTarget(dm, t.targetDisplayIndex))
			{
				maxNits = DolbyVisionTrims::NitsFromPq(td->maxPq / 4095.0);
				minNits = DolbyVisionTrims::NitsFromPq(td->minPq / 4095.0);
				return true;
			}
			const int pq = DvTrimSelection::PredefinedTargetMaxPq(t.targetDisplayIndex, trims.l8Cmv40);
			if (pq < 0)
				return false;
			maxNits = DolbyVisionTrims::NitsFromPq(pq / 4095.0);
			minNits = 0.0;
			return true;
		};
		double loMin = 0, loMax = 0, hiMin = 0, hiMax = 0;
		const bool lo = targetOf(trims.lowerIndex, loMin, loMax), hi = targetOf(trims.upperIndex, hiMin, hiMax);
		if (lo && hi)
		{
			r.trimTargetMaxNits = DolbyVisionTrims::NitsFromPq(DolbyVisionTrims::PqFromNits(loMax) +
				(DolbyVisionTrims::PqFromNits(hiMax) - DolbyVisionTrims::PqFromNits(loMax)) * trims.weight);
			r.trimTargetMinNits = loMin + (hiMin - loMin) * trims.weight;
		}
		else if (lo || hi)
		{
			r.trimTargetMaxNits = lo ? loMax : hiMax;
			r.trimTargetMinNits = lo ? loMin : hiMin;
		}
		if (std::isfinite(trims.targetMaxNits) && trims.targetMaxNits > 0.0)
			r.trimTargetMaxNits = trims.targetMaxNits;
		if (dm.hasL6 && dm.l6MaxDisplayMasteringLuminance > 0)
		{
			r.masteringFromL6 = true;
			r.masteringPeakNits = dm.l6MaxDisplayMasteringLuminance;
			r.masteringMinNits = dm.l6MinDisplayMasteringLuminance / 10000.0;
		}
		else
		{
			const uint16_t rawMax = dm.sourceMaxPq <= 4095 ? dm.sourceMaxPq : 4095;
			const uint16_t rawMin = dm.sourceMinPq <= 4095 ? dm.sourceMinPq : 4095;
			r.masteringPeakNits = DolbyVisionTrims::NitsFromPq(rawMax / 4095.0);
			r.masteringMinNits = DolbyVisionTrims::NitsFromPq(rawMin / 4095.0);
		}
		r.sourcePrimaryIndex = dm.hasL9 ? dm.l9SourcePrimaryIndex : -1;
		r.contentType = dm.hasL11 ? dm.l11ContentType : 0;
		r.referenceMode = dm.hasL11 && dm.l11ReferenceMode;
		r.dolbyStyleCurve = dolbyStyle;
		r.curve = dolbyStyle ? "dolby_style" : curveName;
		return r;
	}

	void MapLut(float* lut, const struct pl_tone_map_params* params)
	{
		// PL_HDR_PQ scaling: params->input_* / output_* and the LUT values are PQ (0..1).
		// Note: libplacebo's sh_tone_map clamps the 1D LUT coordinate to [input_min, input_max],
		// so MapLut governs the in-range [input_min, input_max] domain.
		const Curve c = Build(params->input_min, params->input_avg, params->input_max, params->output_min, params->output_max);
		for (size_t i = 0; i < params->lut_size; ++i)
			lut[i] = static_cast<float>(c.Map(lut[i]));
	}

	bool OutputSupported(enum pl_color_transfer trc)
	{
		return trc == PL_COLOR_TRC_PQ || trc == PL_COLOR_TRC_GAMMA18 || trc == PL_COLOR_TRC_GAMMA20 ||
			trc == PL_COLOR_TRC_GAMMA22 || trc == PL_COLOR_TRC_GAMMA24 || trc == PL_COLOR_TRC_GAMMA26 ||
			trc == PL_COLOR_TRC_GAMMA28 || trc == PL_COLOR_TRC_BT_1886 || trc == PL_COLOR_TRC_SRGB;
	}

	std::string CannotRun(bool wanted, bool calibrationLut, enum pl_color_transfer trc, bool colourStageRuns,
		bool trimsShaderMissing)
	{
		if (!wanted)
			return std::string();
		if (calibrationLut)
			return "a calibration LUT is active";
		if (!OutputSupported(trc))
			return "unsupported output transfer";
		// DvHostStage pre-gates the slot (F-12: off is off, not a fallback); kept for other callers.
		if (!colourStageRuns)
			return "the colour tone-shape slot is off";
		if (trimsShaderMissing)
			return "shaders/DV trims.glsl did not load";
		return std::string();
	}

	std::vector<std::pair<const char*, double>> ShaderParameters(bool ictcp, const pl_raw_primaries* prim)
	{
		static const char* const names[9] = { "dv_lms00", "dv_lms01", "dv_lms02", "dv_lms10", "dv_lms11", "dv_lms12",
			"dv_lms20", "dv_lms21", "dv_lms22" };
		static const char* const inverse[9] = { "dv_ilms00", "dv_ilms01", "dv_ilms02", "dv_ilms10", "dv_ilms11", "dv_ilms12",
			"dv_ilms20", "dv_ilms21", "dv_ilms22" };
		std::vector<std::pair<const char*, double>> out = { { "dv_space", ictcp ? 1.0 : 0.0 } };
		if (!ictcp)
			return out;
		double m[3][3];
		const double r[2] = { prim ? prim->red.x : 0.708, prim ? prim->red.y : 0.292 };
		const double g[2] = { prim ? prim->green.x : 0.170, prim ? prim->green.y : 0.797 };
		const double b[2] = { prim ? prim->blue.x : 0.131, prim ? prim->blue.y : 0.046 };
		const double w[2] = { prim ? prim->white.x : 0.3127, prim ? prim->white.y : 0.3290 };
		OutputToLms(r, g, b, w, m);
		double mi[3][3]{};
		if (!Invert(m, mi))
		{
			static const double r2020[2] = { 0.708, 0.292 }, g2020[2] = { 0.170, 0.797 }, b2020[2] = { 0.131, 0.046 }, d65[2] = { 0.3127, 0.3290 };
			OutputToLms(r2020, g2020, b2020, d65, m);
			Invert(m, mi);
		}
		for (int k = 0; k < 9; ++k)
			out.emplace_back(names[k], m[k / 3][k % 3]);
		for (int k = 0; k < 9; ++k)
			out.emplace_back(inverse[k], mi[k / 3][k % 3]);
		return out;
	}

	void ToneSwitch::Apply(pl_color_map_params& params, const pl_tone_map_function* want)
	{
		if (!m_overridden || params.tone_mapping_function != m_applied)
			m_configured = params.tone_mapping_function;
		if (want)
		{
			params.tone_mapping_function = want;
			m_applied = want;
			m_overridden = true;
		}
		else if (m_overridden)
		{
			params.tone_mapping_function = m_configured;
			m_overridden = false;
		}
	}

	const pl_tone_map_function& Function()
	{
		static pl_tone_map_function f = []() {
			pl_tone_map_function g = {};
			g.name = "vp-dolby-style";
			g.description = "VP Dolby-style DV curve (ST 2094-10 Annex B form in PQ, L1-driven; approximation)";
			g.scaling = PL_HDR_PQ;
			g.map = MapLut;
			return g;
		}();
		return f;
	}
}

namespace Hdr10PlusCurve
{
	void MapLut(float* lut, const struct pl_tone_map_params* params)
	{
		// Note: libplacebo's sh_tone_map samples this 1D LUT over [input_min, input_max] (clamped at LUT borders);
		// Curve::MapPq's BTB/WTW continuations apply to direct analytical callers and signed LUT coordinates.
		if (!lut || !params || params->lut_size == 0)
			return;
		auto toNits = [](enum pl_hdr_scaling scaling, float v) -> double {
			if (scaling == PL_HDR_NITS)
				return static_cast<double>(v);
			if (scaling == PL_HDR_PQ)
				return v < 0.0f ? -DvMath::NitsFromPq(-static_cast<double>(v)) : DvMath::NitsFromPq(static_cast<double>(v));
			return v < 0.0f
				? -static_cast<double>(pl_hdr_rescale(scaling, PL_HDR_NITS, -v))
				: static_cast<double>(pl_hdr_rescale(scaling, PL_HDR_NITS, v));
		};
		auto fromNits = [](enum pl_hdr_scaling scaling, double nits) -> float {
			if (scaling == PL_HDR_NITS)
				return static_cast<float>(nits);
			if (scaling == PL_HDR_PQ)
				return static_cast<float>(nits < 0.0 ? -DvMath::PqFromNits(-nits) : DvMath::PqFromNits(nits));
			return nits < 0.0
				? -pl_hdr_rescale(PL_HDR_NITS, scaling, static_cast<float>(-nits))
				: pl_hdr_rescale(PL_HDR_NITS, scaling, static_cast<float>(nits));
		};
		const double sceneMinNits = toNits(params->input_scaling, params->input_min);
		double sceneMaxNits = (std::max)(static_cast<double>(params->hdr.scene_max[0]),
			(std::max)(static_cast<double>(params->hdr.scene_max[1]), static_cast<double>(params->hdr.scene_max[2])));
		if (!(sceneMaxNits > sceneMinNits))
			sceneMaxNits = toNits(params->input_scaling, params->input_max);
		// F124: guard degenerate spans (sceneMaxNits <= sceneMinNits even after input_max fallback)
		// so LUT border evaluation remains finite and continuous across the shadow threshold.
		if (!(sceneMaxNits > sceneMinNits))
			sceneMaxNits = sceneMinNits;
		const double displayMinNits = toNits(params->output_scaling, params->output_min);
		const double displayPeakNits = toNits(params->output_scaling, params->output_max);

		SceneHdr10PlusOotf ootf;
		const bool hasOotf = !(params->hdr.ootf.target_luma == 0.0f) ||
			params->hdr.ootf.num_anchors > 0 ||
			!(params->hdr.ootf.knee_x == 0.0f) || !(params->hdr.ootf.knee_y == 0.0f);
		if (hasOotf)
		{
			ootf.present = true;
			ootf.targetLuma = params->hdr.ootf.target_luma;
			ootf.kneeX = params->hdr.ootf.knee_x;
			ootf.kneeY = params->hdr.ootf.knee_y;
			ootf.numAnchors = params->hdr.ootf.num_anchors;
			const uint8_t copyCount = params->hdr.ootf.num_anchors <= SceneHdr10PlusOotf::kMaxAnchors
				? params->hdr.ootf.num_anchors : SceneHdr10PlusOotf::kMaxAnchors;
			ootf.monotonic = ootf.numAnchors <= SceneHdr10PlusOotf::kMaxAnchors &&
				!(ootf.kneeX == 0.0f && ootf.kneeY > 0.0f) &&
				!(ootf.kneeX >= 1.0f && ootf.kneeY < 1.0f);
			for (uint8_t i = 0; i < copyCount; ++i)
			{
				ootf.anchors[i] = params->hdr.ootf.anchors[i];
				if (!std::isfinite(ootf.anchors[i]) || ootf.anchors[i] < 0.0f || ootf.anchors[i] > 1.0f ||
					(i > 0 && ootf.anchors[i] < ootf.anchors[i - 1]))
					ootf.monotonic = false;
			}
		}
		const Curve c = Build(sceneMinNits, sceneMaxNits, hasOotf ? &ootf : nullptr,
			displayMinNits, displayPeakNits);
		if (params->input_scaling == PL_HDR_NITS && params->output_scaling == PL_HDR_NITS)
		{
			for (size_t i = 0; i < params->lut_size; ++i)
				lut[i] = static_cast<float>(c.MapNits(lut[i]));
		}
		else if (params->input_scaling == PL_HDR_PQ && params->output_scaling == PL_HDR_PQ)
		{
			for (size_t i = 0; i < params->lut_size; ++i)
				lut[i] = static_cast<float>(c.MapPq(lut[i]));
		}
		else
		{
			for (size_t i = 0; i < params->lut_size; ++i)
			{
				const double nitsIn = toNits(params->input_scaling, lut[i]);
				const double nitsOut = c.MapNits(nitsIn);
				lut[i] = fromNits(params->output_scaling, nitsOut);
			}
		}
	}

	const pl_tone_map_function& Function()
	{
		static pl_tone_map_function f = []() {
			pl_tone_map_function g = {};
			g.name = "vp-st2094-40";
			g.description = "VP SMPTE ST 2094-40 (HDR10+) linear-luminance Bezier OOTF tone curve";
			g.scaling = PL_HDR_NITS;
			g.map = MapLut;
			return g;
		}();
		return f;
	}
}

namespace DmCurve
{
	const std::vector<size_t>& Candidates()
	{
		static const std::vector<size_t> c = { 256, 512, 1024, 2048, 4096 };
		return c;
	}

	double LutInterpolationError(const DvDolbyStyle::Curve& c, size_t size)
	{
		if (c.identity || size < 2 || !std::isfinite(c.sMin) || !std::isfinite(c.sMax) ||
			!std::isfinite(c.tMin) || !std::isfinite(c.tMax) ||
			!std::isfinite(c.c1) || !std::isfinite(c.c2) || !std::isfinite(c.c3) ||
			!(c.sMax > c.sMin))
			return 0.0;
		const double span = c.sMax - c.sMin;
		if (!std::isfinite(span) || !(span > 0.0))
			return 0.0;
		std::vector<double> lut(size);
		for (size_t i = 0; i < size; ++i)
		{
			lut[i] = c.Map(c.sMin + span * static_cast<double>(i) / static_cast<double>(size - 1));
			if (!std::isfinite(lut[i]))
				return 0.0;
		}
		const double firstRaw = std::ceil(c.sMin * kCodeScale);
		const double lastRaw = std::floor(c.sMax * kCodeScale);
		if (!std::isfinite(firstRaw) || !std::isfinite(lastRaw))
			return 0.0;
		const long first = firstRaw < 0.0 ? 0L : (firstRaw > 4095.0 ? 4096L : static_cast<long>(firstRaw));
		const long last = lastRaw < 0.0 ? -1L : (lastRaw > 4095.0 ? 4095L : static_cast<long>(lastRaw));
		double worst = 0.0;
		for (long code = first; code <= last; ++code)
		{
			const double x = static_cast<double>(code) / kCodeScale;
			double pos = (x - c.sMin) / span * static_cast<double>(size - 1);
			if (pos < 0.0) pos = 0.0;
			size_t i = static_cast<size_t>(pos);
			if (i >= size - 1) i = size - 2;
			const double f = pos - static_cast<double>(i);
			const double interpolated = lut[i] + (lut[i + 1] - lut[i]) * f;
			const double exact = c.Map(x);
			if (std::isfinite(interpolated) && std::isfinite(exact))
				worst = (std::max)(worst, std::fabs(interpolated - exact) * kCodeScale);
		}
		return worst;
	}

	LutChoice ChooseLutSize(const DvDolbyStyle::Curve& c, double maxErrorCodes)
	{
		LutChoice r;
		if (c.identity || !std::isfinite(c.sMin) || !std::isfinite(c.sMax) ||
			!std::isfinite(c.tMin) || !std::isfinite(c.tMax) ||
			!std::isfinite(c.c1) || !std::isfinite(c.c2) || !std::isfinite(c.c3) ||
			!(c.sMax > c.sMin))
			return r;
		for (size_t size : Candidates())
		{
			r.size = size;
			r.errorCodes = LutInterpolationError(c, size);
			if (r.errorCodes <= maxErrorCodes)
				return r;
		}
		r.withinBudget = false;
		return r;
	}

	Recovery RecoveryFromNeed(const SourceIdentity::QualityView& view, double configured, int msWeight)
	{
		Recovery r;
		r.status = SourceIdentity::ConsumerStatus(view, SourceIdentity::QualityConsumer::ContrastRecovery);
		r.needed = SourceIdentity::ContrastRecoveryActive(view);
		r.value = r.needed ? configured : 0.0;
		bool scaledNeeded = true;
		double scaled = r.value;
		if (r.needed && ValidMsWeight(msWeight) && DvFidelity::ScaleContrastRecovery(msWeight, r.value, scaledNeeded, scaled))
			r.value = scaled;
		return r;
	}

	void MapSwitch::Apply(pl_color_map_params& params, bool active, size_t lutSize, bool setRecovery, double recovery)
	{
		if (!m_overridden || params.lut_size != m_appliedLut)
			m_configuredLut = params.lut_size;
		if (!m_overridden || params.contrast_recovery != m_appliedRecovery)
			m_configuredRecovery = params.contrast_recovery;
		if (active)
		{
			// W23-NEON-M2: restore configured baseline whenever lutSize == 0 or !setRecovery so a
			// previous non-identity scene's override never leaks into an identity / unmeasured scene.
			params.lut_size = lutSize > 0 ? static_cast<decltype(params.lut_size)>(lutSize) : m_configuredLut;
			params.contrast_recovery = setRecovery ? static_cast<decltype(params.contrast_recovery)>(recovery) : m_configuredRecovery;
			m_appliedLut = params.lut_size;
			m_appliedRecovery = params.contrast_recovery;
			m_overridden = true;
		}
		else if (m_overridden)
		{
			params.lut_size = m_configuredLut;
			params.contrast_recovery = m_configuredRecovery;
			m_overridden = false;
		}
	}

	float MapSwitch::ConfiguredRecovery(const pl_color_map_params& params) const
	{
		return m_overridden && params.contrast_recovery == m_appliedRecovery ? m_configuredRecovery : params.contrast_recovery;
	}
}

DvHostStage::DvHostStage(CustomHookChain::Loader loader, Engage engage, Release release)
	: m_trimsHook(loader), m_dmPreHook(loader), m_appearanceHook(std::move(loader)), m_engage(std::move(engage)), m_release(std::move(release))
{}

void DvHostStage::PrepareDvFidelityFrame(pl_frame& renderImage, const DvHostFidelity::FrameInputs& in)
{
	m_fidelitySwitches = in.switches;
	DvHostFidelity::PrepareDvFidelityFrame(m_fidelityFrame, renderImage, in);   // VPV-FALLBACK DV metadata switches (M3)
	if (m_fidelityFrame.heldByTemporal)
		m_engage("DV metadata switches", "held off while the temporal renderer (smooth motion / deinterlace) runs: "
			+ DvHostFidelity::HeldSwitches(m_fidelitySwitches));
	else
		m_release("DV metadata switches");
}

bool DvHostStage::ApplyL5PeakDetectCrop(bool trustedAvail, int tL, int tT, int tR, int tB,
	const VpvDolbyVisionMetadata* dm, int w, int h, pl_render_params& fp, const pl_rect2df* imageCrop)
{
	return DvHostFidelity::ApplyL5PeakDetectCrop(trustedAvail, tL, tT, tR, tB, dm, w, h,
		m_fidelityFrame.peakDetectScratch, fp, imageCrop);
}

void DvHostStage::OnDvResyncRelatch(pl_renderer processingRenderer, pl_color_map_params* colorMapParams)
{
	m_lutKeyValid = false;
	m_lastToneCurve = DvDolbyStyle::Curve();
	ResetHdr10PlusState();
	// Reverse override order of PrepareToneAndTrims (m_toneSwitch -> m_mapSwitch -> m_fidelitySwitch):
	// restore saved configured baselines into colorMapParams (when supplied) BEFORE clearing override latches.
	DvHostFidelity::OnDvResyncRelatch(m_fidelityFrame, m_fidelitySwitch, processingRenderer, colorMapParams);
	m_mapSwitch.Reset(colorMapParams);
	m_toneSwitch.Reset(colorMapParams);
}

bool DvHostStage::Hdr10PlusLutKey::Matches(const Hdr10PlusLutKey& o) const
{
	if (!valid || !o.valid || sceneValid != o.sceneValid || sceneMaxPresent != o.sceneMaxPresent ||
		sceneMinNits != o.sceneMinNits || sceneMaxNits != o.sceneMaxNits ||
		displayMinNits != o.displayMinNits || displayPeakNits != o.displayPeakNits ||
		ootfPresent != o.ootfPresent || ootfMonotonic != o.ootfMonotonic ||
		ootfTargetLuma != o.ootfTargetLuma || ootfKneeX != o.ootfKneeX ||
		ootfKneeY != o.ootfKneeY || ootfNumAnchors != o.ootfNumAnchors)
		return false;
	for (uint8_t i = 0; i < ootfNumAnchors && i < SceneHdr10PlusOotf::kMaxAnchors; ++i)
		if (ootfAnchors[i] != o.ootfAnchors[i])
			return false;
	return true;
}

SceneDescriptor DvHostStage::ActiveHdr10PlusFallbackScene(const SceneDescriptor& staticBase) const
{
	if (!m_hdr10PlusDtmFallback.Current().active || !m_hdr10PlusDtmFallback.IsInitialized())
		return SceneDescriptor{};
	return m_hdr10PlusDtmFallback.ToMeasuredScene(staticBase);
}

void DvHostStage::PublishHdr10PlusStatus(const std::string& status, bool showInCtrlI)
{
	m_hdr10PlusStatus = status;
	const std::string shown = showInCtrlI ? status : std::string();
	std::lock_guard<std::mutex> guard(m_hdr10PlusShownMutex);
	m_hdr10PlusShown = shown;
}

std::string DvHostStage::Hdr10PlusStatusShown() const
{
	std::lock_guard<std::mutex> guard(m_hdr10PlusShownMutex);
	return m_hdr10PlusShown;
}

void DvHostStage::ResetHdr10PlusState()
{
	m_hdr10PlusLutKey = Hdr10PlusLutKey{};
	m_hdr10PlusLutChoice = DmCurve::LutChoice{};
	m_lastHdr10PlusCurve = Hdr10PlusCurve::Curve();
	m_hdr10PlusDtmFallback.Reset();
	m_hdr10PlusToneRunning = false;
	if (m_hdr10PlusMetadataEngaged)
	{
		m_release("HDR10+ metadata");
		m_hdr10PlusMetadataEngaged = false;
	}
	if (m_hdr10PlusFallbackEngaged)
	{
		m_release("HDR10+ DTM fallback");
		m_hdr10PlusFallbackEngaged = false;
	}
	if (m_hdr10PlusLutEngaged)
	{
		m_release("HDR10+ tone LUT");
		m_hdr10PlusLutEngaged = false;
	}
	PublishHdr10PlusStatus("HDR10+: off", false);
	m_hdr10PlusLutStatus.clear();
}

void DvHostStage::PrepareHdr10PlusDtmFallback(bool hdr10PlusEnabled, bool hasDynamicMetadata,
	double measuredPeakNits, double measuredAvgNits, double sourceRateHz, bool confirmedCut,
	bool peakDetectionEnabled, bool cadenceRepeat)
{
	if (!hdr10PlusEnabled)
	{
		if (m_hdr10PlusFallbackEngaged)
		{
			m_release("HDR10+ DTM fallback");
			m_hdr10PlusFallbackEngaged = false;
		}
		m_hdr10PlusDtmFallback.Reset();
		if (!m_hdr10PlusToneRunning)
			PublishHdr10PlusStatus("HDR10+: off", false);
		return;
	}
	if (hasDynamicMetadata)
	{
		m_hdr10PlusDtmFallback.OnDynamicMetadataPresent(measuredPeakNits, measuredAvgNits);
		if (m_hdr10PlusFallbackEngaged)
		{
			m_release("HDR10+ DTM fallback");
			m_hdr10PlusFallbackEngaged = false;
		}
		return;
	}
	// CR:CO-C17: peak_detection off keeps measured-peak DTM fallback inactive.
	if (!peakDetectionEnabled)
	{
		if (m_hdr10PlusFallbackEngaged)
		{
			m_release("HDR10+ DTM fallback");
			m_hdr10PlusFallbackEngaged = false;
		}
		m_hdr10PlusDtmFallback.Reset();
		PublishHdr10PlusStatus("HDR10+ DTM fallback: off (peak_detection off)", true);
		return;
	}
	const Hdr10PlusDtmFallback::State& st = (cadenceRepeat && m_hdr10PlusDtmFallback.Current().active)
		? m_hdr10PlusDtmFallback.Current()
		: m_hdr10PlusDtmFallback.StepFallback(
			measuredPeakNits, measuredAvgNits, sourceRateHz, confirmedCut);
	const char* const steadyFallbackReason = m_hdr10PlusDtmFallback.IsInitialized()
		? (st.droppedMidStream
			? "HDR10+ DTM fallback: metadata dropped mid-stream (measured envelope active)"
			: "HDR10+ DTM fallback: dynamic metadata absent (measured envelope active)")
		: (st.droppedMidStream
			? "HDR10+ DTM fallback: metadata dropped mid-stream (awaiting valid measured peak)"
			: "HDR10+ DTM fallback: dynamic metadata absent (awaiting valid measured peak)");
	m_engage("HDR10+ DTM fallback", steadyFallbackReason);
	m_hdr10PlusFallbackEngaged = true;
	PublishHdr10PlusStatus(st.statusText, true);
}

void DvHostStage::OnTunnelState(bool tunnelActive, const VpvDolbyVisionMetadata* dm, bool container12Bit)
{
	// A black tunnel picture (lost DM or header) lists "Dolby Vision metadata" and shows no held or static DM.
	const VpDvResync::DvBlackFacts black{ tunnelActive, dm != nullptr, dm && dm->valid, dm && dm->requiresBlackFrame, container12Bit };
	const char* blackReason = VpDvResync::DvMetadataBlackReason(black);   // a literal: no allocation unless engaged
	if (blackReason) m_engage(VpDvResync::DvMetadataBlackId(), blackReason);
	else m_release(VpDvResync::DvMetadataBlackId());
	std::string dvMetadataReason;
	if (!blackReason && tunnelActive && dm && DvMetadataHold::FallbackReason(*dm, dvMetadataReason))
		m_engage("DV metadata", dvMetadataReason);
	else
		m_release("DV metadata");
	// F164 (matching pre-regraft ce6710738): do not double up with "Dolby Vision metadata" (black) or "DV metadata" (held/static).
	if (!tunnelActive || blackReason || !dvMetadataReason.empty())
	{
		m_release("Dolby Vision source range");
		m_release("Dolby Vision scene metadata");
	}
	else if (dm && dm->valid)
	{
		pl_hdr_metadata hdr{};
		const DolbyVisionLuminanceStatus luminance = DolbyVisionLuminancePolicy::Apply(*dm, hdr);
		if (luminance.sourceRangeFromMetadata)
			m_release("Dolby Vision source range");
		else
			m_engage("Dolby Vision source range", "the DM's source range is invalid: the static range is used");
		if (luminance.sceneAvailable)
			m_release("Dolby Vision scene metadata");
		else
			m_engage("Dolby Vision scene metadata", "no L1: tone mapping from the source range, not per scene");
	}
	else
	{
		m_release("Dolby Vision source range");
		m_release("Dolby Vision scene metadata");
	}
	if (!tunnelActive)
		m_release("Dolby Vision trims");
}

bool DvHostStage::SyncContainer(bool dolbyVisionTunnel, const std::string& containerName, const std::string& dvDisplayMapping)
{
	const FallbackCatalog::Decision row = DmContainer::ContainerRow(dolbyVisionTunnel, containerName, dvDisplayMapping);
	// VPV-FALLBACK DV display mapping: container
	if (row.engaged) m_engage(row.id.c_str(), row.reason);
	else m_release(row.id.c_str());
	return DmContainer::VpMapping(dolbyVisionTunnel, containerName, dvDisplayMapping);
}

void DvHostStage::SyncCalibrationLut(const std::string& configuredStage, const std::string& resolvedStage, bool lutThisFrame)
{
	const FallbackCatalog::Decision row = DmContainer::LutRow(configuredStage, resolvedStage, lutThisFrame);
	// VPV-FALLBACK calibration LUT: display mapping
	if (row.engaged) m_engage(row.id.c_str(), row.reason);
	else m_release(row.id.c_str());
}

std::string DvHostStage::IngressSuffix(const VpvDolbyVisionMetadata& dm) const
{
	const std::string fidelity = DvHostFidelity::StatusText(m_fidelitySwitches, m_fidelityFrame, m_fidelitySwitch);
	return "; " + m_trimsStatus + "; " + m_toneStatus + DvMetadataHold::StatusSuffix(dm) +
		DvTunnelPolicy::DebandStatus(m_debandSkipped, m_vpDebandSkipped) + (fidelity.empty() ? std::string() : "; " + fidelity);
}

bool DvHostStage::SkipVpDeband(bool dolbyVisionPicture, bool vpDebandOn, std::string& debandState)
{
	m_vpDebandSkipped = DvTunnelPolicy::SkipVpDeband(dolbyVisionPicture, vpDebandOn);
	if (m_vpDebandSkipped)
	{
		debandState = "VP deband: off on Dolby Vision tunnel pictures (12-bit opponent planes before the decode)";
		m_engage("VP deband", "off on the DV tunnel planes (no deband after decode yet)");
	}
	else
		m_release("VP deband");
	return m_vpDebandSkipped;
}

bool DvHostStage::SkipPlaneDeband(bool tunnelFixes, bool dolbyVisionPicture, bool debandRequested)
{
	m_debandSkipped = tunnelFixes && DvTunnelPolicy::SkipPlaneDeband(dolbyVisionPicture) && debandRequested;
	if (m_debandSkipped)
	{
		if (!m_debandSkipLogged)
			DebugLog::Log("libplacebo deband: off on Dolby Vision tunnel pictures (12-bit opponent planes before the decode; DvTunnelPolicy.h)");
		m_debandSkipLogged = true;
	}
	return m_debandSkipped;
}

void DvHostStage::ReleaseHooks()
{
	m_trimsHook.Clear();
	m_trimsConfigured = false;
	m_dmPreHook.Clear();
	m_dmPreConfigured = false;
	m_appearanceHook.Clear();
	m_appearanceConfigured = false;
	m_appearanceLut.Release();
	m_trimsShaderMissing = false;
	m_fidelityFrame.sceneLatchActive = false;
	m_fidelityFrame.sceneStartedOnLateTableFallback = false;
	m_fidelityFrame.hasSceneLatchCounter = false;
	m_fidelityFrame.lastSceneLatchCounter = 0;
}

void DvHostStage::ResetParameterSwitches()
{
	m_toneSwitch.Reset();
	m_mapSwitch.Reset();
	DvHostFidelity::ResetColorMapSwitch(m_fidelitySwitch);
}

void DvHostStage::SyncProjectionEpoch(uint64_t epoch)
{
	if (epoch != m_lastProjectionEpoch) {
		m_lastProjectionEpoch = epoch;
		ResetParameterSwitches();
	}
}

const DmPreDeband::Decision& DvHostStage::PrepareDmPreDeband(const DmPreDeband::Inputs& in, const CustomHookChain::TemplateValues& hookTemplates)
{
	m_dmPreDecision = DmPreDeband::Decide(in);
	if (m_dmPreDecision.active) {
		if (!m_dmPreConfigured) {
			ConfiguredShaderRule r;
			r.name = "vp_dm_pre_deband";
			r.filename = "vp_dm_pre_deband.glsl";
			m_dmPreHook.Configure({ r });
			m_dmPreConfigured = true;
		}
		m_dmPreHook.Ensure(hookTemplates);
	}
	else if (in.originalPathway || !in.slotRuns || DmPreDeband::ParseMode(in.mode) == DmPreDeband::Mode::Off)
	{
		m_dmPreHook.Clear();
		m_dmPreConfigured = false;
	}
	return m_dmPreDecision;
}

void DvHostStage::FinishDmPreDeband(size_t collected)
{
	const bool missing = m_dmPreDecision.active && collected == 0;
	const FallbackCatalog::Decision fb = FallbackCatalog::DvPostDecodeDeband(m_dmPreDecision.fallbackEngaged || missing,
		missing ? "shaders\\vp_dm_pre_deband.glsl did not load" : m_dmPreDecision.reason);
	if (fb.engaged) m_engage(fb.id.c_str(), fb.reason); // VPV-FALLBACK DV deband
	else m_release(fb.id.c_str());
	m_dmPreStatus = missing ? "DV deband: off (shaders\\vp_dm_pre_deband.glsl did not load)" : m_dmPreDecision.status;
	if (m_dmPreStatus != m_dmPreLogged) {
		m_dmPreLogged = m_dmPreStatus;
		DebugLog::Log("%s", m_dmPreStatus.c_str());
	}
}

const DvTrimSelection::Selection* DvHostStage::TakeTrimsSelection()
{
	return std::exchange(m_trimsEvaluated, false) ? &m_trimsSelection : nullptr;
}

std::string DvHostStage::AppearanceStatusShown() const
{
	std::lock_guard<std::mutex> guard(m_appearanceShownMutex);
	return m_appearanceShown;
}

const AppearanceStage::Decision& DvHostStage::PrepareAppearance(AppearanceStage::Inputs in, const CustomHookChain::TemplateValues& hookTemplates,
	uint64_t displayedCuts, pl_gpu gpu, bool dvSceneRefresh, int outputBits)
{
	in.atCut = (displayedCuts != m_cutsSeen) || dvSceneRefresh;
	m_cutsSeen = displayedCuts;
	m_appearanceDecision = AppearanceStage::Decide(in, m_roomSmoother);
	if (m_appearanceDecision.active)
	{
		if (!m_appearanceConfigured) {
			ConfiguredShaderRule rule;
			rule.name = "vp_cam16_appearance";
			rule.filename = "vp_cam16_appearance.glsl";
			m_appearanceHook.Configure({ rule });
			m_appearanceConfigured = true;
		}
		m_appearanceHook.Ensure(hookTemplates);
		// Without pl_mpv_user_shader_set_texture (the stable 7.360 lane) the LUT can never be bound, so baking it only cost GPU work,
		// VRAM and cold compiles on the render thread; the analytic path was already the one drawn. Record the same visible fallback.
		if (gpu && Cam16LutCache::SetTextureSupported())
			m_appearanceLut.Ensure(gpu, m_appearanceDecision.parameters, in.atCut, outputBits);
		else if (gpu)
			m_appearanceLut.RecordFallback(Cam16LutCache::kSetTextureUnavailableReason);
	}
	else
	{
		std::vector<const pl_hook*> hooks;
		m_appearanceHook.Collect(false, hooks);
		for (const pl_hook* hk : hooks)
			m_appearanceLut.UnbindHook(hk);
		if (!in.on)
		{
			m_appearanceLut.Release();
			m_appearanceHook.Clear();
			m_appearanceConfigured = false;
		}
	}
	m_appearanceWanted = in.on;
	return m_appearanceDecision;
}

void DvHostStage::FinishAppearance(size_t collected)
{
	const bool shaderMissing = m_appearanceDecision.active && collected == 0;
	auto sync = [this](const FallbackCatalog::Decision& d) {
		if (d.engaged) m_engage(d.id.c_str(), d.reason);
		else m_release(d.id.c_str());
	};
	const bool live = m_appearanceDecision.active && !shaderMissing;
	const RoomLight::Resolved& room = m_appearanceDecision.room;
	// VPV-FALLBACK Colour appearance
	sync(FallbackCatalog::AppearanceShader(shaderMissing));
	// VPV-FALLBACK room light sensor
	sync(FallbackCatalog::RoomLightSensor(live && room.sensorHeld, live && room.sensorDecaying, live && room.sensorMissing));
	// VPV-FALLBACK appearance: L11 reference mode / calibration LUT / output transfer / 3D LUT
	sync(FallbackCatalog::AppearanceL11Reference(m_appearanceWanted && m_appearanceDecision.l11Ignored));
	sync(FallbackCatalog::AppearanceCalibrationLut(m_appearanceWanted && m_appearanceDecision.lutConflict));
	sync(FallbackCatalog::AppearanceOutputTransfer(m_appearanceWanted && m_appearanceDecision.transferUnsupported));   // VPV-FALLBACK appearance: output transfer
	const std::string& lutFb = m_appearanceLut.LastFallbackReason(); // VPV-FALLBACK appearance: 3D LUT
	const bool lutFallback = live && !lutFb.empty();
	sync(FallbackCatalog::AppearanceLut(lutFallback, lutFb));
	std::string baseStatus;
	if (shaderMissing)
		baseStatus = "appearance: shader missing (shaders\\vp_cam16_appearance.glsl did not load)";
	else if (m_appearanceWanted)
	{
		baseStatus = lutFallback
			? m_appearanceDecision.status + " [analytic fallback: " + lutFb + "]"
			: m_appearanceDecision.status;
	}
	else
		baseStatus = "appearance: off";
	// P6-CAM16: the 3D LUT's rebakes per second and baked-key age ride on the shown status (never in the change log).
	const std::string shownStatus = (m_appearanceWanted && live && !lutFallback) ? baseStatus + m_appearanceLut.StatusSuffix() : baseStatus;
	if (shownStatus != m_appearanceStatus)
	{
		m_appearanceStatus = shownStatus;
		std::lock_guard<std::mutex> guard(m_appearanceShownMutex);
		m_appearanceShown = m_appearanceStatus;
	}
	if (baseStatus != m_appearanceLogged)   // on change only
	{
		m_appearanceLogged = baseStatus;
		DebugLog::Log("%s%s", baseStatus.c_str(), m_appearanceWanted ? " (replaces the gamma boost and saturation steps)" : "");
	}
}

void DvHostStage::PrepareToneAndTrims(const Frame& f, pl_color_map_params& colorMapParams,
	const CustomHookChain::TemplateValues& hookTemplates, bool& trimsWanted, ParameterList& trimsParams)
{
	m_pending = Pending();
	m_trimsWillRun = false;
	m_trimsEvaluated = false;
	m_trimsTargetNits = 0.0;
	m_trimsSaturationGain = 1.0;
	m_trimAuthoredTargetNits = 0.0;
	trimsWanted = false; // GEM-016: the caller may hand in last frame's buffer (TrimsParameterBuffer)
	trimsParams.clear();
	const bool trimsEffective = f.trims && f.trimsStageRuns;
	m_pending.trims = f.trims;
	m_pending.trimsStageRuns = f.trimsStageRuns;   // GEM-004 part 2 (AMEND: the dm_trims slot, CF-1 P3)
	if (!trimsEffective)
		m_trimsShaderMissing = false;   // GEM-009 / T1-07a: dv_trims or dm_trims slot off clears the missing-shader flag
	m_pending.lut = f.target.lut != nullptr;
	m_pending.dm = f.dm;
	m_pending.dvFidelity = f.dvFidelity;
	m_pending.libplaceboCurve = f.libplaceboCurve;
	const pl_frame& renderImage = f.image;
	const pl_frame& target = f.target;
	const bool dvToneDolby = f.colourStageRuns &&
		DvDolbyStyle::ParseMode(f.toneMappingMode) == DvDolbyStyle::Mode::DolbyStyle;
	const bool dvTonePicture = renderImage.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION && f.dm && f.dm->valid;
	m_pending.dvTonePicture = dvTonePicture;
	const std::string dvToneFallback = DvDolbyStyle::CannotRun(dvToneDolby && dvTonePicture, target.lut != nullptr,
		target.color.transfer, f.colourStageRuns, trimsEffective && m_trimsShaderMissing);
	m_toneDolbyRunning = dvToneDolby && dvTonePicture && dvToneFallback.empty();
	m_fidelityFrame.ictcpHueNeedsDolbyStyle = m_fidelitySwitches.ictcpHue && dvTonePicture && !m_toneDolbyRunning;
	// CF1-FIN SHOULD A: a DV picture whose VP display mapping (the trims or the Dolby-style curve) wants to run: both stop
	// with libplacebo's LUT before them, so calibration_lut_stage auto takes the VP stage for them (from the next frame).
	m_dmWantsLutAfter = dvTonePicture && (trimsEffective || dvToneDolby);
	// Sweep 2C (SW2C-11): SMPTE ST 2094-40 (HDR10+) applies strictly to SMPTE ST 2084 PQ sources, never ITU-R BT.2100 HLG.
	const bool pqHdrSource = renderImage.color.transfer == PL_COLOR_TRC_PQ;
	const bool hdr10PlusEnabledOnSource = !dvTonePicture && pqHdrSource && f.hdr10PlusEnabled && f.colourStageRuns;
	const bool hdr10PlusDynamic = hdr10PlusEnabledOnSource &&
		f.scene != nullptr && f.scene->source == SceneMetadataSource::Hdr10Plus;
	const bool hdr10PlusDtmEpisode = hdr10PlusEnabledOnSource &&
		f.scene != nullptr && f.scene->source == SceneMetadataSource::Measured &&
		m_hdr10PlusDtmFallback.Current().active;
	const bool hdr10PlusInvalidFallback = hdr10PlusDynamic && !f.scene->valid &&
		f.peakDetectionEnabled && m_hdr10PlusDtmFallback.Current().active &&
		m_hdr10PlusDtmFallback.IsInitialized();
	const bool hdr10PlusCandidate = hdr10PlusDynamic || hdr10PlusDtmEpisode;
	const bool hdr10PlusToneRunning = (hdr10PlusCandidate && f.scene->valid) || hdr10PlusInvalidFallback;
	m_hdr10PlusToneRunning = hdr10PlusToneRunning;
	const pl_tone_map_function* toneFn = nullptr;
	if (m_toneDolbyRunning)
		toneFn = &DvDolbyStyle::Function();
	else if (hdr10PlusToneRunning)
		toneFn = &Hdr10PlusCurve::Function();
	// SCO-C-4: Dolby-style could not run: no substitute curve; the configured libplacebo curve stays in force
	// (toneFn null restores it), and the fallback entry below names it.
	m_toneSwitch.Apply(colorMapParams, toneFn);
	pl_color_space display = target.color;
	pl_color_space_infer(&display);
	const DvFidelity::GamutClass displayGamut = DvHostFidelity::GamutFromPlPrimaries(display.primaries);
	DvTrimSelection::Selection preSelection;
	bool sceneLateTableLatched = false;
	if (dvTonePicture)
	{
		// F59: detect scene boundaries from shared U7 sceneCut or DV scene_refresh_flag, and deduplicate repeat
		// refreshes of the same source frame counter. Held DM packets (reusedPreviousDm / dmHoldPhase) KEEP
		// their trims; only an actually late gamut table (f.gamutTableLate) latches LegacyTrimsPass placement.
		const bool isFreshCounter = (f.counter == 0) || !m_fidelityFrame.hasSceneLatchCounter ||
			(f.counter != m_fidelityFrame.lastSceneLatchCounter);
		const bool rawSceneBoundary = f.sceneCut || m_fidelityFrame.lastFrameSceneRefresh ||
			(f.dvFidelity != nullptr && f.dvFidelity->sceneRefreshFlag);
		const bool newScene = isFreshCounter && rawSceneBoundary;
		const bool onLateTableFallback = f.gamutTableLate;
		if (f.counter != 0)
		{
			m_fidelityFrame.hasSceneLatchCounter = true;
			m_fidelityFrame.lastSceneLatchCounter = f.counter;
		}
		sceneLateTableLatched = DvHostFidelity::UpdateSceneLateTableFallbackLatch(
			m_fidelityFrame, newScene, onLateTableFallback);
	}
	else
	{
		m_fidelityFrame.sceneLatchActive = false;
		m_fidelityFrame.sceneStartedOnLateTableFallback = false;
		m_fidelityFrame.hasSceneLatchCounter = false;
		m_fidelityFrame.lastSceneLatchCounter = 0;
	}
	const bool hasPreSelection = dvTonePicture && (m_toneDolbyRunning || trimsEffective);
	if (hasPreSelection)
		preSelection = DvTrimSelection::Select(*f.dm, display.hdr.max_luma, displayGamut, f.dvFidelity, &m_fidelitySwitches, sceneLateTableLatched);
	const DvFidelity::EffectiveL1 effL1 = dvTonePicture
		? DvSignalLevels::ComputeEffectiveL1(*f.dm, m_fidelitySwitches.l3SceneMin ? f.dvFidelity : nullptr)
		: DvFidelity::EffectiveL1{};
	const bool dvL1Valid = dvTonePicture && f.colourStageRuns && !m_fidelityFrame.heldByTemporal &&
		effL1.valid && effL1.maxPq > 0;
	const bool wantCieY = m_fidelitySwitches.l1CieY && dvL1Valid;
	const enum pl_hdr_metadata_type configuredMeta =
		(!m_fidelitySwitch.metaOverridden || colorMapParams.metadata != m_fidelitySwitch.appliedMeta)
		? colorMapParams.metadata : m_fidelitySwitch.configuredMeta;
	const enum pl_hdr_metadata_type effectiveMeta = wantCieY ? PL_HDR_METADATA_CIE_Y : configuredMeta;
	// CF-1 P4 (DmCurve.h): the tone LUT size from the interpolation measurement and the contrast recovery from the P14 need
	// (+ T1.5 ms_weight), Dolby-style DV pictures only; everything else gets the configured values back (Original = Bill).
	{
		DmCurve::LutChoice lutChoice;
		if (m_toneDolbyRunning)
		{
			// W23-DV-M2: infer src & screen together via pl_color_space_infer_map so ChooseLutSize hashes
			// the exact inferred src.min_luma / max_luma that libplacebo hands to DvDolbyStyle::MapLut.
			pl_color_space srcSpace = renderImage.color;
			pl_color_space screen = target.color;
			pl_color_space_infer_map(&srcSpace, &screen);
			const pl_hdr_metadata& src = srcSpace.hdr;
			// W23-DV-M2: the inferred src.min_luma MapLut sees (its PL_COLOR_HDR_BLACK floor = 0 only with dv_l3_scene_min).
			const double sMin = (m_fidelitySwitches.l3SceneMin && src.min_luma <= PL_COLOR_HDR_BLACK) ? 0.0 : DvMath::PqFromNits(src.min_luma);
			const bool hasCieY = src.max_pq_y > 0.0f && src.avg_pq_y > 0.0f;
			const float hdr10PlusMax = (std::max)(src.scene_max[0], (std::max)(src.scene_max[1], src.scene_max[2]));
			const bool hasHdr10Plus = hdr10PlusMax > 0.0f && src.scene_avg > 0.0f;
			double sAvg = 0.0;
			double sMax = DvMath::PqFromNits(src.max_luma);
			switch (effectiveMeta)
			{
			case PL_HDR_METADATA_CIE_Y:
				if (hasCieY)
				{
					sMax = src.max_pq_y;
					sAvg = src.avg_pq_y;
				}
				break;
			case PL_HDR_METADATA_HDR10PLUS:
				if (hasHdr10Plus)
				{
					sMax = DvMath::PqFromNits(hdr10PlusMax);
					sAvg = DvMath::PqFromNits(src.scene_avg);
				}
				break;
			case PL_HDR_METADATA_HDR10:
				if (src.max_cll > 0.0f)
					sMax = DvMath::PqFromNits(src.max_cll);
				break;
			case PL_HDR_METADATA_NONE:
				break;
			case PL_HDR_METADATA_ANY:
			default:
				if (hasCieY)
				{
					sMax = src.max_pq_y;
					sAvg = src.avg_pq_y;
				}
				else if (hasHdr10Plus)
				{
					sMax = DvMath::PqFromNits(hdr10PlusMax);
					sAvg = DvMath::PqFromNits(src.scene_avg);
				}
				else if (src.max_cll > 0.0f)
				{
					sMax = DvMath::PqFromNits(src.max_cll);
				}
				break;
			}
			const double key[5] = { sMin, sAvg, sMax,
				DvMath::PqFromNits(screen.hdr.min_luma), DvMath::PqFromNits(screen.hdr.max_luma) };
			if (!m_lutKeyValid || !std::equal(key, key + 5, m_lutKey))
			{
				std::copy(key, key + 5, m_lutKey);
				m_lutKeyValid = true;
				m_lastToneCurve = DvDolbyStyle::Build(key[0], key[1], key[2], key[3], key[4]);
				m_lutChoice = DmCurve::ChooseLutSize(m_lastToneCurve);
			}
			lutChoice = m_lutChoice;
		}
		DmCurve::Recovery recovery;
		// R2-FIX-DVFID H5: the P14 need decides (CF-1 P4); dv_ms_weight may only lower it; no view = configured (base).
		const int dvMsWeight = (m_fidelitySwitches.msWeight && hasPreSelection && preSelection.level != DvTrimSelection::Level::None)
			? preSelection.msWeight : DmCurve::kMsWeightUnspecified;
		const bool useRecovery = m_toneDolbyRunning && f.quality != nullptr;
		if (useRecovery)
			recovery = DmCurve::RecoveryFromNeed(*f.quality, m_mapSwitch.ConfiguredRecovery(colorMapParams), dvMsWeight);
		if (hdr10PlusToneRunning)
		{
			SceneDescriptor fallbackSceneStorage;
			const SceneDescriptor* activeScene = f.scene;
			if (hdr10PlusInvalidFallback)
			{
				fallbackSceneStorage = m_hdr10PlusDtmFallback.ToMeasuredScene(*f.scene);
				activeScene = &fallbackSceneStorage;
			}
			// MEDIUM-2: cache Hdr10PlusCurve + ChooseLutSize keyed on scene + display + OOTF
			// (mirrors m_lutKey on the adjacent DV path: zero per-frame allocations on static shots).
			Hdr10PlusLutKey key;
			key.valid = true;
			key.sceneValid = activeScene->valid;
			key.sceneMaxPresent = activeScene->sceneMax.present && activeScene->sceneMax.nits > 0.0f;
			key.sceneMinNits = activeScene->mastering.min.present ? static_cast<double>(activeScene->mastering.min.nits) : 0.0;
			if (activeScene->sceneMax.present && activeScene->sceneMax.nits > 0.0f)
				key.sceneMaxNits = static_cast<double>(activeScene->sceneMax.nits);
			else if (activeScene->maxCll.present && activeScene->maxCll.nits > 0.0f)
				key.sceneMaxNits = static_cast<double>(activeScene->maxCll.nits);
			else if (activeScene->mastering.peak.present && activeScene->mastering.peak.nits > 0.0f)
				key.sceneMaxNits = static_cast<double>(activeScene->mastering.peak.nits);
			key.displayMinNits = static_cast<double>(display.hdr.min_luma);
			key.displayPeakNits = static_cast<double>(display.hdr.max_luma);
			key.ootfPresent = activeScene->hdr10PlusOotf.present;
			key.ootfMonotonic = activeScene->hdr10PlusOotf.monotonic;
			key.ootfTargetLuma = activeScene->hdr10PlusOotf.targetLuma;
			key.ootfKneeX = activeScene->hdr10PlusOotf.kneeX;
			key.ootfKneeY = activeScene->hdr10PlusOotf.kneeY;
			key.ootfNumAnchors = activeScene->hdr10PlusOotf.numAnchors <= SceneHdr10PlusOotf::kMaxAnchors
				? activeScene->hdr10PlusOotf.numAnchors : SceneHdr10PlusOotf::kMaxAnchors;
			for (uint8_t i = 0; i < key.ootfNumAnchors; ++i)
				key.ootfAnchors[i] = activeScene->hdr10PlusOotf.anchors[i];
			if (!m_hdr10PlusLutKey.Matches(key))
			{
				m_hdr10PlusLutKey = key;
				m_lastHdr10PlusCurve = Hdr10PlusCurve::ForScene(*activeScene, display.hdr.min_luma, display.hdr.max_luma);
				m_hdr10PlusLutChoice = Hdr10PlusCurve::ChooseLutSize(m_lastHdr10PlusCurve);
			}
			m_mapSwitch.Apply(colorMapParams, true, m_hdr10PlusLutChoice.size, false, 0.0);
			if (hdr10PlusDynamic && f.scene->valid)
			{
				const double sceneAvgNits = f.scene->sceneAvg.present
					? static_cast<double>(f.scene->sceneAvg.nits) : -1.0;
				m_hdr10PlusDtmFallback.OnDynamicMetadataPresent(m_lastHdr10PlusCurve.sceneMaxNits, sceneAvgNits);
				if (m_hdr10PlusFallbackEngaged)
				{
					m_release("HDR10+ DTM fallback");
					m_hdr10PlusFallbackEngaged = false;
				}
			}
			if (hdr10PlusInvalidFallback)
			{
				m_engage("HDR10+ metadata", "invalid SMPTE ST 2094-40 dynamic metadata: falling back to DTM");
				m_hdr10PlusMetadataEngaged = true;
			}
			else if (!m_lastHdr10PlusCurve.metadataValid)
			{
				m_engage("HDR10+ metadata", m_lastHdr10PlusCurve.diagnosticReason);
				m_hdr10PlusMetadataEngaged = true;
			}
			else if (m_hdr10PlusMetadataEngaged)
			{
				m_release("HDR10+ metadata");
				m_hdr10PlusMetadataEngaged = false;
			}
			const bool hdr10PlusLutOverBudget = m_hdr10PlusLutChoice.size > 0 && !m_hdr10PlusLutChoice.withinBudget;
			m_hdr10PlusLutStatus = hdr10PlusLutOverBudget
				? "HDR10+ tone LUT: largest size misses the interpolation budget" : std::string();
			if (hdr10PlusLutOverBudget)
			{
				m_engage("HDR10+ tone LUT", m_hdr10PlusLutStatus);
				m_hdr10PlusLutEngaged = true;
			}
			else if (m_hdr10PlusLutEngaged)
			{
				m_release("HDR10+ tone LUT");
				m_hdr10PlusLutEngaged = false;
			}
			char statusBuf[224];
			std::snprintf(statusBuf, sizeof(statusBuf),
				"HDR10+ tone mapping: ST 2094-40 (scene peak %.0f nits, display %.0f nits%s%s%s)",
				m_lastHdr10PlusCurve.sceneMaxNits, m_lastHdr10PlusCurve.displayPeakNits,
				m_lastHdr10PlusCurve.identity ? ", identity" : "",
				m_lastHdr10PlusCurve.metadataValid ? "" : ", OOTF fallback",
				hdr10PlusLutOverBudget ? ", LUT budget exceeded" : "");
			if ((hdr10PlusDtmEpisode || hdr10PlusInvalidFallback) && !m_hdr10PlusDtmFallback.Current().statusText.empty())
				PublishHdr10PlusStatus(m_hdr10PlusDtmFallback.Current().statusText, true);
			else
				PublishHdr10PlusStatus(statusBuf, true);
		}
		else
		{
			m_mapSwitch.Apply(colorMapParams, m_toneDolbyRunning, lutChoice.size, useRecovery, recovery.value);
			m_hdr10PlusLutKey.valid = false;
			m_hdr10PlusLutChoice = DmCurve::LutChoice{};
			m_hdr10PlusLutStatus.clear();
			if (m_hdr10PlusLutEngaged)
			{
				m_release("HDR10+ tone LUT");
				m_hdr10PlusLutEngaged = false;
			}
			if (hdr10PlusCandidate && !f.scene->valid)
			{
				m_engage("HDR10+ metadata", "invalid SMPTE ST 2094-40 dynamic metadata: falling back to DTM");
				m_hdr10PlusMetadataEngaged = true;
				if (!f.peakDetectionEnabled)
				{
					// CR:CO-C17: peak_detection off keeps measured-peak DTM fallback inactive.
					m_lastHdr10PlusCurve = Hdr10PlusCurve::Curve();
					m_hdr10PlusDtmFallback.Reset();
					if (m_hdr10PlusFallbackEngaged)
					{
						m_release("HDR10+ DTM fallback");
						m_hdr10PlusFallbackEngaged = false;
					}
					PublishHdr10PlusStatus("HDR10+: invalid dynamic metadata (DTM off: peak_detection off)", true);
				}
				else if (m_hdr10PlusDtmFallback.Current().active)
				{
					// Preserve active DTM fallback envelope / cut-snap status from PrepareHdr10PlusDtmFallback.
					// Stay identity when uninitialized (awaiting valid measured peak) so static MaxCLL never enters.
					if (m_hdr10PlusDtmFallback.IsInitialized())
					{
						const SceneDescriptor measuredScene = m_hdr10PlusDtmFallback.ToMeasuredScene(*f.scene);
						m_lastHdr10PlusCurve = Hdr10PlusCurve::ForScene(measuredScene, display.hdr.min_luma, display.hdr.max_luma);
					}
					else
					{
						m_lastHdr10PlusCurve = Hdr10PlusCurve::Curve();
					}
					PublishHdr10PlusStatus(m_hdr10PlusDtmFallback.Current().statusText, true);
				}
				else
				{
					m_lastHdr10PlusCurve = Hdr10PlusCurve::Curve();
					PublishHdr10PlusStatus("HDR10+: invalid dynamic metadata (DTM fallback)", true);
				}
			}
			else
			{
				if (m_hdr10PlusMetadataEngaged)
				{
					m_release("HDR10+ metadata");
					m_hdr10PlusMetadataEngaged = false;
				}
				if (!hdr10PlusEnabledOnSource)
				{
					if (m_hdr10PlusFallbackEngaged)
					{
						m_release("HDR10+ DTM fallback");
						m_hdr10PlusFallbackEngaged = false;
					}
					m_hdr10PlusDtmFallback.Reset();
					m_lastHdr10PlusCurve = Hdr10PlusCurve::Curve();
					PublishHdr10PlusStatus("HDR10+: off", false);
				}
				else if (!f.peakDetectionEnabled)
				{
					// CR:CO-C17: peak_detection off keeps measured-peak DTM fallback inactive.
					if (m_hdr10PlusFallbackEngaged)
					{
						m_release("HDR10+ DTM fallback");
						m_hdr10PlusFallbackEngaged = false;
					}
					m_hdr10PlusDtmFallback.Reset();
					m_lastHdr10PlusCurve = Hdr10PlusCurve::Curve();
					PublishHdr10PlusStatus("HDR10+: idle (peak_detection off)", true);
				}
				else if (m_hdr10PlusDtmFallback.Current().active)
				{
					if (m_hdr10PlusDtmFallback.IsInitialized())
					{
						const SceneDescriptor baseScene = f.scene ? *f.scene : SceneDescriptor{};
						const SceneDescriptor measuredScene = m_hdr10PlusDtmFallback.ToMeasuredScene(baseScene);
						m_lastHdr10PlusCurve = Hdr10PlusCurve::ForScene(measuredScene, display.hdr.min_luma, display.hdr.max_luma);
					}
					else
					{
						m_lastHdr10PlusCurve = Hdr10PlusCurve::Curve();
					}
					PublishHdr10PlusStatus(m_hdr10PlusDtmFallback.Current().statusText, true);
				}
				else if (f.scene && f.scene->source == SceneMetadataSource::Measured && f.scene->valid)
				{
					m_lastHdr10PlusCurve = Hdr10PlusCurve::ForScene(*f.scene, display.hdr.min_luma, display.hdr.max_luma);
					char statusBuf[192];
					std::snprintf(statusBuf, sizeof(statusBuf),
						"HDR10+ DTM fallback: measured scene peak %.0f nits (display %.0f nits)",
						m_lastHdr10PlusCurve.sceneMaxNits, m_lastHdr10PlusCurve.displayPeakNits);
					PublishHdr10PlusStatus(statusBuf, true);
				}
				else
				{
					// Clear any stale HDR10+ state on Hdr10Plus -> Hdr10Static/None transition.
					m_lastHdr10PlusCurve = Hdr10PlusCurve::Curve();
					PublishHdr10PlusStatus("HDR10+: idle (no dynamic metadata)", true);
				}
			}
		}
		m_recoveryStatus = recovery.status;
		m_lutStatus = m_toneDolbyRunning && lutChoice.size > 0 && !lutChoice.withinBudget ?
			"DV tone LUT: largest size misses the interpolation budget" : std::string();
		if (!m_recoveryStatus.empty())
			m_engage("DV contrast recovery", m_recoveryStatus);
		else
			m_release("DV contrast recovery");
		if (!m_lutStatus.empty())
			m_engage("DV tone LUT", m_lutStatus);
		else
			m_release("DV tone LUT");
	}
	// T1.1: CIE_Y on valid L1 (dv_l1_cie_y); beta dolby_style + dv_l1_authority: dynamic_target / film_strength. Off / held = configured.
	DvHostFidelity::ApplyColorMapSwitch(m_fidelitySwitch, colorMapParams,
		wantCieY,
		m_fidelitySwitches.l1Authority && m_toneDolbyRunning && !m_fidelityFrame.heldByTemporal);
	if (!dvToneFallback.empty())
		m_engage("DV tone mapping", dvToneFallback + ": " + DvDolbyStyle::FallbackName(trimsEffective, f.libplaceboCurve));
	else
		m_release("DV tone mapping");
	// Audit 7: libplacebo's input_avg / input_max for the curve come from L1 via hdr.avg_pq_y / max_pq_y.
	const bool dvToneL1Missing = m_toneDolbyRunning && !(renderImage.color.hdr.max_pq_y > 0.0f && renderImage.color.hdr.avg_pq_y > 0.0f);
	// No silent fallbacks (ADR-0001; N3 fallback coverage, C4 chkfix): the curve running on mid-range scene values is
	// listed under "Fallbacks engaged" while it lasts, not only logged. It is its own entry: it also covers L1 values of
	// zero, which the host's "Dolby Vision scene metadata" entry (no L1 at all) does not. Never on the Original pathway
	// or with the slot off (m_toneDolbyRunning needs colourStageRuns).
	if (dvToneL1Missing)
		m_engage("DV tone mapping scene values", "L1 missing: the Dolby-style curve uses mid-range scene values");
	else
		m_release("DV tone mapping scene values");
	if (m_toneDolbyRunning && static_cast<int>(dvToneL1Missing) != m_toneL1Logged)
	{
		m_toneL1Logged = dvToneL1Missing ? 1 : 0;
		// VPV-FALLBACK DV tone mapping scene values (engaged above)
		DebugLog::Log("DV tone mapping (Dolby-style): libplacebo %s the scene values (hdr.max_pq_y=%.4f avg_pq_y=%.4f)%s", dvToneL1Missing ? "does NOT receive" : "receives",
			renderImage.color.hdr.max_pq_y, renderImage.color.hdr.avg_pq_y, dvToneL1Missing ? "; L1 missing -> mid-range fallback" : "");
	}
	m_toneStatus = DvDolbyStyle::StatusText(dvToneDolby ? DvDolbyStyle::Mode::DolbyStyle : DvDolbyStyle::Mode::Libplacebo,
		m_toneDolbyRunning, f.libplaceboCurve, dvToneFallback, trimsEffective, dvToneL1Missing);
	if (f.trims || !m_trimsLogged.empty())
	{
		m_pending.ran = true;
		std::string state;
		const bool dvPicture = state.empty() && renderImage.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION &&
			f.dm && f.dm->valid;
		const ExtendedRange::OutputTransfer trimsTrc = ExtendedRange::DescribeOutputTransfer(target.color);
		const bool pq = trimsTrc.pq, gammaSignal = trimsTrc.supported && !trimsTrc.pq;
		std::string params;
		DvTrimSelection::Selection selection;   // feat/dv-l8: L8, else L2, else none
		if (!f.trims || !f.trimsStageRuns)
			state = "off";
		else if (!dvPicture)
			state = "idle (no Dolby Vision picture with DM)";
		else if (target.lut)
			state = "off with a calibration LUT (it would act after the LUT)";
		else if (!pq && !gammaSignal)
			state = "off for this output transfer (PQ, gamma, BT.1886 or sRGB outputs only)";
		else
		{
			selection = hasPreSelection ? preSelection : DvTrimSelection::Select(*f.dm, display.hdr.max_luma, displayGamut, f.dvFidelity, &m_fidelitySwitches, sceneLateTableLatched);
			const DvFidelity::ToneCurveParams toneCurveForTrims = (m_fidelitySwitches.toneChroma && m_toneDolbyRunning)
				? m_lastToneCurve.ToToneCurveParams() : DvFidelity::ToneCurveParams();
			// Match shaders/DV trims.glsl:989-994: when slope=1, offset=0, power=1, sat_gain=1 and L8 extras are neutral,
			// chroma_weight alone has r = Y2/Y == 1.0 (exact identity) unless T2.1 dv_tm_active (> 0.5) is active.
			if (selection.apply && !toneCurveForTrims.active &&
				selection.params.base.slope == 1.0 && selection.params.base.offset == 0.0 &&
				selection.params.base.power == 1.0 && selection.params.base.saturationGain == 1.0 &&
				DvTrimSelection::ExtrasNeutral(selection.params))
			{
				selection.apply = false;
				selection.reason = "chroma_weight neutral without active Dolby-style tone curve";
			}
			m_trimsSelection = selection;
			m_trimsEvaluated = true;
			m_trimsTargetNits = display.hdr.max_luma;
			if (!selection.apply)
				state = std::string("neutral: ") + selection.reason;
			else
			{
				if (!m_trimsConfigured) {
					ConfiguredShaderRule rule;
					rule.name = "dv_trims";
					rule.filename = "DV trims.glsl";
					m_trimsHook.Configure({ rule });
					m_trimsConfigured = true;
				}
				m_trimsHook.Ensure(hookTemplates);
				const bool trimsLoaded = m_trimsHook.SubmittedCount(false) > 0;
				m_trimsWillRun = trimsLoaded; // S2-M1 / FIX1 SHOULD 2
				m_trimsSaturationGain = trimsLoaded ? DvTrimSelection::PeakSaturationGain(selection.params) : 1.0;
				m_trimAuthoredTargetNits = trimsLoaded ? selection.targetMaxNits : 0.0;   // W23-DV-H1
				// Review C4 / GEM-016: cached output primaries luminance weights + ICtCp matrices and shader parameters.
				DvHostFidelity::RefreshPrimariesCache(m_primariesCache, display.primaries, m_toneDolbyRunning);
				trimsWanted = true;
				DvHostFidelity::TrimsFrameParams tfp;
				tfp.extParams = &selection.params;
				tfp.primaries = &m_primariesCache;
				tfp.pq = pq;
				tfp.outputGamma = f.outputGamma;
				tfp.trcKind = trimsTrc.kind;
				tfp.trcParam = trimsTrc.param;
				tfp.peakNits = display.hdr.max_luma;
				tfp.toneChroma = m_fidelitySwitches.toneChroma;
				tfp.toneDolbyRunning = m_toneDolbyRunning;
				tfp.toneCurve = toneCurveForTrims;
				tfp.ictcpHue = m_fidelitySwitches.ictcpHue;
				DvHostFidelity::AppendTrimsFrameParams(tfp, trimsParams);
				m_pending.collect = true;   // state and params once the segment has collected
			}
		}
		m_pending.state = state;
		m_pending.params = params;
		m_pending.selection = selection;
		m_pending.dvPicture = dvPicture;
		m_pending.pq = pq;
		m_pending.gammaSignal = gammaSignal;
		m_pending.peak = display.hdr.max_luma;
	}
	// The comparison capture runs in the host through the WP-17 adapter (TakeTrimsSelection).
}

void DvHostStage::FinishTrims(size_t collected)
{
	const Pending& p = m_pending;
	// Audit M-3 (2026-10-25): the reference conditions (curve, L6 / L0 mastering, L9, L11, the
	// trims when they ran) for EVERY DV picture with DM - the CAM16 stage needs them with or
	// without dv_trims.
	if (p.dvTonePicture) {
		m_referenceConditions = DvDolbyStyle::Conditions(*p.dm, p.selection, m_toneDolbyRunning, p.libplaceboCurve, p.selection.l8FromExtension ? p.dvFidelity : nullptr);
		if (p.collect && collected == 0) { m_trimsWillRun = false; m_trimsSaturationGain = 1.0; m_trimAuthoredTargetNits = 0.0; }
		if (!m_trimsWillRun) m_referenceConditions.trimApplied = false;
	} else m_referenceConditions = DvDolbyStyle::ReferenceConditions(); // no DV reference after DV -> HDR10 (bug hunt 37 S10)
	if (!p.ran)
		return;
	std::string state = p.state;
	const DvTrimSelection::Selection& selection = p.selection;
	const bool dvPicture = p.dvPicture, pq = p.pq, gammaSignal = p.gammaSignal, lut = p.lut, trims = p.trims;
	if (p.collect)
	{
		state = collected == 0 ? "NOT applied (shaders\\DV trims.glsl did not load)" :
			std::string("active: ") + selection.reason;
	}
	{
		// test/dv-synthetic 2026-10-24 (no silent fallbacks): dv_trims on, a DV picture with DM,
		// but the trim cannot act (a calibration LUT, an unsupported output transfer, the shader
		// missing): listed. Neutral (no L2 for this picture) is the trims' own answer, not a fallback.
		// GEM-004 (Gemini MUST-4 part 2, AMEND): the dm_trims slot switched off is OFF, not a fallback (F-12).
		const bool trimsEffective = p.trims && p.trimsStageRuns;
		m_trimsStatus = DvTrimSelection::StatusText(trimsEffective, selection);
		m_trimsShaderMissing = state.compare(0, 11, "NOT applied") == 0;
		// Audit 5: L8 present but every L8 target unknown and no L2: nothing applies - listed too.
		const bool dvTrimsUnknownTargets = dvPicture && selection.level == DvTrimSelection::Level::None && selection.l8Unresolved > 0;
		if (trimsEffective && dvPicture &&
			(lut || (!pq && !gammaSignal) || m_trimsShaderMissing || dvTrimsUnknownTargets))
			m_engage("Dolby Vision trims", dvTrimsUnknownTargets && !lut && (pq || gammaSignal) && !m_trimsShaderMissing ?
				"L8 trims present but every L8 target is unknown (no L10, not a known preset) and no L2: none applied" : state);
		else
			m_release("Dolby Vision trims");
		// Review S5: the reason on change; the parameters (they follow the
		// scene) at most every 10 s, and only when they changed.
		if (state != m_trimsLogged)
		{
			m_trimsLogged = trims ? state : std::string();
			DebugLog::Log("Dolby Vision trims (non-certified): %s (display peak %.1f nits)", state.c_str(),
				static_cast<double>(p.peak));
		}
		const ULONGLONG trimsNow = GetTickCount64();
		if (m_trimsParamsTick == 0 || trimsNow - m_trimsParamsTick >= 10000)
		{
			std::string described;
			const std::string* params = &p.params;
			if (p.collect && collected > 0)
			{
				described = DvTrimSelection::Describe(selection);
				params = &described;
			}
			if (!params->empty() && *params != m_trimsParamsLogged)
			{
				m_trimsParamsLogged = *params;
				m_trimsParamsTick = trimsNow;
				DebugLog::Log("Dolby Vision trims (non-certified): %s", params->c_str());
			}
		}
	}
}
