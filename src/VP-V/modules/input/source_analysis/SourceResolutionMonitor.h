// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/modules/control/skeleton/SceneDemand.h>
#include <VP-V/modules/input/source_analysis/AnalysisAxis10.h>
#include <VP-V/modules/input/source_analysis/CodedLumaSampler.h>
#include <VP-V/modules/input/source_analysis/FrameQuietLead.h>
#include <VP-V/modules/input/source_analysis/SourceHistoryLog.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionDetector.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainWindowPolicy.h>
#include <VP-V/modules/input/source_analysis/identity/SourceGeometryView.h>
#include <VP-V/modules/input/source_analysis/identity/SourceIdPipeline.h>
#include <VP-V/modules/input/source_analysis/identity/shared/BitDepthForensics.h>
#include <VP-V/modules/input/source_analysis/identity/SourceQualityView.h>
#include <VP-V/modules/input/source_analysis/identity/SidDiagDump.h>
#include <VP-V/modules/scaling/geometry/SourceGeometrySet.h>

#include <libplacebo/renderer.h>

#include <memory>

#include <algorithm>
#include <VP-V/core/lib/GeneralRate.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace SourceIdentity { namespace Chain { class ChainEstimator; struct ClassicalFreshInput; struct JointLatchSettings; struct StepMarkSettings; struct EdgeStatsSettings; } }
namespace VpSkeleton
{
	class AnalysisLane;
	class SkeletonMemo;
}

// Stage 12 step B in the renderer (owner 2026-10-15): the effective
// resolution, bitrate quality and effective bit depth of every source, and
// `source_resolution: auto` acting on them.
//
// On the render thread, a few times a second, a compute pass copies tiles of
// the native (unwarped, not re-based) luma into a readback buffer; the
// analysis (SourceResolutionDetector) runs on a worker thread; the render
// thread reads the latest snapshot. Never waits for the GPU or the worker.
//
// Auto (the default source_resolution): re-bases from the tracker's
// declared reading when its confidence passes the minimum. Engaging waits
// for the next cut (no change in the middle of a shot); disengaging is
// immediate - detail above the re-based height, a discontinuity (resync,
// source or format change, seek / live queue reset) or a confidence drop.
namespace SourceResolutionMonitor
{
	// O#6 (SRM-FRAMEBOUND-WAIT): exact classification of frame-bound wait misses (Ctrl+I & Ctrl+Alt+D).
	enum class WaitMissCause : uint8_t
	{
		None = 0,
		LatePoll,
		DropOrBacklog,
		BoundedWaitTimeout
	};
	const char* WaitMissCauseText(WaitMissCause cause);

	struct Snapshot
	{
		bool reading = false;          // at least one frame analysed since the last discontinuity
		std::string notRead;           // why the source is not read (empty when it is)
		int nativeWidth = 0, nativeHeight = 0;
		double frameRatio = 1.0;       // the last analysed frame
		bool frameBlank = false;       // the last analysed frame had no detail (black, a fade's dark end, flat)
		bool frameBlack = false;       // ... and was a real black (every tile flat at black; latch fixes)
		bool frameFade = false;        // O#5 M3: the last analysed frame's shared U7 fade verdict
		double liveRatio = 1.0;        // the spec's live reading: median of the last ~2 s, snapped on a cut
		double declaredRatio = 1.0;    // the tracker's conservative value
		double confidence = 0.0;       // of the declared value (0..1)
		// Per axis (owner 2026-10-16: a source upscaled in one direction only), when the
		// both-axes reading is native: the width / height ratios declared by the per-axis
		// trackers (stricter evidence), and their confidence. 1 = native on that axis.
		double axisRatioX = 1.0, axisRatioY = 1.0, axisConfidence = 0.0;
		// Kernel-matched re-base (docs/VP-stage12-build-plan.md): the player's upscale
		// kernel identified at a 2:1 reading (KernelInverse candidate, -1 = none), and the
		// accepted tile fits behind it (in the window) / that agree.
		int kernel = -1;
		int kernelVotes = 0, kernelAgree = 0;
		double bitrateQuality = 1.0;   // spec 1b (smoothed)
		// Source identity (doc 61, SID-2): the FRAME-level quality of the last analysed frame (not smoothed; 1 until the
		// source_id_consensus worker runs - then the resolution term min the relative noise term, identity/FrameQuality.h)
		// and its raw noise sigma (8-bit units, -1 = none).
		double frameQuality = 1.0;
		double frameNoise = -1.0;
		double effectiveBits = 0.0;    // spec 2d (0 = unknown)
		// P16 kCodingEvidence not acquired for the frame (no skeleton memo / owner declined): the readings above stay neutral;
		// the why is the Acquire token. Shown in Describe (never silent).
		bool codingUnavailable = false;
		std::string codingWhy;
		// P16's visible fallback: no renderer store existed for the latest frame, so its coding evidence was measured by the owning unit
		// directly (CodingEvidence::Hub::MeasureWithoutMemo), not acquired from a memo; the count is this monitor's such frames. Shown in
		// Describe (never silent).
		bool codingWithoutMemo = false;
		unsigned long long codingWithoutMemoFrames = 0;
		// The look-ahead worker has judged frames: it reads the ratio only, its coding readings are NEUTRAL there (no P16 acquire; the
		// cut/latch distribution is not its input). Shown in Describe so the look-ahead's coding-blindness is never silent.
		bool aheadCodingNeutral = false;
		double coherenceV = 0.0, coherenceH = 0.0;
		unsigned long long frames = 0, cuts = 0, discontinuities = 0;
		uint64_t analysedSequence = 0; // F35: exact source sequence of the last analysed frame (0 = none/unsequenced)
		double cutSpan = 0.0;          // seconds between the frames the last cut was found between
		// h3-latch (source_resolution_cut_fixes): the cuts a switch may use (judged at once; the same as
		// `cuts` without the cut fixes) and the span of the last; the last confirmed cut's first frame
		// (seconds, -1 = none); the evidence behind the declared value; candidates dropped (flashes,
		// unconfirmed near misses); tracker steps the look-ahead covered.
		unsigned long long moments = 0;
		double momentSpan = 0.0;
		double lastCutSeconds = -1.0;
		int shots = 0;
		double evidenceSeconds = 0.0;
		unsigned long long flashes = 0, coveredSteps = 0;
		std::string lastDiscontinuity;
		uint64_t evidenceEpoch = 0;    // SR-4: the monitor epoch when the evidence was last reset (a reset after a Discontinuity() reads the new one)
		double analyseMs = 0.0;        // worker time for the last frame
		int tiles = 0;                 // tiles in the last analysed frame (8 = base grid, 16 = dense)
		std::string error;             // the last GPU-side failure (empty when none)
		// The history CSV's standing status ("" = fine): a failed write or dropped rows (SourceHistoryLog.h).
		std::string historyNote;
		// The chain estimator's status line (+ evidence status, + a recent one-time notice) when `SetChainEnabled(true)`; "" otherwise.
		// Describe() appends it to the stats line the renderer already shows.
		std::string chainNote;
		// SID r2 (owner 2026-11-11): a re-base reading HELD because it is not a two-axis conventional pair (single-axis, or a size outside
		// Scaling::GeometrySet), "" when nothing is held. Describe() appends it (Ctrl+I and the Config status line).
		std::string conventionNote;
		// Frame-bound mode (SetFrameBound; all zero / false when off): shown by Describe().
		bool frameBound = false;
		unsigned frameLead = 0;               // D
		unsigned heldNow = 0;                 // analysed results waiting for the render sequence to reach them
		unsigned long long heldDropped = 0;   // dropped oldest because the held queue was full
		unsigned long long heldStale = 0;     // held / queued results of an era before a Discontinuity()
		unsigned long long jobsDropped = 0;   // queued jobs dropped oldest because the job queue was full
		unsigned long long waitsMissed = 0;   // NoteWaitMissed(): a deterministic wait ran out or a bound result arrived late
		WaitMissCause lastWaitMissCause = WaitMissCause::None;
		uint64_t lastWaitMissFramesLate = 0;
		double lastWaitMissAnalyseMs = 0.0;
		unsigned long long waitMissLatePoll = 0;
		unsigned long long waitMissDropOrBacklog = 0;
		unsigned long long waitMissTimeout = 0;
		unsigned long long clockStepsBack = 0; // source seconds that went backwards (clamped)
		unsigned long long submitSkipped = 0; // frame-bound: frames not copied because both readback slots were still in flight
		unsigned long long aheadMissed = 0;     // SR-3: look-ahead events dropped without a verdict at their window (not ready, or found late)
		unsigned long long engagedReactive = 0; // frame-bound: engages made by the reactive trigger because the look-ahead was unavailable or stale (visible fallback)
		// O#5 M1-M4: shared U7 scene & P4 stats reads and visible fallback diagnostics.
		unsigned long long u7SceneShared = 0, u7SceneFallback = 0;
		std::string u7SceneFallbackWhy;
		unsigned long long p4StatsShared = 0, p4StatsFallback = 0;
		std::string p4StatsFallbackWhy;
		bool nativeReadbackFailed = false;   // W23-NEON-M5: D3D11 staging creation failed -> blocking libplacebo readback
		unsigned long long aheadReWalkFrames = 0;   // queued frames walked again in the current look-ahead era (after a reset)
		std::string aheadReWalkCause;               // why that era began (the discontinuity cause or "frame-bound mode changed")
		unsigned long long postedDropped = 0;       // PostDiscontinuity causes dropped by the queue bound (no frame ran to apply them); shown by Describe
		// Forensic bit-depth SPRT state & visible fallback diagnostics (zero/empty when SourceIdMode::Off or OriginalPathway).
		double forensicQuantStepCodes = 1.0;
		uint8_t forensicBitDepthOrigin = 0;
		bool forensicGpuSummaryUsed = false;
		unsigned long long forensicTileFallbacks = 0;
		unsigned long long forensicLowRungAbstains = 0;
		std::string forensicStatusText;
	};

	// NEW-H1: value-captured snapshot of classical tracker ReferenceDetail readings used by BuildClassicalFreshForChain.
	struct ClassicalRefDetailSnapshot
	{
		struct Entry
		{
			double ratio = 1.0;
			double refH = std::numeric_limits<double>::infinity();
			double refV = std::numeric_limits<double>::infinity();
			double refComb = std::numeric_limits<double>::infinity();
		};
		std::vector<Entry> entries;
		double tolerance = 0.03;
		double detailMarginDecades = 0.07;
		double nativeFloorDecades = 0.5;
	};

	// Captured BEFORE tracker.Update() runs; merges into `retained` while chainLatched is true so Shadow mode's
	// window.clear() and 120 s window expiration never wipe the observed upscale reference while latched.
	ClassicalRefDetailSnapshot CaptureTrackerReferenceDetails(
		const SourceResolution::Tracker& tracker,
		const SourceResolution::Tracker& trackerH,
		const SourceResolution::Tracker& trackerV,
		int rasterW, int rasterH,
		bool chainLatched,
		ClassicalRefDetailSnapshot* retained = nullptr);

	// Exact production builder called verbatim by Monitor's worker loop to feed ChainEstimator::SetClassicalFresh.
	SourceIdentity::Chain::ClassicalFreshInput BuildClassicalFreshForChain(
		const SourceResolution::FrameReading& frame,
		const ClassicalRefDetailSnapshot& refs,
		bool mixedNow,
		uint64_t frameSeq,
		int64_t timeUs,
		double analysisIntervalSec);

	// U7 demand-driven (owner 2026-12-05 10:18): whether the latch can use U7 cuts for this source_resolution selection. Only "auto"
	// latches (AutoFactors, latch fixes, fades); "native" and the fixed factors never do, so they raise nothing.
	inline bool LatchUsesU7(const std::string& selection)
	{
		return selection == "auto";
	}

	class Monitor
	{
	public:
		Monitor();
		~Monitor();
		Monitor(const Monitor&) = delete;
		Monitor& operator=(const Monitor&) = delete;

		// O#5 M1-M4: injectable shared U7 scene and P4 stats readers for deterministic tests
		// (empty = default VpSkeleton::SceneRecordReader::AcquireScene / AcquireSourceStats).
		struct SharedSceneInput
		{
			bool cut = false;
			bool fade = false;
			float fadeKeep = -1.0f;
			bool fadeBoundaryCompleted = false;
		};
		struct SharedP4Input
		{
			bool blank = false;
			bool black = false;
			bool flat = false;
			double mean = 0.0;
		};
		using SharedSceneFn = std::function<bool(uint64_t seq, SharedSceneInput& out, const char** why)>;
		using SharedP4Fn = std::function<bool(uint64_t seq, SharedP4Input& out, const char** why)>;
		void SetSharedSceneReader(SharedSceneFn reader);
		void SetSharedP4Reader(SharedP4Fn reader);

		// Render thread, every rendered source frame: submits a tile copy when
		// the interval has passed and a slot is free, and collects finished
		// copies for the worker. `seconds`: a monotonic clock (frame-bound: the frame's source
		// seconds; a backward step is clamped and counted).
		void Frame(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, uint64_t sourceSequence, double seconds);
		// The same work in two calls, for a host that must keep native D3D11 work out of libplacebo's frame
		// (fx/dv-frame-quiet). FrameBegin runs BEFORE the frame's render, CPU only (no GPU call): the
		// frame-bound source clock and release, then what the source is (a format change is a discontinuity).
		// The decision calls (AutoFactor(s), AutoTransition) follow it, as they followed Frame().
		// FrameSubmit runs AFTER the frame's submit with the same source and sequence: it collects the finished
		// copies and issues the tile pass and its copy. A FrameBegin whose FrameSubmit never came (the frame
		// failed before its end) is replaced by the next FrameBegin and counted (NoteCopySkipped).
		void FrameBegin(const pl_frame& source, uint64_t sourceSequence, double seconds);
		bool FrameSubmit(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, uint64_t sourceSequence);
		// A frame whose tile copy could not be made for a reason outside the monitor (no GPU work was done
		// for it): counted with the skipped copies (frame-bound: the run is then not reproducible).
		void NoteCopySkipped() { submitSkipped.fetch_add(1, std::memory_order_relaxed); }
		// Why a source cannot be measured ("" = it can). Dolby Vision (2026-10-17):
		// measured on its decoded intensity (I) plane, planes[0] (12-bit IPT-PQ,
		// the tunnel's luma-like channel), as any YCbCr luma.
		static std::string NotReadReason(const pl_frame& source);
		// U7 demand-driven (owner 2026-12-05 10:18): `running` = the monitor is fed on the VP-V pathway. True holds the frame-analysis
		// store raise (reason "source-resolution latch") for renderer `host`, so the shared U7 read below answers on the default
		// configuration; false (Original pathway, stopped, teardown) withdraws it. Idempotent every frame; any thread.
		void SyncSceneDemand(const void* host, bool running);
		bool SceneDemandActive() const { return sceneDemand.Active(); }
		// Any thread: what came before no longer describes the source.
		void Discontinuity(const char* cause);
		// Test seam: exactly Discontinuity(cause), calling inWindow() just before autoReset is stored (epoch and cause already published).
		void DiscontinuityWithWindowForTest(const char* cause, const std::function<void()>& inWindow);
		// SR-6: for a NON-render thread (the capture / graph thread). The cause is queued (text copied) and applied, in post order, on the
		// render thread at the start of its next frame boundary (Frame, FrameBegin, LookAheadFrameCoded), so the era change lands between
		// frames and not at whatever point of a frame the other thread happened to run. Render-thread callers keep Discontinuity().
		void PostDiscontinuity(const char* cause);

		// ---- Frame-bound mode (resync Q3; default off = the behaviour before, exactly) ----
		// On: the decision for render sequence s (AutoFactor / AutoFactors renderSequence) uses only
		// the analysis of frames <= s - D (D = leadFramesD). Results of later frames are HELD, not
		// applied, until s reaches them: the held queue is a fixed ring of kHeldCap results; on
		// overflow the oldest is dropped and counted (Snapshot::heldDropped, Describe). Jobs reach
		// the worker through a FIFO of kJobQueueCap (no replace-the-pending-copy; overflow drops the
		// oldest, counted). Every time input is SOURCE time passed by the caller (frame timestamp /
		// measured rate; never a constant): Frame(), AutoFactor(s), AutoTransition and the job
		// `seconds`; the fade, the engage wait, the pan clock, the 5 s disengage and the failure
		// pause run on it (a negative value is just a time; the steady clock is never read). Source
		// time that steps backwards (a seek) is clamped, not subtracted: durations never underflow
		// (counted). The look-ahead verdict (AheadWorker, refs/121 decision (i)) IS used, only inside its window: an event is consumed
		// by the decision whose frames (the last decision's sequence, s] hold it. Under the deterministic wait the verdict is waited
		// for with the same bounded policy; an event with no verdict at its window (not ready after the wait, or found late) is
		// dropped, never engaged late, and counted (Snapshot::aheadMissed, Describe): that run is not Reproducible(). The
		// per-frame judge evidence is not used: it depends on analysis of frames after s. A Discontinuity() takes effect at
		// the render thread's next Frame / AutoFactor and must be called from that thread, in frame
		// order. Call SetFrameBound at set-up (render thread); it starts a fresh era.
		void SetFrameBound(bool on, uint32_t leadFramesD);
		void UpdateFrameLead(uint32_t leadFramesD);
		bool FrameBound() const { return frameBound.load(std::memory_order_acquire); }
		uint32_t FrameLead() const { return frameLead.load(std::memory_order_acquire); }
		// True when the analysis through s - D is available, or nothing is in flight (copied, queued
		// or being analysed) for frames <= s - D. Any thread (a short leaf lock). For the lane's
		// bounded deterministic wait; never a reason to present late.
		bool ReadyFor(uint64_t s) const;
		// The source sequence of the last analysed frame (0 = none yet). Any thread.
		uint64_t AnalysedThrough() const { return analysedThrough.load(std::memory_order_acquire); }
		// The lane's wait for ReadyFor ran out (or a bound analysis arrived late): counted with exact cause, shown by Describe.
		void NoteWaitMissed();
		void NoteWaitMissed(WaitMissCause cause, uint64_t renderSequence, uint64_t framesLate = 0, double analyseMs = -1.0);
		// O#6 (SRM-FRAMEBOUND-WAIT): wire Monitor::ReadyFor / NoteWaitMissed onto an AnalysisLane's deterministic wait probe.
		void BindLaneReadyProbe(VpSkeleton::AnalysisLane& lane);
		void UnbindLaneReadyProbe(VpSkeleton::AnalysisLane& lane);
		// Deterministic-only bounded ready wait (default OFF: live mode never blocks on worker readiness).
		// boundUs > 0 uses an explicit wait bound; boundUs == 0 uses presentSlackUs - guardUs per SealPoint.h N1
		// (using SetDeterministicSlack when BeginBoundFrame / AutoFactor or a 0-arg call invokes WaitForReadyDeterministic).
		void SetDeterministicWait(bool deterministic, uint32_t boundUs = 0);
		void SetDeterministicSlack(uint32_t presentSlackUs, uint32_t guardUs = 0);
		bool DeterministicWait() const;
		bool WaitForReadyDeterministic(uint64_t renderSequence, uint32_t presentSlackUs = 0, uint32_t guardUs = 0);
		unsigned long long DeterministicWaitCalls() const;
		unsigned long long DeterministicWaitYields() const;
		unsigned long long WaitsMissed() const { return waitsMissed.load(std::memory_order_relaxed); }
		unsigned long long HeldDropped() const { return heldDropped.load(std::memory_order_relaxed); }
		unsigned long long ClockStepsBack() const { return clockStepsBack.load(std::memory_order_relaxed); }
		unsigned long long JobsDroppedCount() const { return jobsDropped.load(std::memory_order_relaxed); }
		// Frame-bound: frames whose tile copy was skipped because the readback slot was still in
		// flight (GPU timing decides it: such a run is not reproducible). Counted, shown by Describe.
		unsigned long long EngagedReactive() const { return engagedReactive.load(std::memory_order_relaxed); }
		unsigned long long SubmitSkipped() const { return submitSkipped.load(std::memory_order_relaxed); }
		unsigned long long AheadMissed() const { return aheadMissedCount.load(std::memory_order_relaxed); }
		// The look-ahead era the walk is in: the epoch it last latched. A private re-read of a frame in a new era is a recompute
		// after the reset, not a second consumer (ComputeOnce era argument). Render-loop thread only.
		uint64_t LookAheadEra() const { return aheadSeenEpoch; }
		// Frame-bound: true while nothing timing-dependent has dropped or skipped an analysis in this
		// era (no job-queue drop, no held-queue drop, no skipped copy, no missed bounded wait, no look-ahead verdict missed). The
		// counters restart with each SetFrameBound era. When
		// false the decisions of this run are NOT reproducible; Describe says so (no silent loss).
		bool Reproducible() const
		{
			return jobsDropped.load(std::memory_order_relaxed) == 0 && heldDropped.load(std::memory_order_relaxed) == 0 &&
				submitSkipped.load(std::memory_order_relaxed) == 0 && waitsMissed.load(std::memory_order_relaxed) == 0 &&
				aheadMissedCount.load(std::memory_order_relaxed) == 0;
		}
		// Tests: a copy of tiles handed to the REAL worker thread through the same bounded FIFO the
		// readback collector uses (overflow drops the oldest, counted); the frame is in flight until
		// the worker has analysed it.
		void SubmitJobForTest(const std::vector<float>& tiles, int count, double seconds, int nativeWidth, int nativeHeight,
			int baseTiles, int tileSize, double blackLevel, uint64_t sequence);
		// Tests (TQ-IN-S14): deterministically hold the real worker thread in its wait loop (stopping still wakes it)
		// so bounded-queue overflow drops (> kJobQueueCap) can be verified without timing races.
		void SetWorkerPausedForTest(bool paused);
		void SetWorkerHoldForTest(bool hold) { SetWorkerPausedForTest(hold); }
		size_t HeldCount() const {
			std::lock_guard<std::mutex> lock(mutex);
			return heldCount;
		}
		// Tests: register a frame as copied and in flight (what Frame() does), so ReadyFor sees it
		// until AnalyseTilesForTest (given its sequence) completes it.
		void NoteSubmittedForTest(uint64_t sequence) { NoteSubmitted(sequence); }
		// Tests: the frame-bound front part of Frame() (source clock + release of the held results),
		// which Frame() runs before any GPU work: lets the renderer's call order
		// Discontinuity -> Frame -> AutoFactor(s) be tested without a GPU.
		void FrameFrontForTest(uint64_t sourceSequence, double seconds) { if (frameBound.load(std::memory_order_acquire)) BeginBoundFrame(sourceSequence, seconds); }
		// Tests: one analysed result as the worker would publish it (frame-bound: held for `sequence`;
		// off: published at once), and the frame is no longer in flight.
		void InjectResultForTest(const Snapshot& result, uint64_t sequence);
		// SR-7: the ring holds the frame-bound lead at every accepted source rate (FrameQuiet::MaxLeadFrames, from CaptureRateBounds).
		static constexpr size_t kHeldCap = FrameQuiet::MaxLeadFrames();
		static constexpr size_t kJobQueueCap = 4;
		// The worker's lag behind the renderer in FRAMES, derived from the queue depth: a frame waits behind up to kJobQueueCap queued
		// jobs, is analysed as one more, and the memo releases a frame at the Begin after keepFrames (+1). Used as the keepFrames of
		// the P16 coding-evidence fill (a frame inside this window is served, one outside is visibly unavailable).
		static constexpr size_t kLatencyFrames = kJobQueueCap + 2;
		// R3 (resync_event on), render thread before Frame(): the Indicator's stream key of the frame
		// (its era and FULL count; 0 = not driven, the default). Tile copies and worker jobs carry the
		// key they were taken under; one taken under another key (a frame of the source before a FULL
		// resync, still in flight) is dropped instead of being analysed into the new source's evidence.
		void SetStreamKey(uint64_t key);
		uint64_t StreamKey() const { return streamKey.load(std::memory_order_acquire); }
		// Copies and jobs dropped that way (diagnostics, tests).
		unsigned long long StaleJobsDropped() const { return staleJobsDropped.load(std::memory_order_relaxed); }
		Snapshot Read() const;
		unsigned long long FadeBoundariesCompleted() const
		{
			std::lock_guard<std::mutex> lock(mutex);
			return tracker.FadeBoundariesCompleted();
		}

		// ---- source identity (doc 61, P14; VP-V module identity/) -------------------------------------------------------
		// source_id_consensus (default OFF: nothing below runs, every value is byte-identical to before). On: the analysis
		// worker feeds the consensus with every analysed frame and publishes the held-state record; AutoFactor(s) then ask the
		// record which source it is (the latched axes) and engage only on a latched field, falling back to the classical
		// value - visibly - while the record is absent or stale.
		// SID-B: source_id_consensus is Off / Shadow / On.
		//   Off    nothing runs; every value is byte-identical to before.
		//   Shadow the pipeline and consensus run, P14 and the CSV sid columns are published, one "source_id would-be: ..." log
		//          line is written per consensus change - but AutoFactor(s), QualityView and the re-base port use the CLASSICAL
		//          decision, byte-identical to Off. Status line "Source identity: shadow (classical decides)".
		//   On     as above, and the consensus decides (the gate, the quality view, the re-base requests).
		enum class SourceIdMode { Off = 0, Shadow = 1, On = 2 };
		void SetSourceIdMode(SourceIdMode mode);
		// The EFFECTIVE mode: the requested one, except that the Original pathway forces Off (below).
		SourceIdMode GetSourceIdMode() const { return static_cast<SourceIdMode>(sourceIdMode.load(std::memory_order_acquire)); }
		SourceIdMode RequestedSourceIdMode() const { return static_cast<SourceIdMode>(sourceIdRequested.load(std::memory_order_acquire)); }
		// The host calls this with the Original (Bill) pathway selection: while it is on, source identity is OFF whatever was requested
		// (no pipeline, no record, no chain estimator, no fallback), exactly as before this feature; the requested mode is kept and
		// takes effect again when the Original pathway is left. Status line: "Source identity: off (Original pathway)".
		void SetOriginalPathway(bool on);
		bool OriginalPathway() const { return originalPathway.load(std::memory_order_acquire); }
		// SR-9: the chain (source-ID) estimator is switched on (the env-only VP_SOURCE_ID_CONSENSUS chain or SetChainEnabled) AND the
		// effective mode is not Off. The Original pathway forces Off, so it is false there: no estimator work, no frame feed.
		bool SourceIdEstimatorRunning() const { return chainEnabled.load(std::memory_order_acquire) && GetSourceIdMode() != SourceIdMode::Off; }
		void SetSourceIdConsensus(bool on) { SetSourceIdMode(on ? SourceIdMode::On : SourceIdMode::Off); }
		// True only in On: the consensus decides. (Shadow computes it but does not decide.)
		bool SourceIdConsensus() const { return GetSourceIdMode() == SourceIdMode::On; }
		// True in Shadow and On: the pipeline runs and publishes.
		bool SourceIdRunning() const { return GetSourceIdMode() != SourceIdMode::Off; }
		void SetSourceIdNotice(bool on) {
			sourceIdNotice.store(on, std::memory_order_release);
			sourceIdNoticeDirty.store(true, std::memory_order_release);
		}
		// Any thread: the newest record (seq <= `sequence`; 0 = newest). False: none published yet.
		bool SourceIdRecord(SourceIdentity::Record& out, uint64_t sequence = 0) const { return sourceId.Held().ReadLatest(sequence, out); }
		// Render thread (or any): the shared read API for every quality consumer, on the monitor's frame clock (`seconds`,
		// < 0 = the steady clock). Consensus off: exactly Snapshot.bitrateQuality. Absent / stale: the classical value with an
		// engaged fallback decision (SourceIdentity::View).
		SourceIdentity::QualityView QualityView(double seconds = -1.0) const;
		// U12: the same view built from a snapshot the caller already holds (so a consumer's other snapshot fields and its quality
		// come from ONE read), and the counted consumer read every in-pipeline quality consumer uses (never Snapshot.bitrateQuality
		// directly). Returns the view's quality (consensus off: exactly s.bitrateQuality). A read that had to use the classical value
		// while consensus is on (record absent / stale / not latched: the engaged "product.source_quality" decision, shown by
		// SourceIdStatusLine) is COUNTED per consumer (QualityFallbackReads), never silent.
		SourceIdentity::QualityView QualityViewOf(const Snapshot& s, double seconds = -1.0) const;
		double SharedQuality(const Snapshot& s, SourceIdentity::QualityConsumer who, double seconds = -1.0, double* effectiveBitsOut = nullptr) const;
		struct ScalingForensics
		{
			bool haveCodedRatio = false;
			float codedRatioX = 1.0f;
			float codedRatioY = 1.0f;
			float upstreamSharpenConf = 0.0f;
			bool haveQuantStep = false;
			float quantStepCodes10 = 0.0f;
		};
		ScalingForensics ReadScalingForensics(uint64_t seq, int delivW, int delivH, int cropW, int cropH, double seconds = -1.0) const;
		unsigned long long QualityFallbackReads(SourceIdentity::QualityConsumer who) const { return qualityFallbackReads[static_cast<size_t>(who)].load(std::memory_order_relaxed); }
		// The Ctrl+I / Config status line ("Source identity: ...").
		std::string SourceIdStatusLine(double seconds = -1.0) const;
		// The auto-engage gate's own fallback: engaged while consensus is on but the record could not be used.
		FallbackCatalog::Decision SourceIdGateFallback() const;
		// SID r2: engaged ("source resolution held") while a single-axis or non-standard re-base is held (ConventionNote); the
		// one-time notice keys on it. Released in the Original pathway and while nothing is held.
		FallbackCatalog::Decision ConventionHoldFallback() const;
		// Render thread (audit MED-1 / LOW-1): the same decision, only when the held state's inputs changed since the last call
		// (true = `out` is the new decision to sync); ForgetConventionHold makes the next call report (auto switched off and on).
		bool ConventionHoldChanged(FallbackCatalog::Decision& out);
		void ForgetConventionHold() { seenHoldValid = false; }
		// SID r2 (owner 2026-11-11 ~10:25): the geometries active for DETECTION (recognition and naming of a held reading;
		// Scaling::GeometrySet's detect flag). [vprenderer] source_geometry_detect = all (default, wide) | conventional | a list of
		// entry ids. It never changes what is applied (the table's apply flag and the two-axis rule decide that). Unknown ids are
		// ignored and shown (GeometryDetectFallback, "source geometry detect").
		// Returns true when the value differs from the last one set (it is parsed only then: audit LOW-1).
		bool SetGeometryDetect(const std::string& value);
		FallbackCatalog::Decision GeometryDetectFallback() const;
		// Held episodes recognised as one named parked (detect-only) entry, per entry id (the shadow nights' counter; also in the log
		// line and the history row "convention_held"). 0 for an unknown id.
		unsigned NamedHoldCount(const char* id) const;
		// SID train r2: the chain estimator's P14g holder (nullptr = none; the holder must outlive the monitor's worker). It feeds the
		// chain voter of the pipeline: the CONSENSUS (chain + classical voters) is then what AutoFactor(s) ask in place of the tracker's
		// declared value (N1, with source_id_consensus On; Off = the original, Shadow = the original decides and the would-be is logged).
		// WHEN stays the original latch's (engage moments, dwell, crossfade). The chain has no gate of its own any more.
		void SetGeometrySource(const SourceIdentity::Geometry::HeldState* held);
		// Engaged (product.source_geometry) while consensus is on but the geometry record is absent, stale or of another version.
		FallbackCatalog::Decision SourceIdGeometryFallback() const;
		// ---- the chain estimator (identity/chain/ChainEstimator.h) -----------------------------------------------------------
		// DEFAULT OFF: until SetChainEnabled(true) nothing below runs and every value is byte-identical to before. Enabled, the monitor
		// owns the estimator: it drives its mode from SetSourceIdMode (Off / Shadow / On), feeds it the frame clock (Frame), the cuts /
		// blanks / discontinuities / stream key / classical decision (the worker's analysis), and exposes P14g through GeometryView().
		// The estimator publishes into its own held-state holder, which the monitor wires as its geometry source (SetGeometrySource).
		void SetChainEnabled(bool on);
		// SID r2 safety rules (E0 validated; default OFF, nothing changes while off): R2 conventional geometry only, R3 convention-pair prior,
		// R5 asymmetric latch, R7 no latch into a menu. Takes effect at the estimator's next clean start. Setters only: the key is plumbed
		// with SID-5 (README Settings rows, plumbing pending).
		void SetSourceIdSafetyRules(bool on);
		void SetSourceIdLatchAbrTrigger(bool on);
		// Stage S2 opt-in forwarders (all default OFF; zero behavior change until explicitly enabled):
		void SetChainJointLatch(const SourceIdentity::Chain::JointLatchSettings& s);
		void SetChainStepMark(const SourceIdentity::Chain::StepMarkSettings& s);
		void SetChainConventionProposals(bool on);
		void SetChainEdgeStats(const SourceIdentity::Chain::EdgeStatsSettings& s, bool empiricalFloor = false);
		// Review L2: FORCE-ON only. While the chain voter is wired the pipeline applies decision A (block) regardless; false matters only without a chain.
		void SetSourceIdBlockClassicalAlone(bool on);
		// SID r2: the single-axis re-base (exactly one axis wanted below native by the consensus) is OFF by default: the re-base needs
		// BOTH axes (a single-axis reading is a codec-grid fluke far more often than a real anamorphic source). The detection is still
		// logged ("single-axis re-base held"). On restores the earlier behaviour. Both per-axis paths are gated: the consensus's and,
		// with SetRebaseConventionOnly (default on), the classical tracker's per-axis reading too.
		void SetSingleAxisRebase(bool on) { singleAxisRebase.store(on, std::memory_order_release); }
		bool SingleAxisRebase() const { return singleAxisRebase.load(std::memory_order_acquire); }
		// SID r2 (owner 2026-11-11): the CLASSICAL path (consensus Off, or no fresh record) and the consensus's uniform gate re-base ONLY
		// two-axis conventional pairs: both axes below native and the pair one listed, non-parked Scaling::GeometrySet geometry on the
		// delivered raster (AgreeingPair, tolerance 0.6 %). A single-axis reading (unless SetSingleAxisRebase) or a size outside the list
		// is logged once per episode and shown (Snapshot::conventionNote), never applied. The Original pathway is untouched. Needs the
		// raster width, so only AutoFactors (the host's entry) applies it (a width <= 0 there holds every re-base on both paths: the
		// list cannot be checked); AutoFactor called alone keeps the earlier law. Default ON;
		// Off restores the earlier behaviour (a setter only: no Config key, SID-5 plumbing pending).
		void SetRebaseConventionOnly(bool on) { rebaseConventionOnly.store(on, std::memory_order_release); }
		bool RebaseConventionOnly() const { return rebaseConventionOnly.load(std::memory_order_acquire); }
		bool ChainEnabled() const { return chainEnabled.load(std::memory_order_acquire); }
		// Frames for which the chain's per-frame classical snapshot (tracker reference details + the shared frame copy behind
		// detailAboveAtRatio) was built. Stays 0 while no consumer of it (ChainJointLatch, ChainStepMark) is enabled.
		uint64_t ChainSnapshotsBuilt() const { return chainSnapshotsBuilt.load(std::memory_order_relaxed); }
		// The renderer identity (the owner key of VpFrameAnalysis::Host::Owner) whose source frames the estimator reads; nullptr
		// detaches. Idempotent: a lost registration is made again. OPTIONAL: while no owner was given, Frame() finds it itself (once a
		// second): the owner is the only renderer with a registered store (VpFrameAnalysis::Host::Owner). With none or several, nothing
		// is attached and the status says "no frame tap".
		void SetChainTap(const void* owner);
		// source_id_evidence: setter only (key plumbing waits for P3). `level` is "off", "log", "log+lines" or "log+lines+frames"
		// (false: not a level, nothing changed); an empty `folder` means "sid-evidence" beside the history CSV folder.
		bool SetChainEvidence(const std::string& folder, const std::string& level);
		// The report-a-problem hotkey: dumps the estimator's evidence ring (rate limited except for this).
		void RequestChainEvidenceDump(const std::string& why);
		// Render thread (or any): one-time notices of the estimator ("Source identity: evidence logging on (shadow)", write failures).
		bool TakeChainNotice(std::string& text);
		// Ctrl+I / Config status line of the chain estimator, and the Ctrl+Alt+D detail text.
		std::string ChainStatusLine() const;
		std::string ChainDetailText() const;
		std::string ChainEvidenceStatusText() const;
		// The geometry of the delivered picture as the consumers read it (SourceGeometryView.h), on the monitor's frame clock.
		struct GeometryViews
		{
			SourceIdentity::Geometry::ConfidentGeometry confident;
			SourceIdentity::Geometry::ProvisionalGeometry provisional;
		};
		GeometryViews GeometryView(double seconds = -1.0) const;
		// The estimator itself (diagnostics, tests). Never null.
		SourceIdentity::Chain::ChainEstimator& ChainEstimatorRef() { return *chainEst; }
		// SID r2 N2: the no-cut ceiling's crossfade cue is still pending (as of the last AutoFactor(s) call; AutoFactors thread).
		bool LatchCeilingCuePendingForTest() const { return latchCeilingPending; }
		// Tests: replaces the (inert) estimator with one built with an injected clock / settings. Before SetChainEnabled(true) only.
#if defined(VP_SID_EVALUATION_BUILD)
		// Review M3: compiled into evaluation builds only (the test / replay project), never into the product.
		void SetChainEstimatorForTest(std::unique_ptr<SourceIdentity::Chain::ChainEstimator> estimator);
#endif
		// Dump v4 (identity/SidDiagDump.h; written only while VP_SID_DUMP_V4_DIR is set, decision neutral): the file-name tag of the
		// classical rows (<tag>.a_frames.csv: one row per analysed frame; <tag>.a_abr.csv: every ABR step event and every cut-confounded
		// step) and of the monitor's own estimator (<tag>.monchain.b_*.csv); a new tag re-reads the variable at the next analysed frame.
		// The depth hint (coded = decoded stream, output = delivered plane; 0 = unknown) is recorded on every row. Any thread.
		void SetDiagnosticTag(const std::string& tag);
		void SetDiagnosticDepths(int codedBits, int outputBits);
		// SID-44: opt-in suspicious source-ID diagnostic clip saver (source_id_save_suspicious_clips, default false = zero disk writes).
		void SetSaveSuspiciousClips(bool enabled, const std::string& localDir = std::string());
		bool SaveSuspiciousClipsEnabled() const { return saveSuspiciousClipsRequested.load(std::memory_order_acquire); }
		std::string SaveSuspiciousClipsDir() const
		{
			std::lock_guard<std::mutex> sg(suspiciousClipsMutex);
			return suspiciousClipsPendingDir;
		}
		// Tests: reads every analysed frame as a mixed screen (a menu / overlay episode) for the chain window policy ONLY; the trackers and the
		// classical decision are not affected. Off in every ordinary run.
		void SetMixedForTest(bool mixed) { mixedForTest.store(mixed, std::memory_order_release); }
		// Tests: the next analysed frame is reported as a cut to the chain events ONLY (NoteEvent Cut and the window policy); the trackers' own
		// cut detection, the pipeline and the history row are not affected. One-shot, consumed with the consensus On / Shadow and the chain enabled; off in every ordinary run.
		void ForceCutForTest() { cutForTest.store(true, std::memory_order_release); }
		// N2 (diagnostic): native-looking frames the trackers left out because the consensus held an upscaled source on confident chain
		// evidence (Tracker::ChainHeld, summed over the three trackers; 0 in Off / Shadow).
		unsigned long long NativeFramesHeldByChain() const { return nativeHeldByChain.load(std::memory_order_relaxed); }
		// Render thread: apply the consensus's re-base requests to the Indicator port, each generation exactly once.
		int ApplySourceIdRebase(SourceIdentity::IndicatorPort& port);
		// Render thread: true once per firing of the one-time "stream quality dropped" notice (`seen`: the caller's serial).
		// Only in On: a shadow ABR notice never reaches the user.
		bool TakeSourceIdNotice(uint64_t& seen, std::string& text) const { return SourceIdConsensus() && sourceId.TakeNotice(seen, text); }
		unsigned long long SourceIdEvents() const { return sourceIdEvents.load(std::memory_order_relaxed); }
		// Bug hunt 34 item 1: true while the tiles are read back without waiting (D3D11 staging);
		// false before the first frame, on another API, or when the staging could not be made on
		// D3D11 (then libplacebo's readback, which waits there: the renderer can show it).
		bool NativeReadback() const { return nativeHolder != nullptr; }
		bool NativeReadbackFailed() const { return nativeReadbackFailed.load(std::memory_order_acquire); }

		// Render thread: the re-base factor auto wants for a native height
		// (1 = native), and why ("" when unchanged). Planner Q2 (2026-10-16): back to
		// native at once on detail above the re-based height or a discontinuity; when
		// only the confidence fell, at the next cut, at most kDisengageWaitSeconds later.
		// `seconds`: a monotonic clock (tests); < 0 = the steady clock.
		double AutoFactor(int nativeHeight, double minimumConfidence, std::string& why, double seconds = -1.0, uint64_t renderSequence = 0);
		// Per axis: the uniform factor when it is engaged (both = AutoFactor), else the
		// per-axis factors (width, height) under the same rules - engage at a cut or a
		// black frame, native at once on detail or a discontinuity.
		void AutoFactors(int nativeWidth, int nativeHeight, double minimumConfidence, std::string& why,
			double& factorX, double& factorY, double seconds = -1.0, uint64_t renderSequence = 0);
		static constexpr double kDisengageWaitSeconds = 5.0;

		// Latch fixes (owner 2026-10-17): how a change is shown. An engagement confirmed by the
		// evidence switches at the first cut, real black, fast pan or low-detail moment, at once
		// (the event hides it); with none of them within source_resolution_engage_max_wait_s it
		// crossfades from the path on screen to the re-based one over source_resolution_crossfade_s.
		// A return to native (detail above, or the confidence gone) is immediate, faded over at
		// most kMaxReleaseFade (source_resolution_release_fade_s). A discontinuity is a hard switch.
		// The renderer draws `from` with weight 1 - `weight` and `to` with `weight`
		// (pl_render_image_mix, FadeMixTimestamps).
		struct Transition
		{
			double fromX = 1.0, fromY = 1.0;   // the factors being left
			double toX = 1.0, toY = 1.0;       // the factors applied (AutoFactors' result)
			double weight = 1.0;               // of `to`: 1 = no fade in progress
			double duration = 0.0;             // of the fade (0 = a hard switch)
			bool Active() const { return weight < 1.0; }
		};
		// Render thread, after AutoFactors (the same clock; < 0 = the steady clock).
		Transition AutoTransition(double seconds = -1.0) const;
		// F-08 + F35 (Route 1): while warm-up holds the active factors away from lastFactor,
		// upgrade any fade=0 cut-armed switch to CrossfadeSeconds() and refresh fadeStart so
		// release never hard-cuts mid-shot.
		void DeferTransitionWhileHeld(double activeX, double activeY, double now = -1.0);
		// F35 (Routes 1, 6, 7, 8): ONE rule where the factor in force changes — unless this
		// exact frame is a zero-fade event switch (cut/black/discontinuity) that was not held,
		// crossfade from (previousX, previousY) to (activeX, activeY).
		void EnsureCrossfadeOnFactorChange(double previousX, double previousY, double activeX, double activeY,
			double now = -1.0, uint64_t renderSequence = 0);
		// S5 (F96): explicitly start a crossfade (e.g. turning rebase_kernel_match off while re-based).
		void StartCrossfade(double fromX, double fromY, double toX, double toY, double now = -1.0);
		void SetEngageTiming(double maxWaitSeconds, double crossfadeSeconds, double releaseFadeSeconds)
		{
			engageMaxWait = (std::max)(0.0, maxWaitSeconds);
			crossfade = (std::max)(0.0, crossfadeSeconds);
			releaseFade = (std::min)(kMaxReleaseFade, (std::max)(0.0, releaseFadeSeconds));
		}
		double EngageMaxWait() const { return engageMaxWait; }
		double CrossfadeSeconds() const { return crossfade; }
		double ReleaseFade() const { return releaseFade; }
		static constexpr double kMaxReleaseFade = 0.25;
		// The whole frame's motion of the source pair ending at `sequence` (native px per source
		// frame; the optical-flow engine's global vector when it is usable), for the fast-pan switch.
		void SetMotion(double pixelsPerFrame, uint64_t sequence) {
			panPixelsPerFrame = pixelsPerFrame;
			panSequence = sequence;
		}
		// A pan at least this fast (picture heights per second, so independent of the resolution and
		// of the frame rate) blurs the picture enough to hide the switch.
		static constexpr double kPanHeightsPerSecond = 0.5;
		// The fade's weight of the new path: linear in time, 0 at the start, exactly 1 at the end.
		static double FadeWeight(double elapsed, double duration);
		// The frame-mix timestamps (old, new) that give libplacebo's triangle mixer the weights
		// (1 - w, w), and a CPU model of that mix (tests: monotonic, exact at the endpoints).
		static void FadeMixTimestamps(double weight, float timestamps[2]);
		static float FadeMixValue(float oldValue, float newValue, double weight);
		double AutoRatio() const { return autoAppliedShared.load(std::memory_order_acquire); }
		// The source_resolution setting in force (render thread sets it; any
		// thread reads it, for the status line).
		void SetSelection(const std::string& value);
		// source_resolution_text_guard (owner 2026-10-16): leave tiles holding overlay text
		// (the player's subtitles at the output resolution) out of the readings.
		void SetTextGuard(bool on) { textGuard.store(on, std::memory_order_release); }
		// source_resolution_mixed_guard (audit 2026-10-16): a mixed screen reads native.
		void SetMixedGuard(bool on) { mixedGuard.store(on, std::memory_order_release); }
		// Hunt 2 M2/M3 (source_coding_fixes): the robust coding readings (Thresholds::codingFixes).
		void SetCodingFixes(bool on) { codingFixes.store(on, std::memory_order_release); }
		// [vprenderer] source_resolution_latch_fixes (latch review 2026-10-17, default on): re-engage
		// on the standard after native evidence, level-aware native readings, the per-tile floor test,
		// shape-aware cuts, the real-black engage, the look-ahead preferred, the tile a fraction of the
		// picture height, tracker gaps routed as discontinuities. false: the behaviour before.
		void SetLatchFixes(bool on) { latchFixes.store(on, std::memory_order_release); }
		// SR-8: the kernel fits (~25 ms each, at a 2:1 reading) run only when rebase_kernel_match is on OR source identity is running
		// (Shadow / On: the chain input carries the classical kernel). Default on (a monitor nobody told keeps its behaviour); the host
		// passes settings.rebaseKernelMatch each render (EntrancePlanner). KernelFits() = the fits performed (tests, status).
		void SetKernelMatch(bool on) { kernelMatchWanted.store(on, std::memory_order_release); }
		bool KernelMatch() const { return kernelMatchWanted.load(std::memory_order_acquire); }
		uint64_t KernelFits() const { return kernelFitsDone.load(std::memory_order_acquire); }
		bool LatchFixes() const { return latchFixes.load(std::memory_order_acquire); }
		// [vprenderer] source_resolution_cut_fixes (h3-latch 2026-10-18, default on; needs the latch fixes):
		// the cut judge tells camera moves, scrolls, dark passes and flashes from cuts (the look-ahead's
		// per-frame judge with the flash window, the luma distribution, the next analysed frame), finds
		// same-level shot / reverse-shot cuts, and the shots need part of the time. false: the latch
		// fixes' judge alone.
		void SetCutFixes(bool on) { cutFixes.store(on, std::memory_order_release); }
		bool CutFixes() const { return cutFixes.load(std::memory_order_acquire); }
		// The look-ahead's per-frame evidence for the source frames (from, to] (tests, diagnostics).
		SourceResolution::FrameEvidence LookAheadEvidence(uint64_t from, uint64_t to) const;
		// source_resolution_evidence_shots / _seconds (the Picture slider): the shots and time
		// of agreeing evidence before auto declares a lower source; the per-axis trackers
		// need twice both.
		void SetEvidence(int shots, double seconds)
		{
			evidenceShots.store(shots, std::memory_order_release);
			evidenceSeconds.store(seconds, std::memory_order_release);
		}
		std::string Selection() const;

		void Release(pl_gpu gpu);
		// Owner 2026-10-16 (debugging auto), SID-B0 2026-11-07: one SESSION-LONG file family per session in `folder`,
		// "source-resolution <yyyymmdd-hhmmss>.csv" - every analysed frame's reading and every auto decision with its
		// reason, appended every few seconds; when a file reaches the rotation limit (default 20 MB) the log continues in
		// "source-resolution <stamp>-002.csv", -003, ... of the same session (SourceHistoryLog.h). The newest
		// kHistorySessions sessions are kept (all their files); older ones are deleted when a session starts (by the first
		// flush). The columns after `note` let the identity consensus be replayed from the file alone. Empty folder = off.
		void SetHistoryFolder(const std::string& folder);
		// Before SetHistoryFolder (tests): the rotation limit in bytes (0 = the default).
		void SetHistoryRotateBytes(uint64_t bytes) { historyRotateBytes = bytes; }
		std::string HistoryPath() const { return historyLog.CurrentPath(); }
		static constexpr size_t kHistorySessions = SourceHistory::kDefaultSessions;
		void FlushHistoryNow() { FlushHistory(true); }
		double intervalSeconds = 0.5;   // tile copies per second: 2
		// The largest analysis tile (the readback buffer's size); with the latch fixes the tile is
		// SourceResolution::TileSize(picture height) (128 at 1080, 256 at 2160), else always kTile.
		static constexpr int kTile = 256;
		int TileFor(double pictureHeight) const { return LatchFixes() ? SourceResolution::TileSize(pictureHeight, kTile) : kTile; }
		// The base 4 x 2 grid, plus two more rows (SourceResolution::PlaceTiles) while a lower
		// reading is declared or being gathered - so a picture-in-picture or UI between the base
		// tiles is seen before the frame is re-based (mixed-screen guard).
		static constexpr int kMaxTiles = 16;
		static constexpr int kBaseTiles = 8;
		bool DenseGrid() const { return denseGrid.load(std::memory_order_acquire); }

		// Look-ahead verification (owner 2026-10-16: "since we have look ahead the
		// analysis can look ahead and ensure the upcoming frames are in accordance
		// with the previous assumption"). The render loop shows the monitor the
		// queued frames ahead of display (10-bit luma through `luma(x, y)`, the
		// active picture rectangle), oldest first. A cheap check per frame finds a
		// cut or a black/flat frame ahead; while an auto change is pending, the
		// first frame with picture after it is analysed on a separate worker (the
		// tracker is not touched). AutoFactor, told the sequence being rendered,
		// then switches exactly on the cut / black frame when that reading agrees
		// with the change, or cancels the change when the next shot disagrees (it
		// waits for a later cut). With no frames ahead nothing changes.
		using LumaSampler = std::function<int(int x, int y)>;
		void LookAheadFrame(uint64_t sequence, int width, int height, const LumaSampler& luma,
			int left, int top, int right, int bottom);
		// W21-2: the same with the sampler's declared code range (a 12-bit source: 4095), CodedLumaSampler.h. The look-ahead normalises by
		// `codeMaximum`; the axis-level thresholds keep their meaning (a fraction of the range).
		void LookAheadFrame(uint64_t sequence, int width, int height, const CodedLumaSampler& luma,
			int left, int top, int right, int bottom);
	private:
		void LookAheadFrameCoded(uint64_t sequence, int width, int height, const LumaSampler& luma, uint32_t codeMaximum,
			int left, int top, int right, int bottom, double blackOverride = -1.0);
	public:
		struct AheadState
		{
			uint64_t eventSequence = 0;    // the cut / black frame ahead (0 = none)
			uint64_t targetSequence = 0;   // the frame analysed for it
			bool ready = false, informative = false;
			double ratio = 1.0;
			unsigned long long verified = 0, cancelled = 0;
		};
		AheadState Ahead() const;
		// Tests: the look-ahead worker, after TAKING a job, blocks until released (stopping still wakes it).
		void SetAheadWorkerHoldForTest(bool hold);
		// Tests: the look-ahead's state as its worker would leave it (an event frame found, analysed), and the newest frame it has read.
		void SetAheadForTest(const AheadState& state, uint64_t lastSequence) {
			std::lock_guard<std::mutex> lock(aheadMutex);
			ahead = state;
			aheadLastSequence = lastSequence;
		}
		// Tests without a GPU: one analysed frame from normalised tiles (kTile x kTile each),
		// through the same path as a captured frame, synchronously.
		void AnalyseTilesForTest(const std::vector<float>& tiles, int count, double seconds, int nativeWidth, int nativeHeight);
		// ... with the tiles' centres (normalised) and the base-grid count, as Frame() hands a
		// captured job to the worker (SourceResolution::PlaceTiles; the dense grid included).
		void AnalyseTilesForTest(const std::vector<float>& tiles, int count, double seconds, int nativeWidth, int nativeHeight,
			const std::vector<float>& tileX, const std::vector<float>& tileY, int baseTiles);
		// ... with tiles of `tileSize` px (TileFor) and the signal's black (normalised).
		void AnalyseTilesForTest(const std::vector<float>& tiles, int count, double seconds, int nativeWidth, int nativeHeight,
			const std::vector<float>& tileX, const std::vector<float>& tileY, int baseTiles, int tileSize, double blackLevel = 64.0 / 1023.0);
		// ... and the frame's source sequence (the look-ahead's evidence for the step; 0 = none).
		void AnalyseTilesForTest(const std::vector<float>& tiles, int count, double seconds, int nativeWidth, int nativeHeight,
			const std::vector<float>& tileX, const std::vector<float>& tileY, int baseTiles, int tileSize, double blackLevel, uint64_t sequence);
		void SetBandMemo(VpSkeleton::SkeletonMemo* memo);
		// Tests only (efficiency 2026-10-24): called on the analysing thread just before the
		// kernel fits, with `mutex` released (a test can prove Read() does not wait for a fit).
		static void (*kernelFitProbeForTest)(Monitor&);

	private:
		struct Job
		{
			std::vector<float> values;   // tiles x kTile x kTile, normalised samples
			int tiles = 0;
			int codeMaximum = 1023;
			double scale = 1023.0;       // sample -> code
			double seconds = 0.0;
			int nativeWidth = 0, nativeHeight = 0;
			// The tiles' centres in the picture (normalised; empty: the 4-column layout) and how
			// many of them are the base grid (the frame signature; 0 = all).
			std::vector<float> tileX, tileY; std::vector<uint32_t> tileOriginX, tileOriginY;
			int baseTiles = 0;
			int tileSize = kTile;
			double blackLevel = 64.0 / 1023.0;
			uint64_t sequence = 0;       // the source frame copied (h3-latch: look-ahead evidence)
			uint64_t streamKey = 0;      // R3: SetStreamKey's value when the copy was taken
			uint64_t epoch = 0;          // frame-bound: Discontinuity() count when the copy was taken
			bool hadBacklog = false;     // O#6: another frame-bound job was already queued behind this one when popped
		};
		// Frame-bound: one analysed result waiting for its render sequence.
		struct Held
		{
			uint64_t sequence = 0, epoch = 0;
			Snapshot snap;
			bool dense = false;   // denseGrid after this analysis
			bool reset = false;   // the analysis itself reset the evidence (gap / tracker discontinuity)
		};
		// Source time made monotone: a backward step keeps the mapped time still and re-bases (counted).
		struct SourceClock
		{
			bool have = false;
			double lastRaw = 0.0, lastMapped = 0.0;
			double Advance(double raw, std::atomic<unsigned long long>& stepsBack);
			double Peek(double raw) const;
			void Reset() { have = false; }
		};
		double DecisionNow(double seconds);                 // render thread (AutoFactor / AutoFactors)
		double DecisionPeek(double seconds) const;          // AutoTransition
		bool ReleaseHeldFor(uint64_t sequence, bool timedOut = false);   // true: a reset to apply
		double BeginBoundFrame(uint64_t sourceSequence, double seconds);   // Frame()'s frame-bound front part
		// Frame()'s parts (see FrameBegin / FrameSubmit).
		void PrepareGpu(pl_gpu g);
		void CollectFinished(double seconds, bool bound);
		std::string NoteSource(const pl_frame& source, uint64_t sourceSequence, double raw);   // returns NotReadReason
		// The one placement law of the tile grid for this source (crop, tile size, dense grid as of the released analysis):
		// SubmitTiles places tiles with it, NoteSource judges "picture too small" with it (CPU only, from the luma size).
		std::vector<SourceResolution::TilePlace> PlaceFor(const pl_frame& source, bool bound, int* baseTiles, int* tileSize) const;
		void SubmitTiles(pl_dispatch dispatch, const pl_frame& source, uint64_t sourceSequence, double raw, double seconds,
			bool bound, const std::string& notRead);
		struct FrameCarry { bool valid = false, bound = false; uint64_t sequence = 0; double raw = 0.0, seconds = 0.0; };
		FrameCarry carry;   // FrameBegin -> FrameSubmit (render thread)
		void PushHeld(const Job& j, bool reset);            // with `mutex` held
		void RecordWaitMissLocked(WaitMissCause cause, uint64_t framesLate, double analyseMs);   // with `mutex` held
		void ResetVisible();                                // with `mutex` held
		void NoteSubmitted(uint64_t sequence);
		void FinishSequence(uint64_t sequence);
		bool ReadSharedScene(uint64_t seq, SharedSceneInput& out, const char** why) const;
		bool ReadSharedP4(uint64_t seq, SharedP4Input& out, const char** why) const;
		void NoteU7Fallback(const char* why) const;
		void NoteP4Fallback(const char* why) const;
		mutable std::mutex sharedReaderMutex;
		SharedSceneFn sharedSceneReader;
		SharedP4Fn sharedP4Reader;
		mutable std::atomic<unsigned long long> u7SceneSharedCount, u7SceneFallbackCount;
		mutable std::atomic<unsigned long long> p4StatsSharedCount, p4StatsFallbackCount;
		mutable std::string u7SceneFallbackWhyLast, p4StatsFallbackWhyLast;
		void Worker();
		void Fail(const char* what, double seconds);
		// One history row (event .. note, 13 fields) plus the replay / identity columns (SourceHistory::kExtraColumns fields
		// as ",a,b,..."; empty for events that carry none).
		void Record(const std::string& row, const std::string& extras = SourceHistory::EmptyExtras());
		void FlushHistory(bool force);
		void Analyse(Job& job);
		void ResetEvidence(const char* cause);   // with `mutex` held: back to native, all evidence cleared
		std::string gapReason;                   // the last gap's text (ResetEvidence keeps a pointer)
		double lastAnalysedSeconds = -1.0;
		std::atomic<uint64_t> lastAnalysedSequence{ 0 };
		// Frame-bound state.
		std::atomic<bool> frameBound{ false };
		std::atomic<uint32_t> frameLead{ 0 };
		std::atomic<uint64_t> epoch{ 0 };
		std::atomic<uint64_t> discontinuityEpoch{ 0 };   // SR-4: the epoch the last Discontinuity() moved to (its worker reset is owed)
		uint64_t awaitEvidenceEpoch = 0;                 // render thread (live mode): no wish until a snapshot with evidenceEpoch >= this
		bool awaitNoted = false;                         // the wait's status text was given once for this reset
		bool uniformAwaitingEvidence = false;            // AutoFactor's verdict for the call, read by AutoFactors
		std::atomic<uint64_t> analysedThrough{ 0 };
		std::atomic<uint64_t> releasedThrough{ 0 };   // the last release point (s - D) of ReleaseHeldFor; a result at or before it is late
		std::atomic<unsigned long long> waitsMissed{ 0 }, heldDropped{ 0 }, heldStale{ 0 }, jobsDropped{ 0 }, clockStepsBack{ 0 }, submitSkipped{ 0 }, engagedReactive{ 0 };
		std::atomic<unsigned long long> aheadMissedCount{ 0 };   // SR-3
		std::atomic<unsigned long long> waitMissLatePollCount, waitMissDropOrBacklogCount, waitMissTimeoutCount;
		WaitMissCause lastWaitMissCause = WaitMissCause::None;   // guarded by `mutex`
		uint64_t lastWaitMissFramesLate = 0;                     // guarded by `mutex`
		double lastWaitMissAnalyseMs = 0.0;                      // guarded by `mutex`
		uint64_t timedOutThrough;                                // guarded by `mutex`: bound sequences already billed as BoundedWaitTimeout
		unsigned long long seenJobsDropped, seenHeldDropped, seenSubmitSkipped;   // guarded by `mutex`: delta trackers for DropOrBacklog vs LatePoll
		std::atomic<bool> deterministicWait;
		std::atomic<uint32_t> deterministicWaitBoundUs;
		std::atomic<uint32_t> deterministicSlackUs, deterministicGuardUs;
		std::atomic<unsigned long long> deterministicWaitCalls, deterministicWaitYields;
		bool haveBoundWaitSeq = false;                           // render thread: avoids double wait across BeginBoundFrame + AutoFactor
		uint64_t lastBoundWaitSeq = 0;
		std::atomic<bool> denseGridApplied{ false };
		Held held[kHeldCap];            // ring, guarded by `mutex`
		size_t heldHead = 0, heldCount = 0;
		Snapshot visible;               // what Read() returns when frame-bound (guarded by `mutex`)
		std::deque<Job> jobQueue;       // frame-bound FIFO to the worker (guarded by `mutex`)
		mutable std::mutex outMutex;    // leaf lock: the frames in flight
		std::condition_variable outCv;  // notified on FinishSequence / SetFrameBound / ~Monitor
		bool outStopping = false;       // guarded by `outMutex`
		std::deque<uint64_t> outstanding;
		SourceClock submitClock, decideClock;   // render thread

		// GPU side (render thread).
		pl_gpu gpu = nullptr;
		pl_buf ring[2] = {};
		bool busy[2] = {};
		// Bug hunt 34 item 1 (2026-10-31): on D3D11 pl_buf_poll never says "busy" and pl_buf_read
		// blocks (a GPU-frame stall twice a second), so the tiles go through a native staging
		// pair there (NativeReadback.h: kReadbackWidth-wide R32F rows); libplacebo's buffers
		// elsewhere.
		static constexpr int kReadbackWidth = 1024;
		std::shared_ptr<void> nativeHolder;   // LedDrive::NativeTexReadback (kept out of this header)
		bool nativeTried = false;
		std::atomic<bool> nativeReadbackFailed{ false };   // W23-NEON-M5: D3D11 staging creation failed
		Job pendingMeta[2];
		int nextSlot = 0;
		double lastSubmit = -1e9;
		std::string signature;
		std::string notReadLogged;
		bool pictureTooSmall = false;   // SR-12: the last tile pass found no room for a tile (render thread)
		bool haveRateRaw = false;       // SR-11: the source clock of the previous frame (render thread)
		double lastRateRaw = 0.0;
		unsigned rateStalled = 0;       // frames in a row whose source time did not move

		// Worker side.
		std::thread worker;
		mutable std::mutex mutex;
		// Efficiency 2026-10-24: held for a whole analysis and for a reset (always before `mutex`),
		// so the kernel fit can run with `mutex` released and no reset can interleave.
		std::mutex evidenceMutex;
		std::condition_variable wake;
		bool stopping = false;
		bool haveJob = false;
		bool workerPausedForTest;   // guarded by `mutex` (initialized false in Monitor::Monitor)
		Job job;
		std::atomic<bool> discontinuityPending{ false };   // SR-10: a Discontinuity() cause waits for the worker (text in pendingCauseText)
		mutable std::mutex causeMutex;                              // leaf lock: the owned cause texts below
		std::mutex postMutex;                               // leaf lock: postedCauses (PostDiscontinuity)
		std::vector<std::string> postedCauses;
		std::atomic<bool> postedAny{ false };
		std::atomic<unsigned long long> postedDropped{ 0 };   // causes dropped by the queue bound (shown by Describe, never silent)
		void ApplyPostedDiscontinuities();                  // render thread, at a frame boundary
		std::string pendingCauseText, renderCauseText;
		bool haveRenderCause = false;
		std::atomic<uint64_t> streamKey{ 0 };                       // R3 (SetStreamKey)
		std::atomic<unsigned long long> staleJobsDropped{ 0 };
		mutable std::atomic<unsigned long long> qualityFallbackReads[8] = {};   // per SourceIdentity::QualityConsumer (U12 SharedQuality)
		SourceResolution::Tracker tracker;
		// Source identity (worker side; Held() is the only part other threads read).
		SourceIdentity::Pipeline sourceId;
		std::atomic<int> sourceIdMode{ 0 };        // SourceIdMode, the effective one
		std::atomic<int> sourceIdRequested{ 0 };   // SourceIdMode as requested (SetSourceIdMode)
		std::atomic<bool> originalPathway{ false };
		void ApplySourceIdMode();
		std::atomic<bool> sourceIdNotice{ true };
		std::atomic<bool> sourceIdNoticeDirty{ false };
		std::atomic<bool> sourceIdResetPending{ false };
		std::atomic<unsigned long long> sourceIdEvents{ 0 };
		unsigned long long sourceIdLastCuts = 0;
		// Dump v4 (worker only, except the tag and the depth hint)
		SourceIdentity::Diag::Tag diagTag;
		SourceIdentity::Diag::File diagFrames, diagAbr;
		std::atomic<int> diagCodedBits{ 0 }, diagOutputBits{ 0 };
		uint64_t diagConfounded = 0;   // the detector's confounded count already written
		// SID-44: opt-in suspicious diagnostic-number saver (zero disk writes/allocations when off; Original pathway forces off).
		// Render thread updates pending config under suspiciousClipsMutex with zero disk I/O; worker thread owns all saver disk I/O.
		std::atomic<bool> saveSuspiciousClipsRequested{ false };
		std::atomic<bool> saveSuspiciousClipsApplied{ false };
		std::atomic<bool> suspiciousClipsHadExplicitDir{ false };
		std::atomic<uint64_t> suspiciousConfigGen{ 0 };
		mutable std::mutex suspiciousClipsMutex;
		std::string suspiciousClipsDir;
		std::string suspiciousClipsPendingDir;
		bool suspiciousClipsPendingEnabled = false;
		uint64_t workerSuspiciousConfigGen = 0; // worker thread only
		std::string suspiciousSessionTag;       // worker thread only (unique per session so old files are not overwritten)
		std::string lastSuspiciousReason;       // worker thread only (save only on change)
		SourceIdentity::Diag::SuspiciousClipSaver suspiciousClipSaver; // worker thread only
		unsigned long long suspiciousLastForensicLowRung = 0;
		SourceIdentity::RebaseApplier sourceIdRebase;   // render thread
		mutable std::mutex gateMutex;
		FallbackCatalog::Decision gateDecision;         // written by AutoFactor(s), read for the status
		// The gate's view of the record at `now` (render thread): fresh = usable; ratios are the latched axes (1 = native).
		struct IdGate { bool on = false, fresh = false; double ratioH = 1.0, ratioV = 1.0; bool latchedH = false, latchedV = false; uint64_t seq = 0; int64_t timeUs = 0; };
		IdGate SourceIdGate(double now);
		// The newest P14g record the monitor may use: decodable, not from before the last discontinuity. `cause` = kCause* when none.
		// `seq` != 0: the latest sealed record with evalSeq <= seq (the P14g contract: a frame-bound consumer never reads the future);
		// 0 = the newest of all (status, fallback and other live displays).
		bool ReadGeometry(SourceGeometry::Record& rec, unsigned& cause, uint64_t seq = 0) const;
		uint64_t sourceIdLastRowSeq = 0;           // worker: the source sequence of the newest analysed frame (era floor for P14g records)
		FallbackCatalog::Decision geometryDecision;     // product.source_geometry, written by AutoFactor(s) (gateMutex)
		std::atomic<const SourceIdentity::Geometry::HeldState*> geometrySource{ nullptr };
		// the chain estimator (created by the constructor, never null; inert until SetChainEnabled(true)).
		std::unique_ptr<SourceIdentity::Chain::ChainEstimator> chainEst;
		std::atomic<bool> singleAxisRebase{ false };   // SID r2: see SetSingleAxisRebase
		bool singleAxisHeldLogged = false;             // AutoFactors thread: the held detection was logged for the current episode
		std::atomic<int> singleAxisHeldAxis{ -1 };      // SID r2 L6: the held single axis (0 H, 1 V; -1 none) for the status line
		std::atomic<double> singleAxisHeldRatio{ 1.0 };
		std::atomic<bool> rebaseConventionOnly{ true };  // see SetRebaseConventionOnly
		bool ConventionApplies() const;                  // the restriction is on and the Original pathway is not selected
		bool autoConventionCheck = false;               // render thread: AutoFactor called by AutoFactors (the convention check runs)
		int autoRasterWidth = 0;                         // render thread: AutoFactors' raster width for AutoFactor (0 = unknown: no check)
		bool uniformConventionHeld = false;              // render thread: AutoFactor held its uniform wish (non-standard size)
		double uniformHeldH = 1.0, uniformHeldV = 1.0;
		std::atomic<int> conventionHeldKind{ 0 };        // published by AutoFactors: 0 nothing held, 1 single-axis, 2 non-standard size
		std::atomic<double> conventionHeldH{ 1.0 }, conventionHeldV{ 1.0 };
		std::atomic<int> conventionRasterW{ 0 }, conventionRasterH{ 0 };   // AutoFactors' delivered raster (named recognition)
		std::atomic<unsigned> geometryDetectMask{ Scaling::GeometrySet::DefaultDetectMask() };   // the default: wide
		mutable std::mutex geometryDetectMutex;
		std::string geometryDetectUnknown;               // unknown source_geometry_detect ids (geometryDetectMutex)
		std::string geometryDetectValue;                 // the last value set (geometryDetectMutex)
		bool geometryDetectSet = false;                  // a value was set (geometryDetectMutex)
		struct HoldKey                                   // ConventionHoldChanged's inputs (render thread)
		{
			bool original = false; int kind = 0, axis = -1, rasterW = 0, rasterH = 0; unsigned mask = 0u;
			double h = 1.0, v = 1.0, ratio = 1.0;
			bool operator==(const HoldKey& o) const { return original == o.original && kind == o.kind && axis == o.axis &&
				rasterW == o.rasterW && rasterH == o.rasterH && mask == o.mask && h == o.h && v == o.v && ratio == o.ratio; }
		};
		HoldKey seenHold;
		bool seenHoldValid = false;
		std::atomic<unsigned> namedHoldCounts[32] = {};   // per GeometrySet index: named held episodes
		// The parked entry a held reading rH x rV is (nullptr = a generic hold); NamedHold also counts and logs a new episode
		// when `count` (audit LOW-2: the readers use the const NamedHoldName).
		const char* NamedHoldName(double rH, double rV) const;
		const char* NamedHold(double rH, double rV, bool count);
		std::string ConventionNote() const;              // the Snapshot::conventionNote text ("" = nothing held)
		std::atomic<bool> chainEnabled{ false };
		std::atomic<bool> chainJointLatchOn{ false };   // the estimator's effective (gated) joint-latch request, mirrored by SetChainJointLatch
		std::atomic<bool> chainStepMarkOn{ false };     // the estimator's step-mark request, mirrored by SetChainStepMark
		std::atomic<uint64_t> chainSnapshotsBuilt{ 0 };
		std::atomic<unsigned long long> nativeHeldByChain{ 0 };
		std::string chainHistoryFolder;      // SetHistoryFolder's folder (guarded by `mutex`)
		std::string chainEvidenceFolder;     // SetChainEvidence's folder ("" = beside the history CSV)
		std::string chainEvidenceLevel = "off";
		void ApplyChainEvidence();           // pushes the effective folder + level into the estimator (any thread)
		void ApplyChainEvidenceLocked();     // the same with `mutex` held
		std::string ChainStatusCached() const;   // the Snapshot::chainNote text, rebuilt at most every 500 ms
		mutable std::mutex chainStatusMutex;
		mutable std::string chainStatusText, chainNotice;
		mutable std::chrono::steady_clock::time_point chainStatusAt{}, chainNoticeAt{};
		mutable bool chainStatusValid = false;
		std::atomic<bool> chainTapExplicit{ false };   // SetChainTap(owner) was called (any thread): no auto-discovery (render thread reads it)
		bool chainWasBlank = false;         // worker: the previous analysed frame was non-informative (the Blank event fires on the rising edge only)
		SourceIdentity::Chain::WindowClearPolicy chainWindowPolicy;   // worker: the end of a mixed episode / the first cut after one asks the estimator to clear its window
		ClassicalRefDetailSnapshot lastUpscaleRefTable;               // worker (NEW-H1): retained upscale ReferenceDetail snapshot while chain is latched
		std::atomic<bool> mixedForTest{ false };
		std::atomic<bool> cutForTest{ false };
		unsigned chainProbe = 0;             // render thread: frames since the last owner probe
		std::string chainFormatSent;         // render thread: the input format text last handed to the estimator
		std::deque<std::pair<double, double>> live;          // (seconds, ratio) of informative frames
		std::deque<std::pair<double, double>> coherence;     // (seconds, min axis coherence)
		unsigned long long lastCuts = 0;
		unsigned long long lastFadeBoundaries = 0;
		double qualitySmoothed = -1.0, bitsSmoothed = 0.0;
		uint64_t codingSeq = 0;   // worker only: the memo sequence of a frame the host did not number
		std::atomic<bool> aheadRan{ false };   // the look-ahead worker analysed a frame (coding neutral there)
		bool codingUnavailableNow = false;   // worker only: the latest frame's P16 acquire failed
		std::string codingWhyNow;
		bool codingWithoutMemoNow = false;   // worker only: the latest frame took P16's no-store fallback (visible)
		unsigned long long codingWithoutMemoFrames = 0;   // worker only: frames that took it (shown)
		SourceIdentity::Forensics::BitDepthSprtAccumulator bitDepthSprt;
		double anchorHistNorm[1024] = {};
		bool haveAnchorHist = false;
		double lastForensicSeconds = -1.0;
		uint64_t lastForensicCutSeq = 0;
		double ViewNow(double seconds) const;
		std::atomic<double> lastFrameBoundSeconds{ -1.0 };
		unsigned long long forensicTileFallbackFrames = 0;
		unsigned long long forensicLowRungFrames = 0;
		Snapshot snapshot;
		SourceHistory::Log historyLog;
		uint64_t historyRotateBytes = 0;
		std::chrono::steady_clock::time_point lastFlush{};

		// Look-ahead (render thread, plus its worker under aheadMutex).
		void AheadWorker();
		void ClearAheadEvent();         // SR-1: drop the look-ahead event (a down move is no longer pending); takes aheadMutex
		void DropAheadEventMissed(uint64_t eventSequence);   // SR-3: an event without a verdict at its window: dropped and counted
		bool WaitForAheadVerdict(uint64_t eventSequence);    // SR-3: the deterministic run's bounded wait for the event's look-ahead job
		void ClearAheadEventLocked();   // the same with aheadMutex held; also drops a queued job and moves the job generation on
		mutable std::mutex aheadMutex;
		std::condition_variable aheadWake;
		std::thread aheadThread;
		std::condition_variable aheadDone;   // notified when a job finished or the event was dropped (the bounded verdict wait)
		bool aheadStopping = false;
		bool aheadHaveJob = false;         // a job is queued and not yet taken by the worker (SR-2)
		bool aheadBusy = false;            // the worker has taken a job and is analysing it
		bool aheadHoldForTest = false;     // tests: the worker blocks after taking a job until released
		uint64_t aheadJobGeneration = 0;   // moves on at every queue, new event, clear, Discontinuity and reset; a stale job never lands
		std::vector<float> aheadTiles;   // the target frame's tiles, normalised
		int aheadTileCount = 0;
		int aheadTileSize = kTile;
		double aheadBlackLevel = 64.0 / 1023.0;   // SR-5: the queued job's black (normalised), carried like Job::blackLevel
		int aheadCodeMaximum = static_cast<int>(Vpv::AnalysisDomain::kAxisMax);   // W21-2: the queued tiles' declared code range (their spectra's step law)
		AheadState ahead;
		uint64_t aheadSeenEpoch = 0;
		uint64_t aheadLastSequence = 0;
		uint64_t aheadPrevEraHigh = 0;   // the highest sequence walked before the last era change (frames at or below it are re-walks)
		std::atomic<unsigned long long> aheadReWalkFrames{ 0 };
		std::string aheadReWalkCauseText;   // guarded by causeMutex (a leaf lock): written once per ahead era, read for the status text
		void BeginAheadEra(uint64_t newEpoch);
		void DiscontinuityImpl(const char* cause, const std::function<void()>* inWindow);   // the one Discontinuity body
		void NoteAheadReWalk();
		std::string ReWalkCauseText() const;
		double aheadLastMean = -1.0;
		std::vector<double> aheadLastPattern;   // latch fixes: the last ahead frame with a shape
		SourceResolution::Tracker::CutJudge aheadCutJudge;
		// Cut fixes: the per-frame judge (render thread writes, worker reads Evidence) under its mutex.
		Vpv::Skeleton::SceneDemand sceneDemand;   // the U7 raise (SyncSceneDemand); owner key = this
		std::atomic<const void*> sceneOwnerHost{ nullptr };   // bound renderer host key for multi-renderer SceneRecordReader queries
		std::atomic<const void*> boundHost{ nullptr };        // latched renderer host key for multi-renderer P16/chain/summary isolation
		SourceResolution::FrameCutJudge frameJudge;
		struct U7AheadEntry
		{
			enum class Verdict : uint8_t { None = 0, Pending = 1, Confirmed = 2, Cancelled = 3 };
			uint64_t seq = 0;
			Verdict verdict = Verdict::None;
			bool fromFrameJudge = false;   // true when judged by fallback frameJudge (flash-cancellable)
			bool fadeBoundaryCompleted = false;
		};
		std::deque<U7AheadEntry> u7AheadHistory;   // guarded by `frameJudgeMutex` (MED-3: consecutive U7 verdicts for LookAheadEvidence)
		mutable std::mutex frameJudgeMutex;
		struct U7CausalEntry
		{
			uint64_t seq = 0;
			bool cut = false;
			bool fadeBoundaryCompleted = false;
		};
		std::deque<U7CausalEntry> u7CausalHistory; // F40: worker-owned causal U7 history (seq <= j.sequence) for frame-bound tracker evidence
		void RecordCausalSharedScene(uint64_t seq, bool cut, bool fadeBoundaryCompleted);
		SourceResolution::FrameEvidence CausalSharedEvidence(uint64_t from, uint64_t to, uint64_t maxSeq) const;
		double blackLevelSeen = 64.0 / 1023.0;  // the source's black (Frame), for the look-ahead
		uint64_t lastDecisionSequence = 0;   // render thread: the previous AutoFactor call's render sequence in this era (SR-3 window start)
		bool aheadAwaitTarget = false;   // the event frame was black: analyse the next frame with picture
		unsigned long long autoNotBeforeCuts = 0;   // after a cancel: the cut at the event is not used

		// Kernel identification (worker side): accepted fits (seconds, candidate, shot).
		struct KernelVote { double seconds; int candidate; unsigned long long shot; };
		std::deque<KernelVote> kernelVotes;
		unsigned long long kernelFitCounter = 0;
		std::atomic<bool> kernelMatchWanted{ true };
		std::atomic<uint64_t> kernelFitsDone{ 0 };
		// Per-axis trackers and their coherence history (worker side).
		SourceResolution::Tracker trackerV{ AxisSettings() }, trackerH{ AxisSettings() };
		std::deque<std::pair<double, double>> coherenceV, coherenceH;
		static SourceResolution::Tracker::Settings AxisSettings()
		{
			// Stricter than the both-axes standard: twice the shots and the time.
			SourceResolution::Tracker::Settings s;
			s.minimumShots *= 2;
			s.minimumSeconds *= 2.0;
			return s;
		}
		// Per-axis auto (render thread).
		double axisApplied[2] = { 1.0, 1.0 }, axisPending[2] = { 1.0, 1.0 };
		unsigned long long axisPendingCuts = 0, axisPendingFrames = 0, axisDiscontinuities = 0;

		// Auto (render thread).
		std::atomic<bool> autoReset{ false };
		std::atomic<bool> pendingBoundReset{ false };   // frame-bound: a reset Frame() consumed, for AutoFactor to apply
		double autoApplied = 1.0, autoPending = 1.0;
		std::atomic<double> autoAppliedShared{ 1.0 };
		std::atomic<bool> textGuard{ true };
		std::atomic<bool> mixedGuard{ true };
		std::atomic<bool> codingFixes{ true };
		std::atomic<bool> latchFixes{ true };
		std::atomic<bool> cutFixes{ true };
		// Worker sets, render thread reads: sample the dense grid (a lower reading declared or
		// being gathered by any of the trackers).
		std::atomic<bool> denseGrid{ false };
		std::atomic<int> evidenceShots{ SourceResolution::Tracker::Settings{}.minimumShots };
		std::atomic<double> evidenceSeconds{ SourceResolution::Tracker::Settings{}.minimumSeconds };
		std::string selection = "native";
		unsigned long long autoPendingCuts = 0;
		unsigned long long autoPendingFrames = 0;   // engage also on a blank frame analysed after this
		bool disengagePending = false;   // confidence fell: native at the next cut or after the wait
		// Latch fixes: the switch triggers and the fade (render thread).
		int EngageTrigger(const Snapshot& s, unsigned long long pendingCuts, unsigned long long pendingFrames, double pendingSince,
			double now, uint64_t renderSequence, bool cutAllowed, std::string& why);   // 0 none, 1 at once, 2 crossfade
		void Transit(double factorX, double factorY, double now);
		double engageMaxWait = 20.0, crossfade = 1.5, releaseFade = 0.25;
		double autoPendingSince = 0.0, axisPendingSince = 0.0;
		unsigned long long cutsNotUsable = ~0ull;   // a cut whose moment is not known (a lost copy): not switched on
		double nextFadeSeconds = 0.0;
		// SID r2 N1 (render thread): chain latch releases by the no-cut ceiling (ChainEstimator::LatchCeilingReleases) already shown; a
		// pending one makes the native switch it causes a crossfade. GateClear: this call's fresh record reads native on both axes.
		uint64_t latchCeilingSeen = 0, latchCeilingCount = 0;
		bool latchCeilingPending = false, latchCeilingGateClear = false;
		// SID r2 N2: the cue is decided by the first fresh gate record AFTER it (a record other than the newest one seen when it appeared).
		uint64_t latchCeilingFloorFor = 0, latchCeilingFloorSeq = 0, gateLastSeq = 0;
		int64_t latchCeilingFloorTimeUs = 0, gateLastTimeUs = 0;
		bool latchCeilingFloorValid = false, gateLastValid = false;
		void DropLatchCeilingCue() {
			latchCeilingSeen = latchCeilingCount;
			latchCeilingPending = false;
			latchCeilingGateClear = false;
		}
		double fadeFromX = 1.0, fadeFromY = 1.0, lastFactorX = 1.0, lastFactorY = 1.0, fadeStart = 0.0, fadeDuration = 0.0;
		uint64_t lastEventSwitchSequence = 0; // F35: sequence of an unheld exact-event-frame zero-fade switch (0 = none)
		uint64_t clockSequence = 0, panSequence = 0;
		double clockSeconds = 0.0, secondsPerFrame = 0.0, panPixelsPerFrame = 0.0;
		double disengageSince = 0.0;
		unsigned long long disengageCuts = 0;
		unsigned long long disengageFrames = 0;
		std::atomic<VpSkeleton::SkeletonMemo*> bandMemo;
		GeneralRate::FallbackNotice cutJudgeRateFallback;
	};

	// The stats-line / status text.
	std::string Describe(const Snapshot& s, double autoRatio, bool autoSelected);

	// Render-thread scoped monitor binding for stages whose host interface does not carry Monitor*.
	inline Monitor*& RenderMonitorSlot()
	{
		static thread_local Monitor* current = nullptr;
		return current;
	}
	inline Monitor* CurrentRenderMonitor() { return RenderMonitorSlot(); }
	struct ScopedRenderMonitor
	{
		Monitor* prev = nullptr;
		explicit ScopedRenderMonitor(Monitor* m) : prev(RenderMonitorSlot()) { RenderMonitorSlot() = m; }
		~ScopedRenderMonitor() { RenderMonitorSlot() = prev; }
		ScopedRenderMonitor(const ScopedRenderMonitor&) = delete;
		ScopedRenderMonitor& operator=(const ScopedRenderMonitor&) = delete;
	};
}
