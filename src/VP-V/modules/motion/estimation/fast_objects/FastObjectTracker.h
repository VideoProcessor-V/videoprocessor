// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Top-level stateful orchestrator combining Stage A (3-frame symmetric residual + streak moments),
// Stage B (camera-stabilized multi-hypothesis trajectory classifier & tracker), Stage B.5 (ROI-only
// masked pyramid ZNCC refinement), and Stage C (Dormant/Active scheduler, OverloadArbiter budget
// shedding hook, instant cut/flash/resync reset, and zero-cost OFF / OriginalPathway gates).
// Pure C++14/17, deterministic, zero Windows headers, zero static/thread_local mutable state.
//
// Camera contract (audit H2, owner ruling 2026-11-28): the camera fields of TrackerFrameInput::residual come from the SHARED
// camera product only (ApplySharedCamera in FastObjectSharedCamera.h). An unusable pair makes the frame abstain visibly
// (AbstainReason::NoUsableCamera, Diagnostics::sharedCameraUnusable). The private 2-DOF search is an evaluation stand-in,
// default OFF (Config::evaluationCameraStandIn), flagged on every pair it fills.
// Validity contract (audit H1): a track is Valid only when frame t+1's observation is in the ring (look-ahead); without it the
// track is at most Predicted, and no consumer accessor uses Predicted vectors.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "FastObjectGpu.h"
#include "FastObjectRefineRef.h"
#include "FastObjectResidualRef.h"
#include "FastObjectTrajectory.h"
#include "FastObjectTypes.h"

namespace FastObjects
{
	// Frame submission bundle for PushFrame / ProcessFrame.
	struct TrackerFrameInput
	{
		uint64_t frameIndex = 0;
		double timestampSec = 0.0;        // Cumulative presentation time in seconds
		double dtFromPrevSec = 0.0;       // Measured inter-frame duration (PairTiming::Seconds); <= 0 after the first frame -> abstain (M4)
		uint64_t resyncGeneration = 0;    // U10 resync/rebase generation (triggers immediate scene reset on change)
		// Audit M1 (vp-vector-validity): the U10 per-pair vectors-valid state of pair (t-1, t). False on a drop, a drift
		// correction, a renderer reset or any other discontinuity of the vectors-valid epoch: the scene resets and the frame
		// abstains (AbstainReason::VectorsInvalid), whatever dt says.
		bool pairVectorsValid = true;
		// Audit M1: frame t repeats frame t-1 (cadence repeat / pulldown duplicate), whatever its dt: no Stage A, no kinematic
		// step; ResolveAt(t) abstains with AbstainReason::RepeatFrame.
		bool repeatOfPrevious = false;

		// Stage A triplet + camera homographies (shared camera only) + noise/guard maps.
		ResidualInput residual;
	};

	// Optional full-resolution (or working P1 half-res) pair planes for Stage B.5 masked pyramid ZNCC refinement at ResolveAt(t).
	struct TrackerRefinePlanes
	{
		const float* lumaA = nullptr;     // Frame t full-res (or finest) luma
		const float* lumaB = nullptr;     // Frame t+1 full-res (or finest) luma
		const uint16_t* lumaAU16 = nullptr; // Optional native uint16_t [0..65535] frame t luma
		const uint16_t* lumaBU16 = nullptr; // Optional native uint16_t [0..65535] frame t+1 luma
		int width = 0;
		int height = 0;
		float planeScale = 1.0f;          // 1.0 for full-res, 2.0 for half-res
		CameraModel::Params camAToB;      // H_{t -> t+1}
		bool camUsable = false;
		CameraModel::Rect picture;
	};

	// M9: Scheduler-to-GPU dispatch action (wires CPU scheduler -> gpuIn.dormantCoarseMode, luma-only Dormant, and 64x64 Active tiles).
	enum class GpuDispatchAction : uint8_t
	{
		SkipOff = 0,          // Feature OFF, OriginalPathway, or BudgetShed -> 0 GPU dispatches
		ScoutP7OnlyNoGpu = 1, // Dormant frame covered by 0 ms CPU P7 block-outlier scout (skip GPU dispatch)
		DormantQ4Luma = 2,    // Dormant coarse / Q4 luma-only heartbeat scan (dormantCoarseMode=true, forceLumaOnly=true)
		ActiveTileOnly = 3,   // Active compact 64x64 tile-only dispatch (locked tracks first, chroma inside active tiles)
		ActiveFullFrame = 4   // Active full-frame scan (cold start / post-wake / no tile seeds / tile-only disabled)
	};

	// M9: Caller-owned buffer holding the prioritized 64x64 active tile plan referenced by GpuResidualInput::activeTiles.
	struct GpuDispatchPlan
	{
		GpuDispatchAction action = GpuDispatchAction::SkipOff;
		uint32_t tileCount = 0;
		uint32_t tileCap = 0;
		uint32_t totalRequestedTiles = 0;
		uint32_t tilesDroppedCap = 0;
		bool activeTilesCapped = false;
		bool dormantP7ScoutUsed = false;
		bool dormantQ4Heartbeat = false;
		GpuActiveTile tiles[kMaxActiveTilesHardCap];
	};

	// M9: Compact Dormant scout cluster candidate (from P7 block outliers or Q4 luma heartbeat).
	struct DormantScoutCandidate
	{
		float cx = 0.0f;
		float cy = 0.0f;
		float radiusPx = 0.0f;
		float peakSnr = 0.0f;
		float speedPx = 0.0f;
		float resVx = 0.0f;    // Weighted mean P7 residual velocity X (source px/frame; when fromP7)
		float resVy = 0.0f;    // Weighted mean P7 residual velocity Y (source px/frame; when fromP7)
		int8_t polarity = 0;   // Signed luma contrast polarity (+1 / -1 / 0; when !fromP7)
		bool fromP7 = false;
	};

	class FastObjectTracker
	{
	public:
		FastObjectTracker();

		// Pre-allocates internal workspaces for zero steady-state heap allocations.
		void Reserve(int residualW, int residualH, int guardGridW = 0, int guardGridH = 0, int maxRefinePatch = 96);

		// OverloadArbiter add-on budget shedding hook (spec C.4.7):
		// Steps Fast Objects down cleanly (ActiveT2 -> ActiveT1 -> Dormant -> ShedBudget/Off)
		// before any core video processing stage.
		void SetBudgetTier(SchedulerMode tier);
		SchedulerMode BudgetTier() const { return budgetTier_; }

		// Resets tracks, look-ahead ring, and clutter-hotspot map (preserves session ball prior).
		void ResetScene();

		// Full reset including session ball prior (call on source/channel/resolution change).
		void ResetSession();

		// Stage A (CPU reference, DetectFastObjectBlobs over in.residual's float planes) + Stage B ingestion of a new frame.
		// Returns true when Stage A executed or skipped cleanly in Dormant; returns false on hard abstain / OFF.
		bool PushFrame(const Config& cfg, const TrackerFrameInput& in, ResidualOutput* outStageA = nullptr);

		// Audit H3: the GPU-fed entry. Stage A cells come from FastObjectGpu (Submit / Collect, or RunSync); the blobs are
		// extracted here (ExtractBlobsFromGpuCells, active cells only, over in.residual's CPU planes) and everything after
		// Stage A is the same code as PushFrame. gpuCells.frameIndex must equal in.frameIndex (else StaleDetection, audit L1);
		// newestSubmittedFrame = the latest frame index submitted to the GPU ring (the lag is reported in the diagnostics).
		// The evaluation stand-in is not applied here: the GPU pass already ran with the camera it was given.
		bool PushFrameFromGpu(const Config& cfg, const TrackerFrameInput& in, const GpuReadbackResult& gpuCells,
			uint64_t newestSubmittedFrame, ResidualOutput* outStageA = nullptr);

		struct TileDispatchSummary
		{
			uint32_t dispatchedTileCount = 0;
			uint32_t activeTileCap = 0;
			uint32_t tilesDroppedCap = 0;
			bool tileOnlyActive = false;
			bool activeTilesCapped = false;
		};

		// M9: Ingests pre-extracted compact Stage A blobs (<= 32 blobs) directly into Stage B without touching full-frame
		// pixel planes (used by FastObjectAsyncWorker to run Stage B completely off the render thread).
		bool PushPreExtractedBlobs(const Config& cfg, const TrackerFrameInput& in, const ResidualOutput& stageA,
			bool stageAOk, uint32_t lagFrames = 0u, const TileDispatchSummary* gpuTileMeta = nullptr,
			bool justWokeFromP7Scout = false, bool dormantQ4Heartbeat = false);

		// M9: Plans the next GPU Stage A dispatch from scheduler state, wiring gpuIn.dormantCoarseMode,
		// gpuIn.forceLumaOnly (strictly luma-only in Dormant), and prioritized 64x64 Active tiles
		// (confirmed/coasting tracks FIRST, then top scout candidates under cfg.activeTileCap).
		GpuDispatchAction ConfigureGpuInput(
			const Config& cfg,
			const TrackerFrameInput& in,
			GpuResidualInput& gpuIn,
			GpuDispatchPlan& outPlan) const;

		// M9: Advances scheduler state, 0 ms P7 Dormant scout history, camera chain, and Q4 heartbeat counter
		// on frames where ConfigureGpuInput returned GpuDispatchAction::ScoutP7OnlyNoGpu (zero GPU dispatch).
		bool StepDormantP7ScoutNoGpu(const Config& cfg, const TrackerFrameInput& in);

		// Stage B resolution + Stage B.5 ROI-only masked refinement at `targetFrameIndex`.
		// Populates `outTrackSet` with full tracks, scheduler mode, abstain reason, and diagnostics.
		// The target frame must have its own Stage A record (audit L2: never borrowed from another frame).
		bool ResolveAt(
			const Config& cfg,
			uint64_t targetFrameIndex,
			const TrackerRefinePlanes* refinePlanes,
			FastObjectTrackSet& outTrackSet);

		// Convenience streaming entry point (audit L5): PushFrame(in), then ResolveAt the PREVIOUS pushed frame, which now
		// has its t+1 observation in the ring (look-ahead: Valid possible). outTrackSet.frameIndex names the resolved frame;
		// refinePlanes must be the (t, t+1) planes of THAT frame. With causal Stage A (in.residual.causalTwoBack) it resolves
		// in.frameIndex itself (tracks at most Predicted). The first frame has nothing to resolve: false, CausalNoLookAhead.
		// outStageA (optional) receives the Stage A result of in.frameIndex (the PUSHED frame, not the resolved one).
		bool ProcessFrame(
			const Config& cfg,
			const TrackerFrameInput& in,
			const TrackerRefinePlanes* refinePlanes,
			FastObjectTrackSet& outTrackSet,
			ResidualOutput* outStageA = nullptr);

		// Read-only scheduler/diagnostic inspection.
		SchedulerMode CurrentMode() const { return currentMode_; }
		uint32_t QuietFrames() const { return quietFrames_; }
		uint32_t TotalClutterOverflows() const { return totalClutterOverflows_; }
		// FC #10: cumulative storm vetoes: Dormant wake + Active hold here, plus the trajectory's ball-birth promotion.
		uint32_t StormSuppressed() const { return stormWakeSuppressed_ + trajectory_.StormSuppressed(); }
		const TrajectoryTracker& Trajectory() const { return trajectory_; }
		// Read-only Stage A scratch of the last CPU PushFrame (z map, sample mask, large-object blocks): diagnostics only.
		const ResidualWorkspace& StageAWorkspace() const { return residualWs_; }
		// The quiet-frame count that sends the scheduler to Dormant at pair duration dtSec (M4; 0 = never, dt unknown).
		static uint32_t DormantIdleFramesFor(const Config& cfg, double dtSec);
		// LS-MO-CONS item 6: frames the tentative-track hold keeps Active awake = max(ceil(dormantIdleSec / dt), confirmation window).
		// dtSec <= 0 (rate unknown): the idle part is the structural cap kDormantIdleFrames, as before.
		static uint32_t TentativeHoldFramesFor(const Config& cfg, double dtSec);
		// M9: The rate-independent Q4 luma heartbeat cadence in Dormant (derived from dormantHeartbeatSec & dt, clamped [2, 6]).
		static uint32_t DormantHeartbeatFramesFor(const Config& cfg, double dtSec);
		static constexpr uint32_t kMaxDormantScoutClusters = 8u;

	private:

		struct StageADiagRecord
		{
			uint64_t frameIndex = 0;
			uint32_t activeCells = 0;
			uint32_t blobCount = 0;
			uint32_t droppedBlobs = 0;
			uint32_t abstainReason = AbstainReason::None;
			bool clutterOverflow = false;
			bool scanSkippedDormant = false;
			bool usedCameraFallback = false;
			bool sharedCameraUnusable = false;
			bool usedNoiseStandIn = false;
			bool repeatFrame = false;
			uint32_t detectionLagFrames = 0;
			float noiseSigmaEst = 0.0f;
			uint32_t activeTileCount = 0;
			uint32_t activeTileCap = 0;
			uint32_t tilesDroppedCap = 0;
			bool activeTilesCapped = false;
			bool tileOnlyActiveUsed = false;
			bool dormantP7ScoutUsed = false;
			bool dormantQ4Heartbeat = false;
			uint32_t p8SplitRecoveries = 0;
			uint32_t largeBallNvofAccepted = 0;
			uint32_t subQuadTriggeredCells = 0;
			uint32_t dirStreakTriggeredCells = 0;
			uint32_t dormantHotspotSuppressed = 0;
			SchedulerMode mode = SchedulerMode::Off;
			bool valid = false;
		};

		bool CheckFastOffGate(const Config& cfg, FastObjectTrackSet* outTrackSet) const;
		void RecordStageADiag(const StageADiagRecord& rec);
		const StageADiagRecord* FindStageADiag(uint64_t frameIndex) const;
		void RecordAbstain(const TrackerFrameInput& in, uint32_t reason, SchedulerMode mode);
		void CopyDiag(const StageADiagRecord& d, FastObjectTrackSet& out) const;
		void NotePushed(uint64_t frameIndex);
		uint32_t ScoutP7OutlierClusters(const Config& cfg, const ResidualInput& in,
			DormantScoutCandidate* outClusters, uint32_t cap,
			uint32_t* outTotalFound = nullptr) const;
		void ClearDormantScoutPrev();
		void StoreDormantScoutPrev(uint64_t frameIndex, double timestampSec,
			const DormantScoutCandidate* cands, uint32_t count);
		void AdvanceDormantScoutCam(uint64_t frameIndex, const ResidualInput& in);
		bool ComputeEffectiveDormantScoutCam(uint64_t frameIndex, const ResidualInput& in,
			CameraModel::Params& outCam, double& outSigmaPx) const;
		bool HasConsistentDormantDisplacement(const Config& cfg, uint64_t frameIndex, double timestampSec,
			const ResidualInput& in, double dtSec,
			const DormantScoutCandidate* curClusters, uint32_t curCount,
			bool requireStrongOrVelocityAligned = false) const;
		void SelectDormantBlobCandidates(const Config& cfg, const ResidualOutput& stageA, const CameraModel::Rect& pic,
			DormantScoutCandidate* outCands, uint32_t cap,
			uint32_t& outCandCount, uint32_t& outBallCandCount, uint32_t& outStrongBallCount,
			uint32_t& outSuppressedHotspot, float& outMaxPeakSnr) const;
		bool ShouldWakeFromP7Scout(const Config& cfg, uint64_t frameIndex, double timestampSec,
			const ResidualInput& in, double dtSec,
			const DormantScoutCandidate* p7Clusters, uint32_t p7Count, uint32_t p7TotalFound) const;
		bool ShouldWakeFromBlobCandidates(const Config& cfg, uint64_t frameIndex, double timestampSec,
			const ResidualInput& in, double dtSec,
			const DormantScoutCandidate* cands, uint32_t candCount,
			uint32_t ballCandCount, uint32_t strongBallCount, float maxPeakSnr) const;
		bool RunDormantQ4LumaHeartbeat(const Config& cfg, const ResidualInput& in, ResidualOutput& outStageA,
			DormantScoutCandidate* outClusters, uint32_t& outClusterCount, uint32_t clusterCap,
			uint32_t* outBallCandCount = nullptr, uint32_t* outStrongBallCount = nullptr, float* outMaxPeakSnr = nullptr);
		// Shared front half of PushFrame / PushFrameFromGpu: gates, resets, M1 validity, M4 duration, Dormant scheduler.
		// Returns 1 = continue to Stage A, 0 = handled (PushFrame returns false), 2 = handled (PushFrame returns true).
		int PrePush(const Config& cfg, const TrackerFrameInput& in, SchedulerMode& activeTier, bool& outWasDormant, ResidualOutput* outStageA, bool forceWake = false);
		// Shared back half: Stage B ingestion of one Stage A result.
		bool PostStageA(const Config& cfg, const TrackerFrameInput& in, const ResidualInput& effResidual,
			const ResidualOutput& stageA, bool stageAOk, SchedulerMode activeTier, bool wasDormant,
			bool sharedCameraUnusable, uint32_t lagFrames,
			bool dormantP7ScoutUsed = false, bool dormantQ4Heartbeat = false,
			bool justWokeFromScout = false,
			const TileDispatchSummary* gpuTileMeta = nullptr,
			bool dormantWakeAlreadyEvaluated = false,
			const DormantScoutCandidate* fallbackP7Clusters = nullptr,
			uint32_t fallbackP7Count = 0u);

		ResidualWorkspace residualWs_;
		RefineWorkspace refineWs_;
		TrajectoryTracker trajectory_;

		SchedulerMode budgetTier_ = SchedulerMode::ActiveT1;
		SchedulerMode currentMode_ = SchedulerMode::Off;
		uint64_t lastResyncGeneration_ = 0;
		bool hasResyncGeneration_ = false;
		uint32_t quietFrames_ = 0;
		uint32_t tentativeHoldFrames_ = 0;
		uint32_t dormantTick_ = 0;
		uint32_t totalClutterOverflows_ = 0;
		mutable uint32_t stormWakeSuppressed_ = 0;   // incremented from the const wake predicate
		bool prevFrameWasOverflow_ = false; // M7-AUD-M3: cap cameraBridgeOnly strictly to 1 consecutive overflow frame

		// M9: Dormant scout history + multi-frame composed camera chain (exact across K-frame Q4 heartbeat gaps).
		DormantScoutCandidate dormantScoutPrev_[kMaxDormantScoutClusters];
		uint32_t dormantScoutPrevCount_ = 0u;
		uint64_t dormantScoutPrevFrame_ = 0u;
		double dormantScoutPrevTimeSec_ = 0.0;
		bool hasDormantScoutPrev_ = false;
		CameraModel::Params dormantScoutCumCam_;
		uint64_t dormantScoutCumCamFrame_ = 0u;
		double dormantScoutCumCamSigma2_ = 0.0;
		bool dormantScoutCumCamValid_ = false;

		// M9: Reusable Q4 quarter-res luma heartbeat & P7/tile planning scratch buffers (zero steady-state heap allocations).
		std::vector<float> q4Prev_;
		std::vector<float> q4Cur_;
		std::vector<float> q4Next_;
		std::vector<float> q4GrainVar_;
		ResidualWorkspace q4Ws_;
		mutable std::vector<uint8_t> p7ScoutOutlier_;
		mutable std::vector<float> p7ScoutSpeeds_;
		mutable std::vector<uint8_t> p7ScoutVisited_;
		mutable std::vector<int> p7ScoutQueue_;
		mutable std::vector<int> p7ScoutComp_;
		mutable std::vector<DormantScoutCandidate> p7ScoutFound_;
		mutable std::vector<GpuActiveTile> tilePlanScratch_;

		// Per-frame Stage A diagnostics ring (eliminates look-ahead diag skew across [t, t + W_a]).
		StageADiagRecord stageARing_[kWindowRingCapacity];
		int stageARingCount_ = 0;

		uint64_t lastPushedFrame_ = 0;      // latest frame handed to PushFrame* (any outcome after the gates)
		bool hasLastPushedFrame_ = false;
		uint64_t prevPushedFrame_ = 0;      // the frame pushed before it (ProcessFrame's look-ahead resolve target)
		bool hasPrevPushedFrame_ = false;
	};

	// M9: Self-contained value-copied Stage B job payload for off-render-thread async execution.
	// Holds zero render-thread pixel pointers so the producer can recycle GPU/CPU frame surfaces immediately.
	struct AsyncStageBJob
	{
		Config cfg;
		uint64_t frameIndex = 0;
		double timestampSec = 0.0;
		double dtFromPrevSec = 0.0;
		uint64_t resyncGeneration = 0;
		bool pairVectorsValid = true;
		bool repeatOfPrevious = false;

		CameraModel::Params camPrevToCur;
		CameraModel::Params camCurToNext;
		bool camPrevUsable = false;
		bool camNextUsable = false;
		double camSigmaPx = 0.0;
		CameraModel::Rect picture;
		int width = 0;
		int height = 0;
		float sourceScale = 2.0f;
		bool sceneDiscontinuity = false;
		bool causalTwoBack = false;
		bool hasSharedNoise = true;
		bool justWokeFromP7Scout = false;
		bool dormantP7ScoutNoGpu = false;
		bool dormantQ4Heartbeat = false;

		// M2: Refcounted read-only P1 uint16 luma pair (frame t-1, frame t) + P7/P8 blocks (zero per-frame deep-copies).
		// Feeds M9 association template check, P8 occlusion coasting, Dormant P7 scout, and Stage B.5 ZNCC refinement.
		uint64_t lumaPrevSeq = 0;
		std::shared_ptr<const std::vector<uint16_t>> lumaPrevU16;
		std::shared_ptr<const std::vector<uint16_t>> lumaCurU16;
		std::shared_ptr<const CameraModel::BlockData> p7Blocks;

		ResidualOutput stageA;
		bool stageAOk = true;
		uint32_t lagFrames = 0;
		uint32_t dispatchedTileCount = 0;
		uint32_t activeTileCap = 0;
		uint32_t tilesDroppedCap = 0;
		bool tileOnlyActive = false;
		bool activeTilesCapped = false;

		bool doResolve = true;
		uint64_t resolveTargetFrameIndex = 0;
	};

	// M9: Off-render-thread Stage B consumer running FastObjectTracker on a dedicated background std::thread.
	// SubmitStageBJob and TryGetLatestTrackSet/TryGetResolvedTrackSet are O(1) non-blocking on the render thread;
	// queue saturation is visibly counted in QueueDrops() and published in Diagnostics::asyncQueueDrops (Rule 4).
	class FastObjectAsyncWorker
	{
	public:
		static constexpr size_t kQueueCapacity = 8u;

		FastObjectAsyncWorker();
		~FastObjectAsyncWorker();

		void Start();
		void Stop();
		bool IsRunning() const;

		// Non-blocking render-thread submit: returns false and increments QueueDrops() when queue is full.
		bool SubmitStageBJob(const AsyncStageBJob& job);

		// Non-blocking render-thread reads of published Stage B track sets.
		bool TryGetLatestTrackSet(FastObjectTrackSet& outTrackSet) const;
		bool TryGetResolvedTrackSet(uint64_t frameIndex, FastObjectTrackSet& outTrackSet) const;
		// Bounded wait ONLY when `frameIndex` is already queued or executing as a resolve target in this worker;
		// returns immediately (0 ns wait) if already resolved or not pending.
		bool TryWaitForResolvedTrackSet(uint64_t frameIndex, uint32_t maxWaitUs, FastObjectTrackSet& outTrackSet) const;
		// Thread-safe M9 scheduler-to-GPU dispatch planner (Dormant P7 scout / Q4 luma / Active 64x64 tiles).
		GpuDispatchAction ConfigureGpuInput(
			const Config& cfg,
			const TrackerFrameInput& in,
			GpuResidualInput& gpuIn,
			GpuDispatchPlan& outPlan) const;

		// Deterministic drain barrier (for tests & teardown; never call on the render thread).
		void Flush();
		void ResetScene();
		void ResetSession();

		uint64_t CompletedJobs() const { return completedJobs_.load(std::memory_order_acquire); }
		uint32_t QueueDrops() const { return queueDrops_.load(std::memory_order_acquire); }
		std::thread::id WorkerThreadId() const;

	private:
		FastObjectAsyncWorker(const FastObjectAsyncWorker&) = delete;
		FastObjectAsyncWorker& operator=(const FastObjectAsyncWorker&) = delete;

		void WorkerLoop();

		FastObjectTracker workerTracker_;
		std::thread workerThread_;
		mutable std::mutex trackerMtx_;
		mutable std::mutex mtx_;
		std::condition_variable cvWork_;
		mutable std::condition_variable cvIdle_;
		bool running_ = false;
		bool stopRequested_ = false;
		bool resetSceneRequested_ = false;
		bool resetSessionRequested_ = false;
		bool resetInProgress_ = false;
		bool processing_ = false;
		bool processingHasResolveTarget_ = false;
		uint64_t processingResolveTarget_ = 0u;
		bool processingSceneReset_ = false;
		uint64_t processingResyncGen_ = 0u;

		AsyncStageBJob queue_[kQueueCapacity];
		size_t qHead_ = 0;
		size_t qTail_ = 0;
		size_t qCount_ = 0;

		FastObjectTrackSet latestResult_;
		bool hasLatestResult_ = false;
		FastObjectTrackSet resolvedRing_[kWindowRingCapacity];
		int resolvedRingCount_ = 0;

		std::thread::id workerId_{};
		std::atomic<uint64_t> completedJobs_{ 0 };
		std::atomic<uint32_t> queueDrops_{ 0 };
	};
}
