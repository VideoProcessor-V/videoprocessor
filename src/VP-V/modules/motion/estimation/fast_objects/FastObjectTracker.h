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

#include <cstdint>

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

	// Optional full-resolution pair planes for Stage B.5 masked pyramid ZNCC refinement at ResolveAt(t).
	struct TrackerRefinePlanes
	{
		const float* lumaA = nullptr;     // Frame t full-res (or finest) luma
		const float* lumaB = nullptr;     // Frame t+1 full-res (or finest) luma
		int width = 0;
		int height = 0;
		float planeScale = 1.0f;          // 1.0 for full-res, 2.0 for half-res
		CameraModel::Params camAToB;      // H_{t -> t+1}
		bool camUsable = false;
		CameraModel::Rect picture;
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
		const TrajectoryTracker& Trajectory() const { return trajectory_; }
		// Read-only Stage A scratch of the last CPU PushFrame (z map, sample mask, large-object blocks): diagnostics only.
		const ResidualWorkspace& StageAWorkspace() const { return residualWs_; }
		// The quiet-frame count that sends the scheduler to Dormant at pair duration dtSec (M4; 0 = never, dt unknown).
		static uint32_t DormantIdleFramesFor(const Config& cfg, double dtSec);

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
			SchedulerMode mode = SchedulerMode::Off;
			bool valid = false;
		};

		bool CheckFastOffGate(const Config& cfg, FastObjectTrackSet* outTrackSet) const;
		void RecordStageADiag(const StageADiagRecord& rec);
		const StageADiagRecord* FindStageADiag(uint64_t frameIndex) const;
		void RecordAbstain(const TrackerFrameInput& in, uint32_t reason, SchedulerMode mode);
		void CopyDiag(const StageADiagRecord& d, FastObjectTrackSet& out) const;
		void NotePushed(uint64_t frameIndex);
		// Shared front half of PushFrame / PushFrameFromGpu: gates, resets, M1 validity, M4 duration, Dormant scheduler.
		// Returns 1 = continue to Stage A, 0 = handled (PushFrame returns false), 2 = handled (PushFrame returns true).
		int PrePush(const Config& cfg, const TrackerFrameInput& in, SchedulerMode& activeTier, ResidualOutput* outStageA);
		// Shared back half: Stage B ingestion of one Stage A result.
		bool PostStageA(const Config& cfg, const TrackerFrameInput& in, const ResidualInput& effResidual,
			const ResidualOutput& stageA, bool stageAOk, SchedulerMode activeTier, bool sharedCameraUnusable, uint32_t lagFrames);

		ResidualWorkspace residualWs_;
		RefineWorkspace refineWs_;
		TrajectoryTracker trajectory_;

		SchedulerMode budgetTier_ = SchedulerMode::ActiveT1;
		SchedulerMode currentMode_ = SchedulerMode::Off;
		uint64_t lastResyncGeneration_ = 0;
		bool hasResyncGeneration_ = false;
		uint32_t quietFrames_ = 0;
		uint32_t dormantTick_ = 0;
		uint32_t totalClutterOverflows_ = 0;
		bool prevFrameWasOverflow_ = false; // M7-AUD-M3: cap cameraBridgeOnly strictly to 1 consecutive overflow frame

		// Per-frame Stage A diagnostics ring (eliminates look-ahead diag skew across [t, t + W_a]).
		StageADiagRecord stageARing_[kWindowRingCapacity];
		int stageARingCount_ = 0;

		uint64_t lastPushedFrame_ = 0;      // latest frame handed to PushFrame* (any outcome after the gates)
		bool hasLastPushedFrame_ = false;
		uint64_t prevPushedFrame_ = 0;      // the frame pushed before it (ProcessFrame's look-ahead resolve target)
		bool hasPrevPushedFrame_ = false;
	};
}
