// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-REPAIR E3b red tests, P11 / P12 half (prepair-e3b-api.md + INTEGRATOR DECISIONS + INTEGRATOR AMENDMENT 2): the crop variants of
// kP11RegionBlockStats and kP12LightLevel, their readers on letterboxed frames and the lane-slot rule. kEdgeMap / GPU kBandMemo /
// the measured picture path are in grain_split/tests/CropVariantE3bTests.cpp.
// Names as committed (regions/P11CropFill.h, blue b4fec6a91): Vpv::Regions::P11VariantFor / P12VariantFor(w, h, rect),
// MakeP11CropOwnerFill(), kP11CropUnit, P11CropProduct (rect = the stamp, block, gw, gh, terms[6], bands, note), P11CropOf,
// P11CropMatches; GrainSplit::Gpu::RectOfKey / ApplyRectToKey (GrainSplitGpu.h).
// ASSUMED for blue E3b-2 (AMENDMENT 2 names no P12 owner entry; the integrator aligns these with blue if they differ), in the same
// header, mirroring the P11 crop owner:
//   VpSkeleton::OwnerFill Vpv::Regions::MakeP12CropOwnerFill();   (the kP12LightLevel crop owner, computed from the P11 crop product)
//   struct Vpv::Regions::P12CropProduct { GrainSplit::Gpu::ActiveRect rect; int gw, gh; pl_tex tex; bool stateReset; std::string note; };
//   const P12CropProduct* Vpv::Regions::P12CropOf(const VpSkeleton::AcquireResult&);
//   stateReset = this product's one-pole state was reset (its rect differs from the previous frame's); note non-empty when it was.
//   E3b-K11  builders: a full rect adds no crop axis; crop fields == rect; RectOfKey / ApplyRectToKey are each other's inverse.
//   E3b-P11  P11 owner: grid RECT-anchored (ceil(rectW / B) x ceil(rectH / B)), re_s4 in_pic = 1 on every cell, the product is for
//            the asked rect; E3b-2: grain-split bands bound from the P10 crop blocks of the same rect (bands, re_s4.w != -1; control:
//            no P10 owner -> no bands, w = -1, a visible note); perturbed bars -> same bytes (control: a rect reaching into the bars);
//            compute-once. P12 from the same rect's P11 (no second P11), rect-anchored, bar-blind, compute-once.
//   E3b-R11  readers: the debander takes P10 + P11 (GrainGuardHits), the P12 crop variant (JndHits) and kEdgeMap; DetailPulse takes
//            the P11 crop variant WITH bands (P11EnergyHits, not a decline; control: no bands -> visible decline); one P11 compute.
//   E3b-T12  P12 crop state: the same rect carries the one-pole (bytes differ from a fresh owner's); a rect change resets it
//            visibly (stateReset, a note) and its product equals a fresh owner's.
//   E3b-S11  stamp = the memo key: a P11 / P12 crop key is never answered by the lane slot (control: the plain key is).
// RED at the current base by construction; after blue E3b (b4fec6a91) still RED where E3b-2 is required (bands, the P12 owner).
#include "pch.h"
#include <VP-V/tests/support/CropVariantE3bRig.h>
#include <VP-V/modules/input/source_analysis/regions/P11CropFill.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>

namespace VideoProcessorTest
{
	namespace
	{
		constexpr int kOddBar = 13;   // a rect edge off the block lattice (13 is not a multiple of B = 8)
		constexpr int kLift = 16;     // the picture lift of the second frame (another light level for the P12 one-pole)

		G::ActiveRect OddRect()
		{
			G::ActiveRect r;
			r.x0 = 0;
			r.y0 = kOddBar;
			r.x1 = kW;
			r.y1 = kH - kOddBar;
			return r;
		}

		int CellsOf(int extent) { return (extent + RegionEvidence::BlockSizeFor(kH) - 1) / RegionEvidence::BlockSizeFor(kH); }

		// A side with P13, the half plane, optionally the P10 variant owner (E3a), and the P11 / P12 crop owners.
		struct RegionSide
		{
			Side* side = nullptr;
			void Init(World& w, bool withP10 = true)
			{
				side = &w.AddSide();
				side->ServeHalfLuma();
				if (withP10)
					side->ServeP10();
				side->Register(VpSkeleton::kP11RegionBlockStats, R::kP11CropUnit, R::MakeP11CropOwnerFill());
				side->Register(VpSkeleton::kP12LightLevel, VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP12LightLevel),
					R::MakeP12CropOwnerFill());
			}
		};

		std::vector<float> FloatsOf(const std::vector<uint8_t>& bytes)
		{
			std::vector<float> v(bytes.size() / sizeof(float));
			std::memcpy(v.data(), bytes.data(), v.size() * sizeof(float));
			return v;
		}

		struct P11Bytes
		{
			int gw = 0, gh = 0;
			bool bands = false;
			std::string note;
			std::vector<uint8_t> s2;
			std::vector<float> s4;
			int Cells() const { return gw * gh; }
			int NoBandCells() const
			{
				int n = 0;
				for (size_t c = 3; c < s4.size(); c += 4)
					n += s4[c] == -1.0f ? 1 : 0;
				return n;
			}
		};

		P11Bytes ReadP11(World& w, Side& s, uint64_t seq, const G::ActiveRect& rect)
		{
			const VpSkeleton::AcquireResult r = s.Get(VpSkeleton::kP11RegionBlockStats, seq, R::P11VariantFor(kW, kH, rect));
			const R::P11CropProduct* p = R::P11CropOf(r);
			Assert::IsNotNull(p, ExtendedRangeGpuProbe::ToWide("P11 crop: " + s.memo->LastCause(VpSkeleton::kP11RegionBlockStats)).c_str());
			Assert::IsTrue(R::P11CropMatches(*p, rect), L"P11 crop: the product is for the asked rect");
			Assert::IsTrue(p->terms[2] != nullptr && p->terms[4] != nullptr, L"P11 crop: re_s2 and re_s4 served");
			Assert::IsTrue(p->terms[4]->params.w == p->gw && p->terms[4]->params.h == p->gh, L"P11 crop: the terms are the product's grid");
			P11Bytes b;
			b.gw = p->gw;
			b.gh = p->gh;
			b.bands = p->bands;
			b.note = p->note;
			b.s2 = RawBytes(w.gpu, p->terms[2]);
			b.s4 = FloatsOf(RawBytes(w.gpu, p->terms[4]));
			Assert::AreEqual(static_cast<size_t>(4 * b.Cells()), b.s4.size(), L"re_s4 is rgba32f");
			return b;
		}

		struct P12Bytes
		{
			int gw = 0, gh = 0;
			bool stateReset = false;
			std::string note;
			std::vector<uint8_t> bytes;
		};

		P12Bytes ReadP12(World& w, Side& s, uint64_t seq, const G::ActiveRect& rect)
		{
			const VpSkeleton::AcquireResult r = s.Get(VpSkeleton::kP12LightLevel, seq, R::P12VariantFor(kW, kH, rect));
			const R::P12CropProduct* p = R::P12CropOf(r);
			Assert::IsNotNull(p, ExtendedRangeGpuProbe::ToWide("P12 crop: " + s.memo->LastCause(VpSkeleton::kP12LightLevel)).c_str());
			Assert::IsTrue(SameRect(p->rect, rect), L"P12 crop: the product is for the asked rect");
			Assert::IsNotNull(p->tex, L"P12 crop: a texture");
			P12Bytes b;
			b.gw = p->gw;
			b.gh = p->gh;
			b.stateReset = p->stateReset;
			b.note = p->note;
			b.bytes = RawBytes(w.gpu, p->tex);
			return b;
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
			const VK p11Full = R::P11VariantFor(kW, kH, zeros);
			const VK p12Full = R::P12VariantFor(kW, kH, zeros);
			Assert::IsTrue(!p11Full.HasCrop() && NoCropFields(p11Full), L"P11: zeros add no crop axis");
			Assert::IsTrue(!p12Full.HasCrop() && NoCropFields(p12Full), L"P12: zeros add no crop axis");
			Assert::IsTrue(R::P11VariantFor(kW, kH, full) == p11Full, L"P11: (0, 0, w, h) is the plain key");
			Assert::IsTrue(R::P12VariantFor(kW, kH, full) == p12Full, L"P12: (0, 0, w, h) is the plain key");
			const VK p11Crop = R::P11VariantFor(kW, kH, r);
			const VK p12Crop = R::P12VariantFor(kW, kH, r);
			Assert::IsTrue(p11Crop.HasCrop() && CropIs(p11Crop, 0, kBar, kW, kH - 2 * kBar), L"P11: crop fields == rect");
			Assert::IsTrue(p12Crop.HasCrop() && CropIs(p12Crop, 0, kBar, kW, kH - 2 * kBar), L"P12: crop fields == rect");
			Assert::IsFalse(p11Crop == p11Full, L"P11 control: the crop key is another spot");
			Assert::IsFalse(p12Crop == p12Full, L"P12 control: the crop key is another spot");
			Assert::IsTrue(CropIs(R::P11VariantFor(kW, kH, inset), 8, 20, 192, 80), L"P11: a rect off the origin");
			Assert::IsTrue(CropIs(R::P12VariantFor(kW, kH, inset), 8, 20, 192, 80), L"P12: a rect off the origin");
			Assert::IsTrue(SameRect(G::RectOfKey(p11Crop, kW, kH), r) && SameRect(G::RectOfKey(p12Crop, kW, kH), r), L"RectOfKey inverts both");
			Assert::IsTrue(SameRect(G::RectOfKey(p11Full, kW, kH), zeros), L"RectOfKey: no crop -> zeros");
			VK applied;
			G::ApplyRectToKey(applied, inset, kW, kH);
			Assert::IsTrue(CropIs(applied, 8, 20, 192, 80) && SameRect(G::RectOfKey(applied, kW, kH), inset), L"ApplyRectToKey writes the rect exactly");
			VK appliedFull;
			G::ApplyRectToKey(appliedFull, full, kW, kH);
			Assert::IsTrue(!appliedFull.HasCrop() && NoCropFields(appliedFull), L"ApplyRectToKey: a full rect writes no crop");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(P11AndP12CropVariantsAreRectAnchoredCarryBandsReadNothingOutsideAndAreComputedOnce)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P11AndP12CropVariantsAreRectAnchoredCarryBandsReadNothingOutsideAndAreComputedOnce)
		{
			// E3b-P11. Memos with fresh owners (no temporal state of one reaches another) see the same picture under the same seq:
			// flat bars on X and N (N: no P10 owner, the bands control), noisy bars on Y.
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			RegionSide x, y, n;
			x.Init(w);
			y.Init(w);
			n.Init(w, false);
			x.side->Offer(w.Frame(kSeqA, Bars::Flat));
			y.side->Offer(w.Frame(kSeqA, Bars::Noisy));
			n.side->Offer(w.Frame(kSeqA, Bars::Flat));
			const G::ActiveRect r = OddRect();
			const int B = RegionEvidence::BlockSizeFor(kH);
			const int gw = CellsOf(r.x1 - r.x0), gh = CellsOf(r.y1 - r.y0);
			const RegionEvidence::Grid frameGrid = RegionEvidence::MakeGrid(kW, kH, B);
			Assert::IsTrue(frameGrid.gh != gh, L"precondition: the frame grid and the rect grid differ (the anchoring is observable)");

			const P11Bytes a = ReadP11(w, *x.side, kSeqA, r);
			Assert::IsTrue(a.gw == gw && a.gh == gh, L"P11 grid = ceil(rectW / B) x ceil(rectH / B) (rect-anchored)");
			int notInPic = 0;
			for (size_t c = 0; c < a.s4.size(); c += 4)
				notInPic += a.s4[c] != 1.0f ? 1 : 0;
			Assert::AreEqual(0, notInPic, L"re_s4 in_pic = 1 on every cell (no cell outside the rect exists)");
			// E3b-2: the grain-split bands of the same rect are bound (the P10 crop blocks).
			Assert::IsTrue(a.bands, ExtendedRangeGpuProbe::ToWide("P11 crop carries grain-split bands: " + a.note).c_str());
			Assert::AreEqual(0, a.NoBandCells(), L"re_s4.w carries the band on every cell (no -1 'no bands' marker)");
			Assert::AreEqual(uint64_t(1), x.side->p10.Computes(), L"the bands are the P10 crop blocks of this rect (one P10 compute)");
			// Negative control: without a P10 owner the product says so visibly and term 4 w carries the -1 marker.
			const P11Bytes nb = ReadP11(w, *n.side, kSeqA, r);
			Assert::IsFalse(nb.bands, L"control: no P10 owner -> no bands");
			Assert::IsFalse(nb.note.empty(), L"control: the missing bands are visible on the product");
			Assert::AreEqual(nb.Cells(), nb.NoBandCells(), L"control: without bands every cell carries w = -1 (the marker is observable)");
			Assert::IsFalse(nb.s2 == a.s2, L"control: the bands change re_s2");

			const uint64_t p11Fills = x.side->Fills(VpSkeleton::kP11RegionBlockStats);
			const P11Bytes again = ReadP11(w, *x.side, kSeqA, r);
			Assert::AreEqual(p11Fills, x.side->Fills(VpSkeleton::kP11RegionBlockStats), L"P11 compute-once per (frame, rect)");
			Assert::AreEqual(uint64_t(1), x.side->p10.Computes(), L"P10 crop compute-once");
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
			const uint64_t p11Before = x.side->Fills(VpSkeleton::kP11RegionBlockStats);
			const P12Bytes la = ReadP12(w, *x.side, kSeqA, r);
			Assert::AreEqual(p11Before, x.side->Fills(VpSkeleton::kP11RegionBlockStats), L"P12 reuses the crop P11 of its rect");
			Assert::IsTrue(la.gw == gw && la.gh == gh, L"P12 grid = the rect-anchored P11 grid");
			const uint64_t p12Fills = x.side->Fills(VpSkeleton::kP12LightLevel);
			ReadP12(w, *x.side, kSeqA, r);
			Assert::AreEqual(p12Fills, x.side->Fills(VpSkeleton::kP12LightLevel), L"P12 compute-once per (frame, rect)");
			const P12Bytes lb = ReadP12(w, *y.side, kSeqA, r);
			Assert::IsTrue(la.bytes == lb.bytes, L"P12: perturbed bars leave the crop product unchanged");
			const P12Bytes lra = ReadP12(w, *x.side, kSeqA, reach);
			const P12Bytes lrb = ReadP12(w, *y.side, kSeqA, reach);
			Assert::IsFalse(lra.bytes == lrb.bytes, L"control: a P12 whose rect includes bar rows sees the bars");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DebanderAndDetailPulseTakeTheP11WithBandsAndP12CropVariantsOnALetterboxedFrame)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DebanderAndDetailPulseTakeTheP11WithBandsAndP12CropVariantsOnALetterboxedFrame)
		{
			// E3b-R11 (E3b-2: DetailPulse takes the P11 crop variant because it carries bands; the debander's JND takes P12 crop).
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
			Assert::AreEqual(uint64_t(1), p11Fills, L"one P11 crop fill for the debander (its P12 reuses it)");
			Assert::AreEqual(uint64_t(1), x.side->Fills(VpSkeleton::kP12LightLevel), L"one P12 crop fill for the debander's JND");
			const P12Bytes jnd = ReadP12(w, *x.side, kSeqA, LetterboxRect());
			Assert::AreEqual(uint64_t(1), x.side->Fills(VpSkeleton::kP12LightLevel), L"the JND's P12 WAS the letterbox crop variant");
			Assert::IsTrue(jnd.gw == CellsOf(kW) && jnd.gh == CellsOf(kH - 2 * kBar), L"the JND's P12 is rect-anchored");

			PulseRun p(w.gpu);
			const std::vector<double> pulse = p.Apply(w, *x.side, a.luma, kSeqA, true);
			Assert::AreEqual(1ull, p.mod.P11EnergyHits(), ExtendedRangeGpuProbe::ToWide("pulse P11: " + p.mod.LastP11EnergyFallback()).c_str());
			Assert::AreEqual(p11Fills, x.side->Fills(VpSkeleton::kP11RegionBlockStats), L"compute-once: the pulse reuses the debander's P11");
			Assert::AreEqual(0, BarChanges(pulse, a.codes), L"pulse: bars as the source");
			const P11Bytes used = ReadP11(w, *x.side, kSeqA, LetterboxRect());
			Assert::AreEqual(p11Fills, x.side->Fills(VpSkeleton::kP11RegionBlockStats), L"the readers' P11 WAS the letterbox crop variant");
			Assert::IsTrue(used.bands, L"the P11 the pulse read carries bands");
			ReadP11(w, *x.side, kSeqA, OddRect());
			Assert::AreEqual(p11Fills + 1, x.side->Fills(VpSkeleton::kP11RegionBlockStats), L"control: another rect is a new P11 fill");

			// Negative control: the same P11 crop owner without bands (no P10 owner) -> the pulse declines it visibly.
			RegionSide nb;
			nb.Init(w, false);
			nb.side->Offer(a);
			PulseRun q(w.gpu);
			q.Apply(w, *nb.side, a.luma, kSeqA, true);
			Assert::AreEqual(0ull, q.mod.P11EnergyHits(), L"control: a P11 crop product without bands is not used by the pulse");
			Assert::IsFalse(q.mod.LastP11EnergyFallback().empty(), L"control: that decline is visible");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(P12CropStateCarriesOnTheSameRectAndResetsVisiblyOnARectChange)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P12CropStateCarriesOnTheSameRectAndResetsVisiblyOnARectChange)
		{
			// E3b-T12. Frame A, then frame B with the picture lifted kLift codes (another light level; bars unchanged). Four fresh
			// owners: X (A then B, same rect), Y (A, then B under another rect), FA / FB (B only, under each rect: no history).
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			RegionSide x, y, fa, fb;
			for (RegionSide* s : { &x, &y, &fa, &fb })
				s->Init(w);
			const FrameTex& a = w.Frame(kSeqA, Bars::Flat);
			const FrameTex& b = w.Frame(kSeqB, Bars::Flat, kLift);
			for (RegionSide* s : { &x, &y, &fa, &fb })
			{
				s->side->Offer(a);
				s->side->Offer(b);
			}
			const G::ActiveRect r1 = LetterboxRect();
			const G::ActiveRect r2 = OddRect();
			ReadP12(w, *x.side, kSeqA, r1);
			ReadP12(w, *y.side, kSeqA, r1);
			const P12Bytes same = ReadP12(w, *x.side, kSeqB, r1);
			const P12Bytes moved = ReadP12(w, *y.side, kSeqB, r2);
			const P12Bytes freshSame = ReadP12(w, *fa.side, kSeqB, r1);
			const P12Bytes freshMoved = ReadP12(w, *fb.side, kSeqB, r2);

			// Control (non-vacuous): on the same rect the one-pole carries frame A, so B differs from a fresh owner's B.
			Assert::IsFalse(same.stateReset, L"same rect: no reset");
			Assert::IsFalse(same.bytes == freshSame.bytes, L"control: the P12 crop state is observable (A carried into B on one rect)");
			// A rect change resets the state: visible, and the product equals a fresh owner's.
			Assert::IsTrue(moved.stateReset, L"a rect change resets the P12 crop state");
			Assert::IsFalse(moved.note.empty(), L"the reset is visible on the product");
			Assert::IsTrue(moved.bytes == freshMoved.bytes, L"after the reset nothing of the old rect's state remains");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(P11AndP12CropKeysAreNeverAnsweredByTheLaneSlot)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P11AndP12CropKeysAreNeverAnsweredByTheLaneSlot)
		{
			// E3b-S11 (INTEGRATOR AMENDMENT 2: the served memo key IS the stamp of a one-producer crop product). The lane slot is
			// bound and answers P11 / P12 with its plain product; a crop key never reaches it, the owner serves it. Negative control:
			// the same lane slot answers the plain key.
			LaneStub lane;
			lane.watched = { VpSkeleton::kP11RegionBlockStats, VpSkeleton::kP12LightLevel };
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			RegionSide x;
			x.Init(w);
			x.side->ServeEdgeMap();
			x.side->ServeBandMemo();
			const FrameTex& a = w.Frame(kSeqA, Bars::Flat);
			const FrameTex& b = w.Frame(kSeqB, Bars::Flat);
			x.side->Offer(a);
			x.side->Offer(b);
			lane.sentinel = a.half;
			lane.Bind(*x.side->memo);
			const G::ActiveRect r = LetterboxRect();

			const VpSkeleton::AcquireResult c11 = x.side->Get(VpSkeleton::kP11RegionBlockStats, kSeqA, R::P11VariantFor(kW, kH, r));
			Assert::IsTrue(c11.Ok() && c11.source == VpSkeleton::AcquireSource::Memo, L"P11: a crop key is served by the owner");
			Assert::IsTrue(R::P11CropOf(c11) != nullptr && R::P11CropMatches(*R::P11CropOf(c11), r), L"P11: the owner's product for the rect");
			const VpSkeleton::AcquireResult c12 = x.side->Get(VpSkeleton::kP12LightLevel, kSeqA, R::P12VariantFor(kW, kH, r));
			Assert::IsTrue(c12.Ok() && c12.source == VpSkeleton::AcquireSource::Memo, L"P12: a crop key is served by the owner");
			Assert::IsTrue(R::P12CropOf(c12) != nullptr && SameRect(R::P12CropOf(c12)->rect, r), L"P12: the owner's product for the rect");
			Assert::AreEqual(0, lane.Total(), L"the lane slot was never asked for a P11 / P12 crop key");
			// Negative control: the plain (default) keys ARE answered by the lane slot.
			const VpSkeleton::ProductId plainIds[] = { VpSkeleton::kP11RegionBlockStats, VpSkeleton::kP12LightLevel };
			for (const VpSkeleton::ProductId id : plainIds)
			{
				const VpSkeleton::AcquireResult pr = x.side->Get(id, kSeqA, VK{});
				Assert::IsTrue(pr.Ok() && pr.source == VpSkeleton::AcquireSource::LaneSlot && TexOf(pr) == a.half,
					L"control: the bound lane slot answers the plain key");
				Assert::AreEqual(1, lane.Asks(id), L"control: the lane slot is live for this product");
			}

			// Through the readers on a letterboxed frame: hits, and no P11 / P12 ask reaches the lane slot.
			lane.answer = false;
			lane.asks.clear();
			DebandRun d(w.gpu);
			d.Apply(w, *x.side, Letterboxed(b.luma), kSeqB);
			PulseRun p(w.gpu);
			p.Apply(w, *x.side, b.luma, kSeqB, true);
			Assert::AreEqual(1ull, d.mod.JndHits(), ExtendedRangeGpuProbe::ToWide("P12: " + d.mod.LastJndFallback()).c_str());
			Assert::AreEqual(1ull, d.mod.GrainGuardHits(), ExtendedRangeGpuProbe::ToWide("P10 + P11: " + d.mod.LastGrainGuardFallback()).c_str());
			Assert::AreEqual(1ull, p.mod.P11EnergyHits(), ExtendedRangeGpuProbe::ToWide("pulse P11: " + p.mod.LastP11EnergyFallback()).c_str());
			Assert::AreEqual(0, lane.Total(), L"letterboxed readers: no P11 / P12 ask reached the lane slot");
			// Control: an uncropped frame asks the plain P11 / P12, which the lane slot is asked for first.
			const FrameTex& u = w.Frame(kSeqPad, Bars::Flat);
			x.side->Offer(u);
			DebandRun du(w.gpu);
			du.Apply(w, *x.side, LumaFrame(u.luma), kSeqPad);
			Assert::IsTrue(lane.Total() >= 1, L"control: the uncropped debander asks the lane slot (the count is live)");
		}
	};
}
