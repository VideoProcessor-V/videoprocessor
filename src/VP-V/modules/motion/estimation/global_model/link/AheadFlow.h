// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Camera AHEAD FIT (owner decision, reset 1): the camera fit's input taken from the AHEAD motion, the NVOF pair the one producer
// computed ahead of render (P2, served by IVectorEngine::FlowOf), instead of the optical-flow seed the matcher read at render time
// (F2's SeedField). Pure, header-only, C++14, no GPU, no Windows.
//
// Provenance (F2 kept): the pair is the producer's UNGUIDED NVOF output, which the camera guidance never shapes. It reaches the fit only
// as an AheadCopy (a distinct type: no conversion from VerifiedField or SeedField), converted by AheadToSourceGrid into a FieldCopy whose
// origin is FieldOrigin::Ahead; CameraLinkCore::SubmitField accepts Seed / Ahead / Synthetic and still refuses Live (the guided field).
//
// Lifetime: FlowOf's view points into the engine's lease, valid only until the NEXT FlowOf call (VectorEngine.h, SK-MV). CopyAhead copies
// every array the fit needs at once, in the same call as FlowOf, so neither a later FlowOf nor a Prune of the P2 slot can free them.
//
// Layout (read from the view, never assumed): gridW x gridH cells of cellEnginePx x cellEnginePx ENGINE px (the producer's input, the
// matcher's searching size); vectors interleaved (x, y) per cell, row-major, signed fixed point (value / rawUnitsPerEnginePx = engine
// px; x enginePxToSource = source px); one cost byte per cell (higher = less sure). Today: S10.5 (32 units per px), 4 x 4 cells of the
// half-size luma, so a cell is 8 source px at a half-size search and 16 at a quarter-size (lowRes 4K) search.
//
// FULL NATIVE RESOLUTION (owner): AheadToSourceGrid gives the fit the NATIVE cell grid, one sample per cell, full sub-pel, never an
// aggregate; only the record's per-block OUTPUTS are put on the 16-px consumer grid (RegridToConsumerGrid). Cell trust = the engine's ONE trust (job #1 L-B6,
// WAIVER-B6-CELLTRUST): CopyAhead copies FlowView::CellTrust (the engine's per-pair memo, OpticalFlowTrust::CellTrust) on the render thread; this file
// holds NO trust arithmetic. Deterministic: fixed loop order, no threads, no hash or time input.
#pragma once

#include "FieldCopy.h"

#include <VP-V/modules/motion/estimation/global_model/CameraMotion.h>

#include <VP-V/core/Indicator.h>
#include <VP-V/modules/motion/estimation/VectorEngineInterface.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace CameraLink
{
	// Why an ahead pair was not taken (counted per reason in AheadCounters, shown in the status line).
	enum class AheadRefusal : uint8_t
	{
		None,
		NoPair,        // FlowOf false (no producer, low latency, pair not computed / pruned / invalidated, size unknown)
		Incomplete,    // the view has no backward vectors or no forward costs: the engine trust cannot be computed (never guessed)
		Layout,        // the view's layout is inconsistent (units, cell size, grid) or does not cover the camera's 16-px source grid
		EpochMoved,    // G-A3: the engine's vectors-valid epoch changed around FlowOf (read before and after): the provenance is unknown
	};

	inline const char* Text(AheadRefusal r)
	{
		switch (r)
		{
		case AheadRefusal::None: return "taken";
		case AheadRefusal::NoPair: return "no ahead pair";
		case AheadRefusal::Incomplete: return "ahead pair without backward vectors or costs";
		case AheadRefusal::Layout: return "ahead pair layout does not cover the source grid";
		case AheadRefusal::EpochMoved: return "the vectors-valid epoch moved during FlowOf";
		}
		return "?";
	}

	// The ahead pair (seq - 1 -> seq), copied out of FlowOf. Owns its arrays. The only input AheadToSourceGrid accepts.
	struct AheadCopy
	{
		uint64_t seq = 0, pairFrom = 0, pairTo = 0;
		int gridW = 0, gridH = 0;            // cells
		int cellEnginePx = 0;                // engine px per cell and axis
		int engineW = 0, engineH = 0;        // the engine-size luma
		double unitsPerEnginePx = 0;         // fixed-point units per engine px
		double enginePxToSource = 0;         // horizontal source px per engine px
		double enginePxToSourceY = 0;        // vertical source px per engine px (0 = fall back to enginePxToSource)
		std::vector<int16_t> forward, backward;   // interleaved (x, y), gridW * gridH * 2
		std::vector<uint8_t> forwardCost;         // gridW * gridH
		VpIndicator::Stamp stamp;            // the Indicator's stamp of seq when the pair was taken (render thread)
		uint64_t epoch = 0;                  // G-A3: the engine's vectors-valid epoch FlowOf served the pair under (IVectorEngine::FieldEra)
		// The engine's whole-frame motion of the pair (source px), filled by the source the way the engine fills its own record
		// (MotionAhead::FlowGlobal); a fit prior like the render-time EngineGlobal. Not filled: no prior.
		bool globalValid = false;
		double globalX = 0, globalY = 0;
		// W1-C3 (doc 93 D3/D5): the producer's whole-frame vote as FlowOf served it (worked out once on the producer's worker), copied
		// with the pair. False when the view carried none (then AheadGlobal votes from the copied fields).
		bool haveProducerGlobal = false;     // producerGlobal = MotionAhead::FlowGlobal(forward, forwardCost, ..., general = true)
		float producerGlobal[4] = {};
		// L-B6: the engine's per-cell trust of the pair (FlowView::CellTrust, the memo), gridW x gridH, copied on the render thread with
		// the tolerance it was asked for (the matcher's consistency limit, engine px). The only trust the fit reads.
		float trustToleranceEnginePx = 0.0f;
		std::vector<float> trust;
		std::vector<float> bwdTrust;
		// R3 (photometric refinement): the pair's engine-size 8-bit luma (engineW x engineH) for frames pairFrom / pairTo, shared with the producer's
		// flow (copying the shared_ptrs is the whole cost; the planes are immutable). Null = the producer kept none: the refine is skipped and counted.
		std::shared_ptr<const std::vector<uint8_t>> lumaFrom, lumaTo; // PRECISION-OK NVOF-8BIT: NVOF optical-flow 8-bit luma input contract
		size_t Cells() const { return static_cast<size_t>(gridW > 0 ? gridW : 0) * static_cast<size_t>(gridH > 0 ? gridH : 0); }
		double CellSourcePx() const { return cellEnginePx * enginePxToSource; }
		double CellSourcePxY() const { return cellEnginePx * (enginePxToSourceY > 0.0 ? enginePxToSourceY : enginePxToSource); }
	};

	// F89: maps a source-pixel active picture rectangle (CameraModel::Rect) onto the AheadCopy NVOF grid
	// [x0, y0, x1, y1), excluding cells partially inside black bars and requiring >= 50% active grid area.
	inline bool ComputeAheadActiveRect(const AheadCopy& a, const CameraModel::Rect& pic, int outRect[4])
	{
		if (!outRect || a.gridW <= 0 || a.gridH <= 0 || a.engineW <= 0 || a.engineH <= 0 || !(a.enginePxToSource > 0.0))
			return false;
		if (!(pic.right > pic.left) || !(pic.bottom > pic.top))
			return false;
		const double ey = (a.enginePxToSourceY > 0.0) ? a.enginePxToSourceY : a.enginePxToSource;
		const double rasterW = static_cast<double>(a.engineW) * a.enginePxToSource;
		const double rasterH = static_cast<double>(a.engineH) * ey;
		if (!(rasterW > 0.0) || !(rasterH > 0.0))
			return false;
		if (pic.left < -1.0 || pic.top < -1.0 || pic.right > rasterW + 1.0 || pic.bottom > rasterH + 1.0)
			return false;
		const double clampedL = (std::max)(0.0, static_cast<double>(pic.left));
		const double clampedT = (std::max)(0.0, static_cast<double>(pic.top));
		const double clampedR = (std::min)(rasterW, static_cast<double>(pic.right));
		const double clampedB = (std::min)(rasterH, static_cast<double>(pic.bottom));
		const int gx0 = static_cast<int>(std::ceil(clampedL * static_cast<double>(a.gridW) / rasterW));
		const int gy0 = static_cast<int>(std::ceil(clampedT * static_cast<double>(a.gridH) / rasterH));
		const int gx1 = static_cast<int>(std::floor(clampedR * static_cast<double>(a.gridW) / rasterW));
		const int gy1 = static_cast<int>(std::floor(clampedB * static_cast<double>(a.gridH) / rasterH));
		if (gx0 < 0 || gy0 < 0 || gx1 > a.gridW || gy1 > a.gridH || gx1 <= gx0 || gy1 <= gy0)
			return false;
		if (gx0 == 0 && gy0 == 0 && gx1 == a.gridW && gy1 == a.gridH)
			return false;
		const int64_t activeCells = static_cast<int64_t>(gx1 - gx0) * static_cast<int64_t>(gy1 - gy0);
		const int64_t totalCells = static_cast<int64_t>(a.gridW) * static_cast<int64_t>(a.gridH);
		if (activeCells * 2 < totalCells)
			return false;
		outRect[0] = gx0;
		outRect[1] = gy0;
		outRect[2] = gx1;
		outRect[3] = gy1;
		return true;
	}

	// Copies the view at once (the pointers die at the next FlowOf), the engine's cell trust at `trustToleranceEnginePx` included.
	// Checks the layout; never guesses a missing part (no backward vectors / costs: no engine trust: Incomplete).
	inline AheadRefusal CopyAhead(const VpMotion::FlowView& v, uint64_t seq, float trustToleranceEnginePx, AheadCopy& out)
	{
		out = AheadCopy();
		if (v.to != seq || v.from + 1 != v.to || !v.rawForward)
			return AheadRefusal::NoPair;
		if (v.gridW <= 0 || v.gridH <= 0 || v.cellEnginePx <= 0 || v.engineW <= 0 || v.engineH <= 0 ||
			!(v.rawUnitsPerEnginePx > 0) || !(v.enginePxToSource > 0) ||
			(v.engineW + v.cellEnginePx - 1) / v.cellEnginePx != v.gridW || (v.engineH + v.cellEnginePx - 1) / v.cellEnginePx != v.gridH)
			return AheadRefusal::Layout;
		if (!v.rawBackward || !v.forwardCost)
			return AheadRefusal::Incomplete;
		const float* engineTrust = v.CellTrust(trustToleranceEnginePx);   // the engine's memo (render thread; valid until the next FlowOf)
		if (!engineTrust)
			return AheadRefusal::Incomplete;
		const size_t cells = static_cast<size_t>(v.gridW) * static_cast<size_t>(v.gridH);
		out.seq = seq;
		out.pairFrom = v.from;
		out.pairTo = v.to;
		out.gridW = v.gridW;
		out.gridH = v.gridH;
		out.cellEnginePx = v.cellEnginePx;
		out.engineW = v.engineW;
		out.engineH = v.engineH;
		out.unitsPerEnginePx = v.rawUnitsPerEnginePx;
		out.enginePxToSource = v.enginePxToSource;
		out.enginePxToSourceY = (v.enginePxToSourceY > 0.0) ? v.enginePxToSourceY : v.enginePxToSource;
		out.forward.assign(v.rawForward, v.rawForward + cells * 2);
		out.backward.assign(v.rawBackward, v.rawBackward + cells * 2);
		out.forwardCost.assign(v.forwardCost, v.forwardCost + cells);
		// W1-C3: the producer's extras, taken only when they were computed with exactly the arithmetic the camera would use (the
		// camera's whole-frame vote runs with general_rate_fixes on; trust on S10.5 units, cellEnginePx cells, kEngineTrustBlockPx blocks).
		if (v.haveGlobal && v.globalGeneral)
		{
			out.haveProducerGlobal = true;
			for (int k = 0; k < 4; ++k)
				out.producerGlobal[k] = v.global[0][k];
		}
		out.trustToleranceEnginePx = trustToleranceEnginePx;
		out.trust.assign(engineTrust, engineTrust + cells);
		if (const float* engineBwdTrust = v.CellTrustBackward(trustToleranceEnginePx))
			out.bwdTrust.assign(engineBwdTrust, engineBwdTrust + cells);
		const size_t lumaCells = static_cast<size_t>(v.engineW) * static_cast<size_t>(v.engineH);
		if (v.lumaFrom && v.lumaTo && v.lumaFrom->size() == lumaCells && v.lumaTo->size() == lumaCells)
		{
			out.lumaFrom = v.lumaFrom;
			out.lumaTo = v.lumaTo;
		}
		return AheadRefusal::None;
	}

	// What the conversion did (diagnostics / the harness).
	struct AheadConvertInfo
	{
		double cellSourcePx = 0;      // source px per cell
		int maxCellsPerBlock = 0;     // cells pooled by one block at most (4 at a half-size search)
		double meanTrust = 0;         // mean block trust
	};

	// FULL NATIVE RESOLUTION (owner, 2026-11-08): the ahead pair AS the fit's field, one sample per native cell (cellEnginePx engine px =
	// CellSourcePx() source px: 8 at a half-size search of a 1080 source, 16 at a quarter-size 4K search), full sub-pel (raw units /
	// unitsPerEnginePx x enginePxToSource), trust = the engine's cell trust (copied by CopyAhead). NO aggregation: the fit runs on the native
	// cell grid (the Fitter is grid-generic: blockSize = the cell's source px). sourceGridW x sourceGridH is the camera's 16-px consumer
	// grid, used only to check that the pair covers the picture. Forward only (the fit reads no backward field). False when the pair does
	// not cover the grid or its trust cannot be computed. Deterministic (fixed loop order). The record's per-block OUTPUTS are put on the
	// consumer grid afterwards (RegridToConsumerGrid); the input is never reduced.
	inline bool AheadToSourceGrid(const AheadCopy& a, int sourceGridW, int sourceGridH, FieldCopy& out,
		AheadConvertInfo* info = nullptr)
	{
		const size_t cells = a.Cells();
		const double ey = (a.enginePxToSourceY > 0.0) ? a.enginePxToSourceY : a.enginePxToSource;
		const double cs = a.CellSourcePx();
		const double csY = static_cast<double>(a.cellEnginePx) * ey;
		if (cells == 0 || sourceGridW <= 0 || sourceGridH <= 0 || !(cs > 0) || !(csY > 0) || !(a.unitsPerEnginePx > 0) ||
			a.forward.size() < cells * 2 || a.backward.size() < cells * 2 || a.forwardCost.size() < cells)
			return false;
		// The pair must cover the consumer grid (to within one cell of rounding).
		const double spanW = a.gridW * cs, spanH = a.gridH * csY;
		const double needW = (sourceGridW - 1) * static_cast<double>(FieldCopy::kSourceBlockPx), needH = (sourceGridH - 1) * static_cast<double>(FieldCopy::kSourceBlockPx);
		if (spanW + cs < needW || spanH + csY < needH)
			return false;
		if (a.trust.size() != cells)
			return false;   // no engine trust copied: never guessed
		const std::vector<float>& trust = a.trust;
		const double toSource = a.enginePxToSource / a.unitsPerEnginePx;
		const double toSourceY = ey / a.unitsPerEnginePx;
		out.seq = a.seq;
		out.pairFrom = a.pairFrom;
		out.pairTo = a.pairTo;
		out.gridW = a.gridW;
		out.gridH = a.gridH;
		out.blockSize = cs;
		out.stamp = a.stamp;
		out.origin = FieldOrigin::Ahead;
		out.quantumPx = 0.25 * a.enginePxToSource;   // camfix R2: the NVOF quantum (doc 103: 1.0 source px at 4K quarter, 0.5 at 1080 half)
		out.haveP2 = true;
		out.p2Epoch = a.epoch;
		out.fwdX.resize(cells);
		out.fwdY.resize(cells);
		out.fwdTrust = trust;
		out.bwdX.resize(cells);
		out.bwdY.resize(cells);
		double trustSum = 0;
		for (size_t i = 0; i < cells; ++i)
		{
			out.fwdX[i] = static_cast<float>(a.forward[i * 2] * toSource);
			out.fwdY[i] = static_cast<float>(a.forward[i * 2 + 1] * toSourceY);
			out.bwdX[i] = static_cast<float>(a.backward[i * 2] * toSource);
			out.bwdY[i] = static_cast<float>(a.backward[i * 2 + 1] * toSourceY);
			trustSum += trust[i];
		}
		if (a.bwdTrust.size() == cells)
		{
			out.bwdTrust = a.bwdTrust;
		}
		else
		{
			out.bwdTrust.assign(cells, 0.0f);
			const double tol = (a.trustToleranceEnginePx > 0.0f && CameraModel::IsFiniteBits(a.trustToleranceEnginePx))
				? static_cast<double>(a.trustToleranceEnginePx) * a.enginePxToSource : 0.5 * (std::max)(cs, 4.0 * out.quantumPx);
			for (int by = 0; by < a.gridH; ++by)
			{
				for (int bx = 0; bx < a.gridW; ++bx)
				{
					const size_t i = static_cast<size_t>(by) * static_cast<size_t>(a.gridW) + static_cast<size_t>(bx);
					const float bvxF = out.bwdX[i], bvyF = out.bwdY[i];
					if (!CameraModel::IsFiniteBits(bvxF) || !CameraModel::IsFiniteBits(bvyF)) continue;
					const double vx = static_cast<double>(bvxF), vy = static_cast<double>(bvyF);
					const double px = (bx + 0.5) * cs + vx, py = (by + 0.5) * csY + vy;
					if (!(px >= 0.0 && py >= 0.0 && px < spanW && py < spanH)) continue;
					const double qx = (std::min)(static_cast<double>(a.gridW - 1), (std::max)(0.0, px / cs - 0.5));
					const double qy = (std::min)(static_cast<double>(a.gridH - 1), (std::max)(0.0, py / csY - 0.5));
					const int x0 = static_cast<int>(std::floor(qx)), y0 = static_cast<int>(std::floor(qy));
					const int x1 = (std::min)(a.gridW - 1, x0 + 1), y1 = (std::min)(a.gridH - 1, y0 + 1);
					const double tx = qx - x0, ty = qy - y0;
					const size_t i00 = static_cast<size_t>(y0) * static_cast<size_t>(a.gridW) + static_cast<size_t>(x0);
					const size_t i10 = static_cast<size_t>(y0) * static_cast<size_t>(a.gridW) + static_cast<size_t>(x1);
					const size_t i01 = static_cast<size_t>(y1) * static_cast<size_t>(a.gridW) + static_cast<size_t>(x0);
					const size_t i11 = static_cast<size_t>(y1) * static_cast<size_t>(a.gridW) + static_cast<size_t>(x1);
					if (!CameraModel::IsFiniteBits(out.fwdX[i00]) || !CameraModel::IsFiniteBits(out.fwdY[i00]) || !CameraModel::IsFiniteBits(trust[i00]) ||
						!CameraModel::IsFiniteBits(out.fwdX[i10]) || !CameraModel::IsFiniteBits(out.fwdY[i10]) || !CameraModel::IsFiniteBits(trust[i10]) ||
						!CameraModel::IsFiniteBits(out.fwdX[i01]) || !CameraModel::IsFiniteBits(out.fwdY[i01]) || !CameraModel::IsFiniteBits(trust[i01]) ||
						!CameraModel::IsFiniteBits(out.fwdX[i11]) || !CameraModel::IsFiniteBits(out.fwdY[i11]) || !CameraModel::IsFiniteBits(trust[i11]))
						continue;
					auto bl = [&](const std::vector<float>& v) {
						return (1.0 - ty) * ((1.0 - tx) * static_cast<double>(v[i00]) + tx * static_cast<double>(v[i10]))
							+ ty * ((1.0 - tx) * static_cast<double>(v[i01]) + tx * static_cast<double>(v[i11]));
					};
					const double fx = bl(out.fwdX), fy = bl(out.fwdY), ft = bl(trust);
					if (!CameraModel::IsFiniteBits(fx) || !CameraModel::IsFiniteBits(fy) || !CameraModel::IsFiniteBits(ft) || !(ft > 0.0)) continue;
					const double e = std::hypot(fx + vx, fy + vy);
					const double t = tol > 0.0 ? (e <= tol ? 0.0 : (e >= 2.0 * tol ? 1.0 : (e - tol) / tol)) : (e == 0.0 ? 0.0 : 1.0);
					out.bwdTrust[i] = static_cast<float>(ft * (1.0 - t * t * (3.0 - 2.0 * t)));
				}
			}
		}
		if (info)
		{
			info->cellSourcePx = cs;
			info->maxCellsPerBlock = 1;   // one sample per native cell: nothing pooled
			info->meanTrust = trustSum / static_cast<double>(cells);
		}
		return true;
	}

	// The record's per-block OUTPUTS on the consumer grid (the 16-px grid the P8 labels and the lane are sized by). Fitted on the native
	// cell grid, the record's BlockData is put onto gridW x gridH blocks of blockSize source px: each block takes the native cell its centre
	// lies in for the categorical / measured arrays (label, residual, object id, tiny mover, excluded), and the model prediction is evaluated
	// at the block's own centre (exact, from the params). The fit itself and its params are unchanged; only what the consumers index is
	// re-gridded. A record already on that grid, or without blocks, is returned as is.
	inline std::shared_ptr<const CameraModel::CameraMotion> RegridToConsumerGrid(const std::shared_ptr<const CameraModel::CameraMotion>& rec,
		int gridW, int gridH, double blockSize)
	{
		if (!rec || !rec->blocks || gridW <= 0 || gridH <= 0 || !(blockSize > 0))
			return rec;
		const CameraModel::BlockData& b = *rec->blocks;
		if (b.gridW == gridW && b.gridH == gridH && b.blockSize == blockSize)
			return rec;
		if (b.gridW <= 0 || b.gridH <= 0 || !(b.blockSize > 0))
			return rec;
		auto out = std::make_shared<CameraModel::BlockData>();
		out->gridW = gridW;
		out->gridH = gridH;
		out->blockSize = blockSize;
		out->absThresholdPx = b.absThresholdPx;
		out->relThreshold = b.relThreshold;
		const size_t n = static_cast<size_t>(gridW) * static_cast<size_t>(gridH);
		const size_t src = static_cast<size_t>(b.gridW) * static_cast<size_t>(b.gridH);
		auto cellOf = [&](int t, int grid, double centre) {
			int c = static_cast<int>(std::floor(centre / b.blockSize));
			(void)t;
			return c < 0 ? 0 : c > grid - 1 ? grid - 1 : c;
		};
		auto take8 = [&](const std::vector<uint8_t>& from, std::vector<uint8_t>& to, const std::vector<size_t>& map) {
			if (from.size() != src) return;
			to.resize(n);
			for (size_t i = 0; i < n; ++i) to[i] = from[map[i]];
		};
		auto takeF = [&](const std::vector<float>& from, std::vector<float>& to, const std::vector<size_t>& map) {
			if (from.size() != src) return;
			to.resize(n);
			for (size_t i = 0; i < n; ++i) to[i] = from[map[i]];
		};
		std::vector<size_t> map(n);
		for (int ty = 0; ty < gridH; ++ty)
		{
			const int cy = cellOf(ty, b.gridH, (ty + 0.5) * blockSize);
			for (int tx = 0; tx < gridW; ++tx)
			{
				const int cx = cellOf(tx, b.gridW, (tx + 0.5) * blockSize);
				map[static_cast<size_t>(ty) * static_cast<size_t>(gridW) + static_cast<size_t>(tx)] =
					static_cast<size_t>(cy) * static_cast<size_t>(b.gridW) + static_cast<size_t>(cx);
			}
		}
		take8(b.label, out->label, map);
		takeF(b.resX, out->resX, map);
		takeF(b.resY, out->resY, map);
		take8(b.objectId, out->objectId, map);
		take8(b.tinyMover, out->tinyMover, map);
		take8(b.excluded, out->excluded, map);
		if (b.modelX.size() == src && b.modelY.size() == src)
		{
			out->modelX.resize(n);
			out->modelY.resize(n);
			for (int ty = 0; ty < gridH; ++ty)
				for (int tx = 0; tx < gridW; ++tx)
				{
					double x = 0, y = 0, dx = 0, dy = 0;
					CameraModel::BlockCentre(tx, ty, blockSize, rec->picture, &x, &y);
					CameraModel::Displacement(rec->params, x, y, &dx, &dy);
					const size_t o = static_cast<size_t>(ty) * static_cast<size_t>(gridW) + static_cast<size_t>(tx);
					out->modelX[o] = static_cast<float>(dx);
					out->modelY[o] = static_cast<float>(dy);
				}
		}
		auto copy = std::make_shared<CameraModel::CameraMotion>(*rec);
		copy->blocks = out;
		copy->blockGridW = gridW;
		copy->blockGridH = gridH;
		const uint32_t areaDiv = static_cast<uint32_t>((std::max)(1, (b.gridW / gridW) * (b.gridH / gridH)));
		if (b.gridW >= gridW && b.gridH >= gridH && areaDiv > 1u)
		{
			if (copy->objectLayer.blocks > 0u)
				copy->objectLayer.blocks = (std::max)(1u, (copy->objectLayer.blocks + areaDiv / 2u) / areaDiv);
			for (CameraModel::ObjectModel& o : copy->objects)
				if (o.blocks > 0u)
					o.blocks = (std::max)(1u, (o.blocks + areaDiv / 2u) / areaDiv);
		}
		return copy;
	}
}
