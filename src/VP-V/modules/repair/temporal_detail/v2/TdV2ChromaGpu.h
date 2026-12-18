// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 — SOTA #3: Fused RG32F GPU Coded-Grid Chroma Fusion Compute Pipeline
// Modular header (zero bloat in TdV2Gpu.h) operating on packed RG32F (Cb, Cr) at the exact coded
// chroma grid (cW x cH):
//   - 4:2:0 coded -> 1/2 x 1/2 = 1/4 luma pixels (~0.3 ms on RTX 3090, ~0.8 ms on RTX 3050 Ti)
//   - 4:2:2 coded -> 1/2 x 1   = 1/2 luma pixels (never discards vertical chroma!)
//   - 4:4:4 / RGB -> 1 x 1     = full resolution (never discards true 4:4:4 chroma!)
//   - Exact identity (0 reduction dispatches) when coded == delivered on YUV RG32F!
//
// Compute passes (strictly FP32 RG32F / RGBA32F, zero FP16):
//   - Pass C0 (optional): Sited coded-grid reduction (YUV RG32F or RGB RGBA32F via U26 LumaCoeff)
//   - Pass C1: Packed RG32F LDS bicubic warp with scaled luma motion + separable U2 BandFromBase L / M / H split
//   - Pass C2: 2-stage LDS cell stats + Chan-Pebay merge + closed-form w* = C^-1 c solve on Cb & Cr
//              with 3-sigma Huber gate, Pass-1 face mask, LOW-3 rack-focus/bokeh veto, and H9 missing-motion skip
//   - Pass C3/C4: Coded-grid blend + Parseval pixel bound + fused LDS Layer-4 TdGuardPort grain-preserving
//                 signed-delta output -> feeds directly into zero-copy GPU chroma delta apply (zero CPU roundtrip!)
//
// Shared ScratchArena: distinct scope kChromaArenaScope = 0x0403, owner "temporal_detail_v2_chroma", Tier::T1.
// Any arena shortage fails visibly (scratchShort = true, StandInKind::GpuScratchShortage, ZERO silent private fallback!).
// Declarations in TdV2ChromaGpu.h; shader strings and implementations in TdV2ChromaGpu.cpp. C++14/17, no Windows headers.
#pragma once

#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace TdV2
{
namespace Gpu
{
	// Distinct ScratchArena scope and owner name for TD v2 GPU chroma compute passes.
	constexpr uint16_t kChromaArenaScope = 0x0403;
	constexpr const char* kChromaArenaOwner = "temporal_detail_v2_chroma";

	// Maximum simultaneous chroma references fused on GPU (prevPeak, nextPeak, optional 3rd ref).
	constexpr int kMaxChromaGpuRefs = 3;

	namespace ChromaShaders
	{
		const std::string& CachedChromaBandTapsHeader();
		const std::string& CachedChromaHalfBaseTapHeader();
		std::string BuildChromaBandTapsHeader();
		std::string BuildChromaHalfBaseTapHeader();
		extern const char* const kChromaLFetchHelper;
		extern const char* const kSitedCoordHelpers;

		// ---- PASS C0: Sited Reduction of Delivered YUV (RG32F) or RGB (RGBA32F) -> Coded Grid (RG32F) ----
		extern const char* const kPassChromaReduceHeader;
		extern const char* const kPassChromaReduce;

		// ---- PASS C1A: Packed RG32F LDS Bicubic Warp with Scaled Luma Motion Vectors ----
		extern const char* const kPassChromaWarpHeader;
		extern const char* const kPassChromaWarp;

		// ---- PASS C1B & C1C: Packed RG32F Separable U2 BandFromBase L/M/H Split (Cb & Cr in ONE pass pair!) ----
		extern const char* const kPassChromaBandHHeader;
		extern const char* const kPassChromaBandH;
		extern const char* const kPassChromaBandVHeader;
		extern const char* const kPassChromaBandV;

		// ---- PASS C1-OPT3 (SC-07): Half-Res Chroma L + Full-Coded-Res M/H (1-pass 2D LDS G_fine + 2x2 downsample -> 1-pass 2D LDS half-L) ----
		extern const char* const kPassChromaFineDownHeader;
		extern const char* const kPassChromaFineDown;
		extern const char* const kPassChromaHalfL2DHeader;
		extern const char* const kPassChromaHalfL2D;
		// ---- F3 Lean Chroma: Fused Warp + G_fine + 2x2 Downsample (eliminates c1_warp + warpedUv DRAM traffic in halfChromaL!) ----
		extern const char* const kPassChromaWarpFineDownHeader;
		extern const char* const kPassChromaWarpFineDownPart1;
		extern const char* const kPassChromaWarpFineDownPart2;
		const std::string& CachedPassChromaWarpFineDownBody();

		// ---- PASS C1B/C1C (Branch A Unidentified): Exact Separable Coarse-Only Blur (sigma = 32 luma px, M = H = 0) ----
		extern const char* const kPassChromaCoarseH;
		extern const char* const kPassChromaCoarseV;

		// ---- PASS C1-FOCUS (Milestone 2B): Standalone Chroma Focus & Bokeh Map (skipped when Luma's focus map is reused!) ----
		extern const char* const kPassChromaFocusEvalHeader;
		extern const char* const kPassChromaFocusEval;

		// ---- PASS C2A: Coalesced 8x8 (64-thread) Parallel 6-Slice Chan-Pebay Reduction for Cb & Cr Simultaneously ----
		extern const char* const kPassChromaCellStatsHeader;
		extern const char* const kPassChromaCellStatsPart1;
		extern const char* const kPassChromaCellStatsPart1b;
		extern const char* const kPassChromaCellStatsPart2a;
		extern const char* const kPassChromaCellStatsPart2b;
		const std::string& CachedPassChromaCellStatsBody();
		std::string BuildPassChromaCellStatsBody();

		// ---- PROD-GPU-BUG-18: Exact Unsplit Chroma Projection-IR Helper (1:1 with CPU TdV2Chroma.h:3697-3722) ----
		extern const char* const kChromaProjIrHelpers;

		// ---- PASS C2EB-PREP (PROD-GPU-BUG-1 / PROD-GPU-BUG-4 / PROD-GPU-BUG-5 / PROD-GPU-BUG-18): Per-Cell Band-Pooled Chroma c_IV Prep ----
		extern const char* const kPassChromaEbPriorPrepPart1;
		extern const char* const kPassChromaEbPriorPrepPart2;
		const std::string& CachedPassChromaEbPriorPrepBody();
		std::string BuildPassChromaEbPriorPrepBody();

		// ---- PASS C2EB-REDUCE (OPT-4): Parallel (6 x 2) 1-Slice-Per-WG 4-Pass 8-Bit IEEE-754 Radix Exact Median + tau^2 ----
		extern const char* const kPassChromaEbPriorHeader;
		extern const char* const kPassChromaEbPriorReduce;

		// ---- PASS C2B: Chan-Pebay Merge + Blind A1/A2/A2e/A3 + EB Shrinkage + Active-Set Solve (Cb & Cr) ----
		extern const char* const kPassChromaMergeSolvePart1;
		extern const char* const kPassChromaMergeSolvePart2a;
		extern const char* const kPassChromaMergeSolvePart2b;
		extern const char* const kPassChromaMergeSolvePart3;
		const std::string& CachedPassChromaMergeSolveBody();
		std::string BuildPassChromaMergeSolveBody();

		// ---- PASS C3: Coded-Grid Chroma Blend + 3-Sigma Per-Corner Huber + Parseval Pixel Bound ----
		extern const char* const kPassChromaBlendHeader;
		extern const char* const kPassChromaBlendBoundPart1;
		extern const char* const kPassChromaBlendBoundPart2;
		const std::string& CachedPassChromaBlendBoundBody();
		std::string BuildPassChromaBlendBoundBody();

		// ---- PASS C4: Fused Layer-4 TdGuardPort Grain-Preserving Signed-Delta Output (Cb & Cr in ONE pass!) ----
		extern const char* const kPassChromaGuardHeader;
		extern const char* const kPassChromaGuardPart1;
		extern const char* const kPassChromaGuardPart2;
		const std::string& CachedPassChromaGuardBody();
		std::string BuildPassChromaGuardBody();
		// ---- F3 Lean Chroma: 4-Quadrant 16x16 C4 (4 8x8 cells/WG, 22x22 shared halo, LDS <= 20,656 B!) ----
		extern const char* const kPassChromaGuard4QuadHeader;
		extern const char* const kPassChromaGuard4QuadPart1;
		extern const char* const kPassChromaGuard4QuadPart2;
		const std::string& CachedPassChromaGuard4QuadBody();

		// ---- PASS C4B (L-3 / CHR-MEDIUM-1): Bilinear Smooth Layer-4 Add-Back Apply on Coded Chroma Grid ----
		extern const char* const kPassChromaSmoothGuard;
		extern const char* const kPassChromaDilateGuard;

		// ---- PASS C4-LM-ONLY (Pass 4 SC-11 realTimeLmOnly): Ultra-light 0-LDS L+M apply skipping Layer-4 blur & smooth guard ----
		extern const char* const kPassChromaApplyLmOnly;

		// ---- HIGH-NEW-01 (SC-12): Ultra-light cell non-finite & diagnostic reduction when leanLumaReuseGpu skips C2A/C2EB/C2B ----
		extern const char* const kPassChromaLeanDiagHeader;
		extern const char* const kPassChromaLeanDiag;

		// ---- HIGH-NEW-01: Compact 2-Texel (8-Float / 32-Byte) Live Zero-Copy Chroma GPU Counter Summary Reduction ----
		extern const char* const kPassChromaCounterSummaryHeader;
		extern const char* const kPassChromaCounterSummary;

		// ---- P-TD2 D1: GPU mirror of the CPU CHR-HIGH-4 anchor held-out veto (Cb only, like the CPU) + its cell counter ----
		extern const char* const kPassChromaAnchorVetoHeader;
		extern const char* const kPassChromaAnchorVeto;
		extern const char* const kPassChromaAnchorVetoCountHeader;
		extern const char* const kPassChromaAnchorVetoCount;

		// ---- Pillar-2 Speedup #2 + BLOCKER-2: 100% GPU-Resident 32-Slot Chroma Rolling-Median A2ePriorHistory ----
		extern const char* const kPassChromaEbHistoryUpdate;
	} // namespace ChromaShaders

	// ---- Zero-Copy GPU Chroma Fusion Input / Output ----
	struct ChromaGpuRefInput
	{
		pl_tex cleanUvTex = nullptr;             // Grain-free reference chroma: cW x cH RG32F (or dW x dH RG32F / RGBA32F RGB)
		const CellMotionField* lumaMotion = nullptr;
		bool isExactCopyOfCurrent = false;
		Homography3x3 cameraHomography;          // Optional P7 3x3 camera homography (sited coded->luma->H->coded on Camera cells)
		bool hasCameraHomography = false;        // Pass 4 convenience mirror of cameraHomography.valid
		int frameSpan = 1;                       // Pass 4 frame separation |t_cur - t_ref| for per-frame speed normalization
		uint64_t cleanSeq = 0;                   // Optional source sequence of cleanUvTex for anchor deduplication across ring slots
		bool hasCleanSeq = false;

		void SetCleanSeq(uint64_t seq) { cleanSeq = seq; hasCleanSeq = true; }
		bool HasCameraHomography() const { return hasCameraHomography || cameraHomography.valid; }
		Homography3x3 ResolvedCameraHomography() const
		{
			Homography3x3 out = cameraHomography;
			if (hasCameraHomography) out.valid = true;
			return out;
		}
		void SetCameraHomography(const double h[9], bool valid = true)
		{
			cameraHomography = Homography3x3::FromRowMajor9(h, valid);
			hasCameraHomography = cameraHomography.valid;
		}
		void SetCameraHomography(const float h[9], bool valid = true)
		{
			cameraHomography = Homography3x3::FromRowMajor9(h, valid);
			hasCameraHomography = cameraHomography.valid;
		}
		void SetCameraHomography(const std::array<double, 9>& h, bool valid = true)
		{
			cameraHomography = Homography3x3::FromRowMajor9(h, valid);
			hasCameraHomography = cameraHomography.valid;
		}
	};
	using ChromaGpuReferenceInput = ChromaGpuRefInput;

	struct ChromaGpuInput
	{
		uint64_t seq = 0;
		int lumaW = 0;
		int lumaH = 0;
		DeliveredChromaFormat deliveredFormat = DeliveredChromaFormat::Yuv420;
		ChromaSubsampling codedSubsampling = ChromaSubsampling::Yuv420;
		ChromaGridStatus gridStatus = ChromaGridStatus::Identified;
		SitingSpec siting = SitingSpec::Left();
		YCbCrMatrixSpec matrix = YCbCrMatrixSpec::Bt709();
		ActiveRect activeRect;

		// Received chroma texture: dW x dH RG32F/RG16 (YUV) or dW x dH RGBA32F (RGB).
		pl_tex receivedTex = nullptr;
		// Optional grain-free clean chroma texture (cW x cH or dW x dH RG32F/RG16; null => uses receivedTex).
		pl_tex cleanUvTex = nullptr;
		bool hasCleanSplit = false;
		// F2 Native 16-bit Stage-4 bridge scale (1.0 for code-domain RG32F; affine Native16BridgeCodeScale for P10c RG16 clean/refs).
		double inputCodeScale = 1.0;
		// PROD-03: true => (v - TD_NATIVE16_ZERO_NORM) * inputCodeScale; false => pure v * inputCodeScale.
		bool inputCodeAffine = true;
		// PROD-03: <=0 inherits inputCodeScale; >0 => lossless pure v * receivedInputCodeScale on receivedTex.
		double receivedInputCodeScale = 0.0;

		ChromaGpuRefInput prevPeak;
		ChromaGpuRefInput nextPeak;

		// Optional pre-packed GPU motion, cell prior, and Pass-1 face mask (ZERO CPU upload when provided!).
		// cellPriorTex: cw x ch RG32F or RGBA32F (retainedGrainVarCb, focusBits[bit0=rackFocus,bit1=bokeh],
		//               optional .z = cellStepScale [default 1.0], optional .w = retainedGrainVarCr [default .x]).
		pl_tex motionVecTex = nullptr;
		pl_tex motionMetaTex = nullptr;
		uint8_t motionMetaFbSlotMask = 0x7u;     // Bitmask of motion slots 0..2 carrying real FB error in prepacked RGBA32F motionMetaTex.w
		pl_tex cellPriorTex = nullptr;
		pl_tex faceMaskTex = nullptr;
		pl_tex fastObjectMaskTex = nullptr;      // Pass 4 optional per-cell hard-0 fast-object mask (cw x ch R32F)

		// Optional CPU fallback vectors when corresponding GPU textures above are null.
		std::vector<double> retainedGrainVarCb;
		std::vector<double> retainedGrainVarCr;
		std::vector<double> cellStepScale;
		const std::vector<uint8_t>* explicitFocusChangeCells = nullptr;
		const std::vector<uint8_t>* explicitDefocusedCells = nullptr;
		const std::vector<uint8_t>* faceMask = nullptr;
		const std::vector<uint8_t>* fastObjectMask = nullptr; // Pass 4 optional per-cell (cw * ch) hard-0 fast-object veto hook

		// Coding step prior (1:1 parity with TdV2ChromaEngine).
		bool hasStepPrior = false;
		bool transformIdentified8x8 = false;
		double estimatedStepDelta = 0.0;
		double deadZonePhi = kDeadZonePhiInter;
		double zeroCoeffFraction = 0.0;
		bool isCutOrSpanInvalid = false;
		double fadeKeep = 1.0;                   // Upstream U7 gradual retention keep in [0, 1] (default 1.0 = bit-identical; <=0 or NaN closes delta to 0)
		bool isFlash = false;                    // s3.5 P4 1-frame flash/strobe: preserve anchor untouched & abstain K=0
		bool isResync = false;                   // s3.5 VpIndicator discontinuity/seek: cold-start flush WITHOUT seeding frame 0
		bool isPulldownRepeat = false;           // s3.5 3:2 pulldown repeat: do NOT advance anchor age or double-write anchor
		bool isAnchorFrame = false;              // Confirmed keyframe peak for Pass 3C persistent GPU chroma anchor bank
		bool hasAnchorMotion = false;            // H2: Optional composed motion from current frame -> persistent GPU chroma anchor bank
		const CellMotionField* anchorLumaMotion = nullptr;
		Homography3x3 anchorCameraHomography;
		int anchorFrameSpan = 1;                 // Pass 4 frame separation for anchor motion normalization
		PsdShape psdShape;                       // Optional P10g grain PSD shape multipliers (default 1.0 white-noise identity)

		// Optional precomputed luma cell weights, diagonal variance, and motion-gate textures (3*cw x ch RGBA32F) for Plan 6.6 + Pass 3A:
		//   - lumaCellWeightsTex + lumaCellDiagCTex + cfg_.enableLeanChromaLumaReuse => skips C2A / C2EB / C2B completely!
		//   - lumaMotionGateTex => directly reuses Luma's motionGate and skips c1_motion_gate completely!
		pl_tex lumaCellWeightsTex = nullptr;
		pl_tex lumaCellDiagCTex = nullptr;
		pl_tex lumaMotionGateTex = nullptr;
		// Milestone 2B: Optional Luma-exported focus map (cw x ch RGBA32F: .x=focusChange, .y=bokehFocusConf,
		// .z=isDefocused, .w=nonFinite) — skips private td_v2_c1_focus_eval pass + c2a auto-focus completely!
		pl_tex lumaFocusMapTex = nullptr;
		// Optional CPU fallback spans when lumaFocusMapTex is null:
		const std::vector<double>* p11FocusConfidence = nullptr;
		const std::vector<uint32_t>* lumaFocusChangeCells = nullptr;
		const std::vector<double>* lumaBokehFocusConf = nullptr;
		const RefRole* lumaRefRoles = nullptr;
		int lumaActiveRefCount = 0;
		QualityPattern::FrameRole frameRole = QualityPattern::FrameRole::Unknown;
	};

	struct ChromaGpuOutput
	{
		// Signed coded-grid chroma delta output (cW x cH RG32F, storable — required when Mode != Off).
		pl_tex outCodedDeltaTex = nullptr;

		// Optional zero-copy delivered apply outputs (ZERO CPU roundtrip in live playback!):
		//   YUV: outDeliveredUvTex (dW x dH RGBA32F: .xy = outCb/Cr, .z = diagFlags)
		//   RGB: outDeliveredRgbTex (dW x dH RGBA32F: .xyz = unclipped RGB, .w = diagFlags)
		//   Optional outDeliveredDeltaTex (dW x dH RG32F)
		pl_tex outDeliveredUvTex = nullptr;
		pl_tex outDeliveredRgbTex = nullptr;
		pl_tex outDeliveredDeltaTex = nullptr;

		bool readbackCellDiagnostics = false;

		int cellsW = 0;
		int cellsH = 0;
		int codedW = 0;
		int codedH = 0;
		size_t activeRefCount = 0;
		int dispatchCount = 0;
		size_t guardViolationCells = 0;
		size_t guardUnreachableCells = 0; // P-TD C6: cells whose 0.98 energy bar add-back cannot reach (f = 1, visible)
		size_t anchorHeldOutVetoCells = 0; // P-TD2 D1: anchor-ref cells vetoed by the CHR-HIGH-4 held-out structure check
		size_t focusVetoCells = 0;
		size_t faceMaskedCells = 0;
		size_t nonFiniteCells = 0;
		size_t a2InvalidCells = 0;
		size_t singularCells = 0;
		size_t singleRefA2Cells = 0;
		size_t motionStandInRefs = 0;
		size_t borderBilinearPixels = 0;
		bool coarseBandOnly = false;
		bool usedHalfResChromaL = false;         // Pass 3A SC-07: true when half-res Chroma L band was active (M & H full coded res)
		bool usedNorm16ChromaL = false;          // Pass 3A SC-06: true when RG16 normalized integer Chroma L bands were used
		bool usedNorm16ChromaMH = false;         // HIGH-4: true when native RGBA16 UNORM Chroma MH bands were used (private scratch; ScratchArena stays RGBA32F until VpSkeleton::TexFormat::RGBA16 is added post-union merge)
		bool usedLeanLumaReuse = false;          // Pass 3A: true when lean chromaReuseLumaWeights skipped C2A/C2EB/C2B
		bool reusedLumaMotionGate = false;       // Pass 3A: true when Luma's motionGate skipped c1_motion_gate
		bool reusedLumaFocusMap = false;         // Milestone 2B: true when Luma's focus map skipped private td_v2_c1_focus_eval pass
		bool anchorReset = false;                // s3.5: hard cut / resync flushed GPU chroma anchor bank
		bool flashAbstained = false;             // s3.5: P4 flash abstained (K=0, anchor preserved)
		bool resyncReset = false;                // s3.5: cold-start resync flush (no frame-0 seed)
		bool fadeFrozenAnchor = false;           // s3.5: U7 fade froze GPU chroma anchor updates
		bool pulldownRepeatSkipped = false;      // s3.5: 3:2 pulldown repeat skipped anchor update
		bool realTimeLmOnlyActive = false;       // Pass 4 SC-11: true when realTimeLmOnly L+M tier skipped H & Layer-4
		size_t fastObjectMaskedCells = 0;        // Pass 4: cells vetoed by fastObjectMask
		// P-TD C8/C8b (owner 12-05 O2): no upstream split this frame.
		size_t noSplitCarrySkips = 0;            // carry/anchor/bank writes suppressed this frame
		bool noSplitFineBandUntouched = false;   // fine band left untouched (per-frame L+M-only behaviour)
		bool scratchShort = false;
		bool succeeded = false;
		std::string lastError;
	};

	struct ChromaGpuProcessResult
	{
		TdV2Plane outputCb;
		TdV2Plane outputCr;
		TdV2Plane outputR;
		TdV2Plane outputG;
		TdV2Plane outputB;
		TdV2Plane codedDeltaCb;
		TdV2Plane codedDeltaCr;
		TdV2Plane deliveredDeltaCb;
		TdV2Plane deliveredDeltaCr;

		int cellsW = 0;
		int cellsH = 0;
		int codedW = 0;
		int codedH = 0;
		size_t activeRefCount = 0;
		int dispatchCount = 0;
		size_t guardViolationCells = 0;
		size_t guardUnreachableCells = 0; // P-TD C6: cells whose 0.98 energy bar add-back cannot reach (f = 1, visible)
		size_t anchorHeldOutVetoCells = 0; // P-TD2 D1: anchor-ref cells vetoed by the CHR-HIGH-4 held-out structure check
		size_t focusVetoCells = 0;
		size_t faceMaskedCells = 0;
		size_t nonFiniteCells = 0;
		size_t a2InvalidCells = 0;
		size_t singularCells = 0;
		size_t singleRefA2Cells = 0;
		size_t motionStandInRefs = 0;
		size_t borderBilinearPixels = 0;
		bool coarseBandOnly = false;
		bool usedHalfResChromaL = false;         // Pass 3A SC-07: true when half-res Chroma L band was active (M & H full coded res)
		bool usedNorm16ChromaL = false;          // Pass 3A SC-06: true when RG16 normalized integer Chroma L bands were used
		bool usedNorm16ChromaMH = false;         // HIGH-4: true when native RGBA16 UNORM Chroma MH bands were used (private scratch; ScratchArena stays RGBA32F until VpSkeleton::TexFormat::RGBA16 is added post-union merge)
		bool usedLeanLumaReuse = false;          // Pass 3A: true when lean chromaReuseLumaWeights skipped C2A/C2EB/C2B
		bool reusedLumaMotionGate = false;       // Pass 3A: true when Luma's motionGate skipped c1_motion_gate
		bool reusedLumaFocusMap = false;         // Milestone 2B: true when Luma's focus map skipped private td_v2_c1_focus_eval pass
		bool anchorReset = false;                // s3.5: hard cut / resync flushed GPU chroma anchor bank
		bool flashAbstained = false;             // s3.5: P4 flash abstained (K=0, anchor preserved)
		bool resyncReset = false;                // s3.5: cold-start resync flush (no frame-0 seed)
		bool fadeFrozenAnchor = false;           // s3.5: U7 fade froze GPU chroma anchor updates
		bool pulldownRepeatSkipped = false;      // s3.5: 3:2 pulldown repeat skipped anchor update
		bool realTimeLmOnlyActive = false;       // Pass 4 SC-11: true when realTimeLmOnly L+M tier skipped H & Layer-4
		size_t fastObjectMaskedCells = 0;        // Pass 4: cells vetoed by fastObjectMask
		// P-TD C8/C8b (owner 12-05 O2): no upstream split this frame.
		size_t noSplitCarrySkips = 0;            // carry/anchor/bank writes suppressed this frame
		bool noSplitFineBandUntouched = false;   // fine band left untouched (per-frame L+M-only behaviour)
		bool scratchShort = false;
		bool succeeded = false;
		std::string lastError;
	};

	namespace ChromaGpuDetail
	{
		std::vector<VpSkeleton::ArenaRequest> BuildChromaArenaRequests(
			int lumaW, int lumaH, ChromaSubsampling codedSubsampling, int cellPx = kCanonicalBlockPx,
			bool includeReduceScratch = true);

		// OPUS-M1 (format-agnostic Unidentified): ScratchArena::Acquire matches TexShape by strict (w, h, fmt) equality,
		// so a format-agnostic Unidentified arena must include the deduplicated union of coded-grid shapes across all
		// possible delivered formats {Yuv420 (6 RG32F), Yuv422 (6 RG32F), Yuv444/Rgb444 (9 RG32F)} plus one shared cell-grid set.
		std::vector<VpSkeleton::ArenaRequest> BuildUnidentifiedAgnosticArenaRequests(
			int lumaW, int lumaH, int cellPx = kCanonicalBlockPx);

		// Pass 3A lean config-aware chroma arena requests (drops dead bandTmpCr 6->5 RGBA32F, supports SC-07 half-res L
		// and SC-06 RG16 norm16 L when enabled in RealTime; M & H stay 100% full coded resolution!).
		std::vector<VpSkeleton::ArenaRequest> BuildChromaArenaRequestsForConfig(
			int lumaW, int lumaH, ChromaSubsampling codedSubsampling, const Config& cfg,
			bool includeReduceScratch = true, bool coarseOnly = false,
			bool allowNorm16L = true, bool allowNorm16Mh = true);
	} // namespace ChromaGpuDetail

	// ---- Modular Fused RG32F GPU Coded-Grid Chroma Fusion Engine (SOTA #3) ----
	class TdV2ChromaGpuEngine
	{
	public:
		explicit TdV2ChromaGpuEngine(const Config& cfg = Config{})
			: cfg_(cfg)
		{
		}

		~TdV2ChromaGpuEngine() = default;
		TdV2ChromaGpuEngine(const TdV2ChromaGpuEngine&) = delete;
		TdV2ChromaGpuEngine& operator=(const TdV2ChromaGpuEngine&) = delete;

		void SetConfig(const Config& cfg)
		{
			const Config prev = cfg_;
			cfg_ = cfg;
			if (!cfg_.IsEnabled() || cfg.sourceBits != prev.sourceBits ||
			    cfg.cellPx != prev.cellPx || cfg.preset != prev.preset)
			{
				Reset();
				return;
			}
			if ((prev.enableAnchoredCarry && !cfg.enableAnchoredCarry) ||
			    (prev.enableDpbDetailBankV2 && !cfg.enableDpbDetailBankV2))
			{
				hasChromaAnchor_ = false;
				chromaAnchorSourceTex_ = nullptr;
				chromaAnchorSeq_ = 0;
				hasChromaAnchorSeq_ = false;
				chromaAnchorW_ = 0;
				chromaAnchorH_ = 0;
				chromaAnchorAge_ = 0;
				chromaAnchorLumaActive_ = ActiveRect{};
			}
		}
		const Config& GetConfig() const { return cfg_; }
		void Reset();
		bool HasChromaAnchor() const { return hasChromaAnchor_; }
		int ChromaAnchorAge() const { return chromaAnchorAge_; }

		void Release(pl_gpu gpu);

		// Advances internal ParamSsboPool generation at most once per unique host rendered frame.
		void BeginRenderFrame(uint64_t renderKey) noexcept
		{
			renderKeyArmed_ = true;
			armedRenderKey_ = renderKey;
			paramSsboPool_.BeginRenderFrame(renderKey);
		}

		uint64_t ParamSsboFrameGen() const noexcept { return paramSsboPool_.frameGen; }

		// Idle VRAM reclaim via shared FeatureTextureIdle::Releaser (releases persistent chroma anchor/EB/staging,
		// private scratch textures, and paramSsbo_ after idle hysteresis when TD is paused/disabled; Rule 4 visible counters).
		bool HasReleasableGpuResources() const;
		void SetIdleSettings(const FeatureTextureIdle::Settings& s) { idleReleaser_ = FeatureTextureIdle::Releaser(s); }
		bool TickIdle(pl_gpu gpu, bool active, double nowSeconds, bool memoryPressure = false)
		{
			const bool holdsTex = HasReleasableGpuResources();
			if (!active && gpu == nullptr)
				return false;
			if (idleReleaser_.Note(active, holdsTex, nowSeconds, memoryPressure))
			{
				Release(gpu);
				return true;
			}
			return false;
		}
		uint64_t IdleReleaseCount() const { return idleReleaser_.Releases(); }
		uint64_t IdleThrashBackoffs() const { return idleReleaser_.ThrashBackoffs(); }
		double IdleTimeoutSeconds() const { return idleReleaser_.IdleSeconds(); }

		uint64_t AllocatedPersistentVramBytes() const;

		// HIGH-4: Exact persistent VRAM budget for TdV2ChromaGpuEngine matching AllocatedPersistentVramBytes() 1:1
		// (chromaAnchorUvTex_, ebPriorTex_/ebPriorRawTex_/chEbHistTex_[2], ebScratchTex_, chProjIrTex_, optional readback & CPU staging).
		static uint64_t EstimatedPersistentVramBytes(
			int lumaW, int lumaH, ChromaSubsampling codedSubsampling, DeliveredChromaFormat deliveredFormat,
			const Config& cfg,
			bool includeCpuStaging = false,
			bool includeDiagnosticReadback = false,
			ChromaGridStatus gridStatus = ChromaGridStatus::Identified,
			bool includeFastObjectMask = false);

		const std::string& LastError() const { return lastError_; }
		uint64_t Failures() const { return failures_; }
		int LastDispatchCount() const { return lastDispatchCount_; }
		bool ScratchShort() const { return scratchShort_; }

		static std::vector<VpSkeleton::ArenaRequest> ArenaRequests(
			pl_gpu gpu, int lumaW, int lumaH, ChromaSubsampling codedSubsampling, int cellPx = kCanonicalBlockPx,
			ChromaGridStatus gridStatus = ChromaGridStatus::Identified);

		// TD-AUDIT-L2 + OPUS-M1: Format-aware ArenaRequests omits the 3 coded-grid reduction scratch textures (-47..190 MiB at 4K!)
		// whenever deliveredFormat is native YUV matching the effective coded grid, and sizes Unidentified grids for full delivered resolution.
		static std::vector<VpSkeleton::ArenaRequest> ArenaRequests(
			pl_gpu gpu, int lumaW, int lumaH, ChromaSubsampling codedSubsampling,
			DeliveredChromaFormat deliveredFormat, int cellPx = kCanonicalBlockPx,
			ChromaGridStatus gridStatus = ChromaGridStatus::Identified);

		static uint64_t EstimatedScratchVramBytes(
			int lumaW, int lumaH, ChromaSubsampling codedSubsampling, int cellPx = kCanonicalBlockPx,
			ChromaGridStatus gridStatus = ChromaGridStatus::Identified);

		static uint64_t EstimatedScratchVramBytesFor(
			int lumaW, int lumaH, ChromaSubsampling codedSubsampling,
			DeliveredChromaFormat deliveredFormat, int cellPx = kCanonicalBlockPx,
			ChromaGridStatus gridStatus = ChromaGridStatus::Identified);

		// Pass 3A lean config-aware chroma arena requests & VRAM estimation (5 RGBA32F without dead bandTmpCr + SC-06/SC-07).
		static std::vector<VpSkeleton::ArenaRequest> ArenaRequestsForConfig(
			pl_gpu gpu, int lumaW, int lumaH, ChromaSubsampling codedSubsampling,
			DeliveredChromaFormat deliveredFormat, const Config& cfg,
			ChromaGridStatus gridStatus = ChromaGridStatus::Identified);

		static uint64_t EstimatedScratchVramBytesForConfig(
			int lumaW, int lumaH, ChromaSubsampling codedSubsampling,
			DeliveredChromaFormat deliveredFormat, const Config& cfg,
			ChromaGridStatus gridStatus = ChromaGridStatus::Identified);

		// Zero-copy GPU-resident coded-grid chroma fusion (+ optional zero-copy delivered apply!).
		bool ProcessChromaGpu(
			pl_gpu gpu,
			pl_dispatch dispatch,
			const ChromaGpuInput& in,
			ChromaGpuOutput& out,
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena,
			StandInRegistry* standIns = nullptr);

		// WARP-testable CPU-plane wrapper routing strictly through ProcessChromaGpu (for direct parity testing!).
		ChromaGpuProcessResult ProcessChromaPlanes(
			pl_gpu gpu,
			pl_dispatch dispatch,
			const ChromaProcessInput& in,
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena,
			StandInRegistry* standIns = nullptr);

	private:
		struct ChromaScratchSet
		{
			pl_tex curL = nullptr;
			pl_tex refL[kMaxChromaGpuRefs] = {};
			pl_tex halfAreaTmp = nullptr;
			pl_tex warpedUv = nullptr;
			pl_tex codedDeltaRaw = nullptr;
			pl_tex reducedRec = nullptr;
			pl_tex reducedClean = nullptr;
			pl_tex reducedRef = nullptr;
			pl_tex curMH = nullptr;
			pl_tex refMH[kMaxChromaGpuRefs] = {};
			pl_tex bandTmpCb = nullptr;
			pl_tex refFlags[2] = {};
			pl_tex motionGate = nullptr;
			pl_tex weightsCb = nullptr;
			pl_tex weightsCr = nullptr;
			pl_tex diagCb = nullptr;
			pl_tex diagCr = nullptr;
			pl_tex statsCb = nullptr;
			pl_tex statsCr = nullptr;
			pl_tex ownGrain = nullptr;
			pl_tex warpDiag = nullptr;
			pl_tex diagFlags = nullptr;
			pl_tex guardCell = nullptr;

			bool AllNonNull(bool needReduceRec = true, bool needReduceClean = true, bool needReduceRef = true,
			                bool needHalfArea = false, bool needBandTmp = true) const
			{
				if (!curL || (needHalfArea && !halfAreaTmp) || !warpedUv || !codedDeltaRaw ||
				    (needReduceRec && !reducedRec) || (needReduceClean && !reducedClean) || (needReduceRef && !reducedRef) ||
				    !curMH || (needBandTmp && !bandTmpCb) || !refFlags[0] || !refFlags[1] ||
				    !motionGate || !weightsCb || !weightsCr || !diagCb || !diagCr ||
				    !statsCb || !statsCr || !ownGrain || !warpDiag || !diagFlags || !guardCell)
					return false;
				for (int i = 0; i < kMaxChromaGpuRefs; ++i)
					if (!refL[i] || !refMH[i]) return false;
				return true;
			}
		};

		bool EnsurePrivateScratch(pl_gpu gpu, int cW, int cH, int lTexW, int lTexH, int cw, int ch,
		                          pl_fmt fmtR16, pl_fmt fmtChromaL, pl_fmt fmtRG32, pl_fmt fmtChromaMH, pl_fmt fmtRGBA32,
		                          bool needReduceRec, bool needReduceClean, bool needReduceRef,
		                          bool needHalfArea, bool needBandTmp, ChromaScratchSet& out);

		void DestroyPrivateScratch(pl_gpu gpu);

		Config cfg_;
		pl_gpu ownerGpu_ = nullptr;
		pl_tex privCurL_ = nullptr;
		pl_tex privRefL_[kMaxChromaGpuRefs] = {};
		pl_tex privHalfAreaTmp_ = nullptr;
		pl_tex privWarpedUv_ = nullptr;
		pl_tex privCodedDeltaRaw_ = nullptr;
		pl_tex privReducedRec_ = nullptr;
		pl_tex privReducedClean_ = nullptr;
		pl_tex privReducedRef_ = nullptr;
		pl_tex privCurMH_ = nullptr;
		pl_tex privRefMH_[kMaxChromaGpuRefs] = {};
		pl_tex privBandTmpCb_ = nullptr;
		pl_tex privRefFlags_[2] = {};
		pl_tex privMotionGate_ = nullptr;
		pl_tex privWeightsCb_ = nullptr;
		pl_tex privWeightsCr_ = nullptr;
		pl_tex privDiagCb_ = nullptr;
		pl_tex privDiagCr_ = nullptr;
		pl_tex privStatsCb_ = nullptr;
		pl_tex privStatsCr_ = nullptr;
		pl_tex privOwnGrain_ = nullptr;
		pl_tex privWarpDiag_ = nullptr;
		pl_tex privDiagFlags_ = nullptr;
		pl_tex privGuardCell_ = nullptr;

		pl_tex inRecUvTex_ = nullptr;
		pl_tex inRecRgbTex_ = nullptr;
		pl_tex inCleanUvTex_ = nullptr;
		pl_tex inRefUvTex_ = nullptr;
		pl_tex chromaAnchorUvTex_ = nullptr;
		pl_tex chromaAnchorSourceTex_ = nullptr;
		uint64_t chromaAnchorSeq_ = 0;
		bool hasChromaAnchorSeq_ = false;
		bool hasChromaAnchor_ = false;
		int chromaAnchorW_ = 0;
		int chromaAnchorH_ = 0;
		int chromaAnchorAge_ = 0;
		ActiveRect chromaAnchorLumaActive_{};
		pl_tex inMotionVecTex_ = nullptr;
		pl_tex inMotionMetaTex_ = nullptr;
		pl_tex inCellPriorTex_ = nullptr;
		pl_tex inFaceMaskTex_ = nullptr;
		pl_tex inFastObjectMaskTex_ = nullptr;
		pl_tex outCodedDeltaTex_ = nullptr;
		pl_tex outDelivUvTex_ = nullptr;
		pl_tex outDelivRgbTex_ = nullptr;
		pl_tex outDelivDeltaTex_ = nullptr;
		pl_tex outDiagFlagsTex_ = nullptr;
		pl_tex outGuardCellTex_ = nullptr;
		pl_tex outWarpDiagTex_ = nullptr;
		pl_tex chCounterSummaryTex_ = nullptr;
		pl_tex chCounterSummaryAsyncTex_ = nullptr;
		int chCounterSummarySlot_ = 0;
		bool chCounterSummaryPrimed_ = false;
		bool chCounterSummaryHasUnread_ = false;
		bool chSlotHasVetoCount_[2] = { false, false };
		pl_tex ebPriorTex_ = nullptr;
		pl_tex ebPriorRawTex_ = nullptr;
		pl_tex chEbHistTex_[2] = {};
		int chEbHistSlot_ = 0;
		int chEbHistWriteIdx_ = 0;
		uint32_t chEbGopEpoch_ = 0;
		bool chEbHistResetPending_ = true;
		double chElapsedSec_ = 0.0;
		pl_tex ebScratchTex_ = nullptr;
		pl_tex chProjIrTex_ = nullptr;
		pl_tex chRefEnergyTex_ = nullptr;
		pl_tex inLumaCellWeightsTex_ = nullptr;
		pl_tex inLumaCellDiagCTex_ = nullptr;
		pl_tex chFocusMapTex_ = nullptr;
		pl_tex inLumaFocusMapTex_ = nullptr;
		pl_tex inP11FocusTex_ = nullptr;
		// Reusable per-pass readonly parameter SSBO pool for compute passes exceeding D3D11's 14-slot CBV limit.
		VpvGpu::ParamSsboPool paramSsboPool_;

		// Composed GLSL pass-header caches (keyed by every compile-time #define input; cleared in Release()).
		struct ChromaEarlyHeaderKey
		{
			int lumaW = 0;
			int lumaH = 0;
			int cw = 0;
			int ch = 0;
			int cellPx = 0;
			int cW = 0;
			int cH = 0;
			int dW = 0;
			int dH = 0;
			int cSubX = 0;
			int cSubY = 0;
			int dSubX = 0;
			int dSubY = 0;
			bool useInCodeScale = false;
			bool useInCodeAffine = true;
			bool useRecCodeScale = false;

			bool operator==(const ChromaEarlyHeaderKey& o) const
			{
				return lumaW == o.lumaW && lumaH == o.lumaH && cw == o.cw && ch == o.ch &&
				       cellPx == o.cellPx && cW == o.cW && cH == o.cH && dW == o.dW && dH == o.dH &&
				       cSubX == o.cSubX && cSubY == o.cSubY && dSubX == o.dSubX && dSubY == o.dSubY &&
				       useInCodeScale == o.useInCodeScale && useInCodeAffine == o.useInCodeAffine &&
				       useRecCodeScale == o.useRecCodeScale;
			}
		};
		struct ChromaEarlyHeaderCache
		{
			bool valid = false;
			ChromaEarlyHeaderKey key{};
			std::string codedDimHdr;
			std::string anchorSnapHdr;
			std::string delivDimHdr;
			std::string anchorReduceHdr;
			std::array<std::string, 4> applyHdr;

			void Clear() { *this = ChromaEarlyHeaderCache{}; }
		};

		struct ChromaCoreHeaderKey
		{
			int lumaW = 0;
			int lumaH = 0;
			int cw = 0;
			int ch = 0;
			int cellPx = 0;
			int cW = 0;
			int cH = 0;
			int cHalfW = 0;
			int cHalfH = 0;
			int cSubX = 0;
			int cSubY = 0;
			int dSubX = 0;
			int dSubY = 0;
			int sourceBits = 0;
			bool coarseOnly = false;
			bool halfChromaL = false;
			bool norm16ChromaL = false;
			bool norm16ChromaMH = false;
			bool phaseAEarlyOut = false;
			bool checkerboardStats = false;
			bool bilinearWarp = false;
			bool enableAqStepScaling = false;
			bool enableActiveCornerHuberRenorm = false;
			bool enableFocusMapBokehGate = false;
			bool useChromaFocusMap = false;
			bool useInCodeScale = false;
			bool useInCodeAffine = true;
			bool useRecCodeScale = false;

			bool operator==(const ChromaCoreHeaderKey& o) const
			{
				return lumaW == o.lumaW && lumaH == o.lumaH && cw == o.cw && ch == o.ch &&
				       cellPx == o.cellPx && cW == o.cW && cH == o.cH &&
				       cHalfW == o.cHalfW && cHalfH == o.cHalfH &&
				       cSubX == o.cSubX && cSubY == o.cSubY && dSubX == o.dSubX && dSubY == o.dSubY &&
				       sourceBits == o.sourceBits && coarseOnly == o.coarseOnly &&
				       halfChromaL == o.halfChromaL && norm16ChromaL == o.norm16ChromaL &&
				       norm16ChromaMH == o.norm16ChromaMH && phaseAEarlyOut == o.phaseAEarlyOut &&
				       checkerboardStats == o.checkerboardStats && bilinearWarp == o.bilinearWarp &&
				       enableAqStepScaling == o.enableAqStepScaling &&
				       enableActiveCornerHuberRenorm == o.enableActiveCornerHuberRenorm &&
				       enableFocusMapBokehGate == o.enableFocusMapBokehGate &&
				       useChromaFocusMap == o.useChromaFocusMap &&
				       useInCodeScale == o.useInCodeScale &&
				       useInCodeAffine == o.useInCodeAffine &&
				       useRecCodeScale == o.useRecCodeScale;
			}
		};
		struct ChromaCoreHeaderCache
		{
			bool valid = false;
			ChromaCoreHeaderKey key{};
			double coarseSigmaX = 0.0;
			double coarseSigmaY = 0.0;
			int coarseRadX = 0;
			int coarseRadY = 0;
			double effLowGain = 0.0;
			double effLowOrigin = 0.0;
			std::string staticGeom;
			std::string chromaGeom;
			std::string chOpt3Defines;
			std::string chromaGeomCoreHdr;
			std::array<std::string, 4> reduceHdr;
			std::string mgHdr;
			std::string cBandHdrH;
			std::string cBandHdrV;
			std::string cFineDownHdr;
			std::string cHalfL2DHdr;
			std::string cWarpHdr;
			std::string cWarpFineDownHdr;
			std::string cFocusHdr;
			std::string c2aHdr;
			std::string c2ebPrepHdr;
			std::string c2ebRedHdr;
			std::string c2bHdr;
			std::string c2LdHdr;
			std::array<std::string, 12> c3Hdr;
			std::string c4GeomSitedHdr;
			std::array<std::string, 4> c4Hdr;
			std::array<std::string, 4> c4QuadHdr;
			std::string csumHdr;
			std::string anchorVetoHdr;
			std::string anchorVetoCountHdr;

			void Clear() { *this = ChromaCoreHeaderCache{}; }
		};

		ChromaEarlyHeaderCache chromaEarlyHeaderCache_;
		ChromaCoreHeaderCache chromaCoreHeaderCache_;

		// Reusable cell-grid host staging/readback scratch buffers (freed in Release()).
		std::vector<float> scratchMotVecBuf_;
		std::vector<float> scratchMotMetaBuf_;
		std::vector<float> scratchFloatBuf_;
		std::vector<float> scratchDiagBuf_;
		std::vector<float> scratchGuardBuf_;
		std::vector<float> scratchWarpBuf_;

		A2ePriorHistory a2eHistoryCb_;
		A2ePriorHistory a2eHistoryCr_;
		static constexpr int kMaxGpuEbRoles = 4;
		std::array<A2ePriorHistory, kMaxGpuEbRoles> a2eHistoryCbPerRef_;
		std::array<A2ePriorHistory, kMaxGpuEbRoles> a2eHistoryCrPerRef_;
		uint64_t lastSeq_ = 0;
		bool hasLastSeq_ = false;

		bool renderKeyArmed_ = false;
		uint64_t armedRenderKey_ = UINT64_MAX;
		std::string lastError_;
		uint64_t failures_ = 0;
		int lastDispatchCount_ = 0;
		bool scratchShort_ = false;
		FeatureTextureIdle::Releaser idleReleaser_;
	};
} // namespace Gpu
} // namespace TdV2
