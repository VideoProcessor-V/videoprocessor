// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/core/EntranceStages.h>
#include <VP-V/core/SegmentRunner.h>
#include <VP-V/core/SlotRegistry.h>
#include <VP-V/modules/repair/deband/VpDebander.h>
#include <VP-V/modules/repair/texture_restore/DetailPulse.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>
#include <VP-V/modules/scaling/rebase/SourceRebase.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/renderer.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// S1, the ENTRANCE SEGMENT (central-migration-needs.md §6.1 S1; integration-batch-plan.md WP-8;
// M2 steps 10-13). The input side at source size, once per source frame:
//
//   re-base -> [repair A: placeholder until the net runner is wired] -> deband
//      -> texture restore (+ detail pulse) -> [4K route] -> [refine] -> [chroma]   ([..] = placeholder)
//
// One object owns what the renderer host used to carry for it (about 900 lines of
// LibplaceboVideoRenderer.cpp): the stage walk in the slot registry's order, the per-path rules
// (main, extra, crossfade's path being left, B as its own A), the per-source-frame cache, the B3
// ring of processed pictures (pipeline_entrance_once, ADR-0024), the counters and the "entrance
// once" fallback. VP-owned textures (each module's output planes) pass straight from stage to
// stage; the host sees ONE call per picture: Run(request, frame) (plus ProcessedA/ProcessedB for
// the motion consumers, which read the ring).
//
// COMMIT 1 (this file): a behaviour-free extraction. The stages, their order, slots, formats and
// every decision are the host's code moved verbatim; the output is byte-identical by
// construction. The modules and their per-frame parameters stay OWNED by the host for now
// (Bindings points at them), because the host's settings, status and source-resolution code
// read and write them in ~150 other places; moving that ownership is a separate change.
//
// Still in the host (hand-backs by design, S0/motion, WP-9): the motion estimate ahead
// (FieldAhead), the field B takes (FieldOf), the next frame's upload (NextUpload), and the
// motion consumers that interpolate/warp the processed A and B (EntranceOncePhasePicture,
// EntranceOnceExtra). They reach the segment through Host and ProcessedA/ProcessedB.
namespace VpRebase { struct Decision; }
namespace TdV2 { class TdHostConnection; }
namespace AdaptiveDownscale { struct Settings; }

namespace EntranceSegment
{
	// P-10 / W6-3d: zero-copy B-plane bridge into kP13SourceRing (0 extra VRAM) and P0 decision publication (out-of-line in EntranceSegment.cpp).
	void OfferBPlanes(const void* host, uint64_t seq, int64_t generation, const pl_frame& rawB);
	void PublishP0Decision(const void* host, const VpRebase::Decision& d, double fadeUsH = 0.0, double fadeUsV = 0.0, double periodUs = 0.0);
	void PublishSteadyP0Decision(const void* host, uint64_t seq, double factorX, double factorY, int kernel);
	void ClearP0Decision(const void* host);
	// B3's stateful-history chain (audit HIGH 1), pure so it is pinned on the CPU (EntranceSegmentTests).
	// Note: a stateful main run for an EARLIER source frame than one already run is a break (A after B was
	// processed as B's A: the hold chain and the history would restart). A forward skip is a capture gap.
	// Restart (fix-A): the host ended every stateful history ON PURPOSE at A = `sequence` (a re-base factor
	// change). The chain starts over, but with a FLOOR: the first run after it may be that frame's own A
	// again (the re-run at the new plane size) or later; a run for an OLDER frame is still a break.
	struct StatefulChain
	{
		uint64_t last = 0;    // the newest source frame a stateful main run advanced the history on
		uint64_t floor = 0;   // after a restart, before the next run: the restart frame (no older run allowed)
		unsigned long long breaks = 0, restarts = 0;

		// Returns true when the run is a break.
		bool Note(uint64_t sequence);
		// Returns true when a chain was ended (counted); false with no chain (nothing advanced yet).
		bool Restart(uint64_t sequence);
		// The newest frame of the chain (for the log): the last run, else the pending floor.
		uint64_t Newest() const { return last != 0 ? last : floor; }
	};

	// Which call site a picture comes from (each keeps its own module slots and rules).
	enum class Path { Main, Extra, CrossfadeFrom };

	// The per-picture state the stages share while one picture runs (the host's former EntranceRun).
	struct StageRun
	{
		Path path = Path::Main;
		double factorX = 1.0, factorY = 1.0;   // the re-base factors this picture takes
		uint64_t sequence = 0;                  // its source frame (detail/deband decision)
		uint64_t pictureSequence = 0;           // picture whose pixels are processed (frame B's seq on Path::Extra)
		// Main only: A's own planes (the debander's hold and the detail history advance once per
		// source frame on A, processed by the stages before them), this draw's situation, and
		// the picture the look-ahead reads.
		const pl_frame* source = nullptr;
		bool phasePicture = false;
		bool cadenceRepeat = false;
		uint64_t nextSequence = 0;
		const pl_frame* image = nullptr;
		bool aNeeded = false;      // A goes through the stages alongside (hold / history)
		bool aReady = true;
		pl_frame aFrame{};
		bool ready = true, debandRan = false, debandRanA = false, hasKernelOverride = false; int kernelOverride = -1;   // CrossfadeFrom ready; W23-C2-S4-H1 stage > 0 flags; W6-CARBON HIGH-01 kernel override
	};

	// B3: a processed picture as the ring's OWN copy.
	struct OwnedEntrance
	{
		pl_tex tex[4] = {};
		pl_frame frame{};
		bool identity = false;   // no stage changed the picture: the raw planes are the processed ones
		pl_rect2df rawCrop{};    // the raw frame's crop and luma size it was made from (audit MED 4)
		int rawW = 0, rawH = 0;
	};

	// Audit MED 3/4: a ring picture as drawn for THIS frame - the owned planes, but the caller's own
	// descriptor (crop, colour incl. per-frame HDR metadata); the crop mapped to the processed size
	// like the stages map it. An identity entry is the caller's raw frame itself.
	pl_frame OwnedFrame(const OwnedEntrance& e, const pl_frame& raw);

	// What the host hands back to the segment (implemented by a small adapter in the host).
	class Host
	{
	public:
		virtual ~Host() = default;
		virtual pl_gpu Gpu() const = 0;
		// The host's entrance dispatch (created on first use; the host also uses it elsewhere).
		virtual pl_dispatch Dispatch() = 0;
		virtual void EngageFallback(const std::string& id, const std::string& text) = 0;
		virtual void ReleaseFallback(const std::string& id) = 0;
		// S0 hand-backs (B3, stateful stages only): B's own vector field estimated ahead; false and
		// `why` when it is not there.
		virtual bool FieldAhead(uint64_t aSequence, uint64_t bSequence, std::string& why) = 0;
		// The live field when it is B's and current (both null otherwise).
		struct Field { pl_tex field = nullptr; pl_tex grainError = nullptr; };
		virtual Field FieldOf(uint64_t sequence) const = 0;
		// The next source frame's planes when the de-judder uploaded them (the detail look-ahead).
		struct NextUpload { uint64_t sequence = 0; pl_tex luma = nullptr, chroma = nullptr; bool rgbLuma = false; };
		virtual NextUpload Next() const = 0;
		virtual pl_tex RgbIngestLuma() const { return nullptr; }
		struct ScalingForensics
		{
			bool haveCodedRatio = false;
			float codedRatioX = 1.0f;
			float codedRatioY = 1.0f;
			float upstreamSharpenConf = 0.0f;
			bool haveQuantStep = false;
			float quantStepCodes10 = 0.0f;
		};
		virtual bool ReadScalingForensics(uint64_t seq, int delivW, int delivH, int cropW, int cropH, ScalingForensics& out) const
		{
			(void)seq; (void)delivW; (void)delivH; (void)cropW; (void)cropH; (void)out;
			return false;
		}
		// Group D integration with groups A and E (no-ops by default): every call that runs at least one
		// active entrance stage (entrance_gpu_drain's NoteEntranceRun), and a per-stage GPU span
		// (WP-5 timers T2; -1 = not timed).
		virtual void OnStagesRun() {}
		virtual int BeginStageSpan(const char* name) {
			(void)name;
			return -1;
		}
		virtual void EndStageSpan(int span) { (void)span; }
	};

	// Stage B Y#4: generic host adapter moved out of LibplaceboVideoRenderer::Impl (retires HA-P4g-S3).
	template <class Impl>
	struct HostAdapter final : Host
	{
		Impl& r;
		explicit HostAdapter(Impl& impl) : r(impl) {}
		pl_gpu Gpu() const override { return r.d3d11 ? r.d3d11->gpu : nullptr; }
		pl_dispatch Dispatch() override {
			r.EnsureRebaseDispatch();
			return r.rebaseDispatch;
		}
		void EngageFallback(const std::string& id, const std::string& text) override { r.EngageFallback(id.c_str(), text); }
		void ReleaseFallback(const std::string& id) override { r.ReleaseFallback(id.c_str()); }
		bool FieldAhead(uint64_t a, uint64_t b, std::string& why) override { return r.EntranceOnceFieldAhead(a, b, why); }
		Field FieldOf(uint64_t sequence) const override
		{
			Field f;
			const auto live = r.vectorEstimate.LiveFrom(sequence);
			f.field = live.field;
			f.grainError = live.grainError;
			return f;
		}
		NextUpload Next() const override
		{
			return { r.dejudderNextUploadedSequence, r.dejudderNextTextures[0], r.dejudderNextTextures[1], r.dejudderRgbLuma != nullptr };
		}
		pl_tex RgbIngestLuma() const override
		{
			return r.drawUploadedRgbRaw ? r.rgbIngestLuma : nullptr;
		}
		bool ReadScalingForensics(uint64_t seq, int delivW, int delivH, int cropW, int cropH, ScalingForensics& out) const override
		{
			const auto sf = r.vpv.sourceAnalysis.sourceMonitor.ReadScalingForensics(seq, delivW, delivH, cropW, cropH);
			out.haveCodedRatio = sf.haveCodedRatio;
			out.codedRatioX = sf.codedRatioX;
			out.codedRatioY = sf.codedRatioY;
			out.upstreamSharpenConf = sf.upstreamSharpenConf;
			out.haveQuantStep = sf.haveQuantStep;
			out.quantStepCodes10 = sf.quantStepCodes10;
			return true;
		}
		void OnStagesRun() override { r.entranceDrain.NoteEntranceRun(); }
		int BeginStageSpan(const char* name) override
		{
			stageMark = std::string("entrance stage ") + (name ? name : "?");
			return r.passTimerHook.Sampling() && r.d3d11 ? r.entranceSpans.Begin(r.d3d11->device, name) : -1;
		}
		void EndStageSpan(int span) override
		{
			r.entranceSpans.End(span);
			r.shaderCompile.Mark(r.cache, stageMark.c_str());   // L2 stage A mark: this stage's shader compiles
		}

	private:
		std::string stageMark;   // "entrance stage <slot name>" for the stage between Begin and End
	};

	// The host-owned modules and per-frame parameters the stages read (commit 1: not moved).
	struct Bindings
	{
		SourceRebase::Module* sourceRebase = nullptr;
		VpDebander::Module* debander = nullptr;
		DetailPulse::Module* detailPulse = nullptr;
		TextureRestore::Module* textureRestore = nullptr;
		const PipelineSlots::Registry* slots = nullptr;
		const bool* entranceOnceSetting = nullptr;    // pipeline_entrance_once
		const double* rebaseFactor = nullptr;
		const double* rebaseFactorX = nullptr;
		const double* rebaseFromFactor = nullptr;     // the crossfade's path being left
		const double* rebaseFromFactorX = nullptr;
		const double* debandThreshold = nullptr;      // 0 = VP deband off on this frame
		VpDebander::Params* vpDebandParams = nullptr;
		DetailPulse::Params* detailPulseParams = nullptr;
		TextureRestore::Params* textureRestoreParams = nullptr;
		const bool* detailPulseRuns = nullptr;
		const bool* textureRestoreRuns = nullptr;
		std::string* detailPulseInactive = nullptr;   // the status's "inactive (...)" reasons
		std::string* textureRestoreInactive = nullptr;
		uint64_t* detailPulseAheadSequence = nullptr;
		TdV2::TdHostConnection* tdHost = nullptr;
		// 2026-12-26 RELEASE: slot 70 (log-only undo + empty CR-2) & slot 120 (STEADY default ON / BasicChroma fallback).
		const std::string* chromaRepair = nullptr;
		const std::string* chromaUpscaleVp = nullptr;
		bool* bypassLibplaceboChromaShift = nullptr;
		const bool* hasExplicitChromaSiting = nullptr;
	};

	// The ONE call per picture.
	struct Request
	{
		Path path = Path::Main;
		uint64_t sequence = 0;          // the picture's source frame
		// Main:
		const pl_frame* source = nullptr;   // A's own planes
		const pl_frame* image = nullptr;    // the picture the look-ahead reads
		uint64_t nextSequence = 0;
		bool phasePicture = false;
		bool cadenceRepeat = false;
		// Main, B already processed as its own A (audit HIGH 1): the per-picture stages (the extra's
		// path), never advancing any stage's state.
		bool perPicture = false;
		// S5 (F96): CrossfadeFrom kernel override so turning rebase_kernel_match OFF crossfades
		// directly from the previous kernel at the active factor to polar (-1) without snapping to 1.0.
		bool hasKernelOverride = false;
		int kernelOverride = -1;
	};

	// The S1 stage list for the segment runner's order/contract checks, in the registry's CURRENT
	// order (validated by OrderValidator when it was set; nothing here hard-codes an order), with each
	// slot's contract from SlotContracts (source size, coded planes, BTB/WTW carried). Every entrance
	// slot is listed, placeholders included (repair A, 4K route, refine, chroma).
	std::vector<SegmentRunner::StageInfo> EntranceStageInfo(const PipelineSlots::Registry& registry);
	SegmentRunner::Flow EntranceEntry();
	pl_rect2df NormalisedActivePicture(int nativeWidth, int nativeHeight, bool hasPicture,
		int rasterW, int rasterH, int left, int top, int right, int bottom, const pl_rect2df& crop);
	constexpr const char* kS1FallbackId = "entrance segment S1";

	// The stage a slot runs inside S1 (None: a slot outside S1).
	enum class Stage : uint8_t { None, Rebase, RepairEncoding, RepairA, Deband, Detail, TemporalDetail, Route4k, Refine, Chroma };
	Stage StageFor(PipelineSlots::Id id);
	// Whether the stage has a component wired in commit 1 (repair A, 4K route, refine, chroma: not yet).
	bool Wired(Stage stage);
	// The stages the walk calls for this registry, in order: the registry's active entrance slots
	// (enabled, with a component, Original pathway and pipeline_slots_off applied) in its validated
	// order. A switched-off slot is absent: no pass, the picture passes unchanged (zero cost).
	std::vector<Stage> Plan(const PipelineSlots::Registry& registry);
	// A placeholder stage (repair A until the net runner is wired, 4K route, refine, chroma): reached
	// only if a component registered its slot without a stage; passes the picture through unchanged
	// (no pass, no texture) and reports that it did not apply.
	inline bool Placeholder(const pl_frame& in, pl_frame& out) {
		out = in;
		return false;
	}

	class Segment
	{
	public:
		Segment(Host& host, const Bindings& bindings);
		~Segment();

		// ---- the one call ----
		// Main: the cached entrance result for a picture drawn as itself, else the stages (A in the
		// ring when B3 is on). Extra: the per-picture stages of a de-judder extra. CrossfadeFrom:
		// the path being left at the factors faded from; false = its re-base failed (no fade).
		bool Run(const Request& request, pl_frame& frame);
		void PlanRoute4k(const std::string& mode, const std::string& sharp, const std::string& safe,
			double sharpAntiring, int fboFloat32, int deliveredW, int deliveredH, const pl_rect2df& targetCrop,
			int targetTexW, int targetTexH, bool temporal, const pl_rect2df& sourceCrop = {},
			const AdaptiveDownscale::Settings* adaptive = nullptr, float frameSeconds = 0.0f,
			double wBase = 1.0, const pl_frame* sourceFrame = nullptr, bool cflDownstream = false);
		void ResetRoute4k();
		// F-20: sync Route4k::Config::cflDownstream with live CustomHookChain submission state after Ensure().
		void SetRoute4kCflDownstream(bool cflDownstream);
		// 2026-12-26 RELEASE: slot 70 (log-only) & slot 120 STEADY / Lanczos 3 diagnostics & teardown.
		unsigned long long SteadyChromaCalls() const;
		unsigned long long ChromaRepairCalls() const;
		const std::string& LastChromaEnlarger() const;
		void ReleaseChromaGpu(pl_gpu gpu = nullptr);
		// F-09: forward trusted active-picture bounds (source luma pixels) into SourceRebase for bar clamping.
		void SetActivePicture(const pl_rect2df& lumaPx);
		double PostScalingFactorX() const;
		double PostScalingFactorY() const;
		// Texture-identity-free planned S1 stage epoch (deband, detail, TD v2, 4K route, active entrance slots)
		// so repeat-render reuse invalidates before TryDrawRepeat short-circuits EntranceSegment::Run.
		uint64_t PlannedStageEpoch(const pl_frame& source) const { return EpochFor(source, false); }

		// ---- B3 (the motion consumers, still in the host, read the ring) ----
		bool Once() const { return *b.entranceOnceSetting && !b.slots->OriginalPathway(); }
		// H-01 / B-04: eagerly register kP6EntranceAhead runner and sync ahead-demand activation for `host`.
		void BindHost(const void* host);
		unsigned long long P6WarmupBypasses() const { return entranceP6WarmupBypasses; }
		uint64_t RingGeneration() const { return entranceRingGen ? entranceRingGen->load(std::memory_order_acquire) : 0u; }
		const OwnedEntrance* ProcessedA(const pl_frame& rawA, uint64_t sequence, uint64_t nextSequence, const pl_frame* image);
		const OwnedEntrance* ProcessedB(const pl_frame& rawB, uint64_t nextSequence, uint64_t aSequence);
		void SetCurrentA(uint64_t sequence) { entranceOnceCurrentA = sequence; }
		uint64_t BAsAFor() const { return entranceOnceBAsAFor; }
		void OnceFallback(const std::string& why);
		void OnceWorking();
		bool OnceFallbackActiveFor(uint64_t sequence) const noexcept { return sequence != 0 && entranceOnceFallbackFor == sequence; }
		bool ForcedFallback();   // test only: VP_TEST_ENTRANCE_ONCE_FALLBACK_EVERY
		void OnceSwitchedOff();  // settings: B3 off (the note cleared; the textures go on the render thread)
		// The host restarted every stateful stage's history ON PURPOSE (a re-base factor change: the debander's
		// hold and the detail histories are plane-sized and were forgotten, EntrancePlanner.inl). The next stateful
		// run starts a new chain at the new plane size; it is not "out of sequence" against the forgotten chain.
		// Counted and logged once per restart (never silent).
		void StatefulHistoriesRestarted(uint64_t sourceSequence);

		// ---- lifetime ----
		void NoteSourceFrame(uint64_t sequence);
		void Invalidate();                 // settings applied (slots, order)
		void ReleaseDevice(pl_gpu gpu);    // the device goes: cache, ring, generation
		void LogCounters();

	private:
		using Role = EntranceStages::Role;
		void RunStages(StageRun& run, pl_frame& frame);
		void RunMain(StageRun& run, pl_frame& frame);
		bool StatelessNow() const;
		uint64_t EpochFor(const pl_frame& source, bool withGeneration = true) const;
		uint64_t RingKey(const pl_frame& raw) const;
		uint64_t RingKeyFor(const pl_frame& raw, double fx, double fy, int kernel = -2) const;
		bool CrossfadeRebaseActive() const { return (b.rebaseFromFactor && *b.rebaseFromFactor < 1.0) || (b.rebaseFromFactorX && *b.rebaseFromFactorX < 1.0); }
		void NoteStatefulRun(uint64_t sequence);
		bool CopyEntrance(const pl_frame& in, OwnedEntrance& out);
		bool StoreOwned(uint64_t sequence, uint64_t key, Role role, const pl_frame& raw, const pl_frame& result);
		void ReleaseRing(pl_gpu gpu);
		const OwnedEntrance* ComputeProcessedB(const pl_frame& rawB, uint64_t nextSequence, uint64_t aSequence,
			const VpRebase::Decision* p0Decision = nullptr, const std::function<void*(uint64_t)>* acquireP3 = nullptr);
		const OwnedEntrance* ProcessBAsA(const pl_frame& rawB, uint64_t bSequence, uint64_t key,
			double fx, double fy, bool hasKernelOverride = false, int kernelOverride = -1, const std::function<void*(uint64_t)>* acquireP3 = nullptr);
		void Rebase(StageRun& run, pl_frame& frame);
		void RepairEncodingChroma(StageRun& run, pl_frame& frame);
		void TemporalDetail(StageRun& run, pl_frame& frame);
		void Deband(StageRun& run, pl_frame& frame);
		void Detail(StageRun& run, pl_frame& frame);
		void Route4k(StageRun& run, pl_frame& frame); void ReleaseRoute4kGpu();
		void ChromaUpscale(StageRun& run, pl_frame& frame);
		void DetailLookAhead(const StageRun& run);

		// Bound host state (commit 1).
		double rebaseFactor() const {
			return b.rebaseFactor ? *b.rebaseFactor : 1.0;
		} double rebaseFactorX() const {
			return b.rebaseFactorX ? *b.rebaseFactorX : 1.0;
		} double debandThreshold() const {
			return b.debandThreshold ? *b.debandThreshold : 0.0;
		}
		bool detailPulseRuns() const {
			return b.detailPulseRuns && *b.detailPulseRuns;
		} bool textureRestoreRuns() const {
			return b.textureRestoreRuns && *b.textureRestoreRuns;
		} const PipelineSlots::Registry& slots() const {
			return *b.slots;
		}

		Host& host;
		Bindings b;
		struct Route4kState; std::unique_ptr<Route4kState> route4k;
		struct ChromaState; std::unique_ptr<ChromaState> chroma;

		EntranceStages::Cache<pl_frame> entranceCache;
		uint64_t entranceGeneration = 1;
		unsigned long long entranceRuns = 0, entranceReuses = 0;
		EntranceStages::Ring<OwnedEntrance, 3> entranceRing;
		pl_gpu entranceRingOwnerGpu = nullptr;
		unsigned long long entranceOnceA = 0, entranceOnceB = 0, entranceOnceReused = 0, entranceOncePictures = 0,
			entranceOnceFallbacks = 0, entranceOnceFallbackFrames = 0;
		std::string entranceOnceNote;   // the fallback shown under "Fallbacks engaged" (empty: none)
		size_t entranceRingBytesLogged = 0;
		unsigned long long entranceStageRuns = 0;     // every call (any path): the input side's cost unit
		unsigned long long entranceSourceFrames = 0;  // distinct source frames drawn
		unsigned long long entranceCostLoggedAt = 0;
		uint64_t entranceLastSourceSequence = 0;
		uint64_t entranceOnceCurrentA = 0;     // the source frame whose pictures are being made
		uint64_t entranceOnceFallbackFor = 0;  // the source frame that fell back (sticky until the next clean one)
		uint64_t entranceOnceBAsAFor = 0;      // A whose B was processed as B's A
		StatefulChain entranceStateful;   // breaks, deliberate restarts (StatefulHistoriesRestarted) and the floor
		unsigned entranceOnceForcedEvery = 0, entranceOnceForcedCount = 0;
		bool entranceOnceForcedRead = false;
		pl_rect2df rebaseActivePicturePx{};
		std::string rebaseFormatNoteLogged;
		std::string debandFailLogged, detailPulseFailLogged, textureRestoreFailLogged;   // each reason logged once
		const void* p6RunnerHost = nullptr;
		const pl_frame* p6ActiveRawB = nullptr;
		uint64_t p6ActiveASeq = 0;
		std::shared_ptr<std::atomic<uint64_t>> entranceRingGen;
		unsigned long long entranceP6WarmupBypasses = 0;
	};
}
