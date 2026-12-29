// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Private internal header shared strictly across SkeletonModule*.cpp TUs (Wave C.4).
// Strictly forbids namespace {}, static, thread_local, and inline mutable statics.
#pragma once

#include "SkeletonModule.h"

#include <DebugLog.h>

#include <VP-V/core/AdmissionTable.h>
#include <VP-V/core/AnalysisLaneInternal.h>
#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/GpuAllocator.h>
#include <VP-V/core/OverloadOrder.h>
#include <VP-V/core/PassTimerInbox.h>
#include <VP-V/core/PostPresentSpare.h>
#include <VP-V/core/QueueFrames.h>
#include <VP-V/core/ReserveRows.h>
#include <VP-V/core/SkeletonAcquireLane.h>
#include <VP-V/core/hub/CurrentFrame.h>
#include <VP-V/core/MemoGpuGrant.h>
#include <VP-V/modules/control/skeleton/SlotBudgetFeedHost.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/core/WarmupWorkerReaper.h>
#include <VP-V/modules/motion/estimation/MotionValidity.h>
#include <VP-V/modules/motion/estimation/VectorEngineInterface.h>
#include <VP-V/modules/motion/estimation/global_model/CameraProducts.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/input/capture/CaptureHost.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/lane/shared/TapSource.h>
#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/core/FrameAnalysisStore.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/control/skeleton/SceneRecordReader.h>
#include <VP-V/modules/input/source_analysis/VpFrameAnalysis.h>
#include <VP-V/modules/control/skeleton/gpu/OwnerGpuDevice.h>
#include <VP-V/modules/input/source_analysis/FrameQuiet.h>
#include <VP-V/modules/input/source_analysis/focus_map/FocusMapFill.h>
#include <VP-V/modules/input/source_analysis/face/FaceMaskFill.h>
#include <VP-V/modules/control/skeleton/gpu/SkeletonGpuDispatcher.h>
#include <VP-V/modules/input/source_analysis/lane/LaneCpuProducts.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuGrainKernel.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuJobs.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuLightKernel.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuRegionKernel.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidence.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternProducer.h>

#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

namespace Vpv
{
	namespace Skeleton
	{
		using VpSkeleton::AnalysisLane;
		using VpSkeleton::CardProfile;
		using VpSkeleton::ConsumerDecl;
		using VpSkeleton::Dims;
		using VpSkeleton::GraphSettings;
		using VpSkeleton::LaneSettings;
		using VpSkeleton::SourceFrameView;
		using VpSkeleton::TierInput;
		using VpSkeleton::kLeadPeakHoldSeconds;


		// Shared constants (kReconfigureMinFrames defined in SkeletonModule.cpp).
		constexpr size_t kPendingViews = 8;
		constexpr size_t kDropQueue = 128;
		constexpr uint64_t kMaxDropsPerEvent = 16;
		constexpr uint64_t kEarlyRefreshFrames = 8;
		constexpr uint64_t kRefreshEvery = 16;
		extern const uint64_t kReconfigureMinFrames;
		extern const uint64_t kVramReplanMinGapFrames;
		using VpSkeleton::SceneRecordReader::kScenePrimeFrames;
		constexpr size_t kFactsRing = 64;
		constexpr size_t kFeedPendingRing = 1u + static_cast<size_t>(VpMotion::LaneAhead::kAheadCeilingLead);
		// Power-of-two ring >= kScenePrimeFrames (8) + kFeedPendingRing (7) = 15, matching HostState::kSceneVerdicts (16),
		// so ahead prime + DriftDrop replay never aliases or evicts live render entries.
		constexpr size_t kSceneRunRing = 16;
		constexpr unsigned kFeedRetries = 8;
		constexpr size_t kMaxExternalErasures = 64;
		constexpr double kGpuPredictSafety = 2.0;
		constexpr uint32_t kNoLaneReplanFrames = 240;

		// What the GPU products of a lane are wired to (70b G5). `dispatcher` null = none (Off / Shadow / no pl_gpu).
		struct GpuWiring
		{
			SkeletonGpuDispatcher* dispatcher = nullptr;
			bool gapAhead = false;       // skeleton_gpu_gap = after_render: the three GPU lane jobs are registered
			bool compactGrain = false;   // P10 declared (and made) Compact
			bool p13Tap = false;         // P2-08: lane_tap_source = auto (P13 GPU tap lookup active)
			bool Same(const GpuWiring& o) const
			{
				return dispatcher == o.dispatcher && gapAhead == o.gapAhead
					&& compactGrain == o.compactGrain && p13Tap == o.p13Tap;
			}
		};

		// Everything that depends on the source dimensions: the producers (P4 is built for a size), the
		// lane and its worker threads. Replaced as a whole when the source size or the GPU wiring changes.
		struct Bundle
		{
			struct AheadKey
			{
				VpSkeleton::ProductId id = 0;
				uint16_t depth = 0;
				uint16_t asked = 0;
				const char* by = nullptr;
				bool operator==(const AheadKey& o) const { return id == o.id && depth == o.depth && asked == o.asked && by == o.by; }
			};
			Bundle(Dims d, uint64_t seq, const std::function<uint64_t()>& clock, const GpuWiring& gpuWiring,
				std::shared_ptr<VpSkeleton::SkeletonMemo> hostMemo, VpSkeleton::LaneLeaseOf leaseOf,
				const std::shared_ptr<const SkeletonModule::QualityPatternProducerFactory>& qualityFactory = nullptr,
				const std::atomic<bool>* entranceDriven = nullptr, const void* hostPtr = nullptr,
				VpSkeleton::AnalysisLane::LiveFill externalLiveFill = nullptr,
				Vpv::TapSource::Counters* tapCounters = nullptr);
			~Bundle();
			bool BindConsumers(const std::vector<VpSkeleton::ConsumerDecl>& consumers);
			static VpSkeleton::Registry MakeRegistry(const GpuWiring& w, double periodMs, unsigned queueFrames, Dims dims);
			void AddGpuJob(VpSkeleton::ProductId id, std::unique_ptr<VpLaneProducts::GpuComputeLaneJob>& slot);

			Dims dims;
			uint64_t createdSeq;
			// Monotonic ABA-safe token for Team 4 delta baselines (defined in SkeletonModule.cpp to honor header hygiene).
			static uint64_t NextBundleEpoch() noexcept;
			const uint64_t epoch = NextBundleEpoch();
			GpuWiring wiring;
			VpSkeleton::Registry registry;   // what the lane (and the dispatcher's Configure) are built on
			// Declared before the lane: they outlive its state (the runner points at them).
			std::atomic<uint64_t> lightPendingAsNone{ 0 };   // P12 gate: a Pending previous frame read as not made (until G6)
			// L-FOCUS: the kFocusMap owner fill's counters (shared with the fill) and its registration result (written once in the
			// constructor body, read by the status): FocusMap::StatusDecision.
			std::shared_ptr<FocusMap::FillConfig::Stats> focusStats = std::make_shared<FocusMap::FillConfig::Stats>();
			bool focusRegistered = false;
			std::string focusRegistrationWhy;
			std::unique_ptr<VpSkeleton::ILaneProducer> p1;
			VpLaneProducts::SourceStatsProducer p4;
			// FP3: the P15 / P15c lane producers of this lane (null = none from the factory). Declared before the lane: they outlive it.
			std::unique_ptr<VpSkeleton::ILaneProducer> qualityP15, qualityP15c;
			std::unique_ptr<VpLaneProducts::GpuComputeLaneJob> job10, job11, job12;   // null unless the GPU gap is on
			std::shared_ptr<VpSkeleton::SkeletonMemo> memo;   // B1 / L-CORE: the renderer's memo, declared before the lane (bound to it)
			const void* host = nullptr;                       // H1 (G1): renderer host pointer for lock-free SourcePlanes::Find CodeUnit check
			AnalysisLane lane;
			VpSkeleton::LaneWorkerThreads threads;
			std::atomic<uint64_t> liveDeclined{ 0 };
			// Render thread.
			uint32_t configuredGen = 0;
			double configuredPeriodMs = 0.0;
			SkeletonModule::QueueShape configuredQueue;
			uint64_t configuredVramVersion = 0;   // VramUsers::Version() at the last Configure
			uint64_t configuredExtVersion = 0;     // externalVersion_ at the last Configure
			uint64_t configuredMemoNeed = 0;       // GEM-W1A S1 / GF-P2b MUST-4: the memo's top GPU need level planned at the last Configure (0 = none)
			// GF-P2b (AHEAD-DECL call sites): what the memo binding was made with, for BindConsumers' rebinds.
			VpSkeleton::LaneGpuHandleOf boundGpuHandleOf;
			VpSkeleton::LaneLeaseOf boundLeaseOf;
			VpSkeleton::LaneVariantMatches boundMatchesVariant;
			std::vector<AheadKey> boundAheadKey;
			bool boundWithConsumers = false;
			uint64_t framesSinceConfigure = 0;
		};

		// K#10: cheap enum for scene cut veto status so Refresh() does zero heap allocations when !due.
		enum class SceneVetoCode : uint8_t { On = 0, StoreOff, MultiRenderer, SeamUnbound };

		struct HostState
		{
			explicit HostState(const void* h) : host(h), ownerGen(VpFrameAnalysis::SourceFrameTap::Generation(h)),
				warmupOwnerId(VpWarmupReaper::ResolveHostOwnerId(h)), seenEpoch(VpFrameAnalysis::SourceFrameTap::Epoch()) {}
			const void* host;
			const uint64_t ownerGen, warmupOwnerId;   // tap generation & per-instance VpWarmupReaper owner token (address reuse = stale)
			uint64_t seenEpoch;

			// Written by the lifecycle thread (the render thread), read there.
			Settings settings;
			Vpv::TapSource::Counters tapCounters;   // P10 D5: per-frame GPU-source / CPU-tap causes (the phase C reader counts into it)
			uint64_t activeRenderSeq = 0;           // W23-BLOCKER1: unretired sourceSequence across multi-draw & cadenceRepeat
			std::atomic<bool> resetActiveRenderSeqPending{ false };  // Box2 A-01: cross-thread reset on epoch bump / discontinuity
			std::atomic<bool> resetLaneRingPending{ false };         // M1: reset AnalysisLane SlotTable & NextExpectedRetire ONLY on QueueEvent::Gap with dropListOverflow
			uint64_t lastAfterRenderSeq = 0;        // W23-NEON-H2: detects secondary draws / cadence repeats without inflating skipped
			std::atomic<bool> active{ false };
			std::atomic<bool> reporting{ false };   // off, but an invalid key is being shown
			std::atomic<bool> faceWanted{ false };  // any-thread snapshot of settings.FaceWanted() (IExternalDemand::FaceMaskWantedOf)
			std::atomic<bool> tapRingWanted{ false };  // any-thread snapshot of settings.TapRingWanted() (SyncChromaAheadDemand)
			std::atomic<uint32_t> settingsGen{ 1 };
			bool sealHooked = false;
			bool sealLateHook = false;
			bool tapOn = false;
			std::string cardNote;           // why video memory is unknown, if it is
			// 70b G5 (lifecycle / render thread): the renderer's pl_gpu (GpuCreated) and, only for analysis_lane = on with a
			// pl_gpu, the GPU dispatcher with its three kernels. Null in Off / Shadow / Original / no render device.
			pl_gpu gpu = nullptr;
			std::unique_ptr<SkeletonGpuDispatcher> dispatcher;
			GrainSplit::Storage dispatcherStorage = GrainSplit::Storage::Full;
			bool dispatcherCompact = false;   // the storage the kernel was GRANTED (declared the same way)
			pl_gpu dispatcherGpu = nullptr;
			// Render thread: set when the dispatcher's private working memory does not fit the free video memory (the GPU
			// products are then not wired; shown as skeleton_gpu_memory). Cleared at a settings or size change.
			std::string gpuMemoryNote;
			uint64_t gpuMemorySizeKey = 0;
			uint32_t gpuMemoryGen = 0;
			// K#12: GPU jobs run strictly on the render thread; this tracks synchronous completion of prior bundle worker thread joins.
			bool oldBundleJobsJoined = true;

			// Any thread.
			std::atomic<uint32_t> srcW{ 0 }, srcH{ 0 };
			std::atomic<uint64_t> srcFrames{ 0 };
			// W23-4p (G6) / Gate 3 LOW-5: declared BEFORE bundle so bundle (which holds &entranceLiveDriven)
			// is unconditionally destroyed before this atomic flag.
			std::atomic<bool> entranceLiveDriven{ false };
			std::shared_ptr<Bundle> bundle;   // std::atomic_load / atomic_store
			// Retained stopped bundle across live UpdateDispatcher/ReleaseDispatcher(gpuAlive=true) so the next Begin()
			// still runs SeedCarriedCpuFrom for pure causal CPU products (P1/P4). Cleared on teardown / OnQueue discontinuity.
			std::shared_ptr<Bundle> pendingCarryBundle;
			std::atomic<uint64_t> pendingCarryEpoch{ 0 };
			std::atomic<uint64_t> pendingCarryDiscGen{ 0 };
			// Monotonic discontinuity begin/done counters bracketing OnQueue discontinuities and resync-era swaps
			// (Dekker-ordered with StopBundle and Begin so neither in-flight nor subsequent discontinuities can slip past).
			std::atomic<uint64_t> queueDiscontinuityGen{ 0 };
			std::atomic<uint64_t> queueDiscontinuityDone{ 0 };
			// face.mask (brief C; [vpv.skeleton] face_detect, default off): the unit's producer (own worker thread; atomic_load/store
			// so OnQueue / resync era callbacks can call Reset() safely from any thread), its tap sink "face", and its owner fill in
			// the renderer's memo. All null / false while off: nothing decoded, no thread, no product (no cost).
			std::shared_ptr<FaceMask::Producer> face;
			bool faceTapOn = false;
			bool faceRegistered = false;
			std::string faceRegistrationWhy;

			std::mutex pendingMutex;
			std::deque<SourceFrameView> pending;
			std::atomic<uint64_t> pendingEvicted{ 0 };

			std::mutex dropMutex;
			std::vector<uint64_t> drops;
			std::atomic<uint64_t> dropsLost{ 0 };
			std::atomic<uint64_t> dropsInferred{ 0 };   // dropped sequences inferred as contiguous before the survivor

			// Render thread.
			uint64_t frames = 0;
			uint64_t lastBeginUs = 0;
			double periodMs = 0.0;
			uint64_t gapsSkipped = 0;
			uint64_t gapsRun = 0;
			uint64_t dropsApplied = 0;
			uint64_t configures = 0;
			std::string waiting;
			std::string shownWaiting;
			bool shownBundle = false;
			SceneVetoCode shownVetoOff = SceneVetoCode::On;   // K#10: cut veto state the cached status text was built for
			bool shownNoGrid = false;   // the no-grid fallback state the cached status text was built for
			uint64_t shownSceneRunMisses = 0;   // sceneRunRebuilt + sceneRunReduced the cached status text was built for
			uint64_t shownProvisionalCutWithdrawn = 0;   // sceneProvisionalCutWithdrawn the cached status text was built for
			uint64_t shownExternalSealMisses = 0;   // forces Refresh on any new unsealed frame (avoids kRefreshEvery aliasing)
			// Rule 2 prophylactic sweep: delta-since-last-refresh baselines for transient fallback counters.
			// Per-object baselines track a monotonic epoch/token to prevent stale baseline swallowing across recreate (ABA-safe).
			uint64_t shownFeedOverwritten = 0;
			uint64_t shownFeedAbandoned = 0;
			uint64_t shownP2FeedEpoch = 0;
			uint64_t shownP2Overwritten = 0;
			uint64_t shownSceneNoGridCount = 0;
			uint64_t shownPendingEvicted = 0;
			uint64_t shownDropsInferred = 0;
			uint64_t shownBundleEpoch = 0;
			uint64_t shownDefStale = 0;
			uint64_t shownLightPending = 0;
			uint8_t shownQueueWired = 0xFF;   // the queue-delivery state the cached status text was built for
			Vpv::Skeleton::SlotBudgetFeed budgetFeed;   // S0: feeds spare.SetBudget once per source frame + Presenter::spareSlotMs (SlotBudgetFeed.h)
			VpSkeleton::SpareHost spare;       // B3-Z Z2: the post-present spare slot, driven by R12 AfterPresent (OnAfterPresent)
			std::atomic<bool> resetSparePending{ false };   // W23-SK-H4: deferred render-thread spare/budgetFeed reset on queue/resync discontinuities
			VpSkeleton::OverloadArbiter overload;   // W4-1 / G3: THE ONE overload arbiter for this renderer (render thread)
			uint8_t tdFullTier = 0;                 // W4-1 / G3: TD full tier (0 until post-core TD registers)
			uint64_t lastOverloadSeq = 0;           // W4-T1-FIX (B-1): deduplicate arbiter Step per distinct source frame even when SpareHost has 0 works
			VpSkeleton::OverloadStep shownOverloadStep = VpSkeleton::OverloadStep::None;
			std::string shownOverloadFillLine;      // W4-T1-FIX (L-2): refresh immediately if FillOff names change while step stays FillOff
			std::string lastOverloadFillNotice;     // one-time FillOff notice captured from TakeFillNotice
			uint64_t shownQueueKey = ~uint64_t(0), shownWarmupRetireKey = 0;   // queue-in-use / starve & per-owner warmup retire state cached text was built for

			// S5 regulator feed (render thread): the module's own clock between its Begin and AfterRender of one frame.
			uint64_t renderBeginUs = 0;
			int64_t renderBeginSeq = 0;
			int64_t lastRenderBeginSeq = 0;         // retained past AfterRender so OnAfterPresent can measure Begin -> AfterPresent wall time
			uint64_t lastPostSubmitGapSeq = 0;      // source seq that ran OnPostSubmitGap in AfterRender
			double lastPostSubmitGapMs = 0.0;       // wall-clock ms consumed by OnPostSubmitGap on lastPostSubmitGapSeq
			SkeletonModule::TimingFeed timing;

			// The queue in use (render thread; Begin): the snapshot after the ring-slot caps, the best lane lead and the falls.
			SkeletonModule::QueueShape queueFed, queueUsed;
			unsigned leadPeak = 0;               // the best lane lead of the last kLeadPeakHoldSeconds (decays: not a permanent high-water mark)
			uint64_t leadPeakAtUs = 0;
			unsigned lastUsedLead = 0;
			uint64_t starveEvents = 0;
			std::string starveReduced;   // look-ahead products that lost their lead in the current graph (names)

			// SK-W stage D (render thread): external demand and the engine feed.
			size_t externalConsumers = 0;        // consumers declared from outside, in the current graph
			size_t externalDuplicates = 0;       // declared ids that were already taken (ignored, shown)
			bool wantsCameraFit = false;         // an external consumer reads a camera product
			bool feedNeeded = false;             // an external consumer reads P2 / P2m / P3 or a camera product: the engine feed runs
			bool fitWantedPushed = false;        // IVectorEngine::SetCameraFitWanted(true) was sent
			// 15c-c8 (render thread, Reconcile): the raising consumers that turned this lane on (empty = the lane runs as configured) and
			// the configured mode beside it. A CPU-only raised lane has no GPU dispatcher; W23-4p: raisedWantsGpu is true when a raising
			// external consumer requests P10/P11/P12, constructing the GPU dispatcher on demand.
			std::string laneRaise;
			bool raisedWantsGpu = false;
			VpSkeleton::LaneSettings::Mode configuredLaneMode = VpSkeleton::LaneSettings::Mode::Off;
			bool shownEntranceLiveDriven = false;
			DitherNeedDisplayFacts lastDisplayFacts;   // CB-C-4: the last facts applied (compared field by field, no formatted key)
			bool haveDisplayFacts = false;
			VpMotion::IVectorEngine* engine = nullptr;   // this renderer's engine; dropped at Teardown (valid until the renderer goes)
			FeedCounters feed;
			// The scene product's counters (W1-C7): written by the render thread (seal) and by any SceneOf caller, so atomic and relaxed.
			std::atomic<uint64_t> scenePublished{ 0 }, sceneAlready{ 0 }, sceneNotReady{ 0 }, sceneStoreReads{ 0 }, sceneLiveFills{ 0 }, sceneCacheHits{ 0 }, sceneUnknown{ 0 };
			// The live classification of ONE frame, kept until the next Begin (a frame number can restart after a seek, so nothing outlives a frame).
			std::mutex sceneMutex;
			uint64_t sceneCacheSeq = 0;
			bool sceneCacheValid = false;
			bool sceneCacheCut = false, sceneCacheFade = false;
			bool sceneCacheFlash = false, sceneCacheCutPossible = false, sceneCacheConfirmed = false, sceneCacheLate = false, sceneCacheHere = false;
			float sceneCacheStrength = 0.0f;
			float sceneCacheFadeKeep = -1.0f;   // U7 v3: the frame's history keep (FrameAnalysis::Scene::fadeKeep)
			bool sceneCacheFadeBoundaryCompleted = false;
			std::atomic<uint64_t> sceneFadePartial{ 0 };   // U7 v3: fades classified with a history keep below 1 (partial reset, no restart)
			// U7 v2 (CutFadeJudge sequence law, U7-accuracy): the tracker over this renderer's P4 records in frame order, the newest frame it
			// holds (with a fingerprint of that record, so a frame number reused after a seek re-primes it) and the recent verdicts by frame
			// (with their record fingerprints). All under sceneMutex. A verdict is provisional until frame seq + 1 was judged with it.
			struct SceneVerdictSlot
			{
				bool used = false;
				uint64_t seq = 0;
				uint64_t print = 0;
				VpUnit::CutFadeJudge::CutVerdict v;   // known = false until judged
				bool deliveredOwn = false;            // this frame's own cut went out with its group (confirmed at its publish)
				bool deliveredLate = false;           // this frame's own cut went out late, with a later frame's group
				bool carriesLate = false;             // this frame's group carries an earlier frame's late cut (a re-fill keeps it)
				bool deliveredFadeOwn = false;        // this frame's own completed fade boundary went out with its group
				bool deliveredFadeLate = false;       // this frame's own completed fade boundary went out late, with a later frame's group
				bool carriesFadeLate = false;         // this frame's group carries an earlier frame's late completed fade boundary
				bool provisionalCut = false;          // provisional verdict had v.cut == true (cleared on confirmation; counted if withdrawn)
			};
			static constexpr size_t kSceneVerdicts = 16;
			std::unique_ptr<VpUnit::CutFadeJudge::CutTracker> sceneTracker;
			bool sceneTrackerPrimed = false;
			uint64_t sceneTrackerNewest = 0, sceneTrackerNewestPrint = 0;
			SceneVerdictSlot sceneVerdicts[kSceneVerdicts];
			std::atomic<uint64_t> sceneConfirmed{ 0 }, sceneProvisional{ 0 }, sceneReprimes{ 0 }, sceneRepublished{ 0 };
			std::atomic<uint64_t> sceneProvisionalCutWithdrawn{ 0 };
			// Delivery (audit U7ACC MUST 3): cuts delivered late (with a later frame's group), of them more than one frame late (frame
			// c + 1 had no group: dropped, unsealed or no record), and the newest frame a fill judged (the late search starts there).
			std::atomic<uint64_t> sceneLate{ 0 }, sceneLateGap{ 0 };
			std::atomic<uint64_t> sceneNoGrid{ 0 };   // no-grid fallback verdicts (the v1 pair law: plane under 32 x 18), counted per tracker push (re-primes push again)
			bool sceneHasFilled = false;
			uint64_t sceneLastFilled = 0;
			// U7's multi-frame fade law (VpUnit::CutFadeJudge::FadeRun, unit version 3): per classified frame, the run that ends at its P4
			// record (written by SceneFactsOf, under its own mutex). An entry is used only when it ends at the very record the next pair starts
			// from, so a seek that restarts the frame numbering never continues an old run.
			struct SceneRunEntry
			{
				uint64_t seq = 0;
				bool hasPair = false;
				uint64_t prevPrint = 0;
				uint64_t curPrint = 0;
				VpLaneProducts::EventSignals events;
				VpLaneProducts::EventSignals rawPairEvents;   // exact pair-law ClassifyEvents(prev, cur, false, false) before multi-frame fade OR
				double fadeKeep = 1.0;
				VpUnit::CutFadeJudge::FadeRun run;
			};
			std::mutex sceneRunMutex;
			SceneRunEntry sceneRuns[kSceneRunRing];
			// GF-P2a S2b C1: the runs of frames classified AHEAD of the render seal (the LED walk front), in a ring of their own so they never
			// overwrite a render frame's entry; SceneRunBefore checks it after sceneRuns (FadeRunEndsAt checks the record, so mixing is safe).
			SceneRunEntry sceneRunsAhead[kSceneRunRing];
			std::atomic<uint64_t> sceneRunRebuilt{ 0 }, sceneRunReduced{ 0 };   // ring misses rebuilt exactly / with reduced evidence (SceneRunBefore)
			std::atomic<uint64_t> sceneRunRebuildUsTotal{ 0 };
			std::atomic<uint64_t> sceneRunRebuildUsMax{ 0 };
			std::atomic<uint64_t> sceneRunRebuildUsLast{ 0 };
			uint64_t feedEra = 0;
			bool feedHadEra = false;
			uint64_t feedLastEngineSeq = 0;      // the last field seq handled (published, slipped or given up)
			// Y1b: the PENDING RING, oldest first (published ascending): fields whose slots are still being published. mask: bit 1 P2, 2 P2m, 4 P3
			// done. A full ring pushes the oldest out (FeedCounters::overwritten).
			struct FeedPendingEntry
			{
				uint64_t seq = 0;
				unsigned mask = 0;
				unsigned attempts = 0;
				EngineFieldFacts facts;
			};
			FeedPendingEntry feedRing[kFeedPendingRing];
			size_t feedRingCount = 0;
			std::shared_ptr<P2LaneFeed> p2Feed;  // Y1b: std::atomic_load / atomic_store; installed on st.engine once graph holds P2; null = none
			EngineFieldFacts facts[kFactsRing];

			// The live lane-lead feed (CollectAhead phase; any thread that delivers it). The queue size jitters by a frame or two: the lead
			// the graph is built for is the LOWEST size seen over the last kLeadWindowSeconds of source time (a fall is taken at once, a rise
			// only when the whole window is above it), so the graph is not rebuilt for every wobble.
			// Samples are timestamped (the module's microsecond clock): the window is kLeadWindowSeconds of REAL time whatever the call rate, so a
			// host that calls CollectAhead once per frame, several times per frame or in bursts gives the same answer.
			struct LeadSample { uint64_t us; uint8_t size; };
			std::mutex leadMutex;
			std::deque<LeadSample> leadWindow;
			std::atomic<uint64_t> lastQueueDepthUs{ 0 };   // the last QueueDepth fact (render-ahead plan): older than 8 source periods = the plan stopped
			uint64_t vramShortfall = 0;          // declared users' bytes still held although planned lower (transient in the next plan)
			uint64_t vramShortfallUsed = 0;      // the transient the last Configure planned with
			bool vramReplan = false;             // the shortfall changed: re-plan once
			std::atomic<bool> chromaAheadActive{ false };   // SEAM-18: active P13 chroma look-ahead demand

			// The render-thread status cache, read by any thread.
			std::mutex statusMutex;
			std::vector<std::string> fallbackLines;
			std::string oneLine;
			std::string fullText;
		};


		struct MemoHost
		{
			explicit MemoHost(const void* h) : host(h), memo(std::make_shared<VpSkeleton::SkeletonMemo>()) {}
			// R2: the memo may outlive this (a reader's pin): it never keeps a pointer to the device that goes with it.
			~MemoHost()
			{
				if (gpuDevice)
					memo->SetGpuDevice(nullptr);
			}
			const void* host;
			std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
			// Render thread (PlanNoLaneGpu): what the last no-lane grant was planned for.
			bool planned = false;
			bool plannedGpuPresent = false;
			uint64_t plannedNeed = 0, plannedVramVersion = 0, plannedBinds = 0;
			uint64_t plannedNeedVersion = 0;               // CB-C-5: SkeletonMemo::GpuNeedVersion() the last no-lane plan was made for
			std::vector<uint64_t> needLevels;              // CB-C-5: the reused buffer GpuNeedLevelsInto fills each frame (no per-frame allocation)
			uint32_t framesSincePlan = 0;
			VpSkeleton::MemoGpuGrant grant;
			std::string cardWhy;
			// R2 (lead 12): the device side of the sanctioned GPU context of the memo's non-view GPU fills (gpu/OwnerGpuDevice.h): follows
			// the renderer's pl_gpu (AttachMemoGpu / DetachMemoGpu), with or without the lane.
			std::shared_ptr<OwnerGpuDevice> gpuDevice;
			// QKP slice B (design s2.3 / s6): the feeds a memo-only host (no lane) still delivers, and the window derived from them at Begin.
			std::mutex leadMutex;                                          // the lane lead's min-window (CollectAhead; any thread)
			std::deque<Vpv::Skeleton::HostState::LeadSample> leadWindow;
			std::atomic<uint64_t> lastQueueDepthUs{ 0 };                   // the last QueueDepth fact of this host
			std::atomic<uint64_t> lastBeginUs{ 0 };                        // the previous Begin (the period for the stale test)
			std::atomic<uint64_t> periodUs{ 0 };
			std::atomic<uint64_t> lastPresentedSeq{ 0 };                   // AfterPresent: the last presented source seq (0 = none)
			std::atomic<bool> resetPresentLag{ false };                    // POD1-H3: clear presentLag on discontinuity/restart
			uint64_t lastBeginSeq = 0;                                     // render thread: detect backward seq restart
			std::atomic<uint64_t> activeMemoSealSeq{ 0 };                  // SWEEP-04: lane-off cadenceRepeat guard (written by render thread, cleared by OnQueue)
			VpSkeleton::WindowPeak presentLag{ static_cast<uint64_t>(VpSkeleton::kLeadWindowSeconds * 1e6) };   // render thread: P
			VpSkeleton::QueueWindowBoard board;                            // written once per Begin, any thread reads
			// OnQueue Drop (any thread): dropped frames past kMaxDropsPerEvent in one event are not discarded from the memo; counted and
			// shown on the Fallbacks status (audit S4, the memo-only twin of HostState::dropsLost), never silent.
			std::atomic<uint64_t> dropsLost{ 0 };
		};

		// SK-HOSTRECORD (P-02..P-04): ONE per-renderer record replacing separate hosts_ / gpuSlots_ / memoHosts_ / hostQueues_.
		struct HostRecord
		{
			explicit HostRecord(const void* h) : host(h) {}
			const void* host;
			std::atomic<void*> d3d11Device{ nullptr };           // raw ID3D11Device* (GpuCreated -> GpuReleased, never refcounted)
			std::atomic<const void*> plGpu{ nullptr };           // raw pl_gpu (GpuCreated -> GpuReleased; cleared FIRST at teardown)
			std::atomic<uint32_t> renderTid{ 0 };                // FIX3-D7: per-host Win32 render thread ID (0 = not yet observed)
			std::atomic<uint64_t> queueBits{ uint64_t(1) << 8 }; // K#9: ONE per-host QueueShape (Pack of default 0 / 1 / 0)
			std::shared_ptr<HostState> lane;                     // std::atomic_load / atomic_store
			std::shared_ptr<MemoHost> memo;                      // std::atomic_load / atomic_store
			std::shared_ptr<const IExternalDemand::SealObserver> sealObserver;          // X2 (P-04): null = 0 callbacks, 0 allocs
			std::shared_ptr<const IExternalDemand::ExternalLiveFill> externalLiveFill;  // X2 (P-04): null = declined
			// Deferred off-render-thread SettingsApplied staging so pl_gpu teardown/rebuild never runs off the render thread.
			struct PendingSettingsReconcile
			{
				bool pending = false;
				int originalFlag = -1;
				bool hasApplied = false;
				Settings applied;
				bool refreshFile = false;
				double lookAheadWalk = -1.0;
			};
			std::atomic<bool> pendingReconcileFlag{ false };
			std::mutex pendingReconcileMutex;
			PendingSettingsReconcile pendingReconcile;
		};


		// Shared internal functions & singletons (defined once in SkeletonModule.cpp).
		uint64_t SteadyUs();
		std::atomic<unsigned long long>& Faults();
		bool SameDims(Dims a, Dims b);
		VpMotion::IVectorEngine* DefaultEngine(const void* host);
		bool ReadsCameraProduct(const VpSkeleton::ConsumerDecl& c);
		bool ReadsEngineProduct(const VpSkeleton::ConsumerDecl& c);
		bool ReadsGpuProduct(const VpSkeleton::ConsumerDecl& c);
		std::atomic<unsigned long long>& DispatchersCreated();
		GrainSplit::Storage RequestedStorage(const Settings& s);
		uint64_t RenderAdapterLuid(void* device);
		bool QueryCard(void* device, CardProfile& card, std::string& why);
		void DrainPending(HostState& st, Bundle& b);
		void OnSource(HostState& st, const SourceFrameView& v);
		std::string Dimensions(Dims d);
		void StopBundle(HostState& st, bool preserveCpuCarry = false);
		void ReleaseDispatcher(HostState& st, bool gpuAlive = true, bool preserveCpuCarry = false);
		void UpdateDispatcher(HostState& st);
		std::atomic<uint64_t>& ScenePairsUnjudged();
		std::atomic<uint64_t>& ScenePairsAcrossLateCut();
		void NoteConfirmedCut(uint64_t seq);
		bool ConfirmedCutAt(uint64_t seq);
		bool ConfirmedCutAtHost(const void* host, uint64_t seq);
		SceneVetoCode SceneVetoOffCode(const void* host);
		const char* SceneVetoOffText(SceneVetoCode code);
		std::atomic<int>& SceneSeamUsers();
		uint8_t LowestLeadSample(std::mutex& m, std::deque<HostState::LeadSample>& window, uint64_t now, uint8_t size);
		void AttachMemoGpu(MemoHost& mh, const void* gpu);
		void DetachMemoGpu(MemoHost& mh, bool gpuAlive, bool laneGpuDispatcher = false);
		const VpSkeleton::Registry& NameRegistry();
		Vpv::Capture::SourceRing::Stats TapRingStats(const void* host);
		// Baseline-pinned product helpers (defined once in SkeletonModule.cpp).
		bool ReadEngineGlobal(VpMotion::IVectorEngine& e, uint64_t seq, VpMotion::GlobalVec& g);
		void AddReportConsumes(ConsumerDecl& report, bool laneRaiseEmpty);
		std::string FormatGpuShedSummary(const Bundle& b, const VpSkeleton::LaneState& ls);
		VpSkeleton::ProductId RegionProductId();
		void AppendGpuProductCostLines(const SkeletonGpuDispatcher& gd, std::vector<std::string>& full);
		bool HasP4OrSource(const Bundle& bundle, uint64_t targetSeq);
	}
}
