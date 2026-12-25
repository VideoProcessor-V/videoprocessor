// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// repair/temporal_detail/host: the CONNECTION of temporal detail to the renderer host (Stage 4: live picture pass + P3 precompute).
// The renderer gets call sites only (NoteTemporalDetailHost in PlanEntrance, Stage::TemporalDetail in EntranceSegment, and Release
// at GpuReleased / PathwaySwitchOriginal); every decision lives here.
//
// What it does, per picture, ONLY for temporal_detail = shadow | on outside the Original pathway:
//   * HORIZON & DEMAND: steps UnifiedHorizonLadder (H0..H4), drives AheadDeclared() from UnifiedHorizonLadder::ActiveLeadE(),
//     syncs HorizonDecision::fallback via SyncFallback, and registers one raising external demand (P15, P16, focus map, face mask
//     only while face_detect is on, plus TD's camera consumer). VectorDemand::Consumer::TemporalDetail is driven by WantsVectors().
//   * SPARE PRE-COMPUTE (P3): registers TdV2SliceWork on SpareHost when ActiveLeadE() > 0 in shadow | on, pre-computing queued
//     P13 future reference luma band splits via TdV2GpuEngine::PrecomputeBandRingFrame under VramGovernor (kUserTemporalDetail).
//   * PICTURE PASS (EntranceSegment Stage::TemporalDetail, order 75, pre-deband):
//     - temporal_detail = off or OriginalPathway: ZERO TD GPU allocations, ZERO shader dispatches, ZERO pixel changes, ZERO P3 ahead work.
//     - temporal_detail = shadow: runs telemetry / pre-compute / shadow analysis without altering displayed output pixels.
//     - temporal_detail = on: runs live TdV2GpuEngine (luma) + TdV2ChromaGpuEngine (lean chroma reuse) + TdV2GpuLateCarryController (H4).
//
// Render thread only (the demand is any-thread safe; the readers and GPU passes run on the render thread). C++14.
#pragma once

#include <VP-V/core/AheadCeiling.h>
#include <VP-V/core/DelayBudget.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/QueueWindow.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternRecord.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidence.h>
#include <VP-V/modules/motion/estimation/VectorEngineInterface.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2FrameRoleInput.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Scheduler.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Settings.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2SharedProducts.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/renderer.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace FastObjects { struct FastObjectTrackSet; }

struct ID3D11Texture2D;

namespace TdV2
{
	// F26: P10 shared grain-split bit-depth rescale policy (mirrors VpDebander.cpp:1846-1884).
	// Returns the exact multiplier converting a matched P10 split's code domain into TD's native
	// sourceBits code domain (1.0 on exact codeUnit match; std::ldexp(1.0, sourceBits - 10) ==
	// GrainSplit::DepthScale(sourceBits) on Q6 LaneSlot 8/12-bit limited-range UNORM luma reuse;
	// 0.0 when ineligible).
	struct P10LumaReuseDecision
	{
		bool accepted = false;
		bool depthRescaled = false;
		double p10CodeScale = 1.0;
	};

	inline bool IsQ6DepthRescaleLayoutEligible(
		int sourceBits,
		bool isUnorm1,
		int compDepth,
		int sampleDepth,
		int bitShift,
		bool isFullRange,
		bool hasActiveCrop) noexcept
	{
		if (!isUnorm1 || isFullRange || hasActiveCrop)
			return false;
		return (sourceBits == 12 && compDepth == 16 && sampleDepth == 16 && bitShift == 4) ||
			(sourceBits == 8 && ((compDepth == 16 && sampleDepth == 16 && bitShift == 8) ||
				(compDepth == 8 && sampleDepth == 8 && bitShift == 0)));
	}

	inline P10LumaReuseDecision ResolveP10CodeScale(
		bool exactFit,
		bool isLaneSlot,
		bool floatCompact,
		int sourceBits,
		double tdCodeUnit,
		double p10CodeUnit,
		bool isUnorm1,
		int compDepth,
		int sampleDepth,
		int bitShift,
		bool isFullRange,
		bool hasActiveCrop,
		bool q6FrameFits) noexcept
	{
		P10LumaReuseDecision d;
		if (floatCompact || !(tdCodeUnit > 0.0) || !(p10CodeUnit > 0.0))
			return d;
		if (exactFit)
		{
			d.accepted = true;
			d.depthRescaled = false;
			d.p10CodeScale = 1.0;
			return d;
		}
		constexpr double kLaneQ6CodeUnit = 64.0 / 65535.0;
		const bool layoutOk = IsQ6DepthRescaleLayoutEligible(
			sourceBits, isUnorm1, compDepth, sampleDepth, bitShift, isFullRange, hasActiveCrop);
		if (isLaneSlot && layoutOk && q6FrameFits &&
			std::fabs(p10CodeUnit - kLaneQ6CodeUnit) <= 1e-12)
		{
			d.accepted = true;
			d.depthRescaled = true;
			d.p10CodeScale = std::ldexp(1.0, sourceBits - 10);
			return d;
		}
		return d;
	}

	// What one picture of the read path hands to the picture pass: the CPU fields of GpuFrameInput, never pixels.
	struct TdHostFrameInput
	{
		uint64_t seq = 0;
		int width = 0;
		int height = 0;
		int sourceWidth = 0;
		int sourceHeight = 0;
		int activeWidth = 0;
		int activeHeight = 0;
		float cropOriginX = 0.0f;
		float cropOriginY = 0.0f;
		TdCellGrid grid;                 // TD cells of this frame (16-px cells derived from full source raster)
		FrameRoleInput role;             // P15: role, confirmed peak, provisional, produced
		CodingGridSummary codingGrid;    // P16 (valid = the shared summary was present)
		bool hasStepPrior = false;       // true when P16 carries a positive quantisation step estimate
		double estimatedStepDelta = 0.0;
		double forensicStep10 = 1.0;     // M4-08: 10-bit normalized P15 QuantStepCodes() for sourceBits rescaling
		int p16SourceBits = 0;           // M4-08: P16 sourceBits (0 when P16 absent; rescaled by live frame sourceBits)
		bool hasFaceMask = false;
		CellMask faceMask;               // GpuFrameInput::faceMask (non-zero = masked)
		bool hasFocus = false;
		CellMask focusChange;            // GpuFrameInput::explicitFocusChangeCells
		std::vector<double> inFocusConf; // Milestone 2B: GpuFrameInput::p11FocusConfidence (conservative min in [0, 1] from kFocusMap)
		bool hasFastObjectMask = false;
		CellMask fastObjectMask;         // Wave B: GpuFrameInput::fastObjectMask (dilated ball + swept trail protection)
		bool sceneCut = false;           // PROD-18: cached cut signal from Frame
		const std::vector<uint8_t>* FaceMaskCells() const { return hasFaceMask ? &faceMask.cells : nullptr; }
		const std::vector<uint8_t>* FocusChangeCells() const { return hasFocus ? &focusChange.cells : nullptr; }
		const std::vector<double>* InFocusConfCells() const { return (hasFocus && inFocusConf.size() == grid.Cells()) ? &inFocusConf : nullptr; }
		const std::vector<uint8_t>* FastObjectMaskCells() const { return hasFastObjectMask ? &fastObjectMask.cells : nullptr; }
	};

	// Standalone active-crop -> target cell-grid remap helpers (direct unit-test API; live host path uses single-authority full-plane grid).
	std::vector<uint8_t> RemapCellMaskToTargetGrid(
		const std::vector<uint8_t>& activeMask,
		const TdCellGrid& activeGrid,
		int activeWidth,
		int activeHeight,
		float cropOriginX,
		float cropOriginY,
		int targetCellsW,
		int targetCellsH,
		int targetCellPx,
		double factorX,
		double factorY);

	std::vector<double> RemapFocusConfToTargetGrid(
		const std::vector<double>& activeConf,
		const TdCellGrid& activeGrid,
		int activeWidth,
		int activeHeight,
		float cropOriginX,
		float cropOriginY,
		int targetCellsW,
		int targetCellsH,
		int targetCellPx,
		double factorX,
		double factorY);

	// The shared products of one frame as bytes / records (what the renderer's memo and registries hold). Injectable: tests feed synthetic ones.
	class ITdSharedProducts
	{
	public:
		virtual ~ITdSharedProducts() = default;
		// The P15 record of `seq` (P15, else the causal P15c with causal = true); false = none.
		virtual bool ReadP15(uint64_t seq, QualityPattern::Record& rec, bool& causal) = 0;
		// The P16 CPU summary entry of exactly `seq`; false = not published.
		virtual bool ReadP16(uint64_t seq, VpUnit::CodingEvidence::SummaryEntry& entry) = 0;
		virtual bool ReadFocus(uint64_t seq, std::vector<uint8_t>& bytes) = 0;
		// Optional: full source raster dimensions of the acquired kFocusMap payload (false = unknown).
		virtual bool ReadFocusRaster(uint64_t /*seq*/, int& /*width*/, int& /*height*/) { return false; }
		virtual bool ReadFace(uint64_t seq, std::vector<uint8_t>& bytes) = 0;
		// Optional: full source raster dimensions of the acquired kFaceMask payload (false = unknown).
		virtual bool ReadFaceRaster(uint64_t /*seq*/, int& /*width*/, int& /*height*/) { return false; }
	};

	// The production reader: the renderer's memo (through the skeleton's IExternalDemand::MemoFor) and the P16 SummaryRegistry.
	class SkeletonTdProducts : public ITdSharedProducts
	{
	public:
		SkeletonTdProducts(Vpv::Skeleton::IExternalDemand* demand, const void* host) : demand_(demand), host_(host) {}
		bool ReadP15(uint64_t seq, QualityPattern::Record& rec, bool& causal) override;
		bool ReadP16(uint64_t seq, VpUnit::CodingEvidence::SummaryEntry& entry) override;
		bool ReadFocus(uint64_t seq, std::vector<uint8_t>& bytes) override;
		bool ReadFocusRaster(uint64_t seq, int& width, int& height) override;
		bool ReadFace(uint64_t seq, std::vector<uint8_t>& bytes) override;
		bool ReadFaceRaster(uint64_t seq, int& width, int& height) override;
	private:
		bool AcquireBytes(VpSkeleton::ProductId id, uint64_t seq, std::vector<uint8_t>& out, size_t minBytes,
			uint32_t* outWidth = nullptr, uint32_t* outHeight = nullptr);
		Vpv::Skeleton::IExternalDemand* demand_;
		const void* host_;
		uint64_t lastFocusSeq_ = 0;
		int lastFocusW_ = 0;
		int lastFocusH_ = 0;
		uint64_t lastFaceSeq_ = 0;
		int lastFaceW_ = 0;
		int lastFaceH_ = 0;
	};

	class TdHostConnection
	{
	public:
		// The consumer id of the unit's raising demand ("TD").
		static constexpr uint16_t kConsumerId = 0x5444u;

		struct Frame
		{
			const VpvRenderer::Fields* settings = nullptr;
			bool originalPathway = false;
			const void* host = nullptr;        // the renderer host key (the skeleton's per-host key)
			uint64_t seq = 0;                  // the source sequence of this picture
			int width = 0;                     // the delivered / active raster of this picture (never a fixed size)
			int height = 0;
			int sourceWidth = 0;               // optional full uncropped source luma raster (0 = derive from product / width)
			int sourceHeight = 0;
			float cropOriginX = 0.0f;          // optional active crop top-left X in full source px (0 = uncropped)
			float cropOriginY = 0.0f;          // optional active crop top-left Y in full source px (0 = uncropped)
			int64_t timeUs = 0;
			Vpv::Skeleton::IExternalDemand* demand = nullptr;   // null = Vpv::Skeleton::Demand()
			ITdSharedProducts* products = nullptr;              // null = SkeletonTdProducts over `demand`
			// OD:1125: optional TD look-ahead depth override (0 = inherit from settings via ToTdV2RuntimeSettings,
			// which defaults to DelayBudget::kDesignDepth; non-zero clamps to DelayBudget::kDesignDepth or VpSkeleton::kAheadCeiling).
			int lookaheadFrames = 0;
			double rebaseFactorX = 1.0;        // planned horizontal SourceRebase factor (1.0 = un-rebased)
			double rebaseFactorY = 1.0;        // planned vertical SourceRebase factor (1.0 = un-rebased)
			// Optional queue window board override (null = query demand->WindowBoardOf(host)).
			const VpSkeleton::QueueWindowBoard* windowBoard = nullptr;
			const FastObjects::FastObjectTrackSet* fastObjects = nullptr;   // Wave B: optional live fast-object tracks (null when off)
			std::function<bool(uint64_t, FastObjects::FastObjectTrackSet&)> fastObjectsForSeq;   // FO-03: per-sequence fast-object lookup (Frame B EntranceOnce)
			ID3D11Texture2D* fastObjectMaskD3dTex = nullptr;                // Wave-2 Step 5B: shared 240x135 R8_UNORM GPU swept corridor mask
			const CellMotionField* motion = nullptr;                        // Optional CPU t -> t-1 CellMotionField fallback (M4-01)
			const CellMotionField* prevMotion = nullptr;                    // Optional CPU t -> t-1 CellMotionField fallback
			const CellMotionField* nextMotion = nullptr;                    // Optional CPU t -> t+1 CellMotionField fallback
			// Wave B (T-A3): true in Games mode with td_games_mode=true (backward-only; declares 0 ahead demand).
			bool backwardOnly = false;
			// Stage 4: live picture-pass & UnifiedHorizonLadder inputs.
			bool picturePassConnected = true;
			VpSkeleton::Admission::LatencyMode latencyMode = VpSkeleton::Admission::LatencyMode::Standard;
			bool hasLatencyModeOverride = false;
			bool tdGamesMode = false;
			bool spareBudgetShort = false;
			bool farthestDerivativeMissing = false;
			bool renderHeadroomAllowsAssist = true;
			bool renderBudgetExceeded = false;
			bool sceneCut = false;
			bool repeatOfPrevious = false;
			bool rebaseActive = false;
			bool rebaseScaled = false;
			std::function<void(const FallbackCatalog::Decision&)> syncFallback;
		};

		TdHostConnection();
		TdHostConnection(const TdHostConnection&) = delete;
		TdHostConnection& operator=(const TdHostConnection&) = delete;
		~TdHostConnection();

		// Per picture. Returns at its first statement for temporal_detail off / Original while nothing is declared.
		void OnFrame(const Frame& f)
		{
			if (!active_.load(std::memory_order_relaxed) && IsOffOrOriginal(f))
				return;
			OnFrameLive(f);
		}

		// Withdraws the demand, unregisters P3 spare precompute, releases GPU resources & VramUsers, and forgets the frame. Idempotent.
		void Release(pl_gpu gpu = nullptr);
		// Releases GPU textures / arena / VramUsers only (Stage 3 post-worker GPU release / idle reclaim). Idempotent.
		void ReleaseGpu(pl_gpu gpu);
		// Flushes recurrent carry, anchor, lateCarry, and bandRing history on seek / motion invalidate / rebase factor change.
		void ForgetHistory();
		// SettingsApplied seam (paused / idle switches): withdraws demand and releases TdProducts & GPU resources immediately
		// when temporal_detail switches to off or Original, even if no further frames arrive. Idempotent.
		void OnSettingsApplied(const VpvRenderer::Fields* settings, bool originalPathway, pl_gpu gpu = nullptr);

		// Stage 4: attaches live GPU runtime for shadow | on outside Original, arms SpareHost P3 PrecomputeBandRingFrame
		// when UnifiedHorizonLadder::ActiveLeadE() > 0, and executes non-mutating shadow GPU telemetry in Mode::Shadow.
		void ArmRenderContext(
			pl_gpu gpu,
			pl_dispatch dispatch,
			const pl_frame& renderImage,
			VpMotion::IVectorEngine* vectorEngine,
			double sourceRateHz,
			bool discontinuity,
			const std::function<void(const FallbackCatalog::Decision&)>& syncFallback)
		{
			ArmRenderContext(gpu, dispatch, renderImage, vectorEngine, sourceRateHz, discontinuity,
				syncFallback, rebaseActive_ || lastRebaseScaled_);
		}
		void ArmRenderContext(
			pl_gpu gpu,
			pl_dispatch dispatch,
			const pl_frame& renderImage,
			VpMotion::IVectorEngine* vectorEngine,
			double sourceRateHz,
			bool discontinuity,
			const std::function<void(const FallbackCatalog::Decision&)>& syncFallback,
			bool rebaseActive);

		// Stage 4: live picture pass in EntranceSegment (Stage::TemporalDetail, order 75, pre-deband).
		// Strictly passes through untouched (returns false, result = source) when off, Original, or shadow.
		bool ApplyEntrancePicturePass(
			pl_gpu gpu,
			pl_dispatch dispatch,
			const pl_frame& source,
			pl_frame& result,
			uint64_t seq,
			double factorX,
			double factorY,
			int outSlot,
			bool cadenceRepeat,
			bool perPictureOnly,
			const std::function<void(const FallbackCatalog::Decision&)>& syncFallback);

		bool HasProcessedMainHistory(uint64_t seq) const { return hasMainHistorySeq_ && lastMainHistorySeq_ == seq; }
		bool HasProcessedSequence(uint64_t seq) const { return HasProcessedMainHistory(seq); }
		bool TryBindCachedMainOutput(uint64_t seq, pl_frame& ioFrame) const;
		bool Active() const { return active_.load(std::memory_order_relaxed); }
		Mode CurrentMode() const { return mode_; }
		TdTier EffectiveTier() const noexcept { return effectiveTier_; }
		bool PicturePassConnected() const { return picturePassConnected_; }
		bool HoldsGpuResources() const;
		bool HasUnretiredGpu() const noexcept;
		uint64_t AllocatedGpuBytes() const;
		uint64_t LastDispatches() const;
		uint64_t SparePrecomputeRuns() const;
		uint64_t LastBandRingHits() const noexcept;
		uint64_t LastBandRingMisses() const noexcept;
		uint64_t LastActiveRefs() const noexcept;
		bool LastLateCarryApplied() const noexcept;
		uint64_t EpochSignature() const;
		// True while temporal detail wants motion vectors (BuildVectorDemandInput: VectorDemand::Consumer::TemporalDetail).
		bool WantsVectors() const { return active_.load(std::memory_order_relaxed); }
		uint16_t AheadDeclared() const { return aheadDeclared_; }
		int UsableLeadE() const { return usableLeadE_; }
		int ActiveHorizonLeadE() const { return horizonLadder_.ActiveLeadE(); }
		const HorizonDecision& LastHorizonDecision() const { return horizonDecision_; }
		const TdHostFrameInput& LastInput() const { return input_; }
		const LiveTdProductSnapshot& Snapshot() const { return snapshot_; }
		const StandInRegistry& StandIns() const { return standIns_; }
		// The Ctrl+I / Config line ("" while off). Render thread only; any other thread (the status getter) uses StatusShown().
		const std::string& StatusLine() const { return status_; }
		// The same line, copied under a lock: safe from any thread. "" while off, on the Original pathway and after Release.
		std::string StatusShown() const
		{
			std::lock_guard<std::mutex> lock(statusMutex_);
			return statusShown_;
		}
		bool FaceDeclared() const { return faceDeclared_; }
		unsigned long long DemandDeclarations() const { return declarations_; }
		void SetOmitChromaArenaReserveForTest(bool omit) noexcept { omitChromaArenaForTest_ = omit; }

		// Public helper so CoreSegments::UpdatePipelineSlots shares the exact same repair.temporal_detail slot-off token check.
		static bool HasTemporalDetailSlotOff(const VpvRenderer::Fields* settings);

	private:
		struct LiveGpuRuntime;

		static bool IsOffOrOriginal(const Frame& f)
		{
			return f.originalPathway || f.settings == nullptr || f.settings->temporalDetail == "off" ||
				HasTemporalDetailSlotOff(f.settings);
		}
		void OnFrameLive(const Frame& f);
		void EnsureDemand(const Frame& f, Vpv::Skeleton::IExternalDemand* demand, bool faceWanted, uint16_t requestedAhead);
		void Withdraw();
		void UnregisterSpareWork();
		void ReadProducts(const Frame& f, Vpv::Skeleton::IExternalDemand* demand, bool faceWanted, const TdV2RuntimeSettings& rs);
		void RebuildStatusString();
		uint8_t DeclaredFullTierForMode() const noexcept;
		TdTier ResolveEffectiveOverloadTier(Vpv::Skeleton::IExternalDemand* demand, uint8_t fullTier);
		const void* EffectiveHostKey() const noexcept { return declaredHost_ != nullptr ? declaredHost_ : snapshotHostKey_; }
		const void* CurrentSnapshotHostKey() const noexcept
		{
			const void* h = EffectiveHostKey();
			return h != nullptr ? h : static_cast<const void*>(this);
		}
		void UpdateSnapshotHostKey(const void* nextHost);
		void PublishHostLiveSnapshot(const TdProducts::Snapshot& snap);
		void ClearPublishedLiveSnapshots();
		void SyncProductFallback(const std::function<void(const FallbackCatalog::Decision&)>& syncFallback) const;

		std::atomic<bool> active_{ false };   // written by the render thread; WantsVectors may be read from any
		Mode mode_ = Mode::Off;
		TdTier effectiveTier_ = TdTier::Full;
		double lastDeclaredSliceMs_ = 0.0;
		bool picturePassConnected_ = true;
		const void* declaredHost_ = nullptr;
		const void* snapshotHostKey_ = nullptr;
		const void* lastPublishedSnapshotKey_ = nullptr;
		Vpv::Skeleton::IExternalDemand* declaredDemand_ = nullptr;
		ITdSharedProducts* declaredProducts_ = nullptr;
		bool demandInjected_ = false;   // declaredDemand_ was handed in (tests): Withdraw uses it, not the global slot
		bool faceDeclared_ = false;
		uint16_t aheadDeclared_ = 0;
		int usableLeadE_ = 0;
		uint64_t declaredErasures_ = 0;
		unsigned long long declarations_ = 0;
		UnifiedHorizonLadder horizonLadder_;
		HorizonDecision horizonDecision_;
		bool horizonInitialized_ = false;
		bool horizonStepped_ = false;
		int lastConfiguredTargetLeadE_ = -1;
		VpSkeleton::Admission::LatencyMode lastLatencyMode_ = VpSkeleton::Admission::LatencyMode::Standard;
		bool lastTdGamesMode_ = false;
		bool liveSpareShortfall_ = false;
		bool liveFarthestMissing_ = false;
		TdV2RuntimeSettings lastRuntimeSettings_;
		Config lastConfig_;
		double lastSourceHz_ = kDefaultSourceHz;
		double lastRebaseFactorX_ = 1.0;
		double lastRebaseFactorY_ = 1.0;
		bool rebaseActive_ = false;
		bool lastRebaseScaled_ = false;
		uint64_t renderFrameGen_ = 0;
		bool hasOnFrameRenderGen_ = false;
		uint64_t ResolveActiveRenderKey() noexcept;
		int lastDeliveredW_ = 0;
		int lastDeliveredH_ = 0;
		int lastSourceW_ = 0;
		int lastSourceH_ = 0;
		float lastCropOriginX_ = 0.0f;
		float lastCropOriginY_ = 0.0f;
		bool lastFaceWanted_ = false;
		const CellMotionField* lastPrevCpuMotion_ = nullptr;
		const CellMotionField* lastNextCpuMotion_ = nullptr;
		LiveTdProductInputs lastProductInputs_;
		std::string productStatusTail_;
		std::string livePictureSummary_;
		std::string aheadBoundBy_;
		TdHostFrameInput input_;
		ID3D11Texture2D* lastFoMaskD3dTex_ = nullptr;
		std::function<bool(uint64_t, FastObjects::FastObjectTrackSet&)> lastFastObjectsForSeq_;
		LiveTdProductSnapshot snapshot_;
		StandInRegistry standIns_;
		std::string status_;
		mutable std::mutex statusMutex_;
		std::string statusShown_;   // status_ as last published for other threads (under statusMutex_)
		uint64_t lastMainHistorySeq_ = 0;
		bool hasMainHistorySeq_ = false;
		int lastMainOutPlanes_ = 0;
		bool omitChromaArenaForTest_ = false;
		bool vramShedFallbackEngaged_ = false;
		bool lastPassRanWithCamCheck_ = false;
		bool lastPassPrevCamValid_ = false;
		bool lastPassNextCamValid_ = false;
		bool lastPassWantedNextCam_ = false;
		bool lastChromaPrevCamValid_ = false;
		bool lastChromaNextCamValid_ = false;
		std::unique_ptr<LiveGpuRuntime> gpu_;
		std::unique_ptr<LiveGpuRuntime> retiredGpu_;
		void PublishStatus();
	};
}
