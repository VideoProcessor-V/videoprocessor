// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// FP4 T3 (fp4-spec.md scope 2; plan T9 "TD reads shared products only"): the three stand-in swaps in TdV2SharedProducts.h.
//   SharedCodingGridSource: TD's ICodingGridSource over the P16 frame summary. Present -> the SAME law the P15 producer applies to the
//     same summary (QualityPatternProducer::BuildEvidence: one computation per shared unit, so the bar is that function's output, not a
//     pasted number) and StandInKind::P16BlockGrid NOT engaged; absent / marked missing -> P16BlockGrid engaged, nothing valid.
//   FocusCellsFrom: kFocusMap blocks -> TD cells. Focus-change blocks are a hard veto (owner rule OD:637-638); defocused blocks too
//     (option A of Q1, threshold TdV2::kDefocusedLevelThreshold). Absent / wrong size -> StandInKind::FocusMapK32.
//   FaceMaskCellsFrom: kFaceMask cells -> TD cells (masked = confidence above half the u8 span, the GPU "> 0.5" convention). Faces present
//     -> StandInKind::FaceNonRigidMask; a view that does not match its bytes -> FaceMaskSizeMismatch; absent with face_detect off ->
//     the visible "face mask: off" (no stand-in); absent with face_detect on -> a named stand-in (integrator ruling 12-05).
// Two raster sizes each (resampling by a DERIVED ratio, never a fixed resolution):
//   focus: 1920x1080 (P11 block 16 px = the TD cell: ratio 1, so the mapping is exact) and 3840x2160 (block 32 px = 2 TD cells). At
//     2160 the grids are 120x68 blocks vs 240x135 cells; the index mapping can drift from the pixel mapping by less than one source
//     block (68/135 vs 1/2: at most 134 x 0.0037 = 0.50 block), so the bar is: every TD cell lying inside the flagged block's pixels is
//     set (a mask never shrinks) and no set cell lies more than block/16 TD cells outside it.
//   face: 1920x1080 and 1280x720; the face grid is 16-px cells like the TD grid (FaceMask::kCellPx == kBlockGridCellEdge), ratio 1:
//     TD cell i is masked exactly when product cell i is.
// RED on 74653bd4b: TdV2SharedProducts.h does not exist (compile-excluded in the red phase).
// Negative controls: each "present" case is paired with its absent / clean case (stand-in engaged, no cells set).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/input/source_analysis/face/FaceMask.h>
#include <VP-V/modules/input/source_analysis/focus_map/FocusMap.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternProducer.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternRecord.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidence.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2FrameRole.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2SharedProducts.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <cstdint>
#include <cstdlib>
#include <limits>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace TdAdapterTestsNs
{
	using TdV2::StandInKind;
	using TdV2::StandInRegistry;
	using VpUnit::CodingEvidence::SummaryEntry;

	SummaryEntry Entry(uint64_t seq, double blockiness, double period, uint32_t hash)
	{
		SummaryEntry e;
		e.seq = seq;
		e.epoch = 1;
		e.summary.blockiness = blockiness;
		e.summary.dominantPeriod = period;
		e.summary.frameHash32 = hash;
		e.sourceBits = 10;
		return e;
	}

	std::vector<uint8_t> FocusBytes(const FocusMap::Geometry& g, int markX, int markY, uint16_t markFlags, float markDefocus)
	{
		std::vector<uint8_t> bytes(g.Blocks() * size_t(FocusMap::kBytesPerBlock), 0);
		for (int y = 0; y < g.gh; ++y)
			for (int x = 0; x < g.gw; ++x)
			{
				FocusMap::Block b;
				b.confidence = 1.0f;
				b.flags = FocusMap::kValid;
				if (x == markX && y == markY)
				{
					b.flags = markFlags;
					b.defocus = markDefocus;
				}
				FocusMap::Pack(b, bytes.data() + (size_t(y) * size_t(g.gw) + size_t(x)) * size_t(FocusMap::kBytesPerBlock));
			}
		return bytes;
	}

	// The checks of one flagged block (bx, by) of `g` against a TD cell mask (see the header comment for the bar).
	void AssertMaskCoversBlock(const TdV2::CellMask& m, const FocusMap::Geometry& g, int bx, int by)
	{
		const int cell = int(QualityPattern::kBlockGridCellEdge);
		const int px0 = bx * g.block, px1 = (bx + 1) * g.block, py0 = by * g.block, py1 = (by + 1) * g.block;
		const int slack = g.block / cell;   // one source block, in TD cells
		size_t inside = 0;
		for (int cy = 0; cy < m.cellsH; ++cy)
			for (int cx = 0; cx < m.cellsW; ++cx)
			{
				const bool set = m.cells[size_t(cy) * size_t(m.cellsW) + size_t(cx)] != 0;
				const int x0 = cx * cell, y0 = cy * cell;
				const bool fullyInside = x0 >= px0 && x0 + cell <= px1 && y0 >= py0 && y0 + cell <= py1;
				if (fullyInside)
				{
					++inside;
					Assert::IsTrue(set, L"every TD cell inside the flagged block is set (a mask never shrinks)");
				}
				if (set)
				{
					const bool near = x0 + cell > px0 - slack * cell && x0 < px1 + slack * cell &&
						y0 + cell > py0 - slack * cell && y0 < py1 + slack * cell;
					Assert::IsTrue(near, L"no set cell farther than one source block from the flagged block");
				}
			}
		Assert::IsTrue(inside > 0, L"fixture: the flagged block covers at least one whole TD cell");
	}

	TEST_CLASS(TdAdapterTests)
	{
	public:
		TEST_METHOD(SharedCodingGridSourceIsTheP15ProducersLawOnTheSameSummary)
		{
			const uint32_t h = 0xA5A5u;
			for (double period : { 8.0, 16.0, 0.0 })
			{
				const SummaryEntry cur = Entry(30, 1.6, period, h);
				const SummaryEntry prev1 = Entry(29, 1.4, period, h);          // an exact copy of N-1
				const SummaryEntry prev2 = Entry(28, 1.4, period, h + 1u);     // not a copy of N-2
				StandInRegistry reg;
				const TdV2::SharedCodingGridSource src(&cur, &prev1, &prev2);
				Assert::IsTrue(src.Present());
				const TdV2::CodingGridSummary g = src.Measure(nullptr, nullptr, nullptr, 1920, 1080, 10, &reg);
				const QualityPattern::FrameRoleEvidence ev =
					QualityPattern::QualityPatternProducer::BuildEvidence(30, cur.summary, 10, prev1.summary.frameHash32, prev2.summary.frameHash32);
				Assert::IsTrue(g.valid, L"present summary -> valid grid");
				Assert::AreEqual(ev.stepMean, g.stepMean, L"step mean: the producer's law");
				Assert::AreEqual(ev.stepP90, g.stepP90, L"step p90: the producer's law");
				Assert::AreEqual(ev.stepMax, g.stepMax, L"step max: the producer's law");
				Assert::AreEqual(ev.qualityScore, g.pictureScore, L"picture score: the producer's law");
				Assert::AreEqual(int(ev.periodX), int(g.detectedPeriodX), L"period x");
				Assert::AreEqual(int(ev.periodY), int(g.detectedPeriodY), L"period y");
				Assert::AreEqual(1.0, g.exactCopyFracPrev1, L"same frame hash as N-1 -> exact copy");
				Assert::AreEqual(0.0, g.exactCopyFracPrev2, L"control: another hash -> no copy");
				Assert::AreEqual(ev.exactCopyFracPrev1, g.exactCopyFracPrev1);
				Assert::AreEqual(ev.exactCopyFracPrev2, g.exactCopyFracPrev2);
				Assert::IsFalse(reg.IsActive(StandInKind::P16BlockGrid), L"present -> the P16 stand-in is NOT engaged");
			}
			// A non-finite summary value reads as the producer reads it (one law, also at the edge).
			const SummaryEntry bad = Entry(31, std::numeric_limits<double>::quiet_NaN(), 8.0, h);
			StandInRegistry regBad;
			const TdV2::SharedCodingGridSource badSrc(&bad, nullptr, nullptr);
			const TdV2::CodingGridSummary gb = badSrc.Measure(nullptr, nullptr, nullptr, 1920, 1080, 10, &regBad);
			const QualityPattern::FrameRoleEvidence evBad = QualityPattern::QualityPatternProducer::BuildEvidence(31, bad.summary, 10, 0u, 0u);
			Assert::AreEqual(evBad.stepMean, gb.stepMean, L"non-finite blockiness: the producer's step");
			Assert::AreEqual(evBad.qualityScore, gb.pictureScore, L"non-finite blockiness: the producer's score");
		}

		TEST_METHOD(SharedCodingGridSourceAbsentOrMissingEngagesTheP16StandIn)
		{
			StandInRegistry absent;
			const TdV2::CodingGridSummary a = TdV2::SharedCodingGridSource(nullptr, nullptr, nullptr).Measure(nullptr, nullptr, nullptr, 1920, 1080, 10, &absent);
			Assert::IsFalse(a.valid, L"absent -> nothing valid");
			Assert::IsTrue(absent.IsActive(StandInKind::P16BlockGrid), L"absent -> P16 stand-in engaged (visible)");

			SummaryEntry missing = Entry(40, 1.5, 8.0, 7u);
			missing.missing = true;
			StandInRegistry late;
			const TdV2::SharedCodingGridSource src(&missing, nullptr, nullptr);
			Assert::IsFalse(src.Present(), L"a MISSING mark is not a summary");
			const TdV2::CodingGridSummary m = src.Measure(nullptr, nullptr, nullptr, 1920, 1080, 10, &late);
			Assert::IsFalse(m.valid);
			Assert::IsTrue(late.IsActive(StandInKind::P16BlockGrid), L"missing -> P16 stand-in engaged");

			// With pixels and the CPU stand-in as fallback, the stand-in measures (its cell grid) and still names itself.
			const int w = 64, hgt = 64;
			std::vector<double> plane(size_t(w) * size_t(hgt), 512.0);
			const TdV2::TdV2CodingGridStandIn standIn;
			StandInRegistry measured;
			const TdV2::CodingGridSummary f = TdV2::SharedCodingGridSource(nullptr, nullptr, nullptr, &standIn)
				.Measure(plane.data(), plane.data(), plane.data(), w, hgt, 10, &measured);
			Assert::AreEqual(w / int(QualityPattern::kBlockGridCellEdge), f.cellsW, L"the CPU stand-in measured the pixels");
			Assert::IsTrue(measured.IsActive(StandInKind::P16BlockGrid), L"and is named");

			// Negative control: a present summary engages nothing.
			const SummaryEntry ok = Entry(41, 1.5, 8.0, 9u);
			StandInRegistry clean;
			TdV2::SharedCodingGridSource(&ok, nullptr, nullptr).Measure(nullptr, nullptr, nullptr, 1920, 1080, 10, &clean);
			Assert::IsFalse(clean.IsActive(StandInKind::P16BlockGrid));
		}

		TEST_METHOD(FocusCellsVetoFocusChangeAndDefocusedBlocksAtTwoRasterSizes)
		{
			const int sizes[][2] = { { 1920, 1080 }, { 3840, 2160 } };
			for (const auto& sz : sizes)
			{
				const FocusMap::Geometry g = FocusMap::Geometry::Make(sz[0], sz[1]);
				const TdV2::TdCellGrid td = TdV2::TdCellGrid::ForFrame(sz[0], sz[1]);
				Assert::IsTrue(td.Valid());
				const int bx = g.gw / 2, by = g.gh / 2;

				// A focus change (hard veto), sharp level.
				const std::vector<uint8_t> changed = FocusBytes(g, bx, by, uint16_t(FocusMap::kValid | FocusMap::kChanged), 0.0f);
				StandInRegistry reg;
				const TdV2::FocusCellsResult r = TdV2::FocusCellsFrom(g, changed.data(), changed.size(), td, &reg);
				Assert::IsTrue(r.produced, L"present -> produced");
				Assert::IsFalse(reg.IsActive(StandInKind::FocusMapK32), L"present -> no focus stand-in");
				Assert::AreEqual(td.cellsW, r.focusChange.cellsW, L"on the TD grid");
				Assert::AreEqual(td.cellsH, r.focusChange.cellsH, L"on the TD grid");
				AssertMaskCoversBlock(r.focusChange, g, bx, by);
				Assert::AreEqual(size_t(0), r.defocused.Count(), L"a sharp changed block is not 'defocused'");
				if (g.block == int(QualityPattern::kBlockGridCellEdge))
				{
					Assert::AreEqual(size_t(1), r.focusChange.Count(), L"ratio 1: exactly the block's own cell");
					Assert::AreEqual(uint8_t(1), r.focusChange.cells[size_t(by) * size_t(td.cellsW) + size_t(bx)]);
				}

				// A defocused block (level above the open-question threshold) without a change: vetoed too (option A).
				const float deep = (TdV2::kDefocusedLevelThreshold + 1.0f) * 0.5f;      // midway between the threshold and fully defocused
				const std::vector<uint8_t> blurred = FocusBytes(g, bx, by, uint16_t(FocusMap::kValid), deep);
				const TdV2::FocusCellsResult d = TdV2::FocusCellsFrom(g, blurred.data(), blurred.size(), td, nullptr);
				Assert::AreEqual(size_t(0), d.focusChange.Count(), L"no change flag -> no focus-change cell");
				AssertMaskCoversBlock(d.defocused, g, bx, by);

				// Negative controls: a slightly defocused block (below the threshold) and a low-confidence block veto nothing.
				const float shallow = TdV2::kDefocusedLevelThreshold * 0.5f;
				const std::vector<uint8_t> soft = FocusBytes(g, bx, by, uint16_t(FocusMap::kValid), shallow);
				const TdV2::FocusCellsResult s = TdV2::FocusCellsFrom(g, soft.data(), soft.size(), td, nullptr);
				Assert::AreEqual(size_t(0), s.defocused.Count() + s.focusChange.Count(), L"below the threshold: nothing vetoed");
				const std::vector<uint8_t> weak = FocusBytes(g, bx, by, uint16_t(FocusMap::kValid | FocusMap::kLowConfidence), deep);
				const TdV2::FocusCellsResult wk = TdV2::FocusCellsFrom(g, weak.data(), weak.size(), td, nullptr);
				Assert::AreEqual(size_t(0), wk.defocused.Count(), L"low confidence: no defocus veto");

				// Absent / wrong size -> the named stand-in.
				StandInRegistry none;
				const TdV2::FocusCellsResult n = TdV2::FocusCellsFrom(g, nullptr, 0, td, &none);
				Assert::IsFalse(n.produced);
				Assert::IsTrue(none.IsActive(StandInKind::FocusMapK32), L"absent -> focus stand-in engaged");
				StandInRegistry wrong;
				const TdV2::FocusCellsResult wr = TdV2::FocusCellsFrom(g, changed.data(), changed.size() - size_t(FocusMap::kBytesPerBlock), td, &wrong);
				Assert::IsFalse(wr.produced);
				Assert::IsTrue(wrong.IsActive(StandInKind::FocusMapK32), L"wrong size -> focus stand-in engaged");
			}
		}

		TEST_METHOD(FaceMaskCellsMapTheProductsCellsAtTwoRasterSizes)
		{
			Assert::AreEqual(int(QualityPattern::kBlockGridCellEdge), FaceMask::kCellPx, L"fixture: both grids are 16-px cells (ratio 1)");
			const int sizes[][2] = { { 1920, 1080 }, { 1280, 720 } };
			for (const auto& sz : sizes)
			{
				FaceMask::Grid grid;
				grid.width = sz[0];
				grid.height = sz[1];
				const TdV2::TdCellGrid td = TdV2::TdCellGrid::ForFrame(sz[0], sz[1]);
				// One face, edges off the cell lattice so the product has partially covered cells on both sides of the threshold.
				FaceMask::Box box;
				box.x0 = float(sz[0]) * 0.25f + 5.0f;
				box.y0 = float(sz[1]) * 0.25f + 9.0f;
				box.x1 = box.x0 + float(sz[1]) * 0.2f;
				box.y1 = box.y0 + float(sz[1]) * 0.25f;
				box.score = 1.0f;
				std::vector<uint8_t> bytes;
				FaceMask::Pack(grid, { box }, FaceMask::kDetectorRan, bytes);
				FaceMask::View view;
				view.data = bytes.data();
				view.bytes = bytes.size();
				view.grid = grid;
				Assert::IsTrue(view.Valid(), L"fixture: the product's own packer");

				StandInRegistry reg;
				const TdV2::FaceMaskCellsResult r = TdV2::FaceMaskCellsFrom(view, td, true, &reg);
				Assert::IsTrue(r.produced);
				Assert::AreEqual(1, r.faces);
				Assert::IsTrue(reg.IsActive(StandInKind::FaceNonRigidMask), L"faces present -> the face/non-rigid mask is visible");
				Assert::AreEqual(td.cellsW, r.mask.cellsW);
				Assert::AreEqual(td.cellsH, r.mask.cellsH);
				size_t masked = 0, partial = 0;
				for (size_t i = 0; i < view.grid.Cells(); ++i)
				{
					const uint8_t c = view.Cells()[i];
					const bool want = c > 255 / 2;   // "> 0.5" of the u8 span
					masked += want ? 1u : 0u;
					partial += (c > 0 && c < 255) ? 1u : 0u;
					Assert::AreEqual(want ? uint8_t(1) : uint8_t(0), r.mask.cells[i], L"TD cell i masked exactly when product cell i is");
				}
				Assert::IsTrue(masked > 0 && partial > 0, L"fixture: masked and partially covered cells exist");

				// Negative control: no face -> nothing masked, no face stand-in.
				std::vector<uint8_t> empty;
				FaceMask::Pack(grid, {}, FaceMask::kDetectorRan, empty);
				FaceMask::View clean;
				clean.data = empty.data();
				clean.bytes = empty.size();
				clean.grid = grid;
				StandInRegistry none;
				const TdV2::FaceMaskCellsResult n = TdV2::FaceMaskCellsFrom(clean, td, true, &none);
				Assert::IsTrue(n.produced);
				Assert::AreEqual(size_t(0), n.mask.Count());
				Assert::IsFalse(none.IsActive(StandInKind::FaceNonRigidMask));

				// A view whose grid does not match its bytes -> the size-mismatch fallback, fail closed (no mask handed on).
				FaceMask::View bad = view;
				bad.grid.width = sz[0] / 2;
				StandInRegistry mismatch;
				const TdV2::FaceMaskCellsResult b = TdV2::FaceMaskCellsFrom(bad, td, true, &mismatch);
				Assert::IsFalse(b.produced);
				Assert::IsTrue(mismatch.IsActive(StandInKind::FaceMaskSizeMismatch), L"mismatch -> FaceMaskSizeMismatch engaged");

				// Absent while face_detect is off -> visible "face mask: off", no mask.
				StandInRegistry off;
				const TdV2::FaceMaskCellsResult o = TdV2::FaceMaskCellsFrom(FaceMask::View(), td, false, &off);
				Assert::IsFalse(o.produced);
				Assert::IsTrue(o.note.find("face mask: off") != std::string::npos, L"visible: face mask off");
				Assert::IsFalse(off.IsActive(StandInKind::FaceNonRigidMask));
				Assert::IsFalse(off.IsActive(StandInKind::FaceMaskAbsent), L"face_detect off: not the absent stand-in");
				Assert::AreEqual(size_t(0), off.ActiveCount(), L"face_detect off: absence is the setting, no stand-in");

				// Absent while face_detect is ON -> a named stand-in (ruling 12-05); negative control: the present, face-less mask above
				// engaged none.
				Assert::AreEqual(size_t(0), none.ActiveCount(), L"control: present mask, no face -> no stand-in at all");
				Assert::IsFalse(none.IsActive(StandInKind::FaceMaskAbsent), L"control: present mask -> FaceMaskAbsent not engaged");
				StandInRegistry missing;
				const TdV2::FaceMaskCellsResult ms = TdV2::FaceMaskCellsFrom(FaceMask::View(), td, true, &missing);
				Assert::IsFalse(ms.produced);
				Assert::AreEqual(size_t(1), missing.ActiveCount(), L"face_detect on + mask absent: one named stand-in engaged");
				Assert::IsTrue(missing.IsActive(StandInKind::FaceMaskAbsent), L"it is StandInKind::FaceMaskAbsent");
				Assert::IsTrue(missing.FormatStatusSummary().find("face") != std::string::npos, L"the stand-in names the face mask");
			}
		}
	};
}
