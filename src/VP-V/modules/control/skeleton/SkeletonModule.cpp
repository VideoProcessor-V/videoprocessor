// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// =========================================================================
// Table of Contents
// =========================================================================
//  1. Includes, Type Aliases & Internal Utility Helpers
//       Constants, SteadyUs, Faults, SameDims, DefaultEngine, product-class
//       predicates, DispatchersCreated, RequestedStorage, QueryCard
//  2. Core Lane & Host State Types (GpuWiring, Bundle, SceneVetoCode, HostState)
//       GpuWiring, Bundle (P1/P4 producers, P10/P11/P12 GPU jobs, BindConsumers,
//       MakeRegistry, AddGpuJob, ~Bundle), SceneVetoCode, HostState
//  3. Internal P4, Scene-Verdict, Tap & GPU-Dispatcher Helpers
//       ReadP4, RecordPrint, PairRecordPrint, PushScene, JudgeSceneApart,
//       SceneVerdictLocked, DrainPending, OnSource, Dimensions, StopBundle,
//       ReleaseDispatcher, UpdateDispatcher
//  4. Scene Cut-Veto Seam & SkeletonModule Construction
//       NoteConfirmedCut, ConfirmedCutAt, ConfirmedCutAtHost, SceneVetoOffCode,
//       SceneVetoOffText, SkeletonModule::SkeletonModule (P16 & cut-veto setup)
//  5. L-CORE MemoHost, HostRecord, Memo GPU Attach/Detach & ~SkeletonModule
//       LowestLeadSample, MemoHost, HostRecord, AttachMemoGpu, DetachMemoGpu,
//       SkeletonModule::~SkeletonModule
//  6. HostRecord Accessors, Queue-Shape Feeds, MemoHostOf/MemoFor, Owner Fills & Diagnostics
//       RecordOf, LaneStateOf, MemoEntryOf, D3d11DeviceOf, RecordRenderTid,
//       RenderTidOf, queue-shape merges/publishes, PlanNoLaneGpu, MemoHostOf,
//       MemoFor, RegisterOwnerFill, ReplaceOwnerFill, UnregisterOwnerFill,
//       SpareOf, OverloadStateOf, OverloadArbiterOf, LeaseFor, DimsOf,
//       WorkersRunning, TimingFeedOf, NoteRenderOnlyMs, QueueInUseOf,
//       GpuDispatcherFor
//  7. Render-Thread Lifecycle, Reconcile & Teardown
//       OnLifecycle (GpuCreated, SettingsApplied, QueueDepth, GpuReleased /
//       Shutdown 4-step teardown), Reconcile, Teardown
//  8. External Demand, Dither-Need GPU Inputs & Engine Feed Queries
//       SetExternalDemand, SetRaisingExternalDemand, ReconcileIfRaiseMoved,
//       EraseExternal, ExternalErasures, ReadDitherNeedGpuInputs,
//       SyncDitherNeedDisplayFacts, SetSealObserver, SetExternalLiveFill,
//       ClearExternalDemand, CollectExternal, FeedCountersOf, P2FeedCountersOf,
//       EngineFieldFactsOf
//  9. U7 Scene Classification, Fade-Run Tracking & Scene Product
//       SceneRunBefore, SceneFactsFor, SceneFactsOf, FillScene, SceneOf,
//       SceneCountersOf
// 10. Engine Feed Execution (FeedEngine & PublishEngineSlots)
//       FeedEngine, PublishEngineSlots
// 11. Capture/Queue Ingress, Memo Epoch/Discard & Queue-Window Derivation
//       OnIngress, OnQueue, DeriveMemoWindow, TapRingStats, WindowBoardOf
// 12. Frame Phases (OnFrame, OnAfterPresent, OnCollectAhead, Begin, AfterRender)
//       OnFrame (CollectAhead, Entrance, Begin, AfterRender, MemoSeal),
//       OnAfterPresent (FrameQuiet::Deferred, SpareHost, OverloadArbiter),
//       OnCollectAhead, Begin, AfterRender
// 13. Status Reporting, Commands, Query & Module Registration
//       Refresh, OnStatus, OnCommand, Query, ClaimFailedNote, RegisterSkeletonModule
// =========================================================================

// =========================================================================
// 1. Includes, Type Aliases & Internal Utility Helpers
// =========================================================================

#include <pch.h>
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

		namespace
		{
			constexpr size_t kPendingViews = 8;      // source frames held until the lane graph exists
			constexpr size_t kDropQueue = 128;       // queue drops waiting for the render thread
			constexpr uint64_t kMaxDropsPerEvent = 16;
			constexpr uint64_t kEarlyRefreshFrames = 8;
			constexpr uint64_t kRefreshEvery = 16;
			constexpr uint64_t kReconfigureMinFrames = 60;
			// CB-B-4: the least frames between two shortfall-driven VRAM re-plans (vramReplan). The VRAM governor re-plans once per Configure poll
			// (kReconfigureMinFrames: a producer re-sizing its textures must not rebuild the graph every frame) and its headroom reacts over
			// kHeadroomDwellWindows such polls; a stepped user frees its texture on its own schedule, so a re-plan sooner than one governor
			// poll can only see the same held bytes again. The gap is therefore one governor poll.
			constexpr uint64_t kVramReplanMinGapFrames = kReconfigureMinFrames;
			using VpSkeleton::kLeadWindowSeconds;     // source time the lane-lead feed keeps its lowest value over (core/QueueFrames.h)
			using VpSkeleton::kLeadPeakHoldSeconds;   // the lane lead's best value is held this long, then decays to the lead in use
			constexpr size_t kFactsRing = 64;           // engine-field facts kept (frames)
			// Rule 1 derivation: matches VectorEngine::kFieldSlots = 1 + LaneAhead::kAheadCeilingLead (7: 1 live + D ahead slots).
			constexpr size_t kFeedPendingRing = 1u + static_cast<size_t>(VpMotion::LaneAhead::kAheadCeilingLead);
			constexpr size_t kSceneRunRing = 8;         // U7 fade runs kept (frames) and the rebuild depth on a ring miss; the law itself has no
			                                            // frame count, but a REDUCED rebuild (no ring entry joined) starts its run at most 7 pairs back
			                                            // (counted: sceneRunReduced, the "Skeleton scene" status line)
			constexpr unsigned kFeedRetries = 8;        // publish attempts per field before it is given up (Begin + AfterRender per frame)
			constexpr size_t kMaxExternalErasures = 64; // P-04: bounded LRU cap for externalErasures_ (never erased on GpuReleased)

			uint64_t SteadyUs()
			{
				return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count());
			}

			std::atomic<unsigned long long>& Faults()
			{
				static std::atomic<unsigned long long> n{ 0 };
				return n;
			}

			bool SameDims(Dims a, Dims b) { return a.width == b.width && a.height == b.height; }

			// The engine of a renderer through the hub's query (null when none is registered or the renderer has no engine yet).
			VpMotion::IVectorEngine* DefaultEngine(const void* host)
			{
				VpMotion::IVectorEngineDirectory* dir = static_cast<VpMotion::IVectorEngineDirectory*>(RendererExtension::Query(VpMotion::kVectorEngineQueryId));
				return dir ? dir->EngineFor(host) : nullptr;
			}

			// A consumer that reads a camera product: the camera fit is wanted (the vector engine must run).
			bool ReadsCameraProduct(const VpSkeleton::ConsumerDecl& c)
			{
				for (size_t i = 0; i < c.count; ++i)
				{
					const VpSkeleton::ProductId p = c.consumes[i].product;
					if (p == VpSkeleton::kP7CameraFit || p == VpSkeleton::kP8CameraLabels || p == VpSkeleton::kP9CameraSmoothed || p == VpSkeleton::kP7gCameraGuide || p == VpSkeleton::kCameraFitField)
						return true;
				}
				return false;
			}

			// 15c-c8: a consumer that reads the engine's pair or field (published by the engine feed, never made by the lane).
			bool ReadsEngineProduct(const VpSkeleton::ConsumerDecl& c)
			{
				for (size_t i = 0; i < c.count; ++i)
				{
					const VpSkeleton::ProductId p = c.consumes[i].product;
					if (p == VpSkeleton::kP2VectorPair || p == VpSkeleton::kP2mMatcherPair || p == VpSkeleton::kP3AnalysisField)
						return true;
				}
				return false;
			}

			// W23-4p (G-T1): a consumer that reads any skeleton GPU product (P10 grain split, P11 region block stats, P12 light level).
			bool ReadsGpuProduct(const VpSkeleton::ConsumerDecl& c)
			{
				for (size_t i = 0; i < c.count; ++i)
				{
					const VpSkeleton::ProductId p = c.consumes[i].product;
					if (p == VpSkeleton::kP10GrainSplit || p == VpSkeleton::kP11RegionBlockStats || p == VpSkeleton::kP12LightLevel
						|| p == VpSkeleton::kCodingEvidence || p == VpSkeleton::kQualityPattern
						|| p == VpSkeleton::kQualityPatternCausal || p == VpSkeleton::kFocusMap)
						return true;
				}
				return false;
			}

			std::atomic<unsigned long long>& DispatchersCreated()
			{
				static std::atomic<unsigned long long> n{ 0 };
				return n;
			}

			// Lane GPU job cost prediction: the declaration's reference ms scaled by the pixel count, times this
			// safety factor, until the dispatcher has a measured time (the larger of the two is used).
			constexpr double kGpuPredictSafety = 2.0;

			GrainSplit::Storage RequestedStorage(const Settings& s)
			{
				return s.grainStorage == GrainStorage::Compact ? GrainSplit::Storage::Compact : GrainSplit::Storage::Full;
			}

			// The render device's adapter LUID (HighPart << 32 | LowPart), read the way QueryCard reads it; 0 = unknown (no device, or the
			// adapter cannot be queried). The face detector runs on exactly this adapter.
			uint64_t RenderAdapterLuid(void* device)
			{
				ID3D11Device* dev = static_cast<ID3D11Device*>(device);
				if (!dev)
					return 0;
				Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
				Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
				DXGI_ADAPTER_DESC desc = {};
				if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) || FAILED(dxgiDevice->GetAdapter(&adapter)) ||
					FAILED(adapter->GetDesc(&desc)))
					return 0;
				return (static_cast<uint64_t>(static_cast<uint32_t>(desc.AdapterLuid.HighPart)) << 32) |
					static_cast<uint64_t>(desc.AdapterLuid.LowPart);
			}

			// VRAM and adapter facts for the tier plan: the render device's adapter, local segment. A failure
			// leaves zeros and says why (shown, not silent).
			bool QueryCard(void* device, CardProfile& card, std::string& why)
			{
				MEMORYSTATUSEX mem = {};
				mem.dwLength = sizeof(mem);
				if (GlobalMemoryStatusEx(&mem))
					card.systemRamFreeBytes = static_cast<uint64_t>(mem.ullAvailPhys);
				ID3D11Device* dev = static_cast<ID3D11Device*>(device);
				if (!dev)
				{
					why = "no render device (video memory unknown)";
					return false;
				}
				Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
				Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
				Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter3;
				if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) || FAILED(dxgiDevice->GetAdapter(&adapter)) ||
					FAILED(adapter.As(&adapter3)))
				{
					why = "the adapter cannot report video memory";
					return false;
				}
				DXGI_ADAPTER_DESC desc = {};
				if (SUCCEEDED(adapter->GetDesc(&desc)))
					card.key.luid = (static_cast<uint64_t>(static_cast<uint32_t>(desc.AdapterLuid.HighPart)) << 32) |
						static_cast<uint64_t>(desc.AdapterLuid.LowPart);
				// W2-C1 (B9): the motion engine's reading of the same adapter, when at most a second old (one DXGI reading a second).
				uint64_t sharedUsage = 0, sharedBudget = 0;
				if (card.key.luid != 0 && VpSkeleton::VramUsers::Instance().LastBudget(card.key.luid, sharedUsage, sharedBudget,
					static_cast<double>(GetTickCount64()) / 1000.0))
				{
					card.vramBudgetBytes = sharedBudget;
					card.vramUsageBytes = sharedUsage;
					return true;
				}
				DXGI_QUERY_VIDEO_MEMORY_INFO info = {};
				if (FAILED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
				{
					why = "QueryVideoMemoryInfo failed";
					return false;
				}
				card.vramBudgetBytes = info.Budget;
				card.vramUsageBytes = info.CurrentUsage;
				return true;
			}
		}

		// =========================================================================
		// 2. Core Lane & Host State Types (GpuWiring, Bundle, SceneVetoCode, HostState)
		// =========================================================================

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
			Bundle(Dims d, uint64_t seq, const std::function<uint64_t()>& clock, const GpuWiring& gpuWiring,
				std::shared_ptr<VpSkeleton::SkeletonMemo> hostMemo, VpSkeleton::LaneLeaseOf leaseOf,
				const std::shared_ptr<const SkeletonModule::QualityPatternProducerFactory>& qualityFactory = nullptr,
				const std::atomic<bool>* entranceDriven = nullptr, const void* hostPtr = nullptr,
				VpSkeleton::AnalysisLane::LiveFill externalLiveFill = nullptr,
				Vpv::TapSource::Counters* tapCounters = nullptr)
				: dims(d), createdSeq(seq), wiring(gpuWiring), memo(std::move(hostMemo)), host(hostPtr),
				  // Without a GPU the registry is exactly the one the lane always used; with one, the tap form (P10 / P11 read
				  // the tap plane, not the P13 ring that is RenderOnly and never filled: without this P10 is InputMissing).
				  registry(MakeRegistry(gpuWiring, 0.0, 0, d)),
				  p1(clock), p4(d, clock), lane(std::shared_ptr<VpIndicator::Indicator>(), clock), threads(lane)
			{
				lane.SetExternalSeal(true);   // FrameSeal owns the one seal
				lane.SetDeferAheadOnDiscontinuity(true);   // Begin() triggers Configure on NeedsDiscontinuityRebuild(seq)
				if (externalLiveFill)
					lane.SetExternalLiveFill(std::move(externalLiveFill));
				lane.RegisterProducer(&p1);
				lane.RegisterProducer(&p4);
				// The P15 / P15c frame-role producers (FP3): built here per lane from the factory, owned by this bundle, registered before the
				// worker threads start exactly like p1 / p4. Idle until a consumer puts their node in the graph.
				if (qualityFactory && *qualityFactory)
				{
					qualityP15 = (*qualityFactory)(hostPtr, VpSkeleton::kQualityPattern);
					qualityP15c = (*qualityFactory)(hostPtr, VpSkeleton::kQualityPatternCausal);
					if (qualityP15) lane.RegisterProducer(qualityP15.get());
					if (qualityP15c) lane.RegisterProducer(qualityP15c.get());
				}
				lane.RegisterCpuLiveCompute(VpSkeleton::kP1HalfLuma,
					[](const VpSkeleton::Node&, const SourceFrameView* v, const std::array<const uint8_t*, VpSkeleton::kMaxInputs>&,
						uint8_t* dst, size_t n) { return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n); });
				lane.RegisterCpuLiveCompute(VpSkeleton::kP4SourceStats,
					[d](const VpSkeleton::Node&, const SourceFrameView*, const std::array<const uint8_t*, VpSkeleton::kMaxInputs>& in,
						uint8_t* dst, size_t n) { return in[0] != nullptr && VpLaneProducts::ComputeSourceStats(in[0], d, dst, n); });
				if (wiring.dispatcher != nullptr)
				{
					// Producers are registered BEFORE the worker threads start (RegisterProducer asserts). Without
					// skeleton_gpu_gap the GPU products have no lane producer: they are in-render-only.
					if (wiring.gapAhead)
					{
						AddGpuJob(VpSkeleton::kP10GrainSplit, job10);
						AddGpuJob(VpSkeleton::kP11RegionBlockStats, job11);
						AddGpuJob(VpSkeleton::kP12LightLevel, job12);
						if (job12)
						{
							// P12(N) needs P12(N-1) (the one-pole state): readable in the ring or live, else Begin says no.
							const AnalysisLane* l = &lane;
							SkeletonGpuDispatcher* disp = wiring.dispatcher;
							std::atomic<uint64_t>* pendingAsNone = &lightPendingAsNone;   // a Bundle member: it outlives the job
							job12->SetBeginGate([l, disp, pendingAsNone, entranceDriven](const VpSkeleton::LaneJobContext& job) {
								if (!disp->Available(VpSkeleton::kP12LightLevel))
									return false;   // refused / not allocated yet: declined, shown by the dispatcher's own entry
								const bool g6Driven = entranceDriven != nullptr && entranceDriven->load(std::memory_order_acquire);
								return VpLaneProducts::LightLevelBeginGate(job.seq, [l, pendingAsNone, g6Driven](uint64_t s) {
									// LightPrevStateOf: Pending reads as Pending once G6 Entrance drives RunDeferredLive;
									// before Entrance runs, reads as None and counts into skeleton_gpu_light_pending.
									return VpLaneProducts::LightPrevStateOf(l->ReadOf(VpSkeleton::kP12LightLevel, s).state, *pendingAsNone, g6Driven);
								});
							});
						}
					}
					// The dispatcher serves the GPU products; their live (in-render) form is only RECORDED here and runs at
					// the Entrance phase (RunDeferredLive, M2 P4): until then those fills stay pending (shown).
					lane.SetGpuDispatcher(wiring.dispatcher);
					lane.SetGpuLiveDeferred(true);
					wiring.dispatcher->SetLane(&lane);
					// G1: resolve P13 GPU source planes so SkeletonGpuDispatcher builds the R16 tap directly on GPU.
					std::weak_ptr<VpSkeleton::SkeletonMemo> weakMemo = memo;
					wiring.dispatcher->SetEpochSource([weakMemo]() -> uint64_t {
						const std::shared_ptr<VpSkeleton::SkeletonMemo> m = weakMemo.lock();
						return m ? m->Epoch() : 0u;
					});
					if (!wiring.p13Tap)
					{
						wiring.dispatcher->SetP13Lookup(nullptr);
					}
					else
					{
						auto lastTapCounted = std::make_shared<std::pair<uint64_t, uint64_t>>(~uint64_t(0), ~uint64_t(0));
						wiring.dispatcher->SetP13Lookup([weakMemo, tapCounters, lastTapCounted](uint64_t seq, SkeletonGpuDispatcher::P13TapSource* out) -> bool {
							const std::shared_ptr<VpSkeleton::SkeletonMemo> m = weakMemo.lock();
							if (!m || !out)
								return false;
							const uint64_t epoch = m->Epoch();
							auto countOnce = [tapCounters, lastTapCounted, epoch, seq](Vpv::TapSource::Cause cause) {
								if (!tapCounters)
									return;
								if (lastTapCounted->first == epoch && lastTapCounted->second == seq)
									return;
								lastTapCounted->first = epoch;
								lastTapCounted->second = seq;
								tapCounters->Count(cause);
							};
							const VpSkeleton::AcquireResult src = m->Acquire(VpSkeleton::kP13SourceRing, seq, VpSkeleton::AcquireForm::Gpu);
							const Vpv::Capture::SourcePlaneSet* facts = Vpv::Capture::SourcePlanes::FactsOf(src);
							if (!src.Ok() || facts == nullptr || src.gpu.resource == nullptr)
							{
								Vpv::TapSource::Cause cause = Vpv::TapSource::Cause::AcquireFailed;
								if (src.cause == VpSkeleton::AcquireCause::ReadbackPending)
								{
									cause = Vpv::TapSource::Cause::UploadPending;
								}
								else
								{
									const std::string why = m->LastCause(VpSkeleton::kP13SourceRing);
									if (why.find("not attached") != std::string::npos)
										cause = Vpv::TapSource::Cause::UploadPending;
									else if (why.find("slot unavailable") != std::string::npos)
										cause = Vpv::TapSource::Cause::NoEarlySlot;
									else if (why.find("not offered") != std::string::npos)
										cause = Vpv::TapSource::Cause::NotInRing;
									else if (why.find("RGB") != std::string::npos)
										cause = Vpv::TapSource::Cause::FormatRgb;
									else if (why.find("unsupported") != std::string::npos)
										cause = Vpv::TapSource::Cause::FormatOther;
								}
								countOnce(cause);
								return false;
							}
							if (facts->rgb)
							{
								countOnce(Vpv::TapSource::Cause::FormatRgb);
								return false;
							}
							if (facts->fullRange)
							{
								countOnce(Vpv::TapSource::Cause::FullRange);
								return false;
							}
							const pl_tex luma = static_cast<pl_tex>(src.gpu.resource);
							if (!luma || !luma->params.format || luma->params.format->type != PL_FMT_UNORM ||
								luma->params.format->num_components != 1 || luma->params.format->component_depth[0] != 16)
							{
								countOnce(Vpv::TapSource::Cause::FormatOther);
								return false;
							}
							const int sampleDepth = facts->repr.bits.sample_depth;
							if (sampleDepth != 0 && sampleDepth != 16)
							{
								countOnce(Vpv::TapSource::Cause::FormatOther);
								return false;
							}
							const int colorDepth = facts->repr.bits.color_depth > 0 ? facts->repr.bits.color_depth : 10;
							const int bitShift = facts->repr.bits.bit_shift;
							if (colorDepth < 8 || colorDepth > 12 || bitShift < 0 || bitShift + colorDepth > 16)
							{
								countOnce(Vpv::TapSource::Cause::FormatOther);
								return false;
							}
							out->tex = luma;
							out->msbShift = static_cast<uint32_t>(16 - colorDepth - bitShift);
							out->dvRaw = false;
							out->sourceBits = static_cast<uint32_t>(colorDepth);
							countOnce(Vpv::TapSource::Cause::None);
							return true;
						});
					}
				}
				else
				{
					// No dispatcher: every other product (P10, P11, P12, ...) has no producer and no live fill. Declined,
					// counted. (liveFill_ wins over a dispatcher in LiveFillOf, so this is installed ONLY without one.)
					lane.SetLiveFill([this](const VpSkeleton::Node&, uint64_t, int, VpSkeleton::Header&, uint32_t) {
						liveDeclined.fetch_add(1, std::memory_order_relaxed);
						return false;
					});
				}
				// B1 (refs/126 s1.2): the one GET-OR-COMPUTE-AND-PUBLISH path, on the lane's slots and its CPU live computes (one law). Without a
				// dispatcher a GPU form is Unavailable(no GPU dispatcher), counted and on the status lines (never a consumer's private path).
				memo->SetNames(&registry);
				VpSkeleton::LaneGpuHandleOf gpuHandleOf;
				VpSkeleton::LaneVariantMatches matchesVariant;
				if (SkeletonGpuDispatcher* disp = wiring.dispatcher)
				{
					const VpSkeleton::Dims laneDims = dims;
					const void* const laneHost = host;
					// W23-SK-B1 + G1: pin the shared GpuProductTextures set in keepAlive so a concurrent Configure()
					// cannot destroy the pl_tex backing while a reader still holds the AcquireResult; wrap kP10GrainSplit
					// as a GrainSplit::Gpu::Frame (Full & Compact) so variant readers reuse the lane slot directly.
					const VpSkeleton::AnalysisLane* const lanePtr = &lane;
					gpuHandleOf = [disp, laneDims, laneHost, lanePtr](VpSkeleton::ProductId id, bool ring, int index, uint64_t fence, VpSkeleton::GpuMemoHandle* out) {
						const std::shared_ptr<const VpLaneProducts::GpuProductTextures> set = disp->SharedTexturesOf(id);
						if (!set || index < 0)
							return false;
						if (ring && lanePtr != nullptr)
						{
							if (const std::shared_ptr<VpSkeleton::LaneState> ls = lanePtr->State())
							{
								const int ni = ls->IndexOf(id);
								if (ni >= 0 && ls->graph.valid && set->RingBuffers() != size_t(ls->graph.nodes[size_t(ni)].ring))
									return false;
							}
						}
						if (id == VpSkeleton::kP10GrainSplit)
						{
							if (const VpLaneProducts::GrainSplitKernel* gk =
								dynamic_cast<const VpLaneProducts::GrainSplitKernel*>(disp->KernelOf(id)))
							{
								// H1 (G1) + P3-OPPORTUNITY-1b: when P13 facts are offered for this frame, accept either exact
								// Q6 CodeUnit parity (64/65535) or exact depth-scaled Q6 parity for uncropped 8-bit/12-bit
								// limited-range UNORM planes (still rejecting float, full-range, LSB-aligned R16, and cropped
								// letterbox frames so they fall through cleanly to GrainSplitVariantOwner::Fill).
								if (laneHost != nullptr && out->seq != 0)
								{
									const std::shared_ptr<const Vpv::Capture::SourcePlaneSet> facts =
										Vpv::Capture::SourcePlanes::Find(laneHost, out->seq);
									if (facts)
									{
										if (facts->rgb || facts->planes <= 0 || facts->tex[0] == nullptr ||
											facts->tex[0]->params.format == nullptr)
											return false;
										const pl_tex lumaTex = facts->tex[0];
										const pl_fmt fmt = lumaTex->params.format;
										const int compDepth = fmt->component_depth[0];
										const int depth = facts->repr.bits.color_depth > 0 ? facts->repr.bits.color_depth
											: ((facts->repr.bits.sample_depth == 8 || (facts->repr.bits.sample_depth == 0 && fmt->type == PL_FMT_UNORM && compDepth == 8))
												? 8 : gk->SourceBits());
										const double planeCu = VpvGpu::CodeUnit(lumaTex, facts->repr.bits, depth);
										const double q6Cu = gk->CodeUnit();
										const bool exactQ6 = (planeCu == q6Cu);
										bool depthScaledQ6 = false;
										if (!exactQ6 && !facts->fullRange && fmt->type == PL_FMT_UNORM && fmt->num_components == 1)
										{
											const int sampleDepth = facts->repr.bits.sample_depth > 0 ? facts->repr.bits.sample_depth : compDepth;
											const int bitShift = facts->repr.bits.bit_shift;
											if (depth == 16 && compDepth == 16 && sampleDepth == 16 && bitShift == 0 &&
												planeCu * GrainSplit::DepthScale(16) == q6Cu)
												depthScaledQ6 = true;
											else if (depth == 12 && compDepth == 16 && sampleDepth == 16 && bitShift == 4 &&
												planeCu * GrainSplit::DepthScale(12) == q6Cu)
												depthScaledQ6 = true;
											else if (depth == 8 && compDepth == 16 && sampleDepth == 16 && bitShift == 8 &&
												planeCu * GrainSplit::DepthScale(8) == q6Cu)
												depthScaledQ6 = true;
											else if (depth == 8 && compDepth == 8 && sampleDepth == 8 && bitShift == 0)
												depthScaledQ6 = true;
											if (depthScaledQ6 &&
												std::isfinite(facts->crop.x0) && std::isfinite(facts->crop.y0) &&
												std::isfinite(facts->crop.x1) && std::isfinite(facts->crop.y1))
											{
												const int pw = lumaTex->params.w, ph = lumaTex->params.h;
												const double wf = static_cast<double>((std::max)(0, pw));
												const double hf = static_cast<double>((std::max)(0, ph));
												const double cx0 = (std::max)(0.0, (std::min)(wf, static_cast<double>((std::min)(facts->crop.x0, facts->crop.x1))));
												const double cx1 = (std::max)(0.0, (std::min)(wf, static_cast<double>((std::max)(facts->crop.x0, facts->crop.x1))));
												const double cy0 = (std::max)(0.0, (std::min)(hf, static_cast<double>((std::min)(facts->crop.y0, facts->crop.y1))));
												const double cy1 = (std::max)(0.0, (std::min)(hf, static_cast<double>((std::max)(facts->crop.y0, facts->crop.y1))));
												if (pw > 0 && ph > 0 && cx1 > cx0 && cy1 > cy0)
												{
													const int ax0 = (std::max)(0, (std::min)(pw - 1, static_cast<int>(std::floor(cx0 + 1e-6))));
													const int ay0 = (std::max)(0, (std::min)(ph - 1, static_cast<int>(std::floor(cy0 + 1e-6))));
													const int ax1 = (std::max)(ax0 + 1, (std::min)(pw, static_cast<int>(std::ceil(cx1 - 1e-6))));
													const int ay1 = (std::max)(ay0 + 1, (std::min)(ph, static_cast<int>(std::ceil(cy1 - 1e-6))));
													if (ax0 > 0 || ay0 > 0 || ax1 < pw || ay1 < ph)
														depthScaledQ6 = false;
												}
											}
										}
										if (!exactQ6 && !depthScaledQ6)
											return false;
									}
								}
								struct LaneGrainFrameHold
								{
									std::shared_ptr<const VpLaneProducts::GpuProductTextures> set;
									GrainSplit::Gpu::Frame frame;
								};
								std::shared_ptr<LaneGrainFrameHold> hold = std::make_shared<LaneGrainFrameHold>();
								hold->set = set;
								if (!gk->BuildFrame(*set, ring, index, out->seq, laneDims, &hold->frame))
									return false;
								out->resource = &hold->frame;
								out->textureSet = set.get();
								out->index = index;
								out->ringSlot = ring;
								out->fence = fence;
								out->width = uint32_t(hold->frame.w);
								out->height = uint32_t(hold->frame.h);
								out->keepAlive = hold;
								return true;
							}
						}
						const pl_tex tex = ring ? set->Ring(size_t(index), 0) : set->Live(size_t(index), 0);
						if (tex == nullptr)
							return false;
						out->resource = const_cast<void*>(static_cast<const void*>(tex));
						out->textureSet = set.get();
						out->index = index;
						out->ringSlot = ring;
						out->fence = fence;
						out->width = uint32_t(tex->params.w);
						out->height = uint32_t(tex->params.h);
						out->keepAlive = std::const_pointer_cast<void>(std::static_pointer_cast<const void>(set));
						return true;
					};
					matchesVariant = [disp, laneDims](VpSkeleton::ProductId id, VpSkeleton::VariantKey v) -> bool {
						if (id != VpSkeleton::kP10GrainSplit || laneDims.width == 0 || laneDims.height == 0)
							return false;
						const VpLaneProducts::GrainSplitKernel* gk =
							dynamic_cast<const VpLaneProducts::GrainSplitKernel*>(disp->KernelOf(id));
						if (!gk)
							return false;
						if (v.codeUnit != 8u && v.codeUnit != 10u && v.codeUnit != 12u)
							return false;
						const int B = RegionEvidence::BlockSizeFor(int(laneDims.height));
						const double scale = double(B) / 16.0;
						const VpSkeleton::VariantKey laneKey = GrainSplit::Gpu::VariantFor(
							int(laneDims.width), int(laneDims.height), scale, int(v.codeUnit));
						return v == laneKey;
					};
				}
				// L-CORE: the memo is the renderer's (it outlives this lane); off the render thread the lane's CPU products are read through
				// `leaseOf` (the host's CURRENT bundle, held for the call: never this object after it ended).
				// Defer BindLaneToMemo until Begin() finishes Configure + publishes st.bundle (BindConsumers), so an off-thread
				// reader (MotionAhead::Producer) never observes memo->LaneBound() == true while st.bundle is null / unconfigured.
				boundGpuHandleOf = std::move(gpuHandleOf);
				boundLeaseOf = std::move(leaseOf);
				boundMatchesVariant = std::move(matchesVariant);
				// L-FOCUS: the owner fill of kFocusMap (input/source_analysis/focus_map); the frame size is the lane graph's. The memo is the
				// renderer's and outlives this bundle, so a rebuilt bundle REPLACES the previous bundle's fill (explicit replacement on a graph
				// rebuild; a plain register would be refused as AlreadyRegistered and keep the old frame size). The result is kept and shown
				// (FocusMap::StatusDecision on the Fallbacks list): a refused registration is never silent (audit SHOULD 5).
				{
					FocusMap::FillConfig focus;
					focus.stats = focusStats;
					const Dims frame = dims;
					const void* const focusHost = host;
					focus.geometry = [frame](uint64_t sampleSeq, int& w, int& h) {
						w = int(frame.width);
						h = int(frame.height);
						return sampleSeq > 0 && w > 0 && h > 0;
					};
					focus.activeRect = [focusHost, frame](uint64_t sampleSeq, int& x0, int& y0, int& x1, int& y1) -> bool {
						if (focusHost == nullptr || sampleSeq == 0)
							return false;
						const std::shared_ptr<const Vpv::Capture::SourcePlaneSet> sp =
							Vpv::Capture::SourcePlanes::Find(focusHost, sampleSeq);
						if (!sp || !std::isfinite(sp->crop.x0) || !std::isfinite(sp->crop.y0) ||
							!std::isfinite(sp->crop.x1) || !std::isfinite(sp->crop.y1))
						{
							return false;
						}
						if (!(sp->crop.x1 > sp->crop.x0 && sp->crop.y1 > sp->crop.y0))
							return false;
						const int pw = (sp->planes > 0 && sp->tex[0] != nullptr) ? sp->tex[0]->params.w : int(frame.width);
						const int ph = (sp->planes > 0 && sp->tex[0] != nullptr) ? sp->tex[0]->params.h : int(frame.height);
						if (pw <= 0 || ph <= 0)
							return false;
						const double wf = static_cast<double>(pw);
						const double hf = static_cast<double>(ph);
						const double cx0 = (std::max)(0.0, (std::min)(wf, static_cast<double>(sp->crop.x0)));
						const double cy0 = (std::max)(0.0, (std::min)(hf, static_cast<double>(sp->crop.y0)));
						const double cx1 = (std::max)(0.0, (std::min)(wf, static_cast<double>(sp->crop.x1)));
						const double cy1 = (std::max)(0.0, (std::min)(hf, static_cast<double>(sp->crop.y1)));
						if (!(cx1 > cx0 && cy1 > cy0))
							return false;
						const int ax0 = (std::max)(0, (std::min)(pw - 1, static_cast<int>(std::floor(cx0 + 1e-6))));
						const int ay0 = (std::max)(0, (std::min)(ph - 1, static_cast<int>(std::floor(cy0 + 1e-6))));
						const int ax1 = (std::max)(ax0 + 1, (std::min)(pw, static_cast<int>(std::ceil(cx1 - 1e-6))));
						const int ay1 = (std::max)(ay0 + 1, (std::min)(ph, static_cast<int>(std::ceil(cy1 - 1e-6))));
						if (!(ax1 > ax0 && ay1 > ay0))
							return false;
						x0 = ax0;
						y0 = ay0;
						x1 = ax1;
						y1 = ay1;
						return true;
					};
					focus.p2Expected = [focusHost]() -> bool {
						VpMotion::IVectorEngineDirectory* dir =
							static_cast<VpMotion::IVectorEngineDirectory*>(RendererExtension::Query(VpMotion::kVectorEngineQueryId));
						return dir != nullptr && dir->P2PairsActive(focusHost);
					};
					const VpSkeleton::SkeletonMemo::Registration r =
						memo->ReplaceOwnerFill(VpSkeleton::kFocusMap, VpSkeleton::AcquireForm::Cpu, FocusMap::kUnitPath, FocusMap::MakeOwnerFill(focus));
					focusRegistered = r == VpSkeleton::SkeletonMemo::Registration::Registered || r == VpSkeleton::SkeletonMemo::Registration::Replaced;
					focusRegistrationWhy = r == VpSkeleton::SkeletonMemo::Registration::NotOwner ? "not the catalog's owner unit"
						: r == VpSkeleton::SkeletonMemo::Registration::NotInCatalog ? "kFocusMap is not in the product catalog"
						: r == VpSkeleton::SkeletonMemo::Registration::BadDefaults ? "bad default variant"
						: r == VpSkeleton::SkeletonMemo::Registration::AlreadyRegistered ? "already registered" : "";
				}
			}

			// GF-P1 AHEAD-DECL call site (GF-P2b, gate G6 C2): the lane fills' ahead depths follow the configured consumers (external demand
			// included). The graph fingerprint leaves ConsumerDecl::aheadDepth out (a depth is not graph structure), so a change of depth alone
			// keeps the graph: the key below is what decides the rebind, not the graph. BindLane replaces the binding (laneBinds_ moves). The
			// workers call the lane's ahead sinks, which the binder reassigns: they are joined first when running (Begin restarts them).
			// Render thread. True = rebound.
			bool BindConsumers(const std::vector<VpSkeleton::ConsumerDecl>& consumers)
			{
				std::vector<AheadKey> key;
				for (const VpSkeleton::ProductId id : lane.CpuLiveProducts())
				{
					const VpSkeleton::LaneAheadDepth d = VpSkeleton::LaneAheadDepthOf(id, 0, consumers);
					AheadKey k;
					k.id = id;
					k.depth = d.depth;
					k.asked = d.asked;
					k.by = d.by;
					key.push_back(k);
				}
				if (boundWithConsumers && key == boundAheadKey)
					return false;
				if (threads.Running())
					threads.Stop();
				VpSkeleton::BindLaneToMemo(lane, *memo, boundGpuHandleOf, boundLeaseOf, consumers, boundMatchesVariant);
				boundAheadKey = key;
				boundWithConsumers = true;
				return true;
			}
			struct AheadKey
			{
				VpSkeleton::ProductId id = 0;
				uint16_t depth = 0;
				uint16_t asked = 0;
				const char* by = nullptr;
				bool operator==(const AheadKey& o) const { return id == o.id && depth == o.depth && asked == o.asked && by == o.by; }
			};
			// The binding is dropped on the render thread by StopBundle / a rebuild's new bind; this is the safety net (by token: a newer
			// lane's binding is kept). Join worker threads before unbinding so no worker job runs across unbind/teardown.
			~Bundle()
			{
				threads.Stop();
				VpSkeleton::UnbindLaneFromMemo(lane, *memo);
			}

			// The registry for a wiring, the measured source period and the queue frames (0 = the unmeasured defaults). Re-made at each
			// Configure so the record histories follow the period and the queue; the GPU declarations do not depend on either.
			static VpSkeleton::Registry MakeRegistry(const GpuWiring& w, double periodMs, unsigned queueFrames, Dims dims)
			{
				VpSkeleton::Registry reg = VpSkeleton::SkeletonProducts(w.compactGrain, w.compactGrain, periodMs, queueFrames);
				const int blockPx = RegionEvidence::BlockSizeFor(int(dims.height));
				return w.dispatcher != nullptr ? VpLaneProducts::TapFormProducts(reg, blockPx) : reg;
			}

			// One fixed-step GPU lane job (steps = StepsFor of the dims; cost from the dispatcher's measurement, else a
			// conservative figure derived from the declaration's reference ms and the pixel count).
			void AddGpuJob(VpSkeleton::ProductId id, std::unique_ptr<VpLaneProducts::GpuComputeLaneJob>& slot)
			{
				const uint32_t steps = VpLaneProducts::StepsFor(id, dims);
				if (steps == 0 || !registry.Has(id))
					return;
				SkeletonGpuDispatcher* disp = wiring.dispatcher;
				const double refMs = registry.Get(id).refRenderMs;
				const double pixels = double(dims.width) * double(dims.height);
				std::function<double()> predicted = [disp, id, refMs, pixels]() {
					const double derived = refMs * (pixels / VpSkeleton::kReferencePixels) * kGpuPredictSafety;
					const double measured = disp->MeasuredMs(id);
					return measured > derived ? measured : derived;
				};
				slot.reset(new VpLaneProducts::GpuComputeLaneJob(VpLaneProducts::GpuComputeLaneJob::FixedStepsTag(), id, disp,
					std::move(predicted), steps));
				// A product the dispatcher could not allocate (refused: shown) or has not allocated yet declines its lane job
				// instead of failing every chunk (P12 adds its own gate below).
				slot->SetBeginGate([disp, id](const VpSkeleton::LaneJobContext&) { return disp->Available(id); });
				lane.RegisterProducer(slot.get());
			}

			Dims dims;
			uint64_t createdSeq;
			GpuWiring wiring;
			VpSkeleton::Registry registry;   // what the lane (and the dispatcher's Configure) are built on
			// Declared before the lane: they outlive its state (the runner points at them).
			std::atomic<uint64_t> lightPendingAsNone{ 0 };   // P12 gate: a Pending previous frame read as not made (until G6)
			// L-FOCUS: the kFocusMap owner fill's counters (shared with the fill) and its registration result (written once in the
			// constructor body, read by the status): FocusMap::StatusDecision.
			std::shared_ptr<FocusMap::FillConfig::Stats> focusStats = std::make_shared<FocusMap::FillConfig::Stats>();
			bool focusRegistered = false;
			std::string focusRegistrationWhy;
			VpLaneProducts::HalfLumaProducer p1;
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

		// =========================================================================
		// 3. Internal P4, Scene-Verdict, Tap & GPU-Dispatcher Helpers
		// =========================================================================

		namespace
		{
			// U7 v2 (U7-accuracy): the scene sequence judge over the lane's P4 records, under st.sceneMutex. Render thread: ReadOf (a peek,
			// never a compute). Off the render thread (15c-code: the LED look-ahead walk asks SceneOf there) ReadOf would race the lane's
			// render-thread state, so the record comes from the memo, which off the render thread serves the lane's PUBLISHED bytes (Acquire
			// G2 a') and never runs the lane's render-thread compute.
			constexpr uint64_t kScenePrimeFrames = 8;   // frames pushed before `seq` when the tracker starts over (ref 4 + context 3 + 1)
			using SceneSlot = HostState::SceneVerdictSlot;

			bool ReadP4(Bundle& b, uint64_t seq, VpLaneProducts::SourceStatsRecord* out)
			{
				if (seq == 0)
					return false;
				if (b.memo && !b.memo->OnRenderThread())
				{
					// MUST-9: a PEEK of the lane's published bytes through its lease (the binder's copyPublished pattern,
					// SkeletonAcquireLane.h), never the memo's Acquire: a miss here is a normal look-ahead miss, and an Acquire would set
					// the memo's lastCause_ (a false "skeleton acquire p4_source_stats" Fallbacks entry) and count a failure.
					const VpSkeleton::LaneLease lease = b.lane.Lease(VpSkeleton::kP4SourceStats);
					if (!lease.Valid() || lease.bytes == nullptr || lease.bytes->Bytes() != VpLaneProducts::kStatsBytes)
						return false;
					if (lease.indicator != nullptr && lease.indicator->HandedOver())
						return false;
					// W6-CARBON MED-2: retry up to 3 times on PublishedRead::Recycled into a stack temporary so *out
					// is never clobbered with torn bytes across concurrent ring recycle.
					for (int attempt = 0; attempt < 3; ++attempt)
					{
						VpLaneProducts::SourceStatsRecord tmp{};
						bool decoded = false;
						const VpSkeleton::PublishedRead pr = VpSkeleton::ReadPublishedBytes(lease, VpSkeleton::kP4SourceStats, seq,
							VpLaneProducts::kStatsBytes, [&tmp, &decoded](const auto* bytes, size_t n) {   // the P4 stats record's bytes (not a pixel buffer)
								decoded = VpLaneProducts::ReadSourceStats(bytes, n, &tmp);
							});
						if (pr == VpSkeleton::PublishedRead::Copied && decoded)
						{
							*out = tmp;
							return true;
						}
						if (pr != VpSkeleton::PublishedRead::Recycled)
							break;
					}
					if (lease.indicator != nullptr && lease.indicator->HandedOver())
						return false;
					const VpSkeleton::SlotSet* set = lease.table->Find(VpSkeleton::kP4SourceStats);
					if (set == nullptr || VpSkeleton::SlotBlocksCarried(*set, seq))
						return false;
					std::array<uint8_t, VpLaneProducts::kStatsBytes> carried{};
					const auto carriedCache = b.lane.CarriedCpu();
					VpLaneProducts::SourceStatsRecord tmp{};
					if (carriedCache && carriedCache->CopyTo(VpSkeleton::kP4SourceStats, seq,
						carried.data(), carried.size(), lease.indicator)
						&& VpLaneProducts::ReadSourceStats(carried.data(), carried.size(), &tmp))
					{
						*out = tmp;
						return true;
					}
					return false;
				}
				const AnalysisLane::PinnedProductRead pr = b.lane.ReadAndPinOf(VpSkeleton::kP4SourceStats, seq);
				if (pr.read.cpu != nullptr)
					return VpLaneProducts::ReadSourceStats(pr.read.cpu, pr.read.cpuBytes, out);
				// C5-SKREDS: an ahead frame the lane could not make in its slots was made by P4's owner fill in the memo's own spot (the
				// SceneFactsFor Acquire): a PEEK of that publication (SkeletonMemo::CopyPublished: no compute, no cause, nothing counted).
				if (!b.memo)
					return false;
				std::array<uint8_t, VpLaneProducts::kStatsBytes> record{};   // POD1-M7: stack buffer (zero per-frame heap alloc)
				return b.memo->CopyPublished(VpSkeleton::kP4SourceStats, seq, record.data(), record.size())
					&& VpLaneProducts::ReadSourceStats(record.data(), record.size(), out);
			}

			// FNV-1a over the record's histogram, cells and counts: a frame number reused for another picture (a seek) is seen.
			uint64_t RecordPrint(const VpLaneProducts::SourceStatsRecord& r)
			{
				uint64_t h = 1469598103934665603ull;
				const auto mix = [&h](uint32_t v) { h ^= v; h *= 1099511628211ull; };
				for (uint32_t v : r.hist)
					mix(v);
				for (uint32_t v : r.cells)
					mix(v);
				mix(r.gridFound);
				mix(r.pixelCount);
				return h;
			}

			// Extends RecordPrint with scalar luma summary fields used by ClassifyEvents / FoldFadeRun so cached pair-law
			// entries in SceneRunEntry never alias synthetic or rescaled records.
			uint64_t PairRecordPrint(const VpLaneProducts::SourceStatsRecord& r)
			{
				uint64_t h = RecordPrint(r);
				const auto mix = [&h](uint32_t v) { h ^= v; h *= 1099511628211ull; };
				mix(r.mean);
				mix(r.p01);
				mix(r.p99);
				mix(r.rectFound);
				mix(r.rectX0);
				mix(r.rectY0);
				mix(r.rectX1);
				mix(r.rectY1);
				return h;
			}

			VpUnit::CutFadeJudge::FadeRun SceneRunBefore(HostState& st, Bundle& b, uint64_t seq,
				const VpLaneProducts::SourceStatsRecord& prev, bool ahead);

			struct ScenePairResolverCtx
			{
				HostState* st = nullptr;
				Bundle* bundle = nullptr;
				uint64_t seq = 0;
				const VpLaneProducts::EventSignals* seqPairEvents = nullptr;
				bool ahead = false;
			};

			// Single-U7 resolver for CutTracker fade/gridless fallback steps: reuses the caller's already-computed
			// pair events for `seq` or a cached SceneRunEntry (render/ahead ring); on a genuine cache miss (e.g.
			// curSeq == seq + 1 or a re-prime pair), attributes the one U7 ClassifyEvents call to `curSeq` and
			// populates the run ring so a subsequent SceneFactsFor(curSeq) hits the cache instead of recomputing.
			// Lock order: caller holds st.sceneMutex; acquires st.sceneRunMutex (never inverted).
			VpUnit::CutFadeJudge::EventSignals ResolveScenePairEvents(
				void* ctxPtr,
				uint64_t prevSeq,
				const VpUnit::SourceStats::Record& prevRec,
				uint64_t curSeq,
				const VpUnit::SourceStats::Record& curRec)
			{
				const ScenePairResolverCtx* const ctx = static_cast<const ScenePairResolverCtx*>(ctxPtr);
				if (ctx != nullptr && ctx->seqPairEvents != nullptr && curSeq == ctx->seq && prevSeq + 1u == curSeq)
					return *ctx->seqPairEvents;
				if (ctx == nullptr || ctx->st == nullptr)
				{
					const ::ComputeOnce::FrameScope pairScope(static_cast<int64_t>(curSeq), "scene", 3);
					return VpUnit::CutFadeJudge::ClassifyEvents(prevRec, curRec, false, false);
				}
				std::lock_guard<std::mutex> runLock(ctx->st->sceneRunMutex);
				const uint64_t prevPrint = PairRecordPrint(prevRec);
				const uint64_t curPrint = PairRecordPrint(curRec);
				const HostState::SceneRunEntry* const rings[2] = { ctx->st->sceneRuns, ctx->st->sceneRunsAhead };
				for (const HostState::SceneRunEntry* ring : rings)
				{
					const HostState::SceneRunEntry& en = ring[static_cast<size_t>(curSeq % kSceneRunRing)];
					if (en.seq == curSeq && en.hasPair && en.prevPrint == prevPrint && en.curPrint == curPrint)
						return en.rawPairEvents;
				}
				const ::ComputeOnce::FrameScope pairScope(static_cast<int64_t>(curSeq), "scene", 3);
				VpUnit::CutFadeJudge::AlignedPairCache cache;
				const VpLaneProducts::EventSignals rawE =
					VpUnit::CutFadeJudge::ClassifyEvents(prevRec, curRec, false, false, &cache);
				if (prevSeq + 1u == curSeq && ctx->bundle != nullptr)
				{
					const bool storeAhead = ctx->ahead || curSeq > ctx->seq;
					VpUnit::CutFadeJudge::FadeRun run = SceneRunBefore(*ctx->st, *ctx->bundle, curSeq, prevRec, storeAhead);
					double runKeep = 1.0;
					const bool runFade = VpUnit::CutFadeJudge::FoldFadeRun(prevRec, curRec, rawE, run, &runKeep, &cache);
					const double fadeKeep = VpUnit::CutFadeJudge::FrameFadeKeep(prevRec, curRec, rawE.fade, runFade, runKeep);
					VpLaneProducts::EventSignals foldedE = rawE;
					foldedE.fade = runFade || rawE.fade;
					HostState::SceneRunEntry& kept =
						(storeAhead ? ctx->st->sceneRunsAhead : ctx->st->sceneRuns)[static_cast<size_t>(curSeq % kSceneRunRing)];
					if (storeAhead || kept.seq <= curSeq)
					{
						kept.seq = curSeq;
						kept.hasPair = true;
						kept.prevPrint = prevPrint;
						kept.curPrint = curPrint;
						kept.events = foldedE;
						kept.rawPairEvents = rawE;
						kept.fadeKeep = fadeKeep;
						kept.run = run;
					}
				}
				return rawE;
			}

			// Pushes frame `s` into the tracker; the confirmed verdict it returns for the frame before goes into that frame's slot and onto
			// `done` (the caller rewrites those Vp groups in the store).
			void PushScene(HostState& st, uint64_t s, const VpLaneProducts::SourceStatsRecord& r, uint64_t print, std::vector<uint64_t>* done,
				const VpLaneProducts::EventSignals* precomputedPairEvents = nullptr,
				ScenePairResolverCtx* resolverCtx = nullptr)
			{
				const VpUnit::CutFadeJudge::CutVerdict v = st.sceneTracker->Push(
					s, r, precomputedPairEvents,
					resolverCtx != nullptr ? &ResolveScenePairEvents : nullptr,
					resolverCtx);
				if (v.known && !v.gridLaw && !v.partStart)
					st.sceneNoGrid.fetch_add(1, std::memory_order_relaxed);   // shown: "Skeleton scene:" and skeleton_scene_no_grid
				if (v.known)
				{
					SceneSlot& d = st.sceneVerdicts[v.seq % HostState::kSceneVerdicts];
					if (d.used && d.seq == v.seq)
					{
						if (d.provisionalCut && !v.cut)
							st.sceneProvisionalCutWithdrawn.fetch_add(1, std::memory_order_relaxed);
						d.provisionalCut = false;   // counted exactly once, store-on or store-off
						d.v = v;
						if (done)
							done->push_back(v.seq);
					}
				}
				SceneSlot& n = st.sceneVerdicts[s % HostState::kSceneVerdicts];
				const bool samePicture = n.used && n.seq == s && n.print == print;
				n.deliveredOwn = samePicture && n.deliveredOwn;   // the same picture again keeps its delivery
				n.deliveredLate = samePicture && n.deliveredLate;
				n.carriesLate = samePicture && n.carriesLate;
				n.deliveredFadeOwn = samePicture && n.deliveredFadeOwn;
				n.deliveredFadeLate = samePicture && n.deliveredFadeLate;
				n.carriesFadeLate = samePicture && n.carriesFadeLate;
				n.provisionalCut = false;
				n.used = true;
				n.seq = s;
				n.print = print;
				n.v = VpUnit::CutFadeJudge::CutVerdict();
				st.sceneTrackerPrimed = true;
				st.sceneTrackerNewest = s;
				st.sceneTrackerNewestPrint = print;
			}

			// An older frame than the tracker holds (and no kept verdict): judged on a tracker of its own, the renderer's stays where it is.
			VpUnit::CutFadeJudge::CutVerdict JudgeSceneApart(Bundle& b, uint64_t seq,
				const VpLaneProducts::EventSignals* seqPairEvents = nullptr,
				ScenePairResolverCtx* resolverCtx = nullptr)
			{
				std::unique_ptr<VpUnit::CutFadeJudge::CutTracker> t(new VpUnit::CutFadeJudge::CutTracker());
				t->Reset();
				VpUnit::CutFadeJudge::CutVerdict out;
				bool lastWasSeq = false;
				VpLaneProducts::SourceStatsRecord r;
				for (uint64_t s = seq > kScenePrimeFrames ? seq - kScenePrimeFrames : 1; s <= seq + 1; ++s)
				{
					if (!ReadP4(b, s, &r))
						continue;
					const VpUnit::CutFadeJudge::CutVerdict v = t->Push(
						s, r,
						s == seq ? seqPairEvents : nullptr,
						resolverCtx != nullptr ? &ResolveScenePairEvents : nullptr,
						resolverCtx);
					if (v.known && v.seq == seq)
						out = v;
					lastWasSeq = s == seq;
				}
				if (!out.known && lastWasSeq)
					out = t->Provisional(
						resolverCtx != nullptr ? &ResolveScenePairEvents : nullptr,
						resolverCtx);
				return out;
			}

			// The sequence verdict of `seq` (known = false: its record is not readable). Feeds the renderer's tracker up to `seq` (contiguous
			// extension, else a re-prime from seq - 8) and one frame past it when frame seq + 1 is readable, so the verdict is confirmed; else
			// it is provisional (judged without its successor) and counted. `done` gets the frames whose confirmed verdict arrived now.
			// Caller holds st.sceneMutex.
			VpUnit::CutFadeJudge::CutVerdict SceneVerdictLocked(HostState& st, Bundle& b, uint64_t seq, std::vector<uint64_t>* done,
				const VpLaneProducts::EventSignals* seqPairEvents = nullptr, bool ahead = false)
			{
				VpLaneProducts::SourceStatsRecord rec;
				if (!ReadP4(b, seq, &rec))
					return VpUnit::CutFadeJudge::CutVerdict();
				const uint64_t print = RecordPrint(rec);
				SceneSlot& own = st.sceneVerdicts[seq % HostState::kSceneVerdicts];
				const bool ownSame = own.used && own.seq == seq && own.print == print;
				if (ownSame && own.v.known && own.v.confirmed)
					return own.v;   // judged before with the same record
				if (!st.sceneTracker)
					st.sceneTracker.reset(new VpUnit::CutFadeJudge::CutTracker());
				ScenePairResolverCtx resolverCtx;
				resolverCtx.st = &st;
				resolverCtx.bundle = &b;
				resolverCtx.seq = seq;
				resolverCtx.seqPairEvents = seqPairEvents;
				resolverCtx.ahead = ahead;
				bool reprime = true;
				if (st.sceneTrackerPrimed)
				{
					if (seq < st.sceneTrackerNewest)
					{
						if (!(own.used && own.seq == seq))
							return JudgeSceneApart(b, seq, seqPairEvents, &resolverCtx);
						// else: the same frame number holds another record (a seek renumbered): start over at `seq`
					}
					else if (seq - st.sceneTrackerNewest <= kScenePrimeFrames)
					{
						VpLaneProducts::SourceStatsRecord last;
						reprime = !(ReadP4(b, st.sceneTrackerNewest, &last) && RecordPrint(last) == st.sceneTrackerNewestPrint);
					}
				}
				VpLaneProducts::SourceStatsRecord r;
				if (reprime)
				{
					st.sceneTracker->Reset();
					st.sceneTrackerPrimed = false;
					st.sceneReprimes.fetch_add(1, std::memory_order_relaxed);
					for (uint64_t s = seq > kScenePrimeFrames ? seq - kScenePrimeFrames : 1; s < seq; ++s)
						if (ReadP4(b, s, &r))
							PushScene(st, s, r, RecordPrint(r), done, nullptr, &resolverCtx);
				}
				else
				{
					for (uint64_t s = st.sceneTrackerNewest + 1; s < seq; ++s)
						if (ReadP4(b, s, &r))
							PushScene(st, s, r, RecordPrint(r), done, nullptr, &resolverCtx);   // an unreadable frame between ends the part (the tracker's rule)
				}
				if (!st.sceneTrackerPrimed || st.sceneTrackerNewest != seq)
					PushScene(st, seq, rec, print, done, seqPairEvents, &resolverCtx);
				if (ReadP4(b, seq + 1, &r))
					PushScene(st, seq + 1, r, RecordPrint(r), done, nullptr, &resolverCtx);
				SceneSlot& mine = st.sceneVerdicts[seq % HostState::kSceneVerdicts];
				if (mine.used && mine.seq == seq && mine.v.known && mine.v.confirmed)
				{
					st.sceneConfirmed.fetch_add(1, std::memory_order_relaxed);
					return mine.v;
				}
				// seq is the tracker's pending frame (seq + 1 was not readable): judged without its successor.
				const VpUnit::CutFadeJudge::CutVerdict v = st.sceneTracker->Provisional(&ResolveScenePairEvents, &resolverCtx);
				mine.used = true;
				mine.seq = seq;
				mine.print = print;
				mine.v = v;
				mine.provisionalCut = v.cut;
				st.sceneProvisional.fetch_add(1, std::memory_order_relaxed);
				return v;
			}

			// Takes the pending views of `st` and gives the ones that fit `b` to its lane. Any thread (the
			// pending mutex serialises); frames of another size are not analysed (counted as evicted).
			void DrainPending(HostState& st, Bundle& b)
			{
				std::vector<SourceFrameView> take;
				{
					std::lock_guard<std::mutex> lock(st.pendingMutex);
					take.assign(st.pending.begin(), st.pending.end());
					st.pending.clear();
				}
				for (const SourceFrameView& v : take)
				{
					if (v.width == b.dims.width && v.height == b.dims.height)
						b.lane.OnSourceFrame(v);
					else
						st.pendingEvicted.fetch_add(1, std::memory_order_relaxed);
				}
			}

			// The tap sink (frame-analysis worker thread).
			void OnSource(HostState& st, const SourceFrameView& v)
			{
				st.srcW.store(v.width, std::memory_order_relaxed);
				st.srcH.store(v.height, std::memory_order_relaxed);
				st.srcFrames.fetch_add(1, std::memory_order_relaxed);
				std::shared_ptr<Bundle> b = std::atomic_load(&st.bundle);
				if (b && b->dims.width == v.width && b->dims.height == v.height)
				{
					b->lane.OnSourceFrame(v);
					return;
				}
				{
					std::lock_guard<std::mutex> lock(st.pendingMutex);
					st.pending.push_back(v);
					while (st.pending.size() > kPendingViews)
					{
						st.pending.pop_front();
						st.pendingEvicted.fetch_add(1, std::memory_order_relaxed);
					}
				}
				// The render thread may have published the bundle between the two steps: do not strand the view.
				b = std::atomic_load(&st.bundle);
				if (b && b->dims.width == v.width && b->dims.height == v.height)
					DrainPending(st, *b);
			}

			std::string Dimensions(Dims d) { return std::to_string(d.width) + "x" + std::to_string(d.height); }

			// Stops and drops the lane bundle (joins its threads first). Lifecycle / render thread.
			// When preserveCpuCarry is true (live dispatcher mode/storage rebuild with gpuAlive), retains `old` in
			// st.pendingCarryBundle (threads stopped, GPU pointers cleared) so the next Begin() seeds pure CPU carry.
			void StopBundle(HostState& st, bool preserveCpuCarry = false)
			{
				// Snapshot discontinuity done-count BEFORE gen-count (and memo epoch BEFORE removing st.bundle) so both
				// already-in-flight (savedDiscGen != savedDiscDone) and subsequently-started OnQueue / resync-era callbacks are caught.
				const uint64_t savedDiscDone = st.queueDiscontinuityDone.load(std::memory_order_acquire);
				const uint64_t savedDiscGen = st.queueDiscontinuityGen.load(std::memory_order_acquire);
				const std::shared_ptr<Bundle> curBefore = std::atomic_load(&st.bundle);
				const uint64_t savedEpoch = (curBefore && curBefore->memo) ? curBefore->memo->Epoch() : 0u;
				std::shared_ptr<Bundle> old = std::atomic_exchange(&st.bundle, std::shared_ptr<Bundle>());
				const bool canPreserve = preserveCpuCarry && old && old == curBefore && savedDiscGen == savedDiscDone;
				if (old)
				{
					old->threads.Stop();   // joined here first: the workers call the lane's ahead sinks, so nothing may reassign them yet
					st.oldBundleJobsJoined = true;
					// Clear dispatcher lane/P13 pointers BEFORE destroying `old` so dispatcher->m_lane never dangles.
					if (st.dispatcher)
					{
						st.dispatcher->SetLane(nullptr);
						st.dispatcher->SetP13Lookup(nullptr);
					}
					VpSkeleton::UnbindLaneFromMemo(old->lane, *old->memo);   // L-CORE: on the render thread, after the join
					if (canPreserve)
					{
						old->lane.SetGpuDispatcher(nullptr);
						old->wiring.dispatcher = nullptr;
						old->boundGpuHandleOf = {};
						old->boundMatchesVariant = {};
						if (old->job12)
							old->job12->SetBeginGate({});
						st.pendingCarryEpoch.store(savedEpoch, std::memory_order_release);
						st.pendingCarryDiscGen.store(savedDiscGen, std::memory_order_release);
						std::atomic_store(&st.pendingCarryBundle, old);
						std::atomic_thread_fence(std::memory_order_seq_cst);
						if (st.queueDiscontinuityGen.load(std::memory_order_acquire) != savedDiscGen
							|| st.queueDiscontinuityDone.load(std::memory_order_acquire) != savedDiscDone
							|| (old->memo && old->memo->Epoch() != savedEpoch))
						{
							st.pendingCarryEpoch.store(0u, std::memory_order_release);
							st.pendingCarryDiscGen.store(0u, std::memory_order_release);
							if (const std::shared_ptr<Bundle> stale = std::atomic_exchange(&st.pendingCarryBundle, std::shared_ptr<Bundle>()))
								stale->lane.ClearCarried();
						}
					}
					else
					{
						old->lane.ClearCarried();
					}
				}
				if (!canPreserve)
				{
					st.pendingCarryEpoch.store(0u, std::memory_order_release);
					st.pendingCarryDiscGen.store(0u, std::memory_order_release);
					if (const std::shared_ptr<Bundle> stale = std::atomic_exchange(&st.pendingCarryBundle, std::shared_ptr<Bundle>()))
						stale->lane.ClearCarried();
				}
			}

			// Destroys the GPU dispatcher (and everything it allocated). The bundle (whose lane and jobs point at it) goes first.
			void ReleaseDispatcher(HostState& st, bool gpuAlive = true, bool preserveCpuCarry = false)
			{
				if (!st.dispatcher)
				{
					if (!preserveCpuCarry || !gpuAlive)
					{
						st.pendingCarryEpoch.store(0u, std::memory_order_release);
						st.pendingCarryDiscGen.store(0u, std::memory_order_release);
						if (const std::shared_ptr<Bundle> stale = std::atomic_exchange(&st.pendingCarryBundle, std::shared_ptr<Bundle>()))
							stale->lane.ClearCarried();
					}
					return;
				}
				StopBundle(st, preserveCpuCarry && gpuAlive);
				if (gpuAlive)
					st.dispatcher->Release();
				else
					st.dispatcher->Abandon();   // the renderer's device died without GpuReleased: no libplacebo call may touch it
				st.dispatcher.reset();
				st.dispatcherGpu = nullptr;
				st.entranceLiveDriven.store(false, std::memory_order_release);
				st.haveDisplayFacts = false;
			}

			// 70b G5: the dispatcher exists only while the lane is wanted AND mode == on AND a pl_gpu was given. Shadow, Off,
			// the Original pathway and "no render device" never construct one (no GPU call at all). A changed pl_gpu or
			// storage choice rebuilds it (kernels carry the storage) and drops the lane bundle that points at the old one.
			void UpdateDispatcher(HostState& st)
			{
				// 15c-c8 + W23-4p: a CPU-only raised lane (e.g. LED drive) creates no GPU dispatcher; a raising consumer that
				// requests GPU products (P10/P11/P12, e.g. dither_need = auto) raises the dispatcher on demand.
				const bool want = st.settings.lane.mode == LaneSettings::Mode::On && st.gpu != nullptr &&
					(st.laneRaise.empty() || st.raisedWantsGpu);
				const GrainSplit::Storage storage = RequestedStorage(st.settings);
				if (!want)
				{
					const bool gpuAlive = !st.dispatcher || (st.dispatcherGpu == st.gpu);
					ReleaseDispatcher(st, gpuAlive, /*preserveCpuCarry=*/gpuAlive);
					return;
				}
				if (st.dispatcher && st.dispatcherGpu == st.gpu && st.dispatcherStorage == storage)
					return;
				const bool sameDevice = (st.dispatcherGpu == st.gpu);
				ReleaseDispatcher(st, sameDevice, /*preserveCpuCarry=*/sameDevice);   // another pl_gpu: the old device is gone
				std::unique_ptr<SkeletonGpuDispatcher> d(new SkeletonGpuDispatcher(st.gpu));
				DispatchersCreated().fetch_add(1, std::memory_order_relaxed);
				if (!d->Valid())
					return;   // no usable dispatch on this device: shown as "no render device"
				d->BindHost(st.host);
				VpLaneProducts::GrainSplitKernel* grain = new VpLaneProducts::GrainSplitKernel(storage);
				st.dispatcherCompact = grain->Granted() == GrainSplit::Storage::Compact;
				d->AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(grain));
				VpLaneProducts::RegionStatsKernel* region = new VpLaneProducts::RegionStatsKernel();
				region->BindHost(st.host);
				d->AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(region));
				d->AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(new VpLaneProducts::LightLevelKernel()));
				st.dispatcher = std::move(d);
				st.dispatcherGpu = st.gpu;
				st.dispatcherStorage = storage;
			}
		}

		// =========================================================================
		// 4. Scene Cut-Veto Seam & SkeletonModule Construction
		// =========================================================================
		namespace
		{
			// U7-accuracy (owner ruling Q5): vector validity is invalidated at CONFIRMED cuts. The P5a facade asks this through its scene
			// seam (MotionValidity::State::ConfirmedCutReader); the answer is the scene group the skeleton published: confirmed && cutHere (the
			// frame's own verdict, judged with frame seq + 1). A provisional verdict refuses nothing.
			// Vector pairs the veto let through because their frame had no confirmed verdict yet (process-wide, as the seam), and of them
			// the pairs into a frame later CONFIRMED as a cut (vectors across a real cut were used before the verdict: one frame of the
			// one-frame-late law). A small ring of the recent unjudged frames links the two; shown on "Skeleton scene:". Approximate:
			// every ask counts (a frame asked twice counts twice), and a link older than kUnjudgedRing frames is lost. GF-P4 S-2: the asks
			// come from ALL vector readers (PairValidAt / PairServes / PairSpansSlip: the estimate, FlowOf, the de-judder policy, the
			// sigma-delta gate and the dither vector source, SharedMotionSource, EstimateState, the camera link, and the P2 CPU form, whose
			// gap read asks each frame of its span), not only the estimate; the status line says so.
			constexpr size_t kUnjudgedRing = 32;
			std::atomic<uint64_t>& ScenePairsUnjudged() { static std::atomic<uint64_t> n{ 0 }; return n; }
			std::atomic<uint64_t>& ScenePairsAcrossLateCut() { static std::atomic<uint64_t> n{ 0 }; return n; }
			std::atomic<uint64_t>* UnjudgedRing()
			{
				static std::atomic<uint64_t> ring[kUnjudgedRing];   // static storage: zero-initialised (0 = no frame)
				return ring;
			}
			// A frame's verdict was just CONFIRMED as a cut (any thread): counts the pairs into it the veto passed before.
			void NoteConfirmedCut(uint64_t seq)
			{
				if (seq == 0)
					return;
				uint64_t expected = seq;
				if (UnjudgedRing()[seq % kUnjudgedRing].compare_exchange_strong(expected, 0, std::memory_order_acq_rel))
					ScenePairsAcrossLateCut().fetch_add(1, std::memory_order_relaxed);
			}
			bool ConfirmedCutInStore(FrameAnalysis::Store* store, uint64_t seq)
			{
				if (store == nullptr)
					return false;
				FrameAnalysis::Scene s;
				const bool judged = store->PeekScene(seq, s) && s.confirmed;
				if (!judged && store->Enabled())
				{
					ScenePairsUnjudged().fetch_add(1, std::memory_order_relaxed);
					UnjudgedRing()[seq % kUnjudgedRing].store(seq, std::memory_order_release);
				}
				return judged && s.cutHere;
			}
			bool ConfirmedCutAt(uint64_t seq)
			{
				return ConfirmedCutInStore(VpFrameAnalysis::SourceFrameTap::SingleStore(), seq);
			}
			bool ConfirmedCutAtHost(const void* host, uint64_t seq)
			{
				return ConfirmedCutInStore(VpFrameAnalysis::SourceFrameTap::StoreFor(host), seq);
			}
			// Why the cut veto cannot work for renderer `host` (On = it works): its store is off, or only the legacy single-store
			// seam is active with >1 renderer, or no seam is bound. Evaluated as an enum before Refresh()'s `due` check (K#10).
			SceneVetoCode SceneVetoOffCode(const void* host)
			{
				FrameAnalysis::Store* own = VpFrameAnalysis::SourceFrameTap::StoreFor(host);
				if (own == nullptr)
					return SceneVetoCode::On;
				if (!own->Enabled())
					return SceneVetoCode::StoreOff;
				const bool hostSeam = MotionValidity::State::ConfirmedCutHostReader().load(std::memory_order_acquire) == &ConfirmedCutAtHost;
				if (!hostSeam && VpFrameAnalysis::SourceFrameTap::SingleStore() != own)
					return SceneVetoCode::MultiRenderer;
				if (!hostSeam && MotionValidity::State::ConfirmedCutReader().load(std::memory_order_acquire) != &ConfirmedCutAt)
					return SceneVetoCode::SeamUnbound;
				return SceneVetoCode::On;
			}
			const char* SceneVetoOffText(SceneVetoCode code)
			{
				switch (code)
				{
				case SceneVetoCode::StoreOff: return "frame-analysis store off (frame_analysis_store=false, no consumer demand)";
				case SceneVetoCode::MultiRenderer: return "more than one renderer (the scene seam carries no renderer key)";
				case SceneVetoCode::SeamUnbound: return "scene seam not bound to the skeleton";
				case SceneVetoCode::On:
				default: return "";
				}
			}
			// Live skeleton modules: the seam is cleared when the last one goes (it is ours only while one lives).
			std::atomic<int>& SceneSeamUsers()
			{
				static std::atomic<int> users{ 0 };
				return users;
			}
		}

		SkeletonModule::SkeletonModule(Skeleton::ConfigLoader loader, std::function<uint64_t()> nowUs)
			: loader_(std::move(loader)), nowUs_(nowUs ? std::move(nowUs) : std::function<uint64_t()>(SteadyUs))
		{
			// FP3: the frame-role producers of every new lane come from the quality_pattern factory by default.
			SetQualityPatternProducerFactory(QualityPattern::DefaultProducerFactory());
			// P16: the coding evidence hub finds a host's memo through the module's per-renderer memo (L-CORE MemoFor). The token lets
			// the destructor clear only its own installation; the hub calls the lambda under a lock the clear waits on (no call after ~).
			codingProviderToken_ = VpUnit::CodingEvidence::Hub::Instance().SetMemoProvider([this](const void* host) -> std::shared_ptr<VpSkeleton::SkeletonMemo> {
				return MemoFor(host, 0).memo;
			});
			// P16 kCodingEvidence owner fill (CPU per-tile form; lead8/iface-P16.md): the one measure of the source picture's coding, module-wide
			// (installed in every renderer's memo). keepFrames covers the monitor's worker latency (derived, SourceResolutionMonitor).
			RegisterOwnerFill(VpSkeleton::kCodingEvidence, VpSkeleton::AcquireForm::Cpu, VpUnit::CodingEvidence::kUnitPath,
				VpUnit::CodingEvidence::MakeOwnerFill(VpUnit::CodingEvidence::Hub::Instance(),
					static_cast<uint8_t>(SourceResolutionMonitor::Monitor::kLatencyFrames)));
			// G4 / P-09: fused GPU P11+P16 coding-evidence owner fill (cross-publishes with P11, 1 GPU pass in either Acquire order).
			RegisterOwnerFill(VpSkeleton::kCodingEvidence, VpSkeleton::AcquireForm::Gpu, VpUnit::CodingEvidence::kUnitPath,
				VpUnit::CodingEvidence::MakeGpuOwnerFill());
			SceneSeamUsers().fetch_add(1, std::memory_order_acq_rel);
			MotionValidity::State::ConfirmedCutReader().store(&ConfirmedCutAt, std::memory_order_release);
			MotionValidity::State::ConfirmedCutHostReader().store(&ConfirmedCutAtHost, std::memory_order_release);
		}

		constexpr size_t P2LaneFeed::kPendingCap;

		// QKP slice B: the lane lead's min-window over one host's CollectAhead samples (one copy: the lane host and the memo-only host both use it).
		// Any thread, any rate: every call is a timestamped sample of the queue size; the result is the LOWEST size of the last window.
		namespace
		{
			uint8_t LowestLeadSample(std::mutex& m, std::deque<Vpv::Skeleton::HostState::LeadSample>& window, uint64_t now, uint8_t size)
			{
				const uint64_t windowUs = static_cast<uint64_t>(VpSkeleton::kLeadWindowSeconds * 1e6);
				uint8_t lowest = size;
				std::lock_guard<std::mutex> lock(m);
				window.push_back(Vpv::Skeleton::HostState::LeadSample{ now, size });
				while (window.size() > 1 && window.front().us + windowUs < now)
					window.pop_front();
				for (const Vpv::Skeleton::HostState::LeadSample& smp : window)
					lowest = (std::min)(lowest, smp.size);
				return lowest;
			}
		}

		// =========================================================================
		// 5. L-CORE MemoHost, HostRecord, Memo GPU Attach/Detach & ~SkeletonModule
		// =========================================================================
		// (lead8/iface-L-CORE.md s2-s3)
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

		namespace
		{
			// R2: the memo's GPU device follows the renderer's pl_gpu. EVERY caller holds ownerFillsMutex_, taken BEFORE the memo lookup
			// (GpuCreated, GpuReleased / Shutdown, the Reconcile dead-renderer rebuild; T-AR3 / C2-GATE-SHOULD-ADV: one lock context,
			// MemoHostOf runs on any thread) - at the memo's
			// creation. Another pl_gpu at the same address = the old device died (its objects are forgotten, never destroyed).
			void DetachMemoGpu(MemoHost& mh, bool gpuAlive, bool laneGpuDispatcher = false);
			void AttachMemoGpu(MemoHost& mh, const void* gpu)
			{
				if (gpu == nullptr || (mh.gpuDevice && mh.gpuDevice->OwnerGpu() == gpu))
					return;
				if (mh.gpuDevice)
					DetachMemoGpu(mh, false);
				mh.gpuDevice = std::make_shared<OwnerGpuDevice>(static_cast<pl_gpu>(gpu));
				mh.memo->SetGpuDevice(mh.gpuDevice.get());
				// GF-P2b MUST-3 (GV AMEND, attach side; the binder side is GF-P1 d0f2cbee3): a bound lane's binder set the presence from
				// lane dispatcher || device at bind time, and PlanNoLaneGpu skips a lane-bound memo, so a device attached after the bind
				// re-asserts it here (a shadow / raised lane has no dispatcher, yet the device serves the non-view GPU owner fills).
				if (mh.memo->LaneBound())
					mh.memo->SetGpuDispatcherPresent(true);
			}
			// The device goes: the memo stops handing the context out, releases every GPU spot (their textures go back to the device),
			// then the device destroys them (alive) or forgets them (died). `laneGpuDispatcher`: the bound lane has its own GPU dispatcher.
			void DetachMemoGpu(MemoHost& mh, bool gpuAlive, bool laneGpuDispatcher)
			{
				if (!mh.gpuDevice)
				{
					mh.memo->ReleaseGpuSpots();
					return;
				}
				mh.memo->SetGpuDevice(nullptr);
				// GF-P2b MUST-3 (detach side): while a lane is bound the presence is the lane's dispatcher only once the device is gone (the
				// binder's rule, lane dispatcher || device); a memo without a lane is re-planned by PlanNoLaneGpu (pl_gpu known).
				if (mh.memo->LaneBound())
					mh.memo->SetGpuDispatcherPresent(laneGpuDispatcher);
				if (!gpuAlive)
					mh.gpuDevice->Abandon();
				mh.memo->ReleaseGpuSpots();
				if (gpuAlive)
					mh.gpuDevice->Release();
				// Audit S1: what a reader still pins is forgotten (not destroyed through a device that is going): counted and shown.
				const OwnerGpuDevice::Stats left = mh.gpuDevice->GetStats();
				if (left.live != 0)
				{
					mh.memo->NoteGpuForgotten(left.live, left.liveBytes);
					DebugLog::Log("Skeleton: %llu owner GPU texture(s) (%llu bytes) still pinned when the GPU device went: left to its teardown",
						static_cast<unsigned long long>(left.live), static_cast<unsigned long long>(left.liveBytes));
				}
				mh.gpuDevice.reset();
			}
		}

		namespace
		{
			constexpr uint32_t kNoLaneReplanFrames = 240;   // a re-read of the card's free memory without a lane (no per-frame DXGI query)
		}

		SkeletonModule::~SkeletonModule()
		{
			// First, before any member goes: returns only when no provider call into this module is running; a newer module's provider stays.
			VpUnit::CodingEvidence::Hub::Instance().ClearMemoProvider(codingProviderToken_);
			UnregisterOwnerFill(VpSkeleton::kCodingEvidence, VpSkeleton::AcquireForm::Cpu, VpUnit::CodingEvidence::kUnitPath);
			UnregisterOwnerFill(VpSkeleton::kCodingEvidence, VpSkeleton::AcquireForm::Gpu, VpUnit::CodingEvidence::kUnitPath);
			if (SceneSeamUsers().fetch_sub(1, std::memory_order_acq_rel) == 1)
			{
				MotionValidity::State::ConfirmedCutFn ours = &ConfirmedCutAt;
				MotionValidity::State::ConfirmedCutReader().compare_exchange_strong(ours, nullptr, std::memory_order_acq_rel);
				MotionValidity::State::ConfirmedCutForHostFn oursHost = &ConfirmedCutAtHost;
				MotionValidity::State::ConfirmedCutHostReader().compare_exchange_strong(oursHost, nullptr, std::memory_order_acq_rel);
			}
			std::vector<std::shared_ptr<HostRecord>> all;
			records_.ForEach([&all](const void*, const std::shared_ptr<HostRecord>& rec) { all.push_back(rec); });
			for (const std::shared_ptr<HostRecord>& rec : all)
			{
				rec->plGpu.store(nullptr, std::memory_order_release);
				std::atomic_store(&rec->sealObserver, std::shared_ptr<const IExternalDemand::SealObserver>());
				std::atomic_store(&rec->externalLiveFill, std::shared_ptr<const IExternalDemand::ExternalLiveFill>());
				if (const std::shared_ptr<HostState> st = std::atomic_load(&rec->lane))
					Teardown(st, false, false);   // process end: the render device may already be gone
				VpFrameAnalysis::SourceFrameTap::SetStoreDemand(rec->host, false, std::string());
				Resync::ResyncExtension::SetSealDemand(rec->host, false);
				VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(rec->host);
				std::lock_guard<std::mutex> lock(ownerFillsMutex_);
				if (const std::shared_ptr<MemoHost> mh = std::atomic_load(&rec->memo))
					DetachMemoGpu(*mh, false);   // process end: abandon, never touch a dead pl_gpu
			}
		}

		// =========================================================================
		// 6. HostRecord Accessors, Queue-Shape Feeds, MemoHostOf/MemoFor, Owner Fills & Diagnostics
		// =========================================================================
		std::shared_ptr<HostRecord> SkeletonModule::RecordOf(const void* host, bool create) const
		{
			if (!host)
				return nullptr;
			if (std::shared_ptr<HostRecord> rec = records_.Find(host))
				return rec;
			if (!create)
				return nullptr;
			std::lock_guard<std::mutex> lock(recordCreateMutex_);
			if (std::shared_ptr<HostRecord> rec = records_.Find(host))
				return rec;
			std::shared_ptr<HostRecord> made = std::make_shared<HostRecord>(host);
			made->queueBits.store(queueBits_.load(std::memory_order_acquire), std::memory_order_release);
			if (records_.Put(host, made))
				return made;
			return records_.Find(host);
		}

		std::shared_ptr<HostState> SkeletonModule::LaneStateOf(const void* host) const
		{
			const std::shared_ptr<HostRecord> rec = records_.Find(host);
			return rec ? std::atomic_load(&rec->lane) : nullptr;
		}

		std::shared_ptr<MemoHost> SkeletonModule::MemoEntryOf(const void* host) const
		{
			const std::shared_ptr<HostRecord> rec = records_.Find(host);
			return rec ? std::atomic_load(&rec->memo) : nullptr;
		}

		void* SkeletonModule::D3d11DeviceOf(const void* host) const
		{
			const std::shared_ptr<HostRecord> rec = records_.Find(host);
			return rec ? rec->d3d11Device.load(std::memory_order_acquire) : nullptr;
		}

		bool SkeletonModule::Active(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			return st && st->active.load(std::memory_order_acquire);
		}
		std::string SkeletonModule::QualityPatternStatusOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			if (!st)
				return std::string();
			const std::shared_ptr<Bundle> b = std::atomic_load(&st->bundle);
			if (!b)
				return std::string();
			std::string out;
			for (const std::unique_ptr<VpSkeleton::ILaneProducer>* p : { &b->qualityP15, &b->qualityP15c })
				if (const QualityPattern::QualityPatternProducer* q = dynamic_cast<const QualityPattern::QualityPatternProducer*>(p->get()))
				{
					const std::string line = q->StatusLine();
					if (!line.empty())
						out += (out.empty() ? "" : "; ") + line;
				}
			return out;
		}
		// FP4: any-thread read of the host's face.mask demand via atomic release/acquire snapshot updated in Reconcile / Teardown.
		bool SkeletonModule::FaceMaskWantedOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			return st && st->faceWanted.load(std::memory_order_acquire);
		}
		bool SkeletonModule::TapRegistered(const void* host) const { return VpFrameAnalysis::SourceFrameTap::Wants(host); }
		std::shared_ptr<const VpSkeleton::Graph> SkeletonModule::LaneGraphOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			const std::shared_ptr<Bundle> b = st ? std::atomic_load(&st->bundle) : nullptr;
			const std::shared_ptr<VpSkeleton::LaneState> ls = b ? b->lane.State() : nullptr;
			if (!ls || !ls->graph.valid)
				return nullptr;
			return std::shared_ptr<const VpSkeleton::Graph>(ls, &ls->graph);   // aliasing: the graph lives as long as its lane state
		}
		size_t SkeletonModule::HostStates() const
		{
			size_t n = 0;
			records_.ForEach([&n](const void*, const std::shared_ptr<HostRecord>& rec) {
				if (std::atomic_load(&rec->lane) != nullptr)
					++n;
			});
			return n;
		}
		AnalysisLane* SkeletonModule::LaneOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			const std::shared_ptr<Bundle> b = st ? std::atomic_load(&st->bundle) : nullptr;
			return b ? &b->lane : nullptr;
		}
		VpSkeleton::SkeletonMemo* SkeletonModule::MemoOf(const void* host) const
		{
			return MemoHostOf(host, false).get();
		}

		void SkeletonModule::RecordRenderTid(const void* host)
		{
			if (!host)
				return;
			if (const std::shared_ptr<HostRecord> rec = RecordOf(host, true))
				rec->renderTid.store(static_cast<uint32_t>(GetCurrentThreadId()), std::memory_order_release);
		}

		uint32_t SkeletonModule::RenderTidOf(const void* host) const
		{
			if (const std::shared_ptr<HostRecord> rec = records_.Find(host))
				return rec->renderTid.load(std::memory_order_acquire);
			return 0u;
		}

		void SkeletonModule::DrainPendingReconcile(const void* host)
		{
			if (!host)
				return;
			const std::shared_ptr<HostRecord> rec = records_.Find(host);
			if (!rec || !rec->pendingReconcileFlag.load(std::memory_order_acquire))
				return;
			HostRecord::PendingSettingsReconcile pending;
			{
				std::lock_guard<std::mutex> lock(rec->pendingReconcileMutex);
				if (!rec->pendingReconcile.pending)
				{
					rec->pendingReconcileFlag.store(false, std::memory_order_release);
					return;
				}
				pending = std::move(rec->pendingReconcile);
				rec->pendingReconcile = HostRecord::PendingSettingsReconcile();
				rec->pendingReconcileFlag.store(false, std::memory_order_release);
			}
			Reconcile(host, pending.originalFlag, true,
				pending.hasApplied ? &pending.applied : nullptr, pending.refreshFile);
			PublishLookAheadWalk(host, pending.lookAheadWalk);
		}

		void SkeletonModule::OnOriginalPathwayRenderDrain(const void* host)
		{
			if (!host)
				return;
			RecordRenderTid(host);
			DrainPendingReconcile(host);
		}

		void SkeletonModule::MergeAtomicBits(std::atomic<uint64_t>& bits, const std::function<void(QueueShape&)>& set)
		{
			uint64_t cur = bits.load(std::memory_order_relaxed);
			for (;;)
			{
				QueueShape q = Unpack(cur);
				set(q);
				const uint64_t next = Pack(q);
				if (next == cur || bits.compare_exchange_weak(cur, next, std::memory_order_release, std::memory_order_relaxed))
					break;
			}
		}

		uint64_t SkeletonModule::QueueBitsOf(const void* host) const
		{
			if (const std::shared_ptr<HostRecord> rec = records_.Find(host))
				return rec->queueBits.load(std::memory_order_acquire);
			return queueBits_.load(std::memory_order_acquire);
		}

		void SkeletonModule::MergeHostQueue(const void* host, const std::function<void(QueueShape&)>& set)
		{
			if (!host)
				return;
			if (const std::shared_ptr<HostRecord> rec = RecordOf(host, true))
				MergeAtomicBits(rec->queueBits, set);
		}

		void SkeletonModule::MergeAllQueues(const std::function<void(QueueShape&)>& set)
		{
			std::lock_guard<std::mutex> lock(recordCreateMutex_);
			MergeAtomicBits(queueBits_, set);
			records_.ForEach([&set](const void*, const std::shared_ptr<HostRecord>& rec) { MergeAtomicBits(rec->queueBits, set); });
		}

		void SkeletonModule::PublishQueue(const QueueShape& q)
		{
			const uint64_t bits = Pack(q);
			std::lock_guard<std::mutex> lock(recordCreateMutex_);
			queueBits_.store(bits, std::memory_order_release);
			records_.ForEach([bits](const void*, const std::shared_ptr<HostRecord>& rec) { rec->queueBits.store(bits, std::memory_order_release); });
		}

		void SkeletonModule::PublishQueue(const void* host, const QueueShape& q)
		{
			if (!host)
				return;
			const uint64_t bits = Pack(q);
			if (const std::shared_ptr<HostRecord> rec = RecordOf(host, true))
				rec->queueBits.store(bits, std::memory_order_release);
		}

		SkeletonModule::QueueShape SkeletonModule::CurrentQueue() const
		{
			uint64_t soleLaneBits = 0, soleMemoBits = 0, soleAnyBits = 0;
			size_t laneCount = 0, memoCount = 0, anyCount = 0;
			records_.ForEach([&](const void*, const std::shared_ptr<HostRecord>& rec) {
				const uint64_t bits = rec->queueBits.load(std::memory_order_acquire);
				soleAnyBits = bits;
				++anyCount;
				if (std::atomic_load(&rec->lane) != nullptr)
				{
					soleLaneBits = bits;
					++laneCount;
				}
				if (std::atomic_load(&rec->memo) != nullptr)
				{
					soleMemoBits = bits;
					++memoCount;
				}
			});
			if (laneCount == 1)
				return Unpack(soleLaneBits);
			if (laneCount == 0)
			{
				if (memoCount == 1)
					return Unpack(soleMemoBits);
				if (memoCount == 0 && anyCount == 1)
					return Unpack(soleAnyBits);
			}
			return Unpack(queueBits_.load(std::memory_order_acquire));
		}

		SkeletonModule::QueueShape SkeletonModule::CurrentQueue(const void* host) const
		{
			return Unpack(QueueBitsOf(host));
		}

		void SkeletonModule::PublishLookAheadWalk(double frames)
		{
			const unsigned w = frames > 0.0 ? (frames < 65535.0 ? unsigned(frames) : 65535u) : 0u;   // NaN and negatives: 0
			MergeAllQueues([w](QueueShape& q) { q.lookAheadWalk = uint16_t(w); q.wired = uint8_t(q.wired | QueueShape::kLookAhead); });
		}

		void SkeletonModule::PublishLookAheadWalk(const void* host, double frames)
		{
			const unsigned w = frames > 0.0 ? (frames < 65535.0 ? unsigned(frames) : 65535u) : 0u;   // NaN and negatives: 0
			MergeHostQueue(host, [w](QueueShape& q) { q.lookAheadWalk = uint16_t(w); q.wired = uint8_t(q.wired | QueueShape::kLookAhead); });
		}

		void SkeletonModule::PublishRenderAhead(double frames)
		{
			const unsigned r = frames > 0.0 ? (frames < 255.0 ? unsigned(std::ceil(frames - 1e-9)) : 255u) : 0u;   // NaN and negatives: 0
			MergeAllQueues([r](QueueShape& q) { q.renderAhead = uint8_t(r); q.wired = uint8_t(q.wired | QueueShape::kRenderAhead); });
		}

		void SkeletonModule::PublishRenderAhead(const void* host, double frames)
		{
			const unsigned r = frames > 0.0 ? (frames < 255.0 ? unsigned(std::ceil(frames - 1e-9)) : 255u) : 0u;   // NaN and negatives: 0
			MergeHostQueue(host, [r](QueueShape& q) { q.renderAhead = uint8_t(r); q.wired = uint8_t(q.wired | QueueShape::kRenderAhead); });
		}

		void SkeletonModule::PublishLaneLead(double frames)
		{
			const unsigned l = frames > 0.0 ? (frames < 255.0 ? unsigned(frames) : 255u) : 0u;
			MergeAllQueues([l](QueueShape& q) { q.laneLead = uint8_t(l); q.wired = uint8_t(q.wired | QueueShape::kLaneLead); });
		}

		void SkeletonModule::PublishLaneLead(const void* host, double frames)
		{
			const unsigned l = frames > 0.0 ? (frames < 255.0 ? unsigned(frames) : 255u) : 0u;
			MergeHostQueue(host, [l](QueueShape& q) { q.laneLead = uint8_t(l); q.wired = uint8_t(q.wired | QueueShape::kLaneLead); });
		}

		void SkeletonModule::UnpublishRenderAhead()
		{
			MergeAllQueues([](QueueShape& q) { q.renderAhead = 0; q.wired = uint8_t(q.wired & ~QueueShape::kRenderAhead); });
		}

		void SkeletonModule::UnpublishRenderAhead(const void* host)
		{
			MergeHostQueue(host, [](QueueShape& q) { q.renderAhead = 0; q.wired = uint8_t(q.wired & ~QueueShape::kRenderAhead); });
		}

		void SkeletonModule::SetQueueForTesting(QueueShape q)
		{
			q.wired = QueueShape::kAll;
			PublishQueue(q);
		}

		void SkeletonModule::SetQueueForTesting(const void* host, QueueShape q)
		{
			q.wired = QueueShape::kAll;
			PublishQueue(host, q);
		}

		void SkeletonModule::PlanNoLaneGpu(const void* host)
		{
			// FIX3-D7: strictly per-host render-thread-only (never calls QueryCard or mutates MemoHost planning fields off-thread).
			const std::shared_ptr<HostRecord> rec = records_.Find(host);
			if (!rec)
				return;
			const uint32_t rtid = rec->renderTid.load(std::memory_order_acquire);
			if (rtid == 0u || static_cast<uint32_t>(GetCurrentThreadId()) != rtid)
				return;
			const std::shared_ptr<MemoHost> mh = std::atomic_load(&rec->memo);
			if (!mh || mh->memo->LaneBound())
				return;   // a bound lane plans the memo (its scratch-arena grant, Configure)
			VpSkeleton::SkeletonMemo& memo = *mh->memo;
			const void* const gpu = rec->plGpu.load(std::memory_order_acquire);
			const bool gpuPresent = gpu != nullptr;
			// QKP B (amendment M6): one level per ahead-ladder step; CB-C-5: into the host's reused buffer, with the memo's need version.
			const uint64_t needVersion = memo.GpuNeedLevelsInto(mh->needLevels);
			const std::vector<uint64_t>& levels = mh->needLevels;
			const uint64_t need = levels.empty() ? 0u : levels.front();
			const uint64_t vramVersion = VpSkeleton::VramUsers::Instance().Version();
			const uint64_t binds = memo.LaneBinds();
			++mh->framesSincePlan;
			if (mh->planned && mh->plannedGpuPresent == gpuPresent && mh->plannedNeedVersion == needVersion && mh->plannedNeed == need
				&& mh->plannedVramVersion == vramVersion && mh->plannedBinds == binds
				&& mh->framesSincePlan < kNoLaneReplanFrames)
				return;
			noLanePlanRecomputes_.fetch_add(1, std::memory_order_relaxed);
			mh->planned = true;
			mh->plannedGpuPresent = gpuPresent;
			mh->plannedNeed = need;
			mh->plannedNeedVersion = needVersion;
			mh->plannedVramVersion = vramVersion;
			mh->plannedBinds = binds;
			mh->framesSincePlan = 0;
			// FIX3-D7: AttachMemoGpu strictly BEFORE SetGpuDispatcherPresent(true), and release ownerFillsMutex_
			// BEFORE QueryCard (zero mutex held across DXGI calls).
			if (gpuPresent && !memo.HasGpuDevice())
			{
				std::lock_guard<std::mutex> lock(ownerFillsMutex_);
				AttachMemoGpu(*mh, gpu);
			}
			// The render GPU is the "dispatcher" of a no-lane GPU fill (FrameMemo::gpu): present while the renderer's pl_gpu is known.
			memo.SetGpuDispatcherPresent(gpuPresent);
			CardProfile card;
			std::string why;
			if (cardOverride_)
				card = card_;
			const bool known = need != 0 && (cardOverride_ || QueryCard(rec->d3d11Device.load(std::memory_order_acquire), card, why));
			mh->cardWhy = known || need == 0 ? std::string() : why;
			mh->grant = VpSkeleton::PlanMemoGpuGrantLevels(card, known, VpSkeleton::VramUsers::Instance().Take().heldBytes, levels, memo.GpuBytes());
			memo.SetGpuBudget(mh->grant.granted, mh->grant.bytes);
			// The interim ahead plan (S-A / S-B only; S-C needs the delay budget feed): the first ladder step that fits the grant. Planning
			// only: it constrains the NEXT acquires (NotPlannedAhead), never evicts what is attached.
			VpSkeleton::AheadNeed an = memo.MakeAheadNeed(memo.Window());
			an.grantBytes = mh->grant.granted ? mh->grant.bytes : 0u;
			memo.SetAheadPlan(VpSkeleton::PlanAheadLadder(an));
		}

		namespace
		{
			// The product names of a memo made before any lane (the plain registry: the tokens do not depend on the period or queue).
			const VpSkeleton::Registry& NameRegistry()
			{
				static const VpSkeleton::Registry reg = VpSkeleton::SkeletonProducts(false, false, 0.0, 0);
				return reg;
			}
		}

		std::shared_ptr<VpSkeleton::SkeletonMemo> SkeletonModule::MemoHostOf(const void* host, bool create) const
		{
			if (!host)
				return nullptr;
			if (const std::shared_ptr<MemoHost> m = MemoEntryOf(host))
				return m->memo;
			if (!create)
				return nullptr;
			// Never in the Original pathway (no VP-V state: Original == Bill, zero cost). GF-P2b S1 / C5-SKREDS: the renderer's own word as
			// this module recorded it at SettingsApplied (NotePathway) counts too. The hub records the pathway only AFTER its SettingsApplied
			// fan-out, so between this module's Reconcile (which removed the memo host) and that record, a MemoFor (a later module's
			// SettingsApplied handler, another thread) would otherwise make a new memo for an Original renderer.
			if (Hub::ExtensionHub::Instance().OriginalPathway(host) || RecordedPathway(host) == 1)
				return nullptr;
			// L-CORE M3: made and published UNDER the registration lock, so a RegisterOwnerFill running at the same time either sees this
			// memo in the table (and installs into it) or ran before the copy below (and is in it): never neither. A second thread making the
			// same host's memo finds the first one here.
			std::lock_guard<std::mutex> lock(ownerFillsMutex_);
			// S1 P-L1: re-check Original pathway under ownerFillsMutex_ to close TOCTOU vs Reconcile live Original switch.
			if (Hub::ExtensionHub::Instance().OriginalPathway(host) || RecordedPathway(host) == 1)
				return nullptr;
			const std::shared_ptr<HostRecord> rec = RecordOf(host, true);
			if (!rec)
				return nullptr;          // the table is full (sixteen renderers): no memo, the caller's "unavailable" shows it
			if (const std::shared_ptr<MemoHost> m = std::atomic_load(&rec->memo))
				return m->memo;
			std::shared_ptr<MemoHost> made = std::make_shared<MemoHost>(host);
			VpSkeleton::SkeletonMemo& memo = *made->memo;
			memo.SetHost(host);
			memo.SetNames(&NameRegistry());
			// GPU retire: memo spots are owner-made pl_tex objects on the D3D11 backend, whose destruction with reads still queued is
			// safe (the runtime keeps a resource alive until the GPU is done with it), so a noted read never holds a spot (G0 S4).
			memo.SetFenceCompleted([]() { return ~uint64_t(0); });
			for (const auto& kv : ownerFills_)
				memo.RegisterOwnerFill(kv.first.first, kv.first.second, kv.second.first, kv.second.second);
			AttachMemoGpu(*made, rec->plGpu.load(std::memory_order_acquire));   // R2: the sanctioned GPU context's device, when the pl_gpu is known
			std::atomic_store(&rec->memo, made);
			return made->memo;
		}

		FrameMemo SkeletonModule::MemoFor(const void* host, uint64_t seq)
		{
			const std::shared_ptr<HostRecord> rec = records_.Find(host);
			if (const std::shared_ptr<MemoHost> mhq = rec ? std::atomic_load(&rec->memo) : nullptr)
				if (mhq->memo && mhq->memo->IsDropped(seq))
					return FrameMemo();
			FrameMemo fm;
			fm.memo = MemoHostOf(host, true);
			if (!fm.memo)
				return FrameMemo();
			fm.host = host;
			fm.seq = seq;
			const Hub::CurrentFrame cur = Hub::CurrentFrameOf(host);
			if (cur.Valid() && cur.seq == static_cast<int64_t>(seq) && cur.nextSeq >= 0)
			{
				fm.nextSeq = static_cast<uint64_t>(cur.nextSeq);
				fm.haveNext = true;
			}
			const std::shared_ptr<HostRecord> recAfter = rec ? rec : records_.Find(host);
			fm.gpu = recAfter ? recAfter->plGpu.load(std::memory_order_acquire) : nullptr;
			// FIX3-D7: lazily created no-lane memo on frame 1 plans GPU presence/grant strictly on this host's render thread
			// (never off-thread on producer/worker threads, and zero mutex held across QueryCard inside PlanNoLaneGpu).
			const uint32_t rtid = recAfter ? recAfter->renderTid.load(std::memory_order_acquire) : 0u;
			const bool onRenderThread = rtid != 0u && static_cast<uint32_t>(GetCurrentThreadId()) == rtid;
			// CORE-7: an undeclared memo treats no thread as the render thread (GPU / renderThreadOnly forms are WrongThread). The frame-1 GPU
			// grant here runs before the first Begin declares it, so declare it now, but only from the thread GpuCreated recorded as the
			// render thread (FIX3-D7): every other thread stays undeclared-or-foreign and keeps getting WrongThread.
			if (onRenderThread)
				fm.memo->SetRenderThread(std::this_thread::get_id());
			if (!fm.memo->LaneBound() && onRenderThread)
				PlanNoLaneGpu(host);
			return fm;
		}

		VpSkeleton::SkeletonMemo::Registration SkeletonModule::RegisterOwnerFill(VpSkeleton::ProductId id, VpSkeleton::AcquireForm form,
			const std::string& unit, VpSkeleton::OwnerFill fill)
		{
			using Reg = VpSkeleton::SkeletonMemo::Registration;
			const std::string owner = VpSkeleton::SkeletonMemo::OwnerUnitOf(id);
			if (owner.empty())
				return Reg::NotInCatalog;
			if (unit != owner)
				return Reg::NotOwner;
			if (fill.defaults.stage != 0)
				return Reg::BadDefaults;
			std::vector<std::pair<const void*, std::shared_ptr<MemoHost>>> memos;
			{
				std::lock_guard<std::mutex> lock(ownerFillsMutex_);
				const auto key = std::make_pair(id, form);
				if (ownerFills_.count(key) != 0)
					return Reg::AlreadyRegistered;
				ownerFills_[key] = std::make_pair(unit, fill);
				records_.ForEach([&memos](const void* h, const std::shared_ptr<HostRecord>& rec) {
					if (const std::shared_ptr<MemoHost> m = std::atomic_load(&rec->memo))
						memos.emplace_back(h, m);
				});
			}
			const uint32_t curTid = static_cast<uint32_t>(GetCurrentThreadId());
			for (const auto& hm : memos)
			{
				hm.second->memo->RegisterOwnerFill(id, form, unit, fill);
				// D3 / FIX3-D6 / FIX3-D7: refresh window_.aheadCompute immediately on frame 1 when a new ahead-demanding owner fill
				// registers on this host's render thread after Begin sealed frame 1, before ahead Acquire calls arrive.
				const uint32_t rtid = RenderTidOf(hm.first);
				if (fill.aheadDepth > 0 && rtid != 0u && curTid == rtid && hm.second->memo->Seals() > 0)
					DeriveMemoWindow(hm.first, hm.second, hm.second->memo->Window().current, LaneStateOf(hm.first), false);
			}
			return Reg::Registered;
		}

		VpSkeleton::SkeletonMemo::Registration SkeletonModule::ReplaceOwnerFill(VpSkeleton::ProductId id, VpSkeleton::AcquireForm form,
			const std::string& unit, VpSkeleton::OwnerFill fill)
		{
			using Reg = VpSkeleton::SkeletonMemo::Registration;
			const std::string owner = VpSkeleton::SkeletonMemo::OwnerUnitOf(id);
			if (owner.empty())
				return Reg::NotInCatalog;
			if (unit != owner)
				return Reg::NotOwner;
			if (fill.defaults.stage != 0)
				return Reg::BadDefaults;
			bool had = false;
			std::vector<std::pair<const void*, std::shared_ptr<MemoHost>>> memos;
			{
				std::lock_guard<std::mutex> lock(ownerFillsMutex_);
				const auto key = std::make_pair(id, form);
				had = ownerFills_.count(key) != 0;
				ownerFills_[key] = std::make_pair(unit, fill);
				records_.ForEach([&memos](const void* h, const std::shared_ptr<HostRecord>& rec) {
					if (const std::shared_ptr<MemoHost> m = std::atomic_load(&rec->memo))
						memos.emplace_back(h, m);
				});
			}
			const uint32_t curTid = static_cast<uint32_t>(GetCurrentThreadId());
			for (const auto& hm : memos)
			{
				hm.second->memo->ReplaceOwnerFill(id, form, unit, fill);
				const uint32_t rtid = RenderTidOf(hm.first);
				if (fill.aheadDepth > 0 && rtid != 0u && curTid == rtid && hm.second->memo->Seals() > 0)
					DeriveMemoWindow(hm.first, hm.second, hm.second->memo->Window().current, LaneStateOf(hm.first), false);
			}
			return had ? Reg::Replaced : Reg::Registered;
		}

		bool SkeletonModule::UnregisterOwnerFill(VpSkeleton::ProductId id, VpSkeleton::AcquireForm form, const std::string& unit)
		{
			std::vector<std::shared_ptr<VpSkeleton::SkeletonMemo>> memos;
			{
				std::lock_guard<std::mutex> lock(ownerFillsMutex_);
				const auto it = ownerFills_.find(std::make_pair(id, form));
				if (it == ownerFills_.end() || it->second.first != unit)
					return false;
				ownerFills_.erase(it);
				records_.ForEach([&memos](const void*, const std::shared_ptr<HostRecord>& rec) {
					if (const std::shared_ptr<MemoHost> m = std::atomic_load(&rec->memo))
						memos.push_back(m->memo);
				});
			}
			for (const std::shared_ptr<VpSkeleton::SkeletonMemo>& m : memos)
				m->UnregisterOwnerFill(id, form, unit);
			return true;
		}

		size_t SkeletonModule::OwnerFillsRegistered() const
		{
			std::lock_guard<std::mutex> lock(ownerFillsMutex_);
			return ownerFills_.size();
		}
		VpSkeleton::SpareHost* SkeletonModule::SpareOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			return st ? &st->spare : nullptr;
		}
		void SkeletonModule::SetTdDeclaredSliceMs(const void* host, double sliceMs, uint8_t tdFullTier)
		{
			if (const std::shared_ptr<HostState> st = LaneStateOf(host))
			{
				const double cleanSlice = (std::isfinite(sliceMs) && sliceMs > 0.0) ? sliceMs : 0.0;
				st->budgetFeed.SetDeclaredSliceMs(cleanSlice);
				st->tdFullTier = tdFullTier;
				const VpSkeleton::SlotBudget b = st->budgetFeed.Budget();
				if (b.measured)
					st->spare.SetBudget(b.budgetMs, cleanSlice);
			}
		}
		bool SkeletonModule::SlotBudgetSnapshotOf(const void* host, double& periodMs, double& renderMs,
			double& budgetMs, bool& measured) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			if (!st)
				return false;
			const VpSkeleton::SlotBudget b = st->budgetFeed.Budget();
			periodMs = b.periodMs;
			renderMs = b.renderMs;
			budgetMs = b.budgetMs;
			measured = b.measured;
			return true;
		}
		bool SkeletonModule::LastFrameRenderMsOf(const void* host, double& lastRenderMs) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			if (!st)
				return false;
			const double ms = st->budgetFeed.LastFrameRenderMs();
			if (!(ms > 0.0))
				return false;
			lastRenderMs = ms;
			return true;
		}
		const VpSkeleton::OverloadState* SkeletonModule::OverloadStateOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			return st ? &st->overload.State() : nullptr;
		}
		VpSkeleton::OverloadArbiter* SkeletonModule::OverloadArbiterOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			return st ? &st->overload : nullptr;
		}
		void SkeletonModule::SetTdFullTier(const void* host, uint8_t fullTier)
		{
			if (const std::shared_ptr<HostState> st = LaneStateOf(host))
				st->tdFullTier = fullTier;
		}
		std::string SkeletonModule::OverloadFillNoticeOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			return st ? st->lastOverloadFillNotice : std::string();
		}
		VpSkeleton::LaneLease SkeletonModule::LeaseFor(const void* host, VpSkeleton::ProductId product)
		{
			// The bundle is held for the call only; the lease holds the lane state itself (SK-W lease rules).
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			const std::shared_ptr<Bundle> b = st ? std::atomic_load(&st->bundle) : nullptr;
			if (!b)
				return VpSkeleton::LaneLease();
			VpSkeleton::LaneLease l = b->lane.Lease(product);
			if (!l.table || !l.table->Find(product))
				return VpSkeleton::LaneLease();   // the graph does not hold the product (no external demand for it)
			return l;
		}
		Dims SkeletonModule::DimsOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			const std::shared_ptr<Bundle> b = st ? std::atomic_load(&st->bundle) : nullptr;
			return b ? b->dims : Dims{ 0, 0 };
		}
		bool SkeletonModule::WorkersRunning(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			const std::shared_ptr<Bundle> b = st ? std::atomic_load(&st->bundle) : nullptr;
			return b && b->threads.Running();
		}
		void SkeletonModule::SetRegulatorGate(RegulatorGate gate)
		{
			const bool act = gate == RegulatorGate::Act;
			regulatorGate_.store(act, std::memory_order_release);
			records_.ForEach([act](const void*, const std::shared_ptr<HostRecord>& rec) {
				if (const std::shared_ptr<HostState> st = std::atomic_load(&rec->lane))
					if (const std::shared_ptr<Bundle> b = std::atomic_load(&st->bundle))
						b->lane.SetRegulatorSheddingEnabled(act);
			});
		}
		SkeletonModule::TimingFeed SkeletonModule::TimingFeedOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			return st ? st->timing : TimingFeed();
		}
		bool SkeletonModule::NoteRenderOnlyMs(const void* host, uint64_t seq, double renderOnlyMs)
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			const std::shared_ptr<Bundle> b = st ? std::atomic_load(&st->bundle) : nullptr;
			if (!b || !std::isfinite(st->periodMs) || !(st->periodMs > 0.0) || !std::isfinite(renderOnlyMs) || !(renderOnlyMs >= 0.0))
				return false;
			++st->timing.noted;   // B4 S2: recorded in both gates
			st->timing.notedMsSum += renderOnlyMs;
			st->timing.lastNotedMs = renderOnlyMs;
			if (GetRegulatorGate() != RegulatorGate::Act)
				return true;   // observe only: the regulator is not fed, nothing is shed
			b->lane.OnFrameTiming(seq, st->periodMs - renderOnlyMs, renderOnlyMs, renderOnlyMs > st->periodMs);
			++st->timing.fed;
			st->timing.measured = true;
			return true;
		}
		uint64_t SkeletonModule::VramPendingFreeOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			return st ? st->vramShortfall : 0u;
		}
		SkeletonModule::QueueInUse SkeletonModule::QueueInUseOf(const void* host) const
		{
			QueueInUse out;
			if (const std::shared_ptr<HostState> st = LaneStateOf(host))
			{
				out.fed = st->queueFed;
				out.used = st->queueUsed;
				out.leadPeak = st->leadPeak;
				out.starveEvents = st->starveEvents;
			}
			return out;
		}
		unsigned long long SkeletonModule::ContainedFaults() { return Faults().load(std::memory_order_relaxed); }
		const SkeletonGpuDispatcher* SkeletonModule::GpuDispatcherFor(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			return st ? st->dispatcher.get() : nullptr;
		}
		const void* SkeletonModule::MemoDeviceGpuForTesting(const void* host) const
		{
			const std::shared_ptr<MemoHost> mh = MemoEntryOf(host);
			if (!mh)
				return nullptr;
			std::lock_guard<std::mutex> lock(ownerFillsMutex_);   // as the attach / detach sites
			return mh->gpuDevice ? mh->gpuDevice->OwnerGpu() : nullptr;
		}
		unsigned long long SkeletonModule::GpuDispatchersCreated() { return DispatchersCreated().load(std::memory_order_relaxed); }

		// =========================================================================
		// 7. Render-Thread Lifecycle, Reconcile & Teardown
		// =========================================================================
		void SkeletonModule::OnLifecycle(RE::LifecycleFacts& f)
		{
			if (!f.host && f.kind != RE::Lifecycle::Shutdown)
				return;
			switch (f.kind)
			{
			case RE::Lifecycle::GpuCreated:
				RecordRenderTid(f.host);
				// Audit S3: a memo device still attached at GpuCreated belongs to a renderer that never sent GpuReleased (a dead device,
				// whatever the new pl_gpu's address): abandoned before the new one is known, so a same-address pl_gpu is never mistaken
				// for it (its pl_dispatch is forgotten, not reused). Covers a memo-only host too (no lane state).
				{
					bool laneGpuDispatcher = false;   // GF-P2b MUST-3: the presence a bound lane keeps once the device is gone
					if (const std::shared_ptr<HostState> hs = LaneStateOf(f.host))
						if (const std::shared_ptr<Bundle> hb = std::atomic_load(&hs->bundle))
							laneGpuDispatcher = hb->lane.HasGpuDispatcher();
					std::lock_guard<std::mutex> lock(ownerFillsMutex_);   // SHOULD 1: the lock BEFORE the Find, so a MemoHostOf registration cannot slip between them
					if (const std::shared_ptr<MemoHost> mh = MemoEntryOf(f.host))
					{
						mh->activeMemoSealSeq.store(0, std::memory_order_release);
						DetachMemoGpu(*mh, false, laneGpuDispatcher);
					}
				}
				if (const std::shared_ptr<HostRecord> rec = RecordOf(f.host, true))
				{
					rec->d3d11Device.store(f.device, std::memory_order_release);   // the raw device, for the video memory query only
					rec->plGpu.store(static_cast<const void*>(f.gpu), std::memory_order_release);   // 70b G5: the renderer's pl_gpu (null in a unit test: no GPU products)
				}
				Reconcile(f.host, -1);
				{
					std::lock_guard<std::mutex> lock(ownerFillsMutex_);   // SHOULD 1: the lock BEFORE the Find, so a MemoHostOf registration cannot slip between them
					if (const std::shared_ptr<MemoHost> mh = MemoEntryOf(f.host))
						AttachMemoGpu(*mh, f.gpu);   // R2: a memo made before the device was known gets its GPU context device now
				}
				break;
			case RE::Lifecycle::SettingsApplied:
			{
				PublishLookAheadWalk(f.host, f.value);   // the host passes the motion look-ahead depth (frames) here: the one queue term it delivers
				NotePathway(f.host, f.code != 0 ? 1 : 0);   // 15c-c8: kept for the demand-driven reconciles (never a raise in Original)
				const uint32_t rtid = RenderTidOf(f.host);
				const uint32_t curTid = static_cast<uint32_t>(GetCurrentThreadId());
				if (rtid != 0u && curTid != rtid)
				{
					// Off-render-thread SettingsApplied: stage and defer Reconcile (and any pl_gpu teardown/rebuild)
					// to the render thread's next Begin/Entrance/AfterRender (or drop cleanly on GpuReleased/Shutdown).
					if (const std::shared_ptr<HostRecord> rec = RecordOf(f.host, true))
					{
						{
							std::lock_guard<std::mutex> lock(rec->pendingReconcileMutex);
							rec->pendingReconcile.pending = true;
							rec->pendingReconcile.originalFlag = f.code != 0 ? 1 : 0;
							rec->pendingReconcile.lookAheadWalk = f.value;
							if (const RE::AppliedVpvSections* sections = static_cast<const RE::AppliedVpvSections*>(f.appliedSections))
							{
								rec->pendingReconcile.hasApplied = true;
								rec->pendingReconcile.applied = Skeleton::ParseSection(sections->skeleton);
								rec->pendingReconcile.refreshFile = false;
							}
							else
							{
								rec->pendingReconcile.hasApplied = false;
								rec->pendingReconcile.applied = Settings();
								rec->pendingReconcile.refreshFile = true;
							}
							rec->pendingReconcileFlag.store(true, std::memory_order_release);
						}
						if (f.code != 0)
						{
							// HIGH-1: Live VP-V -> Original off the render thread: immediately step down CPU workers,
							// taps, face producer, and store/seal demand (zero pl_gpu calls), while deferring pl_gpu
							// teardown (SkeletonGpuDispatcher + OwnerGpuDevice) to OnOriginalPathwayRenderDrain.
							VpFrameAnalysis::SourceFrameTap::SetStoreDemand(f.host, false, std::string());
							Resync::ResyncExtension::SetSealDemand(f.host, false, false);
							if (const std::shared_ptr<Vpv::Capture::HostEntry> capture = Vpv::Capture::Find(f.host))
							{
								capture->sourceRing.SetChromaAheadWanted(false);
								capture->sourceRing.SetWanted(false);
							}
							if (const std::shared_ptr<VpSkeleton::ISourceRingFeed> feed = VpSkeleton::SourceRingFeeds::Find(f.host))
							{
								feed->SetChromaAheadWanted(false);
								if (auto* ring = dynamic_cast<Vpv::Capture::SourceRing*>(feed.get()))
									ring->SetWanted(false);
							}
							VpFrameAnalysis::SourceFrameTap::Unregister(f.host);
							VpFrameAnalysis::SourceFrameTap::Unregister(f.host, FaceMask::kTapSinkName);
							if (const std::shared_ptr<HostState> st = std::atomic_load(&rec->lane))
							{
								st->active.store(false, std::memory_order_release);
								st->reporting.store(false, std::memory_order_release);
								st->faceWanted.store(false, std::memory_order_release);
								st->tapRingWanted.store(false, std::memory_order_release);
								st->chromaAheadActive.store(false, std::memory_order_release);
								if (std::shared_ptr<FaceMask::Producer> prevFace =
									std::atomic_exchange(&st->face, std::shared_ptr<FaceMask::Producer>()))
								{
									FaceMask::Retire(std::move(prevFace));
								}
								if (const std::shared_ptr<Bundle> b = std::atomic_load(&st->bundle))
									b->threads.Stop();
							}
							Hub::ExtensionHub::Instance().NotePendingOriginalDrain(f.host);
						}
					}
					break;
				}
				if (const RE::AppliedVpvSections* sections = static_cast<const RE::AppliedVpvSections*>(f.appliedSections))
				{
					// CORE-3: the renderer's own [vpv.skeleton] values, not a re-read of the file; cached for every later reconcile.
					const Settings applied = Skeleton::ParseSection(sections->skeleton);
					Reconcile(f.host, f.code != 0 ? 1 : 0, true, &applied);   // code != 0: the Original pathway
				}
				else
					Reconcile(f.host, f.code != 0 ? 1 : 0, true, nullptr, true);   // no sections delivered: the file fallback, read once
				PublishLookAheadWalk(f.host, f.value);   // change-only CAS no-op normally; preserves f.value if Reconcile recycled a dead-renderer HostState
				break;
			}
			case RE::Lifecycle::QueueDepth:
			{
				// The render-ahead term (the host's one generic call at the render-ahead plan block, every planned frame): frames the plan keeps ahead
				// of the present. Only while this renderer's lane is on; PublishRenderAhead is change-only (a compare-and-swap that leaves the other terms).
				// QKP B: also for a renderer whose memo exists without the lane (the window needs R whatever the lane does).
				const std::shared_ptr<HostRecord> rec = records_.Find(f.host);
				const std::shared_ptr<HostState> st = rec ? std::atomic_load(&rec->lane) : nullptr;
				const std::shared_ptr<MemoHost> mhq = rec ? std::atomic_load(&rec->memo) : nullptr;
				if ((st && st->active.load(std::memory_order_acquire)) || mhq)
				{
					if (f.value >= 0.0)   // NaN and negative: the host has no value (no source period): unwired, never an old number
					{
						PublishRenderAhead(f.host, f.value);
						const uint64_t nowQ = nowUs_();
						if (st)
							st->lastQueueDepthUs.store(nowQ, std::memory_order_relaxed);
						if (mhq)
							mhq->lastQueueDepthUs.store(nowQ, std::memory_order_relaxed);
					}
					else
						UnpublishRenderAhead(f.host);
				}
				break;
			}
			case RE::Lifecycle::GpuReleased:
			case RE::Lifecycle::Shutdown:
			{
				if (f.host != nullptr)
				{
					const std::shared_ptr<HostRecord> rec = records_.Find(f.host);
					if (rec)
					{
						{
							std::lock_guard<std::mutex> lock(rec->pendingReconcileMutex);
							rec->pendingReconcile = HostRecord::PendingSettingsReconcile();
							rec->pendingReconcileFlag.store(false, std::memory_order_release);
						}
						// P-04 strict 4-step teardown order (FIX3-D7):
						// Step 1: clear plGpu and X2 hooks FIRST so no concurrent off-thread MemoHostOf can attach the dying pl_gpu
						// and no seal observer / live fill can fire during teardown.
						rec->plGpu.store(nullptr, std::memory_order_release);
						std::atomic_store(&rec->sealObserver, std::shared_ptr<const IExternalDemand::SealObserver>());
						std::atomic_store(&rec->externalLiveFill, std::shared_ptr<const IExternalDemand::ExternalLiveFill>());
						// Step 2: detach memo GPU spots BEFORE Teardown so memo-retained GPU pins (e.g. kCodingEvidence P16
						// historyFrames = 2) drop while RegionStatsKernel::Release(gpu) can still destroy them cleanly on live pl_gpu.
						{
							std::lock_guard<std::mutex> lock(ownerFillsMutex_);
							if (const std::shared_ptr<MemoHost> mh = std::atomic_load(&rec->memo))
								DetachMemoGpu(*mh, true);     // R2 + H-02: memo GPU spots & owner textures go while the device lives
						}
						// Step 3: join worker bundle & release dispatcher while rec->d3d11Device is still readable.
						if (const std::shared_ptr<HostState> st = std::atomic_load(&rec->lane))
						{
							// CB-C-3: the next GpuCreated builds a new HostState and hooks the seal again, so drop this cycle's hooks by name
							// (the weak references would otherwise pile up one provider + subscriber per cycle).
							if (st->sealHooked)
								if (const std::shared_ptr<Resync::HostResync> hr = Resync::ResyncExtension::LookupFor(f.host))
								{
									hr->seal.RemoveProvider(kName);
									hr->seal.Unsubscribe(kName);
								}
							Teardown(st, false, true);
						}
					}
					// Step 4: drop unified HostRecord slot, external demand, and raiseSeen_ LAST (externalErasures_ kept bounded, never erased here).
					records_.Remove(f.host, true);
				}
				if (f.kind == RE::Lifecycle::Shutdown && !FaceMask::ShutdownReaper(std::chrono::milliseconds(2000)))   // bounded; never from DllMain
					DebugLog::Log("Skeleton: a retired face detector was still busy 2000 ms into Shutdown; its reaper thread keeps running (counted in the faces status)");
				if (f.kind == RE::Lifecycle::Shutdown && !VpWarmupReaper::ShutdownReaper(std::chrono::milliseconds(2000)))   // bounded; never from DllMain
					DebugLog::Log("Skeleton: a retired shader warm-up worker was still busy 2000 ms into Shutdown; its reaper thread keeps running");
				if (f.host != nullptr)
				{
					EraseExternal(f.host);   // a renderer recreated at this address never inherits the old one's external demand
					// 15c-c8 + P-11: with the demand goes its raise of the store & FrameSeal; erasing raiseSeen_ keeps multi-host churn O(active hosts).
					VpFrameAnalysis::SourceFrameTap::SetStoreDemand(f.host, false, std::string());
					Resync::ResyncExtension::SetSealDemand(f.host, false);
					VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(f.host);
					VpSkeleton::SceneRecordReader::ClearCaptureSequences(f.host);
					EraseRaiseSeen(f.host);
				}
				break;
			}
			default:
				break;
			}
		}

		// Reads the settings and brings this renderer's state in line: build, update or tear down.
		void SkeletonModule::Reconcile(const void* host, int originalFlag, bool onRenderThread, const Settings* applied, bool refreshFile)
		{
			std::shared_ptr<HostRecord> rec = records_.Find(host);
			std::shared_ptr<HostState> st = rec ? std::atomic_load(&rec->lane) : nullptr;
			if (st && st->ownerGen != VpFrameAnalysis::SourceFrameTap::Generation(host))
			{
				// A new renderer at the address of one that died without GpuReleased (a failed device create):
				// the old state's seal hooks, tap and lane belong to the dead one.
				// LOW-1: drop the recycled state's FrameSeal provider & subscriber before tearing down so dead
				// weak-ptr entries never duplicate across startup / address-reuse cycles.
				if (st->sealHooked)
				{
					if (const std::shared_ptr<Resync::HostResync> hr = Resync::ResyncExtension::LookupFor(host))
					{
						hr->seal.RemoveProvider(kName);
						hr->seal.Unsubscribe(kName);
					}
					st->sealHooked = false;
				}
				// P-04: NEVER call records_.Remove(host, true) here — rec may already hold the newly recycled
				// renderer's plGpu, d3d11Device, renderTid, queueBits, and MemoHost from GpuCreated.
				Teardown(st, false, false);   // the dead renderer's device objects are not ours to destroy
				{
					std::lock_guard<std::mutex> lock(ownerFillsMutex_);   // T-AR3 / C2-GATE-SHOULD-ADV: lock BEFORE loading memo so MemoHostOf cannot slip between them
					if (const std::shared_ptr<MemoHost> mh = std::atomic_load(&rec->memo))
					{
						// GF-P2b E2: only the DEAD renderer's device goes. A device on the host's current pl_gpu was attached by this renderer's
						// GpuCreated (which abandons any older device first, audit S3): the store registering at the first SettingsApplied after it
						// moves the tap generation and lands here, and detaching that device would leave the new renderer without one (never
						// re-attached: every GPU owner fill would decline). A later GpuCreated still abandons a device it finds.
						mh->activeMemoSealSeq.store(0, std::memory_order_release);
						const void* currentGpu = rec->plGpu.load(std::memory_order_acquire);
						if (!(mh->gpuDevice && currentGpu != nullptr && mh->gpuDevice->OwnerGpu() == currentGpu))
							DetachMemoGpu(*mh, false);   // R2: nor are its owner textures (forgotten, counted)
					}
				}
				std::atomic_store(&rec->lane, std::shared_ptr<HostState>());
				std::atomic_store(&rec->sealObserver, std::shared_ptr<const IExternalDemand::SealObserver>());
				std::atomic_store(&rec->externalLiveFill, std::shared_ptr<const IExternalDemand::ExternalLiveFill>());
				EraseExternal(host);          // nor is its external demand (declared for the dead renderer)
				ClearCachedSettings(host);    // CORE-3: nor are its settings (a new renderer at this address applies its own)
				st.reset();
			}
			Settings s;
			std::string cachedProblem;
			const bool fromCache = applied == nullptr && !refreshFile && CachedSettings(host, s, cachedProblem);
			if (applied)
			{
				s = *applied;
				StoreSettings(host, s, std::string());
			}
			else if (!fromCache)
			{
				// VPV-FALLBACK skeleton-settings-file: no applied sections were delivered (tests, standalone): the file is read ONCE and
				// cached; later reconciles reuse it, so a later edit of the file is never applied except by the next SettingsApplied.
				DebugLog::Log("Skeleton: settings read from the configuration file (no applied sections delivered)");
				ConfigFile loadedConfig;
				std::string sidecarErr;
				bool configOk = false;
				if (loader_)
				{
					ConfigFile rawConfig;
					configOk = loader_(rawConfig) &&
						Vpv::SidecarConfig::LoadEffective(rawConfig, loadedConfig, nullptr, &sidecarErr);
				}
				else
				{
					configOk = Skeleton::LoadDefaultEffective(loadedConfig, &sidecarErr);
				}
				s = configOk ? Skeleton::Parse(loadedConfig) : Settings();
				if (!configOk && !sidecarErr.empty())
					cachedProblem = sidecarErr;
				StoreSettings(host, s, cachedProblem);
			}
			if (originalFlag >= 0)
				s.originalPathway = originalFlag != 0;   // the renderer's own word beats the file
			else if (fromCache && RecordedPathway(host) >= 0)
				s.originalPathway = RecordedPathway(host) != 0;   // the word it last gave at SettingsApplied
			if (!cachedProblem.empty() && !s.originalPathway)
			{
				// VPV-FALLBACK vpv-sidecar-load: existing vpv.cfg load/parse error fails closed
				DebugLog::Log("Skeleton: vpv.cfg rejected (fail-closed): %s", cachedProblem.c_str());
				s.laneProblems.push_back(cachedProblem);
			}
			// GF-P2b S1 (ADR-0019: Original == Bill, zero cost): a live switch to the Original pathway ends the renderer's memo too. MemoHostOf
			// returns an existing memo before its Original check, so a kept memo would still be sealed, windowed, planned (card query) and
			// shown on the status lines. Its device goes while it lives (as at GpuReleased), then rec->memo is cleared (preserving rec's
			// d3d11Device/plGpu/renderTid for a possible live switch back to VP-V); MemoHostOf(false) is then null and every memo-host site is inert.
			const bool originalNow = originalFlag >= 0 ? originalFlag != 0 : Hub::ExtensionHub::Instance().OriginalPathway(host);
			if (originalNow)
			{
				// S1 P-L1: acquire ownerFillsMutex_ before loading/clearing memo so a concurrent MemoHostOf cannot attach after Reconcile checks.
				std::lock_guard<std::mutex> memoLock(ownerFillsMutex_);
				if (const std::shared_ptr<HostRecord> rOrig = records_.Find(host))
				{
					std::atomic_store(&rOrig->sealObserver, std::shared_ptr<const IExternalDemand::SealObserver>());
					std::atomic_store(&rOrig->externalLiveFill, std::shared_ptr<const IExternalDemand::ExternalLiveFill>());
					if (const std::shared_ptr<MemoHost> mh = std::atomic_load(&rOrig->memo))
					{
						DetachMemoGpu(*mh, true);
						std::atomic_store(&rOrig->memo, std::shared_ptr<MemoHost>());
					}
				}
			}
			// 15c-c8 (coordinator ruling 2026-11-15; the TD fill rule's shape, core/AdmissionTable.h Admit, removed owner Q1 2026-12-05:
			// a product TD OFF still filled FOR the
			// active consumer that depends on it): a registered consumer that needs the lane's results RAISES the effective lane mode to On (the
			// least that serves it: Shadow's results are not used) and the frame-analysis store that feeds the lane, while it is registered.
			// The configured value stays as read (shown beside the raise); never in the Original pathway (the renderer's word, also the one it
			// last reported, so a GpuCreated reconcile with no word cannot raise there). The version is read first: a declaration made while
			// this runs moves it again and the next Begin reconciles once more.
			const uint64_t raiseVer = raiseVersion_.load(std::memory_order_acquire);
			const bool raiseBlocked = s.originalPathway || originalNow || RecordedPathway(host) == 1;
			if (raiseBlocked)
				s.originalPathway = true;   // W6-1 (S-3a): Original stays off across GpuCreated/Reconcile even with analysis_lane=on
			const std::string raise = raiseBlocked ? std::string() : RaiseReasonOf(host);
			const bool raisedWantsGpu = !raiseBlocked && RaisingWantsGpuOf(host);
			std::string laneRaise;
			const LaneSettings::Mode configuredMode = s.lane.mode;
			if (!raise.empty() && s.lane.mode != LaneSettings::Mode::On)
			{
				s.lane.mode = LaneSettings::Mode::On;
				laneRaise = raise;
			}
			// P-11 (S-3a): demand-raise the frame-analysis store and shared FrameSeal whenever the lane is wanted on VP-V
			// (zero [vpv] config key flips; strictly inert on Original pathway and when analysis_lane=off with no raising consumer).
			const bool laneActive = !raiseBlocked && s.LaneWanted();
			const std::string storeReason = !raise.empty() ? raise : (laneActive ? std::string("analysis_lane") : std::string());
			VpFrameAnalysis::SourceFrameTap::SetStoreDemand(host, laneActive, storeReason);
			Resync::ResyncExtension::SetSealDemand(host, laneActive, onRenderThread);
			NoteRaiseApplied(host, raiseVer, raise, raisedWantsGpu);
			if (!s.LaneWanted())
			{
				SyncChromaAheadDemand(host, nullptr, true);
				if (st)
					Teardown(st, false);
				// An unreadable key is shown, never ignored: the only thing an otherwise-off module ever says.
				if (!s.originalPathway && !s.laneProblems.empty())
				{
					if (!st)
					{
						if (!rec)
							rec = RecordOf(host, true);
						if (!rec)
							return;
						st = std::make_shared<HostState>(host);
						std::atomic_store(&rec->lane, st);
					}
					std::string problems;
					for (const std::string& p : s.laneProblems)
						problems += (problems.empty() ? "" : "; ") + p;
					{
						std::lock_guard<std::mutex> lock(st->statusMutex);
						st->fallbackLines.clear();
						const FallbackCatalog::Decision d = FallbackCatalog::SkeletonKeys(problems);
						st->fallbackLines.push_back(d.id + ": " + d.reason);
					}
					st->reporting.store(true, std::memory_order_release);
				}
				return;
			}
			if (!st)
			{
				if (!rec)
					rec = RecordOf(host, true);
				if (!rec)
				{
					// The table holds sixteen renderers; without a slot there is no state to show this on.
					DebugLog::Log("Skeleton: host table full; the analysis lane stays off for this renderer");
					return;
				}
				st = std::make_shared<HostState>(host);
				std::atomic_store(&rec->lane, st);
			}
			st->settings = s;
			st->faceWanted.store(s.FaceWanted(), std::memory_order_release);
			st->tapRingWanted.store(s.TapRingWanted(), std::memory_order_release);
			st->laneRaise = laneRaise;               // 15c-c8 + W23-4p: before UpdateDispatcher
			st->raisedWantsGpu = raisedWantsGpu;
			st->configuredLaneMode = configuredMode;
			// P10 D5: the source ring is fed only while the lane runs with lane_tap_source = auto (Original: cpu, never fed).
			if (const std::shared_ptr<Vpv::Capture::HostEntry> capture = Vpv::Capture::Find(host))
				capture->sourceRing.SetWanted(s.TapRingWanted());
			else if (const std::shared_ptr<VpSkeleton::ISourceRingFeed> feed = VpSkeleton::SourceRingFeeds::Find(host))
			{
				if (auto* ring = dynamic_cast<Vpv::Capture::SourceRing*>(feed.get()))
					ring->SetWanted(s.TapRingWanted());
			}
			const std::shared_ptr<MemoHost> mhSync = MemoEntryOf(host);
			SyncChromaAheadDemand(host, mhSync ? mhSync->memo.get() : nullptr, !s.TapRingWanted());
			st->gpu = static_cast<pl_gpu>(rec->plGpu.load(std::memory_order_acquire));   // const pl_gpu_t*
			UpdateDispatcher(*st);
			st->settingsGen.fetch_add(1, std::memory_order_relaxed);
			const bool wasActive = st->active.load(std::memory_order_acquire);
			// The shared seal: hooked once per renderer (a FrameSeal cannot drop a provider or subscriber).
			if (!st->sealHooked)
			{
				if (const std::shared_ptr<Resync::HostResync> hr = Resync::ResyncExtension::LookupFor(host))
				{
					VpSeal::FrameSeal* seal = &hr->seal;
					const std::weak_ptr<HostState> weak = st;
					// HIGH-3b: SkeletonModule binds seal->Current() directly in Begin() and never calls Indicator::Register,
					// so its era-change hook passes registersIndicatorReaders = false (never trips false resync_seal).
					// A demand-raised analysis_lane=off activation after Frame 1 also does not latch sealLateHook.
					const bool demandRaised = !st->laneRaise.empty();
					st->sealLateHook = !demandRaised && seal->Seals() > 0;   // explicitly switched on after the first frame: shown
					seal->AddProvider(kName, [weak, this, host](const std::shared_ptr<VpIndicator::Indicator>& ind) {
						if (const std::shared_ptr<HostState> s2 = weak.lock())
						{
							if (const std::shared_ptr<Bundle> b = std::atomic_load(&s2->bundle))
								b->lane.BindIndicator(ind);
							// G0 S4: a new resync era (era >= 2) is a discontinuity: the renderer's memo spots are released (Clear).
							// Era 1 is the initial startup Indicator bind (for example when P-11 demand-raises the seal on frame 1 after
							// ResyncExtension::OnFrame already ran), not a resync discontinuity; clearing on era 1 wipes valid frame-1
							// cached products (such as P1 matcher pyramid keepFrames=1).
							const std::shared_ptr<Resync::HostResync> curHr = Resync::ResyncExtension::LookupFor(host);
							if (!curHr || curHr->seal.Eras() > 1u)
							{
								s2->queueDiscontinuityGen.fetch_add(1u, std::memory_order_acq_rel);
								std::atomic_thread_fence(std::memory_order_seq_cst);
								if (const std::shared_ptr<Bundle> rb = std::atomic_load(&s2->bundle))
									rb->lane.ClearCarried();
								s2->pendingCarryEpoch.store(0u, std::memory_order_release);
								s2->pendingCarryDiscGen.store(0u, std::memory_order_release);
								if (const std::shared_ptr<Bundle> pb = std::atomic_exchange(&s2->pendingCarryBundle, std::shared_ptr<Bundle>()))
									pb->lane.ClearCarried();
								s2->queueDiscontinuityDone.fetch_add(1u, std::memory_order_release);
								s2->resetSparePending.store(true, std::memory_order_release);
								s2->resetActiveRenderSeqPending.store(true, std::memory_order_release);
								if (const std::shared_ptr<FaceMask::Producer> fp = std::atomic_load(&s2->face))
									fp->Reset();
								if (const std::shared_ptr<MemoHost> mhq = MemoEntryOf(host))
								{
									mhq->activeMemoSealSeq.store(0, std::memory_order_release);
									mhq->lastPresentedSeq.store(0, std::memory_order_release);
									mhq->resetPresentLag.store(true, std::memory_order_release);
									mhq->memo->Clear();
								}
								VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(host);
							}
						}
					}, /*registersIndicatorReaders=*/false);
					seal->Subscribe(kName, [weak](const std::shared_ptr<VpIndicator::Indicator>&, uint64_t seq, VpIndicator::CounterMask changed) {
						if (const std::shared_ptr<HostState> s2 = weak.lock())
							if (const std::shared_ptr<Bundle> b = std::atomic_load(&s2->bundle))
								b->lane.OnSealed(seq, changed);
					});
					st->sealHooked = true;
				}
			}
			st->active.store(true, std::memory_order_release);
			if (!wasActive || !VpFrameAnalysis::SourceFrameTap::Wants(host))   // the tap is also re-registered when it was lost
			{
				st->frames = 0;
				st->lastBeginUs = 0;
				st->periodMs = 0.0;
				const std::weak_ptr<HostState> weak = st;
				VpFrameAnalysis::SourceFrameTap::Register(host, [weak](const SourceFrameView& v) {
					if (const std::shared_ptr<HostState> s2 = weak.lock())
						OnSource(*s2, v);
				});
				st->tapOn = true;
			}
			ApplyFace(*st, s.FaceWanted());   // brief C: face.mask on / off (default off registers nothing)
			if (!st->sealHooked)
				st->waiting = "waiting: no resync seal for this renderer (resync_event=on required)";
			st->shownBundle = !st->shownBundle;   // force a refresh
			Refresh(*st);
		}

		// brief C (face.mask): on = one producer per renderer (its own worker; the detector opens on that worker at the first frame),
		// the tap sink "face" and the owner fill of kFaceMask in the renderer's memo (replaced, so a re-apply keeps one fill); off =
		// all three removed (the worker is retired: stopped here, joined by the reaper thread).
		// The registration result is shown (FaceMask::StatusDecision), never silent.
		void SkeletonModule::ApplyFace(HostState& st, bool wanted)
		{
			const void* host = st.host;
			const std::shared_ptr<VpSkeleton::SkeletonMemo> memo = MemoHostOf(host, wanted);
			if (!wanted)
			{
				if (st.faceTapOn)
				{
					VpFrameAnalysis::SourceFrameTap::Unregister(host, FaceMask::kTapSinkName);
					st.faceTapOn = false;
				}
				if (st.faceRegistered && memo)
					memo->UnregisterOwnerFill(VpSkeleton::kFaceMask, VpSkeleton::AcquireForm::Cpu, FaceMask::kUnitPath);
				st.faceRegistered = false;
				st.faceRegistrationWhy.clear();
				std::shared_ptr<FaceMask::Producer> prev = std::atomic_exchange(&st.face, std::shared_ptr<FaceMask::Producer>());
				if (prev)
					FaceMask::Retire(std::move(prev));   // stop signalled here; the reaper thread joins the worker (a detector stuck in Open never stalls this one)
				return;
			}
			// D7: the detector runs on the renderer's adapter only. A changed LUID (renderer rebuilt on another adapter, or the device
			// appeared after the first apply) recreates the producer; an unknown LUID is shown by the detector as a visible absence.
			const uint64_t luid = RenderAdapterLuid(D3d11DeviceOf(host));
			std::shared_ptr<FaceMask::Producer> prod = std::atomic_load(&st.face);
			if (prod && prod->Config().adapterLuid != luid)
			{
				if (st.faceTapOn)
				{
					VpFrameAnalysis::SourceFrameTap::Unregister(host, FaceMask::kTapSinkName);
					st.faceTapOn = false;
				}
				std::atomic_store(&st.face, std::shared_ptr<FaceMask::Producer>());
				// Retired, not joined: a detector stuck in Open must not stall the render thread. The old owner fill holds its own shared_ptr
				// (valid until ReplaceOwnerFill below swaps it in this call); the stopped producer answers pending / declines meanwhile.
				FaceMask::Retire(std::move(prod));
				prod.reset();
			}
			// An open that failed only because the adapter was unknown / not found (LUID unchanged) is retried here, at each reconcile
			// (not per frame); the absence stays visible until an open succeeds.
			if (prod && prod->NeedsReopen())
				prod->Reopen(luid);
			if (!prod)
			{
				FaceMask::DetectorConfig cfg;
				cfg.backend = FaceMask::Backend::DirectMl;
				cfg.adapterLuid = luid;
				prod = std::make_shared<FaceMask::Producer>(cfg, true, faceDetectorFactory_);
				std::atomic_store(&st.face, prod);
			}
			if (!st.faceTapOn)
			{
				const std::weak_ptr<FaceMask::Producer> weak = prod;
				VpFrameAnalysis::SourceFrameTap::Register(host, FaceMask::kTapSinkName, [weak](const SourceFrameView& v) {
					if (const std::shared_ptr<FaceMask::Producer> p = weak.lock())
						p->Offer(v);
				});
				st.faceTapOn = true;
			}
			if (!memo)
			{
				st.faceRegistered = false;
				st.faceRegistrationWhy = "no memo for this renderer";
				return;
			}
			const VpSkeleton::SkeletonMemo::Registration r =
				memo->ReplaceOwnerFill(VpSkeleton::kFaceMask, VpSkeleton::AcquireForm::Cpu, FaceMask::kUnitPath, FaceMask::MakeOwnerFill(prod));
			st.faceRegistered = r == VpSkeleton::SkeletonMemo::Registration::Registered || r == VpSkeleton::SkeletonMemo::Registration::Replaced;
			st.faceRegistrationWhy = r == VpSkeleton::SkeletonMemo::Registration::NotOwner ? "not the catalog's owner unit"
				: r == VpSkeleton::SkeletonMemo::Registration::NotInCatalog ? "kFaceMask is not in the product catalog"
				: r == VpSkeleton::SkeletonMemo::Registration::BadDefaults ? "bad default variant"
				: r == VpSkeleton::SkeletonMemo::Registration::AlreadyRegistered ? "already registered" : "";
		}

		void SkeletonModule::Teardown(const std::shared_ptr<HostState>& st, bool releaseSlot, bool gpuAlive)
		{
			if (!st)
				return;
			const void* host = st->host;
			st->active.store(false, std::memory_order_release);
			st->reporting.store(false, std::memory_order_release);
			st->faceWanted.store(false, std::memory_order_release);
			st->tapRingWanted.store(false, std::memory_order_release);
			if (st->activeRenderSeq != 0)
			{
				if (const std::shared_ptr<Bundle> b = std::atomic_load(&st->bundle))
					b->lane.OnFrameRetired(st->activeRenderSeq, 0u);
				st->activeRenderSeq = 0;
			}
			st->lastAfterRenderSeq = 0;
			st->chromaAheadActive.store(false, std::memory_order_release);
			if (const std::shared_ptr<Vpv::Capture::HostEntry> capture = Vpv::Capture::Find(host))
			{
				capture->sourceRing.SetChromaAheadWanted(false);
				capture->sourceRing.SetWanted(false);   // no reader: the ring clears (its references drop at the next Begin)
			}
			if (const std::shared_ptr<VpSkeleton::ISourceRingFeed> feed = VpSkeleton::SourceRingFeeds::Find(host))
			{
				feed->SetChromaAheadWanted(false);
				if (auto* ring = dynamic_cast<Vpv::Capture::SourceRing*>(feed.get()))
					ring->SetWanted(false);
			}
			if (st->tapOn)
			{
				VpFrameAnalysis::SourceFrameTap::Unregister(host);
				st->tapOn = false;
			}
			ApplyFace(*st, false);   // brief C: the face producer is retired with the lane (stop signalled here; the reaper thread joins it)
			if (st->engine != nullptr && gpuAlive && st->fitWantedPushed)
				st->engine->SetCameraFitWanted(false);   // the engine is still valid at GpuReleased / Shutdown; not for a dead renderer's address
			const std::shared_ptr<P2LaneFeed> prevFeed = std::atomic_load(&st->p2Feed);
			if (prevFeed && st->engine != nullptr && gpuAlive)
				st->engine->SetP2PublishSink(nullptr);   // returns only when no sink call is in flight: the feed may go after this
			std::atomic_store(&st->p2Feed, std::shared_ptr<P2LaneFeed>());
			st->engine = nullptr;
			st->fitWantedPushed = false;
			st->feedNeeded = false;
			st->wantsCameraFit = false;
			st->laneRaise.clear();   // 15c-c8 (the store demand is Reconcile's / GpuReleased's: a torn-down lane may still be raised again)
			st->raisedWantsGpu = false;
			st->entranceLiveDriven.store(false, std::memory_order_release);
			st->shownEntranceLiveDriven = false;
			st->haveDisplayFacts = false;
			st->feedRingCount = 0;
			// W23-SK-H4: clear spare-slot state and budget on teardown / switch to Original so zero stale budget survives.
			st->spare.Reset();
			st->spare.SetBudget(0.0, 0.0);
			st->budgetFeed.SetDeclaredSliceMs(0.0);
			st->budgetFeed.ResetSource();
			st->resetSparePending.store(false, std::memory_order_release);
			// W4-1 / G3: clear overload arbiter state on teardown / switch to Original.
			st->overload.Reset();
			st->tdFullTier = 0;
			st->lastOverloadSeq = 0;
			st->shownOverloadStep = VpSkeleton::OverloadStep::None;
			st->shownOverloadFillLine.clear();
			st->lastOverloadFillNotice.clear();
			StopBundle(*st);
			ReleaseDispatcher(*st, gpuAlive);   // 70b G5: the GPU textures go with the lane (GpuReleased / switched off)
			{
				std::lock_guard<std::mutex> lock(st->pendingMutex);
				st->pending.clear();
			}
			{
				std::lock_guard<std::mutex> lock(st->dropMutex);
				st->drops.clear();
			}
			{
				std::lock_guard<std::mutex> lock(st->statusMutex);
				st->fallbackLines.clear();
				st->oneLine.clear();
				st->fullText.clear();
			}
			st->waiting.clear();
			st->srcW.store(0, std::memory_order_relaxed);
			st->srcH.store(0, std::memory_order_relaxed);
			if (releaseSlot)
				if (const std::shared_ptr<HostRecord> rec = records_.Find(host))
					std::atomic_store(&rec->lane, std::shared_ptr<HostState>());   // the seal hooks hold weak references: they become no-ops
		}

		// =========================================================================
		// 8. External Demand, Dither-Need GPU Inputs & Engine Feed Queries
		// =========================================================================
		// (SK-W stage D)
		void SkeletonModule::SetExternalDemand(const void* host, const void* owner, const std::vector<VpSkeleton::ConsumerDecl>& consumers,
			const std::vector<VpSkeleton::ProductId>& publishedOutside)
		{
			SetRaisingExternalDemandWithAhead(host, owner, consumers, publishedOutside, std::string(), 0u, nullptr);   // a plain declaration raises nothing
		}

		void SkeletonModule::SetRaisingExternalDemand(const void* host, const void* owner, const std::vector<VpSkeleton::ConsumerDecl>& consumers,
			const std::vector<VpSkeleton::ProductId>& publishedOutside, const std::string& reason)
		{
			SetRaisingExternalDemandWithAhead(host, owner, consumers, publishedOutside, reason, 0u, nullptr);
		}

		const char* SkeletonModule::InternAheadConsumerLocked(const char* explicitName, const std::string& fallbackReason) const
		{
			std::string key;
			if (explicitName != nullptr && explicitName[0] != '\0')
				key = explicitName;
			else if (!fallbackReason.empty())
				key = fallbackReason;
			else
				return "external consumer";
			const auto existing = internedAheadNames_.find(key);
			if (existing != internedAheadNames_.end())
				return existing->c_str();
			constexpr size_t kMaxInternedAheadNames = kMaxExternalErasures;
			if (internedAheadNames_.size() >= kMaxInternedAheadNames)
				return "external consumer";
			return internedAheadNames_.insert(std::move(key)).first->c_str();
		}

		void SkeletonModule::CollectExternalAheadDemands(const void* host, std::vector<VpSkeleton::AheadDemand>& out) const
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			for (const ExternalEntry& e : external_)
			{
				if (e.host == host && e.aheadNeed > 0u)
				{
					VpSkeleton::AheadDemand ad;
					ad.need = e.aheadNeed;
					ad.consumer = (e.aheadBy != nullptr && e.aheadBy[0] != '\0') ? e.aheadBy : "external consumer";
					out.push_back(ad);
				}
			}
		}

		bool SkeletonModule::HasExternalAheadChromaConsumer(const void* host) const
		{
			auto namesAlwaysChromaAhead = [](const char* s) -> bool {
				if (s == nullptr || s[0] == '\0')
					return false;
				const std::string v(s);
				return v == "temporal detail" || v == "entrance B-ahead";
			};
			auto namesFastObjects = [](const char* s) -> bool {
				if (s == nullptr || s[0] == '\0')
					return false;
				const std::string v(s);
				return v.find("fast objects") == 0u;
			};
			std::lock_guard<std::mutex> lock(externalMutex_);
			for (const ExternalEntry& e : external_)
			{
				if (e.host != host)
					continue;
				const bool entryAhead = e.aheadNeed > 0u;
				bool hasConsumerProducts = false;
				for (const VpSkeleton::ConsumerDecl& c : e.consumers)
				{
					if (c.count > 0u)
					{
						hasConsumerProducts = true;
						break;
					}
				}
				if (entryAhead && (namesAlwaysChromaAhead(e.aheadBy) || namesAlwaysChromaAhead(e.raise.c_str())))
					return true;
				if (entryAhead && !hasConsumerProducts && (namesFastObjects(e.aheadBy) || namesFastObjects(e.raise.c_str())))
					return true;
				for (const VpSkeleton::ConsumerDecl& c : e.consumers)
				{
					const bool consumerAhead = entryAhead || c.aheadDepth > 0u;
					if (!consumerAhead)
						continue;
					if (namesAlwaysChromaAhead(c.name) || (c.count == 0u && namesFastObjects(c.name)))
						return true;
					const bool isFo = namesFastObjects(c.name) || namesFastObjects(e.aheadBy) || namesFastObjects(e.raise.c_str());
					for (uint8_t k = 0; k < c.count && k < VpSkeleton::kMaxConsumes; ++k)
					{
						const VpSkeleton::ProductId pid = c.consumes[k].product;
						if (pid == VpSkeleton::kP6EntranceAhead || pid == VpSkeleton::kP10cGrainSplitChroma ||
							(isFo && pid == VpSkeleton::kP13SourceRing))
						{
							return true;
						}
					}
				}
			}
			return false;
		}

		void SkeletonModule::SyncChromaAheadDemand(const void* host, const VpSkeleton::SkeletonMemo* memo, bool originalOrOff) const
		{
			if (host == nullptr)
				return;
			const std::shared_ptr<Vpv::Capture::HostEntry> capture = Vpv::Capture::Find(host);
			const std::shared_ptr<VpSkeleton::ISourceRingFeed> feed = VpSkeleton::SourceRingFeeds::Find(host);
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			const bool pathwayDisallows = originalOrOff ||
				Vpv::Hub::ExtensionHub::Instance().OriginalPathway(host) ||
				RecordedPathway(host) == 1 ||
				(st && st->active.load(std::memory_order_acquire) && !st->tapRingWanted.load(std::memory_order_acquire));
			const bool captureDisallows = (capture != nullptr) && !capture->sourceRing.Wanted();
			const bool ringWanted = capture ? capture->sourceRing.Wanted() : (feed != nullptr);
			if (pathwayDisallows || captureDisallows || !ringWanted)
			{
				if (st)
					st->chromaAheadActive.store(false, std::memory_order_release);
				if (capture)
					capture->sourceRing.SetChromaAheadWanted(false);
				if (feed)
					feed->SetChromaAheadWanted(false);
				return;
			}
			bool memoHasChromaAhead = false;
			if (memo != nullptr && memo->HasAheadDemands())
			{
				for (const VpSkeleton::SkeletonMemo::AheadDemand& d : memo->ActiveAheadDemands())
				{
					if (d.depth > 0u && (d.id == uint16_t(VpSkeleton::kP6EntranceAhead) ||
						d.id == uint16_t(VpSkeleton::kP10cGrainSplitChroma)))
					{
						memoHasChromaAhead = true;
						break;
					}
				}
			}
			bool graphHasChromaAhead = false;
			if (!memoHasChromaAhead && st)
			{
				if (const std::shared_ptr<Bundle> bCur = std::atomic_load(&st->bundle))
					if (const std::shared_ptr<VpSkeleton::LaneState> ls = bCur->lane.State())
						if (ls->graph.valid)
							for (const VpSkeleton::Node& n : ls->graph.nodes)
								if (n.id == VpSkeleton::kP10cGrainSplitChroma && n.lead > 0)
								{
									graphHasChromaAhead = true;
									break;
								}
			}
			const bool hasAheadChromaConsumer = memoHasChromaAhead || graphHasChromaAhead || HasExternalAheadChromaConsumer(host);
			if (st)
				st->chromaAheadActive.store(hasAheadChromaConsumer, std::memory_order_release);
			if (capture)
				capture->sourceRing.SetChromaAheadWanted(hasAheadChromaConsumer);
			if (feed)
				feed->SetChromaAheadWanted(hasAheadChromaConsumer);
		}

		// 15c-c8 + OD:1125: the one entry writer. A raising entry (non-empty reason with a consumer) also moves raiseVersion_, so the host's next Begin
		// reconciles its effective lane / store (render thread); a plain entry replacing a raising one withdraws the raise the same way.
		// Optional `aheadNeed` (> 0 when consumers is non-empty) feeds QueueWindow::DeriveWindow while preserving K#10's zero-alloc fast path when 0.
		void SkeletonModule::SetRaisingExternalDemandWithAhead(const void* host, const void* owner, const std::vector<VpSkeleton::ConsumerDecl>& consumers,
			const std::vector<VpSkeleton::ProductId>& publishedOutside, const std::string& reason,
			uint16_t aheadNeed, const char* aheadConsumer)
		{
			bool aheadMoved = false;
			{
			std::lock_guard<std::mutex> lock(externalMutex_);
			ExternalEntry* entry = nullptr;
			for (ExternalEntry& e : external_)
				if (e.host == host && e.owner == owner)
					entry = &e;
			if (entry == nullptr)
			{
				ExternalEntry e;
				e.host = host;
				e.owner = owner;
				external_.push_back(std::move(e));
				entry = &external_.back();
			}
			const bool wasRaising = RaisingLocked(*entry);
			const std::string wasReason = entry->raise;
			const bool wasWantsGpu = wasRaising && std::any_of(entry->consumers.begin(), entry->consumers.end(), ReadsGpuProduct);
			const bool wasAhead = entry->aheadNeed > 0u;
			const uint16_t prevAheadNeed = entry->aheadNeed;
			const std::string prevAheadBy = entry->aheadBy;
			uint16_t maxDeclAhead = 0;
			const char* maxDeclBy = nullptr;
			for (const VpSkeleton::ConsumerDecl& c : consumers)
			{
				if (c.count > 0u && c.aheadDepth > maxDeclAhead)
				{
					maxDeclAhead = c.aheadDepth;
					if (c.name != nullptr && c.name[0] != '\0')
						maxDeclBy = c.name;
				}
				else if (c.count > 0u && c.aheadDepth > 0u && c.aheadDepth == maxDeclAhead && maxDeclBy == nullptr
					&& c.name != nullptr && c.name[0] != '\0')
				{
					maxDeclBy = c.name;
				}
			}
			const uint16_t effectiveAhead = consumers.empty() ? uint16_t(0) : (std::max)(aheadNeed, maxDeclAhead);
			const char* const effectiveBy = (aheadConsumer != nullptr && aheadConsumer[0] != '\0') ? aheadConsumer : maxDeclBy;
			entry->consumers = consumers;
			entry->products = publishedOutside;
			entry->raise = reason;
			entry->aheadNeed = effectiveAhead;
			entry->aheadBy = effectiveAhead > 0u ? InternAheadConsumerLocked(effectiveBy, reason) : "";
			const bool nowAhead = entry->aheadNeed > 0u;
			aheadMoved = (prevAheadNeed != entry->aheadNeed) || (prevAheadBy != entry->aheadBy);
			if (nowAhead && !wasAhead)
				externalAheadCount_.fetch_add(1u, std::memory_order_release);
			else if (wasAhead && !nowAhead)
				externalAheadCount_.fetch_sub(1u, std::memory_order_release);
			const bool nowRaising = RaisingLocked(*entry);
			const bool nowWantsGpu = nowRaising && std::any_of(entry->consumers.begin(), entry->consumers.end(), ReadsGpuProduct);
			externalVersion_.fetch_add(1, std::memory_order_release);
			if (wasRaising != nowRaising || (wasRaising && wasReason != reason) || wasWantsGpu != nowWantsGpu)
				raiseVersion_.fetch_add(1, std::memory_order_release);
			}
			if (host != nullptr)
			{
				const std::shared_ptr<MemoHost> mh = MemoEntryOf(host);
				const uint32_t rtid = aheadMoved ? RenderTidOf(host) : 0u;
				if (aheadMoved && mh && mh->memo && mh->memo->Seals() > 0 && rtid != 0u
					&& static_cast<uint32_t>(GetCurrentThreadId()) == rtid)
				{
					DeriveMemoWindow(host, mh, mh->memo->Window().current, LaneStateOf(host), false);
				}
				else
				{
					const bool isOrig = Vpv::Hub::ExtensionHub::Instance().OriginalPathway(host);
					SyncChromaAheadDemand(host, mh ? mh->memo.get() : nullptr, isOrig);
				}
			}
		}

		std::string SkeletonModule::RaiseReasonLocked(const void* host) const
		{
			std::string why;
			for (const ExternalEntry& e : external_)
				if (e.host == host && RaisingLocked(e) && why.find(e.raise) == std::string::npos)
					why += (why.empty() ? "" : ", ") + e.raise;
			return why;
		}

		bool SkeletonModule::RaisingWantsGpuLocked(const void* host) const
		{
			for (const ExternalEntry& e : external_)
				if (e.host == host && RaisingLocked(e))
					for (const VpSkeleton::ConsumerDecl& c : e.consumers)
						if (ReadsGpuProduct(c))
							return true;
			return false;
		}

		bool SkeletonModule::RaisingWantsGpuOf(const void* host) const
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			return RaisingWantsGpuLocked(host);
		}

		std::string SkeletonModule::RaiseReasonOf(const void* host) const
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			return RaiseReasonLocked(host);
		}

		void SkeletonModule::NoteRaiseApplied(const void* host, uint64_t version, const std::string& applied, bool wantsGpu)
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			for (RaiseSeen& r : raiseSeen_)
				if (r.host == host)
				{
					r.version = version;
					r.applied = applied;
					r.appliedWantsGpu = wantsGpu;
					return;
				}
			RaiseSeen r;
			r.host = host;
			r.version = version;
			r.applied = applied;
			r.appliedWantsGpu = wantsGpu;
			raiseSeen_.push_back(r);
		}

		void SkeletonModule::NotePathway(const void* host, int originalFlag)
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			for (RaiseSeen& r : raiseSeen_)
				if (r.host == host)
				{
					r.originalFlag = originalFlag;
					return;
				}
			RaiseSeen r;
			r.host = host;
			r.originalFlag = originalFlag;
			raiseSeen_.push_back(r);   // version 0: the next Begin reconciles (Reconcile follows this call anyway)
		}

		int SkeletonModule::RecordedPathway(const void* host) const
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			for (const RaiseSeen& r : raiseSeen_)
				if (r.host == host)
					return r.originalFlag;
			return -1;
		}

		// Render thread (Begin): a raising declaration made or withdrawn since this host's last Reconcile is applied now. While nothing moved:
		// one atomic load and one short locked scan. A move that leaves this host's raise as it was (another host's demand) only records the
		// version; a real change reconciles with the pathway the renderer last reported (never a raise in the Original pathway).
		void SkeletonModule::ReconcileIfRaiseMoved(const void* host)
		{
			const uint64_t version = raiseVersion_.load(std::memory_order_acquire);
			if (version == 1)
				return;   // no raising declaration was ever made: one atomic load, no lock (the default configuration's cost)
			int flag = -1;
			{
				std::lock_guard<std::mutex> lock(externalMutex_);
				RaiseSeen* seen = nullptr;
				for (RaiseSeen& r : raiseSeen_)
					if (r.host == host)
						seen = &r;
				if (seen != nullptr && seen->version == version)
					return;
				const std::string now = RaiseReasonLocked(host);
				const bool nowWantsGpu = RaisingWantsGpuLocked(host);
				if (seen == nullptr)
				{
					RaiseSeen r;
					r.host = host;
					raiseSeen_.push_back(r);
					seen = &raiseSeen_.back();
				}
				if (now == seen->applied && nowWantsGpu == seen->appliedWantsGpu)
				{
					seen->version = version;   // nothing to change for this host: the configured state (or the raise in force) stays
					return;
				}
				flag = seen->originalFlag;
			}
			Reconcile(host, flag);
		}

		bool SkeletonModule::CachedSettings(const void* host, Settings& out, std::string& problem) const
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			for (const RaiseSeen& r : raiseSeen_)
				if (r.host == host && r.haveSettings)
				{
					out = r.settings;
					problem = r.settingsProblem;
					return true;
				}
			return false;
		}

		void SkeletonModule::StoreSettings(const void* host, const Settings& settings, const std::string& problem)
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			RaiseSeen* seen = nullptr;
			for (RaiseSeen& r : raiseSeen_)
				if (r.host == host)
					seen = &r;
			if (!seen)
			{
				raiseSeen_.emplace_back();
				seen = &raiseSeen_.back();
				seen->host = host;
			}
			seen->haveSettings = true;
			seen->settings = settings;
			seen->settingsProblem = problem;
		}

		void SkeletonModule::ClearCachedSettings(const void* host)
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			for (RaiseSeen& r : raiseSeen_)
				if (r.host == host)
				{
					r.haveSettings = false;
					r.settings = Settings();
					r.settingsProblem.clear();
				}
		}

		void SkeletonModule::EraseRaiseSeen(const void* host)
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			for (auto it = raiseSeen_.begin(); it != raiseSeen_.end(); ++it)
				if (it->host == host)
				{
					raiseSeen_.erase(it);
					break;
				}
		}

		size_t SkeletonModule::EraseExternal(const void* host)
		{
			size_t erased = 0;
			bool aheadMoved = false;
			{
				std::lock_guard<std::mutex> lock(externalMutex_);
				bool raising = false;
				for (size_t i = 0; i < external_.size();)
				{
					if (external_[i].host == host)
					{
						raising = raising || RaisingLocked(external_[i]);
						const bool hadAhead = external_[i].aheadNeed > 0u;
						external_.erase(external_.begin() + static_cast<std::ptrdiff_t>(i));
						if (hadAhead)
						{
							externalAheadCount_.fetch_sub(1u, std::memory_order_release);
							aheadMoved = true;
						}
						++erased;
					}
					else
						++i;
				}
				if (erased != 0)
				{
					externalVersion_.fetch_add(1, std::memory_order_release);
					// GF-P2b S3 / P-04: the declaring components learn that their entry went (ExternalErasures), the tap generation untouched.
					// Bounded 64-entry LRU (never erased on GpuReleased; evicts oldest entry only when full).
					bool counted = false;
					for (size_t i = 0; i < externalErasures_.size(); ++i)
						if (externalErasures_[i].first == host)
						{
							std::pair<const void*, uint64_t> item = externalErasures_[i];
							++item.second;
							externalErasures_.erase(externalErasures_.begin() + static_cast<std::ptrdiff_t>(i));
							externalErasures_.push_back(item);
							counted = true;
							break;
						}
					if (!counted)
					{
						if (externalErasures_.size() >= kMaxExternalErasures)
							externalErasures_.erase(externalErasures_.begin());
						externalErasures_.push_back(std::make_pair(host, uint64_t(1)));
					}
				}
				if (raising)
					raiseVersion_.fetch_add(1, std::memory_order_release);
			}
			if (erased != 0 && host != nullptr)
			{
				const std::shared_ptr<MemoHost> mh = MemoEntryOf(host);
				const uint32_t rtid = aheadMoved ? RenderTidOf(host) : 0u;
				if (aheadMoved && mh && mh->memo && mh->memo->Seals() > 0 && rtid != 0u
					&& static_cast<uint32_t>(GetCurrentThreadId()) == rtid)
				{
					DeriveMemoWindow(host, mh, mh->memo->Window().current, LaneStateOf(host), false);
				}
				else
				{
					const bool isOrig = Vpv::Hub::ExtensionHub::Instance().OriginalPathway(host);
					SyncChromaAheadDemand(host, mh ? mh->memo.get() : nullptr, isOrig);
				}
			}
			return erased;
		}

		uint64_t SkeletonModule::ExternalErasures(const void* host) const
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			for (const std::pair<const void*, uint64_t>& e : externalErasures_)
				if (e.first == host)
					return e.second;
			return 0;
		}

		DitherNeedGpuInputs SkeletonModule::ReadDitherNeedGpuInputs(const void* host, uint64_t seq) const
		{
			DitherNeedGpuInputs out;
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			if (!st || !st->active.load(std::memory_order_acquire) || seq == 0)
				return out;
			const std::shared_ptr<Bundle> b = std::atomic_load(&st->bundle);
			if (!b || !b->wiring.dispatcher || !st->dispatcher || b->wiring.dispatcher != st->dispatcher.get())
				return out;
			const SkeletonGpuDispatcher* disp = b->wiring.dispatcher;
			const int w = static_cast<int>(b->dims.width);
			const int h = static_cast<int>(b->dims.height);
			if (w <= 0 || h <= 0)
				return out;
			const int B = RegionEvidence::BlockSizeFor(h);
			const RegionEvidence::Grid g = RegionEvidence::MakeGrid(w, h, B);
			out.srcW = w;
			out.srcH = h;
			out.gridW = g.gw;
			out.gridH = g.gh;
			out.blockPx = B;

			const std::shared_ptr<VpSkeleton::LaneState> ls = b->lane.State();
			auto ringParityOk = [&ls](VpSkeleton::ProductId pid, const VpLaneProducts::GpuProductTextures* set) -> bool {
				if (!ls || !ls->graph.valid || !set)
					return false;
				const int ni = ls->IndexOf(pid);
				return ni >= 0 && set->RingBuffers() == size_t(ls->graph.nodes[size_t(ni)].ring);
			};

			const AnalysisLane::ProductRead r10 = b->lane.ReadOf(VpSkeleton::kP10GrainSplit, seq);
			if (r10.state == AnalysisLane::ProductRead::Ring || r10.state == AnalysisLane::ProductRead::Live)
			{
				if (const VpLaneProducts::GpuProductTextures* set10 = disp->TexturesOf(VpSkeleton::kP10GrainSplit))
				{
					// Compact layout: [splitA, splitB, blocks] (term 2); Full layout: [split, blocks] (term 1).
					const size_t blocksTerm = b->wiring.compactGrain ? 2u : 1u;
					const bool ringOk = r10.state != AnalysisLane::ProductRead::Ring
						|| ringParityOk(VpSkeleton::kP10GrainSplit, set10);
					if (ringOk && r10.info.index >= 0 && blocksTerm < set10->TermCount())
					{
						const pl_tex tex = r10.state == AnalysisLane::ProductRead::Ring
							? set10->Ring(static_cast<size_t>(r10.info.index), blocksTerm)
							: set10->Live(static_cast<size_t>(r10.info.index), blocksTerm);
						if (tex != nullptr)
						{
							out.gsBlocks = tex;
							out.grainSeq = seq;
							out.haveGrain = true;
						}
					}
				}
			}

			const AnalysisLane::ProductRead r11 = b->lane.ReadOf(VpSkeleton::kP11RegionBlockStats, seq);
			if (r11.state == AnalysisLane::ProductRead::Ring || r11.state == AnalysisLane::ProductRead::Live)
			{
				if (const VpLaneProducts::GpuProductTextures* set11 = disp->TexturesOf(VpSkeleton::kP11RegionBlockStats))
				{
					const bool ringOk = r11.state != AnalysisLane::ProductRead::Ring
						|| ringParityOk(VpSkeleton::kP11RegionBlockStats, set11);
					if (ringOk && r11.info.index >= 0 && set11->TermCount() >= DitherNeedGpuInputs::kPrecursors)
					{
						bool allOk = true;
						for (size_t t = 0; t < DitherNeedGpuInputs::kPrecursors; ++t)
						{
							const pl_tex tex = r11.state == AnalysisLane::ProductRead::Ring
								? set11->Ring(static_cast<size_t>(r11.info.index), t)
								: set11->Live(static_cast<size_t>(r11.info.index), t);
							out.precursors[t] = tex;
							if (tex == nullptr)
								allOk = false;
						}
						if (allOk)
						{
							out.evidenceSeq = seq;
							out.haveEvidence = true;
						}
					}
				}
			}
			return out;
		}

		void SkeletonModule::SyncDitherNeedDisplayFacts(const void* host, const DitherNeedDisplayFacts& facts)
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			if (!st || !st->dispatcher)
				return;
			// Change-only so LightLevelKernel's LUT generation only bumps when display facts actually change (POD1-M7: zero per-frame heap alloc;
			// CB-C-4: a field-by-field comparison, not a size-limited formatted key).
			if (st->haveDisplayFacts && SameDisplayFactsKey(st->lastDisplayFacts, facts))
				return;
			st->lastDisplayFacts = facts;
			st->haveDisplayFacts = true;

			if (VpLaneProducts::IProductKernel* k11 = st->dispatcher->KernelOf(VpSkeleton::kP11RegionBlockStats))
			{
				auto* region = static_cast<VpLaneProducts::RegionStatsKernel*>(k11);
				RegionEvidence::VisibilityParams vis;
				vis.displayPeakNits = facts.displayPeakNits;
				vis.weber = facts.weber;
				const double darkFloor = facts.displayBlackNits + facts.ambientNits;
				if (darkFloor > 0.0)
					vis.darkNits = darkFloor;
				region->SetDisplayFacts(facts.regionTransfer, facts.sdrWhiteNits, vis);
			}
			if (VpLaneProducts::IProductKernel* k12 = st->dispatcher->KernelOf(VpSkeleton::kP12LightLevel))
			{
				auto* light = static_cast<VpLaneProducts::LightLevelKernel*>(k12);
				LightLevel::Settings ls;
				ls.weber = facts.weber;
				ls.ambientNits = facts.ambientNits;
				ls.sdrTargetNits = facts.llSdrTargetNits;
				ls.sdrBlackNits = facts.llSdrBlackNits;
				ls.displayWhiteNits = facts.sdrWhiteNits;
				ls.displayBlackNits = facts.displayBlackNits;
				ls.transfer = facts.llTransfer == 1 ? LightLevel::Transfer::Srgb
					: facts.llTransfer == 2 ? LightLevel::Transfer::Power : LightLevel::Transfer::Bt1886;
				ls.gammaPower = facts.llGammaPower;
				ls.toneMapping = facts.llToneMapping;
				ls.quality = facts.llQuality;
				ls.shape.knee = facts.llSdrToneKnee;
				ls.shape.headroom = facts.llSdrToneHeadroom;
				ls.shape.kneeStart = facts.llSdrToneKneeStart;
				ls.shape.kneeStrength = facts.llSdrToneKneeStrength;

				LightLevel::Context lc;
				lc.kind = facts.llContextKind == 1 ? LightLevel::Context::HdrPassthrough
					: facts.llContextKind == 2 ? LightLevel::Context::HdrToSdr : LightLevel::Context::Sdr;
				lc.fullRange = facts.llFullRange;
				lc.sourcePeakNits = facts.llSourcePeakNits;
				lc.sourceMinNits = facts.llSourceMinNits;
				lc.displayPeakNits = facts.displayPeakNits;
				lc.dynamicPeakNits = facts.llDynamicPeakNits;
				light->SetSettings(ls, lc);
			}
		}

		VpLaneProducts::LightLevelKernel* SkeletonModule::LightLevelKernelOf(const void* host)
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			if (!st || !st->dispatcher)
				return nullptr;
			return static_cast<VpLaneProducts::LightLevelKernel*>(st->dispatcher->KernelOf(VpSkeleton::kP12LightLevel));
		}

		void SkeletonModule::SetSealObserver(const void* host, SealObserver observer)
		{
			if (!host)
				return;
			if (!observer)
			{
				if (const std::shared_ptr<HostRecord> rec = records_.Find(host))
					std::atomic_store(&rec->sealObserver, std::shared_ptr<const SealObserver>());
				return;
			}
			if (const std::shared_ptr<HostRecord> rec = RecordOf(host, true))
				std::atomic_store(&rec->sealObserver, std::make_shared<const SealObserver>(std::move(observer)));
		}

		void SkeletonModule::SetExternalLiveFill(const void* host, ExternalLiveFill fill)
		{
			if (!host)
				return;
			if (!fill)
			{
				if (const std::shared_ptr<HostRecord> rec = records_.Find(host))
					std::atomic_store(&rec->externalLiveFill, std::shared_ptr<const ExternalLiveFill>());
				return;
			}
			if (const std::shared_ptr<HostRecord> rec = RecordOf(host, true))
				std::atomic_store(&rec->externalLiveFill, std::make_shared<const ExternalLiveFill>(std::move(fill)));
		}

		size_t SkeletonModule::ExternalEntriesOf(const void* host) const
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			size_t n = 0;
			for (const ExternalEntry& e : external_)
				n += e.host == host ? 1u : 0u;
			return n;
		}

		void SkeletonModule::ClearExternalDemand(const void* host, const void* owner)
		{
			bool cleared = false;
			bool aheadMoved = false;
			{
				std::lock_guard<std::mutex> lock(externalMutex_);
				for (size_t i = 0; i < external_.size(); ++i)
					if (external_[i].host == host && external_[i].owner == owner)
					{
						const bool raising = RaisingLocked(external_[i]);
						const bool hadAhead = external_[i].aheadNeed > 0u;
						external_.erase(external_.begin() + static_cast<std::ptrdiff_t>(i));
						if (hadAhead)
						{
							externalAheadCount_.fetch_sub(1u, std::memory_order_release);
							aheadMoved = true;
						}
						externalVersion_.fetch_add(1, std::memory_order_release);
						if (raising)
							raiseVersion_.fetch_add(1, std::memory_order_release);   // withdrawn: the host's next Begin lowers the lane / store again
						cleared = true;
						break;
					}
			}
			if (cleared && host != nullptr)
			{
				const std::shared_ptr<MemoHost> mh = MemoEntryOf(host);
				const uint32_t rtid = aheadMoved ? RenderTidOf(host) : 0u;
				if (aheadMoved && mh && mh->memo && mh->memo->Seals() > 0 && rtid != 0u
					&& static_cast<uint32_t>(GetCurrentThreadId()) == rtid)
				{
					DeriveMemoWindow(host, mh, mh->memo->Window().current, LaneStateOf(host), false);
				}
				else
				{
					const bool isOrig = Vpv::Hub::ExtensionHub::Instance().OriginalPathway(host);
					SyncChromaAheadDemand(host, mh ? mh->memo.get() : nullptr, isOrig);
				}
			}
		}

		// Adds this host's external consumers (ids not already in `consumers`: the first wins, the rest are counted) and products.
		bool SkeletonModule::CollectExternal(const void* host, std::vector<VpSkeleton::ConsumerDecl>& consumers,
			std::vector<VpSkeleton::ProductId>& products, bool& wantsCameraFit, size_t& duplicates) const
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			bool any = false;
			for (const ExternalEntry& e : external_)
			{
				if (e.host != host)
					continue;
				any = true;
				for (const VpSkeleton::ConsumerDecl& c : e.consumers)
				{
					bool taken = false;
					for (const VpSkeleton::ConsumerDecl& have : consumers)
						taken = taken || have.id == c.id;
					if (taken)
					{
						++duplicates;
						continue;
					}
					consumers.push_back(c);
					// Owner 2026-12-09 (TD Pre-Compute Contract, superseding OD:1189): active TD is a standalone
					// motion/camera starter (off & Original withdraw TD's demand completely).
					wantsCameraFit = wantsCameraFit || ReadsCameraProduct(c);
				}
				for (VpSkeleton::ProductId p : e.products)
				{
					bool have = false;
					for (VpSkeleton::ProductId q : products)
						have = have || q == p;
					if (!have)
						products.push_back(p);
				}
			}
			return any;
		}

		FeedCounters SkeletonModule::FeedCountersOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			return st ? st->feed : FeedCounters();
		}

		P2LaneFeed::Counters SkeletonModule::P2FeedCountersOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			const std::shared_ptr<P2LaneFeed> feed = st ? std::atomic_load(&st->p2Feed) : nullptr;
			return feed ? feed->Read() : P2LaneFeed::Counters();
		}

		bool SkeletonModule::EngineFieldFactsOf(const void* host, uint64_t seq, EngineFieldFacts& out) const
		{
			out = EngineFieldFacts();
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			if (!st || seq == 0)
				return false;
			const EngineFieldFacts& f = st->facts[static_cast<size_t>(seq % kFactsRing)];
			if (f.seq != seq)
				return false;
			out = f;
			return true;
		}

		void SkeletonModule::RetryEngineFeedForTesting(const void* host)
		{
			if (const std::shared_ptr<HostState> st = LaneStateOf(host))
				FeedEngine(*st, true);
		}

		// =========================================================================
		// 9. U7 Scene Classification, Fade-Run Tracking & Scene Product
		// =========================================================================

		// The scene of `seq`: the sequence law's verdict (U7 v2, the renderer's CutTracker over the P4 records) and the fade over `seq - 1` ->
		// `seq` (U7 v3: the pair law's OR the multi-frame law's, SceneRunBefore / FoldFadeRun). This is the classification only; the SCENE
		// PRODUCT (SceneOf / FillScene below) stores its delivered cut / fade in the frame-analysis store's scene group once per frame and
		// serves readers from there.
		namespace
		{
			// The U7 fade run that ends at P4(seq - 1) = `prev` (get-or-compute, rule 2): the ring's entry when it ends at that very record
			// (the seal classifies every frame in order, so this is the normal case); else rebuilt forward from the older P4 records the lane
			// still holds (at most kSceneRunRing - 1 pairs back, inside the P4 read lag kScenePrimeFrames, starting from a ring entry that
			// ends at the oldest of them, or from an empty run); nothing older readable: an empty run, i.e. the pair law alone for this pair.
			// Thread ownership: called exclusively by SceneFactsFor under st.sceneRunMutex — primarily synchronously on the Renderer render
			// thread via SkeletonModule::Begin -> FillScene -> SceneFactsFor (at each frame's seal, before st.renderBeginUs starts), plus
			// render-thread SceneOf consumers (DetailPulse / TextureRestore, AdaptiveDownscale, LedMeasurement) and possible off-render-thread
			// SceneOf / SceneFactsOf queries (e.g. LED look-ahead walk).
			// The rebuild is NOT always equivalent to the ring path: unless it joins a ring entry or reaches the first frame (P4(1)), its run
			// starts at most kSceneRunRing - 1 pairs back, so less gain has built up and a slow fade can be found later. That reduced-evidence
			// path is counted (sceneRunReduced, SceneCounters::fadeRunReduced, the "Skeleton scene" status line, rule 5); an exact rebuild
			// is counted as sceneRunRebuilt. Rebuild latency is measured only on the ring-miss rebuild path (zero clock overhead on ring hits).
			VpUnit::CutFadeJudge::FadeRun SceneRunBefore(HostState& st, Bundle& b, uint64_t seq, const VpLaneProducts::SourceStatsRecord& prev, bool ahead)
			{
				using VpUnit::CutFadeJudge::FadeRun;
				const auto entryEndingAt = [&st](uint64_t s, const VpLaneProducts::SourceStatsRecord& r, FadeRun& out) {
					// The render ring first, then the ahead ring (S2b C1): whichever holds the run that ends at this very record.
					const HostState::SceneRunEntry* const rings[2] = { st.sceneRuns, st.sceneRunsAhead };
					for (const HostState::SceneRunEntry* ring : rings)
					{
						const HostState::SceneRunEntry& en = ring[static_cast<size_t>(s % kSceneRunRing)];
						if (en.seq == s && VpUnit::CutFadeJudge::FadeRunEndsAt(en.run, r))
						{
							out = en.run;
							return true;
						}
					}
					return false;
				};
				FadeRun run;
				if (entryEndingAt(seq - 1, prev, run))
					return run;
				if (seq <= 2)
					return run;
				const auto rebuildT0 = std::chrono::steady_clock::now();
				// recs[i] = P4(seq - 1 - i); the oldest one is P4(oldest).
				std::vector<VpLaneProducts::SourceStatsRecord> recs(1, prev);
				uint64_t oldest = seq - 1;
				FadeRun start;
				bool joined = false;
				while (recs.size() < kSceneRunRing && oldest > 1)
				{
					VpLaneProducts::SourceStatsRecord older;
					if (!ReadP4(b, oldest - 1, &older))
						break;
					recs.push_back(older);
					--oldest;
					if (entryEndingAt(oldest, recs.back(), start))
					{
						joined = true;
						break;
					}
				}
				run = start;
				VpUnit::CutFadeJudge::AlignedPairCache cache;
				for (size_t i = recs.size() - 1; i > 0; --i)
				{
					const uint64_t pairSeq = seq - static_cast<uint64_t>(i);
					// Attribute each rebuilt pair's U7 call to its own sequence (pairSeq) and retain the folded entry in the
					// ring so a subsequent SceneFactsFor(pairSeq) reuses it instead of recomputing ClassifyEvents.
					const ::ComputeOnce::FrameScope pairScope(static_cast<int64_t>(pairSeq), "scene", 2);
					VpLaneProducts::EventSignals e = VpUnit::CutFadeJudge::ClassifyEvents(recs[i], recs[i - 1], false, false, &cache);
					const VpLaneProducts::EventSignals rawE = e;
					double stepKeep = 1.0;
					const bool stepFade = VpUnit::CutFadeJudge::FoldFadeRun(recs[i], recs[i - 1], e, run, &stepKeep, &cache);
					const double pairFadeKeep = VpUnit::CutFadeJudge::FrameFadeKeep(recs[i], recs[i - 1], e.fade, stepFade, stepKeep);
					e.fade = stepFade || e.fade;
					HostState::SceneRunEntry& stepEntry = (ahead ? st.sceneRunsAhead : st.sceneRuns)[static_cast<size_t>(pairSeq % kSceneRunRing)];
					stepEntry.seq = pairSeq;
					stepEntry.hasPair = true;
					stepEntry.prevPrint = PairRecordPrint(recs[i]);
					stepEntry.curPrint = PairRecordPrint(recs[i - 1]);
					stepEntry.events = e;
					stepEntry.rawPairEvents = rawE;
					stepEntry.fadeKeep = pairFadeKeep;
					stepEntry.run = run;
				}
				const auto elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(
					std::chrono::steady_clock::now() - rebuildT0).count();
				const uint64_t us = elapsedUs > 0 ? static_cast<uint64_t>(elapsedUs) : 0u;
				st.sceneRunRebuildUsTotal.fetch_add(us, std::memory_order_relaxed);
				st.sceneRunRebuildUsLast.store(us, std::memory_order_relaxed);
				uint64_t prevMax = st.sceneRunRebuildUsMax.load(std::memory_order_relaxed);
				while (us > prevMax && !st.sceneRunRebuildUsMax.compare_exchange_weak(
					prevMax, us, std::memory_order_relaxed, std::memory_order_relaxed))
				{
				}
				// Publish rebuild count with release ordering AFTER timing updates so concurrent readers acquiring
				// sceneRunRebuilt / sceneRunReduced never observe a nonzero rebuild count with 0.00 ms timing.
				// Exact when the walk joined a ring entry or reached the stream's first frame (nothing earlier to know); else reduced evidence.
				if (joined || oldest <= 1)
					st.sceneRunRebuilt.fetch_add(1, std::memory_order_release);
				else
					st.sceneRunReduced.fetch_add(1, std::memory_order_release);
				return run;
			}

			// HIGH-3c: Thread-safe, non-mutating check whether `targetSeq` has either a published/cached P4 record
			// or an available P1/source frame from which P4 can be computed, so SceneFactsFor never invokes
			// memo->Acquire(kP4SourceStats, droppedSeq, Cpu) across a backlog-flush gap and poisons kP1HalfLuma / kP4SourceStats
			// with OwnerDeclined.
			bool HasP4OrSource(const Bundle& bundle, uint64_t targetSeq)
			{
				if (targetSeq == 0)
					return false;
				if (bundle.memo && bundle.memo->IsDropped(targetSeq))
					return false;
				if (bundle.memo && bundle.memo->HasReadyCpu(VpSkeleton::kP4SourceStats, targetSeq))
					return true;
				const std::shared_ptr<VpSkeleton::LaneState> ls = bundle.lane.State();
				bool p4Released = false;
				if (ls)
				{
					const VpIndicator::Indicator* ind = ls->indicator;
					if (ls->table)
					{
						if (const VpSkeleton::SlotSet* s4 = ls->table->Find(VpSkeleton::kP4SourceStats))
						{
							const VpSkeleton::Node* n4 = ls->table->NodeOf(VpSkeleton::kP4SourceStats);
							if (VpSkeleton::PublishedSlotValid(*s4, targetSeq, ind, n4 ? n4->reads : ~VpIndicator::CounterMask(0)))
								return true;
							if (targetSeq >= ls->firstSeq && targetSeq <= VpSkeleton::kSlotSeqMask - s4->Ring())
							{
								const VpSkeleton::SlotState s4s = s4->StateOf(targetSeq);
								p4Released = (s4s == VpSkeleton::SlotState::Released || s4s == VpSkeleton::SlotState::ReleasedLaneOwned);
							}
						}
						if (!p4Released)
						{
							if (const VpSkeleton::SlotSet* s1 = ls->table->Find(VpSkeleton::kP1HalfLuma))
							{
								const VpSkeleton::Node* n1 = ls->table->NodeOf(VpSkeleton::kP1HalfLuma);
								if (VpSkeleton::PublishedSlotValid(*s1, targetSeq, ind, n1 ? n1->reads : ~VpIndicator::CounterMask(0)))
									return true;
							}
						}
					}
					if (!p4Released && ls->ring && ls->ring->Find(targetSeq, nullptr))
						return true;
				}
				if (!p4Released && bundle.memo && bundle.memo->HasReadyCpu(VpSkeleton::kP1HalfLuma, targetSeq))
					return true;
				if (ls && ls->table)
				{
					const VpIndicator::Indicator* ind = ls->indicator;
					const bool handedOver = (ind != nullptr && ind->HandedOver());
					if (!handedOver)
					{
						if (const std::shared_ptr<const VpSkeleton::CarriedCpuCache> carried = bundle.lane.CarriedCpu())
						{
							const int p4Idx = ls->IndexOf(VpSkeleton::kP4SourceStats);
							const size_t p4Bytes = (p4Idx >= 0 && static_cast<size_t>(p4Idx) < ls->bufs.size() && ls->bufs[static_cast<size_t>(p4Idx)])
								? ls->bufs[static_cast<size_t>(p4Idx)]->Bytes() : size_t(0);
							const VpSkeleton::SlotSet* s4 = ls->table->Find(VpSkeleton::kP4SourceStats);
							if (p4Bytes > 0 && s4 != nullptr && !VpSkeleton::SlotBlocksCarried(*s4, targetSeq)
								&& carried->Find(VpSkeleton::kP4SourceStats, targetSeq, p4Bytes, ind))
								return true;
							if (!p4Released)
							{
								const int p1Idx = ls->IndexOf(VpSkeleton::kP1HalfLuma);
								const size_t p1Bytes = (p1Idx >= 0 && static_cast<size_t>(p1Idx) < ls->bufs.size() && ls->bufs[static_cast<size_t>(p1Idx)])
									? ls->bufs[static_cast<size_t>(p1Idx)]->Bytes() : size_t(0);
								const VpSkeleton::SlotSet* s1 = ls->table->Find(VpSkeleton::kP1HalfLuma);
								if (p1Bytes > 0 && s1 != nullptr && !VpSkeleton::SlotBlocksCarried(*s1, targetSeq)
									&& carried->Find(VpSkeleton::kP1HalfLuma, targetSeq, p1Bytes, ind))
									return true;
							}
						}
					}
				}
				return false;
			}

			// SceneFactsOf's body; `done` (may be nullptr) gets the frames whose confirmed sequence verdict arrived in this call.
			// `ahead` (GF-P2a S2b): `seq` is ahead of the render seal (SkeletonMemo::AheadOfSeal). Its fade run is folded as usual and kept in
			// the AHEAD ring (sceneRunsAhead, C1), never in sceneRuns: an ahead frame 8+ out would overwrite the render frames' entries, and
			// their runs would then be rebuilt with reduced evidence (sceneRunReduced). With the store on the walk front is usually the only
			// fill of a frame (the seal finds its confirmed group), so the ahead ring is what keeps that chain exact.
			bool SceneFactsFor(HostState& st, Bundle& bundle, uint64_t seq, SceneFacts& out, std::vector<uint64_t>* done, bool ahead)
			{
				out = SceneFacts();
				if (seq < 2)
				{
					out.why = "no previous frame";
					return false;
				}
				// GET-OR-COMPUTE-AND-PUBLISH (OD 11-12 17:26 / 11-13 13:34): P4 of both frames is ASKED for through the renderer's memo, not peeked.
				// A sealed / live slot is served through the lane binder exactly as ReadOf did; a frame AHEAD of the seal makes P4 in the lane's own
				// slot now (or reuses the published one, never twice); off the render thread the lane's published bytes are copied. Both results
				// stay alive (their pins) until both records are decoded.
				// C5-SKREDS: the sequence judge below reads P4 of every frame from its tracker's newest up to `seq` (ReadP4, a peek); a frame
				// between the seal and seq - 1 that nobody asked for yet would be unreadable and END the judge's part there (its rule), so an
				// ahead frame would be judged without its context (a real cut two frames ahead of the seal judged no cut). On the render
				// thread those frames are got-or-computed too, in order, through the same memo (made once: the seal later accepts them).
				if (ahead && seq >= 3 && bundle.memo->OnRenderThread())
				{
					uint64_t first = seq - 1;
					while (first > 1 && seq - first < kScenePrimeFrames && bundle.memo->AheadOfSeal(first - 1))
						--first;
					for (uint64_t s = first; s + 1 < seq; ++s)
						if (HasP4OrSource(bundle, s))
							(void)bundle.memo->Acquire(VpSkeleton::kP4SourceStats, s, VpSkeleton::AcquireForm::Cpu);   // the record stays in its slot / spot
				}
				// HIGH-3c: verify both `seq` and `seq - 1` have source/P1/P4 before Acquire so a dropped frame across a
				// backlog-flush gap returns cleanly (counted as sceneNotReady by Begin) instead of latching OwnerDeclined.
				if (!HasP4OrSource(bundle, seq))
				{
					VpSkeleton::AcquireCause admitCause = VpSkeleton::AcquireCause::None;
					out.why = !bundle.memo->CheckAheadAdmitted(VpSkeleton::kP4SourceStats, seq, admitCause)
						? VpSkeleton::Token(admitCause)
						: "source frame dropped or unavailable";
					return false;
				}
				if (!HasP4OrSource(bundle, seq - 1))
				{
					VpSkeleton::AcquireCause admitCause = VpSkeleton::AcquireCause::None;
					out.why = !bundle.memo->CheckAheadAdmitted(VpSkeleton::kP4SourceStats, seq - 1, admitCause)
						? VpSkeleton::Token(admitCause)
						: "previous frame dropped or unavailable";
					return false;
				}
				const VpSkeleton::AcquireResult cur = bundle.memo->Acquire(VpSkeleton::kP4SourceStats, seq, VpSkeleton::AcquireForm::Cpu);
				const VpSkeleton::AcquireResult prev = bundle.memo->Acquire(VpSkeleton::kP4SourceStats, seq - 1, VpSkeleton::AcquireForm::Cpu);
				VpLaneProducts::SourceStatsRecord a, c;
				if (!cur.Ok() || !prev.Ok() || cur.cpu == nullptr || prev.cpu == nullptr || cur.cpuBytes != VpLaneProducts::kStatsBytes ||
					prev.cpuBytes != VpLaneProducts::kStatsBytes || !VpLaneProducts::ReadSourceStats(prev.cpu, prev.cpuBytes, &a) ||
					!VpLaneProducts::ReadSourceStats(cur.cpu, cur.cpuBytes, &c))
				{
					const VpSkeleton::AcquireResult& bad = !cur.Ok() ? cur : prev;
					out.why = !bad.Ok() ? VpSkeleton::Token(bad.cause) : "P4 record unreadable";
					return false;
				}
				// Scene EVENTS (cut / fade / flash) are scene facts: classified from the P4 records alone. This function reads NO validity source
				// (no VpIndicator::TemporalValid, no Indicator at all): whether a vector pair is usable across a resync is answered only by the P5a
				// MotionValidity facade (coordinator ruling 2026-11-08; tools/test_check_shared_units.py test_scene_facts_reads_no_validity_source).
				// Intentionally retains the literal 4-argument VpLaneProducts::ClassifyEvents(a, c, false, false) call pinned by
				// test_scene_facts_reads_no_validity_source; SceneRunBefore's 7-pair rebuild loop wires AlignedPairCache directly through
				// VpUnit::CutFadeJudge::ClassifyEvents, and FoldFadeRun eliminates its internal redundant AlignGrid calls via FitGridFadeAligned.
				VpLaneProducts::EventSignals e;
				VpLaneProducts::EventSignals rawPairEvents;
				double fadeKeep = 1.0;
				{
					// U7 v3: the multi-frame fade law folds this pair into the run that ends at P4(seq - 1); the run that ends here is kept for
					// seq + 1. The run is ended by the pair law's cut / flash (the law as designed: one record pair at a time, independent of
					// the sequence verdict's one-frame delivery); a sequence-law cut still restarts every consumer whatever the fade says.
					// The frame's history keep (the partial reset, owner 2026-11-15) comes from the same fold: CutFadeJudge::FrameFadeKeep.
					std::lock_guard<std::mutex> runLock(st.sceneRunMutex);
					const uint64_t prevPrint = PairRecordPrint(a);
					const uint64_t curPrint = PairRecordPrint(c);
					const HostState::SceneRunEntry* hit = nullptr;
					const HostState::SceneRunEntry* const rings[2] = { st.sceneRuns, st.sceneRunsAhead };
					for (const HostState::SceneRunEntry* ring : rings)
					{
						const HostState::SceneRunEntry& en = ring[static_cast<size_t>(seq % kSceneRunRing)];
						if (en.seq == seq && en.hasPair && en.prevPrint == prevPrint && en.curPrint == curPrint
							&& VpUnit::CutFadeJudge::FadeRunEndsAt(en.run, c))
						{
							hit = &en;
							break;
						}
					}
					if (hit != nullptr)
					{
						e = hit->events;
						rawPairEvents = hit->rawPairEvents;
						fadeKeep = hit->fadeKeep;
						if (!ahead && hit != &st.sceneRuns[static_cast<size_t>(seq % kSceneRunRing)])
							st.sceneRuns[static_cast<size_t>(seq % kSceneRunRing)] = *hit;
					}
					else
					{
						// Attribute U7 ClassifyEvents to `seq` even when SceneOf/SceneFactsOf is called ahead of seal
						// (e.g. SourceAheadWalk after AfterPresent of an earlier frame) or off the render thread.
						const ::ComputeOnce::ThreadFrame tf = ::ComputeOnce::Current();
						const bool sameFrame = tf.seq == static_cast<int64_t>(seq) && tf.context != nullptr;
						const ::ComputeOnce::FrameScope u7Scope(static_cast<int64_t>(seq),
							sameFrame ? tf.context : "scene", sameFrame ? tf.contextId : (ahead ? 1 : 0));
						e = VpLaneProducts::ClassifyEvents(a, c, false, false);
						rawPairEvents = e;
						VpUnit::CutFadeJudge::FadeRun run = SceneRunBefore(st, bundle, seq, a, ahead);
						double runKeep = 1.0;
						const bool runFade = VpUnit::CutFadeJudge::FoldFadeRun(a, c, e, run, &runKeep);
						fadeKeep = VpUnit::CutFadeJudge::FrameFadeKeep(a, c, e.fade, runFade, runKeep);
						e.fade = runFade || e.fade;
						// S2b C1: an ahead frame keeps its run in the ahead ring (the walk front chains exactly; render entries are never clobbered).
						HostState::SceneRunEntry& kept = (ahead ? st.sceneRunsAhead : st.sceneRuns)[static_cast<size_t>(seq % kSceneRunRing)];
						kept.seq = seq;
						kept.hasPair = true;
						kept.prevPrint = prevPrint;
						kept.curPrint = curPrint;
						kept.events = e;
						kept.rawPairEvents = rawPairEvents;
						kept.fadeKeep = fadeKeep;
						kept.run = run;
					}
				}
				// U7 v2: cut / flash / cutPossible / strength from the sequence law (the renderer's tracker).
				VpUnit::CutFadeJudge::CutVerdict v;
				{
					std::lock_guard<std::mutex> lock(st.sceneMutex);
					v = SceneVerdictLocked(st, bundle, seq, done, &rawPairEvents, ahead);
				}
				if (!v.known)
				{
					out.why = "P4 record unreadable";   // the sequence judge could not read the frame's record (15c-code: why names every miss)
					return false;
				}
				out.valid = true;
				out.cut = v.cut;
				out.cutPossible = v.candidate;
				out.flash = v.flash;
				out.fadeBoundaryCompleted = v.fadeBoundaryCompleted;
				out.confirmed = v.confirmed;
				out.gridLaw = v.gridLaw;
				out.cutStrength = v.strength;
				out.pairCut = e.cut;
				out.pairCutPossible = e.cutPossible;
				out.pairFlash = e.flash;
				out.fade = e.fade;
				out.fadeKeep = static_cast<float>(fadeKeep);
				out.histDistance = e.histDistance;
				out.prevMean = a.mean;
				out.curMean = c.mean;
				out.prevSpread = a.p99 > a.p01 ? a.p99 - a.p01 : 0u;
				out.curSpread = c.p99 > c.p01 ? c.p99 - c.p01 : 0u;
				out.rectFound = c.rectFound != 0;
				out.rectX0 = c.rectX0;
				out.rectY0 = c.rectY0;
				out.rectX1 = c.rectX1;
				out.rectY1 = c.rectY1;
				return true;
			}

			// The same, ahead-ness read from the renderer's memo now (SceneFactsOf).
			bool SceneFactsFor(HostState& st, Bundle& bundle, uint64_t seq, SceneFacts& out, std::vector<uint64_t>* done)
			{
				return SceneFactsFor(st, bundle, seq, out, done, bundle.memo->AheadOfSeal(seq));
			}
		}

		bool SkeletonModule::SceneFactsOf(const void* host, uint64_t seq, SceneFacts& out) const
		{
			out = SceneFacts();
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			if (!st)
			{
				out.why = "unknown renderer";
				return false;
			}
			const std::shared_ptr<Bundle> b = std::atomic_load(&st->bundle);
			if (!b || !b->memo)
			{
				out.why = "no analysis lane";
				return false;
			}
			return SceneFactsFor(*st, *b, seq, out, nullptr);   // 15c-code's memo Acquire of the P4 pair lives in SceneFactsFor (U7 v2 body)
		}

		// The scene product's one fill: judge the frame (SceneFactsFor), decide the delivered cut, write the store's scene group when the store
		// holds the frame's record and confirm the provisional groups of earlier frames. The same body serves the seal (Begin) and a reader that
		// arrives before the seal / with no record.
		bool SkeletonModule::FillScene(HostState& st, uint64_t seq, SceneAnswer* answer) const
		{
			FrameAnalysis::Scene scene;
			scene.origin = FrameAnalysis::SceneOrigin::Vp;
			bool cached = false;
			{
				std::lock_guard<std::mutex> lock(st.sceneMutex);
				if (st.sceneCacheValid && st.sceneCacheSeq == seq)
				{
					scene.cut = st.sceneCacheCut;
					scene.fade = st.sceneCacheFade;
					scene.cutLate = st.sceneCacheLate;
					scene.cutHere = st.sceneCacheHere;
					scene.flash = st.sceneCacheFlash;
					scene.cutPossible = st.sceneCacheCutPossible;
					scene.confirmed = st.sceneCacheConfirmed;
					scene.cutStrength = st.sceneCacheStrength;
					scene.fadeKeep = st.sceneCacheFadeKeep;
					scene.fadeBoundaryCompleted = st.sceneCacheFadeBoundaryCompleted;
					cached = true;
				}
			}
			// U7 v2: frames whose confirmed verdict arrived with this frame (normally seq - 1); their Vp groups are rewritten below.
			std::vector<uint64_t> done;
			bool ahead = false;   // MUST-7: this frame is ahead of the render seal (set below for a classified frame)
			// MUST-8: one hold of st.sceneMutex from the delivery decision through the store publish and the confirmation rewrite, so a
			// provisional publish of seq can never land after (or between) the rewrite of seq by a fill of seq + 1 on another thread.
			// Order: sceneMutex, then the store's own mutex (the store calls nothing back). SceneFactsFor runs before it (it locks itself).
			std::unique_lock<std::mutex> sceneLock(st.sceneMutex, std::defer_lock);
			if (!cached)
			{
				const std::shared_ptr<Bundle> b = std::atomic_load(&st.bundle);
				// MUST-7 (A20-C5 ruling (A), replacing GV's amendment): the fill is split by RENDER ORDER, not by thread. A frame ahead of
				// the render seal (the LED look-ahead walk) is classified and its own group published (computed once, found by the seal:
				// OD 2026-11-15), but it never claims an earlier frame's late cut except its natural predecessor's, never moves the late
				// search (sceneLastFilled) and never writes the render frame's sceneCache or the render sceneRuns ring (S2b: it keeps its run in sceneRunsAhead).
				ahead = b && b->memo && b->memo->AheadOfSeal(seq);
				// seq - 1 has had its render-order fill (it is not ahead of the seal itself).
				const bool prevRendered = ahead && seq > 1 && !b->memo->AheadOfSeal(seq - 1);
				SceneFacts f;
				if (!b || !b->memo)
					f.why = "no analysis lane";
				if (!b || !b->memo || !SceneFactsFor(st, *b, seq, f, &done, ahead) || !f.valid)
				{
					if (answer)
						answer->why = f.why;
					return false;
				}
				FrameAnalysis::Store* const deliveryStore = VpFrameAnalysis::SourceFrameTap::StoreFor(st.host);
				sceneLock.lock();   // MUST-8: held through the store publish and the confirmation rewrite below
				// Delivery (FrameAnalysis::Scene::cut): this frame's confirmed cut now, else the OLDEST confirmed cut since the last frame
				// judged that did not go out with its own group (it was provisional then): exactly once per cut. Normally that is frame
				// seq - 1 (one frame late); when frame c + 1 had no group (dropped, unsealed or no record) cut c is confirmed at the part end
				// and goes out with the next frame that has one (counted: sceneLateGap). Reach: a gap longer than the tracker's re-prime
				// span (kScenePrimeFrames) restarts the tracker, and a cut inside it is not judged at all (counted as a re-prime, refs/102b).
				// A provisional verdict never delivers a cut (on the
				// footage it holds false cuts the successor removes: refs/102b U7-accuracy).
				HostState::SceneVerdictSlot& own = st.sceneVerdicts[seq % HostState::kSceneVerdicts];
				const bool ownSlot = own.used && own.seq == seq;
				// MUST-8: SceneFactsFor judged outside this lock; a fill of seq + 1 on another thread may have confirmed this frame's
				// verdict since. Its confirmed verdict wins (never a downgrade: only a confirmed slot refreshes a provisional answer).
				if (ownSlot && own.v.known && own.v.confirmed && !f.confirmed)
				{
					f.confirmed = true;
					f.cut = own.v.cut;
					f.flash = own.v.flash;
					f.fadeBoundaryCompleted = own.v.fadeBoundaryCompleted;
					f.cutPossible = own.v.candidate;
					f.cutStrength = own.v.strength;
				}
				bool late = false;
				uint64_t nextUndelivered = 0;
				if (ownSlot && own.carriesLate)
					late = true;   // a re-fill of the same picture: the late cut it carried stays with it
				else if (ahead)
				{
					// MUST-7: an ahead fill claims only frame seq - 1's late cut (its natural successor's delivery), and only when that
					// frame's own group can no longer carry it: seq - 1 had its render-order fill already, or its Vp group is out (the `done`
					// rewrite below confirms it, so the seal skips it and the cut would otherwise be stranded). Anything older belongs to the
					// render-order fills (frame N + 1 delivers cut N, never an ahead N + k).
					const uint64_t d = seq - 1;
					HostState::SceneVerdictSlot& c = st.sceneVerdicts[d % HostState::kSceneVerdicts];
					if (d >= 1 && c.used && c.seq == d && c.v.known && c.v.confirmed && c.v.cut && !c.deliveredOwn && !c.deliveredLate)
					{
						bool claim = prevRendered;
						if (!claim && deliveryStore != nullptr && deliveryStore->Enabled())
						{
							// Its group is out (the seal will skip it once confirmed), or it has no record at all (records open at
							// arrival, so seq - 1 was dropped or evicted: it never gets a group of its own).
							FrameAnalysis::Scene g;
							claim = (deliveryStore->PeekScene(d, g) && g.origin == FrameAnalysis::SceneOrigin::Vp) || !deliveryStore->HasRecord(d);
						}
						else if (!claim)
						{
							// C5-SKREDS (owner: the store on / off judge alike, no silent difference): with the store off seq - 1 has no group
							// that could ever carry its cut, and its natural successor (this frame) is the one that delivers it in render order
							// anyway (the late search below). The ahead fill delivers it now, kept in this frame's slot (gate N1 below:
							// carriesLate, so the render-order re-fill of this frame carries the same cut, exactly once).
							claim = true;
						}
						// Gate N1: the claim must be kept somewhere: this frame's slot (carriesLate, so a re-fill carries it) or its store
						// record (the published group). Without either (JudgeSceneApart far past the tracker, no record yet) the render-order
						// fill delivers it instead.
						if (claim && !ownSlot)
							claim = deliveryStore != nullptr && deliveryStore->Enabled() && deliveryStore->HasRecord(seq);
						if (claim)
						{
							late = true;
							c.deliveredLate = true;
							if (ownSlot)
								own.carriesLate = true;
							st.sceneLate.fetch_add(1, std::memory_order_relaxed);
						}
					}
				}
				else
				{
					uint64_t lowest = seq - 1;
					if (st.sceneHasFilled && st.sceneLastFilled < seq)
						lowest = st.sceneLastFilled;
					if (seq - lowest > HostState::kSceneVerdicts - 1)
						lowest = seq - (HostState::kSceneVerdicts - 1);
					if (lowest == 0)
						lowest = 1;
					for (uint64_t d = lowest; d < seq; ++d)
					{
						HostState::SceneVerdictSlot& c = st.sceneVerdicts[d % HostState::kSceneVerdicts];
						if (c.used && c.seq == d && c.v.known && c.v.confirmed && c.v.cut && !c.deliveredOwn && !c.deliveredLate)
						{
							if (late)
							{
								// A second undelivered cut in the window (one cut per group): the next fill starts its search here.
								nextUndelivered = d;
								break;
							}
							late = true;
							c.deliveredLate = true;
							if (ownSlot)
								own.carriesLate = true;
							st.sceneLate.fetch_add(1, std::memory_order_relaxed);
							if (d + 1 < seq)
								st.sceneLateGap.fetch_add(1, std::memory_order_relaxed);
						}
					}
				}
				if (ahead)
				{
					// MUST-7: the late search is the render order's (an ahead frame neither starts nor moves it).
				}
				else if (nextUndelivered != 0)
				{
					st.sceneHasFilled = true;
					st.sceneLastFilled = nextUndelivered;   // still owed: the next fill delivers it
				}
				else if (!st.sceneHasFilled || seq > st.sceneLastFilled || seq + HostState::kSceneVerdicts < st.sceneLastFilled)
				{
					st.sceneHasFilled = true;
					st.sceneLastFilled = seq;   // a seek back (far below the newest) starts the search over
				}
				bool fadeLate = false;
				if (ownSlot && own.carriesFadeLate)
				{
					fadeLate = true;
				}
				else if (ahead)
				{
					const uint64_t d = seq - 1;
					HostState::SceneVerdictSlot& c = st.sceneVerdicts[d % HostState::kSceneVerdicts];
					if (d >= 1 && c.used && c.seq == d && c.v.known && c.v.confirmed && c.v.fadeBoundaryCompleted &&
						!c.deliveredFadeOwn && !c.deliveredFadeLate)
					{
						bool claim = prevRendered;
						if (!claim && deliveryStore != nullptr && deliveryStore->Enabled())
						{
							FrameAnalysis::Scene g;
							claim = (deliveryStore->PeekScene(d, g) && g.origin == FrameAnalysis::SceneOrigin::Vp) || !deliveryStore->HasRecord(d);
						}
						else if (!claim)
						{
							claim = true;
						}
						if (claim && !ownSlot)
							claim = deliveryStore != nullptr && deliveryStore->Enabled() && deliveryStore->HasRecord(seq);
						if (claim)
						{
							fadeLate = true;
							c.deliveredFadeLate = true;
							if (ownSlot)
								own.carriesFadeLate = true;
						}
					}
				}
				else if (seq > 1)
				{
					uint64_t fadeLowest = seq > HostState::kSceneVerdicts ? seq - (HostState::kSceneVerdicts - 1) : 1;
					for (uint64_t d = fadeLowest; d < seq; ++d)
					{
						HostState::SceneVerdictSlot& c = st.sceneVerdicts[d % HostState::kSceneVerdicts];
						if (c.used && c.seq == d && c.v.known && c.v.confirmed && c.v.fadeBoundaryCompleted &&
							!c.deliveredFadeOwn && !c.deliveredFadeLate)
						{
							fadeLate = true;
							c.deliveredFadeLate = true;
							if (ownSlot)
								own.carriesFadeLate = true;
							break;
						}
					}
				}
				// Already delivered late with a later frame (that frame was filled first): not delivered again here.
				const bool now = f.confirmed && f.cut && !(ownSlot && own.deliveredLate);
				if (now && ownSlot)
					own.deliveredOwn = true;
				const bool fadeNow = f.confirmed && f.fadeBoundaryCompleted && !(ownSlot && own.deliveredFadeLate);
				if (fadeNow && ownSlot)
					own.deliveredFadeOwn = true;
				scene.cut = now || late;
				scene.cutLate = late;
				scene.cutHere = f.cut;
				scene.fade = f.fade;
				scene.flash = f.flash;
				scene.cutPossible = f.cutPossible;
				scene.confirmed = f.confirmed;
				scene.cutStrength = f.cutStrength;
				scene.fadeKeep = f.fadeKeep;   // U7 v3: 1 on a frame that is no fade
				scene.fadeBoundaryCompleted = fadeNow || fadeLate;
				if (f.fade && f.fadeKeep < 1.0f)
					st.sceneFadePartial.fetch_add(1, std::memory_order_relaxed);
				if (!ahead)   // MUST-7: the cache is the render frame's (one frame's classification); an ahead fill never overwrites it
				{
					st.sceneCacheSeq = seq;
					st.sceneCacheValid = true;
					st.sceneCacheCut = scene.cut;
					st.sceneCacheFade = scene.fade;
					st.sceneCacheLate = scene.cutLate;
					st.sceneCacheHere = scene.cutHere;
					st.sceneCacheFlash = scene.flash;
					st.sceneCacheCutPossible = scene.cutPossible;
					st.sceneCacheConfirmed = scene.confirmed;
					st.sceneCacheStrength = scene.cutStrength;
					st.sceneCacheFadeKeep = scene.fadeKeep;
					st.sceneCacheFadeBoundaryCompleted = scene.fadeBoundaryCompleted;
				}
			}
			if (answer)
			{
				answer->known = true;
				answer->cut = scene.cut;
				answer->fade = scene.fade;
				answer->cutLate = scene.cutLate;
				answer->cutHere = scene.cutHere;
				answer->flash = scene.flash;
				answer->cutPossible = scene.cutPossible;
				answer->confirmed = scene.confirmed;
				answer->cutStrength = scene.cutStrength;
				answer->fadeKeep = scene.fadeKeep;
				answer->fadeBoundaryCompleted = scene.fadeBoundaryCompleted;
			}
			if (cached)
				st.sceneCacheHits.fetch_add(1, std::memory_order_relaxed);
			// A store that is registered but OFF (frame_analysis_store=false: the Host always registers it, disabled) takes nothing.
			// Peek-then-publish is not atomic, but the skeleton is the only scene producer today (a second one could at worst be overwritten
			// with the same classification), so no compare-and-set is spent on it.
			if (FrameAnalysis::Store* store = VpFrameAnalysis::SourceFrameTap::StoreFor(st.host))
				if (store->Enabled())
				{
					if (!sceneLock.owns_lock())
						sceneLock.lock();   // MUST-8 (the cached path): the publish and the rewrite are under st.sceneMutex too
					// SceneCounters::published counts records written at a SEAL (render order); an ahead publish is the reader's
					// get-or-compute write, found by the seal later (alreadyPresent), so it is not counted there (MUST-7).
					if (store->PublishScene(seq, scene) && !ahead)
						st.scenePublished.fetch_add(1, std::memory_order_relaxed);
					if (scene.confirmed && scene.cutHere)
						NoteConfirmedCut(seq);   // pairs into it the veto passed before this group was confirmed
					// The confirmation of earlier frames (normally seq - 1; `done` has any others): only a PROVISIONAL group this module wrote is rewritten
					// (another producer's group, or one already confirmed, is left alone); its fade is kept.
					if (seq > 1)
						done.push_back(seq - 1);
					for (const uint64_t d : done)
					{
						if (d == seq)
							continue;
						FrameAnalysis::Scene old;
						if (!store->PeekScene(d, old) || old.origin != FrameAnalysis::SceneOrigin::Vp || old.confirmed)
							continue;
						// st.sceneMutex is held (sceneLock, MUST-8).
						HostState::SceneVerdictSlot& slot = st.sceneVerdicts[d % HostState::kSceneVerdicts];
						if (!(slot.used && slot.seq == d && slot.v.known && slot.v.confirmed))
							continue;
						const VpUnit::CutFadeJudge::CutVerdict v = slot.v;
						old.cutHere = v.cut;   // the delivered `cut` / cutLate stay as written (exactly once per cut)
						old.flash = v.flash;
						old.cutPossible = v.candidate;
						old.cutStrength = v.strength;
						if (v.fadeBoundaryCompleted && !slot.deliveredFadeLate)
						{
							old.fadeBoundaryCompleted = true;
							slot.deliveredFadeOwn = true;
						}
						old.confirmed = true;
						if (store->PublishScene(d, old))
							st.sceneRepublished.fetch_add(1, std::memory_order_relaxed);
						if (v.cut)
							NoteConfirmedCut(d);
					}
				}
			return true;
		}

		bool SkeletonModule::HasSourceFrame(const void* host, uint64_t seq) const
		{
			if (seq == 0)
				return false;
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			if (!st || !st->active.load(std::memory_order_acquire))
				return false;
			if (const std::shared_ptr<Bundle> b = std::atomic_load(&st->bundle))
			{
				if (const std::shared_ptr<VpSkeleton::LaneState> ls = b->lane.State())
				{
					if (ls->ring && ls->ring->Find(seq, nullptr))
						return true;
					if (ls->table)
					{
						const VpIndicator::Indicator* ind = ls->indicator;
						if (const VpSkeleton::SlotSet* s4 = ls->table->Find(VpSkeleton::kP4SourceStats))
						{
							const VpSkeleton::Node* n4 = ls->table->NodeOf(VpSkeleton::kP4SourceStats);
							if (VpSkeleton::PublishedSlotValid(*s4, seq, ind, n4 ? n4->reads : ~VpIndicator::CounterMask(0)))
								return true;
						}
						if (const VpSkeleton::SlotSet* s1 = ls->table->Find(VpSkeleton::kP1HalfLuma))
						{
							const VpSkeleton::Node* n1 = ls->table->NodeOf(VpSkeleton::kP1HalfLuma);
							if (VpSkeleton::PublishedSlotValid(*s1, seq, ind, n1 ? n1->reads : ~VpIndicator::CounterMask(0)))
								return true;
						}
					}
				}
			}
			{
				std::lock_guard<std::mutex> lock(st->pendingMutex);
				for (const VpSkeleton::SourceFrameView& v : st->pending)
					if (v.seq == seq)
						return true;
			}
			return false;
		}

		SceneAnswer SkeletonModule::SceneOf(const void* host, uint64_t seq) const
		{
			SceneAnswer a;
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			if (!st)
			{
				a.why = "unknown renderer";
				return a;
			}
			if (FrameAnalysis::Store* store = VpFrameAnalysis::SourceFrameTap::StoreFor(host))
			{
				FrameAnalysis::Scene scene;
				if (store->PeekScene(seq, scene))
				{
					a.known = true;
					a.cut = scene.cut;
					a.fade = scene.fade;
					a.cutLate = scene.cutLate;
					a.cutHere = scene.cutHere;
					a.flash = scene.flash;
					a.cutPossible = scene.cutPossible;
					a.confirmed = scene.confirmed;
					a.cutStrength = scene.cutStrength;
					a.fadeKeep = scene.fadeKeep;
					a.fadeBoundaryCompleted = scene.fadeBoundaryCompleted;
					a.from = SceneAnswer::From::Store;
					st->sceneStoreReads.fetch_add(1, std::memory_order_relaxed);
					return a;
				}
			}
			const uint64_t hitsBefore = st->sceneCacheHits.load(std::memory_order_relaxed);
			if (FillScene(*st, seq, &a))
			{
				a.from = SceneAnswer::From::Live;
				if (st->sceneCacheHits.load(std::memory_order_relaxed) == hitsBefore)
					st->sceneLiveFills.fetch_add(1, std::memory_order_relaxed);
				return a;
			}
			st->sceneUnknown.fetch_add(1, std::memory_order_relaxed);
			return a;
		}

		SceneCounters SkeletonModule::SceneCountersOf(const void* host) const
		{
			SceneCounters c;
			if (const std::shared_ptr<HostState> st = LaneStateOf(host))
			{
				c.published = st->scenePublished.load(std::memory_order_relaxed);
				c.alreadyPresent = st->sceneAlready.load(std::memory_order_relaxed);
				c.notReady = st->sceneNotReady.load(std::memory_order_relaxed);
				c.storeReads = st->sceneStoreReads.load(std::memory_order_relaxed);
				c.liveFills = st->sceneLiveFills.load(std::memory_order_relaxed);
				c.cacheHits = st->sceneCacheHits.load(std::memory_order_relaxed);
				c.fadeRunRebuilt = st->sceneRunRebuilt.load(std::memory_order_acquire);
				c.fadeRunReduced = st->sceneRunReduced.load(std::memory_order_acquire);
				c.fadeRunRebuildUsTotal = st->sceneRunRebuildUsTotal.load(std::memory_order_relaxed);
				c.fadeRunRebuildUsMax = st->sceneRunRebuildUsMax.load(std::memory_order_relaxed);
				c.fadeRunRebuildUsLast = st->sceneRunRebuildUsLast.load(std::memory_order_relaxed);
				c.fadePartial = st->sceneFadePartial.load(std::memory_order_relaxed);
				c.unknown = st->sceneUnknown.load(std::memory_order_relaxed);
				c.confirmed = st->sceneConfirmed.load(std::memory_order_relaxed);
				c.provisional = st->sceneProvisional.load(std::memory_order_relaxed);
				c.reprimes = st->sceneReprimes.load(std::memory_order_relaxed);
				c.republished = st->sceneRepublished.load(std::memory_order_relaxed);
				c.provisionalCutWithdrawn = st->sceneProvisionalCutWithdrawn.load(std::memory_order_relaxed);
				c.late = st->sceneLate.load(std::memory_order_relaxed);
				c.lateGap = st->sceneLateGap.load(std::memory_order_relaxed);
				c.noGrid = st->sceneNoGrid.load(std::memory_order_relaxed);
			}
			return c;
		}

		// =========================================================================
		// 10. Engine Feed Execution (FeedEngine & PublishEngineSlots)
		// =========================================================================

		// Render thread. AfterRender (retryOnly = false): takes the engine's newest verified field and publishes its slots; Begin and AfterRender
		// both retry a field whose input slots were not there yet. Validity is the engine's own facade: the field's stamp (MotionValidity::StampAt),
		// FieldEra (a restart of the numbering forgets what was pending) and PairSpansSlip (a pair that spans a slip is not published).
		void SkeletonModule::FeedEngine(HostState& st, bool retryOnly)
		{
			if (!st.feedNeeded)
				return;
			const std::shared_ptr<Bundle> b = std::atomic_load(&st.bundle);
			if (!b)
				return;
			VpMotion::IVectorEngine* nextEngine = engineProvider_ ? engineProvider_(st.host) : (st.engine ? st.engine : DefaultEngine(st.host));
			if (nextEngine != st.engine)
			{
				const std::shared_ptr<P2LaneFeed> prevFeed = std::atomic_load(&st.p2Feed);
				if (prevFeed && st.engine != nullptr)
					st.engine->SetP2PublishSink(nullptr);   // uninstall sink BEFORE releasing p2Feed or swapping engine
				std::atomic_store(&st.p2Feed, std::shared_ptr<P2LaneFeed>());
				if (st.engine != nullptr && st.fitWantedPushed)
				{
					st.engine->SetCameraFitWanted(false);
					st.fitWantedPushed = false;
				}
				st.engine = nextEngine;
			}
			VpMotion::IVectorEngine* e = st.engine;
			if (!e)
			{
				if (!retryOnly)
					++st.feed.noEngine;
				return;
			}
			// Y1b: the P2 publish sink, once the graph holds P2. The engine calls it on its producer's worker as each pair lands; pairs it had to
			// park (inputs / ring not ready) are retried here, at Begin and AfterRender, with zero render-thread wait.
			std::shared_ptr<P2LaneFeed> feed = std::atomic_load(&st.p2Feed);
			if (!feed)
			{
				const std::shared_ptr<VpSkeleton::LaneState> ls = b->lane.State();
				if (ls && ls->graph.valid && ls->table && ls->table->Find(VpSkeleton::kP2VectorPair))
				{
					const std::weak_ptr<HostState> weak = LaneStateOf(st.host);
					feed = std::make_shared<P2LaneFeed>(
						[weak]() {
							const std::shared_ptr<HostState> s = weak.lock();
							const std::shared_ptr<Bundle> cur = s ? std::atomic_load(&s->bundle) : nullptr;
							if (!cur)
								return VpSkeleton::LaneLease();
							VpSkeleton::LaneLease l = cur->lane.Lease(VpSkeleton::kP2VectorPair);
							if (!l.table || !l.table->Find(VpSkeleton::kP2VectorPair))
								return VpSkeleton::LaneLease();
							return l;
						},
						[e]() { return e->P2SlotGeneration(); });
					std::atomic_store(&st.p2Feed, feed);
					e->SetP2PublishSink([feed](const VpMotion::P2Published& p) { feed->Offer(p); });
				}
			}
			if (feed)
				feed->Drain();
			const uint64_t era = e->FieldEra();
			if (!st.feedHadEra || era != st.feedEra)
			{
				if (st.feedHadEra)
					++st.feed.eraResets;
				st.feedHadEra = true;
				st.feedEra = era;
				st.feedLastEngineSeq = 0;   // the numbering restarted: what was pending belongs to the old era
				st.feedRingCount = 0;
			}
			// Y1b / Z3 (N#5): query ALL valid engine field entries via AheadFieldSeqs (falling back to LatestVerifiedFieldSeq when
			// AheadFieldSeqs returns 0, e.g. fakes that do not override AheadFieldSeqs) and enqueue every unseen entry ascending.
			{
				uint64_t seqs[kFeedPendingRing] = {};
				size_t seqCount = e->AheadFieldSeqs(seqs, kFeedPendingRing);
				if (seqCount > kFeedPendingRing)
					seqCount = kFeedPendingRing;
				if (seqCount == 0)
				{
					const uint64_t latest = e->LatestVerifiedFieldSeq();
					if (latest != 0)
						seqs[seqCount++] = latest;
				}
				else if (seqCount > 1)
				{
					// S6-L2: sort ascending so out-of-order AheadFieldSeqs never advances feedLastEngineSeq past lower unseen seqs.
					std::sort(seqs, seqs + seqCount);
				}
				for (size_t idx = 0; idx < seqCount; ++idx)
				{
					const uint64_t s = seqs[idx];
					if (s == 0 || s <= st.feedLastEngineSeq)
						continue;
					bool queued = false;
					for (size_t i = 0; i < st.feedRingCount; ++i)
						queued = queued || st.feedRing[i].seq == s;
					if (queued)
						continue;
					VpMotion::VerifiedField f;
					if (!e->FieldOf(s, f))
					{
						++st.feed.noField;
						st.feedLastEngineSeq = (std::max)(st.feedLastEngineSeq, s);
					}
					else if (e->PairSpansSlip(f.pairFrom, f.pairTo))
					{
						++st.feed.slip;   // a pair across a gap / resync: no field of it is published, its readers fall back
						st.feedLastEngineSeq = (std::max)(st.feedLastEngineSeq, s);
					}
					else
					{
						EngineFieldFacts ff;
						ff.seq = s;
						ff.pairFrom = f.pairFrom;
						ff.pairTo = f.pairTo;
						ff.era = era;
						ff.gridW = f.gridW;
						ff.gridH = f.gridH;
						ff.blockSize = f.blockSize;
						ff.scaleToSourcePx = f.scaleToSourcePx;
						ff.stamp = f.stamp;
						VpMotion::GlobalVec g;
						if (e->GlobalFromEngine() && e->EngineGlobal(s, g) && g.valid)
						{
							ff.globalValid = true;
							ff.globalX = g.x;
							ff.globalY = g.y;
						}
						if (st.feedRingCount == kFeedPendingRing)
						{
							// The oldest field goes (it never published): counted, and the numbering moves past it.
							++st.feed.overwritten;
							st.feedLastEngineSeq = (std::max)(st.feedLastEngineSeq, st.feedRing[0].seq);
							for (size_t i = 1; i < st.feedRingCount; ++i)
								st.feedRing[i - 1] = st.feedRing[i];
							--st.feedRingCount;
						}
						HostState::FeedPendingEntry& slot = st.feedRing[st.feedRingCount++];
						slot = HostState::FeedPendingEntry();
						slot.seq = s;
						slot.facts = ff;
					}
				}
			}
			// Oldest first; a field that cannot finish yet holds the newer ones back (published ascending) until it is done or given up.
			while (st.feedRingCount != 0)
			{
				HostState::FeedPendingEntry& head = st.feedRing[0];
				++head.attempts;
				unsigned mask = head.mask;
				const bool all = PublishEngineSlots(st, *b, head.facts, mask);
				head.mask = mask;
				if (all)
				{
					st.facts[static_cast<size_t>(head.seq % kFactsRing)] = head.facts;
					++st.feed.published;
					st.feed.lastSeq = head.seq;
					st.feedLastEngineSeq = (std::max)(st.feedLastEngineSeq, head.seq);
				}
				else if (head.attempts >= kFeedRetries)
				{
					++st.feed.abandoned;
					st.feedLastEngineSeq = (std::max)(st.feedLastEngineSeq, head.seq);
				}
				else
					break;
				for (size_t i = 1; i < st.feedRingCount; ++i)
					st.feedRing[i - 1] = st.feedRing[i];
				--st.feedRingCount;
			}
		}

		// Publishes the P2 / P2m / P3 slots of facts.seq that the graph holds and that are not done yet (bits of doneMask), in topological order.
		// True when every one is done (published, or nothing more can be done for it).
		bool SkeletonModule::PublishEngineSlots(HostState& st, Bundle& b, EngineFieldFacts& facts, unsigned& doneMask)
		{
			const std::shared_ptr<VpSkeleton::LaneState> ls = b.lane.State();
			if (!ls || !ls->graph.valid || !ls->table)
				return false;
			VpSkeleton::SlotTable& table = *ls->table;
			const uint64_t seq = facts.seq;
			bool all = true;
			for (size_t i = 0; i < table.Count(); ++i)
			{
				const VpSkeleton::Node& n = table.NodeAt(i);
				unsigned bit = 0;
				if (n.id == VpSkeleton::kP2VectorPair)
					bit = 1;
				else if (n.id == VpSkeleton::kP2mMatcherPair)
					bit = 2;
				else if (n.id == VpSkeleton::kP3AnalysisField)
					bit = 4;
				else
					continue;
				if ((doneMask & bit) != 0)
					continue;
				VpSkeleton::SlotSet& set = table.At(i);
				// Y1b: P2 is SKIP-IF-PRESENT. The publish sink (P2LaneFeed) makes the slot as the pair lands, whether or not the pair's global is
				// usable (that is a FACT, EngineFieldFacts::globalValid, never a gate); a slot that already holds content is not claimed again.
				// Uses TryLockClaim() so the render thread NEVER stalls waiting on the BACK thread (if busy, counted in renderTryBusy and retried).
				// Without a sink pair (no sink, or the pair never landed) this path still publishes P2 itself when the producer made a usable global.
				std::shared_ptr<P2LaneFeed> p2FeedKeep;
				std::unique_lock<std::mutex> p2Claim;
				if (n.id == VpSkeleton::kP2VectorPair)
				{
					p2FeedKeep = std::atomic_load(&st.p2Feed);
					if (p2FeedKeep)
					{
						p2Claim = p2FeedKeep->TryLockClaim();
						if (!p2Claim.owns_lock())
						{
							all = false;
							continue;
						}
					}
					if (set.HonouredOf(seq, nullptr))
					{
						facts.p2Published = true;
						doneMask |= bit;
						continue;
					}
					if (!facts.globalValid)
					{
						doneMask |= bit;   // the NVOF producer made no pair for this frame: the slot stays empty (its readers fall back)
						continue;
					}
				}
				// The inputs are pinned BEFORE the claim (into a scratch header): a claim that is then abandoned leaves the slot Abandoned for
				// this frame, and the retry would find it Stale (a lost frame, counted as a claim failure: the engine feed's retry for
				// missing inputs could never succeed once a first attempt had claimed). Nothing is claimed while an input is missing.
				VpAncestry::Header scratch;
				VpSkeleton::LaneInputs pins;
				if (!table.LaneAncestors(n.id, seq, scratch, pins))
				{
					++st.feed.ancestorsMissing;   // an input (P1, P2m) is not published yet: retried at the next Begin / AfterRender
					all = false;
					continue;
				}
				VpSkeleton::LaneTicket ticket;
				const VpSkeleton::ClaimResult cr = set.Claim(seq, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &ticket);
				if (cr == VpSkeleton::ClaimResult::TooEarly || cr == VpSkeleton::ClaimResult::ReleasePending)
				{
					pins.Unpin();
					all = false;   // the ring has not reached this frame yet: try again
					continue;
				}
				if (cr != VpSkeleton::ClaimResult::Claimed)
				{
					pins.Unpin();
					++st.feed.claimFailed;   // Stale / out of range: the frame already left the ring (or is published)
					doneMask |= bit;
					continue;
				}
				if (!set.StartWriting(ticket))
				{
					pins.Unpin();
					set.Abandon(ticket);
					++st.feed.claimFailed;
					doneMask |= bit;
					continue;
				}
				VpAncestry::Header& hdr = set.LaneHeader(ticket);
				hdr.ancestors = scratch.ancestors;
				hdr.ancestorCount = scratch.ancestorCount;
				hdr.chainReduced = scratch.chainReduced;
				hdr.reads = scratch.reads;
				hdr.honoured = facts.stamp;   // the stamp the engine made the field under; the seal of the frame compares it with StampOf(seq)
				const VpSkeleton::PublishResult pr = set.Publish(ticket);
				pins.Unpin();
				doneMask |= bit;
				if (pr == VpSkeleton::PublishResult::Published)
				{
					facts.p2Published = facts.p2Published || bit == 1;
					facts.p2mPublished = facts.p2mPublished || bit == 2;
					facts.p3Published = facts.p3Published || bit == 4;
				}
				else
					++st.feed.claimFailed;
			}
			return all;
		}


		// =========================================================================
		// 11. Capture/Queue Ingress, Memo Epoch/Discard & Queue-Window Derivation
		// =========================================================================
		// (capture / queue threads)
		void SkeletonModule::OnIngress(RE::IngressContext& c)
		{
			if (!c.host || c.fromFile || c.seq <= 0 || c.frameCounter <= 0)
				return;
			if (Hub::ExtensionHub::Instance().OriginalPathway(c.host) || RecordedPathway(c.host) == 1)
				return;
			VpSkeleton::SceneRecordReader::RecordCaptureSequence(
				c.host, static_cast<uint64_t>(c.frameCounter), c.timestamp, static_cast<uint64_t>(c.seq));
		}

		void SkeletonModule::OnQueue(const RE::QueueFacts& f)
		{
			// CB-C-6: as OnIngress, the Original pathway runs none of this (no registry / capture-sequence clears, no memo epoch).
			if (f.host && (Hub::ExtensionHub::Instance().OriginalPathway(f.host) || RecordedPathway(f.host) == 1))
				return;
			if (f.host && f.kind != RE::QueueEvent::Drop && f.kind != RE::QueueEvent::BacklogFlush)
			{
				VpSkeleton::SceneRecordReader::ClearCaptureSequences(f.host);
				VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(f.host);
			}
			// QKP B (design s3 / amendment M5): the memo's epoch moves AT the call (any thread, coalesced per Begin interval); a Drop discards
			// its frames' spots. BacklogFlush is a timing restart, not a generation: nothing is released. Memo-only hosts included.
			const std::shared_ptr<HostRecord> rec = records_.Find(f.host);
			if (const std::shared_ptr<MemoHost> mhq = rec ? std::atomic_load(&rec->memo) : nullptr)
			{
				const bool isDiscontinuity = (f.kind != RE::QueueEvent::Drop && f.kind != RE::QueueEvent::BacklogFlush);
				const std::shared_ptr<HostState> hst = isDiscontinuity ? std::atomic_load(&rec->lane) : std::shared_ptr<HostState>();
				// Bracket BumpEpoch + bundle/pendingCarryBundle clears inside [queueDiscontinuityGen++, queueDiscontinuityDone++]
				// so neither StopBundle nor Begin can ever observe the bumped memo Epoch() while gen == done.
				if (hst)
					hst->queueDiscontinuityGen.fetch_add(1u, std::memory_order_acq_rel);
				using IC = VpSkeleton::SkeletonMemo::InvalidateCause;
				switch (f.kind)
				{
				case RE::QueueEvent::Reset: mhq->activeMemoSealSeq.store(0, std::memory_order_release); mhq->memo->BumpEpoch(IC::Reset); break;
				case RE::QueueEvent::LiveQueueReset: mhq->activeMemoSealSeq.store(0, std::memory_order_release); mhq->memo->BumpEpoch(IC::LiveQueueReset); break;
				case RE::QueueEvent::Flush: mhq->activeMemoSealSeq.store(0, std::memory_order_release); mhq->memo->BumpEpoch(IC::Flush); break;
				case RE::QueueEvent::Discontinuity: mhq->activeMemoSealSeq.store(0, std::memory_order_release); mhq->memo->BumpEpoch(IC::Discontinuity); break;
				case RE::QueueEvent::Gap: mhq->activeMemoSealSeq.store(0, std::memory_order_release); mhq->memo->BumpEpoch(IC::Gap); break;
				case RE::QueueEvent::FormatChange: mhq->activeMemoSealSeq.store(0, std::memory_order_release); mhq->memo->BumpEpoch(IC::FormatChange); break;
				case RE::QueueEvent::Drop:
					if (f.seq > 0 && f.frames != 0)
					{
						const uint64_t survivor = static_cast<uint64_t>(f.seq);
						const uint64_t n = (std::min<uint64_t>)(f.frames, survivor);
						if (n > kMaxDropsPerEvent)
							mhq->dropsLost.fetch_add(n - kMaxDropsPerEvent, std::memory_order_relaxed);
						for (uint64_t i = 0; i < n && i < kMaxDropsPerEvent; ++i)
							mhq->memo->DiscardDropped(survivor - n + i);
					}
					break;
				case RE::QueueEvent::BacklogFlush: break;
				}
				// P13 source ring: the epoch AT the fact (any thread), so the next Feed flushes the ring even before the next Begin's
				// window publish. Not the board: it has one writer (Begin).
				if (isDiscontinuity)
				{
					// POD1-H3: clear monotonic presented tracking on discontinuity/epoch bump so restarts never collapse QueueWindow.
					mhq->lastPresentedSeq.store(0, std::memory_order_release);
					mhq->resetPresentLag.store(true, std::memory_order_release);
					if (hst)
					{
						std::atomic_thread_fence(std::memory_order_seq_cst);   // Dekker ordering against Begin's atomic_store(bundle) -> Epoch() and StopBundle -> queueDiscontinuityGen
						if (const std::shared_ptr<Bundle> qb = std::atomic_load(&hst->bundle))
							qb->lane.ClearCarried();
						hst->pendingCarryEpoch.store(0u, std::memory_order_release);
						hst->pendingCarryDiscGen.store(0u, std::memory_order_release);
						if (const std::shared_ptr<Bundle> pb = std::atomic_exchange(&hst->pendingCarryBundle, std::shared_ptr<Bundle>()))
							pb->lane.ClearCarried();
						hst->queueDiscontinuityDone.fetch_add(1u, std::memory_order_release);
						hst->resetSparePending.store(true, std::memory_order_release);
						hst->resetActiveRenderSeqPending.store(true, std::memory_order_release);
						if (f.kind == RE::QueueEvent::Flush)
						{
							std::lock_guard<std::mutex> runLock(hst->sceneRunMutex);
							for (size_t ri = 0; ri < kSceneRunRing; ++ri)
							{
								hst->sceneRuns[ri] = HostState::SceneRunEntry();
								hst->sceneRunsAhead[ri] = HostState::SceneRunEntry();
							}
						}
						if (const std::shared_ptr<FaceMask::Producer> fp = std::atomic_load(&hst->face))
							fp->Reset();
					}
					if (const std::shared_ptr<Vpv::Capture::HostEntry> capture = Vpv::Capture::Find(f.host))
						capture->sourceRing.OnQueueFact(mhq->memo->Epoch());
					else if (const std::shared_ptr<VpSkeleton::ISourceRingFeed> feed = VpSkeleton::SourceRingFeeds::Find(f.host))
					{
						if (auto* ring = dynamic_cast<Vpv::Capture::SourceRing*>(feed.get()))
							ring->OnQueueFact(mhq->memo->Epoch());
					}
				}
			}
			if (f.kind != RE::QueueEvent::Drop || f.seq <= 0 || f.frames == 0)
				return;
			const std::shared_ptr<HostState> st = rec ? std::atomic_load(&rec->lane) : nullptr;
			if (!st || !st->active.load(std::memory_order_acquire))
				return;
			// The call sites pass the sequence that SURVIVED the drop and the number of frames dropped
			// before it: the dropped frames are [seq - frames, seq).
			const uint64_t survivor = static_cast<uint64_t>(f.seq);
			const uint64_t count = (std::min<uint64_t>)(f.frames, survivor);
			// ASSUMPTION (backlog-flush call site): the frames dropped before the survivor carry consecutive
			// sequences. Counted and shown (dropsInferred); a hole would discard the wrong slot, never a wrong product.
			st->dropsInferred.fetch_add(count, std::memory_order_relaxed);
			if (count > kMaxDropsPerEvent)
				st->dropsLost.fetch_add(count - kMaxDropsPerEvent, std::memory_order_relaxed);
			std::lock_guard<std::mutex> lock(st->dropMutex);
			for (uint64_t i = 0; i < count && i < kMaxDropsPerEvent; ++i)
			{
				if (st->drops.size() >= kDropQueue)
					st->dropsLost.fetch_add(1, std::memory_order_relaxed);
				else
					st->drops.push_back(survivor - count + i);
			}
		}

		// QKP B (design s2): the queue window of this Begin, derived from the fed terms (R, L, W module-wide snapshot; P = the highest of the
		// lead window of presented lag; H = the owner fills' declared history, plus the lane graph's lag edges once the lane reports them),
		// handed to the memo BEFORE its seal and published to the board. Render thread, with or without the lane. A term nobody fed stays
		// unwired (named by Ctrl+Alt+D), never a default.
		void SkeletonModule::DeriveMemoWindow(const void* host, const std::shared_ptr<MemoHost>& mh, uint64_t seq, const std::shared_ptr<HostState>& st, bool sampleTiming)
		{
			if (!mh || !mh->memo)
				return;
			const std::shared_ptr<VpSkeleton::SkeletonMemo>& memo = mh->memo;
			const uint64_t now = nowUs_();
			// The period for the stale test of the render-ahead term: the Begin interval of this host (memo-only hosts have no lane period).
			if (sampleTiming)
			{
				const uint64_t lastBegin = mh->lastBeginUs.exchange(now, std::memory_order_relaxed);
				if (lastBegin != 0 && now > lastBegin && now - lastBegin <= 1000000u)
				{
					const uint64_t prev = mh->periodUs.load(std::memory_order_relaxed);
					mh->periodUs.store(prev != 0 ? (prev * 9u + (now - lastBegin)) / 10u : now - lastBegin, std::memory_order_relaxed);
				}
			}
			if (!(st && st->active.load(std::memory_order_acquire)) && (CurrentQueue(host).wired & QueueShape::kRenderAhead) != 0)
			{
				const uint64_t last = mh->lastQueueDepthUs.load(std::memory_order_relaxed);
				const uint64_t period = mh->periodUs.load(std::memory_order_relaxed);
				if (last != 0 && period != 0 && now > last + 8u * period)
					UnpublishRenderAhead(host);   // the plan stopped: the term is unwired (named), never an old number
			}
			const QueueShape q = CurrentQueue(host);
			VpSkeleton::QueueWindowTerms t;
			if (q.wired & QueueShape::kRenderAhead) { t.renderAhead = uint16_t(CappedRenderAhead(q.renderAhead)); t.wired = uint8_t(t.wired | VpSkeleton::QueueWindowTerms::kRenderAhead); }
			if (q.wired & QueueShape::kLaneLead) { t.laneLead = uint16_t((std::min<unsigned>)(q.laneLead, LaneLeadCap(q.renderAhead))); t.wired = uint8_t(t.wired | VpSkeleton::QueueWindowTerms::kLaneLead); }
			if (q.wired & QueueShape::kLookAhead) { t.lookAheadWalk = q.lookAheadWalk; t.wired = uint8_t(t.wired | VpSkeleton::QueueWindowTerms::kLookAhead); }
			// POD1-H3: reset presented tracking on epoch bump / Clear / backward sequence restart.
			const bool seqRestart = (mh->lastBeginSeq != 0 && seq != 0 && seq < mh->lastBeginSeq);
			if (mh->resetPresentLag.exchange(false, std::memory_order_acq_rel) || seqRestart)
			{
				mh->presentLag.Reset();
				if (seqRestart)
				{
					mh->lastPresentedSeq.store(0, std::memory_order_release);
					memo->ResetPresented();
				}
			}
			if (seq != 0)
				mh->lastBeginSeq = seq;
			const uint64_t presented = mh->lastPresentedSeq.load(std::memory_order_acquire);
			if (presented != 0)
			{
				mh->presentLag.Sample(now, uint16_t(seq > presented ? (std::min<uint64_t>)(seq - presented, 255u) : 0u));
				t.presentLag = mh->presentLag.Value(now);
				t.wired = uint8_t(t.wired | VpSkeleton::QueueWindowTerms::kPresentLag);
			}
			// BASIS (R14-67): H and the ahead need count CPU AND GPU fills, views included: the window is about frames any reader may still
			// hold or compute ahead, whatever the form. The VRAM view (GPU allocating fills only, views excluded) stays in GpuNeedLevels, a different
			// question that must not be mixed into these terms.
			// H: wired, from the lane graph's input lag edges once the lane hands its graph here (TODO 102b QKP-B-LANE-GRAPH-H). Until then H
			// is 0 because those lag edges are NOT FED, not a measurement of zero (per-owner history is kept by the memo, below).
			// The owner fills' declared reader lag (DeclaredFillHistory) is NOT folded in: the memo already keeps each owner's spots by ITS
			// declared history (Entry::keep, EdgeLocked(seal, keep), ReleasedForOwnerLocked; P16-LATCH-EVIDENCE), and one owner's lag in the
			// memo-wide H would hold every other product's frames too (P16 kCodingEvidence, keepFrames = Monitor::kLatencyFrames = 6, is
			// registered in every skeleton: no frame of a keep-0 product would leave before seal - 6; L-CORE: released at the next seal).
			t.history = VpSkeleton::HistoryTermOf(nullptr, 0u);
			t.wired = uint8_t(t.wired | VpSkeleton::QueueWindowTerms::kHistory);
			// The active ahead consumers' declared needs (L-CORE accessor + external consumer ahead demands);
			// none declared = fed, no consumer (aheadCompute 0 / NoConsumer).
			// K#10: fast lock-free zero-alloc path when neither owner fills nor external consumers declare an ahead depth.
			const bool hasMemoAhead = memo->HasAheadDemands();
			const bool hasExternalAhead = externalAheadCount_.load(std::memory_order_acquire) != 0u;
			const std::shared_ptr<Bundle> bGap = (st && st->active.load(std::memory_order_acquire)
				&& st->settings.TapRingWanted() && t.laneLead > 0u)
				? std::atomic_load(&st->bundle) : std::shared_ptr<Bundle>();
			const bool hasGpuGapTapAhead = bGap && bGap->wiring.gapAhead;
			if (!hasMemoAhead && !hasExternalAhead && !hasGpuGapTapAhead)
			{
				t.aheadNeed = 0;
				t.aheadNeedBy = "";
				t.wired = uint8_t(t.wired | VpSkeleton::QueueWindowTerms::kAheadNeed);
			}
			else
			{
				std::vector<VpSkeleton::AheadDemand> demands;
				if (hasMemoAhead)
				{
					for (const VpSkeleton::SkeletonMemo::AheadDemand& d : memo->ActiveAheadDemands())
					{
						VpSkeleton::AheadDemand ad;
						ad.need = d.depth;
						// GF-P1 AHEAD-DECL call site (GF-P2b): the requester's name (OwnerFill::aheadBy, a static string) reaches the window's existing
						// ceiling notice ("ahead compute 6 (by X; ceiling 6)"); an unnamed request keeps the form wording.
						ad.consumer = d.by != nullptr ? d.by : (d.form != 0 ? "owner fill (GPU)" : "owner fill (CPU)");
						demands.push_back(ad);
					}
				}
				if (hasExternalAhead)
					CollectExternalAheadDemands(host, demands);
				if (hasGpuGapTapAhead)
				{
					VpSkeleton::AheadDemand ad;
					ad.need = t.laneLead;
					ad.consumer = "skeleton GPU gap tap";
					demands.push_back(ad);
				}
				VpSkeleton::SetAheadConsumers(t, demands);
			}
			const uint16_t prevAhead = memo->Window().aheadCompute;
			const VpSkeleton::QueueWindow w = VpSkeleton::DeriveWindow(t, seq, memo->Epoch());
			memo->SetWindow(w);
			mh->board.Publish(w);
			if (w.aheadCompute != prevAhead)
			{
				const std::shared_ptr<Bundle> b = st ? std::atomic_load(&st->bundle) : std::shared_ptr<Bundle>();
				if (b)
				{
					bool memoGranted = false;
					uint64_t memoBudget = 0;
					if (const std::shared_ptr<const VpSkeleton::GovernorPlan> gp = b->lane.CurrentGovernorPlan())
						if (const VpSkeleton::UserGrant* g = gp->Find(uint16_t(VpSkeleton::kUserSkeletonMemo)))
						{
							memoGranted = g->bytes > 0;
							memoBudget = g->bytes;
						}
					VpSkeleton::AheadNeed an = memo->MakeAheadNeed(w);
					an.grantBytes = memoGranted ? memoBudget : 0u;
					memo->SetAheadPlan(VpSkeleton::PlanAheadLadder(an));
				}
				else if (mh->planned)
				{
					VpSkeleton::AheadNeed an = memo->MakeAheadNeed(w);
					an.grantBytes = mh->grant.granted ? mh->grant.bytes : 0u;
					memo->SetAheadPlan(VpSkeleton::PlanAheadLadder(an));
				}
			}
			// P10 D5: the P13 ring's capacity and key epoch are DERIVED from this window (SourceRing::Update reads its own board).
			if (const std::shared_ptr<Vpv::Capture::HostEntry> capture = Vpv::Capture::Find(host))
				capture->sourceRing.Board().Publish(w);
			else if (const std::shared_ptr<VpSkeleton::ISourceRingFeed> feed = VpSkeleton::SourceRingFeeds::Find(host))
			{
				if (auto* ring = dynamic_cast<Vpv::Capture::SourceRing*>(feed.get()))
					ring->Board().Publish(w);
			}
			const bool isOrig = Vpv::Hub::ExtensionHub::Instance().OriginalPathway(host);
			SyncChromaAheadDemand(host, memo.get(), isOrig);
		}

		static Vpv::Capture::SourceRing::Stats TapRingStats(const void* host)
		{
			if (const std::shared_ptr<Vpv::Capture::HostEntry> capture = Vpv::Capture::Find(host))
				return capture->sourceRing.GetStats();
			if (const std::shared_ptr<VpSkeleton::ISourceRingFeed> feed = VpSkeleton::SourceRingFeeds::Find(host))
			{
				if (const auto* ring = dynamic_cast<const Vpv::Capture::SourceRing*>(feed.get()))
					return ring->GetStats();
			}
			return Vpv::Capture::SourceRing::Stats();
		}

		const VpSkeleton::QueueWindowBoard* SkeletonModule::WindowBoardOf(const void* host) const
		{
			const std::shared_ptr<MemoHost> mh = MemoEntryOf(host);
			return mh ? &mh->board : nullptr;   // valid while the host's memo table entry lives (render-thread / test use)
		}

		// =========================================================================
		// 12. Frame Phases (OnFrame, OnAfterPresent, OnCollectAhead, Begin, AfterRender)
		// =========================================================================
		// (render thread)
		bool SkeletonModule::OnFrame(RE::FrameContext& c)
		{
			if (c.phase == RE::FramePhase::CollectAhead)
			{
				// P5a's CollectAhead call site: the input queue's size is the lane lead (frames queued ahead of the render). Inert off.
				if (c.phaseData != nullptr)
				{
					const RE::QueueView& view = *static_cast<const RE::QueueView*>(c.phaseData);
					const std::shared_ptr<HostRecord> rec = records_.Find(c.host);
					const std::shared_ptr<HostState> q = rec ? std::atomic_load(&rec->lane) : nullptr;
					if (q && q->active.load(std::memory_order_acquire))
						OnCollectAhead(*q, view);
					else if (const std::shared_ptr<MemoHost> mhq = rec ? std::atomic_load(&rec->memo) : nullptr)
					{
						// QKP B: a memo-only host delivers the lane lead term too (its window needs L).
						const uint8_t size = view.size > 255u ? uint8_t(255) : uint8_t(view.size);
						PublishLaneLead(c.host, double(LowestLeadSample(mhq->leadMutex, mhq->leadWindow, nowUs_(), size)));
					}
					// Pre-Begin initial window publication (render thread — single writer with Begin/DeriveMemoWindow):
					// MotionAhead::CollectQueueAhead raises CollectAhead and immediately calls SourceRing::Feed()
					// BEFORE Frame 1's Begin -> DeriveMemoWindow has ever run. Publish the derived initial window
					// once while the ring's board has no Begin window yet so Frame 1's pre-Begin Feed sizes cleanly
					// without permanently latching SourceRing::stats_.noWindow -> skeleton_tap_source.
					const uint32_t rtid = RenderTidOf(c.host);
					const uint32_t curTid = static_cast<uint32_t>(GetCurrentThreadId());
					if (rec && (rtid == 0u || curTid == rtid))
					{
						const std::shared_ptr<Vpv::Capture::HostEntry> capture = Vpv::Capture::Find(c.host);
						const std::shared_ptr<VpSkeleton::ISourceRingFeed> feed = capture
							? std::shared_ptr<VpSkeleton::ISourceRingFeed>()
							: VpSkeleton::SourceRingFeeds::Find(c.host);
						Vpv::Capture::SourceRing* const ring = capture
							? &capture->sourceRing
							: dynamic_cast<Vpv::Capture::SourceRing*>(feed.get());
						if (ring != nullptr && ring->Wanted())
						{
							VpSkeleton::QueueWindow existing;
							const bool haveExisting = ring->Board().Read(&existing);
							if (!haveExisting || existing.current == 0u)
							{
								const QueueShape qs = CurrentQueue(c.host);
								VpSkeleton::QueueWindowTerms t;
								if (qs.wired & QueueShape::kRenderAhead)
								{
									t.renderAhead = uint16_t(CappedRenderAhead(qs.renderAhead));
									t.wired = uint8_t(t.wired | VpSkeleton::QueueWindowTerms::kRenderAhead);
								}
								const unsigned liveLead = view.size > 255u ? 255u : unsigned(view.size);
								const unsigned rawLead = (qs.wired & QueueShape::kLaneLead)
									? (std::max<unsigned>)(qs.laneLead, liveLead)
									: liveLead;
								t.laneLead = uint16_t((std::min<unsigned>)(rawLead, LaneLeadCap(qs.renderAhead)));
								t.wired = uint8_t(t.wired | VpSkeleton::QueueWindowTerms::kLaneLead);
								if (qs.wired & QueueShape::kLookAhead)
								{
									t.lookAheadWalk = qs.lookAheadWalk;
									t.wired = uint8_t(t.wired | VpSkeleton::QueueWindowTerms::kLookAhead);
								}
								t.history = VpSkeleton::HistoryTermOf(nullptr, 0u);
								t.wired = uint8_t(t.wired | VpSkeleton::QueueWindowTerms::kHistory);
								uint64_t epoch = 0u;
								if (const std::shared_ptr<MemoHost> mh = std::atomic_load(&rec->memo))
									if (mh->memo)
										epoch = mh->memo->Epoch();
								const VpSkeleton::QueueWindow initial = VpSkeleton::DeriveWindow(t, 0u, epoch);
								if (!haveExisting || initial.ahead > existing.ahead)
									ring->Board().Publish(initial);
							}
						}
					}
				}
				return false;
			}
			if (c.phase == RE::FramePhase::Entrance)
			{
				RecordRenderTid(c.host);
				DrainPendingReconcile(c.host);
				if (const std::shared_ptr<HostState> e = LaneStateOf(c.host))
				{
					e->budgetFeed.NoteCaptureRate(c.captureRateHz);   // S0: measured rate for the slot budget
					// W23-4p (G6): Entrance is the GPU-legal render-thread point before CollectFrameHooks;
					// ensure product textures are allocated for the active graph/dims (no-op when unchanged) and
					// dispatch any pending live GPU fills (P10/P11/P12) in topological order.
					if (e->active.load(std::memory_order_acquire) && c.seq > 0)
					{
						if (const std::shared_ptr<Bundle> b = std::atomic_load(&e->bundle))
						{
							if (b->wiring.dispatcher != nullptr && e->dispatcher && b->wiring.dispatcher == e->dispatcher.get() && e->gpuMemoryNote.empty())
							{
								e->dispatcher->FlushReleases();
								if (const std::shared_ptr<VpSkeleton::LaneState> ls = b->lane.State())
									if (ls->graph.valid)
									{
										const auto carried = b->lane.TakePendingGpuCarry();
										std::vector<std::pair<VpSkeleton::ProductId, uint64_t>> uncarried;
										e->dispatcher->Configure(ls->graph, b->registry, ls->plan, b->dims, b->configuredGen, e->oldBundleJobsJoined,
											carried.empty() ? nullptr : &carried, carried.empty() ? nullptr : &uncarried);
										if (!uncarried.empty())
											b->lane.InvalidateCarriedGpu(uncarried);
									}
								const AnalysisLane::DeferredReport rep = b->lane.RunDeferredLive(static_cast<uint64_t>(c.seq));
								const bool prevDriven = e->entranceLiveDriven.exchange(true, std::memory_order_acq_rel);
								if (!prevDriven || rep.run > 0 || rep.failed > 0 || rep.stale > 0)
									Refresh(*e);
							}
							else if (e->dispatcher && !e->gpuMemoryNote.empty())
							{
								const auto uncarried = b->lane.TakePendingGpuCarry();
								const bool hadUncarried = !uncarried.empty();
								if (hadUncarried)
									b->lane.InvalidateCarriedGpu(uncarried);
								const bool cancelledLive = b->lane.CancelDeferredLive(static_cast<uint64_t>(c.seq));
								const bool releasedMem = e->dispatcher->HoldsVideoMemory();
								if (releasedMem)
									e->dispatcher->Release();
								if (hadUncarried || cancelledLive || releasedMem)
									Refresh(*e);
							}
						}
					}
				}
				return false;
			}
			if (c.phase != RE::FramePhase::Begin && c.phase != RE::FramePhase::AfterRender)
				return false;
			RecordRenderTid(c.host);
			DrainPendingReconcile(c.host);
			if (c.phase == RE::FramePhase::AfterRender)
				if (const std::shared_ptr<MemoHost> mh = MemoEntryOf(c.host))
					if (mh->gpuDevice)
						mh->gpuDevice->FlushReleases();   // R2: GPU-legal: the owner textures released at the seal are destroyed
			if (c.phase == RE::FramePhase::Begin)
				ReconcileIfRaiseMoved(c.host);   // 15c-c8: a consumer's raising demand made / withdrawn on another thread is applied here
			const std::shared_ptr<HostRecord> rec = records_.Find(c.host);
			const std::shared_ptr<HostState> st = rec ? std::atomic_load(&rec->lane) : nullptr;
			const std::shared_ptr<MemoHost> mhPre = (c.phase == RE::FramePhase::Begin && c.seq > 0 && rec)
				? std::atomic_load(&rec->memo) : nullptr;
			// W23-BLOCKER1 + SWEEP-04: cadenceRepeat keeps sourceSequence sealed & unretired even when analysis_lane=off;
			// if analysis_lane became active between refreshes (activeRenderSeq == 0), let Begin(*st) run to seal the lane.
			if (c.phase == RE::FramePhase::Begin && c.seq > 0 && st && st->resetActiveRenderSeqPending.exchange(false, std::memory_order_acq_rel))
			{
				if (st->activeRenderSeq != 0 && st->activeRenderSeq != static_cast<uint64_t>(c.seq))
				{
					if (const std::shared_ptr<Bundle> prevB = std::atomic_load(&st->bundle))
						prevB->lane.OnFrameRetired(st->activeRenderSeq, 0u);
				}
				st->activeRenderSeq = 0;
				st->lastAfterRenderSeq = 0;
			}
			const bool laneActiveNow = st && st->active.load(std::memory_order_acquire);
			if (c.phase == RE::FramePhase::Begin && c.seq > 0
				&& ((st && st->activeRenderSeq == static_cast<uint64_t>(c.seq))
					|| (!laneActiveNow && mhPre &&
						mhPre->activeMemoSealSeq.load(std::memory_order_acquire) == static_cast<uint64_t>(c.seq))))
				return false;
			// L-CORE s3: the renderer's memo is sealed at every Begin with or without the lane. With a bound lane Begin() seals it after
			// the lane's seal (the seal reuses a publication); otherwise (no lane, lane waiting, lane off) it is sealed here.
			struct MemoSeal
			{
				std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
				uint64_t seq = 0;
				uint64_t seals = 0;
				SkeletonModule* self = nullptr;
				const void* host = nullptr;
				~MemoSeal()
				{
					if (memo && memo->Seals() == seals)
					{
						memo->SetRenderThread(std::this_thread::get_id());
						memo->OnSeal(seq);   // releases the previous frame's GPU spots (their reserve) before the next grant
						self->PlanNoLaneGpu(host);
					}
				}
			} memoSeal;
			memoSeal.self = this;
			memoSeal.host = c.host;
			std::shared_ptr<MemoHost> memoHost;
			if (c.phase == RE::FramePhase::Begin && c.seq > 0)
				if ((memoHost = rec ? std::atomic_load(&rec->memo) : nullptr))
				{
					memoHost->activeMemoSealSeq.store(static_cast<uint64_t>(c.seq), std::memory_order_release);
					memoSeal.memo = memoHost->memo;
					memoSeal.seq = static_cast<uint64_t>(c.seq);
					memoSeal.seals = memoSeal.memo->Seals();
				}
			if (memoHost)
				DeriveMemoWindow(c.host, memoHost, memoSeal.seq, st);
			if (!st || !st->active.load(std::memory_order_acquire) || c.seq <= 0)
				return false;
			const uint64_t epoch = VpFrameAnalysis::SourceFrameTap::Epoch();
			if (epoch != st->seenEpoch)
			{
				st->seenEpoch = epoch;
				if (st->ownerGen != VpFrameAnalysis::SourceFrameTap::Generation(c.host))
				{
					Reconcile(c.host, -1);   // stale state of a dead renderer at this address: rebuild
					return false;
				}
				if (!VpFrameAnalysis::SourceFrameTap::Wants(c.host))
					Reconcile(c.host, -1);   // the tap was lost: register it again
			}
			if (c.phase == RE::FramePhase::Begin)
			{
				// W23-BLOCKER1: retire the prior source frame ONCE now that all its motionDraws and cadenceRepeats are done.
				if (st->activeRenderSeq != 0 && st->activeRenderSeq != static_cast<uint64_t>(c.seq))
				{
					if (const std::shared_ptr<Bundle> prevB = std::atomic_load(&st->bundle))
						prevB->lane.OnFrameRetired(st->activeRenderSeq, 0u);
					st->activeRenderSeq = 0;
				}
				st->activeRenderSeq = static_cast<uint64_t>(c.seq);
				Begin(*st, c.seq, c.width, c.height);
			}
			else
			{
				const RE::DrawJob* job = RE::PayloadOf<RE::DrawJob>(c);
				// Direct unit tests pass phaseData == nullptr and expect immediate retire; live NotifyAfterRender passes
				// DrawJob* and defers retire until the next distinct Begin / Flush / GpuReleased so multi-draw & cadenceRepeat stay pinned.
				const bool retireSourceFrame = !job;
				const bool secondaryDraw = c.seq > 0 && st->lastAfterRenderSeq == static_cast<uint64_t>(c.seq);
				if (c.seq > 0)
					st->lastAfterRenderSeq = static_cast<uint64_t>(c.seq);
				const bool runPostSubmitGap = !job || (job->rendered && !secondaryDraw);
				AfterRender(*st, c.seq, retireSourceFrame, false, 0u, runPostSubmitGap, secondaryDraw);
			}
			return false;   // observation only: never a take-over
		}

		// R12 AfterPresent: ONE call per frame at the end of the host's present block (refs/107 S5). The kind maps onto the spare slot's trigger;
		// the slot keys per SOURCE frame (a cadence repeat keeps its film frame's key), so it fires at most once per source frame. Inert (no write
		// to the outcome) without an active lane for this host or with no sequence. Render thread.
		void SkeletonModule::OnAfterPresent(RE::FrameContext& c, RE::PresentContext& p)
		{
			// fx/dv-frame-quiet (refs/121): the frame's native GPU work VP deferred (the monitor's tile pass + copy, the hooks' copies)
			// is issued here, after the submit and outside libplacebo's frame, for every host and before any early return below.
			FrameQuiet::Deferred::EndThisFrame();
			if (c.host != nullptr && Hub::ExtensionHub::Instance().OriginalPathway(c.host))
			{
				if (p.presenter != nullptr && records_.Find(c.host))
				{
					if (p.presenter->spareSlotMs.load(std::memory_order_relaxed) != 0.0)
						p.presenter->spareSlotMs.store(0.0, std::memory_order_release);
					if (p.presenter->overloadArbiterConnected)
						p.presenter->SyncOverloadState(false, true);
				}
				Vpv::Capture::SourcePlanes::EndSlot(c.host);
				return;
			}
			RecordRenderTid(c.host);
			const std::shared_ptr<HostRecord> rec = records_.Find(c.host);
			const std::shared_ptr<HostState> st = rec ? std::atomic_load(&rec->lane) : nullptr;
			if (c.seq > 0)
				if (const std::shared_ptr<MemoHost> mhq = rec ? std::atomic_load(&rec->memo) : nullptr)
				{
					// QKP B: the presented source seq (a repeat re-presents the same seq: only a forward move counts), with or without the lane.
					const uint64_t pseq = static_cast<uint64_t>(c.seq);
					if (pseq > mhq->lastPresentedSeq.load(std::memory_order_relaxed))
					{
						mhq->lastPresentedSeq.store(pseq, std::memory_order_relaxed);
						mhq->memo->NotePresented(pseq);
					}
				}
			if (!st || !st->active.load(std::memory_order_acquire) || c.seq <= 0)
			{
				// W23-SK-H4 + W4-1 + D1 #3: if the lane is inactive, disconnect the arbiter and clear
				// any stale Presenter::spareSlotMs published before AnalysisLane turned off on VP-V.
				if (p.presenter != nullptr)
				{
					if (!st || !st->active.load(std::memory_order_acquire))
						p.presenter->spareSlotMs.store(0.0, std::memory_order_release);
					p.presenter->SyncOverloadState(false, true);
				}
				Vpv::Capture::SourcePlanes::EndSlot(c.host);
				return;
			}
			if (st->resetSparePending.exchange(false, std::memory_order_acq_rel))
			{
				st->spare.Reset();
				st->spare.SetBudget(0.0, 0.0);
				st->budgetFeed.ResetSource(p.presenter);
				st->overload.Reset();
				st->lastOverloadSeq = 0;
				st->lastOverloadFillNotice.clear();
				if (p.presenter != nullptr)
					p.presenter->SyncOverloadState(false, true);
			}
			const VpSkeleton::SpareTrigger trigger = p.kind == RE::AfterPresentKind::AfterLastExtra ? VpSkeleton::SpareTrigger::AfterLastExtra :
				p.kind == RE::AfterPresentKind::NoExtras ? VpSkeleton::SpareTrigger::PostPresentNoExtras : VpSkeleton::SpareTrigger::BeforeDequeueWait;
			const VpSkeleton::SpareReport r = st->budgetFeed.OnAfterPresent(st->spare,
				Vpv::Skeleton::FactsOf(c, p, trigger, st->timing.lastRenderOnlyMs, st->periodMs), p.presenter);   // S0
			Vpv::Capture::SourcePlanes::EndSlot(c.host);   // CFA-3A R8-M3: the slot has fired; the kept P13 plane views end with it
			if (r.coreDeferred > 0)
				st->overload.NoteCoreDeferred(r.coreDeferred);
			const uint64_t oseq = static_cast<uint64_t>(c.seq);
			// W4-T1-FIX (B-1): SpareHost::Fire returns SpareOutcome::Off whenever WorkCount()==0 (current production state),
			// so never gate OverloadArbiter on r.outcome != Off; deduplicate per distinct presented source frame via lastOverloadSeq.
			if (!p.cadenceRepeat && p.kind != RE::AfterPresentKind::Plain && oseq != st->lastOverloadSeq &&
				r.outcome != VpSkeleton::SpareOutcome::AlreadyRan)
			{
				st->lastOverloadSeq = oseq;
				const double nowMs = (p.now > 0.0 && std::isfinite(p.now))
					? (p.now * 1000.0)
					: (static_cast<double>(nowUs_()) / 1000.0);
				const bool extrasActive = p.presenter != nullptr && p.presenter->extrasConfiguredForArbiter;
				const VpSkeleton::OverloadState ov = st->overload.Step(nowMs, st->budgetFeed.Budget(), extrasActive, st->tdFullTier);
				std::string notice;
				if (st->overload.TakeFillNotice(&notice))
					st->lastOverloadFillNotice = notice;
				const bool fillsAllowed = VpSkeleton::FillAllowed(ov);
				if (const std::shared_ptr<Bundle> b = std::atomic_load(&st->bundle))
					b->lane.SetOptionalFillsAllowed(fillsAllowed);
				if (const std::shared_ptr<MemoHost> mh = MemoEntryOf(st->host))
					if (mh->memo)
						mh->memo->SetOptionalFillsAllowed(fillsAllowed);
				if (p.presenter != nullptr)
					p.presenter->SyncOverloadState(true, VpSkeleton::ExtrasAllowed(ov));
			}
			if (st->overload.State().step != st->shownOverloadStep || st->overload.FillLine() != st->shownOverloadFillLine)
				Refresh(*st);
		}

		// The input-queue term of the lane lead. CALL CONTRACT: any thread, any rate (the host calls it once per frame; calls in bursts or several
		// per frame are fine): every call is one timestamped sample of the queue size, and the published value is the LOWEST size among the samples of
		// the last kLeadWindowSeconds of real time (a fall is taken at once, a rise only when the whole window is above it). A host that stops calling
		// leaves the last value published; the lane lead then ages out through the starve peak, not by itself. PublishLaneLead is a
		// compare-and-swap that leaves the other terms alone and does nothing when the value did not change.
		void SkeletonModule::OnCollectAhead(HostState& st, const RE::QueueView& view)
		{
			const uint8_t size = view.size > 255u ? uint8_t(255) : uint8_t(view.size);
			PublishLaneLead(st.host, double(LowestLeadSample(st.leadMutex, st.leadWindow, nowUs_(), size)));
		}

		void SkeletonModule::Begin(HostState& st, int64_t seqIn, int hintWidth, int hintHeight)
		{
			const uint64_t seq = static_cast<uint64_t>(seqIn);
			const uint64_t now = nowUs_();
			if (st.lastBeginUs != 0 && now > st.lastBeginUs)
			{
				const double dtMs = static_cast<double>(now - st.lastBeginUs) / 1000.0;
				if (dtMs >= 0.5 && dtMs <= 1000.0)   // a pause or a burst is not a period
					st.periodMs = st.periodMs > 0.0 ? 0.9 * st.periodMs + 0.1 * dtMs : dtMs;
			}
			st.lastBeginUs = now;
			++st.frames;

			const std::shared_ptr<Resync::HostResync> resync = Resync::ResyncExtension::LookupFor(st.host);
			VpSeal::FrameSeal* seal = resync ? &resync->seal : nullptr;
			if (!resync || !resync->Sealing())
			{
				if (std::atomic_load(&st.bundle) || std::atomic_load(&st.pendingCarryBundle))
					StopBundle(st);
				st.waiting = "waiting: shared FrameSeal unavailable";
				Refresh(st);
				return;
			}
			if (!st.sealHooked)
			{
				if (std::atomic_load(&st.bundle) || std::atomic_load(&st.pendingCarryBundle))
					StopBundle(st);
				st.waiting = "waiting: the shared seal was not available when the lane was switched on (switch the lane on again)";
				Refresh(st);
				return;
			}
			if (!seal->Current())
			{
				if (std::atomic_load(&st.bundle) || std::atomic_load(&st.pendingCarryBundle))
					StopBundle(st);
				st.waiting = "waiting: no Indicator sealed yet";
				Refresh(st);
				return;
			}
			uint32_t srcW = st.srcW.load(std::memory_order_relaxed);
			uint32_t srcH = st.srcH.load(std::memory_order_relaxed);
			if ((srcW == 0 || srcH == 0) && hintWidth > 0 && hintHeight > 0)
			{
				srcW = static_cast<uint32_t>(hintWidth);
				srcH = static_cast<uint32_t>(hintHeight);
			}
			const Dims dims{ srcW, srcH };
			if (dims.width == 0 || dims.height == 0)
			{
				if (std::atomic_load(&st.bundle) || std::atomic_load(&st.pendingCarryBundle))
					StopBundle(st);
				const uint64_t skipped = VpFrameAnalysis::SourceFrameTap::Skipped(st.host);
				st.waiting = skipped != 0 ?
					"waiting: source frames arrive but their luma could not be decoded (" + std::to_string(skipped) + " frame(s))" :
					"no source frames: needs frame_analysis_store=on";
				Refresh(st);
				return;
			}
			st.waiting.clear();

			GpuWiring wiring;
			const uint64_t sizeKey = (uint64_t(dims.width) << 32) | dims.height;
			if (st.gpuMemorySizeKey != sizeKey || st.gpuMemoryGen != st.settingsGen.load(std::memory_order_relaxed))
			{
				st.gpuMemoryNote.clear();   // a new size or settings generation: ask again
				st.gpuMemorySizeKey = sizeKey;
				st.gpuMemoryGen = st.settingsGen.load(std::memory_order_relaxed);
			}
			// K#11 (169 AMEND) / Audit MEDIUM-2: pre-check private working memory BEFORE wiring/rebuild only when a
			// bundle build/rewire is actually needed (never polls DXGI every frame when !needPreCheck), reusing the
			// single QueryCard result inside the configure block below.
			const std::shared_ptr<Bundle> current = std::atomic_load(&st.bundle);
			const bool wantGapAhead = st.settings.gpuGap == GpuGapMode::AfterRender;
			const bool needPreCheck = !current || !SameDims(current->dims, dims)
				|| current->wiring.dispatcher == nullptr || current->wiring.gapAhead != wantGapAhead
				|| current->wiring.compactGrain != st.dispatcherCompact;
			bool preQueried = false;
			bool preKnown = false;
			CardProfile preCard;
			std::string preWhy;
			if (needPreCheck && st.dispatcher != nullptr && st.gpuMemoryNote.empty())
			{
				preQueried = true;
				if (cardOverride_)
					preCard = card_;
				preKnown = cardOverride_ || QueryCard(D3d11DeviceOf(st.host), preCard, preWhy);
				// W23-SK-H1 / W23-REG-M1: compare ONLY the unallocated delta of private working memory at `dims`
				// (sized for the upcoming tap ring depth `3 + R + L` when gap-ahead is enabled) against FreeVram,
				// so 1080p -> 4K upshifts, tap ring expansion, and lazy allocations are never bypassed.
				const QueueShape preQueue = CurrentQueue(st.host);
				const unsigned preRenderAhead = CappedRenderAhead(preQueue.renderAhead);
				const unsigned preLaneLead = (std::min<unsigned>)(preQueue.laneLead, LaneLeadCap(preQueue.renderAhead));
				const size_t targetTapSlots = wantGapAhead
					? (std::min<size_t>)(Vpv::Skeleton::SkeletonGpuDispatcher::kMaxTapRing,
						(std::max<size_t>)(Vpv::Skeleton::SkeletonGpuDispatcher::kTapRing, 3u + size_t(preRenderAhead) + size_t(preLaneLead)))
					: Vpv::Skeleton::SkeletonGpuDispatcher::kTapRing;
				const uint64_t needPriv = st.dispatcher->PrivateBytes(dims, wantGapAhead, targetTapSlots);
				const uint64_t heldPriv = st.dispatcher->ActualPrivateBytes(dims);
				const uint64_t privDelta = needPriv > heldPriv ? needPriv - heldPriv : 0u;
				if (preKnown && privDelta > preCard.FreeVram())
				{
					st.gpuMemoryNote = "GPU products not made: private working memory " + std::to_string(privDelta >> 20) +
						" MiB exceeds the free video memory " + std::to_string(preCard.FreeVram() >> 20) + " MiB (" +
						Dimensions(dims) + ")";
				}
			}
			wiring.dispatcher = st.gpuMemoryNote.empty() ? st.dispatcher.get() : nullptr;
			if (st.dispatcher && wiring.dispatcher == nullptr)
			{
				st.dispatcher->SetLane(nullptr);   // the old lane is about to be replaced: no dangling pointer
				st.dispatcher->SetP13Lookup(nullptr);
			}
			wiring.gapAhead = wiring.dispatcher != nullptr && wantGapAhead;
			wiring.compactGrain = wiring.dispatcher != nullptr && st.dispatcherCompact;
			wiring.p13Tap = wiring.dispatcher != nullptr && st.settings.TapRingWanted();
			const uint64_t beginDiscDone = st.queueDiscontinuityDone.load(std::memory_order_acquire);
			const uint64_t beginDiscGen = st.queueDiscontinuityGen.load(std::memory_order_acquire);
			const bool discQuietAtBegin = (beginDiscGen == beginDiscDone);
			const std::shared_ptr<Bundle> pendingCarry = std::atomic_exchange(&st.pendingCarryBundle, std::shared_ptr<Bundle>());
			const uint64_t pendingCarryEpoch = st.pendingCarryEpoch.exchange(0u, std::memory_order_acq_rel);
			const uint64_t pendingCarryDiscGen = st.pendingCarryDiscGen.exchange(0u, std::memory_order_acq_rel);
			std::shared_ptr<Bundle> carrySource = discQuietAtBegin ? current : std::shared_ptr<Bundle>();
			if (current && !discQuietAtBegin)
				current->lane.ClearCarried();
			const bool rebuild = !current || !SameDims(current->dims, dims) || !current->wiring.Same(wiring);
			std::shared_ptr<Bundle> b = current;
			uint64_t memoEpochPreSeed = 0;
			uint64_t discGenPreSeed = beginDiscGen;
			if (rebuild)
			{
				std::shared_ptr<VpSkeleton::SkeletonMemo> hostMemo = MemoHostOf(st.host, true);
				if (!hostMemo)
					hostMemo = std::make_shared<VpSkeleton::SkeletonMemo>();   // memo table full: the lane keeps a memo of its own (not reachable by MemoFor)
				// L-CORE s5: declare render thread immediately, strictly BEFORE BindConsumers / threads.Start() / OnRenderStart.
				hostMemo->SetRenderThread(std::this_thread::get_id());
				if (current)
				{
					memoEpochPreSeed = hostMemo->Epoch();
					if (pendingCarry)
						pendingCarry->lane.ClearCarried();
				}
				else if (pendingCarry && pendingCarry->memo == hostMemo && discQuietAtBegin && pendingCarryDiscGen == beginDiscGen)
				{
					carrySource = pendingCarry;
					memoEpochPreSeed = pendingCarryEpoch;
					discGenPreSeed = pendingCarryDiscGen;
				}
				else if (pendingCarry)
				{
					pendingCarry->lane.ClearCarried();
				}
				const std::weak_ptr<HostState> weakSt = LaneStateOf(st.host);
				VpSkeleton::LaneLeaseOf leaseOf = [weakSt](VpSkeleton::ProductId id) {
					// Any thread: the host's CURRENT bundle is held for the call (the lease then holds the lane state).
					if (const std::shared_ptr<HostState> s2 = weakSt.lock())
						if (const std::shared_ptr<Bundle> cur = std::atomic_load(&s2->bundle))
							return cur->lane.Lease(id);
					return VpSkeleton::LaneLease();
				};
				if (current)
				{
					st.oldBundleJobsJoined = false;
					current->threads.Stop();   // GEM SK-LIFECYCLE: the current bundle's workers are joined before the replacement is built
					st.oldBundleJobsJoined = true;
				}
				if (current || carrySource || (pendingCarry && pendingCarry->memo == hostMemo))
				{
					if (const std::shared_ptr<MemoHost> mhq = MemoEntryOf(st.host))
					{
						mhq->lastPresentedSeq.store(0, std::memory_order_release);
						mhq->resetPresentLag.store(true, std::memory_order_release);
						mhq->lastBeginSeq = 0;
					}
					hostMemo->Clear();   // G0 S4: a graph rebuild is a discontinuity: every memo spot of the old graph is released
					VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(st.host);   // L-03: match resync-era ClearHost (:2127)
					st.spare.Reset();
					st.spare.SetBudget(0.0, 0.0);
					st.budgetFeed.ResetSource();
					st.lastOverloadSeq = 0;
				}
				const std::weak_ptr<HostRecord> weakRec = records_.Find(st.host);
				VpSkeleton::AnalysisLane::LiveFill externalLiveFill = [weakRec](
					const VpSkeleton::Node& n, uint64_t s, int live, VpAncestry::Header& hdr, uint32_t missing) -> bool {
					if (const std::shared_ptr<HostRecord> r = weakRec.lock())
						if (const std::shared_ptr<const IExternalDemand::ExternalLiveFill> fn = std::atomic_load(&r->externalLiveFill))
							return (*fn)(n, s, live, hdr, missing);
					return false;
				};
				b = std::make_shared<Bundle>(dims, seq, nowUs_, wiring, hostMemo, std::move(leaseOf),
					std::atomic_load(&qualityFactory_),
					&st.entranceLiveDriven, st.host, std::move(externalLiveFill), &st.tapCounters);
				b->lane.SetRegulatorSheddingEnabled(GetRegulatorGate() == RegulatorGate::Act);
				st.leadPeak = 0;   // a new lane: the best lead is measured again
				st.leadPeakAtUs = now;
				st.lastUsedLead = 0;
				b->lane.BindIndicator(seal->Current());
				b->lane.OnSealed(seq, 0);   // the shared seal already passed this frame before this lane existed
			}
			else if (b && b->memo)
			{
				// L-CORE s5: refresh render thread on kept bundle BEFORE BindConsumers / threads.Start() / OnRenderStart.
				b->memo->SetRenderThread(std::this_thread::get_id());
			}
			const uint32_t gen = st.settingsGen.load(std::memory_order_relaxed);
			const bool periodMoved = b->configuredPeriodMs > 0.0 && st.periodMs > 0.0 &&
				std::abs(st.periodMs - b->configuredPeriodMs) > 0.3 * b->configuredPeriodMs;
			const bool periodKnown = b->configuredPeriodMs <= 0.0 && st.periodMs > 0.0;
			// A render-ahead term nobody refreshed for 8 source periods is stale (render-ahead was switched off, or its plan stopped): unwire it
			// (the depths fall back to their floors, shown by skeleton_queue) instead of keeping an old value wired.
			if ((CurrentQueue(st.host).wired & QueueShape::kRenderAhead) != 0 && st.periodMs > 0.0)
			{
				const uint64_t last = st.lastQueueDepthUs.load(std::memory_order_relaxed);
				if (last != 0 && now > last + static_cast<uint64_t>(8.0 * st.periodMs * 1000.0))
					UnpublishRenderAhead(st.host);
			}
			const QueueShape fedQueue = CurrentQueue(st.host);   // one snapshot per frame: a feed on another thread never races the graph build
			QueueShape queue = fedQueue;
			// The ring slots bound R + L together (RingSlotBudget); a feed above them is capped here, and the cap is shown (skeleton_lane_lead).
			queue.renderAhead = uint8_t(CappedRenderAhead(fedQueue.renderAhead));
			queue.laneLead = uint8_t((std::min<unsigned>)(fedQueue.laneLead, LaneLeadCap(fedQueue.renderAhead)));
			st.queueFed = fedQueue;
			st.queueUsed = queue;
			if (fedQueue.wired & QueueShape::kLaneLead)
			{
				// A decaying peak: the best lead of the last kLeadPeakHoldSeconds. A lead that stays lower for that long is the new normal (the
				// starve entry releases by itself); a dip shorter than that is shown.
				if (queue.laneLead >= st.leadPeak || now > st.leadPeakAtUs + static_cast<uint64_t>(kLeadPeakHoldSeconds * 1e6))
				{
					st.leadPeak = queue.laneLead;
					st.leadPeakAtUs = now;
				}
				if (queue.laneLead < st.lastUsedLead)
					++st.starveEvents;   // the queue the lane can look into got shorter: shown as skeleton_queue_starve while below the peak
				st.lastUsedLead = queue.laneLead;
			}
			const bool queueMoved = b->configuredQueue != queue;   // the record histories follow the queue (R + L + look-ahead)
			// MV7: the declared VRAM users (optical-flow engines, interpolator, camera model, BasicChroma's output, ...) moved: re-plan, but not
			// more often than a moved period (a producer re-sizing its textures must not rebuild the graph every frame).
			const uint64_t vramVersion = VpSkeleton::VramUsers::Instance().Version();
			const bool vramMoved = b->configuredVramVersion != vramVersion && b->framesSinceConfigure >= kReconfigureMinFrames;
			const uint64_t extVersion = externalVersion_.load(std::memory_order_acquire);
			// external demand changed: re-plan at once (rare); the shortfall moved: re-plan, but at most once per kVramReplanMinGapFrames (CB-B-4)
			const bool extMoved = b->configuredExtVersion != extVersion
				|| (st.vramReplan && b->framesSinceConfigure >= kVramReplanMinGapFrames);
			// GEM-W1A S1, restored by GF-P2b MUST-4 (GV AMEND 1): the memo's GPU need follows its window (re-derived every frame) and its
			// lazily registered GPU fills (P1 GPU / edge map register at Entrance, after the first Begin's Configure), neither in QueueShape.
			// A bound lane is planned only here (PlanNoLaneGpu returns early), so a moved need re-plans, rate-limited like vramMoved (as the
			// no-lane path re-plans on plannedNeed). The lane's Configure re-plans a kept graph whose plan moved (AnalysisLane.h, MUST-4 (2)).
			const std::vector<uint64_t> memoLevels = b->memo->GpuNeedLevels();
			const uint64_t memoNeed = memoLevels.empty() ? 0u : memoLevels.front();
			const bool memoNeedMoved = b->configuredMemoNeed != memoNeed
				&& ((b->configuredMemoNeed == 0 && memoNeed != 0) || b->framesSinceConfigure >= kReconfigureMinFrames);
			const bool wantNonDiscontinuityReconfig = queueMoved || vramMoved || extMoved || memoNeedMoved
				|| ((periodMoved || periodKnown) && b->framesSinceConfigure >= kReconfigureMinFrames)
				|| b->framesSinceConfigure >= kNoLaneReplanFrames;
			const bool discontinuityRebuild = b->lane.NeedsDiscontinuityRebuild(seq);
			if (rebuild || discontinuityRebuild || ((b->configuredGen != gen || wantNonDiscontinuityReconfig) && !b->lane.HasInFlightGpuJob()))
			{
				CardProfile card;
				std::string why;
				bool known = false;
				if (preQueried)
				{
					card = preCard;
					why = preWhy;
					known = preKnown;
				}
				else
				{
					if (cardOverride_)
						card = card_;
					known = cardOverride_ || QueryCard(D3d11DeviceOf(st.host), card, why);
				}
				st.cardNote = known ? std::string() : why;
				TierInput tier;
				tier.framePeriodMs = st.periodMs;
				// MV7: the VRAM users outside the product catalog. What they hold is already inside the adapter's CurrentUsage, so it is VP's own
				// usage (re-planned, never counted twice) and each user is in the plan: the lane products are granted what is left.
				// OVER-GRANT NOTE: a STEPPED user (BasicChroma's output) that the plan sheds still holds its texture until its own module frees it
				// (nothing frees it for the governor yet), so the plan alone would grant that memory to products while it is occupied. The bytes a
				// user holds above what the plan gave it are planned as TRANSIENT in the next Configure (vramShortfall, below), and the plan's own
				// ownUsage drops only when the module Withdraws (VramUsers::Take: heldBytes follows Declare / Withdraw, never the plan).
				const VpSkeleton::VramUsers::Snapshot declared = VpSkeleton::VramUsers::Instance().Take();
				tier.otherUsers = declared.users;
				{
					// GEM SK-VRAM: the memo's GPU spots are a user of the SAME ledger (as PlanNoLaneGpu / MemoGpuGrant.h): added here from its
					// need levels, so the plan's scratch-arena grant (read below) exists. No second ledger.
					if (memoNeed != 0)
						tier.otherUsers.push_back(VpSkeleton::MakeMemoVramUser(memoLevels, "skeleton memo"));
				}
				// K#11 (162 AS-IS): include the skeleton's own held VRAM (memo GPU spots + dispatcher product/graveyard textures)
				// so PlanVram does not double-count them as other-app usage. PrivateBytes stays outside ownUsageBytes.
				uint64_t ownHeld = declared.heldBytes + b->memo->GpuBytes();
				if (wiring.dispatcher != nullptr)
					ownHeld += wiring.dispatcher->AllocatedBytes() + wiring.dispatcher->GraveyardBytes();
				tier.ownUsageBytes = ownHeld;
				// CB-B-4: a user the last plan stepped down that still holds more than its grant is HELD at that level (VramUser::holdLevel):
				// its held bytes count once inside the plan, not again as transient pressure that sheds it (or others) a second time.
				uint64_t heldUsed = 0;
				if (const std::shared_ptr<const VpSkeleton::GovernorPlan> prevPlan = b->lane.CurrentGovernorPlan())
					for (VpSkeleton::VramUser& u : tier.otherUsers)
						for (const std::pair<uint16_t, uint64_t>& h : declared.heldById)
							if (h.first == u.id)
								if (const VpSkeleton::UserGrant* g = prevPlan->Find(u.id))
									if (g->reduced && g->bytes < h.second)
									{
										u.holdLevel = g->level;
										u.heldBytes = h.second;
										heldUsed += h.second - g->bytes;
									}
				tier.transientBytes = st.vramShortfall > heldUsed ? st.vramShortfall - heldUsed : 0u;
				st.vramShortfallUsed = st.vramShortfall;
				st.vramReplan = false;
				GraphSettings gs;
				gs.dims = dims;
				gs.renderAhead = queue.renderAhead;
				gs.laneLead = queue.laneLead;
				const size_t capacity = resync->queueCapacity.load(std::memory_order_acquire);
				gs.queueDepth = static_cast<uint16_t>((std::max<size_t>)(4u, (std::min<size_t>)(capacity, 64u)));
				gs.lookAheadWalk = queue.lookAheadWalk;
				gs.ofaPresent = false;
				gs.cardProfileKey = card.Identity();
				ConsumerDecl report;
				report.id = 1;
				report.name = "skeleton.report";
				const VpSkeleton::ProductId consumed[] = { VpSkeleton::kP1HalfLuma, VpSkeleton::kP4SourceStats, VpSkeleton::kP10GrainSplit,
					VpSkeleton::kP11RegionBlockStats, VpSkeleton::kP12LightLevel };
				// U7 v2: the scene sequence judge reads P4 back to seq - kScenePrimeFrames (the re-prime window, the gap check against the
				// tracker's newest frame, a late reader's verdict): declared as a lag so the graph keeps those records (P4 history 1 alone
				// left them out of the ring: a frame without a record lost the cut after it, and a late reader judged without context).
				// 15c-c8: a lane raised by consumer demand reports only the CPU products P1 / P4 (the GPU products have no consumer there and
				// no dispatcher: nothing turns on without a consumer, coordinator ruling 2026-11-15).
				const size_t reported = st.laneRaise.empty() ? sizeof(consumed) / sizeof(consumed[0]) : 2u;
				for (size_t i = 0; i < reported; ++i)
					VpSkeleton::AddConsume(report, consumed[i],
						consumed[i] == VpSkeleton::kP4SourceStats ? uint8_t(kScenePrimeFrames) : uint8_t(0));
				std::vector<ConsumerDecl> consumers{ report };
				// SK-W stage D: the consumers other components declared (the camera link): their products and ancestors join the graph.
				std::vector<VpSkeleton::ProductId> outside;
				size_t duplicates = 0;
				bool wantsFit = false;
				CollectExternal(st.host, consumers, outside, wantsFit, duplicates);
				st.externalConsumers = consumers.size() - 1;
				st.externalDuplicates = duplicates;
				st.wantsCameraFit = wantsFit;
				// 15c-c8: the engine feed runs for an external consumer that reads the engine's pair / field or a camera product (whose inputs they
				// are), not for every external consumer: the LED drive reads P4 only, and a feed without a reader is work (and an "engine feed"
				// notice) with no consumer.
				st.feedNeeded = false;
				for (size_t i = 1; i < consumers.size(); ++i)
					st.feedNeeded = st.feedNeeded || ReadsEngineProduct(consumers[i]) || ReadsCameraProduct(consumers[i]);
				if (st.feedNeeded)
					for (VpSkeleton::ProductId p : { VpSkeleton::kP2VectorPair, VpSkeleton::kP2mMatcherPair, VpSkeleton::kP3AnalysisField })
					{
						bool have = false;
						for (VpSkeleton::ProductId q : outside)
							have = have || q == p;
						if (!have)
							outside.push_back(p);   // the engine feed publishes the pair and the field; the lane never makes them
					}
				b->lane.SetRegulatorSheddingEnabled(GetRegulatorGate() == RegulatorGate::Act);
				b->lane.SetStormHold(Resync::ResyncExtension::StormHeld(st.host));
				// The dispatcher's private working memory (tap ring, grain-split working textures) is outside the product
				// declarations the governor plans: count it as used, and refuse the GPU products when it alone does not fit.
				if (wiring.dispatcher != nullptr)
				{
					// W23-SK-H1 / W23-REG-M1: charge only the unallocated delta of private working memory at `dims`
					// (budgeted for the upcoming tap ring depth `3 + R + L`), so upshifts, tap ring growth, and
					// lazily allocated splitters are budgeted without double-counting held taps.
					const size_t targetTapSlots = wiring.gapAhead
						? (std::min<size_t>)(Vpv::Skeleton::SkeletonGpuDispatcher::kMaxTapRing,
							(std::max<size_t>)(Vpv::Skeleton::SkeletonGpuDispatcher::kTapRing, 3u + size_t(queue.renderAhead) + size_t(queue.laneLead)))
						: Vpv::Skeleton::SkeletonGpuDispatcher::kTapRing;
					const uint64_t needPriv = wiring.dispatcher->PrivateBytes(dims, wiring.gapAhead, targetTapSlots);
					const uint64_t heldPriv = wiring.dispatcher->ActualPrivateBytes(dims);
					const uint64_t privDelta = needPriv > heldPriv ? needPriv - heldPriv : 0u;
					if (known && privDelta > card.FreeVram())
					{
						st.gpuMemoryNote = "GPU products not made: private working memory " + std::to_string(privDelta >> 20) +
							" MiB exceeds the free video memory " + std::to_string(card.FreeVram() >> 20) + " MiB (" +
							Dimensions(dims) + ")";
					}
					card.vramUsageBytes += privDelta;
				}
				// The registry is the Bundle's: the tap form (TapFormProducts) when a GPU dispatcher is wired, else the plain one;
				// either way built with the measured source period and the queue frames: the record histories
				// (quality_pattern, td.trail_summary) are max(floor seconds, queue x period).
				b->registry = Bundle::MakeRegistry(b->wiring, st.periodMs, VpSkeleton::QueueFrames(gs), b->dims);
				// Stop lane workers before Configure so no CPU worker job is mid-write on the old state
				// while CarryCpuFrom snapshots published slots (restarted below if startWorkers_).
				if (b->threads.Running())
					b->threads.Stop();
				b->lane.SetExternalProducts(outside);
				b->lane.Configure(st.settings.lane, b->registry, consumers, gs, card, tier, seq, false,
					startWorkers_ ? (seq + 1u) : seq);
				const auto discontinuityMoved = [&]() -> bool {
					return b->memo->Epoch() != memoEpochPreSeed
						|| st.queueDiscontinuityGen.load(std::memory_order_acquire) != discGenPreSeed
						|| st.queueDiscontinuityDone.load(std::memory_order_acquire) != discGenPreSeed;
				};
				bool seededCpu = false;
				if (rebuild && carrySource && carrySource->memo == b->memo && SameDims(carrySource->dims, dims) && !discontinuityMoved())
				{
					// Carry live-stamp-valid pure causal CPU products (P1/P4) into the replacement lane's own
					// SlotTable + carried_ cache across same-dims wiring/dispatcher rebuilds (if no concurrent OnQueue
					// reset/flush or resync-era discontinuity moved the epoch/generation during the rebuild window).
					b->lane.SeedCarriedCpuFrom(carrySource->lane, seq);
					seededCpu = true;
				}
				// Pre-publish check: if OnQueue or resync-era fired during SeedCarriedCpuFrom, clean `b`
				// while it is still private so stale pre-flush seeded slots are never published.
				if (seededCpu && discontinuityMoved())
				{
					b->lane.RebuildCleanWithoutCarry(st.settings.lane, b->registry, consumers, gs, card, tier, seq, false,
						startWorkers_ ? (seq + 1u) : seq);
					seededCpu = false;
				}
				if (rebuild && carrySource && !seededCpu)
					carrySource->lane.ClearCarried();
				if (!st.gpuMemoryNote.empty())
				{
					const auto uncarried = b->lane.TakePendingGpuCarry();
					if (!uncarried.empty())
						b->lane.InvalidateCarriedGpu(uncarried);
				}
				if (rebuild)
				{
					// Published after the graph is configured and BEFORE BindConsumers binds the lane to memo,
					// so off-thread Acquire never sees LaneBound() == true with a null/unconfigured bundle.
					// Dekker-ordered with OnQueue / seal->AddProvider (gen++ + seq_cst fence -> load bundle; here store bundle + seq_cst fence -> check epoch & gen/done).
					std::atomic_store(&st.bundle, b);
					std::atomic_thread_fence(std::memory_order_seq_cst);
					if (discontinuityMoved())
					{
						if (carrySource)
							carrySource->lane.ClearCarried();
						if (seededCpu)
						{
							b->lane.RebuildCleanWithoutCarry(st.settings.lane, b->registry, consumers, gs, card, tier, seq, false,
								startWorkers_ ? (seq + 1u) : seq);
							if (!st.gpuMemoryNote.empty())
							{
								const auto uncarried = b->lane.TakePendingGpuCarry();
								if (!uncarried.empty())
									b->lane.InvalidateCarriedGpu(uncarried);
							}
						}
						else
						{
							b->lane.ClearCarried();
						}
					}
					DrainPending(st, *b);
				}
				{
					// W4-1 / AG-code (Lead 13 ruling) + W6-CARBON HIGH-3: name the admitted optional-fill products in the current graph for FillOff
					// (JobClass::Fill && jobbed only — never Core, Derived, or Slice/td.*) and wire them into AnalysisLane so FillOff sheds them.
					std::vector<const char*> fillNames;
					std::vector<VpSkeleton::ProductId> fillIds;
					const VpSkeleton::Admission::AdmissionFacts fillFacts;
					if (const std::shared_ptr<VpSkeleton::LaneState> ls = b->lane.State())
						if (ls->graph.valid)
							for (const VpSkeleton::Node& n : ls->graph.nodes)
							{
								const VpSkeleton::StaticClass sc = VpSkeleton::Admission::ClassOf(n.id, fillFacts);
								if (sc.classed && sc.jobbed && sc.cls == VpSkeleton::JobClass::Fill && b->registry.Has(n.id))
								{
									fillIds.push_back(n.id);
									const char* nm = b->registry.Get(n.id).name;
									if (nm != nullptr && nm[0] != '\0')
										fillNames.push_back(nm);
								}
							}
					st.overload.SetOptionalFills(fillNames.empty() ? nullptr : fillNames.data(), fillNames.size());
					const bool fillsAllowed = VpSkeleton::FillAllowed(st.overload.State());
					b->lane.SetOptionalFillProducts(std::move(fillIds));
					b->lane.SetOptionalFillsAllowed(fillsAllowed);
					if (const std::shared_ptr<MemoHost> mh = MemoEntryOf(st.host))
						if (mh->memo)
							mh->memo->SetOptionalFillsAllowed(fillsAllowed);
				}
				// GF-P2b (gate G6 C2): the lane fills take the configured consumers' declared ahead depths (rebound when they move: also after
				// an extMoved Configure whose only change is a depth, which keeps the graph).
				b->BindConsumers(consumers);
				if (rebuild && current)
					current->lane.ClearCarried();
				// Refresh the memo window immediately after BindConsumers so MakeAheadNeed sees the newly bound ahead depths (not the
				// pre-bind aheadCompute=0 snapshot from OnFrame before Begin).
				if (const std::shared_ptr<MemoHost> mh = MemoEntryOf(st.host))
					DeriveMemoWindow(st.host, mh, seq, LaneStateOf(st.host), false);
				{
					// B1: the memo's GPU spots are budgeted against the VRAM ledger: the memo user's grant of this plan (GF-P2b S10: its own
					// id kUserSkeletonMemo, MakeMemoVramUser above; the scratch arena's kUserScratchArena / Extra grants are the arena's).
					// No grant = GPU memo fills decline visibly (NoLedgerGrant), nothing is allocated outside the ledger.
					bool memoGranted = false;
					uint64_t memoBudget = 0;
					// GF-P2b MUST-4 (2): the CURRENT users plan (a kept lane state's users re-plan when the memo's need moved, else the state's).
					if (const std::shared_ptr<const VpSkeleton::GovernorPlan> gp = b->lane.CurrentGovernorPlan())
						if (const VpSkeleton::UserGrant* g = gp->Find(uint16_t(VpSkeleton::kUserSkeletonMemo)))
						{
							memoGranted = g->bytes > 0;
							memoBudget = g->bytes;
						}
					b->memo->SetGpuBudget(memoGranted, memoBudget);
					// GF-P2b MUST-4 (3) / S10b: the ahead plan follows the grant, exactly as the no-lane path (PlanNoLaneGpu), so a memo that was
					// planned without a lane never keeps that stale plan (NotPlannedAhead limits) once a lane binds and grants it.
					VpSkeleton::AheadNeed an = b->memo->MakeAheadNeed(b->memo->Window());
					an.grantBytes = memoGranted ? memoBudget : 0u;
					b->memo->SetAheadPlan(VpSkeleton::PlanAheadLadder(an));
				}
				{
					// What the declared users still hold above their grant: planned as transient at the next Configure (once).
					uint64_t shortfall = 0;
					if (const std::shared_ptr<const VpSkeleton::GovernorPlan> gp = b->lane.CurrentGovernorPlan())
						for (const std::pair<uint16_t, uint64_t>& h : declared.heldById)
							if (const VpSkeleton::UserGrant* g = gp->Find(h.first))
								if (g->bytes < h.second)
									shortfall += h.second - g->bytes;
					if (shortfall != st.vramShortfallUsed)
						st.vramReplan = true;
					st.vramShortfall = shortfall;
					// Which look-ahead products the queue could not feed (names of the short-queue substitutions), for the starve line: built here,
					// at a graph change, not every frame.
					std::string reduced;
					if (const std::shared_ptr<VpSkeleton::LaneState> ls = b->lane.State())
						for (const VpSkeleton::Node* n : ls->graph.ReducedNodes())
							if (n->reducedFrom != VpSkeleton::kNoProduct && b->registry.Has(n->reducedFrom))
								reduced += std::string(reduced.empty() ? "" : ", ") + b->registry.Get(n->reducedFrom).name;
					st.starveReduced = reduced;
				}
				b->configuredGen = gen;
				b->configuredPeriodMs = st.periodMs;
				b->configuredQueue = queue;
				b->configuredVramVersion = vramVersion;
				b->configuredExtVersion = extVersion;
				b->configuredMemoNeed = memoNeed;
				b->framesSinceConfigure = 0;
				++st.configures;
			}
			++b->framesSinceConfigure;
			if (startWorkers_ && st.active.load(std::memory_order_acquire) && !b->threads.Running())
				b->threads.Start();   // false (no thread) while the lane has no graph; retried each frame

			// Drops reported by the queue thread, applied here (the lane is render-thread state).
			std::vector<uint64_t> drops;
			{
				std::lock_guard<std::mutex> lock(st.dropMutex);
				drops.swap(st.drops);
			}
			for (uint64_t d : drops)
			{
				b->lane.OnFrameDropped(d);
				++st.dropsApplied;
			}

			if ((st.feedNeeded || st.wantsCameraFit))
			{
				VpMotion::IVectorEngine* nextEngine = engineProvider_ ? engineProvider_(st.host) : (st.engine ? st.engine : DefaultEngine(st.host));
				if (nextEngine != st.engine)
				{
					const std::shared_ptr<P2LaneFeed> prevFeed = std::atomic_load(&st.p2Feed);
					if (prevFeed && st.engine != nullptr)
						st.engine->SetP2PublishSink(nullptr);
					std::atomic_store(&st.p2Feed, std::shared_ptr<P2LaneFeed>());
					if (st.engine != nullptr && st.fitWantedPushed)
					{
						st.engine->SetCameraFitWanted(false);
						st.fitWantedPushed = false;
					}
					st.engine = nextEngine;
				}
			}
			// Both directions: declaring the camera fit starts the engine (VectorDemand::Consumer::CameraFit), and WITHDRAWING the whole external
			// demand (feedNeeded and wantsCameraFit both false) must tell it so too. The push used to sit inside the "something is wanted" branch,
			// so the last demand going away left the engine running the fit for nobody.
			if (st.engine && st.wantsCameraFit != st.fitWantedPushed)
			{
				st.engine->SetCameraFitWanted(st.wantsCameraFit);
				st.fitWantedPushed = st.wantsCameraFit;
			}
			else if (!st.engine && st.fitWantedPushed)
				st.fitWantedPushed = false;
			FeedEngine(st, true);   // a field whose input slots (P1) were not published yet last time: publish before the seal of its frame
			b->lane.SetStormHold(Resync::ResyncExtension::StormHeld(st.host));
			uint32_t wait = 0;
			for (int guard = 0; guard < 64 && (wait = b->lane.DeterministicWaitUs(seq, 0)) > 0; ++guard)
				std::this_thread::sleep_for(std::chrono::microseconds(wait));   // N1: only a deterministic run or an explicit test wait
			std::vector<VpSkeleton::ProductFrameResult> sealResults;
			const std::shared_ptr<HostRecord> sealRec = records_.Find(st.host);
			const std::shared_ptr<const IExternalDemand::SealObserver> sealObs =
				sealRec ? std::atomic_load(&sealRec->sealObserver) : nullptr;
			{
				// Y1b: per-product ahead counters from the seal's frame results (by node id; P2 / P3 only; nothing is added to the lane).
				const std::vector<VpSkeleton::ProductFrameResult>& results = b->lane.OnRenderStart(seq, 0);
				for (const VpSkeleton::ProductFrameResult& r : results)
				{
					if (r.pending || r.late)
						continue;
					// HIGH-3c: clear any transient 1-frame acquire decline once the bound lane seals a valid product directly.
					if (r.final == VpSkeleton::SealOutcome::Sealed)
						b->memo->NoteServed(r.id);
					const bool ahead = r.final == VpSkeleton::SealOutcome::Sealed && !r.liveFilled;
					if (r.id == VpSkeleton::kP2VectorPair)
						++(ahead ? st.feed.p2Ahead : st.feed.p2Absent);
					else if (r.id == VpSkeleton::kP3AnalysisField)
						++(ahead ? st.feed.p3Ahead : st.feed.p3Absent);
				}
				if (sealObs)
					sealResults = results;   // X2: copied ONLY when an observer is registered (0 allocs when null / camera OFF)
			}
			b->memo->OnSeal(seq);   // B1: the previous frame's memo spots are released (lifetime = frame)
			if (sealObs)
				(*sealObs)(seq, sealResults);   // X2: lock order seal -> observer; zero SkeletonModule locks held
			{
				std::lock_guard<std::mutex> cacheLock(st.sceneMutex);
				st.sceneCacheValid = false;   // one frame's classification only
			}
			// The SCENE record of this frame, at its seal (W1-C7): once per frame, skipped when already written, and no work at all while the
			// frame-analysis store is off (no store registered for the renderer). Published here, not at the P4 slot, because only a sealed P4
			// slot is readable (ReadOf); the camera describes its pairs after the seal of their frame.
			if (FrameAnalysis::Store* sceneStore = VpFrameAnalysis::SourceFrameTap::StoreFor(st.host))
			{
				// The Host registers its store even with frame_analysis_store=false, then DISABLED: Enabled() first, so an off store costs nothing.
				if (sceneStore->Enabled())
				{
					FrameAnalysis::Scene already;
					// U7 v2: a provisional group of this module's own (written by an early reader before frame seq + 1 existed) is judged again.
					if (sceneStore->PeekScene(seq, already) && !(already.origin == FrameAnalysis::SceneOrigin::Vp && !already.confirmed))
						st.sceneAlready.fetch_add(1, std::memory_order_relaxed);
					else if (!sceneStore->HasRecord(seq) || !HasSourceFrame(st.host, seq) ||
							 (seq >= 2 && !HasP4OrSource(*b, seq - 1)) || !FillScene(st, seq, nullptr))
						st.sceneNotReady.fetch_add(1, std::memory_order_relaxed);   // no record to write into, source/previous frame dropped or not tapped yet, or no pair of P4 records: counted, not declined prematurely
				}
			}
			st.renderBeginSeq = seqIn;   // the render-only clock starts here (after the deterministic wait and the seal, which are not render work)
			st.renderBeginUs = nowUs_();
			Refresh(st);
		}

		void SkeletonModule::AfterRender(HostState& st, int64_t seqIn, bool retireSourceFrame, bool retireOnly, uint64_t releaseFenceValue, bool runPostSubmitGap, bool secondaryDraw)
		{
			const uint64_t afterUs = nowUs_();   // first: the render-only time ends before this module's own AfterRender work
			const std::shared_ptr<Bundle> b = std::atomic_load(&st.bundle);
			if (!b)
				return;
			const uint64_t seq = static_cast<uint64_t>(seqIn);
			if (!retireOnly && !secondaryDraw)
			{
				// S5: the span from the end of Begin to the entry of AfterRender is OBSERVED and shown (skeleton_regulator: observe only); the regulator is
				// fed only through NoteRenderOnlyMs. A frame without a Begin of its own, or with the period unmeasured, observes nothing (counted).
				if (st.renderBeginSeq == seqIn && st.periodMs > 0.0 && afterUs >= st.renderBeginUs)
				{
					const double renderMs = static_cast<double>(afterUs - st.renderBeginUs) / 1000.0;
					const double slackMs = st.periodMs - renderMs;
					const bool missed = renderMs > st.periodMs;
					// OBSERVED ONLY: Begin..AfterRender includes the render lock wait and the pacing sleeps, so it is not a render-only time and the
					// regulator is NOT fed with it (it would shed on waits). The regulator acts on NoteRenderOnlyMs (a span the host measured).
					++st.timing.frames;
					st.timing.missed += missed ? 1u : 0u;
					st.timing.lastSlackMs = slackMs;
					st.timing.lastRenderOnlyMs = renderMs;
					st.timing.lastPeriodMs = st.periodMs;
					st.timing.lastMissed = missed;
				}
				else
					++st.timing.skipped;
				st.renderBeginSeq = 0;
				FeedEngine(st, false);   // the pair the engine just estimated: its slots are sealed at the Begin of its frame
				if (st.dispatcher && b->wiring.dispatcher == st.dispatcher.get() && st.gpuMemoryNote.empty())
				{
					// GPU-legal (before the flush and the gap): destroy what a size / graph change queued, then (re)allocate the
					// product textures for the lane's current graph (a no-op while nothing changed). Never at Begin (no render
					// lock there). A refused product shows through the dispatcher's Fallbacks().
					st.dispatcher->FlushReleases();
					if (const std::shared_ptr<VpSkeleton::LaneState> ls = b->lane.State())
						if (ls->graph.valid)
						{
							const auto carried = b->lane.TakePendingGpuCarry();
							std::vector<std::pair<VpSkeleton::ProductId, uint64_t>> uncarried;
							st.dispatcher->Configure(ls->graph, b->registry, ls->plan, b->dims, b->configuredGen, st.oldBundleJobsJoined,
								carried.empty() ? nullptr : &carried, carried.empty() ? nullptr : &uncarried);
							if (!uncarried.empty())
								b->lane.InvalidateCarriedGpu(uncarried);
						}
				}
				else if (st.dispatcher && !st.gpuMemoryNote.empty())
				{
					const auto uncarried = b->lane.TakePendingGpuCarry();
					if (!uncarried.empty())
						b->lane.InvalidateCarriedGpu(uncarried);
					if (st.dispatcher->HoldsVideoMemory())
					{
						// The memory refusal took effect after the frame that already allocated: give it all back now (GPU-legal).
						st.dispatcher->Release();
					}
				}
			}
			if (retireSourceFrame)
			{
				b->lane.OnFrameRetired(seq, releaseFenceValue);
				if (st.activeRenderSeq == seq)
					st.activeRenderSeq = 0;
			}
			if (runPostSubmitGap && st.gpuMemoryNote.empty())
			{
				if (st.periodMs > 0.0)
				{
					b->lane.OnPostSubmitGap(nowUs_() + static_cast<uint64_t>(st.periodMs * 500.0));   // half the measured period
					++st.gapsRun;
				}
				else
					++st.gapsSkipped;   // the frame period is not measured yet: no gap is promised
			}
		}

		// =========================================================================
		// 13. Status Reporting, Commands, Query & Module Registration
		// =========================================================================
		// Render thread: rebuilds the cached text the other threads read (every frame at first and while
		// something changes, then every kRefreshEvery frames).
		void SkeletonModule::Refresh(HostState& st)
		{
			const std::shared_ptr<Bundle> b = std::atomic_load(&st.bundle);
			const bool hasBundle = b != nullptr;
			const uint8_t queueWired = CurrentQueue(st.host).wired;
			const uint64_t queueKey = (uint64_t(st.queueFed.laneLead) << 40) | (uint64_t(st.queueUsed.laneLead) << 32) | (uint64_t(st.queueFed.renderAhead) << 24) |
				(uint64_t(st.queueUsed.renderAhead) << 16) | (st.starveEvents & 0xFFFFu);
			// U7-accuracy Q5 / K#10: evaluate cut veto state as an enum before `due` (zero heap allocations when !due).
			const SceneVetoCode vetoCode = SceneVetoOffCode(st.host);
			const bool noGrid = st.sceneNoGrid.load(std::memory_order_relaxed) != 0;   // the no-grid decision engages at once too
			const uint64_t sceneRunMisses = st.sceneRunRebuilt.load(std::memory_order_relaxed) + st.sceneRunReduced.load(std::memory_order_relaxed);
			const uint64_t provisionalCutWithdrawn = st.sceneProvisionalCutWithdrawn.load(std::memory_order_relaxed);
			const bool liveDriven = st.entranceLiveDriven.load(std::memory_order_acquire);
			const VpSkeleton::OverloadStep overloadStep = st.overload.State().step;
			const bool overloadFillMoved = st.overload.FillLine() != st.shownOverloadFillLine;
			const VpWarmupReaper::RetireState warmupRetireState =
				VpWarmupReaper::RetireStatusForHost(st.host, st.warmupOwnerId);
			const uint64_t warmupRetireKey =
				(static_cast<uint64_t>(warmupRetireState.pending) << 32) ^ warmupRetireState.overdue;
			const bool due = st.frames <= kEarlyRefreshFrames || st.frames % kRefreshEvery == 1 || st.waiting != st.shownWaiting ||
				hasBundle != st.shownBundle || queueWired != st.shownQueueWired || queueKey != st.shownQueueKey || vetoCode != st.shownVetoOff ||
				noGrid != st.shownNoGrid || sceneRunMisses != st.shownSceneRunMisses ||
				provisionalCutWithdrawn != st.shownProvisionalCutWithdrawn || liveDriven != st.shownEntranceLiveDriven ||
				overloadStep != st.shownOverloadStep || overloadFillMoved || warmupRetireKey != st.shownWarmupRetireKey;
			if (!due)
				return;
			st.shownWarmupRetireKey = warmupRetireKey;
			st.shownVetoOff = vetoCode;
			const std::string vetoOff(SceneVetoOffText(vetoCode));
			st.shownNoGrid = noGrid;
			st.shownSceneRunMisses = sceneRunMisses;
			st.shownProvisionalCutWithdrawn = provisionalCutWithdrawn;
			st.shownEntranceLiveDriven = liveDriven;
			st.shownOverloadStep = overloadStep;
			st.shownOverloadFillLine = st.overload.FillLine();
			st.shownQueueKey = queueKey;
			st.shownQueueWired = queueWired;
			st.shownWaiting = st.waiting;
			st.shownBundle = hasBundle;

			std::vector<std::string> fb;
			std::vector<std::string> full;
			auto addDecision = [&fb](const FallbackCatalog::Decision& d) {
				if (d.engaged)
					fb.push_back(d.id + ": " + d.reason);
			};
			addDecision(FallbackCatalog::SkeletonLane(st.waiting));
			const VpSkeleton::OverloadState& ovState = st.overload.State();
			const std::string overloadLine = ovState.line != nullptr ? std::string(ovState.line) : std::string("overload: none");
			addDecision(FallbackCatalog::SkeletonOverload(ovState.step != VpSkeleton::OverloadStep::None, overloadLine));
			std::string problems;
			for (const std::string& p : st.settings.laneProblems)
				problems += (problems.empty() ? "" : "; ") + p;
			addDecision(FallbackCatalog::SkeletonKeys(problems));
			if (st.settings.FaceWanted() || !FaceMask::RetireNote().empty())   // brief C: face.mask registration / detector state; also while a retire is pending
			{
				const std::shared_ptr<FaceMask::Producer> fp = std::atomic_load(&st.face);
				addDecision(FaceMask::StatusDecision(st.settings.FaceWanted(), fp.get(), st.faceRegistered, false, st.faceRegistrationWhy));
			}
			const std::string warmupRetire = VpWarmupReaper::FormatRetireNote(warmupRetireState);
			if (!warmupRetire.empty())
				addDecision(VpWarmupReaper::MakeRetireFallbackDecision(warmupRetireState));
			addDecision(QueueDecision(queueWired));   // visible: the record histories sit at their floors until the queue is delivered
			{
				// The live queue feed (owner decision 2026-11-07): a feed above the ring-slot budget is capped, and a lane lead that fell below its
				// best is a visible queue starve (look-ahead products reduced, if the graph has any).
				std::string cap;
				if (st.queueFed.renderAhead > st.queueUsed.renderAhead)
					cap = "render-ahead depth capped at " + std::to_string(unsigned(st.queueUsed.renderAhead)) + " frame(s) (queue holds " +
						std::to_string(unsigned(st.queueFed.renderAhead)) + "; ring slot budget)";
				if (st.queueFed.laneLead > st.queueUsed.laneLead)
					cap += std::string(cap.empty() ? "" : "; ") + "lane lead capped at " + std::to_string(unsigned(st.queueUsed.laneLead)) +
						" frame(s) (queue holds " + std::to_string(unsigned(st.queueFed.laneLead)) + "; ring slot budget)";
				addDecision(FallbackCatalog::SkeletonLaneLeadCapped(cap));
				if (st.queueFed.wired & QueueShape::kLaneLead)
					addDecision(FallbackCatalog::SkeletonQueueStarve(st.queueUsed.laneLead, st.leadPeak, st.starveReduced, st.starveEvents));
				// S5: until the host delivers presentation facts the regulator's slack is derived from the render time.
				addDecision(FallbackCatalog::SkeletonRegulatorInput(hasBundle && !st.timing.measured, st.timing.noted, st.timing.lastNotedMs));
				addDecision(FallbackCatalog::SkeletonVramKnown((hasBundle && (st.settings.lane.mode == LaneSettings::Mode::On || (!st.laneRaise.empty() && st.raisedWantsGpu))) ? std::string(VpSkeleton::KnownUndeclaredVramUsers()) : std::string()));   // MV7 standing gap
				addDecision(FallbackCatalog::SkeletonEngineFeed(st.feedNeeded && st.engine == nullptr));   // SK-W stage D: P2m / P3 cannot be published
				{
					// Z3 (N#5): visible fallback whenever ahead P3 or P2 entries were overwritten or abandoned before publish.
					const std::shared_ptr<P2LaneFeed> p2f = std::atomic_load(&st.p2Feed);
					const P2LaneFeed::Counters p2c = p2f ? p2f->Read() : P2LaneFeed::Counters();
					std::string aheadWhy;
					if (st.feed.overwritten > 0)
						aheadWhy += (aheadWhy.empty() ? "" : "; ") + std::to_string(st.feed.overwritten) + " ahead P3 field(s) overwritten before publish";
					if (st.feed.abandoned > 0)
						aheadWhy += (aheadWhy.empty() ? "" : "; ") + std::to_string(st.feed.abandoned) + " ahead P3 field(s) abandoned";
					if (p2c.overwritten > 0)
						aheadWhy += (aheadWhy.empty() ? "" : "; ") + std::to_string(p2c.overwritten) + " ahead P2 pair(s) overwritten before publish";
					addDecision(FallbackCatalog::MotionFieldAhead(!aheadWhy.empty(), aheadWhy));
				}
				addDecision(FallbackCatalog::SkeletonSceneVeto(vetoOff));   // U7-accuracy Q5: the cut veto's reach, never silent
				addDecision(FallbackCatalog::SkeletonSceneNoGrid(st.sceneNoGrid.load(std::memory_order_relaxed)));   // U7 v2 no-grid fallback
				// MV7 guard: a module that holds video memory is active but declared none of it: visible, never silent.
				addDecision(FallbackCatalog::SkeletonVramUsers(VpSkeleton::UnpopulatedUserNames(VpSkeleton::VramUsers::Instance().Take().unpopulated)));
			}
			// The GPU products (70b G5): shadow and "no render device" have no dispatcher and say so.
			const SkeletonGpuDispatcher* gd = st.dispatcher.get();
			const bool shadow = st.settings.lane.mode == LaneSettings::Mode::Shadow;
			addDecision(FallbackCatalog::SkeletonGpuShadow(shadow));
			addDecision(FallbackCatalog::SkeletonGpuDevice(!shadow && gd == nullptr && (st.laneRaise.empty() || st.raisedWantsGpu)));   // 15c-c8 + W23-4p: CPU-only raise has no GPU products by design; GPU raise requires a render device
			if (st.sealLateHook)
				fb.push_back("skeleton_lane: switched on after the first frame; the lane binds the shared seal at the next source era");
			if (!st.cardNote.empty())
				fb.push_back("skeleton_lane: " + st.cardNote + "; the tier plan assumes none");
			// W21-1: a valid DV frame whose 12-bit plane could not be allocated used the 10-bit tap (the one reachable refusal; IsValid()
			// implies the 12-bit law, DvTunnelTapLaw.h). Never silent.
			const uint64_t dvRefused = VpFrameAnalysis::DvTapRefusals();
			if (dvRefused != 0)
				fb.push_back("skeleton_lane: analysis tap: 10-bit (DV 12-bit tap refused: " + std::to_string(dvRefused) +
					" frame(s), no memory for the 12-bit plane)");
			const uint64_t evicted = st.pendingEvicted.load(std::memory_order_relaxed);
			const uint64_t lost = st.dropsLost.load(std::memory_order_relaxed);
			if (evicted != 0)
				fb.push_back("skeleton_lane: " + std::to_string(evicted) + " source frame(s) arrived before the lane graph or in another size and were not analysed");
			const uint64_t inferred = st.dropsInferred.load(std::memory_order_relaxed);
			if (inferred != 0)
				fb.push_back("skeleton_lane: " + std::to_string(inferred) + " dropped frame(s) were taken as consecutive sequences before the surviving frame (backlog flush)");
			if (lost != 0)
				fb.push_back("skeleton_lane: " + std::to_string(lost) + " queue drop(s) could not be reported to the lane");
			const unsigned long long faults = Faults().load(std::memory_order_relaxed);
			if (faults != 0)
				fb.push_back("skeleton_fault: " + std::to_string(faults) + " skeleton callback exception(s) contained; analysis may be incomplete");

			std::string line;
			// 15c-c8: a raised lane says by whom on Ctrl+I ("analysis lane on (demand: LED drive) ..."), and the store raised with it too.
			const std::string mode = !st.laneRaise.empty() ? "on (demand: " + st.laneRaise + ")" :
				st.settings.lane.mode == LaneSettings::Mode::Shadow ? std::string("shadow") : std::string("on");
			std::string storeDemand;
			const bool storeRaised = VpFrameAnalysis::SourceFrameTap::StoreRaisedByDemand(st.host) &&
				VpFrameAnalysis::SourceFrameTap::StoreDemanded(st.host, &storeDemand);
			if (b)
			{
				const AnalysisLane& lane = b->lane;
				for (const FallbackCatalog::Decision& d : lane.Fallbacks())
					addDecision(d);
				for (const FallbackCatalog::Decision& d : b->memo->Decisions())
					addDecision(d);   // B1 G5: "skeleton acquire <product>" (cause, frame) while a product is not served
				// FP3-FBCOV: the frame-role producers (P15) are not kernels of the dispatcher; their lead reduction is shown here (no P15 node = no entry).
				for (const std::unique_ptr<VpSkeleton::ILaneProducer>* p : { &b->qualityP15, &b->qualityP15c })
					if (const QualityPattern::QualityPatternProducer* q = dynamic_cast<const QualityPattern::QualityPatternProducer*>(p->get()))
						for (const FallbackCatalog::Decision& d : q->Fallbacks())
							addDecision(d);
				addDecision(FocusMap::StatusDecision(b->focusStats.get(), b->focusRegistered, b->focusRegistrationWhy));   // L-FOCUS: registration + retention
				addDecision(FallbackCatalog::SkeletonGpuMemory(st.gpuMemoryNote));
				if (gd != nullptr && st.gpuMemoryNote.empty())
				{
					const bool gap = st.settings.gpuGap == GpuGapMode::AfterRender;
					addDecision(FallbackCatalog::SkeletonGpuLive(!liveDriven));   // W23-4p (G6): released once Entrance drives RunDeferredLive
					const AnalysisLane::DeferredReport defTotals = lane.DeferredTotals();
					if (defTotals.failed > 0 || defTotals.stale > 0)
						fb.push_back("skeleton_gpu_live: Entrance deferred live fill had " + std::to_string(defTotals.failed) +
							" failure(s) and " + std::to_string(defTotals.stale) + " stale drop(s)");
					addDecision(FallbackCatalog::SkeletonGpuGapAhead(gap));
					addDecision(FallbackCatalog::SkeletonGpuGapOff(!gap));
					addDecision(FallbackCatalog::SkeletonTapSource(Vpv::TapSource::Status(st.tapCounters, TapRingStats(st.host))));
					const bool chromaRingActive = st.settings.TapRingWanted() &&
						st.chromaAheadActive.load(std::memory_order_acquire);
					addDecision(FallbackCatalog::SkeletonGpuChroma(!chromaRingActive));   // SEAM-18: released when P13 chroma ahead is active
					addDecision(FallbackCatalog::SkeletonGpuLightPending(b->lightPendingAsNone.load(std::memory_order_relaxed)));   // A2: visible until G6
					addDecision(FallbackCatalog::SkeletonGpuFailed(gd->Stats().failures, gd->LastError()));
					// The governor's tier decision: a GPU product whose lane ring did not fit is made in the render only.
					std::string shed;
					if (const std::shared_ptr<VpSkeleton::LaneState> ls = lane.State())
					{
						const VpSkeleton::ProductId gpuIds[] = { VpSkeleton::kP10GrainSplit, VpSkeleton::kP11RegionBlockStats,
							VpSkeleton::kP12LightLevel };
						for (VpSkeleton::ProductId id : gpuIds)
						{
							const VpSkeleton::TierEntry* e = ls->plan.Find(id);
							if (e != nullptr && e->why == VpSkeleton::GrantWhy::OverBudget && b->registry.Has(id))
								shed += std::string(shed.empty() ? "" : ", ") + b->registry.Get(id).name + " (T" +
									std::to_string(static_cast<unsigned>(e->tier)) + ")";
						}
					}
					addDecision(FallbackCatalog::SkeletonGpuShed(shed));
					// The dispatcher's own list already carries every kernel's (storage Compact/Full, P11 without bands, P12
					// frame-level, display facts: defaults, smoothing reset) and the products it could not allocate.
					for (const FallbackCatalog::Decision& d : gd->Fallbacks())
						addDecision(d);
				}
				const std::shared_ptr<VpSkeleton::LaneState> laneState = lane.State();
				if (laneState)
					addDecision(SkeletonModule::HistoryCapDecision(laneState->graph, b->configuredPeriodMs));
				full = lane.StatusLines();
				if (!st.laneRaise.empty() && !full.empty() && full[0] == "Analysis lane: on")
					full[0] += " (demand: " + st.laneRaise + "; analysis_lane = " +
						(st.configuredLaneMode == LaneSettings::Mode::Shadow ? "shadow" : "off") + " in the configuration, unchanged)";
				for (const std::string& memoLine : b->memo->StatusLines())
					full.push_back(memoLine);   // B1: reused / filled at read / unavailable (cause) per product asked
				// MV7 ledger (Ctrl+Alt+D): the VRAM users outside the product catalog, as the governor granted them (one line each; products are
				// listed by the lane's own status). A user below level 0 also has its governor notice in "Analysis: ..." (plan.notice).
				VpSkeleton::ProductId regionProd = VpSkeleton::kSkeletonProductEnd;
				for (uint8_t pid = 0; pid < VpSkeleton::kSkeletonProductEnd; ++pid)
				{
					if (static_cast<VpSkeleton::ProductId>(pid) == VpSkeleton::kP11RegionBlockStats)
					{
						regionProd = static_cast<VpSkeleton::ProductId>(pid);
						break;
					}
				}
				if (const std::shared_ptr<const VpSkeleton::GovernorPlan> usersPlan = lane.CurrentGovernorPlan())   // GF-P2b MUST-4 (2): the current users plan
					for (const VpSkeleton::UserGrant& g : usersPlan->grants)
						if (g.id < VpSkeleton::kUserProductBase
							|| g.id == VpSkeleton::ProductVramUserId(VpSkeleton::kEdgeMap)
							|| (regionProd < VpSkeleton::kSkeletonProductEnd
								&& g.id == VpSkeleton::ProductVramUserId(regionProd)
								&& (!laneState || !laneState->graph.Has(regionProd))))
							full.push_back(std::string("VRAM ") + VpSkeleton::Token(g.tier) + " " + g.name + ": " + VpSkeleton::FormatMB(g.bytes) + " level " +
								std::to_string(g.level) + (g.shed ? " (off)" : g.reduced ? " (reduced)" : ""));
				if (gd != nullptr)
				{
					// The measured device cost of the GPU products (every pass of a frame; P10 is five passes), written by the dispatcher
					// as the lane job runs; read-only, no behaviour depends on it.
					for (const std::string& note : gd->StatusNotes())
						full.push_back(note);   // CE-1: "P16 GPU pass idle: no consumer" (nothing degraded, so not a fallback)
					const VpSkeleton::ProductId costIds[] = { VpSkeleton::kP10GrainSplit, VpSkeleton::kP11RegionBlockStats, VpSkeleton::kP12LightLevel };
					const char* costNames[] = { "P10 grain split", "P11 region block stats", "P12 light level" };
					for (size_t i = 0; i < 3; ++i)
					{
						const std::string costLine = FormatCostLine(costNames[i], gd->CostOf(costIds[i]));
						if (!costLine.empty())
							full.push_back(costLine);
					}
				}
				line = std::string("analysis lane ") + mode + " " + Dimensions(b->dims) + ", " + std::to_string(st.frames) +
					" frames, ahead " + std::to_string(lane.TotalAhead()) + " in-render " + std::to_string(lane.TotalInRender()) +
					" declined " + std::to_string(lane.TotalDeclined());
				if (!lane.Active())
					line += " (lane unavailable)";
				if (st.periodMs > 0.0)
				{
					char period[40] = {};
					std::snprintf(period, sizeof(period), ", period %.2f ms", st.periodMs);
					line += period;
				}
				if (st.queueFed.wired & QueueShape::kLaneLead)
					line += ", lane lead " + std::to_string(unsigned(st.queueUsed.laneLead)) +
						(st.queueFed.laneLead != st.queueUsed.laneLead ? " (fed " + std::to_string(unsigned(st.queueFed.laneLead)) + ", capped)" : std::string());
			}
			else
				line = std::string("analysis lane ") + mode + ": " + (st.waiting.empty() ? std::string("starting") : st.waiting);
			if (storeRaised)
			{
				// 15c-c8: the store runs only for the demand (frame_analysis_store off in the configuration, unchanged).
				line += "; frame-analysis store on (demand: " + storeDemand + ")";
				full.push_back("Frame-analysis store: on (demand: " + storeDemand + "; frame_analysis_store = off in the configuration, unchanged)");
			}
			if (st.settings.FaceWanted() || !FaceMask::RetireNote().empty())
			{
				const std::shared_ptr<FaceMask::Producer> fp = std::atomic_load(&st.face);
				full.push_back(FaceMask::StatusLine(st.settings.FaceWanted(), fp.get()));   // brief C: Ctrl+I / Config status (on, or a retire pending)
			}
			if (!warmupRetire.empty())
				full.push_back(warmupRetire);
			full.push_back(st.budgetFeed.StatusLine());   // S0: the spare slot budget, never silent (rule 5)
			full.push_back(overloadLine);   // W4-1 / G3: the ONE OverloadArbiter state (Ctrl+Alt+D / skeleton status)
			if (!st.overload.FillLine().empty())
				full.push_back("Skeleton overload fills: " + st.overload.FillLine());
			{
				// Ctrl+I / Ctrl+Alt+D: the queue the lane is built for and the regulator's input, in plain words.
				const QueueShape& fq = st.queueFed;
				const QueueShape& uq = st.queueUsed;
				auto term = [](bool wired, unsigned fed, unsigned used) {
					if (!wired)
						return std::string("not fed");
					return fed == used ? std::to_string(used) : std::to_string(used) + " (fed " + std::to_string(fed) + ")";
				};
				full.push_back("Skeleton queue: render-ahead " + term((fq.wired & QueueShape::kRenderAhead) != 0, fq.renderAhead, uq.renderAhead) +
					", lane lead " + term((fq.wired & QueueShape::kLaneLead) != 0, fq.laneLead, uq.laneLead) + ", look-ahead walk " +
					term((fq.wired & QueueShape::kLookAhead) != 0, fq.lookAheadWalk, uq.lookAheadWalk) + "; queued ahead of output " +
					std::to_string(unsigned(uq.renderAhead) + unsigned(uq.laneLead)) + " frame(s); " + std::to_string(st.starveEvents) + " lead fall(s)");
				// P13-DECL: the VRAM reserve declared for the source ring and the temporal-detail store, per budget tier (shown, none taken).
				for (const std::string& rl : VpSkeleton::ReserveStatusLines(b ? b->dims : VpSkeleton::Dims()))
					full.push_back(rl);
				char regLine[512] = {};   // the fixed text alone is 237 characters: 240 cut off the " (none: shedding off)" suffix
				std::snprintf(regLine, sizeof(regLine), "Skeleton regulator input: derived from render time (observe only: the Begin..AfterRender span includes waits), %llu frame(s) observed (%llu skipped), last slack %.2f ms, span %.2f ms, %llu over the period; %llu measured frame(s) fed to the regulator%s",
					static_cast<unsigned long long>(st.timing.frames), static_cast<unsigned long long>(st.timing.skipped), st.timing.lastSlackMs,
					st.timing.lastRenderOnlyMs, static_cast<unsigned long long>(st.timing.missed), static_cast<unsigned long long>(st.timing.fed),
					st.timing.measured ? "" : " (none: shedding off)");
				full.push_back(regLine);
				char gateLine[256] = {};   // B4 S2
				std::snprintf(gateLine, sizeof(gateLine), "Skeleton regulator gate: %s; %llu host-measured render-only frame(s) noted, last %.2f ms, mean %.2f ms",
					GetRegulatorGate() == RegulatorGate::Act ? "act (the regulator sheds)" : "observe (recorded, not fed: nothing is shed)",
					static_cast<unsigned long long>(st.timing.noted), st.timing.lastNotedMs,
					st.timing.noted > 0 ? st.timing.notedMsSum / static_cast<double>(st.timing.noted) : 0.0);
				full.push_back(gateLine);
				if (st.feedNeeded || st.externalConsumers != 0)
				{
					char feedLine[640] = {};
					std::snprintf(feedLine, sizeof(feedLine),
						"Skeleton engine feed: %llu field(s) published (last frame %llu), %llu without a field, %llu slipped, %llu retried for missing inputs, %llu given up, %llu claim failure(s), %llu era reset(s); external demand: %llu consumer(s), %llu duplicate id(s), camera fit %s",
						static_cast<unsigned long long>(st.feed.published), static_cast<unsigned long long>(st.feed.lastSeq),
						static_cast<unsigned long long>(st.feed.noField), static_cast<unsigned long long>(st.feed.slip),
						static_cast<unsigned long long>(st.feed.ancestorsMissing), static_cast<unsigned long long>(st.feed.abandoned),
						static_cast<unsigned long long>(st.feed.claimFailed), static_cast<unsigned long long>(st.feed.eraResets),
						static_cast<unsigned long long>(st.externalConsumers), static_cast<unsigned long long>(st.externalDuplicates),
						st.wantsCameraFit ? "wanted" : "not wanted");
					full.push_back(feedLine);
					{
						// Y1b: P2 sink + ahead counters (CPU-readable: P2FeedCountersOf / FeedCountersOf).
						const std::shared_ptr<P2LaneFeed> feed = std::atomic_load(&st.p2Feed);
						const P2LaneFeed::Counters pc = feed ? feed->Read() : P2LaneFeed::Counters();
						char aheadLine[576] = {};
						std::snprintf(aheadLine, sizeof(aheadLine),
							"Skeleton motion products ahead: P2 %llu sealed ahead, %llu absent; P3 %llu ahead, %llu absent; P2 sink %s: %llu published, %llu parked (%llu waiting), %llu stale, %llu overwritten, %llu dropped (generation), %llu without a lane, %llu busy; %llu field(s) pushed out of the pending ring",
							static_cast<unsigned long long>(st.feed.p2Ahead), static_cast<unsigned long long>(st.feed.p2Absent),
							static_cast<unsigned long long>(st.feed.p3Ahead), static_cast<unsigned long long>(st.feed.p3Absent),
							feed ? "installed" : "not installed", static_cast<unsigned long long>(pc.published),
							static_cast<unsigned long long>(pc.parked), static_cast<unsigned long long>(pc.pending),
							static_cast<unsigned long long>(pc.stale), static_cast<unsigned long long>(pc.overwritten),
							static_cast<unsigned long long>(pc.generationDropped), static_cast<unsigned long long>(pc.noLease),
							static_cast<unsigned long long>(pc.renderTryBusy),
							static_cast<unsigned long long>(st.feed.overwritten));
						full.push_back(aheadLine);
					}
					const std::string claimNote = ClaimFailedNote(st.feed.claimFailed, st.queueUsed.laneLead == 0);
					if (!claimNote.empty())
						full.push_back(claimNote);
				}
				{
					// U7 v2 (Ctrl+I / Ctrl+Alt+D): the scene product's sequence judge and the vector cut veto, in plain words.
					const std::string vetoState = vetoOff.empty() ? std::string("on") : "off (" + vetoOff + ")";
					char sceneLine[1024] = {};
					std::snprintf(sceneLine, sizeof(sceneLine),
						"Skeleton scene: %llu verdict(s) confirmed with the next frame, %llu provisional, %llu tracker restart(s), %llu group(s) confirmed later; %llu provisional cut(s) withdrawn on confirmation; %llu cut(s) delivered late (%llu more than one frame late); %llu no-grid fallback verdict(s) (v1 pair law); vector cut veto %s, %llu vector pair(s) refused at confirmed cuts, %llu asked before their frame's verdict (%llu of them into a cut confirmed later) (all renderers and all vector readers, P2 CPU form included; a gap read asks each frame of its span)",
						static_cast<unsigned long long>(st.sceneConfirmed.load(std::memory_order_relaxed)),
						static_cast<unsigned long long>(st.sceneProvisional.load(std::memory_order_relaxed)),
						static_cast<unsigned long long>(st.sceneReprimes.load(std::memory_order_relaxed)),
						static_cast<unsigned long long>(st.sceneRepublished.load(std::memory_order_relaxed)),
						static_cast<unsigned long long>(provisionalCutWithdrawn),
						static_cast<unsigned long long>(st.sceneLate.load(std::memory_order_relaxed)),
						static_cast<unsigned long long>(st.sceneLateGap.load(std::memory_order_relaxed)),
						static_cast<unsigned long long>(st.sceneNoGrid.load(std::memory_order_relaxed)),
						vetoState.c_str(),
						static_cast<unsigned long long>(MotionValidity::State::ConfirmedCutRefusalsAll().load(std::memory_order_relaxed)),
						static_cast<unsigned long long>(ScenePairsUnjudged().load(std::memory_order_relaxed)),
						static_cast<unsigned long long>(ScenePairsAcrossLateCut().load(std::memory_order_relaxed)));
					full.push_back(sceneLine);
				}
				for (const std::string& l : PassTimers::Inbox::Motion().Lines())
					full.push_back("Skeleton cost row " + l);
				if (PassTimers::Inbox::Motion().Posted() != 0 || PassTimers::Inbox::Motion().Dropped() != 0)
					full.push_back("Skeleton cost rows: " + std::to_string(PassTimers::Inbox::Motion().Posted()) + " posted, " +
						std::to_string(PassTimers::Inbox::Motion().Dropped()) + " dropped (the queue is bounded; with nobody draining it the oldest is dropped)");   // MV7: the producers' posted timings (also drained into the pass-timer readout by the host)
			}
			{
				const uint64_t rebuilt = st.sceneRunRebuilt.load(std::memory_order_acquire);
				const uint64_t reduced = st.sceneRunReduced.load(std::memory_order_acquire);
				if (rebuilt != 0 || reduced != 0)
				{
					const uint64_t count = rebuilt + reduced;
					const uint64_t totalUs = st.sceneRunRebuildUsTotal.load(std::memory_order_relaxed);
					const uint64_t maxUs = st.sceneRunRebuildUsMax.load(std::memory_order_relaxed);
					const uint64_t lastUs = st.sceneRunRebuildUsLast.load(std::memory_order_relaxed);
					const double meanMs = static_cast<double>(totalUs) / (1000.0 * static_cast<double>(count));
					char timing[128] = {};
					std::snprintf(timing, sizeof(timing), "; rebuild time mean %.2f ms, max %.2f ms, last %.2f ms",
						meanMs, static_cast<double>(maxUs) / 1000.0, static_cast<double>(lastUs) / 1000.0);
					full.push_back("Skeleton scene: U7 fade run missing for " + std::to_string(count) + " frame(s): " +
						std::to_string(rebuilt) + " rebuilt exactly from older P4 records, " + std::to_string(reduced) +
						" with REDUCED evidence (the older records had left the lane ring; a slow fade there is found later)" + timing);
				}
			}
			if (st.settings.LaneWanted() || st.tapCounters.Fallbacks() != 0)
			{
				const std::string ring = Vpv::TapSource::DescribeRing(TapRingStats(st.host));
				full.push_back("Skeleton " + Vpv::TapSource::Describe(st.tapCounters) + (ring.empty() ? std::string() : "; " + ring) +
					(st.settings.tapSource == TapSourceMode::Cpu ? " (lane_tap_source cpu)" : ""));
			}
			full.push_back("Skeleton: " + std::to_string(st.frames) + " frames, " + std::to_string(st.srcFrames.load(std::memory_order_relaxed)) +
				" source frames tapped, " + std::to_string(st.dropsApplied) + " drops applied, " + std::to_string(st.gapsRun) +
				" idle gaps run, " + std::to_string(st.gapsSkipped) + " skipped (frame period unknown), " + std::to_string(st.configures) +
				" graph configure(s)");
			for (const std::string& l : fb)
				full.push_back(l);
			std::string text;
			for (const std::string& l : full)
				text += (text.empty() ? "" : "\n") + l;

			std::lock_guard<std::mutex> lock(st.statusMutex);
			st.fallbackLines.swap(fb);
			st.oneLine.swap(line);
			st.fullText.swap(text);
		}

		void SkeletonModule::OnStatus(const RE::Context& ctx, RE::StatusKind kind, std::vector<std::string>& lines, const char* worker, const char*)
		{
			if (kind == RE::StatusKind::WorkerFault)
			{
				if (worker && std::strcmp(worker, kName) == 0)
					Faults().fetch_add(1, std::memory_order_relaxed);
				return;
			}
			if (kind == RE::StatusKind::WorkerOk)
				return;
			if (ctx.host != nullptr && Hub::ExtensionHub::Instance().OriginalPathway(ctx.host))
				return;
			const std::shared_ptr<HostRecord> rec = records_.Find(ctx.host);
			const std::shared_ptr<HostState> st = rec ? std::atomic_load(&rec->lane) : nullptr;
			const bool laneShown = st && (st->active.load(std::memory_order_acquire) || st->reporting.load(std::memory_order_acquire));
			if (!laneShown || !st->active.load(std::memory_order_acquire))
			{
				// L-CORE s3 (no silent fallbacks): without a lane the renderer's memo still shows its "skeleton acquire <product>" entries.
				if (kind == RE::StatusKind::Fallbacks)
					if (const std::shared_ptr<VpSkeleton::SkeletonMemo> m = MemoHostOf(ctx.host, false))
						for (const FallbackCatalog::Decision& d : m->Decisions())
							lines.push_back(d.id + ": " + d.reason);
			}
			// QKP B (rule 5): a window term nobody feeds is shown, never a silent zero (the memo's window, lane or not).
			if (kind == RE::StatusKind::Fallbacks)
				if (const std::shared_ptr<VpSkeleton::SkeletonMemo> mw = MemoHostOf(ctx.host, false))
				{
					const VpSkeleton::QueueWindow w = mw->Window();
					if (w.wired != 0 && w.wired != VpSkeleton::QueueWindowTerms::kAll)
						lines.push_back("skeleton_queue_window: not fed: " + VpSkeleton::NotFed(w.wired) + " (those terms read 0 until delivered)");
				}
			// Audit S4: queue drops past the per-event cap that the memo did not discard (lane or not), shown, never silent.
			if (kind == RE::StatusKind::Fallbacks)
				if (const std::shared_ptr<MemoHost> mhd = rec ? std::atomic_load(&rec->memo) : nullptr)
				{
					const uint64_t memoLost = mhd->dropsLost.load(std::memory_order_relaxed);
					if (memoLost != 0)
						lines.push_back("skeleton_memo: " + std::to_string(memoLost) + " dropped frame(s) past the per-event cap (" +
							std::to_string(kMaxDropsPerEvent) + ") were not discarded from the memo");
				}
			if (!st)
				return;
			const bool active = st->active.load(std::memory_order_acquire);
			if (!active && !st->reporting.load(std::memory_order_acquire))
				return;   // off: no lane line anywhere
			std::lock_guard<std::mutex> lock(st->statusMutex);
			if (kind == RE::StatusKind::Lines)
			{
				if (active && !st->oneLine.empty())
					lines.push_back(std::string(kLineKey) + "=" + st->oneLine);
			}
			else
			{
				for (const std::string& l : st->fallbackLines)
					lines.push_back(l);
			}
		}

		bool SkeletonModule::OnCommand(const RE::Context& ctx, const char* module, const char* command, std::string& reply)
		{
			if (!module || !command || std::strcmp(module, kName) != 0 || std::strcmp(command, "status") != 0)
				return false;
			const std::shared_ptr<HostState> st = LaneStateOf(ctx.host);
			if (!st || !st->active.load(std::memory_order_acquire))
			{
				reply = "skeleton: off (analysis_lane = off, or the Original pathway)";
				if (const std::shared_ptr<VpSkeleton::SkeletonMemo> m = MemoHostOf(ctx.host, false))
					for (const std::string& l : m->StatusLines())
						reply += "\n" + l;   // L-CORE: the memo works without the lane; its counters are shown
				return true;
			}
			std::lock_guard<std::mutex> lock(st->statusMutex);
			reply = st->fullText.empty() ? std::string("skeleton: starting") : st->fullText;
			return true;
		}

		void* SkeletonModule::Query(const char* iid)
		{
			if (iid && std::strcmp(iid, kExternalDemandQueryId) == 0)
				return static_cast<IExternalDemand*>(this);
			return nullptr;
		}

		std::string ClaimFailedNote(uint64_t claimFailed, bool backward)
		{
			if (claimFailed == 0)
				return std::string();
			const std::string n = std::to_string(claimFailed);
			return backward
				? "Skeleton engine feed: " + n + " pair(s) arrived after the seal of their frame (backward / low-latency mode: no look-ahead lead, so the field is complete only after its frame was sealed); no field is published for those frames and their readers use their own form (expected in this mode)"
				: "Skeleton engine feed: " + n + " field(s) not published because their frame had already left the ring or was published before the field arrived; their readers use their own form";
		}

		void RegisterSkeletonModule()
		{
			static bool registered = false;
			if (registered)
				return;
			registered = true;
			Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Hub::ISkeletonModule>(new SkeletonModule()));
		}
	}
}
