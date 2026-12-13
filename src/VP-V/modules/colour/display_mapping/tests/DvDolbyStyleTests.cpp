/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
// feat/dv-l8 task 5 (2026-10-24): the Dolby-style DV tone mapping (DvDolbyStyle.h). The L1-driven
// intensity curve (monotonic, hits its anchors, follows scene changes, identity when the scene
// fits the target, ordered above the scene peak), ICtCp, the trims in ICtCp (neutral identity,
// intensity / chroma / hue behaviour, no new below-black, below-black carried), the libplacebo
// function and switch, the fallback reasons, and the reference viewing conditions record.
#include "pch.h"
#include <VP-V/modules/input/signal/VpvDolbyVisionMetadata.h>
#include "CppUnitTest.h"

#include <libplacebo/tone_mapping.h>
#include <libplacebo/shaders/colorspace.h>
#include <VP-V/modules/colour/display_mapping/DvDolbyStyle.h>

#include <cmath>
#include <cstring>
#include <limits>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace DvDolby
	{
		inline double Pq(double nits) { return DolbyVisionTrims::PqFromNits(nits); }

		inline DvDolbyStyle::IctcpSignal Sdr(double peak = 48.0)
		{
			DolbyVisionTrims::Signal s;
			s.pq = false;
			s.gamma = 2.4;
			s.peakNits = peak;
			const double r[2] = { 0.708, 0.292 }, g[2] = { 0.170, 0.797 }, b[2] = { 0.131, 0.046 }, w[2] = { 0.3127, 0.3290 };
			return DvDolbyStyle::MakeSignal(s, r, g, b, w);
		}
	}

	TEST_CLASS(DvDolbyStyleTests)
	{
	public:
		TEST_METHOD(CurveIsMonotonicAndHitsItsAnchors)
		{
			using namespace DvDolby;
			const double tMin = Pq(0.005), tMax = Pq(48.0);
			for (double sMaxNits : { 600.0, 1000.0, 4000.0 })
				for (double sAvgNits : { 1.0, 10.0, 40.0, 150.0 })
				{
					const DvDolbyStyle::Curve c = DvDolbyStyle::Build(Pq(0.001), Pq(sAvgNits), Pq(sMaxNits), tMin, tMax);
					Assert::IsFalse(c.identity);
					Assert::AreEqual(tMin, c.Map(c.sMin), 1e-9, L"scene min -> target min");
					Assert::AreEqual(tMax, c.Map(c.sMax), 1e-9, L"scene max -> target max");
					Assert::AreEqual(c.tMid, c.Map(c.sMid), 1e-9, L"scene mid -> target mid");
					const double chord = tMin + (c.sMid - c.sMin) * (tMax - tMin) / (c.sMax - c.sMin);
					Assert::IsTrue(c.tMid >= chord - 1e-12 && c.tMid <= c.sMid + 1e-12, L"the mid between the chord and the source mid");
					Assert::IsTrue(c.tMid <= tMin + (tMax - tMin) * DvDolbyStyle::kMidCeiling + 1e-12);
					double last = -1.0;
					for (int k = 0; k <= 2000; ++k)
					{
						const double x = k / 2000.0;
						const double y = c.Map(x);
						Assert::IsTrue(y >= last - 1e-12, L"monotonic over the whole PQ range");
						last = y;
					}
					Assert::AreEqual(0.0, c.Map(0.0), 1e-12, L"black stays black");
					Assert::IsTrue(c.Map(c.sMax + 0.02) > tMax, L"above the scene peak: ordered (WTW kept)");
				}
		}

		TEST_METHOD(IdentityWhenTheSceneFitsTheTarget)
		{
			using namespace DvDolby;
			const DvDolbyStyle::Curve c = DvDolbyStyle::Build(Pq(0.01), Pq(20.0), Pq(90.0), Pq(0.005), Pq(100.0));
			Assert::IsTrue(c.identity);
			for (double x : { 0.0, 0.1, 0.4, 0.51, 0.7, 1.0 })
				Assert::AreEqual(x, c.Map(x));
			// Same source and target range: identity too.
			Assert::IsTrue(DvDolbyStyle::Build(Pq(0.005), Pq(10.0), Pq(1000.0), Pq(0.005), Pq(1000.0)).identity);
			// Degenerate inputs: identity, never a NaN.
			Assert::IsTrue(DvDolbyStyle::Build(0.5, 0.5, 0.5, 0.0, 0.5).identity);
		}

		TEST_METHOD(CurveFollowsSceneChangesInL1)
		{
			using namespace DvDolby;
			VpvDolbyVisionMetadata dm;
			dm.valid = true;
			dm.sourceMinPq = 62;
			dm.sourceMaxPq = static_cast<uint16_t>(Pq(4000.0) * 4095.0);
			const DvDolbyStyle::Curve noL1 = DvDolbyStyle::ForDm(dm, 0.005, 48.0);
			Assert::AreEqual(Pq(4000.0), noL1.sMax, 1.0 / 4095.0, L"no L1: the source range");
			dm.hasSceneMetadata = true;
			dm.sceneMinPq = 0;
			dm.sceneMaxPq = static_cast<uint16_t>(Pq(1000.0) * 4095.0);
			dm.sceneAvgPq = static_cast<uint16_t>(Pq(5.0) * 4095.0);
			const DvDolbyStyle::Curve dark = DvDolbyStyle::ForDm(dm, 0.005, 48.0);
			dm.sceneAvgPq = static_cast<uint16_t>(Pq(60.0) * 4095.0);
			const DvDolbyStyle::Curve bright = DvDolbyStyle::ForDm(dm, 0.005, 48.0);
			Assert::AreEqual(Pq(1000.0), dark.sMax, 1.0 / 4095.0, L"L1 max is the scene peak");
			Assert::IsTrue(bright.tMid > dark.tMid, L"a brighter scene average maps to a brighter target mid");
			const double x = Pq(20.0);
			Assert::IsTrue(std::fabs(bright.Map(x) - dark.Map(x)) > 1e-4, L"the curve changes with the scene");
			// A scene whose peak already fits the target: untouched (no expansion).
			dm.sceneMaxPq = static_cast<uint16_t>(Pq(40.0) * 4095.0);
			dm.sceneAvgPq = static_cast<uint16_t>(Pq(4.0) * 4095.0);
			Assert::IsTrue(DvDolbyStyle::ForDm(dm, 0.0, 48.0).identity);
		}

		// GEM-006 ([C]:115, verbatim): a dark scene is never expanded above its own peak. ForDm with a scene whose peak (40
		// nits) is below the target (48 nits) and whose master/scene minimum (0) is below the target's: before the fix the fit
		// test failed on the shadows and the whole scene was stretched so that its peak landed on the 48-nit target peak.
		TEST_METHOD(DarkSceneNeverExpandsAboveItsPeak)
		{
			using namespace DvDolby;
			VpvDolbyVisionMetadata dm;
			dm.valid = true;
			// Stale since 0fd081fdb (W23-CARBON: ForDm's lower anchor is the static sourceMinPq, W23-DV-M2): the lifted-black
			// path needs a mastering minimum below the 0.005-nit target, so the fixture's sourceMinPq is 0 (was 62).
			dm.sourceMinPq = 0;   // physically consistent with sceneMinPq == 0 (sMin <= tMin)
			dm.sourceMaxPq = static_cast<uint16_t>(std::lround(Pq(4000.0) * 4095.0));
			dm.hasSceneMetadata = true;
			dm.sceneMinPq = 0;
			dm.sceneMaxPq = static_cast<uint16_t>(std::lround(Pq(40.0) * 4095.0));
			dm.sceneAvgPq = static_cast<uint16_t>(std::lround(Pq(4.0) * 4095.0));
			const DvDolbyStyle::Curve c = DvDolbyStyle::ForDm(dm, 0.005, 48.0);
			Assert::IsFalse(c.identity, L"dark scene with sMin < tMin must engage shadow lift without expanding peak");
			Assert::IsTrue(c.Map(Pq(40.0)) <= Pq(40.0) + 1e-6, L"[C]:115: the 40-nit peak is not lifted toward 48 nits");
			Assert::IsTrue(c.Map(c.sMax) <= c.sMax + 1e-12, L"the scene peak maps to no more than itself");
			Assert::AreEqual(c.sMax, c.tMax, 1e-12, L"the upper anchor is the scene peak, not the target peak");
			Assert::AreEqual(c.tMin, c.Map(c.sMin), 1e-12, L"the scene minimum maps to the target minimum (the lifted black)");
			// Mandatory negative control (Rule 3): when master black already exceeds target black (sourceMinPq = 62 ->
			// sMin = 62/4095 > tMin(0.005 nits)) and scene peak fits target, Build() intentionally returns identity.
			VpvDolbyVisionMetadata liftedMaster = dm;
			liftedMaster.sourceMinPq = 62;
			const DvDolbyStyle::Curve nc = DvDolbyStyle::ForDm(liftedMaster, 0.005, 48.0);
			Assert::IsTrue(nc.identity, L"negative control: master black above target black with peak <= target must stay identity");
			// Across the whole scene range nothing is mapped above the scene peak and the curve stays monotonic (the lifted black is the
			// target's own minimum, as for any scene whose shadows are below the target's).
			double last = -1.0;
			for (int k = 0; k <= 1000; ++k)
			{
				const double x = c.sMax * k / 1000.0;
				const double y = c.Map(x);
				Assert::IsTrue(y <= c.sMax + 1e-9, L"no value of the scene is expanded above its peak");
				Assert::IsTrue(y >= last - 1e-12, L"monotonic");
				last = y;
			}
			// The same for the direct Build call with other dark peaks and target peaks.
			for (const double peakNits : { 5.0, 20.0, 40.0 })
				for (const double targetNits : { 48.0, 100.0, 1000.0 })
				{
					const DvDolbyStyle::Curve d = DvDolbyStyle::Build(Pq(0.0), Pq(peakNits * 0.1), Pq(peakNits), Pq(0.005), Pq(targetNits));
					Assert::IsTrue(d.Map(Pq(peakNits)) <= Pq(peakNits) + 1e-6, L"Build: a dark scene is never expanded above its peak");
				}
			// The former fixture (mastering minimum code 62, above the 0.005-nit target): the 40-nit scene fits the target, so
			// the curve is the identity and still lifts nothing above the scene peak.
			VpvDolbyVisionMetadata fits = dm;
			fits.sourceMinPq = 62;
			const DvDolbyStyle::Curve f = DvDolbyStyle::ForDm(fits, 0.005, 48.0);
			Assert::IsTrue(f.identity, L"sourceMinPq 62: the scene fits the target, the identity");
			Assert::IsTrue(f.Map(Pq(40.0)) <= Pq(40.0) + 1e-6, L"sourceMinPq 62: the 40-nit peak is not lifted");
		}

		// GEM-006: a scene that COMPRESSES (its peak above the target's) is untouched by the dark-scene clamp: min(tMax, sMax) is
		// tMax there, so sMid / tMid / c1 / c2 / c3 are exactly what the pre-fix code (d0fc40841) produced. The pins are the
		// pre-fix arithmetic evaluated in IEEE double (a line-for-line port of the pre-fix Build and Solve over the DvMath PQ).
		TEST_METHOD(CompressingSceneCurveIsUnchanged)
		{
			using namespace DvDolby;
			struct Pin { double sMin, sAvg, sMax, tMin, tMax, sMid, tMid, c1, c2, c3; };
			const Pin pins[] = {
				{ 0.001, 40.0, 1000.0, 0.005, 48.0, 0.419284117712411, 0.3732082723629364, -0.001680468765265592, 2.733106298397453, 4.927516856072622 },
				{ 0.001, 150.0, 4000.0, 0.005, 100.0, 0.5493020361319259, 0.4341281181461443, 0.0020497482891898224, 2.113006050792937, 3.055344148528117 },
				{ 0.01, 10.0, 600.0, 0.0001, 300.0, 0.29969909242098597, 0.29969909242098597, -0.024641217446563564, 1.2252274367773122, 0.47717053640945967 },
			};
			for (const Pin& p : pins)
			{
				const DvDolbyStyle::Curve c = DvDolbyStyle::Build(Pq(p.sMin), Pq(p.sAvg), Pq(p.sMax), Pq(p.tMin), Pq(p.tMax));
				Assert::IsFalse(c.identity);
				Assert::AreEqual(Pq(p.tMax), c.tMax, 0.0, L"the upper anchor is the target peak (the scene is brighter)");
				Assert::AreEqual(p.sMid, c.sMid, 1e-12, L"sMid");
				Assert::AreEqual(p.tMid, c.tMid, 1e-12, L"tMid");
				Assert::AreEqual(p.c1, c.c1, 1e-12, L"c1");
				Assert::AreEqual(p.c2, c.c2, 1e-12, L"c2");
				Assert::AreEqual(p.c3, c.c3, 1e-12, L"c3");
				Assert::AreEqual(Pq(p.tMax), c.Map(c.sMax), 1e-9, L"scene max -> target max, as before");
			}
		}

		// GEM-006 gate G1 MUST-4: a scene whose peak is at or below the display black (sMax <= tMin) has nothing to map: Build returns the
		// identity. Before e37296dc9 the usability test used the unclamped target peak, the clamp effTMax = min(tMax, sMax) then fell
		// below tMin and the chord fallback had a NEGATIVE slope (a decreasing curve: a DV fade to black on a 0.005 - 0.05-nit display
		// would size its tone LUT from it). Every case is also monotonic non-decreasing; a control that does compress is not identity.
		TEST_METHOD(ScenePeakBelowTheBlackIsTheIdentity)
		{
			using namespace DvDolby;
			struct Case { const char* name; double sMin, sAvg, sMax, tMin, tMax; };
			const Case identity[] = {
				{ "scene peak 0", Pq(0.0), 0.0, 0.0, Pq(0.005), Pq(100.0) },
				{ "scene peak 0.003 nits on a 0.005-nit black", Pq(0.0), 0.0, Pq(0.003), Pq(0.005), Pq(100.0) },
				{ "scene peak 0.005 nits on a 0.005-nit black", Pq(0.0), 0.0, Pq(0.005), Pq(0.005), Pq(100.0) },
				{ "scene peak 0.003 nits with an average", Pq(0.0), Pq(0.001), Pq(0.003), Pq(0.005), Pq(100.0) },
				{ "scene peak 0.02 nits on a 0.05-nit black", Pq(0.0), 0.0, Pq(0.02), Pq(0.05), Pq(100.0) },
				{ "scene peak 0.02 nits, a bright display peak", Pq(0.0), Pq(0.01), Pq(0.02), Pq(0.05), Pq(1000.0) },
			};
			for (const Case& c : identity)
			{
				const std::wstring name(c.name, c.name + std::strlen(c.name));
				const DvDolbyStyle::Curve curve = DvDolbyStyle::Build(c.sMin, c.sAvg, c.sMax, c.tMin, c.tMax);
				Assert::IsTrue(curve.identity, (name + L": nothing usable is the identity").c_str());
				double last = -1.0;
				for (int k = 0; k <= 400; ++k)
				{
					const double x = k / 400.0;
					const double y = curve.Map(x);
					Assert::AreEqual(x, y, 0.0, (name + L": identity maps every value to itself").c_str());
					Assert::IsTrue(y >= last, (name + L": monotonic non-decreasing").c_str());
					last = y;
				}
			}
			// Control: a scene whose peak is above the display peak still compresses (not the identity) and stays monotonic.
			const DvDolbyStyle::Curve compress = DvDolbyStyle::Build(Pq(0.0), 0.0, Pq(100.0), Pq(0.005), Pq(48.0));
			Assert::IsFalse(compress.identity, L"a scene that needs compressing is not the identity");
			double last = -1.0;
			for (int k = 0; k <= 400; ++k)
			{
				const double y = compress.Map(k / 400.0);
				Assert::IsTrue(y >= last - 1e-12, L"the compressing curve is monotonic");
				last = y;
			}
		}

		TEST_METHOD(IctcpRoundTripsAndGreyIntensityIsPqOfLuminance)
		{
			const DvDolbyStyle::IctcpSignal s = DvDolby::Sdr(100.0);
			std::mt19937 rng(4);
			std::uniform_real_distribution<double> u(0.01, 100.0);
			for (int k = 0; k < 500; ++k)
			{
				const double nits[3] = { u(rng), u(rng), u(rng) };
				double ictcp[3], back[3];
				DvDolbyStyle::ToIctcp(nits, s.toLms, ictcp);
				DvDolbyStyle::FromIctcp(ictcp, s.fromLms, back);
				for (int c = 0; c < 3; ++c)
					Assert::AreEqual(nits[c], back[c], nits[c] * 1e-7 + 1e-9);
			}
			const double grey[3] = { 30.0, 30.0, 30.0 };
			double ictcp[3];
			DvDolbyStyle::ToIctcp(grey, s.toLms, ictcp);
			Assert::AreEqual(DvDolby::Pq(30.0), ictcp[0], 2e-4, L"grey I = PQ(Y)");
			Assert::AreEqual(0.0, ictcp[1], 2e-4);
			Assert::AreEqual(0.0, ictcp[2], 2e-4);
		}

		TEST_METHOD(TrimsInIctcpActOnIntensityAndChroma)
		{
			const DvDolbyStyle::IctcpSignal s = DvDolby::Sdr();
			auto ictcpOf = [&](const double rgb[3], double out[3])
			{
				double n[3];
				for (int c = 0; c < 3; ++c) n[c] = DolbyVisionTrims::ToNits(rgb[c], s.signal);
				DvDolbyStyle::ToIctcp(n, s.toLms, out);
			};
			// Neutral: identity.
			std::mt19937 rng(8);
			std::uniform_real_distribution<double> u(0.0, 1.0);
			for (int k = 0; k < 300; ++k)
			{
				double px[3] = { u(rng), u(rng), u(rng) }, ref[3] = { px[0], px[1], px[2] };
				DvDolbyStyle::ApplyPixelIctcp(px, DvTrimSelection::ExtParams(), s);
				for (int c = 0; c < 3; ++c)
					Assert::AreEqual(ref[c], px[c], 1e-6, L"neutral trims: identity in ICtCp");
			}
			// Slope on intensity: a grey brightens by the curve, stays grey.
			DvTrimSelection::ExtParams slope;
			slope.base.slope = 1.2;
			double grey[3] = { 0.5, 0.5, 0.5 }, g0[3] = { 0.5, 0.5, 0.5 };
			double before[3], after[3];
			ictcpOf(g0, before);
			DvDolbyStyle::ApplyPixelIctcp(grey, slope, s);
			ictcpOf(grey, after);
			const double peakPq = DolbyVisionTrims::PqFromNits(s.signal.peakNits);
			const double want = DvTrimSelection::Curve(before[0] / peakPq, slope, DolbyVisionTrims::kOffsetFadePq / peakPq) * peakPq;
			Assert::AreEqual(want, after[0], 1e-6, L"I' = the trim curve of I");
			Assert::IsTrue(std::fabs(grey[0] - grey[1]) < 1e-6 && std::fabs(grey[1] - grey[2]) < 1e-6, L"grey stays grey");
			// Saturation gain scales (Ct, Cp), intensity kept.
			DvTrimSelection::ExtParams satp;
			satp.base.saturationGain = 1.3;
			double col[3] = { 0.6, 0.45, 0.4 }, c0[3] = { 0.6, 0.45, 0.4 };
			ictcpOf(c0, before);
			DvDolbyStyle::ApplyPixelIctcp(col, satp, s);
			ictcpOf(col, after);
			Assert::AreEqual(before[0], after[0], 1e-6, L"intensity kept");
			Assert::AreEqual(before[1] * 1.3, after[1], std::fabs(before[1]) * 1e-4 + 1e-7);
			Assert::AreEqual(before[2] * 1.3, after[2], std::fabs(before[2]) * 1e-4 + 1e-7);
			// Hue vector: rotation in the (Ct, Cp) plane, chroma magnitude and intensity kept.
			DvTrimSelection::ExtParams hue;
			for (int k = 0; k < 6; ++k) hue.hueDegrees[k] = 10.0;
			double h[3] = { 0.6, 0.45, 0.4 };
			DvDolbyStyle::ApplyPixelIctcp(h, hue, s);
			ictcpOf(h, after);
			const double a0 = std::atan2(before[2], before[1]), a1 = std::atan2(after[2], after[1]);
			Assert::AreEqual(10.0, (a1 - a0) * 180.0 / DvTrimSelection::kPi, 1e-3, L"rotated 10 degrees");
			Assert::AreEqual(std::hypot(before[1], before[2]), std::hypot(after[1], after[2]), 1e-6);
			// Strong saturation never pushes a channel below black; below-black parts are carried.
			DvTrimSelection::ExtParams strong;
			strong.base.saturationGain = 1.5;
			for (int k = 0; k < 6; ++k) { strong.saturation[k] = 1.5; strong.hueDegrees[k] = 25.0; }
			for (int k = 0; k < 2000; ++k)
			{
				double px[3] = { u(rng), u(rng) * u(rng), u(rng) * u(rng) * u(rng) };
				DvDolbyStyle::ApplyPixelIctcp(px, strong, s);
				for (int c = 0; c < 3; ++c)
					Assert::IsTrue(DolbyVisionTrims::ToNits(px[c], s.signal) >= -1e-9, L"no new below-black");
			}
			double btb[3] = { 0.5, 0.5, -0.05 };
			DvDolbyStyle::ApplyPixelIctcp(btb, DvTrimSelection::ExtParams(), s);
			Assert::AreEqual(-0.05, btb[2], 1e-6, L"a below-black channel is carried unchanged by neutral trims");
		}

		// GEM-W1B V1 colour-dv-hdr MUST-1: bisection on the chroma scale: saturation rises smoothly across the gamut edge
		// (halving cut the chroma 50% at the first step) and the result is never out of gamut.
		TEST_METHOD(SaturationIsMonotoneAcrossTheGamutEdge)
		{
			const DvDolbyStyle::IctcpSignal s = DvDolby::Sdr();
			const double src[3] = { 0.9, 0.1, 0.05 };
			double before[3], n[3];
			for (int c = 0; c < 3; ++c) n[c] = DolbyVisionTrims::ToNits(src[c], s.signal);
			DvDolbyStyle::ToIctcp(n, s.toLms, before);
			double previous = 0.0;
			for (int step = 0; step <= 20; ++step)
			{
				DvTrimSelection::ExtParams p;
				p.base.saturationGain = 1.0 + 0.05 * step;
				double px[3] = { src[0], src[1], src[2] }, out[3], nn[3];
				DvDolbyStyle::ApplyPixelIctcp(px, p, s);
				for (int c = 0; c < 3; ++c)
				{
					nn[c] = DolbyVisionTrims::ToNits(px[c], s.signal);
					Assert::IsTrue(std::isfinite(px[c]) && nn[c] >= -1e-9, L"in gamut and finite");
				}
				DvDolbyStyle::ToIctcp(nn, s.toLms, out);
				const double chroma = std::hypot(out[1], out[2]);
				Assert::IsTrue(chroma >= previous * 0.99, L"chroma never steps down as the gain rises (no 50% cliff)");
				previous = chroma;
			}
			Assert::IsTrue(previous > std::hypot(before[1], before[2]) * 0.9, L"the edge keeps most of the chroma");
		}

		// GEM-W1B V1 colour-dv-hdr MUST-2: the PQ decode has no pole above 1 (WTW + saturation/hue trims).
		TEST_METHOD(NitsFromPqIsFiniteAbovePqOne)
		{
			double last = 0.0;
			for (double pq = 0.9; pq <= 3.0; pq += 0.01)
			{
				const double nits = DolbyVisionTrims::NitsFromPq(pq);
				Assert::IsTrue(std::isfinite(nits) && nits >= last, L"finite and non-decreasing");
				last = nits;
			}
		}

		TEST_METHOD(LibplaceboFunctionSwitchAndFallback)
		{
			using namespace DvDolby;
			const pl_tone_map_function& f = DvDolbyStyle::Function();
			Assert::IsTrue(f.scaling == PL_HDR_PQ && f.map != nullptr && f.map_inverse == nullptr);
			pl_tone_map_params p = {};
			p.input_scaling = p.output_scaling = PL_HDR_PQ;
			p.input_min = static_cast<float>(Pq(0.001));
			p.input_max = static_cast<float>(Pq(1000.0));
			p.input_avg = static_cast<float>(Pq(10.0));
			p.output_min = static_cast<float>(Pq(0.005));
			p.output_max = static_cast<float>(Pq(48.0));
			std::vector<float> lut(256);
			for (size_t i = 0; i < lut.size(); ++i)
				lut[i] = p.input_min + (p.input_max - p.input_min) * static_cast<float>(i) / 255.0f;
			p.lut_size = lut.size();
			f.map(lut.data(), &p);
			Assert::AreEqual(p.output_min, lut.front(), 1e-5f);
			Assert::AreEqual(p.output_max, lut.back(), 1e-5f);
			for (size_t i = 1; i < lut.size(); ++i)
				Assert::IsTrue(lut[i] >= lut[i - 1]);
			// The switch: DV pictures get the function, others the configured one back.
			pl_tone_map_function configured = {};
			pl_color_map_params cmp = {};
			cmp.tone_mapping_function = &configured;
			DvDolbyStyle::ToneSwitch sw;
			sw.Apply(cmp, &f);
			Assert::IsTrue(cmp.tone_mapping_function == &f);
			sw.Apply(cmp, nullptr);
			Assert::IsTrue(cmp.tone_mapping_function == &configured);
			sw.Apply(cmp, &f);
			pl_tone_map_function reapplied = {};
			cmp.tone_mapping_function = &reapplied;   // a settings apply in between
			sw.Apply(cmp, nullptr);
			Assert::IsTrue(cmp.tone_mapping_function == &reapplied, L"a re-applied setting is kept");
			// Fallback reasons (the renderer lists "DV tone mapping" and keeps the configured libplacebo curve [+ trims]).
			// SW-COLOUR SCO-C-4 / S05 N11 (owner OQ-2 YES, 2026-12-05): the substitute is the configured curve, not BT.2390.
			// Contract: FallbackName(trimsOn, libplaceboCurve) returns the curve [+ " + trims"]; the one-argument overload is
			// removed; StatusText names it. The pins use curves other than bt2390 ("spline", "mobius") so the old fixed
			// substitute cannot pass them. Fails at e25669215: the two-argument FallbackName does not exist (compile) and
			// StatusText names "bt2390".
			Assert::AreEqual(std::string(), DvDolbyStyle::CannotRun(false, true, PL_COLOR_TRC_LINEAR, false), L"not asked: no fallback");
			Assert::AreEqual(std::string(), DvDolbyStyle::CannotRun(true, false, PL_COLOR_TRC_GAMMA24, true));
			Assert::AreEqual(std::string("a calibration LUT is active"), DvDolbyStyle::CannotRun(true, true, PL_COLOR_TRC_PQ, true));
			Assert::AreEqual(std::string("unsupported output transfer"), DvDolbyStyle::CannotRun(true, false, PL_COLOR_TRC_HLG, true));
			Assert::AreEqual(std::string("shaders/DV trims.glsl did not load"), DvDolbyStyle::CannotRun(true, false, PL_COLOR_TRC_PQ, true, true));
			Assert::AreEqual(std::string("spline"), DvDolbyStyle::FallbackName(false, "spline"), L"no '+ trims' when dv_trims is off");
			Assert::AreEqual(std::string("mobius + trims"), DvDolbyStyle::FallbackName(true, "mobius"), L"the configured curve + trims");
			Assert::AreEqual(std::string("DV tone mapping: spline (Dolby-style could not run: a calibration LUT is active)"),
				DvDolbyStyle::StatusText(DvDolbyStyle::Mode::DolbyStyle, false, "spline", "a calibration LUT is active", false));
			Assert::AreEqual(std::string("DV tone mapping: mobius (Dolby-style could not run: unsupported output transfer)"),
				DvDolbyStyle::StatusText(DvDolbyStyle::Mode::DolbyStyle, false, "mobius", "unsupported output transfer", false));
			Assert::AreEqual(std::string("DV tone mapping: Dolby-style (approx.); L1 missing -> mid-range fallback"),
				DvDolbyStyle::StatusText(DvDolbyStyle::Mode::DolbyStyle, true, "bt2390", "", true, true));
			Assert::AreEqual(std::string("DV tone mapping: Dolby-style (approx.)"),
				DvDolbyStyle::StatusText(DvDolbyStyle::Mode::DolbyStyle, true, "bt2390", ""));
			Assert::AreEqual(std::string("DV tone mapping: spline + trims (Dolby-style could not run: a calibration LUT is active)"),
				DvDolbyStyle::StatusText(DvDolbyStyle::Mode::DolbyStyle, false, "spline", "a calibration LUT is active"));
			Assert::IsTrue(DvDolbyStyle::StatusText(DvDolbyStyle::Mode::DolbyStyle, false, "spline", "a calibration LUT is active")
				.find("bt2390") == std::string::npos, L"negative control: the old fixed substitute is not named");
			Assert::AreEqual(std::string("DV tone mapping: libplacebo (spline)"),
				DvDolbyStyle::StatusText(DvDolbyStyle::Mode::Libplacebo, false, "spline", ""));
			const auto off = DvDolbyStyle::ShaderParameters(false, nullptr);
			Assert::AreEqual<size_t>(1, off.size());
			Assert::AreEqual(0.0, off[0].second);
			const auto on = DvDolbyStyle::ShaderParameters(true, nullptr);
			Assert::AreEqual<size_t>(19, on.size(), L"dv_space + the matrix + its inverse");
			double m[3][3], mi[3][3];
			for (int k = 0; k < 9; ++k) { m[k / 3][k % 3] = on[1 + k].second; mi[k / 3][k % 3] = on[10 + k].second; }
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
					Assert::AreEqual(r == c ? 1.0 : 0.0, m[r][0] * mi[0][c] + m[r][1] * mi[1][c] + m[r][2] * mi[2][c], 1e-12);
		}

		// Through libplacebo's own LUT generation (pl_tone_map_generate, the path its colour map
		// takes): the generated LUT is the curve (GPU check 2026-10-24 showed a PQ-linear result).
		TEST_METHOD(LibplaceboGeneratesTheCurve)
		{
			using namespace DvDolby;
			pl_tone_map_params p = {};
			p.function = &DvDolbyStyle::Function();
			p.input_scaling = p.output_scaling = PL_HDR_PQ;
			p.lut_size = 64;
			p.input_min = static_cast<float>(Pq(0.0));
			p.input_max = static_cast<float>(Pq(200.0));
			p.input_avg = static_cast<float>(Pq(5.0));
			p.output_min = static_cast<float>(Pq(0.0));
			p.output_max = static_cast<float>(Pq(100.0));
			std::vector<float> lut(p.lut_size);
			pl_tone_map_generate(lut.data(), &p);
			const DvDolbyStyle::Curve c = DvDolbyStyle::Build(p.input_min, p.input_avg, p.input_max, p.output_min, p.output_max);
			std::string text;
			double worst = 0.0;
			for (size_t i = 0; i < lut.size(); ++i)
			{
				const double x = p.input_min + (p.input_max - p.input_min) * i / (lut.size() - 1.0);
				worst = (std::max)(worst, std::fabs(lut[i] - c.Map(x)));
				if (i % 8 == 0) text += std::to_string(x) + "->" + std::to_string(lut[i]) + "/" + std::to_string(c.Map(x)) + " ";
			}
			Logger::WriteMessage(("libplacebo LUT vs curve: " + text + " worst " + std::to_string(worst) + "\n").c_str());
			Assert::IsTrue(worst < 1e-4, L"libplacebo's generated LUT is the curve");
		}

		// fix/dv-dolby-style-dark (2026-10-25): the "one stop dark" report (100-nit target: 200 -> 98.5,
		// 20 -> 9.7, 5 -> ~2, 1 -> 0.21 nits) suspected the ICtCp trims of darkening on top of the
		// curve. The whole CPU chain here - the curve (as libplacebo runs it) then the ICtCp trims on
		// the display-referred intensity - keeps a grey wedge on the curve: neutral trims exactly, the
		// corpus's own L2 trim (policy-1080p24-real, 100 nits) within the trim's own small,
		// brightening change. (The report's numbers are bt2390 at the default 203-nit sRGB target
		// read as a 100-nit 2.2 picture: the GPU jobs lost their settings to a literal new line.)
		TEST_METHOD(CurveThenIctcpTrimsKeepTheWedgeOnTheCurve)
		{
			using namespace DvDolby;
			const double p3r[2] = { 0.680, 0.320 }, p3g[2] = { 0.265, 0.690 }, p3b[2] = { 0.150, 0.060 }, d65[2] = { 0.3127, 0.3290 };
			VpvDolbyVisionMetadata::Trim corpus;   // the corpus's first L2 (log: target 100 nits)
			corpus.level = 2;
			corpus.targetMaxPq = 2081;
			corpus.slope = 2208; corpus.offset = 2088; corpus.power = 1848; corpus.chromaWeight = 1928; corpus.saturationGain = 1888;
			const DvTrimSelection::ExtParams neutral, l2 = DvTrimSelection::FromL2(corpus);
			for (double target : { 100.0, 600.0, 1000.0 })
			{
				DolbyVisionTrims::Signal sig;
				sig.pq = target > 100.0;   // the 100-nit cinema target is a 2.2 output, the others PQ
				sig.gamma = 2.2;
				sig.peakNits = target;
				DolbyVisionTrims::LuminanceWeights(p3r, p3g, p3b, d65, sig.kr, sig.kg, sig.kb);
				const DvDolbyStyle::IctcpSignal s = DvDolbyStyle::MakeSignal(sig, p3r, p3g, p3b, d65);
				// The corpus's dim scene at 100 nits (L1 0 / 5 / 200 nits); a 4000-nit master above.
				const DvDolbyStyle::Curve c = DvDolbyStyle::Build(Pq(0.0), Pq(5.0), Pq(target > 100.0 ? 4000.0 : 200.21), Pq(0.0), Pq(target));
				Assert::IsFalse(c.identity);
				for (double nits : { 200.0, 100.0, 20.0, 5.0, 1.0, 0.2 })
				{
					const double curveNits = DolbyVisionTrims::NitsFromPq(c.Map(Pq(nits)));   // the curve alone
					for (int withTrims = 0; withTrims < 2; ++withTrims)
					{
						double px[3];
						for (int k = 0; k < 3; ++k) px[k] = DolbyVisionTrims::FromNits(curveNits, sig);
						DvDolbyStyle::ApplyPixelIctcp(px, withTrims ? l2 : neutral, s);
						const double out = DolbyVisionTrims::ToNits(px[1], sig), ratio = out / curveNits;
						char msg[200];
						sprintf_s(msg, "target %.0f, %s: %.3f nits -> curve %.4f, after trims %.4f (x%.4f)\n", target,
							withTrims ? "corpus L2" : "neutral trims", nits, curveNits, out, ratio);
						Logger::WriteMessage(msg);
						if (!withTrims)
							Assert::AreEqual(1.0, ratio, 1e-4, L"neutral trims: the curve exactly");
						else
						{
							// The trim's own change (slope 1.04, offset +0.01, power 0.95: brighter), never darker.
							Assert::IsTrue(ratio >= 1.0 - 1e-4 && ratio < 2.0, L"corpus L2: brighter than the curve by the trim alone, never darker (1e-4), under one stop");
							const double peakPq = Pq(target), i = Pq(curveNits);
							const double want = DolbyVisionTrims::NitsFromPq(DvTrimSelection::Curve(i / peakPq, l2, DolbyVisionTrims::kOffsetFadePq / peakPq) * peakPq);
							Assert::AreEqual(want, out, want * 2e-3 + 1e-6, L"a grey's intensity is the trim curve of the curve's output");
						}
						for (int k = 0; k < 3; ++k)
							Assert::AreEqual(out, DolbyVisionTrims::ToNits(px[k], sig), out * 1e-4 + 1e-7, L"grey stays grey");
					}
				}
			}
		}

		TEST_METHOD(ReferenceConditionsDescribeWhatTheGradeAssumed)
		{
			using namespace DvDolby;
			VpvDolbyVisionMetadata dm;
			dm.valid = true;
			dm.sourceMinPq = 62;
			dm.sourceMaxPq = static_cast<uint16_t>(Pq(4000.0) * 4095.0 + 0.5);
			auto l8 = [](uint8_t index, uint16_t slope) {
				VpvDolbyVisionMetadata::Trim t;
				t.level = 8; t.targetDisplayIndex = index; t.slope = slope; t.offset = t.power = t.chromaWeight = t.saturationGain = 2048;
				return t;
			};
			dm.trims[dm.trimCount++] = l8(1, 2300);
			dm.trims[dm.trimCount++] = l8(27, 2100);
			auto& td = dm.targetDisplays[dm.targetDisplayCount++];
			td.index = 27; td.maxPq = static_cast<uint16_t>(Pq(600.0) * 4095.0 + 0.5); td.minPq = static_cast<uint16_t>(Pq(0.005) * 4095.0 + 0.5);
			dm.hasL6 = true; dm.l6MaxDisplayMasteringLuminance = 4000; dm.l6MinDisplayMasteringLuminance = 50;
			dm.hasL11 = true; dm.l11ContentType = 1; dm.l11ReferenceMode = true;
			dm.hasL9 = true; dm.l9SourcePrimaryIndex = 0;
			const DvTrimSelection::Selection sel = DvTrimSelection::Select(dm, 300.0);
			DvDolbyStyle::ReferenceConditions r = DvDolbyStyle::Conditions(dm, sel, true, "bt2390");
			Assert::IsTrue(r.valid && r.trimLevel == DvTrimSelection::Level::L8 && r.trimApplied);
			Assert::AreEqual(300.0, r.trimTargetMaxNits, 3.0, L"the interpolated trim target follows the tone-mapping target");
			Assert::IsTrue(r.trimTargetMinNits > 0.0 && r.trimTargetMinNits < 0.005);
			Assert::IsTrue(r.masteringFromL6 && r.masteringPeakNits == 4000.0 && std::fabs(r.masteringMinNits - 0.005) < 1e-12);
			Assert::IsTrue(r.contentType == 1 && r.referenceMode && r.sourcePrimaryIndex == 0);
			Assert::IsTrue(r.dolbyStyleCurve && r.curve == "dolby_style");
			// Below every target: the 100-nit trim's own target; libplacebo's curve named.
			// S05 N11: a curve other than bt2390 (the old fixed fallback name), so the pin shows the configured curve is
			// what the record carries.
			r = DvDolbyStyle::Conditions(dm, DvTrimSelection::Select(dm, 48.0), false, "mobius");
			Assert::AreEqual(100.0, r.trimTargetMaxNits, 0.5);
			Assert::IsTrue(!r.dolbyStyleCurve && r.curve == "mobius");
			// No L6: the DM's source range (L0).
			dm.hasL6 = false;
			r = DvDolbyStyle::Conditions(dm, sel, false, "bt2390");
			Assert::IsFalse(r.masteringFromL6);
			Assert::AreEqual(4000.0, r.masteringPeakNits, 4000.0 * 0.01);
		}

		// T4-01: opt-in coneSpaceExtendedCarry transforms extended-range display RGB into physical BT.2100 LMS cones
		// before splitting positive vs negative cone carry, matching ground-truth BT.2020 ICtCp trims on wide-gamut
		// BT.2020 colours carried in extended-range BT.709 / P3 while keeping default coneSpaceExtendedCarry=false bit-identical.
		TEST_METHOD(ConeSpaceExtendedCarryPreservesWideGamutAndSubBlackConesWithDefaultBitIdentity)
		{
			const double r2020[2] = { 0.708, 0.292 }, g2020[2] = { 0.170, 0.797 }, b2020[2] = { 0.131, 0.046 };
			const double d65[2] = { 0.3127, 0.3290 };
			DolbyVisionTrims::Signal sig2020;
			sig2020.pq = false;
			sig2020.gamma = 1.0;
			sig2020.peakNits = 100.0;
			DolbyVisionTrims::LuminanceWeights(r2020, g2020, b2020, d65, sig2020.kr, sig2020.kg, sig2020.kb);
			const DvDolbyStyle::IctcpSignal is2020 = DvDolbyStyle::MakeSignal(sig2020, r2020, g2020, b2020, d65);

			DolbyVisionTrims::Signal sig709 = sig2020;
			DolbyVisionTrims::LuminanceWeights(DvMath::kBt709Red, DvMath::kBt709Green, DvMath::kBt709Blue, d65,
				sig709.kr, sig709.kg, sig709.kb);
			const DvDolbyStyle::IctcpSignal is709 = DvDolbyStyle::MakeSignal(
				sig709, DvMath::kBt709Red, DvMath::kBt709Green, DvMath::kBt709Blue, d65);

			// Matrix converting BT.2020 linear nits -> extended-range BT.709 linear nits via LMS.
			double m2020To709[3][3]{};
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
					for (int k = 0; k < 3; ++k)
						m2020To709[r][c] += is709.fromLms[r][k] * is2020.toLms[k][c];

			// Wide-gamut BT.2020 green (4, 50, 2) nits stays interior to BT.2020 after darkening while carrying negative
			// R (<-20 nits) and B (<-2 nits) in extended-range BT.709, with all three physical BT.2100 LMS cones positive.
			const double bt2020GreenNits[3] = { 4.0, 50.0, 2.0 };
			double ext709Nits[3]{};
			DvMath::Mul(m2020To709, bt2020GreenNits, ext709Nits);
			Assert::IsTrue(ext709Nits[0] < -20.0 && ext709Nits[1] > 50.0 && ext709Nits[2] < -2.0);

			DvTrimSelection::ExtParams trim;
			trim.base.slope = 0.80;
			trim.base.saturationGain = 1.0;

			// Ground truth: apply ICtCp trim directly in BT.2020, then transform resulting nits to extended-range BT.709.
			double ref2020Sig[3] = {
				DolbyVisionTrims::FromNits(bt2020GreenNits[0], sig2020),
				DolbyVisionTrims::FromNits(bt2020GreenNits[1], sig2020),
				DolbyVisionTrims::FromNits(bt2020GreenNits[2], sig2020),
			};
			DvDolbyStyle::ApplyPixelIctcp(ref2020Sig, trim, is2020, nullptr, true, false);
			const double ref2020OutNits[3] = {
				DolbyVisionTrims::ToNits(ref2020Sig[0], sig2020),
				DolbyVisionTrims::ToNits(ref2020Sig[1], sig2020),
				DolbyVisionTrims::ToNits(ref2020Sig[2], sig2020),
			};
			double expected709Nits[3]{};
			DvMath::Mul(m2020To709, ref2020OutNits, expected709Nits);

			double px709[3] = {
				DolbyVisionTrims::FromNits(ext709Nits[0], sig709),
				DolbyVisionTrims::FromNits(ext709Nits[1], sig709),
				DolbyVisionTrims::FromNits(ext709Nits[2], sig709),
			};
			double legacyOut[3] = { px709[0], px709[1], px709[2] };
			double defOut[3] = { px709[0], px709[1], px709[2] };
			double coneOut[3] = { px709[0], px709[1], px709[2] };
			DvDolbyStyle::ApplyPixelIctcp(legacyOut, trim, is709, nullptr, true, false);
			DvDolbyStyle::ApplyPixelIctcp(defOut, trim, is709, nullptr, true);
			DvDolbyStyle::ApplyPixelIctcp(coneOut, trim, is709, nullptr, true, true);

			Assert::AreEqual(0, std::memcmp(coneOut, defOut, sizeof(defOut)),
				L"default ApplyPixelIctcp must use coneSpaceExtendedCarry=true matching DV trims.glsl");
			const double legacyErrR = std::fabs(DolbyVisionTrims::ToNits(legacyOut[0], sig709) - expected709Nits[0]);
			Assert::IsTrue(legacyErrR > 10.0,
				L"negative control: RGB-space carry split distorts extended-gamut BT.2020 green by >10 nits");
			for (int c = 0; c < 3; ++c)
				Assert::AreEqual(expected709Nits[c], DolbyVisionTrims::ToNits(coneOut[c], sig709), 1e-6,
					L"T4-01: coneSpaceExtendedCarry=true matches ground-truth BT.2020 ICtCp trim");

			// Sub-black negative LMS cone carry scales down proportionally when darkening (I2 < I1).
			const double subBlack2020[3] = { -4.0, 40.0, 20.0 };
			double subDark[3] = {
				DolbyVisionTrims::FromNits(subBlack2020[0], sig2020),
				DolbyVisionTrims::FromNits(subBlack2020[1], sig2020),
				DolbyVisionTrims::FromNits(subBlack2020[2], sig2020),
			};
			double subLegacy[3] = { subDark[0], subDark[1], subDark[2] };
			DvDolbyStyle::ApplyPixelIctcp(subLegacy, trim, is2020, nullptr, true, false);
			DvDolbyStyle::ApplyPixelIctcp(subDark, trim, is2020, nullptr, true, true);
			Assert::IsTrue(DolbyVisionTrims::ToNits(subDark[0], sig2020) > DolbyVisionTrims::ToNits(subLegacy[0], sig2020),
				L"T4-01: darkening trim attenuates sub-black LMS carry proportionally instead of adding full unattenuated BTB");

			// In-range non-negative pixel (L >= 0): coneSpaceExtendedCarry=true is bit-identical to false.
			double inRangeA[3] = { 0.25, 0.55, 0.15 }, inRangeB[3] = { 0.25, 0.55, 0.15 };
			DvDolbyStyle::ApplyPixelIctcp(inRangeA, trim, is709, nullptr, true, false);
			DvDolbyStyle::ApplyPixelIctcp(inRangeB, trim, is709, nullptr, true, true);
			Assert::AreEqual(0, std::memcmp(inRangeA, inRangeB, sizeof(inRangeA)),
				L"non-negative RGB pixels must remain bit-identical under coneSpaceExtendedCarry=true");

			// C0 continuity across L[0] = 0 (+1e-7 vs -1e-7 nits) under strong saturating trim:
			DvTrimSelection::ExtParams satTrim;
			satTrim.base.saturationGain = 1.5;
			double pxPlus[3] = {
				DolbyVisionTrims::FromNits(+1e-7, sig709),
				DolbyVisionTrims::FromNits(50.0, sig709),
				DolbyVisionTrims::FromNits(20.0, sig709),
			};
			double pxMinus[3] = {
				DolbyVisionTrims::FromNits(-1e-7, sig709),
				DolbyVisionTrims::FromNits(50.0, sig709),
				DolbyVisionTrims::FromNits(20.0, sig709),
			};
			DvDolbyStyle::ApplyPixelIctcp(pxPlus, satTrim, is709, nullptr, true);
			DvDolbyStyle::ApplyPixelIctcp(pxMinus, satTrim, is709, nullptr, true);
			for (int c = 0; c < 3; ++c)
				Assert::AreEqual(DolbyVisionTrims::ToNits(pxPlus[c], sig709),
					DolbyVisionTrims::ToNits(pxMinus[c], sig709), 1e-3,
					L"ApplyPixelIctcp must remain C0-continuous across L[c] = 0 gamut boundary");

			// Adversarial bisection-threshold & hue+saturation octant-crossing continuity checks:
			DvTrimSelection::ExtParams spikeTrim;
			spikeTrim.base.saturationGain = 1.8;
			double spPlus[3] = {
				DolbyVisionTrims::FromNits(+1e-7, sig709),
				DolbyVisionTrims::FromNits(38.941547, sig709),
				DolbyVisionTrims::FromNits(10.138778, sig709),
			};
			double spMinus[3] = {
				DolbyVisionTrims::FromNits(-1e-7, sig709),
				DolbyVisionTrims::FromNits(38.941547, sig709),
				DolbyVisionTrims::FromNits(10.138778, sig709),
			};
			DvDolbyStyle::ApplyPixelIctcp(spPlus, spikeTrim, is709, nullptr, true);
			DvDolbyStyle::ApplyPixelIctcp(spMinus, spikeTrim, is709, nullptr, true);
			for (int c = 0; c < 3; ++c)
				Assert::AreEqual(DolbyVisionTrims::ToNits(spPlus[c], sig709),
					DolbyVisionTrims::ToNits(spMinus[c], sig709), 1e-4,
					L"ApplyPixelIctcp bisection tolerance norm must not jump across L[0] = 0");

			DvTrimSelection::ExtParams hueSatTrim;
			hueSatTrim.base.saturationGain = 1.3;
			for (int k = 0; k < 6; ++k) hueSatTrim.hueDegrees[k] = 25.0;
			double hsPlus[3] = { DolbyVisionTrims::FromNits(+1e-7, sig2020), 0.0, DolbyVisionTrims::FromNits(300.0, sig2020) };
			double hsMinus[3] = { DolbyVisionTrims::FromNits(-1e-7, sig2020), 0.0, DolbyVisionTrims::FromNits(300.0, sig2020) };
			DvDolbyStyle::ApplyPixelIctcp(hsPlus, hueSatTrim, is2020, nullptr, true);
			DvDolbyStyle::ApplyPixelIctcp(hsMinus, hueSatTrim, is2020, nullptr, true);
			for (int c = 0; c < 3; ++c)
				Assert::AreEqual(DolbyVisionTrims::ToNits(hsPlus[c], sig2020),
					DolbyVisionTrims::ToNits(hsMinus[c], sig2020), 1e-4,
					L"ApplyPixelIctcp hue+saturation trim must remain C0-continuous across L[0] = 0");
		}

		// T2-04 / T2-05 / T2-06: finiteness & corrupt-code hardening in Build, ForDm, MakeSignal, ToNits/FromNits, and Conditions.
		TEST_METHOD(BuildForDmMakeSignalAndConditionsHardenCorruptAndFadedInputs)
		{
			using namespace DvDolby;
			const double nan = std::numeric_limits<double>::quiet_NaN();
			const double inf = std::numeric_limits<double>::infinity();

			// T2-04: Build returns identity on non-finite inputs.
			Assert::IsTrue(DvDolbyStyle::Build(nan, 0.3, 0.8, 0.01, 0.5).identity);
			Assert::IsTrue(DvDolbyStyle::Build(0.01, nan, 0.8, 0.01, 0.5).identity);
			Assert::IsTrue(DvDolbyStyle::Build(0.01, 0.3, inf, 0.01, 0.5).identity);
			Assert::IsTrue(DvDolbyStyle::Build(0.01, 0.3, 0.8, 0.01, nan).identity);

			// T2-05: ForDm guards !dm.valid, clamps sourceMaxPq > 4095, and rejects corrupt/sub-sMin L1 back to sourceMaxPq.
			VpvDolbyVisionMetadata invalidDm;
			invalidDm.valid = false;
			invalidDm.sourceMaxPq = 3696;
			Assert::IsTrue(DvDolbyStyle::ForDm(invalidDm, 0.005, 100.0).identity);

			VpvDolbyVisionMetadata corruptDm;
			corruptDm.valid = true;
			corruptDm.sourceMinPq = 200;
			corruptDm.sourceMaxPq = 60000; // > 4095: clamps to 4095 (1.0 PQ)
			corruptDm.hasSceneMetadata = true;
			corruptDm.sceneMinPq = 50;
			corruptDm.sceneAvgPq = 80;
			corruptDm.sceneMaxPq = 150; // > sceneMinPq, but 150 <= sourceMinPq (200) -> rejected in favour of sourceMaxPq!
			const DvDolbyStyle::Curve cCorrupt = DvDolbyStyle::ForDm(corruptDm, 0.005, 100.0);
			Assert::IsFalse(cCorrupt.identity);
			Assert::AreEqual(1.0, cCorrupt.sMax, 1e-12);

			// Inverted L1 (sceneMinPq > sceneMaxPq) is rejected back to sourceMaxPq, while uniform flash L1 (min == max > sMin) is honoured:
			VpvDolbyVisionMetadata invertedL1;
			invertedL1.valid = true;
			invertedL1.sourceMinPq = 62;
			invertedL1.sourceMaxPq = 3696;
			invertedL1.hasSceneMetadata = true;
			invertedL1.sceneMinPq = 3000;
			invertedL1.sceneAvgPq = 1500;
			invertedL1.sceneMaxPq = 500;
			Assert::AreEqual(3696.0 / 4095.0, DvDolbyStyle::ForDm(invertedL1, 0.005, 100.0).sMax, 1e-12);

			VpvDolbyVisionMetadata uniformFlash = invertedL1;
			uniformFlash.sceneMinPq = 3000;
			uniformFlash.sceneAvgPq = 3000;
			uniformFlash.sceneMaxPq = 3000;
			Assert::AreEqual(3000.0 / 4095.0, DvDolbyStyle::ForDm(uniformFlash, 0.005, 100.0).sMax, 1e-12);

			// T2-06: MakeSignal falls back to invertible BT.2020 LMS on collinear/singular primaries.
			DolbyVisionTrims::Signal badSig;
			badSig.pq = false;
			badSig.gamma = -2.0; // invalid non-positive gamma
			badSig.peakNits = nan; // invalid peak
			Assert::IsTrue(std::isfinite(DolbyVisionTrims::ToNits(0.5, badSig)));
			Assert::IsTrue(std::isfinite(DolbyVisionTrims::FromNits(25.0, badSig)));
			const double collinear[2] = { 0.3, 0.3 };
			const DvDolbyStyle::IctcpSignal fallbackSig = DvDolbyStyle::MakeSignal(
				badSig, collinear, collinear, collinear, DvMath::kD65);
			double prod[3][3]{};
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
					for (int k = 0; k < 3; ++k)
						prod[r][c] += fallbackSig.fromLms[r][k] * fallbackSig.toLms[k][c];
			Assert::AreEqual(1.0, prod[0][0], 1e-12);
			Assert::AreEqual(1.0, prod[1][1], 1e-12);
			Assert::AreEqual(1.0, prod[2][2], 1e-12);

			// T2-06: Conditions honours trims.targetMaxNits across fade-to-neutral and clamps sourceMaxPq > 4095.
			VpvDolbyVisionMetadata fadeDm;
			fadeDm.valid = true;
			fadeDm.sourceMinPq = 62;
			fadeDm.sourceMaxPq = static_cast<uint16_t>(std::lround(Pq(4000.0) * 4095.0));
			VpvDolbyVisionMetadata::Trim t600;
			t600.level = 2;
			t600.targetMaxPq = static_cast<uint16_t>(std::lround(Pq(600.0) * 4095.0));
			t600.slope = 2300;
			t600.offset = t600.power = t600.chromaWeight = t600.saturationGain = 2048;
			fadeDm.trims[fadeDm.trimCount++] = t600;
			const DvTrimSelection::Selection fadedSel = DvTrimSelection::Select(fadeDm, 1800.0);
			Assert::IsTrue(fadedSel.targetMaxNits > 1500.0);
			const DvDolbyStyle::ReferenceConditions cond = DvDolbyStyle::Conditions(fadeDm, fadedSel, true, "bt2390");
			Assert::AreEqual(fadedSel.targetMaxNits, cond.trimTargetMaxNits, 1e-9);

			fadeDm.sourceMaxPq = 65000;
			const DvDolbyStyle::ReferenceConditions clampedCond = DvDolbyStyle::Conditions(fadeDm, fadedSel, true, "bt2390");
			Assert::AreEqual(10000.0, clampedCond.masteringPeakNits, 1e-3);
		}
	};
}
