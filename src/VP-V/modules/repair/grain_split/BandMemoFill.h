// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// repair/grain_split: the OWNER FILL of kBandMemo (P30 "band_memo"; C8 slice 8, coreplan-C8-8-U2, shared unit U2), GPU and CPU forms.
// One separable Gaussian band per (frame, BandKey): GPU runs two compute passes (across into an owner scratch R32F, down into the published R32F),
// CPU runs BandMemo::CpuBand<float> into tightly packed float32 bytes; taps and GLSL text come from BandMemo.h (BandFromBase::GlslFromTaps).
// GPU gets its device, dispatch and both textures ONLY from OwnerFillRequest::gpu (R2); inputs come through the memo (nested Acquire, no private upload).
// Served keys: plane 0, pipeline stage 0, Law::Taps or Law::Low. GPU serves Replicate edge (Full reads P13 source luma view; Half reads P1 GPU form).
// CF-D D2 / D3 (GPU): also the planes after scaling.rebase (key.pipelineStage = StageAfter(scaling.rebase): the plane is read from kRebasedPlanes, the
// key's size is that plane's) and the components of a ONE-PLANE RGB frame (plane 0..2 = R, G, B by the frame's component mapping). Those two have no P1
// form, so a Half key is made here from the plane component by the 2x2 mean of the U3 half-plane law (HalfLuma.h vpu_half_luma_comp) into one extra
// R32F of a quarter of the plane (inside the two-plane reserve); Full reads the component directly. The band passes are the same code for every plane.
// CPU serves both Replicate and Reflect edges with explicit width x height (Half reads P1 CPU form uint16 normalised by 65535; Full reads P13 CPU float32).
// Not served, each a VISIBLE decline with its cause (product.band_memo_unavailable): a key outside the codec, Reflect on GPU, a chroma plane,
// a pipeline stage other than 0 / the stage after scaling.rebase (the CPU form serves stage 0 only), missing dimensions on CPU, or an
// absent/mismatched input plane.
// Output units: the sampled value of the input view (normalised), matching what the private blurs of the consumers produced.
// Reserve (GPU): two R32F textures of the largest luma size the P13 view shows (BandMemoReserveBytes; rule 6, derived, never fixed).
// Registration: BandMemoModule below (observer of Entrance, wired in core/hub/HubBootstrap.cpp; GPU registered on Entrance size, CPU registered at load).
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/core/hub/HostSlots.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/lane/shared/HalfLuma.h>
#include <VP-V/modules/repair/grain_split/BandMemo.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/scaling/rebase/RebasedPlanes.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/custom.h>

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

namespace Vpv
{
	namespace GrainBand
	{
		namespace RE = RendererExtension;
		static constexpr const char* kBandMemoUnit = "repair/grain_split";   // the catalog's kBandMemo owner
		static constexpr const char* kBandMemoFallbackId = "product.band_memo_unavailable";   // FallbackCatalog.h entry
		static constexpr int kMaxBandMemoRadius = 256;

		// Two R32F planes (scratch + output) at the source luma size, or three R32F half-planes
		// (boxed + scratch + output) for viaPlanes && half (governs 1x1 where 3*1*1*4 > 2*1*1*4); 0 = no size known yet.
		inline uint64_t BandMemoReserveBytes(VpSkeleton::Dims luma)
		{
			if (luma.width == 0 || luma.height == 0)
				return 0;
			const uint64_t full = uint64_t(luma.width) * uint64_t(luma.height) * 4u * 2u;
			const uint64_t hw = (uint64_t(luma.width) + 1u) / 2u;
			const uint64_t hh = (uint64_t(luma.height) + 1u) / 2u;
			const uint64_t halfViaPlanes = hw * hh * 4u * 3u;
			return full >= halfViaPlanes ? full : halfViaPlanes;
		}

		// The CROP variant's key (E3b): `base` (its width x height = the plane's own size, which the crop needs) with the rect written
		// exactly (cropX/Y = x0/y0, cropW/H = its size); a full rect drops the crop (the full-plane key). The GPU product is the
		// WHOLE plane, valid inside the rect (taps clamp-replicate at the rect edge), exactly 0 outside; the CPU product is rect-sized.
		inline VpSkeleton::VariantKey BandMemoVariantFor(VpUnit::BandMemo::BandKey base, const GrainSplit::Gpu::ActiveRect& rect)
		{
			base.cropX = base.cropY = base.cropW = base.cropH = 0u;
			if (!GrainSplit::Gpu::IsFull(rect, int(base.width), int(base.height)))
			{
				VpSkeleton::VariantKey rk;
				GrainSplit::Gpu::ApplyRectToKey(rk, rect, int(base.width), int(base.height));
				base.cropX = rk.cropX;
				base.cropY = rk.cropY;
				base.cropW = rk.cropW;
				base.cropH = rk.cropH;
			}
			return VpUnit::BandMemo::ToVariant(base);
		}

		// Fill/decline accounting surfaced on StatusKind::Fallbacks (Rule 4: no silent fallbacks).
		// lastDeclined is engaged on decline and released on the next successful fill (or when all hosts detach).
		struct Counters
		{
			std::atomic<uint64_t> fills{ 0 };
			std::atomic<uint64_t> declines{ 0 };
			std::atomic<bool> lastDeclined{ false };
			mutable std::mutex mutex;
			std::string lastDecline;
			std::string LastDecline() const { std::lock_guard<std::mutex> g(mutex); return lastDecline; }
		};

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

		// Pure fallback status formatter routed through FallbackCatalog::ProductFallback("product.band_memo_unavailable", ...).
		// Empty when registration is healthy and no decline is currently active.
		inline std::string FallbackLine(const std::string& regProblem, uint64_t declines,
			const std::string& lastDecline, bool declineActive)
		{
			std::string why;
			if (!regProblem.empty())
				why = regProblem;
			if (declines != 0u && declineActive)
			{
				const std::string dec = (lastDecline.empty() ? std::string("fill declined") : lastDecline)
					+ " (" + std::to_string(declines) + (declines == 1u ? " decline)" : " declines)");
				why += (why.empty() ? std::string() : "; ") + dec;
			}
			if (why.empty())
				return std::string();
			const FallbackCatalog::Decision d = FallbackCatalog::ProductFallback(kBandMemoFallbackId, why);
			return d.id + ": " + d.reason;
		}

		namespace Detail
		{
			inline bool Decline(VpSkeleton::OwnerFillOutput& out, Counters* c, const std::string& why)
			{
				out.declineReason = "band_memo: " + why;
				if (c != nullptr)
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

			inline void NoteFill(Counters* c)
			{
				if (c == nullptr)
					return;
				c->fills.fetch_add(1, std::memory_order_relaxed);
				c->lastDeclined.store(false, std::memory_order_release);
			}

			// GSP-06: Pre-check the expected kernel tap radius in IEEE-754 double BEFORE calling BandMemo::TapsOf(key),
			// rejecting over-max sigmas (up to kMaxSigmaPx = 4e6) without allocating multi-megabyte tap vectors or strings.
			inline bool ExceedsMaxBandRadius(const VpUnit::BandMemo::BandKey& k)
			{
				if (!std::isfinite(k.sigmaPx) || !(k.sigmaPx > 0.0))
					return true;
				if (k.law == VpUnit::BandMemo::Law::Low)
				{
					if (k.sigmaPx <= 0.5)
						return false;
					const double hs0 = GrainPreserve::LowHalfSigma(GrainPreserve::kLowSigma);
					const double hs = GrainPreserve::LowHalfSigma(k.sigmaPx);
					const double rRaw = std::ceil(double(GrainPreserve::kLowRadius) * hs / hs0 - 1e-9);
					return !std::isfinite(rRaw) || rRaw > double(kMaxBandMemoRadius);
				}
				if (!std::isfinite(k.factor) || !(k.factor > 0.0) || !std::isfinite(k.eps))
					return true;
				const double rRaw = std::ceil(k.factor * k.sigmaPx - k.eps);
				const double r = k.minOne ? (std::max)(1.0, rRaw) : rRaw;
				return !std::isfinite(r) || r > double(kMaxBandMemoRadius);
			}

			// GSP-05: IEEE-754 bit-mask NaN/Inf sanitization (immune to FXC fast-math eliding isnan()/isinf()).
			inline const char* NanSafeGlslPrelude()
			{
				return "float bm_finite1(float v) { return (floatBitsToUint(v) & 0x7f800000u) == 0x7f800000u ? 0.0 : v; }\n"
					"vec4 bm_finite4(vec4 v) { return vec4(bm_finite1(v.x), bm_finite1(v.y), bm_finite1(v.z), bm_finite1(v.w)); }\n";
			}

			// REP-05: Shared-memory tiled across (64x4 tile, 16x16 workgroup) and down (16x64 tile, 16x16 workgroup)
			// passes reusing BandFromBase::GlslFromTaps (`VPU_BAND_FROM_BASE_R`, `vpu_band_from_base_w(k)`) in exact -R..R order.
			inline const char* TiledAcrossHeaderGlsl()
			{
				return "#define BM_TW 64\n"
					"#define BM_TH 4\n"
					"#define BM_SW (BM_TW + 2 * VPU_BAND_FROM_BASE_R)\n"
					"shared float bm_sr[BM_TH * BM_SW];\n";
			}

			inline const char* TiledAcrossBodyGlsl()
			{
				return R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 size = imageSize(bm_out);
ivec2 hi = textureSize(bm_src, 0) - ivec2(1);
ivec2 org = ivec2(gl_WorkGroupID.xy) * ivec2(BM_TW, BM_TH);
for (uint i = li; i < uint(BM_TH * BM_SW); i += 256u) {
    int r = int(i / uint(BM_SW)), c = int(i % uint(BM_SW));
    ivec2 sq = clamp(ivec2(org.x - VPU_BAND_FROM_BASE_R + c, org.y + r), ivec2(0), hi);
    bm_sr[i] = bm_finite1(texelFetch(bm_src, sq, 0).r);
}
barrier();
int lx = int(li & 63u), ly = int(li >> 6u);
ivec2 q = org + ivec2(lx, ly);
if (q.x < size.x && q.y < size.y) {
    int c0 = ly * BM_SW + lx + VPU_BAND_FROM_BASE_R;
    float acc = 0.0;
    for (int k = -VPU_BAND_FROM_BASE_R; k <= VPU_BAND_FROM_BASE_R; k++)
        acc += vpu_band_from_base_w(k) * bm_sr[c0 + k];
    imageStore(bm_out, q, vec4(acc, 0.0, 0.0, 1.0));
}
)GLSL";
			}

			inline const char* TiledDownHeaderGlsl()
			{
				return "#define BM_TC 16\n"
					"#define BM_TR 64\n"
					"#define BM_SH (BM_TR + 2 * VPU_BAND_FROM_BASE_R)\n"
					"shared float bm_sc[BM_SH * BM_TC];\n";
			}

			inline const char* TiledDownBodyGlsl()
			{
				return R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 size = imageSize(bm_out);
ivec2 hi = textureSize(bm_src, 0) - ivec2(1);
ivec2 org = ivec2(gl_WorkGroupID.xy) * ivec2(BM_TC, BM_TR);
for (uint i = li; i < uint(BM_SH * BM_TC); i += 256u) {
    int r = int(i / uint(BM_TC)), c = int(i % uint(BM_TC));
    ivec2 sq = clamp(ivec2(org.x + c, org.y - VPU_BAND_FROM_BASE_R + r), ivec2(0), hi);
    bm_sc[i] = bm_finite1(texelFetch(bm_src, sq, 0).r);
}
barrier();
for (int s = 0; s < BM_TR / 16; s++) {
    int ry = lid.y + 16 * s;
    ivec2 q = org + ivec2(lid.x, ry);
    if (q.x < size.x && q.y < size.y) {
        float acc = 0.0;
        for (int k = -VPU_BAND_FROM_BASE_R; k <= VPU_BAND_FROM_BASE_R; k++)
            acc += vpu_band_from_base_w(k) * bm_sc[(ry + VPU_BAND_FROM_BASE_R + k) * BM_TC + lid.x];
        imageStore(bm_out, q, vec4(acc, 0.0, 0.0, 1.0));
    }
}
)GLSL";
			}

			inline std::string ReplaceAll(std::string s, const std::string& from, const std::string& to)
			{
				size_t at = s.find(from);
				while (at != std::string::npos)
				{
					s.replace(at, from.size(), to);
					at = s.find(from, at + to.size());
				}
				return s;
			}

			inline std::string SanitizeBaseHeaderGlsl(std::string s)
			{
				s = ReplaceAll(std::move(s),
					"texelFetch(src, clamp(q + ivec2(i, 0), ivec2(0), hi), 0)",
					"bm_finite4(texelFetch(src, clamp(q + ivec2(i, 0), ivec2(0), hi), 0))");
				s = ReplaceAll(std::move(s),
					"texelFetch(src, clamp(q + ivec2(0, i), ivec2(0), hi), 0)",
					"bm_finite4(texelFetch(src, clamp(q + ivec2(0, i), ivec2(0), hi), 0))");
				return std::string(NanSafeGlslPrelude()) + s;
			}

			inline std::string SanitizeHalfBoxGlsl(std::string s)
			{
				s = ReplaceAll(std::move(s), " = texelFetch(src, ", " = bm_finite1(texelFetch(src, ");
				s = ReplaceAll(std::move(s), ")[comp];", ")[comp]);");
				return std::string(NanSafeGlslPrelude()) + s;
			}

			// The 2x2 mean of component BM_COMP of bm_src at half size (the U3 half-plane law), one R32F texel per output sample.
			inline const char* HalfBoxBodyGlsl()
			{
				return "ivec2 bm_q = ivec2(gl_GlobalInvocationID.xy);\n"
				       "ivec2 bm_sz = imageSize(bm_out);\n"
				       "if (bm_q.x < bm_sz.x && bm_q.y < bm_sz.y)\n"
				       "    imageStore(bm_out, bm_q, vec4(vpu_half_luma_comp(bm_src, bm_q, BM_COMP), 0.0, 0.0, 1.0));\n";
			}

			// GSP-01: Clamped full-resolution active-picture box bounds [loX..hiX] x [loY..hiY] for cropped Stage::Half 2x2 box downsampling.
			struct BoxClampBounds
			{
				int loX = 0, loY = 0, hiX = 0, hiY = 0;
			};

			inline BoxClampBounds ComputeFullBoxBounds(int fullW, int fullH, const GrainSplit::Gpu::ActiveRect& rectStore,
				const Capture::SourcePlaneSet* facts)
			{
				int loX = 2 * rectStore.x0;
				int loY = 2 * rectStore.y0;
				int hiX = (std::min)(fullW, 2 * rectStore.x1) - 1;
				int hiY = (std::min)(fullH, 2 * rectStore.y1) - 1;
				if (facts != nullptr)
				{
					const float cx0 = facts->crop.x0, cy0 = facts->crop.y0, cx1 = facts->crop.x1, cy1 = facts->crop.y1;
					if (std::isfinite(cx0) && std::isfinite(cy0) && std::isfinite(cx1) && std::isfinite(cy1)
						&& cx1 > cx0 && cy1 > cy0)
					{
						const double fx0 = std::ceil(static_cast<double>(cx0) - 1e-4);
						const double fy0 = std::ceil(static_cast<double>(cy0) - 1e-4);
						const double fx1 = std::floor(static_cast<double>(cx1) + 1e-4) - 1.0;
						const double fy1 = std::floor(static_cast<double>(cy1) + 1e-4) - 1.0;
						if (fx0 > static_cast<double>(loX) && fx0 <= static_cast<double>(loX + 1))
							loX = static_cast<int>(fx0);
						if (fy0 > static_cast<double>(loY) && fy0 <= static_cast<double>(loY + 1))
							loY = static_cast<int>(fy0);
						if (fx1 < static_cast<double>(hiX) && fx1 >= static_cast<double>(hiX - 1))
							hiX = static_cast<int>(fx1);
						if (fy1 < static_cast<double>(hiY) && fy1 >= static_cast<double>(hiY - 1))
							hiY = static_cast<int>(fy1);
					}
				}
				loX = (std::max)(0, (std::min)(fullW - 1, loX));
				loY = (std::max)(0, (std::min)(fullH - 1, loY));
				hiX = (std::max)(loX, (std::min)(fullW - 1, hiX));
				hiY = (std::max)(loY, (std::min)(fullH - 1, hiY));
				BoxClampBounds b;
				b.loX = loX;
				b.loY = loY;
				b.hiX = hiX;
				b.hiY = hiY;
				return b;
			}

			inline bool BoxBoundsEven(const BoxClampBounds& b, int fullW, int fullH)
			{
				return (b.loX & 1) == 0 && (b.loY & 1) == 0
					&& ((b.hiX + 1 == fullW) || (((b.hiX + 1) & 1) == 0))
					&& ((b.hiY + 1 == fullH) || (((b.hiY + 1) & 1) == 0));
			}

			inline bool HalfBoxPass(const VpSkeleton::OwnerFillRequest& req, pl_tex in, pl_tex dst, int comp,
				const BoxClampBounds* boxBounds, int groupsX, int groupsY)
			{
				const pl_shader_desc desc[2] = {
					VpvGpu::Sampled("bm_src", in),
					VpvGpu::Storage("bm_out", dst)
				};
				const std::string compGlsl = boxBounds != nullptr
					? VpUnit::HalfLuma::GlslComponentClamped("bm_box_lo", "bm_box_hi")
					: VpUnit::HalfLuma::GlslComponent();
				const std::string boxHeader = "#define BM_COMP " + std::to_string(comp) + "\n" + SanitizeHalfBoxGlsl(compGlsl);
				const int lo[2] = { boxBounds ? boxBounds->loX : 0, boxBounds ? boxBounds->loY : 0 };
				const int hi[2] = { boxBounds ? boxBounds->hiX : 0, boxBounds ? boxBounds->hiY : 0 };
				const pl_shader_var vars[2] = {
					{ pl_var_ivec2("bm_box_lo"), lo, true },
					{ pl_var_ivec2("bm_box_hi"), hi, true }
				};
				return VpvGpu::Pass(static_cast<pl_dispatch>(req.gpu->Dispatch()), "VP-V band memo half plane", boxHeader,
					HalfBoxBodyGlsl(), desc, 2, boxBounds ? vars : nullptr, boxBounds ? 2 : 0, groupsX, groupsY, 0);
			}

			// One compute pass: `body` over `in` (sampled, clamp, nearest) into `dst` (storage r32f). `rect` non-null = the crop
			// variant's text (CropText), which reads its ivec4 uniform bm_rect.
			inline bool BandPass(const VpSkeleton::OwnerFillRequest& req, pl_tex in, pl_tex dst, const std::string& header, const char* body, const char* name,
				int groupsX, int groupsY, size_t shmem = 0, const GrainSplit::Gpu::ActiveRect* rect = nullptr)
			{
				const pl_shader_desc desc[2] = {
					VpvGpu::Sampled("bm_src", in),
					VpvGpu::Storage("bm_out", dst)
				};
				const int rc[4] = { rect ? rect->x0 : 0, rect ? rect->y0 : 0, rect ? rect->x1 : 0, rect ? rect->y1 : 0 };
				const pl_shader_var vars[1] = { { pl_var_ivec4("bm_rect"), rc, true } };
				return VpvGpu::Pass(static_cast<pl_dispatch>(req.gpu->Dispatch()), name, header, body,
					desc, 2, rect ? vars : nullptr, rect ? 1 : 0, groupsX, groupsY, shmem);
			}

			// The crop variant's GLSL from the full-plane text: every tap clamps into the rect bm_rect = (x0, y0, x1, y1) instead of the
			// plane, and every store writes 0 outside the rect. A pattern that is not found appends #error (the pass fails visibly).
			inline std::string CropText(std::string s)
			{
				static const char* const kReplacements[][2] = {
					{ "ivec2 hi = textureSize(src, 0) - ivec2(1);", "ivec2 hi = bm_rect.zw - ivec2(1);" },
					{ "ivec2 hi = textureSize(bm_src, 0) - ivec2(1);", "ivec2 hi = bm_rect.zw - ivec2(1);" },
					{ "clamp(q + ivec2(i, 0), ivec2(0), hi)", "clamp(q + ivec2(i, 0), bm_rect.xy, hi)" },
					{ "clamp(q + ivec2(0, i), ivec2(0), hi)", "clamp(q + ivec2(0, i), bm_rect.xy, hi)" },
					{ "ivec2(0), hi);", "bm_rect.xy, hi);" },
					{ "vec4(acc, 0.0, 0.0, 1.0)",
						"vec4((all(greaterThanEqual(q, bm_rect.xy)) && all(lessThan(q, bm_rect.zw))) ? acc : 0.0, 0.0, 0.0, 1.0)" },
					{ "vec4(vpu_band_from_base_across(bm_src, bm_q).x, 0.0, 0.0, 1.0)",
						"vec4((all(greaterThanEqual(bm_q, bm_rect.xy)) && all(lessThan(bm_q, bm_rect.zw)))"
						" ? vpu_band_from_base_across(bm_src, bm_q).x : 0.0, 0.0, 0.0, 1.0)" },
					{ "vec4(vpu_band_from_base_down(bm_src, bm_q).x, 0.0, 0.0, 1.0)",
						"vec4((all(greaterThanEqual(bm_q, bm_rect.xy)) && all(lessThan(bm_q, bm_rect.zw)))"
						" ? vpu_band_from_base_down(bm_src, bm_q).x : 0.0, 0.0, 0.0, 1.0)" },
				};
				size_t replaced = 0;
				for (const auto& pr : kReplacements)
				{
					size_t at = s.find(pr[0]);
					while (at != std::string::npos)
					{
						s.replace(at, std::char_traits<char>::length(pr[0]), pr[1]);
						++replaced;
						at = s.find(pr[0], at + std::char_traits<char>::length(pr[1]));
					}
				}
				if (replaced == 0)
					s += "\n#error band_memo CropText: no clamp/store site matched\n";
				return s;
			}
		}

		inline VpSkeleton::OwnerFill MakeBandMemoOwnerFill(uint64_t reserveBytes, std::shared_ptr<Counters> counters = nullptr)
		{
			using VK = VpSkeleton::VariantKey;
			VpSkeleton::OwnerFill f;
			f.variantAxes = uint32_t(VK::kAxisPlane) | uint32_t(VK::kAxisSize) | uint32_t(VK::kAxisScale) | uint32_t(VK::kAxisSigma)
				| uint32_t(VK::kAxisStage) | uint32_t(VK::kAxisCrop) | uint32_t(VK::kAxisParam0) | uint32_t(VK::kAxisParam1);
			f.reserveBytes = reserveBytes;
			f.reserveFor = [reserveBytes](const VpSkeleton::VariantKey& v) -> uint64_t {
				VpUnit::BandMemo::BandKey key;
				if (!VpUnit::BandMemo::FromVariant(v, &key) || key.width == 0u || key.height == 0u)
					return reserveBytes;
				const uint64_t planes = key.resolution == VpUnit::BandMemo::Stage::Half ? 3u : 2u;
				return uint64_t(key.width) * uint64_t(key.height) * 4u * planes;
			};
			f.frameScoped = true;
			f.fill = [counters](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& memo, VpSkeleton::OwnerFillOutput& out) {
				Counters* const c = counters.get();
				VpUnit::BandMemo::BandKey key;
				if (!VpUnit::BandMemo::FromVariant(req.variant, &key))
					return Detail::Decline(out, c, "the key is not a band key (outside the codec)");
				if (key.edge != VpUnit::BandFromBase::EdgeMode::Replicate)
					return Detail::Decline(out, c, "a Reflect edge has no GPU form");
				const bool half = key.resolution == VpUnit::BandMemo::Stage::Half;
				const std::shared_ptr<const Capture::SourcePlaneSet> offered = Capture::SourcePlanes::Find(req.host, req.seq);
				// CF-D D2 / D3: a key at the stage after scaling.rebase, or any key of a one-plane RGB frame, reads the plane from the stage's product.
				const bool viaPlanes = key.pipelineStage != 0 || (offered && offered->rgb);
				if (key.pipelineStage != 0 && key.pipelineStage != VpRebase::OwnerFills::RebasedStage())
					return Detail::Decline(out, c, "only the source planes (stage 0) and the planes after scaling.rebase are served (no other stage publishes planes)");
				if (!viaPlanes && key.plane != 0)
					return Detail::Decline(out, c, "only the source luma plane is served (chroma waits for the C6/C7 planes)");
				if (req.gpu == nullptr || req.gpu->Gpu() == nullptr || req.gpu->Dispatch() == nullptr)
					return Detail::Decline(out, c, "no GPU context");
				if (Detail::ExceedsMaxBandRadius(key))
					return Detail::Decline(out, c, "band radius exceeds maximum supported kernel radius (256 px)");
				// GSP-01: Decode crop rect up front before selecting or running Stage::Half 2x2 box downsampling.
				const bool crop = key.cropW != 0u && key.cropH != 0u;
				GrainSplit::Gpu::ActiveRect rectStore;
				if (crop && key.width <= uint32_t(INT_MAX) && key.height <= uint32_t(INT_MAX))
					rectStore = GrainSplit::Gpu::RectOfKey(req.variant, int(key.width), int(key.height));
				pl_tex in = nullptr;
				int comp = 0;   // the texture component the band is made from (an RGB channel; 0 for a luma plane)
				VpSkeleton::AcquireResult src;
				VpRebase::RebasedPlanes::SourceSetRef planeSrc;
				VpSkeleton::GpuMemoHandle boxed;   // the half-size mean of a stage > 0 / RGB / odd-cropped component (released with the scratch)
				if (!viaPlanes)
				{
					// GSP-01: When Stage::Half is cropped and the offered active crop straddles odd full-res boundaries,
					// compute a crop-clamped 2x2 half plane from full-res P13 luma so bar texels never bleed into boundary
					// half-texels; keep acquiring kP1HalfLuma when uncropped, even-aligned (e.g. kBar = 16), or P13-less stubs.
					if (half && crop && offered != nullptr && !offered->rgb && offered->tex[0] != nullptr
						&& offered->tex[0]->params.w > 0 && offered->tex[0]->params.h > 0)
					{
						const int fullW = offered->tex[0]->params.w;
						const int fullH = offered->tex[0]->params.h;
						const uint32_t halfW = uint32_t((fullW + 1) / 2);
						const uint32_t halfH = uint32_t((fullH + 1) / 2);
						if (key.width == halfW && key.height == halfH && !GrainSplit::Gpu::IsFull(rectStore, int(halfW), int(halfH)))
						{
							const Detail::BoxClampBounds boxBounds = Detail::ComputeFullBoxBounds(fullW, fullH, rectStore, offered.get());
							if (!Detail::BoxBoundsEven(boxBounds, fullW, fullH))
							{
								VpSkeleton::AcquireResult fullSrc = memo.Acquire(VpSkeleton::kP13SourceRing, req.seq, VpSkeleton::AcquireForm::Gpu);
								if (fullSrc.Ok() && fullSrc.gpu.Valid() && fullSrc.gpu.resource != nullptr)
								{
									const Capture::SourcePlaneSet* facts = Capture::SourcePlanes::FactsOf(fullSrc);
									if (facts != nullptr && facts->rgb)
										return Detail::Decline(out, c, "RGB source has no luma plane");
									const pl_tex fullIn = static_cast<pl_tex>(fullSrc.gpu.resource);
									if (fullIn->params.w == fullW && fullIn->params.h == fullH
										&& fullIn->params.format != nullptr && fullIn->params.format->num_components >= 1)
									{
										VpSkeleton::TexShape halfShape;
										halfShape.w = halfW;
										halfShape.h = halfH;
										halfShape.fmt = VpSkeleton::TexFormat::R32F;
										std::string boxWhy;
										if (!req.gpu->Allocate(halfShape, boxed, boxWhy))
											return Detail::Decline(out, c, boxWhy);
										if (!Detail::HalfBoxPass(req, fullIn, static_cast<pl_tex>(boxed.resource), 0, &boxBounds,
											int((halfShape.w + 15u) / 16u), int((halfShape.h + 15u) / 16u)))
											return Detail::Decline(out, c, "the half-plane pass failed");
										src = std::move(fullSrc);
										in = static_cast<pl_tex>(boxed.resource);
									}
								}
							}
						}
					}
					if (in == nullptr)
					{
						const VpSkeleton::ProductId srcProduct = half ? VpSkeleton::kP1HalfLuma : VpSkeleton::kP13SourceRing;
						src = memo.Acquire(srcProduct, req.seq, VpSkeleton::AcquireForm::Gpu);
						if (!src.Ok() || !src.gpu.Valid() || src.gpu.resource == nullptr)
						{
							const std::string cause = memo.LastCause(srcProduct);
							return Detail::Decline(out, c,
								(half ? std::string("no GPU P1 half-res plane (P1 has no GPU form yet)") : std::string("no source luma view"))
								+ (cause.empty() ? std::string() : " (" + cause + ")"));
						}
						if (!half)
						{
							const Capture::SourcePlaneSet* facts = Capture::SourcePlanes::FactsOf(src);
							if (facts != nullptr && facts->rgb)
								return Detail::Decline(out, c, "RGB source has no luma plane");
						}
						in = static_cast<pl_tex>(src.gpu.resource);
					}
				}
				else
				{
					// A Half key's size is the HALF plane's: the plane itself is asked unsized (its own size, the facts say it).
					planeSrc = VpRebase::RebasedPlanes::AcquireSourceSet(memo, req.host, req.seq, key.pipelineStage, 1,
						half ? 0u : key.width, half ? 0u : key.height);
					if (!planeSrc.Ok())
						return Detail::Decline(out, c, planeSrc.why);
					if (planeSrc.facts->rgb)
					{
						if (key.plane > 2)
							return Detail::Decline(out, c, "an RGB frame has the components plane 0..2 (R, G, B)");
						comp = VpRebase::RebasedPlanes::ComponentOfChannel(*planeSrc.facts, 0, int(key.plane));
						if (comp < 0)
							return Detail::Decline(out, c, "the RGB channel is not in the plane's component mapping");
					}
					else if (key.plane != 0)
						return Detail::Decline(out, c, "only the luma plane of a YCbCr frame is served (chroma waits for the C6/C7 planes)");
					in = planeSrc.first;
					if (in->params.w <= 0 || in->params.h <= 0 || in->params.format == nullptr || comp >= in->params.format->num_components)
						return Detail::Decline(out, c, "the plane has empty dimensions or lacks the asked component");
					if (half)
					{
						VpSkeleton::TexShape halfShape;
						halfShape.w = uint32_t((in->params.w + 1) / 2);
						halfShape.h = uint32_t((in->params.h + 1) / 2);
						halfShape.fmt = VpSkeleton::TexFormat::R32F;
						if ((key.width != 0u || key.height != 0u) && (key.width != halfShape.w || key.height != halfShape.h))
						{
							return Detail::Decline(out, c, "requested size " + std::to_string(key.width) + "x" + std::to_string(key.height)
								+ " does not match input plane " + std::to_string(halfShape.w) + "x" + std::to_string(halfShape.h));
						}
						Detail::BoxClampBounds boxBounds;
						if (crop)
						{
							rectStore = GrainSplit::Gpu::RectOfKey(req.variant, int(halfShape.w), int(halfShape.h));
							if (GrainSplit::Gpu::IsFull(rectStore, int(halfShape.w), int(halfShape.h)))
								return Detail::Decline(out, c, "crop rect covers the whole plane (ask the full-plane key)");
							boxBounds = Detail::ComputeFullBoxBounds(in->params.w, in->params.h, rectStore, planeSrc.facts);
						}
						std::string boxWhy;
						if (!req.gpu->Allocate(halfShape, boxed, boxWhy))
							return Detail::Decline(out, c, boxWhy);
						if (!Detail::HalfBoxPass(req, in, static_cast<pl_tex>(boxed.resource), comp, crop ? &boxBounds : nullptr,
							int((halfShape.w + 15u) / 16u), int((halfShape.h + 15u) / 16u)))
							return Detail::Decline(out, c, "the half-plane pass failed");
						in = static_cast<pl_tex>(boxed.resource);
						comp = 0;
					}
				}
				if (in->params.w <= 0 || in->params.h <= 0)
					return Detail::Decline(out, c, "input plane has empty dimensions");
				VpSkeleton::TexShape shape;
				shape.w = uint32_t(in->params.w);
				shape.h = uint32_t(in->params.h);
				shape.fmt = VpSkeleton::TexFormat::R32F;
				if ((key.width != 0u || key.height != 0u) && (key.width != shape.w || key.height != shape.h))
				{
					return Detail::Decline(out, c, "requested size " + std::to_string(key.width) + "x" + std::to_string(key.height)
						+ " does not match input plane " + std::to_string(shape.w) + "x" + std::to_string(shape.h));
				}
				// E3b: a crop key = the rect (from the key only); the product is the whole plane, 0 outside the rect.
				if (crop)
				{
					rectStore = GrainSplit::Gpu::RectOfKey(req.variant, int(shape.w), int(shape.h));
					if (GrainSplit::Gpu::IsFull(rectStore, int(shape.w), int(shape.h)))
						return Detail::Decline(out, c, "crop rect covers the whole plane (ask the full-plane key)");
				}
				const std::vector<double> taps = VpUnit::BandMemo::TapsOf(key);
				if (taps.size() / 2 > size_t(kMaxBandMemoRadius))
					return Detail::Decline(out, c, "band radius exceeds maximum supported kernel radius (256 px)");
				VpSkeleton::GpuMemoHandle scratch;
				std::string why;
				if (!req.gpu->Allocate(shape, scratch, why))
					return Detail::Decline(out, c, why);
				if (!req.gpu->Allocate(shape, out.gpu, why))
					return Detail::Decline(out, c, why);
				const GrainSplit::Gpu::ActiveRect* const rect = crop ? &rectStore : nullptr;
				const pl_tex mid = static_cast<pl_tex>(scratch.resource);
				const pl_tex dst = static_cast<pl_tex>(out.gpu.resource);
				const int radius = static_cast<int>(taps.size() / 2);
				const std::string baseHeader = Detail::SanitizeBaseHeaderGlsl(VpUnit::BandFromBase::GlslFromTaps(taps));
				const uint64_t maxShmem = req.gpu->MaxSharedMemory();
				const uint64_t acrossCap = maxShmem / (sizeof(float) * 4u);
				const bool useTiledAcross = (comp == 0 && radius >= 1 && acrossCap > 64u && uint64_t(radius) <= (acrossCap - 64u) / 2u);
				const uint64_t downCap = maxShmem / (sizeof(float) * 16u);
				const bool useTiledDown = (radius >= 1 && downCap > 64u && uint64_t(radius) <= (downCap - 64u) / 2u);
				const auto text = [crop](const std::string& s) { return crop ? Detail::CropText(s) : s; };
				std::string acrossBody = text(useTiledAcross ? Detail::TiledAcrossBodyGlsl() : VpUnit::BandMemo::AcrossBodyGlsl());
				if (comp > 0)   // the first pass keeps component `comp` of the (RGB) plane; the second pass reads that R32F
					acrossBody = Detail::ReplaceAll(acrossBody, "vpu_band_from_base_across(bm_src, bm_q).x",
						std::string("vpu_band_from_base_across(bm_src, bm_q).") + "xyzw"[comp]);
				const std::string downBody = text(useTiledDown ? Detail::TiledDownBodyGlsl() : VpUnit::BandMemo::DownBodyGlsl());
				const bool okAcross = useTiledAcross
					? Detail::BandPass(req, in, mid, text(baseHeader + Detail::TiledAcrossHeaderGlsl()), acrossBody.c_str(),
						"VP-V band memo across", (mid->params.w + 63) / 64, (mid->params.h + 3) / 4,
						sizeof(float) * 4u * static_cast<size_t>(64 + 2 * radius), rect)
					: Detail::BandPass(req, in, mid, text(baseHeader), acrossBody.c_str(),
						"VP-V band memo across", (mid->params.w + 15) / 16, (mid->params.h + 15) / 16, 0, rect);
				const bool okDown = okAcross && (useTiledDown
					? Detail::BandPass(req, mid, dst, text(baseHeader + Detail::TiledDownHeaderGlsl()), downBody.c_str(),
						"VP-V band memo down", (dst->params.w + 15) / 16, (dst->params.h + 63) / 64,
						sizeof(float) * 16u * static_cast<size_t>(64 + 2 * radius), rect)
					: Detail::BandPass(req, mid, dst, text(baseHeader), downBody.c_str(),
						"VP-V band memo down", (dst->params.w + 15) / 16, (dst->params.h + 15) / 16, 0, rect));
				if (!okDown)
				{
					out.gpu = VpSkeleton::GpuMemoHandle();
					return Detail::Decline(out, c, "shader or dispatch failed");
				}
				Detail::NoteFill(c);
				return true;   // `scratch` goes out of scope: its keepAlive releases it at the device's next GPU-legal phase
			};
			return f;
		}

		// CPU owner fill of kBandMemo (AcquireForm::Cpu): computes BandMemo::CpuBand<float> into tightly packed float32 bytes
		// (width * height * sizeof(float)). Serves both Replicate and Reflect edges on plane 0 / pipelineStage 0 with explicit
		// width x height. Stage::Half reads kP1HalfLuma CPU form (uint16 normalised by 65535 = (1<<16)-1); Stage::Full reads
		// kP13SourceRing CPU form (float32). Declines visibly on unsupported keys, missing dims, or absent/mismatched source planes.
		inline VpSkeleton::OwnerFill MakeBandMemoCpuOwnerFill(std::shared_ptr<Counters> counters = nullptr)
		{
			using VK = VpSkeleton::VariantKey;
			VpSkeleton::OwnerFill f;
			f.variantAxes = uint32_t(VK::kAxisPlane) | uint32_t(VK::kAxisSize) | uint32_t(VK::kAxisScale) | uint32_t(VK::kAxisSigma)
				| uint32_t(VK::kAxisStage) | uint32_t(VK::kAxisCrop) | uint32_t(VK::kAxisParam0) | uint32_t(VK::kAxisParam1);
			f.reserveBytes = 0;
			f.frameScoped = true;
			f.renderThreadOnly = false;
			f.fill = [counters](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& memo, VpSkeleton::OwnerFillOutput& out) {
				Counters* const c = counters.get();
				VpUnit::BandMemo::BandKey key;
				if (!VpUnit::BandMemo::FromVariant(req.variant, &key))
					return Detail::Decline(out, c, "the key is not a band key (outside the codec)");
				if (key.plane != 0 || key.pipelineStage != 0)
					return Detail::Decline(out, c, "only the source luma plane is served (slot planes and chroma wait for the C6/C7 planes)");
				if (key.width == 0u || key.height == 0u)
					return Detail::Decline(out, c, "CPU form requires explicit plane dimensions (width x height)");
				constexpr uint32_t kMaxDim = static_cast<uint32_t>(INT_MAX);
				if (key.width > kMaxDim || key.height > kMaxDim)
					return Detail::Decline(out, c, "CPU plane dimensions exceed INT_MAX");
				const uint64_t totalSamples = uint64_t(key.width) * uint64_t(key.height);
				if (totalSamples == 0u || totalSamples > uint64_t(SIZE_MAX / sizeof(float)))
					return Detail::Decline(out, c, "CPU plane sample count overflow");
				if (Detail::ExceedsMaxBandRadius(key))
					return Detail::Decline(out, c, "band radius exceeds maximum supported kernel radius (256 px)");
				const std::vector<double> tapsDouble = VpUnit::BandMemo::TapsOf(key);
				if (tapsDouble.size() / 2 > size_t(kMaxBandMemoRadius))
					return Detail::Decline(out, c, "band radius exceeds maximum supported kernel radius (256 px)");
				const size_t nSamples = static_cast<size_t>(totalSamples);
				const bool half = key.resolution == VpUnit::BandMemo::Stage::Half;
				std::vector<float> plane;
				if (half)
				{
					const VpSkeleton::AcquireResult src = memo.Acquire(VpSkeleton::kP1HalfLuma, req.seq, VpSkeleton::AcquireForm::Cpu);
					if (!src.Ok() || src.cpu == nullptr || src.cpuBytes == 0u)
					{
						const std::string cause = memo.LastCause(VpSkeleton::kP1HalfLuma);
						return Detail::Decline(out, c,
							std::string("no CPU P1 half-res plane") + (cause.empty() ? std::string() : " (" + cause + ")"));
					}
					const size_t halfBytes = nSamples * sizeof(uint16_t);
					const uint64_t qw = (uint64_t(key.width) + 1u) / 2u;
					const uint64_t qh = (uint64_t(key.height) + 1u) / 2u;
					const size_t totalP1Bytes = halfBytes + static_cast<size_t>(qw * qh) * sizeof(uint16_t);
					if (src.cpuBytes != totalP1Bytes && src.cpuBytes != halfBytes)
					{
						return Detail::Decline(out, c,
							"P1 CPU plane size (" + std::to_string(src.cpuBytes) + " B) does not match requested "
							+ std::to_string(key.width) + "x" + std::to_string(key.height));
					}
					std::vector<uint16_t> raw(nSamples);
					std::memcpy(raw.data(), src.cpu, halfBytes);
					plane.resize(nSamples);
					// 16-bit UNORM full-scale denominator: (1 << 16) - 1 = 65535 (matches R16 UNORM GPU sampling).
					constexpr float kInvU16Max = 1.0f / 65535.0f;
					for (size_t i = 0; i < nSamples; ++i)
						plane[i] = static_cast<float>(raw[i]) * kInvU16Max;
				}
				else
				{
					const bool hasP13Cpu = memo.HasOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Cpu) || memo.HasLaneSource();
					const VpSkeleton::AcquireResult src = hasP13Cpu
						? memo.Acquire(VpSkeleton::kP13SourceRing, req.seq, VpSkeleton::AcquireForm::Cpu)
						: memo.TryReadPublishedCpu(VpSkeleton::kP13SourceRing, req.seq);
					if (!src.Ok() || src.cpu == nullptr || src.cpuBytes == 0u)
					{
						const std::string cause = hasP13Cpu ? memo.LastFallbackCause(VpSkeleton::kP13SourceRing) : std::string();
						return Detail::Decline(out, c,
							std::string("no CPU source luma plane") + (cause.empty() ? std::string() : " (" + cause + ")"));
					}
					const size_t expectedBytes = nSamples * sizeof(float);
					if (src.cpuBytes != expectedBytes)
					{
						return Detail::Decline(out, c,
							"P13 CPU plane size (" + std::to_string(src.cpuBytes) + " B) does not match requested "
							+ std::to_string(key.width) + "x" + std::to_string(key.height) + " float32");
					}
					plane.resize(nSamples);
					std::memcpy(plane.data(), src.cpu, expectedBytes);
				}
				std::vector<float> taps(tapsDouble.size());
				for (size_t i = 0; i < tapsDouble.size(); ++i)
					taps[i] = static_cast<float>(tapsDouble[i]);
				const bool hasCrop = (key.cropW != 0u && key.cropH != 0u);
				std::vector<float> band;
				if (hasCrop)
				{
					const size_t cw = static_cast<size_t>(key.cropW);
					const size_t ch = static_cast<size_t>(key.cropH);
					const size_t stride = static_cast<size_t>(key.width);
					std::vector<float> tile(cw * ch);
					for (size_t row = 0; row < ch; ++row)
					{
						const size_t srcOff = (static_cast<size_t>(key.cropY) + row) * stride + static_cast<size_t>(key.cropX);
						std::memcpy(tile.data() + row * cw, plane.data() + srcOff, cw * sizeof(float));
					}
					VpUnit::BandFromBase::BlurTaps<float>(tile, band, static_cast<int>(key.cropW), static_cast<int>(key.cropH), taps, key.edge);
				}
				else
				{
					VpUnit::BandFromBase::BlurTaps<float>(plane, band, static_cast<int>(key.width), static_cast<int>(key.height), taps, key.edge);
				}
				out.bytes.resize(band.size() * sizeof(float));
				if (!band.empty())
					std::memcpy(out.bytes.data(), band.data(), out.bytes.size());
				Detail::NoteFill(c);
				return true;
			};
			return f;
		}

		// Registers the kBandMemo GPU and CPU fills with the skeleton found by the hub; the GPU reserve follows the largest source luma size seen at
		// Entrance (as EdgeMapModule; re-registered only when it changes). Cost per frame: one short lock and a lookup.
		class BandMemoModule : public Hub::ISkeletonModule
		{
		public:
			BandMemoModule() : counters_(std::make_shared<Counters>()) {}
			const char* Name() const override { return "repair.grain_split.band_memo"; }
			void OnLifecycle(RE::LifecycleFacts& f) override
			{
				if (f.host && (f.kind == RE::Lifecycle::GpuReleased || f.kind == RE::Lifecycle::Shutdown
					|| (f.kind == RE::Lifecycle::SettingsApplied && f.code != 0)))
					Forget(f.host);
			}
			bool OnFrame(RE::FrameContext& c) override
			{
				if (c.phase != RE::FramePhase::Entrance || c.image == nullptr || c.image->num_planes < 1
					|| c.image->planes[0].texture == nullptr || Hub::ExtensionHub::Instance().OriginalPathway(c.host))
					return false;
				if (c.image->planes[0].texture->params.w <= 0 || c.image->planes[0].texture->params.h <= 0)
					return false;
				VpSkeleton::Dims luma;
				luma.width = uint32_t(c.image->planes[0].texture->params.w);
				luma.height = uint32_t(c.image->planes[0].texture->params.h);
				if (!cpuRegistered_.load(std::memory_order_acquire))
					RegisterCpu(nullptr);
				Observe(c.host, luma);
				return false;
			}
			void OnStatus(const RE::Context& ctx, RE::StatusKind kind, std::vector<std::string>& lines, const char*, const char*) override
			{
				if (kind != RE::StatusKind::Fallbacks)
					return;
				if (ctx.host != nullptr && Hub::ExtensionHub::Instance().OriginalPathway(ctx.host))
					return;
				const std::vector<std::string> f = FallbackLines();
				lines.insert(lines.end(), f.begin(), f.end());
			}
			std::vector<std::string> FallbackLines() const
			{
				std::string regProblem;
				{
					std::lock_guard<std::mutex> g(mutex_);
					regProblem = regProblem_;
					if (!cpuRegProblem_.empty())
						regProblem += (regProblem.empty() ? std::string() : "; ") + cpuRegProblem_;
				}
				const std::string line = FallbackLine(
					regProblem,
					counters_->declines.load(std::memory_order_relaxed),
					counters_->LastDecline(),
					counters_->lastDeclined.load(std::memory_order_acquire));
				std::vector<std::string> out;
				if (!line.empty())
					out.push_back(line);
				return out;
			}
			bool RegisterCpu(Skeleton::IExternalDemand* demand = nullptr)
			{
				std::lock_guard<std::mutex> g(mutex_);
				if (cpuRegistered_.load(std::memory_order_acquire))
					return true;
				if (demand == nullptr)
					demand = static_cast<Skeleton::IExternalDemand*>(Hub::ExtensionHub::Instance().Query(Skeleton::kExternalDemandQueryId));
				if (demand == nullptr)
				{
					cpuRegProblem_ = "CPU owner fill: no skeleton to register with (the skeleton module is not registered yet); retried at the next frame";
					return false;
				}
				using R = VpSkeleton::SkeletonMemo::Registration;
				const R r = demand->RegisterOwnerFill(VpSkeleton::kBandMemo, VpSkeleton::AcquireForm::Cpu, kBandMemoUnit,
					MakeBandMemoCpuOwnerFill(counters_));
				if (r == R::Registered || r == R::Replaced || r == R::AlreadyRegistered)
				{
					cpuRegistered_.store(true, std::memory_order_release);
					cpuRegProblem_.clear();
					return true;
				}
				cpuRegProblem_ = "CPU owner fill " + RegistrationText(r);
				return false;
			}
			bool CpuRegistered() const { return cpuRegistered_.load(std::memory_order_acquire); }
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
							h.bytes = BandMemoReserveBytes(luma);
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
					h.bytes = BandMemoReserveBytes(luma);
					hosts_.push_back(h);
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
				uint64_t bytes = 0;
			};
			bool UpdateLocked(Skeleton::IExternalDemand* demand)
			{
				uint64_t want = 0;
				for (const HostSize& h : hosts_)
					if (h.bytes > want)
						want = h.bytes;
				const bool ok = registered_.load(std::memory_order_acquire);
				if (want == 0)
				{
					// No live size: nothing is owed. Reset tried_ so a previously refused size is retried (and shown
					// again) when a host returns; an active registration stays short-circuited via ok && want == reserve_.
					regProblem_.clear();
					tried_ = 0;
					counters_->lastDeclined.store(false, std::memory_order_release);
					return ok;
				}
				if (ok && want == reserve_)
				{
					regProblem_.clear();
					tried_ = reserve_;
					return true;
				}
				if (want == tried_)
					return ok;
				if (demand == nullptr)
					demand = static_cast<Skeleton::IExternalDemand*>(Hub::ExtensionHub::Instance().Query(Skeleton::kExternalDemandQueryId));
				if (demand == nullptr)
				{
					regProblem_ = "no skeleton to register with (the skeleton module is not registered yet); retried at the next frame";
					return ok;
				}
				tried_ = want;
				using R = VpSkeleton::SkeletonMemo::Registration;
				const R r = ok
					? demand->ReplaceOwnerFill(VpSkeleton::kBandMemo, VpSkeleton::AcquireForm::Gpu, kBandMemoUnit,
						MakeBandMemoOwnerFill(want, counters_))
					: demand->RegisterOwnerFill(VpSkeleton::kBandMemo, VpSkeleton::AcquireForm::Gpu, kBandMemoUnit,
						MakeBandMemoOwnerFill(want, counters_));
				const bool now = r == R::Registered || r == R::Replaced;
				if (now)
				{
					reserve_ = want;
					registered_.store(true, std::memory_order_release);
					regProblem_.clear();
					return true;
				}
				// Failed replace leaves the previously registered fill active on the skeleton: preserve registered_ and reserve_,
				// while keeping regProblem_ visibly populated with the failed replace reason and requested reserve (Rule 4).
				if (!ok)
				{
					reserve_ = uint64_t(0);
					registered_.store(false, std::memory_order_release);
				}
				regProblem_ = "owner fill " + RegistrationText(r) + " (reserve " + std::to_string(want) + " B; retried at the next size change)";
				return ok;
			}
			mutable std::mutex mutex_;
			std::vector<HostSize> hosts_;
			std::shared_ptr<Counters> counters_;
			uint64_t reserve_ = 0;
			uint64_t tried_ = 0;
			std::string regProblem_;
			std::string cpuRegProblem_;
			std::atomic<bool> registered_{ false };
			std::atomic<bool> cpuRegistered_{ false };
		};

		// Start-up only (core/hub/HubBootstrap.cpp, after the skeleton module); idempotent.
		inline void RegisterBandMemoModule()
		{
			static bool registered = false;
			if (registered)
				return;
			registered = true;
			std::unique_ptr<BandMemoModule> mod(new BandMemoModule());
			mod->RegisterCpu();
			Hub::ExtensionHub::Instance().AddModule(std::move(mod));
		}
	}
}
