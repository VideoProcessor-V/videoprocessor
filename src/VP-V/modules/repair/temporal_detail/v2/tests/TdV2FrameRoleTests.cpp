// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 - Stage TD-S2 tests (2026-11-23_TD-consolidated-plan.md s3.2): the TD-owned visibly labelled P16 block-grid
// stand-in (TdV2CodingGridStandIn): boundary step detection, exact-copy flags, non-finite fail-closed, hit counter. CPU only.
// FP3: the frame-role DETECTOR tests of this file moved with the detector to
// identity/tests/QualityPatternFrameRoleDetectorTests.cpp (quality_pattern owns the one copy).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/repair/temporal_detail/v2/TdV2FrameRole.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <random>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace TdV2FrameRoleNs
	{
		using namespace TdV2;
		using QualityPattern::FrameRole;
		using QualityPattern::PeakValley;

		TEST_CLASS(TdV2FrameRoleTests)
		{
		public:
			TEST_METHOD(P16StandInDetectsExactCopiesBoundaryStepsAndIncrementsStandInCounter)
			{
				const int w = 64, h = 64;
				const size_t n = static_cast<size_t>(w) * h;
				std::vector<double> smooth(n), blocky(n), copyOfBlocky(n);

				for (int y = 0; y < h; ++y)
				{
					for (int x = 0; x < w; ++x)
					{
						const size_t i = static_cast<size_t>(y) * w + x;
						// Smooth linear ramp: identical interior and boundary gradients -> zero excess step.
						smooth[i] = 200.0 + 1.0 * x + 1.0 * y;
						// Blocky 8x8 step quantization: flat inside each 8x8 tile, 12-code jump at every 8-px edge!
						blocky[i] = 200.0 + 12.0 * (x / 8) + 12.0 * (y / 8);
						copyOfBlocky[i] = blocky[i] + 0.1; // within 0.5-code rounding floor of 10-bit exact copy
					}
				}

				TdV2CodingGridStandIn p16;
				StandInRegistry reg;

				const auto sSmooth = p16.Measure(smooth.data(), nullptr, nullptr, w, h, 10, &reg);
				Assert::IsTrue(sSmooth.valid);
				Assert::AreEqual(4, sSmooth.cellsW);
				Assert::AreEqual(4, sSmooth.cellsH);
				Assert::AreEqual(0.0, sSmooth.stepMean, 1e-9, L"Smooth ramp has zero excess 8-px boundary step");
				Assert::AreEqual(1.0, sSmooth.pictureScore, 1e-9);

				const auto sBlocky = p16.Measure(blocky.data(), smooth.data(), nullptr, w, h, 10, &reg);
				Assert::IsTrue(sBlocky.valid);
				Assert::IsTrue(sBlocky.stepMean > 10.0, L"8x8 blocky picture must register strong boundary step");
				Assert::IsTrue(sBlocky.pictureScore < sSmooth.pictureScore, L"Blocky frame must score strictly below smooth frame");
				Assert::AreEqual(static_cast<uint16_t>(8), sBlocky.detectedPeriodX);
				Assert::AreEqual(static_cast<uint16_t>(8), sBlocky.detectedPeriodY);
				Assert::AreEqual(0.0, sBlocky.exactCopyFracPrev1, 1e-9);

				// Measure exact copy of N-1 and N-2.
				const auto sCopy = p16.Measure(copyOfBlocky.data(), blocky.data(), blocky.data(), w, h, 10, &reg);
				Assert::IsTrue(sCopy.valid);
				Assert::AreEqual(1.0, sCopy.exactCopyFracPrev1, 1e-9, L"All cells match N-1 within 0.5-code floor");
				Assert::AreEqual(1.0, sCopy.exactCopyFracPrev2, 1e-9, L"All cells match N-2 within 0.5-code floor");

				// Non-finite pixel in P16 stand-in must fail closed visibly.
				std::vector<double> nanPlane = smooth;
				nanPlane[123] = std::numeric_limits<double>::quiet_NaN();
				const auto sNan = p16.Measure(nanPlane.data(), smooth.data(), nullptr, w, h, 10, &reg);
				Assert::IsFalse(sNan.valid, L"P16 stand-in must fail closed on NaN pixel");
				Assert::IsTrue(reg.IsActive(StandInKind::NonFiniteClosure));

				// Verify P16 stand-in visibility & exact hit counter (4 Measure calls).
				Assert::IsTrue(reg.IsActive(StandInKind::P16BlockGrid));
				Assert::AreEqual(static_cast<uint64_t>(4), reg.HitCount(StandInKind::P16BlockGrid));
				Assert::IsTrue(reg.FormatStatusSummary().find("P16 grid: TD stand-in") != std::string::npos);
			}

			TEST_METHOD(P16StandInPureWhiteNoiseHasZeroFalseBlockingPeriod)
			{
				// Full-Diff MEDIUM-5 Adversarial Test:
				// Pure unblocked iid white Gaussian noise with sigma = 0.45 * depthScale puts E[|d|] = 0.5078 * depthScale
				// right at copyTol = 0.5 * depthScale. Under an asymmetric activity gate (bx > copyTol), left-tail
				// truncation biases meanBx/meanIx to ~1.14 and falsely triggers detectedPeriod = 8 on unblocked noise!
				// Verify TdV2CodingGridStandIn produces detectedPeriodX == 0 && detectedPeriodY == 0 at 10-bit & 12-bit,
				// while a genuine 8x8 blocked positive control on the exact same noise still detects period == 8.
				const int w = 128, h = 128;
				const size_t n = static_cast<size_t>(w) * h;
				const int depths[2] = { 10, 12 };
				const uint32_t seeds[2] = { 701u, 702u };

				TdV2CodingGridStandIn p16;
				StandInRegistry reg;

				for (int di = 0; di < 2; ++di)
				{
					const int bits = depths[di];
					const double depthScale = DepthScale(bits);
					const double copyTol = 0.5 * depthScale;
					const double sigma = 0.45 * depthScale;
					const double mid = 512.0 * depthScale;

					std::mt19937 rng(seeds[di]);
					std::normal_distribution<double> nd(0.0, sigma);
					std::vector<double> whiteNoise(n), blockedNoise(n);
					for (int y = 0; y < h; ++y)
					{
						for (int x = 0; x < w; ++x)
						{
							const size_t i = static_cast<size_t>(y) * w + x;
							const double g = nd(rng);
							whiteNoise[i] = mid + g;
							// Positive control: identical noise + genuine 8x8 block quantization steps (6 * depthScale).
							const double blockStep = 6.0 * depthScale * static_cast<double>(((x / 8) + (y / 8)) & 1);
							blockedNoise[i] = mid + g + blockStep;
						}
					}

					// Mandatory In-Test Negative Control (Rule 3): naive asymmetric gate (bx > copyTol) on EXACT SAME whiteNoise!
					double naiveBxSum = 0.0, naiveIxSum = 0.0;
					size_t naiveBxCnt = 0, naiveIxCnt = 0;
					for (int cy = 0; cy < h / 16; ++cy)
					{
						for (int cx = 0; cx < w / 16; ++cx)
						{
							double bSum = 0.0, iSum = 0.0;
							size_t bCnt = 0, iCnt = 0;
							for (int y = cy * 16; y < (cy + 1) * 16; ++y)
							{
								for (int x = cx * 16; x < (cx + 1) * 16; ++x)
								{
									if (x + 1 < w)
									{
										const double dx = std::fabs(whiteNoise[static_cast<size_t>(y) * w + x + 1]
										                          - whiteNoise[static_cast<size_t>(y) * w + x]);
										if ((x % 8) == 7) { bSum += dx; ++bCnt; }
										else              { iSum += dx; ++iCnt; }
									}
								}
							}
							if (bCnt > 0 && iCnt > 0 && (bSum / static_cast<double>(bCnt)) > copyTol)
							{
								naiveBxSum += bSum; naiveBxCnt += bCnt;
								naiveIxSum += iSum; naiveIxCnt += iCnt;
							}
						}
					}
					const double naiveRatio = (naiveBxSum / static_cast<double>(naiveBxCnt))
					                        / (naiveIxSum / static_cast<double>(naiveIxCnt));
					const double naiveMargin = kBlockingRatioSigma * std::sqrt(
						kHalfNormalCvSq * (1.0 / static_cast<double>(naiveBxCnt) + 1.0 / static_cast<double>(naiveIxCnt)));
					Assert::IsTrue(naiveRatio > 1.0 + naiveMargin,
						L"Negative control: asymmetric bx > copyTol gate MUST suffer left-tail bias > 1 + 3*sigma on sigma=0.45*depthScale white noise");

					// Protected symmetric-gated P16 stand-in MUST report ZERO false blocking period on pure white noise!
					const auto sNoise = p16.Measure(whiteNoise.data(), nullptr, nullptr, w, h, bits, &reg);
					Assert::IsTrue(sNoise.valid, L"P16 stand-in must return valid summary on pure white noise");
					Assert::AreEqual(static_cast<uint16_t>(0), sNoise.detectedPeriodX,
						L"Pure unblocked white noise (sigma=0.45*depthScale) MUST report detectedPeriodX == 0");
					Assert::AreEqual(static_cast<uint16_t>(0), sNoise.detectedPeriodY,
						L"Pure unblocked white noise (sigma=0.45*depthScale) MUST report detectedPeriodY == 0");

					// Positive control: genuine 8x8 blocked version of the exact same noise MUST still detect period == 8!
					const auto sBlocked = p16.Measure(blockedNoise.data(), nullptr, nullptr, w, h, bits, &reg);
					Assert::IsTrue(sBlocked.valid);
					Assert::AreEqual(static_cast<uint16_t>(8), sBlocked.detectedPeriodX,
						L"Genuine 8x8 blocked positive control MUST detect detectedPeriodX == 8");
					Assert::AreEqual(static_cast<uint16_t>(8), sBlocked.detectedPeriodY,
						L"Genuine 8x8 blocked positive control MUST detect detectedPeriodY == 8");
				}
			}
		};
	}
}
