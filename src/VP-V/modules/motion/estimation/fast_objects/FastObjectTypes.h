// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Small Fast Objects & Trajectory-Type Study: pure POD types, derived physics/statistical
// constants, exact chi-squared utilities, compact mask helpers, and diagnostic formatting.
// Pure C++14/17, zero Windows headers, zero static/thread_local mutable state.
//
// Coordinate & unit conventions:
//  * CameraModel::Params homographies operate in picture-centred source px (see CameraMotion.h).
//  * BlobCandidate::cx/cy, FastObjectTrack::cx/cy, maskBox, and Capsule use top-left frame
//    source px ([0, srcW) x [0, srcH)).
//  * FastObjectTrack::vx/vy is the exact frame t -> t+1 pair displacement in source px.
//  * FastObjectTrack::velXPerSec/velYPerSec and ax/ay are physical velocity (source px/s) and
//    acceleration (source px/s^2) in frame t's stabilized plane using PairTiming::Seconds.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

#include "../../../../core/AheadCeiling.h"
#include "../global_model/CameraMotion.h"

namespace FastObjects
{
	// -------------------------------------------------------------------------
	// Structural & Capacity Constants (aligned with VP-V shared products)
	// -------------------------------------------------------------------------
	constexpr int kCellSizeHalfPx = 4;                         // 4x4 half-luma tile = 8x8 source px
	constexpr int kSubQuadSizeHalfPx = kCellSizeHalfPx / 2;    // 2x2 disjoint sub-quad inside each 4x4 cell
	constexpr int kSubQuadCount = (kCellSizeHalfPx / kSubQuadSizeHalfPx) * (kCellSizeHalfPx / kSubQuadSizeHalfPx); // M = 4 disjoint 2x2 sub-quads
	constexpr int kDirLineChordCount = 10;                     // 4 horizontal + 4 vertical + 2 main/anti-diagonal 4-sample chords in 4x4 cell
	constexpr int kCombinedSubCellFilterTrials = kSubQuadCount + kDirLineChordCount; // M = 14 joint sub-cell Bonferroni trials
	constexpr uint32_t kMaxActiveCells = 256;                  // Base GPU->CPU compact tier (258 x 16 B = 4,128 B/slot -> 16,784 B total)
	constexpr uint32_t kMaxActiveCellsCeiling = 2048;          // Area-scaled ceiling (2050 x 16 B = 32,800 B/slot -> 131,472 B expanded)
	constexpr double kClutterOverflowAreaFrac = 0.02;          // 2% active picture area cap (1/50 elementary ratio: 256@<=540p, 288@720p, ~648@1080p, 2048@4K)
	constexpr uint32_t kMinMadNonZeroSamples = 16;             // Minimum non-P_SKIP Camera-block samples for MAD noise floor
	constexpr uint32_t kMaxBlobs = 32;                         // 32 x 64 B = 2048 B blob cap
	constexpr uint32_t kMaxTracksDefault = 8;                  // Default active track cap
	constexpr uint32_t kMaxTracksHardCap = 32;                 // Fixed array capacity (zero heap alloc)
	constexpr int kMaskDim = 16;                               // 16x16 compact binary support mask (256 bits)
	constexpr int kWindowAheadMax = static_cast<int>(VpSkeleton::kAheadCeiling); // 6 frames ahead
	constexpr int kWindowBackMax = 6;                          // 6 frames back (13-frame ring)
	constexpr int kWindowRingCapacity = kWindowBackMax + kWindowAheadMax + 1;
	constexpr int kHotspotGridW = 64;                          // 16:9 coarse clutter-hotspot map
	constexpr int kHotspotGridH = 36;
	constexpr int kHotspotGridCells = kHotspotGridW * kHotspotGridH;
	// LS-MO-CONS item 7 (FC #10): the bright clutter-storm ceiling. More than this many strong compact open-air blobs at once is
	// treated as a storm (confetti, sparks, crowd pan) and does not wake or hold the tracker or promote ball births. 4 is the
	// "1-4 balls in a busy sports scene" tuning (= kMaxDormantScoutClusters / 2 in FastObjectTracker.h); configurable, default unchanged.
	constexpr uint32_t kDefaultStormCeiling = 4u;
	constexpr uint32_t kDormantIdleFrames = static_cast<uint32_t>(VpSkeleton::kAheadCeiling); // Frame CAP of the quiet run (ring-bound)
	constexpr int kActiveTileSamples = 64;                     // 64x64 working-plane tile = 16x16 active cells of 4x4 samples
	constexpr uint32_t kDefaultActiveTileCap = 32u;            // 32 tiles x 64x64 = 131,072 samples (~6.3% of 4K half-res)
	constexpr uint32_t kMaxActiveTilesHardCap = 64u;           // Fixed hard cap for zero-alloc GPU tile buffer (64 x 16 B = 1,024 B)

	// Rate-independent windows (vp-general-not-fixed, audit M4): every rule is stated in SECONDS and converted to frames with
	// the MEASURED pair duration, then capped by the structural ring (kWindowBackMax / kWindowAheadMax frames, which follow
	// VpSkeleton::kAheadCeiling). The second values reproduce the original 6- and 4-frame rules at 60p exactly.
	constexpr double kWindowBackSec = 0.25;                    // Look-back span (6 f at 24p; the ring caps it at 6 f above 24p)
	constexpr double kDormantIdleSec = 0.1;                    // Quiet time before Dormant (6 f at 60p, 3 f at 30p, 12 f at 120p)
	// LS-MO-CONS item 6 (FC #8): history frames a tentative track needs before Stage B confirms it (PushFrame confirms
	// incrementally at historyCount >= 3). The tentative hold never lasts fewer frames than this, at any rate.
	constexpr uint32_t kTentativeConfirmationFrames = 3u;
	constexpr double kDormantHeartbeatSec = 0.08;              // Dormant Q4 luma heartbeat period (4-5 f at 60p, clamped [2, 6])
	constexpr uint32_t kDormantHeartbeatMinFrames = 2u;        // Never more frequent than every 2nd dormant frame
	constexpr uint32_t kDormantHeartbeatMaxFrames = 6u;        // Ring-bound ceiling so tiny pucks wake within 6 frames
	constexpr double kOcclusionCoastSec = 4.0 / 60.0;          // P8-occlusion coast ceiling (4 f at 60p, 2 f at 30p, 8 f at 120p)
	constexpr double kSteadyMadRefreshSec = 0.1;               // GPU steady-MAD reuse refresh (6 f at 60p, 3 f at 30p; ring-capped at 6 f)

	// Converts a time span to a frame count with the measured pair duration: floor(sec / dt) (+1e-9 keeps exact multiples),
	// clamped to [minFrames, capFrames]. Returns 0 when dt is unknown (<= 0): callers abstain rather than assume a rate.
	inline uint32_t FramesForSeconds(double sec, double dtSec, uint32_t minFrames, uint32_t capFrames)
	{
		if (!std::isfinite(dtSec) || !(dtSec > 0.0) || !std::isfinite(sec) || !(sec > 0.0))
			return 0u;
		const double q = sec / dtSec;
		if (!std::isfinite(q))
			return 0u;
		const double f = std::floor(q + 1e-9);
		const double clamped = std::fmin(static_cast<double>(capFrames), std::fmax(static_cast<double>(minFrames), f));
		return static_cast<uint32_t>(clamped);
	}

	// GPU Stage A readback latency (audit L1): FastObjectGpu's 3-slot async staging ring returns frame t's cells up to
	// kStagingRingSlots - 1 = 2 submits later. With look-ahead (lane lead >= 2) the tracker still resolves frame t with its own
	// cells; in causal use the detections are that many frames old, so a causal result is never Valid (ValidityState::Predicted)
	// and PushFrameFromGpu refuses cells of another frame (AbstainReason::StaleDetection).
	constexpr uint32_t kGpuReadbackLatencyFrames = 2u;

	// -------------------------------------------------------------------------
	// Physics & Statistical Constants (Rule 1: every constant derived)
	// -------------------------------------------------------------------------
	constexpr double kPi = 3.14159265358979323846;
	constexpr double kSqrt2 = 1.41421356237309504880;
	constexpr double kInvSqrt12 = 0.28867513459481288225;      // Uniform quantization sigma = delta / sqrt(12)
	constexpr double kMadToSigma = 1.4826022185056020;         // 1 / Phi^-1(0.75), matches RobustStats::kMadToSigma
	constexpr double kSeedSigma = 4.0;                         // 4-sigma Bonferroni bound (~10^6 half-res px)
	constexpr double kIsolatedWakeSigma = 1.5 * kSeedSigma;    // 6-sigma isolated single-frame wake & P8-border recovery bound
	constexpr double kLargeObjBorderSigmaRatio = kIsolatedWakeSigma / kSeedSigma; // Exact 6/4 = 3/2 threshold ratio for P8 outer-border recovery
	constexpr double kLargeObjBorderVarMul = kLargeObjBorderSigmaRatio * kLargeObjBorderSigmaRatio; // Exact variance multiplier (9/4 = 2.25)
	constexpr double kGrowSigma = 3.0;                         // VP-V universal 3-sigma contract
	constexpr double kChi2Dof2_99 = 9.2103403719761836;        // Exact -2 * ln(0.01) for chi^2(2, 0.99)
	constexpr double kElongationRatioMin = 1.1547005383792515; // sqrt(4/3): exact L_est > r_est boundary
	constexpr double kMinBlobAreaHalfPx = 4.0;                 // 2x2 Nyquist sampling limit at half-res
	constexpr double kMaxMinorAxisFrac = 0.03;                 // 3% of active picture height (Plan 73 s2.2)
	constexpr double kLargeBallMaxMinorAxisFrac = 2.0 * kMaxMinorAxisFrac; // Up to 6% H_pic (~65 px @1080p) with circularity + NVOF support
	constexpr double kLargeBallMinCircularity = 0.5;           // Elementary 1/2 compactness bound (disc fill & axis ratio) for near balls
	constexpr double kP8AngleSplitCos = 0.5;                   // Exact cos(pi/3) = 1/2 (60 deg NVOF direction split for ball leaving player)
	constexpr double kEpipolarMaxParallaxSpeedRatio = 0.75;    // Elementary 3/4 ratio: depth parallax behind pitch plane drifts slower than |v_cam|
	constexpr double kMaxSpeedWidthFracPerSec = 2.0;           // 2.0 * W_pic px/s (Plan 73 s2.3)
	constexpr double kWaterProbThreshold = 0.5;                // CE-WATER exclusion threshold (DynamicTexture.h)
	constexpr double kCoastMaxSec = 0.200;                     // 200 ms occlusion coasting ceiling
	constexpr double kHotspotDecaySec = 2.0;                   // 2.0 s exponential decay for clutter hotspots
	constexpr double kManeuverAccelHeightFracPerSec2 = 1.0;    // 1.0 * H_pic px/s^2 broadcast gravity scale
	constexpr float kDefaultMinConfidence = 0.25f;             // Elementary 1/4 floor (> g_NIS(chi2(2,0.99))=0.165)
	// Wald (1945) Sequential Probability Ratio Test bounds: false-track confirmation alpha <= 10^-6, missed-track termination beta = 10^-2.
	constexpr double kSprtFalseTrackAlpha = 1e-6;
	constexpr double kSprtMissedTrackBeta = 1e-2;
	constexpr double kSprtOpenAirMissProb = 0.10;              // Open-air miss tail outside 3-sigma hysteresis gate
	constexpr double kSprtOccludedMissProb = 0.75;             // P8 player / thin net-mesh partial-occlusion miss probability

	// -------------------------------------------------------------------------
	// Exact Chi-Squared Statistical Helpers (Rule 1: zero hand-fitted tables)
	// -------------------------------------------------------------------------

	// Exact survival function S_3(x) = P(chi^2(3) > x) = erfc(sqrt(x/2)) + sqrt(2x/pi) * exp(-x/2).
	inline double Chi2Dof3Survival(double x)
	{
		if (x <= 0.0)
			return 1.0;
		const double halfX = 0.5 * x;
		return std::erfc(std::sqrt(halfX)) + std::sqrt((2.0 * x) / kPi) * std::exp(-halfX);
	}

	// Exact two-sided bivariate standard normal same-sign exceedance tail for correlation rho = 1/2:
	//   P_FA(k; rho = 1/2) = 2 * P(Z_1 > k, Z_2 > k | rho = 1/2)
	// Using the exact latent-factor decomposition Z_i = (U + V_i) / sqrt(2) with independent standard normals:
	//   P(Z_1 > k, Z_2 > k) = integral phi(u) * [0.5 * erfc((sqrt(2)*k - u) / sqrt(2))]^2 du.
	// Evaluated by 64-point deterministic midpoint quadrature over u in [-6, 12] (exact to < 1e-10 for k in [0, 8]).
	// Matches Spec sA.3: P_FA(4.0; 0.5) = 1.32e-5, P_FA(3.0; 0.5) = 4.61e-4.
	inline double BivariateSameSignTailRhoHalf(double k)
	{
		if (!(k > 0.0))
			return 0.5;
		constexpr int kSteps = 64;
		const double uMin = -6.0;
		const double uMax = std::fmax(12.0, kSqrt2 * k + 6.0);
		const double du = (uMax - uMin) / static_cast<double>(kSteps);
		const double invSqrt2Pi = 1.0 / std::sqrt(2.0 * kPi);
		const double invSqrt2 = 1.0 / kSqrt2;
		double integral = 0.0;
		for (int i = 0; i < kSteps; ++i)
		{
			const double u = uMin + (static_cast<double>(i) + 0.5) * du;
			const double phi = invSqrt2Pi * std::exp(-0.5 * u * u);
			const double tail1 = 0.5 * std::erfc((kSqrt2 * k - u) * invSqrt2);
			integral += phi * tail1 * tail1;
		}
		return 2.0 * integral * du;
	}

	// Exact chi^2(3) threshold whose upper tail S_3(x) matches an arbitrary target false-alarm probability targetTail.
	// Safeguarded Newton-bisection over [lo, hi] guarantees monotonic convergence without overshoot even near targetTail -> 1.
	inline double Chi2Dof3ThresholdForTail(double targetTail)
	{
		if (!(targetTail > 0.0) || targetTail >= 1.0)
			return 0.0;
		double lo = 0.0;
		double hi = std::fmax(1.0, -2.0 * std::log(targetTail) + 4.0);
		for (int expand = 0; expand < 16 && Chi2Dof3Survival(hi) > targetTail; ++expand)
		{
			lo = hi;
			hi *= 2.0;
		}
		double x = std::fmin(hi * 0.5, std::fmax(1e-6, -2.0 * std::log(targetTail) + 2.0));
		if (!(x > lo && x < hi))
			x = 0.5 * (lo + hi);
		for (int iter = 0; iter < 32; ++iter)
		{
			const double s = Chi2Dof3Survival(x);
			const double diff = s - targetTail;
			if (diff > 0.0)
				lo = x;
			else
				hi = x;
			if (std::fabs(diff) <= 1e-13 * std::fmax(targetTail, 1e-300) || (hi - lo) <= 1e-12 * std::fmax(1.0, x))
				break;
			const double pdf = std::sqrt(x / (2.0 * kPi)) * std::exp(-0.5 * x);
			double xNext = 0.5 * (lo + hi);
			if (pdf > 1e-300)
			{
				const double cand = x + diff / pdf;
				if (cand > lo && cand < hi)
					xNext = cand;
			}
			const double step = std::fabs(xNext - x);
			x = xNext;
			if (step <= 1e-12 * std::fmax(1.0, x))
				break;
		}
		return x;
	}

	// Exact chi^2(3) threshold whose upper tail matches the bivariate same-sign residual tail P_FA(k; rho = 0.5).
	inline double Chi2Dof3ThresholdForSigma(double k)
	{
		if (!(k > 0.0))
			return 0.0;
		return Chi2Dof3ThresholdForTail(BivariateSameSignTailRhoHalf(k));
	}

	// Exact Bonferroni-calibrated threshold k_trial solving:
	//   BivariateSameSignTailRhoHalf(k_trial) = BivariateSameSignTailRhoHalf(kSeedSigma) / numTrials.
	// Preserves the exact per-cell false-alarm bound across M disjoint sub-quad matched filters (Rule 1: zero magic numbers).
	inline double BonferroniSigmaForTrials(double kSeedSigma, int numTrials)
	{
		if (!(kSeedSigma > 0.0) || numTrials <= 1)
			return kSeedSigma;
		const double baseTail = BivariateSameSignTailRhoHalf(kSeedSigma);
		const double targetTail = baseTail / static_cast<double>(numTrials);
		if (!(baseTail > 0.0) || !(targetTail > 0.0))
			return kSeedSigma;
		const double logTarget = std::log(targetTail);

		double lo = kSeedSigma;
		double fLo = std::log(baseTail) - logTarget; // = ln(numTrials) > 0
		double hi = std::sqrt(kSeedSigma * kSeedSigma + 2.0 * std::log(static_cast<double>(numTrials))) + 1.0;
		double tHi = BivariateSameSignTailRhoHalf(hi);
		for (int expand = 0; expand < 16 && tHi > targetTail; ++expand)
		{
			lo = hi;
			fLo = std::log(std::fmax(tHi, 1e-300)) - logTarget;
			hi *= 2.0;
			tHi = BivariateSameSignTailRhoHalf(hi);
		}
		double fHi = std::log(std::fmax(tHi, 1e-300)) - logTarget; // <= 0
		if (!(fHi <= 0.0))
			return hi;

		for (int iter = 0; iter < 32; ++iter)
		{
			if ((hi - lo) <= 1e-12 * std::fmax(1.0, lo))
				break;
			double mid = 0.5 * (lo + hi);
			if ((iter % 3) != 2 && (fLo - fHi) > 1e-15)
			{
				const double sec = lo + (hi - lo) * (fLo / (fLo - fHi));
				const double margin = 0.05 * (hi - lo);
				if (sec > lo + margin && sec < hi - margin)
					mid = sec;
			}
			const double tMid = BivariateSameSignTailRhoHalf(mid);
			const double fMid = std::log(std::fmax(tMid, 1e-300)) - logTarget;
			if (std::fabs(fMid) <= 1e-12)
				return mid;
			if (fMid > 0.0)
			{
				lo = mid;
				fLo = fMid;
			}
			else
			{
				hi = mid;
				fHi = fMid;
			}
		}
		return 0.5 * (lo + hi);
	}

	// Exact regularized upper incomplete gamma Q(dof/2, x/2) = P(chi^2(dof) > x) for positive integer dof.
	inline double Chi2SurvivalIntDof(int dof, double x)
	{
		if (dof <= 0 || x <= 0.0)
			return 1.0;
		const double halfX = 0.5 * x;
		if ((dof & 1) == 0)
		{
			// Even dof = 2m: Q(m, t) = exp(-t) * sum_{k=0}^{m-1} t^k / k!
			const int m = dof / 2;
			double term = 1.0;
			double sum = 1.0;
			for (int k = 1; k < m; ++k)
			{
				term *= halfX / static_cast<double>(k);
				sum += term;
			}
			return std::exp(-halfX) * sum;
		}
		// Odd dof = 2m + 1: Q(m + 1/2, t) = erfc(sqrt(t)) + exp(-t) * sqrt(t/pi) * sum_{k=0}^{m-1} t^k / (1/2)_{k+1}
		const int m = dof / 2;
		double sum = 0.0;
		if (m > 0)
		{
			double term = 2.0; // 1 / (1/2)
			sum = term;
			for (int k = 1; k < m; ++k)
			{
				term *= halfX / (static_cast<double>(k) + 0.5);
				sum += term;
			}
		}
		return std::erfc(std::sqrt(halfX)) + std::exp(-halfX) * std::sqrt(halfX / kPi) * sum;
	}

	// Exact chi^2(dof) PDF at x > 0 for positive integer dof.
	inline double Chi2PdfIntDof(int dof, double x)
	{
		if (dof <= 0 || !(x > 0.0))
			return 0.0;
		const double a = 0.5 * static_cast<double>(dof);
		const double logPdf = (a - 1.0) * std::log(x) - 0.5 * x - a * std::log(2.0) - std::lgamma(a);
		return std::exp(logPdf);
	}

	// Exact 99% critical value chi^2(dof, 0.99) (alpha = 0.01) for any integer dof >= 1.
	inline double Chi2Critical99(int dof)
	{
		if (dof <= 0)
			return 0.0;
		if (dof == 1)
			return 6.6348966010212145; // (Phi^-1(0.995))^2
		if (dof == 2)
			return kChi2Dof2_99;       // -2 * ln(0.01)
		// Wilson-Hilferty initial guess with z_0.99 = 2.3263478740408408, refined by Newton.
		constexpr double kZ99 = 2.3263478740408408;
		const double nu = static_cast<double>(dof);
		const double c = 1.0 - 2.0 / (9.0 * nu) + kZ99 * std::sqrt(2.0 / (9.0 * nu));
		double x = (c > 0.1) ? (nu * c * c * c) : (nu + 3.0 * std::sqrt(2.0 * nu));
		for (int iter = 0; iter < 12; ++iter)
		{
			const double s = Chi2SurvivalIntDof(dof, x);
			const double pdf = Chi2PdfIntDof(dof, x);
			if (!(pdf > 1e-300))
				break;
			const double dx = (s - 0.01) / pdf;
			x += dx;
			if (x < 1e-9)
				x = 1e-9;
			if (std::fabs(dx) <= 1e-11 * std::fmax(1.0, x))
				break;
		}
		return x;
	}

	// Exact Wald (1945) SPRT upper confirmation boundary A = ln((1 - beta) / alpha) and lower termination boundary B = ln(beta / (1 - alpha)).
	inline double WaldSprtConfirmBound(double alpha = kSprtFalseTrackAlpha, double beta = kSprtMissedTrackBeta)
	{
		const double a = (std::min)((std::max)(alpha, 1e-15), 0.25);
		const double b = (std::min)((std::max)(beta, 1e-15), 0.25);
		return std::log((1.0 - b) / a);
	}

	inline double WaldSprtTerminateBound(double alpha = kSprtFalseTrackAlpha, double beta = kSprtMissedTrackBeta)
	{
		const double a = (std::min)((std::max)(alpha, 1e-15), 0.25);
		const double b = (std::min)((std::max)(beta, 1e-15), 0.25);
		return std::log(b / (1.0 - a));
	}

	inline double WaldSprtRejectBound(double alpha = kSprtFalseTrackAlpha, double beta = kSprtMissedTrackBeta)
	{
		return WaldSprtTerminateBound(alpha, beta);
	}

	// Exact analytical Abel / semi-circular shutter-capsule dwell-profile truncation ratios at relative threshold tauRel = z_thr / z_peak in [0, 1):
	// For a disc of radius R integrated along a motion-blur streak, transverse dwell profile is proportional to sqrt(1 - u^2) for u = y / R.
	// Thresholding at tauRel clips support to |u| <= u_max = sqrt(1 - tauRel^2), attenuating transverse variance by 4 * J_2(u_max) / J_0(u_max)
	// and integrated flux by 4 * J_0(u_max) / pi, where J_0(u) = int_0^u sqrt(1 - s^2) ds and J_2(u) = int_0^u s^2 sqrt(1 - s^2) ds.
	inline void CapsuleTruncationMoments(double tauRel, double& outVarRatio, double& outFluxRatio)
	{
		if (!(tauRel > 0.0))
		{
			outVarRatio = 1.0;
			outFluxRatio = 1.0;
			return;
		}
		const double t = (std::min)(tauRel, 0.92);
		const double u2 = (std::max)(0.0, 1.0 - t * t);
		const double u = std::sqrt(u2);
		const double root = std::sqrt((std::max)(0.0, 1.0 - u2)); // = t
		const double as = std::asin((std::min)(1.0, u));
		const double j0 = 0.5 * (u * root + as);
		const double j2 = 0.125 * (as - u * root * (1.0 - 2.0 * u2));
		outVarRatio = (j0 > 1e-9) ? (std::min)(1.0, (std::max)(0.25, (4.0 * j2) / j0)) : 1.0;
		outFluxRatio = (std::min)(1.0, (std::max)(0.25, (4.0 * j0) / kPi));
	}

	// -------------------------------------------------------------------------
	// Core Enums & Bitmasks
	// -------------------------------------------------------------------------
	enum class TrajectoryType : uint8_t
	{
		Unknown = 0,
		LinearGlide = 1,
		Ballistic = 2,
		Impulse = 3,
		Clutter = 4
	};

	enum class ValidityState : uint8_t
	{
		Invalid = 0,
		Uncertain = 1,
		Coasting = 2,
		Valid = 3,
		// Audit H1: the t -> t+1 vector is an EXTRAPOLATION of the fitted model (no t+1 observation: causal / no look-ahead).
		// The position at t may be measured; the vector is not. No consumer accessor uses Predicted tracks for vectors, warps,
		// ROIs or deblur (they require == Valid); only the TD protection mask covers them (protecting costs only detail).
		Predicted = 4
	};

	enum class SchedulerMode : uint8_t
	{
		Off = 0,
		Dormant = 1,
		ActiveT1 = 2,
		ActiveT2 = 3,
		ShedBudget = 4
	};

	namespace AbstainReason
	{
		constexpr uint32_t None = 0u;
		constexpr uint32_t Disabled = 1u << 0;
		constexpr uint32_t OriginalPathway = 1u << 1;
		constexpr uint32_t NoUsableCamera = 1u << 2;
		constexpr uint32_t SceneDiscontinuity = 1u << 3;
		constexpr uint32_t ClutterOverflow = 1u << 4;
		constexpr uint32_t CausalNoLookAhead = 1u << 5;
		constexpr uint32_t BudgetShed = 1u << 6;
		constexpr uint32_t VectorsInvalid = 1u << 7;      // M1: U10 per-pair vectors-valid false (drop / drift correction / renderer reset)
		constexpr uint32_t UnknownPairDuration = 1u << 8; // M4: the measured pair duration is unknown: no rate is assumed
		constexpr uint32_t NoStageADiag = 1u << 9;        // L2: the target frame has no Stage A record (never borrowed from another frame)
		constexpr uint32_t StaleDetection = 1u << 10;     // L1: GPU cells belong to a different frame than the one pushed
		constexpr uint32_t RepeatFrame = 1u << 11;        // M1: frame t repeats t-1 (cadence repeat): nothing new to resolve
		constexpr uint32_t NoSharedNoise = 1u << 12;      // U1 shared unit: no shared grain / noise product (P10g) for this frame
	}

	namespace TrackFlags
	{
		constexpr uint32_t None = 0u;
		constexpr uint32_t kCentroidVector = 1u << 0;    // Tiny/textureless fallback from ZNCC to trajectory centroid
		constexpr uint32_t kImpulsePair = 1u << 1;       // Pair (t, t+1) brackets an Impulse vertex
		constexpr uint32_t kBlurStretched = 1u << 2;     // L_est > r_est (motion-blur elongated)
		constexpr uint32_t kDepthPerspective = 1u << 3;  // 2.5D apparent-radius perspective model selected
		constexpr uint32_t kCausalMode = 1u << 4;        // Tracked without future look-ahead
		constexpr uint32_t kChromaAssisted = 1u << 5;    // Chroma residual contributed to detection/association
		constexpr uint32_t kCrossingAmbiguity = 1u << 6; // Gate overlap < 2 sigma separation (forced Uncertain)
		constexpr uint32_t kSessionPriorMatch = 1u << 7; // Softly prioritized by session ball appearance prior
		constexpr uint32_t kIsoLumaChroma = 1u << 8;     // Isoluminant chroma-driven track (skips luma-only ZNCC)
		constexpr uint32_t kCameraFallback2Dof = 1u << 9;// Camera from the EVALUATION-ONLY 2-DOF stand-in (Config::evaluationCameraStandIn)
		constexpr uint32_t kOcclusionRelock = 1u << 10;  // 1-frame ballistic/WLS re-acquisition after P8 occlusion coast (M7-2)
		constexpr uint32_t kFastTwoFrameBirth = 1u << 11;// High-SNR streak-aligned / isolated 2-frame airborne birth (M7-3)
		constexpr uint32_t kLargeNearBall = 1u << 12;    // Near ball above kMaxMinorAxisFrac accepted via circularity + P2 NVOF support
		constexpr uint32_t kRecoveredFromP8Split = 1u << 13; // Recovered from P8 Object mask via NVOF velocity split / high-SNR border
		constexpr uint32_t kTemplateVerified = 1u << 14; // Stage B.5 masked template correlation supported association
		constexpr uint32_t kPolarityFlipSurvived = 1u << 15; // Confirmed track survived patterned-ball polarity flip
		constexpr uint32_t kSprtConfirmed = 1u << 16;    // Multi-frame Wald SPRT log-likelihood ratio reached confirmation bound A
		constexpr uint32_t kBounceRestitutionAssoc = 1u << 17; // Associated across sharp bounce via Newtonian passive restitution disc
	}

	// -------------------------------------------------------------------------
	// Compact 16x16 Support Mask & Swept Capsule Helpers
	// -------------------------------------------------------------------------
	struct Capsule
	{
		float x0 = 0.0f;
		float y0 = 0.0f;
		float x1 = 0.0f;
		float y1 = 0.0f;
		float radiusPx = 0.0f;
	};

	inline void MaskClear(uint64_t bits[4])
	{
		bits[0] = bits[1] = bits[2] = bits[3] = 0ull;
	}

	inline void MaskSetBit(uint64_t bits[4], int mx, int my)
	{
		if (mx < 0 || mx >= kMaskDim || my < 0 || my >= kMaskDim)
			return;
		const int idx = my * kMaskDim + mx;
		bits[idx >> 6] |= (1ull << (idx & 63));
	}

	inline bool MaskGetBit(const uint64_t bits[4], int mx, int my)
	{
		if (mx < 0 || mx >= kMaskDim || my < 0 || my >= kMaskDim)
			return false;
		const int idx = my * kMaskDim + mx;
		return (bits[idx >> 6] & (1ull << (idx & 63))) != 0ull;
	}

	inline bool MaskContainsPoint(const CameraModel::Rect& box, const uint64_t bits[4], bool hasMaskBits, float x, float y)
	{
		if (box.Empty() || !CameraModel::IsFiniteBits(x) || !CameraModel::IsFiniteBits(y))
			return false;
		if (!(x >= static_cast<float>(box.left) && x < static_cast<float>(box.right) &&
			y >= static_cast<float>(box.top) && y < static_cast<float>(box.bottom)))
			return false;
		if (!hasMaskBits)
			return true;
		const float fx = (x - static_cast<float>(box.left)) / static_cast<float>(box.Width());
		const float fy = (y - static_cast<float>(box.top)) / static_cast<float>(box.Height());
		const float fmx = std::fmin(std::fmax(std::floor(fx * static_cast<float>(kMaskDim)), 0.0f), static_cast<float>(kMaskDim - 1));
		const float fmy = std::fmin(std::fmax(std::floor(fy * static_cast<float>(kMaskDim)), 0.0f), static_cast<float>(kMaskDim - 1));
		const int mx = static_cast<int>(fmx);
		const int my = static_cast<int>(fmy);
		return MaskGetBit(bits, mx, my);
	}

	inline float DistanceSqToSegment(float px, float py, float x0, float y0, float x1, float y1)
	{
		const float vx = x1 - x0;
		const float vy = y1 - y0;
		const float wx = px - x0;
		const float wy = py - y0;
		const float len2 = vx * vx + vy * vy;
		float t = 0.0f;
		if (len2 > 1e-12f)
		{
			t = (wx * vx + wy * vy) / len2;
			if (t < 0.0f) t = 0.0f;
			else if (t > 1.0f) t = 1.0f;
		}
		const float dx = px - (x0 + t * vx);
		const float dy = py - (y0 + t * vy);
		return dx * dx + dy * dy;
	}

	inline bool CapsuleContains(const Capsule& cap, float x, float y, float extraRadiusPx = 0.0f)
	{
		const float r = cap.radiusPx + extraRadiusPx;
		if (!(r > 0.0f))
			return false;
		return DistanceSqToSegment(x, y, cap.x0, cap.y0, cap.x1, cap.y1) <= r * r;
	}

	// -------------------------------------------------------------------------
	// Self-Contained 3x3 Homography Helpers on CameraModel::Params
	// (Matches PixelResidualReference.cpp pattern: zero link dependency on GlobalModelGeometry.cpp)
	// -------------------------------------------------------------------------
	inline CameraModel::Params IdentityHomography()
	{
		CameraModel::Params p;
		p.type = CameraModel::ModelType::Homography;
		return p;
	}

	inline CameraModel::Params InvertHomography(const CameraModel::Params& p, bool* ok = nullptr)
	{
		const double* m = p.h;
		const double c00 = m[4] * m[8] - m[5] * m[7];
		const double c01 = m[5] * m[6] - m[3] * m[8];
		const double c02 = m[3] * m[7] - m[4] * m[6];
		const double det = m[0] * c00 + m[1] * c01 + m[2] * c02;
		double mag = 0.0;
		for (int i = 0; i < 9; ++i)
		{
			if (!CameraModel::IsFiniteBits(m[i]))
			{
				if (ok) *ok = false;
				return IdentityHomography();
			}
			mag = std::fmax(mag, std::fabs(m[i]));
		}
		if (!CameraModel::IsFiniteBits(det) || !(mag > 0.0) || std::fabs(det) <= 1e-12 * mag * mag * mag)
		{
			if (ok) *ok = false;
			return IdentityHomography();
		}
		const double id = 1.0 / det;
		CameraModel::Params r;
		r.type = p.type;
		r.h[0] = c00 * id;
		r.h[1] = (m[2] * m[7] - m[1] * m[8]) * id;
		r.h[2] = (m[1] * m[5] - m[2] * m[4]) * id;
		r.h[3] = c01 * id;
		r.h[4] = (m[0] * m[8] - m[2] * m[6]) * id;
		r.h[5] = (m[2] * m[3] - m[0] * m[5]) * id;
		r.h[6] = c02 * id;
		r.h[7] = (m[1] * m[6] - m[0] * m[7]) * id;
		r.h[8] = (m[0] * m[4] - m[1] * m[3]) * id;
		if (std::fabs(r.h[8]) > 1e-12)
		{
			const double s = 1.0 / r.h[8];
			for (int i = 0; i < 9; ++i)
				r.h[i] *= s;
		}
		for (int i = 0; i < 9; ++i)
		{
			if (!CameraModel::IsFiniteBits(r.h[i]))
			{
				if (ok) *ok = false;
				return IdentityHomography();
			}
		}
		if (ok) *ok = true;
		return r;
	}

	// Compose a o b (apply b first, then a).
	inline CameraModel::Params ComposeHomography(const CameraModel::Params& a, const CameraModel::Params& b, bool* ok = nullptr)
	{
		CameraModel::Params r;
		r.type = (static_cast<uint8_t>(a.type) >= static_cast<uint8_t>(b.type)) ? a.type : b.type;
		for (int row = 0; row < 3; ++row)
		{
			for (int col = 0; col < 3; ++col)
			{
				r.h[row * 3 + col] =
					a.h[row * 3 + 0] * b.h[0 * 3 + col] +
					a.h[row * 3 + 1] * b.h[1 * 3 + col] +
					a.h[row * 3 + 2] * b.h[2 * 3 + col];
			}
		}
		if (!CameraModel::IsFiniteBits(r.h[8]) || !(std::fabs(r.h[8]) > 1e-12))
		{
			if (ok) *ok = false;
			return IdentityHomography();
		}
		const double s = 1.0 / r.h[8];
		for (int i = 0; i < 9; ++i)
		{
			r.h[i] *= s;
			if (!CameraModel::IsFiniteBits(r.h[i]))
			{
				if (ok) *ok = false;
				return IdentityHomography();
			}
		}
		if (ok) *ok = true;
		return r;
	}

	// Scale-invariant guarded 3x3 homography application rejecting behind-horizon (w <= 0) and near-horizon projections.
	inline bool ApplyHomographyGuarded(
		const CameraModel::Params& p,
		double x, double y,
		double& outX, double& outY)
	{
		const double h8 = p.h[8];
		const double w = p.h[6] * x + p.h[7] * y + h8;
		if (!CameraModel::IsFiniteBits(w) || !CameraModel::IsFiniteBits(h8) ||
			!(std::fabs(h8) > 1e-12) || !((w * h8) > 1e-4 * (h8 * h8)))
		{
			outX = x;
			outY = y;
			return false;
		}
		const double iw = 1.0 / w;
		const double ux = (p.h[0] * x + p.h[1] * y + p.h[2]) * iw;
		const double uy = (p.h[3] * x + p.h[4] * y + p.h[5]) * iw;
		if (!CameraModel::IsFiniteBits(ux) || !CameraModel::IsFiniteBits(uy))
		{
			outX = x;
			outY = y;
			return false;
		}
		outX = ux;
		outY = uy;
		return true;
	}

	// Exact second-order projective kinematic pushforward under 3x3 homography p (picture-centred coordinates):
	// For y(t) = N(x(t)) / w(x(t)) with N(x) = A x + b and w(x) = c^T x + d:
	//   y'  = J_H(x) v,   J_H(x) = (A - y c^T) / w
	//   y'' = J_H(x) a - 2 * ((c^T v) / w) * y'
	// Eliminates O(10^3 px/s^2) perspective whip-pan acceleration bias at 5 FMA operations.
	inline bool HomographyPushforwardKinematics(
		const CameraModel::Params& p,
		double x, double y,
		double vx, double vy,
		double ax, double ay,
		double& outX, double& outY,
		double& outVx, double& outVy,
		double& outAx, double& outAy)
	{
		const double h8 = p.h[8];
		const double nx = p.h[0] * x + p.h[1] * y + p.h[2];
		const double ny = p.h[3] * x + p.h[4] * y + p.h[5];
		const double w = p.h[6] * x + p.h[7] * y + h8;
		if (!CameraModel::IsFiniteBits(w) || !CameraModel::IsFiniteBits(h8) ||
			!(std::fabs(h8) > 1e-12) || !((w * h8) > 1e-4 * (h8 * h8)))
		{
			outX = x; outY = y;
			outVx = vx; outVy = vy;
			outAx = ax; outAy = ay;
			return false;
		}
		const double iw = 1.0 / w;
		const double u = nx * iw;
		const double v = ny * iw;
		const double j0 = (p.h[0] - p.h[6] * u) * iw;
		const double j1 = (p.h[1] - p.h[7] * u) * iw;
		const double j2 = (p.h[3] - p.h[6] * v) * iw;
		const double j3 = (p.h[4] - p.h[7] * v) * iw;
		const double rvX = j0 * vx + j1 * vy;
		const double rvY = j2 * vx + j3 * vy;
		const double wDotOverW = (p.h[6] * vx + p.h[7] * vy) * iw;
		const double raX = (j0 * ax + j1 * ay) - 2.0 * wDotOverW * rvX;
		const double raY = (j2 * ax + j3 * ay) - 2.0 * wDotOverW * rvY;
		if (!CameraModel::IsFiniteBits(u) || !CameraModel::IsFiniteBits(v) ||
			!CameraModel::IsFiniteBits(rvX) || !CameraModel::IsFiniteBits(rvY) ||
			!CameraModel::IsFiniteBits(raX) || !CameraModel::IsFiniteBits(raY))
		{
			outX = x; outY = y;
			outVx = vx; outVy = vy;
			outAx = ax; outAy = ay;
			return false;
		}
		outX = u;
		outY = v;
		outVx = rvX;
		outVy = rvY;
		outAx = raX;
		outAy = raY;
		return true;
	}

	// -------------------------------------------------------------------------
	// Data Products: BlobCandidate, FastObjectTrack, Diagnostics, TrackSet
	// -------------------------------------------------------------------------
	struct BlobCandidate
	{
		float cx = 0.0f;               // Sub-pixel centroid X (source px, top-left origin)
		float cy = 0.0f;               // Sub-pixel centroid Y (source px, top-left origin)
		float areaHalfPx = 0.0f;       // Component area in half-luma px
		float radiusPx = 0.0f;         // Deconvolved minor-axis radius r_est = 2*sqrt(lambda_2) (source px)
		float streakLenPx = 0.0f;      // Deconvolved streak length L_est = sqrt(12*max(0, l1-l2)) (source px)
		float streakAngleRad = 0.0f;   // Principal axis orientation in [-pi/2, pi/2]
		float flux = 0.0f;             // Conserved signed luma contrast flux sum(R_signed)
		int8_t polarity = 0;           // +1 bright-on-dark, -1 dark-on-bright, 0 isoluminant/unknown
		float peakSnr = 0.0f;          // Peak |z| inside blob
		float intSnr = 0.0f;           // Integrated SNR (luma or chroma-combined)
		float lumaIntSnr = 0.0f;       // Luma-only integrated SNR (for polarity reliability check)
		float cbContrast = 0.0f;       // Mean signed 3-frame Cb residual inside blob
		float crContrast = 0.0f;       // Mean signed 3-frame Cr residual inside blob
		float chromaFlux = 0.0f;       // Conserved chroma contrast flux sqrt(sumCb^2 + sumCr^2)
		float chromaSigma = 0.0f;      // Local chroma noise RMS inside blob
		float meanBgLuma = 0.0f;       // Mean background luma around blob (polarity-crossing check)
		bool hasChroma = false;
		bool overlapsOverlay = false;  // Touched P8 Label::Overlay
		bool overlapsWater = false;    // Touched CE-WATER waterProb >= 0.5
		bool nearLargeObject = false;  // Within 2*r + blockSize of a large P8 Label::Object (player limb mask)
		bool nearObjectContact = false;// Adjacent to any P8 Label::Object block (includes thin racquets / sticks / bats for active strike check)
		float samplePitchPx = 1.0f;    // Working-plane sample spacing in source px (2.0 for P1, 4.0 for Q4; 1.0 for direct synthetic unit tests)
		float circularity = 1.0f;      // Derived compactness in [0, 1] (min(minor/major, areaFill); 1.0 for direct synthetic unit tests)
		float nvofDispX = 0.0f;        // Sampled P7 NVOF total displacement (model + res) at blob centroid (source px)
		float nvofDispY = 0.0f;
		float nvofResSpeedPx = 0.0f;   // Sampled P7 camera-relative NVOF speed |res| at blob (source px)
		bool hasNvofVector = false;    // True when shared P7 block vectors covered this blob
		bool largeNearBallGated = false;   // Accepted above kMaxMinorAxisFrac via circularity + P2 NVOF support
		bool recoveredFromP8Split = false; // Recovered from P8 Object mask via NVOF velocity split or high-SNR border
		CameraModel::Rect maskBox;     // Bounding box in source px (right/bottom exclusive)
		uint64_t maskBits[4] = { 0ull, 0ull, 0ull, 0ull };
		bool hasMaskBits = false;
	};

	// A motion-blurred fast ball is a streak, not a disc, but an elongated blob is only a motion-blur streak when its
	// elongation is explained by motion. Physics (no tuned constant):
	//  - streak length = shutter time x speed, and the shutter is open for at most one frame period, so the per-frame
	//    camera-relative displacement |d| >= streakLenPx;
	//  - the streak lies along d, within the ellipse's own axis uncertainty: a minor radius r over a major length L blurs
	//    the axis by atan2(2 r, L), so |cos(axis - angle(d))| >= cos(atan2(2 r, L)). The axis is undirected, hence |cos|.
	// An articulating limb bar (elongated, strong, but moving ACROSS its axis or slower than its length) fails both tests.
	// Radiometric flux conservation under shutter blur: peak pixel contrast attenuates as D / (D + L_s), while matched-filter
	// integrated SNR scales with conserved excess flux. A blurred streak with L_est >= 2 * r_est whose pixel peak exceeds kGrowSigma
	// and integrated SNR exceeds kIsolatedWakeSigma carries the radiometric energy of an unblurred >= 6-sigma ball.
	inline float EffectiveMotionBlurSnr(const BlobCandidate& b)
	{
		if (b.streakLenPx >= 2.0f * b.radiusPx && b.peakSnr >= static_cast<float>(kGrowSigma))
			return (std::max)(b.peakSnr, b.intSnr);
		return b.peakSnr;
	}

	inline bool StreakIsMotionBlur(const BlobCandidate& b, double dispX, double dispY)
	{
		if (!(b.streakLenPx > b.radiusPx) || !(EffectiveMotionBlurSnr(b) >= static_cast<float>(kIsolatedWakeSigma)))
			return false;
		const double speed = std::hypot(dispX, dispY);
		if (!(speed >= static_cast<double>(b.streakLenPx)))
			return false;
		const double tol = std::atan2(2.0 * static_cast<double>(b.radiusPx), static_cast<double>(b.streakLenPx));
		const double axis = static_cast<double>(b.streakAngleRad);
		return std::fabs(std::cos(axis - std::atan2(dispY, dispX))) >= std::cos(tol);
	}

	// Single-frame form: the motion is the blob's sampled NVOF camera-relative speed. The stored residual |res| has no direction,
	// so only the speed condition (speed >= streak length) can be tested here, not the angle. Without an NVOF vector there is
	// no motion evidence, so the streak is NOT a ball candidate (it falls to the moderately-blurred storm-count rule).
	inline bool StreakIsMotionBlur(const BlobCandidate& b)
	{
		return b.hasNvofVector && b.streakLenPx > b.radiusPx &&
			EffectiveMotionBlurSnr(b) >= static_cast<float>(kIsolatedWakeSigma) &&
			b.nvofResSpeedPx >= b.streakLenPx;
	}

	// Ball-like = compact (circularity) OR a motion-blur streak (single-frame: NVOF speed; two-frame: track displacement).
	inline bool IsBallLike(const BlobCandidate& b)
	{
		return b.circularity >= static_cast<float>(kLargeBallMinCircularity) || StreakIsMotionBlur(b);
	}

	inline bool IsBallLike(const BlobCandidate& b, double dispX, double dispY)
	{
		return b.circularity >= static_cast<float>(kLargeBallMinCircularity) || StreakIsMotionBlur(b, dispX, dispY);
	}

	struct FastObjectTrack
	{
		uint32_t id = 0;
		TrajectoryType type = TrajectoryType::Unknown;
		ValidityState state = ValidityState::Invalid;

		float cx = 0.0f;               // Position at frame t (source px)
		float cy = 0.0f;
		float vx = 0.0f;               // Exact frame t -> t+1 displacement (source px)
		float vy = 0.0f;
		float velXPerSec = 0.0f;       // Instantaneous velocity at frame t (source px/s)
		float velYPerSec = 0.0f;
		float ax = 0.0f;               // Physical acceleration (source px/s^2)
		float ay = 0.0f;
		float pairSeconds = 0.0f;      // Inter-frame duration dt for pair (t, t+1)

		bool hasImpulse = false;
		float impulseTau = 0.0f;       // Normalized phase in (0, 1) within pair [t, t+1]
		float impulseX = 0.0f;         // Bounce/strike vertex X (source px)
		float impulseY = 0.0f;         // Bounce/strike vertex Y (source px)

		float radiusPx = 0.0f;         // Current apparent radius r_est (source px)
		float radiusRate = 0.0f;       // dr/dt (source px/s) from 2.5D perspective fit
		float streakLenPx = 0.0f;      // Deconvolved motion-blur length L_est at frame t (source px)
		float streakAngleRad = 0.0f;   // Principal blur axis orientation at frame t (rad)
		float nextStreakLenPx = 0.0f;  // Endpoint t+1 (or post-impulse leg) shutter-blur length (source px)
		float nextStreakAngleRad = 0.0f; // Endpoint t+1 (or post-impulse leg) shutter-blur orientation (rad)
		bool hasNextStreak = false;    // True when endpoint t+1 / post-impulse streak differs or was observed
		float shutterEst = 0.0f;       // Online shutter fraction estimate tau_s in [0, 1]
		float blurAlignFactor = 1.0f;  // Motion-blur tangent alignment factor g_blur in (0, 1]
		float confidence = 0.0f;       // Derived confidence in [0, 1]
		float nis = 0.0f;              // Latest Normalized Innovation Squared (diagnostic)
		float bicMargin = 0.0f;        // Runner-up BIC minus winning BIC (diagnostic)
		uint32_t ageFrames = 0;        // Observed detections in window
		uint32_t coastFrames = 0;      // Consecutive coasted frames
		uint32_t flags = TrackFlags::None;

		// Audit H1 / vp-low-latency-vectors: the MEASURED backward displacement t-1 -> t (source px, raw image coordinates) when
		// the track was detected in both frames. A measurement, valid in causal mode too (unlike vx/vy there).
		float backVx = 0.0f;
		float backVy = 0.0f;
		bool hasBackVector = false;
		bool positionMeasured = false; // True when frame t itself had the detection (false while Coasting)
		float posSigmaPx = 0.0f;       // 1-sigma position uncertainty at t (source px): measurement + camera, or coast extrapolation (M2)

		CameraModel::Rect maskBox;
		uint64_t maskBits[4] = { 0ull, 0ull, 0ull, 0ull };
		bool hasMaskBits = false;
		Capsule disocclusionCapsule;
	};

	struct Diagnostics
	{
		uint32_t activeCells = 0;
		uint32_t blobCount = 0;
		uint32_t droppedBlobs = 0;
		uint32_t validTracks = 0;
		uint32_t uncertainTracks = 0;
		uint32_t coastingTracks = 0;
		uint32_t predictedTracks = 0;    // H1: causal tracks whose vector is an extrapolation (not used by vector consumers)
		uint32_t tracksDroppedCap = 0;   // tracks beyond Config::maxTracks this frame (visible, never silent)
		uint32_t birthsRefusedCap = 0;   // new tracks refused at the live-track cap in the latest frame
		uint32_t clutterRejected = 0;
		uint32_t ballisticTracks = 0;
		uint32_t linearGlideTracks = 0;
		uint32_t impulseTracks = 0;
		uint32_t hotspotSuppressedBlobs = 0;
		uint32_t centroidFallbackTracks = 0;
		uint32_t clutterOverflowCount = 0;
		uint32_t stormSuppressed = 0;    // FC #10: cumulative storm vetoes (wake, hold, ball-birth promotion); visible, never silent
		uint32_t quietFrames = 0;
		bool clutterOverflow = false;
		bool causalMode = false;
		bool chromaUsed = false;
		bool scanSkippedDormant = false;
		bool usedCameraFallback = false;   // The EVALUATION-ONLY camera stand-in filled a pair the shared camera called unusable
		bool sharedCameraUnusable = false; // H2: the shared camera product (P7) said "unusable" for a pair of this frame
		bool usedNoiseStandIn = false;     // Review MEDIUM-2: the EVALUATION-ONLY MAD noise floor (not the shared P10g grain) set this frame's noise
		uint32_t detectionLagFrames = 0;   // L1: frames between the newest GPU submit and the frame these detections belong to
		float noiseSigmaEst = 0.0f;
		uint32_t activeTileCount = 0;      // M9: 64x64 active tiles dispatched on GPU
		uint32_t activeTileCap = 0;        // M9: configured active tile cap
		uint32_t tilesDroppedCap = 0;      // M9: scout tiles dropped when activeTileCap saturated (locked balls prioritized first)
		bool activeTilesCapped = false;    // M9: visible saturation flag (Rule 4)
		bool tileOnlyActiveUsed = false;   // M9: true when Active ran compact tile-only dispatch instead of full-frame
		bool dormantP7ScoutUsed = false;   // M9: true when Dormant ran 0 ms P7 outlier-cluster scout
		bool dormantQ4Heartbeat = false;   // M9: true when Dormant ran Q4 luma heartbeat scan
		uint32_t epipolarParallaxRejected = 0; // M9: tracks rejected as camera-pan epipolar depth parallax
		uint32_t p8SplitRecoveries = 0;    // M9: blobs recovered from P8 Object mask via NVOF split / high-SNR border
		uint32_t largeBallNvofAccepted = 0;// M9: near balls (> kMaxMinorAxisFrac) accepted via circularity + P2 NVOF support
		uint32_t templateRejectedAssociations = 0; // M9: Stage B.5 masked template mismatches penalized/rejected
		uint32_t asyncQueueDrops = 0;      // M9: Stage B async worker queue drops (Rule 4 visible counter)
		uint32_t subQuadTriggeredCells = 0;        // Det-M1: 4x4 cells triggered by Bonferroni 2x2 sub-quad matched filter
		uint32_t dirStreakTriggeredCells = 0;      // Wave-2: 4x4 cells triggered by Bonferroni 4-sample directional line chord filter
		uint32_t lensCorroboratedAssociations = 0; // Det-M1: Stage B associations aided by corroborated lens/bg-shift tolerance
		uint32_t corroboratedTwoFrameBirths = 0;   // Det-M1: Stage B 2-frame sharp-ball births via NVOF + template corroboration
		uint32_t polarityFlipStitches = 0;         // Det-M1: Stage B impulse stitches surviving confirmed polarity flip / occlusion gap
		uint32_t periodicLatticeRejected = 0;      // Wave-2: co-moving collinear LED ad-board / periodic lattice tracks rejected
		uint32_t bounceRestitutionAssociations = 0;// Wave-2: sharp bounces kept continuous via Newtonian passive restitution disc
		uint32_t sprtOccludedCoasts = 0;           // Wave-2: Wald SPRT occlusion-protected coasting steps (P8 / net-ridge structure)

		std::string StatusLine() const
		{
			char buf[96];
			std::snprintf(buf, sizeof(buf), "fast_objects: %u blobs, %u valid tracks", blobCount, validTracks);
			std::string s(buf);
			if (stormSuppressed > 0u)
			{
				char storm[64];
				std::snprintf(storm, sizeof(storm), ", storm: %u vetoes", stormSuppressed);
				s += storm;
			}
			return s;
		}
	};

	struct FastObjectTrackSet
	{
		FastObjectTrack tracks[kMaxTracksHardCap];
		uint32_t count = 0;
		uint64_t frameIndex = 0;   // The frame these tracks are resolved at (ProcessFrame resolves one frame behind: L5)
		bool hasFrame = false;
		SchedulerMode mode = SchedulerMode::Off;
		uint32_t abstainReason = AbstainReason::Disabled;
		Diagnostics diag;

		void Clear(SchedulerMode newMode, uint32_t reason)
		{
			count = 0;
			frameIndex = 0;
			hasFrame = false;
			mode = newMode;
			abstainReason = reason;
			diag = Diagnostics{};
		}

		// Human-readable status line for Ctrl+I / Ctrl+Alt+D / diagnostics (Rule 4).
		std::string FormatStatus() const
		{
			if ((abstainReason & AbstainReason::OriginalPathway) != 0u)
				return "fast_objects: off (original pathway)";
			if ((abstainReason & AbstainReason::Disabled) != 0u)
				return "fast_objects: off";
			if ((abstainReason & AbstainReason::BudgetShed) != 0u || mode == SchedulerMode::ShedBudget)
				return "fast_objects: off (budget)";
			if ((abstainReason & AbstainReason::ClutterOverflow) != 0u || diag.clutterOverflow)
			{
				char buf[96];
				std::snprintf(buf, sizeof(buf), "fast_objects: clutter overflow (%u cells)", diag.activeCells);
				return std::string(buf);
			}
			if ((abstainReason & AbstainReason::SceneDiscontinuity) != 0u)
				return "fast_objects: paused (scene cut/flash)";
			if ((abstainReason & AbstainReason::NoUsableCamera) != 0u)
				return "fast_objects: paused (shared camera unusable for this pair)";
			if ((abstainReason & AbstainReason::VectorsInvalid) != 0u)
				return "fast_objects: paused (vectors invalid: drop / drift correction / reset)";
			if ((abstainReason & AbstainReason::UnknownPairDuration) != 0u)
				return "fast_objects: paused (frame duration unknown)";
			if ((abstainReason & AbstainReason::NoStageADiag) != 0u)
				return "fast_objects: paused (no detection record for this frame)";
			if ((abstainReason & AbstainReason::StaleDetection) != 0u)
				return "fast_objects: paused (detections belong to another frame)";
			if ((abstainReason & AbstainReason::NoSharedNoise) != 0u)
				return "fast_objects: paused (no shared grain / noise product)";
			if ((abstainReason & AbstainReason::RepeatFrame) != 0u)
				return "fast_objects: repeat frame (nothing new)";
			if (mode == SchedulerMode::Off)
				return "fast_objects: off";
			if (mode == SchedulerMode::Dormant)
			{
				char buf[96];
				std::snprintf(buf, sizeof(buf), "fast_objects: dormant (quiet %uf%s)",
					diag.quietFrames, diag.causalMode ? ", causal" : "");
				std::string d(buf);
				if (diag.stormSuppressed > 0u)
				{
					char storm[64];
					std::snprintf(storm, sizeof(storm), ", storm: %u vetoes", diag.stormSuppressed);
					d += storm;
				}
				return d;
			}
			const char* tier = (mode == SchedulerMode::ActiveT2) ? "T2" : "T1";
			char buf[320];
			std::snprintf(buf, sizeof(buf),
				"fast_objects: %u tracks (%u valid, %u predicted, %u ballistic / %u glide / %u impulse), tier %s%s%s",
				count, diag.validTracks, diag.predictedTracks, diag.ballisticTracks, diag.linearGlideTracks, diag.impulseTracks,
				tier, diag.causalMode ? ", causal mode (no look-ahead: vectors predicted, not used)" : "",
				diag.usedCameraFallback ? ", EVALUATION camera stand-in (not production)" : "");
			std::string s(buf);
			if (diag.usedNoiseStandIn)
				s += ", EVALUATION noise stand-in (not production)";
			if (diag.tracksDroppedCap > 0u || diag.birthsRefusedCap > 0u)
			{
				char cap[96];
				std::snprintf(cap, sizeof(cap), ", track cap: %u dropped, %u births refused", diag.tracksDroppedCap, diag.birthsRefusedCap);
				s += cap;
			}
			if (diag.activeTilesCapped || diag.tilesDroppedCap > 0u)
			{
				char tcap[96];
				std::snprintf(tcap, sizeof(tcap), ", active tile cap (%u/%u tiles, %u dropped)",
					diag.activeTileCount, diag.activeTileCap, diag.tilesDroppedCap);
				s += tcap;
			}
			if (diag.stormSuppressed > 0u)
			{
				char storm[64];
				std::snprintf(storm, sizeof(storm), ", storm: %u vetoes", diag.stormSuppressed);
				s += storm;
			}
			if (diag.periodicLatticeRejected > 0u)
			{
				char lat[64];
				std::snprintf(lat, sizeof(lat), ", lattice rejected: %u", diag.periodicLatticeRejected);
				s += lat;
			}
			if (diag.bounceRestitutionAssociations > 0u)
			{
				char bnc[64];
				std::snprintf(bnc, sizeof(bnc), ", bounce assoc: %u", diag.bounceRestitutionAssociations);
				s += bnc;
			}
			if (diag.sprtOccludedCoasts > 0u)
			{
				char sprt[64];
				std::snprintf(sprt, sizeof(sprt), ", sprt coasts: %u", diag.sprtOccludedCoasts);
				s += sprt;
			}
			if (diag.polarityFlipStitches > 0u)
			{
				char pol[64];
				std::snprintf(pol, sizeof(pol), ", polarity stitches: %u", diag.polarityFlipStitches);
				s += pol;
			}
			return s;
		}
	};

	// -------------------------------------------------------------------------
	// Configuration (strictly default OFF; all defaults derived from physics)
	// -------------------------------------------------------------------------
	struct Config
	{
		bool enabled = false;                                      // STRICTLY DEFAULT OFF
		bool originalPathway = false;                              // Original == Bill invariant
		bool enableChromaResidual = true;                          // Half-res Cb/Cr 3-DOF chi^2 residual
		bool enableDormantScheduler = true;                        // Idle cadence drop after N_idle frames
		bool enableHotspotAutoMask = true;                         // 64x36 spatial clutter-hotspot auto-mask
		bool enableSessionPrior = true;                            // Soft session ball appearance prior
		bool enablePerspectiveDepth = true;                        // 2.5D apparent-radius perspective check
		bool enableMaskedRefine = true;                            // Stage B.5 masked pyramid ZNCC
		bool enableAreaScaledClutterCap = true;                    // Scale overflow cap to 2% active cells in [256, 2048]
		bool enableSteadyMadReuse = false;                         // Reuse GPU MAD on steady non-cut frames (refreshed every kWindowAheadMax frames)
		bool enableDirectionalStreakFilter = true;                 // Wave-2 Stage A 4-sample directional chord filter (CPU + GPU parity)
		// TEST / EVALUATION REFERENCE ONLY (owner ruling 2026-11-28, audit H2). A private 2-DOF global-translation camera search that
		// fills pairs the shared camera (P7) called unusable. It breaks the one-motion-source rule, so it is OFF by default and stays
		// off in production; it exists so the truth-set evaluation has a camera while the shared camera is not yet accepted. Every
		// pair it fills is visible (diag.usedCameraFallback, TrackFlags::kCameraFallback2Dof, FormatStatus "EVALUATION camera
		// stand-in"). Cost: 2-3 ms CPU per active frame (Gemini M8 eval), only while enabled.
		bool evaluationCameraStandIn = false;
		// TEST / EVALUATION REFERENCE ONLY (shared-unit rule U1, check_shared_units; same pattern as the camera stand-in). Stage A's
		// own MAD noise floor over camera-block temporal differences is a private copy of the shared grain estimate (P10g,
		// repair/grain_split). Production takes the noise from the shared product (ResidualInput::grainVarMap, or a shared scalar
		// in uniformGrainSigma); without it the frame abstains visibly (AbstainReason::NoSharedNoise). The MAD floor runs only
		// with this switch, e.g. in the truth-set harness, which has no P10g producer.
		bool evaluationNoiseStandIn = false;
		bool enableFastTwoFrameBirth = true;                       // High-SNR streak-aligned / isolated 2-frame airborne birth promotion (M7-3)
		bool enableTileOnlyActiveGpu = true;                       // M9: dispatch compact 64x64 tiles around locked tracks + scouts in Active
		bool enableDormantP7Scout = true;                          // M9: walk P7 block outliers every dormant frame + Q4 luma heartbeat
		bool enableLargeBallNvofGate = true;                       // M9: allow 2*kMaxMinorAxisFrac near balls when circularity + NVOF support pass
		bool enableP8NvofSplit = true;                             // M9: split P8 Object mask by NVOF discontinuity / high-SNR border erosion
		bool enableEpipolarParallaxFilter = true;                  // M9: reject camera-pan depth parallax drifting slowly along -v_cam
		bool enableAssociationTemplateCheck = true;                // M9: integrate Stage B.5 masked template continuity into Stage B association
		bool enableConfirmedPolarityRelax = true;                  // M9: relax hard polarity veto on already-confirmed tracks (spinning panels)

		uint32_t maxTracks = kMaxTracksDefault;                    // Clamped to [1, kMaxTracksHardCap]
		uint32_t maxActiveCells = kMaxActiveCells;                 // Base clutter overflow floor (256); explicit override disables area scaling
		uint32_t activeTileCap = kDefaultActiveTileCap;            // M9: max 64x64 active tiles per frame (clamped [1, kMaxActiveTilesHardCap])
		// FC #10: key fast_object_storm_ceiling (VP-V Config); clamped [1, kMaxBlobs]; default = the old literal 4
		uint32_t stormCeiling = kDefaultStormCeiling;
		uint32_t dormantIdleFrames = 0;                            // 0 = derive from dormantIdleSec and the measured dt (M4); > 0 = override
		double dormantIdleSec = kDormantIdleSec;                   // 0.1 s quiet before Dormant
		uint32_t dormantHeartbeatFrames = 0;                       // M9: 0 = derive from dormantHeartbeatSec & dt (clamped [2, 6]); > 0 = override
		double dormantHeartbeatSec = kDormantHeartbeatSec;         // M9: 0.08 s Q4 luma heartbeat cadence in Dormant (4-5 f at 60p)
		// L3: the idle Dormant scan runs on EVERY frame so a serve / shot is seen on its first frame. Alternate-frame skipping
		// happens only when the OverloadArbiter forces Dormant (SetBudgetTier(Dormant)) or when this is set.
		bool dormantSkipAlternateFrames = false;

		double seedSigma = kSeedSigma;                             // 4.0 sigma
		double growSigma = kGrowSigma;                             // 3.0 sigma
		double lumaFullScale = 1.0;                                // 1.0 for normalized [0,1], 255.0 for 8-bit float
		int lumaBitDepth = 10;                                     // Bit depth for quantization step delta_code
		double quantizationStepOverride = 0.0;                     // > 0 overrides derived delta_code

		double minBlobAreaHalfPx = kMinBlobAreaHalfPx;             // 4 half-res px (2x2 Nyquist)
		double maxMinorAxisFrac = kMaxMinorAxisFrac;               // 0.03 * H_pic
		double maxSpeedWidthFracPerSec = kMaxSpeedWidthFracPerSec; // 2.0 * W_pic px/s
		double coastMaxSec = kCoastMaxSec;                         // 0.200 s
		double hotspotDecaySec = kHotspotDecaySec;                 // 2.0 s
		float minConfidence = kDefaultMinConfidence;               // 0.25

		double QuantizationSigma() const
		{
			double delta = quantizationStepOverride;
			if (!(delta > 0.0))
			{
				const int bits = (lumaBitDepth >= 8 && lumaBitDepth <= 16) ? lumaBitDepth : 10;
				const double levels = static_cast<double>((1u << bits) - 1u);
				delta = (lumaFullScale > 0.0 ? lumaFullScale : 1.0) / levels;
			}
			return delta * kInvSqrt12;
		}
	};

	// FC #10: the effective storm ceiling, computed once for the tracker and the trajectory.
	inline uint32_t StormCeilingFor(const Config& cfg)
	{
		return std::min(std::max(cfg.stormCeiling, 1u), kMaxBlobs);   // VPV-FALLBACK none: config clamp; every storm veto is counted (diag.stormSuppressed)
	}

	// Exact count of 4x4 half-res cells spanning the active picture rectangle (shared CPU/GPU derivation).
	inline int ActivePictureCellCount(const CameraModel::Rect& pic, double scale)
	{
		if (pic.Empty() || !(scale > 0.0))
			return 0;
		const int picHalfW = std::max(1, static_cast<int>(std::ceil(static_cast<double>(pic.Width()) / scale)));
		const int picHalfH = std::max(1, static_cast<int>(std::ceil(static_cast<double>(pic.Height()) / scale)));
		const int picCellW = (picHalfW + kCellSizeHalfPx - 1) / kCellSizeHalfPx;
		const int picCellH = (picHalfH + kCellSizeHalfPx - 1) / kCellSizeHalfPx;
		return picCellW * picCellH;
	}

	// Active-picture area-derived clutter overflow cap (Rule 1 & Rule 2):
	//  * Default (cfg.maxActiveCells == kMaxActiveCells && enableAreaScaledClutterCap):
	//    clamp(ceil(activePicCells * 0.02), 256, 2048) -> 256 at <=540p, 288 at 720p, ~648 at 1080p, 2048 at 4K.
	//  * Explicit caller override (cfg.maxActiveCells != kMaxActiveCells): honored clamped to [1, kMaxActiveCellsCeiling].
	inline uint32_t EffectiveMaxActiveCells(const Config& cfg, int activePicCells)
	{
		const uint32_t baseCap = std::max<uint32_t>(1u, std::min<uint32_t>(cfg.maxActiveCells, kMaxActiveCellsCeiling));
		if (!cfg.enableAreaScaledClutterCap || cfg.maxActiveCells != kMaxActiveCells || activePicCells <= 0)
			return baseCap;
		const uint32_t areaCap = static_cast<uint32_t>(std::ceil(static_cast<double>(activePicCells) * kClutterOverflowAreaFrac));
		return std::min<uint32_t>(kMaxActiveCellsCeiling, std::max<uint32_t>(baseCap, areaCap));
	}

	// Exact variance reduction of kP1HalfLuma's 2x2 box average ((a+b+c+d)/4 of 4 independent full-res samples -> 0.25x variance).
	constexpr double kP1HalfLumaVarScale = 0.25;

	// Converts shared kP10gGrainLevel full-res variance N_b (codes^2) into Stage A normalized [0, 1]^2 working-plane variance.
	// At Stage A half-luma (sourceScale == 2.0), applies the exact 2x2 box-average variance factor 1 / sourceScale^2 = 0.25.
	inline double NormalizeP10gVarianceForStageA(double nbCodesSq, int sourceBits, double sourceScale = 2.0)
	{
		if (!std::isfinite(nbCodesSq) || !(nbCodesSq >= 0.0))
			return 0.0;
		const int clampedBits = (sourceBits >= 8 && sourceBits <= 16) ? sourceBits : 10;
		const double fullCode = static_cast<double>((1u << clampedBits) - 1u);
		const double boxVarScale = (std::isfinite(sourceScale) && sourceScale > 0.0)
			? (1.0 / (sourceScale * sourceScale))
			: kP1HalfLumaVarScale;
		const double v = nbCodesSq * (boxVarScale / (fullCode * fullCode));
		return (std::isfinite(v) && v >= 0.0) ? v : 0.0;
	}

	// Derives the active-picture P10g CPU block grid (gw, gh), block size B (16 at <= 2160p, 32 above 3840x2160),
	// and top-left crop lattice origin in full-res source pixels matching GrainLevelCpu.
	inline void DeriveP10gCpuGridForPicture(
		int srcW,
		int srcH,
		const CameraModel::Rect& picture,
		int& outGridW,
		int& outGridH,
		int& outBlockSrcPx,
		int& outOriginSrcX,
		int& outOriginSrcY)
	{
		outGridW = 0;
		outGridH = 0;
		outBlockSrcPx = 16;
		outOriginSrcX = 0;
		outOriginSrcY = 0;
		if (srcW <= 0 || srcH <= 0)
			return;
		int ax0 = 0, ay0 = 0, ax1 = srcW, ay1 = srcH;
		if (!picture.Empty())
		{
			ax0 = (std::max)(0, (std::min)(srcW - 1, picture.left));
			ay0 = (std::max)(0, (std::min)(srcH - 1, picture.top));
			ax1 = (std::max)(ax0 + 1, (std::min)(srcW, picture.right));
			ay1 = (std::max)(ay0 + 1, (std::min)(srcH, picture.bottom));
		}
		const int activeW = ax1 - ax0;
		const int activeH = ay1 - ay0;
		const int blockPx = (activeH > 2160 || activeW > 3840) ? 32 : 16;
		outBlockSrcPx = blockPx;
		outOriginSrcX = ax0;
		outOriginSrcY = ay0;
		outGridW = (activeW + blockPx - 1) / blockPx;
		outGridH = (activeH + blockPx - 1) / blockPx;
	}

	// Pyramid-scale-invariant minimum connected sample area (Rule 1: derived from 2x2 half-res Nyquist area = 16 src px^2).
	// At full-res (1x) or half-res P1 (2x), preserves cfg.minBlobAreaHalfPx (4.0 samples) identically.
	// At coarser pyramid levels (e.g. quarter-res Q4, 4x), scales by (2.0 / scale)^2 floored at 2 connected samples
	// so single-pixel impulse noise is always rejected while genuine r >= 3.2 src px sports balls stay detectable.
	inline double EffectiveMinBlobAreaSamples(const Config& cfg, double scale)
	{
		if (!(scale > 2.0))
			return cfg.minBlobAreaHalfPx;
		const double ratio = 2.0 / scale;
		return std::fmax(2.0, cfg.minBlobAreaHalfPx * ratio * ratio);
	}
}
