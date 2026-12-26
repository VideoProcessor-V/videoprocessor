// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// repair.grain_split on the GPU: the shared grain-free picture of one plane, as compute passes that mirror the CPU
// reference model GrainSplit::Compute (GrainSplit.h, the v3 law of refs/116: the base and low bands at half
// resolution, the fine band and the estimator at full resolution). Plane-generic: luma for temporal_detail,
// luma and each chroma plane for the chroma upscaler's grain guard.
//
// Passes (all compute, nothing read back; the structure of texture_restore's HALF / LOWH / LOWV / STATS / GRAIN / APPLY):
//   1. HALF   the U3 half plane (vpu_half_luma_comp, shared memory), base / low across -> tmp (rg32f, half size)
//   2. DOWN   the base / low Gaussians down                                           -> low  (Gb, G6; rg32f, half size)
//   3. STATS  one workgroup per block: G1 in shared memory, D = d1 + d2, the sub-block energies (one thread per
//             sub-block, fixed order), the quietest x cal, the block means of d3^2, d1^2, d2^2 -> quiet (block grid)
//   4. NMIN   per block: the minimum over (2 n + 1)^2 blocks                          -> blocks (N, e3, e1, e2)
//   5. APPLY  16 x 16 px per workgroup: G1 in shared memory, D over a 1 px border, e3x3 = mean3x3(D^2),
//             f = clamp(1 - kappa N / max(e, floor), 0, 1)                            -> the product (Full or Compact)
// Values are codes of the signal (the plane's value / CodeUnit). clean = base + s1 + s2 and G = Y - clean are formed by
// the reader (Y = clean + G exactly by construction).
//
// Cost (refs/116 s3 estimate; the committed bench measures): default Unit-5 path has no full-size intermediates (reads
// the plane twice, writes the product (Compact 8 B/px) and two half-size rg32f planes); Unit-6 opt-in
// (`Options::unit6SingleG1 = true`, private-texture path only) allocates two full-res R32F intermediates (`m_g1H`, `m_g1`)
// accounted by `WorkingBytes(..., unit6SingleG1 = true)`. Target <= 2 ms at 3840x2160 on the RTX 3050 Ti laptop.
// Deterministic: fixed loop orders, no atomics.
#pragma once

#include <VP-V/core/ScratchArena.h>
#include <VP-V/core/VariantKey.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/repair/grain_split/GrainSplit.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>
#include <libplacebo/shaders/custom.h>

#include <VP-V/core/FallbackCatalog.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

namespace VpSkeleton
{
	class OwnerGpuContext;   // core/SkeletonAcquire.h: the sanctioned GPU context of a GPU owner fill
}

namespace GrainSplit
{
	namespace Gpu
	{
		// Scratch-arena scope of one Compute (one render stage = one scope; GpuAllocator.h).
		constexpr uint16_t kArenaScope = 0x0201;

		// The active picture rect a split was computed under, in the plane's own pixels ([x0, x1) x [y0, y1)). All zero =
		// the full plane. E3a: the rect is part of what a Frame IS, so two splits of one plane under one (size, scale, depth)
		// key but different rects can never be mistaken for each other (CheckFit compares it).
		struct ActiveRect
		{
			int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
		};

		// Zeros, or exactly (0, 0, w, h): the full plane. A rect with a non-positive side is also no crop.
		inline bool IsFull(const ActiveRect& r, int w, int h)
		{
			if (r.x1 <= r.x0 || r.y1 <= r.y0)
				return true;
			return r.x0 <= 0 && r.y0 <= 0 && r.x1 >= w && r.y1 >= h;
		}

		inline bool SameRect(const ActiveRect& a, const ActiveRect& b, int w, int h)
		{
			const bool af = IsFull(a, w, h);
			const bool bf = IsFull(b, w, h);
			if (af || bf)
				return af && bf;
			return a.x0 == b.x0 && a.y0 == b.y0 && a.x1 == b.x1 && a.y1 == b.y1;
		}

		// The rect a key asks for (zeros = the full plane), clamped into the plane; the single place a Fill reads it.
		inline ActiveRect RectOfKey(const VpSkeleton::VariantKey& k, int pw, int ph)
		{
			ActiveRect r;
			if (!k.HasCrop() || pw <= 0 || ph <= 0)
				return r;
			const int x0 = (std::max)(0, (std::min)(pw - 1, static_cast<int>(k.cropX)));
			const int y0 = (std::max)(0, (std::min)(ph - 1, static_cast<int>(k.cropY)));
			const int x1 = (std::max)(x0 + 1, (std::min)(pw, static_cast<int>(k.cropX + k.cropW)));
			const int y1 = (std::max)(y0 + 1, (std::min)(ph, static_cast<int>(k.cropY + k.cropH)));
			r.x0 = x0;
			r.y0 = y0;
			r.x1 = x1;
			r.y1 = y1;
			return IsFull(r, pw, ph) ? ActiveRect{} : r;
		}

		// Converts a floating-point source crop rect (e.g. pl_rect2df) into the clamped integer ActiveRect
		// used by P10 / kP10dSingleSplitD VariantKeys. Empty/invalid crops normalize to the full plane [0, w) x [0, h).
		inline ActiveRect ActiveRectFromCrop(float x0, float y0, float x1, float y1, int w, int h)
		{
			ActiveRect r{ 0, 0, w, h };
			if (w <= 0 || h <= 0)
				return ActiveRect{};
			if (std::isfinite(x0) && std::isfinite(y0) && std::isfinite(x1) && std::isfinite(y1))
			{
				const double wf = static_cast<double>(w);
				const double hf = static_cast<double>(h);
				const double cx0 = (std::max)(0.0, (std::min)(wf, static_cast<double>((std::min)(x0, x1))));
				const double cx1 = (std::max)(0.0, (std::min)(wf, static_cast<double>((std::max)(x0, x1))));
				const double cy0 = (std::max)(0.0, (std::min)(hf, static_cast<double>((std::min)(y0, y1))));
				const double cy1 = (std::max)(0.0, (std::min)(hf, static_cast<double>((std::max)(y0, y1))));
				if (cx1 > cx0 && cy1 > cy0)
				{
					const int rx0 = static_cast<int>(std::floor(cx0 + 1e-6));
					const int ry0 = static_cast<int>(std::floor(cy0 + 1e-6));
					const int rx1 = static_cast<int>(std::ceil(cx1 - 1e-6));
					const int ry1 = static_cast<int>(std::ceil(cy1 - 1e-6));
					if (rx1 > rx0 && ry1 > ry0)
					{
						r.x0 = (std::max)(0, (std::min)(w - 1, rx0));
						r.y0 = (std::max)(0, (std::min)(h - 1, ry0));
						r.x1 = (std::max)(r.x0 + 1, (std::min)(w, rx1));
						r.y1 = (std::max)(r.y0 + 1, (std::min)(h, ry1));
					}
				}
			}
			return r;
		}

		// Writes `rect` into a key's crop fields (exactly x0, y0, x1 - x0, y1 - y0, clamped into w x h); nothing when the rect is the
		// full plane, so a full-plane rect never makes a second spot (Canonical() drops it the same way). Shared by every crop builder.
		inline void ApplyRectToKey(VpSkeleton::VariantKey& k, const ActiveRect& rect, int w, int h)
		{
			if (IsFull(rect, w, h))
				return;
			const int x0 = (std::max)(0, rect.x0);
			const int y0 = (std::max)(0, rect.y0);
			const int x1 = (std::min)(w, rect.x1);
			const int y1 = (std::min)(h, rect.y1);
			k.cropX = static_cast<uint32_t>(x0);
			k.cropY = static_cast<uint32_t>(y0);
			k.cropW = static_cast<uint32_t>((std::max)(0, x1 - x0));
			k.cropH = static_cast<uint32_t>((std::max)(0, y1 - y0));
		}

		// The block grid of a w x h plane under `rect` at edge B: the plane's ceil(w/B) x ceil(h/B), or the rect's own
		// ceil(rw/B) x ceil(rh/B) for a crop (the lattice starts at the rect corner).
		struct BlockGrid
		{
			int bw = 0, bh = 0;
		};
		inline BlockGrid BlockGridOf(int w, int h, int B, const ActiveRect& rect)
		{
			BlockGrid g;
			const bool crop = !IsFull(rect, w, h);
			const int rw = crop ? (std::min)(w, rect.x1) - (std::max)(0, rect.x0) : w;
			const int rh = crop ? (std::min)(h, rect.y1) - (std::max)(0, rect.y0) : h;
			g.bw = (rw + B - 1) / B;
			g.bh = (rh + B - 1) / B;
			return g;
		}

		// GLSL twin of BlockOrigin: the block of pixel p on a lattice anchored at o (o = 0 for a plane frame). Readers append it
		// only in their crop branch, so their uncropped text is unchanged.
		inline const char* BlockOfGlsl()
		{
			return "ivec2 gs_block_of(ivec2 p, ivec2 o, int b) { return max(p - o, ivec2(0)) / b; }\n";
		}

		// The product of one frame of one plane (valid until the next Compute of the same Splitter).
		// Owner rule (2026-10-31): ONE producer, many readers. The host computes it once, early, on the decoded source
		// (its active picture), publishes it as the shared `grain.split` product (RegionEvidence::GrainProduct::gpu, read through GrainView), and every repair
		// reads the same Frame; the exact original grain is added back once, at the end of the source-domain block. A reader
		// never re-estimates grain from a processed frame; its own Splitter is only a visible fallback.
		struct Frame
		{
			// Full:    split = w x h rgba32f (s1 = f d1, s2 = f d2, f, base; codes); blocks = bw x bh rgba32f (N, e3, 0, 0).
			// Compact: split = texture A, w x h rg16f (s1, s2 in codes); splitB = texture B, w x h rg16 unorm (f, base x
			//          codeUnit, i.e. the plane value); blocks = bw x bh rgba32f (N, e3, e1, e2). Read ONLY through ViewGlsl / BindView.
			pl_tex split = nullptr;
			pl_tex blocks = nullptr;   // N (grain level, codes^2 of D), e3 (block mean of d3^2)
			// bw x bh is the block grid: ceil(w/B) x ceil(h/B) of the plane, or (crop, B2) ceil(rw/B) x ceil(rh/B) anchored at the rect
			// corner (BlockOrigin); the grid never has a dead block.
			int w = 0, h = 0, bw = 0, bh = 0, B = 16;
			double scale = 1.0;
			double codeUnit = 0.0;     // the plane's code unit it was computed with
			int component = -1;        // the plane component it was computed on
			GrainSplit::Storage storage = GrainSplit::Storage::Full;
			pl_tex splitB = nullptr;   // Compact only (texture B)
			uint64_t seq = 0;          // the source frame it was computed for (Options::seq)
			uint32_t version = 0;      // GrainSplit::kUnitVersion of the unit that made it (0 = not made by a Splitter)
			ActiveRect active;         // the active rect it was computed under (zeros = full plane; every producer stamps it)
			pl_tex low = nullptr;      // optional half-res (Gb, G6) in codes (stamped only when Options::keepLow || Options::targets.low)
			// F34 Review Point 1: explicit split-law stamp (single vs multi) + multi-frame pixel outputs when splitLaw == kSplitLawMulti.
			uint8_t splitLaw = VpSkeleton::kSplitLawSingle;
			pl_tex multiCleanD = nullptr;
			pl_tex multiGrainD = nullptr;
			pl_tex multiKeff = nullptr;

			bool HasMultiFrameSplit() const
			{
				return splitLaw == VpSkeleton::kSplitLawMulti && multiCleanD != nullptr && multiGrainD != nullptr;
			}
			pl_tex EffectiveCleanTex() const { return HasMultiFrameSplit() ? multiCleanD : split; }
			pl_tex EffectiveGrainTex() const { return HasMultiFrameSplit() ? multiGrainD : split; }
		};

		// B2: the pixel origin of a frame's block lattice. A crop frame anchors its blocks at the rect's corner (grid ceil(rw/B) x
		// ceil(rh/B)); a plane frame anchors them at (0, 0). Every reader of a crop frame's blocks maps pixel p to block
		// (p - origin) / B, and the P11 crop grid, which is rect-anchored too, then nests exactly in it.
		inline ActiveRect BlockOrigin(const Frame& f)
		{
			ActiveRect o;
			if (!IsFull(f.active, f.w, f.h))
			{
				o.x0 = f.active.x0;
				o.y0 = f.active.y0;
			}
			return o;
		}

		inline bool Compact(const Frame* f) { return f && f->storage == GrainSplit::Storage::Compact; }

		constexpr uint64_t kAnySeq = ~uint64_t(0);

		enum class FitResult : uint8_t { Fits, Missing, WrongSize, Stale };

		// Whether a published product fits a reader's plane: same unit version, the expected source frame (kAnySeq = the
		// reader does not know it), size, block, scale, code unit and component. Else the reader falls back visibly (a
		// product of another bit depth, chroma channel, frame or unit version is never accepted silently):
		// Missing = nothing usable, Stale = another frame or version, WrongSize = another geometry/unit/component/active
		// rect (E3a: `expectedRect` defaults to the full plane, so a cropped split never fits a full-plane reader or back).
		inline FitResult CheckFit(const Frame* f, int w, int h, int B, double scale, double codeUnit, int component,
			uint64_t expectedSeq = kAnySeq, const ActiveRect& expectedRect = ActiveRect{})
		{
			if (!f || !f->split || !f->blocks || (f->storage == GrainSplit::Storage::Compact && !f->splitB))
				return FitResult::Missing;
			if (f->version != GrainSplit::kUnitVersion || (expectedSeq != kAnySeq && f->seq != expectedSeq))
				return FitResult::Stale;
			if (f->w != w || f->h != h || f->B != B || f->scale != scale || f->codeUnit != codeUnit || f->component != component)
				return FitResult::WrongSize;
			if (!SameRect(f->active, expectedRect, w, h))
				return FitResult::WrongSize;
			return FitResult::Fits;
		}

		inline bool Fits(const Frame* f, int w, int h, int B, double scale, double codeUnit, int component,
			uint64_t expectedSeq = kAnySeq, const ActiveRect& expectedRect = ActiveRect{})
		{
			return CheckFit(f, w, h, B, scale, codeUnit, component, expectedSeq, expectedRect) == FitResult::Fits;
		}

		// The storage a Compute really uses. Compact is refused (Full instead, visibly) when it would be wrong:
		//  - the plane is not UNORM/UINT: a float plane can hold blacker-than-black / whiter-than-white that the unorm
		//    base of the compact layout would clamp;
		//  - 1 / codeUnit > 4096 (more than 12 bits of codes): the fp16 s1/s2 would lose precision (and overflow).
		struct StorageChoice
		{
			GrainSplit::Storage storage = GrainSplit::Storage::Full;
			bool downgraded = false;
			std::string why;
		};

		inline StorageChoice ChooseStorage(GrainSplit::Storage requested, pl_fmt planeFormat, double codeUnit)
		{
			StorageChoice c;
			c.storage = requested;
			if (requested != GrainSplit::Storage::Compact)
				return c;
			if (!planeFormat || !(planeFormat->type == PL_FMT_UNORM || planeFormat->type == PL_FMT_UINT))
				c.why = "the plane is not an integer format (compact would clamp blacker-than-black and whiter-than-white)";
			else if (!(codeUnit > 0.0) || 1.0 / codeUnit > 4096.0)
				c.why = "more than 12 bits of codes (compact fp16 would lose precision)";
			if (!c.why.empty())
			{
				c.storage = GrainSplit::Storage::Full;
				c.downgraded = true;
			}
			return c;
		}

		inline FallbackCatalog::Decision StorageFallback(const StorageChoice& c)
		{
			if (!c.downgraded)
				return FallbackCatalog::Released("grain split storage");
			return FallbackCatalog::Engaged("grain split storage", "compact refused, using full: " + c.why);
		}

		// A requested Options::unit6SingleG1 that could not run (Unit-5 ran instead) is a visible fallback: "" = none.
		inline FallbackCatalog::Decision Unit6Fallback(const std::string& why)
		{
			if (why.empty())
				return FallbackCatalog::Released("grain split unit6");
			return FallbackCatalog::Engaged("grain split unit6", "Unit-6 single-G1 refused, using Unit-5: " + why);
		}

		// Output textures supplied by the caller (a skeleton node's slot); null = the Splitter owns them as before.
		// Full: split = w x h rgba32f, blocks = bw x bh rgba32f. Compact: split = w x h rg16f (A), splitB = w x h rg16 unorm
		// (B), blocks = bw x bh rgba32f (both layouts). Optional `low` = half-size rg32f (Gb, G6 in codes). Never destroyed by the Splitter.
		struct Targets { pl_tex split = nullptr, splitB = nullptr, blocks = nullptr, low = nullptr; };

		// Intermediates supplied by the caller: all five or none, and never with an arena. tmp + low = half size (HalfOf w x
		// HalfOf h), two-channel float; part = the grain level pass's partial sums and quiet = the block grid, four-channel float;
		// level = the levelBins x 1 noise level table, four-channel float. Never destroyed by the Splitter (the context entry below
		// makes them through a fill's GPU context).
		struct Scratch
		{
			pl_tex tmp = nullptr, low = nullptr, part = nullptr, quiet = nullptr, level = nullptr;
			bool Any() const { return tmp || low || part || quiet || level; }
			bool All() const { return tmp && low && part && quiet && level; }
		};

		// Diagnostic/test: ChunkedOnly forces the 16x16 chunked STATS (the pre-fast-path kernel) for A/B timing and parity;
		// production leaves Auto.
		enum class StatsVariant : uint8_t { Auto = 0, ChunkedOnly = 1 };

		struct Options
		{
			GrainSplit::Storage storage = GrainSplit::Storage::Full;
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena = nullptr;   // intermediates; null = private textures
			Scratch scratch;    // caller-supplied intermediates (all or none; not with an arena); none = the arena or private textures
			Targets targets;
			uint64_t seq = 0;   // the source frame this split is for: stamped into Frame::seq
			pl_timer timer = nullptr;   // optional: device time of every pass (the skeleton dispatcher's cost measurement)
			// Active picture rect in plane pixels ([activeX0, activeX1) x [activeY0, activeY1)); empty = full plane.
			int activeX0 = 0, activeY0 = 0, activeX1 = 0, activeY1 = 0;
			// True for chroma planes (Cb/Cr): guards neutral-chroma bins (bin == levelBins/2, levelBins/2 - 1) against zero-energy bar collapse.
			bool isChroma = false;
			// Optional precomputed P1 half-res texture (kP1HalfLuma, same code scale as plane, uncropped component 0):
			// when valid, Step 0 reads it directly via HALF_FROM_P1_BODY instead of re-averaging 2x2 boxes from full-res plane.
			pl_tex p1Half = nullptr;
			// When true (or when targets.low != nullptr), stamps Frame::low with the computed half-res (Gb, G6) texture.
			bool keepLow = false;
			// Unit 6 (opt-in): compute the fine Gaussian G1 once (1D H in G1H + 1D V fused in STATS -> R32F g1 scratch) and reuse
			// it in a blur-free APPLY pass on the private-texture path (accounted by WorkingBytes(..., unit6SingleG1 = true);
			// arena and OwnerGpuContext paths keep their fixed scratch contracts).
			bool unit6SingleG1 = false;
			// Diagnostic/test: ChunkedOnly forces the 16x16 chunked STATS (the pre-fast-path kernel) for A/B timing and parity;
			// production leaves Auto. Disables both the Unit-5 and the Unit-6 whole-block STATS; no other pass changes.
			StatsVariant statsVariant = StatsVariant::Auto;
			// GSP-04: Optional horizontal scale factor (0.0 = isotropic, uses `scale` on both axes; > 0.0 = horizontal band sigmas
			// use `scaleX` while vertical sigmas use `scale`, e.g. 4:2:2 chroma where horizontal subsampling is 2x vertical).
			double scaleX = 0.0;
			// F183 + F87 (X-grain-td X-18): VariantKey range / planeForm / splitLaw axes for disambiguated ComputeOnce keying.
			uint8_t range = VpSkeleton::kRangeUnstamped;
			uint8_t planeForm = VpSkeleton::kPlaneFormClean;
			uint8_t splitLaw = VpSkeleton::kSplitLawSingle;
		};

		// THE size law of a Compute made through a fill's GPU context (Full layout): every texture it makes. The four working
		// intermediates have the shapes of ArenaRequests / WorkingBytes (one source, WorkingOf in GrainSplitGpu.cpp), plus the
		// levelBins x 1 level table and the two outputs (split w x h, blocks bw x bh). t2 / t4 are the device's two- and four-
		// channel float formats; the defaults (rg32f / rgba32f) size an owner's reserve before any device is asked. Bytes() is the
		// sum the context is granted; Valid() is false for a degenerate size or law (nothing is made then).
		struct ContextShapes
		{
			VpSkeleton::TexShape tmp, low, part, quiet, level, split, blocks;
			bool Valid() const
			{
				for (const VpSkeleton::TexShape* s : { &tmp, &low, &part, &quiet, &level, &split, &blocks })
					if (s->w == 0 || s->h == 0)
						return false;
				return true;
			}
			uint64_t Bytes() const
			{
				if (!Valid())
					return 0;
				uint64_t b = 0;
				for (const VpSkeleton::TexShape* s : { &tmp, &low, &part, &quiet, &level, &split, &blocks })
					b += VpSkeleton::ShapeBytes(*s);
				return b;
			}
		};
		// `rect` (B2): a crop's blocks, part and quiet are the rect grid ceil(rw/B) x ceil(rh/B); zeros = the plane's own grid.
		ContextShapes ContextShapesOf(int w, int h, int B, const Params& params, VpSkeleton::TexFormat t2 = VpSkeleton::TexFormat::RG32F,
			VpSkeleton::TexFormat t4 = VpSkeleton::TexFormat::RGBA32F, const ActiveRect& rect = ActiveRect{});

		// P3-OPPORTUNITY-1c: size law of a packed semi-planar vec2 CbCr ComputePair through a fill's GPU context (Full layout).
		// Shares one half-res RGBA32F tmp and one half-res RGBA32F low across Cb & Cr (exact same peak bytes as 2x ContextShapesOf,
		// so a 2-scalar fallback fits inside the identical reserve while normal devices run 7 dispatches instead of 14).
		struct ContextShapesPair
		{
			VpSkeleton::TexShape tmp, low;
			VpSkeleton::TexShape partCb, partCr, quietCb, quietCr, levelCb, levelCr;
			VpSkeleton::TexShape splitCb, splitCr, blocksCb, blocksCr;
			bool Valid() const
			{
				for (const VpSkeleton::TexShape* s : { &tmp, &low, &partCb, &partCr, &quietCb, &quietCr, &levelCb, &levelCr, &splitCb, &splitCr, &blocksCb, &blocksCr })
					if (s->w == 0 || s->h == 0)
						return false;
				return true;
			}
			uint64_t Bytes() const
			{
				if (!Valid())
					return 0;
				uint64_t b = 0;
				for (const VpSkeleton::TexShape* s : { &tmp, &low, &partCb, &partCr, &quietCb, &quietCr, &levelCb, &levelCr, &splitCb, &splitCr, &blocksCb, &blocksCr })
					b += VpSkeleton::ShapeBytes(*s);
				return b;
			}
		};
		ContextShapesPair ContextShapesOfPair(int w, int h, int B, const Params& params, VpSkeleton::TexFormat t2 = VpSkeleton::TexFormat::RG32F,
			VpSkeleton::TexFormat t4 = VpSkeleton::TexFormat::RGBA32F, const ActiveRect& rect = ActiveRect{});

		// What a context Compute keeps: the keep-alive of each texture still read (after a successful Compute: split and blocks
		// only, GF-P1 S6; the context's device frees each once the last holder lets go: never the Splitter, never the caller)
		// and their bytes.
		struct ContextHold
		{
			std::vector<std::shared_ptr<void>> keep;
			uint64_t bytes = 0;
		};

		// Which STATS pass variant the last step-0 run dispatched (test/diagnostic engagement query, P6-GRAIN M-13).
		enum class StatsPath : uint8_t { None = 0, Chunked = 1, Whole32 = 2, Unit6Chunked = 3, Unit6Whole32 = 4 };
		// F183 + F87: ComputeOnce variant hash for U1 grain split (keyed by dims, component, flags, B, scales,
		// active rect, range, planeForm, and splitLaw — never raw pl_tex pointers).
		uint64_t U1ComputeOnceVariant(pl_tex plane, int component, bool isChroma, bool isPair, int B,
			double scale, double scaleX, const ActiveRect& rect,
			uint8_t range = VpSkeleton::kRangeUnstamped, uint8_t planeForm = VpSkeleton::kPlaneFormClean,
			uint8_t splitLaw = VpSkeleton::kSplitLawSingle);

		class Splitter
		{
		public:
			Splitter() = default;
			~Splitter() = default;   // textures belong to the gpu: Release
			Splitter(const Splitter&) = delete;
			Splitter& operator=(const Splitter&) = delete;

			// The split of `plane` (component `component`, 0..3) whose values are codes x codeUnit. scale multiplies
			// the sigmas, B is the block edge in plane pixels. False (with LastError) on any failure.
			bool Compute(pl_gpu gpu, pl_dispatch dispatch, pl_tex plane, int component, double codeUnit, double scale, int B,
				const Params& params = Params());
			// The same with a storage layout, the scratch arena for the intermediates and caller-supplied outputs.
			// Options() = the call above, byte for byte. Arena shortage: false, ScratchShort() true, LastError "scratch memory
			// short (grain split)..." (no private temporaries are made instead; the caller falls back visibly).
			bool Compute(pl_gpu gpu, pl_dispatch dispatch, pl_tex plane, int component, double codeUnit, double scale, int B,
				const Params& params, const Options& options);
			// The same split made ENTIRELY through a fill's GPU context (core/SkeletonAcquire.h OwnerGpuContext; valid during the
			// fill only). R19-27: no device handle is taken. The passes run on the context's dispatch (house form, at the call),
			// the shared-memory check uses ctx.MaxSharedMemory(), and every texture (both outputs, the four intermediates and
			// the level table: ContextShapesOf, rg32f / rgba32f) is ctx.Allocate'd, accounted against the fill's reserve. The
			// made textures are validated by their formats (no device lookup). On success `hold` keeps only the two outputs
			// (split, blocks; GF-P1 S6): the five scratch textures are let go after the last pass (the device retires them and
			// frees them at FlushReleases), and `hold.bytes` is the outputs' bytes; the context's Used() stays the seven-texture
			// peak. Full layout, no arena, no private texture (Release has nothing to free). False with LastError on any refusal
			// (a closed context, an unknown shared-memory limit, an allocation over the reserve: the context's reason), and
			// `hold` is then empty. Out() is valid while `hold` is held. Byte-identical to Compute(gpu, dispatch, plane, ...,
			// Options{seq}) on the same inputs (GrainUnitGpuTests::GrainUnitContextEntryEqualsCompute).
			bool Compute(VpSkeleton::OwnerGpuContext& ctx, pl_tex plane, int component, double codeUnit, double scale, int B,
				const Params& params, uint64_t seq, ContextHold& hold,
				int activeX0 = 0, int activeY0 = 0, int activeX1 = 0, int activeY1 = 0, bool isChroma = false,
				GrainSplit::Storage requestedStorage = GrainSplit::Storage::Full,
				uint8_t range = VpSkeleton::kRangeUnstamped, uint8_t planeForm = VpSkeleton::kPlaneFormDefault,
				uint8_t splitLaw = VpSkeleton::kSplitLawSingle);
			// P3-OPPORTUNITY-1c: packed semi-planar vec2 CbCr split (reads uvPlane .xy once per pixel across 7 dispatches
			// instead of 14; falls back cleanly to 2 scalar splits if packed shared-memory exceeds device maxShmem).
			bool ComputePair(pl_gpu gpu, pl_dispatch dispatch, pl_tex uvPlane, double codeUnit, double scale, int B,
				const Params& params, const Options& options, Frame& outCb, Frame& outCr);
			// Context-backed packed semi-planar vec2 CbCr split (Full layout; `isChroma` is always true). `hold` pins only
			// the 4 output textures (splitCb, blocksCb, splitCr, blocksCr) after releasing the 8 scratch keep-alives.
			bool ComputePair(VpSkeleton::OwnerGpuContext& ctx, pl_tex uvPlane, double codeUnit, double scale, int B,
				const Params& params, uint64_t seq, ContextHold& hold, Frame& outCb, Frame& outCr,
				int activeX0 = 0, int activeY0 = 0, int activeX1 = 0, int activeY1 = 0,
				uint8_t range = VpSkeleton::kRangeUnstamped, uint8_t planeForm = VpSkeleton::kPlaneFormDefault,
				uint8_t splitLaw = VpSkeleton::kSplitLawSingle);
			// The seven passes of Compute as separate calls (70b lane form: one chunk per pass): Step(0..6) with the SAME arguments
			// and options on every call records exactly Compute's dispatches in order (half, low, grain level per chunk, per-block reduce, noise level, minimum, Wiener
			// share), so Compute == the step loop byte for byte. sigmaBase and sigmaLow x scale must be >= GrainSplit::kV3MinLowSigma
			// ("invalid law" otherwise); a device whose shared memory is below the passes' need is refused with the numbers. Step 0 validates and resolves the outputs and intermediates
			// (private textures survive between steps and gaps; with options.arena the CALLER holds the arena scope kArenaScope
			// across the seven steps); Out() is valid after step 6. A failing or out-of-order step returns false and ends the run.
			static constexpr uint32_t StepCount() { return 7; }
			bool Step(pl_gpu gpu, pl_dispatch dispatch, pl_tex plane, int component, double codeUnit, double scale, int B, const Params& params,
				const Options& options, uint32_t step);
			// The scratch-arena requests of one Compute (scope kArenaScope, owner "grain_split", T0): two half-size rg32f planes,
			// the rgba32f per-(sub-block, chunk) partial sums of the grain level pass and the rgba32f block grid (the same for both layouts).
			static std::vector<VpSkeleton::ArenaRequest> ArenaRequests(pl_gpu gpu, int w, int h, int B, GrainSplit::Storage storage,
				int subBlocks = DefaultParams().subBlocks);
			bool ScratchShort() const { return m_scratchShort; }
			// "" or why the requested Compact storage was replaced by Full (ChooseStorage); StorageDecision() is the
			// FallbackCatalog entry (engaged while the last Compute had to fall back).
			const std::string& StorageNote() const { return m_storageNote; }
			FallbackCatalog::Decision StorageDecision() const
			{
				StorageChoice c;
				c.downgraded = !m_storageNote.empty();
				c.why = m_storageNote;
				return StorageFallback(c);
			}
			const Frame& Out() const { return m_out; }
			// Private VRAM currently held by Unit-6 full-res R32F scratch textures (m_g1H + m_g1); 0 when inactive or released.
			size_t Unit6ScratchBytes() const { return m_unit6ScratchBytes; }
			// "" or why a requested Options::unit6SingleG1 ran as Unit-5 (cleared at every Begin and Release);
			// Unit6Decision() is the FallbackCatalog entry (engaged while the last Compute had to decline).
			const std::string& Unit6Note() const { return m_unit6Note; }
			FallbackCatalog::Decision Unit6Decision() const { return Unit6Fallback(m_unit6Note); }
			// STATS variant of the last run (None before a run, after a failure or Release); P6-GRAIN M-13 test/diagnostic query.
			StatsPath LastStatsPath() const { return m_lastStatsPath; }
			void Release(pl_gpu gpu);
			const std::string& LastError() const { return m_error; }

		private:
			// The run of the step API: set by step 0, cleared after the last step or on a failure.
			struct Run
			{
				bool active = false;
				uint32_t next = 0;
				bool compact = false;
				bool unit6 = false;
				GrainSplit::Storage storage = GrainSplit::Storage::Full;
				pl_gpu gpu = nullptr;
				int w = 0, h = 0, B = 0, bw = 0, bh = 0;
				pl_tex tmp = nullptr, low = nullptr, part = nullptr, quiet = nullptr, level = nullptr, blocks = nullptr, outFull = nullptr, outA = nullptr, outB = nullptr;
				pl_tex g1H = nullptr, g1 = nullptr;
			};
			// What a run knows of its device: the handle for the private-texture and format paths (null on the context entry,
			// which supplies every texture), and the compute shared-memory limit (bytes).
			struct Device
			{
				pl_gpu gpu = nullptr;
				uint64_t maxShmem = 0;
			};
			bool StepOn(const Device& dev, pl_dispatch dispatch, pl_tex plane, int component, double codeUnit, double scale, int B,
				const Params& params, const Options& options, uint32_t step);
			bool Begin(const Device& dev, pl_dispatch dispatch, pl_tex plane, int component, double codeUnit, int B, const Params& params,
				const Options& options, double scale);
			bool RunPairOn(const Device& dev, pl_dispatch dispatch, pl_tex uvPlane, double codeUnit, double scale, int B,
				const Params& params, const Options& options, bool compact, GrainSplit::Storage storage,
				pl_tex tmp, pl_tex low, pl_tex part0, pl_tex part1, pl_tex quiet0, pl_tex quiet1, pl_tex level0, pl_tex level1,
				pl_tex blocks0, pl_tex blocks1, pl_tex out0A, pl_tex out0B, pl_tex out1A, pl_tex out1B, Frame& outCb, Frame& outCr);
			Run m_run;
			pl_gpu m_ownerGpu = nullptr;
			pl_tex m_tmp = nullptr, m_low = nullptr, m_part = nullptr, m_quiet = nullptr, m_level = nullptr, m_blocks = nullptr, m_outFull = nullptr, m_outA = nullptr, m_outB = nullptr;
			pl_tex m_g1H = nullptr, m_g1 = nullptr;
			size_t m_unit6ScratchBytes = 0;
			StatsPath m_lastStatsPath = StatsPath::None;
			pl_tex m_tmpPair = nullptr, m_lowPair = nullptr, m_partCr = nullptr, m_quietCr = nullptr, m_levelCr = nullptr, m_blocksCr = nullptr, m_outFullCr = nullptr, m_outACr = nullptr, m_outBCr = nullptr;
			Frame m_out;
			std::string m_error;
			bool m_scratchShort = false;
			std::string m_storageNote;
			std::string m_unit6Note;
		};

		// Bytes of one Splitter's working set at w x h, block edge B, `sub` sub-blocks per block axis: the four intermediates
		// of Splitter::ArenaRequests (built from the same shapes, so the two cannot drift): tmp + low (half-size rg32f, 8 B per
		// texel), part (the grain level pass's rgba32f partial sums, PartialSize = bw*sub*span x bh*sub*span, 16 B) and quiet
		// (the rgba32f block grid, 16 B). When `unit6SingleG1` is true, adds the two full-res R32F Unit-6 scratch planes
		// (`m_g1H` + `m_g1`, 2 * w * h * 4 B). The product textures are the caller's slots and the levelBins x 1 level table is
		// not counted. 0 for a degenerate size.
		uint64_t WorkingBytes(int w, int h, int B, int sub, bool unit6SingleG1 = false);

		// The Gaussian weights of GrainSplit::Gauss (radius max(1, ceil(3 sigma)), normalised over the taps).
		int GaussRadius(double sigma);
		double GaussWeight(int k, double sigma);

		// THE ONE READ ACCESSOR. GLSL prelude defining vec4 gs_fetch(ivec2 p) -> (s1, s2, f, base) in CODES and
		// vec2 gs_blocks(ivec2 b) -> (N, e3), for either layout. Full samplers: `split`, `gblocks`; Compact: `gs_a`, `gs_b`,
		// `gblocks` (libplacebo declares them from the descriptor names: BindView supplies them; do not declare uniforms).
		// Modifier accessors (same prelude): vec2 gs_energies(ivec2 b) -> (e1, e2) block means of d1^2, d2^2 (codes^2) or (-1, -1)
		// when the layout has none (Full); float gs_tilt(ivec2 b) = log2((e1 + 1e-3) / (e2 + 1e-3)) (0 when unavailable);
		// `#define GS_HAS_ENERGIES 1|0` tells a shader which. A reader treats "unavailable" as absent and derives its own.
		std::string ViewGlsl(GrainSplit::Storage storage, double codeUnit); std::string ViewGlslCr(GrainSplit::Storage storage, double codeUnit);
		// Appends the sampled descriptors ViewGlsl reads (Full: split, gblocks; Compact: gs_a, gs_b, gblocks).
		void BindView(const Frame& f, std::vector<pl_shader_desc>& out); void BindViewCr(const Frame& f, std::vector<pl_shader_desc>& out);
		// F34 M4: THE ONE unified pixel accessor for every luma P10 pixel reader (VpDebander, TdHost, ChromaCfl).
		// Returns the PIXELS of the frame's latched form:
		//   - When f.HasMultiFrameSplit() (kSplitLawMulti): gs_fetch(p) returns (multiCleanD, 0, f, base),
		//     gs_clean_d(p) returns multiCleanD, and gs_grain_d(p) returns multiGrainD.
		//   - When Single: gs_fetch(p) returns (s1, s2, f, base), gs_clean_d(p) returns s1 + s2, gs_grain_d(p) returns 0.0.
		std::string ViewGlslPixels(const Frame& f);
		void BindViewPixels(const Frame& f, std::vector<pl_shader_desc>& out);

		// THE EXPLICIT FIELD TABLE of both layouts (owner decision: one main map plus small modifier fields). Base = the main
		// split map (s1, s2, base); Modifiers = what steers a derivation: per-pixel Wiener share f, per-block grain level N,
		// focus-band energy e3 and, in Compact only, the block mean band energies e1, e2 (the spectral tilt is DERIVED from them:
		// gs_tilt = log2((e1 + 1e-3) / (e2 + 1e-3)), never stored). Full leaves blocks.zw at 0: gs_energies returns (-1, -1) and
		// gs_tilt 0 there (GS_HAS_ENERGIES 0) and readers derive their own.
		enum class FieldRole : uint8_t { Base, Modifier };
		enum class FieldDomain : uint8_t { Pixel, Block };

		struct GrainField
		{
			const char* name;
			FieldRole role;
			FieldDomain domain;
			const char* textureFull;      // texture and channel in the Full layout ("-" = not stored)
			const char* textureCompact;   // ... and in the Compact layout
		};

		inline const GrainField* GrainFieldTable(size_t* count)
		{
			static const GrainField kTable[] = {
				{ "s1", FieldRole::Base, FieldDomain::Pixel, "split.x", "A.x" },
				{ "s2", FieldRole::Base, FieldDomain::Pixel, "split.y", "A.y" },
				{ "base", FieldRole::Base, FieldDomain::Pixel, "split.w", "B.y (x codeUnit)" },
				{ "f", FieldRole::Modifier, FieldDomain::Pixel, "split.z", "B.x" },
				{ "N", FieldRole::Modifier, FieldDomain::Block, "blocks.x", "blocks.x" },
				{ "e3", FieldRole::Modifier, FieldDomain::Block, "blocks.y", "blocks.y" },
				{ "e1", FieldRole::Modifier, FieldDomain::Block, "-", "blocks.z" },
				{ "e2", FieldRole::Modifier, FieldDomain::Block, "-", "blocks.w" },
			};
			if (count) *count = sizeof(kTable) / sizeof(kTable[0]);
			return kTable;
		}

		// FNV-1a 64 of the pass texts (headers and bodies of half, down, low_s, stats, minimum, apply; carriage returns
		// skipped), in that order. A test pins it: any intended change of the law bumps GrainSplit::kUnitVersion AND this pin
		// (v3: WAIVER-P10V3-01 replaced the pre-SA2 v2 pin).
		uint64_t FullShaderFingerprint();

		// Caller-owned tiny scratch textures for WarmUpLaneShaders (never stored or destroyed by grain_split).
		struct WarmUpTextures
		{
			pl_tex src = nullptr;       // R16 unorm (sampleable)
			pl_tex tmp = nullptr;       // RG32F (sampleable | storable)
			pl_tex low = nullptr;       // RG32F (sampleable | storable)
			pl_tex part = nullptr;      // RGBA32F (sampleable | storable)
			pl_tex quiet = nullptr;     // RGBA32F (sampleable | storable)
			pl_tex level = nullptr;     // RGBA32F (sampleable | storable)
			pl_tex blocks = nullptr;    // RGBA32F (sampleable | storable)
			pl_tex outFull = nullptr;   // Full: RGBA32F (storable); Compact: unused
			pl_tex outA = nullptr;      // Compact: RG16F (storable); Full: unused
			pl_tex outB = nullptr;      // Compact: RG16 unorm (storable); Full: unused
		};

		// One-shot warm-up of the 7 Unit-5 lane compute shaders for `(w, h, B, scale, codeUnit, params, storage)`
		// into `pl_cache` using tiny caller-owned scratch textures (1x1 workgroup per pass; zero Splitter state,
		// product-slot, or ComputeOnce side effects). Returns false with `error` populated on failure.
		bool WarmUpLaneShaders(pl_gpu gpu, pl_dispatch dispatch, int w, int h, int component, double codeUnit, double scale,
			int B, const Params& params, GrainSplit::Storage storage, const WarmUpTextures& tex, std::string& error);
	}
}
