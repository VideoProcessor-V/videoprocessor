// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 — Stage TD-S2 (2026-11-23_TD-consolidated-plan.md s2.1 D10/D11 & s3.2):
//   1. (MOVED, FP3) The picture-only P15 / P15c frame-role detector now lives ONCE in
//      quality_pattern/FrameRoleDetector.h (QualityPattern::FrameRoleDetector); TD is a READER of the shared product
//      (TdV2FrameRoleInput.h) and keeps here only the pixel measures that can fill its evidence on the CPU, plus
//      using-declarations of the shared types so TD code keeps its names.
//   2. Visibly labelled P16 block-grid stand-in (TdV2CodingGridStandIn behind ICodingGridSource interface,
//      always engaging StandInKind::P16BlockGrid in StandInRegistry so stand-in usage is NEVER silent).
//
// Every constant is derived from signal/quantization geometry or existing VP-V contracts (Rule 1).
// Uses U24 RobustStats for quantiles/MAD and U25 RampMath for clamping.
// Declarations in TdV2FrameRole.h; implementations in TdV2FrameRole.cpp. C++14/17, no Windows headers.
#pragma once

#include <VP-V/core/Ramp.h>
#include <VP-V/core/RobustStats.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/FrameRoleDetector.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternRecord.h>
#include <VP-V/modules/repair/grain_split/shared/BandFromBase.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2BlendMath.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

namespace TdV2
{
	// The shared frame-role types and constants (one copy, owned by quality_pattern).
	using QualityPattern::AbstainReason;
	using QualityPattern::AbstainReasonToken;
	using QualityPattern::ForensicFrameSignals;
	using QualityPattern::ForensicGopCadenceLock;
	using QualityPattern::ForensicPeakV2Config;
	using QualityPattern::FrameRoleDecision;
	using QualityPattern::FrameRoleEvidence;
	using QualityPattern::GpuForensicSummaryHook;
	using QualityPattern::NormalizeInnovationCue;
	using QualityPattern::kBlockingRatioSigma;
	using QualityPattern::kFullFrameCopyFrac;
	using QualityPattern::kQ88Scale;
	using QualityPattern::kRoleNumFloor;

	// TD-side mapping of the plain TD Config onto the shared detector's forensic switches (was ForensicPeakV2Config::FromConfig).
	ForensicPeakV2Config ForensicPeakV2ConfigFromConfig(const Config& cfg);

	// Builds the detector evidence from the TD CPU coding-grid measure (was FrameRoleEvidence::FromCodingGrid).
	struct CodingGridSummary;
	FrameRoleEvidence EvidenceFromCodingGrid(
		uint64_t seqId,
		const CodingGridSummary& grid,
		bool cutFlag = false,
		bool fadeFlag = false,
		int bits = 10);

	// Exact-copy cell threshold: half an integer code step at the frame's source bit depth
	// (exact rounding limit of integer-quantized identical frames: |a - b| <= 0.5 * DepthScale).
	constexpr double kExactCopyHalfStep10Bit = 0.5;

	// Standard 8x8 transform block stride inside the canonical 16x16 P16 cell (QualityPattern::kBlockGridCellEdge).
	constexpr int kTransformSubCellPx = 8;

	// Exact squared coefficient of variation Var(|X|) / E[|X|]^2 = (pi / 2) - 1 of a half-normal random variable
	// (used to derive the 3-sigma sampling-noise margin for P16 8-px boundary-ratio period detection).
	constexpr double kHalfNormalCvSq = 0.5 * 3.14159265358979323846 - 1.0;

	// ---- Visible P16 Block-Grid Stand-In Interface (1-line swap when GPU kCodingEvidence grid lands) ----
	struct CodingGridCell
	{
		double stepDelta = 0.0;      // Estimated local quantization step from 8/16-px boundary discontinuities
		double boundaryRatio = 1.0;  // Boundary step / interior gradient ratio (> 1 indicates block edges)
		bool copyPrev1 = false;      // Cell identical to frame N-1 within rounding floor
		bool copyPrev2 = false;      // Cell identical to frame N-2 within rounding floor
	};

	struct CodingGridSummary
	{
		int cellsW = 0;
		int cellsH = 0;
		std::vector<CodingGridCell> cells;

		double stepMean = 0.0;
		double stepP90 = 0.0;
		double stepMax = 0.0;
		double exactCopyFracPrev1 = 0.0;
		double exactCopyFracPrev2 = 0.0;
		double pictureScore = 0.0;   // 0..1 frame quality proxy (1 = zero block-edge step)
		uint16_t detectedPeriodX = 0;
		uint16_t detectedPeriodY = 0;
		bool valid = false;
	};

	// Abstract 1-line swap interface for P16 block-grid evidence (plan s2.1 D11).
	struct ICodingGridSource
	{
		virtual ~ICodingGridSource() = default;
		virtual CodingGridSummary Measure(
			const double* curY,
			const double* prev1Y,
			const double* prev2Y,
			int w,
			int h,
			int sourceBits,
			StandInRegistry* standIns) const = 0;
	};

	// Visible CPU P16 block-grid stand-in: computes per-16x16 cell 8-px boundary discontinuities and
	// exact-copy flags against N-1 / N-2, always engaging StandInKind::P16BlockGrid in StandInRegistry.
	struct TdV2CodingGridStandIn : public ICodingGridSource
	{
		CodingGridSummary Measure(
			const double* curY,
			const double* prev1Y,
			const double* prev2Y,
			int w,
			int h,
			int sourceBits,
			StandInRegistry* standIns) const override;
	};

	// ---- TD-U1 (Owner D1(b)): Grid-Free Non-Block Picture-Only Coding-Step Estimator ----
	// Does NOT rely on x % 8 == 0 or y % 8 == 0 block boundaries (works on deblocked HEVC, AV1,
	// and rescaled 1080p->4K streams). Combines two derived quantization-physics cues:
	//   1) Flat-plateau staircase step-comb: plateau-to-plateau jump heights |I(p) - I(p-1)| or |I(p+1) - I(p-1)|
	//      bracketed by flat neighbors within half-LSB rounding resolution (0.5 * DepthScale).
	//   2) Scale-invariant fine-band dead-zone deficit: compares fine-band variance E_H = Var(I - G_fine(I))
	//      against the analytical 1/f step-edge reference E_M * (E_H_ref / E_M_ref) derived strictly from
	//      U2 BandFromBase sigmas (kSigmaFine, kSigmaBase), mapping missing fine variance through V0 = theta^2 / 3
	//      with theta = (1 - phi) * Delta -> Delta = sqrt(3 * missingVar / gains.fine) / (1 - phi).
	struct TdV2NonBlockStepEstimator : public ICodingGridSource
	{
		CodingGridSummary Measure(
			const double* curY,
			const double* prev1Y,
			const double* prev2Y,
			int w,
			int h,
			int sourceBits,
			StandInRegistry* standIns) const override;

		// Grid-free monotonic flat-plateau staircase estimator (UPG-HIGH-4):
		// - Excludes Overlay cells and high-contrast scene/subtitle edges (|jump| > PeakCode / 16).
		// - Excludes 1-LSB native bit-depth rounding (|jump| <= 1.5 * depthScale) and smooth gradients.
		// - Requires >= 2 same-sign consistent (max/min <= 2.0) plateau-to-plateau steps along the SAME row or column
		//   (eliminating single isolated graphic edges and 2-tone boxes).
		// - Removes the invalid E_H/E_M band-ratio assumption so clean upscaled 1080p->4K / soft content reports 0.
		CodingGridSummary MeasureWithOverlay(
			const double* curY,
			const double* prev1Y,
			const double* prev2Y,
			int w,
			int h,
			int sourceBits,
			const uint8_t* overlayCells,
			int cellPx,
			StandInRegistry* standIns) const;
	};

	// ---- TD-U1 (Plan Phase 1): Empirical Own-Error Prior A2e (U_j(class)) + Source-Seconds History Guard ----
	// Activity classes for A2e: 0 = flat, 1 = textured (separated strictly by 0-dB SNR vs 1-LSB quantization floor).
	constexpr int kA2eActivityClasses = 2;
	// Rolling history window in SOURCE SECONDS (never hardcoded frame counts, matching plan 99 s2.7 Frames(1 s)).
	constexpr double kA2eHistoryHorizonSec = 1.0;
	// Flash / missed-cut over-estimate cap ratio from Plan Phase 1 line 66 ("never more than 2x above").
	constexpr double kA2eOverEstimateCapFactor = 2.0;

	struct EmpiricalOwnErrorPrior
	{
		// U[band][activityClass]: robust median of grain-corrected c_IV over active cells
		// band: 0=L, 1=M, 2=H; activityClass: 0=flat, 1=textured.
		double U[3][kA2eActivityClasses] = {};
		uint32_t cellCount[3][kA2eActivityClasses] = {};
		bool valid = false;
		bool cappedByHistory = false;
		bool frozenOnDiscontinuity = false;
		bool heldFromHistory = false;

		double ForBandClass(int band, int activityClass) const
		{
			if (band < 0 || band >= 3 || activityClass < 0 || activityClass >= kA2eActivityClasses)
				return 0.0;
			const double v = U[band][activityClass];
			return (std::isfinite(v) && v > 0.0) ? v : 0.0;
		}

		double TotalForClass(int activityClass) const
		{
			return ForBandClass(0, activityClass) + ForBandClass(1, activityClass) + ForBandClass(2, activityClass);
		}
	};

	// Rolling time-domain (source seconds) history of recent same-role A2e priors so a single-frame flash,
	// strobe, or missed cut cannot inflate U_j and widen the output limit.
	class A2ePriorHistory
	{
	public:
		struct Entry
		{
			double timeSec = 0.0;
			QualityPattern::FrameRole role = QualityPattern::FrameRole::Unknown;
			uint32_t gopEpoch = 0;
			EmpiricalOwnErrorPrior prior;
		};

		void Reset();

		// Fix 2.2.1: Advance GOP epoch on K == 0 confirmed Peak frames so epoch isolation stays active
		// even when Peak frames return early without blending references.
		void AdvanceGopEpoch() { currentGopEpoch_ = (currentGopEpoch_ + 1u) & 0xFFFFu; }

		bool HasValidHistory() const { return !history_.empty() || (hasFrozenPrior_ && frozenPrior_.valid); }

		// Cap `candidate` by 2x rolling median of recent same-role frames within kA2eHistoryHorizonSec.
		// On cut/fade/resync/pulldown-repeat (`freezeDiscontinuity == true`), freezes history (does not push `candidate` and caps
		// against the last frozen prior if present). When `freezeClock == true` (3:2 pulldown repeat), elapsedSec_ does not advance.
		EmpiricalOwnErrorPrior ApplyCapAndRecord(
			const EmpiricalOwnErrorPrior& candidate,
			QualityPattern::FrameRole role,
			double sourceHz,
			bool freezeDiscontinuity,
			bool resetOnCut,
			bool freezeClock = false,
			bool isConfirmedPeak = false);

		size_t Size() const { return history_.size(); }

	private:
		std::deque<Entry> history_;
		double elapsedSec_ = 0.0;
		uint32_t currentGopEpoch_ = 0;
		bool hasFrozenPrior_ = false;
		EmpiricalOwnErrorPrior frozenPrior_;
	};

	// ---- TD-U1 (Plan Phase 1): Motion-Aligned Relative Sharpness Along Motion ----
	// For each adjacent pair (t, t-1 warped onto t), on cells with trusted motion, non-focus-flagged,
	// and texture above the 0-dB 1-LSB quantization noise floor:
	//   E_t        = max(0, E_M(t) + E_H(t) - retainedGrainVar * (gains.mid + gains.fine))
	//   E'_(t-1)   = max(0, E_M(warped t-1) + E_H(warped t-1) / max(beta_HP(vx,vy), eps) - prevGrainLeak)
	//   r_t        = median_trusted( ln(E_t / E'_(t-1)) )
	// Optional symmetric mode: if reverse pair (E'_t warped onto t-1 vs E_(t-1)) is also supplied,
	//   r_t = 0.5 * (median ln(E_t / E'_(t-1)) - median ln(E_(t-1) / E'_t)), cancelling warp attenuation identically.
	struct AlignedSharpnessSummary
	{
		double relativeSharpnessR = 0.0;    // r_t = median_trusted ln(E_t / E'_{t-1})
		double exactCopyFracPrev1 = 0.0;
		double exactCopyFracPrev2 = 0.0;
		size_t trustedCellCount = 0;
		size_t focusAbstainedCells = 0;
		bool valid = false;
	};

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
		double exactCopyFracPrev1 = 0.0,
		double exactCopyFracPrev2 = 0.0,
		const std::vector<double>* revPrevMidEnergy = nullptr,
		const std::vector<double>* revPrevFineEnergy = nullptr,
		const std::vector<double>* revCurWarpedMidEnergy = nullptr,
		const std::vector<double>* revCurWarpedFineEnergy = nullptr,
		StandInRegistry* standIns = nullptr,
		double hBandTopSigma = 0.0,
		bool bilinearWarp = false,
		const std::vector<double>* prevOwnDiffVarM = nullptr,
		const std::vector<double>* prevOwnDiffVarH = nullptr,
		const std::vector<double>* prevRetainedGrainVar = nullptr,
		const std::vector<uint16_t>* cellValidCounts = nullptr);

	// =========================================================================
	// Pass 3B — Forensic Blind Keyframe / Peak Detector (TD-GOP-PEAK-V2)
	// Pure physics/quantization math, zero bitstream side data, zero neural net.
	// Every signal is bit-depth scale-invariant (10-bit == 12-bit via DepthScale)
	// and independently toggleable (strictly default OFF at enableForensicGopPeakV2).
	// =========================================================================

	// Signal 1: SKIP-block / temporal grain-freeze fraction.
	// Physics derivation (Rule 1):
	//   For two frames with independent photochemical grain of variance sigma_g^2 (from P10g),
	//   Var(g_t - g_{t-1}) = 2 * sigma_g^2. On a SKIP/MERGE block where the encoder froze the
	//   residual to zero, temporal diff variance collapses below the exact -3 dB half-power
	//   point: Var_cell(Y_t - warp(Y_{t-1})) <= sigma_g^2 = 0.5 * (2 * sigma_g^2).
	//   Only evaluates active cells where sigma_g^2 > baseQuantVar (grain exceeds 1-LSB noise).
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
		const ActiveRect* activeRect = nullptr,
		const uint8_t* trustedCellMask = nullptr,
		int grainCellPx = 0,
		size_t cellGrainVarCount = 0,
		StandInRegistry* standIns = nullptr);

	// Exact orthonormal 1D 8-point DCT-II even/odd butterfly (Pillar-2 Speedup #1: algebraic identity to
	// orthonormal DCT-II matrix to < 1e-14 with ~4x fewer multiplications and zero table lookups).
	void FastOrthonormalDct8_1D(const double in[8], double out[8]);

	// Signal 2: Grain-free 8x8 orthonormal DCT-II AC transform sparsity (pi_0).
	// Physics derivation (Rule 1):
	//   Orthonormal 8x8 DCT-II preserves variance (Parseval): 1-LSB rounding noise contributes
	//   63 * baseQuantVar across the 63 AC coefficients. On textured 8x8 blocks (acEnergy > 63 * baseQuantVar),
	//   an AC coefficient quantized to zero sits inside the exact half-LSB rounding dead-zone
	//   |c_uv| <= 0.5 * DepthScale(sourceBits). Immune to HEVC/AV1 in-loop deblocking and SAO/CDEF.
	bool MeasureCleanAcSparsityPi0(
		const double* curCleanY,
		int w,
		int h,
		int sourceBits,
		double& outSparsityPi0,
		size_t& outTexturedBlocks,
		const ActiveRect* activeRect = nullptr,
		double scalarGrainVar = 0.0);

	// Signal 3: Motion-compensated grain-free innovation reset spike + bidirectional prediction asymmetry.
	// Physics derivation (Rule 1):
	//   - Innovation reset: per-cell RMS |X_clean(t) - warp(X_clean(t-1))| normalized by quantSigma = DepthScale/sqrt(12).
	//   - Bidirectional asymmetry: RMS |X_clean(t) - 0.5*(warp(t-1)+warp(t+1))| / (0.5*(RMS_prev + RMS_next)).
	//     By the triangle inequality, an interpolated B-frame sitting between neighbors has ratio near 0,
	//     whereas a fresh I/Peak frame carrying detail absent from both neighbors has ratio near 1.0.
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
		const ActiveRect* activeRect = nullptr,
		const uint8_t* trustedCellMask = nullptr,
		double scalarGrainVar = 0.0);


	// Combines whichever Pass 3B forensic cues are enabled and valid via exact equal-weight (1/N) average into [0, 1].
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
		int cellPx = kCanonicalBlockPx,
		int sourceBits = 10,
		const ActiveRect* activeRect = nullptr,
		const uint8_t* trustedCellMask = nullptr,
		int grainCellPx = 0,
		size_t cellGrainVarCount = 0,
		StandInRegistry* standIns = nullptr,
		double innovationWindowMedian = 0.0);

	// Maintains running log-sharpness sum S_t = sum r_k with sliding-window median removed (Plan Phase 1)
	// and converts into FrameRoleEvidence for QualityPattern::FrameRoleDetector (preserving exact-copy & cut/fade handling).
	class AlignedSharpnessTracker
	{
	public:
		static constexpr size_t kMaxRunningWindow = 10;

		void Reset();

		double CurrentRunningSum() const { return runningSumS_; }

		FrameRoleEvidence PushPairAndBuildEvidence(
			uint64_t seq,
			const AlignedSharpnessSummary& summary,
			const EmpiricalOwnErrorPrior* a2ePrior,
			bool isCut,
			bool isFade,
			int sourceBits,
			uint16_t bonusPeriodX = 0,
			uint16_t bonusPeriodY = 0);

	private:
		double runningSumS_ = 0.0;
		std::deque<double> recentS_;
	};

}
