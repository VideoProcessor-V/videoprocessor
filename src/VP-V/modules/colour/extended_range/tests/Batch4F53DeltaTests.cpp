// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// New standalone test file — register in VideoProcessor-Test.vcxproj.items.props (NOT a Bill file).
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/colour/extended_range/ExtendedRange.h>
#include <VP-V/modules/colour/extended_range/ExtendedRangeStage.h>
#include <cmath>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VpvBatch4DeltaTests
{
	namespace
	{
		pl_color_space MakeSpace(enum pl_color_primaries prim, enum pl_color_transfer trc)
		{
			pl_color_space cs{};
			cs.primaries = prim;
			cs.transfer = trc;
			return cs;
		}
	}

	TEST_CLASS(Batch4F53DeltaTests)
	{
	public:
		TEST_METHOD(AllThreeCasesWhiteRampHasNoKinkAndCases2And3Wired)
		{
			const pl_color_space hdrPq = MakeSpace(PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
			const pl_color_space sdrOut = MakeSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24);

			// Negative control 1: default Settings (hdrToSdr=false) preserves legacy Reason::HdrSource.
			{
				const ExtendedRange::Settings legacy{};
				const ExtendedRange::Decision dLegacy = ExtendedRange::Decide(true, legacy, hdrPq, sdrOut, nullptr, PL_LUT_UNKNOWN);
				Assert::IsFalse(dLegacy.Active(), L"Negative control: default hdrToSdr=false keeps HDR->SDR off");
				Assert::IsTrue(dLegacy.reason == ExtendedRange::Reason::HdrSource);
			}

			// Case 1: HDR->SDR YCbCrLimited activates carry+restore without relabelling HDR source transfer.
			{
				ExtendedRange::Settings s1{};
				s1.hdrToSdr = true;
				s1.hdrRemainderSpace = ExtendedRange::HdrRemainderSpace::YCbCrLimited;
				const ExtendedRange::Decision d1 = ExtendedRange::Decide(true, s1, hdrPq, sdrOut, nullptr, PL_LUT_UNKNOWN);
				Assert::IsTrue(d1.Active() && d1.hdrToSdr && d1.hdrRemainderPreserved, L"F53 Case 1 must activate");
				Assert::IsTrue(d1.hdrRemainderSpace == ExtendedRange::HdrRemainderSpace::YCbCrLimited);

				ExtendedRange::Hooks hooks;
				pl_color_space src = hdrPq;
				std::vector<const pl_hook*> list;
				ExtendedRange::Prepare(d1, hooks, src, sdrOut, list);
				Assert::IsTrue(src.transfer == PL_COLOR_TRC_PQ, L"F53: HDR->SDR must keep HDR source transfer for libplacebo tone mapping");
				Assert::AreEqual(size_t(2), list.size(), L"F53 Case 1 attaches Restore + Carry hooks");
				Assert::IsTrue(list.back() == hooks.Carry() && hooks.Carry()->stages == PL_HOOK_RGB);
				Assert::AreEqual(-0.05, ExtendedRange::RestoreHdrRemainderSample(-0.05, d1.hdrRemainderSpace, false), 1e-12);
				Assert::AreEqual(1.08, ExtendedRange::RestoreHdrRemainderSample(1.08, d1.hdrRemainderSpace, false), 1e-12);
			}

			// Case 2: HDR->SDR RgbFullRange — integer reports float-only status & stays off; float activates carry+restore.
			{
				ExtendedRangeStage::Stage stage;
				ExtendedRangeStage::Frame intFrame{};
				intFrame.preserve = true;
				intFrame.moreCases = true;
				intFrame.hdrToSdr = true;
				intFrame.hdrRemainderSpace = ExtendedRange::HdrRemainderSpace::RgbFullRange;
				intFrame.hdrSourceIsFloat = false;
				pl_color_space src = hdrPq;
				std::vector<const pl_hook*> hooks;
				Assert::IsFalse(stage.Prepare(intFrame, src, sdrOut, hooks), L"F53 Case 2 integer RGB must not relabel");
				Assert::IsFalse(stage.LastDecision().Active(), L"F53 Case 2 integer full-range RGB has nothing outside [0,1]");
				Assert::IsTrue(stage.LastDecision().hdrRgbFloatOnly);
				Assert::IsTrue(ExtendedRange::Describe(stage.LastDecision()).find("float input only") != std::string::npos);
				Assert::IsTrue(stage.StatusShown(nullptr).find("float input only") != std::string::npos,
					L"F53 Case 2: stage status line must explicitly note float input only");
				Assert::AreEqual(1.0, ExtendedRange::RestoreHdrRemainderSample(1.08, ExtendedRange::HdrRemainderSpace::RgbFullRange, false), 1e-12,
					L"F53 Case 2 negative control: integer full-range RGB cannot hold > 1");

				// Float full-range RGB activates and preserves both BTB & WTW.
				ExtendedRangeStage::Frame floatFrame = intFrame;
				floatFrame.hdrSourceIsFloat = true;
				hooks.clear();
				stage.Prepare(floatFrame, src, sdrOut, hooks);
				Assert::IsTrue(stage.LastDecision().Active() && stage.LastDecision().hdrRemainderPreserved,
					L"F53 Case 2 float full-range RGB must activate carry+restore");
				Assert::AreEqual(size_t(2), hooks.size());
				Assert::AreEqual(1.08, ExtendedRange::RestoreHdrRemainderSample(1.08, ExtendedRange::HdrRemainderSpace::RgbFullRange, true), 1e-12);
			}

			// Case 3: DV->SDR DvPostReshape — PL_HOOK_RGB strictly after reshaping, non-negative PQ, WTW preserved.
			{
				ExtendedRange::Settings s3{};
				s3.hdrToSdr = true;
				s3.hdrRemainderSpace = ExtendedRange::HdrRemainderSpace::DvPostReshape;
				const ExtendedRange::Decision d3 = ExtendedRange::Decide(true, s3, hdrPq, sdrOut, nullptr, PL_LUT_UNKNOWN);
				Assert::IsTrue(d3.Active() && d3.hdrToSdr && d3.hdrRemainderPreserved);
				Assert::IsTrue(std::string(d3.dvPostReshapeHookPoint).find("PL_HOOK_RGB") != std::string::npos);
				Assert::IsTrue(ExtendedRange::Describe(d3).find("PL_HOOK_RGB") != std::string::npos);
				Assert::IsTrue(std::string(ExtendedRange::CarryBody()).find("er_no_neg_btb") != std::string::npos,
					L"F53 Case 3: GPU carry shader must enforce non-negative PQ floor for DvPostReshape");
				Assert::AreEqual(0.0, ExtendedRange::RestoreHdrRemainderSample(-0.05, d3.hdrRemainderSpace, true), 1e-12,
					L"F53 Case 3: PQ cannot represent negative light");
				Assert::AreEqual(1.08, ExtendedRange::RestoreHdrRemainderSample(1.08, d3.hdrRemainderSpace, true), 1e-12,
					L"F53 Case 3: WTW remainder above 1.0 restores cleanly");
			}

			// All 3 active spaces: white ramp [0.90 .. 1.10] via production RestoreHdrRemainderSample has zero kink;
			// negative control: naive clamped ramp exhibits a kink > 0.0005 at v = 1.0.
			const ExtendedRange::HdrRemainderSpace activeSpaces[3] = {
				ExtendedRange::HdrRemainderSpace::YCbCrLimited,
				ExtendedRange::HdrRemainderSpace::RgbFullRange,
				ExtendedRange::HdrRemainderSpace::DvPostReshape
			};
			for (int sIdx = 0; sIdx < 3; ++sIdx)
			{
				const int n = 201;
				double prevRestored = 0.0, prevDiff = 0.0;
				double prevClipped = 0.90, prevClippedDiff = 0.0, maxNaiveKink = 0.0;
				for (int i = 0; i < n; ++i)
				{
					const double v = 0.90 + 0.001 * i;
					const double restored = ExtendedRange::RestoreHdrRemainderSample(v, activeSpaces[sIdx], true);
					const double clipped = (v < 0.0) ? 0.0 : ((v > 1.0) ? 1.0 : v);
					if (i > 0)
					{
						const double diff = restored - prevRestored;
						const double clippedDiff = clipped - prevClipped;
						if (i > 1)
						{
							Assert::IsTrue(std::fabs(diff - prevDiff) < 1e-12, L"F53: white ramp must have zero kink");
							const double kink = std::fabs(clippedDiff - prevClippedDiff);
							if (kink > maxNaiveKink)
								maxNaiveKink = kink;
						}
						prevDiff = diff;
						prevClippedDiff = clippedDiff;
					}
					prevRestored = restored;
					prevClipped = clipped;
				}
				Assert::IsTrue(maxNaiveKink > 0.0005, L"Negative control: naive clipped ramp must kink at white");
			}
		}
	};
}
