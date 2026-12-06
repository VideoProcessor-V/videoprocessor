// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// input.source_analysis/regions: the CROP variant of kP11RegionBlockStats (E3b) and, since CF-D A, its FULL-PLANE sized key.
// An owner fill over the lane kernel's own P11 stats
// pass (RegionEvidence::StatsPassTapHeaderGlsl / StatsPassTapGlsl, the shader the lane runs), re-anchored on a rect by three runtime
// text replacements (the base GLSL strings and their pinned fingerprints are untouched): the block grid starts at the rect origin
// (grid = ceil(rectW / B) x ceil(rectH / B)), a block is clipped to the rect, and every tap clamp-replicates at the rect edge
// (re_y already clamps to re_rect_lo / re_rect_hi), so the pass never reads outside the rect. Input: the P13 luma plane, MSB-aligned
// into an R16 tap by the lane's own BuildTapFromP13Luma (the same eligibility as the lane's P13 lookup, else a visible decline).
//
// Product: P11CropProduct (the rect it was made for = the stamp, the block edge, the grid and the six rgba32f terms of the lane layout
// re_s0..re_s5). Readers MUST compare `rect` with the one they asked for (P11CropMatches) before reading a term. The default key and
// the DEFAULT key (no size, no crop) declines: the lane slot serves it. The SIZED full-plane key (P11VariantFor(w, h) with no rect: size
// axis only) is served by the same kernel with the whole-plane rect (no second kernel, no copied text): it answers a reader when no lane
// slot does (analysis_lane off, the default), so the debander needs no private tensor. The product's stamp is the explicit full rect.
// Visible limits, on the product (`note`): the stats pass runs
// with the default display facts (terms 3 zw / 4 z; the tensor, term 1, which the readers use, does not depend on them).
// E3b-2: the grain-split bands (re_s2 band energies, re_s4.w grain level) come from the P10 CROP blocks of the SAME rect (the E3a
// owner variant, GrainSplit::Gpu::VariantFor(..., rect), no split of its own): the P10 crop blocks are anchored at the rect origin (B2),
// so each crop block reads the P10 block that CONTAINS it (nesting: the P10 edge is a multiple of this edge, both lattices start at the
// rect origin; no centre-pixel approximation). A rect with no usable P10 crop blocks keeps
// re_have_split 0 and says why on the product note (P11CropProduct::bands false). BandTexturesOf hands the readers the band terms.
// kP12LightLevel's crop owner is regions/P12CropFill.h (computed from this product).

#include <VP-V/core/LumaWeights.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuProducts.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuRegionKernel.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidenceGlsl.h>
#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>
#include <VP-V/modules/repair/grain_split/GrainLevelGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/modules/scaling/rebase/RebasedPlanes.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/custom.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace Vpv
{
	namespace Regions
	{
		static constexpr const char* kP11CropUnit = "input/source_analysis/regions";   // the catalog's kP11 owner (ProductCatalog.h)
		static constexpr size_t kP11CropTerms = 6;
		static constexpr size_t kP11CropTensorTerm = 1;   // re_s1 = (jxx, jyy, jxy, lap_e), as the lane's kP11TensorTerm

		// The CROP variant's keys (plane 0, size = the luma plane, crop = the rect exactly); a full rect is the default key.
		// `stage` (CF-D D2): 0 = the source planes, StageAfter(scaling.rebase) = the re-based slot planes (w x h = that plane's size).
		inline VpSkeleton::VariantKey P11VariantFor(int w, int h, const GrainSplit::Gpu::ActiveRect& rect = GrainSplit::Gpu::ActiveRect{},
			uint8_t stage = 0)
		{
			VpSkeleton::VariantKey k;
			k.stage = stage;
			k.width = w > 0 ? static_cast<uint32_t>(w) : 0u;
			k.height = h > 0 ? static_cast<uint32_t>(h) : 0u;
			GrainSplit::Gpu::ApplyRectToKey(k, rect, w, h);
			return k;
		}
		inline VpSkeleton::VariantKey P12VariantFor(int w, int h, const GrainSplit::Gpu::ActiveRect& rect = GrainSplit::Gpu::ActiveRect{},
			uint8_t stage = 0)
		{
			return P11VariantFor(w, h, rect, stage);
		}

		struct P11CropProduct
		{
			GrainSplit::Gpu::ActiveRect rect;   // the stamp: the rect this product was made for (plane pixels)
			int block = 0;                      // the block edge B (RegionEvidence::BlockSizeFor(plane height))
			int gw = 0, gh = 0;                 // the rect-anchored grid: ceil(rectW / B) x ceil(rectH / B), origin rect.x0 / y0
			pl_tex terms[kP11CropTerms] = { nullptr, nullptr, nullptr, nullptr, nullptr, nullptr };
			bool bands = false;                 // true when the P10 crop blocks of this rect were bound (terms 2 / 4.w carry the split)
			std::string note;                   // the visible limits of this product (never empty)
		};

		// A reader's view of an Acquired crop product (null when the result holds none).
		inline const P11CropProduct* P11CropOf(const VpSkeleton::AcquireResult& r)
		{
			return r.Ok() && r.gpu.resource != nullptr ? static_cast<const P11CropProduct*>(r.gpu.resource) : nullptr;
		}
		// The reader's stamp check: the product is for exactly the rect asked (False = decline visibly, never read it).
		inline bool P11CropMatches(const P11CropProduct& p, const GrainSplit::Gpu::ActiveRect& want)
		{
			return p.rect.x0 == want.x0 && p.rect.y0 == want.y0 && p.rect.x1 == want.x1 && p.rect.y1 == want.y1 && p.gw > 0 && p.gh > 0;
		}

		// The band-energy view of a crop product (re_s2 band energies, re_s4 with the grain level in w): hasBands only when the
		// product bound the P10 crop blocks (else DetailPulse keeps its visible decline; a reader never reads zeros as bands).
		inline VpLaneProducts::P11BandTextures BandTexturesOf(const P11CropProduct& p)
		{
			VpLaneProducts::P11BandTextures t;
			t.s2 = p.terms[2];
			t.s4 = p.terms[4];
			t.hasBands = p.bands && t.s2 != nullptr && t.s4 != nullptr;
			return t;
		}

		namespace P11CropDetail
		{
			inline int CellsOf(int extent, int B) { return (extent + B - 1) / B; }

			// The rect a sized key asks for: the crop rect, or the whole plane (a sized key without a crop is the full-plane key).
			inline GrainSplit::Gpu::ActiveRect RectOfSizedKey(const VpSkeleton::VariantKey& v, int w, int h)
			{
				GrainSplit::Gpu::ActiveRect r = GrainSplit::Gpu::RectOfKey(v, w, h);
				if (GrainSplit::Gpu::IsFull(r, w, h))
				{
					r.x0 = 0;
					r.y0 = 0;
					r.x1 = w;
					r.y1 = h;
				}
				return r;
			}

			// The reserve of a sized variant (crop or full plane): the R16 tap (2 B/px), the 1 x 1 bands stand-in and the six rgba32f grids.
			inline uint64_t ReserveFor(const VpSkeleton::VariantKey& v)
			{
				if (v.width == 0 || v.height == 0 || v.plane != 0)
					return 0;
				const GrainSplit::Gpu::ActiveRect r = RectOfSizedKey(v, int(v.width), int(v.height));
				const int B = RegionEvidence::BlockSizeFor(int(v.height));
				const uint64_t cells = uint64_t(CellsOf(r.x1 - r.x0, B)) * uint64_t(CellsOf(r.y1 - r.y0, B));
				return uint64_t(v.width) * v.height * 2u + 16u + cells * 16u * kP11CropTerms;
			}

			// The lane's stats pass text, re-anchored on the rect (see the file header). A missing pattern appends #error (visible).
			inline std::string CropBodyGlsl()
			{
				using RegionEvidence::GlslReplaceOnce;
				std::string s = RegionEvidence::StatsPassTapGlsl();
				s = GlslReplaceOnce(s, "ivec2 grid = (re_frame + ivec2(re_block - 1)) / re_block;",
					"ivec2 grid = (re_rect_hi - re_rect_lo + ivec2(re_block - 1)) / re_block;");
				s = GlslReplaceOnce(s, "ivec2 f0 = blk * re_block;", "ivec2 f0 = re_rect_lo + blk * re_block;");
				s = GlslReplaceOnce(s, "ivec2 f1 = min(f0 + ivec2(re_block), re_frame);", "ivec2 f1 = min(f0 + ivec2(re_block), re_rect_hi);");
				// The P10 block (rect-anchored, edge re_band_block, a multiple of re_block) that contains this crop block;
				// .zwyx swizzle normalized by re_band_e_scale = 2^(2*(10 - p10Depth)) into Q6 10-bit code^2 units
				// (1.0 on 10-bit = 0 ULP identical; matches analysis_lane's P11 unit contract on 8/10/12-bit sources).
				return GlslReplaceOnce(s, "texelFetch(re_bands, blk, 0).zwyx",
					"(texelFetch(re_bands, clamp((blk * re_block) / re_band_block, ivec2(0), re_band_grid - ivec2(1)), 0).zwyx * re_band_e_scale)");
			}

			// CF-D D3: the luma-equivalent Y' of a one-plane RGB frame as the lane's R16 tap (the Q6 axis: a 10-bit studio code x 64 / 65535). Full-range
			// RGB maps like the analysis domain (AnalysisLumaDomain.h FullLumaToLimited): code10 = 64 + 876 * Y' (Y' = the weighted sum as a fraction of the
			// full code range); limited-range RGB is already in studio codes: code_D x 2^(16 - D) / 65535. Nothing is clamped here: the R16 store is the
			// tap's only range, which holds 10-bit codes -0.0 .. 1023 (headroom above white and below black for the sub-black / super-white values).
			inline const char* RgbTapBodyGlsl()
			{
				return "ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
				       "ivec2 sz = imageSize(tap_out);\n"
				       "if (p.x >= sz.x || p.y >= sz.y) return;\n"
				       "vec4 t = texelFetch(rgb_src, p, 0);\n"
				       "float y = rgb_w.x * t[rgb_c.x] + rgb_w.y * t[rgb_c.y] + rgb_w.z * t[rgb_c.z];\n"
				       "float code = y * rgb_inv_cu;\n"
				       "float tap = (rgb_full != 0) ? (64.0 + 876.0 * (code / rgb_max_code)) * (64.0 / 65535.0)\n"
				       "                           : code * rgb_msb_mul / 65535.0;\n"
				       "imageStore(tap_out, p, vec4(tap, 0.0, 0.0, 1.0));\n";
			}

			// The luma system of an RGB frame from its colour metadata (the primaries select the system; the numbers are the shared table's,
			// LumaCoeff::ForSystem). Untagged primaries take the table's default and say so on the product note.
			inline std::string RgbLumaWeights(const Vpv::Capture::SourcePlaneSet& f, double out[3])
			{
				enum pl_color_system sys = PL_COLOR_SYSTEM_BT_709;
				std::string how = "BT.709 weights";
				switch (f.color.primaries)
				{
				case PL_COLOR_PRIM_BT_2020:
					sys = PL_COLOR_SYSTEM_BT_2020_NC;
					how = "BT.2020 weights";
					break;
				case PL_COLOR_PRIM_BT_601_525:
				case PL_COLOR_PRIM_BT_601_625:
					sys = PL_COLOR_SYSTEM_BT_601;
					how = "BT.601 weights";
					break;
				case PL_COLOR_PRIM_UNKNOWN:
					how = "BT.709 weights (the frame's primaries are untagged)";
					break;
				default:
					break;
				}
				LumaCoeff::ForSystem(sys, f.color.primaries, out);
				return how + " from the frame's primaries";
			}

			struct Held
			{
				P11CropProduct product;
				std::vector<std::shared_ptr<void>> keep;   // the six outputs only (the tap and the stand-in are let go after the pass)
			};

			inline bool Decline(VpSkeleton::OwnerFillOutput& out, const std::string& why)
			{
				out.declineReason = "P11 crop: " + why;
				return false;
			}

			inline bool Fill(const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& memo, VpSkeleton::OwnerFillOutput& out)
			{
				const VpSkeleton::VariantKey& v = req.variant;
				if (req.gpu == nullptr || req.gpu->Gpu() == nullptr || req.gpu->Dispatch() == nullptr)
					return Decline(out, "no GPU context");
				if ((v.Axes() & ~(VpSkeleton::VariantKey::kAxisCrop | VpSkeleton::VariantKey::kAxisSize | VpSkeleton::VariantKey::kAxisStage)) != 0u
					|| v.width == 0 || v.height == 0)
					return Decline(out, "only a sized variant of the luma plane (size, with or without a crop, at stage 0 or after scaling.rebase) "
						"is served; the lane slot serves the default");
				// The plane the key's stage names: P13 at stage 0, kRebasedPlanes after the re-base, the offered one-plane RGB frame.
				const VpRebase::RebasedPlanes::SourceSetRef src =
					VpRebase::RebasedPlanes::AcquireSourceSet(memo, req.host, req.seq, v.stage, 1, v.width, v.height);
				const Vpv::Capture::SourcePlaneSet* facts = src.facts;
				if (!src.Ok())
					return Decline(out, "no source luma for the frame (" + src.why + ")");
				const pl_tex luma = src.first;
				const int w = luma->params.w, h = luma->params.h;
				if (w <= 0 || h <= 0 || uint32_t(w) != v.width || uint32_t(h) != v.height)
					return Decline(out, "the source luma is not the requested size");
				// CF-D D3: a one-plane RGB frame has no luma plane: its luma-equivalent Y' (weights from the frame's colour metadata) is the tap.
				const bool rgb = facts->rgb;
				int rgbComp[3] = { 0, 1, 2 };
				double rgbWeights[3] = { 0.0, 0.0, 0.0 };
				double rgbCodeUnit = 0.0;
				std::string rgbHow;
				int sampleDepth = facts->repr.bits.sample_depth;
				int colorDepth = facts->repr.bits.color_depth > 0 ? facts->repr.bits.color_depth : 10;
				int bitShift = facts->repr.bits.bit_shift;
				if (rgb)
				{
					if (luma->params.format == nullptr || luma->params.format->num_components < 3 || !luma->params.sampleable)
						return Decline(out, "the RGB plane has fewer than three components or is not sampleable (no luma-equivalent can be made)");
					for (int ch = 0; ch < 3; ++ch)
					{
						rgbComp[ch] = VpRebase::RebasedPlanes::ComponentOfChannel(*facts, 0, ch);
						if (rgbComp[ch] < 0 || rgbComp[ch] >= luma->params.format->num_components)
							return Decline(out, "an RGB channel is not in the plane's component mapping (no luma-equivalent can be made)");
					}
					if (colorDepth < 8 || colorDepth > 16)
						return Decline(out, "the RGB frame's colour depth is outside 8..16 bits (the tap's code axis)");
					rgbCodeUnit = VpvGpu::CodeUnit(luma, facts->repr.bits, colorDepth);
					if (!(rgbCodeUnit > 0.0))
						return Decline(out, "the RGB plane's code unit is unknown");
					rgbHow = RgbLumaWeights(*facts, rgbWeights);
				}
				// The lane's own P13 tap eligibility (SkeletonModule's P13 lookup): a plain 16-bit limited-range YCbCr luma plane.
				else if (facts->fullRange || luma->params.format == nullptr || luma->params.format->type != PL_FMT_UNORM
					|| luma->params.format->num_components != 1 || luma->params.format->component_depth[0] != 16)
					return Decline(out, "the source luma is not a 16-bit limited-range YCbCr plane (no tap can be built for it)");
				if (!rgb && ((sampleDepth != 0 && sampleDepth != 16) || colorDepth < 8 || colorDepth > 12 || bitShift < 0 || bitShift + colorDepth > 16))
					return Decline(out, "the source luma has a bit layout the tap pass does not unpack");
				const GrainSplit::Gpu::ActiveRect rect = RectOfSizedKey(v, w, h);
				const int B = RegionEvidence::BlockSizeFor(h);
				const int gw = CellsOf(rect.x1 - rect.x0, B), gh = CellsOf(rect.y1 - rect.y0, B);

				// The P10 crop blocks of this rect (the E3a owner variant): the bands of the crop grid. Any miss = no bands, said on the note.
				std::string bandsWhy;
				pl_tex p10Blocks = nullptr;
				int p10B = 0, p10Gw = 0, p10Gh = 0, p10Depth = 10;
				{
					const int depth = GrainSplit::LevelGpu::ColorDepthOf(facts->repr.bits);
					const double p10Scale = GrainSplit::LevelGpu::ScaleForHeight(h);
					const int p10Block = GrainSplit::Gpu::BlockFor(p10Scale);
					// An RGB frame has no luma split: its P10 serves the components (plane 1..3), not the Y' grid, so no bands are bound (said below).
					const VpSkeleton::AcquireResult split = rgb ? VpSkeleton::AcquireResult() : memo.Acquire(VpSkeleton::kP10GrainSplit, req.seq,
						VpSkeleton::AcquireForm::Gpu, GrainSplit::Gpu::VariantFor(w, h, p10Scale, depth, rect, v.stage));
					const GrainSplit::Gpu::Frame* gs = GrainSplit::Gpu::FrameOf(split);
					const double cu = VpvGpu::CodeUnit(luma, facts->repr.bits, depth);
					const GrainSplit::Gpu::FitResult fit = split.Ok() ? GrainSplit::Gpu::CheckFit(gs, w, h, p10Block, p10Scale, cu, 0, req.seq, rect)
						: GrainSplit::Gpu::FitResult::Missing;
					if (rgb)
						bandsWhy = "an RGB frame: the P10 split is per colour component, not on the luma-equivalent grid";
					else if (!split.Ok())
					{
						const std::string detail = memo.LastCause(VpSkeleton::kP10GrainSplit);
						bandsWhy = std::string("the P10 crop split is unavailable (") + VpSkeleton::Token(split.cause)
							+ (detail.empty() ? ")" : ": " + detail + ")");
					}
					else if (fit != GrainSplit::Gpu::FitResult::Fits)
						bandsWhy = "the P10 crop split does not fit this plane / rect / frame";
					else if (gs->blocks == nullptr || !gs->blocks->params.sampleable || gs->blocks->params.format == nullptr
						|| gs->blocks->params.format->num_components < 4 || gs->bw <= 0 || gs->bh <= 0 || gs->B <= 0)
						bandsWhy = "the P10 crop block energy texture is missing or unusable";
					else if (gs->B % B != 0 || gs->bw != CellsOf(rect.x1 - rect.x0, gs->B) || gs->bh != CellsOf(rect.y1 - rect.y0, gs->B))
						bandsWhy = "the P10 crop split is on another block lattice (edge " + std::to_string(gs->B) + " vs " + std::to_string(B) + ")";
					else
					{
						p10Blocks = gs->blocks;
						p10B = gs->B;
						p10Gw = gs->bw;
						p10Gh = gs->bh;
						p10Depth = depth;
					}
				}

				std::string why;
				VpSkeleton::GpuMemoHandle tap, stand;
				VpSkeleton::TexShape tapShape;
				tapShape.w = uint32_t(w);
				tapShape.h = uint32_t(h);
				tapShape.fmt = VpSkeleton::TexFormat::R16;
				VpSkeleton::TexShape standShape;
				standShape.w = 1u;
				standShape.h = 1u;
				standShape.fmt = VpSkeleton::TexFormat::RGBA32F;
				if (!req.gpu->Allocate(tapShape, tap, why) || !req.gpu->Allocate(standShape, stand, why))
					return Decline(out, why);
				if (rgb)
				{
					const float wv[3] = { float(rgbWeights[0]), float(rgbWeights[1]), float(rgbWeights[2]) };
					const float invCu = static_cast<float>(1.0 / rgbCodeUnit);
					const float maxCode = static_cast<float>(std::ldexp(1.0, colorDepth) - 1.0);
					const float msbMul = static_cast<float>(std::ldexp(1.0, 16 - colorDepth));
					const int fullRange = facts->fullRange ? 1 : 0;
					const pl_shader_desc rd[2] = { VpvGpu::Sampled("rgb_src", luma), VpvGpu::Storage("tap_out", static_cast<pl_tex>(tap.resource)) };
					const pl_shader_var rv[6] = { { pl_var_vec3("rgb_w"), wv, true }, { pl_var_ivec3("rgb_c"), rgbComp, true },
						{ pl_var_float("rgb_inv_cu"), &invCu, true }, { pl_var_int("rgb_full"), &fullRange, true },
						{ pl_var_float("rgb_max_code"), &maxCode, true }, { pl_var_float("rgb_msb_mul"), &msbMul, true } };
					if (!VpvGpu::Pass(static_cast<pl_dispatch>(req.gpu->Dispatch()), "VideoProcessor P11 RGB luma-equivalent tap", "", RgbTapBodyGlsl(), rd, 2, rv, 6, (w + 15) / 16, (h + 15) / 16))
						return Decline(out, "the RGB luma-equivalent tap pass failed");
				}
				else
				{
					const uint32_t msbShift = static_cast<uint32_t>(16 - colorDepth - bitShift);
					if (!VpLaneProducts::BuildTapFromP13Luma(static_cast<pl_dispatch>(req.gpu->Dispatch()), luma, static_cast<pl_tex>(tap.resource), msbShift))
						return Decline(out, "the tap pass failed");
				}

				const std::shared_ptr<Held> held = std::make_shared<Held>();
				VpSkeleton::TexShape grid;
				grid.w = uint32_t(gw);
				grid.h = uint32_t(gh);
				grid.fmt = VpSkeleton::TexFormat::RGBA32F;
				uint64_t bytes = 0;
				for (size_t t = 0; t < kP11CropTerms; ++t)
				{
					VpSkeleton::GpuMemoHandle term;
					if (!req.gpu->Allocate(grid, term, why))
						return Decline(out, why);
					held->product.terms[t] = static_cast<pl_tex>(term.resource);
					held->keep.push_back(term.keepAlive);
					bytes += term.bytes;
				}
				const int frame[2] = { w, h }, lo[2] = { rect.x0, rect.y0 }, hi[2] = { rect.x1, rect.y1 };
				const int block = B, transfer = 0, haveSplit = p10Blocks != nullptr ? 1 : 0;
				const int bandBlock = p10B > 0 ? p10B : 1, bandGrid[2] = { p10Gw > 0 ? p10Gw : 1, p10Gh > 0 ? p10Gh : 1 };
				// Convert native p10Depth-bit P10 band energies / grain variance into the Q6 10-bit code^2 contract of P11
				// (2^(2*(10 - p10Depth)): 16.0 on 8-bit, 1.0 on 10-bit [0 ULP], 1/16 on 12-bit — exact float32 powers of two).
				const float bandEScale = (p10Blocks != nullptr && p10Depth != 10)
					? static_cast<float>(std::ldexp(1.0, 2 * (10 - p10Depth)))
					: 1.0f;
				const RegionEvidence::VisibilityParams vp;
				const float vis[4] = { 100.0f, float(vp.displayPeakNits), float(vp.kneeShare), float(vp.weber) };
				const float dark = float(vp.darkNits);
				const pl_shader_var vars[11] = { { pl_var_ivec2("re_frame"), frame, true }, { pl_var_ivec2("re_rect_lo"), lo, true },
					{ pl_var_ivec2("re_rect_hi"), hi, true }, { pl_var_int("re_block"), &block, true },
					{ pl_var_int("re_transfer"), &transfer, true }, { pl_var_int("re_have_split"), &haveSplit, true },
					{ pl_var_vec4("re_vis"), vis, true }, { pl_var_float("re_dark"), &dark, true },
					{ pl_var_int("re_band_block"), &bandBlock, true }, { pl_var_ivec2("re_band_grid"), bandGrid, true },
					{ pl_var_float("re_band_e_scale"), &bandEScale, true } };
				const pl_shader_desc desc[8] = { VpvGpu::Sampled("re_src", static_cast<pl_tex>(tap.resource)),
					VpvGpu::Sampled("re_bands", p10Blocks != nullptr ? p10Blocks : static_cast<pl_tex>(stand.resource)),
					VpvGpu::Storage("re_s0", held->product.terms[0]),
					VpvGpu::Storage("re_s1", held->product.terms[1]), VpvGpu::Storage("re_s2", held->product.terms[2]),
					VpvGpu::Storage("re_s3", held->product.terms[3]), VpvGpu::Storage("re_s4", held->product.terms[4]),
					VpvGpu::Storage("re_s5", held->product.terms[5]) };
				const std::string body = CropBodyGlsl();
				if (!VpvGpu::Pass(static_cast<pl_dispatch>(req.gpu->Dispatch()), "VideoProcessor P11 crop region block statistics", RegionEvidence::StatsPassTapHeaderGlsl(),
						body.c_str(), desc, 8, vars, 11, (gw + 7) / 8, (gh + 7) / 8, 0, 8, 8))
					return Decline(out, "the stats pass failed to build or dispatch");
				held->product.rect = rect;
				held->product.block = B;
				held->product.gw = gw;
				held->product.gh = gh;
				held->product.bands = p10Blocks != nullptr;
				held->product.note = p10Blocks != nullptr
					? std::string("grain-split bands from the P10 crop blocks of this rect (rect-anchored lattice, P10 edge " + std::to_string(p10B)
						+ "); default display facts for terms 3 zw / 4 z")
					: "no grain-split bands for the crop grid (" + bandsWhy + "); default display facts for terms 3 zw / 4 z";
				if (rgb)
					held->product.note += "; luma-equivalent Y' of R, G, B, " + rgbHow;
				out.gpu.resource = &held->product;
				out.gpu.width = uint32_t(gw);
				out.gpu.height = uint32_t(gh);
				out.gpu.bytes = bytes;
				out.gpu.keepAlive = held;
				return true;
			}
		}

		inline VpSkeleton::OwnerFill MakeP11CropOwnerFill()
		{
			VpSkeleton::OwnerFill f;
			f.variantAxes = VpSkeleton::VariantKey::kAxisCrop | VpSkeleton::VariantKey::kAxisSize | VpSkeleton::VariantKey::kAxisStage;
			f.reserveFor = &P11CropDetail::ReserveFor;
			f.frameScoped = true;
			f.fill = [](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& memo, VpSkeleton::OwnerFillOutput& out) {
				return P11CropDetail::Fill(req, memo, out);
			};
			return f;
		}

		// Registers the crop owner once, at the first Entrance after the skeleton exists (the skeleton re-applies stored owner fills to
		// each new memo). A refused registration is shown on the Fallbacks status lines (readers then see VariantUndeclared and keep
		// their private path with the reason).
		class P11CropModule : public Hub::ISkeletonModule
		{
		public:
			const char* Name() const override { return "input.source_analysis.p11_crop_owner"; }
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
					demand->RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Gpu, kP11CropUnit, MakeP11CropOwnerFill());
				const bool ok = r == VpSkeleton::SkeletonMemo::Registration::Registered;
				registered_.store(ok, std::memory_order_release);
				std::lock_guard<std::mutex> g(mutex_);
				problem_ = ok ? std::string()
					: std::string("the P11 crop owner fill was not registered (not owner, not in catalog, duplicate or bad defaults)");
				return false;
			}
			void OnStatus(const RendererExtension::Context& ctx, RendererExtension::StatusKind kind, std::vector<std::string>& lines,
				const char*, const char*) override
			{
				if (kind != RendererExtension::StatusKind::Fallbacks || Hub::ExtensionHub::Instance().OriginalPathway(ctx.host))
					return;
				std::lock_guard<std::mutex> g(mutex_);
				if (!problem_.empty())
					lines.push_back("p11_crop_owner_unregistered: " + problem_);
			}

		private:
			std::atomic<bool> registered_{ false };
			mutable std::mutex mutex_;
			std::string problem_;
		};

		// Start-up only (HubBootstrap), after the skeleton module; idempotent.
		inline void RegisterP11CropModule()
		{
			static bool registered = false;
			if (registered)
				return;
			registered = true;
			Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Hub::ISkeletonModule>(new P11CropModule()));
		}
	}
}
