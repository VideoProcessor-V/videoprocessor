// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// New standalone test file — register in VideoProcessor-Test.vcxproj.items.props (NOT a Bill file).
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/colour/display_mapping/DvDolbyStyle.h>
#include <VP-V/modules/colour/display_mapping/DvTrimSelection.h>
#include <VP-V/modules/input/signal/VpvDolbyVisionMetadata.h>
#include <algorithm>
#include <cmath>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VpvBatch4Tests
{
	TEST_CLASS(Batch4F59L8OrderTests)
	{
	public:
		TEST_METHOD(L8PreferredOverL2UnlessEmptyOrExplicitlyForcedByL254)
		{
			// F59 Dolby order: whenever usable L8 trims exist and preferL2 is false, L8 wins even
			// when L2 targets bracket the display peak better than L8.
			VpvDolbyVisionMetadata dmBoth{};
			dmBoth.valid = true;
			dmBoth.sourceMinPq = 0;
			dmBoth.sourceMaxPq = 3696; // 4000 nits
			dmBoth.trimCount = 3;

			// L2 targets at 100 nits (2081) and 600 nits (2851): bracket a 300-nit display.
			dmBoth.trims[0].level = 2;
			dmBoth.trims[0].targetMaxPq = 2081;
			dmBoth.trims[0].slope = 2500;
			dmBoth.trims[0].offset = 2048;
			dmBoth.trims[0].power = 2048;
			dmBoth.trims[0].chromaWeight = 2048;
			dmBoth.trims[0].saturationGain = 2048;

			dmBoth.trims[1].level = 2;
			dmBoth.trims[1].targetMaxPq = 2851;
			dmBoth.trims[1].slope = 2400;
			dmBoth.trims[1].offset = 2048;
			dmBoth.trims[1].power = 2048;
			dmBoth.trims[1].chromaWeight = 2048;
			dmBoth.trims[1].saturationGain = 2048;

			// Single L8 target at predefined index 1 (100 nits, 2081 PQ): one-sided relative to 300 nits.
			dmBoth.trims[2].level = 8;
			dmBoth.trims[2].targetDisplayIndex = 1;
			dmBoth.trims[2].slope = 2300;
			dmBoth.trims[2].offset = 2048;
			dmBoth.trims[2].power = 2048;
			dmBoth.trims[2].chromaWeight = 2048;
			dmBoth.trims[2].saturationGain = 2048;

			const DvTrimSelection::Selection sL8 = DvTrimSelection::Select(
				dmBoth, 300.0, DvFidelity::GamutClass::Bt709, nullptr, nullptr);
			Assert::IsTrue(sL8.level == DvTrimSelection::Level::L8,
				L"F59: L8 must be preferred over L2 in Dolby order even when L2 brackets display better");
			Assert::IsFalse(sL8.l8CoveredWorse, L"F59: l8CoveredWorse must be false when L8 is selected");
			Assert::IsTrue(sL8.apply, L"F59: non-neutral L8 trim must apply");
			Assert::IsTrue(std::string(sL8.reason).find("L8 preferred (Dolby order)") != std::string::npos,
				L"F59: Selection::reason must preserve 'L8 preferred (Dolby order)'");

			// Negative control 1: empty L8 falls back cleanly to Level::L2.
			VpvDolbyVisionMetadata dmL2Only = dmBoth;
			dmL2Only.trimCount = 2;
			const DvTrimSelection::Selection sEmptyL8 = DvTrimSelection::Select(
				dmL2Only, 300.0, DvFidelity::GamutClass::Bt709, nullptr, nullptr);
			Assert::IsTrue(sEmptyL8.level == DvTrimSelection::Level::L2, L"Negative control: empty L8 selects L2");
			Assert::IsFalse(sEmptyL8.l8CoveredWorse);
			Assert::IsTrue(sEmptyL8.apply);

			// Negative control 2: explicit preferL2 = true (CMv2.9 via L254 dm_version_index < 2) selects Level::L2 even with L8 present.
			DvFidelity::FrameExtension extPreferL2{};
			extPreferL2.hasL254 = true;
			extPreferL2.l254DmVersionIndex = 0; // CMv2.9 -> PreferL2FromL254 == true
			DvFidelity::Switches swPreferL2{};
			swPreferL2.l254Level = true;
			const DvTrimSelection::Selection sForcedL2 = DvTrimSelection::Select(
				dmBoth, 300.0, DvFidelity::GamutClass::Bt709, &extPreferL2, &swPreferL2);
			Assert::IsTrue(sForcedL2.level == DvTrimSelection::Level::L2,
				L"Negative control: CMv2.9 L254 preferL2=true forces L2 even when L8 is present");
			Assert::IsFalse(sForcedL2.l8CoveredWorse);
			Assert::IsTrue(sForcedL2.apply);
		}

		TEST_METHOD(F57BrighteningTrimNeverPushesAnyChannelAbovePeakWhilePreservingHue)
		{
			// Brightening trim: high slope + positive offset + power < 1 + saturation boost + L8 midtone lift.
			DvTrimSelection::ExtParams brighten;
			brighten.base.slope = 1.25;
			brighten.base.offset = 0.05;
			brighten.base.power = 0.85;
			brighten.base.saturationGain = 1.20;
			brighten.midContrast = 0.25;
			brighten.clipTrim = 0.20;

			const double r709[2] = { 0.640, 0.330 }, g709[2] = { 0.300, 0.600 }, b709[2] = { 0.150, 0.060 }, d65[2] = { 0.3127, 0.3290 };
			const double r2020[2] = { 0.708, 0.292 }, g2020[2] = { 0.170, 0.797 }, b2020[2] = { 0.131, 0.046 };

			for (const bool pq : { false, true })
			{
				DolbyVisionTrims::Signal sig{};
				sig.pq = pq;
				sig.gamma = 2.4;
				sig.peakNits = pq ? 600.0 : 100.0;
				if (!pq) { sig.kr = 0.2126; sig.kg = 0.7152; sig.kb = 0.0722; }
				else     { sig.kr = 0.2627; sig.kg = 0.6780; sig.kb = 0.0593; }
				const DvDolbyStyle::IctcpSignal is = pq
					? DvDolbyStyle::MakeSignal(sig, r2020, g2020, b2020, d65)
					: DvDolbyStyle::MakeSignal(sig, r709, g709, b709, d65);

				// Saturated bright red & bright blue in-range pixels (every input channel <= peakNits, Y < peakNits).
				const double scale = sig.peakNits / 100.0;
				const double testColors[2][3] = {
					{ 95.0 * scale, 2.0 * scale, 2.0 * scale },
					{ 3.0 * scale, 3.0 * scale, 94.0 * scale }
				};

				for (int pIdx = 0; pIdx < 2; ++pIdx)
				{
					double inSig[3];
					for (int c = 0; c < 3; ++c)
						inSig[c] = DolbyVisionTrims::FromNits(testColors[pIdx][c], sig);
					const double yIn = sig.kr * testColors[pIdx][0] + sig.kg * testColors[pIdx][1] + sig.kb * testColors[pIdx][2];
					double cIn[3] = { testColors[pIdx][0] - yIn, testColors[pIdx][1] - yIn, testColors[pIdx][2] - yIn };
					double hxIn = 0.0, hyIn = 0.0, degIn = 0.0;
					Assert::IsTrue(DvTrimSelection::HueOf(cIn, hxIn, hyIn, degIn));

					// 1. L2 path: negative control (peakChannelGuard=false) overshoots > 1.5*peak; post-fix stays <= peak with exact hue.
					{
						double preFix[3] = { inSig[0], inSig[1], inSig[2] };
						DolbyVisionTrims::ApplyPixel(preFix, brighten.base, sig, true, false);
						double preMax = 0.0;
						for (int c = 0; c < 3; ++c)
							preMax = (std::max)(preMax, DolbyVisionTrims::ToNits(preFix[c], sig));
						Assert::IsTrue(preMax > 1.5 * sig.peakNits,
							L"F57 negative control (L2): unguarded brightening trim must overshoot single channel > 1.5x peak");

						double postFix[3] = { inSig[0], inSig[1], inSig[2] };
						DolbyVisionTrims::ApplyPixel(postFix, brighten.base, sig);
						double outNits[3];
						for (int c = 0; c < 3; ++c)
						{
							outNits[c] = DolbyVisionTrims::ToNits(postFix[c], sig);
							Assert::IsTrue(outNits[c] <= sig.peakNits + 1e-9,
								L"F57 (L2): brightening trim must never push any channel above display peak");
							Assert::IsTrue(outNits[c] >= -1e-9, L"F57 (L2): channels remain >= black");
						}
						const double yOut = sig.kr * outNits[0] + sig.kg * outNits[1] + sig.kb * outNits[2];
						Assert::IsTrue(yOut > yIn, L"F57 (L2): brightening trim still lifts luminance");
						double cOut[3] = { outNits[0] - yOut, outNits[1] - yOut, outNits[2] - yOut };
						double hxOut = 0.0, hyOut = 0.0, degOut = 0.0;
						Assert::IsTrue(DvTrimSelection::HueOf(cOut, hxOut, hyOut, degOut));
						double hueDiff = std::fabs(degOut - degIn);
						if (hueDiff > 180.0) hueDiff = 360.0 - hueDiff;
						Assert::IsTrue(hueDiff < 1e-4, L"F57 (L2): peak-channel guard must preserve exact hue angle");
					}

					// 2. L8 path (with midContrast + clipTrim): same red-green + hue proof.
					{
						double preFix[3] = { inSig[0], inSig[1], inSig[2] };
						DvTrimSelection::ApplyPixel(preFix, brighten, sig, true, false);
						double preMax = 0.0;
						for (int c = 0; c < 3; ++c)
							preMax = (std::max)(preMax, DolbyVisionTrims::ToNits(preFix[c], sig));
						Assert::IsTrue(preMax > 1.5 * sig.peakNits,
							L"F57 negative control (L8): unguarded brightening trim must overshoot single channel > 1.5x peak");

						double postFix[3] = { inSig[0], inSig[1], inSig[2] };
						DvTrimSelection::ApplyPixel(postFix, brighten, sig);
						double outNits[3];
						for (int c = 0; c < 3; ++c)
						{
							outNits[c] = DolbyVisionTrims::ToNits(postFix[c], sig);
							Assert::IsTrue(outNits[c] <= sig.peakNits + 1e-9,
								L"F57 (L8): brightening trim must never push any channel above display peak");
							Assert::IsTrue(outNits[c] >= -1e-9);
						}
						const double yOut = sig.kr * outNits[0] + sig.kg * outNits[1] + sig.kb * outNits[2];
						double cOut[3] = { outNits[0] - yOut, outNits[1] - yOut, outNits[2] - yOut };
						double hxOut = 0.0, hyOut = 0.0, degOut = 0.0;
						Assert::IsTrue(DvTrimSelection::HueOf(cOut, hxOut, hyOut, degOut));
						double hueDiff = std::fabs(degOut - degIn);
						if (hueDiff > 180.0) hueDiff = 360.0 - hueDiff;
						Assert::IsTrue(hueDiff < 1e-4, L"F57 (L8): peak-channel guard must preserve exact hue angle");
					}

					// 3. ICtCp path: unguarded overshoots > peak; post-fix bisects chroma cleanly so every channel <= peak.
					{
						double preFix[3] = { inSig[0], inSig[1], inSig[2] };
						DvDolbyStyle::ApplyPixelIctcp(preFix, brighten, is, nullptr, false, true, false);
						double preMax = 0.0;
						for (int c = 0; c < 3; ++c)
							preMax = (std::max)(preMax, DolbyVisionTrims::ToNits(preFix[c], sig));
						Assert::IsTrue(preMax > 1.2 * sig.peakNits,
							L"F57 negative control (ICtCp): unguarded brightening trim must overshoot display peak");

						double postFix[3] = { inSig[0], inSig[1], inSig[2] };
						DvDolbyStyle::ApplyPixelIctcp(postFix, brighten, is);
						double outNits[3];
						for (int c = 0; c < 3; ++c)
						{
							outNits[c] = DolbyVisionTrims::ToNits(postFix[c], sig);
							Assert::IsTrue(outNits[c] <= sig.peakNits + 1e-9,
								L"F57 (ICtCp): brightening trim must never push any channel above display peak");
							Assert::IsTrue(outNits[c] >= -1e-9);
						}
						const double yOut = sig.kr * outNits[0] + sig.kg * outNits[1] + sig.kb * outNits[2];
						Assert::IsTrue(yOut > yIn, L"F57 (ICtCp): brightening trim still lifts luminance");
						// Verify perceptual ICtCp hue angle is preserved identically between unguarded and peak-guarded ICtCp.
						double unguardedIctcp[3] = { 0.0, 0.0, 0.0 }, guardedIctcp[3] = { 0.0, 0.0, 0.0 };
						double preNits[3] = { DolbyVisionTrims::ToNits(preFix[0], sig), DolbyVisionTrims::ToNits(preFix[1], sig), DolbyVisionTrims::ToNits(preFix[2], sig) };
						DvDolbyStyle::ToIctcp(preNits, is.toLms, unguardedIctcp);
						DvDolbyStyle::ToIctcp(outNits, is.toLms, guardedIctcp);
						const double aPre = std::atan2(unguardedIctcp[2], unguardedIctcp[1]);
						const double aPost = std::atan2(guardedIctcp[2], guardedIctcp[1]);
						double ictcpHueDiffDeg = std::fabs((aPost - aPre) * (180.0 / 3.14159265358979323846));
						if (ictcpHueDiffDeg > 180.0) ictcpHueDiffDeg = 360.0 - ictcpHueDiffDeg;
						Assert::IsTrue(ictcpHueDiffDeg < 0.5, L"F57 (ICtCp): radial chroma pullback preserves exact ICtCp hue angle");
					}
				}

				// WTW disjoint control: input above white (t > 1.0) still passes above display peak.
				double wtw[3];
				for (int c = 0; c < 3; ++c)
					wtw[c] = DolbyVisionTrims::FromNits(1.15 * sig.peakNits, sig);
				DolbyVisionTrims::ApplyPixel(wtw, brighten.base, sig);
				Assert::IsTrue(DolbyVisionTrims::ToNits(wtw[0], sig) > 1.10 * sig.peakNits,
					L"F57: peak-channel guard must stay disjoint from WTW (t > 1.0)");
			}
		}
	};
}
