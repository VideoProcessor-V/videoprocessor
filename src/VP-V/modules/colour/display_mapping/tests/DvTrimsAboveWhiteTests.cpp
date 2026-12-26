// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include <VP-V/modules/input/signal/VpvDolbyVisionMetadata.h>
#include "CppUnitTest.h"

#include <VP-V/tests/support/DvTrimsContractReference.h>

#include <libplacebo/colorspace.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// SW-COLOUR SCO-C-8 (owner OQ-1 YES, 2026-12-05): the DV trims' saturation gain must not act on the chroma of
// above-white pixels. Contract (sw-colour-spec.md), every CPU mirror of shaders/DV trims.glsl in DvDisplayMapping.cpp:
// - RGB paths (DolbyVisionTrims::ApplyPixel, DvTrimSelection::ApplyPixel): when t > 1 (Y above the trims' peak), split
//   C = L - Y into C_in = C * (Yw / Y), Yw = NitsFromPq(PqFromNits(peakNits)), and C_ex = C - C_in; the output is
//   Y2 + gain * C_in + C_ex with `gain` computed exactly as before (its limit loop uses C_in).
// - ICtCp path (DvDolbyStyle::ApplyPixelIctcp): when t > 1 the saturation/rotation applies to (Ct, Cp) / t and the
//   remainder (Ct, Cp) * (1 - 1/t) passes unchanged.
// - When t <= 1 every expression is evaluated exactly as at the base (bit-identical).
// The references (tests/support/DvTrimsContractReference.h): Base* are frozen verbatim copies of the e25669215
// mirrors (DvDisplayMapping.cpp :155-208, :597-663, :881-960; helpers that the contract leaves unchanged are called
// from production); Analyse/ContractRgbNits and IctcpPixel(remainder = true) apply the pinned rule above white.
// The test pixels are chosen so the gamut limit loop / the ICtCp bisection cannot act under any reading of the
// contract (checked per pixel as a precondition), so the expected value is unambiguous.
namespace Tests
{
	namespace TrimsAboveWhite
	{
		using DolbyVisionTrims::Params;
		using namespace ::DvTrimsContractRef;

		// Chroma directions with zero luminance (kr u0 + kg u1 + kb u2 = 0): red/green, blue/green and their opposites.
		inline std::vector<std::vector<double>> ChromaDirections(const Signal& s)
		{
			return {
				{ 1.0, -s.kr / s.kg, 0.0 }, { -1.0, s.kr / s.kg, 0.0 },
				{ 0.0, -s.kb / s.kg, 1.0 }, { 0.0, s.kb / s.kg, -1.0 },
				{ 1.0, -(s.kr + s.kb) / s.kg, 1.0 },
			};
		}

		// A signal pixel of luminance Y (nits) and chroma Y * amount * u.
		inline void MakePixel(const Signal& s, double Y, double amount, const std::vector<double>& u, double rgb[3])
		{
			for (int c = 0; c < 3; ++c)
				rgb[c] = DolbyVisionTrims::FromNits(Y * (1.0 + amount * u[static_cast<size_t>(c)]), s);
		}

		inline double MaxAbs3(const double v[3])
		{
			return (std::max)((std::max)(std::fabs(v[0]), std::fabs(v[1])), std::fabs(v[2]));
		}

		inline std::wstring Wide(const std::string& s)
		{
			return std::wstring(s.begin(), s.end());
		}

		// Tolerance for the above-white comparisons (derived): both sides are double PQ/gamma round trips of the same
		// linear values. Each PQ direction is two pow calls (<= 1 ulp each, correctly rounded CRT) and its condition
		// number d ln Y / d ln V is <= 6.5 at the ramp's luminances (>= 600 nits: m1 m2 Y^m1 (c2 - c1 c3) /
		// ((c1 + c2 Y^m1)(1 + c3 Y^m1)) >= 0.155), so a round trip moves a channel by < 6.5 * 4 * 2.2e-16 ~ 6e-15 relative;
		// a different but equivalent operation order in production adds a few ulp more. 1e-9 of the pixel's largest
		// channel (<= 1.3 Y on the ramps) is >= 1e5 x that noise and >= 1e5 x below the smallest RGB defect the test
		// pixels carry: |1 - gain| * |C_ex| >= 0.5 * (1 - 1/1.05) * 0.1 * (kb / kg = 0.0875) * Y ~ 2.1e-4 Y (each test
		// also checks, per pixel, that the base misses the contract by more than 1e3 x the tolerance).
		constexpr double kRelTol = 1e-9;
	}

	TEST_CLASS(DvTrimsAboveWhiteChromaTests)
	{
	public:
		// SCO-C-8, L2 RGB mirror (DolbyVisionTrims::ApplyPixel), PQ (peak 600) and gamma 2.4 (peak 100) signals.
		// A WTW ramp: Y = m * Yw for m in {1.05, 1.25, 1.6, 2.5, 4}, chroma Y * {0.1, 0.3} * u along five
		// zero-luminance directions; trims: desaturating (0.5), saturating (1.5, small chroma: the limit loop idle), a
		// darkening luminance trim (slope 0.85, power 1.1 -> Y2 < Y) with chroma weight.
		// Expected: Y2 + gain * C_in + C_ex (the excess C_ex passes exactly). Fails at e25669215: the base applies
		// gain to the whole C (off by (1 - gain) * C_ex).
		// Negative control (per pixel): the frozen base formula differs from the contract by >= 1e3 x the tolerance,
		// so every pixel discriminates.
		TEST_METHOD(L2RgbAboveWhiteChromaExcessPassesUnchanged)
		{
			using namespace TrimsAboveWhite;
			std::vector<Params> trims(3);
			trims[0].saturationGain = 0.5;
			trims[1].saturationGain = 1.5;
			trims[2].slope = 0.85;
			trims[2].power = 1.1;
			trims[2].chromaWeight = 0.2;
			trims[2].saturationGain = 0.6;
			int checked = 0;
			for (const Signal& s : { PqSignal(600.0), GammaSignal(100.0) })
				for (size_t ti = 0; ti < trims.size(); ++ti)
					for (const double m : { 1.05, 1.25, 1.6, 2.5, 4.0 })
						for (const double amount : { 0.1, 0.3 })
							for (const auto& u : ChromaDirections(s))
							{
								if (ti == 1 && amount > 0.1)
									continue;   // saturating trim: small chroma only (limit loop idle)
								const Params& p = trims[ti];
								const double Yw = DolbyVisionTrims::NitsFromPq(DolbyVisionTrims::PqFromNits(s.peakNits));
								double px[3];
								MakePixel(s, m * Yw, amount, u, px);
								const RgbSplit a = Analyse(px, s, p.saturationGain, p.chromaWeight, &L2CurveThunk, &p);
								const std::string label = std::string(s.pq ? "PQ" : "gamma") + " trim " + std::to_string(ti) +
									" m " + std::to_string(m) + " chroma " + std::to_string(amount);
								Assert::IsTrue(a.t > 1.0, Wide("precondition: above the trims' peak: " + label).c_str());
								Assert::IsTrue(a.loopIdle, Wide("precondition: the limit loop cannot act: " + label).c_str());
								double expected[3];
								ContractRgbNits(a, expected);
								double base[3] = { px[0], px[1], px[2] };
								BaseL2::ApplyPixel(base, p, s);
								double got[3] = { px[0], px[1], px[2] };
								DolbyVisionTrims::ApplyPixel(got, p, s);
								const double tol = kRelTol * MaxAbs3(expected);
								for (int c = 0; c < 3; ++c)
								{
									const double baseNits = DolbyVisionTrims::ToNits(base[c], s);
									Assert::IsTrue(std::fabs(baseNits - expected[c]) > 1e3 * tol || std::fabs(a.L[c] - a.Y) < 1e-12 * a.Y,
										Wide("negative control: the base differs from the contract: " + label).c_str());
									const double gotNits = DolbyVisionTrims::ToNits(got[c], s);
									Assert::IsTrue(std::fabs(gotNits - expected[c]) <= tol,
										Wide("SCO-C-8 L2: above-white chroma excess must pass unchanged (" + label + ", channel " +
											std::to_string(c) + "): got " + std::to_string(gotNits) + " nits, contract " +
											std::to_string(expected[c]) + ", base " + std::to_string(baseNits)).c_str());
								}
								++checked;
							}
			Assert::IsTrue(checked >= 200, L"the WTW ramp covers both signals and all trims");
		}

		// SCO-C-8, L8 RGB mirror (DvTrimSelection::ApplyPixel with the extras active: a uniform saturation vector 0.8,
		// mid contrast and clip trim on, hue vector neutral, so the pixel takes the L8 path and is not rotated).
		// Same ramp and bars as the L2 test; the hue saturation of a uniform vector is 0.8 at every hue (HueInterp of
		// equal knots), so the contract's gain is computed from saturationGain * 0.8.
		TEST_METHOD(L8RgbAboveWhiteChromaExcessPassesUnchanged)
		{
			using namespace TrimsAboveWhite;
			DvTrimSelection::ExtParams p;
			p.base.saturationGain = 0.6;
			p.base.slope = 1.1;
			p.base.offset = 0.02;
			p.midContrast = 0.2;
			p.clipTrim = -0.15;
			for (int k = 0; k < DvTrimSelection::kHues; ++k)
				p.saturation[k] = 0.8;
			Assert::IsFalse(DvTrimSelection::ExtrasNeutral(p), L"precondition: the L8 path");
			Assert::IsTrue(DvTrimSelection::HueVectorNeutral(p), L"precondition: no rotation");
			int checked = 0;
			for (const Signal& s : { PqSignal(600.0), GammaSignal(100.0) })
				for (const double m : { 1.05, 1.25, 1.6, 2.5, 4.0 })
					for (const double amount : { 0.1, 0.3 })
						for (const auto& u : ChromaDirections(s))
						{
							const double Yw = DolbyVisionTrims::NitsFromPq(DolbyVisionTrims::PqFromNits(s.peakNits));
							double px[3];
							MakePixel(s, m * Yw, amount, u, px);
							double x = 0.0, y = 0.0, degrees = 0.0;
							double C[3];
							for (int c = 0; c < 3; ++c)
								C[c] = DolbyVisionTrims::ToNits(px[c], s);
							const double Y = s.kr * C[0] + s.kg * C[1] + s.kb * C[2];
							for (int c = 0; c < 3; ++c)
								C[c] -= Y;
							Assert::IsTrue(DvTrimSelection::HueOf(C, x, y, degrees));
							const double hueSat = DvTrimSelection::HueInterp(p.saturation, degrees);
							const RgbSplit a = Analyse(px, s, p.base.saturationGain * hueSat, p.base.chromaWeight, &L8CurveThunk, &p);
							const std::string label = std::string(s.pq ? "PQ" : "gamma") + " m " + std::to_string(m) +
								" chroma " + std::to_string(amount);
							Assert::IsTrue(a.t > 1.0, Wide("precondition: above the trims' peak: " + label).c_str());
							Assert::IsTrue(a.loopIdle, Wide("precondition: the limit loop cannot act: " + label).c_str());
							double expected[3];
							ContractRgbNits(a, expected);
							double base[3] = { px[0], px[1], px[2] };
							BaseL8::ApplyPixel(base, p, s);
							double got[3] = { px[0], px[1], px[2] };
							DvTrimSelection::ApplyPixel(got, p, s);
							const double tol = kRelTol * MaxAbs3(expected);
							for (int c = 0; c < 3; ++c)
							{
								const double baseNits = DolbyVisionTrims::ToNits(base[c], s);
								Assert::IsTrue(std::fabs(baseNits - expected[c]) > 1e3 * tol || std::fabs(a.L[c] - a.Y) < 1e-12 * a.Y,
									Wide("negative control: the base differs from the contract: " + label).c_str());
								const double gotNits = DolbyVisionTrims::ToNits(got[c], s);
								Assert::IsTrue(std::fabs(gotNits - expected[c]) <= tol,
									Wide("SCO-C-8 L8: above-white chroma excess must pass unchanged (" + label + ", channel " +
										std::to_string(c) + "): got " + std::to_string(gotNits) + " nits, contract " +
										std::to_string(expected[c]) + ", base " + std::to_string(baseNits)).c_str());
							}
							++checked;
						}
			Assert::IsTrue(checked >= 100, L"the WTW ramp covers both signals");
		}

		// SCO-C-8, ICtCp mirror (DvDolbyStyle::ApplyPixelIctcp), PQ peak 600, BT.2020: pixels built in ICtCp at
		// I = t * PQ(peak) for t in {1.03, 1.1, 1.25, 1.4}, chroma rho in {0.01, 0.03} at six hue angles; trims:
		// saturation 0.5, and 1.4 with a luminance trim. Expected: (Ct, Cp) * (gain / t + 1 - 1/t) (the remainder
		// (Ct, Cp)(1 - 1/t) unchanged). Fails at e25669215: the base scales the whole (Ct, Cp) by gain.
		// Preconditions per pixel: in gamut as built, and no bisection in either the base or the contract (so the
		// expected value does not depend on how the bisection treats the remainder).
		// Negative control: the frozen base differs from the contract by >= 1e3 x the tolerance on every pixel.
		TEST_METHOD(IctcpAboveWhiteChromaRemainderPassesUnchanged)
		{
			using namespace TrimsAboveWhite;
			const Signal s = PqSignal(600.0);
			const pl_raw_primaries* prim = pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020);
			const double r[2] = { prim->red.x, prim->red.y }, g[2] = { prim->green.x, prim->green.y };
			const double b[2] = { prim->blue.x, prim->blue.y }, w[2] = { prim->white.x, prim->white.y };
			Signal sig = s;
			DolbyVisionTrims::LuminanceWeights(r, g, b, w, sig.kr, sig.kg, sig.kb);
			const DvDolbyStyle::IctcpSignal is = DvDolbyStyle::MakeSignal(sig, r, g, b, w);
			std::vector<DvTrimSelection::ExtParams> trims(2);
			trims[0].base.saturationGain = 0.5;
			trims[1].base.saturationGain = 1.4;
			trims[1].base.slope = 0.9;
			trims[1].base.power = 1.05;
			const double peakPq = DolbyVisionTrims::PqFromNits(sig.peakNits);
			int checked = 0;
			for (size_t ti = 0; ti < trims.size(); ++ti)
				for (const double t : { 1.03, 1.1, 1.25, 1.4 })
					for (const double rho : { 0.01, 0.03 })
						for (int h = 0; h < 6; ++h)
						{
							const double angle = (15.0 + 60.0 * h) * DvTrimSelection::kPi / 180.0;
							const double built[3] = { t * peakPq, rho * std::cos(angle), rho * std::sin(angle) };
							double nits[3];
							DvDolbyStyle::FromIctcp(built, is.fromLms, nits);
							const std::string label = "trim " + std::to_string(ti) + " t " + std::to_string(t) + " rho " +
								std::to_string(rho) + " hue " + std::to_string(h);
							Assert::IsTrue(nits[0] > 0.0 && nits[1] > 0.0 && nits[2] > 0.0,
								Wide("precondition: the built pixel is in gamut: " + label).c_str());
							double px[3];
							for (int c = 0; c < 3; ++c)
								px[c] = DolbyVisionTrims::FromNits(nits[c], sig);
							bool baseBisected = false, contractBisected = false;
							double base[3] = { px[0], px[1], px[2] };
							IctcpPixel(base, trims[ti], is, nullptr, false, false, &baseBisected);
							double expected[3] = { px[0], px[1], px[2] };
							IctcpPixel(expected, trims[ti], is, nullptr, false, true, &contractBisected);
							Assert::IsFalse(baseBisected || contractBisected, Wide("precondition: no bisection: " + label).c_str());
							double got[3] = { px[0], px[1], px[2] };
							DvDolbyStyle::ApplyPixelIctcp(got, trims[ti], is);
							double expectedNits[3], baseNits[3], gotNits[3];
							for (int c = 0; c < 3; ++c)
							{
								expectedNits[c] = DolbyVisionTrims::ToNits(expected[c], sig);
								baseNits[c] = DolbyVisionTrims::ToNits(base[c], sig);
								gotNits[c] = DolbyVisionTrims::ToNits(got[c], sig);
							}
							const double tol = kRelTol * MaxAbs3(expectedNits);
							double baseGap = 0.0;
							for (int c = 0; c < 3; ++c)
								baseGap = (std::max)(baseGap, std::fabs(baseNits[c] - expectedNits[c]));
							Assert::IsTrue(baseGap > 1e3 * tol, Wide("negative control: the base differs from the contract: " + label).c_str());
							for (int c = 0; c < 3; ++c)
								Assert::IsTrue(std::fabs(gotNits[c] - expectedNits[c]) <= tol,
									Wide("SCO-C-8 ICtCp: the above-white chroma remainder must pass unchanged (" + label + ", channel " +
										std::to_string(c) + "): got " + std::to_string(gotNits[c]) + " nits, contract " +
										std::to_string(expectedNits[c]) + ", base " + std::to_string(baseNits[c])).c_str());
							++checked;
						}
			Assert::AreEqual(96, checked, L"every built pixel was checked");
		}

		// SCO-C-8 "in-range pixels bit-identical to the base" (OQ-1: a picture change only on WTW pixels). Every mirror,
		// t <= 1 pixels only: a grid of luminances from near black (the additive chroma region below 2 x the near-black
		// level) up to the peak, chroma 0..0.6 (strong enough for the gamut limit loop to bind under saturating trims),
		// plus a code grid; trims neutral-ish to strong (L2: slope/offset/power, chroma weight +-, saturation 0.5/1.5;
		// L8: the extras incl. a hue vector, i.e. rotated pixels; ICtCp: both hue modes and a tone curve). The output
		// must equal the frozen e25669215 formula bit for bit (memcmp). Passes at the base by construction (guard
		// against a fix that perturbs in-range pixels). Negative control: the same comparison on the above-white ramp of
		// the tests above differs (proven there), and here a 1-ulp change of one input channel changes the output
		// (the comparison is not vacuous).
		TEST_METHOD(InRangePixelsAreBitIdenticalToTheBaseFormula)
		{
			using namespace TrimsAboveWhite;
			auto trim = [](double slope, double offset, double power, double chromaWeight, double saturationGain)
			{
				Params p;
				p.slope = slope;
				p.offset = offset;
				p.power = power;
				p.chromaWeight = chromaWeight;
				p.saturationGain = saturationGain;
				return p;
			};
			const std::vector<Params> l2 = {
				trim(1.2, 0.05, 0.9, 0.0, 1.5),
				trim(0.85, 0.02, 1.15, 0.2, 1.2),
				trim(1.3, 0.1, 0.9, -0.3, 1.15),
				trim(1.0, 0.0, 1.0, 0.0, 0.5),
			};
			DvTrimSelection::ExtParams ext;
			ext.base = trim(1.1, 0.02, 0.95, 0.15, 1.1);
			ext.midContrast = 0.2;
			ext.clipTrim = -0.15;
			const double satVec[6] = { 1.2, 1.0, 0.85, 1.0, 1.15, 1.0 }, hueVec[6] = { 0.0, 8.0, 0.0, -6.0, 0.0, 4.0 };
			for (int k = 0; k < 6; ++k)
			{
				ext.saturation[k] = satVec[k];
				ext.hueDegrees[k] = hueVec[k];
			}
			const double yNear = DolbyVisionTrims::NitsFromPq(DolbyVisionTrims::kNearBlackPq);

			auto pixels = [yNear](const Signal& s)
			{
				std::vector<std::vector<double>> out;
				const double Yw = DolbyVisionTrims::NitsFromPq(DolbyVisionTrims::PqFromNits(s.peakNits));
				for (const double Y : { 0.3 * yNear, 1.5 * yNear, 0.001 * Yw, 0.02 * Yw, 0.18 * Yw, 0.5 * Yw, 0.8 * Yw, 0.97 * Yw })
					for (const double amount : { 0.0, 0.05, 0.3, 0.6 })
						for (const auto& u : ChromaDirections(s))
						{
							double px[3];
							MakePixel(s, Y, amount, u, px);
							out.push_back({ px[0], px[1], px[2] });
						}
				for (const double r0 : { 0.05, 0.2, 0.45, 0.6 })
					for (const double g0 : { 0.05, 0.2, 0.45, 0.6 })
						for (const double b0 : { 0.05, 0.3, 0.6 })
							out.push_back({ r0, g0, b0 });
				return out;
			};
			auto inRange = [](const double px[3], const Signal& s)
			{
				double L[3];
				for (int c = 0; c < 3; ++c)
					L[c] = DolbyVisionTrims::ToNits(px[c], s);
				const double Y = s.kr * L[0] + s.kg * L[1] + s.kb * L[2];
				return Y > 0.0 && DolbyVisionTrims::PqFromNits(Y) / DolbyVisionTrims::PqFromNits(s.peakNits) <= 1.0;
			};
			int compared = 0;
			int guardedCappedL2 = 0, guardedCappedL8 = 0, guardedCappedIctcp = 0;
			auto verifyPeakChannelGuard = [](const double orig[3], const double unguarded[3], const double guarded[3],
				const Signal& s, const DvDolbyStyle::IctcpSignal* isOpt, int& cappedCount, const wchar_t* label)
			{
				double uMax = 0.0, gMax = 0.0, origMax = 0.0;
				double uLin[3], gLin[3];
				for (int c = 0; c < 3; ++c)
				{
					const double oL = DolbyVisionTrims::ToNits(orig[c], s);
					uLin[c] = DolbyVisionTrims::ToNits(unguarded[c], s);
					gLin[c] = DolbyVisionTrims::ToNits(guarded[c], s);
					if (oL > origMax) origMax = oL;
					if (uLin[c] > uMax) uMax = uLin[c];
					if (gLin[c] > gMax) gMax = gLin[c];
				}
				if (origMax <= s.peakNits + 1e-6)
					Assert::IsTrue(gMax <= s.peakNits + 1e-3, label);
				if (origMax <= s.peakNits + 1e-6 && uMax > s.peakNits + 1e-3)
				{
					++cappedCount;
					if (isOpt)
					{
						// ICtCp path pulls (Ct, Cp) radially at constant I2: verify zero ICtCp hue shift.
						double uPos[3], gPos[3], uIc[3], gIc[3];
						for (int c = 0; c < 3; ++c)
						{
							uPos[c] = uLin[c] > 0.0 ? uLin[c] : 0.0;
							gPos[c] = gLin[c] > 0.0 ? gLin[c] : 0.0;
						}
						DvDolbyStyle::ToIctcp(uPos, isOpt->toLms, uIc);
						DvDolbyStyle::ToIctcp(gPos, isOpt->toLms, gIc);
						const double uNorm = std::hypot(uIc[1], uIc[2]);
						const double gNorm = std::hypot(gIc[1], gIc[2]);
						if (uNorm > 1e-4 && gNorm > 1e-4)
						{
							const double sinAngle = std::fabs(uIc[1] * gIc[2] - uIc[2] * gIc[1]) / (uNorm * gNorm);
							const double cosAngle = (uIc[1] * gIc[1] + uIc[2] * gIc[2]) / (uNorm * gNorm);
							Assert::IsTrue(cosAngle > 0.99 && sinAngle < 0.05, label);
						}
					}
					else
					{
						// RGB path scales chroma uniformly at constant luminance Y2: verify constant Y and constant hue ray.
						const double yU = s.kr * uLin[0] + s.kg * uLin[1] + s.kb * uLin[2];
						const double yG = s.kr * gLin[0] + s.kg * gLin[1] + s.kb * gLin[2];
						if (yU <= s.peakNits + 1e-4)
							Assert::AreEqual(yU, yG, s.peakNits * 1e-3 + 1e-3, label);
						double cu[3] = { uLin[0] - yU, uLin[1] - yU, uLin[2] - yU };
						double cg[3] = { gLin[0] - yG, gLin[1] - yG, gLin[2] - yG };
						const double uN = std::sqrt(cu[0] * cu[0] + cu[1] * cu[1] + cu[2] * cu[2]);
						const double gN = std::sqrt(cg[0] * cg[0] + cg[1] * cg[1] + cg[2] * cg[2]);
						if (uN > 1e-3 && gN > 1e-3)
						{
							const double dot = (cu[0] * cg[0] + cu[1] * cg[1] + cu[2] * cg[2]) / (uN * gN);
							Assert::IsTrue(dot > 0.999, label);
						}
					}
				}
			};
			for (const Signal& s : { PqSignal(600.0), GammaSignal(100.0) })
				for (const auto& v : pixels(s))
				{
					const double px[3] = { v[0], v[1], v[2] };
					if (!inRange(px, s))
						continue;
					for (const Params& p : l2)
					{
						double base[3] = { px[0], px[1], px[2] }, got[3] = { px[0], px[1], px[2] }, guarded[3] = { px[0], px[1], px[2] };
						BaseL2::ApplyPixel(base, p, s);
						// Legacy SCO-C-8 bit-identity check verifies the unguarded base formula (peakChannelGuard = false).
						DolbyVisionTrims::ApplyPixel(got, p, s, true, false);
						Assert::IsTrue(std::memcmp(base, got, sizeof(base)) == 0, L"SCO-C-8 L2: in-range pixel not bit-identical");
						// Sibling F57 check: production default (peakChannelGuard = true) caps peak cleanly without hue shift.
						DolbyVisionTrims::ApplyPixel(guarded, p, s);
						verifyPeakChannelGuard(px, got, guarded, s, nullptr, guardedCappedL2, L"F57 L2: peak-channel guard failed");
						++compared;
					}
					double base[3] = { px[0], px[1], px[2] }, got[3] = { px[0], px[1], px[2] }, guarded[3] = { px[0], px[1], px[2] };
					BaseL8::ApplyPixel(base, ext, s);
					DvTrimSelection::ApplyPixel(got, ext, s, true, false);
					Assert::IsTrue(std::memcmp(base, got, sizeof(base)) == 0, L"SCO-C-8 L8: in-range pixel not bit-identical");
					DvTrimSelection::ApplyPixel(guarded, ext, s);
					verifyPeakChannelGuard(px, got, guarded, s, nullptr, guardedCappedL8, L"F57 L8: peak-channel guard failed");
					++compared;
				}

			// ICtCp: PQ 600 and gamma 100 outputs, BT.2020 / BT.709; t <= 1 decided in ICtCp (I <= PQ(peak)).
			const DvDolbyStyle::Curve tone = DvDolbyStyle::Build(0.0, 0.0, 0.75, 0.0, 0.68);
			for (const bool pq : { true, false })
			{
				Signal sig = pq ? PqSignal(600.0) : GammaSignal(100.0);
				const pl_raw_primaries* prim = pl_raw_primaries_get(pq ? PL_COLOR_PRIM_BT_2020 : PL_COLOR_PRIM_BT_709);
				const double r[2] = { prim->red.x, prim->red.y }, g[2] = { prim->green.x, prim->green.y };
				const double b[2] = { prim->blue.x, prim->blue.y }, w[2] = { prim->white.x, prim->white.y };
				DolbyVisionTrims::LuminanceWeights(r, g, b, w, sig.kr, sig.kg, sig.kb);
				const DvDolbyStyle::IctcpSignal is = DvDolbyStyle::MakeSignal(sig, r, g, b, w);
				const double peakPq = DolbyVisionTrims::PqFromNits(sig.peakNits);
				for (const auto& v : pixels(sig))
				{
					double pos[3], ictcp[3];
					for (int c = 0; c < 3; ++c)
					{
						const double L = DolbyVisionTrims::ToNits(v[static_cast<size_t>(c)], sig);
						pos[c] = L > 0.0 ? L : 0.0;
					}
					if (!(pos[0] + pos[1] + pos[2] > 0.0))
						continue;
					DvDolbyStyle::ToIctcp(pos, is.toLms, ictcp);
					if (!(ictcp[0] / peakPq <= 1.0))
						continue;
					for (const bool ictcpHue : { false, true })
						for (const DvDolbyStyle::Curve* curve : { static_cast<const DvDolbyStyle::Curve*>(nullptr), &tone })
						{
							double base[3] = { v[0], v[1], v[2] }, got[3] = { v[0], v[1], v[2] }, guarded[3] = { v[0], v[1], v[2] };
							IctcpPixel(base, ext, is, curve, ictcpHue, false);
							DvDolbyStyle::ApplyPixelIctcp(got, ext, is, curve, ictcpHue, true, false);
							Assert::IsTrue(std::memcmp(base, got, sizeof(base)) == 0, L"SCO-C-8 ICtCp: in-range pixel not bit-identical");
							DvDolbyStyle::ApplyPixelIctcp(guarded, ext, is, curve, ictcpHue);
							const double px[3] = { v[0], v[1], v[2] };
							verifyPeakChannelGuard(px, got, guarded, sig, &is, guardedCappedIctcp, L"F57 ICtCp: peak-channel guard failed");
							++compared;
						}
				}
			}
			Assert::IsTrue(compared >= 1000, L"the in-range grid was compared");
			Assert::IsTrue(guardedCappedL2 > 0 && guardedCappedL8 > 0 && guardedCappedIctcp > 0,
				L"F57 non-vacuous check: brightening trims must overshoot peak without guard and be cleanly capped with default peakChannelGuard=true");

			// Negative control: the comparison is not vacuous - the smallest PQ ULP step that moves NitsFromPq changes the output bits.
			{
				const Signal s = PqSignal(600.0);
				double px[3];
				MakePixel(s, 0.5 * DolbyVisionTrims::NitsFromPq(DolbyVisionTrims::PqFromNits(s.peakNits)), 0.3,
					ChromaDirections(s)[0], px);
				// In SMPTE ST 2084 NitsFromPq -> PqFromNits round-trip, advance pq by IEEE-754 double ULPs until both
				// linear nits AND round-tripped PQ change (handles sub-ULP rounding across m2 = 78.84375).
				constexpr int kMaxPqUlpSteps = 512;
				double bumped0 = std::nextafter(px[0], 2.0);
				int ulpSteps = 1;
				const double baseNits0 = DolbyVisionTrims::ToNits(px[0], s);
				const double baseRt0 = DolbyVisionTrims::FromNits(baseNits0, s);
				while (ulpSteps < kMaxPqUlpSteps
					&& (DolbyVisionTrims::ToNits(bumped0, s) == baseNits0
						|| DolbyVisionTrims::FromNits(DolbyVisionTrims::ToNits(bumped0, s), s) == baseRt0))
				{
					bumped0 = std::nextafter(bumped0, 2.0);
					++ulpSteps;
				}
				Assert::IsTrue(DolbyVisionTrims::ToNits(bumped0, s) != baseNits0, L"precondition: bumped input changes linear nits");
				double a[3] = { px[0], px[1], px[2] }, bumped[3] = { bumped0, px[1], px[2] };
				DolbyVisionTrims::ApplyPixel(a, l2[0], s);
				DolbyVisionTrims::ApplyPixel(bumped, l2[0], s);
				Assert::IsFalse(std::memcmp(a, bumped, sizeof(a)) == 0, L"negative control: memcmp sees a minimal input change");
			}
		}

		// T4-02: opt-in wtwExcessGamutCap prevents above-white excess chroma C_ex from driving non-negative channels
		// below black (both when limit >= 1 on bright saturating trims and when limit < 1 on darkening+saturating trims)
		// while preserving exact CIE luminance Y2 and keeping default wtwExcessGamutCap == false 100% bit-identical.
		TEST_METHOD(WtwExcessGamutCapEliminatesNegativeExcursionsWhilePreservingLuminanceAndDefaultParity)
		{
			using namespace TrimsAboveWhite;
			for (const Signal& s : { PqSignal(600.0), GammaSignal(100.0) })
			{
				const double scale = s.peakNits / 600.0;
				const double wtwNits[3] = { 1200.0 * scale, 1200.0 * scale, 20.0 * scale };
				double px[3];
				for (int c = 0; c < 3; ++c)
					px[c] = DolbyVisionTrims::FromNits(wtwNits[c], s);

				// Darkening + saturating WTW trim where limit = (Y2 + Cex[2]) / -Cin[2] < 1.0 (~0.602).
				Params l2Trim;
				l2Trim.slope = 0.96;
				l2Trim.saturationGain = 1.5;

				double unguarded[3] = { px[0], px[1], px[2] };
				DolbyVisionTrims::ApplyPixel(unguarded, l2Trim, s, false);
				const double unguardedBlue = DolbyVisionTrims::ToNits(unguarded[2], s);
				Assert::IsTrue(unguardedBlue < -100.0 * scale,
					L"negative control: wtwExcessGamutCap=false drives blue channel deep below black on WTW pixel");

				double capped[3] = { px[0], px[1], px[2] };
				DolbyVisionTrims::ApplyPixel(capped, l2Trim, s, true);
				double defCall[3] = { px[0], px[1], px[2] };
				DolbyVisionTrims::ApplyPixel(defCall, l2Trim, s);
				Assert::AreEqual(0, std::memcmp(capped, defCall, sizeof(defCall)),
					L"default ApplyPixel must use wtwExcessGamutCap=true matching DV trims.glsl");
				double cappedNits[3], unguardedNits[3];
				for (int c = 0; c < 3; ++c)
				{
					cappedNits[c] = DolbyVisionTrims::ToNits(capped[c], s);
					unguardedNits[c] = DolbyVisionTrims::ToNits(unguarded[c], s);
					Assert::IsTrue(cappedNits[c] >= -1e-9 * s.peakNits,
						L"T4-02 L2: wtwExcessGamutCap=true must prevent negative channel excursions");
				}
				const double yUnguarded = s.kr * unguardedNits[0] + s.kg * unguardedNits[1] + s.kb * unguardedNits[2];
				const double yCapped = s.kr * cappedNits[0] + s.kg * cappedNits[1] + s.kb * cappedNits[2];
				Assert::AreEqual(yUnguarded, yCapped, 1e-9 * s.peakNits,
					L"T4-02 L2: WTW gamut cap must preserve target CIE luminance Y2");

				// L8 ExtrasNeutral forwarding + L8 active extras path.
				DvTrimSelection::ExtParams extNeutral;
				extNeutral.base = l2Trim;
				double l8Fwd[3] = { px[0], px[1], px[2] };
				DvTrimSelection::ApplyPixel(l8Fwd, extNeutral, s, true);
				Assert::AreEqual(0, std::memcmp(capped, l8Fwd, sizeof(capped)),
					L"DvTrimSelection::ApplyPixel must forward wtwExcessGamutCap when ExtrasNeutral(p)");

				DvTrimSelection::ExtParams extActive = extNeutral;
				extActive.midContrast = -0.15;
				extActive.saturation[1] = 1.25;
				double l8Unguarded[3] = { px[0], px[1], px[2] }, l8Capped[3] = { px[0], px[1], px[2] };
				DvTrimSelection::ApplyPixel(l8Unguarded, extActive, s, false);
				DvTrimSelection::ApplyPixel(l8Capped, extActive, s, true);
				Assert::IsTrue(DolbyVisionTrims::ToNits(l8Unguarded[2], s) < -50.0 * scale,
					L"negative control: L8 wtwExcessGamutCap=false drives blue channel below black");
				double l8UngNits[3], l8CapNits[3];
				for (int c = 0; c < 3; ++c)
				{
					l8UngNits[c] = DolbyVisionTrims::ToNits(l8Unguarded[c], s);
					l8CapNits[c] = DolbyVisionTrims::ToNits(l8Capped[c], s);
					Assert::IsTrue(l8CapNits[c] >= -1e-9 * s.peakNits,
						L"T4-02 L8: wtwExcessGamutCap=true must prevent negative channel excursions");
				}
				Assert::AreEqual(
					s.kr * l8UngNits[0] + s.kg * l8UngNits[1] + s.kb * l8UngNits[2],
					s.kr * l8CapNits[0] + s.kg * l8CapNits[1] + s.kb * l8CapNits[2],
					1e-9 * s.peakNits, L"T4-02 L8: WTW gamut cap must preserve target CIE luminance Y2");

				// In-range pixel (t <= 1.0): wtwExcessGamutCap=true is bit-identical to false.
				double inPx[3];
				for (int c = 0; c < 3; ++c)
					inPx[c] = DolbyVisionTrims::FromNits((c == 2 ? 10.0 : 300.0) * scale, s);
				double inDef[3] = { inPx[0], inPx[1], inPx[2] }, inCap[3] = { inPx[0], inPx[1], inPx[2] };
				DolbyVisionTrims::ApplyPixel(inDef, l2Trim, s, false);
				DolbyVisionTrims::ApplyPixel(inCap, l2Trim, s, true);
				Assert::AreEqual(0, std::memcmp(inDef, inCap, sizeof(inDef)),
					L"in-range pixels (t <= 1) must remain bit-identical with wtwExcessGamutCap=true");

				// C0 continuity across reference white t = 1.0 (Y = Yw * (1 - 1e-7) vs Yw * (1 + 1e-7)):
				const double Yw = DolbyVisionTrims::NitsFromPq(DolbyVisionTrims::PqFromNits(s.peakNits));
				double loWhite[3] = { DolbyVisionTrims::FromNits((Yw * (1.0 - 1e-7)) / s.kr, s), 0.0, 0.0 };
				double hiWhite[3] = { DolbyVisionTrims::FromNits((Yw * (1.0 + 1e-7)) / s.kr, s), 0.0, 0.0 };
				DolbyVisionTrims::ApplyPixel(loWhite, l2Trim, s);
				DolbyVisionTrims::ApplyPixel(hiWhite, l2Trim, s);
				for (int c = 0; c < 3; ++c)
					Assert::AreEqual(DolbyVisionTrims::ToNits(loWhite[c], s),
						DolbyVisionTrims::ToNits(hiWhite[c], s), 1e-2 * s.peakNits,
						L"ApplyPixel must remain C0-continuous across reference white t = 1.0");

				// Non-darkening saturating trim inside the 16-PQ-code shoulder midpoint (t = 1 + 0.5 * fadeT) never drives channels negative:
				const double peakPq = DolbyVisionTrims::PqFromNits(s.peakNits);
				const double fadeT = (DolbyVisionTrims::kOffsetFadePq / peakPq > 1e-6) ? (DolbyVisionTrims::kOffsetFadePq / peakPq) : 1e-6;
				const double yMid = DolbyVisionTrims::NitsFromPq((1.0 + 0.5 * fadeT) * peakPq);
				DolbyVisionTrims::Params boostSat;
				boostSat.slope = 1.15;
				boostSat.saturationGain = 1.80;
				double shL2[3] = {
					DolbyVisionTrims::FromNits(yMid / (1.0 - s.kb), s),
					DolbyVisionTrims::FromNits(yMid / (1.0 - s.kb), s),
					0.0,
				};
				double shL8[3] = { shL2[0], shL2[1], shL2[2] };
				DvTrimSelection::ExtParams boostExt;
				boostExt.base = boostSat;
				DolbyVisionTrims::ApplyPixel(shL2, boostSat, s);
				DvTrimSelection::ApplyPixel(shL8, boostExt, s);
				for (int c = 0; c < 3; ++c)
				{
					Assert::IsTrue(DolbyVisionTrims::ToNits(shL2[c], s) >= -1e-9 * s.peakNits,
						L"L2 WTW shoulder midpoint must never push saturated non-darkening channels negative");
					Assert::IsTrue(DolbyVisionTrims::ToNits(shL8[c], s) >= -1e-9 * s.peakNits,
						L"L8 WTW shoulder midpoint must never push saturated non-darkening channels negative");
				}
			}
		}
	};
}
