// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-REPAIR E3b red tests, P11 / P12 half (prepair-e3b-api.md + INTEGRATOR DECISIONS): the crop variants of kP11RegionBlockStats and
// kP12LightLevel, their readers on letterboxed frames and the stamp check. kEdgeMap / GPU kBandMemo / the measured picture path are
// in grain_split/tests/CropVariantE3bTests.cpp.
// ASSUMED NAMES (the contract pins the builders' signatures and "namespace of each producer" but not the P11/P12 owner header or its
// registration; resolved here, the integrator aligns them with the blue slice if they differ):
//   #include <VP-V/modules/input/source_analysis/lane/RegionCropOwner.h>
//   VpLaneProducts::P11VariantFor(int w, int h, const GrainSplit::Gpu::ActiveRect&)   (luma pixels; full rect -> no crop axis)
//   VpLaneProducts::P12VariantFor(int w, int h, const GrainSplit::Gpu::ActiveRect&)
//   VpLaneProducts::RegionCropOwner{}.Register(VpSkeleton::SkeletonMemo&, int lumaW, int lumaH) -> Registration
//       (the GPU owner fills of the P11 and P12 crop variants; P12's is computed from the crop P11 of the same rect).
// Products are read through the readers' existing accessors (ExtractP11BandTextures for re_s2 / re_s4; the debander's
// textureSet / view / resource form for P12), so no product struct is assumed.
//   E3b-K11  builders: a full rect adds no crop axis; crop fields == rect; RectOfKey inverts them.
//   E3b-P11  owner: grid RECT-anchored (ceil(rectW / B) x ceil(rectH / B), never the frame grid), re_s4 in_pic = 1 on every cell,
//            bands bound; perturbed bars -> same bytes (control: a rect reaching into the bars sees them); compute-once; P12 from
//            the same rect's P11 (no second P11), rect-anchored, bar-blind, compute-once.
//   E3b-R11  readers: the debander takes P10 + P11 (GrainGuardHits), P12 (JndHits) and kEdgeMap crop variants; DetailPulse the P11
//            crop variant (P11EnergyHits); one P11 compute serves both readers; bars byte-exact.
//   E3b-S11  stamp: a P11 / P12 made under another rect is declined visibly (control: same rect forwarded = hit).
// RED at the current base by construction (the header and names above do not exist).
#include "pch.h"
#include <VP-V/tests/support/CropVariantE3bRig.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuProducts.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuRegionKernel.h>
#include <VP-V/modules/input/source_analysis/lane/RegionCropOwner.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>

namespace VideoProcessorTest
{
	namespace
	{
		namespace LP = VpLaneProducts;

		constexpr int kOddBar = 13;   // a rect edge off the block lattice (13 is not a multiple of B = 8)

		G::ActiveRect OddRect()
		{
			G::ActiveRect r;
			r.x0 = 0;
			r.y0 = kOddBar;
			r.x1 = kW;
			r.y1 = kH - kOddBar;
			return r;
		}

		// The P12 texture as the debander reads it (lane texture set, else view, else resource).
		pl_tex P12Tex(const VpSkeleton::AcquireResult& r)
		{
			if (!r.Ok() || !r.gpu.Valid())
				return nullptr;
			if (r.gpu.textureSet != nullptr && r.gpu.index >= 0)
			{
				const auto* set = static_cast<const LP::GpuProductTextures*>(r.gpu.textureSet);
				const size_t i = static_cast<size_t>(r.gpu.index);
				return r.gpu.ringSlot ? set->Ring(i, 0) : set->Live(i, 0);
			}
			return static_cast<pl_tex>(r.gpu.view != nullptr ? r.gpu.view : r.gpu.resource);
		}

		// A side with P13, the half plane, P10 (E3a owner) and the P11 / P12 crop owner.
		struct RegionSide
		{
			Side* side = nullptr;
			LP::RegionCropOwner owner;
			void Init(World& w)
			{
				side = &w.AddSide();
				side->ServeHalfLuma();
				side->ServeP10();
				Assert::IsTrue(owner.Register(*side->memo, kW, kH) == Reg::Registered, L"P11 / P12 crop owner registered");
			}
		};

		struct P11Bytes
		{
			int gw = 0, gh = 0;
			bool hasBands = false;
			std::vector<uint8_t> s2, s4;
		};

		P11Bytes ReadP11(World& w, Side& s, uint64_t seq, const G::ActiveRect& rect)
		{
			const VpSkeleton::AcquireResult r = s.Get(VpSkeleton::kP11RegionBlockStats, seq, LP::P11VariantFor(kW, kH, rect));
			Assert::IsTrue(r.Ok(), ExtendedRangeGpuProbe::ToWide("P11 crop: " + s.memo->LastCause(VpSkeleton::kP11RegionBlockStats)).c_str());
			const LP::P11BandTextures t = LP::ExtractP11BandTextures(r);
			Assert::IsTrue(t.s2 != nullptr && t.s4 != nullptr, L"P11 crop: re_s2 and re_s4 served");
			Assert::IsTrue(t.s2->params.w == t.s4->params.w && t.s2->params.h == t.s4->params.h, L"P11 crop: one grid");
			P11Bytes b;
			b.gw = t.s2->params.w;
			b.gh = t.s2->params.h;
			b.hasBands = t.hasBands;
			b.s2 = RawBytes(w.gpu, t.s2);
			b.s4 = RawBytes(w.gpu, t.s4);
			return b;
		}

		std::vector<uint8_t> ReadP12(World& w, Side& s, uint64_t seq, const G::ActiveRect& rect, int* gw, int* gh)
		{
			const VpSkeleton::AcquireResult r = s.Get(VpSkeleton::kP12LightLevel, seq, LP::P12VariantFor(kW, kH, rect));
			const pl_tex t = P12Tex(r);
			Assert::IsNotNull(t, ExtendedRangeGpuProbe::ToWide("P12 crop: " + s.memo->LastCause(VpSkeleton::kP12LightLevel)).c_str());
			*gw = t->params.w;
			*gh = t->params.h;
			return RawBytes(w.gpu, t);
		}
	}

	TEST_CLASS(RegionCropOwnerE3bTests)
	{
	public:
		TEST_METHOD(P11AndP12KeyBuildersDropAFullRectAndCarryTheCropRect)
		{
			// E3b-K11 (no device).
			const G::ActiveRect zeros{};
			const G::ActiveRect full{ 0, 0, kW, kH };
			const G::ActiveRect r = LetterboxRect();
			const G::ActiveRect inset{ 8, 20, 200, 100 };
			const VK p11Full = LP::P11VariantFor(kW, kH, zeros);
			const VK p12Full = LP::P12VariantFor(kW, kH, zeros);
			Assert::IsTrue(!p11Full.HasCrop() && NoCropFields(p11Full), L"P11: zeros add no crop axis");
			Assert::IsTrue(!p12Full.HasCrop() && NoCropFields(p12Full), L"P12: zeros add no crop axis");
			Assert::IsTrue(LP::P11VariantFor(kW, kH, full) == p11Full, L"P11: (0, 0, w, h) is the plain key");
			Assert::IsTrue(LP::P12VariantFor(kW, kH, full) == p12Full, L"P12: (0, 0, w, h) is the plain key");
			const VK p11Crop = LP::P11VariantFor(kW, kH, r);
			const VK p12Crop = LP::P12VariantFor(kW, kH, r);
			Assert::IsTrue(p11Crop.HasCrop() && CropIs(p11Crop, 0, kBar, kW, kH - 2 * kBar), L"P11: crop fields == rect");
			Assert::IsTrue(p12Crop.HasCrop() && CropIs(p12Crop, 0, kBar, kW, kH - 2 * kBar), L"P12: crop fields == rect");
			Assert::IsFalse(p11Crop == p11Full, L"P11 control: the crop key is another spot");
			Assert::IsFalse(p12Crop == p12Full, L"P12 control: the crop key is another spot");
			Assert::IsTrue(CropIs(LP::P11VariantFor(kW, kH, inset), 8, 20, 192, 80), L"P11: a rect off the origin");
			Assert::IsTrue(CropIs(LP::P12VariantFor(kW, kH, inset), 8, 20, 192, 80), L"P12: a rect off the origin");
			Assert::IsTrue(SameRect(G::RectOfKey(p11Crop, kW, kH), r) && SameRect(G::RectOfKey(p12Crop, kW, kH), r), L"RectOfKey inverts both");
			Assert::IsTrue(SameRect(G::RectOfKey(p11Full, kW, kH), zeros), L"RectOfKey: no crop -> zeros");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(P11AndP12CropVariantsAreRectAnchoredReadNothingOutsideAndAreComputedOnce)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P11AndP12CropVariantsAreRectAnchoredReadNothingOutsideAndAreComputedOnce)
		{
			// E3b-P11. Two memos (fresh owners, so no temporal state of one frame reaches the other) see the same picture under the
			// same seq: flat bars on X, noisy bars on Y.
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			RegionSide x, y;
			x.Init(w);
			y.Init(w);
			x.side->Offer(w.Frame(kSeqA, Bars::Flat));
			y.side->Offer(w.Frame(kSeqA, Bars::Noisy));
			const G::ActiveRect r = OddRect();
			const int B = RegionEvidence::BlockSizeFor(kH);
			Assert::AreEqual(B, RegionEvidence::BlockSizeFor(r.y1 - r.y0), L"precondition: B is the same for the frame and the rect heights");
			const int gw = (r.x1 - r.x0 + B - 1) / B, gh = (r.y1 - r.y0 + B - 1) / B;
			const RegionEvidence::Grid frameGrid = RegionEvidence::MakeGrid(kW, kH, B);
			Assert::IsTrue(frameGrid.gh != gh, L"precondition: the frame grid and the rect grid differ (the anchoring is observable)");

			const P11Bytes a = ReadP11(w, *x.side, kSeqA, r);
			Assert::IsTrue(a.gw == gw && a.gh == gh, L"P11 grid = ceil(rectW / B) x ceil(rectH / B) (rect-anchored)");
			Assert::IsTrue(a.hasBands, L"P11 crop: computed with the P10 (crop) bands bound");
			std::vector<float> s4(a.s4.size() / sizeof(float));
			std::memcpy(s4.data(), a.s4.data(), a.s4.size());
			Assert::AreEqual(static_cast<size_t>(4 * gw * gh), s4.size(), L"re_s4 is rgba32f");
			int notInPic = 0;
			for (size_t c = 0; c < s4.size(); c += 4)
				notInPic += s4[c] != 1.0f ? 1 : 0;
			Assert::AreEqual(0, notInPic, L"re_s4 in_pic = 1 on every cell (no cell outside the rect exists)");

			const uint64_t p11Fills = x.side->Fills(VpSkeleton::kP11RegionBlockStats);
			const P11Bytes again = ReadP11(w, *x.side, kSeqA, r);
			Assert::AreEqual(p11Fills, x.side->Fills(VpSkeleton::kP11RegionBlockStats), L"P11 compute-once per (frame, rect)");
			Assert::IsTrue(again.s2 == a.s2, L"the same product");

			const P11Bytes b = ReadP11(w, *y.side, kSeqA, r);
			Assert::IsTrue(b.s2 == a.s2 && b.s4 == a.s4, L"P11: perturbed bars leave the crop product unchanged");
			// Negative control: a rect reaching 8 rows into the bars (still a crop) sees the perturbation.
			const G::ActiveRect reach{ 0, kBar - 8, kW, kH - kBar + 8 };
			const P11Bytes ra = ReadP11(w, *x.side, kSeqA, reach);
			const P11Bytes rb = ReadP11(w, *y.side, kSeqA, reach);
			Assert::IsFalse(ra.s2 == rb.s2 && ra.s4 == rb.s4, L"control: a P11 whose rect includes bar rows sees the bars");
			Assert::AreEqual(p11Fills + 1, x.side->Fills(VpSkeleton::kP11RegionBlockStats), L"control: another rect is one more P11 fill");

			// P12 from the same rect's P11: no second P11, rect-anchored, bar-blind, compute-once.
			int qw = 0, qh = 0;
			const uint64_t p11Before = x.side->Fills(VpSkeleton::kP11RegionBlockStats);
			const std::vector<uint8_t> la = ReadP12(w, *x.side, kSeqA, r, &qw, &qh);
			Assert::AreEqual(p11Before, x.side->Fills(VpSkeleton::kP11RegionBlockStats), L"P12 reuses the crop P11 of its rect");
			Assert::IsTrue(qw == gw && qh == gh, L"P12 grid = the rect-anchored P11 grid");
			const uint64_t p12Fills = x.side->Fills(VpSkeleton::kP12LightLevel);
			int qw2 = 0, qh2 = 0;
			ReadP12(w, *x.side, kSeqA, r, &qw2, &qh2);
			Assert::AreEqual(p12Fills, x.side->Fills(VpSkeleton::kP12LightLevel), L"P12 compute-once per (frame, rect)");
			const std::vector<uint8_t> lb = ReadP12(w, *y.side, kSeqA, r, &qw2, &qh2);
			Assert::IsTrue(la == lb, L"P12: perturbed bars leave the crop product unchanged");
			const std::vector<uint8_t> lra = ReadP12(w, *x.side, kSeqA, reach, &qw2, &qh2);
			const std::vector<uint8_t> lrb = ReadP12(w, *y.side, kSeqA, reach, &qw2, &qh2);
			Assert::IsFalse(lra == lrb, L"control: a P12 whose rect includes bar rows sees the bars");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DebanderAndDetailPulseTakeTheP11AndP12CropVariantsOnALetterboxedFrame)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DebanderAndDetailPulseTakeTheP11AndP12CropVariantsOnALetterboxedFrame)
		{
			// E3b-R11.
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			RegionSide x;
			x.Init(w);
			x.side->ServeEdgeMap();
			x.side->ServeBandMemo();
			const FrameTex& a = w.Frame(kSeqA, Bars::Flat);
			x.side->Offer(a);
			DebandRun d(w.gpu);
			const std::vector<double> out = d.Apply(w, *x.side, Letterboxed(a.luma), kSeqA);
			Assert::AreEqual(1ull, d.mod.GrainGuardHits(), ExtendedRangeGpuProbe::ToWide("P10 + P11: " + d.mod.LastGrainGuardFallback()).c_str());
			Assert::AreEqual(1ull, d.mod.JndHits(), ExtendedRangeGpuProbe::ToWide("P12: " + d.mod.LastJndFallback()).c_str());
			Assert::AreEqual(1ull, d.mod.EdgeMapHits(), ExtendedRangeGpuProbe::ToWide("kEdgeMap: " + d.mod.LastEdgeMapFallback()).c_str());
			Assert::AreEqual(0, BarChanges(out, a.codes), L"debander: bars byte-exact");
			const uint64_t p11Fills = x.side->Fills(VpSkeleton::kP11RegionBlockStats);
			Assert::AreEqual(uint64_t(1), p11Fills, L"one P11 crop fill for the debander");

			PulseRun p(w.gpu);
			const std::vector<double> pulse = p.Apply(w, *x.side, a.luma, kSeqA, true);
			Assert::AreEqual(1ull, p.mod.P11EnergyHits(), ExtendedRangeGpuProbe::ToWide("pulse P11: " + p.mod.LastP11EnergyFallback()).c_str());
			Assert::AreEqual(p11Fills, x.side->Fills(VpSkeleton::kP11RegionBlockStats), L"compute-once: the pulse reuses the debander's P11");
			Assert::AreEqual(0, BarChanges(pulse, a.codes), L"pulse: bars as the source");
			ReadP11(w, *x.side, kSeqA, LetterboxRect());
			Assert::AreEqual(p11Fills, x.side->Fills(VpSkeleton::kP11RegionBlockStats), L"the readers' P11 WAS the letterbox crop variant");
			ReadP11(w, *x.side, kSeqA, OddRect());
			Assert::AreEqual(p11Fills + 1, x.side->Fills(VpSkeleton::kP11RegionBlockStats), L"control: another rect is a new P11 fill");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(P11AndP12ReadersDeclineAProductStampedWithAnotherRect)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P11AndP12ReadersDeclineAProductStampedWithAnotherRect)
		{
			// E3b-S11: the reader's memo forwards the source memo's REAL P11 / P12 crop products; frame A under the asked rect
			// (control: hits), frame B under the rect moved kShift rows inward (another stamp: visible declines).
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			RegionSide src;
			src.Init(w);
			Side& rd = w.AddSide();
			Forward f11, f12;
			f11.source = src.side;
			f11.id = VpSkeleton::kP11RegionBlockStats;
			f11.shiftedSeq = kSeqB;
			f12.source = src.side;
			f12.id = VpSkeleton::kP12LightLevel;
			f12.shiftedSeq = kSeqB;
			VpSkeleton::OwnerFill base;
			base.variantAxes = VK::kAxisPlane | VK::kAxisSize | VK::kAxisScale | VK::kAxisCodeUnit | VK::kAxisSigma | VK::kAxisPrecision
				| VK::kAxisStage | VK::kAxisParam0 | VK::kAxisParam1;
			rd.Register(VpSkeleton::kP11RegionBlockStats, VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP11RegionBlockStats), ForwardFill(base, f11));
			rd.Register(VpSkeleton::kP12LightLevel, VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP12LightLevel), ForwardFill(base, f12));
			const FrameTex& a = w.Frame(kSeqA, Bars::Flat);
			const FrameTex& b = w.Frame(kSeqB, Bars::Flat);
			for (Side* s : { src.side, &rd })
			{
				s->Offer(a);
				s->Offer(b);
			}
			PulseRun same(w.gpu);
			same.Apply(w, rd, a.luma, kSeqA, true);
			Assert::AreEqual(1ull, same.mod.P11EnergyHits(), ExtendedRangeGpuProbe::ToWide("control P11: " + same.mod.LastP11EnergyFallback()).c_str());
			DebandRun dSame(w.gpu);
			dSame.Apply(w, rd, Letterboxed(a.luma), kSeqA);
			Assert::AreEqual(1ull, dSame.mod.JndHits(), ExtendedRangeGpuProbe::ToWide("control P12: " + dSame.mod.LastJndFallback()).c_str());
			Assert::IsTrue(f11.cropAsks >= 1 && f12.cropAsks >= 1, L"control: the crop keys reached the forwarding fills");

			PulseRun moved(w.gpu);
			moved.Apply(w, rd, b.luma, kSeqB, true);
			Assert::AreEqual(0ull, moved.mod.P11EnergyHits(), L"a P11 stamped with another rect is not read");
			Assert::IsFalse(moved.mod.LastP11EnergyFallback().empty(), L"the P11 stamp mismatch is visible");
			DebandRun dMoved(w.gpu);
			dMoved.Apply(w, rd, Letterboxed(b.luma), kSeqB);
			Assert::AreEqual(0ull, dMoved.mod.JndHits(), L"a P12 stamped with another rect is not read");
			Assert::IsFalse(dMoved.mod.LastJndFallback().empty(), L"the P12 stamp mismatch is visible");
		}
	};
}
