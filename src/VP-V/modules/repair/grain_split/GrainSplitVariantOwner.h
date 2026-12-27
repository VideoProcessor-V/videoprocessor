// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// repair.grain_split: the owner fill of the shared grain split (kP10GrainSplit, GPU form) for a reader's VARIANT
// (size, scale, code unit), get-or-compute-and-publish through the skeleton memo (SkeletonAcquire.h G3). A reader whose
// plane the lane's product does not fit asks the memo; the owner computes the split ONCE per (frame, variant) and every
// further reader of that key reuses it. Readers never run a Splitter of their own (OD 11-14 04:30: "TD own split deleted").
//
// Variant axes served: size (the plane's width x height), scale (ScaleAxis: eighths of the law's Scale, 0 = 1.0) and code
// unit (the signal's colour depth in bits; the code unit itself is derived from the plane's bit encoding, CodeUnit()).
// Also the STAGE axis (CF-D D2): stage 0 = the P13 source planes (the default), StageAfter(scaling.rebase) = the re-based slot planes the
// re-base stage published (kRebasedPlanes, scaling/rebase/RebasedPlanes.h): the same kernels on whichever planes the key's stage names. And,
// for a ONE-PLANE RGB frame (CF-D D3), the PLANE axis of the luma owner: plane 1..3 = the R, G, B component split on the luma law (a
// YCbCr luma key keeps plane 0; an RGB source has no plane-0 luma).
// Also the crop axis (E3a): a rectangle of THIS plane's pixels (the key's cropX/Y/W/H). A key with no crop is the whole
// plane, never clamped by what P13 knows about the picture; a key with a crop is clamped to exactly that rect, and the
// produced Frame carries it (Frame::active) so CheckFit tells the two apart. The law is GrainSplit::DefaultParams();
// the block edge is BlockFor(scale).
//
// The source plane is the P13 producer's (input/capture SourcePlanes.h): memo.Acquire(kP13SourceRing, seq, Gpu) -> the
// luma VIEW of the frame and its facts (the bit encoding). A frame P13 does not serve declines visibly, with P13's reason.
//
// Device (R2, coordinator ruling on gate C5 SET 4 item 4 MUST-2, option 1): the fill holds no device of its own. It takes the
// device, the dispatch and every texture through the request's GPU context (core/SkeletonAcquire.h OwnerGpuContext), via the
// unit's context entry (GrainSplitGpu.h Splitter::Compute(ctx, ...)). Memory: no cross-frame pool. Each fill's textures
// (outputs, intermediates, the level table) are the context's, accounted against the variant's reserve (ReserveFor: the
// unit's one size law, ContextShapesOf) and held by the memo spot (keepAlive); the skeleton's GPU device frees them when the
// memo releases the spot. Nothing here outlives the fill except that keep-alive.
#pragma once

#include <VP-V/core/GpuAllocator.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>
#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/scaling/rebase/RebasedPlanes.h>

#include <libplacebo/colorspace.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace GrainSplit
{
	namespace Gpu
	{
		// The unit that owns kP10GrainSplit in the catalog (ProductCatalog.h); the memo refuses any other.
		constexpr const char* kOwnerUnit = "repair/grain_split";

		// The scale axis: eighths of the law's Scale (1.0 = the default, key 0). A scale that is not a whole number of eighths
		// is not representable: the reader refuses visibly (never a silently rounded law).
		inline bool ScaleRepresentable(double scale)
		{
			const double e = scale * 8.0;
			return scale >= 0.5 && e <= 255.0 && e == std::floor(e);
		}
		// The axis value of a non-representable scale: 1 (an eighth, below every served axis: 0.5 is keyed 4, 1.0 is keyed 0,
		// >1.0 is keyed 9..255). VariantFor gives it, so the refusal is in the key itself, not in each caller's
		// ScaleRepresentable check: the owner's Fill refuses it visibly and never computes the default-scale law in its place.
		constexpr uint8_t kScaleAxisUnrepresentable = 1;
		inline uint8_t ScaleAxis(double scale)
		{
			if (scale == 1.0) return uint8_t(0);
			return ScaleRepresentable(scale) ? static_cast<uint8_t>(scale * 8.0) : kScaleAxisUnrepresentable;
		}
		// True for an axis value the owner serves (0 = 1.0, or 4..7 and 9..255 eighths).
		inline bool ScaleAxisServed(uint8_t axis) { return axis == 0 || (axis >= 4 && axis != 8); }
		inline double ScaleOfAxis(uint8_t axis) { return axis == 0 ? 1.0 : axis / 8.0; }
		// The block edge of the law at a scale (Params::blockPx at <= 2160 lines, x Scale): the same law the readers use.
		inline int BlockFor(double scale) { const int b = static_cast<int>(std::floor(DefaultParams().blockPx * scale + 0.5)); return b < 1 ? 1 : b; }

		// A2 / F17: ONE shared luma split-scale law across P10g and all luma P10 readers (P11CropFill, VpDebander,
		// TdHostPassSetup, TextureRestore): floored at 1.0 at <= 1080p (including 720p so soft grain is never lost
		// into the low band), matching BlockSizeFor(h) / 16.0 at >= 1080p (1.0 at 1080p, 2.0 at 4K, 4.0 at 8K).
		inline double LumaSplitScaleForHeight(int h)
		{
			return (std::max)(1.0, static_cast<double>(RegionEvidence::BlockSizeFor(h)) / 16.0);
		}

		// S7 / A1: ONE unified range-stamping helper across P10g and every P10/P10c reader.
		// PL_COLOR_LEVELS_FULL -> kRangeFull; PL_COLOR_LEVELS_LIMITED -> kRangeLimited;
		// PL_COLOR_LEVELS_UNKNOWN -> kRangeFull only if fullRangeFallback is explicitly true, else kRangeUnstamped
		// (visibly refused as range_unstamped by VariantOwner rather than silently assumed limited).
		inline uint8_t RangeStampOf(pl_color_levels levels, bool fullRangeFallback = false)
		{
			if (levels == PL_COLOR_LEVELS_FULL)
				return VpSkeleton::kRangeFull;
			if (levels == PL_COLOR_LEVELS_LIMITED)
				return VpSkeleton::kRangeLimited;
			return fullRangeFallback ? VpSkeleton::kRangeFull : VpSkeleton::kRangeUnstamped;
		}

		// A1: "Clean" equals the default plane form so readers asking for clean never split the memo spot on cropped frames.
		inline uint8_t CanonicalPlaneForm(uint8_t planeForm)
		{
			return (planeForm == VpSkeleton::kPlaneFormClean) ? VpSkeleton::kPlaneFormDefault : planeForm;
		}

		// The variant key of a luma split of w x h at `scale` for a signal of `colorDepth` bits. A scale that is not a whole
		// number of eighths >= 1 gets kScaleAxisUnrepresentable, which the owner refuses (a structural guard, rule 5).
		// `rect` (E3a) is the active picture rect in the plane's own pixels; the key's crop is set only when it is not the
		// full plane, so a full-plane rect never makes a second spot.
		// `stage` (CF-D D2): 0 = the source planes, StageAfter(scaling.rebase) = the re-based slot planes (the plane's own size at that stage).
		// `range`, `planeForm`, `splitLaw` (A1 / S7 / F34): stamped ONCE here ("Clean" = default form) so every reader agrees.
		inline VpSkeleton::VariantKey VariantFor(int w, int h, double scale, int colorDepth, const ActiveRect& rect = ActiveRect{},
			uint8_t stage = 0, uint8_t range = VpSkeleton::kRangeLimited,
			uint8_t planeForm = VpSkeleton::kPlaneFormDefault, uint8_t splitLaw = VpSkeleton::kSplitLawSingle)
		{
			VpSkeleton::VariantKey k;
			k.stage = stage;
			k.width = static_cast<uint32_t>(w);
			k.height = static_cast<uint32_t>(h);
			k.scale = ScaleAxis(scale);
			k.codeUnit = static_cast<uint8_t>(colorDepth > 0 && colorDepth < 256 ? colorDepth : 10);
			if (!IsFull(rect, w, h))
			{
				const int x0 = (std::max)(0, rect.x0);
				const int y0 = (std::max)(0, rect.y0);
				const int x1 = (std::min)(w, rect.x1);
				const int y1 = (std::min)(h, rect.y1);
				k.cropX = static_cast<uint32_t>(x0);
				k.cropY = static_cast<uint32_t>(y0);
				k.cropW = static_cast<uint32_t>((std::max)(0, x1 - x0));
				k.cropH = static_cast<uint32_t>((std::max)(0, y1 - y0));
			}
			k.range = range;
			k.planeForm = CanonicalPlaneForm(planeForm);
			k.splitLaw = splitLaw;
			return k;
		}

		// The variant key of a chroma split (kP10cGrainSplitChroma) for chroma plane `plane` (1 = Cb, 2 = Cr; any other value
		// is rejected visibly by ChromaReserveFor / FillChroma). Negative values map to 255 so they never wrap into 1 or 2.
		// Chroma stays kSplitLawSingle by design (VariantOwner::FillChroma declines kSplitLawMulti visibly).
		inline VpSkeleton::VariantKey ChromaVariantFor(int plane, int w, int h, double scale, int colorDepth,
			const ActiveRect& rect = ActiveRect{}, uint8_t stage = 0, uint8_t range = VpSkeleton::kRangeLimited,
			uint8_t planeForm = VpSkeleton::kPlaneFormDefault, uint8_t splitLaw = VpSkeleton::kSplitLawSingle)
		{
			VpSkeleton::VariantKey k = VariantFor(w, h, scale, colorDepth, rect, stage, range, planeForm, splitLaw);
			k.plane = static_cast<uint8_t>(plane >= 0 && plane < 256 ? plane : 255);
			return k;
		}

		// P3-OPPORTUNITY-1c: packed semi-planar vec2 CbCr chroma split variant (plane = 1, param0 = kChromaPairParam).
		// Computes both Cb and Cr in 7 packed vec2 compute dispatches instead of 14 scalar passes (or cleanly falls back to
		// 2 scalar splits within the same reserve if packed shared-memory exceeds device maxShmem).
		constexpr uint16_t kChromaPairParam = 1u;

		struct ChromaPairFrame
		{
			Frame cb;
			Frame cr;
		};

		inline VpSkeleton::VariantKey ChromaPairVariantFor(int w, int h, double scale, int colorDepth, const ActiveRect& rect = ActiveRect{},
			uint8_t stage = 0, uint8_t range = VpSkeleton::kRangeLimited,
			uint8_t planeForm = VpSkeleton::kPlaneFormDefault, uint8_t splitLaw = VpSkeleton::kSplitLawSingle)
		{
			VpSkeleton::VariantKey k = ChromaVariantFor(1, w, h, scale, colorDepth, rect, stage, range, planeForm, splitLaw);
			k.param0 = kChromaPairParam;
			return k;
		}

		// F34 Review Points 1-2: Decoupled lookup hooks between GrainLevelModule (P10g) and VariantOwner (P10 kSplitLawMulti)
		// without introducing a circular header dependency.
		struct MultiFrameSplitView
		{
			pl_tex cleanD = nullptr;
			pl_tex grainD = nullptr;
			pl_tex keff = nullptr;
			int w = 0;
			int h = 0;
			bool valid = false;
		};
		using MultiFrameSplitLookupFn = MultiFrameSplitView(*)(const void* host, uint64_t seq);
		using MultiFrameOfferActiveFn = bool(*)(const void* host, uint64_t seq);
		// F34 M5: pre-offer hook invoked by EntranceSegment::ProcessB BEFORE the first reader of early frame B (t+1).
		using PreOfferFrameFn = void(*)(const void* host, const pl_frame& rawB, uint64_t bSeq);

		inline std::atomic<MultiFrameSplitLookupFn>& MultiFrameSplitLookupHook()
		{
			static std::atomic<MultiFrameSplitLookupFn> hook{ nullptr };
			return hook;
		}

		inline std::atomic<MultiFrameOfferActiveFn>& MultiFrameOfferActiveHook()
		{
			static std::atomic<MultiFrameOfferActiveFn> hook{ nullptr };
			return hook;
		}

		inline std::atomic<PreOfferFrameFn>& PreOfferFrameHook()
		{
			static std::atomic<PreOfferFrameFn> hook{ nullptr };
			return hook;
		}

		// F34 M3: kept per-frame single-frame detail band D = Y/codeUnit - base*baseScale (R32F, 4 B/px),
		// published as kP10dSingleSplitD (id 39) with Scope::Window retention across the declared grain window.
		struct SingleSplitDFrame
		{
			pl_tex dTex = nullptr;
			int w = 0;
			int h = 0;
			ActiveRect active;
			double codeUnit = 0.0;
			float baseScale = 1.0f;
			uint64_t seq = 0;
			uint8_t range = VpSkeleton::kRangeUnstamped;
			uint8_t splitLaw = VpSkeleton::kSplitLawSingle;
		};

		inline VpSkeleton::VariantKey SingleSplitDVariantFor(int w, int h, double scale, int colorDepth,
			const ActiveRect& rect = ActiveRect{}, uint8_t stage = 0, uint8_t range = VpSkeleton::kRangeLimited)
		{
			return VariantFor(w, h, scale, colorDepth, rect, stage, range,
				VpSkeleton::kPlaneFormDefault, VpSkeleton::kSplitLawSingle);
		}

		inline const SingleSplitDFrame* SingleSplitDFrameOf(const VpSkeleton::AcquireResult& r)
		{
			return r.Ok() && r.gpu.resource != nullptr
				? static_cast<const SingleSplitDFrame*>(r.gpu.resource)
				: nullptr;
		}

		// F34 Review Point 2 (One Form Per Frame): ONE shared helper used by EVERY luma P10 reader
		// (VpDebander, TdHostPassSetup, TextureRestore, ChromaCflGpu, P11CropFill) so every reader of frame `seq`
		// requests the EXACT same latched split form (Single vs Multi).
		inline VpSkeleton::FrameSplitForm FrameSplitFormOf(VpSkeleton::SkeletonMemo& memo, uint64_t seq)
		{
			bool latched = false;
			VpSkeleton::FrameSplitForm form = memo.FrameSplitFormOf(seq, &latched);
			if (latched)
				return form;
			const MultiFrameOfferActiveFn offerActive = MultiFrameOfferActiveHook().load(std::memory_order_acquire);
			if (offerActive != nullptr && offerActive(memo.Host(), seq)
				&& memo.HasOwnerFill(VpSkeleton::kP10gGrainLevel, VpSkeleton::AcquireForm::Gpu))
			{
				(void)memo.Acquire(VpSkeleton::kP10gGrainLevel, seq, VpSkeleton::AcquireForm::Gpu);
				form = memo.FrameSplitFormOf(seq, &latched);
			}
			if (!latched)
				form = memo.LatchFrameSplitForm(seq, VpSkeleton::kSplitLawSingle, "single_frame_default");
			return form;
		}

		// The owner of the kP10GrainSplit and kP10cGrainSplitChroma GPU variants. Its fill runs on the render thread (the memo's
		// GPU fill contract) with the request's GPU context; the memo must outlive Register .. Unregister.
		class VariantOwner
		{
		public:
			VariantOwner() = default;
			VariantOwner(const VariantOwner&) = delete;
			VariantOwner& operator=(const VariantOwner&) = delete;

			static uint32_t ServedAxes()
			{
				return VpSkeleton::VariantKey::kAxisSize | VpSkeleton::VariantKey::kAxisScale | VpSkeleton::VariantKey::kAxisCodeUnit
					| VpSkeleton::VariantKey::kAxisCrop | VpSkeleton::VariantKey::kAxisStage | VpSkeleton::VariantKey::kAxisPlane
					| VpSkeleton::VariantKey::kAxisRange | VpSkeleton::VariantKey::kAxisPlaneForm | VpSkeleton::VariantKey::kAxisSplitLaw;
			}

			static uint32_t ChromaServedAxes()
			{
				return VpSkeleton::VariantKey::kAxisPlane | VpSkeleton::VariantKey::kAxisSize
					| VpSkeleton::VariantKey::kAxisScale | VpSkeleton::VariantKey::kAxisCodeUnit
					| VpSkeleton::VariantKey::kAxisParam0 | VpSkeleton::VariantKey::kAxisCrop | VpSkeleton::VariantKey::kAxisStage
					| VpSkeleton::VariantKey::kAxisRange | VpSkeleton::VariantKey::kAxisPlaneForm | VpSkeleton::VariantKey::kAxisSplitLaw;
			}

			// The reserve of a variant (OwnerFill::reserveFor): every texture its fill makes, by the unit's one size law
			// (ContextShapesOf at the variant's size and block edge, the law's DefaultParams). 0 for a variant the fill refuses
			// (nothing is made for it).
			static uint64_t ReserveFor(const VpSkeleton::VariantKey& v)
			{
				if (v.width == 0 || v.height == 0 || v.width > static_cast<uint32_t>(INT_MAX) || v.height > static_cast<uint32_t>(INT_MAX) || v.plane > 3 || !ScaleAxisServed(v.scale))   // plane 1..3: an RGB component (D3)
					return 0;
				if (v.splitLaw == VpSkeleton::kSplitLawMulti)
				{
					// F34 CRITICAL #1: Reserve 3 per-frame immutable R32F output textures (cleanD, grainD, keff) owned by Held.
					VpSkeleton::TexShape r32;
					r32.w = v.width;
					r32.h = v.height;
					r32.fmt = VpSkeleton::TexFormat::R32F;
					return VpSkeleton::ShapeBytes(r32) * 3u;
				}
				return ContextShapesOf(static_cast<int>(v.width), static_cast<int>(v.height), BlockFor(ScaleOfAxis(v.scale)), DefaultParams()).Bytes();
			}

			// S3: kept Compact ahead reserve for a single-frame luma split (RG16F A + RG16 B + blocks, once each,
			// matching GrainSplitGpu.cpp:2267-2270; excludes frame-scoped scratch/intermediates and Multi copies).
			static uint64_t CompactAheadReserveFor(const VpSkeleton::VariantKey& v)
			{
				if (v.width == 0 || v.height == 0 || v.width > static_cast<uint32_t>(INT_MAX) || v.height > static_cast<uint32_t>(INT_MAX)
					|| v.plane > 3 || !ScaleAxisServed(v.scale) || v.splitLaw != VpSkeleton::kSplitLawSingle)
					return 0;
				const ContextShapes shapes = ContextShapesOf(static_cast<int>(v.width), static_cast<int>(v.height),
					BlockFor(ScaleOfAxis(v.scale)), DefaultParams());
				if (!shapes.Valid())
					return 0;
				VpSkeleton::TexShape compactA = shapes.split;
				compactA.fmt = VpSkeleton::TexFormat::RG16F; // PRECISION-OK 119#17a: byte-size estimate matching GrainSplitGpu compact split A format
				VpSkeleton::TexShape compactB = shapes.split;
				compactB.fmt = VpSkeleton::TexFormat::RG16;
				return VpSkeleton::ShapeBytes(compactA) + VpSkeleton::ShapeBytes(compactB) + VpSkeleton::ShapeBytes(shapes.blocks);
			}

			// Reserve of a kP10cGrainSplitChroma variant: serves single chroma planes 1 (Cb) and 2 (Cr) (param0 == 0),
			// and packed semi-planar CbCr pairs (plane == 1, param0 == kChromaPairParam); any other plane or param0
			// returns 0 and is visibly declined by FillChroma.
			static uint64_t ChromaReserveFor(const VpSkeleton::VariantKey& v)
			{
				if (v.splitLaw != VpSkeleton::kSplitLawSingle)
					return 0;
				if (v.width == 0 || v.height == 0 || v.width > static_cast<uint32_t>(INT_MAX) || v.height > static_cast<uint32_t>(INT_MAX) || !ScaleAxisServed(v.scale))
					return 0;
				if (v.param0 == 0)
				{
					if (v.plane != 1 && v.plane != 2)
						return 0;
					return ContextShapesOf(static_cast<int>(v.width), static_cast<int>(v.height), BlockFor(ScaleOfAxis(v.scale)), DefaultParams()).Bytes();
				}
				if (v.param0 == kChromaPairParam)
				{
					if (v.plane != 1)
						return 0;
					return ContextShapesOfPair(static_cast<int>(v.width), static_cast<int>(v.height), BlockFor(ScaleOfAxis(v.scale)), DefaultParams()).Bytes();
				}
				return 0;
			}

			// The owner fill as registered: Register() on a memo directly, or RegisterThrough() a module's skeleton external demand
			// (GrainSplitOwnerModule / GrainLevelModule). This owner must outlive the registration.
			// GF-P1 MUST-5 (GV AMEND) + GSP-03: `maxWidth` x `maxHeight` = the largest observed source plane; `reserveBytes` is
			// the worst-case served ahead-planner figure across scales (scale 0.5 vs 1.0, and packed CbCr pair for P10c);
			// `reserveFor` stays the exact per-variant reserve.
			VpSkeleton::OwnerFill MakeOwnerFill(int maxWidth = 0, int maxHeight = 0)
			{
				VpSkeleton::OwnerFill f;
				f.frameScoped = true;
				f.requireRangeStamp = true;
				f.variantAxes = ServedAxes();
				f.reserveBytes = maxWidth > 0 && maxHeight > 0
					? (std::max)(ReserveFor(VariantFor(maxWidth, maxHeight, 1.0, 10)),
						ReserveFor(VariantFor(maxWidth, maxHeight, 0.5, 10)))
					: uint64_t(0);
				f.aheadReserveBytes = maxWidth > 0 && maxHeight > 0
					? (std::max)(CompactAheadReserveFor(VariantFor(maxWidth, maxHeight, 1.0, 10)),
						CompactAheadReserveFor(VariantFor(maxWidth, maxHeight, 0.5, 10)))
					: uint64_t(0);
				f.reserveFor = &VariantOwner::ReserveFor;
				f.fill = [this](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& m, VpSkeleton::OwnerFillOutput& out) {
					return Fill(req, m, out);
				};
				return f;
			}

			VpSkeleton::OwnerFill MakeChromaOwnerFill(int maxChromaWidth = 0, int maxChromaHeight = 0)
			{
				VpSkeleton::OwnerFill f;
				f.frameScoped = true;
				f.requireRangeStamp = true;
				f.variantAxes = ChromaServedAxes();
				f.reserveBytes = maxChromaWidth > 0 && maxChromaHeight > 0
					? (std::max)(ChromaReserveFor(ChromaPairVariantFor(maxChromaWidth, maxChromaHeight, 1.0, 10)),
						ChromaReserveFor(ChromaPairVariantFor(maxChromaWidth, maxChromaHeight, 0.5, 10)))
					: uint64_t(0);
				f.reserveFor = &VariantOwner::ChromaReserveFor;
				f.fill = [this](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& m, VpSkeleton::OwnerFillOutput& out) {
					return FillChroma(req, m, out);
				};
				return f;
			}

			VpSkeleton::SkeletonMemo::Registration Register(VpSkeleton::SkeletonMemo& memo, int maxWidth = 0, int maxHeight = 0)
			{
				return memo.RegisterOwnerFill(VpSkeleton::kP10GrainSplit, VpSkeleton::AcquireForm::Gpu, kOwnerUnit, MakeOwnerFill(maxWidth, maxHeight));
			}
			VpSkeleton::SkeletonMemo::Registration RegisterChroma(VpSkeleton::SkeletonMemo& memo, int maxChromaWidth = 0, int maxChromaHeight = 0)
			{
				return memo.RegisterOwnerFill(VpSkeleton::kP10cGrainSplitChroma, VpSkeleton::AcquireForm::Gpu, kOwnerUnit, MakeChromaOwnerFill(maxChromaWidth, maxChromaHeight));
			}
			// The same registration through the skeleton's external demand (Skeleton::IExternalDemand, or any type with its
			// RegisterOwnerFill): the production path (GrainSplitOwnerModule). A template so this header needs no
			// skeleton-module include; the call stays here, in the P10/P10c owner's file (producer_chain.py attributes P10/P10c by it).
			template <class Demand>
			VpSkeleton::SkeletonMemo::Registration RegisterThrough(Demand& demand, int maxWidth = 0, int maxHeight = 0)
			{
				return demand.RegisterOwnerFill(VpSkeleton::kP10GrainSplit, VpSkeleton::AcquireForm::Gpu, kOwnerUnit, MakeOwnerFill(maxWidth, maxHeight));
			}
			template <class Demand>
			VpSkeleton::SkeletonMemo::Registration RegisterChromaThrough(Demand& demand, int maxChromaWidth = 0, int maxChromaHeight = 0)
			{
				return demand.RegisterOwnerFill(VpSkeleton::kP10cGrainSplitChroma, VpSkeleton::AcquireForm::Gpu, kOwnerUnit, MakeChromaOwnerFill(maxChromaWidth, maxChromaHeight));
			}

			static uint32_t SingleSplitDServedAxes()
			{
				return VpSkeleton::VariantKey::kAxisSize | VpSkeleton::VariantKey::kAxisScale | VpSkeleton::VariantKey::kAxisCodeUnit
					| VpSkeleton::VariantKey::kAxisCrop | VpSkeleton::VariantKey::kAxisStage | VpSkeleton::VariantKey::kAxisRange;
			}

			// F34 M3: 1x full-res R32F texture (4 B/px; ~33 MB at 4K vs 133 MB full P10 split).
			static uint64_t SingleSplitDReserveFor(const VpSkeleton::VariantKey& v)
			{
				if (v.width == 0 || v.height == 0 || v.width > static_cast<uint32_t>(INT_MAX) || v.height > static_cast<uint32_t>(INT_MAX)
					|| v.plane != 0 || !ScaleAxisServed(v.scale) || v.splitLaw != VpSkeleton::kSplitLawSingle)
					return 0;
				VpSkeleton::TexShape r32;
				r32.w = v.width;
				r32.h = v.height;
				r32.fmt = VpSkeleton::TexFormat::R32F;
				return VpSkeleton::ShapeBytes(r32);
			}

			// F34 M3: kept single-frame D-plane owner fill (Scope::Window, historyFrames = keepBackFrames).
			VpSkeleton::OwnerFill MakeSingleSplitDOwnerFill(int maxWidth = 0, int maxHeight = 0, uint8_t keepBackFrames = 0)
			{
				VpSkeleton::OwnerFill f;
				f.frameScoped = false;
				f.keepFrames = keepBackFrames;
				f.historyFrames = keepBackFrames;
				f.requireRangeStamp = true;
				f.jobClass = VpSkeleton::JobClass::Derived;
				f.stepDownFrameByFrame = true;
				f.variantAxes = SingleSplitDServedAxes();
				f.reserveBytes = (maxWidth > 0 && maxHeight > 0)
					? SingleSplitDReserveFor(SingleSplitDVariantFor(maxWidth, maxHeight, 1.0, 10))
					: uint64_t(0);
				f.reserveFor = &VariantOwner::SingleSplitDReserveFor;
				f.fill = [this](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& m, VpSkeleton::OwnerFillOutput& out) {
					return FillSingleSplitD(req, m, out);
				};
				return f;
			}

			VpSkeleton::SkeletonMemo::Registration RegisterSingleSplitD(
				VpSkeleton::SkeletonMemo& memo, int maxWidth = 0, int maxHeight = 0, uint8_t keepBackFrames = 0)
			{
				return memo.RegisterOwnerFill(VpSkeleton::kP10dSingleSplitD, VpSkeleton::AcquireForm::Gpu, kOwnerUnit,
					MakeSingleSplitDOwnerFill(maxWidth, maxHeight, keepBackFrames));
			}

			template <class Demand>
			VpSkeleton::SkeletonMemo::Registration RegisterSingleSplitDThrough(
				Demand& demand, int maxWidth = 0, int maxHeight = 0, uint8_t keepBackFrames = 0)
			{
				return demand.RegisterOwnerFill(VpSkeleton::kP10dSingleSplitD, VpSkeleton::AcquireForm::Gpu, kOwnerUnit,
					MakeSingleSplitDOwnerFill(maxWidth, maxHeight, keepBackFrames));
			}

			// Fills run so far (one per (frame, variant): the compute-once counters of this owner).
			uint64_t Computes() const { std::lock_guard<std::mutex> g(m_mutex); return m_computes; }
			uint64_t SingleSplitDComputes() const { std::lock_guard<std::mutex> g(m_mutex); return m_singleSplitDComputes; }
			uint64_t ChromaComputes() const { std::lock_guard<std::mutex> g(m_mutex); return m_chromaComputes; }
			uint64_t ChromaPairComputes() const { std::lock_guard<std::mutex> g(m_mutex); return m_chromaPairComputes; }
			// The last decline's reason (also the decline reason the memo shows with OwnerDeclined).
			std::string LastError() const { std::lock_guard<std::mutex> g(m_mutex); return m_error; }
			std::string LastStorageFallbackLine() const { std::lock_guard<std::mutex> g(m_mutex); return m_lastStorageFallback; }
			std::string LastSingleSplitDError() const { std::lock_guard<std::mutex> g(m_mutex); return m_singleSplitDError; }
			std::string LastChromaError() const { std::lock_guard<std::mutex> g(m_mutex); return m_chromaError; }
			// F153: Real allocated bytes from the last published single-frame fill (`hold.bytes`), for TierInput::actual.
			uint64_t LastActualBytes() const { return m_lastActualBytes.load(std::memory_order_acquire); }
			uint64_t LastSingleSplitDActualBytes() const { return m_lastSingleSplitDActualBytes.load(std::memory_order_acquire); }
			uint64_t LastChromaActualBytes() const { return m_lastChromaActualBytes.load(std::memory_order_acquire); }
			VpSkeleton::ActualBuffer ActualBufferEntry(VpSkeleton::ProductId id) const
			{
				VpSkeleton::ActualBuffer ab;
				ab.id = id;
				if (id == VpSkeleton::kP10cGrainSplitChroma)
					ab.bytesPerBuffer = LastChromaActualBytes();
				else if (id == VpSkeleton::kP10dSingleSplitD)
					ab.bytesPerBuffer = LastSingleSplitDActualBytes();
				else
					ab.bytesPerBuffer = LastActualBytes();
				return ab;
			}

		private:
			// What the memo spot keeps (OwnerFillOutput::gpu.keepAlive): the published frame and the keep-alive of every texture
			// it names (the GPU device frees them when the spot goes).
			struct Held
			{
				Frame frame;
				ContextHold textures;
				std::shared_ptr<const void> basePin;
				std::shared_ptr<const void> multiPin;
			};

			struct HeldPair
			{
				ChromaPairFrame pair;
				ContextHold textures;
			};

			struct HeldSingleSplitD
			{
				SingleSplitDFrame frame;
				ContextHold textures;
			};

			static bool IsMemoryAcquireCause(VpSkeleton::AcquireCause c)
			{
				return c == VpSkeleton::AcquireCause::OverBudget
					|| c == VpSkeleton::AcquireCause::NoLedgerGrant
					|| c == VpSkeleton::AcquireCause::NotPlannedAhead;
			}

			static bool IsPropagatedAcquireCause(VpSkeleton::AcquireCause c)
			{
				return IsMemoryAcquireCause(c)
					|| c == VpSkeleton::AcquireCause::LanePending
					|| c == VpSkeleton::AcquireCause::ReadbackPending
					|| c == VpSkeleton::AcquireCause::PresentsStalled;
			}

			static bool IsTransientDeclineReason(const std::string& why)
			{
				return why.find("not attached yet") != std::string::npos
					|| why.find("not offered") != std::string::npos;
			}

			static bool IsTransientSourceDecline(VpSkeleton::SkeletonMemo& memo, uint64_t seq,
				const VpRebase::RebasedPlanes::SourceSetRef& src)
			{
				if (memo.AheadOfSeal(seq) || IsMemoryAcquireCause(src.res.cause) || IsPropagatedAcquireCause(src.res.cause))
					return true;
				if (src.res.cause == VpSkeleton::AcquireCause::OwnerDeclined)
					return IsTransientDeclineReason(src.why);
				return false;
			}

			bool DeclineSingleSplitD(VpSkeleton::OwnerFillOutput& out, const std::string& why,
				bool retryable = false, VpSkeleton::AcquireCause cause = VpSkeleton::AcquireCause::None)
			{
				out.declineReason = why;
				out.retryableDecline = retryable;
				out.declineCause = cause;
				std::lock_guard<std::mutex> g(m_mutex);
				m_error = why;
				m_singleSplitDError = why;
				return false;
			}

			// F34 M3: extracts D = Y / codeUnit - base * baseScale ONCE per frame from its existing single-frame P10 split
			// into a kept Scope::Window R32F texture (4 B/px). Full P10 split remains frame-scoped.
			bool FillSingleSplitD(const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& memo, VpSkeleton::OwnerFillOutput& out)
			{
				const VpSkeleton::VariantKey& v = req.variant;
				if (req.gpu == nullptr || req.gpu->Gpu() == nullptr || req.gpu->Dispatch() == nullptr)
					return DeclineSingleSplitD(out, "grain split D: no GPU context");
				if (v.range == VpSkeleton::kRangeUnstamped)
					return DeclineSingleSplitD(out, "grain split D: range_unstamped");
				if (v.width == 0 || v.height == 0 || v.plane != 0)
					return DeclineSingleSplitD(out, "grain split D: luma plane size required");
				if (!ScaleAxisServed(v.scale))
					return DeclineSingleSplitD(out, "grain split D: Scale not a whole number of eighths");
				if (v.splitLaw != VpSkeleton::kSplitLawSingle)
					return DeclineSingleSplitD(out, "grain split D: only kSplitLawSingle supported");

				const VpRebase::RebasedPlanes::SourceSetRef src =
					VpRebase::RebasedPlanes::AcquireSourceSet(memo, req.host, req.seq, v.stage, 1, v.width, v.height);
				const Vpv::Capture::SourcePlaneSet* facts = src.facts;
				if (!src.Ok() || facts == nullptr || src.first == nullptr)
				{
					const bool mem = IsMemoryAcquireCause(src.res.cause);
					const bool retryable = IsTransientSourceDecline(memo, req.seq, src);
					const VpSkeleton::AcquireCause cause = IsPropagatedAcquireCause(src.res.cause)
						? src.res.cause : VpSkeleton::AcquireCause::None;
					const std::string detail = src.why.empty() ? std::string("missing P13 source plane") : src.why;
					return DeclineSingleSplitD(out,
						std::string("grain split D: ") + (mem ? "memory: " : "") + detail, retryable, cause);
				}
				if (facts->rgb)
					return DeclineSingleSplitD(out, "grain split D: RGB source has no luma plane");
				const pl_tex plane = src.first;
				if (plane->params.format == nullptr)
					return DeclineSingleSplitD(out, "grain split D: source plane has no texture format");
				const int w = plane->params.w;
				const int h = plane->params.h;
				if (static_cast<uint32_t>(w) != v.width || static_cast<uint32_t>(h) != v.height)
					return DeclineSingleSplitD(out, "grain split D: source plane size mismatch");

				const double scale = ScaleOfAxis(v.scale);
				const int B = BlockFor(scale);
				const int bits = v.codeUnit ? int(v.codeUnit) : DefaultParams().sourceBits;
				const double cu = VpvGpu::CodeUnit(plane, facts->repr.bits, bits);
				const ActiveRect rect = RectOfKey(v, w, h);

				const VpSkeleton::VariantKey singleKey = VariantFor(
					w, h, scale, bits, rect, v.stage, v.range,
					VpSkeleton::kPlaneFormDefault, VpSkeleton::kSplitLawSingle);
				const VpSkeleton::AcquireResult splitRes = memo.Acquire(
					VpSkeleton::kP10GrainSplit, req.seq, VpSkeleton::AcquireForm::Gpu, singleKey);
				const Frame* gs = splitRes.Ok() ? static_cast<const Frame*>(splitRes.gpu.resource) : nullptr;
				if (!splitRes.Ok() || gs == nullptr || gs->splitLaw != VpSkeleton::kSplitLawSingle)
				{
					const bool mem = IsMemoryAcquireCause(splitRes.cause);
					bool transientOwnerDecline = false;
					if (splitRes.cause == VpSkeleton::AcquireCause::OwnerDeclined)
					{
						const std::string splitWhy = memo.LastCause(VpSkeleton::kP10GrainSplit);
						const std::string seqTag = ", frame " + std::to_string(req.seq);
						transientOwnerDecline = splitWhy.find(seqTag) != std::string::npos &&
							IsTransientDeclineReason(splitWhy);
					}
					const bool retryable = memo.AheadOfSeal(req.seq) || mem
						|| IsPropagatedAcquireCause(splitRes.cause)
						|| transientOwnerDecline;
					const VpSkeleton::AcquireCause cause = IsPropagatedAcquireCause(splitRes.cause)
						? splitRes.cause : VpSkeleton::AcquireCause::None;
					const std::string causeStr = (!splitRes.Ok() && splitRes.cause != VpSkeleton::AcquireCause::None)
						? (std::string(" (") + VpSkeleton::Token(splitRes.cause) + ")")
						: std::string();
					return DeclineSingleSplitD(out,
						std::string("grain split D: ") + (mem ? "memory: " : "")
						+ "single-frame P10 split unavailable" + causeStr,
						retryable, cause);
				}

				float nScale = 1.0f;
				bool fits = (CheckFit(gs, w, h, B, scale, cu, 0, req.seq, rect) == FitResult::Fits);
				const bool hasCrop = !IsFull(rect, w, h);
				if (!fits && splitRes.source == VpSkeleton::AcquireSource::LaneSlot
					&& (bits == 8 || bits == 12 || bits == 16) && !facts->fullRange && !hasCrop
					&& plane->params.format->type == PL_FMT_UNORM && plane->params.format->num_components == 1)
				{
					const int compDepth = plane->params.format->component_depth[0];
					const int sampleDepth = facts->repr.bits.sample_depth > 0 ? facts->repr.bits.sample_depth : compDepth;
					const int bitShift = facts->repr.bits.bit_shift;
					const double q6Cu = 64.0 / 65535.0;
					const bool q6Ok =
						(bits == 16 && compDepth == 16 && sampleDepth == 16 && bitShift == 0 && std::fabs(cu * DepthScale(16) - q6Cu) <= 1e-12) ||
						(bits == 12 && compDepth == 16 && sampleDepth == 16 && bitShift == 4 && std::fabs(cu * DepthScale(12) - q6Cu) <= 1e-12) ||
						(bits == 8 && compDepth == 16 && sampleDepth == 16 && bitShift == 8 && std::fabs(cu * DepthScale(8) - q6Cu) <= 1e-12) ||
						(bits == 8 && compDepth == 8 && sampleDepth == 8 && bitShift == 0);
					if (q6Ok && CheckFit(gs, w, h, B, scale, q6Cu, 0, req.seq, rect) == FitResult::Fits)
					{
						const double ds = DepthScale(bits);
						nScale = static_cast<float>(ds * ds);
						fits = true;
					}
				}
				if (!fits)
					return DeclineSingleSplitD(out, "grain split D: P10 split does not fit source plane");

				const float baseScale = (std::isfinite(nScale) && nScale > 0.0f) ? std::sqrt(nScale) : 1.0f;
				VpSkeleton::TexShape r32;
				r32.w = static_cast<uint32_t>(w);
				r32.h = static_cast<uint32_t>(h);
				r32.fmt = VpSkeleton::TexFormat::R32F;
				VpSkeleton::GpuMemoHandle made;
				std::string why;
				if (!req.gpu->Allocate(r32, made, why) || made.resource == nullptr)
				{
					const bool overGrant = req.gpu->OverGrant();
					return DeclineSingleSplitD(out,
						std::string("grain split D: ") + (overGrant ? "memory: " : "") + "allocate failed: " + why,
						overGrant || memo.AheadOfSeal(req.seq),
						overGrant ? VpSkeleton::AcquireCause::OverBudget : VpSkeleton::AcquireCause::None);
				}
				const pl_tex dstD = static_cast<pl_tex>(made.resource);

				static const char* const kExtractSingleDBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= GSD_W || p.y >= GSD_H) return;
if (p.x < gsd_active_rect.x || p.x >= gsd_active_rect.z || p.y < gsd_active_rect.y || p.y >= gsd_active_rect.w)
{
    imageStore(gsd_dst, p, vec4(0.0, 0.0, 0.0, 0.0));
    return;
}
float yVal = texelFetch(gsd_luma, p, 0).r;
if ((floatBitsToUint(yVal) & 0x7f800000u) == 0x7f800000u) yVal = 0.0;
float yCodes = yVal * gsd_inv_cu;
float baseRaw = gs_fetch(p).w;
if ((floatBitsToUint(baseRaw) & 0x7f800000u) == 0x7f800000u) baseRaw = 0.0;
float dVal = yCodes - baseRaw * gsd_base_scale;
if ((floatBitsToUint(dVal) & 0x7f800000u) == 0x7f800000u) dVal = 0.0;
imageStore(gsd_dst, p, vec4(dVal, 0.0, 0.0, 0.0));
)GLSL";
				std::vector<pl_shader_desc> desc;
				BindView(*gs, desc);
				desc.push_back(VpvGpu::Sampled("gsd_luma", plane));
				desc.push_back(VpvGpu::Storage("gsd_dst", dstD));
				const float invCu = static_cast<float>(1.0 / cu);
				// RectOfKey returns {0,0,0,0} when the key has no crop; normalize full-plane rect to [0,w)x[0,h)
				// so gsd_active_rect does not zero every pixel of uncropped frames.
				const ActiveRect effectiveRect = IsFull(rect, w, h) ? ActiveRect{ 0, 0, w, h } : rect;
				const int activeRect[4] = { effectiveRect.x0, effectiveRect.y0, effectiveRect.x1, effectiveRect.y1 };
				const pl_shader_var vars[3] = {
					VpvGpu::Var("gsd_inv_cu", &invCu),
					VpvGpu::Var("gsd_base_scale", &baseScale),
					{ pl_var_ivec4("gsd_active_rect"), activeRect, true }
				};
				const std::string header = ViewGlsl(gs->storage, gs->codeUnit)
					+ VpvGpu::DefineInt("GSD_W", w)
					+ VpvGpu::DefineInt("GSD_H", h);
				if (!VpvGpu::Pass(static_cast<pl_dispatch>(req.gpu->Dispatch()),
					"VP-V grain split: kept single-frame D band", header, kExtractSingleDBody,
					desc.data(), static_cast<int>(desc.size()), vars, 3,
					(w + 15) / 16, (h + 15) / 16, 0, 16, 16))
					return DeclineSingleSplitD(out, "grain split D: GPU extract pass failed");

				const std::shared_ptr<HeldSingleSplitD> held = std::make_shared<HeldSingleSplitD>();
				held->textures.keep.push_back(std::move(made.keepAlive));
				held->textures.bytes += made.bytes;
				held->frame.dTex = dstD;
				held->frame.w = w;
				held->frame.h = h;
				held->frame.active = effectiveRect;
				held->frame.codeUnit = cu;
				held->frame.baseScale = baseScale;
				held->frame.seq = req.seq;
				held->frame.range = v.range;
				held->frame.splitLaw = VpSkeleton::kSplitLawSingle;
				m_lastSingleSplitDActualBytes.store(held->textures.bytes, std::memory_order_release);
				out.scope = VpSkeleton::OwnerFillOutput::Scope::Window;
				out.gpu.resource = &held->frame;
				out.gpu.width = static_cast<uint32_t>(w);
				out.gpu.height = static_cast<uint32_t>(h);
				out.gpu.bytes = held->textures.bytes;
				out.gpu.keepAlive = held;
				{
					std::lock_guard<std::mutex> g(m_mutex);
					++m_singleSplitDComputes;
				}
				return true;
			}

			bool Decline(VpSkeleton::OwnerFillOutput& out, const std::string& why,
				bool retryable = false, VpSkeleton::AcquireCause cause = VpSkeleton::AcquireCause::None)
			{
				out.declineReason = why;
				out.retryableDecline = retryable;
				out.declineCause = cause;
				std::lock_guard<std::mutex> g(m_mutex);
				m_error = why;
				return false;
			}

			bool DeclineChroma(VpSkeleton::OwnerFillOutput& out, const std::string& why,
				bool retryable = false, VpSkeleton::AcquireCause cause = VpSkeleton::AcquireCause::None)
			{
				out.declineReason = why;
				out.retryableDecline = retryable;
				out.declineCause = cause;
				std::lock_guard<std::mutex> g(m_mutex);
				m_error = why;
				m_chromaError = why;
				return false;
			}

			bool Fill(const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& memo, VpSkeleton::OwnerFillOutput& out)
			{
				const VpSkeleton::VariantKey& v = req.variant;
				if (req.gpu == nullptr || req.gpu->Gpu() == nullptr || req.gpu->Dispatch() == nullptr)
					return Decline(out, "grain split variant: no GPU context");
				// F183 Review Point 4 + A1/S7: refuse unstamped range visibly on every P10 variant fill.
				if (v.range == VpSkeleton::kRangeUnstamped)
					return Decline(out, "grain split variant: range_unstamped");
				if (v.width == 0 || v.height == 0 || v.plane > 3) return Decline(out, "grain split variant: a luma size is required");
				if (!ScaleAxisServed(v.scale)) return Decline(out, "grain split variant: Scale not a whole number of eighths (not served)");
				// F34 Review Point 1: kSplitLawMulti is published under its own splitLaw key and NEVER overwrites kSplitLawSingle.
				// It builds on the frame's single-frame split (base + blocks) plus immutable per-frame copies of P10g's multi-frame pixel outputs.
				if (v.splitLaw == VpSkeleton::kSplitLawMulti)
				{
					// Review Point 2 (HIGH #3): If req.seq already latched kSplitLawSingle, refuse kSplitLawMulti visibly.
					bool alreadyLatched = false;
					const VpSkeleton::FrameSplitForm existingForm = memo.FrameSplitFormOf(req.seq, &alreadyLatched);
					if (alreadyLatched && existingForm.splitLaw != VpSkeleton::kSplitLawMulti)
						return Decline(out, "grain split variant: frame_split_form_latched_single");
					const MultiFrameSplitLookupFn lookup = MultiFrameSplitLookupHook().load(std::memory_order_acquire);
					if (lookup == nullptr)
						return Decline(out, "grain split variant: multi-frame split owner not registered");
					VpSkeleton::VariantKey singleKey = v;
					singleKey.splitLaw = VpSkeleton::kSplitLawSingle;
					const VpSkeleton::AcquireResult singleRes = memo.Acquire(VpSkeleton::kP10GrainSplit, req.seq, VpSkeleton::AcquireForm::Gpu, singleKey);
					const Frame* baseFrame = (singleRes.Ok() && singleRes.gpu.resource)
						? static_cast<const Frame*>(singleRes.gpu.resource) : nullptr;
					if (!singleRes.Ok() || baseFrame == nullptr)
						return Decline(out, "grain split variant: single-frame base split unavailable for multi-frame publish");
					const VpSkeleton::AcquireResult p10gRes = memo.Acquire(VpSkeleton::kP10gGrainLevel, req.seq, VpSkeleton::AcquireForm::Gpu);
					const MultiFrameSplitView view = lookup(req.host, req.seq);
					if (!p10gRes.Ok() || !view.valid || view.cleanD == nullptr || view.grainD == nullptr
						|| view.w != baseFrame->w || view.h != baseFrame->h)
						return Decline(out, "grain split variant: multi-frame split unavailable for frame");
					// Re-check latch AFTER P10g ran (P10g may have latched Single on fallback or ahead query).
					const VpSkeleton::FrameSplitForm latched = memo.LatchFrameSplitForm(req.seq, VpSkeleton::kSplitLawMulti, "");
					if (latched.splitLaw != VpSkeleton::kSplitLawMulti)
						return Decline(out, "grain split variant: frame_split_form_latched_single");
					// CRITICAL #1: Allocate immutable per-frame R32F output textures owned by `held->textures` and copy from
					// TemporalEstimator's reusable working outputs so cross-frame overwrites or estimator release never UAF/alias.
					auto copyR32f = [&](pl_tex srcTex, pl_tex& dstTex, ContextHold& holdDst, const char* label) -> bool {
						VpSkeleton::TexShape r32;
						r32.w = static_cast<uint32_t>(baseFrame->w);
						r32.h = static_cast<uint32_t>(baseFrame->h);
						r32.fmt = VpSkeleton::TexFormat::R32F;
						VpSkeleton::GpuMemoHandle made;
						std::string why;
						if (!req.gpu->Allocate(r32, made, why) || made.resource == nullptr)
							return Decline(out, std::string("grain split variant: multi-frame ") + label + " allocate failed: " + why);
						dstTex = static_cast<pl_tex>(made.resource);
						static const char* const kCopyR32fBody =
							"ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
							"ivec2 sz = imageSize(mf_dst);\n"
							"if (p.x >= sz.x || p.y >= sz.y) return;\n"
							"imageStore(mf_dst, p, vec4(texelFetch(mf_src, p, 0).x, 0.0, 0.0, 0.0));\n";
						const pl_shader_desc descs[2] = {
							VpvGpu::Sampled("mf_src", srcTex, false),
							VpvGpu::Storage("mf_dst", dstTex)
						};
						if (!VpvGpu::Pass(static_cast<pl_dispatch>(req.gpu->Dispatch()),
							"VP-V grain split: multi-frame immutable copy", "", kCopyR32fBody,
							descs, 2, nullptr, 0, (baseFrame->w + 15) / 16, (baseFrame->h + 15) / 16, 0, 16, 16))
						{
							dstTex = nullptr;
							return Decline(out, std::string("grain split variant: multi-frame ") + label + " GPU copy failed");
						}
						holdDst.keep.push_back(std::move(made.keepAlive));
						holdDst.bytes += made.bytes;
						return true;
					};
					const std::shared_ptr<Held> held = std::make_shared<Held>();
					held->frame = *baseFrame;
					held->frame.splitLaw = VpSkeleton::kSplitLawMulti;
					held->frame.multiCleanD = nullptr;
					held->frame.multiGrainD = nullptr;
					held->frame.multiKeff = nullptr;
					if (!copyR32f(view.cleanD, held->frame.multiCleanD, held->textures, "cleanD")
						|| !copyR32f(view.grainD, held->frame.multiGrainD, held->textures, "grainD"))
						return false;
					if (view.keff != nullptr && !copyR32f(view.keff, held->frame.multiKeff, held->textures, "keff"))
						return false;
					held->basePin = singleRes.pin;
					held->multiPin = p10gRes.pin;
					out.gpu.resource = &held->frame;
					out.gpu.width = static_cast<uint32_t>(held->frame.w);
					out.gpu.height = static_cast<uint32_t>(held->frame.h);
					out.gpu.bytes = held->textures.bytes;
					out.gpu.keepAlive = held;
					return true;
				}
				// The producer chain: the frame's luma plane from P13 at stage 0, from the re-based planes (kRebasedPlanes) at their stage, or the
				// offered one-plane RGB frame (never a private source).
				const VpRebase::RebasedPlanes::SourceSetRef src =
					VpRebase::RebasedPlanes::AcquireSourceSet(memo, req.host, req.seq, v.stage, 1, v.width, v.height);
				const Vpv::Capture::SourcePlaneSet* facts = src.facts;
				if (!src.Ok())
				{
					const bool mem = IsMemoryAcquireCause(src.res.cause);
					const bool retryable = IsTransientSourceDecline(memo, req.seq, src);
					const VpSkeleton::AcquireCause cause = IsPropagatedAcquireCause(src.res.cause)
						? src.res.cause : VpSkeleton::AcquireCause::None;
					return Decline(out, std::string("grain split variant: ") + (mem ? "memory: " : "") + src.why, retryable, cause);
				}
				// CF-D D3: a one-plane RGB frame has no luma; its R, G, B are split one component at a time on the same law (plane 1..3).
				if (facts->rgb && v.plane == 0)
					return Decline(out, "grain split variant: RGB source has no luma plane (ask plane 1..3 = the R, G, B component)");
				if (!facts->rgb && v.plane != 0)
					return Decline(out, "grain split variant: a component plane is for an RGB source (a YCbCr source has one luma split)");
				const pl_tex plane = src.first;
				const int component = facts->rgb ? VpRebase::RebasedPlanes::ComponentOfChannel(*facts, 0, int(v.plane) - 1) : 0;
				if (component < 0 || plane->params.format == nullptr || component >= plane->params.format->num_components)
					return Decline(out, "grain split variant: the RGB channel is not in the plane's texture format / component mapping");
				if (static_cast<uint32_t>(plane->params.w) != v.width || static_cast<uint32_t>(plane->params.h) != v.height)
					return Decline(out, "grain split variant: the source plane is not the requested size");
				const double scale = ScaleOfAxis(v.scale);
				const int B = BlockFor(scale);
				// GF-P1 MUST-6 (Gemini's snippet, USE AS-IS): the law is depth-scaled to the variant's colour depth (GrainSplit.h
				// DepthScale contract), so GS_CODE_SCALE / GS_FLOOR and the luma bins follow the code unit the plane is read in.
				const int bits = v.codeUnit ? int(v.codeUnit) : DefaultParams().sourceBits;
				const double cu = VpvGpu::CodeUnit(plane, facts->repr.bits, bits);
				Params law = DefaultParams();
				law.sourceBits = bits;
				// E3a: the rect comes from the KEY only (no crop = the full plane), never from P13's crop facts.
				const ActiveRect rect = RectOfKey(v, plane->params.w, plane->params.h);
				const int ax0 = rect.x0, ay0 = rect.y0, ax1 = rect.x1, ay1 = rect.y1;
				// Must-Fix #2: Keep ahead frames' P10 splits alive until their own render in Compact form (8 B/px;
				// falls back to Full via ChooseStorage for float / >12-bit planes), releasing immediately on the seal
				// after render (Scope::AheadUntilRender) so every frame is split ONCE even with 4 ahead and a crop.
				const bool isAhead = memo.AheadOfSeal(req.seq);
				const StorageChoice storageChoice = isAhead
					? ChooseStorage(GrainSplit::Storage::Compact, plane->params.format, cu)
					: StorageChoice{};
				const FallbackCatalog::Decision storageFb = isAhead ? StorageFallback(storageChoice) : FallbackCatalog::Decision{};
				const std::shared_ptr<Held> held = std::make_shared<Held>();
				Splitter splitter;   // holds no texture: every one is the context's (held->textures)
				if (!splitter.Compute(*req.gpu, plane, component, cu, scale, B, law, req.seq, held->textures, ax0, ay0, ax1, ay1, false,
					storageChoice.storage, v.range, v.planeForm, v.splitLaw))
					return Decline(out, "grain split variant: " + splitter.LastError());
				held->frame = splitter.Out();
				held->frame.splitLaw = VpSkeleton::kSplitLawSingle;
				if (isAhead)
					out.scope = VpSkeleton::OwnerFillOutput::Scope::AheadUntilRender;
				m_lastActualBytes.store(held->textures.bytes, std::memory_order_release);
				out.gpu.resource = &held->frame;
				out.gpu.width = static_cast<uint32_t>(held->frame.w);
				out.gpu.height = static_cast<uint32_t>(held->frame.h);
				out.gpu.bytes = held->textures.bytes;
				out.gpu.keepAlive = held;
				{
					std::lock_guard<std::mutex> g(m_mutex);
					++m_computes;
					if (isAhead)
						m_lastStorageFallback = storageFb.engaged ? (storageFb.id + ": " + storageFb.reason) : std::string();
				}
				return true;
			}

			bool FillChroma(const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& memo, VpSkeleton::OwnerFillOutput& out)
			{
				const VpSkeleton::VariantKey& v = req.variant;
				if (req.gpu == nullptr || req.gpu->Gpu() == nullptr || req.gpu->Dispatch() == nullptr)
					return DeclineChroma(out, "grain split chroma variant: no GPU context");
				// F34 HIGH #5 + A1/S7: chroma stays Single by design and refuses unstamped range visibly.
				if (v.splitLaw != VpSkeleton::kSplitLawSingle)
					return DeclineChroma(out, "grain split chroma variant: chroma_multi_split_unsupported");
				if (v.range == VpSkeleton::kRangeUnstamped)
					return DeclineChroma(out, "grain split chroma variant: range_unstamped");
				if (v.param0 != 0 && v.param0 != kChromaPairParam)
					return DeclineChroma(out, "grain split chroma variant: unsupported param0 (only 0 = single plane or 1 = packed CbCr pair served)");
				const bool isPair = (v.param0 == kChromaPairParam);
				if (v.width == 0 || v.height == 0 || (isPair ? (v.plane != 1) : (v.plane != 1 && v.plane != 2)))
					return DeclineChroma(out, isPair
						? "grain split chroma pair variant: plane 1 (packed CbCr) and non-zero size are required"
						: "grain split chroma variant: chroma plane 1 (Cb) or 2 (Cr) and non-zero size are required");
				if (!ScaleAxisServed(v.scale))
					return DeclineChroma(out, "grain split chroma variant: Scale not a whole number of eighths (not served)");
				// Producer chain: source planes and encoding facts from P13 at stage 0, from the re-based planes at their stage (plane 2 = the
				// first chroma plane, the size the key names); never a private source.
				VpRebase::RebasedPlanes::SourceSetRef src =
					VpRebase::RebasedPlanes::AcquireSourceSet(memo, req.host, req.seq, v.stage, 2, v.width, v.height);
				const Vpv::Capture::SourcePlaneSet* facts = src.facts;
				if (facts != nullptr && facts->rgb)
					return DeclineChroma(out, "grain split chroma variant: RGB source has no chroma plane");
				if (facts == nullptr || !src.Ok())
				{
					const bool mem = IsMemoryAcquireCause(src.res.cause);
					const bool retryable = IsTransientSourceDecline(memo, req.seq, src);
					const VpSkeleton::AcquireCause cause = IsPropagatedAcquireCause(src.res.cause)
						? src.res.cause : VpSkeleton::AcquireCause::None;
					return DeclineChroma(out,
						std::string("grain split chroma variant: ") + (mem ? "memory: " : "")
						+ (src.why.empty() ? std::string("missing source chroma plane") : src.why),
						retryable, cause);
				}
				if (facts->repr.sys == PL_COLOR_SYSTEM_DOLBYVISION)
					return DeclineChroma(out, "p10c: dv_chroma_unsupported");
				const pl_tex firstChromaTex = src.first != nullptr ? src.first : facts->tex[1];

				if (isPair)
				{
					if (facts->planes != 2 || firstChromaTex == nullptr || facts->components[1] < 2)
						return DeclineChroma(out, "grain split chroma pair variant: P13 source is not semi-planar 2-component chroma");
					const pl_tex chromaTex = firstChromaTex;
					if (chromaTex->params.format == nullptr || chromaTex->params.format->num_components < 2)
						return DeclineChroma(out, "grain split chroma pair variant: chroma texture format has fewer than 2 components");
					if (static_cast<uint32_t>(chromaTex->params.w) != v.width || static_cast<uint32_t>(chromaTex->params.h) != v.height)
						return DeclineChroma(out, "grain split chroma pair variant: the source chroma plane is not the requested size");
					int cbComp = VpRebase::RebasedPlanes::ComponentOfChannel(*facts, 1, PL_CHANNEL_CB);
					int crComp = VpRebase::RebasedPlanes::ComponentOfChannel(*facts, 1, PL_CHANNEL_CR);
					if (cbComp < 0 && crComp < 0 && facts->componentMapping[1][0] <= 0 && facts->componentMapping[1][1] <= 0)
					{
						cbComp = 0;
						crComp = 1;
					}
					if (!(cbComp == 0 && crComp == 1) && !(cbComp == 1 && crComp == 0))
						return DeclineChroma(out, "grain split chroma pair variant: unsupported semi-planar Cb/Cr component mapping");
					const bool swappedVu = (cbComp == 1 && crComp == 0);
					const double scale = ScaleOfAxis(v.scale);
					const int B = BlockFor(scale);
					const int bits = v.codeUnit ? int(v.codeUnit) : DefaultParams().sourceBits;
					const double cu = VpvGpu::CodeUnit(chromaTex, facts->repr.bits, bits);
					Params law = DefaultParams();
					law.sourceBits = bits;
					const ActiveRect rect = RectOfKey(v, chromaTex->params.w, chromaTex->params.h);
					const int ax0 = rect.x0, ay0 = rect.y0, ax1 = rect.x1, ay1 = rect.y1;
					const std::shared_ptr<HeldPair> held = std::make_shared<HeldPair>();
					Splitter splitter;
					Frame& dstComp0 = swappedVu ? held->pair.cr : held->pair.cb;
					Frame& dstComp1 = swappedVu ? held->pair.cb : held->pair.cr;
					if (!splitter.ComputePair(*req.gpu, chromaTex, cu, scale, B, law, req.seq, held->textures,
						dstComp0, dstComp1, ax0, ay0, ax1, ay1, v.range, v.planeForm, v.splitLaw))
						return DeclineChroma(out, "grain split chroma pair variant: " + splitter.LastError());
					out.gpu.resource = &held->pair;
					out.gpu.width = static_cast<uint32_t>(held->pair.cb.w);
					out.gpu.height = static_cast<uint32_t>(held->pair.cb.h);
					out.gpu.bytes = held->textures.bytes;
					m_lastChromaActualBytes.store(held->textures.bytes, std::memory_order_release);
					out.gpu.keepAlive = held;
					{
						std::lock_guard<std::mutex> g(m_mutex);
						++m_chromaPairComputes;
					}
					return true;
				}

				// GSP-02: Resolve logical PL_CHANNEL_CB (v.plane == 1) / PL_CHANNEL_CR (v.plane == 2) across planar (I420 / YV12)
				// and semi-planar (NV12 / NV21) sources via componentMapping, falling back to legacy plane ordering when unpopulated.
				const int wantChannel = (v.plane == 1) ? PL_CHANNEL_CB : PL_CHANNEL_CR;
				int selPlane = -1;
				int component = 0;
				for (int p = 1; p < facts->planes && p < 4; ++p)
				{
					const int c = VpRebase::RebasedPlanes::ComponentOfChannel(*facts, p, wantChannel);
					if (c >= 0)
					{
						selPlane = p;
						component = c;
						break;
					}
				}
				if (selPlane < 0)
				{
					if (v.plane == 1)
					{
						if (facts->planes >= 2 && facts->componentMapping[1][0] <= 0)
						{
							selPlane = 1;
							component = 0;
						}
					}
					else
					{
						if (facts->planes >= 3 && facts->componentMapping[2][0] <= 0)
						{
							selPlane = 2;
							component = 0;
						}
						else if (facts->planes == 2 && facts->components[1] >= 2
							&& facts->componentMapping[1][0] <= 0 && facts->componentMapping[1][1] <= 0)
						{
							selPlane = 1;
							component = 1;
						}
					}
				}
				VpRebase::RebasedPlanes::SourceSetRef srcPlane3;
				VpSkeleton::AcquireResult crPlane3;
				pl_tex chromaTex = nullptr;
				if (selPlane == 1)
				{
					chromaTex = firstChromaTex;
				}
				else if (selPlane == 2)
				{
					if (v.stage != 0)
					{
						srcPlane3 = VpRebase::RebasedPlanes::AcquireSourceSet(memo, req.host, req.seq, v.stage, 3, v.width, v.height);
						if (!srcPlane3.Ok())
						{
							const bool mem = IsMemoryAcquireCause(srcPlane3.res.cause);
							const bool retryable = IsTransientSourceDecline(memo, req.seq, srcPlane3);
							const VpSkeleton::AcquireCause cause = IsPropagatedAcquireCause(srcPlane3.res.cause)
								? srcPlane3.res.cause : VpSkeleton::AcquireCause::None;
							return DeclineChroma(out,
								std::string("grain split chroma variant: ") + (mem ? "memory: " : "") + srcPlane3.why,
								retryable, cause);
						}
						chromaTex = srcPlane3.first;
					}
					else if (facts->tex[2] != nullptr)
					{
						chromaTex = facts->tex[2];
					}
					else
					{
						srcPlane3 = VpRebase::RebasedPlanes::AcquireSourceSet(memo, req.host, req.seq, v.stage, 3, v.width, v.height);
						if (srcPlane3.Ok())
						{
							chromaTex = srcPlane3.first;
						}
						else
						{
							VpSkeleton::VariantKey ck;
							ck.plane = 3;
							crPlane3 = memo.Acquire(VpSkeleton::kP13SourceRing, req.seq, VpSkeleton::AcquireForm::Gpu, ck);
							if (crPlane3.Ok() && crPlane3.gpu.resource != nullptr)
								chromaTex = static_cast<pl_tex>(crPlane3.gpu.resource);
						}
					}
				}
				else if (selPlane == 3 && facts->planes >= 4)
				{
					chromaTex = facts->tex[3];
				}
				if (chromaTex == nullptr)
					return DeclineChroma(out, "grain split chroma variant: requested chroma plane absent in P13 source");
				if (chromaTex->params.format == nullptr)
					return DeclineChroma(out, "grain split chroma variant: chroma plane has no texture format");
				if (component < 0 || component >= chromaTex->params.format->num_components)
					return DeclineChroma(out, "grain split chroma variant: chroma component out of texture format range");
				if (static_cast<uint32_t>(chromaTex->params.w) != v.width || static_cast<uint32_t>(chromaTex->params.h) != v.height)
					return DeclineChroma(out, "grain split chroma variant: the source chroma plane is not the requested size");
				const double scale = ScaleOfAxis(v.scale);
				const int B = BlockFor(scale);
				const int bits = v.codeUnit ? int(v.codeUnit) : DefaultParams().sourceBits;
				const double cu = VpvGpu::CodeUnit(chromaTex, facts->repr.bits, bits);
				Params law = DefaultParams();
				law.sourceBits = bits;
				const std::shared_ptr<Held> held = std::make_shared<Held>();
				const ActiveRect rect = RectOfKey(v, chromaTex->params.w, chromaTex->params.h);
				const int ax0 = rect.x0, ay0 = rect.y0, ax1 = rect.x1, ay1 = rect.y1;
				Splitter splitter;
				if (!splitter.Compute(*req.gpu, chromaTex, component, cu, scale, B, law, req.seq, held->textures, ax0, ay0, ax1, ay1, true,
					GrainSplit::Storage::Full, v.range, v.planeForm, v.splitLaw))
					return DeclineChroma(out, "grain split chroma variant: " + splitter.LastError());
				held->frame = splitter.Out();
				held->frame.splitLaw = VpSkeleton::kSplitLawSingle;
				m_lastChromaActualBytes.store(held->textures.bytes, std::memory_order_release);
				out.gpu.resource = &held->frame;
				out.gpu.width = static_cast<uint32_t>(held->frame.w);
				out.gpu.height = static_cast<uint32_t>(held->frame.h);
				out.gpu.bytes = held->textures.bytes;
				out.gpu.keepAlive = held;
				{
					std::lock_guard<std::mutex> g(m_mutex);
					++m_chromaComputes;
				}
				return true;
			}

			mutable std::mutex m_mutex;
			uint64_t m_computes = 0;
			uint64_t m_singleSplitDComputes = 0;
			uint64_t m_chromaComputes = 0;
			uint64_t m_chromaPairComputes = 0;
			std::atomic<uint64_t> m_lastActualBytes{ 0 };
			std::atomic<uint64_t> m_lastSingleSplitDActualBytes{ 0 };
			std::atomic<uint64_t> m_lastChromaActualBytes{ 0 };
			std::string m_error;
			std::string m_singleSplitDError;
			std::string m_chromaError;
			std::string m_lastStorageFallback;
		};

		// A reader's view of an Acquired variant (null when the result holds none).
		inline const Frame* FrameOf(const VpSkeleton::AcquireResult& r)
		{
			return r.Ok() && r.gpu.resource ? static_cast<const Frame*>(r.gpu.resource) : nullptr;
		}

		// A reader's view of an Acquired ChromaPairVariantFor variant (null when the result holds none).
		inline const ChromaPairFrame* ChromaPairFrameOf(const VpSkeleton::AcquireResult& r)
		{
			return r.Ok() && r.gpu.resource ? static_cast<const ChromaPairFrame*>(r.gpu.resource) : nullptr;
		}

		// Ahead-planner reserve helpers for GrainSplitOwnerModule (GSP-03: worst-case served variant across scale 0.5 and 1.0,
		// and packed semi-planar CbCr pair for chroma so single-budget ahead planning never understates ChromaPairVariantFor).
		inline uint64_t LumaReserveBytes(VpSkeleton::Dims luma)
		{
			constexpr uint32_t kMaxDim = static_cast<uint32_t>(INT_MAX);
			if (luma.width == 0 || luma.height == 0 || luma.width > kMaxDim || luma.height > kMaxDim)
				return 0;
			const int w = static_cast<int>(luma.width);
			const int h = static_cast<int>(luma.height);
			return (std::max)(VariantOwner::ReserveFor(VariantFor(w, h, 1.0, 10)),
				VariantOwner::ReserveFor(VariantFor(w, h, 0.5, 10)));
		}

		inline uint64_t ChromaReserveBytes(VpSkeleton::Dims chroma)
		{
			constexpr uint32_t kMaxDim = static_cast<uint32_t>(INT_MAX);
			if (chroma.width == 0 || chroma.height == 0 || chroma.width > kMaxDim || chroma.height > kMaxDim)
				return 0;
			const int cw = static_cast<int>(chroma.width);
			const int ch = static_cast<int>(chroma.height);
			return (std::max)(VariantOwner::ChromaReserveFor(ChromaPairVariantFor(cw, ch, 1.0, 10)),
				VariantOwner::ChromaReserveFor(ChromaPairVariantFor(cw, ch, 0.5, 10)));
		}

		constexpr const char* kP10UnregisteredId = "grain_split_owner_unregistered";
		constexpr const char* kP10cUnregisteredId = "grain_split_chroma_owner_unregistered";
		constexpr const char* kP10dUnregisteredId = "grain_split_d_owner_unregistered";

		inline uint64_t SingleSplitDReserveBytes(VpSkeleton::Dims luma)
		{
			constexpr uint32_t kMaxDim = static_cast<uint32_t>(INT_MAX);
			if (luma.width == 0 || luma.height == 0 || luma.width > kMaxDim || luma.height > kMaxDim)
				return 0;
			return VariantOwner::SingleSplitDReserveFor(
				SingleSplitDVariantFor(static_cast<int>(luma.width), static_cast<int>(luma.height), 1.0, 10));
		}

		// 15b A1 production owner module: observes source luma + chroma dims at Entrance and registers BOTH
		// kP10GrainSplit and kP10cGrainSplitChroma owner fills through Skeleton::IExternalDemand, updating ahead-planner
		// reserves atomically via ReplaceOwnerFill on resize / post-detach re-baseline with zero unregistered gap and
		// visible StatusKind::Fallbacks reporting. Registered in HubBootstrap.cpp BEFORE RegisterGrainLevelModule().
		class GrainSplitOwnerModule : public Vpv::Hub::ISkeletonModule
		{
		public:
			static constexpr const char* kQueryId = "vpv.grain_split_owner.v1";

			const char* Name() const override { return "repair.grain_split.variant_owner"; }
			void* Query(const char* id) override
			{
				return id && std::strcmp(id, kQueryId) == 0 ? this : nullptr;
			}
			// F153: Append live allocated buffer sizes (`hold.bytes`) for PlanTiers / TierInput::actual.
			void AppendActualBuffers(std::vector<VpSkeleton::ActualBuffer>& out) const
			{
				const VpSkeleton::ActualBuffer p10 = owner_.ActualBufferEntry(VpSkeleton::kP10GrainSplit);
				if (p10.bytesPerBuffer > 0)
					out.push_back(p10);
				const VpSkeleton::ActualBuffer p10c = owner_.ActualBufferEntry(VpSkeleton::kP10cGrainSplitChroma);
				if (p10c.bytesPerBuffer > 0)
					out.push_back(p10c);
				const VpSkeleton::ActualBuffer p10d = owner_.ActualBufferEntry(VpSkeleton::kP10dSingleSplitD);
				if (p10d.bytesPerBuffer > 0)
					out.push_back(p10d);
			}
			// F34 M3: declare how many back frames of kP10dSingleSplitD `host` requires (0 when grain separation is Off).
			bool SetSingleSplitDKeepFrames(const void* host, uint8_t keepBackFrames, Vpv::Skeleton::IExternalDemand* demand = nullptr)
			{
				if (host == nullptr)
					return false;
				std::lock_guard<std::mutex> g(mutex_);
				bool changed = false;
				bool found = false;
				for (HostSize& h : hosts_)
				{
					if (h.host == host)
					{
						if (h.singleSplitDKeep != keepBackFrames)
						{
							h.singleSplitDKeep = keepBackFrames;
							changed = true;
						}
						found = true;
						break;
					}
				}
				if (!found && hosts_.size() < kMaxHosts)
				{
					HostSize h;
					h.host = host;
					h.singleSplitDKeep = keepBackFrames;
					hosts_.push_back(h);
					changed = true;
				}
				if (!changed && singleSplitDSlot_.registered.load(std::memory_order_acquire))
					return true;
				return UpdateLocked(demand);
			}
			void OnLifecycle(RendererExtension::LifecycleFacts& f) override
			{
				if (f.host && (f.kind == RendererExtension::Lifecycle::GpuReleased || f.kind == RendererExtension::Lifecycle::Shutdown
					|| (f.kind == RendererExtension::Lifecycle::SettingsApplied && f.code != 0)))
					Forget(f.host);
			}
			bool OnFrame(RendererExtension::FrameContext& c) override
			{
				if (c.phase != RendererExtension::FramePhase::Entrance || c.image == nullptr || c.image->num_planes < 1
					|| c.image->planes[0].texture == nullptr || Vpv::Hub::ExtensionHub::Instance().OriginalPathway(c.host))
					return false;
				VpSkeleton::Dims luma;
				luma.width = static_cast<uint32_t>(c.image->planes[0].texture->params.w);
				luma.height = static_cast<uint32_t>(c.image->planes[0].texture->params.h);
				VpSkeleton::Dims chroma;
				if (pl_color_system_is_ycbcr_like(c.image->repr.sys))
				{
					for (int p = 1; p < c.image->num_planes && p < 3; ++p)
					{
						const pl_tex t = c.image->planes[p].texture;
						if (t == nullptr)
							continue;
						const uint32_t tw = static_cast<uint32_t>(t->params.w);
						const uint32_t th = static_cast<uint32_t>(t->params.h);
						if (tw > chroma.width) chroma.width = tw;
						if (th > chroma.height) chroma.height = th;
					}
				}
				Observe(c.host, luma, chroma);
				return false;
			}
			void OnStatus(const RendererExtension::Context& ctx, RendererExtension::StatusKind kind, std::vector<std::string>& lines, const char*, const char*) override
			{
				if (kind != RendererExtension::StatusKind::Fallbacks || Vpv::Hub::ExtensionHub::Instance().OriginalPathway(ctx.host))
					return;
				const std::vector<std::string> f = FallbackLines();
				lines.insert(lines.end(), f.begin(), f.end());
			}
			std::vector<std::string> FallbackLines() const
			{
				std::string lumaProb, chromaProb, dProb;
				{
					std::lock_guard<std::mutex> g(mutex_);
					lumaProb = lumaSlot_.problem;
					chromaProb = chromaSlot_.problem;
					dProb = singleSplitDSlot_.problem;
				}
				std::vector<std::string> out;
				if (!lumaProb.empty())
					out.push_back(std::string(kP10UnregisteredId) + ": " + lumaProb);
				if (!chromaProb.empty())
					out.push_back(std::string(kP10cUnregisteredId) + ": " + chromaProb);
				if (!dProb.empty())
					out.push_back(std::string(kP10dUnregisteredId) + ": " + dProb);
				const std::string storageFb = owner_.LastStorageFallbackLine();
				if (!storageFb.empty())
					out.push_back(storageFb);
				return out;
			}
			bool Observe(const void* host, VpSkeleton::Dims luma, VpSkeleton::Dims chroma = VpSkeleton::Dims{}, Vpv::Skeleton::IExternalDemand* demand = nullptr)
			{
				std::lock_guard<std::mutex> g(mutex_);
				bool found = false;
				for (HostSize& h : hosts_)
				{
					if (h.host == host)
					{
						if (h.luma != luma)
						{
							h.luma = luma;
							h.lumaBytes = LumaReserveBytes(luma);
						}
						if (h.chroma != chroma)
						{
							h.chroma = chroma;
							h.chromaBytes = ChromaReserveBytes(chroma);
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
					h.chroma = chroma;
					h.lumaBytes = LumaReserveBytes(luma);
					h.chromaBytes = ChromaReserveBytes(chroma);
					hosts_.push_back(h);
				}
				return UpdateLocked(demand);
			}
			void Forget(const void* host, Vpv::Skeleton::IExternalDemand* demand = nullptr)
			{
				std::lock_guard<std::mutex> g(mutex_);
				for (size_t i = 0; i < hosts_.size(); ++i)
				{
					if (hosts_[i].host == host)
					{
						hosts_.erase(hosts_.begin() + static_cast<std::ptrdiff_t>(i));
						break;
					}
				}
				UpdateLocked(demand);
			}
			bool LumaRegistered() const { return lumaSlot_.registered.load(std::memory_order_acquire); }
			bool ChromaRegistered() const { return chromaSlot_.registered.load(std::memory_order_acquire); }
			bool LumaServedElsewhere() const { return lumaSlot_.elsewhere.load(std::memory_order_acquire); }
			bool ChromaServedElsewhere() const { return chromaSlot_.elsewhere.load(std::memory_order_acquire); }
			uint64_t LumaRegisteredReserveBytes() const
			{
				std::lock_guard<std::mutex> g(mutex_);
				return lumaSlot_.registered.load(std::memory_order_acquire) ? lumaSlot_.reserve : uint64_t(0);
			}
			uint64_t ChromaRegisteredReserveBytes() const
			{
				std::lock_guard<std::mutex> g(mutex_);
				return chromaSlot_.registered.load(std::memory_order_acquire) ? chromaSlot_.reserve : uint64_t(0);
			}
			const VariantOwner& Owner() const { return owner_; }

		private:
			static constexpr size_t kMaxHosts = 16;   // matches HostSlots renderer table capacity
			struct HostSize
			{
				const void* host = nullptr;
				VpSkeleton::Dims luma;
				VpSkeleton::Dims chroma;
				uint64_t lumaBytes = 0;
				uint64_t chromaBytes = 0;
				uint8_t singleSplitDKeep = 0;
			};
			struct SlotState
			{
				uint64_t reserve = 0;
				uint64_t triedReserve = 0;
				bool tried = false;
				bool detached = false;
				std::string problem;
				std::atomic<bool> registered{ false };
				std::atomic<bool> elsewhere{ false };
			};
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
			bool UpdateSlotLocked(SlotState& s, VpSkeleton::ProductId id, const char* label,
				uint64_t wantBytes, VpSkeleton::Dims wantDims, bool isChroma, Vpv::Skeleton::IExternalDemand*& demand)
			{
				const bool ok = s.registered.load(std::memory_order_acquire);
				if (wantBytes == 0)
				{
					s.triedReserve = 0;
					s.problem.clear();
					if (ok)
						s.detached = true;
					else if (!s.elsewhere.load(std::memory_order_acquire))
						s.tried = false;
					return ok;
				}
				if (ok && !s.detached && wantBytes <= s.reserve)
				{
					s.problem.clear();
					s.triedReserve = s.reserve;
					return true;
				}
				if (ok && s.detached && wantBytes == s.reserve)
				{
					s.problem.clear();
					s.triedReserve = s.reserve;
					s.detached = false;
					return true;
				}
				const bool needInit = !s.tried;
				const bool needReplace = ok
					&& (wantBytes > s.reserve || (s.detached && wantBytes != s.reserve))
					&& wantBytes != s.triedReserve;
				if (!needInit && !needReplace)
					return ok || s.elsewhere.load(std::memory_order_acquire);
				if (demand == nullptr)
					demand = static_cast<Vpv::Skeleton::IExternalDemand*>(
						Vpv::Hub::ExtensionHub::Instance().Query(Vpv::Skeleton::kExternalDemandQueryId));
				if (demand == nullptr)
				{
					s.problem = "no skeleton to register with (the skeleton module is not registered yet); retried at the next frame";
					return ok || s.elsewhere.load(std::memory_order_acquire);
				}
				using R = VpSkeleton::SkeletonMemo::Registration;
				if (needInit)
				{
					s.tried = true;
					const R rs = isChroma
						? owner_.RegisterChromaThrough(*demand, static_cast<int>(wantDims.width), static_cast<int>(wantDims.height))
						: owner_.RegisterThrough(*demand, static_cast<int>(wantDims.width), static_cast<int>(wantDims.height));
					const bool reg = rs == R::Registered;
					s.reserve = reg ? wantBytes : uint64_t(0);
					s.triedReserve = reg ? wantBytes : uint64_t(0);
					s.detached = false;
					s.registered.store(reg, std::memory_order_release);
					s.elsewhere.store(rs == R::AlreadyRegistered, std::memory_order_release);
					s.problem = (reg || rs == R::AlreadyRegistered) ? std::string()
						: std::string(label) + " " + RegistrationText(rs) + " (variant Acquires stay NoOwnerFill; not retried)";
					return reg || rs == R::AlreadyRegistered;
				}
				s.triedReserve = wantBytes;
				VpSkeleton::OwnerFill fill = isChroma
					? owner_.MakeChromaOwnerFill(static_cast<int>(wantDims.width), static_cast<int>(wantDims.height))
					: owner_.MakeOwnerFill(static_cast<int>(wantDims.width), static_cast<int>(wantDims.height));
				const R rs = demand->ReplaceOwnerFill(id, VpSkeleton::AcquireForm::Gpu, kOwnerUnit, std::move(fill));
				if (rs == R::Replaced || rs == R::Registered)
				{
					s.reserve = wantBytes;
					s.detached = false;
					s.problem.clear();
				}
				else
				{
					s.problem = std::string(label) + " " + RegistrationText(rs)
						+ " (reserve " + std::to_string(wantBytes) + " B; retried at the next size change)";
				}
				return true;
			}
			bool UpdateSingleSplitDSlotLocked(uint64_t wantBytes, VpSkeleton::Dims wantDims, uint8_t wantKeep, Vpv::Skeleton::IExternalDemand*& demand)
			{
				SlotState& s = singleSplitDSlot_;
				const bool ok = s.registered.load(std::memory_order_acquire);
				if (wantBytes == 0)
				{
					s.triedReserve = 0;
					s.problem.clear();
					if (ok)
						s.detached = true;
					else if (!s.elsewhere.load(std::memory_order_acquire))
						s.tried = false;
					return ok;
				}
				if (ok && !s.detached && wantBytes <= s.reserve && wantKeep == singleSplitDKeepApplied_)
				{
					s.problem.clear();
					s.triedReserve = s.reserve;
					return true;
				}
				const bool needInit = !s.tried;
				const bool needReplace = ok && (wantBytes > s.reserve || wantKeep != singleSplitDKeepApplied_ || (s.detached && wantBytes != s.reserve));
				if (!needInit && !needReplace)
					return ok || s.elsewhere.load(std::memory_order_acquire);
				if (demand == nullptr)
					demand = static_cast<Vpv::Skeleton::IExternalDemand*>(
						Vpv::Hub::ExtensionHub::Instance().Query(Vpv::Skeleton::kExternalDemandQueryId));
				if (demand == nullptr)
				{
					s.problem = "no skeleton to register with (the skeleton module is not registered yet); retried at the next frame";
					return ok || s.elsewhere.load(std::memory_order_acquire);
				}
				using R = VpSkeleton::SkeletonMemo::Registration;
				if (needInit)
				{
					s.tried = true;
					const R rs = owner_.RegisterSingleSplitDThrough(*demand, static_cast<int>(wantDims.width), static_cast<int>(wantDims.height), wantKeep);
					const bool reg = rs == R::Registered;
					s.reserve = reg ? wantBytes : uint64_t(0);
					s.triedReserve = reg ? wantBytes : uint64_t(0);
					singleSplitDKeepApplied_ = reg ? wantKeep : uint8_t(0);
					s.detached = false;
					s.registered.store(reg, std::memory_order_release);
					s.elsewhere.store(rs == R::AlreadyRegistered, std::memory_order_release);
					s.problem = (reg || rs == R::AlreadyRegistered) ? std::string()
						: std::string("P10d single-split D owner ") + RegistrationText(rs) + " (kept D Acquires stay NoOwnerFill; not retried)";
					return reg || rs == R::AlreadyRegistered;
				}
				s.triedReserve = wantBytes;
				VpSkeleton::OwnerFill fill = owner_.MakeSingleSplitDOwnerFill(
					static_cast<int>(wantDims.width), static_cast<int>(wantDims.height), wantKeep);
				const R rs = demand->ReplaceOwnerFill(VpSkeleton::kP10dSingleSplitD, VpSkeleton::AcquireForm::Gpu, kOwnerUnit, std::move(fill));
				if (rs == R::Replaced || rs == R::Registered)
				{
					s.reserve = wantBytes;
					singleSplitDKeepApplied_ = wantKeep;
					s.detached = false;
					s.problem.clear();
				}
				else
				{
					s.problem = std::string("P10d single-split D owner ") + RegistrationText(rs)
						+ " (reserve " + std::to_string(wantBytes) + " B; retried at next change)";
				}
				return true;
			}
			bool UpdateLocked(Vpv::Skeleton::IExternalDemand* demand)
			{
				uint64_t wantLuma = 0, wantChroma = 0, wantD = 0;
				VpSkeleton::Dims wantLumaDims{}, wantChromaDims{}, wantDDims{};
				uint8_t wantDKeep = 0;
				for (const HostSize& h : hosts_)
				{
					if (h.lumaBytes > wantLuma) { wantLuma = h.lumaBytes; wantLumaDims = h.luma; }
					if (h.chromaBytes > wantChroma) { wantChroma = h.chromaBytes; wantChromaDims = h.chroma; }
					if (h.singleSplitDKeep > wantDKeep) wantDKeep = h.singleSplitDKeep;
					const uint64_t dBytes = SingleSplitDReserveBytes(h.luma);
					if (dBytes > wantD) { wantD = dBytes; wantDDims = h.luma; }
				}
				const bool lumaOk = UpdateSlotLocked(lumaSlot_, VpSkeleton::kP10GrainSplit, "P10 variant owner",
					wantLuma, wantLumaDims, false, demand);
				const bool chromaOk = UpdateSlotLocked(chromaSlot_, VpSkeleton::kP10cGrainSplitChroma, "P10c chroma variant owner",
					wantChroma, wantChromaDims, true, demand);
				const bool dOk = UpdateSingleSplitDSlotLocked(wantD, wantDDims, wantDKeep, demand);
				return lumaOk && (wantChroma == 0 || chromaOk) && (wantD == 0 || dOk);
			}
			mutable std::mutex mutex_;
			std::vector<HostSize> hosts_;
			VariantOwner owner_;
			SlotState lumaSlot_;
			SlotState chromaSlot_;
			SlotState singleSplitDSlot_;
			uint8_t singleSplitDKeepApplied_ = 0;
		};

		// Start-up only (HubBootstrap), after the skeleton module and P13 source planes, BEFORE GrainLevelModule; idempotent.
		inline void RegisterGrainSplitOwnerModule()
		{
			static bool registered = false;
			if (registered)
				return;
			registered = true;
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(new GrainSplitOwnerModule()));
		}
	}
}
