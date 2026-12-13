// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Stage A CPU reference: camera-compensated 3-frame same-polarity symmetric residual,
// physics-derived local noise & gradient floor (with MAD fallback), optional half-res Cb/Cr
// 3-DOF chi^2 residual, 4x4 cell Neyman-Pearson matched filter, bounded active-cell overflow
// guard, hysteresis connected components, and exact second-moment streak deconvolution.
// Pure C++14/17, deterministic, caller-owned workspace (zero steady-state heap allocations).
#pragma once

#include <cstdint>
#include <vector>

#include "FastObjectTypes.h"

namespace FastObjects
{
	struct ResidualInput
	{
		// Half-resolution (or full-res with sourceScale = 1.0f) float luma triplet (width * height).
		// Bidirectional mode: prev = Y_{t-1}, cur = Y_t, next = Y_{t+1}.
		// Causal fallback (causalTwoBack = true): prev = Y_{t-1}, cur = Y_t, next = Y_{t-2}.
		const float* lumaPrev = nullptr;
		const float* lumaCur = nullptr;
		const float* lumaNext = nullptr;
		// Optional native uint16_t normalized [0, 65535] -> [0, 1] luma triplet (exact R16_UNORM parity;
		// lets ExtractBlobsFromGpuCells and Stage B/B.5 read active-cell/ROI samples without full-frame float conversion).
		const uint16_t* lumaPrevU16 = nullptr;
		const uint16_t* lumaCurU16 = nullptr;
		const uint16_t* lumaNextU16 = nullptr;
		int width = 0;
		int height = 0;
		float sourceScale = 2.0f; // Source pixels per input sample (2.0 for half-res, 1.0 for full-res)

		// Optional native chroma triplets (same width x height when chromaWidth/chromaHeight == 0,
		// OR native 4:2:0 half-of-luma subsampled chroma when chromaWidth == width/2, chromaHeight == height/2).
		const float* cbPrev = nullptr;
		const float* cbCur = nullptr;
		const float* cbNext = nullptr;
		const float* crPrev = nullptr;
		const float* crCur = nullptr;
		const float* crNext = nullptr;
		int chromaWidth = 0;  // 0 -> same as luma width
		int chromaHeight = 0; // 0 -> same as luma height

		// Camera homographies in picture-centred source px (CameraMotion.h convention).
		// Bidirectional: camPrevToCur = H_{t-1 -> t}, camCurToNext = H_{t -> t+1}.
		// Causal fallback: camPrevToCur = H_{t-1 -> t}, camCurToNext = H_{t-2 -> t-1}.
		CameraModel::Params camPrevToCur;
		CameraModel::Params camCurToNext;
		bool camPrevUsable = false;
		bool camNextUsable = false;
		double camSigmaPx = 0.0; // sigma_H = absThresholdPx / 3.0 in source px

		// P4 active picture rectangle in source px (empty -> full frame [0, width*sourceScale) x [0, height*sourceScale)).
		CameraModel::Rect picture;
		bool sceneDiscontinuity = false; // P4 cut || flash
		// Upstream P7 dynamic-texture veto (CameraModel::kVerdictDynamicTexture: waterfalls, heavy film grain, chaotic foliage).
		// When true, M7-1/M8 2-DOF pan fallback abstains rather than overriding P7's intentional dynamic-texture rejection.
		bool dynamicTextureVeto = false;
		bool causalTwoBack = false;      // True when laneLead == 0 (triplet t-2, t-1, t)
		// Measured duration of pair (t-1, t) in seconds (PairTiming::Seconds; audit M4). The GPU steady-MAD refresh period in frames
		// derives from it (FastObjectGpuUploader copies it); 0 = unknown -> no reuse. FastObjectTracker fills it from TrackerFrameInput.
		double dtFromPrevSec = 0.0;

		// Optional P4 fade normalization: (sample - offset) / gain before differencing.
		bool fadePrev = false;
		double fadeGainPrev = 1.0;
		double fadeOffsetPrev = 0.0;
		bool fadeNext = false;
		double fadeGainNext = 1.0;
		double fadeOffsetNext = 0.0;

		void SetFadeNormalization(bool prev, double prevScale, double prevOff, bool next, double nextScale, double nextOff)
		{
			fadePrev = prev;
			fadeGainPrev = prev ? prevScale : 1.0;
			fadeOffsetPrev = prev ? prevOff : 0.0;
			fadeNext = next;
			fadeGainNext = next ? nextScale : 1.0;
			fadeOffsetNext = next ? nextOff : 0.0;
		}

		// Optional P10g per-block grain variance N_b = sigma_g^2 (in input luma units^2).
		const float* grainVarMap = nullptr;
		int grainGridW = 0;
		int grainGridH = 0;
		double grainBlockSrcPx = 16.0;
		double grainOriginSrcX = 0.0; // B2 cropped P10g block-lattice X origin in source px (grainOriginStageAX = grainOriginSrcX / sourceScale)
		double grainOriginSrcY = 0.0; // B2 cropped P10g block-lattice Y origin in source px (grainOriginStageAY = grainOriginSrcY / sourceScale)
		// Optional scalar grain std (in input luma units); < 0 falls back to robust MAD when grainVarMap == nullptr.
		double uniformGrainSigma = -1.0;
		// Optional scalar chroma grain std; < 0 reuses luma grain or computes chroma MAD.
		double uniformChromaGrainSigma = -1.0;

		// Optional precomputed gradient magnitude |grad Y_t| (width * height, units per input sample).
		// When nullptr, Stage A computes inline 3x3 Sobel gradient magnitude (normalized by 1/8).
		const float* edgeMagMap = nullptr;

		// Optional P8 block labels & CE-WATER guard maps (grid guardGridW x guardGridH, block size guardBlockSrcPx).
		const uint8_t* blockLabels = nullptr;   // CameraModel::Label values
		const uint8_t* blockExcluded = nullptr; // Nonzero = bar / text-guard excluded
		const float* waterProb = nullptr;       // CE-WATER water probability in [0, 1]
		// Optional prebuilt packed GpuGuardBits grid (guardGridW * guardGridH, e.g. from FastObjectGpuUploader / Skeleton).
		// When non-null, ExtractBlobsFromGpuCells reuses it directly with zero per-frame guard BFS!
		const uint32_t* prebuiltGuardGrid = nullptr;
		int guardGridW = 0;
		int guardGridH = 0;
		double guardBlockSrcPx = 16.0;

		// M9: Optional shared P7 per-block NVOF vectors & outlier labels (populated by ApplySharedCamera from prev->blocks).
		// Non-owning per-frame views: used for P8 player-touching-ball NVOF split, large-ball NVOF gate, Stage B agreement, and 0 ms Dormant scout.
		const float* p7BlockResX = nullptr;
		const float* p7BlockResY = nullptr;
		const float* p7BlockModelX = nullptr;
		const float* p7BlockModelY = nullptr;
		const uint8_t* p7BlockLabels = nullptr;
		const uint8_t* p7BlockExcluded = nullptr;
		int p7GridW = 0;
		int p7GridH = 0;
		double p7BlockSrcPx = 16.0;
		float p7AbsThresholdPx = 0.0f;
		float p7RelThreshold = 0.0f;
	};

	struct CellDescriptor
	{
		float maxAbsZ = 0.0f;      // Peak |z_Y| in 4x4 cell
		float zCell = 0.0f;        // Signed Neyman-Pearson matched-filter z-score sum(z_Y) / sqrt(N_act)
		float maxChi2 = 0.0f;      // Peak z_Y^2 + z_Cb^2 + z_Cr^2 in cell (when chroma active)
		float cellChi2 = 0.0f;     // Matched-filter 3-DOF chi^2 in cell (when chroma active)
		uint16_t growCount = 0;    // Samples with |z| >= kGrowSigma (or chroma grow)
		uint16_t activeCount = 0;  // Valid unmasked samples in cell
		uint8_t flags = 0;         // Bit 0: active, Bit 1: streak/quad/dir trigger, Bit 2: guard ok, Bit 3: 2x2 quad, Bit 4: 4x4 full streak, Bit 5: 4-sample dir chord
		uint8_t quadTrigMask = 0;  // Bits 0..3: which disjoint 2x2 sub-quads triggered the Bonferroni matched filter
		uint16_t dirLineTrigMask = 0; // Bits 0..3: rows 0..3, Bits 4..7: cols 0..3, Bit 8: main diag, Bit 9: anti-diag
		float quadZ[kSubQuadCount] = { 0.0f, 0.0f, 0.0f, 0.0f }; // Signed 2x2 sub-quad matched-filter z-scores
		float dirLineZ[kDirLineChordCount] = {}; // Signed 4-sample directional line chord matched-filter z-scores
	};

	struct ResidualOutput
	{
		BlobCandidate blobs[kMaxBlobs];
		uint32_t blobCount = 0;
		uint32_t droppedBlobs = 0;
		uint32_t activeCells = 0;
		uint32_t effectiveMaxActiveCells = kMaxActiveCells;
		uint32_t abstainReason = AbstainReason::None;
		uint32_t madNonZeroSamples = 0; // Non-P_SKIP Camera-block samples used by MAD fallback
		bool madFellBackToQuant = false; // True when < kMinMadNonZeroSamples forced quantization floor (Rule 4)
		bool clutterOverflow = false;
		bool chromaUsed = false;
		bool causalMode = false;
		bool usedCameraFallback = false; // True when derived 2-DOF fast-pan translation fallback bridged missing P7 (Rule 4)
		bool usedNoiseStandIn = false;   // True when the EVALUATION-ONLY MAD floor set the luma noise (no shared grain given)
		float noiseSigmaEst = 0.0f; // Estimated baseline diff noise floor (sqrt(2*sigma_g^2 + 2*sigma_q^2))
		uint32_t p8SplitRecoveries = 0;    // M9: blobs recovered via P8 NVOF split or high-SNR border erosion
		uint32_t largeBallNvofAccepted = 0;// M9: near balls (> kMaxMinorAxisFrac) accepted via circularity + P2 NVOF support
		uint32_t subQuadTriggeredCells = 0;// Det-M1: 4x4 cells triggered by Bonferroni 2x2 sub-quad matched filter
		uint32_t dirStreakTriggeredCells = 0; // Wave-2: 4x4 cells triggered by Bonferroni 4-sample directional line filter

		void Clear()
		{
			blobCount = 0;
			droppedBlobs = 0;
			activeCells = 0;
			effectiveMaxActiveCells = kMaxActiveCells;
			abstainReason = AbstainReason::None;
			madNonZeroSamples = 0;
			madFellBackToQuant = false;
			clutterOverflow = false;
			chromaUsed = false;
			causalMode = false;
			usedCameraFallback = false;
			usedNoiseStandIn = false;
			noiseSigmaEst = 0.0f;
			p8SplitRecoveries = 0;
			largeBallNvofAccepted = 0;
			subQuadTriggeredCells = 0;
			dirStreakTriggeredCells = 0;
		}
	};

	// Caller-owned scratch workspace so steady-state frame processing performs zero heap allocations.
	struct ResidualWorkspace
	{
		std::vector<float> diffMinus;
		std::vector<float> signedResY;
		std::vector<float> zMapY;
		std::vector<float> sigmaDiffY;
		std::vector<float> bilinErrY;
		std::vector<float> refGradY;
		std::vector<float> signedResCb;
		std::vector<float> signedResCr;
		std::vector<float> bilinErrCb;
		std::vector<float> bilinErrCr;
		std::vector<float> refGradCb;
		std::vector<float> refGradCr;
		std::vector<float> chi2Map;
		std::vector<float> bgLuma;
		std::vector<uint8_t> sampleMask;       // Bit 0: valid, Bit 1: seed, Bit 2: grow, Bit 3: overlay, Bit 4: water, Bit 5: nearLargeObj
		std::vector<uint8_t> visited;
		std::vector<CellDescriptor> cells;
		std::vector<uint32_t> activeCellIndices;
		std::vector<uint8_t> largeObjectBlocks;
		std::vector<uint8_t> largeObjectBorderBlocks; // M9: outer 1-block boundary of large components with genuine interior (high-SNR ball recovery)
		std::vector<uint8_t> p8SplitBlocks;           // M9: small Object blocks split off from a large Object via P7 NVOF velocity/angle discontinuity
		std::vector<uint8_t> nearLargeObjectBlocks;
		std::vector<uint8_t> anyObjectContactBlocks;
		std::vector<int> bfsQueue;
		std::vector<int> componentIndices;
		std::vector<float> madScratch;
		std::vector<float> madScratchCb;
		std::vector<float> madScratchCr;
		std::vector<BlobCandidate> candidateScratch;
		std::vector<uint8_t> cellPopulated;    // Sparse GPU extraction: 1 if 4x4 cell was populated on-demand this frame
		std::vector<uint32_t> populatedCells;  // Sparse GPU extraction: list of populated cells to clean at frame end
		bool gpuSparseClean = false;           // True only when sampleMask/visited/cellPopulated are all-zero outside active cells

		// Cached packed GpuGuardBits grid + reusable BFS scratch (M5-B: eliminates per-frame allocs & redundant BFS).
		std::vector<uint32_t> cachedGuardGrid;
		std::vector<uint8_t> cachedGuardLabels;
		std::vector<uint8_t> cachedGuardExcluded;
		std::vector<float> cachedGuardWater;
		std::vector<float> cachedGuardP7ResX;
		std::vector<float> cachedGuardP7ResY;
		std::vector<uint8_t> guardVisited;
		std::vector<uint8_t> guardLargeObj;
		std::vector<int> guardBfsQueue;
		std::vector<int> guardCompIndices;
		int cachedGuardW = 0;
		int cachedGuardH = 0;
		double cachedGuardBlockSrcPx = 0.0;
		double cachedGuardPicH = 0.0;
		double cachedGuardMaxMinorFrac = 0.0;
		int cachedGuardP7W = 0;
		int cachedGuardP7H = 0;
		double cachedGuardP7BlockSrcPx = 0.0;
		float cachedGuardP7AbsThresholdPx = 0.0f;
		double cachedGuardCamSigmaPx = 0.0;
		bool cachedGuardValid = false;
		bool cachedGuardHasLabels = false;
		bool cachedGuardHasExcluded = false;
		bool cachedGuardHasWater = false;
		bool cachedGuardHasP7Flow = false;
		bool cachedGuardP8Split = false;

		// Pre-allocated coarse-pyramid scratch buffers & L1-cached fine samples for M7-1/M8 2-DOF fast-pan fallback (zero steady-state allocs).
		struct FinePanSample
		{
			int x = 0;
			int y = 0;
			float valA = 0.0f;
		};
		std::vector<float> panCoarseA;
		std::vector<float> panCoarseB;
		std::vector<float> panMidA;
		std::vector<float> panMidB;
		std::vector<FinePanSample> panFineSamples;

		void Reserve(int width, int height, int guardGridW = 0, int guardGridH = 0);
	};

	// ---------------------------------------------------------------------------------------------------------------------
	// TEST / EVALUATION CAMERA STAND-IN (owner ruling 2026-11-28, audit H2). NOT a production camera source.
	// A private 2-DOF translation search over the working luma. Production uses ONLY the shared camera product (P7, see
	// FastObjectSharedCamera.h) and honours its "unusable" verdict (Stage A abstains, NoUsableCamera, visible in the status).
	// These functions do nothing unless Config::evaluationCameraStandIn is set (default OFF); every pair they fill is flagged.
	// ---------------------------------------------------------------------------------------------------------------------
	// Result of the evaluation-only 2-DOF global translation stand-in.
	struct FastPanCameraFallbackResult
	{
		bool prevRecovered = false;
		bool nextRecovered = false;
		CameraModel::Params camPrevToCur;
		CameraModel::Params camCurToNext;
		double camSigmaPx = 0.0;
		double prevMadRatio = 1.0; // madComp / madSpatial (accepted only when <= 0.25)
		double nextMadRatio = 1.0;
	};

	// Estimates missing prev->cur and/or cur->next 2-DOF global camera translation on coarse-to-fine luma pyramids
	// when upstream P7 dropped (!camPrevUsable || !camNextUsable). Strictly gated by residual-to-spatial-contrast
	// coherence (<= 0.25), pan improvement (<= 0.5x zero-shift MAD), and peak uniqueness (<= 0.85x ring MAD) so
	// waterfalls, film grain, and chaotic crowd pans cleanly return false (0.000 false locks/sec).
	bool EstimateFastPanCameraFallback(
		const Config& cfg,
		const ResidualInput& in,
		ResidualWorkspace& ws,
		FastPanCameraFallbackResult& out);

	// Convenience helper (EVALUATION ONLY): if cfg.evaluationCameraStandIn && !inOut.sceneDiscontinuity
	// and either camera is unusable, fills the missing pair(s) in-place and sets *outUsedFallback = true when recovered.
	bool ApplyFastPanCameraFallback(
		const Config& cfg,
		ResidualInput& inOut,
		ResidualWorkspace& ws,
		bool* outUsedFallback = nullptr);

	// M9 shared parity helper: returns true when two adjacent P8 Label::Object blocks exhibit a statistically
	// significant P7 NVOF velocity or angle discontinuity (e.g., a fast ball leaving a player's foot or stick).
	inline bool P8NvofEdgeDiscontinuous(
		const ResidualInput& in,
		int bxA, int byA,
		int bxB, int byB)
	{
		if (!in.p7BlockResX || !in.p7BlockResY || in.p7GridW <= 0 || in.p7GridH <= 0 || !(in.p7BlockSrcPx > 0.0))
			return false;
		auto fetchRes = [&](int gbx, int gby, double& rx, double& ry) -> bool
		{
			int px = gbx;
			int py = gby;
			if (in.p7GridW != in.guardGridW || in.p7GridH != in.guardGridH || in.p7BlockSrcPx != in.guardBlockSrcPx)
			{
				const double sx = (static_cast<double>(gbx) + 0.5) * in.guardBlockSrcPx;
				const double sy = (static_cast<double>(gby) + 0.5) * in.guardBlockSrcPx;
				px = std::min(std::max(static_cast<int>(std::floor(sx / in.p7BlockSrcPx)), 0), in.p7GridW - 1);
				py = std::min(std::max(static_cast<int>(std::floor(sy / in.p7BlockSrcPx)), 0), in.p7GridH - 1);
			}
			if (px < 0 || px >= in.p7GridW || py < 0 || py >= in.p7GridH)
				return false;
			const size_t idx = static_cast<size_t>(py) * static_cast<size_t>(in.p7GridW) + static_cast<size_t>(px);
			rx = static_cast<double>(in.p7BlockResX[idx]);
			ry = static_cast<double>(in.p7BlockResY[idx]);
			return CameraModel::IsFiniteBits(rx) && CameraModel::IsFiniteBits(ry);
		};
		double rxA = 0.0, ryA = 0.0, rxB = 0.0, ryB = 0.0;
		if (!fetchRes(bxA, byA, rxA, ryA) || !fetchRes(bxB, byB, rxB, ryB))
			return false;

		const double vFloor = std::fmax(
			(in.p7AbsThresholdPx > 0.0f && CameraModel::IsFiniteBits(in.p7AbsThresholdPx)) ? static_cast<double>(in.p7AbsThresholdPx) : 0.0,
			std::fmax(3.0 * std::fmax(0.0, in.camSigmaPx), 1.0));
		const double spdA = std::hypot(rxA, ryA);
		const double spdB = std::hypot(rxB, ryB);
		const double maxSpd = std::fmax(spdA, spdB);
		const double diff = std::hypot(rxA - rxB, ryA - ryB);
		if (diff > std::fmax(2.0 * vFloor, 0.5 * maxSpd))
			return true;
		if (spdA > vFloor && spdB > vFloor)
		{
			const double dot = rxA * rxB + ryA * ryB;
			if (dot < kP8AngleSplitCos * spdA * spdB)
				return true;
		}
		return false;
	}

	// M9 shared parity helper: samples shared P7 NVOF displacement (model + res) and camera-relative residual speed
	// across the blob's source bounding box (picking the strongest non-excluded outlier block overlapping the blob,
	// or the centroid block when all blocks are quiet).
	inline bool SampleSharedP7FlowAt(
		const ResidualInput& in,
		double centX, double centY,
		const CameraModel::Rect& maskBox,
		float& outDispX, float& outDispY, float& outResSpeedPx)
	{
		outDispX = 0.0f;
		outDispY = 0.0f;
		outResSpeedPx = 0.0f;
		if (!in.p7BlockResX || !in.p7BlockResY || in.p7GridW <= 0 || in.p7GridH <= 0 || !(in.p7BlockSrcPx > 0.0))
			return false;
		const double invBlk = 1.0 / in.p7BlockSrcPx;
		int bx0 = std::min(std::max(static_cast<int>(std::floor(static_cast<double>(maskBox.left) * invBlk)), 0), in.p7GridW - 1);
		int bx1 = std::min(std::max(static_cast<int>(std::floor(std::fmax(static_cast<double>(maskBox.right) - 0.5, static_cast<double>(maskBox.left)) * invBlk)), 0), in.p7GridW - 1);
		int by0 = std::min(std::max(static_cast<int>(std::floor(static_cast<double>(maskBox.top) * invBlk)), 0), in.p7GridH - 1);
		int by1 = std::min(std::max(static_cast<int>(std::floor(std::fmax(static_cast<double>(maskBox.bottom) - 0.5, static_cast<double>(maskBox.top)) * invBlk)), 0), in.p7GridH - 1);
		if (maskBox.Empty())
		{
			bx0 = bx1 = std::min(std::max(static_cast<int>(std::floor(centX * invBlk)), 0), in.p7GridW - 1);
			by0 = by1 = std::min(std::max(static_cast<int>(std::floor(centY * invBlk)), 0), in.p7GridH - 1);
		}
		bool found = false;
		double bestSpd = -1.0;
		double bestDx = 0.0, bestDy = 0.0;
		for (int by = by0; by <= by1; ++by)
		{
			for (int bx = bx0; bx <= bx1; ++bx)
			{
				const size_t idx = static_cast<size_t>(by) * static_cast<size_t>(in.p7GridW) + static_cast<size_t>(bx);
				if (in.p7BlockExcluded && in.p7BlockExcluded[idx] != 0u)
					continue;
				const double rx = static_cast<double>(in.p7BlockResX[idx]);
				const double ry = static_cast<double>(in.p7BlockResY[idx]);
				if (!CameraModel::IsFiniteBits(rx) || !CameraModel::IsFiniteBits(ry))
					continue;
				double mx = 0.0, my = 0.0;
				if (in.p7BlockModelX && in.p7BlockModelY)
				{
					mx = static_cast<double>(in.p7BlockModelX[idx]);
					my = static_cast<double>(in.p7BlockModelY[idx]);
					if (!CameraModel::IsFiniteBits(mx) || !CameraModel::IsFiniteBits(my))
					{
						mx = 0.0;
						my = 0.0;
					}
				}
				const double spd = std::hypot(rx, ry);
				if (!found || spd > bestSpd)
				{
					found = true;
					bestSpd = spd;
					bestDx = mx + rx;
					bestDy = my + ry;
				}
			}
		}
		if (!found)
			return false;
		outDispX = static_cast<float>(bestDx);
		outDispY = static_cast<float>(bestDy);
		outResSpeedPx = static_cast<float>(bestSpd);
		return true;
	}

	// M9 shared parity helper: derived blob compactness in [0, 1] combining second-moment axis ratio
	// sqrt(lambda2 / lambda1) and capsule area fill ratio areaSrc / (pi * r^2 + 2 * r * L).
	inline double ComputeBlobCircularity(double areaSrcPx2, double lambda1, double lambda2, double rEst, double lEst)
	{
		if (!(areaSrcPx2 > 0.0) || !(lambda1 > 1e-12) || !(rEst > 0.0))
			return 0.0;
		const double axisRatio = std::sqrt(std::fmax(0.0, lambda2) / lambda1);
		const double expectedArea = kPi * rEst * rEst + 2.0 * rEst * std::fmax(0.0, lEst);
		const double fillRatio = (expectedArea > 1e-6) ? std::fmin(1.0, areaSrcPx2 / expectedArea) : 0.0;
		return std::fmin(1.0, std::fmax(0.0, std::fmin(axisRatio, fillRatio)));
	}

	inline double LargeBallNvofSpeedFloorPx(const ResidualInput& in)
	{
		const double p7Abs = (in.p7AbsThresholdPx > 0.0f && CameraModel::IsFiniteBits(in.p7AbsThresholdPx))
			? static_cast<double>(in.p7AbsThresholdPx)
			: 0.0;
		return std::fmax(p7Abs, std::fmax(3.0 * std::fmax(0.0, in.camSigmaPx), 1.0));
	}

	inline uint16_t DirChordsForLocalXY(int lx, int ly)
	{
		uint16_t m = static_cast<uint16_t>((1u << ly) | (1u << (4 + lx)));
		if (lx == ly)
			m |= static_cast<uint16_t>(1u << 8);
		if (lx + ly == 3)
			m |= static_cast<uint16_t>(1u << 9);
		return m;
	}

	inline void ApplyCapsuleTruncationDebias(
		double rEstIn,
		double lEst,
		double peakSnr,
		double minCompSnr,
		double growSigma,
		double& outREst,
		double& outFluxRestore)
	{
		outREst = rEstIn;
		outFluxRestore = 1.0;
		if (lEst > rEstIn * kElongationRatioMin && peakSnr > 1e-6 && minCompSnr > 0.0 && minCompSnr < peakSnr)
		{
			const double effThr = (std::min)(minCompSnr, growSigma);
			const double tauRel = effThr / peakSnr;
			if (tauRel > 0.35)
			{
				double varRatio = 1.0;
				double fluxRatio = 1.0;
				CapsuleTruncationMoments(tauRel, varRatio, fluxRatio);
				outREst = rEstIn / std::sqrt(varRatio);
				outFluxRestore = 1.0 / fluxRatio;
			}
		}
	}

	// Runs Stage A on a 3-frame triplet. Deterministic, fixed scan order, zero static state.
	// Returns true if Stage A executed (even when 0 blobs found); returns false on hard abstain
	// (invalid input, scene discontinuity, unusable camera, or clutter overflow).
	bool DetectFastObjectBlobs(
		const Config& cfg,
		const ResidualInput& in,
		ResidualWorkspace& ws,
		ResidualOutput& out);
}
