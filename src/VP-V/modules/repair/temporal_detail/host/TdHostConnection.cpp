// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>

#ifdef _WIN32
#include <libplacebo/d3d11.h>
#endif

#include <VP-V/core/ScratchArena.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/control/config/VpvTdV2Settings.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternView.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectOverlay.h>
#include <VP-V/modules/motion/estimation/global_model/CameraProducts.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/modules/repair/temporal_detail/products/TdProductReads.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2CameraStep.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2GpuLateCarry.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Scheduler.h>
#include <VP-V/modules/scaling/rebase/RebaseOwnerFills.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace TdV2
{
	namespace
	{
		const char* HorizonShortTag(HorizonLevel lv)
		{
			switch (lv)
			{
			case HorizonLevel::FullH0:         return "H0";
			case HorizonLevel::TrimmedH1:      return "H1";
			case HorizonLevel::RenderAssistH2: return "H2-assist";
			case HorizonLevel::BackwardOnlyH3: return "H3-bwd";
			case HorizonLevel::LateCarryH4:    return "H4-late-carry";
			case HorizonLevel::PassthroughOff: return "passthrough";
			}
			return "H0";
		}

		// Recovers FaceMask's own grid from exact producer raster metadata when known, or from its payload header
		// (cellsW x cellsH at bytes 8..11) and exact payload length (kFixedBytes + cellsW * cellsH + softW * softH).
		// Rejects any recovered candidate smaller than (hintW, hintH) so truncated or smaller mismatched payloads fail closed.
		bool ResolveFaceGrid(const std::vector<uint8_t>& faceBytes, int exactW, int exactH, int hintW, int hintH,
			FaceMask::Grid& outGrid)
		{
			if (exactW > 0 && exactH > 0)
			{
				FaceMask::View exact;
				exact.data = faceBytes.data();
				exact.bytes = faceBytes.size();
				exact.grid.width = exactW;
				exact.grid.height = exactH;
				outGrid = exact.grid;
				return exact.Valid();
			}
			if (hintW > 0 && hintH > 0)
			{
				FaceMask::View direct;
				direct.data = faceBytes.data();
				direct.bytes = faceBytes.size();
				direct.grid.width = hintW;
				direct.grid.height = hintH;
				if (direct.Valid())
				{
					outGrid = direct.grid;
					return true;
				}
			}
			if (faceBytes.size() < FaceMask::kFixedBytes)
			{
				outGrid.width = hintW;
				outGrid.height = hintH;
				return false;
			}
			const uint8_t* p = faceBytes.data();
			const int cellsW = int(FaceMask::Get16(p + 8));
			const int cellsH = int(FaceMask::Get16(p + 10));
			if (FaceMask::Get32(p) == FaceMask::kMagic && FaceMask::Get16(p + 4) == FaceMask::kVersion
				&& p[6] == FaceMask::kCellPx && FaceMask::Get16(p + 12) <= FaceMask::kMaxFaces
				&& cellsW > 0 && cellsH > 0)
			{
				const size_t cellsBytes = size_t(cellsW) * size_t(cellsH);
				if (faceBytes.size() >= FaceMask::kFixedBytes + cellsBytes)
				{
					const size_t softBytes = faceBytes.size() - FaceMask::kFixedBytes - cellsBytes;
					for (int dw = 0; dw < 4; ++dw)
					{
						const int sw = cellsW * 4 - dw;
						if (sw <= 0 || (softBytes % size_t(sw)) != 0u)
							continue;
						const size_t sh = softBytes / size_t(sw);
						if (sh == 0u || sh > size_t(cellsH * 4))
							continue;
						const int dh = cellsH * 4 - int(sh);
						if (dh < 0 || dh >= 4)
							continue;
						const int candW = sw * FaceMask::kSoftPx;
						const int candH = int(sh) * FaceMask::kSoftPx;
						if ((hintW > 0 && candW < hintW) || (hintH > 0 && candH < hintH))
							continue;
						FaceMask::View cand;
						cand.data = p;
						cand.bytes = faceBytes.size();
						cand.grid.width = candW;
						cand.grid.height = candH;
						if (cand.Valid())
						{
							outGrid = cand.grid;
							return true;
						}
					}
				}
			}
			outGrid.width = hintW;
			outGrid.height = hintH;
			return false;
		}

		FocusMap::Geometry ResolveFocusGeometry(size_t focusBytes, int focusW, int focusH, int sourceW, int sourceH,
			const FaceMask::Grid* faceGrid, int cropW, int cropH)
		{
			const int candidates[4][2] = {
				{ focusW, focusH },
				{ sourceW, sourceH },
				{ faceGrid != nullptr ? faceGrid->width : 0, faceGrid != nullptr ? faceGrid->height : 0 },
				{ cropW, cropH }
			};
			for (int i = 0; i < 4; ++i)
			{
				const int cw = candidates[i][0];
				const int ch = candidates[i][1];
				if (cw <= 0 || ch <= 0)
					continue;
				const FocusMap::Geometry g = FocusMap::Geometry::Make(cw, ch);
				if (g.Blocks() * size_t(FocusMap::kBytesPerBlock) == focusBytes)
					return g;
			}
			return FocusMap::Geometry::Make((std::max)(cropW, 0), (std::max)(cropH, 0));
		}

		ActiveRect ActiveRectFromFrame(const pl_frame& frame, int w, int h)
		{
			const float cx0 = (std::min)(frame.crop.x0, frame.crop.x1);
			const float cx1 = (std::max)(frame.crop.x0, frame.crop.x1);
			const float cy0 = (std::min)(frame.crop.y0, frame.crop.y1);
			const float cy1 = (std::max)(frame.crop.y0, frame.crop.y1);
			if (!(cx1 > cx0) || !(cy1 > cy0))
				return ActiveRect{ 0, 0, w, h };
			ActiveRect r;
			r.x0 = (std::max)(0, (std::min)(w - 1, static_cast<int>(std::floor(cx0))));
			r.y0 = (std::max)(0, (std::min)(h - 1, static_cast<int>(std::floor(cy0))));
			r.x1 = (std::max)(r.x0 + 1, (std::min)(w, static_cast<int>(std::ceil(cx1))));
			r.y1 = (std::max)(r.y0 + 1, (std::min)(h, static_cast<int>(std::ceil(cy1))));
			return r;
		}

		YCbCrMatrixSpec MatrixSpecForColorSpace(const pl_color_repr& repr, const pl_color_space& color)
		{
			return YCbCrMatrixSpec::FromColorSystem(repr.sys, color.primaries);
		}

		// Unpack 1-component normalized plane -> R32F signal codes (src.r / u_code_unit), optionally reading clean codes from P10.
		const char* const kShaderUnpackLumaCodesBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_BR_W || p.y >= TD_BR_H)
    return;
float rawV = texelFetch(src_plane, p, 0).r;
float recCode = rawV / max(u_code_unit, 1e-12);
imageStore(out_rec_y, p, vec4(recCode, 0.0, 0.0, 0.0));
#if defined(TD_BR_HAS_P10) && TD_BR_HAS_P10
vec4 gs = gs_fetch(p);
float cleanCode = gs.w + gs.x + gs.y;
imageStore(out_clean_y, p, vec4(cleanCode, 0.0, 0.0, 0.0));
#endif
)GLSL";

		// Pack 2-plane (rg16/rg16f) or 3-plane (r16/r16f Cb + Cr) normalized chroma -> RG32F signal codes.
		const char* const kShaderUnpackChromaCodesBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_BR_CW || p.y >= TD_BR_CH)
    return;
#if defined(TD_BR_SEMIPLANAR) && TD_BR_SEMIPLANAR
vec2 rawUv = texelFetch(src_uv, p, 0).rg;
float cb = (u_swap_uv > 0.5 ? rawUv.y : rawUv.x) / max(u_code_unit_c, 1e-12);
float cr = (u_swap_uv > 0.5 ? rawUv.x : rawUv.y) / max(u_code_unit_c, 1e-12);
#else
float cb = texelFetch(src_cb, p, 0).r / max(u_code_unit_c, 1e-12);
float cr = texelFetch(src_cr, p, 0).r / max(u_code_unit_c, 1e-12);
#endif
imageStore(out_uv_codes, p, vec4(cb, cr, 0.0, 0.0));
)GLSL";

		// Repack R32F luma signal codes -> stage output plane 0 (normalized = code * u_code_unit).
		const char* const kShaderRepackLumaPlaneBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_BR_W || p.y >= TD_BR_H)
    return;
float yCode = texelFetch(in_y_codes, p, 0).r;
imageStore(out_plane_y, p, vec4(yCode * u_code_unit, 0.0, 0.0, 0.0));
)GLSL";

		// Repack RGBA32F delivered UV signal codes (.xy) -> 2-plane semiplanar RG or 3-plane planar Cb + Cr.
		const char* const kShaderRepackChromaPlanesBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_BR_CW || p.y >= TD_BR_CH)
    return;
vec2 uvCode = texelFetch(in_uv_codes, p, 0).xy;
float cbN = uvCode.x * u_code_unit_c;
float crN = uvCode.y * u_code_unit_c;
#if defined(TD_BR_SEMIPLANAR) && TD_BR_SEMIPLANAR
vec2 packedUv = (u_swap_uv > 0.5) ? vec2(crN, cbN) : vec2(cbN, crN);
imageStore(out_plane_uv, p, vec4(packedUv.x, packedUv.y, 0.0, 0.0));
#else
imageStore(out_plane_cb, p, vec4(cbN, 0.0, 0.0, 0.0));
imageStore(out_plane_cr, p, vec4(crN, 0.0, 0.0, 0.0));
#endif
)GLSL";

		// Pack VerifiedField GPU block vectors into TD's 3*cw x ch RGBA32F motionVecTex and motionMetaTex.
		const char* const kShaderPackMotionAtlasBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_BR_MCW || p.y >= TD_BR_MCH)
    return;
vec4 mv0 = vec4(0.0);
vec4 mm0 = vec4(0.0);
if (u_has_prev > 0.5)
{
    ivec2 sp = clamp(p, ivec2(0), textureSize(prev_field_tex, 0) - ivec2(1));
    vec4 f = texelFetch(prev_field_tex, sp, 0);
    bool ok = (f.z > 0.05) && !isnan(f.x) && !isnan(f.y) && !isinf(f.x) && !isinf(f.y);
    float vx = f.x * u_prev_sign * u_vec_scale_x;
    float vy = f.y * u_prev_sign * u_vec_scale_y;
    mv0 = ok ? vec4(vx, vy, vx, vy) : vec4(0.0);
    mm0 = vec4(u_prev_cls, ok ? 1.0 : 0.0, 0.0, max(0.0, f.w));
}
imageStore(out_mv, p, mv0);
imageStore(out_mm, p, mm0);

vec4 mv1 = vec4(0.0);
vec4 mm1 = vec4(0.0);
if (u_has_next > 0.5)
{
    ivec2 sp = clamp(p, ivec2(0), textureSize(next_field_tex, 0) - ivec2(1));
    vec4 f = texelFetch(next_field_tex, sp, 0);
    bool ok = (f.z > 0.05) && !isnan(f.x) && !isnan(f.y) && !isinf(f.x) && !isinf(f.y);
    float vx = f.x * u_next_sign * u_vec_scale_x;
    float vy = f.y * u_next_sign * u_vec_scale_y;
    mv1 = ok ? vec4(vx, vy, vx, vy) : vec4(0.0);
    mm1 = vec4(u_next_cls, ok ? 1.0 : 0.0, 0.0, max(0.0, f.w));
}
imageStore(out_mv, ivec2(p.x + TD_BR_MCW, p.y), mv1);
imageStore(out_mm, ivec2(p.x + TD_BR_MCW, p.y), mm1);

// Slot 2 (carry) uses the 1-hop backward t -> t-1 motion field when available.
imageStore(out_mv, ivec2(p.x + 2 * TD_BR_MCW, p.y), mv0);
imageStore(out_mm, ivec2(p.x + 2 * TD_BR_MCW, p.y), mm0);
)GLSL";

		// Late-carry output apply: out_plane_y = unclipped (recY + u_fade_keep * lcDelta) * u_code_unit.
		const char* const kShaderApplyLateCarryBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_BR_W || p.y >= TD_BR_H)
    return;
float recCode = texelFetch(in_rec_y, p, 0).r;
float lcDelta = texelFetch(in_lc_delta, p, 0).r;
float safeDelta = (isnan(lcDelta) || isinf(lcDelta)) ? 0.0 : (lcDelta * clamp(u_fade_keep, 0.0, 1.0));
float outCode = recCode + safeDelta;
imageStore(out_plane_y, p, vec4(outCode * u_code_unit, 0.0, 0.0, 0.0));
)GLSL";
	}

	struct TdHostConnection::LiveGpuRuntime
	{
		struct CodeRingSlot
		{
			bool valid = false;
			uint64_t seq = Gpu::kInvalidBandRingSeq;
			int w = 0;
			int h = 0;
			int sourceBits = 0;
			bool hasClean = false;
			uint64_t tick = 0;
			pl_tex codeTex = nullptr; // w x h R32F signal codes (clean when hasClean, else received codes)
		};

		struct ChromaHistSlot
		{
			bool valid = false;
			uint64_t seq = Gpu::kInvalidBandRingSeq;
			int cw = 0;
			int ch = 0;
			int sourceBits = 0;
			pl_tex uvTex = nullptr;   // cw x ch RG32F signal codes
		};

		pl_gpu ownerGpu = nullptr;
		VpSkeleton::PlTexBackend arenaBackend;
		VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena;
		Gpu::TdV2GpuEngine lumaEngine;
		Gpu::TdV2ChromaGpuEngine chromaEngine;
		Gpu::TdV2GpuLateCarryController lateCarry;
		TdV2SliceWork sliceWork;
		VpvGpu::ParamSsboPool bridgeSsboPool;

		VpSkeleton::SpareHost* registeredSpare = nullptr;
		Vpv::Skeleton::IExternalDemand* spareDemand = nullptr;
		const void* spareHostKey = nullptr;
		uint64_t sparePrecomputeRuns = 0;

		std::array<CodeRingSlot, Gpu::TdV2GpuEngine::kBandRingSlots> codeRing{};
		uint64_t codeRingTick = 0;
		std::array<ChromaHistSlot, 2> chromaHist{};
		int chromaHistWrite = 0;

		pl_tex motionVecAtlasTex = nullptr;   // 3*cw x ch RGBA32F
		pl_tex motionMetaAtlasTex = nullptr;  // 3*cw x ch RGBA32F
		pl_tex dummyFieldTex = nullptr;       // 1x1 RGBA32F
		pl_tex recYScratchTex = nullptr;      // w x h R32F (used when P10 clean split separates recY from cleanY)
		pl_tex outYCodeTex = nullptr;         // w x h R32F (luma engine / late-carry code output)
		pl_tex tdDeltaTex = nullptr;          // w x h RG32F (luma engine signed delta output for H4 snapshot)
		pl_tex curUvCodeTex = nullptr;        // cw x ch RG32F (unpacked received chroma codes)
		pl_tex codedDeltaTex = nullptr;       // cw x ch RG32F (chroma coded-grid delta output)
		pl_tex outDelivUvTex = nullptr;       // cw x ch RGBA32F (chroma delivered UV code output)
		pl_tex wrappedFoMaskTex = nullptr;    // wrapped D3D11 shared FastObjects swept corridor mask (R8_UNORM)
#ifdef _WIN32
		ID3D11Texture2D* wrappedFoMaskSrc = nullptr;
#else
		void* wrappedFoMaskSrc = nullptr;
#endif
		pl_tex outPlanes[3][3] = {};          // [slot 0=main, 1=phase/extra, 2=crossfade][plane 0..2]

		int reservedW = 0;
		int reservedH = 0;
		int reservedCW = 0;
		int reservedCH = 0;
		Preset reservedPreset = Preset::RealTime;
		bool reservedNorm16 = false;
		bool vramDeclared = false;
		uint64_t lastDispatches = 0;
		uint64_t lastBandRingHits = 0;
		uint64_t lastBandRingMisses = 0;
		size_t lastActiveRefs = 0;
		bool lastLateCarryApplied = false;
		VpMotion::IVectorEngine* vectorEngine = nullptr;
		uint64_t lastMotionEra = 0;
		bool hasMotionEra = false;

		LiveGpuRuntime()
			: arenaBackend(nullptr)
			, arena(arenaBackend)
			, sliceWork(VpSkeleton::kTdBlocks, 10u)
		{
		}

		void UnbindSpare()
		{
			sliceWork.ClearPendingWork();
			if (registeredSpare != nullptr)
			{
				registeredSpare->Slot().Unregister(&sliceWork);
				registeredSpare = nullptr;
			}
			if (spareDemand != nullptr && spareHostKey != nullptr)
			{
				spareDemand->SetTdDeclaredSliceMs(spareHostKey, 0.0, 0);
			}
			spareDemand = nullptr;
			spareHostKey = nullptr;
		}

		void ForgetHistory(pl_gpu gpu)
		{
			const bool canDestroy = (gpu != nullptr) && (ownerGpu == nullptr || ownerGpu == gpu);
			lumaEngine.ResetCarry(canDestroy ? gpu : nullptr);
			lumaEngine.FlushBandRingCache(nullptr);
			chromaEngine.Reset();
			if (canDestroy)
				lateCarry.Reset(gpu);
			else
				lateCarry.ForgetGpuHandles();
			for (CodeRingSlot& s : codeRing)
			{
				s.valid = false;
				s.seq = Gpu::kInvalidBandRingSeq;
				s.hasClean = false;
			}
			for (ChromaHistSlot& cs : chromaHist)
			{
				cs.valid = false;
				cs.seq = Gpu::kInvalidBandRingSeq;
			}
			sliceWork.ClearPendingWork();
		}

		static uint64_t EstimatedBridgePersistentBytes(int w, int h, int cw, int ch)
		{
			if (w <= 0 || h <= 0)
				return 0;
			const uint64_t px = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
			const uint64_t cpx = (cw > 0 && ch > 0) ? (static_cast<uint64_t>(cw) * static_cast<uint64_t>(ch)) : 0u;
			const uint64_t mCells = static_cast<uint64_t>((w + kCanonicalBlockPx - 1) / kCanonicalBlockPx) *
				static_cast<uint64_t>((h + kCanonicalBlockPx - 1) / kCanonicalBlockPx);
			// 4-slot codeRing (R32F) + recYScratch/outYCode (2x R32F) + tdDelta (RG32F) + 2-slot chromaHist/curUv/codedDelta (4x RG32F)
			// + outDelivUv (RGBA32F) + motionVec/Meta atlases (2x 3*mCells RGBA32F) + 1 main stage output set (R16 + RG16).
			return (static_cast<uint64_t>(Gpu::TdV2GpuEngine::kBandRingSlots) + 2u) * px * 4u +
				px * 8u +
				4u * cpx * 8u +
				cpx * 16u +
				(6u * mCells + 1u) * 16u +
				px * 2u + cpx * 4u;
		}

		uint64_t BridgeAllocatedBytes() const
		{
			uint64_t total = 0;
			for (const CodeRingSlot& s : codeRing)
				total += VpSkeleton::TexBytesOf(s.codeTex);
			for (const ChromaHistSlot& cs : chromaHist)
				total += VpSkeleton::TexBytesOf(cs.uvTex);
			total += VpSkeleton::TexBytesOf(motionVecAtlasTex);
			total += VpSkeleton::TexBytesOf(motionMetaAtlasTex);
			total += VpSkeleton::TexBytesOf(dummyFieldTex);
			total += VpSkeleton::TexBytesOf(recYScratchTex);
			total += VpSkeleton::TexBytesOf(outYCodeTex);
			total += VpSkeleton::TexBytesOf(tdDeltaTex);
			total += VpSkeleton::TexBytesOf(curUvCodeTex);
			total += VpSkeleton::TexBytesOf(codedDeltaTex);
			total += VpSkeleton::TexBytesOf(outDelivUvTex);
			for (int s = 0; s < 3; ++s)
				for (int p = 0; p < 3; ++p)
					total += VpSkeleton::TexBytesOf(outPlanes[s][p]);
			return total;
		}

		uint64_t TotalAllocatedPersistentBytes() const
		{
			return lumaEngine.AllocatedPersistentVramBytes() +
				chromaEngine.AllocatedPersistentVramBytes() +
				lateCarry.AllocatedPersistentVramBytes() +
				BridgeAllocatedBytes();
		}

		bool HoldsAnyGpu() const
		{
			return ownerGpu != nullptr ||
				lumaEngine.HasReleasableGpuResources() ||
				TotalAllocatedPersistentBytes() > 0u ||
				arena.ReservedBytes() > 0u ||
				bridgeSsboPool.AnyAllocated();
		}

		void ReleaseAll(pl_gpu gpu, const void* vramOwner)
		{
			UnbindSpare();
			const bool canDestroy = (gpu != nullptr) && (ownerGpu == nullptr || ownerGpu == gpu);
			if (canDestroy)
			{
				lumaEngine.Release(gpu);
				chromaEngine.Release(gpu);
				lateCarry.Reset(gpu);
				arenaBackend.gpu = gpu;
				arena.Release();
				arenaBackend.gpu = nullptr;
				for (CodeRingSlot& s : codeRing)
				{
					if (s.codeTex != nullptr) pl_tex_destroy(gpu, &s.codeTex);
					s = CodeRingSlot{};
				}
				for (ChromaHistSlot& cs : chromaHist)
				{
					if (cs.uvTex != nullptr) pl_tex_destroy(gpu, &cs.uvTex);
					cs = ChromaHistSlot{};
				}
				if (motionVecAtlasTex != nullptr) pl_tex_destroy(gpu, &motionVecAtlasTex);
				if (motionMetaAtlasTex != nullptr) pl_tex_destroy(gpu, &motionMetaAtlasTex);
				if (dummyFieldTex != nullptr) pl_tex_destroy(gpu, &dummyFieldTex);
				if (recYScratchTex != nullptr) pl_tex_destroy(gpu, &recYScratchTex);
				if (outYCodeTex != nullptr) pl_tex_destroy(gpu, &outYCodeTex);
				if (tdDeltaTex != nullptr) pl_tex_destroy(gpu, &tdDeltaTex);
				if (curUvCodeTex != nullptr) pl_tex_destroy(gpu, &curUvCodeTex);
				if (codedDeltaTex != nullptr) pl_tex_destroy(gpu, &codedDeltaTex);
				if (outDelivUvTex != nullptr) pl_tex_destroy(gpu, &outDelivUvTex);
				if (wrappedFoMaskTex != nullptr) pl_tex_destroy(gpu, &wrappedFoMaskTex);
				wrappedFoMaskSrc = nullptr;
				for (int s = 0; s < 3; ++s)
				{
					for (int p = 0; p < 3; ++p)
					{
						if (outPlanes[s][p] != nullptr)
							pl_tex_destroy(gpu, &outPlanes[s][p]);
					}
				}
				bridgeSsboPool.Destroy(gpu);
			}
			else
			{
				// Dead or mismatched pl_gpu: forget handles safely without dereferencing a destroyed device!
				lumaEngine.Release(nullptr);
				chromaEngine.Release(nullptr);
				lateCarry.ForgetGpuHandles();
				arenaBackend.gpu = nullptr;
				arena.Release();
				for (CodeRingSlot& s : codeRing)
					s = CodeRingSlot{};
				for (ChromaHistSlot& cs : chromaHist)
					cs = ChromaHistSlot{};
				motionVecAtlasTex = nullptr;
				motionMetaAtlasTex = nullptr;
				dummyFieldTex = nullptr;
				recYScratchTex = nullptr;
				outYCodeTex = nullptr;
				tdDeltaTex = nullptr;
				curUvCodeTex = nullptr;
				codedDeltaTex = nullptr;
				outDelivUvTex = nullptr;
				wrappedFoMaskTex = nullptr;
				wrappedFoMaskSrc = nullptr;
				for (int s = 0; s < 3; ++s)
					for (int p = 0; p < 3; ++p)
						outPlanes[s][p] = nullptr;
				bridgeSsboPool.Forget();
			}
			ownerGpu = nullptr;
			reservedW = 0;
			reservedH = 0;
			reservedCW = 0;
			reservedCH = 0;
			lastDispatches = 0;
			lastBandRingHits = 0;
			lastBandRingMisses = 0;
			lastActiveRefs = 0;
			lastLateCarryApplied = false;
			if (vramDeclared && vramOwner != nullptr)
			{
				VpSkeleton::VramUsers::Instance().Release(vramOwner, VpSkeleton::kUserTemporalDetail);
				vramDeclared = false;
			}
		}

		pl_tex ResolveSharedFastObjectMaskTex(pl_gpu gpu, ID3D11Texture2D* d3dTex, int expectedCw, int expectedCh)
		{
#ifdef _WIN32
			if (gpu == nullptr || d3dTex == nullptr || expectedCw <= 0 || expectedCh <= 0)
			{
				if (wrappedFoMaskTex != nullptr && gpu != nullptr && (ownerGpu == nullptr || ownerGpu == gpu))
					pl_tex_destroy(gpu, &wrappedFoMaskTex);
				else
					wrappedFoMaskTex = nullptr;
				wrappedFoMaskSrc = nullptr;
				return nullptr;
			}
			if (wrappedFoMaskTex != nullptr && wrappedFoMaskSrc == d3dTex &&
				wrappedFoMaskTex->params.w == expectedCw && wrappedFoMaskTex->params.h == expectedCh)
			{
				return wrappedFoMaskTex;
			}
			if (wrappedFoMaskTex != nullptr)
				pl_tex_destroy(gpu, &wrappedFoMaskTex);
			wrappedFoMaskSrc = nullptr;
			pl_d3d11_wrap_params wp{};
			wp.tex = reinterpret_cast<ID3D11Resource*>(d3dTex);
			pl_tex wrapped = pl_d3d11_wrap(gpu, &wp);
			if (wrapped == nullptr || !wrapped->params.sampleable ||
				wrapped->params.w != expectedCw || wrapped->params.h != expectedCh)
			{
				if (wrapped != nullptr)
					pl_tex_destroy(gpu, &wrapped);
				return nullptr;
			}
			wrappedFoMaskTex = wrapped;
			wrappedFoMaskSrc = d3dTex;
			return wrappedFoMaskTex;
#else
			(void)gpu; (void)d3dTex; (void)expectedCw; (void)expectedCh;
			return nullptr;
#endif
		}

		void EnsureDeviceMatch(pl_gpu gpu, const void* vramOwner)
		{
			if (ownerGpu != nullptr && ownerGpu != gpu)
				ReleaseAll(nullptr, vramOwner);
			ownerGpu = gpu;
			arenaBackend.gpu = gpu;
		}

		bool EnsureArenaReserved(pl_gpu gpu, int w, int h, int cw, int ch,
			DeliveredChromaFormat delivFmt, ChromaSubsampling codedSub, const Config& cfg)
		{
			const bool norm16 = ShouldUseNorm16Bands(cfg);
			if (reservedW == w && reservedH == h && reservedCW == cw && reservedCH == ch &&
				reservedPreset == cfg.preset && reservedNorm16 == norm16 && arena.ReservedBytes() > 0u)
			{
				return true;
			}
			std::vector<VpSkeleton::ArenaRequest> allReqs =
				Gpu::TdV2GpuEngine::ArenaRequestsForConfig(gpu, w, h, cfg);
			if (cw > 0 && ch > 0)
			{
				const std::vector<VpSkeleton::ArenaRequest> chromaReqs =
					Gpu::TdV2ChromaGpuEngine::ArenaRequestsForConfig(
						gpu, w, h, codedSub, delivFmt, cfg, ChromaGridStatus::Identified);
				allReqs.insert(allReqs.end(), chromaReqs.begin(), chromaReqs.end());
			}
			if (!arena.Reserve(VpSkeleton::PlanArena(allReqs, VpSkeleton::Tier::T2)))
				return false;
			reservedW = w;
			reservedH = h;
			reservedCW = cw;
			reservedCH = ch;
			reservedPreset = cfg.preset;
			reservedNorm16 = norm16;
			return true;
		}

		// Find or unpack a frame's luma R32F signal-code plane into the 4-slot codeRing (shared 1:1 between P3 spare and Entrance!).
		pl_tex EnsureCodeRingLuma(
			pl_gpu gpu,
			pl_dispatch dispatch,
			uint64_t seq,
			pl_tex srcYTex,
			int sourceBits,
			double codeUnit,
			const GrainSplit::Gpu::Frame* p10Frame,
			pl_tex recYOutScratch,
			bool& outHasClean,
			int& ioDispatches)
		{
			outHasClean = false;
			if (!gpu || !dispatch || !srcYTex || srcYTex->params.w <= 0 || srcYTex->params.h <= 0 || !(codeUnit > 0.0))
				return nullptr;
			const int w = srcYTex->params.w;
			const int h = srcYTex->params.h;
			const bool wantClean = (p10Frame != nullptr);

			for (CodeRingSlot& s : codeRing)
			{
				if (s.valid && s.seq == seq && s.w == w && s.h == h && s.sourceBits == sourceBits && s.codeTex != nullptr)
				{
					if (!wantClean || s.hasClean)
					{
						s.tick = ++codeRingTick;
						outHasClean = s.hasClean;
						if (recYOutScratch == nullptr)
							return s.codeTex;
					}
				}
			}

			int pick = 0;
			uint64_t oldest = UINT64_MAX;
			for (size_t i = 0; i < codeRing.size(); ++i)
			{
				if (!codeRing[i].valid)
				{
					pick = static_cast<int>(i);
					break;
				}
				if (codeRing[i].tick < oldest)
				{
					oldest = codeRing[i].tick;
					pick = static_cast<int>(i);
				}
			}

			const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
			if (!fmtR32)
				return nullptr;
			CodeRingSlot& slot = codeRing[static_cast<size_t>(pick)];
			if (!Gpu::Detail::EnsureTex(gpu, slot.codeTex, w, h, fmtR32, true, true, false, false))
				return nullptr;

			pl_tex recTarget = (recYOutScratch != nullptr) ? recYOutScratch : slot.codeTex;
			std::string hdr = VpvGpu::DefineInt("TD_BR_W", w) + VpvGpu::DefineInt("TD_BR_H", h);
			std::vector<pl_shader_desc> descs;
			descs.push_back(VpvGpu::Sampled("src_plane", srcYTex));
			descs.push_back(VpvGpu::Storage("out_rec_y", recTarget));
			if (p10Frame != nullptr && recYOutScratch != nullptr)
			{
				hdr += VpvGpu::DefineInt("TD_BR_HAS_P10", 1);
				hdr += GrainSplit::Gpu::ViewGlsl(p10Frame->storage, p10Frame->codeUnit);
				GrainSplit::Gpu::BindView(*p10Frame, descs);
				descs.push_back(VpvGpu::Storage("out_clean_y", slot.codeTex));
			}
			float uCu = static_cast<float>(codeUnit);
			pl_shader_var vars[1] = { VpvGpu::Var("u_code_unit", &uCu) };
			if (!VpvGpu::PassWithParamSsboOverflow(
				gpu, dispatch, bridgeSsboPool, "td_stage4_unpack_luma_codes", hdr, kShaderUnpackLumaCodesBody,
				descs.data(), static_cast<int>(descs.size()), vars, 1,
				Gpu::Detail::GroupsFor(w, 16), Gpu::Detail::GroupsFor(h, 16), 0, 16, 16))
			{
				slot.valid = false;
				return nullptr;
			}
			++ioDispatches;
			slot.valid = true;
			slot.seq = seq;
			slot.w = w;
			slot.h = h;
			slot.sourceBits = sourceBits;
			slot.hasClean = (p10Frame != nullptr && recYOutScratch != nullptr);
			slot.tick = ++codeRingTick;
			outHasClean = slot.hasClean;
			return slot.codeTex;
		}
	};

	TdHostConnection::TdHostConnection() = default;

	TdHostConnection::~TdHostConnection()
	{
		Release(nullptr);
	}

	bool SkeletonTdProducts::AcquireBytes(VpSkeleton::ProductId id, uint64_t seq, std::vector<uint8_t>& out, size_t minBytes,
		uint32_t* outWidth, uint32_t* outHeight)
	{
		if (demand_ == nullptr || host_ == nullptr)
			return false;
		const Vpv::Skeleton::FrameMemo fm = demand_->MemoFor(host_, seq);
		if (!fm.Valid())
			return false;
		const VpSkeleton::AcquireResult r = fm.memo->Acquire(id, seq, VpSkeleton::AcquireForm::Cpu);
		if (!r.Ok() || r.cpu == nullptr || r.cpuBytes < minBytes)
			return false;
		out.assign(r.cpu, r.cpu + r.cpuBytes);
		if (outWidth != nullptr)
			*outWidth = r.gpu.width;
		if (outHeight != nullptr)
			*outHeight = r.gpu.height;
		return true;
	}

	bool SkeletonTdProducts::ReadP15(uint64_t seq, QualityPattern::Record& rec, bool& causal)
	{
		std::vector<uint8_t> bytes;
		causal = false;
		if (!AcquireBytes(VpSkeleton::kQualityPattern, seq, bytes, sizeof(QualityPattern::Record)))
		{
			causal = true;
			if (!AcquireBytes(VpSkeleton::kQualityPatternCausal, seq, bytes, sizeof(QualityPattern::Record)))
				return false;
		}
		std::memcpy(&rec, bytes.data(), sizeof(QualityPattern::Record));
		return true;
	}

	bool SkeletonTdProducts::ReadP16(uint64_t seq, VpUnit::CodingEvidence::SummaryEntry& entry)
	{
		return host_ != nullptr && VpUnit::CodingEvidence::SummaryRegistry::Instance().FindSeq(host_, seq, &entry);
	}

	bool SkeletonTdProducts::ReadFocus(uint64_t seq, std::vector<uint8_t>& bytes)
	{
		uint32_t w = 0;
		uint32_t h = 0;
		if (!AcquireBytes(VpSkeleton::kFocusMap, seq, bytes, size_t(FocusMap::kBytesPerBlock), &w, &h))
			return false;
		lastFocusSeq_ = seq;
		lastFocusW_ = static_cast<int>(w);
		lastFocusH_ = static_cast<int>(h);
		return true;
	}

	bool SkeletonTdProducts::ReadFocusRaster(uint64_t seq, int& width, int& height)
	{
		if (lastFocusSeq_ != seq || lastFocusW_ <= 0 || lastFocusH_ <= 0)
			return false;
		width = lastFocusW_;
		height = lastFocusH_;
		return true;
	}

	bool SkeletonTdProducts::ReadFace(uint64_t seq, std::vector<uint8_t>& bytes)
	{
		uint32_t w = 0;
		uint32_t h = 0;
		if (!AcquireBytes(VpSkeleton::kFaceMask, seq, bytes, FaceMask::kFixedBytes, &w, &h))
			return false;
		lastFaceSeq_ = seq;
		lastFaceW_ = static_cast<int>(w);
		lastFaceH_ = static_cast<int>(h);
		return true;
	}

	bool SkeletonTdProducts::ReadFaceRaster(uint64_t seq, int& width, int& height)
	{
		if (lastFaceSeq_ != seq || lastFaceW_ <= 0 || lastFaceH_ <= 0)
			return false;
		width = lastFaceW_;
		height = lastFaceH_;
		return true;
	}

	void TdHostConnection::PublishStatus()
	{
		std::lock_guard<std::mutex> lock(statusMutex_);
		if (statusShown_ != status_)
			statusShown_ = status_;
	}

	void TdHostConnection::RebuildStatusString()
	{
		if (!active_.load(std::memory_order_relaxed))
		{
			status_.clear();
			PublishStatus();
			return;
		}
		TdCtrlIStatusInput st;
		st.settings = lastRuntimeSettings_;
		st.originalPathway = false;
		st.wiredToLiveRenderer = true;
		st.picturePassConnected = picturePassConnected_;
		st.picturePassSummary = livePictureSummary_;
		st.usableLeadE = usableLeadE_;
		st.aheadBoundBy = aheadBoundBy_;
		st.lateCarried = (horizonDecision_.level == HorizonLevel::LateCarryH4 && horizonDecision_.allowLateCarry);
		st.lateExpired = (horizonDecision_.lateStreak > kMaxLateCarryFrames);
		st.lateStreak = horizonDecision_.lateStreak;
		st.standIns = &standIns_;
		status_ = FormatTdCtrlIStatus(st) + productStatusTail_;
		PublishStatus();
	}

	void TdHostConnection::UnregisterSpareWork()
	{
		if (gpu_)
			gpu_->UnbindSpare();
	}

	void TdHostConnection::Withdraw()
	{
		UnregisterSpareWork();
		if (declaredHost_ == nullptr)
			return;
		if (Vpv::Skeleton::IExternalDemand* demand = demandInjected_ ? declaredDemand_ : Vpv::Skeleton::Demand())
			demand->ClearExternalDemand(declaredHost_, this);
		declaredHost_ = nullptr;
		declaredDemand_ = nullptr;
		faceDeclared_ = false;
		aheadDeclared_ = 0;
		declaredErasures_ = 0;
	}

	void TdHostConnection::ReleaseGpu(pl_gpu gpu)
	{
		if (gpu_)
		{
			gpu_->ReleaseAll(gpu, this);
			gpu_.reset();
		}
		else
		{
			VpSkeleton::VramUsers::Instance().Release(this, VpSkeleton::kUserTemporalDetail);
		}
	}

	void TdHostConnection::ForgetHistory()
	{
		if (gpu_)
			gpu_->ForgetHistory(gpu_->ownerGpu);
		liveSpareShortfall_ = false;
		liveFarthestMissing_ = false;
	}

	void TdHostConnection::Release(pl_gpu gpu)
	{
		if (gpu_)
		{
			gpu_->ReleaseAll(gpu, this);
			gpu_.reset();
		}
		if (!active_.load() && declaredHost_ == nullptr)
			return;
		Withdraw();
		const bool wasActive = active_.exchange(false);
		mode_ = Mode::Off;
		usableLeadE_ = 0;
		horizonInitialized_ = false;
		lastConfiguredTargetLeadE_ = -1;
		horizonDecision_ = HorizonDecision{};
		liveSpareShortfall_ = false;
		liveFarthestMissing_ = false;
		productStatusTail_.clear();
		livePictureSummary_.clear();
		aheadBoundBy_.clear();
		input_ = TdHostFrameInput();
		lastFoMaskD3dTex_ = nullptr;
		snapshot_ = LiveTdProductSnapshot();
		standIns_.Reset();
		status_.clear();
		PublishStatus();
		if (wasActive)
			TdProducts::RemoveRequestingHost();
	}

	void TdHostConnection::OnSettingsApplied(const VpvRenderer::Fields* settings, bool originalPathway, pl_gpu gpu)
	{
		if (!active_.load(std::memory_order_acquire) && declaredHost_ == nullptr && !gpu_)
			return;
		const TdV2RuntimeSettings rs = settings != nullptr ? VpvTdV2Settings::ToTdV2RuntimeSettings(*settings) : TdV2RuntimeSettings();
		const Config config = BuildTdV2Config(rs, originalPathway);
		const TdDependencyActivation dep = ResolveTdDependencies(rs, originalPathway, true);
		if (settings == nullptr || config.mode == Mode::Off || !dep.enableAnalysisLane ||
			!ShouldProduceTdProducts(true, settings->latencyMode, rs.gamesMode))
			Release(gpu);
	}

	bool TdHostConnection::HoldsGpuResources() const
	{
		return gpu_ && gpu_->HoldsAnyGpu();
	}

	uint64_t TdHostConnection::AllocatedGpuBytes() const
	{
		return gpu_ ? (gpu_->TotalAllocatedPersistentBytes() + gpu_->arena.ReservedBytes()) : 0u;
	}

	uint64_t TdHostConnection::LastDispatches() const
	{
		return gpu_ ? gpu_->lastDispatches : 0u;
	}

	uint64_t TdHostConnection::SparePrecomputeRuns() const
	{
		return gpu_ ? gpu_->sparePrecomputeRuns : 0u;
	}

	uint64_t TdHostConnection::EpochSignature() const
	{
		uint64_t h = 1469598103934665603ull;
		auto mix = [&](uint64_t v)
		{
			h ^= v;
			h *= 1099511628211ull;
		};
		mix(static_cast<uint64_t>(mode_));
		mix(static_cast<uint64_t>(horizonDecision_.level));
		mix(static_cast<uint64_t>(horizonDecision_.activeLeadE));
		mix(input_.seq);
		mix(static_cast<uint64_t>(lastConfig_.preset));
		mix(static_cast<uint64_t>(lastConfig_.residualMode));
		return h;
	}

	void TdHostConnection::EnsureDemand(const Frame& f, Vpv::Skeleton::IExternalDemand* demand, bool faceWanted, uint16_t requestedAhead)
	{
		if (demand == nullptr || f.host == nullptr)
		{
			aheadDeclared_ = requestedAhead;
			return;
		}
		const uint64_t erasures = demand->ExternalErasures(f.host);
		if (declaredHost_ == f.host && declaredDemand_ == demand && faceDeclared_ == faceWanted &&
			aheadDeclared_ == requestedAhead && declaredErasures_ == erasures)
			return;
		if (declaredHost_ != nullptr)
			Withdraw();
		VpSkeleton::ConsumerDecl d;
		d.id = kConsumerId;
		d.name = "temporal detail";
		d.aheadDepth = static_cast<uint8_t>((std::min<uint16_t>)(requestedAhead, VpSkeleton::kAheadCeiling));
		VpSkeleton::AddConsume(d, VpSkeleton::kQualityPattern, 0);
		VpSkeleton::AddConsume(d, VpSkeleton::kCodingEvidence, 0);
		VpSkeleton::AddConsume(d, VpSkeleton::kFocusMap, 0);
		if (faceWanted)
			VpSkeleton::AddConsume(d, VpSkeleton::kFaceMask, 0);
		std::vector<VpSkeleton::ConsumerDecl> consumers;
		consumers.push_back(d);
		consumers.push_back(CameraLink::DeclarationOf(CameraLink::CameraConsumer::TemporalDetail));
		const uint64_t before = demand->ExternalErasures(f.host);
		demand->SetRaisingExternalDemandWithAhead(
			f.host, this, consumers, std::vector<VpSkeleton::ProductId>(),
			std::string("temporal detail"), requestedAhead, "temporal detail");
		declaredHost_ = f.host;
		declaredDemand_ = demand;
		demandInjected_ = f.demand != nullptr;
		faceDeclared_ = faceWanted;
		aheadDeclared_ = requestedAhead;
		declaredErasures_ = before;
		++declarations_;
	}

	void TdHostConnection::ReadProducts(const Frame& f, Vpv::Skeleton::IExternalDemand* demand, bool faceWanted, const TdV2RuntimeSettings& rs)
	{
		using VpUnit::CodingEvidence::SummaryEntry;
		input_ = TdHostFrameInput();
		input_.seq = f.seq;
		input_.width = f.width;
		input_.height = f.height;
		input_.grid = TdCellGrid::ForFrame(f.width, f.height);
		SkeletonTdProducts own(demand, f.host);
		ITdSharedProducts* products = f.products != nullptr ? f.products : (demand != nullptr ? &own : nullptr);

		// P15: the one frame-role product (TD owns no detector).
		QualityPattern::Record rec;
		std::memset(&rec, 0, sizeof(rec));
		bool causal = false;
		const bool haveRec = products != nullptr && products->ReadP15(f.seq, rec, causal);
		const QualityPattern::View view = QualityPattern::Read(haveRec ? &rec : nullptr, causal);
		input_.role = FrameRoleInputFromView(view, &standIns_, haveRec ? &rec : nullptr);

		// P16: the per-frame CPU summary of N, N-1, N-2 (absent -> the named stand-in is engaged inside the source).
		SummaryEntry cur, prev1, prev2;
		const bool haveCur = products != nullptr && products->ReadP16(f.seq, cur);
		const bool havePrev1 = haveCur && f.seq >= 1u && products->ReadP16(f.seq - 1u, prev1);
		const bool havePrev2 = haveCur && f.seq >= 2u && products->ReadP16(f.seq - 2u, prev2);
		const SharedCodingGridSource grid(haveCur ? &cur : nullptr, havePrev1 ? &prev1 : nullptr, havePrev2 ? &prev2 : nullptr);
		input_.codingGrid = grid.Measure(nullptr, nullptr, nullptr, f.width, f.height, haveCur ? cur.sourceBits : 0, &standIns_);
		const double forensicStep10 = haveRec ? static_cast<double>(rec.QuantStepCodes()) : 1.0;
		const double baseLsbStep = DepthScale(haveCur ? cur.sourceBits : 10) * (std::max)(1.0, forensicStep10);
		if ((input_.codingGrid.valid && input_.codingGrid.stepMean > DepthScale(haveCur ? cur.sourceBits : 10)) || forensicStep10 > 1.05)
		{
			input_.hasStepPrior = true;
			input_.estimatedStepDelta = (input_.codingGrid.valid && input_.codingGrid.stepMean > baseLsbStep)
				? input_.codingGrid.stepMean : baseLsbStep;
			standIns_.Clear(StandInKind::StepPriorDefault);
		}
		else
		{
			input_.hasStepPrior = false;
			input_.estimatedStepDelta = 0.0;
		}

		// Face mask: read only while face_detect is on.
		std::vector<uint8_t> faceBytes;
		FaceMask::View faceView;
		bool faceGridResolved = false;
		if (faceWanted && products != nullptr && products->ReadFace(f.seq, faceBytes))
		{
			faceView.data = faceBytes.data();
			faceView.bytes = faceBytes.size();
			int faceRasterW = 0;
			int faceRasterH = 0;
			(void)products->ReadFaceRaster(f.seq, faceRasterW, faceRasterH);
			const int exactW = faceRasterW > 0 ? faceRasterW : f.sourceWidth;
			const int exactH = faceRasterH > 0 ? faceRasterH : f.sourceHeight;
			faceGridResolved = ResolveFaceGrid(faceBytes, exactW, exactH, f.width, f.height, faceView.grid);
		}
		const FaceMaskCellsResult face = FaceMaskCellsFrom(faceView, input_.grid, faceWanted, &standIns_,
			f.cropOriginX, f.cropOriginY, f.width, f.height, f.sourceWidth, f.sourceHeight);
		input_.hasFaceMask = face.produced;
		input_.faceMask = face.mask;

		// Focus map: focus-change cells = TD's existing hard veto (explicitFocusChangeCells); explicitDefocusedCells stays null (Owner 12-05).
		std::vector<uint8_t> focusBytes;
		const bool haveFocus = products != nullptr && f.width > 0 && f.height > 0 && products->ReadFocus(f.seq, focusBytes);
		int focusRasterW = 0;
		int focusRasterH = 0;
		if (haveFocus)
			(void)products->ReadFocusRaster(f.seq, focusRasterW, focusRasterH);
		const FocusMap::Geometry geometry = haveFocus
			? ResolveFocusGeometry(focusBytes.size(), focusRasterW, focusRasterH, f.sourceWidth, f.sourceHeight,
				faceGridResolved ? &faceView.grid : nullptr, f.width, f.height)
			: FocusMap::Geometry::Make((std::max)(f.width, 0), (std::max)(f.height, 0));
		const FocusCellsResult focus = FocusCellsFrom(geometry, haveFocus ? focusBytes.data() : nullptr, haveFocus ? focusBytes.size() : 0,
			input_.grid, &standIns_, f.cropOriginX, f.cropOriginY, f.width, f.height, f.sourceWidth, f.sourceHeight);
		input_.hasFocus = focus.produced;
		input_.focusChange = focus.focusChange;
		input_.inFocusConf = focus.inFocusConf;

		lastFoMaskD3dTex_ = (f.fastObjects != nullptr && f.fastObjects->hasFrame && f.fastObjects->frameIndex == f.seq)
			? f.fastObjectMaskD3dTex : nullptr;
		// Wave B: Fast Objects / Sports Ball protection mask.
		size_t fastObjProtectedCells = 0;
		if (f.fastObjects != nullptr && f.fastObjects->hasFrame && f.fastObjects->count > 0u &&
			f.fastObjects->frameIndex == f.seq && input_.grid.Valid())
		{
			const float cropX = std::isfinite(f.cropOriginX) ? f.cropOriginX : 0.0f;
			const float cropY = std::isfinite(f.cropOriginY) ? f.cropOriginY : 0.0f;
			const float cellPxX = static_cast<float>(QualityPattern::kBlockGridCellEdge);
			const float cellPxY = static_cast<float>(QualityPattern::kBlockGridCellEdge);
			const float cellHalfDiag = 0.5f * std::hypot(cellPxX, cellPxY);
			const uint32_t trackCount = (std::min)(f.fastObjects->count, FastObjects::kMaxTracksHardCap);   // VPV-FALLBACK none: array bound
			CellMask foMask;
			for (uint32_t ti = 0; ti < trackCount; ++ti)
			{
				const FastObjects::FastObjectTrack& trk = f.fastObjects->tracks[ti];
				if (!FastObjects::IsProtectableTrack(trk))
					continue;
				if (!std::isfinite(trk.cx) || !std::isfinite(trk.cy) ||
					!std::isfinite(trk.radiusPx) || !std::isfinite(trk.posSigmaPx))
					continue;
				const bool hasCap = std::isfinite(trk.disocclusionCapsule.radiusPx) && trk.disocclusionCapsule.radiusPx > 0.0f &&
					std::isfinite(trk.disocclusionCapsule.x0) && std::isfinite(trk.disocclusionCapsule.y0) &&
					std::isfinite(trk.disocclusionCapsule.x1) && std::isfinite(trk.disocclusionCapsule.y1);
				if (trk.hasImpulse && (!std::isfinite(trk.impulseX) || !std::isfinite(trk.impulseY)))
					continue;
				if (foMask.cells.empty())
				{
					foMask.cellsW = input_.grid.cellsW;
					foMask.cellsH = input_.grid.cellsH;
					foMask.cells.assign(input_.grid.Cells(), uint8_t(0));
				}
				const float d = 2.0f + 3.0f * (std::max)(trk.posSigmaPx, 0.0f) + cellHalfDiag;
				const float r = (std::max)(trk.radiusPx, 1.0f);
				const float capR = hasCap ? (std::max)(trk.disocclusionCapsule.radiusPx, r) : r;
				float minX = trk.cx - r - d;
				float maxX = trk.cx + r + d;
				float minY = trk.cy - r - d;
				float maxY = trk.cy + r + d;
				if (hasCap)
				{
					minX = (std::min)(minX, (std::min)(trk.disocclusionCapsule.x0, trk.disocclusionCapsule.x1) - capR - d);
					maxX = (std::max)(maxX, (std::max)(trk.disocclusionCapsule.x0, trk.disocclusionCapsule.x1) + capR + d);
					minY = (std::min)(minY, (std::min)(trk.disocclusionCapsule.y0, trk.disocclusionCapsule.y1) - capR - d);
					maxY = (std::max)(maxY, (std::max)(trk.disocclusionCapsule.y0, trk.disocclusionCapsule.y1) + capR + d);
				}
				if (trk.hasImpulse)
				{
					minX = (std::min)(minX, trk.impulseX - capR - d);
					maxX = (std::max)(maxX, trk.impulseX + capR + d);
					minY = (std::min)(minY, trk.impulseY - capR - d);
					maxY = (std::max)(maxY, trk.impulseY + capR + d);
					if (std::isfinite(trk.vx) && std::isfinite(trk.vy))
					{
						minX = (std::min)(minX, trk.cx + trk.vx - capR - d);
						maxX = (std::max)(maxX, trk.cx + trk.vx + capR + d);
						minY = (std::min)(minY, trk.cy + trk.vy - capR - d);
						maxY = (std::max)(maxY, trk.cy + trk.vy + capR + d);
					}
				}
				if (trk.hasBackVector && std::isfinite(trk.backVx) && std::isfinite(trk.backVy))
				{
					minX = (std::min)(minX, trk.cx - trk.backVx - r - d);
					maxX = (std::max)(maxX, trk.cx - trk.backVx + r + d);
					minY = (std::min)(minY, trk.cy - trk.backVy - r - d);
					maxY = (std::max)(maxY, trk.cy - trk.backVy + r + d);
				}
				if (std::isfinite(trk.streakLenPx) && trk.streakLenPx > r)
				{
					const float halfStrk = 0.5f * trk.streakLenPx;
					minX = (std::min)(minX, trk.cx - halfStrk - r - d);
					maxX = (std::max)(maxX, trk.cx + halfStrk + r + d);
					minY = (std::min)(minY, trk.cy - halfStrk - r - d);
					maxY = (std::max)(maxY, trk.cy + halfStrk + r + d);
				}
				if (!trk.maskBox.Empty())
				{
					minX = (std::min)(minX, static_cast<float>(trk.maskBox.left) - d);
					maxX = (std::max)(maxX, static_cast<float>(trk.maskBox.right) + d);
					minY = (std::min)(minY, static_cast<float>(trk.maskBox.top) - d);
					maxY = (std::max)(maxY, static_cast<float>(trk.maskBox.bottom) + d);
				}
				const int cx0 = (std::max)(0, static_cast<int>(std::floor((minX - cropX) / cellPxX)));
				const int cy0 = (std::max)(0, static_cast<int>(std::floor((minY - cropY) / cellPxY)));
				const int cx1 = (std::min)(input_.grid.cellsW - 1, static_cast<int>(std::floor((maxX - cropX) / cellPxX)));
				const int cy1 = (std::min)(input_.grid.cellsH - 1, static_cast<int>(std::floor((maxY - cropY) / cellPxY)));
				for (int cy = cy0; cy <= cy1; ++cy)
				{
					const float py = cropY + (static_cast<float>(cy) + 0.5f) * cellPxY;
					for (int cx = cx0; cx <= cx1; ++cx)
					{
						const size_t idx = static_cast<size_t>(cy) * static_cast<size_t>(input_.grid.cellsW) + static_cast<size_t>(cx);
						if (foMask.cells[idx] != 0u)
							continue;
						const float px = cropX + (static_cast<float>(cx) + 0.5f) * cellPxX;
						if (FastObjects::IsProtectedForTemporalDetail(*f.fastObjects, px, py, 2.0f + cellHalfDiag))
						{
							foMask.cells[idx] = 1u;
							++fastObjProtectedCells;
						}
					}
				}
			}
			if (fastObjProtectedCells > 0u)
			{
				input_.hasFastObjectMask = true;
				input_.fastObjectMask = std::move(foMask);
				standIns_.Engage(StandInKind::FastObjectMaskActive, "fast objects: protecting moving ball cells");
			}
		}

		LiveTdProductInputs in;
		in.settings = rs;
		in.originalPathway = false;
		in.timeUs = f.timeUs;
		in.codingEvidenceValid = haveCur && !cur.missing;
		in.qualityPatternValid = view.available && !causal;
		in.qualityPatternCausalValid = view.available && causal;
		in.lateCarried = (horizonDecision_.level == HorizonLevel::LateCarryH4 && horizonDecision_.allowLateCarry);
		in.lateExpired = (horizonDecision_.lateStreak > kMaxLateCarryFrames);
		in.wiredToLiveRenderer = true;
		in.picturePassConnected = picturePassConnected_;
		snapshot_ = BuildLiveTdProductSnapshot(in);

		const VpSkeleton::Admission::LatencyMode effLatencyMode =
			(f.latencyMode != VpSkeleton::Admission::LatencyMode::Standard)
			? f.latencyMode
			: (f.settings != nullptr ? f.settings->latencyMode : f.latencyMode);
		const bool effBackwardOnly = f.backwardOnly ||
			(effLatencyMode == VpSkeleton::Admission::LatencyMode::Games);
		const int activeAhead = static_cast<int>(aheadDeclared_);
		int usableLead = 0;
		std::string boundBy;
		if (effBackwardOnly || horizonDecision_.backwardOnly)
		{
			usableLead = 0;
			boundBy = effBackwardOnly ? "games mode (backward-only)" : "horizon step-down";
		}
		else
		{
			const VpSkeleton::QueueWindowBoard* const board = f.windowBoard != nullptr
				? f.windowBoard
				: (demand != nullptr ? demand->WindowBoardOf(f.host) : nullptr);
			VpSkeleton::QueueWindow window;
			if (board != nullptr && board->Read(&window))
			{
				usableLead = (std::min)(activeAhead, static_cast<int>(window.aheadCompute));
				if (usableLead < ClampLookaheadFrames(rs.lookaheadFrames))
				{
					if (activeAhead < ClampLookaheadFrames(rs.lookaheadFrames))
						boundBy = "horizon";
					else if (window.aheadBinding == VpSkeleton::AheadBinding::Budget)
						boundBy = "budget";
					else if (window.aheadBinding == VpSkeleton::AheadBinding::Ceiling)
						boundBy = "ceiling";
					else
						boundBy = "queue/budget";
				}
			}
			else
			{
				usableLead = 0;
				boundBy = "queue/budget";
			}
		}
		usableLeadE_ = usableLead;
		aheadBoundBy_ = boundBy;

		productStatusTail_ = std::string(" | products: ") + QualityPattern::StatusText(view) + ", coding evidence: " +
			(in.codingEvidenceValid ? "available" : "absent") + ", " + focus.note + ", " + face.note;
		if (fastObjProtectedCells > 0u)
			productStatusTail_ += ", fast objects: " + std::to_string(fastObjProtectedCells) + " cells protected";
		if (demand == nullptr)
		{
			productStatusTail_ += " | no skeleton module: the shared products are unavailable";
		}
		else
		{
			const std::string producer = demand->QualityPatternStatusOf(f.host);
			if (!producer.empty())
				productStatusTail_ += " | " + producer;
		}
	}

	void TdHostConnection::OnFrameLive(const Frame& f)
	{
		TdV2RuntimeSettings rs = f.settings != nullptr ? VpvTdV2Settings::ToTdV2RuntimeSettings(*f.settings) : TdV2RuntimeSettings();
		if (f.lookaheadFrames != 0)
			rs.lookaheadFrames = ClampLookaheadFrames(f.lookaheadFrames);
		const Config config = BuildTdV2Config(rs, f.originalPathway);   // Original -> Mode::Off
		const TdDependencyActivation dep = ResolveTdDependencies(rs, f.originalPathway, true);
		const VpSkeleton::Admission::LatencyMode effLatencyMode =
			(f.latencyMode != VpSkeleton::Admission::LatencyMode::Standard)
			? f.latencyMode
			: (f.settings != nullptr ? f.settings->latencyMode : f.latencyMode);
		const bool effTdGamesMode = f.tdGamesMode || rs.gamesMode;
		const bool effBackwardOnly = f.backwardOnly ||
			(effLatencyMode == VpSkeleton::Admission::LatencyMode::Games);
		if (f.settings == nullptr || config.mode == Mode::Off || !dep.enableAnalysisLane ||
			!ShouldProduceTdProducts(true, effLatencyMode, effTdGamesMode))
		{
			Release(gpu_ ? gpu_->ownerGpu : nullptr);
			if (f.syncFallback)
			{
				f.syncFallback(FallbackCatalog::Released("product.temporal_detail"));
				f.syncFallback(FallbackCatalog::Released("scratch_arena"));
			}
			return;
		}

		const int targetLead = effBackwardOnly ? 0 : ClampLookaheadFrames(rs.lookaheadFrames);
		if (!horizonInitialized_ || targetLead != lastConfiguredTargetLeadE_)
		{
			horizonLadder_.Reset(targetLead);
			horizonInitialized_ = true;
			lastConfiguredTargetLeadE_ = targetLead;
		}

		Vpv::Skeleton::IExternalDemand* demand = f.demand != nullptr ? f.demand : Vpv::Skeleton::Demand();
		const bool faceWanted = demand != nullptr && f.host != nullptr && demand->FaceMaskWantedOf(f.host);
		if (!active_.exchange(true))
			TdProducts::AddRequestingHost();
		mode_ = rs.mode;
		picturePassConnected_ = f.picturePassConnected;
		lastRuntimeSettings_ = rs;
		lastConfig_ = config;
		standIns_.Reset();

		HorizonInput hin;
		hin.latencyMode = effLatencyMode;
		hin.tdEnabled = true;
		hin.tdGamesMode = effTdGamesMode || (effLatencyMode == VpSkeleton::Admission::LatencyMode::Games && f.backwardOnly);
		hin.targetLeadE = targetLead;
		hin.spareBudgetShort = f.spareBudgetShort || liveSpareShortfall_;
		hin.farthestDerivativeMissing = f.farthestDerivativeMissing || liveFarthestMissing_;
		hin.renderHeadroomAllowsAssist = f.renderHeadroomAllowsAssist;
		hin.renderBudgetExceeded = f.renderBudgetExceeded;
		hin.sceneCut = f.sceneCut;
		liveSpareShortfall_ = false;
		liveFarthestMissing_ = false;

		horizonDecision_ = horizonLadder_.Step(hin, &standIns_);
		if (horizonDecision_.passthroughZero &&
			(effLatencyMode == VpSkeleton::Admission::LatencyMode::Competitive ||
			 (effLatencyMode == VpSkeleton::Admission::LatencyMode::Games && !hin.tdGamesMode)))
		{
			if (f.syncFallback && !horizonDecision_.fallback.id.empty())
				f.syncFallback(horizonDecision_.fallback);
			Release(gpu_ ? gpu_->ownerGpu : nullptr);
			return;
		}
		if (f.syncFallback)
		{
			if (horizonDecision_.fallback.engaged && !horizonDecision_.fallback.id.empty())
				f.syncFallback(horizonDecision_.fallback);
			else
				f.syncFallback(FallbackCatalog::Released("product.temporal_detail"));
		}

		// Drive AheadDeclared() directly from UnifiedHorizonLadder::ActiveLeadE().
		const uint16_t requestedAhead = effBackwardOnly
			? 0u
			: static_cast<uint16_t>((std::max)(0, horizonLadder_.ActiveLeadE()));
		EnsureDemand(f, demand, faceWanted, requestedAhead);

		char sumBuf[128] = {};
		if (gpu_ && gpu_->ownerGpu != nullptr)
		{
			std::snprintf(sumBuf, sizeof(sumBuf), "%s, refs=%zu, carry=%s, bandRing=%llu/%llu",
				HorizonShortTag(horizonDecision_.level),
				gpu_->lastActiveRefs,
				gpu_->lastLateCarryApplied ? "late-carry" : (gpu_->lumaEngine.HasCarry() ? "warm" : "cold"),
				static_cast<unsigned long long>(gpu_->lastBandRingHits),
				static_cast<unsigned long long>(gpu_->lastBandRingMisses));
		}
		else
		{
			std::snprintf(sumBuf, sizeof(sumBuf), "%s, E=%d",
				HorizonShortTag(horizonDecision_.level), horizonDecision_.activeLeadE);
		}
		livePictureSummary_ = sumBuf;

		ReadProducts(f, demand, faceWanted, rs);
		RebuildStatusString();
	}

	void TdHostConnection::ArmRenderContext(
		pl_gpu gpu,
		pl_dispatch dispatch,
		const pl_frame& renderImage,
		VpMotion::IVectorEngine* vectorEngine,
		double sourceRateHz,
		bool discontinuity,
		const std::function<void(const FallbackCatalog::Decision&)>& syncFallback)
	{
		if (!active_.load(std::memory_order_relaxed) || mode_ == Mode::Off || gpu == nullptr || dispatch == nullptr)
			return;
		if (renderImage.num_planes <= 0 || renderImage.planes[0].texture == nullptr)
			return;

		if (!gpu_)
			gpu_.reset(new LiveGpuRuntime());
		gpu_->EnsureDeviceMatch(gpu, this);
		gpu_->vectorEngine = vectorEngine;
		if (vectorEngine != nullptr)
		{
			const uint64_t era = vectorEngine->FieldEra();
			if (gpu_->hasMotionEra && era != gpu_->lastMotionEra)
				gpu_->ForgetHistory(gpu);
			gpu_->lastMotionEra = era;
			gpu_->hasMotionEra = true;
		}
		if (discontinuity)
			gpu_->ForgetHistory(gpu);

		const pl_tex lumaTex = renderImage.planes[0].texture;
		const int w = lumaTex->params.w;
		const int h = lumaTex->params.h;
		if (w <= 0 || h <= 0)
			return;
		const int sourceBits = renderImage.repr.bits.color_depth > 0
			? renderImage.repr.bits.color_depth
			: (renderImage.repr.bits.sample_depth > 0 ? renderImage.repr.bits.sample_depth : 10);

		Config cfg = lastConfig_;
		cfg.sourceBits = (PeakCodeForBits(sourceBits) > 0.0) ? sourceBits : 10;
		gpu_->lumaEngine.SetConfig(cfg);
		gpu_->chromaEngine.SetConfig(cfg);

		const bool ycbcr = pl_color_system_is_ycbcr_like(renderImage.repr.sys);
		const int cw = (ycbcr && renderImage.num_planes >= 2 && renderImage.planes[1].texture != nullptr)
			? renderImage.planes[1].texture->params.w : 0;
		const int ch = (ycbcr && renderImage.num_planes >= 2 && renderImage.planes[1].texture != nullptr)
			? renderImage.planes[1].texture->params.h : 0;
		const ChromaSubsampling codedSub = (cw > 0 && cw < w)
			? ((ch > 0 && ch < h) ? ChromaSubsampling::Yuv420 : ChromaSubsampling::Yuv422)
			: ChromaSubsampling::Yuv444;
		const DeliveredChromaFormat delivFmt = (codedSub == ChromaSubsampling::Yuv420)
			? DeliveredChromaFormat::Yuv420
			: ((codedSub == ChromaSubsampling::Yuv422) ? DeliveredChromaFormat::Yuv422 : DeliveredChromaFormat::Yuv444);

		// Declare stepped kUserTemporalDetail VRAM budget & honor VramGovernor grants.
		const uint64_t lcBytes = Gpu::TdV2GpuLateCarryController::EstimatedPersistentVramBytes(w, h, cfg.cellPx) +
			LiveGpuRuntime::EstimatedBridgePersistentBytes(w, h, cw, ch);
		const VpSkeleton::VramUser vUser = Gpu::TdV2GpuEngine::MakeVramUserForConfig(
			w, h, delivFmt, codedSub, cfg, false, false, lcBytes);
		VpSkeleton::VramUsers::Instance().MarkActive(this, VpSkeleton::kUserTemporalDetail, true);
		VpSkeleton::VramUsers::Instance().Declare(this, vUser, gpu_->TotalAllocatedPersistentBytes());
		gpu_->vramDeclared = true;

		if (VpSkeleton::VramUsers::Instance().IsShed(VpSkeleton::kUserTemporalDetail))
		{
			gpu_->ForgetHistory(gpu);
			gpu_->UnbindSpare();
			if (syncFallback)
				syncFallback(FallbackCatalog::Engaged("product.temporal_detail",
					"Temporal detail shed by VRAM governor (insufficient video memory)"));
			return;
		}

		if (!gpu_->EnsureArenaReserved(gpu, w, h, cw, ch, delivFmt, codedSub, cfg))
		{
			standIns_.Engage(StandInKind::GpuScratchShortage, "ScratchArena reservation refused");
			if (syncFallback)
				syncFallback(FallbackCatalog::Engaged("scratch_arena", "Temporal detail ScratchArena reservation failed"));
			RebuildStatusString();
			return;
		}

		// Check if incomplete TdV2SliceWork from previous post-present slot indicates spare budget shortfall.
		if (gpu_->sliceWork.HasWork())
			liveSpareShortfall_ = true;

		// Register / arm post-present P3 SpareHost job when UnifiedHorizonLadder::ActiveLeadE() > 0 in shadow | on.
		Vpv::Skeleton::IExternalDemand* demand = demandInjected_ ? declaredDemand_ : Vpv::Skeleton::Demand();
		const int activeLead = horizonLadder_.ActiveLeadE();
		const bool rebaseScaled = (input_.width > 0 && input_.height > 0) &&
			(std::abs(w - input_.width) > 4 && false); // w,h here is stage-0 renderImage; P3 precomputes stage-0 P13 frames
		(void)rebaseScaled;

		if (demand != nullptr && declaredHost_ != nullptr && activeLead > 0)
		{
			VpSkeleton::SpareHost* spare = demand->SpareHostOf(declaredHost_);
			if (spare != nullptr)
			{
				if (gpu_->registeredSpare != spare)
				{
					if (gpu_->registeredSpare != nullptr)
						gpu_->registeredSpare->Slot().Unregister(&gpu_->sliceWork);
					spare->Slot().Register(&gpu_->sliceWork);
					gpu_->registeredSpare = spare;
				}
				gpu_->spareDemand = demand;
				gpu_->spareHostKey = declaredHost_;

				double periodMs = 0.0, renderMs = 0.0, budgetMs = 0.0;
				bool measured = false;
				(void)demand->SlotBudgetSnapshotOf(declaredHost_, periodMs, renderMs, budgetMs, measured);
				const double predMs = gpu_->sliceWork.Cost().PredictMs();
				const double effHz = (std::isfinite(sourceRateHz) && sourceRateHz > 0.0)
					? sourceRateHz
					: CaptureRateBounds::kMaximumHz;
				const double fallbackSliceMs = (measured && budgetMs > 0.0)
					? (0.5 * budgetMs)
					: (0.5 * (1000.0 / effHz));
				const double sliceMs = (predMs > 0.0) ? predMs : fallbackSliceMs;
				demand->SetTdDeclaredSliceMs(declaredHost_, sliceMs, 1u);

				const uint64_t baseSeq = input_.seq;
				const ActiveRect fullAr = ActiveRectFromFrame(renderImage, w, h);
				const void* hostKey = declaredHost_;
				LiveGpuRuntime* rt = gpu_.get();

				// Protect {baseSeq, baseSeq - 1, baseSeq - 2} so P3 precompute never evicts in-use render slots.
				const uint64_t prot[3] = {
					baseSeq,
					baseSeq >= 1u ? (baseSeq - 1u) : Gpu::kInvalidBandRingSeq,
					baseSeq >= 2u ? (baseSeq - 2u) : Gpu::kInvalidBandRingSeq
				};
				rt->lumaEngine.SetProtectedBandRingSeqs(prot, 3u);

				const uint32_t futureCount = static_cast<uint32_t>((std::min)(activeLead, Gpu::TdV2GpuEngine::kBandRingSlots));
				rt->sliceWork.BeginFrameWork(futureCount,
					[rt, gpu, dispatch, demand, hostKey, baseSeq, w, h, fullAr, cfg](uint32_t startRow, uint32_t rowCount) -> double
					{
						const auto t0 = std::chrono::steady_clock::now();
						rt->arena.BeginFrame();
						rt->bridgeSsboPool.BeginFrame();
						for (uint32_t idx = 0; idx < rowCount; ++idx)
						{
							const uint64_t fSeq = baseSeq + 1u + static_cast<uint64_t>(startRow + idx);
							const Vpv::Skeleton::FrameMemo fm = demand->MemoFor(hostKey, fSeq);
							if (!fm.Valid())
								break;
							VpSkeleton::VariantKey vk;
							vk.plane = 1; // plane 1 = first plane (luma of YUV source)
							const VpSkeleton::AcquireResult p13 = fm.memo->Acquire(
								VpSkeleton::kP13SourceRing, fSeq, VpSkeleton::AcquireForm::Gpu, vk);
							pl_tex p13Tex = (p13.Ok() && p13.gpu.Valid())
								? static_cast<pl_tex>(p13.gpu.resource != nullptr ? p13.gpu.resource : p13.gpu.view)
								: nullptr;
							if (p13Tex == nullptr || p13Tex->params.w != w || p13Tex->params.h != h)
								break;
							const Vpv::Capture::SourcePlaneSet* facts = Vpv::Capture::SourcePlanes::FactsOf(p13);
							const int fBits = (facts != nullptr && facts->sourceBits > 0) ? facts->sourceBits : cfg.sourceBits;
							const pl_bit_encoding bitsEnc = (facts != nullptr) ? facts->repr.bits : pl_bit_encoding{};
							const double cu = VpvGpu::CodeUnit(p13Tex, bitsEnc, fBits);
							if (!(cu > 0.0))
								break;

							bool hasClean = false;
							int unpackDisp = 0;
							pl_tex codeTex = rt->EnsureCodeRingLuma(
								gpu, dispatch, fSeq, p13Tex, fBits, cu, nullptr, nullptr, hasClean, unpackDisp);
							if (codeTex == nullptr)
								break;
							if (!rt->lumaEngine.HasWarmBandRingFrame(fSeq, codeTex, fBits, fullAr))
							{
								if (rt->lumaEngine.PrecomputeBandRingFrame(
									gpu, dispatch, fSeq, codeTex, fullAr, fBits, &rt->arena))
								{
									++rt->sparePrecomputeRuns;
								}
							}
						}
						const auto t1 = std::chrono::steady_clock::now();
						return std::chrono::duration<double, std::milli>(t1 - t0).count();
					});
			}
		}
		else
		{
			gpu_->UnbindSpare();
		}

		// In Mode::Shadow, run live non-mutating GPU shadow evaluation (telemetry & bandRing exercise, zero output pixel change!).
		if (mode_ == Mode::Shadow)
		{
			const double cu = VpvGpu::CodeUnit(lumaTex, renderImage.repr.bits, cfg.sourceBits);
			if (cu > 0.0)
			{
				gpu_->arena.BeginFrame();
				gpu_->bridgeSsboPool.BeginFrame();
				bool hasClean = false;
				int bridgeDisp = 0;
				pl_tex curCodeTex = gpu_->EnsureCodeRingLuma(
					gpu, dispatch, input_.seq, lumaTex, cfg.sourceBits, cu, nullptr, nullptr, hasClean, bridgeDisp);
				if (curCodeTex != nullptr)
				{
					Gpu::GpuFrameInput gi{};
					gi.seq = input_.seq;
					gi.w = w;
					gi.h = h;
					gi.activeRect = ActiveRectFromFrame(renderImage, w, h);
					gi.receivedYTex = curCodeTex;
					gi.cleanYTex = nullptr;
					gi.hasCleanSplit = false;
					gi.frameRole = input_.role.role;
					gi.isConfirmedPeak = input_.role.isConfirmedPeak;
					gi.explicitFocusChangeCells = input_.FocusChangeCells();
					gi.p11FocusConfidence = input_.InFocusConfCells();
					const int foCw = (w + cfg.cellPx - 1) / cfg.cellPx;
					const int foCh = (h + cfg.cellPx - 1) / cfg.cellPx;
					gi.faceMask = input_.FaceMaskCells();
					gi.fastObjectMaskTex = gpu_->ResolveSharedFastObjectMaskTex(gpu, lastFoMaskD3dTex_, foCw, foCh);
					gi.fastObjectMask = (gi.fastObjectMaskTex != nullptr) ? nullptr : input_.FastObjectMaskCells();
					gi.isResync = discontinuity;
					Gpu::GpuFrameOutput go{};
					(void)gpu_->lumaEngine.ProcessFrameGpu(gpu, dispatch, gi, go, &gpu_->arena, &standIns_);
					gpu_->lastDispatches = static_cast<uint64_t>(bridgeDisp + go.dispatchCount);
					gpu_->lastBandRingHits = go.bandRingHits;
					gpu_->lastBandRingMisses = go.bandRingMisses;
					gpu_->lastActiveRefs = go.activeRefCount;
					gpu_->lastLateCarryApplied = false;
					char sumBuf[128] = {};
					std::snprintf(sumBuf, sizeof(sumBuf), "%s, refs=%zu, bandRing=%llu/%llu",
						HorizonShortTag(horizonDecision_.level),
						go.activeRefCount,
						static_cast<unsigned long long>(go.bandRingHits),
						static_cast<unsigned long long>(go.bandRingMisses));
					livePictureSummary_ = sumBuf;
					RebuildStatusString();
				}
				if (syncFallback)
					syncFallback(gpu_->arena.FrameDecision());
			}
		}
	}

	bool TdHostConnection::ApplyEntrancePicturePass(
		pl_gpu gpu,
		pl_dispatch dispatch,
		const pl_frame& source,
		pl_frame& result,
		uint64_t seq,
		double factorX,
		double factorY,
		int outSlot,
		bool cadenceRepeat,
		bool perPictureOnly,
		const std::function<void(const FallbackCatalog::Decision&)>& syncFallback)
	{
		result = source;
		// Strict Original / Off / Shadow / Passthrough isolation: ZERO pixel modification!
		if (!active_.load(std::memory_order_relaxed) || mode_ != Mode::On ||
			horizonDecision_.passthroughZero || gpu == nullptr || dispatch == nullptr)
		{
			return false;
		}
		if (source.num_planes <= 0 || source.planes[0].texture == nullptr || !source.planes[0].texture->params.sampleable)
			return false;
		const bool ycbcr = pl_color_system_is_ycbcr_like(source.repr.sys);
		if (!ycbcr || source.num_planes > 3)
			return false;

		if (!gpu_)
			gpu_.reset(new LiveGpuRuntime());
		gpu_->EnsureDeviceMatch(gpu, this);
		if (VpSkeleton::VramUsers::Instance().IsShed(VpSkeleton::kUserTemporalDetail))
			return false;

		const pl_tex srcY = source.planes[0].texture;
		const int w = srcY->params.w;
		const int h = srcY->params.h;
		if (w <= 0 || h <= 0)
			return false;

		const int sourceBits = source.repr.bits.color_depth > 0
			? source.repr.bits.color_depth
			: (source.repr.bits.sample_depth > 0 ? source.repr.bits.sample_depth : 10);
		Config cfg = lastConfig_;
		cfg.sourceBits = (PeakCodeForBits(sourceBits) > 0.0) ? sourceBits : 10;
		gpu_->lumaEngine.SetConfig(cfg);
		gpu_->chromaEngine.SetConfig(cfg);

		const double cuY = VpvGpu::CodeUnit(srcY, source.repr.bits, cfg.sourceBits);
		if (!(cuY > 0.0))
			return false;

		const bool hasChromaPlanes = (source.num_planes == 2 && source.planes[1].texture != nullptr &&
			source.planes[1].texture->params.format != nullptr && source.planes[1].texture->params.format->num_components >= 2) ||
			(source.num_planes == 3 && source.planes[1].texture != nullptr && source.planes[2].texture != nullptr);
		const bool semiPlanarUv = (source.num_planes == 2 && hasChromaPlanes);
		const int cw = hasChromaPlanes ? source.planes[1].texture->params.w : 0;
		const int ch = hasChromaPlanes ? source.planes[1].texture->params.h : 0;
		const double cuC = hasChromaPlanes ? VpvGpu::CodeUnit(source.planes[1].texture, source.repr.bits, cfg.sourceBits) : 0.0;
		const bool swapUv = semiPlanarUv && (source.planes[1].component_mapping[0] == 2);

		const ChromaSubsampling codedSub = (cw > 0 && cw < w)
			? ((ch > 0 && ch < h) ? ChromaSubsampling::Yuv420 : ChromaSubsampling::Yuv422)
			: ChromaSubsampling::Yuv444;
		const DeliveredChromaFormat delivFmt = (codedSub == ChromaSubsampling::Yuv420)
			? DeliveredChromaFormat::Yuv420
			: ((codedSub == ChromaSubsampling::Yuv422) ? DeliveredChromaFormat::Yuv422 : DeliveredChromaFormat::Yuv444);

		VpSkeleton::UserGrant vGrant{};
		const bool haveGrant = VpSkeleton::VramUsers::Instance().FindGrant(VpSkeleton::kUserTemporalDetail, vGrant);
		const uint64_t lumaEst = Gpu::TdV2GpuEngine::EstimatedPersistentVramBytes(
			w, h, cfg.cellPx, Gpu::Detail::BandStoragePreset(cfg), false, false, false,
			cfg.enableTwoFrameSameRoleStatsPool, cfg.enableAnchoredCarry, cfg.chromaReuseLumaWeights,
			cfg.enableRegionTailoring || cfg.enableRegionDeband, cfg.enableBandRingCache, ShouldUseNorm16Bands(cfg),
			false, cfg.enableAsymmetricBlindC, cfg.enableFocusMapBokehGate);
		const uint64_t chromaEst = hasChromaPlanes ? Gpu::TdV2GpuEngine::EstimatedChromaVramBytesFor(w, h, delivFmt, codedSub) : 0u;
		const bool allowChromaByVram = hasChromaPlanes && (cuC > 0.0) &&
			(!haveGrant || !vGrant.reduced || vGrant.bytes >= lumaEst + chromaEst);
		const bool allowLateCarryByVram = !haveGrant || !vGrant.reduced ||
			vGrant.bytes >= lumaEst + chromaEst + Gpu::TdV2GpuLateCarryController::EstimatedPersistentVramBytes(w, h, cfg.cellPx);
		if (!allowLateCarryByVram)
			gpu_->lateCarry.Reset(gpu);

		if (!gpu_->EnsureArenaReserved(gpu, w, h, allowChromaByVram ? cw : 0, allowChromaByVram ? ch : 0, delivFmt, codedSub, cfg))
		{
			standIns_.Engage(StandInKind::GpuScratchShortage, "ScratchArena reservation failed in Entrance");
			if (syncFallback)
				syncFallback(FallbackCatalog::Engaged("scratch_arena", "Temporal detail ScratchArena reservation failed"));
			RebuildStatusString();
			return false;
		}

		// Allocate persistent stage output textures matching source plane formats (StorableLike, preserving num_planes 1:1!).
		const int slotIdx = (std::max)(0, (std::min)(2, outSlot));
		pl_fmt outFmtY = VpvGpu::StorableLike(gpu, srcY->params.format);
		if (!outFmtY || !Gpu::Detail::EnsureTex(gpu, gpu_->outPlanes[slotIdx][0], w, h, outFmtY, true, true, false, false, false, true))
			return false;
		if (allowChromaByVram)
		{
			for (int p = 1; p < source.num_planes; ++p)
			{
				const pl_tex sp = source.planes[p].texture;
				pl_fmt outFmtC = sp ? VpvGpu::StorableLike(gpu, sp->params.format) : nullptr;
				if (!outFmtC || !Gpu::Detail::EnsureTex(
					gpu, gpu_->outPlanes[slotIdx][p], sp->params.w, sp->params.h, outFmtC, true, true, false, false, false, true))
				{
					return false;
				}
			}
		}

		gpu_->arena.BeginFrame();
		gpu_->bridgeSsboPool.BeginFrame();
		int totalDispatches = 0;

		const ActiveRect activeAr = ActiveRectFromFrame(source, w, h);
		Vpv::Skeleton::IExternalDemand* demand = demandInjected_ ? declaredDemand_ : Vpv::Skeleton::Demand();
		Vpv::Skeleton::FrameMemo curMemo = (demand != nullptr && declaredHost_ != nullptr)
			? demand->MemoFor(declaredHost_, seq)
			: Vpv::Skeleton::FrameMemo();

		// Scene events from U7 SceneOf (cut, flash, fadeKeep).
		bool isCut = horizonDecision_.lateStreak > kMaxLateCarryFrames;
		bool isFlash = false;
		double fadeKeep = 1.0;
		if (demand != nullptr && declaredHost_ != nullptr)
		{
			const Vpv::Skeleton::SceneAnswer sa = demand->SceneOf(declaredHost_, seq);
			if (sa.known)
			{
				isCut = isCut || sa.cut;
				isFlash = sa.flash;
				if (sa.fade && sa.fadeKeep >= 0.0f && sa.fadeKeep <= 1.0f)
					fadeKeep = static_cast<double>(sa.fadeKeep);
			}
		}

		// Acquire optional shared P10 grain split for current frame (luma).
		const bool rebased = (factorX > 0.0 && std::fabs(factorX - 1.0) > 1e-4) ||
			(factorY > 0.0 && std::fabs(factorY - 1.0) > 1e-4);
		const uint8_t planeStage = (rebased && declaredHost_ != nullptr &&
			VpRebase::OwnerFills::HasPublishedRebasedPlane(seq, 0, srcY, w, h, declaredHost_))
			? VpRebase::OwnerFills::RebasedStage()
			: uint8_t(0);
		const double splitScale = static_cast<double>(GrainSplit::Gpu::BlockFor(static_cast<double>(h) / 1080.0)) / 16.0;
		const int expectedB = GrainSplit::Gpu::BlockFor(splitScale);
		GrainSplit::Gpu::ActiveRect gsRect;
		if (!activeAr.Empty() && (activeAr.x0 > 0 || activeAr.y0 > 0 || activeAr.x1 < w || activeAr.y1 < h))
		{
			gsRect.x0 = activeAr.x0;
			gsRect.y0 = activeAr.y0;
			gsRect.x1 = activeAr.x1;
			gsRect.y1 = activeAr.y1;
		}
		VpSkeleton::AcquireResult p10Res;
		const GrainSplit::Gpu::Frame* p10Frame = nullptr;
		if (curMemo.Valid() && seq != 0u)
		{
			const VpSkeleton::VariantKey gKey = GrainSplit::Gpu::VariantFor(
				w, h, splitScale, cfg.sourceBits, gsRect, planeStage);
			p10Res = curMemo.memo->Acquire(VpSkeleton::kP10GrainSplit, seq, VpSkeleton::AcquireForm::Gpu, gKey);
			if (p10Res.Ok() && p10Res.gpu.resource != nullptr)
			{
				const GrainSplit::Gpu::Frame* cand = GrainSplit::Gpu::FrameOf(p10Res);
				const bool floatCompact = (cand != nullptr && cand->storage == GrainSplit::Storage::Compact &&
					srcY->params.format != nullptr && srcY->params.format->type == PL_FMT_FLOAT);
				if (!floatCompact && GrainSplit::Gpu::Fits(cand, w, h, expectedB, splitScale, cuY, 0, seq, gsRect))
					p10Frame = cand;
			}
		}

		// Ensure persistent stage I/O textures (never aliased against ScratchArena scopes 0x0401 / 0x0403).
		const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
		const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
		const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		if (!fmtR32 || !fmtRG32 || !fmtRGBA32 ||
			!Gpu::Detail::EnsureTex(gpu, gpu_->outYCodeTex, w, h, fmtR32, true, true, false, false) ||
			!Gpu::Detail::EnsureTex(gpu, gpu_->tdDeltaTex, w, h, fmtRG32, true, true, false, false))
		{
			return false;
		}
		if (p10Frame != nullptr &&
			!Gpu::Detail::EnsureTex(gpu, gpu_->recYScratchTex, w, h, fmtR32, true, true, false, false))
		{
			return false;
		}

		bool hasCleanY = false;
		pl_tex curCleanOrCodeTex = gpu_->EnsureCodeRingLuma(
			gpu, dispatch, seq, srcY, cfg.sourceBits, cuY,
			p10Frame, (p10Frame != nullptr) ? gpu_->recYScratchTex : nullptr, hasCleanY, totalDispatches);
		if (curCleanOrCodeTex == nullptr)
			return false;
		pl_tex recYCodeTex = (p10Frame != nullptr) ? gpu_->recYScratchTex : curCleanOrCodeTex;
		pl_tex outYCodeTex = gpu_->outYCodeTex;
		pl_tex tdDeltaTex = gpu_->tdDeltaTex;

		// Pack 16-px cell motion atlas (slots 0=prevPeak, 1=nextPeak, 2=carry) from IVectorEngine::FieldOf.
		const int cellsW = (w + cfg.cellPx - 1) / cfg.cellPx;
		const int cellsH = (h + cfg.cellPx - 1) / cfg.cellPx;
		if (!Gpu::Detail::EnsureTex(gpu, gpu_->motionVecAtlasTex, 3 * cellsW, cellsH, fmtRGBA32, true, true, false, false) ||
			!Gpu::Detail::EnsureTex(gpu, gpu_->motionMetaAtlasTex, 3 * cellsW, cellsH, fmtRGBA32, true, true, false, false) ||
			!Gpu::Detail::EnsureTex(gpu, gpu_->dummyFieldTex, 1, 1, fmtRGBA32, true, true, false, false))
		{
			return false;
		}

		VpMotion::VerifiedField vfPrev{}, vfNext{};
		bool hasPrevMotion = false;
		bool hasNextMotion = false;
		pl_tex prevFieldTex = gpu_->dummyFieldTex;
		pl_tex nextFieldTex = gpu_->dummyFieldTex;
		float prevSign = 1.0f;
		float nextSign = 1.0f;
		if (gpu_->vectorEngine != nullptr && seq >= 1u)
		{
			if (gpu_->vectorEngine->FieldOf(seq, vfPrev) && vfPrev.pairFrom + 1u == seq && vfPrev.pairTo == seq)
			{
				if (vfPrev.bwd != nullptr)
				{
					prevFieldTex = vfPrev.bwd; // B -> A = t -> t-1 directly!
					prevSign = vfPrev.scaleToSourcePx;
					hasPrevMotion = true;
				}
				else if (vfPrev.fwd != nullptr)
				{
					prevFieldTex = vfPrev.fwd; // A -> B = t-1 -> t, negate for t -> t-1
					prevSign = -vfPrev.scaleToSourcePx;
					hasPrevMotion = true;
				}
			}
			if (!horizonDecision_.backwardOnly && horizonDecision_.activeLeadE > 0 && !perPictureOnly)
			{
				if (gpu_->vectorEngine->FieldOf(seq + 1u, vfNext) &&
					vfNext.pairFrom == seq && vfNext.pairTo == seq + 1u && vfNext.fwd != nullptr)
				{
					nextFieldTex = vfNext.fwd; // A -> B = t -> t+1 on t's grid!
					nextSign = vfNext.scaleToSourcePx;
					hasNextMotion = true;
				}
			}
		}

		const float vecScaleX = static_cast<float>(factorX > 0.0 ? factorX : 1.0);
		const float vecScaleY = static_cast<float>(factorY > 0.0 ? factorY : 1.0);
		float uHasPrev = hasPrevMotion ? 1.0f : 0.0f;
		float uHasNext = hasNextMotion ? 1.0f : 0.0f;
		float uPrevCls = static_cast<float>(RegionMotionClass::Object);
		float uNextCls = static_cast<float>(RegionMotionClass::Object);
		{
			const std::string mvHdr = VpvGpu::DefineInt("TD_BR_MCW", cellsW) + VpvGpu::DefineInt("TD_BR_MCH", cellsH);
			pl_shader_desc mDescs[4] = {
				VpvGpu::Sampled("prev_field_tex", prevFieldTex),
				VpvGpu::Sampled("next_field_tex", nextFieldTex),
				VpvGpu::Storage("out_mv", gpu_->motionVecAtlasTex),
				VpvGpu::Storage("out_mm", gpu_->motionMetaAtlasTex)
			};
			pl_shader_var mVars[8] = {
				VpvGpu::Var("u_has_prev", &uHasPrev),
				VpvGpu::Var("u_has_next", &uHasNext),
				VpvGpu::Var("u_prev_sign", &prevSign),
				VpvGpu::Var("u_next_sign", &nextSign),
				VpvGpu::Var("u_vec_scale_x", &vecScaleX),
				VpvGpu::Var("u_vec_scale_y", &vecScaleY),
				VpvGpu::Var("u_prev_cls", &uPrevCls),
				VpvGpu::Var("u_next_cls", &uNextCls)
			};
			if (!VpvGpu::PassWithParamSsboOverflow(
				gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_pack_motion_atlas", mvHdr, kShaderPackMotionAtlasBody,
				mDescs, 4, mVars, 8, Gpu::Detail::GroupsFor(cellsW, 16), Gpu::Detail::GroupsFor(cellsH, 16), 0, 16, 16))
			{
				return false;
			}
			++totalDispatches;
		}

		// ---- Branch A: HorizonLevel::LateCarryH4 (up to kMaxLateCarryFrames = 2 decayed late-carry warp) ----
		if (horizonDecision_.level == HorizonLevel::LateCarryH4 && horizonDecision_.allowLateCarry)
		{
			if (isCut || !gpu_->lateCarry.HasStoredDelta() || !hasPrevMotion)
			{
				if (isCut)
					gpu_->lateCarry.OnCutOrReset(gpu, &standIns_);
				return false;
			}
			const Gpu::Detail::ResolvedA2StepPrior a2 = Gpu::Detail::ResolveA2StepPrior(
				input_.hasStepPrior, input_.estimatedStepDelta, kDeadZonePhiInter, 0.0, &standIns_, cfg.sourceBits);
			Gpu::GpuLateCarryInput lci{};
			lci.seq = seq;
			lci.curCleanTex = curCleanOrCodeTex;
			lci.active = activeAr;
			lci.motionVecTex = gpu_->motionVecAtlasTex;
			lci.motionMetaTex = gpu_->motionMetaAtlasTex;
			const int lcCw = (w + cfg.cellPx - 1) / cfg.cellPx;
			const int lcCh = (h + cfg.cellPx - 1) / cfg.cellPx;
			lci.fastObjectMaskTex = gpu_->ResolveSharedFastObjectMaskTex(gpu, lastFoMaskD3dTex_, lcCw, lcCh);
			lci.fastObjectMask = (lci.fastObjectMaskTex != nullptr) ? nullptr : input_.FastObjectMaskCells();
			lci.stepTotalVar = a2.stats.valid ? a2.stats.totalVar : 0.0;
			lci.pixelBoundKappa = cfg.pixelBoundKappa;
			lci.cellPx = cfg.cellPx;

			const Gpu::GpuLateCarryDecision lco =
				gpu_->lateCarry.OnLateFrameGpu(gpu, dispatch, lci, outYCodeTex, &standIns_);
			if (syncFallback && lco.fallback.engaged)
				syncFallback(lco.fallback);
			if (!lco.carried)
			{
				RebuildStatusString();
				return false;
			}
			++totalDispatches;

			const std::string lcHdr = VpvGpu::DefineInt("TD_BR_W", w) + VpvGpu::DefineInt("TD_BR_H", h);
			pl_shader_desc lcDescs[3] = {
				VpvGpu::Sampled("in_rec_y", recYCodeTex),
				VpvGpu::Sampled("in_lc_delta", outYCodeTex),
				VpvGpu::Storage("out_plane_y", gpu_->outPlanes[slotIdx][0])
			};
			float uCuF = static_cast<float>(cuY);
			float uFadeF = static_cast<float>(fadeKeep);
			pl_shader_var lcVars[2] = {
				VpvGpu::Var("u_code_unit", &uCuF),
				VpvGpu::Var("u_fade_keep", &uFadeF)
			};
			if (!VpvGpu::PassWithParamSsboOverflow(
				gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_apply_late_carry", lcHdr, kShaderApplyLateCarryBody,
				lcDescs, 3, lcVars, 2, Gpu::Detail::GroupsFor(w, 16), Gpu::Detail::GroupsFor(h, 16), 0, 16, 16))
			{
				return false;
			}
			++totalDispatches;
			result.planes[0].texture = gpu_->outPlanes[slotIdx][0];
			gpu_->lastDispatches = static_cast<uint64_t>(totalDispatches);
			gpu_->lastLateCarryApplied = true;
			char sumBuf[128] = {};
			std::snprintf(sumBuf, sizeof(sumBuf), "H4-late-carry %d/%d, dispatches=%d",
				lco.lateStreak, kMaxLateCarryFrames, totalDispatches);
			livePictureSummary_ = sumBuf;
			RebuildStatusString();
			return true;
		}

		// ---- Branch B: Full / Trimmed / RenderAssist / BackwardOnly TD v2 Luma + Lean Chroma GPU Pass ----
		pl_tex curCleanTex = nullptr;
		bool curHasClean = false;
		for (const LiveGpuRuntime::CodeRingSlot& s : gpu_->codeRing)
		{
			if (s.valid && s.seq == seq && s.w == w && s.h == h && s.sourceBits == cfg.sourceBits)
			{
				curCleanTex = s.codeTex;
				curHasClean = s.hasClean;
				break;
			}
		}
		if (curCleanTex == nullptr)
			return false;

		// Resolve backward reference (seq - 1) and forward reference (seq + 1 when !backwardOnly && activeLeadE > 0).
		pl_tex prevCleanTex = nullptr;
		uint64_t prevCleanSeq = Gpu::kInvalidBandRingSeq;
		if (seq >= 1u && !perPictureOnly)
		{
			for (const LiveGpuRuntime::CodeRingSlot& s : gpu_->codeRing)
			{
				if (s.valid && s.seq == seq - 1u && s.w == w && s.h == h && s.sourceBits == cfg.sourceBits)
				{
					prevCleanTex = s.codeTex;
					prevCleanSeq = s.seq;
					break;
				}
			}
			if (prevCleanTex == nullptr && !rebased && demand != nullptr && declaredHost_ != nullptr)
			{
				const Vpv::Skeleton::FrameMemo prevFm = demand->MemoFor(declaredHost_, seq - 1u);
				if (prevFm.Valid())
				{
					VpSkeleton::VariantKey vk;
					vk.plane = 1;
					const VpSkeleton::AcquireResult p13Prev = prevFm.memo->Acquire(
						VpSkeleton::kP13SourceRing, seq - 1u, VpSkeleton::AcquireForm::Gpu, vk);
					pl_tex pTex = (p13Prev.Ok() && p13Prev.gpu.Valid())
						? static_cast<pl_tex>(p13Prev.gpu.resource != nullptr ? p13Prev.gpu.resource : p13Prev.gpu.view)
						: nullptr;
					if (pTex != nullptr && pTex->params.w == w && pTex->params.h == h)
					{
						bool dummyClean = false;
						prevCleanTex = gpu_->EnsureCodeRingLuma(
							gpu, dispatch, seq - 1u, pTex, cfg.sourceBits, cuY, nullptr, nullptr, dummyClean, totalDispatches);
						if (prevCleanTex != nullptr)
							prevCleanSeq = seq - 1u;
					}
				}
			}
		}

		pl_tex nextCleanTex = nullptr;
		uint64_t nextCleanSeq = Gpu::kInvalidBandRingSeq;
		if (!horizonDecision_.backwardOnly && horizonDecision_.activeLeadE > 0 && !perPictureOnly)
		{
			const uint64_t fSeq = seq + 1u;
			for (const LiveGpuRuntime::CodeRingSlot& s : gpu_->codeRing)
			{
				if (s.valid && s.seq == fSeq && s.w == w && s.h == h && s.sourceBits == cfg.sourceBits)
				{
					nextCleanTex = s.codeTex;
					nextCleanSeq = fSeq;
					break;
				}
			}
			if (nextCleanTex == nullptr && !rebased && demand != nullptr && declaredHost_ != nullptr)
			{
				const Vpv::Skeleton::FrameMemo nextFm = demand->MemoFor(declaredHost_, fSeq);
				if (nextFm.Valid())
				{
					VpSkeleton::VariantKey vk;
					vk.plane = 1;
					const VpSkeleton::AcquireResult p13Next = nextFm.memo->Acquire(
						VpSkeleton::kP13SourceRing, fSeq, VpSkeleton::AcquireForm::Gpu, vk);
					pl_tex nTex = (p13Next.Ok() && p13Next.gpu.Valid())
						? static_cast<pl_tex>(p13Next.gpu.resource != nullptr ? p13Next.gpu.resource : p13Next.gpu.view)
						: nullptr;
					if (nTex != nullptr && nTex->params.w == w && nTex->params.h == h)
					{
						bool dummyClean = false;
						nextCleanTex = gpu_->EnsureCodeRingLuma(
							gpu, dispatch, fSeq, nTex, cfg.sourceBits, cuY, nullptr, nullptr, dummyClean, totalDispatches);
						if (nextCleanTex != nullptr)
							nextCleanSeq = fSeq;
					}
				}
			}
			if (nextCleanTex != nullptr && !gpu_->lumaEngine.HasWarmBandRingFrame(fSeq, nextCleanTex, cfg.sourceBits, activeAr))
			{
				liveFarthestMissing_ = true;
				if (!horizonDecision_.allowRenderAssist && horizonDecision_.level != HorizonLevel::FullH0)
				{
					nextCleanTex = nullptr;
					nextCleanSeq = Gpu::kInvalidBandRingSeq;
				}
			}
		}

		// Protect bound codeRing sequences during ExecuteGpuCore.
		const uint64_t renderProt[3] = { seq, prevCleanSeq, nextCleanSeq };
		gpu_->lumaEngine.SetProtectedBandRingSeqs(renderProt, 3u);

		Gpu::GpuFrameInput gi{};
		gi.seq = seq;
		gi.w = w;
		gi.h = h;
		gi.activeRect = activeAr;
		gi.receivedYTex = recYCodeTex;
		gi.cleanYTex = curHasClean ? curCleanTex : nullptr;
		gi.hasCleanSplit = curHasClean;
		gi.prevPeak.cleanTex = prevCleanTex;
		gi.prevPeak.cleanSeq = prevCleanSeq;
		gi.prevPeak.isExactCopyOfCurrent = (input_.codingGrid.valid && input_.codingGrid.exactCopyFracPrev1 >= 0.999);
		gi.nextPeak.cleanTex = nextCleanTex;
		gi.nextPeak.cleanSeq = nextCleanSeq;
		gi.motionVecTex = gpu_->motionVecAtlasTex;
		gi.motionMetaTex = gpu_->motionMetaAtlasTex;
		gi.motionMetaFbSlotMask = 0x7u;
		gi.explicitFocusChangeCells = input_.FocusChangeCells(); // Owner 12-05: explicitDefocusedCells stays nullptr!
		gi.p11FocusConfidence = input_.InFocusConfCells();
		const pl_tex sharedFoMaskTex = gpu_->ResolveSharedFastObjectMaskTex(
			gpu, lastFoMaskD3dTex_, (w + cfg.cellPx - 1) / cfg.cellPx, (h + cfg.cellPx - 1) / cfg.cellPx);
		gi.faceMask = input_.FaceMaskCells();
		gi.fastObjectMaskTex = sharedFoMaskTex;
		gi.fastObjectMask = (sharedFoMaskTex != nullptr) ? nullptr : input_.FastObjectMaskCells();
		gi.hasStepPrior = input_.hasStepPrior;
		gi.estimatedStepDelta = input_.estimatedStepDelta;
		gi.transformIdentified8x8 = (input_.codingGrid.valid &&
			input_.codingGrid.detectedPeriodX == 8 && input_.codingGrid.detectedPeriodY == 8);
		gi.isCutOrSpanInvalid = isCut;
		gi.isFlash = isFlash;
		gi.fadeKeep = fadeKeep;
		gi.isPulldownRepeat = cadenceRepeat || perPictureOnly;
		gi.frameRole = input_.role.role;
		gi.isConfirmedPeak = input_.role.isConfirmedPeak;

		Gpu::GpuFrameOutput go{};
		go.outputYTex = outYCodeTex;
		go.tdDeltaTex = tdDeltaTex;

		const bool lumaOk = gpu_->lumaEngine.ProcessFrameGpu(gpu, dispatch, gi, go, &gpu_->arena, &standIns_);
		if (syncFallback)
			syncFallback(gpu_->arena.FrameDecision());
		if (!lumaOk || !go.succeeded)
		{
			if (syncFallback)
				syncFallback(FallbackCatalog::Engaged("product.temporal_detail",
					"Temporal detail GPU luma pass failed (" + go.lastError + ")"));
			return false;
		}
		totalDispatches += go.dispatchCount;

		// Arm H4 LateCarry controller snapshot with the freshly solved luma tdDeltaTex + curCleanTex.
		if (allowLateCarryByVram && !perPictureOnly && !cadenceRepeat)
		{
			if (isCut)
				gpu_->lateCarry.OnCutOrReset(gpu, &standIns_);
			(void)gpu_->lateCarry.OnOnTimeFrameGpu(gpu, dispatch, seq, tdDeltaTex, curCleanTex, &standIns_);
		}

		// Repack repaired luma codes -> gpu_->outPlanes[slotIdx][0].
		{
			const std::string repHdr = VpvGpu::DefineInt("TD_BR_W", w) + VpvGpu::DefineInt("TD_BR_H", h);
			pl_shader_desc rDescs[2] = {
				VpvGpu::Sampled("in_y_codes", outYCodeTex),
				VpvGpu::Storage("out_plane_y", gpu_->outPlanes[slotIdx][0])
			};
			float uCuYF = static_cast<float>(cuY);
			pl_shader_var rVars[1] = { VpvGpu::Var("u_code_unit", &uCuYF) };
			if (!VpvGpu::PassWithParamSsboOverflow(
				gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_repack_luma_plane", repHdr, kShaderRepackLumaPlaneBody,
				rDescs, 2, rVars, 1, Gpu::Detail::GroupsFor(w, 16), Gpu::Detail::GroupsFor(h, 16), 0, 16, 16))
			{
				return false;
			}
			++totalDispatches;
		}
		result.planes[0].texture = gpu_->outPlanes[slotIdx][0];

		// ---- Lean GPU Chroma Picture Pass (TdV2ChromaGpuEngine reusing post-gate Luma weights/motionGate/focusMap) ----
		bool chromaApplied = false;
		if (allowChromaByVram)
		{
			pl_tex curUvCodeTex = nullptr;
			pl_tex codedDeltaTex = nullptr;
			pl_tex outDelivUvTex = nullptr;
		pl_tex wrappedFoMaskTex = nullptr;
		ID3D11Texture2D* wrappedFoMaskSrc = nullptr;
			if (Gpu::Detail::EnsureTex(gpu, gpu_->curUvCodeTex, cw, ch, fmtRG32, true, true, false, false) &&
				Gpu::Detail::EnsureTex(gpu, gpu_->codedDeltaTex, cw, ch, fmtRG32, true, true, false, false) &&
				Gpu::Detail::EnsureTex(gpu, gpu_->outDelivUvTex, cw, ch, fmtRGBA32, true, true, false, false))
			{
				curUvCodeTex = gpu_->curUvCodeTex;
				codedDeltaTex = gpu_->codedDeltaTex;
				outDelivUvTex = gpu_->outDelivUvTex;
			}

			if (curUvCodeTex != nullptr && codedDeltaTex != nullptr && outDelivUvTex != nullptr)
			{
				std::string upChHdr = VpvGpu::DefineInt("TD_BR_CW", cw) + VpvGpu::DefineInt("TD_BR_CH", ch) +
					VpvGpu::DefineInt("TD_BR_SEMIPLANAR", semiPlanarUv ? 1 : 0);
				float uCuCF = static_cast<float>(cuC);
				float uSwapF = swapUv ? 1.0f : 0.0f;
				pl_shader_var upVars[2] = {
					VpvGpu::Var("u_code_unit_c", &uCuCF),
					VpvGpu::Var("u_swap_uv", &uSwapF)
				};
				bool unpackedUv = false;
				if (semiPlanarUv)
				{
					pl_shader_desc upDescs[2] = {
						VpvGpu::Sampled("src_uv", source.planes[1].texture),
						VpvGpu::Storage("out_uv_codes", curUvCodeTex)
					};
					unpackedUv = VpvGpu::PassWithParamSsboOverflow(
						gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_unpack_uv_semi", upChHdr, kShaderUnpackChromaCodesBody,
						upDescs, 2, upVars, 2, Gpu::Detail::GroupsFor(cw, 16), Gpu::Detail::GroupsFor(ch, 16), 0, 16, 16);
				}
				else
				{
					pl_shader_desc upDescs[3] = {
						VpvGpu::Sampled("src_cb", source.planes[1].texture),
						VpvGpu::Sampled("src_cr", source.planes[2].texture),
						VpvGpu::Storage("out_uv_codes", curUvCodeTex)
					};
					unpackedUv = VpvGpu::PassWithParamSsboOverflow(
						gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_unpack_uv_planar", upChHdr, kShaderUnpackChromaCodesBody,
						upDescs, 3, upVars, 2, Gpu::Detail::GroupsFor(cw, 16), Gpu::Detail::GroupsFor(ch, 16), 0, 16, 16);
				}

				if (unpackedUv)
				{
					++totalDispatches;
					pl_tex prevUvTex = nullptr;
					uint64_t prevUvSeq = 0;
					for (const LiveGpuRuntime::ChromaHistSlot& chs : gpu_->chromaHist)
					{
						if (chs.valid && chs.seq + 1u == seq && chs.cw == cw && chs.ch == ch &&
							chs.sourceBits == cfg.sourceBits && chs.uvTex != nullptr)
						{
							prevUvTex = chs.uvTex;
							prevUvSeq = chs.seq;
							break;
						}
					}

					RefRole lumaRoles[3] = { RefRole::PrevPeak, RefRole::NextPeak, RefRole::Carry };
					for (int ri = 0; ri < 3; ++ri)
					{
						const int lr = gpu_->lumaEngine.LastLumaRefRole(ri);
						if (lr >= 0 && lr <= static_cast<int>(RefRole::Carry))
							lumaRoles[ri] = static_cast<RefRole>(lr);
					}

					Gpu::ChromaGpuInput ci{};
					ci.seq = seq;
					ci.lumaW = w;
					ci.lumaH = h;
					ci.deliveredFormat = delivFmt;
					ci.codedSubsampling = codedSub;
					ci.gridStatus = ChromaGridStatus::Identified;
					ci.siting = (source.repr.sys == PL_COLOR_SYSTEM_BT_2020_NC || source.repr.sys == PL_COLOR_SYSTEM_BT_2020_C)
						? SitingSpec::TopLeftType2()
						: SitingSpec::Left();
					ci.matrix = MatrixSpecForColorSpace(source.repr, source.color);
					ci.activeRect = activeAr;
					ci.receivedTex = curUvCodeTex;
					ci.cleanUvTex = nullptr;
					ci.hasCleanSplit = false;
					ci.prevPeak.cleanUvTex = prevUvTex;
					if (prevUvTex != nullptr)
						ci.prevPeak.SetCleanSeq(prevUvSeq);
					ci.prevPeak.isExactCopyOfCurrent = gi.prevPeak.isExactCopyOfCurrent;
					ci.motionVecTex = gpu_->motionVecAtlasTex;
					ci.motionMetaTex = gpu_->motionMetaAtlasTex;
					ci.motionMetaFbSlotMask = 0x7u;
					ci.explicitFocusChangeCells = input_.FocusChangeCells();
					ci.p11FocusConfidence = input_.InFocusConfCells();
					ci.faceMask = input_.FaceMaskCells();
					ci.fastObjectMaskTex = sharedFoMaskTex;
					ci.fastObjectMask = (sharedFoMaskTex != nullptr) ? nullptr : input_.FastObjectMaskCells();
					ci.hasStepPrior = gi.hasStepPrior;
					ci.estimatedStepDelta = gi.estimatedStepDelta;
					ci.transformIdentified8x8 = gi.transformIdentified8x8;
					ci.isCutOrSpanInvalid = isCut;
					ci.isFlash = isFlash;
					ci.fadeKeep = fadeKeep;
					ci.isPulldownRepeat = gi.isPulldownRepeat;
					ci.isAnchorFrame = input_.role.isConfirmedPeak;
					ci.lumaCellWeightsTex = gpu_->lumaEngine.LastLumaCellWeightsTex();
					ci.lumaCellDiagCTex = gpu_->lumaEngine.LastLumaCellDiagCTex();
					ci.lumaMotionGateTex = gpu_->lumaEngine.LastLumaMotionGateTex();
					ci.lumaFocusMapTex = gpu_->lumaEngine.LastLumaFocusMapTex();
					ci.lumaRefRoles = lumaRoles;
					ci.lumaActiveRefCount = gpu_->lumaEngine.LastLumaActiveRefCount();
					ci.frameRole = input_.role.role;

					Gpu::ChromaGpuOutput co{};
					co.outCodedDeltaTex = codedDeltaTex;
					co.outDeliveredUvTex = outDelivUvTex;

					if (gpu_->chromaEngine.ProcessChromaGpu(gpu, dispatch, ci, co, &gpu_->arena, &standIns_) && co.succeeded)
					{
						totalDispatches += co.dispatchCount;
						bool repackedUv = false;
						if (semiPlanarUv)
						{
							pl_shader_desc rpDescs[2] = {
								VpvGpu::Sampled("in_uv_codes", outDelivUvTex),
								VpvGpu::Storage("out_plane_uv", gpu_->outPlanes[slotIdx][1])
							};
							repackedUv = VpvGpu::PassWithParamSsboOverflow(
								gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_repack_uv_semi", upChHdr, kShaderRepackChromaPlanesBody,
								rpDescs, 2, upVars, 2, Gpu::Detail::GroupsFor(cw, 16), Gpu::Detail::GroupsFor(ch, 16), 0, 16, 16);
						}
						else
						{
							pl_shader_desc rpDescs[3] = {
								VpvGpu::Sampled("in_uv_codes", outDelivUvTex),
								VpvGpu::Storage("out_plane_cb", gpu_->outPlanes[slotIdx][1]),
								VpvGpu::Storage("out_plane_cr", gpu_->outPlanes[slotIdx][2])
							};
							repackedUv = VpvGpu::PassWithParamSsboOverflow(
								gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_repack_uv_planar", upChHdr, kShaderRepackChromaPlanesBody,
								rpDescs, 3, upVars, 2, Gpu::Detail::GroupsFor(cw, 16), Gpu::Detail::GroupsFor(ch, 16), 0, 16, 16);
						}
						if (repackedUv)
						{
							++totalDispatches;
							for (int p = 1; p < source.num_planes; ++p)
								result.planes[p].texture = gpu_->outPlanes[slotIdx][p];
							chromaApplied = true;
						}
					}

					// Save current decoded UV codes into 2-slot history ring for next frame's prevPeak chroma reference.
					if (!perPictureOnly && !cadenceRepeat)
					{
						const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
						LiveGpuRuntime::ChromaHistSlot& dstHist = gpu_->chromaHist[static_cast<size_t>(gpu_->chromaHistWrite)];
						if (fmtRG32 && Gpu::Detail::EnsureTex(gpu, dstHist.uvTex, cw, ch, fmtRG32, true, true, false, false, true, false))
						{
							if (semiPlanarUv)
							{
								pl_shader_desc hDescs[2] = {
									VpvGpu::Sampled("src_uv", source.planes[1].texture),
									VpvGpu::Storage("out_uv_codes", dstHist.uvTex)
								};
								if (VpvGpu::PassWithParamSsboOverflow(
									gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_hist_uv_semi", upChHdr, kShaderUnpackChromaCodesBody,
									hDescs, 2, upVars, 2, Gpu::Detail::GroupsFor(cw, 16), Gpu::Detail::GroupsFor(ch, 16), 0, 16, 16))
								{
									++totalDispatches;
									dstHist.valid = true;
									dstHist.seq = seq;
									dstHist.cw = cw;
									dstHist.ch = ch;
									dstHist.sourceBits = cfg.sourceBits;
									gpu_->chromaHistWrite = 1 - gpu_->chromaHistWrite;
								}
							}
							else
							{
								pl_shader_desc hDescs[3] = {
									VpvGpu::Sampled("src_cb", source.planes[1].texture),
									VpvGpu::Sampled("src_cr", source.planes[2].texture),
									VpvGpu::Storage("out_uv_codes", dstHist.uvTex)
								};
								if (VpvGpu::PassWithParamSsboOverflow(
									gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_hist_uv_planar", upChHdr, kShaderUnpackChromaCodesBody,
									hDescs, 3, upVars, 2, Gpu::Detail::GroupsFor(cw, 16), Gpu::Detail::GroupsFor(ch, 16), 0, 16, 16))
								{
									++totalDispatches;
									dstHist.valid = true;
									dstHist.seq = seq;
									dstHist.cw = cw;
									dstHist.ch = ch;
									dstHist.sourceBits = cfg.sourceBits;
									gpu_->chromaHistWrite = 1 - gpu_->chromaHistWrite;
								}
							}
						}
					}
				}
			}
		}

		// Update VramUsers heldBytes after first-frame persistent allocations settle.
		const uint64_t lcBytes = Gpu::TdV2GpuLateCarryController::EstimatedPersistentVramBytes(w, h, cfg.cellPx) +
			LiveGpuRuntime::EstimatedBridgePersistentBytes(w, h, cw, ch);
		const VpSkeleton::VramUser vUser = Gpu::TdV2GpuEngine::MakeVramUserForConfig(
			w, h, delivFmt, codedSub, cfg, false, false, lcBytes);
		VpSkeleton::VramUsers::Instance().Declare(this, vUser, gpu_->TotalAllocatedPersistentBytes());

		gpu_->lastDispatches = static_cast<uint64_t>(totalDispatches);
		gpu_->lastBandRingHits = go.bandRingHits;
		gpu_->lastBandRingMisses = go.bandRingMisses;
		gpu_->lastActiveRefs = go.activeRefCount;
		gpu_->lastLateCarryApplied = false;

		char sumBuf[160] = {};
		std::snprintf(sumBuf, sizeof(sumBuf), "%s, refs=%zu, chroma=%s, carry=%s, bandRing=%llu/%llu",
			HorizonShortTag(horizonDecision_.level),
			go.activeRefCount,
			chromaApplied ? "active" : (hasChromaPlanes ? "shed" : "luma-only"),
			gpu_->lumaEngine.HasCarry() ? "warm" : "cold",
			static_cast<unsigned long long>(go.bandRingHits),
			static_cast<unsigned long long>(go.bandRingMisses));
		livePictureSummary_ = sumBuf;
		RebuildStatusString();
		return true;
	}
}
