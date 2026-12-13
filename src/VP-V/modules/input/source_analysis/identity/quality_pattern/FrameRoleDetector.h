// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// The ONE copy of the picture-only P15 / P15c frame-role detector (quality_pattern owns it; temporal detail, repair and motion are
// readers of the QualityPattern::Record it publishes, never owners of a second detector). Moved here unchanged in behaviour from
// repair/temporal_detail/v2/TdV2FrameRole.h (FP3, OPERATING-RULES 16: one computation per shared unit; conformance-repair-td-scaling T10).
//
// Frame-level only: it consumes one FrameRoleEvidence per unique frame (score, step summary, grid period, exact-copy fractions, cut /
// fade / flash / resync flags, optional forensic cues) and emits the exact 64-byte QualityPattern::Record. The pixel measures that FILL
// the evidence on the CPU (coding-grid stand-in, non-block step estimator, A2e prior, aligned sharpness) stay in temporal_detail; the
// live producer (QualityPatternProducer.h) fills it from the shared P16 per-frame summary instead.
//
// It includes no repair/temporal_detail header. Visible counters (DetectorCounters) replace the old StandInRegistry pointer; a
// reader that owns a stand-in ledger maps them onto it (TdV2FrameRoleInput.h). C++14/17, no Windows headers.
#pragma once

#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternRecord.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

namespace QualityPattern
{
	// Strictly numerical floor for ratio/variance denominators.
	constexpr double kRoleNumFloor = 1e-9;

	// Full-frame exact-copy cadence fraction: at least 15/16 (= 0.9375) of active cells identical to N-1 or N-2,
	// allowing up to 1/16 edge/overlay border cells without breaking 3:2 pulldown repeat detection.
	constexpr double kFullFrameCopyFrac = 15.0 / 16.0;

	// Q8.8 fixed-point scale (2^8 = 256) matching QualityPattern::Record stepMean/stepP90/stepMax layout.
	constexpr double kQ88Scale = 256.0;

	// 3-sigma Gaussian tail multiplier (P(z > 3) = 0.135% one-sided).
	constexpr double kBlockingRatioSigma = 3.0;

	// Forensic Blind Keyframe / Peak switches (Pass 3B, TD-GOP-PEAK-V2). Plain data: the temporal_detail Config maps onto it
	// (TdV2::ForensicPeakV2ConfigFromConfig); strictly default OFF at enableForensicGopPeakV2.

	struct ForensicPeakV2Config
	{
		bool enableForensicGopPeakV2 = false;
		bool enableSkipGrainFreeze = true;
		bool enableAcSparsity = true;
		bool enableInnovationBidir = true;
		bool enableCadenceLock = true;
	};

	struct ForensicFrameSignals
	{
		// Signal 1: SKIP-block / temporal grain-freeze fraction in [0, 1].
		// High -> deep B-frame freezing film grain; Low -> fresh grain / Peak.
		double skipGrainFreezeFrac = 0.0;
		size_t grainActiveCells = 0;
		bool hasSkipGrainFreeze = false;

		// Signal 2: Grain-free 8x8 AC transform sparsity pi_0 in [0, 1].
		// Immune to HEVC/AV1 in-loop deblocking + SAO/CDEF; tracks relative QP directly.
		double acSparsityPi0 = 0.0;
		size_t texturedAcBlocks = 0;
		bool hasAcSparsity = false;

		// Signal 3a: Motion-compensated grain-free innovation reset (median cell RMS / quantSigma).
		// Signal 3b: Bidirectional clean-band prediction asymmetry ratio in [0, 1]:
		//   |X_clean(t) - 0.5*(warp(t-1) + warp(t+1))| / (0.5*(|X_clean(t) - warp(t-1)| + |X_clean(t) - warp(t+1)|)).
		double innovationResetRatio = 0.0;
		double bidirAsymmetryRatio = 0.0;
		size_t innovationCells = 0;
		bool hasInnovation = false;
		bool hasBidirAsymmetry = false;

		// Composite forensic peak score in [0, 1] (equal-weight average over active valid cues).
		double compositePeakScore = 0.5;
		int activeCueCount = 0;
		bool valid = false;
	};

	// Pass 4 Fix 3: Normalize clean innovation ratio by its sliding-window median to eliminate tanh saturation
	// on moving/grainy real footage (centered bijection: ratio == median -> 0.5, 2x median -> 0.88, 0.5x -> 0.27).
	// When no sliding-window median is supplied (windowMedian <= 0), falls back to single-frame 3-sigma scale.
	double NormalizeInnovationCue(double innovationRatio, double windowMedian = 0.0);

	// Pass 3B + Pass 4 Fix 3: General Mini-GOP ({2, 3, 4, 5, 6, 8, 12, 16} unique frames) phase-folded rhythm lock
	// with 2-tier peak support (primary + secondary peak phase for asymmetric e.g. 3+5 GOPs),
	// AlignedSharpness precision gating, U7 post-cut I-frame seeding, and full s3.5 cut/fade/flash/resync/repeat contract.
	class ForensicGopCadenceLock
	{
	public:
		static constexpr int kNumCandidatePeriods = 8;
		static constexpr int kCandidatePeriods[kNumCandidatePeriods] = { 2, 3, 4, 5, 6, 8, 12, 16 };
		static constexpr size_t kMaxHistorySamples = 32; // >= 2 full cycles of longest period (16)
		// 2-sigma statistical separation between peak phase mean and non-peak phase mean (95% confidence).
		static constexpr double kMinLockSeparationZ = 2.0;

		void ResetAll();

		// s3.5 Hard Cut (U7): wipe previous shot's lock completely, reset unique index to 0,
		// and seed frame 0 post-cut as a high-prior new-shot I-frame anchor.
		void OnHardCut();

		// s3.5 Resync / Discontinuity / Seek: cold-start wipe WITHOUT blindly seeding frame 0 as an I-frame!
		void OnResync();

		// s3.5 Fade / Dissolve: suspend cadence-lock updates & peak scoring until fade clears.
		void OnFade();

		// s3.5 Flash / Strobe (P4): skip flash frame in accumulator, advancing uniqueFrameIndex_ ONLY
		// so a locked Mini-GOP phase stays 100% intact across a 1-frame flash!
		void OnFlash();

		// s3.5 3:2 Pulldown Repeat (dt == 0 / exact-copy): NEVER advance uniqueFrameIndex_ or push into accumulator!
		void OnPulldownRepeat();

		// Missing/late evidence for a unique frame: advance uniqueFrameIndex_ so locked Mini-GOP phase stays aligned.
		void OnMissingUniqueFrame();

		// Push a unique non-fade, non-flash, non-repeat frame score (and optional AlignedSharpness score in [0, 1]
		// for precision-gated cadence lock) and return its assigned unique source-frame index.
		uint64_t PushUniqueFrame(double score, int sourceBits, bool& outWasPostCutSeed, double alignedSharpness = -1.0);

		bool IsLocked() const { return lockedPeriod_ > 0 && lockedPhase_ >= 0; }
		int LockedPeriod() const { return lockedPeriod_; }
		int LockedPhase() const { return lockedPhase_; }
		int SecondaryPhase() const { return secondaryPhase_; }
		double LockSeparationZ() const { return lockSeparationZ_; }
		bool IsFadeSuspended() const { return fadeSuspended_; }
		uint64_t UniqueFrameIndex() const { return uniqueFrameIndex_; }

		bool IsSecondaryPeakPhase(uint64_t uniqueIdx) const;

		bool IsPeakPhase(uint64_t uniqueIdx) const;

		uint64_t CutResetCount() const { return cutResetCount_; }
		uint64_t FadeSuspendCount() const { return fadeSuspendCount_; }
		uint64_t FlashSkipCount() const { return flashSkipCount_; }
		uint64_t ResyncResetCount() const { return resyncResetCount_; }
		uint64_t PulldownRepeatSkipCount() const { return pulldownRepeatSkipCount_; }

	private:
		struct CadenceSample
		{
			uint64_t uniqueIdx = 0;
			double score = 0.0;
			double alignedScore = 0.0;
			bool hasAligned = false;
		};

		void RecomputeLock(int /*sourceBits*/);

		std::deque<CadenceSample> samples_;
		uint64_t uniqueFrameIndex_ = 0;
		int lockedPeriod_ = 0;
		int lockedPhase_ = -1;
		int secondaryPhase_ = -1;
		double lockSeparationZ_ = 0.0;
		bool postCutIFramePending_ = false;
		bool fadeSuspended_ = false;
		uint64_t cutResetCount_ = 0;
		uint64_t fadeSuspendCount_ = 0;
		uint64_t flashSkipCount_ = 0;
		uint64_t resyncResetCount_ = 0;
		uint64_t pulldownRepeatSkipCount_ = 0;
	};

	// L1: Optional GPU-computed forensic summary & P10g grid hook for zero-copy 4K60 frame-role classification
	// (avoids CPU pixel downloads when GPU reduction passes populate these 4 unitless summary scalars).
	struct GpuForensicSummaryHook
	{
		double skipGrainFreezeFrac = -1.0;   // [0, 1] when >= 0
		double acSparsityPi0 = -1.0;         // [0, 1] when >= 0
		double innovationResetRatio = -1.0;  // >= 0 when valid
		double bidirAsymmetryRatio = -1.0;   // [0, 1] when >= 0
		int grainCellPx = 0;                 // Upstream P10-D6 grain block edge (e.g. 16 or 32 at 4K)
		bool valid = false;

		ForensicFrameSignals ToSignals(const ForensicPeakV2Config& cfg, double innovationWindowMedian = 0.0) const;
	};

	// Picture-only evidence supplied per unique frame (ZERO bitstream/encoder side data).
	struct FrameRoleEvidence
	{
		uint64_t seq = 0;
		double qualityScore = 0.0;        // 0..1 (1 = sharpest/cleanest)
		double stepMean = 0.0;            // Q8.8-encoded into QualityPattern::Record
		double stepP90 = 0.0;
		double stepMax = 0.0;
		uint16_t periodX = 0;
		uint16_t periodY = 0;
		double exactCopyFracPrev1 = 0.0;  // Fraction of cells matching N-1
		double exactCopyFracPrev2 = 0.0;  // Fraction of cells matching N-2
		bool isCut = false;               // External P4 / U7 hard-cut flag
		bool isFade = false;              // External P4 / U7 fade flag
		bool isFlash = false;             // External P4 1-frame flash/strobe flag (s3.5)
		bool isResyncOrDiscontinuity = false; // External VpIndicator kFull|kContinuity / seek / span-invalid flag (s3.5)
		bool isPulldownRepeat = false;    // External 3:2 pulldown repeat / dt == 0 flag (s3.5)
		double forensicPeakScore = -1.0;  // Optional Pass 3B compositePeakScore in [0, 1]
		bool hasForensicScore = false;    // True when forensicPeakScore was populated by ComputeForensicFrameSignals
		// Pass 4 Fix 3: Raw innovation ratio + cue count for sliding-window median normalization inside FrameRoleDetector,
		// and AlignedSharpness agreement score for precision-gated cadence locking.
		double rawInnovationRatio = -1.0;
		int forensicActiveCueCount = 0;
		double alignedSharpnessScore = -1.0;
		bool hasAlignedSharpness = false;
		GpuForensicSummaryHook gpuForensicSummary{}; // L1: optional zero-copy GPU forensic summary + P10g grid hook
		int sourceBits = 10;

		void ApplyForensicSignals(const ForensicFrameSignals& sig);

		void ApplyGpuForensicSummary(const ForensicPeakV2Config& cfg, double innovationWindowMedian = 0.0);
	};

	// ---- Picture-Only P15 / P15c Frame-Role Detector (plan s2.1 D10 & s3.2 TD-S2) ----

	enum class AbstainReason : uint8_t
	{
		None = 0,
		CutReset,
		FadeActive,
		InsufficientWindow,
		LowRhythmContrast,
		NonFiniteEvidence,
		FlashAbstained,
		ResyncReset,
		Count
	};

	const char* AbstainReasonToken(AbstainReason r);

	struct FrameRoleDecision
	{
		QualityPattern::Record record{};  // Exact 64-byte skeleton POD
		AbstainReason abstain = AbstainReason::None;
		bool produced = false;
		// Pending frames flushed in sequence order before a cut or lead reduction with available reduced lead (marked provisional; zero silent drops).
		std::vector<FrameRoleDecision> flushedBeforeCut;
		// Pass 3B forensic cadence observability (always default-inert when enableForensicGopPeakV2 == false).
		bool cadenceLocked = false;
		int lockedGopPeriod = 0;
		int lockedGopPhase = -1;
		int lockedSecondaryPhase = -1;
		bool postCutIFrameSeeded = false;
		bool cadencePromotedPeak = false;
	};

	// Visible counters of every degraded or provisional path of the detector (no silent fallbacks). A reader that keeps a stand-in
	// ledger maps these onto it; nothing here is log-only.
	struct DetectorCounters
	{
		uint64_t pushes = 0;                    // frames pushed (every PushAndClassify call)
		uint64_t causalPushes = 0;              // pushes classified at lead < 2 (provisional, causal)
		uint64_t nonFiniteEvidence = 0;         // non-finite evidence or invalid sourceBits closed to an abstain record
		uint64_t flashAbstained = 0;            // 1-frame flash abstains
		uint64_t fadeCadenceSuspended = 0;      // fade frames with the forensic cadence lock suspended (forensic config on only)
		uint64_t endOfStreamFlushes = 0;        // FlushEndOfStream calls
		uint64_t causalFlushes = 0;             // ClassifyLatestCausal calls
		uint64_t leadReduced = 0;               // records emitted with fewer frames ahead than leadFrames_ (flush at a short queue / stream end)
	};

	class FrameRoleDetector
	{
	public:
		// Standard sliding-window capacity: 2 past + center + 2 ahead = 5 core slots (history kept up to 9 for robust MAD).
		static constexpr size_t kMaxWindowFrames = 9;
		static constexpr uint8_t kMaxLeadFrames = 2;

		explicit FrameRoleDetector(
			uint8_t leadFrames = kMaxLeadFrames,
			const ForensicPeakV2Config& forensicCfg = ForensicPeakV2Config{})
			: leadFrames_(leadFrames > kMaxLeadFrames ? kMaxLeadFrames : leadFrames)
			, forensicCfg_(forensicCfg)
		{
		}

		void SetForensicConfig(const ForensicPeakV2Config& cfg) { forensicCfg_ = cfg; }
		const ForensicPeakV2Config& ForensicConfig() const { return forensicCfg_; }
		const ForensicGopCadenceLock& CadenceLock() const { return cadenceLock_; }

		void SetLeadFrames(uint8_t leadFrames, std::vector<FrameRoleDecision>* flushedOut = nullptr);

		uint8_t LeadFrames() const { return leadFrames_; }

		void Reset();

		uint64_t AbstainCount(AbstainReason r) const;

		const DetectorCounters& Counters() const { return counters_; }

		// Visible counter of un-emitted buffered frames dropped via Reset() or window eviction (Rule 4).
		uint64_t DroppedRecordCount() const { return droppedCount_; }

		size_t WindowSize() const { return window_.size(); }

		// Push the latest arriving frame and classify the frame at delay `leadFrames_` (0 => causal P15c, 2 => P15).
		FrameRoleDecision PushAndClassify(const FrameRoleEvidence& ev);

		// Push a frame whose evidence does not exist (a late or missing reading): closes through the non-finite path, visibly. Earlier pending
		// frames are flushed in order, the frame itself gets an Unknown record without kValidRole (abstain NonFiniteEvidence) and is counted in
		// Counters().nonFiniteEvidence. Never guesses a role from nothing (no silent fallback).
		FrameRoleDecision PushMissingEvidence(uint64_t seq, int sourceBits = 0,
			bool isCut = false, bool isFade = false, bool isFlash = false, bool isResync = false);

		// Flush ALL remaining un-emitted buffered frames at stream end in sequence order (each with its available
		// reduced lead, marked provisional, and marked emitted so repeated calls produce zero duplicates).
		std::vector<FrameRoleDecision> FlushEndOfStream();

		// Flush the latest buffered frame causally (lead = 0, marked provisional, never duplicating an already-emitted frame).
		// Any earlier un-emitted buffered entries are flushed first in strictly monotonic sequence order into `flushedBeforeCut`.
		FrameRoleDecision ClassifyLatestCausal();

	private:
		struct WindowEntry
		{
			FrameRoleEvidence ev;
			bool emitted = false;
			uint64_t uniqueIdx = 0;
			bool hasUniqueIdx = false;
			bool isPostCutIFrameSeed = false;
		};

		void RecordInnovationSample(const FrameRoleEvidence& e);

		double CurrentInnovationMedian() const;

		double EffectiveScore(const FrameRoleEvidence& e) const;

		void StampCadenceTelemetry(FrameRoleDecision& dec) const;

		static uint16_t ToQ88(double v);

		static bool IsExactCopy(const FrameRoleEvidence& e, uint8_t& outFlags);

		FrameRoleDecision Abstain(
			FrameRoleDecision& dec,
			AbstainReason reason,
			uint64_t seq,
			uint8_t leadUsed,
			bool emitRecord,
			bool forceProvisional = false);

		FrameRoleDecision ClassifyTarget(size_t targetIdx, const FrameRoleEvidence& target);

		FrameRoleDecision ClassifyTargetWithLead(
			size_t targetIdx,
			const FrameRoleEvidence& target,
			uint8_t leadUsed,
			bool forceProvisional = false);

		uint8_t leadFrames_ = kMaxLeadFrames;
		ForensicPeakV2Config forensicCfg_{};
		ForensicGopCadenceLock cadenceLock_{};
		std::deque<double> innovationHistory_;
		std::deque<WindowEntry> window_;
		std::array<uint64_t, static_cast<size_t>(AbstainReason::Count)> abstainCounts_{};
		bool hasEmittedSeq_ = false;
		uint64_t lastEmittedSeq_ = 0;
		uint64_t droppedCount_ = 0;
		DetectorCounters counters_{};
	};
}
