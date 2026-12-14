// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 — Stage TD-S5 + TD-S5-OPT (2026-11-23_TD-consolidated-plan.md s3.2 TD-S5):
// Optimized GLSL compute shader sources for the 4-pass GPU fusion engine + chroma apply:
//   - Speedup (1): LDS-tiled single-loop separable blurs (kPass1BandH / kPass1BandV: 62 -> 3.25 fetches/px, FP32)
//   - Speedup (2): 2-stage coalesced LDS cell-moment reduction + fused Focus Guard (kPass2CellStats -> kPass2MergeAndSolve
//                  using exact Chan-Pebay parallel second-moment merge, zero atomics, zero cancellation, FP32)
//   - Speedup (3): Compact Preset::RealTime band storage (SC-05 trade-off: half-res 2x2 area-reduced FP32 RG32F (L,D3)
//                  using U2 VpUnit::BandFromBase::HalfSigma taps + full-res FP32 RG32F (M,H) via fused 1-pass 2D LDS
//                  G_fine; ALL band storage and moment inputs stay strictly FP32 per plan L60, never FP16!
//                  Preset::Reference retains full-res RGBA32F for <= 1e-3 10-bit CPU parity)
//   - Speedup (4): Single-dispatch fused Pass 4 (kPass4FusedApplyGuard: 5 dispatches -> 1 via algebraic linearity
//                  and 22x22 LDS halo; eliminates inOwnGrainTex_, candOutScratch, guardFineH/V; Shadow skips out_y store)
//   - Speedup (5): Reused 1x warpedVal (R32F) + packed 3-ref x 3-bit flags in R16 UNORM (2 B/px read; drops unconditional
//                  cur_clean fetch on valid interior pixels)
//   - Speedup (6): 20x20 LDS-tiled bicubic warp (kPass1WarpAndGate: constant cell MV per 16x16 WG -> zero global 4x4 fetches;
//                  explicit per-ref motion slot uniform u_motion_slot for fixed prev=0/next=1/carry=2 prepacked layout)
//   - Speedup (7): Per-frame dynamic parameters moved from #define to VpvGpu::Var float UBOs (zero mid-playback recompiles)
//                  + empty-block DCT fetch skip in kPass3bDctPocs + zero-copy seed copy/zero passes (kPassSeedCopy/ZeroCells)
//
// Every shared-memory barrier is strictly workgroup-uniform and paired with memoryBarrierShared() (GLSL 450 s8.16).
// Declarations in TdV2Shaders.h; shader strings and builders in TdV2Shaders.cpp. C++14/17, no Windows headers.
#pragma once

#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>
#include <VP-V/modules/repair/grain_split/shared/BandFromBase.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2BlendMath.h>

#include <cmath>
#include <string>
#include <vector>

namespace TdV2
{
namespace Gpu
{
namespace Shaders
{
	extern const char* const kCoreHelpers;
	extern const char* const kGuardAddBackLawGlsl; // P-TD C6: td_guard_addback_quadrature (luma P4 + chroma C4)
	extern const char* const kHalfBandSamplerHelper;
	const std::string& CachedBandTapsHeader();
	const std::string& CachedHalfBandTapsHeader();
	const std::string& CachedFineTapHeader();
	const std::string& CachedHalfDiffTapHeader();
	const std::string& CachedFullDiffTapHeader();
	const std::string& CachedDctBasisHeader();
	std::string BuildBandTapsHeader();
	std::string BuildBandTapsHeader(double hBandTopSigma);
	std::string BuildHalfBandTapsHeader();
	std::string BuildFineTapHeader();
	std::string BuildFineTapHeader(double hBandTopSigma);
	std::string BuildHalfDiffTapHeader();
	std::string BuildFullDiffTapHeader();
	std::string BuildDctBasisHeader();

	// ---- PASS 0: Zero-Copy GPU Seed Copy & Cell-Target Zero (for ProcessFrameGpu on cut / first frame with no refs) ----
	extern const char* const kPassSeedCopy;
	extern const char* const kPassSeedZeroCells;

	// ---- PASS 1A: Camera-Relative Motion Gate + Karis 3x3 Silhouette Dilation ----
	extern const char* const kPass1MotionGateHeader;
	extern const char* const kPass1MotionGate;

	// ---- PASS 1B: 20x20 LDS-Tiled Active-Rect Safe Bicubic Warp + Packed 3-Ref Flags (Speedups 5 & 6) ----
	extern const char* const kPass1WarpHeader;
	extern const char* const kPass1WarpAndGatePart1;
	extern const char* const kPass1WarpAndGatePart2;
	const std::string& CachedPass1WarpAndGateBody();

	// ---- PASS 1B+1C FUSED (Phase 2B F5): Warp + G_fine + 2x2 Area Downsample in ONE 16x16 WG Pass ----
	extern const char* const kPass1WarpFineDownHeader;
	extern const char* const kPass1WarpFineDownPart1;
	extern const char* const kPass1WarpFineDownPart2;
	const std::string& CachedPass1WarpFineDownBody();

	// ---- PASS 1C (Reference): LDS-Tiled Single-Loop Separable Blurs (Speedup 1 — Bit-Exact FP32) ----
	extern const char* const kPass1BandHHeader;
	extern const char* const kPass1BandH;
	extern const char* const kPass1BandVHeader;
	extern const char* const kPass1BandV;

	// ---- PASS 1C (RealTime Compact — SC-05): Half-Res FP32 (L, D3) + 1-Pass Fused 2D LDS Full-Res FP32 RG32F (M, H) ----
	extern const char* const kPass1HalfHHeader;
	extern const char* const kPass1HalfH;
	extern const char* const kPass1HalfVHeader;
	extern const char* const kPass1HalfV;
	extern const char* const kPass1FullMHHeader;
	extern const char* const kPass1FullMH;

	// ---- PASS 1C-OPT2 (Luma Fusion 2): Fused Cur Fine + 2x2 Area Downsample + 1-Pass 2D Half-Res (L, D3) ----
	extern const char* const kPass1CurFineDown;
	extern const char* const kPass1Half2DHeader;
	extern const char* const kPass1Half2D;

	// ---- PASS 1C (SOTA #10 — kBandMemo Shared Current-Frame Low-Band Zero-Duplicate Reuse) ----
	extern const char* const kPass1BandFromMemoHeader;
	extern const char* const kPass1BandFromMemo;

	// ---- PASS 2A (Speedup 2): Coalesced 16x16 LDS Cell-Moment Reduction + Fused Focus Guard ----
	extern const char* const kBandFetchHelpers;
	extern const char* const kPass2CellStatsHeader;
	extern const char* const kPass2CellStatsPart1;
	extern const char* const kPass2CellStatsPart2a;
	extern const char* const kPass2CellStatsPart2b;
	extern const char* const kPass2CellStatsPart3;
	const std::string& CachedPass2CellStatsBody();
	std::string BuildPass2CellStatsBody();

	// ---- PASS 2B (Speedup 2): Exact Chan-Pebay 3x3 Moment Merge + Blind A1/A2/A3 + KxK Solve + TdMaps ----
	extern const char* const kFineHpWarpGainHelpers;
	extern const char* const kPass2MergeSolveHeaderPart1;
	extern const char* const kPass2MergeSolveHeaderPart2;
	const std::string& CachedPass2MergeSolveHeader();
	std::string BuildPass2MergeSolveHeader();
	extern const char* const kPass2SolverHeaderPart1;
	extern const char* const kPass2SolverHeaderPart2;
	const std::string& CachedPass2SolverHeader();
	std::string BuildPass2SolverHeader();

	// ---- PASS 2-EB-PREP (TD-U4 / PROD-GPU-BUG-4 / PROD-GPU-BUG-5): Per-Cell Band-Pooled c_IV & Activity Class ----
	extern const char* const kPass2EbPriorPrepPart1;
	extern const char* const kPass2EbPriorPrepPart2;
	const std::string& CachedPass2EbPriorPrepBody();
	std::string BuildPass2EbPriorPrepBody();

	// ---- PASS 2-EB (TD-U4 / OPT): Parallel (3 x 2) 1-Slice-Per-WG 4-Pass 8-Bit IEEE-754 Radix Exact Median + Centered tau^2 ----
	extern const char* const kPass2EbPriorReduceHeader;
	extern const char* const kPass2EbPriorReduce;
	extern const char* const kPass2CopyCellStats;
	extern const char* const kPass2CopyCellWeights;
	extern const char* const kPassCopyPlaneR32;
	extern const char* const kPassDpbInitPrecision;
	extern const char* const kPassDpbKalmanUpdate;
	extern const char* const kPass2MergeAndSolvePart1a;
	extern const char* const kPass2MergeAndSolvePart1b;
	extern const char* const kPass2MergeAndSolvePart2a;
	extern const char* const kPass2MergeAndSolvePart2b;
	extern const char* const kPass2MergeAndSolvePart3;
	const std::string& CachedPass2MergeAndSolveBody();
	std::string BuildPass2MergeAndSolveBody();

	// ---- PASS 1-ANC (UPG-BLKR-3 / H-4): GPU Per-Cell Held-Out Structure Check on Anchored Carry ----
	extern const char* const kPassAnchorHeldOutHeader;
	extern const char* const kPassAnchorHeldOutPrefix;
	extern const char* const kPassAnchorHeldOutCheck;

	// ---- PASS 1-DRIFT (UPG-BLKR-3 / UPG-HIGH-2): Real GPU kDrift Measurement & Bar Update ----
	extern const char* const kPassAnchorDriftAudit;

	// ---- PASS 3A: Spatial-Only Weight Interpolation + 3-Sigma Huber Taper + Pixel-Domain Bound ----
	extern const char* const kPass3BlendHeader;
	extern const char* const kPass3BlendAndBoundPart1;
	extern const char* const kPass3BlendAndBoundPart2;
	const std::string& CachedPass3BlendAndBoundBody();
	std::string BuildPass3BlendAndBoundBody();

	// ---- PASS 3B: Optional Codec-Grid-Aligned 8x8 DCT-II STRICT/CELL POCS (Speedup 7: Empty-Block Fetch Skip) ----
	extern const char* const kPass3bDctHeader;
	extern const char* const kPass3bDctPocs;

	// ---- PASS 4 (Speedup 4): Fused Recompose + Layer-4 TdGuardPort + Apply in ONE Dispatch! ----
	extern const char* const kPass4FusedApplyGuardHeader;
	extern const char* const kPass4FusedApplyGuardPart1;
	extern const char* const kPass4FusedApplyGuardPart2;
	const std::string& CachedPass4FusedApplyGuardBody();
	std::string BuildPass4FusedApplyGuardBody();

	// ---- PASS 4B (Fable L-3 / OPT-2): Zero-Blur Spatially Bilinear Layer-4 Grain-Guard Apply ----
	extern const char* const kPass4SmoothGuardHeader;
	extern const char* const kPass4SmoothGuardApply;
	extern const char* const kPass4DilateGuard; // P-TD C7: 3x3 dilation of guard fractions -> guard_dil

	// ---- PASS 4-LM (Pass 4 / Owner Option 4 realTimeLmOnly): Ultra-Light Apply Without Layer-4 G_fine Blur ----
	extern const char* const kPass4ApplyLmOnlyHeader;
	extern const char* const kPass4ApplyLmOnly;

	// ---- PASS 5 (Fable M-9 + HIGH-3): Compact 3-Texel (12-Float / 48-Byte) Live GPU Counter Summary Reduction ----
	extern const char* const kPassCounterSummaryReduceHeader;
	extern const char* const kPassCounterSummaryReduce;

	// ---- CHROMA GPU APPLY PASSES (TD-S4 GPU Twins: YUV sited upsample & unclipped RGB matrix) ----
	extern const char* const kPassChromaDeltaHeader;
	extern const char* const kPassChromaApplyYuv;
	extern const char* const kPassChromaApplyRgb;

	// ---- TD-U1: GPU Cell-Grid Quality & Own-Error Evidence Reduction (AlignedSharpness + NonBlockPictureStep) ----
	extern const char* const kPassQualityEvidenceHeader;
	extern const char* const kPassQualityEvidenceReduce;

	// ---- PASS 2-EB-HIST (Pillar-2 Speedup #2 + BLOCKER-2): 100% GPU-Resident 32-Slot Rolling-Median A2ePriorHistory ----
	extern const char* const kPass2EbHistoryUpdate;

	// ---- PASS 1-WARP-BANDS (Pillar-2 Speedup #3 / BLOCKER-1): TRUE Pre-Warp 3-Frame Band Ring Warp ----
	extern const char* const kPass1WarpBands;
	extern const char* const kPass1WarpHalfLD3;
	const std::string& CachedPass1WarpBandsBody();

	// ---- PASS 1-ANC-FUSED (Pillar-2 Speedup #5): Fused Held-Out Structure Check + Real kDrift Audit in ONE Dispatch ----
	extern const char* const kPassAnchorAuditFusedTail;
	const std::string& CachedPassAnchorAuditFusedBody();
	std::string BuildPassAnchorAuditFusedBody();

} // namespace Shaders
} // namespace Gpu
} // namespace TdV2
