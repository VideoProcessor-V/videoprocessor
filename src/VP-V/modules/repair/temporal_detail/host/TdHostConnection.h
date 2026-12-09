// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// repair/temporal_detail/host: the CONNECTION of temporal detail to the renderer host (FP4; plan T9 "TD reads shared products only").
// The renderer gets call sites only (host/LvrHostAccess.inl NoteTemporalDetailHost, once per picture, and Release at GpuReleased); every
// decision lives here.
//
// What it does, per picture, ONLY for temporal_detail = shadow | on outside the Original pathway:
//   * DEMAND: one raising external demand (P15, P16, focus map, face mask only while face_detect is on, plus the camera consumer of TD)
//     so the lane, the frame-analysis store and the shared producers run for it; withdrawn when TD turns off, the pathway turns
//     Original, or the host is released. The vector engine is asked through VectorDemand::Consumer::TemporalDetail (WantsVectors()).
//   * READ: P15 (QualityPattern record -> FrameRoleInputFromView), P16 (the CPU summary -> SharedCodingGridSource), the focus map
//     (FocusCellsFrom) and the face mask (FaceMaskCellsFrom) of the frame, filled into TdHostFrameInput (the CPU fields of the engine's
//     GpuFrameInput; cell grids resampled by a derived ratio) with the real validity of each product in the LiveTdProductSnapshot.
//   * STATUS: FormatTdCtrlIStatus(wiredToLiveRenderer = true) + the products' states + every engaged stand-in. "picture pass not
//     connected" is said in the line: the engine (TdV2GpuEngine / ProcessFrameGpu) is NOT called here, so NO picture pixel changes in any mode.
//
// temporal_detail = off (the default) or the Original pathway: OnFrame returns at its first statement while nothing was ever declared:
// no allocation, no demand, no product read, no state change, TdProducts::EngineRequested() false while no host is active.
//
// Render thread only (the demand is any-thread safe; the readers are the render thread's). C++14.
#pragma once

#include <VP-V/core/AheadCeiling.h>
#include <VP-V/core/DelayBudget.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/QueueWindow.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternRecord.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidence.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2FrameRoleInput.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Settings.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2SharedProducts.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace FastObjects { struct FastObjectTrackSet; }

namespace TdV2
{
	// What one picture of the read path hands to the (later) picture pass: the CPU fields of GpuFrameInput, never pixels.
	struct TdHostFrameInput
	{
		uint64_t seq = 0;
		int width = 0;
		int height = 0;
		TdCellGrid grid;                 // TD cells of this frame (16-px cells derived from width / height)
		FrameRoleInput role;             // P15: role, confirmed peak, provisional, produced
		CodingGridSummary codingGrid;    // P16 (valid = the shared summary was present)
		bool hasStepPrior = false;       // false: the P16 frame summary carries no quantization step (StepPriorDefault engaged)
		double estimatedStepDelta = 0.0;
		bool hasFaceMask = false;
		CellMask faceMask;               // GpuFrameInput::faceMask (non-zero = masked)
		bool hasFocus = false;
		CellMask focusChange;            // GpuFrameInput::explicitFocusChangeCells
		std::vector<double> inFocusConf; // Milestone 2B: GpuFrameInput::p11FocusConfidence (conservative min in [0, 1] from kFocusMap)
		bool hasFastObjectMask = false;
		CellMask fastObjectMask;         // Wave B: GpuFrameInput::fastObjectMask (dilated ball + swept trail protection)
		const std::vector<uint8_t>* FaceMaskCells() const { return hasFaceMask ? &faceMask.cells : nullptr; }
		const std::vector<uint8_t>* FocusChangeCells() const { return hasFocus ? &focusChange.cells : nullptr; }
		const std::vector<double>* InFocusConfCells() const { return (hasFocus && inFocusConf.size() == grid.Cells()) ? &inFocusConf : nullptr; }
		const std::vector<uint8_t>* FastObjectMaskCells() const { return hasFastObjectMask ? &fastObjectMask.cells : nullptr; }
	};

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
			// Optional queue window board override (null = query demand->WindowBoardOf(host)).
			const VpSkeleton::QueueWindowBoard* windowBoard = nullptr;
			const FastObjects::FastObjectTrackSet* fastObjects = nullptr;   // Wave B: optional live fast-object tracks (null when off)
			// Wave B (T-A3): true in Games mode with td_games_mode=true (backward-only; declares 0 ahead demand).
			bool backwardOnly = false;
		};

		TdHostConnection() = default;
		TdHostConnection(const TdHostConnection&) = delete;
		TdHostConnection& operator=(const TdHostConnection&) = delete;
		~TdHostConnection() { Release(); }

		// Per picture. Returns at its first statement for temporal_detail off / Original while nothing is declared.
		void OnFrame(const Frame& f)
		{
			if (!active_.load(std::memory_order_relaxed) && IsOffOrOriginal(f))
				return;
			OnFrameLive(f);
		}

		// Withdraws the demand and forgets the frame (GpuReleased / shutdown / TD off). Idempotent.
		void Release();
		// SettingsApplied seam (paused / idle switches): withdraws demand and releases TdProducts immediately
		// when temporal_detail switches to off or Original, even if no further frames arrive. Idempotent.
		void OnSettingsApplied(const VpvRenderer::Fields* settings, bool originalPathway);

		bool Active() const { return active_.load(std::memory_order_relaxed); }
		Mode CurrentMode() const { return mode_; }
		// True while temporal detail wants motion vectors (BuildVectorDemandInput: VectorDemand::Consumer::TemporalDetail).
		// Owner 2026-12-09 TD Pre-Compute Contract (superseding OD:1189): Consumer::TemporalDetail is a standalone starter
		// (Starts == true in VectorDemand.h) when TD is active outside Original/Competitive/SmoothMotion.
		bool WantsVectors() const { return active_.load(std::memory_order_relaxed); }
		uint16_t AheadDeclared() const { return aheadDeclared_; }
		int UsableLeadE() const { return usableLeadE_; }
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

	private:
		static bool IsOffOrOriginal(const Frame& f)
		{
			return f.originalPathway || f.settings == nullptr || f.settings->temporalDetail == "off";
		}
		void OnFrameLive(const Frame& f);
		void EnsureDemand(const Frame& f, Vpv::Skeleton::IExternalDemand* demand, bool faceWanted, uint16_t requestedAhead);
		void Withdraw();
		void ReadProducts(const Frame& f, Vpv::Skeleton::IExternalDemand* demand, bool faceWanted, const TdV2RuntimeSettings& rs);

		std::atomic<bool> active_{ false };   // written by the render thread; WantsVectors may be read from any
		Mode mode_ = Mode::Off;
		const void* declaredHost_ = nullptr;
		Vpv::Skeleton::IExternalDemand* declaredDemand_ = nullptr;
		bool demandInjected_ = false;   // declaredDemand_ was handed in (tests): Withdraw uses it, not the global slot
		bool faceDeclared_ = false;
		uint16_t aheadDeclared_ = 0;
		int usableLeadE_ = 0;
		uint64_t declaredErasures_ = 0;
		unsigned long long declarations_ = 0;
		TdHostFrameInput input_;
		LiveTdProductSnapshot snapshot_;
		StandInRegistry standIns_;
		std::string status_;
		mutable std::mutex statusMutex_;
		std::string statusShown_;   // status_ as last published for other threads (under statusMutex_)
		void PublishStatus();
	};
}
