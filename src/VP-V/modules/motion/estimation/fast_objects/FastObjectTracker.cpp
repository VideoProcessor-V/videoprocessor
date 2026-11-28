// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Top-level stateful orchestrator combining Stage A, Stage B, Stage B.5, Dormant/Active
// ROI-only scheduler, OverloadArbiter budget shedding, cut/flash/resync reset, and
// zero-cost OFF / OriginalPathway invariance.
// Audit fixes (2026-11-28): shared camera only (H2; evaluation stand-in default OFF), GPU-fed entry (H3), per-pair
// vectors-valid and repeat flags (M1), measured-duration rules (M4), no borrowed Stage A records (L2), every-frame idle
// Dormant scan (L3), look-ahead ProcessFrame (L5), GPU readback lag check (L1).
#include "FastObjectTracker.h"

#include <algorithm>
#include <cmath>

namespace FastObjects
{
	FastObjectTracker::FastObjectTracker() = default;

	void FastObjectTracker::Reserve(int residualW, int residualH, int guardGridW, int guardGridH, int maxRefinePatch)
	{
		residualWs_.Reserve(residualW, residualH, guardGridW, guardGridH);
		refineWs_.Reserve(maxRefinePatch);
	}

	void FastObjectTracker::SetBudgetTier(SchedulerMode tier)
	{
		budgetTier_ = tier;
		if (tier == SchedulerMode::Off || tier == SchedulerMode::ShedBudget)
			currentMode_ = tier;
	}

	void FastObjectTracker::ResetScene()
	{
		trajectory_.ResetScene();
		quietFrames_ = 0;
		dormantTick_ = 0;
		prevFrameWasOverflow_ = false;
		stageARingCount_ = 0;
		for (int i = 0; i < kWindowRingCapacity; ++i)
			stageARing_[i] = StageADiagRecord{};
		hasLastPushedFrame_ = false;
		hasPrevPushedFrame_ = false;
		lastPushedFrame_ = 0;
		prevPushedFrame_ = 0;
	}

	void FastObjectTracker::ResetSession()
	{
		ResetScene();
		trajectory_.ResetSession();
		hasResyncGeneration_ = false;
		lastResyncGeneration_ = 0;
		totalClutterOverflows_ = 0;
	}

	uint32_t FastObjectTracker::DormantIdleFramesFor(const Config& cfg, double dtSec)
	{
		if (cfg.dormantIdleFrames > 0u)
			return cfg.dormantIdleFrames;
		return FramesForSeconds(cfg.dormantIdleSec, dtSec, 1u, 1u << 20);
	}

	void FastObjectTracker::NotePushed(uint64_t frameIndex)
	{
		if (hasLastPushedFrame_ && lastPushedFrame_ != frameIndex)
		{
			prevPushedFrame_ = lastPushedFrame_;
			hasPrevPushedFrame_ = true;
		}
		lastPushedFrame_ = frameIndex;
		hasLastPushedFrame_ = true;
	}

	void FastObjectTracker::RecordStageADiag(const StageADiagRecord& rec)
	{
		for (int i = 0; i < stageARingCount_; ++i)
		{
			if (stageARing_[i].valid && stageARing_[i].frameIndex == rec.frameIndex)
			{
				stageARing_[i] = rec;
				return;
			}
		}
		if (stageARingCount_ < kWindowRingCapacity)
		{
			stageARing_[stageARingCount_++] = rec;
		}
		else
		{
			for (int i = 0; i < kWindowRingCapacity - 1; ++i)
				stageARing_[i] = stageARing_[i + 1];
			stageARing_[kWindowRingCapacity - 1] = rec;
		}
	}

	// Audit L2: exact frame only. A frame without its own Stage A record is never resolved with another frame's
	// abstain / overflow state (the caller abstains with AbstainReason::NoStageADiag).
	const FastObjectTracker::StageADiagRecord* FastObjectTracker::FindStageADiag(uint64_t frameIndex) const
	{
		for (int i = stageARingCount_ - 1; i >= 0; --i)
		{
			if (stageARing_[i].valid && stageARing_[i].frameIndex == frameIndex)
				return &stageARing_[i];
		}
		return nullptr;
	}

	void FastObjectTracker::RecordAbstain(const TrackerFrameInput& in, uint32_t reason, SchedulerMode mode)
	{
		StageADiagRecord rec;
		rec.frameIndex = in.frameIndex;
		rec.abstainReason = reason;
		rec.mode = mode;
		rec.valid = true;
		RecordStageADiag(rec);
	}

	void FastObjectTracker::CopyDiag(const StageADiagRecord& d, FastObjectTrackSet& out) const
	{
		out.diag.activeCells = d.activeCells;
		out.diag.blobCount = d.blobCount;
		out.diag.droppedBlobs = d.droppedBlobs;
		out.diag.clutterOverflow = d.clutterOverflow;
		out.diag.scanSkippedDormant = d.scanSkippedDormant;
		out.diag.usedCameraFallback = d.usedCameraFallback;
		out.diag.sharedCameraUnusable = d.sharedCameraUnusable;
		out.diag.usedNoiseStandIn = d.usedNoiseStandIn;
		out.diag.detectionLagFrames = d.detectionLagFrames;
		out.diag.noiseSigmaEst = d.noiseSigmaEst;
		out.diag.clutterOverflowCount = totalClutterOverflows_;
		out.diag.quietFrames = quietFrames_;
	}

	bool FastObjectTracker::CheckFastOffGate(const Config& cfg, FastObjectTrackSet* outTrackSet) const
	{
		if (cfg.originalPathway)
		{
			if (outTrackSet)
				outTrackSet->Clear(SchedulerMode::Off, AbstainReason::OriginalPathway);
			return true;
		}
		if (!cfg.enabled)
		{
			if (outTrackSet)
				outTrackSet->Clear(SchedulerMode::Off, AbstainReason::Disabled);
			return true;
		}
		if (budgetTier_ == SchedulerMode::Off || budgetTier_ == SchedulerMode::ShedBudget)
		{
			if (outTrackSet)
				outTrackSet->Clear(SchedulerMode::ShedBudget, AbstainReason::BudgetShed);
			return true;
		}
		return false;
	}

	int FastObjectTracker::PrePush(const Config& cfg, const TrackerFrameInput& in, SchedulerMode& activeTier, ResidualOutput* outStageA)
	{
		if (outStageA)
			outStageA->Clear();

		if (CheckFastOffGate(cfg, nullptr))
		{
			currentMode_ = (budgetTier_ == SchedulerMode::ShedBudget) ? SchedulerMode::ShedBudget : SchedulerMode::Off;
			return 0;
		}

		// Transition immediately out of Off once enabled & within budget (so Frame-0 ClutterOverflow reports accurately).
		activeTier = (budgetTier_ == SchedulerMode::Dormant)
			? SchedulerMode::Dormant
			: ((budgetTier_ == SchedulerMode::ActiveT2) ? SchedulerMode::ActiveT2 : SchedulerMode::ActiveT1);
		if (currentMode_ == SchedulerMode::Off || currentMode_ == SchedulerMode::ShedBudget)
			currentMode_ = activeTier;

		// Instant reset on U10 resync generation change or P4 cut/flash discontinuity.
		if (hasResyncGeneration_ && in.resyncGeneration != lastResyncGeneration_)
			ResetScene();
		lastResyncGeneration_ = in.resyncGeneration;
		hasResyncGeneration_ = true;

		if (in.residual.sceneDiscontinuity)
		{
			ResetScene();
			currentMode_ = activeTier;
			RecordAbstain(in, AbstainReason::SceneDiscontinuity, currentMode_);
			NotePushed(in.frameIndex);
			if (outStageA)
				outStageA->abstainReason = AbstainReason::SceneDiscontinuity;
			return 0;
		}

		// Audit M1 (vp-vector-validity): the per-pair vectors-valid state. An invalid pair (drop, drift correction, renderer
		// reset) breaks every chain through it: reset and abstain, whatever dt says.
		if (!in.pairVectorsValid)
		{
			ResetScene();
			currentMode_ = activeTier;
			RecordAbstain(in, AbstainReason::VectorsInvalid, currentMode_);
			NotePushed(in.frameIndex);
			if (outStageA)
				outStageA->abstainReason = AbstainReason::VectorsInvalid;
			return 0;
		}

		// Audit M1: an explicit cadence repeat carries nothing new. It enters the ring as a zero-duration step with an identity
		// camera (so the homography chain and the timeline continue), runs no Stage A and resolves to RepeatFrame.
		if (in.repeatOfPrevious && hasLastPushedFrame_)
		{
			StageADiagRecord rec;
			rec.frameIndex = in.frameIndex;
			rec.abstainReason = AbstainReason::RepeatFrame;
			rec.repeatFrame = true;
			rec.mode = currentMode_;
			rec.valid = true;
			RecordStageADiag(rec);

			FrameObservation repObs;
			repObs.frameIndex = in.frameIndex;
			repObs.timestampSec = in.timestampSec;
			repObs.dtFromPrevSec = 0.0;   // the trajectory's repeat path: no association, no kinematic step
			repObs.camPrevToCur = IdentityHomography();
			repObs.camPrevUsable = true;
			repObs.picture = in.residual.picture;
			repObs.valid = true;
			trajectory_.PushFrame(cfg, repObs);
			NotePushed(in.frameIndex);
			if (outStageA)
				outStageA->abstainReason = AbstainReason::RepeatFrame;
			return 2;
		}

		// Audit M4 (vp-general-not-fixed): after the first frame every pair needs its measured duration; none -> abstain
		// (and restart the chain), never an assumed rate.
		if (hasLastPushedFrame_ && !(in.dtFromPrevSec > 0.0))
		{
			ResetScene();
			currentMode_ = activeTier;
			RecordAbstain(in, AbstainReason::UnknownPairDuration, currentMode_);
			NotePushed(in.frameIndex);
			if (outStageA)
				outStageA->abstainReason = AbstainReason::UnknownPairDuration;
			return 0;
		}

		// Dormant / Active scheduler (spec C.4.1). Quiet for dormantIdleSec (M4, from the measured dt) with no active or
		// coasting tracks -> Dormant. Audit L3: the idle Dormant scan still runs on EVERY frame (a serve / shot is seen on its
		// first frame); alternate-frame skipping happens only when the budget forces Dormant or when explicitly configured.
		const uint32_t idleFrames = DormantIdleFramesFor(cfg, in.dtFromPrevSec);
		const bool budgetDormant = (budgetTier_ == SchedulerMode::Dormant);
		const bool wantDormant = budgetDormant ||
			(cfg.enableDormantScheduler && idleFrames > 0u && quietFrames_ >= idleFrames && !trajectory_.HasActiveOrCoastingTracks());
		if (wantDormant)
		{
			currentMode_ = SchedulerMode::Dormant;
			const bool skipAllowed = budgetDormant || cfg.dormantSkipAlternateFrames;
			const bool skipThisFrame = skipAllowed && ((dormantTick_++ & 1u) != 0u);
			if (skipThisFrame)
			{
				++quietFrames_;
				StageADiagRecord rec;
				rec.frameIndex = in.frameIndex;
				rec.abstainReason = in.residual.causalTwoBack ? AbstainReason::CausalNoLookAhead : AbstainReason::None;
				rec.scanSkippedDormant = true;
				rec.mode = SchedulerMode::Dormant;
				rec.valid = true;
				RecordStageADiag(rec);

				// L3: a skipped frame is UNOBSERVED, not observed-empty: with a usable camera it enters the ring as a camera-only
				// bridge (homography chain kept, tracks coast in time, no miss is scored and no blobs are invented).
				FrameObservation skipObs;
				skipObs.frameIndex = in.frameIndex;
				skipObs.timestampSec = in.timestampSec;
				skipObs.dtFromPrevSec = in.dtFromPrevSec;
				skipObs.camPrevToCur = in.residual.camPrevToCur;
				skipObs.camPrevUsable = in.residual.camPrevUsable;
				skipObs.camSigmaPx = in.residual.camSigmaPx;
				skipObs.picture = in.residual.picture;
				skipObs.blobCount = 0;
				skipObs.causalMode = in.residual.causalTwoBack;
				skipObs.cameraBridgeOnly = in.residual.camPrevUsable;
				skipObs.valid = true;
				prevFrameWasOverflow_ = false;
				trajectory_.PushFrame(cfg, skipObs);
				NotePushed(in.frameIndex);
				return 2;
			}
		}
		return 1;
	}

	bool FastObjectTracker::PushFrame(const Config& cfg, const TrackerFrameInput& in, ResidualOutput* outStageA)
	{
		SchedulerMode activeTier = SchedulerMode::ActiveT1;
		const int pre = PrePush(cfg, in, activeTier, outStageA);
		if (pre != 1)
			return pre == 2;

		// Audit H2: the camera is the shared product's. Unusable -> abstain visibly, unless the EVALUATION-ONLY stand-in is on
		// (default OFF), which fills the pair and flags it (usedCameraFallback / kCameraFallback2Dof / FormatStatus).
		ResidualInput effResidual = in.residual;
		if (!(effResidual.dtFromPrevSec > 0.0))
			effResidual.dtFromPrevSec = in.dtFromPrevSec;   // one measured duration for every stage
		const bool sharedUnusable = !(effResidual.camPrevUsable && effResidual.camNextUsable);
		bool usedCamFallback = false;
		bool camReady = !sharedUnusable;
		if (!camReady && cfg.evaluationCameraStandIn)
			camReady = ApplyFastPanCameraFallback(cfg, effResidual, residualWs_, &usedCamFallback);

		ResidualOutput stageA;
		bool stageAOk = false;
		const bool sharedNoise = effResidual.grainVarMap != nullptr || effResidual.uniformGrainSigma >= 0.0;
		if (!camReady)
			stageA.abstainReason |= AbstainReason::NoUsableCamera;
		else if (!sharedNoise && !cfg.evaluationNoiseStandIn)
			stageA.abstainReason |= AbstainReason::NoSharedNoise;   // U1: the shared grain product only (no private MAD in production)
		else
			stageAOk = DetectFastObjectBlobs(cfg, effResidual, residualWs_, stageA);
		stageA.usedCameraFallback = stageA.usedCameraFallback || usedCamFallback;
		if (outStageA)
			*outStageA = stageA;
		return PostStageA(cfg, in, effResidual, stageA, stageAOk, activeTier, sharedUnusable, 0u);
	}

	bool FastObjectTracker::PushFrameFromGpu(const Config& cfg, const TrackerFrameInput& in, const GpuReadbackResult& gpuCells,
		uint64_t newestSubmittedFrame, ResidualOutput* outStageA)
	{
		SchedulerMode activeTier = SchedulerMode::ActiveT1;
		const int pre = PrePush(cfg, in, activeTier, outStageA);
		if (pre != 1)
			return pre == 2;

		const uint32_t lag = (newestSubmittedFrame > in.frameIndex)
			? static_cast<uint32_t>(std::min<uint64_t>(newestSubmittedFrame - in.frameIndex, 0xFFFFFFFFull)) : 0u;
		// Audit L1: the GPU ring returns cells some submits later; cells of another frame are never ingested as this one.
		if (gpuCells.frameIndex != in.frameIndex)
		{
			StageADiagRecord rec;
			rec.frameIndex = in.frameIndex;
			rec.abstainReason = AbstainReason::StaleDetection;
			rec.detectionLagFrames = lag;
			rec.mode = currentMode_;
			rec.valid = true;
			RecordStageADiag(rec);
			NotePushed(in.frameIndex);
			prevFrameWasOverflow_ = false;
			if (outStageA)
				outStageA->abstainReason = AbstainReason::StaleDetection;
			return false;
		}

		const ResidualInput& effResidual = in.residual;
		const bool sharedUnusable = !(effResidual.camPrevUsable && effResidual.camNextUsable);
		ResidualOutput stageA;
		bool stageAOk = ExtractBlobsFromGpuCells(cfg, effResidual, gpuCells, residualWs_, stageA);
		if (sharedUnusable && !stageA.clutterOverflow)
		{
			stageA.abstainReason |= AbstainReason::NoUsableCamera;
			stageAOk = false;
		}
		// U1: the GPU pass ran its MAD floor only if no shared grain product was given; production refuses that result.
		if (effResidual.grainVarMap == nullptr && effResidual.uniformGrainSigma < 0.0 && !cfg.evaluationNoiseStandIn && !stageA.clutterOverflow)
		{
			stageA.abstainReason |= AbstainReason::NoSharedNoise;
			stageAOk = false;
		}
		stageA.usedNoiseStandIn = effResidual.grainVarMap == nullptr && effResidual.uniformGrainSigma < 0.0 && cfg.evaluationNoiseStandIn;
		if (outStageA)
			*outStageA = stageA;
		return PostStageA(cfg, in, effResidual, stageA, stageAOk, activeTier, sharedUnusable, lag);
	}

	bool FastObjectTracker::PostStageA(const Config& cfg, const TrackerFrameInput& in, const ResidualInput& effResidual,
		const ResidualOutput& stageA, bool stageAOk, SchedulerMode activeTier, bool sharedCameraUnusable, uint32_t lagFrames)
	{
		NotePushed(in.frameIndex);

		StageADiagRecord rec;
		rec.frameIndex = in.frameIndex;
		rec.activeCells = stageA.activeCells;
		rec.blobCount = stageA.blobCount;
		rec.droppedBlobs = stageA.droppedBlobs;
		rec.abstainReason = stageA.abstainReason;
		rec.usedCameraFallback = stageA.usedCameraFallback;
		rec.sharedCameraUnusable = sharedCameraUnusable;
		rec.usedNoiseStandIn = stageAOk && stageA.usedNoiseStandIn;
		rec.detectionLagFrames = lagFrames;
		rec.noiseSigmaEst = stageA.noiseSigmaEst;
		rec.valid = true;

		if (stageA.clutterOverflow)
		{
			++totalClutterOverflows_;
			currentMode_ = activeTier;
			rec.clutterOverflow = true;
			rec.mode = currentMode_;
			RecordStageADiag(rec);

			// M7-2 / M7-AUD-M3: Push camera-only bridge entry into Stage B ring strictly for a SINGLE
			// consecutive clutterOverflow frame (!prevFrameWasOverflow_) so confirmed tracks bridge 1-frame
			// clutter spikes without chaining unboundedly across sustained storms.
			const bool allowSingleFrameBridge = effResidual.camPrevUsable && !prevFrameWasOverflow_;
			prevFrameWasOverflow_ = true;
			if (allowSingleFrameBridge)
			{
				FrameObservation bridgeObs;
				bridgeObs.frameIndex = in.frameIndex;
				bridgeObs.timestampSec = in.timestampSec;
				bridgeObs.dtFromPrevSec = in.dtFromPrevSec;
				bridgeObs.camPrevToCur = effResidual.camPrevToCur;
				bridgeObs.camPrevUsable = true;
				bridgeObs.camSigmaPx = effResidual.camSigmaPx;
				bridgeObs.picture = effResidual.picture;
				if (bridgeObs.picture.Empty() && effResidual.width > 0 && effResidual.height > 0 && effResidual.sourceScale > 0.0f)
				{
					bridgeObs.picture.left = 0;
					bridgeObs.picture.top = 0;
					bridgeObs.picture.right = static_cast<int>(std::lround(static_cast<double>(effResidual.width) * static_cast<double>(effResidual.sourceScale)));
					bridgeObs.picture.bottom = static_cast<int>(std::lround(static_cast<double>(effResidual.height) * static_cast<double>(effResidual.sourceScale)));
				}
				bridgeObs.blobCount = 0;
				bridgeObs.causalMode = stageA.causalMode;
				bridgeObs.usedCameraFallback = stageA.usedCameraFallback;
				bridgeObs.cameraBridgeOnly = true;
				bridgeObs.valid = true;
				trajectory_.PushFrame(cfg, bridgeObs);
			}
			return false;
		}
		if (!stageAOk)
		{
			prevFrameWasOverflow_ = false;
			rec.mode = currentMode_;
			RecordStageADiag(rec);
			return false;
		}
		prevFrameWasOverflow_ = false;

		// Wake immediately from Dormant on the first active cell trigger.
		if (stageA.activeCells > 0 || trajectory_.HasActiveOrCoastingTracks())
		{
			quietFrames_ = 0;
			dormantTick_ = 0;
			currentMode_ = activeTier;
		}
		else
		{
			++quietFrames_;
			const uint32_t idleFrames = DormantIdleFramesFor(cfg, in.dtFromPrevSec);
			if (cfg.enableDormantScheduler && idleFrames > 0u && quietFrames_ >= idleFrames)
				currentMode_ = SchedulerMode::Dormant;
			else
				currentMode_ = activeTier;
		}

		rec.mode = currentMode_;
		RecordStageADiag(rec);

		// Stage B ingestion: push blobs into the ring and advance Hungarian association + bounce stitching.
		FrameObservation obs;
		obs.frameIndex = in.frameIndex;
		obs.timestampSec = in.timestampSec;
		obs.dtFromPrevSec = in.dtFromPrevSec;
		obs.camPrevToCur = effResidual.camPrevToCur;
		obs.camPrevUsable = effResidual.camPrevUsable;
		obs.camSigmaPx = effResidual.camSigmaPx;
		obs.picture = effResidual.picture;
		if (obs.picture.Empty() && effResidual.width > 0 && effResidual.height > 0 && effResidual.sourceScale > 0.0f)
		{
			obs.picture.left = 0;
			obs.picture.top = 0;
			obs.picture.right = static_cast<int>(std::lround(static_cast<double>(effResidual.width) * static_cast<double>(effResidual.sourceScale)));
			obs.picture.bottom = static_cast<int>(std::lround(static_cast<double>(effResidual.height) * static_cast<double>(effResidual.sourceScale)));
		}
		obs.blobCount = stageA.blobCount;
		for (uint32_t i = 0; i < stageA.blobCount; ++i)
			obs.blobs[i] = stageA.blobs[i];
		obs.causalMode = stageA.causalMode;
		obs.chromaUsed = stageA.chromaUsed;
		obs.usedCameraFallback = stageA.usedCameraFallback;
		obs.blockLabels = effResidual.blockLabels;
		obs.blockExcluded = effResidual.blockExcluded;
		obs.guardGridW = effResidual.guardGridW;
		obs.guardGridH = effResidual.guardGridH;
		obs.guardBlockSrcPx = effResidual.guardBlockSrcPx;
		obs.valid = true;

		trajectory_.PushFrame(cfg, obs);
		return true;
	}

	bool FastObjectTracker::ResolveAt(
		const Config& cfg,
		uint64_t targetFrameIndex,
		const TrackerRefinePlanes* refinePlanes,
		FastObjectTrackSet& outTrackSet)
	{
		if (CheckFastOffGate(cfg, &outTrackSet))
			return false;

		const StageADiagRecord* frameDiag = FindStageADiag(targetFrameIndex);
		if (!frameDiag)
		{
			// Audit L2: no record of this frame -> abstain (never another frame's abstain / overflow state).
			outTrackSet.Clear(currentMode_, AbstainReason::NoStageADiag);
			outTrackSet.frameIndex = targetFrameIndex;
			outTrackSet.hasFrame = true;
			outTrackSet.diag.clutterOverflowCount = totalClutterOverflows_;
			outTrackSet.diag.quietFrames = quietFrames_;
			return false;
		}

		outTrackSet.Clear(frameDiag->mode, frameDiag->abstainReason);
		outTrackSet.frameIndex = targetFrameIndex;
		outTrackSet.hasFrame = true;
		CopyDiag(*frameDiag, outTrackSet);

		const uint32_t hardAbstain = AbstainReason::SceneDiscontinuity | AbstainReason::NoUsableCamera | AbstainReason::NoSharedNoise |
			AbstainReason::VectorsInvalid | AbstainReason::UnknownPairDuration | AbstainReason::StaleDetection |
			AbstainReason::RepeatFrame;
		if (frameDiag->clutterOverflow || (frameDiag->abstainReason & hardAbstain) != 0u)
			return false;

		if (!trajectory_.ResolveAt(cfg, targetFrameIndex, outTrackSet))
			return false;

		// Stage B.5: ROI-only masked pyramid ZNCC refinement on confirmed Valid tracks (Predicted tracks have no t+1 to refine on).
		const bool canRefine = cfg.enableMaskedRefine &&
			refinePlanes != nullptr &&
			refinePlanes->lumaA != nullptr &&
			refinePlanes->lumaB != nullptr &&
			refinePlanes->width > 0 &&
			refinePlanes->height > 0;

		// Recompute validity counters cleanly after Stage B.5 confidence calibration.
		outTrackSet.diag.validTracks = 0;
		outTrackSet.diag.uncertainTracks = 0;
		outTrackSet.diag.coastingTracks = 0;
		outTrackSet.diag.predictedTracks = 0;
		outTrackSet.diag.ballisticTracks = 0;
		outTrackSet.diag.linearGlideTracks = 0;
		outTrackSet.diag.impulseTracks = 0;
		outTrackSet.diag.centroidFallbackTracks = 0;

		for (uint32_t i = 0; i < outTrackSet.count; ++i)
		{
			FastObjectTrack& trk = outTrackSet.tracks[i];

			if (trk.state == ValidityState::Valid && canRefine)
			{
				// Isoluminant chroma-driven tracks have no luma signal for luma-only ZNCC, and Impulse bounce-bracketing
				// pairs undergo discontinuous streak-angle changes across the bounce vertex: transparently keep the
				// trajectory-filtered centroid / two-leg chord displacement (kCentroidVector).
				if ((trk.flags & (TrackFlags::kIsoLumaChroma | TrackFlags::kImpulsePair)) != 0u)
				{
					trk.flags |= TrackFlags::kCentroidVector;
					trk.confidence = std::min(std::max(trk.confidence * 0.75f, 0.0f), 1.0f);
					++outTrackSet.diag.centroidFallbackTracks;
				}
				else
				{
					RefineInput rin;
					rin.lumaA = refinePlanes->lumaA;
					rin.lumaB = refinePlanes->lumaB;
					rin.width = refinePlanes->width;
					rin.height = refinePlanes->height;
					rin.planeScale = refinePlanes->planeScale;
					rin.camAToB = refinePlanes->camAToB;
					rin.camUsable = refinePlanes->camUsable;
					rin.picture = refinePlanes->picture;
					rin.cx = trk.cx;
					rin.cy = trk.cy;
					rin.predVx = trk.vx;
					rin.predVy = trk.vy;
					rin.radiusPx = trk.radiusPx;
					rin.streakLenPx = trk.streakLenPx;
					rin.streakAngleRad = trk.streakAngleRad;
					// Search uncertainty radius: ceil(3 * sigma_pred) + ceil(r_est), with sigma_pred derived from NIS/radius.
					const float sigmaPred = std::max(1.0f, std::sqrt(std::max(trk.nis, 1.0f)) * std::max(0.5f, 0.25f * trk.radiusPx));
					rin.searchRadiusPx = std::ceil(3.0f * sigmaPred) + std::ceil(trk.radiusPx);
					// Differential motion blur DeltaL = (||v_t|| - ||v_{t-1}||) * tau_s ~= a_parallel * dt^2 * tau_s.
					const float vMag = std::sqrt(trk.velXPerSec * trk.velXPerSec + trk.velYPerSec * trk.velYPerSec);
					if (vMag > 1e-3f && trk.shutterEst > 0.0f)
					{
						rin.blurAxisX = trk.velXPerSec / vMag;
						rin.blurAxisY = trk.velYPerSec / vMag;
						const float aPar = trk.ax * rin.blurAxisX + trk.ay * rin.blurAxisY;
						rin.deltaBlurLenPx = aPar * trk.pairSeconds * trk.pairSeconds * trk.shutterEst;
					}
					rin.maskBox = trk.maskBox;
					for (int bi = 0; bi < 4; ++bi)
						rin.maskBits[bi] = trk.maskBits[bi];
					rin.hasMaskBits = trk.hasMaskBits;

					RefineOutput rout;
					RefineFastObjectVector(rin, refineWs_, rout);

					const float gNis = std::exp(-std::max(0.0f, trk.nis - 2.0f) * 0.25f);
					const float gAge = std::min(1.0f, static_cast<float>(trk.ageFrames) / 3.0f);

					if (rout.usedCentroidFallback)
					{
						// Transparent kCentroidVector fallback with calibrated lower confidence (spec B.5 & C.3).
						trk.flags |= TrackFlags::kCentroidVector;
						trk.confidence = std::min(std::max(trk.confidence * 0.75f, 0.0f), 1.0f);
						++outTrackSet.diag.centroidFallbackTracks;
					}
					else
					{
						// Spec C.3 confidence: clamp((1 - cost_best / cost_mean) * g_NIS * g_blur * g_age * h_agree, 0, 1).
						const float predDiffX = rout.vx - rin.predVx;
						const float predDiffY = rout.vy - rin.predVy;
						const float predDiff = std::sqrt(predDiffX * predDiffX + predDiffY * predDiffY);
						const float hAgree = (predDiff > 2.0f * std::max(sigmaPred, 1.0f)) ? 0.5f : 1.0f;
						const float refinedConf = std::min(std::max(rout.matchMargin * gNis * trk.blurAlignFactor * gAge * hAgree, 0.0f), 1.0f);

						// If ZNCC slid along a motion-blurred streak OR matched globally (bestZncc >= 0.25) with weak
						// 5x5 peak sharpness (refinedConf < minConfidence while trajectory fit is solid), keep the
						// trajectory-filtered centroid displacement transparently (kCentroidVector).
						if (((trk.flags & TrackFlags::kBlurStretched) != 0u && hAgree < 1.0f) ||
							(refinedConf < cfg.minConfidence && rout.bestZncc >= 0.25f && trk.confidence * 0.75f >= cfg.minConfidence))
						{
							trk.flags |= TrackFlags::kCentroidVector;
							trk.confidence = std::min(std::max(trk.confidence * 0.75f, 0.0f), 1.0f);
							++outTrackSet.diag.centroidFallbackTracks;
						}
						else
						{
							trk.vx = rout.vx;
							trk.vy = rout.vy;
							trk.disocclusionCapsule.x1 = trk.cx + trk.vx;
							trk.disocclusionCapsule.y1 = trk.cy + trk.vy;
							trk.confidence = refinedConf;
						}
					}
				}

				if (trk.confidence < cfg.minConfidence)
				{
					trk.state = ValidityState::Uncertain;
					trk.vx = 0.0f;
					trk.vy = 0.0f;
					trk.disocclusionCapsule = Capsule{};
				}
			}
			else if (trk.state == ValidityState::Valid && !canRefine)
			{
				// No full-res refinement planes supplied: vector comes directly from trajectory centroid.
				trk.flags |= TrackFlags::kCentroidVector;
				++outTrackSet.diag.centroidFallbackTracks;
			}

			// Tally final track states & trajectory types.
			if (trk.state == ValidityState::Valid)
			{
				++outTrackSet.diag.validTracks;
				if (trk.type == TrajectoryType::Ballistic) ++outTrackSet.diag.ballisticTracks;
				else if (trk.type == TrajectoryType::LinearGlide) ++outTrackSet.diag.linearGlideTracks;
				else if (trk.type == TrajectoryType::Impulse) ++outTrackSet.diag.impulseTracks;
			}
			else if (trk.state == ValidityState::Predicted)
			{
				++outTrackSet.diag.predictedTracks;
			}
			else if (trk.state == ValidityState::Coasting)
			{
				++outTrackSet.diag.coastingTracks;
			}
			else if (trk.state == ValidityState::Uncertain)
			{
				++outTrackSet.diag.uncertainTracks;
			}
		}

		return true;
	}

	bool FastObjectTracker::ProcessFrame(
		const Config& cfg,
		const TrackerFrameInput& in,
		const TrackerRefinePlanes* refinePlanes,
		FastObjectTrackSet& outTrackSet,
		ResidualOutput* outStageA)
	{
		if (CheckFastOffGate(cfg, &outTrackSet))
		{
			currentMode_ = (budgetTier_ == SchedulerMode::ShedBudget) ? SchedulerMode::ShedBudget : SchedulerMode::Off;
			return false;
		}
		const bool havePrevious = hasLastPushedFrame_;
		const uint64_t previous = lastPushedFrame_;
		const bool pushed = PushFrame(cfg, in, outStageA);

		const bool causalStageA = in.residual.causalTwoBack;
		if (causalStageA || !pushed)
		{
			// Causal Stage A: frame t is the newest frame there will be; resolve it (tracks at most Predicted).
			// A failed push of t: report t's own abstain (the previous frame would only resolve without its t+1 anyway).
			if (!pushed)
			{
				const StageADiagRecord* frameDiag = FindStageADiag(in.frameIndex);
				outTrackSet.Clear(frameDiag ? frameDiag->mode : currentMode_, frameDiag ? frameDiag->abstainReason : AbstainReason::NoStageADiag);
				outTrackSet.frameIndex = in.frameIndex;
				outTrackSet.hasFrame = true;
				if (frameDiag)
					CopyDiag(*frameDiag, outTrackSet);
				outTrackSet.diag.clutterOverflowCount = totalClutterOverflows_;
				outTrackSet.diag.quietFrames = quietFrames_;
				return false;
			}
			return ResolveAt(cfg, in.frameIndex, refinePlanes, outTrackSet);
		}

		// Audit L5: resolve the previous frame, which now has frame t's observation as its look-ahead.
		if (!havePrevious || previous >= in.frameIndex || !hasPrevPushedFrame_ || prevPushedFrame_ != previous)
		{
			outTrackSet.Clear(currentMode_, AbstainReason::CausalNoLookAhead);
			outTrackSet.diag.clutterOverflowCount = totalClutterOverflows_;
			outTrackSet.diag.quietFrames = quietFrames_;
			return false;
		}
		return ResolveAt(cfg, previous, refinePlanes, outTrackSet);
	}
}
