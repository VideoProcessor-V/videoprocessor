// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2: the READERS of the shared products P16 (coding evidence), focus map (P17) and face mask (FP4, plan T9: "TD reads
// shared products only"). Each adapter swaps one TD stand-in for the shared product and keeps the stand-in ledger honest: the stand-in's
// StandInKind is engaged ONLY when the shared product is absent, never when it is present.
//
//   SharedCodingGridSource  ICodingGridSource over the P16 per-frame CPU summary (CodingEvidence::SummaryRegistry entries of N, N-1, N-2).
//                           Absent / missing summary -> StandInKind::P16BlockGrid (and the CPU stand-in when pixels are supplied).
//   FaceMaskCellsFrom       FaceMask::View (kFaceMask CPU form, 16-px cells) -> the TD cell mask (GpuFrameInput::faceMask semantics:
//                           non-zero = masked, delta 0). Absent -> no mask and a visible note; a view that does not match its own grid
//                           -> StandInKind::FaceMaskSizeMismatch; faces present -> StandInKind::FaceNonRigidMask.
//   FocusCellsFrom          kFocusMap CPU form (FocusMap blocks) -> explicitFocusChangeCells only (TD's existing hard veto). Absent / wrong size
//                           -> StandInKind::FocusMapK32.
//
// Every product grid is resampled to the TD cell grid by a DERIVED ratio (source cells covered by one TD cell, never a fixed resolution);
// a TD cell takes the maximum over the cells it covers, so a mask never shrinks when the grids differ.
//
// Header-only, C++14/17, no Windows headers, no GPU.
#pragma once

#include <VP-V/modules/input/source_analysis/face/FaceMask.h>
#include <VP-V/modules/input/source_analysis/focus_map/FocusMap.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternProducer.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternRecord.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidence.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2FrameRole.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace TdV2
{
	// A face-mask cell is masked when its confidence exceeds half of the u8 span: the GPU convention of GpuFrameInput::faceMaskTex
	// ("> 0.5 => strict delta=0 passthrough") on the u8 scale (ceil(0.5 * 255) = 128).
	constexpr uint8_t kFaceCellMaskedU8 = 128;

	// The TD per-frame cell grid of a frame: 16-px cells (QualityPattern::kBlockGridCellEdge), derived from the delivered size.
	struct TdCellGrid
	{
		int cellsW = 0;
		int cellsH = 0;
		static TdCellGrid ForFrame(int width, int height)
		{
			TdCellGrid g;
			if (width > 0 && height > 0)
			{
				g.cellsW = int(QualityPattern::BlockGridCellsX(uint32_t(width)));
				g.cellsH = int(QualityPattern::BlockGridCellsY(uint32_t(height)));
			}
			return g;
		}
		bool Valid() const { return cellsW > 0 && cellsH > 0; }
		size_t Cells() const { return Valid() ? size_t(cellsW) * size_t(cellsH) : size_t(0); }
	};

	// A 0 / 1 mask on a TD cell grid (the form GpuFrameInput's CPU cell vectors take).
	struct CellMask
	{
		int cellsW = 0;
		int cellsH = 0;
		std::vector<uint8_t> cells;
		bool Valid() const { return cellsW > 0 && cellsH > 0 && cells.size() == size_t(cellsW) * size_t(cellsH); }
		size_t Count() const
		{
			size_t n = 0;
			for (uint8_t c : cells)
				n += c != 0u ? 1u : 0u;
			return n;
		}
	};

	// Resamples a source cell grid (sw x sh, one value per cell) onto dw x dh: destination cell (dx, dy) covers the source cells
	// [floor(dx * sw / dw), ceil((dx + 1) * sw / dw)) (at least one), and is 1 when ANY of them satisfies `on`.
	template <class On>
	inline CellMask ResampleCells(int sw, int sh, int dw, int dh, On on)
	{
		CellMask out;
		if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0)
			return out;
		out.cellsW = dw;
		out.cellsH = dh;
		out.cells.assign(size_t(dw) * size_t(dh), uint8_t(0));
		for (int dy = 0; dy < dh; ++dy)
		{
			const int y0 = int((int64_t(dy) * sh) / dh);
			const int y1 = (std::min)(sh, (std::max)(y0 + 1, int((int64_t(dy + 1) * sh + dh - 1) / dh)));
			for (int dx = 0; dx < dw; ++dx)
			{
				const int x0 = int((int64_t(dx) * sw) / dw);
				const int x1 = (std::min)(sw, (std::max)(x0 + 1, int((int64_t(dx + 1) * sw + dw - 1) / dw)));
				bool any = false;
				for (int sy = y0; sy < y1 && !any; ++sy)
					for (int sx = x0; sx < x1 && !any; ++sx)
						any = on(sx, sy);
				out.cells[size_t(dy) * size_t(dw) + size_t(dx)] = any ? uint8_t(1) : uint8_t(0);
			}
		}
		return out;
	}

	// Conservative minimum resampling of a [0, 1] scalar source grid (sw x sh) onto dw x dh using the exact
	// same derived block-overlap support as ResampleCells, so sharp/bokeh boundaries never bleed H detail into bokeh.
	template <class ValueAt>
	inline std::vector<double> ResampleCellsMinDouble(int sw, int sh, int dw, int dh, ValueAt valueAt)
	{
		std::vector<double> out;
		if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0)
			return out;
		out.assign(size_t(dw) * size_t(dh), 1.0);
		for (int dy = 0; dy < dh; ++dy)
		{
			const int y0 = int((int64_t(dy) * sh) / dh);
			const int y1 = (std::min)(sh, (std::max)(y0 + 1, int((int64_t(dy + 1) * sh + dh - 1) / dh)));
			for (int dx = 0; dx < dw; ++dx)
			{
				const int x0 = int((int64_t(dx) * sw) / dw);
				const int x1 = (std::min)(sw, (std::max)(x0 + 1, int((int64_t(dx + 1) * sw + dw - 1) / dw)));
				double lo = 1.0;
				for (int sy = y0; sy < y1; ++sy)
				{
					for (int sx = x0; sx < x1; ++sx)
					{
						const double v = valueAt(sx, sy);
						if (v < lo)
							lo = v;
					}
				}
				out[size_t(dy) * size_t(dw) + size_t(dx)] = lo;
			}
		}
		return out;
	}

	namespace DetailSharedCrop
	{
		inline bool HasActiveCropWindow(int prodW, int prodH, float cropOriginX, float cropOriginY,
			int cropW, int cropH, int frameRasterW, int frameRasterH, double& outScaleX, double& outScaleY,
			double& outOriginX, double& outOriginY)
		{
			const double ox = std::isfinite(cropOriginX) ? (std::max)(0.0, static_cast<double>(cropOriginX)) : 0.0;
			const double oy = std::isfinite(cropOriginY) ? (std::max)(0.0, static_cast<double>(cropOriginY)) : 0.0;
			if (prodW <= 0 || prodH <= 0 || cropW <= 0 || cropH <= 0)
				return false;
			const int effFrameW = frameRasterW > 0 ? frameRasterW : prodW;
			const int effFrameH = frameRasterH > 0 ? frameRasterH : prodH;
			if (effFrameW <= 0 || effFrameH <= 0)
				return false;
			const bool cropped = (ox > 0.0 || oy > 0.0 || cropW != effFrameW || cropH != effFrameH);
			if (!cropped)
				return false;
			outScaleX = static_cast<double>(prodW) / static_cast<double>(effFrameW);
			outScaleY = static_cast<double>(prodH) / static_cast<double>(effFrameH);
			outOriginX = ox;
			outOriginY = oy;
			return true;
		}

		template <class On>
		inline CellMask ResampleCellsWindow(int sw, int sh, int srcCellPx, int dw, int dh,
			int cropW, int cropH, double originX, double originY, double scaleX, double scaleY, On on)
		{
			CellMask out;
			if (sw <= 0 || sh <= 0 || srcCellPx <= 0 || dw <= 0 || dh <= 0)
				return out;
			out.cellsW = dw;
			out.cellsH = dh;
			out.cells.assign(size_t(dw) * size_t(dh), uint8_t(0));
			const double tdCell = static_cast<double>(QualityPattern::kBlockGridCellEdge);
			for (int dy = 0; dy < dh; ++dy)
			{
				const double fy0 = originY + static_cast<double>(dy) * tdCell;
				const double fy1 = originY + (std::min)(static_cast<double>(cropH), static_cast<double>(dy + 1) * tdCell);
				const double py0 = fy0 * scaleY;
				const double py1 = (std::max)(py0 + 1e-6, fy1 * scaleY);
				const int y0 = (std::max)(0, (std::min)(sh - 1, static_cast<int>(std::floor(py0 / srcCellPx))));
				const int y1 = (std::max)(y0 + 1, (std::min)(sh, static_cast<int>(std::ceil(py1 / srcCellPx))));
				for (int dx = 0; dx < dw; ++dx)
				{
					const double fx0 = originX + static_cast<double>(dx) * tdCell;
					const double fx1 = originX + (std::min)(static_cast<double>(cropW), static_cast<double>(dx + 1) * tdCell);
					const double px0 = fx0 * scaleX;
					const double px1 = (std::max)(px0 + 1e-6, fx1 * scaleX);
					const int x0 = (std::max)(0, (std::min)(sw - 1, static_cast<int>(std::floor(px0 / srcCellPx))));
					const int x1 = (std::max)(x0 + 1, (std::min)(sw, static_cast<int>(std::ceil(px1 / srcCellPx))));
					bool any = false;
					for (int sy = y0; sy < y1 && !any; ++sy)
						for (int sx = x0; sx < x1 && !any; ++sx)
							any = on(sx, sy);
					out.cells[size_t(dy) * size_t(dw) + size_t(dx)] = any ? uint8_t(1) : uint8_t(0);
				}
			}
			return out;
		}

		template <class ValueAt>
		inline std::vector<double> ResampleCellsMinDoubleWindow(int sw, int sh, int srcCellPx, int dw, int dh,
			int cropW, int cropH, double originX, double originY, double scaleX, double scaleY, ValueAt valueAt)
		{
			std::vector<double> out;
			if (sw <= 0 || sh <= 0 || srcCellPx <= 0 || dw <= 0 || dh <= 0)
				return out;
			out.assign(size_t(dw) * size_t(dh), 1.0);
			const double tdCell = static_cast<double>(QualityPattern::kBlockGridCellEdge);
			for (int dy = 0; dy < dh; ++dy)
			{
				const double fy0 = originY + static_cast<double>(dy) * tdCell;
				const double fy1 = originY + (std::min)(static_cast<double>(cropH), static_cast<double>(dy + 1) * tdCell);
				const double py0 = fy0 * scaleY;
				const double py1 = (std::max)(py0 + 1e-6, fy1 * scaleY);
				const int y0 = (std::max)(0, (std::min)(sh - 1, static_cast<int>(std::floor(py0 / srcCellPx))));
				const int y1 = (std::max)(y0 + 1, (std::min)(sh, static_cast<int>(std::ceil(py1 / srcCellPx))));
				for (int dx = 0; dx < dw; ++dx)
				{
					const double fx0 = originX + static_cast<double>(dx) * tdCell;
					const double fx1 = originX + (std::min)(static_cast<double>(cropW), static_cast<double>(dx + 1) * tdCell);
					const double px0 = fx0 * scaleX;
					const double px1 = (std::max)(px0 + 1e-6, fx1 * scaleX);
					const int x0 = (std::max)(0, (std::min)(sw - 1, static_cast<int>(std::floor(px0 / srcCellPx))));
					const int x1 = (std::max)(x0 + 1, (std::min)(sw, static_cast<int>(std::ceil(px1 / srcCellPx))));
					double lo = 1.0;
					for (int sy = y0; sy < y1; ++sy)
					{
						for (int sx = x0; sx < x1; ++sx)
						{
							const double v = valueAt(sx, sy);
							if (v < lo)
								lo = v;
						}
					}
					out[size_t(dy) * size_t(dw) + size_t(dx)] = lo;
				}
			}
			return out;
		}
	}

	// ---- P16: the shared coding-evidence summary as TD's coding-grid source ----
	// The summary is per FRAME (ReduceGpuBlocks of the fused P16 grids), so the grid carries no cells: the frame values are filled with the
	// same law the P15 producer uses (it IS that function: QualityPatternProducer::BuildEvidence), and the per-cell
	// quantization step TD would use is NOT supplied (StepPriorDefault engaged, visibly).
	class SharedCodingGridSource : public ICodingGridSource
	{
	public:
		using Entry = VpUnit::CodingEvidence::SummaryEntry;

		// Any entry may be null (not published). `fallback` (optional) measures from pixels when the summary of N is absent.
		SharedCodingGridSource(const Entry* cur, const Entry* prev1, const Entry* prev2, const ICodingGridSource* fallback = nullptr)
			: fallback_(fallback)
		{
			if (cur != nullptr)
			{
				cur_ = *cur;
				haveCur_ = !cur->missing;
			}
			if (prev1 != nullptr)
			{
				prev1_ = *prev1;
				havePrev1_ = !prev1->missing;
			}
			if (prev2 != nullptr)
			{
				prev2_ = *prev2;
				havePrev2_ = !prev2->missing;
			}
		}

		bool Present() const { return haveCur_; }

		CodingGridSummary Measure(const double* curY, const double* prev1Y, const double* prev2Y, int w, int h, int sourceBits,
			StandInRegistry* standIns) const override
		{
			if (!haveCur_)
			{
				if (fallback_ != nullptr && curY != nullptr)
					return fallback_->Measure(curY, prev1Y, prev2Y, w, h, sourceBits, standIns);   // the stand-in engages itself
				if (standIns != nullptr)
					standIns->Engage(StandInKind::P16BlockGrid, "P16 summary absent or late (no pixels for the CPU stand-in)");
				return CodingGridSummary();
			}
			// ONE evidence law: the P15 producer's BuildEvidence (non-finite guards, truncating period, whole-frame copy test), not a copy.
			const uint32_t h1 = havePrev1_ ? prev1_.summary.frameHash32 : 0u;
			const uint32_t h2 = havePrev2_ ? prev2_.summary.frameHash32 : 0u;
			const FrameRoleEvidence ev = QualityPattern::QualityPatternProducer::BuildEvidence(cur_.seq, cur_.summary, cur_.sourceBits, h1, h2);
			CodingGridSummary out;
			out.stepMean = ev.stepMean;
			out.stepP90 = ev.stepP90;
			out.stepMax = ev.stepMax;
			out.pictureScore = ev.qualityScore;
			out.detectedPeriodX = ev.periodX;
			out.detectedPeriodY = ev.periodY;
			out.exactCopyFracPrev1 = ev.exactCopyFracPrev1;
			out.exactCopyFracPrev2 = ev.exactCopyFracPrev2;
			out.valid = true;
			if (standIns != nullptr)
				standIns->Engage(StandInKind::StepPriorDefault, "P16 frame summary carries no per-cell quantization step");
			return out;
		}

	private:
		const ICodingGridSource* fallback_ = nullptr;
		Entry cur_, prev1_, prev2_;
		bool haveCur_ = false, havePrev1_ = false, havePrev2_ = false;
	};

	// ---- face mask ----
	struct FaceMaskCellsResult
	{
		CellMask mask;               // TD cells; valid only when `produced`
		bool produced = false;       // the product was present and matched its own grid
		bool detectorRan = false;
		int faces = 0;
		std::string note;            // always set: the visible state ("face mask: ...")
	};

	// `view` = the kFaceMask CPU form (data null = absent). `faceDetectOn` = the face_detect setting (shapes only the visible wording).
	inline FaceMaskCellsResult FaceMaskCellsFrom(const FaceMask::View& view, const TdCellGrid& td, bool faceDetectOn, StandInRegistry* standIns,
		float cropOriginX = 0.0f, float cropOriginY = 0.0f, int cropW = 0, int cropH = 0, int frameRasterW = 0, int frameRasterH = 0)
	{
		FaceMaskCellsResult r;
		if (view.data == nullptr)
		{
			r.note = faceDetectOn ? "face mask: absent (face_detect on, product not produced)" : "face mask: off (face_detect off)";
			if (faceDetectOn && standIns != nullptr)
				standIns->Engage(StandInKind::FaceMaskAbsent, "face_detect on, face.mask not produced for this frame");
			return r;
		}
		if (!view.Valid() || !td.Valid())
		{
			r.note = "face mask: size mismatch (cells fail closed)";
			if (standIns != nullptr)
				standIns->Engage(StandInKind::FaceMaskSizeMismatch, "face.mask grid does not match its bytes or the TD grid is empty");
			return r;
		}
		const uint8_t* cells = view.Cells();
		const int sw = view.grid.CellsW();
		const auto isMasked = [cells, sw](int x, int y) { return cells[size_t(y) * size_t(sw) + size_t(x)] >= kFaceCellMaskedU8; };
		double scaleX = 1.0, scaleY = 1.0, ox = 0.0, oy = 0.0;
		if (DetailSharedCrop::HasActiveCropWindow(view.grid.width, view.grid.height, cropOriginX, cropOriginY,
				cropW, cropH, frameRasterW, frameRasterH, scaleX, scaleY, ox, oy))
		{
			r.mask = DetailSharedCrop::ResampleCellsWindow(sw, view.grid.CellsH(), FaceMask::kCellPx, td.cellsW, td.cellsH,
				cropW, cropH, ox, oy, scaleX, scaleY, isMasked);
		}
		else
		{
			r.mask = ResampleCells(sw, view.grid.CellsH(), td.cellsW, td.cellsH, isMasked);
		}
		r.produced = r.mask.Valid();
		r.detectorRan = view.DetectorRan();
		r.faces = view.FaceCount();
		r.note = r.faces > 0 ? "face mask: " + std::to_string(r.faces) + " face(s), " + std::to_string(r.mask.Count()) + " cells masked"
			: std::string("face mask: no face found");
		if (r.faces > 0 && standIns != nullptr)
			standIns->Engage(StandInKind::FaceNonRigidMask, r.note.c_str());
		return r;
	}

	// ---- focus map ----
	struct FocusCellsResult
	{
		CellMask focusChange;            // hard veto: the focus state changed along the motion (owner rule OD:637-638)
		std::vector<double> inFocusConf; // Milestone 2B: conservative min in-focus confidence in [0, 1] per TD cell (size = td.Cells() when produced)
		bool produced = false;
		std::string note;
	};

	// `bytes` = the kFocusMap CPU form (g.gw x g.gh blocks of FocusMap::kBytesPerBlock); null / another size = absent.
	inline FocusCellsResult FocusCellsFrom(const FocusMap::Geometry& g, const uint8_t* bytes, size_t byteLen, const TdCellGrid& td,
		StandInRegistry* standIns, float cropOriginX = 0.0f, float cropOriginY = 0.0f, int cropW = 0, int cropH = 0,
		int frameRasterW = 0, int frameRasterH = 0)
	{
		FocusCellsResult r;
		const size_t expected = g.Blocks() * size_t(FocusMap::kBytesPerBlock);
		if (bytes == nullptr || g.gw <= 0 || g.gh <= 0 || byteLen != expected || !td.Valid())
		{
			r.note = "focus map: absent (TD focus stand-in)";
			if (standIns != nullptr)
				standIns->Engage(StandInKind::FocusMapK32, bytes == nullptr ? "kFocusMap not produced" : "kFocusMap size does not match the grid");
			return r;
		}
		std::vector<FocusMap::Block> blocks(g.Blocks());
		for (size_t i = 0; i < blocks.size(); ++i)
			blocks[i] = FocusMap::Unpack(bytes + i * size_t(FocusMap::kBytesPerBlock));
		const auto changed = [&](int x, int y)
		{
			const uint16_t f = blocks[size_t(y) * size_t(g.gw) + size_t(x)].flags;
			return (f & FocusMap::kValid) != 0 && (f & FocusMap::kChanged) != 0 && (f & FocusMap::kLowConfidence) == 0;
		};
		const auto blockInFocus = [&](int x, int y) -> double
		{
			const FocusMap::Block& b = blocks[size_t(y) * size_t(g.gw) + size_t(x)];
			if ((b.flags & FocusMap::kValid) == 0u)
				return 1.0;
			if (!std::isfinite(b.defocus) || !std::isfinite(b.confidence))
				return 0.0;
			const double def = (std::max)(0.0, (std::min)(1.0, static_cast<double>(b.defocus)));
			const double conf = (std::max)(0.0, (std::min)(1.0, static_cast<double>(b.confidence)));
			return (std::max)(0.0, (std::min)(1.0, 1.0 - conf * def));
		};
		double scaleX = 1.0, scaleY = 1.0, ox = 0.0, oy = 0.0;
		if (g.block > 0 && DetailSharedCrop::HasActiveCropWindow(g.width, g.height, cropOriginX, cropOriginY,
				cropW, cropH, frameRasterW, frameRasterH, scaleX, scaleY, ox, oy))
		{
			r.focusChange = DetailSharedCrop::ResampleCellsWindow(g.gw, g.gh, g.block, td.cellsW, td.cellsH,
				cropW, cropH, ox, oy, scaleX, scaleY, changed);
			r.inFocusConf = DetailSharedCrop::ResampleCellsMinDoubleWindow(g.gw, g.gh, g.block, td.cellsW, td.cellsH,
				cropW, cropH, ox, oy, scaleX, scaleY, blockInFocus);
		}
		else
		{
			r.focusChange = ResampleCells(g.gw, g.gh, td.cellsW, td.cellsH, changed);
			r.inFocusConf = ResampleCellsMinDouble(g.gw, g.gh, td.cellsW, td.cellsH, blockInFocus);
		}
		r.produced = r.focusChange.Valid() && r.inFocusConf.size() == td.Cells();
		r.note = "focus map: " + std::to_string(r.focusChange.Count()) + " focus-change cells";
		return r;
	}
}
