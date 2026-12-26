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
#include <VP-V/core/ProductGraph.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/drive/led_measure/NativeCopyReadback.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuProducts.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuRegionKernel.h>
#include <VP-V/modules/input/source_analysis/lane/LaneReadback.h>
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
#include <cstdint>
#include <cstring>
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
				       "float t0 = t[rgb_c.x], t1 = t[rgb_c.y], t2 = t[rgb_c.z];\n"
				       "if ((floatBitsToUint(t0) & 0x7f800000u) == 0x7f800000u) t0 = 0.0;\n"
				       "if ((floatBitsToUint(t1) & 0x7f800000u) == 0x7f800000u) t1 = 0.0;\n"
				       "if ((floatBitsToUint(t2) & 0x7f800000u) == 0x7f800000u) t2 = 0.0;\n"
				       "float y = rgb_w.x * t0 + rgb_w.y * t1 + rgb_w.z * t2;\n"
				       "if ((floatBitsToUint(y) & 0x7f800000u) == 0x7f800000u) y = 0.0;\n"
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
				// The lane's own fast P13 tap eligibility: a plain 16-bit limited-range 8..12-bit YCbCr luma plane.
				const bool fastP13Tap = !rgb && !facts->fullRange && luma->params.format != nullptr
					&& luma->params.format->type == PL_FMT_UNORM && luma->params.format->num_components == 1
					&& luma->params.format->component_depth[0] == 16 && (sampleDepth == 0 || sampleDepth == 16)
					&& colorDepth >= 8 && colorDepth <= 12 && bitShift >= 0 && bitShift + colorDepth <= 16;
				int yDepth = colorDepth;
				double yCodeUnit = 0.0;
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
				else if (!fastP13Tap)
				{
					if (luma->params.format == nullptr || luma->params.format->num_components < 1 || !luma->params.sampleable
						|| (luma->params.format->type != PL_FMT_UNORM && luma->params.format->type != PL_FMT_FLOAT))
						return Decline(out, "the source luma is not a sampleable UNORM or float YCbCr plane (no tap can be built for it)");
					const int compDepth = luma->params.format->component_depth[0];
					if (luma->params.format->type == PL_FMT_FLOAT)
						yDepth = facts->repr.bits.color_depth > 0 ? facts->repr.bits.color_depth : 10;
					else
						yDepth = facts->repr.bits.color_depth > 0 ? facts->repr.bits.color_depth
							: (sampleDepth > 0 ? sampleDepth : (compDepth > 0 ? compDepth : 10));
					if (yDepth < 8 || yDepth > 16)
						return Decline(out, "the source luma colour depth is outside 8..16 bits (the tap's code axis)");
					if (luma->params.format->type == PL_FMT_UNORM && (compDepth <= 0 || bitShift < 0 || bitShift + yDepth > compDepth))
						return Decline(out, "the source luma has a bit layout the tap pass does not unpack");
					yCodeUnit = VpvGpu::CodeUnit(luma, facts->repr.bits, yDepth);
					if (!(yCodeUnit > 0.0))
						return Decline(out, "the source luma plane's code unit is unknown");
				}
				const GrainSplit::Gpu::ActiveRect rect = RectOfSizedKey(v, w, h);
				const int B = RegionEvidence::BlockSizeFor(h);
				const int gw = CellsOf(rect.x1 - rect.x0, B), gh = CellsOf(rect.y1 - rect.y0, B);

				// The P10 crop blocks of this rect (the E3a owner variant): the bands of the crop grid. Any miss = no bands, said on the note.
				std::string bandsWhy;
				pl_tex p10Blocks = nullptr;
				VpSkeleton::FrameSplitForm latchedForm;
				int p10B = 0, p10Gw = 0, p10Gh = 0, p10Depth = 10;
				{
					const int depth = (!rgb && !fastP13Tap) ? yDepth : GrainSplit::LevelGpu::ColorDepthOf(facts->repr.bits);
					// A1 / A2 / S7 / F34: ONE shared scale law, ONE range rule, ONE FrameSplitFormOf helper across all P10 readers.
					const double p10Scale = GrainSplit::Gpu::LumaSplitScaleForHeight(h);
					const int p10Block = GrainSplit::Gpu::BlockFor(p10Scale);
					const uint8_t p10Range = GrainSplit::Gpu::RangeStampOf(facts->repr.levels, facts->fullRange);
					latchedForm = rgb
						? VpSkeleton::FrameSplitForm{}
						: GrainSplit::Gpu::FrameSplitFormOf(memo, req.seq);
					// An RGB frame has no luma split: its P10 serves the components (plane 1..3), not the Y' grid, so no bands are bound (said below).
					const VpSkeleton::AcquireResult split = rgb ? VpSkeleton::AcquireResult() : memo.Acquire(VpSkeleton::kP10GrainSplit, req.seq,
						VpSkeleton::AcquireForm::Gpu, GrainSplit::Gpu::VariantFor(w, h, p10Scale, depth, rect, v.stage,
							p10Range, VpSkeleton::kPlaneFormDefault, latchedForm.splitLaw));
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
				if (rgb || !fastP13Tap)
				{
					const float wv[3] = {
						rgb ? float(rgbWeights[0]) : 1.0f,
						rgb ? float(rgbWeights[1]) : 0.0f,
						rgb ? float(rgbWeights[2]) : 0.0f
					};
					const int yc[3] = {
						rgb ? rgbComp[0] : 0,
						rgb ? rgbComp[1] : 0,
						rgb ? rgbComp[2] : 0
					};
					const int tapDepth = rgb ? colorDepth : yDepth;
					const double tapCu = rgb ? rgbCodeUnit : yCodeUnit;
					const float invCu = static_cast<float>(1.0 / tapCu);
					const float maxCode = static_cast<float>(std::ldexp(1.0, tapDepth) - 1.0);
					const float msbMul = static_cast<float>(std::ldexp(1.0, 16 - tapDepth));
					const int fullRange = facts->fullRange ? 1 : 0;
					const pl_shader_desc rd[2] = { VpvGpu::Sampled("rgb_src", luma), VpvGpu::Storage("tap_out", static_cast<pl_tex>(tap.resource)) };
					const pl_shader_var rv[6] = { { pl_var_vec3("rgb_w"), wv, true }, { pl_var_ivec3("rgb_c"), yc, true },
						{ pl_var_float("rgb_inv_cu"), &invCu, true }, { pl_var_int("rgb_full"), &fullRange, true },
						{ pl_var_float("rgb_max_code"), &maxCode, true }, { pl_var_float("rgb_msb_mul"), &msbMul, true } };
					if (!VpvGpu::Pass(static_cast<pl_dispatch>(req.gpu->Dispatch()),
							rgb ? "VideoProcessor P11 RGB luma-equivalent tap" : "VideoProcessor P11 YCbCr luma tap",
							"", RgbTapBodyGlsl(), rd, 2, rv, 6, (w + 15) / 16, (h + 15) / 16))
						return Decline(out, rgb ? "the RGB luma-equivalent tap pass failed" : "the tap pass failed");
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
				const int transfer = (facts->color.transfer == PL_COLOR_TRC_PQ) ? 1
					: ((facts->color.transfer == PL_COLOR_TRC_HLG) ? 2 : 0);
				const int block = B, haveSplit = p10Blocks != nullptr ? 1 : 0;
				const int bandBlock = p10B > 0 ? p10B : 1, bandGrid[2] = { p10Gw > 0 ? p10Gw : 1, p10Gh > 0 ? p10Gh : 1 };
				// Convert native p10Depth-bit P10 band energies / grain variance into the Q6 10-bit code^2 contract of P11
				// (2^(2*(10 - p10Depth)) on limited range: 16.0 on 8-bit, 1.0 on 10-bit [0 ULP], 1/16 on 12-bit; (876/(2^D-1))^2 on full range).
				const double codeToQ6 = facts->fullRange
					? (876.0 / (std::ldexp(1.0, p10Depth) - 1.0))
					: std::ldexp(1.0, 10 - p10Depth);
				const float bandEScale = (p10Blocks != nullptr && (facts->fullRange || p10Depth != 10))
					? static_cast<float>(codeToQ6 * codeToQ6)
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
						+ (latchedForm.splitLaw == VpSkeleton::kSplitLawMulti
							? "; blocks only, multi-frame pixel D not consumed by P11); default display facts for terms 3 zw / 4 z"
							: "); default display facts for terms 3 zw / 4 z"))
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

		static constexpr uint8_t kP11CpuKeepFrames = 2;
		static constexpr uint8_t kP11ReadbackSlots = kP11CpuKeepFrames + 1;

		namespace P11ReadbackDetail
		{
			using HostRenderDevice = decltype(RendererExtension::LifecycleFacts().gpu);

			inline bool ExtractP11Terms(const VpSkeleton::AcquireResult& res, pl_tex (&outTerms)[kP11CropTerms])
			{
				for (size_t t = 0; t < kP11CropTerms; ++t)
					outTerms[t] = nullptr;
				if (!res.Ok() || !res.gpu.Valid())
					return false;
				if (res.gpu.textureSet != nullptr && res.gpu.index >= 0)
				{
					const VpLaneProducts::GpuProductTextures* set11 =
						static_cast<const VpLaneProducts::GpuProductTextures*>(res.gpu.textureSet);
					if (set11->TermCount() < kP11CropTerms)
						return false;
					const size_t idx = static_cast<size_t>(res.gpu.index);
					for (size_t t = 0; t < kP11CropTerms; ++t)
						outTerms[t] = res.gpu.ringSlot ? set11->Ring(idx, t) : set11->Live(idx, t);
				}
				else if (const P11CropProduct* cp = P11CropOf(res))
				{
					for (size_t t = 0; t < kP11CropTerms; ++t)
						outTerms[t] = cp->terms[t];
				}
				else
				{
					return false;
				}
				const pl_tex t0 = outTerms[0];
				if (t0 == nullptr || t0->params.w <= 0 || t0->params.h <= 0)
					return false;
				for (size_t t = 0; t < kP11CropTerms; ++t)
				{
					if (outTerms[t] == nullptr || !outTerms[t]->params.sampleable
						|| outTerms[t]->params.w != t0->params.w || outTerms[t]->params.h != t0->params.h)
						return false;
				}
				return true;
			}

			// Non-blocking D3D11 staging readback device for the 6 RGBA32F terms of kP11RegionBlockStats (96 B/block).
			class P11BlockStatsReadbackDevice : public VpSkeleton::IReadbackDevice
			{
			public:
				using TermResolver = std::function<bool(VpSkeleton::ProductId, uint64_t, pl_tex (&)[kP11CropTerms])>;

				P11BlockStatsReadbackDevice() = default;
				P11BlockStatsReadbackDevice(const P11BlockStatsReadbackDevice&) = delete;
				P11BlockStatsReadbackDevice& operator=(const P11BlockStatsReadbackDevice&) = delete;
				~P11BlockStatsReadbackDevice() override { Release(); }

				bool Create(pl_log log, HostRenderDevice dev, int slots, int gw, int gh, TermResolver resolver)
				{
					Release();
					if (dev == nullptr || slots <= 0 || gw <= 0 || gh <= 0)
						return false;
					for (size_t p = 0; p < 3u; ++p)
					{
						if (!pairs_[p].Create(log, dev, slots, gw, gh, 2, LedDrive::CopyFormat::Rgba32F))
						{
							Release();
							return false;
						}
					}
					gw_ = gw;
					gh_ = gh;
					slots_ = slots;
					resolver_ = std::move(resolver);
					const size_t blocks = static_cast<size_t>(gw_) * static_cast<size_t>(gh_);
					slotBufs_.assign(static_cast<size_t>(slots_), std::vector<float>(blocks * RegionEvidence::kPrecursorChannels, 0.0f));
					pairScratch_.assign(blocks * 8u, 0.0f);
					slotFailed_.assign(static_cast<size_t>(slots_), 0u);
					lastError_ = S_OK;
					failedCount_ = 0;
					return true;
				}

				void Release()
				{
					for (size_t p = 0; p < 3u; ++p)
						pairs_[p].Release();
					gw_ = gh_ = slots_ = 0;
					resolver_ = nullptr;
					slotBufs_.clear();
					pairScratch_.clear();
					slotFailed_.clear();
				}

				bool Active() const { return slots_ > 0 && pairs_[0].Active() && pairs_[1].Active() && pairs_[2].Active(); }
				int GridWidth() const { return gw_; }
				int GridHeight() const { return gh_; }
				uint64_t AllocatedBytes() const
				{
					if (!Active())
						return 0u;
					return pairs_[0].AllocatedBytes() + pairs_[1].AllocatedBytes() + pairs_[2].AllocatedBytes();
				}
				HRESULT LastError() const { return lastError_; }
				uint64_t FailedCount() const { return failedCount_; }

				bool CopyToStaging(VpSkeleton::ProductId id, uint64_t seq, int stagingIndex) override
				{
					if (!Active() || !resolver_ || stagingIndex < 0 || stagingIndex >= slots_)
						return false;
					slotFailed_[static_cast<size_t>(stagingIndex)] = 0u;
					pl_tex terms[kP11CropTerms]{};
					if (!resolver_(id, seq, terms))
						return false;
					for (size_t t = 0; t < kP11CropTerms; ++t)
					{
						if (terms[t] == nullptr || terms[t]->params.w != gw_ || terms[t]->params.h != gh_)
							return false;
					}
					for (size_t p = 0; p < 3u; ++p)
					{
						if (!pairs_[p].Start(stagingIndex, terms[2u * p], terms[2u * p + 1u]))
						{
							for (size_t q = 0; q < p; ++q)
								pairs_[q].Discard(stagingIndex);
							return false;
						}
					}
					pairs_[2].FlushPending();
					return true;
				}

				bool QueryDone(int stagingIndex) override
				{
					if (!Active() || stagingIndex < 0 || stagingIndex >= slots_)
						return false;
					bool allReady = true;
					for (size_t p = 0; p < 3u; ++p)
					{
						const LedDrive::ReadState st = pairs_[p].Poll(stagingIndex);
						if (st == LedDrive::ReadState::Failed)
						{
							const size_t idx = static_cast<size_t>(stagingIndex);
							if (slotFailed_[idx] == 0u)
							{
								slotFailed_[idx] = 1u;
								lastError_ = pairs_[p].LastError();
								++failedCount_;
							}
							return false;
						}
						if (st != LedDrive::ReadState::Ready)
							allReady = false;
					}
					return allReady;
				}

				bool QueryFailed(int stagingIndex) const override
				{
					return Active() && stagingIndex >= 0 && stagingIndex < slots_
						&& slotFailed_[static_cast<size_t>(stagingIndex)] != 0u;
				}

				void Discard(int stagingIndex) override
				{
					if (Active() && stagingIndex >= 0 && stagingIndex < slots_)
					{
						slotFailed_[static_cast<size_t>(stagingIndex)] = 0u;
						for (size_t p = 0; p < 3u; ++p)
							pairs_[p].Discard(stagingIndex);
					}
				}

				const void* MapNoWait(int stagingIndex, size_t* bytes) override
				{
					if (bytes)
						*bytes = 0u;
					if (!Active() || stagingIndex < 0 || stagingIndex >= slots_)
						return nullptr;
					std::vector<float>& buf = slotBufs_[static_cast<size_t>(stagingIndex)];
					float* const dst = buf.data();
					const size_t blocks = static_cast<size_t>(gw_) * static_cast<size_t>(gh_);
					for (size_t p = 0; p < 3u; ++p)
					{
						if (!pairs_[p].Read(stagingIndex, pairScratch_.data()))
						{
							const size_t idx = static_cast<size_t>(stagingIndex);
							if (slotFailed_[idx] == 0u)
							{
								slotFailed_[idx] = 1u;
								lastError_ = pairs_[p].LastError();
								++failedCount_;
							}
							return nullptr;
						}
						const float* const t0 = pairScratch_.data();
						const float* const t1 = t0 + blocks * 4u;
						for (size_t b = 0; b < blocks; ++b)
						{
							std::memcpy(dst + b * 24u + (2u * p) * 4u, t0 + b * 4u, 4u * sizeof(float));
							std::memcpy(dst + b * 24u + (2u * p + 1u) * 4u, t1 + b * 4u, 4u * sizeof(float));
						}
					}
					if (bytes)
						*bytes = buf.size() * sizeof(float);
					return dst;
				}

				void Unmap(int) override {}

			private:
				LedDrive::NativeCopyReadback pairs_[3];
				int gw_ = 0, gh_ = 0, slots_ = 0;
				TermResolver resolver_;
				std::vector<std::vector<float>> slotBufs_;
				std::vector<float> pairScratch_;
				std::vector<unsigned char> slotFailed_;
				HRESULT lastError_ = S_OK;
				uint64_t failedCount_ = 0;
			};
		}

		// Demand-gated async GPU -> CPU staging readback ring for kP11RegionBlockStats (96 B/block float stats).
		class P11CpuReadback
		{
		public:
			using HostRenderDevice = P11ReadbackDetail::HostRenderDevice;

			P11CpuReadback() = default;
			P11CpuReadback(const P11CpuReadback&) = delete;
			P11CpuReadback& operator=(const P11CpuReadback&) = delete;
			~P11CpuReadback() { Release(); }

			void SetDemand(bool active)
			{
				const bool was = demanded_.exchange(active, std::memory_order_acq_rel);
				if (was && !active)
					Release();
			}
			// Off-render-thread step-down: stops future submits immediately without touching GPU staging resources.
			// Caller must drain Release() on the render thread via OnOriginalPathwayRenderDrain / OnFrame.
			void DeferDemandOff()
			{
				demanded_.store(false, std::memory_order_release);
			}
			bool Demanded() const { return demanded_.load(std::memory_order_acquire); }

			void SetHostGpu(HostRenderDevice dev) { hostDevice_ = dev; }
			void SetEpoch(uint64_t epoch) { epoch_ = epoch; }

			void AttachExternalDevice(VpSkeleton::IReadbackDevice* device, uint8_t slots = kP11ReadbackSlots,
				uint64_t declaredVramBytes = 0)
			{
				if (ring_)
				{
					ring_->Reset();
					ring_.reset();
				}
				ReleaseOwnedGpu();
				WithdrawVram();
				externalDevice_ = device;
				externalSlots_ = slots > 0 ? slots : kP11ReadbackSlots;
				externalVramBytes_ = declaredVramBytes;
				if (externalDevice_ != nullptr)
				{
					ring_.reset(new VpLaneProducts::ReadbackRing(externalDevice_, externalSlots_));
					if (demanded_.load(std::memory_order_acquire) && externalVramBytes_ > 0)
						DeclareVram(externalVramBytes_);
				}
			}

			bool ScheduleGpu(pl_log log, HostRenderDevice dev, uint64_t seq, const pl_tex (&terms)[kP11CropTerms])
			{
				if (!demanded_.load(std::memory_order_acquire) || dev == nullptr || terms[0] == nullptr || terms[0]->params.w <= 0 || terms[0]->params.h <= 0)
					return false;
				const int gw = terms[0]->params.w;
				const int gh = terms[0]->params.h;
				for (size_t t = 0; t < kP11CropTerms; ++t)
				{
					if (terms[t] == nullptr || terms[t]->params.w != gw || terms[t]->params.h != gh)
						return false;
				}
				if (!device_.Active() || boundDevice_ != dev || device_.GridWidth() != gw || device_.GridHeight() != gh)
				{
					if (ring_)
					{
						ring_->Reset();
						ring_.reset();
					}
					ReleaseOwnedGpu();
					WithdrawVram();
					externalDevice_ = nullptr;
					externalVramBytes_ = 0;
					auto resolver = [this](VpSkeleton::ProductId id, uint64_t s, pl_tex (&outTerms)[kP11CropTerms]) -> bool {
						if (id != VpSkeleton::kP11RegionBlockStats || s != pendingSeq_)
							return false;
						for (size_t t = 0; t < kP11CropTerms; ++t)
							outTerms[t] = pendingTerms_[t];
						return outTerms[0] != nullptr;
					};
					if (!device_.Create(log, dev, kP11ReadbackSlots, gw, gh, std::move(resolver)))
						return false;
					boundDevice_ = dev;
					ring_.reset(new VpLaneProducts::ReadbackRing(&device_, kP11ReadbackSlots));
					DeclareVram(device_.AllocatedBytes());
				}
				ring_->Poll();
				if (ring_->HasPending(seq, epoch_))
					return true;
				const uint64_t minKeep = seq > kP11CpuKeepFrames ? seq - kP11CpuKeepFrames : uint64_t(0);
				ring_->EvictReadyOlderThan(minKeep, epoch_);
				if (!ring_->HasFreeSlot())
					ring_->EvictOldestReady();
				pendingSeq_ = seq;
				for (size_t t = 0; t < kP11CropTerms; ++t)
					pendingTerms_[t] = terms[t];
				const bool submitted = ring_->Submit(VpSkeleton::kP11RegionBlockStats, seq, epoch_);
				for (size_t t = 0; t < kP11CropTerms; ++t)
					pendingTerms_[t] = nullptr;
				return submitted;
			}

			bool ScheduleWithHostGpu(uint64_t seq, const pl_tex (&terms)[kP11CropTerms])
			{
				return ScheduleGpu(nullptr, hostDevice_, seq, terms);
			}

			bool ScheduleExternal(uint64_t seq)
			{
				if (!demanded_.load(std::memory_order_acquire) || externalDevice_ == nullptr)
					return false;
				if (!ring_)
					ring_.reset(new VpLaneProducts::ReadbackRing(externalDevice_, externalSlots_));
				if (externalVramBytes_ > 0 && declaredVramBytes_ != externalVramBytes_)
					DeclareVram(externalVramBytes_);
				ring_->Poll();
				if (ring_->HasPending(seq, epoch_))
					return true;
				const uint64_t minKeep = seq > kP11CpuKeepFrames ? seq - kP11CpuKeepFrames : uint64_t(0);
				ring_->EvictReadyOlderThan(minKeep, epoch_);
				if (!ring_->HasFreeSlot())
					ring_->EvictOldestReady();
				return ring_->Submit(VpSkeleton::kP11RegionBlockStats, seq, epoch_);
			}

			bool PollAndTake(uint64_t seq, std::vector<unsigned char>& outPayload, bool& outPending, std::string& outReason)
			{
				outPending = false;
				outPayload.clear();
				if (!ring_)
				{
					outReason = demanded_.load(std::memory_order_acquire) ? "P11 CPU: readback device not ready" : "P11 CPU: no active CPU demand";
					return false;
				}
				ring_->Poll();
				const bool taken = ring_->Take(seq, [&outPayload](const void* p, size_t n) {
					if (p != nullptr && n > 0)
					{
						const unsigned char* b = static_cast<const unsigned char*>(p);
						outPayload.assign(b, b + n);
					}
				}, kP11CpuKeepFrames, epoch_);
				if (taken && !outPayload.empty())
					return true;
				if (ring_->HasInFlight(seq, epoch_) || ring_->HasReady(seq, epoch_))
				{
					outPending = true;
					outReason = "P11 CPU: readback in flight";
					return false;
				}
				if (ring_->WasFailed(seq, epoch_))
				{
					outReason = "P11 CPU: readback device failed";
					return false;
				}
				outReason = demanded_.load(std::memory_order_acquire) ? "P11 CPU: readback not scheduled for frame" : "P11 CPU: no active CPU demand";
				return false;
			}

			void Poll()
			{
				if (ring_)
					ring_->Poll();
			}

			void Release()
			{
				if (ring_)
				{
					ring_->Reset();
					ring_.reset();
				}
				ReleaseOwnedGpu();
				WithdrawVram();
			}

			uint64_t DeclaredVramBytes() const { return declaredVramBytes_; }
			VpLaneProducts::ReadbackCounters Counters() const
			{
				return ring_ ? ring_->Counters() : VpLaneProducts::ReadbackCounters();
			}
			bool HasInFlight(uint64_t seq) const { return ring_ && ring_->HasInFlight(seq, epoch_); }
			bool HasReady(uint64_t seq) const { return ring_ && ring_->HasReady(seq, epoch_); }
			bool Active() const { return (externalDevice_ != nullptr && ring_ != nullptr) || device_.Active(); }
			int Width() const { return device_.GridWidth(); }
			int Height() const { return device_.GridHeight(); }
			HRESULT LastError() const { return device_.LastError(); }
			uint64_t FailedCount() const { return device_.FailedCount(); }

		private:
			void ReleaseOwnedGpu()
			{
				device_.Release();
				boundDevice_ = nullptr;
				for (size_t t = 0; t < kP11CropTerms; ++t)
					pendingTerms_[t] = nullptr;
				pendingSeq_ = 0;
			}

			void DeclareVram(uint64_t bytes)
			{
				if (bytes == 0)
					return;
				VpSkeleton::VramUser u;
				u.id = VpSkeleton::ProductVramUserId(VpSkeleton::kP11RegionBlockStats);
				u.name = "P11 CPU readback";
				u.tier = VpSkeleton::Tier::T1;
				u.lossless = false;
				u.levels = { bytes };
				u.levelText = { nullptr };
				VpSkeleton::VramUsers::Instance().Declare(this, u, bytes);
				declaredVramBytes_ = bytes;
			}

			void WithdrawVram()
			{
				if (declaredVramBytes_ != 0)
				{
					VpSkeleton::VramUsers::Instance().Withdraw(this, VpSkeleton::ProductVramUserId(VpSkeleton::kP11RegionBlockStats));
					declaredVramBytes_ = 0;
				}
			}

			std::atomic<bool> demanded_{ false };
			uint64_t epoch_ = 0;
			HostRenderDevice hostDevice_ = nullptr;
			HostRenderDevice boundDevice_ = nullptr;
			P11ReadbackDetail::P11BlockStatsReadbackDevice device_;
			VpSkeleton::IReadbackDevice* externalDevice_ = nullptr;
			uint8_t externalSlots_ = kP11ReadbackSlots;
			uint64_t externalVramBytes_ = 0;
			std::unique_ptr<VpLaneProducts::ReadbackRing> ring_;
			uint64_t pendingSeq_ = 0;
			pl_tex pendingTerms_[kP11CropTerms] = { nullptr, nullptr, nullptr, nullptr, nullptr, nullptr };
			uint64_t declaredVramBytes_ = 0;
		};

		inline VpSkeleton::OwnerFill MakeP11CpuOwnerFill(
			std::function<std::shared_ptr<P11CpuReadback>(const void* host)> lookup)
		{
			VpSkeleton::OwnerFill f;
			f.variantAxes = 0;
			f.keepFrames = kP11CpuKeepFrames;
			f.frameScoped = false;
			f.renderThreadOnly = true;
			f.fill = [lookup](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& memo, VpSkeleton::OwnerFillOutput& out) -> bool {
				const std::shared_ptr<P11CpuReadback> rb = lookup ? lookup(req.host) : std::shared_ptr<P11CpuReadback>();
				if (!rb)
				{
					out.declineReason = "P11 CPU: no readback state for host";
					return false;
				}
				rb->SetEpoch(memo.Epoch());
				return rb->PollAndTake(req.seq, out.bytes, out.pending, out.declineReason);
			};
			return f;
		}

		inline VpSkeleton::OwnerFill MakeP11CpuOwnerFill(P11CpuReadback* direct)
		{
			const std::shared_ptr<P11CpuReadback> nonOwning = direct != nullptr
				? std::shared_ptr<P11CpuReadback>(direct, [](P11CpuReadback*) {})
				: std::shared_ptr<P11CpuReadback>();
			return MakeP11CpuOwnerFill([nonOwning](const void*) { return nonOwning; });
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
		// each new memo), and schedules demand-gated async GPU -> CPU staging readback for kP11RegionBlockStats whenever kFocusMap is
		// admitted in the host's product graph (or explicit test demand is active). A refused GPU or CPU registration is shown on Fallbacks.
		class P11CropModule : public Hub::ISkeletonModule
		{
		public:
			~P11CropModule() override
			{
				Skeleton::IExternalDemand* cpuDem = nullptr;
				Skeleton::IExternalDemand* gpuDem = nullptr;
				bool unregCpu = false;
				bool unregGpu = false;
				bool cpuHub = false;
				bool gpuHub = false;
				{
					std::lock_guard<std::mutex> g(state_->mutex);
					for (HostEntry& h : state_->hosts)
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
					unregGpu = gpuOwnedRegistration_;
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
						d->UnregisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Cpu, kP11CropUnit);
				}
				if (unregGpu)
				{
					Skeleton::IExternalDemand* d = gpuHub
						? static_cast<Skeleton::IExternalDemand*>(Hub::ExtensionHub::Instance().Query(Skeleton::kExternalDemandQueryId))
						: gpuDem;
					if (d != nullptr)
						d->UnregisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Gpu, kP11CropUnit);
				}
			}
			const char* Name() const override { return "input.source_analysis.p11_crop_owner"; }
			void OnLifecycle(RendererExtension::LifecycleFacts& f) override
			{
				if (!f.host)
					return;
				if (f.kind == RendererExtension::Lifecycle::GpuCreated)
				{
					std::lock_guard<std::mutex> g(state_->mutex);
					if (HostEntry* h = FindOrAddHostLocked(f.host))
					{
						h->renderThread = std::this_thread::get_id();
						h->pendingRelease = false;
						h->readback->SetHostGpu(f.gpu);
					}
				}
				else if (f.kind == RendererExtension::Lifecycle::GpuReleased || f.kind == RendererExtension::Lifecycle::Shutdown)
				{
					Forget(f.host);
				}
				else if (f.kind == RendererExtension::Lifecycle::SettingsApplied && f.code != 0)
				{
					bool noteDrain = false;
					{
						std::lock_guard<std::mutex> g(state_->mutex);
						for (HostEntry& h : state_->hosts)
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
										// HIGH-1 sibling: never release D3D11 staging textures off the render thread.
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
								break;
							}
						}
						ClearCpuProblemIfUnwantedLocked();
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
				for (HostEntry& h : state_->hosts)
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
			bool OnFrame(RendererExtension::FrameContext& c) override
			{
				if (c.phase != RendererExtension::FramePhase::Entrance)
					return false;
				if (c.host != nullptr && Hub::ExtensionHub::Instance().OriginalPathway(c.host))
				{
					OnOriginalPathwayRenderDrain(c.host);
					return false;
				}
				Skeleton::IExternalDemand* demand =
					static_cast<Skeleton::IExternalDemand*>(Hub::ExtensionHub::Instance().Query(Skeleton::kExternalDemandQueryId));
				if (demand == nullptr)
				{
					if (!registered_.load(std::memory_order_acquire))
					{
						std::lock_guard<std::mutex> g(mutex_);
						if (!registered_.load(std::memory_order_relaxed))
							problem_ = "the P11 crop owner fill has no skeleton to register with (retried at the next Entrance)";
					}
					return false;   // no skeleton yet: retried at the next Entrance
				}
				if (!registered_.load(std::memory_order_acquire))
				{
					using Reg = VpSkeleton::SkeletonMemo::Registration;
					std::lock_guard<std::mutex> regGuard(state_->mutex);
					if (!registered_.load(std::memory_order_relaxed))
					{
						const Reg r =
							demand->RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Gpu, kP11CropUnit, MakeP11CropOwnerFill());
						const bool ok = (r == Reg::Registered || r == Reg::AlreadyRegistered);
						if (r == Reg::Registered)
						{
							gpuOwnedRegistration_ = true;
							gpuDemand_ = nullptr;
							gpuFromHub_ = true;
						}
						std::lock_guard<std::mutex> g(mutex_);
						if (ok)
						{
							problem_.clear();
							registered_.store(true, std::memory_order_release);
						}
						else
						{
							const char* reason = (r == Reg::NotOwner) ? "not owner"
								: (r == Reg::NotInCatalog) ? "not in catalog"
								: (r == Reg::BadDefaults) ? "bad defaults"
								: "unexpected refusal";
							problem_ = std::string("the P11 crop owner fill was not registered (") + reason + ")";
						}
					}
				}
				const std::shared_ptr<const VpSkeleton::Graph> graph = demand->LaneGraphOf(c.host);
				const bool graphAdmitted = graph != nullptr && graph->Has(VpSkeleton::kFocusMap);
				bool cpuWanted = false;
				std::shared_ptr<P11CpuReadback> rb;
				{
					std::lock_guard<std::mutex> g(state_->mutex);
					if (HostEntry* h = FindOrAddHostLocked(c.host))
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
					if (cpuWanted)
						RegisterCpuFillLocked(demand, true);
					else
						ClearCpuProblemIfUnwantedLocked();
				}
				if (c.seq >= 0 && !c.cadenceRepeat && cpuWanted && rb && c.image != nullptr
					&& c.image->num_planes >= 1 && c.image->planes[0].texture != nullptr)
				{
					const uint64_t seq = uint64_t(c.seq);
					const Skeleton::FrameMemo fm = demand->MemoFor(c.host, seq);
					if (fm.memo != nullptr)
					{
						pl_tex terms[kP11CropTerms]{};
						VpSkeleton::AcquireResult res =
							fm.memo->Acquire(VpSkeleton::kP11RegionBlockStats, seq, VpSkeleton::AcquireForm::Gpu);
						if (!P11ReadbackDetail::ExtractP11Terms(res, terms))
						{
							const int w = c.image->planes[0].texture->params.w;
							const int h = c.image->planes[0].texture->params.h;
							res = fm.memo->Acquire(VpSkeleton::kP11RegionBlockStats, seq, VpSkeleton::AcquireForm::Gpu, P11VariantFor(w, h));
							P11ReadbackDetail::ExtractP11Terms(res, terms);
						}
						if (terms[0] != nullptr)
						{
							rb->SetEpoch(fm.memo->Epoch());
							rb->ScheduleWithHostGpu(seq, terms);
						}
					}
				}
				return false;
			}
			void SetCpuDemand(const void* host, bool active, Skeleton::IExternalDemand* demand = nullptr)
			{
				std::lock_guard<std::mutex> g(state_->mutex);
				if (host == nullptr)
					return;
				HostEntry* h = FindOrAddHostLocked(host);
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
				for (const HostEntry& h : state_->hosts)
					if (h.host == host)
						return h.readback && h.readback->Demanded();
				return false;
			}
			std::shared_ptr<P11CpuReadback> ReadbackSharedFor(const void* host) const
			{
				std::lock_guard<std::mutex> g(state_->mutex);
				for (const HostEntry& h : state_->hosts)
					if (h.host == host)
						return h.readback;
				return nullptr;
			}
			P11CpuReadback* ReadbackFor(const void* host)
			{
				std::lock_guard<std::mutex> g(state_->mutex);
				for (HostEntry& h : state_->hosts)
					if (h.host == host)
						return h.readback.get();
				return nullptr;
			}
			void Forget(const void* host)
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
				ClearCpuProblemIfUnwantedLocked();
			}
			bool Registered() const { return registered_.load(std::memory_order_acquire); }
			bool CpuRegistered() const { return cpuRegistered_.load(std::memory_order_acquire); }
			void OnStatus(const RendererExtension::Context& ctx, RendererExtension::StatusKind kind, std::vector<std::string>& lines,
				const char*, const char*) override
			{
				if (kind != RendererExtension::StatusKind::Fallbacks
					|| (ctx.host != nullptr && Hub::ExtensionHub::Instance().OriginalPathway(ctx.host)))
					return;
				std::lock_guard<std::mutex> g(mutex_);
				if (!problem_.empty() && !cpuProblem_.empty())
					lines.push_back("p11_crop_owner_unregistered: " + problem_ + "; " + cpuProblem_);
				else if (!problem_.empty())
					lines.push_back("p11_crop_owner_unregistered: " + problem_);
				else if (!cpuProblem_.empty())
					lines.push_back("p11_crop_owner_unregistered: " + cpuProblem_);
			}

		private:
			static constexpr size_t kMaxHosts = 16;
			struct HostEntry
			{
				const void* host = nullptr;
				std::thread::id renderThread{};
				bool pendingRelease = false;
				bool explicitCpuDemand = false;
				bool autoCpuDemand = false;
				std::shared_ptr<P11CpuReadback> readback = std::make_shared<P11CpuReadback>();
			};
			struct SharedState
			{
				mutable std::mutex mutex;
				std::vector<HostEntry> hosts;
			};
			HostEntry* FindOrAddHostLocked(const void* host)
			{
				if (host == nullptr)
					return nullptr;
				for (HostEntry& h : state_->hosts)
					if (h.host == host)
						return &h;
				if (state_->hosts.size() >= kMaxHosts)
					return nullptr;
				HostEntry h;
				h.host = host;
				state_->hosts.push_back(std::move(h));
				return &state_->hosts.back();
			}
			bool AnyCpuDemandFlagLocked() const
			{
				for (const HostEntry& h : state_->hosts)
					if (h.explicitCpuDemand || h.autoCpuDemand)
						return true;
				return false;
			}
			void ClearCpuProblemIfUnwantedLocked()
			{
				if (!cpuRegistered_.load(std::memory_order_acquire) && !AnyCpuDemandFlagLocked())
				{
					std::lock_guard<std::mutex> pg(mutex_);
					cpuProblem_.clear();
				}
			}
			void RegisterCpuFillLocked(Skeleton::IExternalDemand* demand, bool fromHub)
			{
				if (cpuRegistered_.load(std::memory_order_acquire))
					return;
				if (demand == nullptr)
					demand = static_cast<Skeleton::IExternalDemand*>(Hub::ExtensionHub::Instance().Query(Skeleton::kExternalDemandQueryId));
				if (demand == nullptr)
				{
					std::lock_guard<std::mutex> g(mutex_);
					if (!cpuRegistered_.load(std::memory_order_relaxed))
						cpuProblem_ = "the P11 CPU owner fill has no skeleton to register with (retried on demand)";
					return;
				}
				using Reg = VpSkeleton::SkeletonMemo::Registration;
				std::weak_ptr<SharedState> weakState = state_;
				const Reg cr =
					demand->RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Cpu, kP11CropUnit,
						MakeP11CpuOwnerFill([weakState](const void* host) -> std::shared_ptr<P11CpuReadback> {
							const std::shared_ptr<SharedState> st = weakState.lock();
							if (!st)
								return nullptr;
							std::lock_guard<std::mutex> g(st->mutex);
							for (const HostEntry& h : st->hosts)
								if (h.host == host)
									return h.readback;
							return nullptr;
						}));
				const bool ok = (cr == Reg::Registered || cr == Reg::AlreadyRegistered);
				if (ok && cr == Reg::Registered)
				{
					cpuOwnedRegistration_ = true;
					cpuDemand_ = fromHub ? nullptr : demand;
					cpuFromHub_ = fromHub;
				}
				std::lock_guard<std::mutex> g(mutex_);
				if (ok)
				{
					cpuProblem_.clear();
					cpuRegistered_.store(true, std::memory_order_release);
				}
				else
				{
					const char* reason = (cr == Reg::NotOwner) ? "not owner"
						: (cr == Reg::NotInCatalog) ? "not in catalog"
						: (cr == Reg::BadDefaults) ? "bad defaults"
						: "unexpected refusal";
					cpuProblem_ = std::string("the P11 CPU owner fill was not registered (") + reason + ")";
				}
			}
			std::shared_ptr<SharedState> state_ = std::make_shared<SharedState>();
			Skeleton::IExternalDemand* gpuDemand_ = nullptr;
			bool gpuFromHub_ = false;
			bool gpuOwnedRegistration_ = false;
			Skeleton::IExternalDemand* cpuDemand_ = nullptr;
			bool cpuFromHub_ = false;
			bool cpuOwnedRegistration_ = false;
			std::atomic<bool> registered_{ false };
			std::atomic<bool> cpuRegistered_{ false };
			mutable std::mutex mutex_;
			std::string problem_;
			std::string cpuProblem_;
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
