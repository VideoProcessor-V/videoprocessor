// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Wave B: Live Fast Objects / Sports Ball host connection for the VP-V renderer.
// Connects FastObjectGpu (D3D11 CS 5.0 Stage A), FastObjectAsyncWorker (off-render-thread Stage B),
// shared Skeleton products (kP1HalfLuma, P4 scene/U7 CutFadeJudge::FadeFit/active-picture, P7/P9 camera,
// P8 labels, kP10gGrainLevel GPU/CPU), VramUsers accounting, Ctrl+I status, and FallbackStatus registry.
//
// Invariants:
//   * Strictly default OFF: when fast_objects == off or OriginalPathway == true, OnFrame returns at
//     its first statement -> 0 B VRAM allocated, 0 GPU dispatches, 0 worker threads, 0 external demand,
//     0 fallback/status noise (bit-identical to OFF).
//   * SCO-S-3 device-recreate safe: Release() frees all D3D11/libplacebo resources and joins the worker
//     before device destruction; device pointer changes cleanly tear down and re-initialize.
//   * Audit L1/L2 exact frame match: TrackSetForFrame never borrows another frame's track set; resets
//     clear all cached snapshots and discard stale in-flight frames.
//   * Zero private D3D11 texture creation in this file (all GPU resources live in FastObjectGpu,
//     FastObjectGpuUploader, and shared LedDrive::NativeCopyReadback).
//   * Zero Windows headers in this header (forward-declared D3D11 / opaque libplacebo types). C++14/17.
#pragma once

#include <VP-V/core/AheadCeiling.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/QueueWindow.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/source_analysis/events/shared/CutFadeJudge.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectGpu.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectResidualRef.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectTracker.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectTypes.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct ID3D11ShaderResourceView;

namespace FastObjects
{
	class FastObjectHostConnection
	{
	public:
		// Skeleton raising external demand consumer id ("FO").
		static constexpr uint16_t kConsumerId = 0x464Fu;
		// Structural ahead need: 1 frame bidirectional (t+1) look-ahead + (kStagingRingSlots - 1 = 2) GPU readback/worker overlap = 3.
		static constexpr uint16_t kLookAheadWindowFrames = 1u;
		static constexpr uint16_t kGpuReadbackLatencyFrames = static_cast<uint16_t>(FastObjectGpu::kStagingRingSlots - 1);
		static constexpr uint16_t kFastObjAheadNeed = kLookAheadWindowFrames + kGpuReadbackLatencyFrames;
		static_assert(kFastObjAheadNeed <= VpSkeleton::kAheadCeiling,
			"Fast Objects ahead need must stay within VpSkeleton::kAheadCeiling");

		using FallbackSync = std::function<void(const FallbackCatalog::Decision&)>;

		struct Frame
		{
			const VpvRenderer::Fields* settings = nullptr;
			bool originalPathway = false;
			const void* host = nullptr;           // renderer ImplState key for Skeleton external demand
			uint64_t seq = 0;                     // source sequence of current picture
			uint64_t nextSeq = 0;                 // optional look-ahead source sequence (0 = unknown)
			int sourceWidth = 0;                  // full uncropped source luma width (px)
			int sourceHeight = 0;                 // full uncropped source luma height (px)
			int cropWidth = 0;                    // active delivered width (px; 0 = use sourceWidth)
			int cropHeight = 0;                   // active delivered height (px; 0 = use sourceHeight)
			int sourceBits = 10;                  // source luma bit depth (8..16; default 10)
			double timestampSec = 0.0;            // monotonic presentation / capture timestamp (s)
			double dtFromPrevSec = 0.0;           // measured inter-frame duration (s; <= 0 = unknown)
			uint64_t resyncGeneration = 0;        // U10 / MotionValidity epoch
			bool pairVectorsValid = true;         // U10 per-pair vectors-valid state
			bool repeatOfPrevious = false;        // genuine cadence repeat / pulldown duplicate
			ID3D11Device* device = nullptr;       // renderer D3D11 device (non-owning)
			ID3D11DeviceContext* context = nullptr; // renderer D3D11 immediate context (non-owning)
			void* plLog = nullptr;                // optional pl_log for shared NativeCopyReadback (kP10gGrainLevel GPU)
			void* plGpu = nullptr;                // optional pl_gpu for shared NativeCopyReadback (kP10gGrainLevel GPU)
			Vpv::Skeleton::IExternalDemand* demand = nullptr; // null = Vpv::Skeleton::Demand()
			const VpSkeleton::QueueWindowBoard* windowBoard = nullptr; // optional override (null = demand->WindowBoardOf(host))
			FallbackSync syncFallback;            // optional FallbackStatus sink
		};

		FastObjectHostConnection();
		FastObjectHostConnection(const FastObjectHostConnection&) = delete;
		FastObjectHostConnection& operator=(const FastObjectHostConnection&) = delete;
		~FastObjectHostConnection();

		// Per picture. Returns at its first statement when fast_objects is off or on Original pathway
		// while inactive: 0 allocations, 0 VRAM, 0 threads, 0 GPU dispatches, 0 status/fallback noise.
		void OnFrame(const Frame& f)
		{
			if (!active_.load(std::memory_order_relaxed) && IsOffOrOriginal(f))
				return;
			OnFrameLive(f);
		}

		void DrainReadyForFrame(const VpvRenderer::Fields* settings, ID3D11Device* device,
			uint64_t targetSeq = 0u, double dtSec = 0.0);

		// Live settings seam (paused / idle switches): tears down immediately when switched to off
		// or Original pathway, releasing VRAM, worker thread, demand, and fallbacks. Idempotent.
		void OnSettingsApplied(const VpvRenderer::Fields* settings, bool originalPathway,
			const FallbackSync& syncFallback = nullptr);

		// Full teardown (OnGpuReleased / VP-V -> Original / fast_objects -> off / destructor).
		// Stops worker thread, releases all GPU/readback resources (0 B VRAM), withdraws VramUsers and
		// Skeleton external demand, clears published track set/status, and releases fallbacks.
		void Release(const FallbackSync& syncFallback = nullptr);
		void AbandonGpuResources();

		bool Active() const { return active_.load(std::memory_order_acquire); }
		size_t AllocatedVramBytes() const { return declaredVramBytes_; }
		uint16_t DeclaredAheadNeed() const { return declaredAheadNeed_; }
		uint64_t GpuSubmissions() const { return gpuSubmissions_; }
		uint64_t DormantP7ScoutSkips() const { return dormantP7ScoutSkips_; }
		uint64_t StaleGpuReadbacksDiscarded() const { return staleGpuReadbacksDiscarded_; }
		uint64_t ChromaHostLumaOnlyForced() const { return chromaHostLumaOnlyForced_; }
		uint64_t P10gReadbacksDroppedOnReinit() const;
		uint64_t P10gReadbackCreateFailures() const;
		uint64_t P10gReadbackStartFailures() const;
		uint64_t P10gReadbackDrainFailures() const;
		uint64_t LumaRingPlaneUploads() const { return uploader_.LumaRingPlaneUploads(); }
		uint64_t LumaRingUploadedBytes() const { return uploader_.LumaRingUploadedBytes(); }
		void FlushWorker()
		{
			std::shared_ptr<FastObjectAsyncWorker> worker;
			{
				std::lock_guard<std::mutex> lock(snapshotMutex_);
				worker = asyncWorker_;
			}
			if (worker)
				worker->Flush();
		}

		// Thread-safe copy of the latest published FastObjectTrackSet (diagnostics only; returns false while off / empty).
		bool LatestTrackSet(FastObjectTrackSet& out) const;
		// Thread-safe copy of the EXACT frame-matched FastObjectTrackSet (Audit L1/L2: never borrows another frame).
		bool TrackSetForFrame(uint64_t frameIndex, FastObjectTrackSet& out) const;

		// Builds (or returns the already-built) shared 16x16-cell (240x135 @ 4K) R8_UNORM GPU bidirectional
		// swept-corridor mask SRV/texture for `frameIndex`, updating VramUsers if lazy allocation occurred.
		bool BuildTdSweptMaskForFrame(
			ID3D11DeviceContext* context,
			uint64_t frameIndex,
			int activeWidth,
			int activeHeight,
			float cropOriginX,
			float cropOriginY,
			ID3D11ShaderResourceView*& outSrv,
			ID3D11Texture2D** outTex = nullptr);
		ID3D11ShaderResourceView* TdSweptMaskSrvForFrame(uint64_t frameIndex) const;
		ID3D11Texture2D* TdSweptMaskTextureForFrame(uint64_t frameIndex) const;

		// Thread-safe Ctrl+I status line ("" while off, on Original pathway, or after Release).
		std::string StatusShown() const;

	private:
		struct P10gGpuReader;
		struct ZeroCopySrvBridge;
		struct P13ChromaBridge;

		struct CachedFrame
		{
			uint64_t seq = 0;
			int p1W = 0;
			int p1H = 0;
			int srcW = 0;
			int srcH = 0;
			int chromaW = 0;
			int chromaH = 0;
			float chromaNeutral = 0.5f;
			bool valid = false;
			std::shared_ptr<ID3D11ShaderResourceView> extChromaSrv;
			std::shared_ptr<void> extChromaKeepAlive;
			std::shared_ptr<const std::vector<uint16_t>> p1LumaU16;
			std::shared_ptr<const std::vector<float>> p1Cb;
			std::shared_ptr<const std::vector<float>> p1Cr;
			VpSkeleton::AcquireResult p1GpuPin;
			ID3D11ShaderResourceView* p1LumaSrv = nullptr;

			void ResetExtChroma()
			{
				extChromaSrv.reset();
				extChromaKeepAlive.reset();
			}
		};

		struct InFlightSubmission
		{
			uint64_t frameIndex = 0;
			uint64_t prevSeq = 0;
			uint64_t thirdSeq = 0;
			uint64_t submissionToken = 0;
			uint64_t submissionEpoch = 0;
			bool valid = false;
			bool causalTwoBack = false;
			bool hasSharedNoise = false;
			bool justWokeFromP7Scout = false;
			bool dormantQ4Heartbeat = false;
			double timestampSec = 0.0;
			double dtFromPrevSec = 0.0;
			uint64_t resyncGeneration = 0;
			bool pairVectorsValid = true;
			bool repeatOfPrevious = false;
			bool sceneDiscontinuity = false;
			int p1W = 0;
			int p1H = 0;
			float sourceScale = 2.0f;
			CameraModel::Params camPrevToCur;
			CameraModel::Params camCurToNext;
			bool camPrevUsable = false;
			bool camNextUsable = false;
			double camSigmaPx = 0.0;
			CameraModel::Rect picture;
			VpUnit::CutFadeJudge::FadeOut prevFadeFit;
			VpUnit::CutFadeJudge::FadeOut nextFadeFit;
			int grainGridW = 0;
			int grainGridH = 0;
			double grainBlockSrcPx = 16.0;
			int guardGridW = 0;
			int guardGridH = 0;
			double guardBlockSrcPx = 16.0;
			bool allZeroCopyLuma = false;
			bool hasChroma = false;
			int chromaW = 0;
			int chromaH = 0;
			std::shared_ptr<void> chromaKeepAlive[3];
			VpSkeleton::AcquireResult zeroCopyChromaPins[6];
			std::shared_ptr<const std::vector<float>> cbPrev;
			std::shared_ptr<const std::vector<float>> cbCur;
			std::shared_ptr<const std::vector<float>> cbNext;
			std::shared_ptr<const std::vector<float>> crPrev;
			std::shared_ptr<const std::vector<float>> crCur;
			std::shared_ptr<const std::vector<float>> crNext;
			std::shared_ptr<const std::vector<uint16_t>> lumaPrevU16;
			std::shared_ptr<const std::vector<uint16_t>> lumaCurU16;
			std::shared_ptr<const std::vector<uint16_t>> lumaNextU16;
			std::shared_ptr<const CameraModel::BlockData> p7Blocks;
			std::vector<float> grainVar;
			std::vector<uint32_t> guardGrid;
		};

		static constexpr size_t kFrameCacheSlots = 16u;
		static constexpr size_t kInFlightSlots = 12u;
		static constexpr size_t kResolvedHistorySlots = 12u;

		static bool IsOffOrOriginal(const Frame& f)
		{
			return f.originalPathway || f.settings == nullptr || !f.settings->fastObjects;
		}

		void OnFrameLive(const Frame& f);
		bool TrySubmitFrame(
			const Frame& f,
			const Config& cfg,
			Vpv::Skeleton::IExternalDemand* demand,
			bool gpuOk,
			uint64_t seq,
			bool isAhead,
			bool allowBidirectionalNext);
		void EnsureDemand(const Frame& f, const Config& cfg, Vpv::Skeleton::IExternalDemand* demand);
		void WithdrawDemand();
		bool EnsureGpu(ID3D11Device* device);
		void UpdateVramDeclaration();
		void DrainGpuReadbacks(const Config& cfg, ID3D11DeviceContext* context);
		void HarvestCompletedWorkerResult(uint64_t targetSeq, uint32_t waitUs);
		bool EnsureFrameChroma(
			const Frame& f,
			Vpv::Skeleton::IExternalDemand* demand,
			VpSkeleton::SkeletonMemo* fallbackMemo,
			uint64_t seq,
			CachedFrame* p1Slot,
			bool needCpuStage,
			ID3D11ShaderResourceView*& outSrv,
			int& outCw,
			int& outCh,
			float& outNeutral,
			std::shared_ptr<void>& outKeepAlive);
		bool ResolveCpuChromaForSeq(
			ID3D11DeviceContext* context,
			uint64_t seq,
			std::shared_ptr<const std::vector<float>>& ioCb,
			std::shared_ptr<const std::vector<float>>& ioCr,
			int& outCw,
			int& outCh);
		void ResetPipelineState(bool resetSession, ID3D11DeviceContext* contextForOldDevice);
		void InvalidatePendingInFlightBefore(uint64_t seq);
		void ResetPublishedSnapshot();
		std::shared_ptr<FastObjectAsyncWorker> AcquireWorker() const;
		CachedFrame* FindCachedFrame(uint64_t seq);
		CachedFrame* StoreP1Frame(VpSkeleton::SkeletonMemo* memo, uint64_t seq, int srcW, int srcH, void* plGpu = nullptr);
		InFlightSubmission* AllocInFlightSlot(uint64_t frameIndex, uint64_t submissionToken);
		InFlightSubmission* FindInFlightSlot(uint64_t frameIndex, uint64_t submissionToken);
		void ClearRuntimeBuffers();
		void PublishSnapshotAndStatus(const Config& cfg, uint64_t targetSeq, double dtFromPrevSec,
			const FallbackSync& syncFallback, bool skeletonMissing);
		void ReleaseAllFallbacks(const FallbackSync& syncFallback);

		std::atomic<bool> active_{ false };
		const void* declaredHost_ = nullptr;
		Vpv::Skeleton::IExternalDemand* declaredDemand_ = nullptr;
		bool demandInjected_ = false;
		uint64_t declaredErasures_ = 0;
		uint16_t declaredAheadNeed_ = 0;
		bool vramDeclared_ = false;
		size_t declaredVramBytes_ = 0;
		bool fallbacksSynced_ = false;
		bool lastPublishedSkeletonMissing_ = false;
		bool gpuInitOrContextFailed_ = false;

		ID3D11Device* device_ = nullptr;
		FastObjectGpu gpu_;
		FastObjectGpuUploader uploader_;
		std::shared_ptr<FastObjectAsyncWorker> asyncWorker_;
		std::unique_ptr<ResidualWorkspace> extractWs_;
		std::unique_ptr<GpuReadbackResult> readbackBuf_;
		std::unique_ptr<GpuDispatchPlan> dispatchPlan_;
		std::unique_ptr<P10gGpuReader> p10gReader_;
		std::unique_ptr<ZeroCopySrvBridge> zeroCopyBridge_;
		std::unique_ptr<P13ChromaBridge> p13ChromaBridge_;
		uint64_t lastSweptMaskFrameIndex_ = 0u;
		int lastSweptMaskW_ = 0;
		int lastSweptMaskH_ = 0;
		float lastSweptMaskCropX_ = 0.0f;
		float lastSweptMaskCropY_ = 0.0f;
		bool hasSweptMaskForFrame_ = false;

		std::vector<CachedFrame> frameCache_;
		size_t frameCacheNext_ = 0;
		std::vector<InFlightSubmission> inFlight_;
		size_t inFlightNext_ = 0;

		uint64_t newestSubmittedFrame_ = 0;
		uint64_t lastSubmittedSeq_ = 0;
		bool hasLastSubmittedSeq_ = false;
		double lastSubmittedTimestampSec_ = 0.0;
		double lastDtFromPrevSec_ = 0.0;
		uint64_t lastRenderedSeq_ = 0;
		bool hasLastRenderedSeq_ = false;
		uint64_t prevPushedToWorker_ = 0;
		bool hasPrevPushedToWorker_ = false;
		uint64_t lastObservedSeq_ = 0;
		uint64_t prevObservedSeq_ = 0;
		uint64_t prev2ObservedSeq_ = 0;
		uint64_t lastResyncGen_ = 0;
		bool hasResyncGen_ = false;
		int lastSrcW_ = 0;
		int lastSrcH_ = 0;
		int lastSourceBits_ = 10;
		bool declaredChromaDemand_ = false;
		bool lastSubmitForcedLumaOnly_ = false;
		uint64_t gpuSubmissions_ = 0;
		uint64_t dormantP7ScoutSkips_ = 0;
		uint64_t staleGpuReadbacksDiscarded_ = 0;
		uint64_t baselineStagingDrops_ = 0;
		uint64_t chromaHostLumaOnlyForced_ = 0;
		std::vector<uint16_t> chromaUploadScratch_;
		std::vector<float> chromaReadbackCbScratch_;
		std::vector<float> chromaReadbackCrScratch_;
		uint64_t submissionEpoch_ = 1u;
		uint64_t nextSubmissionToken_ = 1u;

		std::string gpuFailureReason_;
		FastObjectTrackSet localTrackSet_;
		std::string status_;

		mutable std::mutex snapshotMutex_;
		FastObjectTrackSet publishedTrackSet_;
		bool hasPublishedTrackSet_ = false;
		std::vector<FastObjectTrackSet> resolvedHistory_;

		mutable std::mutex statusMutex_;
		std::string statusShown_;
	};
}
