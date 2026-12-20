// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// input.source_analysis/regions: the OWNER FILL of kEdgeMap (lead8/iface-L-B5.md section C): per-pixel 3x3 Sobel |G| of the source
// luma, GPU, per-frame memo. Gets its device, dispatch and output texture ONLY from OwnerFillRequest::gpu (L-CORE), the source luma
// from the P13 ring view through the memo (get-or-compute-and-publish, no private upload). Header-only, C++14.
// DEFAULT variant (VariantKey{}; width / height = the source luma size): output R32F in codes at the 10-bit scale (sampled value x
// RegionEvidence::kSourceTapCodesPerUnit, the source planes' one tap form, shared with the busy share): float32 keeps a 12-bit
// source exact (rule 7), unlike the frozen r16f whose 11-bit mantissa does not.
// STAGE variant (CB slice 18 S2b, design-EDGEMAP-DOMAIN-AXIS rev 2 s2a; EdgeMapStageKey): VariantKey{stage, width x height,
// codeUnit 8, param1 = picture ordinal} on the P13 stage picture of that key (SourcePlanes::OfferStage): RG32F at the picture
// size, R = Sobel |G| and G = the measure luma, both in 8-bit reference codes of the picture's measure domain (regions/
// MeasureDomain.h), taps clamped to the whole picture (no crop axis: a reader's 3 x 3 neighbourhood at its crop border reads the
// picture beyond it, as X5's former private Sobel did). G is there because X5's grain sums (Laplacian, energy) read the same
// luma; one law, one body for both variants (BusyEdgeGlsl.h).
// Reserve: DERIVED, never a fixed resolution (rule 6): EdgeMapFillReserveBytes (kEdgeMap's declared size rule, 8 B/px) at the largest
// source luma size the Entrance image (the P13 view) shows on a live host; the module re-registers the fill when that size changes
// (EdgeMapModule::Observe).
// Declines (visible, with the cause): no GPU context, no luma view / no stage picture (P13's cause), a stage key without its size
// or not in code unit 8, a size / code unit / ordinal without a stage, texture refused / over the reserve, shader or dispatch failed.
#include <VP-V/core/ProductGraph.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/core/hub/HostSlots.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/regions/BusyEdgeGlsl.h>
#include <VP-V/modules/input/source_analysis/regions/EdgeMapCpuReadback.h>
#include <VP-V/modules/input/source_analysis/regions/EdgeMapDispatch.h>
#include <VP-V/modules/input/source_analysis/regions/MeasureDomain.h>
#include <VP-V/modules/input/source_analysis/regions/MeasureDomainGlsl.h>
#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/custom.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace Vpv
{
	namespace Regions
	{
		namespace RE = RendererExtension;
		static constexpr const char* kEdgeMapUnit = "input/source_analysis/regions";   // the catalog's kEdgeMap owner

		// Reserve per fill, DERIVED from the source (rule 6): kEdgeMap's DECLARED size rule (AppendEdgeMapProduct: 8 B per source
		// pixel, the largest variant's RG32F) at the source luma size `luma`, so the ledger, the ahead cost and the fill agree on one
		// figure (66 MB at a 4K source, 16.6 MB at 1080p). 0 = no size known yet. The grant is checked BEFORE the fill; a larger frame
		// declines visibly.
		inline uint64_t EdgeMapReserveBytes(VpSkeleton::Dims luma)
		{
			if (luma.width == 0 || luma.height == 0)
				return 0;
			std::vector<VpSkeleton::ProductDecl> decls;
			VpSkeleton::AppendEdgeMapProduct(decls);
			// C3 composition: the fixed id table pads the reserved ids AFTER edge_map (32..34), so the declaration is found by its id, not taken as the last entry.
			return decls.size() > size_t(VpSkeleton::kEdgeMap) && decls[VpSkeleton::kEdgeMap].id == VpSkeleton::kEdgeMap
				? VpSkeleton::BytesOf(decls[VpSkeleton::kEdgeMap].size, luma) : uint64_t(0);
		}

		// The registered fill's reserve (CB slice 18 S2b, owner Q2; SHOULD-2): the DECLARED size itself, which is the largest variant
		// either form serves: the default R32F at the source luma size (4 B/px) or the stage variant RG32F (8 B/px) at a stage picture
		// of the source luma size (X5's measured picture; its ratio-2 half picture needs a quarter). A larger stage picture declines
		// visibly (Allocate, "...reserve"). 265 MB at an 8K source, 66 MB at 4K. The ahead budget counts it once per fill one
		// render frame holds (SkeletonMemo::AheadNeedLocked: one per stage ordinal held at once; a cadence repeat does not add).
		inline uint64_t EdgeMapFillReserveBytes(VpSkeleton::Dims luma)
		{
			return EdgeMapReserveBytes(luma);
		}

		// The stage variant (design-EDGEMAP-DOMAIN-AXIS rev 2 s2a; coreplan-CB-18 S2b): the code unit of its measure luma, 8-bit
		// reference codes (VpMeasure::MeasureLumaCode). The default variant's code unit is 10 (the source tap form).
		static constexpr uint8_t kEdgeMapDefaultCodeUnit = 10;
		static constexpr uint8_t kEdgeMapStageCodeUnit = 8;
		static constexpr uint32_t kEdgeMapAxes = VpSkeleton::VariantKey::kAxisStage | VpSkeleton::VariantKey::kAxisSize
			| VpSkeleton::VariantKey::kAxisCodeUnit | VpSkeleton::VariantKey::kAxisParam1 | VpSkeleton::VariantKey::kAxisCrop;

		// The CROP variant's key (E3b): the default key plus the rect (cropX/Y = x0/y0, cropW/H = its size, exactly); a full rect is
		// the default key (no second spot). The product is the whole luma plane (w x h), valid inside the rect, exactly 0 outside.
		inline VpSkeleton::VariantKey EdgeMapVariantFor(int w, int h, const GrainSplit::Gpu::ActiveRect& rect)
		{
			VpSkeleton::VariantKey k;
			GrainSplit::Gpu::ApplyRectToKey(k, rect, w, h);
			return k;
		}

		// The key of the stage variant on stage picture (stage, width x height, ordinal): the P13 stage key plus code unit 8.
		inline VpSkeleton::VariantKey EdgeMapStageKey(uint8_t stage, uint32_t width, uint32_t height, uint16_t ordinal)
		{
			VpSkeleton::VariantKey k = Capture::SourcePlanes::StageKey(stage, width, height, ordinal);
			k.codeUnit = kEdgeMapStageCodeUnit;
			return k;
		}

		// The edge-map law's dispatch (DispatchEdgeMap) and the stage variant's law on one picture (DispatchEdgeMapStage) live in
		// EdgeMapDispatch.h (shared with X5's no-memo fallback); the fills below hand them the context's dispatch, the cast itself.

		// The DEFAULT variant: Sobel |G| of the source luma (P13 ring view), R32F at the luma size, 10-bit codes.
		// `rect` non-null = the CROP variant (E3b): taps clamp-replicate at the rect edge, output exactly 0 outside the rect.
		inline bool FillEdgeMapDefault(const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& memo,
			VpSkeleton::OwnerFillOutput& out, const GrainSplit::Gpu::ActiveRect* rect = nullptr)
		{
			const VpSkeleton::AcquireResult src = memo.Acquire(VpSkeleton::kP13SourceRing, req.seq, VpSkeleton::AcquireForm::Gpu);
			if (!src.Ok() || !src.gpu.Valid() || src.gpu.resource == nullptr)
			{
				out.declineReason = "edge_map: no source luma view";
				return false;
			}
			const pl_tex in = static_cast<pl_tex>(src.gpu.resource);
			VpSkeleton::TexShape shape;
			shape.w = uint32_t(in->params.w);
			shape.h = uint32_t(in->params.h);
			shape.fmt = VpSkeleton::TexFormat::R32F;
			std::string why;
			if (!req.gpu->Allocate(shape, out.gpu, why))
			{
				out.declineReason = "edge_map: " + why;
				return false;
			}
			const Vpv::Capture::SourcePlaneSet* facts = Vpv::Capture::SourcePlanes::FactsOf(src);
			if (facts == nullptr)
			{
				out.declineReason = "edge_map: missing P13 source plane facts";
				return false;
			}
			pl_bit_encoding enc = facts->repr.bits;
			if (enc.color_depth == 0 && enc.sample_depth == 0 && enc.bit_shift == 0 &&
				in->params.format && in->params.format->type != PL_FMT_FLOAT && in->params.format->component_depth[0] == 16)
			{
				enc.sample_depth = 16;
				enc.color_depth = 10;
				enc.bit_shift = 6;
			}
			const int bits = enc.color_depth > 0 ? enc.color_depth : 10;
			const double cu = VpvGpu::CodeUnit(in, enc, bits);
			if (!(cu > 0.0))
			{
				out.declineReason = "edge_map: invalid source plane code unit";
				return false;
			}
			pl_shader_desc desc[2]{};
			desc[0].desc.name = "em_src";
			desc[0].desc.type = PL_DESC_SAMPLED_TEX;
			desc[0].binding.object = in;
			desc[0].binding.address_mode = PL_TEX_ADDRESS_CLAMP;
			desc[0].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
			desc[1].desc.name = "em_out";
			desc[1].desc.type = PL_DESC_STORAGE_IMG;
			desc[1].desc.access = PL_DESC_ACCESS_WRITEONLY;
			desc[1].binding.object = static_cast<pl_tex>(out.gpu.resource);
			const float scale = static_cast<float>(std::ldexp(1.0, 10 - bits) / cu);   // W23-C2-S3-H3: exact 10-bit code scale from P13 bit encoding
			const int rc[4] = { rect ? rect->x0 : 0, rect ? rect->y0 : 0, rect ? rect->x1 : 0, rect ? rect->y1 : 0 };
			const pl_shader_var vars[2] = { { pl_var_float("em_scale"), &scale, true }, { pl_var_ivec4("em_rect"), rc, true } };
			return DispatchEdgeMap(static_cast<pl_dispatch>(req.gpu->Dispatch()),
				rect ? RegionEvidence::EdgeMapCropHeaderGlsl() : RegionEvidence::EdgeMapHeaderGlsl(), desc, 2, vars,
				rect ? 2 : 1, in->params.w, in->params.h, out.declineReason);
		}

		// The STAGE variant: Sobel |G| of the measure luma of stage picture {stage, size, ordinal} (P13 stage view), RG32F at the
		// picture size, 8-bit reference codes (R = |G|, G = the measure luma). The measure domain comes from the picture's own colour
		// facts (VpMeasure::MeasureDomainFor), so the offering stage and this fill measure in one domain. Whole texture, no crop.
		inline bool FillEdgeMapStage(const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& memo,
			VpSkeleton::OwnerFillOutput& out)
		{
			const VpSkeleton::VariantKey& v = req.variant;
			if (v.codeUnit != kEdgeMapStageCodeUnit)
			{
				out.declineReason = "edge_map: a stage variant is served in 8-bit measure codes only (code unit 8)";
				return false;
			}
			if (v.width == 0 || v.height == 0)
			{
				out.declineReason = "edge_map: a stage variant needs its picture size";
				return false;
			}
			const VpSkeleton::AcquireResult src = memo.Acquire(VpSkeleton::kP13SourceRing, req.seq, VpSkeleton::AcquireForm::Gpu,
				Capture::SourcePlanes::StageKey(v.stage, v.width, v.height, v.param1));
			const Capture::StagePicture* pic = Capture::SourcePlanes::FactsOfStage(src);
			if (pic == nullptr || pic->tex == nullptr || !src.gpu.Valid())
			{
				const std::string cause = memo.LastCause(VpSkeleton::kP13SourceRing);
				out.declineReason = "edge_map: no stage picture (" + (cause.empty() ? std::string("not served") : cause) + ")";
				return false;
			}
			VpSkeleton::TexShape shape;
			shape.w = uint32_t(pic->tex->params.w);
			shape.h = uint32_t(pic->tex->params.h);
			shape.fmt = VpSkeleton::TexFormat::RG32F;
			std::string why;
			if (!req.gpu->Allocate(shape, out.gpu, why))
			{
				out.declineReason = "edge_map: " + why;
				return false;
			}
			return DispatchEdgeMapStage(static_cast<pl_dispatch>(req.gpu->Dispatch()), pic->tex, pic->color, pic->system, pic->primaries,
				static_cast<pl_tex>(out.gpu.resource), out.declineReason);
		}

		inline VpSkeleton::OwnerFill MakeEdgeMapOwnerFill(uint64_t reserveBytes)
		{
			VpSkeleton::OwnerFill f;
			f.variantAxes = kEdgeMapAxes;
			f.defaults.codeUnit = kEdgeMapDefaultCodeUnit;
			f.reserveBytes = reserveBytes;
			f.frameScoped = true;
			f.fill = [](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& memo, VpSkeleton::OwnerFillOutput& out) {
				if (req.gpu == nullptr || req.gpu->Gpu() == nullptr || req.gpu->Dispatch() == nullptr)
				{
					out.declineReason = "edge_map: no GPU context";
					return false;
				}
				if (req.variant.stage != 0)
				{
					if (req.variant.HasCrop())
					{
						out.declineReason = "edge_map: a stage variant has no crop axis (taps read the whole picture)";
						return false;
					}
					return FillEdgeMapStage(req, memo, out);
				}
				if ((req.variant.Axes() & ~VpSkeleton::VariantKey::kAxisCrop) != 0u)
				{
					out.declineReason = "edge_map: size, code unit and ordinal are axes of a stage variant only";
					return false;
				}
				if (req.variant.HasCrop())
				{
					// The rect comes from the key only (never P13 facts); the plane size is the luma view's, read in the fill.
					const VpSkeleton::AcquireResult lum = memo.Acquire(VpSkeleton::kP13SourceRing, req.seq, VpSkeleton::AcquireForm::Gpu);
					if (!lum.Ok() || !lum.gpu.Valid() || lum.gpu.resource == nullptr)
					{
						out.declineReason = "edge_map: no source luma view";
						return false;
					}
					const pl_tex in = static_cast<pl_tex>(lum.gpu.resource);
					const GrainSplit::Gpu::ActiveRect r = GrainSplit::Gpu::RectOfKey(req.variant, in->params.w, in->params.h);
					if (GrainSplit::Gpu::IsFull(r, in->params.w, in->params.h))
						return FillEdgeMapDefault(req, memo, out);
					return FillEdgeMapDefault(req, memo, out, &r);
				}
				return FillEdgeMapDefault(req, memo, out);
			};
			return f;
		}

		// CPU owner fill of kEdgeMap (S#3 / R3): non-blocking readback from the host's EdgeMapCpuReadback ring.
		// Keeps kEdgeMapCpuKeepFrames (2) frames behind the seal so lag-1 focus_map and its lag-2 delta both hit memo.
		inline VpSkeleton::OwnerFill MakeEdgeMapCpuOwnerFill(
			std::function<std::shared_ptr<EdgeMapCpuReadback>(const void* host)> lookup)
		{
			VpSkeleton::OwnerFill f;
			f.variantAxes = 0;
			f.keepFrames = kEdgeMapCpuKeepFrames;
			f.frameScoped = false;
			f.renderThreadOnly = true;
			f.fill = [lookup](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& memo, VpSkeleton::OwnerFillOutput& out) -> bool {
				const std::shared_ptr<EdgeMapCpuReadback> rb = lookup ? lookup(req.host) : std::shared_ptr<EdgeMapCpuReadback>();
				if (!rb)
				{
					out.declineReason = "edge_map CPU: no readback state for host";
					return false;
				}
				rb->SetEpoch(memo.Epoch());   // LN-4: the lane's epoch source (SkeletonMemo::Epoch)
				return rb->PollAndTake(req.seq, out.bytes, out.pending, out.declineReason);
			};
			return f;
		}

		inline VpSkeleton::OwnerFill MakeEdgeMapCpuOwnerFill(EdgeMapCpuReadback* direct)
		{
			const std::shared_ptr<EdgeMapCpuReadback> nonOwning = direct != nullptr
				? std::shared_ptr<EdgeMapCpuReadback>(direct, [](EdgeMapCpuReadback*) {})
				: std::shared_ptr<EdgeMapCpuReadback>();
			return MakeEdgeMapCpuOwnerFill([nonOwning](const void*) { return nonOwning; });
		}

		// Registers the kEdgeMap fill with the skeleton found by the hub (tests pass their own demand). The reserve is derived
		// (EdgeMapFillReserveBytes) from the LARGEST source luma size over the live hosts, observed at Entrance (the image the P13 view
		// serves, before this frame's readers run); the fill is registered on the first size and replaced atomically via
		// ReplaceOwnerFill only when that largest size changes, so one figure serves every host's memo (module-wide registration). A host
		// is forgotten at GpuReleased / Shutdown. Nothing is registered before a size is known (an Acquire then is a visible
		// NoOwnerFill). Cost per frame: one short lock and a lookup in at most sixteen entries.
		class EdgeMapModule : public Hub::ISkeletonModule
		{
		public:
			~EdgeMapModule() override
			{
				Skeleton::IExternalDemand* cpuDem = nullptr;
				Skeleton::IExternalDemand* gpuDem = nullptr;
				bool unregCpu = false;
				bool unregGpu = false;
				bool cpuHub = false;
				bool gpuHub = false;
				{
					std::lock_guard<std::mutex> g(state_->mutex);
					for (HostSize& h : state_->hosts)
					{
						if (h.readback)
						{
							h.readback->Release();
							h.readback->SetHostGpu(nullptr);
						}
					}
					state_->hosts.clear();
					unregCpu = cpuOwnedRegistration_;
					cpuDem = cpuDemand_;
					cpuHub = cpuFromHub_;
					unregGpu = registered_.load(std::memory_order_acquire);
					gpuDem = gpuDemand_;
					gpuHub = gpuFromHub_;
				}
				state_.reset();
				if (unregCpu)
				{
					Skeleton::IExternalDemand* d = cpuHub
						? static_cast<Skeleton::IExternalDemand*>(Hub::ExtensionHub::Instance().Query(Skeleton::kExternalDemandQueryId))
						: cpuDem;
					if (d != nullptr)
						d->UnregisterOwnerFill(VpSkeleton::kEdgeMap, VpSkeleton::AcquireForm::Cpu, kEdgeMapUnit);
				}
				if (unregGpu)
				{
					Skeleton::IExternalDemand* d = gpuHub
						? static_cast<Skeleton::IExternalDemand*>(Hub::ExtensionHub::Instance().Query(Skeleton::kExternalDemandQueryId))
						: gpuDem;
					if (d != nullptr)
						d->UnregisterOwnerFill(VpSkeleton::kEdgeMap, VpSkeleton::AcquireForm::Gpu, kEdgeMapUnit);
				}
			}
			const char* Name() const override { return "input.source_analysis.edge_map"; }
			void OnLifecycle(RE::LifecycleFacts& f) override
			{
				if (!f.host)
					return;
				if (f.kind == RE::Lifecycle::GpuCreated)
				{
					std::lock_guard<std::mutex> g(state_->mutex);
					if (HostSize* h = FindOrAddHostLocked(f.host))
					{
						h->renderThread = std::this_thread::get_id();
						h->pendingRelease = false;
						h->readback->SetHostGpu(f.gpu);
					}
				}
				else if (f.kind == RE::Lifecycle::GpuReleased || f.kind == RE::Lifecycle::Shutdown)
				{
					Forget(f.host);
				}
				else if (f.kind == RE::Lifecycle::SettingsApplied && f.code != 0)
				{
					bool noteDrain = false;
					{
						std::lock_guard<std::mutex> g(state_->mutex);
						for (HostSize& h : state_->hosts)
						{
							if (h.host == f.host)
							{
								const bool hadDemand = h.explicitCpuDemand || h.autoCpuDemand
									|| (h.readback && h.readback->Demanded());
								h.autoCpuDemand = false;
								if (!h.explicitCpuDemand && h.readback)
								{
									const bool offRenderThread =
										h.renderThread != std::thread::id() &&
										h.renderThread != std::this_thread::get_id();
									if (offRenderThread)
									{
										// HIGH-1 sibling: never destroy staging/dispatch resources off the render thread.
										// Immediately stop new submits and defer release to the render-thread Original drain.
										if (hadDemand || h.pendingRelease)
										{
											h.readback->DeferDemandOff();
											h.pendingRelease = true;
											noteDrain = true;
										}
									}
									else
									{
										const bool wasPending = h.pendingRelease;
										h.pendingRelease = false;
										h.readback->SetDemand(false);
										if (wasPending)
											h.readback->Release();
									}
								}
								ClearCpuProblemIfUnwantedLocked();
								break;
							}
						}
					}
					if (noteDrain)
						Hub::ExtensionHub::Instance().NotePendingOriginalDrain(f.host);
				}
			}
			void OnOriginalPathwayRenderDrain(const void* host) override
			{
				if (!host)
					return;
				std::lock_guard<std::mutex> g(state_->mutex);
				for (HostSize& h : state_->hosts)
				{
					if (h.host == host)
					{
						h.renderThread = std::this_thread::get_id();
						if (h.pendingRelease)
						{
							h.pendingRelease = false;
							if (!h.explicitCpuDemand && !h.autoCpuDemand && h.readback)
							{
								h.readback->SetDemand(false);
								h.readback->Release();
							}
						}
						break;
					}
				}
			}
			bool OnFrame(RE::FrameContext& c) override
			{
				if (c.phase != RE::FramePhase::Entrance)
					return false;
				if (c.host != nullptr && Hub::ExtensionHub::Instance().OriginalPathway(c.host))
				{
					OnOriginalPathwayRenderDrain(c.host);
					return false;
				}
				if (c.image == nullptr || c.image->num_planes < 1 || c.image->planes[0].texture == nullptr)
					return false;
				VpSkeleton::Dims luma;
				luma.width = uint32_t(c.image->planes[0].texture->params.w);
				luma.height = uint32_t(c.image->planes[0].texture->params.h);
				Skeleton::IExternalDemand* observedCpuDemand = nullptr;
				ObserveImpl(c.host, luma, nullptr, &observedCpuDemand);
				Skeleton::IExternalDemand* demand =
					static_cast<Skeleton::IExternalDemand*>(Hub::ExtensionHub::Instance().Query(Skeleton::kExternalDemandQueryId));
				bool graphAdmitted = false;
				if (demand != nullptr)
				{
					const std::shared_ptr<const VpSkeleton::Graph> graph = demand->LaneGraphOf(c.host);
					graphAdmitted = graph != nullptr
						&& (graph->Has(VpSkeleton::kFocusMap) || graph->Has(VpSkeleton::kEdgeMap));
				}
				bool cpuWanted = false;
				std::shared_ptr<EdgeMapCpuReadback> rb;
				{
					std::lock_guard<std::mutex> g(state_->mutex);
					if (HostSize* h = FindOrAddHostLocked(c.host))
					{
						h->renderThread = std::this_thread::get_id();
						const bool wasPending = h->pendingRelease;
						h->pendingRelease = false;
						h->autoCpuDemand = graphAdmitted;
						cpuWanted = h->explicitCpuDemand || h->autoCpuDemand;
						if (h->readback)
						{
							if (!cpuWanted && wasPending)
								h->readback->Release();
							h->readback->SetDemand(cpuWanted);
						}
						rb = h->readback;
					}
					if (!cpuWanted)
						ClearCpuProblemIfUnwantedLocked();
					else if (demand != nullptr && !cpuRegistered_.load(std::memory_order_acquire)
						&& (observedCpuDemand != demand || cpuProblem_.empty()))
						RegisterCpuFillLocked(demand, true);
				}
				if (c.seq >= 0 && !c.cadenceRepeat && cpuWanted && demand != nullptr)
				{
					const uint64_t seq = uint64_t(c.seq);
					const Skeleton::FrameMemo fm = demand->MemoFor(c.host, seq);
					if (fm.memo != nullptr)
					{
						int ax0 = 0, ay0 = 0, ax1 = int(luma.width), ay1 = int(luma.height);
						if (std::isfinite(c.image->crop.x0) && std::isfinite(c.image->crop.y0)
							&& std::isfinite(c.image->crop.x1) && std::isfinite(c.image->crop.y1)
							&& c.image->crop.x1 > c.image->crop.x0 && c.image->crop.y1 > c.image->crop.y0)
						{
							const double cx0 = (std::max)(0.0, (std::min)(double(luma.width), double(c.image->crop.x0)));
							const double cy0 = (std::max)(0.0, (std::min)(double(luma.height), double(c.image->crop.y0)));
							const double cx1 = (std::max)(0.0, (std::min)(double(luma.width), double(c.image->crop.x1)));
							const double cy1 = (std::max)(0.0, (std::min)(double(luma.height), double(c.image->crop.y1)));
							ax0 = (std::max)(0, (std::min)(int(luma.width), static_cast<int>(std::floor(cx0))));
							ay0 = (std::max)(0, (std::min)(int(luma.height), static_cast<int>(std::floor(cy0))));
							ax1 = (std::max)(ax0, (std::min)(int(luma.width), static_cast<int>(std::ceil(cx1))));
							ay1 = (std::max)(ay0, (std::min)(int(luma.height), static_cast<int>(std::ceil(cy1))));
						}
						if (ax1 > ax0 && ay1 > ay0)
						{
							GrainSplit::Gpu::ActiveRect activeRect;
							activeRect.x0 = ax0;
							activeRect.y0 = ay0;
							activeRect.x1 = ax1;
							activeRect.y1 = ay1;
							const VpSkeleton::VariantKey edgeVariant =
								EdgeMapVariantFor(int(luma.width), int(luma.height), activeRect);
							const VpSkeleton::AcquireResult res =
								fm.memo->Acquire(VpSkeleton::kEdgeMap, seq, VpSkeleton::AcquireForm::Gpu, edgeVariant);
							if (res.Ok() && res.gpu.Valid() && res.gpu.resource != nullptr && rb)
							{
								const pl_tex edgeTex = static_cast<pl_tex>(res.gpu.resource);
								const int cropW = ax1 - ax0;
								const int cropH = ay1 - ay0;
								const bool croppedTex = cropW > 0 && cropH > 0
									&& (cropW != int(luma.width) || cropH != int(luma.height))
									&& edgeTex->params.w == cropW && edgeTex->params.h == cropH;
								float valScale = 1.0f;
								const VpSkeleton::AcquireResult srcRes =
									fm.memo->Acquire(VpSkeleton::kP13SourceRing, seq, VpSkeleton::AcquireForm::Gpu);
								if (const Vpv::Capture::SourcePlaneSet* facts = Vpv::Capture::SourcePlanes::FactsOf(srcRes))
								{
									if (facts->fullRange)
									{
										const int bits = facts->repr.bits.color_depth > 0 ? facts->repr.bits.color_depth : 10;
										const double rawSpan10 = static_cast<double>((1 << bits) - 1) * std::ldexp(1.0, 10 - bits);
										if (rawSpan10 > 0.0)
											valScale = static_cast<float>(876.0 / rawSpan10);
									}
								}
								rb->SetEpoch(fm.memo->Epoch());   // LN-4
								rb->ScheduleBlockSumsWithHostGpu(
									seq,
									edgeTex,
									croppedTex ? 0 : ax0,
									croppedTex ? 0 : ay0,
									croppedTex ? edgeTex->params.w : ax1,
									croppedTex ? edgeTex->params.h : ay1,
									valScale);
							}
						}
					}
				}
				return false;
			}
			// Enables or disables demand-gated kEdgeMap CPU readback for `host`. Disabling releases staging textures and withdraws VRAM.
			void SetCpuDemand(const void* host, bool active, Skeleton::IExternalDemand* demand = nullptr)
			{
				std::lock_guard<std::mutex> g(state_->mutex);
				if (host == nullptr)
					return;
				HostSize* h = FindOrAddHostLocked(host);
				if (h)
				{
					h->explicitCpuDemand = active;
					if (h->readback)
						h->readback->SetDemand(h->explicitCpuDemand || h->autoCpuDemand);
				}
				if (active)
					RegisterCpuFillLocked(demand, demand == nullptr);
				else
					ClearCpuProblemIfUnwantedLocked();
			}
			bool HasCpuDemand(const void* host) const
			{
				std::lock_guard<std::mutex> g(state_->mutex);
				for (const HostSize& h : state_->hosts)
					if (h.host == host)
						return h.readback && h.readback->Demanded();
				return false;
			}
			std::shared_ptr<EdgeMapCpuReadback> ReadbackSharedFor(const void* host) const
			{
				std::lock_guard<std::mutex> g(state_->mutex);
				for (const HostSize& h : state_->hosts)
					if (h.host == host)
						return h.readback;
				return nullptr;
			}
			EdgeMapCpuReadback* ReadbackFor(const void* host)
			{
				std::lock_guard<std::mutex> g(state_->mutex);
				for (HostSize& h : state_->hosts)
					if (h.host == host)
						return h.readback.get();
				return nullptr;
			}
			// Records `host`'s source luma size and (re-)registers the fill when the derived reserve changes. True = a fill is
			// registered (a refused registration or replacement is reported via OnStatus(Fallbacks); a failed replacement keeps
			// the previously registered fill active).
			bool Observe(const void* host, VpSkeleton::Dims luma, Skeleton::IExternalDemand* demand = nullptr)
			{
				return ObserveImpl(host, luma, demand, nullptr);
			}
			// Forgets `host`; releases its CPU readback / withdraws VRAM; a smaller largest size re-registers the fill with the smaller reserve (none left: registration kept).
			void Forget(const void* host, Skeleton::IExternalDemand* demand = nullptr)
			{
				std::lock_guard<std::mutex> g(state_->mutex);
				for (size_t i = 0; i < state_->hosts.size(); ++i)
				{
					if (state_->hosts[i].host == host)
					{
						if (state_->hosts[i].readback)
						{
							state_->hosts[i].readback->Release();
							state_->hosts[i].readback->SetHostGpu(nullptr);
						}
						state_->hosts.erase(state_->hosts.begin() + std::ptrdiff_t(i));
						break;
					}
				}
				UpdateLocked(demand);
				ClearCpuProblemIfUnwantedLocked();
			}
			bool Registered() const { return registered_.load(std::memory_order_acquire); }
			bool CpuRegistered() const { return cpuRegistered_.load(std::memory_order_acquire); }
			// The reserve of the registered fill (0 = none registered).
			uint64_t RegisteredReserveBytes() const
			{
				std::lock_guard<std::mutex> g(state_->mutex);
				return registered_.load(std::memory_order_acquire) ? reserve_ : uint64_t(0);
			}
			void OnStatus(const RE::Context& ctx, RE::StatusKind kind, std::vector<std::string>& lines,
				const char*, const char*) override
			{
				if (kind != RE::StatusKind::Fallbacks
					|| (ctx.host != nullptr && Hub::ExtensionHub::Instance().OriginalPathway(ctx.host)))
					return;
				std::string gpuProb;
				std::string cpuProb;
				{
					std::lock_guard<std::mutex> g(state_->mutex);
					gpuProb = gpuProblem_;
					cpuProb = cpuProblem_;
				}
				if (!gpuProb.empty())
					lines.push_back("edge_map_owner_unregistered: " + gpuProb);
				if (!cpuProb.empty())
					lines.push_back("edge_map_cpu_owner_unregistered: " + cpuProb);
			}
		private:
			static constexpr size_t kMaxHosts = 16;   // the skeleton's renderer table (HostSlots)
			struct HostSize
			{
				const void* host = nullptr;
				VpSkeleton::Dims luma;
				uint64_t bytes = 0;   // EdgeMapFillReserveBytes(luma)
				std::thread::id renderThread{};
				bool pendingRelease = false;
				bool explicitCpuDemand = false;
				bool autoCpuDemand = false;
				std::shared_ptr<EdgeMapCpuReadback> readback = std::make_shared<EdgeMapCpuReadback>();
			};
			struct SharedState
			{
				mutable std::mutex mutex;
				std::vector<HostSize> hosts;
			};
			HostSize* FindOrAddHostLocked(const void* host)
			{
				if (host == nullptr)
					return nullptr;
				for (HostSize& h : state_->hosts)
					if (h.host == host)
						return &h;
				if (state_->hosts.size() >= kMaxHosts)
					return nullptr;
				HostSize h;
				h.host = host;
				state_->hosts.push_back(std::move(h));
				return &state_->hosts.back();
			}
			bool AnyCpuDemandLocked() const
			{
				for (const HostSize& h : state_->hosts)
					if (h.readback && h.readback->Demanded())
						return true;
				return false;
			}
			bool AnyCpuDemandFlagLocked() const
			{
				for (const HostSize& h : state_->hosts)
					if (h.explicitCpuDemand || h.autoCpuDemand)
						return true;
				return false;
			}
			void ClearCpuProblemIfUnwantedLocked()
			{
				if (!cpuRegistered_.load(std::memory_order_acquire) && !AnyCpuDemandFlagLocked() && !AnyCpuDemandLocked())
					cpuProblem_.clear();
			}
			bool ObserveImpl(const void* host, VpSkeleton::Dims luma, Skeleton::IExternalDemand* demand,
				Skeleton::IExternalDemand** attemptedCpuDemand)
			{
				std::lock_guard<std::mutex> g(state_->mutex);
				if (HostSize* h = FindOrAddHostLocked(host))
				{
					if (h->luma.width != luma.width || h->luma.height != luma.height)
					{
						h->luma = luma;
						h->bytes = EdgeMapFillReserveBytes(luma);   // only when the size changes (no per-frame work beyond the lookup)
					}
				}
				return UpdateLocked(demand, attemptedCpuDemand);
			}
			static std::string RegistrationText(VpSkeleton::SkeletonMemo::Registration r)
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
			void RegisterCpuFillLocked(Skeleton::IExternalDemand* demand, bool fromHub,
				Skeleton::IExternalDemand** attemptedDemand = nullptr)
			{
				if (cpuRegistered_.load(std::memory_order_acquire))
				{
					cpuProblem_.clear();
					return;
				}
				if (demand == nullptr)
				{
					fromHub = true;
					demand = static_cast<Skeleton::IExternalDemand*>(Hub::ExtensionHub::Instance().Query(Skeleton::kExternalDemandQueryId));
				}
				if (demand == nullptr)
				{
					cpuProblem_ = "CPU owner fill: no skeleton to register with (the skeleton module is not registered yet); retried on demand";
					return;
				}
				if (attemptedDemand != nullptr)
					*attemptedDemand = demand;
				std::weak_ptr<SharedState> weakState = state_;
				const VpSkeleton::SkeletonMemo::Registration cr =
					demand->RegisterOwnerFill(VpSkeleton::kEdgeMap, VpSkeleton::AcquireForm::Cpu, kEdgeMapUnit,
						MakeEdgeMapCpuOwnerFill([weakState](const void* host) -> std::shared_ptr<EdgeMapCpuReadback> {
							const std::shared_ptr<SharedState> st = weakState.lock();
							if (!st)
								return nullptr;
							std::lock_guard<std::mutex> g(st->mutex);
							for (const HostSize& h : st->hosts)
								if (h.host == host)
									return h.readback;
							return nullptr;
						}));
				using R = VpSkeleton::SkeletonMemo::Registration;
				if (cr == R::Registered || cr == R::Replaced || cr == R::AlreadyRegistered)
				{
					cpuRegistered_.store(true, std::memory_order_release);
					cpuProblem_.clear();
					if (cr == R::Registered || cr == R::Replaced)
					{
						cpuOwnedRegistration_ = true;
						cpuDemand_ = fromHub ? nullptr : demand;
						cpuFromHub_ = fromHub;
					}
					return;
				}
				cpuProblem_ = "CPU owner fill " + RegistrationText(cr) + "; retried on demand";
			}
			bool UpdateLocked(Skeleton::IExternalDemand* demand, Skeleton::IExternalDemand** attemptedCpuDemand = nullptr)
			{
				const bool fromHub = (demand == nullptr);
				if (AnyCpuDemandLocked())
					RegisterCpuFillLocked(demand, fromHub, attemptedCpuDemand);
				uint64_t want = 0;
				for (const HostSize& h : state_->hosts)
					if (h.bytes > want)
						want = h.bytes;
				const bool ok = registered_.load(std::memory_order_acquire);
				if (want == 0)
				{
					// No live size: nothing is owed. Reset tried_ so a previously refused size is retried (and shown
					// again) when a host returns; an active registration stays short-circuited via ok && want == reserve_.
					gpuProblem_.clear();
					ClearCpuProblemIfUnwantedLocked();
					tried_ = 0;
					return ok;
				}
				if (ok && want == reserve_)
				{
					gpuProblem_.clear();
					tried_ = reserve_;
					return true;
				}
				if (want == tried_)
					return ok;
				if (demand == nullptr)
					demand = static_cast<Skeleton::IExternalDemand*>(Hub::ExtensionHub::Instance().Query(Skeleton::kExternalDemandQueryId));
				if (demand == nullptr)
				{
					gpuProblem_ = "no skeleton to register with (the skeleton module is not registered yet); retried at the next Entrance";
					return ok;   // no skeleton yet: retried at the next Entrance
				}
				tried_ = want;   // a refused registration is retried at the next size change, not every frame
				using R = VpSkeleton::SkeletonMemo::Registration;
				const R r = ok
					? demand->ReplaceOwnerFill(VpSkeleton::kEdgeMap, VpSkeleton::AcquireForm::Gpu, kEdgeMapUnit, MakeEdgeMapOwnerFill(want))
					: demand->RegisterOwnerFill(VpSkeleton::kEdgeMap, VpSkeleton::AcquireForm::Gpu, kEdgeMapUnit, MakeEdgeMapOwnerFill(want));
				const bool now = (r == R::Registered || r == R::Replaced);
				if (now)
				{
					reserve_ = want;
					registered_.store(true, std::memory_order_release);
					gpuDemand_ = fromHub ? nullptr : demand;
					gpuFromHub_ = fromHub;
					gpuProblem_.clear();
					return true;
				}
				// Failed replace leaves the previously registered fill active on SkeletonModule: preserve registered_ and reserve_,
				// while keeping gpuProblem_ visibly populated with the failed replace reason and requested reserve (Rule 4).
				if (!ok)
				{
					reserve_ = uint64_t(0);
					registered_.store(false, std::memory_order_release);
				}
				gpuProblem_ = "owner fill " + RegistrationText(r)
					+ " (reserve " + std::to_string(want) + " B; retried at the next size change)";
				return ok;
			}
			std::shared_ptr<SharedState> state_ = std::make_shared<SharedState>();
			uint64_t reserve_ = 0;   // the registered fill's reserve
			uint64_t tried_ = 0;     // the last reserve a registration was attempted with
			Skeleton::IExternalDemand* gpuDemand_ = nullptr;
			bool gpuFromHub_ = false;
			Skeleton::IExternalDemand* cpuDemand_ = nullptr;
			bool cpuFromHub_ = false;
			bool cpuOwnedRegistration_ = false;
			std::string gpuProblem_;   // guarded by state_->mutex; empty when healthy or no size observed
			std::string cpuProblem_;   // guarded by state_->mutex; empty when healthy or no refusal
			std::atomic<bool> registered_{ false };
			std::atomic<bool> cpuRegistered_{ false };
		};

		// Start-up only (HubBootstrap), after the skeleton module; idempotent.
		inline void RegisterEdgeMapModule()
		{
			static bool registered = false;
			if (registered)
				return;
			registered = true;
			Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Hub::ISkeletonModule>(new EdgeMapModule()));
		}
	}
}
