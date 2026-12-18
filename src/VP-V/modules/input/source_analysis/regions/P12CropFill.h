// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// input.source_analysis/regions: the CROP variant of kP12LightLevel (E3b-2) and, since CF-D A, its FULL-PLANE sized key (P12VariantFor(w, h)
// with no rect: the same kernel with the whole-plane rect, answering a reader when no lane slot does; the default key stays the lane's).
// An owner fill computed from the P11 product of the SAME
// rect (regions/P11CropFill.h: it Acquires it through the memo, checks its stamp and reads its terms 0 / 3 / 4). The LAW is the lane's:
// LightLevelKernel::RunCrop runs the lane's own P12 shader text (LightLevelKernel::HeaderGlsl / BodyGlsl, through the one RunPass the
// lane's Step also uses) with the lane's LUT, stand-ins and display context; this file holds no second copy of the law. The grids are
// rect-anchored like P11's (ceil(rectW / B) x ceil(rectH / B), origin rect.x0 / y0) and the window sigma comes from the rect's height.
//
// Per-rect one-pole state (the lane's m_history is never touched): the owner keeps the previous crop product of the host (its rect, frame
// and a keep-alive of its grid). The pole continues only for the same rect on the next frame; a rect change or a frame gap RESETS it and the
// reset is shown on the Fallbacks status lines ("p12_crop_smoothing_reset: ..."), never silent. The first frame of a rect is a start, not a reset.
// Product: P12CropProduct (the stamp = the rect, the block edge, the grid, the rgba32f grid J_surround / J_local / V / conf). Readers MUST
// compare `rect` with the rect they asked for (P12CropMatches). Visible limits on `note`: terms 3 zw / 4 z of the P11 crop input use the
// default display facts (P11CropFill.h), the frame-level fallback value of blocks with no picture support is 0 (every crop block is inside the
// picture; confidence 0 there).

#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuLightKernel.h>
#include <VP-V/modules/input/source_analysis/regions/P11CropFill.h>

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace Vpv
{
	namespace Regions
	{
		static constexpr const char* kP12CropUnit = "input/source_analysis/light_level";   // the catalog's kP12 owner (ProductCatalog.h)

		struct P12CropProduct
		{
			GrainSplit::Gpu::ActiveRect rect;   // the stamp: the rect this product was made for (plane pixels)
			int block = 0;                      // the block edge B
			int gw = 0, gh = 0;                 // the rect-anchored grid
			pl_tex light = nullptr;             // rgba32f gw x gh: (J_surround, J_local, V, conf), the lane's P12 layout
			bool smoothed = false;              // true when the one-pole continued from the previous frame of this rect
			std::string note;                   // the visible limits of this product (never empty)
		};

		inline const P12CropProduct* P12CropOf(const VpSkeleton::AcquireResult& r)
		{
			return r.Ok() && r.gpu.resource != nullptr ? static_cast<const P12CropProduct*>(r.gpu.resource) : nullptr;
		}
		inline bool P12CropMatches(const P12CropProduct& p, const GrainSplit::Gpu::ActiveRect& want)
		{
			return p.rect.x0 == want.x0 && p.rect.y0 == want.y0 && p.rect.x1 == want.x1 && p.rect.y1 == want.y1 && p.gw > 0 && p.gh > 0
				&& p.light != nullptr;
		}

		namespace P12CropDetail
		{
			// The reserve of a sized variant (crop or full plane): the one rgba32f grid (the P11 product it reads is reserved by its own owner).
			inline uint64_t ReserveFor(const VpSkeleton::VariantKey& v)
			{
				if (v.width == 0 || v.height == 0 || v.plane != 0)
					return 0;
				const GrainSplit::Gpu::ActiveRect r = P11CropDetail::RectOfSizedKey(v, int(v.width), int(v.height));
				const int B = RegionEvidence::BlockSizeFor(int(v.height));
				return uint64_t(P11CropDetail::CellsOf(r.x1 - r.x0, B)) * uint64_t(P11CropDetail::CellsOf(r.y1 - r.y0, B)) * 16u;
			}

			struct Held
			{
				P12CropProduct product;
				std::shared_ptr<void> gridKeep;   // the grid texture
				std::shared_ptr<void> inputKeep;  // the P11 crop product the pass read (pinned while this one is alive)
			};

			struct PoleStream
			{
				bool active = false;
				GrainSplit::Gpu::ActiveRect rect;
				uint64_t seq = 0;
				uint64_t epoch = 0;
				uint8_t stage = 0;
				std::shared_ptr<Held> prev;
				const void* gpu = nullptr;
			};

			// One host's one-pole state (up to kMaxStreams concurrent same-frame rect/stage streams) and the visible reset reason.
			struct HostState
			{
				static constexpr size_t kMaxStreams = 4;
				bool have = false;
				GrainSplit::Gpu::ActiveRect rect;
				uint64_t seq = 0;
				uint64_t epoch = 0;  // discontinuity epoch of `prev` (memo.Epoch()); a new epoch never continues the pole
				uint8_t stage = 0;   // the planes' stage `prev` was measured on (0 = source, StageAfter(scaling.rebase)); another stage never continues the pole
				std::shared_ptr<Held> prev;
				const void* gpu = nullptr;   // the device `prev` was made on (a different device never continues the pole)
				PoleStream streams[kMaxStreams];
				std::string resetWhy;   // non-empty while the last frame RESET the pole for a reason (cleared when it continues)
				uint64_t resets = 0;
				uint64_t lastResetSeq = 0;
				bool haveLastResetSeq = false;
			};
			inline std::mutex& StateMutex() { static std::mutex m; return m; }
			inline std::map<const void*, HostState>& States() { static std::map<const void*, HostState> s; return s; }

			inline bool SameRect(const GrainSplit::Gpu::ActiveRect& a, const GrainSplit::Gpu::ActiveRect& b)
			{
				return a.x0 == b.x0 && a.y0 == b.y0 && a.x1 == b.x1 && a.y1 == b.y1;
			}

			inline bool Decline(VpSkeleton::OwnerFillOutput& out, const std::string& why)
			{
				out.declineReason = "P12 crop: " + why;
				return false;
			}

			inline bool Fill(const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& memo, VpSkeleton::OwnerFillOutput& out)
			{
				const VpSkeleton::VariantKey& v = req.variant;
				if (req.gpu == nullptr || req.gpu->Gpu() == nullptr || req.gpu->Dispatch() == nullptr)
					return Decline(out, "no GPU context");
				if ((v.Axes() & ~(VpSkeleton::VariantKey::kAxisCrop | VpSkeleton::VariantKey::kAxisSize | VpSkeleton::VariantKey::kAxisStage)) != 0u
					|| v.width == 0 || v.height == 0 || v.plane != 0)
					return Decline(out, "only a sized variant of the luma plane (size, with or without a crop, at stage 0 or after scaling.rebase) "
						"is served; the lane slot serves the default");
				const int w = int(v.width), h = int(v.height);
				const GrainSplit::Gpu::ActiveRect rect = P11CropDetail::RectOfSizedKey(v, w, h);
				Skeleton::IExternalDemand* demand =
					static_cast<Skeleton::IExternalDemand*>(Hub::ExtensionHub::Instance().Query(Skeleton::kExternalDemandQueryId));
				VpLaneProducts::LightLevelKernel* kernel = demand != nullptr ? demand->LightLevelKernelOf(req.host) : nullptr;
				if (kernel == nullptr)
					return Decline(out, "the host has no lane light level kernel (the law, LUT and display context live there)");

				const VpSkeleton::AcquireResult in11 = memo.Acquire(VpSkeleton::kP11RegionBlockStats, req.seq, VpSkeleton::AcquireForm::Gpu,
					P11VariantFor(w, h, rect, v.stage));   // the P11 product of the same stage (the re-based planes' own, CF-D D2)
				const P11CropProduct* cp = P11CropOf(in11);
				if (!in11.Ok() || cp == nullptr)
				{
					const std::string detail = memo.LastFallbackCause(VpSkeleton::kP11RegionBlockStats);
					return Decline(out, std::string("the P11 crop product is unavailable (") + VpSkeleton::Token(in11.cause)
						+ (detail.empty() ? ")" : ": " + detail + ")"));
				}
				if (!P11CropMatches(*cp, rect) || cp->terms[0] == nullptr || cp->terms[3] == nullptr || cp->terms[4] == nullptr)
					return Decline(out, "the P11 crop product is not for this rect or has no grids");

				const std::shared_ptr<Held> held = std::make_shared<Held>();
				VpSkeleton::TexShape grid;
				grid.w = uint32_t(cp->gw);
				grid.h = uint32_t(cp->gh);
				grid.fmt = VpSkeleton::TexFormat::RGBA32F;
				VpSkeleton::GpuMemoHandle tex;
				std::string why;
				if (!req.gpu->Allocate(grid, tex, why))
					return Decline(out, why);
				held->product.light = static_cast<pl_tex>(tex.resource);
				held->gridKeep = tex.keepAlive;
				held->inputKeep = in11.gpu.keepAlive;

				// The per-(rect, stage) one-pole: continue only for the same rect, epoch, stage, device, and next frame.
				// Up to kMaxStreams concurrent variants within the same frame `req.seq` (e.g. stage 0 + RebasedStage, or full + crop)
				// maintain independent poles without resetting each other, while sequential frame-to-frame rect/stage/device/epoch/gap
				// transitions reset visibly on the Fallbacks status lines.
				std::shared_ptr<Held> prev;
				std::string resetWhy;
				size_t targetSlot = 0;
				bool clearAllSlots = false;
				const void* const gpuKey = static_cast<const void*>(req.gpu->Gpu());
				const uint64_t memoEpoch = memo.Epoch();
				{
					std::lock_guard<std::mutex> g(StateMutex());
					HostState& st = States()[req.host];
					bool anyActive = false;
					for (size_t i = 0; i < HostState::kMaxStreams; ++i)
						if (st.streams[i].active)
							anyActive = true;
					if (!anyActive && st.have)
					{
						st.streams[0].active = true;
						st.streams[0].rect = st.rect;
						st.streams[0].seq = st.seq;
						st.streams[0].epoch = st.epoch;
						st.streams[0].stage = st.stage;
						st.streams[0].prev = st.prev;
						st.streams[0].gpu = st.gpu;
						anyActive = true;
					}
					bool badEpoch = false, badGpu = false;
					for (size_t i = 0; i < HostState::kMaxStreams; ++i)
					{
						if (!st.streams[i].active)
							continue;
						if (st.streams[i].epoch != memoEpoch)
							badEpoch = true;
						if (st.streams[i].gpu != gpuKey)
							badGpu = true;
					}
					if (badEpoch)
					{
						resetWhy = "discontinuity epoch changed; the surround restarts unsmoothed";
						clearAllSlots = true;
						targetSlot = 0;
					}
					else if (badGpu)
					{
						resetWhy = "the GPU device changed; the surround restarts unsmoothed";
						clearAllSlots = true;
						targetSlot = 0;
					}
					else if (!anyActive)
					{
						targetSlot = 0;
					}
					else
					{
						int matchIdx = -1;
						bool hasSameSeq = false;
						int priorSameStage = -1;
						int firstActive = -1;
						for (size_t i = 0; i < HostState::kMaxStreams; ++i)
						{
							const PoleStream& s = st.streams[i];
							if (!s.active)
								continue;
							if (firstActive < 0)
								firstActive = static_cast<int>(i);
							if (s.seq == req.seq)
								hasSameSeq = true;
							if (SameRect(s.rect, rect) && s.stage == v.stage && matchIdx < 0)
								matchIdx = static_cast<int>(i);
							if (s.seq != req.seq && s.stage == v.stage && priorSameStage < 0)
								priorSameStage = static_cast<int>(i);
						}
						if (matchIdx >= 0)
						{
							const PoleStream& s = st.streams[size_t(matchIdx)];
							targetSlot = static_cast<size_t>(matchIdx);
							if (s.seq + 1 != req.seq)
								resetWhy = "frame gap (last frame " + std::to_string(s.seq) + ", now " + std::to_string(req.seq)
									+ "); the surround restarts unsmoothed";
							else if (s.prev && s.prev->product.light != nullptr && s.prev->product.gw == cp->gw
								&& s.prev->product.gh == cp->gh)
								prev = s.prev;
						}
						else if (priorSameStage >= 0)
						{
							const PoleStream& ref = st.streams[size_t(priorSameStage)];
							targetSlot = static_cast<size_t>(priorSameStage);
							if (!SameRect(ref.rect, rect))
								resetWhy = "the active rect changed; the surround restarts unsmoothed for the new rect";
							else if (ref.seq + 1 != req.seq)
								resetWhy = "frame gap (last frame " + std::to_string(ref.seq) + ", now " + std::to_string(req.seq)
									+ "); the surround restarts unsmoothed";
						}
						else if (!hasSameSeq && firstActive >= 0)
						{
							const PoleStream& ref = st.streams[size_t(firstActive)];
							clearAllSlots = true;
							targetSlot = 0;
							if (!SameRect(ref.rect, rect))
								resetWhy = "the active rect changed; the surround restarts unsmoothed for the new rect";
							else if (ref.stage != v.stage)
								resetWhy = "the plane stage changed; the surround restarts unsmoothed";
							else if (ref.seq + 1 != req.seq)
								resetWhy = "frame gap (last frame " + std::to_string(ref.seq) + ", now " + std::to_string(req.seq)
									+ "); the surround restarts unsmoothed";
						}
						else
						{
							// Concurrent multi-variant in the same frame `req.seq`: allocate a free or oldest non-current slot.
							int freeIdx = -1;
							int oldestNonCur = -1;
							for (size_t i = 0; i < HostState::kMaxStreams; ++i)
							{
								if (!st.streams[i].active)
								{
									freeIdx = static_cast<int>(i);
									break;
								}
								if (st.streams[i].seq != req.seq
									&& (oldestNonCur < 0 || st.streams[i].seq < st.streams[size_t(oldestNonCur)].seq))
									oldestNonCur = static_cast<int>(i);
							}
							targetSlot = freeIdx >= 0 ? static_cast<size_t>(freeIdx)
								: (oldestNonCur >= 0 ? static_cast<size_t>(oldestNonCur) : size_t(0));
						}
					}
				}
				VpLaneProducts::LightLevelKernel::CropRun run;
				run.dispatch = static_cast<pl_dispatch>(req.gpu->Dispatch());
				run.rectW = rect.x1 - rect.x0;
				run.rectH = rect.y1 - rect.y0;
				run.B = cp->block;
				run.gw = cp->gw;
				run.gh = cp->gh;
				run.s0 = cp->terms[0];
				run.s3 = cp->terms[3];
				run.s4 = cp->terms[4];
				run.prev = prev ? prev->product.light : nullptr;
				run.out = held->product.light;
				if (!kernel->RunCrop(req.gpu->Gpu(), run, why))
					return Decline(out, why);

				held->product.rect = rect;
				held->product.block = cp->block;
				held->product.gw = cp->gw;
				held->product.gh = cp->gh;
				held->product.smoothed = prev != nullptr;
				held->product.note = std::string(prev ? "one-pole continued from this rect's previous frame" : "one-pole started (first frame of this rect)")
					+ "; default display facts in the P11 crop terms 3 zw / 4 z; no frame-level fallback level (confidence 0 where a window has no picture)";
				{
					std::lock_guard<std::mutex> g(StateMutex());
					HostState& st = States()[req.host];
					if (clearAllSlots)
					{
						for (size_t i = 0; i < HostState::kMaxStreams; ++i)
							st.streams[i] = PoleStream{};
					}
					else
					{
						for (size_t i = 0; i < HostState::kMaxStreams; ++i)
							if (st.streams[i].active && i != targetSlot && req.seq > 1 && st.streams[i].seq + 1 < req.seq)
								st.streams[i] = PoleStream{};
					}
					PoleStream& dst = st.streams[targetSlot];
					dst.active = true;
					dst.rect = rect;
					dst.seq = req.seq;
					dst.epoch = memoEpoch;
					dst.stage = v.stage;
					dst.prev = held;
					dst.gpu = gpuKey;
					st.have = true;
					st.rect = rect;
					st.seq = req.seq;
					st.epoch = memoEpoch;
					st.stage = v.stage;
					st.prev = held;
					st.gpu = gpuKey;
					if (!resetWhy.empty())
					{
						st.resetWhy = resetWhy;
						++st.resets;
						st.lastResetSeq = req.seq;
						st.haveLastResetSeq = true;
					}
					else if (prev && (!st.haveLastResetSeq || st.lastResetSeq != req.seq))
						st.resetWhy.clear();
				}
				out.gpu.resource = &held->product;
				out.gpu.width = uint32_t(cp->gw);
				out.gpu.height = uint32_t(cp->gh);
				out.gpu.bytes = tex.bytes;
				out.gpu.keepAlive = held;
				return true;
			}
		}

		inline VpSkeleton::OwnerFill MakeP12CropOwnerFill()
		{
			VpSkeleton::OwnerFill f;
			f.variantAxes = VpSkeleton::VariantKey::kAxisCrop | VpSkeleton::VariantKey::kAxisSize | VpSkeleton::VariantKey::kAxisStage;
			f.reserveFor = &P12CropDetail::ReserveFor;
			f.frameScoped = true;
			f.fill = [](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& memo, VpSkeleton::OwnerFillOutput& out) {
				return P12CropDetail::Fill(req, memo, out);
			};
			return f;
		}

		// Registers the crop owner once, at the first Entrance after the skeleton exists (same pattern as P11CropModule). Also shows the
		// per-rect one-pole resets on the Fallbacks status lines.
		class P12CropModule : public Hub::ISkeletonModule
		{
		public:
			const char* Name() const override { return "input.source_analysis.p12_crop_owner"; }
			// The per-host one-pole state pins a crop product of the host's GPU: drop it when the device goes (GpuReleased), is
			// created anew (a renderer may never have sent GpuReleased) or the host ends; also on the Original pathway.
			void OnLifecycle(RendererExtension::LifecycleFacts& f) override
			{
				const bool drop = f.kind == RendererExtension::Lifecycle::GpuReleased
					|| f.kind == RendererExtension::Lifecycle::GpuCreated
					|| f.kind == RendererExtension::Lifecycle::Shutdown
					|| (f.kind == RendererExtension::Lifecycle::SettingsApplied && f.code != 0);
				if (f.host == nullptr || !drop)
					return;
				P12CropDetail::HostState dropped;
				{
					std::lock_guard<std::mutex> g(P12CropDetail::StateMutex());
					const auto it = P12CropDetail::States().find(f.host);
					if (it == P12CropDetail::States().end())
						return;
					dropped = std::move(it->second);
					P12CropDetail::States().erase(it);
				}
			}
			void OnQueue(const RendererExtension::QueueFacts& f) override
			{
				if (f.host == nullptr)
					return;
				using QE = RendererExtension::QueueEvent;
				if (f.kind == QE::Reset || f.kind == QE::LiveQueueReset || f.kind == QE::Flush
					|| f.kind == QE::Discontinuity || f.kind == QE::Gap || f.kind == QE::FormatChange)
				{
					P12CropDetail::HostState dropped;
					std::lock_guard<std::mutex> g(P12CropDetail::StateMutex());
					const auto it = P12CropDetail::States().find(f.host);
					if (it != P12CropDetail::States().end())
					{
						dropped = std::move(it->second);
						P12CropDetail::States().erase(it);
					}
				}
			}
			bool OnFrame(RendererExtension::FrameContext& c) override
			{
				if (c.phase != RendererExtension::FramePhase::Entrance || registered_.load(std::memory_order_acquire)
					|| Hub::ExtensionHub::Instance().OriginalPathway(c.host))
					return false;
				Skeleton::IExternalDemand* demand =
					static_cast<Skeleton::IExternalDemand*>(Hub::ExtensionHub::Instance().Query(Skeleton::kExternalDemandQueryId));
				if (demand == nullptr)
					return false;   // no skeleton yet: retried at the next Entrance
				const VpSkeleton::SkeletonMemo::Registration r =
					demand->RegisterOwnerFill(VpSkeleton::kP12LightLevel, VpSkeleton::AcquireForm::Gpu, kP12CropUnit, MakeP12CropOwnerFill());
				const bool ok = r == VpSkeleton::SkeletonMemo::Registration::Registered;
				registered_.store(ok, std::memory_order_release);
				std::lock_guard<std::mutex> g(mutex_);
				problem_ = ok ? std::string()
					: std::string("the P12 crop owner fill was not registered (not owner, not in catalog, duplicate or bad defaults)");
				return false;
			}
			void OnStatus(const RendererExtension::Context& ctx, RendererExtension::StatusKind kind, std::vector<std::string>& lines,
				const char*, const char*) override
			{
				if (kind != RendererExtension::StatusKind::Fallbacks || Hub::ExtensionHub::Instance().OriginalPathway(ctx.host))
					return;
				{
					std::lock_guard<std::mutex> g(mutex_);
					if (!problem_.empty())
						lines.push_back("p12_crop_owner_unregistered: " + problem_);
				}
				std::lock_guard<std::mutex> g(P12CropDetail::StateMutex());
				const auto it = P12CropDetail::States().find(ctx.host);
				if (it != P12CropDetail::States().end() && !it->second.resetWhy.empty())
					lines.push_back("p12_crop_smoothing_reset: " + it->second.resetWhy + " (resets so far: " + std::to_string(it->second.resets) + ")");
			}

		private:
			std::atomic<bool> registered_{ false };
			mutable std::mutex mutex_;
			std::string problem_;
		};

		// Start-up only (HubBootstrap), after the skeleton module; idempotent.
		inline void RegisterP12CropModule()
		{
			static bool registered = false;
			if (registered)
				return;
			registered = true;
			Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Hub::ISkeletonModule>(new P12CropModule()));
		}
	}
}
