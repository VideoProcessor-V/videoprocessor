// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// TD v2 evaluation harness common code, ONE copy for both real-clip harnesses (TdV2RealClipEvalTests.cpp and the Step-0
// tool tools/eval/td_step0/td_step0_harness.cpp; inventory DUP-4, 11-28): the block-motion STAND-IN for VP's vector engine
// (16-px cells, integer coarse-to-fine SAD search + 1/2 / 1/4-px bilinear refine, forward / backward fields, the
// forward-backward disagreement in px and the camera / object / still cell class). Moved verbatim from
// TdV2RealClipEvalTests.cpp (behaviour unchanged).
#pragma once

#include <VP-V/core/Ramp.h>
#include <VP-V/core/RobustStats.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <vector>

namespace TdV2::EvalCommon
{
	inline double SampleBilinearClamped(const TdV2Plane& p, double x, double y)
	{
		const double cx = (std::max)(0.0, (std::min)(static_cast<double>(p.w - 1), x));
		const double cy = (std::max)(0.0, (std::min)(static_cast<double>(p.h - 1), y));
		const int x0 = static_cast<int>(std::floor(cx));
		const int y0 = static_cast<int>(std::floor(cy));
		const int x1 = (std::min)(p.w - 1, x0 + 1);
		const int y1 = (std::min)(p.h - 1, y0 + 1);
		const double fx = cx - static_cast<double>(x0);
		const double fy = cy - static_cast<double>(y0);
		const double v00 = p.at(x0, y0);
		const double v10 = p.at(x1, y0);
		const double v01 = p.at(x0, y1);
		const double v11 = p.at(x1, y1);
		return (v00 + (v10 - v00) * fx) * (1.0 - fy) + (v01 + (v11 - v01) * fx) * fy;
	}

	inline void SearchSingleDirectionBlockMotion(
		const TdV2Plane& src,
		const TdV2Plane& ref,
		int cellPx,
		int searchRangePx,
		std::vector<double>& outVx,
		std::vector<double>& outVy)
	{
		const int cw = (src.w + cellPx - 1) / cellPx;
		const int ch = (src.h + cellPx - 1) / cellPx;
		const size_t nCells = static_cast<size_t>(cw) * static_cast<size_t>(ch);
		outVx.assign(nCells, 0.0);
		outVy.assign(nCells, 0.0);

		auto blockSadInt = [&](int x0, int y0, int x1, int y1, int dx, int dy) -> double
		{
			double sad = 0.0;
			for (int y = y0; y < y1; y += 2)
			{
				const int ry = (std::max)(0, (std::min)(ref.h - 1, y + dy));
				for (int x = x0; x < x1; x += 2)
				{
					const int rx = (std::max)(0, (std::min)(ref.w - 1, x + dx));
					sad += std::fabs(src.at(x, y) - ref.at(rx, ry));
				}
			}
			return sad;
		};

		auto blockSadSubpel = [&](int x0, int y0, int x1, int y1, double vx, double vy) -> double
		{
			double sad = 0.0;
			for (int y = y0; y < y1; y += 2)
			{
				for (int x = x0; x < x1; x += 2)
				{
					sad += std::fabs(src.at(x, y) - SampleBilinearClamped(ref, static_cast<double>(x) + vx, static_cast<double>(y) + vy));
				}
			}
			return sad;
		};

		for (int cy = 0; cy < ch; ++cy)
		{
			const int y0 = cy * cellPx;
			const int y1 = (std::min)(src.h, y0 + cellPx);
			for (int cx = 0; cx < cw; ++cx)
			{
				const int x0 = cx * cellPx;
				const int x1 = (std::min)(src.w, x0 + cellPx);
				int bestDx = 0;
				int bestDy = 0;
				double bestSad = blockSadInt(x0, y0, x1, y1, 0, 0);

				// Coarse 4-px grid + local 1-px refinement around best coarse match and spatial neighbor predictor.
				for (int dy = -searchRangePx; dy <= searchRangePx; dy += 4)
				{
					for (int dx = -searchRangePx; dx <= searchRangePx; dx += 4)
					{
						const double s = blockSadInt(x0, y0, x1, y1, dx, dy);
						if (s + 1e-6 < bestSad)
						{
							bestSad = s;
							bestDx = dx;
							bestDy = dy;
						}
					}
				}
				if (cx > 0)
				{
					const int px = static_cast<int>(std::lround(outVx[static_cast<size_t>(cy) * cw + (cx - 1)]));
					const int py = static_cast<int>(std::lround(outVy[static_cast<size_t>(cy) * cw + (cx - 1)]));
					const double s = blockSadInt(x0, y0, x1, y1, px, py);
					if (s + 1e-6 < bestSad)
					{
						bestSad = s;
						bestDx = px;
						bestDy = py;
					}
				}
				const int cDx = bestDx;
				const int cDy = bestDy;
				for (int dy = cDy - 3; dy <= cDy + 3; ++dy)
				{
					if (std::abs(dy) > searchRangePx) continue;
					for (int dx = cDx - 3; dx <= cDx + 3; ++dx)
					{
						if (std::abs(dx) > searchRangePx) continue;
						const double s = blockSadInt(x0, y0, x1, y1, dx, dy);
						if (s + 1e-6 < bestSad)
						{
							bestSad = s;
							bestDx = dx;
							bestDy = dy;
						}
					}
				}

				// Half-pel + quarter-pel refinement.
				double bestVx = static_cast<double>(bestDx);
				double bestVy = static_cast<double>(bestDy);
				double bestSubSad = blockSadSubpel(x0, y0, x1, y1, bestVx, bestVy);
				for (double step : { 0.5, 0.25 })
				{
					const double curX = bestVx;
					const double curY = bestVy;
					for (int oy = -1; oy <= 1; ++oy)
					{
						for (int ox = -1; ox <= 1; ++ox)
						{
							if (ox == 0 && oy == 0) continue;
							const double candX = curX + static_cast<double>(ox) * step;
							const double candY = curY + static_cast<double>(oy) * step;
							const double s = blockSadSubpel(x0, y0, x1, y1, candX, candY);
							if (s + 1e-6 < bestSubSad)
							{
								bestSubSad = s;
								bestVx = candX;
								bestVy = candY;
							}
						}
					}
				}
				const size_t idx = static_cast<size_t>(cy) * cw + cx;
				outVx[idx] = bestVx;
				outVy[idx] = bestVy;
			}
		}
	}

	inline CellMotionField EstimateForwardBackwardMotionField(
		const TdV2Plane& curClean,
		const TdV2Plane& refClean,
		int cellPx,
		int searchRangePx)
	{
		const int cw = (curClean.w + cellPx - 1) / cellPx;
		const int ch = (curClean.h + cellPx - 1) / cellPx;
		const size_t nCells = static_cast<size_t>(cw) * static_cast<size_t>(ch);

		std::vector<double> fwdVx, fwdVy, bwdVx, bwdVy;
		SearchSingleDirectionBlockMotion(curClean, refClean, cellPx, searchRangePx, fwdVx, fwdVy);
		SearchSingleDirectionBlockMotion(refClean, curClean, cellPx, searchRangePx, bwdVx, bwdVy);

		std::vector<double> sortedVx = fwdVx;
		std::vector<double> sortedVy = fwdVy;
		const double medCamVx = RobustStats::Median(sortedVx, RobustStats::MedianRule::MeanOfMiddle);
		const double medCamVy = RobustStats::Median(sortedVy, RobustStats::MedianRule::MeanOfMiddle);
		const double camMag = std::hypot(medCamVx, medCamVy);

		CellMotionField mf;
		mf.cellsW = cw;
		mf.cellsH = ch;
		mf.vx = std::move(fwdVx);
		mf.vy = std::move(fwdVy);
		mf.camVx.assign(nCells, medCamVx);
		mf.camVy.assign(nCells, medCamVy);
		mf.cls.assign(nCells, RegionMotionClass::Still);
		mf.valid.assign(nCells, 1u);
		mf.confidence.assign(nCells, 1.0);
		mf.fbErrorPx.assign(nCells, 0.0);

		for (int cy = 0; cy < ch; ++cy)
		{
			for (int cx = 0; cx < cw; ++cx)
			{
				const size_t idx = static_cast<size_t>(cy) * cw + cx;
				const double rcx = (std::max)(0.0, (std::min)(static_cast<double>(cw - 1),
					static_cast<double>(cx) + mf.vx[idx] / static_cast<double>(cellPx)));
				const double rcy = (std::max)(0.0, (std::min)(static_cast<double>(ch - 1),
					static_cast<double>(cy) + mf.vy[idx] / static_cast<double>(cellPx)));
				const int rx = static_cast<int>(std::lround(rcx));
				const int ry = static_cast<int>(std::lround(rcy));
				const size_t rIdx = static_cast<size_t>(ry) * cw + rx;
				const double fbErr = std::hypot(mf.vx[idx] + bwdVx[rIdx], mf.vy[idx] + bwdVy[rIdx]);
				mf.fbErrorPx[idx] = fbErr;
				mf.confidence[idx] = RampMath::Clamp01(1.0 - 0.5 * fbErr);

				const double objSpeed = std::hypot(mf.vx[idx] - medCamVx, mf.vy[idx] - medCamVy);
				if (objSpeed >= 0.5)
					mf.cls[idx] = RegionMotionClass::Object;
				else if (camMag >= 0.25)
					mf.cls[idx] = RegionMotionClass::Camera;
				else
					mf.cls[idx] = RegionMotionClass::Still;
			}
		}
		return mf;
	}
} // namespace TdV2::EvalCommon
