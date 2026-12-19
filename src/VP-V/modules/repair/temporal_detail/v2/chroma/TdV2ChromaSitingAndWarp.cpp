// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 CPU Chroma — YCbCrMatrixSpec RGB delta apply, ChromaDetail siting/warp/blur, ReduceToCodedGrid, UpsampleDeltaToDelivered.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Chroma.h>

namespace TdV2
{
	bool YCbCrMatrixSpec::ApplySignedChromaDeltaToRgb(
		double r, double g, double b,
		double dCb, double dCr,
		double& outR, double& outG, double& outB,
		StandInRegistry* standIns) const
	{
		if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b))
		{
			outR = std::isfinite(r) ? r : 0.0;
			outG = std::isfinite(g) ? g : 0.0;
			outB = std::isfinite(b) ? b : 0.0;
			if (standIns != nullptr)
				standIns->Engage(StandInKind::NonFiniteClosure, "ApplySignedChromaDeltaToRgb non-finite input RGB");
			return false;
		}
		if (dCb == 0.0 && dCr == 0.0)
		{
			outR = r;
			outG = g;
			outB = b;
			return true;
		}
		if (!std::isfinite(dCb) || !std::isfinite(dCr) ||
		    !std::isfinite(kr) || !std::isfinite(kb) || !std::isfinite(kg) || !(kg > kEngineNumFloor))
		{
			outR = r;
			outG = g;
			outB = b;
			if (standIns != nullptr)
				standIns->Engage(StandInKind::NonFiniteClosure, "ApplySignedChromaDeltaToRgb invalid delta or matrix");
			return false;
		}
		const double kR = 2.0 * (1.0 - kr);
		const double kB = 2.0 * (1.0 - kb);
		const double dR = kR * dCr;
		const double dB = kB * dCb;
		const double dG = -(kr * kR / kg) * dCr - (kb * kB / kg) * dCb;
		const double nr = r + dR;
		const double ng = g + dG;
		const double nb = b + dB;
		if (!std::isfinite(nr) || !std::isfinite(ng) || !std::isfinite(nb))
		{
			outR = r;
			outG = g;
			outB = b;
			if (standIns != nullptr)
				standIns->Engage(StandInKind::NonFiniteClosure, "ApplySignedChromaDeltaToRgb non-finite output");
			return false;
		}
		outR = nr;
		outG = ng;
		outB = nb;
		return true;
	}

	namespace ChromaDetail
	{
		ActiveRect ToSubsampledActiveRect(
			const ActiveRect& lumaActive,
			int lumaW,
			int lumaH,
			int subX,
			int subY,
			int planeW,
			int planeH)
		{
			const ActiveRect ar = lumaActive.Empty()
				? ActiveRect::Full(lumaW, lumaH)
				: lumaActive.ClampedTo(lumaW, lumaH);
			if (ar.Empty() || subX <= 0 || subY <= 0 || planeW <= 0 || planeH <= 0)
				return {};
			ActiveRect cr;
			cr.x0 = (ar.x0 + subX - 1) / subX;
			cr.y0 = (ar.y0 + subY - 1) / subY;
			cr.x1 = (ar.x1 >= lumaW) ? SubsampledDim(ar.x1, subX) : (ar.x1 / subX);
			cr.y1 = (ar.y1 >= lumaH) ? SubsampledDim(ar.y1, subY) : (ar.y1 / subY);
			return cr.ClampedTo(planeW, planeH);
		}

		double SampleBilinearClampedLocal(const ActiveSubPlaneView& view, double sxLocal, double syLocal)
		{
			const double cx = (std::max)(0.0, (std::min)(static_cast<double>(view.w - 1), sxLocal));
			const double cy = (std::max)(0.0, (std::min)(static_cast<double>(view.h - 1), syLocal));
			const int ix0 = static_cast<int>(std::floor(cx));
			const int iy0 = static_cast<int>(std::floor(cy));
			const int ix1 = (std::min)(view.w - 1, ix0 + 1);
			const int iy1 = (std::min)(view.h - 1, iy0 + 1);
			const double fx = cx - static_cast<double>(ix0);
			const double fy = cy - static_cast<double>(iy0);
			const double v00 = view.at(ix0, iy0);
			const double v10 = view.at(ix1, iy0);
			const double v01 = view.at(ix0, iy1);
			const double v11 = view.at(ix1, iy1);
			return (v00 + (v10 - v00) * fx) * (1.0 - fy) + (v01 + (v11 - v01) * fx) * fy;
		}

		bool SampleSitedActive(
			const ActiveSubPlaneView& view,
			double sxLocal,
			double syLocal,
			double& outVal,
			bool& usedBorderBilinear,
			bool allowEdgeClampOutside)
		{
			usedBorderBilinear = false;
			if (view.src == nullptr || view.w <= 0 || view.h <= 0 || !std::isfinite(sxLocal) || !std::isfinite(syLocal))
				return false;
			if (VpComposed::SampleBicubic(view, sxLocal, syLocal, outVal))
				return std::isfinite(outVal);
			const bool inActiveBounds = (sxLocal >= 0.0 && syLocal >= 0.0 &&
			                             sxLocal <= static_cast<double>(view.w - 1) &&
			                             syLocal <= static_cast<double>(view.h - 1));
			if (inActiveBounds || allowEdgeClampOutside)
			{
				outVal = SampleBilinearClampedLocal(view, sxLocal, syLocal);
				usedBorderBilinear = true;
				return std::isfinite(outVal);
			}
			return false;
		}

		TdV2Plane BlurActiveAnisotropic(
			const TdV2Plane& src,
			const ActiveRect& active,
			double sigmaX,
			double sigmaY,
			double& outNoiseGain)
		{
			outNoiseGain = 1.0;
			TdV2Plane out(src.w, src.h, 0.0);
			const ActiveRect ar = active.ClampedTo(src.w, src.h);
			if (ar.Empty())
				return out;

			const auto tapsX = VpUnit::BandFromBase::Taps<double>(sigmaX, 3.0, true, 0.0);
			const auto tapsY = VpUnit::BandFromBase::Taps<double>(sigmaY, 3.0, true, 0.0);
			double sumX2 = 0.0, sumY2 = 0.0;
			for (double t : tapsX) sumX2 += t * t;
			for (double t : tapsY) sumY2 += t * t;
			outNoiseGain = sumX2 * sumY2;

			const int aw = ar.Width();
			const int ah = ar.Height();
			const int rx = static_cast<int>(tapsX.size() / 2);
			const int ry = static_cast<int>(tapsY.size() / 2);

			std::vector<double> tmp(static_cast<size_t>(aw) * static_cast<size_t>(ah), 0.0);
			for (int y = 0; y < ah; ++y)
			{
				for (int x = 0; x < aw; ++x)
				{
					double acc = 0.0;
					for (int k = -rx; k <= rx; ++k)
					{
						const int sx = (std::max)(0, (std::min)(aw - 1, x + k));
						acc += tapsX[static_cast<size_t>(k + rx)] * src.at(ar.x0 + sx, ar.y0 + y);
					}
					tmp[static_cast<size_t>(y) * aw + x] = acc;
				}
			}
			for (int y = 0; y < ah; ++y)
			{
				for (int x = 0; x < aw; ++x)
				{
					double acc = 0.0;
					for (int k = -ry; k <= ry; ++k)
					{
						const int sy = (std::max)(0, (std::min)(ah - 1, y + k));
						acc += tapsY[static_cast<size_t>(k + ry)] * tmp[static_cast<size_t>(sy) * aw + x];
					}
					out.at(ar.x0 + x, ar.y0 + y) = acc;
				}
			}
			return out;
		}

		WarpDiagnostics WarpChromaPlaneWithLumaMotion(
			const TdV2Plane& refPlane,
			const TdV2Plane& fallbackPlane,
			const ActiveRect& planeActive,
			int subX,
			int subY,
			const SitingSpec& siting,
			const std::vector<double>& lumaCellVx,
			const std::vector<double>& lumaCellVy,
			int cellsW,
			int cellsH,
			int cellPx,
			TdV2Plane& outWarped,
			std::vector<uint8_t>& outValid,
			StandInRegistry* standIns,
			const CellMotionField* lumaMf,
			const Homography3x3* cameraH,
			std::vector<uint8_t>* outNonFiniteCells,
			bool enableSmoothWarpVectors,
			bool useBilinearWarp)
		{
			WarpDiagnostics diag;
			const int w = refPlane.w;
			const int h = refPlane.h;
			const int safeW = (std::max)(0, w);
			const int safeH = (std::max)(0, h);
			const bool fallbackMatches = (fallbackPlane.w == w && fallbackPlane.h == h && safeW == w && safeH == h);
			outWarped = fallbackMatches ? fallbackPlane : TdV2Plane(safeW, safeH, 0.0);
			outValid.assign(static_cast<size_t>(safeW) * static_cast<size_t>(safeH), 0u);

			const ActiveRect ar = planeActive.ClampedTo(w, h);
			const size_t expectedCells = (cellsW > 0 && cellsH > 0)
				? static_cast<size_t>(cellsW) * static_cast<size_t>(cellsH)
				: 0u;
			if (ar.Empty() || expectedCells == 0u || cellPx <= 0 || subX <= 0 || subY <= 0 ||
			    lumaCellVx.size() != expectedCells || lumaCellVy.size() != expectedCells)
			{
				if (standIns != nullptr)
					standIns->Engage(StandInKind::MotionFieldStandIn, "WarpChromaPlaneWithLumaMotion invalid dimensions");
				return diag;
			}
			const bool hasCellValid = (lumaMf != nullptr && lumaMf->valid.size() == expectedCells);

			// Sanitize non-finite reference pixels inside active rect before sampling.
			TdV2Plane safeRef = refPlane;
			std::vector<uint8_t> refFinite(static_cast<size_t>(safeW) * static_cast<size_t>(safeH), 1u);
			for (int y = ar.y0; y < ar.y1; ++y)
			{
				for (int x = ar.x0; x < ar.x1; ++x)
				{
					if (!std::isfinite(safeRef.at(x, y)))
					{
						safeRef.at(x, y) = fallbackMatches ? fallbackPlane.at(x, y) : 0.0;
						refFinite[static_cast<size_t>(y) * w + x] = 0u;
						++diag.nonFinitePixels;
					}
				}
			}

			ActiveSubPlaneView view{ &safeRef, ar.x0, ar.y0, ar.Width(), ar.Height() };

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

			const double invSubX = 1.0 / static_cast<double>(subX);
			const double invSubY = 1.0 / static_cast<double>(subY);

			for (int y = ar.y0; y < ar.y1; ++y)
			{
				const double ly = siting.CodedToLumaY(static_cast<double>(y), subY);
				const int mcy = (std::max)(0, (std::min)(cellsH - 1, static_cast<int>(std::floor(ly)) / cellPx));
				for (int x = ar.x0; x < ar.x1; ++x)
				{
					const double lx = siting.CodedToLumaX(static_cast<double>(x), subX);
					const int mcx = (std::max)(0, (std::min)(cellsW - 1, static_cast<int>(std::floor(lx)) / cellPx));
					const size_t cIdx = static_cast<size_t>(mcy) * cellsW + mcx;
					if (hasCellValid && lumaMf->valid[cIdx] == 0u)
						continue;
					const bool useCamH = (cameraH != nullptr && cameraH->valid &&
					                      lumaMf != nullptr && cIdx < lumaMf->cls.size() &&
					                      lumaMf->cls[cIdx] == RegionMotionClass::Camera);
					double sxLocal = 0.0;
					double syLocal = 0.0;
					if (useCamH)
					{
						double refLx = 0.0, refLy = 0.0;
						if (!cameraH->Project(lx, ly, refLx, refLy))
						{
							// PROD-9.1: Keep ref's own finite sample in outWarped (zero current-frame coding-noise
							// smear into neighbor cells during kSigmaLow band split) while marking pixel/cell invalid.
							outWarped.at(x, y) = safeRef.at(x, y);
							++diag.nonFinitePixels;
							if (outNonFiniteCells != nullptr && cIdx < outNonFiniteCells->size())
								(*outNonFiniteCells)[cIdx] = 1u;
							continue;
						}
						sxLocal = siting.LumaToCodedX(refLx, subX) - static_cast<double>(ar.x0);
						syLocal = siting.LumaToCodedY(refLy, subY) - static_cast<double>(ar.y0);
					}
					else
					{
						double vx = lumaCellVx[cIdx];
						double vy = lumaCellVy[cIdx];
						if (!std::isfinite(vx) || !std::isfinite(vy))
						{
							// PROD-9.1: Keep ref's own finite sample in outWarped (zero current-frame coding-noise
							// smear into neighbor cells during kSigmaLow band split) while marking pixel/cell invalid.
							outWarped.at(x, y) = safeRef.at(x, y);
							++diag.nonFinitePixels;
							if (outNonFiniteCells != nullptr && cIdx < outNonFiniteCells->size())
								(*outNonFiniteCells)[cIdx] = 1u;
							continue;
						}
						// Plan 6.1 / L-1 (CHR-MEDIUM-1 / PROD-26): Bilinearly interpolate motion vectors across valid & finite
						// cell corners with wSum renormalization (matching luma WarpPlaneWithMotion 1:1).
						if (enableSmoothWarpVectors)
						{
							const double u = (lx + 0.5) / static_cast<double>(cellPx) - 0.5;
							const double v = (ly + 0.5) / static_cast<double>(cellPx) - 0.5;
							const int cx0 = (std::max)(0, (std::min)(cellsW - 1, static_cast<int>(std::floor(u))));
							const int cy0 = (std::max)(0, (std::min)(cellsH - 1, static_cast<int>(std::floor(v))));
							const int cx1 = (std::min)(cellsW - 1, cx0 + 1);
							const int cy1 = (std::min)(cellsH - 1, cy0 + 1);
							const double fx = (std::max)(0.0, (std::min)(1.0, u - static_cast<double>(cx0)));
							const double fy = (std::max)(0.0, (std::min)(1.0, v - static_cast<double>(cy0)));
							const size_t cIds[4] = {
								static_cast<size_t>(cy0) * cellsW + cx0,
								static_cast<size_t>(cy0) * cellsW + cx1,
								static_cast<size_t>(cy1) * cellsW + cx0,
								static_cast<size_t>(cy1) * cellsW + cx1
							};
							const double cwts[4] = {
								(1.0 - fx) * (1.0 - fy),
								fx * (1.0 - fy),
								(1.0 - fx) * fy,
								fx * fy
							};
							double wSum = 0.0, accVx = 0.0, accVy = 0.0;
							for (int q = 0; q < 4; ++q)
							{
								const size_t qi = cIds[q];
								if (hasCellValid && lumaMf->valid[qi] == 0u)
									continue;
								const double qvx = lumaCellVx[qi];
								const double qvy = lumaCellVy[qi];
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
						sxLocal = static_cast<double>(x - ar.x0) + vx * invSubX;
						syLocal = static_cast<double>(y - ar.y0) + vy * invSubY;
					}
					double val = 0.0;
					const bool inBilinBounds = sxLocal >= 0.0 && syLocal >= 0.0 &&
					                           sxLocal <= static_cast<double>(ar.Width() - 1) &&
					                           syLocal <= static_cast<double>(ar.Height() - 1);
					if (useBilinearWarp && inBilinBounds)
					{
						const double bVal = SampleBilinearClampedLocal(view, sxLocal, syLocal);
						const int ix0 = static_cast<int>(std::floor(sxLocal));
						const int iy0 = static_cast<int>(std::floor(syLocal));
						outWarped.at(x, y) = bVal;
						if (std::isfinite(bVal) && !footprintHasNonFinite(ix0, iy0, ix0 + 1, iy0 + 1))
							outValid[static_cast<size_t>(y) * w + x] = 1u;
					}
					else if (!useBilinearWarp && VpComposed::SampleBicubic(view, sxLocal, syLocal, val) && std::isfinite(val))
					{
						const int ix0 = static_cast<int>(std::floor(sxLocal));
						const int iy0 = static_cast<int>(std::floor(syLocal));
						outWarped.at(x, y) = val;
						if (!footprintHasNonFinite(ix0 - 1, iy0 - 1, ix0 + 2, iy0 + 2))
							outValid[static_cast<size_t>(y) * w + x] = 1u;
					}
					else if (inBilinBounds)
					{
						const double bVal = SampleBilinearClampedLocal(view, sxLocal, syLocal);
						const int ix0 = static_cast<int>(std::floor(sxLocal));
						const int iy0 = static_cast<int>(std::floor(syLocal));
						outWarped.at(x, y) = bVal;
						++diag.borderBilinearPixels;
						if (std::isfinite(bVal) && !footprintHasNonFinite(ix0, iy0, ix0 + 1, iy0 + 1))
							outValid[static_cast<size_t>(y) * w + x] = 1u;
					}
					else
					{
						// Out-of-bounds landing: keep codedClean fallback (H3: zero 0.0-holes and zero mismatched edge bleed), outValid = 0.
						const double fbVal = fallbackPlane.at(x, y);
						outWarped.at(x, y) = std::isfinite(fbVal)
							? fbVal
							: SampleBilinearClampedLocal(view, sxLocal, syLocal);
					}
				}
			}

			if (diag.borderBilinearPixels > 0 && standIns != nullptr)
				standIns->Engage(StandInKind::BorderBilinearFallback);
			if (diag.nonFinitePixels > 0 && standIns != nullptr)
				standIns->Engage(StandInKind::NonFiniteClosure, "WarpChromaPlaneWithLumaMotion non-finite ref or motion");
			return diag;
		}

	} // namespace ChromaDetail

	TdV2Plane ReduceToCodedGrid(
		const TdV2Plane& delivered,
		int lumaW,
		int lumaH,
		DeliveredChromaFormat deliveredFmt,
		ChromaSubsampling codedSub,
		const SitingSpec& siting,
		const ActiveRect& lumaActive,
		StandInRegistry* standIns)
	{
		if (delivered.Empty() || lumaW <= 0 || lumaH <= 0)
			return {};

		const ChromaSubsampling delivSub = DeliveredSubsampling(deliveredFmt);
		const int dSubX = SubsampleX(delivSub);
		const int dSubY = SubsampleY(delivSub);
		const int cSubX = SubsampleX(codedSub);
		const int cSubY = SubsampleY(codedSub);
		const int cW = ChromaDetail::SubsampledDim(lumaW, cSubX);
		const int cH = ChromaDetail::SubsampledDim(lumaH, cSubY);

		// Exact identity when coded == delivered!
		if (codedSub == delivSub && delivered.w == cW && delivered.h == cH)
			return delivered;

		TdV2Plane out(cW, cH, 0.0);
		const ActiveRect dActive = ChromaDetail::ToSubsampledActiveRect(lumaActive, lumaW, lumaH, dSubX, dSubY, delivered.w, delivered.h);
		const ActiveRect cActive = ChromaDetail::ToSubsampledActiveRect(lumaActive, lumaW, lumaH, cSubX, cSubY, cW, cH);
		if (dActive.Empty() || cActive.Empty())
			return out;

		ActiveSubPlaneView dView{ &delivered, dActive.x0, dActive.y0, dActive.Width(), dActive.Height() };
		bool anyBorderFallback = false;
		bool anyNonFinite = false;

		for (int cy = cActive.y0; cy < cActive.y1; ++cy)
		{
			const double ly = siting.CodedToLumaY(static_cast<double>(cy), cSubY);
			const double dyLocal = siting.LumaToCodedY(ly, dSubY) - static_cast<double>(dActive.y0);
			for (int cx = cActive.x0; cx < cActive.x1; ++cx)
			{
				const double lx = siting.CodedToLumaX(static_cast<double>(cx), cSubX);
				const double dxLocal = siting.LumaToCodedX(lx, dSubX) - static_cast<double>(dActive.x0);
				double val = 0.0;
				bool borderBilin = false;
				if (ChromaDetail::SampleSitedActive(dView, dxLocal, dyLocal, val, borderBilin, /*allowEdgeClampOutside=*/true))
				{
					out.at(cx, cy) = val;
					if (borderBilin)
						anyBorderFallback = true;
				}
				else
				{
					// Preserve non-finite flag on coded plane so downstream warpers sanitize visibly with validPx = 0.
					out.at(cx, cy) = std::numeric_limits<double>::quiet_NaN();
					anyNonFinite = true;
				}
			}
		}

		if (anyBorderFallback && standIns != nullptr)
			standIns->Engage(StandInKind::BorderBilinearFallback, "ReduceToCodedGrid active border");
		if (anyNonFinite && standIns != nullptr)
			standIns->Engage(StandInKind::NonFiniteClosure, "ReduceToCodedGrid non-finite sample");
		return out;
	}

	TdV2Plane UpsampleDeltaToDelivered(
		const TdV2Plane& codedDelta,
		int lumaW,
		int lumaH,
		ChromaSubsampling codedSub,
		DeliveredChromaFormat deliveredFmt,
		const SitingSpec& siting,
		const ActiveRect& lumaActive,
		StandInRegistry* standIns)
	{
		if (codedDelta.Empty() || lumaW <= 0 || lumaH <= 0)
			return {};

		const ChromaSubsampling delivSub = DeliveredSubsampling(deliveredFmt);
		const int dSubX = SubsampleX(delivSub);
		const int dSubY = SubsampleY(delivSub);
		const int cSubX = SubsampleX(codedSub);
		const int cSubY = SubsampleY(codedSub);
		const int dW = ChromaDetail::SubsampledDim(lumaW, dSubX);
		const int dH = ChromaDetail::SubsampledDim(lumaH, dSubY);

		// Exact identity when coded == delivered!
		if (codedSub == delivSub && codedDelta.w == dW && codedDelta.h == dH)
			return codedDelta;

		TdV2Plane out(dW, dH, 0.0);
		const ActiveRect cActive = ChromaDetail::ToSubsampledActiveRect(lumaActive, lumaW, lumaH, cSubX, cSubY, codedDelta.w, codedDelta.h);
		const ActiveRect dActive = ChromaDetail::ToSubsampledActiveRect(lumaActive, lumaW, lumaH, dSubX, dSubY, dW, dH);
		if (cActive.Empty() || dActive.Empty())
			return out;

		// Fast exact-zero shortcut: zero coded delta produces bit-exact 0.0 delivered delta with zero border fallbacks.
		bool allZero = true;
		for (int cy = cActive.y0; cy < cActive.y1 && allZero; ++cy)
			for (int cx = cActive.x0; cx < cActive.x1; ++cx)
				if (codedDelta.at(cx, cy) != 0.0) { allZero = false; break; }
		if (allZero)
			return out;

		ActiveSubPlaneView cView{ &codedDelta, cActive.x0, cActive.y0, cActive.Width(), cActive.Height() };
		bool anyBorderFallback = false;
		bool anyNonFinite = false;

		for (int dy = dActive.y0; dy < dActive.y1; ++dy)
		{
			const double ly = siting.CodedToLumaY(static_cast<double>(dy), dSubY);
			const double cyLocal = siting.LumaToCodedY(ly, cSubY) - static_cast<double>(cActive.y0);
			for (int dx = dActive.x0; dx < dActive.x1; ++dx)
			{
				const double lx = siting.CodedToLumaX(static_cast<double>(dx), dSubX);
				const double cxLocal = siting.LumaToCodedX(lx, cSubX) - static_cast<double>(cActive.x0);
				double val = 0.0;
				bool borderBilin = false;
				if (ChromaDetail::SampleSitedActive(cView, cxLocal, cyLocal, val, borderBilin, /*allowEdgeClampOutside=*/true))
				{
					out.at(dx, dy) = (val == 0.0) ? 0.0 : val;
					if (borderBilin)
						anyBorderFallback = true;
				}
				else
				{
					out.at(dx, dy) = 0.0;
					anyNonFinite = true;
				}
			}
		}

		if (anyBorderFallback && standIns != nullptr)
			standIns->Engage(StandInKind::BorderBilinearFallback, "UpsampleDeltaToDelivered active border");
		if (anyNonFinite && standIns != nullptr)
			standIns->Engage(StandInKind::NonFiniteClosure, "UpsampleDeltaToDelivered non-finite sample");
		return out;
	}

} // namespace TdV2
