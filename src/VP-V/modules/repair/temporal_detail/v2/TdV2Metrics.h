// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 — Stage TD-S0 (2026-11-23_TD-consolidated-plan.md s1.3, s1.4, s1.6, s3.2, s3.3):
// Acceptance metrics harness:
//   1. W1-W4 worst-area mask evaluator + worst-5% trackable cell delta-dB (never hiding regressions in global mean)
//   2. Camera-relative speed-bin sharpness evaluator (camera pan row strictly separate from object speed bins)
//   3. Authoritative synthetic grain-transfer evaluator (refs/111 s7.3: beta_own >= 0.98, beta_foreign <= 0.02,
//      RMS ratio within +/-2%, lag-1 temporal correlation rise <= +0.02)
//   4. Non-finite inputs fail closed with explicit visible counts (Rule 4).
//   5. P5 0.5-4 Hz pumping energy of cell-mean residuals (99c P5, 115 TD #40): the one C++ implementation (DUP-5).
//   6. Veto seam index: delta step energy across vetoed / active cell edges vs inside the feather cells (C8 / C23).
//
// Uses U24 RobustStats for quantiles (no private quantile copies). Header-only, C++14/17, no Windows headers.
#pragma once

#include <VP-V/core/RobustStats.h>
#include <VP-V/modules/repair/grain_split/shared/BandFromBase.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace TdV2
{
	// Strictly numerical floor for PSNR / variance denominators (Rule 1).
	constexpr double kMetricNumFloor = 1e-12;

	// Authoritative grain preservation bars (refs/111 s7.3, 99 R2, MISS-grain-6).
	constexpr double kGrainBarMinBetaOwn = 0.98;
	constexpr double kGrainBarMaxBetaForeign = 0.02;
	constexpr double kGrainBarMaxRmsError = 0.02;
	constexpr double kGrainBarMaxLag1Rise = 0.02;

	// Worst-area mask bit flags (plan s1.4 & s3.3).
	enum WorstAreaBit : uint8_t
	{
		kMaskNone = 0,
		kMaskW1BandedSky = 1u << 0,
		kMaskW2DarkStill = 1u << 1,
		kMaskW3BetweenKeyframes = 1u << 2,
		kMaskW4ChromaEdges = 1u << 3,
		kMaskTrackable = 1u << 4
	};

	struct RegionPsnrStats
	{
		size_t pixelCount = 0;
		double baselineMse = 0.0;
		double outputMse = 0.0;
		double baselinePsnrDb = 0.0;
		double outputPsnrDb = 0.0;
		double deltaDb = 0.0;
		bool valid = false;
	};

	// Safe PSNR in dB from MSE and peak code value. Returns false when non-finite or peak <= 0.
	inline bool ComputePsnrDb(double mse, double peakCode, double& outDb)
	{
		if (!std::isfinite(mse) || !std::isfinite(peakCode) || mse < 0.0 || peakCode <= 0.0)
		{
			outDb = 0.0;
			return false;
		}
		// Cap zero-error MSE at numerical floor so exact match stays finite and strictly monotonic.
		const double clampedMse = mse > kMetricNumFloor ? mse : kMetricNumFloor;
		outDb = 10.0 * std::log10((peakCode * peakCode) / clampedMse);
		return std::isfinite(outDb);
	}

	struct WorstAreaReport
	{
		RegionPsnrStats global;
		RegionPsnrStats w1BandedSky;
		RegionPsnrStats w2DarkStill;
		RegionPsnrStats w3BetweenKeyframes;
		RegionPsnrStats w4ChromaEdges;

		// Worst 5% of trackable cells (plan s3.3 P2: mean delta-dB on worst 5% and fraction worsened > 0.1 dB).
		size_t trackableCellCount = 0;
		size_t worst5PctCellCount = 0;
		double worst5PctMeanDeltaDb = 0.0;
		double worst5PctWorsenedOver01DbFrac = 0.0;

		// W1 banding proxy: ratio of total variation in W1 mask relative to master gradient (lower is smoother/less banded).
		double w1BandingStepReduction = 0.0;

		size_t nonFiniteCount = 0;
		bool valid = false;
	};

	inline void FinalizeRegionPsnr(RegionPsnrStats& s, double sumSqBase, double sumSqOut, double peakCode)
	{
		if (s.pixelCount == 0)
		{
			s.valid = false;
			return;
		}
		s.baselineMse = sumSqBase / static_cast<double>(s.pixelCount);
		s.outputMse = sumSqOut / static_cast<double>(s.pixelCount);
		const bool okBase = ComputePsnrDb(s.baselineMse, peakCode, s.baselinePsnrDb);
		const bool okOut = ComputePsnrDb(s.outputMse, peakCode, s.outputPsnrDb);
		s.valid = okBase && okOut;
		s.deltaDb = s.valid ? (s.outputPsnrDb - s.baselinePsnrDb) : 0.0;
	}

	// Evaluate W1-W4 worst-area masks and worst-5% trackable cell delta-dB over a w x h plane.
	// `maskBits` has size w * h with bitwise OR of WorstAreaBit flags.
	inline WorstAreaReport EvaluateWorstAreaMasks(
		const double* master,
		const double* received,
		const double* output,
		const uint8_t* maskBits,
		int w,
		int h,
		int cellPx = kCanonicalBlockPx,
		double peakCode = 1023.0)
	{
		WorstAreaReport rep;
		if (master == nullptr || received == nullptr || output == nullptr || maskBits == nullptr ||
		    w <= 0 || h <= 0 || cellPx <= 0 || !std::isfinite(peakCode) || peakCode <= 0.0)
		{
			return rep;
		}

		double sumBase[5] = {};
		double sumOut[5] = {};
		size_t cnt[5] = {};

		// W1 banding proxy: sum of excess step magnitudes |diff_x(img) - diff_x(master)| inside W1.
		double w1ErrStepBase = 0.0;
		double w1ErrStepOut = 0.0;

		const size_t totalPx = static_cast<size_t>(w) * static_cast<size_t>(h);
		for (size_t i = 0; i < totalPx; ++i)
		{
			const double m = master[i];
			const double r = received[i];
			const double o = output[i];
			if (!std::isfinite(m) || !std::isfinite(r) || !std::isfinite(o))
			{
				++rep.nonFiniteCount;
				continue;
			}
			const double eb = (r - m) * (r - m);
			const double eo = (o - m) * (o - m);

			sumBase[0] += eb; sumOut[0] += eo; ++cnt[0];
			const uint8_t bits = maskBits[i];
			if (bits & kMaskW1BandedSky)         { sumBase[1] += eb; sumOut[1] += eo; ++cnt[1]; }
			if (bits & kMaskW2DarkStill)         { sumBase[2] += eb; sumOut[2] += eo; ++cnt[2]; }
			if (bits & kMaskW3BetweenKeyframes)  { sumBase[3] += eb; sumOut[3] += eo; ++cnt[3]; }
			if (bits & kMaskW4ChromaEdges)       { sumBase[4] += eb; sumOut[4] += eo; ++cnt[4]; }
		}

		if (rep.nonFiniteCount > 0)
		{
			rep.valid = false;
			return rep;
		}

		// W1 horizontal step-error reduction (banding step proxy).
		for (int y = 0; y < h; ++y)
		{
			for (int x = 1; x < w; ++x)
			{
				const size_t idx = static_cast<size_t>(y) * w + x;
				if ((maskBits[idx] & kMaskW1BandedSky) && (maskBits[idx - 1] & kMaskW1BandedSky))
				{
					const double dm = master[idx] - master[idx - 1];
					const double dr = received[idx] - received[idx - 1];
					const double dout = output[idx] - output[idx - 1];
					w1ErrStepBase += std::fabs(dr - dm);
					w1ErrStepOut += std::fabs(dout - dm);
				}
			}
		}
		if (w1ErrStepBase > kMetricNumFloor)
			rep.w1BandingStepReduction = (w1ErrStepBase - w1ErrStepOut) / w1ErrStepBase;

		rep.global.pixelCount = cnt[0];
		rep.w1BandedSky.pixelCount = cnt[1];
		rep.w2DarkStill.pixelCount = cnt[2];
		rep.w3BetweenKeyframes.pixelCount = cnt[3];
		rep.w4ChromaEdges.pixelCount = cnt[4];

		FinalizeRegionPsnr(rep.global, sumBase[0], sumOut[0], peakCode);
		FinalizeRegionPsnr(rep.w1BandedSky, sumBase[1], sumOut[1], peakCode);
		FinalizeRegionPsnr(rep.w2DarkStill, sumBase[2], sumOut[2], peakCode);
		FinalizeRegionPsnr(rep.w3BetweenKeyframes, sumBase[3], sumOut[3], peakCode);
		FinalizeRegionPsnr(rep.w4ChromaEdges, sumBase[4], sumOut[4], peakCode);

		// Per-cell trackable evaluation for worst-5% metric (plan s3.3 P2).
		struct CellEval { double baseMse; double deltaDb; };
		std::vector<CellEval> cells;
		std::vector<double> baseMses;
		for (int cy = 0; cy < h; cy += cellPx)
		{
			const int yEnd = (cy + cellPx < h) ? (cy + cellPx) : h;
			for (int cx = 0; cx < w; cx += cellPx)
			{
				const int xEnd = (cx + cellPx < w) ? (cx + cellPx) : w;
				double sb = 0.0, so = 0.0;
				size_t nTrack = 0;
				for (int y = cy; y < yEnd; ++y)
				{
					for (int x = cx; x < xEnd; ++x)
					{
						const size_t idx = static_cast<size_t>(y) * w + x;
						if (maskBits[idx] & kMaskTrackable)
						{
							const double eb = received[idx] - master[idx];
							const double eo = output[idx] - master[idx];
							sb += eb * eb;
							so += eo * eo;
							++nTrack;
						}
					}
				}
				if (nTrack > 0)
				{
					const double mb = sb / static_cast<double>(nTrack);
					const double mo = so / static_cast<double>(nTrack);
					double dbB = 0.0, dbO = 0.0;
					if (ComputePsnrDb(mb, peakCode, dbB) && ComputePsnrDb(mo, peakCode, dbO))
					{
						cells.push_back({ mb, dbO - dbB });
						baseMses.push_back(mb);
					}
				}
			}
		}

		rep.trackableCellCount = cells.size();
		if (!cells.empty())
		{
			// Worst 5% by received error = cells with baselineMse >= 95th percentile (via U24 RobustStats::Quantile).
			const double p95Mse = RobustStats::Quantile(baseMses, 0.95, RobustStats::RankRule::NearestRank);
			double sumDelta = 0.0;
			size_t nWorst = 0;
			size_t nWorsened = 0;
			for (const auto& c : cells)
			{
				if (c.baseMse >= p95Mse)
				{
					sumDelta += c.deltaDb;
					++nWorst;
					if (c.deltaDb < -0.1)
						++nWorsened;
				}
			}
			rep.worst5PctCellCount = nWorst;
			if (nWorst > 0)
			{
				rep.worst5PctMeanDeltaDb = sumDelta / static_cast<double>(nWorst);
				rep.worst5PctWorsenedOver01DbFrac = static_cast<double>(nWorsened) / static_cast<double>(nWorst);
			}
		}

		rep.valid = rep.global.valid;
		return rep;
	}

	// ---- Camera-Relative Speed-Bin Sharpness Evaluator (plan s1.3 & s3.3) ----
	// Camera pan row is ALWAYS kept separate from camera-relative moving-object speed bins.
	// Bin edges derived from physical motion scales:
	//   - 0.25 px: quarter-pel sub-pixel accuracy ceiling (P3r / CellTrust)
	//   - 1.0  px: 1-pixel Nyquist / kSigmaFine scale
	//   - 3.0  px: full Gaussian filter radius ceil(3 * kSigmaFine)
	//   - 8.0  px: half canonical 16-px cell width
	enum class ObjectSpeedBinId : uint8_t
	{
		Still = 0,       // [0.0, 0.25) px/frame
		Slow = 1,        // [0.25, 1.0) px/frame
		Medium = 2,      // [1.0, 3.0) px/frame
		Fast = 3,        // [3.0, 8.0) px/frame
		VeryFast = 4,    // [8.0, inf) px/frame
		Count = 5
	};

	inline ObjectSpeedBinId ClassifyObjectSpeed(double relSpeedPx)
	{
		// Derived physical bin edges (Rule 1):
		//   - 0.25 px: quarter-pel P3r accuracy ceiling
		//   - kSigmaFine (1.0 px): fine-band Gaussian sigma scale
		//   - BandRadius(kSigmaFine) (3.0 px): full fine-band filter radius
		//   - 0.5 * kCanonicalBlockPx (8.0 px): half canonical 16-px cell edge
		const double slowEdge = VpUnit::BandFromBase::kSigmaFine;
		const double medEdge = static_cast<double>(VpUnit::BandFromBase::BandRadius(VpUnit::BandFromBase::kSigmaFine));
		const double fastEdge = 0.5 * static_cast<double>(kCanonicalBlockPx);
		if (relSpeedPx < 0.25)     return ObjectSpeedBinId::Still;
		if (relSpeedPx < slowEdge) return ObjectSpeedBinId::Slow;
		if (relSpeedPx < medEdge)  return ObjectSpeedBinId::Medium;
		if (relSpeedPx < fastEdge) return ObjectSpeedBinId::Fast;
		return ObjectSpeedBinId::VeryFast;
	}

	struct SpeedBinRow
	{
		size_t pixelCount = 0;
		double masterGradEnergy = 0.0;
		double outputGradEnergy = 0.0;
		double sharpnessRetention = 1.0; // sqrt(outputGradEnergy / masterGradEnergy)
		double deltaDb = 0.0;
		bool valid = false;
	};

	struct SpeedBinReport
	{
		SpeedBinRow cameraPan;   // Camera-moving background (isCameraBg == 1, |v_cam| >= 0.25, |v_obj| < 0.25)
		std::array<SpeedBinRow, static_cast<size_t>(ObjectSpeedBinId::Count)> objectBins{};
		double worstObjectRetention = 1.0;
		ObjectSpeedBinId worstObjectBin = ObjectSpeedBinId::Still;
		size_t nonFiniteCount = 0;
		bool valid = false;
	};

	// Evaluate sharpness retention (gradient energy ratio vs master) and delta-dB per speed bin.
	// `isCameraBg` marks pixels belonging to the camera-moving background (1) vs moving/static object class (0).
	inline SpeedBinReport EvaluateSpeedBins(
		const double* master,
		const double* received,
		const double* output,
		const double* objSpeedPx,
		const double* camSpeedPx,
		const uint8_t* isCameraBg,
		int w,
		int h,
		double peakCode = 1023.0)
	{
		SpeedBinReport rep;
		if (master == nullptr || received == nullptr || output == nullptr ||
		    objSpeedPx == nullptr || camSpeedPx == nullptr || isCameraBg == nullptr ||
		    w < 2 || h < 2 || !std::isfinite(peakCode) || peakCode <= 0.0)
		{
			return rep;
		}

		struct Acc
		{
			size_t n = 0;
			double gMaster = 0.0;
			double gOut = 0.0;
			double errBase = 0.0;
			double errOut = 0.0;
		};
		Acc panAcc;
		std::array<Acc, static_cast<size_t>(ObjectSpeedBinId::Count)> objAcc{};

		for (int y = 0; y < h - 1; ++y)
		{
			for (int x = 0; x < w - 1; ++x)
			{
				const size_t i = static_cast<size_t>(y) * w + x;
				const size_t ix = i + 1;
				const size_t iy = i + static_cast<size_t>(w);
				const double m = master[i], mx = master[ix], my = master[iy];
				const double r = received[i];
				const double o = output[i], ox = output[ix], oy = output[iy];
				const double vo = objSpeedPx[i], vc = camSpeedPx[i];
				if (!std::isfinite(m) || !std::isfinite(mx) || !std::isfinite(my) ||
				    !std::isfinite(r) || !std::isfinite(o) || !std::isfinite(ox) || !std::isfinite(oy) ||
				    !std::isfinite(vo) || !std::isfinite(vc) || vo < 0.0 || vc < 0.0)
				{
					++rep.nonFiniteCount;
					continue;
				}
				const double gm = (mx - m) * (mx - m) + (my - m) * (my - m);
				const double go = (ox - o) * (ox - o) + (oy - o) * (oy - o);
				const double eb = (r - m) * (r - m);
				const double eo = (o - m) * (o - m);

				Acc* target = nullptr;
				if (isCameraBg[i] != 0 && vc >= 0.25 && vo < 0.25)
				{
					target = &panAcc;
				}
				else
				{
					const size_t binIdx = static_cast<size_t>(ClassifyObjectSpeed(vo));
					target = &objAcc[binIdx];
				}
				++target->n;
				target->gMaster += gm;
				target->gOut += go;
				target->errBase += eb;
				target->errOut += eo;
			}
		}

		if (rep.nonFiniteCount > 0)
		{
			rep.valid = false;
			return rep;
		}

		auto finalize = [peakCode](const Acc& a, SpeedBinRow& row)
		{
			row.pixelCount = a.n;
			if (a.n == 0)
			{
				row.valid = false;
				return;
			}
			const double invN = 1.0 / static_cast<double>(a.n);
			row.masterGradEnergy = a.gMaster * invN;
			row.outputGradEnergy = a.gOut * invN;
			row.sharpnessRetention = (row.masterGradEnergy > kMetricNumFloor)
				? std::sqrt(row.outputGradEnergy / row.masterGradEnergy)
				: 1.0;
			double dbB = 0.0, dbO = 0.0;
			if (ComputePsnrDb(a.errBase * invN, peakCode, dbB) &&
			    ComputePsnrDb(a.errOut * invN, peakCode, dbO))
			{
				row.deltaDb = dbO - dbB;
				row.valid = true;
			}
		};

		finalize(panAcc, rep.cameraPan);
		bool hasAnyObj = false;
		for (size_t b = 0; b < objAcc.size(); ++b)
		{
			finalize(objAcc[b], rep.objectBins[b]);
			if (rep.objectBins[b].valid)
			{
				if (!hasAnyObj || rep.objectBins[b].sharpnessRetention < rep.worstObjectRetention)
				{
					rep.worstObjectRetention = rep.objectBins[b].sharpnessRetention;
					rep.worstObjectBin = static_cast<ObjectSpeedBinId>(b);
					hasAnyObj = true;
				}
			}
		}
		rep.valid = rep.cameraPan.valid || hasAnyObj;
		return rep;
	}

	// ---- Authoritative Synthetic Grain-Transfer Evaluator (refs/111 s7.3) ----
	// Regresses output residual (output - masterClean) onto (ownGrain, foreignGrain):
	//   output - masterClean ~= betaOwn * ownGrain + betaForeign * foreignGrain
	// Also checks flat-tile std ratio and lag-1 temporal correlation rise when prevResidual is provided.
	struct GrainTransferReport
	{
		double betaOwn = 0.0;
		double betaForeign = 0.0;
		double stdRatio = 0.0;       // std(output - masterClean) / std(ownGrain)
		double lag1Corr = 0.0;       // temporal lag-1 correlation vs previous frame's residual
		double lag1Baseline = 0.0;   // baseline lag-1 correlation of pure independent grain
		double lag1Rise = 0.0;
		size_t nonFiniteCount = 0;
		bool lag1Evaluated = false;  // True ONLY when prevOutputResidual & prevOwnGrain were supplied and finite lag-1 evaluated
		bool valid = false;
		bool passesAuthoritativeBar = false;
	};

	inline GrainTransferReport EvaluateGrainTransfer(
		const double* masterClean,
		const double* ownGrain,
		const double* foreignGrain,
		const double* output,
		size_t n,
		const double* prevOutputResidual = nullptr,
		const double* prevOwnGrain = nullptr)
	{
		GrainTransferReport rep;
		if (masterClean == nullptr || ownGrain == nullptr || foreignGrain == nullptr || output == nullptr || n == 0)
			return rep;

		// Centered means in FP64.
		double meanR = 0.0, meanG0 = 0.0, meanGf = 0.0;
		for (size_t i = 0; i < n; ++i)
		{
			const double m = masterClean[i], g0 = ownGrain[i], gf = foreignGrain[i], o = output[i];
			if (!std::isfinite(m) || !std::isfinite(g0) || !std::isfinite(gf) || !std::isfinite(o))
			{
				++rep.nonFiniteCount;
				continue;
			}
			meanR += (o - m);
			meanG0 += g0;
			meanGf += gf;
		}
		if (rep.nonFiniteCount > 0)
		{
			rep.valid = false;
			return rep;
		}

		const double invN = 1.0 / static_cast<double>(n);
		meanR *= invN;
		meanG0 *= invN;
		meanGf *= invN;

		// 2x2 normal equations for [ownGrain, foreignGrain] -> residual.
		double s00 = 0.0, s01 = 0.0, s11 = 0.0;
		double b0 = 0.0, b1 = 0.0;
		double varR = 0.0;
		for (size_t i = 0; i < n; ++i)
		{
			const double r = (output[i] - masterClean[i]) - meanR;
			const double g0 = ownGrain[i] - meanG0;
			const double gf = foreignGrain[i] - meanGf;
			s00 += g0 * g0;
			s01 += g0 * gf;
			s11 += gf * gf;
			b0 += g0 * r;
			b1 += gf * r;
			varR += r * r;
		}

		const double det = s00 * s11 - s01 * s01;
		if (s00 <= kMetricNumFloor || s11 <= kMetricNumFloor || std::fabs(det) <= kMetricNumFloor * s00 * s11)
		{
			rep.valid = false;
			return rep;
		}

		rep.betaOwn = (s11 * b0 - s01 * b1) / det;
		rep.betaForeign = (-s01 * b0 + s00 * b1) / det;
		rep.stdRatio = std::sqrt(varR / s00);

		if (prevOutputResidual != nullptr && prevOwnGrain != nullptr)
		{
			double mPrevR = 0.0, mPrevG = 0.0;
			for (size_t i = 0; i < n; ++i)
			{
				if (!std::isfinite(prevOutputResidual[i]) || !std::isfinite(prevOwnGrain[i]))
				{
					++rep.nonFiniteCount;
					rep.valid = false;
					return rep;
				}
				mPrevR += prevOutputResidual[i];
				mPrevG += prevOwnGrain[i];
			}
			mPrevR *= invN;
			mPrevG *= invN;
			double covOut = 0.0, varPrevR = 0.0;
			double covBase = 0.0, varPrevG = 0.0;
			for (size_t i = 0; i < n; ++i)
			{
				const double r = (output[i] - masterClean[i]) - meanR;
				const double pr = prevOutputResidual[i] - mPrevR;
				const double g0 = ownGrain[i] - meanG0;
				const double pg = prevOwnGrain[i] - mPrevG;
				covOut += r * pr;
				varPrevR += pr * pr;
				covBase += g0 * pg;
				varPrevG += pg * pg;
			}
			if (varR > kMetricNumFloor && varPrevR > kMetricNumFloor &&
			    s00 > kMetricNumFloor && varPrevG > kMetricNumFloor)
			{
				rep.lag1Corr = covOut / std::sqrt(varR * varPrevR);
				rep.lag1Baseline = covBase / std::sqrt(s00 * varPrevG);
				rep.lag1Rise = rep.lag1Corr - rep.lag1Baseline;
				rep.lag1Evaluated = std::isfinite(rep.lag1Corr)
					&& std::isfinite(rep.lag1Baseline)
					&& std::isfinite(rep.lag1Rise);
			}
		}

		rep.valid = std::isfinite(rep.betaOwn) && std::isfinite(rep.betaForeign) && std::isfinite(rep.stdRatio);
		rep.passesAuthoritativeBar = rep.valid
			&& rep.lag1Evaluated
			&& (rep.betaOwn >= kGrainBarMinBetaOwn)
			&& (std::fabs(rep.betaForeign) <= kGrainBarMaxBetaForeign)
			&& (std::fabs(rep.stdRatio - 1.0) <= kGrainBarMaxRmsError)
			&& (rep.lag1Rise <= kGrainBarMaxLag1Rise);
		return rep;
	}

	// ---- P5 0.5-4 Hz pumping / flicker energy (99c P5; 115 TD #40 "0.5-4 Hz pumping fails"; lead log DUP-5) ----
	// The ONE C++ implementation. It replaces the private copies in TdV2RealClipEvalTests.cpp
	// (ComputeFlickerBandEnergy05To4Hz) and TdV2UpgradeCpuTests.cpp (compute05To4HzEnergy), bit-identically
	// (golden values in TdV2MetricsFlickerSeamTests.cpp). The Python mirror is report.py flicker_ratio (lead).
	//
	// Definition (exact, so a mirror can match it):
	//   cells      cw = ceil(w / cellPx), ch = ceil(h / cellPx), cell index c = cy * cw + cx; edge cells are partial.
	//   series     s[t][c] = (1 / n_c) * sum over the pixels of cell c, row-major (y then x), of (plane_t - ref_t),
	//              n_c = pixel count of the cell (256 for a full 16-px cell). Stored t-major: s[t * nCells + c].
	//   bins       k = 1 .. floor(T / 2) with loHz - 1e-6 <= k * fps / T <= hiHz + 1e-6 (DC never included; the
	//              1e-6 Hz slack keeps a bin that lies on a band edge in exact arithmetic, e.g. k fps / T = 4.0,
	//              inside despite rounding of k * fps / T). Defaults loHz = 0.5, hiHz = 4.0 (115 TD #40).
	//   power      P(k, c) = (Re^2 + Im^2) / T^2 with Re = sum_t s[t][c] cos(a), Im = -sum_t s[t][c] sin(a),
	//              a = (2 pi (k t)) / T, accumulated k-outer, c-middle, t-inner (the order the copies used).
	//   energy     E = (sum over in-band k and all c of P(k, c)) / nCells.  Not normalised per bin: callers compare
	//              E(output) / E(received) on the same T, fps and cells (a ratio <= 1 = no added pumping).
	//   valid      false when no bin falls in the band, an input is empty, fps <= 0 or any series value is non-finite
	//              (non-finite fails closed with a count, Rule 4); energy is then 0.
	// The numpy rfft form (report.py) is the same sum: |rfft(s)[k]|^2 / T^2 per cell (report.py omits the 1/T^2 and
	// the / nCells, which cancel in its ratio).
	constexpr double kFlickerBandLoHz = 0.5;
	constexpr double kFlickerBandHiHz = 4.0;
	constexpr double kFlickerBandEdgeSlackHz = 1e-6;
	constexpr double kMetricPi = 3.14159265358979323846;

	struct FlickerBandReport
	{
		double energy = 0.0;
		size_t binCount = 0;     // in-band DFT bins used
		size_t cellCount = 0;
		size_t frameCount = 0;
		size_t nonFiniteCount = 0;
		bool valid = false;
	};

	inline int MetricCellCount(int extentPx, int cellPx)
	{
		return (extentPx > 0 && cellPx > 0) ? (extentPx + cellPx - 1) / cellPx : 0;
	}

	// Per-cell mean of (plane - reference) for one frame; outCellMeans has ceil(w/cellPx) * ceil(h/cellPx) entries.
	// Returns false (outputs untouched) on null pointers or a non-positive size.
	inline bool ComputeCellMeanResidual(
		const double* plane,
		const double* reference,
		int w,
		int h,
		int cellPx,
		double* outCellMeans)
	{
		if (plane == nullptr || reference == nullptr || outCellMeans == nullptr || w <= 0 || h <= 0 || cellPx <= 0)
			return false;
		const int cw = MetricCellCount(w, cellPx);
		const int ch = MetricCellCount(h, cellPx);
		for (int cy = 0; cy < ch; ++cy)
		{
			const int y0 = cy * cellPx;
			const int y1 = (y0 + cellPx < h) ? (y0 + cellPx) : h;
			for (int cx = 0; cx < cw; ++cx)
			{
				const int x0 = cx * cellPx;
				const int x1 = (x0 + cellPx < w) ? (x0 + cellPx) : w;
				double sumDiff = 0.0;
				size_t cnt = 0;
				for (int y = y0; y < y1; ++y)
				{
					const size_t row = static_cast<size_t>(y) * static_cast<size_t>(w);
					for (int x = x0; x < x1; ++x)
					{
						sumDiff += (plane[row + x] - reference[row + x]);
						++cnt;
					}
				}
				outCellMeans[static_cast<size_t>(cy) * cw + cx] = cnt > 0 ? (sumDiff / static_cast<double>(cnt)) : 0.0;
			}
		}
		return true;
	}

	// Band energy of a t-major per-cell series (see the definition above).
	inline FlickerBandReport ComputeFlickerBandEnergy(
		const double* cellSeries,
		size_t frameCount,
		size_t cellCount,
		double fps,
		double loHz = kFlickerBandLoHz,
		double hiHz = kFlickerBandHiHz)
	{
		FlickerBandReport rep;
		rep.frameCount = frameCount;
		rep.cellCount = cellCount;
		if (cellSeries == nullptr || frameCount == 0 || cellCount == 0 || !std::isfinite(fps) || fps <= 0.0 ||
		    !std::isfinite(loHz) || !std::isfinite(hiHz))
			return rep;
		const size_t n = frameCount * cellCount;
		for (size_t i = 0; i < n; ++i)
		{
			if (!std::isfinite(cellSeries[i]))
				++rep.nonFiniteCount;
		}
		if (rep.nonFiniteCount > 0)
			return rep;

		const size_t T = frameCount;
		double totalPower = 0.0;
		for (size_t k = 1; k <= T / 2; ++k)
		{
			const double freqHz = (static_cast<double>(k) * fps) / static_cast<double>(T);
			if (freqHz < loHz - kFlickerBandEdgeSlackHz || freqHz > hiHz + kFlickerBandEdgeSlackHz)
				continue;
			++rep.binCount;
			for (size_t c = 0; c < cellCount; ++c)
			{
				double re = 0.0;
				double im = 0.0;
				for (size_t t = 0; t < T; ++t)
				{
					const double ang = (2.0 * kMetricPi * static_cast<double>(k * t)) / static_cast<double>(T);
					const double v = cellSeries[t * cellCount + c];
					re += v * std::cos(ang);
					im -= v * std::sin(ang);
				}
				totalPower += (re * re + im * im) / static_cast<double>(T * T);
			}
		}
		if (rep.binCount == 0)
			return rep;
		rep.energy = totalPower / static_cast<double>(cellCount);
		rep.valid = std::isfinite(rep.energy);
		if (!rep.valid)
			rep.energy = 0.0;
		return rep;
	}

	// Convenience: build the cell-mean residual series from frameCount planes and references (all w x h, row-major,
	// one reference per frame; a still reference may repeat the same pointer) and return its band energy.
	inline FlickerBandReport ComputeFlickerBandEnergyOfPlanes(
		const double* const* planes,
		const double* const* references,
		size_t frameCount,
		int w,
		int h,
		int cellPx,
		double fps,
		double loHz = kFlickerBandLoHz,
		double hiHz = kFlickerBandHiHz)
	{
		FlickerBandReport rep;
		rep.frameCount = frameCount;
		const int cw = MetricCellCount(w, cellPx);
		const int ch = MetricCellCount(h, cellPx);
		const size_t nCells = static_cast<size_t>(cw) * static_cast<size_t>(ch);
		rep.cellCount = nCells;
		if (planes == nullptr || references == nullptr || frameCount == 0 || nCells == 0)
			return rep;
		std::vector<double> series(frameCount * nCells, 0.0);
		for (size_t t = 0; t < frameCount; ++t)
		{
			if (!ComputeCellMeanResidual(planes[t], references[t], w, h, cellPx, series.data() + t * nCells))
				return rep;
		}
		return ComputeFlickerBandEnergy(series.data(), frameCount, nCells, fps, loHz, hiHz);
	}

	// ---- Veto seam metric (design note C8 / C23: feathered vetoes accepted on numbers) ----
	// Input: a TD delta plane d = output - received (w x h, row-major) and the per-cell weight map (cw x ch, index
	// cy * cw + cx, cells as in the P5 definition). A cell is VETOED when its weight is exactly 0 and ACTIVE when > 0.
	// A step is the difference of d between two 4-neighbour pixels: g = d(x+1, y) - d(x, y) (horizontal) or
	// d(x, y+1) - d(x, y) (vertical).
	//   seam pairs      steps whose two pixels lie in different cells, one vetoed and one active (pixels on a
	//                   veto / active cell edge). E_seam = mean g^2 over them.
	//   interior pairs  steps whose two pixels lie in the same ACTIVE cell that has a vetoed 4-neighbour cell (the
	//                   cells where a feather lives), pooled per direction: E_h, E_v = mean g^2 of horizontal /
	//                   vertical interior steps (0 when there are none).
	//   reference       E_ref = (n_seam_h * E_h + n_seam_v * E_v) / (n_seam_h + n_seam_v): each seam step is compared
	//                   with interior steps of the SAME direction, so a ramp that continues across the edge at the
	//                   interior slope scores exactly 0.5.
	//   index           S = E_seam / (E_seam + E_ref) in [0, 1]. S = 0 when E_seam + E_ref <= kMetricNumFloor (a flat
	//                   delta). Anchors on PIECEWISE-SMOOTH FIXTURES ONLY: 1 = a hard step with flat cells, 0.5 = the
	//                   edge step is no larger than the inside steps (a C0 linear ramp), -> 0 for a C1 ramp (its edge
	//                   step is second order in 1 / cellPx).
	//   use             a SAME-CONTENT A/B measure only (opus audit MEDIUM-1): compare a feathered veto with a hard veto
	//                   on the SAME delta. On a textured delta the interior steps carry the texture, so even a hard cut
	//                   scores well below 1: for i.i.d. texture of variance s^2 on a DC offset m, E_seam ~ s^2 + m^2 and
	//                   E_ref ~ 2 s^2, so S ~ (s^2 + m^2) / (3 s^2 + m^2) (audit simulations: white noise sigma 3 ~0.42,
	//                   DC 2 plus noise ~0.47; the textured test fixture, 32 seam pairs, gives 0.51). Never compare S
	//                   with an absolute threshold.
	//   measured        false ("not measured", S = 0) when no seam pair exists (no vetoed cell next to an active one).
	//   valid           false on bad sizes / pointers, a non-finite delta, or a negative / non-finite weight
	//                   (fail closed with a count, Rule 4).
	// No tuning constants: the only number is the numerical floor kMetricNumFloor.
	struct VetoSeamReport
	{
		double seamIndex = 0.0;
		double seamEnergy = 0.0;        // E_seam
		double interiorEnergy = 0.0;    // E_ref (direction-matched)
		size_t seamPairCount = 0;       // pixel pairs on a veto / active edge used for E_seam (h + v)
		size_t seamPairCountH = 0;
		size_t seamPairCountV = 0;
		size_t interiorPairCount = 0;   // interior pixel pairs used for E_h and E_v
		size_t vetoedCellCount = 0;
		size_t nonFiniteCount = 0;
		bool measured = false;
		bool valid = false;
	};

	inline VetoSeamReport EvaluateVetoSeams(
		const double* delta,
		int w,
		int h,
		const double* cellWeight,
		int cellPx = kCanonicalBlockPx)
	{
		VetoSeamReport rep;
		if (delta == nullptr || cellWeight == nullptr || w <= 0 || h <= 0 || cellPx <= 0)
			return rep;
		const int cw = MetricCellCount(w, cellPx);
		const int ch = MetricCellCount(h, cellPx);
		const size_t nCells = static_cast<size_t>(cw) * static_cast<size_t>(ch);
		for (size_t c = 0; c < nCells; ++c)
		{
			if (!std::isfinite(cellWeight[c]) || cellWeight[c] < 0.0)
				++rep.nonFiniteCount;
			else if (cellWeight[c] == 0.0)
				++rep.vetoedCellCount;
		}
		const size_t nPx = static_cast<size_t>(w) * static_cast<size_t>(h);
		for (size_t i = 0; i < nPx; ++i)
		{
			if (!std::isfinite(delta[i]))
				++rep.nonFiniteCount;
		}
		if (rep.nonFiniteCount > 0)
			return rep;

		std::vector<uint8_t> vetoed(nCells, 0), feather(nCells, 0);
		for (size_t c = 0; c < nCells; ++c)
			vetoed[c] = (cellWeight[c] == 0.0) ? 1u : 0u;
		for (int cy = 0; cy < ch; ++cy)
		{
			for (int cx = 0; cx < cw; ++cx)
			{
				const size_t c = static_cast<size_t>(cy) * cw + cx;
				if (vetoed[c] != 0)
					continue;
				const bool nb = (cx > 0 && vetoed[c - 1] != 0) || (cx + 1 < cw && vetoed[c + 1] != 0) ||
					(cy > 0 && vetoed[c - static_cast<size_t>(cw)] != 0) ||
					(cy + 1 < ch && vetoed[c + static_cast<size_t>(cw)] != 0);
				feather[c] = nb ? 1u : 0u;
			}
		}

		double sumSeamH = 0.0, sumSeamV = 0.0, sumIntH = 0.0, sumIntV = 0.0;
		size_t nIntH = 0, nIntV = 0;
		for (int y = 0; y < h; ++y)
		{
			const size_t cyRow = static_cast<size_t>(y / cellPx) * cw;
			for (int x = 0; x < w; ++x)
			{
				const size_t i = static_cast<size_t>(y) * w + x;
				const size_t ca = cyRow + static_cast<size_t>(x / cellPx);
				if (x + 1 < w)
				{
					const size_t cb = cyRow + static_cast<size_t>((x + 1) / cellPx);
					const double g = delta[i + 1] - delta[i];
					if (ca != cb)
					{
						if (vetoed[ca] != vetoed[cb]) { sumSeamH += g * g; ++rep.seamPairCountH; }
					}
					else if (feather[ca] != 0) { sumIntH += g * g; ++nIntH; }
				}
				if (y + 1 < h)
				{
					const size_t cb = static_cast<size_t>((y + 1) / cellPx) * cw + static_cast<size_t>(x / cellPx);
					const double g = delta[i + static_cast<size_t>(w)] - delta[i];
					if (ca != cb)
					{
						if (vetoed[ca] != vetoed[cb]) { sumSeamV += g * g; ++rep.seamPairCountV; }
					}
					else if (feather[ca] != 0) { sumIntV += g * g; ++nIntV; }
				}
			}
		}

		rep.seamPairCount = rep.seamPairCountH + rep.seamPairCountV;
		rep.interiorPairCount = nIntH + nIntV;
		rep.valid = true;
		if (rep.seamPairCount == 0)
			return rep; // not measured: no veto / active edge
		rep.measured = true;
		const double nSeam = static_cast<double>(rep.seamPairCount);
		rep.seamEnergy = (sumSeamH + sumSeamV) / nSeam;
		const double eH = nIntH > 0 ? sumIntH / static_cast<double>(nIntH) : 0.0;
		const double eV = nIntV > 0 ? sumIntV / static_cast<double>(nIntV) : 0.0;
		rep.interiorEnergy = (static_cast<double>(rep.seamPairCountH) * eH + static_cast<double>(rep.seamPairCountV) * eV) / nSeam;
		const double denom = rep.seamEnergy + rep.interiorEnergy;
		rep.seamIndex = denom > kMetricNumFloor ? (rep.seamEnergy / denom) : 0.0;
		return rep;
	}
}
