// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 CPU Reference — WarpCleanReference, DecomposeThreeBands, ComputeCellMotionGate, spatial Huber/edge-aware weights.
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
		bool useBilinearWarp,
		bool preserveSubBlockCamResidual)
	{
		WarpDiagnostics diag;
		const int w = refClean.w;
		const int h = refClean.h;
		const bool fallbackMatches = (fallbackClean.w == w && fallbackClean.h == h);
		outWarped = fallbackMatches ? fallbackClean : TdV2Plane(w, h, 0.0);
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
					safeRef.at(x, y) = fallbackMatches ? fallbackClean.at(x, y) : 0.0;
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
					// Phase 3 (P3): Preserve sub-block camera parallax/rolling-shutter residual delta_v = v_px - v_cam(cellCenter)
					// whenever ||delta_v||_2 <= tau_mv = sqrt(3/2)*0.25 = 0.306186 px (3-sigma quarter-pel quantization floor).
					double rvx = 0.0, rvy = 0.0;
					if (preserveSubBlockCamResidual && std::isfinite(vx) && std::isfinite(vy))
					{
						const double cxCenter = static_cast<double>(cx * cellPx) + 0.5 * static_cast<double>(cellPx) - 0.5;
						const double cyCenter = static_cast<double>(cy * cellPx) + 0.5 * static_cast<double>(cellPx) - 0.5;
						double chx = 0.0, chy = 0.0;
						if (cameraH->Project(cxCenter, cyCenter, chx, chy))
						{
							const double dvx = vx - (chx - cxCenter);
							const double dvy = vy - (chy - cyCenter);
							constexpr double kTauMvSq = 0.09375; // 1.5 * (0.25)^2
							if (dvx * dvx + dvy * dvy <= kTauMvSq)
							{
								rvx = dvx;
								rvy = dvy;
							}
						}
					}
					sxLocal = (hsx + rvx) - static_cast<double>(ar.x0);
					syLocal = (hsy + rvy) - static_cast<double>(ar.y0);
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
		std::vector<uint8_t> cellHasFb(n, 0u);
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
				if (!std::isfinite(rawFb))
				{
					out.nonFiniteCellMask[i] = 1u;
					++out.nonFiniteCells;
					continue;
				}
				if (rawFb >= 0.0)
				{
					cellHasFb[i] = 1u;
					cellFbErr[i] = rawFb;
					if (enableHardFbOcclusionGate)
					{
						// Pass 4 C1 continuous forward/backward occlusion ramp: 1.0 at <= 0.25 px, exact 0.0 at >= 1.0 px.
						cellFbGate[i] = 1.0 - RampMath::Smoothstep(kStillObjectSpeedPx, kHardFbOcclusionPx, rawFb);
					}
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
					const bool selfHasFb = (cellHasFb[idx] != 0u);
					const bool lockedInterior = selfHasFb && enableHardFbOcclusionGate &&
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
									: ((cellHasFb[nIdx] != 0u && enableHardFbOcclusionGate)
										? SmoothstepC1(kStillObjectSpeedPx, kHardFbOcclusionPx, cellFbErr[nIdx])
										: 0.0);
								const double nShearStr = SmoothstepC1(kStillObjectSpeedPx, kFastObjectCutoffPx, nShear);
								const double emitStr = nShearStr > nFbStr ? nShearStr : nFbStr;
								if (emitStr <= 0.0)
									continue;

								if (!selfHasFb && nFbStr <= 0.0 && selfShear <= kStillObjectSpeedPx)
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
							: ((cellHasFb[nIdx] != 0u && enableHardFbOcclusionGate)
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
		bool enableHuber,
		int sourceBits)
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

		const double scaledStep = kDefaultStepPriorLsb * DepthScale(sourceBits);
		const double baseQuantSigma = std::sqrt((scaledStep * scaledStep) / 12.0);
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
		const int safeOwnCx = (std::max)(0, (std::min)(cellsW - 1, ownCx));
		const int safeOwnCy = (std::max)(0, (std::min)(cellsH - 1, ownCy));
		const size_t iOwn = static_cast<size_t>(safeOwnCy) * cellsW + safeOwnCx;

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

} // namespace TdV2
