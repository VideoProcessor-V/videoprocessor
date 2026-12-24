// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 — Stage TD-S5 + TD-S5-OPT (2026-11-23_TD-consolidated-plan.md s3.2 TD-S5):
// Optimized libplacebo Compute Dispatch Wrapper & WARP-Testable GPU Engine:
//   - Mirrors TdV2ReferenceEngine (TD-S3), TdV2BlendMath (TD-S1), and TdV2Chroma apply (TD-S4)
//     across 4 optimized compute stages ("td_v2_p1_*", "td_v2_p2a_*", "td_v2_p2b_*", "td_v2_p3_*", "td_v2_p4_*")
//     plus cached Chroma GPU apply ("td_v2_chroma_*").
//   - Optimizations (1)-(7):
//       1. LDS-tiled single-loop separable blurs (kPass1BandH / kPass1BandV, FP32)
//       2. 2-stage coalesced LDS cell reduction + fused Focus Guard (kPass2CellStats -> kPass2MergeAndSolve, Chan-Pebay merge, FP32)
//       3. Compact Preset::RealTime band storage (SC-05 trade-off: half-res 2x2 area-reduced FP32 RG32F (L,D3) via U2 HalfSigma
//          + full-res FP32 RG32F (M,H); ALL band storage & moment inputs stay strictly FP32 per plan L60 — never FP16!
//          Preset::Reference retains full-res RGBA32F parity <= 1e-3 10-bit codes)
//       4. Single-dispatch fused Pass 4 (kPass4FusedApplyGuard: 5 dispatches -> 1, eliminates ownGrain/candOut/guardFine scratch;
//          Mode::Shadow skips out_y imageStore completely)
//       5. Reused 1x warpedVal (R32F, reverse k=K-1..0 loop leaves refs[0].clean ready for Pass 3B!) + packed 3-ref x 3-bit flags (R16)
//       6. 20x20 LDS-tiled bicubic warp (kPass1WarpAndGate, cell-constant MV per 16x16 WG, explicit fixed motion slots prev=0/next=1/carry=2)
//       7. Zero-copy ProcessFrameGpu(pl_tex...) with strict I/O alias & dimension validation + cached ApplyChromaDeltaGpu textures +
//          all-zero finite 0-dispatch skip + per-frame float UBOs + empty-block DCT fetch skip + Pass-1 face mask support
//   - Mode::Off: ZERO GPU dispatches (dispatchCount = 0), byte-identical outputY = receivedY.
//   - Shared ScratchArena (kArenaScope = 0x0402, kArenaOwner = "temporal_detail_v2", Tier::T1):
//     acquires ALL per-frame intermediate GPU scratch textures via RAII ArenaScopeGuard.
//     Any arena shortage fails visibly (scratchShort = true, StandInKind::GpuScratchShortage,
//     carry reset, succeeded = false — ZERO silent fallback to private textures!).
//   - VRAM governor declaration via MakeVramUser() under VpSkeleton::kUserTemporalDetail.
//   - Persistent GPU carryCleanTex_ (strictly grain-free — NEVER receives Layer-4 add-back),
//     reset cleanly on cut / span-invalid / resolution change / scratch shortage / Release(gpu).
//
// Declarations in TdV2Gpu.h; implementations in TdV2Gpu.cpp. C++14/17, no Windows headers.
#pragma once

#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>

#include <VP-V/core/DelayBudget.h>
#include <VP-V/core/ScratchArena.h>
#include <VP-V/core/VramGovernor.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/core/vprenderer/FeatureTextureIdle.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Chroma.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Shaders.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace TdV2
{
namespace Gpu
{
	// Scratch-arena scope and owner name for TD v2 GPU passes (distinct from legacy v1 0x0401 / "temporal_detail").
	constexpr uint16_t kArenaScope = 0x0402;
	constexpr const char* kArenaOwner = "temporal_detail_v2";

	// Maximum simultaneous references fused on GPU: prevPeak, nextPeak, recurrent carryClean.
	constexpr int kMaxGpuRefs = 3;

	// C21 (plan L25/111): td.maps cell-grid diagnostic map uses RGBA16F (50% less VRAM/bandwidth than RGBA32F).
	// F3 residual energy is NaN-guarded and clamped to kTdMapsHalfMax (65504.0) so FP16 never overflows to +Inf.
	// PRECISION-OK 119#TDMAPS: cell-grid diagnostic map (not a video pixel plane)
	constexpr VpSkeleton::TexFormat kTdMapsTexFormat = VpSkeleton::TexFormat::RGBA16F;
	constexpr float kTdMapsHalfMax = 65504.0f;

	// ---- GPU Frame Process Result (extends FrameProcessResult with GPU dispatch/arena/error status) ----
	struct GpuProcessResult
	{
		TdV2Plane outputY;
		TdV2Plane outputClean;
		TdV2Plane tdDelta;
		std::vector<TdMapsView::Block> tdMaps;
		int cellsW = 0;
		int cellsH = 0;
		size_t activeRefCount = 0;
		int dispatchCount = 0;
		size_t guardViolationCells = 0;
		size_t guardUnreachableCells = 0; // P-TD C6: cells whose 0.98 energy bar add-back cannot reach (f = 1, visible)
		size_t focusVetoCells = 0;
		size_t faceMaskedCells = 0;
		size_t nonFiniteCells = 0;
		size_t a2InvalidCells = 0;
		size_t singularCells = 0;
		size_t singleRefA2Cells = 0;
		size_t motionStandInRefs = 0;
		size_t borderBilinearPixels = 0;
		size_t cellsLimited = 0;                 // M-9: live count of cells where statistical output limit engaged
		bool carryUsed = false;
		bool carryReset = false;
		bool anchoredCarryUsed = false;          // TD-U5: true when single-resample GPU anchored carry served as a ref this frame
		bool scratchShort = false;
		bool usedExternalBandMemo = false;       // True when caller-supplied kBandMemo curLowBandTex skipped current-frame low-band blur
		bool externalBandMemoRejected = false;   // True when non-null curLowBandTex failed dimension/format validation (visible fail-closed)
		double activeTileFraction = 1.0;         // Pass 3A: active non-bar/non-face tile coverage in [0, 1]
		int effectiveKCap = 3;                   // Pass 3A: effective reference cap after 4K60/role/coverage controllers
		bool auto4k60SingleRefActive = false;
		bool roleAdaptiveKReduced = false;
		bool coverageAdaptiveKCapped = false;
		bool usedNorm16Bands = false;            // Pass 3A SC-06: true when RG16 normalized integer bands were used
		uint64_t bandRingHits = 0;               // Pass 3A: 3-frame band ring cache hits this frame
		uint64_t bandRingMisses = 0;             // Pass 3A: 3-frame band ring cache misses this frame
		uint64_t bandRingServedRefs = 0;         // C22: refs served directly from pre-warp band ring (exact identity motion only)
		uint64_t bandRingWarpFallbackRefs = 0;   // C22: refs routed through exact warp->decompose due to non-identity/invalid/prepacked motion
		size_t tdMapsResidualSaturatedCells = 0; // C21: cells where F3 residual energy saturated FP16 kTdMapsHalfMax (65504.0)
		size_t voterCarryVetoCells = 0;          // Pass 3C Layer 1: L-band 2-vs-1 voter vetoed cells
		size_t dpbKalmanUpdatedCells = 0;        // Pass 3C: progressive Kalman updated bank cells
		bool dpbHomographyUsed = false;          // Pass 3C: single-resample composed H_{key->t} active
		bool flashAbstained = false;             // s3.5: P4 flash abstained (K=0, bank preserved)
		bool resyncReset = false;                // s3.5: cold-start resync flush (no frame-0 seed)
		bool fadeFrozenBank = false;             // s3.5: U7 fade froze bank updates
		bool pulldownRepeatSkipped = false;      // s3.5: 3:2 pulldown repeat skipped age/bank advance
		bool realTimeLmOnlyActive = false;       // Pass 4: RealTime L+M-only tier active (H-band untouched)
		size_t fastObjectMaskedCells = 0;        // Pass 4: fast-object mask hard-zeroed cells
		// P-TD C8/C8b (owner 12-05 O2): no upstream split this frame.
		size_t noSplitCarrySkips = 0;            // carry/anchor/bank writes suppressed this frame
		bool noSplitFineBandUntouched = false;   // fine band left untouched (per-frame L+M-only behaviour)
		bool succeeded = false;
		std::string lastError;
	};

	// BLOCKER-1(d): Explicit invalid sentinel for GpuReferenceInput::cleanSeq so default-uninitialized refs NEVER alias valid seq == 0!
	constexpr uint64_t kInvalidBandRingSeq = UINT64_MAX;

	// ---- Zero-Copy GPU-Resident Frame Input / Output (Speedup 7: ProcessFrameGpu) ----
	struct GpuReferenceInput
	{
		pl_tex cleanTex = nullptr;               // Grain-free reference plane (w x h R32F, sampleable)
		const CellMotionField* motion = nullptr; // Optional CPU motion field (used when motionVecTex/MetaTex null)
		bool isExactCopyOfCurrent = false;
		Homography3x3 cameraHomography;          // Optional P7 3x3 camera homography (used strictly on RegionMotionClass::Camera cells when valid)
		const std::vector<double>* focusConfidence = nullptr; // Optional Stage A4-1 per-cell P11 focus confidence in [0, 1]
		uint64_t cleanSeq = kInvalidBandRingSeq; // B2/BLOCKER-1(d): monotonic frame seq keying the 3-frame band ring cache safely across recycled pl_tex slots
		int frameSpan = 1;                       // Pass 4: signed/unsigned frame span |t_cur - t_ref| for per-frame speed normalization (default 1)
		bool hasCameraHomography = false;        // Pass 4: convenience enable mirror alongside cameraHomography.valid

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

	struct GpuFrameInput
	{
		uint64_t seq = 0;
		int w = 0;
		int h = 0;
		pl_tex receivedYTex = nullptr;           // Required when enabled: w x h R32F (or R16 UNORM with inputCodeScale)
		pl_tex cleanYTex = nullptr;              // Optional: w x h R32F/R16 grain-free clean (null => uses receivedYTex)
		bool hasCleanSplit = false;              // True when cleanYTex is upstream P10g grain-free clean
		double inputCodeScale = 1.0;             // Phase 2A (F2): 1.0 for FP32 codes; affine Native16BridgeCodeScale for R16 clean/refs
		bool inputCodeAffine = true;             // PROD-03: true => (v - TD_NATIVE16_ZERO_NORM) * inputCodeScale; false => pure v * inputCodeScale
		double receivedInputCodeScale = 0.0;     // PROD-03: <=0 inherits inputCodeScale; >0 => lossless pure v * receivedInputCodeScale on receivedYTex
		double outputCodeScale = 1.0;            // Phase 2A (F2): 1.0 for FP32 codes; codeUnit for inline R16 UNORM output repack
		ActiveRect activeRect;

		// Up to 3 external/recurrent references (kMaxGpuRefs == 3): prevPeak, nextPeak, optional prevPeak2, carryCleanTex_.
		GpuReferenceInput prevPeak;
		GpuReferenceInput nextPeak;
		GpuReferenceInput prevPeak2;

		// Optional Field B CodecModel prediction P_B (w x h R32F, sampleable; null => uses refs[0].clean stand-in visibly).
		pl_tex codecModelPbTex = nullptr;
		// Optional kBandMemo precomputed BandFromBase low band L = G(kSigmaBase) of curCleanY (SOTA #10):
		//   w x h sampleable float (Reference or RealTime), or wHalf x hHalf sampleable float (RealTime).
		//   When valid, skips current-frame coarse low-band H+V blur passes in a single fused shader pass; default nullptr = bit-identical baseline.
		pl_tex curLowBandTex = nullptr;

		// Optional pre-packed GPU motion, cell prior, and Pass-1 face/non-rigid mask textures (ZERO CPU upload!):
		//   motionVecTex:  3*cw x ch RGBA32F (fixed slots: 0=prevPeak, 1=nextPeak, 2=carry; vx, vy, camVx, camVy)
		//   motionMetaTex: 3*cw x ch RG32F   (fixed slots: 0=prevPeak, 1=nextPeak, 2=carry; cls, valid)
		//   cellPriorTex:  cw x ch RG32F or RGBA32F (retainedGrainVar, explicitFocusBits[bit0=focusChange, bit1=defocused/bokeh],
		//                  optional .z = cellStepScale [defaults to 1.0 when RG32F], .w = reserved)
		//   faceMaskTex:   cw x ch R32F/R8   (Pass-1 non-rigid/face mask: > 0.5 => strict delta=0 passthrough)
		pl_tex motionVecTex = nullptr;
		pl_tex motionMetaTex = nullptr;
		uint8_t motionMetaFbSlotMask = 0x7u;     // Bitmask of motion slots 0..2 carrying real FB error in prepacked RGBA32F motionMetaTex.w
		pl_tex cellPriorTex = nullptr;
		pl_tex faceMaskTex = nullptr;
		pl_tex fastObjectMaskTex = nullptr;      // Pass 4: optional GPU per-cell fast-object veto mask (cw x ch R32F/R8, >0.5 => hard 0 weight)

		// Optional CPU fallback motion/prior/mask fields (used only when corresponding GPU texture above is null).
		CellMotionField carryMotion;
		bool hasCarryMotion = false;
		int carryFrameSpan = 1;                  // Pass 4: positive frame span for carry ref (>= 1)
		int anchorFrameSpan = 1;                 // Pass 4: positive frame span for anchored carry (>= 1)
		std::vector<double> retainedGrainVar;
		std::vector<double> cellStepScale;
		const std::vector<uint8_t>* explicitFocusChangeCells = nullptr;
		const std::vector<uint8_t>* explicitDefocusedCells = nullptr;
		const std::vector<uint8_t>* faceMask = nullptr;
		const std::vector<uint8_t>* fastObjectMask = nullptr; // Pass 4: optional CPU per-cell fast-object veto mask (cellsW * cellsH)

		// Coding step prior (same contract as FrameProcessInput).
		bool hasStepPrior = false;
		double estimatedStepDelta = 0.0;
		double deadZonePhi = kDeadZonePhiInter;
		double zeroCoeffFraction = 0.0;
		bool transformIdentified8x8 = false;

		bool isCutOrSpanInvalid = false;
		double fadeKeep = 1.0;                   // Upstream U7 gradual retention keep in [0, 1] (default 1.0 = bit-identical; <=0 or NaN resets carry)
		PsdShape psdShape;                       // Optional P10g grain PSD shape multipliers (default 1.0 white-noise identity)
		QualityPattern::FrameRole frameRole = QualityPattern::FrameRole::Unknown; // Optional frame role for 2-frame same-role stats pooling

		// TD-U5 / UPG-BLKR-3: Single-resample anchored carry & real GPU kDrift audit inputs (default inert when enableAnchoredCarry == false).
		bool isConfirmedPeak = false;
		bool hasAnchorComposedMotion = false;
		CellMotionField anchorComposedMotion;
		bool hasDirectPeakToPeakMotion = false;
		CellMotionField directPeakToPeakMotion;

		// Stage A4-1 optional shared per-region inputs (GPU zero-copy textures OR CPU fallback vectors; null => derived internally):
		//   regionFocusTex:  cw x ch RGBA32F (curFocus, ref0Focus, ref1Focus, ref2Focus; < 0.0 => derive from optical focus ratio)
		//   regionPriorsTex: cw x ch RGBA32F (p12TextureDensity, cellEdgeStrength, reserved, reserved; < 0.0 => derive from clean bands)
		//   edgeMapTex:      w x h R32F      (optional per-pixel kEdgeMap in [0, 1] for Pass 3A edge-aware blending)
		pl_tex regionFocusTex = nullptr;
		pl_tex regionPriorsTex = nullptr;
		pl_tex edgeMapTex = nullptr;
		const std::vector<double>* p11FocusConfidence = nullptr;
		const std::vector<double>* carryFocusConfidence = nullptr;
		const std::vector<double>* p12TextureDensity = nullptr;
		const std::vector<double>* edgeMapCells = nullptr;
		const TdV2Plane* edgeMapPlane = nullptr;

		// Pass 3A optional explicit active-tile coverage override in [0, 1] (< 0.0 => computed from activeRect/faceMask).
		double activeTileFractionOverride = -1.0;

		// Pass 3C & s3.5 mandatory scene/continuity contract inputs (all default-inert when unset):
		bool isFlash = false;
		bool isResync = false;
		bool isPulldownRepeat = false;
		bool cacheCurBandsInRing = true;
		Homography3x3 stepCameraHomography;
	};

	struct GpuFrameOutput
	{
		// Caller-provided GPU output targets (zero readback!).
		// In Mode::Shadow, outputYTex is NOT written (caller retains receivedYTex bit-exact).
		pl_tex outputYTex = nullptr;             // w x h R32F (storable)
		pl_tex outputCleanTex = nullptr;         // Optional: w x h R32F (storable)
		pl_tex tdDeltaTex = nullptr;             // Optional: w x h RG32F (storable)
		pl_tex tdMapsTex = nullptr;              // Optional: cw x 3*ch kTdMapsTexFormat (RGBA16F, storable)
		pl_tex diagFlagsTex = nullptr;           // Optional: cw x ch RGBA32F (storable)
		pl_tex guardCellTex = nullptr;           // Optional: cw x ch RG32F (storable)
		pl_tex warpDiagTex = nullptr;            // Optional: cw x ch RG32F (storable)
		pl_tex lumaCellWeightsTex = nullptr;     // Optional (or populated from engine persistent copy): 3*cw x ch RGBA32F for Plan 6.6 chroma reuse_luma
		pl_tex lumaCellDiagCTex = nullptr;       // Optional Pass 3A lean chroma reuse: 3*cw x ch RGBA32F
		pl_tex lumaMotionGateTex = nullptr;      // Optional Pass 3A shared motion gate: 3*cw x ch RGBA32F
		pl_tex lumaFocusMapTex = nullptr;        // Optional Milestone 2B shared focus map: cw x ch RGBA32F (.x=focusChange, .y=bokehConf, .z=isDefocused, .w=nonFinite)

		// When true, reads back tiny cell-grid diagnostics to populate counters, tdMaps, and StandInRegistry.
		// When false (zero-copy realtime render loop), performs ZERO GPU->CPU downloads!
		bool readbackCellDiagnostics = false;

		// Metadata & counters (cell counters populated when readbackCellDiagnostics == true).
		int cellsW = 0;
		int cellsH = 0;
		size_t activeRefCount = 0;
		int dispatchCount = 0;
		size_t guardViolationCells = 0;
		size_t guardUnreachableCells = 0; // P-TD C6: cells whose 0.98 energy bar add-back cannot reach (f = 1, visible)
		size_t focusVetoCells = 0;
		size_t faceMaskedCells = 0;
		size_t nonFiniteCells = 0;
		size_t a2InvalidCells = 0;
		size_t singularCells = 0;
		size_t singleRefA2Cells = 0;
		size_t motionStandInRefs = 0;
		size_t borderBilinearPixels = 0;
		size_t cellsLimited = 0;                 // M-9: live count of cells where statistical output limit engaged
		bool carryUsed = false;
		bool carryReset = false;
		bool anchoredCarryUsed = false;          // UPG-BLKR-3: true when single-resample GPU anchored carry served this frame
		bool driftReducedSearchUsed = false;     // UPG-BLKR-3: true when GPU seeded bilinear search measured kDrift
		int lumaRefRoles[3] = { 0, 1, 2 };       // Plan 6.6 / CHR-HIGH-3: explicit refRole per luma weight slot (0=PrevPeak,1=NextPeak,2=PrevPeak2,3=Carry)
		int lumaActiveRefCount = 0;
		bool scratchShort = false;
		bool usedExternalBandMemo = false;       // True when caller-supplied kBandMemo curLowBandTex skipped current-frame low-band blur
		bool externalBandMemoRejected = false;   // True when non-null curLowBandTex failed dimension/format validation (visible fail-closed)
		double activeTileFraction = 1.0;         // Pass 3A: active non-bar/non-face tile coverage in [0, 1]
		int effectiveKCap = 3;                   // Pass 3A: effective reference cap after 4K60/role/coverage controllers
		bool auto4k60SingleRefActive = false;
		bool roleAdaptiveKReduced = false;
		bool coverageAdaptiveKCapped = false;
		bool usedNorm16Bands = false;            // Pass 3A SC-06: true when RG16 normalized integer bands were used
		uint64_t bandRingHits = 0;               // Pass 3A: 3-frame band ring cache hits this frame
		uint64_t bandRingMisses = 0;             // Pass 3A: 3-frame band ring cache misses this frame
		uint64_t bandRingServedRefs = 0;         // C22: refs served directly from pre-warp band ring (exact identity motion only)
		uint64_t bandRingWarpFallbackRefs = 0;   // C22: refs routed through exact warp->decompose due to non-identity/invalid/prepacked motion
		size_t tdMapsResidualSaturatedCells = 0; // C21: cells where F3 residual energy saturated FP16 kTdMapsHalfMax (65504.0)
		size_t voterCarryVetoCells = 0;          // Pass 3C Layer 1: L-band 2-vs-1 voter vetoed cells
		size_t dpbKalmanUpdatedCells = 0;        // Pass 3C: progressive Kalman updated bank cells
		bool dpbHomographyUsed = false;          // Pass 3C: single-resample composed H_{key->t} active
		bool flashAbstained = false;             // s3.5: P4 flash abstained (K=0, bank preserved)
		bool resyncReset = false;                // s3.5: cold-start resync flush (no frame-0 seed)
		bool fadeFrozenBank = false;             // s3.5: U7 fade froze bank updates
		bool pulldownRepeatSkipped = false;      // s3.5: 3:2 pulldown repeat skipped age/bank advance
		bool realTimeLmOnlyActive = false;       // Pass 4: RealTime L+M-only tier active (H-band untouched)
		size_t fastObjectMaskedCells = 0;        // Pass 4: fast-object mask hard-zeroed cells
		// P-TD C8/C8b (owner 12-05 O2): no upstream split this frame.
		size_t noSplitCarrySkips = 0;            // carry/anchor/bank writes suppressed this frame
		bool noSplitFineBandUntouched = false;   // fine band left untouched (per-frame L+M-only behaviour)
		bool succeeded = false;
		std::string lastError;
		std::vector<TdMapsView::Block> tdMaps;
	};

	// ---- Chroma GPU Delta Apply Input / Output (for direct parity verification against TD-S4) ----
	struct ChromaGpuApplyInput
	{
		int lumaW = 0;
		int lumaH = 0;
		DeliveredChromaFormat deliveredFormat = DeliveredChromaFormat::Yuv420;
		ChromaSubsampling codedSubsampling = ChromaSubsampling::Yuv420;
		SitingSpec siting = SitingSpec::Left();
		ActiveRect activeRect;
		YCbCrMatrixSpec matrix = YCbCrMatrixSpec::Bt709();

		// YUV delivery inputs (used when deliveredFormat != Rgb444).
		TdV2Plane deliveredCb;
		TdV2Plane deliveredCr;

		// RGB delivery inputs (used when deliveredFormat == Rgb444).
		TdV2Plane deliveredR;
		TdV2Plane deliveredG;
		TdV2Plane deliveredB;

		// Signed coded-grid chroma deltas (cW x cH).
		TdV2Plane codedDeltaCb;
		TdV2Plane codedDeltaCr;
	};

	struct ChromaGpuApplyResult
	{
		TdV2Plane outCb;
		TdV2Plane outCr;
		TdV2Plane outR;
		TdV2Plane outG;
		TdV2Plane outB;
		TdV2Plane deliveredDeltaCb;
		TdV2Plane deliveredDeltaCr;
		size_t nonFinitePixels = 0;
		size_t borderBilinearPixels = 0;
		int dispatchCount = 0;
		bool succeeded = false;
		std::string lastError;
	};

	namespace Detail
	{
		// P-TD C1: P4 smooth-guard scratch slot. The Kalman update reads refBandsMH[anchoredCarryRefIdx] AFTER P4,
		// so the scratch must be any other slot. Lowest index in [0, kMaxGpuRefs) that differs from the anchor index;
		// a negative index (no anchor) selects 0.
		static_assert(kMaxGpuRefs >= 2, "P4 scratch slot needs a slot other than the anchor reference");
		inline int SelectP4ScratchRefSlot(int anchoredCarryRefIdx)
		{
			return (anchoredCarryRefIdx == 0) ? 1 : 0;
		}

		// RAII scope guard for ScratchArena: closes scope on every exit path if and only if BeginScope succeeded.
		struct ArenaScopeGuard
		{
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena = nullptr;
			bool opened = false;

			ArenaScopeGuard(VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* a, uint16_t scope)
				: arena(a)
			{
				if (arena != nullptr)
					opened = arena->BeginScope(scope);
			}

			~ArenaScopeGuard()
			{
				if (arena != nullptr && opened)
					arena->EndScope();
			}

			ArenaScopeGuard(const ArenaScopeGuard&) = delete;
			ArenaScopeGuard& operator=(const ArenaScopeGuard&) = delete;
		};

		inline bool EnsureTex(pl_gpu gpu, pl_tex& tex, int w, int h, pl_fmt fmt,
		                      bool sampleable, bool storable, bool hostWritable, bool hostReadable,
		                      bool blitDst = false, bool blitSrc = false)
		{
			if (!gpu || !fmt || w <= 0 || h <= 0)
				return false;
			pl_tex_params tp{};
			tp.w = w;
			tp.h = h;
			tp.format = fmt;
			tp.sampleable = sampleable;
			tp.storable = storable;
			tp.host_writable = hostWritable;
			tp.host_readable = hostReadable;
			tp.blit_dst = blitDst;
			tp.blit_src = blitSrc;
			return pl_tex_recreate(gpu, &tex, &tp);
		}

		bool ClearTexZeroR32(pl_gpu gpu, pl_tex tex, int w, int h);
		bool ClearTexZeroR32WithScratch(pl_gpu gpu, pl_tex tex, int w, int h, std::vector<float>& scratch);

		bool UploadFloats(pl_gpu gpu, pl_tex tex, const float* data);

		bool DownloadFloats(pl_gpu gpu, pl_tex tex, float* outData);

		// Exact IEEE-754 binary16 -> binary32 conversion (zero external dependencies, exact subnormals/Inf/NaN).
		float HalfBitsToFloat(uint16_t h);

		// C21: Validate that a td.maps texture uses the canonical 4-component 16-bit float contract (kTdMapsTexFormat).
		bool IsTdMapsFormat(pl_tex tex);

		// C21: Download td.maps into host FP32 buffer, unpacking IEEE-754 binary16 texels losslessly to FP32.
		bool DownloadTdMapsFloats(pl_gpu gpu, pl_tex tex, float* outData);

		// C20: Unified VRAM shed ladder for the single kUserTemporalDetail governor user:
		// sheds late carry FIRST (before chroma, before luma), then chroma, then off.
		void AppendTdVramShedLevels(
			VpSkeleton::VramUser& u, uint64_t lumaBytes, uint64_t chromaBytes, uint64_t lateCarryBytes);

		// SC-05: Select compact half-res band storage ONLY when HalfResLowBandSplitActive(cfg) is true.
		inline Preset BandStoragePreset(const Config& cfg)
		{
			return HalfResLowBandSplitActive(cfg) ? Preset::RealTime : Preset::Reference;
		}

		inline bool UseCompactHalfLow(const Config& cfg)
		{
			return HalfResLowBandSplitActive(cfg);
		}

		inline const char* HalfResMemoBypassReason()
		{
			return "TdV2GpuEngine::ProcessFrameGpu half-res curLowBandTex bypassed when HalfResLowBandSplit is disabled";
		}

		inline double ComputeMidPassbandPeak(double s1Sq, double s2Sq, double wStarSq)
		{
			const double midPassbandPeak = std::exp(-0.5 * s1Sq * wStarSq) - std::exp(-0.5 * s2Sq * wStarSq);
			return midPassbandPeak;
		}

		bool UploadPlaneR32F(pl_gpu gpu, pl_tex tex, const TdV2Plane& plane);

		bool DownloadPlaneR32F(pl_gpu gpu, pl_tex tex, int w, int h, TdV2Plane& outPlane);

		bool DownloadDeltaRG32F(pl_gpu gpu, pl_tex tex, int w, int h, TdV2Plane& outDelta, bool& outAnyBoundEngaged);

		inline size_t NonNegRoundToSize(float v)
		{
			if (!std::isfinite(v) || v <= 0.0f)
				return 0u;
			return static_cast<size_t>((std::max)(0LL, std::llround(static_cast<double>(v))));
		}

		inline int GroupsFor(int dim, int groupSize)
		{
			return (std::max)(1, (dim + groupSize - 1) / groupSize);
		}

		// Static compile-time geometry defines ONLY (per-frame activeRect/flags/modes live in VpvGpu::Var float UBOs!).
		std::string StaticGeomDefines(int w, int h, int cw, int ch, int cellPx);

		// C++14 SFINAE helpers to extract an optional face/non-rigid mask from FrameProcessInput regardless of field spelling.
		template <int N> struct PriorityTag : PriorityTag<N - 1> {};
		template <> struct PriorityTag<0> {};

		inline const std::vector<uint8_t>* MaskAsPtr(const std::vector<uint8_t>* p) { return p; }
		inline const std::vector<uint8_t>* MaskAsPtr(const std::vector<uint8_t>& v) { return v.empty() ? nullptr : &v; }

		template <typename T>
		inline auto TryGetFaceMaskImpl(const T& x, PriorityTag<3>) -> decltype(MaskAsPtr(x.faceMask))
		{
			return MaskAsPtr(x.faceMask);
		}
		template <typename T>
		inline auto TryGetFaceMaskImpl(const T& x, PriorityTag<2>) -> decltype(MaskAsPtr(x.faceMaskCells))
		{
			return MaskAsPtr(x.faceMaskCells);
		}
		template <typename T>
		inline auto TryGetFaceMaskImpl(const T& x, PriorityTag<1>) -> decltype(MaskAsPtr(x.nonRigidFaceMask))
		{
			return MaskAsPtr(x.nonRigidFaceMask);
		}
		template <typename T>
		inline const std::vector<uint8_t>* TryGetFaceMaskImpl(const T&, PriorityTag<0>)
		{
			return nullptr;
		}
		template <typename T>
		inline const std::vector<uint8_t>* TryGetFaceMask(const T& x)
		{
			return TryGetFaceMaskImpl(x, PriorityTag<3>{});
		}

		template <typename T>
		inline auto TryGetExplicitDefocusedImpl(const T& x, PriorityTag<1>) -> decltype(MaskAsPtr(x.explicitDefocusedCells))
		{
			return MaskAsPtr(x.explicitDefocusedCells);
		}
		template <typename T>
		inline const std::vector<uint8_t>* TryGetExplicitDefocusedImpl(const T&, PriorityTag<0>)
		{
			return nullptr;
		}
		template <typename T>
		inline const std::vector<uint8_t>* TryGetExplicitDefocusedCells(const T& x)
		{
			return TryGetExplicitDefocusedImpl(x, PriorityTag<1>{});
		}

		// Coding step prior resolution mirroring TdV2ReferenceEngine.h 1:1 (H3 / Rule 4: zero silent fallback on invalid explicit prior).
		struct ResolvedA2StepPrior
		{
			double effStepDelta = 0.0;
			double effPhi = 0.0;
			double effZeroFrac = 0.0;
			bool inputNonFinite = false;
			RoundingCellStats stats{};
		};

		ResolvedA2StepPrior ResolveA2StepPrior(
			bool hasStepPrior, double estimatedStepDelta, double deadZonePhi, double zeroCoeffFraction,
			StandInRegistry* standIns, int sourceBits = 10);

		// Canonical per-frame scratch-arena request list (single source of truth shared by ArenaRequests
		// and EstimatedScratchVramBytes so VRAM accounting can NEVER drift from arena allocations).
		std::vector<VpSkeleton::ArenaRequest> BuildArenaRequests(
			int w, int h, int cellPx = kCanonicalBlockPx, Preset preset = Preset::Reference,
			bool useNorm16Bands = false, bool needAnchorWarpedVal = false);
	} // namespace Detail

	// ---- Libplacebo Compute GPU Engine (Stage TD-S5 + TD-S5-OPT) ----
	class TdV2GpuEngine
	{
	public:
		explicit TdV2GpuEngine(const Config& cfg = Config{})
			: cfg_(cfg)
		{
		}

		~TdV2GpuEngine() = default;
		TdV2GpuEngine(const TdV2GpuEngine&) = delete;
		TdV2GpuEngine& operator=(const TdV2GpuEngine&) = delete;

		void SetConfig(const Config& cfg);
		const Config& GetConfig() const { return cfg_; }

		void ResetCarry(pl_gpu gpu = nullptr);

		void Release(pl_gpu gpu);

		// Idle VRAM reclaim via shared FeatureTextureIdle::Releaser (releases persistent carry/ring/staging,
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

		bool HasCarry() const { return hasCarry_; }
		const std::string& LastError() const { return lastError_; }
		uint64_t Failures() const { return failures_; }
		int LastDispatchCount() const { return lastDispatchCount_; }
		bool ScratchShort() const { return scratchShort_; }

		// Scratch-arena requests for one active frame at w x h (scoped under kArenaScope, kArenaOwner, Tier::T1).
		//   Preset::Reference: full-res RGBA32F bands (strict <= 1e-3 10-bit CPU parity).
		//   Preset::RealTime:  compact full-res FP32 RG32F (M,H) + half-res FP32 RG32F (L,D3) (SC-05; strictly FP32 per plan L60!).
		static std::vector<VpSkeleton::ArenaRequest> ArenaRequests(
			pl_gpu gpu, int w, int h, int cellPx = kCanonicalBlockPx, Preset preset = Preset::Reference,
			bool useNorm16Bands = false, bool needAnchorWarpedVal = false);

		// Config-aware ScratchArena requests (automatically selects SC-06 RG16 norm16 RealTime bands when enabled & sourceBits <= 12).
		static std::vector<VpSkeleton::ArenaRequest> ArenaRequestsForConfig(
			pl_gpu gpu, int w, int h, const Config& cfg);

		// Exact scratch-arena VRAM bytes derived directly from Detail::BuildArenaRequests (single source of truth — zero drift!).
		static uint64_t EstimatedScratchVramBytes(
			int w, int h, int cellPx = kCanonicalBlockPx, Preset preset = Preset::Reference,
			bool useNorm16Bands = false, bool needAnchorWarpedVal = false);

		static uint64_t EstimatedScratchVramBytesForConfig(int w, int h, const Config& cfg);

		// Exact worst-case persistent VRAM bytes for all 6 cached chroma textures allocated by ApplyChromaDeltaGpu
		// at full resolution (w x h) when both YUV and RGB delivery paths are cached on the same engine:
		//   RG32F (3):   chromaCodedDeltaTex_, chromaDelivUvTex_, chromaOutDeltaTex_
		//   RGBA32F (3): chromaOutUvTex_, chromaDelivRgbTex_, chromaOutRgbTex_
		static uint64_t EstimatedChromaVramBytes(int w, int h);

		// Format-aware persistent VRAM bytes for ApplyChromaDeltaGpu on ONE active delivery path at exact coded/delivered
		// dimensions (NEVER discarding true incoming chroma: 4:2:0 budgets 1/4 luma pixels; 4:2:2 budgets 1/2; 4:4:4/RGB
		// budgets full luma resolution for the active path only instead of simultaneous worst-case YUV + RGB 4K!).
		static uint64_t EstimatedChromaVramBytesFor(
			int lumaW, int lumaH, DeliveredChromaFormat deliv, ChromaSubsampling coded);

		// Persistent TD-owned VRAM bytes at w x h (persistent carryCleanTex_ + all 8 persistent cell-grid IO/output
		// textures + Reference CPU staging/readback or RealTime fallback internal outputs + optional cached chroma).
		// Strictly excludes ArenaRequests scratch textures (budgeted separately under kUserScratchArena /
		// kUserScratchArenaExtra — zero double-counting!).
		// Note (LOW-1): Preset::RealTime targets zero-copy ProcessFrameGpu; callers invoking CPU-staging ProcessFrame
		// under Preset::RealTime pass includeCpuStagingInputs = true to budget engine-owned in*Tex_ staging planes too.
		static uint64_t EstimatedPersistentVramBytes(
			int w, int h, int cellPx = kCanonicalBlockPx, Preset preset = Preset::Reference,
			bool includeChroma = false, bool includeRealTimeInternalOutputs = false,
			bool includeCpuStagingInputs = false,
			bool includeTwoFrameStatsPool = false,
			bool includeAnchoredCarry = false,
			bool includeLumaWeightsExport = false,
			bool includeRegionStagingInputs = false,
			bool includeBandRing = false,
			bool useNorm16Bands = false,
			bool includeFastObjectMask = false,
			bool includeAsymmetricBlindC = false,
			bool includeFocusMapBokehGate = false);

		// Format-aware VRAM governor user declaration budgeting the active chroma delivery/coded format + optional DPB/ring/pool features honestly (HIGH-4 + C20).
		static VpSkeleton::VramUser MakeVramUserFor(
			int lumaW, int lumaH, DeliveredChromaFormat deliv, ChromaSubsampling coded,
			int cellPx = kCanonicalBlockPx, Preset preset = Preset::Reference,
			bool includeRealTimeInternalOutputs = false, bool includeCpuStagingInputs = false,
			bool includeTwoFrameStatsPool = false,
			bool includeAnchoredCarry = false,
			bool includeLumaWeightsExport = false,
			bool includeRegionStagingInputs = false,
			bool includeBandRing = false,
			bool useNorm16Bands = false,
			uint64_t lateCarryBytes = 0,
			bool includeAsymmetricBlindC = false,
			bool includeFocusMapBokehGate = false);

		// Config-aware VRAM governor helper forwarding ALL active persistent features (DPB, band ring, luma export, stats pool, region staging, norm16, late carry).
		static VpSkeleton::VramUser MakeVramUserForConfig(
			int lumaW, int lumaH, DeliveredChromaFormat deliv, ChromaSubsampling coded,
			const Config& cfg,
			bool includeRealTimeInternalOutputs = false, bool includeCpuStagingInputs = false,
			uint64_t lateCarryBytes = 0);

		// Exact total VRAM working-set estimate in bytes at w x h (persistent TD textures + arena scratch textures).
		static uint64_t EstimatedVramBytes(
			int w, int h, int cellPx = kCanonicalBlockPx, Preset preset = Preset::Reference,
			bool includeChroma = false, bool includeRealTimeInternalOutputs = false,
			bool includeCpuStagingInputs = false,
			bool includeTwoFrameStatsPool = false,
			bool includeAnchoredCarry = false,
			bool includeLumaWeightsExport = false,
			bool includeRegionStagingInputs = false,
			bool includeBandRing = false,
			bool useNorm16Bands = false);

		// VRAM governor user declaration under VpSkeleton::kUserTemporalDetail (sheddable Tier T1).
		// Budgets ONLY persistent TD-owned VRAM so scratch-arena textures are NOT double-counted against kUserScratchArenaExtra!
		// Callers using ApplyChromaDeltaGpu pass includeChroma = true (adds stepped levels [luma+chroma+lateCarry, luma+chroma, luma-only, 0]
		// so the governor sheds late carry first, then GPU chroma, then luma), and callers invoking ProcessFrameGpu without external
		// output textures pass includeRealTimeInternalOutputs = true so fallback engine-owned outputs are budgeted honestly.
		static VpSkeleton::VramUser MakeVramUser(
			int w, int h, int cellPx = kCanonicalBlockPx, Preset preset = Preset::Reference,
			bool includeChroma = false, bool includeRealTimeInternalOutputs = false,
			bool includeCpuStagingInputs = false,
			bool includeTwoFrameStatsPool = false,
			bool includeAnchoredCarry = false,
			bool includeLumaWeightsExport = false,
			bool includeRegionStagingInputs = false,
			bool includeBandRing = false,
			bool useNorm16Bands = false,
			uint64_t lateCarryBytes = 0);

		// Live allocated byte introspection over ALL persistent luma pl_tex members (UPG-MED-3: exact 1:1 match with Release(gpu)).
		uint64_t AllocatedPersistentLumaVramBytes() const;

		// Plan 6.6 / CHR-HIGH-3 / Pass 3A: Accessors for persistent post-gate luma cell weights, diagC, motionGate & explicit RefRole mapping.
		pl_tex LastLumaCellWeightsTex() const { return outLumaCellWeightsTex_; }
		pl_tex LastLumaCellDiagCTex() const { return outLumaCellDiagCTex_; }
		pl_tex LastLumaMotionGateTex() const { return outLumaMotionGateTex_; }
		pl_tex LastLumaFocusMapTex() const { return lastLumaFocusMapValid_ ? outLumaFocusMapTex_ : nullptr; }
		int LastLumaActiveRefCount() const { return lastLumaActiveRefCount_; }
		int LastLumaRefRole(int slot) const { return (slot >= 0 && slot < 3) ? lastLumaRefRoles_[slot] : -1; }

		// Pass 3A: Explicitly flush the 3-frame decoded-frame band ring cache (also called automatically on cut/resync/size/preset change).
		void FlushBandRingCache(pl_gpu gpu = nullptr);
		void InvalidateBandRingSeq(uint64_t seq);

		// Live allocated byte introspection over ALL 6 persistent chroma pl_tex members (exact 1:1 match with Release(gpu)).
		uint64_t AllocatedPersistentChromaVramBytes() const;

		// Live total allocated persistent VRAM bytes held by this engine (luma + chroma).
		uint64_t AllocatedPersistentVramBytes() const;

		// Zero-copy GPU-resident execution directly on caller-supplied pl_tex planes (ZERO CPU plane upload/download!).
		bool ProcessFrameGpu(
			pl_gpu gpu,
			pl_dispatch dispatch,
			const GpuFrameInput& in,
			GpuFrameOutput& out,
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena,
			StandInRegistry* standIns = nullptr);

		// Execute full TD v2 4-pass compute pipeline on CPU TdV2Plane inputs (routes through shared ExecuteGpuCore!).
		GpuProcessResult ProcessFrame(
			pl_gpu gpu,
			pl_dispatch dispatch,
			const FrameProcessInput& in,
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena,
			StandInRegistry* standIns = nullptr,
			const std::vector<uint8_t>* faceMaskOverride = nullptr);

		// Execute Chroma GPU Delta Apply Pass (cached member textures + 0-dispatch fast path for finite all-zero delta!).
		ChromaGpuApplyResult ApplyChromaDeltaGpu(
			pl_gpu gpu,
			pl_dispatch dispatch,
			const ChromaGpuApplyInput& in,
			StandInRegistry* standIns = nullptr);

	private:
		struct ActiveRefSpec
		{
			const TdV2Plane* cpuClean = nullptr; // Non-null only in ProcessFrame CPU upload path
			pl_tex gpuCleanTex = nullptr;        // Non-null in ProcessFrameGpu or carryCleanTex_
			uint64_t cleanSeq = kInvalidBandRingSeq; // B2/BLOCKER-1(d): monotonic frame sequence for safe bandRing_ keying
			bool useGpuCarry = false;
			int motionSlot = 0;                  // Motion texture slot in [0..2]
			int refRole = 0;                     // Independent A1 role: 0=PrevPeak, 1=NextPeak, 2=PrevPeak2, 3=Carry
			int frameSpan = 1;                   // Pass 4: positive frame span |t_cur - t_ref| for per-frame speed normalization (>= 1)
			const CellMotionField* motion = nullptr;
			bool cpuMotionOverriddenByPrepacked = false;
			bool isExactCopy = false;
			Homography3x3 cameraHomography;
			const std::vector<double>* focusConfidence = nullptr;
		};

		struct CoreDispatchParams
		{
			uint64_t seq = 0;
			int w = 0;
			int h = 0;
			int cellsW = 0;
			int cellsH = 0;
			int cellPx = kCanonicalBlockPx;
			int grainCellPx = kCanonicalBlockPx;
			ActiveRect active;
			pl_tex recYTex = nullptr;
			pl_tex curCleanTex = nullptr;
			bool hasCleanSplit = false;
			double inputCodeScale = 1.0;
			bool inputCodeAffine = true;
			double receivedInputCodeScale = 0.0;
			double outputCodeScale = 1.0;
			bool auto4k60LmOnlyActive = false;
			pl_tex motionVecTex = nullptr;       // Optional pre-packed GPU motion (3*cw x ch, fixed slots 0/1/2)
			pl_tex motionMetaTex = nullptr;      // Optional pre-packed GPU motion meta (3*cw x ch, fixed slots 0/1/2)
			uint8_t motionMetaFbSlotMask = 0x7u; // Bitmask of slots 0..2 carrying real FB error in prepacked motionMetaTex.w
			pl_tex cellPriorTex = nullptr;       // Optional pre-packed GPU cell prior (cw x ch)
			pl_tex faceMaskTex = nullptr;        // Optional pre-packed GPU Pass-1 face/non-rigid mask (cw x ch)
			pl_tex fastObjectMaskTex = nullptr;  // Pass 4: optional pre-packed GPU fast-object veto mask (cw x ch)
			pl_tex codecModelPbTex = nullptr;    // Optional explicit Field B CodecModel P_B (w x h R32F)
			pl_tex curLowBandTex = nullptr;      // Optional kBandMemo precomputed BandFromBase L = G(kSigmaBase) of curCleanY
			pl_tex regionFocusTex = nullptr;     // Optional Stage A4-1 GPU P11 focus map (cw x ch RGBA32F)
			pl_tex regionPriorsTex = nullptr;    // Optional Stage A4-1 GPU P12/kEdgeMap cell priors (cw x ch RGBA32F)
			pl_tex edgeMapTex = nullptr;         // Optional Stage A4-1 GPU per-pixel kEdgeMap (w x h R32F)
			const std::vector<double>* retainedGrainVar = nullptr;
			const std::vector<double>* cellStepScale = nullptr;
			const std::vector<uint8_t>* explicitFocusChangeCells = nullptr;
			const std::vector<uint8_t>* explicitDefocusedCells = nullptr;
			const std::vector<uint8_t>* faceMask = nullptr;
			const std::vector<uint8_t>* fastObjectMask = nullptr;
			const std::vector<double>* p11FocusConfidence = nullptr;
			const std::vector<double>* p12TextureDensity = nullptr;
			const std::vector<double>* edgeMapCells = nullptr;
			const TdV2Plane* edgeMapPlane = nullptr;
			Detail::ResolvedA2StepPrior a2{};
			bool hasStepPrior = false;
			PsdShape psdShape{};
			double fadeKeep = 1.0;
			bool transformIdentified8x8 = false;
			QualityPattern::FrameRole frameRole = QualityPattern::FrameRole::Unknown;
			bool isConfirmedPeak = false;
			bool isPulldownRepeat = false;
			bool cacheCurBandsInRing = true;
			Homography3x3 stepCameraHomography;
			int anchoredCarryRefIdx = -1;
			bool hasAnchorComposedMotion = false;
			const CellMotionField* anchorComposedMotion = nullptr;
			bool hasDirectPeakToPeakMotion = false;
			const CellMotionField* directPeakToPeakMotion = nullptr;
			pl_tex outYTex = nullptr;
			pl_tex outCleanTex = nullptr;
			pl_tex outDeltaTex = nullptr;
			pl_tex outTdMapsTex = nullptr;
			pl_tex outDiagFlagsTex = nullptr;
			pl_tex outGuardCellTex = nullptr;
			pl_tex outWarpDiagTex = nullptr;
			pl_tex outLumaCellWeightsTex = nullptr;
			pl_tex outLumaCellDiagCTex = nullptr;
			pl_tex outLumaMotionGateTex = nullptr;
			pl_tex outLumaFocusMapTex = nullptr;
			bool readbackCellDiag = false;
		};

		struct CoreDispatchOutcome
		{
			int dispatches = 0;
			size_t guardViolationCells = 0;
			size_t guardUnreachableCells = 0; // P-TD C6: cells whose 0.98 energy bar add-back cannot reach (f = 1, visible)
			size_t focusVetoCells = 0;
			size_t faceMaskedCells = 0;
			size_t nonFiniteCells = 0;
			size_t singularCells = 0;
			size_t singleRefA2Cells = 0;
			size_t borderBilinearPixels = 0;
			size_t cellsLimited = 0;
			bool carryReset = false;
			bool scratchShort = false;
			bool usedExternalBandMemo = false;
			bool driftReducedSearchUsed = false;
			bool usedNorm16Bands = false;
			uint64_t bandRingHits = 0;
			uint64_t bandRingMisses = 0;
			uint64_t bandRingServedRefs = 0;
			uint64_t bandRingWarpFallbackRefs = 0;
			size_t tdMapsResidualSaturatedCells = 0;
			size_t voterCarryVetoCells = 0;
			size_t dpbKalmanUpdatedCells = 0;
			bool fadeFrozenBank = false;
			bool realTimeLmOnlyActive = false;
			size_t fastObjectMaskedCells = 0;
			// P-TD C8/C8b (owner 12-05 O2): no upstream split this frame.
			size_t noSplitCarrySkips = 0;            // carry/anchor/bank writes suppressed this frame
			bool noSplitFineBandUntouched = false;   // fine band left untouched (per-frame L+M-only behaviour)
			std::vector<TdMapsView::Block> tdMaps;
		};

		struct ScratchSet
		{
			// Preset::Reference full-res RGBA32F bands
			pl_tex curBands = nullptr;
			pl_tex refBands[kMaxGpuRefs] = {};
			pl_tex bandTmpH = nullptr;
			// Preset::RealTime compact bands (full-res FP32 RG32F (M,H) + half-res FP32 RG32F (L,D3))
			pl_tex curBandsMH = nullptr;
			pl_tex refBandsMH[kMaxGpuRefs] = {};
			pl_tex curBandsLD3 = nullptr;
			pl_tex refBandsLD3[kMaxGpuRefs] = {};
			pl_tex bandHalfTmp = nullptr;
			// Common scratch
			pl_tex warpedVal = nullptr;
			pl_tex refFlags[2] = {};
			pl_tex deltaScratch = nullptr;
			pl_tex fineDiffScratch = nullptr;
			bool deltaScratchIsPackedR32F = false;
			pl_tex motionGate = nullptr;
			pl_tex cellWeights = nullptr;
			pl_tex cellDiagC = nullptr;
			pl_tex cellStats = nullptr;
			pl_tex cellFocus = nullptr;

			bool AllNonNull(bool compactBands) const
			{
				if ((!compactBands && !warpedVal) || !refFlags[0] || !refFlags[1] || !deltaScratch ||
				    !motionGate || !cellWeights || !cellDiagC || !cellStats || !cellFocus)
				{
					return false;
				}
				if (compactBands)
				{
					if (!curBandsMH || !curBandsLD3 || !bandHalfTmp)
						return false;
					for (int i = 0; i < kMaxGpuRefs; ++i)
						if (!refBandsMH[i] || !refBandsLD3[i])
							return false;
					return true;
				}
				if (!curBands || !bandTmpH)
					return false;
				for (int i = 0; i < kMaxGpuRefs; ++i)
					if (!refBands[i])
						return false;
				return true;
			}
		};

		bool ExecuteGpuCore(
			pl_gpu gpu,
			pl_dispatch dispatch,
			const CoreDispatchParams& p,
			const ActiveRefSpec* refSpecs,
			int refCount,
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena,
			CoreDispatchOutcome& oc,
			StandInRegistry* standIns);

		bool EnsurePrivateScratch(pl_gpu gpu, int w, int h, int wHalf, int hHalf, int cw, int ch, bool compactBands, bool useNorm16Bands,
		                          pl_fmt fmtR16, pl_fmt fmtR32, pl_fmt fmtBandRG, pl_fmt fmtRG32, pl_fmt fmtRGBA32, ScratchSet& out);

	public:
		static constexpr int kBandRingSlots = DelayBudget::kDesignDepth + 2;

		// Owner 2026-12-09 TD Pre-Compute Contract (Step 2 / Stage 4): read-only check whether a decoded frame's
		// (seq, srcTex, sourceBits, w, h, active, compact, norm16) band split is already warm in bandRing_.
		bool HasWarmBandRingFrame(uint64_t seq, pl_tex srcTex, int sourceBits = 0, const ActiveRect& active = ActiveRect{},
			double inCodeScale = 1.0, bool inCodeAffine = true) const
		{
			if (!cfg_.IsEnabled() || srcTex == nullptr || seq == kInvalidBandRingSeq)
				return false;
			const int effBits = (sourceBits == 0) ? cfg_.sourceBits : sourceBits;
			if (effBits < 8 || effBits > 16 || !(PeakCodeForBits(effBits) > 0.0))
				return false;
			const int w = srcTex->params.w;
			const int h = srcTex->params.h;
			if (w <= 0 || h <= 0 || !BandRingActiveForDims(cfg_, w, h))
				return false;
			ActiveRect ar = active.Empty() ? ActiveRect{ 0, 0, w, h } : active;
			ar.x0 = (std::max)(0, (std::min)(ar.x0, w));
			ar.y0 = (std::max)(0, (std::min)(ar.y0, h));
			ar.x1 = (std::max)(ar.x0, (std::min)(ar.x1, w));
			ar.y1 = (std::max)(ar.y0, (std::min)(ar.y1, h));
			if (ar.Empty())
				return false;
			const bool compact = Detail::UseCompactHalfLow(cfg_);
			const bool wantNorm16 = compact && ShouldUseNorm16BandsForBits(cfg_, effBits);
			const double effTopSigma = ClampHBandTopSigma(cfg_.hBandTopSigma);
			const double effScale = (std::isfinite(inCodeScale) && inCodeScale > 1e-6) ? inCodeScale : 1.0;
			for (int i = 0; i < kBandRingSlots; ++i)
			{
				const BandRingSlot& s = bandRing_[i];
				if (s.valid && s.srcTex == srcTex && s.seq == seq &&
				    s.w == w && s.h == h && s.sourceBits == effBits &&
				    s.compact == compact && s.norm16 == wantNorm16 &&
				    std::fabs(s.inCodeScale - effScale) <= 1e-4 &&
				    s.inCodeAffine == inCodeAffine &&
				    std::fabs(s.topSigma - effTopSigma) <= 1e-6 &&
				    (active.Empty() || (s.active.x0 == ar.x0 && s.active.y0 == ar.y0 &&
				                        s.active.x1 == ar.x1 && s.active.y1 == ar.y1)))
				{
					return compact ? (s.mhTex != nullptr && s.ld3Tex != nullptr) : (s.fullTex != nullptr);
				}
			}
			return false;
		}

		// Owner 2026-12-09 TD Pre-Compute Contract (Step 2 / Stage 4): pre-computes a queued future frame's L/M/H
		// band decomposition into bandRing_ ahead of render (post-present spare slot) so both prevPeak and
		// nextPeak hit warm bandRing_ slots with 0 cold-ref band splits on the render thread.
		// sourceBits == 0 inherits cfg_.sourceBits (rejects PeakCodeForBits(effBits) <= 0.0).
		bool PrecomputeBandRingFrame(
			pl_gpu gpu,
			pl_dispatch dispatch,
			uint64_t seq,
			pl_tex srcTex,
			const ActiveRect& active,
			int sourceBits = 0,
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena = nullptr,
			double inputCodeScale = 1.0,
			bool inputCodeAffine = true);

		void SetProtectedBandRingSeqs(const uint64_t* seqs, size_t count)
		{
			protectedBandRingCount_ = (std::min)(count, protectedBandRingSeqs_.size());   // VPV-FALLBACK none: fixed ring cap
			for (size_t i = 0; i < protectedBandRingCount_; ++i)
				protectedBandRingSeqs_[i] = seqs[i];
		}

		void InvalidateBandRingTex(pl_tex srcTex)
		{
			if (srcTex == nullptr)
				return;
			for (int i = 0; i < kBandRingSlots; ++i)
			{
				if (bandRing_[i].valid && !bandRing_[i].boundInRender && bandRing_[i].srcTex == srcTex)
				{
					bandRing_[i].valid = false;
					bandRing_[i].srcTex = nullptr;
					bandRing_[i].seq = 0;
					bandRing_[i].sourceBits = 0;
				}
			}
		}

		bool HasOneHopCarrySlot(uint64_t seq, int w, int h) const
		{
			if (!cfg_.IsEnabled() || seq == kInvalidBandRingSeq || seq < 1u)
				return false;
			const int maxAncAge = cfg_.enableDpbDetailBankV2
				? (cfg_.maxDpbBankAgeFrames > 0 ? cfg_.maxDpbBankAgeFrames : 4 * kContractBackRefs)
				: (cfg_.maxAnchorAgeFrames > 0 ? cfg_.maxAnchorAgeFrames : kContractBackRefs);
			if (cfg_.enableAnchoredCarry && hasAnchor_ && anchorCleanTex_ != nullptr &&
			    anchorW_ == w && anchorH_ == h && anchorAgeFrames_ >= 1 && anchorAgeFrames_ <= maxAncAge)
			{
				return anchorSeq_ != kInvalidBandRingSeq && (anchorSeq_ + 1u == seq);
			}
			if (cfg_.enableCarryForward && hasCarry_ && carryCleanTex_ != nullptr && carryW_ == w && carryH_ == h)
			{
				return carrySeq_ != kInvalidBandRingSeq && (carrySeq_ + 1u == seq);
			}
			return false;
		}

		// Preview multi-hop (anchorAgeFrames_ >= 2) composed camera homography H_{cur->anchor} for prepacked motion Slot 2.
		bool PreviewCarrySlotHomography(
			uint64_t seq, int w, int h, const ActiveRect& activeRect,
			const Homography3x3& stepCameraHomography,
			Homography3x3& outComposedH, int& outAgeFrames, bool& outMissingChain,
			bool isCutOrResync = false, double fadeKeep = 1.0) const
		{
			outComposedH = Homography3x3{};
			outAgeFrames = 0;
			outMissingChain = false;
			if (!cfg_.IsEnabled() || isCutOrResync || !(std::isfinite(fadeKeep) && fadeKeep > 0.0) ||
			    seq == kInvalidBandRingSeq || seq < 1u)
				return false;
			const int maxAncAge = cfg_.enableDpbDetailBankV2
				? (cfg_.maxDpbBankAgeFrames > 0 ? cfg_.maxDpbBankAgeFrames : 4 * kContractBackRefs)
				: (cfg_.maxAnchorAgeFrames > 0 ? cfg_.maxAnchorAgeFrames : kContractBackRefs);
			if (!cfg_.enableAnchoredCarry || !hasAnchor_ || anchorCleanTex_ == nullptr ||
			    anchorW_ != w || anchorH_ != h || anchorAgeFrames_ < 2 || anchorAgeFrames_ > maxAncAge ||
			    anchorSeq_ == kInvalidBandRingSeq || !hasLastSeq_ ||
			    (lastSeq_ + 1u != seq) ||
			    (anchorSeq_ + static_cast<uint64_t>(anchorAgeFrames_) != seq))
			{
				return false;
			}
			outAgeFrames = anchorAgeFrames_;
			if (!cfg_.enableDpbDetailBankV2 || !cfg_.enableDpbHomographyTracking)
			{
				outMissingChain = true;
				return false;
			}
			Homography3x3 previewH = anchorHomography_;
			const ActiveRect effAr = activeRect.Empty() ? ActiveRect::Full(w, h) : activeRect.ClampedTo(w, h);
			if (!AdvanceAnchorHomography(previewH, stepCameraHomography, anchorAgeFrames_,
			                             effAr.x0, effAr.y0, effAr.x1, effAr.y1) || !previewH.valid)
			{
				outMissingChain = true;
				return false;
			}
			outComposedH = previewH;
			return true;
		}

		// Advances internal ParamSsboPool generation at most once per unique host rendered frame.
		void BeginRenderFrame(uint64_t renderKey) noexcept
		{
			renderKeyArmed_ = true;
			armedRenderKey_ = renderKey;
			paramSsboPool_.BeginRenderFrame(renderKey);
		}

		uint64_t ParamSsboFrameGen() const noexcept { return paramSsboPool_.frameGen; }

		bool ComputeQualityEvidenceGpu(
			pl_gpu gpu,
			pl_dispatch dp,
			pl_tex curBandsTex,
			pl_tex prevWarpedBandsTex,
			pl_tex curCleanTex,
			pl_tex cellPriorTex,
			pl_tex motionVecTex,
			pl_tex motionMetaTex,
			pl_tex outQualityCellsTex,
			int w,
			int h,
			const ActiveRect& active,
			int sourceBits,
			AlignedSharpnessSummary* outSharpness = nullptr,
			double* outMeanGridFreeStep = nullptr,
			StandInRegistry* standIns = nullptr,
			float inputCodeScale = 1.0f,
			pl_tex prevCellPriorTex = nullptr);

	private:
		void DestroyPrivateScratch(pl_gpu gpu);

		bool EnsureDummySampledTex(pl_gpu gpu, pl_fmt fmtRGBA32);

		void RecordAnchorSampleSig(const TdV2Plane& plane);

		bool MatchesAnchorSampleSig(const TdV2Plane& plane) const;

		Config cfg_;
		pl_gpu ownerGpu_ = nullptr;
		bool hasCarry_ = false;
		int carryW_ = 0;
		int carryH_ = 0;
		ActiveRect carryActive_{};
		int lastProcessedW_ = 0;
		int lastProcessedH_ = 0;
		ActiveRect lastProcessedActive_{};
		uint64_t carrySeq_ = kInvalidBandRingSeq;
		bool hasAnchor_ = false;
		int anchorW_ = 0;
		int anchorH_ = 0;
		ActiveRect anchorActive_{};
		int anchorAgeFrames_ = 0;
		uint64_t anchorSeq_ = kInvalidBandRingSeq;
		int ancBarSlot_ = 0;
		pl_tex anchorSourceTex_ = nullptr;
		std::vector<double> anchorSampleSig_;
		bool hasAnchorSampleSig_ = false;
		int anchorSampleW_ = 0;
		int anchorSampleH_ = 0;
		bool hasLastSeq_ = false;
		uint64_t lastSeq_ = 0;
		double elapsedSec_ = 0.0;
		A2ePriorHistory a2eHistory_;
		static constexpr int kMaxGpuEbRoles = 4; // Canonical RefRole EB slots: 0=PrevPeak, 1=NextPeak, 2=PrevPeak2, 3=Carry/AnchoredCarry
		std::array<A2ePriorHistory, kMaxGpuEbRoles> a2eHistoryPerRef_;
		CoverageAdaptiveKState coverageAdaptiveState_;
		struct BandRingSlot
		{
			bool valid = false;
			uint64_t seq = 0;
			pl_tex srcTex = nullptr;
			int w = 0;
			int h = 0;
			int sourceBits = 0;
			ActiveRect active;
			bool compact = false;
			bool norm16 = false;
			double topSigma = 0.0;
			double inCodeScale = 1.0;
			bool inCodeAffine = true;
			bool boundInRender = false;
			uint64_t lruTick = 0;
			pl_tex fullTex = nullptr;
			pl_tex mhTex = nullptr;
			pl_tex ld3Tex = nullptr;
		};
		BandRingSlot bandRing_[kBandRingSlots] = {};
		uint64_t bandRingTick_ = 0;
		std::array<uint64_t, kBandRingSlots> protectedBandRingSeqs_ = {};
		size_t protectedBandRingCount_ = 0;
		pl_tex carryCleanTex_ = nullptr;
		pl_tex anchorCleanTex_ = nullptr;
		pl_tex anchorBarredTex_[2] = {};
		pl_tex anchorPrecTex_[2] = {};
		int anchorPrecSlot_ = 0;
		Homography3x3 anchorHomography_{};
		pl_tex cellDriftTex_ = nullptr;
		pl_tex dummySampledTex_[4] = {};

		// Owned private scratch textures (used ONLY when arena == nullptr).
		pl_tex privCurBands_ = nullptr;
		pl_tex privRefBands_[kMaxGpuRefs] = {};
		pl_tex privBandTmpH_ = nullptr;
		pl_tex privCurBandsMH_ = nullptr;
		pl_tex privRefBandsMH_[kMaxGpuRefs] = {};
		pl_tex privCurBandsLD3_ = nullptr;
		pl_tex privRefBandsLD3_[kMaxGpuRefs] = {};
		pl_tex privBandHalfTmp_ = nullptr;
		pl_tex privWarpedVal_ = nullptr;
		pl_tex privRefFlags_[2] = {};
		pl_tex privDeltaScratch_ = nullptr;
		pl_tex privFineDiffScratch_ = nullptr;
		pl_tex privDeltaPocsScratch_ = nullptr;  // Lazy RG32F scratch allocated ONLY when runDctPocs bypasses packed R32F
		pl_tex privMotionGate_ = nullptr;
		pl_tex privCellWeights_ = nullptr;
		pl_tex privCellDiagC_ = nullptr;
		pl_tex privCellStats_ = nullptr;
		pl_tex privCellFocus_ = nullptr;

		// Owned IO staging and readback textures (inOwnGrainTex_ eliminated by fused Pass 4!).
		pl_tex inRecYTex_ = nullptr;
		pl_tex inCleanYTex_ = nullptr;
		pl_tex inRefCleanTex_ = nullptr;
		pl_tex inCodecModelPbTex_ = nullptr;
		pl_tex inMotionVecTex_ = nullptr;
		pl_tex inMotionMetaTex_ = nullptr;
		pl_tex inCellPriorTex_ = nullptr;
		pl_tex inFaceMaskTex_ = nullptr;
		pl_tex inFastObjectMaskTex_ = nullptr;
		pl_tex inAnchorCompMvTex_ = nullptr;
		pl_tex inDirectP2pMvTex_ = nullptr;
		pl_tex inRegionFocusTex_ = nullptr;
		pl_tex inRegionPriorsTex_ = nullptr;
		pl_tex inEdgeMapTex_ = nullptr;
		pl_tex cellRegionAuxTex_ = nullptr;
		pl_tex cellRefBandEnergyTex_ = nullptr;
		pl_tex bandRingFiniteTex_ = nullptr;
		pl_tex outYTex_ = nullptr;
		pl_tex outCleanTex_ = nullptr;
		pl_tex outDeltaTex_ = nullptr;
		pl_tex outTdMapsTex_ = nullptr;
		pl_tex outDiagFlagsTex_ = nullptr;
		pl_tex outGuardCellTex_ = nullptr;
		pl_tex guardDilTex_ = nullptr; // P-TD C7: R32F cells, 3x3-dilated guard add-back fractions read by Pass 4B
		pl_tex outWarpDiagTex_ = nullptr;
		pl_tex outLumaCellWeightsTex_ = nullptr;
		pl_tex outLumaCellDiagCTex_ = nullptr;
		pl_tex outLumaMotionGateTex_ = nullptr;
		pl_tex outLumaFocusMapTex_ = nullptr;
		int lastLumaRefRoles_[3] = { -1, -1, -1 };
		int lastLumaActiveRefCount_ = 0;

		// TD-U4 + M-9 + Speedup #2: Compact 3x2 EB prior, 3*cw x ch EB prep scratch, GPU rolling-median ring (2 x 32x6),
		// 2-slot counter summary ring, + optional 2-frame same-role stats snapshots.
		pl_tex ebPriorTex_ = nullptr;
		pl_tex ebPriorRawTex_ = nullptr;
		pl_tex ebScratchTex_ = nullptr;
		pl_tex ebHistTex_[2] = {};
		int ebHistSlot_ = 0;
		int ebHistWriteIdx_ = 0;
		uint32_t ebGopEpoch_ = 0;
		bool ebHistResetPending_ = true;
		bool gpuEbHistoryWarm_ = false;
		pl_tex counterSummaryTex_[2] = {};
		int csumSlot_ = 0;
		bool csumPrevReady_ = false;
		double lastActiveCellFraction_ = -1.0;
		pl_tex prevRoleStatsTex_[3] = {};
		pl_tex prevRoleRefEnergyTex_[3] = {};
		bool hasPrevRoleStats_[3] = {};
		int prevRoleStatsCw_[3] = {};
		int prevRoleStatsCh_[3] = {};
		int prevRoleStatsK_[3] = {};
		int prevRoleStatsRoles_[3][3] = {};
		double prevRoleStatsTimeSec_[3] = {};

		// Cached Chroma GPU Apply textures (Speedup 7: reused across frames, freed in Release(gpu)).
		pl_tex chromaCodedDeltaTex_ = nullptr;
		pl_tex chromaDelivUvTex_ = nullptr;
		pl_tex chromaDelivRgbTex_ = nullptr;
		pl_tex chromaOutUvTex_ = nullptr;
		pl_tex chromaOutRgbTex_ = nullptr;
		pl_tex chromaOutDeltaTex_ = nullptr;

		// Reusable per-pass readonly parameter SSBO pool for compute passes exceeding D3D11's 14-slot CBV limit.
		VpvGpu::ParamSsboPool paramSsboPool_;

		// Composed GLSL pass-header caches (keyed by every compile-time #define input; cleared in Release()).
		struct SeedHeaderKey
		{
			int w = 0;
			int h = 0;
			int cw = 0;
			int ch = 0;
			int cellPx = 0;
			bool useInCodeScale = false;
			bool useInCodeAffine = true;
			bool useRecCodeScale = false;
			bool useOutCodeScale = false;

			bool operator==(const SeedHeaderKey& o) const
			{
				return w == o.w && h == o.h && cw == o.cw && ch == o.ch && cellPx == o.cellPx &&
				       useInCodeScale == o.useInCodeScale && useInCodeAffine == o.useInCodeAffine &&
				       useRecCodeScale == o.useRecCodeScale && useOutCodeScale == o.useOutCodeScale;
			}
		};
		struct SeedHeaderCache
		{
			bool valid = false;
			SeedHeaderKey key{};
			std::string staticGeom;
			std::string anchorSeedHdr;
			std::array<std::string, 32> seedCopyHdr;

			void Clear() { *this = SeedHeaderCache{}; }
		};

		struct ChromaApplyHeaderKey
		{
			int dW = 0;
			int dH = 0;
			int dSubX = 0;
			int dSubY = 0;
			int cSubX = 0;
			int cSubY = 0;

			bool operator==(const ChromaApplyHeaderKey& o) const
			{
				return dW == o.dW && dH == o.dH && dSubX == o.dSubX && dSubY == o.dSubY &&
				       cSubX == o.cSubX && cSubY == o.cSubY;
			}
		};
		struct ChromaApplyHeaderCache
		{
			bool valid = false;
			ChromaApplyHeaderKey key{};
			std::string hdr;

			void Clear() { *this = ChromaApplyHeaderCache{}; }
		};

		struct QualityEvHeaderKey
		{
			int w = 0;
			int h = 0;
			int cw = 0;
			int ch = 0;
			int cellPx = 0;
			int sourceBits = 0;
			double topSigma = 0.0;
			bool bilinearWarp = false;
			bool useInCodeScale = false;
			bool usePrevCellPrior = false;

			bool operator==(const QualityEvHeaderKey& o) const
			{
				return w == o.w && h == o.h && cw == o.cw && ch == o.ch &&
				       cellPx == o.cellPx && sourceBits == o.sourceBits &&
				       topSigma == o.topSigma && bilinearWarp == o.bilinearWarp &&
				       useInCodeScale == o.useInCodeScale &&
				       usePrevCellPrior == o.usePrevCellPrior;
			}
		};
		struct QualityEvHeaderCache
		{
			bool valid = false;
			QualityEvHeaderKey key{};
			std::string hdr;

			void Clear() { *this = QualityEvHeaderCache{}; }
		};

		struct CoreHeaderKey
		{
			int w = 0;
			int h = 0;
			int cw = 0;
			int ch = 0;
			int cellPx = 0;
			int sourceBits = 0;
			bool compactBands = false;
			bool useNorm16Bands = false;
			bool phaseAEarlyOut = false;
			bool bilinearWarp = false;
			bool checkerboardStats = false;
			bool enableAqStepScaling = false;
			bool needLumaStats = false;
			bool anyRegionFeature = false;
			bool hasExtFocus = false;
			bool enableActiveCornerHuberRenorm = false;
			bool enableFocusMapBokehGate = false;
			bool exportFocusMap = false;
			bool useDeltaPackedR32F = false;
			bool useSmoothR32F = false;
			bool useInCodeScale = false;
			bool useInCodeAffine = true;
			bool useRecCodeScale = false;
			bool useOutCodeScale = false;
			double topSigma = 0.0;

			bool operator==(const CoreHeaderKey& o) const
			{
				return w == o.w && h == o.h && cw == o.cw && ch == o.ch &&
				       cellPx == o.cellPx && sourceBits == o.sourceBits &&
				       compactBands == o.compactBands && useNorm16Bands == o.useNorm16Bands &&
				       phaseAEarlyOut == o.phaseAEarlyOut && bilinearWarp == o.bilinearWarp &&
				       checkerboardStats == o.checkerboardStats &&
				       enableAqStepScaling == o.enableAqStepScaling &&
				       needLumaStats == o.needLumaStats &&
				       anyRegionFeature == o.anyRegionFeature &&
				       hasExtFocus == o.hasExtFocus &&
				       enableActiveCornerHuberRenorm == o.enableActiveCornerHuberRenorm &&
				       enableFocusMapBokehGate == o.enableFocusMapBokehGate &&
				       exportFocusMap == o.exportFocusMap &&
				       useDeltaPackedR32F == o.useDeltaPackedR32F &&
				       useSmoothR32F == o.useSmoothR32F &&
				       useInCodeScale == o.useInCodeScale &&
				       useInCodeAffine == o.useInCodeAffine &&
				       useRecCodeScale == o.useRecCodeScale &&
				       useOutCodeScale == o.useOutCodeScale &&
				       topSigma == o.topSigma;
			}
		};
		struct CoreHeaderCache
		{
			bool valid = false;
			CoreHeaderKey key{};
			std::string staticGeom;
			std::string norm16Defines;
			std::string phaseADefine;
			std::string motionGateHdr;
			std::string refBandHdrH;
			std::string refBandHdrHTrack;
			std::string refBandHdrV;
			std::string rtCurFineHdr;
			std::string rtCurFineHdrWarped;
			std::string rtCurFineHdrTrack;
			std::string rtHalf2DHdr;
			std::array<std::string, 2> memoHdr;
			std::string warpHdr;
			std::string warpFineDownHdr;
			std::string warpBandHdr;
			std::array<std::string, 2> ancHdr;
			std::string drHdr;
			std::array<std::string, 3> p2aHdr;
			std::string p2bSharedHdr;
			std::string ebRedHdr;
			std::string ebHistHdr;
			std::string p2bHdr;
			std::array<std::string, 48> bHdr;
			std::string p3bDctHdr;
			std::array<std::string, 8> lmHdr;
			std::array<std::string, 16> p4Hdr;
			std::array<std::string, 2> sgHdr;
			std::string dilGuardHdr; // P-TD C7: td_v2_p4c_dilate_guard header
			std::string dpbKalmanHdr;
			std::string dpbKalmanDirectHdr;
			std::string anchorUpdateHdr;
			std::string dpbInitPrecHdr;
			std::string csumHdr;

			void Clear() { *this = CoreHeaderCache{}; }
		};

		SeedHeaderCache seedHeaderCache_;
		ChromaApplyHeaderCache chromaApplyHeaderCache_;
		QualityEvHeaderCache qualityEvHeaderCache_;
		CoreHeaderCache coreHeaderCache_;

		// Tracks whether ebPriorTex_ already holds all zeros when EB/A2e priors are disabled.
		bool ebPriorIsZeroed_ = false;
		// Tracks whether outLumaFocusMapTex_ was written by td_v2_p2a_cell_stats on the latest frame.
		bool lastLumaFocusMapValid_ = false;
		bool renderKeyArmed_ = false;
		uint64_t armedRenderKey_ = UINT64_MAX;

		// Reusable cell-grid host staging/readback scratch buffers (freed in Release()).
		std::vector<float> scratchZeroBuf_;
		std::vector<float> scratchMotVecBuf_;
		std::vector<float> scratchMotMetaBuf_;
		std::vector<float> scratchFloatBuf_;
		std::vector<float> scratchMapsBuf_;
		std::vector<float> scratchDiagBuf_;
		std::vector<float> scratchGuardBuf_;
		std::vector<float> scratchWarpDiagBuf_;

		std::string lastError_;
		uint64_t failures_ = 0;
		int lastDispatchCount_ = 0;
		bool scratchShort_ = false;
		FeatureTextureIdle::Releaser idleReleaser_;
	};

} // namespace Gpu
} // namespace TdV2
