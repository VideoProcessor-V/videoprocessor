// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/core/FallbackStatus.h>
#include <VP-V/core/lib/GeneralRateAssumed.h>
#include <VP-V/modules/motion/estimation/VectorDemand.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

// Opaque forward declaration: the Bill header pulls in Windows.h without NOMINMAX (breaks std::min/max in includers).
enum class VideoFrameEncoding;

// The "Fallbacks engaged" entries of the renderer's automatic downgrades, built in ONE place
// (module findings 2026-10-24, the silent-fallbacks batch; ADR-0001 no silent fallbacks).
//
// Why: the review of the blocked modules found the sigma-delta drop, BTB/WTW clipping, the
// debander failing, the optical-flow engine failing, open-loop presentation, a failed refresh
// switch and more reaching only the log. The rule "host = call sites only" keeps the renderer to
// one line per site: it passes the facts it already has to a builder here and hands the result
// to Sync(), which engages or releases the entry. The wording, the stable ids and the decision
// of WHEN an entry is engaged live here and are CPU-tested (src/VP-V/tests/FallbackCatalogTests.cpp).
//
// Each builder returns a Decision for exactly one id: engaged with a reason, or released. Ids are
// stable short names (the GUI's one-time notice keys on them); reasons say what runs instead.
// Pure C++14 (bodies in core/FallbackCatalog.cpp; no Windows, no clock): shared by the renderer DLL, the EXE and tests.
namespace FallbackCatalog
{
	struct Decision
	{
		std::string id;
		bool engaged = false;
		std::string reason;
	};

	inline Decision Released(const char* id) {
		Decision d;
		d.id = id;
		return d;
	}
	inline Decision Engaged(const char* id, const std::string& reason)
	{
		Decision d;
		d.id = id;
		d.engaged = true;
		d.reason = reason;
		return d;
	}

	// Applies a decision; true when the heading changed (the caller logs the new heading once).
	inline bool Sync(FallbackStatus::Registry& registry, const Decision& decision)
	{
		return decision.engaged ? registry.Engage(decision.id, decision.reason) : registry.Release(decision.id);
	}

	// ---- input.source_resolution: a held re-base (SID r2) ----------------------------------------
	Decision SourceResolutionHeld(const std::string& note);
	// IN-S17: the source-resolution monitor's GPU step failed (its Snapshot::error; empty = no failure).
	Decision SourceResolutionGpu(const std::string& error);

	// ---- input.source_analysis: source_geometry_detect named unknown entries (SID r2) -----------
	Decision GeometryDetectUnknown(const std::string& unknownIds);

	// ---- control.config: a saved choice that was removed runs as its default (D11, RetiredChoiceNotice.h) -----------
	// `sessionText` = RetiredChoice::SessionText(): empty releases the entry.
	Decision RetiredSettingValues(const std::string& sessionText);

	// ---- control.config: a saved value the parser does not recognise keeps the base setting (SR-13, InvalidChoiceNotice.h) -----------
	// `sessionText` = InvalidChoice::SessionText(): empty releases the entry.
	Decision InvalidSettingValues(const std::string& sessionText);

	// ---- input.scene_cut_u7_unknown: U7 cannot answer the scene seam for over 1 s of source time (P6-CUTLAW) ----
	// On the VP-V pathway Bill's NLS / crop / subtitle resets follow U7; with no answer they see no cuts. `why` is U7's own reason.
	Decision SceneCutU7Unknown(bool persistent, const std::string& why);

	// ---- output.dither: dither need (dither_need = auto) ----------------------------------------
	Decision DitherNeed(bool requested, const std::string& missing);
	Decision DitherNeedInactive(bool requested, const std::string& reason);

	// ---- output.dither --------------------------------------------------------------------------
	enum class DitherDrop
	{
		None,                // the sigma-delta runs
		UnsupportedDomain,   // the target is not an 8- or 10-bit code domain (hook removed)
		ShaderNotLoaded,     // the shader file did not load or parse
		DisabledByLibplacebo // libplacebo disabled the hook at runtime
	};
	Decision Dither(bool requested, DitherDrop drop, const std::string& detail = std::string());

	// ---- output.encoding_repair (SCO-O-1): libplacebo disabled the output-encoding repair hook ----------------
	Decision OutputEncodingRepairDisabled(bool disabled);

	// ---- output.dither: where the sigma-delta's block vectors come from (W2-C8) -----------------------
	Decision DitherVectorsMatcherField(bool recent);
	Decision DitherVectorsOnDemand(bool recent);
	Decision DitherVectorsOwnSearch(bool recent, const std::string& why);
	Decision DitherVectorsUnvalidated(bool recent);
	Decision DitherMotionCompensationOff(bool recent, const std::string& why);

	// ---- colour.extended_range (ADR-0002) -------------------------------------------------------
	enum class BtbWtwClip
	{
		None,           // BTB and WTW both carried
		HookFailed,     // libplacebo disabled the carry hook (latched for the session)
		FrameMixing,    // a late restore cannot follow libplacebo's frame mix (ForTemporal)
		MixClipsBtb,    // libplacebo smooth motion: mixed refreshes clip BTB (WTW kept)
		Refused         // the carry is refused for this source/target (detail = ExtendedRange::Describe text)
	};
	Decision BtbWtw(bool preserveRequested, BtbWtwClip clip, const std::string& detail = std::string());

	// ---- scaling.rebase -------------------------------------------------------------------------
	struct RebaseFactors { double x = 1.0; double y = 1.0; };
	RebaseFactors EffectiveRebaseFactors(bool rebaseRuns, double factorX, double factorY);
	Decision RebasePaused(bool paused, double pauseSeconds, const std::string& error);
	// CB-B-8: a wanted re-base forced to factor 1 while smooth motion or deinterlacing runs (cause names which); behaviour unchanged.
	Decision RebaseForcedToOne(bool rebaseWanted, bool forced, const std::string& cause);
	Decision RebaseExtraNative(const std::string& error);
	Decision DetailPulseFailed(bool failed, const std::string& error);
	Decision TextureRestoreFailed(bool failed, const std::string& error);
	Decision SceneJudgeUnavailable(const char* module, bool unavailable, const std::string& why);
	Decision CustomHooksNotLoaded(const std::vector<std::string>& names);

	// ---- repair.deband --------------------------------------------------------------------------
	struct DebandPlan
	{
		bool libplaceboYields = false;   // keep libplacebo's deband off for this frame (as configured)
		Decision fallback;
	};
	DebandPlan PlanDeband(bool vpRequested, bool slotRuns, bool vpFailed, bool dvTunnelPicture,
		const std::string& error = std::string());
	Decision VpDeband(bool vpActive, bool libplaceboYieldsToVp, bool slotRuns, bool vpFailed,
		bool dvTunnelPicture, const std::string& error = std::string(), bool hdrSource = false);
	// F54 / S5: status text for HDR deband gating on the VP-V pathway (a rule, not a permanent fallback failure).
	std::string HdrDebandStatusText(bool hdrSource, bool billDebandExplicit, bool vpDebandRequested);

	// ---- motion.estimation ----------------------------------------------------------------------
	enum class NoPairCause : unsigned char
	{
		None,
		Deliberate,            // motion_ahead_frames is 0 or the low-latency path runs without look-ahead
		ProducerNotRunning,    // wanted but not started / stopped: `error` carries the producer's real reason
		SizeMismatch,          // a pair was computed but not at the matcher's search size
		Missing,               // the producer runs but had no pair for these frames (short queue, a gap, a resync)
		// W2-C5b: the on-demand request (VectorEngine::RequestPair / AwaitPair; OnDemandEstimate.h) did not deliver a pair in time.
		OnDemandLate,          // asked, but not answered within the frame budget (or the asker gave up): the matcher ran instead
		OnDemandUnavailable,   // asked, but the producer was not running / stopping / restarting, or the request was refused or failed
		OnDemandNoBudget,      // not asked: no time left in this frame for an engine run
		OnDemandUncached,      // not asked: a frame's luma analysis was not cached at the dequeue (the hook never decodes; low latency)
	};
	const char* NoPairNote(NoPairCause cause);
	Decision Motion(bool opticalFlowRequested, bool engineFailed, bool aheadProducerStopped,
		const std::string& error = std::string(), NoPairCause noPair = NoPairCause::None);
	// OD-2 2026-12-05: an explicit Bill chroma_upscaler / dithering replaced by VP-V on the VP-V pathway.
	std::string BillChoiceReplacedText(const std::string& billValue, const std::string& vpvValue);
	Decision BillChoicesReplaced(const std::string& replacements);
	// P-NVOF-SPLIT (owner decision 2026-12-05): `inForce` is the SHARED stream's hints state (everyday setting; never changed by the camera
	// fit); `cameraActive` = the camera fit consumes pairs, which then run in their OWN session (hinted only when `cameraOn`, the
	// diagnostic setting); `cameraUnavailable` = that session could not open (the NvofCameraSession entry names why).
	// cameraMsPerPair: the camera stream's mean ms per pair (Stats::cameraPairMsSum / cameraPairs); <= 0 = no number (no camera pair yet).
		std::string NvofTemporalHintsText(bool cameraActive, bool inForce, bool cameraOn, bool otherOn, bool cameraUnavailable = false,
			double cameraMsPerPair = 0.0);
	Decision NvofTemporalHints(bool cameraActive, bool inForce, bool cameraOn, bool otherOn, bool cameraUnavailable = false,
			double cameraMsPerPair = 0.0);
	// P-NVOF-SPLIT: the camera fit's own optical-flow session. Absent while the camera fit is not wanted or the session is open (or still
	// opening); engaged with the error when it could not open / died (the camera fit is gated, the shared stream is untouched).
	Decision NvofCameraSession(bool wanted, bool open, const std::string& error);
	Decision MotionEnginePressure(bool pressured);
	Decision MotionEngine(const VectorDemand::MotionEngineStatus& st);

	// W2-C1: the entry synced every frame, rebuilt only when what it says changes (state, reasons, leading reason, affected).
	struct MotionEngineEntry
	{
		const Decision& For(const VectorDemand::MotionEngineStatus& st);
		Decision decision;
		VectorDemand::MotionEngineState state = VectorDemand::MotionEngineState::Off;
		VectorDemand::MotionEngineReason reason = VectorDemand::MotionEngineReason::None;
		unsigned reasons = 0, affected = 0;
		bool valid = false;
	};

	struct SnapshotLeaseNotes
	{
		unsigned long long seenReads = 0;
		unsigned long long lastLostMs = 0;
		Decision Note(unsigned long long nowMs, unsigned long long reads, unsigned long long holdMs = 5000);
	};

	Decision NvofSessions(int mostOnOneGpu, unsigned long long violations);
	Decision MotionLookaheadCapped(bool capped, int cap, int asked = 0);
	Decision VectorProducer(bool wanted, bool recovering, unsigned stops, const std::string& error = std::string());
	Decision VectorProducerBehind(bool wanted, bool behind, double serviceMs, double periodMs, unsigned long long lateSkips = 0); Decision MotionAheadP1Deferral(bool bypassed, uint64_t seq = 0, unsigned long long passes = 0);

	// ---- look-ahead workers (bug hunt 31 H3) ----------------------------------------------------
	struct LookAheadFailures
	{
		const char* id = "look-ahead";
		const char* without = "frames skipped";
		unsigned long long failures = 0;
		unsigned goodSince = 0;
		bool engaged = false;
		std::string what;
		// Heading wording; the defaults are the look-ahead workers'. showCount appends the failure count N.
		const char* cause = "worker exception";
		const char* retry = "retrying each batch";
		bool showCount = false;
		LookAheadFailures(const char* idIn, const char* withoutIn) : id(idIn), without(withoutIn) {}
		Decision Note(bool failed, const std::string& whatIn = std::string(), unsigned releaseAfterGood = 8);
	};
	LookAheadFailures MotionAheadWorker();
	LookAheadFailures SourceResolutionWorker();
	LookAheadFailures PreEstimateHookFailures();
	// CB-A-4: failed GPU unpacks of the de-judder's pair frames (the shown frame is unaffected); heading carries the count.
	LookAheadFailures DejudderPairUnpackFailures();

	// ---- control.diagnostics: diagnostic overrides (bug hunt 39 #6) -----------------------------
	Decision DiagnosticOverrides(const std::vector<std::string>& names);

	// ---- motion.consumers -----------------------------------------------------------------------
	bool IsMotionConsumerGpuFailure(const char* failure);
	struct MotionConsumerFailures
	{
		unsigned long long count = 0;
		unsigned long long lastFailureMs = 0;
		std::string what;
		Decision Note(unsigned long long nowMs, const char* failure, unsigned long long holdMs = 5000);
		Decision Current(unsigned long long nowMs, unsigned long long holdMs = 5000) const;
	};

	// ---- output.presentation --------------------------------------------------------------------
	Decision Presentation(bool openLoop, bool dejudderHeldNoDisplayRate, const std::string& detail = std::string());
	Decision RefreshRate(bool switchWanted, double inputHz, double keptHz, const std::string& why);

	// ---- the handed-off log-only sites (module findings 2026-10-24, part 1 item 2) ---------------
	Decision CalibrationLutDropped(bool dropped, const std::string& error);
	Decision CalibrationPatchFullField(bool fullField, const std::string& why);
	Decision OcclusionMaskDisabled(bool disabled);
	Decision HiccupRepairUnavailable(bool unavailable, const std::string& reason = std::string());
	// S6: holds the hiccup-repair-unavailable notice for a bounded visible window (5000 ms, matching
	// SnapshotLeaseNotes / MotionConsumerFailures hold contract) instead of clearing on the next frame.
	struct HiccupRepairNotice
	{
		static constexpr unsigned long long kHoldMs = 5000;
		bool hasLastTrigger = false;
		unsigned long long lastTriggerMs = 0;
		Decision Note(unsigned long long nowMs, bool unavailableNow, unsigned long long holdMs = kHoldMs);
		void Reset() noexcept { hasLastTrigger = false; lastTriggerMs = 0; }
	};
	Decision DejudderUnavailable(bool unavailable, const std::string& reason = std::string());
	Decision OutputRangeComposed(bool composed, const std::string& reason);
	Decision OutputRequestRejected(bool rejected, const std::string& requested, const std::string& reason);
	Decision GeometrySafeFit(bool safeFit);
	enum class SubtitleLoss { None, CueDropped, JobsDropped, WorkerError };
	Decision SubtitleDetection(SubtitleLoss loss);
	Decision SdrToneShape(bool requested, bool applied, const std::string& why);
	Decision CalibrationLutDisplayMapping(bool vpStageForMapping);
	Decision DvDisplayMappingContainer(bool unsupported, const std::string& container);
	Decision AppearanceShader(bool missing, const std::string& path = "shaders\\vp_cam16_appearance.glsl");
	Decision RoomLightSensor(bool held, bool decaying, bool missing);
	Decision AppearanceL11Reference(bool ignored);
	Decision GammaBoostReplaced(bool replaced);
	Decision SaturationReplaced(bool replaced, int configured);
	Decision AppearanceCalibrationLut(bool conflict);
	Decision AppearanceOutputTransfer(bool unsupported);
	Decision AppearanceLut(bool fallback, const std::string& reason = std::string());
	// CB-A-6: "output scaling" is split so a second kind of downgrade is not hidden behind the first one's once-per-id notice.
	// Entries of one frame are exclusive (the stage returns one decision); the host releases the other two when it engages one.
	// (C++14-compatible: this header is also compiled by VideoProcessor-Lib.)
	constexpr int kOutputScalingIdCount = 3;
	inline const char* OutputScalingId(int index)
	{
		static const char* const kIds[kOutputScalingIdCount] = { "output scaling", "output scaling: GPU failure", "output scaling: missing input" };
		return kIds[index];
	}
	Decision OutputScaling(bool adaptiveRequested, unsigned long long newFailures, bool ssimShaderMissing);
	Decision OutputScalingUpscale(bool requested, bool failureHeld, const std::string& scalerError, bool motionFloor,
		const std::string& motionCause);
	Decision NativeReadback(unsigned liveWithoutFence, unsigned long long copiesIssuedLate, unsigned long long signalsRefused = 0,
		unsigned long long framesNotEnded = 0);
	Decision EarlyUpload(bool requested, bool open, const std::string& error);
	// IN-C3: every frame that found no free early-upload slot (cumulative since the early upload opened).
	Decision EarlyUploadPoolFull(unsigned long long framesWithoutSlot);
	// IN-A-09: engaged while the early-upload pool has counted reader-detach timeouts (the reader's GPU work had not
	// completed within the bounded wait, so its slots stay held until its fence completes).
	Decision EarlyUploadReaderDetach(unsigned long long timeouts);

	struct EarlyUploadRenderUploads
	{
		static constexpr unsigned long long kDefaultWindowMs = 2000;
		static constexpr double kShare = 0.05;
		static constexpr unsigned long long kMinFrames = 2;
		unsigned long long windowStartMs = 0, lastNoteMs = 0;
		unsigned long long frames = 0, late = 0, noSlot = 0, waited = 0;   // the current window
		bool started = false;
		Decision last = Released("early upload frames");
		Decision Note(unsigned long long nowMs, bool isLate, bool isNoSlot, bool isWaited, unsigned long long windowMs = kDefaultWindowMs);
		Decision Current(unsigned long long nowMs, unsigned long long windowMs = kDefaultWindowMs);
	};

	// ---- motion.estimation: Vector engine on demand ---------------------------------------------
	Decision VectorEngine(const VectorDemand::Decision& demand);
	Decision VectorEngineProducer(bool sizeSkipSustained);
	Decision VectorEngineGlobal(bool sustainedMiss);

	// ---- core: the shared seal (FrameSeal / AnalysisLane external-seal mode) ----------------------
	Decision ResyncSeal(unsigned long long frameMisses, unsigned lateProviders, unsigned rejectedReaders = 0);

	// ---- input.signal: resync storm hold (G8 / D4) ----------------------------------------------
	Decision ResyncStorm(bool held, int fullCount);

	// ---- skeleton analysis lane -----------------------------------------------------------------
	std::string JoinNames(const std::vector<std::string>& names);
	Decision AnalysisLane(const std::vector<std::string>& dropped, const std::vector<std::string>& forcedLive,
		bool pinnedAtMinimum, bool t0InRender);
	Decision AnalysisLaneDeterminism(unsigned long long missedBounds);
	Decision SourceStatsWalk(bool laneRequested, bool laneUnavailable);

	// ---- skeleton activation (modules/control/skeleton, modules/motion/estimation/global_model/link) ----
	Decision SkeletonLane(const std::string& waiting);
	Decision SkeletonGpuDevice(bool missing);
	Decision SkeletonGpuShadow(bool shadow);
	Decision SkeletonGpuLive(bool waiting);
	Decision SkeletonGpuGapAhead(bool ahead);
	Decision SkeletonGpuGapOff(bool off);
	Decision SkeletonGpuShed(const std::string& products);
	Decision SkeletonOverload(bool engaged, const std::string& line);
	Decision SkeletonGpuMemory(const std::string& why);
	Decision SkeletonGpuFailed(uint64_t failures, const std::string& lastError);
	Decision SkeletonGpuLightPending(uint64_t count);
	Decision SkeletonGpuChroma(bool declined);
	Decision SkeletonTapSource(const std::string& note);
	Decision SkeletonHistoryCapped(const std::string& note);
	Decision SkeletonQueueNotWired(const std::string& unwired);
	Decision SkeletonQueueStarve(unsigned lead, unsigned peak, const std::string& reduced, uint64_t events);
	Decision SkeletonLaneLeadCapped(const std::string& note);
	// FP3-FBCOV: the P15 frame-role producer reduced its look-ahead (short queue, stream end, graph lead above the detector maximum).
	Decision FramePatternLeadReduced(uint64_t reducedRecords, int leadUsed, int leadWanted);
	Decision SkeletonRegulatorInput(bool derived, uint64_t noted = 0, double lastNotedMs = 0.0);
	Decision SkeletonVramUsers(const std::string& names);
	Decision SkeletonEngineFeed(bool noEngine);
	Decision SkeletonSceneVeto(const std::string& why);
	Decision SkeletonSceneNoGrid(uint64_t verdicts);
	Decision SkeletonVramKnown(const std::string& names);
	Decision SkeletonLeadChain(const std::string& note);
	Decision AnalysisSealLagZero(const std::vector<std::string>& products);
	Decision SkeletonKeys(const std::string& problems);
	Decision CameraLinkReport(const std::string& problem);

	// ---- product graph (core/ProductCatalog.h) ----------------------------------------------------
	struct ProductEntry
	{
		const char* id;
		const char* text;
	};
	const ProductEntry* ProductEntries(size_t* count);
	const ProductEntry* FindProductEntry(const char* id);

	// ---- input.capture: the capture extension's renderer binding (M2 P10) ------------------------
	Decision CaptureUnbound(bool unbound);

	// ---- general: unmeasured-rate fallbacks in force (P6-RATE, CB-A-3) --------------------------------
	// Engaged while any site assumes a rate (GeneralRate::AssumedRatesSnapshot of this module image);
	// the reason lists "assuming <hz> Hz for <site>" per site, sorted by site.
	Decision RateAssumed(const std::vector<GeneralRate::AssumedRate>& assumed);
	// ---- repair.temporal_detail: temporal_detail is on (or shadow) but the TD v2 engine is not wired (SW-REPAIR TD-12b) ---
	// Engaged iff the setting is not off; released otherwise.
	Decision TemporalDetailNotWired(bool settingOn);
	std::string GrainSepRepeatStatus(bool keyOff, int offered, int blockTestRuns, int droppedByBlockTest);
	std::string GrainSepRepeatDiagLine(bool keyOff, int offered, int droppedByFacts, int droppedByBlockTest, int blockTestRuns);
	Decision ProductFallback(const char* id, const std::string& why);
	Decision LedShadowCapNoRoomLight(bool noReading);   // led_protect on but room_light has no usable record
	Decision PairGlobalUnavailable(bool unavailable, const std::string& detail = std::string());
	Decision MotionFieldAhead(bool degraded, const std::string& reason = std::string());
	// repair.deband (CF-D A): the debander has no private grain split / tensor; a plane without the shared grain products ((P10 | P10c |
	// kBandMemo) AND P11) is returned unchanged. Engaged while `reason` is non-empty (the reason names the plane and the products), released
	// when the next Apply served every plane.
	Decision DebandGrainProductsMissing(const std::string& reason);
	Decision DvPostDecodeDeband(bool engaged, const std::string& reason = std::string());
	// Source-resolution crossfade: VP's signal-domain mix failed (libplacebo's frame mixer clips BTB/WTW) or both failed.
	Decision CrossfadeMix(bool vpMixFailed, bool frameMixerFailed, unsigned long long failures);

	// ---- input.hdr_veto_unsupported: the SDR picture veto cannot act (HI-1) ----------------------
	// `encoding` is the capture format the picture statistics are unavailable for; empty = it can act.
	Decision HdrVetoUnsupported(bool unsupported, const std::string& encoding);

	// ---- input.hdr_veto_cut_law: the armed veto used its local shot-cut law, not the shared verdict (HI-3) ----
	// `engaged` = the fallback was used in the current armed episode; `count` / `why` as the capture gate counted them.
	Decision HdrVetoCutLaw(bool engaged, unsigned long long count, const std::string& why);

	// ---- input.hdr_veto_diffuse: highlights present, but the diffuse white keeps the SDR veto disarmed (HI-4) ----
	// `blocked` = the current picture passed the highlight test and failed the diffuse-white cut; codes as measured / needed.
	Decision HdrVetoDiffuse(bool blocked, unsigned diffuseWhiteCode, unsigned cutCode);

	// ---- input.capture: source_range full / limited not applied to an RGB format converted on the CPU ------------------
	// setting: the source_range value; nativeRgbIngestOn: native_rgb_ingest is on; gpuFailed: the GPU unpack failed this session.
	Decision SourceRangeOverride(bool notApplied, const std::string& setting, VideoFrameEncoding encoding,
		bool nativeRgbIngestOn = true, bool gpuFailed = false);

	// Every static and dynamic catalog id (excluding product.* entries, which are listed by ProductEntries).
	std::vector<std::string> AllIds();
}
