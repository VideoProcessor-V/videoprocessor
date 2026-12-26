// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// repair.grain_split: the OWNER FILL of kP10gGrainLevel ("grain.level", P10g, refs/120 T3; coreplan-C10-15b-PC-grain.md:19), GPU,
// per-frame memo, get-or-compute-and-publish (SkeletonAcquire.h G3). Header-only, C++14.
//
// What it publishes: one RGBA32F texel per 16-px block of the source luma (the declared size rule, AppendGrainLevelProduct):
//   x = N_b    the block grain level (noise variance, codes^2 of D; the P10 split's blocks.x),
//   y = g      the temporal coherence gate (0: no temporal evidence),
//   z = f'^2 N the retained grain share (block mean of the Wiener share squared, f' = f + g (1 - f) = f while g = 0, times N_b),
//   w = rho1   the lag-1 temporal correlation (-1 = not measured).
// Until the temporal passes are costed (GrainLevel.h: no GPU kernel without a measured 4K cost; lead14\design-grain-chain-cost.md
// rows are ESTIMATES for every temporal step) this fill runs the SINGLE-FRAME law, which equals the unit-4 law exactly
// (GrainLevel.h: "Fallback is the unit-4 law bit for bit"; blocks.N is already N_unit4). It says so visibly on the Fallbacks route
// (StatusKind::Fallbacks -> GetFallbacksStatus: Ctrl+I, Config status, Ctrl+Alt+D; never log-only): "grain_level_temporal" once a
// reader has had a fill, "grain_level_declined" while the most recent fill declined (with the last reason and the cumulative
// count; released when a fill publishes again), and
// "grain_level_unregistered" / "grain_split_owner_unregistered" while a size has been seen but a registration is missing.
//
// T5 GATES (lead A20-CB, review-cb-p10g-r1 SHOULD-3; open until the T5 run closes them, no 102b row of their own):
//   1. NOT COMPILED: this file and tests/GrainLevelFillTests.cpp were written CODE ONLY; the T5 build is their first compile.
//   2. GPU PARITY: the fill's texels vs GrainSplit's CPU blocks.N and the CPU f^2 block mean (GPU tier, VP_TEST_GPU=hardware).
//   3. 4K COST: the single-frame pass's measured 4K time on the laptop (and the 3090 when available).
//   4. refRenderMs: Products.h AppendGrainLevelProduct's 0.05 ms is a PLACEHOLDER; replace it with gate 3's measured cost.
//
// Inputs (the producer chain, never a private source): the frame's luma facts from P13 (SourcePlanes::FactsOf: size, bit
// encoding) and the P10 grain split of the FULL luma at scale 1.0 through the memo's variant Acquire (GrainSplitVariantOwner.h),
// read ONLY through the unit's one read accessor (ViewGlsl / BindView). Device, dispatch and the output texture come ONLY from
// OwnerFillRequest::gpu (L-CORE R2): nothing here holds a device or a texture across frames.
//
// Reserve: DERIVED (rule 6): the declared size rule at the LARGEST source luma size the Entrance image shows on a live host
// (as EdgeMapFill.h); the module re-registers the fill when that size changes. The nested P10 variant has its own reserve
// (VariantOwner::ReserveFor).
//
// Declines (visible, OwnerDeclined with the cause): no GPU context, no source facts, an RGB source (no luma plane), the P10
// variant refused or not fitting, the texture refused / over the reserve, shader or dispatch failed.
//
// E3a / RE-G3: this module registers ONLY its own kP10gGrainLevel fill. The kP10GrainSplit / kP10cGrainSplitChroma variant owner
// is GrainSplit::Gpu::GrainSplitOwnerModule's alone (one owner: a second registration would carry the same VariantKey content
// rules twice). A reader of this module's nested P10 Acquire without that module registered gets the memo's visible NoOwnerFill.
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/core/hub/HostSlots.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>
#include <VP-V/modules/repair/grain_split/GrainLevelTemporalGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/modules/repair/grain_split/GrainTierPolicy.h>
#include <VP-V/modules/repair/grain_split/P10gFacts.h>

#include <libplacebo/colorspace.h>
#include <libplacebo/dispatch.h>

#include <algorithm>
#include <thread>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace GrainSplit
{
	namespace LevelGpu
	{
		namespace RE = RendererExtension;
		// The hub and the skeleton's external demand live in Vpv (ExtensionHub.h, SkeletonFacts.h); this namespace is outside it.
		namespace Hub = Vpv::Hub;
		namespace Skeleton = Vpv::Skeleton;
		constexpr const char* kOwnerUnit = Gpu::kOwnerUnit;                // the catalog's kP10gGrainLevel owner (ProductCatalog.h)
		constexpr const char* kFallbackId = "grain_level_temporal";        // the Fallbacks id (refs/120 fallback visibility)
		constexpr int kGroupEdge = 16;                                       // workgroup edge: one workgroup per block

		// P3-OPPORTUNITY-1a / A2: delegate to the ONE shared luma split-scale law (>= 1.0 at <= 1080p, 2.0 at 4K, 4.0 at 8K).
		inline double ScaleForHeight(int h)
		{
			return Gpu::LumaSplitScaleForHeight(h);
		}

		// Reserve per fill, DERIVED from the source (rule 6): kP10gGrainLevel's DECLARED size rule at the source luma size. 0 = no size.
		inline uint64_t ReserveBytes(VpSkeleton::Dims luma)
		{
			if (luma.width == 0 || luma.height == 0)
				return 0;
			std::vector<VpSkeleton::ProductDecl> decls;
			VpSkeleton::AppendGrainLevelProduct(decls);
			return decls.size() > size_t(VpSkeleton::kP10gGrainLevel) && decls[VpSkeleton::kP10gGrainLevel].id == VpSkeleton::kP10gGrainLevel
				? VpSkeleton::BytesOf(decls[VpSkeleton::kP10gGrainLevel].size, luma) : uint64_t(0);
		}

		// Ahead-planner reserve for the nested P10 variant owner (S2-M4), DERIVED from VariantOwner::ReserveFor at scale 1.0
		// (ContextShapesOf, default 10-bit variant key: the exact formula VariantOwner::MakeOwnerFill uses). 0 = no valid size.
		inline uint64_t SplitReserveBytes(VpSkeleton::Dims luma)
		{
			constexpr uint32_t kMaxDim = static_cast<uint32_t>(INT_MAX);   // domain bound of VariantOwner::MakeOwnerFill(int, int)
			if (luma.width == 0 || luma.height == 0 || luma.width > kMaxDim || luma.height > kMaxDim)
				return 0;
			return Gpu::VariantOwner::ReserveFor(
				Gpu::VariantFor(static_cast<int>(luma.width), static_cast<int>(luma.height), 1.0, 10));
		}

		// The signal's colour depth from the frame's bit encoding (the P10 variant key's code-unit axis): color_depth in [1, 16],
		// else sample_depth in [1, 16] on integer/UNORM formats, else 10 (the house default of VariantFor; GLV-06).
		inline int ColorDepthOf(const pl_bit_encoding& bits)
		{
			if (bits.color_depth >= 1 && bits.color_depth <= 16)
				return bits.color_depth;
			if (bits.sample_depth >= 1 && bits.sample_depth <= 16)
				return bits.sample_depth;
			return 10;
		}

		// Format-aware colour depth (GLV-06): floating-point planes without an explicit color_depth in [1, 16] resolve to the
		// 10-bit house analysis code domain instead of treating FP16/FP32 container sample_depth (16/32) as integer code depth.
		inline int ColorDepthOf(const pl_bit_encoding& bits, pl_fmt fmt)
		{
			if (fmt != nullptr && fmt->type == PL_FMT_FLOAT)
			{
				if (bits.color_depth >= 1 && bits.color_depth <= 16)
					return bits.color_depth;
				return 10;
			}
			return ColorDepthOf(bits);
		}

		// Q6 depth-scaled LaneSlot P10 tap-law compatibility predicate (P3-OPPORTUNITY-1b + GLV-06 kP016 16-bit UNORM support).
		inline bool MatchesQ6TapLaw(int depth, int compDepth, int sampleDepth, int bitShift, double cu)
		{
			const double q6Cu = 64.0 / 65535.0;
			return (depth == 16 && compDepth == 16 && sampleDepth == 16 && bitShift == 0 && std::fabs(cu * DepthScale(16) - q6Cu) <= 1e-12) ||
				(depth == 12 && compDepth == 16 && sampleDepth == 16 && bitShift == 4 && std::fabs(cu * DepthScale(12) - q6Cu) <= 1e-12) ||
				(depth == 8 && compDepth == 16 && sampleDepth == 16 && bitShift == 8 && std::fabs(cu * DepthScale(8) - q6Cu) <= 1e-12) ||
				(depth == 8 && compDepth == 8 && sampleDepth == 8 && bitShift == 0);
		}

		using GrainLevelFacts = P10gFacts;
		inline const void* GrainLevelFactsTag() { return P10gFactsTag(); }

		// What the module shows (status / Fallbacks): fills that published, fills that declined, the last decline, whether the
		// most recent fill declined (lastDeclined: set by Decline, cleared by NoteFill; the declined line is shown only while set,
		// so a transient decline releases once a fill publishes again; review-cb-p10g-r2 SHOULD-1), and whether temporal 8+4 is
		// currently active (temporalActive: releases grain_level_temporal when live temporal runs).
		struct Counters
		{
			std::atomic<uint64_t> fills{ 0 };
			std::atomic<uint64_t> temporalFills{ 0 };
			std::atomic<uint64_t> declines{ 0 };
			std::atomic<bool> lastDeclined{ false };
			std::atomic<bool> temporalActive{ false };
			mutable std::mutex mutex;
			std::string lastDecline;
			std::string LastDecline() const { std::lock_guard<std::mutex> g(mutex); return lastDecline; }
		};

		// GLV-08: Bounded per-host Counters table (kMaxHosts = 16) so per-host FallbackLines(host) / OnStatus(ctx, Fallbacks)
		// never leak another host's fills or active declines onto an idle or independent host.
		class HostCountersRegistry
		{
		public:
			static constexpr size_t kMaxHosts = 16;

			std::shared_ptr<Counters> GetOrCreate(const void* host)
			{
				if (host == nullptr)
					return nullptr;
				std::lock_guard<std::mutex> g(mutex_);
				for (const Entry& e : entries_)
					if (e.host == host)
						return e.counters;
				if (entries_.size() >= kMaxHosts)
					return nullptr;
				std::shared_ptr<Counters> c = std::make_shared<Counters>();
				entries_.push_back({ host, c });
				return c;
			}

			std::shared_ptr<Counters> Find(const void* host) const
			{
				if (host == nullptr)
					return nullptr;
				std::lock_guard<std::mutex> g(mutex_);
				for (const Entry& e : entries_)
					if (e.host == host)
						return e.counters;
				return nullptr;
			}

			void Forget(const void* host)
			{
				if (host == nullptr)
					return;
				std::lock_guard<std::mutex> g(mutex_);
				for (size_t i = 0; i < entries_.size(); ++i)
				{
					if (entries_[i].host == host)
					{
						entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(i));
						return;
					}
				}
			}

			void Clear()
			{
				std::lock_guard<std::mutex> g(mutex_);
				entries_.clear();
			}

		private:
			struct Entry
			{
				const void* host = nullptr;
				std::shared_ptr<Counters> counters;
			};
			mutable std::mutex mutex_;
			std::vector<Entry> entries_;
		};

		// Configuration for live temporal grain separation (Wave B Config keys wire directly into this struct).
		struct TemporalRuntimeConfig
		{
			GrainLevel::GrainSeparationMode mode = GrainLevel::GrainSeparationMode::Off;   // default OFF until cost sign-off
			double stepdownShare = GrainLevel::kDefaultStepdownShare;                       // 0.12 (12% of source period, OD:737)
			GrainLevel::Params params;
			bool hasExplicitNeighbourCap = false;                                           // true when user pinned grain_sep_neighbours 6/8/12
			int queueAhead = 4;
			bool lowLatency = false;
		};

		// Optional per-frame temporal context offered by the host/caller for a given sequence number.
		struct TemporalFrameOffer
		{
			double nowMs = 0.0;
			double sourceHz = 0.0;
			double sourcePeriodMs = 0.0;
			int queueAhead = 4;
			bool lowLatency = false;
			double delayBudgetMs = 0.0;
			double displayHz = 0.0;
			double signalHz = 0.0;
			int swapchainFrames = DelayBudget::kSwapchainFrames;
			double conversionMs = 0.0;
			double uploadMs = 0.0;
			double motionMs = 0.0;
			double fixedCostsMsOverride = -1.0;
			bool hasSettledWindow = false;
			GrainLevel::ResolvedWindow settledWindow;
			GrainLevel::NeighbourMissCounts neighbourMisses;   // F34 S3: real miss causes for Ctrl+I
			double composingMs = 0.0;                            // F34 S7: CPU vector composing ms included in step-down
			double neighbourSplitMs = 0.0;                       // F34 S7: neighbour D-plane/split ms included in step-down
			GrainLevel::Reset reset = GrainLevel::Reset::None;
			uint16_t epochCause = 0;
			bool fading = false;
			bool engineOn = true;
			bool pairTrusted = true;
			bool lagged = false;
			bool dynamicTexture = false;
			int curEpoch = 0;
			pl_tex curD = nullptr;
			pl_tex prevD = nullptr;
			TemporalFlowInput prevFlow;
			std::vector<TemporalNeighbourInput> neighbours;
			bool wantPixelOutputs = false;
			bool isPreOffer = false;
			TemporalTargets targets;
		};

		// Thread-safe runtime combining GrainTierLadder + TemporalEstimator + visible FallbackCatalog hooks.
		struct TemporalRuntime
		{
			mutable std::mutex mutex;
			TemporalRuntimeConfig config;
			GrainLevel::GrainTierLadder ladder;
			TemporalEstimator estimator;
			static constexpr size_t kMaxPendingOffers = 4;
			std::map<uint64_t, TemporalFrameOffer> pendingOffers;   // F34 M5: keyed by seq so early B (t+1) never overwrites A (t)
			std::function<void(const pl_frame&, uint64_t)> preOfferCallback;
			uint64_t offerSeq = 0;
			bool hasOffer = false;
			TemporalFrameOffer offer;
			uint64_t lastComputedSeq = 0;
			bool hasLastComputedSeq = false;
			bool lastComputedWasPreOffer = false;
			uint64_t lastRenderSeq = 0;
			bool hasLastRenderSeq = false;
			bool lastTemporalRan = false;
			bool lastOptionBRan = false;
			int lastUsedNeighbours = 0;
			int lastUsedBack = 0;
			int lastUsedAhead = 0;
			GrainLevel::Reset lastComputedReset = GrainLevel::Reset::None;
			bool releaseWorkingPending = false;
			void* lastDeviceHandle = nullptr;
			pl_tex lastCleanD = nullptr;
			pl_tex lastGrainD = nullptr;
			pl_tex lastKeff = nullptr;
			int lastPixelW = 0;
			int lastPixelH = 0;
			std::atomic<uint64_t> hostFills{ 0 };
			std::atomic<bool> hostTemporalActive{ false };

			// Latest visible status & FallbackCatalog decisions (Rule 4).
			GrainLevel::ActiveGrainTier activeTier = GrainLevel::ActiveGrainTier::Off;
			FallbackCatalog::Decision stepdownDecision = FallbackCatalog::Released(GrainLevel::kStepdownFallbackId);
			FallbackCatalog::Decision queueClampDecision = FallbackCatalog::Released(GrainLevel::kQueueClampFallbackId);
			FallbackCatalog::Decision repeatGateOffDecision = FallbackCatalog::Released(GrainLevel::kRepeatGateOffFallbackId);
			std::string tierStatusLine;
			std::string ctrlIWindowLine;
			std::string repeatStatusLine;
			std::string repeatDiagLine;
			std::string lastTemporalError;

			void ClearLastPixelCacheLocked()
			{
				lastCleanD = nullptr;
				lastGrainD = nullptr;
				lastKeff = nullptr;
				lastPixelW = 0;
				lastPixelH = 0;
			}

			void SetConfig(const TemporalRuntimeConfig& cfg)
			{
				std::lock_guard<std::mutex> g(mutex);
				config = cfg;
				lastTemporalError.clear();
				if (cfg.mode == GrainLevel::GrainSeparationMode::Off)
				{
					ladder.Reset();
					estimator.Forget(); hasOffer = false; offer = TemporalFrameOffer{}; pendingOffers.clear();
					preOfferCallback = nullptr;
					hasLastComputedSeq = false;
					lastComputedSeq = 0;
					lastComputedWasPreOffer = false;
					hasLastRenderSeq = false;
					lastRenderSeq = 0;
					lastTemporalRan = false;
					lastOptionBRan = false;
					lastUsedNeighbours = 0;
					lastUsedBack = 0;
					lastUsedAhead = 0;
					lastComputedReset = GrainLevel::Reset::None;
					hostTemporalActive.store(false, std::memory_order_release);
					releaseWorkingPending = (lastDeviceHandle != nullptr);
					ClearLastPixelCacheLocked();
					activeTier = GrainLevel::ActiveGrainTier::Off;
					stepdownDecision = FallbackCatalog::Released(GrainLevel::kStepdownFallbackId);
					queueClampDecision = FallbackCatalog::Released(GrainLevel::kQueueClampFallbackId);
					repeatGateOffDecision = FallbackCatalog::Released(GrainLevel::kRepeatGateOffFallbackId);
					repeatStatusLine.clear();
					repeatDiagLine.clear();
					ctrlIWindowLine = "grain off";
					tierStatusLine = "grain separation: off (single-frame unit-4 law)";
				}
				else
				{
					releaseWorkingPending = false;
					repeatGateOffDecision = GrainLevel::GrainSepRepeatGateOff(!cfg.params.repeatGate);
					repeatDiagLine = FallbackCatalog::GrainSepRepeatDiagLine(!cfg.params.repeatGate, 0, 0, 0, 0);
				}
			}

			void OfferFrame(uint64_t seq, const TemporalFrameOffer& f)
			{
				std::lock_guard<std::mutex> g(mutex);
				pendingOffers[seq] = f;
				while (pendingOffers.size() > kMaxPendingOffers)
					pendingOffers.erase(pendingOffers.begin());
				// H2: keep offerSeq anchored to render-current frame A (t) so pre-offered early B (t+1)
				// never perturbs ahead-query classification or fallback offer state.
				if (!f.isPreOffer || !hasOffer)
				{
					offerSeq = seq;
					offer = f;
					hasOffer = true;
				}
			}

			void ForgetHistory()
			{
				std::lock_guard<std::mutex> g(mutex);
				estimator.Forget();
				hasOffer = false; offer = TemporalFrameOffer{}; pendingOffers.clear();
				hasLastComputedSeq = false;
				lastComputedSeq = 0;
				lastComputedWasPreOffer = false;
				hasLastRenderSeq = false;
				lastRenderSeq = 0;
				lastTemporalRan = false;
				lastOptionBRan = false;
				lastUsedNeighbours = 0;
				lastUsedBack = 0;
				lastUsedAhead = 0;
				lastComputedReset = GrainLevel::Reset::None;
				hostTemporalActive.store(false, std::memory_order_release);
				ClearLastPixelCacheLocked();
			}

			void ForgetDeviceHandles()
			{
				std::lock_guard<std::mutex> g(mutex);
				estimator.ForgetGpuHandles();
				lastDeviceHandle = nullptr;
				hasOffer = false; offer = TemporalFrameOffer{}; pendingOffers.clear();
				hasLastComputedSeq = false;
				lastComputedSeq = 0;
				lastComputedWasPreOffer = false;
				hasLastRenderSeq = false;
				lastRenderSeq = 0;
				lastTemporalRan = false;
				lastOptionBRan = false;
				lastUsedNeighbours = 0;
				lastUsedBack = 0;
				lastUsedAhead = 0;
				lastComputedReset = GrainLevel::Reset::None;
				hostTemporalActive.store(false, std::memory_order_release);
				releaseWorkingPending = false;
				ClearLastPixelCacheLocked();
				lastTemporalError.clear();
			}

			void DeferReleaseWorking()
			{
				std::lock_guard<std::mutex> g(mutex);
				estimator.Forget();
				hasOffer = false; offer = TemporalFrameOffer{}; pendingOffers.clear();
				hasLastComputedSeq = false;
				lastComputedSeq = 0;
				lastComputedWasPreOffer = false;
				hasLastRenderSeq = false;
				lastRenderSeq = 0;
				lastTemporalRan = false;
				lastOptionBRan = false;
				lastUsedNeighbours = 0;
				lastUsedBack = 0;
				lastUsedAhead = 0;
				lastComputedReset = GrainLevel::Reset::None;
				hostTemporalActive.store(false, std::memory_order_release);
				releaseWorkingPending = (lastDeviceHandle != nullptr);
				ClearLastPixelCacheLocked();
				lastTemporalError.clear();
			}

			void ReleaseDevice()
			{
				std::lock_guard<std::mutex> g(mutex);
				if (lastDeviceHandle != nullptr)
				{
					estimator.ReleaseOpaque(lastDeviceHandle);
					lastDeviceHandle = nullptr;
				}
				hasOffer = false; offer = TemporalFrameOffer{}; pendingOffers.clear();
				preOfferCallback = nullptr;
				hasLastComputedSeq = false;
				lastComputedSeq = 0;
				lastComputedWasPreOffer = false;
				hasLastRenderSeq = false;
				lastRenderSeq = 0;
				lastTemporalRan = false;
				lastOptionBRan = false;
				lastUsedNeighbours = 0;
				lastUsedBack = 0;
				lastUsedAhead = 0;
				lastComputedReset = GrainLevel::Reset::None;
				hostTemporalActive.store(false, std::memory_order_release);
				releaseWorkingPending = false;
				ClearLastPixelCacheLocked();
				lastTemporalError.clear();
			}

			void ReleaseWorkingOnLiveGpu(const void* liveGpu)
			{
				std::lock_guard<std::mutex> g(mutex);
				if (lastDeviceHandle != nullptr && liveGpu != nullptr && liveGpu == lastDeviceHandle)
				{
					estimator.ReleaseWorkingOpaque(lastDeviceHandle);
					releaseWorkingPending = false;
				}
				else
				{
					estimator.Forget();
					releaseWorkingPending = (lastDeviceHandle != nullptr);
				}
				ladder.Reset();
				hasOffer = false;
				offer = TemporalFrameOffer{};
				pendingOffers.clear();
				preOfferCallback = nullptr;
				hasLastComputedSeq = false;
				lastComputedSeq = 0;
				lastComputedWasPreOffer = false;
				hasLastRenderSeq = false;
				lastRenderSeq = 0;
				lastTemporalRan = false;
				lastOptionBRan = false;
				lastUsedNeighbours = 0;
				lastUsedBack = 0;
				lastUsedAhead = 0;
				lastComputedReset = GrainLevel::Reset::None;
				hostTemporalActive.store(false, std::memory_order_release);
				ClearLastPixelCacheLocked();
				activeTier = GrainLevel::ActiveGrainTier::Off;
				stepdownDecision = FallbackCatalog::Released(GrainLevel::kStepdownFallbackId);
				queueClampDecision = FallbackCatalog::Released(GrainLevel::kQueueClampFallbackId);
				repeatGateOffDecision = FallbackCatalog::Released(GrainLevel::kRepeatGateOffFallbackId);
				repeatStatusLine.clear();
				repeatDiagLine.clear();
				lastTemporalError.clear();
			}

			bool TakeFillOffNotice(std::string* text)
			{
				std::lock_guard<std::mutex> g(mutex);
				return ladder.TakeFillOffNotice(text);
			}
		};

		// Per-host table of TemporalRuntime instances (keyed by renderer host pointer, matching kMaxHosts = 16).
		// Ensures GpuReleased(host) destroys ONLY that host's GPU handles on that host's own device, never another live host's,
		// and GLV-08 ensures Find(non-null unregistered host) returns nullptr rather than leaking defaultRuntime_.
		class TemporalHostRegistry
		{
		public:
			static constexpr size_t kMaxHosts = 16;

			TemporalHostRegistry() : defaultRuntime_(std::make_shared<TemporalRuntime>()) {}

			std::shared_ptr<TemporalRuntime> GetOrCreate(const void* host)
			{
				std::lock_guard<std::mutex> g(mutex_);
				if (host == nullptr)
					return defaultRuntime_;
				for (const Entry& e : hosts_)
					if (e.host == host)
						return e.runtime;
				if (hosts_.size() >= kMaxHosts)
					return nullptr;
				auto rt = std::make_shared<TemporalRuntime>();
				rt->SetConfig(defaultConfig_);
				Entry e;
				e.host = host;
				e.runtime = rt;
				hosts_.push_back(std::move(e));
				return rt;
			}

			// Used on MakeOwnerFill: avoids allocating a TemporalRuntime for unregistered Off hosts while seamlessly
			// materialising a host entry when global SetTemporalConfig enabled a non-Off default mode.
			std::shared_ptr<TemporalRuntime> FindOrCreateForFill(const void* host)
			{
				std::lock_guard<std::mutex> g(mutex_);
				if (host == nullptr)
					return defaultRuntime_;
				for (const Entry& e : hosts_)
					if (e.host == host)
						return e.runtime;
				if (defaultConfig_.mode == GrainLevel::GrainSeparationMode::Off || hosts_.size() >= kMaxHosts)
					return nullptr;
				auto rt = std::make_shared<TemporalRuntime>();
				rt->SetConfig(defaultConfig_);
				{
					std::lock_guard<std::mutex> dg(defaultRuntime_->mutex);
					if (defaultRuntime_->hasOffer)
						rt->OfferFrame(defaultRuntime_->offerSeq, defaultRuntime_->offer);
				}
				Entry e;
				e.host = host;
				e.runtime = rt;
				hosts_.push_back(std::move(e));
				return rt;
			}

			std::shared_ptr<TemporalRuntime> Find(const void* host) const
			{
				std::lock_guard<std::mutex> g(mutex_);
				if (host == nullptr)
					return defaultRuntime_;
				for (const Entry& e : hosts_)
					if (e.host == host)
						return e.runtime;
				return nullptr;
			}

			// Snapshot of all active runtimes (default + per-host) for module-wide status aggregation.
			std::vector<std::shared_ptr<TemporalRuntime>> AllRuntimes() const
			{
				std::lock_guard<std::mutex> g(mutex_);
				std::vector<std::shared_ptr<TemporalRuntime>> out;
				out.reserve(hosts_.size() + 1u);
				for (const Entry& e : hosts_)
					out.push_back(e.runtime);
				if (out.empty())
					out.push_back(defaultRuntime_);
				return out;
			}

			void SetConfig(const TemporalRuntimeConfig& cfg)
			{
				std::lock_guard<std::mutex> g(mutex_);
				defaultConfig_ = cfg;
				defaultRuntime_->SetConfig(cfg);
				for (const Entry& e : hosts_)
					e.runtime->SetConfig(cfg);
			}

			void SetConfigForHost(const void* host, const TemporalRuntimeConfig& cfg)
			{
				if (host == nullptr)
				{
					SetConfig(cfg);
					return;
				}
				std::shared_ptr<TemporalRuntime> rt;
				{
					std::lock_guard<std::mutex> g(mutex_);
					for (const Entry& e : hosts_)
					{
						if (e.host == host)
						{
							rt = e.runtime;
							break;
						}
					}
					if (!rt)
					{
						// 0 allocation / 0 VRAM when both this host and defaultConfig_ are Off.
						if (cfg.mode == GrainLevel::GrainSeparationMode::Off &&
							defaultConfig_.mode == GrainLevel::GrainSeparationMode::Off)
							return;
						if (hosts_.size() < kMaxHosts)
						{
							rt = std::make_shared<TemporalRuntime>();
							rt->SetConfig(cfg);
							Entry e;
							e.host = host;
							e.runtime = rt;
							hosts_.push_back(std::move(e));
							return;
						}
						// Host table full: return cleanly rather than clobbering defaultRuntime_.
						return;
					}
				}
				if (rt)
				{
					rt->SetConfig(cfg);
					if (cfg.mode == GrainLevel::GrainSeparationMode::Off)
						rt->DeferReleaseWorking();
				}
			}

			void OfferFrame(const void* host, uint64_t seq, const TemporalFrameOffer& f)
			{
				std::shared_ptr<TemporalRuntime> rt = GetOrCreate(host);
				if (rt)
					rt->OfferFrame(seq, f);
			}

			void OfferFrameDefault(uint64_t seq, const TemporalFrameOffer& f)
			{
				std::lock_guard<std::mutex> g(mutex_);
				defaultRuntime_->OfferFrame(seq, f);
				if (hosts_.size() == 1u)
					hosts_[0].runtime->OfferFrame(seq, f);
			}

			void ForgetHistory(const void* host = nullptr)
			{
				std::lock_guard<std::mutex> g(mutex_);
				if (host != nullptr)
				{
					for (const Entry& e : hosts_)
						if (e.host == host)
							e.runtime->ForgetHistory();
					return;
				}
				defaultRuntime_->ForgetHistory();
				for (const Entry& e : hosts_)
					e.runtime->ForgetHistory();
			}

			void ReleaseHost(const void* host)
			{
				std::shared_ptr<TemporalRuntime> doomed;
				{
					std::lock_guard<std::mutex> g(mutex_);
					if (host == nullptr)
					{
						doomed = defaultRuntime_;
					}
					else
					{
						for (size_t i = 0; i < hosts_.size(); ++i)
						{
							if (hosts_[i].host == host)
							{
								doomed = hosts_[i].runtime;
								hosts_.erase(hosts_.begin() + std::ptrdiff_t(i));
								break;
							}
						}
					}
				}
				if (doomed)
					doomed->ReleaseDevice();
			}

			void NoteOwnerGpu(const void* host, void* gpu)
			{
				if (gpu == nullptr)
					return;
				std::lock_guard<std::mutex> g(mutex_);
				if (host == nullptr)
					return;
				for (Entry& e : hosts_)
				{
					if (e.host == host)
					{
						e.ownerGpu = gpu;
						e.ownerThreadId = std::this_thread::get_id();
						e.hasOwnerThread = true;
						return;
					}
				}
			}

			bool OnOriginalPathwaySwitch(const void* host, const void* lifecycleGpu = nullptr)
			{
				if (host == nullptr)
					return false;
				std::shared_ptr<TemporalRuntime> rt;
				const void* liveGpu = lifecycleGpu;
				bool sameRenderThread = true;
				{
					std::lock_guard<std::mutex> g(mutex_);
					for (Entry& e : hosts_)
					{
						if (e.host == host)
						{
							rt = e.runtime;
							if (e.hasOwnerThread && std::this_thread::get_id() != e.ownerThreadId)
							{
								sameRenderThread = false;
								liveGpu = nullptr;
							}
							else if (liveGpu == nullptr && e.hasOwnerThread && e.ownerGpu != nullptr)
							{
								liveGpu = e.ownerGpu;
							}
							break;
						}
					}
				}
				if (rt)
				{
					if (sameRenderThread && liveGpu != nullptr)
					{
						rt->ReleaseWorkingOnLiveGpu(liveGpu);
						return false;
					}
					rt->DeferReleaseWorking();
					return true;
				}
				return false;
			}

			void DrainPendingReleaseOnRenderThread(const void* host)
			{
				if (host == nullptr)
					return;
				std::shared_ptr<TemporalRuntime> rt;
				const void* liveGpu = nullptr;
				{
					std::lock_guard<std::mutex> g(mutex_);
					for (const Entry& e : hosts_)
					{
						if (e.host == host)
						{
							if (e.hasOwnerThread && e.ownerGpu != nullptr &&
							    std::this_thread::get_id() == e.ownerThreadId)
							{
								rt = e.runtime;
								liveGpu = e.ownerGpu;
							}
							break;
						}
					}
				}
				if (rt && liveGpu != nullptr)
				{
					bool pending = false;
					{
						std::lock_guard<std::mutex> rg(rt->mutex);
						pending = rt->releaseWorkingPending;
					}
					if (pending)
						rt->ReleaseWorkingOnLiveGpu(liveGpu);
				}
			}

			void ForgetAllDevices()
			{
				std::vector<std::shared_ptr<TemporalRuntime>> all;
				{
					std::lock_guard<std::mutex> g(mutex_);
					all.push_back(defaultRuntime_);
					for (const Entry& e : hosts_)
						all.push_back(e.runtime);
					hosts_.clear();
				}
				for (const std::shared_ptr<TemporalRuntime>& rt : all)
					if (rt)
						rt->ForgetDeviceHandles();
			}

			const std::shared_ptr<TemporalRuntime>& DefaultRuntime() const { return defaultRuntime_; }

		private:
			struct Entry
			{
				const void* host = nullptr;
				std::shared_ptr<TemporalRuntime> runtime;
				void* ownerGpu = nullptr;
				std::thread::id ownerThreadId{};
				bool hasOwnerThread = false;
			};
			mutable std::mutex mutex_;
			TemporalRuntimeConfig defaultConfig_;
			std::shared_ptr<TemporalRuntime> defaultRuntime_;
			std::vector<Entry> hosts_;
		};

		// The pass: one workgroup per block. Each invocation sums f^2 of its active-rect pixels of the block (gs_fetch .z = the Wiener share),
		// the group reduces in shared memory and invocation 0 writes the block texel. GV_B / GV_W / GV_H / GV_AX0..GV_AY1 are the frame's
		// block edge, size, and active picture rect (defines, so the text is fixed per geometry).
		inline std::string HeaderGlsl(const Gpu::Frame& f, int ax0 = 0, int ay0 = 0, int ax1 = 0, int ay1 = 0)
		{
			if (ax1 <= ax0 || ay1 <= ay0)
			{
				ax0 = 0; ay0 = 0; ax1 = f.w; ay1 = f.h;
			}
			else
			{
				ax0 = (std::max)(0, (std::min)(f.w - 1, ax0));
				ay0 = (std::max)(0, (std::min)(f.h - 1, ay0));
				ax1 = (std::max)(ax0 + 1, (std::min)(f.w, ax1));
				ay1 = (std::max)(ay0 + 1, (std::min)(f.h, ay1));
			}
			return Gpu::ViewGlsl(f.storage, f.codeUnit) + "#define GV_B " + std::to_string(f.B) + "\n#define GV_W " + std::to_string(f.w) +
				"\n#define GV_H " + std::to_string(f.h) + "\n#define GV_AX0 " + std::to_string(ax0) + "\n#define GV_AY0 " + std::to_string(ay0) +
				"\n#define GV_AX1 " + std::to_string(ax1) + "\n#define GV_AY1 " + std::to_string(ay1) + "\nshared vec2 gv_sum[256];\n";
		}
		constexpr const char* kBodyGlsl = R"GLSL(
ivec2 gv_blk = ivec2(gl_WorkGroupID.xy);
ivec2 gv_org = gv_blk * GV_B;
uint gv_li = gl_LocalInvocationIndex;
vec2 gv_acc = vec2(0.0);
for (int y = int(gl_LocalInvocationID.y); y < GV_B; y += 16)
    for (int x = int(gl_LocalInvocationID.x); x < GV_B; x += 16)
    {
        ivec2 p = gv_org + ivec2(x, y);
        if (p.x >= GV_AX0 && p.x < GV_AX1 && p.y >= GV_AY0 && p.y < GV_AY1)
        {
            float f = gs_fetch(p).z;
            if ((floatBitsToUint(f) & 0x7f800000u) != 0x7f800000u)
            {
                float f2 = f * f;
                if ((floatBitsToUint(f2) & 0x7f800000u) != 0x7f800000u)
                    gv_acc += vec2(f2, 1.0);
            }
        }
    }
gv_sum[gv_li] = gv_acc;
barrier();
for (uint s = 128u; s > 0u; s >>= 1u)
{
    if (gv_li < s)
        gv_sum[gv_li] += gv_sum[gv_li + s];
    barrier();
}
if (gv_li == 0u)
{
    vec2 t = gv_sum[0];
    float rawN = gs_blocks(gv_blk).x;
    float n = ((floatBitsToUint(rawN) & 0x7f800000u) != 0x7f800000u && rawN >= 0.0 && rawN < 1.0e29) ? rawN : 0.0;
    if (t.y > 0.0)
    {
        float mf2 = t.x / t.y;
        if ((floatBitsToUint(mf2) & 0x7f800000u) == 0x7f800000u) mf2 = 0.0;
        float ret = mf2 * n;
        if ((floatBitsToUint(ret) & 0x7f800000u) == 0x7f800000u) ret = 0.0;
        imageStore(gv_out, gv_blk, vec4(n, 0.0, ret, -1.0));
    }
    else
    {
        // W23-NEON-M2: extend border active block grain level N_b (not 0.0) into bar blocks so
        // bilinear sampling across letterbox edges in AdaptiveDownscale never creates sharpening halos.
        imageStore(gv_out, gv_blk, vec4(n, 0.0, 0.0, -1.0));
    }
}
)GLSL";

		// REP-06a + P3-OPPORTUNITY-1b: crop-uniform variant of HeaderGlsl / kBodyGlsl so active-picture boundary
		// shifts trigger 0 shader recompilations (uniform ivec4 gv_active_rect) and Q6 depth-scaled lane P10 reuse
		// scales N_b cleanly via uniform float gv_n_scale (DepthScale(depth)^2; 1.0 for native-depth splits).
		inline std::string HeaderGlslUniforms(const Gpu::Frame& f)
		{
			return Gpu::ViewGlsl(f.storage, f.codeUnit) + "#define GV_B " + std::to_string(f.B) + "\n#define GV_W " + std::to_string(f.w) +
				"\n#define GV_H " + std::to_string(f.h) + "\nshared vec2 gv_sum[256];\n";
		}
		constexpr const char* kBodyGlslUniforms = R"GLSL(
ivec2 gv_blk = ivec2(gl_WorkGroupID.xy);
ivec2 gv_org = gv_blk * GV_B;
uint gv_li = gl_LocalInvocationIndex;
vec2 gv_acc = vec2(0.0);
for (int y = int(gl_LocalInvocationID.y); y < GV_B; y += 16)
    for (int x = int(gl_LocalInvocationID.x); x < GV_B; x += 16)
    {
        ivec2 p = gv_org + ivec2(x, y);
        if (p.x >= gv_active_rect.x && p.x < gv_active_rect.z && p.y >= gv_active_rect.y && p.y < gv_active_rect.w)
        {
            float f = gs_fetch(p).z;
            if ((floatBitsToUint(f) & 0x7f800000u) != 0x7f800000u)
            {
                float f2 = f * f;
                if ((floatBitsToUint(f2) & 0x7f800000u) != 0x7f800000u)
                    gv_acc += vec2(f2, 1.0);
            }
        }
    }
gv_sum[gv_li] = gv_acc;
barrier();
for (uint s = 128u; s > 0u; s >>= 1u)
{
    if (gv_li < s)
        gv_sum[gv_li] += gv_sum[gv_li + s];
    barrier();
}
if (gv_li == 0u)
{
    vec2 t = gv_sum[0];
    float rawN = gs_blocks(gv_blk).x;
    float safeScale = ((floatBitsToUint(gv_n_scale) & 0x7f800000u) != 0x7f800000u && gv_n_scale >= 0.0) ? gv_n_scale : 0.0;
    float n = ((floatBitsToUint(rawN) & 0x7f800000u) != 0x7f800000u && rawN >= 0.0 && rawN < 1.0e29) ? (rawN * safeScale) : 0.0;
    if ((floatBitsToUint(n) & 0x7f800000u) == 0x7f800000u) n = 0.0;
    if (t.y > 0.0)
    {
        float mf2 = t.x / t.y;
        if ((floatBitsToUint(mf2) & 0x7f800000u) == 0x7f800000u) mf2 = 0.0;
        float ret = mf2 * n;
        if ((floatBitsToUint(ret) & 0x7f800000u) == 0x7f800000u) ret = 0.0;
        imageStore(gv_out, gv_blk, vec4(n, 0.0, ret, -1.0));
    }
    else
    {
        // W23-NEON-M2: extend border active block grain level N_b (not 0.0) into bar blocks so
        // bilinear sampling across letterbox edges in AdaptiveDownscale never creates sharpening halos.
        imageStore(gv_out, gv_blk, vec4(n, 0.0, 0.0, -1.0));
    }
}
)GLSL";

		inline bool Decline(VpSkeleton::OwnerFillOutput& out, Counters* c, const std::string& why)
		{
			out.declineReason = "grain level: " + why;
			if (c)
			{
				c->declines.fetch_add(1, std::memory_order_relaxed);
				{
					std::lock_guard<std::mutex> g(c->mutex);
					c->lastDecline = out.declineReason;
				}
				c->lastDeclined.store(true, std::memory_order_release);
			}
			return false;
		}

		// A fill published: counted, and the declined line releases (the cumulative count and the last reason are kept).
		inline void NoteFill(Counters* c, bool temporal = false, bool aheadQuery = false)
		{
			if (c == nullptr)
				return;
			c->fills.fetch_add(1, std::memory_order_relaxed);
			if (temporal)
				c->temporalFills.fetch_add(1, std::memory_order_relaxed);
			if (!aheadQuery)
				c->temporalActive.store(temporal, std::memory_order_release);
			c->lastDeclined.store(false, std::memory_order_release);
		}

		// B2: a crop split's blocks start at the rect origin (Gpu::BlockOrigin), so the level pass offsets each block by it.
		// A plane split keeps kBodyGlslUniforms byte-identical; a missed replacement fails loudly (#error), never silently.
		inline const std::string& OriginBodyGlslUniforms()
		{
			static const std::string text = []() {
				const std::string from = "ivec2 gv_org = gv_blk * GV_B;";
				std::string t = kBodyGlslUniforms;
				const size_t at = t.find(from);
				if (at == std::string::npos)
					return t + "\n#error gv_org lattice anchor not found\n";
				t.replace(at, from.size(), "ivec2 gv_org = gv_origin + gv_blk * GV_B;");
				return t;
			}();
			return text;
		}


		inline VpSkeleton::OwnerFill MakeOwnerFill(uint64_t reserveBytes, std::shared_ptr<Counters> counters,
			std::shared_ptr<TemporalRuntime> temporal = nullptr,
			std::shared_ptr<TemporalHostRegistry> temporalRegistry = nullptr,
			std::shared_ptr<HostCountersRegistry> hostCounters = nullptr)
		{
			VpSkeleton::OwnerFill f;
			f.variantAxes = 0;
			f.reserveBytes = reserveBytes;
			f.frameScoped = true;
			f.jobClass = VpSkeleton::JobClass::Derived;   // LaneSpareWork.h StaticClassOf: Derived, never a job
			f.fill = [counters, temporal, temporalRegistry, hostCounters](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& memo, VpSkeleton::OwnerFillOutput& out) {
				Counters* c = counters.get();
				const std::shared_ptr<Counters> hc = (hostCounters && req.host != nullptr) ? hostCounters->GetOrCreate(req.host) : nullptr;
				auto declineFill = [&](const std::string& why) -> bool {
					if (hc != nullptr)
						Decline(out, hc.get(), why);
					return Decline(out, c, why);
				};
				if (req.gpu == nullptr || req.gpu->Gpu() == nullptr || req.gpu->Dispatch() == nullptr)
					return declineFill("no GPU context");
				// The frame's luma facts (size, bit encoding) from P13: the same plane the P10 variant fill splits.
				const VpSkeleton::AcquireResult src = memo.Acquire(VpSkeleton::kP13SourceRing, req.seq, VpSkeleton::AcquireForm::Gpu);
				const Vpv::Capture::SourcePlaneSet* facts = Vpv::Capture::SourcePlanes::FactsOf(src);
				if (!src.Ok() || facts == nullptr || src.gpu.resource == nullptr)
					return declineFill("no source plane for the frame (P13: " + memo.LastCause(VpSkeleton::kP13SourceRing) + ")");
				if (facts->rgb)
					return declineFill("RGB source (no luma plane to split)");
				const pl_tex plane = static_cast<pl_tex>(src.gpu.resource);
				const int w = plane->params.w, h = plane->params.h;
				const int depth = ColorDepthOf(facts->repr.bits, plane->params.format);
				const double p10Scale = ScaleForHeight(h);
				const int B = Gpu::BlockFor(p10Scale);
				// E3a: the owner splits exactly the key's rect (no crop = full plane); a full rect is the plain key (IsFull).
				const Gpu::ActiveRect rect = Gpu::ActiveRectFromCrop(
					facts->crop.x0, facts->crop.y0, facts->crop.x1, facts->crop.y1, w, h);
				const int ax0 = rect.x0, ay0 = rect.y0, ax1 = rect.x1, ay1 = rect.y1;
				// The P10 split of the active rect at ScaleForHeight(h) (hits LaneSlot directly only when uncropped).
				// F34 Review Point 1 (no self-feeding) + A1/S7: temporal grain separation ALWAYS reads
				// kSplitLawSingle through the ONE unified VariantFor + RangeStampOf rule (clean = default form).
				const uint8_t sourceRange = Gpu::RangeStampOf(facts->repr.levels, facts->fullRange);
				const VpSkeleton::VariantKey singleP10Key = Gpu::VariantFor(
					w, h, p10Scale, depth, rect, uint8_t(0), sourceRange,
					VpSkeleton::kPlaneFormDefault, VpSkeleton::kSplitLawSingle);
				const VpSkeleton::AcquireResult split = memo.Acquire(VpSkeleton::kP10GrainSplit, req.seq, VpSkeleton::AcquireForm::Gpu,
					singleP10Key);
				if (!split.Ok())
					return declineFill(std::string("grain split unavailable: ") + VpSkeleton::Token(split.cause));
				// The code unit reads the plane's texture format: only the fit test needs it, and a plane without one declines.
				if (plane->params.format == nullptr)
					return declineFill("the source plane has no texture format");
				const bool hasActiveCrop = (ax0 > 0 || ay0 > 0 || ax1 < w || ay1 < h);
				const double cu = VpvGpu::CodeUnit(plane, facts->repr.bits, depth);
				const Gpu::Frame* gs = Gpu::FrameOf(split);
				float gvNScale = 1.0f;
				bool fits = (Gpu::CheckFit(gs, w, h, B, p10Scale, cu, 0, req.seq, rect) == Gpu::FitResult::Fits);
				// P3-OPPORTUNITY-1b + GLV-06: Q6 depth-scaled LaneSlot P10 reuse on uncropped 8/12/16-bit limited-range UNORM planes.
				if (!fits && split.source == VpSkeleton::AcquireSource::LaneSlot &&
					(depth == 8 || depth == 12 || depth == 16) && !facts->fullRange && !hasActiveCrop &&
					plane->params.format->type == PL_FMT_UNORM && plane->params.format->num_components == 1)
				{
					const int compDepth = plane->params.format->component_depth[0];
					const int sampleDepth = facts->repr.bits.sample_depth > 0 ? facts->repr.bits.sample_depth : compDepth;
					const int bitShift = facts->repr.bits.bit_shift;
					const double q6Cu = 64.0 / 65535.0;
					if (MatchesQ6TapLaw(depth, compDepth, sampleDepth, bitShift, cu) &&
						Gpu::CheckFit(gs, w, h, B, p10Scale, q6Cu, 0, req.seq, rect) == Gpu::FitResult::Fits)
					{
						const double ds = DepthScale(depth);
						gvNScale = static_cast<float>(ds * ds);
						fits = true;
					}
				}
				if (!fits)
					return declineFill("the grain split variant does not fit the frame's luma");
				VpSkeleton::TexShape shape;
				shape.w = uint32_t(gs->bw);
				shape.h = uint32_t(gs->bh);
				shape.fmt = VpSkeleton::TexFormat::RGBA32F;
				std::string why;
				if (!req.gpu->Allocate(shape, out.gpu, why))
					return declineFill(why);
				const pl_tex dst = static_cast<pl_tex>(out.gpu.resource);
				const Gpu::ActiveRect originRect = Gpu::BlockOrigin(*gs);

				// Live temporal 8+4 / tier-ladder path when enabled and temporal frame context is offered.
				// When mode == Off (the default), zero temporal code executes and single-frame Unit-4 runs bit-identically.
				bool temporalRan = false;
				bool temporalHandledDst = false;
				bool isAheadQuery = false;
				bool multiSplitPublished = false;
				const char* splitLatchReason = "grain_separation_off";
				std::shared_ptr<TemporalRuntime> rt = temporalRegistry ? temporalRegistry->FindOrCreateForFill(req.host) : temporal;
				if (temporalRegistry && req.gpu != nullptr && req.gpu->Gpu() != nullptr)
					temporalRegistry->NoteOwnerGpu(req.host, req.gpu->Gpu());
				if (rt != nullptr)
				{
					std::lock_guard<std::mutex> tg(rt->mutex);
					if (rt->lastDeviceHandle != nullptr && rt->lastDeviceHandle != req.gpu->Gpu())
					{
						rt->estimator.ForgetGpuHandles();
						rt->lastDeviceHandle = nullptr;
						rt->hasLastComputedSeq = false;
						rt->lastComputedSeq = 0;
						rt->lastComputedWasPreOffer = false;
						rt->hasLastRenderSeq = false;
						rt->lastRenderSeq = 0;
						rt->lastTemporalRan = false;
						rt->lastOptionBRan = false;
						rt->lastUsedNeighbours = 0;
						rt->lastUsedBack = 0;
						rt->lastUsedAhead = 0;
						rt->lastComputedReset = GrainLevel::Reset::None;
						rt->ClearLastPixelCacheLocked();
						rt->releaseWorkingPending = false;
					}
					if (rt->config.mode == GrainLevel::GrainSeparationMode::Off)
					{
						if (rt->releaseWorkingPending)
						{
							if (rt->lastDeviceHandle != nullptr && rt->lastDeviceHandle == req.gpu->Gpu())
								rt->estimator.ReleaseWorkingOpaque(rt->lastDeviceHandle);
							rt->releaseWorkingPending = false;
						}
					}
					else
					{
						const bool orig = (req.host != nullptr) && Hub::ExtensionHub::Instance().OriginalPathway(req.host);
						const auto pendingIt = rt->pendingOffers.find(req.seq);
						const bool haveFrameOffer = (pendingIt != rt->pendingOffers.end()) || (rt->hasOffer && (rt->offerSeq == req.seq));
						if (!haveFrameOffer)
						{
							// Look-ahead P10g consumers (e.g. FastObjects querying N+1 while offerSeq == N) run single-frame
							// Unit-4 for N+1 without wiping the active render-timeline 8+4 temporal history for N -> N+1.
							isAheadQuery = rt->hasOffer && (req.seq > rt->offerSeq);
							if (!isAheadQuery)
							{
								rt->estimator.Forget();
								rt->hasLastComputedSeq = false;
								rt->lastComputedSeq = 0;
								rt->lastComputedWasPreOffer = false;
								rt->hasLastRenderSeq = false;
								rt->lastRenderSeq = 0;
								rt->lastTemporalRan = false;
								rt->lastOptionBRan = false;
								rt->lastUsedNeighbours = 0;
								rt->lastUsedBack = 0;
								rt->lastUsedAhead = 0;
								rt->lastComputedReset = GrainLevel::Reset::None;
								rt->ClearLastPixelCacheLocked();
								rt->repeatGateOffDecision = orig
									? FallbackCatalog::Released(GrainLevel::kRepeatGateOffFallbackId)
									: GrainLevel::GrainSepRepeatGateOff(!rt->config.params.repeatGate);
							}
						}
						else
						{
							TemporalFrameOffer& frameOffer = (pendingIt != rt->pendingOffers.end()) ? pendingIt->second : rt->offer;
							if (rt->lastDeviceHandle != nullptr && rt->lastDeviceHandle == req.gpu->Gpu())
								rt->estimator.PollMeasuredGpuMsOpaque(req.gpu->Gpu());
							GrainLevel::GrainTierStepInput stepIn;
							stepIn.mode = rt->config.mode;
							stepIn.nowMs = frameOffer.nowMs;
							// F34 S7 + S6: include CPU vector composing + neighbour split/D-plane time in automatic step-down figure.
							// At Off zero temporal GPU work ran, so never feed a stale LastMeasuredGpuMs() as a live measurement.
							const bool wasOff = (rt->ladder.ActiveTier() == GrainLevel::ActiveGrainTier::Off);
							const double estGpuMs = (!wasOff && rt->estimator.HasMeasuredGpuMs()) ? rt->estimator.LastMeasuredGpuMs() : 0.0;
							const double extraHostMs = !wasOff ? ((std::max)(0.0, frameOffer.composingMs) + (std::max)(0.0, frameOffer.neighbourSplitMs)) : 0.0;
							stepIn.measuredGpuMs = estGpuMs + extraHostMs;
							stepIn.hasMeasurement = !wasOff && (rt->estimator.HasMeasuredGpuMs() || (extraHostMs > 0.0));
							stepIn.sourcePeriodMs = (frameOffer.sourcePeriodMs > 0.0) ? frameOffer.sourcePeriodMs
								: (frameOffer.sourceHz > 0.0 ? 1000.0 / frameOffer.sourceHz : 0.0);
							stepIn.stepdownShare = rt->config.stepdownShare;
							stepIn.queueAhead = frameOffer.queueAhead;
							stepIn.lowLatency = frameOffer.lowLatency;
							stepIn.originalPathway = orig;
							stepIn.repeatGateEnabled = rt->config.params.repeatGate;
							stepIn.delayBudgetMs = frameOffer.delayBudgetMs;
							stepIn.displayHz = frameOffer.displayHz;
							stepIn.signalHz = frameOffer.signalHz;
							stepIn.swapchainFrames = frameOffer.swapchainFrames;
							stepIn.conversionMs = frameOffer.conversionMs;
							stepIn.uploadMs = frameOffer.uploadMs;
							stepIn.motionMs = frameOffer.motionMs;
							stepIn.fixedCostsMsOverride = frameOffer.fixedCostsMsOverride;
							// Must-Fix #2: never claim multi-frame before neighbours actually run; updated strictly from tres.usedNeighbours below.
							stepIn.multiFrameNeighboursActive = !frameOffer.neighbours.empty();
							if (frameOffer.neighbours.empty())
								stepIn.singleFrameReason = "no neighbour frames";

							GrainLevel::GrainTierStepResult stepRes = rt->ladder.Step(stepIn);
							GrainLevel::ResolvedWindow effWindow = frameOffer.hasSettledWindow
								? frameOffer.settledWindow
								: stepRes.window;
							if (rt->config.hasExplicitNeighbourCap)
							{
								effWindow.back = (std::min)(effWindow.back, rt->config.params.backFrames);
								effWindow.ahead = (std::min)(effWindow.ahead, rt->config.params.aheadFrames);
							}
							rt->activeTier = stepRes.activeTier;
							rt->stepdownDecision = stepRes.stepdownDecision;
							rt->queueClampDecision = stepRes.queueClampDecision;
							rt->repeatGateOffDecision = stepRes.repeatGateDecision;
							rt->ctrlIWindowLine = stepRes.ctrlIWindowLine;
							rt->tierStatusLine = stepRes.statusLine;

							if (stepRes.activeTier != GrainLevel::ActiveGrainTier::Off)
							{
								if (rt->lastDeviceHandle == nullptr)
									rt->lastDeviceHandle = req.gpu->Gpu();
								// GLV-01: on VSync cadence repeats (same source seq re-acquired across frames because P10g is
								// frameScoped), replay cached RGBA32F P10g directly without calling Forget(), decaying glt_acc,
								// or overwriting m_prevD with a zero-motion duplicate pair.
								const bool sameResetOrNone = (frameOffer.reset == GrainLevel::Reset::None) ||
									(frameOffer.reset == rt->lastComputedReset);
								const bool pixelReplayOk = !frameOffer.wantPixelOutputs ||
									(rt->lastCleanD != nullptr && rt->lastGrainD != nullptr && rt->lastKeff != nullptr &&
									 frameOffer.targets.cleanD == nullptr && frameOffer.targets.grainD == nullptr && frameOffer.targets.keff == nullptr);
								if (rt->hasLastComputedSeq && req.seq == rt->lastComputedSeq &&
									sameResetOrNone && pixelReplayOk &&
									rt->estimator.CanReplayLastP10g(req.gpu->Gpu(), w, h, gs->bw, gs->bh,
										ax0, ay0, ax1, ay1, depth, stepRes.activeTier) &&
									rt->estimator.ReplayLastP10g(*req.gpu, dst))
								{
									temporalHandledDst = true;
									temporalRan = rt->lastTemporalRan;
									// RP-30 + Must-Fix #1: serve cached multi-frame pixel split handles ONLY when Option B ran with real neighbours.
									if (rt->lastOptionBRan && rt->lastUsedNeighbours > 0 && rt->lastCleanD != nullptr && rt->lastGrainD != nullptr
										&& rt->lastPixelW == w && rt->lastPixelH == h)
									{
										multiSplitPublished = true;
										splitLatchReason = "";
									}
									else
									{
										splitLatchReason = rt->lastOptionBRan ? "no_pixel_outputs" : "single_frame_replay";
									}
								}
								else
								{
									// Non-adjacent sequence gap invalidates saved D_{t-1} and L1 history before temporal compute.
									// Preserve history across VSync repeat retries (req.seq == rt->lastComputedSeq) and when
									// still-in-flight render-current frame A arrives after pre-offered early frame B (H2).
									const bool inFlightRenderBeforePreOffer =
										!frameOffer.isPreOffer && rt->lastComputedWasPreOffer &&
										(req.seq < rt->lastComputedSeq) &&
										(frameOffer.reset == GrainLevel::Reset::None) &&
										(!rt->hasLastRenderSeq || req.seq >= rt->lastRenderSeq);
									if (rt->hasLastComputedSeq && req.seq != rt->lastComputedSeq && req.seq != rt->lastComputedSeq + 1u &&
										!inFlightRenderBeforePreOffer)
										rt->estimator.Forget();
									// F34 M3: acquire/populate this frame's kept single-frame D plane (kP10dSingleSplitD) ONCE
									// so subsequent frames reuse it directly without re-splitting or re-extracting.
									VpSkeleton::AcquireResult curDPin;
									pl_tex curDTexFromMemo = frameOffer.curD;
									if (curDTexFromMemo == nullptr && sourceRange != VpSkeleton::kRangeUnstamped
										&& memo.HasOwnerFill(VpSkeleton::kP10dSingleSplitD, VpSkeleton::AcquireForm::Gpu))
									{
										const VpSkeleton::VariantKey dKey = Gpu::SingleSplitDVariantFor(
											w, h, p10Scale, depth, rect, uint8_t(0), sourceRange);
										curDPin = memo.Acquire(VpSkeleton::kP10dSingleSplitD, req.seq, VpSkeleton::AcquireForm::Gpu, dKey);
										if (const Gpu::SingleSplitDFrame* df = Gpu::SingleSplitDFrameOf(curDPin))
											if (df->dTex != nullptr && df->w == w && df->h == h)
												curDTexFromMemo = df->dTex;
									}
									TemporalInput tin;
									tin.curSplit = gs;
									tin.curLuma = plane;
									tin.curLumaComponent = 0;
									tin.curLumaCodeUnit = cu;
									tin.curD = curDTexFromMemo;
									tin.prevD = frameOffer.prevD;
									tin.prevFlow = frameOffer.prevFlow;
									tin.neighbours = frameOffer.neighbours.empty() ? nullptr : frameOffer.neighbours.data();
									tin.neighbourCount = frameOffer.neighbours.size();
									tin.sourceHz = frameOffer.sourceHz;
									tin.reset = frameOffer.reset;
									tin.epochCause = frameOffer.epochCause;
									tin.fading = frameOffer.fading;
									tin.engineOn = frameOffer.engineOn;
									tin.pairTrusted = frameOffer.pairTrusted;
									tin.lagged = frameOffer.lagged;
									tin.dynamicTexture = frameOffer.dynamicTexture;
									tin.curEpoch = frameOffer.curEpoch;
									tin.sourceBits = depth;
									tin.activeX0 = ax0;
									tin.activeY0 = ay0;
									tin.activeX1 = ax1;
									tin.activeY1 = ay1;
									tin.nScale = gvNScale;
									tin.activeTier = stepRes.activeTier;
									tin.queueAhead = stepIn.queueAhead;
									tin.lowLatency = stepIn.lowLatency;
									tin.hasSettledWindow = true;
									tin.settledWindow = effWindow;
									tin.wantPixelOutputs = frameOffer.wantPixelOutputs;
									tin.readbackDiagnostics = false;
									tin.params = rt->config.params;
									// Owner 2026-12-25 (F34 point 1 + Audit B S2): apply settled dynamic window (8+4..8+0, 10+0 low latency,
									// or explicit 6/8/12 cap when user pinned grain_sep_neighbours).
									tin.params.backFrames = effWindow.back;
									tin.params.aheadFrames = effWindow.ahead;
									tin.targets = frameOffer.targets;
									tin.targets.p10g = dst;

									const GrainLevel::NeighbourMissCounts offerMisses = frameOffer.neighbourMisses;
									const bool offerWantPixels = frameOffer.wantPixelOutputs;
									const GrainLevel::Reset offerReset = frameOffer.reset;
									const bool offerFading = frameOffer.fading;
									const bool offerIsPreOffer = frameOffer.isPreOffer;
									TemporalResult tres;
									const bool computedOk = rt->estimator.Compute(*req.gpu, tin, tres) && tres.ok;
									frameOffer.prevFlow.flowTex = nullptr;
									frameOffer.prevFlow.ownedPlane.reset();
									frameOffer.curD = nullptr;
									frameOffer.prevD = nullptr;
									frameOffer.neighbours.clear();
									if (computedOk)
									{
										temporalHandledDst = true;
										temporalRan = tres.usedTemporal;
										rt->lastComputedSeq = req.seq;
										rt->hasLastComputedSeq = true;
										rt->lastComputedWasPreOffer = offerIsPreOffer;
										if (!offerIsPreOffer)
										{
											rt->lastRenderSeq = req.seq;
											rt->hasLastRenderSeq = true;
										}
										rt->lastTemporalRan = tres.usedTemporal;
										rt->lastOptionBRan = tres.usedOptionB && (tres.usedNeighbours > 0);
										rt->lastUsedNeighbours = tres.usedNeighbours;
										rt->lastUsedBack = tres.usedBack;
										rt->lastUsedAhead = tres.usedAhead;
										rt->lastComputedReset = offerReset;
										rt->lastCleanD = tres.cleanD;
										rt->lastGrainD = tres.grainD;
										rt->lastKeff = tres.keff;
										rt->lastPixelW = (tres.cleanD != nullptr && tres.grainD != nullptr) ? w : 0;
										rt->lastPixelH = (tres.cleanD != nullptr && tres.grainD != nullptr) ? h : 0;
										// Must-Fix #1: publish kSplitLawMulti STRICTLY ONLY when Option B ran with real neighbours.
										if (tres.usedOptionB && tres.usedNeighbours > 0 && tres.cleanD != nullptr && tres.grainD != nullptr)
										{
											multiSplitPublished = true;
											splitLatchReason = "";
										}
										else
										{
											splitLatchReason = !offerWantPixels ? "no_pixel_outputs"
												: (tres.usedOptionB ? "zero_neighbours_used" : "single_frame_fallback");
										}
										// Must-Fix #2 + S3: drive Ctrl+I strictly from actual usedNeighbours and NEVER claim "full window"
										// when fewer neighbours were used than wanted.
										if (tres.usedOptionB && tres.usedNeighbours > 0)
										{
											const bool fewerThanWanted = (tres.usedBack < effWindow.back) || (tres.usedAhead < effWindow.ahead);
											GrainLevel::LookaheadReason shownReason = effWindow.reason;
											if (fewerThanWanted && shownReason == GrainLevel::LookaheadReason::FullWindow)
											{
												if (rt->config.mode == GrainLevel::GrainSeparationMode::Auto
													&& stepRes.activeTier != GrainLevel::ActiveGrainTier::Full)
													shownReason = GrainLevel::LookaheadReason::Load;
												else if (offerMisses.memory > 0)
													shownReason = GrainLevel::LookaheadReason::Memory;
												else if (offerMisses.missingVectors > 0)
													shownReason = GrainLevel::LookaheadReason::VectorsMissing;
												else if (offerMisses.pictureNotKept > 0)
													shownReason = GrainLevel::LookaheadReason::PictureNotKept;
												else
													shownReason = GrainLevel::LookaheadReason::NeighboursFiltered;
											}
											rt->ctrlIWindowLine = GrainLevel::FormatCtrlIWindowLine(
												tres.usedBack, tres.usedAhead, shownReason, effWindow.delayBudgetMs);
											std::string sLine = "grain separation: " + rt->ctrlIWindowLine;
											if (rt->config.mode == GrainLevel::GrainSeparationMode::Auto)
												sLine += " [auto]";
											if ((tres.hasMeasuredGpuMs || extraHostMs > 0.0) && stepIn.sourcePeriodMs > 0.0)
											{
												char buf[128];
												const double totalMs = estGpuMs + extraHostMs;
												const double pct = 100.0 * totalMs / stepIn.sourcePeriodMs;
												if (extraHostMs > 0.0)
													std::snprintf(buf, sizeof(buf), " (%.2f ms [est %.2f + host %.2f], %.1f%% of %.1f ms)",
														totalMs, estGpuMs, extraHostMs, pct, stepIn.sourcePeriodMs);
												else
													std::snprintf(buf, sizeof(buf), " (%.2f ms, %.1f%% of %.1f ms)",
														totalMs, pct, stepIn.sourcePeriodMs);
												sLine += buf;
											}
											rt->tierStatusLine = std::move(sLine);
										}
										else
										{
											const char* whySf = !offerWantPixels ? "pixel outputs inactive"
												: (offerReset != GrainLevel::Reset::None ? "scene/history reset"
													: (offerFading ? "fade active"
														: (offerMisses.memory > 0 ? "memory"
															: (offerMisses.missingVectors > 0 ? "vectors missing"
																: (offerMisses.pictureNotKept > 0 ? "picture not kept"
																	: (tres.offered == 0 ? "no neighbour frames" : "neighbours filtered"))))));
											rt->ctrlIWindowLine = std::string("grain single-frame: ") + whySf;
											std::string sLine = std::string("grain separation: ") + GrainLevel::Token(stepRes.activeTier)
												+ " (single-frame: " + whySf + ")";
											if (rt->config.mode == GrainLevel::GrainSeparationMode::Auto)
												sLine += " [auto]";
											rt->tierStatusLine = std::move(sLine);
										}
										rt->lastTemporalError.clear();
										rt->estimator.SaveLastP10g(*req.gpu, dst, w, h, gs->bw, gs->bh,
											ax0, ay0, ax1, ay1, depth, stepRes.activeTier);
										const bool keyOff = !rt->config.params.repeatGate;
										rt->repeatStatusLine = FallbackCatalog::GrainSepRepeatStatus(
											keyOff, tres.offered, tres.blockTestRuns, tres.droppedByBlockTest);
										rt->repeatDiagLine = FallbackCatalog::GrainSepRepeatDiagLine(
											keyOff, tres.offered, tres.droppedByFacts, tres.droppedByBlockTest, tres.blockTestRuns);
									}
									else
									{
										rt->estimator.Forget();
										rt->hasLastComputedSeq = false;
										rt->lastComputedSeq = 0;
										rt->lastComputedWasPreOffer = false;
										rt->hasLastRenderSeq = false;
										rt->lastRenderSeq = 0;
										rt->lastTemporalRan = false;
										rt->lastOptionBRan = false;
										rt->lastUsedNeighbours = 0;
										rt->lastUsedBack = 0;
										rt->lastUsedAhead = 0;
										rt->lastComputedReset = GrainLevel::Reset::None;
										rt->ClearLastPixelCacheLocked();
										splitLatchReason = "temporal_compute_failed";
										rt->lastTemporalError = tres.error.empty() ? std::string("temporal grain separation failed; using single-frame law") : tres.error;
										rt->ctrlIWindowLine = "grain single-frame: temporal compute failed";
										rt->tierStatusLine = std::string("grain separation: ") + GrainLevel::Token(stepRes.activeTier)
											+ " (single-frame: temporal compute failed)";
									}
								}
							}
							else
							{
								// FillOff / activeTier == Off: forget history, drain/clear pending timer/diag state, and release working VRAM immediately.
								if (rt->lastDeviceHandle != nullptr && rt->lastDeviceHandle == req.gpu->Gpu())
									rt->estimator.ReleaseWorkingOpaque(rt->lastDeviceHandle);
								else
									rt->estimator.Forget();
								rt->hasLastComputedSeq = false;
								rt->lastComputedSeq = 0;
								rt->lastComputedWasPreOffer = false;
								rt->hasLastRenderSeq = false;
								rt->lastRenderSeq = 0;
								rt->lastTemporalRan = false;
								rt->lastOptionBRan = false;
								rt->lastUsedNeighbours = 0;
								rt->lastUsedBack = 0;
								rt->lastUsedAhead = 0;
								rt->lastComputedReset = GrainLevel::Reset::None;
								rt->ClearLastPixelCacheLocked();
								rt->lastTemporalError.clear();
							}
						}
					}
				}

				if (!temporalHandledDst)
				{
					std::vector<pl_shader_desc> desc;
					Gpu::BindView(*gs, desc);   // THE ONE READ ACCESSOR's descriptors
					desc.push_back(VpvGpu::Storage("gv_out", dst));
					const int activeRect[4] = { ax0, ay0, ax1, ay1 };
					const bool hasOrigin = originRect.x0 != 0 || originRect.y0 != 0;
					const int originPx[2] = { originRect.x0, originRect.y0 };
					const pl_shader_var vars[3] = {
						{ pl_var_ivec4("gv_active_rect"), activeRect, true },
						{ pl_var_float("gv_n_scale"), &gvNScale, true },
						{ pl_var_ivec2("gv_origin"), originPx, true }
					};
					const std::string header = HeaderGlslUniforms(*gs);
					const size_t shmem = size_t(kGroupEdge) * size_t(kGroupEdge) * 2u * sizeof(float);
					if (!VpvGpu::Pass(static_cast<pl_dispatch>(req.gpu->Dispatch()), "VP-V grain level (single-frame)", header,
							hasOrigin ? OriginBodyGlslUniforms().c_str() : kBodyGlslUniforms,
							desc.data(), int(desc.size()), vars, hasOrigin ? 3 : 2, gs->bw, gs->bh, shmem, kGroupEdge, kGroupEdge))
						return declineFill("shader rejected or dispatch failed");
				}
				std::shared_ptr<GrainLevelFacts> lvlFacts = std::make_shared<GrainLevelFacts>();
				lvlFacts->sourceBits = depth;
				lvlFacts->blockPx = gs->B;
				lvlFacts->originPx[0] = originRect.x0;
				lvlFacts->originPx[1] = originRect.y0;
				lvlFacts->codeToEightBit = CodeToEightBitOf(depth);
				lvlFacts->textureKeepAlive = std::move(out.gpu.keepAlive);
				out.gpu.textureSet = GrainLevelFactsTag();
				out.gpu.keepAlive = std::move(lvlFacts);
				if (!isAheadQuery)
				{
					// F34 Review Point 2 + M5: latch one immutable splitLaw per frame and derive Ctrl+I strictly from the latched form.
					const VpSkeleton::FrameSplitForm finalForm = memo.LatchFrameSplitForm(req.seq,
						multiSplitPublished ? VpSkeleton::kSplitLawMulti : VpSkeleton::kSplitLawSingle,
						multiSplitPublished ? "" : splitLatchReason);
					if (finalForm.splitLaw != VpSkeleton::kSplitLawMulti && multiSplitPublished)
					{
						multiSplitPublished = false;
						if (rt != nullptr)
						{
							std::lock_guard<std::mutex> tg(rt->mutex);
							const char* whyLatched = (finalForm.fallbackReason && finalForm.fallbackReason[0] != '\0')
								? finalForm.fallbackReason
								: "latched single before multi pass";
							rt->ctrlIWindowLine = std::string("grain single-frame: ") + whyLatched;
							rt->tierStatusLine = std::string("grain separation: ") + GrainLevel::Token(rt->activeTier)
								+ " (single-frame: " + whyLatched + ")";
						}
					}
				}
				if (rt != nullptr)
				{
					rt->hostFills.fetch_add(1, std::memory_order_relaxed);
					if (!isAheadQuery)
						rt->hostTemporalActive.store(temporalRan, std::memory_order_release);
				}
				if (hc != nullptr)
					NoteFill(hc.get(), temporalRan, isAheadQuery);
				NoteFill(c, temporalRan, isAheadQuery);
				return true;
			};
			return f;
		}

		constexpr const char* kDeclinedId = "grain_level_declined";                     // Fallbacks id: a fill declined
		constexpr const char* kUnregisteredId = "grain_level_unregistered";             // Fallbacks id: no P10g owner fill of ours
		constexpr const char* kTemporalErrorId = "grain_level_temporal_error";          // Fallbacks id: temporal compute failed into single-frame

		// A registration answer in words (the Fallbacks lines quote it).
		inline std::string RegistrationText(VpSkeleton::SkeletonMemo::Registration r)
		{
			using R = VpSkeleton::SkeletonMemo::Registration;
			switch (r)
			{
			case R::Registered: return "registered";
			case R::Replaced: return "replaced";
			case R::NotOwner: return "refused: not the catalog's owning unit";
			case R::NotInCatalog: return "refused: not in the catalog";
			case R::AlreadyRegistered: return "refused: another fill is already registered";
			case R::BadDefaults: return "refused: bad defaults";
			}
			return "refused";
		}

		// The Fallbacks texts (pure: tested on the CPU). All go to StatusKind::Fallbacks, the route that reaches the screen.
		// Declines: while the most recent fill declined (`active`), the last reason and the cumulative count; released (empty) once
		// a fill publishes again (Engage/Release, FallbackStatus.h).
		inline std::string DeclineLine(uint64_t declines, const std::string& lastDecline, bool active = true)
		{
			if (declines == 0 || !active)
				return std::string();
			return std::string(kDeclinedId) + ": " + (lastDecline.empty() ? std::string("a fill declined") : lastDecline) + " (" +
				std::to_string(declines) + (declines == 1 ? " decline)" : " declines)");
		}
		// The declined line from the counters now (FallbackLines shows exactly this).
		inline std::string DeclineLineOf(const Counters& c)
		{
			return DeclineLine(c.declines.load(std::memory_order_relaxed), c.LastDecline(), c.lastDeclined.load(std::memory_order_acquire));
		}
		// A missing registration after a source size was seen (`problem` empty = none): `id` is kUnregisteredId (P10g).
		inline std::string UnregisteredLine(const char* id, const std::string& problem)
		{
			if (problem.empty())
				return std::string();
			return std::string(id) + ": " + problem;
		}

		// The single-frame law in use: once a reader has had a fill, released when live temporal 8+4 is active.
		inline std::string FallbackLine(uint64_t fills, bool temporalActive)
		{
			if (fills == 0 || temporalActive)
				return std::string();
			return std::string(kFallbackId) + ": grain level runs the single-frame law (temporal grain separation inactive)";
		}
		inline std::string FallbackLine(uint64_t fills)
		{
			return FallbackLine(fills, false);
		}

		// Registers, through the skeleton found by the hub (tests pass their own demand): the P10g fill with a reserve derived from the LARGEST
		// source luma size over the live hosts, observed at Entrance; the P10g fill is re-registered only when that size changes
		// (as EdgeMapModule). A host is forgotten at GpuReleased / Shutdown. Cost per frame: one short lock and a lookup in at most
		// sixteen entries.
		class GrainLevelModule : public Hub::ISkeletonModule
		{
		public:
			static constexpr const char* kQueryId = "vpv.grain_level.v1";

			GrainLevelModule() : counters_(std::make_shared<Counters>()), hostCounters_(std::make_shared<HostCountersRegistry>()), temporalRegistry_(std::make_shared<TemporalHostRegistry>())
			{
				Gpu::MultiFrameSplitLookupHook().store(&GrainLevelModule::LookupMultiFrameSplit, std::memory_order_release);
				Gpu::MultiFrameOfferActiveHook().store(&GrainLevelModule::IsMultiFrameOfferActive, std::memory_order_release);
				Gpu::PreOfferFrameHook().store(&GrainLevelModule::PreOfferFrame, std::memory_order_release);
			}
			static void PreOfferFrame(const void* host, const pl_frame& rawB, uint64_t bSeq)
			{
				GrainLevelModule* gm = static_cast<GrainLevelModule*>(
					Hub::ExtensionHub::Instance().Query(kQueryId));
				if (!gm)
					return;
				const std::shared_ptr<TemporalRuntime> rt = gm->temporalRegistry_->Find(host);
				if (!rt)
					return;
				std::function<void(const pl_frame&, uint64_t)> cb;
				{
					std::lock_guard<std::mutex> g(rt->mutex);
					if (rt->config.mode == GrainLevel::GrainSeparationMode::Off)
						return;
					cb = rt->preOfferCallback;
				}
				if (cb)
					cb(rawB, bSeq);
			}
			void SetPreOfferCallback(const void* host, std::function<void(const pl_frame&, uint64_t)> fn)
			{
				const std::shared_ptr<TemporalRuntime> rt = fn
					? temporalRegistry_->GetOrCreate(host)
					: temporalRegistry_->Find(host);
				if (!rt)
					return;
				std::lock_guard<std::mutex> g(rt->mutex);
				rt->preOfferCallback = std::move(fn);
			}
			static Gpu::MultiFrameSplitView LookupMultiFrameSplit(const void* host, uint64_t seq)
			{
				Gpu::MultiFrameSplitView view;
				GrainLevelModule* gm = static_cast<GrainLevelModule*>(
					Hub::ExtensionHub::Instance().Query(kQueryId));
				if (!gm)
					return view;
				const std::shared_ptr<TemporalRuntime> rt = gm->temporalRegistry_->Find(host);
				if (!rt)
					return view;
				std::lock_guard<std::mutex> g(rt->mutex);
				// Must-Fix #1: publish Multi split view STRICTLY ONLY when Option B ran with real neighbours.
				if (rt->hasLastComputedSeq && rt->lastComputedSeq == seq && rt->lastOptionBRan
					&& rt->lastUsedNeighbours > 0
					&& rt->lastCleanD != nullptr && rt->lastGrainD != nullptr
					&& rt->lastPixelW > 0 && rt->lastPixelH > 0)
				{
					view.cleanD = rt->lastCleanD;
					view.grainD = rt->lastGrainD;
					view.keff = rt->lastKeff;
					view.w = rt->lastPixelW;
					view.h = rt->lastPixelH;
					view.valid = true;
				}
				return view;
			}
			// F34 Must-Fix #1: read-only preview of the exact settled dynamic window for OfferGrainSeparationFrame
			// without advancing ladder timers twice.
			GrainLevel::ResolvedWindow PreviewSettledWindow(
				const void* host,
				double nowMs,
				double sourcePeriodMs,
				int queueAhead,
				bool lowLatency,
				double delayBudgetMs,
				double displayHz,
				double signalHz,
				int swapchainFrames,
				double conversionMs,
				double uploadMs,
				double motionMs,
				double fixedCostsMsOverride,
				bool originalPathway) const
			{
				const std::shared_ptr<TemporalRuntime> rt = temporalRegistry_->Find(host);
				if (!rt)
					return GrainLevel::ResolvedWindow{};
				std::lock_guard<std::mutex> g(rt->mutex);
				if (originalPathway || rt->config.mode == GrainLevel::GrainSeparationMode::Off)
					return GrainLevel::ResolvedWindow{};
				GrainLevel::GrainTierStepInput probe;
				probe.mode = rt->config.mode;
				probe.nowMs = nowMs;
				probe.measuredGpuMs = rt->estimator.LastMeasuredGpuMs();
				probe.hasMeasurement = rt->estimator.HasMeasuredGpuMs();
				probe.sourcePeriodMs = sourcePeriodMs;
				probe.stepdownShare = rt->config.stepdownShare;
				probe.queueAhead = queueAhead;
				probe.lowLatency = lowLatency;
				probe.originalPathway = originalPathway;
				probe.repeatGateEnabled = rt->config.params.repeatGate;
				probe.delayBudgetMs = delayBudgetMs;
				probe.displayHz = displayHz;
				probe.signalHz = signalHz;
				probe.swapchainFrames = swapchainFrames;
				probe.conversionMs = conversionMs;
				probe.uploadMs = uploadMs;
				probe.motionMs = motionMs;
				probe.fixedCostsMsOverride = fixedCostsMsOverride;
				probe.multiFrameNeighboursActive = true;
				GrainLevel::GrainTierLadder ladderCopy = rt->ladder;
				const GrainLevel::GrainTierStepResult res = ladderCopy.Step(probe);
				GrainLevel::ResolvedWindow w = res.window;
				if (rt->config.hasExplicitNeighbourCap)
				{
					w.back = (std::min)(w.back, rt->config.params.backFrames);
					w.ahead = (std::min)(w.ahead, rt->config.params.aheadFrames);
				}
				return w;
			}
			static bool IsMultiFrameOfferActive(const void* host, uint64_t seq)
			{
				GrainLevelModule* gm = static_cast<GrainLevelModule*>(
					Hub::ExtensionHub::Instance().Query(kQueryId));
				if (!gm)
					return false;
				const std::shared_ptr<TemporalRuntime> rt = gm->temporalRegistry_->Find(host);
				if (!rt)
					return false;
				std::lock_guard<std::mutex> g(rt->mutex);
				if (rt->config.mode == GrainLevel::GrainSeparationMode::Off)
					return false;
				const auto it = rt->pendingOffers.find(seq);
				if (it != rt->pendingOffers.end())
					return it->second.wantPixelOutputs;
				return rt->hasOffer && rt->offerSeq == seq && rt->offer.wantPixelOutputs;
			}
			const char* Name() const override { return "repair.grain_split.grain_level"; }
			void* Query(const char* id) override
			{
				return id && std::strcmp(id, kQueryId) == 0 ? this : nullptr;
			}
			void OnLifecycle(RE::LifecycleFacts& f) override
			{
				if (f.host && (f.kind == RE::Lifecycle::GpuReleased || f.kind == RE::Lifecycle::Shutdown))
				{
					temporalRegistry_->ReleaseHost(f.host);
					Forget(f.host);
				}
				else if (f.host && f.kind == RE::Lifecycle::SettingsApplied && f.code != 0)
				{
					if (temporalRegistry_->OnOriginalPathwaySwitch(f.host, f.gpu))
						Hub::ExtensionHub::Instance().NotePendingOriginalDrain(f.host);
					Forget(f.host);
				}
				else if (!f.host && f.kind == RE::Lifecycle::Shutdown)
				{
					temporalRegistry_->ForgetAllDevices();
					hostCounters_->Clear();
					std::lock_guard<std::mutex> g(mutex_);
					hosts_.clear();
				}
			}
			void OnOriginalPathwayRenderDrain(const void* host) override
			{
				if (host != nullptr)
					temporalRegistry_->DrainPendingReleaseOnRenderThread(host);
			}
			bool OnFrame(RE::FrameContext& c) override
			{
				if (c.phase == RE::FramePhase::Entrance && c.host != nullptr &&
					Hub::ExtensionHub::Instance().OriginalPathway(c.host))
				{
					temporalRegistry_->DrainPendingReleaseOnRenderThread(c.host);
					return false;
				}
				if (c.phase != RE::FramePhase::Entrance || c.image == nullptr || c.image->num_planes < 1
					|| c.image->planes[0].texture == nullptr || Hub::ExtensionHub::Instance().OriginalPathway(c.host))
					return false;
				VpSkeleton::Dims luma;
				luma.width = uint32_t(c.image->planes[0].texture->params.w);
				luma.height = uint32_t(c.image->planes[0].texture->params.h);
				Observe(c.host, luma);
				return false;
			}
			void OnStatus(const RE::Context& ctx, RE::StatusKind kind, std::vector<std::string>& lines, const char*, const char*) override
			{
				if (Hub::ExtensionHub::Instance().OriginalPathway(ctx.host))
					return;
				if (kind == RE::StatusKind::Fallbacks)
				{
					const std::vector<std::string> f = FallbackLines(ctx.host);
					lines.insert(lines.end(), f.begin(), f.end());
					return;
				}
				if (kind == RE::StatusKind::Lines)
				{
					const std::shared_ptr<TemporalRuntime> rt = temporalRegistry_->Find(ctx.host);
					if (!rt)
						return;
					std::lock_guard<std::mutex> tg(rt->mutex);
					if (rt->config.mode == GrainLevel::GrainSeparationMode::Off)
						return;
					if (!rt->tierStatusLine.empty())
						lines.push_back(rt->tierStatusLine);
					if (!rt->repeatStatusLine.empty())
						lines.push_back(rt->repeatStatusLine);
					if (!rt->repeatDiagLine.empty())
						lines.push_back(rt->repeatDiagLine);
					if (!rt->lastTemporalError.empty())
						lines.push_back(std::string(kTemporalErrorId) + ": " + rt->lastTemporalError);
				}
			}
			// The module's Fallbacks lines now (OnStatus pushes exactly these): the single-frame law once a fill ran (released
			// when temporal 8+4 runs), the declines, missing registration, and any engaged tier step-down / queue-clamp / C8 gate off / temporal error.
			std::vector<std::string> FallbackLines(const void* host = nullptr) const
			{
				std::string level;
				{
					std::lock_guard<std::mutex> g(mutex_);
					level = levelProblem_;
				}
				const std::shared_ptr<TemporalRuntime> hostRt = (host != nullptr) ? temporalRegistry_->Find(host) : nullptr;
				const std::shared_ptr<Counters> hc = (host != nullptr) ? hostCounters_->Find(host) : nullptr;
				const uint64_t fillCount = (host != nullptr)
					? (hc ? hc->fills.load(std::memory_order_relaxed) : (hostRt ? hostRt->hostFills.load(std::memory_order_relaxed) : uint64_t(0)))
					: counters_->fills.load(std::memory_order_relaxed);
				const bool tempActive = (host != nullptr)
					? (hostRt ? hostRt->hostTemporalActive.load(std::memory_order_acquire) : (hc ? hc->temporalActive.load(std::memory_order_acquire) : false))
					: counters_->temporalActive.load(std::memory_order_acquire);
				const std::string declineText = (host != nullptr)
					? (hc ? DeclineLineOf(*hc) : std::string())
					: DeclineLineOf(*counters_);
				std::vector<std::string> out;
				const std::string texts[3] = {
					FallbackLine(fillCount, tempActive),
					declineText,
					UnregisteredLine(kUnregisteredId, level)
				};
				for (const std::string& t : texts)
					if (!t.empty())
						out.push_back(t);
				const std::vector<std::shared_ptr<TemporalRuntime>> rts = (host != nullptr)
					? std::vector<std::shared_ptr<TemporalRuntime>>{ hostRt }
					: temporalRegistry_->AllRuntimes();
				for (const std::shared_ptr<TemporalRuntime>& rt : rts)
				{
					if (!rt)
						continue;
					std::lock_guard<std::mutex> tg(rt->mutex);
					if (rt->stepdownDecision.engaged)
						out.push_back(rt->stepdownDecision.id + ": " + rt->stepdownDecision.reason);
					if (rt->queueClampDecision.engaged)
						out.push_back(rt->queueClampDecision.id + ": " + rt->queueClampDecision.reason);
					if (rt->repeatGateOffDecision.engaged)
						out.push_back(rt->repeatGateOffDecision.id + ": " + rt->repeatGateOffDecision.reason);
					if (!rt->lastTemporalError.empty())
						out.push_back(std::string(kTemporalErrorId) + ": " + rt->lastTemporalError);
				}
				return out;
			}
			void SetTemporalConfig(const TemporalRuntimeConfig& cfg) { temporalRegistry_->SetConfig(cfg); }
			void SetTemporalConfigForHost(const void* host, const TemporalRuntimeConfig& cfg) { temporalRegistry_->SetConfigForHost(host, cfg); }
			void OfferTemporalFrame(uint64_t seq, const TemporalFrameOffer& f) { temporalRegistry_->OfferFrameDefault(seq, f); }
			void OfferTemporalFrame(const void* host, uint64_t seq, const TemporalFrameOffer& f) { temporalRegistry_->OfferFrame(host, seq, f); }
			void ForgetTemporalHistory(const void* host = nullptr) { temporalRegistry_->ForgetHistory(host); }
			void ReleaseTemporalOnOriginalSwitch(const void* host, const void* gpu = nullptr) { temporalRegistry_->OnOriginalPathwaySwitch(host, gpu); }
			bool TakeFillOffNotice(std::string* text, const void* host = nullptr)
			{
				const std::shared_ptr<TemporalRuntime> rt = temporalRegistry_->Find(host);
				return rt ? rt->TakeFillOffNotice(text) : false;
			}
			const std::shared_ptr<TemporalRuntime>& Temporal() const { return temporalRegistry_->DefaultRuntime(); }
			std::shared_ptr<TemporalRuntime> TemporalForHost(const void* host) const { return temporalRegistry_->Find(host); }
			FallbackCatalog::Decision StepdownDecision(const void* host = nullptr) const
			{
				const std::shared_ptr<TemporalRuntime> rt = temporalRegistry_->Find(host);
				if (!rt) return FallbackCatalog::Released(GrainLevel::kStepdownFallbackId);
				std::lock_guard<std::mutex> g(rt->mutex);
				return rt->stepdownDecision;
			}
			FallbackCatalog::Decision QueueClampDecision(const void* host = nullptr) const
			{
				const std::shared_ptr<TemporalRuntime> rt = temporalRegistry_->Find(host);
				if (!rt) return FallbackCatalog::Released(GrainLevel::kQueueClampFallbackId);
				std::lock_guard<std::mutex> g(rt->mutex);
				return rt->queueClampDecision;
			}
			FallbackCatalog::Decision RepeatGateOffDecision(const void* host = nullptr) const
			{
				const std::shared_ptr<TemporalRuntime> rt = temporalRegistry_->Find(host);
				if (!rt) return FallbackCatalog::Released(GrainLevel::kRepeatGateOffFallbackId);
				std::lock_guard<std::mutex> g(rt->mutex);
				return rt->repeatGateOffDecision;
			}
			std::string RepeatStatusLine(const void* host = nullptr) const
			{
				const std::shared_ptr<TemporalRuntime> rt = temporalRegistry_->Find(host);
				if (!rt) return std::string();
				std::lock_guard<std::mutex> g(rt->mutex);
				return rt->repeatStatusLine;
			}
			std::string RepeatDiagLine(const void* host = nullptr) const
			{
				const std::shared_ptr<TemporalRuntime> rt = temporalRegistry_->Find(host);
				if (!rt) return std::string();
				std::lock_guard<std::mutex> g(rt->mutex);
				return rt->repeatDiagLine;
			}
			std::string TierStatusLine(const void* host = nullptr) const
			{
				const std::shared_ptr<TemporalRuntime> rt = temporalRegistry_->Find(host);
				if (!rt) return std::string();
				std::lock_guard<std::mutex> g(rt->mutex);
				return rt->tierStatusLine;
			}
			std::string CtrlIWindowLine(const void* host = nullptr) const
			{
				const std::shared_ptr<TemporalRuntime> rt = temporalRegistry_->Find(host);
				if (!rt) return std::string();
				std::lock_guard<std::mutex> g(rt->mutex);
				return rt->ctrlIWindowLine;
			}
			std::string LastTemporalError(const void* host = nullptr) const
			{
				const std::shared_ptr<TemporalRuntime> rt = temporalRegistry_->Find(host);
				if (!rt) return std::string();
				std::lock_guard<std::mutex> g(rt->mutex);
				return rt->lastTemporalError;
			}
			// Records `host`'s source luma size and (re-)registers when the derived reserve changes. True = the P10g fill is
			// registered with the current reserve.
			bool Observe(const void* host, VpSkeleton::Dims luma, Skeleton::IExternalDemand* demand = nullptr)
			{
				std::lock_guard<std::mutex> g(mutex_);
				bool found = false;
				for (auto& h : hosts_)
				{
					if (h.host == host)
					{
						if (h.luma.width != luma.width || h.luma.height != luma.height)
						{
							h.luma = luma;
							h.bytes = ReserveBytes(luma);
						}
						found = true;
						break;
					}
				}
				if (!found && host != nullptr && hosts_.size() < kMaxHosts)
				{
					HostSize h;
					h.host = host;
					h.luma = luma;
					h.bytes = ReserveBytes(luma);
					hosts_.push_back(h);
				}
				return UpdateLocked(demand);
			}
			void Forget(const void* host, Skeleton::IExternalDemand* demand = nullptr)
			{
				hostCounters_->Forget(host);
				std::lock_guard<std::mutex> g(mutex_);
				for (size_t i = 0; i < hosts_.size(); ++i)
				{
					if (hosts_[i].host == host)
					{
						hosts_.erase(hosts_.begin() + std::ptrdiff_t(i));
						break;
					}
				}
				UpdateLocked(demand);
			}
			bool Registered() const { return registered_.load(std::memory_order_acquire); }
			uint64_t RegisteredReserveBytes() const
			{
				std::lock_guard<std::mutex> g(mutex_);
				return registered_.load(std::memory_order_acquire) ? reserve_ : uint64_t(0);
			}
			const Counters& Stats() const { return *counters_; }
		private:
			static constexpr size_t kMaxHosts = 16;   // the skeleton's renderer table (HostSlots)
			struct HostSize
			{
				const void* host = nullptr;
				VpSkeleton::Dims luma;
				uint64_t bytes = 0;        // ReserveBytes(luma)
			};
			bool UpdateLocked(Skeleton::IExternalDemand* demand)
			{
				uint64_t want = 0;
				for (const HostSize& h : hosts_)
				{
					if (h.bytes > want)
						want = h.bytes;
				}
				const bool ok = registered_.load(std::memory_order_acquire);
				const bool levelDone = (ok && want == reserve_) || want == tried_;
				if (want == 0)
				{
					// No live size: nothing is owed. Reset tried_ so a refused size is retried (and shown again) when it
					// returns (review-cb-p10g-r2 MUST-1); an active registration stays short-circuited on an exact match.
					levelProblem_.clear();
					tried_ = 0;
					return ok;
				}
				if (levelDone)
					return ok;
				if (demand == nullptr)
					demand = static_cast<Skeleton::IExternalDemand*>(Hub::ExtensionHub::Instance().Query(Skeleton::kExternalDemandQueryId));
				if (demand == nullptr)
				{
					// No skeleton yet: retried at the next Entrance, shown meanwhile (a size has been seen).
					levelProblem_ = "no skeleton to register with (the skeleton module is not registered yet); retried at the next frame";
					return ok;
				}
				tried_ = want;   // a refused registration is retried at the next size change, not every frame
				using R = VpSkeleton::SkeletonMemo::Registration;
				if (ok)
				{
					// POD2-M4: atomic ReplaceOwnerFill eliminates the unregistered gap between Unregister and Register;
					// a failed replace preserves the previous active registration and reports the failure visibly.
					const R r = demand->ReplaceOwnerFill(VpSkeleton::kP10gGrainLevel, VpSkeleton::AcquireForm::Gpu, kOwnerUnit, MakeOwnerFill(want, counters_, nullptr, temporalRegistry_, hostCounters_));
					if (r == R::Replaced || r == R::Registered)
					{
						reserve_ = want;
						levelProblem_.clear();
						return true;
					}
					levelProblem_ = "P10g owner fill " + RegistrationText(r) + " (reserve " + std::to_string(want) + " B; retried at the next size change)";
					return true;   // previous registration remains intact
				}
				const R r = demand->RegisterOwnerFill(VpSkeleton::kP10gGrainLevel, VpSkeleton::AcquireForm::Gpu, kOwnerUnit, MakeOwnerFill(want, counters_, nullptr, temporalRegistry_, hostCounters_));
				const bool now = r == R::Registered;
				reserve_ = now ? want : uint64_t(0);
				registered_.store(now, std::memory_order_release);
				levelProblem_ = now ? std::string()
					: "P10g owner fill " + RegistrationText(r) + " (reserve " + std::to_string(want) + " B; retried at the next size change)";
				return now;
			}
			mutable std::mutex mutex_;
			std::vector<HostSize> hosts_;
			std::shared_ptr<Counters> counters_;
			std::shared_ptr<HostCountersRegistry> hostCounters_;
			std::shared_ptr<TemporalHostRegistry> temporalRegistry_;
			uint64_t reserve_ = 0;
			uint64_t tried_ = 0;
			std::string levelProblem_;   // the P10g registration's missing state in words (empty = none); guarded by mutex_
			std::atomic<bool> registered_{ false };
		};

		// Start-up only (HubBootstrap), after the skeleton module and the P13 source planes; idempotent.
		inline void RegisterGrainLevelModule()
		{
			static bool registered = false;
			if (registered)
				return;
			registered = true;
			Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Hub::ISkeletonModule>(new GrainLevelModule()));
		}

		inline GrainLevelModule* FindGrainLevelModule()
		{
			return static_cast<GrainLevelModule*>(
				Hub::ExtensionHub::Instance().Query(GrainLevelModule::kQueryId));
		}
	}
}
