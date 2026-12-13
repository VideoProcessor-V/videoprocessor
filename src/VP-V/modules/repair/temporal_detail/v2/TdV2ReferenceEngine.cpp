// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Out-of-line implementations for TdV2ReferenceEngine.h.
//
// TABLE OF CONTENTS (canonical CPU ground-truth oracle for GPU <= 1e-3 code parity):
//   - WarpCleanReference() & band decomposition helpers (Reference full-res + SC-05 RealTime half-res L/D3)
//   - Motion gate, cell-moment Chan-Pebay accumulation, EB prior & active-set KxK solver
//   - Spatial/edge-aware blend, 3-sigma Huber taper, Parseval & 8x8 DCT POCS bounds
//   - Layer-4 TdGuardPort grain-retention guard, smooth guard, DPB/anchor carry & ProcessFrame() entry point
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>

#include <limits>

namespace TdV2
{
	WarpDiagnostics WarpCleanReference(
		const TdV2Plane& refClean,
		const TdV2Plane& fallbackClean,
		const ActiveRect& active,
		const std::vector<double>& cellVx,
		const std::vector<double>& cellVy,
		int cellsW,
		int cellsH,
		int cellPx,
		TdV2Plane& outWarped,
		std::vector<uint8_t>& outValid,
		StandInRegistry* standIns,
		const std::vector<uint8_t>* cellValid,
		const std::vector<RegionMotionClass>* cellCls,
		const Homography3x3* cameraH,
		std::vector<uint8_t>* outNonFiniteCells,
		bool enableSmoothWarpVectors,
		bool useBilinearWarp)
	{
		WarpDiagnostics diag;
		const int w = refClean.w;
		const int h = refClean.h;
		outWarped = fallbackClean;
		outValid.assign(static_cast<size_t>(w) * static_cast<size_t>(h), 0u);

		const ActiveRect ar = active.ClampedTo(w, h);
		const size_t expectedCells = (cellsW > 0 && cellsH > 0)
			? static_cast<size_t>(cellsW) * static_cast<size_t>(cellsH)
			: 0u;
		if (ar.Empty() || expectedCells == 0u || cellPx <= 0 ||
		    cellVx.size() != expectedCells || cellVy.size() != expectedCells)
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::MotionFieldStandIn, "WarpCleanReference invalid motion dimensions");
			return diag;
		}

		// Sanitize any non-finite pixels inside refClean's active rect before bicubic sampling.
		TdV2Plane safeRef = refClean;
		std::vector<uint8_t> refFinite(static_cast<size_t>(w) * static_cast<size_t>(h), 1u);
		for (int y = ar.y0; y < ar.y1; ++y)
		{
			for (int x = ar.x0; x < ar.x1; ++x)
			{
				if (!std::isfinite(safeRef.at(x, y)))
				{
					safeRef.at(x, y) = fallbackClean.at(x, y);
					refFinite[static_cast<size_t>(y) * w + x] = 0u;
					++diag.nonFinitePixels;
				}
			}
		}
		if (diag.nonFinitePixels > 0 && standIns != nullptr)
			standIns->Engage(StandInKind::NonFiniteClosure, "WarpCleanReference non-finite ref pixel");

		ActiveSubPlaneView view{ &safeRef, ar.x0, ar.y0, ar.Width(), ar.Height() };

		auto sampleBilinearClamped = [&](double sxLocal, double syLocal) -> double
		{
			const double cx = (std::max)(0.0, (std::min)(static_cast<double>(ar.Width() - 1), sxLocal));
			const double cy = (std::max)(0.0, (std::min)(static_cast<double>(ar.Height() - 1), syLocal));
			const int ix0 = static_cast<int>(std::floor(cx));
			const int iy0 = static_cast<int>(std::floor(cy));
			const int ix1 = (std::min)(ar.Width() - 1, ix0 + 1);
			const int iy1 = (std::min)(ar.Height() - 1, iy0 + 1);
			const double fx = cx - ix0;
			const double fy = cy - iy0;
			const double v00 = view.at(ix0, iy0);
			const double v10 = view.at(ix1, iy0);
			const double v01 = view.at(ix0, iy1);
			const double v11 = view.at(ix1, iy1);
			return (v00 + (v10 - v00) * fx) * (1.0 - fy) + (v01 + (v11 - v01) * fx) * fy;
		};

		auto footprintHasNonFinite = [&](int x0Local, int y0Local, int x1Local, int y1Local) -> bool
		{
			if (diag.nonFinitePixels == 0)
				return false;
			for (int yy = y0Local; yy <= y1Local; ++yy)
			{
				const int gy = ar.y0 + (std::max)(0, (std::min)(ar.Height() - 1, yy));
				for (int xx = x0Local; xx <= x1Local; ++xx)
				{
					const int gx = ar.x0 + (std::max)(0, (std::min)(ar.Width() - 1, xx));
					if (refFinite[static_cast<size_t>(gy) * w + gx] == 0u)
						return true;
				}
			}
			return false;
		};

		for (int y = ar.y0; y < ar.y1; ++y)
		{
			const int cy = (std::min)(cellsH - 1, y / cellPx);
			for (int x = ar.x0; x < ar.x1; ++x)
			{
				const int cx = (std::min)(cellsW - 1, x / cellPx);
				const size_t cIdx = static_cast<size_t>(cy) * cellsW + cx;
				if (cellValid != nullptr && cIdx < cellValid->size() && (*cellValid)[cIdx] == 0u)
				{
					// Invalid cell motion vector (mf.valid == 0): do NOT warp with invalid MV;
					// leave fallbackClean (curClean) in outWarped with outValid = 0.
					continue;
				}
				double vx = cellVx[cIdx];
				double vy = cellVy[cIdx];
				const bool useCamH = (cameraH != nullptr && cameraH->valid &&
				                      cellCls != nullptr && cIdx < cellCls->size() &&
				                      (*cellCls)[cIdx] == RegionMotionClass::Camera);
				double sxLocal = 0.0;
				double syLocal = 0.0;
				if (useCamH)
				{
					double hsx = 0.0, hsy = 0.0;
					if (!cameraH->Project(static_cast<double>(x), static_cast<double>(y), hsx, hsy))
					{
						++diag.nonFinitePixels;
						if (outNonFiniteCells != nullptr && cIdx < outNonFiniteCells->size())
							(*outNonFiniteCells)[cIdx] = 1u;
						continue;
					}
					sxLocal = hsx - static_cast<double>(ar.x0);
					syLocal = hsy - static_cast<double>(ar.y0);
				}
				else
				{
					if (!std::isfinite(vx) || !std::isfinite(vy))
					{
						++diag.nonFinitePixels;
						if (outNonFiniteCells != nullptr && cIdx < outNonFiniteCells->size())
							(*outNonFiniteCells)[cIdx] = 1u;
						// Leave fallbackClean value in outWarped (no zero-hole) with outValid = 0.
						continue;
					}
					// Plan 6.1 / Fable L-1: Bilinearly interpolate 16-px cell vectors between cell centers when enabled,
					// strictly skipping invalid or non-finite neighbor cells so bad vectors never bleed into valid neighbors.
					if (enableSmoothWarpVectors && cellPx > 0)
					{
						const double gx = (static_cast<double>(x) + 0.5) / static_cast<double>(cellPx) - 0.5;
						const double gy = (static_cast<double>(y) + 0.5) / static_cast<double>(cellPx) - 0.5;
						const int x0 = (std::max)(0, (std::min)(cellsW - 1, static_cast<int>(std::floor(gx))));
						const int y0 = (std::max)(0, (std::min)(cellsH - 1, static_cast<int>(std::floor(gy))));
						const int x1 = (std::min)(cellsW - 1, x0 + 1);
						const int y1 = (std::min)(cellsH - 1, y0 + 1);
						const double tx = RampMath::Clamp01(gx - static_cast<double>(x0));
						const double ty = RampMath::Clamp01(gy - static_cast<double>(y0));
						const size_t cIds[4] = {
							static_cast<size_t>(y0) * cellsW + x0,
							static_cast<size_t>(y0) * cellsW + x1,
							static_cast<size_t>(y1) * cellsW + x0,
							static_cast<size_t>(y1) * cellsW + x1
						};
						const double cwts[4] = {
							(1.0 - tx) * (1.0 - ty),
							tx * (1.0 - ty),
							(1.0 - tx) * ty,
							tx * ty
						};
						double wSum = 0.0, accVx = 0.0, accVy = 0.0;
						for (int q = 0; q < 4; ++q)
						{
							const size_t qi = cIds[q];
							if (cellValid != nullptr && qi < cellValid->size() && (*cellValid)[qi] == 0u)
								continue;
							const double qvx = cellVx[qi];
							const double qvy = cellVy[qi];
							if (!std::isfinite(qvx) || !std::isfinite(qvy))
								continue;
							wSum += cwts[q];
							accVx += cwts[q] * qvx;
							accVy += cwts[q] * qvy;
						}
						if (wSum > kEngineNumFloor)
						{
							vx = accVx / wSum;
							vy = accVy / wSum;
						}
					}
					sxLocal = static_cast<double>(x - ar.x0) + vx;
					syLocal = static_cast<double>(y - ar.y0) + vy;
				}
				double val = 0.0;
				const bool inBilinBounds = sxLocal >= 0.0 && syLocal >= 0.0 &&
				                           sxLocal <= static_cast<double>(ar.Width() - 1) &&
				                           syLocal <= static_cast<double>(ar.Height() - 1);
				if (useBilinearWarp && inBilinBounds)
				{
					const double bVal = sampleBilinearClamped(sxLocal, syLocal);
					const int ix0 = static_cast<int>(std::floor(sxLocal));
					const int iy0 = static_cast<int>(std::floor(syLocal));
					outWarped.at(x, y) = bVal;
					if (std::isfinite(bVal) && !footprintHasNonFinite(ix0, iy0, ix0 + 1, iy0 + 1))
						outValid[static_cast<size_t>(y) * w + x] = 1u;
					else if (outNonFiniteCells != nullptr && cIdx < outNonFiniteCells->size())
						(*outNonFiniteCells)[cIdx] = 1u;
				}
				else if (!useBilinearWarp && VpComposed::SampleBicubic(view, sxLocal, syLocal, val) && std::isfinite(val))
				{
					const int ix0 = static_cast<int>(std::floor(sxLocal));
					const int iy0 = static_cast<int>(std::floor(syLocal));
					outWarped.at(x, y) = val;
					if (!footprintHasNonFinite(ix0 - 1, iy0 - 1, ix0 + 2, iy0 + 2))
						outValid[static_cast<size_t>(y) * w + x] = 1u;
					else if (outNonFiniteCells != nullptr && cIdx < outNonFiniteCells->size())
						(*outNonFiniteCells)[cIdx] = 1u;
				}
				else if (inBilinBounds)
				{
					// Active-rect 1-2 px border bilinear fallback (never crossing bar edges; visibly counted).
					const double bVal = sampleBilinearClamped(sxLocal, syLocal);
					const int ix0 = static_cast<int>(std::floor(sxLocal));
					const int iy0 = static_cast<int>(std::floor(syLocal));
					outWarped.at(x, y) = bVal;
					++diag.borderBilinearPixels;
					if (std::isfinite(bVal) && !footprintHasNonFinite(ix0, iy0, ix0 + 1, iy0 + 1))
						outValid[static_cast<size_t>(y) * w + x] = 1u;
					else if (outNonFiniteCells != nullptr && cIdx < outNonFiniteCells->size())
						(*outNonFiniteCells)[cIdx] = 1u;
				}
				else
				{
					// Out-of-bounds landing: fill with edge-clamped active border sample (ZERO 0.0-hole ringing!)
					// while keeping outValid == 0 so this pixel never enters moments or blending.
					outWarped.at(x, y) = sampleBilinearClamped(sxLocal, syLocal);
				}
			}
		}

		if (diag.borderBilinearPixels > 0 && standIns != nullptr)
			standIns->Engage(StandInKind::BorderBilinearFallback);
		if (diag.nonFinitePixels > 0 && standIns != nullptr)
			standIns->Engage(StandInKind::NonFiniteClosure, "WarpCleanReference non-finite motion or ref");
		return diag;
	}

	namespace RefDetail
	{
		void ComputeCompactHalfLow(const TdV2Plane& clean, const ActiveRect& ar, TdV2Plane& outL, TdV2Plane& outD3)
		{
			const int w = clean.w;
			const int h = clean.h;
			if (outL.w != w || outL.h != h)
				outL = TdV2Plane(w, h, 0.0);
			if (outD3.w != w || outD3.h != h)
				outD3 = TdV2Plane(w, h, 0.0);
			const int wHalf = (w + 1) / 2;
			const int hHalf = (h + 1) / 2;
			const int hax0 = (std::max)(0, (std::min)(wHalf, ar.x0 / 2));
			const int hay0 = (std::max)(0, (std::min)(hHalf, ar.y0 / 2));
			const int hax1 = (std::max)(hax0, (std::min)(wHalf, (ar.x1 + 1) / 2));
			const int hay1 = (std::max)(hay0, (std::min)(hHalf, (ar.y1 + 1) / 2));
			if (hax1 <= hax0 || hay1 <= hay0)
				return;
			const int hw = hax1 - hax0;
			const int hh = hay1 - hay0;
			auto clampInt = [](int v, int lo, int hi) { return (std::max)(lo, (std::min)(hi, v)); };

			std::vector<double> area(static_cast<size_t>(hw) * static_cast<size_t>(hh), 0.0);
			for (int y = 0; y < hh; ++y)
			{
				const int hy = hay0 + y;
				const int sy0 = clampInt(2 * hy, ar.y0, ar.y1 - 1);
				const int sy1 = clampInt(2 * hy + 1, ar.y0, ar.y1 - 1);
				for (int x = 0; x < hw; ++x)
				{
					const int hx = hax0 + x;
					const int sx0 = clampInt(2 * hx, ar.x0, ar.x1 - 1);
					const int sx1 = clampInt(2 * hx + 1, ar.x0, ar.x1 - 1);
					area[static_cast<size_t>(y) * hw + x] =
						(clean.at(sx0, sy0) + clean.at(sx1, sy0) + clean.at(sx0, sy1) + clean.at(sx1, sy1)) / 4.0;
				}
			}

			const auto tapsHBase = VpUnit::BandFromBase::Taps<double>(
				VpUnit::BandFromBase::HalfSigma(VpUnit::BandFromBase::kSigmaBase), 3.0, true, 0.0);
			const auto tapsHLow = VpUnit::BandFromBase::Taps<double>(
				VpUnit::BandFromBase::HalfSigma(VpUnit::BandFromBase::kSigmaLow), 3.0, true, 0.0);
			std::vector<double> gBase, gLow;
			VpUnit::BandFromBase::BlurTaps(area, gBase, hw, hh, tapsHBase, VpUnit::BandFromBase::EdgeMode::Replicate);
			VpUnit::BandFromBase::BlurTaps(area, gLow, hw, hh, tapsHLow, VpUnit::BandFromBase::EdgeMode::Replicate);

			for (int y = ar.y0; y < ar.y1; ++y)
			{
				const double uy = (std::max)(static_cast<double>(hay0),
					(std::min)(static_cast<double>(hay1 - 1), (static_cast<double>(y) - 0.5) / 2.0));
				const int iy0 = clampInt(static_cast<int>(std::floor(uy)), hay0, hay1 - 1);
				const int iy1 = (std::min)(hay1 - 1, iy0 + 1);
				const double fy = uy - static_cast<double>(iy0);
				for (int x = ar.x0; x < ar.x1; ++x)
				{
					const double ux = (std::max)(static_cast<double>(hax0),
						(std::min)(static_cast<double>(hax1 - 1), (static_cast<double>(x) - 0.5) / 2.0));
					const int ix0 = clampInt(static_cast<int>(std::floor(ux)), hax0, hax1 - 1);
					const int ix1 = (std::min)(hax1 - 1, ix0 + 1);
					const double fx = ux - static_cast<double>(ix0);
					const size_t i00 = static_cast<size_t>(iy0 - hay0) * hw + (ix0 - hax0);
					const size_t i10 = static_cast<size_t>(iy0 - hay0) * hw + (ix1 - hax0);
					const size_t i01 = static_cast<size_t>(iy1 - hay0) * hw + (ix0 - hax0);
					const size_t i11 = static_cast<size_t>(iy1 - hay0) * hw + (ix1 - hax0);
					auto bilerp = [&](const std::vector<double>& base, const std::vector<double>* low) -> double
					{
						auto v = [&](size_t i) { return low != nullptr ? (base[i] - (*low)[i]) : base[i]; };
						const double top = v(i00) + (v(i10) - v(i00)) * fx;
						const double bot = v(i01) + (v(i11) - v(i01)) * fx;
						return top * (1.0 - fy) + bot * fy;
					};
					outL.at(x, y) = bilerp(gBase, nullptr);
					outD3.at(x, y) = bilerp(gBase, &gLow);
				}
			}
		}
	} // namespace RefDetail

	ThreeBandPlanes DecomposeActiveBands(const TdV2Plane& clean, const ActiveRect& active, StandInRegistry* standIns,
	                                            bool useCompactHalfLow, double hBandTopSigma)
	{
		if (standIns != nullptr)
			standIns->Engage(StandInKind::BandMemoW2);

		ThreeBandPlanes out;
		out.L = TdV2Plane(clean.w, clean.h, 0.0);
		out.M = TdV2Plane(clean.w, clean.h, 0.0);
		out.H = TdV2Plane(clean.w, clean.h, 0.0);
		out.D3 = TdV2Plane(clean.w, clean.h, 0.0);

		const ActiveRect ar = active.ClampedTo(clean.w, clean.h);
		if (ar.Empty())
			return out;

		const int aw = ar.Width();
		const int ah = ar.Height();
		std::vector<double> sub(static_cast<size_t>(aw) * static_cast<size_t>(ah), 0.0);
		for (int y = 0; y < ah; ++y)
			for (int x = 0; x < aw; ++x)
				sub[static_cast<size_t>(y) * aw + x] = clean.at(ar.x0 + x, ar.y0 + y);

		const double effTop = ClampHBandTopSigma(hBandTopSigma);
		const bool hasTop = (effTop > 0.0);
		const auto tapsFine = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaFine, 3.0, true, 0.0);
		const auto tapsBase = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaBase, 3.0, true, 0.0);
		const auto tapsLow  = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaLow,  3.0, true, 0.0);

		std::vector<double> gFine, gTop, gBase, gLow;
		VpUnit::BandFromBase::BlurTaps(sub, gFine, aw, ah, tapsFine, VpUnit::BandFromBase::EdgeMode::Replicate);
		if (hasTop)
		{
			const auto tapsTop = VpUnit::BandFromBase::Taps<double>(effTop, 3.0, true, 0.0);
			VpUnit::BandFromBase::BlurTaps(sub, gTop, aw, ah, tapsTop, VpUnit::BandFromBase::EdgeMode::Replicate);
		}
		const std::vector<double>& topSrc = hasTop ? gTop : sub;
		if (useCompactHalfLow)
		{
			RefDetail::ComputeCompactHalfLow(clean, ar, out.L, out.D3);
			for (int y = 0; y < ah; ++y)
			{
				for (int x = 0; x < aw; ++x)
				{
					const size_t si = static_cast<size_t>(y) * aw + x;
					const int gx = ar.x0 + x;
					const int gy = ar.y0 + y;
					out.M.at(gx, gy) = gFine[si] - out.L.at(gx, gy);
					out.H.at(gx, gy) = topSrc[si] - gFine[si];
				}
			}
			return out;
		}
		VpUnit::BandFromBase::BlurTaps(sub, gBase, aw, ah, tapsBase, VpUnit::BandFromBase::EdgeMode::Replicate);
		VpUnit::BandFromBase::BlurTaps(sub, gLow,  aw, ah, tapsLow,  VpUnit::BandFromBase::EdgeMode::Replicate);

		for (int y = 0; y < ah; ++y)
		{
			for (int x = 0; x < aw; ++x)
			{
				const size_t si = static_cast<size_t>(y) * aw + x;
				const int gx = ar.x0 + x;
				const int gy = ar.y0 + y;
				const double lVal = gBase[si];
				const double mVal = gFine[si] - lVal;
				const double hVal = topSrc[si] - gFine[si];
				out.L.at(gx, gy) = lVal;
				out.M.at(gx, gy) = mVal;
				out.H.at(gx, gy) = hVal;
				out.D3.at(gx, gy) = lVal - gLow[si];
			}
		}
		return out;
	}

	bool CellMotionField::IsWellFormed(int expectedCW, int expectedCH) const
	{
		if (expectedCW <= 0 || expectedCH <= 0 || cellsW != expectedCW || cellsH != expectedCH)
			return false;
		const size_t n = static_cast<size_t>(expectedCW) * static_cast<size_t>(expectedCH);
		return vx.size() == n && vy.size() == n &&
		       camVx.size() == n && camVy.size() == n &&
		       cls.size() == n && valid.size() == n &&
		       (confidence.empty() || confidence.size() == n) &&
		       (fbErrorPx.empty() || fbErrorPx.size() == n);
	}

	CellMotionField CellMotionField::Uniform(int cw, int ch, double mvx, double mvy,
	                               double cvx, double cvy, RegionMotionClass c)
	{
		CellMotionField f;
		f.cellsW = cw;
		f.cellsH = ch;
		const size_t n = static_cast<size_t>(cw) * static_cast<size_t>(ch);
		f.vx.assign(n, mvx);
		f.vy.assign(n, mvy);
		f.camVx.assign(n, cvx);
		f.camVy.assign(n, cvy);
		f.cls.assign(n, c);
		f.valid.assign(n, 1u);
		return f;
	}

	MotionGateResult EvaluateCameraRelativeMotionGate(
		const CellMotionField& mf,
		StandInRegistry* standIns,
		bool enableHardFbOcclusionGate,
		int frameSpan,
		const std::vector<uint8_t>* fastObjectMask,
		bool enableTrajectoryDilation,
		int cellPx,
		bool enableEvidenceMotionGate)
	{
		MotionGateResult out;
		if (!mf.IsWellFormed(mf.cellsW, mf.cellsH))
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::MotionFieldStandIn, "EvaluateCameraRelativeMotionGate malformed field");
			return out;
		}
		const size_t n = static_cast<size_t>(mf.cellsW) * static_cast<size_t>(mf.cellsH);
		out.gateL.assign(n, 0.0);
		out.gateMH.assign(n, 0.0);
		out.gateH.assign(n, 0.0);
		out.nonFiniteCellMask.assign(n, 0u);

		const int absSpan = NormalizeFrameSpan(frameSpan);
		const double invSpan = 1.0 / static_cast<double>(absSpan);
		const double effCellPx = static_cast<double>(cellPx > 0 ? cellPx : kCanonicalBlockPx);
		const double invCellPx = 1.0 / effCellPx;

		std::vector<double> relVx(n, 0.0);
		std::vector<double> relVy(n, 0.0);
		std::vector<double> spanDistPx(n, 0.0);
		std::vector<double> relSpeed(n, 0.0);
		std::vector<double> cellConf(n, 1.0);
		std::vector<double> cellFbGate(n, 1.0);
		std::vector<double> cellFbErr(n, 0.0);
		std::vector<uint8_t> fastObjHit(n, 0u);
		std::vector<uint8_t> finiteCell(n, 0u);
		const bool hasConf = !mf.confidence.empty();
		const bool hasFbErr = !mf.fbErrorPx.empty();
		const bool hasFastObjMask = (fastObjectMask != nullptr && !fastObjectMask->empty());
		for (size_t i = 0; i < n; ++i)
		{
			if (hasFastObjMask && i < fastObjectMask->size() && (*fastObjectMask)[i] != 0u)
			{
				fastObjHit[i] = 1u;
				++out.fastObjectMaskedCells;
			}
			if (!mf.valid[i])
				continue;
			if (!std::isfinite(mf.vx[i]) || !std::isfinite(mf.vy[i]) ||
			    !std::isfinite(mf.camVx[i]) || !std::isfinite(mf.camVy[i]))
			{
				out.nonFiniteCellMask[i] = 1u;
				++out.nonFiniteCells;
				continue;
			}
			if (hasConf)
			{
				const double rawConf = mf.confidence[i];
				if (!std::isfinite(rawConf))
				{
					out.nonFiniteCellMask[i] = 1u;
					++out.nonFiniteCells;
					continue;
				}
				cellConf[i] = RampMath::Clamp01(rawConf);
			}
			if (hasFbErr)
			{
				const double rawFb = mf.fbErrorPx[i];
				if (!std::isfinite(rawFb) || rawFb < 0.0)
				{
					out.nonFiniteCellMask[i] = 1u;
					++out.nonFiniteCells;
					continue;
				}
				cellFbErr[i] = rawFb;
				if (enableHardFbOcclusionGate)
				{
					// Pass 4 C1 continuous forward/backward occlusion ramp: 1.0 at <= 0.25 px, exact 0.0 at >= 1.0 px.
					cellFbGate[i] = 1.0 - RampMath::Smoothstep(kStillObjectSpeedPx, kHardFbOcclusionPx, rawFb);
				}
			}
			finiteCell[i] = 1u;
			const double dvx = mf.vx[i] - mf.camVx[i];
			const double dvy = mf.vy[i] - mf.camVy[i];
			const double spanLen = std::sqrt(dvx * dvx + dvy * dvy);
			relVx[i] = dvx;
			relVy[i] = dvy;
			spanDistPx[i] = spanLen;
			relSpeed[i] = spanLen * invSpan;
		}
		if (out.nonFiniteCells > 0 && standIns != nullptr)
			standIns->Engage(StandInKind::NonFiniteClosure, "EvaluateCameraRelativeMotionGate non-finite vector, confidence, or fbErrorPx");
		if (out.fastObjectMaskedCells > 0 && standIns != nullptr)
			standIns->Engage(StandInKind::FastObjectMaskActive, "EvaluateCameraRelativeMotionGate fastObjectMask hard-0 veto");

		// M1A: Precompute 4-neighbor motion-boundary shear s_shear = max_{4-nbr} ||v_rel(nbr) - v_rel(self)|| / max(1, |dt|).
		std::vector<double> cellShear;
		if (enableEvidenceMotionGate)
		{
			cellShear.assign(n, 0.0);
			constexpr int kDx4[4] = { -1, 1, 0, 0 };
			constexpr int kDy4[4] = { 0, 0, -1, 1 };
			for (int cy = 0; cy < mf.cellsH; ++cy)
			{
				for (int cx = 0; cx < mf.cellsW; ++cx)
				{
					const size_t idx = static_cast<size_t>(cy) * mf.cellsW + cx;
					if (!finiteCell[idx] || mf.cls[idx] == RegionMotionClass::Overlay)
						continue;
					double maxShear = 0.0;
					for (int k4 = 0; k4 < 4; ++k4)
					{
						const int nx = cx + kDx4[k4];
						const int ny = cy + kDy4[k4];
						if (nx < 0 || nx >= mf.cellsW || ny < 0 || ny >= mf.cellsH)
							continue;
						const size_t nIdx = static_cast<size_t>(ny) * mf.cellsW + nx;
						if (!finiteCell[nIdx] || mf.cls[nIdx] == RegionMotionClass::Overlay)
							continue;
						const double ddx = relVx[nIdx] - relVx[idx];
						const double ddy = relVy[nIdx] - relVy[idx];
						const double sh = std::sqrt(ddx * ddx + ddy * ddy) * invSpan;
						if (sh > maxShear)
							maxShear = sh;
					}
					cellShear[idx] = maxShear;
				}
			}
		}

		const int maxRad = enableTrajectoryDilation ? kMaxTrajectoryDilationCells : 1;
		for (int cy = 0; cy < mf.cellsH; ++cy)
		{
			for (int cx = 0; cx < mf.cellsW; ++cx)
			{
				const size_t idx = static_cast<size_t>(cy) * mf.cellsW + cx;
				if (!finiteCell[idx])
					continue;
				const RegionMotionClass c = mf.cls[idx];
				const double fbGate = cellFbGate[idx];
				if (c == RegionMotionClass::Overlay || fastObjHit[idx] != 0u || fbGate <= 0.0)
				{
					// Hard drop on overlays/subtitles, upstream fastObjectMask hits, and >= 1.0 px FB occlusion across ALL bands.
					out.gateL[idx] = 0.0;
					out.gateMH[idx] = 0.0;
					out.gateH[idx] = 0.0;
					continue;
				}

				if (enableEvidenceMotionGate)
				{
					const double selfShear = cellShear[idx];
					const bool lockedInterior = hasFbErr && enableHardFbOcclusionGate &&
					                            (cellFbErr[idx] <= kStillObjectSpeedPx) &&
					                            (selfShear <= kStillObjectSpeedPx);
					double fbDilatedSpd = 0.0;
					if (!lockedInterior)
					{
						for (int dy = -maxRad; dy <= maxRad; ++dy)
						{
							const int ny = cy + dy;
							if (ny < 0 || ny >= mf.cellsH) continue;
							for (int dx = -maxRad; dx <= maxRad; ++dx)
							{
								if (dx == 0 && dy == 0) continue;
								const int nx = cx + dx;
								if (nx < 0 || nx >= mf.cellsW) continue;
								const size_t nIdx = static_cast<size_t>(ny) * mf.cellsW + nx;
								if (!finiteCell[nIdx] || mf.cls[nIdx] == RegionMotionClass::Overlay)
									continue;

								// Emit trajectory dilation ONLY from cells with actual disocclusion/tracking failure
								// (fbErr > 0.25 px, s_shear > 0.25 px/f, or fastObjHit).
								const double nShear = cellShear[nIdx];
								const double nFbStr = (fastObjHit[nIdx] != 0u)
									? 1.0
									: (enableHardFbOcclusionGate
										? SmoothstepC1(kStillObjectSpeedPx, kHardFbOcclusionPx, cellFbErr[nIdx])
										: 0.0);
								const double nShearStr = SmoothstepC1(kStillObjectSpeedPx, kFastObjectCutoffPx, nShear);
								const double emitStr = nShearStr > nFbStr ? nShearStr : nFbStr;
								if (emitStr <= 0.0)
									continue;

								if (!hasFbErr && nFbStr <= 0.0 && selfShear <= kStillObjectSpeedPx)
								{
									const double vDiff = std::hypot(relVx[nIdx] - relVx[idx], relVy[nIdx] - relVy[idx]) * invSpan;
									if (vDiff <= kStillObjectSpeedPx)
										continue;
								}

								const double emitSpd = nShear > (nFbStr * kFastObjectCutoffPx) ? nShear : (nFbStr * kFastObjectCutoffPx);
								if (!enableTrajectoryDilation)
								{
									const double cand = emitSpd * emitStr;
									if (cand > fbDilatedSpd)
										fbDilatedSpd = cand;
									continue;
								}

								const double lenPx = spanDistPx[nIdx];
								const double reachCells = (std::min)(static_cast<double>(kMaxTrajectoryDilationCells), lenPx * invCellPx);
								const double pCx = static_cast<double>(cx - nx);
								const double pCy = static_cast<double>(cy - ny);
								double geomWeight = 0.0;
								if (lenPx > kStillObjectSpeedPx)
								{
									const double ux = relVx[nIdx] / lenPx;
									const double uy = relVy[nIdx] / lenPx;
									const double dPar = std::fabs(pCx * ux + pCy * uy);
									const double dSq = pCx * pCx + pCy * pCy;
									const double dPerp = std::sqrt((std::max)(0.0, dSq - dPar * dPar));
									const double alongW = 1.0 - SmoothstepC1(1.0 + reachCells, 1.5 + reachCells, dPar);
									const double perpW = 1.0 - SmoothstepC1(0.25, 0.75, dPerp);
									geomWeight = alongW * perpW;
								}
								else if (nFbStr > 0.0 && std::abs(dx) <= 1 && std::abs(dy) <= 1)
								{
									geomWeight = nFbStr;
								}
								const double cand = emitSpd * emitStr * geomWeight;
								if (cand > fbDilatedSpd)
									fbDilatedSpd = cand;
							}
						}
					}

					const double effShear = selfShear > fbDilatedSpd ? selfShear : fbDilatedSpd;
					const double shearGateLM = 1.0 - SmoothstepC1(kStillObjectSpeedPx, kFastObjectCutoffPx, effShear);
					const double shearGateH = 1.0 - SmoothstepC1(kStillObjectSpeedPx, kFastFineCutoffPx, effShear);
					const double reliability = cellConf[idx] * fbGate;

					out.gateL[idx] = shearGateLM * reliability;
					if (c == RegionMotionClass::DynamicTexture)
					{
						out.gateMH[idx] = 0.0;
						out.gateH[idx] = 0.0;
					}
					else
					{
						out.gateMH[idx] = shearGateLM * reliability;
						out.gateH[idx] = shearGateH * reliability;
					}
					continue;
				}

				// Continuous C1 speed-scaled trajectory-aligned (+/- v_rel) silhouette dilation (default ON)
				// vs legacy isotropic 3x3 selective dilation (when enableTrajectoryDilation == false).
				double dilatedSpeed = relSpeed[idx];
				for (int dy = -maxRad; dy <= maxRad; ++dy)
				{
					const int ny = cy + dy;
					if (ny < 0 || ny >= mf.cellsH) continue;
					for (int dx = -maxRad; dx <= maxRad; ++dx)
					{
						if (dx == 0 && dy == 0) continue;
						const int nx = cx + dx;
						if (nx < 0 || nx >= mf.cellsW) continue;
						const size_t nIdx = static_cast<size_t>(ny) * mf.cellsW + nx;
						if (!finiteCell[nIdx] || mf.cls[nIdx] == RegionMotionClass::Overlay)
							continue;

						const double nSpd = relSpeed[nIdx];
						const double nFbStr = (fastObjHit[nIdx] != 0u)
							? 1.0
							: (enableHardFbOcclusionGate
								? RampMath::Smoothstep(kStillObjectSpeedPx, kHardFbOcclusionPx, cellFbErr[nIdx])
								: 0.0);
						const double nSpdStr = RampMath::Smoothstep(kStillObjectSpeedPx, kFastObjectCutoffPx, nSpd);
						const double emitStr = nSpdStr > nFbStr ? nSpdStr : nFbStr;
						if (emitStr <= 0.0)
							continue;

						const double emitSpd = nSpd > (nFbStr * kFastObjectCutoffPx) ? nSpd : (nFbStr * kFastObjectCutoffPx);
						if (!enableTrajectoryDilation)
						{
							const double cand = emitSpd * emitStr;
							if (cand > dilatedSpeed)
								dilatedSpeed = cand;
							continue;
						}

						const double lenPx = spanDistPx[nIdx];
						const double reachCells = (std::min)(static_cast<double>(kMaxTrajectoryDilationCells), lenPx * invCellPx);
						const double pCx = static_cast<double>(cx - nx);
						const double pCy = static_cast<double>(cy - ny);
						double geomWeight = 0.0;
						if (lenPx > kStillObjectSpeedPx)
						{
							const double ux = relVx[nIdx] / lenPx;
							const double uy = relVy[nIdx] / lenPx;
							const double dPar = std::fabs(pCx * ux + pCy * uy);
							const double dSq = pCx * pCx + pCy * pCy;
							const double dPerp = std::sqrt((std::max)(0.0, dSq - dPar * dPar));
							// Continuous C1 cell-interval overlap fade (1.0 + reachCells -> 1.5 + reachCells, matching half-cell perpW
							// width [0.25, 0.75], ZERO ceil() jump): full 1-cell along-track disocclusion protection for fast movers
							// without overshooting clean cells beyond the actual sweep reach, and speed-scaled emitStr (ZERO slow-head moat!).
							const double alongW = 1.0 - RampMath::Smoothstep(1.0 + reachCells, 1.5 + reachCells, dPar);
							const double perpW = 1.0 - RampMath::Smoothstep(0.25, 0.75, dPerp);
							geomWeight = alongW * perpW;
						}
						else if (nFbStr > 0.0 && std::abs(dx) <= 1 && std::abs(dy) <= 1)
						{
							// Directionless untrusted/masked cell: smooth 1-cell guard only.
							geomWeight = nFbStr;
						}
						const double cand = emitSpd * emitStr * geomWeight;
						if (cand > dilatedSpeed)
							dilatedSpeed = cand;
					}
				}

				// Continuous C1 speed fades: L/M ramp [0.25, 2.0] px/f (hard 0 at >= 2.0 px/f);
				// fine band H ramps tighter [0.25, 1.0] px/f (hard 0 at >= 1.0 px/f).
				const double speedGateLM = 1.0 - RampMath::Smoothstep(kStillObjectSpeedPx, kFastObjectCutoffPx, dilatedSpeed);
				const double speedGateH = 1.0 - RampMath::Smoothstep(kStillObjectSpeedPx, kFastFineCutoffPx, dilatedSpeed);
				const double reliability = cellConf[idx] * fbGate;

				out.gateL[idx] = ((c == RegionMotionClass::Object) ? speedGateLM : 1.0) * reliability;
				if (c == RegionMotionClass::DynamicTexture)
				{
					out.gateMH[idx] = 0.0;
					out.gateH[idx] = 0.0;
				}
				else
				{
					out.gateMH[idx] = speedGateLM * reliability;
					out.gateH[idx] = speedGateH * reliability;
				}
			}
		}
		return out;
	}

	namespace
	{
		std::vector<FocusCellInfo> EvaluateFocusGuardStandInImpl(
			const ThreeBandPlanes& curBands,
			const std::vector<ThreeBandPlanes>& refBands,
			const ActiveRect& active,
			int cellsW,
			int cellsH,
			int cellPx,
			int sourceBits,
			double stepTotalVar,
			const std::vector<uint8_t>* explicitFocusChangeCells,
			StandInRegistry* standIns,
			const std::vector<uint8_t>* explicitDefocusedCells,
			const std::vector<double>* cellStepScales,
			const std::vector<const std::vector<double>*>* refMotionVx,
			const std::vector<const std::vector<double>*>* refMotionVy,
			bool bilinearWarp)
		{
		if (standIns != nullptr)
			standIns->Engage(StandInKind::FocusMapK32);

		const size_t numCells = static_cast<size_t>(cellsW) * static_cast<size_t>(cellsH);
		std::vector<FocusCellInfo> info(numCells);
		// Map full-spectrum noise variance into the exact (M + D3) band-energy domain via BandFromBase's
		// 2D white-noise transfer gain gainMD3 = ||M||_2^2 + ||D3||_2^2 (~= 0.05589), floored by the exact
		// bit-depth-scaled 1-LSB uniform quantization noise variance (DepthScale(sourceBits)^2 / 12), at 0-dB SNR (2 * N).
		const BandWhiteNoiseGains focusGains = ComputeBandWhiteNoiseGains();
		const double gainMD3 = focusGains.mid + focusGains.d3;
		const double depthScale = DepthScale(sourceBits);
		const double baseQuantVar = (kDefaultStepPriorLsb * depthScale * kDefaultStepPriorLsb * depthScale) / 12.0;
		const double stepNoiseVar = (std::max)(0.0, stepTotalVar);
		const double effNoiseVar = (std::max)(baseQuantVar, stepNoiseVar);
		const double structureFloor = 2.0 * gainMD3 * effNoiseVar;
		const double fSharp = AnalyticalEdgeFocusRatio(0.0);
		const double fDefocus = AnalyticalEdgeFocusRatio(VpUnit::BandFromBase::kSigmaBase);
		const double fShiftDelta = fSharp - fDefocus;
		// Exact M-band passband supremum ||H_M||_inf (matches a2BandPeakSq[1] and ApplyTransformUnknownBound 1:1).
		const double s1SqF = VpUnit::BandFromBase::kSigmaFine * VpUnit::BandFromBase::kSigmaFine;
		const double s2SqF = VpUnit::BandFromBase::kSigmaBase * VpUnit::BandFromBase::kSigmaBase;
		const double wStarSqF = (2.0 * std::log(VpUnit::BandFromBase::kSigmaBase / VpUnit::BandFromBase::kSigmaFine)) / (s2SqF - s1SqF);
		const double hmPeakF = std::exp(-(s1SqF * wStarSqF) / 2.0) - std::exp(-(s2SqF * wStarSqF) / 2.0);

		const ActiveRect ar = active.ClampedTo(curBands.M.w, curBands.M.h);

		auto cellFocusRatio = [&](const ThreeBandPlanes& b, int cx, int cy, double& outTotalEnergy, double& outM2) -> double
		{
			const int x0 = (std::max)(ar.x0, cx * cellPx);
			const int y0 = (std::max)(ar.y0, cy * cellPx);
			const int x1 = (std::min)(ar.x1, (cx + 1) * cellPx);
			const int y1 = (std::min)(ar.y1, (cy + 1) * cellPx);
			double e2 = 0.0, e3 = 0.0;
			size_t cnt = 0;
			for (int y = y0; y < y1; ++y)
			{
				for (int x = x0; x < x1; ++x)
				{
					const double m = b.M.at(x, y);
					const double d3 = b.D3.at(x, y);
					e2 += m * m;
					e3 += d3 * d3;
					++cnt;
				}
			}
			if (cnt == 0)
			{
				outTotalEnergy = 0.0;
				outM2 = 0.0;
				return 1.0;
			}
			const double invC = 1.0 / static_cast<double>(cnt);
			const double m2 = e2 * invC;
			const double m3 = e3 * invC;
			outM2 = m2;
			outTotalEnergy = m2 + m3;
			return outTotalEnergy > kEngineNumFloor ? (m2 / (outTotalEnergy + kEngineNumFloor)) : 1.0;
		};

		for (int cy = 0; cy < cellsH; ++cy)
		{
			for (int cx = 0; cx < cellsW; ++cx)
			{
				const size_t idx = static_cast<size_t>(cy) * cellsW + cx;
				double curEnergy = 0.0, curM2 = 0.0;
				const double curF = cellFocusRatio(curBands, cx, cy, curEnergy, curM2);
				info[idx].focusRatio = curF;

				// Per-cell AQ/PQ step scaling of coding noise variance & structure floor (homogeneous degree 2 in stepDelta).
				double cellScale = 1.0;
				if (cellStepScales != nullptr && idx < cellStepScales->size())
				{
					const double sv = (*cellStepScales)[idx];
					if (std::isfinite(sv) && sv > 0.0)
						cellScale = sv < kCellStepScaleMin ? kCellStepScaleMin : (sv > kCellStepScaleMax ? kCellStepScaleMax : sv);
				}
				const double cellStepScaleSq = cellScale * cellScale;
				const double cellStepNoiseVar = (stepNoiseVar > 0.0 ? effNoiseVar : 0.0) * cellStepScaleSq;
				const double cellStructureFloor = structureFloor * cellStepScaleSq;
				// Exact 3-sigma M-band Parseval passband bound (decoupled from TD-U3 pixelBoundKappa):
				// any M-band RMS drop <= 3 * sqrt(cellStepNoiseVar) * ||H_M||_inf can arise from lawful B-frame quantization!
				const double quantMidRmsBound = std::sqrt(kHuberKneeSq) * std::sqrt(cellStepNoiseVar) * hmPeakF;

				// Noise-debiased focus ratio for optical bokeh / rack-focus detection:
				// White coding noise passes ~6.5x more variance into M (gains.mid) than D3 (gains.d3);
				// subtracting exact BandFromBase white-noise variance restores the true optical focus ratio.
				const double curM3 = (std::max)(0.0, curEnergy - curM2);
				const double cleanM2 = (std::max)(0.0, curM2 - cellStepNoiseVar * focusGains.mid);
				const double cleanM3 = (std::max)(0.0, curM3 - cellStepNoiseVar * focusGains.d3);
				const double curFDebiased = (cleanM2 + cleanM3 > kEngineNumFloor)
					? (cleanM2 / (cleanM2 + cleanM3 + kEngineNumFloor))
					: curF;
				info[idx].curFDebiased = curFDebiased;
				info[idx].curEnergy = curEnergy;
				info[idx].curM2 = curM2;
				info[idx].quantMidRmsBound = quantMidRmsBound;

				if (curEnergy > cellStructureFloor && curFDebiased <= fDefocus)
					info[idx].isDefocused = true;

				if (explicitDefocusedCells != nullptr && idx < explicitDefocusedCells->size() && (*explicitDefocusedCells)[idx] != 0)
					info[idx].isExplicitBokeh = true;

				if (explicitFocusChangeCells != nullptr && idx < explicitFocusChangeCells->size() && (*explicitFocusChangeCells)[idx] != 0)
				{
					info[idx].explicitFocusChange = true;
					info[idx].focusChange = true;
				}
				// Always record per-ref noise-debiased focus ratios & energies (for Stage A4-1 matched-focus bokeh tailoring)
				// and detect genuine focal-plane shift (rack focus) along motion respecting 2D Parseval's theorem.
				const size_t nRefB = refBands.size() < static_cast<size_t>(kMaxBlendRefs)
					? refBands.size() : static_cast<size_t>(kMaxBlendRefs);
				for (size_t rk = 0; rk < nRefB; ++rk)
				{
					double refEnergy = 0.0, refM2 = 0.0;
					const double refF = cellFocusRatio(refBands[rk], cx, cy, refEnergy, refM2);
					const double refM3 = (std::max)(0.0, refEnergy - refM2);
					double betaM = 1.0;
					if (refMotionVx != nullptr && refMotionVy != nullptr &&
					    rk < refMotionVx->size() && rk < refMotionVy->size() &&
					    (*refMotionVx)[rk] != nullptr && (*refMotionVy)[rk] != nullptr &&
					    idx < (*refMotionVx)[rk]->size() && idx < (*refMotionVy)[rk]->size())
					{
						betaM = BandWarpVarianceGain(1, bilinearWarp, (*(*refMotionVx)[rk])[idx], (*(*refMotionVy)[rk])[idx]);
					}
					const double cleanRefM2Raw = (std::max)(0.0, refM2 - baseQuantVar * focusGains.mid * betaM);
					const double cleanRefM2Deb = cleanRefM2Raw / (std::max)(0.05, betaM);
					const double cleanRefM3 = (std::max)(0.0, refM3 - baseQuantVar * focusGains.d3);
					const double refFDebiasedRaw = (cleanRefM2Raw + cleanRefM3 > kEngineNumFloor)
						? (cleanRefM2Raw / (cleanRefM2Raw + cleanRefM3 + kEngineNumFloor))
						: refF;
					const double refFDebiased = (cleanRefM2Deb + cleanRefM3 > kEngineNumFloor)
						? (cleanRefM2Deb / (cleanRefM2Deb + cleanRefM3 + kEngineNumFloor))
						: refF;
					const double refM2Deb = baseQuantVar * focusGains.mid + cleanRefM2Deb;
					info[idx].refFDebiased[rk] = refFDebiased;
					info[idx].refEnergy[rk] = refM2Deb + refM3;
					info[idx].refM2[rk] = refM2Deb;
					if (!info[idx].focusChange &&
					    refEnergy > cellStructureFloor && curM2 < refM2 && curFDebiased < fSharp &&
					    (refFDebiasedRaw - curFDebiased) > fShiftDelta &&
					    (std::sqrt(refM2) - std::sqrt(curM2)) > quantMidRmsBound)
					{
						info[idx].focusChange = true;
					}
				}
			}
		}
		return info;
		}
	}

	std::vector<FocusCellInfo> EvaluateFocusGuardStandIn(
		const ThreeBandPlanes& curBands,
		const std::vector<ThreeBandPlanes>& refBands,
		const ActiveRect& active,
		int cellsW,
		int cellsH,
		int cellPx,
		int sourceBits,
		double stepTotalVar,
		const std::vector<uint8_t>* explicitFocusChangeCells,
		StandInRegistry* standIns,
		const std::vector<uint8_t>* explicitDefocusedCells,
		const std::vector<double>* cellStepScales)
	{
		return EvaluateFocusGuardStandInImpl(
			curBands, refBands, active, cellsW, cellsH, cellPx, sourceBits, stepTotalVar,
			explicitFocusChangeCells, standIns, explicitDefocusedCells, cellStepScales,
			nullptr, nullptr, false);
	}

	double SpatialBilinearHuberWeight(
		const double* cellWeights,
		const double* cellDiagC,
		int cellsW,
		int cellsH,
		double pxX,
		double pxY,
		int cellPx,
		double diff)
	{
		if (cellWeights == nullptr || cellDiagC == nullptr || cellsW <= 0 || cellsH <= 0 || cellPx <= 0 ||
		    !std::isfinite(pxX) || !std::isfinite(pxY) || !std::isfinite(diff))
		{
			return 0.0;
		}
		const double gx = (pxX + 0.5) / static_cast<double>(cellPx) - 0.5;
		const double gy = (pxY + 0.5) / static_cast<double>(cellPx) - 0.5;
		const int x0 = (std::max)(0, (std::min)(cellsW - 1, static_cast<int>(std::floor(gx))));
		const int y0 = (std::max)(0, (std::min)(cellsH - 1, static_cast<int>(std::floor(gy))));
		const int x1 = (std::min)(cellsW - 1, x0 + 1);
		const int y1 = (std::min)(cellsH - 1, y0 + 1);
		const double tx = RampMath::Clamp01(gx - static_cast<double>(x0));
		const double ty = RampMath::Clamp01(gy - static_cast<double>(y0));

		const size_t i00 = static_cast<size_t>(y0) * cellsW + x0;
		const size_t i10 = static_cast<size_t>(y0) * cellsW + x1;
		const size_t i01 = static_cast<size_t>(y1) * cellsW + x0;
		const size_t i11 = static_cast<size_t>(y1) * cellsW + x1;

		const double w00 = cellWeights[i00];
		const double w10 = cellWeights[i10];
		const double w01 = cellWeights[i01];
		const double w11 = cellWeights[i11];
		const double d00 = cellDiagC[i00];
		const double d10 = cellDiagC[i10];
		const double d01 = cellDiagC[i01];
		const double d11 = cellDiagC[i11];
		if (!std::isfinite(w00) || !std::isfinite(w10) || !std::isfinite(w01) || !std::isfinite(w11) ||
		    !std::isfinite(d00) || !std::isfinite(d10) || !std::isfinite(d01) || !std::isfinite(d11))
		{
			return 0.0;
		}

		const double t00 = w00 * HuberPixelTaper(diff, d00);
		const double t10 = w10 * HuberPixelTaper(diff, d10);
		const double t01 = w01 * HuberPixelTaper(diff, d01);
		const double t11 = w11 * HuberPixelTaper(diff, d11);
		const double top = t00 + (t10 - t00) * tx;
		const double bot = t01 + (t11 - t01) * tx;
		return top + (bot - top) * ty;
	}

	double SpatialBilinearHuberWeightRenorm(
		const double* cellWeights,
		const double* cellDiagC,
		const uint8_t* cellBandActive,
		int cellsW,
		int cellsH,
		double pxX,
		double pxY,
		int cellPx,
		double diff)
	{
		if (cellWeights == nullptr || cellDiagC == nullptr || cellsW <= 0 || cellsH <= 0 || cellPx <= 0 ||
		    !std::isfinite(pxX) || !std::isfinite(pxY) || !std::isfinite(diff))
		{
			return 0.0;
		}
		const double gx = (pxX + 0.5) / static_cast<double>(cellPx) - 0.5;
		const double gy = (pxY + 0.5) / static_cast<double>(cellPx) - 0.5;
		const int x0 = (std::max)(0, (std::min)(cellsW - 1, static_cast<int>(std::floor(gx))));
		const int y0 = (std::max)(0, (std::min)(cellsH - 1, static_cast<int>(std::floor(gy))));
		const int x1 = (std::min)(cellsW - 1, x0 + 1);
		const int y1 = (std::min)(cellsH - 1, y0 + 1);
		const double tx = RampMath::Clamp01(gx - static_cast<double>(x0));
		const double ty = RampMath::Clamp01(gy - static_cast<double>(y0));

		const size_t i00 = static_cast<size_t>(y0) * cellsW + x0;
		const size_t i10 = static_cast<size_t>(y0) * cellsW + x1;
		const size_t i01 = static_cast<size_t>(y1) * cellsW + x0;
		const size_t i11 = static_cast<size_t>(y1) * cellsW + x1;

		const double w00 = cellWeights[i00];
		const double w10 = cellWeights[i10];
		const double w01 = cellWeights[i01];
		const double w11 = cellWeights[i11];
		const double d00 = cellDiagC[i00];
		const double d10 = cellDiagC[i10];
		const double d01 = cellDiagC[i01];
		const double d11 = cellDiagC[i11];
		if (!std::isfinite(w00) || !std::isfinite(w10) || !std::isfinite(w01) || !std::isfinite(w11) ||
		    !std::isfinite(d00) || !std::isfinite(d10) || !std::isfinite(d01) || !std::isfinite(d11))
		{
			return 0.0;
		}

		const double a00 = (1.0 - tx) * (1.0 - ty);
		const double a10 = tx * (1.0 - ty);
		const double a01 = (1.0 - tx) * ty;
		const double a11 = tx * ty;

		const double t00 = w00 * HuberPixelTaper(diff, d00);
		const double t10 = w10 * HuberPixelTaper(diff, d10);
		const double t01 = w01 * HuberPixelTaper(diff, d01);
		const double t11 = w11 * HuberPixelTaper(diff, d11);
		const double numer = a00 * t00 + a10 * t10 + a01 * t01 + a11 * t11;

		const bool act00 = (cellBandActive != nullptr) ? (cellBandActive[i00] != 0u) : (w00 > 0.0);
		const bool act10 = (cellBandActive != nullptr) ? (cellBandActive[i10] != 0u) : (w10 > 0.0);
		const bool act01 = (cellBandActive != nullptr) ? (cellBandActive[i01] != 0u) : (w01 > 0.0);
		const bool act11 = (cellBandActive != nullptr) ? (cellBandActive[i11] != 0u) : (w11 > 0.0);
		const double activeSum = (act00 ? a00 : 0.0) + (act10 ? a10 : 0.0) + (act01 ? a01 : 0.0) + (act11 ? a11 : 0.0);
		return (activeSum > kEngineNumFloor) ? (numer / activeSum) : 0.0;
	}

	double SpatialGuidedBilinearWeight(
		const double* cellWeights,
		const double* cellDiagC,
		const double* cellMeanY,
		const double* cellStdY,
		int cellsW,
		int cellsH,
		double pxX,
		double pxY,
		int cellPx,
		double diff,
		double cleanY,
		double quantSigmaFloor,
		bool enableHuber)
	{
		if (cellWeights == nullptr || cellMeanY == nullptr || cellStdY == nullptr ||
		    (enableHuber && cellDiagC == nullptr) ||
		    cellsW <= 0 || cellsH <= 0 || cellPx <= 0 ||
		    !std::isfinite(pxX) || !std::isfinite(pxY) || !std::isfinite(diff) || !std::isfinite(cleanY))
		{
			return 0.0;
		}
		const double gx = (pxX + 0.5) / static_cast<double>(cellPx) - 0.5;
		const double gy = (pxY + 0.5) / static_cast<double>(cellPx) - 0.5;
		const int x0 = (std::max)(0, (std::min)(cellsW - 1, static_cast<int>(std::floor(gx))));
		const int y0 = (std::max)(0, (std::min)(cellsH - 1, static_cast<int>(std::floor(gy))));
		const int x1 = (std::min)(cellsW - 1, x0 + 1);
		const int y1 = (std::min)(cellsH - 1, y0 + 1);
		const double tx = RampMath::Clamp01(gx - static_cast<double>(x0));
		const double ty = RampMath::Clamp01(gy - static_cast<double>(y0));

		const size_t i00 = static_cast<size_t>(y0) * cellsW + x0;
		const size_t i10 = static_cast<size_t>(y0) * cellsW + x1;
		const size_t i01 = static_cast<size_t>(y1) * cellsW + x0;
		const size_t i11 = static_cast<size_t>(y1) * cellsW + x1;

		const double w00 = cellWeights[i00], w10 = cellWeights[i10], w01 = cellWeights[i01], w11 = cellWeights[i11];
		if (!std::isfinite(w00) || !std::isfinite(w10) || !std::isfinite(w01) || !std::isfinite(w11))
			return 0.0;

		double t00 = w00, t10 = w10, t01 = w01, t11 = w11;
		if (enableHuber)
		{
			const double d00 = cellDiagC[i00], d10 = cellDiagC[i10], d01 = cellDiagC[i01], d11 = cellDiagC[i11];
			if (!std::isfinite(d00) || !std::isfinite(d10) || !std::isfinite(d01) || !std::isfinite(d11))
				return 0.0;
			t00 *= HuberPixelTaper(diff, d00);
			t10 *= HuberPixelTaper(diff, d10);
			t01 *= HuberPixelTaper(diff, d01);
			t11 *= HuberPixelTaper(diff, d11);
		}

		const double s00 = (1.0 - tx) * (1.0 - ty);
		const double s10 = tx * (1.0 - ty);
		const double s01 = (1.0 - tx) * ty;
		const double s11 = tx * ty;

		const double baseQuantSigma = std::sqrt((kDefaultStepPriorLsb * kDefaultStepPriorLsb) / 12.0);
		const double effQuantFloor = (std::isfinite(quantSigmaFloor) && quantSigmaFloor > 0.0)
			? quantSigmaFloor
			: baseQuantSigma;

		auto rangeAffinity = [&](size_t idx) -> double
		{
			const double m = cellMeanY[idx];
			const double sd = cellStdY[idx];
			if (!std::isfinite(m) || !std::isfinite(sd))
				return 1.0;
			const double sigL = sd > effQuantFloor ? sd : effQuantFloor;
			const double dL = cleanY - m;
			return std::exp(-(dL * dL) / (2.0 * sigL * sigL));
		};

		const double sw00 = s00 * rangeAffinity(i00);
		const double sw10 = s10 * rangeAffinity(i10);
		const double sw01 = s01 * rangeAffinity(i01);
		const double sw11 = s11 * rangeAffinity(i11);
		const double swSum = sw00 + sw10 + sw01 + sw11;
		if (swSum > kEngineNumFloor)
		{
			const double invSum = 1.0 / swSum;
			return (sw00 * t00 + sw10 * t10 + sw01 * t01 + sw11 * t11) * invSum;
		}
		return s00 * t00 + s10 * t10 + s01 * t01 + s11 * t11;
	}

	double SpatialEdgeAwareBilinearWeight(
		const double* cellWeights,
		const double* cellDiagC,
		const double* cellMeanY,
		const double* cellStdY,
		int cellsW,
		int cellsH,
		double pxX,
		double pxY,
		int cellPx,
		int ownCx,
		int ownCy,
		double diff,
		double cleanY,
		double pxEdge,
		double quantSigmaFloor,
		bool enableHuber,
		double depthScale)
	{
		if (cellWeights == nullptr || cellMeanY == nullptr || cellStdY == nullptr ||
		    (enableHuber && cellDiagC == nullptr) ||
		    cellsW <= 0 || cellsH <= 0 || cellPx <= 0 ||
		    !std::isfinite(pxX) || !std::isfinite(pxY) || !std::isfinite(diff) || !std::isfinite(cleanY))
		{
			return 0.0;
		}
		const double gx = (pxX + 0.5) / static_cast<double>(cellPx) - 0.5;
		const double gy = (pxY + 0.5) / static_cast<double>(cellPx) - 0.5;
		const int x0 = (std::max)(0, (std::min)(cellsW - 1, static_cast<int>(std::floor(gx))));
		const int y0 = (std::max)(0, (std::min)(cellsH - 1, static_cast<int>(std::floor(gy))));
		const int x1 = (std::min)(cellsW - 1, x0 + 1);
		const int y1 = (std::min)(cellsH - 1, y0 + 1);
		const double tx = RampMath::Clamp01(gx - static_cast<double>(x0));
		const double ty = RampMath::Clamp01(gy - static_cast<double>(y0));

		const size_t i00 = static_cast<size_t>(y0) * cellsW + x0;
		const size_t i10 = static_cast<size_t>(y0) * cellsW + x1;
		const size_t i01 = static_cast<size_t>(y1) * cellsW + x0;
		const size_t i11 = static_cast<size_t>(y1) * cellsW + x1;
		const size_t iOwn = static_cast<size_t>(ownCy) * cellsW + ownCx;

		const double w00 = cellWeights[i00], w10 = cellWeights[i10], w01 = cellWeights[i01], w11 = cellWeights[i11];
		if (!std::isfinite(w00) || !std::isfinite(w10) || !std::isfinite(w01) || !std::isfinite(w11))
			return 0.0;

		double t00 = w00, t10 = w10, t01 = w01, t11 = w11;
		if (enableHuber)
		{
			const double d00 = cellDiagC[i00], d10 = cellDiagC[i10], d01 = cellDiagC[i01], d11 = cellDiagC[i11];
			if (!std::isfinite(d00) || !std::isfinite(d10) || !std::isfinite(d01) || !std::isfinite(d11))
				return 0.0;
			t00 *= HuberPixelTaper(diff, d00);
			t10 *= HuberPixelTaper(diff, d10);
			t01 *= HuberPixelTaper(diff, d01);
			t11 *= HuberPixelTaper(diff, d11);
		}

		const double s00 = (1.0 - tx) * (1.0 - ty);
		const double s10 = tx * (1.0 - ty);
		const double s01 = (1.0 - tx) * ty;
		const double s11 = tx * ty;

		const double effDepth = (std::isfinite(depthScale) && depthScale > 0.0) ? depthScale : 1.0;
		const double baseQuantSigma = std::sqrt((effDepth * effDepth) / 12.0);
		const double effQuantFloor = (std::isfinite(quantSigmaFloor) && quantSigmaFloor > baseQuantSigma)
			? quantSigmaFloor
			: baseQuantSigma;
		const double effEdge = std::isfinite(pxEdge) ? RampMath::Clamp01(pxEdge) : 0.0;
		const double mOwn = cellMeanY[iOwn];
		const double sdOwn = cellStdY[iOwn];
		const double huberLimit = std::sqrt(kHuberKneeSq);

		auto cornerAffinity = [&](size_t idx) -> double
		{
			const double m = cellMeanY[idx];
			const double sd = cellStdY[idx];
			if (!std::isfinite(m) || !std::isfinite(sd))
				return 1.0;
			const double sigL = sd > effQuantFloor ? sd : effQuantFloor;
			const double dL = cleanY - m;
			const double normDL = dL / sigL;
			const double negHalfZSq = -0.5 * normDL * normDL;
			const double lumaAff = std::exp(negHalfZSq);
			if (idx == iOwn)
				return lumaAff;
			const double dCell = std::fabs(m - mOwn);
			const double sigPair = (std::max)((std::max)(sdOwn, sd), effQuantFloor);
			const double cellStepStop = SmoothstepC1(1.0, huberLimit, dCell / sigPair);
			const double edgeStop = (1.0 - effEdge) * (1.0 - cellStepStop);
			return lumaAff * edgeStop;
		};

		const double sw00 = s00 * cornerAffinity(i00);
		const double sw10 = s10 * cornerAffinity(i10);
		const double sw01 = s01 * cornerAffinity(i01);
		const double sw11 = s11 * cornerAffinity(i11);
		const double swSum = sw00 + sw10 + sw01 + sw11;
		if (swSum > kEngineNumFloor)
		{
			const double invSum = 1.0 / swSum;
			return (sw00 * t00 + sw10 * t10 + sw01 * t01 + sw11 * t11) * invSum;
		}
		return (iOwn == i00) ? t00 : ((iOwn == i10) ? t10 : ((iOwn == i01) ? t01 : t11));
	}

	TdRegionDebandGuidance ReadRegionDebandGuidanceFromMaps(const TdMapsView::Block& block)
	{
		TdRegionDebandGuidance g;
		// M3: Strictly honor U19 TdMapsView::FieldsOf(Reader::Deband) (kValidity | kStability only).
		const uint32_t allowed = TdMapsView::FieldsOf(TdMapsView::Reader::Deband);
		if ((allowed & TdMapsView::Bit(TdMapsView::kValidity)) == 0u ||
		    (allowed & TdMapsView::Bit(TdMapsView::kStability)) == 0u)
			return g;
		const float valid = TdMapsView::Fetch(block, TdMapsView::kValidity);
		if (!(valid > 0.5f))
			return g;
		const float stab = TdMapsView::Fetch(block, TdMapsView::kStability);
		if (!std::isfinite(stab) || !(stab > 0.0f))
			return g;
		g.active = true;
		g.appliedStrength = RampMath::Clamp01(static_cast<double>(stab));
		return g;
	}

	void TdV2ReferenceEngine::SetConfig(const Config& cfg)
	{
		if (cfg.mode == Mode::Off && hasCarry_)
			ResetCarry();
		if (ClampHBandTopSigma(cfg.hBandTopSigma) != ClampHBandTopSigma(cfg_.hBandTopSigma))
		{
			a2eHistory_.Reset();
			for (auto& hRef : a2eHistoryPerRef_)
				hRef.Reset();
			for (auto& slot : sameRoleStats_)
				slot.Reset();
		}
		cfg_ = cfg;
	}

	void TdV2ReferenceEngine::ResetCarry()
	{
		hasCarry_ = false;
		carryClean_ = TdV2Plane();
		hasAnchor_ = false;
		anchorClean_ = TdV2Plane();
		anchorPrecisionCells_.clear();
		anchorHomography_ = Homography3x3{};
		anchorAgeFrames_ = 0;
		anchorBarredCells_.clear();
		anchorReseedCells_.clear();
		hasLastSeq_ = false;
		lastSeq_ = 0;
		elapsedSec_ = 0.0;
		a2eHistory_.Reset();
		for (auto& hRef : a2eHistoryPerRef_)
			hRef.Reset();
		coverageAdaptiveState_.Reset();
		for (auto& slot : sameRoleStats_)
			slot.Reset();
	}

	FrameProcessResult TdV2ReferenceEngine::ProcessFrame(const FrameProcessInput& in, StandInRegistry* standIns)
	{
		FrameProcessResult res;
		const int w = in.receivedY.w;
		const int h = in.receivedY.h;
		res.outputY = in.receivedY; // Default passthrough: bit-exact when Mode::Off or Mode::Shadow!
		if (w <= 0 || h <= 0 || in.receivedY.Empty())
			return res;

		const int cellPx = cfg_.cellPx > 0 ? cfg_.cellPx : kCanonicalBlockPx;
		const int grainCellPx = cfg_.grainCellPx > 0 ? cfg_.grainCellPx : cellPx;
		res.cellsW = (w + cellPx - 1) / cellPx;
		res.cellsH = (h + cellPx - 1) / cellPx;
		const size_t numCells = static_cast<size_t>(res.cellsW) * static_cast<size_t>(res.cellsH);
		res.tdMaps.resize(numCells);

		// Mode::Off -> reset any stale carry so Off->On never blends stale history, then byte-identical passthrough.
		if (!cfg_.IsEnabled())
		{
			if (hasCarry_)
			{
				ResetCarry();
				res.carryReset = true;
			}
			return res;
		}

		// Upfront sourceBits and psdShape validation (Rule 4: invalid inputs close cleanly and visibly).
		if (!(PeakCodeForBits(cfg_.sourceBits) > 0.0) || !in.psdShape.IsValid())
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::NonFiniteClosure,
					!(PeakCodeForBits(cfg_.sourceBits) > 0.0)
						? "TdV2ReferenceEngine invalid sourceBits"
						: "TdV2ReferenceEngine invalid/non-finite psdShape");
			ResetCarry();
			res.carryReset = true;
			res.nonFiniteCells = numCells;
			return res;
		}

		// Visible telemetry when long-reach I-anchor is enabled in config without a long-pair producer.
		if (cfg_.enableLongAnchor && standIns != nullptr)
			standIns->Engage(StandInKind::LongPairDrift, "enableLongAnchor requested; 1-session long pair pending");

		// Resolve U7 gradual fadeKeep in [0, 1] (non-finite fails closed to 0.0 + NonFiniteClosure).
		bool fadeNonFinite = false;
		const double effFadeKeep = ResolveFadeKeep(in.fadeKeep, fadeNonFinite);
		if (fadeNonFinite)
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::NonFiniteClosure, "TdV2ReferenceEngine non-finite fadeKeep; failing closed to 0.0");
			res.nonFiniteCells = numCells;
		}
		const bool isFadeActive = (effFadeKeep > 0.0 && effFadeKeep < 1.0);
		const bool effectiveCut = in.isCutOrSpanInvalid || (effFadeKeep <= 0.0);

		// s3.5 Resync / Discontinuity / Seek: cold-start flush WITHOUT blindly seeding frame 0!
		if (in.isResync)
		{
			ResetCarry();
			res.carryReset = true;
			res.resyncReset = true;
			++resyncResetCount_;
			hasLastSeq_ = true;
			lastSeq_ = in.seq;
			return res;
		}

		// s3.5 Flash / Strobe (P4): preserve pre-flash bank & carry 100% untouched; abstain cleanly (K = 0)!
		if (in.isFlash && !effectiveCut)
		{
			res.flashAbstained = true;
			++flashAbstainCount_;
			if (standIns != nullptr)
				standIns->Engage(StandInKind::FlashFrameAbstained, "TdV2ReferenceEngine P4 flash abstained (K=0, bank preserved)");
			if (hasAnchor_)
				BreakAnchorHomographyOnFlash(anchorHomography_);
			if (hasAnchor_ && !in.isPulldownRepeat)
				++anchorAgeFrames_;
			hasLastSeq_ = true;
			lastSeq_ = in.seq;
			return res;
		}

		// Cut / invalid span, fadeKeep <= 0, resolution change, seek, or non-consecutive frame sequence resets carry & anchor cleanly.
		const bool seqDiscontinuous = (hasCarry_ || hasAnchor_) && hasLastSeq_ &&
			!(in.seq == 0 && lastSeq_ == 0) &&
			(in.seq != lastSeq_ + 1);
		const bool dimChanged = (hasCarry_ && (carryClean_.w != w || carryClean_.h != h)) ||
		                        (hasAnchor_ && (anchorClean_.w != w || anchorClean_.h != h));
		if (effectiveCut || seqDiscontinuous || dimChanged)
		{
			ResetCarry();
			res.carryReset = true;
			if (effectiveCut)
				++cutResetCount_;
		}

		if (isFadeActive && cfg_.enableDpbDetailBankV2 && standIns != nullptr)
			standIns->Engage(StandInKind::CadenceSuspendedFade, "TdV2ReferenceEngine U7 fade active (bank writes frozen)");
		if (in.isPulldownRepeat)
		{
			res.pulldownRepeatSkipped = true;
			++pulldownRepeatSkipCount_;
		}

		// Validate receivedY finite; any non-finite input closes the frame cleanly with visible telemetry.
		for (double val : in.receivedY.v)
		{
			if (!std::isfinite(val))
			{
				if (standIns != nullptr)
					standIns->Engage(StandInKind::NonFiniteClosure, "TdV2ReferenceEngine non-finite receivedY");
				ResetCarry();
				res.carryReset = true;
				res.nonFiniteCells = numCells;
				return res;
			}
		}

		const ActiveRect active = in.activeRect.Empty()
			? ActiveRect::Full(w, h)
			: in.activeRect.ClampedTo(w, h);

		// Layer 1: Grain-free clean & own-grain separation (consistent `splitActive` across Layer 1 & Layer 4).
		const bool splitActive = in.hasCleanSplit && !in.cleanY.Empty() && in.cleanY.w == w && in.cleanY.h == h;
		TdV2Plane curClean(w, h, 0.0);
		TdV2Plane ownGrain(w, h, 0.0);
		if (splitActive)
		{
			for (size_t i = 0; i < in.receivedY.v.size(); ++i)
			{
				const double cv = in.cleanY.v[i];
				if (!std::isfinite(cv))
				{
					if (standIns != nullptr)
						standIns->Engage(StandInKind::NonFiniteClosure, "TdV2ReferenceEngine non-finite cleanY");
					ResetCarry();
					res.carryReset = true;
					res.nonFiniteCells = numCells;
					return res;
				}
				curClean.v[i] = cv;
				ownGrain.v[i] = in.receivedY.v[i] - cv; // Exact identity: receivedY = curClean + ownGrain
			}
		}
		else
		{
			// Visible P10g stand-in: without valid upstream grain split, operate with zero own-grain extraction
			// and run Layer-4 TdGuardPort unconditionally against inFineE.
			if (standIns != nullptr)
				standIns->Engage(StandInKind::P10gGrainSeparator, "no upstream P10g split supplied");
			curClean = in.receivedY;
		}
		// P-TD C8/C8b (owner 12-05 O2): without an upstream split curClean is receivedY (grain included). Carry, anchor and
		// bank writes are suppressed (they would store this frame's grain as grain-free), the existing carry is invalidated
		// (it would be used at the wrong frame distance) and the fine band stays untouched (per-frame L+M-only).
		const bool carryWritesAllowed = splitActive;
		const bool lmOnlyThisFrame = cfg_.realTimeLmOnly || !splitActive;
		auto noteNoSplitCarrySkip = [&]()
		{
			++res.noSplitCarrySkips;
			if (standIns != nullptr)
				standIns->Engage(StandInKind::NoSplitCarryAndBankSkipped, "TdV2ReferenceEngine no upstream split: carry and bank not written");
		};
		if (!splitActive)
		{
			res.noSplitFineBandUntouched = true;
			hasCarry_ = false;
			if (standIns != nullptr)
				standIns->Engage(StandInKind::NoSplitFineBandUntouched, "TdV2ReferenceEngine no upstream split: fine band untouched");
		}
		res.outputClean = curClean;

		// Assemble available grain-free reference specifications (prevPeak, nextPeak, optional prevPeak2, recurrent carry)
		// and validate coding step prior BEFORE band-splitting or warping references (exact 1:1 parity with TdV2Gpu.h:
		// zero wasted work and borderBilinearPixels == 0 when refs are empty or !a2Stats.valid).
		struct RefSpec
		{
			const TdV2Plane* cleanPlane = nullptr;
			const CellMotionField* motion = nullptr;
			bool isExactCopy = false;
			RefRole role = RefRole::PrevPeak;
			Homography3x3 cameraHomography;
			const std::vector<double>* focusConfidence = nullptr;
			int frameSpan = 1;
		};
		std::vector<RefSpec> refSpecs;
		refSpecs.reserve(kMaxBlendRefs);

		auto tryAddRefSpec = [&](const TdV2Plane* refClean, const CellMotionField* mf, bool exactCopy, RefRole role,
		                         const Homography3x3& camH = Homography3x3{},
		                         const std::vector<double>* focusConf = nullptr,
		                         int frameSpan = 1) -> bool
		{
			if (refClean == nullptr || refClean->Empty() || refClean->w != w || refClean->h != h)
				return false;
			if (static_cast<int>(refSpecs.size()) >= kMaxBlendRefs)
				return false;
			if (mf == nullptr)
			{
				// Plan s1.2 L108 (L4) & H9: Missing motion field MUST NEVER whole-frame blend as "Still".
				// Skip the reference visibly so moving content suffers ZERO ghosting.
				++res.motionStandInRefs;
				++res.missingMotionSkippedRefs;
				if (standIns != nullptr)
				{
					standIns->Engage(StandInKind::MotionFieldStandIn, "null motion field; ref skipped per L4");
					standIns->Engage(StandInKind::MissingMotionNoWholeBlend, "L4 missing motion field: ref skipped (no whole-frame Still blend)");
				}
				return false;
			}
			if (!mf->IsWellFormed(res.cellsW, res.cellsH))
			{
				// Dimension-mismatched / malformed motion field: reject reference visibly (zero OOB crash!).
				++res.motionStandInRefs;
				if (standIns != nullptr)
					standIns->Engage(StandInKind::MotionFieldStandIn, "dimension-mismatched motion field; ref rejected");
				return false;
			}
			refSpecs.push_back(RefSpec{ refClean, mf, exactCopy, role, camH, focusConf, frameSpan });
			return true;
		};

		int anchoredCarryRefIdx = -1;
		const int maxAnchorAge = cfg_.enableDpbDetailBankV2
			? (cfg_.maxDpbBankAgeFrames > 0 ? cfg_.maxDpbBankAgeFrames : 4 * kContractBackRefs)
			: (cfg_.maxAnchorAgeFrames > 0 ? cfg_.maxAnchorAgeFrames : kContractBackRefs);
		if (hasAnchor_ && anchorAgeFrames_ > maxAnchorAge)
		{
			hasAnchor_ = false;
			anchorClean_ = TdV2Plane();
			anchorPrecisionCells_.clear();
			anchorHomography_ = Homography3x3{};
			anchorAgeFrames_ = 0;
			anchorBarredCells_.clear();
			anchorReseedCells_.clear();
		}

		// Pass 3C / PROD-9.5: Compose single-resample camera homography H_{cur->key} = H_{prev->key} * H_{cur->prev}
		// strictly on unique non-repeat frames; a missing or singular step breaks the chain until re-anchor.
		if (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbHomographyTracking && hasAnchor_ && !in.isPulldownRepeat)
		{
			if (!AdvanceAnchorHomography(anchorHomography_, in.stepCameraHomography, anchorAgeFrames_,
			                             active.x0, active.y0, active.x1, active.y1) && standIns != nullptr)
				standIns->Engage(StandInKind::NonFiniteClosure, "TdV2ReferenceEngine composed anchorHomography degenerate/non-finite");
		}

		// Pass 3A adaptive-K & budget-protection controller (4K60 auto K=1, Role-Adaptive K=0/1/2, Coverage-Adaptive K=2->1).
		// Strictly inert (maxExternalRefs == 3) when all Pass 3A adaptive toggles are default OFF!
		const ActiveRect effActiveForCov = in.activeRect.Empty()
			? ActiveRect::Full(w, h)
			: in.activeRect.ClampedTo(w, h);
		double activeTileFrac = 1.0;
		if (in.activeTileFractionOverride >= 0.0 && std::isfinite(in.activeTileFractionOverride))
		{
			activeTileFrac = RampMath::Clamp01(in.activeTileFractionOverride);
		}
		else if (numCells > 0)
		{
			const CellMotionField* covMf = (in.prevPeak.motion != nullptr && in.prevPeak.motion->IsWellFormed(res.cellsW, res.cellsH))
				? in.prevPeak.motion
				: ((in.nextPeak.motion != nullptr && in.nextPeak.motion->IsWellFormed(res.cellsW, res.cellsH))
					? in.nextPeak.motion
					: nullptr);
			size_t activeCells = 0;
			for (int cy = 0; cy < res.cellsH; ++cy)
			{
				const int py0 = cy * cellPx;
				const int py1 = (std::min)(h, py0 + cellPx);
				if (py1 <= effActiveForCov.y0 || py0 >= effActiveForCov.y1)
					continue;
				for (int cx = 0; cx < res.cellsW; ++cx)
				{
					const int px0 = cx * cellPx;
					const int px1 = (std::min)(w, px0 + cellPx);
					if (px1 <= effActiveForCov.x0 || px0 >= effActiveForCov.x1)
						continue;
					const size_t ci = static_cast<size_t>(cy) * res.cellsW + cx;
					if (in.faceMask != nullptr && ci < in.faceMask->size() && (*in.faceMask)[ci] != 0u)
						continue;
					// M2: Exclude motion-rejected / Overlay / fast-Object / occluded tiles so 16:9 coverage is not pinned at 1.0!
					if (covMf != nullptr)
					{
						if (covMf->valid[ci] == 0u || covMf->cls[ci] == RegionMotionClass::Overlay)
							continue;
						if (cfg_.enableHardFbOcclusionGate && !covMf->fbErrorPx.empty() &&
						    std::isfinite(covMf->fbErrorPx[ci]) && covMf->fbErrorPx[ci] > kHardFbOcclusionPx)
							continue;
						if (covMf->cls[ci] == RegionMotionClass::Object)
						{
							const double relSpd = std::hypot(covMf->vx[ci] - covMf->camVx[ci], covMf->vy[ci] - covMf->camVy[ci]);
							if (!std::isfinite(relSpd) || (!cfg_.enableEvidenceMotionGate && relSpd >= kFastObjectCutoffPx))
								continue;
						}
					}
					++activeCells;
				}
			}
			activeTileFrac = static_cast<double>(activeCells) / static_cast<double>(numCells);
		}
		bool anyPerRefA2eWarm = false;
		if (cfg_.enableAsymmetricBlindC)
		{
			for (const auto& h : a2eHistoryPerRef_)
				if (h.HasValidHistory()) { anyPerRefA2eWarm = true; break; }
		}
		const bool a2eWarm = a2eHistory_.HasValidHistory() || anyPerRefA2eWarm || in.hasStepPrior;
		const AdaptiveKDecision adaptiveK = ResolveAdaptiveKCap(
			cfg_, w, h, static_cast<int>(in.frameRole), in.isConfirmedPeak, activeTileFrac, coverageAdaptiveState_, a2eWarm);
		res.activeTileFraction = adaptiveK.activeTileFraction;
		res.effectiveKCap = adaptiveK.maxExternalRefs;
		res.auto4k60SingleRefActive = adaptiveK.auto4k60Active;
		res.roleAdaptiveKReduced = adaptiveK.roleAdaptiveReduced;
		res.coverageAdaptiveKCapped = adaptiveK.coverageAdaptiveCapped;
		if (standIns != nullptr)
		{
			if (adaptiveK.auto4k60Active)
				standIns->Engage(StandInKind::Auto4k60SingleRefCap, "4K50/60p auto K=1 cap active");
			if (adaptiveK.roleAdaptiveReduced)
				standIns->Engage(StandInKind::RoleAdaptiveKReduced,
					adaptiveK.maxExternalRefs == 0 ? "clean peak K=0 passthrough" : "shallow-dip K=1 cap");
			if (adaptiveK.coverageAdaptiveCapped)
				standIns->Engage(StandInKind::CoverageAdaptiveKCapped, "active-tile coverage hysteresis K=2->1 cap");
		}

		if (cfg_.realTimeLmOnly)
		{
			res.realTimeLmOnlyActive = true;
			if (standIns != nullptr)
				standIns->Engage(StandInKind::RealTimeLmOnlyActive, "TdV2ReferenceEngine realTimeLmOnly active (L+M only, H bit-exact, Layer-4 skipped)");
		}

		if (!effectiveCut && adaptiveK.maxExternalRefs > 0)
		{
			if (in.prevPeak.cleanPlane != nullptr && static_cast<int>(refSpecs.size()) < adaptiveK.maxExternalRefs)
				tryAddRefSpec(in.prevPeak.cleanPlane, in.prevPeak.motion, in.prevPeak.isExactCopyOfCurrent, RefRole::PrevPeak, in.prevPeak.ResolvedCameraHomography(), in.prevPeak.focusConfidence, in.prevPeak.frameSpan);
			if (in.nextPeak.cleanPlane != nullptr && static_cast<int>(refSpecs.size()) < adaptiveK.maxExternalRefs)
				tryAddRefSpec(in.nextPeak.cleanPlane, in.nextPeak.motion, in.nextPeak.isExactCopyOfCurrent, RefRole::NextPeak, in.nextPeak.ResolvedCameraHomography(), in.nextPeak.focusConfidence, in.nextPeak.frameSpan);
			if (in.prevPeak2.cleanPlane != nullptr && static_cast<int>(refSpecs.size()) < adaptiveK.maxExternalRefs)
				tryAddRefSpec(in.prevPeak2.cleanPlane, in.prevPeak2.motion, in.prevPeak2.isExactCopyOfCurrent, RefRole::PrevPeak2, in.prevPeak2.ResolvedCameraHomography(), in.prevPeak2.focusConfidence, in.prevPeak2.frameSpan);
			// TD-U5 (H-4 / Owner D2 / UPG-HIGH-1 / RED-BUG-7a): Single-resample anchored carry from last confirmed peak
			// along composed vector, treated as a second past peak (PrevPeak2) for A1 (NEVER chained resample).
			// RED-BUG-7a: Detect same-GOP duplicate peak across the ENTIRE GOP span (age >= 1, not just age <= 1!)
			// by strided + exact plane equality so P_0 is NEVER self-instrumented against itself on valleys t=2..7!
			auto planesMatchExact = [](const TdV2Plane& a, const TdV2Plane& b) -> bool
			{
				if (a.w != b.w || a.h != b.h || a.Empty())
					return false;
				if (&a == &b)
					return true;
				const size_t n = a.v.size();
				const size_t stride = (std::max<size_t>)(1u, n / 64u);
				for (size_t i = 0; i < n; i += stride)
				{
					if (!(std::fabs(a.v[i] - b.v[i]) <= 1e-6))
						return false;
				}
				for (size_t i = 0; i < n; ++i)
				{
					if (!(std::fabs(a.v[i] - b.v[i]) <= 1e-6))
						return false;
				}
				return true;
			};
			const bool anchorDuplicatesPrevPeak =
				(in.prevPeak.cleanPlane != nullptr) &&
				(anchorAgeFrames_ <= 1 || planesMatchExact(anchorClean_, *in.prevPeak.cleanPlane));
			const bool anchorDuplicatesPrevPeak2 =
				(in.prevPeak2.cleanPlane != nullptr) &&
				planesMatchExact(anchorClean_, *in.prevPeak2.cleanPlane);
			if (cfg_.enableAnchoredCarry && hasAnchor_ && !anchorDuplicatesPrevPeak && !anchorDuplicatesPrevPeak2 &&
			    anchorClean_.w == w && anchorClean_.h == h &&
			    anchorAgeFrames_ >= 1 && anchorAgeFrames_ <= maxAnchorAge)
			{
				const CellMotionField* ancMf = in.hasAnchorComposedMotion ? &in.anchorComposedMotion : nullptr;
				const Homography3x3 ancCamH = (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbHomographyTracking && anchorHomography_.valid)
					? anchorHomography_
					: Homography3x3{};
				const int ancSpan = (in.anchorFrameSpan > 1) ? in.anchorFrameSpan : (anchorAgeFrames_ > 1 ? anchorAgeFrames_ : 1);
				if (tryAddRefSpec(&anchorClean_, ancMf, false, RefRole::PrevPeak2, ancCamH, nullptr, ancSpan))
				{
					anchoredCarryRefIdx = static_cast<int>(refSpecs.size()) - 1;
					res.anchoredCarryUsed = true;
					res.carryUsed = true;
					if (ancCamH.valid)
						res.dpbHomographyUsed = true;
					else if (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbHomographyTracking && standIns != nullptr)
						standIns->Engage(StandInKind::AnchorHomographyChainAbsent,
							"TdV2ReferenceEngine anchor H invalid (no / broken P7 step chain): camera cells on vectors");
				}
			}
			else if (cfg_.enableCarryForward && hasCarry_ && carryClean_.w == w && carryClean_.h == h)
			{
				if (tryAddRefSpec(&carryClean_, in.hasCarryMotion ? &in.carryMotion : nullptr, false, RefRole::Carry, Homography3x3{}, in.carryFocusConfidence, in.carryFrameSpan))
					res.carryUsed = true;
			}
		}

		res.activeRefCount = refSpecs.size();
		if (refSpecs.empty())
		{
			// First frame / cut frame / all refs skipped: seed carry (and anchor if confirmed peak); output stays receivedY.
			// MEDIUM-1: Never overwrite carryClean_ on a 3:2 pulldown repeat!
			if (!in.isPulldownRepeat)
			{
				if (carryWritesAllowed)
				{
					carryClean_ = curClean;
					hasCarry_ = true;
				}
				else
				{
					noteNoSplitCarrySkip();
				}
			}
			if (in.isConfirmedPeak && !isFadeActive && !in.isPulldownRepeat && !carryWritesAllowed)
			{
				// No split: bank frozen, anchor age continues so it expires normally (C8).
				noteNoSplitCarrySkip();
				if (hasAnchor_)
					++anchorAgeFrames_;
			}
			else if (in.isConfirmedPeak && !isFadeActive && !in.isPulldownRepeat)
			{
				anchorClean_ = curClean;
				hasAnchor_ = true;
				anchorAgeFrames_ = 1;
				anchorHomography_ = AnchorHomographyAtReanchor(in.stepCameraHomography);
				const double dS = DepthScale(cfg_.sourceBits);
				const double bqVar = (dS * dS) / 12.0;
				anchorPrecisionCells_.assign(numCells, (bqVar > kEngineNumFloor) ? (1.0 / bqVar) : 1.0);
				anchorBarredCells_.assign(numCells, 0u);
				anchorReseedCells_.assign(numCells, 0u);
			}
			else if (in.isConfirmedPeak && isFadeActive)
			{
				res.fadeFrozenBank = true;
				++fadeFreezeCount_;
			}
			else if (hasAnchor_ && !in.isPulldownRepeat)
			{
				++anchorAgeFrames_;
			}
			hasLastSeq_ = true;
			lastSeq_ = in.seq;
			return res;
		}

		// Coding step prior:
		// - When hasStepPrior == false: true 1-LSB uniform output rounding (delta = 1.0 code, phi = 0.5, pi0 = 0),
		//   visibly tagged via StandInKind::StepPriorDefault.
		// - When hasStepPrior == true: validate finite positive stepDelta, deadZonePhi strictly in (0, 1),
		//   and zeroCoeffFraction in [0, 1]; invalid A2 stats close delta & validity map to 0 visibly!
		double effStepDelta = in.estimatedStepDelta;
		double effPhi = in.deadZonePhi;
		double effZeroFrac = in.zeroCoeffFraction;
		bool a2InputNonFinite = !std::isfinite(effPhi) || !std::isfinite(effZeroFrac);
		if (!in.hasStepPrior)
		{
			if (!a2InputNonFinite)
			{
				effStepDelta = kDefaultStepPriorLsb * DepthScale(cfg_.sourceBits); // True 1-LSB quantization step scaled for sourceBits
				effPhi = kUniformRoundingPhi;        // Unbiased uniform output rounding (phi = 0.5 -> V1 = 1/12)
				effZeroFrac = 0.0;                   // Uniform rounding cell without invented pi0
				if (standIns != nullptr)
					standIns->Engage(StandInKind::StepPriorDefault);
			}
			else
			{
				effStepDelta = -1.0;
			}
		}
		else
		{
			if (!std::isfinite(effStepDelta))
				a2InputNonFinite = true;
			if (a2InputNonFinite || effStepDelta <= 0.0 || effPhi <= 0.0 || effPhi >= 1.0 ||
			    effZeroFrac < 0.0 || effZeroFrac > 1.0)
			{
				effStepDelta = -1.0;
			}
		}
		const RoundingCellStats a2Stats = ComputeRoundingCellStats(effStepDelta, effPhi, effZeroFrac);
		if (!a2Stats.valid)
		{
			if (standIns != nullptr)
			{
				if (a2InputNonFinite)
					standIns->Engage(StandInKind::NonFiniteClosure, "TdV2ReferenceEngine non-finite A2 step/phi stats");
				standIns->Engage(StandInKind::A2StatsInvalid, "invalid stepDelta/deadZonePhi/zeroFrac; delta closed to 0");
			}
			res.a2InvalidCells = numCells;
			if (a2InputNonFinite)
				res.nonFiniteCells = numCells;
			for (size_t ci = 0; ci < numCells; ++ci)
			{
				res.tdMaps[ci].f[TdMapsView::kValidity] = 0.0f;
				res.tdMaps[ci].f[TdMapsView::kBandMask] = 0.0f;
				res.tdMaps[ci].f[TdMapsView::kLightGain] = 1.0f;
			}
			if (carryWritesAllowed)
			{
				carryClean_ = curClean;
				hasCarry_ = true;
			}
			else
			{
				noteNoSplitCarrySkip();
			}
			hasLastSeq_ = true;
			lastSeq_ = in.seq;
			return res;
		}

		// Decompose current frame's grain-free clean into L, M, H_td, D3 via U2 BandFromBase (SC-05 parity in RealTime).
		const bool useHalfLowSplit = RefDetail::UseCompactHalfLow(cfg_);
		const double effTopSigma = ClampHBandTopSigma(cfg_.hBandTopSigma);
		const ThreeBandPlanes curBands = DecomposeActiveBands(curClean, active, standIns, useHalfLowSplit, effTopSigma);

		struct WarpedRef
		{
			TdV2Plane clean;
			ThreeBandPlanes bands;
			std::vector<uint8_t> validPx;
			MotionGateResult motionGate;
			std::vector<double> motionVx;
			std::vector<double> motionVy;
			bool isExactCopy = false;
			RefRole role = RefRole::PrevPeak;
		};
		std::vector<WarpedRef> refs;
		refs.reserve(refSpecs.size());
		std::vector<uint8_t> nonFiniteCellFlag(numCells, 0u);
		for (int y = active.y0; y < active.y1; ++y)
		{
			const int cy = (std::min)(res.cellsH - 1, y / cellPx);
			for (int x = active.x0; x < active.x1; ++x)
			{
				if (!std::isfinite(curClean.at(x, y)))
				{
					const int cx = (std::min)(res.cellsW - 1, x / cellPx);
					nonFiniteCellFlag[static_cast<size_t>(cy) * res.cellsW + cx] = 1u;
				}
			}
		}

		for (const RefSpec& spec : refSpecs)
		{
			WarpedRef wr;
			wr.isExactCopy = spec.isExactCopy;
			wr.role = spec.role;
			wr.motionVx = spec.motion->vx;
			wr.motionVy = spec.motion->vy;
			const WarpDiagnostics wDiag = WarpCleanReference(
				*spec.cleanPlane, curClean, active, spec.motion->vx, spec.motion->vy,
				res.cellsW, res.cellsH, cellPx, wr.clean, wr.validPx, standIns,
				&spec.motion->valid, &spec.motion->cls, &spec.cameraHomography, &nonFiniteCellFlag,
				cfg_.enableSmoothWarpVectors,
				(cfg_.preset == Preset::RealTime) && cfg_.enableBilinearHardwareWarp);
			res.borderBilinearPixels += wDiag.borderBilinearPixels;
			wr.bands = DecomposeActiveBands(wr.clean, active, standIns, useHalfLowSplit, effTopSigma);
			wr.motionGate = EvaluateCameraRelativeMotionGate(
				*spec.motion, standIns, cfg_.enableHardFbOcclusionGate, spec.frameSpan,
				in.fastObjectMask, cfg_.enableTrajectoryMotionDilation, cellPx, cfg_.enableEvidenceMotionGate);
			if (wr.motionGate.fastObjectMaskedCells > res.fastObjectMaskedCells)
				res.fastObjectMaskedCells = wr.motionGate.fastObjectMaskedCells;
			if (wr.motionGate.nonFiniteCells > 0)
			{
				for (size_t ci = 0; ci < numCells && ci < wr.motionGate.nonFiniteCellMask.size(); ++ci)
				{
					if (wr.motionGate.nonFiniteCellMask[ci] != 0u)
						nonFiniteCellFlag[ci] = 1u;
				}
			}
			refs.push_back(std::move(wr));
		}

		if (in.fastObjectMask != nullptr && !in.fastObjectMask->empty())
		{
			size_t fmCount = 0;
			const size_t fmN = (std::min)(numCells, in.fastObjectMask->size());
			for (size_t ci = 0; ci < fmN; ++ci)
			{
				if ((*in.fastObjectMask)[ci] != 0u)
					++fmCount;
			}
			res.fastObjectMaskedCells = fmCount;
			if (fmCount > 0 && standIns != nullptr)
				standIns->Engage(StandInKind::FastObjectMaskActive, "fast-object mask hard-zeroed moving subject cells");
		}

		// Exact derived 2D separable white-noise transfer gains from U2 BandFromBase kernel taps (HIGH-1 + TD-U3/H-1:
		// exact band shares ||H_b||_2^2; the old filter-peak 1.0 full-variance amplification is removed).
		const BandWhiteNoiseGains gains = ComputeBandWhiteNoiseGains(effTopSigma);
		const double bandTransfer[3] = { gains.low, gains.mid, gains.fine };

		// Resolve per-cell AQ/PQ step scale upfront so FocusGuard, A2, pixel bounds, and 8x8 POCS share identical scales.
		// TD-U3 (M-6): PQ perceptual factor may ONLY tighten (<= 1.0); AQ widening (> 1.0) is gated behind cfg_.enableAqStepScaling (default false).
		const double maxAllowedStepScale = cfg_.enableAqStepScaling ? kCellStepScaleMax : 1.0;
		std::vector<double> cellStepScales(numCells, 1.0);
		if (!in.cellStepScale.empty())
		{
			for (size_t ci = 0; ci < numCells && ci < in.cellStepScale.size(); ++ci)
			{
				const double sv = in.cellStepScale[ci];
				if (std::isfinite(sv) && sv > 0.0)
				{
					cellStepScales[ci] = sv < kCellStepScaleMin ? kCellStepScaleMin : (sv > maxAllowedStepScale ? maxAllowedStepScale : sv);
				}
				else
				{
					cellStepScales[ci] = 0.0;
					nonFiniteCellFlag[ci] = 1u;
					if (standIns != nullptr)
						standIns->Engage(StandInKind::NonFiniteClosure, "non-finite or non-positive cellStepScale");
				}
			}
		}

		// ---- TD-U5 (H-4 / Owner D2): Per-Cell Held-Out Structure Check on Anchored Carry & Real kDrift Audit ----
		// 1) Held-out structure check on anchored carry BEFORE use:
		//    - Mid-band normalized correlation (NCC) between warped anchor M-band and received clean M-band
		//      (strictly invariant to amplitude scaling, so mid-band detail loss alone NEVER fails it).
		//    - Coarse-band mean difference within the U3 limit |mean(L_anc) - mean(L_cur)| <= kappa * sqrt(U_L).
		//    - Failing cells get carry weight 0 and are marked in anchorReseedCells_ for re-seed at the next peak.
		const double depthScaleDrift = DepthScale(cfg_.sourceBits);
		const double baseQuantVarDrift = (depthScaleDrift * depthScaleDrift) / 12.0;
		const double midNoiseFloorHeldOut = 2.0 * gains.mid * baseQuantVarDrift;
		const double effKappaHeldOut = ClampPixelBoundKappa(cfg_.pixelBoundKappa);
		if (anchoredCarryRefIdx >= 0 && anchoredCarryRefIdx < static_cast<int>(refs.size()))
		{
			WarpedRef& ancRef = refs[static_cast<size_t>(anchoredCarryRefIdx)];
			if (anchorReseedCells_.size() != numCells)
				anchorReseedCells_.assign(numCells, 0u);
			for (int cy = 0; cy < res.cellsH; ++cy)
			{
				const int y0 = (std::max)(active.y0, cy * cellPx);
				const int y1 = (std::min)(active.y1, (cy + 1) * cellPx);
				if (y1 <= y0) continue;
				for (int cx = 0; cx < res.cellsW; ++cx)
				{
					const int x0 = (std::max)(active.x0, cx * cellPx);
					const int x1 = (std::min)(active.x1, (cx + 1) * cellPx);
					if (x1 <= x0) continue;
					const size_t cIdx = static_cast<size_t>(cy) * res.cellsW + cx;

					// Barred from previous peak's drift audit (> kAnchorDriftBarPx) or prior held-out failure
					// awaiting next confirmed peak re-seed (UPG-HIGH-2): force anchor weight strictly 0.
					if ((cIdx < anchorBarredCells_.size() && anchorBarredCells_[cIdx] != 0u) ||
					    (cIdx < anchorReseedCells_.size() && anchorReseedCells_[cIdx] != 0u))
					{
						ancRef.motionGate.gateL[cIdx] = 0.0;
						ancRef.motionGate.gateMH[cIdx] = 0.0;
						ancRef.motionGate.gateH[cIdx] = 0.0;
						if (cIdx < anchorReseedCells_.size() && anchorReseedCells_[cIdx] != 0u)
							++res.anchoredCarryHeldOutRejectCells;
						continue;
					}
					if (ancRef.motionGate.gateL[cIdx] <= 0.0 && ancRef.motionGate.gateMH[cIdx] <= 0.0 && ancRef.motionGate.gateH[cIdx] <= 0.0)
						continue;

					double sumCurM = 0.0, sumAncM = 0.0, sumCurL = 0.0, sumAncL = 0.0;
					size_t cnt = 0;
					for (int y = y0; y < y1; ++y)
					{
						for (int x = x0; x < x1; ++x)
						{
							const size_t pIdx = static_cast<size_t>(y) * w + x;
							if (ancRef.validPx[pIdx] == 0u)
								continue;
							sumCurM += curBands.M.at(x, y);
							sumAncM += ancRef.bands.M.at(x, y);
							sumCurL += curBands.L.at(x, y);
							sumAncL += ancRef.bands.L.at(x, y);
							++cnt;
						}
					}
					if (cnt == 0)
					{
						ancRef.motionGate.gateL[cIdx] = 0.0;
						ancRef.motionGate.gateMH[cIdx] = 0.0;
						ancRef.motionGate.gateH[cIdx] = 0.0;
						anchorReseedCells_[cIdx] = 1u;
						++res.anchoredCarryHeldOutRejectCells;
						continue;
					}
					const double invN = 1.0 / static_cast<double>(cnt);
					const double muCurM = sumCurM * invN;
					const double muAncM = sumAncM * invN;
					const double muCurL = sumCurL * invN;
					const double muAncL = sumAncL * invN;

					double varCurM = 0.0, varAncM = 0.0, covM = 0.0;
					for (int y = y0; y < y1; ++y)
					{
						for (int x = x0; x < x1; ++x)
						{
							const size_t pIdx = static_cast<size_t>(y) * w + x;
							if (ancRef.validPx[pIdx] == 0u)
								continue;
							const double dc = curBands.M.at(x, y) - muCurM;
							const double da = ancRef.bands.M.at(x, y) - muAncM;
							varCurM += dc * dc;
							varAncM += da * da;
							covM += dc * da;
						}
					}
					varCurM *= invN;
					varAncM *= invN;
					covM *= invN;

					bool structOk = true;
					if (varCurM > midNoiseFloorHeldOut && varAncM > midNoiseFloorHeldOut)
					{
						const double ncc = covM / std::sqrt(varCurM * varAncM);
						// Derived 3-sigma zero-correlation significance floor: 3 / sqrt(N_eff,M), capped at 0.5.
						const double nEffM = EffectiveSamplesForBand(1, static_cast<double>(cnt));
						const double nccMin = (std::min)(0.5, std::sqrt(kHuberKneeSq) / std::sqrt(nEffM));
						if (!std::isfinite(ncc) || ncc < nccMin)
							structOk = false;
					}
					const double cScale = cellStepScales[cIdx];
					double coarseVar = (std::max)(a2Stats.totalVar * cScale * cScale, baseQuantVarDrift) * gains.low;
					if (cfg_.enableAsymmetricBlindC)
					{
						// M1B-4: DC mean difference |muAncL - muCurL| sees H_L(0) = 1.0 (never white-noise gains.low).
						const double nEffOwnL = EffectiveSamplesForBand(0, static_cast<double>(cnt));
						coarseVar = (std::max)(a2Stats.totalVar * cScale * cScale, baseQuantVarDrift) / (std::max)(1.0, nEffOwnL);
					}
					const double coarseLimit = effKappaHeldOut * std::sqrt(coarseVar);
					if (std::fabs(muAncL - muCurL) > coarseLimit)
						structOk = false;

					if (!structOk)
					{
						ancRef.motionGate.gateL[cIdx] = 0.0;
						ancRef.motionGate.gateMH[cIdx] = 0.0;
						ancRef.motionGate.gateH[cIdx] = 0.0;
						anchorReseedCells_[cIdx] = 1u;
						++res.anchoredCarryHeldOutRejectCells;
					}
				}
			}
		}

		// 2) Real kDrift measurement at every confirmed peak (Plan Phase 3 / Fable H-4 / 99 s2.5 fallback a):
		//    Compares direct peak-to-peak vector against composed trail vector (or falls back visibly to a seeded
		//    +/- 2 px local block search with "drift: reduced" tag). Written into td.maps kDrift; drifted cells
		//    (> kHardFbOcclusionPx = 1.0 px) are barred from carry for the next span!
		std::vector<float> cellDriftPx(numCells, 0.0f);
		std::vector<uint8_t> nextSpanBarredCells(numCells, 0u);
		if (in.isConfirmedPeak && !effectiveCut && in.hasAnchorComposedMotion &&
		    in.anchorComposedMotion.IsWellFormed(res.cellsW, res.cellsH))
		{
			if (in.hasDirectPeakToPeakMotion && in.directPeakToPeakMotion.IsWellFormed(res.cellsW, res.cellsH))
			{
				for (size_t ci = 0; ci < numCells; ++ci)
				{
					if (in.anchorComposedMotion.valid[ci] == 0u || in.directPeakToPeakMotion.valid[ci] == 0u)
						continue;
					const double dvx = in.directPeakToPeakMotion.vx[ci] - in.anchorComposedMotion.vx[ci];
					const double dvy = in.directPeakToPeakMotion.vy[ci] - in.anchorComposedMotion.vy[ci];
					if (!std::isfinite(dvx) || !std::isfinite(dvy))
						continue;
					const double drift = std::hypot(dvx, dvy);
					cellDriftPx[ci] = static_cast<float>(drift);
					if (drift > kAnchorDriftBarPx)
					{
						nextSpanBarredCells[ci] = 1u;
						++res.driftBarredCells;
					}
				}
			}
			else if (hasAnchor_ && anchorClean_.w == w && anchorClean_.h == h)
			{
				// Seeded local block search (+/- 2 px around exact floating-point composed trail + quadratic sub-pixel peak)
				// with visible tag. Samples anchorClean_ bilinearly at exact (x + baseVx + dx, y + baseVy + dy) so sub-pixel
				// composed bias (e.g. 8 * 0.05 = 0.40 px) is NEVER erased by integer rounding (UPG-HIGH-2).
				res.driftReducedSearchUsed = true;
				if (standIns != nullptr)
					standIns->Engage(StandInKind::LongPairDrift, "drift: reduced (seeded local block search around composed trail)");
				const int kSearchRad = 2;
				for (int cy = 0; cy < res.cellsH; ++cy)
				{
					const int y0 = (std::max)(active.y0, cy * cellPx);
					const int y1 = (std::min)(active.y1, (cy + 1) * cellPx);
					if (y1 <= y0) continue;
					for (int cx = 0; cx < res.cellsW; ++cx)
					{
						const int x0 = (std::max)(active.x0, cx * cellPx);
						const int x1 = (std::min)(active.x1, (cx + 1) * cellPx);
						if (x1 <= x0) continue;
						const size_t ci = static_cast<size_t>(cy) * res.cellsW + cx;
						if (in.anchorComposedMotion.valid[ci] == 0u)
							continue;
						const double baseVx = in.anchorComposedMotion.vx[ci];
						const double baseVy = in.anchorComposedMotion.vy[ci];
						if (!std::isfinite(baseVx) || !std::isfinite(baseVy))
							continue;

						double absDiffGrid[5][5] = {};
						int bestDx = 0, bestDy = 0;
						double bestDiff = std::numeric_limits<double>::infinity();
						for (int dy = -kSearchRad; dy <= kSearchRad; ++dy)
						{
							for (int dx = -kSearchRad; dx <= kSearchRad; ++dx)
							{
								double absDiffSum = 0.0;
								size_t cnt = 0;
								for (int y = y0; y < y1; y += 2)
								{
									const double sy = static_cast<double>(y) + baseVy + static_cast<double>(dy);
									if (sy < static_cast<double>(active.y0) || sy > static_cast<double>(active.y1 - 1)) continue;
									const int iy0 = static_cast<int>(std::floor(sy));
									const int iy1 = (std::min)(active.y1 - 1, iy0 + 1);
									const double fy = sy - static_cast<double>(iy0);
									for (int x = x0; x < x1; x += 2)
									{
										const double sx = static_cast<double>(x) + baseVx + static_cast<double>(dx);
										if (sx < static_cast<double>(active.x0) || sx > static_cast<double>(active.x1 - 1)) continue;
										const int ix0 = static_cast<int>(std::floor(sx));
										const int ix1 = (std::min)(active.x1 - 1, ix0 + 1);
										const double fx = sx - static_cast<double>(ix0);
										const double a00 = anchorClean_.at(ix0, iy0);
										const double a10 = anchorClean_.at(ix1, iy0);
										const double a01 = anchorClean_.at(ix0, iy1);
										const double a11 = anchorClean_.at(ix1, iy1);
										const double aVal = (1.0 - fy) * ((1.0 - fx) * a00 + fx * a10) +
										                    fy * ((1.0 - fx) * a01 + fx * a11);
										absDiffSum += std::fabs(curClean.at(x, y) - aVal);
										++cnt;
									}
								}
								const double meanDiff = (cnt > 0) ? (absDiffSum / static_cast<double>(cnt)) : std::numeric_limits<double>::infinity();
								absDiffGrid[dy + kSearchRad][dx + kSearchRad] = meanDiff;
								if (meanDiff < bestDiff)
								{
									bestDiff = meanDiff;
									bestDx = dx;
									bestDy = dy;
								}
							}
						}
						double subDx = static_cast<double>(bestDx);
						double subDy = static_cast<double>(bestDy);
						if (bestDx > -kSearchRad && bestDx < kSearchRad)
						{
							const double cL = absDiffGrid[bestDy + kSearchRad][bestDx + kSearchRad - 1];
							const double c0 = absDiffGrid[bestDy + kSearchRad][bestDx + kSearchRad];
							const double cR = absDiffGrid[bestDy + kSearchRad][bestDx + kSearchRad + 1];
							const double den = cL - 2.0 * c0 + cR;
							if (std::isfinite(den) && den > kEngineNumFloor)
								subDx += (std::max)(-0.5, (std::min)(0.5, 0.5 * (cL - cR) / den));
						}
						if (bestDy > -kSearchRad && bestDy < kSearchRad)
						{
							const double cU = absDiffGrid[bestDy + kSearchRad - 1][bestDx + kSearchRad];
							const double c0 = absDiffGrid[bestDy + kSearchRad][bestDx + kSearchRad];
							const double cD = absDiffGrid[bestDy + kSearchRad + 1][bestDx + kSearchRad];
							const double den = cU - 2.0 * c0 + cD;
							if (std::isfinite(den) && den > kEngineNumFloor)
								subDy += (std::max)(-0.5, (std::min)(0.5, 0.5 * (cU - cD) / den));
						}
						const double drift = std::hypot(subDx, subDy);
						cellDriftPx[ci] = static_cast<float>(drift);
						if (drift > kAnchorDriftBarPx)
						{
							nextSpanBarredCells[ci] = 1u;
							++res.driftBarredCells;
						}
					}
				}
			}
		}

		// Evaluate physics-derived frequency-split focus guard across all aligned references.
		const bool useBilinWarp = (cfg_.preset == Preset::RealTime) && cfg_.enableBilinearHardwareWarp;
		std::vector<ThreeBandPlanes> refBandList;
		std::vector<const std::vector<double>*> refMvXPtrs, refMvYPtrs;
		refBandList.reserve(refs.size());
		refMvXPtrs.reserve(refs.size());
		refMvYPtrs.reserve(refs.size());
		for (const auto& wr : refs)
		{
			refBandList.push_back(wr.bands);
			refMvXPtrs.push_back(&wr.motionVx);
			refMvYPtrs.push_back(&wr.motionVy);
		}
		const auto focusCells = EvaluateFocusGuardStandInImpl(
			curBands, refBandList, active, res.cellsW, res.cellsH, cellPx, cfg_.sourceBits,
			a2Stats.valid ? a2Stats.totalVar : 0.0,
			in.explicitFocusChangeCells, standIns, in.explicitDefocusedCells, &cellStepScales,
			&refMvXPtrs, &refMvYPtrs, useBilinWarp);

		const int K = static_cast<int>(refs.size());
		std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3> cellW;
		std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3> cellDiagC;
		std::array<std::vector<double>, 3> cellOwnErrU;
		for (int b = 0; b < 3; ++b)
		{
			cellOwnErrU[b].assign(numCells, 0.0);
			for (int k = 0; k < K; ++k)
			{
				cellW[b][k].assign(numCells, 0.0);
				cellDiagC[b][k].assign(numCells, 0.0);
			}
		}

		auto bandPlaneOf = [](const ThreeBandPlanes& bp, int b) -> const TdV2Plane&
		{
			return (b == 0) ? bp.L : ((b == 1) ? bp.M : bp.H);
		};

		const int gW = (w + grainCellPx - 1) / grainCellPx;
		std::vector<double> cellRetainedGrain(numCells, 0.0);
		std::vector<double> cellMeanCleanY(numCells, 0.0);
		std::vector<double> cellStdCleanY(numCells, 0.0);

		const bool faceMaskSizeMismatch = (in.faceMask != nullptr && !in.faceMask->empty() && in.faceMask->size() != numCells);
		if (faceMaskSizeMismatch && standIns != nullptr)
		{
			standIns->Engage(
				StandInKind::FaceMaskSizeMismatch,
				in.faceMask->size() < numCells
					? "TdV2ReferenceEngine faceMask undersized vs cell grid; masking trailing cells fail-closed"
					: "TdV2ReferenceEngine faceMask oversized vs cell grid");
		}
		auto isFaceMaskedCell = [&](size_t cellIdx) -> bool
		{
			if (in.faceMask == nullptr || in.faceMask->empty())
				return false;
			if (cellIdx >= in.faceMask->size())
				return true;
			return (*in.faceMask)[cellIdx] != 0u;
		};

		// Role-based independent A1 instrument partner lookup strictly within an active reference bitmask (H1 parity!).
		auto findIndependentA1PartnerMasked = [&](int k, int activeMask) -> int
		{
			const RefRole myRole = refs[k].role;
			int primary = -1;
			int secondary = -1;
			for (int j = 0; j < K; ++j)
			{
				if (j == k) continue;
				if ((activeMask & (1 << j)) == 0) continue;
				const RefRole other = refs[j].role;
				if (other == RefRole::Carry)
					continue; // Carry is NEVER a valid A1 instrument for any reference!
				if (myRole == RefRole::PrevPeak)
				{
					if (other == RefRole::NextPeak) primary = j;
					else if (other == RefRole::PrevPeak2) secondary = j;
				}
				else if (myRole == RefRole::NextPeak)
				{
					if (other == RefRole::PrevPeak) primary = j;
					else if (other == RefRole::PrevPeak2) secondary = j;
				}
				else if (myRole == RefRole::PrevPeak2)
				{
					if (other == RefRole::NextPeak) primary = j;
					else if (other == RefRole::PrevPeak) secondary = j;
				}
				else if (myRole == RefRole::Carry)
				{
					if (other == RefRole::NextPeak) primary = j;
				}
			}
			return primary >= 0 ? primary : secondary;
		};

		// Stage A4-1 active feature flags & visible stand-in notice whenever external shared region maps are absent.
		const double effBokehMatchDelta = ClampBokehMatchDelta(cfg_.bokehMatchDelta);
		const bool anyRegionFeature = cfg_.enableRegionTailoring || (effBokehMatchDelta > 0.0) || cfg_.enableRegionDeband;
		const bool hasValidEdgeMapPlane = (in.edgeMapPlane != nullptr && !in.edgeMapPlane->Empty() &&
		                                   in.edgeMapPlane->w == w && in.edgeMapPlane->h == h);
		if (anyRegionFeature && standIns != nullptr)
		{
			const bool missingP11 = (in.p11FocusConfidence == nullptr || in.p11FocusConfidence->size() < numCells);
			const bool missingP12 = (in.p12TextureDensity == nullptr || in.p12TextureDensity->size() < numCells);
			// H3: Stage 2B uses cell-level edgeMapCells; report RegionMapsDerived honestly whenever edgeMapCells is absent.
			const bool missingEdge = (in.edgeMapCells == nullptr || in.edgeMapCells->size() < numCells);
			if (missingP11 || ((cfg_.enableRegionTailoring || cfg_.enableRegionDeband) && (missingP12 || missingEdge)))
				standIns->Engage(StandInKind::RegionMapsDerived, "TdV2ReferenceEngine deriving missing P11/P12/kEdgeMap from clean bands");
		}

		// Single-source-of-truth Owner Focus Rule & BokehMode band veto (Plan s1.4 L135-L143 & H8, extended for A4-1):
		// - When effBokehMatchDelta == 0 (default OFF): bit-identical baseline Owner Focus Rule & BokehMode.
		// - When effBokehMatchDelta > 0 (Stage A4-1 matched-focus bokeh tailoring, H1): explicitFocusChange vetoes all bands,
		//   out-of-focus cur (explicit bokeh, optical defocus without external P11, or P11 < 0.5) vetoes M/H, and
		//   per-ref focusDelta_k >= effBokehMatchDelta vetoes ref k BEFORE Stage 2A pooling, A2e/EB, and Stage 2B!
		const double depthScale = DepthScale(cfg_.sourceBits);
		const double baseQuantVar = (depthScale * depthScale) / 12.0;
		const double activityTexFloor = 2.0 * (gains.mid + gains.fine) * baseQuantVar;
		const double regionEffNoiseVar = (std::max)(baseQuantVar, a2Stats.valid ? (std::max)(0.0, a2Stats.totalVar) : 0.0);
		const double regionFSharp = AnalyticalEdgeFocusRatio(0.0);
		const double regionFDefocus = AnalyticalEdgeFocusRatio(VpUnit::BandFromBase::kSigmaBase);

		// H1/H3 + Pass 4: Pre-evaluate focus descriptors, continuous bokeh H-gate focusConf, and per-band active/EB masks ONCE!
		const double regionGainMD3 = gains.mid + gains.d3;
		std::vector<double> cellRegFocusConf(numCells, 1.0);
		std::vector<double> cellBokehFocusConf(numCells, 1.0);
		std::vector<uint8_t> cellRegCurOutOfFocus(numCells, 0u);
		std::vector<uint8_t> cellRegNonFinite(numCells, 0u);
		std::vector<std::array<double, kMaxBlendRefs>> cellRegFocusDelta(numCells, { 0.0, 0.0, 0.0 });
		std::vector<int> cellEffMaskL(numCells, 0);
		std::vector<int> cellEffMaskMH(numCells, 0);
		std::vector<int> cellEffMaskH(numCells, 0);
		std::vector<int> cellEbMaskL(numCells, 0);
		std::vector<int> cellEbMaskMH(numCells, 0);
		std::vector<int> cellEbMaskH(numCells, 0);
		for (size_t cIdx = 0; cIdx < numCells; ++cIdx)
		{
			const FocusCellInfo& fi = focusCells[cIdx];
			bool regFocusBad = false;
			double fConf = 1.0;
			bool curOOF = fi.isExplicitBokeh || fi.isDefocused;
			double fDelta[kMaxBlendRefs] = {};
			const double cs = cellStepScales[cIdx];
			const double csSq = cs * cs;
			if (anyRegionFeature)
			{
				CellRegionInputs ri;
				ri.curFDebiased = fi.curFDebiased;
				ri.curEnergy = fi.curEnergy;
				ri.curM2 = fi.curM2;
				ri.quantMidRmsBound = fi.quantMidRmsBound;
				ri.refCount = K;
				for (int k = 0; k < K; ++k)
				{
					ri.refFDebiased[k] = fi.refFDebiased[k];
					ri.refEnergy[k] = fi.refEnergy[k];
					ri.refM2[k] = fi.refM2[k];
					if (refSpecs[k].focusConfidence != nullptr && cIdx < refSpecs[k].focusConfidence->size())
					{
						const double rv = (*refSpecs[k].focusConfidence)[cIdx];
						if (std::isfinite(rv))
							ri.extRefFocus[k] = rv;
						else
						{
							regFocusBad = true;
							nonFiniteCellFlag[cIdx] = 1u;
							if (standIns != nullptr)
								standIns->Engage(StandInKind::NonFiniteClosure, "non-finite ref P11 focusConfidence");
						}
					}
				}
				if (in.p11FocusConfidence != nullptr && cIdx < in.p11FocusConfidence->size())
				{
					const double cv = (*in.p11FocusConfidence)[cIdx];
					if (std::isfinite(cv))
						ri.extCurFocus = cv;
					else
					{
						regFocusBad = true;
						nonFiniteCellFlag[cIdx] = 1u;
						if (standIns != nullptr)
							standIns->Engage(StandInKind::NonFiniteClosure, "non-finite cur P11 focusConfidence");
					}
				}
				ri.cellStepScaleSq = csSq;
				ri.effNoiseVar = regionEffNoiseVar;
				ri.baseQuantVar = baseQuantVar;
				ri.fDefocus = regionFDefocus;
				ri.fSharp = regionFSharp;
				ri.gainMid = gains.mid;
				ri.gainFine = gains.fine;
				ri.gainD3 = gains.d3;
				ri.isExplicitBokeh = fi.isExplicitBokeh;
				ri.opticalIsDefocused = fi.isDefocused;
				const CellRegionDescriptors rd = EvaluateCellRegionDescriptors(ri);
				fConf = rd.focusConf;
				curOOF = rd.curIsOutOfFocus;
				for (int k = 0; k < K; ++k)
					fDelta[k] = rd.focusDelta[k];
			}
			else if (in.p11FocusConfidence != nullptr && cIdx < in.p11FocusConfidence->size())
			{
				const double cv = (*in.p11FocusConfidence)[cIdx];
				if (!std::isfinite(cv))
				{
					regFocusBad = true;
					nonFiniteCellFlag[cIdx] = 1u;
					if (standIns != nullptr)
						standIns->Engage(StandInKind::NonFiniteClosure, "non-finite cur P11 focusConfidence");
				}
				else if (cv >= 0.0)
				{
					fConf = EvaluateBokehFocusGateH(cv, cfg_.enableFocusMapBokehGate);
				}
			}
			// PROD-9.2 (G1) + Milestone 2B: Per-cell bokeh H-band gate in [0, 1] (0 = bokeh -> W_H = 0, L+M repair intact).
			// When enableFocusMapBokehGate == true, uses exact analytical BandFromBase PSF crossover [4/29, 0.5]
			// over shared kFocusMap / P11 confidence (or local optical focus confidence when external map absent);
			// when OFF (default), stays 100% bit-identical to legacy [0.15, 0.25] + standInBokehFeed.
			double bokehConf = 1.0;
			bool hasCurP11 = false;
			if (fi.isExplicitBokeh || regFocusBad)
			{
				bokehConf = 0.0;
			}
			else if (in.p11FocusConfidence != nullptr && cIdx < in.p11FocusConfidence->size())
			{
				const double cv = (*in.p11FocusConfidence)[cIdx];
				if (std::isfinite(cv) && cv >= 0.0)
				{
					bokehConf = EvaluateBokehFocusGateH(cv, cfg_.enableFocusMapBokehGate);
					hasCurP11 = true;
				}
			}
			const bool standInBokehFeed = cfg_.enableFocusStandInFeed || (cfg_.bokehMode == BokehMode::LowMidCellOnly);
			if (!fi.isExplicitBokeh && !regFocusBad && !hasCurP11)
			{
				if (cfg_.enableFocusMapBokehGate)
				{
					const double regStructFloor = 2.0 * regionGainMD3 * regionEffNoiseVar * csSq;
					const double eConfB = SmoothstepC1(0.5 * regStructFloor, 2.0 * regStructFloor, fi.curEnergy);
					const double rawCurFB = SmoothstepC1(regionFDefocus, regionFSharp, fi.curFDebiased);
					const double localInFocusB = 1.0 - eConfB * (1.0 - rawCurFB);
					bokehConf = EvaluateBokehFocusGateH(localInFocusB, true);
				}
				else if (standInBokehFeed && fi.isDefocused)
				{
					bokehConf = 0.0;
				}
			}
			cellRegFocusConf[cIdx] = fConf;
			cellBokehFocusConf[cIdx] = bokehConf;
			cellRegCurOutOfFocus[cIdx] = curOOF ? 1u : 0u;
			if (regFocusBad)
				cellRegNonFinite[cIdx] = 1u;
			for (int k = 0; k < K; ++k)
				cellRegFocusDelta[cIdx][k] = fDelta[k];

			if (isFaceMaskedCell(cIdx) || regFocusBad)
				continue;

			const bool bokehFineRule = BokehFineRuleActive(cfg_);
			const bool bokehAllowL = (cfg_.bokehMode == BokehMode::LowBandCellOnly || cfg_.bokehMode == BokehMode::LowMidCellOnly);
			const bool bokehAllowM = (cfg_.bokehMode == BokehMode::LowMidCellOnly);
			const bool vetoL = (effBokehMatchDelta > 0.0)
				? fi.explicitFocusChange
				: (fi.focusChange || (fi.isExplicitBokeh && !bokehAllowL));
			const bool vetoM = (effBokehMatchDelta > 0.0)
				? (fi.explicitFocusChange || (curOOF && !bokehAllowM))
				: (fi.focusChange || (fi.isExplicitBokeh && !bokehAllowM));
			const bool vetoH = vetoM || lmOnlyThisFrame || (fi.isExplicitBokeh && bokehAllowM) ||
			                   (bokehFineRule && bokehConf <= kEngineNumFloor);

			int mL = 0, mM = 0, mH = 0, eL = 0, eM = 0, eH = 0;
			for (int k = 0; k < K; ++k)
			{
				const double gL = refs[k].motionGate.gateL[cIdx];
				const double gM = refs[k].motionGate.gateMH[cIdx];
				const double gH = refs[k].motionGate.gateH[cIdx];
				const bool matchActive = (effBokehMatchDelta <= 0.0) || (fDelta[k] < effBokehMatchDelta);
				const bool matchEbClean = (effBokehMatchDelta <= 0.0) || (fDelta[k] < 0.5 * effBokehMatchDelta);
				if (!vetoL && gL > 0.0 && matchActive)
				{
					mL |= (1 << k);
					if (matchEbClean)
						eL |= (1 << k);
				}
				if (!vetoM && gM > 0.0 && matchActive)
				{
					mM |= (1 << k);
					if (matchEbClean)
						eM |= (1 << k);
				}
				if (!vetoH && gH > 0.0 && matchActive)
				{
					mH |= (1 << k);
					if (matchEbClean)
						eH |= (1 << k);
				}
			}
			cellEffMaskL[cIdx] = mL;
			cellEffMaskMH[cIdx] = mM;
			cellEffMaskH[cIdx] = mH;
			cellEbMaskL[cIdx] = eL;
			cellEbMaskMH[cIdx] = eM;
			cellEbMaskH[cIdx] = eH;
		}
		if (cfg_.enableFocusMapBokehGate)
		{
			res.lumaFocusChangeCells.assign(numCells, 0u);
			res.lumaBokehFocusConf = cellBokehFocusConf;
			for (size_t cIdx = 0; cIdx < numCells; ++cIdx)
				res.lumaFocusChangeCells[cIdx] = focusCells[cIdx].focusChange ? 1u : 0u;
		}

		auto isFocusVetoedBand = [&](size_t cellIndex, int bandIdx) -> bool
		{
			if (lmOnlyThisFrame && bandIdx == 2)
				return true;
			const FocusCellInfo& fi = focusCells[cellIndex];
			const bool bokehAllowL = (cfg_.bokehMode == BokehMode::LowBandCellOnly || cfg_.bokehMode == BokehMode::LowMidCellOnly);
			const bool bokehAllowM = (cfg_.bokehMode == BokehMode::LowMidCellOnly);
			if (effBokehMatchDelta > 0.0)
			{
				if (fi.explicitFocusChange)
					return true;
				const int oofMinBand = bokehAllowM ? 2 : 1;
				if (cellRegCurOutOfFocus[cellIndex] != 0u && bandIdx >= oofMinBand)
					return true;
				return false;
			}
			if (fi.focusChange)
				return true;
			if (fi.isExplicitBokeh)
			{
				if (bandIdx == 2)
					return true;
				if (bandIdx == 1)
					return !bokehAllowM;
				return !bokehAllowL;
			}
			if (bandIdx == 2 && BokehFineRuleActive(cfg_) && cellBokehFocusConf[cellIndex] <= kEngineNumFloor)
				return true;
			return false;
		};

		// ---- Stage 2A: Per-cell spatial stats, aligned sharpness energies, pooled FP32 moments & raw grain-corrected c_IV ----
		struct CellBandMoments
		{
			double C[kMaxBlendRefs][kMaxBlendRefs] = {};
			double cIvRaw[kMaxBlendRefs] = {};      // Grain-corrected unbounded c_IV (before [0, min(C_pp, C_nn)] clip)
			double cIvClipped[kMaxBlendRefs] = {};  // Clipped c_A1 in [0, min(C_pp, C_nn)]
			double cIvBetaBiPred[kMaxBlendRefs] = {}; // Pass 5 (Lever 1): derived bi-prediction alignment gate in [0, 1]
			double cIvSeSq[kMaxBlendRefs] = {};     // Wishart sampling variance se^2 = (C_pp C_nn + C_pn^2) / N_eff
			double cIvUpperCap[kMaxBlendRefs] = {}; // Physical upper cap min(C_pp, C_nn)
			double ownCkk[kMaxBlendRefs] = {};      // Unpooled own-cell E_cell[(X_b - Y_{k,b})^2] for exact Pythagorean blur check
			bool hasIndependentPartner[kMaxBlendRefs] = {};
			bool ebEligible[kMaxBlendRefs] = {};    // H1: True iff both ref k and its A1 partner pass ebMask (no rack-focus transition!)
			size_t sampleCount = 0;
			size_t ownSampleCount = 0;
		};

		std::vector<double> cellSpatialDetailRms(numCells, 0.0);
		std::vector<double> cellOwnGrainVarArr(numCells, 0.0);
		std::vector<uint8_t> cellActivityClass(numCells, 0u); // 0 = flat, 1 = textured
		std::vector<double> cellCurMidE(numCells, 0.0);
		std::vector<double> cellCurFineE(numCells, 0.0);
		std::vector<double> cellPrevMidE(numCells, 0.0);
		std::vector<double> cellPrevFineE(numCells, 0.0);
		std::array<std::vector<double>, kMaxBlendRefs> cellRefMidE;
		std::array<std::vector<double>, kMaxBlendRefs> cellRefFineE;
		for (int k = 0; k < K; ++k)
		{
			cellRefMidE[k].assign(numCells, 0.0);
			cellRefFineE[k].assign(numCells, 0.0);
		}
		std::vector<uint8_t> cellFocusFlagged(numCells, 0u);
		std::array<std::vector<CellBandMoments>, 3> cellMoments;
		for (int b = 0; b < 3; ++b)
			cellMoments[b].resize(numCells);

		int prevRefIdx = -1;
		for (int k = 0; k < K; ++k)
		{
			if (refs[k].role == RefRole::PrevPeak)
			{
				prevRefIdx = k;
				break;
			}
		}

		std::array<std::array<std::vector<double>, kA2eActivityClasses>, 3> a2eSamples;
		std::array<std::array<std::array<std::vector<double>, kMaxBlendRefs>, kA2eActivityClasses>, 3> a2eSamplesPerRef;

		// PROD-9.1 (W6B2-TD-NONFINITE-SPREAD): Pre-validate per-cell retainedGrainVar (and P12/kEdgeMap cell priors)
		// BEFORE Stage 2A spatial pooling & A2e/EB reductions so any poisoned cell is isolated from 5x5/3x3 pools,
		// frame-wide A2e quantiles, Empirical-Bayes ebPrior, and final delta recomposition.
		for (int cy = 0; cy < res.cellsH; ++cy)
		{
			for (int cx = 0; cx < res.cellsW; ++cx)
			{
				const size_t cIdx = static_cast<size_t>(cy) * res.cellsW + cx;
				double cellRetainedGrainVar = 0.0;
				if (!in.retainedGrainVar.empty())
				{
					const int gcx = MapCellToGrainGrid(cx, cellPx, grainCellPx);
					const int gcy = MapCellToGrainGrid(cy, cellPx, grainCellPx);
					const size_t gIdx = static_cast<size_t>(gcy) * static_cast<size_t>(gW) + static_cast<size_t>(gcx);
					if (gIdx < in.retainedGrainVar.size())
					{
						const double gv = in.retainedGrainVar[gIdx];
						if (std::isfinite(gv) && gv >= 0.0)
						{
							cellRetainedGrainVar = gv;
						}
						else
						{
							nonFiniteCellFlag[cIdx] = 1u;
							if (standIns != nullptr)
								standIns->Engage(StandInKind::NonFiniteClosure, "non-finite retainedGrainVar");
						}
					}
					else if (standIns != nullptr)
					{
						standIns->Engage(StandInKind::GrainPriorOutOfRange, "TdV2ReferenceEngine retainedGrainVar index out of range");
					}
				}
				cellRetainedGrain[cIdx] = cellRetainedGrainVar;
				if (anyRegionFeature)
				{
					if (in.p12TextureDensity != nullptr && cIdx < in.p12TextureDensity->size() &&
					    !std::isfinite((*in.p12TextureDensity)[cIdx]))
					{
						cellRegNonFinite[cIdx] = 1u;
						nonFiniteCellFlag[cIdx] = 1u;
						if (standIns != nullptr)
							standIns->Engage(StandInKind::NonFiniteClosure, "non-finite P12 textureDensity");
					}
					if (in.edgeMapCells != nullptr && cIdx < in.edgeMapCells->size() &&
					    !std::isfinite((*in.edgeMapCells)[cIdx]))
					{
						cellRegNonFinite[cIdx] = 1u;
						nonFiniteCellFlag[cIdx] = 1u;
						if (standIns != nullptr)
							standIns->Engage(StandInKind::NonFiniteClosure, "non-finite kEdgeMap cell value");
					}
				}
			}
		}

		// Precompute unpooled per-cell H-band own-moment diagonal E_cell[(cur_H - ref_{k,H})^2] (1:1 with GPU cell_stats)
		// for the derived 3-sigma (kHuberKneeSq = 9.0) variance-homogeneity neighbor gate during H-band spatial pooling,
		// preventing high-variance Overlay/edge neighbor cells from polluting smooth background/sky H-band pools.
		std::vector<std::array<double, kMaxBlendRefs>> cellOwnDiagH(numCells, std::array<double, kMaxBlendRefs>{});
		{
			const int b = 2;
			const TdV2Plane& curB = bandPlaneOf(curBands, b);
			for (int cy = 0; cy < res.cellsH; ++cy)
			{
				const int oy0 = (std::max)(active.y0, cy * cellPx);
				const int oy1 = (std::min)(active.y1, (cy + 1) * cellPx);
				for (int cx = 0; cx < res.cellsW; ++cx)
				{
					const size_t cIdx = static_cast<size_t>(cy) * res.cellsW + cx;
					if (isFaceMaskedCell(cIdx) || isFocusVetoedBand(cIdx, b) || nonFiniteCellFlag[cIdx] != 0u)
						continue;
					const int cMask = cellEffMaskH[cIdx];
					if (cMask == 0)
						continue;
					const int ox0 = (std::max)(active.x0, cx * cellPx);
					const int ox1 = (std::min)(active.x1, (cx + 1) * cellPx);
					double sSq[kMaxBlendRefs] = {};
					size_t oCnt = 0;
					for (int y = oy0; y < oy1; ++y)
					{
						for (int x = ox0; x < ox1; ++x)
						{
							const size_t pIdx = static_cast<size_t>(y) * w + x;
							bool okPx = true;
							double ds[kMaxBlendRefs] = {};
							const double cv = curB.at(x, y);
							for (int k = 0; k < K; ++k)
							{
								if ((cMask & (1 << k)) == 0)
									continue;
								if (refs[k].validPx[pIdx] == 0u)
								{
									okPx = false;
									break;
								}
								const double dv = cv - bandPlaneOf(refs[k].bands, b).at(x, y);
								if (!std::isfinite(dv))
								{
									okPx = false;
									break;
								}
								ds[k] = dv;
							}
							if (okPx)
							{
								++oCnt;
								for (int k = 0; k < K; ++k)
									if ((cMask & (1 << k)) != 0)
										sSq[k] += ds[k] * ds[k];
							}
						}
					}
					if (oCnt > 0)
					{
						const double invO = 1.0 / static_cast<double>(oCnt);
						for (int k = 0; k < K; ++k)
							if ((cMask & (1 << k)) != 0)
								cellOwnDiagH[cIdx][k] = sSq[k] * invO;
					}
				}
			}
		}

		for (int cy = 0; cy < res.cellsH; ++cy)
		{
			for (int cx = 0; cx < res.cellsW; ++cx)
			{
				const size_t cIdx = static_cast<size_t>(cy) * res.cellsW + cx;
				const FocusCellInfo& fInfo = focusCells[cIdx];
				if (fInfo.focusChange || fInfo.isExplicitBokeh)
				{
					++res.focusVetoCells;
					cellFocusFlagged[cIdx] = 1u;
				}

				// Retained grain variance pre-validated before Stage 2A pooling (PROD-9.1).
				const double cellRetainedGrainVar = cellRetainedGrain[cIdx];

				// Compute spatial mid+fine detail energy, own-grain variance, and clean-luma mean/std.
				double spatialMidEnergy = 0.0;
				double spatialFineEnergy = 0.0;
				double refMidEnergyArr[kMaxBlendRefs] = {};
				double refFineEnergyArr[kMaxBlendRefs] = {};
				double cellOwnGrainEnergy = 0.0;
				double cleanYMean = 0.0;
				double cleanYM2 = 0.0;
				size_t spatialPxCnt = 0;
				{
					const int sy0 = (std::max)(active.y0, cy * cellPx);
					const int sy1 = (std::min)(active.y1, (cy + 1) * cellPx);
					const int sx0 = (std::max)(active.x0, cx * cellPx);
					const int sx1 = (std::min)(active.x1, (cx + 1) * cellPx);
					for (int y = sy0; y < sy1; ++y)
					{
						for (int x = sx0; x < sx1; ++x)
						{
							const double mv = curBands.M.at(x, y);
							const double hv = curBands.H.at(x, y);
							spatialMidEnergy += mv * mv;
							spatialFineEnergy += hv * hv;
							for (int rk = 0; rk < K; ++rk)
							{
								const double rmv = refs[rk].bands.M.at(x, y);
								const double rhv = refs[rk].bands.H.at(x, y);
								refMidEnergyArr[rk] += rmv * rmv;
								refFineEnergyArr[rk] += rhv * rhv;
							}
							if (splitActive)
							{
								const double og = ownGrain.at(x, y);
								cellOwnGrainEnergy += og * og;
							}
							++spatialPxCnt;
							const double cyv = curClean.at(x, y);
							const double dY = cyv - cleanYMean;
							cleanYMean += dY / static_cast<double>(spatialPxCnt);
							cleanYM2 += dY * (cyv - cleanYMean);
						}
					}
				}
				const double invSpatialCnt = spatialPxCnt > 0 ? (1.0 / static_cast<double>(spatialPxCnt)) : 0.0;
				cellMeanCleanY[cIdx] = cleanYMean;
				cellStdCleanY[cIdx] = spatialPxCnt > 0
					? std::sqrt((std::max)(0.0, cleanYM2 * invSpatialCnt))
					: 0.0;
				const double curMVar = spatialMidEnergy * invSpatialCnt;
				const double curHVar = spatialFineEnergy * invSpatialCnt;
				const double spatialDetailRms = std::sqrt((std::max)(0.0, curHVar));
				cellSpatialDetailRms[cIdx] = spatialDetailRms;
				cellCurMidE[cIdx] = curMVar;
				cellCurFineE[cIdx] = curHVar;
				for (int rk = 0; rk < K; ++rk)
				{
					cellRefMidE[rk][cIdx] = refMidEnergyArr[rk] * invSpatialCnt;
					cellRefFineE[rk][cIdx] = refFineEnergyArr[rk] * invSpatialCnt;
				}
				cellPrevMidE[cIdx] = (prevRefIdx >= 0) ? cellRefMidE[prevRefIdx][cIdx] : 0.0;
				cellPrevFineE[cIdx] = (prevRefIdx >= 0) ? cellRefFineE[prevRefIdx][cIdx] : 0.0;
				cellOwnGrainVarArr[cIdx] = (splitActive && spatialPxCnt > 0)
					? (cellOwnGrainEnergy * invSpatialCnt)
					: 0.0;
				// Pass 4 P10g quantization-SNR floor: sub-quantization dust (totalGrain <= 2*baseQuantVar)
				// ramps smoothly to 0 so 0.01-code dust never perturbs grain subtraction or band weights.
				const double effRetainedGrainVar2a = cellRetainedGrainVar *
					SmoothstepC1(2.0 * baseQuantVar, 4.0 * baseQuantVar, cellOwnGrainVarArr[cIdx] + cellRetainedGrainVar);

				const double cleanTexMH = (std::max)(0.0, curMVar - effRetainedGrainVar2a * gains.mid * in.psdShape.ForBand(1)) +
				                          (std::max)(0.0, curHVar - effRetainedGrainVar2a * gains.fine * in.psdShape.ForBand(2));
				const uint8_t actClass = (cleanTexMH > activityTexFloor) ? 1u : 0u;
				cellActivityClass[cIdx] = actClass;

				if (isFaceMaskedCell(cIdx) || nonFiniteCellFlag[cIdx] != 0u)
				{
					if (isFaceMaskedCell(cIdx))
						++res.faceMaskedCells;
					const double cellStepScaleVal = cellStepScales[cIdx];
					const double cellStepScaleSq = cellStepScaleVal * cellStepScaleVal;
					TdMapsView::Block& mBlock = res.tdMaps[cIdx];
					mBlock.f[TdMapsView::kValidity] = 0.0f;
					mBlock.f[TdMapsView::kTrailConfidence0] = 0.0f;
					mBlock.f[TdMapsView::kTrailConfidence1] = 0.0f;
					mBlock.f[TdMapsView::kResidual] = 0.0f;
					mBlock.f[TdMapsView::kRealDetail] = static_cast<float>(spatialDetailRms);
					mBlock.f[TdMapsView::kStability] = 0.0f;
					mBlock.f[TdMapsView::kOwnGrain] = static_cast<float>(std::sqrt((std::max)(0.0, cellRetainedGrainVar)));
					mBlock.f[TdMapsView::kCodingNoise] = static_cast<float>(std::sqrt((std::max)(0.0, a2Stats.totalVar * cellStepScaleSq)));
					mBlock.f[TdMapsView::kLightGain] = 1.0f;
					mBlock.f[TdMapsView::kLightOffset] = 0.0f;
					mBlock.f[TdMapsView::kDrift] = 0.0f;
					mBlock.f[TdMapsView::kBandMask] = 0.0f;
					continue;
				}

				bool refBlurrierM2a[kMaxBlendRefs] = {};
				double ownCM2a[kMaxBlendRefs][kMaxBlendRefs] = {};
				bool hasOwnCM2a = false;
				constexpr int kBandOrder2a[3] = { 1, 2, 0 };
				for (int bOrd = 0; bOrd < 3; ++bOrd)
				{
					const int b = kBandOrder2a[bOrd];
					const int bandPoolR = cfg_.PoolRadiusForBand(b);
					const TdV2Plane& curB = bandPlaneOf(curBands, b);
					double muWelford[kMaxBlendRefs] = {};
					double scatterWelford[kMaxBlendRefs][kMaxBlendRefs] = {};
					size_t sampleCount = 0;
					double ownSumProd[kMaxBlendRefs][kMaxBlendRefs] = {};
					size_t ownSampleCount = 0;

					const int py0 = (std::max)(active.y0, (cy - bandPoolR) * cellPx);
					const int py1 = (std::min)(active.y1, (cy + bandPoolR + 1) * cellPx);
					const int px0 = (std::max)(active.x0, (cx - bandPoolR) * cellPx);
					const int px1 = (std::min)(active.x1, (cx + bandPoolR + 1) * cellPx);

					// RED-BUG-7b + Stage A4-1 (H1) + Pass 4: Use per-band focus- and motion-gated active bitmask
					// (separate H-band mask for tighter 1.0 px/f fine cutoff, skipFineBandInBokeh, and realTimeLmOnly).
					const int centerMask = (b == 0) ? cellEffMaskL[cIdx] : ((b == 1) ? cellEffMaskMH[cIdx] : cellEffMaskH[cIdx]);
					const int centerEbMask = (b == 0) ? cellEbMaskL[cIdx] : ((b == 1) ? cellEbMaskMH[cIdx] : cellEbMaskH[cIdx]);
					bool cellRefActive[kMaxBlendRefs] = {};
					for (int k = 0; k < K; ++k)
						cellRefActive[k] = ((centerMask & (1 << k)) != 0);
					if (centerMask == 0)
						continue;

					double centerOwnTraceH = 0.0;
					if (b == 2)
					{
						for (int k = 0; k < K; ++k)
							if (cellRefActive[k])
								centerOwnTraceH += cellOwnDiagH[cIdx][k];
					}

					for (int y = py0; y < py1; ++y)
					{
						const int pcy = (std::min)(res.cellsH - 1, y / cellPx);
						for (int x = px0; x < px1; ++x)
						{
							const int pcx = (std::min)(res.cellsW - 1, x / cellPx);
							const size_t pCell = static_cast<size_t>(pcy) * res.cellsW + pcx;
							if (isFaceMaskedCell(pCell) || isFocusVetoedBand(pCell, b) || nonFiniteCellFlag[pCell] != 0u)
								continue;

							const int nbrMask = (b == 0) ? cellEffMaskL[pCell] : ((b == 1) ? cellEffMaskMH[pCell] : cellEffMaskH[pCell]);
							if ((nbrMask & centerMask) != centerMask)
								continue;
							if (b == 2 && pCell != cIdx && centerOwnTraceH > 0.0)
							{
								double nbrOwnTraceH = 0.0;
								for (int k = 0; k < K; ++k)
									if (cellRefActive[k])
										nbrOwnTraceH += cellOwnDiagH[pCell][k];
								if (nbrOwnTraceH > kHuberKneeSq * centerOwnTraceH)
									continue;
							}

							const size_t pIdx = static_cast<size_t>(y) * w + x;
							bool allValid = true;
							double diffs[kMaxBlendRefs] = {};
							const double curV = curB.at(x, y);
							for (int k = 0; k < K; ++k)
							{
								if ((nbrMask & (1 << k)) == 0)
								{
									diffs[k] = 0.0;
									continue;
								}
								if (refs[k].validPx[pIdx] == 0u)
								{
									allValid = false;
									break;
								}
								const double dVal = curV - bandPlaneOf(refs[k].bands, b).at(x, y);
								if (!std::isfinite(dVal))
								{
									allValid = false;
									break;
								}
								diffs[k] = cellRefActive[k] ? dVal : 0.0;
							}
							if (allValid)
							{
								++sampleCount;
								const double invN = 1.0 / static_cast<double>(sampleCount);
								double deltaPrev[kMaxBlendRefs] = {};
								for (int i = 0; i < K; ++i)
								{
									deltaPrev[i] = diffs[i] - muWelford[i];
									muWelford[i] += deltaPrev[i] * invN;
								}
								for (int i = 0; i < K; ++i)
								{
									for (int j = i; j < K; ++j)
										scatterWelford[i][j] += deltaPrev[i] * (diffs[j] - muWelford[j]);
								}
								if (pCell == cIdx)
								{
									++ownSampleCount;
									for (int i = 0; i < K; ++i)
										for (int j = i; j < K; ++j)
											ownSumProd[i][j] += diffs[i] * diffs[j];
								}
							}
						}
					}

					if (sampleCount == 0)
						continue;

					CellBandMoments& cm = cellMoments[b][cIdx];
					cm.sampleCount = sampleCount;
					cm.ownSampleCount = ownSampleCount;
					const double invSampleN = 1.0 / static_cast<double>(sampleCount);
					for (int i = 0; i < K; ++i)
					{
						for (int j = i; j < K; ++j)
						{
							const double m2 = scatterWelford[i][j] * invSampleN + muWelford[i] * muWelford[j];
							const double val = (i == j && m2 < 0.0) ? 0.0 : m2;
							cm.C[i][j] = val;
							cm.C[j][i] = val;
						}
					}

					for (int k = 0; k < K; ++k)
					{
						const double ownDiag = (ownSampleCount > 0)
							? (ownSumProd[k][k] / static_cast<double>(ownSampleCount))
							: cm.C[k][k];
						cm.ownCkk[k] = ownDiag;
						cellDiagC[b][k][cIdx] = (std::min)(ownDiag, cm.C[k][k]);
					}
					if (b == 1 && ownSampleCount > 0)
					{
						const double invOwnM = 1.0 / static_cast<double>(ownSampleCount);
						for (int i = 0; i < K; ++i)
						{
							for (int j = i; j < K; ++j)
							{
								const double ov = ownSumProd[i][j] * invOwnM;
								ownCM2a[i][j] = (i == j && ov < 0.0) ? 0.0 : ov;
								ownCM2a[j][i] = ownCM2a[i][j];
							}
						}
						hasOwnCM2a = true;
					}

					// Precompute grain-corrected three-cornered-hat c_IV per ref for A2e frame prior pooling.
					// PROD-ALGO-BUG-10: Derived collinearity floor rejects exact/near-duplicate copies (|R0-R1| < 0.05 LSB)
					// without falsely rejecting genuinely independent clean peaks on heavily damaged B-frames!
					const double collinearFloor = 0.01 * baseQuantVar * bandTransfer[b];
					auto refsCollinear = [collinearFloor](double ckk, double cjj, double ckj) -> bool
					{
						const double mx = (std::max)(ckk, cjj);
						return (mx > kEngineNumFloor) && ((ckk + cjj - 2.0 * ckj) <= (collinearFloor + 1e-6 * mx));
					};
					const double psdScale = in.psdShape.ForBand(b);
					bool cellContributedA2e = false;
					for (int k = 0; k < K; ++k)
					{
						if (!cellRefActive[k])
							continue;
						const int partner = findIndependentA1PartnerMasked(k, centerMask);
						if (partner >= 0 && !refsCollinear(cm.C[k][k], cm.C[partner][partner], cm.C[k][partner]))
						{
							cm.hasIndependentPartner[k] = true;
							double subpixelBias = 0.0;
							if (cfg_.enableSubpixelHAttenuationDebias && b >= 1 &&
							    cIdx < refs[k].motionVx.size() && cIdx < refs[partner].motionVx.size())
							{
								const double curBandVar2a = (b == 1) ? curMVar : curHVar;
								subpixelBias = ComputeSubpixelBandAttenuationBias(
									b, useBilinWarp,
									refs[k].motionVx[cIdx], refs[k].motionVy[cIdx],
									refs[partner].motionVx[cIdx], refs[partner].motionVy[cIdx],
									curBandVar2a, effRetainedGrainVar2a * bandTransfer[b] * psdScale, effTopSigma);
							}
							const double grainTerm = (std::max)(0.0, effRetainedGrainVar2a) * bandTransfer[b] * (std::max)(0.0, psdScale);
							const double rawIv = cm.C[k][partner] - grainTerm - (std::max)(0.0, subpixelBias);
							const double nEff = EffectiveSamplesForBand(b, static_cast<double>(cm.sampleCount), effTopSigma);
							// Pass 4 Fix 1: Orthogonal Bi-Prediction Residual U_perp^clean + Asymmetric Parseval Clean-Energy Deficit.
							// Gated by M-band structural phase alignment ComputeBiPredRefAlignGate so opposite-sign warp /
							// disocclusion misalignment (which also gives C_{k,p} < 0) NEVER triggers false bi-prediction!
							double betaBiPred = ComputeBiPredIndicator(
								cm.C[k][k], cm.C[partner][partner], cm.C[k][partner], nEff,
								baseQuantVar * bandTransfer[b]);
							if (betaBiPred > 0.0 && hasOwnCM2a)
							{
								const double midAlignFloor = 2.0 * baseQuantVar * bandTransfer[1];
								betaBiPred *= ComputeBiPredRefAlignGate(
									cellRefMidE[k][cIdx], cellRefMidE[partner][cIdx],
									ownCM2a[k][k], ownCM2a[partner][partner], ownCM2a[k][partner], midAlignFloor);
							}
							double effRawC = rawIv;
							double effUpperCap = (std::max)(0.0, (std::min)(cm.C[k][k], cm.C[partner][partner]));
							const double csVal2a = cellStepScales[cIdx];
							const double effBlurNoise2a = (std::max)(2.0 * baseQuantVar, a2Stats.valid ? (std::max)(0.0, a2Stats.totalVar) : 0.0);
							const double quantMargin2a = effBlurNoise2a * bandTransfer[b] * csVal2a * csVal2a;
							double cleanCurE2a = 0.0;
							double cleanRefE2a = 0.0;
							bool blurrierRef2a = refBlurrierM2a[k];
							const double mvXk2a = (cIdx < refs[k].motionVx.size()) ? refs[k].motionVx[cIdx] : 0.0;
							const double mvYk2a = (cIdx < refs[k].motionVy.size()) ? refs[k].motionVy[cIdx] : 0.0;
							if (b == 1)
							{
								const double warpGainM2a = BandWarpVarianceGain(1, useBilinWarp, mvXk2a, mvYk2a);
								const double warpGainH2a = BandWarpVarianceGain(2, useBilinWarp, mvXk2a, mvYk2a, effTopSigma);
								cleanCurE2a = (std::max)(0.0, curMVar - grainTerm);
								cleanRefE2a = (std::max)(0.0, cellRefMidE[k][cIdx] - grainTerm);
								const double gTermH2a = (std::max)(0.0, effRetainedGrainVar2a) * bandTransfer[2] * (std::max)(0.0, in.psdShape.ForBand(2));
								bool hAlsoAtten2a = ((std::max)(0.0, cellRefFineE[k][cIdx] - gTermH2a) < warpGainH2a * (std::max)(0.0, curHVar - gTermH2a));
								if (cfg_.enableAsymmetricBlindC && !hAlsoAtten2a)
								{
									const double qMarginH2a = effBlurNoise2a * bandTransfer[2] * csVal2a * csVal2a;
									hAlsoAtten2a = (((cellRefFineE[k][cIdx] - warpGainH2a * curHVar) - cellOwnDiagH[cIdx][k]) <= qMarginH2a);
								}
								const double nEffOwn2a = EffectiveSamplesForBand(
									1, static_cast<double>(cm.ownSampleCount > 0 ? cm.ownSampleCount : cm.sampleCount));
								blurrierRef2a = hAlsoAtten2a && IsRefSpatiallyBlurrier(
									curMVar, cellRefMidE[k][cIdx], cm.ownCkk[k], grainTerm, quantMargin2a, nEffOwn2a, warpGainM2a);
								if (blurrierRef2a)
									refBlurrierM2a[k] = true;
							}
							else if (b == 2)
							{
								const double warpGainH2a = BandWarpVarianceGain(2, useBilinWarp, mvXk2a, mvYk2a, effTopSigma);
								cleanCurE2a = (std::max)(0.0, curHVar - grainTerm);
								cleanRefE2a = (std::max)(0.0, cellRefFineE[k][cIdx] - grainTerm);
								if (!blurrierRef2a && betaBiPred > 0.0)
								{
									const double nEffOwn2a = EffectiveSamplesForBand(
										2, static_cast<double>(cm.ownSampleCount > 0 ? cm.ownSampleCount : cm.sampleCount), effTopSigma);
									blurrierRef2a = IsRefSpatiallyBlurrier(
										curHVar, cellRefFineE[k][cIdx], cm.ownCkk[k], grainTerm, quantMargin2a, nEffOwn2a, warpGainH2a);
								}
							}
							if (betaBiPred > 0.0)
							{
								const double uPerpClean = EstimateOrthogonalBiPredResidual(
									cm.C[k][k], cm.C[partner][partner], cm.C[k][partner],
									effRetainedGrainVar2a, bandTransfer[b], psdScale, subpixelBias);
								double cBiPred = uPerpClean;
								double cSelfCap = (std::max)(0.0, cm.C[k][k]);
								if (b >= 1)
								{
									const double curBandE = (b == 1) ? curMVar : curHVar;
									const double refBandE = (b == 1) ? cellRefMidE[k][cIdx] : cellRefFineE[k][cIdx];
									if (cleanRefE2a >= cleanCurE2a)
									{
										const double deltaE = EstimateEnergyDeficitC(refBandE, curBandE, effRetainedGrainVar2a, bandTransfer[b], psdScale);
										cBiPred = (uPerpClean > deltaE) ? uPerpClean : deltaE;
										// Continuous Parseval upper bound across cleanRefE == cleanCurE (deltaE -> 0+ matches uPerpClean).
										cSelfCap = (std::min)(cSelfCap, uPerpClean + deltaE);
									}
									else if (blurrierRef2a)
									{
										// H2(1): Zero BOTH cBiPred and cSelfCap so EB shrinkage cannot pull cA1 > 0 on blurrier ref!
										cBiPred = 0.0;
										cSelfCap = 0.0;
									}
									else
									{
										// Derived Parseval bound: a softer ref with zero energy deficit cannot claim c > uPerpClean via ebPrior.
										cSelfCap = (std::min)(cSelfCap, uPerpClean);
									}
								}
								if (cBiPred > cSelfCap)
									cBiPred = cSelfCap;
								effRawC = (1.0 - betaBiPred) * rawIv + betaBiPred * cBiPred;
								effUpperCap = (1.0 - betaBiPred) * effUpperCap + betaBiPred * cSelfCap;
							}
							if (cfg_.enableAsymmetricBlindC && b >= 1 && !blurrierRef2a && !refs[k].isExactCopy)
							{
								const double curBandE2a = (b == 1) ? curMVar : curHVar;
								const double refBandE2a = (b == 1) ? cellRefMidE[k][cIdx] : cellRefFineE[k][cIdx];
								const double nEffOwnAsym = EffectiveSamplesForBand(
									b, static_cast<double>(cm.ownSampleCount > 0 ? cm.ownSampleCount : cm.sampleCount), effTopSigma);
								const double cAsym2a = EstimateAsymmetricParsevalDeficitC(
									curBandE2a, refBandE2a, cm.ownCkk[k], cm.C[k][k], grainTerm, quantMargin2a, nEffOwnAsym);
								if (cAsym2a > 0.0)
								{
									if (cAsym2a > effRawC)
										effRawC = cAsym2a;
									if (cAsym2a > effUpperCap)
										effUpperCap = cAsym2a;
								}
							}
							// H2(2): Exact Pythagorean spatial-blur no-smudging guard (immune to additive coding noise on X):
							if (blurrierRef2a)
							{
								effRawC = 0.0;
								effUpperCap = 0.0;
							}
							cm.cIvRaw[k] = std::isfinite(effRawC) ? effRawC : 0.0;
							cm.cIvUpperCap[k] = effUpperCap;
							cm.cIvBetaBiPred[k] = blurrierRef2a ? 0.0 : betaBiPred;
							cm.cIvSeSq[k] = SamplingVarianceOfCrossMoment(cm.C[k][k], cm.C[partner][partner], cm.C[k][partner], nEff);
							const double clippedC = (cm.cIvRaw[k] <= 0.0) ? 0.0 : (cm.cIvRaw[k] < effUpperCap ? cm.cIvRaw[k] : effUpperCap);
							cm.cIvClipped[k] = clippedC;
							// H1: Exclude partial focus transitions (focusDelta >= 0.5*bokehMatchDelta) from frame-wide A2e/EB!
							const bool pairEbClean = ((centerEbMask & (1 << k)) != 0) && ((centerEbMask & (1 << partner)) != 0);
							cm.ebEligible[k] = pairEbClean;
							if (cfg_.enableAsymmetricBlindC && pairEbClean && !refs[k].isExactCopy && !isFocusVetoedBand(cIdx, b))
							{
								if (std::isfinite(cm.cIvClipped[k]))
									a2eSamplesPerRef[b][actClass][k].push_back(cm.cIvClipped[k]);
							}
							if (!cellContributedA2e && pairEbClean && !refs[k].isExactCopy && !isFocusVetoedBand(cIdx, b))
							{
								if (std::isfinite(cm.cIvClipped[k]))
								{
									a2eSamples[b][actClass].push_back(cm.cIvClipped[k]);
									cellContributedA2e = true;
								}
							}
						}
					}
				}
			}
		}

		// ---- TD-U4 (Owner D4(b) / UPG-BLKR-1 / UPG-MED-2): Optional 2-Frame Same-Role Statistics-Only Pooling (DEFAULT OFF) ----
		// Pools ONLY cell statistics (C, c_raw - NEVER pixels or weights!) across at most 2 recent frames of the same role:
		//   Peak -> 0, Reference -> 1, NonReference -> 2; skips Unknown & ExactCopy (-1) so pulldown repeats never poison stats!
		// Requires matching RefRole per slot, source-seconds age <= kA2eHistoryHorizonSec, and low inter-frame cell motion
		// (|v| < 0.5 * cellPx) so fast-moving cells never mix unrelated spatial content.
		const double frameHz = (std::isfinite(cfg_.sourceHz) && cfg_.sourceHz > 0.0) ? cfg_.sourceHz : kDefaultSourceHz;
		if (!in.isPulldownRepeat)
			elapsedSec_ += (1.0 / frameHz);
		auto roleToPoolIdx = [](QualityPattern::FrameRole r) -> int
		{
			switch (r)
			{
			case QualityPattern::FrameRole::Peak:         return 0;
			case QualityPattern::FrameRole::Reference:    return 1;
			case QualityPattern::FrameRole::NonReference: return 2;
			case QualityPattern::FrameRole::Unknown:
			case QualityPattern::FrameRole::ExactCopy:
			default:                                      return -1;
			}
		};
		const int roleIdx = roleToPoolIdx(in.frameRole);
		if (effectiveCut || effFadeKeep < 1.0)
		{
			for (auto& slot : sameRoleStats_)
				slot.Reset();
		}
		else if (cfg_.enableTwoFrameSameRoleStatsPool && roleIdx >= 0)
		{
			SameRoleStatsSlot& prevSlot = sameRoleStats_[static_cast<size_t>(roleIdx)];
			// Capture unmerged snapshot of current frame's cell stats BEFORE merging with prevSlot.
			SameRoleStatsSlot curSnapshot;
			curSnapshot.valid = true;
			curSnapshot.cellsW = res.cellsW;
			curSnapshot.cellsH = res.cellsH;
			curSnapshot.refCount = K;
			curSnapshot.timeSec = elapsedSec_;
			for (int i = 0; i < K; ++i)
				curSnapshot.refRoles[i] = refSpecs[static_cast<size_t>(i)].role;
			for (int b = 0; b < 3; ++b)
			{
				curSnapshot.bands[b].resize(numCells);
				for (size_t ci = 0; ci < numCells; ++ci)
				{
					if (nonFiniteCellFlag[ci] != 0u)
						continue;
					const CellBandMoments& src = cellMoments[b][ci];
					SameRoleCellStat& dst = curSnapshot.bands[b][ci];
					dst.sampleCount = src.sampleCount;
					for (int i = 0; i < K; ++i)
					{
						dst.cIvRaw[i] = src.cIvRaw[i];
						dst.hasPartner[i] = src.hasIndependentPartner[i];
						for (int j = 0; j < K; ++j)
							dst.C[i][j] = src.C[i][j];
					}
				}
			}

			bool rolesMatch = prevSlot.valid && prevSlot.cellsW == res.cellsW &&
			                  prevSlot.cellsH == res.cellsH && prevSlot.refCount == K &&
			                  (elapsedSec_ - prevSlot.timeSec) <= kA2eHistoryHorizonSec;
			if (rolesMatch)
			{
				for (int i = 0; i < K; ++i)
				{
					if (prevSlot.refRoles[i] != refSpecs[static_cast<size_t>(i)].role)
					{
						rolesMatch = false;
						break;
					}
				}
			}

			if (rolesMatch)
			{
				const double maxStaticSpeedPx = 0.5 * static_cast<double>(cellPx);
				for (int b = 0; b < 3; ++b)
				{
					a2eSamples[b][0].clear();
					a2eSamples[b][1].clear();
					for (int kr = 0; kr < K; ++kr)
					{
						a2eSamplesPerRef[b][0][kr].clear();
						a2eSamplesPerRef[b][1][kr].clear();
					}
					for (size_t ci = 0; ci < numCells; ++ci)
					{
						if (nonFiniteCellFlag[ci] != 0u)
							continue;
						CellBandMoments& cm = cellMoments[b][ci];
						const SameRoleCellStat& pm = prevSlot.bands[b][ci];
						// Gate 2-frame static-coordinate merge strictly to low-motion cells (|v| < 0.5 * cellPx).
						bool lowMotionCell = true;
						for (int i = 0; i < K; ++i)
						{
							if (ci < refs[i].motionVx.size() && ci < refs[i].motionVy.size())
							{
								const double spd = std::hypot(refs[i].motionVx[ci], refs[i].motionVy[ci]);
								if (!std::isfinite(spd) || spd >= maxStaticSpeedPx)
								{
									lowMotionCell = false;
									break;
								}
							}
						}
						if (cm.sampleCount == 0 || pm.sampleCount == 0 || !lowMotionCell)
						{
							// Still preserve current cell's A2e observation even when not merged.
							if (cm.sampleCount > 0)
							{
								bool pushedLegacy = false;
								for (int k = 0; k < K; ++k)
								{
									if (cm.hasIndependentPartner[k] && cm.ebEligible[k] && !refs[k].isExactCopy && !isFocusVetoedBand(ci, b))
									{
										if (std::isfinite(cm.cIvClipped[k]))
										{
											if (cfg_.enableAsymmetricBlindC)
												a2eSamplesPerRef[b][cellActivityClass[ci]][k].push_back(cm.cIvClipped[k]);
											if (!pushedLegacy)
											{
												a2eSamples[b][cellActivityClass[ci]].push_back(cm.cIvClipped[k]);
												pushedLegacy = true;
											}
										}
									}
								}
							}
							continue;
						}
						const double nCur = static_cast<double>(cm.sampleCount);
						const double nPrev = static_cast<double>(pm.sampleCount);
						const double nTot = nCur + nPrev;
						const double wCur = nCur / nTot;
						const double wPrev = nPrev / nTot;
						for (int i = 0; i < K; ++i)
						{
							for (int j = 0; j < K; ++j)
								cm.C[i][j] = wCur * cm.C[i][j] + wPrev * pm.C[i][j];
						}
						for (int k = 0; k < K; ++k)
							cellDiagC[b][k][ci] = (std::min)(cellDiagC[b][k][ci], cm.C[k][k]);
						cm.sampleCount = cm.sampleCount + pm.sampleCount;
						const double nEffMerged = EffectiveSamplesForBand(b, static_cast<double>(cm.sampleCount), effTopSigma);
						const int ciMask = (b == 0) ? cellEffMaskL[ci] : ((b == 1) ? cellEffMaskMH[ci] : cellEffMaskH[ci]);
						bool cellContributed = false;
						for (int k = 0; k < K; ++k)
						{
							const int partner = findIndependentA1PartnerMasked(k, ciMask);
							if (partner >= 0 && cm.hasIndependentPartner[k] && pm.hasPartner[k])
							{
								cm.cIvRaw[k] = wCur * cm.cIvRaw[k] + wPrev * pm.cIvRaw[k];
								cm.cIvUpperCap[k] = (std::max)(0.0, (std::min)(cm.C[k][k], cm.C[partner][partner]));
								cm.cIvSeSq[k] = SamplingVarianceOfCrossMoment(cm.C[k][k], cm.C[partner][partner], cm.C[k][partner], nEffMerged);
								const double clipped = cm.cIvRaw[k] <= 0.0 ? 0.0 : (cm.cIvRaw[k] < cm.cIvUpperCap[k] ? cm.cIvRaw[k] : cm.cIvUpperCap[k]);
								cm.cIvClipped[k] = clipped;
								if (cfg_.enableAsymmetricBlindC && cm.ebEligible[k] && !refs[k].isExactCopy && !isFocusVetoedBand(ci, b) &&
								    std::isfinite(clipped))
								{
									a2eSamplesPerRef[b][cellActivityClass[ci]][k].push_back(clipped);
								}
								if (!cellContributed && cm.ebEligible[k] && !refs[k].isExactCopy && !isFocusVetoedBand(ci, b))
								{
									if (std::isfinite(clipped))
									{
										a2eSamples[b][cellActivityClass[ci]].push_back(clipped);
										cellContributed = true;
									}
								}
							}
						}
					}
				}
			}
			prevSlot = std::move(curSnapshot);
		}

		// ---- Frame-Level TD-U1 & TD-U4 Reductions: Aligned Sharpness r_t, A2e Prior U_j(class), & EB Spread tau^2 ----
		if (prevRefIdx >= 0 && prevRefIdx < static_cast<int>(refSpecs.size()) && refSpecs[prevRefIdx].motion != nullptr)
		{
			const CellMotionField& pmf = *refSpecs[prevRefIdx].motion;
			std::vector<uint8_t> alignedExcludeFlag(numCells, 0u);
			for (size_t ci = 0; ci < numCells; ++ci)
				alignedExcludeFlag[ci] = (cellFocusFlagged[ci] != 0u || nonFiniteCellFlag[ci] != 0u) ? 1u : 0u;
			res.alignedSharpness = MeasureAlignedSharpnessFromCellEnergies(
				cellCurMidE, cellCurFineE, cellPrevMidE, cellPrevFineE,
				pmf.vx, pmf.vy, pmf.valid, &alignedExcludeFlag,
				&cellRetainedGrain, cfg_.sourceBits,
				refs[prevRefIdx].isExactCopy ? 1.0 : 0.0, 0.0,
				nullptr, nullptr, nullptr, nullptr, standIns, effTopSigma);
		}

		{
			EmpiricalOwnErrorPrior rawA2e;
			bool anyClassValid = false;
			for (int b = 0; b < 3; ++b)
			{
				for (int ac = 0; ac < kA2eActivityClasses; ++ac)
				{
					if (!a2eSamples[b][ac].empty())
					{
						rawA2e.U[b][ac] = (std::max)(0.0, ComputeActiveA2ePriorQ3(a2eSamples[b][ac]));
						rawA2e.cellCount[b][ac] = static_cast<uint32_t>(a2eSamples[b][ac].size());
						anyClassValid = true;
					}
				}
				// If one activity class had 0 cells (e.g. uniform frame), fall back cleanly to the other populated class.
				if (rawA2e.cellCount[b][0] == 0 && rawA2e.cellCount[b][1] > 0)
					rawA2e.U[b][0] = rawA2e.U[b][1];
				else if (rawA2e.cellCount[b][1] == 0 && rawA2e.cellCount[b][0] > 0)
					rawA2e.U[b][1] = rawA2e.U[b][0];
			}
			rawA2e.valid = anyClassValid;
			const bool freezeA2e = effectiveCut || (effFadeKeep < 1.0) || in.isPulldownRepeat;
			res.empiricalOwnError = a2eHistory_.ApplyCapAndRecord(
				rawA2e, in.frameRole, cfg_.sourceHz, freezeA2e, effectiveCut, in.isPulldownRepeat);
		}

		// M1B-3: Per-reference EB prior (ebPriorU[b][actClass][refSlot]) & per-ref tau^2 keyed by 4 canonical
		// RefRole slots (0=PrevPeak, 1=NextPeak, 2=PrevPeak2, 3=Carry/AnchoredCarry) with all 4 history slots
		// ticked every frame (1:1 CPU/GPU parity on horizon pruning and zero PrevPeak2/AnchoredCarry collision).
		auto canonicalRefSlot = [&](int k, RefRole r) -> int
		{
			if (k == anchoredCarryRefIdx) return 3;
			if (r == RefRole::PrevPeak) return 0;
			if (r == RefRole::NextPeak) return 1;
			if (r == RefRole::PrevPeak2) return 2;
			return 3;
		};
		std::array<EmpiricalOwnErrorPrior, kMaxBlendRefs> perRefA2e{};
		double ebTauSqPerRef[3][kA2eActivityClasses][kMaxBlendRefs] = {};
		if (cfg_.enableAsymmetricBlindC)
		{
			const bool freezeA2e = effectiveCut || (effFadeKeep < 1.0) || in.isPulldownRepeat;
			std::array<int, kMaxEbRoleSlots> kForSlot = { -1, -1, -1, -1 };
			for (int k = 0; k < K; ++k)
			{
				const int rs = canonicalRefSlot(k, refs[k].role);
				if (rs >= 0 && rs < kMaxEbRoleSlots && kForSlot[static_cast<size_t>(rs)] < 0)
					kForSlot[static_cast<size_t>(rs)] = k;
			}
			for (int rs = 0; rs < kMaxEbRoleSlots; ++rs)
			{
				const int k = kForSlot[static_cast<size_t>(rs)];
				EmpiricalOwnErrorPrior rawK;
				bool anyK = false;
				if (k >= 0)
				{
					for (int b = 0; b < 3; ++b)
					{
						for (int ac = 0; ac < kA2eActivityClasses; ++ac)
						{
							if (!a2eSamplesPerRef[b][ac][k].empty())
							{
								rawK.U[b][ac] = (std::max)(0.0, ComputeActiveA2ePriorQ3(a2eSamplesPerRef[b][ac][k]));
								rawK.cellCount[b][ac] = static_cast<uint32_t>(a2eSamplesPerRef[b][ac][k].size());
								anyK = true;
							}
						}
						if (rawK.cellCount[b][0] == 0 && rawK.cellCount[b][1] > 0)
							rawK.U[b][0] = rawK.U[b][1];
						else if (rawK.cellCount[b][1] == 0 && rawK.cellCount[b][0] > 0)
							rawK.U[b][1] = rawK.U[b][0];
					}
				}
				rawK.valid = anyK;
				const EmpiricalOwnErrorPrior effSlot = a2eHistoryPerRef_[static_cast<size_t>(rs)].ApplyCapAndRecord(
					rawK, in.frameRole, cfg_.sourceHz, freezeA2e, effectiveCut, in.isPulldownRepeat);
				if (k >= 0)
					perRefA2e[static_cast<size_t>(k)] = effSlot;
			}
			if (cfg_.enableEmpiricalBayesShrinkage)
			{
				for (int b = 0; b < 3; ++b)
				{
					for (int k = 0; k < K; ++k)
					{
						if (!perRefA2e[k].valid)
							continue;
						double meanRaw[kA2eActivityClasses] = {};
						double m2Raw[kA2eActivityClasses] = {};
						double sumSeSq[kA2eActivityClasses] = {};
						size_t cnt[kA2eActivityClasses] = {};
						for (size_t ci = 0; ci < numCells; ++ci)
						{
							if (isFaceMaskedCell(ci) || isFocusVetoedBand(ci, b) || nonFiniteCellFlag[ci] != 0u)
								continue;
							const CellBandMoments& cm = cellMoments[b][ci];
							if (cm.sampleCount == 0 || !cm.hasIndependentPartner[k] || !cm.ebEligible[k] || refs[k].isExactCopy)
								continue;
							if (!std::isfinite(cm.cIvRaw[k]) || !std::isfinite(cm.cIvSeSq[k]))
								continue;
							const int ac = static_cast<int>(cellActivityClass[ci]);
							++cnt[ac];
							const double d = cm.cIvRaw[k] - meanRaw[ac];
							meanRaw[ac] += d / static_cast<double>(cnt[ac]);
							m2Raw[ac] += d * (cm.cIvRaw[k] - meanRaw[ac]);
							sumSeSq[ac] += cm.cIvSeSq[k];
						}
						for (int ac = 0; ac < kA2eActivityClasses; ++ac)
						{
							if (cnt[ac] >= 2)
							{
								const double varRaw = m2Raw[ac] / static_cast<double>(cnt[ac] - 1);
								const double meanSe = sumSeSq[ac] / static_cast<double>(cnt[ac]);
								ebTauSqPerRef[b][ac][k] = (std::max)(0.0, varRaw - meanSe);
							}
						}
						if (cnt[0] < 2 && cnt[1] >= 2)
							ebTauSqPerRef[b][0][k] = ebTauSqPerRef[b][1][k];
						else if (cnt[1] < 2 && cnt[0] >= 2)
							ebTauSqPerRef[b][1][k] = ebTauSqPerRef[b][0][k];
					}
				}
			}
		}

		// TD-U4 (H-3): Cross-cell spread tau^2 = max(0, Var(c_raw) - mean(se^2)) per band x activity class.
		double ebTauSq[3][kA2eActivityClasses] = {};
		if (cfg_.enableEmpiricalBayesShrinkage && res.empiricalOwnError.valid)
		{
			for (int b = 0; b < 3; ++b)
			{
				double meanRaw[kA2eActivityClasses] = {};
				double m2Raw[kA2eActivityClasses] = {};
				double sumSeSq[kA2eActivityClasses] = {};
				size_t cnt[kA2eActivityClasses] = {};
				for (size_t ci = 0; ci < numCells; ++ci)
				{
					if (isFaceMaskedCell(ci) || isFocusVetoedBand(ci, b) || nonFiniteCellFlag[ci] != 0u)
						continue;
					const CellBandMoments& cm = cellMoments[b][ci];
					if (cm.sampleCount == 0)
						continue;
					const int ac = static_cast<int>(cellActivityClass[ci]);
					for (int k = 0; k < K; ++k)
					{
						if (!cm.hasIndependentPartner[k] || !cm.ebEligible[k] || refs[k].isExactCopy)
							continue;
						if (!std::isfinite(cm.cIvRaw[k]) || !std::isfinite(cm.cIvSeSq[k]))
							continue;
						++cnt[ac];
						const double d = cm.cIvRaw[k] - meanRaw[ac];
						meanRaw[ac] += d / static_cast<double>(cnt[ac]);
						m2Raw[ac] += d * (cm.cIvRaw[k] - meanRaw[ac]);
						sumSeSq[ac] += cm.cIvSeSq[k];
						break; // One unbiased c_IV observation per active cell
					}
				}
				for (int ac = 0; ac < kA2eActivityClasses; ++ac)
				{
					if (cnt[ac] >= 2)
					{
						const double varRaw = m2Raw[ac] / static_cast<double>(cnt[ac] - 1);
						const double meanSe = sumSeSq[ac] / static_cast<double>(cnt[ac]);
						ebTauSq[b][ac] = (std::max)(0.0, varRaw - meanSe);
					}
				}
				if (cnt[0] < 2 && cnt[1] >= 2)
					ebTauSq[b][0] = ebTauSq[b][1];
				else if (cnt[1] < 2 && cnt[0] >= 2)
					ebTauSq[b][1] = ebTauSq[b][0];
			}
		}

		// ---- Stage 2B: Per-cell blind c selection, constrained convex QP solve, motion/focus/region/deband/grain/fade gates ----
		// M2: Use bit-depth-scaled baseQuantVar = DepthScale(sourceBits)^2 / 12 consistently!
		const double regionBaseQuantVar = baseQuantVar;
		std::vector<double> cellDebandBoundL(numCells, 0.0);
		std::vector<double> cellDpbVoterGateArr(numCells, 1.0);

		for (int cy = 0; cy < res.cellsH; ++cy)
		{
			for (int cx = 0; cx < res.cellsW; ++cx)
			{
				const size_t cIdx = static_cast<size_t>(cy) * res.cellsW + cx;
				if (isFaceMaskedCell(cIdx) || nonFiniteCellFlag[cIdx] != 0u)
					continue;

				const double cellRetainedGrainVar = cellRetainedGrain[cIdx];
				const double spatialDetailRms = cellSpatialDetailRms[cIdx];
				const double curHVar = spatialDetailRms * spatialDetailRms;
				const double cellOwnGrainVar = cellOwnGrainVarArr[cIdx];
				const double cellStepScaleVal = cellStepScales[cIdx];
				const double cellStepScaleSq = cellStepScaleVal * cellStepScaleVal;
				const int actClass = static_cast<int>(cellActivityClass[cIdx]);

				// Stage A4-1: Evaluate continuous per-cell region descriptors (P11 pre-evaluated in Stage 2A, plus P12/kEdgeMap/P10g).
				CellRegionDescriptors regDesc;
				bool cellRegionNonFinite = (cellRegNonFinite[cIdx] != 0u);
				if (anyRegionFeature)
				{
					CellRegionInputs ri;
					ri.curFDebiased = focusCells[cIdx].curFDebiased;
					ri.curEnergy = focusCells[cIdx].curEnergy;
					ri.curM2 = focusCells[cIdx].curM2;
					ri.quantMidRmsBound = focusCells[cIdx].quantMidRmsBound;
					ri.refCount = K;
					for (int k = 0; k < K; ++k)
					{
						ri.refFDebiased[k] = focusCells[cIdx].refFDebiased[k];
						ri.refEnergy[k] = focusCells[cIdx].refEnergy[k];
						ri.refM2[k] = focusCells[cIdx].refM2[k];
					}
					if (in.p12TextureDensity != nullptr && cIdx < in.p12TextureDensity->size())
					{
						const double tv = (*in.p12TextureDensity)[cIdx];
						if (std::isfinite(tv))
							ri.extTextureDensity = tv;
						else
						{
							cellRegionNonFinite = true;
							nonFiniteCellFlag[cIdx] = 1u;
							if (standIns != nullptr)
								standIns->Engage(StandInKind::NonFiniteClosure, "non-finite P12 textureDensity");
						}
					}
					if (in.edgeMapCells != nullptr && cIdx < in.edgeMapCells->size())
					{
						const double ev = (*in.edgeMapCells)[cIdx];
						if (std::isfinite(ev))
							ri.extCellEdge = ev;
						else
						{
							cellRegionNonFinite = true;
							nonFiniteCellFlag[cIdx] = 1u;
							if (standIns != nullptr)
								standIns->Engage(StandInKind::NonFiniteClosure, "non-finite kEdgeMap cell value");
						}
					}
					ri.curMVar = cellCurMidE[cIdx];
					ri.curHVar = curHVar;
					ri.cellRetainedGrainVar = cellRetainedGrainVar;
					ri.cellOwnGrainVar = cellOwnGrainVar;
					ri.cellStepScaleSq = cellStepScaleSq;
					ri.effNoiseVar = regionEffNoiseVar;
					ri.baseQuantVar = regionBaseQuantVar;
					ri.fDefocus = regionFDefocus;
					ri.fSharp = regionFSharp;
					ri.gainMid = gains.mid;
					ri.gainFine = gains.fine;
					ri.gainD3 = gains.d3;
					ri.psdMid = in.psdShape.ForBand(1);
					ri.psdFine = in.psdShape.ForBand(2);
					ri.isExplicitBokeh = focusCells[cIdx].isExplicitBokeh;
					ri.opticalIsDefocused = focusCells[cIdx].isDefocused;
					regDesc = EvaluateCellRegionDescriptors(ri);
					regDesc.focusConf = cellRegFocusConf[cIdx];
					regDesc.curIsOutOfFocus = (cellRegCurOutOfFocus[cIdx] != 0u);
					for (int k = 0; k < K; ++k)
						regDesc.focusDelta[k] = cellRegFocusDelta[cIdx][k];
				}
				const double regionBandGain[3] = {
					1.0,
					cfg_.enableRegionTailoring ? regDesc.focusConf : 1.0,
					cfg_.enableRegionTailoring ? (regDesc.focusConf * (1.0 - regDesc.p10gShare * (1.0 - regDesc.textureDensity))) : 1.0
				};

				double cellWeightSumAll = 0.0;
				double cellResEnergy = 0.0;
				unsigned activeBandBits = 0;
				bool cellUsedSingleRefA2 = false;
				bool cellHadSingular = false;
				double cellDebandAddedShare = 0.0;
				double cellDebandQuantStep = 0.0;
				double cellDpbVoterGate = 1.0;
				bool refBlurrierM[kMaxBlendRefs] = {};
				const double effRetainedGrainVar2b = cellRetainedGrainVar *
					SmoothstepC1(2.0 * baseQuantVar, 4.0 * baseQuantVar, cellOwnGrainVar + cellRetainedGrainVar);
				const double effBlurNoise2b = (std::max)(2.0 * baseQuantVar, a2Stats.valid ? (std::max)(0.0, a2Stats.totalVar) : 0.0);
				{
					const CellBandMoments& cmM = cellMoments[1][cIdx];
					if (cmM.sampleCount > 0 && cfg_.estimator != VarianceEstimator::A2_RoundingCells)
					{
						const double gTermM = effRetainedGrainVar2b * bandTransfer[1] * in.psdShape.ForBand(1);
						const double gTermH = effRetainedGrainVar2b * bandTransfer[2] * in.psdShape.ForBand(2);
						const double qMarginM = effBlurNoise2b * bandTransfer[1] * cellStepScaleSq;
						const double nEffOwnM = EffectiveSamplesForBand(
							1, static_cast<double>(cmM.ownSampleCount > 0 ? cmM.ownSampleCount : cmM.sampleCount));
						const double curCleanH2b = (std::max)(0.0, curHVar - gTermH);
						for (int k = 0; k < K; ++k)
						{
							if (!refs[k].isExactCopy && refs[k].motionGate.gateMH[cIdx] > 0.0)
							{
								const double mvXk = (cIdx < refs[k].motionVx.size()) ? refs[k].motionVx[cIdx] : 0.0;
								const double mvYk = (cIdx < refs[k].motionVy.size()) ? refs[k].motionVy[cIdx] : 0.0;
								const double warpGainM = BandWarpVarianceGain(1, useBilinWarp, mvXk, mvYk);
								const double warpGainH = BandWarpVarianceGain(2, useBilinWarp, mvXk, mvYk, effTopSigma);
								bool hAlsoAtten = ((std::max)(0.0, cellRefFineE[k][cIdx] - gTermH) < warpGainH * curCleanH2b);
								if (cfg_.enableAsymmetricBlindC && !hAlsoAtten)
								{
									const double qMarginH2b = effBlurNoise2b * bandTransfer[2] * cellStepScaleSq;
									hAlsoAtten = (((cellRefFineE[k][cIdx] - warpGainH * curHVar) - cellOwnDiagH[cIdx][k]) <= qMarginH2b);
								}
								refBlurrierM[k] = hAlsoAtten && IsRefSpatiallyBlurrier(
									cellCurMidE[cIdx], cellRefMidE[k][cIdx], cmM.ownCkk[k], gTermM, qMarginM, nEffOwnM, warpGainM);
							}
						}
					}
				}

				// H3: Fail closed (w = 0, kValidity = 0) on any cell with non-finite P11/P12/kEdgeMap or non-positive stepScale!
				for (int b = 0; !cellRegionNonFinite && cellStepScaleVal > 0.0 && b < 3; ++b)
				{
					// Pass 4 (Workstream 4 / Owner Option 4): RealTime L+M-only tier leaves H-band untouched.
					if (lmOnlyThisFrame && b == 2)
						continue;
					const CellBandMoments& cm = cellMoments[b][cIdx];
					if (cm.sampleCount == 0)
						continue;

					const double (&C)[kMaxBlendRefs][kMaxBlendRefs] = cm.C;

					// Pass 3C Layer 1: Coarse-band (L) 2-vs-1 Agreement Voter BEFORE solving QP (1:1 CPU/GPU parity).
					// Evaluates at b == 0 (L-band) and applies across all 3 bands so disagreeing carry never distorts C^-1!
					if (b == 0 && cfg_.enableDpbDetailBankV2 && cfg_.enableDpbAgreementVoter && anchoredCarryRefIdx >= 0)
					{
						const double ancGateL = refs[anchoredCarryRefIdx].motionGate.gateL[cIdx];
						if (ancGateL > 0.0)
						{
							const bool driftOrFocusVeto =
								focusCells[cIdx].focusChange || focusCells[cIdx].explicitFocusChange ||
								(cIdx < cellDriftPx.size() && cellDriftPx[cIdx] > kAnchorDriftBarPx);
							if (driftOrFocusVeto)
							{
								cellDpbVoterGate = 0.0;
							}
							else
							{
								double rmsLocalL = 0.0;
								int localPeakCount = 0;
								for (int lk = 0; lk < K; ++lk)
								{
									if (lk == anchoredCarryRefIdx || refs[lk].role == RefRole::Carry)
										continue;
									if (refs[lk].motionGate.gateL[cIdx] > 0.0)
									{
										const double dLoc = std::sqrt((std::max)(0.0, C[lk][lk]));
										if (localPeakCount == 0 || dLoc > rmsLocalL)
											rmsLocalL = dLoc;
										++localPeakCount;
									}
								}
								if (localPeakCount > 0)
								{
									bool anyVoterEbValid = res.empiricalOwnError.valid;
									double voterEbPriorL = res.empiricalOwnError.valid
										? (std::max)(0.0, res.empiricalOwnError.ForBandClass(0, actClass))
										: 0.0;
									if (cfg_.enableAsymmetricBlindC)
									{
										anyVoterEbValid = false;
										voterEbPriorL = 0.0;
										for (int rk = 0; rk < K; ++rk)
										{
											if (perRefA2e[static_cast<size_t>(rk)].valid)
											{
												anyVoterEbValid = true;
												voterEbPriorL = (std::max)(voterEbPriorL,
													(std::max)(0.0, perRefA2e[static_cast<size_t>(rk)].ForBandClass(0, actClass)));
											}
										}
									}
									const double priorL = anyVoterEbValid
										? voterEbPriorL
										: (a2Stats.valid ? a2Stats.totalVar * cellStepScaleSq * bandTransfer[0] : 0.0);
									const double sigmaL = std::sqrt((std::max)(baseQuantVar * bandTransfer[0], (std::max)(0.0, priorL)));
									const double rmsCarryL = std::sqrt((std::max)(0.0, C[anchoredCarryRefIdx][anchoredCarryRefIdx]));
									cellDpbVoterGate = ComputeCoarse2vs1VoterGate(rmsCarryL, rmsLocalL, sigmaL);
								}
							}
							if (cellDpbVoterGate < 1.0 - 1e-6)
							{
								++res.voterCarryVetoCells;
								if (standIns != nullptr)
									standIns->Engage(StandInKind::VoterCarryVetoed, "Pass 3C L-band 2-vs-1 voter attenuated/vetoed carry");
							}
						}
						cellDpbVoterGateArr[cIdx] = cellDpbVoterGate;
					}

					// RED-BUG-7b + Stage A4-1 matched-focus bokeh + Pass 3C voter per-ref gating BEFORE solving QP:
					// occluded, barred, voter-vetoed, or rack-focus-mismatched refs NEVER distort C^-1 or steal simplex budget!
					bool refBlurrierBand[kMaxBlendRefs] = {};
					for (int k = 0; k < K; ++k)
						refBlurrierBand[k] = refBlurrierM[k];
					if (cfg_.enableAsymmetricBlindC && b == 2 && cfg_.estimator != VarianceEstimator::A2_RoundingCells)
					{
						const double gTermH2b = (std::max)(0.0, effRetainedGrainVar2b) * bandTransfer[2] * in.psdShape.ForBand(2);
						const double qMarginH2b = effBlurNoise2b * bandTransfer[2] * cellStepScaleSq;
						const double nEffOwnH2b = EffectiveSamplesForBand(
							2, static_cast<double>(cm.ownSampleCount > 0 ? cm.ownSampleCount : cm.sampleCount), effTopSigma);
						for (int k = 0; k < K; ++k)
						{
							if (!refs[k].isExactCopy && !refBlurrierBand[k] && refs[k].motionGate.gateH[cIdx] > 0.0)
							{
								const double mvXk = (cIdx < refs[k].motionVx.size()) ? refs[k].motionVx[cIdx] : 0.0;
								const double mvYk = (cIdx < refs[k].motionVy.size()) ? refs[k].motionVy[cIdx] : 0.0;
								const double warpGainH = BandWarpVarianceGain(2, useBilinWarp, mvXk, mvYk, effTopSigma);
								refBlurrierBand[k] = IsRefSpatiallyBlurrier(
									curHVar, cellRefFineE[k][cIdx], cm.ownCkk[k], gTermH2b, qMarginH2b, nEffOwnH2b, warpGainH);
							}
						}
					}
					double effRefGate[kMaxBlendRefs] = {};
					bool refActive[kMaxBlendRefs] = {};
					int subMap[kMaxBlendRefs] = {};
					int subK = 0;
					for (int k = 0; k < K; ++k)
					{
						double gVal = (b == 0)
							? refs[k].motionGate.gateL[cIdx]
							: ((b == 1) ? refs[k].motionGate.gateMH[cIdx] : refs[k].motionGate.gateH[cIdx]);
						if (cfg_.enableAsymmetricBlindC && b >= 1 && refBlurrierBand[k] &&
						    !refs[k].isExactCopy && cfg_.estimator != VarianceEstimator::A2_RoundingCells)
						{
							// M1B: Exclude proven spatially-blurrier ref from active QP subproblem so C_12 < 0
							// never assigns positive noise-cancellation weight to a blurry ref (KKT boundary w_k == 0).
							gVal = 0.0;
						}
						if (cfg_.enableDpbDetailBankV2 && k == anchoredCarryRefIdx)
						{
							gVal *= cellDpbVoterGate;
						}
						if (effBokehMatchDelta > 0.0)
						{
							const int oofMinBand = (cfg_.bokehMode == BokehMode::LowMidCellOnly) ? 2 : 1;
							if (focusCells[cIdx].explicitFocusChange || (regDesc.curIsOutOfFocus && b >= oofMinBand))
							{
								gVal = 0.0;
							}
							else
							{
								const double matchGate = 1.0 - SmoothstepC1(0.5 * effBokehMatchDelta, effBokehMatchDelta, regDesc.focusDelta[k]);
								gVal *= matchGate;
							}
						}
						effRefGate[k] = gVal;
						if (gVal > 0.0)
						{
							refActive[k] = true;
							subMap[subK++] = k;
						}
					}
					if (subK == 0)
						continue;

					// Stage A4-1: Continuous C^1 P12 activity-class blend for A2e/EB prior when enableRegionTailoring == true.
					const double bandPriorU = cfg_.enableRegionTailoring
						? ((1.0 - regDesc.textureDensity) * res.empiricalOwnError.ForBandClass(b, 0) +
						   regDesc.textureDensity * res.empiricalOwnError.ForBandClass(b, 1))
						: res.empiricalOwnError.ForBandClass(b, actClass);
					const double bandTauSq = cfg_.enableRegionTailoring
						? ((1.0 - regDesc.textureDensity) * ebTauSq[b][0] +
						   regDesc.textureDensity * ebTauSq[b][1])
						: ebTauSq[b][actClass];

					double cVec[kMaxBlendRefs] = {};
					for (int k = 0; k < K; ++k)
					{
						if (!refActive[k])
						{
							cVec[k] = 0.0;
							continue;
						}
						// A2 prior for ref k on band b (TD-U3 / H-1 / UPG-HIGH-5 + Pass 4):
						// Keep pure A2 rounding-cell prior when hasStepPrior == true, while lifting b >= 1 2-ref
						// cells by the local Parseval energy deficit Delta E_{k,b}^+ whenever spatial blur/dead-zone
						// detail wipe exceeds white quantization noise (strictly per-cell local, zero cross-cell coupling).
						const double psdScale = in.psdShape.ForBand(b);
						const double a2Step = EstimateC_A2(a2Stats, refs[k].isExactCopy) * cellStepScaleSq * bandTransfer[b];
						const bool effEbValidK = cfg_.enableAsymmetricBlindC ? perRefA2e[k].valid : res.empiricalOwnError.valid;
						const double effPriorUK = cfg_.enableAsymmetricBlindC
							? (cfg_.enableRegionTailoring
								? ((1.0 - regDesc.textureDensity) * perRefA2e[k].ForBandClass(b, 0) +
								   regDesc.textureDensity * perRefA2e[k].ForBandClass(b, 1))
								: perRefA2e[k].ForBandClass(b, actClass))
							: bandPriorU;
						const double effTauSqK = cfg_.enableAsymmetricBlindC
							? (cfg_.enableRegionTailoring
								? ((1.0 - regDesc.textureDensity) * ebTauSqPerRef[b][0][k] +
								   regDesc.textureDensity * ebTauSqPerRef[b][1][k])
								: ebTauSqPerRef[b][actClass][k])
							: bandTauSq;
						const bool useA2ePrior = cfg_.enableA2eEmpiricalPrior && !in.transformIdentified8x8 &&
						                         !in.hasStepPrior && effEbValidK;
						double rawA2 = a2Step;
						if (useA2ePrior)
						{
							if (refs[k].isExactCopy)
							{
								rawA2 = 0.0;
							}
							else
							{
								const double upperEnvelope = cm.hasIndependentPartner[k]
									? (effPriorUK + std::sqrt(kHuberKneeSq * (std::max)(0.0, effTauSqK)))
									: effPriorUK;
								rawA2 = upperEnvelope * cellStepScaleSq;
							}
						}
						else if (!refs[k].isExactCopy && cfg_.enableA2eEmpiricalPrior &&
						         !in.transformIdentified8x8 && cfg_.estimator != VarianceEstimator::A2_RoundingCells &&
						         ((lmOnlyThisFrame && b == 1) || (b == 2 && cm.hasIndependentPartner[k])))
						{
							if (lmOnlyThisFrame && b == 1)
							{
								const double deltaE = EstimateEnergyDeficitC(cellRefMidE[k][cIdx], cellCurMidE[cIdx], effRetainedGrainVar2b, bandTransfer[1], psdScale);
								if (deltaE > rawA2)
									rawA2 = deltaE;
							}
							else
							{
								const double gTermH = (std::max)(0.0, effRetainedGrainVar2b) * bandTransfer[2] * (std::max)(0.0, psdScale);
								const double cleanCurH = (std::max)(0.0, curHVar - gTermH);
								const double cleanRefH = (std::max)(0.0, cellRefFineE[k][cIdx] - gTermH);
								const double qMarginH = effBlurNoise2b * bandTransfer[2] * cellStepScaleSq;
								const double diffCleanH = cleanRefH - cleanCurH;
								if (diffCleanH > qMarginH && cleanRefH > kEngineNumFloor)
								{
									const double dropGate = SmoothstepC1(0.25, 0.50, diffCleanH / cleanRefH);
									const double snrGate = SmoothstepC1(qMarginH, 2.0 * qMarginH, diffCleanH);
									const double deltaE = EstimateEnergyDeficitC(cellRefFineE[k][cIdx], curHVar, effRetainedGrainVar2b, bandTransfer[2], psdScale) * dropGate * snrGate;
									if (deltaE > rawA2)
										rawA2 = deltaE;
								}
							}
						}
						const double cA2 = (std::min)(rawA2, C[k][k]);

						double cA1 = cA2;
						if (cm.hasIndependentPartner[k])
						{
							if (cfg_.enableEmpiricalBayesShrinkage && !refs[k].isExactCopy && effEbValidK)
							{
								cA1 = EmpiricalBayesShrinkC(
									cm.cIvRaw[k], cm.cIvSeSq[k], effPriorUK, effTauSqK, cm.cIvUpperCap[k]);
							}
							else
							{
								cA1 = cm.cIvClipped[k];
							}
						}
						else if (cfg_.estimator != VarianceEstimator::A2_RoundingCells)
						{
							cellUsedSingleRefA2 = true;
							for (int j = 0; j < K; ++j)
							{
								if (j == k || refs[j].isExactCopy || !refActive[j])
									continue;
								const double mxKJ = (std::max)(C[k][k], C[j][j]);
								const double collinearFloorB = 0.01 * baseQuantVar * bandTransfer[b];
								if (mxKJ > kEngineNumFloor && (C[k][k] + C[j][j] - 2.0 * C[k][j]) <= (collinearFloorB + 1e-6 * mxKJ))
									continue;
								double capBias = 0.0;
								if (cfg_.enableSubpixelHAttenuationDebias && b >= 1 &&
								    cIdx < refs[k].motionVx.size() && cIdx < refs[j].motionVx.size())
								{
									const double curBandVarCap = (b == 1) ? cellCurMidE[cIdx] : curHVar;
									capBias = ComputeSubpixelBandAttenuationBias(
										b, useBilinWarp,
										refs[k].motionVx[cIdx], refs[k].motionVy[cIdx],
										refs[j].motionVx[cIdx], refs[j].motionVy[cIdx],
										curBandVarCap, effRetainedGrainVar2b * bandTransfer[b] * psdScale, effTopSigma);
								}
								const double cap = EstimateC_A1(C[k][j], C[k][k], C[j][j],
								                                effRetainedGrainVar2b, bandTransfer[b], 1.0, psdScale, capBias);
								if (cap < cA1)
									cA1 = cap;
							}
						}

						if (!refs[k].isExactCopy && cfg_.estimator != VarianceEstimator::A2_RoundingCells && refBlurrierBand[k])
							cA1 = 0.0;
						const double effBetaBiPred = (refs[k].isExactCopy || refBlurrierBand[k]) ? 0.0 : cm.cIvBetaBiPred[k];
						if (cfg_.enableAsymmetricBlindC)
						{
							// M1B Candidate C: lift strictly toward own-cell bi-pred/deficit c_own,k (pre-EB).
							const double cOwnBiPred = cm.hasIndependentPartner[k] ? cm.cIvClipped[k] : cA1;
							cVec[k] = SelectBlindCWithOwnBiPred(cfg_.estimator, cA1, cA2, cOwnBiPred, effBetaBiPred);
							// M1B-2: General Asymmetric Parseval Deficit lower bound for b in {1, 2} even when betaBiPred == 0.
							if (b >= 1 && !refs[k].isExactCopy && !refBlurrierBand[k] &&
							    cfg_.estimator != VarianceEstimator::A2_RoundingCells)
							{
								const double gTermAsym = (std::max)(0.0, effRetainedGrainVar2b) * bandTransfer[b] * (std::max)(0.0, psdScale);
								const double qMarginAsym = effBlurNoise2b * bandTransfer[b] * cellStepScaleSq;
								const double curBandEAsym = (b == 1) ? cellCurMidE[cIdx] : curHVar;
								const double refBandEAsym = (b == 1) ? cellRefMidE[k][cIdx] : cellRefFineE[k][cIdx];
								const double nEffOwnAsym = EffectiveSamplesForBand(
									b, static_cast<double>(cm.ownSampleCount > 0 ? cm.ownSampleCount : cm.sampleCount), effTopSigma);
								const double cAsym = EstimateAsymmetricParsevalDeficitC(
									curBandEAsym, refBandEAsym, cm.ownCkk[k], C[k][k], gTermAsym, qMarginAsym, nEffOwnAsym);
								if (cAsym > cVec[k])
									cVec[k] = cAsym;
							}
						}
						else
						{
							cVec[k] = SelectBlindCWithBiPred(cfg_.estimator, cA1, cA2, effBetaBiPred);
						}
						if (refs[k].isExactCopy)
							cVec[k] = 0.0;
					}

					// TD-U3 (H-1): Per-block own-error variance U_j(block) for the honest transform-unknown statistical limit.
					double blockOwnU = a2Stats.totalVar * cellStepScaleSq * bandTransfer[b];
					if (cfg_.enableA2eEmpiricalPrior && !in.transformIdentified8x8 && res.empiricalOwnError.valid)
					{
						double sumC = 0.0;
						double maxC = 0.0;
						int nC = 0;
						for (int k = 0; k < K; ++k)
						{
							if (refActive[k] && !refs[k].isExactCopy)
							{
								const double ck = cVec[k] > 0.0 ? cVec[k] : 0.0;
								sumC += ck;
								if (ck > maxC)
									maxC = ck;
								++nC;
							}
						}
						blockOwnU = (nC > 0) ? (cfg_.enableAsymmetricBlindC ? maxC : (sumC / static_cast<double>(nC))) : 0.0;
					}
					cellOwnErrU[b][cIdx] = blockOwnU;

					// Compact active subproblem before SolveConvexWeights so barred/occluded/focus-mismatched refs never distort C^-1!
					double subC[kMaxBlendRefs][kMaxBlendRefs] = {};
					double subCVec[kMaxBlendRefs] = {};
					for (int i = 0; i < subK; ++i)
					{
						subCVec[i] = cVec[subMap[i]];
						for (int j = 0; j < subK; ++j)
							subC[i][j] = C[subMap[i]][subMap[j]];
					}
					const BlendSolveResult subSolved = SolveConvexWeights(subC, subCVec, subK, kDefaultTraceRegScale, standIns, cfg_.solverMode);
					BlendSolveResult solved{};
					solved.nonFiniteClosed = subSolved.nonFiniteClosed;
					solved.singular = subSolved.singular;
					if (!solved.nonFiniteClosed && !solved.singular)
					{
						for (int i = 0; i < subK; ++i)
							solved.weights[subMap[i]] = subSolved.weights[i];
					}
					if (solved.nonFiniteClosed)
					{
						nonFiniteCellFlag[cIdx] = 1u;
						continue;
					}
					if (solved.singular)
					{
						cellHadSingular = true;
						continue;
					}

					// Apply Owner Focus Rule & BokehMode (Plan s1.4 L135-L143 & H8) + Stage A4-1 continuous region modulation
					// + Pass 4 continuous C^1 bokeh H-band gate (skipFineBandInBokeh).
					const double focusGate = isFocusVetoedBand(cIdx, b) ? 0.0 : 1.0;
					const double bokehFineGain = (b == 2 && BokehFineRuleActive(cfg_) && !cfg_.enableRegionTailoring)
						? cellBokehFocusConf[cIdx]
						: 1.0;

					double bandWSum = 0.0;
					for (int k = 0; k < K; ++k)
					{
						const double wFinal = solved.weights[k] * effRefGate[k] * focusGate * regionBandGain[b] * bokehFineGain;
						cellW[b][k][cIdx] = wFinal;
						bandWSum += wFinal;
					}

					// Stage A4-1 Feature 3 (H2/M2): Direct L-band region-aware temporal debanding on flat/shallow-gradient regions.
					// Coherent L-band contours have DC response H_L(0) = 1 (NEVER divide blockOwnU by white-noise gains.low!),
					// preserve QP-solved peak weights w_k, and only raise td.maps/bound when weight is actually added!
					if (cfg_.enableRegionDeband && b == 0 && focusGate > 0.0)
					{
						const double a2VarCell = a2Stats.valid ? (std::max)(0.0, a2Stats.totalVar * cellStepScaleSq) : 0.0;
						const double coherentVarL = (std::max)(regionBaseQuantVar * cellStepScaleSq,
						                                       (std::max)(a2VarCell, (std::max)(0.0, blockOwnU)));
						const double quantStep = (in.hasStepPrior && effStepDelta > 0.0)
							? (std::max)(depthScale * cellStepScaleVal, effStepDelta * cellStepScaleVal)
							: std::sqrt(12.0 * coherentVarL);
						const double smoothL = 1.0 - SmoothstepC1(quantStep, std::sqrt(kHuberKneeSq) * quantStep, cellStdCleanY[cIdx]);
						const double debandRegion = (1.0 - regDesc.edgeStrength) * (1.0 - regDesc.textureDensity) *
						                            (1.0 - regDesc.p10gShare) * smoothL;
						if (debandRegion > kEngineNumFloor)
						{
							double agree[kMaxBlendRefs] = {};
							double nAgree = 0.0;
							for (int k = 0; k < K; ++k)
							{
								if (!refActive[k] || refs[k].isExactCopy)
									continue;
								const double rmsDiff = std::sqrt((std::max)(0.0, C[k][k]));
								const double stepAgree = 1.0 - SmoothstepC1(0.5 * quantStep, quantStep, rmsDiff);
								agree[k] = effRefGate[k] * stepAgree;
								nAgree += agree[k];
							}
							if (nAgree > kEngineNumFloor)
							{
								const double invDen = 1.0 / (1.0 + nAgree);
								const double wBaseSum = bandWSum;
								double lift[kMaxBlendRefs] = {};
								double liftSum = 0.0;
								for (int k = 0; k < K; ++k)
								{
									const double wEqK = agree[k] * invDen;
									lift[k] = (wEqK > cellW[0][k][cIdx]) ? (wEqK - cellW[0][k][cIdx]) : 0.0;
									liftSum += lift[k];
								}
								if (liftSum > kEngineNumFloor)
								{
									const double room = (std::max)(0.0, 1.0 - wBaseSum);
									const double liftScale = (liftSum > room) ? (room / liftSum) : 1.0;
									bandWSum = 0.0;
									for (int k = 0; k < K; ++k)
									{
										cellW[0][k][cIdx] += debandRegion * liftScale * lift[k];
										bandWSum += cellW[0][k][cIdx];
									}
									const double debandAdded = (std::max)(0.0, bandWSum - wBaseSum);
									if (debandAdded > kEngineNumFloor)
									{
										cellDebandAddedShare = RampMath::Clamp01(debandAdded / (std::max)(bandWSum, kEngineNumFloor));
										cellDebandQuantStep = quantStep;
									}
								}
							}
						}
					}

					if (bandWSum > kEngineNumFloor)
						activeBandBits |= (1u << static_cast<unsigned>(b));
					cellWeightSumAll += bandWSum;
					cellResEnergy += C[0][0];
				}

				// Propagate provable M-band spatial blur abstention to L-band so blurred refs never smudge coarse edges.
				if (cellUsedSingleRefA2)
				{
					++res.singleRefA2Cells;
					if (standIns != nullptr)
						standIns->Engage(StandInKind::SingleRefA1ToA2Fallback);
				}
				if (cellHadSingular)
					++res.singularCells;

				// Layer 2/3 grain-leak transfer budget (refs/111 s7.3 & TdGuardPort::kMinVarianceRetention = 0.98^2):
				// Skipped when realTimeLmOnly == true because W_H == 0 preserves 100% of fine-band grain algebraically.
				const bool minorSplitLeak = splitActive && (cellOwnGrainVar > cellRetainedGrainVar);
				const bool rawUnsplitGrain = !splitActive;
				if (!lmOnlyThisFrame && cfg_.estimator != VarianceEstimator::A2_RoundingCells &&
				    cellRetainedGrainVar > kEngineNumFloor && (minorSplitLeak || rawUnsplitGrain))
				{
					double alphaLeak = 1.0;
					if (minorSplitLeak)
					{
						const double sigmaLeak = std::sqrt(cellRetainedGrainVar);
						const double sigmaOwn = std::sqrt(cellOwnGrainVar);
						const double sigmaTotal = sigmaOwn + sigmaLeak;
						alphaLeak = (sigmaTotal > kEngineNumFloor) ? (sigmaLeak / sigmaTotal) : 0.0;
					}
					// Pass 4 (Fix 2 / Owner P10g quantization-floor + C^1 continuity):
					// Ignore sub-quantization noise floor (<= 2 * baseQuantVar, 0-dB SNR vs quantization noise)
					// and ramp grain-leak budget smoothly from 0 at 2*baseQuantVar to 1 at 4*baseQuantVar (+3 dB SNR).
					const double totalGrainVar = splitActive
						? (cellOwnGrainVar + cellRetainedGrainVar)
						: cellRetainedGrainVar;
					const double grainPresence = SmoothstepC1(2.0 * baseQuantVar, 4.0 * baseQuantVar, totalGrainVar);
					alphaLeak *= grainPresence;
					if (alphaLeak > kEngineNumFloor)
					{
						const double bandOrigin[3] = { gains.originLow, gains.originMid, gains.originFine };
						double remGrainBudget = (1.0 - std::sqrt(TdGuardPort::kMinVarianceRetention)) / std::sqrt(2.0);
						activeBandBits = 0u;
						cellWeightSumAll = 0.0;
						for (int b = 0; b < 3; ++b)
						{
							double bandWSum = 0.0;
							for (int k = 0; k < K; ++k)
								bandWSum += cellW[b][k][cIdx];
							const double bandLossPerUnitW = alphaLeak * bandOrigin[b];
							if (bandLossPerUnitW > kEngineNumFloor && bandWSum > kEngineNumFloor)
							{
								const double maxBandW = remGrainBudget / bandLossPerUnitW;
								if (bandWSum >= maxBandW)
								{
									const double scale = (maxBandW > 0.0) ? (maxBandW / bandWSum) : 0.0;
									for (int k = 0; k < K; ++k)
										cellW[b][k][cIdx] *= scale;
									bandWSum = (maxBandW > 0.0) ? maxBandW : 0.0;
									remGrainBudget = 0.0;
								}
								else
								{
									remGrainBudget = (std::max)(0.0, remGrainBudget - bandLossPerUnitW * bandWSum);
								}
							}
							if (bandWSum > kEngineNumFloor)
								activeBandBits |= (1u << static_cast<unsigned>(b));
							cellWeightSumAll += bandWSum;
						}
					}
				}

				// SOTA-7 + H1 (U7 gradual fadeKeep): taper BOTH recurrent Carry AND anchored carry (k == anchoredCarryRefIdx)
				// strictly AFTER enableRegionDeband & grain-budget scaling so no normalizer can ever cancel fadeKeep!
				if (effFadeKeep < 1.0)
				{
					activeBandBits = 0u;
					cellWeightSumAll = 0.0;
					for (int b = 0; b < 3; ++b)
					{
						double bandWSum = 0.0;
						for (int k = 0; k < K; ++k)
						{
							if (refs[k].role == RefRole::Carry || k == anchoredCarryRefIdx)
								cellW[b][k][cIdx] *= effFadeKeep;
							bandWSum += cellW[b][k][cIdx];
						}
						if (bandWSum > kEngineNumFloor)
							activeBandBits |= (1u << static_cast<unsigned>(b));
						cellWeightSumAll += bandWSum;
					}
				}

				// Sum ALL active references (including k=2 carry) for mid-band trail confidence (MEDIUM-3)
				// and final L-band weight sum for Stage A4-1 td_region_deband guidance publication.
				double lowWeightSum = 0.0;
				double midWeightSum = 0.0;
				for (int k = 0; k < K; ++k)
				{
					lowWeightSum += cellW[0][k][cIdx];
					midWeightSum += cellW[1][k][cIdx];
				}

				double stabilityOut = RampMath::Clamp01(cellWeightSumAll / 3.0);
				if (cfg_.enableRegionDeband && cellDebandAddedShare > kEngineNumFloor && lowWeightSum > kEngineNumFloor)
				{
					const double debandApplied = RampMath::Clamp01(cellDebandAddedShare * lowWeightSum);
					if (debandApplied > kEngineNumFloor)
					{
						cellDebandBoundL[cIdx] = debandApplied * 0.5 * cellDebandQuantStep;
						if (debandApplied > stabilityOut)
							stabilityOut = debandApplied;
						activeBandBits |= kTdMapsBandMaskRegionDebandBit;
					}
				}

				// Populate U19 TdMapsView::Block (all 12 named fields).
				TdMapsView::Block& mBlock = res.tdMaps[cIdx];
				mBlock.f[TdMapsView::kValidity] = (activeBandBits != 0u) ? 1.0f : 0.0f;
				mBlock.f[TdMapsView::kTrailConfidence0] = static_cast<float>(RampMath::Clamp01(cellWeightSumAll / 3.0));
				mBlock.f[TdMapsView::kTrailConfidence1] = static_cast<float>(RampMath::Clamp01(midWeightSum));
				mBlock.f[TdMapsView::kResidual] = static_cast<float>(cellResEnergy / 3.0);
				mBlock.f[TdMapsView::kRealDetail] = static_cast<float>(spatialDetailRms);
				mBlock.f[TdMapsView::kStability] = static_cast<float>(stabilityOut);
				mBlock.f[TdMapsView::kOwnGrain] = static_cast<float>(std::sqrt((std::max)(0.0, cellRetainedGrainVar)));
				mBlock.f[TdMapsView::kCodingNoise] = static_cast<float>(std::sqrt((std::max)(0.0, a2Stats.totalVar * cellStepScaleSq)));
				mBlock.f[TdMapsView::kLightGain] = 1.0f;
				mBlock.f[TdMapsView::kLightOffset] = 0.0f;
				mBlock.f[TdMapsView::kDrift] = cellDriftPx[cIdx];
				mBlock.f[TdMapsView::kBandMask] = static_cast<float>(activeBandBits);
			}
		}

		if (res.faceMaskedCells > 0 && standIns != nullptr)
			standIns->Engage(StandInKind::FaceNonRigidMask);

		// Plan 6.6 / CHR-HIGH-3: Export final post-gate luma cell weights & explicit RefRoles for chroma reuse_luma.
		// Always size all kMaxBlendRefs slots to numCells (zeros for k >= K) so callers indexing 0..kMaxBlendRefs-1 stay safe.
		res.lumaActiveRefCount = K;
		for (int k = 0; k < kMaxBlendRefs; ++k)
		{
			if (k < K)
			{
				res.lumaRefRoles[k] = refs[static_cast<size_t>(k)].role;
				for (int b = 0; b < 3; ++b)
				{
					res.lumaCellWeights[b][k] = cellW[b][k];
					res.lumaCellDiagC[b][k] = cellDiagC[b][k];
				}
			}
			else
			{
				res.lumaRefRoles[k] = RefRole::PrevPeak;
				for (int b = 0; b < 3; ++b)
				{
					res.lumaCellWeights[b][k].assign(numCells, 0.0);
					res.lumaCellDiagC[b][k].assign(numCells, 0.0);
				}
			}
		}

		// Per-pixel spatial-only interpolation (ZERO bleed across vetoed cell boundaries — HIGH-5),
		// toggleable 3-sigma per-corner Huber taper (cfg_.enablePerCornerHuber), and honest statistical limit (TD-U3 / D3).
		// TD-U3 (H-1): 8x8 DCT STRICT/CELL POCS runs ONLY when BOTH transformIdentified8x8 AND a real encoder prediction
		// `codecModelPb` are present (warped-peak substitute refs[0].clean is removed; absent P_B falls back visibly
		// to the statistical per-band + joint cross-band limit).
		// Pass 5 (Lever 2): Precompute per-band total-weight activity mask so SpatialBilinearHuberWeightRenorm
		// excludes ONLY genuinely inactive/vetoed neighbor cells (sum_k w_k == 0), keeping simplex-corner
		// transitions strictly convex (sum_k wEff_k <= 1.0) and hard-0 veto barriers intact.
		std::vector<uint8_t> cellBandActive[3];
		for (int b = 0; b < 3; ++b)
		{
			cellBandActive[b].assign(numCells, 0u);
			for (size_t ci = 0; ci < numCells; ++ci)
			{
				double sumW = 0.0;
				for (int k = 0; k < K; ++k)
					sumW += cellW[b][k][ci];
				if (sumW > 0.0)
					cellBandActive[b][ci] = 1u;
			}
		}

		TdV2Plane deltaPlane(w, h, 0.0);
		const int bxStart = ((active.x0 + 7) / 8) * 8;
		const int byStart = ((active.y0 + 7) / 8) * 8;
		const int bxEnd = (active.x1 / 8) * 8;
		const int byEnd = (active.y1 / 8) * 8;
		const double effKappa = ClampPixelBoundKappa(cfg_.pixelBoundKappa);
		const bool hasValidCodecModelPb = (in.codecModelPb != nullptr && !in.codecModelPb->Empty() &&
		                                   in.codecModelPb->w == w && in.codecModelPb->h == h);
		const bool canRun8x8Pocs = in.transformIdentified8x8 && hasValidCodecModelPb && effStepDelta > 0.0 &&
		                           (bxStart < bxEnd) && (byStart < byEnd);
		if (in.transformIdentified8x8 && !hasValidCodecModelPb)
		{
			if (standIns != nullptr)
			{
				standIns->Engage(StandInKind::CodecModelPbStandIn,
					in.codecModelPb == nullptr
						? "CodecModel Field B P_B absent; falling back to statistical limit (no warped-peak substitute)"
						: "codecModelPb dimension mismatch; falling back to statistical limit (no warped-peak substitute)");
			}
			res.codecModelPbStandInCells = numCells;
		}

		std::vector<int> edgePlaneNonFiniteCell(numCells, 0);
		for (int y = active.y0; y < active.y1; ++y)
		{
			const int cy = (std::min)(res.cellsH - 1, y / cellPx);
			for (int x = active.x0; x < active.x1; ++x)
			{
				const int cx = (std::min)(res.cellsW - 1, x / cellPx);
				const size_t cIdx = static_cast<size_t>(cy) * res.cellsW + cx;
				const size_t pIdx = static_cast<size_t>(y) * w + x;

				// Pass-1 face / non-rigid mask & PROD-9.1 non-finite cell isolation: exact delta == 0.0.
				if (isFaceMaskedCell(cIdx) || nonFiniteCellFlag[cIdx] != 0u)
				{
					deltaPlane.at(x, y) = 0.0;
					continue;
				}

				// Stage A4-1 (H3 & M2): Pre-evaluate per-pixel edge confidence once per pixel (not 3*K times).
				// Non-finite edgeMapPlane fails closed per-pixel (matching GPU Pass 3 1:1); non-finite edgeMapCells closes cell.
				double pxEdgeVal = 0.0;
				double pxQuantSigmaVal = 0.0;
				if (cfg_.enableRegionTailoring)
				{
					const double pxStepScale = cellStepScales[cIdx];
					pxQuantSigmaVal = std::sqrt((std::max)(0.0, a2Stats.totalVar * pxStepScale * pxStepScale));
					const double pxNoiseFloor = (std::max)(std::sqrt(regionBaseQuantVar), pxQuantSigmaVal);
					bool derivePxEdge = false;
					if (hasValidEdgeMapPlane)
					{
						const double ev = in.edgeMapPlane->at(x, y);
						if (!std::isfinite(ev))
						{
							edgePlaneNonFiniteCell[cIdx] = 1;
							if (standIns != nullptr)
								standIns->Engage(StandInKind::NonFiniteClosure, "TdV2ReferenceEngine non-finite edgeMapPlane");
							deltaPlane.at(x, y) = 0.0;
							continue;
						}
						pxEdgeVal = RampMath::Clamp01(ev);
					}
					else if (in.edgeMapCells != nullptr && cIdx < in.edgeMapCells->size())
					{
						const double ev = (*in.edgeMapCells)[cIdx];
						if (!std::isfinite(ev))
						{
							nonFiniteCellFlag[cIdx] = 1u;
							if (standIns != nullptr)
								standIns->Engage(StandInKind::NonFiniteClosure, "TdV2ReferenceEngine non-finite edgeMapCells");
							deltaPlane.at(x, y) = 0.0;
							continue;
						}
						if (ev >= 0.0)
							pxEdgeVal = RampMath::Clamp01(ev);
						else
							derivePxEdge = true;
					}
					else
					{
						derivePxEdge = true;
					}
					if (derivePxEdge)
					{
						const int xm = (std::max)(active.x0, x - 1);
						const int xp = (std::min)(active.x1 - 1, x + 1);
						const int ym = (std::max)(active.y0, y - 1);
						const int yp = (std::min)(active.y1 - 1, y + 1);
						const double gxY = 0.5 * (curClean.at(xp, y) - curClean.at(xm, y));
						const double gyY = 0.5 * (curClean.at(x, yp) - curClean.at(x, ym));
						pxEdgeVal = SmoothstepC1(pxNoiseFloor, std::sqrt(kHuberKneeSq) * pxNoiseFloor, std::hypot(gxY, gyY));
					}
				}

				// Pixels outside valid 8x8 DCT POCS (transform unknown, missing real P_B, or non-8-aligned strips)
				// receive the honest statistical per-band + joint cross-band limit (TD-U3 / H-1 / Owner D3).
				const bool inFull8x8Block = canRun8x8Pocs &&
				                            (x >= bxStart) && (x < bxEnd) && (y >= byStart) && (y < byEnd);

				double totalDelta = 0.0;
				double sumBandVar = 0.0;
				for (int b = 0; b < 3; ++b)
				{
					if (lmOnlyThisFrame && b == 2)
						continue;
					const TdV2Plane& curBandPlane = bandPlaneOf(curBands, b);
					const double curV = curBandPlane.at(x, y);

					// SOTA #5 / Pass 3C Layer 3 (H5 + Speedup #5):
					// - Legacy SOTA #5 (enableNeighborhoodSoftClamp): 3-sigma C^1 soft clamp around 3x3 mean on all refs (b >= 1).
					// - Pass 3C Layer 3 (enableDpbDetailBankV2 && enableDpbNeighborhoodEnvelopeClamp): Salvi TAA 3x3 min/max +
					//   3-sigma variance envelope strictly on CARRIED contributions (k == anchoredCarryRefIdx, NEVER clamping
					//   local prevPeak/nextPeak!), gated on own carried weight > 0 and scaled by effKappa!
					double nbrMean = curV;
					double nbrSigma = 0.0;
					double nbrMin = curV;
					double nbrMax = curV;
					const bool applyDpbEnvelope = cfg_.enableDpbDetailBankV2 && cfg_.enableDpbNeighborhoodEnvelopeClamp &&
						(b >= 1) && (anchoredCarryRefIdx >= 0) && (cellW[b][anchoredCarryRefIdx][cIdx] > 0.0);
					const bool applyLegacyNbrClamp = cfg_.enableNeighborhoodSoftClamp && (b >= 1);
					const bool needNbrStats = applyDpbEnvelope || applyLegacyNbrClamp;
					if (needNbrStats)
					{
						double sumS = 0.0;
						double sumSq = 0.0;
						nbrMin = curV;
						nbrMax = curV;
						const int xMaxA = active.x1 - 1;
						const int yMaxA = active.y1 - 1;
						for (int dy = -1; dy <= 1; ++dy)
						{
							const int sy = (std::max)(active.y0, (std::min)(yMaxA, y + dy));
							for (int dx = -1; dx <= 1; ++dx)
							{
								const int sx = (std::max)(active.x0, (std::min)(xMaxA, x + dx));
								const double vS = curBandPlane.at(sx, sy);
								if (vS < nbrMin) nbrMin = vS;
								if (vS > nbrMax) nbrMax = vS;
								const double s = vS - curV;
								sumS += s;
								sumSq += s * s;
							}
						}
						const double meanS = sumS / 9.0;
						nbrMean = curV + meanS;
						nbrSigma = std::sqrt((std::max)(0.0, (sumSq / 9.0) - meanS * meanS));
					}
					const double qFloorBand = applyDpbEnvelope
						? (effKappa * std::sqrt((std::max)(baseQuantVar * bandTransfer[b], (std::max)(0.0, cellOwnErrU[b][cIdx]))))
						: 0.0;

					double bandDelta = 0.0;
					for (int k = 0; k < K; ++k)
					{
						if (refs[k].validPx[pIdx] == 0u)
							continue;
						// Hard veto boundary guard (HIGH-5): if the pixel's own cell has weight 0
						// (Overlay, DynamicTexture, focusChange, faceMask, exact copy, or invalid motion),
						// force weight strictly 0.0 so adjacent active cells NEVER bleed across the boundary!
						if (cellW[b][k][cIdx] <= 0.0)
							continue;

						// Spatial-only interpolation (ZERO temporal weight ramps):
						// - Optional SOTA #4 clean-luma-guided edge-aware bilinear (cfg_.enableEdgeAwareWeightUpsample)
						// - Default spatial bilinear with optional per-corner 3-sigma Huber taper (cfg_.enablePerCornerHuber).
						double refV = bandPlaneOf(refs[k].bands, b).at(x, y);
						if (applyDpbEnvelope && k == anchoredCarryRefIdx)
							refV = ClampToSalvi3x3Envelope(refV, nbrMin, nbrMax, nbrMean, nbrSigma, qFloorBand);
						else if (applyLegacyNbrClamp)
							refV = SoftClampToNeighborhood3Sigma(refV, nbrMean, nbrSigma);
						const double diff = curV - refV;
						double wEff = 0.0;
						if (cfg_.enableRegionTailoring)
						{
							wEff = SpatialEdgeAwareBilinearWeight(
								cellW[b][k].data(), cellDiagC[b][k].data(),
								cellMeanCleanY.data(), cellStdCleanY.data(),
								res.cellsW, res.cellsH,
								static_cast<double>(x), static_cast<double>(y), cellPx,
								cx, cy, diff, curClean.at(x, y), pxEdgeVal, pxQuantSigmaVal, cfg_.enablePerCornerHuber, depthScale);
						}
						else if (cfg_.enableEdgeAwareWeightUpsample)
						{
							const double pxStepScale = cellStepScales[cIdx];
							const double pxQuantSigma = std::sqrt((std::max)(baseQuantVar, (std::max)(0.0, a2Stats.totalVar * pxStepScale * pxStepScale)));
							wEff = SpatialGuidedBilinearWeight(
								cellW[b][k].data(), cellDiagC[b][k].data(),
								cellMeanCleanY.data(), cellStdCleanY.data(),
								res.cellsW, res.cellsH,
								static_cast<double>(x), static_cast<double>(y), cellPx,
								diff, curClean.at(x, y), pxQuantSigma, cfg_.enablePerCornerHuber);
						}
						else if (cfg_.enablePerCornerHuber && cfg_.enableActiveCornerHuberRenorm)
						{
							wEff = SpatialBilinearHuberWeightRenorm(
								cellW[b][k].data(), cellDiagC[b][k].data(), cellBandActive[b].data(),
								res.cellsW, res.cellsH,
								static_cast<double>(x), static_cast<double>(y), cellPx, diff);
						}
						else if (cfg_.enablePerCornerHuber)
						{
							wEff = SpatialBilinearHuberWeight(
								cellW[b][k].data(), cellDiagC[b][k].data(),
								res.cellsW, res.cellsH,
								static_cast<double>(x), static_cast<double>(y), cellPx, diff);
						}
						else
						{
							wEff = SpatialBilinearWeight(
								cellW[b][k].data(), res.cellsW, res.cellsH,
								static_cast<double>(x), static_cast<double>(y), cellPx);
						}
						if (wEff <= 0.0)
							continue;
						bandDelta -= wEff * diff;
					}
					// TD-U3 (H-1 / Owner D3) + Stage A4-1 L-band region deband bound:
					// |Delta_j(p)| <= kappa * sqrt(U_j(block)), lifted cleanly up to debandApplied * 0.5 * quantStep on L-band.
					if (!inFull8x8Block)
					{
						double bandVar = cellOwnErrU[b][cIdx];
						if (cfg_.enableRegionDeband && b == 0 && cellDebandBoundL[cIdx] > 0.0)
						{
							const double debVar = (cellDebandBoundL[cIdx] / effKappa) * (cellDebandBoundL[cIdx] / effKappa);
							if (debVar > bandVar)
								bandVar = debVar;
						}
						sumBandVar += bandVar;
						if (std::fabs(bandDelta) > 0.0)
							bandDelta = ApplyTransformUnknownBound(bandDelta, bandVar, standIns, effKappa);
					}
					totalDelta += bandDelta;
				}
				// TD-U3 (H-1): Joint cross-band limit |sum_j Delta_j(p)| <= kappa * sqrt(sum_j U_j(block)).
				if (!inFull8x8Block && cfg_.enableJointCrossBandBound && std::fabs(totalDelta) > 0.0)
					totalDelta = ApplyJointCrossBandBound(totalDelta, sumBandVar, standIns, effKappa);
				deltaPlane.at(x, y) = totalDelta;
			}
		}

		// Identified 8x8 DCT transform-domain STRICT/CELL projection strictly on the coded residual r = X - P_B (HIGH-6 & TD-U3),
		// ONLY when a real encoder prediction `codecModelPb` is supplied (never warped-peak substitute).
		if (canRun8x8Pocs)
		{
			const double peakCode = PeakCodeForBits(cfg_.sourceBits);
			const TdV2Plane& predClean = *in.codecModelPb;

			const int iters = (std::max)(1, (std::min)(2, cfg_.cellProjIterations));
			for (int it = 0; it < iters; ++it)
			{
				// Set 1: Transform-domain quantization-cell projection on residual r = X - P_B.
				for (int by = byStart; by < byEnd; by += 8)
				{
					for (int bx = bxStart; bx < bxEnd; bx += 8)
					{
						// Skip untouched / vetoed zero-delta 8x8 blocks so FP64 DCT round-trip stays bit-exact.
						bool anyNonZeroDelta = false;
						for (int j = 0; j < 8 && !anyNonZeroDelta; ++j)
							for (int i = 0; i < 8; ++i)
								if (deltaPlane.at(bx + i, by + j) != 0.0) { anyNonZeroDelta = true; break; }
						if (!anyNonZeroDelta)
							continue;

						double sentRes[64] = {}, blendRes[64] = {}, projRes[64] = {};
						bool blockNonFinite = false;
						for (int j = 0; j < 8; ++j)
						{
							for (int i = 0; i < 8; ++i)
							{
								const double cVal = curClean.at(bx + i, by + j);
								const double pVal = predClean.at(bx + i, by + j);
								if (!std::isfinite(pVal))
								{
									blockNonFinite = true;
									break;
								}
								sentRes[j * 8 + i] = cVal - pVal;
								blendRes[j * 8 + i] = (cVal + deltaPlane.at(bx + i, by + j)) - pVal;
							}
							if (blockNonFinite)
								break;
						}
						const int bcy = (std::min)(res.cellsH - 1, by / cellPx);
						const int bcx = (std::min)(res.cellsW - 1, bx / cellPx);
						const size_t bCellIdx = static_cast<size_t>(bcy) * res.cellsW + bcx;
						const double blockStepScale = cellStepScales[bCellIdx];
						if (blockNonFinite || !(blockStepScale > 0.0))
						{
							nonFiniteCellFlag[bCellIdx] = 1u;
							if (standIns != nullptr)
								standIns->Engage(StandInKind::NonFiniteClosure,
									blockNonFinite ? "TdV2ReferenceEngine non-finite codecModelPb" : "TdV2ReferenceEngine invalid cellStepScale");
							for (int j = 0; j < 8; ++j)
								for (int i = 0; i < 8; ++i)
									deltaPlane.at(bx + i, by + j) = 0.0;
							continue;
						}
						ProjectResidual8x8Dct(sentRes, blendRes, effStepDelta * blockStepScale, effPhi, cfg_.residualMode, projRes);
						for (int j = 0; j < 8; ++j)
						{
							for (int i = 0; i < 8; ++i)
							{
								const double cVal = curClean.at(bx + i, by + j);
								const double pVal = predClean.at(bx + i, by + j);
								deltaPlane.at(bx + i, by + j) = (pVal + projRes[j * 8 + i]) - cVal;
							}
						}
					}
				}

				// Set 2: Pixel-domain valid code-range projection [0, peakCode] (makes 2nd POCS iteration genuine).
				// Untouched zero-delta pixels stay untouched.
				if (peakCode > 0.0)
				{
					for (int by = byStart; by < byEnd; by += 8)
					{
						for (int bx = bxStart; bx < bxEnd; bx += 8)
						{
							for (int j = 0; j < 8; ++j)
							{
								for (int i = 0; i < 8; ++i)
								{
									const double dVal = deltaPlane.at(bx + i, by + j);
									if (dVal == 0.0)
										continue;
									const double cVal = curClean.at(bx + i, by + j);
									const double clamped = (std::max)(0.0, (std::min)(peakCode, cVal + dVal));
									deltaPlane.at(bx + i, by + j) = clamped - cVal;
								}
							}
						}
					}
				}
			}
		}

		// Enforce exact 0.0 delta on every pixel inside Pass-1 face-masked or non-finite poisoned cells
		// even if an 8x8 DCT block straddled a non-8-aligned cell.
		bool anyNonFiniteCellFlag = false;
		for (uint8_t nf : nonFiniteCellFlag)
			if (nf != 0u) { anyNonFiniteCellFlag = true; break; }
		if (res.faceMaskedCells > 0 || anyNonFiniteCellFlag)
		{
			for (int y = active.y0; y < active.y1; ++y)
			{
				const int cy = (std::min)(res.cellsH - 1, y / cellPx);
				for (int x = active.x0; x < active.x1; ++x)
				{
					const int cx = (std::min)(res.cellsW - 1, x / cellPx);
					const size_t ci = static_cast<size_t>(cy) * res.cellsW + cx;
					if (isFaceMaskedCell(ci) || nonFiniteCellFlag[ci] != 0u)
						deltaPlane.at(x, y) = 0.0;
				}
			}
		}

		// Build candidate recomposed output (clean + delta) + ownGrain strictly inside ActiveRect.
		// When d == 0.0, keep candOut bit-identical to in.receivedY (zero FP rounding drift).
		TdV2Plane candClean = curClean;
		TdV2Plane candOut = in.receivedY;
		for (int y = active.y0; y < active.y1; ++y)
		{
			for (int x = active.x0; x < active.x1; ++x)
			{
				const double d = deltaPlane.at(x, y);
				if (d != 0.0)
				{
					candClean.at(x, y) = curClean.at(x, y) + d;
					// Exact grain preservation: ownGrain = receivedY - curClean is NEVER modified or averaged!
					candOut.at(x, y) = candClean.at(x, y) + ownGrain.at(x, y);
				}
			}
		}

		// Layer 4: Shared Output Grain Guard (TdGuardPort stand-in for W4c GrainSplit::Guard).
		// - Pass 4 (Workstream 4 / Owner Option 4): When realTimeLmOnly == true, H-band is untouched so Layer 4 is skipped.
		// - When skipFineBandInBokeh == true, full-bokeh cells (bokehFocusConf <= floor) have W_H == 0 and skip Layer 4 add-back.
		// - When splitActive == true: guards any cell where ownGrain or retainedGrainVar is present.
		// - When !splitActive (H2-luma fix): ALWAYS evaluates TdGuardPort with target = inFineE (never skips when
		//   ownGrain == 0 && retainedGrainVar == 0).
		// - Face-masked cells stay bit-exact untouched (`candOut == in.receivedY`, `delta == 0`).
		// Adds missing fine variance strictly to `candOut` ONLY — NEVER touching `candClean` / `carryClean_`
		// so own grain NEVER enters frame t+1's recurrent carry as foreign grain (BLOCKER-2)!
		if (!lmOnlyThisFrame)
		{
		const ThreeBandPlanes inFullBands = DecomposeActiveBands(in.receivedY, active, nullptr, false, effTopSigma);
		const ThreeBandPlanes outFullBands = DecomposeActiveBands(candOut, active, nullptr, false, effTopSigma);
		const ThreeBandPlanes ownGrainBands = splitActive
			? DecomposeActiveBands(ownGrain, active, nullptr, false, effTopSigma)
			: ThreeBandPlanes{};

		std::vector<double> cellAddBackFrac(numCells, 0.0);
		std::vector<uint8_t> guardNonFiniteSource(numCells, 0u); // P-TD C7: cells whose f came from non-finite statistics
		for (int cy = 0; cy < res.cellsH; ++cy)
		{
			const int y0 = (std::max)(active.y0, cy * cellPx);
			const int y1 = (std::min)(active.y1, (cy + 1) * cellPx);
			if (y1 <= y0) continue;
			for (int cx = 0; cx < res.cellsW; ++cx)
			{
				const int x0 = (std::max)(active.x0, cx * cellPx);
				const int x1 = (std::min)(active.x1, (cx + 1) * cellPx);
				if (x1 <= x0) continue;

				const size_t cIdx = static_cast<size_t>(cy) * res.cellsW + cx;
				if (isFaceMaskedCell(cIdx) || nonFiniteCellFlag[cIdx] != 0u)
					continue;
				if (BokehFineRuleActive(cfg_) && cellBokehFocusConf[cIdx] <= kEngineNumFloor)
					continue;

				double ownGrainEnergy = 0.0;
				double ownGrainFineE = 0.0;
				double inFineE = 0.0, outFineE = 0.0;
				double inOutFineE = 0.0; // P-TD C6: sum(inH * outH), the add-back operand covariance C
				double inCovOwn = 0.0, outCovOwn = 0.0;
				double covGd = 0.0, varD = 0.0;
				size_t cnt = 0;
				for (int y = y0; y < y1; ++y)
				{
					for (int x = x0; x < x1; ++x)
					{
						const double og = ownGrain.at(x, y);
						const double dv = deltaPlane.at(x, y);
						const double inf = inFullBands.H.at(x, y);
						const double outf = outFullBands.H.at(x, y);
						ownGrainEnergy += og * og;
						if (splitActive)
						{
							const double ogf = ownGrainBands.H.at(x, y);
							ownGrainFineE += ogf * ogf;
							inCovOwn += inf * ogf;
							outCovOwn += outf * ogf;
							covGd += og * dv;
							varD += dv * dv;
						}
						inFineE += inf * inf;
						outFineE += outf * outf;
						inOutFineE += inf * outf;
						++cnt;
					}
				}
				if (cnt == 0) continue;
				const double invC = 1.0 / static_cast<double>(cnt);

				// Pass 5 (Lever 3): Temporal-coherent ownGrain overshoot de-duplication.
				// Genuine random or leaked film grain has E[ownGrain * delta] <= 0 (so projScale == 0.0 bit-exact!).
				// Only when single-frame GrainSplit over-stripped temporally-coherent valley detail into ownGrain
				// (covGD > 0 and correlation exceeds 3-sigma rMin = min(0.5, 3/sqrt(N_eff_H))) do we subtract the
				// statistically proven redundant positive projection along delta (never touching candClean/carryClean).
				double projScale = 0.0;
				if (splitActive && covGd > 0.0 && varD > kEngineNumFloor)
				{
					const double meanVarG = ownGrainEnergy * invC;
					const double meanVarD = varD * invC;
					const double meanCovGd = covGd * invC;
					if (meanVarG > 2.0 * baseQuantVar && meanVarD > kEngineNumFloor)
					{
						const double nEffH = EffectiveSamplesForBand(2, static_cast<double>(cnt), effTopSigma);
						const double rMin = (std::min)(0.5, std::sqrt(kHuberKneeSq) / std::sqrt(nEffH));
						const double corr = meanCovGd / std::sqrt(meanVarG * meanVarD);
						const double cohGate = SmoothstepC1(rMin, 2.0 * rMin, corr);
						projScale = (cohGate > 0.0) ? (RampMath::Clamp01(meanCovGd / meanVarD) * cohGate) : 0.0;
						if (projScale > kEngineNumFloor)
						{
							for (int y = y0; y < y1; ++y)
								for (int x = x0; x < x1; ++x)
									candOut.at(x, y) -= projScale * deltaPlane.at(x, y);
						}
					}
				}

				if (splitActive && ownGrainEnergy * invC <= kEngineNumFloor && cellRetainedGrain[cIdx] <= kEngineNumFloor)
					continue;

				const double leakedGrainFineE = cellRetainedGrain[cIdx] * gains.fine;
				const double ownGrainFineMean = ownGrainFineE * invC;
				double targetGrainFineE = inFineE * invC;
				if (splitActive)
				{
					// ownGrain and leaked own grain inside curClean are 100% positively correlated fractions
					// of the same grain field G, so their fine-band std-devs add linearly (not in quadrature).
					const double targetStd = std::sqrt(ownGrainFineMean) + std::sqrt(leakedGrainFineE);
					targetGrainFineE = (std::min)(inFineE * invC, targetStd * targetStd);
				}

				// Texture-immune own-grain fine-band covariance check when leaked grain is reported:
				// fine scene texture cancels out of Cov(out_H, ownGrain_H) / Cov(in_H, ownGrain_H),
				// preventing textured cells from hiding lost leaked grain from TdGuardPort.
				// Convexity lower bound: when Lever-3 did not subtract from ownGrain (projScale == 0),
				// ownGrain is verbatim in candOut and convex clean weights (1 - W >= 0) cannot cancel it,
				// so true output own-grain fine energy is mathematically >= ownGrainFineMean (eliminates
				// finite-sample texture-vs-grain inner-product noise when restored delta_H is large).
				double effOutFineE = outFineE * invC;
				if (splitActive && ownGrainFineMean > kEngineNumFloor && cellRetainedGrain[cIdx] > kEngineNumFloor &&
				    inCovOwn > kEngineNumFloor)
				{
					const double covRatio = outCovOwn > 0.0 ? (outCovOwn / inCovOwn) : 0.0;
					double covImpliedOutE = targetGrainFineE * covRatio * covRatio;
					if (projScale <= kEngineNumFloor && covImpliedOutE < ownGrainFineMean)
						covImpliedOutE = ownGrainFineMean;
					if (covImpliedOutE < effOutFineE)
						effOutFineE = covImpliedOutE;
				}

				// P-TD C6: quadrature add-back law on the operand moments (Vi, Vo, C) with the guard target and measured energy.
				const auto gDec = TdGuardPort::EvaluateQuadrature(
					inFineE * invC, outFineE * invC, inOutFineE * invC, targetGrainFineE, effOutFineE, standIns);
				if (gDec.unreachable)
					++res.guardUnreachableCells;
				if (gDec.violated && gDec.addBackFraction > 0.0)
				{
					++res.guardViolationCells;
					cellAddBackFrac[cIdx] = gDec.addBackFraction;
					guardNonFiniteSource[cIdx] = gDec.nonFinite ? 1u : 0u;
					if (!cfg_.enableSmoothLayer4Guard)
					{
						for (int y = y0; y < y1; ++y)
						{
							for (int x = x0; x < x1; ++x)
							{
								const double addBack = gDec.addBackFraction * (inFullBands.H.at(x, y) - outFullBands.H.at(x, y));
								candOut.at(x, y) += addBack;
								// BLOCKER-2 invariant: candClean is NOT modified here, keeping carryClean_ 100% grain-free!
							}
						}
					}
				}
			}
		}

		// Fable L-3: Spatially bilinearly interpolated Layer-4 grain-guard add-back (removes 16-px block seams
		// while keeping Pass-1 face-masked cells strictly untouched and candClean 100% grain-free).
		if (cfg_.enableSmoothLayer4Guard && res.guardViolationCells > 0)
		{
			const std::vector<double> cellAddBackDil = DilateCellFractions3x3(cellAddBackFrac, guardNonFiniteSource, res.cellsW, res.cellsH);
			std::vector<uint16_t> overlayRefCount(numCells, 0u);
			std::vector<uint16_t> motionRefCount(numCells, 0u);
			for (const auto& rs : refSpecs)
			{
				if (rs.motion == nullptr) continue;
				for (size_t ci = 0; ci < numCells && ci < rs.motion->cls.size(); ++ci)
				{
					++motionRefCount[ci];
					if (rs.motion->cls[ci] == RegionMotionClass::Overlay)
						++overlayRefCount[ci];
				}
			}
			std::vector<uint8_t> overlayCellFlag(numCells, 0u);
			for (size_t ci = 0; ci < numCells; ++ci)
				if (motionRefCount[ci] > 0u && overlayRefCount[ci] == motionRefCount[ci])
					overlayCellFlag[ci] = 1u;
			for (int y = active.y0; y < active.y1; ++y)
			{
				const int cy = (std::min)(res.cellsH - 1, y / cellPx);
				for (int x = active.x0; x < active.x1; ++x)
				{
					const int cx = (std::min)(res.cellsW - 1, x / cellPx);
					const size_t cIdx = static_cast<size_t>(cy) * res.cellsW + cx;
					if (isFaceMaskedCell(cIdx) || nonFiniteCellFlag[cIdx] != 0u || overlayCellFlag[cIdx] != 0u ||
					    (cfg_.enableFocusMapBokehGate && cellBokehFocusConf[cIdx] <= kEngineNumFloor))
						continue;
					const double frac = SpatialBilinearWeight(
						cellAddBackDil.data(), res.cellsW, res.cellsH,
						static_cast<double>(x), static_cast<double>(y), cellPx);
					if (frac > 0.0)
						candOut.at(x, y) += frac * (inFullBands.H.at(x, y) - outFullBands.H.at(x, y));
				}
			}
		}
		} // end if (!lmOnlyThisFrame)

		// Tally harmonized unique-cell non-finite counter.
		for (size_t ci = 0; ci < numCells; ++ci)
			if (nonFiniteCellFlag[ci] != 0u || edgePlaneNonFiniteCell[ci] != 0) ++res.nonFiniteCells;

		// Update legacy recurrent carry-forward buffer strictly with the grain-free estimate `candClean`.
		// M1 (s3.5): Do NOT overwrite carryClean_ on 3:2 pulldown repeat frames!
		if (!in.isPulldownRepeat && !carryWritesAllowed)
		{
			noteNoSplitCarrySkip();
		}
		else if (!in.isPulldownRepeat)
		{
			if (effFadeKeep < 1.0)
			{
				carryClean_ = TdV2Plane(w, h, 0.0);
				const double invKeep = 1.0 - effFadeKeep;
				for (size_t i = 0; i < candClean.v.size(); ++i)
					carryClean_.v[i] = effFadeKeep * candClean.v[i] + invKeep * curClean.v[i];
			}
			else
			{
				carryClean_ = candClean;
			}
			hasCarry_ = true;
		}

		// TD-U5 (H-4 / Owner D2) + Pass 3C Progressive Multi-Keyframe Grain-Free Kalman Fusion:
		// Re-anchor / precision-update single-resample Keyframe Detail Bank strictly at confirmed peaks
		// (grain-free candClean only!). Frozen during active fade; untouched on 3:2 pulldown repeats!
		if (in.isConfirmedPeak && !effectiveCut)
		{
			if (isFadeActive)
			{
				// s3.5 Fade: freeze bank updates (never write mid-fade frames into the golden bank!).
				res.fadeFrozenBank = true;
				++fadeFreezeCount_;
			}
			else if (!in.isPulldownRepeat && !carryWritesAllowed)
			{
				// C8: no upstream split -> bank frozen (like the fade freeze); anchor age continues so it expires normally.
				noteNoSplitCarrySkip();
				if (hasAnchor_)
					++anchorAgeFrames_;
			}
			else if (!in.isPulldownRepeat)
			{
				const double maxBankPrec = (baseQuantVar > kEngineNumFloor)
					? (static_cast<double>(maxAnchorAge) / baseQuantVar)
					: 32.0;
				const bool canKalmanFuse = cfg_.enableDpbDetailBankV2 && cfg_.enableDpbKalmanAccum &&
					hasAnchor_ && anchorClean_.w == w && anchorClean_.h == h &&
					anchorPrecisionCells_.size() == numCells &&
					anchoredCarryRefIdx >= 0 && anchoredCarryRefIdx < static_cast<int>(refs.size());
				if (canKalmanFuse)
				{
					const WarpedRef& ancRef = refs[static_cast<size_t>(anchoredCarryRefIdx)];
					TdV2Plane nextAnchor = candClean;
					std::vector<double> nextPrec(numCells, 0.0);
					for (int cy = 0; cy < res.cellsH; ++cy)
					{
						const int y0 = (std::max)(active.y0, cy * cellPx);
						const int y1 = (std::min)(active.y1, (cy + 1) * cellPx);
						for (int cx = 0; cx < res.cellsW; ++cx)
						{
							const int x0 = (std::max)(active.x0, cx * cellPx);
							const int x1 = (std::min)(active.x1, (cx + 1) * cellPx);
							const size_t cIdx = static_cast<size_t>(cy) * res.cellsW + cx;
							const double cellTotU = (std::max)(baseQuantVar,
								(std::max)(0.0, cellOwnErrU[0][cIdx]) +
								(std::max)(0.0, cellOwnErrU[1][cIdx]) +
								(std::max)(0.0, cellOwnErrU[2][cIdx]));
							const double pNew = 1.0 / cellTotU;
							const bool barred = (cIdx < nextSpanBarredCells.size() && nextSpanBarredCells[cIdx] != 0u) ||
							                    (cIdx < anchorBarredCells_.size() && anchorBarredCells_[cIdx] != 0u);
							const bool agreed = !barred && !isFaceMaskedCell(cIdx) &&
							                    nonFiniteCellFlag[cIdx] == 0u && edgePlaneNonFiniteCell[cIdx] == 0 &&
							                    !focusCells[cIdx].focusChange && !focusCells[cIdx].explicitFocusChange &&
							                    cellDpbVoterGateArr[cIdx] > 0.5 &&
							                    ancRef.motionGate.gateL[cIdx] > 0.5 &&
							                    anchorPrecisionCells_[cIdx] > 0.0;
							if (agreed && y1 > y0 && x1 > x0)
							{
								const double pOld = anchorPrecisionCells_[cIdx];
								const double pSum = (std::min)(maxBankPrec, pOld + pNew);
								const double alpha = pNew / (pOld + pNew);
								const double oneMinusA = 1.0 - alpha;
								bool anyUpdated = false;
								for (int y = y0; y < y1; ++y)
								{
									for (int x = x0; x < x1; ++x)
									{
										const size_t pIdx = static_cast<size_t>(y) * w + x;
										if (ancRef.validPx[pIdx] == 0u)
											continue;
										const double ancVal = (effTopSigma > 0.0)
											? ancRef.clean.at(x, y)
											: (ancRef.bands.L.at(x, y) + ancRef.bands.M.at(x, y) + ancRef.bands.H.at(x, y));
										if (std::isfinite(ancVal))
										{
											nextAnchor.at(x, y) = oneMinusA * ancVal + alpha * candClean.at(x, y);
											anyUpdated = true;
										}
									}
								}
								nextPrec[cIdx] = anyUpdated ? pSum : pNew;
								if (anyUpdated)
									++res.dpbKalmanUpdatedCells;
							}
							else
							{
								nextPrec[cIdx] = pNew;
							}
						}
					}
					anchorClean_ = std::move(nextAnchor);
					anchorPrecisionCells_ = std::move(nextPrec);
				}
				else
				{
					anchorClean_ = candClean;
					anchorPrecisionCells_.resize(numCells);
					for (size_t cIdx = 0; cIdx < numCells; ++cIdx)
					{
						const double cellTotU = (std::max)(baseQuantVar,
							(std::max)(0.0, cellOwnErrU[0][cIdx]) +
							(std::max)(0.0, cellOwnErrU[1][cIdx]) +
							(std::max)(0.0, cellOwnErrU[2][cIdx]));
						anchorPrecisionCells_[cIdx] = 1.0 / cellTotU;
					}
				}
				hasAnchor_ = true;
				anchorAgeFrames_ = 1;
				anchorHomography_ = AnchorHomographyAtReanchor(in.stepCameraHomography);
				anchorBarredCells_ = std::move(nextSpanBarredCells);
				anchorReseedCells_.assign(numCells, 0u);
			}
		}
		else if (hasAnchor_ && !in.isPulldownRepeat)
		{
			++anchorAgeFrames_;
		}

		hasLastSeq_ = true;
		lastSeq_ = in.seq;
		res.outputClean = candClean;

		// Shadow mode computes maps & stats without modifying output pixels; Mode::On writes outputY.
		if (cfg_.ModifiesPixels())
		{
			res.outputY = candOut;
		}
		return res;
	}

} // namespace TdV2
