// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// 70b G1: the skeleton's render-thread GPU dispatcher (VpSkeleton::IGpuDispatcher) for the VP-owned GPU products
// P10 / P11 / P12. It owns: its own pl_dispatch on the renderer's pl_gpu (captured at GpuCreated), one
// ProductTextures per GPU node (ring + live, allocated at Configure only, never per frame, layout = declaration), the
// tap ring (R16 tap + extended plane per in-flight frame, uploaded in row bands), the product kernels
// (LaneGpuProducts.h) and the deferred releases (old textures of a size change are destroyed at the next GPU-legal
// phase, FlushReleases). No readback: every consumer is a GPU reader. Render thread only.
//
// Lane form (Dispatch, one chunk per call): P10 = [tap band 0..n-1] [extend] [kernel steps 0..5] (StepsFor); P11 / P12 =
// their one kernel step (the frame's tap and extend are made inline first when P11 needs them and P10 did not make
// them). Live form (DispatchLive): the same steps in the same order, at once. Off / Original: never constructed.

#include <VP-V/core/AheadCeiling.h>
#include <VP-V/core/AnalysisLane.h>
#include <VP-V/modules/control/skeleton/gpu/GpuProductCost.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuProducts.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace Vpv
{
	namespace Skeleton
	{
		class SkeletonGpuDispatcher : public VpSkeleton::IGpuDispatcher
		{
		public:
			static constexpr size_t kTapRing = 3;         // minimum: live + up to two lane frames in flight
			static constexpr size_t kLiveTapMargin = 1;   // 1 live slot alongside maxGpuRing (ProductGraph.cpp:397)
			// Derived from ProductGraph.cpp:397 (ring = history + 1 + R + L + q) + kLiveTapMargin:
			//   kLiveTapMargin (1) + P12 history (1) + current (1) + render-ahead (2) + kAheadCeiling (6) + lane q (1) = 12.
			// Covers normal 5-frame cinema playback (L=4 -> 8..9 slots) through VpSkeleton::kAheadCeiling (6) without clamping.
			static constexpr size_t kMaxTapRing =
				kLiveTapMargin + 1u + 1u + 2u + static_cast<size_t>(VpSkeleton::kAheadCeiling) + 1u;

			struct TapSlotRequirement
			{
				size_t raw = kTapRing;      // unclamped tap-slot count (>= kTapRing)
				size_t slots = kTapRing;    // bounded allocation count (<= kMaxTapRing)
				bool exceedsMax = false;    // true when raw > kMaxTapRing or addition overflows (no silent clamp)
			};

			// Single source of truth shared by SkeletonGpuDispatcher::Configure and SkeletonModulePhases VRAM pre-checks.
			static inline TapSlotRequirement ComputeRequiredTapSlots(bool gapAhead, size_t maxGpuRing) noexcept
			{
				if (!gapAhead)
					return { kTapRing, kTapRing, false };
				constexpr size_t kMaxSafeGpuRing = (std::numeric_limits<size_t>::max)() - kLiveTapMargin;
				const bool addOverflow = (maxGpuRing > kMaxSafeGpuRing);
				const size_t candidate = addOverflow ? (std::numeric_limits<size_t>::max)() : (kLiveTapMargin + maxGpuRing);
				const size_t raw = (std::max<size_t>)(kTapRing, candidate);
				const bool exceedsMax = addOverflow || (raw > kMaxTapRing);
				return { raw, exceedsMax ? kMaxTapRing : raw, exceedsMax };
			}

			struct Counters
			{
				uint64_t laneChunks = 0;
				uint64_t liveFills = 0;
				uint64_t failures = 0;
				uint64_t tapBands = 0;
				uint64_t extends = 0;
				uint64_t p13TapHits = 0;         // G1: tap built directly on GPU from P13 (zero CPU UploadTapRows)
				uint64_t cpuTapFallbacks = 0;    // G1: tap fell back to CPU UploadTapRows (P13 unavailable / mismatch)
				uint64_t allocations = 0;        // product texture sets allocated
				uint64_t releasesQueued = 0;     // texture sets handed to the deferred release
				uint64_t releasesDone = 0;       // texture sets destroyed by FlushReleases / Release
				uint64_t warmupRuns = 0;         // one-shot Frame-1 shader warm-up passes executed (at most once per config)
				uint64_t warmupFailures = 0;     // visible count of shader warm-up failures
			};

			// G1: P13 GPU source view resolved for a frame on the render thread (zero CPU UploadTapRows when present).
			struct P13TapSource
			{
				pl_tex tex = nullptr;
				uint32_t msbShift = 0;
				bool dvRaw = false;
				bool dvBigEndian = false;
				uint32_t dvBitShift = 0;
				uint32_t sourceBits = 10;
			};
			using P13LookupFn = std::function<bool(uint64_t seq, P13TapSource* out)>;

			// `gpu` is the renderer's (not owned). `hostReadable`: product and tap textures readable (tests only).
			explicit SkeletonGpuDispatcher(pl_gpu gpu, bool hostReadable = false);
			~SkeletonGpuDispatcher() override;
			SkeletonGpuDispatcher(const SkeletonGpuDispatcher&) = delete;
			SkeletonGpuDispatcher& operator=(const SkeletonGpuDispatcher&) = delete;

			bool Valid() const { return m_gpu != nullptr && m_dispatch != nullptr; }
			pl_gpu Gpu() const { return m_gpu; }
			pl_dispatch Dispatcher() const { return m_dispatch; }

			// Setup: the lane whose ReadOf / SourceOf the live form reads (not owned), and the product kernels.
			void SetLane(const VpSkeleton::AnalysisLane* lane) { m_lane = lane; }
			// Step-B forensic demand: bind the owner host pointer so Configure() can query SummaryRegistry::ForensicWanted.
			void BindHost(const void* host) { m_host = host; }
			// G1: optional P13 GPU lookup wired by SkeletonModule so tap planes build directly on GPU without CPU UploadTapRows.
			void SetP13Lookup(P13LookupFn f) { m_p13Lookup = std::move(f); }
			// H-02: optional epoch provider (SkeletonMemo::Epoch) so GPU kernels tag cross-published outputs with the live epoch.
			void SetEpochSource(std::function<uint64_t()> f) { m_epochOf = std::move(f); }
			// Tests without a lane: where the live form finds the source view of a frame.
			void SetLiveSourceForTesting(std::function<bool(uint64_t, VpSkeleton::SourceFrameView*)> f) { m_liveSource = std::move(f); }
			void AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel> kernel);
			VpLaneProducts::IProductKernel* KernelOf(VpSkeleton::ProductId id) const;

			// Render thread, GPU-legal phase, after the lane's Configure: (re)allocate the textures of every GPU node of
			// `graph` that has a kernel, at `dims`. Unchanged graph and size: nothing happens. With `oldJobsJoined`,
			// old textures and graveyard are destroyed before allocating replacements so peak VRAM stays <= max(old, new)
			// (except during a same-dims carry-blit of a single resized ring, where that product's old texture is retained
			// solely for the 1:1 blit and released immediately before allocating the next product); otherwise old textures
			// move to the deferred release. False when a product could not be allocated or a carried slot could not be blitted.
			bool Configure(const VpSkeleton::Graph& graph, const VpSkeleton::Registry& reg, const VpSkeleton::TierPlan& plan,
				VpSkeleton::Dims dims, uint32_t settingsGen = 0, bool oldJobsJoined = false,
				const std::vector<std::pair<VpSkeleton::ProductId, uint64_t>>* carriedSlots = nullptr,
				std::vector<std::pair<VpSkeleton::ProductId, uint64_t>>* uncarriedOut = nullptr);
			// CE-1: the fused P16 pass has a consumer = the graph has a node that reads kCodingEvidence AND the tier plan grants it
			// a GPU compute entry. Configure() hands it to the P11 kernel on every call (also when nothing else changed).
			static bool GpuCodingEvidenceDemand(const VpSkeleton::Graph& graph, const VpSkeleton::TierPlan& plan);
			// FP3: the P16 pass has the demand above AND the graph holds a P15 (quality_pattern) or P15c node, so the P11 kernel also reads the
			// P16 grids back as the per-frame CPU summary. False for every graph without such a node: nothing is read back, nothing allocated.
			static bool GpuQualityPatternSummaryDemand(const VpSkeleton::Graph& graph, const VpSkeleton::TierPlan& plan);
			// Plain status lines of the kernels (not fallbacks), e.g. "P16 GPU pass idle: no consumer".
			std::vector<std::string> StatusNotes() const;
			// Render thread, GPU-legal phase: destroy the texture sets queued by a size or graph change.
			void FlushReleases();
			// Everything now (GpuReleased / teardown).
			void Release();

			// HIGH-2: static lane-dispatcher product predicate matching VpLaneProducts::StepsFor
			// (LaneGpuJobs.h). Non-dispatcher owner-fill GPU products (e.g. kFocusMap, kEdgeMap,
			// kCodingEvidence) skip AnalysisLane::LiveFillOf cleanly, whereas a missing AddKernel()
			// registration for P10/P11/P12 routes to DispatchLive and fails visibly (Rule 4).
			static constexpr bool IsDispatcherProduct(VpSkeleton::ProductId id) noexcept
			{
				return id == VpSkeleton::kP10GrainSplit
					|| id == VpSkeleton::kP11RegionBlockStats
					|| id == VpSkeleton::kP12LightLevel;
			}

			// IGpuDispatcher (render thread).
			bool SupportsProduct(VpSkeleton::ProductId id) const override { return IsDispatcherProduct(id); }
			bool Dispatch(const VpSkeleton::LaneJobContext& job, uint32_t chunk, uint32_t chunkCount) override;
			bool DispatchLive(const VpSkeleton::Node& node, uint64_t seq, int liveIndex, const VpSkeleton::Header& hdr,
				uint32_t missingInputs) override;
			bool SupportsBlitRingToLive() const override { return true; }
			bool BlitRingToLive(VpSkeleton::ProductId id, int ringSlot, int liveIndex) override;
			void OnJobCancelled(VpSkeleton::ProductId id, uint64_t seq) override;

			// Diagnostics and tests.
			const VpLaneProducts::GpuProductTextures* TexturesOf(VpSkeleton::ProductId id) const;
			// W23-SK-B1: shared ownership pin for AcquireResult::gpu.keepAlive so Configure() cannot destroy
			// backing pl_tex handles while a reader holds the handle.
			std::shared_ptr<const VpLaneProducts::GpuProductTextures> SharedTexturesOf(VpSkeleton::ProductId id) const;
			pl_tex TapOf(uint64_t seq, bool extended) const;
			uint64_t AllocatedBytes() const;
			uint64_t GraveyardBytes() const;
			uint64_t PeakAllocatedBytes() const { return m_peakBytes; }
			void ResetPeakBytesForTesting() { m_peakBytes = AllocatedBytes() + GraveyardBytes(); }
			// The product has textures (false while refused or not yet configured: the lane job declines, the readers fall back).
			bool Available(VpSkeleton::ProductId id) const;
			// Any product or tap texture is allocated now (the video-memory query then already counts it).
			bool HoldsVideoMemory() const;
			// The renderer's device died without GpuReleased: forget every device object WITHOUT calling libplacebo.
			void Abandon();
			// Video memory the dispatcher holds OUTSIDE the product textures (the governor does not see it): the tap ring
			// (tap + extended plane, R16, per in-flight frame) and the kernels' working textures. Analytic (no allocation).
			// W23-REG-M1: optional targetTapSlots lets callers pre-budget the upcoming tap ring size before Configure().
			uint64_t PrivateBytes(VpSkeleton::Dims dims, bool laneForm, size_t targetTapSlots = 0) const;
			// W23-SK-H1: private video memory CURRENTLY allocated at `dims` (0 when lazy/unallocated or dims changed).
			uint64_t ActualPrivateBytes(VpSkeleton::Dims dims) const;
			// G5 + FIX-S0-COST (S0, registered fix lead8/FIX-S0-COST.md): the measured device time of a product per FRAME in ms
			// (pl_timer; the mean over the timed frames of the SUM of all passes), 0 = not measured yet. The lane job's predictedMs and
			// the gap planner read it (a conservative derived default is used until then). It used to be the LAST single pass, which
			// under-reported the five-pass P10 by about 5x.
			double MeasuredMs(VpSkeleton::ProductId id) const;
			// The last single timed pass of the product in ms (diagnostics and the cost bench only; not a planning input).
			double LastPassMs(VpSkeleton::ProductId id) const;
			// Cost of ALL timed passes of a product's frames (mean ms per frame, worst pass, worst frame); zero struct when unknown.
			GpuProductCost CostOf(VpSkeleton::ProductId id) const;
			const Counters& Stats() const { return m_counters; }
			size_t PendingReleases() const { return m_graveyard.size(); }
			const std::string& LastError() const { return m_error; }
			const std::string& WarmUpError() const { return m_warmupError; }
			std::vector<FallbackCatalog::Decision> Fallbacks() const;

		private:
			struct Tap
			{
				pl_tex tap = nullptr;
				pl_tex extended = nullptr;
				uint64_t seq = 0;
				bool used = false;
				bool pinned = false;       // W23-SK-H2: true while chunked P10 job is mid-flight (never evict)
				uint32_t bands = 0;        // bands uploaded (rows [0, bands * rowsPerBand))
				const uint16_t* tapLuma = nullptr;
				uint8_t tapShift = 0;
				bool p13Built = false;     // G1: tap was built directly on GPU from P13 for this seq
				pl_tex p13Tex = nullptr;
				uint32_t p13Shift = 0;
				int sourceBits = 0;        // G8 / H-01: canonical source bit depth (8 / 10 / 12; 0 = unknown)
				bool extendedDone = false;
				RegionEvidence::Rect picture;
			};
			struct TexPool
			{
				VpLaneProducts::GpuTexBackend backend;
				std::mutex mutex;
				std::vector<std::unique_ptr<VpLaneProducts::GpuProductTextures>> retired;
				bool abandoned = false;
				TexPool(pl_gpu g, bool readable) : backend(g, readable) {}
			};
			struct ProductState
			{
				std::shared_ptr<VpLaneProducts::GpuProductTextures> tex;
				uint32_t history = 0;
				std::string refusal;
				pl_timer timer = nullptr;
				uint64_t lastNs = 0;
				GpuProductCost cost;       // every pass of every frame (lastNs is the last single pass only)
			};

			std::shared_ptr<VpLaneProducts::GpuProductTextures> MakeProductTextures();
			void DrainRetiredTextures();
			void WatchAttributionIfEnabled();
			Tap* TapFor(uint64_t seq, bool create);   // null: m_tapError says why (not there, no format, the GPU refused)
			bool TryBuildTapFromP13(Tap& t, uint64_t seq, pl_timer timer);
			bool EnsureTap(Tap& t, const VpSkeleton::SourceFrameView* view, const RegionEvidence::Rect& picture,
				const char* missingSourceWhy, pl_timer timer = nullptr);
			bool BuildContext(VpLaneProducts::KernelContext& c, const VpSkeleton::Node& node, uint64_t seq, bool live,
				const VpSkeleton::LaneJobContext* job, uint32_t missing);
			bool Fail(const std::string& why);
			void PollTimer(ProductState& ps);
			void NotePeakBytes();
			uint64_t ComputeWarmUpKey(VpSkeleton::Dims dims) const;
			bool WarmUpConfiguredShaders(VpSkeleton::Dims dims, uint64_t warmKey);

			// The product store's small textures for the kernels (stand-ins, the light level LUT): created and destroyed here.
			class StaticStore : public VpLaneProducts::IStaticTextures
			{
			public:
				explicit StaticStore(const pl_gpu* gpu) : m_gpu(gpu) {}
				~StaticStore() { Clear(); }
				pl_tex Rgba32f(const void* owner, int slot, int w, int h, const float* rgba, bool replace) override;
				void Forget(const void* owner) override;
				std::string LastError() const override { return m_error; }
				void Clear();       // destroys everything (the device is alive)
				void Abandon();     // the device is gone: forget without calling it
			private:
				const pl_gpu* m_gpu;
				std::map<std::pair<const void*, int>, pl_tex> m_tex;
				std::string m_error;
			};

			pl_gpu m_gpu = nullptr;
			pl_dispatch m_dispatch = nullptr;
			bool m_attributionWatched = false;
			StaticStore m_statics{ &m_gpu };
			std::string m_tapError;
			std::shared_ptr<TexPool> m_texPool;
			const void* m_host = nullptr;
			const VpSkeleton::AnalysisLane* m_lane = nullptr;
			P13LookupFn m_p13Lookup;
			std::function<uint64_t()> m_epochOf;
			std::function<bool(uint64_t, VpSkeleton::SourceFrameView*)> m_liveSource;
			std::vector<std::unique_ptr<VpLaneProducts::IProductKernel>> m_kernels;
			std::map<VpSkeleton::ProductId, ProductState> m_products;
			std::vector<std::shared_ptr<VpLaneProducts::GpuProductTextures>> m_graveyard;
			std::vector<Tap> m_taps;
			VpSkeleton::Dims m_dims;
			uint64_t m_graphKey = 0;
			uint32_t m_settingsGen = 0;
			pl_gpu m_warmedGpu = nullptr;
			uint64_t m_warmedKey = 0;
			std::string m_warmupError;
			std::string m_tapRingClampNote;
			std::vector<uint16_t> m_scratch;
			std::string m_error;
			uint64_t m_peakBytes = 0;
			Counters m_counters;
		};
	}
}
