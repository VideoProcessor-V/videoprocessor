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
	constexpr size_t AlignedSharpnessTracker::kMaxRunningWindow;

	ForensicPeakV2Config ForensicPeakV2ConfigFromConfig(const Config& cfg)
	{
		ForensicPeakV2Config c;
		c.enableForensicGopPeakV2 = cfg.enableForensicGopPeakV2;
		c.enableSkipGrainFreeze = cfg.enablePeakV2SkipGrainFreeze;
		c.enableAcSparsity = cfg.enablePeakV2AcSparsity;
		c.enableInnovationBidir = cfg.enablePeakV2InnovationBidir;
		c.enableCadenceLock = cfg.enablePeakV2CadenceLock;
		return c;
	}

	FrameRoleEvidence EvidenceFromCodingGrid(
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
		currentGopEpoch_ = 0;
		hasFrozenPrior_ = false;
		frozenPrior_ = EmpiricalOwnErrorPrior{};
	}

	EmpiricalOwnErrorPrior A2ePriorHistory::ApplyCapAndRecord(
		const EmpiricalOwnErrorPrior& candidate,
		QualityPattern::FrameRole role,
		double sourceHz,
		bool freezeDiscontinuity,
		bool resetOnCut,
		bool freezeClock,
		bool isConfirmedPeak)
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

		// Fix 2.2.1: Increment GOP epoch strictly on confirmed Peak frames when not frozen on discontinuity/pulldown.
		if (!freezeDiscontinuity && !freezeClock && (role == QualityPattern::FrameRole::Peak || isConfirmedPeak))
			currentGopEpoch_ = (currentGopEpoch_ + 1u) & 0xFFFFu;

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
					std::vector<double> sameEpochSameRoleVals;
					std::vector<double> sameEpochAnyRoleVals;
					std::vector<double> sameRoleVals;
					std::vector<double> anyRoleVals;
					uint32_t targetHoldEpoch = currentGopEpoch_;
					bool hasCurrentEpoch = false;
					uint32_t latestPopEpoch = currentGopEpoch_;
					bool hasLatestPop = false;
					for (const Entry& e : history_)
					{
						if (!e.prior.valid || e.prior.cellCount[b][c] == 0)
							continue;
						if (e.gopEpoch == currentGopEpoch_)
							hasCurrentEpoch = true;
						latestPopEpoch = e.gopEpoch;
						hasLatestPop = true;
					}
					if (!hasCurrentEpoch && hasLatestPop)
						targetHoldEpoch = latestPopEpoch;
					for (const Entry& e : history_)
					{
						if (!e.prior.valid || e.prior.cellCount[b][c] == 0)
							continue;
						const double v = e.prior.ForBandClass(b, c);
						anyRoleVals.push_back(v);
						const bool roleMatch = (role != QualityPattern::FrameRole::Unknown &&
						                        e.role != QualityPattern::FrameRole::Unknown &&
						                        e.role == role);
						if (roleMatch)
							sameRoleVals.push_back(v);
						if (e.gopEpoch == targetHoldEpoch)
						{
							sameEpochAnyRoleVals.push_back(v);
							if (roleMatch)
								sameEpochSameRoleVals.push_back(v);
						}
					}
					const std::vector<double>& src = !sameEpochSameRoleVals.empty() ? sameEpochSameRoleVals
					                               : (!sameEpochAnyRoleVals.empty() ? sameEpochAnyRoleVals
					                               : (!sameRoleVals.empty() ? sameRoleVals : anyRoleVals));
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
				std::vector<double> sameEpochVals;
				std::vector<double> allVals;
				sameEpochVals.reserve(history_.size());
				allVals.reserve(history_.size());
				for (const Entry& e : history_)
				{
					if (role != QualityPattern::FrameRole::Unknown &&
					    e.role != QualityPattern::FrameRole::Unknown &&
					    e.role != role)
					{
						continue;
					}
					if (e.prior.valid && e.prior.cellCount[b][c] > 0)
					{
						const double v = e.prior.ForBandClass(b, c);
						allVals.push_back(v);
						if (e.gopEpoch == currentGopEpoch_)
							sameEpochVals.push_back(v);
					}
				}
				const std::vector<double>& vals = !sameEpochVals.empty() ? sameEpochVals : allVals;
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

		history_.push_back(Entry{ elapsedSec_, role, currentGopEpoch_, out });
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
		StandInRegistry* standIns,
		double hBandTopSigma,
		bool bilinearWarp,
		const std::vector<double>* prevOwnDiffVarM,
		const std::vector<double>* prevOwnDiffVarH,
		const std::vector<double>* prevRetainedGrainVar,
		const std::vector<uint16_t>* cellValidCounts)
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

		const double effTopSigma = ClampHBandTopSigma(hBandTopSigma);
		const BandWhiteNoiseGains gains = ComputeBandWhiteNoiseGains(effTopSigma);
		const double depthScale = DepthScale(sourceBits);
		const double baseQuantVar = (depthScale * depthScale) / 12.0;
		// Exact 0-dB SNR texture floors in M and H band domains against 1-LSB quantization noise.
		const double midTexFloor = 2.0 * gains.mid * baseQuantVar;
		const double fineTexFloor = 2.0 * gains.fine * baseQuantVar;

		const bool hasSymmetric = (revPrevMidEnergy != nullptr && revPrevFineEnergy != nullptr &&
		                           revCurWarpedMidEnergy != nullptr && revCurWarpedFineEnergy != nullptr &&
		                           revPrevMidEnergy->size() == n && revPrevFineEnergy->size() == n &&
		                           revCurWarpedMidEnergy->size() == n && revCurWarpedFineEnergy->size() == n);

		// Tight observable lower bound N_min_hat = max_j g_j <= N on pre-split grain variance across eligible cells:
		// when GrainSplit's Wiener dead zone crushes dark-shadow cells (f_i -> 0 => g_i = N * mean_i(f^2) -> 0),
		// max(0, frameMaxG - g_i) bounds the stripped grain variance whose dead-zone fold contaminates clean energy.
		double frameMaxCurG = 0.0;
		double frameMaxPrvG = 0.0;
		for (size_t i = 0; i < n; ++i)
		{
			if (motionValid[i] == 0u)
				continue;
			if (cellValidCounts != nullptr && i < cellValidCounts->size() && (*cellValidCounts)[i] == 0u)
				continue;
			if (focusFlaggedCells != nullptr && i < focusFlaggedCells->size() && (*focusFlaggedCells)[i] != 0u)
				continue;
			if (!std::isfinite(motionVx[i]) || !std::isfinite(motionVy[i]))
				continue;
			double gv = 0.0;
			if (retainedGrainVar != nullptr && i < retainedGrainVar->size())
			{
				const double rawGv = (*retainedGrainVar)[i];
				if (std::isfinite(rawGv) && rawGv > 0.0)
					gv = rawGv;
			}
			double pgv = gv;
			if (prevRetainedGrainVar != nullptr && i < prevRetainedGrainVar->size())
			{
				const double rawPgv = (*prevRetainedGrainVar)[i];
				pgv = (std::isfinite(rawPgv) && rawPgv > 0.0) ? rawPgv : 0.0;
			}
			if (gv > frameMaxCurG)
				frameMaxCurG = gv;
			if (pgv > frameMaxPrvG)
				frameMaxPrvG = pgv;
		}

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
			if (cellValidCounts != nullptr && i < cellValidCounts->size() && (*cellValidCounts)[i] == 0u)
				continue;

			double gv = 0.0;
			if (retainedGrainVar != nullptr && i < retainedGrainVar->size())
			{
				const double rawGv = (*retainedGrainVar)[i];
				if (std::isfinite(rawGv) && rawGv > 0.0)
					gv = rawGv;
			}
			double pgv = gv;
			if (prevRetainedGrainVar != nullptr && i < prevRetainedGrainVar->size())
			{
				const double rawPgv = (*prevRetainedGrainVar)[i];
				pgv = (std::isfinite(rawPgv) && rawPgv > 0.0) ? rawPgv : 0.0;
			}
			const double grainLeakM = gv * gains.mid;
			const double grainLeakH = gv * gains.fine;
			const double prevGrainLeakM = pgv * gains.mid;
			const double prevGrainLeakH = pgv * gains.fine;
			const double eCurM = (std::max)(0.0, cm - grainLeakM);
			const double eCurH = (std::max)(0.0, ch - grainLeakH);

			const double betaWhiteM = (std::max)(BandWarpVarianceGain(1, bilinearWarp, vx, vy, effTopSigma), 0.05);
			const double betaWhiteH = (std::max)(BandWarpVarianceGain(2, bilinearWarp, vx, vy, effTopSigma), 0.05);
			const double betaMp = SpectralBandWarpVarianceGain(
				1, bilinearWarp, vx, vy, eCurM, eCurH, midTexFloor, gains.mid, gains.fine, effTopSigma);
			const double betaHp = SpectralBandWarpVarianceGain(
				2, bilinearWarp, vx, vy, eCurM, eCurH, midTexFloor, gains.mid, gains.fine, effTopSigma);
			const double prevWarpedGrainM = betaWhiteM * prevGrainLeakM;
			const double prevWarpedGrainH = betaWhiteH * prevGrainLeakH;
			const double ePrevM = (std::max)(0.0, pm - prevWarpedGrainM) / betaMp;
			const double ePrevH = (std::max)(0.0, ph - prevWarpedGrainH) / betaHp;

			const double curFloorM = GrainSplitShrunkBandAdmissionFloor(midTexFloor, frameMaxCurG, gv, gains.mid);
			const double prvFloorM = GrainSplitShrunkBandAdmissionFloor(midTexFloor, frameMaxPrvG, pgv, gains.mid);
			const double curFloorH = GrainSplitShrunkBandAdmissionFloor(fineTexFloor, frameMaxCurG, gv, gains.fine);
			const double prvFloorH = GrainSplitShrunkBandAdmissionFloor(fineTexFloor, frameMaxPrvG, pgv, gains.fine);

			bool useM = (eCurM > curFloorM && ePrevM > prvFloorM);
			bool useH = (eCurH > curFloorH && ePrevH > prvFloorH);
			if (prevOwnDiffVarM != nullptr && prevOwnDiffVarH != nullptr &&
			    i < prevOwnDiffVarM->size() && i < prevOwnDiffVarH->size())
			{
				const double ownCkkM = (*prevOwnDiffVarM)[i];
				const double ownCkkH = (*prevOwnDiffVarH)[i];
				if (std::isfinite(ownCkkM) && std::isfinite(ownCkkH))
				{
					// PROD-09 + PROD-10: Band-separated 2-sigma cross-spectral coherence with partial-cell nEff scaling
					// so heavy dark H-band grain (large seH) never zeroes a clean, coherent M-band GOP sharpness step.
					const double cellCnt = (cellValidCounts != nullptr && i < cellValidCounts->size() && (*cellValidCounts)[i] > 0u)
						? static_cast<double>((*cellValidCounts)[i])
						: 256.0;
					const double nEffM = EffectiveSamplesForBand(1, cellCnt, effTopSigma);
					const double nEffH = EffectiveSamplesForBand(2, cellCnt, effTopSigma);
					const double dotM = 0.5 * (cm + pm - ownCkkM);
					const double dotH = 0.5 * (ch + ph - ownCkkH);
					const double seM = std::sqrt(((std::max)(0.0, cm) * (std::max)(0.0, pm)) / nEffM);
					const double seH = std::sqrt(((std::max)(0.0, ch) * (std::max)(0.0, ph)) / nEffH);
					useM = useM && (dotM > (std::max)(midTexFloor, 2.0 * seM));
					useH = useH && (dotH > (std::max)(fineTexFloor, 2.0 * seH));
				}
			}
			if (!useM && !useH)
				continue;

			const double deltaPrvToCurM = (std::max)(0.0, prevGrainLeakM - grainLeakM);
			const double deltaCurToPrvM = (std::max)(0.0, grainLeakM - prevGrainLeakM);
			const double deltaPrvToCurH = (std::max)(0.0, prevGrainLeakH - grainLeakH);
			const double deltaCurToPrvH = (std::max)(0.0, grainLeakH - prevGrainLeakH);
			const double eCurMatchedM = MatchCommonGrainSplitShrinkage(eCurM, deltaPrvToCurM);
			const double ePrevMatchedM = MatchCommonGrainSplitShrinkage(ePrevM, deltaCurToPrvM);
			const double eCurMatchedH = MatchCommonGrainSplitShrinkage(eCurH, deltaPrvToCurH);
			const double ePrevMatchedH = MatchCommonGrainSplitShrinkage(ePrevH, deltaCurToPrvH);

			const double eCur = (useM ? eCurMatchedM : 0.0) + (useH ? eCurMatchedH : 0.0);
			const double ePrev = (useM ? ePrevMatchedM : 0.0) + (useH ? ePrevMatchedH : 0.0);
			const double selFloor = (useM ? midTexFloor : 0.0) + (useH ? fineTexFloor : 0.0);
			if (eCur <= selFloor || ePrev <= selFloor)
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
					const double eRevPrevRawM = (std::max)(0.0, rpm - prevGrainLeakM);
					const double eRevPrevRawH = (std::max)(0.0, rph - prevGrainLeakH);
					// PROD-09: Symmetric M-band / betaMp debias matching forward ePrevM and reverse eRevCur H-band.
					const double eRevCurRawM = (std::max)(0.0, rcm - betaWhiteM * grainLeakM) / betaMp;
					const double eRevCurRawH = (std::max)(0.0, rch - betaWhiteH * grainLeakH) / betaHp;
					const double eRevPrev =
						(useM ? MatchCommonGrainSplitShrinkage(eRevPrevRawM, deltaCurToPrvM) : 0.0) +
						(useH ? MatchCommonGrainSplitShrinkage(eRevPrevRawH, deltaCurToPrvH) : 0.0);
					const double eRevCur =
						(useM ? MatchCommonGrainSplitShrinkage(eRevCurRawM, deltaPrvToCurM) : 0.0) +
						(useH ? MatchCommonGrainSplitShrinkage(eRevCurRawH, deltaPrvToCurH) : 0.0);
					if (eRevPrev > selFloor && eRevCur > selFloor)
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

		// PROD-10: Closed-form OLS linear window detrending on winVec (NEVER median(r), which diverges on
		// zero-drift asymmetric sawtooth GOPs!). Removes slow causal random-walk drift so sTilde stays in the
		// linear center of tanh while remaining analytically unbiased on periodic asymmetric GOPs.
		std::vector<double> winVec(recentS_.begin(), recentS_.end());
		double sTilde = 0.0;
		const size_t W = winVec.size();
		if (W >= 4u)
		{
			const double wD = static_cast<double>(W);
			const double iMean = 0.5 * (wD - 1.0);
			double sMean = 0.0;
			for (size_t i = 0; i < W; ++i)
				sMean += winVec[i];
			sMean /= wD;
			double num = 0.0;
			double den = 0.0;
			for (size_t i = 0; i < W; ++i)
			{
				const double di = static_cast<double>(i) - iMean;
				num += di * (winVec[i] - sMean);
				den += di * di;
			}
			const double slope = (den > kRoleNumFloor) ? (num / den) : 0.0;
			const double tEnd = wD - 1.0;
			std::vector<double> adjVec(W, 0.0);
			for (size_t i = 0; i < W; ++i)
				adjVec[i] = winVec[i] - slope * (static_cast<double>(i) - tEnd);
			const double medAdj = RobustStats::Median(adjVec, RobustStats::MedianRule::MeanOfMiddle);
			sTilde = runningSumS_ - medAdj;
		}
		else
		{
			const double medS = RobustStats::Median(winVec, RobustStats::MedianRule::MeanOfMiddle);
			sTilde = runningSumS_ - medS;
		}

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

} // namespace TdV2
