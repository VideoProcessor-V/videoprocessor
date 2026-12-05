// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Out-of-line implementations for TdV2FrameRole.h.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/repair/temporal_detail/v2/TdV2FrameRole.h>

namespace TdV2
{
	// C++14 out-of-line definitions for ODR-used static constexpr class members.
	constexpr int ForensicGopCadenceLock::kNumCandidatePeriods;
	constexpr int ForensicGopCadenceLock::kCandidatePeriods[ForensicGopCadenceLock::kNumCandidatePeriods];
	constexpr size_t ForensicGopCadenceLock::kMaxHistorySamples;
	constexpr double ForensicGopCadenceLock::kMinLockSeparationZ;
	constexpr size_t AlignedSharpnessTracker::kMaxRunningWindow;
	constexpr size_t TdV2FrameRoleDetector::kMaxWindowFrames;
	constexpr uint8_t TdV2FrameRoleDetector::kMaxLeadFrames;

	CodingGridSummary TdV2CodingGridStandIn::Measure(
		const double* curY,
		const double* prev1Y,
		const double* prev2Y,
		int w,
		int h,
		int sourceBits,
		StandInRegistry* standIns) const
	{
		if (standIns != nullptr)
			standIns->Engage(StandInKind::P16BlockGrid, "CPU 16x16 stand-in");

		CodingGridSummary out;
		if (curY == nullptr || w <= 0 || h <= 0)
			return out;
		if (!(PeakCodeForBits(sourceBits) > 0.0))
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::NonFiniteClosure, "TdV2CodingGridStandIn invalid sourceBits");
			return out;
		}

		const int cellEdge = static_cast<int>(QualityPattern::kBlockGridCellEdge);
		out.cellsW = static_cast<int>(QualityPattern::BlockGridCellsX(static_cast<uint32_t>(w)));
		out.cellsH = static_cast<int>(QualityPattern::BlockGridCellsY(static_cast<uint32_t>(h)));
		const size_t numCells = static_cast<size_t>(out.cellsW) * static_cast<size_t>(out.cellsH);
		out.cells.resize(numCells);

		const double depthScale = DepthScale(sourceBits);
		const double copyTol = kExactCopyHalfStep10Bit * depthScale;

		std::vector<double> cellSteps;
		cellSteps.reserve(numCells);
		double sumStep = 0.0;
		double maxStep = 0.0;
		size_t copy1Count = 0;
		size_t copy2Count = 0;
		double totalBoundXSum = 0.0, totalInterXSum = 0.0;
		size_t totalBoundXCnt = 0, totalInterXCnt = 0;
		double totalBoundYSum = 0.0, totalInterYSum = 0.0;
		size_t totalBoundYCnt = 0, totalInterYCnt = 0;

		for (int cy = 0; cy < out.cellsH; ++cy)
		{
			const int y0 = cy * cellEdge;
			const int y1 = (std::min)(h, y0 + cellEdge);
			for (int cx = 0; cx < out.cellsW; ++cx)
			{
				const int x0 = cx * cellEdge;
				const int x1 = (std::min)(w, x0 + cellEdge);

				double boundXSum = 0.0, interXSum = 0.0;
				size_t boundXCnt = 0, interXCnt = 0;
				double boundYSum = 0.0, interYSum = 0.0;
				size_t boundYCnt = 0, interYCnt = 0;

				double copyDiffPrev1 = 0.0, copyDiffPrev2 = 0.0;
				size_t pxCnt = 0;
				bool cellNonFinite = false;

				for (int y = y0; y < y1; ++y)
				{
					for (int x = x0; x < x1; ++x)
					{
						const size_t idx = static_cast<size_t>(y) * w + x;
						const double v = curY[idx];
						if (!std::isfinite(v))
						{
							cellNonFinite = true;
							continue;
						}
						++pxCnt;
						if (prev1Y != nullptr)
						{
							const double p1 = prev1Y[idx];
							if (std::isfinite(p1))
								copyDiffPrev1 += std::fabs(v - p1);
							else
								cellNonFinite = true;
						}
						if (prev2Y != nullptr)
						{
							const double p2 = prev2Y[idx];
							if (std::isfinite(p2))
								copyDiffPrev2 += std::fabs(v - p2);
							else
								cellNonFinite = true;
						}

						if (x > 0)
						{
							const double vl = curY[idx - 1];
							if (std::isfinite(vl))
							{
								const double d = std::fabs(v - vl);
								if ((x % kTransformSubCellPx) == 0)
								{
									boundXSum += d;
									++boundXCnt;
								}
								else
								{
									interXSum += d;
									++interXCnt;
								}
							}
						}
						if (y > 0)
						{
							const double vu = curY[idx - static_cast<size_t>(w)];
							if (std::isfinite(vu))
							{
								const double d = std::fabs(v - vu);
								if ((y % kTransformSubCellPx) == 0)
								{
									boundYSum += d;
									++boundYCnt;
								}
								else
								{
									interYSum += d;
									++interYCnt;
								}
							}
						}
					}
				}

				if (cellNonFinite)
				{
					if (standIns != nullptr)
						standIns->Engage(StandInKind::NonFiniteClosure, "TdV2CodingGridStandIn non-finite pixel");
					out.valid = false;
					return out;
				}

				CodingGridCell& cell = out.cells[static_cast<size_t>(cy) * out.cellsW + cx];
				const double bx = boundXCnt > 0 ? (boundXSum / static_cast<double>(boundXCnt)) : 0.0;
				const double ix = interXCnt > 0 ? (interXSum / static_cast<double>(interXCnt)) : 0.0;
				const double by = boundYCnt > 0 ? (boundYSum / static_cast<double>(boundYCnt)) : 0.0;
				const double iy = interYCnt > 0 ? (interYSum / static_cast<double>(interYCnt)) : 0.0;

				// Excess discontinuity at 8-px transform boundaries over interior gradients estimates step size.
				const double excessX = (bx > ix) ? (bx - ix) : 0.0;
				const double excessY = (by > iy) ? (by - iy) : 0.0;
				cell.stepDelta = 0.5 * (excessX + excessY);

				const double rx = (boundXCnt > 0) ? (bx / (std::max)(ix, kRoleNumFloor)) : 1.0;
				const double ry = (boundYCnt > 0) ? (by / (std::max)(iy, kRoleNumFloor)) : 1.0;
				cell.boundaryRatio = 0.5 * (rx + ry);
				// Exact cell-wide pair-average activity gate: every pair has equal weight 1/(N_B + N_I),
				// so by exact exchangeability E[bx | cellMean > copyTol] == E[ix | cellMean > copyTol]
				// with zero left-tail truncation bias on i.i.d. white noise while flat cells stay excluded.
				if (boundXCnt > 0 && interXCnt > 0 &&
				    (boundXSum + interXSum) / static_cast<double>(boundXCnt + interXCnt) > copyTol)
				{
					totalBoundXSum += boundXSum;
					totalBoundXCnt += boundXCnt;
					totalInterXSum += interXSum;
					totalInterXCnt += interXCnt;
				}
				if (boundYCnt > 0 && interYCnt > 0 &&
				    (boundYSum + interYSum) / static_cast<double>(boundYCnt + interYCnt) > copyTol)
				{
					totalBoundYSum += boundYSum;
					totalBoundYCnt += boundYCnt;
					totalInterYSum += interYSum;
					totalInterYCnt += interYCnt;
				}

				if (pxCnt > 0)
				{
					if (prev1Y != nullptr && (copyDiffPrev1 / static_cast<double>(pxCnt)) <= copyTol)
					{
						cell.copyPrev1 = true;
						++copy1Count;
					}
					if (prev2Y != nullptr && (copyDiffPrev2 / static_cast<double>(pxCnt)) <= copyTol)
					{
						cell.copyPrev2 = true;
						++copy2Count;
					}
				}

				cellSteps.push_back(cell.stepDelta);
				sumStep += cell.stepDelta;
				if (cell.stepDelta > maxStep)
					maxStep = cell.stepDelta;
			}
		}

		if (numCells > 0)
		{
			const double invCells = 1.0 / static_cast<double>(numCells);
			out.stepMean = sumStep * invCells;
			out.stepP90 = RobustStats::Quantile(cellSteps, 0.90, RobustStats::RankRule::NearestRank);
			out.stepMax = maxStep;
			out.exactCopyFracPrev1 = static_cast<double>(copy1Count) * invCells;
			out.exactCopyFracPrev2 = static_cast<double>(copy2Count) * invCells;
			// Smooth monotonic quality score in (0, 1]: 1.0 when zero block-edge step, decreasing with step/depthScale.
			out.pictureScore = RampMath::Clamp01(1.0 / (1.0 + out.stepMean / (std::max)(depthScale, kRoleNumFloor)));
			// Period detection with derived 3-sigma half-normal sampling-noise margin:
			// Under stationary iid white noise (zero blocking), pooled mean ratio B_bar / I_bar has standard error
			// sigma_R = sqrt((pi/2 - 1) * (1/N_B + 1/N_I)), so requiring ratio > 1 + 3*sigma_R suppresses false
			// blocking triggers on pure flat noise while cleanly detecting genuine 8-px block discontinuities.
			if (totalBoundXCnt > 0)
			{
				const double meanBx = totalBoundXSum / static_cast<double>(totalBoundXCnt);
				const double meanIx = totalInterXCnt > 0 ? (totalInterXSum / static_cast<double>(totalInterXCnt)) : 0.0;
				const double invNb = 1.0 / static_cast<double>(totalBoundXCnt);
				const double invNi = totalInterXCnt > 0 ? (1.0 / static_cast<double>(totalInterXCnt)) : 0.0;
				const double marginX = kBlockingRatioSigma * std::sqrt(kHalfNormalCvSq * (invNb + invNi));
				if ((meanBx / (std::max)(meanIx, kRoleNumFloor)) > (1.0 + marginX))
					out.detectedPeriodX = static_cast<uint16_t>(kTransformSubCellPx);
			}
			if (totalBoundYCnt > 0)
			{
				const double meanBy = totalBoundYSum / static_cast<double>(totalBoundYCnt);
				const double meanIy = totalInterYCnt > 0 ? (totalInterYSum / static_cast<double>(totalInterYCnt)) : 0.0;
				const double invNb = 1.0 / static_cast<double>(totalBoundYCnt);
				const double invNi = totalInterYCnt > 0 ? (1.0 / static_cast<double>(totalInterYCnt)) : 0.0;
				const double marginY = kBlockingRatioSigma * std::sqrt(kHalfNormalCvSq * (invNb + invNi));
				if ((meanBy / (std::max)(meanIy, kRoleNumFloor)) > (1.0 + marginY))
					out.detectedPeriodY = static_cast<uint16_t>(kTransformSubCellPx);
			}
			out.valid = true;
		}
		return out;
	}

	CodingGridSummary TdV2NonBlockStepEstimator::Measure(
		const double* curY,
		const double* prev1Y,
		const double* prev2Y,
		int w,
		int h,
		int sourceBits,
		StandInRegistry* standIns) const
	{
		return MeasureWithOverlay(curY, prev1Y, prev2Y, w, h, sourceBits, nullptr, kCanonicalBlockPx, standIns);
	}

	CodingGridSummary TdV2NonBlockStepEstimator::MeasureWithOverlay(
		const double* curY,
		const double* prev1Y,
		const double* prev2Y,
		int w,
		int h,
		int sourceBits,
		const uint8_t* overlayCells,
		int cellPx,
		StandInRegistry* standIns) const
	{
		CodingGridSummary out;
		if (curY == nullptr || w <= 0 || h <= 0)
			return out;
		const double peakCode = PeakCodeForBits(sourceBits);
		if (!(peakCode > 0.0))
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::NonFiniteClosure, "TdV2NonBlockStepEstimator invalid sourceBits");
			return out;
		}

		const size_t nPx = static_cast<size_t>(w) * static_cast<size_t>(h);
		for (size_t i = 0; i < nPx; ++i)
		{
			if (!std::isfinite(curY[i]))
			{
				if (standIns != nullptr)
					standIns->Engage(StandInKind::NonFiniteClosure, "TdV2NonBlockStepEstimator non-finite pixel");
				return out;
			}
		}

		const int cellEdge = cellPx > 0 ? cellPx : static_cast<int>(QualityPattern::kBlockGridCellEdge);
		out.cellsW = (w + cellEdge - 1) / cellEdge;
		out.cellsH = (h + cellEdge - 1) / cellEdge;
		const size_t numCells = static_cast<size_t>(out.cellsW) * static_cast<size_t>(out.cellsH);
		out.cells.resize(numCells);

		const double depthScale = DepthScale(sourceBits);
		const double halfLsb = kExactCopyHalfStep10Bit * depthScale;
		// Strictly above 1-LSB native rounding and below 4-bit coarse-quantization ceiling (Peak/16 = 64 codes at 10-bit).
		const double minBandJump = 1.5 * depthScale;
		const double maxBandJump = peakCode / 16.0;

		std::vector<double> cellSteps;
		cellSteps.reserve(numCells);
		double sumStep = 0.0;
		double maxStep = 0.0;
		size_t copy1Count = 0;
		size_t copy2Count = 0;

		for (int cy = 0; cy < out.cellsH; ++cy)
		{
			const int y0 = cy * cellEdge;
			const int y1 = (std::min)(h, y0 + cellEdge);
			for (int cx = 0; cx < out.cellsW; ++cx)
			{
				const int x0 = cx * cellEdge;
				const int x1 = (std::min)(w, x0 + cellEdge);
				const size_t cIdx = static_cast<size_t>(cy) * static_cast<size_t>(out.cellsW) + static_cast<size_t>(cx);
				const bool isOverlay = (overlayCells != nullptr && overlayCells[cIdx] != 0u);

				double copyDiff1 = 0.0;
				double copyDiff2 = 0.0;
				size_t pxCnt = 0;
				bool cellNonFinite = false;

				for (int y = y0; y < y1; ++y)
				{
					for (int x = x0; x < x1; ++x)
					{
						const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x);
						const double v = curY[idx];
						++pxCnt;
						if (prev1Y != nullptr)
						{
							if (std::isfinite(prev1Y[idx])) copyDiff1 += std::fabs(v - prev1Y[idx]);
							else cellNonFinite = true;
						}
						if (prev2Y != nullptr)
						{
							if (std::isfinite(prev2Y[idx])) copyDiff2 += std::fabs(v - prev2Y[idx]);
							else cellNonFinite = true;
						}
					}
				}

				if (cellNonFinite)
				{
					if (standIns != nullptr)
						standIns->Engage(StandInKind::NonFiniteClosure, "TdV2NonBlockStepEstimator non-finite prev pixel");
					out.valid = false;
					return out;
				}

				double cellJumpSum = 0.0;
				size_t cellJumpCnt = 0;
				if (!isOverlay)
				{
					// Horizontal scanlines inside cell: require >= 2 same-sign consistent 3-px-plateau steps per row.
					for (int y = y0; y < y1; ++y)
					{
						int posCnt = 0, negCnt = 0;
						double posSum = 0.0, posMin = maxBandJump, posMax = 0.0;
						double negSum = 0.0, negMin = maxBandJump, negMax = 0.0;
						const size_t rowBase = static_cast<size_t>(y) * static_cast<size_t>(w);
						for (int x = x0; x < x1; ++x)
						{
							if (x < 3 || x + 2 >= w)
								continue;
							const double vm3 = curY[rowBase + static_cast<size_t>(x - 3)];
							const double vm2 = curY[rowBase + static_cast<size_t>(x - 2)];
							const double vm1 = curY[rowBase + static_cast<size_t>(x - 1)];
							const double v0  = curY[rowBase + static_cast<size_t>(x)];
							const double vp1 = curY[rowBase + static_cast<size_t>(x + 1)];
							const double vp2 = curY[rowBase + static_cast<size_t>(x + 2)];
							const bool leftFlat = (std::fabs(vm1 - vm2) <= halfLsb && std::fabs(vm2 - vm3) <= halfLsb);
							if (!leftFlat)
								continue;
							double signedJump = 0.0;
							bool matched = false;
							if (std::fabs(vp1 - v0) <= halfLsb && std::fabs(vp2 - vp1) <= halfLsb)
							{
								signedJump = v0 - vm1;
								matched = true;
							}
							else if (x + 3 < w)
							{
								const double vp3 = curY[rowBase + static_cast<size_t>(x + 3)];
								const bool monoMid = ((v0 - vm1) * (vp1 - v0) >= 0.0);
								if (monoMid && std::fabs(vp2 - vp1) <= halfLsb && std::fabs(vp3 - vp2) <= halfLsb)
								{
									signedJump = vp1 - vm1;
									matched = true;
								}
							}
							if (!matched)
								continue;
							const double aj = std::fabs(signedJump);
							if (aj > minBandJump && aj <= maxBandJump)
							{
								if (signedJump > 0.0)
								{
									++posCnt;
									posSum += aj;
									if (aj < posMin) posMin = aj;
									if (aj > posMax) posMax = aj;
								}
								else
								{
									++negCnt;
									negSum += aj;
									if (aj < negMin) negMin = aj;
									if (aj > negMax) negMax = aj;
								}
							}
						}
						if (posCnt >= 2 && posMax <= 2.0 * posMin)
						{
							cellJumpSum += posSum;
							cellJumpCnt += static_cast<size_t>(posCnt);
						}
						if (negCnt >= 2 && negMax <= 2.0 * negMin)
						{
							cellJumpSum += negSum;
							cellJumpCnt += static_cast<size_t>(negCnt);
						}
					}

					// Vertical scanlines inside cell: require >= 2 same-sign consistent 3-px-plateau steps per column.
					const size_t stride = static_cast<size_t>(w);
					for (int x = x0; x < x1; ++x)
					{
						int posCnt = 0, negCnt = 0;
						double posSum = 0.0, posMin = maxBandJump, posMax = 0.0;
						double negSum = 0.0, negMin = maxBandJump, negMax = 0.0;
						for (int y = y0; y < y1; ++y)
						{
							if (y < 3 || y + 2 >= h)
								continue;
							const size_t idx = static_cast<size_t>(y) * stride + static_cast<size_t>(x);
							const double vm3 = curY[idx - 3 * stride];
							const double vm2 = curY[idx - 2 * stride];
							const double vm1 = curY[idx - stride];
							const double v0  = curY[idx];
							const double vp1 = curY[idx + stride];
							const double vp2 = curY[idx + 2 * stride];
							const bool leftFlat = (std::fabs(vm1 - vm2) <= halfLsb && std::fabs(vm2 - vm3) <= halfLsb);
							if (!leftFlat)
								continue;
							double signedJump = 0.0;
							bool matched = false;
							if (std::fabs(vp1 - v0) <= halfLsb && std::fabs(vp2 - vp1) <= halfLsb)
							{
								signedJump = v0 - vm1;
								matched = true;
							}
							else if (y + 3 < h)
							{
								const double vp3 = curY[idx + 3 * stride];
								const bool monoMid = ((v0 - vm1) * (vp1 - v0) >= 0.0);
								if (monoMid && std::fabs(vp2 - vp1) <= halfLsb && std::fabs(vp3 - vp2) <= halfLsb)
								{
									signedJump = vp1 - vm1;
									matched = true;
								}
							}
							if (!matched)
								continue;
							const double aj = std::fabs(signedJump);
							if (aj > minBandJump && aj <= maxBandJump)
							{
								if (signedJump > 0.0)
								{
									++posCnt;
									posSum += aj;
									if (aj < posMin) posMin = aj;
									if (aj > posMax) posMax = aj;
								}
								else
								{
									++negCnt;
									negSum += aj;
									if (aj < negMin) negMin = aj;
									if (aj > negMax) negMax = aj;
								}
							}
						}
						if (posCnt >= 2 && posMax <= 2.0 * posMin)
						{
							cellJumpSum += posSum;
							cellJumpCnt += static_cast<size_t>(posCnt);
						}
						if (negCnt >= 2 && negMax <= 2.0 * negMin)
						{
							cellJumpSum += negSum;
							cellJumpCnt += static_cast<size_t>(negCnt);
						}
					}
				}

				CodingGridCell& cell = out.cells[cIdx];
				const double stepEst = (cellJumpCnt > 0) ? (cellJumpSum / static_cast<double>(cellJumpCnt)) : 0.0;
				if (pxCnt > 0)
				{
					const double invCnt = 1.0 / static_cast<double>(pxCnt);
					if (prev1Y != nullptr && (copyDiff1 * invCnt) <= halfLsb)
					{
						cell.copyPrev1 = true;
						++copy1Count;
					}
					if (prev2Y != nullptr && (copyDiff2 * invCnt) <= halfLsb)
					{
						cell.copyPrev2 = true;
						++copy2Count;
					}
				}
				cell.stepDelta = stepEst;
				cell.boundaryRatio = 1.0; // Strictly grid-free: no 8-px boundary ratio claim
				cellSteps.push_back(stepEst);
				sumStep += stepEst;
				if (stepEst > maxStep)
					maxStep = stepEst;
			}
		}

		if (numCells > 0)
		{
			const double invCells = 1.0 / static_cast<double>(numCells);
			out.stepMean = sumStep * invCells;
			out.stepP90 = RobustStats::Quantile(cellSteps, 0.90, RobustStats::RankRule::NearestRank);
			out.stepMax = maxStep;
			out.exactCopyFracPrev1 = static_cast<double>(copy1Count) * invCells;
			out.exactCopyFracPrev2 = static_cast<double>(copy2Count) * invCells;
			out.pictureScore = RampMath::Clamp01(1.0 / (1.0 + out.stepMean / (std::max)(depthScale, kRoleNumFloor)));
			out.detectedPeriodX = 0;
			out.detectedPeriodY = 0;
			out.valid = true;
		}
		return out;
	}

	void A2ePriorHistory::Reset()
	{
		history_.clear();
		elapsedSec_ = 0.0;
		hasFrozenPrior_ = false;
		frozenPrior_ = EmpiricalOwnErrorPrior{};
	}

	EmpiricalOwnErrorPrior A2ePriorHistory::ApplyCapAndRecord(
		const EmpiricalOwnErrorPrior& candidate,
		QualityPattern::FrameRole role,
		double sourceHz,
		bool freezeDiscontinuity,
		bool resetOnCut,
		bool freezeClock)
	{
		EmpiricalOwnErrorPrior out = candidate;
		const double hz = (std::isfinite(sourceHz) && sourceHz > 0.0) ? sourceHz : kDefaultSourceHz;
		const double dtSec = 1.0 / hz;

		if (resetOnCut)
		{
			Reset();
			out.frozenOnDiscontinuity = true;
			return out;
		}

		if (!freezeClock)
			elapsedSec_ += dtSec;

		// Prune entries older than kA2eHistoryHorizonSec (strictly in source seconds).
		while (!history_.empty() && (elapsedSec_ - history_.front().timeSec) > kA2eHistoryHorizonSec)
			history_.pop_front();

		if (freezeDiscontinuity)
		{
			out.frozenOnDiscontinuity = true;
			if (!out.valid && hasFrozenPrior_ && frozenPrior_.valid)
			{
				out = frozenPrior_;
				out.frozenOnDiscontinuity = true;
				out.heldFromHistory = true;
				return out;
			}
			if (hasFrozenPrior_ && frozenPrior_.valid && out.valid)
			{
				for (int b = 0; b < 3; ++b)
				{
					for (int c = 0; c < kA2eActivityClasses; ++c)
					{
						const double refU = frozenPrior_.ForBandClass(b, c);
						if (refU > kRoleNumFloor && out.U[b][c] > kA2eOverEstimateCapFactor * refU)
						{
							out.U[b][c] = kA2eOverEstimateCapFactor * refU;
							out.cappedByHistory = true;
						}
					}
				}
			}
			return out;
		}

		// UPG-HIGH-5: On one-sided frames (K = 1, carry off) where candidate has no A1 pairs (`!out.valid`),
		// hold the rolling median of recent same-role frames (or all recent frames / frozenPrior_ within horizon)
		// so one-sided frames never collapse to 1-LSB! Do NOT push the held copy back into history_.
		if (!out.valid)
		{
			EmpiricalOwnErrorPrior held;
			bool anyHeld = false;
			for (int b = 0; b < 3; ++b)
			{
				for (int c = 0; c < kA2eActivityClasses; ++c)
				{
					std::vector<double> sameRoleVals;
					std::vector<double> anyRoleVals;
					for (const Entry& e : history_)
					{
						if (!e.prior.valid || e.prior.cellCount[b][c] == 0)
							continue;
						const double v = e.prior.ForBandClass(b, c);
						anyRoleVals.push_back(v);
						if (role != QualityPattern::FrameRole::Unknown &&
						    e.role != QualityPattern::FrameRole::Unknown &&
						    e.role == role)
						{
							sameRoleVals.push_back(v);
						}
					}
					const std::vector<double>& src = !sameRoleVals.empty() ? sameRoleVals : anyRoleVals;
					if (!src.empty())
					{
						held.U[b][c] = (std::max)(0.0, RobustStats::Median(src, RobustStats::MedianRule::MeanOfMiddle));
						held.cellCount[b][c] = static_cast<uint32_t>(src.size());
						anyHeld = true;
					}
				}
			}
			if (anyHeld)
			{
				held.valid = true;
				held.heldFromHistory = true;
				return held;
			}
			if (hasFrozenPrior_ && frozenPrior_.valid && !history_.empty())
			{
				held = frozenPrior_;
				held.heldFromHistory = true;
				return held;
			}
			return out;
		}

		// Gather same-role recent entries (or all entries if role == Unknown) for robust median cap.
		for (int b = 0; b < 3; ++b)
		{
			for (int c = 0; c < kA2eActivityClasses; ++c)
			{
				std::vector<double> vals;
				vals.reserve(history_.size());
				for (const Entry& e : history_)
				{
					if (role != QualityPattern::FrameRole::Unknown &&
					    e.role != QualityPattern::FrameRole::Unknown &&
					    e.role != role)
					{
						continue;
					}
					if (e.prior.valid && e.prior.cellCount[b][c] > 0)
						vals.push_back(e.prior.ForBandClass(b, c));
				}
				if (vals.size() >= 2u)
				{
					const double med = RobustStats::Median(vals, RobustStats::MedianRule::MeanOfMiddle);
					const double cap = kA2eOverEstimateCapFactor * med;
					if (med > kRoleNumFloor && out.U[b][c] > cap)
					{
						out.U[b][c] = cap;
						out.cappedByHistory = true;
					}
				}
			}
		}

		history_.push_back(Entry{ elapsedSec_, role, out });
		frozenPrior_ = out;
		hasFrozenPrior_ = true;
		return out;
	}

	AlignedSharpnessSummary MeasureAlignedSharpnessFromCellEnergies(
		const std::vector<double>& curMidEnergy,
		const std::vector<double>& curFineEnergy,
		const std::vector<double>& prevWarpedMidEnergy,
		const std::vector<double>& prevWarpedFineEnergy,
		const std::vector<double>& motionVx,
		const std::vector<double>& motionVy,
		const std::vector<uint8_t>& motionValid,
		const std::vector<uint8_t>* focusFlaggedCells,
		const std::vector<double>* retainedGrainVar,
		int sourceBits,
		double exactCopyFracPrev1,
		double exactCopyFracPrev2,
		const std::vector<double>* revPrevMidEnergy,
		const std::vector<double>* revPrevFineEnergy,
		const std::vector<double>* revCurWarpedMidEnergy,
		const std::vector<double>* revCurWarpedFineEnergy,
		StandInRegistry* standIns)
	{
		AlignedSharpnessSummary out;
		out.exactCopyFracPrev1 = exactCopyFracPrev1;
		out.exactCopyFracPrev2 = exactCopyFracPrev2;
		const size_t n = curMidEnergy.size();
		if (n == 0 || curFineEnergy.size() != n ||
		    prevWarpedMidEnergy.size() != n || prevWarpedFineEnergy.size() != n ||
		    motionVx.size() != n || motionVy.size() != n || motionValid.size() != n ||
		    !(PeakCodeForBits(sourceBits) > 0.0))
		{
			return out;
		}

		const BandWhiteNoiseGains gains = ComputeBandWhiteNoiseGains();
		const double depthScale = DepthScale(sourceBits);
		const double baseQuantVar = (depthScale * depthScale) / 12.0;
		// Exact 0-dB SNR texture floor in the (M + H) band domain against 1-LSB quantization noise.
		const double textureFloor = 2.0 * (gains.mid + gains.fine) * baseQuantVar;

		const bool hasSymmetric = (revPrevMidEnergy != nullptr && revPrevFineEnergy != nullptr &&
		                           revCurWarpedMidEnergy != nullptr && revCurWarpedFineEnergy != nullptr &&
		                           revPrevMidEnergy->size() == n && revPrevFineEnergy->size() == n &&
		                           revCurWarpedMidEnergy->size() == n && revCurWarpedFineEnergy->size() == n);

		std::vector<double> logRatios;
		logRatios.reserve(n);
		for (size_t i = 0; i < n; ++i)
		{
			if (motionValid[i] == 0u)
				continue;
			if (focusFlaggedCells != nullptr && i < focusFlaggedCells->size() && (*focusFlaggedCells)[i] != 0u)
			{
				++out.focusAbstainedCells;
				continue;
			}
			const double cm = curMidEnergy[i];
			const double ch = curFineEnergy[i];
			const double pm = prevWarpedMidEnergy[i];
			const double ph = prevWarpedFineEnergy[i];
			const double vx = motionVx[i];
			const double vy = motionVy[i];
			if (!std::isfinite(cm) || !std::isfinite(ch) || !std::isfinite(pm) || !std::isfinite(ph) ||
			    !std::isfinite(vx) || !std::isfinite(vy))
			{
				if (standIns != nullptr)
					standIns->Engage(StandInKind::NonFiniteClosure, "MeasureAlignedSharpness non-finite cell energy");
				continue;
			}

			double grainLeakM = 0.0;
			double grainLeakH = 0.0;
			if (retainedGrainVar != nullptr && i < retainedGrainVar->size())
			{
				const double gv = (*retainedGrainVar)[i];
				if (std::isfinite(gv) && gv > 0.0)
				{
					grainLeakM = gv * gains.mid;
					grainLeakH = gv * gains.fine;
				}
			}

			const double eCurM = (std::max)(0.0, cm - grainLeakM);
			const double eCurH = (std::max)(0.0, ch - grainLeakH);
			const double eCur = eCurM + eCurH;

			const double betaHp = (std::max)(FineBandBicubicWarpVarianceGain(vx, vy), kRoleNumFloor);
			const double ePrevM = (std::max)(0.0, pm - grainLeakM);
			// Debias bicubic sub-pixel H-band warp attenuation so fractional pans do not bias r_t.
			const double ePrevH = (std::max)(0.0, (ph / betaHp) - grainLeakH);
			const double ePrev = ePrevM + ePrevH;

			if (eCur <= textureFloor || ePrev <= textureFloor)
				continue;

			double lr = std::log(eCur / ePrev);
			if (hasSymmetric)
			{
				const double rpm = (*revPrevMidEnergy)[i];
				const double rph = (*revPrevFineEnergy)[i];
				const double rcm = (*revCurWarpedMidEnergy)[i];
				const double rch = (*revCurWarpedFineEnergy)[i];
				if (std::isfinite(rpm) && std::isfinite(rph) && std::isfinite(rcm) && std::isfinite(rch))
				{
					const double eRevPrev = (std::max)(0.0, rpm - grainLeakM) + (std::max)(0.0, rph - grainLeakH);
					const double eRevCur = (std::max)(0.0, rcm - grainLeakM) + (std::max)(0.0, (rch / betaHp) - grainLeakH);
					if (eRevPrev > textureFloor && eRevCur > textureFloor)
					{
						// Symmetric average cancels residual kernel-shape attenuation identically.
						lr = 0.5 * (lr - std::log(eRevPrev / eRevCur));
					}
				}
			}

			if (std::isfinite(lr))
				logRatios.push_back(lr);
		}

		out.trustedCellCount = logRatios.size();
		if (!logRatios.empty())
		{
			out.relativeSharpnessR = RobustStats::Median(logRatios, RobustStats::MedianRule::MeanOfMiddle);
			out.valid = std::isfinite(out.relativeSharpnessR);
		}
		return out;
	}

	ForensicPeakV2Config ForensicPeakV2Config::FromConfig(const Config& cfg)
	{
		ForensicPeakV2Config c;
		c.enableForensicGopPeakV2 = cfg.enableForensicGopPeakV2;
		c.enableSkipGrainFreeze = cfg.enablePeakV2SkipGrainFreeze;
		c.enableAcSparsity = cfg.enablePeakV2AcSparsity;
		c.enableInnovationBidir = cfg.enablePeakV2InnovationBidir;
		c.enableCadenceLock = cfg.enablePeakV2CadenceLock;
		return c;
	}

	bool MeasureSkipGrainFreezeFraction(
		const double* curRawY,
		const double* prevWarpedRawY,
		int w,
		int h,
		const double* cellGrainVarP10g,
		double scalarGrainVar,
		int cellPx,
		int sourceBits,
		double& outFreezeFrac,
		size_t& outGrainActiveCells,
		const ActiveRect* activeRect,
		const uint8_t* trustedCellMask,
		int grainCellPx,
		size_t cellGrainVarCount,
		StandInRegistry* standIns)
	{
		outFreezeFrac = 0.0;
		outGrainActiveCells = 0;
		if (curRawY == nullptr || prevWarpedRawY == nullptr || w <= 0 || h <= 0)
			return false;
		if (!(PeakCodeForBits(sourceBits) > 0.0))
			return false;

		const int step = cellPx > 0 ? cellPx : kCanonicalBlockPx;
		const int effGrainCellPx = grainCellPx > 0 ? grainCellPx : step;
		const int cellsW = (w + step - 1) / step;
		const int cellsH = (h + step - 1) / step;
		const int gCellsW = (w + effGrainCellPx - 1) / effGrainCellPx;
		const int gCellsH = (h + effGrainCellPx - 1) / effGrainCellPx;
		const size_t expectedGCells = static_cast<size_t>(gCellsW) * static_cast<size_t>(gCellsH);
		const size_t effGCount = (cellGrainVarCount > 0) ? cellGrainVarCount : expectedGCells;
		const double dScale = DepthScale(sourceBits);
		const double baseQuantVar = (dScale * dScale) / 12.0;

		const int rx0 = (activeRect != nullptr && activeRect->IsValid(w, h)) ? activeRect->x0 : 0;
		const int ry0 = (activeRect != nullptr && activeRect->IsValid(w, h)) ? activeRect->y0 : 0;
		const int rx1 = (activeRect != nullptr && activeRect->IsValid(w, h)) ? activeRect->x1 : w;
		const int ry1 = (activeRect != nullptr && activeRect->IsValid(w, h)) ? activeRect->y1 : h;

		// Pillar-2 Speedup #1: Deterministic resolution-derived stride (4x4 cell + 2x2 px at 4K+ -> < 0.2 ms CPU;
		// 1x1 full evaluation at <= 1080p for exact synthetic & HD verification).
		const int64_t actArea = static_cast<int64_t>(rx1 - rx0) * static_cast<int64_t>(ry1 - ry0);
		const int cellStride = (actArea >= static_cast<int64_t>(kAuto4k60MinPixels)) ? 4 : ((actArea > 1920LL * 1080LL) ? 2 : 1);
		const int pxStride = (cellStride >= 4) ? 2 : 1;

		size_t activeCount = 0;
		size_t frozenCount = 0;
		bool reportedGrainOob = false;

		for (int cy = 0; cy < cellsH; cy += cellStride)
		{
			const int y0 = (std::max)(cy * step, ry0);
			const int y1 = (std::min)((cy + 1) * step, ry1);
			if (y0 >= y1)
				continue;
			for (int cx = 0; cx < cellsW; cx += cellStride)
			{
				const int x0 = (std::max)(cx * step, rx0);
				const int x1 = (std::min)((cx + 1) * step, rx1);
				if (x0 >= x1)
					continue;
				const size_t cIdx = static_cast<size_t>(cy) * static_cast<size_t>(cellsW) + static_cast<size_t>(cx);
				if (trustedCellMask != nullptr && trustedCellMask[cIdx] == 0)
					continue;

				// B1 fix (P10-D6 dynamic grainCellPx mapping + strict bounds check -> zero OOB heap read at 4K!).
				double gVar = scalarGrainVar;
				if (cellGrainVarP10g != nullptr)
				{
					const int gcx = MapCellToGrainGrid(cx, step, effGrainCellPx);
					const int gcy = MapCellToGrainGrid(cy, step, effGrainCellPx);
					const size_t gIdx = static_cast<size_t>(gcy) * static_cast<size_t>(gCellsW) + static_cast<size_t>(gcx);
					if (gIdx < effGCount && gIdx < expectedGCells)
					{
						gVar = cellGrainVarP10g[gIdx];
					}
					else
					{
						if (!reportedGrainOob && standIns != nullptr)
						{
							standIns->Engage(StandInKind::GrainPriorOutOfRange, "MeasureSkipGrainFreezeFraction P10g buffer undersized; falling back to scalarGrainVar");
							reportedGrainOob = true;
						}
					}
				}
				if (!std::isfinite(gVar) || gVar <= baseQuantVar)
					continue;

				double sumD = 0.0;
				double sumD2 = 0.0;
				size_t cnt = 0;
				bool cellFinite = true;
				for (int y = y0; y < y1 && cellFinite; y += pxStride)
				{
					const size_t row = static_cast<size_t>(y) * static_cast<size_t>(w);
					for (int x = x0; x < x1; x += pxStride)
					{
						const double a = curRawY[row + static_cast<size_t>(x)];
						const double b = prevWarpedRawY[row + static_cast<size_t>(x)];
						if (!std::isfinite(a) || !std::isfinite(b))
						{
							cellFinite = false;
							break;
						}
						const double d = a - b;
						sumD += d;
						sumD2 += d * d;
						++cnt;
					}
				}
				if (!cellFinite || cnt < 4u)
					continue;

				const double invN = 1.0 / static_cast<double>(cnt);
				const double meanD = sumD * invN;
				const double varD = (std::max)(0.0, sumD2 * invN - meanD * meanD);
				++activeCount;
				// Exact -3 dB half-power threshold below independent-grain Var(g_t - g_{t-1}) = 2 * gVar:
				if (varD <= gVar)
					++frozenCount;
			}
		}

		outGrainActiveCells = activeCount;
		if (activeCount == 0)
			return false;
		outFreezeFrac = static_cast<double>(frozenCount) / static_cast<double>(activeCount);
		return std::isfinite(outFreezeFrac);
	}

	void FastOrthonormalDct8_1D(const double in[8], double out[8])
	{
		constexpr double kInvSqrt8 = 0.35355339059327376220; // 1 / sqrt(8)
		constexpr double kC1 = 0.49039264020161522456;       // 0.5 * cos(1 * pi / 16)
		constexpr double kC2 = 0.46193976625564337806;       // 0.5 * cos(2 * pi / 16)
		constexpr double kC3 = 0.41573480615127261854;       // 0.5 * cos(3 * pi / 16)
		constexpr double kC5 = 0.27778511650980111237;       // 0.5 * cos(5 * pi / 16)
		constexpr double kC6 = 0.19134171618254488586;       // 0.5 * cos(6 * pi / 16)
		constexpr double kC7 = 0.09754516100806413392;       // 0.5 * cos(7 * pi / 16)

		const double s0 = in[0] + in[7];
		const double s1 = in[1] + in[6];
		const double s2 = in[2] + in[5];
		const double s3 = in[3] + in[4];
		const double d0 = in[0] - in[7];
		const double d1 = in[1] - in[6];
		const double d2 = in[2] - in[5];
		const double d3 = in[3] - in[4];

		const double e0 = s0 + s3;
		const double e1 = s1 + s2;
		const double e2 = s1 - s2;
		const double e3 = s0 - s3;

		out[0] = kInvSqrt8 * (e0 + e1);
		out[4] = kInvSqrt8 * (e0 - e1);
		out[2] = kC2 * e3 + kC6 * e2;
		out[6] = kC6 * e3 - kC2 * e2;

		out[1] = kC1 * d0 + kC3 * d1 + kC5 * d2 + kC7 * d3;
		out[3] = kC3 * d0 - kC7 * d1 - kC1 * d2 - kC5 * d3;
		out[5] = kC5 * d0 - kC1 * d1 + kC7 * d2 + kC3 * d3;
		out[7] = kC7 * d0 - kC5 * d1 + kC3 * d2 - kC1 * d3;
	}

	bool MeasureCleanAcSparsityPi0(
		const double* curCleanY,
		int w,
		int h,
		int sourceBits,
		double& outSparsityPi0,
		size_t& outTexturedBlocks,
		const ActiveRect* activeRect,
		double scalarGrainVar)
	{
		outSparsityPi0 = 0.0;
		outTexturedBlocks = 0;
		if (curCleanY == nullptr || w < 8 || h < 8)
			return false;
		if (!(PeakCodeForBits(sourceBits) > 0.0))
			return false;

		const double dScale = DepthScale(sourceBits);
		const double halfLsb = 0.5 * dScale;
		const double effGrainVar = (std::isfinite(scalarGrainVar) && scalarGrainVar > 0.0) ? scalarGrainVar : 0.0;
		const double baseQuantVar = (dScale * dScale) / 12.0;
		const double minTexturedAcEnergy = 63.0 * (baseQuantVar + effGrainVar);

		const int rx0 = (activeRect != nullptr && activeRect->IsValid(w, h)) ? activeRect->x0 : 0;
		const int ry0 = (activeRect != nullptr && activeRect->IsValid(w, h)) ? activeRect->y0 : 0;
		const int rx1 = (activeRect != nullptr && activeRect->IsValid(w, h)) ? activeRect->x1 : w;
		const int ry1 = (activeRect != nullptr && activeRect->IsValid(w, h)) ? activeRect->y1 : h;

		// Pillar-2 Speedup #1: Fast 1D 8-pt butterfly + deterministic 4x4 block stride at 4K+ (< 0.25 ms CPU;
		// 1x1 full block sweep at <= 1080p for exact synthetic & HD testing).
		const int64_t actArea = static_cast<int64_t>(rx1 - rx0) * static_cast<int64_t>(ry1 - ry0);
		const int blkStep = (actArea >= static_cast<int64_t>(kAuto4k60MinPixels)) ? 32 : ((actArea > 1920LL * 1080LL) ? 16 : 8);

		size_t texturedBlocks = 0;
		uint64_t zeroedAcTotal = 0;

		double rowTmp[8][8];
		double colIn[8];
		double colOut[8];
		for (int by = ry0; by + 8 <= ry1; by += blkStep)
		{
			for (int bx = rx0; bx + 8 <= rx1; bx += blkStep)
			{
				bool blockFinite = true;
				for (int y = 0; y < 8 && blockFinite; ++y)
				{
					const double* srcRow = curCleanY + static_cast<size_t>(by + y) * static_cast<size_t>(w) + static_cast<size_t>(bx);
					for (int x = 0; x < 8; ++x)
					{
						if (!std::isfinite(srcRow[x]))
						{
							blockFinite = false;
							break;
						}
					}
					if (!blockFinite)
						break;
					FastOrthonormalDct8_1D(srcRow, rowTmp[y]);
				}
				if (!blockFinite)
					continue;

				double acEnergy = 0.0;
				uint64_t zeroAc = 0;
				for (int u = 0; u < 8; ++u)
				{
					for (int y = 0; y < 8; ++y)
						colIn[y] = rowTmp[y][u];
					FastOrthonormalDct8_1D(colIn, colOut);
					const int vStart = (u == 0) ? 1 : 0;
					for (int v = vStart; v < 8; ++v)
					{
						const double coeff = colOut[v];
						acEnergy += coeff * coeff;
						if (std::fabs(coeff) <= halfLsb)
							++zeroAc;
					}
				}

				if (acEnergy > minTexturedAcEnergy)
				{
					++texturedBlocks;
					zeroedAcTotal += zeroAc;
				}
			}
		}

		outTexturedBlocks = texturedBlocks;
		if (texturedBlocks == 0)
			return false;
		outSparsityPi0 = static_cast<double>(zeroedAcTotal) / (63.0 * static_cast<double>(texturedBlocks));
		return std::isfinite(outSparsityPi0);
	}

	bool MeasureCleanInnovationAndBidirAsymmetry(
		const double* curCleanY,
		const double* prevWarpedCleanY,
		const double* nextWarpedCleanY,
		int w,
		int h,
		int cellPx,
		int sourceBits,
		double& outInnovationRatio,
		double& outBidirAsymmetryRatio,
		bool& outHasBidir,
		size_t& outCellCount,
		const ActiveRect* activeRect,
		const uint8_t* trustedCellMask,
		double scalarGrainVar)
	{
		outInnovationRatio = 0.0;
		outBidirAsymmetryRatio = 0.0;
		outHasBidir = false;
		outCellCount = 0;
		if (curCleanY == nullptr || prevWarpedCleanY == nullptr || w <= 0 || h <= 0)
			return false;
		if (!(PeakCodeForBits(sourceBits) > 0.0))
			return false;

		const int step = cellPx > 0 ? cellPx : kCanonicalBlockPx;
		const int cellsW = (w + step - 1) / step;
		const int cellsH = (h + step - 1) / step;
		const double dScale = DepthScale(sourceBits);
		const double quantSigma = dScale / std::sqrt(12.0);
		if (!(quantSigma > 0.0))
			return false;
		const double grainFloor = (std::isfinite(scalarGrainVar) && scalarGrainVar > 0.0) ? scalarGrainVar : 0.0;

		const int rx0 = (activeRect != nullptr && activeRect->IsValid(w, h)) ? activeRect->x0 : 0;
		const int ry0 = (activeRect != nullptr && activeRect->IsValid(w, h)) ? activeRect->y0 : 0;
		const int rx1 = (activeRect != nullptr && activeRect->IsValid(w, h)) ? activeRect->x1 : w;
		const int ry1 = (activeRect != nullptr && activeRect->IsValid(w, h)) ? activeRect->y1 : h;

		// Pillar-2 Speedup #1: Deterministic resolution-derived 4x4 cell + 2x2 pixel stride at 4K+ (< 0.15 ms CPU).
		const int64_t actArea = static_cast<int64_t>(rx1 - rx0) * static_cast<int64_t>(ry1 - ry0);
		const int cellStride = (actArea >= static_cast<int64_t>(kAuto4k60MinPixels)) ? 4 : ((actArea > 1920LL * 1080LL) ? 2 : 1);
		const int pxStride = (cellStride >= 4) ? 2 : 1;

		std::vector<double> innovRatios;
		std::vector<double> bidirRatios;
		innovRatios.reserve((static_cast<size_t>(cellsW) * static_cast<size_t>(cellsH)) / static_cast<size_t>(cellStride * cellStride) + 16u);
		if (nextWarpedCleanY != nullptr)
			bidirRatios.reserve(innovRatios.capacity());

		for (int cy = 0; cy < cellsH; cy += cellStride)
		{
			const int y0 = (std::max)(cy * step, ry0);
			const int y1 = (std::min)((cy + 1) * step, ry1);
			if (y0 >= y1)
				continue;
			for (int cx = 0; cx < cellsW; cx += cellStride)
			{
				const int x0 = (std::max)(cx * step, rx0);
				const int x1 = (std::min)((cx + 1) * step, rx1);
				if (x0 >= x1)
					continue;
				const size_t cIdx = static_cast<size_t>(cy) * static_cast<size_t>(cellsW) + static_cast<size_t>(cx);
				if (trustedCellMask != nullptr && trustedCellMask[cIdx] == 0)
					continue;

				double sumPrev2 = 0.0;
				double sumNext2 = 0.0;
				double sumMid2 = 0.0;
				size_t cnt = 0;
				bool cellFinite = true;
				for (int y = y0; y < y1 && cellFinite; y += pxStride)
				{
					const size_t row = static_cast<size_t>(y) * static_cast<size_t>(w);
					for (int x = x0; x < x1; x += pxStride)
					{
						const size_t p = row + static_cast<size_t>(x);
						const double c = curCleanY[p];
						const double pv = prevWarpedCleanY[p];
						if (!std::isfinite(c) || !std::isfinite(pv))
						{
							cellFinite = false;
							break;
						}
						const double dp = c - pv;
						sumPrev2 += dp * dp;
						if (nextWarpedCleanY != nullptr)
						{
							const double nv = nextWarpedCleanY[p];
							if (!std::isfinite(nv))
							{
								cellFinite = false;
								break;
							}
							const double dn = c - nv;
							const double dm = c - 0.5 * (pv + nv);
							sumNext2 += dn * dn;
							sumMid2 += dm * dm;
						}
						++cnt;
					}
				}
				if (!cellFinite || cnt < 4u)
					continue;

				const double invN = 1.0 / static_cast<double>(cnt);
				// Pass 5 (Lever 4): Subtract exact uncorrelated noise floor (2*grainFloor on pairwise diffs,
				// 1.5*grainFloor on midpoint diff) to eliminate the sqrt(1.5/2.0)=0.866 fake valley bias on heavy grain.
				const double varPrevClean = (std::max)(0.0, sumPrev2 * invN - 2.0 * grainFloor);
				const double rmsPrev = std::sqrt(varPrevClean);
				innovRatios.push_back(rmsPrev / quantSigma);

				if (nextWarpedCleanY != nullptr)
				{
					const double varNextClean = (std::max)(0.0, sumNext2 * invN - 2.0 * grainFloor);
					const double varMidClean = (std::max)(0.0, sumMid2 * invN - 1.5 * grainFloor);
					const double rmsNext = std::sqrt(varNextClean);
					const double rmsMid = std::sqrt(varMidClean);
					const double avgSide = 0.5 * (rmsPrev + rmsNext);
					if (avgSide > quantSigma)
						bidirRatios.push_back(RampMath::Clamp01(rmsMid / avgSide));
				}
			}
		}

		outCellCount = innovRatios.size();
		if (innovRatios.empty())
			return false;
		outInnovationRatio = RobustStats::Median(innovRatios, RobustStats::MedianRule::MeanOfMiddle);
		if (!bidirRatios.empty())
		{
			outBidirAsymmetryRatio = RobustStats::Median(bidirRatios, RobustStats::MedianRule::MeanOfMiddle);
			outHasBidir = std::isfinite(outBidirAsymmetryRatio);
		}
		return std::isfinite(outInnovationRatio);
	}

	double NormalizeInnovationCue(double innovationRatio, double windowMedian)
	{
		if (!std::isfinite(innovationRatio) || innovationRatio <= 0.0)
			return 0.0;
		if (std::isfinite(windowMedian) && windowMedian > kRoleNumFloor)
			return RampMath::Clamp01(0.5 + 0.5 * std::tanh((innovationRatio / windowMedian) - 1.0));
		return RampMath::Clamp01(std::tanh(innovationRatio / kBlockingRatioSigma));
	}

	ForensicFrameSignals ComputeForensicFrameSignals(
		const ForensicPeakV2Config& cfg,
		const double* curRawY,
		const double* prevWarpedRawY,
		const double* curCleanY,
		const double* prevWarpedCleanY,
		const double* nextWarpedCleanY,
		int w,
		int h,
		const double* cellGrainVarP10g,
		double scalarGrainVar,
		int cellPx,
		int sourceBits,
		const ActiveRect* activeRect,
		const uint8_t* trustedCellMask,
		int grainCellPx,
		size_t cellGrainVarCount,
		StandInRegistry* standIns,
		double innovationWindowMedian)
	{
		ForensicFrameSignals sig;
		double scoreSum = 0.0;
		int cueCount = 0;

		if (cfg.enableSkipGrainFreeze)
		{
			sig.hasSkipGrainFreeze = MeasureSkipGrainFreezeFraction(
				curRawY, prevWarpedRawY, w, h, cellGrainVarP10g, scalarGrainVar, cellPx, sourceBits,
				sig.skipGrainFreezeFrac, sig.grainActiveCells, activeRect, trustedCellMask,
				grainCellPx, cellGrainVarCount, standIns);
			if (sig.hasSkipGrainFreeze)
			{
				scoreSum += RampMath::Clamp01(1.0 - sig.skipGrainFreezeFrac);
				++cueCount;
			}
		}

		if (cfg.enableAcSparsity)
		{
			sig.hasAcSparsity = MeasureCleanAcSparsityPi0(
				curCleanY, w, h, sourceBits, sig.acSparsityPi0, sig.texturedAcBlocks, activeRect, scalarGrainVar);
			if (sig.hasAcSparsity)
			{
				scoreSum += RampMath::Clamp01(1.0 - sig.acSparsityPi0);
				++cueCount;
			}
		}

		if (cfg.enableInnovationBidir)
		{
			sig.hasInnovation = MeasureCleanInnovationAndBidirAsymmetry(
				curCleanY, prevWarpedCleanY, nextWarpedCleanY, w, h, cellPx, sourceBits,
				sig.innovationResetRatio, sig.bidirAsymmetryRatio, sig.hasBidirAsymmetry,
				sig.innovationCells, activeRect, trustedCellMask, scalarGrainVar);
			if (sig.hasInnovation)
			{
				scoreSum += NormalizeInnovationCue(sig.innovationResetRatio, innovationWindowMedian);
				++cueCount;
			}
			if (sig.hasBidirAsymmetry)
			{
				scoreSum += RampMath::Clamp01(sig.bidirAsymmetryRatio);
				++cueCount;
			}
		}

		sig.activeCueCount = cueCount;
		if (cueCount > 0)
		{
			sig.compositePeakScore = RampMath::Clamp01(scoreSum / static_cast<double>(cueCount));
			sig.valid = std::isfinite(sig.compositePeakScore);
		}
		return sig;
	}

	void ForensicGopCadenceLock::ResetAll()
	{
		samples_.clear();
		uniqueFrameIndex_ = 0;
		lockedPeriod_ = 0;
		lockedPhase_ = -1;
		secondaryPhase_ = -1;
		lockSeparationZ_ = 0.0;
		postCutIFramePending_ = false;
		fadeSuspended_ = false;
		cutResetCount_ = 0;
		fadeSuspendCount_ = 0;
		flashSkipCount_ = 0;
		resyncResetCount_ = 0;
		pulldownRepeatSkipCount_ = 0;
	}

	void ForensicGopCadenceLock::OnHardCut()
	{
		samples_.clear();
		uniqueFrameIndex_ = 0;
		lockedPeriod_ = 0;
		lockedPhase_ = -1;
		secondaryPhase_ = -1;
		lockSeparationZ_ = 0.0;
		postCutIFramePending_ = true;
		fadeSuspended_ = false;
		++cutResetCount_;
	}

	void ForensicGopCadenceLock::OnResync()
	{
		samples_.clear();
		uniqueFrameIndex_ = 0;
		lockedPeriod_ = 0;
		lockedPhase_ = -1;
		secondaryPhase_ = -1;
		lockSeparationZ_ = 0.0;
		postCutIFramePending_ = false;
		fadeSuspended_ = false;
		++resyncResetCount_;
	}

	void ForensicGopCadenceLock::OnFade()
	{
		fadeSuspended_ = true;
		++fadeSuspendCount_;
	}

	void ForensicGopCadenceLock::OnFlash()
	{
		++uniqueFrameIndex_;
		++flashSkipCount_;
	}

	void ForensicGopCadenceLock::OnPulldownRepeat()
	{
		++pulldownRepeatSkipCount_;
	}

	uint64_t ForensicGopCadenceLock::PushUniqueFrame(double score, int sourceBits, bool& outWasPostCutSeed, double alignedSharpness)
	{
		fadeSuspended_ = false;
		const uint64_t assignedIdx = uniqueFrameIndex_;
		++uniqueFrameIndex_;
		outWasPostCutSeed = postCutIFramePending_ && (assignedIdx == 0);
		postCutIFramePending_ = false;

		if (std::isfinite(score))
		{
			const bool hasAligned = std::isfinite(alignedSharpness) && alignedSharpness >= 0.0;
			samples_.push_back(CadenceSample{
				assignedIdx,
				RampMath::Clamp01(score),
				hasAligned ? RampMath::Clamp01(alignedSharpness) : 0.0,
				hasAligned
			});
			if (samples_.size() > kMaxHistorySamples)
				samples_.pop_front();
			RecomputeLock(sourceBits);
		}
		return assignedIdx;
	}

	bool ForensicGopCadenceLock::IsSecondaryPeakPhase(uint64_t uniqueIdx) const
	{
		if (!IsLocked() || secondaryPhase_ < 0)
			return false;
		return static_cast<int>(uniqueIdx % static_cast<uint64_t>(lockedPeriod_)) == secondaryPhase_;
	}

	bool ForensicGopCadenceLock::IsPeakPhase(uint64_t uniqueIdx) const
	{
		if (!IsLocked())
			return false;
		const int ph = static_cast<int>(uniqueIdx % static_cast<uint64_t>(lockedPeriod_));
		return ph == lockedPhase_ || (secondaryPhase_ >= 0 && ph == secondaryPhase_);
	}

	void ForensicGopCadenceLock::RecomputeLock(int /*sourceBits*/)
	{
		// H3 fix: Cadence scores are already bit-depth scale-invariant dimensionless values in [0, 1].
		// Use a bit-depth-independent unitless floor (half-LSB of a 10-bit normalized score = 1 / 2048)
		// so 10-bit and 12-bit produce identical separation z-scores and lock decisions!
		constexpr double kCadenceScoreFloor = 1.0 / 2048.0;
		const double quantFloor = kCadenceScoreFloor;

		int bestPeriod = 0;
		int bestPhase = -1;
		int bestSecondaryPhase = -1;
		double bestZ = 0.0;

		for (int pi = 0; pi < kNumCandidatePeriods; ++pi)
		{
			const int P = kCandidatePeriods[pi];
			if (samples_.size() < static_cast<size_t>(2 * P))
				continue;

			double sumPhase[16] = {};
			int cntPhase[16] = {};
			double sumAligned[16] = {};
			int cntAligned[16] = {};
			int totalAligned = 0;
			for (const auto& s : samples_)
			{
				const int ph = static_cast<int>(s.uniqueIdx % static_cast<uint64_t>(P));
				sumPhase[ph] += s.score;
				++cntPhase[ph];
				if (s.hasAligned)
				{
					sumAligned[ph] += s.alignedScore;
					++cntAligned[ph];
					++totalAligned;
				}
			}

			int populatedBins = 0;
			int peakPh = -1;
			double peakMean = -1.0;
			for (int ph = 0; ph < P; ++ph)
			{
				if (cntPhase[ph] > 0)
					++populatedBins;
				if (cntPhase[ph] >= 2)
				{
					const double m = sumPhase[ph] / static_cast<double>(cntPhase[ph]);
					if (m > peakMean)
					{
						peakMean = m;
						peakPh = ph;
					}
				}
			}
			if (peakPh < 0 || populatedBins < P - 1)
				continue;

			double otherSum = 0.0;
			int otherCnt = 0;
			double alignedOtherSum = 0.0;
			int alignedOtherCnt = 0;
			for (int ph = 0; ph < P; ++ph)
			{
				if (ph != peakPh)
				{
					otherSum += sumPhase[ph];
					otherCnt += cntPhase[ph];
					alignedOtherSum += sumAligned[ph];
					alignedOtherCnt += cntAligned[ph];
				}
			}
			if (otherCnt < 2)
				continue;
			const double otherMean = otherSum / static_cast<double>(otherCnt);
			if (peakMean <= otherMean + quantFloor)
				continue;

			// Pass 4 Fix 3 Precision Gate: When AlignedSharpness observations are present,
			// require AlignedSharpness agreement (peak phase strictly sharper than non-peak phases)
			// before locking onto (P, peakPh) so spurious motion rhythms never falsely lock!
			const bool enforceAlignedGate = (totalAligned >= 2 * P) && (cntAligned[peakPh] >= 2) && (alignedOtherCnt >= 2);
			if (enforceAlignedGate)
			{
				const double alignedPeakMean = sumAligned[peakPh] / static_cast<double>(cntAligned[peakPh]);
				const double alignedOtherMean = alignedOtherSum / static_cast<double>(alignedOtherCnt);
				if (alignedPeakMean <= alignedOtherMean + quantFloor)
					continue;
			}

			double ssPeak = 0.0;
			double ssOther = 0.0;
			for (const auto& s : samples_)
			{
				const int ph = static_cast<int>(s.uniqueIdx % static_cast<uint64_t>(P));
				if (ph == peakPh)
				{
					const double d = s.score - peakMean;
					ssPeak += d * d;
				}
				else
				{
					const double d = s.score - otherMean;
					ssOther += d * d;
				}
			}
			const double varPeak = (cntPhase[peakPh] > 1) ? (ssPeak / static_cast<double>(cntPhase[peakPh] - 1)) : 0.0;
			const double varOther = (otherCnt > 1) ? (ssOther / static_cast<double>(otherCnt - 1)) : 0.0;
			const double se = std::sqrt(varPeak / static_cast<double>(cntPhase[peakPh]) + varOther / static_cast<double>(otherCnt));
			double z = (peakMean - otherMean) / (std::max)(se, quantFloor);

			// Optional 2-tier peak support for asymmetric/nested long Mini-GOPs (P >= 6, e.g. 3+5 period-8 or 8+8 period-16):
			// detect a statistically separated secondary peak phase strictly above remaining valley phases (>= halfway
			// from valley mean to primary peak mean, so mild RefB elevation on standard P=4 pyramids is never promoted),
			// and evaluate primary separation against the true valley set (L1: prevents secondary peak from penalizing P=8).
			int secPh = -1;
			if (P >= 6 && (bestPeriod == 0 || (P % bestPeriod) != 0))
			{
				int candSec = -1;
				double candSecMean = -1.0;
				for (int ph = 0; ph < P; ++ph)
				{
					if (ph != peakPh && cntPhase[ph] >= 2)
					{
						const double m = sumPhase[ph] / static_cast<double>(cntPhase[ph]);
						if (m > candSecMean)
						{
							candSecMean = m;
							candSec = ph;
						}
					}
				}
				if (candSec >= 0)
				{
					double valSum = 0.0;
					int valCnt = 0;
					double alignedValSum = 0.0;
					int alignedValCnt = 0;
					for (int ph = 0; ph < P; ++ph)
					{
						if (ph != peakPh && ph != candSec)
						{
							valSum += sumPhase[ph];
							valCnt += cntPhase[ph];
							alignedValSum += sumAligned[ph];
							alignedValCnt += cntAligned[ph];
						}
					}
					if (valCnt >= 2)
					{
						const double valMean = valSum / static_cast<double>(valCnt);
						bool secAlignedOk = true;
						if (enforceAlignedGate && cntAligned[candSec] >= 2 && alignedValCnt >= 2)
						{
							const double aSec = sumAligned[candSec] / static_cast<double>(cntAligned[candSec]);
							const double aVal = alignedValSum / static_cast<double>(alignedValCnt);
							secAlignedOk = (aSec > aVal + quantFloor);
						}
						if (secAlignedOk && candSecMean > valMean + quantFloor &&
						    (candSecMean - valMean) >= 0.5 * (peakMean - valMean))
						{
							double ssSec = 0.0, ssVal = 0.0;
							for (const auto& s : samples_)
							{
								const int ph = static_cast<int>(s.uniqueIdx % static_cast<uint64_t>(P));
								if (ph == candSec)
								{
									const double d = s.score - candSecMean;
									ssSec += d * d;
								}
								else if (ph != peakPh)
								{
									const double d = s.score - valMean;
									ssVal += d * d;
								}
							}
							const double varSec = (cntPhase[candSec] > 1) ? (ssSec / static_cast<double>(cntPhase[candSec] - 1)) : 0.0;
							const double varVal = (valCnt > 1) ? (ssVal / static_cast<double>(valCnt - 1)) : 0.0;
							const double seSec = std::sqrt(varSec / static_cast<double>(cntPhase[candSec]) + varVal / static_cast<double>(valCnt));
							const double zSec = (candSecMean - valMean) / (std::max)(seSec, quantFloor);
							if (zSec >= kMinLockSeparationZ)
							{
								secPh = candSec;
								const double seVal = std::sqrt(varPeak / static_cast<double>(cntPhase[peakPh]) + varVal / static_cast<double>(valCnt));
								const double zVsVal = (peakMean - valMean) / (std::max)(seVal, quantFloor);
								if (zVsVal > z)
									z = zVsVal;
							}
						}
					}
				}
			}

			if (z >= kMinLockSeparationZ)
			{

				// Prefer smallest fundamental period unless a longer period beats it by > 1 sigma.
				if (bestPeriod == 0 || z > bestZ + 1.0)
				{
					bestPeriod = P;
					bestPhase = peakPh;
					bestSecondaryPhase = secPh;
					bestZ = z;
				}
			}
		}

		lockedPeriod_ = bestPeriod;
		lockedPhase_ = bestPhase;
		secondaryPhase_ = bestSecondaryPhase;
		lockSeparationZ_ = bestZ;
	}

	ForensicFrameSignals GpuForensicSummaryHook::ToSignals(const ForensicPeakV2Config& cfg, double innovationWindowMedian) const
	{
		ForensicFrameSignals sig;
		if (!valid)
			return sig;
		double scoreSum = 0.0;
		int cueCount = 0;
		if (cfg.enableSkipGrainFreeze && std::isfinite(skipGrainFreezeFrac) && skipGrainFreezeFrac >= 0.0)
		{
			sig.skipGrainFreezeFrac = RampMath::Clamp01(skipGrainFreezeFrac);
			sig.hasSkipGrainFreeze = true;
			scoreSum += 1.0 - sig.skipGrainFreezeFrac;
			++cueCount;
		}
		if (cfg.enableAcSparsity && std::isfinite(acSparsityPi0) && acSparsityPi0 >= 0.0)
		{
			sig.acSparsityPi0 = RampMath::Clamp01(acSparsityPi0);
			sig.hasAcSparsity = true;
			scoreSum += 1.0 - sig.acSparsityPi0;
			++cueCount;
		}
		if (cfg.enableInnovationBidir && std::isfinite(innovationResetRatio) && innovationResetRatio >= 0.0)
		{
			sig.innovationResetRatio = innovationResetRatio;
			sig.hasInnovation = true;
			scoreSum += NormalizeInnovationCue(innovationResetRatio, innovationWindowMedian);
			++cueCount;
		}
		if (cfg.enableInnovationBidir && std::isfinite(bidirAsymmetryRatio) && bidirAsymmetryRatio >= 0.0)
		{
			sig.bidirAsymmetryRatio = RampMath::Clamp01(bidirAsymmetryRatio);
			sig.hasBidirAsymmetry = true;
			scoreSum += sig.bidirAsymmetryRatio;
			++cueCount;
		}
		sig.activeCueCount = cueCount;
		if (cueCount > 0)
		{
			sig.compositePeakScore = RampMath::Clamp01(scoreSum / static_cast<double>(cueCount));
			sig.valid = std::isfinite(sig.compositePeakScore);
		}
		return sig;
	}

	void FrameRoleEvidence::ApplyForensicSignals(const ForensicFrameSignals& sig)
	{
		if (!sig.valid)
			return;
		forensicPeakScore = sig.compositePeakScore;
		hasForensicScore = true;
		forensicActiveCueCount = sig.activeCueCount;
		if (sig.hasInnovation && std::isfinite(sig.innovationResetRatio) && sig.innovationResetRatio >= 0.0)
			rawInnovationRatio = sig.innovationResetRatio;
	}

	void FrameRoleEvidence::ApplyGpuForensicSummary(const ForensicPeakV2Config& cfg, double innovationWindowMedian)
	{
		const ForensicFrameSignals sig = gpuForensicSummary.ToSignals(cfg, innovationWindowMedian);
		if (sig.valid)
			ApplyForensicSignals(sig);
	}

	FrameRoleEvidence FrameRoleEvidence::FromCodingGrid(
		uint64_t seqId,
		const CodingGridSummary& grid,
		bool cutFlag,
		bool fadeFlag,
		int bits)
	{
		FrameRoleEvidence ev;
		ev.seq = seqId;
		ev.qualityScore = grid.pictureScore;
		ev.stepMean = grid.stepMean;
		ev.stepP90 = grid.stepP90;
		ev.stepMax = grid.stepMax;
		ev.periodX = grid.detectedPeriodX;
		ev.periodY = grid.detectedPeriodY;
		ev.exactCopyFracPrev1 = grid.exactCopyFracPrev1;
		ev.exactCopyFracPrev2 = grid.exactCopyFracPrev2;
		ev.isCut = cutFlag;
		ev.isFade = fadeFlag;
		ev.sourceBits = bits;
		return ev;
	}

	void AlignedSharpnessTracker::Reset()
	{
		runningSumS_ = 0.0;
		recentS_.clear();
	}

	FrameRoleEvidence AlignedSharpnessTracker::PushPairAndBuildEvidence(
		uint64_t seq,
		const AlignedSharpnessSummary& summary,
		const EmpiricalOwnErrorPrior* a2ePrior,
		bool isCut,
		bool isFade,
		int sourceBits,
		uint16_t bonusPeriodX,
		uint16_t bonusPeriodY)
	{
		FrameRoleEvidence ev;
		ev.seq = seq;
		ev.exactCopyFracPrev1 = summary.exactCopyFracPrev1;
		ev.exactCopyFracPrev2 = summary.exactCopyFracPrev2;
		ev.isCut = isCut;
		ev.isFade = isFade;
		ev.sourceBits = sourceBits;
		ev.periodX = bonusPeriodX;
		ev.periodY = bonusPeriodY;

		if (isCut)
		{
			Reset();
			ev.qualityScore = 0.5;
			return ev;
		}
		if (isFade)
		{
			ev.qualityScore = 0.5;
			return ev;
		}

		// Exact copies do not advance the running sharpness sum (zero drift on 3:2 pulldown repeats).
		const bool isCopy = (summary.exactCopyFracPrev1 >= kFullFrameCopyFrac) ||
		                    (summary.exactCopyFracPrev2 >= kFullFrameCopyFrac);
		if (!isCopy && summary.valid && std::isfinite(summary.relativeSharpnessR))
		{
			runningSumS_ += summary.relativeSharpnessR;
		}
		recentS_.push_back(runningSumS_);
		if (recentS_.size() > kMaxRunningWindow)
			recentS_.pop_front();

		// Remove sliding-window median from running sum S_t -> centered relative sharpness S_tilde.
		std::vector<double> winVec(recentS_.begin(), recentS_.end());
		const double medS = RobustStats::Median(winVec, RobustStats::MedianRule::MeanOfMiddle);
		double sTilde = runningSumS_ - medS;

		// Secondary role cue from A2e empirical own-error prior U_j (Plan Phase 1 item 2(a)):
		// Valleys have higher own error U; fold in stepMean/stepP90/stepMax from sqrt(U_total)
		// so QualityPattern::Record carries real own-error scale even on deblocked HEVC/AV1!
		if (a2ePrior != nullptr && a2ePrior->valid)
		{
			const double uFlat = a2ePrior->TotalForClass(0);
			const double uTex = a2ePrior->TotalForClass(1);
			const double rmsFlat = std::sqrt((std::max)(0.0, uFlat));
			const double rmsTex = std::sqrt((std::max)(0.0, uTex));
			ev.stepMean = 0.5 * (rmsFlat + rmsTex);
			ev.stepP90 = (std::max)(rmsFlat, rmsTex);
			ev.stepMax = ev.stepP90;
		}

		// Monotonic smooth bijection R -> (0, 1): 0.5 + 0.5 * tanh(sTilde) preserves exact ordering,
		// local maxima (Peaks), local minima (Valleys), and window rank!
		ev.qualityScore = RampMath::Clamp01(0.5 + 0.5 * std::tanh(sTilde));
		ev.alignedSharpnessScore = ev.qualityScore;
		ev.hasAlignedSharpness = summary.valid && !isCopy;
		return ev;
	}

	const char* AbstainReasonToken(AbstainReason r)
	{
		switch (r)
		{
		case AbstainReason::None: return "none";
		case AbstainReason::CutReset: return "cut reset";
		case AbstainReason::FadeActive: return "fade active";
		case AbstainReason::InsufficientWindow: return "insufficient window";
		case AbstainReason::LowRhythmContrast: return "low rhythm contrast";
		case AbstainReason::NonFiniteEvidence: return "non-finite evidence";
		case AbstainReason::FlashAbstained: return "flash abstained";
		case AbstainReason::ResyncReset: return "resync reset";
		case AbstainReason::Count: break;
		}
		return "unknown";
	}

	void TdV2FrameRoleDetector::SetLeadFrames(uint8_t leadFrames, std::vector<FrameRoleDecision>* flushedOut)
	{
		leadFrames_ = leadFrames > kMaxLeadFrames ? kMaxLeadFrames : leadFrames;
		if (flushedOut != nullptr && window_.size() > static_cast<size_t>(leadFrames_))
		{
			const size_t flushEnd = window_.size() - static_cast<size_t>(leadFrames_);
			for (size_t i = 0; i < flushEnd; ++i)
			{
				if (window_[i].emitted)
					continue;
				const size_t remAhead = window_.size() - 1 - i;
				const uint8_t availLead = (remAhead < static_cast<size_t>(kMaxLeadFrames))
					? static_cast<uint8_t>(remAhead)
					: kMaxLeadFrames;
				FrameRoleDecision fd = ClassifyTargetWithLead(i, window_[i].ev, availLead, /*forceProvisional=*/true);
				if (fd.produced)
					window_[i].emitted = true;
				flushedOut->push_back(std::move(fd));
			}
		}
	}

	void TdV2FrameRoleDetector::Reset()
	{
		for (const auto& entry : window_)
		{
			if (!entry.emitted)
				++droppedCount_;
		}
		window_.clear();
		cadenceLock_.ResetAll();
		innovationHistory_.clear();
		hasEmittedSeq_ = false;
		lastEmittedSeq_ = 0;
	}

	uint64_t TdV2FrameRoleDetector::AbstainCount(AbstainReason r) const
	{
		const size_t idx = static_cast<size_t>(r);
		return idx < abstainCounts_.size() ? abstainCounts_[idx] : 0;
	}

	FrameRoleDecision TdV2FrameRoleDetector::PushAndClassify(const FrameRoleEvidence& ev, StandInRegistry* standIns)
	{
		if (standIns != nullptr)
			standIns->Engage(StandInKind::P15FramePattern, leadFrames_ < 2 ? "causal provisional" : "lead-2 picture-only");

		FrameRoleDecision dec;
		dec.record.unit = QualityPattern::kUnitVersion;
		dec.record.seq = ev.seq;

		// Non-finite check (Rule 4: fail closed with visible abstain counter; also check invalid sourceBits).
		// Flush all earlier un-emitted buffered frames in strictly monotonic sequence order BEFORE emitting
		// the non-finite abstain record for `ev.seq` so buffered records are never emitted out of order.
		if (!std::isfinite(ev.qualityScore) || !std::isfinite(ev.stepMean) ||
		    !std::isfinite(ev.stepP90) || !std::isfinite(ev.stepMax) ||
		    !std::isfinite(ev.exactCopyFracPrev1) || !std::isfinite(ev.exactCopyFracPrev2) ||
		    (ev.hasForensicScore && !std::isfinite(ev.forensicPeakScore)) ||
		    PeakCodeForBits(ev.sourceBits) <= 0.0)
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::NonFiniteClosure, "TdV2FrameRoleDetector non-finite or invalid sourceBits");
			std::vector<FrameRoleDecision> pendingFlushed;
			for (size_t i = 0; i < window_.size(); ++i)
			{
				if (window_[i].emitted)
					continue;
				const size_t remAhead = window_.size() - 1 - i;
				const uint8_t availLead = (remAhead < static_cast<size_t>(kMaxLeadFrames))
					? static_cast<uint8_t>(remAhead)
					: kMaxLeadFrames;
				FrameRoleDecision fd = ClassifyTargetWithLead(i, window_[i].ev, availLead, /*forceProvisional=*/true);
				window_[i].emitted = true;
				pendingFlushed.push_back(std::move(fd));
			}
			Abstain(dec, AbstainReason::NonFiniteEvidence, ev.seq, leadFrames_, /*emitRecord=*/true);
			dec.flushedBeforeCut = std::move(pendingFlushed);
			return dec;
		}

		// s3.5 Resync / Discontinuity / Seek: full cold-start wipe of window & cadence lock
		// WITHOUT blindly seeding frame 0 as a confirmed I-frame! Takes precedence over isCut.
		if (ev.isResyncOrDiscontinuity)
		{
			std::vector<FrameRoleDecision> flushed;
			for (size_t i = 0; i < window_.size(); ++i)
			{
				if (window_[i].emitted)
					continue;
				const size_t remAhead = window_.size() - 1 - i;
				const uint8_t availLead = (remAhead < static_cast<size_t>(kMaxLeadFrames))
					? static_cast<uint8_t>(remAhead)
					: kMaxLeadFrames;
				FrameRoleDecision fd = ClassifyTargetWithLead(i, window_[i].ev, availLead, /*forceProvisional=*/true);
				window_[i].emitted = true;
				flushed.push_back(std::move(fd));
			}
			window_.clear();
			cadenceLock_.OnResync();
			innovationHistory_.clear();
			const bool emitNow = (leadFrames_ == 0);
			WindowEntry entry{};
			entry.ev = ev;
			entry.emitted = emitNow;
			if (forensicCfg_.enableForensicGopPeakV2 && forensicCfg_.enableCadenceLock && !ev.isFade && !ev.isFlash)
			{
				uint8_t cf = 0;
				if (ev.isPulldownRepeat || IsExactCopy(ev, cf))
				{
					cadenceLock_.OnPulldownRepeat();
				}
				else
				{
					RecordInnovationSample(ev);
					bool wasSeed = false;
					const double alignedSc = ev.hasAlignedSharpness ? ev.alignedSharpnessScore : -1.0;
					entry.uniqueIdx = cadenceLock_.PushUniqueFrame(EffectiveScore(ev), ev.sourceBits, wasSeed, alignedSc);
					entry.hasUniqueIdx = true;
					entry.isPostCutIFrameSeed = false; // NEVER seed on resync/seek
				}
			}
			window_.push_back(entry);
			if (emitNow)
			{
				hasEmittedSeq_ = true;
				lastEmittedSeq_ = ev.seq;
			}
			Abstain(dec, AbstainReason::ResyncReset, ev.seq, leadFrames_, emitNow);
			dec.flushedBeforeCut = std::move(flushed);
			return dec;
		}

		// Cut immediately flushes ALL un-emitted pre-cut frames in sequence order (with available reduced lead,
		// marked provisional) into `dec.flushedBeforeCut` BEFORE clearing the temporal window so peaks are NEVER
		// bridged across cuts and pending records are NEVER silently dropped!
		// When leadFrames_ > 0, the cut frame stays buffered as the new post-cut anchor and is NOT
		// emitted prematurely (produced = false), preventing duplicate seq emission when lead frames arrive.
		if (ev.isCut)
		{
			std::vector<FrameRoleDecision> flushed;
			for (size_t i = 0; i < window_.size(); ++i)
			{
				if (window_[i].emitted)
					continue;
				const size_t remAhead = window_.size() - 1 - i;
				const uint8_t availLead = (remAhead < static_cast<size_t>(kMaxLeadFrames))
					? static_cast<uint8_t>(remAhead)
					: kMaxLeadFrames;
				FrameRoleDecision fd = ClassifyTargetWithLead(i, window_[i].ev, availLead, /*forceProvisional=*/true);
				window_[i].emitted = true;
				flushed.push_back(std::move(fd));
			}
			window_.clear();
			cadenceLock_.OnHardCut();
			innovationHistory_.clear();

			const bool emitNow = (leadFrames_ == 0);
			WindowEntry entry{};
			entry.ev = ev;
			entry.emitted = emitNow;
			if (forensicCfg_.enableForensicGopPeakV2 && forensicCfg_.enableCadenceLock && !ev.isFade && !ev.isFlash)
			{
				uint8_t cf = 0;
				if (ev.isPulldownRepeat || IsExactCopy(ev, cf))
				{
					cadenceLock_.OnPulldownRepeat();
				}
				else
				{
					RecordInnovationSample(ev);
					bool wasSeed = false;
					const double alignedSc = ev.hasAlignedSharpness ? ev.alignedSharpnessScore : -1.0;
					entry.uniqueIdx = cadenceLock_.PushUniqueFrame(EffectiveScore(ev), ev.sourceBits, wasSeed, alignedSc);
					entry.hasUniqueIdx = true;
					entry.isPostCutIFrameSeed = wasSeed;
				}
			}
			window_.push_back(entry);

			// Pass 3B U7 post-cut I-frame seeding when causal (leadFrames_ == 0): emit frame 0 immediately as Peak!
			if (emitNow && entry.isPostCutIFrameSeed)
			{
				FrameRoleDecision seedDec = ClassifyTargetWithLead(0, window_[0].ev, 0, /*forceProvisional=*/true);
				seedDec.flushedBeforeCut = std::move(flushed);
				return seedDec;
			}

			if (emitNow)
			{
				hasEmittedSeq_ = true;
				lastEmittedSeq_ = ev.seq;
			}
			Abstain(dec, AbstainReason::CutReset, ev.seq, leadFrames_, emitNow);
			dec.flushedBeforeCut = std::move(flushed);
			return dec;
		}

		// Feed Pass 3B cadence lock & s3.5 event counters for arriving frame.
		WindowEntry newEntry{};
		newEntry.ev = ev;
		newEntry.emitted = false;
		if (ev.isFlash)
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::FlashFrameAbstained, "P4 flash abstained in TdV2FrameRoleDetector");
			cadenceLock_.OnFlash();
		}
		else if (ev.isFade)
		{
			if (forensicCfg_.enableForensicGopPeakV2 && standIns != nullptr)
				standIns->Engage(StandInKind::CadenceSuspendedFade, "U7 fade suspended forensic cadence lock");
			cadenceLock_.OnFade();
		}
		else
		{
			uint8_t copyFlags = 0;
			if (ev.isPulldownRepeat || IsExactCopy(ev, copyFlags))
			{
				cadenceLock_.OnPulldownRepeat();
			}
			else if (forensicCfg_.enableForensicGopPeakV2 && forensicCfg_.enableCadenceLock)
			{
				RecordInnovationSample(ev);
				bool wasSeed = false;
				const double alignedSc = ev.hasAlignedSharpness ? ev.alignedSharpnessScore : -1.0;
				newEntry.uniqueIdx = cadenceLock_.PushUniqueFrame(EffectiveScore(ev), ev.sourceBits, wasSeed, alignedSc);
				newEntry.hasUniqueIdx = true;
				newEntry.isPostCutIFrameSeed = wasSeed;
			}
		}

		window_.push_back(newEntry);
		if (window_.size() > kMaxWindowFrames)
		{
			if (!window_.front().emitted)
				++droppedCount_;
			window_.pop_front();
		}

		// Need at least leadFrames_ + 1 frames in window to emit the target frame at index (size - 1 - lead).
		// While warming up, produced = false so ev.seq is never emitted twice.
		if (window_.size() <= static_cast<size_t>(leadFrames_))
		{
			return Abstain(dec, AbstainReason::InsufficientWindow, ev.seq, leadFrames_, /*emitRecord=*/false);
		}

		const size_t targetIdx = window_.size() - 1 - static_cast<size_t>(leadFrames_);

		// Flush any stranded earlier un-emitted frames (e.g., after SetLeadFrames(higher -> lower) without flushedOut)
		// in sequence order before classifying targetIdx so pending records are never stranded or dropped on eviction.
		std::vector<FrameRoleDecision> pendingFlushed;
		for (size_t i = 0; i < targetIdx; ++i)
		{
			if (window_[i].emitted)
				continue;
			const size_t remAhead = window_.size() - 1 - i;
			const uint8_t availLead = static_cast<uint8_t>((std::min)(static_cast<size_t>(kMaxLeadFrames), remAhead));
			FrameRoleDecision fd = ClassifyTargetWithLead(i, window_[i].ev, availLead, /*forceProvisional=*/true);
			if (fd.produced)
				window_[i].emitted = true;
			pendingFlushed.push_back(std::move(fd));
		}

		// Never duplicate an already-emitted entry (e.g., after ClassifyLatestCausal() or SetLeadFrames(0 -> 2)).
		if (window_[targetIdx].emitted)
		{
			Abstain(dec, AbstainReason::InsufficientWindow, window_[targetIdx].ev.seq, leadFrames_, /*emitRecord=*/false);
			dec.flushedBeforeCut = std::move(pendingFlushed);
			return dec;
		}

		FrameRoleDecision outDec = ClassifyTarget(targetIdx, window_[targetIdx].ev);
		if (outDec.produced)
			window_[targetIdx].emitted = true;
		outDec.flushedBeforeCut = std::move(pendingFlushed);
		return outDec;
	}

	std::vector<FrameRoleDecision> TdV2FrameRoleDetector::FlushEndOfStream(StandInRegistry* standIns)
	{
		if (standIns != nullptr)
			standIns->Engage(StandInKind::P15FramePattern, "end-of-stream provisional flush");
		std::vector<FrameRoleDecision> out;
		for (size_t i = 0; i < window_.size(); ++i)
		{
			if (window_[i].emitted)
				continue;
			const size_t remAhead = window_.size() - 1 - i;
			const uint8_t availLead = static_cast<uint8_t>((std::min)(static_cast<size_t>(kMaxLeadFrames), remAhead));
			FrameRoleDecision fd = ClassifyTargetWithLead(i, window_[i].ev, availLead, /*forceProvisional=*/true);
			window_[i].emitted = true;
			out.push_back(std::move(fd));
		}
		return out;
	}

	FrameRoleDecision TdV2FrameRoleDetector::ClassifyLatestCausal(StandInRegistry* standIns)
	{
		if (standIns != nullptr)
			standIns->Engage(StandInKind::P15FramePattern, "causal provisional");
		FrameRoleDecision dec;
		dec.record.unit = QualityPattern::kUnitVersion;
		if (window_.empty())
			return Abstain(dec, AbstainReason::InsufficientWindow, 0, 0, /*emitRecord=*/false);
		const size_t idx = window_.size() - 1;
		std::vector<FrameRoleDecision> pendingFlushed;
		for (size_t i = 0; i < idx; ++i)
		{
			if (window_[i].emitted)
				continue;
			const size_t remAhead = window_.size() - 1 - i;
			const uint8_t availLead = static_cast<uint8_t>((std::min)(static_cast<size_t>(kMaxLeadFrames), remAhead));
			FrameRoleDecision fd = ClassifyTargetWithLead(i, window_[i].ev, availLead, /*forceProvisional=*/true);
			window_[i].emitted = true;
			pendingFlushed.push_back(std::move(fd));
		}
		if (window_[idx].emitted)
		{
			Abstain(dec, AbstainReason::InsufficientWindow, window_[idx].ev.seq, 0, /*emitRecord=*/false);
			dec.flushedBeforeCut = std::move(pendingFlushed);
			return dec;
		}
		FrameRoleDecision fd = ClassifyTargetWithLead(idx, window_[idx].ev, 0, /*forceProvisional=*/true);
		if (fd.produced)
			window_[idx].emitted = true;
		fd.flushedBeforeCut = std::move(pendingFlushed);
		return fd;
	}

	void TdV2FrameRoleDetector::RecordInnovationSample(const FrameRoleEvidence& e)
	{
		double rawInnov = -1.0;
		if (std::isfinite(e.rawInnovationRatio) && e.rawInnovationRatio > 0.0)
			rawInnov = e.rawInnovationRatio;
		else if (e.gpuForensicSummary.valid && std::isfinite(e.gpuForensicSummary.innovationResetRatio) &&
		         e.gpuForensicSummary.innovationResetRatio > 0.0)
			rawInnov = e.gpuForensicSummary.innovationResetRatio;
		if (rawInnov > 0.0)
		{
			innovationHistory_.push_back(rawInnov);
			if (innovationHistory_.size() > ForensicGopCadenceLock::kMaxHistorySamples)
				innovationHistory_.pop_front();
		}
	}

	double TdV2FrameRoleDetector::CurrentInnovationMedian() const
	{
		if (innovationHistory_.empty())
			return 0.0;
		std::vector<double> tmp(innovationHistory_.begin(), innovationHistory_.end());
		const double med = RobustStats::Median(tmp, RobustStats::MedianRule::MeanOfMiddle);
		return (std::isfinite(med) && med > kRoleNumFloor) ? med : 0.0;
	}

	double TdV2FrameRoleDetector::EffectiveScore(const FrameRoleEvidence& e) const
	{
		if (forensicCfg_.enableForensicGopPeakV2)
		{
			const double innovMed = CurrentInnovationMedian();
			if (e.hasForensicScore && std::isfinite(e.forensicPeakScore))
			{
				double sc = RampMath::Clamp01(e.forensicPeakScore);
				// Pass 4 Fix 3: Replace saturated single-frame tanh(r/3) innovation cue with
				// sliding-window-median-normalized innovation cue whenever raw innovation & cue count were supplied.
				if (innovMed > kRoleNumFloor && std::isfinite(e.rawInnovationRatio) && e.rawInnovationRatio > 0.0 &&
				    e.forensicActiveCueCount > 0)
				{
					const double oldCue = NormalizeInnovationCue(e.rawInnovationRatio, 0.0);
					const double newCue = NormalizeInnovationCue(e.rawInnovationRatio, innovMed);
					sc = RampMath::Clamp01(sc + (newCue - oldCue) / static_cast<double>(e.forensicActiveCueCount));
				}
				return sc;
			}
			if (e.gpuForensicSummary.valid)
			{
				const ForensicFrameSignals gSig = e.gpuForensicSummary.ToSignals(forensicCfg_, innovMed);
				if (gSig.valid)
					return RampMath::Clamp01(gSig.compositePeakScore);
			}
		}
		return RampMath::Clamp01(e.qualityScore);
	}

	void TdV2FrameRoleDetector::StampCadenceTelemetry(FrameRoleDecision& dec) const
	{
		if (forensicCfg_.enableForensicGopPeakV2 && forensicCfg_.enableCadenceLock)
		{
			dec.cadenceLocked = cadenceLock_.IsLocked();
			dec.lockedGopPeriod = cadenceLock_.LockedPeriod();
			dec.lockedGopPhase = cadenceLock_.LockedPhase();
			dec.lockedSecondaryPhase = cadenceLock_.SecondaryPhase();
		}
	}

	uint16_t TdV2FrameRoleDetector::ToQ88(double v)
	{
		if (!std::isfinite(v) || v <= 0.0)
			return 0;
		const double scaled = std::round(v * kQ88Scale);
		return scaled >= 65535.0 ? 65535u : static_cast<uint16_t>(scaled);
	}

	bool TdV2FrameRoleDetector::IsExactCopy(const FrameRoleEvidence& e, uint8_t& outFlags)
	{
		outFlags = 0;
		if (e.exactCopyFracPrev1 >= kFullFrameCopyFrac)
			outFlags |= QualityPattern::kCopyOfPrev1;
		if (e.exactCopyFracPrev2 >= kFullFrameCopyFrac)
			outFlags |= QualityPattern::kCopyOfPrev2;
		return outFlags != 0;
	}

	FrameRoleDecision TdV2FrameRoleDetector::Abstain(
		FrameRoleDecision& dec,
		AbstainReason reason,
		uint64_t seq,
		uint8_t leadUsed,
		bool emitRecord,
		bool forceProvisional)
	{
		const size_t idx = static_cast<size_t>(reason);
		if (idx < abstainCounts_.size())
			++abstainCounts_[idx];
		dec.abstain = reason;
		dec.produced = emitRecord;
		dec.record.unit = QualityPattern::kUnitVersion;
		dec.record.seq = seq;
		dec.record.role = static_cast<uint8_t>(QualityPattern::FrameRole::Unknown);
		dec.record.peakValley = static_cast<uint8_t>(QualityPattern::PeakValley::None);
		dec.record.leadUsed = leadUsed;
		dec.record.causal = (leadUsed == 0) ? 1u : 0u;
		if (forceProvisional || leadUsed < kMaxLeadFrames)
			dec.record.validityBits |= QualityPattern::kProvisional;
		StampCadenceTelemetry(dec);
		if (emitRecord)
		{
			hasEmittedSeq_ = true;
			lastEmittedSeq_ = seq;
		}
		return dec;
	}

	FrameRoleDecision TdV2FrameRoleDetector::ClassifyTarget(size_t targetIdx, const FrameRoleEvidence& target)
	{
		return ClassifyTargetWithLead(targetIdx, target, leadFrames_, false);
	}

	FrameRoleDecision TdV2FrameRoleDetector::ClassifyTargetWithLead(
		size_t targetIdx,
		const FrameRoleEvidence& target,
		uint8_t leadUsed,
		bool forceProvisional)
	{
		FrameRoleDecision dec;
		QualityPattern::Record& r = dec.record;
		r.unit = QualityPattern::kUnitVersion;
		r.seq = target.seq;
		r.leadUsed = leadUsed;
		r.causal = (leadUsed == 0) ? 1u : 0u;
		const double tScore = EffectiveScore(target);
		r.score = static_cast<float>(tScore);
		r.stepMean = ToQ88(target.stepMean);
		r.stepP90 = ToQ88(target.stepP90);
		r.stepMax = ToQ88(target.stepMax);
		r.gridPeriodX = target.periodX;
		r.gridPeriodY = target.periodY;
		r.validityBits = QualityPattern::kValidScore | QualityPattern::kValidSteps | QualityPattern::kValidCopy;
		if (target.periodX > 0 || target.periodY > 0)
			r.validityBits |= QualityPattern::kValidGrid;
		if (forceProvisional || leadUsed < kMaxLeadFrames)
			r.validityBits |= QualityPattern::kProvisional;
		StampCadenceTelemetry(dec);

		// s3.5 Flash active -> abstain cleanly without contaminating cadence lock or neighbors.
		if (target.isFlash)
		{
			return Abstain(dec, AbstainReason::FlashAbstained, target.seq, leadUsed, /*emitRecord=*/true, forceProvisional);
		}

		// Fade active -> abstain visibly rather than guessing peaks during a ramp.
		if (target.isFade)
		{
			return Abstain(dec, AbstainReason::FadeActive, target.seq, leadUsed, /*emitRecord=*/true, forceProvisional);
		}

		// Cadence repeat check (3:2 pulldown): ExactCopy MUST NEVER be promoted to Peak!
		uint8_t copyFlags = 0;
		if (target.isPulldownRepeat || IsExactCopy(target, copyFlags))
		{
			if (copyFlags == 0)
				copyFlags = QualityPattern::kCopyOfPrev1;
			r.exactCopyFlags = copyFlags;
			r.role = static_cast<uint8_t>(QualityPattern::FrameRole::ExactCopy);
			r.peakValley = static_cast<uint8_t>(QualityPattern::PeakValley::None);
			r.validityBits |= QualityPattern::kValidRole;
			dec.abstain = AbstainReason::None;
			dec.produced = true;
			hasEmittedSeq_ = true;
			lastEmittedSeq_ = target.seq;
			return dec;
		}

		// Pass 3B U7 post-cut I-frame seeding: frame 0 after a confirmed U7 hard cut is a high-prior I-frame anchor!
		const WindowEntry& targetEntry = window_[targetIdx];
		if (forensicCfg_.enableForensicGopPeakV2 && forensicCfg_.enableCadenceLock && targetEntry.isPostCutIFrameSeed)
		{
			r.role = static_cast<uint8_t>(QualityPattern::FrameRole::Peak);
			r.peakValley = static_cast<uint8_t>(QualityPattern::PeakValley::Peak);
			r.validityBits |= QualityPattern::kValidRole;
			dec.abstain = AbstainReason::None;
			dec.produced = true;
			dec.postCutIFrameSeeded = true;
			hasEmittedSeq_ = true;
			lastEmittedSeq_ = target.seq;
			return dec;
		}

		// Collect unique (non-ExactCopy, non-fade, non-flash) frames in window for ranking and neighbor comparison.
		std::vector<double> uniqueScores;
		uniqueScores.reserve(window_.size());
		double prevUniqueScore = 0.0;
		bool hasPrevUnique = false;
		double nextUniqueScore = 0.0;
		bool hasNextUnique = false;

		for (size_t i = 0; i < window_.size(); ++i)
		{
			const FrameRoleEvidence& we = window_[i].ev;
			if (we.isFade || we.isFlash)
				continue;
			uint8_t cf = 0;
			if (i != targetIdx && (we.isPulldownRepeat || IsExactCopy(we, cf)))
				continue;
			const double sc = EffectiveScore(we);
			uniqueScores.push_back(sc);
			if (i < targetIdx)
			{
				prevUniqueScore = sc;
				hasPrevUnique = true;
			}
			else if (i > targetIdx && !hasNextUnique)
			{
				nextUniqueScore = sc;
				hasNextUnique = true;
			}
		}

		// Need at least 2 unique frames in window (3 for full P15 peak/valley with both sides, 2 for causal P15c).
		const size_t minUnique = (leadUsed >= kMaxLeadFrames) ? 3u : 2u;
		if (uniqueScores.size() < minUnique)
		{
			return Abstain(dec, AbstainReason::InsufficientWindow, target.seq, leadUsed, /*emitRecord=*/true, forceProvisional);
		}

		// Compute rank (0 = highest score) and robust spread via U24 RobustStats.
		uint16_t betterCount = 0;
		double minSc = uniqueScores[0], maxSc = uniqueScores[0];
		for (double s : uniqueScores)
		{
			if (s > tScore + kRoleNumFloor)
				++betterCount;
			if (s < minSc) minSc = s;
			if (s > maxSc) maxSc = s;
		}
		r.rank = betterCount;
		r.windowFrames = static_cast<uint16_t>(uniqueScores.size());
		r.validityBits |= QualityPattern::kValidRank;

		// Normalized quantization floor on dimensionless [0, 1] qualityScore:
		// exact half-LSB rounding resolution of a [0, 1] signal quantized to `sourceBits` integer codes
		// (PeakCodeForBits = 2^bits - 1; 0.5 / peakCode ~= 4.89e-4 at 10-bit). Fail closed on invalid sourceBits.
		const double peakCode = PeakCodeForBits(target.sourceBits);
		if (!(peakCode > 0.0))
		{
			return Abstain(dec, AbstainReason::NonFiniteEvidence, target.seq, leadUsed, /*emitRecord=*/true, forceProvisional);
		}
		const double quantScoreFloor = 0.5 / peakCode;
		const double spread = maxSc - minSc;
		if (spread < 2.0 * quantScoreFloor)
		{
			return Abstain(dec, AbstainReason::LowRhythmContrast, target.seq, leadUsed, /*emitRecord=*/true, forceProvisional);
		}

		// Derive robust scale immune to bimodal/flat-bottom GOPs where MAD == 0 (e.g., I-B-B-P):
		//   - madSigma   = kMadToSigma * MAD (standard Gaussian MAD scale)
		//   - iqrSigma   = (Q75 - Q25) / (2 * Phi^-1(0.75)), 2 * Phi^-1(0.75) = 1.3489795003921634
		//   - rangeSigma = spread / 4.0 (standard 4-sigma 95% normal range rule)
		// Contrast margin = half standard error of the N-frame sliding window mean (0.5 * robustSigma / sqrt(N)),
		// floored by the half-LSB normalized score quantization floor `quantScoreFloor`.
		constexpr double kNormalIqrPerSigma = 1.3489795003921634;
		const double medScore = RobustStats::Median(uniqueScores, RobustStats::MedianRule::MeanOfMiddle);
		const double mad = RobustStats::MadAbout(uniqueScores, medScore, RobustStats::MedianRule::MeanOfMiddle);
		const double madSigma = RobustStats::kMadToSigma * mad;
		const double q25 = RobustStats::Quantile(uniqueScores, 0.25, RobustStats::RankRule::Interpolated);
		const double q75 = RobustStats::Quantile(uniqueScores, 0.75, RobustStats::RankRule::Interpolated);
		const double iqrSigma = (q75 - q25) / kNormalIqrPerSigma;
		const double rangeSigma = spread / 4.0;
		const double robustSigma = (std::max)(madSigma, (std::max)(iqrSigma, rangeSigma));
		const double windowStdErr = robustSigma / std::sqrt(static_cast<double>(uniqueScores.size()));
		const double margin = (std::max)(0.5 * windowStdErr, quantScoreFloor);

		bool isPeak = false;
		bool isValley = false;
		if (hasPrevUnique && hasNextUnique)
		{
			// Two-sided P15 peak/valley test:
			// - Peak strictly exceeds both unique neighbors by margin.
			// - Valley is strictly below both neighbors OR sits on a flat-bottom valley (e.g. I-B-B-P)
			//   where it is <= both neighbors (within margin) and strictly below at least one by margin.
			if (tScore > prevUniqueScore + margin && tScore > nextUniqueScore + margin)
			{
				isPeak = true;
			}
			else if ((tScore + margin < prevUniqueScore && tScore + margin < nextUniqueScore) ||
			         (tScore <= prevUniqueScore + margin && tScore <= nextUniqueScore + margin &&
			          (tScore + margin < prevUniqueScore || tScore + margin < nextUniqueScore)))
			{
				isValley = true;
			}
		}
		else if (hasPrevUnique && !hasNextUnique)
		{
			// Causal P15c (lead == 0): provisional peak if clearly above previous & median; valley if below both.
			if (tScore > prevUniqueScore + margin && tScore >= medScore)
				isPeak = true;
			else if (tScore + margin < prevUniqueScore && tScore <= medScore)
				isValley = true;
		}
		else if (!hasPrevUnique && hasNextUnique)
		{
			// Start of GOP right after reset: provisional peak if clearly above next & median.
			if (tScore > nextUniqueScore + margin && tScore >= medScore)
				isPeak = true;
			else if (tScore + margin < nextUniqueScore && tScore <= medScore)
				isValley = true;
		}

		// Pass 3B Mini-GOP (4/8/16) cadence lock promotion: when cadence is statistically locked (>= 2 sigma)
		// and this frame lands on the locked peak phase WITHOUT contradicting the window median (not a valley),
		// recover peaks whose single-frame contrast fell slightly below the sliding-window margin.
		if (!isPeak && !isValley &&
		    forensicCfg_.enableForensicGopPeakV2 && forensicCfg_.enableCadenceLock &&
		    targetEntry.hasUniqueIdx && cadenceLock_.IsPeakPhase(targetEntry.uniqueIdx) &&
		    tScore >= medScore - quantScoreFloor)
		{
			isPeak = true;
			dec.cadencePromotedPeak = true;
		}

		// Pass 5 (Lever 4): AlignedSharpness precision gate on individual ForensicPeakV2 peak promotions.
		// When alignedSharpnessScore is available for the sliding window, block false peak promotion on
		// motion/grain-spiked valleys that are strictly blurrier than the window's aligned-sharpness median.
		if (isPeak && forensicCfg_.enableForensicGopPeakV2 &&
		    target.hasAlignedSharpness && std::isfinite(target.alignedSharpnessScore))
		{
			std::vector<double> alignedScores;
			alignedScores.reserve(window_.size());
			for (size_t i = 0; i < window_.size(); ++i)
			{
				const FrameRoleEvidence& we = window_[i].ev;
				if (we.isFade || we.isFlash)
					continue;
				uint8_t cf = 0;
				if (i != targetIdx && (we.isPulldownRepeat || IsExactCopy(we, cf)))
					continue;
				if (we.hasAlignedSharpness && std::isfinite(we.alignedSharpnessScore))
					alignedScores.push_back(RampMath::Clamp01(we.alignedSharpnessScore));
			}
			if (alignedScores.size() >= 2u)
			{
				const double alignedMed = RobustStats::Median(alignedScores, RobustStats::MedianRule::MeanOfMiddle);
				if (RampMath::Clamp01(target.alignedSharpnessScore) + quantScoreFloor < alignedMed)
				{
					isPeak = false;
					dec.cadencePromotedPeak = false;
				}
			}
		}

		if (isPeak)
		{
			r.role = static_cast<uint8_t>(QualityPattern::FrameRole::Peak);
			r.peakValley = static_cast<uint8_t>(QualityPattern::PeakValley::Peak);
		}
		else if (isValley)
		{
			r.role = static_cast<uint8_t>(QualityPattern::FrameRole::NonReference);
			r.peakValley = static_cast<uint8_t>(QualityPattern::PeakValley::Valley);
		}
		else
		{
			r.role = static_cast<uint8_t>(QualityPattern::FrameRole::Reference);
			r.peakValley = static_cast<uint8_t>(QualityPattern::PeakValley::None);
		}

		r.validityBits |= QualityPattern::kValidRole;
		dec.abstain = AbstainReason::None;
		dec.produced = true;
		hasEmittedSeq_ = true;
		lastEmittedSeq_ = target.seq;
		return dec;
	}

} // namespace TdV2
