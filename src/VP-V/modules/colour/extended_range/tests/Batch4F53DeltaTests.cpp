// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// New standalone test file — register in VideoProcessor-Test.vcxproj.items.props (NOT a Bill file).
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/colour/extended_range/ExtendedRange.h>
#include <VP-V/modules/colour/extended_range/ExtendedRangeStage.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <cmath>
#include <cstdio>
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
				Assert::IsTrue(d1.LateRestore() && !d1.ScaledRestore(),
					L"F53: HDR->SDR without LUT must restore at PL_HOOK_PRE_OUTPUT after tone mapping");
				Assert::AreEqual(size_t(2), list.size(), L"F53 Case 1 attaches LateRestore + Carry hooks");
				Assert::IsTrue(list.front() == hooks.LateRestore() && hooks.LateRestore()->stages == PL_HOOK_PRE_OUTPUT);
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
					L"F53 Case 3: CPU RestoreHdrRemainderSample helper stays linear above 1.0 (note: upstream DV PQ clamp in 31f498ec caps live shader output to [0, 1])");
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

		// F53 real GPU ramp picture test (AUDIT-3-8-R2-C §E):
		// HDR10 -> SDR (YCbCrLimited) and Dolby Vision -> SDR (DvPostReshape) rendered through
		// ExtendedRangeStage + real libplacebo pl_render_image on WARP (rgba16f source + target).
		// HDR10 half verifies BTB (< 0) and WTW (> 1) survive tone mapping when active (preserve=false clips to [0, 1]).
		// Dolby Vision half (AUDIT-3-8-R3-B §2a: upstream commit 31f498ec clamps PQ to [0, 1] before EOTF):
		// switch on and off match within one 10-bit code, output never exceeds 1.0 and never falls as input rises,
		// and input 1.0 (tunnel code 4095) gives the display peak (plus tunnel code 0 -> black).
		BEGIN_TEST_METHOD_ATTRIBUTE(Hdr10AndDvToSdrRampPreservesBtbAndWtwThroughToneMapping)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Hdr10AndDvToSdrRampPreservesBtbAndWtwThroughToneMapping)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"F53 ramp: could not create libplacebo WARP device");
			pl_gpu gpu = fixture.Gpu();
			pl_log log = fixture.Log();
			pl_renderer rr = pl_renderer_create(log, gpu);
			Assert::IsNotNull(rr, L"F53 ramp: pl_renderer_create failed");
			struct RendererGuard { pl_renderer r; ~RendererGuard() { if (r) pl_renderer_destroy(&r); } } rg{ rr };

			const pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 16, 32,
				static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE));
			Assert::IsNotNull(fmt, L"F53 ramp: float RGBA format unavailable");

			constexpr int kW = 64;
			constexpr int kH = 4;
			std::vector<float> srcPx(static_cast<size_t>(kW) * kH * 4u, 1.0f);
			std::vector<float> dvSrcPx(static_cast<size_t>(kW) * kH * 4u, 1.0f);
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW; ++x)
				{
					// Ramp spanning BTB (-0.08) -> active [0..1] -> WTW (+1.12); neutral chroma 0.5 for YCbCr,
					// equal channels (v, v, v) for identity-matrix Dolby Vision metadata.
					const float v = -0.08f + (1.20f * static_cast<float>(x)) / static_cast<float>(kW - 1);
					const size_t i = (static_cast<size_t>(y) * kW + x) * 4u;
					srcPx[i + 0u] = v;
					srcPx[i + 1u] = 0.5f;
					srcPx[i + 2u] = 0.5f;
					srcPx[i + 3u] = 1.0f;
					dvSrcPx[i + 0u] = v;
					dvSrcPx[i + 1u] = v;
					dvSrcPx[i + 2u] = v;
					dvSrcPx[i + 3u] = 1.0f;
				}
			pl_tex_params srcTp{};
			srcTp.w = kW;
			srcTp.h = kH;
			srcTp.format = fmt;
			srcTp.sampleable = true;
			srcTp.host_writable = true;
			pl_tex srcTex = pl_tex_create(gpu, &srcTp);
			Assert::IsNotNull(srcTex, L"F53 ramp: create source tex");
			struct TexGuard { pl_gpu g; pl_tex t; ~TexGuard() { if (t) pl_tex_destroy(g, &t); } } sg{ gpu, srcTex };
			pl_tex_transfer_params ul{};
			ul.tex = srcTex;
			ul.ptr = srcPx.data();
			Assert::IsTrue(pl_tex_upload(gpu, &ul), L"F53 ramp: upload source ramp");

			pl_tex dvSrcTex = pl_tex_create(gpu, &srcTp);
			Assert::IsNotNull(dvSrcTex, L"F53 ramp: create DV source tex");
			TexGuard dvSg{ gpu, dvSrcTex };
			pl_tex_transfer_params dvUl{};
			dvUl.tex = dvSrcTex;
			dvUl.ptr = dvSrcPx.data();
			Assert::IsTrue(pl_tex_upload(gpu, &dvUl), L"F53 ramp: upload DV source ramp");

			pl_dovi_metadata dvMeta{};
			dvMeta.nonlinear = pl_matrix3x3_identity;
			dvMeta.linear = pl_matrix3x3_identity;

			pl_tex_params dstTp{};
			dstTp.w = kW;
			dstTp.h = kH;
			dstTp.format = fmt;
			dstTp.renderable = true;
			dstTp.host_readable = true;
			dstTp.sampleable = true;
			pl_tex dstTex = pl_tex_create(gpu, &dstTp);
			Assert::IsNotNull(dstTex, L"F53 ramp: create target tex");
			TexGuard dg{ gpu, dstTex };

			auto renderCase = [&](enum pl_color_system sys, enum pl_color_levels levels, bool preserve,
				pl_tex inputTex, const pl_dovi_metadata* dovi, bool float32NoDither = true) -> std::vector<float>
			{
				pl_frame img{};
				img.num_planes = 1;
				img.planes[0].texture = inputTex;
				img.planes[0].components = 3;
				img.planes[0].component_mapping[0] = 0;
				img.planes[0].component_mapping[1] = 1;
				img.planes[0].component_mapping[2] = 2;
				img.color = MakeSpace(PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
				img.repr.sys = sys;
				img.repr.levels = levels;
				img.repr.dovi = dovi;
				img.repr.bits.color_depth = 16;
				img.repr.bits.sample_depth = 16;

				pl_frame target{};
				target.num_planes = 1;
				target.planes[0].texture = dstTex;
				target.planes[0].components = 3;
				target.planes[0].component_mapping[0] = 0;
				target.planes[0].component_mapping[1] = 1;
				target.planes[0].component_mapping[2] = 2;
				target.color = MakeSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24);
				target.repr.sys = PL_COLOR_SYSTEM_RGB;
				target.repr.levels = PL_COLOR_LEVELS_FULL;
				target.repr.bits.color_depth = 16;
				target.repr.bits.sample_depth = 16;

				const ExtendedRangeStage::Frame hf = ExtendedRangeStage::BuildHostFrame(
					preserve, true, false, false, false, img, target, true);
				ExtendedRangeStage::Stage stage;
				struct StageGuard { ExtendedRangeStage::Stage* s; ~StageGuard() { if (s) s->Release(); } } stageGuard{ &stage };
				std::vector<const pl_hook*> hooks;
				const bool relabelled = stage.Prepare(hf, img.color, target.color, hooks);
				Assert::IsFalse(relabelled, L"F53 ramp: HDR/DV->SDR must not relabel sourceColor");
				Assert::AreEqual(preserve, stage.LastDecision().Active(), L"F53 ramp: stage activation must match preserve switch");
				if (preserve)
					Assert::IsTrue(stage.LastDecision().LateRestore() && !stage.LastDecision().ScaledRestore(),
						L"F53 ramp: HDR/DV->SDR without LUT must run LateRestore at PL_HOOK_PRE_OUTPUT (not SCALED)");
				Assert::IsTrue(img.color.transfer == PL_COLOR_TRC_PQ, L"F53 ramp: HDR source transfer stays PQ for tone mapping");

				pl_render_params rparams = pl_render_default_params;
				if (float32NoDither)
				{
					rparams.dither_params = nullptr;
					rparams.error_diffusion = nullptr;
					rparams.peak_detect_params = nullptr;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
					rparams.fbo_float32 = true;
#endif
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
					rparams.output_fbo_float32 = true;
#endif
				}
				rparams.hooks = hooks.empty() ? nullptr : hooks.data();
				rparams.num_hooks = static_cast<int>(hooks.size());
				pl_render_image(rr, &img, &target, &rparams);
				pl_gpu_finish(gpu);

				std::vector<float> out(static_cast<size_t>(kW) * kH * 4u, 0.0f);
				pl_tex_transfer_params dl{};
				dl.tex = dstTex;
				dl.ptr = out.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"F53 ramp: download target");
				return out;
			};

			// Case 1: HDR10 -> SDR (BT.2020 NC limited YCbCr) — preserve=true keeps BTB (< 0) and WTW (> 1).
			const std::vector<float> hdrOn = renderCase(PL_COLOR_SYSTEM_BT_2020_NC, PL_COLOR_LEVELS_LIMITED, true, srcTex, nullptr);
			const std::vector<float> hdrOff = renderCase(PL_COLOR_SYSTEM_BT_2020_NC, PL_COLOR_LEVELS_LIMITED, false, srcTex, nullptr);
			const float hdrOnBtb = hdrOn[0u];
			const float hdrOnWtw = hdrOn[static_cast<size_t>(kW - 1) * 4u];
			const float hdrOffBtb = hdrOff[0u];
			const float hdrOffWtw = hdrOff[static_cast<size_t>(kW - 1) * 4u];
			Assert::IsTrue(hdrOnBtb < -0.02f,
				(L"F53 HDR10->SDR ramp must preserve negative BTB through tone mapping, got " + std::to_wstring(hdrOnBtb)).c_str());
			Assert::IsTrue(hdrOnWtw > 1.02f,
				(L"F53 HDR10->SDR ramp must preserve WTW > 1.0 through tone mapping, got " + std::to_wstring(hdrOnWtw)).c_str());
			Assert::IsTrue(hdrOffBtb >= -1e-3f && hdrOffWtw <= 1.001f,
				L"F53 negative control: preserve=false must clip HDR10->SDR ramp to [0, 1]");

			// Should-Fix §3: also run the HDR10->SDR half with the OLD setup (default pl_render_default_params:
			// fp16 FBOs, default peak_detect_params and dither_params enabled).
			const std::vector<float> hdrOnOld = renderCase(PL_COLOR_SYSTEM_BT_2020_NC, PL_COLOR_LEVELS_LIMITED, true, srcTex, nullptr, false);
			const std::vector<float> hdrOffOld = renderCase(PL_COLOR_SYSTEM_BT_2020_NC, PL_COLOR_LEVELS_LIMITED, false, srcTex, nullptr, false);
			const float hdrOnOldBtb = hdrOnOld[0u];
			const float hdrOnOldWtw = hdrOnOld[static_cast<size_t>(kW - 1) * 4u];
			const float hdrOffOldBtb = hdrOffOld[0u];
			const float hdrOffOldWtw = hdrOffOld[static_cast<size_t>(kW - 1) * 4u];
			{
				char hdrMsg[256];
				std::snprintf(hdrMsg, sizeof(hdrMsg),
					"F53 HDR10->SDR: float32(on BTB=%.4f WTW=%.4f, off BTB=%.4f WTW=%.4f) oldDefault(on BTB=%.4f WTW=%.4f, off BTB=%.4f WTW=%.4f)\n",
					hdrOnBtb, hdrOnWtw, hdrOffBtb, hdrOffWtw,
					hdrOnOldBtb, hdrOnOldWtw, hdrOffOldBtb, hdrOffOldWtw);
				Logger::WriteMessage(hdrMsg);
			}
			Assert::IsTrue(hdrOnOldBtb < -0.02f,
				(L"F53 HDR10->SDR (old setup): must preserve negative BTB through tone mapping, got " + std::to_wstring(hdrOnOldBtb)).c_str());
			Assert::IsTrue(hdrOnOldWtw > 1.02f,
				(L"F53 HDR10->SDR (old setup): must preserve WTW > 1.0 through tone mapping, got " + std::to_wstring(hdrOnOldWtw)).c_str());
			Assert::IsTrue(hdrOffOldBtb >= -1e-3f && hdrOffOldWtw <= 1.001f,
				L"F53 negative control (old setup): preserve=false must clip HDR10->SDR ramp to [0, 1]");

			// Case 2: Dolby Vision -> SDR (AUDIT-3-8-R3-B §2a exact grant; upstream commit 31f498ec clamps PQ to [0, 1]):
			// switch on and switch off give the same picture within one 10-bit code; the output never exceeds 1.0 and
			// never falls as the input rises; input 1.0 gives the display peak. Also check real tunnel codes 0 and 4095.
			const std::vector<float> dvOn = renderCase(PL_COLOR_SYSTEM_DOLBYVISION, PL_COLOR_LEVELS_FULL, true, dvSrcTex, &dvMeta);
			const std::vector<float> dvOff = renderCase(PL_COLOR_SYSTEM_DOLBYVISION, PL_COLOR_LEVELS_FULL, false, dvSrcTex, &dvMeta);
			const float kOneCode10 = 1.0f / 1023.0f;
			float dvMaxDiff = 0.0f;
			float dvMaxOut = dvOn[0u];
			float dvMinOut = dvOn[0u];
			float dvMaxDrop = 0.0f;
			for (int y = 0; y < kH; ++y)
			{
				for (int x = 0; x < kW; ++x)
				{
					const size_t i = (static_cast<size_t>(y) * kW + x) * 4u;
					for (int c = 0; c < 3; ++c)
					{
						const float onV = dvOn[i + static_cast<size_t>(c)];
						const float offV = dvOff[i + static_cast<size_t>(c)];
						dvMaxDiff = (std::max)(dvMaxDiff, std::fabs(onV - offV));
						dvMaxOut = (std::max)(dvMaxOut, onV);
						dvMinOut = (std::min)(dvMinOut, onV);
						if (x > 0)
						{
							const float prevV = dvOn[(static_cast<size_t>(y) * kW + (x - 1)) * 4u + static_cast<size_t>(c)];
							dvMaxDrop = (std::max)(dvMaxDrop, prevV - onV);
						}
					}
				}
			}
			// Exact 12-bit tunnel codes 0 (0/4095 -> 0.0) and 4095 (4095/4095 -> 1.0).
			std::vector<float> dvTunnelPx(static_cast<size_t>(kW) * kH * 4u, 1.0f);
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW; ++x)
				{
					const float codeV = (x < kW / 2) ? (0.0f / 4095.0f) : (4095.0f / 4095.0f);
					const size_t i = (static_cast<size_t>(y) * kW + x) * 4u;
					dvTunnelPx[i + 0u] = codeV;
					dvTunnelPx[i + 1u] = codeV;
					dvTunnelPx[i + 2u] = codeV;
					dvTunnelPx[i + 3u] = 1.0f;
				}
			pl_tex dvTunnelTex = pl_tex_create(gpu, &srcTp);
			Assert::IsNotNull(dvTunnelTex, L"F53 ramp: create DV tunnel code tex");
			TexGuard dvTg{ gpu, dvTunnelTex };
			pl_tex_transfer_params tUl{};
			tUl.tex = dvTunnelTex;
			tUl.ptr = dvTunnelPx.data();
			Assert::IsTrue(pl_tex_upload(gpu, &tUl), L"F53 ramp: upload DV tunnel codes 0 and 4095");
			const std::vector<float> dvTunOn = renderCase(PL_COLOR_SYSTEM_DOLBYVISION, PL_COLOR_LEVELS_FULL, true, dvTunnelTex, &dvMeta);
			const std::vector<float> dvTunOff = renderCase(PL_COLOR_SYSTEM_DOLBYVISION, PL_COLOR_LEVELS_FULL, false, dvTunnelTex, &dvMeta);
			const float code0On = dvTunOn[0u];
			const float code0Off = dvTunOff[0u];
			const float code4095On = dvTunOn[static_cast<size_t>(kW - 1) * 4u];
			const float code4095Off = dvTunOff[static_cast<size_t>(kW - 1) * 4u];
			dvMaxDiff = (std::max)(dvMaxDiff, std::fabs(code0On - code0Off));
			dvMaxDiff = (std::max)(dvMaxDiff, std::fabs(code4095On - code4095Off));
			{
				char msg[256];
				std::snprintf(msg, sizeof(msg),
					"F53 DV->SDR: maxDiff=%.6f (limit %.6f), min=%.6f, max=%.6f, maxDrop=%.6f, code0=%.6f, code4095=%.6f\n",
					dvMaxDiff, kOneCode10, dvMinOut, dvMaxOut, dvMaxDrop, code0On, code4095On);
				Logger::WriteMessage(msg);
			}
			Assert::IsTrue(dvMaxDiff <= kOneCode10,
				(L"F53 DV->SDR: switch on and off must match within one 10-bit code, maxDiff=" + std::to_wstring(dvMaxDiff)).c_str());
			Assert::IsTrue(dvMaxOut <= 1.0f + 1e-3f && code4095On <= 1.0f + 1e-3f,
				(L"F53 DV->SDR: output must never exceed 1.0, max=" + std::to_wstring(dvMaxOut)).c_str());
			Assert::IsTrue(dvMaxDrop <= 1e-4f,
				(L"F53 DV->SDR: output must never fall as input rises, maxDrop=" + std::to_wstring(dvMaxDrop)).c_str());
			Assert::IsTrue(std::fabs(code4095On - 1.0f) <= 2e-3f,
				(L"F53 DV->SDR: input 1.0 (tunnel code 4095) must give the display peak, got " + std::to_wstring(code4095On)).c_str());
			Assert::IsTrue(dvMinOut >= -1e-3f,
				(L"F53 DV->SDR: output must never fall below black, min=" + std::to_wstring(dvMinOut)).c_str());
			Assert::IsTrue(code0On >= -1e-3f && code0On <= 1e-3f,
				(L"F53 DV->SDR: input 0.0 (tunnel code 0) must stay at black, got " + std::to_wstring(code0On)).c_str());
		}
	};
}
