// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 — Stage TD-S3 (2026-11-23_TD-consolidated-plan.md s1.1-s1.6, s3.2):
// Full CPU Reference Fusion Engine with explicit 4-layer grain preservation:
//   - Dual-source grain-free fusion: prev peak + next peak + recurrent carry-forward in one w* = C^-1 c solve
//   - Shared bicubic resampling via VpComposed::SampleBicubic strictly inside ActiveRect (hard bar clamping,
//     edge-extended warp buffer with explicit out-of-bounds mask so zero-holes never ring across 18 px)
//   - Shared L/M/H decomposition via U2 VpUnit::BandFromBase (exact derived 2D transfer gains)
//   - Camera-relative fast-object motion gate (|v - v_cam| + 3x3 Karis max-velocity silhouette dilation +
//     Overlay / DynamicTexture zero-weight masks + zero cross-boundary weight bleed)
//   - Physics-derived frequency-split focus guard (analytical EdgeFocusRatio from BandFromBase sigmas;
//     protects focal-plane shifts on all bands; never self-vetoes W1 banded sky; Q4 optional L-band bokeh mode)
//   - Explicit 4-layer grain preservation (L1 separation, L2 A1 grain subtraction, L3 convex+cell bounds,
//     L4 TdGuardPort output guard modifying candOut ONLY — carryClean_ stays 100% grain-free)
//   - Populates U19 TdMapsView::Block per 16x16 cell
//
// Every constant is derived from signal physics or existing VP-V contracts (Rule 1).
// Every stand-in / fallback is visibly recorded in StandInRegistry and result counters (Rule 4).
// Declarations in TdV2ReferenceEngine.h; implementations in TdV2ReferenceEngine.cpp. C++14/17, no Windows headers.
#pragma once

#include <VP-V/core/Ramp.h>
#include <VP-V/modules/motion/estimation/composed/WarpSampler.h>
#include <VP-V/modules/repair/grain_split/shared/BandFromBase.h>
#include <VP-V/modules/repair/temporal_detail/shared/TdMapsView.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2BlendMath.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2FrameRole.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace TdV2
{
	// ---- Rule-1 Derived Motion & Focus Gate Physics ----

	// Quarter-pel sub-pixel tracking ceiling (P3r / CellTrust): object speed <= 0.25 px/frame receives full weight 1.0.
	constexpr double kStillObjectSpeedPx = 0.25;

	// Fine-band (H) fast-object cutoff: 1 * kSigmaFine (= 1.0 px/frame, half of kFastObjectCutoffPx) — shutter motion blur
	// & human perception shut fine detail H off earlier across [0.25, 1.0] px/frame while M/L ramp [0.25, 2.0] px/frame.
	constexpr double kFastFineCutoffPx = VpUnit::BandFromBase::kSigmaFine;

	// Fast-object motion cutoff: 2 * kSigmaFine (= 2.0 px/frame), where 1-frame object displacement spans the fine filter support.
	constexpr double kFastObjectCutoffPx = 2.0 * VpUnit::BandFromBase::kSigmaFine;

	// Strictly numerical denominator floor.
	constexpr double kEngineNumFloor = 1e-9;

	// Analytical 1D step-edge Fourier energy passing through difference-of-Gaussians G(a) - G(b):
	//   integral |exp(-0.5 a^2 w^2) - exp(-0.5 b^2 w^2)|^2 / w^2 dw  proportional to  2 * sqrt((a^2 + b^2) / 2) - a - b.
	inline double StepEdgeBandEnergy(double sigmaA, double sigmaB)
	{
		const double e = 2.0 * std::sqrt(0.5 * (sigmaA * sigmaA + sigmaB * sigmaB)) - sigmaA - sigmaB;
		return e > 0.0 ? e : 0.0;
	}

	// Analytical focus ratio F(sigmaPsf) = E2(sigmaPsf) / (E2(sigmaPsf) + E3(sigmaPsf)) of an ideal step edge
	// blurred by optical PSF sigmaPsf and measured through U2 BandFromBase's exact sigmas (1.0, 2.5, 6.0):
	//   - Sharp edge (sigmaPsf = 0.0):       F ~= 0.3078
	//   - Defocused (sigmaPsf = kSigmaBase): F ~= 0.1170
	//   - Focus-shift drop (sharp -> defocus): F(0) - F(kSigmaBase) ~= 0.1908
	inline double AnalyticalEdgeFocusRatio(double sigmaPsf)
	{
		const double a2 = std::hypot(VpUnit::BandFromBase::kSigmaFine, sigmaPsf);
		const double b2 = std::hypot(VpUnit::BandFromBase::kSigmaBase, sigmaPsf);
		const double b3 = std::hypot(VpUnit::BandFromBase::kSigmaLow,  sigmaPsf);
		const double e2 = StepEdgeBandEnergy(a2, b2);
		const double e3 = StepEdgeBandEnergy(b2, b3);
		const double tot = e2 + e3;
		return tot > kEngineNumFloor ? (e2 / tot) : 0.0;
	}

	// Exact closed-form sqrt(pi)-normalized 1D step-edge energy of intra-cell demeaned L = G(sigmaB) over [-W/2, W/2]:
	//   sqrt(pi) * integral_{-W/2}^{W/2} (0.5 * erf(x / (sqrt(2) * sigmaB)))^2 dx.
	// Matches StepEdgeBandEnergy's exact sqrt(pi) prefactor with zero free constants.
	inline double StepEdgeDemeanedLowEnergy(double sigmaB, int cellW)
	{
		const double b = (std::isfinite(sigmaB) && sigmaB > kEngineNumFloor) ? sigmaB : VpUnit::BandFromBase::kSigmaBase;
		const double w = static_cast<double>((std::max)(1, cellW));
		constexpr double kPi = 3.14159265358979323846;
		const double sqrtPi = std::sqrt(kPi);
		const double sqrt2 = std::sqrt(2.0);
		const double u0 = (0.5 * w) / (sqrt2 * b);
		const double erfU0 = std::erf(u0);
		const double intErf2 = 2.0 * u0 * erfU0 * erfU0
			+ (4.0 / sqrtPi) * std::exp(-u0 * u0) * erfU0
			- (2.0 * sqrt2 / sqrtPi) * std::erf(sqrt2 * u0);
		const double e = 0.25 * sqrt2 * sqrtPi * b * intErf2;
		return e > 0.0 ? e : 0.0;
	}

	inline double AnalyticalDemeanedLowFocusRatio(double sigmaPsf, int cellW)
	{
		const double a2 = std::hypot(VpUnit::BandFromBase::kSigmaFine, sigmaPsf);
		const double b2 = std::hypot(VpUnit::BandFromBase::kSigmaBase, sigmaPsf);
		const double e2 = StepEdgeBandEnergy(a2, b2);
		const double e3 = StepEdgeDemeanedLowEnergy(b2, cellW);
		const double tot = e2 + e3;
		return tot > kEngineNumFloor ? (e2 / tot) : 0.0;
	}

	// ---- Lightweight Deterministic Plane (compatible with VpComposed::SampleBicubic) ----
	struct TdV2Plane
	{
		int w = 0;
		int h = 0;
		std::vector<double> v;

		TdV2Plane() = default;
		TdV2Plane(int width, int height, double fill = 0.0)
			: w(width > 0 ? width : 0), h(height > 0 ? height : 0),
			  v((width > 0 && height > 0) ? (static_cast<size_t>(width) * static_cast<size_t>(height)) : 0u, fill)
		{
		}

		bool Empty() const { return w <= 0 || h <= 0 || v.size() != static_cast<size_t>(w) * static_cast<size_t>(h); }
		double& at(int x, int y) { return v[static_cast<size_t>(y) * w + x]; }
		double at(int x, int y) const { return v[static_cast<size_t>(y) * w + x]; }
	};

	// Sub-plane view over ActiveRect (defined in TdV2Config.h) so VpComposed::SampleBicubic enforces hard bar boundaries automatically
	// (all 16 bicubic taps must lie strictly inside [x0, x1) x [y0, y1)).
	struct ActiveSubPlaneView
	{
		const TdV2Plane* src = nullptr;
		int ox = 0, oy = 0;
		int w = 0, h = 0;

		double at(int x, int y) const { return src->at(ox + x, oy + y); }
	};

	struct WarpDiagnostics
	{
		size_t borderBilinearPixels = 0;
		size_t nonFinitePixels = 0;
	};

	// Warp `refClean` into current frame coordinates using shared VpComposed::SampleBicubic inside `active`.
	// ---- Motion Classification & Camera-Relative Fast-Object Motion Gate (plan s1.3) ----
	enum class RegionMotionClass : uint8_t
	{
		Still = 0,
		Camera = 1,
		Object = 2,
		Overlay = 3,
		DynamicTexture = 4
	};

	// Out-of-bounds landings keep `outValid = 0` (zero blend/moment weight) while filling `outWarped` with the
	// edge-clamped active-border sample (NEVER `0.0`), preventing 18-px Gaussian ringing near letterbox bars.
	// Any non-finite pixel in `refClean` is detected visibly, excluded (`outValid = 0`), and filled from `fallbackClean`
	// so `DecomposeActiveBands` never propagates NaN/Inf.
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
		StandInRegistry* standIns = nullptr,
		const std::vector<uint8_t>* cellValid = nullptr,
		const std::vector<RegionMotionClass>* cellCls = nullptr,
		const Homography3x3* cameraH = nullptr,
		std::vector<uint8_t>* outNonFiniteCells = nullptr,
		bool enableSmoothWarpVectors = true,
		bool useBilinearWarp = false,
		bool preserveSubBlockCamResidual = false);

	// ---- U2 VpUnit::BandFromBase Decomposition (L, M, H, D3 strictly inside ActiveRect) ----
	struct ThreeBandPlanes
	{
		TdV2Plane L;   // G(2.5) clean
		TdV2Plane M;   // G(1.0) clean - L
		TdV2Plane H;   // clean - G(1.0) clean
		TdV2Plane D3;  // L - G(6.0) clean (for focus E2/(E2+E3) stand-in)
	};

	// SC-05 CPU twin of the GPU compact RealTime (L, D3) split (TdV2Shaders.h kPass1HalfH / kPass1HalfV / kPass1Half2D +
	// td_sample_half_ld3): 2x2 area reduction clamped to the active rect, U2 HalfSigma(kSigmaBase) / HalfSigma(kSigmaLow)
	// separable taps with replicate edges inside the half-res active rect, D3_half = L_half - G_half(kSigmaLow), then bilinear
	// reconstruction at (p + 0.5) / 2 - 0.5 clamped to the half-res active rect. Writes L and D3 inside `ar` only.
	namespace RefDetail
	{
		void ComputeCompactHalfLow(const TdV2Plane& clean, const ActiveRect& ar, TdV2Plane& outL, TdV2Plane& outD3);
		inline bool UseCompactHalfLow(const Config& cfg) { return HalfResLowBandSplitActive(cfg); }
	}

	inline void HalfResLowBandSplit(const TdV2Plane& clean, const ActiveRect& ar, TdV2Plane& outL, TdV2Plane& outD3)
	{
		RefDetail::ComputeCompactHalfLow(clean, ar, outL, outD3);
	}

	// `halfResLowBandSplit` (SC-05, HalfResLowBandSplitActive): L and D3 from the half-res twin above, M = G(kSigmaFine) - L.
	// When `hBandTopSigma > 0` (< kSigmaFine), H = G(hBandTopSigma) - G(kSigmaFine) while G_top = I - G(hBandTopSigma) is omitted.
	ThreeBandPlanes DecomposeActiveBands(const TdV2Plane& clean, const ActiveRect& active, StandInRegistry* standIns = nullptr,
	                                            bool halfResLowBandSplit = false, double hBandTopSigma = 0.0);

	struct CellMotionField
	{
		int cellsW = 0;
		int cellsH = 0;
		std::vector<double> vx;
		std::vector<double> vy;
		std::vector<double> camVx;
		std::vector<double> camVy;
		std::vector<RegionMotionClass> cls;
		std::vector<uint8_t> valid;
		std::vector<double> confidence;       // Optional P3r continuous per-cell motion confidence in [0, 1] (empty => 1.0 everywhere)
		std::vector<double> fbErrorPx;        // Optional forward/backward disagreement in px (6.2 / M-3: > 1.0 px => hard weight 0)

		bool IsWellFormed(int expectedCW, int expectedCH) const;

		static CellMotionField Uniform(int cw, int ch, double mvx, double mvy,
		                               double cvx, double cvy, RegionMotionClass c = RegionMotionClass::Camera);
	};

	struct MotionGateResult
	{
		std::vector<double> gateL;    // 0 on Overlay/fastObjectMask/invalid; speed-gated [0.25, 2.0] px/f on Object; 1 on Camera/Still
		std::vector<double> gateMH;   // M-band: C1 speed fade [0.25, 2.0] px/f + trajectory dilation, 0 on Overlay/DynamicTexture
		std::vector<double> gateH;    // H-band: tighter C1 speed fade [0.25, 1.0] px/f (kFastFineCutoffPx), 0 on Overlay/DynamicTexture
		std::vector<uint8_t> nonFiniteCellMask;
		size_t nonFiniteCells = 0;
		size_t fastObjectMaskedCells = 0;
	};

	// Compute camera-relative object speed gate (Pass 4: per-frame span speed normalization, C1 continuous
	// forward/backward occlusion ramp [0.25, 1.0] px, optional upstream fastObjectMask hard-0 veto, and
	// continuous C1 speed-scaled trajectory-aligned (+/- v_rel) dilation with tighter H-band cutoff [0.25, 1.0] px/f).
	MotionGateResult EvaluateCameraRelativeMotionGate(
		const CellMotionField& mf,
		StandInRegistry* standIns = nullptr,
		bool enableHardFbOcclusionGate = true,
		int frameSpan = 1,
		const std::vector<uint8_t>* fastObjectMask = nullptr,
		bool enableTrajectoryDilation = true,
		int cellPx = kCanonicalBlockPx,
		bool enableEvidenceMotionGate = false);

	// ---- Frequency-Split Focus Guard (Owner Focus Rule, plan s1.4 L135-L143) ----
	struct FocusCellInfo
	{
		double focusRatio = 1.0;        // E2 / (E2 + E3)
		double curFDebiased = 1.0;      // Noise-debiased optical focus ratio of current cell
		double curEnergy = 0.0;         // Current cell (M + D3) energy
		double curM2 = 0.0;             // Current cell M-band mean-square energy
		double quantMidRmsBound = 0.0;  // 3-sigma M-band Parseval quantization RMS bound
		std::array<double, kMaxBlendRefs> refFDebiased = { 1.0, 1.0, 1.0, 1.0 }; // Per-ref noise-debiased focus ratio
		std::array<double, kMaxBlendRefs> refEnergy = {};                        // Per-ref (M + D3) energy
		std::array<double, kMaxBlendRefs> refM2 = {};                            // Per-ref M-band mean-square energy
		bool isDefocused = false;       // Diagnostic static low-focus indicator (does NOT self-veto curved gradients or ramps)
		bool isExplicitBokeh = false;   // Upstream kFocusMap (id 32) matched-focus optical bokeh -> gated by cfg_.bokehMode
		bool explicitFocusChange = false; // Upstream explicit rack-focus change flag -> hard veto ALL bands & refs
		bool focusChange = false;       // Genuine focal-plane shift along motion (or explicitFocusChangeCells) -> hard veto ALL bands
	};

	// Compute physics-derived E2/(E2+E3) focus stand-in map using AnalyticalEdgeFocusRatio(sigmaPsf):
	//   - structureFloor: 0-dB SNR boundary (2 * gainMD3 * max(1/12, stepTotalVar)) derived strictly from
	//     1-LSB uniform quantization noise variance (1/12) and BandFromBase's exact 2D (M + D3) transfer gain.
	//   - Focus change (rack focus): requires a genuine drop in focus ratio along aligned motion
	//     (refEnergy > structureFloor, curM2 < refM2 by Parseval, curFDebiased < fSharp, and focus drop > F(0) - F(kSigmaBase))
	//     or explicit focus-change flag, so static smooth curved skies & ramps are NEVER falsely vetoed.
	//   - Matched-focus optical bokeh (`isExplicitBokeh`): supplied strictly by upstream kFocusMap id 32
	//     (`explicitDefocusedCells`, Plan s1.4 L140) and governed by `cfg_.bokehMode`.
	std::vector<FocusCellInfo> EvaluateFocusGuardStandIn(
		const ThreeBandPlanes& curBands,
		const std::vector<ThreeBandPlanes>& refBands,
		const ActiveRect& active,
		int cellsW,
		int cellsH,
		int cellPx,
		int sourceBits,
		double stepTotalVar,
		const std::vector<uint8_t>* explicitFocusChangeCells,
		StandInRegistry* standIns,
		const std::vector<uint8_t>* explicitDefocusedCells = nullptr,
		const std::vector<double>* cellStepScales = nullptr,
		int cellPxY = 0,
		bool useDemeanedLowVar = false);

	// ---- Reference Frame Descriptor for Dual-Source Fusion ----
	struct ReferenceInput
	{
		const TdV2Plane* cleanPlane = nullptr;     // Grain-free reference plane
		const CellMotionField* motion = nullptr;   // Current -> Reference motion field
		bool isExactCopyOfCurrent = false;
		Homography3x3 cameraHomography;            // Optional P7/P9 3x3 camera homography (used strictly on RegionMotionClass::Camera cells when valid)
		const std::vector<double>* focusConfidence = nullptr; // Optional Stage A4-1 per-cell P11 focus confidence in [0, 1]
		int frameSpan = 1;                         // Pass 4: signed/unsigned frame separation |Delta t| for per-frame speed normalization (default 1)
		bool hasCameraHomography = false;          // Pass 4: explicit flag alias (active whenever hasCameraHomography || cameraHomography.valid)

		bool HasCameraHomography() const { return cameraHomography.valid || hasCameraHomography; }
		Homography3x3 ResolvedCameraHomography() const
		{
			Homography3x3 h = cameraHomography;
			if (hasCameraHomography)
				h.valid = true;
			return h;
		}
		void SetCameraHomography(const double h9[9], bool enable = true)
		{
			cameraHomography = Homography3x3::FromRowMajor9(h9, enable);
			hasCameraHomography = cameraHomography.valid;
		}
		void SetCameraHomography(const float h9[9], bool enable = true)
		{
			cameraHomography = Homography3x3::FromRowMajor9(h9, enable);
			hasCameraHomography = cameraHomography.valid;
		}
		void SetCameraHomography(const std::array<double, 9>& h9, bool enable = true)
		{
			cameraHomography = Homography3x3::FromRowMajor9(h9, enable);
			hasCameraHomography = cameraHomography.valid;
		}
	};

	// ---- Per-Frame Input & Output Structures ----
	struct FrameProcessInput
	{
		uint64_t seq = 0;
		TdV2Plane receivedY;                  // Received frame Y = clean + ownGrain
		bool hasCleanSplit = false;           // True when upstream P10/P10g supplied `cleanY`
		TdV2Plane cleanY;                     // Grain-free X_clean (Layer 1 separation)
		std::vector<double> retainedGrainVar; // Per-cell mean(f'^2) * N_b from P10g (Layer 2 A1 correction)
		ActiveRect activeRect;                // Trusted active picture rect (0-sized => full plane)

		ReferenceInput prevPeak;              // y_1: nearest previous peak
		ReferenceInput nextPeak;              // y_2: nearest future peak (optional when E=0 or cut ahead)
		ReferenceInput prevPeak2;             // Optional 2nd past peak for one-sided A1 partner when nextPeak absent
		CellMotionField carryMotion;          // Current -> Previous finalized clean carry motion (used when carry valid)
		bool hasCarryMotion = false;

		// Explicit coding step prior from P16 (when hasStepPrior == false, engine derives 1-LSB default & engages StandInKind::StepPriorDefault).
		bool hasStepPrior = false;
		double estimatedStepDelta = 0.0;
		double deadZonePhi = kDeadZonePhiInter;
		double zeroCoeffFraction = 0.0;
		bool transformIdentified8x8 = false;  // True only when codec transform (e.g. AVC 8x8) is identified
		const TdV2Plane* codecModelPb = nullptr; // Field B CodecModel prediction P_B (null when transformIdentified8x8 engages CodecModelPbStandIn)

		bool isCutOrSpanInvalid = false;      // Resets recurrent carry state immediately
		double fadeKeep = 1.0;                // Upstream U7 gradual retention keep in [0, 1] (default 1.0 = bit-identical; <=0 or NaN resets carry)
		const std::vector<uint8_t>* explicitFocusChangeCells = nullptr;
		const std::vector<uint8_t>* explicitDefocusedCells = nullptr; // Upstream kFocusMap (id 32) matched-focus optical bokeh mask (Plan s1.4 L140)
		const std::vector<uint8_t>* faceMask = nullptr; // Pass-1 per-cell (cellsW * cellsH) face/non-rigid mask (non-zero => delta == 0)
		std::vector<double> cellStepScale;    // Optional per-cell AQ/PQ step scale (cellsW * cellsH; empty => 1.0 neutral everywhere)
		PsdShape psdShape;                    // Optional P10g grain PSD shape multipliers (default 1.0 = white-noise identity)
		QualityPattern::FrameRole frameRole = QualityPattern::FrameRole::Unknown; // Optional frame role for A2e / 2-frame stats pool

		// TD-U5 (H-4 / Owner D2): Anchored carry & peak drift measurement inputs.
		bool isConfirmedPeak = false;          // True on confirmed quality peaks: measures real kDrift and re-anchors carry
		CellMotionField anchorComposedMotion;  // Single-resample composed vector field current -> last confirmed peak anchor
		bool hasAnchorComposedMotion = false;
		CellMotionField directPeakToPeakMotion;// Optional direct vector field current peak -> previous peak (for exact kDrift)
		bool hasDirectPeakToPeakMotion = false;

		// Stage A4-1 optional shared per-region inputs (all nullptr => derived from clean bands with visible StandInKind::RegionMapsDerived):
		const std::vector<double>* p11FocusConfidence = nullptr;   // Per-cell (cellsW * cellsH) P11 focus confidence in [0, 1]
		const std::vector<double>* carryFocusConfidence = nullptr; // Optional per-cell P11 focus confidence in [0, 1] for carry ref
		const std::vector<double>* p12TextureDensity = nullptr;    // Per-cell (cellsW * cellsH) P12 texture/detail density in [0, 1]
		const std::vector<double>* edgeMapCells = nullptr;         // Per-cell (cellsW * cellsH) kEdgeMap edge strength in [0, 1]
		const TdV2Plane* edgeMapPlane = nullptr;                   // Optional per-pixel (w x h) kEdgeMap edge strength in [0, 1]

		// Pass 3A optional explicit active-tile coverage override in [0, 1] (< 0.0 => computed from activeRect/faceMask/motion).
		double activeTileFractionOverride = -1.0;

		// Pass 3C & s3.5 mandatory scene/continuity contract inputs (all default-inert when unset):
		bool isFlash = false;                  // P4 1-frame flash/strobe: preserve bank/carry untouched & abstain K=0
		bool isResync = false;                 // VpIndicator kFull|kContinuity / seek: cold-start flush WITHOUT seeding frame 0
		bool isPulldownRepeat = false;         // 3:2 pulldown repeat (dt == 0): do NOT advance age, drift, homography, or bank
		Homography3x3 stepCameraHomography;    // Per-step cur->prev P7 homography for single-resample composed H_{key->t}

		// Pass 4 optional upstream hooks (all default-inert):
		int carryFrameSpan = 1;                // Frame separation for recurrent carry motion normalization
		int anchorFrameSpan = 1;               // Frame separation for anchored carry / DPB motion normalization
		const std::vector<uint8_t>* fastObjectMask = nullptr; // Optional per-cell (cellsW * cellsH) hard-0 veto hook for exp-fast-objects
	};

	struct FrameProcessResult
	{
		TdV2Plane outputY;                    // Final output Y_out (bit-identical to receivedY when Off/Shadow)
		TdV2Plane outputClean;                // Reconstructed grain-free clean + delta (for diagnostics / carry; NEVER carries Layer-4 grain add-back)
		std::vector<TdMapsView::Block> tdMaps;// U19 per-16x16-cell published td.maps
		int cellsW = 0;
		int cellsH = 0;
		size_t activeRefCount = 0;            // Number of references fused (peaks + carry)
		size_t guardViolationCells = 0;       // Layer-4 TdGuardPort interventions
		size_t guardUnreachableCells = 0; // P-TD C6: cells whose 0.98 energy bar add-back cannot reach (f = 1, visible)
		size_t focusVetoCells = 0;            // Focus-change cells vetoed (M/H)
		size_t nonFiniteCells = 0;            // Unique cells closed to zero on non-finite input
		size_t singularCells = 0;             // Unique cells closed to zero on singular covariance solve
		size_t singleRefA2Cells = 0;          // Unique cells where A1 fell back to A2 due to missing independent partner
		size_t motionStandInRefs = 0;         // References with null/mismatched motion field visibly handled
		size_t missingMotionSkippedRefs = 0;  // References skipped per L4 because motion field was null (zero whole-frame Still blend)
		size_t faceMaskedCells = 0;           // Pass-1 face/non-rigid masked cells forced to exact delta == 0
		size_t codecModelPbStandInCells = 0;  // Unique cells where STRICT/CELL fell back visibly when Field B P_B absent
		size_t a2InvalidCells = 0;            // Cells closed to zero because A2 step/deadZonePhi stats were invalid
		size_t borderBilinearPixels = 0;      // Active-rect 1-2 px border bilinear fallback pixel count
		bool carryUsed = false;
		bool carryReset = false;
		bool anchoredCarryUsed = false;             // TD-U5: true when single-resample anchored carry served as a ref this frame
		size_t anchoredCarryHeldOutRejectCells = 0; // TD-U5: cells rejected by per-cell held-out structure check (marked for re-seed)
		size_t driftBarredCells = 0;                // TD-U5: cells barred from carry for next span because measured kDrift > kAnchorDriftBarPx
		bool driftReducedSearchUsed = false;        // TD-U5: true when seeded local block search measured kDrift ("drift: reduced")
		EmpiricalOwnErrorPrior empiricalOwnError;   // TD-U1 A2e per-band x activity-class own-error prior U_j(class)
		AlignedSharpnessSummary alignedSharpness;   // TD-U1 motion-aligned relative sharpness r_t (abstaining focus cells)
		// Plan 6.6 / CHR-HIGH-3 / RED-BUG-5 / SC-12: Exported post-gate luma cell weights & diagonal covariances
		// [band][ref][cell] + explicit per-slot RefRole aligned directly with ChromaProcessInput::lumaCellWeights /
		// ChromaProcessInput::lumaCellDiagC so callers pass `&lumaRes.lumaCellWeights` / `&lumaRes.lumaCellDiagC` cleanly.
		std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3> lumaCellWeights;
		std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3> lumaCellDiagC;
		RefRole lumaRefRoles[kMaxBlendRefs] = {};
		int lumaActiveRefCount = 0;
		// Milestone 2B: Exported per-cell Luma focus map (populated when cfg_.enableFocusMapBokehGate == true)
		// so TdV2ChromaEngine can reuse Luma's rack-focus flags and bokeh H-band gate directly without duplicate focus work.
		std::vector<uint32_t> lumaFocusChangeCells;
		std::vector<double> lumaBokehFocusConf;

		// Pass 3A adaptive-K & budget-protection telemetry (always visible, zero silent reductions).
		double activeTileFraction = 1.0;
		int effectiveKCap = 3;
		bool auto4k60SingleRefActive = false;
		bool roleAdaptiveKReduced = false;
		bool coverageAdaptiveKCapped = false;

		// Pass 3C & s3.5 DPB Detail Bank & transition telemetry (always visible).
		size_t voterCarryVetoCells = 0;
		size_t dpbKalmanUpdatedCells = 0;
		bool dpbHomographyUsed = false;
		bool flashAbstained = false;
		bool resyncReset = false;
		bool fadeFrozenBank = false;
		bool pulldownRepeatSkipped = false;
		// Pass 4 telemetry (Rule 4 visible off-state / mask observability):
		bool realTimeLmOnlyActive = false;
		size_t fastObjectMaskedCells = 0;
		// P-TD C8/C8b (owner 12-05 O2): no upstream split this frame.
		size_t noSplitCarrySkips = 0;            // carry/anchor/bank writes suppressed this frame
		bool noSplitFineBandUntouched = false;   // fine band left untouched (per-frame L+M-only behaviour)
	};

	// ---- Corner-Tapered Spatial-Only Bilinear Weight Interpolation (Zero New Constants) ----
	// Applies the 3-sigma Huber pixel taper psi(d^2 / max(C_q, eps_num)) per bilinear corner q in {00, 10, 01, 11}
	// BEFORE bilinearly combining the 4 corner weights:
	//   w_eff(p) = sum_q alpha_q(p) * w_q * HuberPixelTaper(diff, C_q).
	// On uniform regions (C_00 == C_10 == C_01 == C_11) this is algebraically identical to SpatialBilinearWeight * HuberPixelTaper;
	// across a micro-motion cell boundary (e.g. poolR == 0 in Preset::RealTime), a low-variance neighbor's weight w_nbr is
	// tapered by its OWN variance C_nbr so shifted pixels (d^2 >> 9 * C_nbr) immediately reject w_nbr without blocky seams.
	double SpatialBilinearHuberWeight(
		const double* cellWeights,
		const double* cellDiagC,
		int cellsW,
		int cellsH,
		double pxX,
		double pxY,
		int cellPx,
		double diff);

	// Pass 5 (Lever 2): Active-cell bilinear Huber weight upsampling with surviving-corner renormalization.
	// When the pixel's own cell is active (caller enforces w_own > 0) and adjacent corner cells have zero
	// total band weight (vetoed/quiet neighbor), divides strictly by the spatial support mass of active corners
	// so active cells next to boundaries do NOT lose 25%-75% of their blend weight while preserving:
	//   - Exact 1.0 activeSum (bit-identical to SpatialBilinearHuberWeight) when all 4 corners are active.
	//   - Full 3-sigma Huber outlier taper (Huber taper stays in the numerator, never normalized away).
	//   - Strict convexity sum_k wEff_k <= 1.0 across simplex corners (only corners with total band weight <= 0 excluded).
	double SpatialBilinearHuberWeightRenorm(
		const double* cellWeights,
		const double* cellDiagC,
		const uint8_t* cellBandActive,
		int cellsW,
		int cellsH,
		double pxX,
		double pxY,
		int cellPx,
		double diff);

	// ---- Clean-Luma-Guided Edge-Aware Weight Upsampling (SOTA #4 / SC-04, Rule 1) ----
	// Modulates the 4 spatial bilinear corner weights s_q by a luminance-range affinity
	//   g_q = exp(-(cleanY(p) - cellMeanY(q))^2 / (2 * sigma_L(q)^2))
	// where sigma_L(q) = max(cellStdY(q), noiseSigmaFloor, sqrt(1/12)) is derived directly from local cell
	// luminance std-dev and quantization noise floor (zero invented constants), snapping 16-px cell weights
	// tightly to sharp object silhouettes even below the 3-sigma Huber knee. Falls back cleanly to pure spatial
	// weights s_q when sum_q (s_q * g_q) <= kEngineNumFloor. Identical to bilinear on uniform luminance.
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
		int sourceBits = 10);

	// ---- Stage A4-1 Pass 3A Edge-Aware Blending (Bilateral + kEdgeMap Edge-Stop Weight Interpolation, Rule 1) ----
	// Stops temporal weight bleed across sharp object silhouettes using BOTH clean-luma range affinity and an explicit
	// C^1 edge barrier combining local kEdgeMap edge strength `pxEdge in [0, 1]` and inter-cell luma step discontinuity
	// `SmoothstepC1(1.0, 3.0, |m_q - m_own| / max(sd_own, sd_q, noiseFloor))`. Own-cell corner always keeps edgeStop == 1.0;
	// smooth interiors (`pxEdge == 0`, matching cell means) reduce smoothly to zero-blocking bilinear interpolation.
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
		double depthScale = 1.0);

	// ---- Stage A4-1 Downstream Debander Coordination Helper over U19 TdMapsView::Block ----
	// Strictly respects TdMapsView::FieldsOf(Reader::Deband) (`kValidity` | `kStability` ONLY — M3!):
	// returns continuous [0, 1] temporal stability / deband strength already applied by TD so VpDebander
	// backs off cleanly without violating Reader::Deband's field mask (TD diagnostic readers may also inspect
	// `kBandMask & kTdMapsBandMaskRegionDebandBit` separately).
	struct TdRegionDebandGuidance
	{
		bool active = false;        // True when kValidity > 0.5 and kStability > 0
		double appliedStrength = 0.0; // Continuous [0, 1] strength from kStability when active (else 0.0)
	};

	TdRegionDebandGuidance ReadRegionDebandGuidanceFromMaps(const TdMapsView::Block& block);

	// ---- Full CPU Reference Fusion Engine (Stage TD-S3) ----
	class TdV2ReferenceEngine
	{
	public:
		explicit TdV2ReferenceEngine(const Config& cfg = Config{})
			: cfg_(cfg)
		{
		}

		void SetConfig(const Config& cfg);
		const Config& GetConfig() const { return cfg_; }

		void ResetCarry();

		bool HasCarry() const { return hasCarry_; }
		const TdV2Plane& CarryClean() const { return carryClean_; }
		bool HasAnchor() const { return hasAnchor_; }
		int AnchorAgeFrames() const { return anchorAgeFrames_; }
		const TdV2Plane& AnchorClean() const { return anchorClean_; }
		const std::vector<double>& AnchorPrecisionCells() const { return anchorPrecisionCells_; }
		const Homography3x3& AnchorHomography() const { return anchorHomography_; }
		const std::vector<uint8_t>& AnchorBarredCells() const { return anchorBarredCells_; }
		const std::vector<uint8_t>& AnchorReseedCells() const { return anchorReseedCells_; }
		uint64_t CutResetCount() const { return cutResetCount_; }
		uint64_t ResyncResetCount() const { return resyncResetCount_; }
		uint64_t FadeFreezeCount() const { return fadeFreezeCount_; }
		uint64_t FlashAbstainCount() const { return flashAbstainCount_; }
		uint64_t PulldownRepeatSkipCount() const { return pulldownRepeatSkipCount_; }

		FrameProcessResult ProcessFrame(const FrameProcessInput& in, StandInRegistry* standIns = nullptr);

	private:
		struct SameRoleCellStat
		{
			double C[kMaxBlendRefs][kMaxBlendRefs] = {};
			double cIvRaw[kMaxBlendRefs] = {};
			double poolCurE = 0.0;
			double poolRefE[kMaxBlendRefs] = {};
			double poolBandGrainVar = 0.0;
			bool hasPartner[kMaxBlendRefs] = {};
			size_t sampleCount = 0;
		};
		struct SameRoleStatsSlot
		{
			bool valid = false;
			int cellsW = 0;
			int cellsH = 0;
			int refCount = 0;
			double timeSec = 0.0;
			RefRole refRoles[kMaxBlendRefs] = {};
			std::array<std::vector<SameRoleCellStat>, 3> bands;
			void Reset()
			{
				valid = false;
				cellsW = 0;
				cellsH = 0;
				refCount = 0;
				timeSec = 0.0;
				for (int i = 0; i < kMaxBlendRefs; ++i)
					refRoles[i] = RefRole::PrevPeak;
				for (auto& v : bands)
					v.clear();
			}
		};

		Config cfg_;
		bool hasCarry_ = false;
		TdV2Plane carryClean_;
		ActiveRect carryActive_{};
		bool hasAnchor_ = false;
		TdV2Plane anchorClean_;
		ActiveRect anchorActive_{};
		std::vector<double> anchorPrecisionCells_;
		Homography3x3 anchorHomography_;
		int anchorAgeFrames_ = 0;
		std::vector<uint8_t> anchorBarredCells_;
		std::vector<uint8_t> anchorReseedCells_;
		uint64_t cutResetCount_ = 0;
		uint64_t resyncResetCount_ = 0;
		uint64_t fadeFreezeCount_ = 0;
		uint64_t flashAbstainCount_ = 0;
		uint64_t pulldownRepeatSkipCount_ = 0;
		bool hasLastSeq_ = false;
		uint64_t lastSeq_ = 0;
		double elapsedSec_ = 0.0;
		A2ePriorHistory a2eHistory_;
		static constexpr int kMaxEbRoleSlots = 4; // Canonical RefRole EB slots: 0=PrevPeak, 1=NextPeak, 2=PrevPeak2, 3=Carry/AnchoredCarry
		std::array<A2ePriorHistory, kMaxEbRoleSlots> a2eHistoryPerRef_;
		CoverageAdaptiveKState coverageAdaptiveState_;
		std::array<SameRoleStatsSlot, 3> sameRoleStats_;
	};
}
