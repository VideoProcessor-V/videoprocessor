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
// Header-only, C++14/17, no Windows headers.
#pragma once

#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>

#include <VP-V/core/ScratchArena.h>
#include <VP-V/core/VramGovernor.h>
#include <VP-V/core/VramUsers.h>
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
		// TD K reference selector diagnostics (mirror FrameProcessResult; zero / Peaks at the defaults):
		RefSelectorPolicy refSelectorPolicy = RefSelectorPolicy::Peaks;
		int selectorWanted = 0;
		int selectorPicked = 0;
		std::array<int, static_cast<size_t>(RefSkipReason::Count)> selectorSkipped = {};
		size_t selfRefsRejected = 0;
		bool peakTargetFrame = false;
		size_t peakTargetRefCount = 0;
		size_t bandMaskedRefSlots = 0;
		int dispatchCount = 0;
		size_t guardViolationCells = 0;
		size_t focusVetoCells = 0;
		// TD pkg G: GPU twin of FrameProcessResult::focusChangeCells (per-cell luma rack-focus change; filled from the
		// cell-diagnostic readback, cell_diag_flags.x == 1).
		std::vector<uint8_t> focusChangeCells;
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
		size_t voterCarryVetoCells = 0;          // Pass 3C Layer 1: L-band 2-vs-1 voter vetoed cells
		size_t dpbKalmanUpdatedCells = 0;        // Pass 3C: progressive Kalman updated bank cells
		bool dpbHomographyUsed = false;          // Pass 3C: single-resample composed H_{key->t} active
		bool flashAbstained = false;             // s3.5: P4 flash abstained (K=0, bank preserved)
		bool resyncReset = false;                // s3.5: cold-start resync flush (no frame-0 seed)
		bool fadeFrozenBank = false;             // s3.5: U7 fade froze bank updates
		bool pulldownRepeatSkipped = false;      // s3.5: 3:2 pulldown repeat skipped age/bank advance
		bool realTimeLmOnlyActive = false;       // Pass 4: RealTime L+M-only tier active (H-band untouched)
		size_t fastObjectMaskedCells = 0;        // Pass 4: fast-object mask hard-zeroed cells
		bool fableEnergyEstimatorActive = false; // TD-OPT-1: blind c came from the Fable band-energy estimator this frame
		// TD-OPT-2 Step-0 harness diagnostics (filled only when FrameProcessInput::exportCellDiagnostics, else empty), with the
		// CPU's names, layout and NaN convention: [band][ref slot][cell] final blind c handed to the solver, own-cell C_kk.
		std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3> diagCellC;
		std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3> diagOwnCkk;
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
		pl_tex receivedYTex = nullptr;           // Required when enabled: w x h R32F (sampleable)
		pl_tex cleanYTex = nullptr;              // Optional: w x h R32F grain-free clean (null => uses receivedYTex)
		bool hasCleanSplit = false;              // True when cleanYTex is upstream P10g grain-free clean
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
		Homography3x3 stepCameraHomography;

		// TD-OPT-2 Step-0 harness only (mirrors FrameProcessInput::exportCellDiagnostics): read back the per-cell final blind c
		// and own-cell C_kk into GpuFrameOutput::diagCellC / diagOwnCkk. Off = no extra pass, write, texture or readback.
		bool exportCellDiagnostics = false;

		// TD K reference selector inputs (mirror FrameProcessInput; read only by RefSelectorPolicy != Peaks). With pre-packed
		// motion textures only prev peak (slot 0) and next peak (slot 1) have a fixed motion slot: every other selected
		// candidate is skipped visibly (MotionFieldStandIn), as prevPeak2 is today.
		GpuReferenceInput nextPeak2;
		struct GpuNeighbourInput
		{
			GpuReferenceInput ref;
			RefSide side = RefSide::Past;
			RefKind kind = RefKind::Neighbour;
			bool crossesCut = false;
		};
		std::vector<GpuNeighbourInput> neighbours;
		int usableLeadE = -1;
	};

	struct GpuFrameOutput
	{
		// Caller-provided GPU output targets (zero readback!).
		// In Mode::Shadow, outputYTex is NOT written (caller retains receivedYTex bit-exact).
		pl_tex outputYTex = nullptr;             // w x h R32F (storable)
		pl_tex outputCleanTex = nullptr;         // Optional: w x h R32F (storable)
		pl_tex tdDeltaTex = nullptr;             // Optional: w x h RG32F (storable)
		pl_tex tdMapsTex = nullptr;              // Optional: cw x 3*ch RGBA32F (storable)
		pl_tex diagFlagsTex = nullptr;           // Optional: cw x ch RGBA32F (storable)
		pl_tex guardCellTex = nullptr;           // Optional: cw x ch RG32F (storable)
		pl_tex warpDiagTex = nullptr;            // Optional: cw x ch RG32F (storable)
		pl_tex lumaCellWeightsTex = nullptr;     // Optional (or populated from engine persistent copy): 3*cw x ch RGBA32F for Plan 6.6 chroma reuse_luma
		pl_tex lumaCellDiagCTex = nullptr;       // Optional Pass 3A lean chroma reuse: 3*cw x ch RGBA32F
		pl_tex lumaMotionGateTex = nullptr;      // Optional Pass 3A shared motion gate: 3*cw x ch RGBA32F

		// When true, reads back tiny cell-grid diagnostics to populate counters, tdMaps, and StandInRegistry.
		// When false (zero-copy realtime render loop), performs ZERO GPU->CPU downloads!
		bool readbackCellDiagnostics = false;

		// Metadata & counters (cell counters populated when readbackCellDiagnostics == true).
		int cellsW = 0;
		int cellsH = 0;
		size_t activeRefCount = 0;
		// TD K reference selector diagnostics (mirror FrameProcessResult; zero / Peaks at the defaults):
		RefSelectorPolicy refSelectorPolicy = RefSelectorPolicy::Peaks;
		int selectorWanted = 0;
		int selectorPicked = 0;
		std::array<int, static_cast<size_t>(RefSkipReason::Count)> selectorSkipped = {};
		size_t selfRefsRejected = 0;
		bool peakTargetFrame = false;
		size_t peakTargetRefCount = 0;
		size_t bandMaskedRefSlots = 0;
		int dispatchCount = 0;
		size_t guardViolationCells = 0;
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
		size_t voterCarryVetoCells = 0;          // Pass 3C Layer 1: L-band 2-vs-1 voter vetoed cells
		size_t dpbKalmanUpdatedCells = 0;        // Pass 3C: progressive Kalman updated bank cells
		bool dpbHomographyUsed = false;          // Pass 3C: single-resample composed H_{key->t} active
		bool flashAbstained = false;             // s3.5: P4 flash abstained (K=0, bank preserved)
		bool resyncReset = false;                // s3.5: cold-start resync flush (no frame-0 seed)
		bool fadeFrozenBank = false;             // s3.5: U7 fade froze bank updates
		bool pulldownRepeatSkipped = false;      // s3.5: 3:2 pulldown repeat skipped age/bank advance
		bool realTimeLmOnlyActive = false;       // Pass 4: RealTime L+M-only tier active (H-band untouched)
		size_t fastObjectMaskedCells = 0;        // Pass 4: fast-object mask hard-zeroed cells
		bool fableEnergyEstimatorActive = false; // TD-OPT-1: blind c came from the Fable band-energy estimator this frame
		bool succeeded = false;
		std::string lastError;
		std::vector<TdMapsView::Block> tdMaps;
		// TD-OPT-2: filled only when GpuFrameInput::exportCellDiagnostics (else empty); CPU names, layout and NaN convention.
		std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3> diagCellC;
		std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3> diagOwnCkk;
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
		                      bool blitDst = false)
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
			return pl_tex_recreate(gpu, &tex, &tp);
		}

		inline bool ClearTexZeroR32(pl_gpu gpu, pl_tex tex, int w, int h)
		{
			if (!gpu || !tex || w <= 0 || h <= 0)
				return false;
			if (tex->params.blit_dst)
			{
				const float zero4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
				pl_tex_clear(gpu, tex, zero4);
				return true;
			}
			std::vector<float> zBuf(static_cast<size_t>(w) * static_cast<size_t>(h), 0.0f);
			pl_tex_transfer_params tp{};
			tp.tex = tex;
			tp.ptr = zBuf.data();
			return pl_tex_upload(gpu, &tp);
		}

		inline bool UploadFloats(pl_gpu gpu, pl_tex tex, const float* data)
		{
			if (!gpu || !tex || !data)
				return false;
			pl_tex_transfer_params tp{};
			tp.tex = tex;
			tp.ptr = const_cast<float*>(data);
			return pl_tex_upload(gpu, &tp);
		}

		inline bool DownloadFloats(pl_gpu gpu, pl_tex tex, float* outData)
		{
			if (!gpu || !tex || !outData)
				return false;
			pl_tex_transfer_params tp{};
			tp.tex = tex;
			tp.ptr = outData;
			return pl_tex_download(gpu, &tp);
		}

		inline bool UploadPlaneR32F(pl_gpu gpu, pl_tex tex, const TdV2Plane& plane)
		{
			if (plane.Empty())
				return false;
			std::vector<float> buf(plane.v.size());
			for (size_t i = 0; i < plane.v.size(); ++i)
				buf[i] = static_cast<float>(plane.v[i]);
			return UploadFloats(gpu, tex, buf.data());
		}

		inline bool DownloadPlaneR32F(pl_gpu gpu, pl_tex tex, int w, int h, TdV2Plane& outPlane)
		{
			if (w <= 0 || h <= 0)
				return false;
			std::vector<float> buf(static_cast<size_t>(w) * static_cast<size_t>(h), 0.0f);
			if (!DownloadFloats(gpu, tex, buf.data()))
				return false;
			outPlane = TdV2Plane(w, h, 0.0);
			for (size_t i = 0; i < buf.size(); ++i)
				outPlane.v[i] = static_cast<double>(buf[i]);
			return true;
		}

		inline bool DownloadDeltaRG32F(pl_gpu gpu, pl_tex tex, int w, int h, TdV2Plane& outDelta, bool& outAnyBoundEngaged)
		{
			outAnyBoundEngaged = false;
			if (w <= 0 || h <= 0)
				return false;
			const size_t pxCount = static_cast<size_t>(w) * static_cast<size_t>(h);
			std::vector<float> buf(pxCount * 2u, 0.0f);
			if (!DownloadFloats(gpu, tex, buf.data()))
				return false;
			outDelta = TdV2Plane(w, h, 0.0);
			for (size_t i = 0; i < pxCount; ++i)
			{
				outDelta.v[i] = static_cast<double>(buf[i * 2u + 0u]);
				const float flRaw = buf[i * 2u + 1u];
				if (std::isfinite(flRaw) && flRaw > 0.5f &&
				    (static_cast<unsigned>(std::llround(static_cast<double>(flRaw))) & 1u) != 0u)
				{
					outAnyBoundEngaged = true;
				}
			}
			return true;
		}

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
		inline std::string StaticGeomDefines(int w, int h, int cw, int ch, int cellPx)
		{
			std::string s;
			s += VpvGpu::DefineInt("TD_W", w);
			s += VpvGpu::DefineInt("TD_H", h);
			s += VpvGpu::DefineInt("TD_HALF_W", (w + 1) / 2);
			s += VpvGpu::DefineInt("TD_HALF_H", (h + 1) / 2);
			s += VpvGpu::DefineInt("TD_CW", cw);
			s += VpvGpu::DefineInt("TD_CH", ch);
			s += VpvGpu::DefineInt("TD_CELL_PX", cellPx);
			s += VpvGpu::Define("TD_NUM_FLOOR", kEngineNumFloor);
			s += VpvGpu::Define("TD_HOMOGRAPHY_W_FLOOR", kHomographyDenominatorFloor);
			return s;
		}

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

		inline ResolvedA2StepPrior ResolveA2StepPrior(
			bool hasStepPrior, double estimatedStepDelta, double deadZonePhi, double zeroCoeffFraction,
			StandInRegistry* standIns, int sourceBits = 10)
		{
			ResolvedA2StepPrior r{};
			r.effStepDelta = estimatedStepDelta;
			r.effPhi = deadZonePhi;
			r.effZeroFrac = zeroCoeffFraction;
			r.inputNonFinite = !std::isfinite(r.effPhi) || !std::isfinite(r.effZeroFrac);
			if (!hasStepPrior)
			{
				if (!r.inputNonFinite)
				{
					r.effStepDelta = kDefaultStepPriorLsb * DepthScale(sourceBits); // True 1-LSB quantization step scaled for sourceBits
					r.effPhi = kUniformRoundingPhi;        // Unbiased uniform output rounding (phi = 0.5 -> V1 = 1/12)
					r.effZeroFrac = 0.0;                   // Uniform rounding cell without invented pi0
					if (standIns != nullptr)
						standIns->Engage(StandInKind::StepPriorDefault);
				}
				else
				{
					r.effStepDelta = -1.0;
				}
			}
			else
			{
				if (!std::isfinite(r.effStepDelta))
					r.inputNonFinite = true;
				if (r.inputNonFinite || r.effStepDelta <= 0.0 || r.effPhi <= 0.0 || r.effPhi >= 1.0 ||
				    r.effZeroFrac < 0.0 || r.effZeroFrac > 1.0)
				{
					r.effStepDelta = -1.0;
				}
			}
			r.stats = ComputeRoundingCellStats(r.effStepDelta, r.effPhi, r.effZeroFrac);
			return r;
		}

		// Canonical per-frame scratch-arena request list (single source of truth shared by ArenaRequests
		// and EstimatedScratchVramBytes so VRAM accounting can NEVER drift from arena allocations).
		inline std::vector<VpSkeleton::ArenaRequest> BuildArenaRequests(
			int w, int h, int cellPx = kCanonicalBlockPx, Preset preset = Preset::Reference,
			bool useNorm16Bands = false)
		{
			std::vector<VpSkeleton::ArenaRequest> reqs;
			if (w <= 0 || h <= 0)
				return reqs;

			const bool compact = (preset == Preset::RealTime);
			const bool norm16 = compact && useNorm16Bands;
			const int effCellPx = cellPx > 0 ? cellPx : kCanonicalBlockPx;
			const uint32_t uw = static_cast<uint32_t>(w);
			const uint32_t uh = static_cast<uint32_t>(h);
			const uint32_t wHalf = static_cast<uint32_t>((w + 1) / 2);
			const uint32_t hHalf = static_cast<uint32_t>((h + 1) / 2);
			const uint32_t cw = static_cast<uint32_t>((w + effCellPx - 1) / effCellPx);
			const uint32_t ch = static_cast<uint32_t>((h + effCellPx - 1) / effCellPx);

			auto pushReq = [&](uint32_t rw, uint32_t rh, VpSkeleton::TexFormat fmt, uint8_t count)
			{
				VpSkeleton::ArenaRequest r;
				r.scope = kArenaScope;
				r.owner = kArenaOwner;
				r.tier = VpSkeleton::Tier::T1;
				r.shape = VpSkeleton::TexShape{ rw, rh, fmt };
				r.count = count;
				reqs.push_back(r);
			};

			if (compact)
			{
				if (norm16)
				{
					// SC-06: 16-bit normalized integer (RG16) band storage for sourceBits <= 12 (50% less band VRAM & bandwidth; NEVER FP16!).
					pushReq(uw, uh, VpSkeleton::TexFormat::RG16, 4);         // curBandsMH, refBandsMH[0..2]
					pushReq(wHalf, hHalf, VpSkeleton::TexFormat::RG16, 5);   // curBandsLD3, refBandsLD3[0..2], bandHalfTmp
					pushReq(uw, uh, VpSkeleton::TexFormat::RG32F, 2);        // deltaScratch + deltaOutScratch (strictly FP32; eliminates persistent outDeltaTex_!)
				}
				else
				{
					pushReq(uw, uh, VpSkeleton::TexFormat::RG32F, 5);        // curBandsMH, refBandsMH[0..2], deltaScratch (strictly FP32 per plan L60)
					pushReq(wHalf, hHalf, VpSkeleton::TexFormat::RG32F, 5);  // curBandsLD3, refBandsLD3[0..2], bandHalfTmp (FP32)
				}
			}
			else
			{
				pushReq(uw, uh, VpSkeleton::TexFormat::RGBA32F, 5);      // curBands, refBands[0..2], bandTmpH
				pushReq(uw, uh, VpSkeleton::TexFormat::RG32F, 1);        // deltaScratch
			}
			pushReq(uw, uh, VpSkeleton::TexFormat::R32F, 1);             // warpedVal (reused across k=K-1..0)
			pushReq(uw, uh, VpSkeleton::TexFormat::R16, 2);              // refFlags[0..1] (ping-pong packed 3-ref x 3-bit)
			pushReq(3u * cw, ch, VpSkeleton::TexFormat::RGBA32F, 3);     // motionGate, cellWeights, cellDiagC
			pushReq(3u * cw, 3u * ch, VpSkeleton::TexFormat::RGBA32F, 1);// cellStats (Chan-Pebay 10 floats/band/cell)
			pushReq(cw, ch, VpSkeleton::TexFormat::RGBA32F, 1);          // cellFocus (focusFlags[bit0..5], cellOwnGrainVar, spatialRms, isFace)
			return reqs;
		}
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

		void SetConfig(const Config& cfg)
		{
			if (!cfg.IsEnabled() && hasCarry_)
				ResetCarry();
			cfg_ = cfg;
		}
		const Config& GetConfig() const { return cfg_; }

		void ResetCarry(pl_gpu gpu = nullptr)
		{
			hasCarry_ = false;
			carryW_ = 0;
			carryH_ = 0;
			hasAnchor_ = false;
			anchorW_ = 0;
			anchorH_ = 0;
			anchorAgeFrames_ = 0;
			ancBarSlot_ = 0;
			anchorSourceTex_ = nullptr;
			anchorHomography_ = Homography3x3{};
			anchorPrecSlot_ = 0;
			hasAnchorSampleSig_ = false;
			anchorSampleSig_.clear();
			anchorSampleW_ = 0;
			anchorSampleH_ = 0;
			hasLastSeq_ = false;
			lastSeq_ = 0;
			elapsedSec_ = 0.0;
			a2eHistory_.Reset();
			gpuEbHistoryWarm_ = false;
			ebHistSlot_ = 0;
			ebHistWriteIdx_ = 0;
			ebHistResetPending_ = true;
			csumSlot_ = 0;
			csumPrevReady_ = false;
			lastActiveCellFraction_ = -1.0;
			coverageAdaptiveState_.Reset();
			FlushBandRingCache(gpu);
			for (int r = 0; r < 3; ++r)
			{
				hasPrevRoleStats_[r] = false;
				prevRoleStatsCw_[r] = 0;
				prevRoleStatsCh_[r] = 0;
				prevRoleStatsK_[r] = 0;
				prevRoleStatsTimeSec_[r] = 0.0;
				for (int j = 0; j < 3; ++j)
					prevRoleStatsRoles_[r][j] = 0;
				if (gpu != nullptr && prevRoleStatsTex_[r] != nullptr)
					pl_tex_destroy(gpu, &prevRoleStatsTex_[r]);
			}
			if (gpu != nullptr)
			{
				for (pl_tex* t : { &carryCleanTex_, &anchorCleanTex_, &anchorBarredTex_[0], &anchorBarredTex_[1], &anchorPrecTex_[0], &anchorPrecTex_[1], &cellDriftTex_, &ebHistTex_[0], &ebHistTex_[1] })
				{
					if (*t != nullptr)
						pl_tex_destroy(gpu, t);
				}
			}
		}

		void Release(pl_gpu gpu)
		{
			ResetCarry(gpu);
			if (gpu != nullptr)
			{
				DestroyPrivateScratch(gpu);
				for (pl_tex* t : {
					&inRecYTex_, &inCleanYTex_, &inRefCleanTex_, &inCodecModelPbTex_,
					&inMotionVecTex_, &inMotionMetaTex_, &inCellPriorTex_, &inFaceMaskTex_, &inFastObjectMaskTex_,
					&inAnchorCompMvTex_, &inDirectP2pMvTex_,
					&inRegionFocusTex_, &inRegionPriorsTex_, &inEdgeMapTex_, &cellRegionAuxTex_, &cellRefBandEnergyTex_, &bandRingFiniteTex_,
					&outYTex_, &outCleanTex_, &outDeltaTex_, &outTdMapsTex_,
					&outDiagFlagsTex_, &outGuardCellTex_, &outWarpDiagTex_, &outLumaCellWeightsTex_,
					&outLumaCellDiagCTex_, &outLumaMotionGateTex_, &diagExportTex_,
					&ebPriorTex_, &ebPriorRawTex_, &ebScratchTex_, &ebHistTex_[0], &ebHistTex_[1], &counterSummaryTex_[0], &counterSummaryTex_[1], &prevRoleStatsTex_[0], &prevRoleStatsTex_[1], &prevRoleStatsTex_[2],
					&dummySampledTex_[0], &dummySampledTex_[1], &dummySampledTex_[2], &dummySampledTex_[3],
					&anchorCleanTex_, &anchorBarredTex_[0], &anchorBarredTex_[1], &anchorPrecTex_[0], &anchorPrecTex_[1], &cellDriftTex_,
					&chromaCodedDeltaTex_, &chromaDelivUvTex_, &chromaDelivRgbTex_,
					&chromaOutUvTex_, &chromaOutRgbTex_, &chromaOutDeltaTex_ })
				{
					if (*t != nullptr)
						pl_tex_destroy(gpu, t);
				}
			}
			else
			{
				for (pl_tex* t : {
					&privCurBands_, &privRefBands_[0], &privRefBands_[1], &privRefBands_[2], &privBandTmpH_,
					&privCurBandsMH_, &privRefBandsMH_[0], &privRefBandsMH_[1], &privRefBandsMH_[2],
					&privCurBandsLD3_, &privRefBandsLD3_[0], &privRefBandsLD3_[1], &privRefBandsLD3_[2], &privBandHalfTmp_,
					&privWarpedVal_, &privRefFlags_[0], &privRefFlags_[1],
					&privDeltaScratch_,
					&privMotionGate_, &privCellWeights_, &privCellDiagC_, &privCellStats_, &privCellFocus_,
					&ebPriorTex_, &ebPriorRawTex_, &ebScratchTex_, &ebHistTex_[0], &ebHistTex_[1], &counterSummaryTex_[0], &counterSummaryTex_[1], &prevRoleStatsTex_[0], &prevRoleStatsTex_[1], &prevRoleStatsTex_[2],
					&dummySampledTex_[0], &dummySampledTex_[1], &dummySampledTex_[2], &dummySampledTex_[3],
					&carryCleanTex_, &anchorCleanTex_, &anchorBarredTex_[0], &anchorBarredTex_[1], &anchorPrecTex_[0], &anchorPrecTex_[1], &cellDriftTex_,
					&inRecYTex_, &inCleanYTex_, &inRefCleanTex_, &inCodecModelPbTex_,
					&inMotionVecTex_, &inMotionMetaTex_, &inCellPriorTex_, &inFaceMaskTex_, &inFastObjectMaskTex_,
					&inAnchorCompMvTex_, &inDirectP2pMvTex_,
					&inRegionFocusTex_, &inRegionPriorsTex_, &inEdgeMapTex_, &cellRegionAuxTex_, &cellRefBandEnergyTex_, &bandRingFiniteTex_,
					&outYTex_, &outCleanTex_, &outDeltaTex_, &outTdMapsTex_,
					&outDiagFlagsTex_, &outGuardCellTex_, &outWarpDiagTex_, &outLumaCellWeightsTex_,
					&outLumaCellDiagCTex_, &outLumaMotionGateTex_, &diagExportTex_,
					&chromaCodedDeltaTex_, &chromaDelivUvTex_, &chromaDelivRgbTex_,
					&chromaOutUvTex_, &chromaOutRgbTex_, &chromaOutDeltaTex_ })
				{
					*t = nullptr;
				}
				for (BandRingSlot& s : bandRing_)
				{
					s.fullTex = nullptr;
					s.mhTex = nullptr;
					s.ld3Tex = nullptr;
				}
			}
		}

		bool HasCarry() const { return hasCarry_; }
		bool HasAnchor() const { return hasAnchor_; }
		const Homography3x3& AnchorHomography() const { return anchorHomography_; } // TD-ANCHOR-H (mirrors the CPU engine)
		const std::string& LastError() const { return lastError_; }
		uint64_t Failures() const { return failures_; }
		int LastDispatchCount() const { return lastDispatchCount_; }
		bool ScratchShort() const { return scratchShort_; }

		// Scratch-arena requests for one active frame at w x h (scoped under kArenaScope, kArenaOwner, Tier::T1).
		//   Preset::Reference: full-res RGBA32F bands (strict <= 1e-3 10-bit CPU parity).
		//   Preset::RealTime:  compact full-res FP32 RG32F (M,H) + half-res FP32 RG32F (L,D3) (SC-05; strictly FP32 per plan L60!).
		static std::vector<VpSkeleton::ArenaRequest> ArenaRequests(
			pl_gpu gpu, int w, int h, int cellPx = kCanonicalBlockPx, Preset preset = Preset::Reference,
			bool useNorm16Bands = false)
		{
			if (!gpu || w <= 0 || h <= 0)
				return {};
			if (!VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R16) ||
			    !VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F) ||
			    !VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F) ||
			    !VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F))
			{
				return {};
			}
			const bool effNorm16 = (preset == Preset::RealTime) && useNorm16Bands &&
			                       (VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG16) != nullptr);
			return Detail::BuildArenaRequests(w, h, cellPx, preset, effNorm16);
		}

		// SC-05: the preset whose band storage the engine allocates for `cfg` (compact only when the half-res split is active).
		static Preset BandStoragePreset(const Config& cfg)
		{
			return HalfResLowBandSplitActive(cfg) ? Preset::RealTime : Preset::Reference;
		}

		// Config-aware ScratchArena requests (automatically selects SC-06 RG16 norm16 RealTime bands when enabled & sourceBits <= 12).
		static std::vector<VpSkeleton::ArenaRequest> ArenaRequestsForConfig(
			pl_gpu gpu, int w, int h, const Config& cfg)
		{
			return ArenaRequests(gpu, w, h, cfg.cellPx, BandStoragePreset(cfg), ShouldUseNorm16Bands(cfg));
		}

		// Exact scratch-arena VRAM bytes derived directly from Detail::BuildArenaRequests (single source of truth — zero drift!).
		static uint64_t EstimatedScratchVramBytes(
			int w, int h, int cellPx = kCanonicalBlockPx, Preset preset = Preset::Reference,
			bool useNorm16Bands = false)
		{
			uint64_t total = 0;
			for (const VpSkeleton::ArenaRequest& r : Detail::BuildArenaRequests(w, h, cellPx, preset, useNorm16Bands))
				total += VpSkeleton::ShapeBytes(r.shape) * static_cast<uint64_t>(r.count);
			return total;
		}

		static uint64_t EstimatedScratchVramBytesForConfig(int w, int h, const Config& cfg)
		{
			return EstimatedScratchVramBytes(w, h, cfg.cellPx, BandStoragePreset(cfg), ShouldUseNorm16Bands(cfg));
		}

		// Exact worst-case persistent VRAM bytes for all 6 cached chroma textures allocated by ApplyChromaDeltaGpu
		// at full resolution (w x h) when both YUV and RGB delivery paths are cached on the same engine:
		//   RG32F (3):   chromaCodedDeltaTex_, chromaDelivUvTex_, chromaOutDeltaTex_
		//   RGBA32F (3): chromaOutUvTex_, chromaDelivRgbTex_, chromaOutRgbTex_
		static uint64_t EstimatedChromaVramBytes(int w, int h)
		{
			if (w <= 0 || h <= 0)
				return 0;
			const uint64_t px = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
			const uint64_t bRG32 = VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RG32F);
			const uint64_t bRGBA32 = VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RGBA32F);
			return 3u * px * bRG32 + 3u * px * bRGBA32;
		}

		// Format-aware persistent VRAM bytes for ApplyChromaDeltaGpu on ONE active delivery path at exact coded/delivered
		// dimensions (NEVER discarding true incoming chroma: 4:2:0 budgets 1/4 luma pixels; 4:2:2 budgets 1/2; 4:4:4/RGB
		// budgets full luma resolution for the active path only instead of simultaneous worst-case YUV + RGB 4K!).
		static uint64_t EstimatedChromaVramBytesFor(
			int lumaW, int lumaH, DeliveredChromaFormat deliv, ChromaSubsampling coded)
		{
			if (lumaW <= 0 || lumaH <= 0)
				return 0;
			const int dSubX = DeliveredSubsampleX(deliv);
			const int dSubY = DeliveredSubsampleY(deliv);
			const int cSubX = SubsampleX(coded);
			const int cSubY = SubsampleY(coded);
			const uint64_t dPx = static_cast<uint64_t>(ChromaDetail::SubsampledDim(lumaW, dSubX)) *
			                     static_cast<uint64_t>(ChromaDetail::SubsampledDim(lumaH, dSubY));
			const uint64_t cPx = static_cast<uint64_t>(ChromaDetail::SubsampledDim(lumaW, cSubX)) *
			                     static_cast<uint64_t>(ChromaDetail::SubsampledDim(lumaH, cSubY));
			const uint64_t bRG32 = VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RG32F);
			const uint64_t bRGBA32 = VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RGBA32F);
			// Common coded delta (cW x cH RG32F) + delivered output delta (dW x dH RG32F):
			uint64_t total = cPx * bRG32 + dPx * bRG32;
			if (deliv == DeliveredChromaFormat::Rgb444)
			{
				// Active RGB path: chromaDelivRgbTex_ + chromaOutRgbTex_ (2 x dW x dH RGBA32F).
				total += 2u * dPx * bRGBA32;
			}
			else
			{
				// Active YUV path: chromaDelivUvTex_ (dW x dH RG32F) + chromaOutUvTex_ (dW x dH RGBA32F).
				total += dPx * (bRG32 + bRGBA32);
			}
			return total;
		}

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
			bool includeFastObjectMask = false)
		{
			if (w <= 0 || h <= 0)
				return 0;
			const int effCellPx = cellPx > 0 ? cellPx : kCanonicalBlockPx;
			const uint64_t px = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
			const uint64_t halfPx = static_cast<uint64_t>((w + 1) / 2) * static_cast<uint64_t>((h + 1) / 2);
			const uint64_t cw = static_cast<uint64_t>((w + effCellPx - 1) / effCellPx);
			const uint64_t ch = static_cast<uint64_t>((h + effCellPx - 1) / effCellPx);
			const uint64_t cells = cw * ch;

			const uint64_t bR32 = VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::R32F);
			const uint64_t bRG16 = VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RG16);
			const uint64_t bRG32 = VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RG32F);
			const uint64_t bRGBA32 = VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RGBA32F);

			const bool compact = (preset == Preset::RealTime);
			uint64_t total = 0;
			// Persistent carryCleanTex_ (1 x R32F)
			total += 1u * px * bR32;
			// Core persistent cell-grid IO/output textures + compact EB prior (3x2) & live counter summary (2x1) (UPG-MED-3):
			total += (3u * cells) * (2u * bRGBA32); // inMotionVecTex_, inMotionMetaTex_
			total += (3u * cells) * bRGBA32;        // outTdMapsTex_
			total += 2u * cells * bRGBA32;          // outDiagFlagsTex_, inCellPriorTex_
			total += 2u * cells * bRG32;            // outGuardCellTex_, outWarpDiagTex_
			total += 1u * cells * bR32;             // inFaceMaskTex_
			if (includeFastObjectMask)
				total += 1u * cells * bR32;         // inFastObjectMaskTex_ (B3: lazily allocated only when fastObjectMask non-zero!)
			total += 2u * cells * bRGBA32;          // cellRefBandEnergyTex_ (2*cw x ch RGBA32F for Pass 4 Parseval deficit + bokehFocusConf)
			total += 3u * bR32;                     // bandRingFiniteTex_ (3x1 R32F = 12 B, allocated alongside cellRefBandEnergyTex_)
			total += 6u * bRGBA32;                  // ebPriorTex_ (3x2 RGBA32F = 96 B)
			total += (3u * cells) * bRGBA32;        // ebScratchTex_ (3*cw x ch RGBA32F for exact Torben median)
			total += 4u * bRGBA32;                  // dummySampledTex_[0..3] (4 x 1x1 RGBA32F = 64 B, RED-BUG-3 + A4-1)
			if (compact)
			{
				total += 6u * bRGBA32;              // counterSummaryTex_[0..1] (2 x 3x1 RGBA32F = 96 B)
				total += 6u * bRGBA32;              // ebPriorRawTex_ (3x2 RGBA32F = 96 B GPU EB history staging)
				total += 2u * 32u * 6u * bRGBA32;   // ebHistTex_[0..1] (2 x 32x6 RGBA32F = 6 KiB GPU rolling-median ring)
			}
			if (includeLumaWeightsExport)
				total += (9u * cells) * bRGBA32;    // M3: outLumaCellWeightsTex_ + outLumaCellDiagCTex_ + outLumaMotionGateTex_
			if (includeAnchoredCarry)
				total += 1u * px * bR32 + 2u * cells * bR32 + 3u * cells * bRG32 + 2u * cells * bRGBA32; // M3: anchorClean_, anchorBarred_[2], cellDrift_, anchorPrec_[2], anchor/direct MV
			if (includeTwoFrameStatsPool)
				total += (3u * 9u * cells) * bRGBA32; // prevRoleStatsTex_[0..2] (UPG-MED-3)
			if (includeRegionStagingInputs)
				total += (4u * cells) * bRGBA32 + 1u * px * bR32; // inRegionFocusTex_, inRegionPriorsTex_, cellRegionAuxTex_ (2*cw*ch), inEdgeMapTex_ (M3)
			if (includeBandRing)
			{
				// B2/M3: Explicit VRAM budget for 3-frame decoded-frame band ring cache (bandRing_[0..2]).
				const uint64_t bBandRG = useNorm16Bands ? bRG16 : bRG32;
				total += compact ? (3u * (px + halfPx) * bBandRG) : (3u * px * bRGBA32);
			}
			// Reference preset (or CPU-staging ProcessFrame under RealTime) budgets all 6 full-res R32F staging/output
			// textures (inRecYTex_, inCleanYTex_, inRefCleanTex_, inCodecModelPbTex_, outYTex_, outCleanTex_) +
			// 1 full-res RG32F (outDeltaTex_). Zero-copy RealTime ProcessFrameGpu uses caller-supplied outputs unless
			// includeRealTimeInternalOutputs is true (budgets engine-owned fallback outYTex_, outCleanTex_, outDeltaTex_).
			if (!compact || includeCpuStagingInputs)
				total += 6u * px * bR32 + 1u * px * bRG32;
			else if (includeRealTimeInternalOutputs)
				total += 2u * px * bR32 + 1u * px * bRG32;
			if (includeChroma)
				total += EstimatedChromaVramBytes(w, h);
			return total;
		}

		// Format-aware VRAM governor user declaration budgeting the active chroma delivery/coded format + optional DPB/ring/pool features honestly (HIGH-4).
		static VpSkeleton::VramUser MakeVramUserFor(
			int lumaW, int lumaH, DeliveredChromaFormat deliv, ChromaSubsampling coded,
			int cellPx = kCanonicalBlockPx, Preset preset = Preset::Reference,
			bool includeRealTimeInternalOutputs = false, bool includeCpuStagingInputs = false,
			bool includeTwoFrameStatsPool = false,
			bool includeAnchoredCarry = false,
			bool includeLumaWeightsExport = false,
			bool includeRegionStagingInputs = false,
			bool includeBandRing = false,
			bool useNorm16Bands = false)
		{
			VpSkeleton::VramUser u;
			u.id = VpSkeleton::kUserTemporalDetail;
			u.name = VpSkeleton::VramUserName(VpSkeleton::kUserTemporalDetail);
			u.tier = VpSkeleton::Tier::T1;
			u.shedOrder = 0;
			u.lossless = false;
			const uint64_t lumaBytes = EstimatedPersistentVramBytes(
				lumaW, lumaH, cellPx, preset, false, includeRealTimeInternalOutputs, includeCpuStagingInputs,
				includeTwoFrameStatsPool, includeAnchoredCarry, includeLumaWeightsExport,
				includeRegionStagingInputs, includeBandRing, useNorm16Bands);
			const uint64_t chromaBytes = EstimatedChromaVramBytesFor(lumaW, lumaH, deliv, coded);
			if (chromaBytes > 0)
			{
				u.levels.push_back(lumaBytes + chromaBytes);
				u.levelText.push_back(nullptr);
				if (lumaBytes > 0)
				{
					u.levels.push_back(lumaBytes);
					u.levelText.push_back("luma only (GPU chroma shed)");
				}
				u.levels.push_back(0);
				u.levelText.push_back("off (GPU memory shed)");
			}
			else
			{
				u.levels.push_back(lumaBytes);
				u.levelText.push_back(nullptr);
				if (lumaBytes > 0)
				{
					u.levels.push_back(0);
					u.levelText.push_back("off (GPU memory shed)");
				}
			}
			return u;
		}

		// Config-aware VRAM governor helper forwarding ALL active persistent features (DPB, band ring, luma export, stats pool, region staging, norm16).
		static VpSkeleton::VramUser MakeVramUserForConfig(
			int lumaW, int lumaH, DeliveredChromaFormat deliv, ChromaSubsampling coded,
			const Config& cfg,
			bool includeRealTimeInternalOutputs = false, bool includeCpuStagingInputs = false)
		{
			return MakeVramUserFor(
				lumaW, lumaH, deliv, coded, cfg.cellPx, BandStoragePreset(cfg),
				includeRealTimeInternalOutputs, includeCpuStagingInputs,
				cfg.enableTwoFrameSameRoleStatsPool,
				cfg.enableAnchoredCarry,
				cfg.ChromaReusesLumaWeights(),
				cfg.enableRegionTailoring || cfg.enableRegionDeband,
				cfg.enableBandRingCache,
				ShouldUseNorm16Bands(cfg));
		}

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
			bool useNorm16Bands = false)
		{
			return EstimatedPersistentVramBytes(
				w, h, cellPx, preset, includeChroma, includeRealTimeInternalOutputs, includeCpuStagingInputs,
				includeTwoFrameStatsPool, includeAnchoredCarry, includeLumaWeightsExport,
				includeRegionStagingInputs, includeBandRing, useNorm16Bands) +
			       EstimatedScratchVramBytes(w, h, cellPx, preset, useNorm16Bands);
		}

		// VRAM governor user declaration under VpSkeleton::kUserTemporalDetail (sheddable Tier T1).
		// Budgets ONLY persistent TD-owned VRAM so scratch-arena textures are NOT double-counted against kUserScratchArenaExtra!
		// Callers using ApplyChromaDeltaGpu pass includeChroma = true (adds stepped levels [luma+chroma, luma-only, 0]
		// so the governor can shed GPU chroma before luma), and callers invoking ProcessFrameGpu without external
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
			bool useNorm16Bands = false)
		{
			VpSkeleton::VramUser u;
			u.id = VpSkeleton::kUserTemporalDetail;
			u.name = VpSkeleton::VramUserName(VpSkeleton::kUserTemporalDetail);
			u.tier = VpSkeleton::Tier::T1;
			u.shedOrder = 0;
			u.lossless = false;
			const uint64_t lumaBytes = EstimatedPersistentVramBytes(
				w, h, cellPx, preset, false, includeRealTimeInternalOutputs, includeCpuStagingInputs,
				includeTwoFrameStatsPool, includeAnchoredCarry, includeLumaWeightsExport,
				includeRegionStagingInputs, includeBandRing, useNorm16Bands);
			const uint64_t chromaBytes = includeChroma ? EstimatedChromaVramBytes(w, h) : 0;
			if (includeChroma && chromaBytes > 0)
			{
				u.levels.push_back(lumaBytes + chromaBytes);
				u.levelText.push_back(nullptr);
				if (lumaBytes > 0)
				{
					u.levels.push_back(lumaBytes);
					u.levelText.push_back("luma only (GPU chroma shed)");
				}
				u.levels.push_back(0);
				u.levelText.push_back("off (GPU memory shed)");
			}
			else
			{
				u.levels.push_back(lumaBytes);
				u.levelText.push_back(nullptr);
				if (lumaBytes > 0)
				{
					u.levels.push_back(0);
					u.levelText.push_back("off (GPU memory shed)");
				}
			}
			return u;
		}

		// Live allocated byte introspection over ALL persistent luma pl_tex members (UPG-MED-3: exact 1:1 match with Release(gpu)).
		uint64_t AllocatedPersistentLumaVramBytes() const
		{
			uint64_t total = 0;
			for (pl_tex t : {
				carryCleanTex_, anchorCleanTex_, anchorBarredTex_[0], anchorBarredTex_[1], anchorPrecTex_[0], anchorPrecTex_[1], cellDriftTex_,
				inRecYTex_, inCleanYTex_, inRefCleanTex_, inCodecModelPbTex_,
				inMotionVecTex_, inMotionMetaTex_, inCellPriorTex_, inFaceMaskTex_, inFastObjectMaskTex_,
				inAnchorCompMvTex_, inDirectP2pMvTex_,
				inRegionFocusTex_, inRegionPriorsTex_, inEdgeMapTex_, cellRegionAuxTex_, cellRefBandEnergyTex_, bandRingFiniteTex_,
				outYTex_, outCleanTex_, outDeltaTex_, outTdMapsTex_,
				outDiagFlagsTex_, outGuardCellTex_, outWarpDiagTex_, outLumaCellWeightsTex_,
				outLumaCellDiagCTex_, outLumaMotionGateTex_,
				ebPriorTex_, ebPriorRawTex_, ebScratchTex_, ebHistTex_[0], ebHistTex_[1], counterSummaryTex_[0], counterSummaryTex_[1],
				prevRoleStatsTex_[0], prevRoleStatsTex_[1], prevRoleStatsTex_[2],
				dummySampledTex_[0], dummySampledTex_[1], dummySampledTex_[2], dummySampledTex_[3] })
			{
				total += VpSkeleton::TexBytesOf(t);
			}
			for (const BandRingSlot& slot : bandRing_)
			{
				total += VpSkeleton::TexBytesOf(slot.fullTex);
				total += VpSkeleton::TexBytesOf(slot.mhTex);
				total += VpSkeleton::TexBytesOf(slot.ld3Tex);
			}
			return total;
		}

		// Plan 6.6 / CHR-HIGH-3 / Pass 3A: Accessors for persistent post-gate luma cell weights, diagC, motionGate & explicit RefRole mapping.
		pl_tex LastLumaCellWeightsTex() const { return outLumaCellWeightsTex_; }
		pl_tex LastLumaCellDiagCTex() const { return outLumaCellDiagCTex_; }
		pl_tex LastLumaMotionGateTex() const { return outLumaMotionGateTex_; }
		int LastLumaActiveRefCount() const { return lastLumaActiveRefCount_; }
		int LastLumaRefRole(int slot) const { return (slot >= 0 && slot < 3) ? lastLumaRefRoles_[slot] : -1; }

		// Pass 3A: Explicitly flush the 3-frame decoded-frame band ring cache (also called automatically on cut/resync/size/preset change).
		void FlushBandRingCache(pl_gpu gpu = nullptr)
		{
			for (BandRingSlot& s : bandRing_)
			{
				s.valid = false;
				s.seq = 0;
				s.srcTex = nullptr;
				s.w = 0;
				s.h = 0;
				s.active = ActiveRect{};
				s.compact = false;
				s.norm16 = false;
				s.lruTick = 0;
				if (gpu != nullptr)
				{
					if (s.fullTex != nullptr) pl_tex_destroy(gpu, &s.fullTex);
					if (s.mhTex != nullptr) pl_tex_destroy(gpu, &s.mhTex);
					if (s.ld3Tex != nullptr) pl_tex_destroy(gpu, &s.ld3Tex);
				}
				else
				{
					// Note: preserve allocated pl_tex handles for reuse on non-Release flush; zeroed in Release(nullptr).
				}
			}
		}

		// Live allocated byte introspection over ALL 6 persistent chroma pl_tex members (exact 1:1 match with Release(gpu)).
		uint64_t AllocatedPersistentChromaVramBytes() const
		{
			uint64_t total = 0;
			for (pl_tex t : {
				chromaCodedDeltaTex_, chromaDelivUvTex_, chromaDelivRgbTex_,
				chromaOutUvTex_, chromaOutRgbTex_, chromaOutDeltaTex_ })
			{
				total += VpSkeleton::TexBytesOf(t);
			}
			return total;
		}

		// Live total allocated persistent VRAM bytes held by this engine (luma + chroma).
		uint64_t AllocatedPersistentVramBytes() const
		{
			return AllocatedPersistentLumaVramBytes() + AllocatedPersistentChromaVramBytes();
		}

		// Zero-copy GPU-resident execution directly on caller-supplied pl_tex planes (ZERO CPU plane upload/download!).
		bool ProcessFrameGpu(
			pl_gpu gpu,
			pl_dispatch dispatch,
			const GpuFrameInput& in,
			GpuFrameOutput& out,
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena,
			StandInRegistry* standIns = nullptr)
		{
			out.cellsW = 0;
			out.cellsH = 0;
			out.activeRefCount = 0;
			out.dispatchCount = 0;
			out.guardViolationCells = 0;
			out.focusVetoCells = 0;
			out.faceMaskedCells = 0;
			out.nonFiniteCells = 0;
			out.a2InvalidCells = 0;
			out.singularCells = 0;
			out.singleRefA2Cells = 0;
			out.motionStandInRefs = 0;
			out.borderBilinearPixels = 0;
			out.carryUsed = false;
			out.carryReset = false;
			out.scratchShort = false;
			out.usedExternalBandMemo = false;
			out.externalBandMemoRejected = false;
			out.succeeded = false;
			out.lastError.clear();
			out.tdMaps.clear();

			lastDispatchCount_ = 0;
			scratchShort_ = false;
			lastError_.clear();

			// Mode::Off -> reset any stale carry so Off->On never blends stale history, ZERO GPU dispatches.
			if (!cfg_.IsEnabled())
			{
				if (hasCarry_)
				{
					ResetCarry(gpu);
					out.carryReset = true;
				}
				if (in.w > 0 && in.h > 0)
				{
					const int cellPx = cfg_.cellPx > 0 ? cfg_.cellPx : kCanonicalBlockPx;
					out.cellsW = (in.w + cellPx - 1) / cellPx;
					out.cellsH = (in.h + cellPx - 1) / cellPx;
				}
				out.succeeded = true;
				return true;
			}

			auto failVisible = [&](const std::string& msg, StandInKind kind) -> bool
			{
				lastError_ = msg;
				out.lastError = msg;
				out.succeeded = false;
				++failures_;
				if (standIns != nullptr)
					standIns->Engage(kind, msg.c_str());
				return false;
			};

			if (in.w <= 0 || in.h <= 0 || in.receivedYTex == nullptr)
				return failVisible("TdV2GpuEngine::ProcessFrameGpu invalid dimensions or null receivedYTex", StandInKind::GpuDispatchFailed);

			const int w = in.w;
			const int h = in.h;
			const int cellPx = cfg_.cellPx > 0 ? cfg_.cellPx : kCanonicalBlockPx;
			out.cellsW = (w + cellPx - 1) / cellPx;
			out.cellsH = (h + cellPx - 1) / cellPx;
			const size_t numCells = static_cast<size_t>(out.cellsW) * static_cast<size_t>(out.cellsH);

			if (gpu == nullptr || dispatch == nullptr)
				return failVisible("TdV2GpuEngine::ProcessFrameGpu null pl_gpu or pl_dispatch", StandInKind::GpuDispatchFailed);

			if (!(PeakCodeForBits(cfg_.sourceBits) > 0.0) || !in.psdShape.IsValid())
			{
				ResetCarry(gpu);
				out.carryReset = true;
				out.nonFiniteCells = numCells;
				return failVisible(
					!(PeakCodeForBits(cfg_.sourceBits) > 0.0)
						? "TdV2GpuEngine::ProcessFrameGpu invalid sourceBits"
						: "TdV2GpuEngine::ProcessFrameGpu invalid/non-finite psdShape",
					StandInKind::NonFiniteClosure);
			}

			if (cfg_.enableLongAnchor && standIns != nullptr)
				standIns->Engage(StandInKind::LongPairDrift, "enableLongAnchor requested; 1-session long pair pending");

			const bool hasClean = (in.hasCleanSplit && in.cleanYTex != nullptr);
			pl_tex curCleanTex = hasClean ? in.cleanYTex : in.receivedYTex;

			// H6: Strict GPU input/output aliasing check across BOTH seed/cut AND active paths!
			// Never allow the same pl_tex to bind as both sampled input and storage output (prevents D3D11 SRV/UAV unbind
			// and Vulkan cross-workgroup halo races). Also reject distinct output targets aliasing each other.
			{
				const pl_tex inputs[] = {
					in.receivedYTex,
					in.cleanYTex,
					in.prevPeak.cleanTex,
					in.nextPeak.cleanTex,
					in.prevPeak2.cleanTex,
					in.codecModelPbTex,
					in.curLowBandTex,
					carryCleanTex_,
					in.motionVecTex,
					in.motionMetaTex,
					in.cellPriorTex,
					in.faceMaskTex,
					in.regionFocusTex,
					in.regionPriorsTex,
					in.edgeMapTex
				};
				const pl_tex outputs[] = {
					out.outputYTex,
					out.outputCleanTex,
					out.tdDeltaTex,
					out.tdMapsTex,
					out.diagFlagsTex,
					out.guardCellTex,
					out.warpDiagTex
				};
				for (pl_tex inT : inputs)
				{
					if (inT == nullptr)
						continue;
					for (pl_tex outT : outputs)
					{
						if (outT != nullptr && inT == outT)
							return failVisible("TdV2GpuEngine::ProcessFrameGpu input/output texture aliasing forbidden", StandInKind::GpuInputOutputAlias);
					}
				}
				const size_t nOut = sizeof(outputs) / sizeof(outputs[0]);
				for (size_t i = 0; i < nOut; ++i)
				{
					if (outputs[i] == nullptr)
						continue;
					for (size_t j = i + 1; j < nOut; ++j)
					{
						if (outputs[j] != nullptr && outputs[i] == outputs[j])
							return failVisible("TdV2GpuEngine::ProcessFrameGpu output/output texture aliasing forbidden", StandInKind::GpuInputOutputAlias);
					}
				}
			}

			// H5 & GPU Hygiene: validate exact dimensions on EVERY caller-supplied GPU input & output texture!
			auto checkTexDim = [](pl_tex tex, int ew, int eh) -> bool
			{
				return tex == nullptr || (tex->params.w == ew && tex->params.h == eh);
			};
			if (!checkTexDim(in.receivedYTex, w, h))
				return failVisible("TdV2GpuEngine::ProcessFrameGpu receivedYTex dimension mismatch", StandInKind::GpuDispatchFailed);
			if (hasClean && !checkTexDim(in.cleanYTex, w, h))
				return failVisible("TdV2GpuEngine::ProcessFrameGpu cleanYTex dimension mismatch", StandInKind::GpuDispatchFailed);
			if (!checkTexDim(in.prevPeak.cleanTex, w, h))
				return failVisible("TdV2GpuEngine::ProcessFrameGpu prevPeak.cleanTex dimension mismatch", StandInKind::GpuDispatchFailed);
			if (!checkTexDim(in.nextPeak.cleanTex, w, h))
				return failVisible("TdV2GpuEngine::ProcessFrameGpu nextPeak.cleanTex dimension mismatch", StandInKind::GpuDispatchFailed);
			if (!checkTexDim(in.prevPeak2.cleanTex, w, h))
				return failVisible("TdV2GpuEngine::ProcessFrameGpu prevPeak2.cleanTex dimension mismatch", StandInKind::GpuDispatchFailed);
			if (!checkTexDim(in.codecModelPbTex, w, h))
				return failVisible("TdV2GpuEngine::ProcessFrameGpu codecModelPbTex dimension mismatch", StandInKind::GpuDispatchFailed);
			pl_tex effCurLowBandTex = in.curLowBandTex;
			if (in.curLowBandTex != nullptr)
			{
				const pl_tex_params& mp = in.curLowBandTex->params;
				const bool fmtOk = (mp.sampleable && mp.format != nullptr &&
				                    mp.format->type == PL_FMT_FLOAT && mp.format->num_components >= 1);
				const int wHalfCheck = (w + 1) / 2;
				const int hHalfCheck = (h + 1) / 2;
				const bool dimFull = (mp.w == w && mp.h == h);
				const bool dimHalf = (HalfResLowBandSplitActive(cfg_) && mp.w == wHalfCheck && mp.h == hHalfCheck);
				if (!fmtOk || !(dimFull || dimHalf))
				{
					out.externalBandMemoRejected = true;
					if (standIns != nullptr)
						standIns->Engage(StandInKind::BandMemoW2, "TdV2GpuEngine::ProcessFrameGpu curLowBandTex invalid dimensions or format");
					return failVisible("TdV2GpuEngine::ProcessFrameGpu curLowBandTex invalid dimensions or format (expected sampleable float w x h, or wHalf x hHalf in RealTime)", StandInKind::GpuDispatchFailed);
				}
				if (HalfResLowBandSplitActive(cfg_) && !dimHalf)
				{
					// TD-AUDIT-M1: RealTime compact half-res bands require wHalf x hHalf curLowBandTex (HalfSigma(2.5));
					// bypass mismatched full-res w x h memo cleanly to native half-res runBandDecomp with visible BandMemoW2!
					effCurLowBandTex = nullptr;
					if (standIns != nullptr)
						standIns->Engage(StandInKind::BandMemoW2, "TdV2GpuEngine::ProcessFrameGpu full-res curLowBandTex bypassed in RealTime (requires wHalf x hHalf)");
				}
			}
			if ((in.motionVecTex != nullptr) != (in.motionMetaTex != nullptr))
				return failVisible("TdV2GpuEngine::ProcessFrameGpu partial prepacked motion (motionVecTex and motionMetaTex must both be supplied)", StandInKind::GpuDispatchFailed);
			if (!checkTexDim(in.motionVecTex, 3 * out.cellsW, out.cellsH))
				return failVisible("TdV2GpuEngine::ProcessFrameGpu motionVecTex dimension mismatch (expected 3*cellsW x cellsH)", StandInKind::GpuDispatchFailed);
			if (!checkTexDim(in.motionMetaTex, 3 * out.cellsW, out.cellsH))
				return failVisible("TdV2GpuEngine::ProcessFrameGpu motionMetaTex dimension mismatch (expected 3*cellsW x cellsH)", StandInKind::GpuDispatchFailed);
			if (!checkTexDim(in.cellPriorTex, out.cellsW, out.cellsH))
				return failVisible("TdV2GpuEngine::ProcessFrameGpu cellPriorTex dimension mismatch (expected cellsW x cellsH)", StandInKind::GpuDispatchFailed);
			if (!checkTexDim(in.faceMaskTex, out.cellsW, out.cellsH))
			{
				if (standIns != nullptr)
					standIns->Engage(StandInKind::FaceMaskSizeMismatch, "TdV2GpuEngine::ProcessFrameGpu faceMaskTex dimension mismatch (expected cellsW x cellsH)");
				return failVisible("TdV2GpuEngine::ProcessFrameGpu faceMaskTex dimension mismatch (expected cellsW x cellsH)", StandInKind::GpuDispatchFailed);
			}
			if (!checkTexDim(in.regionFocusTex, out.cellsW, out.cellsH))
				return failVisible("TdV2GpuEngine::ProcessFrameGpu regionFocusTex dimension mismatch (expected cellsW x cellsH)", StandInKind::GpuDispatchFailed);
			if (!checkTexDim(in.regionPriorsTex, out.cellsW, out.cellsH))
				return failVisible("TdV2GpuEngine::ProcessFrameGpu regionPriorsTex dimension mismatch (expected cellsW x cellsH)", StandInKind::GpuDispatchFailed);
			if (!checkTexDim(in.edgeMapTex, w, h))
				return failVisible("TdV2GpuEngine::ProcessFrameGpu edgeMapTex dimension mismatch (expected w x h)", StandInKind::GpuDispatchFailed);
			if (!checkTexDim(out.outputYTex, w, h) || !checkTexDim(out.outputCleanTex, w, h) || !checkTexDim(out.tdDeltaTex, w, h) ||
			    !checkTexDim(out.tdMapsTex, out.cellsW, 3 * out.cellsH) || !checkTexDim(out.diagFlagsTex, out.cellsW, out.cellsH) ||
			    !checkTexDim(out.guardCellTex, out.cellsW, out.cellsH) || !checkTexDim(out.warpDiagTex, out.cellsW, out.cellsH))
			{
				return failVisible("TdV2GpuEngine::ProcessFrameGpu output texture dimension mismatch", StandInKind::GpuDispatchFailed);
			}

			bool fadeNonFinite = false;
			const double effFadeKeep = ResolveFadeKeep(in.fadeKeep, fadeNonFinite);
			if (fadeNonFinite)
			{
				if (standIns != nullptr)
					standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine::ProcessFrameGpu non-finite fadeKeep; failing closed to 0.0");
				out.nonFiniteCells = numCells;
			}
			const bool isFadeActive = (effFadeKeep > 0.0 && effFadeKeep < 1.0);
			const bool effectiveCut = in.isCutOrSpanInvalid || (effFadeKeep <= 0.0);

			// H6: Shared zero-carry passthrough helper for s3.5 isResync / isFlash (ZERO 33.2 MiB dummySampledTex_[3] bloat,
			// strict VpvGpu::Pass error check, honest dispatchCount, and clean zeroing of caller cell-grid targets!).
			auto runZeroCarryPassthrough = [&](const char* passName) -> bool
			{
				const pl_fmt fmtRG32Z = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
				const pl_fmt fmtRGBA32Z = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
				int nDisp = 0;
				const bool copyClean = (out.outputCleanTex != nullptr);
				const bool copyOutY = cfg_.ModifiesPixels() && (out.outputYTex != nullptr);
				const bool zeroDelta = (out.tdDeltaTex != nullptr);
				if (copyClean || copyOutY || zeroDelta)
				{
					const bool distinctRec = copyOutY && (curCleanTex != in.receivedYTex);
					std::string hdr = Detail::StaticGeomDefines(w, h, out.cellsW, out.cellsH, cellPx);
					hdr += VpvGpu::DefineInt("TD_SEED_HAS_CARRY", 0);
					hdr += VpvGpu::DefineInt("TD_SEED_HAS_CLEAN", copyClean ? 1 : 0);
					hdr += VpvGpu::DefineInt("TD_SEED_HAS_OUT_Y", copyOutY ? 1 : 0);
					hdr += VpvGpu::DefineInt("TD_SEED_HAS_DELTA", zeroDelta ? 1 : 0);
					hdr += VpvGpu::DefineInt("TD_SEED_DISTINCT_REC", distinctRec ? 1 : 0);
					hdr += Shaders::kCoreHelpers;
					pl_shader_desc d[5]{};
					int nd = 0;
					d[nd++] = VpvGpu::Sampled("src_clean", curCleanTex);
					if (distinctRec) d[nd++] = VpvGpu::Sampled("src_rec", in.receivedYTex);
					if (copyClean) d[nd++] = VpvGpu::Storage("dst_clean", out.outputCleanTex);
					if (copyOutY) d[nd++] = VpvGpu::Storage("dst_out_y", out.outputYTex);
					if (zeroDelta) d[nd++] = VpvGpu::Storage("dst_delta", out.tdDeltaTex);
					if (!VpvGpu::Pass(dispatch, passName, hdr, Shaders::kPassSeedCopy,
					                  d, nd, nullptr, 0, Detail::GroupsFor(w, 16), Detail::GroupsFor(h, 16), 0, 16, 16))
					{
						return failVisible("TdV2GpuEngine::ProcessFrameGpu resync/flash passthrough dispatch failed", StandInKind::GpuDispatchFailed);
					}
					++nDisp;
				}
				const bool zeroMaps = (out.tdMapsTex != nullptr);
				const bool zeroDiag = (out.diagFlagsTex != nullptr);
				const bool zeroGuard = (out.guardCellTex != nullptr);
				const bool zeroWarp = (out.warpDiagTex != nullptr);
				if ((zeroMaps || zeroDiag || zeroGuard || zeroWarp) && fmtRG32Z && fmtRGBA32Z)
				{
					pl_tex dMaps = zeroMaps ? out.tdMapsTex : outTdMapsTex_;
					pl_tex dDiag = zeroDiag ? out.diagFlagsTex : outDiagFlagsTex_;
					pl_tex dGuard = zeroGuard ? out.guardCellTex : outGuardCellTex_;
					pl_tex dWarp = zeroWarp ? out.warpDiagTex : outWarpDiagTex_;
					if (!dMaps && !Detail::EnsureTex(gpu, outTdMapsTex_, out.cellsW, 3 * out.cellsH, fmtRGBA32Z, true, true, false, true))
						return failVisible("TdV2GpuEngine resync/flash tdMaps alloc failed", StandInKind::GpuDispatchFailed);
					if (!dMaps) dMaps = outTdMapsTex_;
					if (!dDiag && !Detail::EnsureTex(gpu, outDiagFlagsTex_, out.cellsW, out.cellsH, fmtRGBA32Z, true, true, false, true))
						return failVisible("TdV2GpuEngine resync/flash diag alloc failed", StandInKind::GpuDispatchFailed);
					if (!dDiag) dDiag = outDiagFlagsTex_;
					if (!dGuard && !Detail::EnsureTex(gpu, outGuardCellTex_, out.cellsW, out.cellsH, fmtRG32Z, true, true, false, true))
						return failVisible("TdV2GpuEngine resync/flash guard alloc failed", StandInKind::GpuDispatchFailed);
					if (!dGuard) dGuard = outGuardCellTex_;
					if (!dWarp && !Detail::EnsureTex(gpu, outWarpDiagTex_, out.cellsW, out.cellsH, fmtRG32Z, true, true, false, true))
						return failVisible("TdV2GpuEngine resync/flash warpDiag alloc failed", StandInKind::GpuDispatchFailed);
					if (!dWarp) dWarp = outWarpDiagTex_;
					const float uZM = zeroMaps ? 1.0f : 0.0f, uZD = zeroDiag ? 1.0f : 0.0f;
					const float uZG = zeroGuard ? 1.0f : 0.0f, uZW = zeroWarp ? 1.0f : 0.0f, uLG = 0.0f;
					pl_shader_desc dz[4] = {
						VpvGpu::Storage("dst_td_maps", dMaps),
						VpvGpu::Storage("dst_diag", dDiag),
						VpvGpu::Storage("dst_guard", dGuard),
						VpvGpu::Storage("dst_warp_diag", dWarp)
					};
					pl_shader_var vz[5] = {
						VpvGpu::Var("u_zero_maps", &uZM), VpvGpu::Var("u_zero_diag", &uZD),
						VpvGpu::Var("u_zero_guard", &uZG), VpvGpu::Var("u_zero_warp_diag", &uZW),
						VpvGpu::Var("u_maps_light_gain", &uLG)
					};
					if (!VpvGpu::Pass(dispatch, "td_v2_p0_zero_cells",
					                  Detail::StaticGeomDefines(w, h, out.cellsW, out.cellsH, cellPx),
					                  Shaders::kPassSeedZeroCells, dz, 4, vz, 5,
					                  Detail::GroupsFor(out.cellsW, 8), Detail::GroupsFor(out.cellsH, 8), 0, 8, 8))
					{
						return failVisible("TdV2GpuEngine resync/flash zero-cells dispatch failed", StandInKind::GpuDispatchFailed);
					}
					++nDisp;
				}
				out.dispatchCount = nDisp;
				lastDispatchCount_ = nDisp;
				out.tdMaps.assign(numCells, TdMapsView::Block{});
				out.succeeded = true;
				return true;
			};

			// s3.5 Resync / Discontinuity / Seek: full cold-start flush WITHOUT seeding frame 0!
			if (in.isResync)
			{
				ResetCarry(gpu);
				out.carryReset = true;
				out.resyncReset = true;
				hasLastSeq_ = true;
				lastSeq_ = in.seq;
				return runZeroCarryPassthrough("td_v2_p0_resync_pass");
			}

			// s3.5 Flash / Strobe (P4): preserve pre-flash bank, carry, & bandRing untouched; abstain cleanly (K = 0)!
			if (in.isFlash && !effectiveCut)
			{
				out.flashAbstained = true;
				if (standIns != nullptr)
					standIns->Engage(StandInKind::FlashFrameAbstained, "TdV2GpuEngine::ProcessFrameGpu P4 flash abstained (K=0, bank preserved)");
				if (hasAnchor_)
					BreakAnchorHomographyOnFlash(anchorHomography_); // TD-ANCHOR-H HIGH-1: invalidate (see TdV2BlendMath.h)
				if (hasAnchor_ && !in.isPulldownRepeat)
					++anchorAgeFrames_;
				hasLastSeq_ = true;
				lastSeq_ = in.seq;
				return runZeroCarryPassthrough("td_v2_p0_flash_pass");
			}

			// H6: Gate seq/dim discontinuity on (hasCarry_ || hasAnchor_) so anchor-only frames reset cleanly too!
			const bool seqDiscontinuous = (hasCarry_ || hasAnchor_) && hasLastSeq_ &&
				!(in.seq == 0 && lastSeq_ == 0) &&
				(in.seq != lastSeq_ + 1);
			const bool dimChanged = (hasCarry_ && (carryW_ != w || carryH_ != h)) ||
			                        (hasAnchor_ && (anchorW_ != w || anchorH_ != h));
			if (effectiveCut || seqDiscontinuous || dimChanged)
			{
				ResetCarry(gpu);
				out.carryReset = true;
			}
			if (isFadeActive && cfg_.enableDpbDetailBankV2 && standIns != nullptr)
				standIns->Engage(StandInKind::CadenceSuspendedFade, "TdV2GpuEngine::ProcessFrameGpu U7 fade active (bank frozen)");
			if (in.isPulldownRepeat)
				out.pulldownRepeatSkipped = true;

			if (!hasClean && standIns != nullptr)
				standIns->Engage(StandInKind::P10gGrainSeparator, "no upstream P10g split supplied");

			const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
			const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
			const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
			if (!fmtR32 || !fmtRG32 || !fmtRGBA32)
			{
				ResetCarry(gpu);
				out.carryReset = true;
				return failVisible("TdV2GpuEngine::ProcessFrameGpu FP32 formats unsupported", StandInKind::GpuDispatchFailed);
			}

			const bool hasPrepackedMotion = (in.motionVecTex != nullptr && in.motionMetaTex != nullptr);
			std::vector<ActiveRefSpec> refSpecs;
			refSpecs.reserve(kMaxGpuRefs);

			auto tryAddGpuRef = [&](pl_tex refTex, bool useCarry, int motionSlot, int refRole, const CellMotionField* mf, bool exactCopy,
			                        const Homography3x3& camH = Homography3x3{},
			                        const std::vector<double>* focusConf = nullptr,
			                        uint64_t cleanSeq = kInvalidBandRingSeq,
			                        int frameSpan = 1) -> bool
			{
				if (!useCarry)
				{
					if (refTex == nullptr)
						return false;
				}
				else if (!hasCarry_ || carryW_ != w || carryH_ != h || carryCleanTex_ == nullptr)
				{
					return false;
				}
				if (static_cast<int>(refSpecs.size()) >= kMaxGpuRefs)
				{
					if (standIns != nullptr)
						standIns->Engage(StandInKind::TierSteppedDown, "TdV2GpuEngine 3-ref slot cap: 4th ref omitted");
					return false;
				}

				ActiveRefSpec spec;
				spec.gpuCleanTex = useCarry ? carryCleanTex_ : refTex;
				spec.cleanSeq = cleanSeq;
				spec.useGpuCarry = useCarry;
				spec.motionSlot = motionSlot;
				spec.refRole = refRole;
				spec.frameSpan = NormalizeFrameSpan(frameSpan);
				spec.isExactCopy = exactCopy;
				spec.cameraHomography = camH;
				spec.focusConfidence = focusConf;

				if (!hasPrepackedMotion)
				{
					if (mf == nullptr)
					{
						// H9 (plan s1.2 L108 L4): NEVER synthesize whole-frame Still blend when motion field is missing!
						++out.motionStandInRefs;
						if (standIns != nullptr)
						{
							standIns->Engage(StandInKind::MissingMotionNoWholeBlend, "null motion field; ref skipped (no whole-frame Still blend)");
							standIns->Engage(StandInKind::MotionFieldStandIn, "null motion field; ref skipped");
						}
						return false;
					}
					else if (!mf->IsWellFormed(out.cellsW, out.cellsH))
					{
						++out.motionStandInRefs;
						if (standIns != nullptr)
							standIns->Engage(StandInKind::MotionFieldStandIn, "dimension-mismatched motion field; ref rejected");
						return false;
					}
					else
					{
						spec.motion = *mf;
					}
				}
				refSpecs.push_back(std::move(spec));
				return true;
			};

			auto pickUnusedSlot = [&](int preferred0, int preferred1, int preferred2) -> int
			{
				const int prefs[3] = { preferred0, preferred1, preferred2 };
				for (int s : prefs)
				{
					bool used = false;
					for (const auto& rs : refSpecs)
						if (rs.motionSlot == s) { used = true; break; }
					if (!used) return s;
				}
				return preferred0;
			};

			int anchoredCarryRefIdx = -1;
			const int maxAnchorAge = cfg_.enableDpbDetailBankV2
				? (cfg_.maxDpbBankAgeFrames > 0 ? cfg_.maxDpbBankAgeFrames : 4 * kContractBackRefs)
				: (cfg_.maxAnchorAgeFrames > 0 ? cfg_.maxAnchorAgeFrames : kContractBackRefs);
			if (hasAnchor_ && (anchorAgeFrames_ > maxAnchorAge || anchorW_ != w || anchorH_ != h))
			{
				hasAnchor_ = false;
				anchorW_ = 0;
				anchorH_ = 0;
				anchorAgeFrames_ = 0;
				anchorHomography_ = Homography3x3{};
			}

			// Pass 3C: Compose single-resample camera homography H_{cur->key} on unique non-repeat frames.
			const ActiveRect effActCovGpu = in.activeRect.Empty() ? ActiveRect::Full(w, h) : in.activeRect.ClampedTo(w, h);
			// TD-ANCHOR-H: a frame without a P7 step breaks the chain (invalid until the next re-anchor, never stale).
			if (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbHomographyTracking && hasAnchor_ && !in.isPulldownRepeat)
			{
				if (!AdvanceAnchorHomography(anchorHomography_, in.stepCameraHomography, anchorAgeFrames_,
				                             effActCovGpu.x0, effActCovGpu.y0, effActCovGpu.x1, effActCovGpu.y1) && standIns != nullptr)
					standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine composed anchorHomography degenerate/non-finite");
			}

			// Pass 3A adaptive-K & budget-protection controller (HIGH-3: 1:1 CPU parity on covMf, camera-relative speed & enableHardFbOcclusionGate!).
			double activeTileFracGpu = 1.0;
			if (in.activeTileFractionOverride >= 0.0 && std::isfinite(in.activeTileFractionOverride))
			{
				activeTileFracGpu = RampMath::Clamp01(in.activeTileFractionOverride);
			}
			else if (numCells > 0)
			{
				const CellMotionField* covMf = (in.prevPeak.motion != nullptr && in.prevPeak.motion->IsWellFormed(out.cellsW, out.cellsH))
					? in.prevPeak.motion
					: ((in.nextPeak.motion != nullptr && in.nextPeak.motion->IsWellFormed(out.cellsW, out.cellsH))
						? in.nextPeak.motion
						: nullptr);
				size_t actC = 0;
				for (int cy = 0; cy < out.cellsH; ++cy)
				{
					const int py0 = cy * cellPx;
					const int py1 = (std::min)(h, py0 + cellPx);
					if (py1 <= effActCovGpu.y0 || py0 >= effActCovGpu.y1) continue;
					for (int cx = 0; cx < out.cellsW; ++cx)
					{
						const int px0 = cx * cellPx;
						const int px1 = (std::min)(w, px0 + cellPx);
						if (px1 <= effActCovGpu.x0 || px0 >= effActCovGpu.x1) continue;
						const size_t ci = static_cast<size_t>(cy) * out.cellsW + cx;
						if (in.faceMask != nullptr && ci < in.faceMask->size() && (*in.faceMask)[ci] != 0u) continue;
						if (covMf != nullptr)
						{
							if (covMf->valid[ci] == 0u || covMf->cls[ci] == RegionMotionClass::Overlay) continue;
							if (cfg_.enableHardFbOcclusionGate && ci < covMf->fbErrorPx.size() &&
							    std::isfinite(covMf->fbErrorPx[ci]) && covMf->fbErrorPx[ci] > kHardFbOcclusionPx)
								continue;
							if (covMf->cls[ci] == RegionMotionClass::Object)
							{
								const double relSpd = std::hypot(covMf->vx[ci] - covMf->camVx[ci], covMf->vy[ci] - covMf->camVy[ci]);
								if (!std::isfinite(relSpd) || relSpd >= kFastObjectCutoffPx) continue;
							}
						}
						++actC;
					}
				}
				activeTileFracGpu = static_cast<double>(actC) / static_cast<double>(numCells);
				if (covMf == nullptr && lastActiveCellFraction_ >= 0.0)
					activeTileFracGpu = (std::min)(activeTileFracGpu, lastActiveCellFraction_);
			}
			const bool a2eWarmGpu = a2eHistory_.HasValidHistory() || gpuEbHistoryWarm_ || in.hasStepPrior;
			// TD K item 4 (1:1 TdV2ReferenceEngine): a peak target is capped like a non-reference target, never K=0.
			const bool peakTargetGpu = cfg_.processPeakFrames && (in.isConfirmedPeak || in.frameRole == QualityPattern::FrameRole::Peak);
			out.peakTargetFrame = peakTargetGpu;
			if (peakTargetGpu && standIns != nullptr)
				standIns->Engage(StandInKind::PeakTargetFrame, "TdV2GpuEngine peak frame processed as a target");
			const AdaptiveKDecision adaptiveKGpu = ResolveAdaptiveKCap(
				cfg_, w, h,
				peakTargetGpu ? static_cast<int>(QualityPattern::FrameRole::NonReference) : static_cast<int>(in.frameRole),
				peakTargetGpu ? false : in.isConfirmedPeak, activeTileFracGpu, coverageAdaptiveState_, a2eWarmGpu);
			out.activeTileFraction = adaptiveKGpu.activeTileFraction;
			out.effectiveKCap = adaptiveKGpu.maxExternalRefs;
			out.auto4k60SingleRefActive = adaptiveKGpu.auto4k60Active;
			out.roleAdaptiveKReduced = adaptiveKGpu.roleAdaptiveReduced;
			out.coverageAdaptiveKCapped = adaptiveKGpu.coverageAdaptiveCapped;
			if (standIns != nullptr)
			{
				if (adaptiveKGpu.auto4k60Active)
					standIns->Engage(StandInKind::Auto4k60SingleRefCap, "4K50/60p auto K=1 cap active");
				if (adaptiveKGpu.roleAdaptiveReduced)
					standIns->Engage(StandInKind::RoleAdaptiveKReduced,
						adaptiveKGpu.maxExternalRefs == 0 ? "clean peak K=0 passthrough" : "shallow-dip K=1 cap");
				if (adaptiveKGpu.coverageAdaptiveCapped)
					standIns->Engage(StandInKind::CoverageAdaptiveKCapped, "active-tile coverage hysteresis K=2->1 cap");
			}

			// TD K: a reference that is the target frame itself (sequence or texture identity) is never used.
			auto isSelfGpuRef = [&](const GpuReferenceInput& r) -> bool
			{
				return (r.cleanSeq != kInvalidBandRingSeq && r.cleanSeq == in.seq) ||
				       (r.cleanTex != nullptr && (r.cleanTex == in.receivedYTex || r.cleanTex == in.cleanYTex));
			};
			auto rejectSelfGpu = [&](const GpuReferenceInput& r, const char* what) -> bool
			{
				if (r.cleanTex == nullptr || !isSelfGpuRef(r))
					return false;
				++out.selfRefsRejected;
				++out.selectorSkipped[static_cast<size_t>(RefSkipReason::Self)];
				if (standIns != nullptr)
					standIns->Engage(StandInKind::RefSelectorCandidateSkipped, what);
				return true;
			};
			const bool selectorGpu = cfg_.refSelectorPolicy != RefSelectorPolicy::Peaks && cfg_.refSelectorPolicy < RefSelectorPolicy::Count;
			out.refSelectorPolicy = cfg_.refSelectorPolicy;
			if (cfg_.refSelectorPolicy != RefSelectorPolicy::Peaks && standIns != nullptr)
				standIns->Engage(StandInKind::RefSelectorActive, RefSelectorPolicyToken(cfg_.refSelectorPolicy));

			if (!effectiveCut && adaptiveKGpu.maxExternalRefs > 0 && selectorGpu)
			{
				// TD K selector (TdV2RefSelector.h, 1:1 with TdV2ReferenceEngine), GPU slot cap kMaxGpuRefs (K <= 3).
				std::vector<RefCandidate> cands;
				std::vector<const GpuReferenceInput*> candRef;
				auto addCand = [&](const GpuReferenceInput& r, int source, RefRole role, RefSide side, RefKind kind, bool cut)
				{
					RefCandidate c;
					c.present = (r.cleanTex != nullptr);
					c.role = role;
					c.side = side;
					c.kind = kind;
					c.span = r.frameSpan < 1 ? 1 : r.frameSpan;
					c.crossesCut = cut;
					c.isSelf = c.present && isSelfGpuRef(r);
					c.identity = r.cleanTex;
					c.source = source;
					cands.push_back(c);
					candRef.push_back(&r);
				};
				addCand(in.prevPeak, kRefSourcePrevPeak, RefRole::PrevPeak, RefSide::Past, RefKind::Peak, false);
				addCand(in.nextPeak, kRefSourceNextPeak, RefRole::NextPeak, RefSide::Future, RefKind::Peak, false);
				addCand(in.prevPeak2, kRefSourcePrevPeak2, RefRole::PrevPeak2, RefSide::Past, RefKind::Peak, false);
				addCand(in.nextPeak2, kRefSourceNextPeak2, RefRole::NextPeak2, RefSide::Future, RefKind::Peak, false);
				for (size_t i = 0; i < in.neighbours.size(); ++i)
				{
					const GpuFrameInput::GpuNeighbourInput& nb = in.neighbours[i];
					addCand(nb.ref, kRefSourceNeighbour0 + static_cast<int>(i),
						nb.side == RefSide::Past ? RefRole::PastNeighbour : RefRole::FutureNeighbour, nb.side, nb.kind, nb.crossesCut);
				}
				const bool anyCap = adaptiveKGpu.auto4k60Active || adaptiveKGpu.roleAdaptiveReduced || adaptiveKGpu.coverageAdaptiveCapped;
				const int kCap = (std::min)(anyCap ? adaptiveKGpu.maxExternalRefs : kMaxBlendRefs, kMaxGpuRefs);
				const RefSelection sel = SelectReferences(cfg_.refSelectorPolicy, cands, MakeRefSelectorLimits(cfg_, in.usableLeadE, kCap));
				out.selectorWanted = sel.wanted;
				for (size_t r = 0; r < sel.skipped.size(); ++r)
					out.selectorSkipped[r] += sel.skipped[r];
				out.selfRefsRejected += static_cast<size_t>(sel.skipped[static_cast<size_t>(RefSkipReason::Self)]);
				if (sel.SkippedVisible() > 0 && standIns != nullptr)
					standIns->Engage(StandInKind::RefSelectorCandidateSkipped, sel.firstReason.c_str());
				if (!anyCap && sel.skipped[static_cast<size_t>(RefSkipReason::SlotsFull)] > 0 && standIns != nullptr)
					standIns->Engage(StandInKind::TierSteppedDown, "TdV2GpuEngine 3-ref slot cap: 4th selected ref omitted");
				for (int si = 0; si < sel.count; ++si)
				{
					const int ci = sel.pick[static_cast<size_t>(si)];
					const RefCandidate& c = cands[static_cast<size_t>(ci)];
					const GpuReferenceInput& r = *candRef[static_cast<size_t>(ci)];
					int slot = -1;
					if (hasPrepackedMotion)
					{
						// H5 fixed-slot contract: only prev peak (0) and next peak (1) have a pre-packed motion slot.
						slot = (c.source == kRefSourcePrevPeak) ? 0 : ((c.source == kRefSourceNextPeak) ? 1 : -1);
						if (slot < 0)
						{
							++out.motionStandInRefs;
							if (standIns != nullptr)
								standIns->Engage(StandInKind::MotionFieldStandIn, "ProcessFrameGpu pre-packed motionVecTex has no fixed slot for this selected ref; skipped");
							continue;
						}
					}
					else
					{
						slot = pickUnusedSlot(0, 1, 2);
					}
					if (tryAddGpuRef(r.cleanTex, false, slot, static_cast<int>(c.role), r.motion, r.isExactCopyOfCurrent, r.ResolvedCameraHomography(), r.focusConfidence, r.cleanSeq, c.span))
						++out.selectorPicked;
				}
			}
			if (!effectiveCut && adaptiveKGpu.maxExternalRefs > 0)
			{
				if (!selectorGpu && in.prevPeak.cleanTex != nullptr && static_cast<int>(refSpecs.size()) < adaptiveKGpu.maxExternalRefs && !rejectSelfGpu(in.prevPeak, "prev peak: the frame itself"))
					tryAddGpuRef(in.prevPeak.cleanTex, false, 0, 0, in.prevPeak.motion, in.prevPeak.isExactCopyOfCurrent, in.prevPeak.ResolvedCameraHomography(), in.prevPeak.focusConfidence, in.prevPeak.cleanSeq, in.prevPeak.frameSpan);
				if (!selectorGpu && in.nextPeak.cleanTex != nullptr && static_cast<int>(refSpecs.size()) < adaptiveKGpu.maxExternalRefs && !rejectSelfGpu(in.nextPeak, "next peak: the frame itself"))
					tryAddGpuRef(in.nextPeak.cleanTex, false, 1, 1, in.nextPeak.motion, in.nextPeak.isExactCopyOfCurrent, in.nextPeak.ResolvedCameraHomography(), in.nextPeak.focusConfidence, in.nextPeak.cleanSeq, in.nextPeak.frameSpan);
				if (!selectorGpu && in.prevPeak2.cleanTex != nullptr && static_cast<int>(refSpecs.size()) < adaptiveKGpu.maxExternalRefs && !rejectSelfGpu(in.prevPeak2, "prev peak 2: the frame itself"))
				{
					if (hasPrepackedMotion)
					{
						// H5 fixed-slot contract: 3-slot prepacked motionVecTex (0=prev, 1=next, 2=carry) has no slot for prevPeak2.
						++out.motionStandInRefs;
						if (standIns != nullptr)
							standIns->Engage(StandInKind::MotionFieldStandIn, "ProcessFrameGpu 3-slot prepacked motionVecTex has no fixed slot for prevPeak2; prevPeak2 skipped");
					}
					else
					{
						const int p2Slot = pickUnusedSlot(1, 2, 0);
						tryAddGpuRef(in.prevPeak2.cleanTex, false, p2Slot, static_cast<int>(RefRole::PrevPeak2), in.prevPeak2.motion, in.prevPeak2.isExactCopyOfCurrent, in.prevPeak2.ResolvedCameraHomography(), in.prevPeak2.focusConfidence, in.prevPeak2.cleanSeq, in.prevPeak2.frameSpan);
					}
				}
				// UPG-BLKR-3 + UPG-HIGH-1 + RED-BUG-6/7a: Single-resample GPU anchored carry from last confirmed peak
				// using canonical RefRole::PrevPeak2 (2), NEVER self-instrumenting against the same-GOP prevPeak!
				const bool anchorDuplicatesPrevPeak =
					(in.prevPeak.cleanTex != nullptr) &&
					(anchorAgeFrames_ <= 1 || in.prevPeak.cleanTex == anchorCleanTex_ || in.prevPeak.cleanTex == anchorSourceTex_);
				const bool anchorDuplicatesPrevPeak2 =
					(in.prevPeak2.cleanTex != nullptr) &&
					(in.prevPeak2.cleanTex == anchorCleanTex_ || in.prevPeak2.cleanTex == anchorSourceTex_);
				if (cfg_.enableAnchoredCarry && hasAnchor_ && !anchorDuplicatesPrevPeak && !anchorDuplicatesPrevPeak2 &&
				    anchorCleanTex_ != nullptr && anchorW_ == w && anchorH_ == h &&
				    anchorAgeFrames_ >= 1 && anchorAgeFrames_ <= maxAnchorAge)
				{
					const int aSlot = hasPrepackedMotion ? 2 : pickUnusedSlot(2, 1, 0);
					const Homography3x3 ancCamH = (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbHomographyTracking && anchorHomography_.valid)
						? anchorHomography_
						: Homography3x3{};
					const int reqAncSpan = NormalizeFrameSpan(in.anchorFrameSpan);
					const int effAncSpan = reqAncSpan > 1 ? reqAncSpan : (anchorAgeFrames_ > 0 ? anchorAgeFrames_ : 1);
					if (tryAddGpuRef(anchorCleanTex_, false, aSlot, static_cast<int>(RefRole::PrevPeak2), in.hasAnchorComposedMotion ? &in.anchorComposedMotion : nullptr, false, ancCamH, nullptr, kInvalidBandRingSeq, effAncSpan))
					{
						anchoredCarryRefIdx = static_cast<int>(refSpecs.size()) - 1;
						out.anchoredCarryUsed = true;
						out.carryUsed = true;
						if (ancCamH.valid)
							out.dpbHomographyUsed = true;
						else if (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbHomographyTracking && standIns != nullptr)
							standIns->Engage(StandInKind::AnchorHomographyChainAbsent,
								"TdV2GpuEngine::ProcessFrameGpu anchor H invalid (no / broken P7 step chain): camera cells on the vectors"); // audit MEDIUM-1
					}
				}
				else if (cfg_.enableCarryForward && hasCarry_ && carryW_ == w && carryH_ == h)
				{
					const int cSlot = hasPrepackedMotion ? 2 : pickUnusedSlot(2, 1, 0);
					if (tryAddGpuRef(nullptr, true, cSlot, static_cast<int>(RefRole::Carry), in.hasCarryMotion ? &in.carryMotion : nullptr, false, Homography3x3{}, in.carryFocusConfidence, kInvalidBandRingSeq, in.carryFrameSpan))
						out.carryUsed = true;
				}
			}

			out.activeRefCount = refSpecs.size();
			if (peakTargetGpu)
				out.peakTargetRefCount = refSpecs.size();

			// Shared zero-copy passthrough helper for seed/cut (no refs) and invalid A2 step-prior early closure:
			// copies curClean into carryCleanTex_ + caller output targets and zeroes cell targets cleanly (ZERO ScratchArena).
			// LOW-1: binds ONLY active target descriptors via compile-time guards so Mode::Shadow / partial-output RealTime
			// callers NEVER allocate wasted full-res outYTex_ / outCleanTex_ / outDeltaTex_ dummy textures!
			auto runZeroCopyPassthrough = [&](float mapsLightGain) -> bool
			{
				const bool needCarrySeed = !in.isPulldownRepeat &&
					(!cfg_.enablePhaseATileEarlyOut || cfg_.enableCarryForward || cfg_.enableAnchoredCarry);
				if (needCarrySeed && !Detail::EnsureTex(gpu, carryCleanTex_, w, h, fmtR32, true, true, true, false))
				{
					ResetCarry(gpu);
					out.carryReset = true;
					return failVisible("TdV2GpuEngine::ProcessFrameGpu carry seed alloc failed", StandInKind::GpuDispatchFailed);
				}
				const bool copyClean = (out.outputCleanTex != nullptr);
				const bool copyOutY = cfg_.ModifiesPixels() && (out.outputYTex != nullptr);
				const bool zeroDelta = (out.tdDeltaTex != nullptr);
				const bool distinctRec = copyOutY && (curCleanTex != in.receivedYTex);

				int seedDispatches = 0;
				if (needCarrySeed || copyClean || copyOutY || zeroDelta)
				{
					std::string hdr = Detail::StaticGeomDefines(w, h, out.cellsW, out.cellsH, cellPx);
					hdr += VpvGpu::DefineInt("TD_SEED_HAS_CARRY", needCarrySeed ? 1 : 0);
					hdr += VpvGpu::DefineInt("TD_SEED_HAS_CLEAN", copyClean ? 1 : 0);
					hdr += VpvGpu::DefineInt("TD_SEED_HAS_OUT_Y", copyOutY ? 1 : 0);
					hdr += VpvGpu::DefineInt("TD_SEED_HAS_DELTA", zeroDelta ? 1 : 0);
					hdr += VpvGpu::DefineInt("TD_SEED_DISTINCT_REC", distinctRec ? 1 : 0);
					hdr += Shaders::kCoreHelpers;

					pl_shader_desc d[6]{};
					int nDescs = 0;
					d[nDescs++] = VpvGpu::Sampled("src_clean", curCleanTex);
					if (distinctRec)
						d[nDescs++] = VpvGpu::Sampled("src_rec", in.receivedYTex);
					if (needCarrySeed)
						d[nDescs++] = VpvGpu::Storage("dst_carry", carryCleanTex_);
					if (copyClean)
						d[nDescs++] = VpvGpu::Storage("dst_clean", out.outputCleanTex);
					if (copyOutY)
						d[nDescs++] = VpvGpu::Storage("dst_out_y", out.outputYTex);
					if (zeroDelta)
						d[nDescs++] = VpvGpu::Storage("dst_delta", out.tdDeltaTex);

					if (!VpvGpu::Pass(dispatch, "td_v2_p0_seed_copy", hdr, Shaders::kPassSeedCopy,
					                  d, nDescs, nullptr, 0, Detail::GroupsFor(w, 16), Detail::GroupsFor(h, 16), 0, 16, 16))
					{
						ResetCarry(gpu);
						out.carryReset = true;
						return failVisible("td_v2_p0_seed_copy dispatch failed", StandInKind::GpuDispatchFailed);
					}
					seedDispatches = 1;
				}

				// Explicitly zero any caller-supplied cell-grid output targets so stale GPU memory never persists.
				const bool zeroMaps = (out.tdMapsTex != nullptr);
				const bool zeroDiag = (out.diagFlagsTex != nullptr);
				const bool zeroGuard = (out.guardCellTex != nullptr);
				const bool zeroWarpDiag = (out.warpDiagTex != nullptr);
				if (zeroMaps || zeroDiag || zeroGuard || zeroWarpDiag)
				{
					pl_tex dstMaps = zeroMaps ? out.tdMapsTex : outTdMapsTex_;
					pl_tex dstDiag = zeroDiag ? out.diagFlagsTex : outDiagFlagsTex_;
					pl_tex dstGuard = zeroGuard ? out.guardCellTex : outGuardCellTex_;
					pl_tex dstWarp = zeroWarpDiag ? out.warpDiagTex : outWarpDiagTex_;
					if (!dstMaps && !Detail::EnsureTex(gpu, outTdMapsTex_, out.cellsW, 3 * out.cellsH, fmtRGBA32, true, true, false, true))
						return failVisible("TdV2GpuEngine::ProcessFrameGpu seed tdMaps target alloc failed", StandInKind::GpuDispatchFailed);
					if (!dstMaps) dstMaps = outTdMapsTex_;
					if (!dstDiag && !Detail::EnsureTex(gpu, outDiagFlagsTex_, out.cellsW, out.cellsH, fmtRGBA32, true, true, false, true))
						return failVisible("TdV2GpuEngine::ProcessFrameGpu seed diag target alloc failed", StandInKind::GpuDispatchFailed);
					if (!dstDiag) dstDiag = outDiagFlagsTex_;
					if (!dstGuard && !Detail::EnsureTex(gpu, outGuardCellTex_, out.cellsW, out.cellsH, fmtRG32, true, true, false, true))
						return failVisible("TdV2GpuEngine::ProcessFrameGpu seed guard target alloc failed", StandInKind::GpuDispatchFailed);
					if (!dstGuard) dstGuard = outGuardCellTex_;
					if (!dstWarp && !Detail::EnsureTex(gpu, outWarpDiagTex_, out.cellsW, out.cellsH, fmtRG32, true, true, false, true))
						return failVisible("TdV2GpuEngine::ProcessFrameGpu seed warpDiag target alloc failed", StandInKind::GpuDispatchFailed);
					if (!dstWarp) dstWarp = outWarpDiagTex_;

					const float uZeroMaps = zeroMaps ? 1.0f : 0.0f;
					const float uZeroDiag = zeroDiag ? 1.0f : 0.0f;
					const float uZeroGuard = zeroGuard ? 1.0f : 0.0f;
					const float uZeroWarp = zeroWarpDiag ? 1.0f : 0.0f;
					const float uMapsLightGain = mapsLightGain;
					pl_shader_desc dz[4] = {
						VpvGpu::Storage("dst_td_maps", dstMaps),
						VpvGpu::Storage("dst_diag", dstDiag),
						VpvGpu::Storage("dst_guard", dstGuard),
						VpvGpu::Storage("dst_warp_diag", dstWarp)
					};
					pl_shader_var vz[5] = {
						VpvGpu::Var("u_zero_maps", &uZeroMaps),
						VpvGpu::Var("u_zero_diag", &uZeroDiag),
						VpvGpu::Var("u_zero_guard", &uZeroGuard),
						VpvGpu::Var("u_zero_warp_diag", &uZeroWarp),
						VpvGpu::Var("u_maps_light_gain", &uMapsLightGain)
					};
					if (!VpvGpu::Pass(dispatch, "td_v2_p0_seed_zero_cells",
					                  Detail::StaticGeomDefines(w, h, out.cellsW, out.cellsH, cellPx),
					                  Shaders::kPassSeedZeroCells, dz, 4, vz, 5,
					                  Detail::GroupsFor(out.cellsW, 8), Detail::GroupsFor(out.cellsH, 8), 0, 8, 8))
					{
						ResetCarry(gpu);
						out.carryReset = true;
						return failVisible("td_v2_p0_seed_zero_cells dispatch failed", StandInKind::GpuDispatchFailed);
					}
					++seedDispatches;
				}

				TdMapsView::Block zeroBlock{};
				zeroBlock.f[TdMapsView::kLightGain] = mapsLightGain;
				out.tdMaps.assign(numCells, zeroBlock);
				out.dispatchCount = seedDispatches;
				lastDispatchCount_ = seedDispatches;
				if (needCarrySeed)
				{
					hasCarry_ = true;
					carryW_ = w;
					carryH_ = h;
				}
				if (in.isConfirmedPeak && cfg_.enableAnchoredCarry && !isFadeActive && !in.isPulldownRepeat)
				{
					if (Detail::EnsureTex(gpu, anchorCleanTex_, w, h, fmtR32, true, true, false, false))
					{
						pl_shader_desc da[2] = {
							VpvGpu::Sampled("src_plane", curCleanTex),
							VpvGpu::Storage("dst_plane", anchorCleanTex_)
						};
						if (VpvGpu::Pass(dispatch, "td_v2_p0_anchor_seed",
						                 Detail::StaticGeomDefines(w, h, out.cellsW, out.cellsH, cellPx),
						                 Shaders::kPassCopyPlaneR32, da, 2, nullptr, 0,
						                 Detail::GroupsFor(w, 16), Detail::GroupsFor(h, 16), 0, 16, 16))
						{
							++seedDispatches;
							out.dispatchCount = seedDispatches;
							lastDispatchCount_ = seedDispatches;
							hasAnchor_ = true;
							anchorW_ = w;
							anchorH_ = h;
							anchorAgeFrames_ = 1;
							anchorHomography_ = AnchorHomographyAtReanchor(in.stepCameraHomography); // TD-ANCHOR-H
							ancBarSlot_ = 0;
							anchorPrecSlot_ = 0;
							anchorSourceTex_ = curCleanTex;
							if (Detail::EnsureTex(gpu, anchorBarredTex_[0], out.cellsW, out.cellsH, fmtR32, true, true, true, false))
							{
								std::vector<float> zBar(numCells, 0.0f);
								Detail::UploadFloats(gpu, anchorBarredTex_[0], zBar.data());
							}
							if (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbKalmanAccum &&
							    Detail::EnsureTex(gpu, anchorPrecTex_[0], out.cellsW, out.cellsH, fmtRG32, true, true, true, true))
							{
								const double dS = DepthScale(cfg_.sourceBits);
								const double bqVar = (dS * dS) / 12.0;
								const float pInit = (bqVar > 1e-12) ? static_cast<float>(1.0 / bqVar) : 1.0f;
								std::vector<float> pBuf(numCells * 2u, 0.0f);
								for (size_t i = 0; i < numCells; ++i) pBuf[i * 2u] = pInit;
								Detail::UploadFloats(gpu, anchorPrecTex_[0], pBuf.data());
							}
						}
					}
				}
				else if (in.isConfirmedPeak && isFadeActive)
				{
					out.fadeFrozenBank = true;
				}
				else if (hasAnchor_ && !in.isPulldownRepeat)
				{
					++anchorAgeFrames_;
				}
				hasLastSeq_ = true;
				lastSeq_ = in.seq;
				out.succeeded = true;
				return true;
			};

			// Seed / cut frame with no references: GPU-only copy into carryCleanTex_ + zero targets.
			if (refSpecs.empty())
			{
				if (in.faceMask != nullptr && !in.faceMask->empty())
				{
					if (in.faceMask->size() != numCells && standIns != nullptr)
					{
						standIns->Engage(
							StandInKind::FaceMaskSizeMismatch,
							in.faceMask->size() < numCells
								? "TdV2GpuEngine::ProcessFrameGpu faceMask undersized vs cell grid; masking trailing cells fail-closed"
								: "TdV2GpuEngine::ProcessFrameGpu faceMask oversized vs cell grid");
					}
					for (size_t i = 0; i < numCells; ++i)
						if (i >= in.faceMask->size() || (*in.faceMask)[i] != 0u) ++out.faceMaskedCells;
				}
				if ((in.faceMaskTex != nullptr || out.faceMaskedCells > 0) && standIns != nullptr)
					standIns->Engage(StandInKind::FaceNonRigidMask);
				return runZeroCopyPassthrough(0.0f);
			}

			// Validate coding step prior upfront (mirrors TdV2ReferenceEngine.h !a2Stats.valid early closure 1:1).
			const Detail::ResolvedA2StepPrior a2 = Detail::ResolveA2StepPrior(
				in.hasStepPrior, in.estimatedStepDelta, in.deadZonePhi, in.zeroCoeffFraction, standIns, cfg_.sourceBits);
			if (!a2.stats.valid)
			{
				if (standIns != nullptr)
				{
					if (a2.inputNonFinite)
						standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine non-finite A2 step/phi stats");
					standIns->Engage(StandInKind::A2StatsInvalid, "invalid stepDelta/deadZonePhi/zeroFrac; delta closed to 0");
				}
				out.a2InvalidCells = numCells;
				if (a2.inputNonFinite)
					out.nonFiniteCells = numCells;
				return runZeroCopyPassthrough(1.0f);
			}

			CoreDispatchParams p{};
			p.seq = in.seq;
			p.w = w;
			p.h = h;
			p.cellsW = out.cellsW;
			p.cellsH = out.cellsH;
			p.cellPx = cellPx;
			p.grainCellPx = cfg_.grainCellPx > 0 ? cfg_.grainCellPx : cellPx;
			p.active = in.activeRect.Empty() ? ActiveRect::Full(w, h) : in.activeRect.ClampedTo(w, h);
			p.recYTex = in.receivedYTex;
			p.curCleanTex = curCleanTex;
			p.hasCleanSplit = hasClean;
			p.motionVecTex = hasPrepackedMotion ? in.motionVecTex : nullptr;
			p.motionMetaTex = hasPrepackedMotion ? in.motionMetaTex : nullptr;
			p.cellPriorTex = in.cellPriorTex;
			p.faceMaskTex = in.faceMaskTex;
			p.fastObjectMaskTex = in.fastObjectMaskTex;
			p.codecModelPbTex = in.codecModelPbTex;
			p.curLowBandTex = effCurLowBandTex;
			p.retainedGrainVar = &in.retainedGrainVar;
			p.cellStepScale = &in.cellStepScale;
			p.explicitFocusChangeCells = in.explicitFocusChangeCells;
			p.explicitDefocusedCells = in.explicitDefocusedCells;
			p.faceMask = in.faceMask;
			p.fastObjectMask = in.fastObjectMask;
			p.regionFocusTex = in.regionFocusTex;
			p.regionPriorsTex = in.regionPriorsTex;
			p.edgeMapTex = in.edgeMapTex;
			p.p11FocusConfidence = in.p11FocusConfidence;
			p.p12TextureDensity = in.p12TextureDensity;
			p.edgeMapCells = in.edgeMapCells;
			p.edgeMapPlane = in.edgeMapPlane;
			p.a2 = a2;
			p.hasStepPrior = in.hasStepPrior;
			p.psdShape = in.psdShape;
			p.fadeKeep = effFadeKeep;
			p.transformIdentified8x8 = in.transformIdentified8x8;
			p.frameRole = in.frameRole;
			p.isConfirmedPeak = in.isConfirmedPeak;
			p.stepCameraHomography = in.stepCameraHomography;
			p.isPulldownRepeat = in.isPulldownRepeat;
			p.anchoredCarryRefIdx = anchoredCarryRefIdx;
			// TD K item 3 (1:1 TdV2ReferenceEngine): per-band slot mask for Pass 1 (gk = 0 on masked (slot, band)).
			p.bandSlotMask = BandSlotMaskFor(refSpecs, out.bandMaskedRefSlots, standIns);
			p.hasAnchorComposedMotion = in.hasAnchorComposedMotion;
			p.anchorComposedMotion = in.hasAnchorComposedMotion ? &in.anchorComposedMotion : nullptr;
			p.hasDirectPeakToPeakMotion = in.hasDirectPeakToPeakMotion;
			p.directPeakToPeakMotion = in.hasDirectPeakToPeakMotion ? &in.directPeakToPeakMotion : nullptr;
			p.outYTex = out.outputYTex;
			p.outCleanTex = out.outputCleanTex;
			p.outDeltaTex = out.tdDeltaTex;
			p.outTdMapsTex = out.tdMapsTex;
			p.outDiagFlagsTex = out.diagFlagsTex;
			p.outGuardCellTex = out.guardCellTex;
			p.outWarpDiagTex = out.warpDiagTex;
			p.outLumaCellWeightsTex = out.lumaCellWeightsTex;
			p.outLumaCellDiagCTex = out.lumaCellDiagCTex;
			p.outLumaMotionGateTex = out.lumaMotionGateTex;
			p.readbackCellDiag = out.readbackCellDiagnostics;
			p.exportCellDiag = in.exportCellDiagnostics;

			CoreDispatchOutcome oc{};
			if (!ExecuteGpuCore(gpu, dispatch, p, refSpecs, arena, oc, standIns))
			{
				out.carryReset = out.carryReset || oc.carryReset;
				out.scratchShort = oc.scratchShort;
				out.lastError = lastError_;
				out.succeeded = false;
				return false;
			}
			out.fableEnergyEstimatorActive = oc.fableEnergyEstimatorActive;
			if (in.exportCellDiagnostics)
			{
				out.diagCellC = std::move(oc.diagCellC);
				out.diagOwnCkk = std::move(oc.diagOwnCkk);
			}

			out.dispatchCount = oc.dispatches;
			out.guardViolationCells = oc.guardViolationCells;
			out.focusVetoCells = oc.focusVetoCells;
			out.faceMaskedCells = oc.faceMaskedCells;
			out.nonFiniteCells += oc.nonFiniteCells;
			out.singularCells = oc.singularCells;
			out.singleRefA2Cells = oc.singleRefA2Cells;
			out.borderBilinearPixels = oc.borderBilinearPixels;
			out.cellsLimited = oc.cellsLimited;
			out.driftReducedSearchUsed = oc.driftReducedSearchUsed;
			out.usedExternalBandMemo = oc.usedExternalBandMemo;
			out.usedNorm16Bands = oc.usedNorm16Bands;
			out.bandRingHits = oc.bandRingHits;
			out.bandRingMisses = oc.bandRingMisses;
			out.voterCarryVetoCells = oc.voterCarryVetoCells;
			out.dpbKalmanUpdatedCells = oc.dpbKalmanUpdatedCells;
			out.fadeFrozenBank = out.fadeFrozenBank || oc.fadeFrozenBank;
			out.realTimeLmOnlyActive = oc.realTimeLmOnlyActive;
			out.fastObjectMaskedCells = oc.fastObjectMaskedCells;
			out.lumaActiveRefCount = lastLumaActiveRefCount_;
			for (int i = 0; i < 3; ++i)
				out.lumaRefRoles[i] = lastLumaRefRoles_[i];
			if (out.lumaCellWeightsTex == nullptr && outLumaCellWeightsTex_ != nullptr)
				out.lumaCellWeightsTex = outLumaCellWeightsTex_;
			if (out.lumaCellDiagCTex == nullptr && outLumaCellDiagCTex_ != nullptr)
				out.lumaCellDiagCTex = outLumaCellDiagCTex_;
			if (out.lumaMotionGateTex == nullptr && outLumaMotionGateTex_ != nullptr)
				out.lumaMotionGateTex = outLumaMotionGateTex_;
			if (out.readbackCellDiagnostics)
				out.tdMaps = std::move(oc.tdMaps);
			out.succeeded = true;
			return true;
		}

		// Execute full TD v2 4-pass compute pipeline on CPU TdV2Plane inputs (routes through shared ExecuteGpuCore!).
		GpuProcessResult ProcessFrame(
			pl_gpu gpu,
			pl_dispatch dispatch,
			const FrameProcessInput& in,
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena,
			StandInRegistry* standIns = nullptr,
			const std::vector<uint8_t>* faceMaskOverride = nullptr)
		{
			GpuProcessResult res;
			lastDispatchCount_ = 0;
			scratchShort_ = false;
			lastError_.clear();

			const int w = in.receivedY.w;
			const int h = in.receivedY.h;
			res.outputY = in.receivedY;

			// Mode::Off -> reset any stale carry so Off->On never blends stale history, ZERO GPU dispatches, byte-identical passthrough.
			if (!cfg_.IsEnabled())
			{
				if (hasCarry_)
				{
					ResetCarry(gpu);
					res.carryReset = true;
				}
				if (w > 0 && h > 0 && !in.receivedY.Empty())
				{
					const int cellPx = cfg_.cellPx > 0 ? cfg_.cellPx : kCanonicalBlockPx;
					res.cellsW = (w + cellPx - 1) / cellPx;
					res.cellsH = (h + cellPx - 1) / cellPx;
					res.tdMaps.resize(static_cast<size_t>(res.cellsW) * static_cast<size_t>(res.cellsH));
					res.tdDelta = TdV2Plane(w, h, 0.0);
					res.outputClean = in.receivedY;
				}
				res.succeeded = true;
				return res;
			}

			auto failVisible = [&](const std::string& msg, StandInKind kind) -> GpuProcessResult
			{
				lastError_ = msg;
				res.lastError = msg;
				res.succeeded = false;
				++failures_;
				if (standIns != nullptr)
					standIns->Engage(kind, msg.c_str());
				return res;
			};

			if (w <= 0 || h <= 0 || in.receivedY.Empty())
				return failVisible("TdV2GpuEngine empty receivedY input", StandInKind::GpuDispatchFailed);

			const int cellPx = cfg_.cellPx > 0 ? cfg_.cellPx : kCanonicalBlockPx;
			const int grainCellPx = cfg_.grainCellPx > 0 ? cfg_.grainCellPx : cellPx;
			res.cellsW = (w + cellPx - 1) / cellPx;
			res.cellsH = (h + cellPx - 1) / cellPx;
			const size_t numCells = static_cast<size_t>(res.cellsW) * static_cast<size_t>(res.cellsH);
			res.tdMaps.resize(numCells);
			res.tdDelta = TdV2Plane(w, h, 0.0);

			if (gpu == nullptr || dispatch == nullptr)
				return failVisible("TdV2GpuEngine null pl_gpu or pl_dispatch", StandInKind::GpuDispatchFailed);

			if (!(PeakCodeForBits(cfg_.sourceBits) > 0.0) || !in.psdShape.IsValid())
			{
				ResetCarry(gpu);
				res.carryReset = true;
				res.nonFiniteCells = numCells;
				return failVisible(
					!(PeakCodeForBits(cfg_.sourceBits) > 0.0)
						? "TdV2GpuEngine invalid sourceBits"
						: "TdV2GpuEngine invalid/non-finite psdShape",
					StandInKind::NonFiniteClosure);
			}

			if (cfg_.enableLongAnchor && standIns != nullptr)
				standIns->Engage(StandInKind::LongPairDrift, "enableLongAnchor requested; 1-session long pair pending");

			bool fadeNonFinite = false;
			const double effFadeKeep = ResolveFadeKeep(in.fadeKeep, fadeNonFinite);
			if (fadeNonFinite)
			{
				if (standIns != nullptr)
					standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine non-finite fadeKeep; failing closed to 0.0");
				res.nonFiniteCells = numCells;
			}
			const bool isFadeActive = (effFadeKeep > 0.0 && effFadeKeep < 1.0);
			const bool effectiveCut = in.isCutOrSpanInvalid || (effFadeKeep <= 0.0);

			// s3.5 Resync / Discontinuity / Seek: full cold-start flush WITHOUT seeding frame 0!
			if (in.isResync)
			{
				ResetCarry(gpu);
				res.carryReset = true;
				res.resyncReset = true;
				hasLastSeq_ = true;
				lastSeq_ = in.seq;
				res.succeeded = true;
				return res;
			}

			// s3.5 Flash / Strobe (P4): preserve pre-flash bank & carry untouched; abstain cleanly (K = 0)!
			if (in.isFlash && !effectiveCut)
			{
				res.flashAbstained = true;
				if (standIns != nullptr)
					standIns->Engage(StandInKind::FlashFrameAbstained, "TdV2GpuEngine P4 flash abstained (K=0, bank preserved)");
				if (hasAnchor_)
					BreakAnchorHomographyOnFlash(anchorHomography_); // TD-ANCHOR-H HIGH-1: invalidate (see TdV2BlendMath.h)
				if (hasAnchor_ && !in.isPulldownRepeat)
					++anchorAgeFrames_;
				hasLastSeq_ = true;
				lastSeq_ = in.seq;
				res.succeeded = true;
				return res;
			}

			// H6: Cut / invalid span, fadeKeep <= 0, resolution change, seek, or non-consecutive frame sequence resets carry AND anchor!
			const bool hasPersistentTemporalState = hasCarry_ || hasAnchor_;
			const bool seqDiscontinuous = hasPersistentTemporalState && hasLastSeq_ &&
				!(in.seq == 0 && lastSeq_ == 0) &&
				(in.seq != lastSeq_ + 1);
			const bool dimChanged = (hasCarry_ && (carryW_ != w || carryH_ != h)) ||
			                        (hasAnchor_ && (anchorW_ != w || anchorH_ != h));
			if (effectiveCut || seqDiscontinuous || dimChanged)
			{
				ResetCarry(gpu);
				res.carryReset = true;
			}
			if (isFadeActive && cfg_.enableDpbDetailBankV2 && standIns != nullptr)
				standIns->Engage(StandInKind::CadenceSuspendedFade, "TdV2GpuEngine U7 fade active (bank frozen)");
			if (in.isPulldownRepeat)
				res.pulldownRepeatSkipped = true;

			// Validate receivedY finite upfront (matches TdV2ReferenceEngine fail-closed behavior).
			for (double val : in.receivedY.v)
			{
				if (!std::isfinite(val))
				{
					if (standIns != nullptr)
						standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine non-finite receivedY");
					ResetCarry(gpu);
					res.carryReset = true;
					res.nonFiniteCells = numCells;
					res.succeeded = true;
					return res;
				}
			}

			const ActiveRect active = in.activeRect.Empty()
				? ActiveRect::Full(w, h)
				: in.activeRect.ClampedTo(w, h);

			// Layer 1: Grain-free clean validation (ownGrain = recY - curClean is computed on GPU in fused Pass 4!).
			const bool hasCleanSplit = (in.hasCleanSplit && !in.cleanY.Empty() && in.cleanY.w == w && in.cleanY.h == h);
			if (hasCleanSplit)
			{
				for (double cv : in.cleanY.v)
				{
					if (!std::isfinite(cv))
					{
						if (standIns != nullptr)
							standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine non-finite cleanY");
						ResetCarry(gpu);
						res.carryReset = true;
						res.nonFiniteCells = numCells;
						res.succeeded = true;
						return res;
					}
				}
				res.outputClean = in.cleanY;
			}
			else
			{
				if (standIns != nullptr)
					standIns->Engage(StandInKind::P10gGrainSeparator, "no upstream P10g split supplied");
				res.outputClean = in.receivedY;
			}

			const TdV2Plane& curCleanPlane = hasCleanSplit ? in.cleanY : in.receivedY;

			const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
			const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
			const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
			if (!fmtR32 || !fmtRG32 || !fmtRGBA32)
			{
				const bool hadCarry = hasCarry_;
				ResetCarry(gpu);
				res.carryReset = res.carryReset || hadCarry;
				return failVisible("TdV2GpuEngine required FP32 texture formats unsupported on pl_gpu", StandInKind::GpuDispatchFailed);
			}

			// Assemble active references BEFORE acquiring ScratchArena or full IO textures so seed/cut frames
			// (refSpecs.empty(), 0 dispatches) never needlessly allocate scratch or trip GpuScratchShortage (M3).
			std::vector<ActiveRefSpec> refSpecs;
			refSpecs.reserve(kMaxGpuRefs);

			auto tryAddRefSpec = [&](const TdV2Plane* refClean, bool useCarry, int motionSlot, int refRole, const CellMotionField* mf, bool exactCopy,
			                         const Homography3x3& camH = Homography3x3{}, pl_tex explicitGpuTex = nullptr,
			                         const std::vector<double>* focusConf = nullptr,
			                         int frameSpan = 1) -> bool
			{
				if (!useCarry && explicitGpuTex == nullptr)
				{
					if (refClean == nullptr || refClean->Empty() || refClean->w != w || refClean->h != h)
						return false;
				}
				else if (useCarry && (!hasCarry_ || carryW_ != w || carryH_ != h || carryCleanTex_ == nullptr))
				{
					return false;
				}
				if (static_cast<int>(refSpecs.size()) >= kMaxGpuRefs)
				{
					if (standIns != nullptr)
						standIns->Engage(StandInKind::TierSteppedDown, "TdV2GpuEngine 3-ref slot cap: 4th ref omitted");
					return false;
				}

				ActiveRefSpec spec;
				spec.cpuClean = refClean;
				spec.gpuCleanTex = useCarry ? carryCleanTex_ : explicitGpuTex;
				spec.useGpuCarry = useCarry || (explicitGpuTex != nullptr);
				spec.motionSlot = motionSlot;
				spec.refRole = refRole;
				spec.frameSpan = NormalizeFrameSpan(frameSpan);
				spec.isExactCopy = exactCopy;
				spec.cameraHomography = camH;
				spec.focusConfidence = focusConf;

				if (mf == nullptr)
				{
					// H9 (plan s1.2 L108 L4): NEVER synthesize whole-frame Still blend when motion field is missing!
					++res.motionStandInRefs;
					if (standIns != nullptr)
					{
						standIns->Engage(StandInKind::MissingMotionNoWholeBlend, "null motion field; ref skipped (no whole-frame Still blend)");
						standIns->Engage(StandInKind::MotionFieldStandIn, "null motion field; ref skipped");
					}
					return false;
				}
				else if (!mf->IsWellFormed(res.cellsW, res.cellsH))
				{
					++res.motionStandInRefs;
					if (standIns != nullptr)
						standIns->Engage(StandInKind::MotionFieldStandIn, "dimension-mismatched motion field; ref rejected");
					return false;
				}
				else
				{
					spec.motion = *mf;
				}
				refSpecs.push_back(std::move(spec));
				return true;
			};

			auto pickUnusedSlot = [&](int preferred0, int preferred1, int preferred2) -> int
			{
				const int prefs[3] = { preferred0, preferred1, preferred2 };
				for (int s : prefs)
				{
					bool used = false;
					for (const auto& rs : refSpecs)
						if (rs.motionSlot == s) { used = true; break; }
					if (!used) return s;
				}
				return preferred0;
			};

			int anchoredCarryRefIdx = -1;
			const int maxAnchorAge = cfg_.enableDpbDetailBankV2
				? (cfg_.maxDpbBankAgeFrames > 0 ? cfg_.maxDpbBankAgeFrames : 4 * kContractBackRefs)
				: (cfg_.maxAnchorAgeFrames > 0 ? cfg_.maxAnchorAgeFrames : kContractBackRefs);
			if (hasAnchor_ && (anchorAgeFrames_ > maxAnchorAge || anchorW_ != w || anchorH_ != h))
			{
				hasAnchor_ = false;
				anchorW_ = 0;
				anchorH_ = 0;
				anchorAgeFrames_ = 0;
				anchorHomography_ = Homography3x3{};
			}

			// Pass 3C: Compose single-resample camera homography H_{cur->key} on unique non-repeat frames.
			// TD-ANCHOR-H: a frame without a P7 step breaks the chain (invalid until the next re-anchor, never stale).
			if (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbHomographyTracking && hasAnchor_ && !in.isPulldownRepeat)
			{
				if (!AdvanceAnchorHomography(anchorHomography_, in.stepCameraHomography, anchorAgeFrames_,
				                             active.x0, active.y0, active.x1, active.y1) && standIns != nullptr)
					standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine composed anchorHomography degenerate/non-finite");
			}

			// Pass 3A adaptive-K & budget-protection controller (HIGH-3: 1:1 CPU parity on covMf, camera-relative speed & enableHardFbOcclusionGate!).
			double activeTileFracCpu = 1.0;
			if (in.activeTileFractionOverride >= 0.0 && std::isfinite(in.activeTileFractionOverride))
			{
				activeTileFracCpu = RampMath::Clamp01(in.activeTileFractionOverride);
			}
			else if (numCells > 0)
			{
				const CellMotionField* covMf = (in.prevPeak.motion != nullptr && in.prevPeak.motion->IsWellFormed(res.cellsW, res.cellsH))
					? in.prevPeak.motion
					: ((in.nextPeak.motion != nullptr && in.nextPeak.motion->IsWellFormed(res.cellsW, res.cellsH))
						? in.nextPeak.motion
						: nullptr);
				size_t actC = 0;
				for (int cy = 0; cy < res.cellsH; ++cy)
				{
					const int py0 = cy * cellPx;
					const int py1 = (std::min)(h, py0 + cellPx);
					if (py1 <= active.y0 || py0 >= active.y1) continue;
					for (int cx = 0; cx < res.cellsW; ++cx)
					{
						const int px0 = cx * cellPx;
						const int px1 = (std::min)(w, px0 + cellPx);
						if (px1 <= active.x0 || px0 >= active.x1) continue;
						const size_t ci = static_cast<size_t>(cy) * res.cellsW + cx;
						if (in.faceMask != nullptr && ci < in.faceMask->size() && (*in.faceMask)[ci] != 0u) continue;
						if (covMf != nullptr)
						{
							if (covMf->valid[ci] == 0u || covMf->cls[ci] == RegionMotionClass::Overlay) continue;
							if (cfg_.enableHardFbOcclusionGate && ci < covMf->fbErrorPx.size() &&
							    std::isfinite(covMf->fbErrorPx[ci]) && covMf->fbErrorPx[ci] > kHardFbOcclusionPx)
								continue;
							if (covMf->cls[ci] == RegionMotionClass::Object)
							{
								const double relSpd = std::hypot(covMf->vx[ci] - covMf->camVx[ci], covMf->vy[ci] - covMf->camVy[ci]);
								if (!std::isfinite(relSpd) || relSpd >= kFastObjectCutoffPx) continue;
							}
						}
						++actC;
					}
				}
				activeTileFracCpu = static_cast<double>(actC) / static_cast<double>(numCells);
			}
			const bool a2eWarmCpu = a2eHistory_.HasValidHistory() || in.hasStepPrior;
			// TD K item 4 (1:1 TdV2ReferenceEngine): a peak target is capped like a non-reference target, never K=0.
			const bool peakTargetCpu = cfg_.processPeakFrames && (in.isConfirmedPeak || in.frameRole == QualityPattern::FrameRole::Peak);
			res.peakTargetFrame = peakTargetCpu;
			if (peakTargetCpu && standIns != nullptr)
				standIns->Engage(StandInKind::PeakTargetFrame, "TdV2GpuEngine peak frame processed as a target");
			const AdaptiveKDecision adaptiveKCpu = ResolveAdaptiveKCap(
				cfg_, w, h,
				peakTargetCpu ? static_cast<int>(QualityPattern::FrameRole::NonReference) : static_cast<int>(in.frameRole),
				peakTargetCpu ? false : in.isConfirmedPeak, activeTileFracCpu, coverageAdaptiveState_, a2eWarmCpu);
			res.activeTileFraction = adaptiveKCpu.activeTileFraction;
			res.effectiveKCap = adaptiveKCpu.maxExternalRefs;
			res.auto4k60SingleRefActive = adaptiveKCpu.auto4k60Active;
			res.roleAdaptiveKReduced = adaptiveKCpu.roleAdaptiveReduced;
			res.coverageAdaptiveKCapped = adaptiveKCpu.coverageAdaptiveCapped;
			if (standIns != nullptr)
			{
				if (adaptiveKCpu.auto4k60Active)
					standIns->Engage(StandInKind::Auto4k60SingleRefCap, "4K50/60p auto K=1 cap active");
				if (adaptiveKCpu.roleAdaptiveReduced)
					standIns->Engage(StandInKind::RoleAdaptiveKReduced,
						adaptiveKCpu.maxExternalRefs == 0 ? "clean peak K=0 passthrough" : "shallow-dip K=1 cap");
				if (adaptiveKCpu.coverageAdaptiveCapped)
					standIns->Engage(StandInKind::CoverageAdaptiveKCapped, "active-tile coverage hysteresis K=2->1 cap");
			}

			// TD K: a reference that is the target frame itself (sequence or plane identity) is never used (1:1 CPU engine).
			auto isSelfCpuRef = [&](const ReferenceInput& r) -> bool
			{
				return (r.sourceSeq != ReferenceInput::kUnknownRefSeq && r.sourceSeq == in.seq) ||
				       (r.cleanPlane != nullptr && (r.cleanPlane == &in.receivedY || r.cleanPlane == &in.cleanY));
			};
			auto rejectSelfCpu = [&](const ReferenceInput& r, const char* what) -> bool
			{
				if (r.cleanPlane == nullptr || !isSelfCpuRef(r))
					return false;
				++res.selfRefsRejected;
				++res.selectorSkipped[static_cast<size_t>(RefSkipReason::Self)];
				if (standIns != nullptr)
					standIns->Engage(StandInKind::RefSelectorCandidateSkipped, what);
				return true;
			};
			const bool selectorCpu = cfg_.refSelectorPolicy != RefSelectorPolicy::Peaks && cfg_.refSelectorPolicy < RefSelectorPolicy::Count;
			res.refSelectorPolicy = cfg_.refSelectorPolicy;
			if (cfg_.refSelectorPolicy != RefSelectorPolicy::Peaks && standIns != nullptr)
				standIns->Engage(StandInKind::RefSelectorActive, RefSelectorPolicyToken(cfg_.refSelectorPolicy));

			if (!effectiveCut && adaptiveKCpu.maxExternalRefs > 0 && selectorCpu)
			{
				// TD K selector (TdV2RefSelector.h, 1:1 with TdV2ReferenceEngine), GPU slot cap kMaxGpuRefs (K <= 3).
				std::vector<RefCandidate> cands;
				std::vector<const ReferenceInput*> candRef;
				auto addCand = [&](const ReferenceInput& r, int source, RefRole role, RefSide side, RefKind kind, bool cut)
				{
					RefCandidate c;
					c.present = (r.cleanPlane != nullptr);
					c.role = role;
					c.side = side;
					c.kind = kind;
					c.span = r.frameSpan < 1 ? 1 : r.frameSpan;
					c.crossesCut = cut;
					c.isSelf = c.present && isSelfCpuRef(r);
					c.identity = r.cleanPlane;
					c.source = source;
					cands.push_back(c);
					candRef.push_back(&r);
				};
				addCand(in.prevPeak, kRefSourcePrevPeak, RefRole::PrevPeak, RefSide::Past, RefKind::Peak, false);
				addCand(in.nextPeak, kRefSourceNextPeak, RefRole::NextPeak, RefSide::Future, RefKind::Peak, false);
				addCand(in.prevPeak2, kRefSourcePrevPeak2, RefRole::PrevPeak2, RefSide::Past, RefKind::Peak, false);
				addCand(in.nextPeak2, kRefSourceNextPeak2, RefRole::NextPeak2, RefSide::Future, RefKind::Peak, false);
				for (size_t i = 0; i < in.neighbours.size(); ++i)
				{
					const FrameProcessInput::NeighbourInput& nb = in.neighbours[i];
					addCand(nb.ref, kRefSourceNeighbour0 + static_cast<int>(i),
						nb.side == RefSide::Past ? RefRole::PastNeighbour : RefRole::FutureNeighbour, nb.side, nb.kind, nb.crossesCut);
				}
				const bool anyCap = adaptiveKCpu.auto4k60Active || adaptiveKCpu.roleAdaptiveReduced || adaptiveKCpu.coverageAdaptiveCapped;
				const int kCap = (std::min)(anyCap ? adaptiveKCpu.maxExternalRefs : kMaxBlendRefs, kMaxGpuRefs);
				const RefSelection sel = SelectReferences(cfg_.refSelectorPolicy, cands, MakeRefSelectorLimits(cfg_, in.usableLeadE, kCap));
				res.selectorWanted = sel.wanted;
				for (size_t r = 0; r < sel.skipped.size(); ++r)
					res.selectorSkipped[r] += sel.skipped[r];
				res.selfRefsRejected += static_cast<size_t>(sel.skipped[static_cast<size_t>(RefSkipReason::Self)]);
				if (sel.SkippedVisible() > 0 && standIns != nullptr)
					standIns->Engage(StandInKind::RefSelectorCandidateSkipped, sel.firstReason.c_str());
				if (!anyCap && sel.skipped[static_cast<size_t>(RefSkipReason::SlotsFull)] > 0 && standIns != nullptr)
					standIns->Engage(StandInKind::TierSteppedDown, "TdV2GpuEngine 3-ref slot cap: 4th selected ref omitted");
				for (int si = 0; si < sel.count; ++si)
				{
					const int ci = sel.pick[static_cast<size_t>(si)];
					const RefCandidate& c = cands[static_cast<size_t>(ci)];
					const ReferenceInput& r = *candRef[static_cast<size_t>(ci)];
					const int slot = pickUnusedSlot(0, 1, 2);
					if (tryAddRefSpec(r.cleanPlane, false, slot, static_cast<int>(c.role), r.motion, r.isExactCopyOfCurrent, r.ResolvedCameraHomography(), nullptr, r.focusConfidence, c.span))
						++res.selectorPicked;
				}
			}
			if (!effectiveCut && adaptiveKCpu.maxExternalRefs > 0)
			{
				if (!selectorCpu && in.prevPeak.cleanPlane != nullptr && static_cast<int>(refSpecs.size()) < adaptiveKCpu.maxExternalRefs && !rejectSelfCpu(in.prevPeak, "prev peak: the frame itself"))
					tryAddRefSpec(in.prevPeak.cleanPlane, false, 0, 0, in.prevPeak.motion, in.prevPeak.isExactCopyOfCurrent, in.prevPeak.ResolvedCameraHomography(), nullptr, in.prevPeak.focusConfidence, in.prevPeak.frameSpan);
				if (!selectorCpu && in.nextPeak.cleanPlane != nullptr && static_cast<int>(refSpecs.size()) < adaptiveKCpu.maxExternalRefs && !rejectSelfCpu(in.nextPeak, "next peak: the frame itself"))
					tryAddRefSpec(in.nextPeak.cleanPlane, false, 1, 1, in.nextPeak.motion, in.nextPeak.isExactCopyOfCurrent, in.nextPeak.ResolvedCameraHomography(), nullptr, in.nextPeak.focusConfidence, in.nextPeak.frameSpan);
				if (!selectorCpu && in.prevPeak2.cleanPlane != nullptr && static_cast<int>(refSpecs.size()) < adaptiveKCpu.maxExternalRefs && !rejectSelfCpu(in.prevPeak2, "prev peak 2: the frame itself"))
				{
					const int p2Slot = pickUnusedSlot(1, 2, 0);
					tryAddRefSpec(in.prevPeak2.cleanPlane, false, p2Slot, static_cast<int>(RefRole::PrevPeak2), in.prevPeak2.motion, in.prevPeak2.isExactCopyOfCurrent, in.prevPeak2.ResolvedCameraHomography(), nullptr, in.prevPeak2.focusConfidence, in.prevPeak2.frameSpan);
				}
				const bool anchorDuplicatesPrevPeak =
					(in.prevPeak.cleanPlane != nullptr) &&
					(anchorAgeFrames_ <= 1 || MatchesAnchorSampleSig(*in.prevPeak.cleanPlane));
				const bool anchorDuplicatesPrevPeak2 =
					(in.prevPeak2.cleanPlane != nullptr) &&
					MatchesAnchorSampleSig(*in.prevPeak2.cleanPlane);
				if (cfg_.enableAnchoredCarry && hasAnchor_ && !anchorDuplicatesPrevPeak && !anchorDuplicatesPrevPeak2 &&
				    anchorCleanTex_ != nullptr && anchorW_ == w && anchorH_ == h &&
				    anchorAgeFrames_ >= 1 && anchorAgeFrames_ <= maxAnchorAge)
				{
					const int aSlot = pickUnusedSlot(2, 1, 0);
					const Homography3x3 ancCamH = (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbHomographyTracking && anchorHomography_.valid)
						? anchorHomography_
						: Homography3x3{};
					const int reqAncSpan = NormalizeFrameSpan(in.anchorFrameSpan);
					const int effAncSpan = reqAncSpan > 1 ? reqAncSpan : (anchorAgeFrames_ > 0 ? anchorAgeFrames_ : 1);
					if (tryAddRefSpec(nullptr, false, aSlot, static_cast<int>(RefRole::PrevPeak2), in.hasAnchorComposedMotion ? &in.anchorComposedMotion : nullptr, false, ancCamH, anchorCleanTex_, nullptr, effAncSpan))
					{
						anchoredCarryRefIdx = static_cast<int>(refSpecs.size()) - 1;
						res.anchoredCarryUsed = true;
						res.carryUsed = true;
						if (ancCamH.valid)
							res.dpbHomographyUsed = true;
						else if (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbHomographyTracking && standIns != nullptr)
							standIns->Engage(StandInKind::AnchorHomographyChainAbsent,
								"TdV2GpuEngine anchor H invalid (no / broken P7 step chain): camera cells on the vectors"); // audit MEDIUM-1
					}
				}
				else if (cfg_.enableCarryForward && hasCarry_ && carryW_ == w && carryH_ == h)
				{
					const int cSlot = pickUnusedSlot(2, 1, 0);
					if (tryAddRefSpec(nullptr, true, cSlot, static_cast<int>(RefRole::Carry), in.hasCarryMotion ? &in.carryMotion : nullptr, false, Homography3x3{}, nullptr, in.carryFocusConfidence, in.carryFrameSpan))
						res.carryUsed = true;
				}
			}

			const std::vector<uint8_t>* effFaceMask = (faceMaskOverride != nullptr) ? faceMaskOverride : Detail::TryGetFaceMask(in);

			res.activeRefCount = refSpecs.size();
			if (peakTargetCpu)
				res.peakTargetRefCount = refSpecs.size();

			// First frame / cut frame with no references: seed ONLY carryCleanTex_ directly (0 dispatches, 0 scratch).
			// MEDIUM-1: Never overwrite carryCleanTex_ on a 3:2 pulldown repeat!
			if (refSpecs.empty())
			{
				if (!in.isPulldownRepeat)
				{
					if (!Detail::EnsureTex(gpu, carryCleanTex_, w, h, fmtR32, true, true, true, false) ||
					    !Detail::UploadPlaneR32F(gpu, carryCleanTex_, curCleanPlane))
					{
						const bool hadCarry = hasCarry_;
						ResetCarry(gpu);
						res.carryReset = res.carryReset || hadCarry;
						return failVisible("TdV2GpuEngine carry seed upload failed", StandInKind::GpuDispatchFailed);
					}
					hasCarry_ = true;
					carryW_ = w;
					carryH_ = h;
				}
				if (effFaceMask != nullptr && !effFaceMask->empty())
				{
					if (effFaceMask->size() != numCells && standIns != nullptr)
					{
						standIns->Engage(
							StandInKind::FaceMaskSizeMismatch,
							effFaceMask->size() < numCells
								? "TdV2GpuEngine faceMask undersized vs cell grid; masking trailing cells fail-closed"
								: "TdV2GpuEngine faceMask oversized vs cell grid");
					}
					for (size_t i = 0; i < numCells; ++i)
						if (i >= effFaceMask->size() || (*effFaceMask)[i] != 0u) ++res.faceMaskedCells;
					if (res.faceMaskedCells > 0 && standIns != nullptr)
						standIns->Engage(StandInKind::FaceNonRigidMask);
				}
				if (in.isConfirmedPeak && cfg_.enableAnchoredCarry && !isFadeActive && !in.isPulldownRepeat)
				{
					if (Detail::EnsureTex(gpu, anchorCleanTex_, w, h, fmtR32, true, true, true, false) &&
					    Detail::UploadPlaneR32F(gpu, anchorCleanTex_, curCleanPlane))
					{
						hasAnchor_ = true;
						anchorW_ = w;
						anchorH_ = h;
						anchorAgeFrames_ = 1;
						anchorHomography_ = AnchorHomographyAtReanchor(in.stepCameraHomography); // TD-ANCHOR-H
						anchorSourceTex_ = nullptr;
						ancBarSlot_ = 0;
						anchorPrecSlot_ = 0;
						RecordAnchorSampleSig(curCleanPlane);
						if (Detail::EnsureTex(gpu, anchorBarredTex_[0], res.cellsW, res.cellsH, fmtR32, true, true, true, false))
						{
							std::vector<float> zBar(numCells, 0.0f);
							Detail::UploadFloats(gpu, anchorBarredTex_[0], zBar.data());
						}
						if (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbKalmanAccum &&
						    Detail::EnsureTex(gpu, anchorPrecTex_[0], res.cellsW, res.cellsH, fmtRG32, true, true, true, true))
						{
							const double dS = DepthScale(cfg_.sourceBits);
							const double bqVar = (dS * dS) / 12.0;
							const float pInit = (bqVar > 1e-12) ? static_cast<float>(1.0 / bqVar) : 1.0f;
							std::vector<float> pBuf(numCells * 2u, 0.0f);
							for (size_t i = 0; i < numCells; ++i) pBuf[i * 2u] = pInit;
							Detail::UploadFloats(gpu, anchorPrecTex_[0], pBuf.data());
						}
					}
				}
				else if (in.isConfirmedPeak && isFadeActive)
				{
					res.fadeFrozenBank = true;
				}
				else if (hasAnchor_ && !in.isPulldownRepeat)
				{
					++anchorAgeFrames_;
				}
				hasLastSeq_ = true;
				lastSeq_ = in.seq;
				res.succeeded = true;
				return res;
			}

			// Validate coding step prior upfront (mirrors TdV2ReferenceEngine.h !a2Stats.valid early closure 1:1).
			const Detail::ResolvedA2StepPrior a2 = Detail::ResolveA2StepPrior(
				in.hasStepPrior, in.estimatedStepDelta, in.deadZonePhi, in.zeroCoeffFraction, standIns, cfg_.sourceBits);
			if (!a2.stats.valid)
			{
				if (standIns != nullptr)
				{
					if (a2.inputNonFinite)
						standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine non-finite A2 step/phi stats");
					standIns->Engage(StandInKind::A2StatsInvalid, "invalid stepDelta/deadZonePhi/zeroFrac; delta closed to 0");
				}
				res.a2InvalidCells = numCells;
				if (a2.inputNonFinite)
					res.nonFiniteCells = numCells;
				for (size_t ci = 0; ci < numCells; ++ci)
				{
					res.tdMaps[ci] = TdMapsView::Block{};
					res.tdMaps[ci].f[TdMapsView::kLightGain] = 1.0f;
				}
				if (!Detail::EnsureTex(gpu, carryCleanTex_, w, h, fmtR32, true, true, true, false) ||
				    !Detail::UploadPlaneR32F(gpu, carryCleanTex_, curCleanPlane))
				{
					const bool hadCarry = hasCarry_;
					ResetCarry(gpu);
					res.carryReset = res.carryReset || hadCarry;
					return failVisible("TdV2GpuEngine carry seed upload failed on invalid A2 stats", StandInKind::GpuDispatchFailed);
				}
				hasCarry_ = true;
				carryW_ = w;
				carryH_ = h;
				if (in.isConfirmedPeak && cfg_.enableAnchoredCarry && !isFadeActive && !in.isPulldownRepeat)
				{
					if (Detail::EnsureTex(gpu, anchorCleanTex_, w, h, fmtR32, true, true, true, false) &&
					    Detail::UploadPlaneR32F(gpu, anchorCleanTex_, curCleanPlane))
					{
						hasAnchor_ = true;
						anchorW_ = w;
						anchorH_ = h;
						anchorAgeFrames_ = 1;
						anchorHomography_ = AnchorHomographyAtReanchor(in.stepCameraHomography); // TD-ANCHOR-H
						anchorSourceTex_ = nullptr;
						ancBarSlot_ = 0;
						anchorPrecSlot_ = 0;
						RecordAnchorSampleSig(curCleanPlane);
						if (Detail::EnsureTex(gpu, anchorBarredTex_[0], res.cellsW, res.cellsH, fmtR32, true, true, true, false))
						{
							std::vector<float> zBar(numCells, 0.0f);
							Detail::UploadFloats(gpu, anchorBarredTex_[0], zBar.data());
						}
						if (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbKalmanAccum &&
						    Detail::EnsureTex(gpu, anchorPrecTex_[0], res.cellsW, res.cellsH, fmtRG32, true, true, true, true))
						{
							const double dS = DepthScale(cfg_.sourceBits);
							const double bqVar = (dS * dS) / 12.0;
							const float pInit = (bqVar > 1e-12) ? static_cast<float>(1.0 / bqVar) : 1.0f;
							std::vector<float> pBuf(numCells * 2u, 0.0f);
							for (size_t i = 0; i < numCells; ++i) pBuf[i * 2u] = pInit;
							Detail::UploadFloats(gpu, anchorPrecTex_[0], pBuf.data());
						}
					}
				}
				else if (in.isConfirmedPeak && isFadeActive)
				{
					res.fadeFrozenBank = true;
				}
				else if (hasAnchor_ && !in.isPulldownRepeat)
				{
					++anchorAgeFrames_;
				}
				hasLastSeq_ = true;
				lastSeq_ = in.seq;
				res.succeeded = true;
				return res;
			}

			// Upload current frame inputs (inOwnGrainTex_ eliminated: computed on GPU as recY - curClean!).
			if (!Detail::EnsureTex(gpu, inRecYTex_, w, h, fmtR32, true, false, true, false) ||
			    !Detail::UploadPlaneR32F(gpu, inRecYTex_, in.receivedY))
			{
				const bool hadCarry = hasCarry_;
				ResetCarry(gpu);
				res.carryReset = res.carryReset || hadCarry;
				return failVisible("TdV2GpuEngine receivedY upload failed", StandInKind::GpuDispatchFailed);
			}
			pl_tex curCleanTex = inRecYTex_;
			if (hasCleanSplit)
			{
				if (!Detail::EnsureTex(gpu, inCleanYTex_, w, h, fmtR32, true, false, true, false) ||
				    !Detail::UploadPlaneR32F(gpu, inCleanYTex_, curCleanPlane))
				{
					const bool hadCarry = hasCarry_;
					ResetCarry(gpu);
					res.carryReset = res.carryReset || hadCarry;
					return failVisible("TdV2GpuEngine cleanY upload failed", StandInKind::GpuDispatchFailed);
				}
				curCleanTex = inCleanYTex_;
			}

			// Optional explicit Field B CodecModel prediction P_B (M1: validate dimensions & upload to GPU).
			pl_tex codecModelPbTex = nullptr;
			if (in.codecModelPb != nullptr)
			{
				if (in.codecModelPb->Empty() || in.codecModelPb->w != w || in.codecModelPb->h != h)
				{
					const bool hadCarry = hasCarry_;
					ResetCarry(gpu);
					res.carryReset = res.carryReset || hadCarry;
					return failVisible("TdV2GpuEngine codecModelPb dimension mismatch", StandInKind::GpuDispatchFailed);
				}
				if (!Detail::EnsureTex(gpu, inCodecModelPbTex_, w, h, fmtR32, true, false, true, false) ||
				    !Detail::UploadPlaneR32F(gpu, inCodecModelPbTex_, *in.codecModelPb))
				{
					const bool hadCarry = hasCarry_;
					ResetCarry(gpu);
					res.carryReset = res.carryReset || hadCarry;
					return failVisible("TdV2GpuEngine codecModelPb upload failed", StandInKind::GpuDispatchFailed);
				}
				codecModelPbTex = inCodecModelPbTex_;
			}

			// Ensure host-readable output staging textures for ProcessFrame readback.
			if (!Detail::EnsureTex(gpu, outYTex_, w, h, fmtR32, true, true, false, true) ||
			    !Detail::EnsureTex(gpu, outCleanTex_, w, h, fmtR32, true, true, false, true) ||
			    !Detail::EnsureTex(gpu, outDeltaTex_, w, h, fmtRG32, true, true, false, true) ||
			    !Detail::EnsureTex(gpu, outTdMapsTex_, res.cellsW, 3 * res.cellsH, fmtRGBA32, true, true, false, true) ||
			    !Detail::EnsureTex(gpu, outDiagFlagsTex_, res.cellsW, res.cellsH, fmtRGBA32, true, true, false, true) ||
			    !Detail::EnsureTex(gpu, outGuardCellTex_, res.cellsW, res.cellsH, fmtRG32, true, true, false, true) ||
			    !Detail::EnsureTex(gpu, outWarpDiagTex_, res.cellsW, res.cellsH, fmtRG32, true, true, false, true))
			{
				const bool hadCarry = hasCarry_;
				ResetCarry(gpu);
				res.carryReset = res.carryReset || hadCarry;
				return failVisible("TdV2GpuEngine output texture allocation failed", StandInKind::GpuDispatchFailed);
			}

			CoreDispatchParams p{};
			p.seq = in.seq;
			p.w = w;
			p.h = h;
			p.cellsW = res.cellsW;
			p.cellsH = res.cellsH;
			p.cellPx = cellPx;
			p.grainCellPx = grainCellPx;
			p.active = active;
			p.recYTex = inRecYTex_;
			p.curCleanTex = curCleanTex;
			p.hasCleanSplit = hasCleanSplit;
			p.retainedGrainVar = &in.retainedGrainVar;
			p.cellStepScale = &in.cellStepScale;
			p.explicitFocusChangeCells = in.explicitFocusChangeCells;
			p.explicitDefocusedCells = Detail::TryGetExplicitDefocusedCells(in);
			p.faceMask = effFaceMask;
			p.fastObjectMask = in.fastObjectMask;
			p.codecModelPbTex = codecModelPbTex;
			p.p11FocusConfidence = in.p11FocusConfidence;
			p.p12TextureDensity = in.p12TextureDensity;
			p.edgeMapCells = in.edgeMapCells;
			p.edgeMapPlane = in.edgeMapPlane;
			p.a2 = a2;
			p.hasStepPrior = in.hasStepPrior;
			p.psdShape = in.psdShape;
			p.fadeKeep = effFadeKeep;
			p.transformIdentified8x8 = in.transformIdentified8x8;
			p.frameRole = in.frameRole;
			p.isConfirmedPeak = in.isConfirmedPeak;
			p.stepCameraHomography = in.stepCameraHomography;
			p.isPulldownRepeat = in.isPulldownRepeat;
			p.anchoredCarryRefIdx = anchoredCarryRefIdx;
			// TD K item 3 (1:1 TdV2ReferenceEngine): per-band slot mask for Pass 1 (gk = 0 on masked (slot, band)).
			p.bandSlotMask = BandSlotMaskFor(refSpecs, res.bandMaskedRefSlots, standIns);
			p.hasAnchorComposedMotion = in.hasAnchorComposedMotion;
			p.anchorComposedMotion = in.hasAnchorComposedMotion ? &in.anchorComposedMotion : nullptr;
			p.hasDirectPeakToPeakMotion = in.hasDirectPeakToPeakMotion;
			p.directPeakToPeakMotion = in.hasDirectPeakToPeakMotion ? &in.directPeakToPeakMotion : nullptr;
			p.outYTex = outYTex_;
			p.outCleanTex = outCleanTex_;
			p.outDeltaTex = outDeltaTex_;
			p.outTdMapsTex = outTdMapsTex_;
			p.outDiagFlagsTex = outDiagFlagsTex_;
			p.outGuardCellTex = outGuardCellTex_;
			p.outWarpDiagTex = outWarpDiagTex_;
			p.readbackCellDiag = true;
			p.exportCellDiag = in.exportCellDiagnostics;

			CoreDispatchOutcome oc{};
			if (!ExecuteGpuCore(gpu, dispatch, p, refSpecs, arena, oc, standIns))
			{
				res.carryReset = res.carryReset || oc.carryReset;
				res.scratchShort = oc.scratchShort;
				res.lastError = lastError_;
				res.succeeded = false;
				return res;
			}
			res.fableEnergyEstimatorActive = oc.fableEnergyEstimatorActive;
			if (in.exportCellDiagnostics)
			{
				res.diagCellC = std::move(oc.diagCellC);
				res.diagOwnCkk = std::move(oc.diagOwnCkk);
			}

			res.dispatchCount = oc.dispatches;
			res.guardViolationCells = oc.guardViolationCells;
			res.focusVetoCells = oc.focusVetoCells;
			res.focusChangeCells = std::move(oc.focusChangeCells);
			res.faceMaskedCells = oc.faceMaskedCells;
			res.nonFiniteCells = oc.nonFiniteCells;
			res.singularCells = oc.singularCells;
			res.singleRefA2Cells = oc.singleRefA2Cells;
			res.borderBilinearPixels = oc.borderBilinearPixels;
			res.usedNorm16Bands = oc.usedNorm16Bands;
			res.bandRingHits = oc.bandRingHits;
			res.bandRingMisses = oc.bandRingMisses;
			res.voterCarryVetoCells = oc.voterCarryVetoCells;
			res.dpbKalmanUpdatedCells = oc.dpbKalmanUpdatedCells;
			res.fadeFrozenBank = res.fadeFrozenBank || oc.fadeFrozenBank;
			res.realTimeLmOnlyActive = oc.realTimeLmOnlyActive;
			res.fastObjectMaskedCells = oc.fastObjectMaskedCells;
			res.tdMaps = std::move(oc.tdMaps);

			// Download full-res planes (Mode::Shadow skips outYTex_ download since outputY == receivedY bit-exact!).
			bool anyBoundEngaged = false;
			if (cfg_.ModifiesPixels())
			{
				TdV2Plane gpuOutY;
				if (!Detail::DownloadPlaneR32F(gpu, outYTex_, w, h, gpuOutY))
				{
					const bool hadCarry = hasCarry_;
					ResetCarry(gpu);
					res.carryReset = res.carryReset || hadCarry;
					return failVisible("TdV2GpuEngine outputY download failed", StandInKind::GpuDispatchFailed);
				}
				res.outputY = std::move(gpuOutY);
			}
			if (!Detail::DownloadPlaneR32F(gpu, outCleanTex_, w, h, res.outputClean) ||
			    !Detail::DownloadDeltaRG32F(gpu, outDeltaTex_, w, h, res.tdDelta, anyBoundEngaged))
			{
				const bool hadCarry = hasCarry_;
				ResetCarry(gpu);
				res.carryReset = res.carryReset || hadCarry;
				return failVisible("TdV2GpuEngine outputClean/tdDelta download failed", StandInKind::GpuDispatchFailed);
			}

			if (in.isConfirmedPeak && cfg_.enableAnchoredCarry && hasAnchor_)
				RecordAnchorSampleSig(res.outputClean);

			if (anyBoundEngaged && standIns != nullptr)
				standIns->Engage(StandInKind::TransformUnknownBound);

			res.succeeded = true;
			return res;
		}

		// Execute Chroma GPU Delta Apply Pass (cached member textures + 0-dispatch fast path for finite all-zero delta!).
		ChromaGpuApplyResult ApplyChromaDeltaGpu(
			pl_gpu gpu,
			pl_dispatch dispatch,
			const ChromaGpuApplyInput& in,
			StandInRegistry* standIns = nullptr)
		{
			ChromaGpuApplyResult res;
			auto failChroma = [&](const std::string& msg, StandInKind kind) -> ChromaGpuApplyResult
			{
				lastError_ = msg;
				res.lastError = msg;
				res.succeeded = false;
				++failures_;
				if (standIns != nullptr)
					standIns->Engage(kind, msg.c_str());
				return res;
			};

			if (!gpu || !dispatch)
				return failChroma("ApplyChromaDeltaGpu null pl_gpu or pl_dispatch", StandInKind::GpuDispatchFailed);
			if (in.lumaW <= 0 || in.lumaH <= 0)
				return failChroma("ApplyChromaDeltaGpu invalid luma dimensions", StandInKind::GpuDispatchFailed);
			if (!std::isfinite(in.siting.shiftX) || !std::isfinite(in.siting.shiftY))
				return failChroma("ApplyChromaDeltaGpu non-finite siting shift", StandInKind::NonFiniteClosure);

			const bool isRgb = (in.deliveredFormat == DeliveredChromaFormat::Rgb444);
			const ChromaSubsampling delivSub = DeliveredSubsampling(in.deliveredFormat);
			const int dSubX = SubsampleX(delivSub);
			const int dSubY = SubsampleY(delivSub);
			const int cSubX = SubsampleX(in.codedSubsampling);
			const int cSubY = SubsampleY(in.codedSubsampling);
			const int dW = ChromaDetail::SubsampledDim(in.lumaW, dSubX);
			const int dH = ChromaDetail::SubsampledDim(in.lumaH, dSubY);
			const int cW = ChromaDetail::SubsampledDim(in.lumaW, cSubX);
			const int cH = ChromaDetail::SubsampledDim(in.lumaH, cSubY);

			if (in.codedDeltaCb.w != cW || in.codedDeltaCb.h != cH ||
			    in.codedDeltaCr.w != cW || in.codedDeltaCr.h != cH)
			{
				return failChroma("ApplyChromaDeltaGpu codedDelta dimension mismatch", StandInKind::GpuDispatchFailed);
			}

			if (isRgb)
			{
				if (in.deliveredR.w != dW || in.deliveredR.h != dH ||
				    in.deliveredG.w != dW || in.deliveredG.h != dH ||
				    in.deliveredB.w != dW || in.deliveredB.h != dH)
				{
					return failChroma("ApplyChromaDeltaGpu RGB dimension mismatch", StandInKind::GpuDispatchFailed);
				}
				if (!std::isfinite(in.matrix.kr) || !std::isfinite(in.matrix.kg) || !std::isfinite(in.matrix.kb) ||
				    !(in.matrix.kg > kEngineNumFloor))
				{
					return failChroma("ApplyChromaDeltaGpu invalid YCbCr matrix", StandInKind::NonFiniteClosure);
				}
			}
			else
			{
				if (in.deliveredCb.w != dW || in.deliveredCb.h != dH ||
				    in.deliveredCr.w != dW || in.deliveredCr.h != dH)
				{
					return failChroma("ApplyChromaDeltaGpu YUV dimension mismatch", StandInKind::GpuDispatchFailed);
				}
			}

			const ActiveRect lumaActive = in.activeRect.Empty()
				? ActiveRect::Full(in.lumaW, in.lumaH)
				: in.activeRect.ClampedTo(in.lumaW, in.lumaH);
			const ActiveRect cActive = ChromaDetail::ToSubsampledActiveRect(lumaActive, in.lumaW, in.lumaH, cSubX, cSubY, cW, cH);
			const ActiveRect dActive = ChromaDetail::ToSubsampledActiveRect(lumaActive, in.lumaW, in.lumaH, dSubX, dSubY, dW, dH);
			const bool identityGrid = (in.codedSubsampling == delivSub && cW == dW && cH == dH);

			// Scan active coded delta; note !(NaN == 0.0) is true, so non-finite coded delta forces allZeroDelta = false.
			bool allZeroDelta = true;
			for (int cy = cActive.y0; cy < cActive.y1 && allZeroDelta; ++cy)
			{
				for (int cx = cActive.x0; cx < cActive.x1; ++cx)
				{
					const size_t i = static_cast<size_t>(cy) * static_cast<size_t>(cW) + static_cast<size_t>(cx);
					if (!(in.codedDeltaCb.v[i] == 0.0) || !(in.codedDeltaCr.v[i] == 0.0))
					{
						allZeroDelta = false;
						break;
					}
				}
			}

			// Speedup (7): when allZeroDelta is true, verify delivered pixels are all finite so M-NEW-1 NaN closure
			// is NEVER skipped; when finite too, return bit-exact passthrough with 0 GPU dispatches!
			if (allZeroDelta)
			{
				bool allDeliveredFinite = true;
				if (isRgb)
				{
					for (size_t i = 0; i < in.deliveredR.v.size(); ++i)
					{
						if (!std::isfinite(in.deliveredR.v[i]) ||
						    !std::isfinite(in.deliveredG.v[i]) ||
						    !std::isfinite(in.deliveredB.v[i]))
						{
							allDeliveredFinite = false;
							break;
						}
					}
				}
				else
				{
					for (size_t i = 0; i < in.deliveredCb.v.size(); ++i)
					{
						if (!std::isfinite(in.deliveredCb.v[i]) || !std::isfinite(in.deliveredCr.v[i]))
						{
							allDeliveredFinite = false;
							break;
						}
					}
				}

				if (allDeliveredFinite)
				{
					if (isRgb)
					{
						res.outR = in.deliveredR;
						res.outG = in.deliveredG;
						res.outB = in.deliveredB;
					}
					else
					{
						res.outCb = in.deliveredCb;
						res.outCr = in.deliveredCr;
					}
					res.deliveredDeltaCb = TdV2Plane(dW, dH, 0.0);
					res.deliveredDeltaCr = TdV2Plane(dW, dH, 0.0);
					res.dispatchCount = 0;
					res.succeeded = true;
					return res;
				}
			}

			const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
			const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
			if (!fmtRG32 || !fmtRGBA32)
				return failChroma("ApplyChromaDeltaGpu required FP32 formats unsupported", StandInKind::GpuDispatchFailed);

			// Reuse cached member textures (pl_tex_recreate is a no-op when size & format match; freed in Release(gpu)).
			if (!Detail::EnsureTex(gpu, chromaCodedDeltaTex_, cW, cH, fmtRG32, true, false, true, false))
				return failChroma("ApplyChromaDeltaGpu codedDelta texture alloc failed", StandInKind::GpuDispatchFailed);

			std::vector<float> codedBuf(static_cast<size_t>(cW) * static_cast<size_t>(cH) * 2u, 0.0f);
			for (size_t i = 0; i < static_cast<size_t>(cW) * static_cast<size_t>(cH); ++i)
			{
				codedBuf[i * 2u + 0u] = static_cast<float>(in.codedDeltaCb.v[i]);
				codedBuf[i * 2u + 1u] = static_cast<float>(in.codedDeltaCr.v[i]);
			}
			if (!Detail::UploadFloats(gpu, chromaCodedDeltaTex_, codedBuf.data()))
				return failChroma("ApplyChromaDeltaGpu codedDelta upload failed", StandInKind::GpuDispatchFailed);

			// Per-frame chroma rects, siting, identity flag, and matrix passed via VpvGpu::Var float UBOs (zero recompiles!).
			const float uDShiftX = dSubX > 1 ? in.siting.shiftX : 0.0f;
			const float uDShiftY = dSubY > 1 ? in.siting.shiftY : 0.0f;
			const float uCShiftX = cSubX > 1 ? in.siting.shiftX : 0.0f;
			const float uCShiftY = cSubY > 1 ? in.siting.shiftY : 0.0f;
			const float uAllZeroDelta = allZeroDelta ? 1.0f : 0.0f;
			const float uIdentityGrid = identityGrid ? 1.0f : 0.0f;
			const float uCAx0 = static_cast<float>(cActive.x0);
			const float uCAy0 = static_cast<float>(cActive.y0);
			const float uCAx1 = static_cast<float>(cActive.x1);
			const float uCAy1 = static_cast<float>(cActive.y1);
			const float uDAx0 = static_cast<float>(dActive.x0);
			const float uDAy0 = static_cast<float>(dActive.y0);
			const float uDAx1 = static_cast<float>(dActive.x1);
			const float uDAy1 = static_cast<float>(dActive.y1);
			const float uKr = static_cast<float>(in.matrix.kr);
			const float uKg = static_cast<float>(in.matrix.kg);
			const float uKb = static_cast<float>(in.matrix.kb);

			std::string hdr;
			hdr += VpvGpu::DefineInt("TD_DW", dW);
			hdr += VpvGpu::DefineInt("TD_DH", dH);
			hdr += VpvGpu::DefineInt("TD_DSUB_X", dSubX);
			hdr += VpvGpu::DefineInt("TD_DSUB_Y", dSubY);
			hdr += VpvGpu::DefineInt("TD_CSUB_X", cSubX);
			hdr += VpvGpu::DefineInt("TD_CSUB_Y", cSubY);
			hdr += VpvGpu::Define("TD_NUM_FLOOR", kEngineNumFloor);
			hdr += Shaders::kCoreHelpers;
			hdr += Shaders::kPassChromaDeltaHeader;

			const int gx = Detail::GroupsFor(dW, 16);
			const int gy = Detail::GroupsFor(dH, 16);

			auto recordChromaStandIns = [&]()
			{
				if (standIns == nullptr)
					return;
				if (res.nonFinitePixels > 0)
					standIns->Engage(StandInKind::NonFiniteClosure, "ApplyChromaDeltaGpu GPU non-finite closure");
				if (res.borderBilinearPixels > 0)
					standIns->Engage(StandInKind::BorderBilinearFallback, "ApplyChromaDeltaGpu active border");
			};

			if (!isRgb)
			{
				bool ok = Detail::EnsureTex(gpu, chromaDelivUvTex_, dW, dH, fmtRG32, true, false, true, false) &&
				          Detail::EnsureTex(gpu, chromaOutUvTex_, dW, dH, fmtRGBA32, true, true, false, true) &&
				          Detail::EnsureTex(gpu, chromaOutDeltaTex_, dW, dH, fmtRG32, true, true, false, true);
				if (ok)
				{
					std::vector<float> uvBuf(static_cast<size_t>(dW) * static_cast<size_t>(dH) * 2u, 0.0f);
					for (size_t i = 0; i < in.deliveredCb.v.size(); ++i)
					{
						uvBuf[i * 2u + 0u] = static_cast<float>(in.deliveredCb.v[i]);
						uvBuf[i * 2u + 1u] = static_cast<float>(in.deliveredCr.v[i]);
					}
					ok = Detail::UploadFloats(gpu, chromaDelivUvTex_, uvBuf.data());
				}
				if (ok)
				{
					pl_shader_desc d[4] = {
						VpvGpu::Sampled("deliv_uv", chromaDelivUvTex_),
						VpvGpu::Sampled("coded_delta", chromaCodedDeltaTex_),
						VpvGpu::Storage("out_uv", chromaOutUvTex_),
						VpvGpu::Storage("out_delta", chromaOutDeltaTex_)
					};
					pl_shader_var cv[14] = {
						VpvGpu::Var("u_dshift_x", &uDShiftX),
						VpvGpu::Var("u_dshift_y", &uDShiftY),
						VpvGpu::Var("u_cshift_x", &uCShiftX),
						VpvGpu::Var("u_cshift_y", &uCShiftY),
						VpvGpu::Var("u_all_zero_delta", &uAllZeroDelta),
						VpvGpu::Var("u_identity_grid", &uIdentityGrid),
						VpvGpu::Var("u_cax0", &uCAx0),
						VpvGpu::Var("u_cay0", &uCAy0),
						VpvGpu::Var("u_cax1", &uCAx1),
						VpvGpu::Var("u_cay1", &uCAy1),
						VpvGpu::Var("u_dax0", &uDAx0),
						VpvGpu::Var("u_day0", &uDAy0),
						VpvGpu::Var("u_dax1", &uDAx1),
						VpvGpu::Var("u_day1", &uDAy1)
					};
					ok = VpvGpu::Pass(dispatch, "td_v2_chroma_apply_yuv", hdr, Shaders::kPassChromaApplyYuv,
					                  d, 4, cv, 14, gx, gy, 0, 16, 16);
					if (ok)
						res.dispatchCount = 1;
				}
				if (ok)
				{
					std::vector<float> outBuf(static_cast<size_t>(dW) * static_cast<size_t>(dH) * 4u, 0.0f);
					std::vector<float> delOutBuf(static_cast<size_t>(dW) * static_cast<size_t>(dH) * 2u, 0.0f);
					ok = Detail::DownloadFloats(gpu, chromaOutUvTex_, outBuf.data()) &&
					     Detail::DownloadFloats(gpu, chromaOutDeltaTex_, delOutBuf.data());
					if (ok)
					{
						res.outCb = TdV2Plane(dW, dH, 0.0);
						res.outCr = TdV2Plane(dW, dH, 0.0);
						res.deliveredDeltaCb = TdV2Plane(dW, dH, 0.0);
						res.deliveredDeltaCr = TdV2Plane(dW, dH, 0.0);
						for (size_t i = 0; i < res.outCb.v.size(); ++i)
						{
							res.outCb.v[i] = static_cast<double>(outBuf[i * 4u + 0u]);
							res.outCr.v[i] = static_cast<double>(outBuf[i * 4u + 1u]);
							const unsigned fl = static_cast<unsigned>(Detail::NonNegRoundToSize(outBuf[i * 4u + 2u]));
							if ((fl & 1u) != 0u) ++res.nonFinitePixels;
							if ((fl & 2u) != 0u) ++res.borderBilinearPixels;
							res.deliveredDeltaCb.v[i] = static_cast<double>(delOutBuf[i * 2u + 0u]);
							res.deliveredDeltaCr.v[i] = static_cast<double>(delOutBuf[i * 2u + 1u]);
						}
					}
				}
				if (!ok)
					return failChroma("td_v2_chroma_apply_yuv dispatch or transfer failed", StandInKind::GpuDispatchFailed);
				recordChromaStandIns();
				res.succeeded = true;
				return res;
			}

			// Unclipped RGB delivery path (cached member textures).
			bool ok = Detail::EnsureTex(gpu, chromaDelivRgbTex_, dW, dH, fmtRGBA32, true, false, true, false) &&
			          Detail::EnsureTex(gpu, chromaOutRgbTex_, dW, dH, fmtRGBA32, true, true, false, true) &&
			          Detail::EnsureTex(gpu, chromaOutDeltaTex_, dW, dH, fmtRG32, true, true, false, true);
			if (ok)
			{
				std::vector<float> rgbBuf(static_cast<size_t>(dW) * static_cast<size_t>(dH) * 4u, 0.0f);
				for (size_t i = 0; i < in.deliveredR.v.size(); ++i)
				{
					rgbBuf[i * 4u + 0u] = static_cast<float>(in.deliveredR.v[i]);
					rgbBuf[i * 4u + 1u] = static_cast<float>(in.deliveredG.v[i]);
					rgbBuf[i * 4u + 2u] = static_cast<float>(in.deliveredB.v[i]);
					rgbBuf[i * 4u + 3u] = 0.0f;
				}
				ok = Detail::UploadFloats(gpu, chromaDelivRgbTex_, rgbBuf.data());
			}
			if (ok)
			{
				pl_shader_desc d[4] = {
					VpvGpu::Sampled("deliv_rgb", chromaDelivRgbTex_),
					VpvGpu::Sampled("coded_delta", chromaCodedDeltaTex_),
					VpvGpu::Storage("out_rgb", chromaOutRgbTex_),
					VpvGpu::Storage("out_delta", chromaOutDeltaTex_)
				};
				pl_shader_var rv[17] = {
					VpvGpu::Var("u_dshift_x", &uDShiftX),
					VpvGpu::Var("u_dshift_y", &uDShiftY),
					VpvGpu::Var("u_cshift_x", &uCShiftX),
					VpvGpu::Var("u_cshift_y", &uCShiftY),
					VpvGpu::Var("u_all_zero_delta", &uAllZeroDelta),
					VpvGpu::Var("u_identity_grid", &uIdentityGrid),
					VpvGpu::Var("u_cax0", &uCAx0),
					VpvGpu::Var("u_cay0", &uCAy0),
					VpvGpu::Var("u_cax1", &uCAx1),
					VpvGpu::Var("u_cay1", &uCAy1),
					VpvGpu::Var("u_dax0", &uDAx0),
					VpvGpu::Var("u_day0", &uDAy0),
					VpvGpu::Var("u_dax1", &uDAx1),
					VpvGpu::Var("u_day1", &uDAy1),
					VpvGpu::Var("u_kr", &uKr),
					VpvGpu::Var("u_kg", &uKg),
					VpvGpu::Var("u_kb", &uKb)
				};
				ok = VpvGpu::Pass(dispatch, "td_v2_chroma_apply_rgb", hdr, Shaders::kPassChromaApplyRgb,
				                  d, 4, rv, 17, gx, gy, 0, 16, 16);
				if (ok)
					res.dispatchCount = 1;
			}
			if (ok)
			{
				std::vector<float> rgbOutBuf(static_cast<size_t>(dW) * static_cast<size_t>(dH) * 4u, 0.0f);
				std::vector<float> delOutBuf(static_cast<size_t>(dW) * static_cast<size_t>(dH) * 2u, 0.0f);
				ok = Detail::DownloadFloats(gpu, chromaOutRgbTex_, rgbOutBuf.data()) &&
				     Detail::DownloadFloats(gpu, chromaOutDeltaTex_, delOutBuf.data());
				if (ok)
				{
					res.outR = TdV2Plane(dW, dH, 0.0);
					res.outG = TdV2Plane(dW, dH, 0.0);
					res.outB = TdV2Plane(dW, dH, 0.0);
					res.deliveredDeltaCb = TdV2Plane(dW, dH, 0.0);
					res.deliveredDeltaCr = TdV2Plane(dW, dH, 0.0);
					for (size_t i = 0; i < res.outR.v.size(); ++i)
					{
						res.outR.v[i] = static_cast<double>(rgbOutBuf[i * 4u + 0u]);
						res.outG.v[i] = static_cast<double>(rgbOutBuf[i * 4u + 1u]);
						res.outB.v[i] = static_cast<double>(rgbOutBuf[i * 4u + 2u]);
						const unsigned fl = static_cast<unsigned>(Detail::NonNegRoundToSize(rgbOutBuf[i * 4u + 3u]));
						if ((fl & 1u) != 0u) ++res.nonFinitePixels;
						if ((fl & 2u) != 0u) ++res.borderBilinearPixels;
						res.deliveredDeltaCb.v[i] = static_cast<double>(delOutBuf[i * 2u + 0u]);
						res.deliveredDeltaCr.v[i] = static_cast<double>(delOutBuf[i * 2u + 1u]);
					}
				}
			}
			if (!ok)
				return failChroma("td_v2_chroma_apply_rgb dispatch or transfer failed", StandInKind::GpuDispatchFailed);
			recordChromaStandIns();
			res.succeeded = true;
			return res;
		}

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
			CellMotionField motion;
			bool isExactCopy = false;
			Homography3x3 cameraHomography;
			const std::vector<double>* focusConfidence = nullptr;
		};

		// TD K helpers (role + span uniform encoding for the generalised A1 partner).
		static bool AnyNonLegacyRole(const std::vector<ActiveRefSpec>& specs)
		{
			for (const ActiveRefSpec& sp : specs)
				if (sp.refRole > static_cast<int>(RefRole::Carry))
					return true;
			return false;
		}
		int BandSlotMaskFor(const std::vector<ActiveRefSpec>& specs, size_t& maskedCount, StandInRegistry* standIns) const
		{
			const int K = static_cast<int>(specs.size());
			if (!BandRefMaskingActive(cfg_, K))
				return 511;
			RefRole roles[kMaxGpuRefs] = {};
			for (int k = 0; k < K && k < kMaxGpuRefs; ++k)
				roles[k] = static_cast<RefRole>(specs[static_cast<size_t>(k)].refRole);
			int mask = 0;
			bool anyMasked = false;
			for (int b = 0; b < 3; ++b)
			{
				const int allowed = BandAllowedSlotMask(cfg_, b, roles, (std::min)(K, kMaxGpuRefs));
				for (int k = 0; k < kMaxGpuRefs; ++k)
				{
					if (k >= K || (allowed & (1 << k)) != 0)
						mask |= (1 << (3 * b + k));
					else
					{
						++maskedCount;
						anyMasked = true;
					}
				}
			}
			if (anyMasked && standIns != nullptr)
				standIns->Engage(StandInKind::BandRefCountActive, "TdV2GpuEngine per-band reference count / neighbours off H");
			return mask;
		}
		static float EncodeRoleUniform(int role, int frameSpan, bool withSpan)
		{
			if (!withSpan)
				return static_cast<float>(role);
			const int span = frameSpan < 1 ? 1 : (frameSpan > 255 ? 255 : frameSpan);
			return static_cast<float>(role + 16 * span);
		}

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
			pl_tex motionVecTex = nullptr;       // Optional pre-packed GPU motion (3*cw x ch, fixed slots 0/1/2)
			pl_tex motionMetaTex = nullptr;      // Optional pre-packed GPU motion meta (3*cw x ch, fixed slots 0/1/2)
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
			Homography3x3 stepCameraHomography{};   // TD-ANCHOR-H: this frame's P7 step (a re-anchor keeps the chain only when valid)
			bool isPulldownRepeat = false;
			int anchoredCarryRefIdx = -1;
			int bandSlotMask = 511;               // TD K item 3: bits 0-2 L, 3-5 M, 6-8 H per slot (511 = today)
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
			bool readbackCellDiag = false;
			bool exportCellDiag = false;          // TD-OPT-2: read back per-cell c / own-cell C_kk (Step-0 harness only)
		};

		struct CoreDispatchOutcome
		{
			int dispatches = 0;
			size_t guardViolationCells = 0;
			size_t focusVetoCells = 0;
			std::vector<uint8_t> focusChangeCells;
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
			size_t voterCarryVetoCells = 0;
			size_t dpbKalmanUpdatedCells = 0;
			bool fadeFrozenBank = false;
			bool realTimeLmOnlyActive = false;
			bool fableEnergyEstimatorActive = false;
			size_t fastObjectMaskedCells = 0;
			std::vector<TdMapsView::Block> tdMaps;
			// TD-OPT-2: host-side copies of the exported per-cell c / own-cell C_kk (exportCellDiagnostics only).
			std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3> diagCellC;
			std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3> diagOwnCkk;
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
			pl_tex deltaOutScratch = nullptr;
			pl_tex motionGate = nullptr;
			pl_tex cellWeights = nullptr;
			pl_tex cellDiagC = nullptr;
			pl_tex cellStats = nullptr;
			pl_tex cellFocus = nullptr;

			bool AllNonNull(bool compactBands) const
			{
				if (!warpedVal || !refFlags[0] || !refFlags[1] || !deltaScratch ||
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
			const std::vector<ActiveRefSpec>& refSpecs,
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena,
			CoreDispatchOutcome& oc,
			StandInRegistry* standIns)
		{
			const int w = p.w;
			const int h = p.h;
			const int cw = p.cellsW;
			const int ch = p.cellsH;
			const int wHalf = (w + 1) / 2;
			const int hHalf = (h + 1) / 2;
			const size_t numCells = static_cast<size_t>(cw) * static_cast<size_t>(ch);
			const int K = static_cast<int>(refSpecs.size());
			// SC-05: compact (half-res L, D3) bands exactly when the Config says so (the CPU engine reads the same helper).
			const bool compactBands = HalfResLowBandSplitActive(cfg_);

			auto resetCarryIfActive = [&]()
			{
				const bool hadCarry = hasCarry_;
				ResetCarry(gpu);
				oc.carryReset = oc.carryReset || hadCarry;
			};

			auto failCore = [&](const std::string& msg, StandInKind kind) -> bool
			{
				lastError_ = msg;
				++failures_;
				if (standIns != nullptr)
					standIns->Engage(kind, msg.c_str());
				return false;
			};

			const pl_fmt fmtR16 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R16);
			const pl_fmt fmtRG16 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG16);
			const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
			const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
			const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
			if (!fmtR16 || !fmtR32 || !fmtRG32 || !fmtRGBA32)
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine required FP32/R16 texture formats unsupported on pl_gpu", StandInKind::GpuDispatchFailed);
			}
			const bool useNorm16Bands = compactBands && ShouldUseNorm16Bands(cfg_) && (fmtRG16 != nullptr);
			const pl_fmt fmtBandRG = useNorm16Bands ? fmtRG16 : fmtRG32;
			const VpSkeleton::TexFormat texFmtBandRG = useNorm16Bands ? VpSkeleton::TexFormat::RG16 : VpSkeleton::TexFormat::RG32F;
			oc.usedNorm16Bands = useNorm16Bands;

			// Acquire per-frame scratch via RAII ArenaScopeGuard (or private fallback ONLY when arena == nullptr).
			Detail::ArenaScopeGuard scopeGuard(arena, kArenaScope);
			ScratchSet sc{};
			if (arena != nullptr)
			{
				DestroyPrivateScratch(gpu);

				const uint32_t uw = static_cast<uint32_t>(w);
				const uint32_t uh = static_cast<uint32_t>(h);
				const uint32_t uwH = static_cast<uint32_t>(wHalf);
				const uint32_t uhH = static_cast<uint32_t>(hHalf);
				const uint32_t ucw = static_cast<uint32_t>(cw);
				const uint32_t uch = static_cast<uint32_t>(ch);

				const VpSkeleton::TexShape shFullRGBA{ uw, uh, VpSkeleton::TexFormat::RGBA32F };
				const VpSkeleton::TexShape shHalfBand{ uwH, uhH, texFmtBandRG };
				const VpSkeleton::TexShape shFullBand{ uw, uh, texFmtBandRG };
				const VpSkeleton::TexShape shFullRG{ uw, uh, VpSkeleton::TexFormat::RG32F };
				const VpSkeleton::TexShape shFullR32{ uw, uh, VpSkeleton::TexFormat::R32F };
				const VpSkeleton::TexShape shFullR16{ uw, uh, VpSkeleton::TexFormat::R16 };
				const VpSkeleton::TexShape shCell3RGBA{ 3u * ucw, uch, VpSkeleton::TexFormat::RGBA32F };
				const VpSkeleton::TexShape shCellStats{ 3u * ucw, 3u * uch, VpSkeleton::TexFormat::RGBA32F };
				const VpSkeleton::TexShape shCellRGBA{ ucw, uch, VpSkeleton::TexFormat::RGBA32F };

				bool ok = scopeGuard.opened;
				if (ok)
				{
					if (compactBands)
					{
						// H7 + SC-06: FP32 RG32F by default; optional 16-bit normalized integer RG16 in RealTime for sourceBits <= 12 (NEVER FP16!).
						sc.curBandsMH = arena->Acquire(kArenaOwner, shFullBand);
						for (int i = 0; i < kMaxGpuRefs; ++i)
							sc.refBandsMH[i] = arena->Acquire(kArenaOwner, shFullBand);
						sc.curBandsLD3 = arena->Acquire(kArenaOwner, shHalfBand);
						for (int i = 0; i < kMaxGpuRefs; ++i)
							sc.refBandsLD3[i] = arena->Acquire(kArenaOwner, shHalfBand);
						sc.bandHalfTmp = arena->Acquire(kArenaOwner, shHalfBand);
					}
					else
					{
						sc.curBands = arena->Acquire(kArenaOwner, shFullRGBA);
						for (int i = 0; i < kMaxGpuRefs; ++i)
							sc.refBands[i] = arena->Acquire(kArenaOwner, shFullRGBA);
						sc.bandTmpH = arena->Acquire(kArenaOwner, shFullRGBA);
					}
					sc.warpedVal = arena->Acquire(kArenaOwner, shFullR32);
					sc.refFlags[0] = arena->Acquire(kArenaOwner, shFullR16);
					sc.refFlags[1] = arena->Acquire(kArenaOwner, shFullR16);
					sc.deltaScratch = arena->Acquire(kArenaOwner, shFullRG);
					sc.deltaOutScratch = useNorm16Bands ? arena->Acquire(kArenaOwner, shFullRG) : nullptr;
					sc.motionGate = arena->Acquire(kArenaOwner, shCell3RGBA);
					sc.cellWeights = arena->Acquire(kArenaOwner, shCell3RGBA);
					sc.cellDiagC = arena->Acquire(kArenaOwner, shCell3RGBA);
					sc.cellStats = arena->Acquire(kArenaOwner, shCellStats);
					sc.cellFocus = arena->Acquire(kArenaOwner, shCellRGBA);
					ok = sc.AllNonNull(compactBands) && (!useNorm16Bands || sc.deltaOutScratch != nullptr);
				}
				if (!ok)
				{
					resetCarryIfActive();
					scratchShort_ = true;
					oc.scratchShort = true;
					return failCore("GPU scratch arena shortage (frame skipped visibly)", StandInKind::GpuScratchShortage);
				}
			}
			else
			{
				// LOW-2 / Rule 4: Private scratch fallback (arena == nullptr) MUST NEVER be silent.
				if (standIns != nullptr)
					standIns->Engage(StandInKind::GpuPrivateScratchFallback, "TdV2GpuEngine arena == nullptr; using owned priv* scratch textures");
				if (!EnsurePrivateScratch(gpu, w, h, wHalf, hHalf, cw, ch, compactBands, useNorm16Bands,
				                          fmtR16, fmtR32, fmtBandRG, fmtRG32, fmtRGBA32, sc))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine private scratch texture allocation failed", StandInKind::GpuDispatchFailed);
				}
			}

			const bool phaseAEarlyOut = cfg_.enablePhaseATileEarlyOut;
			const bool needCarryClean = !phaseAEarlyOut || cfg_.enableCarryForward || cfg_.enableAnchoredCarry;
			const bool needOutClean = (p.outCleanTex != nullptr) || !phaseAEarlyOut || (p.isConfirmedPeak && cfg_.enableAnchoredCarry);

			// Speedup #5: Skip allocating persistent carryCleanTex_ / outCleanTex_ in RealTime Phase-A when carry & outClean are unused (-66.4 MiB VRAM @ 4K!).
			if (needCarryClean && !Detail::EnsureTex(gpu, carryCleanTex_, w, h, fmtR32, true, true, true, false))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine carryCleanTex_ allocation failed", StandInKind::GpuDispatchFailed);
			}

			// Resolve or lazily allocate fallback output targets (zero unnecessary allocation when caller supplies pl_tex!).
			pl_tex dstOutClean = p.outCleanTex;
			if (!dstOutClean && needOutClean)
			{
				if (!Detail::EnsureTex(gpu, outCleanTex_, w, h, fmtR32, true, true, false, p.readbackCellDiag))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine outCleanTex_ alloc failed", StandInKind::GpuDispatchFailed);
				}
				dstOutClean = outCleanTex_;
			}
			pl_tex dstOutDelta = p.outDeltaTex;
			if (!dstOutDelta)
			{
				// Zero-copy RealTime (tdDeltaTex == nullptr): reuse arena scratch instead of leaking persistent
				// outDeltaTex_ (saves 66.4 MiB persistent VRAM at 4K and honors includeRealTimeInternalOutputs == false!).
				if (compactBands && useNorm16Bands && sc.deltaOutScratch != nullptr)
				{
					dstOutDelta = sc.deltaOutScratch;
				}
				else if (compactBands && !useNorm16Bands && !p.transformIdentified8x8 && sc.deltaScratch != nullptr)
				{
					dstOutDelta = sc.deltaScratch;
				}
				else
				{
					if (!Detail::EnsureTex(gpu, outDeltaTex_, w, h, fmtRG32, true, true, false, p.readbackCellDiag))
					{
						resetCarryIfActive();
						return failCore("TdV2GpuEngine outDeltaTex_ alloc failed", StandInKind::GpuDispatchFailed);
					}
					dstOutDelta = outDeltaTex_;
				}
			}
			pl_tex dstTdMaps = p.outTdMapsTex;
			if (!dstTdMaps)
			{
				if (!Detail::EnsureTex(gpu, outTdMapsTex_, cw, 3 * ch, fmtRGBA32, true, true, false, p.readbackCellDiag))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine outTdMapsTex_ alloc failed", StandInKind::GpuDispatchFailed);
				}
				dstTdMaps = outTdMapsTex_;
			}
			pl_tex dstDiagFlags = p.outDiagFlagsTex;
			if (!dstDiagFlags)
			{
				if (!Detail::EnsureTex(gpu, outDiagFlagsTex_, cw, ch, fmtRGBA32, true, true, false, p.readbackCellDiag))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine outDiagFlagsTex_ alloc failed", StandInKind::GpuDispatchFailed);
				}
				dstDiagFlags = outDiagFlagsTex_;
			}
			pl_tex dstGuardCell = p.outGuardCellTex;
			if (!dstGuardCell)
			{
				if (!Detail::EnsureTex(gpu, outGuardCellTex_, cw, ch, fmtRG32, true, true, false, p.readbackCellDiag))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine outGuardCellTex_ alloc failed", StandInKind::GpuDispatchFailed);
				}
				dstGuardCell = outGuardCellTex_;
			}
			pl_tex dstWarpDiag = p.outWarpDiagTex;
			if (!dstWarpDiag)
			{
				if (!Detail::EnsureTex(gpu, outWarpDiagTex_, cw, ch, fmtRG32, true, true, false, p.readbackCellDiag))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine outWarpDiagTex_ alloc failed", StandInKind::GpuDispatchFailed);
				}
				dstWarpDiag = outWarpDiagTex_;
			}
			// In Mode::Shadow, kPass4FusedApplyGuard skips out_y store completely; bind dead sc.warpedVal if null (zero UAV aliasing).
			pl_tex dstOutY = p.outYTex;
			if (!dstOutY)
			{
				if (!cfg_.ModifiesPixels())
				{
					dstOutY = sc.warpedVal;
				}
				else
				{
					if (!Detail::EnsureTex(gpu, outYTex_, w, h, fmtR32, true, true, false, true))
					{
						resetCarryIfActive();
						return failCore("TdV2GpuEngine outYTex_ alloc failed", StandInKind::GpuDispatchFailed);
					}
					dstOutY = outYTex_;
				}
			}

			// Upload motion & cellPrior ONLY when caller did not supply pre-packed GPU textures.
			pl_tex motionVecTex = p.motionVecTex;
			pl_tex motionMetaTex = p.motionMetaTex;
			if (!motionVecTex || !motionMetaTex)
			{
				if (!Detail::EnsureTex(gpu, inMotionVecTex_, 3 * cw, ch, fmtRGBA32, true, false, true, false) ||
				    !Detail::EnsureTex(gpu, inMotionMetaTex_, 3 * cw, ch, fmtRGBA32, true, false, true, false))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine motion staging alloc failed", StandInKind::GpuDispatchFailed);
				}
				std::vector<float> motVecBuf(static_cast<size_t>(3 * cw) * static_cast<size_t>(ch) * 4u, 0.0f);
				std::vector<float> motMetaBuf(static_cast<size_t>(3 * cw) * static_cast<size_t>(ch) * 4u, 0.0f);
				for (int k = 0; k < K; ++k)
				{
					const CellMotionField& mf = refSpecs[static_cast<size_t>(k)].motion;
					// H5: pack each reference into its FIXED motion slot (0=prevPeak, 1=nextPeak, 2=carry)
					// matching prepacked GPU motion layout identically!
					const int slot = (std::max)(0, (std::min)(2, refSpecs[static_cast<size_t>(k)].motionSlot));
					const bool hasConf = !mf.confidence.empty();
					const bool hasFb = !mf.fbErrorPx.empty();
					for (int cy = 0; cy < ch; ++cy)
					{
						for (int cx = 0; cx < cw; ++cx)
						{
							const size_t srcIdx = static_cast<size_t>(cy) * cw + cx;
							const size_t dstTexel = static_cast<size_t>(cy) * (3 * cw) + static_cast<size_t>(slot * cw + cx);
							motVecBuf[dstTexel * 4u + 0u] = static_cast<float>(mf.vx[srcIdx]);
							motVecBuf[dstTexel * 4u + 1u] = static_cast<float>(mf.vy[srcIdx]);
							motVecBuf[dstTexel * 4u + 2u] = static_cast<float>(mf.camVx[srcIdx]);
							motVecBuf[dstTexel * 4u + 3u] = static_cast<float>(mf.camVy[srcIdx]);
							motMetaBuf[dstTexel * 4u + 0u] = static_cast<float>(static_cast<int>(mf.cls[srcIdx]));
							motMetaBuf[dstTexel * 4u + 1u] = mf.valid[srcIdx] ? 1.0f : 0.0f;
							motMetaBuf[dstTexel * 4u + 2u] = hasConf ? static_cast<float>(mf.confidence[srcIdx]) : 1.0f;
							motMetaBuf[dstTexel * 4u + 3u] = hasFb ? static_cast<float>(mf.fbErrorPx[srcIdx]) : 0.0f;
						}
					}
				}
				if (!Detail::UploadFloats(gpu, inMotionVecTex_, motVecBuf.data()) ||
				    !Detail::UploadFloats(gpu, inMotionMetaTex_, motMetaBuf.data()))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine motion upload failed", StandInKind::GpuDispatchFailed);
				}
				motionVecTex = inMotionVecTex_;
				motionMetaTex = inMotionMetaTex_;
			}
			// Preserve full backwards compatibility when callers supply legacy 2-channel RG32F motionMetaTex (.z=1.0, .w=0.0).
			const bool motionMetaHasConf = (motionMetaTex->params.format != nullptr && motionMetaTex->params.format->num_components >= 3);
			const bool motionMetaHasFb = (motionMetaTex->params.format != nullptr && motionMetaTex->params.format->num_components >= 4);
			const float uMotionMetaHasConf = motionMetaHasConf ? 1.0f : 0.0f;
			const float uMotionMetaHasFb = motionMetaHasFb ? 1.0f : 0.0f;
			const float uEnableHardFbGate = cfg_.enableHardFbOcclusionGate ? 1.0f : 0.0f;
			const float uEnableSmoothWarp = cfg_.enableSmoothWarpVectors ? 1.0f : 0.0f;

			pl_tex cellPriorTex = p.cellPriorTex;
			if (!cellPriorTex)
			{
				if (!Detail::EnsureTex(gpu, inCellPriorTex_, cw, ch, fmtRGBA32, true, false, true, false))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine cellPrior staging alloc failed", StandInKind::GpuDispatchFailed);
				}
				const int gW = (w + p.grainCellPx - 1) / p.grainCellPx;
				std::vector<float> cellPriorBuf(numCells * 4u, 0.0f);
				bool grainPriorOutOfRange = false;
				for (int cy = 0; cy < ch; ++cy)
				{
					for (int cx = 0; cx < cw; ++cx)
					{
						const size_t cIdx = static_cast<size_t>(cy) * cw + cx;
						float gv = 0.0f;
						if (p.retainedGrainVar != nullptr && !p.retainedGrainVar->empty())
						{
							const int gcx = MapCellToGrainGrid(cx, p.cellPx, p.grainCellPx);
							const int gcy = MapCellToGrainGrid(cy, p.cellPx, p.grainCellPx);
							const size_t gIdx = static_cast<size_t>(gcy) * static_cast<size_t>(gW) + static_cast<size_t>(gcx);
							if (gIdx < p.retainedGrainVar->size())
								gv = static_cast<float>((*p.retainedGrainVar)[gIdx]);
							else
								grainPriorOutOfRange = true;
						}
						float expFc = 0.0f;
						if (p.explicitFocusChangeCells != nullptr && cIdx < p.explicitFocusChangeCells->size() &&
						    (*p.explicitFocusChangeCells)[cIdx] != 0u)
						{
							expFc += 1.0f;
						}
						if (p.explicitDefocusedCells != nullptr && cIdx < p.explicitDefocusedCells->size() &&
						    (*p.explicitDefocusedCells)[cIdx] != 0u)
						{
							expFc += 2.0f;
						}
						float stepScale = 1.0f;
						if (p.cellStepScale != nullptr && cIdx < p.cellStepScale->size())
							stepScale = static_cast<float>((*p.cellStepScale)[cIdx]);
						cellPriorBuf[cIdx * 4u + 0u] = gv;
						cellPriorBuf[cIdx * 4u + 1u] = expFc;
						cellPriorBuf[cIdx * 4u + 2u] = stepScale;
						cellPriorBuf[cIdx * 4u + 3u] = 0.0f;
					}
				}
				if (grainPriorOutOfRange && standIns != nullptr)
					standIns->Engage(StandInKind::GrainPriorOutOfRange, "TdV2GpuEngine retainedGrainVar undersized for cell grid");
				if (!Detail::UploadFloats(gpu, inCellPriorTex_, cellPriorBuf.data()))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine cell prior upload failed", StandInKind::GpuDispatchFailed);
				}
				cellPriorTex = inCellPriorTex_;
			}
			// Preserve full backwards compatibility when callers supply legacy 2-channel RG32F cellPriorTex (.z defaults to 1.0).
			const bool cellPriorHasStepScale = (cellPriorTex->params.format != nullptr && cellPriorTex->params.format->num_components >= 3);
			const float uCellPriorHasStepScale = cellPriorHasStepScale ? 1.0f : 0.0f;

			// H13: Optional Pass-1 face / non-rigid mask texture (zero upload when absent).
			// Reject dimension-mismatched explicit faceMaskTex visibly (never sample OOB);
			// engage FaceMaskSizeMismatch when CPU faceMask size mismatches numCells (masking trailing cells fail-closed when undersized).
			pl_tex faceMaskTex = p.faceMaskTex;
			if (faceMaskTex != nullptr && (faceMaskTex->params.w != cw || faceMaskTex->params.h != ch))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine faceMaskTex dimension mismatch (expected cellsW x cellsH)", StandInKind::FaceMaskSizeMismatch);
			}
			bool hasFaceMask = (faceMaskTex != nullptr);
			size_t cpuFaceMaskedCount = 0;
			if (!hasFaceMask && p.faceMask != nullptr && !p.faceMask->empty())
			{
				if (p.faceMask->size() != numCells && standIns != nullptr)
				{
					standIns->Engage(
						StandInKind::FaceMaskSizeMismatch,
						p.faceMask->size() < numCells
							? "TdV2GpuEngine faceMask undersized vs cell grid; masking trailing cells fail-closed"
							: "TdV2GpuEngine faceMask oversized vs cell grid");
				}
				std::vector<float> fmBuf(numCells, 0.0f);
				for (size_t i = 0; i < numCells; ++i)
				{
					if (i >= p.faceMask->size() || (*p.faceMask)[i] != 0u)
					{
						fmBuf[i] = 1.0f;
						++cpuFaceMaskedCount;
					}
				}
				if (cpuFaceMaskedCount > 0)
				{
					if (!Detail::EnsureTex(gpu, inFaceMaskTex_, cw, ch, fmtR32, true, false, true, false) ||
					    !Detail::UploadFloats(gpu, inFaceMaskTex_, fmBuf.data()))
					{
						resetCarryIfActive();
						return failCore("TdV2GpuEngine faceMask upload failed", StandInKind::GpuDispatchFailed);
					}
					faceMaskTex = inFaceMaskTex_;
					hasFaceMask = true;
				}
			}
			const float uHasFaceMask = hasFaceMask ? 1.0f : 0.0f;
			pl_tex faceMaskBind = hasFaceMask ? faceMaskTex : sc.cellDiagC; // Distinct dummy SRV when unused

			// Pass 4 (Fix 2): Optional per-cell fast-object veto mask (zero upload when absent).
			pl_tex fastObjMaskTex = p.fastObjectMaskTex;
			if (fastObjMaskTex != nullptr && (fastObjMaskTex->params.w != cw || fastObjMaskTex->params.h != ch))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine fastObjectMaskTex dimension mismatch (expected cellsW x cellsH)", StandInKind::NonFiniteClosure);
			}
			bool hasFastObjMask = (fastObjMaskTex != nullptr);
			size_t cpuFastObjCount = 0;
			if (!hasFastObjMask && p.fastObjectMask != nullptr && !p.fastObjectMask->empty())
			{
				std::vector<float> fomBuf(numCells, 0.0f);
				const size_t fomN = (std::min)(numCells, p.fastObjectMask->size());
				for (size_t i = 0; i < fomN; ++i)
				{
					if ((*p.fastObjectMask)[i] != 0u)
					{
						fomBuf[i] = 1.0f;
						++cpuFastObjCount;
					}
				}
				if (cpuFastObjCount > 0)
				{
					if (!Detail::EnsureTex(gpu, inFastObjectMaskTex_, cw, ch, fmtR32, true, false, true, false) ||
					    !Detail::UploadFloats(gpu, inFastObjectMaskTex_, fomBuf.data()))
					{
						resetCarryIfActive();
						return failCore("TdV2GpuEngine fastObjectMask upload failed", StandInKind::GpuDispatchFailed);
					}
					fastObjMaskTex = inFastObjectMaskTex_;
					hasFastObjMask = true;
				}
			}
			oc.fastObjectMaskedCells = cpuFastObjCount;
			if ((cpuFastObjCount > 0 || p.fastObjectMaskTex != nullptr) && standIns != nullptr)
				standIns->Engage(StandInKind::FastObjectMaskActive, "TdV2GpuEngine fast-object mask hard-zeroed moving subject cells");
			const float uHasFastObjMask = hasFastObjMask ? 1.0f : 0.0f;
			const float uEnableTrajDilation = cfg_.enableTrajectoryMotionDilation ? 1.0f : 0.0f;
			// TD pkg B: the L+M bokeh rule (skipFineBandInBokeh, or LowMidCellOnly which implies it).
			const float uSkipFineInBokeh = BokehFineRuleActive(cfg_) ? 1.0f : 0.0f;
			const float uRealTimeLmOnly = cfg_.realTimeLmOnly ? 1.0f : 0.0f;
			oc.realTimeLmOnlyActive = cfg_.realTimeLmOnly;
			if (cfg_.realTimeLmOnly && standIns != nullptr)
				standIns->Engage(StandInKind::RealTimeLmOnlyActive, "TdV2GpuEngine RealTime L+M-only tier active (H-band untouched)");
			// TD-OPT-1: Fable band-energy estimator selected (1:1 with TdV2ReferenceEngine, visible with its form).
			const bool fableMode = cfg_.UsesFableEnergyEstimator();
			oc.fableEnergyEstimatorActive = fableMode;
			if (fableMode && standIns != nullptr)
				standIns->Engage(StandInKind::FableEnergyEstimatorActive, FableFormToken(cfg_.fableForm));

			if (!Detail::EnsureTex(gpu, cellRefBandEnergyTex_, 2 * cw, ch, fmtRGBA32, true, true, false, false) ||
			    !Detail::EnsureTex(gpu, bandRingFiniteTex_, 3, 1, fmtR32, true, true, true, false) ||
			    !EnsureDummySampledTex(gpu, fmtRGBA32))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine cellRefBandEnergyTex/bandRingFiniteTex/dummySampledTex alloc failed", StandInKind::GpuDispatchFailed);
			}

			// Stage A4-1: Optional shared per-region inputs (P11 focus confidence, P12 texture density, kEdgeMap).
			// Strictly lazy-allocated ONLY when an A4-1 toggle is ON and caller supplies CPU fallback vectors (0 VRAM when OFF!).
			const double effBokehMatchDelta = ClampBokehMatchDelta(cfg_.bokehMatchDelta);
			const bool anyRegionFeature = cfg_.enableRegionTailoring || (effBokehMatchDelta > 0.0) || cfg_.enableRegionDeband;
			const float uEnableRegionTailoring = cfg_.enableRegionTailoring ? 1.0f : 0.0f;
			const float uBokehMatchDelta = static_cast<float>(effBokehMatchDelta);
			const float uEnableRegionDeband = cfg_.enableRegionDeband ? 1.0f : 0.0f;
			const float uHasStepPrior = p.hasStepPrior ? 1.0f : 0.0f;
			pl_tex regionFocusTex = p.regionFocusTex;
			pl_tex regionPriorsTex = p.regionPriorsTex;
			pl_tex edgeMapTex = p.edgeMapTex;
			bool hasRegionFocus = (regionFocusTex != nullptr);
			bool hasRegionPriors = (regionPriorsTex != nullptr);
			bool hasEdgeMapPlane = (edgeMapTex != nullptr);
			bool hasEdgeMapCells = hasRegionPriors;
			if (anyRegionFeature)
			{
				// M1: Lazily allocate cellRegionAuxTex_ ONLY when A4-1 features are active (0 scratch VRAM when default OFF!).
				if (!Detail::EnsureTex(gpu, cellRegionAuxTex_, 2 * cw, ch, fmtRGBA32, true, true, false, false))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine cellRegionAuxTex_ allocation failed", StandInKind::GpuDispatchFailed);
				}
			}
			if (anyRegionFeature || BokehFineRuleActive(cfg_))
			{
				bool anyCpuRefFocus = false;
				if (anyRegionFeature)
				{
					for (int k = 0; k < K; ++k)
						if (refSpecs[static_cast<size_t>(k)].focusConfidence != nullptr && !refSpecs[static_cast<size_t>(k)].focusConfidence->empty())
							anyCpuRefFocus = true;
				}
				if (!hasRegionFocus && ((p.p11FocusConfidence != nullptr && !p.p11FocusConfidence->empty()) || anyCpuRefFocus))
				{
					if (!Detail::EnsureTex(gpu, inRegionFocusTex_, cw, ch, fmtRGBA32, true, false, true, false))
					{
						resetCarryIfActive();
						return failCore("TdV2GpuEngine regionFocus staging alloc failed", StandInKind::GpuDispatchFailed);
					}
					std::vector<float> rfBuf(numCells * 4u, -1.0f);
					for (size_t ci = 0; ci < numCells; ++ci)
					{
						if (p.p11FocusConfidence != nullptr && ci < p.p11FocusConfidence->size())
							rfBuf[ci * 4u + 0u] = static_cast<float>((*p.p11FocusConfidence)[ci]);
						if (anyRegionFeature)
						{
							for (int k = 0; k < K; ++k)
							{
								const auto* fv = refSpecs[static_cast<size_t>(k)].focusConfidence;
								if (fv != nullptr && ci < fv->size())
									rfBuf[ci * 4u + static_cast<size_t>(1 + k)] = static_cast<float>((*fv)[ci]);
							}
						}
					}
					if (!Detail::UploadFloats(gpu, inRegionFocusTex_, rfBuf.data()))
					{
						resetCarryIfActive();
						return failCore("TdV2GpuEngine regionFocus upload failed", StandInKind::GpuDispatchFailed);
					}
					regionFocusTex = inRegionFocusTex_;
					hasRegionFocus = true;
				}
			}
			if (anyRegionFeature)
			{
				const bool hasCpuP12 = (p.p12TextureDensity != nullptr && !p.p12TextureDensity->empty());
				const bool hasCpuEdgeC = (p.edgeMapCells != nullptr && !p.edgeMapCells->empty());
				if (!hasRegionPriors && (hasCpuP12 || hasCpuEdgeC))
				{
					if (!Detail::EnsureTex(gpu, inRegionPriorsTex_, cw, ch, fmtRGBA32, true, false, true, false))
					{
						resetCarryIfActive();
						return failCore("TdV2GpuEngine regionPriors staging alloc failed", StandInKind::GpuDispatchFailed);
					}
					std::vector<float> rpBuf(numCells * 4u, -1.0f);
					for (size_t ci = 0; ci < numCells; ++ci)
					{
						if (hasCpuP12 && ci < p.p12TextureDensity->size())
							rpBuf[ci * 4u + 0u] = static_cast<float>((*p.p12TextureDensity)[ci]);
						if (hasCpuEdgeC && ci < p.edgeMapCells->size())
							rpBuf[ci * 4u + 1u] = static_cast<float>((*p.edgeMapCells)[ci]);
					}
					if (!Detail::UploadFloats(gpu, inRegionPriorsTex_, rpBuf.data()))
					{
						resetCarryIfActive();
						return failCore("TdV2GpuEngine regionPriors upload failed", StandInKind::GpuDispatchFailed);
					}
					regionPriorsTex = inRegionPriorsTex_;
					hasRegionPriors = true;
					hasEdgeMapCells = hasCpuEdgeC;
				}
				if (!hasEdgeMapPlane && p.edgeMapPlane != nullptr && !p.edgeMapPlane->Empty() &&
				    p.edgeMapPlane->w == w && p.edgeMapPlane->h == h)
				{
					if (!Detail::EnsureTex(gpu, inEdgeMapTex_, w, h, fmtR32, true, false, true, false) ||
					    !Detail::UploadPlaneR32F(gpu, inEdgeMapTex_, *p.edgeMapPlane))
					{
						resetCarryIfActive();
						return failCore("TdV2GpuEngine edgeMap upload failed", StandInKind::GpuDispatchFailed);
					}
					edgeMapTex = inEdgeMapTex_;
					hasEdgeMapPlane = true;
				}
				if (standIns != nullptr)
				{
					const bool missingP11 = !hasRegionFocus;
					const bool missingP12 = (p.regionPriorsTex == nullptr && (p.p12TextureDensity == nullptr || p.p12TextureDensity->size() < numCells));
					// H3: Stage 2B uses cell-level edgeMapCells/regionPriorsTex; report RegionMapsDerived honestly when absent.
					const bool missingEdge = (p.regionPriorsTex == nullptr && (p.edgeMapCells == nullptr || p.edgeMapCells->size() < numCells));
					if (missingP11 || ((cfg_.enableRegionTailoring || cfg_.enableRegionDeband) && (missingP12 || missingEdge)))
						standIns->Engage(StandInKind::RegionMapsDerived, "TdV2GpuEngine deriving missing P11/P12/kEdgeMap from clean bands");
				}
			}
			const float uHasRegionFocus = hasRegionFocus ? 1.0f : 0.0f;
			// TD pkg B (C1): focus stand-in feed for cells without P11 (1:1 TdV2ReferenceEngine). Visible whenever a cell can
			// lack P11: no caller focus texture and no CPU P11 vector holding a value >= 0 for every cell.
			const bool focusStandInFeed = cfg_.enableFocusStandInFeed;
			if (focusStandInFeed && standIns != nullptr && p.regionFocusTex == nullptr)
			{
				bool allCellsP11 = (p.p11FocusConfidence != nullptr && p.p11FocusConfidence->size() >= numCells);
				for (size_t ci = 0; allCellsP11 && ci < numCells; ++ci)
				{
					const double cv = (*p.p11FocusConfidence)[ci];
					if (!(cv >= 0.0))
						allCellsP11 = false;
				}
				if (!allCellsP11)
					standIns->Engage(StandInKind::FocusStandInFeed, "TdV2GpuEngine: no P11 focus; own focus ratio feeds the L+M bokeh rule");
			}
			// TD pkg B (C2): matched-focus L+M mode keeps M on out-of-focus current cells.
			const bool matchKeepsMid = (effBokehMatchDelta > 0.0) && BokehMatchKeepsMid(cfg_);
			const float uHasRegionPriors = hasRegionPriors ? 1.0f : 0.0f;
			const float uHasEdgeMapPlane = hasEdgeMapPlane ? 1.0f : 0.0f;
			const float uHasEdgeMapCells = hasEdgeMapCells ? 1.0f : 0.0f;

			// Derived physics & pre-validated coding step prior (resolved upfront in ProcessFrame / ProcessFrameGpu).
			const double effStepDelta = p.a2.effStepDelta;
			const double effPhi = p.a2.effPhi;
			const bool validPhi = std::isfinite(effPhi) && effPhi > 0.0 && effPhi < 1.0;
			const RoundingCellStats& a2Stats = p.a2.stats;
			const BandWhiteNoiseGains gains = ComputeBandWhiteNoiseGains();
			const double gainMD3 = gains.mid + gains.d3;
			const double depthScale = DepthScale(cfg_.sourceBits);
			const double baseQuantVar = (depthScale * depthScale) / 12.0;
			const double stepNoiseVar = a2Stats.valid ? (std::max)(0.0, a2Stats.totalVar) : 0.0;
			const double effNoiseVar = (std::max)(baseQuantVar, stepNoiseVar);
			const double structureFloor = 2.0 * gainMD3 * effNoiseVar;
			const double fSharp = AnalyticalEdgeFocusRatio(0.0);
			const double fDefocus = AnalyticalEdgeFocusRatio(VpUnit::BandFromBase::kSigmaBase);
			const double fShiftDelta = fSharp - fDefocus;
			const double s1SqF = VpUnit::BandFromBase::kSigmaFine * VpUnit::BandFromBase::kSigmaFine;
			const double s2SqF = VpUnit::BandFromBase::kSigmaBase * VpUnit::BandFromBase::kSigmaBase;
			const double wStarSqF = (2.0 * std::log(VpUnit::BandFromBase::kSigmaBase / VpUnit::BandFromBase::kSigmaFine)) / (s2SqF - s1SqF);
			const double hmPeakF = std::exp(-(s1SqF * wStarSqF) / 2.0) - std::exp(-(s2SqF * wStarSqF) / 2.0);

			// Active rect & half-res active rect UBOs (zero recompiles on aspect-ratio/bar changes!).
			const ActiveRect& ar = p.active;
			const int hax0 = (std::max)(0, (std::min)(wHalf, ar.x0 / 2));
			const int hay0 = (std::max)(0, (std::min)(hHalf, ar.y0 / 2));
			const int hax1 = (std::max)(hax0, (std::min)(wHalf, (ar.x1 + 1) / 2));
			const int hay1 = (std::max)(hay0, (std::min)(hHalf, (ar.y1 + 1) / 2));

			const int bxStart = ((ar.x0 + 7) / 8) * 8;
			const int byStart = ((ar.y0 + 7) / 8) * 8;
			const int bxEnd = (ar.x1 / 8) * 8;
			const int byEnd = (ar.y1 / 8) * 8;
			// TD-U3 (H-1): 8x8 DCT STRICT/CELL POCS runs ONLY when a real encoder prediction `codecModelPbTex` is supplied;
			// the warped-peak substitute refs[0].clean is removed and absent P_B falls back visibly to the statistical limit.
			const bool hasExplicitPb = (p.codecModelPbTex != nullptr);
			const bool runDctPocs = p.transformIdentified8x8 && hasExplicitPb && (effStepDelta > 0.0) && (bxStart < bxEnd) && (byStart < byEnd);
			if (p.transformIdentified8x8 && !hasExplicitPb && standIns != nullptr)
				standIns->Engage(StandInKind::CodecModelPbStandIn, "TdV2GpuEngine Field B P_B absent; falling back to statistical limit (no warped-peak substitute)");
			const double maxAllowedStepScale = cfg_.enableAqStepScaling ? kCellStepScaleMax : 1.0;

			const float uK = static_cast<float>(K);
			const float uAx0 = static_cast<float>(ar.x0);
			const float uAy0 = static_cast<float>(ar.y0);
			const float uAx1 = static_cast<float>(ar.x1);
			const float uAy1 = static_cast<float>(ar.y1);
			const float uHAx0 = static_cast<float>(hax0);
			const float uHAy0 = static_cast<float>(hay0);
			const float uHAx1 = static_cast<float>(hax1);
			const float uHAy1 = static_cast<float>(hay1);
			const float uBx0 = static_cast<float>(bxStart);
			const float uBy0 = static_cast<float>(byStart);
			const float uBx1 = static_cast<float>(bxEnd);
			const float uBy1 = static_cast<float>(byEnd);
			const float uXform8x8 = runDctPocs ? 1.0f : 0.0f;
			const float uPixelBoundKappa = static_cast<float>(ClampPixelBoundKappa(cfg_.pixelBoundKappa));
			const float uEnableJointBound = cfg_.enableJointCrossBandBound ? 1.0f : 0.0f;
			// TD-OPT-1: under the FableEnergy estimator the block own-error U is the mean active c whenever the transform is
			// unknown (A2e bypassed; 1:1 with TdV2ReferenceEngine), and the luma moments are strictly 1x1 own-cell.
			const float uUseEmpiricalU = (fableMode ? !p.transformIdentified8x8
			                                        : (cfg_.enableA2eEmpiricalPrior && !p.transformIdentified8x8)) ? 1.0f : 0.0f;
			const float uUseA2ePrior = (cfg_.enableA2eEmpiricalPrior && !p.transformIdentified8x8 && !p.hasStepPrior) ? 1.0f : 0.0f;
			const float uPocsIters = static_cast<float>((std::max)(1, (std::min)(2, cfg_.cellProjIterations)));
			const float uResidualMode = (cfg_.residualMode == ResidualMode::Strict) ? 1.0f : 0.0f;
			const float uPoolRL = static_cast<float>(cfg_.EstimatorPoolRadiusForBand(0));
			const float uPoolRM = static_cast<float>(cfg_.EstimatorPoolRadiusForBand(1));
			const float uPoolRH = static_cast<float>(cfg_.EstimatorPoolRadiusForBand(2));
			const float uEnableEbShrink = cfg_.enableEmpiricalBayesShrinkage ? 1.0f : 0.0f;
			const float uActivityTexFloor = static_cast<float>(2.0 * (gains.mid + gains.fine) * baseQuantVar);
			const float uEstimator = static_cast<float>(static_cast<int>(cfg_.StackedEstimator())); // FableEnergy reads as A3 here
			const float uRefMotionSlot0 = (K > 0) ? static_cast<float>(refSpecs[0].motionSlot) : 0.0f;
			const float uRefMotionSlot1 = (K > 1) ? static_cast<float>(refSpecs[1].motionSlot) : 0.0f;
			const float uRefMotionSlot2 = (K > 2) ? static_cast<float>(refSpecs[2].motionSlot) : 2.0f;
			// TD K: with a role outside 0..3 in the set, each role carries its frame span (role + 16 * span) for the generalised
			// A1 partner (td_ref_span); today's roles stay plain (byte-identical uniforms).
			const bool encodeRoleSpan = AnyNonLegacyRole(refSpecs);
			const float uRefRole0 = (K > 0) ? EncodeRoleUniform(refSpecs[0].refRole, refSpecs[0].frameSpan, encodeRoleSpan) : 0.0f;
			const float uRefRole1 = (K > 1) ? EncodeRoleUniform(refSpecs[1].refRole, refSpecs[1].frameSpan, encodeRoleSpan) : 1.0f;
			const float uRefRole2 = (K > 2) ? EncodeRoleUniform(refSpecs[2].refRole, refSpecs[2].frameSpan, encodeRoleSpan) : 2.0f;
			const float uExactCopy0 = (K > 0 && refSpecs[0].isExactCopy) ? 1.0f : 0.0f;
			const float uExactCopy1 = (K > 1 && refSpecs[1].isExactCopy) ? 1.0f : 0.0f;
			const float uExactCopy2 = (K > 2 && refSpecs[2].isExactCopy) ? 1.0f : 0.0f;
			const float uHasCleanSplit = p.hasCleanSplit ? 1.0f : 0.0f;
			const float uShadowMode = cfg_.ModifiesPixels() ? 0.0f : 1.0f;
			// u_bokeh_mode: 0 Untouched, 1 LowBandCellOnly, 2 LowMidCellOnly (> 0.5 keeps L, > 1.5 keeps M).
			const float uBokehMode = (cfg_.bokehMode == BokehMode::LowMidCellOnly) ? 2.0f
				: ((cfg_.bokehMode == BokehMode::LowBandCellOnly) ? 1.0f : 0.0f);
			const float uEnableHuber = cfg_.enablePerCornerHuber ? 1.0f : 0.0f;
			const float uEnableSubpixelHDebias = cfg_.enableSubpixelHAttenuationDebias ? 1.0f : 0.0f;
			const float uEnableEdgeAwareUpsample = cfg_.enableEdgeAwareWeightUpsample ? 1.0f : 0.0f;
			const float uEnableNbrSoftClamp = cfg_.enableNeighborhoodSoftClamp ? 1.0f : 0.0f;
			const float uPsdLow = static_cast<float>(p.psdShape.bandShareLow);
			const float uPsdMid = static_cast<float>(p.psdShape.bandShareMid);
			const float uPsdFine = static_cast<float>(p.psdShape.bandShareFine);
			const float uFadeKeep = static_cast<float>(p.fadeKeep);
			const float uStepNoiseVar = static_cast<float>(stepNoiseVar);
			const float uStructureFloor = static_cast<float>(structureFloor);
			const float uA2Valid = a2Stats.valid ? 1.0f : 0.0f;
			const float uA2SigmaSent = a2Stats.valid ? static_cast<float>(a2Stats.sigmaSentSq) : 0.0f;
			const float uA2SigmaZero = a2Stats.valid ? static_cast<float>(a2Stats.sigmaZeroSq) : 0.0f;
			const float uA2TotalVar = a2Stats.valid ? static_cast<float>(a2Stats.totalVar) : 0.0f;
			const float uStepDelta = static_cast<float>(effStepDelta);
			const float uDeadZonePhi = validPhi ? static_cast<float>(effPhi) : -1.0f;
			const float uPeakCode = static_cast<float>(PeakCodeForBits(cfg_.sourceBits));

			const std::string staticGeom = Detail::StaticGeomDefines(w, h, cw, ch, p.cellPx);
			const int rFine = VpUnit::BandFromBase::BandRadius(VpUnit::BandFromBase::kSigmaFine);
			const int rLow = VpUnit::BandFromBase::BandRadius(VpUnit::BandFromBase::kSigmaLow);
			const double hsLow = VpUnit::BandFromBase::HalfSigma(VpUnit::BandFromBase::kSigmaLow);
			const int rHLow = VpUnit::BandFromBase::Radius(hsLow, 3.0, true, 0.0);

			int dispatches = 0;
			auto runPass = [&](const char* desc, const std::string& hdr, const char* body,
			                   const pl_shader_desc* descs, int nDescs,
			                   const pl_shader_var* vars, int nVars,
			                   int gx, int gy, int gw = 16, int gh = 16, size_t shmem = 0) -> bool
			{
				if (!VpvGpu::Pass(dispatch, desc, hdr, body, descs, nDescs, vars, nVars, gx, gy, shmem, gw, gh))
					return false;
				++dispatches;
				return true;
			};

			const int fullGx = Detail::GroupsFor(w, 16);
			const int fullGy = Detail::GroupsFor(h, 16);
			const int halfGx = Detail::GroupsFor(wHalf, 16);
			const int halfGy = Detail::GroupsFor(hHalf, 16);
			const int cellGx8 = Detail::GroupsFor(cw, 8);
			const int cellGy8 = Detail::GroupsFor(ch, 8);

			// ---- PASS 1A: Camera-Relative Motion Gate + C^1 Trajectory Silhouette Dilation + C^1 FB Occlusion Gate (Pass 4) ----
			{
				const float uFrameSpan0 = static_cast<float>((K > 0) ? NormalizeFrameSpan(refSpecs[0].frameSpan) : 1);
				const float uFrameSpan1 = static_cast<float>((K > 1) ? NormalizeFrameSpan(refSpecs[1].frameSpan) : 1);
				const float uFrameSpan2 = static_cast<float>((K > 2) ? NormalizeFrameSpan(refSpecs[2].frameSpan) : 1);
				pl_tex fastObjBind = hasFastObjMask ? fastObjMaskTex : dummySampledTex_[0];
				std::string hdr = staticGeom;
				hdr += VpvGpu::DefineInt("TD_CLS_OBJECT", static_cast<int>(RegionMotionClass::Object));
				hdr += VpvGpu::DefineInt("TD_CLS_OVERLAY", static_cast<int>(RegionMotionClass::Overlay));
				hdr += VpvGpu::DefineInt("TD_CLS_DYN_TEX", static_cast<int>(RegionMotionClass::DynamicTexture));
				hdr += VpvGpu::DefineInt("TD_MAX_TRAJ_CELLS", kMaxTrajectoryDilationCells);
				hdr += VpvGpu::Define("TD_STILL_SPEED", kStillObjectSpeedPx);
				hdr += VpvGpu::Define("TD_FAST_CUTOFF", kFastObjectCutoffPx);
				hdr += VpvGpu::Define("TD_FAST_FINE_CUTOFF", kFastFineCutoffPx);
				hdr += VpvGpu::Define("TD_HARD_FB_OCCLUSION_PX", kHardFbOcclusionPx);
				hdr += Shaders::kCoreHelpers;
				hdr += Shaders::kPass1MotionGateHeader;
				pl_shader_desc d[4] = {
					VpvGpu::Sampled("motion_vec", motionVecTex),
					VpvGpu::Sampled("motion_meta", motionMetaTex),
					VpvGpu::Sampled("fast_object_mask", fastObjBind),
					VpvGpu::Storage("motion_gate", sc.motionGate)
				};
				const float uBandSlotMask = static_cast<float>(p.bandSlotMask);
				pl_shader_var v[13] = {
					VpvGpu::Var("u_k", &uK),
					VpvGpu::Var("u_band_slot_mask", &uBandSlotMask),
					VpvGpu::Var("u_ref_motion_slot_0", &uRefMotionSlot0),
					VpvGpu::Var("u_ref_motion_slot_1", &uRefMotionSlot1),
					VpvGpu::Var("u_ref_motion_slot_2", &uRefMotionSlot2),
					VpvGpu::Var("u_frame_span_0", &uFrameSpan0),
					VpvGpu::Var("u_frame_span_1", &uFrameSpan1),
					VpvGpu::Var("u_frame_span_2", &uFrameSpan2),
					VpvGpu::Var("u_motion_meta_has_conf", &uMotionMetaHasConf),
					VpvGpu::Var("u_motion_meta_has_fb", &uMotionMetaHasFb),
					VpvGpu::Var("u_enable_hard_fb_gate", &uEnableHardFbGate),
					VpvGpu::Var("u_enable_traj_dilation", &uEnableTrajDilation),
					VpvGpu::Var("u_has_fast_obj_mask", &uHasFastObjMask)
				};
				if (!runPass("td_v2_p1_motion_gate", hdr, Shaders::kPass1MotionGate, d, 4, v, 13,
				             Detail::GroupsFor(K * cw, 16), Detail::GroupsFor(ch, 16), 16, 16))
				{
					resetCarryIfActive();
					return failCore("td_v2_p1_motion_gate dispatch failed", StandInKind::GpuDispatchFailed);
				}
				// Pass 3A: Export lifetime-safe persistent luma motion gate for Chroma reuse (avoids redundant c1_motion_gate!).
				if ((cfg_.ChromaReusesLumaWeights() && cfg_.enableLeanChromaLumaReuse) || p.outLumaMotionGateTex != nullptr)
				{
					pl_tex dstMg = p.outLumaMotionGateTex;
					if (!dstMg && Detail::EnsureTex(gpu, outLumaMotionGateTex_, 3 * cw, ch, fmtRGBA32, true, true, false, false))
						dstMg = outLumaMotionGateTex_;
					if (dstMg != nullptr && dstMg->params.w == 3 * cw && dstMg->params.h == ch)
					{
						pl_shader_desc dmg[2] = {
							VpvGpu::Sampled("src_weights", sc.motionGate),
							VpvGpu::Storage("dst_weights", dstMg)
						};
						if (!runPass("td_v2_p1_copy_motion_gate", staticGeom, Shaders::kPass2CopyCellWeights, dmg, 2, nullptr, 0,
						             Detail::GroupsFor(3 * cw, 8), Detail::GroupsFor(ch, 8), 8, 8))
						{
							resetCarryIfActive();
							return failCore("td_v2_p1_copy_motion_gate dispatch failed", StandInKind::GpuDispatchFailed);
						}
					}
				}
			}

			// ---- PASS 1C Helper: Reference (LDS single-loop H+V) OR RealTime (half-res L/D3 + 1-pass LDS M/H, optional SC-06 RG16) ----
			if (standIns != nullptr)
				standIns->Engage(StandInKind::BandMemoW2);

			const bool checkerboardStats = cfg_.enableCheckerboardCellStats;
			const bool bilinearWarp = (cfg_.preset == Preset::RealTime) && cfg_.enableBilinearHardwareWarp;
			std::string norm16Defines;
			if (useNorm16Bands)
			{
				norm16Defines += VpvGpu::DefineInt("TD_BAND_NORM16", 1);
				norm16Defines += VpvGpu::Define("TD_NORM16_PEAK", PeakCodeForBits(cfg_.sourceBits));
			}
			const std::string phaseADefine = phaseAEarlyOut ? VpvGpu::DefineInt("TD_PHASE_A_EARLY_OUT", 1) : std::string();

			const std::string refBandHdrH = compactBands ? std::string() : (staticGeom + Shaders::BuildBandTapsHeader() + Shaders::kCoreHelpers + Shaders::kPass1BandHHeader);
			const std::string refBandHdrHTrack = compactBands ? std::string() : (VpvGpu::DefineInt("TD_RING_TRACK_NONFINITE", 1) + refBandHdrH);
			const std::string refBandHdrV = compactBands ? std::string() : (staticGeom + Shaders::BuildBandTapsHeader() + Shaders::kPass1BandVHeader);
			const std::string rtCurFineHdr = compactBands ? (staticGeom + norm16Defines + phaseADefine + Shaders::BuildFineTapHeader() + Shaders::kCoreHelpers + Shaders::kPass1FullMHHeader) : std::string();
			const std::string rtCurFineHdrTrack = compactBands ? (VpvGpu::DefineInt("TD_RING_TRACK_NONFINITE", 1) + rtCurFineHdr) : std::string();
			const std::string rtHalf2DHdr = compactBands ? (staticGeom + norm16Defines + phaseADefine + Shaders::BuildHalfBandTapsHeader() + Shaders::kCoreHelpers + Shaders::kPass1Half2DHeader) : std::string();

			const size_t shmemBandH = static_cast<size_t>(16 * (16 + 2 * rLow)) * sizeof(float);
			const size_t shmemBandV = static_cast<size_t>((16 + 2 * rLow) * 16) * 4u * sizeof(float);
			const size_t fineTileDim = static_cast<size_t>(16 + 2 * rFine);
			const size_t shmemCurFineDown = (fineTileDim * (fineTileDim + 1u) + fineTileDim * 17u) * sizeof(float);
			const size_t halfTileDim = static_cast<size_t>(16 + 2 * rHLow);
			const size_t shmemHalf2D = (halfTileDim * (halfTileDim + 1u) + halfTileDim * 17u * 2u) * sizeof(float);

			auto runHalf2D = [&](pl_tex halfAreaIn, pl_tex dstRtLD3) -> bool
			{
				pl_shader_var halfRectV[4] = {
					VpvGpu::Var("u_hax0", &uHAx0),
					VpvGpu::Var("u_hay0", &uHAy0),
					VpvGpu::Var("u_hax1", &uHAx1),
					VpvGpu::Var("u_hay1", &uHAy1)
				};
				pl_shader_desc dh2d[2] = {
					VpvGpu::Sampled("half_area_in", halfAreaIn),
					VpvGpu::Storage("bands_ld3_out", dstRtLD3)
				};
				return runPass("td_v2_p1_half_2d", rtHalf2DHdr, Shaders::kPass1Half2D, dh2d, 2, halfRectV, 4, halfGx, halfGy, 16, 16, shmemHalf2D);
			};

			auto runBandDecomp = [&](pl_tex srcTex, pl_tex dstRefFull, pl_tex dstRtMH, pl_tex dstRtLD3, int ringSlot = -1) -> bool
			{
				// Always bind a distinct pl_tex to cur_fallback when srcTex == p.curCleanTex so libplacebo sh_desc
				// never deduplicates src_tex & cur_fallback into one descriptor!
				const bool sameSrcCur = (srcTex == p.curCleanTex);
				float uSameSrcCur = sameSrcCur ? 1.0f : 0.0f;
				pl_tex curFallbackBind = sameSrcCur ? sc.cellFocus : p.curCleanTex;
				const bool trackRing = (ringSlot >= 0 && ringSlot < 3 && bandRingFiniteTex_ != nullptr);
				float uRingSlotF = static_cast<float>(trackRing ? ringSlot : 0);
				if (trackRing)
				{
					float zeroSlot = 0.0f;
					pl_tex_transfer_params tp{};
					tp.tex = bandRingFiniteTex_;
					tp.rc.x0 = ringSlot;
					tp.rc.x1 = ringSlot + 1;
					tp.rc.y0 = 0;
					tp.rc.y1 = 1;
					tp.rc.z0 = 0;
					tp.rc.z1 = 1;
					tp.ptr = &zeroSlot;
					pl_tex_upload(gpu, &tp);
				}
				if (!compactBands)
				{
					pl_shader_var rectV[6] = {
						VpvGpu::Var("u_ax0", &uAx0),
						VpvGpu::Var("u_ay0", &uAy0),
						VpvGpu::Var("u_ax1", &uAx1),
						VpvGpu::Var("u_ay1", &uAy1),
						VpvGpu::Var("u_same_src_cur", &uSameSrcCur),
						VpvGpu::Var("u_ring_slot", &uRingSlotF)
					};
					pl_shader_desc dh[4] = {
						VpvGpu::Sampled("src_tex", srcTex),
						VpvGpu::Sampled("cur_fallback", curFallbackBind),
						VpvGpu::Storage("band_tmp_h", sc.bandTmpH),
						VpvGpu::Storage("ring_nonfinite_out", bandRingFiniteTex_)
					};
					if (!runPass(trackRing ? "td_v2_p1_band_h_track" : "td_v2_p1_band_h",
					             trackRing ? refBandHdrHTrack : refBandHdrH, Shaders::kPass1BandH,
					             dh, trackRing ? 4 : 3, rectV, trackRing ? 6 : 5, fullGx, fullGy, 16, 16, shmemBandH))
						return false;
					pl_shader_desc dv[2] = {
						VpvGpu::Sampled("band_tmp_h", sc.bandTmpH),
						VpvGpu::Storage("bands_out", dstRefFull)
					};
					return runPass("td_v2_p1_band_v", refBandHdrV, Shaders::kPass1BandV, dv, 2, rectV, 4, fullGx, fullGy, 16, 16, shmemBandV);
				}

				// Luma Fusion 2 (TD-GPU-OPT-2): 1-pass full-res G_fine + 2x2 area downsample -> 1-pass 2D half-res (L, D3).
				// Stores (gFine, H) in FP32 RG32F dstRtMH; M = gFine - L computed in 1 ALU op at read time (eliminates p1_full_mh!).
				pl_shader_var rectAllV[10] = {
					VpvGpu::Var("u_ax0", &uAx0),
					VpvGpu::Var("u_ay0", &uAy0),
					VpvGpu::Var("u_ax1", &uAx1),
					VpvGpu::Var("u_ay1", &uAy1),
					VpvGpu::Var("u_hax0", &uHAx0),
					VpvGpu::Var("u_hay0", &uHAy0),
					VpvGpu::Var("u_hax1", &uHAx1),
					VpvGpu::Var("u_hay1", &uHAy1),
					VpvGpu::Var("u_same_src_cur", &uSameSrcCur),
					VpvGpu::Var("u_ring_slot", &uRingSlotF)
				};
				pl_shader_desc dcf[5] = {
					VpvGpu::Sampled("src_tex", srcTex),
					VpvGpu::Sampled("cur_fallback", curFallbackBind),
					VpvGpu::Storage("bands_mh_out", dstRtMH),
					VpvGpu::Storage("half_area_out", sc.bandHalfTmp),
					VpvGpu::Storage("ring_nonfinite_out", bandRingFiniteTex_)
				};
				if (!runPass(trackRing ? "td_v2_p1_cur_fine_down_track" : "td_v2_p1_cur_fine_down",
				             trackRing ? rtCurFineHdrTrack : rtCurFineHdr, Shaders::kPass1CurFineDown,
				             dcf, trackRing ? 5 : 4, rectAllV, trackRing ? 10 : 9, fullGx, fullGy, 16, 16, shmemCurFineDown))
					return false;
				return runHalf2D(sc.bandHalfTmp, dstRtLD3);
			};

			// B2 + Speedup #3 + Pass 4: TRUE pre-warp 3-frame decoded-frame band ring cache with GPU-resident non-finite flag.
			const bool bandRingActive = cfg_.enableBandRingCache &&
				(p.curCleanTex != inRecYTex_ && p.curCleanTex != inCleanYTex_ && p.curCleanTex != inRefCleanTex_);
			if (bandRingActive)
			{
				Detail::EnsureTex(gpu, bandRingFiniteTex_, 3, 1, fmtR32, true, true, true, false);
				for (BandRingSlot& s : bandRing_)
				{
					if (s.valid && (s.w != w || s.h != h || s.compact != compactBands || s.norm16 != useNorm16Bands ||
					                s.active.x0 != ar.x0 || s.active.y0 != ar.y0 || s.active.x1 != ar.x1 || s.active.y1 != ar.y1))
					{
						s.valid = false;
						s.srcTex = nullptr;
						s.seq = 0;
					}
				}
			}
			int boundRingSlotForCur = -1;
			int boundRingSlotForRef[kMaxGpuRefs] = { -1, -1, -1 };
			auto ringSlotAlreadyBound = [&](int slotIdx) -> bool
			{
				if (slotIdx < 0) return true;
				if (boundRingSlotForCur == slotIdx) return true;
				for (int j = 0; j < kMaxGpuRefs; ++j)
					if (boundRingSlotForRef[j] == slotIdx) return true;
				return false;
			};
			auto findBandRingSlot = [&](pl_tex srcTex, uint64_t seqKey) -> int
			{
				if (!bandRingActive || srcTex == nullptr || seqKey == kInvalidBandRingSeq)
					return -1;
				for (int i = 0; i < 3; ++i)
				{
					if (bandRing_[i].valid && bandRing_[i].srcTex == srcTex && bandRing_[i].seq == seqKey)
					{
						bandRing_[i].lruTick = ++bandRingTick_;
						return i;
					}
				}
				return -1;
			};
			auto allocBandRingSlot = [&](pl_tex srcTex, uint64_t seqKey) -> int
			{
				if (!bandRingActive || srcTex == nullptr || seqKey == kInvalidBandRingSeq)
					return -1;
				int pick = -1;
				uint64_t bestTick = UINT64_MAX;
				for (int i = 0; i < 3; ++i)
				{
					if (ringSlotAlreadyBound(i)) continue;
					if (!bandRing_[i].valid) { pick = i; break; }
					if (bandRing_[i].lruTick < bestTick) { bestTick = bandRing_[i].lruTick; pick = i; }
				}
				if (pick < 0)
					return -1;
				BandRingSlot& slot = bandRing_[pick];
				bool okAlloc = false;
				if (compactBands)
				{
					okAlloc = Detail::EnsureTex(gpu, slot.mhTex, w, h, fmtBandRG, true, true, false, false) &&
					          Detail::EnsureTex(gpu, slot.ld3Tex, wHalf, hHalf, fmtBandRG, true, true, false, false);
				}
				else
				{
					okAlloc = Detail::EnsureTex(gpu, slot.fullTex, w, h, fmtRGBA32, true, true, false, false);
				}
				if (!okAlloc)
				{
					slot.valid = false;
					slot.srcTex = nullptr;
					slot.seq = 0;
					return -1;
				}
				slot.valid = false; // Marked valid only after runBandDecomp succeeds!
				slot.srcTex = srcTex;
				slot.seq = seqKey;
				slot.w = w;
				slot.h = h;
				slot.active = ar;
				slot.compact = compactBands;
				slot.norm16 = useNorm16Bands;
				slot.lruTick = ++bandRingTick_;
				return pick;
			};

			// Preserve arena-owned curBandsMH handle BEFORE bandRing_ aliasing so Pass 4 smooth-guard scratch
			// NEVER overwrites a persistent bandRing_[slot].mhTex!
			pl_tex arenaCurBandsMH = sc.curBandsMH;

			// Decompose current frame grain-free clean into curBands.
			// SOTA #10 (kBandMemo): when caller supplies a valid precomputed low band L = G(kSigmaBase),
			// skip the current-frame coarse low-band H+V blur passes in ONE single fused shader pass!
			if (p.curLowBandTex != nullptr)
			{
				const bool memoIsHalf = (p.curLowBandTex->params.w == wHalf && p.curLowBandTex->params.h == hHalf &&
				                         (wHalf != w || hHalf != h));
				// OPUS-L1: In Preset::Reference with full-res curLowBandTex, compute exact full-res G(sqrt(6.0^2 - 2.5^2)) D3
				// directly in LDS (16.2 KB) instead of 2x2 box downsampling!
				const bool memoFullD3 = (!compactBands && !memoIsHalf);
				const double sigmaDiff = std::sqrt(
					VpUnit::BandFromBase::kSigmaLow * VpUnit::BandFromBase::kSigmaLow -
					VpUnit::BandFromBase::kSigmaBase * VpUnit::BandFromBase::kSigmaBase);
				size_t shmemMemo = 0;
				if (memoFullD3)
				{
					const int rFDiff = VpUnit::BandFromBase::BandRadius(sigmaDiff);
					const size_t fDiffDim = static_cast<size_t>(16 + 2 * rFDiff);
					shmemMemo = (fineTileDim * fineTileDim + fineTileDim * 16u +
					             fDiffDim * fDiffDim + fDiffDim * 16u) * sizeof(float);
				}
				else
				{
					const int rHDiff = VpUnit::BandFromBase::BandRadius(0.5 * sigmaDiff);
					const size_t hDiffDim = static_cast<size_t>(10 + 2 * rHDiff);
					shmemMemo = (fineTileDim * fineTileDim + fineTileDim * 16u +
					             hDiffDim * hDiffDim + hDiffDim * 10u + 100u) * sizeof(float);
				}

				std::string memoHdr = staticGeom + norm16Defines;
				memoHdr += VpvGpu::DefineInt("TD_MEMO_COMPACT", compactBands ? 1 : 0);
				memoHdr += VpvGpu::DefineInt("TD_MEMO_IS_HALF", memoIsHalf ? 1 : 0);
				memoHdr += VpvGpu::DefineInt("TD_MEMO_FULL_D3", memoFullD3 ? 1 : 0);
				memoHdr += Shaders::BuildFineTapHeader();
				memoHdr += memoFullD3 ? Shaders::BuildFullDiffTapHeader() : Shaders::BuildHalfDiffTapHeader();
				memoHdr += Shaders::kCoreHelpers;
				memoHdr += Shaders::kHalfBandSamplerHelper;
				memoHdr += Shaders::kPass1BandFromMemoHeader;

				pl_shader_var rectAllV[8] = {
					VpvGpu::Var("u_ax0", &uAx0),
					VpvGpu::Var("u_ay0", &uAy0),
					VpvGpu::Var("u_ax1", &uAx1),
					VpvGpu::Var("u_ay1", &uAy1),
					VpvGpu::Var("u_hax0", &uHAx0),
					VpvGpu::Var("u_hay0", &uHAy0),
					VpvGpu::Var("u_hax1", &uHAx1),
					VpvGpu::Var("u_hay1", &uHAy1)
				};
				bool memoOk = false;
				if (!compactBands)
				{
					pl_shader_desc dm[3] = {
						VpvGpu::Sampled("src_tex", p.curCleanTex),
						VpvGpu::Sampled("cur_low_band", p.curLowBandTex),
						VpvGpu::Storage("bands_out", sc.curBands)
					};
					memoOk = runPass("td_v2_p1_band_from_memo", memoHdr, Shaders::kPass1BandFromMemo,
					                 dm, 3, rectAllV, 8, fullGx, fullGy, 16, 16, shmemMemo);
				}
				else
				{
					pl_shader_desc dm[4] = {
						VpvGpu::Sampled("src_tex", p.curCleanTex),
						VpvGpu::Sampled("cur_low_band", p.curLowBandTex),
						VpvGpu::Storage("bands_mh_out", sc.curBandsMH),
						VpvGpu::Storage("bands_ld3_out", sc.curBandsLD3)
					};
					memoOk = runPass("td_v2_p1_band_from_memo", memoHdr, Shaders::kPass1BandFromMemo,
					                 dm, 4, rectAllV, 8, fullGx, fullGy, 16, 16, shmemMemo);
				}
				if (!memoOk)
				{
					resetCarryIfActive();
					return failCore("td_v2_p1_band_from_memo current clean dispatch failed", StandInKind::GpuDispatchFailed);
				}
				oc.usedExternalBandMemo = true;
			}
			else
			{
				const int curRingHit = findBandRingSlot(p.curCleanTex, p.seq);
				if (curRingHit >= 0)
				{
					boundRingSlotForCur = curRingHit;
					if (compactBands) { sc.curBandsMH = bandRing_[curRingHit].mhTex; sc.curBandsLD3 = bandRing_[curRingHit].ld3Tex; }
					else              { sc.curBands = bandRing_[curRingHit].fullTex; }
					++oc.bandRingHits;
				}
				else
				{
					const int curRingNew = allocBandRingSlot(p.curCleanTex, p.seq);
					if (curRingNew >= 0)
					{
						++oc.bandRingMisses;
						pl_tex dstFull = compactBands ? sc.curBands : bandRing_[curRingNew].fullTex;
						pl_tex dstMH = compactBands ? bandRing_[curRingNew].mhTex : sc.curBandsMH;
						pl_tex dstLD3 = compactBands ? bandRing_[curRingNew].ld3Tex : sc.curBandsLD3;
						if (!runBandDecomp(p.curCleanTex, dstFull, dstMH, dstLD3, curRingNew))
						{
							resetCarryIfActive();
							return failCore("td_v2_p1_band current clean dispatch failed", StandInKind::GpuDispatchFailed);
						}
						bandRing_[curRingNew].valid = true;
						boundRingSlotForCur = curRingNew;
						if (compactBands) { sc.curBandsMH = dstMH; sc.curBandsLD3 = dstLD3; }
						else              { sc.curBands = dstFull; }
					}
					else if (!runBandDecomp(p.curCleanTex, sc.curBands, sc.curBandsMH, sc.curBandsLD3))
					{
						resetCarryIfActive();
						return failCore("td_v2_p1_band current clean dispatch failed", StandInKind::GpuDispatchFailed);
					}
				}
			}

			// ---- PASS 1B + 1C: Reverse-Order Warp (k = K-1 .. 0) + Band Decomp ----
			// Hardware-profiled RTX 3050 Ti optimal: separate p1_warp (zero halo duplication) + 2-pass p1_cur_fine_down/p1_half_2d,
			// OR when enableBandRingCache is active (B2 + Speedup #3): TRUE pre-warp 3-frame band ring (1 band split per unique frame!).
			const std::string warpHdr = staticGeom + phaseADefine +
				(bilinearWarp ? VpvGpu::DefineInt("TD_BILINEAR_WARP", 1) : std::string()) +
				VpvGpu::DefineInt("TD_CLS_CAMERA", static_cast<int>(RegionMotionClass::Camera)) +
				Shaders::kCoreHelpers + Shaders::kPass1WarpHeader;
			const std::string warpBandHdr = bandRingActive
				? (staticGeom + norm16Defines + phaseADefine +
				   (bilinearWarp ? VpvGpu::DefineInt("TD_BILINEAR_WARP", 1) : std::string()) +
				   VpvGpu::DefineInt("TD_COMPACT_BANDS", compactBands ? 1 : 0) +
				   VpvGpu::DefineInt("TD_CLS_CAMERA", static_cast<int>(RegionMotionClass::Camera)) +
				   Shaders::kCoreHelpers)
				: std::string();
			const size_t shmemWarp = (24u * 24u * 2u + 30u) * sizeof(float);
			int curFlagsSlot = 0;

			for (int k = K - 1; k >= 0; --k)
			{
				const ActiveRefSpec& rSpec = refSpecs[static_cast<size_t>(k)];
				pl_tex refSrcTex = rSpec.gpuCleanTex;
				if (refSrcTex == nullptr)
				{
					if (!Detail::EnsureTex(gpu, inRefCleanTex_, w, h, fmtR32, true, false, true, false) ||
					    !Detail::UploadPlaneR32F(gpu, inRefCleanTex_, *rSpec.cpuClean))
					{
						resetCarryIfActive();
						return failCore("TdV2GpuEngine ref clean upload failed", StandInKind::GpuDispatchFailed);
					}
					refSrcTex = inRefCleanTex_;
				}

				const bool isFirst = (k == K - 1);
				const int dstFlagsSlot = isFirst ? 0 : (1 - curFlagsSlot);
				const int srcFlagsSlot = isFirst ? 1 : curFlagsSlot; // Always distinct from dstFlagsSlot (zero SRV/UAV alias!)
				const bool sameRefCur = (refSrcTex == p.curCleanTex);
				const float uRefIdx = static_cast<float>(k);
				const float uMotionSlot = static_cast<float>(rSpec.motionSlot);
				const float uFlagsClear = isFirst ? 1.0f : 0.0f;
				const float uSameRefCur = sameRefCur ? 1.0f : 0.0f;
				const float uUseH = rSpec.cameraHomography.valid ? 1.0f : 0.0f;
				const float uH[9] = {
					static_cast<float>(rSpec.cameraHomography.h[0]),
					static_cast<float>(rSpec.cameraHomography.h[1]),
					static_cast<float>(rSpec.cameraHomography.h[2]),
					static_cast<float>(rSpec.cameraHomography.h[3]),
					static_cast<float>(rSpec.cameraHomography.h[4]),
					static_cast<float>(rSpec.cameraHomography.h[5]),
					static_cast<float>(rSpec.cameraHomography.h[6]),
					static_cast<float>(rSpec.cameraHomography.h[7]),
					static_cast<float>(rSpec.cameraHomography.h[8])
				};

				// B2 + BLOCKER-1 + Speedup #3: Pre-warp 3-frame decoded-frame band ring cache (skipped when cleanSeq == kInvalidBandRingSeq!).
				if (bandRingActive && !rSpec.useGpuCarry && rSpec.cleanSeq != kInvalidBandRingSeq &&
				    refSrcTex != nullptr && refSrcTex != inRefCleanTex_)
				{
					int rSlot = findBandRingSlot(refSrcTex, rSpec.cleanSeq);
					if (rSlot >= 0)
					{
						++oc.bandRingHits;
					}
					else
					{
						rSlot = allocBandRingSlot(refSrcTex, rSpec.cleanSeq);
						if (rSlot >= 0)
						{
							BandRingSlot& slot = bandRing_[rSlot];
							++oc.bandRingMisses;
							pl_tex dstFull = compactBands ? sc.refBands[k] : slot.fullTex;
							pl_tex dstMH = compactBands ? slot.mhTex : sc.refBandsMH[k];
							pl_tex dstLD3 = compactBands ? slot.ld3Tex : sc.refBandsLD3[k];
							if (!runBandDecomp(refSrcTex, dstFull, dstMH, dstLD3, rSlot))
							{
								resetCarryIfActive();
								return failCore("td_v2_p1_band ring ref dispatch failed", StandInKind::GpuDispatchFailed);
							}
							slot.valid = true;
						}
					}
					if (rSlot >= 0)
					{
						boundRingSlotForRef[k] = rSlot;
						const float uRingSlotWarp = static_cast<float>(rSlot);
						const float uRingCheckNonFinite = (bandRingFiniteTex_ != nullptr) ? 1.0f : 0.0f;
						pl_tex ringNfBind = (bandRingFiniteTex_ != nullptr) ? bandRingFiniteTex_ : dummySampledTex_[0];
						pl_shader_var wbv[20] = {
							VpvGpu::Var("u_ax0", &uAx0), VpvGpu::Var("u_ay0", &uAy0),
							VpvGpu::Var("u_ax1", &uAx1), VpvGpu::Var("u_ay1", &uAy1),
							VpvGpu::Var("u_ref_idx", &uRefIdx),
							VpvGpu::Var("u_motion_slot", &uMotionSlot),
							VpvGpu::Var("u_flags_clear", &uFlagsClear),
							VpvGpu::Var("u_use_homography", &uUseH),
							VpvGpu::Var("u_enable_smooth_warp", &uEnableSmoothWarp),
							VpvGpu::Var("u_ring_slot", &uRingSlotWarp),
							VpvGpu::Var("u_ring_check_nonfinite", &uRingCheckNonFinite),
							VpvGpu::Var("u_h0", &uH[0]), VpvGpu::Var("u_h1", &uH[1]), VpvGpu::Var("u_h2", &uH[2]),
							VpvGpu::Var("u_h3", &uH[3]), VpvGpu::Var("u_h4", &uH[4]), VpvGpu::Var("u_h5", &uH[5]),
							VpvGpu::Var("u_h6", &uH[6]), VpvGpu::Var("u_h7", &uH[7]), VpvGpu::Var("u_h8", &uH[8])
						};
						pl_shader_desc dwb[8] = {
							VpvGpu::Sampled(compactBands ? "src_bands_mh" : "src_bands_full",
							                compactBands ? bandRing_[rSlot].mhTex : bandRing_[rSlot].fullTex),
							VpvGpu::Sampled("ref_clean", refSrcTex),
							VpvGpu::Sampled("ring_nonfinite", ringNfBind),
							VpvGpu::Sampled("motion_vec", motionVecTex),
							VpvGpu::Sampled("motion_meta", motionMetaTex),
							VpvGpu::Sampled("ref_flags_in", sc.refFlags[srcFlagsSlot]),
							VpvGpu::Storage(compactBands ? "dst_bands_mh" : "dst_bands_full",
							                compactBands ? sc.refBandsMH[k] : sc.refBands[k]),
							VpvGpu::Storage("ref_flags_out", sc.refFlags[dstFlagsSlot])
						};
						if (!runPass("td_v2_p1_warp_bands", warpBandHdr, Shaders::kPass1WarpBands,
						             dwb, 8, wbv, 20, fullGx, fullGy, 16, 16))
						{
							resetCarryIfActive();
							return failCore("td_v2_p1_warp_bands dispatch failed", StandInKind::GpuDispatchFailed);
						}
						if (compactBands)
						{
							pl_shader_var whv[16] = {
								VpvGpu::Var("u_hax0", &uHAx0), VpvGpu::Var("u_hay0", &uHAy0),
								VpvGpu::Var("u_hax1", &uHAx1), VpvGpu::Var("u_hay1", &uHAy1),
								VpvGpu::Var("u_motion_slot", &uMotionSlot),
								VpvGpu::Var("u_use_homography", &uUseH),
								VpvGpu::Var("u_enable_smooth_warp", &uEnableSmoothWarp),
								VpvGpu::Var("u_h0", &uH[0]), VpvGpu::Var("u_h1", &uH[1]), VpvGpu::Var("u_h2", &uH[2]),
								VpvGpu::Var("u_h3", &uH[3]), VpvGpu::Var("u_h4", &uH[4]), VpvGpu::Var("u_h5", &uH[5]),
								VpvGpu::Var("u_h6", &uH[6]), VpvGpu::Var("u_h7", &uH[7]), VpvGpu::Var("u_h8", &uH[8])
							};
							pl_shader_desc dwh[4] = {
								VpvGpu::Sampled("src_bands_ld3", bandRing_[rSlot].ld3Tex),
								VpvGpu::Sampled("motion_vec", motionVecTex),
								VpvGpu::Sampled("motion_meta", motionMetaTex),
								VpvGpu::Storage("dst_bands_ld3", sc.refBandsLD3[k])
							};
							if (!runPass("td_v2_p1_warp_half_ld3", warpBandHdr, Shaders::kPass1WarpHalfLD3,
							             dwh, 4, whv, 16, halfGx, halfGy, 16, 16))
							{
								resetCarryIfActive();
								return failCore("td_v2_p1_warp_half_ld3 dispatch failed", StandInKind::GpuDispatchFailed);
							}
						}
						curFlagsSlot = dstFlagsSlot;
						continue;
					}
				}

				pl_shader_desc dw[7] = {
					VpvGpu::Sampled("ref_clean", refSrcTex),
					VpvGpu::Sampled("cur_clean", sameRefCur ? sc.cellFocus : p.curCleanTex),
					VpvGpu::Sampled("motion_vec", motionVecTex),
					VpvGpu::Sampled("motion_meta", motionMetaTex),
					VpvGpu::Sampled("ref_flags_in", sc.refFlags[srcFlagsSlot]),
					VpvGpu::Storage("warped_val", sc.warpedVal),
					VpvGpu::Storage("ref_flags_out", sc.refFlags[dstFlagsSlot])
				};
				pl_shader_var wv[19] = {
					VpvGpu::Var("u_ax0", &uAx0),
					VpvGpu::Var("u_ay0", &uAy0),
					VpvGpu::Var("u_ax1", &uAx1),
					VpvGpu::Var("u_ay1", &uAy1),
					VpvGpu::Var("u_ref_idx", &uRefIdx),
					VpvGpu::Var("u_motion_slot", &uMotionSlot),
					VpvGpu::Var("u_flags_clear", &uFlagsClear),
					VpvGpu::Var("u_same_ref_cur", &uSameRefCur),
					VpvGpu::Var("u_use_homography", &uUseH),
					VpvGpu::Var("u_enable_smooth_warp", &uEnableSmoothWarp),
					VpvGpu::Var("u_h0", &uH[0]), VpvGpu::Var("u_h1", &uH[1]), VpvGpu::Var("u_h2", &uH[2]),
					VpvGpu::Var("u_h3", &uH[3]), VpvGpu::Var("u_h4", &uH[4]), VpvGpu::Var("u_h5", &uH[5]),
					VpvGpu::Var("u_h6", &uH[6]), VpvGpu::Var("u_h7", &uH[7]), VpvGpu::Var("u_h8", &uH[8])
				};
				if (!runPass("td_v2_p1_warp", warpHdr, Shaders::kPass1WarpAndGate, dw, 7, wv, 19, fullGx, fullGy, 16, 16, shmemWarp))
				{
					resetCarryIfActive();
					return failCore("td_v2_p1_warp dispatch failed", StandInKind::GpuDispatchFailed);
				}
				curFlagsSlot = dstFlagsSlot;

				if (!runBandDecomp(sc.warpedVal, sc.refBands[k], sc.refBandsMH[k], sc.refBandsLD3[k]))
				{
					resetCarryIfActive();
					return failCore("td_v2_p1_band ref dispatch failed", StandInKind::GpuDispatchFailed);
				}
			}
			pl_tex finalRefFlagsTex = sc.refFlags[curFlagsSlot];

			// ---- PASS 1-ANC & PASS 1-DRIFT (UPG-BLKR-3 / H-4 / PROD-GPU-BUG-2): GPU Anchored Carry Held-Out & Real kDrift ----
			bool hasCellDriftTex = false;
			int anchorDriftMode = 0;
			if (p.anchoredCarryRefIdx >= 0 || p.isConfirmedPeak)
			{
				const bool r32Blittable = ((fmtR32->caps & PL_FMT_CAP_BLITTABLE) != 0);
				const bool needClearBar0 = (anchorBarredTex_[0] == nullptr || anchorBarredTex_[0]->params.w != cw || anchorBarredTex_[0]->params.h != ch);
				const bool needClearBar1 = (anchorBarredTex_[1] == nullptr || anchorBarredTex_[1]->params.w != cw || anchorBarredTex_[1]->params.h != ch);
				const bool barReady =
					Detail::EnsureTex(gpu, anchorBarredTex_[0], cw, ch, fmtR32, true, true, true, false, r32Blittable) &&
					Detail::EnsureTex(gpu, anchorBarredTex_[1], cw, ch, fmtR32, true, true, true, false, r32Blittable) &&
					Detail::EnsureTex(gpu, cellDriftTex_, cw, ch, fmtRG32, true, true, false, false);
				if (!barReady)
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine anchorBarred/cellDrift alloc failed", StandInKind::GpuDispatchFailed);
				}
				if (needClearBar0)
					Detail::ClearTexZeroR32(gpu, anchorBarredTex_[0], cw, ch);
				if (needClearBar1)
					Detail::ClearTexZeroR32(gpu, anchorBarredTex_[1], cw, ch);
				// PROD-GPU-BUG-2: Always reset anchorBarredTex_[ancBarSlot_] to 0.0 on seed/re-anchor peaks without
				// active anchoredCarryRefIdx (matches CPU TdV2ReferenceEngine.h:3110-3111 even when hasAnchorComposedMotion == false).
				if (p.isConfirmedPeak && p.anchoredCarryRefIdx < 0)
					Detail::ClearTexZeroR32(gpu, anchorBarredTex_[ancBarSlot_], cw, ch);

				// Speedup #5: Prepare kDrift mode first so anchored-carry frames fuse Held-Out + Drift into ONE single dispatch!
				int driftMode = 0;
				if (p.isConfirmedPeak && p.hasAnchorComposedMotion && p.anchorComposedMotion != nullptr &&
				    p.anchorComposedMotion->IsWellFormed(cw, ch))
				{
					if (Detail::EnsureTex(gpu, inAnchorCompMvTex_, cw, ch, fmtRGBA32, true, false, true, false))
					{
						std::vector<float> cmv(numCells * 4u, 0.0f);
						for (size_t i = 0; i < numCells; ++i)
						{
							cmv[i * 4u + 0u] = static_cast<float>(p.anchorComposedMotion->vx[i]);
							cmv[i * 4u + 1u] = static_cast<float>(p.anchorComposedMotion->vy[i]);
							cmv[i * 4u + 2u] = p.anchorComposedMotion->valid[i] ? 1.0f : 0.0f;
						}
						if (Detail::UploadFloats(gpu, inAnchorCompMvTex_, cmv.data()))
						{
							if (p.hasDirectPeakToPeakMotion && p.directPeakToPeakMotion != nullptr &&
							    p.directPeakToPeakMotion->IsWellFormed(cw, ch) &&
							    Detail::EnsureTex(gpu, inDirectP2pMvTex_, cw, ch, fmtRGBA32, true, false, true, false))
							{
								std::vector<float> dmv(numCells * 4u, 0.0f);
								for (size_t i = 0; i < numCells; ++i)
								{
									dmv[i * 4u + 0u] = static_cast<float>(p.directPeakToPeakMotion->vx[i]);
									dmv[i * 4u + 1u] = static_cast<float>(p.directPeakToPeakMotion->vy[i]);
									dmv[i * 4u + 2u] = p.directPeakToPeakMotion->valid[i] ? 1.0f : 0.0f;
								}
								if (Detail::UploadFloats(gpu, inDirectP2pMvTex_, dmv.data()))
									driftMode = 1;
							}
							else if (hasAnchor_ && anchorCleanTex_ != nullptr && anchorW_ == w && anchorH_ == h)
							{
								driftMode = 2;
								oc.driftReducedSearchUsed = true;
								if (standIns != nullptr)
									standIns->Engage(StandInKind::LongPairDrift, "drift: reduced (GPU seeded bilinear search around composed trail)");
							}
						}
					}
				}
				const int srcBarSlot = ancBarSlot_;
				const int dstBarSlot = 1 - srcBarSlot;
				const float uDriftMode = static_cast<float>(driftMode);
				if (!EnsureDummySampledTex(gpu, fmtRGBA32))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine dummySampledTex alloc failed", StandInKind::GpuDispatchFailed);
				}

				if (p.anchoredCarryRefIdx >= 0 && p.anchoredCarryRefIdx < K)
				{
					// Fused Held-Out Structure Check + Drift Audit in ONE dispatch (12 SRVs non-peak / 16 SRVs peak, 2 UAVs <= CS 5.0!).
					const float uAncIdx = static_cast<float>(p.anchoredCarryRefIdx);
					const float uMidNoiseF = static_cast<float>(2.0 * gains.mid * baseQuantVar);
					const float uBaseQuantF = static_cast<float>(baseQuantVar);
					std::string ancHdr = staticGeom + norm16Defines;
					ancHdr += VpvGpu::DefineInt("TD_COMPACT_BANDS", compactBands ? 1 : 0);
					ancHdr += VpvGpu::DefineInt("TD_ANCHOR_HAS_DRIFT", driftMode > 0 ? 1 : 0);
					ancHdr += VpvGpu::Define("TD_GAIN_LOW", gains.low);
					ancHdr += VpvGpu::Define("TD_STEP_SCALE_MIN", kCellStepScaleMin);
					ancHdr += VpvGpu::Define("TD_STEP_SCALE_MAX", maxAllowedStepScale);
					ancHdr += VpvGpu::Define("TD_ANCHOR_DRIFT_BAR_PX", kAnchorDriftBarPx);
					ancHdr += Shaders::kCoreHelpers;
					if (compactBands)
						ancHdr += Shaders::kHalfBandSamplerHelper;
					ancHdr += Shaders::kBandFetchHelpers;
					ancHdr += Shaders::kPassAnchorHeldOutHeader;

					pl_shader_var van[15] = {
						VpvGpu::Var("u_anchor_ref_idx", &uAncIdx),
						VpvGpu::Var("u_ax0", &uAx0), VpvGpu::Var("u_ay0", &uAy0),
						VpvGpu::Var("u_ax1", &uAx1), VpvGpu::Var("u_ay1", &uAy1),
						VpvGpu::Var("u_hax0", &uHAx0), VpvGpu::Var("u_hay0", &uHAy0),
						VpvGpu::Var("u_hax1", &uHAx1), VpvGpu::Var("u_hay1", &uHAy1),
						VpvGpu::Var("u_mid_noise_floor", &uMidNoiseF),
						VpvGpu::Var("u_base_quant_var", &uBaseQuantF),
						VpvGpu::Var("u_a2_total_var", &uA2TotalVar),
						VpvGpu::Var("u_kappa", &uPixelBoundKappa),
						VpvGpu::Var("u_cell_prior_has_step_scale", &uCellPriorHasStepScale),
						VpvGpu::Var("u_drift_mode", &uDriftMode)
					};
					const size_t shAnc = (256u * 6u + 4u) * sizeof(float);
					pl_shader_desc dan[18] = {};
					int nDan = 0;
					if (!compactBands)
					{
						dan[nDan++] = VpvGpu::Sampled("cur_bands", sc.curBands);
						dan[nDan++] = VpvGpu::Sampled("ref_bands_0", sc.refBands[0]);
						dan[nDan++] = VpvGpu::Sampled("ref_bands_1", sc.refBands[1]);
						dan[nDan++] = VpvGpu::Sampled("ref_bands_2", sc.refBands[2]);
					}
					else
					{
						dan[nDan++] = VpvGpu::Sampled("cur_bands_mh", sc.curBandsMH);
						dan[nDan++] = VpvGpu::Sampled("cur_bands_ld3", sc.curBandsLD3);
						dan[nDan++] = VpvGpu::Sampled("ref_bands_mh_0", sc.refBandsMH[0]);
						dan[nDan++] = VpvGpu::Sampled("ref_bands_mh_1", sc.refBandsMH[1]);
						dan[nDan++] = VpvGpu::Sampled("ref_bands_mh_2", sc.refBandsMH[2]);
						dan[nDan++] = VpvGpu::Sampled("ref_bands_ld3_0", sc.refBandsLD3[0]);
						dan[nDan++] = VpvGpu::Sampled("ref_bands_ld3_1", sc.refBandsLD3[1]);
						dan[nDan++] = VpvGpu::Sampled("ref_bands_ld3_2", sc.refBandsLD3[2]);
					}
					dan[nDan++] = VpvGpu::Sampled("ref_flags", finalRefFlagsTex);
					dan[nDan++] = VpvGpu::Sampled("motion_gate_in", sc.motionGate);
					dan[nDan++] = VpvGpu::Sampled("anchor_barred_in", anchorBarredTex_[srcBarSlot]);
					dan[nDan++] = VpvGpu::Sampled("cell_prior", cellPriorTex);
					if (driftMode > 0)
					{
						dan[nDan++] = VpvGpu::Sampled("anchor_comp_mv", inAnchorCompMvTex_ ? inAnchorCompMvTex_ : dummySampledTex_[0]);
						dan[nDan++] = VpvGpu::Sampled("direct_p2p_mv", inDirectP2pMvTex_ ? inDirectP2pMvTex_ : dummySampledTex_[1]);
						dan[nDan++] = VpvGpu::Sampled("cur_clean", p.curCleanTex);
						dan[nDan++] = VpvGpu::Sampled("anchor_clean", (anchorCleanTex_ != nullptr) ? anchorCleanTex_ : dummySampledTex_[2]);
					}
					dan[nDan++] = VpvGpu::Storage("cell_drift_out", cellDriftTex_);
					dan[nDan++] = VpvGpu::Storage("anchor_barred_out", anchorBarredTex_[dstBarSlot]);
					const std::string fusedBody = Shaders::BuildPassAnchorAuditFusedBody();
					if (!runPass("td_v2_p1_anchor_audit_fused", ancHdr, fusedBody.c_str(),
					             dan, nDan, van, 15, cw, ch, 16, 16, shAnc))
					{
						resetCarryIfActive();
						return failCore("td_v2_p1_anchor_audit_fused dispatch failed", StandInKind::GpuDispatchFailed);
					}
					ancBarSlot_ = dstBarSlot;
				}
				else
				{
					std::string drHdr = staticGeom + VpvGpu::Define("TD_ANCHOR_DRIFT_BAR_PX", kAnchorDriftBarPx) + Shaders::kCoreHelpers;
					pl_shader_desc ddr[7] = {
						VpvGpu::Sampled("anchor_comp_mv", inAnchorCompMvTex_ ? inAnchorCompMvTex_ : dummySampledTex_[0]),
						VpvGpu::Sampled("direct_p2p_mv", inDirectP2pMvTex_ ? inDirectP2pMvTex_ : dummySampledTex_[1]),
						VpvGpu::Sampled("cur_clean", p.curCleanTex),
						VpvGpu::Sampled("anchor_clean", (anchorCleanTex_ != nullptr) ? anchorCleanTex_ : dummySampledTex_[2]),
						VpvGpu::Sampled("anchor_barred_in", anchorBarredTex_[srcBarSlot]),
						VpvGpu::Storage("cell_drift_out", cellDriftTex_),
						VpvGpu::Storage("anchor_barred_out", anchorBarredTex_[dstBarSlot])
					};
					pl_shader_var vdr[5] = {
						VpvGpu::Var("u_drift_mode", &uDriftMode),
						VpvGpu::Var("u_ax0", &uAx0), VpvGpu::Var("u_ay0", &uAy0),
						VpvGpu::Var("u_ax1", &uAx1), VpvGpu::Var("u_ay1", &uAy1)
					};
					if (!runPass("td_v2_p1_anchor_drift", drHdr, Shaders::kPassAnchorDriftAudit,
					             ddr, 7, vdr, 5, cellGx8, cellGy8, 8, 8))
					{
						resetCarryIfActive();
						return failCore("td_v2_p1_anchor_drift dispatch failed", StandInKind::GpuDispatchFailed);
					}
					if (driftMode != 0)
						ancBarSlot_ = dstBarSlot;
				}
				anchorDriftMode = driftMode;
				hasCellDriftTex = true;
			}

			// ---- PASS 2A (Speedup 2 + PROD-GPU-BUG-5): Coalesced 16x16 LDS Cell-Moment Reduction + Fused Focus Guard ----
			if (standIns != nullptr)
				standIns->Engage(StandInKind::FocusMapK32);
			if (!EnsureDummySampledTex(gpu, fmtRGBA32))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine dummySampledTex alloc failed", StandInKind::GpuDispatchFailed);
			}
			const float uAnchorRefIdx = static_cast<float>(p.anchoredCarryRefIdx);
			const float uHasCellDrift = hasCellDriftTex ? 1.0f : 0.0f;
			pl_tex cellDriftBind = hasCellDriftTex ? cellDriftTex_ : dummySampledTex_[1];
			const bool sameCleanRec = (p.curCleanTex == p.recYTex);
			const float uSameCleanRec = sameCleanRec ? 1.0f : 0.0f;
			// TD-OPT-1: the FableEnergy c per cell/band/ref is written by Pass 2A into the (in this mode idle) EB scratch
			// (3*cw x ch RGBA32F, already budgeted in EstimatedPersistentVramBytes) and read by Pass 2B.
			if (fableMode && !Detail::EnsureTex(gpu, ebScratchTex_, 3 * cw, ch, fmtRGBA32, true, true, false, false))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine Fable c texture (ebScratchTex_) alloc failed", StandInKind::GpuDispatchFailed);
			}
			{
				std::string p2aHdr = staticGeom + norm16Defines + phaseADefine;
				if (checkerboardStats)
					p2aHdr += VpvGpu::DefineInt("TD_CHECKERBOARD_STATS", 1);
				p2aHdr += VpvGpu::DefineInt("TD_FABLE_ENERGY", fableMode ? 1 : 0);
				if (fableMode)
				{
					p2aHdr += VpvGpu::DefineInt("TD_FABLE_FORM", static_cast<int>(cfg_.fableForm));
					p2aHdr += VpvGpu::Define("TD_FABLE_Z", ForensicGopCadenceLock::kMinLockSeparationZ);
					p2aHdr += VpvGpu::Define("TD_FABLE_CORR_AREA_L", EffectiveSampleCorrAreaForBand(0));
					p2aHdr += VpvGpu::Define("TD_FABLE_CORR_AREA_M", EffectiveSampleCorrAreaForBand(1));
					p2aHdr += VpvGpu::Define("TD_FABLE_CORR_AREA_H", EffectiveSampleCorrAreaForBand(2));
					p2aHdr += VpvGpu::Define("TD_GAIN_LOW", gains.low);
					p2aHdr += VpvGpu::Define("TD_GAIN_FINE", gains.fine);
				}
				p2aHdr += VpvGpu::DefineInt("TD_COMPACT_BANDS", compactBands ? 1 : 0);
				p2aHdr += VpvGpu::DefineInt("TD_NEED_LUMA_STATS", (cfg_.enableEdgeAwareWeightUpsample || cfg_.enableRegionTailoring || cfg_.enableRegionDeband) ? 1 : 0);
				p2aHdr += VpvGpu::DefineInt("TD_NEED_REGION_AUX", anyRegionFeature ? 1 : 0);
				p2aHdr += VpvGpu::DefineInt("TD_HAS_EXT_FOCUS", (!anyRegionFeature && hasRegionFocus) ? 1 : 0);
				p2aHdr += VpvGpu::DefineInt("TD_FOCUS_STANDIN_FEED", focusStandInFeed ? 1 : 0);
				p2aHdr += VpvGpu::DefineInt("TD_BOKEH_KEEP_MID", matchKeepsMid ? 1 : 0);
				p2aHdr += VpvGpu::Define("TD_GAIN_MID", gains.mid);
				p2aHdr += VpvGpu::Define("TD_GAIN_D3", gains.d3);
				p2aHdr += VpvGpu::Define("TD_F_SHARP", fSharp);
				p2aHdr += VpvGpu::Define("TD_F_DEFOCUS", fDefocus);
				p2aHdr += VpvGpu::Define("TD_F_SHIFT_DELTA", fShiftDelta);
				p2aHdr += VpvGpu::Define("TD_HM_PEAK", hmPeakF);
				p2aHdr += VpvGpu::Define("TD_PIXEL_BOUND_SIGMA", std::sqrt(kHuberKneeSq));
				p2aHdr += VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVar);
				p2aHdr += VpvGpu::Define("TD_STEP_SCALE_MIN", kCellStepScaleMin);
				p2aHdr += VpvGpu::Define("TD_STEP_SCALE_MAX", maxAllowedStepScale);
				p2aHdr += Shaders::kCoreHelpers;
				if (compactBands)
					p2aHdr += Shaders::kHalfBandSamplerHelper;
				p2aHdr += Shaders::kBandFetchHelpers;
				p2aHdr += Shaders::kPass2CellStatsHeader;
				if (fableMode)
					p2aHdr += Shaders::kPass2FableEnergyHelpers;

				pl_shader_var v2a[24] = {
					VpvGpu::Var("u_k", &uK),
					VpvGpu::Var("u_ax0", &uAx0),
					VpvGpu::Var("u_ay0", &uAy0),
					VpvGpu::Var("u_ax1", &uAx1),
					VpvGpu::Var("u_ay1", &uAy1),
					VpvGpu::Var("u_hax0", &uHAx0),
					VpvGpu::Var("u_hay0", &uHAy0),
					VpvGpu::Var("u_hax1", &uHAx1),
					VpvGpu::Var("u_hay1", &uHAy1),
					VpvGpu::Var("u_step_noise_var", &uStepNoiseVar),
					VpvGpu::Var("u_structure_floor", &uStructureFloor),
					VpvGpu::Var("u_has_face_mask", &uHasFaceMask),
					VpvGpu::Var("u_has_clean_split", &uHasCleanSplit),
					VpvGpu::Var("u_same_clean_rec", &uSameCleanRec),
					VpvGpu::Var("u_bokeh_mode", &uBokehMode),
					VpvGpu::Var("u_bokeh_match_delta", &uBokehMatchDelta),
					VpvGpu::Var("u_cell_prior_has_step_scale", &uCellPriorHasStepScale),
					VpvGpu::Var("u_has_cell_drift", &uHasCellDrift),
					VpvGpu::Var("u_anchor_ref_idx", &uAnchorRefIdx),
					VpvGpu::Var("u_a2_valid", &uA2Valid),
					VpvGpu::Var("u_a2_total_var", &uA2TotalVar),
					VpvGpu::Var("u_skip_fine_in_bokeh", &uSkipFineInBokeh),
					VpvGpu::Var("u_realtime_lm_only", &uRealTimeLmOnly),
					VpvGpu::Var("u_has_region_focus", &uHasRegionFocus)
				};
				const bool p2aBindRegionFocus = anyRegionFeature || hasRegionFocus;
				const int nV2aBase = p2aBindRegionFocus ? 24 : 23;
				// TD-OPT-1: FableEnergy adds the P10g PSD shape uniforms (grain term per band) after the base list.
				pl_shader_var v2aAll[27] = {};
				int nV2a = 0;
				for (int vi = 0; vi < nV2aBase; ++vi)
					v2aAll[nV2a++] = v2a[vi];
				if (fableMode)
				{
					v2aAll[nV2a++] = VpvGpu::Var("u_psd_low", &uPsdLow);
					v2aAll[nV2a++] = VpvGpu::Var("u_psd_mid", &uPsdMid);
					v2aAll[nV2a++] = VpvGpu::Var("u_psd_fine", &uPsdFine);
				}
				// LDS: 30 stride-65 rows of d moments (+ 15 rows of x moments under FableEnergy) + 64 mask words + 4 meta.
				const size_t shmemP2a = ((fableMode ? 2925u : 1950u) + 64u + 4u) * sizeof(float);
				// Distinct dummy texture (sc.cellWeights is unused in Pass 2A) when curCleanTex aliases recYTex.
				pl_tex p2aCurCleanBind = sameCleanRec ? sc.cellWeights : p.curCleanTex;
				pl_tex p2aRegionFocusBind = hasRegionFocus ? regionFocusTex : dummySampledTex_[2];

				bool ok2a = false;
				const std::string p2aBody = Shaders::BuildPass2CellStatsBody();
				pl_shader_desc d2a[22] = {};
				int nD2a = 0;
				if (!compactBands)
				{
					d2a[nD2a++] = VpvGpu::Sampled("cur_bands", sc.curBands);
					d2a[nD2a++] = VpvGpu::Sampled("ref_bands_0", sc.refBands[0]);
					d2a[nD2a++] = VpvGpu::Sampled("ref_bands_1", sc.refBands[1]);
					d2a[nD2a++] = VpvGpu::Sampled("ref_bands_2", sc.refBands[2]);
				}
				else
				{
					d2a[nD2a++] = VpvGpu::Sampled("cur_bands_mh", sc.curBandsMH);
					d2a[nD2a++] = VpvGpu::Sampled("cur_bands_ld3", sc.curBandsLD3);
					d2a[nD2a++] = VpvGpu::Sampled("ref_bands_mh_0", sc.refBandsMH[0]);
					d2a[nD2a++] = VpvGpu::Sampled("ref_bands_mh_1", sc.refBandsMH[1]);
					d2a[nD2a++] = VpvGpu::Sampled("ref_bands_mh_2", sc.refBandsMH[2]);
					d2a[nD2a++] = VpvGpu::Sampled("ref_bands_ld3_0", sc.refBandsLD3[0]);
					d2a[nD2a++] = VpvGpu::Sampled("ref_bands_ld3_1", sc.refBandsLD3[1]);
					d2a[nD2a++] = VpvGpu::Sampled("ref_bands_ld3_2", sc.refBandsLD3[2]);
				}
				d2a[nD2a++] = VpvGpu::Sampled("ref_flags", finalRefFlagsTex);
				d2a[nD2a++] = VpvGpu::Sampled("motion_gate", sc.motionGate);
				d2a[nD2a++] = VpvGpu::Sampled("cell_prior", cellPriorTex);
				d2a[nD2a++] = VpvGpu::Sampled("face_mask", faceMaskBind);
				d2a[nD2a++] = VpvGpu::Sampled("rec_y", p.recYTex);
				d2a[nD2a++] = VpvGpu::Sampled("cur_clean", p2aCurCleanBind);
				d2a[nD2a++] = VpvGpu::Sampled("cell_drift", cellDriftBind);
				if (p2aBindRegionFocus)
					d2a[nD2a++] = VpvGpu::Sampled("region_focus_in", p2aRegionFocusBind); // SRV #16 in compact (<= 16 CS 5.0!)
				d2a[nD2a++] = VpvGpu::Storage("cell_focus", sc.cellFocus);
				if (anyRegionFeature)
					d2a[nD2a++] = VpvGpu::Storage("cell_region_aux", cellRegionAuxTex_);
				d2a[nD2a++] = VpvGpu::Storage("cell_ref_energy", cellRefBandEnergyTex_);
				d2a[nD2a++] = VpvGpu::Storage("warp_diag", dstWarpDiag);
				d2a[nD2a++] = VpvGpu::Storage("cell_stats", sc.cellStats);
				if (fableMode)
					d2a[nD2a++] = VpvGpu::Storage("cell_fable_c", ebScratchTex_);
				ok2a = runPass("td_v2_p2a_cell_stats", p2aHdr, p2aBody.c_str(), d2a, nD2a, v2aAll, nV2a, cw, ch, 16, 4, shmemP2a);
				if (!ok2a)
				{
					resetCarryIfActive();
					return failCore("td_v2_p2a_cell_stats dispatch failed", StandInKind::GpuDispatchFailed);
				}
			}

			// Exact Parseval passband supremum ||H_M||_inf^2 for A2 rounding-cell upper bound & transform-unknown bound (mirrors TdV2ReferenceEngine.h 1:1).
			const double s1Sq = VpUnit::BandFromBase::kSigmaFine * VpUnit::BandFromBase::kSigmaFine;
			const double s2Sq = VpUnit::BandFromBase::kSigmaBase * VpUnit::BandFromBase::kSigmaBase;
			const double wStarSq = (2.0 * std::log(VpUnit::BandFromBase::kSigmaBase / VpUnit::BandFromBase::kSigmaFine)) / (s2Sq - s1Sq);
			const double midPassbandPeak = std::exp(-0.5 * s1Sq * wStarSq) - std::exp(-0.5 * s2Sq * wStarSq);
			const double a2PeakMidSq = midPassbandPeak * midPassbandPeak;

			// Optional default-OFF 2-frame same-role statistics-only pooling (TD-U4 / Owner D4(b) / PROD-GPU-BUG-4):
			// Computed BEFORE Pass 2-EB so BOTH Pass 2-EB and Pass 2B see the exact same 2-frame merged moments (1:1 with CPU)!
			// M1: Freeze elapsedSec_ on 3:2 pulldown repeats so temporal cadence/history horizons do not advance on duplicate fields!
			const double frameHzGpu = (std::isfinite(cfg_.sourceHz) && cfg_.sourceHz > 0.0) ? cfg_.sourceHz : kDefaultSourceHz;
			if (!p.isPulldownRepeat)
				elapsedSec_ += (1.0 / frameHzGpu);
			int roleSlot = -1;
			if (p.fadeKeep < 1.0 || fableMode)
			{
				// TD-OPT-1: the FableEnergy estimator is strictly own-cell, current frame (no 2-frame statistics pooling).
				for (int r = 0; r < 3; ++r)
					hasPrevRoleStats_[r] = false;
			}
			else if (cfg_.enableTwoFrameSameRoleStatsPool)
			{
				switch (p.frameRole)
				{
				case QualityPattern::FrameRole::Peak:         roleSlot = 0; break;
				case QualityPattern::FrameRole::Reference:    roleSlot = 1; break;
				case QualityPattern::FrameRole::NonReference: roleSlot = 2; break;
				case QualityPattern::FrameRole::Unknown:
				case QualityPattern::FrameRole::ExactCopy:
				default:                                      roleSlot = -1; break;
				}
			}
			bool roleSlotRolesMatch = (roleSlot >= 0 && hasPrevRoleStats_[roleSlot] && prevRoleStatsTex_[roleSlot] != nullptr &&
			                           prevRoleStatsCw_[roleSlot] == cw && prevRoleStatsCh_[roleSlot] == ch &&
			                           prevRoleStatsK_[roleSlot] == K &&
			                           (elapsedSec_ - prevRoleStatsTimeSec_[roleSlot]) <= kA2eHistoryHorizonSec);
			if (roleSlotRolesMatch)
			{
				for (int i = 0; i < K; ++i)
				{
					if (prevRoleStatsRoles_[roleSlot][i] != refSpecs[static_cast<size_t>(i)].refRole)
					{
						roleSlotRolesMatch = false;
						break;
					}
				}
			}
			const bool canMergePrevRoleStats = roleSlotRolesMatch;
			const float uMergePrevStats = canMergePrevRoleStats ? 1.0f : 0.0f;
			pl_tex prevStatsBind = canMergePrevRoleStats ? prevRoleStatsTex_[roleSlot] : dummySampledTex_[0];

			// ---- PASS 2-EB (TD-U4 / PROD-GPU-BUG-4): Band-Pooled Exact Order-Statistic Median (Torben 24-Step) + Centered tau^2 ----
			if (!Detail::EnsureTex(gpu, ebPriorTex_, 3, 2, fmtRGBA32, true, true, true, true) ||
			    !Detail::EnsureTex(gpu, ebScratchTex_, 3 * cw, ch, fmtRGBA32, true, true, false, false))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine ebPriorTex/ebScratchTex alloc failed", StandInKind::GpuDispatchFailed);
			}
			if (compactBands)
			{
				// Pre-warm compact RealTime 6.3 KiB GPU EB-history & counter-summary ring once (1:1 with EstimatedPersistentVramBytes).
				const bool needClearHist0Pre = (ebHistTex_[0] == nullptr || ebHistTex_[0]->params.w != 32 || ebHistTex_[0]->params.h != 6);
				const bool needClearHist1Pre = (ebHistTex_[1] == nullptr || ebHistTex_[1]->params.w != 32 || ebHistTex_[1]->params.h != 6);
				if (Detail::EnsureTex(gpu, ebPriorRawTex_, 3, 2, fmtRGBA32, true, true, false, false) &&
				    Detail::EnsureTex(gpu, ebHistTex_[0], 32, 6, fmtRGBA32, true, true, true, false) &&
				    Detail::EnsureTex(gpu, ebHistTex_[1], 32, 6, fmtRGBA32, true, true, true, false) &&
				    Detail::EnsureTex(gpu, counterSummaryTex_[0], 3, 1, fmtRGBA32, true, true, false, true) &&
				    Detail::EnsureTex(gpu, counterSummaryTex_[1], 3, 1, fmtRGBA32, true, true, false, true))
				{
					if (needClearHist0Pre)
					{
						std::vector<float> z(32u * 6u * 4u, 0.0f);
						Detail::UploadFloats(gpu, ebHistTex_[0], z.data());
					}
					if (needClearHist1Pre)
					{
						std::vector<float> z(32u * 6u * 4u, 0.0f);
						Detail::UploadFloats(gpu, ebHistTex_[1], z.data());
					}
				}
			}
			{
				std::string p2bSharedHdr = staticGeom;
				p2bSharedHdr += VpvGpu::DefineInt("TD_NEED_REGION_AUX", anyRegionFeature ? 1 : 0);
				p2bSharedHdr += VpvGpu::DefineInt("TD_P2B_OOF_MIN_VETO_BAND", matchKeepsMid ? 2 : 1);
				p2bSharedHdr += VpvGpu::DefineInt("TD_FABLE_ENERGY", fableMode ? 1 : 0);
				p2bSharedHdr += VpvGpu::DefineInt("TD_EXPORT_CELL_DIAG", p.exportCellDiag ? 1 : 0);
				p2bSharedHdr += VpvGpu::Define("TD_GAIN_LOW", gains.low);
				p2bSharedHdr += VpvGpu::Define("TD_GAIN_MID", gains.mid);
				p2bSharedHdr += VpvGpu::Define("TD_GAIN_FINE", gains.fine);
				p2bSharedHdr += VpvGpu::Define("TD_GAIN_D3", gains.d3);
				p2bSharedHdr += VpvGpu::Define("TD_F_SHARP", fSharp);
				p2bSharedHdr += VpvGpu::Define("TD_F_DEFOCUS", fDefocus);
				p2bSharedHdr += VpvGpu::Define("TD_ORIGIN_LOW", gains.originLow);
				p2bSharedHdr += VpvGpu::Define("TD_ORIGIN_MID", gains.originMid);
				p2bSharedHdr += VpvGpu::Define("TD_ORIGIN_FINE", gains.originFine);
				p2bSharedHdr += VpvGpu::Define("TD_A2_PEAK_MID_SQ", a2PeakMidSq);
				p2bSharedHdr += VpvGpu::Define("TD_MIN_VAR_RETENTION", TdGuardPort::kMinVarianceRetention);
				p2bSharedHdr += VpvGpu::Define("TD_TRACE_REG", kDefaultTraceRegScale);
				p2bSharedHdr += VpvGpu::Define("TD_SOLVE_FLOOR", kSolveNumericalFloor);
				p2bSharedHdr += VpvGpu::Define("TD_PIVOT_FLOOR", kSolvePivotFloor);
				p2bSharedHdr += VpvGpu::Define("TD_STEP_SCALE_MIN", kCellStepScaleMin);
				p2bSharedHdr += VpvGpu::Define("TD_STEP_SCALE_MAX", maxAllowedStepScale);
				p2bSharedHdr += VpvGpu::Define("TD_DEPTH_SCALE", depthScale);
				p2bSharedHdr += VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVar);
				p2bSharedHdr += Shaders::BuildFineTapHeader();
				p2bSharedHdr += Shaders::kCoreHelpers;
				p2bSharedHdr += Shaders::kPass2MergeSolveHeader;

				// TD-OPT-1: the A2e prior / EB passes are bypassed by the FableEnergy estimator (eb_prior stays invalid).
				const bool needEbPrior = !fableMode && (cfg_.enableEmpiricalBayesShrinkage || cfg_.enableA2eEmpiricalPrior);
				const bool useGpuEbHist = !p.readbackCellDiag && compactBands;
				float ebBuf[24] = {}; // 3 bands x 2 activity classes x 4 floats (U, tauSq, valid, cnt)
				bool ebPriorUpdatedOnGpu = false;
				if (needEbPrior)
				{
					// 1) Parallel per-cell band-pooled + 2-frame merged c_IV prep -> ebScratchTex_.
					pl_shader_desc dEbPrep[10] = {};
					int nDEbPrep = 0;
					dEbPrep[nDEbPrep++] = VpvGpu::Sampled("cell_stats", sc.cellStats);
					dEbPrep[nDEbPrep++] = VpvGpu::Sampled("prev_cell_stats", prevStatsBind);
					dEbPrep[nDEbPrep++] = VpvGpu::Sampled("cell_focus", sc.cellFocus);
					if (anyRegionFeature)
						dEbPrep[nDEbPrep++] = VpvGpu::Sampled("cell_region_aux", cellRegionAuxTex_);
					dEbPrep[nDEbPrep++] = VpvGpu::Sampled("cell_ref_energy", cellRefBandEnergyTex_);
					dEbPrep[nDEbPrep++] = VpvGpu::Sampled("motion_gate", sc.motionGate);
					dEbPrep[nDEbPrep++] = VpvGpu::Sampled("motion_vec", motionVecTex);
					dEbPrep[nDEbPrep++] = VpvGpu::Sampled("cell_prior", cellPriorTex);
					dEbPrep[nDEbPrep++] = VpvGpu::Sampled("cell_drift", cellDriftBind);
					dEbPrep[nDEbPrep++] = VpvGpu::Storage("eb_scratch", ebScratchTex_);
					pl_shader_var vEbPrep[27] = {
						VpvGpu::Var("u_k", &uK),
						VpvGpu::Var("u_pool_r_l", &uPoolRL),
						VpvGpu::Var("u_pool_r_m", &uPoolRM),
						VpvGpu::Var("u_pool_r_h", &uPoolRH),
						VpvGpu::Var("u_merge_prev_stats", &uMergePrevStats),
						VpvGpu::Var("u_enable_subpixel_h_debias", &uEnableSubpixelHDebias),
						VpvGpu::Var("u_ref_role_0", &uRefRole0),
						VpvGpu::Var("u_ref_role_1", &uRefRole1),
						VpvGpu::Var("u_ref_role_2", &uRefRole2),
						VpvGpu::Var("u_ref_motion_slot_0", &uRefMotionSlot0),
						VpvGpu::Var("u_ref_motion_slot_1", &uRefMotionSlot1),
						VpvGpu::Var("u_ref_motion_slot_2", &uRefMotionSlot2),
						VpvGpu::Var("u_exact_copy_0", &uExactCopy0),
						VpvGpu::Var("u_exact_copy_1", &uExactCopy1),
						VpvGpu::Var("u_exact_copy_2", &uExactCopy2),
						VpvGpu::Var("u_bokeh_mode", &uBokehMode),
						VpvGpu::Var("u_psd_low", &uPsdLow),
						VpvGpu::Var("u_psd_mid", &uPsdMid),
						VpvGpu::Var("u_psd_fine", &uPsdFine),
						VpvGpu::Var("u_activity_tex_floor", &uActivityTexFloor),
						VpvGpu::Var("u_has_cell_drift", &uHasCellDrift),
						VpvGpu::Var("u_anchor_ref_idx", &uAnchorRefIdx),
						VpvGpu::Var("u_cell_prior_has_step_scale", &uCellPriorHasStepScale),
						VpvGpu::Var("u_skip_fine_in_bokeh", &uSkipFineInBokeh),
						VpvGpu::Var("u_realtime_lm_only", &uRealTimeLmOnly),
						VpvGpu::Var("u_a2_valid", &uA2Valid),
						VpvGpu::Var("u_a2_total_var", &uA2TotalVar)
					};
					const std::string ebPrepBody = Shaders::BuildPass2EbPriorPrepBody();
					if (!runPass("td_v2_p2_eb_prep", p2bSharedHdr, ebPrepBody.c_str(), dEbPrep, nDEbPrep, vEbPrep, 27, cellGx8, cellGy8, 8, 8))
					{
						resetCarryIfActive();
						return failCore("td_v2_p2_eb_prep dispatch failed", StandInKind::GpuDispatchFailed);
					}

					// 2) Parallel (3 x 2) 1-slice-per-WG Torben 24-step exact MeanOfMiddle median + centered tau^2.
					// Speedup #2: In live zero-copy RealTime mode, keep A2ePriorHistory 100% GPU-resident via kPass2EbHistoryUpdate
					// (ZERO mid-frame pl_tex_download/upload pipeline stall!).
					bool gpuHistReady = false;
					if (useGpuEbHist)
					{
						const bool needClearHist0 = (ebHistTex_[0] == nullptr || ebHistTex_[0]->params.w != 32 || ebHistTex_[0]->params.h != 6);
						const bool needClearHist1 = (ebHistTex_[1] == nullptr || ebHistTex_[1]->params.w != 32 || ebHistTex_[1]->params.h != 6);
						if (Detail::EnsureTex(gpu, ebPriorRawTex_, 3, 2, fmtRGBA32, true, true, false, false) &&
						    Detail::EnsureTex(gpu, ebHistTex_[0], 32, 6, fmtRGBA32, true, true, true, false) &&
						    Detail::EnsureTex(gpu, ebHistTex_[1], 32, 6, fmtRGBA32, true, true, true, false))
						{
							if (needClearHist0)
							{
								std::vector<float> z(32u * 6u * 4u, 0.0f);
								Detail::UploadFloats(gpu, ebHistTex_[0], z.data());
							}
							if (needClearHist1)
							{
								std::vector<float> z(32u * 6u * 4u, 0.0f);
								Detail::UploadFloats(gpu, ebHistTex_[1], z.data());
							}
							gpuHistReady = true;
						}
					}

					std::string ebRedHdr = staticGeom + Shaders::kPass2EbPriorReduceHeader;
					pl_shader_desc deb[2] = {
						VpvGpu::Sampled("eb_scratch", ebScratchTex_),
						VpvGpu::Storage("eb_prior_out", gpuHistReady ? ebPriorRawTex_ : ebPriorTex_)
					};
					const size_t shmemEb = (256u * 8u + 14u) * sizeof(float);
					if (!runPass("td_v2_p2_eb_prior", ebRedHdr, Shaders::kPass2EbPriorReduce, deb, 2, nullptr, 0, 3, 2, 16, 16, shmemEb))
					{
						resetCarryIfActive();
						return failCore("td_v2_p2_eb_prior dispatch failed", StandInKind::GpuDispatchFailed);
					}

					if (gpuHistReady)
					{
						const int srcHist = ebHistSlot_;
						const int dstHist = 1 - srcHist;
						const bool freezeHist = (p.fadeKeep < 1.0) || p.isPulldownRepeat;
						const float uResetCut = ebHistResetPending_ ? 1.0f : 0.0f;
						const float uFreezeHist = freezeHist ? 1.0f : 0.0f;
						const float uElapsedSec = static_cast<float>(elapsedSec_);
						const float uHorizonSec = static_cast<float>(kA2eHistoryHorizonSec);
						const float uFrameRoleF = static_cast<float>(static_cast<int>(p.frameRole));
						const float uWriteSlot = static_cast<float>(ebHistWriteIdx_);
						const float uCapFactor = static_cast<float>(kA2eOverEstimateCapFactor);
						pl_shader_desc dh[4] = {
							VpvGpu::Sampled("eb_prior_in", ebPriorRawTex_),
							VpvGpu::Sampled("eb_hist_in", ebHistTex_[srcHist]),
							VpvGpu::Storage("eb_hist_out", ebHistTex_[dstHist]),
							VpvGpu::Storage("eb_prior_out", ebPriorTex_)
						};
						pl_shader_var vh[7] = {
							VpvGpu::Var("u_reset_cut", &uResetCut),
							VpvGpu::Var("u_freeze_hist", &uFreezeHist),
							VpvGpu::Var("u_elapsed_sec", &uElapsedSec),
							VpvGpu::Var("u_horizon_sec", &uHorizonSec),
							VpvGpu::Var("u_frame_role", &uFrameRoleF),
							VpvGpu::Var("u_write_slot", &uWriteSlot),
							VpvGpu::Var("u_cap_factor", &uCapFactor)
						};
						if (!runPass("td_v2_p2_eb_hist", staticGeom + Shaders::kCoreHelpers, Shaders::kPass2EbHistoryUpdate,
						             dh, 4, vh, 7, 1, 1, 6, 1))
						{
							resetCarryIfActive();
							return failCore("td_v2_p2_eb_hist dispatch failed", StandInKind::GpuDispatchFailed);
						}
						ebHistSlot_ = dstHist;
						ebHistResetPending_ = false;
						if (!freezeHist)
						{
							ebHistWriteIdx_ = (ebHistWriteIdx_ + 1) & 31;
							gpuEbHistoryWarm_ = true;
						}
						ebPriorUpdatedOnGpu = true;
					}
					else
					{
						// Reference / readback path: CPU-identical empty-class fallback + A2ePriorHistory rolling-median cap (96 B!).
						EmpiricalOwnErrorPrior rawA2e;
						float tauGrid[3][2] = {};
						if (Detail::DownloadFloats(gpu, ebPriorTex_, ebBuf))
						{
							bool anyV = false;
							for (int ac = 0; ac < 2; ++ac)
							{
								for (int b = 0; b < 3; ++b)
								{
									const size_t idx = (static_cast<size_t>(ac) * 3u + static_cast<size_t>(b)) * 4u;
									const float uVal = ebBuf[idx + 0u];
									const float tVal = ebBuf[idx + 1u];
									const float vFlag = ebBuf[idx + 2u];
									const float cVal = ebBuf[idx + 3u];
									if (vFlag > 0.5f && std::isfinite(uVal) && uVal >= 0.0f)
									{
										rawA2e.U[b][ac] = static_cast<double>(uVal);
										rawA2e.cellCount[b][ac] = static_cast<uint32_t>(Detail::NonNegRoundToSize(cVal));
										tauGrid[b][ac] = (std::isfinite(tVal) && tVal > 0.0f) ? tVal : 0.0f;
										anyV = true;
									}
								}
							}
							for (int b = 0; b < 3; ++b)
							{
								if (rawA2e.cellCount[b][0] == 0 && rawA2e.cellCount[b][1] > 0)
									rawA2e.U[b][0] = rawA2e.U[b][1];
								else if (rawA2e.cellCount[b][1] == 0 && rawA2e.cellCount[b][0] > 0)
									rawA2e.U[b][1] = rawA2e.U[b][0];
								if (rawA2e.cellCount[b][0] < 2 && rawA2e.cellCount[b][1] >= 2)
									tauGrid[b][0] = tauGrid[b][1];
								else if (rawA2e.cellCount[b][1] < 2 && rawA2e.cellCount[b][0] >= 2)
									tauGrid[b][1] = tauGrid[b][0];
							}
							rawA2e.valid = anyV;
						}
						const EmpiricalOwnErrorPrior effA2e = a2eHistory_.ApplyCapAndRecord(
							rawA2e, p.frameRole, cfg_.sourceHz, (p.fadeKeep < 1.0) || p.isPulldownRepeat, false, p.isPulldownRepeat);
						for (int ac = 0; ac < 2; ++ac)
						{
							for (int b = 0; b < 3; ++b)
							{
								const size_t idx = (static_cast<size_t>(ac) * 3u + static_cast<size_t>(b)) * 4u;
								ebBuf[idx + 0u] = effA2e.valid ? static_cast<float>(effA2e.ForBandClass(b, ac)) : 0.0f;
								ebBuf[idx + 1u] = (effA2e.valid && !effA2e.heldFromHistory && std::isfinite(tauGrid[b][ac]) && tauGrid[b][ac] > 0.0f)
									? tauGrid[b][ac] : 0.0f;
								ebBuf[idx + 2u] = effA2e.valid ? 1.0f : 0.0f;
								ebBuf[idx + 3u] = static_cast<float>(effA2e.cellCount[b][ac]);
							}
						}
					}
				}
				// Always initialize ebPriorTex_ when not already written by GPU kPass2EbHistoryUpdate.
				if (!ebPriorUpdatedOnGpu && !Detail::UploadFloats(gpu, ebPriorTex_, ebBuf))
				{
					resetCarryIfActive();
					return failCore("TdV2GpuEngine ebPriorTex upload failed", StandInKind::GpuDispatchFailed);
				}

				// ---- PASS 2B (Speedup 2 + TD-U2/U3/U4 + UPG-BLKR-3/4): Band-Dependent Merge + EB + Active-Set Solve + TdMaps ----
				std::string p2bHdr = p2bSharedHdr + VpvGpu::Define("TD_ANCHOR_DRIFT_BAR_PX", kAnchorDriftBarPx) + Shaders::BuildPass2SolverHeader();
				const std::string p2bBody = Shaders::BuildPass2MergeAndSolveBody();
				float uSolverMode = (cfg_.solverMode == SolverMode::LegacyClipRescale) ? 1.0f : 0.0f;

				pl_tex regionPriorsBind = hasRegionPriors ? regionPriorsTex : dummySampledTex_[3];
				// TD-OPT-2: per-cell export target (3*cw x 2*ch RGBA32F), allocated, cleared (solved = 0) and bound only when the
				// harness asks; Pass 2B writes the solved bands.
				if (p.exportCellDiag)
				{
					const std::vector<float> zeros(static_cast<size_t>(3 * cw) * static_cast<size_t>(2 * ch) * 4u, 0.0f);
					if (!Detail::EnsureTex(gpu, diagExportTex_, 3 * cw, 2 * ch, fmtRGBA32, true, true, true, true) ||
					    !Detail::UploadFloats(gpu, diagExportTex_, zeros.data()))
					{
						resetCarryIfActive();
						return failCore("TdV2GpuEngine cell diagnostic export texture alloc/clear failed", StandInKind::GpuDispatchFailed);
					}
				}
				pl_shader_desc d2b[17] = {};
				int nD2b = 0;
				d2b[nD2b++] = VpvGpu::Sampled("cell_stats", sc.cellStats);
				if (fableMode)
					d2b[nD2b++] = VpvGpu::Sampled("cell_fable_c", ebScratchTex_);
				d2b[nD2b++] = VpvGpu::Sampled("prev_cell_stats", prevStatsBind);
				d2b[nD2b++] = VpvGpu::Sampled("eb_prior", ebPriorTex_);
				d2b[nD2b++] = VpvGpu::Sampled("cell_focus", sc.cellFocus);
				if (anyRegionFeature)
				{
					d2b[nD2b++] = VpvGpu::Sampled("cell_region_aux", cellRegionAuxTex_);
					d2b[nD2b++] = VpvGpu::Sampled("region_priors_in", regionPriorsBind);
				}
				d2b[nD2b++] = VpvGpu::Sampled("cell_ref_energy", cellRefBandEnergyTex_);
				d2b[nD2b++] = VpvGpu::Sampled("motion_gate", sc.motionGate);
				d2b[nD2b++] = VpvGpu::Sampled("motion_vec", motionVecTex);
				d2b[nD2b++] = VpvGpu::Sampled("cell_prior", cellPriorTex);
				d2b[nD2b++] = VpvGpu::Sampled("cell_drift", cellDriftBind);
				d2b[nD2b++] = VpvGpu::Storage("cell_weights", sc.cellWeights);
				d2b[nD2b++] = VpvGpu::Storage("cell_diag_c", sc.cellDiagC);
				d2b[nD2b++] = VpvGpu::Storage("td_maps", dstTdMaps);
				d2b[nD2b++] = VpvGpu::Storage("cell_diag_flags", dstDiagFlags);
				if (p.exportCellDiag)
					d2b[nD2b++] = VpvGpu::Storage("cell_diag_export", diagExportTex_);
				const float uEnableDpbBankV2 = cfg_.enableDpbDetailBankV2 ? 1.0f : 0.0f;
				const float uEnableDpbVoter = (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbAgreementVoter) ? 1.0f : 0.0f;
				pl_shader_var v2b[44] = {
					VpvGpu::Var("u_k", &uK),
					VpvGpu::Var("u_pool_r_l", &uPoolRL),
					VpvGpu::Var("u_pool_r_m", &uPoolRM),
					VpvGpu::Var("u_pool_r_h", &uPoolRH),
					VpvGpu::Var("u_estimator", &uEstimator),
					VpvGpu::Var("u_solver_mode", &uSolverMode),
					VpvGpu::Var("u_enable_eb_shrink", &uEnableEbShrink),
					VpvGpu::Var("u_merge_prev_stats", &uMergePrevStats),
					VpvGpu::Var("u_activity_tex_floor", &uActivityTexFloor),
					VpvGpu::Var("u_ref_role_0", &uRefRole0),
					VpvGpu::Var("u_ref_role_1", &uRefRole1),
					VpvGpu::Var("u_ref_role_2", &uRefRole2),
					VpvGpu::Var("u_ref_motion_slot_0", &uRefMotionSlot0),
					VpvGpu::Var("u_ref_motion_slot_1", &uRefMotionSlot1),
					VpvGpu::Var("u_ref_motion_slot_2", &uRefMotionSlot2),
					VpvGpu::Var("u_exact_copy_0", &uExactCopy0),
					VpvGpu::Var("u_exact_copy_1", &uExactCopy1),
					VpvGpu::Var("u_exact_copy_2", &uExactCopy2),
					VpvGpu::Var("u_a2_valid", &uA2Valid),
					VpvGpu::Var("u_a2_sigma_sent", &uA2SigmaSent),
					VpvGpu::Var("u_a2_sigma_zero", &uA2SigmaZero),
					VpvGpu::Var("u_a2_total_var", &uA2TotalVar),
					VpvGpu::Var("u_has_clean_split", &uHasCleanSplit),
					VpvGpu::Var("u_bokeh_mode", &uBokehMode),
					VpvGpu::Var("u_cell_prior_has_step_scale", &uCellPriorHasStepScale),
					VpvGpu::Var("u_enable_subpixel_h_debias", &uEnableSubpixelHDebias),
					VpvGpu::Var("u_psd_low", &uPsdLow),
					VpvGpu::Var("u_psd_mid", &uPsdMid),
					VpvGpu::Var("u_psd_fine", &uPsdFine),
					VpvGpu::Var("u_fade_keep", &uFadeKeep),
					VpvGpu::Var("u_use_empirical_u", &uUseEmpiricalU),
					VpvGpu::Var("u_use_a2e_prior", &uUseA2ePrior),
					VpvGpu::Var("u_has_cell_drift", &uHasCellDrift),
					VpvGpu::Var("u_anchor_ref_idx", &uAnchorRefIdx),
					VpvGpu::Var("u_enable_region_tailoring", &uEnableRegionTailoring),
					VpvGpu::Var("u_bokeh_match_delta", &uBokehMatchDelta),
					VpvGpu::Var("u_enable_region_deband", &uEnableRegionDeband),
					VpvGpu::Var("u_has_step_prior", &uHasStepPrior),
					VpvGpu::Var("u_step_delta", &uStepDelta),
					VpvGpu::Var("u_enable_dpb_bank_v2", &uEnableDpbBankV2),
					VpvGpu::Var("u_enable_dpb_voter", &uEnableDpbVoter),
					VpvGpu::Var("u_skip_fine_in_bokeh", &uSkipFineInBokeh),
					VpvGpu::Var("u_realtime_lm_only", &uRealTimeLmOnly),
					VpvGpu::Var("u_has_region_priors", &uHasRegionPriors)
				};
				const int nV2b = anyRegionFeature ? 44 : 43;
				if (!runPass("td_v2_p2b_merge_solve", p2bHdr, p2bBody.c_str(), d2b, nD2b, v2b, nV2b, cellGx8, cellGy8, 8, 8))
				{
					resetCarryIfActive();
					return failCore("td_v2_p2b_merge_solve dispatch failed", StandInKind::GpuDispatchFailed);
				}

				// TD-OPT-2: read back the per-cell final c and own-cell C_kk into the CPU layout [band][ref slot][cell] with the
				// CPU's NaN convention (NaN = band not solved in that cell, or ref slot k >= K; else c = 0 on an inactive ref).
				if (p.exportCellDiag)
				{
					std::vector<float> ex(static_cast<size_t>(3 * cw) * static_cast<size_t>(2 * ch) * 4u, 0.0f);
					if (!Detail::DownloadFloats(gpu, diagExportTex_, ex.data()))
					{
						resetCarryIfActive();
						return failCore("TdV2GpuEngine cell diagnostic export download failed", StandInKind::GpuDispatchFailed);
					}
					const double nanV = std::numeric_limits<double>::quiet_NaN();
					for (int b = 0; b < 3; ++b)
					{
						for (int k = 0; k < kMaxBlendRefs; ++k)
						{
							oc.diagCellC[b][k].assign(numCells, nanV);
							oc.diagOwnCkk[b][k].assign(numCells, nanV);
						}
					}
					const size_t rowFloats = static_cast<size_t>(3 * cw) * 4u;
					for (int cy = 0; cy < ch; ++cy)
					{
						for (int cx = 0; cx < cw; ++cx)
						{
							const size_t ci = static_cast<size_t>(cy) * static_cast<size_t>(cw) + static_cast<size_t>(cx);
							for (int b = 0; b < 3; ++b)
							{
								const size_t col = (static_cast<size_t>(b) * static_cast<size_t>(cw) + static_cast<size_t>(cx)) * 4u;
								const size_t t0 = static_cast<size_t>(cy) * rowFloats + col;
								const size_t t1 = static_cast<size_t>(ch + cy) * rowFloats + col;
								if (!(ex[t0 + 3u] > 0.5f))
									continue;
								for (int k = 0; k < K && k < kMaxGpuRefs; ++k)
								{
									oc.diagCellC[b][k][ci] = static_cast<double>(ex[t0 + static_cast<size_t>(k)]);
									oc.diagOwnCkk[b][k][ci] = static_cast<double>(ex[t1 + static_cast<size_t>(k)]);
								}
							}
						}
					}
				}

				// Plan 6.6 / CHR-HIGH-3: Export lifetime-safe persistent luma cell weights & explicit RefRole metadata.
				lastLumaActiveRefCount_ = K;
				for (int i = 0; i < 3; ++i)
					lastLumaRefRoles_[i] = (i < K) ? refSpecs[static_cast<size_t>(i)].refRole : -1;
				if (cfg_.ChromaReusesLumaWeights() || p.outLumaCellWeightsTex != nullptr)
				{
					pl_tex dstLw = p.outLumaCellWeightsTex;
					if (!dstLw && Detail::EnsureTex(gpu, outLumaCellWeightsTex_, 3 * cw, ch, fmtRGBA32, true, true, false, false))
						dstLw = outLumaCellWeightsTex_;
					if (dstLw != nullptr && dstLw->params.w == 3 * cw && dstLw->params.h == ch)
					{
						pl_shader_desc dlw[2] = {
							VpvGpu::Sampled("src_weights", sc.cellWeights),
							VpvGpu::Storage("dst_weights", dstLw)
						};
						if (!runPass("td_v2_p2_copy_weights", staticGeom, Shaders::kPass2CopyCellWeights, dlw, 2, nullptr, 0,
						             Detail::GroupsFor(3 * cw, 8), Detail::GroupsFor(ch, 8), 8, 8))
						{
							resetCarryIfActive();
							return failCore("td_v2_p2_copy_weights dispatch failed", StandInKind::GpuDispatchFailed);
						}
					}
				}
				if ((cfg_.ChromaReusesLumaWeights() && cfg_.enableLeanChromaLumaReuse) || p.outLumaCellDiagCTex != nullptr)
				{
					pl_tex dstLd = p.outLumaCellDiagCTex;
					if (!dstLd && Detail::EnsureTex(gpu, outLumaCellDiagCTex_, 3 * cw, ch, fmtRGBA32, true, true, false, false))
						dstLd = outLumaCellDiagCTex_;
					if (dstLd != nullptr && dstLd->params.w == 3 * cw && dstLd->params.h == ch)
					{
						pl_shader_desc dld[2] = {
							VpvGpu::Sampled("src_weights", sc.cellDiagC),
							VpvGpu::Storage("dst_weights", dstLd)
						};
						if (!runPass("td_v2_p2_copy_diagc", staticGeom, Shaders::kPass2CopyCellWeights, dld, 2, nullptr, 0,
						             Detail::GroupsFor(3 * cw, 8), Detail::GroupsFor(ch, 8), 8, 8))
						{
							resetCarryIfActive();
							return failCore("td_v2_p2_copy_diagc dispatch failed", StandInKind::GpuDispatchFailed);
						}
					}
				}

				// Save unmerged current frame cell statistics for optional 2-frame same-role pooling (NEVER chains recursively!).
				if (roleSlot >= 0)
				{
					if (Detail::EnsureTex(gpu, prevRoleStatsTex_[roleSlot], 3 * cw, 3 * ch, fmtRGBA32, true, true, false, false))
					{
						pl_shader_desc dcp[2] = {
							VpvGpu::Sampled("src_stats", sc.cellStats),
							VpvGpu::Storage("dst_stats", prevRoleStatsTex_[roleSlot])
						};
						if (runPass("td_v2_p2_copy_stats", staticGeom, Shaders::kPass2CopyCellStats, dcp, 2, nullptr, 0,
						            Detail::GroupsFor(3 * cw, 8), Detail::GroupsFor(3 * ch, 8), 8, 8))
						{
							hasPrevRoleStats_[roleSlot] = true;
							prevRoleStatsCw_[roleSlot] = cw;
							prevRoleStatsCh_[roleSlot] = ch;
							prevRoleStatsK_[roleSlot] = K;
							prevRoleStatsTimeSec_[roleSlot] = elapsedSec_;
							for (int i = 0; i < 3; ++i)
								prevRoleStatsRoles_[roleSlot][i] = (i < K) ? refSpecs[static_cast<size_t>(i)].refRole : -1;
						}
					}
				}
			}

			// ---- PASS 3A: Spatial-Only Weight Interpolation + 3-Sigma Huber Taper + Honest Output Limit (TD-U3) ----
			// Hardware-profiled RTX 3050 Ti optimal: separate p3_blend_bound (2,468 B default-OFF LDS = 100% SM occupancy!)
			// + p4_fused_apply_guard (6,856 B LDS when sameCleanRec = 4 WGs/SM!) — zero 22x22 halo blend duplication!
			const bool runSmoothGuard = cfg_.enableSmoothLayer4Guard && cfg_.ModifiesPixels() && !cfg_.realTimeLmOnly;
			{
				const bool enableDpbEnvClamp = cfg_.enableDpbDetailBankV2 && cfg_.enableDpbNeighborhoodEnvelopeClamp;
				const float uEnableDpbEnvClamp = enableDpbEnvClamp ? 1.0f : 0.0f;
				const bool needNbrClamp = cfg_.enableNeighborhoodSoftClamp || (enableDpbEnvClamp && p.anchoredCarryRefIdx >= 0);
				const bool needDerivedPxEdge = cfg_.enableRegionTailoring && !hasEdgeMapPlane;
				std::string bHdr = staticGeom + norm16Defines + phaseADefine;
				bHdr += VpvGpu::DefineInt("TD_COMPACT_BANDS", compactBands ? 1 : 0);
				bHdr += VpvGpu::DefineInt("TD_NEED_NBR_CLAMP", needNbrClamp ? 1 : 0);
				bHdr += VpvGpu::DefineInt("TD_NEED_DERIVED_PX_EDGE", needDerivedPxEdge ? 1 : 0);
				bHdr += VpvGpu::DefineInt("TD_ACTIVE_CORNER_HUBER_RENORM", cfg_.enableActiveCornerHuberRenorm ? 1 : 0);
				bHdr += VpvGpu::Define("TD_GAIN_LOW", gains.low);
				bHdr += VpvGpu::Define("TD_GAIN_MID", gains.mid);
				bHdr += VpvGpu::Define("TD_GAIN_FINE", gains.fine);
				bHdr += VpvGpu::Define("TD_A2_PEAK_MID_SQ", a2PeakMidSq);
				bHdr += VpvGpu::Define("TD_HUBER_KNEE_SQ", kHuberKneeSq);
				bHdr += VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVar);
				bHdr += VpvGpu::Define("TD_STEP_SCALE_MIN", kCellStepScaleMin);
				bHdr += VpvGpu::Define("TD_STEP_SCALE_MAX", maxAllowedStepScale);
				bHdr += Shaders::kCoreHelpers;
				if (compactBands)
					bHdr += Shaders::kHalfBandSamplerHelper;
				bHdr += Shaders::kPass3BlendHeader;

				pl_shader_var bv[29] = {
					VpvGpu::Var("u_k", &uK),
					VpvGpu::Var("u_ax0", &uAx0),
					VpvGpu::Var("u_ay0", &uAy0),
					VpvGpu::Var("u_ax1", &uAx1),
					VpvGpu::Var("u_ay1", &uAy1),
					VpvGpu::Var("u_hax0", &uHAx0),
					VpvGpu::Var("u_hay0", &uHAy0),
					VpvGpu::Var("u_hax1", &uHAx1),
					VpvGpu::Var("u_hay1", &uHAy1),
					VpvGpu::Var("u_bx0", &uBx0),
					VpvGpu::Var("u_by0", &uBy0),
					VpvGpu::Var("u_bx1", &uBx1),
					VpvGpu::Var("u_by1", &uBy1),
					VpvGpu::Var("u_xform_8x8", &uXform8x8),
					VpvGpu::Var("u_a2_valid", &uA2Valid),
					VpvGpu::Var("u_a2_total_var", &uA2TotalVar),
					VpvGpu::Var("u_enable_per_corner_huber", &uEnableHuber),
					VpvGpu::Var("u_cell_prior_has_step_scale", &uCellPriorHasStepScale),
					VpvGpu::Var("u_enable_edge_aware_upsample", &uEnableEdgeAwareUpsample),
					VpvGpu::Var("u_enable_nbr_soft_clamp", &uEnableNbrSoftClamp),
					VpvGpu::Var("u_enable_dpb_env_clamp", &uEnableDpbEnvClamp),
					VpvGpu::Var("u_anchor_ref_idx", &uAnchorRefIdx),
					VpvGpu::Var("u_pixel_bound_kappa", &uPixelBoundKappa),
					VpvGpu::Var("u_enable_joint_bound", &uEnableJointBound),
					VpvGpu::Var("u_enable_region_tailoring", &uEnableRegionTailoring),
					VpvGpu::Var("u_enable_region_deband", &uEnableRegionDeband),
					VpvGpu::Var("u_has_edge_map_plane", &uHasEdgeMapPlane),
					VpvGpu::Var("u_has_edge_map_cells", &uHasEdgeMapCells),
					VpvGpu::Var("u_realtime_lm_only", &uRealTimeLmOnly)
				};

				// M1/OPT: td_sh_mh & td_p3_clean_y are compiled out when OFF -> 2,468 B LDS = 100% SM occupancy!
				const size_t shmemP3a = (18u * 18u * ((needNbrClamp ? 2u : 0u) + (needDerivedPxEdge ? 1u : 0u)) +
				                         (compactBands ? 400u : 0u) + 27u * 8u + 1u) * sizeof(float);
				pl_tex deltaTarget = runDctPocs ? sc.deltaScratch : dstOutDelta;
				pl_tex edgeMapBind = hasEdgeMapPlane ? edgeMapTex : dummySampledTex_[0];
				pl_tex regionPriorsBind3 = hasEdgeMapCells ? regionPriorsTex : dummySampledTex_[1];
				const std::string p3aBody = Shaders::BuildPass3BlendAndBoundBody();
				bool ok3a = false;
				if (!compactBands)
				{
					pl_shader_desc db[11] = {
						VpvGpu::Sampled("cur_bands", sc.curBands),
						VpvGpu::Sampled("ref_bands_0", sc.refBands[0]),
						VpvGpu::Sampled("ref_bands_1", sc.refBands[1]),
						VpvGpu::Sampled("ref_bands_2", sc.refBands[2]),
						VpvGpu::Sampled("ref_flags", finalRefFlagsTex),
						VpvGpu::Sampled("cell_weights", sc.cellWeights),
						VpvGpu::Sampled("cell_diag_c", sc.cellDiagC),
						VpvGpu::Sampled("cell_prior", cellPriorTex),
						VpvGpu::Sampled("edge_map", edgeMapBind),
						VpvGpu::Sampled("region_priors", regionPriorsBind3),
						VpvGpu::Storage("delta_out", deltaTarget)
					};
					ok3a = runPass("td_v2_p3_blend_bound", bHdr, p3aBody.c_str(), db, 11, bv, 29, fullGx, fullGy, 16, 16, shmemP3a);
				}
				else
				{
					pl_shader_desc db[15] = {
						VpvGpu::Sampled("cur_bands_mh", sc.curBandsMH),
						VpvGpu::Sampled("cur_bands_ld3", sc.curBandsLD3),
						VpvGpu::Sampled("ref_bands_mh_0", sc.refBandsMH[0]),
						VpvGpu::Sampled("ref_bands_mh_1", sc.refBandsMH[1]),
						VpvGpu::Sampled("ref_bands_mh_2", sc.refBandsMH[2]),
						VpvGpu::Sampled("ref_bands_ld3_0", sc.refBandsLD3[0]),
						VpvGpu::Sampled("ref_bands_ld3_1", sc.refBandsLD3[1]),
						VpvGpu::Sampled("ref_bands_ld3_2", sc.refBandsLD3[2]),
						VpvGpu::Sampled("ref_flags", finalRefFlagsTex),
						VpvGpu::Sampled("cell_weights", sc.cellWeights),
						VpvGpu::Sampled("cell_diag_c", sc.cellDiagC),
						VpvGpu::Sampled("cell_prior", cellPriorTex),
						VpvGpu::Sampled("edge_map", edgeMapBind),
						VpvGpu::Sampled("region_priors", regionPriorsBind3),
						VpvGpu::Storage("delta_out", deltaTarget)
					};
					ok3a = runPass("td_v2_p3_blend_bound", bHdr, p3aBody.c_str(), db, 15, bv, 29, fullGx, fullGy, 16, 16, shmemP3a);
				}
				if (!ok3a)
				{
					resetCarryIfActive();
					return failCore("td_v2_p3_blend_bound dispatch failed", StandInKind::GpuDispatchFailed);
				}
			}

			// ---- PASS 3B: Optional Codec-Grid-Aligned 8x8 DCT-II STRICT/CELL POCS (strictly requires real P_B, TD-U3) ----
			if (runDctPocs)
			{
				const float uHasExplicitPb = 1.0f;

				std::string pHdr = staticGeom;
				pHdr += VpvGpu::DefineInt("TD_POCS_HAS_STEP_SCALE", 1);
				pHdr += VpvGpu::Define("TD_STEP_SCALE_MIN", kCellStepScaleMin);
				pHdr += VpvGpu::Define("TD_STEP_SCALE_MAX", maxAllowedStepScale);
				pHdr += Shaders::BuildDctBasisHeader();
				pHdr += Shaders::kCoreHelpers;
				pHdr += Shaders::kPass3bDctHeader;
				pl_shader_desc dp[7] = {
					VpvGpu::Sampled("delta_in", sc.deltaScratch),
					VpvGpu::Sampled("cur_clean", p.curCleanTex),
					VpvGpu::Sampled("pred_clean", p.codecModelPbTex),
					VpvGpu::Sampled("cell_focus", sc.cellFocus),
					VpvGpu::Sampled("ref_flags", finalRefFlagsTex),
					VpvGpu::Sampled("cell_prior", cellPriorTex),
					VpvGpu::Storage("delta_out", dstOutDelta)
				};
				pl_shader_var pv[11] = {
					VpvGpu::Var("u_bx0", &uBx0),
					VpvGpu::Var("u_by0", &uBy0),
					VpvGpu::Var("u_bx1", &uBx1),
					VpvGpu::Var("u_by1", &uBy1),
					VpvGpu::Var("u_pocs_iters", &uPocsIters),
					VpvGpu::Var("u_residual_mode", &uResidualMode),
					VpvGpu::Var("u_step_delta", &uStepDelta),
					VpvGpu::Var("u_deadzone_phi", &uDeadZonePhi),
					VpvGpu::Var("u_peak_code", &uPeakCode),
					VpvGpu::Var("u_has_explicit_pb", &uHasExplicitPb),
					VpvGpu::Var("u_cell_prior_has_step_scale", &uCellPriorHasStepScale)
				};
				const size_t shmemBytes = (5u * 64u) * sizeof(float);
				if (!runPass("td_v2_p3_dct_pocs", pHdr, Shaders::kPass3bDctPocs, dp, 7, pv, 11,
				             Detail::GroupsFor(w, 8), Detail::GroupsFor(h, 8), 8, 8, shmemBytes))
				{
					resetCarryIfActive();
					return failCore("td_v2_p3_dct_pocs dispatch failed", StandInKind::GpuDispatchFailed);
				}
			}

			// ---- PASS 4 (Speedup 4 + Speedup #4b + M1 + Fable L-3 + Pass 4 realTimeLmOnly): Fused Recompose + Layer-4 Guard ----
			const bool p4WriteOutClean = needOutClean && (dstOutClean != nullptr);
			const bool p4WriteCarryClean = !p.isPulldownRepeat && needCarryClean && (carryCleanTex_ != nullptr);
			pl_tex p4SmoothTex = (dstOutDelta == sc.deltaScratch && compactBands && !useNorm16Bands && arenaCurBandsMH != nullptr)
				? arenaCurBandsMH
				: sc.deltaScratch;
			if (cfg_.realTimeLmOnly)
			{
				// Pass 4 (Workstream 4 / Owner Option 4): H-band is untouched -> skip Layer-4 G_fine blur & smooth guard!
				std::string lmHdr = staticGeom;
				lmHdr += VpvGpu::DefineInt("TD_SAME_CLEAN_REC", sameCleanRec ? 1 : 0);
				lmHdr += VpvGpu::DefineInt("TD_P4_WRITE_OUT_CLEAN", p4WriteOutClean ? 1 : 0);
				lmHdr += VpvGpu::DefineInt("TD_P4_WRITE_CARRY_CLEAN", p4WriteCarryClean ? 1 : 0);
				lmHdr += Shaders::kCoreHelpers;
				lmHdr += Shaders::kPass4ApplyLmOnlyHeader;

				pl_shader_desc dlm[8] = {};
				int nDlm = 0;
				dlm[nDlm++] = VpvGpu::Sampled("rec_y", p.recYTex);
				if (!sameCleanRec)
					dlm[nDlm++] = VpvGpu::Sampled("cur_clean", p.curCleanTex);
				dlm[nDlm++] = VpvGpu::Sampled("delta_in", dstOutDelta);
				dlm[nDlm++] = VpvGpu::Sampled("cell_focus", sc.cellFocus);
				if (p4WriteOutClean)
					dlm[nDlm++] = VpvGpu::Storage("out_clean", dstOutClean);
				if (p4WriteCarryClean)
					dlm[nDlm++] = VpvGpu::Storage("carry_clean", carryCleanTex_);
				dlm[nDlm++] = VpvGpu::Storage("guard_cell", dstGuardCell);
				dlm[nDlm++] = VpvGpu::Storage("out_y", dstOutY);

				pl_shader_var vlm[6] = {
					VpvGpu::Var("u_ax0", &uAx0),
					VpvGpu::Var("u_ay0", &uAy0),
					VpvGpu::Var("u_ax1", &uAx1),
					VpvGpu::Var("u_ay1", &uAy1),
					VpvGpu::Var("u_shadow_mode", &uShadowMode),
					VpvGpu::Var("u_fade_keep", &uFadeKeep)
				};
				if (!runPass("td_v2_p4_apply_lm_only", lmHdr, Shaders::kPass4ApplyLmOnly,
				             dlm, nDlm, vlm, 6, cw, ch, 16, 16, 256u * sizeof(uint32_t)))
				{
					resetCarryIfActive();
					return failCore("td_v2_p4_apply_lm_only dispatch failed", StandInKind::GpuDispatchFailed);
				}
			}
			else
			{
				const float uSmoothGuard = runSmoothGuard ? 1.0f : 0.0f;
				pl_tex p4OutY = runSmoothGuard ? p4SmoothTex : dstOutY;
				const bool p4HasTdMaps = phaseAEarlyOut;

				std::string p4Hdr = staticGeom + phaseADefine;
				p4Hdr += VpvGpu::DefineInt("TD_SAME_CLEAN_REC", sameCleanRec ? 1 : 0);
				p4Hdr += VpvGpu::DefineInt("TD_P4_WRITE_OUT_CLEAN", p4WriteOutClean ? 1 : 0);
				p4Hdr += VpvGpu::DefineInt("TD_P4_WRITE_CARRY_CLEAN", p4WriteCarryClean ? 1 : 0);
				p4Hdr += VpvGpu::DefineInt("TD_P4_HAS_TD_MAPS", p4HasTdMaps ? 1 : 0);
				p4Hdr += Shaders::BuildFineTapHeader();
				p4Hdr += VpvGpu::Define("TD_GAIN_FINE", gains.fine);
				p4Hdr += VpvGpu::Define("TD_MIN_VAR_RETENTION", TdGuardPort::kMinVarianceRetention);
				p4Hdr += VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVar);
				p4Hdr += VpvGpu::Define("TD_HUBER_KNEE_SQ", kHuberKneeSq);
				p4Hdr += Shaders::kCoreHelpers;
				p4Hdr += Shaders::kPass4FusedApplyGuardHeader;

				pl_shader_desc d4[10] = {};
				int nD4 = 0;
				d4[nD4++] = VpvGpu::Sampled("rec_y", p.recYTex);
				d4[nD4++] = VpvGpu::Sampled("cur_clean", sameCleanRec ? sc.motionGate : p.curCleanTex);
				d4[nD4++] = VpvGpu::Sampled("delta_tex", dstOutDelta);
				d4[nD4++] = VpvGpu::Sampled("cell_prior", cellPriorTex);
				d4[nD4++] = VpvGpu::Sampled("cell_focus", sc.cellFocus);
				if (p4HasTdMaps)
					d4[nD4++] = VpvGpu::Sampled("td_maps_in", dstTdMaps);
				if (p4WriteOutClean)
					d4[nD4++] = VpvGpu::Storage("out_clean", dstOutClean);
				if (p4WriteCarryClean)
					d4[nD4++] = VpvGpu::Storage("carry_clean", carryCleanTex_);
				d4[nD4++] = VpvGpu::Storage("guard_cell", dstGuardCell);
				d4[nD4++] = VpvGpu::Storage("out_y", p4OutY);

				pl_shader_var v4[10] = {
					VpvGpu::Var("u_ax0", &uAx0),
					VpvGpu::Var("u_ay0", &uAy0),
					VpvGpu::Var("u_ax1", &uAx1),
					VpvGpu::Var("u_ay1", &uAy1),
					VpvGpu::Var("u_has_clean_split", &uHasCleanSplit),
					VpvGpu::Var("u_same_clean_rec", &uSameCleanRec),
					VpvGpu::Var("u_shadow_mode", &uShadowMode),
					VpvGpu::Var("u_fade_keep", &uFadeKeep),
					VpvGpu::Var("u_smooth_guard", &uSmoothGuard),
					VpvGpu::Var("u_skip_fine_in_bokeh", &uSkipFineInBokeh)
				};
				const size_t shmemP4 = ((sameCleanRec ? 2u : 3u) * fineTileDim * fineTileDim +
				                        (sameCleanRec ? 2u : 3u) * fineTileDim * 16u +
				                        (sameCleanRec ? 1u : 2u) * 256u + 512u + 3u) * sizeof(float);
				const std::string p4Body = Shaders::BuildPass4FusedApplyGuardBody();
				if (!runPass("td_v2_p4_fused_apply_guard", p4Hdr, p4Body.c_str(),
				             d4, nD4, v4, 10, cw, ch, 16, 16, shmemP4))
				{
					resetCarryIfActive();
					return failCore("td_v2_p4_fused_apply_guard dispatch failed", StandInKind::GpuDispatchFailed);
				}
			}

			if (runSmoothGuard)
			{
				std::string sgHdr = staticGeom + Shaders::kCoreHelpers + Shaders::kPass4SmoothGuardHeader;
				pl_shader_desc dsg[4] = {
					VpvGpu::Sampled("cand_fdiff", p4SmoothTex),
					VpvGpu::Sampled("guard_cell", dstGuardCell),
					VpvGpu::Sampled("cell_focus", sc.cellFocus),
					VpvGpu::Storage("out_y", dstOutY)
				};
				pl_shader_var vsg[4] = {
					VpvGpu::Var("u_ax0", &uAx0),
					VpvGpu::Var("u_ay0", &uAy0),
					VpvGpu::Var("u_ax1", &uAx1),
					VpvGpu::Var("u_ay1", &uAy1)
				};
				const size_t shmemSg = 10u * sizeof(float);
				if (!runPass("td_v2_p4b_smooth_guard", sgHdr, Shaders::kPass4SmoothGuardApply,
				             dsg, 4, vsg, 4, fullGx, fullGy, 16, 16, shmemSg))
				{
					resetCarryIfActive();
					return failCore("td_v2_p4b_smooth_guard dispatch failed", StandInKind::GpuDispatchFailed);
				}
			}

			// Update persistent carry tracking (strictly grain-free carryCleanTex_; M1: untouched on pulldown repeat!).
			if (p4WriteCarryClean)
			{
				hasCarry_ = true;
				carryW_ = w;
				carryH_ = h;
			}
			// UPG-BLKR-3 + Pass 3C: Progressive multi-keyframe grain-free Kalman bank update or clean peak re-anchor!
			// Frozen during active U7 fade; untouched on 3:2 pulldown repeats!
			const bool coreFadeActive = (p.fadeKeep > 0.0 && p.fadeKeep < 1.0);
			if (p.isConfirmedPeak && cfg_.enableAnchoredCarry)
			{
				if (coreFadeActive)
				{
					oc.fadeFrozenBank = true;
				}
				else if (!p.isPulldownRepeat && Detail::EnsureTex(gpu, anchorCleanTex_, w, h, fmtR32, true, true, false, false))
				{
					const bool canKalmanGpu = cfg_.enableDpbDetailBankV2 && cfg_.enableDpbKalmanAccum &&
						hasAnchor_ && anchorW_ == w && anchorH_ == h &&
						p.anchoredCarryRefIdx >= 0 && p.anchoredCarryRefIdx < K &&
						anchorPrecTex_[anchorPrecSlot_] != nullptr &&
						Detail::EnsureTex(gpu, anchorPrecTex_[1 - anchorPrecSlot_], cw, ch, fmtRG32, true, true, true, true);
					bool updatedOk = false;
					if (canKalmanGpu)
					{
						const int nextSlot = 1 - anchorPrecSlot_;
						const int maxAgeBank = cfg_.maxDpbBankAgeFrames > 0 ? cfg_.maxDpbBankAgeFrames : 4 * kContractBackRefs;
						const float uMaxBankPrec = (baseQuantVar > 1e-12)
							? static_cast<float>(static_cast<double>(maxAgeBank) / baseQuantVar)
							: 32.0f;
						std::string kHdr = staticGeom + norm16Defines;
						kHdr += VpvGpu::DefineInt("TD_COMPACT_BANDS", compactBands ? 1 : 0);
						kHdr += VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVar);
						kHdr += VpvGpu::Define("TD_ANCHOR_DRIFT_BAR_PX", kAnchorDriftBarPx);
						kHdr += Shaders::kCoreHelpers;
						pl_shader_var kv[10] = {
							VpvGpu::Var("u_anchor_ref_idx", &uAnchorRefIdx),
							VpvGpu::Var("u_ax0", &uAx0),
							VpvGpu::Var("u_ay0", &uAy0),
							VpvGpu::Var("u_ax1", &uAx1),
							VpvGpu::Var("u_ay1", &uAy1),
							VpvGpu::Var("u_hax0", &uHAx0),
							VpvGpu::Var("u_hay0", &uHAy0),
							VpvGpu::Var("u_hax1", &uHAx1),
							VpvGpu::Var("u_hay1", &uHAy1),
							VpvGpu::Var("u_max_bank_prec", &uMaxBankPrec)
						};
						pl_tex refAncTex = compactBands ? sc.refBandsMH[p.anchoredCarryRefIdx] : sc.refBands[p.anchoredCarryRefIdx];
						pl_shader_desc dk[10] = {
							VpvGpu::Sampled("cur_clean", dstOutClean),
							VpvGpu::Sampled(compactBands ? "ref_bands_mh_anc" : "ref_bands_anc", refAncTex),
							VpvGpu::Sampled("ref_flags", finalRefFlagsTex),
							VpvGpu::Sampled("anchor_prec_in", anchorPrecTex_[anchorPrecSlot_]),
							VpvGpu::Sampled("cell_drift", cellDriftBind),
							VpvGpu::Sampled("cell_weights", sc.cellWeights),
							VpvGpu::Sampled("cell_diag_c", sc.cellDiagC),
							VpvGpu::Sampled("cell_diag_flags", dstDiagFlags),
							VpvGpu::Sampled("motion_gate", sc.motionGate),
							VpvGpu::Storage("anchor_clean_out", anchorCleanTex_)
						};
						// Bind 2nd UAV anchor_prec_out (11 total descriptors: 9 SRVs <= 16, 2 UAVs <= 8).
						pl_shader_desc dkAll[11] = {
							dk[0], dk[1], dk[2], dk[3], dk[4], dk[5], dk[6], dk[7], dk[8], dk[9],
							VpvGpu::Storage("anchor_prec_out", anchorPrecTex_[nextSlot])
						};
						if (runPass("td_v2_p4_dpb_kalman_update", kHdr, Shaders::kPassDpbKalmanUpdate, dkAll, 11, kv, 10, fullGx, fullGy, 16, 16))
						{
							anchorPrecSlot_ = nextSlot;
							updatedOk = true;
							if (p.readbackCellDiag)
							{
								std::vector<float> precBuf(numCells * 2u, 0.0f);
								if (Detail::DownloadFloats(gpu, anchorPrecTex_[anchorPrecSlot_], precBuf.data()))
								{
									for (size_t ci = 0; ci < numCells; ++ci)
										if (precBuf[ci * 2u + 1u] > 0.5f) ++oc.dpbKalmanUpdatedCells;
								}
							}
						}
					}
					else
					{
						pl_shader_desc da[2] = {
							VpvGpu::Sampled("src_plane", dstOutClean),
							VpvGpu::Storage("dst_plane", anchorCleanTex_)
						};
						if (runPass("td_v2_p4_anchor_update", staticGeom, Shaders::kPassCopyPlaneR32, da, 2, nullptr, 0, fullGx, fullGy, 16, 16))
						{
							updatedOk = true;
							if (cfg_.enableDpbDetailBankV2 && cfg_.enableDpbKalmanAccum &&
							    Detail::EnsureTex(gpu, anchorPrecTex_[0], cw, ch, fmtRG32, true, true, true, true))
							{
								anchorPrecSlot_ = 0;
								std::string pHdr = staticGeom + VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVar) + Shaders::kCoreHelpers;
								float uHasCellU = 1.0f;
								pl_shader_var pv[1] = { VpvGpu::Var("u_has_cell_u", &uHasCellU) };
								pl_shader_desc dp[3] = {
									VpvGpu::Sampled("cell_weights", sc.cellWeights),
									VpvGpu::Sampled("cell_diag_c", sc.cellDiagC),
									VpvGpu::Storage("anchor_prec_out", anchorPrecTex_[0])
								};
								if (!runPass("td_v2_p4_dpb_init_prec", pHdr, Shaders::kPassDpbInitPrecision, dp, 3, pv, 1, cellGx8, cellGy8, 8, 8))
								{
									resetCarryIfActive();
									return failCore("td_v2_p4_dpb_init_prec dispatch failed", StandInKind::GpuDispatchFailed);
								}
							}
						}
					}
					if (updatedOk)
					{
						hasAnchor_ = true;
						anchorW_ = w;
						anchorH_ = h;
						anchorAgeFrames_ = 1;
						anchorHomography_ = AnchorHomographyAtReanchor(p.stepCameraHomography); // TD-ANCHOR-H
						anchorSourceTex_ = p.curCleanTex;
						// PROD-GPU-BUG-2: When re-anchoring at a confirmed peak without composed drift audit
						// (anchorDriftMode == 0), clear anchorBarredTex_[ancBarSlot_] to 0.0 for the new span!
						if (anchorDriftMode == 0 && anchorBarredTex_[ancBarSlot_] != nullptr)
							Detail::ClearTexZeroR32(gpu, anchorBarredTex_[ancBarSlot_], cw, ch);
					}
				}
			}
			else if (hasAnchor_ && !p.isPulldownRepeat)
			{
				++anchorAgeFrames_;
			}
			hasLastSeq_ = true;
			lastSeq_ = p.seq;
			oc.dispatches = dispatches;
			lastDispatchCount_ = dispatches;

			if (!p.readbackCellDiag)
			{
				// Fable M-9 + Speedup #2 + HIGH-3: Compact 3-texel (12-float = 48-byte) live GPU counter summary readback!
				// Texel (2,0).x counts exact post-motion/post-face/post-focus valid cells (td_maps kValidity > 0.5) for zero-copy coverage-adaptive K!
				bool summaryRead = false;
				const bool useAsyncCsum = phaseAEarlyOut && compactBands;
				const int writeCsumSlot = useAsyncCsum ? csumSlot_ : 0;
				const bool csumAllocOk = cfg_.enableGpuCounterSummary &&
					Detail::EnsureTex(gpu, counterSummaryTex_[writeCsumSlot], 3, 1, fmtRGBA32, true, true, false, true) &&
					(!useAsyncCsum || Detail::EnsureTex(gpu, counterSummaryTex_[1 - writeCsumSlot], 3, 1, fmtRGBA32, true, true, false, true));
				if (csumAllocOk)
				{
					const std::string csumHdr = staticGeom + Shaders::kPassCounterSummaryReduceHeader;
					pl_shader_desc dcs[6] = {
						VpvGpu::Sampled("cell_diag_flags", dstDiagFlags),
						VpvGpu::Sampled("guard_cell", dstGuardCell),
						VpvGpu::Sampled("warp_diag", dstWarpDiag),
						VpvGpu::Sampled("cell_focus", sc.cellFocus),
						VpvGpu::Sampled("td_maps", dstTdMaps),
						VpvGpu::Storage("counter_summary", counterSummaryTex_[writeCsumSlot])
					};
					const size_t shmemCs = (256u * 9u) * sizeof(float);
					if (runPass("td_v2_p5_counter_summary", csumHdr, Shaders::kPassCounterSummaryReduce,
					            dcs, 6, nullptr, 0, 1, 1, 16, 16, shmemCs))
					{
						oc.dispatches = dispatches;
						lastDispatchCount_ = dispatches;
						pl_tex readCsumTex = useAsyncCsum
							? (csumPrevReady_ ? counterSummaryTex_[1 - writeCsumSlot] : nullptr)
							: counterSummaryTex_[writeCsumSlot];
						if (useAsyncCsum)
						{
							csumSlot_ = 1 - writeCsumSlot;
							csumPrevReady_ = true;
						}
						float sBuf[12] = {};
						if (readCsumTex != nullptr && Detail::DownloadFloats(gpu, readCsumTex, sBuf))
						{
							oc.focusVetoCells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[0])));
							oc.nonFiniteCells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[1])));
							oc.guardViolationCells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[2])));
							oc.cellsLimited = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[3])));
							oc.singularCells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[4])));
							oc.singleRefA2Cells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[5])));
							oc.faceMaskedCells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[6])));
							oc.borderBilinearPixels = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[7])));
							const size_t activeValidCells = static_cast<size_t>(std::llround((std::max)(0.0f, sBuf[8])));
							summaryRead = true;
							if (numCells > 0)
							{
								lastActiveCellFraction_ = RampMath::Clamp01(
									static_cast<double>(activeValidCells) / static_cast<double>(numCells));
							}
							if (standIns != nullptr)
							{
								if (oc.nonFiniteCells > 0)
									standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine live summary: non-finite cell(s)");
								if (oc.singularCells > 0)
									standIns->Engage(StandInKind::SingularSolveClosure, "TdV2GpuEngine live summary: singular covariance cell(s)");
								if (oc.singleRefA2Cells > 0)
									standIns->Engage(StandInKind::SingleRefA1ToA2Fallback);
								if (oc.borderBilinearPixels > 0)
									standIns->Engage(StandInKind::BorderBilinearFallback);
								if (oc.cellsLimited > 0)
									standIns->Engage(StandInKind::TransformUnknownBound);
								if (oc.faceMaskedCells > 0)
									standIns->Engage(StandInKind::FaceNonRigidMask);
							}
						}
					}
				}

				// Zero-copy realtime path: engage ALL host-deterministic StandInRegistry tokens cleanly (Rule 4)!
				if (standIns != nullptr)
				{
					const bool hasActiveArea = !ar.Empty();
					// 1. Pass 4 always evaluates Layer-4 TdGuardPort on active cells when K > 0.
					if (K > 0 && hasActiveArea)
						standIns->Engage(StandInKind::GrainGuardW4c);

					// 2. Single-ref / role-unpartnered A1->A2 fallback (mirrors td_find_independent_a1_partner in Pass 2B 1:1).
					if (cfg_.estimator != VarianceEstimator::A2_RoundingCells && K > 0 && hasActiveArea)
					{
						bool anyRefLacksA1Partner = (K == 1);
						if (!anyRefLacksA1Partner)
						{
							const bool generalPartner = AnyNonLegacyRole(refSpecs);
							RefRole gRoles[kMaxGpuRefs] = {};
							int gSpans[kMaxGpuRefs] = {};
							for (int j = 0; j < K && j < kMaxGpuRefs; ++j)
							{
								gRoles[j] = static_cast<RefRole>(refSpecs[static_cast<size_t>(j)].refRole);
								gSpans[j] = refSpecs[static_cast<size_t>(j)].frameSpan;
							}
							for (int k = 0; k < K; ++k)
							{
								if (generalPartner)
								{
									// TD K: the generalised rule (TdV2RefSelector.h), as td_general_a1_partner in Pass 2B.
									if (GeneralA1Partner(gRoles, gSpans, (std::min)(K, kMaxGpuRefs), k, (1 << K) - 1) < 0)
									{
										anyRefLacksA1Partner = true;
										break;
									}
									continue;
								}
								const int myRole = refSpecs[static_cast<size_t>(k)].refRole;
								bool foundPartner = false;
								for (int j = 0; j < K; ++j)
								{
									if (j == k)
										continue;
									const int other = refSpecs[static_cast<size_t>(j)].refRole;
									// PROD-GPU-BUG-3: Canonical RefRole (0=PrevPeak, 1=NextPeak, 2=PrevPeak2, 3=Carry);
									// Carry (3) NEVER instruments another ref in A1!
									if (other == 3)
										continue;
									if ((myRole == 0 && (other == 1 || other == 2)) ||
									    (myRole == 1 && (other == 0 || other == 2)) ||
									    (myRole == 2 && (other == 1 || other == 0)) ||
									    (myRole == 3 && other == 1))
									{
										foundPartner = true;
										break;
									}
								}
								if (!foundPartner)
								{
									anyRefLacksA1Partner = true;
									break;
								}
							}
						}
						if (anyRefLacksA1Partner)
							standIns->Engage(StandInKind::SingleRefA1ToA2Fallback);
					}

					// 3. TransformUnknownBound: engaged when Pass 3B did not run OR when non-8-aligned remainder strips exist.
					const bool hasRemainderStrips =
						(bxStart > ar.x0) || (bxEnd < ar.x1) || (byStart > ar.y0) || (byEnd < ar.y1);
					if (hasActiveArea && (!runDctPocs || hasRemainderStrips))
						standIns->Engage(StandInKind::TransformUnknownBound);

					// 4. Pass-1 face / non-rigid mask visibility.
					if (p.faceMaskTex != nullptr || cpuFaceMaskedCount > 0)
						standIns->Engage(StandInKind::FaceNonRigidMask);

					// 5. Degenerate or non-finite P7 cameraHomography visibility (Rule 4 / SOTA8-HIGH-1).
					for (const ActiveRefSpec& rs : refSpecs)
					{
						if (!rs.cameraHomography.HasDegenerateProjection(ar.x0, ar.y0, ar.x1, ar.y1))
							continue;
						bool mayHaveCamera = rs.motion.cls.empty();
						for (RegionMotionClass c : rs.motion.cls)
							if (c == RegionMotionClass::Camera) { mayHaveCamera = true; break; }
						if (mayHaveCamera)
						{
							standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine degenerate or non-finite cameraHomography");
							break;
						}
					}
				}
				if (!summaryRead)
					oc.faceMaskedCells = cpuFaceMaskedCount;
				return true;
			}

			// Read back tiny cell-grid diagnostics & U19 TdMaps.
			oc.tdMaps.resize(numCells);
			oc.focusChangeCells.assign(numCells, 0u);
			std::vector<float> mapsBuf(numCells * 3u * 4u, 0.0f);
			std::vector<float> diagBuf(numCells * 4u, 0.0f);
			std::vector<float> guardBuf(numCells * 2u, 0.0f);
			std::vector<float> warpDiagBuf(numCells * 2u, 0.0f);
			if (!Detail::DownloadFloats(gpu, dstTdMaps, mapsBuf.data()) ||
			    !Detail::DownloadFloats(gpu, dstDiagFlags, diagBuf.data()) ||
			    !Detail::DownloadFloats(gpu, dstGuardCell, guardBuf.data()) ||
			    !Detail::DownloadFloats(gpu, dstWarpDiag, warpDiagBuf.data()))
			{
				resetCarryIfActive();
				return failCore("TdV2GpuEngine diagnostic download failed", StandInKind::GpuDispatchFailed);
			}

			bool anyGuardEvaluated = false;
			bool anyBoundEngaged = false;
			size_t activeTdMapCells = 0;
			for (int cy = 0; cy < ch; ++cy)
			{
				for (int cx = 0; cx < cw; ++cx)
				{
					const size_t cIdx = static_cast<size_t>(cy) * cw + cx;
					float packed[TdMapsView::kPlanes][4] = {};
					for (int pl = 0; pl < TdMapsView::kPlanes; ++pl)
					{
						const size_t row = static_cast<size_t>(pl * ch + cy);
						const size_t texel = row * static_cast<size_t>(cw) + static_cast<size_t>(cx);
						for (int c = 0; c < 4; ++c)
							packed[pl][c] = mapsBuf[texel * 4u + static_cast<size_t>(c)];
					}
					oc.tdMaps[cIdx] = TdMapsView::Unpack(packed);
					if (oc.tdMaps[cIdx].f[TdMapsView::kValidity] > 0.5f)
						++activeTdMapCells;

					if (diagBuf[cIdx * 4u + 0u] > 0.5f)
						++oc.focusVetoCells;
					// cell_diag_flags.x: 1 = focus change, 2 = defocused only (both > 0.5 = focus veto, unchanged).
					if (diagBuf[cIdx * 4u + 0u] > 0.5f && diagBuf[cIdx * 4u + 0u] < 1.5f)
						oc.focusChangeCells[cIdx] = 1u;
					const bool cellDiagNonFinite = (diagBuf[cIdx * 4u + 1u] > 0.5f);
					if (diagBuf[cIdx * 4u + 2u] > 0.5f)
						++oc.singularCells;
					const unsigned dfWBits = static_cast<unsigned>(Detail::NonNegRoundToSize(diagBuf[cIdx * 4u + 3u]));
					if ((dfWBits & 1u) != 0u)
						++oc.singleRefA2Cells;
					if ((dfWBits & 2u) != 0u)
						++oc.voterCarryVetoCells;

					const unsigned gFlags = static_cast<unsigned>(Detail::NonNegRoundToSize(guardBuf[cIdx * 2u + 1u]));
					if ((gFlags & 2u) != 0u)
						anyGuardEvaluated = true;
					if ((gFlags & 1u) != 0u && guardBuf[cIdx * 2u + 0u] > 0.0f)
						++oc.guardViolationCells;
					const bool cellGuardNonFinite = ((gFlags & 4u) != 0u);
					if ((gFlags & 8u) != 0u)
						anyBoundEngaged = true;

					oc.borderBilinearPixels += Detail::NonNegRoundToSize(warpDiagBuf[cIdx * 2u + 0u]);
					const unsigned wMask = static_cast<unsigned>(Detail::NonNegRoundToSize(warpDiagBuf[cIdx * 2u + 1u]));
					const bool cellRefNonFinite = ((wMask & 16u) != 0u);
					if ((wMask & 8u) != 0u)
						++oc.faceMaskedCells;

					// Unique-cell nonFiniteCells counting matching CPU TdV2ReferenceEngine::nonFiniteCellFlag 1:1.
					if (cellDiagNonFinite || cellGuardNonFinite || cellRefNonFinite)
						++oc.nonFiniteCells;
				}
			}

			if (numCells > 0)
				lastActiveCellFraction_ = RampMath::Clamp01(static_cast<double>(activeTdMapCells) / static_cast<double>(numCells));

			// Mirror all visible StandInRegistry engagements identically to TdV2ReferenceEngine.
			if (standIns != nullptr)
			{
				if (oc.borderBilinearPixels > 0)
					standIns->Engage(StandInKind::BorderBilinearFallback);
				if (oc.nonFiniteCells > 0)
					standIns->Engage(StandInKind::NonFiniteClosure, "TdV2GpuEngine GPU non-finite closure");
				if (oc.singularCells > 0)
					standIns->Engage(StandInKind::SingularSolveClosure, "TdV2GpuEngine singular covariance solve");
				if (oc.singleRefA2Cells > 0)
					standIns->Engage(StandInKind::SingleRefA1ToA2Fallback);
				if (anyGuardEvaluated)
					standIns->Engage(StandInKind::GrainGuardW4c);
				if (anyBoundEngaged)
					standIns->Engage(StandInKind::TransformUnknownBound);
				if (oc.faceMaskedCells > 0)
					standIns->Engage(StandInKind::FaceNonRigidMask);
				if (oc.voterCarryVetoCells > 0)
					standIns->Engage(StandInKind::VoterCarryVetoed, "TdV2GpuEngine Pass 3C L-band 2-vs-1 voter vetoed carry");
			}

			return true;
		}

		bool EnsurePrivateScratch(pl_gpu gpu, int w, int h, int wHalf, int hHalf, int cw, int ch, bool compactBands, bool useNorm16Bands,
		                          pl_fmt fmtR16, pl_fmt fmtR32, pl_fmt fmtBandRG, pl_fmt fmtRG32, pl_fmt fmtRGBA32, ScratchSet& out)
		{
			bool ok = Detail::EnsureTex(gpu, privWarpedVal_, w, h, fmtR32, true, true, false, false) &&
			          Detail::EnsureTex(gpu, privRefFlags_[0], w, h, fmtR16, true, true, false, false) &&
			          Detail::EnsureTex(gpu, privRefFlags_[1], w, h, fmtR16, true, true, false, false) &&
			          Detail::EnsureTex(gpu, privDeltaScratch_, w, h, fmtRG32, true, true, false, false) &&
			          (!useNorm16Bands || Detail::EnsureTex(gpu, privDeltaOutScratch_, w, h, fmtRG32, true, true, false, false)) &&
			          Detail::EnsureTex(gpu, privMotionGate_, 3 * cw, ch, fmtRGBA32, true, true, false, false) &&
			          Detail::EnsureTex(gpu, privCellWeights_, 3 * cw, ch, fmtRGBA32, true, true, false, false) &&
			          Detail::EnsureTex(gpu, privCellDiagC_, 3 * cw, ch, fmtRGBA32, true, true, false, false) &&
			          Detail::EnsureTex(gpu, privCellStats_, 3 * cw, 3 * ch, fmtRGBA32, true, true, false, false) &&
			          Detail::EnsureTex(gpu, privCellFocus_, cw, ch, fmtRGBA32, true, true, false, false);
			if (ok && compactBands)
			{
				// H7 + SC-06: FP32 RG32F by default, or 16-bit normalized integer RG16 in RealTime when sourceBits <= 12 (never FP16).
				ok = Detail::EnsureTex(gpu, privCurBandsMH_, w, h, fmtBandRG, true, true, false, false) &&
				     Detail::EnsureTex(gpu, privCurBandsLD3_, wHalf, hHalf, fmtBandRG, true, true, false, false) &&
				     Detail::EnsureTex(gpu, privBandHalfTmp_, wHalf, hHalf, fmtBandRG, true, true, false, false);
				for (int i = 0; i < kMaxGpuRefs && ok; ++i)
				{
					ok = Detail::EnsureTex(gpu, privRefBandsMH_[i], w, h, fmtBandRG, true, true, false, false) &&
					     Detail::EnsureTex(gpu, privRefBandsLD3_[i], wHalf, hHalf, fmtBandRG, true, true, false, false);
				}
			}
			else if (ok)
			{
				ok = Detail::EnsureTex(gpu, privCurBands_, w, h, fmtRGBA32, true, true, false, false) &&
				     Detail::EnsureTex(gpu, privBandTmpH_, w, h, fmtRGBA32, true, true, false, false);
				for (int i = 0; i < kMaxGpuRefs && ok; ++i)
					ok = Detail::EnsureTex(gpu, privRefBands_[i], w, h, fmtRGBA32, true, true, false, false);
			}
			if (!ok)
				return false;

			out.warpedVal = privWarpedVal_;
			out.refFlags[0] = privRefFlags_[0];
			out.refFlags[1] = privRefFlags_[1];
			out.deltaScratch = privDeltaScratch_;
			out.deltaOutScratch = useNorm16Bands ? privDeltaOutScratch_ : nullptr;
			out.motionGate = privMotionGate_;
			out.cellWeights = privCellWeights_;
			out.cellDiagC = privCellDiagC_;
			out.cellStats = privCellStats_;
			out.cellFocus = privCellFocus_;
			if (compactBands)
			{
				out.curBandsMH = privCurBandsMH_;
				out.curBandsLD3 = privCurBandsLD3_;
				out.bandHalfTmp = privBandHalfTmp_;
				for (int i = 0; i < kMaxGpuRefs; ++i)
				{
					out.refBandsMH[i] = privRefBandsMH_[i];
					out.refBandsLD3[i] = privRefBandsLD3_[i];
				}
			}
			else
			{
				out.curBands = privCurBands_;
				out.bandTmpH = privBandTmpH_;
				for (int i = 0; i < kMaxGpuRefs; ++i)
					out.refBands[i] = privRefBands_[i];
			}
			return true;
		}

	public:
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
			StandInRegistry* standIns = nullptr)
		{
			if (!gpu || !dp || !curBandsTex || !curCleanTex || !cellPriorTex || !outQualityCellsTex ||
			    w <= 0 || h <= 0 || !(PeakCodeForBits(sourceBits) > 0.0))
			{
				if (standIns != nullptr)
					standIns->Engage(StandInKind::GpuDispatchFailed, "ComputeQualityEvidenceGpu invalid inputs");
				return false;
			}
			const int cellPx = cfg_.cellPx > 0 ? cfg_.cellPx : kCanonicalBlockPx;
			const int cw = (w + cellPx - 1) / cellPx;
			const int ch = (h + cellPx - 1) / cellPx;
			const ActiveRect ar = active.Empty() ? ActiveRect::Full(w, h) : active.ClampedTo(w, h);
			if (ar.Empty() || outQualityCellsTex->params.w != cw || outQualityCellsTex->params.h != ch)
			{
				if (standIns != nullptr)
					standIns->Engage(StandInKind::GpuDispatchFailed, "ComputeQualityEvidenceGpu dimension mismatch");
				return false;
			}

			const BandWhiteNoiseGains gains = ComputeBandWhiteNoiseGains();
			const double depthScale = DepthScale(sourceBits);
			const double baseQuantVar = (depthScale * depthScale) / 12.0;
			const double s1 = VpUnit::BandFromBase::kSigmaFine;
			const double s2 = VpUnit::BandFromBase::kSigmaBase;
			const double eHRef = 2.0 * std::sqrt(0.5 * s1 * s1) - s1;
			const double eMRef = 2.0 * std::sqrt(0.5 * (s1 * s1 + s2 * s2)) - s1 - s2;
			const double naturalHM = (eMRef > kEngineNumFloor) ? (eHRef / eMRef) : 1.0;

			std::string hdr;
			hdr += VpvGpu::DefineInt("TD_W", w);
			hdr += VpvGpu::DefineInt("TD_H", h);
			hdr += VpvGpu::DefineInt("TD_CW", cw);
			hdr += VpvGpu::DefineInt("TD_CH", ch);
			hdr += VpvGpu::DefineInt("TD_CELL_PX", cellPx);
			hdr += VpvGpu::Define("TD_NUM_FLOOR", kEngineNumFloor);
			hdr += VpvGpu::Define("TD_GAIN_MID", gains.mid);
			hdr += VpvGpu::Define("TD_GAIN_FINE", gains.fine);
			hdr += VpvGpu::Define("TD_MID_TEX_FLOOR", 2.0 * gains.mid * baseQuantVar);
			hdr += VpvGpu::Define("TD_ACT_TEX_FLOOR", 2.0 * (gains.mid + gains.fine) * baseQuantVar);
			hdr += VpvGpu::Define("TD_NATURAL_HM_RATIO", naturalHM);
			hdr += VpvGpu::Define("TD_DEADZONE_STEP_SCALE", std::sqrt(3.0) / (1.0 - kDeadZonePhiInter));
			hdr += Shaders::BuildFineTapHeader();
			hdr += Shaders::kCoreHelpers;
			hdr += R"GLSL(
void td_hp_warp_axis(float v, out float outWW, out float outUU, out float outWU, out float outGG, out float outG0)
{
    float f = v - floor(v);
    vec4 w = td_cubic_weights(f);
    outWW = dot(w, w);
    int gLen = 2 * TD_RAD_FINE + 1;
    outGG = 0.0;
    for (int j = 0; j < gLen; ++j) { float gj = TD_TAP_FINE[j]; outGG += gj * gj; }
    outG0 = TD_TAP_FINE[TD_RAD_FINE];
    outUU = 0.0; outWU = 0.0;
    for (int m = -TD_RAD_FINE - 1; m <= TD_RAD_FINE + 2; ++m)
    {
        float u = 0.0;
        for (int i = 0; i < 4; ++i)
        {
            int idx = (m - (i - 1)) + TD_RAD_FINE;
            if (idx >= 0 && idx < gLen) u += w[i] * TD_TAP_FINE[idx];
        }
        outUU += u * u;
        if (m >= -1 && m <= 2) outWU += w[m + 1] * u;
    }
}
float td_fine_hp_warp_gain(vec2 mv)
{
    if (td_is_bad(mv.x) || td_is_bad(mv.y)) return 1.0;
    float wwX = 0.0, uuX = 0.0, wuX = 0.0, ggX = 0.0, g0X = 0.0;
    float wwY = 0.0, uuY = 0.0, wuY = 0.0, ggY = 0.0, g0Y = 0.0;
    td_hp_warp_axis(mv.x, wwX, uuX, wuX, ggX, g0X);
    td_hp_warp_axis(mv.y, wwY, uuY, wuY, ggY, g0Y);
    float den = 1.0 - 2.0 * g0X * g0Y + ggX * ggY;
    if (!(den > TD_NUM_FLOOR)) return clamp(wwX * wwY, 0.0, 1.0);
    float ratio = (wwX * wwY - 2.0 * wuX * wuY + uuX * uuY) / den;
    return td_is_bad(ratio) ? clamp(wwX * wwY, 0.0, 1.0) : clamp(ratio, 0.0, 1.0);
}
)GLSL";
			hdr += Shaders::kPassQualityEvidenceHeader;

			const bool hasPrev = (prevWarpedBandsTex != nullptr && motionVecTex != nullptr && motionMetaTex != nullptr);
			const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
			if (!fmtRGBA32 || !EnsureDummySampledTex(gpu, fmtRGBA32))
			{
				if (standIns != nullptr)
					standIns->Engage(StandInKind::GpuDispatchFailed, "ComputeQualityEvidenceGpu dummySampledTex alloc failed");
				return false;
			}
			float uAx0 = static_cast<float>(ar.x0), uAy0 = static_cast<float>(ar.y0);
			float uAx1 = static_cast<float>(ar.x1), uAy1 = static_cast<float>(ar.y1);
			float uHasPrev = hasPrev ? 1.0f : 0.0f;
			float uHalfLsb = static_cast<float>(kExactCopyHalfStep10Bit * depthScale);
			float uMinBandJump = static_cast<float>(1.5 * depthScale);
			float uMaxBandJump = static_cast<float>(PeakCodeForBits(sourceBits) / 16.0);

			// RED-BUG-3: Bind distinct 1x1 dummy textures when hasPrev == false (libplacebo forbids duplicate descriptor objects!).
			pl_shader_desc descs[7] = {
				VpvGpu::Sampled("cur_bands", curBandsTex),
				VpvGpu::Sampled("prev_bands", hasPrev ? prevWarpedBandsTex : dummySampledTex_[0]),
				VpvGpu::Sampled("cur_clean", curCleanTex),
				VpvGpu::Sampled("cell_prior", cellPriorTex),
				VpvGpu::Sampled("motion_vec", hasPrev ? motionVecTex : dummySampledTex_[1]),
				VpvGpu::Sampled("motion_meta", hasPrev ? motionMetaTex : dummySampledTex_[2]),
				VpvGpu::Storage("quality_cells", outQualityCellsTex)
			};
			pl_shader_var vars[8] = {
				VpvGpu::Var("u_ax0", &uAx0), VpvGpu::Var("u_ay0", &uAy0),
				VpvGpu::Var("u_ax1", &uAx1), VpvGpu::Var("u_ay1", &uAy1),
				VpvGpu::Var("u_has_prev_bands", &uHasPrev),
				VpvGpu::Var("u_half_lsb", &uHalfLsb),
				VpvGpu::Var("u_min_band_jump", &uMinBandJump),
				VpvGpu::Var("u_max_band_jump", &uMaxBandJump)
			};

			if (!VpvGpu::Pass(dp, "td_v2_quality_evidence", hdr, Shaders::kPassQualityEvidenceReduce,
			                  descs, 7, vars, 8, cw, ch, 8u * 256u * sizeof(float), 16, 16))
				return false;

			if (outSharpness != nullptr || outMeanGridFreeStep != nullptr)
			{
				std::vector<float> buf(static_cast<size_t>(cw) * static_cast<size_t>(ch) * 4u, 0.0f);
				if (!Detail::DownloadFloats(gpu, outQualityCellsTex, buf.data()))
					return false;
				std::vector<double> logRatios;
				std::vector<double> cellSteps;
				cellSteps.reserve(static_cast<size_t>(cw) * static_cast<size_t>(ch));
				for (size_t i = 0; i < static_cast<size_t>(cw) * static_cast<size_t>(ch); ++i)
				{
					const double eCur = buf[i * 4u + 0u];
					const double ePrv = buf[i * 4u + 1u];
					const double stp = buf[i * 4u + 2u];
					const int fl = static_cast<int>(std::lround(buf[i * 4u + 3u]));
					if ((fl & 4) != 0)
					{
						if (standIns != nullptr)
							standIns->Engage(StandInKind::NonFiniteClosure, "ComputeQualityEvidenceGpu non-finite cell");
						continue;
					}
					if (std::isfinite(stp) && stp >= 0.0)
						cellSteps.push_back(stp);
					if ((fl & 1) != 0 && eCur > kEngineNumFloor && ePrv > kEngineNumFloor)
					{
						const double lr = std::log(eCur / ePrv);
						if (std::isfinite(lr))
							logRatios.push_back(lr);
					}
				}
				// UPG-HIGH-4: Use exact RobustStats::Median matching CPU TdV2NonBlockStepEstimator::Measure!
				if (outMeanGridFreeStep != nullptr)
					*outMeanGridFreeStep = !cellSteps.empty()
						? RobustStats::Median(cellSteps, RobustStats::MedianRule::MeanOfMiddle)
						: 0.0;
				if (outSharpness != nullptr)
				{
					AlignedSharpnessSummary sum;
					sum.trustedCellCount = logRatios.size();
					if (!logRatios.empty())
					{
						sum.relativeSharpnessR = RobustStats::Median(logRatios, RobustStats::MedianRule::MeanOfMiddle);
						sum.valid = std::isfinite(sum.relativeSharpnessR);
					}
					*outSharpness = sum;
				}
			}
			return true;
		}

	private:
		void DestroyPrivateScratch(pl_gpu gpu)
		{
			if (!gpu)
				return;
			for (pl_tex* t : {
				&privCurBands_, &privRefBands_[0], &privRefBands_[1], &privRefBands_[2], &privBandTmpH_,
				&privCurBandsMH_, &privRefBandsMH_[0], &privRefBandsMH_[1], &privRefBandsMH_[2],
				&privCurBandsLD3_, &privRefBandsLD3_[0], &privRefBandsLD3_[1], &privRefBandsLD3_[2], &privBandHalfTmp_,
				&privWarpedVal_, &privRefFlags_[0], &privRefFlags_[1],
				&privDeltaScratch_, &privDeltaOutScratch_,
				&privMotionGate_, &privCellWeights_, &privCellDiagC_, &privCellStats_, &privCellFocus_ })
			{
				if (*t != nullptr)
					pl_tex_destroy(gpu, t);
			}
		}

		bool EnsureDummySampledTex(pl_gpu gpu, pl_fmt fmtRGBA32)
		{
			if (!gpu || !fmtRGBA32)
				return false;
			static const float kZero4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
			for (int i = 0; i < 4; ++i)
			{
				const bool wasNull = (dummySampledTex_[i] == nullptr);
				if (!Detail::EnsureTex(gpu, dummySampledTex_[i], 1, 1, fmtRGBA32, true, false, true, false))
					return false;
				if (wasNull && !Detail::UploadFloats(gpu, dummySampledTex_[i], kZero4))
					return false;
			}
			return true;
		}

		void RecordAnchorSampleSig(const TdV2Plane& plane)
		{
			anchorSampleSig_.clear();
			hasAnchorSampleSig_ = false;
			anchorSampleW_ = 0;
			anchorSampleH_ = 0;
			if (plane.Empty())
				return;
			const size_t n = plane.v.size();
			const size_t stride = (std::max<size_t>)(1u, n / 64u);
			anchorSampleSig_.reserve(65u);
			for (size_t i = 0; i < n; i += stride)
				anchorSampleSig_.push_back(plane.v[i]);
			anchorSampleW_ = plane.w;
			anchorSampleH_ = plane.h;
			hasAnchorSampleSig_ = !anchorSampleSig_.empty();
		}

		bool MatchesAnchorSampleSig(const TdV2Plane& plane) const
		{
			if (!hasAnchorSampleSig_ || plane.Empty() || plane.w != anchorSampleW_ || plane.h != anchorSampleH_)
				return false;
			const size_t n = plane.v.size();
			const size_t stride = (std::max<size_t>)(1u, n / 64u);
			size_t idx = 0;
			for (size_t i = 0; i < n && idx < anchorSampleSig_.size(); i += stride, ++idx)
			{
				if (!(std::fabs(plane.v[i] - anchorSampleSig_[idx]) <= 1e-6))
					return false;
			}
			return idx == anchorSampleSig_.size();
		}

		Config cfg_;
		bool hasCarry_ = false;
		int carryW_ = 0;
		int carryH_ = 0;
		bool hasAnchor_ = false;
		int anchorW_ = 0;
		int anchorH_ = 0;
		int anchorAgeFrames_ = 0;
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
		CoverageAdaptiveKState coverageAdaptiveState_;
		struct BandRingSlot
		{
			bool valid = false;
			uint64_t seq = 0;
			pl_tex srcTex = nullptr;
			int w = 0;
			int h = 0;
			ActiveRect active;
			bool compact = false;
			bool norm16 = false;
			uint64_t lruTick = 0;
			pl_tex fullTex = nullptr;
			pl_tex mhTex = nullptr;
			pl_tex ld3Tex = nullptr;
		};
		BandRingSlot bandRing_[3] = {};
		uint64_t bandRingTick_ = 0;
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
		pl_tex privDeltaOutScratch_ = nullptr;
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
		pl_tex outWarpDiagTex_ = nullptr;
		pl_tex outLumaCellWeightsTex_ = nullptr;
		pl_tex outLumaCellDiagCTex_ = nullptr;
		pl_tex outLumaMotionGateTex_ = nullptr;
		int lastLumaRefRoles_[3] = { 0, 1, 2 };
		int lastLumaActiveRefCount_ = 0;
		// TD-OPT-2: Step-0 harness per-cell export (3*cw x 2*ch RGBA32F), allocated only when exportCellDiagnostics is
		// requested (harness-only, never in a render loop, so it is not part of the governor budget).
		pl_tex diagExportTex_ = nullptr;

		// TD-U4 + M-9 + Speedup #2: Compact 3x2 EB prior, 3*cw x ch EB prep scratch, GPU rolling-median ring (2 x 32x6),
		// 2-slot counter summary ring, + optional 2-frame same-role stats snapshots.
		pl_tex ebPriorTex_ = nullptr;
		pl_tex ebPriorRawTex_ = nullptr;
		pl_tex ebScratchTex_ = nullptr;
		pl_tex ebHistTex_[2] = {};
		int ebHistSlot_ = 0;
		int ebHistWriteIdx_ = 0;
		bool ebHistResetPending_ = true;
		bool gpuEbHistoryWarm_ = false;
		pl_tex counterSummaryTex_[2] = {};
		int csumSlot_ = 0;
		bool csumPrevReady_ = false;
		double lastActiveCellFraction_ = -1.0;
		pl_tex prevRoleStatsTex_[3] = {};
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

		std::string lastError_;
		uint64_t failures_ = 0;
		int lastDispatchCount_ = 0;
		bool scratchShort_ = false;
	};

} // namespace Gpu
} // namespace TdV2
