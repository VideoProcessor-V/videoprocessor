// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P1 GPU owner fill, matcher pyramid variant (BBP-B commit B2; plan lead18/coreplan-B-prereq-P2global-pyramid.md section (b)):
//   - BuildPyramidInto: THE one code copy of the matcher's half / pyramid law (today's MotionWarp::Downsample non-fade branch +
//     Pyramid), run through the caller's pass runner: the owner fill below, and the matcher's visible fallback
//     (row product.motion_warp, B3) in its own scratch textures.
//   - The OwnerFill of (kP1HalfLuma, Gpu): serves the variant { codeUnit 8, scale 1..6 } (P1GpuFill.h contract); every level
//     Acquires the level it is made from, so a level is never built twice per frame.
//   - P1GpuModule: registers that fill with the skeleton (reserve derived from the observed source luma size, like the edge map).
// Built without the precompiled header (libplacebo + VP-V headers only).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/input/source_analysis/lane/P1GpuFill.h>

#include <VP-V/core/AheadCeiling.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/VariantShape.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/core/hub/HostSlots.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>
#include <libplacebo/shaders/custom.h>

#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace VpFrameAnalysis
{
namespace P1Gpu
{
	namespace
	{
		// The matcher's former pass names (DejudderWarp.cpp Downsample / Pyramid), unchanged.
		const char* const kHalfPassName = "VideoProcessor de-judder: half-resolution luma";
		const char* const kPyramid1PassName = "VideoProcessor de-judder: luma pyramid 1/8";
		const char* const kPyramid2PassName = "VideoProcessor de-judder: luma pyramid 1/32";
	}

	bool BuildPyramidInto(const PyramidPassRunner& run, const pl_tex_t* luma, float codes, const pl_tex_t* half, const pl_tex_t* l1,
		const pl_tex_t* l2, int from, int levels)
	{
		if (!run)
			return false;
		if (from < 0)
		{
			// Today's Downsample (non-fade): luma -> half, x codes, 2x2 law, work group 16.
			if (luma == nullptr || half == nullptr)
				return false;
			PyramidPass pass;
			pass.description = kHalfPassName;
			pass.header = VpUnit::HalfLuma::Glsl();
			pass.body = &MatcherHalfBody();
			pass.src = luma;
			pass.dst = half;
			pass.hasCodes = true;
			pass.codes = codes;
			pass.width = int(reinterpret_cast<pl_tex>(half)->params.w);
			pass.height = int(reinterpret_cast<pl_tex>(half)->params.h);
			pass.group = 16;
			if (!run(pass))
				return false;
			from = 0;
		}
		// Today's Pyramid(half, l1, l2, from, levels): the 4x4 law, work group 8, each level from the level above.
		if (from < 1 && levels >= 1)
		{
			if (half == nullptr || l1 == nullptr)
				return false;
			PyramidPass pass;
			pass.description = kPyramid1PassName;
			pass.body = &MatcherPyramidLevelBody();
			pass.src = half;
			pass.dst = l1;
			pass.width = int(reinterpret_cast<pl_tex>(l1)->params.w);
			pass.height = int(reinterpret_cast<pl_tex>(l1)->params.h);
			pass.group = 8;
			if (!run(pass))
				return false;
		}
		if (from < 2 && levels >= 2)
		{
			if (l1 == nullptr || l2 == nullptr)
				return false;
			PyramidPass pass;
			pass.description = kPyramid2PassName;
			pass.body = &MatcherPyramidLevelBody();
			pass.src = l1;
			pass.dst = l2;
			pass.width = int(reinterpret_cast<pl_tex>(l2)->params.w);
			pass.height = int(reinterpret_cast<pl_tex>(l2)->params.h);
			pass.group = 8;
			if (!run(pass))
				return false;
		}
		return true;
	}

	namespace
	{
		// One pass through libplacebo's dispatch (the matcher's Dispatch, without its test-only timing): descriptors `src`
		// (sampled, nearest, clamp) and `dst` (storage, write-only), the `codes` uniform on a 2x2 pass, one work group per
		// group x group dst texels. `why` names a failure. The dispatch is the fill context's, taken here from `req` (the owner-fill
		// dispatch provenance rule, PrivateTextureScanTests::OwnerFillsTakeNoPrivateGpu): never handed on as a pl_dispatch.
		bool DispatchPass(const VpSkeleton::OwnerFillRequest& req, const PyramidPass& p, std::string& why)
		{
			const pl_dispatch dispatch = static_cast<pl_dispatch>(req.gpu->Dispatch());
			pl_shader_desc desc[2]{};
			desc[0].desc.name = "src";
			desc[0].desc.type = PL_DESC_SAMPLED_TEX;
			desc[0].binding.object = reinterpret_cast<pl_tex>(p.src);
			desc[0].binding.address_mode = PL_TEX_ADDRESS_CLAMP;
			desc[0].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
			desc[1].desc.name = "dst";
			desc[1].desc.type = PL_DESC_STORAGE_IMG;
			desc[1].desc.access = PL_DESC_ACCESS_WRITEONLY;
			desc[1].binding.object = reinterpret_cast<pl_tex>(p.dst);
			float codes = p.codes;
			const pl_shader_var vars[1] = { { pl_var_float("codes"), &codes, true } };
			pl_custom_shader custom{};
			custom.description = p.description;
			custom.header = p.header.empty() ? nullptr : p.header.c_str();
			custom.body = p.body != nullptr ? p.body->c_str() : nullptr;
			custom.input = PL_SHADER_SIG_NONE;
			custom.output = PL_SHADER_SIG_NONE;
			custom.descriptors = desc;
			custom.num_descriptors = 2;
			custom.variables = vars;
			custom.num_variables = p.hasCodes ? 1 : 0;
			custom.compute = true;
			custom.compute_group_size[0] = p.group;
			custom.compute_group_size[1] = p.group;
			pl_shader sh = pl_dispatch_begin(dispatch);
			if (!sh)
			{
				why = std::string("dispatch begin failed: ") + p.description;
				return false;
			}
			if (!pl_shader_custom(sh, &custom))
			{
				pl_dispatch_abort(dispatch, &sh);
				why = std::string("shader rejected: ") + p.description;
				return false;
			}
			pl_dispatch_compute_params compute{};
			compute.shader = &sh;
			compute.dispatch_size[0] = (p.width + p.group - 1) / p.group;
			compute.dispatch_size[1] = (p.height + p.group - 1) / p.group;
			compute.dispatch_size[2] = 1;
			if (!pl_dispatch_compute(dispatch, &compute))
			{
				why = std::string("dispatch failed: ") + p.description;
				return false;
			}
			return true;
		}

		// Levels 3 and 4 are the first 4x4 step (half -> 1/8, or 1/4 -> 1/16); 5 and 6 the second (1/8 -> 1/32, 1/16 -> 1/64).
		// The lowRes inner's levels 2 / 4 / 6 keep the outer's pass names, as today.
		bool IsFirstFourByFourStep(uint8_t level) { return level == 3 || level == 4; }

		// GF-P1 MUST-2 (GV AMEND of Gemini's two blocks): reserveBytes is the per-frame WORKING SET (levels 1..6 of the largest
		// luma, lowRes included), the figure AheadNeedLocked multiplies by 1 + back + depth; reserveFor is the exact size of the
		// asked level, so a level-6 fill reserves level 6, not level 1, and the levels one frame holds fit the grant.
		VpSkeleton::OwnerFill MakeP1GpuOwnerFill(VpSkeleton::Dims maxLuma, uint16_t aheadDepth)
		{
			VpSkeleton::OwnerFill f;
			f.variantAxes = OwnerVariantAxes();
			f.defaults = VpSkeleton::VariantKey();   // stage 0, every axis default: codeUnit / scale stay in the canonical key
			f.reserveBytes = MatcherPyramidReserveBytes(maxLuma);
			f.reserveFor = [maxLuma](const VpSkeleton::VariantKey& v) {
				return MatcherPyramidLevel(v) == 0 ? uint64_t(0)
					: VpSkeleton::VariantReserveBytes(v, maxLuma, 1, MatcherStorageFormat());
			};
			f.pixelData = false;   // analysis data (block-match codes), never pixels: OD:670 (d), the R16F matcher variant
			f.keepFrames = 1;      // A = frame n - 1 stays readable while n renders (SkeletonAcquire.h keepFrames)
			f.historyFrames = 1;
			f.jobClass = VpSkeleton::JobClass::Core;
			// GF-P1 MUST-1: while the matcher is an ACTIVE consumer, its structural read ahead (kMatcherStructuralAhead: the render
			// pair B = N + 1 and the EstimateAhead pair C = N + 2) is declared here, so the memo-wide window (DeriveMemoWindow's
			// kAheadNeed term) computes aheadCompute >= 2 (bounded by the queue ahead) and neither is refused NotPlannedAhead; beyond
			// the queue NotQueued stays the honest answer, and the P13 views need no exemption. With no active matcher the module
			// registers 0 (owner OD 2026-11-14: ahead cap 6, derived from active consumers; 0 with none active).
			f.aheadDepth = aheadDepth;
			f.fill = [](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& memo, VpSkeleton::OwnerFillOutput& out) {
				if (req.gpu == nullptr || req.gpu->Gpu() == nullptr || req.gpu->Dispatch() == nullptr)
				{
					out.declineReason = "p1_gpu: no GPU context";
					return false;
				}
				const uint8_t level = MatcherPyramidLevel(req.variant);
				MatcherLevelLaw law;
				if (level == 0 || !MatcherLevelLawOf(level, &law))
				{
					out.declineReason = "p1_gpu: only the matcher pyramid variant (codeUnit 8, scale 1..6) is served";
					return false;
				}
				// The source luma (P13): its size is `full` for every level (levels count halvings of the source), its plane set
				// carries the range for the range codes.
				// The offer table first (no memo entry): an Acquire of a seq not offered yet would cache its decline for the whole
				// render frame and refuse the later Entrance offer of that seq to every P13 reader of the frame.
				if (!Vpv::Capture::SourcePlanes::Find(req.host, req.seq))
				{
					out.retryableDecline = true;
					out.declineReason = "p1_gpu: source luma not offered this frame";
					return false;
				}
				const VpSkeleton::AcquireResult src = memo.Acquire(VpSkeleton::kP13SourceRing, req.seq, VpSkeleton::AcquireForm::Gpu);
				if (!src.Ok() || !src.gpu.Valid() || src.gpu.resource == nullptr)
				{
					out.declineReason = "p1_gpu: no source luma view";
					return false;
				}
				const pl_tex lumaTex = static_cast<pl_tex>(src.gpu.resource);
				VpSkeleton::Dims full;
				full.width = uint32_t(lumaTex->params.w);
				full.height = uint32_t(lumaTex->params.h);
				pl_tex inTex = lumaTex;
				VpSkeleton::AcquireResult inLevel;   // keeps the level above alive while this one is made
				if (law.input != 0)
				{
					inLevel = memo.Acquire(VpSkeleton::kP1HalfLuma, req.seq, VpSkeleton::AcquireForm::Gpu, MatcherPyramidKey(law.input));
					if (!inLevel.Ok() || !inLevel.gpu.Valid() || inLevel.gpu.resource == nullptr)
					{
						out.declineReason = "p1_gpu: the level above is unavailable";
						return false;
					}
					inTex = static_cast<pl_tex>(inLevel.gpu.resource);
				}
				bool fullRange = false;
				if (law.rangeCodes)
				{
					const Vpv::Capture::SourcePlaneSet* facts = Vpv::Capture::SourcePlanes::FactsOf(src);
					if (facts == nullptr)
					{
						out.declineReason = "p1_gpu: no source range facts";
						return false;
					}
					fullRange = facts->fullRange;
				}
				VpSkeleton::TexShape shape;
				if (!VpSkeleton::VariantTexShape(req.variant, full, 1, MatcherStorageFormat(), &shape))
				{
					out.declineReason = "p1_gpu: no texture shape for this level";
					return false;
				}
				std::string why;
				if (!req.gpu->Allocate(shape, out.gpu, why))
				{
					out.declineReason = "p1_gpu: " + why;
					return false;
				}
				const pl_tex dst = static_cast<pl_tex>(out.gpu.resource);
				std::string passError;
				const PyramidPassRunner run = [&](const PyramidPass& p) { return DispatchPass(req, p, passError); };
				bool ok;
				if (law.twoByTwo)
				{
					// Level 1: luma -> half x range codes; level 2: half -> 1/4, codes 1 (the lowRes inner's lumaInCodes law).
					ok = BuildPyramidInto(run, reinterpret_cast<const pl_tex_t*>(inTex), MatcherCodes(!law.rangeCodes, fullRange),
						reinterpret_cast<const pl_tex_t*>(dst), nullptr, nullptr, -1, 0);
				}
				else if (IsFirstFourByFourStep(level))
				{
					ok = BuildPyramidInto(run, nullptr, 0.0f, reinterpret_cast<const pl_tex_t*>(inTex), reinterpret_cast<const pl_tex_t*>(dst),
						nullptr, 0, 1);
				}
				else
				{
					ok = BuildPyramidInto(run, nullptr, 0.0f, nullptr, reinterpret_cast<const pl_tex_t*>(inTex),
						reinterpret_cast<const pl_tex_t*>(dst), 1, 2);
				}
				if (!ok)
				{
					out.declineReason = "p1_gpu: " + (passError.empty() ? std::string("a pyramid pass failed") : passError);
					return false;
				}
				return true;
			};
			return f;
		}
	}

	uint64_t MatcherPyramidReserveBytes(const VpSkeleton::Dims& luma)
	{
		if (luma.width == 0 || luma.height == 0)
			return 0;
		uint64_t total = 0;
		for (uint8_t lv = 1; lv <= 6; ++lv)
			total += VpSkeleton::VariantReserveBytes(MatcherPyramidKey(lv), luma, 1, MatcherStorageFormat());
		return total;
	}

	VpSkeleton::OwnerFill MatcherPyramidOwnerFill(const VpSkeleton::Dims& maxLuma, uint16_t aheadDepth)
	{
		return MakeP1GpuOwnerFill(maxLuma, aheadDepth);
	}
}
}

namespace Vpv
{
	namespace FrameAnalysis
	{
		namespace RE = RendererExtension;
		static constexpr const char* kP1GpuUnit = "input/source_analysis/lane";   // the catalog's kP1HalfLuma owner (ProductCatalog.h)

		// Registers the (kP1HalfLuma, Gpu) fill with the skeleton found by the hub. The reserve is DERIVED (rule 6) from the
		// LARGEST source luma size over the live hosts, observed at Entrance: the fill is sized from that luma (GF-P1 MUST-2: the
		// per-frame working set of levels 1..6 as reserveBytes, the asked level's exact size as reserveFor). Registered on the first size and re-registered only when
		// that largest size changes (like EdgeMapModule); a host is forgotten at GpuReleased / Shutdown. Nothing is registered
		// before a size is known (an Acquire then is a visible NoOwnerFill). Cost per frame: one short lock and a lookup.
		// S2 PROD-H2: lifetime-safe shared state (matching P1CpuFill S1-M3) + atomic ReplaceOwnerFill (S1-H2)
		// so NoteP1GpuSourceLuma can never UAF during teardown and resolution changes never open a NoOwnerFill window.
		class P1GpuState
		{
		public:
			void Shutdown()
			{
				shutdown_.store(true, std::memory_order_release);
				std::lock_guard<std::mutex> g(mutex_);
				hosts_.clear();
			}
			bool Observe(const void* host, VpSkeleton::Dims luma, Skeleton::IExternalDemand* demand = nullptr, bool matcherOffer = false)
			{
				if (shutdown_.load(std::memory_order_acquire))
					return false;
				std::lock_guard<std::mutex> g(mutex_);
				if (shutdown_.load(std::memory_order_acquire))
					return false;
				HostSize* known = nullptr;
				for (auto& h : hosts_)
				{
					if (h.host == host)
					{
						if (!matcherOffer && (h.luma.width != luma.width || h.luma.height != luma.height))
						{
							h.luma = luma;
							h.bytes = ReserveFor(luma);
						}
						known = &h;
						break;
					}
				}
				if (known == nullptr && host != nullptr && hosts_.size() < kMaxHosts)
				{
					HostSize h;
					h.host = host;
					h.luma = luma;
					h.bytes = ReserveFor(luma);
					hosts_.push_back(h);
					known = &hosts_.back();
				}
				if (known != nullptr)
				{
					if (matcherOffer)
					{
						known->offered = true;
						known->lastOfferAt = known->entrances;
					}
					else
					{
						++known->entrances;
					}
				}
				return UpdateLocked(demand);
			}
			void Forget(const void* host, Skeleton::IExternalDemand* demand = nullptr)
			{
				std::lock_guard<std::mutex> g(mutex_);
				for (size_t i = 0; i < hosts_.size(); ++i)
				{
					if (hosts_[i].host == host)
					{
						hosts_.erase(hosts_.begin() + std::ptrdiff_t(i));
						break;
					}
				}
				if (!shutdown_.load(std::memory_order_acquire))
					UpdateLocked(demand);
			}
			bool Registered() const { return registered_.load(std::memory_order_acquire); }
		private:
			static constexpr size_t kMaxHosts = 16;   // the skeleton's renderer table (HostSlots)
			struct HostSize
			{
				const void* host = nullptr;
				VpSkeleton::Dims luma;
				uint64_t bytes = 0;
				uint64_t entrances = 0;
				uint64_t lastOfferAt = 0;
				bool offered = false;
				bool MatcherActive() const { return offered && entrances >= lastOfferAt && entrances - lastOfferAt <= uint64_t(VpSkeleton::kAheadCeiling); }
			};
			static uint64_t ReserveFor(VpSkeleton::Dims luma) { return VpFrameAnalysis::P1Gpu::MatcherPyramidReserveBytes(luma); }
			bool UpdateLocked(Skeleton::IExternalDemand* demand)
			{
				VpSkeleton::Dims maxLuma;
				bool matcherActive = false;
				for (const HostSize& h : hosts_)
				{
					matcherActive = matcherActive || h.MatcherActive();
					if (h.bytes == 0)
						continue;
					if (h.luma.width > maxLuma.width)
						maxLuma.width = h.luma.width;
					if (h.luma.height > maxLuma.height)
						maxLuma.height = h.luma.height;
				}
				const uint64_t want = ReserveFor(maxLuma);
				const uint16_t depth = matcherActive ? VpFrameAnalysis::P1Gpu::kMatcherStructuralAhead : uint16_t(0);
				const bool ok = registered_.load(std::memory_order_acquire);
				if (want == 0)
				{
					if (!ok)
						return false;
					if (demand == nullptr)
						demand = static_cast<Skeleton::IExternalDemand*>(Hub::ExtensionHub::Instance().Query(Skeleton::kExternalDemandQueryId));
					if (demand != nullptr && demand->UnregisterOwnerFill(VpSkeleton::kP1HalfLuma, VpSkeleton::AcquireForm::Gpu, kP1GpuUnit))
					{
						reserve_ = uint64_t(0);
						tried_ = uint64_t(0);
						depth_ = uint16_t(0);
						triedDepth_ = uint16_t(0);
						registered_.store(false, std::memory_order_release);
					}
					return registered_.load(std::memory_order_acquire);
				}
				if ((ok && want == reserve_ && depth == depth_) || (want == tried_ && depth == triedDepth_))
					return ok;
				if (demand == nullptr)
					demand = static_cast<Skeleton::IExternalDemand*>(Hub::ExtensionHub::Instance().Query(Skeleton::kExternalDemandQueryId));
				if (demand == nullptr)
					return ok;   // no skeleton yet: retried at the next Entrance
				tried_ = want;   // a refused registration is retried at the next size or activity change, not every frame
				triedDepth_ = depth;
				// S2 PROD-H2 (S1-H2): atomic in-place ReplaceOwnerFill when already registered (zero NoOwnerFill gap).
				const VpSkeleton::SkeletonMemo::Registration r = ok
					? demand->ReplaceOwnerFill(VpSkeleton::kP1HalfLuma, VpSkeleton::AcquireForm::Gpu, kP1GpuUnit,
						VpFrameAnalysis::P1Gpu::MakeP1GpuOwnerFill(maxLuma, depth))
					: demand->RegisterOwnerFill(VpSkeleton::kP1HalfLuma, VpSkeleton::AcquireForm::Gpu, kP1GpuUnit,
						VpFrameAnalysis::P1Gpu::MakeP1GpuOwnerFill(maxLuma, depth));
				const bool now = r == VpSkeleton::SkeletonMemo::Registration::Registered
					|| r == VpSkeleton::SkeletonMemo::Registration::Replaced;
				if (now)
				{
					reserve_ = want;
					depth_ = depth;
					registered_.store(true, std::memory_order_release);
				}
				else if (!ok)
				{
					reserve_ = uint64_t(0);
					depth_ = uint16_t(0);
					registered_.store(false, std::memory_order_release);
				}
				return registered_.load(std::memory_order_acquire);
			}
			std::atomic<bool> shutdown_{ false };
			mutable std::mutex mutex_;
			std::vector<HostSize> hosts_;
			uint64_t reserve_ = 0;
			uint64_t tried_ = 0;
			uint16_t depth_ = 0;        // the registered fill's declared ahead depth
			uint16_t triedDepth_ = 0;   // the depth of the last registration tried
			std::atomic<bool> registered_{ false };
		};

		struct P1GpuSlot
		{
			std::mutex mutex;
			std::shared_ptr<P1GpuState> active;
		};

		P1GpuSlot& GlobalP1GpuSlot()
		{
			static P1GpuSlot slot;
			return slot;
		}

		std::shared_ptr<P1GpuState> SnapshotP1GpuState()
		{
			std::lock_guard<std::mutex> lock(GlobalP1GpuSlot().mutex);
			return GlobalP1GpuSlot().active;
		}

		class P1GpuModule : public Hub::ISkeletonModule
		{
		public:
			explicit P1GpuModule(std::shared_ptr<P1GpuState> state) : state_(std::move(state)) {}
			~P1GpuModule() override
			{
				{
					std::lock_guard<std::mutex> lock(GlobalP1GpuSlot().mutex);
					if (GlobalP1GpuSlot().active == state_)
						GlobalP1GpuSlot().active.reset();
				}
				if (state_)
					state_->Shutdown();
			}
			const char* Name() const override { return "input.source_analysis.p1_gpu"; }
			void OnLifecycle(RE::LifecycleFacts& f) override
			{
				if (f.host && state_ && (f.kind == RE::Lifecycle::GpuReleased || f.kind == RE::Lifecycle::Shutdown
					|| (f.kind == RE::Lifecycle::SettingsApplied && f.code != 0)))
					state_->Forget(f.host);
			}
			bool OnFrame(RE::FrameContext& c) override
			{
				if (c.phase != RE::FramePhase::Entrance || c.image == nullptr || c.image->num_planes < 1
					|| c.image->planes[0].texture == nullptr || !state_
					|| Hub::ExtensionHub::Instance().OriginalPathway(c.host))
					return false;
				VpSkeleton::Dims luma;
				luma.width = uint32_t(c.image->planes[0].texture->params.w);
				luma.height = uint32_t(c.image->planes[0].texture->params.h);
				state_->Observe(c.host, luma);
				return false;
			}
		private:
			std::shared_ptr<P1GpuState> state_;
		};

		// Start-up only (HubBootstrap), after the skeleton module; idempotent while the hub holds the module. After a hub reset
		// (ResetModulesForTesting destroys it and the destructor clears the slot) it registers a fresh one.
		void RegisterP1GpuModule()
		{
			std::shared_ptr<P1GpuState> state = std::make_shared<P1GpuState>();
			{
				std::lock_guard<std::mutex> lock(GlobalP1GpuSlot().mutex);
				if (GlobalP1GpuSlot().active != nullptr)
					return;
				GlobalP1GpuSlot().active = state;
			}
			Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Hub::ISkeletonModule>(new P1GpuModule(std::move(state))));
		}

		void NoteP1GpuSourceLuma(const void* host, uint32_t width, uint32_t height)
		{
			const std::shared_ptr<P1GpuState> state = SnapshotP1GpuState();
			if (!state || host == nullptr || width == 0 || height == 0
				|| Hub::ExtensionHub::Instance().OriginalPathway(host))
				return;
			VpSkeleton::Dims luma;
			luma.width = width;
			luma.height = height;
			state->Observe(host, luma, nullptr, true);
		}
	}
}
