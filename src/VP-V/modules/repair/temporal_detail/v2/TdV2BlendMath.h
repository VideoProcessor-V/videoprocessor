// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 — Stage TD-S1 (2026-11-23_TD-consolidated-plan.md s1.1, s1.2, s1.7, s3.2):
// Exact refs/111 quantization-cell blend mathematics:
//   - FP32 centered second-moment covariance accumulation (never FP16, avoiding 10/12-bit cancellation)
//   - Closed-form unbiased optimal blend w* = (C + eps I)^-1 c with convex clip (w_k >= 0, sum w_k <= 1)
//   - Per-pixel 3-sigma Huber outlier taper psi(r) = min(1, 9 / r)
//   - Spatial-only block weight interpolation (ZERO temporal weight ramps)
//   - Blind c estimators: A1 (grain-corrected Three-Cornered Hat), A2 (Laplacian rounding cells), A3 = min(A1, A2)
//   - Both STRICT and CELL residual projection (8x8 DCT transform-identified + visible transform-unknown pixel bound)
//   - Non-finite fail-closed behavior with visible StandInRegistry telemetry
//
// Every constant is mathematically or physically derived and documented inline (Rule 1).
// Header-only, C++14/17, no Windows headers.
#pragma once

#include <VP-V/core/Ramp.h>
#include <VP-V/core/RobustStats.h>
#include <VP-V/modules/motion/estimation/composed/WarpSampler.h>
#include <VP-V/modules/repair/grain_split/shared/BandFromBase.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace TdV2
{
	// Maximum simultaneous references supported by closed-form K x K covariance solve:
	//   y_1 = prev peak, y_2 = next peak, y_3 = recurrent carry-forward, y_4 = optional long-reach I-anchor.
	constexpr int kMaxBlendRefs = 4;

	// ---- Rule-1 Derived Mathematical & Physical Constants ----

	// Huber pixel outlier knee: r = d^2 / C_kk > 3^2 = 9 (standard 3-sigma Gaussian tail P(|z| > 3) = 0.27%, refs/111:255).
	constexpr double kHuberKneeSq = 9.0;

	// CHR-HIGH-4 anchor held-out veto (CPU TdV2Chroma.cpp and GPU TdV2ChromaGpu.cpp share these):
	// mid-band NCC floor cap (a coarse "same structure" bar) and the mid-variance floor factor (2 * gainMid * quant variance).
	constexpr double kAnchorHeldOutNccCap = 0.5;
	constexpr double kAnchorHeldOutMidFloorFactor = 2.0;

	// Pixel-domain band bound multiplier kappa_c when codec transform is unknown (TD-U3 / Owner D3):
	// strict default 1.0, adjustable range [1.0, 3.0].
	constexpr double kPixelBoundKappaMin = 1.0;
	constexpr double kPixelBoundKappaMax = 3.0;
	constexpr double kPixelBoundKappaDefault = 1.0;
	constexpr double kPixelBoundSigma = kPixelBoundKappaDefault;

	inline double ClampPixelBoundKappa(double kappa)
	{
		if (!std::isfinite(kappa))
			return kPixelBoundKappaDefault;
		if (kappa < kPixelBoundKappaMin)
			return kPixelBoundKappaMin;
		if (kappa > kPixelBoundKappaMax)
			return kPixelBoundKappaMax;
		return kappa;
	}

	// H-band upper Gaussian cutoff bounds derived directly from U2 VpUnit::BandFromBase::kSigmaFine (Rule 1: zero magic numbers).
	// Continuous 1D Gaussian half-power frequency normalized to Nyquist is f_{-3dB}(sigma) = sqrt(ln 2) / (pi * sigma):
	//   - sigma == 0.0: disabled / full Nyquist (H_td = I - G(kSigmaFine), G_top = 0).
	//   - 0.0 < sigma < kSigmaFine (1.0 px): f_{-3dB}(sigma) > f_{-3dB}(kSigmaFine) (~= 0.2650 Nyquist), forming a strictly
	//     positive-gain Difference-of-Gaussians passband H_td = G(sigma) - G(kSigmaFine) while G_top = I - G(sigma) passes untouched.
	//   - sigma >= kSigmaFine is physically invalid (phase-inverted / empty passband) and rejected by schema validation.
	constexpr double kHBandTopSigmaOff = 0.0;
	constexpr double kHBandTopSigmaUpperExclusive = VpUnit::BandFromBase::kSigmaFine;

	inline bool IsValidHBandTopSigma(double sigmaTop)
	{
		return std::isfinite(sigmaTop) &&
		       sigmaTop >= kHBandTopSigmaOff &&
		       sigmaTop < kHBandTopSigmaUpperExclusive;
	}

	inline double ClampHBandTopSigma(double sigmaTop)
	{
		if (!std::isfinite(sigmaTop) || sigmaTop <= kHBandTopSigmaOff)
			return kHBandTopSigmaOff;
		if (sigmaTop >= kHBandTopSigmaUpperExclusive)
		{
			// Defensive engine clamp for programmatic Config callers; ParseTdV2Settings / VpvSchemaKeys reject >= kSigmaFine.
			return std::nextafter(kHBandTopSigmaUpperExclusive, kHBandTopSigmaOff);
		}
		return sigmaTop;
	}

	// Zero temporal weight ramp invariant (99 s2.1 M2, refs/111:212): weights are interpolated spatially only.
	constexpr double kTemporalWeightRamp = 0.0;

	// Exact 2D separable white-noise variance transfer gains ||H_j||_2^2 of U2 BandFromBase filters:
	//   L  = G(kSigmaBase), M = G(kSigmaFine) - G(kSigmaBase), H = I - G(kSigmaFine),
	//   D3 = G(kSigmaBase) - G(kSigmaLow) (low-mid focus band).
	// For unit-variance uncorrelated white pixel noise (grain or white quantization error), the exact
	// per-band variance is sigma^2 * gain_j (NO re-normalization by 0.809, because D1+D2+L=I has nonzero
	// cross-covariance terms between overlapping filter bands; re-normalizing would over-subtract by +23.6%).
	struct BandWhiteNoiseGains
	{
		double low = 0.0;        // ||G(2.5)||_2^2 ~= 0.0127
		double mid = 0.0;        // ||G(1.0) - G(2.5)||_2^2 ~= 0.0485
		double fine = 0.0;       // ||I - G(1.0)||_2^2 ~= 0.7613 (or ||G(sigmaTop) - G(1.0)||_2^2 when sigmaTop > 0)
		double d3 = 0.0;         // ||G(2.5) - G(6.0)||_2^2 ~= 0.0074
		double top = 0.0;        // ||I - G(sigmaTop)||_2^2 (0.0 when sigmaTop <= 0; omitted top-octave grain residual gain)
		// Exact 2D white-noise projection <H_b G, G> / Var(G) = h_b[0, 0] (partition of unity: low+mid+fine+top == 1.0).
		double originLow = 0.0;  // g2(0)^2 ~= 0.0255
		double originMid = 0.0;  // g1(0)^2 - g2(0)^2 ~= 0.1338
		double originFine = 0.0; // 1 - g1(0)^2 ~= 0.8408 (or g0(0)^2 - g1(0)^2 when sigmaTop > 0)
		double originTop = 0.0;  // 1 - g0(0)^2 (0.0 when sigmaTop <= 0)
	};

	inline BandWhiteNoiseGains ComputeBandWhiteNoiseGains(double sigmaTop = 0.0)
	{
		const double effTop = ClampHBandTopSigma(sigmaTop);
		const auto g1 = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaFine, 3.0, true, 0.0);
		const auto g2 = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaBase, 3.0, true, 0.0);
		const auto g3 = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaLow,  3.0, true, 0.0);
		const int r1 = static_cast<int>(g1.size() / 2);
		const int r2 = static_cast<int>(g2.size() / 2);
		const int r3 = static_cast<int>(g3.size() / 2);

		double sum1Sq = 0.0;
		for (double t : g1) sum1Sq += t * t;
		double sum2Sq = 0.0;
		for (double t : g2) sum2Sq += t * t;
		double sum3Sq = 0.0;
		for (double t : g3) sum3Sq += t * t;

		const int rMin12 = (std::min)(r1, r2);
		double dot12 = 0.0;
		for (int k = -rMin12; k <= rMin12; ++k)
			dot12 += g1[static_cast<size_t>(k + r1)] * g2[static_cast<size_t>(k + r2)];

		const int rMin23 = (std::min)(r2, r3);
		double dot23 = 0.0;
		for (int k = -rMin23; k <= rMin23; ++k)
			dot23 += g2[static_cast<size_t>(k + r2)] * g3[static_cast<size_t>(k + r3)];

		const double g1_0 = g1[static_cast<size_t>(r1)];
		const double g2_0 = g2[static_cast<size_t>(r2)];
		const double normG1Sq = sum1Sq * sum1Sq;
		const double normG2Sq = sum2Sq * sum2Sq;
		const double normG3Sq = sum3Sq * sum3Sq;
		const double cross12Sq = dot12 * dot12;
		const double cross23Sq = dot23 * dot23;

		BandWhiteNoiseGains out;
		out.low = normG2Sq;
		out.mid = normG1Sq - 2.0 * cross12Sq + normG2Sq;
		out.d3 = normG2Sq - 2.0 * cross23Sq + normG3Sq;
		out.originLow = g2_0 * g2_0;
		out.originMid = g1_0 * g1_0 - g2_0 * g2_0;
		if (!(effTop > 0.0))
		{
			out.fine = 1.0 - 2.0 * (g1_0 * g1_0) + normG1Sq;
			out.originFine = 1.0 - g1_0 * g1_0;
			return out;
		}

		// Exact 2D separable Parseval white-noise variance transfer for H_td = (g0 x g0) - (g1 x g1):
		//   ||g0 x g0 - g1 x g1||_F^2 = (||g0||_2^2)^2 - 2 * (<g0, g1>)^2 + (||g1||_2^2)^2,
		//   originFine = h_td[0, 0]   = g0(0)^2 - g1(0)^2,
		//   top = ||I - g0 x g0||_F^2 = 1 - 2 * g0(0)^2 + (||g0||_2^2)^2,  originTop = 1 - g0(0)^2.
		const auto g0 = VpUnit::BandFromBase::Taps<double>(effTop, 3.0, true, 0.0);
		const int r0 = static_cast<int>(g0.size() / 2);
		const int rMax01 = (std::max)(r0, r1);
		double sum0Sq = 0.0;
		for (double t : g0) sum0Sq += t * t;
		double dd01 = 0.0, ss01 = 0.0, ds01 = 0.0;
		for (int k = -rMax01; k <= rMax01; ++k)
		{
			const double v0 = (std::abs(k) <= r0) ? g0[static_cast<size_t>(k + r0)] : 0.0;
			const double v1 = (std::abs(k) <= r1) ? g1[static_cast<size_t>(k + r1)] : 0.0;
			const double dk = v0 - v1;
			const double sk = v0 + v1;
			dd01 += dk * dk;
			ss01 += sk * sk;
			ds01 += dk * sk;
		}
		const double g0_0 = g0[static_cast<size_t>(r0)];
		const double normG0Sq = sum0Sq * sum0Sq;

		out.fine = (std::max)(0.0, 0.5 * (dd01 * ss01 + ds01 * ds01));
		out.top = (std::max)(0.0, 1.0 - 2.0 * (g0_0 * g0_0) + normG0Sq);
		out.originFine = (std::max)(0.0, (g0_0 - g1_0) * (g0_0 + g1_0));
		out.originTop = (std::max)(0.0, 1.0 - g0_0 * g0_0);
		return out;
	}

	// Exact 2D white-noise variance gain of intra-cell demeaned low-pass L = G(kSigmaBase) on a cell of size (cellW x cellH).
	// Derived strictly from BandFromBase::Taps(kSigmaBase): E[Var_cell(G(2.5)*w)] = ||g2||_2^4 - eBar1D(cellW) * eBar1D(cellH).
	inline double ComputeDemeanedLowBandWhiteNoiseGain(int cellW, int cellH)
	{
		const int mw = (std::max)(1, cellW);
		const int mh = (std::max)(1, cellH);
		const auto g2 = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaBase, 3.0, true, 0.0);
		const int r2 = static_cast<int>(g2.size() / 2);
		double sum2Sq = 0.0;
		for (double t : g2) sum2Sq += t * t;
		auto meanEnergy1D = [&](int m) -> double
		{
			const double invM = 1.0 / static_cast<double>(m);
			double eSum = 0.0;
			for (int k = -r2; k < m + r2; ++k)
			{
				double acc = 0.0;
				const int i0 = (std::max)(0, k - r2);
				const int i1 = (std::min)(m - 1, k + r2);
				for (int i = i0; i <= i1; ++i)
					acc += g2[static_cast<size_t>(i - k + r2)];
				const double c = acc * invM;
				eSum += c * c;
			}
			return eSum;
		};
		const double normG2Sq = sum2Sq * sum2Sq;
		const double mean2D = meanEnergy1D(mw) * meanEnergy1D(mh);
		return (std::max)(0.0, normG2Sq - mean2D);
	}

	// Nominal codec dead-zone rounding offsets phi (refs/111:180: standard x264 / HM / HEVC inter 1/6, intra 1/3)
	// and unbiased uniform integer output rounding (phi = 1/2, exact 1-LSB code step = 1.0 at any bit depth).
	constexpr double kDeadZonePhiInter = 1.0 / 6.0;
	constexpr double kDeadZonePhiIntra = 1.0 / 3.0;
	constexpr double kUniformRoundingPhi = 0.5;
	constexpr double kDefaultStepPriorLsb = 1.0;

	// Strictly numerical singularity & conditioning guards (Rule 1: never physical thresholds).
	// Regularization floor (1e-9) and Gaussian-elimination pivot singularity floor (1e-12) are strictly separated
	// so well-conditioned tiny-scale matrices never falsely trip pivot singularity and rank-deficient matrices do.
	constexpr double kSolveNumericalFloor = 1e-9;
	constexpr double kSolvePivotFloor = 1e-12;
	constexpr double kDefaultTraceRegScale = 1e-2;   // refs/111:211 diagonal conditioning 0.01 * mean(diag C)
	constexpr double kSmallArgTaylorCutoff = 1e-3;   // Switch to 4th-order Taylor series to prevent 0/0 cancellation
	constexpr double kDctPi = 3.14159265358979323846;

	// ---- SOTA #1: Per-Cell AQ & ST.2084 PQ Step Scaling (Rule 1: Derived Codec & SMPTE ST 2084 Physics) ----
	// Physical step-scale bounds: +/- 4 octaves = +/- 24 QP steps (exact 6-QP doubling law 2^(dQP/6)), spanning [1/16, 16].
	constexpr double kCellStepScaleMin = 1.0 / 16.0;
	constexpr double kCellStepScaleMax = 16.0;
	// ST.2084 PQ shadow sensitivity weight bounds (TD-U3 / M-6): PQ perceptual factor may ONLY tighten
	// down to 1/4 in deep shadows relative to ITU-R BT.2408 diffuse white (203 nits), NEVER widen beyond 1.0.
	constexpr double kPqStepWeightMin = 0.25;
	constexpr double kPqStepWeightMax = 1.0;

	// Compute per-cell quantization step scale factor combining:
	//   1) Optional HEVC / AVC / AV1 standard 6-QP step doubling law: 2^(cellQpDelta / 6) (clamped to +/- 24 QP => [1/16, 16]),
	//      gated behind `enableAqStepScaling` (TD-U3 / M-6: OFF by default until a live HDMI AQ producer exists).
	//   2) Exact SMPTE ST 2084 PQ EOTF logarithmic slope (Weber contrast per unit PQ code) relative to
	//      ITU-R BT.2408 HDR diffuse white (203 nits) when `isPqHdr == true`:
	//        S(e) = d(ln L)/de = (1/M1) * (1/(p - C1) + C3/(C2 - C3*p)) * (p / (M2 * e)),  p = e^(1/M2)
	//        pqWeight(e) = clamp(S(e_203) / S(e), 1/4, 1.0)
	//      At >= 203 nits: pqWeight == 1.0 (never widens); in deep PQ shadows where 1 code step causes a larger relative
	//      luminance jump, pqWeight tightens smoothly down to 0.25 to respect PQ shadow JND sensitivity.
	// When !enableAqStepScaling and !isPqHdr, returns exact 1.0 (100% baseline identity).
	inline double ComputeCellStepScale(
		double cellQpDelta,
		double cellMeanPqCode,
		bool isPqHdr,
		double sourceBits = 10.0,
		bool enableAqStepScaling = false)
	{
		if (!std::isfinite(cellQpDelta))
			return 1.0;
		const double clampedQp = cellQpDelta < -24.0 ? -24.0 : (cellQpDelta > 24.0 ? 24.0 : cellQpDelta);
		const double aqScale = enableAqStepScaling ? std::exp2(clampedQp / 6.0) : 1.0;

		double pqWeight = 1.0;
		if (isPqHdr)
		{
			if (!std::isfinite(cellMeanPqCode) || !std::isfinite(sourceBits) || !(sourceBits > 0.0) || sourceBits > 24.0)
				return 1.0;
			const double peakCode = std::exp2(sourceBits) - 1.0;
			if (!(peakCode > 0.0))
				return 1.0;

			// Exact SMPTE ST 2084 rational constants and ITU-R BT.2408 diffuse white reference (203 nits / 10000 nits).
			constexpr double kPqM1 = 2610.0 / 16384.0;
			constexpr double kPqM2 = (2523.0 / 4096.0) * 128.0;
			constexpr double kPqC1 = 3424.0 / 4096.0;
			constexpr double kPqC2 = (2413.0 / 4096.0) * 32.0;
			constexpr double kPqC3 = (2392.0 / 4096.0) * 32.0;
			constexpr double kPqCeilingNits = 10000.0;
			constexpr double kBt2408DiffuseWhiteNits = 203.0;

			auto pqLogSlope = [&](double e) -> double
			{
				if (!(e > 0.0))
					return 0.0;
				const double ec = (e < 1.0) ? e : 1.0;
				const double p = std::pow(ec, 1.0 / kPqM2);
				const double numGap = p - kPqC1;
				const double denGap = kPqC2 - kPqC3 * p;
				if (!(numGap > kSolvePivotFloor) || !(denGap > kSolvePivotFloor))
					return 0.0;
				return (1.0 / kPqM1) * (1.0 / numGap + kPqC3 / denGap) * (p / (kPqM2 * ec));
			};

			const double yRef = std::pow(kBt2408DiffuseWhiteNits / kPqCeilingNits, kPqM1);
			const double eRef = std::pow((kPqC1 + kPqC2 * yRef) / (1.0 + kPqC3 * yRef), kPqM2);
			const double sRef = pqLogSlope(eRef);

			const double e = RampMath::Clamp01(cellMeanPqCode / peakCode);
			const double sCur = pqLogSlope(e);
			if (sCur > kSolvePivotFloor && sRef > kSolvePivotFloor)
			{
				const double rawPq = sRef / sCur;
				pqWeight = rawPq < kPqStepWeightMin ? kPqStepWeightMin : (rawPq > kPqStepWeightMax ? kPqStepWeightMax : rawPq);
			}
			else
			{
				// Pure black (p <= C1, L == 0): Weber contrast per code step diverges -> tighten to shadow floor.
				pqWeight = kPqStepWeightMin;
			}
		}

		const double maxScale = enableAqStepScaling ? kCellStepScaleMax : 1.0;
		const double combined = aqScale * pqWeight;
		if (!std::isfinite(combined))
			return 1.0;
		return combined < kCellStepScaleMin ? kCellStepScaleMin : (combined > maxScale ? maxScale : combined);
	}

	// ---- FP32 Centered Second-Moment Accumulator (2026-11-20 CVQE review s3) ----
	// Accumulates exact centered second moments E[(d_k - mu_k)(d_l - mu_l)] and raw E[d_k d_l]
	// strictly in FP32 (float), never FP16, so 10/12-bit code levels avoid float cancellation.
	struct MomentAccumulatorFp32
	{
		int refCount = 0;
		uint32_t sampleCount = 0;
		uint32_t nonFiniteCount = 0;
		// Two-pass or shifted-origin (first finite sample) FP32 accumulation avoids catastrophic cancellation
		// when input differences carry a DC offset (e.g., local luminance shift).
		bool hasAnchor = false;
		std::array<float, kMaxBlendRefs> anchor{};
		std::array<float, kMaxBlendRefs> sumShifted{};
		std::array<std::array<float, kMaxBlendRefs>, kMaxBlendRefs> sumProdShifted{};

		explicit MomentAccumulatorFp32(int k = 0)
			: refCount(k > kMaxBlendRefs ? kMaxBlendRefs : (k < 0 ? 0 : k))
		{
		}

		void Reset(int k)
		{
			refCount = k > kMaxBlendRefs ? kMaxBlendRefs : (k < 0 ? 0 : k);
			sampleCount = 0;
			nonFiniteCount = 0;
			hasAnchor = false;
			anchor.fill(0.0f);
			sumShifted.fill(0.0f);
			for (int i = 0; i < kMaxBlendRefs; ++i)
			{
				sumProdShifted[i].fill(0.0f);
			}
		}

		bool AddSample(const float* diffs)
		{
			if (diffs == nullptr || refCount <= 0)
				return false;
			for (int i = 0; i < refCount; ++i)
			{
				if (!std::isfinite(diffs[i]))
				{
					++nonFiniteCount;
					return false;
				}
			}
			if (!hasAnchor)
			{
				for (int i = 0; i < refCount; ++i)
					anchor[i] = diffs[i];
				hasAnchor = true;
			}
			for (int i = 0; i < refCount; ++i)
			{
				const float si = diffs[i] - anchor[i];
				sumShifted[i] += si;
				for (int j = i; j < refCount; ++j)
				{
					const float sj = diffs[j] - anchor[j];
					sumProdShifted[i][j] += si * sj;
				}
			}
			++sampleCount;
			return true;
		}

		// Centered covariance E[(d_i - mean_i)(d_j - mean_j)] in FP32, lifted to double for solve.
		void CenteredCovariance(double outC[kMaxBlendRefs][kMaxBlendRefs]) const
		{
			for (int i = 0; i < kMaxBlendRefs; ++i)
				for (int j = 0; j < kMaxBlendRefs; ++j)
					outC[i][j] = 0.0;
			if (sampleCount == 0 || refCount <= 0)
				return;
			const float invN = 1.0f / static_cast<float>(sampleCount);
			for (int i = 0; i < refCount; ++i)
			{
				const float mi = sumShifted[i] * invN;
				for (int j = i; j < refCount; ++j)
				{
					const float mj = sumShifted[j] * invN;
					const float cov = sumProdShifted[i][j] * invN - mi * mj;
					const float val = (i == j && cov < 0.0f) ? 0.0f : cov;
					outC[i][j] = static_cast<double>(val);
					outC[j][i] = static_cast<double>(val);
				}
			}
		}

		// Second moment E[d_i d_j] = Cov(d_i, d_j) + mean_i * mean_j computed stably via shifted origin in FP32.
		void SecondMoment(double outC[kMaxBlendRefs][kMaxBlendRefs]) const
		{
			for (int i = 0; i < kMaxBlendRefs; ++i)
				for (int j = 0; j < kMaxBlendRefs; ++j)
					outC[i][j] = 0.0;
			if (sampleCount == 0 || refCount <= 0)
				return;
			const float invN = 1.0f / static_cast<float>(sampleCount);
			for (int i = 0; i < refCount; ++i)
			{
				const float meanI = anchor[i] + sumShifted[i] * invN;
				const float mi = sumShifted[i] * invN;
				for (int j = i; j < refCount; ++j)
				{
					const float meanJ = anchor[j] + sumShifted[j] * invN;
					const float mj = sumShifted[j] * invN;
					const float cov = sumProdShifted[i][j] * invN - mi * mj;
					const float m2 = cov + meanI * meanJ;
					const float val = (i == j && m2 < 0.0f) ? 0.0f : m2;
					outC[i][j] = static_cast<double>(val);
					outC[j][i] = static_cast<double>(val);
				}
			}
		}
	};

	// ---- Closed-Form Optimal Blend Solve w* = (C + eps I)^-1 c + Convex Clip (refs/111 s2.2 & s3.5) ----
	struct BlendSolveResult
	{
		std::array<double, kMaxBlendRefs> weights{};
		double weightSum = 0.0;
		bool singular = false;
		bool nonFiniteClosed = false;
	};

	inline BlendSolveResult SolveConvexWeights(
		const double C[kMaxBlendRefs][kMaxBlendRefs],
		const double c[kMaxBlendRefs],
		int refCount,
		double traceRegScale = kDefaultTraceRegScale,
		StandInRegistry* standIns = nullptr,
		SolverMode solverMode = SolverMode::ActiveSetExact)
	{
		BlendSolveResult res;
		if (refCount <= 0 || refCount > kMaxBlendRefs || !std::isfinite(traceRegScale) || traceRegScale < 0.0)
		{
			res.nonFiniteClosed = true;
			if (standIns != nullptr)
				standIns->Engage(StandInKind::NonFiniteClosure, "SolveConvexWeights invalid args");
			return res;
		}

		// Strict IEEE-754 finite guard: any NaN/Inf closes ALL weights to 0 visibly.
		double diagSum = 0.0;
		for (int i = 0; i < refCount; ++i)
		{
			if (!std::isfinite(c[i]))
			{
				res.nonFiniteClosed = true;
				if (standIns != nullptr)
					standIns->Engage(StandInKind::NonFiniteClosure, "SolveConvexWeights non-finite c");
				return res;
			}
			for (int j = 0; j < refCount; ++j)
			{
				if (!std::isfinite(C[i][j]))
				{
					res.nonFiniteClosed = true;
					if (standIns != nullptr)
						standIns->Engage(StandInKind::NonFiniteClosure, "SolveConvexWeights non-finite C");
					return res;
				}
			}
			diagSum += (C[i][i] > 0.0 ? C[i][i] : 0.0);
		}

		if (diagSum <= kSolveNumericalFloor)
		{
			// Zero difference energy across all references -> references identical to current; weight 0 is exact.
			return res;
		}

		const double meanDiag = diagSum / static_cast<double>(refCount);
		const double reg = (std::max)(traceRegScale * meanDiag, kSolveNumericalFloor);
		const double pivotFloor = (std::max)(kSolvePivotFloor, kSolvePivotFloor * meanDiag);

		if (solverMode == SolverMode::LegacyClipRescale)
		{
			// Legacy refs/111 s3.5 unconstrained solve + clip-then-rescale (retained strictly for ablation).
			double a[kMaxBlendRefs][kMaxBlendRefs + 1] = {};
			for (int i = 0; i < refCount; ++i)
			{
				for (int j = 0; j < refCount; ++j)
					a[i][j] = C[i][j] + (i == j ? reg : 0.0);
				a[i][refCount] = c[i];
			}

			for (int col = 0; col < refCount; ++col)
			{
				int pivotRow = col;
				double pivotAbs = std::fabs(a[col][col]);
				for (int r = col + 1; r < refCount; ++r)
				{
					const double cand = std::fabs(a[r][col]);
					if (cand > pivotAbs)
					{
						pivotAbs = cand;
						pivotRow = r;
					}
				}
				if (pivotAbs <= pivotFloor)
				{
					res.singular = true;
					if (standIns != nullptr)
						standIns->Engage(StandInKind::SingularSolveClosure, "SolveConvexWeights singular pivot");
					return res;
				}
				if (pivotRow != col)
				{
					for (int j = col; j <= refCount; ++j)
						std::swap(a[col][j], a[pivotRow][j]);
				}
				const double invPivot = 1.0 / a[col][col];
				for (int r = col + 1; r < refCount; ++r)
				{
					const double factor = a[r][col] * invPivot;
					for (int j = col; j <= refCount; ++j)
						a[r][j] -= factor * a[col][j];
				}
			}

			double w[kMaxBlendRefs] = {};
			for (int i = refCount - 1; i >= 0; --i)
			{
				double rhs = a[i][refCount];
				for (int j = i + 1; j < refCount; ++j)
					rhs -= a[i][j] * w[j];
				w[i] = rhs / a[i][i];
				if (!std::isfinite(w[i]))
				{
					res.nonFiniteClosed = true;
					if (standIns != nullptr)
						standIns->Engage(StandInKind::NonFiniteClosure, "SolveConvexWeights non-finite solution");
					return res;
				}
			}

			double sumW = 0.0;
			for (int i = 0; i < refCount; ++i)
			{
				res.weights[i] = w[i] > 0.0 ? w[i] : 0.0;
				sumW += res.weights[i];
			}
			if (sumW > 1.0)
			{
				const double invSum = 1.0 / sumW;
				for (int i = 0; i < refCount; ++i)
					res.weights[i] *= invSum;
				sumW = 1.0;
			}
			res.weightSum = sumW;
			return res;
		}

		// ---- TD-U2 (H-2): Exact Active-Set Constrained QP Solver ----
		// Minimize Q(w) = w' A w - 2 w' c  subject to  w_k >= 0, sum_k w_k <= 1,
		// where A = 0.5 * (C + C') + reg * I (K <= 4 -> at most 15 non-empty subsets + w = 0).
		double A[kMaxBlendRefs][kMaxBlendRefs] = {};
		for (int i = 0; i < refCount; ++i)
		{
			for (int j = 0; j < refCount; ++j)
				A[i][j] = 0.5 * (C[i][j] + C[j][i]) + (i == j ? reg : 0.0);
		}

		// Verify full regularized matrix A is strictly SPD via Cholesky; singular or indefinite matrices fail closed visibly.
		{
			double Lfull[kMaxBlendRefs][kMaxBlendRefs] = {};
			for (int i = 0; i < refCount; ++i)
			{
				for (int j = 0; j < i; ++j)
				{
					double s = A[i][j];
					for (int p = 0; p < j; ++p)
						s -= Lfull[i][p] * Lfull[j][p];
					Lfull[i][j] = s / Lfull[j][j];
				}
				double d = A[i][i];
				for (int p = 0; p < i; ++p)
					d -= Lfull[i][p] * Lfull[i][p];
				if (!std::isfinite(d) || d <= pivotFloor)
				{
					res.singular = true;
					if (standIns != nullptr)
						standIns->Engage(StandInKind::SingularSolveClosure, "SolveConvexWeights singular/non-PSD regularized covariance");
					return res;
				}
				Lfull[i][i] = std::sqrt(d);
			}
		}

		auto choleskyFactor = [&](const double M[kMaxBlendRefs][kMaxBlendRefs], int sz,
		                          double outL[kMaxBlendRefs][kMaxBlendRefs]) -> bool
		{
			for (int i = 0; i < sz; ++i)
			{
				for (int j = 0; j < i; ++j)
				{
					double s = M[i][j];
					for (int p = 0; p < j; ++p)
						s -= outL[i][p] * outL[j][p];
					outL[i][j] = s / outL[j][j];
				}
				double d = M[i][i];
				for (int p = 0; p < i; ++p)
					d -= outL[i][p] * outL[i][p];
				if (!std::isfinite(d) || d <= pivotFloor)
					return false;
				outL[i][i] = std::sqrt(d);
			}
			return true;
		};

		// Helper: solve L L^T x = rhs for SPD Cholesky factor L of size sz <= 4.
		auto choleskySolve = [](const double L[kMaxBlendRefs][kMaxBlendRefs], const double rhs[kMaxBlendRefs],
		                        int sz, double outX[kMaxBlendRefs]) -> bool
		{
			double y[kMaxBlendRefs] = {};
			for (int i = 0; i < sz; ++i)
			{
				double s = rhs[i];
				for (int p = 0; p < i; ++p)
					s -= L[i][p] * y[p];
				y[i] = s / L[i][i];
				if (!std::isfinite(y[i]))
					return false;
			}
			for (int i = sz - 1; i >= 0; --i)
			{
				double s = y[i];
				for (int p = i + 1; p < sz; ++p)
					s -= L[p][i] * outX[p];
				outX[i] = s / L[i][i];
				if (!std::isfinite(outX[i]))
					return false;
			}
			return true;
		};

		// Candidate w = 0 is ALWAYS feasible with Q(0) = 0.0.
		std::array<double, kMaxBlendRefs> bestW{};
		double bestObj = 0.0;
		double bestSum = 0.0;

		auto tryCandidate = [&](const double cand[kMaxBlendRefs])
		{
			double w[kMaxBlendRefs] = {};
			double sumW = 0.0;
			for (int i = 0; i < refCount; ++i)
			{
				if (!std::isfinite(cand[i]) || cand[i] < -kSolvePivotFloor)
					return;
				w[i] = cand[i] > 0.0 ? cand[i] : 0.0;
				sumW += w[i];
			}
			if (sumW > 1.0 + kSolveNumericalFloor)
				return;
			if (sumW > 1.0)
			{
				const double invSum = 1.0 / sumW;
				for (int i = 0; i < refCount; ++i)
					w[i] *= invSum;
				sumW = 1.0;
			}
			double quad = 0.0;
			double lin = 0.0;
			for (int i = 0; i < refCount; ++i)
			{
				lin += w[i] * c[i];
				for (int j = 0; j < refCount; ++j)
					quad += w[i] * A[i][j] * w[j];
			}
			const double obj = quad - 2.0 * lin;
			if (std::isfinite(obj) && obj < bestObj)
			{
				bestObj = obj;
				bestSum = sumW;
				for (int i = 0; i < refCount; ++i)
					bestW[i] = w[i];
			}
		};

		const int totalMasks = (1 << refCount);
		for (int mask = 1; mask < totalMasks; ++mask)
		{
			int idx[kMaxBlendRefs] = {};
			int sz = 0;
			for (int i = 0; i < refCount; ++i)
			{
				if ((mask & (1 << i)) != 0)
					idx[sz++] = i;
			}

			// Cholesky factor of active submatrix A_SS.
			double Ls[kMaxBlendRefs][kMaxBlendRefs] = {};
			bool subOk = true;
			for (int i = 0; i < sz && subOk; ++i)
			{
				for (int j = 0; j < i; ++j)
				{
					double s = A[idx[i]][idx[j]];
					for (int p = 0; p < j; ++p)
						s -= Ls[i][p] * Ls[j][p];
					Ls[i][j] = s / Ls[j][j];
				}
				double d = A[idx[i]][idx[i]];
				for (int p = 0; p < i; ++p)
					d -= Ls[i][p] * Ls[i][p];
				if (!std::isfinite(d) || d <= pivotFloor)
				{
					subOk = false;
					break;
				}
				Ls[i][i] = std::sqrt(d);
			}
			if (!subOk)
				continue;

			double cSub[kMaxBlendRefs] = {};
			for (int i = 0; i < sz; ++i)
				cSub[i] = c[idx[i]];

			double uSub[kMaxBlendRefs] = {};
			if (!choleskySolve(Ls, cSub, sz, uSub))
				continue;

			// Candidate A: unconstrained optimum on active subset S (feasible if u >= 0 and sum(u) <= 1).
			double candU[kMaxBlendRefs] = {};
			double sumU = 0.0;
			for (int i = 0; i < sz; ++i)
			{
				candU[idx[i]] = uSub[i];
				sumU += uSub[i];
			}
			tryCandidate(candU);

			// Candidate B: sum == 1 KKT simplex border on active subset S (needed when sumU > 1 or boundary optimal).
			if (sz == 1)
			{
				double candB[kMaxBlendRefs] = {};
				candB[idx[0]] = 1.0;
				tryCandidate(candB);
			}
			else
			{
				const int rDim = sz - 1, i0 = idx[0];
				double H[kMaxBlendRefs][kMaxBlendRefs] = {}, Lh[kMaxBlendRefs][kMaxBlendRefs] = {}, g[kMaxBlendRefs] = {}, z[kMaxBlendRefs] = {};
				for (int m = 0; m < rDim; ++m)
				{
					const int im = idx[m + 1];
					g[m] = (c[im] - c[i0]) + (A[i0][i0] - A[i0][im]);
					for (int n = 0; n < rDim; ++n)
						H[m][n] = A[i0][i0] - A[i0][im] - A[i0][idx[n + 1]] + A[im][idx[n + 1]];
				}
				if (choleskyFactor(H, sz - 1, Lh) && choleskySolve(Lh, g, sz - 1, z))
				{
					double candB[kMaxBlendRefs] = {}, zSum = 0.0;
					for (int m = 0; m < rDim; ++m) { candB[idx[m + 1]] = z[m]; zSum += z[m]; }
					candB[i0] = 1.0 - zSum;
					tryCandidate(candB);
				}
			}
		}

		res.weights = bestW;
		res.weightSum = bestSum;
		return res;
	}

	// ---- Per-Pixel 3-Sigma Huber Robust M-Estimator Taper (refs/111:254-255) ----
	// psi(r) = min(1, 9 / r) where r = d^2 / max(C_kk, eps_num). Non-finite closes to 0.
	inline double DerivedQuantSupremumKappa(double deadZonePhi, double zeroCoeffFrac)
	{
		const double phi = std::isfinite(deadZonePhi) ? (std::max)(0.0, (std::min)(0.5, deadZonePhi)) : 0.5;
		const double pi0 = std::isfinite(zeroCoeffFrac) ? (std::max)(0.0, (std::min)(0.99, zeroCoeffFrac)) : 0.0;
		const double oneMinusPhi = 1.0 - phi;
		const double supHalf = (oneMinusPhi > 0.5) ? oneMinusPhi : 0.5;
		const double varNorm = pi0 * oneMinusPhi * oneMinusPhi + 0.25 * (1.0 - pi0);
		if (!(varNorm > kSolveNumericalFloor))
			return std::sqrt(3.0);
		const double kappa = std::sqrt(3.0) * supHalf / std::sqrt(varNorm);
		return (std::max)(1.0, (std::min)(std::sqrt(kHuberKneeSq), kappa));
	}

	inline double HuberPixelTaper(double diff, double diagC)
	{
		if (!std::isfinite(diff) || !std::isfinite(diagC))
			return 0.0;
		const double denom = diagC > kSolveNumericalFloor ? diagC : kSolveNumericalFloor;
		const double kneeAbs = std::sqrt(kHuberKneeSq * denom);
		const double absDiff = std::fabs(diff);
		if (absDiff <= kneeAbs)
			return 1.0;
		return (kHuberKneeSq * denom) / (diff * diff);
	}

	// ---- SOTA #5: Grain-Free 3x3 Neighborhood C^1 Soft Clamp on M/H Bands (Rule 1: Zero Invented Constants) ----
	// Clamps warped reference band value `refVal` smoothly into [mean - gamma*sigma, mean + gamma*sigma]
	// where gamma = sqrt(kHuberKneeSq) = 3.0 (derived 3-sigma Gaussian bound).
	// By Samuelson's inequality for N = 9 samples in a 3x3 neighborhood, every current neighborhood pixel satisfies
	//   |v_i - mean| <= sqrt(N - 1) * sigma = sqrt(8) * sigma < 3 * sigma.
	// Keeping exact identity for |d| <= sqrt(8) * sigma and C^1 rational saturation across the remaining
	// (3 - sqrt(8)) * sigma shoulder guarantees:
	//   1) Exact bit-identity on 100% of valid static/rigid detail (refVal == curVal never biased),
	//   2) C^1 continuity (value and slope == 1.0 at |d| = sqrt(8) * sigma),
	//   3) Strict containment inside [mean - 3*sigma, mean + 3*sigma] for all unmasked micro-motion outliers.
	inline double SoftClampToNeighborhood3Sigma(double refVal, double mean, double sigma)
	{
		if (!std::isfinite(refVal) || !std::isfinite(mean) || !std::isfinite(sigma))
			return std::isfinite(mean) ? mean : 0.0;
		if (!(sigma > kSolveNumericalFloor))
			return mean;
		const double gamma = std::sqrt(kHuberKneeSq);  // 3.0 (derived 3-sigma Gaussian bound)
		const double r0 = std::sqrt(8.0) * sigma;      // Exact Samuelson bound sqrt(9 - 1) * sigma for 3x3 patch
		const double d = refVal - mean;
		const double absD = std::fabs(d);
		if (absD <= r0)
			return refVal;
		const double shoulder = (gamma - std::sqrt(8.0)) * sigma;
		const double excess = absD - r0;
		const double clampedMag = r0 + shoulder * (excess / (excess + shoulder));
		return mean + (d >= 0.0 ? clampedMag : -clampedMag);
	}

	inline double SmoothstepC1(double edge0, double edge1, double x);

	// ---- Phase 3 (P5): Iso-Contour Tangent 3x3 Samuelson Clamp with RDO Dead-Zone Slack ----
	// Preserves SoftClampToNeighborhood3Sigma untouched; weights 3x3 neighbors along Sobel iso-contour
	// tangent t_hat perp grad(Y_cur) (N_eff in [3, 9]) and floors variance with dead-zone slack g_b * U_{0,eff}.
	inline double SoftClampToIsoContour3Sigma(
		double refVal,
		const double s3x3[9],
		double gradX,
		double gradY,
		double deadZoneVar)
	{
		if (!std::isfinite(refVal))
			return (std::isfinite(s3x3[4]) ? s3x3[4] : 0.0);
		const double gMagSq = (std::isfinite(gradX) && std::isfinite(gradY)) ? (gradX * gradX + gradY * gradY) : 0.0;
		const bool hasGrad = (gMagSq > kSolveNumericalFloor);
		const double invG = hasGrad ? (1.0 / std::sqrt(gMagSq)) : 0.0;
		const double tx = hasGrad ? (-gradY * invG) : 1.0;
		const double ty = hasGrad ? (gradX * invG) : 0.0;

		static constexpr int kDx[9] = { -1, 0, 1, -1, 0, 1, -1, 0, 1 };
		static constexpr int kDy[9] = { -1, -1, -1, 0, 0, 0, 1, 1, 1 };
		double sumW = 0.0, sumW2 = 0.0, sumWV = 0.0;
		for (int i = 0; i < 9; ++i)
		{
			if (!std::isfinite(s3x3[i]))
				continue;
			double w = 1.0;
			if (hasGrad && i != 4)
			{
				const double dx = static_cast<double>(kDx[i]);
				const double dy = static_cast<double>(kDy[i]);
				const double invR = 1.0 / std::sqrt(dx * dx + dy * dy);
				const double cosT = (dx * tx + dy * ty) * invR;
				const double nx = gradX * invG;
				const double ny = gradY * invG;
				const double nProj = dx * nx + dy * ny;
				const double c2 = cosT * cosT;
				const double c4 = c2 * c2;
				w = (c4 * c4) * std::exp(-8.0 * nProj * nProj);
			}
			sumW += w;
			sumW2 += w * w;
			sumWV += w * s3x3[i];
		}
		if (!(sumW > kSolveNumericalFloor))
			return std::isfinite(s3x3[4]) ? s3x3[4] : 0.0;
		const double mean = sumWV / sumW;
		double varT = 0.0;
		for (int i = 0; i < 9; ++i)
		{
			if (!std::isfinite(s3x3[i]))
				continue;
			double w = 1.0;
			if (hasGrad && i != 4)
			{
				const double dx = static_cast<double>(kDx[i]);
				const double dy = static_cast<double>(kDy[i]);
				const double invR = 1.0 / std::sqrt(dx * dx + dy * dy);
				const double cosT = (dx * tx + dy * ty) * invR;
				const double nx = gradX * invG;
				const double ny = gradY * invG;
				const double nProj = dx * nx + dy * ny;
				const double c2 = cosT * cosT;
				const double c4 = c2 * c2;
				w = (c4 * c4) * std::exp(-8.0 * nProj * nProj);
			}
			const double diff = s3x3[i] - mean;
			varT += w * diff * diff;
		}
		varT /= sumW;
		const double dzVar = (std::isfinite(deadZoneVar) && deadZoneVar > 0.0) ? deadZoneVar : 0.0;
		const double sigmaEff = std::sqrt((std::max)(0.0, varT + dzVar));
		if (!(sigmaEff > kSolveNumericalFloor))
			return mean;
		const double nEffRaw = (sumW2 > kSolveNumericalFloor) ? ((sumW * sumW) / sumW2) : 9.0;
		const double nEff = (std::max)(3.0, (std::min)(9.0, nEffRaw));
		const double gamma = std::sqrt(kHuberKneeSq); // 3.0
		const double r0 = std::sqrt((std::max)(1.0, nEff - 1.0)) * sigmaEff;
		const double d = refVal - mean;
		const double absD = std::fabs(d);
		if (absD <= r0)
			return refVal;
		const double shoulder = (std::max)(kSolveNumericalFloor, (gamma - std::sqrt((std::max)(1.0, nEff - 1.0))) * sigmaEff);
		const double excess = absD - r0;
		const double clampedMag = r0 + shoulder * (excess / (excess + shoulder));
		return mean + (d >= 0.0 ? clampedMag : -clampedMag);
	}

	// ---- Phase 3 (P3): Bimodal 4-Corner Gaussian MAP Warp Selector ----
	// Phase coherence bound for BandFromBase sigma_fine = 1.0 px (omega_fine = 1 rad/px):
	// Delta v_coh^2 = (pi^2 / 4) * sigma_fine^2 ~= 2.4674011 px^2 (Delta v_coh ~= 1.5708 px).
	inline double ComputeBimodalWarpThresholdSq(double sigmaFine = VpUnit::BandFromBase::kSigmaFine)
	{
		const double s = (std::isfinite(sigmaFine) && sigmaFine > 0.0) ? sigmaFine : VpUnit::BandFromBase::kSigmaFine;
		constexpr double kPiSqOver4 = 2.4674011002723395; // (pi / 2)^2
		return kPiSqOver4 * s * s;
	}

	struct BimodalWarpSelection
	{
		double vx = 0.0;
		double vy = 0.0;
		bool bimodalSplit = false;
	};

	inline BimodalWarpSelection SelectBimodal4CornerMv(
		const double vx4[4],
		const double vy4[4],
		const double beta4[4],
		const double* photoErr4 = nullptr, // optional |Y_cur(p) - Y_ref(p + v_c)| for 2-mode tie-break
		double sigmaFine = VpUnit::BandFromBase::kSigmaFine)
	{
		BimodalWarpSelection out;
		const double dvCohSq = ComputeBimodalWarpThresholdSq(sigmaFine);
		double maxDistSq = 0.0;
		for (int i = 0; i < 4; ++i)
		{
			for (int j = i + 1; j < 4; ++j)
			{
				const double dx = vx4[i] - vx4[j];
				const double dy = vy4[i] - vy4[j];
				const double d2 = dx * dx + dy * dy;
				if (d2 > maxDistSq)
					maxDistSq = d2;
			}
		}
		if (maxDistSq <= dvCohSq)
		{
			double wSum = 0.0, sx = 0.0, sy = 0.0;
			for (int i = 0; i < 4; ++i)
			{
				const double w = (std::isfinite(beta4[i]) && beta4[i] > 0.0) ? beta4[i] : 0.0;
				wSum += w;
				sx += w * vx4[i];
				sy += w * vy4[i];
			}
			if (wSum > kSolveNumericalFloor)
			{
				out.vx = sx / wSum;
				out.vy = sy / wSum;
			}
			out.bimodalSplit = false;
			return out;
		}
		// Bimodal regime: rank 4 corners by Gaussian mode likelihood S_c(p) with sigma_coh^2 = dvCohSq / 9 (3-sigma).
		const double invTwoSigSq = 4.5 / (std::max)(dvCohSq, kSolveNumericalFloor);
		double score[4] = { 0.0, 0.0, 0.0, 0.0 };
		for (int c = 0; c < 4; ++c)
		{
			double sc = 0.0;
			for (int j = 0; j < 4; ++j)
			{
				const double dx = vx4[j] - vx4[c];
				const double dy = vy4[j] - vy4[c];
				const double w = (std::isfinite(beta4[j]) && beta4[j] > 0.0) ? beta4[j] : 0.0;
				sc += w * std::exp(-(dx * dx + dy * dy) * invTwoSigSq);
			}
			score[c] = sc;
		}
		int c1 = 0;
		for (int c = 1; c < 4; ++c)
			if (score[c] > score[c1])
				c1 = c;
		int c2 = -1;
		for (int c = 0; c < 4; ++c)
		{
			if (c == c1)
				continue;
			const double dx = vx4[c] - vx4[c1];
			const double dy = vy4[c] - vy4[c1];
			if (dx * dx + dy * dy > dvCohSq)
			{
				if (c2 < 0 || score[c] > score[c2])
					c2 = c;
			}
		}
		int chosen = c1;
		if (c2 >= 0 && photoErr4 != nullptr && std::isfinite(photoErr4[c1]) && std::isfinite(photoErr4[c2]))
		{
			if (photoErr4[c2] < photoErr4[c1])
				chosen = c2;
		}
		// Average strictly within the coherent cluster around chosen corner (||v_j - v_chosen||^2 <= dvCohSq).
		double wSum = 0.0, sx = 0.0, sy = 0.0;
		for (int j = 0; j < 4; ++j)
		{
			const double dx = vx4[j] - vx4[chosen];
			const double dy = vy4[j] - vy4[chosen];
			if (dx * dx + dy * dy <= dvCohSq)
			{
				const double w = (std::isfinite(beta4[j]) && beta4[j] > 0.0) ? beta4[j] : 0.0;
				wSum += w;
				sx += w * vx4[j];
				sy += w * vy4[j];
			}
		}
		if (wSum > kSolveNumericalFloor)
		{
			out.vx = sx / wSum;
			out.vy = sy / wSum;
		}
		else
		{
			out.vx = vx4[chosen];
			out.vy = vy4[chosen];
		}
		out.bimodalSplit = true;
		return out;
	}

	// ---- Phase 3 (P3 / PROD-12): Exact Discrete 2D Separable Parseval Carrier Wavenumber & 2D Analytic-Envelope Energy ----
	// Exact 2D central-difference Parseval ratio over discrete BandFromBase::Taps<double> impulse responses
	// H_b[x,y] = g_A[x]*g_A[y] - g_B[x]*g_B[y] (where g_top = delta when sigma_top = 0):
	//   omega_b^2 = 2 * sum_{x,y} (0.5*(H_b[x+1,y] - H_b[x-1,y]))^2 / sum_{x,y} H_b[x,y]^2
	// Evaluated in O(R) via the exact separable identity (reproduces 0.147870 L, 0.859427 M, 1.018120 H@0.0,
	// 1.060098 H@0.5, and continuously 1.167289 H@0.75 with zero magic literals).
	inline double ComputeDiscreteCarrierWavenumberSq(int bandIdx, double hBandTopSigma = 0.0)
	{
		auto evalSeparable2D = [](const std::vector<double>& gA, const std::vector<double>& gB) -> double
		{
			const int rA = gA.empty() ? 0 : static_cast<int>(gA.size() / 2u);
			const int rB = gB.empty() ? 0 : static_cast<int>(gB.size() / 2u);
			const int R = (std::max)(rA, rB) + 1;
			const int len = 2 * R + 1;
			std::vector<double> a(static_cast<size_t>(len), 0.0);
			std::vector<double> b(static_cast<size_t>(len), 0.0);
			for (size_t i = 0; i < gA.size(); ++i)
				a[static_cast<size_t>(R - rA) + i] = gA[i];
			for (size_t i = 0; i < gB.size(); ++i)
				b[static_cast<size_t>(R - rB) + i] = gB[i];
			double aa = 0.0, bb = 0.0, ab = 0.0;
			double daa = 0.0, dbb = 0.0, dab = 0.0;
			for (int i = 0; i < len; ++i)
			{
				const double ai = a[static_cast<size_t>(i)];
				const double bi = b[static_cast<size_t>(i)];
				aa += ai * ai;
				bb += bi * bi;
				ab += ai * bi;
				const double am = (i > 0) ? a[static_cast<size_t>(i - 1)] : 0.0;
				const double ap = (i + 1 < len) ? a[static_cast<size_t>(i + 1)] : 0.0;
				const double bm = (i > 0) ? b[static_cast<size_t>(i - 1)] : 0.0;
				const double bp = (i + 1 < len) ? b[static_cast<size_t>(i + 1)] : 0.0;
				const double da = 0.5 * (ap - am);
				const double db = 0.5 * (bp - bm);
				daa += da * da;
				dbb += db * db;
				dab += da * db;
			}
			const double num = daa * aa + dbb * bb - 2.0 * dab * ab;
			const double den = aa * aa + bb * bb - 2.0 * ab * ab;
			return (den > kSolveNumericalFloor) ? (2.0 * num / den) : 1.0;
		};
		static const std::vector<double> kTapsBase = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaBase, 3.0, true, 0.0);
		static const std::vector<double> kTapsFine = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaFine, 3.0, true, 0.0);
		static const std::vector<double> kDeltaTap = { 1.0 };
		static const std::vector<double> kEmptyTap;
		static const double kOmegaSqL = evalSeparable2D(kTapsBase, kEmptyTap);
		static const double kOmegaSqM = evalSeparable2D(kTapsFine, kTapsBase);
		static const double kOmegaSqH0 = evalSeparable2D(kDeltaTap, kTapsFine);
		if (bandIdx == 0)
			return kOmegaSqL;
		if (bandIdx == 1)
			return kOmegaSqM;
		const double effTop = ClampHBandTopSigma(hBandTopSigma);
		if (!(effTop > 0.0))
			return kOmegaSqH0;
		const auto gTop = VpUnit::BandFromBase::Taps<double>(effTop, 3.0, true, 0.0);
		return evalSeparable2D(gTop, kTapsFine);
	}

	inline double ComputeAnalyticEnvelopeEnergy(double d, double gx, double gy, double omegaSq)
	{
		if (!std::isfinite(d))
			return 0.0;
		const double d2 = d * d;
		const double g2 = (std::isfinite(gx) && std::isfinite(gy)) ? (gx * gx + gy * gy) : 0.0;
		const double invW = (std::isfinite(omegaSq) && omegaSq > kSolveNumericalFloor) ? (1.0 / omegaSq) : 1.0;
		const double env = 0.5 * (d2 + invW * g2);
		return (std::max)(d2, env);
	}

	// ---- Phase 3 (P3): 100%-Breakdown Motion-Decoupled Null Correspondence Variance ----
	inline double ComputeMotionDecoupledNullDiagC(
		double ownErrVar,
		double refErrVar,
		double warpGain,
		double subpxBias)
	{
		const double u = (std::isfinite(ownErrVar) && ownErrVar > 0.0) ? ownErrVar : 0.0;
		const double r = (std::isfinite(refErrVar) && refErrVar > 0.0) ? refErrVar : 0.0;
		const double bw = (std::isfinite(warpGain) && warpGain > 0.0) ? warpGain : 1.0;
		const double b = (std::isfinite(subpxBias) && subpxBias > 0.0) ? subpxBias : 0.0;
		return u + bw * r + b;
	}

	// ---- Phase 3 (P5): Motion-Gated Soft FaceMask Band Weight ----
	// sigma_mv = q_mv / sqrt(12) for quarter-pel motion q_mv = 0.25 px (~= 0.072169 px).
	inline double ComputeSoftFaceBandWeight(double softFaceVal, int bandIdx, double fbErrPx, double shearPx)
	{
		if (!std::isfinite(softFaceVal) || softFaceVal <= 0.0)
			return 1.0;
		const double s = (std::max)(0.0, (std::min)(1.0, softFaceVal));
		if (bandIdx == 0)
			return 1.0 - s;
		constexpr double kSigmaMv = 0.25 / 3.4641016151377544; // q_mv / sqrt(12)
		const double fb = (std::isfinite(fbErrPx) && fbErrPx > 0.0) ? fbErrPx : 0.0;
		const double sh = (std::isfinite(shearPx) && shearPx > 0.0) ? shearPx : 0.0;
		const double nonRigid = SmoothstepC1(kSigmaMv, 3.0 * kSigmaMv, fb + sh);
		return (std::max)(0.0, (std::min)(1.0, 1.0 - s * nonRigid));
	}

	// ---- Phase 3 (P5): Measured-Sparsity Supremum Kappa (zero magic constants) ----
	inline double ComputeMeasuredSparsityKappa(double activeFrac, double baseKappa, double pxEdgeVal)
	{
		const double baseK = (std::isfinite(baseKappa) && baseKappa > 0.0) ? baseKappa : 1.0;
		const double rho = (std::isfinite(activeFrac)) ? (std::max)(1.0 / 256.0, (std::min)(1.0, activeFrac)) : 1.0;
		const double pi0Loc = 1.0 - rho;
		const double kSup = DerivedQuantSupremumKappa(kDeadZonePhiInter, pi0Loc);
		const double e = (std::isfinite(pxEdgeVal)) ? (std::max)(0.0, (std::min)(1.0, pxEdgeVal)) : 0.0;
		// Smoothly interpolate from baseKappa on flat pixels (e=0) to DerivedQuantSupremumKappa(pi0_loc) on edges (e=1).
		const double kEff = baseK + e * ((std::max)(baseK, kSup) - baseK);
		return (std::max)(baseK, (std::min)(3.0, kEff));
	}

	// ---- Spatial-Only Weight Interpolation (99 s2.1 M2, refs/111:212: ZERO temporal weight ramps) ----
	inline double SpatialBilinearWeight(
		const double* cellWeights,
		int cellsW,
		int cellsH,
		double pxX,
		double pxY,
		int cellPx)
	{
		if (cellWeights == nullptr || cellsW <= 0 || cellsH <= 0 || cellPx <= 0 ||
		    !std::isfinite(pxX) || !std::isfinite(pxY))
		{
			return 0.0;
		}
		// Cell centers sit at (c + 0.5) * cellPx.
		const double gx = (pxX + 0.5) / static_cast<double>(cellPx) - 0.5;
		const double gy = (pxY + 0.5) / static_cast<double>(cellPx) - 0.5;
		const int x0 = (std::max)(0, (std::min)(cellsW - 1, static_cast<int>(std::floor(gx))));
		const int y0 = (std::max)(0, (std::min)(cellsH - 1, static_cast<int>(std::floor(gy))));
		const int x1 = (std::min)(cellsW - 1, x0 + 1);
		const int y1 = (std::min)(cellsH - 1, y0 + 1);
		const double tx = RampMath::Clamp01(gx - static_cast<double>(x0));
		const double ty = RampMath::Clamp01(gy - static_cast<double>(y0));

		const double w00 = cellWeights[static_cast<size_t>(y0) * cellsW + x0];
		const double w10 = cellWeights[static_cast<size_t>(y0) * cellsW + x1];
		const double w01 = cellWeights[static_cast<size_t>(y1) * cellsW + x0];
		const double w11 = cellWeights[static_cast<size_t>(y1) * cellsW + x1];
		if (!std::isfinite(w00) || !std::isfinite(w10) || !std::isfinite(w01) || !std::isfinite(w11))
			return 0.0;

		const double top = w00 + (w10 - w00) * tx;
		const double bot = w01 + (w11 - w01) * tx;
		return top + (bot - top) * ty;
	}

	// P-TD C7 (spec C7; owner 12-05): 3x3 max-dilation of the per-cell add-back fractions before the bilinear interpolation, so a
	// violated cell's repair reaches the pixels between its centre and its neighbours' centres (cells with f = 0 no longer pull it
	// to zero). Neighbourhood clamped at the grid edge; sources with excludeAsSource != 0 (non-finite statistics) or a non-finite
	// fraction contribute 0. Output is >= 0.
	inline std::vector<double> DilateCellFractions3x3(const std::vector<double>& frac,
	                                                   const std::vector<uint8_t>& excludeAsSource, int cellsW, int cellsH)
	{
		std::vector<double> out;
		if (cellsW <= 0 || cellsH <= 0)
			return out;
		const size_t n = static_cast<size_t>(cellsW) * static_cast<size_t>(cellsH);
		out.assign(n, 0.0);
		if (frac.size() < n)
			return out;
		for (int cy = 0; cy < cellsH; ++cy)
		{
			for (int cx = 0; cx < cellsW; ++cx)
			{
				double m = 0.0;
				for (int dy = -1; dy <= 1; ++dy)
				{
					for (int dx = -1; dx <= 1; ++dx)
					{
						const int nx = (std::max)(0, (std::min)(cellsW - 1, cx + dx));
						const int ny = (std::max)(0, (std::min)(cellsH - 1, cy + dy));
						const size_t ni = static_cast<size_t>(ny) * cellsW + nx;
						const bool excluded = ni < excludeAsSource.size() && excludeAsSource[ni] != 0u;
						if (!excluded && std::isfinite(frac[ni]))
							m = (std::max)(m, frac[ni]);
					}
				}
				out[static_cast<size_t>(cy) * cellsW + cx] = m;
			}
		}
		return out;
	}

	// ---- SOTA #2: Exact Parseval Fine-Band (H = I - G_fine) Bicubic Warp Variance Transfer Gain ----
	// Computes beta_HP(vx, vy) = ||H * W(vx, vy)||_2^2 / ||H||_2^2 using shared VpComposed::CubicWeights
	// and U2 VpUnit::BandFromBase::kSigmaFine taps (Rule 1: zero invented constants; exact 1.0 at integer shifts).
	namespace DetailParseval
	{
		struct AxisRow { double A, Uf, Ub, Cwf, Cfb, Ud, Us, Uds; };
		struct Lut17
		{
			AxisRow bil[17]{};
			AxisRow cub[17]{};
			double denH = 1.0, denM = 1.0;
			bool hasTop = false;
			explicit Lut17(double sigmaTop = 0.0)
			{
				const double effTop = ClampHBandTopSigma(sigmaTop);
				hasTop = (effTop > 0.0);
				const auto gt = hasTop ? VpUnit::BandFromBase::Taps<double>(effTop, 3.0, true, 0.0) : std::vector<double>();
				const auto gf = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaFine, 3.0, true, 0.0);
				const auto gb = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaBase, 3.0, true, 0.0);
				if (gf.size() < 7 || gb.size() < 17) return;
				const int rt = hasTop ? static_cast<int>(gt.size() / 2) : 0;
				const int rMaxTf = (std::max)(rt, 3);
				double nGf2 = 0.0, nGb2 = 0.0, dotFb = 0.0;
				for (double v : gf) nGf2 += v * v;
				for (double v : gb) nGb2 += v * v;
				for (int k = -3; k <= 3; ++k) dotFb += gf[static_cast<size_t>(k + 3)] * gb[static_cast<size_t>(k + 8)];
				if (!hasTop)
				{
					denH = 1.0 - 2.0 * gf[3] * gf[3] + nGf2 * nGf2;
				}
				else
				{
					double dd = 0.0, ss = 0.0, ds = 0.0;
					for (int k = -rMaxTf; k <= rMaxTf; ++k)
					{
						const double vt = (std::abs(k) <= rt) ? gt[static_cast<size_t>(k + rt)] : 0.0;
						const double vf = (std::abs(k) <= 3)  ? gf[static_cast<size_t>(k + 3)]  : 0.0;
						const double dk = vt - vf;
						const double sk = vt + vf;
						dd += dk * dk;
						ss += sk * sk;
						ds += dk * sk;
					}
					denH = 0.5 * (dd * ss + ds * ds);
				}
				denM = nGf2 * nGf2 - 2.0 * dotFb * dotFb + nGb2 * nGb2;
				auto build = [&](double f, bool isBil) -> AxisRow {
					double w[4] = {};
					if (isBil) { w[1] = 1.0 - f; w[2] = f; } else VpComposed::CubicWeights(f, w);
					AxisRow r{};
					auto conv = [&](const std::vector<double>& g, int rad, int m) -> double {
						double u = 0.0;
						for (int i = 0; i < 4; ++i) { const int idx = (m - (i - 1)) + rad; if (idx >= 0 && idx < static_cast<int>(g.size())) u += w[i] * g[static_cast<size_t>(idx)]; }
						return u;
					};
					if (!hasTop)
					{
						for (int i = 0; i < 4; ++i) r.A += w[i] * w[i];
					}
					for (int m = -12; m <= 14; ++m) {
						const double uf = conv(gf, 3, m), ub = conv(gb, 8, m);
						r.Uf += uf * uf; r.Ub += ub * ub; r.Cfb += uf * ub;
						if (!hasTop)
						{
							if (m >= -1 && m <= 2) r.Cwf += w[m + 1] * uf;
						}
					}
					if (hasTop)
					{
						for (int m = -rMaxTf - 1; m <= rMaxTf + 2; ++m)
						{
							double ud = 0.0, us = 0.0;
							for (int i = 0; i < 4; ++i)
							{
								const int k = m - (i - 1);
								if (std::abs(k) <= rMaxTf)
								{
									const double vt = (std::abs(k) <= rt) ? gt[static_cast<size_t>(k + rt)] : 0.0;
									const double vf = (std::abs(k) <= 3)  ? gf[static_cast<size_t>(k + 3)]  : 0.0;
									ud += w[i] * (vt - vf);
									us += w[i] * (vt + vf);
								}
							}
							r.Ud += ud * ud;
							r.Us += us * us;
							r.Uds += ud * us;
						}
					}
					return r;
				};
				for (int i = 0; i <= 16; ++i) { const double f = static_cast<double>(i) / 32.0; bil[i] = build(f, true); cub[i] = build(f, false); }
			}
		};
		inline const Lut17& Table() { static const Lut17 kLut(0.0); return kLut; }
		inline const Lut17& TableFor(double sigmaTop)
		{
			const double effTop = ClampHBandTopSigma(sigmaTop);
			if (!(effTop > 0.0))
				return Table();
			static thread_local double sCachedSigma = -1.0;
			static thread_local Lut17 sCachedLut(0.0);
			if (sCachedSigma != effTop)
			{
				sCachedLut = Lut17(effTop);
				sCachedSigma = effTop;
			}
			return sCachedLut;
		}
		struct ExactTaps
		{
			std::vector<double> gf;
			std::vector<double> gb;
			double denH = 1.0;
			double denM = 1.0;
			ExactTaps()
			{
				gf = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaFine, 3.0, true, 0.0);
				gb = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaBase, 3.0, true, 0.0);
				if (gf.size() < 7 || gb.size() < 17) return;
				double nGf2 = 0.0, nGb2 = 0.0, dotFb = 0.0;
				for (double v : gf) nGf2 += v * v;
				for (double v : gb) nGb2 += v * v;
				for (int k = -3; k <= 3; ++k) dotFb += gf[static_cast<size_t>(k + 3)] * gb[static_cast<size_t>(k + 8)];
				denH = 1.0 - 2.0 * gf[3] * gf[3] + nGf2 * nGf2;
				denM = nGf2 * nGf2 - 2.0 * dotFb * dotFb + nGb2 * nGb2;
			}
		};
		inline const ExactTaps& ExactTable() { static const ExactTaps kExact; return kExact; }
	}

	inline double BandWarpVarianceGain(int bandIdx, bool bilinearWarp, double vx, double vy, double sigmaTop = 0.0)
	{
		if (bandIdx <= 0 || !std::isfinite(vx) || !std::isfinite(vy)) return 1.0;
		const auto& et = DetailParseval::ExactTable();
		if (et.gf.size() < 7 || et.gb.size() < 17) return 1.0;
		const double effTop = (bandIdx == 2) ? ClampHBandTopSigma(sigmaTop) : 0.0;
		if (bandIdx == 2 && effTop > 0.0)
		{
			const auto gt = VpUnit::BandFromBase::Taps<double>(effTop, 3.0, true, 0.0);
			if (gt.empty()) return 1.0;
			const int rt = static_cast<int>(gt.size()) / 2;
			const int rf = static_cast<int>(et.gf.size()) / 2;
			const int rMax = (std::max)(rt, rf);
			const int span = 2 * rMax + 1;
			std::vector<double> dTap(static_cast<size_t>(span), 0.0);
			std::vector<double> sTap(static_cast<size_t>(span), 0.0);
			double dd = 0.0, ss = 0.0, ds = 0.0;
			for (int k = -rMax; k <= rMax; ++k)
			{
				const double vt = (std::abs(k) <= rt) ? gt[static_cast<size_t>(k + rt)] : 0.0;
				const double vf = (std::abs(k) <= rf) ? et.gf[static_cast<size_t>(k + rf)] : 0.0;
				const double dk = vt - vf;
				const double sk = vt + vf;
				dTap[static_cast<size_t>(k + rMax)] = dk;
				sTap[static_cast<size_t>(k + rMax)] = sk;
				dd += dk * dk;
				ss += sk * sk;
				ds += dk * sk;
			}
			const double den = 0.5 * (dd * ss + ds * ds);
			auto evalTopAxis = [&](double v) -> DetailParseval::AxisRow {
				const double f = v - std::floor(v);
				double w[4] = {};
				if (bilinearWarp) { w[1] = 1.0 - f; w[2] = f; }
				else VpComposed::CubicWeights(f, w);
				DetailParseval::AxisRow r{};
				for (int i = 0; i < 4; ++i) r.A += w[i] * w[i];
				for (int m = -rMax - 1; m <= rMax + 2; ++m)
				{
					double ud = 0.0, us = 0.0;
					for (int i = 0; i < 4; ++i)
					{
						const int idx = (m - (i - 1)) + rMax;
						if (idx >= 0 && idx < span)
						{
							ud += w[i] * dTap[static_cast<size_t>(idx)];
							us += w[i] * sTap[static_cast<size_t>(idx)];
						}
					}
					r.Ud += ud * ud;
					r.Us += us * us;
					r.Uds += ud * us;
				}
				return r;
			};
			const auto rx = evalTopAxis(vx), ry = evalTopAxis(vy);
			if (!(den > 0.0)) return (std::max)(0.05, RampMath::Clamp01(rx.A * ry.A));
			const double ratio = 0.25 * (rx.Ud * ry.Us + 2.0 * rx.Uds * ry.Uds + rx.Us * ry.Ud) / den;
			return std::isfinite(ratio) ? (std::max)(0.05, (std::min)(1.0, ratio)) : 1.0;
		}
		auto evalAxis = [&](double v) -> DetailParseval::AxisRow {
			const double f = v - std::floor(v);
			double w[4] = {};
			if (bilinearWarp) { w[1] = 1.0 - f; w[2] = f; }
			else VpComposed::CubicWeights(f, w);
			DetailParseval::AxisRow r{};
			for (int i = 0; i < 4; ++i) r.A += w[i] * w[i];
			const int gfLen = static_cast<int>(et.gf.size()), rf = gfLen / 2;
			const int gbLen = static_cast<int>(et.gb.size()), rb = gbLen / 2;
			for (int m = -rb - 1; m <= rb + 2; ++m)
			{
				double uf = 0.0, ub = 0.0;
				for (int i = 0; i < 4; ++i)
				{
					const int idxF = (m - (i - 1)) + rf;
					if (idxF >= 0 && idxF < gfLen) uf += w[i] * et.gf[static_cast<size_t>(idxF)];
					const int idxB = (m - (i - 1)) + rb;
					if (idxB >= 0 && idxB < gbLen) ub += w[i] * et.gb[static_cast<size_t>(idxB)];
				}
				r.Uf += uf * uf;
				r.Ub += ub * ub;
				r.Cfb += uf * ub;
				if (m >= -1 && m <= 2) r.Cwf += w[m + 1] * uf;
			}
			return r;
		};
		const auto rx = evalAxis(vx), ry = evalAxis(vy);
		const double den = (bandIdx == 1) ? et.denM : et.denH;
		if (!(den > kSolveNumericalFloor)) return RampMath::Clamp01(rx.A * ry.A);
		const double ratio = (bandIdx == 1)
			? ((rx.Uf * ry.Uf - 2.0 * rx.Cfb * ry.Cfb + rx.Ub * ry.Ub) / den)
			: ((rx.A * ry.A - 2.0 * rx.Cwf * ry.Cwf + rx.Uf * ry.Uf) / den);
		return std::isfinite(ratio) ? (std::max)(0.05, (std::min)(1.0, ratio)) : 1.0;
	}

	// ---- First-Principles Spectral Sub-Pixel Warp Variance Transfer & GrainSplit Shrinkage Debiasing (Rule 1) ----
	// BandWarpVarianceGain evaluates the flat white-noise Parseval transfer ||H_b * W||_2^2 / ||H_b||_2^2 (preserved for
	// i.i.d. pixel grain & quantization floors). Natural / coded video structure S has radially decaying 2D PSD whose
	// H/M energy ratio r_HM = E_clean[H] / E_clean[M] in [0, r_white] (r_white = gains.fine / gains.mid) measures the
	// fourth-moment spectral centroid relative to white noise. By the [1/1] Pade spectral-moment closure anchored at
	// the log-domain geometric midpoint r_0 = sqrt(r_white) (exact limits: phi(0) = 0 at DC/low-M, phi(r_white) = 1 at
	// flat white spectrum; O(omega^2) bilinear order sqrt(phi_cub) vs O(omega^4) Catmull-Rom cubic order phi_cub):
	//   beta_S,b(v; r_HM) = 1 - phi(r_HM) * (1 - beta_W,b^white(v)).
	inline double SpectralBandWarpVarianceGain(
		int bandIdx,
		bool bilinearWarp,
		double vx,
		double vy,
		double curCleanM,
		double curCleanH,
		double midTexFloor,
		double gainMid,
		double gainFine,
		double sigmaTop = 0.0)
	{
		if (bandIdx <= 0 || !std::isfinite(vx) || !std::isfinite(vy))
			return 1.0;
		const double betaWhite = BandWarpVarianceGain(bandIdx, bilinearWarp, vx, vy, sigmaTop);
		if (!(gainMid > kSolveNumericalFloor) || !(gainFine > kSolveNumericalFloor))
			return (std::max)(0.05, betaWhite);
		const double rWhite = gainFine / gainMid;
		const double r0 = std::sqrt(rWhite);
		const double denM = (std::max)((std::max)(kSolveNumericalFloor, midTexFloor),
			std::isfinite(curCleanM) && curCleanM > 0.0 ? curCleanM : 0.0);
		const double numH = (std::isfinite(curCleanH) && curCleanH > 0.0) ? curCleanH : 0.0;
		const double rHm = (std::min)(rWhite, (std::max)(0.0, numH / denM));
		const double phiCub = (rWhite * (rHm + r0) > kSolveNumericalFloor)
			? ((rHm * (rWhite + r0)) / (rWhite * (rHm + r0)))
			: 1.0;
		const double phi = bilinearWarp ? std::sqrt((std::max)(0.0, (std::min)(1.0, phiCub)))
		                                : (std::max)(0.0, (std::min)(1.0, phiCub));
		const double betaSpec = 1.0 - phi * (1.0 - betaWhite);
		return std::isfinite(betaSpec) ? (std::max)(0.05, (std::min)(1.0, betaSpec)) : 1.0;
	}

	// GrainSplit detail Wiener dead-zone threshold kappa = 2.0 (VpUnit::GrainSplit::Params::kappa:
	// f(p) = clamp(1 - kappa * N / e_{3x3}(p), 0, 1); f -> 0 dead zone at E_S <= (kappa - 1) * N,
	// half-power admission boundary f_gate = 1 / kappa = 0.5 at E_S = (2 * kappa - 1) * N).
	constexpr double kGrainSplitShrinkageKappa = 2.0;

	// Lower-bound Wiener dead-zone admission floor in band b for a cell whose local retainedGrainVar g_i = N * mean_i(f^2)
	// fell below the frame's eligible-cell maximum N_min_hat = max_j g_j <= N (since f(p) in [0, 1]):
	// stripped grain variance in cell i is at least max(0, N_min_hat - g_i), so clean energy must exceed
	// GrainSplit's kappa-sigma Wiener dead-zone uncertainty kappa * max(0, N_min_hat - g_i) * gain_b in addition
	// to the 1-LSB quantization floor texFloor_b. Identically equals texFloor_b whenever retainedGrainVar is uniform or zero.
	inline double GrainSplitShrunkBandAdmissionFloor(
		double texFloorBand,
		double frameMaxRetainedGrainVar,
		double cellRetainedGrainVar,
		double gainBand)
	{
		const double floorQ = (std::isfinite(texFloorBand) && texFloorBand > 0.0) ? texFloorBand : 0.0;
		const double maxG = (std::isfinite(frameMaxRetainedGrainVar) && frameMaxRetainedGrainVar > 0.0)
			? frameMaxRetainedGrainVar
			: 0.0;
		const double curG = (std::isfinite(cellRetainedGrainVar) && cellRetainedGrainVar > 0.0)
			? cellRetainedGrainVar
			: 0.0;
		const double gain = (std::isfinite(gainBand) && gainBand > 0.0) ? gainBand : 0.0;
		const double shrunkG = (maxG > curG) ? (maxG - curG) : 0.0;
		return (std::max)(floorQ, kGrainSplitShrinkageKappa * shrunkG * gain);
	}

	// Strictly separable, globally monotonic common-floor GrainSplit Wiener shrinkage matching:
	// Under GrainSplit clean = base + f * (d1 + d2) with f = 1 - kappa * N / (E_S + N), post-split signal energy
	// e = f^2 * E_S and retained grain g = f^2 * N satisfy E_S - e = 2*kappa*g + (3*kappa^2 - 2*kappa)*g^2/E_S + O(g^3/E_S^2).
	// Rather than dividing by 1 / f_eff^2 (non-monotonic in signal energy), attenuate ONLY the less-shrunk frame
	// (smaller retained grain g) down to the common shrinkage floor g_max = max(g_cur, g_prev) via deltaG = max(0, g_other - g_self)
	// anchored at the half-power admission boundary f_gate = 1 / kappa (scale kappa / f_gate = kappa^2 = 4.0):
	//   F(e; deltaG) = e * (e / (e + kappa^2 * deltaG))^2 = e^3 / (e + kappa^2 * deltaG)^2.
	// Exact properties: F(e; 0) == e (identity when g_cur == g_prev), dF/de = e^2*(e + 3*kappa^2*deltaG)/(e + kappa^2*deltaG)^3 > 0
	// for all e > 0 and deltaG >= 0, and cross-frame partial dF(e_self)/de_other == 0 identically.
	inline double MatchCommonGrainSplitShrinkage(double cleanBandEnergy, double deltaRetainedGrainBand)
	{
		if (!std::isfinite(cleanBandEnergy) || !(cleanBandEnergy > 0.0))
			return 0.0;
		if (!std::isfinite(deltaRetainedGrainBand) || !(deltaRetainedGrainBand > 0.0))
			return cleanBandEnergy;
		constexpr double kHalfPowerShrinkScale = kGrainSplitShrinkageKappa * kGrainSplitShrinkageKappa;
		const double den = cleanBandEnergy + kHalfPowerShrinkScale * deltaRetainedGrainBand;
		if (!(den > kSolveNumericalFloor))
			return cleanBandEnergy;
		const double w = cleanBandEnergy / den;
		return cleanBandEnergy * w * w;
	}

	// Effective low-band retained grain variance. Reconstructs Parseval unattenuated GrainSplit `base`
	// low-band grain only when `retG` is strictly below the single-band low-pass share implied by `ownG`
	// (dark-shadow high-pass GrainSplit where f -> 0 leaves 100% of low-band grain in `base`).
	inline double EffectiveLowBandBaseGrainVar(
		double rawRetainedGrainVar,
		double ownGrainVar,
		double gainLow,
		double grainPresenceGate,
		bool hasCleanSplit)
	{
		const double retG = (std::isfinite(rawRetainedGrainVar) && rawRetainedGrainVar > 0.0) ? rawRetainedGrainVar : 0.0;
		const double gate = (std::isfinite(grainPresenceGate) && grainPresenceGate > 0.0)
			? ((grainPresenceGate < 1.0) ? grainPresenceGate : 1.0)
			: 0.0;
		if (!hasCleanSplit)
			return retG * gate;
		const double ownG = (std::isfinite(ownGrainVar) && ownGrainVar > 0.0) ? ownGrainVar : 0.0;
		if (!std::isfinite(gainLow) || !(gainLow > 0.0) || !((1.0 - gainLow) > kSolveNumericalFloor))
			return retG * gate;
		if (retG * (1.0 - gainLow) < gainLow * ownG)
			return gate * (retG + (ownG / (1.0 - gainLow)));
		return retG * gate;
	}

	inline double FineBandBicubicWarpVarianceGain(double vx, double vy, double sigmaTop = 0.0)
	{
		if (!std::isfinite(vx) || !std::isfinite(vy))
			return 1.0;
		const double effTop = ClampHBandTopSigma(sigmaTop);
		const auto g = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaFine, 3.0, true, 0.0);
		if (g.empty())
			return 1.0;
		const int gLen = static_cast<int>(g.size());
		const int r = gLen / 2;

		if (!(effTop > 0.0))
		{
			auto axisFactors = [&](double v, double& outWW, double& outUU, double& outWU, double& outGG, double& outG0)
			{
				const double f = v - std::floor(v);
				double w[4] = {};
				VpComposed::CubicWeights(f, w);
				outWW = 0.0;
				for (int i = 0; i < 4; ++i)
					outWW += w[i] * w[i];
				outGG = 0.0;
				for (int j = 0; j < gLen; ++j)
					outGG += g[static_cast<size_t>(j)] * g[static_cast<size_t>(j)];
				outG0 = g[static_cast<size_t>(r)];
				outUU = 0.0;
				outWU = 0.0;
				const int mMin = -r - 1;
				const int mMax = (gLen - 1 - r) + 2;
				for (int m = mMin; m <= mMax; ++m)
				{
					double u = 0.0;
					for (int i = 0; i < 4; ++i)
					{
						const int idx = (m - (i - 1)) + r;
						if (idx >= 0 && idx < gLen)
							u += w[i] * g[static_cast<size_t>(idx)];
					}
					outUU += u * u;
					if (m >= -1 && m <= 2)
						outWU += w[m + 1] * u;
				}
			};

			double wwX = 0.0, uuX = 0.0, wuX = 0.0, ggX = 0.0, g0X = 0.0;
			double wwY = 0.0, uuY = 0.0, wuY = 0.0, ggY = 0.0, g0Y = 0.0;
			axisFactors(vx, wwX, uuX, wuX, ggX, g0X);
			axisFactors(vy, wwY, uuY, wuY, ggY, g0Y);

			const double den = 1.0 - 2.0 * g0X * g0Y + ggX * ggY;
			if (!(den > kSolveNumericalFloor))
				return RampMath::Clamp01(wwX * wwY);
			const double num = wwX * wwY - 2.0 * wuX * wuY + uuX * uuY;
			const double ratio = num / den;
			if (!std::isfinite(ratio))
				return RampMath::Clamp01(wwX * wwY);
			return RampMath::Clamp01(ratio);
		}

		// Exact 2D separable bicubic warp Parseval transfer for H_td = (gTop x gTop) - (gFine x gFine):
		//   beta_HP(vx, vy) = ||W(vx, vy) * H_td||_F^2 / ||H_td||_F^2 (exact 1.0 at integer shifts, Rule 1).
		const auto gt = VpUnit::BandFromBase::Taps<double>(effTop, 3.0, true, 0.0);
		if (gt.empty())
			return 1.0;
		const int gtLen = static_cast<int>(gt.size());
		const int rt = gtLen / 2;
		const int rMax = (std::max)(rt, r);

		// Cancellation-free 2D DoG factorization: g_t x g_t - g_f x g_f = 0.5 * (d x s + s x d)
		// with d = g_t - g_f and s = g_t + g_f evaluated BEFORE squaring (matches GLSL kFineHpWarpGainHelpers 1:1).
		double dd = 0.0, ss = 0.0, ds = 0.0;
		for (int k = -rMax; k <= rMax; ++k)
		{
			const double vt = (std::abs(k) <= rt) ? gt[static_cast<size_t>(k + rt)] : 0.0;
			const double vf = (std::abs(k) <= r)  ? g[static_cast<size_t>(k + r)]   : 0.0;
			const double dk = vt - vf;
			const double sk = vt + vf;
			dd += dk * dk;
			ss += sk * sk;
			ds += dk * sk;
		}

		auto bandAxisFactors = [&](double v, double& outWW, double& outUd2, double& outUs2, double& outUds)
		{
			const double f = v - std::floor(v);
			double w[4] = {};
			VpComposed::CubicWeights(f, w);
			outWW = 0.0;
			for (int i = 0; i < 4; ++i)
				outWW += w[i] * w[i];
			outUd2 = 0.0;
			outUs2 = 0.0;
			outUds = 0.0;
			for (int m = -rMax - 1; m <= rMax + 2; ++m)
			{
				double ud = 0.0;
				double us = 0.0;
				for (int i = 0; i < 4; ++i)
				{
					const int k = m - (i - 1);
					if (std::abs(k) <= rMax)
					{
						const double vt = (std::abs(k) <= rt) ? gt[static_cast<size_t>(k + rt)] : 0.0;
						const double vf = (std::abs(k) <= r)  ? g[static_cast<size_t>(k + r)]   : 0.0;
						ud += w[i] * (vt - vf);
						us += w[i] * (vt + vf);
					}
				}
				outUd2 += ud * ud;
				outUs2 += us * us;
				outUds += ud * us;
			}
		};

		double wwX = 0.0, ud2X = 0.0, us2X = 0.0, udsX = 0.0;
		double wwY = 0.0, ud2Y = 0.0, us2Y = 0.0, udsY = 0.0;
		bandAxisFactors(vx, wwX, ud2X, us2X, udsX);
		bandAxisFactors(vy, wwY, ud2Y, us2Y, udsY);

		const double den = 0.5 * (dd * ss + ds * ds);
		if (!(den > 0.0))
			return RampMath::Clamp01(wwX * wwY);
		const double num = 0.25 * (ud2X * us2Y + 2.0 * udsX * udsY + us2X * ud2Y);
		const double ratio = num / den;
		if (!std::isfinite(ratio))
			return RampMath::Clamp01(wwX * wwY);
		return RampMath::Clamp01(ratio);
	}

	// Shared sub-pixel bicubic H-band attenuation bias in E[d_p d_q] for partner pair (p, q):
	//   alpha_p = sqrt(FineBandBicubicWarpVarianceGain(vx_p, vy_p, sigmaTop)),
	//   alpha_q = sqrt(FineBandBicubicWarpVarianceGain(vx_q, vy_q, sigmaTop)),
	//   bias    = (1 - alpha_p) * (1 - alpha_q) * max(0, curHVar - max(0, grainHVar)).
	// Identically 0.0 whenever either partner is integer-shifted (alpha == 1.0).
	inline double ComputeSubpixelBandAttenuationBias(
		int bandIdx, bool bilinearWarp,
		double vxP, double vyP,
		double vxQ, double vyQ,
		double curBandVar, double grainBandVar,
		double sigmaTop = 0.0)
	{
		if (bandIdx <= 0 || !std::isfinite(vxP) || !std::isfinite(vyP) ||
		    !std::isfinite(vxQ) || !std::isfinite(vyQ) ||
		    !std::isfinite(curBandVar) || !std::isfinite(grainBandVar))
		{
			return 0.0;
		}
		const double gainP = (bandIdx == 2 && !bilinearWarp)
			? FineBandBicubicWarpVarianceGain(vxP, vyP, sigmaTop)
			: BandWarpVarianceGain(bandIdx, bilinearWarp, vxP, vyP, sigmaTop);
		const double gainQ = (bandIdx == 2 && !bilinearWarp)
			? FineBandBicubicWarpVarianceGain(vxQ, vyQ, sigmaTop)
			: BandWarpVarianceGain(bandIdx, bilinearWarp, vxQ, vyQ, sigmaTop);
		const double alphaP = std::sqrt((std::max)(0.0, gainP));
		const double alphaQ = std::sqrt((std::max)(0.0, gainQ));
		const double cleanTexVar = (std::max)(0.0, curBandVar - (std::max)(0.0, grainBandVar));
		const double bias = (1.0 - alphaP) * (1.0 - alphaQ) * cleanTexVar;
		return (std::isfinite(bias) && bias > 0.0) ? bias : 0.0;
	}

	inline double ComputeSubpixelHAttenuationBias(
		double vxP, double vyP,
		double vxQ, double vyQ,
		double curHVar, double grainHVar,
		double sigmaTop = 0.0)
	{
		return ComputeSubpixelBandAttenuationBias(2, false, vxP, vyP, vxQ, vyQ, curHVar, grainHVar, sigmaTop);
	}

	// ---- SOTA #6: P10g Spectral Grain PSD Shape Multipliers (1.0 = exact white-noise identity) ----
	// Scales EstimateC_A1's band grain subtraction N_g,b = retainedGrainVar * bandTransfer[b] * psdScale[b]
	// so EstimateC_A1 remains unbiased under clumpy AR(2) / AV1-AFGS1 spectrally coloured film grain.
	struct PsdShape
	{
		double bandShareLow = 1.0;   // Low band PSD multiplier relative to white noise (default 1.0 neutral)
		double bandShareMid = 1.0;   // Mid band PSD multiplier relative to white noise (default 1.0 neutral)
		double bandShareFine = 1.0;  // Fine band PSD multiplier relative to white noise (default 1.0 neutral)

		static PsdShape White() { return PsdShape{ 1.0, 1.0, 1.0 }; }

		double ForBand(int b) const
		{
			if (b == 0) return bandShareLow;
			if (b == 1) return bandShareMid;
			return bandShareFine;
		}

		bool IsValid() const
		{
			return std::isfinite(bandShareLow) && bandShareLow >= 0.0 &&
			       std::isfinite(bandShareMid) && bandShareMid >= 0.0 &&
			       std::isfinite(bandShareFine) && bandShareFine >= 0.0;
		}
	};

	// ---- Blind Estimator A1: Grain-Corrected Three-Cornered Hat (refs/111 s3.2 + SOTA #2 H-band debias) ----
	// c_A1,j = clip(E_b[d_p d_n] - kappa_g * N_g,j - subpixelAttenBias, 0, min(C_pp, C_nn))
	// where N_g,j = retainedGrainVar * bandShare * psdScale (retainedGrainVar = mean(f'^2) * N_b from P10g).
	inline double EstimateC_A1(
		double crossPrevNext,
		double cPrevPrev,
		double cNextNext,
		double retainedGrainVar,
		double bandShare,
		double kappaG = 1.0,
		double psdScale = 1.0,
		double subpixelAttenBias = 0.0)
	{
		if (!std::isfinite(crossPrevNext) || !std::isfinite(cPrevPrev) || !std::isfinite(cNextNext) ||
		    !std::isfinite(retainedGrainVar) || !std::isfinite(bandShare) ||
		    !std::isfinite(kappaG) || !std::isfinite(psdScale) || !std::isfinite(subpixelAttenBias))
		{
			return 0.0;
		}
		const double upper = (std::max)(0.0, (std::min)(cPrevPrev, cNextNext));
		const double grainTerm = (std::max)(0.0, retainedGrainVar) * (std::max)(0.0, bandShare) *
		                         (std::max)(0.0, kappaG) * (std::max)(0.0, psdScale);
		const double biasTerm = (std::max)(0.0, subpixelAttenBias);
		const double raw = crossPrevNext - grainTerm - biasTerm;
		if (raw <= 0.0)
			return 0.0;
		return raw < upper ? raw : upper;
	}

	// ---- TD-U4 (H-3): Derived Effective Independent Samples & Empirical-Bayes Shrinkage of c_IV ----
	// Effective independent sample count for band b over `sampleCountPx` pixels (Rule 1: derived from BandFromBase sigmas):
	//   sigma_L = kSigmaBase (2.5 px) -> 2*pi*sigma_L^2 ~= 39.27 px^2 (~6.52/cell, ~163 per 5x5 pool)
	//   sigma_M = kSigmaFine (1.0 px) -> 2*pi*sigma_M^2 ~=  6.28 px^2 (~40.7/cell, ~367 per 3x3 pool)
	//   sigma_H = 0.5 px (Nyquist half-pixel correlation floor) -> 2*pi*(0.5)^2 = pi/2 (~163/cell)
	inline double EffectiveSamplesForBand(int band, double sampleCountPx, double sigmaTop = 0.0)
	{
		if (!std::isfinite(sampleCountPx) || sampleCountPx <= 0.0)
			return 1.0;
		const double effTop = ClampHBandTopSigma(sigmaTop);
		const double sigmaH = effTop > 0.5 ? effTop : 0.5;
		const double sigma = (band == 0)
			? VpUnit::BandFromBase::kSigmaBase
			: ((band == 1) ? VpUnit::BandFromBase::kSigmaFine : sigmaH);
		const double corrArea = 2.0 * kDctPi * sigma * sigma;
		const double nEff = sampleCountPx / corrArea;
		return (std::isfinite(nEff) && nEff > 1.0) ? nEff : 1.0;
	}

	// Wishart sampling variance of the sample cross-moment c_raw = (1/N) sum(d_p * d_n):
	//   se^2 = (C_pp * C_nn + C_pn^2) / N_eff  (TD-U4 / Plan Phase 2c).
	inline double SamplingVarianceOfCrossMoment(double cPP, double cNN, double cPN, double nEff)
	{
		if (!std::isfinite(cPP) || !std::isfinite(cNN) || !std::isfinite(cPN) || !std::isfinite(nEff))
			return 0.0;
		const double effN = nEff > 1.0 ? nEff : 1.0;
		const double pp = cPP > 0.0 ? cPP : 0.0;
		const double nn = cNN > 0.0 ? cNN : 0.0;
		const double v = (pp * nn + cPN * cPN) / effN;
		return (std::isfinite(v) && v > 0.0) ? v : 0.0;
	}

	// Conservative non-fabricating Empirical-Bayes shrinkage of grain-corrected c_raw toward frame prior U_j(class):
	//   B = tau^2 / (tau^2 + se^2),   shrunk = U + B * (c_raw - U),
	//   c_hat = clip(min(c_raw, shrunk), 0, upperCap).
	// Shrinks noisy upward spikes (c_raw > U) down toward U while NEVER fabricating positive own error
	// on clean zero-evidence cells (c_raw <= 0 -> 0.0) or inflating quiet cells above their own c_raw
	// (C^0 continuous at both c_raw = 0 and c_raw = U; zero free constants; 1:1 CPU/GPU Luma & Chroma).
	inline double EmpiricalBayesShrinkC(
		double cRaw,
		double seSq,
		double priorU,
		double tauSq,
		double upperCap)
	{
		if (!std::isfinite(cRaw) || !std::isfinite(seSq) || !std::isfinite(priorU) ||
		    !std::isfinite(tauSq) || !std::isfinite(upperCap))
		{
			return 0.0;
		}
		const double cap = upperCap > 0.0 ? upperCap : 0.0;
		const double u = priorU > 0.0 ? priorU : 0.0;
		const double t2 = tauSq > 0.0 ? tauSq : 0.0;
		const double s2 = seSq > 0.0 ? seSq : 0.0;
		const double denom = t2 + s2;
		const double B = (denom > kSolveNumericalFloor) ? RampMath::Clamp01(t2 / denom) : 0.0;
		const double shrunk = u + B * (cRaw - u);
		const double bounded = (cRaw < shrunk) ? cRaw : shrunk;
		if (!std::isfinite(bounded) || bounded <= 0.0)
			return 0.0;
		return bounded < cap ? bounded : cap;
	}

	// ---- Pass 4 Fix 1: Orthogonal Bi-Prediction Residual U_perp^clean & Asymmetric Parseval Energy Deficit ----
	// On bi-predicted B-frames (X = alpha*y_1 + (1-alpha)*y_2 + e_own), the Three-Cornered Hat cross-moment
	// C_12 = E[d_1 d_2] = E[e_own^2] - alpha*(1-alpha)*E[(e_1 - e_2)^2] turns algebraically negative, collapsing
	// c_IV, A2e, EB, and A3 to ~0. The optimal convex projection weight alpha_hat minimizes E[(alpha*d_1 + (1-alpha)*d_2)^2]:
	//   alpha_hat = clamp((C_22 - C_12) / (C_11 + C_22 - 2*C_12), 0, 1)
	//   U_perp    = max(0, alpha_hat^2 * C_11 + (1 - alpha_hat)^2 * C_22 + 2 * alpha_hat * (1 - alpha_hat) * C_12) >= 0.
	// For i.i.d. own-grain g_0, g_1, g_2 with band variance N_{g,b}, Var(alpha*d_1 + (1-alpha)*d_2) =
	//   (1 + alpha_hat^2 + (1 - alpha_hat)^2) * N_{g,b},
	// so subtracting that exact factor keeps U_perp^clean == 0.0 on pure film grain for every alpha_hat in [0, 1] (Rule 1).
	inline double EstimateOrthogonalBiPredResidual(
		double c11,
		double c22,
		double c12,
		double retainedGrainVar,
		double bandShare,
		double psdScale = 1.0,
		double subpixelAttenBias = 0.0)
	{
		if (!std::isfinite(c11) || !std::isfinite(c22) || !std::isfinite(c12) ||
		    !std::isfinite(retainedGrainVar) || !std::isfinite(bandShare) ||
		    !std::isfinite(psdScale) || !std::isfinite(subpixelAttenBias))
		{
			return 0.0;
		}
		const double d11 = c11 > 0.0 ? c11 : 0.0;
		const double d22 = c22 > 0.0 ? c22 : 0.0;
		const double denom = d11 + d22 - 2.0 * c12;
		const double alpha = (denom > kSolveNumericalFloor)
			? RampMath::Clamp01((d22 - c12) / denom)
			: 0.5;
		const double oneMinusA = 1.0 - alpha;
		const double uPerp = alpha * alpha * d11 + oneMinusA * oneMinusA * d22 + 2.0 * alpha * oneMinusA * c12;
		const double grainFactor = 1.0 + alpha * alpha + oneMinusA * oneMinusA;
		const double grainTerm = grainFactor * (std::max)(0.0, retainedGrainVar) *
		                         (std::max)(0.0, bandShare) * (std::max)(0.0, psdScale);
		const double biasTerm = (std::max)(0.0, subpixelAttenBias);
		const double clean = uPerp - grainTerm - biasTerm;
		return (std::isfinite(clean) && clean > 0.0) ? clean : 0.0;
	}

	// Stage-2 verified exact V_k-invariant warp-debiased Hilbert inner-product cap (Fix 2.2.1):
	// Strips retained grain + subpixel attenuation, forms <X, Y_k>_clean = 0.5*(E_cur + E_ref_raw - ownCkk),
	// splits MMSE numerator into U_pol + c_rdo + 2*se_pol, and caps unpartnered cA2 at min(C_kk_clean, ...).
	inline double ComputeHilbertInnerProductCap(
		double curE,
		double refERaw,
		double ckk,
		double ownCkk,
		double grainBandVar,
		double betaW,
		double nEffOwn,
		double quantFloorBand,
		double subpixelBias = 0.0)
	{
		if (!std::isfinite(curE) || !std::isfinite(refERaw) || !std::isfinite(ckk) || !std::isfinite(ownCkk))
			return (std::isfinite(ckk) && ckk > 0.0) ? ckk : 0.0;
		const double gVar = (std::isfinite(grainBandVar) && grainBandVar > 0.0) ? grainBandVar : 0.0;
		const double bw = (std::isfinite(betaW) && betaW > 0.05) ? ((betaW < 1.0) ? betaW : 1.0) : 0.05;
		const double gamma = std::sqrt(bw);
		const double subB = (std::isfinite(subpixelBias) && subpixelBias > 0.0) ? subpixelBias : 0.0;
		const double eCur = (std::max)(0.0, curE - gVar);
		const double eRef = (std::max)(0.0, refERaw - bw * gVar);
		const double ckkClean = (std::max)(0.0, ckk - (1.0 + bw) * gVar - subB);
		const double ownClean = (std::max)(0.0, ownCkk - (1.0 + bw) * gVar - subB);
		const double innerClean = 0.5 * (eCur + eRef - ownClean);
		const double dDeb = (std::max)(0.0, innerClean) / gamma;
		const double uPol = (std::max)(0.0, eCur - dDeb);
		const double qFloor = (std::isfinite(quantFloorBand) && quantFloorBand > 1e-12) ? quantFloorBand : 1e-12;
		const double cRdo = ((std::max)(0.0, dDeb - eCur) * (std::max)(0.0, gamma * dDeb - eCur))
		                  / (std::max)(eCur, qFloor);
		const double nEff = (std::isfinite(nEffOwn) && nEffOwn > 1.0) ? nEffOwn : 1.0;
		const double sePol = std::sqrt((ownClean * eCur) / (nEff * bw));
		const double cap = (std::min)(ckkClean, uPol + cRdo + 2.0 * sePol);
		return (std::isfinite(cap) && cap > 0.0) ? cap : 0.0;
	}

	// Stage-2 verified non-sharper excess reference-noise debiasing for bi-pred uPerpClean (Fix 2.2.2):
	// Strictly active ONLY when D_deb <= eCur (reference is NOT sharper than current), so sharp-peak
	// missing signal (1-alpha)*S > 0 is NEVER subtracted (0.0000 diff on Pass4_BiPredSignInversion & RegimeB_NegC12).
	inline double ComputeNonSharperExcessRefNoise(
		double curE,
		double refERaw,
		double ownCkk,
		double grainBandVar,
		double betaW,
		double nEffOwn,
		double subpixelBias = 0.0)
	{
		if (!std::isfinite(curE) || !std::isfinite(refERaw) || !std::isfinite(ownCkk))
			return 0.0;
		const double gVar = (std::isfinite(grainBandVar) && grainBandVar > 0.0) ? grainBandVar : 0.0;
		const double bw = (std::isfinite(betaW) && betaW > 0.05) ? ((betaW < 1.0) ? betaW : 1.0) : 0.05;
		const double gamma = std::sqrt(bw);
		const double subB = (std::isfinite(subpixelBias) && subpixelBias > 0.0) ? subpixelBias : 0.0;
		const double eCur = (std::max)(0.0, curE - gVar);
		const double eRef = (std::max)(0.0, refERaw - bw * gVar);
		const double ownClean = (std::max)(0.0, ownCkk - (1.0 + bw) * gVar - subB);
		const double innerClean = 0.5 * (eCur + eRef - ownClean);
		const double dDeb = (std::max)(0.0, innerClean) / gamma;
		if (dDeb > eCur)
			return 0.0;
		const double eRefDeb = eRef / bw;
		const double nEff = (std::isfinite(nEffOwn) && nEffOwn > 1.0) ? nEffOwn : 1.0;
		const double seDiff = std::sqrt(2.0 * (eRefDeb * eRefDeb + eCur * eCur) / nEff);
		const double excess = eRefDeb - eCur - 2.0 * seDiff;
		return (std::isfinite(excess) && excess > 0.0) ? excess : 0.0;
	}

	// Smooth C^1 bi-prediction indicator beta in [0, 1] derived from the null sampling standard error
	// se_0 = sqrt(C_11 * C_22 / N_eff) of C_12 under independent errors (where E[C_12] = E[e_0^2] >= 0):
	//   - Exactly 0.0 whenever (-C_12) <= 1*se_0 (100% rejects random sampling dips & warp seams on independent-error frames).
	//   - Smoothly ramps to 1.0 at (-C_12) >= 2*se_0 (2-sigma statistical proof of genuine bi-prediction anti-correlation).
	inline double ComputeBiPredIndicator(double c11, double c22, double c12, double nEff, double seFloor = 0.0)
	{
		if (!std::isfinite(c11) || !std::isfinite(c22) || !std::isfinite(c12) || !std::isfinite(nEff) ||
		    !(c12 < 0.0))
		{
			return 0.0;
		}
		const double effN = nEff > 1.0 ? nEff : 1.0;
		const double pp = c11 > 0.0 ? c11 : 0.0;
		const double nn = c22 > 0.0 ? c22 : 0.0;
		const double floorTerm = (std::isfinite(seFloor) && seFloor > 0.0) ? seFloor : 0.0;
		const double se0 = (std::max)(std::sqrt((pp * nn) / effN), floorTerm);
		if (!(se0 > kSolveNumericalFloor))
			return 1.0;
		return RampMath::Smoothstep(1.0, 2.0, (-c12) / se0);
	}

	// Derived C^1 M-band phase-alignment gate for bi-prediction recovery (Rule 1):
	// Distinguishes genuine aligned bi-prediction (rho_12,M ~ 0.7..0.99) from opposite-sign warp /
	// disocclusion misalignment (which also produces C_12 < 0, but has phase-inverted refs rho_12,M <= 0.25!).
	// Uses the exact own-cell cosine identity 2*<R_k, R_p> = E[R_k^2] + E[R_p^2] - E[(R_k - R_p)^2]
	// and ramps smoothly over [0.25, 0.5] (matching anchor held-out nccMin cap 0.5).
	inline double ComputeBiPredRefAlignGate(
		double refMidEk,
		double refMidEp,
		double ownCkkM,
		double ownCppM,
		double ownCkpM,
		double midNoiseFloor)
	{
		if (!std::isfinite(refMidEk) || !std::isfinite(refMidEp) ||
		    !std::isfinite(ownCkkM) || !std::isfinite(ownCppM) || !std::isfinite(ownCkpM))
		{
			return 0.0;
		}
		const double ek = refMidEk > 0.0 ? refMidEk : 0.0;
		const double ep = refMidEp > 0.0 ? refMidEp : 0.0;
		if (ek <= midNoiseFloor || ep <= midNoiseFloor)
			return 1.0;
		const double diffSq = (std::max)(0.0, ownCkkM + ownCppM - 2.0 * ownCkpM);
		const double dotKP = 0.5 * (ek + ep - diffSq);
		const double rho = dotKP / std::sqrt(ek * ep);
		return RampMath::Smoothstep(0.25, 0.5, rho);
	}

	// Asymmetric Parseval clean-energy deficit Delta E_{k,b}^+ = max(0, E_tilde_b(y_k) - E_tilde_b(X))
	// for zero-mean detail bands (M, H). Breaks c_1 == c_2 symmetry in favor of sharper peaks and
	// automatically abstains (returns 0.0) whenever reference k is not sharper than current frame X.
	inline double EstimateEnergyDeficitC(
		double refBandEnergy,
		double curBandEnergy,
		double retainedGrainVar,
		double bandShare,
		double psdScale = 1.0)
	{
		if (!std::isfinite(refBandEnergy) || !std::isfinite(curBandEnergy) ||
		    !std::isfinite(retainedGrainVar) || !std::isfinite(bandShare) || !std::isfinite(psdScale))
		{
			return 0.0;
		}
		const double gTerm = (std::max)(0.0, retainedGrainVar) * (std::max)(0.0, bandShare) * (std::max)(0.0, psdScale);
		const double cleanRef = (std::max)(0.0, refBandEnergy - gTerm);
		const double cleanCur = (std::max)(0.0, curBandEnergy - gTerm);
		const double deficit = cleanRef - cleanCur;
		return (std::isfinite(deficit) && deficit > 0.0) ? deficit : 0.0;
	}

	// Exact Pythagorean / Hilbert-space blur detector (Rule 1, zero invented constants):
	//   2 * <X_b - Y_{k,b}, Y_{k,b}> = (E[X_b^2] - E[Y_{k,b}^2]) - E[(X_b - Y_{k,b})^2].
	// - Under ANY additive uncorrelated coding/quantization/grain noise e_0 on X (any Delta, flat or textured):
	//     E[blurExcess] = -2 * U_k <= 0  (never exceeds the 2-sigma null sampling margin).
	// - Under ANY spatially blurred reference Y_k = G * s + e_k (0 < G < 1):
	//     blurExcess = 2 * G * (1 - G) * E[s^2] - 2 * U_k,
	//     tested against the 2-sigma null sampling SE = 4.0 * sqrt(ownCkk * refE / nEffOwn)
	//     (97.7% one-sided confidence, matching kMinLockSeparationZ = 2.0 in quality_pattern/FrameRoleDetector.h).
	inline bool IsRefSpatiallyBlurrier(
		double curBandE,
		double refBandE,
		double ownCkk,
		double gTerm,
		double qMargin,
		double nEffOwn,
		double warpGain = 1.0)
	{
		if (!std::isfinite(curBandE) || !std::isfinite(refBandE) || !std::isfinite(ownCkk) ||
		    !std::isfinite(gTerm) || !std::isfinite(qMargin) || !std::isfinite(nEffOwn))
		{
			return false;
		}
		const double curE = curBandE > 0.0 ? curBandE : 0.0;
		const double refE = refBandE > 0.0 ? refBandE : 0.0;
		const double ckk = ownCkk > 0.0 ? ownCkk : 0.0;
		const double gT = gTerm > 0.0 ? gTerm : 0.0;
		const double effGain = (std::isfinite(warpGain) && warpGain > 0.05 && warpGain <= 1.0) ? warpGain : 1.0;
		const double curCleanE = (curE > gT) ? (curE - gT) : 0.0;
		const double refCleanE = (refE > gT) ? (refE - gT) : 0.0;
		const double expCurCleanE = effGain * curCleanE;
		const double effN = nEffOwn > 1.0 ? nEffOwn : 1.0;
		if (!(expCurCleanE > refCleanE + qMargin) || !(4.0 * refCleanE < 3.0 * expCurCleanE))
			return false;
		const double blurExcess = (effGain * (curE - ckk)) - refE + (1.0 - effGain) * gT;
		const double seMargin = 4.0 * std::sqrt((ckk * refE) / effN);
		const double threshold = (qMargin > seMargin) ? qMargin : seMargin;
		return blurExcess > threshold;
	}

	// M1B General Asymmetric Parseval Deficit (b in {1, 2}, Rule 1 zero invented constants):
	// Exact symmetric counterpart of IsRefSpatiallyBlurrier (line 1132) using the noise-immune Pythagorean
	// inner product 2 * <Y_k - X, X> = (refE - curE) - ownCkk:
	//   - Clean peak X = s (S = 0 or S > 0) + uncorrelated noisy/ringing ref Y_k = s + u_k:
	//       (S + U_k - S) - U_k == 0 <= threshold => returns exact 0.0 (zero noise injection!).
	//   - Attenuated/dead-zone valley X = alpha*s + e_0 + ref Y_k = s + u_k (alpha in (0, 1)):
	//       sharpExcess = 2*alpha*(1-alpha)*S - 2*E_0 (reference noise U_k cancels identically!),
	//       and the Cauchy-Schwarz projection p^2 / curE = <Y_k - X, X>^2 / ||X||^2 equals
	//       exact (1-alpha)^2 * S when E_0 = 0 and is a strict conservative lower bound <= c_k* for all E_0 >= 0.
	// Caller must gate on !refBlurrierM[k] and !isExactCopy.
	// Exact Parseval coherent reference signal energy (Rule 1 — zero invented constants):
	// For orthogonal current signal+grain X = S_cur + N_cur and reference R = S_ref + N_ref:
	//   I_XR = 0.5 * (E[X^2] + E[R^2] - E[(X - R)^2]) = <S_cur, S_ref>
	// cancels BOTH current grain g_cur and arbitrary unknown reference grain g_ref identically!
	// When cleanCur = max(0, E[X^2] - g_cur) > 0, the Cauchy-Schwarz coherent projection
	// S_ref^coh = max(0, I_XR)^2 / cleanCur equals exact S_ref under attenuation S_cur = alpha*S_ref
	// and equals exact cleanCur when S_ref == S_cur regardless of how large N_ref > N_cur is.
	// Bounded above by max(0, E[R^2] - g_ref_known); in total dead-zone (cleanCur == 0), falls back to cleanRefRaw.
	inline double ComputeCoherentRefBandEnergy(
		double curBandE,
		double refBandE,
		double ownCkk,
		double gCurTerm,
		double gRefTerm = -1.0,
		double warpGain = 1.0)
	{
		if (!std::isfinite(curBandE) || !std::isfinite(refBandE) || !std::isfinite(ownCkk))
			return 0.0;
		const double curE = curBandE > 0.0 ? curBandE : 0.0;
		const double refE = refBandE > 0.0 ? refBandE : 0.0;
		const double ckk = ownCkk > 0.0 ? ownCkk : 0.0;
		const double gCur = (std::isfinite(gCurTerm) && gCurTerm > 0.0) ? gCurTerm : 0.0;
		const double gRef = (std::isfinite(gRefTerm) && gRefTerm >= 0.0) ? gRefTerm : gCur;
		(void)warpGain;
		const double cleanCur = (curE > gCur) ? (curE - gCur) : 0.0;
		const double cleanRefRaw = (refE > gRef) ? (refE - gRef) : 0.0;
		if (!(cleanCur > kSolveNumericalFloor))
			return cleanRefRaw;
		const double innerXR = 0.5 * (curE + refE - ckk);
		if (!(innerXR > 0.0))
			return 0.0;
		const double cohRef = (innerXR * innerXR) / cleanCur;
		return (cohRef < cleanRefRaw) ? cohRef : cleanRefRaw;
	}

	// ---- Phase 3 (P4): Dead-Zone-Safe Warp-Debiased Parseval Deficit ----
	// Converges smoothly to cleanRefRaw > 0 as curE -> 0 (curing M1B dead-zone zero-collapse) and vanishes
	// when hatS <= curE or warpGain <= alpha^2, while using ComputeCoherentRefBandEnergy(ownCkk) so
	// uncorrelated higher reference grain (N_ref > N_cur) never masquerades as missing real detail.
	inline double ComputeWarpDebiasedParsevalDeficitC(
		double curBandE,
		double refBandERaw,
		double ownCkk,
		double gTerm,
		double qMargin,
		double nEffOwn,
		double warpGain)
	{
		if (!std::isfinite(curBandE) || !std::isfinite(refBandERaw) || !std::isfinite(ownCkk) ||
		    !std::isfinite(gTerm) || !std::isfinite(qMargin) || !std::isfinite(nEffOwn) || !std::isfinite(warpGain))
		{
			return 0.0;
		}
		const double curE = (std::max)(0.0, curBandE - (std::max)(0.0, gTerm));
		const double bw = (std::max)(0.05, (std::min)(1.0, warpGain));
		const double innerXR = 0.5 * (curBandE + refBandERaw - ownCkk);
		if (curE > kSolveNumericalFloor && !(innerXR > 0.0))
			return 0.0;
		// Only debit coding/quant error qMargin from cleanCur when the noise-immune inner product proves innerXR > curE;
		// on equal-structure noisy refs (innerXR <= curE), gCurCoh reduces identically to gTerm (zero N_ref leak).
		const double qCoh = (std::min)((std::max)(0.0, qMargin), (std::max)(0.0, innerXR - curE));
		const double gCurCoh = (std::max)(0.0, gTerm) + qCoh;
		const double refERaw = ComputeCoherentRefBandEnergy(curBandE, refBandERaw, ownCkk, gCurCoh, gTerm, bw);
		if (!(refERaw > kSolveNumericalFloor))
			return 0.0;
		const double hatS = refERaw / bw;
		if (hatS <= curE)
			return 0.0;
		const double alpha = std::sqrt((std::min)(1.0, curE / (std::max)(hatS, kSolveNumericalFloor)));
		if (bw <= alpha * alpha)
			return 0.0;
		const double cleanExcess = hatS - curE;
		const double qM = (std::max)(kSolveNumericalFloor, qMargin);
		const double nEff = (std::max)(1.0, nEffOwn);
		const double seH0 = std::sqrt(2.0 / nEff) * (curE / bw);
		const double gateFloor = (std::max)(qM, 2.0 * seH0);
		if (cleanExcess <= gateFloor)
			return 0.0;
		const double dropGate = SmoothstepC1(0.25, 0.50, cleanExcess / hatS);
		const double snrGate = SmoothstepC1(gateFloor, 2.0 * gateFloor, cleanExcess);
		const double sqrtTerm = std::sqrt(hatS) - std::sqrt(bw * curE);
		if (!(sqrtTerm > 0.0))
			return 0.0;
		const double deltaE = (1.0 - alpha) * sqrtTerm * std::sqrt(refERaw * bw) * dropGate * snrGate;
		return (std::isfinite(deltaE) && deltaE > 0.0) ? deltaE : 0.0;
	}

	inline double EstimateAsymmetricParsevalDeficitC(
		double curBandE,
		double refBandE,
		double ownCkk,
		double pooledCkk,
		double gTerm,
		double qMargin,
		double nEffOwn,
		double refGTerm = -1.0)
	{
		if (!std::isfinite(curBandE) || !std::isfinite(refBandE) || !std::isfinite(ownCkk) ||
		    !std::isfinite(pooledCkk) || !std::isfinite(gTerm) || !std::isfinite(qMargin) || !std::isfinite(nEffOwn))
		{
			return 0.0;
		}
		const double curE = curBandE > 0.0 ? curBandE : 0.0;
		const double refE = refBandE > 0.0 ? refBandE : 0.0;
		const double ckkOwn = ownCkk > 0.0 ? ownCkk : 0.0;
		const double ckkPool = pooledCkk > 0.0 ? pooledCkk : 0.0;
		const double gT = gTerm > 0.0 ? gTerm : 0.0;
		const double qM = qMargin > 0.0 ? qMargin : 0.0;
		const double effN = nEffOwn > 1.0 ? nEffOwn : 1.0;
		const double cleanCurE = (curE > gT) ? (curE - gT) : 0.0;
		const double gRef = (std::isfinite(refGTerm) && refGTerm >= 0.0) ? refGTerm : gT;
		const double cleanRefE = (refE > gRef) ? (refE - gRef) : 0.0;
		// Note: sharpExcess = (refE - curE) - ckkOwn below already cancels arbitrary uncorrelated N_ref > N_cur identically!
		if (!(cleanRefE > cleanCurE + qM) || !(curE > kSolveNumericalFloor))
			return 0.0;
		const double sharpExcess = (refE - curE) - ckkOwn;
		const double seMargin = 4.0 * std::sqrt((ckkOwn * curE) / effN);
		const double threshold = (qM > seMargin) ? qM : seMargin;
		if (!(sharpExcess > threshold))
			return 0.0;
		const double p = 0.5 * sharpExcess;
		const double tRaw = (threshold > kSolveNumericalFloor) ? ((sharpExcess - threshold) / threshold) : 1.0;
		const double t = (tRaw <= 0.0) ? 0.0 : (tRaw >= 1.0 ? 1.0 : tRaw);
		const double ramp = t * t * (3.0 - 2.0 * t);
		const double cProj = ((p * p) / curE) * ramp;
		const double upperCap = (ckkOwn < ckkPool) ? ckkOwn : ckkPool;
		return (cProj < upperCap) ? cProj : upperCap;
	}

	// Decoupled A2e frame prior (Pass 4 Fix 1): exact 50th-percentile median FIRST (unbiased on textured
	// streams, zero upward flicker bias), falling back cleanly to exact 75th-percentile Q3 and then the
	// positive active-cell mean ONLY when median == 0 on sparsely damaged (>50% flat-sky) frames (1:1 GPU parity).
	inline double ComputeActiveA2ePriorQ3(std::vector<double>& samples)
	{
		if (samples.empty())
			return 0.0;
		double posSum = 0.0;
		size_t posCnt = 0;
		for (double& v : samples)
		{
			if (!std::isfinite(v) || v < 0.0)
				v = 0.0;
			if (v > 0.0)
			{
				posSum += v;
				++posCnt;
			}
		}
		if (posCnt == 0u)
			return 0.0;
		const size_t n = samples.size();
		const size_t mLo = (n - 1u) / 2u;
		const size_t mHi = n / 2u;
		const double mvLo = RobustStats::NthSmallest(samples, mLo);
		const double mvHi = (mHi != mLo) ? RobustStats::NthSmallest(samples, mHi) : mvLo;
		const double med = 0.5 * (mvLo + mvHi);
		if (med > 0.0)
			return med;
		const size_t kLo = (3u * (n - 1u)) / 4u;
		const size_t kHi = (3u * (n - 1u) + 3u) / 4u;
		const double vLo = RobustStats::NthSmallest(samples, kLo);
		const double vHi = (kHi != kLo) ? RobustStats::NthSmallest(samples, kHi) : vLo;
		const double q3 = 0.5 * (vLo + vHi);
		if (q3 > 0.0)
			return q3;
		return posSum / static_cast<double>(posCnt);
	}

	// Unbiased 50th-percentile median A2e frame prior (Wave-A noct120 zero-prior fix, Rule 1):
	// Under zero true own coding error (pure grain / dark clean frames, E[c_iv_raw] <= 0), >= 50%
	// of cells clip to c_iv_clipped == 0.0 while the remaining cells form a one-sided positive
	// estimation-noise tail. Falling back to Q3 or averaging only positive outliers fabricates a
	// non-vanishing positive prior (+0.67..+0.80*se) that pulls clean zero-error cells upward under
	// Empirical Bayes shrinkage. Returning the exact 50th-percentile median stays 0.0 when >= 50%
	// of cells have zero error, while localized genuine deficits still recover via EB tau^2 > 0,
	// orthogonal bi-prediction U_perp, and asymmetric Parseval deficit (1:1 CPU/GPU Luma & Chroma).
	inline double ComputeMedianA2ePrior(std::vector<double>& samples)
	{
		if (samples.empty())
			return 0.0;
		for (double& v : samples)
		{
			if (!std::isfinite(v) || v < 0.0)
				v = 0.0;
		}
		const size_t n = samples.size();
		const size_t mLo = (n - 1u) / 2u;
		const size_t mHi = n / 2u;
		const double mvLo = RobustStats::NthSmallest(samples, mLo);
		const double mvHi = (mHi != mLo) ? RobustStats::NthSmallest(samples, mHi) : mvLo;
		return 0.5 * (mvLo + mvHi);
	}

	// ---- Blind Estimator A2: Codec Rounding Prior (Two-Sided Exponential / Laplacian Quantization Cells, refs/111 s3.3) ----
	// For step Delta, dead-zone offset phi (1/6 inter, 1/3 intra), dead-zone half-width theta = (1 - phi) * Delta,
	// and zero-coefficient fraction pi0 in (0, 1):
	//   MLE decay rate: lambda = -ln(1 - pi0) / theta
	//   V0(lambda, theta) = (2 / lambda^2) * (1 - exp(-b) * (1 + b + 0.5 b^2)) / (1 - exp(-b)),  b = lambda * theta
	//     Uniform limit (b -> 0): theta^2 / 3
	//   V1(lambda, Delta, phi) = v + (m - phi * Delta)^2
	//     m = Delta * (1/a - 1/(exp(a) - 1)),  v = Delta^2 * (1/a^2 - exp(a)/(exp(a) - 1)^2),  a = lambda * Delta
	//     Uniform limit (a -> 0, phi = 1/2): Delta^2 / 12
	struct RoundingCellStats
	{
		double stepDelta = 0.0;
		double phi = kDeadZonePhiInter;
		double theta = 0.0;
		double zeroFraction = 0.0;
		double expDecayRate = 0.0; // lambda
		double varZero = 0.0;      // V0: conditional MSE on zeroed coeffs (k = 0)
		double varSent = 0.0;      // V1: conditional MSE on sent coeffs (k != 0)
		double sigmaZeroSq = 0.0;  // pi0 * V0
		double sigmaSentSq = 0.0;  // (1 - pi0) * V1
		double totalVar = 0.0;     // sigmaZeroSq + sigmaSentSq
		bool valid = false;
	};

	inline RoundingCellStats ComputeRoundingCellStats(
		double stepDelta,
		double phi,
		double zeroFraction)
	{
		RoundingCellStats st;
		if (!std::isfinite(stepDelta) || !std::isfinite(phi) || !std::isfinite(zeroFraction) ||
		    stepDelta <= 0.0 || phi <= 0.0 || phi >= 1.0 || zeroFraction < 0.0 || zeroFraction > 1.0)
		{
			return st;
		}
		st.stepDelta = stepDelta;
		st.phi = phi;
		st.theta = (1.0 - phi) * stepDelta;
		// Clamp pi0 strictly inside [0, 1 - 1e-9] so ln(1 - pi0) stays finite.
		const double pi0 = zeroFraction < 0.0 ? 0.0 : (zeroFraction > (1.0 - kSolveNumericalFloor) ? (1.0 - kSolveNumericalFloor) : zeroFraction);
		st.zeroFraction = pi0;

		const double lambda = (pi0 > 0.0 && st.theta > kSolveNumericalFloor)
			? (-std::log(1.0 - pi0) / st.theta)
			: 0.0;
		st.expDecayRate = lambda;

		// Conditional MSE on k = 0: V0(lambda, theta).
		const double b = lambda * st.theta;
		if (b < kSmallArgTaylorCutoff)
		{
			// Exact 4th-order Taylor expansion around b = 0: theta^2 * (1/3 - b/12 + b^2/360).
			st.varZero = st.theta * st.theta * (1.0 / 3.0 - b / 12.0 + (b * b) / 360.0);
		}
		else
		{
			const double eb = std::exp(-b);
			const double num = 1.0 - eb * (1.0 + b + 0.5 * b * b);
			const double den = 1.0 - eb;
			st.varZero = (2.0 / (lambda * lambda)) * (num / den);
		}

		// Conditional MSE on k != 0: V1(lambda, Delta, phi) = v + (m - phi * Delta)^2.
		const double a = lambda * stepDelta;
		double m = 0.0;
		double v = 0.0;
		if (a < kSmallArgTaylorCutoff)
		{
			// Exact Taylor limits: m/Delta = 1/2 - a/12 + a^3/720; v/Delta^2 = 1/12 - a^2/240.
			m = stepDelta * (0.5 - a / 12.0 + (a * a * a) / 720.0);
			v = stepDelta * stepDelta * (1.0 / 12.0 - (a * a) / 240.0);
		}
		else if (a > 40.0)
		{
			// IEEE-754 FP64 asymptotic cutoff: exp(-40) ~= 4.25e-18 < DBL_EPSILON / 2 (1.11e-16),
			// so 1/(exp(a) - 1) and exp(a)/(exp(a) - 1)^2 vanish below FP64 machine precision:
			// m -> 1 / lambda, v -> 1 / lambda^2 exactly to 53-bit significand precision.
			m = 1.0 / lambda;
			v = 1.0 / (lambda * lambda);
		}
		else
		{
			const double ea = std::exp(a);
			const double eam1 = ea - 1.0;
			m = stepDelta * (1.0 / a - 1.0 / eam1);
			v = stepDelta * stepDelta * (1.0 / (a * a) - ea / (eam1 * eam1));
		}
		if (v < 0.0)
			v = 0.0;
		const double bias = m - phi * stepDelta;
		st.varSent = v + bias * bias;

		st.sigmaZeroSq = pi0 * st.varZero;
		st.sigmaSentSq = (1.0 - pi0) * st.varSent;
		st.totalVar = st.sigmaZeroSq + st.sigmaSentSq;
		st.valid = std::isfinite(st.totalVar);
		return st;
	}

	// Sharing-adjusted Estimator A2 (refs/111 s3.3):
	// c_A2,kj = sigma_s^2 + (1 - zeta_kj) * sigma_z^2, where zeta_kj = 1 on exact copies of ref k.
	inline double EstimateC_A2(const RoundingCellStats& st, bool isExactCopyOfRef)
	{
		if (!st.valid)
			return 0.0;
		const double zeta = isExactCopyOfRef ? 1.0 : 0.0;
		return st.sigmaSentSq + (1.0 - zeta) * st.sigmaZeroSq;
	}

	// Conservative Primary Estimator A3 (refs/111 s3.4): min(A1, A2).
	inline double EstimateC_A3(double cA1, double cA2)
	{
		if (!std::isfinite(cA1) || !std::isfinite(cA2))
			return 0.0;
		const double lo = (std::min)(cA1, cA2);
		return lo > 0.0 ? lo : 0.0;
	}

	// Dispatch blind c estimation per configured VarianceEstimator.
	inline double SelectBlindC(VarianceEstimator est, double cA1, double cA2)
	{
		switch (est)
		{
		case VarianceEstimator::A1_ThreeCorneredHat:
			return (std::isfinite(cA1) && cA1 > 0.0) ? cA1 : 0.0;
		case VarianceEstimator::A2_RoundingCells:
			return (std::isfinite(cA2) && cA2 > 0.0) ? cA2 : 0.0;
		case VarianceEstimator::A3_ConservativeMin:
			return EstimateC_A3(cA1, cA2);
		}
		return 0.0;
	}

	// Pass 5 (Lever 1): Un-clamp proven orthogonal bi-prediction (betaBiPred > 0) inside A3_ConservativeMin.
	// Smoothly blends min(cA1, cA2) toward cA1 by betaBiPred in [0, 1]:
	//   - betaBiPred == 0 (unaligned or non-bi-predicted cells): bit-identical to EstimateC_A3(cA1, cA2).
	//   - betaBiPred == 1 (proven opposite-sign bi-predicted valley with aligned M-band refs): trusts cA1.
	//   - Strictly <= cA1 everywhere so blurrier-ref abstention (cA1 == 0) remains exact 0.0.
	inline double SelectBlindCWithBiPred(VarianceEstimator est, double cA1, double cA2, double betaBiPred)
	{
		if (est != VarianceEstimator::A3_ConservativeMin)
			return SelectBlindC(est, cA1, cA2);
		const double a1 = (std::isfinite(cA1) && cA1 > 0.0) ? cA1 : 0.0;
		const double a2 = (std::isfinite(cA2) && cA2 > 0.0) ? cA2 : 0.0;
		const double cMin = (a1 < a2) ? a1 : a2;
		const double b = (std::isfinite(betaBiPred) && betaBiPred > 0.0)
			? (betaBiPred > 1.0 ? 1.0 : betaBiPred)
			: 0.0;
		return cMin + b * (a1 - cMin);
	}

	// M1B Candidate C: Lift A3_ConservativeMin strictly toward the reference's own-cell bi-prediction /
	// energy-deficit estimate `cOwn` (computed before cross-ref EB pooling), gated by betaBiPred > 0 and !refBlurrierM[k].
	inline double SelectBlindCWithOwnBiPred(
		VarianceEstimator est,
		double cA1,
		double cA2,
		double cOwn,
		double betaBiPred)
	{
		if (est != VarianceEstimator::A3_ConservativeMin)
			return SelectBlindC(est, cA1, cA2);
		const double a1 = (std::isfinite(cA1) && cA1 > 0.0) ? cA1 : 0.0;
		const double a2 = (std::isfinite(cA2) && cA2 > 0.0) ? cA2 : 0.0;
		const double cMin = (a1 < a2) ? a1 : a2;
		const double b = (std::isfinite(betaBiPred) && betaBiPred > 0.0)
			? (betaBiPred > 1.0 ? 1.0 : betaBiPred)
			: 0.0;
		if (!(b > 0.0))
			return cMin;
		const double own = (std::isfinite(cOwn) && cOwn > 0.0) ? cOwn : 0.0;
		return cMin + b * (own - cMin);
	}

	// ---- STRICT & CELL Residual Projection (refs/111 s5; Owner Q1) ----

	// Project one transform coefficient `blendedCoeff` against its received quantized residual `sentCoeff`
	// given quantization step `stepDelta` and dead-zone offset `phi`.
	//   - Level k == 0 (zeroed dead-zone): clipped to [-theta, +theta] in BOTH STRICT and CELL modes.
	//   - Level k != 0 (sent coefficient):
	//       STRICT -> returns `sentCoeff` unchanged (exact bitstream residual preserved).
	//       CELL   -> clipped to rounding cell I_k:
	//                 k > 0: [(k - phi) * Delta, (k + 1 - phi) * Delta]
	//                 k < 0: [(k - 1 + phi) * Delta, (k + phi) * Delta]
	inline double ProjectTransformCoeff(
		double sentCoeff,
		double blendedCoeff,
		double stepDelta,
		double phi,
		ResidualMode mode)
	{
		if (!std::isfinite(sentCoeff) || !std::isfinite(blendedCoeff) ||
		    !std::isfinite(stepDelta) || !std::isfinite(phi) ||
		    stepDelta <= 0.0 || phi < 0.0 || phi >= 1.0)
		{
			return std::isfinite(sentCoeff) ? sentCoeff : 0.0;
		}
		const double theta = (1.0 - phi) * stepDelta;
		// Exact dead-zone quantizer cell index:
		//   |x| < theta => k = 0;  |x| >= theta => |k| = floor(|x| / Delta + phi).
		// Guarantees sentCoeff always lies inside its own cell I_k and maps k * Delta -> k identically.
		const double absSent = std::fabs(sentCoeff);
		long long level = 0;
		if (absSent >= theta)
		{
			const long long mag = static_cast<long long>(std::floor(absSent / stepDelta + phi));
			level = (sentCoeff >= 0.0) ? mag : -mag;
		}
		if (level == 0)
		{
			return (std::max)(-theta, (std::min)(theta, blendedCoeff));
		}
		if (mode == ResidualMode::Strict)
		{
			return sentCoeff;
		}
		// CELL mode: keep coefficient strictly inside its own quantization cell I_k.
		const double k = static_cast<double>(level);
		double lo = 0.0, hi = 0.0;
		if (level > 0)
		{
			lo = (k - phi) * stepDelta;
			hi = (k + 1.0 - phi) * stepDelta;
		}
		else
		{
			lo = (k - 1.0 + phi) * stepDelta;
			hi = (k + phi) * stepDelta;
		}
		return (std::max)(lo, (std::min)(hi, blendedCoeff));
	}

	// Orthonormal 8x8 separable DCT-II (for identified AVC/MPEG transform-domain STRICT/CELL projection).
	inline void ForwardDct8x8(const double in[64], double out[64])
	{
		double tmp[64] = {};
		const double invSqrt8 = 1.0 / std::sqrt(8.0);
		const double scaleAc = 0.5; // sqrt(2 / 8)
		for (int y = 0; y < 8; ++y)
		{
			for (int u = 0; u < 8; ++u)
			{
				const double cu = (u == 0) ? invSqrt8 : scaleAc;
				double sum = 0.0;
				for (int x = 0; x < 8; ++x)
					sum += in[y * 8 + x] * std::cos(kDctPi * (2.0 * x + 1.0) * u / 16.0);
				tmp[y * 8 + u] = cu * sum;
			}
		}
		for (int u = 0; u < 8; ++u)
		{
			for (int v = 0; v < 8; ++v)
			{
				const double cv = (v == 0) ? invSqrt8 : scaleAc;
				double sum = 0.0;
				for (int y = 0; y < 8; ++y)
					sum += tmp[y * 8 + u] * std::cos(kDctPi * (2.0 * y + 1.0) * v / 16.0);
				out[v * 8 + u] = cv * sum;
			}
		}
	}

	inline void InverseDct8x8(const double in[64], double out[64])
	{
		double tmp[64] = {};
		const double invSqrt8 = 1.0 / std::sqrt(8.0);
		const double scaleAc = 0.5;
		for (int v = 0; v < 8; ++v)
		{
			for (int x = 0; x < 8; ++x)
			{
				double sum = 0.0;
				for (int u = 0; u < 8; ++u)
				{
					const double cu = (u == 0) ? invSqrt8 : scaleAc;
					sum += cu * in[v * 8 + u] * std::cos(kDctPi * (2.0 * x + 1.0) * u / 16.0);
				}
				tmp[v * 8 + x] = sum;
			}
		}
		for (int x = 0; x < 8; ++x)
		{
			for (int y = 0; y < 8; ++y)
			{
				double sum = 0.0;
				for (int v = 0; v < 8; ++v)
				{
					const double cv = (v == 0) ? invSqrt8 : scaleAc;
					sum += cv * tmp[v * 8 + x] * std::cos(kDctPi * (2.0 * y + 1.0) * v / 16.0);
				}
				out[y * 8 + x] = sum;
			}
		}
	}

	// Transform-domain 8x8 DCT residual projection for an identified codec transform (AVC/MPEG 8x8).
	// `sentResidual` = X - P_B; `blendedResidual` = z - P_B; writes projected residual into `outResidual`.
	inline void ProjectResidual8x8Dct(
		const double sentResidual[64],
		const double blendedResidual[64],
		double stepDelta,
		double phi,
		ResidualMode mode,
		double outResidual[64])
	{
		double sentDct[64] = {};
		double blendDct[64] = {};
		double projDct[64] = {};
		ForwardDct8x8(sentResidual, sentDct);
		ForwardDct8x8(blendedResidual, blendDct);
		for (int i = 0; i < 64; ++i)
			projDct[i] = ProjectTransformCoeff(sentDct[i], blendDct[i], stepDelta, phi, mode);
		InverseDct8x8(projDct, outResidual);
	}

	// Transform-unknown pixel-domain band bound (HEVC / AV1 over HDMI, TD-U3 / Owner D3, refs/111 s5):
	//   |Delta_j(p)| <= kappa_c * sqrt(U_j(block))
	// Always engages StandInKind::TransformUnknownBound visibly so the statistical limit is NEVER silent.
	inline double ApplyTransformUnknownBound(
		double rawDelta,
		double totalStepVar,
		StandInRegistry* standIns,
		double kappaC = kPixelBoundSigma)
	{
		if (standIns != nullptr)
			standIns->Engage(StandInKind::TransformUnknownBound);
		if (!std::isfinite(rawDelta) || !std::isfinite(totalStepVar) || !std::isfinite(kappaC) ||
		    totalStepVar < 0.0 || kappaC <= 0.0)
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::NonFiniteClosure, "ApplyTransformUnknownBound non-finite");
			return 0.0;
		}
		const double bound = kappaC * std::sqrt(totalStepVar);
		return (std::max)(-bound, (std::min)(bound, rawDelta));
	}

	// Joint cross-band transform-unknown limit (TD-U3 / H-1 / Owner D3):
	//   |sum_j Delta_j(p)| <= kappa_c * sqrt(sum_j U_j(block))
	// Prevents the three bands (L, M, H) from each independently spending the full allowance.
	inline double ApplyJointCrossBandBound(
		double sumDelta,
		double sumBandVar,
		StandInRegistry* standIns,
		double kappaC = kPixelBoundSigma)
	{
		if (standIns != nullptr)
			standIns->Engage(StandInKind::TransformUnknownBound);
		if (!std::isfinite(sumDelta) || !std::isfinite(sumBandVar) || !std::isfinite(kappaC) ||
		    sumBandVar < 0.0 || kappaC <= 0.0)
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::NonFiniteClosure, "ApplyJointCrossBandBound non-finite");
			return 0.0;
		}
		const double bound = kappaC * std::sqrt(sumBandVar);
		return (std::max)(-bound, (std::min)(bound, sumDelta));
	}

	// Resolve upstream U7 gradual fadeKeep in [0, 1] (Rule 1 + Rule 4):
	// Non-finite fails closed to 0.0 (sets outNonFinite = true); finite values clamp to [0.0, 1.0].
	inline double ResolveFadeKeep(double rawFadeKeep, bool& outNonFinite)
	{
		outNonFinite = false;
		if (!std::isfinite(rawFadeKeep))
		{
			outNonFinite = true;
			return 0.0;
		}
		return RampMath::Clamp01(rawFadeKeep);
	}

	// P7 3x3 projective camera homography mapping current luma pixel (x, y) -> reference luma pixel (sx, sy):
	//   w  = h[6]*x + h[7]*y + h[8]
	//   sx = (h[0]*x + h[1]*y + h[2]) / w
	//   sy = (h[3]*x + h[4]*y + h[5]) / w
	// Pass 4 (M1): Canonical signed/unsigned frame-span magnitude normalizer (1:1 CPU & GPU).
	// Accepts positive or negative delta-t (e.g. -4 for nextPeak), mapping 0 -> 1 and INT_MIN safely -> INT_MAX.
	inline int NormalizeFrameSpan(int span)
	{
		if (span == 0)
			return 1;
		const int64_t mag = (span < 0) ? -static_cast<int64_t>(span) : static_cast<int64_t>(span);
		const int64_t kMaxInt = static_cast<int64_t>(0x7FFFFFFF);
		return static_cast<int>((mag > kMaxInt) ? kMaxInt : mag);
	}

	// Applied strictly on RegionMotionClass::Camera (rigid background) cells when valid == true;
	// NEVER overrides moving foreground Object vectors. Default valid == false -> 100% bit-identical baseline.
	struct Homography3x3
	{
		double h[9] = { 1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0 };
		bool valid = false;

		static Homography3x3 Identity(bool isValid = true)
		{
			Homography3x3 out;
			out.valid = isValid;
			return out;
		}

		// Construct from a row-major 3x3 projective matrix (P7/P9 camera homography).
		// Preserves out.valid = isValid even if m[] contains NaN/Inf so Project()/GPU hBad visibly fire NonFiniteClosure (M2).
		static Homography3x3 FromRowMajor9(const double m[9], bool isValid = true)
		{
			Homography3x3 out;
			if (m == nullptr)
				return out;
			for (int i = 0; i < 9; ++i)
				out.h[i] = m[i];
			out.valid = isValid;
			return out;
		}

		static Homography3x3 FromRowMajor9(const float m[9], bool isValid = true)
		{
			Homography3x3 out;
			if (m == nullptr)
				return out;
			for (int i = 0; i < 9; ++i)
				out.h[i] = static_cast<double>(m[i]);
			out.valid = isValid;
			return out;
		}

		static Homography3x3 FromRowMajor9(const std::array<double, 9>& m, bool isValid = true)
		{
			return FromRowMajor9(m.data(), isValid);
		}

		// Single-resample composition H_cur_to_key = H_prev_to_key * H_cur_to_prev (normalized by h[8]).
		// Maps current-frame coordinates directly into keyframe-bank coordinates in ONE resample over 8-32+ frames.
		// Fails closed (valid = false) on any non-finite entry or vanishing projective scale h[8].
		static Homography3x3 Compose(const Homography3x3& hPrevToKey, const Homography3x3& hCurToPrev)
		{
			Homography3x3 out;
			out.valid = false;
			if (!hPrevToKey.valid || !hCurToPrev.valid || !hPrevToKey.AllFinite() || !hCurToPrev.AllFinite())
				return out;
			double m[9] = {};
			for (int r = 0; r < 3; ++r)
			{
				for (int c = 0; c < 3; ++c)
				{
					m[r * 3 + c] = hPrevToKey.h[r * 3 + 0] * hCurToPrev.h[0 * 3 + c] +
					               hPrevToKey.h[r * 3 + 1] * hCurToPrev.h[1 * 3 + c] +
					               hPrevToKey.h[r * 3 + 2] * hCurToPrev.h[2 * 3 + c];
				}
			}
			const double s = m[8];
			if (!std::isfinite(s) || std::fabs(s) <= kSolveNumericalFloor)
				return out;
			const double invS = 1.0 / s;
			for (int i = 0; i < 9; ++i)
			{
				out.h[i] = m[i] * invS;
				if (!std::isfinite(out.h[i]))
					return Homography3x3{};
			}
			out.h[8] = 1.0;
			out.valid = true;
			return out;
		}

		bool AllFinite() const
		{
			for (int i = 0; i < 9; ++i)
				if (!std::isfinite(h[i]))
					return false;
			return true;
		}

		bool Project(double x, double y, double& outSx, double& outSy) const
		{
			if (!valid || !AllFinite())
				return false;
			const double w = h[6] * x + h[7] * y + h[8];
			if (!std::isfinite(w) || std::fabs(w) <= kHomographyDenominatorFloor)
				return false;
			const double safeW = (std::fabs(w) > kHomographyDenominatorFloor) ? w : 1.0;
			const double invW = 1.0 / safeW;
			const double sx = (h[0] * x + h[1] * y + h[2]) * invW;
			const double sy = (h[3] * x + h[4] * y + h[5]) * invW;
			if (!std::isfinite(sx) || !std::isfinite(sy))
				return false;
			outSx = sx;
			outSy = sy;
			return true;
		}

		// Exact affine-extremum check for zero-copy (!readbackCellDiagnostics) paths:
		// true iff valid && (!AllFinite() || w(x,y) vanishes/crosses zero anywhere inside [x0,x1)x[y0,y1)).
		bool HasDegenerateProjection(int x0, int y0, int x1, int y1) const
		{
			if (!valid)
				return false;
			if (!AllFinite())
				return true;
			if (x1 <= x0 || y1 <= y0)
				return false;
			const double xs[3] = { static_cast<double>(x0), 0.5 * static_cast<double>(x0 + x1 - 1), static_cast<double>(x1 - 1) };
			const double ys[3] = { static_cast<double>(y0), 0.5 * static_cast<double>(y0 + y1 - 1), static_cast<double>(y1 - 1) };
			double sx = 0.0, sy = 0.0;
			for (double y : ys)
				for (double x : xs)
					if (!Project(x, y, sx, sy))
						return true;
			const double w00 = h[6] * xs[0] + h[7] * ys[0] + h[8];
			const double w10 = h[6] * xs[2] + h[7] * ys[0] + h[8];
			const double w01 = h[6] * xs[0] + h[7] * ys[2] + h[8];
			const double w11 = h[6] * xs[2] + h[7] * ys[2] + h[8];
			const bool hasPos = (w00 > 0.0) || (w10 > 0.0) || (w01 > 0.0) || (w11 > 0.0);
			const bool hasNeg = (w00 < 0.0) || (w10 < 0.0) || (w01 < 0.0) || (w11 < 0.0);
			return hasPos && hasNeg;
		}

		double Determinant() const
		{
			return h[0] * (h[4] * h[8] - h[5] * h[7])
			     - h[1] * (h[3] * h[8] - h[5] * h[6])
			     + h[2] * (h[3] * h[7] - h[4] * h[6]);
		}
	};

	// PROD-9.5 (TD-ANCHOR-H): The single-resample anchor homography H_{cur->anchor} is valid ONLY while a live
	// chain of consecutive P7 step homographies H_{t->t-1} links the current frame to the anchor.
	// At re-anchor, it is Identity ONLY if the re-anchor frame itself carries a valid step (chain live); else invalid.
	inline Homography3x3 AnchorHomographyAtReanchor(const Homography3x3& stepAtReanchor)
	{
		return stepAtReanchor.valid ? Homography3x3::Identity(true) : Homography3x3{};
	}

	// Returns false only when the composed chain became singular (|det| < kHomographyDenominatorFloor) or degenerate
	// over the active rect (h is invalidated; caller reports visibly).
	inline bool AdvanceAnchorHomography(Homography3x3& h, const Homography3x3& step, int anchorAgeFrames, int x0, int y0, int x1, int y1)
	{
		if (!step.valid)
		{
			h = Homography3x3{};
			return true;
		}
		if (!step.AllFinite() || !(std::fabs(step.Determinant()) >= kHomographyDenominatorFloor))
		{
			h = Homography3x3{};
			return false;
		}
		if (h.valid)
			h = Homography3x3::Compose(h, step);
		else if (anchorAgeFrames == 1)
			h = step;
		else
			return true;
		if (!h.valid || !h.AllFinite() || !(std::fabs(h.Determinant()) >= kHomographyDenominatorFloor) ||
		    h.HasDegenerateProjection(x0, y0, x1, y1))
		{
			h = Homography3x3{};
			return false;
		}
		return true;
	}

	// PROD-9.5 (flash-frame audit fix): A P4 flash frame breaks the P7 homography chain because both straddling
	// steps cross a photometric flash break; invalidate until the next re-anchor so stale H is never composed.
	inline void BreakAnchorHomographyOnFlash(Homography3x3& h)
	{
		h = Homography3x3{};
	}

	// ---- Stage A4-1: Continuous C^1 Hermite Smoothstep & Per-Region Descriptor Math (Rule 1) ----

	// Canonical C^1 cubic Hermite smoothstep delegating to shared U25 RampMath::Smoothstep (StepWhenEqual),
	// safely returning 0.0 on non-finite inputs and matching GLSL td_smoothstep_c1 1:1.
	inline double SmoothstepC1(double edge0, double edge1, double x)
	{
		if (!std::isfinite(edge0) || !std::isfinite(edge1) || !std::isfinite(x))
			return 0.0;
		const double span = edge1 - edge0;
		if (!(std::fabs(span) > kSolvePivotFloor))
			return (x >= edge1) ? 1.0 : 0.0;
		return RampMath::Smoothstep(edge0, edge1, x, RampMath::SmoothRule::StepWhenEqual);
	}

	// Clamp matched-focus bokeh tolerance to [0.0, kBokehMatchDeltaMax] (0.0 = OFF / disabled).
	inline double ClampBokehMatchDelta(double delta)
	{
		if (!std::isfinite(delta) || !(delta > 0.0))
			return 0.0;
		return delta > kBokehMatchDeltaMax ? kBokehMatchDeltaMax : delta;
	}

	// Per-cell continuous region descriptors derived from P11 (focus confidence), P12 (texture density),
	// kEdgeMap (edge strength), and P10g (grain level), with physics-derived internal fallbacks when absent.
	struct CellRegionDescriptors
	{
		double focusConf = 1.0;          // P11 in [0, 1]: 0 = defocused bokeh, 1 = crisp in-focus (or flat neutral)
		double textureDensity = 0.0;     // P12 in [0, 1]: 0 = flat/smooth, 1 = dense real texture
		double edgeStrength = 0.0;       // kEdgeMap in [0, 1]: 0 = smooth interior, 1 = strong structural edge
		double p10gShare = 0.0;          // P10g in [0, 1]: 0 = grain-free, 1 = strong film grain
		bool curIsOutOfFocus = false;    // True when current cell is optically defocused or explicit bokeh
		std::array<double, kMaxBlendRefs> focusDelta{}; // |focus_ref_k - focus_cur| in [0, 1] per reference
	};

	struct CellRegionInputs
	{
		double curFDebiased = 1.0;
		double curEnergy = 0.0;
		std::array<double, kMaxBlendRefs> refFDebiased = { 1.0, 1.0, 1.0, 1.0 };
		std::array<double, kMaxBlendRefs> refEnergy = {};
		int refCount = 0;
		double curMVar = 0.0;
		double curHVar = 0.0;
		double cellRetainedGrainVar = 0.0;
		double cellOwnGrainVar = 0.0;
		double cellStepScaleSq = 1.0;
		double effNoiseVar = 1.0 / 12.0;
		double baseQuantVar = 1.0 / 12.0;
		double fDefocus = 0.0;
		double fSharp = 1.0;
		double gainMid = 0.0;
		double gainFine = 0.0;
		double gainD3 = 0.0;
		double psdMid = 1.0;
		double psdFine = 1.0;
		bool isExplicitBokeh = false;
		bool opticalIsDefocused = false;
		// Pass 4: Optional M-band energy & 3-sigma Parseval quantization RMS bound so lawful B-frame
		// quantization blur (sqrt(refM2) - sqrt(curM2) <= quantMidRmsBound) is never mistaken for optical focus change.
		double curM2 = 0.0;
		std::array<double, kMaxBlendRefs> refM2 = {};
		double quantMidRmsBound = 0.0;
		// Optional external shared maps (< 0.0 means absent => derive internally from clean bands).
		double extCurFocus = -1.0;
		std::array<double, kMaxBlendRefs> extRefFocus = { -1.0, -1.0, -1.0, -1.0 };
		double extTextureDensity = -1.0;
		double extCellEdge = -1.0;
	};

	// Milestone 2B: Exact analytical H-band Gaussian PSF attenuation crossover bounds derived directly from
	// U2 BandFromBase filter widths (kSigmaBase = 2.5, kSigmaFine = 1.0; Rule 1: zero invented constants):
	//   A_H(b) = 1.0 / (1.0 + (b / kSigmaFine)^2)
	//   - kBokehFocusLo = A_H(kSigmaBase) = 1.0 / (1.0 + (2.5 / 1.0)^2) = 4.0 / 29.0 (~0.137931, optically zero H detail)
	//   - kBokehFocusHi = A_H(kSigmaFine) = 1.0 / (1.0 + (1.0 / 1.0)^2) = 0.5 (-3 dB half-power crossover)
	constexpr double kBokehFocusLo =
		1.0 / (1.0 + (VpUnit::BandFromBase::kSigmaBase / VpUnit::BandFromBase::kSigmaFine) *
		             (VpUnit::BandFromBase::kSigmaBase / VpUnit::BandFromBase::kSigmaFine));
	constexpr double kBokehFocusHi =
		1.0 / (1.0 + (VpUnit::BandFromBase::kSigmaFine / VpUnit::BandFromBase::kSigmaFine) *
		             (VpUnit::BandFromBase::kSigmaFine / VpUnit::BandFromBase::kSigmaFine));

	// Continuous C^1 Hermite bokeh H-band gate in [0, 1] from per-cell in-focus confidence in [0, 1].
	// When useAnalyticalBounds == false (default-OFF M2B), preserves legacy [0.15, 0.25] bit-identically.
	inline double EvaluateBokehFocusGateH(double inFocusConf, bool useAnalyticalBounds)
	{
		const double c = RampMath::Clamp01(inFocusConf);
		return useAnalyticalBounds
			? SmoothstepC1(kBokehFocusLo, kBokehFocusHi, c)
			: SmoothstepC1(0.15, 0.25, c);
	}

	// Evaluate continuous [0, 1] per-cell region descriptors using exact +/- 3 dB (0.5x..2x) and 1-sigma..3-sigma
	// C^1 Hermite smoothsteps derived from BandFromBase noise transfer gains and quantization physics (Rule 1).
	inline CellRegionDescriptors EvaluateCellRegionDescriptors(const CellRegionInputs& in)
	{
		CellRegionDescriptors out;
		const double stepSq = (std::isfinite(in.cellStepScaleSq) && in.cellStepScaleSq > 0.0) ? in.cellStepScaleSq : 1.0;
		const double effNoise = (std::isfinite(in.effNoiseVar) && in.effNoiseVar > 0.0) ? in.effNoiseVar : in.baseQuantVar;
		const double gainMD3 = in.gainMid + in.gainD3;
		const double cellStructFloor = 2.0 * gainMD3 * effNoise * stepSq;

		// 1) P11 focus confidence in [0, 1]: 0 = defocused bokeh, 1 = sharp or flat neutral.
		const double rawCurF = SmoothstepC1(in.fDefocus, in.fSharp, in.curFDebiased);
		const bool hasExtCurF = std::isfinite(in.extCurFocus) && in.extCurFocus >= 0.0;
		const double qMidBound = (std::isfinite(in.quantMidRmsBound) && in.quantMidRmsBound > 0.0) ? in.quantMidRmsBound : 0.0;
		const double curMidRms = std::sqrt((std::max)(0.0, in.curM2));
		if (hasExtCurF)
		{
			out.focusConf = RampMath::Clamp01(in.extCurFocus);
		}
		else if (in.isExplicitBokeh)
		{
			out.focusConf = 0.0;
		}
		else
		{
			const double eConf = SmoothstepC1(0.5 * cellStructFloor, 2.0 * cellStructFloor, in.curEnergy);
			out.focusConf = 1.0 - eConf * (1.0 - rawCurF);
		}
		// LOW-1: Authoritative external P11 (extCurFocus >= 0) is never overridden by clean-band stand-in opticalIsDefocused.
		out.curIsOutOfFocus = in.isExplicitBokeh || (!hasExtCurF && in.opticalIsDefocused) || (out.focusConf < 0.5);

		// 2) Per-reference |focus_ref_k - focus_cur| in [0, 1] focus space (for matched-focus bokeh tailoring).
		// Pass 4: When external P11 is absent and a sharper peak's M-band RMS advantage lies within lawful B-frame
		// quantization (sqrt(refM2) - sqrt(curM2) <= quantMidRmsBound), treat focus difference as quantization blur
		// (focusDelta = 0) and avoid over-attenuating focusConf on quantized in-focus B-frames.
		const int K = in.refCount < 0 ? 0 : (in.refCount > kMaxBlendRefs ? kMaxBlendRefs : in.refCount);
		double quantProtectedFocusConf = out.focusConf;
		for (int k = 0; k < K; ++k)
		{
			const bool hasExtRefF = std::isfinite(in.extRefFocus[k]) && in.extRefFocus[k] >= 0.0;
			if (hasExtCurF && hasExtRefF)
			{
				out.focusDelta[k] = std::fabs(RampMath::Clamp01(in.extRefFocus[k]) - RampMath::Clamp01(in.extCurFocus));
			}
			else
			{
				const double pairE = in.curEnergy > in.refEnergy[k] ? in.curEnergy : in.refEnergy[k];
				const double pairConf = SmoothstepC1(0.5 * cellStructFloor, 2.0 * cellStructFloor, pairE);
				const double fCur = hasExtCurF ? RampMath::Clamp01(in.extCurFocus) : rawCurF;
				const double fRef = hasExtRefF ? RampMath::Clamp01(in.extRefFocus[k])
				                               : SmoothstepC1(in.fDefocus, in.fSharp, in.refFDebiased[k]);
				const double refMidRms = std::sqrt((std::max)(0.0, in.refM2[k]));
				const bool withinQuantBlur = (!hasExtCurF && !hasExtRefF && qMidBound > 0.0 &&
				                              !in.isExplicitBokeh && !in.opticalIsDefocused &&
				                              fRef > fCur && (refMidRms - curMidRms) <= qMidBound);
				if (withinQuantBlur)
				{
					out.focusDelta[k] = 0.0;
					if (fRef > quantProtectedFocusConf)
						quantProtectedFocusConf = fRef;
				}
				else
				{
					out.focusDelta[k] = pairConf * std::fabs(fRef - fCur);
				}
			}
		}
		if (!hasExtCurF && !in.isExplicitBokeh && !in.opticalIsDefocused)
			out.focusConf = quantProtectedFocusConf;

		// 3) P12 texture/detail density in [0, 1] (+/- 3 dB around 0-dB (M+H) quantization floor).
		if (std::isfinite(in.extTextureDensity) && in.extTextureDensity >= 0.0)
		{
			out.textureDensity = RampMath::Clamp01(in.extTextureDensity);
		}
		else
		{
			const double retG = (std::isfinite(in.cellRetainedGrainVar) && in.cellRetainedGrainVar > 0.0) ? in.cellRetainedGrainVar : 0.0;
			const double cleanM = (in.curMVar - retG * in.gainMid * in.psdMid) > 0.0 ? (in.curMVar - retG * in.gainMid * in.psdMid) : 0.0;
			const double cleanH = (in.curHVar - retG * in.gainFine * in.psdFine) > 0.0 ? (in.curHVar - retG * in.gainFine * in.psdFine) : 0.0;
			const double texFloor = 2.0 * (in.gainMid + in.gainFine) * effNoise * stepSq;
			out.textureDensity = SmoothstepC1(0.5 * texFloor, 2.0 * texFloor, cleanM + cleanH);
		}

		// 4) kEdgeMap cell edge strength in [0, 1] (1-sigma to 3-sigma (M+D3) step-edge amplitude above noise floor).
		if (std::isfinite(in.extCellEdge) && in.extCellEdge >= 0.0)
		{
			out.edgeStrength = RampMath::Clamp01(in.extCellEdge);
		}
		else
		{
			const double md3NoiseVar = gainMD3 * effNoise * stepSq;
			const double edgeFloor = std::sqrt(md3NoiseVar > kSolveNumericalFloor ? md3NoiseVar : kSolveNumericalFloor);
			const double edgeProxy = std::sqrt((in.curEnergy - md3NoiseVar) > 0.0 ? (in.curEnergy - md3NoiseVar) : 0.0);
			out.edgeStrength = SmoothstepC1(edgeFloor, std::sqrt(kHuberKneeSq) * edgeFloor, edgeProxy);
		}

		// 5) P10g grain share in [0, 1] (0.5x to 9x base 1-LSB quantization variance = 0.7x to 3-sigma RMS).
		const double ownG = (std::isfinite(in.cellOwnGrainVar) && in.cellOwnGrainVar > 0.0) ? in.cellOwnGrainVar : 0.0;
		const double retG = (std::isfinite(in.cellRetainedGrainVar) && in.cellRetainedGrainVar > 0.0) ? in.cellRetainedGrainVar : 0.0;
		out.p10gShare = SmoothstepC1(0.5 * in.baseQuantVar, kHuberKneeSq * in.baseQuantVar, ownG + retG);

		return out;
	}

	// ---- Pass 3C Layer 1: Coarse-Band (L) 2-vs-1 Agreement Voter (Rule 1, 1:1 CPU/GPU parity) ----
	// Compares carried/bank anchor coarse-band RMS difference `rmsCarryL` against local peak consensus
	// `rmsLocalL` (normalized by coarse-band noise/quantization floor `sigmaL`).
	// When local peak(s) agree with X_clean while carried anchor disagrees beyond 2-to-3 sigma above
	// 2 * rmsLocalL, smoothly drives g_agree -> 0.0 BEFORE solving w* = C^-1 c!
	inline double ComputeCoarse2vs1VoterGate(double rmsCarryL, double rmsLocalL, double sigmaL)
	{
		if (!std::isfinite(rmsCarryL) || !std::isfinite(rmsLocalL) || !std::isfinite(sigmaL))
			return 0.0;
		const double sig = (sigmaL > kSolveNumericalFloor) ? sigmaL : kSolveNumericalFloor;
		const double excess = rmsCarryL - 2.0 * (rmsLocalL > 0.0 ? rmsLocalL : 0.0);
		// Derived 2-sigma to 3-sigma tail (sqrt(kHuberKneeSq) = 3.0):
		// g_agree = 1.0 when rmsCarryL <= 2*rmsLocalL + 2*sig; 0.0 when rmsCarryL >= 2*rmsLocalL + 3*sig.
		const double hiSigma = std::sqrt(kHuberKneeSq);
		return 1.0 - SmoothstepC1(2.0 * sig, hiSigma * sig, excess);
	}

	// ---- Pass 3C Layer 3: Per-Pixel Grain-Free 3x3 Salvi TAA Neighborhood Envelope Clamp (Rule 1) ----
	// Intersects the 3x3 min/max AABB and 3-sigma variance interval around X_clean, admitting quantization-cell
	// slack `qFloor = sqrt(max(baseQuantVar * bandGain, cellOwnU))` so legitimate quantization recovery passes
	// while rogue ghost edges outside the local 3x3 envelope are physically impossible.
	inline double ClampToSalvi3x3Envelope(
		double refV,
		double min3x3,
		double max3x3,
		double mu3x3,
		double sig3x3,
		double qFloor)
	{
		if (!std::isfinite(refV) || !std::isfinite(min3x3) || !std::isfinite(max3x3) ||
		    !std::isfinite(mu3x3) || !std::isfinite(sig3x3) || !std::isfinite(qFloor))
		{
			return std::isfinite(mu3x3) ? mu3x3 : 0.0;
		}
		const double q = qFloor > 0.0 ? qFloor : 0.0;
		const double gamma = std::sqrt(kHuberKneeSq); // Exact 3.0-sigma Gaussian tail
		const double boxLo = min3x3 - q;
		const double boxHi = max3x3 + q;
		const double varLo = mu3x3 - gamma * (sig3x3 > 0.0 ? sig3x3 : 0.0) - q;
		const double varHi = mu3x3 + gamma * (sig3x3 > 0.0 ? sig3x3 : 0.0) + q;
		double lo = (boxLo > varLo) ? boxLo : varLo;
		double hi = (boxHi < varHi) ? boxHi : varHi;
		if (lo > hi)
		{
			lo = boxLo;
			hi = boxHi;
		}
		if (refV < lo) return lo;
		if (refV > hi) return hi;
		return refV;
	}
}
