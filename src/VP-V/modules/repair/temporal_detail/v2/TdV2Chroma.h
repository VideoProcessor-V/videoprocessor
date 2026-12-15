// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 — Stage TD-S4 (2026-11-23_TD-consolidated-plan.md s1.5, s3.2 TD-S4):
// Coded-Grid Chroma Recovery across delivered formats (4:2:0, 4:2:2, 4:4:4, RGB):
//   - Coded-grid separation (99 s2D): reduces delivered chroma to coded grid (exact identity when
//     coded == delivered), fuses strictly on grain-free coded Cb/Cr using luma motion vectors scaled
//     to the coded chroma grid and honoring core/ChromaSiting.h, and adds ONLY the rebuilt signed
//     delta back (unclipped on RGB via core/LumaWeights.h, preserving BTB/WTW bit-exact when delta == 0).
//   - 4:4:4 Anchor Memory Canvas (TdV2ChromaAnchorCanvas): accumulates grain-free coded chroma samples
//     at exact motion-compensated sited luma coordinates (x_luma - vx, y_luma - vy) strictly inside
//     ActiveRect (NEVER accumulating chroma grain), and fits per-cell anchor CfL (a, b) from anchor
//     clean luma sampled at sited coded coordinates and anchor clean chroma.
//   - Carried CfL (H5): applies anchor-carried (a, b) STRICTLY to OUR reference-aligned prediction
//     luma P_Y = Warp(anchorCleanY) — NEVER to current frame's luma curY! Falls back visibly via
//     StandInKind::ChromaCflFallback (emitting per-cell single-frame ChromaCfl fallback fits) whenever
//     per-cell chroma residual disagrees beyond 3-sigma (kHuberKneeSq * max(cellRefDiffVar, stepTotalVar)).
//   - Unidentified coded grid: visibly engages StandInKind::ChromaGridDetector and runs strictly
//     coarse-band-only fusion (sigma = 8.0 px on 1/4 luma grid = 32.0 full-res luma px = 16.0 4:2:0
//     coded-chroma px, M/H weights = 0, own chroma grain untouched; plan s1.5 L168).
//
// Every constant is mathematically or physically derived and documented inline (Rule 1).
// Every stand-in / fallback is visibly recorded in StandInRegistry and result counters (Rule 4).
// Declarations in TdV2Chroma.h; implementations in TdV2Chroma.cpp. C++14/17, no Windows headers.
#pragma once

#include <VP-V/core/ChromaSiting.h>
#include <VP-V/core/LumaWeights.h>
#include <VP-V/core/OnePole.h>
#include <VP-V/core/Ramp.h>
#include <VP-V/modules/motion/estimation/composed/WarpSampler.h>
#include <VP-V/modules/repair/grain_split/shared/BandFromBase.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2BlendMath.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2GrainQ5.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace TdV2
{
	// ---- Rule-1 Derived Chroma Constants ----

	// Plan s1.5 #1 (L168): unidentified coded-grid coarse-band mode uses sigma = 8 px on the 1/4 luma grid
	// (quarter-luma scale factor = 4), i.e., sigma = 8.0 * 4.0 = 32.0 full-resolution luma pixels
	// (= 16.0 coded-chroma pixels on 4:2:0, strictly below any chroma Nyquist).
	constexpr double kQuarterLumaGridScale = 4.0;
	constexpr double kUnidentifiedChromaSigmaQuarterLumaPx = 0.5 * static_cast<double>(kCanonicalBlockPx);
	constexpr double kUnidentifiedChromaSigmaLumaPx = kUnidentifiedChromaSigmaQuarterLumaPx * kQuarterLumaGridScale;

	// Derived minimum 4:4:4 canvas accumulated footprint weight (Rule 1):
	// Exact uniform weight share of a 4x4 bicubic sampling footprint = 1 / (4 * 4) = 1/16.
	// Rejects near-zero grazing splat corners while accepting fresh and near-I decayed bilinear splats.
	constexpr double kMinCanvasFootprintWeight = 1.0 / 16.0;

	// Derived rate-aware near-I anchor canvas decay time constant in source seconds (Rule 1, U23 OnePole, Fable L-2):
	// Exact 1/3 second temporal horizon in source seconds (never hardcoded to 23.976 Hz frame counts).
	// Applied via OnePole::AlphaFor(dtSec, kAnchorCanvasTauSec) so accumulation stays strictly bounded across time.
	constexpr double kAnchorCanvasTauSec = 1.0 / 3.0;

	// ---- Chroma Format & Siting Vocabulary ----

	enum class ChromaSubsampling : uint8_t
	{
		Yuv420 = 0,
		Yuv422 = 1,
		Yuv444 = 2
	};

	inline int SubsampleX(ChromaSubsampling s)
	{
		return (s == ChromaSubsampling::Yuv444) ? 1 : 2;
	}

	inline int SubsampleY(ChromaSubsampling s)
	{
		return (s == ChromaSubsampling::Yuv420) ? 2 : 1;
	}

	enum class DeliveredChromaFormat : uint8_t
	{
		Yuv420 = 0,
		Yuv422 = 1,
		Yuv444 = 2,
		Rgb444 = 3
	};

	inline ChromaSubsampling DeliveredSubsampling(DeliveredChromaFormat fmt)
	{
		switch (fmt)
		{
		case DeliveredChromaFormat::Yuv420: return ChromaSubsampling::Yuv420;
		case DeliveredChromaFormat::Yuv422: return ChromaSubsampling::Yuv422;
		case DeliveredChromaFormat::Yuv444:
		case DeliveredChromaFormat::Rgb444:
			return ChromaSubsampling::Yuv444;
		}
		return ChromaSubsampling::Yuv444;
	}

	inline int DeliveredSubsampleX(DeliveredChromaFormat fmt) { return SubsampleX(DeliveredSubsampling(fmt)); }
	inline int DeliveredSubsampleY(DeliveredChromaFormat fmt) { return SubsampleY(DeliveredSubsampling(fmt)); }

	enum class ChromaGridStatus : uint8_t
	{
		Identified = 0,
		Unidentified = 1
	};

	// Siting specification in libplacebo's luma-relative shift units (matching core/ChromaSiting.h).
	struct SitingSpec
	{
		float shiftX = -0.5f;
		float shiftY = 0.0f;

		static SitingSpec Left() { return { -0.5f, 0.0f }; }
		static SitingSpec TopLeftType2() { return { -0.5f, -0.5f }; }
		static SitingSpec Center() { return { 0.0f, 0.0f }; }

		// Exact coordinate mapping between coded sample index c and luma pixel coordinate:
		//   luma = (c + 0.5) * sub - 0.5 + shift   (on subsampled axes sub > 1; co-sited when sub == 1).
		double CodedToLumaX(double cx, int subX) const
		{
			const double s = (subX > 1) ? static_cast<double>(shiftX) : 0.0;
			return (cx + 0.5) * static_cast<double>(subX) - 0.5 + s;
		}

		double CodedToLumaY(double cy, int subY) const
		{
			const double s = (subY > 1) ? static_cast<double>(shiftY) : 0.0;
			return (cy + 0.5) * static_cast<double>(subY) - 0.5 + s;
		}

		// Exact algebraic inverse of CodedToLumaX/Y.
		double LumaToCodedX(double lx, int subX) const
		{
			if (subX <= 0)
				return 0.0;
			const double s = (subX > 1) ? static_cast<double>(shiftX) : 0.0;
			return (lx + 0.5 - s) / static_cast<double>(subX) - 0.5;
		}

		double LumaToCodedY(double ly, int subY) const
		{
			if (subY <= 0)
				return 0.0;
			const double s = (subY > 1) ? static_cast<double>(shiftY) : 0.0;
			return (ly + 0.5 - s) / static_cast<double>(subY) - 0.5;
		}

		// Edge-aligned resample coordinate-scaling law delegating directly to shared core/ChromaSiting.h (Fable M-7):
		//   shift' = ChromaSiting::ShiftAfterResample(shift, factor).
		SitingSpec Resampled(double factorX, double factorY) const
		{
			return {
				ChromaSiting::ShiftAfterResample(shiftX, factorX),
				ChromaSiting::ShiftAfterResample(shiftY, factorY)
			};
		}
	};

	// ---- Signalled Y'CbCr <-> R'G'B' Matrix via shared U26 LumaCoeff (ZERO private luma literals) ----
	struct YCbCrMatrixSpec
	{
		double kr = LumaCoeff::kBt709Kr;
		double kg = LumaCoeff::kBt709Kg;
		double kb = LumaCoeff::kBt709Kb;

		static YCbCrMatrixSpec FromColorSystem(
			enum pl_color_system system,
			enum pl_color_primaries primaries = PL_COLOR_PRIM_UNKNOWN)
		{
			double w[3] = { LumaCoeff::kBt709Kr, LumaCoeff::kBt709Kg, LumaCoeff::kBt709Kb };
			LumaCoeff::ForSystem(system, primaries, w);
			return { w[0], w[1], w[2] };
		}

		static YCbCrMatrixSpec Bt709()
		{
			return FromColorSystem(PL_COLOR_SYSTEM_BT_709, PL_COLOR_PRIM_BT_709);
		}

		static YCbCrMatrixSpec Bt2020()
		{
			return FromColorSystem(PL_COLOR_SYSTEM_BT_2020_NC, PL_COLOR_PRIM_BT_2020);
		}

		void RgbToYCbCr(double r, double g, double b, double midCode,
		                double& y, double& cb, double& cr) const
		{
			y = kr * r + kg * g + kb * b;
			const double denomB = 2.0 * (1.0 - kb);
			const double denomR = 2.0 * (1.0 - kr);
			cb = (denomB > kEngineNumFloor) ? (midCode + (b - y) / denomB) : midCode;
			cr = (denomR > kEngineNumFloor) ? (midCode + (r - y) / denomR) : midCode;
		}

		// Apply signed chroma deltas (dCb, dCr) directly to (r, g, b) with dY = 0 and STRICTLY NO CLIPPING
		// so BTB (< 64) and WTW (> 940) are preserved and (dCb == 0 && dCr == 0) is bit-exact!
		// Returns false and visibly engages NonFiniteClosure if delta is non-finite or matrix kg is degenerate.
		bool ApplySignedChromaDeltaToRgb(
			double r, double g, double b,
			double dCb, double dCr,
			double& outR, double& outG, double& outB,
			StandInRegistry* standIns = nullptr) const;
	};

	// ---- Internal Plane & Sampling Helpers ----
	namespace ChromaDetail
	{
		inline int SubsampledDim(int lumaDim, int sub)
		{
			if (lumaDim <= 0 || sub <= 0)
				return 0;
			return (lumaDim + sub - 1) / sub;
		}

		// Map luma ActiveRect into subsampled plane ActiveRect strictly interior to bar boundaries.
		ActiveRect ToSubsampledActiveRect(
			const ActiveRect& lumaActive,
			int lumaW,
			int lumaH,
			int subX,
			int subY,
			int planeW,
			int planeH);

		double SampleBilinearClampedLocal(const ActiveSubPlaneView& view, double sxLocal, double syLocal);

		// Sample via shared VpComposed::SampleBicubic strictly inside ActiveSubPlaneView, with visible
		// active-border bilinear fallback for 1-2 px boundary coordinates inside [0, w-1] x [0, h-1].
		bool SampleSitedActive(
			const ActiveSubPlaneView& view,
			double sxLocal,
			double syLocal,
			double& outVal,
			bool& usedBorderBilinear,
			bool allowEdgeClampOutside = false);

		// Separable anisotropic low-pass blur strictly inside `active` using shared U2 BandFromBase::Taps.
		// Also outputs exact 2D separable white-noise variance transfer gain = sum(tx^2) * sum(ty^2).
		TdV2Plane BlurActiveAnisotropic(
			const TdV2Plane& src,
			const ActiveRect& active,
			double sigmaX,
			double sigmaY,
			double& outNoiseGain);

		// Warp a grain-free chroma plane on its own (subX, subY) grid using luma-grid motion vectors
		// scaled by (1/subX, 1/subY), honoring exact siting and hard ActiveRect boundaries.
		// Invalid-motion, non-finite, and OOB pixels keep fallbackPlane (codedClean) so DecomposeActiveBands
		// never bleeds 0.0-holes or mismatched edges into valid neighbours, while outValid stays 0.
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
			StandInRegistry* standIns = nullptr,
			const CellMotionField* lumaMf = nullptr,
			const Homography3x3* cameraH = nullptr,
			std::vector<uint8_t>* outNonFiniteCells = nullptr,
			bool enableSmoothWarpVectors = false,
			bool useBilinearWarp = false);
	}

	// ---- Coded-Grid Separation (99 s2D): ReduceToCodedGrid & UpsampleDeltaToDelivered ----

	// Reduce delivered chroma plane to coded chroma grid honoring exact SitingSpec and ActiveRect.
	// Exact identity copy when codedSub == DeliveredSubsampling(deliveredFmt).
	TdV2Plane ReduceToCodedGrid(
		const TdV2Plane& delivered,
		int lumaW,
		int lumaH,
		DeliveredChromaFormat deliveredFmt,
		ChromaSubsampling codedSub,
		const SitingSpec& siting,
		const ActiveRect& lumaActive,
		StandInRegistry* standIns = nullptr);

	// Rebuild ONLY the signed coded chroma delta back to the delivered chroma grid honoring exact
	// SitingSpec and ActiveRect. Guarantees exact identity when coded == delivered, exact
	// 0.0 -> 0.0 preservation, and strictly 0.0 outside ActiveRect.
	TdV2Plane UpsampleDeltaToDelivered(
		const TdV2Plane& codedDelta,
		int lumaW,
		int lumaH,
		ChromaSubsampling codedSub,
		DeliveredChromaFormat deliveredFmt,
		const SitingSpec& siting,
		const ActiveRect& lumaActive,
		StandInRegistry* standIns = nullptr);

	// ---- 4:4:4 Anchor Memory Canvas & Carried CfL (plan s1.5 #2, H5) ----

	struct AnchorCflCell
	{
		double aCb = 0.0;
		double bCb = 0.0;
		double aCr = 0.0;
		double bCr = 0.0;
		bool valid = false;
	};

	class TdV2ChromaAnchorCanvas
	{
	public:
		void Reset();

		// Reset per-anchor CfL (a, b) and reference-aligned P_Y when starting a new anchor without a scene cut.
		void ResetCfl();

		// Smoothly taper existing accumulated 4:4:4 anchor weights by U7 fadeKeep in [0, 1].
		// Non-finite or <= 0.0 resets completely; >= 1.0 is an exact no-op.
		void ApplyFadeKeep(double fadeKeep);

		bool HasData() const { return hasData_; }
		bool HasCfl() const { return hasCfl_; }
		int Width() const { return w_; }
		int Height() const { return h_; }
		int CellsW() const { return cellsW_; }
		int CellsH() const { return cellsH_; }
		const ActiveRect& Active() const { return active_; }
		size_t AccumulatedFrames() const { return accumulatedFrames_; }
		const TdV2Plane& AnchorCleanY() const { return anchorCleanY_; }
		const TdV2Plane& WeightPlane() const { return weight_; }
		const std::vector<AnchorCflCell>& CflCells() const { return cflCells_; }

		// Accumulate one grain-free anchor frame's coded chroma (and optional anchor clean luma for CfL)
		// into the full luma-resolution (lumaW x lumaH) 4:4:4 memory canvas with rate-aware OnePole decay
		// over the near-I horizon kAnchorCanvasTauSec (bounded weight, zero unbounded drift).
		// Splat convention: `splatMotion` (vx, vy) gives the anchor frame's displacement from the canvas
		// origin (x_frame = x_canvas + v), so coded sample at luma (x_luma, y_luma) splats onto canvas
		// coordinate (x_luma - vx, y_luma - vy) strictly inside `lumaActive`, and anchorCleanY_ is aligned
		// into the exact same canvas coordinate frame. NEVER pass grainy chroma!
		bool AccumulateAnchorFrame(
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
			StandInRegistry* standIns = nullptr,
			double sourceHz = kDefaultSourceHz,
			uint64_t frameSeq = 0,
			bool resetCflForNewAnchor = false,
			double noiseRidgeVar = 0.0);

		// Materialize normalized hole-free 4:4:4 Cb/Cr planes strictly inside active_.
		// Direct observations require weight >= kMinCanvasFootprintWeight (1/16, derived from 4x4 bicubic support).
		// Unpopulated gaps are smoothly interpolated so bicubic sampling never rings on 0.0 holes, while:
		//   - Any gap-fill increments *outGapFilled and visibly engages StandInKind::ChromaCanvasGapFilled (Rule 4 / H4).
		//   - Pixels are marked trusted (outTrusted == 1) ONLY when directly supported (weight >= kMinCanvasFootprintWeight)
		//     OR gap-filled across a span <= subsampling factor (<= maxValidGapX / <= maxValidGapY, e.g. <= 2 px for 4:2:0).
		//     Any wider gap stays outTrusted == 0 so invented gap-fill is never fused as a real observation!
		bool MaterializeCanvas(
			TdV2Plane& outCb,
			TdV2Plane& outCr,
			uint64_t* outGapFilled = nullptr,
			StandInRegistry* standIns = nullptr,
			std::vector<uint8_t>* outTrusted = nullptr,
			int maxValidGapX = 0,
			int maxValidGapY = 0) const;

		// Sample the accumulated 4:4:4 canvas at coded-grid coordinates mapped to (x_luma(cx) + vx, y_luma(cy) + vy)
		// strictly inside `lumaActive`. `lumaMotion` is the Current -> Anchor luma motion field (null => Still 0,0).
		// Invalid-motion, non-finite, OOB, and untrusted wide-gap pixels keep fallbackCodedCb/Cr (H3: zero 0.0 holes)
		// with outValid == 0.
		bool SampleAtCodedGrid(
			ChromaSubsampling codedSub,
			const SitingSpec& siting,
			const ActiveRect& lumaActive,
			const CellMotionField* lumaMotion,
			int cellPx,
			TdV2Plane& outCb,
			TdV2Plane& outCr,
			std::vector<uint8_t>& outValid,
			StandInRegistry* standIns = nullptr,
			const TdV2Plane* fallbackCodedCb = nullptr,
			const TdV2Plane* fallbackCodedCr = nullptr,
			uint64_t* outGapFilled = nullptr) const;

		// Carried CfL (H5): applies anchor-carried (a, b) STRICTLY to OUR reference-aligned prediction luma
		// P_Y = Warp(anchorCleanY) at (x_luma(cx) + vx, y_luma(cy) + vy). NEVER reads current frame's luma!
		// Invalid-motion, non-finite, invalid-CfL, and OOB pixels keep fallbackCodedCb/Cr (H3: zero 0.0 holes)
		// with outValid == 0.
		bool PredictCarriedCflAtCodedGrid(
			ChromaSubsampling codedSub,
			const SitingSpec& siting,
			const ActiveRect& lumaActive,
			const CellMotionField* lumaMotion,
			int cellPx,
			TdV2Plane& outCb,
			TdV2Plane& outCr,
			std::vector<uint8_t>& outValid,
			StandInRegistry* standIns = nullptr,
			const TdV2Plane* fallbackCodedCb = nullptr,
			const TdV2Plane* fallbackCodedCr = nullptr) const;

	private:
		struct CflAccum
		{
			double sumY = 0.0;
			double sumYY = 0.0;
			double sumCb = 0.0;
			double sumYCb = 0.0;
			double sumCr = 0.0;
			double sumYCr = 0.0;
			size_t count = 0;
		};

		int w_ = 0;
		int h_ = 0;
		int cellsW_ = 0;
		int cellsH_ = 0;
		int cellPx_ = kCanonicalBlockPx;
		int codedSubX_ = 2;
		int codedSubY_ = 2;
		ActiveRect active_{};
		double originOffX_ = 0.0;
		double originOffY_ = 0.0;
		TdV2Plane sumCb_;
		TdV2Plane sumCr_;
		TdV2Plane weight_;
		TdV2Plane anchorCleanY_;
		std::vector<uint8_t> anchorCleanYValid_;
		std::vector<CflAccum> cflStats_;
		std::vector<AnchorCflCell> cflCells_;
		size_t accumulatedFrames_ = 0;
		uint64_t lastAccumSeq_ = 0;
		bool hasLastAccumSeq_ = false;
		bool hasData_ = false;
		bool hasCfl_ = false;
	};

	// ---- Chroma Reference, Process Input & Process Result ----

	struct ChromaReferenceInput
	{
		const TdV2Plane* cleanCb = nullptr;           // Grain-free Cb (coded grid or delivered grid)
		const TdV2Plane* cleanCr = nullptr;           // Grain-free Cr (coded grid or delivered grid)
		const CellMotionField* lumaMotion = nullptr;  // Luma-grid Current -> Reference motion field
		bool isExactCopyOfCurrent = false;
		Homography3x3 cameraHomography;               // Optional P7 3x3 camera homography (sited coded->luma->H->coded on Camera cells)
		int frameSpan = 1;                            // Pass 4: signed/unsigned frame distance |t_cur - t_ref| for per-frame speed normalization (default 1)
		bool hasCameraHomography = false;             // Pass 4: convenience enable mirror alongside cameraHomography.valid

		bool HasCameraHomography() const
		{
			return cameraHomography.valid || hasCameraHomography;
		}

		Homography3x3 ResolvedCameraHomography() const
		{
			Homography3x3 out = cameraHomography;
			if (hasCameraHomography && !out.valid)
				out.valid = true;
			return out;
		}

		void SetCameraHomography(const double rowMajor[9], bool valid = true)
		{
			cameraHomography = Homography3x3::FromRowMajor9(rowMajor, valid);
			hasCameraHomography = cameraHomography.valid;
		}

		void SetCameraHomography(const float rowMajor[9], bool valid = true)
		{
			cameraHomography = Homography3x3::FromRowMajor9(rowMajor, valid);
			hasCameraHomography = cameraHomography.valid;
		}

		void SetCameraHomography(const std::array<double, 9>& rowMajor, bool valid = true)
		{
			cameraHomography = Homography3x3::FromRowMajor9(rowMajor, valid);
			hasCameraHomography = cameraHomography.valid;
		}
	};

	struct ChromaProcessInput
	{
		uint64_t seq = 0;
		DeliveredChromaFormat deliveredFormat = DeliveredChromaFormat::Yuv420;
		ChromaSubsampling codedSubsampling = ChromaSubsampling::Yuv420;
		ChromaGridStatus gridStatus = ChromaGridStatus::Identified;
		SitingSpec siting = SitingSpec::Left();
		YCbCrMatrixSpec matrix = YCbCrMatrixSpec::Bt709();

		int lumaW = 0;
		int lumaH = 0;
		ActiveRect activeRect;                        // Luma-resolution ActiveRect (empty => full lumaW x lumaH)

		// Delivered planes:
		// - Yuv420 / Yuv422 / Yuv444: populate receivedCb, receivedCr (receivedY optional).
		// - Rgb444: populate receivedR, receivedG, receivedB (lumaW x lumaH).
		TdV2Plane receivedY;
		TdV2Plane receivedCb;
		TdV2Plane receivedCr;
		TdV2Plane receivedR;
		TdV2Plane receivedG;
		TdV2Plane receivedB;

		// Optional Layer-1 grain-free chroma split (delivered grid or coded grid).
		bool hasCleanSplit = false;
		TdV2Plane cleanCb;
		TdV2Plane cleanCr;
		std::vector<double> retainedGrainVarCb;       // Per-cell mean(f'^2) * N_b for Cb
		std::vector<double> retainedGrainVarCr;       // Per-cell mean(f'^2) * N_b for Cr

		// Anchor frame ingestion into 4:4:4 canvas + carried CfL fitting (grain-free only!).
		bool isAnchorFrame = false;
		bool resetAnchorCfl = false;                  // Explicitly refit per-anchor CfL (a, b) & P_Y on new anchor
		TdV2Plane anchorCleanY;                       // Grain-free luma of anchor frame for CfL fitting & H5 P_Y
		CellMotionField anchorSplatMotion;            // Frame displacement from canvas origin (empty => 0)
		bool hasAnchorSplatMotion = false;

		// Temporal references:
		ChromaReferenceInput prevPeak;
		ChromaReferenceInput nextPeak;
		CellMotionField anchorReadMotion;             // Luma-grid Current -> Anchor canvas motion field
		bool hasAnchorReadMotion = false;
		int anchorFrameSpan = 1;                      // Pass 4: positive frame span |t_cur - t_anchor| for per-frame speed normalization (>= 1)
		bool enableAnchorCanvasRef = false;           // Owner D2 / CHR-HIGH-4: default OFF (also gated on cfg_.enableAnchoredCarry)
		bool enableCarriedCfl = true;

		// Optional explicit CodecModel prediction P_B for transform-identified STRICT/CELL POCS (coded or delivered grid).
		// When null, absent P_B falls back visibly to the statistical pixel bound (TD-U3 / H-1).
		const TdV2Plane* codecModelPbCb = nullptr;
		const TdV2Plane* codecModelPbCr = nullptr;

		// Coding step prior (P16): when false, derives 1-LSB default with visible StandInKind::StepPriorDefault.
		bool hasStepPrior = false;
		double estimatedStepDelta = 0.0;
		double deadZonePhi = kDeadZonePhiInter;
		double zeroCoeffFraction = 0.0;
		bool transformIdentified8x8 = false;
		std::vector<double> cellStepScale;            // CHR-HIGH-2: per-cell AQ step multiplier (1:1 parity with GPU chroma)

		bool isCutOrSpanInvalid = false;              // Resets 4:4:4 anchor canvas cleanly
		double fadeKeep = 1.0;                        // Upstream U7 gradual retention keep in [0, 1] (default 1.0 = bit-identical; <=0 or NaN resets anchor)
		bool isFlash = false;                         // s3.5 P4 1-frame flash/strobe: preserve anchor canvas untouched & abstain K=0
		bool isResync = false;                        // s3.5 VpIndicator discontinuity/seek: cold-start flush WITHOUT seeding frame 0
		bool isPulldownRepeat = false;                // s3.5 3:2 pulldown repeat: skip anchor canvas double-write
		QualityPattern::FrameRole frameRole = QualityPattern::FrameRole::Unknown; // TD-U1/U4 role for A2e history & optional 2-frame stats pool

		// Optional Pass-1 face / non-rigid cell mask (cellsW * cellsH luma-cell layout matching FrameProcessInput::faceMask;
		// non-zero forces delta == 0 on all masked pixels and excludes masked cells from 3x3 covariance pooling; H13).
		const std::vector<uint8_t>* faceMask = nullptr;

		// Pass 4 (Fix 2): Optional explicit per-cell fast-object veto mask (cellsW * cellsH, non-zero => hard 0 weight).
		const std::vector<uint8_t>* fastObjectMask = nullptr;

		// Optional luma-parity rack-focus & matched-focus optical bokeh cell masks (cellsW * cellsH, LOW-3):
		// - explicitFocusChangeCells != 0: hard-vetoes ALL coded chroma bands (L, M, H -> delta == 0).
		// - explicitDefocusedCells != 0: hard-vetoes coded chroma M & H always; L band allowed ONLY under BokehMode::LowBandCellOnly.
		const std::vector<uint8_t>* explicitFocusChangeCells = nullptr;
		const std::vector<uint8_t>* explicitDefocusedCells = nullptr;

		// Milestone 2B: Optional per-cell in-focus confidence in [0, 1] (from kFocusMap / P11) and/or
		// Luma's precomputed cell focus map (skips redundant private Chroma focus estimation!).
		const std::vector<double>* p11FocusConfidence = nullptr;
		const std::vector<uint32_t>* lumaFocusChangeCells = nullptr;
		const std::vector<double>* lumaBokehFocusConf = nullptr;

		// Optional P10g spectral grain PSD shape multipliers (SOTA #6; default 1.0 = white-noise identity).
		PsdShape psdShape;

		// Optional precomputed luma cell weights, diagonal variance, & explicit RefRole mapping for Plan 6.6 (`cfg_.chromaReuseLumaWeights`):
		// maps each chroma ref strictly to matching luma RefRole (CHR-HIGH-3: never blind index k!).
		const std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3>* lumaCellWeights = nullptr;
		const std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3>* lumaCellDiagC = nullptr;
		const RefRole* lumaRefRoles = nullptr;
		int lumaActiveRefCount = 0;
	};

	struct ChromaProcessResult
	{
		// Final delivered outputs (bit-exact passthrough in Off/Shadow modes and outside ActiveRect).
		TdV2Plane outputCb;
		TdV2Plane outputCr;
		TdV2Plane outputR;
		TdV2Plane outputG;
		TdV2Plane outputB;

		// Signed deltas on coded grid and delivered grid (populated in Shadow & On modes).
		TdV2Plane codedDeltaCb;
		TdV2Plane codedDeltaCr;
		TdV2Plane deliveredDeltaCb;
		TdV2Plane deliveredDeltaCr;

		// Visible diagnostics & Rule-4 counters.
		int cellsW = 0;
		int cellsH = 0;
		size_t activeRefCount = 0;
		size_t guardViolationCells = 0;
		size_t guardUnreachableCells = 0; // P-TD C6: cells whose 0.98 energy bar add-back cannot reach (f = 1, visible)
		size_t anchorHeldOutVetoCells = 0; // P-TD2 D1: anchor-ref cells vetoed by the CHR-HIGH-4 held-out structure check
		size_t cflFallbackCells = 0;
		size_t faceMaskedCells = 0;
		size_t focusVetoCells = 0;
		size_t nonFiniteCells = 0;
		size_t singularCells = 0;
		size_t singleRefA2Cells = 0;
		size_t a2InvalidCells = 0;
		size_t motionStandInRefs = 0;
		size_t borderBilinearPixels = 0;
		uint64_t canvasGapFilledPixels = 0;
		uint64_t codecModelPbStandInCells = 0;
		uint64_t grainPriorOobCells = 0;
		uint64_t excludedZeroEnergyBlocks = 0;
		double estimatedBlindNlfCb = 0.0;
		double estimatedBlindNlfCr = 0.0;
		std::vector<uint8_t> cflFallbackMask;
		std::vector<AnchorCflCell> singleFrameCflFallback;
		bool coarseBandOnly = false;
		bool anchorReset = false;
		bool anchorCanvasUsed = false;
		bool carriedCflUsed = false;
		bool flashAbstained = false;
		bool resyncReset = false;
		bool fadeFrozenAnchor = false;
		bool pulldownRepeatSkipped = false;
		bool realTimeLmOnlyActive = false;
		size_t fastObjectMaskedCells = 0;
		// P-TD C8/C8b (owner 12-05 O2): no upstream split this frame.
		size_t noSplitCarrySkips = 0;            // carry/anchor/bank writes suppressed this frame
		bool noSplitFineBandUntouched = false;   // fine band left untouched (per-frame L+M-only behaviour)
		// Milestone 2B: true when Luma's focus map skipped redundant private Chroma focus estimation.
		bool reusedLumaFocusMap = false;
	};

	// ---- Stage TD-S4 Coded-Grid Chroma Recovery Engine ----
	class TdV2ChromaEngine
	{
	public:
		explicit TdV2ChromaEngine(const Config& cfg = Config{})
			: cfg_(cfg)
		{
		}

		void SetConfig(const Config& cfg);
		const Config& GetConfig() const { return cfg_; }

		void ResetAnchor();
		TdV2ChromaAnchorCanvas& AnchorCanvas() { return anchorCanvas_; }
		const TdV2ChromaAnchorCanvas& AnchorCanvas() const { return anchorCanvas_; }

		ChromaProcessResult ProcessFrame(const ChromaProcessInput& in, StandInRegistry* standIns = nullptr);

	private:
		static void ApplyDeliveredDelta(
			const ChromaProcessInput& in,
			const ActiveRect& delivActive,
			const TdV2Plane& dCbPlane,
			const TdV2Plane& dCrPlane,
			ChromaProcessResult& res,
			StandInRegistry* standIns,
			std::vector<uint8_t>* nonFiniteCellFlag = nullptr,
			int cellsW = 0,
			int cellsH = 0,
			int cellPx = 0);

		Config cfg_;
		TdV2ChromaAnchorCanvas anchorCanvas_;
		A2ePriorHistory a2eHistoryCb_;
		A2ePriorHistory a2eHistoryCr_;
		std::array<A2ePriorHistory, kMaxBlendRefs> a2eHistoryCbPerRef_;
		std::array<A2ePriorHistory, kMaxBlendRefs> a2eHistoryCrPerRef_;
		double elapsedSec_ = 0.0;
		uint64_t lastSeq_ = 0;
		bool hasLastSeq_ = false;
	};
}
