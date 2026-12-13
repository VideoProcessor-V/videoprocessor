// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 CPU Chroma — TdV2ChromaAnchorCanvas accumulation, materialization, sampling, and CfL prediction.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Chroma.h>

namespace TdV2
{
	void TdV2ChromaAnchorCanvas::Reset()
	{
		w_ = 0;
		h_ = 0;
		cellsW_ = 0;
		cellsH_ = 0;
		cellPx_ = kCanonicalBlockPx;
		codedSubX_ = 2;
		codedSubY_ = 2;
		active_ = {};
		originOffX_ = 0.0;
		originOffY_ = 0.0;
		sumCb_ = TdV2Plane();
		sumCr_ = TdV2Plane();
		weight_ = TdV2Plane();
		anchorCleanY_ = TdV2Plane();
		anchorCleanYValid_.clear();
		cflStats_.clear();
		cflCells_.clear();
		accumulatedFrames_ = 0;
		lastAccumSeq_ = 0;
		hasLastAccumSeq_ = false;
		hasData_ = false;
		hasCfl_ = false;
	}

	void TdV2ChromaAnchorCanvas::ResetCfl()
	{
		anchorCleanY_ = TdV2Plane();
		anchorCleanYValid_.clear();
		cflStats_.assign(static_cast<size_t>(cellsW_) * static_cast<size_t>(cellsH_), CflAccum{});
		cflCells_.assign(static_cast<size_t>(cellsW_) * static_cast<size_t>(cellsH_), AnchorCflCell{});
		hasCfl_ = false;
	}

	void TdV2ChromaAnchorCanvas::ApplyFadeKeep(double fadeKeep)
	{
		if (!std::isfinite(fadeKeep) || fadeKeep <= 0.0)
		{
			Reset();
			return;
		}
		if (fadeKeep >= 1.0 || !hasData_)
			return;
		for (size_t i = 0; i < weight_.v.size(); ++i)
		{
			sumCb_.v[i] *= fadeKeep;
			sumCr_.v[i] *= fadeKeep;
			weight_.v[i] *= fadeKeep;
		}
		for (CflAccum& st : cflStats_)
		{
			st.sumY *= fadeKeep;
			st.sumYY *= fadeKeep;
			st.sumCb *= fadeKeep;
			st.sumYCb *= fadeKeep;
			st.sumCr *= fadeKeep;
			st.sumYCr *= fadeKeep;
		}
	}

	bool TdV2ChromaAnchorCanvas::AccumulateAnchorFrame(
		const TdV2Plane& codedCleanCb,
		const TdV2Plane& codedCleanCr,
		const TdV2Plane* anchorCleanY,
		int lumaW,
		int lumaH,
		ChromaSubsampling codedSub,
		const SitingSpec& siting,
		const ActiveRect& lumaActive,
		const CellMotionField* splatMotion,
		int cellPx,
		int sourceBits,
		StandInRegistry* standIns,
		double sourceHz,
		uint64_t frameSeq,
		bool resetCflForNewAnchor,
		double noiseRidgeVar)
	{
		if (codedCleanCb.Empty() || codedCleanCr.Empty() || lumaW <= 0 || lumaH <= 0 || cellPx <= 0)
			return false;
		if (!(PeakCodeForBits(sourceBits) > 0.0))
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::NonFiniteClosure, "TdV2ChromaAnchorCanvas invalid sourceBits");
			return false;
		}

		const int cSubX = SubsampleX(codedSub);
		const int cSubY = SubsampleY(codedSub);
		const int cW = ChromaDetail::SubsampledDim(lumaW, cSubX);
		const int cH = ChromaDetail::SubsampledDim(lumaH, cSubY);
		if (codedCleanCb.w != cW || codedCleanCb.h != cH || codedCleanCr.w != cW || codedCleanCr.h != cH)
			return false;

		const ActiveRect ar = lumaActive.Empty() ? ActiveRect::Full(lumaW, lumaH) : lumaActive.ClampedTo(lumaW, lumaH);
		if (ar.Empty())
			return false;

		const int cw = (lumaW + cellPx - 1) / cellPx;
		const int ch = (lumaH + cellPx - 1) / cellPx;
		const size_t numCells = static_cast<size_t>(cw) * static_cast<size_t>(ch);

		// Reject malformed splatMotion before mutating canvas state (consistent with tryAddPeakRef and anchorReadMotion).
		if (splatMotion != nullptr && !splatMotion->IsWellFormed(cw, ch))
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::MotionFieldStandIn, "TdV2ChromaAnchorCanvas malformed splatMotion");
			return false;
		}

		// Fractional siting origin offset so coded samples align to exact integer canvas lattice sites
		// for TopLeftType2 (0, 0), Left (0, 0.5), and Center (0.5, 0.5), eliminating half-pixel box blur
		// on static/shifted anchors and preventing odd-dimension edge row/column drops.
		const double baseX = siting.CodedToLumaX(0.0, cSubX);
		const double baseY = siting.CodedToLumaY(0.0, cSubY);
		const double offX = baseX - std::floor(baseX);
		const double offY = baseY - std::floor(baseY);

		// Re-initialize canvas if dimensions, cell grid, ActiveRect, subsampling, or siting origin changed.
		const bool needsReset = (!hasData_ || w_ != lumaW || h_ != lumaH || cellsW_ != cw || cellsH_ != ch || cellPx_ != cellPx ||
		                         codedSubX_ != cSubX || codedSubY_ != cSubY ||
		                         active_.x0 != ar.x0 || active_.y0 != ar.y0 || active_.x1 != ar.x1 || active_.y1 != ar.y1 ||
		                         std::fabs(originOffX_ - offX) > kEngineNumFloor || std::fabs(originOffY_ - offY) > kEngineNumFloor);

		// H9 (plan s1.2 L108): allow identity (0, 0) splat ONLY when seeding the first anchor (!HasData() / reset).
		// On an already-populated canvas, refuse to fabricate whole-frame "Still" when splatMotion is null!
		const bool useMotion = (splatMotion != nullptr);
		if (!useMotion && !needsReset)
		{
			if (standIns != nullptr)
			{
				standIns->Engage(StandInKind::MotionFieldStandIn, "anchor splatMotion null on populated canvas; skipped per L4");
				standIns->Engage(StandInKind::MissingMotionNoWholeBlend, "L4 missing anchor splatMotion: accumulation skipped (no Still assumption)");
			}
			return false;
		}

		if (needsReset)
		{
			Reset();
			w_ = lumaW;
			h_ = lumaH;
			cellsW_ = cw;
			cellsH_ = ch;
			cellPx_ = cellPx;
			codedSubX_ = cSubX;
			codedSubY_ = cSubY;
			active_ = ar;
			originOffX_ = offX;
			originOffY_ = offY;
			sumCb_ = TdV2Plane(w_, h_, 0.0);
			sumCr_ = TdV2Plane(w_, h_, 0.0);
			weight_ = TdV2Plane(w_, h_, 0.0);
			cflStats_.assign(numCells, CflAccum{});
			cflCells_.assign(numCells, AnchorCflCell{});
		}

		// Rate-aware exponential decay of prior accumulated weights via shared U23 OnePole::AlphaFor
		// so accumulated weights stay strictly bounded <= 1 / alpha across arbitrary stream lengths.
		// If elapsed time exceeds the near-I horizon or caller requests a new anchor CfL, reset per-anchor CfL.
		if (hasData_)
		{
			const double effHz = (std::isfinite(sourceHz) && sourceHz > 0.0) ? sourceHz : kDefaultSourceHz;
			const double dtFrames = (hasLastAccumSeq_ && frameSeq > lastAccumSeq_)
				? static_cast<double>(frameSeq - lastAccumSeq_)
				: 1.0;
			const double dtSec = dtFrames / effHz;
			if (resetCflForNewAnchor || dtSec > kAnchorCanvasTauSec)
				ResetCfl();
			const double decayAlpha = OnePole::AlphaFor(dtSec, kAnchorCanvasTauSec);
			const double retain = RampMath::Clamp01(1.0 - decayAlpha);
			for (int y = ar.y0; y < ar.y1; ++y)
			{
				for (int x = ar.x0; x < ar.x1; ++x)
				{
					sumCb_.at(x, y) *= retain;
					sumCr_.at(x, y) *= retain;
					weight_.at(x, y) *= retain;
				}
			}
		}

		const ActiveRect cActive = ChromaDetail::ToSubsampledActiveRect(ar, lumaW, lumaH, cSubX, cSubY, cW, cH);
		const bool hasValidAnchorY = (anchorCleanY != nullptr && !anchorCleanY->Empty() &&
		                              anchorCleanY->w == lumaW && anchorCleanY->h == lumaH);
		ActiveSubPlaneView yView{ anchorCleanY, ar.x0, ar.y0, ar.Width(), ar.Height() };

		bool anyNonFinite = false;
		bool anyBorderBilinear = false;

		// Validate anchorCleanY finite if provided.
		bool anchorYCleanFinite = hasValidAnchorY;
		if (hasValidAnchorY)
		{
			for (int y = ar.y0; y < ar.y1 && anchorYCleanFinite; ++y)
			{
				for (int x = ar.x0; x < ar.x1; ++x)
				{
					if (!std::isfinite(anchorCleanY->at(x, y)))
					{
						anchorYCleanFinite = false;
						anyNonFinite = true;
						break;
					}
				}
			}
		}

		// Plan s1.5 #2: fit anchor CfL (a, b) ONCE per anchor (strictly locked to this anchor's P_Y so
		// subsequent near-I splats never drift CfL away from anchorCleanY_).
		const bool fitCflThisAnchor = anchorYCleanFinite && !hasCfl_;

		size_t splattedSamples = 0;
		for (int cy = cActive.y0; cy < cActive.y1; ++cy)
		{
			const double ly = siting.CodedToLumaY(static_cast<double>(cy), cSubY);
			const int mcy = (std::max)(0, (std::min)(ch - 1, static_cast<int>(std::floor(ly)) / cellPx));
			for (int cx = cActive.x0; cx < cActive.x1; ++cx)
			{
				const double cbVal = codedCleanCb.at(cx, cy);
				const double crVal = codedCleanCr.at(cx, cy);
				if (!std::isfinite(cbVal) || !std::isfinite(crVal))
				{
					anyNonFinite = true;
					continue;
				}

				const double lx = siting.CodedToLumaX(static_cast<double>(cx), cSubX);
				const int mcx = (std::max)(0, (std::min)(cw - 1, static_cast<int>(std::floor(lx)) / cellPx));
				const size_t cIdx = static_cast<size_t>(mcy) * cw + mcx;

				double vx = 0.0, vy = 0.0;
				if (useMotion)
				{
					if (splatMotion->valid[cIdx] == 0u)
						continue;
					vx = splatMotion->vx[cIdx];
					vy = splatMotion->vy[cIdx];
					if (!std::isfinite(vx) || !std::isfinite(vy))
					{
						anyNonFinite = true;
						continue;
					}
				}

				// Splat strictly inside active luma canvas at siting-aligned motion-compensated coordinate
				// (ax - originOffX_, ay - originOffY_), and gate CfL accumulation under the exact same
				// in-bounds active guard so out-of-ActiveRect panning pixels never pollute border CfL cells.
				const double ax = lx - vx;
				const double ay = ly - vy;
				const double axAligned = ax - originOffX_;
				const double ayAligned = ay - originOffY_;
				if (axAligned >= static_cast<double>(ar.x0) && axAligned <= static_cast<double>(ar.x1 - 1) &&
				    ayAligned >= static_cast<double>(ar.y0) && ayAligned <= static_cast<double>(ar.y1 - 1))
				{
					const int ix0 = static_cast<int>(std::floor(axAligned));
					const int iy0 = static_cast<int>(std::floor(ayAligned));
					const int ix1 = (std::min)(ar.x1 - 1, ix0 + 1);
					const int iy1 = (std::min)(ar.y1 - 1, iy0 + 1);
					const double fx = axAligned - static_cast<double>(ix0);
					const double fy = ayAligned - static_cast<double>(iy0);

					const double w00 = (1.0 - fx) * (1.0 - fy);
					const double w10 = fx * (1.0 - fy);
					const double w01 = (1.0 - fx) * fy;
					const double w11 = fx * fy;

					auto splat = [&](int px, int py, double wt)
					{
						if (wt <= 0.0) return;
						sumCb_.at(px, py) += wt * cbVal;
						sumCr_.at(px, py) += wt * crVal;
						weight_.at(px, py) += wt;
					};
					splat(ix0, iy0, w00);
					splat(ix1, iy0, w10);
					splat(ix0, iy1, w01);
					splat(ix1, iy1, w11);
					++splattedSamples;

					// Fit per-cell anchor CfL (a, b) from anchor clean luma sampled at exact sited coded coords
					// and anchor clean chroma (strictly on the in-bounds anchor cell corresponding to (axAligned, ayAligned)).
					if (fitCflThisAnchor)
					{
						double ySample = 0.0;
						bool borderBilin = false;
						const double yLocalX = lx - static_cast<double>(ar.x0);
						const double yLocalY = ly - static_cast<double>(ar.y0);
						if (ChromaDetail::SampleSitedActive(yView, yLocalX, yLocalY, ySample, borderBilin, /*allowEdgeClampOutside=*/true))
						{
							if (borderBilin)
								anyBorderBilinear = true;
							const int acx = (std::max)(0, (std::min)(cw - 1, static_cast<int>(std::floor(axAligned)) / cellPx));
							const int acy = (std::max)(0, (std::min)(ch - 1, static_cast<int>(std::floor(ayAligned)) / cellPx));
							CflAccum& acc = cflStats_[static_cast<size_t>(acy) * cw + acx];
							acc.sumY += ySample;
							acc.sumYY += ySample * ySample;
							acc.sumCb += cbVal;
							acc.sumYCb += ySample * cbVal;
							acc.sumCr += crVal;
							acc.sumYCr += ySample * crVal;
							++acc.count;
						}
					}
				}
			}
		}

		if (splattedSamples > 0)
		{
			hasData_ = true;
			++accumulatedFrames_;
			lastAccumSeq_ = frameSeq;
			hasLastAccumSeq_ = true;
		}

		// Capture and align anchor clean luma P_Y into the EXACT canvas coordinate system:
		// since x_frame = x_canvas + vx, canvas pixel (x, y) samples anchorCleanY at (x + vx, y + vy).
		// Eliminates P_Y coordinate offset whenever the anchor splat has non-zero motion (vx, vy) != (0, 0).
		if (fitCflThisAnchor && anchorCleanY_.Empty())
		{
			anchorCleanY_ = *anchorCleanY;
			anchorCleanYValid_.assign(static_cast<size_t>(w_) * static_cast<size_t>(h_), 1u);
			if (useMotion)
			{
				bool anyNonZeroSplat = false;
				for (size_t i = 0; i < numCells; ++i)
				{
					if (splatMotion->valid[i] == 0u ||
					    splatMotion->vx[i] != 0.0 || splatMotion->vy[i] != 0.0)
					{
						anyNonZeroSplat = true;
						break;
					}
				}
				if (anyNonZeroSplat)
				{
					for (int y = ar.y0; y < ar.y1; ++y)
					{
						const int mcy = (std::max)(0, (std::min)(ch - 1, y / cellPx));
						for (int x = ar.x0; x < ar.x1; ++x)
						{
							const int mcx = (std::max)(0, (std::min)(cw - 1, x / cellPx));
							const size_t cIdx = static_cast<size_t>(mcy) * cw + mcx;
							const size_t pIdx = static_cast<size_t>(y) * w_ + x;
							if (splatMotion->valid[cIdx] == 0u)
							{
								anchorCleanYValid_[pIdx] = 0u;
								continue;
							}
							const double vx = splatMotion->vx[cIdx];
							const double vy = splatMotion->vy[cIdx];
							if (!std::isfinite(vx) || !std::isfinite(vy))
							{
								anyNonFinite = true;
								anchorCleanYValid_[pIdx] = 0u;
								continue;
							}
							if (vx == 0.0 && vy == 0.0)
								continue;
							const double sxLocal = static_cast<double>(x - ar.x0) + vx;
							const double syLocal = static_cast<double>(y - ar.y0) + vy;
							double yVal = 0.0;
							bool borderBilin = false;
							if (ChromaDetail::SampleSitedActive(yView, sxLocal, syLocal, yVal, borderBilin, /*allowEdgeClampOutside=*/false))
							{
								anchorCleanY_.at(x, y) = yVal;
								if (borderBilin)
									anyBorderBilinear = true;
							}
							else
							{
								anchorCleanY_.at(x, y) = ChromaDetail::SampleBilinearClampedLocal(yView, sxLocal, syLocal);
								anchorCleanYValid_[pIdx] = 0u;
							}
						}
					}
				}
			}
		}

		if (anyNonFinite && standIns != nullptr)
			standIns->Engage(StandInKind::NonFiniteClosure, "TdV2ChromaAnchorCanvas non-finite sample");
		if (anyBorderBilinear && standIns != nullptr)
			standIns->Engage(StandInKind::BorderBilinearFallback, "TdV2ChromaAnchorCanvas CfL luma border");

		// Fit per-cell OLS CfL (aCb, bCb, aCr, bCr) regularized by derived chroma noise variance (refs/99a:90 / CHR-HIGH-4),
		// floored by exact uniform 1-LSB quantization variance delta^2 / 12.0.
		if (fitCflThisAnchor)
		{
			const double dScaleA = DepthScale(sourceBits);
			const double lsbQuantVar = (kDefaultStepPriorLsb * dScaleA * kDefaultStepPriorLsb * dScaleA) / 12.0;
			const double effNoiseVar = (std::isfinite(noiseRidgeVar) && noiseRidgeVar > lsbQuantVar)
				? noiseRidgeVar
				: lsbQuantVar;
			const double ridgeFloor = (std::max)(effNoiseVar, kEngineNumFloor);
			bool anyValidCfl = false;
			for (size_t i = 0; i < numCells; ++i)
			{
				const CflAccum& acc = cflStats_[i];
				AnchorCflCell& outCell = cflCells_[i];
				if (acc.count < 2)
				{
					outCell = AnchorCflCell{};
					continue;
				}
				const double invN = 1.0 / static_cast<double>(acc.count);
				const double meanY = acc.sumY * invN;
				const double meanCb = acc.sumCb * invN;
				const double meanCr = acc.sumCr * invN;
				const double varY = (std::max)(0.0, acc.sumYY * invN - meanY * meanY);
				const double covYCb = acc.sumYCb * invN - meanY * meanCb;
				const double covYCr = acc.sumYCr * invN - meanY * meanCr;

				const double denom = varY + ridgeFloor;
				outCell.aCb = covYCb / denom;
				outCell.bCb = meanCb - outCell.aCb * meanY;
				outCell.aCr = covYCr / denom;
				outCell.bCr = meanCr - outCell.aCr * meanY;
				outCell.valid = std::isfinite(outCell.aCb) && std::isfinite(outCell.bCb) &&
				                std::isfinite(outCell.aCr) && std::isfinite(outCell.bCr);
				if (outCell.valid)
					anyValidCfl = true;
			}
			hasCfl_ = anyValidCfl && !anchorCleanY_.Empty();
		}

		return hasData_;
	}

	bool TdV2ChromaAnchorCanvas::MaterializeCanvas(
		TdV2Plane& outCb,
		TdV2Plane& outCr,
		uint64_t* outGapFilled,
		StandInRegistry* standIns,
		std::vector<uint8_t>* outTrusted,
		int maxValidGapX,
		int maxValidGapY) const
	{
		if (!hasData_ || w_ <= 0 || h_ <= 0 || active_.Empty())
			return false;
		outCb = TdV2Plane(w_, h_, 0.0);
		outCr = TdV2Plane(w_, h_, 0.0);
		const size_t totalPx = static_cast<size_t>(w_) * static_cast<size_t>(h_);
		std::vector<uint8_t> populated(totalPx, 0u);
		std::vector<uint8_t> trusted(totalPx, 0u);

		const int effMaxGapX = maxValidGapX > 0 ? maxValidGapX : codedSubX_;
		const int effMaxGapY = maxValidGapY > 0 ? maxValidGapY : codedSubY_;

		size_t directCount = 0;
		size_t gapCount = 0;
		for (int y = active_.y0; y < active_.y1; ++y)
		{
			for (int x = active_.x0; x < active_.x1; ++x)
			{
				const double wt = weight_.at(x, y);
				if (wt >= kMinCanvasFootprintWeight)
				{
					const double invW = 1.0 / wt;
					outCb.at(x, y) = sumCb_.at(x, y) * invW;
					outCr.at(x, y) = sumCr_.at(x, y) * invW;
					const size_t idx = static_cast<size_t>(y) * w_ + x;
					populated[idx] = 1u;
					trusted[idx] = 1u;
					++directCount;
				}
				else
				{
					++gapCount;
				}
			}
		}

		if (directCount == 0)
			return false;

		if (gapCount == 0)
		{
			if (outTrusted != nullptr)
				*outTrusted = std::move(trusted);
			return true;
		}

		uint64_t filledPixels = 0;

		// Pass 1: Horizontal linear gap-fill along each active row between nearest directly populated columns.
		for (int y = active_.y0; y < active_.y1; ++y)
		{
			int lastPop = -1;
			for (int x = active_.x0; x < active_.x1; ++x)
			{
				if (populated[static_cast<size_t>(y) * w_ + x] == 0u)
					continue;
				if (lastPop < 0)
				{
					const int edgeGap = x - active_.x0;
					const uint8_t edgeTrust = (edgeGap <= effMaxGapX) ? 1u : 0u;
					for (int gx = active_.x0; gx < x; ++gx)
					{
						outCb.at(gx, y) = outCb.at(x, y);
						outCr.at(gx, y) = outCr.at(x, y);
						const size_t gIdx = static_cast<size_t>(y) * w_ + gx;
						populated[gIdx] = 1u;
						trusted[gIdx] = edgeTrust;
						++filledPixels;
					}
				}
				else if (x > lastPop + 1)
				{
					const int gapLen = x - lastPop - 1;
					const uint8_t gapTrust = (gapLen <= effMaxGapX) ? 1u : 0u;
					const double span = static_cast<double>(x - lastPop);
					const double cb0 = outCb.at(lastPop, y), cb1 = outCb.at(x, y);
					const double cr0 = outCr.at(lastPop, y), cr1 = outCr.at(x, y);
					for (int gx = lastPop + 1; gx < x; ++gx)
					{
						const double t = static_cast<double>(gx - lastPop) / span;
						outCb.at(gx, y) = RampMath::Mix(cb0, cb1, t);
						outCr.at(gx, y) = RampMath::Mix(cr0, cr1, t);
						const size_t gIdx = static_cast<size_t>(y) * w_ + gx;
						populated[gIdx] = 1u;
						trusted[gIdx] = gapTrust;
						++filledPixels;
					}
				}
				lastPop = x;
			}
			if (lastPop >= 0 && lastPop + 1 < active_.x1)
			{
				const int edgeGap = (active_.x1 - 1) - lastPop;
				const uint8_t edgeTrust = (edgeGap <= effMaxGapX) ? 1u : 0u;
				for (int gx = lastPop + 1; gx < active_.x1; ++gx)
				{
					outCb.at(gx, y) = outCb.at(lastPop, y);
					outCr.at(gx, y) = outCr.at(lastPop, y);
					const size_t gIdx = static_cast<size_t>(y) * w_ + gx;
					populated[gIdx] = 1u;
					trusted[gIdx] = edgeTrust;
					++filledPixels;
				}
			}
		}

		// Pass 2: Vertical linear gap-fill along each active column for any empty rows (e.g. odd rows on 1-frame Type2 4:2:0).
		// Vertical fills inherit trust ONLY when both vertical endpoints are trusted AND gapLen <= effMaxGapY.
		for (int x = active_.x0; x < active_.x1; ++x)
		{
			int lastPop = -1;
			for (int y = active_.y0; y < active_.y1; ++y)
			{
				if (populated[static_cast<size_t>(y) * w_ + x] == 0u)
					continue;
				if (lastPop < 0)
				{
					const int edgeGap = y - active_.y0;
					const uint8_t endTrust = trusted[static_cast<size_t>(y) * w_ + x];
					const uint8_t edgeTrust = (edgeGap <= effMaxGapY && endTrust != 0u) ? 1u : 0u;
					for (int gy = active_.y0; gy < y; ++gy)
					{
						outCb.at(x, gy) = outCb.at(x, y);
						outCr.at(x, gy) = outCr.at(x, y);
						const size_t gIdx = static_cast<size_t>(gy) * w_ + x;
						populated[gIdx] = 1u;
						trusted[gIdx] = edgeTrust;
						++filledPixels;
					}
				}
				else if (y > lastPop + 1)
				{
					const int gapLen = y - lastPop - 1;
					const uint8_t t0 = trusted[static_cast<size_t>(lastPop) * w_ + x];
					const uint8_t t1 = trusted[static_cast<size_t>(y) * w_ + x];
					const uint8_t gapTrust = (gapLen <= effMaxGapY && t0 != 0u && t1 != 0u) ? 1u : 0u;
					const double span = static_cast<double>(y - lastPop);
					const double cb0 = outCb.at(x, lastPop), cb1 = outCb.at(x, y);
					const double cr0 = outCr.at(x, lastPop), cr1 = outCr.at(x, y);
					for (int gy = lastPop + 1; gy < y; ++gy)
					{
						const double t = static_cast<double>(gy - lastPop) / span;
						outCb.at(x, gy) = RampMath::Mix(cb0, cb1, t);
						outCr.at(x, gy) = RampMath::Mix(cr0, cr1, t);
						const size_t gIdx = static_cast<size_t>(gy) * w_ + x;
						populated[gIdx] = 1u;
						trusted[gIdx] = gapTrust;
						++filledPixels;
					}
				}
				lastPop = y;
			}
			if (lastPop >= 0 && lastPop + 1 < active_.y1)
			{
				const int edgeGap = (active_.y1 - 1) - lastPop;
				const uint8_t endTrust = trusted[static_cast<size_t>(lastPop) * w_ + x];
				const uint8_t edgeTrust = (edgeGap <= effMaxGapY && endTrust != 0u) ? 1u : 0u;
				for (int gy = lastPop + 1; gy < active_.y1; ++gy)
				{
					outCb.at(x, gy) = outCb.at(x, lastPop);
					outCr.at(x, gy) = outCr.at(x, lastPop);
					const size_t gIdx = static_cast<size_t>(gy) * w_ + x;
					populated[gIdx] = 1u;
					trusted[gIdx] = edgeTrust;
					++filledPixels;
				}
			}
		}

		if (filledPixels > 0)
		{
			if (outGapFilled != nullptr)
				*outGapFilled += filledPixels;
			if (standIns != nullptr)
				standIns->Engage(StandInKind::ChromaCanvasGapFilled);
		}
		if (outTrusted != nullptr)
			*outTrusted = std::move(trusted);
		return true;
	}

	bool TdV2ChromaAnchorCanvas::SampleAtCodedGrid(
		ChromaSubsampling codedSub,
		const SitingSpec& siting,
		const ActiveRect& lumaActive,
		const CellMotionField* lumaMotion,
		int cellPx,
		TdV2Plane& outCb,
		TdV2Plane& outCr,
		std::vector<uint8_t>& outValid,
		StandInRegistry* standIns,
		const TdV2Plane* fallbackCodedCb,
		const TdV2Plane* fallbackCodedCr,
		uint64_t* outGapFilled) const
	{
		if (!hasData_ || w_ <= 0 || h_ <= 0 || cellPx <= 0)
			return false;

		const ActiveRect ar = lumaActive.Empty() ? ActiveRect::Full(w_, h_) : lumaActive.ClampedTo(w_, h_);
		const int cSubX = SubsampleX(codedSub);
		const int cSubY = SubsampleY(codedSub);
		const int cW = ChromaDetail::SubsampledDim(w_, cSubX);
		const int cH = ChromaDetail::SubsampledDim(h_, cSubY);
		const ActiveRect cActive = ChromaDetail::ToSubsampledActiveRect(ar, w_, h_, cSubX, cSubY, cW, cH);

		TdV2Plane canvasCb, canvasCr;
		std::vector<uint8_t> canvasTrusted;
		if (!MaterializeCanvas(canvasCb, canvasCr, outGapFilled, standIns, &canvasTrusted, cSubX, cSubY))
			return false;

		const bool hasFallback = (fallbackCodedCb != nullptr && fallbackCodedCr != nullptr &&
		                          fallbackCodedCb->w == cW && fallbackCodedCb->h == cH &&
		                          fallbackCodedCr->w == cW && fallbackCodedCr->h == cH);
		outCb = hasFallback ? *fallbackCodedCb : TdV2Plane(cW, cH, 0.0);
		outCr = hasFallback ? *fallbackCodedCr : TdV2Plane(cW, cH, 0.0);
		outValid.assign(static_cast<size_t>(cW) * static_cast<size_t>(cH), 0u);
		if (ar.Empty() || cActive.Empty())
			return false;

		const int cw = (w_ + cellPx - 1) / cellPx;
		const int ch = (h_ + cellPx - 1) / cellPx;
		const bool useMotion = (lumaMotion != nullptr && lumaMotion->IsWellFormed(cw, ch));
		if (lumaMotion != nullptr && !useMotion && standIns != nullptr)
			standIns->Engage(StandInKind::MotionFieldStandIn, "TdV2ChromaAnchorCanvas malformed read motion");

		ActiveSubPlaneView cbView{ &canvasCb, ar.x0, ar.y0, ar.Width(), ar.Height() };
		ActiveSubPlaneView crView{ &canvasCr, ar.x0, ar.y0, ar.Width(), ar.Height() };
		bool anyBorder = false;
		bool anyNonFinite = false;

		auto fillHole = [&](int cx, int cy, double sxLocal, double syLocal)
		{
			if (hasFallback)
			{
				const double fCb = fallbackCodedCb->at(cx, cy);
				const double fCr = fallbackCodedCr->at(cx, cy);
				if (std::isfinite(fCb) && std::isfinite(fCr))
				{
					outCb.at(cx, cy) = fCb;
					outCr.at(cx, cy) = fCr;
					return;
				}
			}
			outCb.at(cx, cy) = ChromaDetail::SampleBilinearClampedLocal(cbView, sxLocal, syLocal);
			outCr.at(cx, cy) = ChromaDetail::SampleBilinearClampedLocal(crView, sxLocal, syLocal);
		};

		auto footprintTrusted = [&](double sxLocal, double syLocal) -> bool
		{
			const double cxClamped = (std::max)(0.0, (std::min)(static_cast<double>(ar.Width() - 1), sxLocal));
			const double cyClamped = (std::max)(0.0, (std::min)(static_cast<double>(ar.Height() - 1), syLocal));
			const int ix0 = ar.x0 + static_cast<int>(std::floor(cxClamped));
			const int iy0 = ar.y0 + static_cast<int>(std::floor(cyClamped));
			const int ix1 = (std::min)(ar.x1 - 1, ix0 + 1);
			const int iy1 = (std::min)(ar.y1 - 1, iy0 + 1);
			const double fx = cxClamped - std::floor(cxClamped);
			const double fy = cyClamped - std::floor(cyClamped);
			const int xEnd = (fx > kEngineNumFloor) ? ix1 : ix0;
			const int yEnd = (fy > kEngineNumFloor) ? iy1 : iy0;
			for (int py = iy0; py <= yEnd; ++py)
			{
				for (int px = ix0; px <= xEnd; ++px)
				{
					if (canvasTrusted[static_cast<size_t>(py) * w_ + px] == 0u)
						return false;
				}
			}
			return true;
		};

		for (int cy = cActive.y0; cy < cActive.y1; ++cy)
		{
			const double ly = siting.CodedToLumaY(static_cast<double>(cy), cSubY);
			const int mcy = (std::max)(0, (std::min)(ch - 1, static_cast<int>(std::floor(ly)) / cellPx));
			for (int cx = cActive.x0; cx < cActive.x1; ++cx)
			{
				const double lx = siting.CodedToLumaX(static_cast<double>(cx), cSubX);
				const int mcx = (std::max)(0, (std::min)(cw - 1, static_cast<int>(std::floor(lx)) / cellPx));
				const size_t cIdx = static_cast<size_t>(mcy) * cw + mcx;
				const double sxBase = (lx - originOffX_) - static_cast<double>(ar.x0);
				const double syBase = (ly - originOffY_) - static_cast<double>(ar.y0);

				double vx = 0.0, vy = 0.0;
				if (useMotion)
				{
					if (lumaMotion->valid[cIdx] == 0u)
					{
						fillHole(cx, cy, sxBase, syBase);
						continue;
					}
					vx = lumaMotion->vx[cIdx];
					vy = lumaMotion->vy[cIdx];
					if (!std::isfinite(vx) || !std::isfinite(vy))
					{
						anyNonFinite = true;
						fillHole(cx, cy, sxBase, syBase);
						continue;
					}
				}

				const double sxLocal = ((lx + vx) - originOffX_) - static_cast<double>(ar.x0);
				const double syLocal = ((ly + vy) - originOffY_) - static_cast<double>(ar.y0);
				double cbVal = 0.0, crVal = 0.0;
				bool bCb = false, bCr = false;
				if (ChromaDetail::SampleSitedActive(cbView, sxLocal, syLocal, cbVal, bCb, /*allowEdgeClampOutside=*/false) &&
				    ChromaDetail::SampleSitedActive(crView, sxLocal, syLocal, crVal, bCr, /*allowEdgeClampOutside=*/false) &&
				    footprintTrusted(sxLocal, syLocal))
				{
					outCb.at(cx, cy) = cbVal;
					outCr.at(cx, cy) = crVal;
					outValid[static_cast<size_t>(cy) * cW + cx] = 1u;
					if (bCb || bCr)
						anyBorder = true;
				}
				else
				{
					// Fill with codedClean (or clamped canvas sample) to prevent 0.0-hole ringing while keeping outValid == 0.
					fillHole(cx, cy, sxLocal, syLocal);
				}
			}
		}

		if (anyBorder && standIns != nullptr)
			standIns->Engage(StandInKind::BorderBilinearFallback, "TdV2ChromaAnchorCanvas sample border");
		if (anyNonFinite && standIns != nullptr)
			standIns->Engage(StandInKind::NonFiniteClosure, "TdV2ChromaAnchorCanvas non-finite motion");
		return true;
	}

	bool TdV2ChromaAnchorCanvas::PredictCarriedCflAtCodedGrid(
		ChromaSubsampling codedSub,
		const SitingSpec& siting,
		const ActiveRect& lumaActive,
		const CellMotionField* lumaMotion,
		int cellPx,
		TdV2Plane& outCb,
		TdV2Plane& outCr,
		std::vector<uint8_t>& outValid,
		StandInRegistry* standIns,
		const TdV2Plane* fallbackCodedCb,
		const TdV2Plane* fallbackCodedCr) const
	{
		if (!hasCfl_ || anchorCleanY_.Empty() || w_ <= 0 || h_ <= 0 || cellPx <= 0)
			return false;

		const ActiveRect ar = lumaActive.Empty() ? ActiveRect::Full(w_, h_) : lumaActive.ClampedTo(w_, h_);
		const int cSubX = SubsampleX(codedSub);
		const int cSubY = SubsampleY(codedSub);
		const int cW = ChromaDetail::SubsampledDim(w_, cSubX);
		const int cH = ChromaDetail::SubsampledDim(h_, cSubY);
		const ActiveRect cActive = ChromaDetail::ToSubsampledActiveRect(ar, w_, h_, cSubX, cSubY, cW, cH);

		const bool hasFallback = (fallbackCodedCb != nullptr && fallbackCodedCr != nullptr &&
		                          fallbackCodedCb->w == cW && fallbackCodedCb->h == cH &&
		                          fallbackCodedCr->w == cW && fallbackCodedCr->h == cH);
		outCb = hasFallback ? *fallbackCodedCb : TdV2Plane(cW, cH, 0.0);
		outCr = hasFallback ? *fallbackCodedCr : TdV2Plane(cW, cH, 0.0);
		outValid.assign(static_cast<size_t>(cW) * static_cast<size_t>(cH), 0u);
		if (ar.Empty() || cActive.Empty())
			return false;

		const int cw = (w_ + cellPx - 1) / cellPx;
		const int ch = (h_ + cellPx - 1) / cellPx;
		const bool useMotion = (lumaMotion != nullptr && lumaMotion->IsWellFormed(cw, ch));
		if (lumaMotion != nullptr && !useMotion && standIns != nullptr)
			standIns->Engage(StandInKind::MotionFieldStandIn, "TdV2ChromaAnchorCanvas malformed CfL motion");

		ActiveSubPlaneView yView{ &anchorCleanY_, ar.x0, ar.y0, ar.Width(), ar.Height() };
		const bool hasYValidMask = (anchorCleanYValid_.size() == static_cast<size_t>(w_) * static_cast<size_t>(h_));
		bool anyBorder = false;
		bool anyNonFinite = false;

		auto anchorYFootprintValid = [&](double sxLocal, double syLocal) -> bool
		{
			if (!hasYValidMask)
				return true;
			const double cxClamped = (std::max)(0.0, (std::min)(static_cast<double>(ar.Width() - 1), sxLocal));
			const double cyClamped = (std::max)(0.0, (std::min)(static_cast<double>(ar.Height() - 1), syLocal));
			const int ix0 = ar.x0 + static_cast<int>(std::floor(cxClamped));
			const int iy0 = ar.y0 + static_cast<int>(std::floor(cyClamped));
			const int ix1 = (std::min)(ar.x1 - 1, ix0 + 1);
			const int iy1 = (std::min)(ar.y1 - 1, iy0 + 1);
			const double fx = cxClamped - std::floor(cxClamped);
			const double fy = cyClamped - std::floor(cyClamped);
			const int xEnd = (fx > kEngineNumFloor) ? ix1 : ix0;
			const int yEnd = (fy > kEngineNumFloor) ? iy1 : iy0;
			for (int py = iy0; py <= yEnd; ++py)
			{
				for (int px = ix0; px <= xEnd; ++px)
				{
					if (anchorCleanYValid_[static_cast<size_t>(py) * w_ + px] == 0u)
						return false;
				}
			}
			return true;
		};

		auto fillCflHole = [&](int cx, int cy, double sxLocal, double syLocal, const AnchorCflCell* optCfl)
		{
			if (hasFallback)
			{
				const double fCb = fallbackCodedCb->at(cx, cy);
				const double fCr = fallbackCodedCr->at(cx, cy);
				if (std::isfinite(fCb) && std::isfinite(fCr))
				{
					outCb.at(cx, cy) = fCb;
					outCr.at(cx, cy) = fCr;
					return;
				}
			}
			if (optCfl != nullptr && optCfl->valid)
			{
				const double edgePy = ChromaDetail::SampleBilinearClampedLocal(yView, sxLocal, syLocal);
				const double cbF = optCfl->aCb * edgePy + optCfl->bCb;
				const double crF = optCfl->aCr * edgePy + optCfl->bCr;
				if (std::isfinite(cbF) && std::isfinite(crF))
				{
					outCb.at(cx, cy) = cbF;
					outCr.at(cx, cy) = crF;
					return;
				}
			}
		};

		for (int cy = cActive.y0; cy < cActive.y1; ++cy)
		{
			const double ly = siting.CodedToLumaY(static_cast<double>(cy), cSubY);
			const int mcy = (std::max)(0, (std::min)(ch - 1, static_cast<int>(std::floor(ly)) / cellPx));
			for (int cx = cActive.x0; cx < cActive.x1; ++cx)
			{
				const double lx = siting.CodedToLumaX(static_cast<double>(cx), cSubX);
				const int mcx = (std::max)(0, (std::min)(cw - 1, static_cast<int>(std::floor(lx)) / cellPx));
				const size_t cIdx = static_cast<size_t>(mcy) * cw + mcx;
				const double sxBase = lx - static_cast<double>(ar.x0);
				const double syBase = ly - static_cast<double>(ar.y0);

				double vx = 0.0, vy = 0.0;
				if (useMotion)
				{
					if (lumaMotion->valid[cIdx] == 0u)
					{
						const int acx0 = (std::max)(0, (std::min)(cellsW_ - 1, static_cast<int>(std::floor(lx - originOffX_)) / cellPx_));
						const int acy0 = (std::max)(0, (std::min)(cellsH_ - 1, static_cast<int>(std::floor(ly - originOffY_)) / cellPx_));
						fillCflHole(cx, cy, sxBase, syBase, &cflCells_[static_cast<size_t>(acy0) * cellsW_ + acx0]);
						continue;
					}
					vx = lumaMotion->vx[cIdx];
					vy = lumaMotion->vy[cIdx];
					if (!std::isfinite(vx) || !std::isfinite(vy))
					{
						anyNonFinite = true;
						const int acx0 = (std::max)(0, (std::min)(cellsW_ - 1, static_cast<int>(std::floor(lx - originOffX_)) / cellPx_));
						const int acy0 = (std::max)(0, (std::min)(cellsH_ - 1, static_cast<int>(std::floor(ly - originOffY_)) / cellPx_));
						fillCflHole(cx, cy, sxBase, syBase, &cflCells_[static_cast<size_t>(acy0) * cellsW_ + acx0]);
						continue;
					}
				}

				const double ax = lx + vx;
				const double ay = ly + vy;
				const double sxLocal = ax - static_cast<double>(ar.x0);
				const double syLocal = ay - static_cast<double>(ar.y0);

				// Carry (a, b) from the anchor cell at siting-aligned (ax - originOffX_, ay - originOffY_).
				const int acx = (std::max)(0, (std::min)(cellsW_ - 1, static_cast<int>(std::floor(ax - originOffX_)) / cellPx_));
				const int acy = (std::max)(0, (std::min)(cellsH_ - 1, static_cast<int>(std::floor(ay - originOffY_)) / cellPx_));
				const AnchorCflCell& cfl = cflCells_[static_cast<size_t>(acy) * cellsW_ + acx];
				if (!cfl.valid)
				{
					fillCflHole(cx, cy, sxLocal, syLocal, nullptr);
					continue;
				}

				// Allow exact <= 0.5 px siting margin on subsampled axes at active edges (clamped strictly inside ar,
				// never crossing bar boundaries) so odd-dimension last coded chroma row/col is preserved.
				const double maxLocalX = static_cast<double>(ar.Width() - 1);
				const double maxLocalY = static_cast<double>(ar.Height() - 1);
				const double marginX = (cSubX > 1) ? 0.5 : 0.0;
				const double marginY = (cSubY > 1) ? 0.5 : 0.0;

				double pyVal = 0.0;
				bool borderBilin = false;
				bool sampledOk = ChromaDetail::SampleSitedActive(yView, sxLocal, syLocal, pyVal, borderBilin, /*allowEdgeClampOutside=*/false);
				double checkSx = sxLocal;
				double checkSy = syLocal;
				if (!sampledOk &&
				    sxLocal >= -marginX && sxLocal <= maxLocalX + marginX &&
				    syLocal >= -marginY && syLocal <= maxLocalY + marginY)
				{
					checkSx = (std::max)(0.0, (std::min)(maxLocalX, sxLocal));
					checkSy = (std::max)(0.0, (std::min)(maxLocalY, syLocal));
					sampledOk = ChromaDetail::SampleSitedActive(yView, checkSx, checkSy, pyVal, borderBilin, /*allowEdgeClampOutside=*/true);
				}
				if (sampledOk && anchorYFootprintValid(checkSx, checkSy))
				{
					const double predCb = cfl.aCb * pyVal + cfl.bCb;
					const double predCr = cfl.aCr * pyVal + cfl.bCr;
					if (std::isfinite(predCb) && std::isfinite(predCr))
					{
						outCb.at(cx, cy) = predCb;
						outCr.at(cx, cy) = predCr;
						outValid[static_cast<size_t>(cy) * cW + cx] = 1u;
						if (borderBilin)
							anyBorder = true;
					}
					else
					{
						anyNonFinite = true;
						fillCflHole(cx, cy, sxLocal, syLocal, &cfl);
					}
				}
				else
				{
					fillCflHole(cx, cy, sxLocal, syLocal, &cfl);
				}
			}
		}

		if (anyBorder && standIns != nullptr)
			standIns->Engage(StandInKind::BorderBilinearFallback, "PredictCarriedCflAtCodedGrid luma border");
		if (anyNonFinite && standIns != nullptr)
			standIns->Engage(StandInKind::NonFiniteClosure, "PredictCarriedCflAtCodedGrid non-finite");
		return true;
	}

} // namespace TdV2
