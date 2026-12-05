// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CF-D job D red tests, RGB part (p3-audit\cf-d-spec.md "OQ1" = option 1 and "ADDENDUM 1", contract "Red D"; owner 11-29 OD:1126
// "(a) extend P11 to RGB/cropped, delete the private prepass, ceiling 0"; rule 16 one computation per shared unit, no silent
// fallbacks, BTB/WTW preserved). D3: an RGB frame is debanded on SHARED products: P11 / P12 from the source's luma-equivalent Y'
// (coefficients from the frame's colour metadata, never hard-coded), P10 / kBandMemo per RGB plane; no private pass anywhere.
//   R-D1  a colour RGB frame (lane off, production owners) is debanded in its banded region in every channel, with zero private
//         passes (DispatchPassCensus) and P11 / P12 computed ONCE for the frame with two readers (a second debander adds no compute
//         to P10 / P10c / kBandMemo / P11 / P12). Negative control: the same frame on a memo without the owners is the input, bit
//         for bit, with a reason (the "debanded" check can fail).
//   R-D2  a gray RGB frame (R = G = B) measured per channel against the test-side oracle of the 953515e85 private path
//         (GrainModel::DebandSplit, as R-A3), max / mean logged, bound = the deband threshold (derived: Lead 2 rule).
//   R-D3  a letterboxed colour RGB frame: bars byte-exact in every channel; codes below black / above white are carried (moved by at
//         most the threshold, still outside the nominal range). Controls: the picture really changed; a clip is caught.
//   R-D5  the P11 tensor of an RGB frame follows the frame's primaries: on a chroma edge that is luma-neutral in BT.709 the BT.2020
//         frame's tensor is large and the BT.709 frame's tiny (bounds derived from a neutral edge's tensor, which calibrates the
//         kernel, and a 1-code quantisation of Y'); negative control: on a neutral edge both are the same.
//   D-3   (R9) an untagged RGB frame shows its BT.709 luma weights and the untagged note on the visible VP deband Ctrl+I line
//         (RendererHost::PublishCustomShaderStatus); a tagged frame shows no untagged text, a YCbCr frame no RGB note.
// RED at the job A tip (claude/cfd-deb-blue): RGB planes PAUSE (returned unchanged: no main pass, no change, "RGB plane (P10/P10c/P11
// serve YCbCr planes)"), and the P11 owners decline RGB ("not a 16-bit limited-range YCbCr plane"). RED at 953515e85: the private
// passes run on RGB (census) and P11 declines RGB.
// Existing API only (compiles at 953515e85 and at the job A tip).
#include "pch.h"
#include <VP-V/tests/support/CropVariantE3bRig.h>
#include <VP-V/tests/support/LightLevelKernelRig.h>
#include <VP-V/tests/support/DispatchPassCensus.h>
#include <VP-V/tests/support/DebandRgbRebasedRig.h>
#include <VP-V/modules/input/source_analysis/regions/P11CropFill.h>
#include <VP-V/modules/input/source_analysis/regions/P12CropFill.h>
#include <VP-V/modules/control/skeleton/RendererHostHelpers.h>
#include <libplacebo/colorspace.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		namespace PC = VpvTestSupport;
		constexpr uint64_t kSeqD1 = 7101u, kSeqD2 = 7102u, kSeqD3 = 7103u, kSeqD4 = 7104u;

		// The products a debander plane reads, for the compute-once ledger.
		const VpSkeleton::ProductId kGrainProducts[] = { VpSkeleton::kP10GrainSplit, VpSkeleton::kP10cGrainSplitChroma, VpSkeleton::kBandMemo,
			VpSkeleton::kP11RegionBlockStats, VpSkeleton::kP12LightLevel };

		// The production owners of a lane-OFF memo (as R-A1): P10 + P10c, kBandMemo, kEdgeMap, P11 and P12. No lane source.
		void ServeOwners(Side& s)
		{
			s.ServeP10();
			Assert::IsTrue(s.p10.RegisterChroma(*s.memo, kW, kH) == Reg::Registered, L"P10c registered");
			s.ServeBandMemo();
			s.ServeEdgeMap();
			s.Register(VpSkeleton::kP11RegionBlockStats, R::kP11CropUnit, R::MakeP11CropOwnerFill());
			s.Register(VpSkeleton::kP12LightLevel, R::kP12CropUnit, R::MakeP12CropOwnerFill());
		}

		void OfferRgb(Side& s, uint64_t seq, const pl_frame& f)
		{
			Assert::IsTrue(Vpv::Capture::SourcePlanes::OfferFrame(&s.hostTag, seq, 0, f), L"P13 offer of the RGB frame");
		}

		pl_frame DebandD(World& w, VpDebander::Module& mod, const pl_frame& in, const VpDebander::Params& p)
		{
			pl_frame out{};
			Assert::IsTrue(mod.Apply(w.gpu, w.dispatch, in, p, out), ExtendedRangeGpuProbe::ToWide("debander: " + mod.LastError()).c_str());
			return out;
		}

		uint64_t Computed(Side& s, VpSkeleton::ProductId id) { return s.memo->CountersOf(id).Computed(); }

		// Luma-equivalent coefficients of R'G'B' for `prim`: the Y row of the primaries' RGB -> XYZ matrix (libplacebo; the frame's colour
		// metadata is the only input, as D3 asks of the producer).
		void LumaRow(pl_color_primaries prim, double c[3])
		{
			const pl_matrix3x3 m = pl_get_rgb2xyz_matrix(pl_raw_primaries_get(prim));
			for (int i = 0; i < 3; ++i)
				c[i] = m.m[1][i];
		}

		// A flat RGB picture with one vertical edge at x = kW / 2 (no grain, no bars): `left` codes for x < kW / 2, `right` after.
		RgbPic EdgePic(const int left[3], const int right[3])
		{
			RgbPic p;
			p.w = kW;
			p.h = kH;
			for (int ch = 0; ch < 3; ++ch)
			{
				p.c[size_t(ch)].assign(static_cast<size_t>(kW) * kH, 0);
				for (int y = 0; y < kH; ++y)
					for (int x = 0; x < kW; ++x)
						p.at(ch, x, y) = x < kW / 2 ? left[ch] : right[ch];
			}
			return p;
		}

		// Sum over the grid of the P11 tensor's jxx (re_s1.x) of the frame `seq`: the full-plane P11 key (no lane slot), served by the owner.
		double TensorJxxSum(World& w, Side& s, uint64_t seq)
		{
			const VpSkeleton::AcquireResult r = s.Get(VpSkeleton::kP11RegionBlockStats, seq, R::P11VariantFor(kW, kH));
			const R::P11CropProduct* p = R::P11CropOf(r);
			Assert::IsNotNull(p, ExtendedRangeGpuProbe::ToWide("the RGB frame's P11 is served: "
				+ s.memo->LastCause(VpSkeleton::kP11RegionBlockStats)).c_str());
			const pl_tex t = p->terms[R::kP11CropTensorTerm];
			Assert::IsTrue(t != nullptr && t->params.w == p->gw && t->params.h == p->gh, L"the tensor term is the product's grid");
			const std::vector<uint8_t> bytes = RawBytes(w.gpu, t);
			Assert::AreEqual(static_cast<size_t>(p->gw) * p->gh * 16u, bytes.size(), L"re_s1 is rgba32f");
			std::vector<float> v(bytes.size() / sizeof(float));
			std::memcpy(v.data(), bytes.data(), bytes.size());
			double sum = 0.0;
			for (size_t i = 0; i < v.size(); i += 4)
				sum += v[i];
			return sum;
		}

		// The VP deband Ctrl+I line the renderer publishes for `deb` (RendererHost::PublishCustomShaderStatus, the production composer;
		// Original pathway off, every other stage idle): the description that starts with the debander's logged line.
		std::string DebandStatusLine(const VpDebander::Module& deb)
		{
			CustomHookChain::Loader noShaders;
			noShaders.read = [](const std::string&, std::string&, std::string& reason) {
				reason = "not found (test)";
				return false;
			};
			noShaders.parse = [](const std::string&) -> const pl_hook* { return nullptr; };
			noShaders.destroy = [](const pl_hook*& hook) { hook = nullptr; };
			CustomHookChain::Chain hooks(noShaders);
			VpvRenderer::Fields settings;
			settings.debandVp = "vp";
			AdaptiveDownscale::Module adaptive;
			AdaptiveDownscaleStage::Stage stage(adaptive);
			SourceResolutionMonitor::Monitor monitor;
			FeatureTextureIdle::Releaser debIdle, pulseIdle, restoreIdle;
			const std::string debandLogged = "VP deband: cf-d red d3";
			const std::string empty;
			std::mutex statusMutex;
			std::vector<std::string> lines;
			Vpv::RendererHost::CustomShaderStatusHost h{ hooks, false, settings, adaptive, false, 1.0, stage, monitor, debandLogged, deb,
				debIdle, false, empty, pulseIdle, false, empty, restoreIdle, empty, statusMutex, lines, false, nullptr };
			Vpv::RendererHost::PublishCustomShaderStatus(h);
			for (const std::string& l : lines)
				if (l.compare(0, debandLogged.size(), debandLogged) == 0)
					return l;
			Assert::Fail(L"the VP deband line is published");
			return std::string();
		}
	}

	TEST_CLASS(DebandRgbSharedProductsTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(RgbFrameIsDebandedOnTheSharedProductsWithNoPrivatePassAndOneComputePerKey)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RgbFrameIsDebandedOnTheSharedProductsWithNoPrivatePassAndOneComputePerKey)
		{
			// R-D1 (RGB). Lane OFF; the served memo has the production owners, the bare memo only P13.
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w);
			Side& served = w.AddSide();
			ServeOwners(served);
			Side& bare = w.AddSide();
			const PicLayout l = LayoutFor(0, false);
			const RgbPic pic = MakeRgbPic(811u, false, l);
			pl_tex tex = UploadRgb(w, pic);
			const pl_frame f = RgbFrame(tex, pl_color_space_bt709);
			OfferRgb(served, kSeqD1, f);
			OfferRgb(bare, kSeqD1, f);

			VpDebander::Module deb;
			pl_frame out{};
			{
				PC::PassCensus census(w.dispatch);
				out = DebandD(w, deb, f, DebandParamsD(served.memo.get(), kSeqD1));
				Assert::AreEqual(0, census.PrivateSplitPasses(),
					ExtendedRangeGpuProbe::ToWide("no private low band / contour tensor pass on RGB: " + census.Joined()).c_str());
				Assert::IsTrue(census.MainSplitPasses() >= 1,
					ExtendedRangeGpuProbe::ToWide("the RGB plane went through the grain-split pass (a paused plane runs none): "
						+ census.Joined()).c_str());
			}
			Assert::IsTrue(deb.LastGrainGuardFallback().empty() && deb.LastBandMemoFallback().empty(),
				ExtendedRangeGpuProbe::ToWide("the RGB plane read the shared products: " + ReasonsOf(deb)).c_str());
			Assert::IsTrue(deb.JndHits() >= 1ull, ExtendedRangeGpuProbe::ToWide("P12 (from Y') was read: " + deb.LastJndFallback()).c_str());
			for (int ch = 0; ch < 3; ++ch)
			{
				const std::vector<double> codes = ChannelCodes(w, out.planes[0].texture, ch);
				Assert::IsTrue(ChangesIn(codes, pic.c[size_t(ch)], kW, 0, kW / 2, l.bandY0, l.bandY1) > 0,
					ExtendedRangeGpuProbe::ToWide("channel " + std::to_string(ch) + " is debanded in the banded region").c_str());
			}
			Assert::AreEqual(uint64_t(1), Computed(served, VpSkeleton::kP11RegionBlockStats), L"P11 (Y') computed once for the frame");
			Assert::AreEqual(uint64_t(1), Computed(served, VpSkeleton::kP12LightLevel), L"P12 (Y') computed once for the frame");
			const uint64_t grainComputes = Computed(served, VpSkeleton::kP10GrainSplit) + Computed(served, VpSkeleton::kP10cGrainSplitChroma)
				+ Computed(served, VpSkeleton::kBandMemo);
			Assert::IsTrue(grainComputes >= 1u, L"the RGB planes' grain split was computed by an owner (P10 / P10c / kBandMemo)");

			// The second reader of the frame: another debander, the same frame and memo. Every product is reused, none recomputed.
			uint64_t before[5] = {};
			for (size_t i = 0; i < 5; ++i)
				before[i] = Computed(served, kGrainProducts[i]);
			const VpSkeleton::AcquireCounters p11Before = served.memo->CountersOf(VpSkeleton::kP11RegionBlockStats);
			VpDebander::Module deb2;
			DebandD(w, deb2, f, DebandParamsD(served.memo.get(), kSeqD1));
			const VpSkeleton::AcquireCounters p11After = served.memo->CountersOf(VpSkeleton::kP11RegionBlockStats);
			Assert::IsTrue(p11After.reusedMemo + p11After.reusedLane > p11Before.reusedMemo + p11Before.reusedLane,
				L"the second reader asked P11 and was served the first computation");
			for (size_t i = 0; i < 5; ++i)
				Assert::AreEqual(before[i], Computed(served, kGrainProducts[i]),
					ExtendedRangeGpuProbe::ToWide("product " + std::to_string(kGrainProducts[i]) + ": one compute per (frame, key)").c_str());

			// Negative control: without the shared products the plane is returned unchanged and says why.
			VpDebander::Module paused;
			const pl_frame pausedOut = DebandD(w, paused, f, DebandParamsD(bare.memo.get(), kSeqD1));
			for (int ch = 0; ch < 3; ++ch)
				Assert::AreEqual(0, ChangesIn(ChannelCodes(w, pausedOut.planes[0].texture, ch), pic.c[size_t(ch)], kW, 0, kW, 0, kH),
					L"control: without the shared products the RGB plane is the input, bit for bit");
			Assert::IsFalse(paused.LastGrainGuardFallback().empty() && paused.LastBandMemoFallback().empty(),
				L"control: the paused plane says why");
			deb.Release(w.gpu);
			deb2.Release(w.gpu);
			paused.Release(w.gpu);
			pl_tex_destroy(w.gpu, &tex);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RgbGrayFrameIsMeasuredAgainstThePrivatePathPerChannel)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RgbGrayFrameIsMeasuredAgainstThePrivatePathPerChannel)
		{
			// R-D2 (RGB). R = G = B, so the luma-equivalent Y' is the channel itself (the coefficients sum to 1) and the private path of
			// 953515e85 on each channel is GrainModel::DebandSplit of that channel (radius 16 = 16 x radiusScale x h / h).
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w);
			Side& s = w.AddSide();
			ServeOwners(s);
			const RgbPic pic = MakeRgbPic(812u, true, LayoutFor(0, false));
			pl_tex tex = UploadRgb(w, pic);
			const pl_frame f = RgbFrame(tex, pl_color_space_bt709);
			OfferRgb(s, kSeqD1, f);
			VpDebander::Module deb;
			pl_frame out{};
			{
				PC::PassCensus census(w.dispatch);
				out = DebandD(w, deb, f, DebandParamsD(s.memo.get(), kSeqD1));
				Assert::AreEqual(0, census.PrivateSplitPasses(),
					ExtendedRangeGpuProbe::ToWide("the shared path ran (no private pass): " + census.Joined()).c_str());
			}
			Assert::IsTrue(deb.LastGrainGuardFallback().empty() && deb.LastBandMemoFallback().empty(),
				ExtendedRangeGpuProbe::ToWide(ReasonsOf(deb)).c_str());
			const double thr = DebandRun::Threshold();
			for (int ch = 0; ch < 3; ++ch)
			{
				const std::vector<double> served = ChannelCodes(w, out.planes[0].texture, ch);
				Assert::IsTrue(ChangesIn(served, pic.c[size_t(ch)], kW, 0, kW, 0, kH) > 0, L"control: the shared path changed the picture");
				const GrainModel::Image oracle = GrainModel::DebandSplit(ImageOfCodes(pic.c[size_t(ch)], kW, kH), thr, 16.0, SplitScale953(1.0, kH));
				MeasureVsPrivatePath(served, oracle, kW, 0, kH, thr, "gray RGB channel " + std::to_string(ch));
			}
			deb.Release(w.gpu);
			pl_tex_destroy(w.gpu, &tex);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RgbLetterboxKeepsTheBarsByteExactAndCarriesBtbWtw)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RgbLetterboxKeepsTheBarsByteExactAndCarriesBtbWtw)
		{
			// R-D3 (RGB). Bars kBar rows (code kBtbCode); a BTB patch (code kBtbCode) and a WTW patch (code kWtwCode) in the picture.
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w);
			Side& s = w.AddSide();
			ServeOwners(s);
			const PicLayout l = LayoutFor(kBar, true);
			const RgbPic pic = MakeRgbPic(813u, false, l);
			pl_tex tex = UploadRgb(w, pic);
			pl_frame f = RgbFrame(tex, pl_color_space_bt709);
			f.crop = { 0.0f, static_cast<float>(kBar), static_cast<float>(kW), static_cast<float>(kH - kBar) };
			OfferRgb(s, kSeqD1, f);
			VpDebander::Module deb;
			pl_frame out{};
			{
				PC::PassCensus census(w.dispatch);
				out = DebandD(w, deb, f, DebandParamsD(s.memo.get(), kSeqD1));
				Assert::AreEqual(0, census.PrivateSplitPasses(), ExtendedRangeGpuProbe::ToWide("no private pass: " + census.Joined()).c_str());
			}
			Assert::IsTrue(deb.LastGrainGuardFallback().empty() && deb.LastBandMemoFallback().empty(),
				ExtendedRangeGpuProbe::ToWide("the letterboxed RGB plane read the shared crop products: " + ReasonsOf(deb)).c_str());
			const double thr = DebandRun::Threshold();
			for (int ch = 0; ch < 3; ++ch)
			{
				const std::wstring tag = L"channel " + std::to_wstring(ch) + L": ";
				const std::vector<double> codes = ChannelCodes(w, out.planes[0].texture, ch);
				const std::vector<int>& src = pic.c[size_t(ch)];
				Assert::AreEqual(0, ChangesIn(codes, src, kW, 0, kW, 0, kBar) + ChangesIn(codes, src, kW, 0, kW, kH - kBar, kH),
					(tag + L"bars byte-exact").c_str());
				Assert::IsTrue(ChangesIn(codes, src, kW, 0, kW / 2, l.bandY0, l.bandY1) > 0,
					(tag + L"control: the picture was debanded (the bar check is not of an untouched plane)").c_str());
				std::string why;
				Assert::IsTrue(BtbWtwKept(codes, src, kW, kBar, kH - kBar, thr, why),
					(tag + L"BTB / WTW carried: " + ExtendedRangeGpuProbe::ToWide(why)).c_str());
				std::string clipWhy;
				Assert::IsFalse(BtbWtwKept(ClampedToNominal(src), src, kW, kBar, kH - kBar, thr, clipWhy),
					(tag + L"control: a clip to the nominal range is caught: " + ExtendedRangeGpuProbe::ToWide(clipWhy)).c_str());
			}
			deb.Release(w.gpu);
			pl_tex_destroy(w.gpu, &tex);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RgbP11FollowsTheFramePrimariesOnAChromaEdgeAndNotOnANeutralEdge)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RgbP11FollowsTheFramePrimariesOnAChromaEdgeAndNotOnANeutralEdge)
		{
			// R-D5. Four RGB frames on one memo: a chroma edge (R +800, B -800, G chosen so the BT.709 Y' step is < 0.5 code) tagged BT.709
			// and BT.2020, and a neutral edge (R = G = B, +300) tagged BT.709 and BT.2020.
			// Derivation: the tensor term is the block mean of products of linear gradients of Y', so on one isolated step between flat
			// sides its grid sum is K x dY^2 for a kernel constant K. The neutral edge (dY = 300 in both systems: the coefficients sum to
			// 1) gives K. With Y' quantised to whole codes at worst, each side within 0.5, the step within 1 code: the BT.709 chroma sum
			// <= K (|dY709| + 1)^2, the BT.2020 one >= K (|dY2020| - 1)^2, and the two neutral sums within K ((300 + 1)^2 - 300^2).
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w);
			Side& s = w.AddSide();
			ServeOwners(s);
			double c709[3] = {}, c2020[3] = {};
			LumaRow(PL_COLOR_PRIM_BT_709, c709);
			LumaRow(PL_COLOR_PRIM_BT_2020, c2020);
			const int dR = 800, dB = -800;
			const int dG = static_cast<int>(std::lround(-(c709[0] * dR + c709[2] * dB) / c709[1]));
			const int chromaL[3] = { 100, 600, 900 }, chromaR[3] = { 100 + dR, 600 + dG, 900 + dB };
			const int neutralL[3] = { 400, 400, 400 }, neutralR[3] = { 700, 700, 700 };
			const double dY709 = c709[0] * dR + c709[1] * dG + c709[2] * dB;
			const double dY2020 = c2020[0] * dR + c2020[1] * dG + c2020[2] * dB;
			Assert::IsTrue(std::fabs(dY709) < 0.5 && std::fabs(dY2020) > 8.0, L"setup: the edge is luma-neutral in BT.709 only");
			for (int ch = 0; ch < 3; ++ch)
				Assert::IsTrue(chromaR[ch] >= kBlack10 && chromaR[ch] <= kWhite10, L"setup: nominal-range codes");

			pl_tex chroma = UploadRgb(w, EdgePic(chromaL, chromaR));
			pl_tex neutral = UploadRgb(w, EdgePic(neutralL, neutralR));
			OfferRgb(s, kSeqD1, RgbFrame(chroma, pl_color_space_bt709));
			OfferRgb(s, kSeqD2, RgbFrame(chroma, Bt2020Sdr()));
			OfferRgb(s, kSeqD3, RgbFrame(neutral, pl_color_space_bt709));
			OfferRgb(s, kSeqD4, RgbFrame(neutral, Bt2020Sdr()));
			const double chroma709 = TensorJxxSum(w, s, kSeqD1);
			const double chroma2020 = TensorJxxSum(w, s, kSeqD2);
			const double neutral709 = TensorJxxSum(w, s, kSeqD3);
			const double neutral2020 = TensorJxxSum(w, s, kSeqD4);
			const double K = neutral709 / (300.0 * 300.0);
			const std::string line = "CF-D R-D5 jxx sums: chroma 709 " + std::to_string(chroma709) + " 2020 " + std::to_string(chroma2020)
				+ ", neutral 709 " + std::to_string(neutral709) + " 2020 " + std::to_string(neutral2020) + "; dY709 " + std::to_string(dY709)
				+ " dY2020 " + std::to_string(dY2020) + "; K " + std::to_string(K);
			Logger::WriteMessage(line.c_str());
			Assert::IsTrue(K > 0.0, ExtendedRangeGpuProbe::ToWide("control: the neutral edge made a tensor: " + line).c_str());
			Assert::IsTrue(std::fabs(neutral2020 - neutral709) <= K * (301.0 * 301.0 - 300.0 * 300.0),
				ExtendedRangeGpuProbe::ToWide("negative control: a neutral edge gives the same tensor in both systems: " + line).c_str());
			Assert::IsTrue(chroma709 <= K * (std::fabs(dY709) + 1.0) * (std::fabs(dY709) + 1.0),
				ExtendedRangeGpuProbe::ToWide("BT.709 frame: Y' from BT.709 coefficients (the chroma edge is luma-neutral): " + line).c_str());
			Assert::IsTrue(chroma2020 >= K * (std::fabs(dY2020) - 1.0) * (std::fabs(dY2020) - 1.0),
				ExtendedRangeGpuProbe::ToWide("BT.2020 frame: Y' from BT.2020 coefficients (the same edge has a luma step): " + line).c_str());
			pl_tex_destroy(w.gpu, &chroma);
			pl_tex_destroy(w.gpu, &neutral);
		}
		BEGIN_TEST_METHOD_ATTRIBUTE(UntaggedRgbFrameShowsItsLumaWeightsOnTheVpDebandLine)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(UntaggedRgbFrameShowsItsLumaWeightsOnTheVpDebandLine)
		{
			// D-3 (R9 LOW, blue df3313b8e). An RGB frame with untagged primaries is measured on BT.709 weights; the reason reaches the
			// visible VP deband Ctrl+I line ("; RGB picture measured on its luma-equivalent Y' ... untagged"). Negative controls: a tagged
			// (BT.709) RGB frame shows the RGB note without the untagged text; a YCbCr frame shows no RGB note.
			const char* const kUntagged = "the frame's primaries are untagged";
			const char* const kRgbNote = "; RGB picture measured on its luma-equivalent";
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w);
			Side& s = w.AddSide();
			ServeOwners(s);
			const RgbPic pic = MakeRgbPic(814u, false, LayoutFor(0, false));
			pl_tex tex = UploadRgb(w, pic);
			pl_color_space untaggedColor = pl_color_space_bt709;
			untaggedColor.primaries = PL_COLOR_PRIM_UNKNOWN;
			const pl_frame untagged = RgbFrame(tex, untaggedColor);
			const pl_frame tagged = RgbFrame(tex, pl_color_space_bt709);
			const FrameTex& yuv = w.Frame(kSeqD3, Bars::Flat);
			OfferRgb(s, kSeqD1, untagged);
			OfferRgb(s, kSeqD2, tagged);
			Assert::IsTrue(Vpv::Capture::SourcePlanes::OfferFrame(&s.hostTag, kSeqD3, 0, LumaFrame(yuv.luma)), L"P13 offer of the YCbCr frame");

			VpDebander::Module deb;
			DebandD(w, deb, untagged, DebandParamsD(s.memo.get(), kSeqD1));
			Assert::IsTrue(deb.LastGrainGuardFallback().empty(), ExtendedRangeGpuProbe::ToWide("untagged RGB served: " + ReasonsOf(deb)).c_str());
			const std::string untaggedLine = DebandStatusLine(deb);
			Logger::WriteMessage(("CF-D D-3 untagged: " + untaggedLine).c_str());
			Assert::IsTrue(untaggedLine.find(kRgbNote) != std::string::npos && untaggedLine.find(kUntagged) != std::string::npos,
				ExtendedRangeGpuProbe::ToWide("the untagged note is on the VP deband line: " + untaggedLine).c_str());

			DebandD(w, deb, tagged, DebandParamsD(s.memo.get(), kSeqD2));
			const std::string taggedLine = DebandStatusLine(deb);
			Logger::WriteMessage(("CF-D D-3 tagged: " + taggedLine).c_str());
			Assert::IsTrue(taggedLine.find(kRgbNote) != std::string::npos, ExtendedRangeGpuProbe::ToWide("control: a tagged RGB frame "
				"still says which weights: " + taggedLine).c_str());
			Assert::IsTrue(taggedLine.find(kUntagged) == std::string::npos,
				ExtendedRangeGpuProbe::ToWide("negative control: a tagged frame shows no untagged text: " + taggedLine).c_str());

			DebandD(w, deb, LumaFrame(yuv.luma), DebandParamsD(s.memo.get(), kSeqD3));
			const std::string yuvLine = DebandStatusLine(deb);
			Assert::IsTrue(yuvLine.find("RGB picture") == std::string::npos,
				ExtendedRangeGpuProbe::ToWide("negative control: a YCbCr frame shows no RGB note: " + yuvLine).c_str());
			deb.Release(w.gpu);
			pl_tex_destroy(w.gpu, &tex);
		}
	};
}
