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

		TEST_METHOD(HostFrameBuilderWiresLiveHdrToSdrSourcesAndRespectsOffControls)
		{
			const pl_color_space hdrPq = MakeSpace(PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
			const pl_color_space sdrOut = MakeSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24);
			pl_frame sdrTarget{};
			sdrTarget.color = sdrOut;

			pl_fmt_t unormFmt{};
			unormFmt.type = PL_FMT_UNORM;
			pl_fmt_t floatFmt{};
			floatFmt.type = PL_FMT_FLOAT;
			pl_tex_t unormTex{};
			unormTex.params.format = &unormFmt;
			pl_tex_t floatTex{};
			floatTex.params.format = &floatFmt;

			// 1. Live HDR PQ limited YCbCr source -> SDR target via host ExtendedRangeStage::BuildHostFrame.
			{
				pl_frame yuvSrc{};
				yuvSrc.color = hdrPq;
				yuvSrc.repr.sys = PL_COLOR_SYSTEM_BT_2020_NC;
				yuvSrc.repr.levels = PL_COLOR_LEVELS_LIMITED;
				yuvSrc.num_planes = 2;
				yuvSrc.planes[0].texture = &unormTex;
				yuvSrc.planes[1].texture = &unormTex;

				const ExtendedRangeStage::Frame hf = ExtendedRangeStage::BuildHostFrame(
					true, true, false, false, false, yuvSrc, sdrTarget, true);
				Assert::IsTrue(hf.hdrToSdr, L"Host builder must set hdrToSdr for HDR YCbCr->SDR");
				Assert::IsTrue(hf.hdrRemainderSpace == ExtendedRange::HdrRemainderSpace::YCbCrLimited);
				Assert::IsFalse(hf.hdrSourceIsFloat);

				ExtendedRangeStage::Stage stage;
				pl_color_space srcColor = yuvSrc.color;
				std::vector<const pl_hook*> hooks;
				Assert::IsFalse(stage.Prepare(hf, srcColor, sdrTarget.color, hooks),
					L"F53 HDR->SDR must not relabel source color");
				Assert::IsTrue(stage.LastDecision().Active() && stage.LastDecision().hdrToSdr &&
					stage.LastDecision().hdrRemainderPreserved, L"Host-built YCbCrLimited HDR->SDR must activate");
				Assert::AreEqual(size_t(2), hooks.size());
				Assert::IsTrue(srcColor.transfer == PL_COLOR_TRC_PQ);

				// Negative control: omitting host PopulateHdrToSdrFacts wiring (default hdrToSdr=false) fails to activate.
				ExtendedRangeStage::Frame unwired = hf;
				unwired.hdrToSdr = false;
				unwired.hdrRemainderSpace = ExtendedRange::HdrRemainderSpace::None;
				ExtendedRangeStage::Stage unwiredStage;
				std::vector<const pl_hook*> unwiredHooks;
				pl_color_space unwiredColor = yuvSrc.color;
				unwiredStage.Prepare(unwired, unwiredColor, sdrTarget.color, unwiredHooks);
				Assert::IsFalse(unwiredStage.LastDecision().Active(),
					L"Negative control: removing host wiring drops back to Reason::HdrSource");
				Assert::IsTrue(unwiredStage.LastDecision().reason == ExtendedRange::Reason::HdrSource);
			}

			// 2. Live HDR PQ full-range RGB source: integer reports float-only; float activates carry+restore.
			{
				pl_frame rgbInt{};
				rgbInt.color = hdrPq;
				rgbInt.repr.sys = PL_COLOR_SYSTEM_RGB;
				rgbInt.repr.levels = PL_COLOR_LEVELS_FULL;
				rgbInt.num_planes = 1;
				rgbInt.planes[0].texture = &unormTex;

				const ExtendedRangeStage::Frame hfInt = ExtendedRangeStage::BuildHostFrame(
					true, true, false, false, false, rgbInt, sdrTarget, true);
				Assert::IsTrue(hfInt.hdrToSdr && hfInt.hdrRemainderSpace == ExtendedRange::HdrRemainderSpace::RgbFullRange);
				Assert::IsFalse(hfInt.hdrSourceIsFloat);
				ExtendedRangeStage::Stage stageInt;
				pl_color_space cInt = rgbInt.color;
				std::vector<const pl_hook*> hInt;
				stageInt.Prepare(hfInt, cInt, sdrTarget.color, hInt);
				Assert::IsFalse(stageInt.LastDecision().Active());
				Assert::IsTrue(stageInt.LastDecision().hdrRgbFloatOnly);
				Assert::IsTrue(stageInt.StatusShown(nullptr).find("float input only") != std::string::npos);

				pl_frame rgbFloat = rgbInt;
				rgbFloat.planes[0].texture = &floatTex;
				const ExtendedRangeStage::Frame hfFloat = ExtendedRangeStage::BuildHostFrame(
					true, true, false, false, false, rgbFloat, sdrTarget, true);
				Assert::IsTrue(hfFloat.hdrToSdr && hfFloat.hdrRemainderSpace == ExtendedRange::HdrRemainderSpace::RgbFullRange);
				Assert::IsTrue(hfFloat.hdrSourceIsFloat);
				ExtendedRangeStage::Stage stageFloat;
				pl_color_space cFloat = rgbFloat.color;
				std::vector<const pl_hook*> hFloat;
				stageFloat.Prepare(hfFloat, cFloat, sdrTarget.color, hFloat);
				Assert::IsTrue(stageFloat.LastDecision().Active() && stageFloat.LastDecision().hdrRemainderPreserved);
				Assert::AreEqual(size_t(2), hFloat.size());
			}

			// 3. Live Dolby Vision source -> SDR target activates DvPostReshape at PL_HOOK_RGB.
			{
				pl_frame dvSrc{};
				dvSrc.color = hdrPq;
				dvSrc.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
				dvSrc.repr.levels = PL_COLOR_LEVELS_FULL;
				dvSrc.num_planes = 1;
				dvSrc.planes[0].texture = &unormTex;

				const ExtendedRangeStage::Frame hfDv = ExtendedRangeStage::BuildHostFrame(
					true, true, false, false, false, dvSrc, sdrTarget, true);
				Assert::IsTrue(hfDv.hdrToSdr && hfDv.hdrRemainderSpace == ExtendedRange::HdrRemainderSpace::DvPostReshape);
				ExtendedRangeStage::Stage stageDv;
				pl_color_space cDv = dvSrc.color;
				std::vector<const pl_hook*> hDv;
				stageDv.Prepare(hfDv, cDv, sdrTarget.color, hDv);
				Assert::IsTrue(stageDv.LastDecision().Active() && stageDv.LastDecision().hdrRemainderPreserved);
				Assert::AreEqual(size_t(2), hDv.size());
				Assert::IsTrue(stageDv.LastDecision().sourceTransfer == PL_COLOR_TRC_PQ);
			}

			// 4. Negative controls: preserve=false or slotRuns=false stays completely off; SDR->SDR leaves hdrToSdr=false.
			{
				pl_frame yuvSrc{};
				yuvSrc.color = hdrPq;
				yuvSrc.repr.sys = PL_COLOR_SYSTEM_BT_2020_NC;
				yuvSrc.repr.levels = PL_COLOR_LEVELS_LIMITED;
				yuvSrc.num_planes = 2;
				yuvSrc.planes[0].texture = &unormTex;
				yuvSrc.planes[1].texture = &unormTex;

				const ExtendedRangeStage::Frame hfOff = ExtendedRangeStage::BuildHostFrame(
					false, true, false, false, false, yuvSrc, sdrTarget, true);
				ExtendedRangeStage::Stage stageOff;
				pl_color_space cOff = yuvSrc.color;
				std::vector<const pl_hook*> hOff;
				stageOff.Prepare(hfOff, cOff, sdrTarget.color, hOff);
				Assert::IsFalse(stageOff.LastDecision().Active());
				Assert::IsTrue(hOff.empty());

				pl_frame sdrSrc = yuvSrc;
				sdrSrc.color = sdrOut;
				const ExtendedRangeStage::Frame hfSdr = ExtendedRangeStage::BuildHostFrame(
					true, true, false, false, false, sdrSrc, sdrTarget, true);
				Assert::IsFalse(hfSdr.hdrToSdr);
				Assert::IsTrue(hfSdr.hdrRemainderSpace == ExtendedRange::HdrRemainderSpace::None);
			}
		}
	};
}
