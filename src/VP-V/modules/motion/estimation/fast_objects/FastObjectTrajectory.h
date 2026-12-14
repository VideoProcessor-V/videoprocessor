// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Stage B: camera-stabilized multi-frame window mapping (Cramer-Rao covariance propagation),
// exact Hungarian GNN association, bounce/impulse two-leg stitching, BIC 4-model trajectory
// classifier (LinearGlide / Ballistic / Impulse / Clutter), 2.5D perspective depth kinematics,
// motion-blur tangent alignment & online shutter estimator, 64x36 clutter-hotspot auto-mask,
// and lightweight session ball appearance prior.
// Pure C++14/17, deterministic, zero static/thread_local mutable state.
#pragma once

#include <cstdint>

#include "FastObjectTypes.h"

namespace FastObjects
{
	// One stabilized observation mapped into frame t's world-plane coordinates (source px, top-left origin).
	struct WindowSample
	{
		double tauSec = 0.0;           // Time offset relative to target frame t (seconds; 0 at frame t)
		double dtStepSec = 0.0;        // Inter-frame duration at this sample (seconds, for shutter estimate)
		double x = 0.0;                // Stabilized centroid X in frame t source px
		double y = 0.0;                // Stabilized centroid Y in frame t source px
		double covXX = 1.0;            // 2x2 measurement covariance R_k in source px^2
		double covXY = 0.0;
		double covYY = 1.0;
		double radiusPx = 1.0;         // Deconvolved minor-axis radius r_est (source px)
		double streakLenPx = 0.0;      // Deconvolved blur streak length L_est (source px)
		double streakDirX = 1.0;       // Stabilized principal streak unit vector X
		double streakDirY = 0.0;       // Stabilized principal streak unit vector Y
		double intSnr = 4.0;           // Integrated SNR
		bool overlapsMask = false;     // P8 Label::Overlay or CE-WATER waterProb >= 0.5
		bool nearLargeObject = false;  // Within 2*r + blockSize of a large P8 Label::Object
		bool nearObjectContact = false;// Adjacent to any P8 Label::Object (includes thin racquets / sticks / bats)
		double camVxSec = 0.0;         // Local camera optical flow X at sample (stabilized -> sensor exposure velocity)
		double camVySec = 0.0;         // Local camera optical flow Y at sample
		bool hasCamFlow = false;
	};

	struct TrajectoryClassification
	{
		TrajectoryType type = TrajectoryType::Unknown;
		double p0x = 0.0, p0y = 0.0;   // Fitted position at tau = 0 (source px)
		double vxSec = 0.0, vySec = 0.0; // Instantaneous velocity at tau = 0 (source px/s)
		double axSec2 = 0.0, aySec2 = 0.0; // Acceleration (source px/s^2)
		double nextDispX = 0.0, nextDispY = 0.0; // Predicted displacement p(pairSec) - p(0) (source px)
		double chi2 = 0.0;
		double bic = 0.0;
		double bicMargin = 0.0;        // Runner-up valid BIC minus winning BIC
		int modelDof = 0;

		bool hasImpulse = false;
		double impulseTauSec = 0.0;    // Vertex time offset relative to frame t (seconds)
		double impulseX = 0.0, impulseY = 0.0;
		double vMinusX = 0.0, vMinusY = 0.0;
		double vPlusX = 0.0, vPlusY = 0.0;

		bool usedPerspectiveDepth = false;
		double radiusAtZero = 0.0;
		double radiusRatePerSec = 0.0;

		double blurAlignFactor = 1.0;  // g_blur in (0, 1]
		double shutterEst = 0.0;       // Online median shutter fraction tau_s in [0, 1]
		bool blurStretched = false;
		int velocityReversals = 0;
		bool rejectedStationary = false;
		bool rejectedOscillatory = false;
		bool rejectedIncoherent = false;
		bool rejectedMaskOverlap = false;
	};

	// Pure stateless BIC 4-model classifier over N stabilized samples in frame t's coordinates.
	// Evaluates LinearGlide (d=4 CV / d=5 drag), Ballistic (d=6), Impulse (d=7 / d=8 shared gravity),
	// 2.5D perspective depth, motion-blur tangent alignment, and explicit Clutter null/oscillatory/chi2/mask gates.
	TrajectoryClassification ClassifyTrajectoryWindow(
		const Config& cfg,
		const WindowSample* samples,
		int count,
		double pairSeconds,
		const CameraModel::Rect& picture);

	// Exact O(N^3) Hungarian minimum-cost assignment on an nRows x nCols matrix (max 32x32, zero heap allocs).
	// Costs >= forbiddenCost are treated as disallowed edges. OutRowToCol[r] receives assigned col or -1.
	void SolveHungarian32(
		int nRows,
		int nCols,
		const double cost[kMaxTracksHardCap][kMaxBlobs],
		double forbiddenCost,
		int outRowToCol[kMaxTracksHardCap]);

	// One frame's Stage A detections + camera model stored in the 13-frame look-ahead/back ring.
	struct FrameObservation
	{
		uint64_t frameIndex = 0;
		double timestampSec = 0.0;
		double dtFromPrevSec = 0.0;
		CameraModel::Params camPrevToCur;
		bool camPrevUsable = false;
		double camSigmaPx = 0.0;
		CameraModel::Rect picture;
		BlobCandidate blobs[kMaxBlobs];
		uint32_t blobCount = 0;
		bool causalMode = false;
		bool chromaUsed = false;
		bool usedCameraFallback = false;    // M7-1: camera model recovered by 2-DOF pan fallback
		bool cameraBridgeOnly = false;      // M7-2: camera-only bridge entry on 1-frame clutterOverflow (no blobs/ResolveAt)
		// Optional non-owning P8 guard-grid pointers (used ONLY synchronously during PushFrame to detect P8 occlusion).
		const uint8_t* blockLabels = nullptr;
		const uint8_t* blockExcluded = nullptr;
		int guardGridW = 0;
		int guardGridH = 0;
		double guardBlockSrcPx = 16.0;
		// M9: Optional non-owning working luma pair (Y_{t-1}, Y_t) for synchronous Stage B.5 template continuity
		// during association (cleared before PushFrame returns).
		const float* assocLumaPrev = nullptr;
		const float* assocLumaCur = nullptr;
		const uint16_t* assocLumaPrevU16 = nullptr;
		const uint16_t* assocLumaCurU16 = nullptr;
		int assocLumaW = 0;
		int assocLumaH = 0;
		float assocLumaScale = 2.0f;
		uint32_t frameHotspotSuppressed = 0;
		uint32_t frameBirthsRefused = 0;
		uint32_t frameTemplateRejected = 0;
		uint32_t frameBounceAssociations = 0;
		uint32_t frameSprtOccludedCoasts = 0;
		bool resolveClutterEffectsApplied = false;
		bool resolvePriorEffectsApplied = false;
		bool valid = false;
	};

	// Lightweight exponentially smoothed session ball appearance prior (soft priority only).
	struct SessionBallPrior
	{
		double polarityScore = 0.0;    // In [-1, 1]
		double meanCb = 0.0;
		double meanCr = 0.0;
		double meanRadiusPx = 0.0;
		double minRadiusPx = 0.0;
		double maxRadiusPx = 0.0;
		bool hasChroma = false;
		uint32_t updates = 0;

		void Reset()
		{
			polarityScore = 0.0;
			meanCb = 0.0;
			meanCr = 0.0;
			meanRadiusPx = 0.0;
			minRadiusPx = 0.0;
			maxRadiusPx = 0.0;
			hasChroma = false;
			updates = 0;
		}
	};

	// Stateful Stage B multi-hypothesis tracker owning the 13-frame observation ring,
	// active/coasting tracks, 64x36 clutter-hotspot auto-mask, and session appearance prior.
	class TrajectoryTracker
	{
	public:
		TrajectoryTracker();

		// Clears tracks, ring, and clutter hotspots (called on scene cut / flash / resync).
		// Preserves SessionBallPrior across cuts within the same source.
		void ResetScene();

		// Full reset including SessionBallPrior (called on source / resolution / channel change).
		void ResetSession();

		// Pushes a new frame's Stage A blobs into the ring buffer (monotonic frameIndex).
		// Automatically advances sequential association + bounce stitching up to this frame.
		void PushFrame(const Config& cfg, const FrameObservation& obs);

		// Resolves and classifies all tracks at `targetFrameIndex` using the full available window
		// [target - W_b, target + W_a] in the ring. Populates `outSet` (prior to Stage B.5 refinement).
		// If targetFrameIndex is the latest frame in the ring (W_a == 0), flags causalMode visibly.
		bool ResolveAt(const Config& cfg, uint64_t targetFrameIndex, FastObjectTrackSet& outSet);

		// Queries whether any active or coasting track currently exists (includes unconfirmed seeds).
		bool HasActiveOrCoastingTracks() const;

		// M9: Queries whether any CONFIRMED (Valid / Predicted / Coasting) track currently exists.
		// Used by the clutter-proof Dormant idle timer so stray unconfirmed 1-frame clutter blobs never keep Dormant awake.
		bool HasConfirmedOrCoastingTracks() const;

		// Queries whether any unconfirmed multi-frame (2..3 pt) actively observed compact ball-like tentative track
		// is currently building toward Stage B confirmation (strong SNR or NVOF/template corroborated, non-Clutter).
		bool HasPromisingTentativeTrack() const;

		// M9: Read-only predicted active-tile hints for the next frame (priority 0 = confirmed/coasting, 1 = tentative 2-pt).
		struct PredictedTileHint
		{
			float cx = 0.0f;
			float cy = 0.0f;
			float padPx = 0.0f;
			uint32_t priority = 2u;
			bool wantChroma = true;
		};
		uint32_t CollectPredictedHints(
			const CameraModel::Params& camPrevToCur,
			bool camPrevUsable,
			double dtSec,
			const CameraModel::Rect& picture,
			PredictedTileHint* outHints,
			uint32_t cap,
			uint32_t lagSteps = 1u) const;

		// M9: Public read-only hotspot suppression query for Dormant scout candidates.
		bool IsPointHotspotSuppressed(float x, float y, const CameraModel::Rect& picture) const;
		uint32_t LastTemplateRejected() const { return lastTemplateRejected_; }
		uint32_t LastPeriodicLatticeRejected() const { return lastPeriodicLatticeRejected_; }
		uint32_t LastBounceAssociations() const { return lastBounceAssociations_; }
		uint32_t LastSprtOccludedCoasts() const { return lastSprtOccludedCoasts_; }

		// Diagnostic accessors (read-only).
		const SessionBallPrior& Prior() const { return sessionPrior_; }
		// Diagnostics only (truth-set harness): the live track records after the latest PushFrame.
		struct DebugTrack
		{
			uint32_t id = 0;
			bool confirmed = false;
			int historyCount = 0;
			uint32_t coastFrames = 0;
			uint64_t lastFrame = 0;
			float lastCx = 0.0f, lastCy = 0.0f, lastRadius = 0.0f, lastIntSnr = 0.0f;
			uint8_t lastType = 0;
			bool occludedByP8 = false;
		};
		uint32_t DebugTracks(DebugTrack* out, uint32_t cap) const
		{
			uint32_t n = 0;
			for (uint32_t i = 0; i < kMaxTracksHardCap && n < cap; ++i)
			{
				const TrackRecord& t = tracks_[i];
				if (!t.active || t.historyCount <= 0)
					continue;
				DebugTrack& d = out[n++];
				const TrackPoint& p = t.history[t.historyCount - 1];
				d.id = t.id;
				d.confirmed = t.confirmed;
				d.historyCount = t.historyCount;
				d.coastFrames = t.coastFrames;
				d.lastFrame = p.frameIndex;
				d.lastCx = p.blob.cx;
				d.lastCy = p.blob.cy;
				d.lastRadius = p.blob.radiusPx;
				d.lastIntSnr = p.blob.intSnr;
				d.lastType = static_cast<uint8_t>(t.lastType);
				d.occludedByP8 = t.occludedByP8;
			}
			return n;
		}
		uint32_t LastBirthsRefused() const { return lastBirthsRefused_; }
		// FC #10: frames in which the bright clutter-storm ceiling withheld ball-birth promotion (cumulative per session).
		uint32_t StormSuppressed() const { return stormSuppressed_; }
		// Diagnostics only: (track, blob) pairs within 4 radii + 8 px of the prediction that a gate refused in the latest
		// association (reason 1 polarity, 2 birth radius, 3 max jump, 4 long-jump SNR, 5 streak axis, 6 kinematic chi2,
		// 7 flux, 8 radius).
		struct DebugReject
		{
			uint32_t trackId = 0;
			uint32_t blob = 0;
			uint8_t reason = 0;
			int history = 0;
		};
		static constexpr uint32_t kDebugRejectCap = 64;
		uint32_t DebugRejects(const DebugReject** out) const { *out = debugRejects_; return debugRejectCount_; }
		float HotspotHeatAt(float x, float y, const CameraModel::Rect& picture) const;

	private:
		struct TrackPoint
		{
			uint64_t frameIndex = 0;
			double timestampSec = 0.0;
			double dtFromPrevSec = 0.0;
			BlobCandidate blob;
			double nis = 0.0;
			bool crossingAmbiguous = false;
			bool templateVerified = false;
			bool nvofSupported = false;
			bool polarityFlipped = false;
			bool bounceRestitutionUsed = false;
			bool lensCorroborated = false;
			bool usedLensTolerance = false;
			double lensVarPx2 = 0.0;
			double lensAxisX = 1.0;
			double lensAxisY = 0.0;
			bool valid = false;
		};

		struct TrackRecord
		{
			uint32_t id = 0;
			bool active = false;
			bool confirmed = false;
			bool priorMatched = false;
			bool polarityFlipSurvived = false;
			bool polarityFlipStitched = false;
			bool templateVerified = false;
			TrajectoryType lastType = TrajectoryType::Unknown;
			double lastNis = 0.0;
			double sprtLlr = 0.0;          // Sequential Wald SPRT log-likelihood ratio in [B, A]
			bool sprtConfirmedOnce = false;
			double coastElapsedSec = 0.0;
			uint32_t coastFrames = 0;
			// M7-2: WLS fitted kinematic state cached at last confirmation for multi-frame occlusion coasting.
			bool hasFittedState = false;
			uint64_t fittedFrameIndex = 0;
			double fittedTimestampSec = 0.0;
			double fittedX = 0.0;
			double fittedY = 0.0;
			double fittedVxSec = 0.0;
			double fittedVySec = 0.0;
			double fittedAxSec2 = 0.0;
			double fittedAySec2 = 0.0;
			double fittedPosVarPx2 = 1.0;
			double fittedVelVarPx2PerSec2 = 0.0;
			double fittedAccVarPx2PerSec4 = 0.0;
			double fittedSpanSec = 0.0;
			// M7-AUD-M1: Orthogonal Gram-Schmidt basis offsets on [-T, 0] for exact Gauss-Markov extrapolation variance.
			double fittedTauMeanSec = 0.0;
			double fittedQMeanSec2 = 0.0;
			double fittedBetaQSec = 0.0;
			bool occludedByP8 = false;
			uint32_t occludedCoastFrames = 0;
			uint64_t relockFrameIndex = 0;
			bool hasRelockFrame = false;
			int8_t polarity = 0;
			double emaFlux = 0.0;
			double emaChromaFlux = 0.0;
			double emaRadiusPx = 0.0;
			double emaCb = 0.0;
			double emaCr = 0.0;
			bool hasChroma = false;
			double lastBgLuma = 0.0;
			// Circular/shifted history of up to kWindowRingCapacity associated observations.
			TrackPoint history[kWindowRingCapacity];
			int historyCount = 0;
		};

		int FindRingSlot(uint64_t frameIndex) const;
		bool ComposeHomographyBetween(uint64_t fromFrame, uint64_t toFrame, CameraModel::Params& outH, double& outAccumCamVarPx2) const;
		void DecayHotspots(double dtSec, double decaySec);
		void AddHotspotHeat(float x, float y, const CameraModel::Rect& picture, float amount);
		bool IsHotspotSuppressed(float x, float y, const CameraModel::Rect& picture) const;
		void UpdateSessionPrior(const TrackRecord& trk);
		double SessionPriorBonus(const Config& cfg, const BlobCandidate& b) const;
		static void UpdateTrackFittedStateFromClassification(
			const WindowSample* win, int winCount, const TrajectoryClassification& cls,
			uint64_t frameIdx, double timestampSec, double dtStep, TrackRecord& trk);
		void ConfirmTrackIncrementally(const Config& cfg, int latestSlot, TrackRecord& trk);
		void AssociateLatestFrame(const Config& cfg, int latestSlot);
		void AttemptImpulseStitching(const Config& cfg, int latestSlot);
		void PruneExpiredTracks(const Config& cfg);

		FrameObservation ring_[kWindowRingCapacity];
		int ringCount_ = 0;
		uint64_t latestFrameIndex_ = 0;
		bool hasLatestFrame_ = false;

		TrackRecord tracks_[kMaxTracksHardCap];
		uint32_t nextTrackId_ = 1;

		float hotspotHeat_[kHotspotGridCells];
		CameraModel::Rect lastHotspotPicture_{};
		SessionBallPrior sessionPrior_;
		uint32_t lastHotspotSuppressed_ = 0;
		uint32_t lastBirthsRefused_ = 0;
		uint32_t stormSuppressed_ = 0;
		uint32_t lastTemplateRejected_ = 0;
		uint32_t lastPeriodicLatticeRejected_ = 0;
		uint32_t lastBounceAssociations_ = 0;
		uint32_t lastSprtOccludedCoasts_ = 0;
		DebugReject debugRejects_[kDebugRejectCap];
		uint32_t debugRejectCount_ = 0;   // births refused at the live-track cap in the latest frame
	};
}
