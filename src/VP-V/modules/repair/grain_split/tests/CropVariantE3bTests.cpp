// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-REPAIR E3b red tests (prepair-e3b-api.md + its INTEGRATOR DECISIONS): the crop axis of kEdgeMap and GPU kBandMemo, their
// readers (VpDebander, DetailPulse) on letterboxed frames, and the measured picture path. P11 / P12 (whose owner registration the
// contract leaves open) are in RegionCropOwnerE3bTests.cpp so that this file depends only on the pinned API:
//   GrainSplit::Gpu::RectOfKey(key, pw, ph) (GrainSplitGpu.h, beside ActiveRect; no crop -> zeros),
//   Vpv::Regions::EdgeMapVariantFor(w, h, rect) (EdgeMapFill.h), Vpv::GrainBand::BandMemoVariantFor(bandKey, rect) (BandMemoFill.h;
//   "...existing args..." resolved as the BandKey the readers already build, the rect in that key's plane pixels).
// Layout (binding): kEdgeMap and GPU kBandMemo crop products are WHOLE-PLANE sized, exactly 0 outside the rect, taps clamp-replicate
// at the rect edge. Stamp (INTEGRATOR AMENDMENT 2): these crop products have ONE producer, the owner; the served memo key IS the
// stamp, and the lane slot never answers a crop key (G1). Uncropped frames: no new key.
//   E3b-K  key builders: a full rect (zeros or (0, 0, w, h)) adds no crop axis; a crop key's fields are the rect exactly; RectOfKey
//          inverts them; both owners serve kAxisCrop.
//   E3b-E  kEdgeMap owner: crop key -> whole plane, 0 outside, inside = the plain law on a frame whose bars replicate the rect edge
//          (clamp-replicate, no formula copied), bars perturbed -> same bytes; control: the plain key reads the bars. Compute-once.
//   E3b-B  GPU kBandMemo owner: the same four invariants (Full-resolution Taps band; the counters' fills prove compute-once).
//   E3b-R  readers: the debander takes the kEdgeMap and kBandMemo crop variants (hits, reuse of the crop spot, bars byte-exact);
//          its kEdgeMap / P12 crop declines are visible; DetailPulse takes the kBandMemo crop variant and declines visibly.
//   E3b-S  stamp = the memo key: a crop key is never answered by the lane slot (only the owner serves it), directly and through
//          the debander / detail pulse on a letterboxed frame; control: the same lane slot answers the plain key, and an uncropped
//          frame does ask it.
//   E3b-M  measured picture path (Lead 2): bars byte-exact, uncropped frames bit-identical to a c9a7edae8-equivalent owner set
//          (forwards plain keys only: no crop axis), inside the rect max/mean diff vs the private crop path logged, bound = the
//          deband threshold; compute-once per (frame, rect); perturbed bars leave the picture unchanged.
// RED at the current base by construction (RectOfKey, EdgeMapVariantFor, BandMemoVariantFor, ActiveRect do not exist; at c9a7edae8
// the readers skip before acquiring and the GPU band fill declines crop keys). Names as committed by blue E3b (6d9321509).
#include "pch.h"
#include <VP-V/tests/support/CropVariantE3bRig.h>

namespace VideoProcessorTest
{
	namespace
	{
		BM::BandKey FullBand()
		{
			BM::BandKey k;
			k.resolution = BM::Stage::Full;
			k.width = kW;
			k.height = kH;
			k.sigmaPx = 2.0;
			k.law = BM::Law::Taps;
			k.edge = VpUnit::BandFromBase::EdgeMode::Replicate;
			return k;
		}

		// The pixels of row `y` where `a` and `b` differ.
		int RowDiffs(const std::vector<float>& a, const std::vector<float>& b, int y)
		{
			int n = 0;
			for (int x = 0; x < kW; ++x)
				n += a[static_cast<size_t>(y) * kW + x] != b[static_cast<size_t>(y) * kW + x] ? 1 : 0;
			return n;
		}

		// One whole-plane crop owner product checked against the four layout/clamp invariants (E3b-E / E3b-B).
		void CheckWholePlaneCropProduct(World& w, Side& s, VpSkeleton::ProductId id, const VK& plain, const VK& crop, const wchar_t* what)
		{
			const std::wstring tag(what);
			const VpSkeleton::AcquireResult ca = s.Get(id, kSeqA, crop);
			Assert::IsTrue(ca.Ok() && TexOf(ca) != nullptr, (tag + L": the owner serves the crop key").c_str());
			const pl_tex ta = TexOf(ca);
			Assert::IsTrue(ta->params.w == kW && ta->params.h == kH, (tag + L": the crop product is whole-plane sized").c_str());
			const std::vector<float> fa = Floats(w.gpu, ta);
			int outsideNonZero = 0, insideNonZero = 0;
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW; ++x)
				{
					const bool nz = fa[static_cast<size_t>(y) * kW + x] != 0.0f;
					outsideNonZero += IsBar(y, kBar, kH) && nz ? 1 : 0;
					insideNonZero += !IsBar(y, kBar, kH) && nz ? 1 : 0;
				}
			Assert::AreEqual(0, outsideNonZero, (tag + L": exactly 0 outside the rect").c_str());
			Assert::IsTrue(insideNonZero > 0, (tag + L" control: the picture carries values (the zero bars are not an empty product)").c_str());

			// Clamp-replicate at the rect edge == the plain law on a frame whose bars replicate the edge rows.
			const std::vector<float> fp = Floats(w.gpu, TexOf(s.Get(id, kSeqPad, plain)));
			int insideMismatch = 0;
			for (int y = kBar; y < kH - kBar; ++y)
				insideMismatch += RowDiffs(fa, fp, y);
			Assert::AreEqual(0, insideMismatch, (tag + L": inside = the plain law with clamp-replicate at the rect edge").c_str());

			// Nothing outside is read: perturbed bars give the same bytes.
			const std::vector<float> fb = Floats(w.gpu, TexOf(s.Get(id, kSeqB, crop)));
			Assert::IsTrue(fa == fb, (tag + L": perturbed bars leave the crop product unchanged").c_str());
			// Negative control: without the clamp (the plain key) the edge row reads the bars.
			const std::vector<float> pa = Floats(w.gpu, TexOf(s.Get(id, kSeqA, plain)));
			const std::vector<float> pb = Floats(w.gpu, TexOf(s.Get(id, kSeqB, plain)));
			Assert::IsTrue(RowDiffs(pa, pb, kBar) > 0, (tag + L" control: the unclamped plain product sees the perturbed bars").c_str());
			Assert::IsTrue(RowDiffs(pa, fa, kBar) > 0, (tag + L" control: the clamp is observable on the rect's edge row").c_str());

			// Computed once per (frame, rect); another rect is another compute.
			const uint64_t fills = s.Fills(id);
			const VpSkeleton::AcquireResult again = s.Get(id, kSeqA, crop);
			Assert::IsTrue(TexOf(again) == ta, (tag + L": the same crop key is the same product").c_str());
			Assert::AreEqual(fills, s.Fills(id), (tag + L": compute-once (no second fill for the same (frame, rect))").c_str());
			G::ActiveRect other = LetterboxRect();
			other.y0 += 8;
			VK otherKey = crop;
			otherKey.cropY = static_cast<uint32_t>(other.y0);
			otherKey.cropH = static_cast<uint32_t>(other.y1 - other.y0);
			const VpSkeleton::AcquireResult ro = s.Get(id, kSeqA, otherKey);
			Assert::IsTrue(ro.Ok() && TexOf(ro) != ta, (tag + L": another rect is another product").c_str());
			Assert::AreEqual(fills + 1, s.Fills(id), (tag + L" control: another rect is one more fill (the counter is live)").c_str());
		}
	}

	TEST_CLASS(CropVariantE3bTests)
	{
	public:
		TEST_METHOD(EdgeMapAndBandMemoKeyBuildersDropAFullRectAndCarryTheCropRect)
		{
			// E3b-K (no device).
			const G::ActiveRect r = LetterboxRect();
			const G::ActiveRect zeros{};
			const G::ActiveRect full{ 0, 0, kW, kH };
			const G::ActiveRect inset{ 8, 20, 200, 100 };

			const VK eFull = R::EdgeMapVariantFor(kW, kH, zeros);
			Assert::IsTrue(!eFull.HasCrop() && NoCropFields(eFull), L"kEdgeMap: zeros add no crop axis");
			Assert::IsTrue(R::EdgeMapVariantFor(kW, kH, full) == eFull, L"kEdgeMap: (0, 0, w, h) is the plain key");
			const VK eCrop = R::EdgeMapVariantFor(kW, kH, r);
			Assert::IsTrue(eCrop.HasCrop() && CropIs(eCrop, r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0), L"kEdgeMap: crop fields == rect");
			Assert::IsFalse(eCrop == eFull, L"kEdgeMap control: the crop key is another spot");
			Assert::IsTrue(CropIs(R::EdgeMapVariantFor(kW, kH, inset), 8, 20, 192, 80), L"kEdgeMap: a rect off the origin");
			const VpSkeleton::OwnerFill edgeFill = R::MakeEdgeMapOwnerFill(0);
			Assert::IsTrue((edgeFill.variantAxes & VK::kAxisCrop) != 0u, L"kEdgeMap: the GPU owner serves the crop axis");
			Assert::IsTrue(eCrop.Canonical(edgeFill.defaults).HasCrop(), L"kEdgeMap: the crop survives the owner's canonical form");
			Assert::IsTrue(SameRect(G::RectOfKey(eCrop, kW, kH), r), L"RectOfKey inverts the kEdgeMap crop key");
			Assert::IsTrue(SameRect(G::RectOfKey(eFull, kW, kH), zeros), L"RectOfKey: no crop -> zeros");

			const BM::BandKey bk = FullBand();
			const VK bFull = GB::BandMemoVariantFor(bk, zeros);
			Assert::IsTrue(bFull == BM::ToVariant(bk) && NoCropFields(bFull), L"kBandMemo: zeros = the existing band key");
			Assert::IsTrue(GB::BandMemoVariantFor(bk, full) == bFull, L"kBandMemo: (0, 0, w, h) is the plain key");
			const VK bCrop = GB::BandMemoVariantFor(bk, r);
			Assert::IsTrue(bCrop.HasCrop() && CropIs(bCrop, r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0), L"kBandMemo: crop fields == rect");
			Assert::IsFalse(bCrop == bFull, L"kBandMemo control: the crop key is another spot");
			BM::BandKey back;
			Assert::IsTrue(BM::FromVariant(bCrop, &back), L"kBandMemo: the crop key stays inside the band codec");
			Assert::IsTrue(back.cropY == static_cast<uint32_t>(r.y0) && back.cropH == static_cast<uint32_t>(r.y1 - r.y0)
				&& back.sigmaPx == bk.sigmaPx, L"kBandMemo: the codec carries the rect and the band");
			Assert::IsTrue((GB::MakeBandMemoOwnerFill(0).variantAxes & VK::kAxisCrop) != 0u, L"kBandMemo: the GPU owner serves the crop axis");
			Assert::IsTrue(SameRect(G::RectOfKey(bCrop, kW, kH), r), L"RectOfKey inverts the kBandMemo crop key");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(EdgeMapCropVariantIsWholePlaneZeroOutsideClampedToTheRectAndComputedOnce)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EdgeMapCropVariantIsWholePlaneZeroOutsideClampedToTheRectAndComputedOnce)
		{
			// E3b-E.
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			Side& s = w.AddSide();
			s.ServeEdgeMap();
			s.Offer(w.Frame(kSeqA, Bars::Flat));
			s.Offer(w.Frame(kSeqB, Bars::Noisy));
			s.Offer(w.Frame(kSeqPad, Bars::Replicated));
			CheckWholePlaneCropProduct(w, s, VpSkeleton::kEdgeMap, VK{}, R::EdgeMapVariantFor(kW, kH, LetterboxRect()), L"kEdgeMap");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuBandMemoCropVariantIsWholePlaneZeroOutsideClampedToTheRectAndComputedOnce)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuBandMemoCropVariantIsWholePlaneZeroOutsideClampedToTheRectAndComputedOnce)
		{
			// E3b-B (Full resolution: the band of the P13 luma; radius ceil(3 x 2.0) = 6 < kBar, so the replicated bars stand in for
			// the clamp at every tap).
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			Side& s = w.AddSide();
			s.ServeBandMemo();
			s.Offer(w.Frame(kSeqA, Bars::Flat));
			s.Offer(w.Frame(kSeqB, Bars::Noisy));
			s.Offer(w.Frame(kSeqPad, Bars::Replicated));
			const BM::BandKey bk = FullBand();
			CheckWholePlaneCropProduct(w, s, VpSkeleton::kBandMemo, BM::ToVariant(bk), GB::BandMemoVariantFor(bk, LetterboxRect()), L"kBandMemo");
			Assert::AreEqual(uint64_t(0), s.band->declines.load(), L"kBandMemo: no decline on the crop keys");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DebanderOnALetterboxedFrameTakesTheEdgeMapAndBandMemoCropVariants)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DebanderOnALetterboxedFrameTakesTheEdgeMapAndBandMemoCropVariants)
		{
			// E3b-R (debander). No P10 owner: the debander's band path (kBandMemo Half) runs (CF-D A: with the shared P11).
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			Side& s = w.AddSide();
			s.ServeP11();
			s.ServeHalfLuma();
			s.ServeEdgeMap();
			s.ServeBandMemo();
			const FrameTex& a = w.Frame(kSeqA, Bars::Flat);
			s.Offer(a);
			DebandRun d(w.gpu);
			const std::vector<double> out = d.Apply(w, s, Letterboxed(a.luma), kSeqA);
			Assert::AreEqual(1ull, d.mod.EdgeMapHits(), ExtendedRangeGpuProbe::ToWide("kEdgeMap: " + d.mod.LastEdgeMapFallback()).c_str());
			Assert::AreEqual(1ull, d.mod.BandMemoHits(), ExtendedRangeGpuProbe::ToWide("kBandMemo: " + d.mod.LastBandMemoFallback()).c_str());
			Assert::AreEqual(uint64_t(1), s.band->fills.load(), L"one kBandMemo crop fill");
			const uint64_t edgeFills = s.Fills(VpSkeleton::kEdgeMap);
			Assert::AreEqual(uint64_t(1), edgeFills, L"one kEdgeMap fill");
			Assert::IsTrue(s.Get(VpSkeleton::kEdgeMap, kSeqA, R::EdgeMapVariantFor(kW, kH, LetterboxRect())).Ok(), L"the crop spot");
			Assert::AreEqual(edgeFills, s.Fills(VpSkeleton::kEdgeMap), L"the debander's fill WAS the crop variant (reused)");
			Assert::IsTrue(s.Get(VpSkeleton::kEdgeMap, kSeqA, VK{}).Ok(), L"the plain spot");
			Assert::AreEqual(edgeFills + 1, s.Fills(VpSkeleton::kEdgeMap), L"control: the plain kEdgeMap was not made for this frame");
			Assert::AreEqual(0, BarChanges(out, a.codes), L"bars byte-exact (S5-H1)");
			int btb = 0;
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW && IsBar(y, kBar, kH); ++x)
					btb += out[static_cast<size_t>(y) * kW + x] < 64.0 ? 1 : 0;
			Assert::AreEqual(2 * kBar * kW, btb, L"BTB in the bars kept below black");
			Assert::IsTrue(PictureChanges(out, a.codes) > 0, L"control: the picture was debanded (the exact bars are no no-op)");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DebanderEdgeMapAndJndCropDeclinesAreVisibleAndAskTheActiveRect)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DebanderEdgeMapAndJndCropDeclinesAreVisibleAndAskTheActiveRect)
		{
			// E3b-R decline (kEdgeMap and P12; P11 / kBandMemo are pinned by P6-TR-TESTS 474f1760f): the cropped frame asks the
			// CROP variants with the active rect in luma pixels and keeps the skip only as the visible fallback.
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			Side& s = w.AddSide();
			Decline edge, jnd;
			s.Register(VpSkeleton::kEdgeMap, VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kEdgeMap), DeclineFill(edge));
			s.Register(VpSkeleton::kP12LightLevel, VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP12LightLevel), DeclineFill(jnd));
			const FrameTex& a = w.Frame(kSeqA, Bars::Flat);
			const FrameTex& b = w.Frame(kSeqB, Bars::Flat);
			s.Offer(a);
			s.Offer(b);
			DebandRun d(w.gpu);
			d.Apply(w, s, Letterboxed(a.luma), kSeqA);
			Assert::AreEqual(0ull, d.mod.EdgeMapHits());
			Assert::AreEqual(0ull, d.mod.JndHits());
			Assert::IsFalse(d.mod.LastEdgeMapFallback().empty(), L"the kEdgeMap crop decline is visible");
			Assert::IsFalse(d.mod.LastJndFallback().empty(), L"the P12 crop decline is visible");
			Assert::IsTrue(edge.cropAsks >= 1, L"the cropped frame asks the kEdgeMap CROP variant (not a plain skip)");
			Assert::IsTrue(jnd.cropAsks >= 1, L"the cropped frame asks the P12 CROP variant (not a plain skip)");
			Assert::IsTrue(CropIs(edge.lastCrop, 0, kBar, kW, kH - 2 * kBar), L"kEdgeMap crop key = the active rect in luma pixels");
			Assert::IsTrue(CropIs(jnd.lastCrop, 0, kBar, kW, kH - 2 * kBar), L"P12 crop key = the active rect in luma pixels");
			const int edgeAsks = edge.cropAsks, jndAsks = jnd.cropAsks;
			DebandRun u(w.gpu);
			u.Apply(w, s, LumaFrame(b.luma), kSeqB);
			Assert::IsTrue(edge.cropAsks == edgeAsks && jnd.cropAsks == jndAsks, L"control: an uncropped frame asks no crop variant");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DetailPulseOnALetterboxedPictureTakesTheBandMemoCropVariant)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DetailPulseOnALetterboxedPictureTakesTheBandMemoCropVariant)
		{
			// E3b-R (detail pulse, kBandMemo wide band at Half resolution).
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			Side& s = w.AddSide();
			s.ServeHalfLuma();
			s.ServeBandMemo();
			const FrameTex& a = w.Frame(kSeqA, Bars::Flat);
			s.Offer(a);
			PulseRun p(w.gpu);
			const std::vector<double> out = p.Apply(w, s, a.luma, kSeqA, true);
			Assert::AreEqual(1ull, p.mod.BandMemoHits(), ExtendedRangeGpuProbe::ToWide("kBandMemo: " + p.mod.LastBandMemoFallback()).c_str());
			Assert::AreEqual(uint64_t(1), s.band->fills.load(), L"one kBandMemo crop fill");
			Assert::AreEqual(0, BarChanges(out, a.codes), L"bars come out as the source");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DetailPulseCropDeclinesAreVisibleAndAskTheActiveRect)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DetailPulseCropDeclinesAreVisibleAndAskTheActiveRect)
		{
			// E3b-R decline (detail pulse): kBandMemo and P11 crop asks, visible reasons; P11's key rect in luma pixels.
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			Side& s = w.AddSide();
			Decline band, p11;
			s.Register(VpSkeleton::kBandMemo, GB::kBandMemoUnit, DeclineFill(band));
			s.Register(VpSkeleton::kP11RegionBlockStats, VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP11RegionBlockStats), DeclineFill(p11));
			const FrameTex& a = w.Frame(kSeqA, Bars::Flat);
			const FrameTex& b = w.Frame(kSeqB, Bars::Flat);
			s.Offer(a);
			s.Offer(b);
			PulseRun p(w.gpu);
			p.Apply(w, s, a.luma, kSeqA, true);
			Assert::AreEqual(0ull, p.mod.BandMemoHits());
			Assert::AreEqual(0ull, p.mod.P11EnergyHits());
			Assert::IsFalse(p.mod.LastBandMemoFallback().empty(), L"the kBandMemo crop decline is visible");
			Assert::IsFalse(p.mod.LastP11EnergyFallback().empty(), L"the P11 crop decline is visible");
			Assert::IsTrue(band.cropAsks >= 1, L"the letterboxed picture asks the kBandMemo CROP variant");
			Assert::IsTrue(p11.cropAsks >= 1, L"the letterboxed picture asks the P11 CROP variant");
			Assert::IsTrue(CropIs(p11.lastCrop, 0, kBar, kW, kH - 2 * kBar), L"P11 crop key = the picture bounds in luma pixels");
			const int bandAsks = band.cropAsks, p11Asks = p11.cropAsks;
			PulseRun u(w.gpu);
			u.Apply(w, s, b.luma, kSeqB, false);
			Assert::IsTrue(band.cropAsks == bandAsks && p11.cropAsks == p11Asks, L"control: a whole picture asks no crop variant");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(EdgeMapAndBandMemoCropKeysAreNeverAnsweredByTheLaneSlot)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EdgeMapAndBandMemoCropKeysAreNeverAnsweredByTheLaneSlot)
		{
			// E3b-S (INTEGRATOR AMENDMENT 2): the lane slot (bound, answering kEdgeMap / kBandMemo with its plain product) is never
			// asked for a crop key; the owner serves it. Negative control: the same lane slot answers the plain key.
			LaneStub lane;
			lane.watched = { VpSkeleton::kEdgeMap, VpSkeleton::kBandMemo };
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			Side& s = w.AddSide();
			s.ServeP11();   // CF-D A: the debander asks kBandMemo only with a shared P11
			s.ServeHalfLuma();
			s.ServeEdgeMap();
			s.ServeBandMemo();
			const FrameTex& a = w.Frame(kSeqA, Bars::Flat);
			const FrameTex& b = w.Frame(kSeqB, Bars::Flat);
			s.Offer(a);
			s.Offer(b);
			lane.sentinel = a.half;
			lane.Bind(*s.memo);
			const G::ActiveRect r = LetterboxRect();
			const VK edgeCrop = R::EdgeMapVariantFor(kW, kH, r);
			const VK bandCrop = GB::BandMemoVariantFor(FullBand(), r);
			const std::pair<VpSkeleton::ProductId, VK> cases[] = { { VpSkeleton::kEdgeMap, edgeCrop }, { VpSkeleton::kBandMemo, bandCrop } };
			for (const auto& c : cases)
			{
				const uint64_t fills = s.Fills(c.first);
				const VpSkeleton::AcquireResult cr = s.Get(c.first, kSeqA, c.second);
				Assert::IsTrue(cr.Ok() && cr.source == VpSkeleton::AcquireSource::Memo, L"a crop key is served by the owner (memo spot)");
				Assert::IsTrue(TexOf(cr) != a.half, L"the crop product is not the lane's plain product");
				Assert::AreEqual(fills + 1, s.Fills(c.first), L"the owner filled the crop key");
				Assert::AreEqual(0, lane.Asks(c.first), L"the lane slot was never asked for the crop key");
				// Negative control: the plain (default) key of the same product IS answered by the lane slot.
				const VpSkeleton::AcquireResult pr = s.Get(c.first, kSeqA, VK{});
				Assert::IsTrue(pr.Ok() && pr.source == VpSkeleton::AcquireSource::LaneSlot && TexOf(pr) == a.half,
					L"control: the bound lane slot answers the plain key");
				Assert::AreEqual(1, lane.Asks(c.first), L"control: the lane slot is live for this product");
			}

			// Through the readers on a letterboxed frame: hits, and no ask reaches the lane slot.
			lane.answer = false;
			lane.asks.clear();
			DebandRun d(w.gpu);
			d.Apply(w, s, Letterboxed(b.luma), kSeqB);
			PulseRun p(w.gpu);
			p.Apply(w, s, b.luma, kSeqB, true);
			Assert::AreEqual(1ull, d.mod.EdgeMapHits(), ExtendedRangeGpuProbe::ToWide("kEdgeMap: " + d.mod.LastEdgeMapFallback()).c_str());
			Assert::AreEqual(1ull, d.mod.BandMemoHits(), ExtendedRangeGpuProbe::ToWide("kBandMemo: " + d.mod.LastBandMemoFallback()).c_str());
			Assert::AreEqual(1ull, p.mod.BandMemoHits(), ExtendedRangeGpuProbe::ToWide("pulse kBandMemo: " + p.mod.LastBandMemoFallback()).c_str());
			Assert::AreEqual(0, lane.Total(), L"letterboxed readers: no kEdgeMap / kBandMemo ask reached the lane slot");
			// Control: an uncropped frame asks the plain kEdgeMap, which the lane slot is asked for first.
			const FrameTex& u = w.Frame(kSeqPad, Bars::Flat);
			s.Offer(u);
			DebandRun du(w.gpu);
			du.Apply(w, s, LumaFrame(u.luma), kSeqPad);
			Assert::IsTrue(lane.Asks(VpSkeleton::kEdgeMap) >= 1, L"control: the uncropped debander asks the lane slot (the count is live)");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(LetterboxedPicturePathIsMeasuredAgainstThePrivateCropPath)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LetterboxedPicturePathIsMeasuredAgainstThePrivateCropPath)
		{
			// E3b-M (Lead 2). Served: S (P10 + kEdgeMap + kBandMemo owners), S2 (no P10: the band path). Reference V: the same real
			// owners (on H) behind forwards that serve PLAIN keys only and decline crop keys = the c9a7edae8 owner set; on an
			// uncropped frame V is the c9a7edae8 behaviour. CF-D A: every side has the P11 owner (the split needs it); the debander's
			// private crop path is deleted, so V's cropped debander now PAUSES (plane unchanged) and the served picture is measured
			// against the test-side oracle of that private path (GrainModel::DebandSplit over bars replicating the nearest picture
			// row = what clamp-replicate at the rect edge read), same bound. The pulse keeps its private path (not CF-D's subject).
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			Side& s = w.AddSide();
			Side& s2 = w.AddSide();
			Side& h = w.AddSide();
			Side& v = w.AddSide();
			for (Side* x : { &s, &h })
				x->ServeP10();
			for (Side* x : { &s, &s2, &h, &v })
				x->ServeP11();
			for (Side* x : { &s, &s2, &h })
			{
				x->ServeHalfLuma();
				x->ServeEdgeMap();
				x->ServeBandMemo();
			}
			v.ServeHalfLuma();
			Forward f10, fEdge, fBand;
			Forward* fws[3] = { &f10, &fEdge, &fBand };
			const VpSkeleton::ProductId ids[3] = { VpSkeleton::kP10GrainSplit, VpSkeleton::kEdgeMap, VpSkeleton::kBandMemo };
			for (int i = 0; i < 3; ++i)
			{
				fws[i]->source = &h;
				fws[i]->id = ids[i];
				fws[i]->forwardCrop = false;
			}
			VpSkeleton::OwnerFill p10Base;
			p10Base.variantAxes = G::VariantOwner::ServedAxes();
			v.Register(VpSkeleton::kP10GrainSplit, VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP10GrainSplit), ForwardFill(p10Base, f10));
			v.Register(VpSkeleton::kEdgeMap, R::kEdgeMapUnit, ForwardFill(R::MakeEdgeMapOwnerFill(0), fEdge));
			v.Register(VpSkeleton::kBandMemo, GB::kBandMemoUnit, ForwardFill(GB::MakeBandMemoOwnerFill(0), fBand));
			const FrameTex& a = w.Frame(kSeqA, Bars::Flat);
			const FrameTex& b = w.Frame(kSeqB, Bars::Noisy);
			const FrameTex& u = w.Frame(kSeqPad, Bars::Flat);
			for (Side* x : { &s, &s2, &h, &v })
			{
				x->Offer(a);
				x->Offer(b);
				x->Offer(u);
			}
			const double thr = DebandRun::Threshold();
			// CF-D A: the test-side oracle of the deleted private crop path (radius 16 = 16 x radiusScale 1 x h / h; split scale =
			// the luma law of VpDebander.cpp: 1080 picture lines -> max(GrainScale(1080), BlockSizeFor(kH) / 16)).
			auto privateOracle = [&](const std::vector<int>& codes) {
				GrainModel::Image img(kW, kH);
				for (int y = 0; y < kH; ++y)
					for (int x = 0; x < kW; ++x)
					{
						const int row = IsBar(y, kBar, kH) ? (y < kBar ? kBar : kH - kBar - 1) : y;
						img.at(x, y) = codes[static_cast<size_t>(row) * kW + x];
					}
				const double scale = (std::max)(GrainPreserve::GrainScale(1080.0), RegionEvidence::BlockSizeFor(kH) / 16.0);
				const GrainModel::Image o = GrainModel::DebandSplit(img, thr, 16.0, scale);
				return std::vector<double>(o.v.begin(), o.v.end());
			};
			auto measure = [&](const std::vector<double>& served, const std::vector<double>& priv, const char* what) {
				double maxDiff = 0.0, sum = 0.0;
				for (int y = kBar; y < kH - kBar; ++y)
					for (int x = 0; x < kW; ++x)
					{
						const double dd = std::fabs(served[static_cast<size_t>(y) * kW + x] - priv[static_cast<size_t>(y) * kW + x]);
						maxDiff = (std::max)(maxDiff, dd);
						sum += dd;
					}
				const double mean = sum / (static_cast<double>(kW) * (kH - 2 * kBar));
				const std::string line = std::string("E3b-M ") + what + ": inside the rect vs the private crop path max " + std::to_string(maxDiff)
					+ " mean " + std::to_string(mean) + " codes (bound = deband threshold " + std::to_string(thr) + ")";
				Logger::WriteMessage(line.c_str());
				Assert::IsTrue(maxDiff <= thr, ExtendedRangeGpuProbe::ToWide(line).c_str());
			};

			// 1. Debander, P10 + kEdgeMap crop variants served (S) vs the private crop path (V).
			DebandRun dS(w.gpu), dV(w.gpu);
			const std::vector<double> outS = dS.Apply(w, s, Letterboxed(a.luma), kSeqA);
			const std::vector<double> outV = dV.Apply(w, v, Letterboxed(a.luma), kSeqA);
			Assert::AreEqual(1ull, dS.mod.EdgeMapHits(), ExtendedRangeGpuProbe::ToWide("S kEdgeMap: " + dS.mod.LastEdgeMapFallback()).c_str());
			Assert::AreEqual(uint64_t(1), s.p10.Computes(), L"S: the P10 crop variant was computed for the debander");
			Assert::AreEqual(0ull, dV.mod.EdgeMapHits(), L"control: V took the private path (no shared kEdgeMap)");
			Assert::IsTrue(fEdge.cropAsks >= 1 && f10.cropAsks >= 1, L"control: V's readers asked crop keys and were declined");
			Assert::AreEqual(0, BarChanges(outS, a.codes), L"served: bars byte-exact");
			Assert::AreEqual(0, BarChanges(outV, a.codes), L"private: bars byte-exact");
			Assert::IsTrue(PictureChanges(outS, a.codes) > 0, L"control: the served picture was debanded");
			Assert::AreEqual(0, PictureChanges(outV, a.codes), L"V (crop variants declined): the debander pauses, picture unchanged");
			measure(outS, privateOracle(a.codes), "debander P10 + kEdgeMap (vs the private-path oracle)");

			// Compute-once per (frame, rect): a second reader of the same frame reuses every crop product.
			const uint64_t edgeFills = s.Fills(VpSkeleton::kEdgeMap);
			DebandRun dS2nd(w.gpu);
			const std::vector<double> outS2nd = dS2nd.Apply(w, s, Letterboxed(a.luma), kSeqA);
			Assert::AreEqual(edgeFills, s.Fills(VpSkeleton::kEdgeMap), L"compute-once: kEdgeMap crop reused by the second reader");
			Assert::AreEqual(uint64_t(1), s.p10.Computes(), L"compute-once: P10 crop reused by the second reader");
			Assert::IsTrue(outS2nd == outS, L"the second reader sees the same picture");

			// Never read outside: perturbed bars leave the picture unchanged (control: the plain kEdgeMap does see them).
			DebandRun dSb(w.gpu);
			const std::vector<double> outSb = dSb.Apply(w, s, Letterboxed(b.luma), kSeqB);
			int insideDiff = 0;
			for (int y = kBar; y < kH - kBar; ++y)
				for (int x = 0; x < kW; ++x)
					insideDiff += outSb[static_cast<size_t>(y) * kW + x] != outS[static_cast<size_t>(y) * kW + x] ? 1 : 0;
			Assert::AreEqual(0, insideDiff, L"perturbed bars: the debanded picture is unchanged (no product read outside the rect)");
			Assert::AreEqual(0, BarChanges(outSb, b.codes), L"perturbed bars: byte-exact");
			const std::vector<float> plainA = Floats(w.gpu, TexOf(s.Get(VpSkeleton::kEdgeMap, kSeqA, VK{})));
			const std::vector<float> plainB = Floats(w.gpu, TexOf(s.Get(VpSkeleton::kEdgeMap, kSeqB, VK{})));
			Assert::IsTrue(RowDiffs(plainA, plainB, kBar) > 0, L"control: the bars of B are a perturbation an unclamped product sees");

			// 2. Debander, kBandMemo + kEdgeMap crop variants served (S2, no P10) vs the private crop path (V).
			DebandRun dS2(w.gpu), dV2(w.gpu);
			const std::vector<double> outS2 = dS2.Apply(w, s2, Letterboxed(a.luma), kSeqA);
			const std::vector<double> outV2 = dV2.Apply(w, v, Letterboxed(a.luma), kSeqA);
			Assert::AreEqual(1ull, dS2.mod.BandMemoHits(), ExtendedRangeGpuProbe::ToWide("S2 kBandMemo: " + dS2.mod.LastBandMemoFallback()).c_str());
			Assert::AreEqual(0, BarChanges(outS2, a.codes), L"served (band): bars byte-exact");
			Assert::AreEqual(0, PictureChanges(outV2, a.codes), L"V (crop variants declined): the debander pauses, picture unchanged");
			measure(outS2, privateOracle(a.codes), "debander kBandMemo + kEdgeMap (vs the private-path oracle)");

			// 3. Detail pulse: kBandMemo crop served (S) vs private (V); bars as the source.
			PulseRun pS(w.gpu), pV(w.gpu);
			const std::vector<double> pulseS = pS.Apply(w, s, a.luma, kSeqA, true);
			const std::vector<double> pulseV = pV.Apply(w, v, a.luma, kSeqA, true);
			Assert::AreEqual(1ull, pS.mod.BandMemoHits(), ExtendedRangeGpuProbe::ToWide("pulse kBandMemo: " + pS.mod.LastBandMemoFallback()).c_str());
			Assert::AreEqual(0ull, pV.mod.BandMemoHits(), L"control: the private pulse path read no shared band");
			Assert::AreEqual(0, BarChanges(pulseS, a.codes), L"pulse served: bars as the source");
			Assert::AreEqual(0, BarChanges(pulseV, a.codes), L"pulse private: bars as the source");
			measure(pulseS, pulseV, "detail pulse kBandMemo");

			// 4. Uncropped frames: bit-identical to the c9a7edae8-equivalent owner set, and no crop key asked.
			const int asks10 = f10.cropAsks, asksEdge = fEdge.cropAsks, asksBand = fBand.cropAsks;
			DebandRun uS(w.gpu), uV(w.gpu);
			const std::vector<double> fullS = uS.Apply(w, s, LumaFrame(u.luma), kSeqPad);
			const std::vector<double> fullV = uV.Apply(w, v, LumaFrame(u.luma), kSeqPad);
			Assert::IsTrue(fullS == fullV, L"uncropped frame: bit-identical to the c9a7edae8-equivalent owner set");
			Assert::IsTrue(uV.mod.EdgeMapHits() == 1ull && uS.mod.EdgeMapHits() == 1ull, L"control: both uncropped runs read the shared kEdgeMap");
			PulseRun upS(w.gpu), upV(w.gpu);
			Assert::IsTrue(upS.Apply(w, s, u.luma, kSeqPad, false) == upV.Apply(w, v, u.luma, kSeqPad, false),
				L"uncropped picture: the detail pulse is bit-identical to the c9a7edae8-equivalent owner set");
			Assert::IsTrue(f10.cropAsks == asks10 && fEdge.cropAsks == asksEdge && fBand.cropAsks == asksBand,
				L"uncropped frames ask no crop key (no new key, the lane / plain spot path unchanged)");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(BandMemoHalfOddLetterboxAndViaPlanesZeroBarBleed)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BandMemoHalfOddLetterboxAndViaPlanesZeroBarBleed)
		{
			// GSP-01: CropText compile-error guard when 0 replacement sites match + active-crop 2x2 box clamping for odd-straddling
			// Stage::Half letterbox (both stage-0 YCbCr luma and viaPlanes 1-plane RGB).
			const std::string unmatched = GB::Detail::CropText("void main() { int x = 1; }");
			Assert::IsTrue(unmatched.find("no clamp/store site matched") != std::string::npos,
				L"GSP-01 negative control: CropText appends error directive when no clamp/store site matches");
			const std::string matched = GB::Detail::CropText(BM::AcrossBodyGlsl());
			Assert::IsTrue(matched.find("no clamp/store site matched") == std::string::npos,
				L"GSP-01: CropText matches AcrossBodyGlsl without error directive");

			World w;
			Assert::IsTrue(w.Create(), L"WARP D3D11 device");
			constexpr int kOddBar = 15;   // full active rows [15, 113) -> straddles half-rows hy = 7 (rows 14,15) and hy = 56 (rows 112,113)
			G::ActiveRect oddFullRect;
			oddFullRect.x0 = 0;
			oddFullRect.y0 = kOddBar;
			oddFullRect.x1 = kW;
			oddFullRect.y1 = kH - kOddBar;
			G::ActiveRect oddHalfRect;
			oddHalfRect.x0 = 0;
			oddHalfRect.y0 = kOddBar / 2;            // 7
			oddHalfRect.x1 = kW / 2;                 // 128
			oddHalfRect.y1 = (kH - kOddBar + 1) / 2; // 57

			auto makeOddLetterboxCodes = [&](int barCode) {
				std::vector<int> c(static_cast<size_t>(kW) * kH, barCode);
				std::mt19937 rng(177u);
				std::normal_distribution<double> grain(0.0, 2.0);
				for (int y = kOddBar; y < kH - kOddBar; ++y)
					for (int x = 0; x < kW; ++x)
					{
						const double ramp = 320.0 + 3.0 * (x / 8);
						const double tex = ((x + y) % 2) ? 5.0 : -5.0;
						c[static_cast<size_t>(y) * kW + x] = static_cast<int>(std::lround(ramp + tex + grain(rng)));
					}
				return c;
			};

			const std::vector<int> codesDark = makeOddLetterboxCodes(40);
			const std::vector<int> codesBright = makeOddLetterboxCodes(980);
			constexpr uint64_t kSeqOddDark = 6101u, kSeqOddBright = 6102u, kSeqRgbDark = 6103u, kSeqRgbBright = 6104u;
			const FrameTex& fDark = w.FrameOf(kSeqOddDark, codesDark, kW, kH, oddFullRect);
			const FrameTex& fBright = w.FrameOf(kSeqOddBright, codesBright, kW, kH, oddFullRect);

			Side& s = w.AddSide();
			s.ServeHalfLuma();
			s.ServeBandMemo();
			s.Offer(fDark);
			s.Offer(fBright);

			BM::BandKey hk;
			hk.resolution = BM::Stage::Half;
			hk.width = kW / 2;
			hk.height = kH / 2;
			hk.sigmaPx = 1.8;
			hk.law = BM::Law::Taps;
			hk.edge = VpUnit::BandFromBase::EdgeMode::Replicate;
			const VK halfPlain = BM::ToVariant(hk);
			const VK halfCrop = GB::BandMemoVariantFor(hk, oddHalfRect);

			const VpSkeleton::AcquireResult rDark = s.Get(VpSkeleton::kBandMemo, kSeqOddDark, halfCrop);
			const VpSkeleton::AcquireResult rBright = s.Get(VpSkeleton::kBandMemo, kSeqOddBright, halfCrop);
			Assert::IsTrue(rDark.Ok() && TexOf(rDark) != nullptr && rBright.Ok() && TexOf(rBright) != nullptr,
				L"GSP-01: odd-cropped Stage::Half kBandMemo served");
			Assert::IsTrue(TexOf(rDark)->params.w == kW / 2 && TexOf(rDark)->params.h == kH / 2,
				L"GSP-01: Stage::Half crop product is whole-half-plane sized");

			const std::vector<float> vDark = Floats(w.gpu, TexOf(rDark));
			const std::vector<float> vBright = Floats(w.gpu, TexOf(rBright));
			int outNz = 0, inNz = 0;
			for (int hy = 0; hy < kH / 2; ++hy)
				for (int hx = 0; hx < kW / 2; ++hx)
				{
					const bool inside = hy >= oddHalfRect.y0 && hy < oddHalfRect.y1;
					const bool nz = vDark[static_cast<size_t>(hy) * (kW / 2) + hx] != 0.0f;
					outNz += (!inside && nz) ? 1 : 0;
					inNz += (inside && nz) ? 1 : 0;
				}
			Assert::AreEqual(0, outNz, L"GSP-01: exactly 0 outside half crop rect");
			Assert::IsTrue(inNz > 0, L"GSP-01: non-zero inside half crop rect");
			Assert::IsTrue(vDark == vBright, L"GSP-01: odd letterbox bars (40 vs 980) cause zero bleed into Stage::Half crop product");

			// Negative control: uncropped Stage::Half reads unclamped kP1HalfLuma where hy = 7 averages bar row 14 with row 15.
			const std::vector<float> pDark = Floats(w.gpu, TexOf(s.Get(VpSkeleton::kBandMemo, kSeqOddDark, halfPlain)));
			const std::vector<float> pBright = Floats(w.gpu, TexOf(s.Get(VpSkeleton::kBandMemo, kSeqOddBright, halfPlain)));
			int boundaryDiffs = 0;
			for (int hx = 0; hx < kW / 2; ++hx)
				boundaryDiffs += pDark[static_cast<size_t>(oddHalfRect.y0) * (kW / 2) + hx]
					!= pBright[static_cast<size_t>(oddHalfRect.y0) * (kW / 2) + hx] ? 1 : 0;
			Assert::IsTrue(boundaryDiffs > 0, L"negative control: uncropped Stage::Half sees odd-straddling bar perturbation on hy=7");

			// viaPlanes (1-plane RGB) Stage::Half crop clamping: green channel (plane=1) also clamps 2x2 box to active crop.
			auto uploadRgba16 = [&](const std::vector<int>& gCodes) -> pl_tex {
				std::vector<uint16_t> rgba(static_cast<size_t>(kW) * kH * 4u, 0u);
				for (size_t i = 0; i < gCodes.size(); ++i)
				{
					const uint16_t raw = static_cast<uint16_t>(gCodes[i] << 6);
					rgba[i * 4u + 0u] = raw;
					rgba[i * 4u + 1u] = raw;
					rgba[i * 4u + 2u] = raw;
					rgba[i * 4u + 3u] = 65535u;
				}
				pl_tex_params tp{};
				tp.w = kW;
				tp.h = kH;
				tp.format = pl_find_named_fmt(w.gpu, "rgba16");
				Assert::IsNotNull(tp.format, L"rgba16 format");
				tp.sampleable = true;
				tp.blit_src = true;
				tp.initial_data = rgba.data();
				pl_tex t = pl_tex_create(w.gpu, &tp);
				Assert::IsNotNull(t, L"rgba16 upload");
				return t;
			};

			struct RgbaGuard
			{
				pl_gpu g = nullptr;
				pl_tex a = nullptr, b = nullptr;
				~RgbaGuard()
				{
					if (g && a) pl_tex_destroy(g, &a);
					if (g && b) pl_tex_destroy(g, &b);
				}
			} rgbTex;
			rgbTex.g = w.gpu;
			rgbTex.a = uploadRgba16(codesDark);
			rgbTex.b = uploadRgba16(codesBright);

			auto offerRgb = [&](uint64_t seq, pl_tex tex) {
				Vpv::Capture::SourcePlaneSet set;
				set.seq = seq;
				set.planes = 1;
				set.rgb = true;
				set.tex[0] = tex;
				set.components[0] = 4;
				set.componentMapping[0][0] = 0;
				set.componentMapping[0][1] = 1;
				set.componentMapping[0][2] = 2;
				set.componentMapping[0][3] = 3;
				set.repr.sys = PL_COLOR_SYSTEM_RGB;
				set.repr.levels = PL_COLOR_LEVELS_FULL;
				set.crop = { 0.0f, static_cast<float>(kOddBar), static_cast<float>(kW), static_cast<float>(kH - kOddBar) };
				set.sourceBits = 10;
				set.origin = "gsp-01 rgb odd crop test";
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&s.hostTag, set), L"RGB P13 offer");
			};
			offerRgb(kSeqRgbDark, rgbTex.a);
			offerRgb(kSeqRgbBright, rgbTex.b);

			BM::BandKey rgbHk = hk;
			rgbHk.plane = 1;   // Green channel
			const VK rgbHalfCrop = GB::BandMemoVariantFor(rgbHk, oddHalfRect);
			const VpSkeleton::AcquireResult rgbDarkRes = s.Get(VpSkeleton::kBandMemo, kSeqRgbDark, rgbHalfCrop);
			const VpSkeleton::AcquireResult rgbBrightRes = s.Get(VpSkeleton::kBandMemo, kSeqRgbBright, rgbHalfCrop);
			Assert::IsTrue(rgbDarkRes.Ok() && rgbBrightRes.Ok(), L"GSP-01: viaPlanes RGB Stage::Half crop served");
			Assert::IsTrue(Floats(w.gpu, TexOf(rgbDarkRes)) == Floats(w.gpu, TexOf(rgbBrightRes)),
				L"GSP-01: viaPlanes RGB Stage::Half crop clamps 2x2 box to active crop with zero bar bleed");
			s.memo->ReleaseGpuSpots();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(BandMemoRadiusCapAndNanInputIsolation)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BandMemoRadiusCapAndNanInputIsolation)
		{
			// GSP-06 (kMaxBandMemoRadius = 256 visible decline on GPU & CPU) + GSP-05 (NaN/Inf source texel isolation in BandMemoFill).
			World w;
			Assert::IsTrue(w.Create(), L"WARP D3D11 device");
			Side& s = w.AddSide();
			s.ServeHalfLuma();
			s.ServeBandMemo();
			Assert::IsTrue(s.memo->RegisterOwnerFill(VpSkeleton::kBandMemo, VpSkeleton::AcquireForm::Cpu,
				GB::kBandMemoUnit, GB::MakeBandMemoCpuOwnerFill(s.band)) == Reg::Registered, L"CPU kBandMemo registered");

			static constexpr int kSmallW = 64, kSmallH = 64;
			VpSkeleton::OwnerFill cpuP13;
			cpuP13.frameScoped = true;
			cpuP13.renderThreadOnly = false;
			cpuP13.fill = [](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				std::vector<float> luma(static_cast<size_t>(kSmallW) * kSmallH, 0.5f);
				out.bytes.resize(luma.size() * sizeof(float));
				std::memcpy(out.bytes.data(), luma.data(), out.bytes.size());
				return true;
			};
			Assert::IsTrue(s.memo->RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Cpu,
				Vpv::Capture::SourcePlanes::kUnit, std::move(cpuP13)) == Reg::Registered, L"CPU P13 stub registered");

			const std::vector<int> cleanCodes(static_cast<size_t>(kSmallW) * kSmallH, 512);
			constexpr uint64_t kSeqClean = 6201u, kSeqNanLuma = 6202u, kSeqNanRgb = 6203u;
			const FrameTex& fClean = w.FrameOf(kSeqClean, cleanCodes, kSmallW, kSmallH, G::ActiveRect{});
			s.Offer(fClean);

			auto checkOverCapDecline = [&](const BM::BandKey& overKey, const wchar_t* label) {
				const VK vk = BM::ToVariant(overKey);
				const VpSkeleton::AcquireResult rg = s.memo->Acquire(VpSkeleton::kBandMemo, kSeqClean, VpSkeleton::AcquireForm::Gpu, vk);
				Assert::IsFalse(rg.Ok(), label);
				const std::string gpuCause = s.memo->LastCause(VpSkeleton::kBandMemo);
				Assert::IsTrue(gpuCause.find("256 px") != std::string::npos,
					ExtendedRangeGpuProbe::ToWide("GPU decline cause: " + gpuCause).c_str());
				const VpSkeleton::AcquireResult rc = s.memo->Acquire(VpSkeleton::kBandMemo, kSeqClean, VpSkeleton::AcquireForm::Cpu, vk);
				Assert::IsFalse(rc.Ok(), label);
				const std::string fb = GB::FallbackLine(std::string(),
					s.band->declines.load(), s.band->LastDecline(), s.band->lastDeclined.load());
				Assert::IsTrue(fb.find(GB::kBandMemoFallbackId) != std::string::npos && fb.find("256 px") != std::string::npos,
					ExtendedRangeGpuProbe::ToWide("FallbackLine: " + fb).c_str());
			};

			BM::BandKey overTaps;
			overTaps.resolution = BM::Stage::Full;
			overTaps.width = kSmallW;
			overTaps.height = kSmallH;
			overTaps.sigmaPx = 100.0;   // radius = ceil(3 * 100) = 300 > 256
			overTaps.law = BM::Law::Taps;
			overTaps.edge = VpUnit::BandFromBase::EdgeMode::Replicate;
			checkOverCapDecline(overTaps, L"GSP-06: Taps sigma=100 (R=300 > 256) must visibly decline");

			BM::BandKey hugeTaps = overTaps;
			hugeTaps.sigmaPx = 1.0e6;   // inside codec (<= 4e6), rejected by ExceedsMaxBandRadius before TapsOf allocation
			checkOverCapDecline(hugeTaps, L"GSP-06: Taps sigma=1e6 must decline before allocating multi-MB taps");

			BM::BandKey overLow = overTaps;
			overLow.law = BM::Law::Low;
			overLow.sigmaPx = 200.0;    // Low radius = 372 > 256
			checkOverCapDecline(overLow, L"GSP-06: Low sigma=200 (R=372 > 256) must visibly decline");

			// In-cap positive control: sigma = 85.0 -> radius = 255 <= 256 succeeds on both GPU and CPU and clears lastDeclined.
			BM::BandKey okTaps = overTaps;
			okTaps.sigmaPx = 85.0;
			const VK okVk = BM::ToVariant(okTaps);
			Assert::IsTrue(s.memo->Acquire(VpSkeleton::kBandMemo, kSeqClean, VpSkeleton::AcquireForm::Gpu, okVk).Ok(),
				L"GSP-06 control: radius 255 <= 256 succeeds on GPU");
			Assert::IsTrue(s.memo->Acquire(VpSkeleton::kBandMemo, kSeqClean, VpSkeleton::AcquireForm::Cpu, okVk).Ok(),
				L"GSP-06 control: radius 255 <= 256 succeeds on CPU");
			Assert::IsFalse(s.band->lastDeclined.load(), L"GSP-06 control: successful fill clears lastDeclined");

			// GSP-05: Plant quiet_NaN and +Inf in R32F / RGBA32F float source textures; verify zero NaN/Inf blooming in Full and Half outputs.
			std::vector<float> nanLuma(static_cast<size_t>(kSmallW) * kSmallH, 0.5f);
			nanLuma[20u * kSmallW + 20u] = std::numeric_limits<float>::quiet_NaN();
			nanLuma[44u * kSmallW + 44u] = std::numeric_limits<float>::infinity();

			std::vector<float> nanRgba(static_cast<size_t>(kSmallW) * kSmallH * 4u, 0.5f);
			nanRgba[(20u * kSmallW + 20u) * 4u + 0u] = std::numeric_limits<float>::quiet_NaN();
			nanRgba[(44u * kSmallW + 44u) * 4u + 0u] = -std::numeric_limits<float>::infinity();

			struct FloatTexGuard
			{
				pl_gpu g = nullptr;
				pl_tex r32 = nullptr, rgba32 = nullptr;
				~FloatTexGuard()
				{
					if (g && r32) pl_tex_destroy(g, &r32);
					if (g && rgba32) pl_tex_destroy(g, &rgba32);
				}
			} fg;
			fg.g = w.gpu;
			{
				pl_tex_params tp{};
				tp.w = kSmallW;
				tp.h = kSmallH;
				tp.format = pl_find_named_fmt(w.gpu, "r32f");
				Assert::IsNotNull(tp.format, L"r32f format");
				tp.sampleable = true;
				tp.blit_src = true;
				tp.initial_data = nanLuma.data();
				fg.r32 = pl_tex_create(w.gpu, &tp);
				Assert::IsNotNull(fg.r32, L"r32f upload");

				pl_tex_params rp = tp;
				rp.format = pl_find_named_fmt(w.gpu, "rgba32f");
				Assert::IsNotNull(rp.format, L"rgba32f format");
				rp.initial_data = nanRgba.data();
				fg.rgba32 = pl_tex_create(w.gpu, &rp);
				Assert::IsNotNull(fg.rgba32, L"rgba32f upload");
			}

			{
				Vpv::Capture::SourcePlaneSet set;
				set.seq = kSeqNanLuma;
				set.planes = 1;
				set.rgb = false;
				set.tex[0] = fg.r32;
				set.components[0] = 1;
				set.repr.sys = PL_COLOR_SYSTEM_BT_709;
				set.repr.levels = PL_COLOR_LEVELS_LIMITED;
				set.sourceBits = 10;
				set.origin = "gsp-05 nan luma test";
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&s.hostTag, set), L"NaN R32F P13 offer");
			}
			{
				Vpv::Capture::SourcePlaneSet set;
				set.seq = kSeqNanRgb;
				set.planes = 1;
				set.rgb = true;
				set.tex[0] = fg.rgba32;
				set.components[0] = 4;
				set.componentMapping[0][0] = 0;
				set.componentMapping[0][1] = 1;
				set.componentMapping[0][2] = 2;
				set.componentMapping[0][3] = 3;
				set.repr.sys = PL_COLOR_SYSTEM_RGB;
				set.repr.levels = PL_COLOR_LEVELS_FULL;
				set.sourceBits = 10;
				set.origin = "gsp-05 nan rgb half test";
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&s.hostTag, set), L"NaN RGBA32F P13 offer");
			}

			BM::BandKey nanFull = overTaps;
			nanFull.sigmaPx = 3.0;   // radius 9 -> exercises shared-memory tiled across & down
			const VpSkeleton::AcquireResult rNanFull = s.Get(VpSkeleton::kBandMemo, kSeqNanLuma, BM::ToVariant(nanFull));
			Assert::IsTrue(rNanFull.Ok() && TexOf(rNanFull) != nullptr, L"GSP-05: Full R32F band with NaN/Inf input served");
			const std::vector<float> fNanFull = Floats(w.gpu, TexOf(rNanFull));
			int nonFiniteFull = 0;
			for (float v : fNanFull)
				nonFiniteFull += std::isfinite(v) ? 0 : 1;
			Assert::AreEqual(0, nonFiniteFull, L"GSP-05: zero NaN/Inf texels in Stage::Full kBandMemo output");
			Assert::IsTrue(std::fabs(fNanFull[2u * kSmallW + 2u] - 0.5f) <= 1e-5f, L"GSP-05: uncorrupted region stays 0.5");
			Assert::IsTrue(fNanFull[20u * kSmallW + 20u] < 0.5f, L"GSP-05: NaN texel sanitized to 0.0 instead of blooming NaN");

			BM::BandKey nanHalf;
			nanHalf.resolution = BM::Stage::Half;
			nanHalf.plane = 0;
			nanHalf.width = kSmallW / 2;
			nanHalf.height = kSmallH / 2;
			nanHalf.sigmaPx = 2.0;
			nanHalf.law = BM::Law::Taps;
			nanHalf.edge = VpUnit::BandFromBase::EdgeMode::Replicate;
			const VpSkeleton::AcquireResult rNanHalf = s.Get(VpSkeleton::kBandMemo, kSeqNanRgb, BM::ToVariant(nanHalf));
			Assert::IsTrue(rNanHalf.Ok() && TexOf(rNanHalf) != nullptr, L"GSP-05: HalfBoxPass + band with NaN/Inf input served");
			const std::vector<float> fNanHalf = Floats(w.gpu, TexOf(rNanHalf));
			int nonFiniteHalf = 0;
			for (float v : fNanHalf)
				nonFiniteHalf += std::isfinite(v) ? 0 : 1;
			Assert::AreEqual(0, nonFiniteHalf, L"GSP-05: zero NaN/Inf texels in HalfBoxPass + Stage::Half kBandMemo output");
			s.memo->ReleaseGpuSpots();
		}
	};
}
