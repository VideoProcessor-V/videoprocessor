// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// ChainEstimator (SID-C2b, doc 78 sections 2, 3, 8, 9b): the worker that runs the C1 chain units on the sampled lines of the source
// frames and publishes P14g `source_geometry`.
//
//   SourceFrameTap sink "chain"   (frame-analysis worker)   wants a plane ONLY when an evaluation is due (the governor's interval);
//        |                                                   copies just the LineSampler lines (integer codes, ~0.4 MB at 4K),
//        |                                                   attaches the consumed events + the source time, releases the plane.
//        v   bounded queue (1-2 jobs, NEWEST WINS, counted)
//   estimator worker thread       proposer -> verifier -> power probe -> ChainEvidence -> AxisReader (per axis: confident / UNSURE) -> HeldState::Publish.
//
// Nothing here runs on the render thread beyond three leaf-lock notes (NoteFrame, NoteEvent, NoteDiscontinuity) and the sealed-record
// read. The evaluation is a pure function of (lines, source time, flags): the same job sequence gives byte-identical records (the tests
// pin it; a dumped evidence ring replays exactly). Wall-clock reads only decide WHEN an evaluation runs (the CPU-share governor) and
// the reported cost; tests inject the clock.
//
// Event contract: the monitor calls NoteEvent(Cut | Blank | Fade, seq) when its analysis sees one; the event is consumed by the FIRST
// evaluation of a frame with seq >= the event's seq (each cut is a shot for ChainEvidence's per-shot cap and the flags go to the log; a job
// replaced by a newer one hands its consumed events to the replacement; while both axes are confident an event pulls the next evaluation
// forward, at most once per second). The monitor reports events from its own analysis worker, so an evaluation that already ran may miss
// one: the next evaluation carries it (the readings are not timed by events any more). A discontinuity
// (NoteDiscontinuity, a stream-key change, a format change) resets everything at once and publishes a reset record whose evalSeq is the
// era's first sequence (one past the newest announced frame). A repeat (NoteRepeat) is
// skipped without consuming the due slot. The active area and the source time of a frame come from NoteFrame (the monitor's per-frame
// call on the render thread); a frame whose time is not known yet is extrapolated from the newest two, else skipped (counted).
//
// Revert window (owner-approved): NoteEvent(ClearWindow, seq) asks for the evidence window (both axes, ChainEvidence::Reset + the proposers, the
// path of a resync reset without the reader reset and without a reset record: the reading is a pure function of the evidence, so the next
// evaluation reads UNSURE until new evidence builds) to be cleared before the first evaluation of a frame with seq >= the event's. The monitor
// sends it at the END of a mixed (menu / overlay) episode that lasted at least one acquiring interval and at the first cut after one (WindowClearPolicy.h, debounced: a one-frame blip clears nothing); the estimator also clears at
// its own first cut after a HOLD evaluation. Black frames (Blank) and ordinary cuts never clear. A clear event pulls the next evaluation
// forward while the readings are confident, like any event, so the reading is re-made at once.
//
// Modes: Off (nothing runs, the sink is unregistered, the held record is reset), Shadow (published + logged, the classical decision
// stands; the record carries kFlagShadow), On (published; the consensus may use it). `Original pathway` = Off.
//
// Header + .cpp, C++14. One persistent worker thread, created the first time the estimator runs, joined by Stop() / the destructor.
#include "ChainEdgeStats.h"
#include "ChainEvidence.h"
#include "ChainJointLatch.h"
#include "ChainLatch.h"
#include "ChainStepMark.h"
#include "ChainEvidenceLog.h"
#include "ChainGovernor.h"
#include "ChainLines.h"
#include "ChainReading.h"
#include "ChainStatus.h"
#include "DescaleVerifier.h"
#include "EwaJincProbe.h"
#include "HdrNoiseFloor.h"
#include "InterlacedForensics.h"
#include "NeuralSrWitness.h"
#include "NullTables.h"
#include "PolyphaseProposer.h"
#include "PowerProbe.h"
#include "StaticPatchRankProbe.h"

#include <VP-V/core/LaneInterfaces.h>
#include <VP-V/modules/input/source_analysis/identity/SourceGeometryProduct.h>

#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace SourceIdentity
{
	namespace Chain
	{
		enum class EstimatorMode : int { Off = 0, Shadow = 1, On = 2 };
		// MenuHold / AbrStep (SID r2): ignored unless the safety rules are on, so off stays byte identical.
		enum class EstimatorEvent : int { Cut = 0, Blank = 1, Fade = 2, ClearWindow = 3, MenuHold = 4, AbrStep = 5 };
		// Stage S3 (PKG-SRCID-FLOOR): empirical floor evaluation policy (Off = theoretical only, Shadow = measure & log only, Live = replace floorCodes).
		enum class EmpiricalFloorMode : int { Off = 0, Shadow = 1, Live = 2 };

		// Every tunable is hidden tuning (doc 78 section 7; the README "Tuning (not in Config)" table), none is read from a config file yet.
		struct EstimatorSettings
		{
			SamplerSettings sampler;                                     // lines while acquiring (32 + 32)
			SamplerSettings samplerLatched = SamplerSettings::Latched(); // lines while both axes are confident (16 + 16)
			VerifierSettings verifier;
			ProposerSettings proposer;
			ProbeSettings probe;
			EvidenceSettings evidence;
			LatchSettings latch;                 // SID r2 R5 / R7: the asymmetric upscale latch (inert unless safetyRules)
			bool safetyRules = false;            // SID r2 rules R2 + R3 + R5 + R7 as one switch, default OFF (SetSafetyRules)
			// Stage S2 opt-in modules (2026-11-23 SourceID plan, ALL strictly OFF by default):
			JointLatchSettings jointLatch;       // OD-1 (ChainOrJoint) & OD-2 (G1 default <= 180 s, G2 enum) + R1 fundamental-harmonic selection
			StepMarkSettings stepMark;           // Fast ABR mid-stream size-step sentinel (mark -> 2-eval confirm -> backward void to t0)
			bool conventionDrivenProposals = false; // P3: prioritize classical A -> latched -> SourceGeometrySet conventional sizes
			bool useEmpiricalFloor = false;      // SHOULD-1 / EXP-8BIT: measure floorCodes via ChainEdgeStats::EstimateEmpiricalFloor
			// Stage S3 opt-in controls (ALL strictly OFF by default so existing behavior is byte-identical when OFF):
			EmpiricalFloorMode empiricalFloorMode = EmpiricalFloorMode::Off; // Shadow logs without altering decisions; Live replaces floorCodes (useEmpiricalFloor == true still activates Live)
			bool eightBitPromotion = false;      // When true, enables edgeStats.enabled, EmpiricalFloorMode::Live, and depth null-table selection
			bool useDepthNullTables = false;     // Selects bit-depth-stratified null tables via depthNullTables.Select(...)
			DepthNullTableSet depthNullTables = DepthNullTableSet::PlaceholderOnly();
			// SOTA #1-#5 opt-in (strictly OFF by default; Original pathway forces OFF):
			HdrNoiseSettings hdrNoise;
			NeuralSrSettings neuralSr;
			InterlacedSettings interlaced;
			StaticPatchRankSettings staticPatchRank;
			EwaJincSettings ewaJinc;
			ReadingSettings reading;
			GovernorSettings governor;
			EvidenceLogSettings log;
			int queueDepth = 1;                  // jobs waiting for the worker (1..2); a newer job replaces the oldest, counted
			int outputStepOverride = 0;          // 0 = detect from the samples; 4 = an 8-bit picture; 1 = 10-bit
			int latchedExactLines = 16;          // exact-stage lines while both axes are confident (a confident n always gets the exact stage)
			int confidentAxisExactLines = Narrowing::kConfidentAxisExactLines;   // lever, OFF (0 = all sampled lines): exact-stage lines of ONE
			                                                                   // confident axis while the other is still acquiring; SID-OPT step 3
			int clockRing = 64;                  // frames of (seq, source time, active area) remembered
			int eventCap = 64;                   // pending events kept (oldest dropped)
			int repeatCap = 16;                  // pending repeat marks kept
		};

		// Review M3: applies the measurement gates to CONSTRUCTION settings. evaluationBuild = Gates::kEvaluationBuild in the estimator;
		// false strips every closed-gate feature (bits returned in `held`), true keeps them (bits returned in `evaluation`).
		void ApplyConstructionGates(EstimatorSettings& s, bool evaluationBuild, uint32_t& held, uint32_t& evaluation);

		// Exact-stage lines of one axis for this evaluation (0 = all sampled lines): latchedExactLines while both axes are confident and the
		// monitor holds nothing out (latchedMode); confidentAxisExactLines for a confident axis whose OTHER axis is not (the lever, off by
		// default); otherwise all lines. Both confident without latchedMode (N2: natives held out) re-tests on all lines.
		inline int ExactLinesFor(const EstimatorSettings& s, bool latchedMode, bool thisAxisConfident, bool otherAxisConfident)
		{
			if (latchedMode)
				return s.latchedExactLines;
			if (s.confidentAxisExactLines > 0 && thisAxisConfident && !otherAxisConfident)
				return s.confidentAxisExactLines;
			return 0;
		}

		// Stage S2 (P3, doc 100 s2.2): convention-driven candidate list for one axis (derived from SourceGeometrySet, zero magic constants).
		// Priority order: (1) classical witness A's conventional size (if valid), (2) currently latched size (if valid),
		// (3) remaining non-parked conventional geometries for (rasterW, rasterH) via RatioForms, deduplicated within +-1 px.
		// When `conventionOnly == false`, remaining slots up to `maxCands` are filled from `extraProposed`.
		inline int BuildConventionCandidates(
			int axis,
			int axisLen,
			int rasterW,
			int rasterH,
			int classicalN,
			int latchedN,
			const int* extraProposed,
			int extraCount,
			bool conventionOnly,
			int* outCands,
			int maxCands)
		{
			if (axisLen < 16 || outCands == nullptr || maxCands <= 0)
				return 0;
			const int ax = axis == 0 ? 0 : 1;
			int count = 0;
			auto tryAdd = [&](int n, bool requireConventional) {
				if (count >= maxCands || n < 16 || n >= axisLen)
					return;
				if (requireConventional && !Scaling::GeometrySet::ConventionalAxis(n, axisLen, ax, rasterW, rasterH))
					return;
				for (int i = 0; i < count; ++i)
				{
					const int d = outCands[i] > n ? outCands[i] - n : n - outCands[i];
					if (d <= 1)
						return;
				}
				outCands[count++] = n;
			};

			// 1. Classical witness A's conventional size (when valid).
			tryAdd(classicalN, true);
			// 2. Currently latched conventional size (when valid).
			tryAdd(latchedN, true);
			// 3. All remaining non-parked conventional geometries on the delivered raster.
			std::size_t gCount = 0;
			const Scaling::GeometrySet::Geometry* geoms = Scaling::GeometrySet::Geometries(gCount);
			for (std::size_t i = 0; i < gCount && count < maxCands; ++i)
			{
				if (!geoms[i].apply)
					continue;
				double rx[2], ry[2];
				const int forms = Scaling::GeometrySet::RatioForms(geoms[i], rasterW, rasterH, rx, ry);
				for (int f = 0; f < forms && count < maxCands; ++f)
				{
					const double r = ax == 0 ? rx[f] : ry[f];
					tryAdd(RoundToInt(static_cast<double>(axisLen) * r), true);
				}
			}
			// 4. Extra proposer candidates (filtered by conventionOnly when safety rules are on).
			if (extraProposed != nullptr)
			{
				for (int i = 0; i < extraCount && count < maxCands; ++i)
					tryAdd(extraProposed[i], conventionOnly);
			}
			return count;
		}

		struct EstimatorCounters
		{
			uint64_t evaluations = 0;        // evaluations run
			uint64_t delivered = 0;          // frames taken (lines copied and queued)
			uint64_t dropped = 0;            // queued jobs replaced by a newer one (newest wins)
			uint64_t repeatsSkipped = 0;     // frames skipped as cadence repeats
			uint64_t noClock = 0;            // frames skipped: no source time known
			uint64_t unusable = 0;           // frames whose active area leaves no room for the lines
			uint64_t stale = 0;              // queued jobs of an earlier era / a stopped estimator
			uint64_t discontinuities = 0;    // resets
			uint64_t windowClears = 0;       // evidence-window clears (ClearWindow events consumed, first cut after a HOLD): no reset record
			uint64_t fadeShots = 0;          // SID r2 N2 (F1): evidence shots started by a black / fade without a cut (safety rules on only)
			uint64_t floorMeasured = 0;      // GEM-083 (shadow): evaluations where MeasuredFloorCodes was computed (observer or dump v4 active)
			LatchCounters latch;             // SID r2: latch entries / moves / releases by cause, held back, non-conventional (zero while the rules are off)
			// Stage S2 counters (all zero while Stage S2 switches remain OFF):
			JointLatchCounters jointLatch;
			StepMarkCounters stepMark;
			uint64_t r1HarmonicSelections = 0;
			uint64_t p3ConventionProposals = 0;
			uint64_t empiricalFloorEvals = 0;
			uint64_t empiricalFloorFallbacks = 0;
			// Stage S3 counters (Rule 4 explicit fallback / placeholder visibility):
			uint64_t empiricalFloorAllAxisFallbacks = 0;
			uint64_t empiricalFloorPartialAxisFallbacks = 0;
			uint64_t placeholderNullTableEvals = 0;
			uint64_t depthNullTableFallbacks = 0;
			// Pass-2 audit closure counters (M1, M3, M4, L2):
			uint64_t classicalFreshStaleDrops = 0;   // M1: classicalFresh rejected as stale (> 2x analysis interval)
			uint64_t p3ScreenOnlyCandidates = 0;     // M3: P3 two-pass screen-only candidates excluded from LLR
			uint64_t edgeStatsNullTableAbstains = 0; // M4: edgeStats abstained on Placeholder / mismatched NullStatKind
			uint64_t abrStepEventsEvicted = 0;       // L2: oldest abrStepEvents evicted at eventCap
			// SID fix 2026-11-28 (SidGates.h): runtime requests refused by a closed measurement gate (H2 / H3), and evaluations whose
			// S3 Live empirical floor was held to shadow because no calibrated depth null exists for it (M7).
			uint64_t gatedRuntimeRequests = 0;
			uint64_t liveFloorHeldNoCalibratedNull = 0;
			uint64_t abrMarksForJoint = 0;          // ABR marks taken as the joint latch's newest pre-step mark (review M4)
			// SOTA #1-#3 counters (zero while switches are OFF):
			uint64_t hdrLinearizedEvals = 0;
			uint64_t hdrDarkToeClamps = 0;
			uint64_t neuralSrDetections = 0;
			uint64_t neuralSrAbstains = 0;
			uint64_t interlacedBobDetections = 0;
			uint64_t interlacedWeaveDetections = 0;
			uint64_t interlacedAbstains = 0;
			uint64_t staticRankEvals = 0;
			uint64_t staticRankCliffsDetected = 0;
			uint64_t staticRankMotionAbstains = 0;
			uint64_t ewaJincVerifications = 0;
			uint64_t phaseRefineFallbacks = 0;
			uint64_t workerExceptions = 0;   // L3: uncaught exceptions caught in worker Run()
		};

		// What one evaluation tested, per axis and candidate (the calibration dump of the harness reads it; any other observer may).
		struct CandidateDetail
		{
			int nProposed = 0;           // the size asked for
			int n = 0;                   // the refined size (exact stage) or the coarse-refined size
			bool exact = false;          // verified on full lines (stat is the exact statistic), else coarse only
			bool screenOnly = false;     // M3: P3 two-pass Pass-1 screen only (hw=0, rep kernels, phase 0; excluded from LLR)
			double stat = 0.0;           // T of the stage named by `exact`
			double coarseStat = 0.0;
			int kernel = -1;             // best kernel (KernelBank index; exact stage only)
			double kernelMargin = 0.0;
			double familyMargin = 0.0;
			int linesGated = 0;          // informative lines (the line gate; exact stage only, else 0)
			bool informative = false;    // the estimator would use this candidate (judged, enough gated lines, not clustered away)
			bool evJudged = false;       // ChainEvidence::Judge reached its statistic (exact stage; the gate and the spatial agreement passed)
			double evStat = 0.0;         // that statistic: the trimmed mean over the gated AND unmasked lines (the LLR input); valid when evJudged
		};
		struct AxisDetail
		{
			bool have = false;           // the axis had lines
			int N = 0;                   // active-area size along the axis
			int lines = 0;               // lines offered
			bool probeRan = false, probeSeen = false;
			double floorCodes = 0.0;     // the (dof-normalised) rounding floor handed to the evidence stage
			int exactLines = 0;          // lines of the exact stage (0 = no candidate reached it)
			int operatorBuilds = 0;      // verifier work of this evaluation on this axis (cold = builds > 0)
			int solves = 0;              // line solves executed
			int solvesReused = 0;        // line solves read back from an identical solve of the same call
			std::vector<CandidateDetail> cands;
		};
		struct EvaluationDetail
		{
			uint64_t seq = 0;
			int64_t timeUs = 0;
			uint64_t streamKey = 0;
			uint32_t shotId = 0;         // the estimator's own detected shot id (the cuts it consumed since the start / reset)
			int stepCodes = 1;           // 4 = an 8-bit picture, 1 = 10-bit
			double cachedMB = 0.0;       // operator caches (main + power probe) plus tap memos after this evaluation, MiB
			// Stage S3 diagnostic visibility (empirical floor & depth null table status):
			EmpiricalFloorMode empiricalFloorMode = EmpiricalFloorMode::Off;
			double theoreticalFloorCodes = 0.0;
			double empiricalFloorCodes[2] = { 0.0, 0.0 };
			bool empiricalFloorValid[2] = { false, false };
			bool empiricalFloorFallback = false;
			bool nullTablesCalibrated = false;
			BitDepthClass nullTableDepthClass = BitDepthClass::Unknown;
			// SOTA #4 diagnostic visibility (false / 1.0 while staticPatchRank.enabled == false):
			bool staticRankCliffDetected[2] = { false, false };
			// SOTA #2-#5 raw statistics of this evaluation (owner 11-28: per-detector raw scores for the replay; diagnostic only,
			// filled only while the detector is enabled, never read by a decision). Per axis [0] = H, [1] = V where it applies.
			struct SotaRaw
			{
				bool nsrRan[2] = { false, false };
				int nsrN[2] = { 0, 0 };              // candidate of the reported result (the hit, or the last evaluated)
				int nsrVerdict[2] = { 0, 0 };        // NeuralSrVerdict
				double nsrBicoherence[2] = { 0, 0 }, nsrEdgeToInteriorHf[2] = { 0, 0 }, nsrKurtosis[2] = { 0, 0 }, nsrDropExcess[2] = { 0, 0 };
				bool intlBobRan = false, intlWeaveRan = false;
				int intlKind = 0;                    // InterlacedKind of the reported result
				double bobAxisVOverH = 0, bobHorizSnr = 0, weaveCombRatio = 0, weaveFlatToEdge = 0;
				int weaveStride = 0;
				bool rankValid[2] = { false, false };
				int rankEffective[2] = { 0, 0 }, rankStaticFrames[2] = { 0, 0 };
				double rankCliffRatio[2] = { 0, 0 }, rankTrailingShare[2] = { 0, 0 };
				bool ewaRan = false;
				int ewaVerdict = 0;
				double ewaStat = 0, ewaSepLanczos3 = 0, ewaSepBicubic = 0, ewaMargin = 0;
			};
			SotaRaw sota;
			double staticRankEstimatedRatio[2] = { 1.0, 1.0 };
			AxisDetail axis[2];
			double floorCodes = 0.0;     // active rounding floor passed to PowerProbe and ChainEvidence (unchanged)
			double floorMeasured = std::numeric_limits<double>::quiet_NaN();   // GEM-083 (shadow): MeasuredFloorCodes; NaN when not computed or < 64 diffs
		};
		// Called on the thread that processes the evaluation (the worker; the caller in synchronous mode), after the evidence stage.
		typedef std::function<void(const EvaluationDetail&)> EvaluationObserver;

		struct ClassicalFreshInput
		{
			bool valid = false;
			double ratioH = 1.0;
			double ratioV = 1.0;
			bool detailAbove = false;           // POSITIVE per-frame above-band measurement ONLY (never sticky tracker native!)
			bool mixed = false;
			bool subtitle = false;              // NOTE (Rule 4): not yet fed from SourceResolutionMonitor.cpp
			bool inFade = false;                // NOTE (Rule 4): not yet fed from SourceResolutionMonitor.cpp
			uint64_t frameSeq = 0;              // classical frame's own sequence (0 = unspecified)
			int64_t timeUs = -1;                // classical frame's own source timestamp (< 0 = unspecified)
			double analysisIntervalSec = 0.0;   // > 0: staleness cutoff is 2 * analysisIntervalSec
			std::function<bool(double, double)> detailAboveAtRatio; // per-candidate Nyquist check (rx, ry)
		};

		class ChainEstimator
		{
		public:
			explicit ChainEstimator(const EstimatorSettings& settings = EstimatorSettings(), NowMsFn nowMs = NowMsFn(),
				std::shared_ptr<IEvidenceFs> fs = std::shared_ptr<IEvidenceFs>(), StampFn stamp = StampFn());
			~ChainEstimator();
			ChainEstimator(const ChainEstimator&) = delete;
			ChainEstimator& operator=(const ChainEstimator&) = delete;

			// ---- lifecycle (any thread) ----------------------------------------------------------------------------------
			// Off stops the work (the worker idles, the sink is unregistered, the held record is reset); a later On / Shadow starts
			// from a clean state. Cheap and never waits for an evaluation.
			void SetMode(EstimatorMode mode);
			EstimatorMode Mode() const;
			// The Original pathway: forces the estimator (and the evidence log) off.
			void SetOriginalPathway(bool original);
			// Mode != Off and not Original (the tap may still be unattached).
			bool Running() const;
			// Registers the sink "chain" (with its due predicate) for the renderer `owner`; re-registers when the registration was lost.
			bool AttachTap(const void* owner);
			void DetachTap();
			bool TapAttached() const;
			// Joins the worker. After Stop the estimator is inert (the destructor calls it).
			void Stop();

			// ---- inputs from the monitor (short leaf locks) -------------------------------------------------------------
			// The render thread, every source frame: the frame's source time (the frame clock's domain) and its active rectangle
			// (w <= 0: the whole frame).
			void NoteFrame(uint64_t seq, double seconds, int x, int y, int w, int h);
			void NoteEvent(EstimatorEvent kind, uint64_t seq);   // Cut | Blank | Fade | ClearWindow (see "Revert window" above)
			void NoteRepeat(uint64_t seq);
			// N2 (S1 bound): the monitor left a native-looking informative frame out on the axes of `axisMask` (bit 0 = H, bit 1 = V) because
			// this estimator's record reads them confidently below native. While such notes keep coming the estimator evaluates at its
			// ACQUIRING cadence (an evaluation due at the long confident interval is pulled forward to one acquiring interval after the last
			// start), so its own reading re-tests quickly. Leaf atomics; inert when the estimator does not run.
			void NoteNativeHeld(unsigned axisMask);
			// The planned interval (seconds) until the next evaluation as of now (the governor's plan, shortened by NoteNativeHeld).
			double IntervalSec() const;
			// The planned ACQUIRING interval (seconds) as of the last evaluation (the governor's cost-aware plan, never the long confident one): the unit of the monitor's mixed-episode debounce.
			double AcquiringIntervalSec() const;
			// Any thread: a resync, seek, format change, FULL era: everything restarts.
			void NoteDiscontinuity(const char* cause);
			// The Indicator's FULL / era key; a change is a discontinuity.
			void SetStreamKey(uint64_t key);
			// The classical decision's ratios (1 = native) for the evidence log's disagreement flags.
			void SetClassical(bool valid, double ratioH, double ratioV);
			// Stage S2: fresh per-frame informative classical witness A reading (never sticky tracker state) for ChainJointLatch & ChainStepMark.
			void SetClassicalFresh(const ClassicalFreshInput& in);
			void SetClassicalFresh(bool valid, double ratioH, double ratioV, bool detailAbove = false,
				bool mixed = false, bool subtitle = false, bool inFade = false);
			// Stage S2: ABR rendition step event carrying boundary timestamp t0Us and signed ratioStep for ChainStepMark (inert unless stepMark.enabled).
			void NoteAbrStepEvent(int64_t t0Us, double ratioStep, uint64_t seq);
			// Free text for the evidence segments (input size, rate, bit depth, colour format, transfer).
			void SetFormatInfo(const std::string& text);

			// ---- SID r2 safety rules (default OFF; the Monitor setter / key plumbing is pending, SID-5) ----------------------------
			// R2 conventional geometry only, R3 convention-pair prior, R5 asymmetric latch, R7 no latch into a menu. Applied at the next clean start.
			void SetSafetyRules(bool on);
			bool SafetyRules() const;
			// R5 switch, default OFF: an ABR rendition step (NoteEvent AbrStep) drops an upscaled latch (E0: helps only after a rendition change).
			void SetLatchAbrStepTrigger(bool on);
			// ---- Stage S2 opt-in controls (all default OFF; applied cleanly at next start / epoch bump) -------------------------
			void SetJointLatchSettings(const JointLatchSettings& s);
#if defined(VP_SID_EVALUATION_BUILD)
			// Evaluation builds only (tests, replay): a runtime joint-latch request that bypasses the measurement gate. Not compiled
			// into the product.
			void SetJointLatchSettingsForEvaluation(const JointLatchSettings& s);
#endif
			JointLatchSettings GetJointLatchSettings() const;
			void SetStepMarkSettings(const StepMarkSettings& s);
			StepMarkSettings GetStepMarkSettings() const;
			void SetConventionDrivenProposals(bool on);
			bool ConventionDrivenProposals() const;
			void SetEdgeStatsSettings(const EdgeStatsSettings& s, bool empiricalFloor = false);
			EdgeStatsSettings GetEdgeStatsSettings() const;
			// ---- Stage S3 opt-in controls (all default OFF; applied cleanly at next start / epoch bump) -------------------------
			void SetEmpiricalFloorMode(EmpiricalFloorMode m);
			void SetEightBitPromotion(bool on);
			void SetDepthNullTables(const DepthNullTableSet& tables, bool enable = true);
			// ---- SOTA opt-in controls (default OFF; Original pathway forces OFF) -----------------------------------------------
			void SetHdrNoiseSettings(const HdrNoiseSettings& s);
			void SetNeuralSrSettings(const NeuralSrSettings& s);
			void SetInterlacedSettings(const InterlacedSettings& s);
			void SetStaticPatchRankSettings(const StaticPatchRankSettings& s);
			void SetEwaJincSettings(const EwaJincSettings& s);
			// N1: the count of latch releases by the no-cut CEILING (LatchEvent::ReleasedCeiling; zero while the rules are off). The monitor shows
			// the native switch that follows one through its engage crossfade instead of the release fade. Any thread.
			uint64_t LatchCeilingReleases() const;
			// fx/dv-frame-quiet: the same count restricted to the releases the estimator stamped at or before `sourceSequence` (the newest
			// source frame it had seen when the latch released). The frame-bound monitor passes renderSequence - D so the cue does not
			// depend on when the estimator's thread happened to run. Any thread.
			uint64_t LatchCeilingReleasesThrough(uint64_t sourceSequence) const;
			// Dump v4 (identity/SidDiagDump.h; written only while VP_SID_DUMP_V4_DIR is set, decision neutral): the file-name tag of this
			// estimator's b_evals / b_sizes files (a new tag re-reads the variable and reopens the files at the next evaluation), and the
			// caller's depth hint recorded on each row (coded = the decoded stream's bit depth, output = the delivered plane's; 0 = unknown).
			// Note: when useDepthNullTables or eightBitPromotion is enabled, `outputBits` also informs bit-depth-stratified null-table
			// classification (N12 vs N10 via ClassifyBitDepthFromStep). Any thread.
			void SetDiagnosticTag(const std::string& tag);
			void SetDiagnosticDepths(int codedBits, int outputBits);

			// ---- evidence log (setter only; the key `source_id_evidence` is plumbed with P3) -----------------------------
			void SetEvidence(const std::string& folder, EvidenceLevel level);
			EvidenceLevel GetEvidenceLevel() const;
			// The report-a-problem hotkey: a dump at the next opportunity.
			void RequestEvidenceDump(const std::string& why);
			// Any thread: one-time notices ("evidence logging on (shadow)", write failures).
			bool TakeNotice(std::string& text);

			// ---- the sink (the SourceFrameTap calls these) -----------------------------------------------------------
			bool Wants() const;
			void Deliver(const VpSkeleton::SourceFrameView& view);

			// Set BEFORE the estimator runs (not synchronised with a running worker): one observer, called after each evaluation.
			void SetEvaluationObserver(EvaluationObserver observer);

			// ---- products and status ------------------------------------------------------------------------------------
			// P14g: hand its address to Monitor::SetGeometrySource (valid for the estimator's lifetime).
			const Geometry::HeldState& Held() const;
			ChainStatusInput StatusInput() const;
			std::string StatusLine() const;          // Ctrl+I and the Config status
			std::string DetailText() const;          // Ctrl+Alt+D
			std::string EvidenceStatusText() const;
			EstimatorCounters GetCounters() const;
			// The governor's plan as of the last evaluation (interval, cost, share, flags).
			GovernorPlan GetGovernorPlan() const;

			// ---- tests ------------------------------------------------------------------------------------------------------
			// Synchronous: no thread, every Deliver / event / reset is processed on the calling thread before it returns.
			void SetSynchronous(bool on);
			// True when the queue is empty and nothing is being processed (or the timeout passed: false).
			bool WaitIdle(int timeoutMs) const;
			// Holds the worker back (jobs queue up, newest wins, nothing is processed) / lets it go on. Synchronous mode ignores it.
			void PauseForTest(bool pause);
			// Sets the "both axes confident" power flag (the long cadence, the event pull-forward) without a real reading; the next evaluation recomputes it.
			void ForceLatchedPowerForTest(bool on);
			bool LatchedPowerForTest() const;
			// Counts one ceiling release (LatchCeilingReleases) without running the latch: the monitor's crossfade cue in isolation.
			void NoteLatchCeilingForTest();
			// Sets the due time (wall ms of the estimator's clock) and the interval it implies, as a confident evaluation would have left them.
			void ForceNextDueForTest(double ms);
			// The replay entry: feeds a (dumped) snapshot to the worker as if it had been delivered - its flags, source time and active
			// rectangle included, no due check, no clock lookup. False when the estimator does not run.
			bool SubmitLines(const LineSnapshot& snapshot);

		private:
			struct State;
			std::shared_ptr<State> st_;
		};
	}
}
