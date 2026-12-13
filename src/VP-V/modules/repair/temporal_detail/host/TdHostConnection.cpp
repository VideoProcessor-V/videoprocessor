// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>

#ifdef _WIN32
#include <libplacebo/d3d11.h>
#endif

#include <VP-V/core/GpuAllocator.h>
#include <VP-V/core/ScratchArena.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/core/vprenderer/GrainPreserve.h>
#include <VP-V/modules/control/config/VpvTdV2Settings.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternView.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectOverlay.h>
#include <VP-V/modules/motion/estimation/global_model/CameraProducts.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraSmoother.h>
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

		// Pack 2-plane or 3-plane normalized chroma -> RG32F signal codes (plus optional P10c clean UV codes).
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
#if defined(TD_BR_HAS_P10C) && TD_BR_HAS_P10C
vec4 g0 = gs_fetch(p);
vec4 g1 = gs_fetch_cr(p);
float c0 = g0.w + g0.x + g0.y;
float c1 = g1.w + g1.x + g1.y;
float cleanCb = (u_swap_uv_p10c > 0.5) ? c1 : c0;
float cleanCr = (u_swap_uv_p10c > 0.5) ? c0 : c1;
imageStore(out_clean_uv_codes, p, vec4(cleanCb, cleanCr, 0.0, 0.0));
#endif
)GLSL";

		// Copy already-unpacked RG32F UV codes into chroma history slot without re-unpacking raw source planes.
		const char* const kShaderCopyUvCodesBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_BR_CW || p.y >= TD_BR_CH)
    return;
vec2 uv = texelFetch(in_uv_codes, p, 0).xy;
imageStore(out_uv_codes, p, vec4(uv.x, uv.y, 0.0, 0.0));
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

		// M4-01 + SEAM-12 + AUD-01 + P0-02: Pack VerifiedField / CPU motion + projective camera homography into TD's 3*cw x ch atlas.
		const char* const kShaderPackMotionAtlasBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_BR_MCW || p.y >= TD_BR_MCH)
    return;
vec2 vScale = max(vec2(u_vec_scale_x, u_vec_scale_y), vec2(1e-4));
vec2 cellCenter = (vec2(p) + vec2(0.5)) * float(TD_BR_CELL_PX) - vec2(0.5);
ivec2 srcP = ivec2(floor(((vec2(p) + vec2(0.5)) * float(TD_BR_CELL_PX)) / (16.0 * vScale)));

bool prevCamOk = false;
vec2 prevCamVec = vec2(0.0);
#if defined(TD_BR_HAS_PREV_CAM) && TD_BR_HAS_PREV_CAM
{
    float phw = u_ph1.z * cellCenter.x + u_ph1.w * cellCenter.y + u_ph2.x;
    if (!td_br_is_bad(phw) && abs(phw) > TD_BR_HOMOG_W_FLOOR)
    {
        float psx = (u_ph0.x * cellCenter.x + u_ph0.y * cellCenter.y + u_ph0.z) / phw;
        float psy = (u_ph0.w * cellCenter.x + u_ph1.x * cellCenter.y + u_ph1.y) / phw;
        if (!td_br_is_bad(psx) && !td_br_is_bad(psy))
        {
            prevCamVec = vec2(psx - cellCenter.x, psy - cellCenter.y);
            prevCamOk = true;
        }
    }
}
#endif

vec4 mv0 = vec4(0.0);
vec4 mm0 = vec4(0.0);
if (u_has_prev > 0.5)
{
    ivec2 fieldSz0 = max(textureSize(prev_field_tex, 0), ivec2(1));
    ivec2 sp = clamp(srcP, ivec2(0), fieldSz0 - ivec2(1));
    vec4 fBest = texelFetch(prev_field_tex, sp, 0);
    bool ok = (fBest.z > 0.05) && !td_br_is_bad(fBest.x) && !td_br_is_bad(fBest.y) && !td_br_is_bad(fBest.z);
    vec2 vPx = vec2(0.0);
    float fbPx0 = 0.0;
    if (u_prev_is_fwd > 0.5)
    {
        float stepScale = abs(u_prev_sign) / 16.0;
        vec2 camCell = (prevCamOk ? prevCamVec : vec2(0.0)) / max(16.0 * vScale, vec2(1e-4));
        vec2 qFp = vec2(sp);
        for (int it = 0; it < 3; ++it)
        {
            ivec2 qi = clamp(ivec2(floor(qFp + 0.5)), ivec2(0), fieldSz0 - ivec2(1));
            vec4 fq = texelFetch(prev_field_tex, qi, 0);
            if ((fq.z > 0.05) && !td_br_is_bad(fq.x) && !td_br_is_bad(fq.y))
                qFp = clamp(vec2(sp) - fq.xy * stepScale, vec2(0.0), vec2(fieldSz0 - ivec2(1)));
        }
        ivec2 cFp = clamp(ivec2(floor(qFp + 0.5)), ivec2(0), fieldSz0 - ivec2(1));
        float bestScore = 1e9;
        float bestDist = 1e9;
        vec4 candBest = vec4(0.0);
        bool found = false;
        for (int pass = 0; pass < 2; ++pass)
        {
            ivec2 baseC = (pass == 0) ? sp : cFp;
            if (pass == 1 && baseC == sp)
                continue;
            for (int dy = -1; dy <= 1; ++dy)
            {
                for (int dx = -1; dx <= 1; ++dx)
                {
                    ivec2 q = clamp(baseC + ivec2(dx, dy), ivec2(0), fieldSz0 - ivec2(1));
                    vec4 fq = texelFetch(prev_field_tex, q, 0);
                    if (!((fq.z > 0.05) && !td_br_is_bad(fq.x) && !td_br_is_bad(fq.y)))
                        continue;
                    vec2 dispCell = fq.xy * stepScale;
                    float dist = length((vec2(q) + dispCell) - vec2(sp));
                    if (dist <= 1.5)
                    {
                        float relSpd = length(dispCell + camCell);
                        float score = (dist < 0.75)
                            ? (dist - 0.15 * min(1.0, relSpd))
                            : (dist + 0.05 * min(1.0, relSpd));
                        if (score < bestScore)
                        {
                            bestScore = score;
                            bestDist = dist;
                            candBest = fq;
                            found = true;
                        }
                    }
                }
            }
        }
        if (found && bestDist <= 1.5)
        {
            fBest = candBest;
            ok = !td_br_is_bad(fBest.z) && (fBest.z > 0.05);
        }
        vPx = -fBest.xy * abs(u_prev_sign) * vScale;
    }
    else
    {
        vec2 vBwdSrc = fBest.xy * u_prev_sign;
        vPx = vBwdSrc * vScale;
#if defined(TD_BR_PREV_HAS_FB) && TD_BR_PREV_HAS_FB
        if (ok)
        {
            ivec2 oppSz0 = max(textureSize(prev_opp_tex, 0), ivec2(1));
            ivec2 qOpp = clamp(ivec2(floor(vec2(sp) + vBwdSrc / 16.0 + 0.5)), ivec2(0), oppSz0 - ivec2(1));
            vec4 fOpp = texelFetch(prev_opp_tex, qOpp, 0);
            if ((fOpp.z > 0.05) && !td_br_is_bad(fOpp.x) && !td_br_is_bad(fOpp.y))
                fbPx0 = length((vBwdSrc + fOpp.xy * abs(u_prev_sign)) * vScale);
        }
#endif
    }
    vec2 camV0 = prevCamOk ? prevCamVec : vPx;
    float cls0 = (!prevCamOk || (ok && length(vPx - prevCamVec) < (2.0 * TD_BR_STILL_SPEED)))
        ? float(TD_BR_CLS_CAMERA)
        : float(TD_BR_CLS_OBJECT);
    float conf0 = ok ? clamp(fBest.z, 0.0, 1.0) : 0.0;
    mv0 = ok ? vec4(vPx.x, vPx.y, camV0.x, camV0.y) : vec4(0.0);
    mm0 = vec4(cls0, ok ? 1.0 : 0.0, conf0, ok ? fbPx0 : 0.0);
}
else if (prevCamOk)
{
    mv0 = vec4(prevCamVec.x, prevCamVec.y, prevCamVec.x, prevCamVec.y);
    mm0 = vec4(float(TD_BR_CLS_CAMERA), 1.0, 1.0, 0.0);
}
imageStore(out_mv, p, mv0);
imageStore(out_mm, p, mm0);

bool nextCamOk = false;
vec2 nextCamVec = vec2(0.0);
#if defined(TD_BR_HAS_NEXT_CAM) && TD_BR_HAS_NEXT_CAM
{
    float nhw = u_nh1.z * cellCenter.x + u_nh1.w * cellCenter.y + u_nh2.x;
    if (!td_br_is_bad(nhw) && abs(nhw) > TD_BR_HOMOG_W_FLOOR)
    {
        float nsx = (u_nh0.x * cellCenter.x + u_nh0.y * cellCenter.y + u_nh0.z) / nhw;
        float nsy = (u_nh0.w * cellCenter.x + u_nh1.x * cellCenter.y + u_nh1.y) / nhw;
        if (!td_br_is_bad(nsx) && !td_br_is_bad(nsy))
        {
            nextCamVec = vec2(nsx - cellCenter.x, nsy - cellCenter.y);
            nextCamOk = true;
        }
    }
}
#endif

vec4 mv1 = vec4(0.0);
vec4 mm1 = vec4(0.0);
if (u_has_next > 0.5)
{
    ivec2 fieldSz1 = max(textureSize(next_field_tex, 0), ivec2(1));
    ivec2 sp = clamp(srcP, ivec2(0), fieldSz1 - ivec2(1));
    vec4 f = texelFetch(next_field_tex, sp, 0);
    bool ok = (f.z > 0.05) && !td_br_is_bad(f.x) && !td_br_is_bad(f.y) && !td_br_is_bad(f.z);
    vec2 vFwdSrc = f.xy * u_next_sign;
    vec2 vPx1 = vFwdSrc * vScale;
    float fbPx1 = 0.0;
#if defined(TD_BR_NEXT_HAS_FB) && TD_BR_NEXT_HAS_FB
    if (ok)
    {
        ivec2 oppSz1 = max(textureSize(next_opp_tex, 0), ivec2(1));
        ivec2 qOpp = clamp(ivec2(floor(vec2(sp) + vFwdSrc / 16.0 + 0.5)), ivec2(0), oppSz1 - ivec2(1));
        vec4 fOpp = texelFetch(next_opp_tex, qOpp, 0);
        if ((fOpp.z > 0.05) && !td_br_is_bad(fOpp.x) && !td_br_is_bad(fOpp.y))
            fbPx1 = length((vFwdSrc + fOpp.xy * abs(u_next_sign)) * vScale);
    }
#endif
    vec2 camV1 = nextCamOk ? nextCamVec : vPx1;
    float cls1 = (!nextCamOk || (ok && length(vPx1 - nextCamVec) < (2.0 * TD_BR_STILL_SPEED)))
        ? float(TD_BR_CLS_CAMERA)
        : float(TD_BR_CLS_OBJECT);
    float conf1 = ok ? clamp(f.z, 0.0, 1.0) : 0.0;
    mv1 = ok ? vec4(vPx1.x, vPx1.y, camV1.x, camV1.y) : vec4(0.0);
    mm1 = vec4(cls1, ok ? 1.0 : 0.0, conf1, ok ? fbPx1 : 0.0);
}
else if (nextCamOk)
{
    mv1 = vec4(nextCamVec.x, nextCamVec.y, nextCamVec.x, nextCamVec.y);
    mm1 = vec4(float(TD_BR_CLS_CAMERA), 1.0, 1.0, 0.0);
}
imageStore(out_mv, ivec2(p.x + TD_BR_MCW, p.y), mv1);
imageStore(out_mm, ivec2(p.x + TD_BR_MCW, p.y), mm1);

// Slot 2 (carry) uses the 1-hop backward t -> t-1 motion field when 1-hop carry or H4 late carry is active.
vec4 mv2 = (u_has_carry1 > 0.5) ? mv0 : vec4(0.0);
vec4 mm2 = (u_has_carry1 > 0.5) ? mm0 : vec4(0.0);
imageStore(out_mv, ivec2(p.x + 2 * TD_BR_MCW, p.y), mv2);
imageStore(out_mm, ivec2(p.x + 2 * TD_BR_MCW, p.y), mm2);
)GLSL";

		inline void ResolveTdPlaneCodeDomain(pl_tex tex, const pl_bit_encoding& bits, int& outBits, double& outCodeUnit)
		{
			int rawBits = bits.color_depth > 0
				? bits.color_depth
				: (bits.sample_depth > 0 ? bits.sample_depth : 10);
			pl_bit_encoding effBits = bits;
			// AUD-11: Normalize 16-bit UNORM planes (bit_shift == 0, e.g. P016) to P13 Planar16P016's 12-bit signal ceiling
			// (0..4095 codes, bit_shift = 4) so SpareHost P3 precompute and Entrance picture pass share 1:1 code domains.
			if (tex != nullptr && tex->params.format != nullptr &&
				tex->params.format->type != PL_FMT_FLOAT &&
				rawBits > 12 && effBits.sample_depth == 16 && effBits.bit_shift == 0)
			{
				rawBits = 12;
				effBits.color_depth = 12;
				effBits.bit_shift = 4;
			}
			outBits = (PeakCodeForBits(rawBits) > 0.0) ? rawBits : 10;
			outCodeUnit = VpvGpu::CodeUnit(tex, effBits, outBits);
		}

		inline bool ResolveP13CodeUnitForTargetBits(
			pl_tex p13Tex, const VpSkeleton::AcquireResult& p13Res, const pl_bit_encoding& fallbackBits,
			int targetBits, double& outCu)
		{
			outCu = 0.0;
			if (p13Tex == nullptr || targetBits <= 0)
				return false;
			const Vpv::Capture::SourcePlaneSet* facts = Vpv::Capture::SourcePlanes::FactsOf(p13Res);
			if (facts != nullptr)
			{
				int planeBits = targetBits;
				double planeCu = 0.0;
				pl_bit_encoding enc = facts->repr.bits;
				if (enc.color_depth <= 0 && facts->sourceBits > 0)
					enc.color_depth = facts->sourceBits;
				if (enc.sample_depth <= 0 && p13Tex->params.format != nullptr &&
					p13Tex->params.format->type == PL_FMT_UNORM && p13Tex->params.format->component_depth[0] >= 16)
				{
					enc.sample_depth = 16;
				}
				ResolveTdPlaneCodeDomain(p13Tex, enc, planeBits, planeCu);
				if (!(planeCu > 0.0))
					return false;
				outCu = (planeBits == targetBits)
					? planeCu
					: (planeCu * std::ldexp(1.0, planeBits - targetBits));
				return outCu > 0.0;
			}
			int fbOutBits = targetBits;
			ResolveTdPlaneCodeDomain(p13Tex, fallbackBits, fbOutBits, outCu);
			if (outCu > 0.0 && fbOutBits != targetBits)
				outCu *= std::ldexp(1.0, fbOutBits - targetBits);
			return outCu > 0.0;
		}

		int ScaledRebaseDim(int size, double factor)
		{
			if (size <= 0)
				return 0;
			if (!std::isfinite(factor) || factor <= 0.0 || std::fabs(factor - 1.0) <= 1e-6)
				return size;
			return (std::max)(1, static_cast<int>(std::lround(static_cast<double>(size) * factor)));
		}

		Homography3x3 ScaleHomographyForRebase(const Homography3x3& hNat, double sx, double sy)
		{
			if (!hNat.valid)
				return Homography3x3{};
			if (!std::isfinite(sx) || !std::isfinite(sy) || sx <= 1e-4 || sy <= 1e-4 ||
			    (std::fabs(sx - 1.0) <= 1e-6 && std::fabs(sy - 1.0) <= 1e-6))
			{
				return hNat;
			}
			const double ax = 0.5 * (sx - 1.0);
			const double ay = 0.5 * (sy - 1.0);
			const double invSx = 1.0 / sx;
			const double invSy = 1.0 / sy;
			const double bx = 0.5 * (invSx - 1.0);
			const double by = 0.5 * (invSy - 1.0);
			const double A[9] = { sx, 0.0, ax, 0.0, sy, ay, 0.0, 0.0, 1.0 };
			const double Ainv[9] = { invSx, 0.0, bx, 0.0, invSy, by, 0.0, 0.0, 1.0 };
			double tmp[9] = {};
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
					tmp[r * 3 + c] = hNat.h[r * 3 + 0] * Ainv[0 * 3 + c] + hNat.h[r * 3 + 1] * Ainv[1 * 3 + c] + hNat.h[r * 3 + 2] * Ainv[2 * 3 + c];
			double M[9] = {};
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
					M[r * 3 + c] = A[r * 3 + 0] * tmp[0 * 3 + c] + A[r * 3 + 1] * tmp[1 * 3 + c] + A[r * 3 + 2] * tmp[2 * 3 + c];
			if (!std::isfinite(M[8]) || std::fabs(M[8]) <= kSolveNumericalFloor)
				return Homography3x3{};
			Homography3x3 out;
			for (int i = 0; i < 9; ++i)
			{
				out.h[i] = M[i] / M[8];
				if (!std::isfinite(out.h[i]))
					return Homography3x3{};
			}
			out.h[8] = 1.0;
			out.valid = true;
			return out;
		}

		bool ResolveTdPairCamera(
			Vpv::Skeleton::IExternalDemand* demand,
			const void* host,
			uint64_t pairFrom,
			uint64_t pairTo,
			bool forward,
			const ActiveRect& nativeAr,
			double scaleX,
			double scaleY,
			Homography3x3& outH)
		{
			outH = Homography3x3{};
			if (demand == nullptr || host == nullptr || pairTo == 0u)
				return false;
			const Vpv::Skeleton::FrameMemo fm = demand->MemoFor(host, pairTo);
			if (!fm.Valid())
				return false;
			auto pairMatches = [pairFrom, pairTo](const CameraModel::CameraMotion& m) -> bool {
				return (m.pairFrom == 0u && m.pairTo == 0u && m.seq == pairTo) ||
				       (m.pairFrom == pairFrom && m.pairTo == pairTo);
			};
			CameraModel::CameraMotion cm{};
			bool decoded = false;
			const VpSkeleton::AcquireResult p9 = fm.memo->Acquire(VpSkeleton::kP9CameraSmoothed, pairTo, VpSkeleton::AcquireForm::Cpu);
			if (p9.Ok() && p9.cpu != nullptr && p9.cpuBytes > 0u &&
			    CameraLink::DecodeSmoothedPod(p9.cpu, p9.cpuBytes, cm) && pairMatches(cm))
			{
				decoded = true;
			}
			else
			{
				const VpSkeleton::AcquireResult p7 = fm.memo->Acquire(VpSkeleton::kP7CameraFit, pairTo, VpSkeleton::AcquireForm::Cpu);
				if (p7.Ok() && p7.cpu != nullptr && p7.cpuBytes > 0u &&
				    CameraLink::DecodeRecordPod(p7.cpu, p7.cpuBytes, cm, /*withBlocks=*/false) && pairMatches(cm))
				{
					decoded = true;
				}
			}
			if (!decoded || !cm.valid || !CameraModel::ReasonUsable(cm.reason))
				return false;
			if (cm.smoothed && cm.smoothedParams.type != CameraModel::ModelType::None)
				cm.params = cm.smoothedParams;
			const Homography3x3 hNat = forward
				? ForwardStepHomographyFromCamera(cm, nativeAr)
				: StepHomographyFromCamera(cm, nativeAr);
			if (!hNat.valid)
				return false;
			outH = ScaleHomographyForRebase(hNat, scaleX, scaleY);
			return outH.valid;
		}

		FaceMaskCellsResult OffsetCropLocalFaceMaskToFullPlane(
			const FaceMask::View& cropFaceView,
			const TdCellGrid& fullGrid,
			bool faceWanted,
			StandInRegistry* standIns,
			float cropOriginX,
			float cropOriginY,
			int cropW,
			int cropH)
		{
			const TdCellGrid cropGrid = TdCellGrid::ForFrame(cropW, cropH);
			FaceMaskCellsResult cropRes = FaceMaskCellsFrom(cropFaceView, cropGrid, faceWanted, nullptr);
			if (!cropRes.produced || !fullGrid.Valid() || !cropGrid.Valid())
				return FaceMaskCellsFrom(cropFaceView, fullGrid, faceWanted, standIns);
			FaceMaskCellsResult out;
			out.produced = true;
			out.detectorRan = cropFaceView.DetectorRan();
			out.faces = cropFaceView.FaceCount();
			out.mask.cellsW = fullGrid.cellsW;
			out.mask.cellsH = fullGrid.cellsH;
			out.mask.cells.assign(fullGrid.Cells(), uint8_t(0));
			const int ox = std::isfinite(cropOriginX) ? (std::max)(0, static_cast<int>(std::floor(cropOriginX))) : 0;
			const int oy = std::isfinite(cropOriginY) ? (std::max)(0, static_cast<int>(std::floor(cropOriginY))) : 0;
			const int cellEdge = QualityPattern::kBlockGridCellEdge;
			const uint8_t* cropCells = cropFaceView.Valid() ? cropFaceView.Cells() : nullptr;
			const int sw = cropFaceView.grid.CellsW();
			const int sh = cropFaceView.grid.CellsH();
			for (int cy = 0; cy < fullGrid.cellsH; ++cy)
			{
				const int py0 = cy * cellEdge;
				const int py1 = py0 + cellEdge;
				const int ly0 = (std::max)(0, py0 - oy);
				const int ly1 = (std::min)(cropH, py1 - oy);
				if (ly1 <= ly0)
					continue;
				for (int cx = 0; cx < fullGrid.cellsW; ++cx)
				{
					const int px0 = cx * cellEdge;
					const int px1 = px0 + cellEdge;
					const int lx0 = (std::max)(0, px0 - ox);
					const int lx1 = (std::min)(cropW, px1 - ox);
					if (lx1 <= lx0)
						continue;
					bool hit = false;
					if (cropCells != nullptr && sw > 0 && sh > 0)
					{
						const int sx0 = (std::max)(0, (std::min)(sw - 1, lx0 / FaceMask::kCellPx));
						const int sx1 = (std::max)(sx0, (std::min)(sw - 1, (lx1 - 1) / FaceMask::kCellPx));
						const int sy0 = (std::max)(0, (std::min)(sh - 1, ly0 / FaceMask::kCellPx));
						const int sy1 = (std::max)(sy0, (std::min)(sh - 1, (ly1 - 1) / FaceMask::kCellPx));
						for (int sy = sy0; sy <= sy1 && !hit; ++sy)
							for (int sx = sx0; sx <= sx1 && !hit; ++sx)
								hit = (cropCells[static_cast<size_t>(sy) * static_cast<size_t>(sw) + static_cast<size_t>(sx)] >= kFaceCellMaskedU8);
					}
					else
					{
						const int lcx0 = lx0 / cellEdge;
						const int lcx1 = (std::min)(cropGrid.cellsW - 1, (lx1 - 1) / cellEdge);
						const int lcy0 = ly0 / cellEdge;
						const int lcy1 = (std::min)(cropGrid.cellsH - 1, (ly1 - 1) / cellEdge);
						for (int lcy = lcy0; lcy <= lcy1 && !hit; ++lcy)
							for (int lcx = lcx0; lcx <= lcx1 && !hit; ++lcx)
								hit = (cropRes.mask.cells[static_cast<size_t>(lcy) * static_cast<size_t>(cropGrid.cellsW) + static_cast<size_t>(lcx)] != 0u);
					}
					if (hit)
						out.mask.cells[static_cast<size_t>(cy) * static_cast<size_t>(fullGrid.cellsW) + static_cast<size_t>(cx)] = 1u;
				}
			}
			out.note = out.faces > 0
				? "face mask: " + std::to_string(out.faces) + " face(s), " + std::to_string(out.mask.Count()) + " cells masked"
				: std::string("face mask: no face found");
			if (out.faces > 0 && standIns != nullptr)
				standIns->Engage(StandInKind::FaceNonRigidMask, out.note.c_str());
			return out;
		}

		FocusCellsResult OffsetCropLocalFocusToFullPlane(
			const FocusMap::Geometry& cropGeom,
			const uint8_t* focusData,
			size_t focusBytes,
			const TdCellGrid& fullGrid,
			StandInRegistry* standIns,
			float cropOriginX,
			float cropOriginY,
			int cropW,
			int cropH)
		{
			const TdCellGrid cropGrid = TdCellGrid::ForFrame(cropW, cropH);
			FocusCellsResult cropRes = FocusCellsFrom(cropGeom, focusData, focusBytes, cropGrid, standIns);
			if (!cropRes.produced || !fullGrid.Valid() || !cropGrid.Valid())
				return FocusCellsFrom(cropGeom, focusData, focusBytes, fullGrid, standIns);
			FocusCellsResult out;
			out.produced = true;
			out.focusChange.cellsW = fullGrid.cellsW;
			out.focusChange.cellsH = fullGrid.cellsH;
			out.focusChange.cells.assign(fullGrid.Cells(), uint8_t(0));
			out.inFocusConf.assign(fullGrid.Cells(), 1.0);
			const int ox = std::isfinite(cropOriginX) ? (std::max)(0, static_cast<int>(std::floor(cropOriginX))) : 0;
			const int oy = std::isfinite(cropOriginY) ? (std::max)(0, static_cast<int>(std::floor(cropOriginY))) : 0;
			const int cellEdge = QualityPattern::kBlockGridCellEdge;
			size_t changedCount = 0;
			for (int cy = 0; cy < fullGrid.cellsH; ++cy)
			{
				const int py0 = cy * cellEdge;
				const int py1 = py0 + cellEdge;
				const int ly0 = (std::max)(0, py0 - oy);
				const int ly1 = (std::min)(cropH, py1 - oy);
				if (ly1 <= ly0)
					continue;
				const int lcy0 = ly0 / cellEdge;
				const int lcy1 = (std::min)(cropGrid.cellsH - 1, (ly1 - 1) / cellEdge);
				for (int cx = 0; cx < fullGrid.cellsW; ++cx)
				{
					const int px0 = cx * cellEdge;
					const int px1 = px0 + cellEdge;
					const int lx0 = (std::max)(0, px0 - ox);
					const int lx1 = (std::min)(cropW, px1 - ox);
					if (lx1 <= lx0)
						continue;
					const int lcx0 = lx0 / cellEdge;
					const int lcx1 = (std::min)(cropGrid.cellsW - 1, (lx1 - 1) / cellEdge);
					uint8_t chg = 0u;
					double minConf = 1.0;
					for (int lcy = lcy0; lcy <= lcy1; ++lcy)
					{
						for (int lcx = lcx0; lcx <= lcx1; ++lcx)
						{
							const size_t li = static_cast<size_t>(lcy) * static_cast<size_t>(cropGrid.cellsW) + static_cast<size_t>(lcx);
							if (li < cropRes.focusChange.cells.size() && cropRes.focusChange.cells[li] != 0u)
								chg = 1u;
							if (li < cropRes.inFocusConf.size())
								minConf = (std::min)(minConf, cropRes.inFocusConf[li]);
						}
					}
					const size_t fi = static_cast<size_t>(cy) * static_cast<size_t>(fullGrid.cellsW) + static_cast<size_t>(cx);
					out.focusChange.cells[fi] = chg;
					out.inFocusConf[fi] = minConf;
					if (chg != 0u)
						++changedCount;
				}
			}
			out.note = "focus map: " + std::to_string(changedCount) + " focus-change cells";
			return out;
		}

		struct ResampledCellMasks
		{
			std::vector<uint8_t> faceMask;
			std::vector<uint8_t> focusChange;
			std::vector<double> inFocusConf;
			std::vector<uint8_t> fastObjectMask;
			const std::vector<uint8_t>* facePtr = nullptr;
			const std::vector<uint8_t>* focusChangePtr = nullptr;
			const std::vector<double>* inFocusConfPtr = nullptr;
			const std::vector<uint8_t>* fastObjPtr = nullptr;
		};

		void BuildTargetCellMasks(
			const TdHostFrameInput& in,
			int targetW,
			int targetH,
			int cellPx,
			ResampledCellMasks& out)
		{
			out = ResampledCellMasks{};
			if (targetW <= 0 || targetH <= 0 || cellPx <= 0)
				return;
			const int dstCW = (targetW + cellPx - 1) / cellPx;
			const int dstCH = (targetH + cellPx - 1) / cellPx;
			const size_t dstCells = static_cast<size_t>(dstCW) * static_cast<size_t>(dstCH);
			if (in.grid.cellsW == dstCW && in.grid.cellsH == dstCH)
			{
				out.facePtr = (in.hasFaceMask && in.faceMask.cells.size() == dstCells) ? &in.faceMask.cells : nullptr;
				out.focusChangePtr = (in.hasFocus && in.focusChange.cells.size() == dstCells) ? &in.focusChange.cells : nullptr;
				out.inFocusConfPtr = (in.hasFocus && in.inFocusConf.size() == dstCells) ? &in.inFocusConf : nullptr;
				out.fastObjPtr = (in.hasFastObjectMask && in.fastObjectMask.cells.size() == dstCells) ? &in.fastObjectMask.cells : nullptr;
				return;
			}
			if (!in.grid.Valid() || in.width <= 0 || in.height <= 0)
				return;
			const int srcCW = in.grid.cellsW;
			const int srcCH = in.grid.cellsH;
			const size_t srcCells = in.grid.Cells();
			const int srcCellPx = QualityPattern::kBlockGridCellEdge;
			const bool sliceActiveCrop = (in.activeWidth > 0 && in.activeHeight > 0) &&
				(targetW == in.activeWidth && targetH == in.activeHeight) &&
				(in.activeWidth != in.width || in.activeHeight != in.height);
			const double offX = sliceActiveCrop && std::isfinite(in.cropOriginX) ? static_cast<double>(in.cropOriginX) : 0.0;
			const double offY = sliceActiveCrop && std::isfinite(in.cropOriginY) ? static_cast<double>(in.cropOriginY) : 0.0;
			const double sx = sliceActiveCrop ? 1.0 : (static_cast<double>(in.width) / static_cast<double>(targetW));
			const double sy = sliceActiveCrop ? 1.0 : (static_cast<double>(in.height) / static_cast<double>(targetH));
			const bool doFace = in.hasFaceMask && in.faceMask.cells.size() == srcCells;
			const bool doFocus = in.hasFocus && in.focusChange.cells.size() == srcCells;
			const bool doConf = in.hasFocus && in.inFocusConf.size() == srcCells;
			const bool doFast = in.hasFastObjectMask && in.fastObjectMask.cells.size() == srcCells;
			if (!doFace && !doFocus && !doConf && !doFast)
				return;
			if (doFace) out.faceMask.assign(dstCells, uint8_t(0));
			if (doFocus) out.focusChange.assign(dstCells, uint8_t(0));
			if (doConf) out.inFocusConf.assign(dstCells, 1.0);
			if (doFast) out.fastObjectMask.assign(dstCells, uint8_t(0));
			for (int tcy = 0; tcy < dstCH; ++tcy)
			{
				const double py0 = offY + static_cast<double>(tcy * cellPx) * sy;
				const double py1 = offY + static_cast<double>((std::min)(targetH, (tcy + 1) * cellPx)) * sy;
				const int scy0 = (std::max)(0, (std::min)(srcCH - 1, static_cast<int>(std::floor(py0 / srcCellPx))));
				const int scy1 = (std::max)(scy0, (std::min)(srcCH - 1, static_cast<int>(std::floor((std::max)(py0, py1 - 1e-4) / srcCellPx))));
				for (int tcx = 0; tcx < dstCW; ++tcx)
				{
					const double px0 = offX + static_cast<double>(tcx * cellPx) * sx;
					const double px1 = offX + static_cast<double>((std::min)(targetW, (tcx + 1) * cellPx)) * sx;
					const int scx0 = (std::max)(0, (std::min)(srcCW - 1, static_cast<int>(std::floor(px0 / srcCellPx))));
					const int scx1 = (std::max)(scx0, (std::min)(srcCW - 1, static_cast<int>(std::floor((std::max)(px0, px1 - 1e-4) / srcCellPx))));
					const size_t di = static_cast<size_t>(tcy) * static_cast<size_t>(dstCW) + static_cast<size_t>(tcx);
					for (int scy = scy0; scy <= scy1; ++scy)
					{
						for (int scx = scx0; scx <= scx1; ++scx)
						{
							const size_t si = static_cast<size_t>(scy) * static_cast<size_t>(srcCW) + static_cast<size_t>(scx);
							if (doFace && in.faceMask.cells[si] > out.faceMask[di])
								out.faceMask[di] = in.faceMask.cells[si];
							if (doFocus && in.focusChange.cells[si] > out.focusChange[di])
								out.focusChange[di] = in.focusChange.cells[si];
							if (doConf && in.inFocusConf[si] < out.inFocusConf[di])
								out.inFocusConf[di] = in.inFocusConf[si];
							if (doFast && in.fastObjectMask.cells[si] > out.fastObjectMask[di])
								out.fastObjectMask[di] = in.fastObjectMask.cells[si];
						}
					}
				}
			}
			if (doFace) out.facePtr = &out.faceMask;
			if (doFocus) out.focusChangePtr = &out.focusChange;
			if (doConf) out.inFocusConfPtr = &out.inFocusConf;
			if (doFast) out.fastObjPtr = &out.fastObjectMask;
		}

		void PopulateFrameInputForSeq(
			const TdHostConnection::Frame& f,
			uint64_t targetSeq,
			ITdSharedProducts* products,
			bool faceWanted,
			StandInRegistry* standIns,
			TdHostFrameInput& outInput,
			size_t* outFastObjCells,
			std::string* outFocusNote,
			std::string* outFaceNote,
			bool* outCodingValid,
			QualityPattern::View* outQpView,
			bool* outQpCausal)
		{
			using VpUnit::CodingEvidence::SummaryEntry;
			outInput = TdHostFrameInput();
			const int planeW = (f.sourceWidth > 0) ? f.sourceWidth : f.width;
			const int planeH = (f.sourceHeight > 0) ? f.sourceHeight : f.height;
			outInput.seq = targetSeq;
			outInput.width = planeW;
			outInput.height = planeH;
			outInput.sourceWidth = planeW;
			outInput.sourceHeight = planeH;
			outInput.activeWidth = f.width;
			outInput.activeHeight = f.height;
			outInput.cropOriginX = std::isfinite(f.cropOriginX) ? f.cropOriginX : 0.0f;
			outInput.cropOriginY = std::isfinite(f.cropOriginY) ? f.cropOriginY : 0.0f;
			outInput.grid = TdCellGrid::ForFrame(planeW, planeH);

			QualityPattern::Record rec;
			std::memset(&rec, 0, sizeof(rec));
			bool causal = false;
			const bool haveRec = products != nullptr && products->ReadP15(targetSeq, rec, causal);
			const QualityPattern::View view = QualityPattern::Read(haveRec ? &rec : nullptr, causal);
			outInput.role = FrameRoleInputFromView(view, standIns, haveRec ? &rec : nullptr);
			if (outQpView != nullptr) *outQpView = view;
			if (outQpCausal != nullptr) *outQpCausal = causal;

			SummaryEntry cur, prev1, prev2;
			const bool haveCur = products != nullptr && products->ReadP16(targetSeq, cur);
			const bool havePrev1 = haveCur && targetSeq >= 1u && products->ReadP16(targetSeq - 1u, prev1);
			const bool havePrev2 = haveCur && targetSeq >= 2u && products->ReadP16(targetSeq - 2u, prev2);
			const SharedCodingGridSource grid(haveCur ? &cur : nullptr, havePrev1 ? &prev1 : nullptr, havePrev2 ? &prev2 : nullptr);
			outInput.codingGrid = grid.Measure(nullptr, nullptr, nullptr, planeW, planeH, haveCur ? cur.sourceBits : 0, standIns);
			if (outCodingValid != nullptr) *outCodingValid = (haveCur && !cur.missing);
			const int effP16Bits = (haveCur && cur.sourceBits > 0) ? static_cast<int>(cur.sourceBits) : 10;
			const double forensicStep10 = haveRec ? static_cast<double>(rec.QuantStepCodes()) : 1.0;
			outInput.forensicStep10 = forensicStep10;
			outInput.p16SourceBits = (haveCur && cur.sourceBits > 0) ? static_cast<int>(cur.sourceBits) : 0;
			const double baseLsbStep = DepthScale(effP16Bits) * (std::max)(1.0, forensicStep10);
			if ((outInput.codingGrid.valid && outInput.codingGrid.stepMean > DepthScale(effP16Bits)) || forensicStep10 > 1.05)
			{
				outInput.hasStepPrior = true;
				outInput.estimatedStepDelta = (outInput.codingGrid.valid && outInput.codingGrid.stepMean > baseLsbStep)
					? outInput.codingGrid.stepMean : baseLsbStep;
				if (standIns != nullptr)
					standIns->Clear(StandInKind::StepPriorDefault);
			}
			else
			{
				outInput.hasStepPrior = false;
				outInput.estimatedStepDelta = 0.0;
			}

			std::vector<uint8_t> faceBytes;
			FaceMask::View faceView;
			bool faceGridResolved = false;
			if (faceWanted && products != nullptr && products->ReadFace(targetSeq, faceBytes))
			{
				faceView.data = faceBytes.data();
				faceView.bytes = faceBytes.size();
				int faceRasterW = 0;
				int faceRasterH = 0;
				(void)products->ReadFaceRaster(targetSeq, faceRasterW, faceRasterH);
				if (faceRasterW > 0 && faceRasterH > 0)
				{
					faceGridResolved = ResolveFaceGrid(faceBytes, faceRasterW, faceRasterH, f.width, f.height, faceView.grid);
				}
				else
				{
					if (f.sourceWidth > 0 && f.sourceHeight > 0)
						faceGridResolved = ResolveFaceGrid(faceBytes, 0, 0, f.sourceWidth, f.sourceHeight, faceView.grid);
					if (!faceGridResolved)
						faceGridResolved = ResolveFaceGrid(faceBytes, 0, 0, f.width, f.height, faceView.grid);
				}
			}
			const bool fullPlaneGrid = (f.sourceWidth > 0 && f.sourceHeight > 0);
			const bool activeCropOffset = (f.width > 0 && f.height > 0) &&
				(f.width != planeW || f.height != planeH ||
				 (std::isfinite(f.cropOriginX) && f.cropOriginX > 0.0f) ||
				 (std::isfinite(f.cropOriginY) && f.cropOriginY > 0.0f));
			FaceMaskCellsResult face;
			if (fullPlaneGrid && faceGridResolved && faceView.grid.width == planeW && faceView.grid.height == planeH)
			{
				face = FaceMaskCellsFrom(faceView, outInput.grid, faceWanted, standIns);
			}
			else if (fullPlaneGrid && faceGridResolved && activeCropOffset &&
			         faceView.grid.width == f.width && faceView.grid.height == f.height)
			{
				face = OffsetCropLocalFaceMaskToFullPlane(
					faceView, outInput.grid, faceWanted, standIns, f.cropOriginX, f.cropOriginY, f.width, f.height);
			}
			else
			{
				face = FaceMaskCellsFrom(faceView, outInput.grid, faceWanted, standIns,
					f.cropOriginX, f.cropOriginY, f.width, f.height, f.sourceWidth, f.sourceHeight);
			}
			outInput.hasFaceMask = face.produced;
			outInput.faceMask = face.mask;
			if (outFaceNote != nullptr) *outFaceNote = face.note;

			std::vector<uint8_t> focusBytes;
			const bool haveFocus = products != nullptr && planeW > 0 && planeH > 0 && products->ReadFocus(targetSeq, focusBytes);
			int focusRasterW = 0;
			int focusRasterH = 0;
			if (haveFocus)
				(void)products->ReadFocusRaster(targetSeq, focusRasterW, focusRasterH);
			const FocusMap::Geometry geometry = haveFocus
				? ResolveFocusGeometry(focusBytes.size(), focusRasterW, focusRasterH, f.sourceWidth, f.sourceHeight,
					faceGridResolved ? &faceView.grid : nullptr, f.width, f.height)
				: FocusMap::Geometry::Make((std::max)(planeW, 0), (std::max)(planeH, 0));
			FocusCellsResult focus;
			if (fullPlaneGrid && haveFocus && geometry.width == planeW && geometry.height == planeH)
			{
				focus = FocusCellsFrom(geometry, focusBytes.data(), focusBytes.size(), outInput.grid, standIns);
			}
			else if (fullPlaneGrid && haveFocus && activeCropOffset &&
			         geometry.width == f.width && geometry.height == f.height)
			{
				focus = OffsetCropLocalFocusToFullPlane(
					geometry, focusBytes.data(), focusBytes.size(), outInput.grid, standIns,
					f.cropOriginX, f.cropOriginY, f.width, f.height);
			}
			else
			{
				focus = FocusCellsFrom(geometry, haveFocus ? focusBytes.data() : nullptr, haveFocus ? focusBytes.size() : 0,
					outInput.grid, standIns, f.cropOriginX, f.cropOriginY, f.width, f.height, f.sourceWidth, f.sourceHeight);
			}
			outInput.hasFocus = focus.produced;
			outInput.focusChange = focus.focusChange;
			outInput.inFocusConf = focus.inFocusConf;
			if (outFocusNote != nullptr) *outFocusNote = focus.note;

			size_t fastObjProtectedCells = 0;
			if (f.fastObjects != nullptr && f.fastObjects->hasFrame && f.fastObjects->count > 0u &&
				f.fastObjects->frameIndex == targetSeq && outInput.grid.Valid())
			{
				const float cropX = (!fullPlaneGrid && std::isfinite(f.cropOriginX)) ? f.cropOriginX : 0.0f;
				const float cropY = (!fullPlaneGrid && std::isfinite(f.cropOriginY)) ? f.cropOriginY : 0.0f;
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
						foMask.cellsW = outInput.grid.cellsW;
						foMask.cellsH = outInput.grid.cellsH;
						foMask.cells.assign(outInput.grid.Cells(), uint8_t(0));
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
					const int cx1 = (std::min)(outInput.grid.cellsW - 1, static_cast<int>(std::floor((maxX - cropX) / cellPxX)));
					const int cy1 = (std::min)(outInput.grid.cellsH - 1, static_cast<int>(std::floor((maxY - cropY) / cellPxY)));
					for (int cy = cy0; cy <= cy1; ++cy)
					{
						const float py = cropY + (static_cast<float>(cy) + 0.5f) * cellPxY;
						for (int cx = cx0; cx <= cx1; ++cx)
						{
							const size_t idx = static_cast<size_t>(cy) * static_cast<size_t>(outInput.grid.cellsW) + static_cast<size_t>(cx);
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
					outInput.hasFastObjectMask = true;
					outInput.fastObjectMask = std::move(foMask);
					if (standIns != nullptr)
						standIns->Engage(StandInKind::FastObjectMaskActive, "fast objects: protecting moving ball cells");
				}
			}
			if (outFastObjCells != nullptr)
				*outFastObjCells = fastObjProtectedCells;
		}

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

	std::vector<uint8_t> RemapCellMaskToTargetGrid(
		const std::vector<uint8_t>& activeMask,
		const TdCellGrid& activeGrid,
		int activeWidth,
		int activeHeight,
		float cropOriginX,
		float cropOriginY,
		int targetCellsW,
		int targetCellsH,
		int targetCellPx,
		double factorX,
		double factorY)
	{
		if (targetCellsW <= 0 || targetCellsH <= 0)
			return {};
		const size_t nTarget = static_cast<size_t>(targetCellsW) * static_cast<size_t>(targetCellsH);
		std::vector<uint8_t> out(nTarget, uint8_t(0));
		if (!activeGrid.Valid() || activeMask.size() != activeGrid.Cells() ||
			activeWidth <= 0 || activeHeight <= 0 || targetCellPx <= 0)
		{
			return out;
		}
		const double fx = (std::isfinite(factorX) && factorX > 1e-4) ? factorX : 1.0;
		const double fy = (std::isfinite(factorY) && factorY > 1e-4) ? factorY : 1.0;
		const double cxOff = std::isfinite(cropOriginX) ? static_cast<double>(cropOriginX) : 0.0;
		const double cyOff = std::isfinite(cropOriginY) ? static_cast<double>(cropOriginY) : 0.0;
		const double srcCellPx = static_cast<double>(QualityPattern::kBlockGridCellEdge);
		const bool downscaleBox = (fx < 1.0 - 1e-4) || (fy < 1.0 - 1e-4);
		for (int ty = 0; ty < targetCellsH; ++ty)
		{
			for (int tx = 0; tx < targetCellsW; ++tx)
			{
				const size_t tIdx = static_cast<size_t>(ty) * static_cast<size_t>(targetCellsW) + static_cast<size_t>(tx);
				if (!downscaleBox)
				{
					const double actX = ((static_cast<double>(tx) + 0.5) * static_cast<double>(targetCellPx)) / fx - cxOff;
					const double actY = ((static_cast<double>(ty) + 0.5) * static_cast<double>(targetCellPx)) / fy - cyOff;
					if (actX < 0.0 || actX >= static_cast<double>(activeWidth) ||
						actY < 0.0 || actY >= static_cast<double>(activeHeight))
					{
						continue;
					}
					const int ax = (std::max)(0, (std::min)(activeGrid.cellsW - 1, static_cast<int>(std::floor(actX / srcCellPx))));
					const int ay = (std::max)(0, (std::min)(activeGrid.cellsH - 1, static_cast<int>(std::floor(actY / srcCellPx))));
					out[tIdx] = activeMask[static_cast<size_t>(ay) * static_cast<size_t>(activeGrid.cellsW) + static_cast<size_t>(ax)];
				}
				else
				{
					const double bx0 = (static_cast<double>(tx) * static_cast<double>(targetCellPx)) / fx - cxOff;
					const double bx1 = (static_cast<double>(tx + 1) * static_cast<double>(targetCellPx)) / fx - cxOff;
					const double by0 = (static_cast<double>(ty) * static_cast<double>(targetCellPx)) / fy - cyOff;
					const double by1 = (static_cast<double>(ty + 1) * static_cast<double>(targetCellPx)) / fy - cyOff;
					const double ix0 = (std::max)(0.0, bx0);
					const double ix1 = (std::min)(static_cast<double>(activeWidth), bx1);
					const double iy0 = (std::max)(0.0, by0);
					const double iy1 = (std::min)(static_cast<double>(activeHeight), by1);
					if (!(ix1 > ix0 && iy1 > iy0))
						continue;
					const int ax0 = (std::max)(0, (std::min)(activeGrid.cellsW - 1, static_cast<int>(std::floor(ix0 / srcCellPx))));
					const int ax1 = (std::max)(ax0, (std::min)(activeGrid.cellsW - 1, static_cast<int>(std::floor((ix1 - 1e-6) / srcCellPx))));
					const int ay0 = (std::max)(0, (std::min)(activeGrid.cellsH - 1, static_cast<int>(std::floor(iy0 / srcCellPx))));
					const int ay1 = (std::max)(ay0, (std::min)(activeGrid.cellsH - 1, static_cast<int>(std::floor((iy1 - 1e-6) / srcCellPx))));
					uint8_t mv = 0u;
					for (int ay = ay0; ay <= ay1; ++ay)
						for (int ax = ax0; ax <= ax1; ++ax)
							mv = (std::max)(mv, activeMask[static_cast<size_t>(ay) * static_cast<size_t>(activeGrid.cellsW) + static_cast<size_t>(ax)]);
					out[tIdx] = mv;
				}
			}
		}
		return out;
	}

	std::vector<double> RemapFocusConfToTargetGrid(
		const std::vector<double>& activeConf,
		const TdCellGrid& activeGrid,
		int activeWidth,
		int activeHeight,
		float cropOriginX,
		float cropOriginY,
		int targetCellsW,
		int targetCellsH,
		int targetCellPx,
		double factorX,
		double factorY)
	{
		if (targetCellsW <= 0 || targetCellsH <= 0)
			return {};
		const size_t nTarget = static_cast<size_t>(targetCellsW) * static_cast<size_t>(targetCellsH);
		std::vector<double> out(nTarget, 1.0);
		if (!activeGrid.Valid() || activeConf.size() != activeGrid.Cells() ||
			activeWidth <= 0 || activeHeight <= 0 || targetCellPx <= 0)
		{
			return out;
		}
		const double fx = (std::isfinite(factorX) && factorX > 1e-4) ? factorX : 1.0;
		const double fy = (std::isfinite(factorY) && factorY > 1e-4) ? factorY : 1.0;
		const double cxOff = std::isfinite(cropOriginX) ? static_cast<double>(cropOriginX) : 0.0;
		const double cyOff = std::isfinite(cropOriginY) ? static_cast<double>(cropOriginY) : 0.0;
		const double srcCellPx = static_cast<double>(QualityPattern::kBlockGridCellEdge);
		const bool downscaleBox = (fx < 1.0 - 1e-4) || (fy < 1.0 - 1e-4);
		for (int ty = 0; ty < targetCellsH; ++ty)
		{
			for (int tx = 0; tx < targetCellsW; ++tx)
			{
				const size_t tIdx = static_cast<size_t>(ty) * static_cast<size_t>(targetCellsW) + static_cast<size_t>(tx);
				if (!downscaleBox)
				{
					const double actX = ((static_cast<double>(tx) + 0.5) * static_cast<double>(targetCellPx)) / fx - cxOff;
					const double actY = ((static_cast<double>(ty) + 0.5) * static_cast<double>(targetCellPx)) / fy - cyOff;
					if (actX < 0.0 || actX >= static_cast<double>(activeWidth) ||
						actY < 0.0 || actY >= static_cast<double>(activeHeight))
					{
						continue;
					}
					const int ax = (std::max)(0, (std::min)(activeGrid.cellsW - 1, static_cast<int>(std::floor(actX / srcCellPx))));
					const int ay = (std::max)(0, (std::min)(activeGrid.cellsH - 1, static_cast<int>(std::floor(actY / srcCellPx))));
					const double cv = activeConf[static_cast<size_t>(ay) * static_cast<size_t>(activeGrid.cellsW) + static_cast<size_t>(ax)];
					out[tIdx] = std::isfinite(cv) ? cv : 1.0;
				}
				else
				{
					const double bx0 = (static_cast<double>(tx) * static_cast<double>(targetCellPx)) / fx - cxOff;
					const double bx1 = (static_cast<double>(tx + 1) * static_cast<double>(targetCellPx)) / fx - cxOff;
					const double by0 = (static_cast<double>(ty) * static_cast<double>(targetCellPx)) / fy - cyOff;
					const double by1 = (static_cast<double>(ty + 1) * static_cast<double>(targetCellPx)) / fy - cyOff;
					const double ix0 = (std::max)(0.0, bx0);
					const double ix1 = (std::min)(static_cast<double>(activeWidth), bx1);
					const double iy0 = (std::max)(0.0, by0);
					const double iy1 = (std::min)(static_cast<double>(activeHeight), by1);
					if (!(ix1 > ix0 && iy1 > iy0))
						continue;
					const int ax0 = (std::max)(0, (std::min)(activeGrid.cellsW - 1, static_cast<int>(std::floor(ix0 / srcCellPx))));
					const int ax1 = (std::max)(ax0, (std::min)(activeGrid.cellsW - 1, static_cast<int>(std::floor((ix1 - 1e-6) / srcCellPx))));
					const int ay0 = (std::max)(0, (std::min)(activeGrid.cellsH - 1, static_cast<int>(std::floor(iy0 / srcCellPx))));
					const int ay1 = (std::max)(ay0, (std::min)(activeGrid.cellsH - 1, static_cast<int>(std::floor((iy1 - 1e-6) / srcCellPx))));
					double minConf = 1.0;
					for (int ay = ay0; ay <= ay1; ++ay)
					{
						for (int ax = ax0; ax <= ax1; ++ax)
						{
							const double cv = activeConf[static_cast<size_t>(ay) * static_cast<size_t>(activeGrid.cellsW) + static_cast<size_t>(ax)];
							if (std::isfinite(cv))
								minConf = (std::min)(minConf, cv);
						}
					}
					out[tIdx] = minConf;
				}
			}
		}
		return out;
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
			pl_tex srcTex = nullptr;  // source luma texture identity guard (prevents phase/main aliasing)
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

		static constexpr size_t kCodeRingSlots = static_cast<size_t>(Gpu::TdV2GpuEngine::kBandRingSlots);
		std::array<CodeRingSlot, kCodeRingSlots> codeRing{};
		uint64_t codeRingTick = 0;
		std::array<uint64_t, 3> protectedCodeSeqs = {
			Gpu::kInvalidBandRingSeq, Gpu::kInvalidBandRingSeq, Gpu::kInvalidBandRingSeq
		};
		void SetProtectedCodeSeqs(uint64_t s0, uint64_t s1, uint64_t s2 = Gpu::kInvalidBandRingSeq)
		{
			protectedCodeSeqs[0] = s0;
			protectedCodeSeqs[1] = s1;
			protectedCodeSeqs[2] = s2;
		}
		std::array<ChromaHistSlot, 2> chromaHist{};
		int chromaHistWrite = 0;

		pl_tex motionVecAtlasTex = nullptr;   // 3*cw x ch RGBA32F
		pl_tex motionMetaAtlasTex = nullptr;  // 3*cw x ch RGBA32F
		pl_tex prevCpuVecTex = nullptr;       // cw x ch RGBA32F (CPU CellMotionField upload fallback)
		pl_tex nextCpuVecTex = nullptr;       // cw x ch RGBA32F (CPU CellMotionField upload fallback)
		pl_tex dummyFieldTex = nullptr;       // 1x1 RGBA32F
		pl_tex recYScratchTex = nullptr;      // w x h R32F (used when P10 clean split separates recY from cleanY)
		pl_tex outYCodeTex = nullptr;         // w x h R32F (luma engine / late-carry code output)
		pl_tex tdDeltaTex = nullptr;          // w x h RG32F (luma engine signed delta output for H4 snapshot)
		pl_tex curUvCodeTex = nullptr;        // cw x ch RG32F (unpacked received chroma codes)
		pl_tex cleanUvCodeTex = nullptr;      // cw x ch RG32F (unpacked P10c clean chroma codes)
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
		bool reservedOmitChroma = false;
		bool vramDeclared = false;
		bool arenaExtraDeclared = false;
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
			protectedCodeSeqs = { Gpu::kInvalidBandRingSeq, Gpu::kInvalidBandRingSeq, Gpu::kInvalidBandRingSeq };
			for (CodeRingSlot& s : codeRing)
			{
				s.valid = false;
				s.seq = Gpu::kInvalidBandRingSeq;
				s.hasClean = false;
				s.srcTex = nullptr;
			}
			for (ChromaHistSlot& cs : chromaHist)
			{
				cs.valid = false;
				cs.seq = Gpu::kInvalidBandRingSeq;
			}
			sliceWork.ClearPendingWork();
		}

		static uint64_t EstimatedLumaBridgePersistentBytes(int w, int h, int cellPx)
		{
			if (w <= 0 || h <= 0)
				return 0;
			const int effCell = (cellPx > 0) ? cellPx : kCanonicalBlockPx;
			const uint64_t px = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
			const uint64_t mCells = static_cast<uint64_t>((w + effCell - 1) / effCell) *
				static_cast<uint64_t>((h + effCell - 1) / effCell);
			return (static_cast<uint64_t>(kCodeRingSlots) + 2u) * px * 4u +
				px * 8u +
				(12u * mCells + 1u) * 16u +
				3u * px * 4u;
		}

		static uint64_t EstimatedChromaBridgePersistentBytes(int cw, int ch)
		{
			if (cw <= 0 || ch <= 0)
				return 0;
			const uint64_t cpx = static_cast<uint64_t>(cw) * static_cast<uint64_t>(ch);
			return 5u * cpx * 8u + cpx * 16u + 3u * cpx * 8u;
		}

		static void ComputeHostVramStepEstimates(
			int w, int h, int cw, int ch,
			DeliveredChromaFormat delivFmt, ChromaSubsampling codedSub,
			const Config& cfg,
			uint64_t& outLumaBytes, uint64_t& outChromaBytes, uint64_t& outLateCarryBytes)
		{
			const uint64_t lumaEng = Gpu::TdV2GpuEngine::EstimatedPersistentVramBytes(
				w, h, cfg.cellPx, Gpu::Detail::BandStoragePreset(cfg), false, true, false,
				cfg.enableTwoFrameSameRoleStatsPool, cfg.enableAnchoredCarry, cfg.chromaReuseLumaWeights,
				cfg.enableRegionTailoring || cfg.enableRegionDeband, cfg.enableBandRingCache, ShouldUseNorm16Bands(cfg),
				false, cfg.enableAsymmetricBlindC, cfg.enableFocusMapBokehGate);
			outLumaBytes = lumaEng + EstimatedLumaBridgePersistentBytes(w, h, cfg.cellPx);
			outChromaBytes = (cw > 0 && ch > 0)
				? (Gpu::TdV2GpuEngine::EstimatedChromaVramBytesFor(w, h, delivFmt, codedSub) +
				   EstimatedChromaBridgePersistentBytes(cw, ch))
				: 0u;
			outLateCarryBytes = Gpu::TdV2GpuLateCarryController::EstimatedPersistentVramBytes(w, h, cfg.cellPx);
		}

		static VpSkeleton::VramUser MakeHostVramUser(
			int w, int h, int cw, int ch,
			DeliveredChromaFormat delivFmt, ChromaSubsampling codedSub,
			const Config& cfg,
			uint64_t* outLumaBytes = nullptr,
			uint64_t* outChromaBytes = nullptr,
			uint64_t* outLateCarryBytes = nullptr)
		{
			uint64_t lumaBytes = 0, chromaBytes = 0, lcBytes = 0;
			ComputeHostVramStepEstimates(w, h, cw, ch, delivFmt, codedSub, cfg, lumaBytes, chromaBytes, lcBytes);
			if (outLumaBytes != nullptr) *outLumaBytes = lumaBytes;
			if (outChromaBytes != nullptr) *outChromaBytes = chromaBytes;
			if (outLateCarryBytes != nullptr) *outLateCarryBytes = lcBytes;
			VpSkeleton::VramUser u;
			u.id = VpSkeleton::kUserTemporalDetail;
			u.name = VpSkeleton::VramUserName(VpSkeleton::kUserTemporalDetail);
			u.tier = VpSkeleton::Tier::T1;
			u.shedOrder = 0;
			u.lossless = false;
			Gpu::Detail::AppendTdVramShedLevels(u, lumaBytes, chromaBytes, lcBytes);
			return u;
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
			total += VpSkeleton::TexBytesOf(prevCpuVecTex);
			total += VpSkeleton::TexBytesOf(nextCpuVecTex);
			total += VpSkeleton::TexBytesOf(dummyFieldTex);
			total += VpSkeleton::TexBytesOf(recYScratchTex);
			total += VpSkeleton::TexBytesOf(outYCodeTex);
			total += VpSkeleton::TexBytesOf(tdDeltaTex);
			total += VpSkeleton::TexBytesOf(curUvCodeTex);
			total += VpSkeleton::TexBytesOf(cleanUvCodeTex);
			total += VpSkeleton::TexBytesOf(codedDeltaTex);
			total += VpSkeleton::TexBytesOf(outDelivUvTex);
			for (int s = 0; s < 3; ++s)
				for (int p = 0; p < 3; ++p)
					total += VpSkeleton::TexBytesOf(outPlanes[s][p]);
			for (const VpvGpu::ParamSsboPool::Slot& s : bridgeSsboPool.slots)
			{
				if (s.buf != nullptr)
					total += s.buf->params.size;
			}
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

		void WithdrawScratchArenaExtra(const void* vramOwner)
		{
			if (arenaExtraDeclared && vramOwner != nullptr)
			{
				VpSkeleton::VramUsers::Instance().Release(vramOwner, VpSkeleton::kUserScratchArenaExtra);
				arenaExtraDeclared = false;
			}
		}

		void DeclareScratchArenaExtra(const void* vramOwner)
		{
			if (vramOwner == nullptr)
				return;
			const uint64_t arenaBytes = arena.ReservedBytes();
			if (arenaBytes == 0u)
			{
				WithdrawScratchArenaExtra(vramOwner);
				return;
			}
			VpSkeleton::VramUser extra;
			extra.id = VpSkeleton::kUserScratchArenaExtra;
			extra.name = "scratch arena (optional temporaries)";
			extra.tier = VpSkeleton::Tier::T1;
			extra.shedOrder = 0;
			extra.lossless = false;
			extra.levels.push_back(arenaBytes);
			extra.levelText.push_back(nullptr);
			extra.levels.push_back(0u);
			extra.levelText.push_back("TD scratch arena shed");
			VpSkeleton::VramUsers::Instance().MarkActive(vramOwner, VpSkeleton::kUserScratchArenaExtra, true);
			VpSkeleton::VramUsers::Instance().Declare(vramOwner, extra, arenaBytes);
			arenaExtraDeclared = true;
		}

		void ReleaseChromaGpu(pl_gpu gpu)
		{
			const bool canDestroy = (gpu != nullptr) && (ownerGpu == nullptr || ownerGpu == gpu);
			if (canDestroy)
			{
				chromaEngine.Release(gpu);
				for (ChromaHistSlot& cs : chromaHist)
				{
					if (cs.uvTex != nullptr) pl_tex_destroy(gpu, &cs.uvTex);
					cs = ChromaHistSlot{};
				}
				if (curUvCodeTex != nullptr) pl_tex_destroy(gpu, &curUvCodeTex);
				if (cleanUvCodeTex != nullptr) pl_tex_destroy(gpu, &cleanUvCodeTex);
				if (codedDeltaTex != nullptr) pl_tex_destroy(gpu, &codedDeltaTex);
				if (outDelivUvTex != nullptr) pl_tex_destroy(gpu, &outDelivUvTex);
				for (int s = 0; s < 3; ++s)
				{
					for (int p = 1; p < 3; ++p)
					{
						if (outPlanes[s][p] != nullptr)
							pl_tex_destroy(gpu, &outPlanes[s][p]);
					}
				}
			}
			else
			{
				chromaEngine.Release(nullptr);
				for (ChromaHistSlot& cs : chromaHist)
					cs = ChromaHistSlot{};
				curUvCodeTex = nullptr;
				cleanUvCodeTex = nullptr;
				codedDeltaTex = nullptr;
				outDelivUvTex = nullptr;
				for (int s = 0; s < 3; ++s)
					for (int p = 1; p < 3; ++p)
						outPlanes[s][p] = nullptr;
			}
			reservedCW = 0;
			reservedCH = 0;
			reservedOmitChroma = false;
		}

		void ReleaseGpuTextures(pl_gpu gpu, const void* vramOwner)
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
				if (prevCpuVecTex != nullptr) pl_tex_destroy(gpu, &prevCpuVecTex);
				if (nextCpuVecTex != nullptr) pl_tex_destroy(gpu, &nextCpuVecTex);
				if (dummyFieldTex != nullptr) pl_tex_destroy(gpu, &dummyFieldTex);
				if (recYScratchTex != nullptr) pl_tex_destroy(gpu, &recYScratchTex);
				if (outYCodeTex != nullptr) pl_tex_destroy(gpu, &outYCodeTex);
				if (tdDeltaTex != nullptr) pl_tex_destroy(gpu, &tdDeltaTex);
				if (curUvCodeTex != nullptr) pl_tex_destroy(gpu, &curUvCodeTex);
				if (cleanUvCodeTex != nullptr) pl_tex_destroy(gpu, &cleanUvCodeTex);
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
				prevCpuVecTex = nullptr;
				nextCpuVecTex = nullptr;
				dummyFieldTex = nullptr;
				recYScratchTex = nullptr;
				outYCodeTex = nullptr;
				tdDeltaTex = nullptr;
				curUvCodeTex = nullptr;
				cleanUvCodeTex = nullptr;
				codedDeltaTex = nullptr;
				outDelivUvTex = nullptr;
				wrappedFoMaskTex = nullptr;
				wrappedFoMaskSrc = nullptr;
				for (int s = 0; s < 3; ++s)
					for (int p = 0; p < 3; ++p)
						outPlanes[s][p] = nullptr;
				bridgeSsboPool.Forget();
			}
			reservedW = 0;
			reservedH = 0;
			reservedCW = 0;
			reservedCH = 0;
			reservedOmitChroma = false;
			lastDispatches = 0;
			lastBandRingHits = 0;
			lastBandRingMisses = 0;
			lastActiveRefs = 0;
			lastLateCarryApplied = false;
			protectedCodeSeqs = { Gpu::kInvalidBandRingSeq, Gpu::kInvalidBandRingSeq, Gpu::kInvalidBandRingSeq };
			WithdrawScratchArenaExtra(vramOwner);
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

		pl_tex UploadCpuMotionField(pl_gpu gpu, pl_fmt fmtRGBA32, pl_tex& ioTex, const CellMotionField* mf)
		{
			if (gpu == nullptr || fmtRGBA32 == nullptr || mf == nullptr || mf->cellsW <= 0 || mf->cellsH <= 0 ||
				!mf->IsWellFormed(mf->cellsW, mf->cellsH))
			{
				return nullptr;
			}
			if (!Gpu::Detail::EnsureTex(gpu, ioTex, mf->cellsW, mf->cellsH, fmtRGBA32, true, false, true, false))
				return nullptr;
			const size_t n = static_cast<size_t>(mf->cellsW) * static_cast<size_t>(mf->cellsH);
			std::vector<float> buf(n * 4u, 0.0f);
			for (size_t i = 0; i < n; ++i)
			{
				if (mf->valid[i] == 0u || !std::isfinite(mf->vx[i]) || !std::isfinite(mf->vy[i]))
					continue;
				const double conf = (mf->confidence.size() == n && std::isfinite(mf->confidence[i]))
					? (std::max)(0.06, (std::min)(1.0, mf->confidence[i]))
					: 1.0;
				buf[i * 4u + 0u] = static_cast<float>(mf->vx[i]);
				buf[i * 4u + 1u] = static_cast<float>(mf->vy[i]);
				buf[i * 4u + 2u] = static_cast<float>(conf);
				buf[i * 4u + 3u] = 0.0f;
			}
			if (!Gpu::Detail::UploadFloats(gpu, ioTex, buf.data()))
				return nullptr;
			return ioTex;
		}

		void ReleaseAll(pl_gpu gpu, const void* vramOwner)
		{
			ReleaseGpuTextures(gpu, vramOwner);
			arenaBackend.gpu = nullptr;
			ownerGpu = nullptr;
			if (vramDeclared && vramOwner != nullptr)
			{
				VpSkeleton::VramUsers::Instance().Release(vramOwner, VpSkeleton::kUserTemporalDetail);
				vramDeclared = false;
			}
		}

		void EnsureDeviceMatch(pl_gpu gpu, const void* vramOwner)
		{
			if (ownerGpu != nullptr && ownerGpu != gpu)
				ReleaseAll(nullptr, vramOwner);
			ownerGpu = gpu;
			arenaBackend.gpu = gpu;
		}

		bool EnsureArenaReserved(pl_gpu gpu, int w, int h, int cw, int ch,
			DeliveredChromaFormat delivFmt, ChromaSubsampling codedSub, const Config& cfg,
			const void* vramOwner = nullptr, bool omitChromaForTest = false)
		{
			const bool norm16 = ShouldUseNorm16Bands(cfg);
			if (reservedW == w && reservedH == h && reservedCW == cw && reservedCH == ch &&
				reservedPreset == cfg.preset && reservedNorm16 == norm16 &&
				reservedOmitChroma == omitChromaForTest && arena.ReservedBytes() > 0u)
			{
				DeclareScratchArenaExtra(vramOwner);
				return true;
			}
			std::vector<VpSkeleton::ArenaRequest> allReqs =
				Gpu::TdV2GpuEngine::ArenaRequestsForConfig(gpu, w, h, cfg);
			if (cw > 0 && ch > 0 && !omitChromaForTest)
			{
				const std::vector<VpSkeleton::ArenaRequest> chromaReqs =
					Gpu::TdV2ChromaGpuEngine::ArenaRequestsForConfig(
						gpu, w, h, codedSub, delivFmt, cfg, ChromaGridStatus::Identified);
				allReqs.insert(allReqs.end(), chromaReqs.begin(), chromaReqs.end());
			}
			if (!arena.Reserve(VpSkeleton::PlanArena(allReqs, VpSkeleton::Tier::T2)))
			{
				DeclareScratchArenaExtra(vramOwner);
				return false;
			}
			reservedW = w;
			reservedH = h;
			reservedCW = cw;
			reservedCH = ch;
			reservedPreset = cfg.preset;
			reservedNorm16 = norm16;
			reservedOmitChroma = omitChromaForTest;
			DeclareScratchArenaExtra(vramOwner);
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
			int& ioDispatches,
			bool allowRingCache = true)
		{
			outHasClean = false;
			if (!gpu || !dispatch || !srcYTex || srcYTex->params.w <= 0 || srcYTex->params.h <= 0 || !(codeUnit > 0.0))
				return nullptr;
			const int w = srcYTex->params.w;
			const int h = srcYTex->params.h;

			// SEAM-01: Per-picture phase passes unpack directly into recYOutScratch without reading or overwriting codeRing.
			if (!allowRingCache)
			{
				if (recYOutScratch == nullptr)
				{
					const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
					if (!fmtR32 || !Gpu::Detail::EnsureTex(gpu, recYScratchTex, w, h, fmtR32, true, true, false, false))
						return nullptr;
					recYOutScratch = recYScratchTex;
				}
				const std::string hdr = VpvGpu::DefineInt("TD_BR_W", w) + VpvGpu::DefineInt("TD_BR_H", h);
				pl_shader_desc descs[2] = {
					VpvGpu::Sampled("src_plane", srcYTex),
					VpvGpu::Storage("out_rec_y", recYOutScratch)
				};
				float uCu = static_cast<float>(codeUnit);
				pl_shader_var vars[1] = { VpvGpu::Var("u_code_unit", &uCu) };
				if (!VpvGpu::PassWithParamSsboOverflow(
					gpu, dispatch, bridgeSsboPool, "td_stage4_unpack_luma_codes", hdr, kShaderUnpackLumaCodesBody,
					descs, 2, vars, 1,
					Gpu::Detail::GroupsFor(w, 16), Gpu::Detail::GroupsFor(h, 16), 0, 16, 16))
				{
					return nullptr;
				}
				++ioDispatches;
				outHasClean = false;
				return recYOutScratch;
			}

			const bool wantClean = (p10Frame != nullptr && recYOutScratch != nullptr);
			int sameSeqPick = -1;
			for (size_t i = 0; i < codeRing.size(); ++i)
			{
				CodeRingSlot& s = codeRing[i];
				if (s.valid && s.seq == seq)
				{
					if (s.srcTex == srcYTex && s.w == w && s.h == h &&
					    s.sourceBits == sourceBits && s.codeTex != nullptr)
					{
						sameSeqPick = static_cast<int>(i);
						if (!wantClean || s.hasClean)
						{
							s.tick = ++codeRingTick;
							outHasClean = s.hasClean;
							if (recYOutScratch == nullptr)
								return s.codeTex;
						}
						break;
					}
					if (sameSeqPick < 0)
						sameSeqPick = static_cast<int>(i);
				}
			}

			auto isProtectedSeq = [&](uint64_t candSeq) -> bool
			{
				if (candSeq == Gpu::kInvalidBandRingSeq || candSeq == seq)
					return false;
				for (uint64_t ps : protectedCodeSeqs)
				{
					if (ps != Gpu::kInvalidBandRingSeq && ps == candSeq)
						return true;
				}
				return false;
			};

			int pick = sameSeqPick;
			if (pick < 0)
			{
				uint64_t oldestUnprot = UINT64_MAX;
				int pickUnprot = -1;
				uint64_t oldestAny = UINT64_MAX;
				int pickAny = 0;
				for (size_t i = 0; i < codeRing.size(); ++i)
				{
					if (!codeRing[i].valid)
					{
						pickUnprot = static_cast<int>(i);
						break;
					}
					if (codeRing[i].tick < oldestAny)
					{
						oldestAny = codeRing[i].tick;
						pickAny = static_cast<int>(i);
					}
					if (!isProtectedSeq(codeRing[i].seq) && codeRing[i].tick < oldestUnprot)
					{
						oldestUnprot = codeRing[i].tick;
						pickUnprot = static_cast<int>(i);
					}
				}
				pick = (pickUnprot >= 0) ? pickUnprot : pickAny;
			}

			const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
			if (!fmtR32)
				return nullptr;
			CodeRingSlot& slot = codeRing[static_cast<size_t>(pick)];
			const bool sameContent = slot.valid && slot.seq == seq && slot.srcTex == srcYTex &&
				slot.w == w && slot.h == h && slot.sourceBits == sourceBits && slot.hasClean == wantClean;
			if (!sameContent)
			{
				if (slot.valid && slot.seq != Gpu::kInvalidBandRingSeq)
					lumaEngine.InvalidateBandRingSeq(slot.seq);
				lumaEngine.InvalidateBandRingSeq(seq);
				if (slot.codeTex != nullptr)
					lumaEngine.InvalidateBandRingTex(slot.codeTex);
			}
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
				slot.srcTex = nullptr;
				return nullptr;
			}
			++ioDispatches;
			slot.valid = true;
			slot.seq = seq;
			slot.w = w;
			slot.h = h;
			slot.sourceBits = sourceBits;
			slot.hasClean = (p10Frame != nullptr && recYOutScratch != nullptr);
			slot.srcTex = srcYTex;
			slot.tick = ++codeRingTick;
			outHasClean = slot.hasClean;
			return slot.codeTex;
		}
	};

	TdHostConnection::TdHostConnection() = default;

	TdHostConnection::~TdHostConnection()
	{
		if (retiredGpu_)
		{
			retiredGpu_->ReleaseAll(nullptr, nullptr);
			retiredGpu_.reset();
		}
		if (gpu_)
		{
			// Never dereference ownerGpu in destructor (SCO-S-3: device may already be destroyed).
			gpu_->ReleaseAll(nullptr, this);
			gpu_.reset();
		}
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

	bool TdHostConnection::HasTemporalDetailSlotOff(const VpvRenderer::Fields* settings)
	{
		if (settings == nullptr || settings->pipelineSlotsOff.empty())
			return false;
		const std::string& list = settings->pipelineSlotsOff;
		const char* const slotName = "repair.temporal_detail";
		const size_t wantLen = std::strlen(slotName);
		size_t i = 0;
		while (i < list.size())
		{
			while (i < list.size() && (list[i] == ',' || list[i] == ' ' || list[i] == ';' || list[i] == '\t'))
				++i;
			const size_t start = i;
			while (i < list.size() && list[i] != ',' && list[i] != ' ' && list[i] != ';' && list[i] != '\t')
				++i;
			if (i - start == wantLen && list.compare(start, wantLen, slotName) == 0)
				return true;
		}
		return false;
	}

	bool TdHostConnection::TryBindCachedMainOutput(uint64_t seq, pl_frame& ioFrame) const
	{
		if (!hasMainHistorySeq_ || lastMainHistorySeq_ != seq || !gpu_ || ioFrame.num_planes <= 0)
			return false;
		pl_tex yOut = gpu_->outPlanes[0][0];
		pl_tex yIn = ioFrame.planes[0].texture;
		if (yOut == nullptr || yIn == nullptr || yOut->params.w != yIn->params.w || yOut->params.h != yIn->params.h)
			return false;
		ioFrame.planes[0].texture = yOut;
		if (lastMainOutPlanes_ >= ioFrame.num_planes)
		{
			for (int p = 1; p < ioFrame.num_planes && p < 3; ++p)
			{
				if (gpu_->outPlanes[0][p] != nullptr)
					ioFrame.planes[p].texture = gpu_->outPlanes[0][p];
			}
		}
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

	uint8_t TdHostConnection::DeclaredFullTierForMode() const noexcept
	{
		if (!active_.load(std::memory_order_relaxed) || mode_ == Mode::Off)
			return 0u;
		if (mode_ == Mode::On)
			return static_cast<uint8_t>(TdTier::Full);
		return (horizonLadder_.ActiveLeadE() > 0) ? static_cast<uint8_t>(TdTier::Full) : 0u;
	}

	TdTier TdHostConnection::ResolveEffectiveOverloadTier(
		Vpv::Skeleton::IExternalDemand* demand,
		uint8_t fullTier)
	{
		if (fullTier == 0u)
		{
			effectiveTier_ = TdTier::Full;
			standIns_.Clear(StandInKind::TierSteppedDown);
			return effectiveTier_;
		}
		const uint8_t cappedFull = (std::min<uint8_t>)(fullTier, static_cast<uint8_t>(TdTier::Full));
		TdTier effective = static_cast<TdTier>(cappedFull);
		const VpSkeleton::OverloadState* ov = (demand != nullptr && declaredHost_ != nullptr)
			? demand->OverloadStateOf(declaredHost_)
			: nullptr;
		if (ov != nullptr)
		{
			if (ov->step == VpSkeleton::OverloadStep::FeatureOff)
			{
				effective = TdTier::OffBudget;
			}
			else if (static_cast<uint8_t>(ov->step) >= static_cast<uint8_t>(VpSkeleton::OverloadStep::TdStepDown) ||
				(ov->tdTier > 0u && ov->tdTier < cappedFull))
			{
				const uint8_t clamped = (std::min<uint8_t>)(ov->tdTier, cappedFull);
				effective = static_cast<TdTier>(clamped);
			}
		}
		effectiveTier_ = effective;
		if (effective != TdTier::Full)
			standIns_.Engage(StandInKind::TierSteppedDown, TdTierName(effective));
		else
			standIns_.Clear(StandInKind::TierSteppedDown);
		return effective;
	}

	void TdHostConnection::Withdraw()
	{
		UnregisterSpareWork();
		lastDeclaredSliceMs_ = 0.0;
		if (declaredHost_ == nullptr)
			return;
		if (Vpv::Skeleton::IExternalDemand* demand = demandInjected_ ? declaredDemand_ : Vpv::Skeleton::Demand())
		{
			demand->SetTdDeclaredSliceMs(declaredHost_, 0.0, 0u);
			demand->ClearExternalDemand(declaredHost_, this);
		}
		declaredHost_ = nullptr;
		declaredDemand_ = nullptr;
		declaredProducts_ = nullptr;
		faceDeclared_ = false;
		aheadDeclared_ = 0;
		declaredErasures_ = 0;
	}

	void TdHostConnection::ReleaseGpu(pl_gpu gpu)
	{
		if (gpu != nullptr && retiredGpu_)
		{
			retiredGpu_->ReleaseAll(gpu, nullptr);
			retiredGpu_.reset();
		}
		if (gpu_)
		{
			if (gpu == nullptr && gpu_->ownerGpu != nullptr && gpu_->HoldsAnyGpu())
			{
				gpu_->UnbindSpare();
				gpu_->WithdrawScratchArenaExtra(this);
				if (gpu_->vramDeclared)
				{
					VpSkeleton::VramUsers::Instance().Release(this, VpSkeleton::kUserTemporalDetail);
					gpu_->vramDeclared = false;
				}
				if (retiredGpu_)
					retiredGpu_->ReleaseAll(nullptr, nullptr);
				retiredGpu_ = std::move(gpu_);
			}
			else
			{
				gpu_->ReleaseAll(gpu, this);
				gpu_.reset();
			}
		}
		else
		{
			VpSkeleton::VramUsers::Instance().Release(this, VpSkeleton::kUserTemporalDetail);
			VpSkeleton::VramUsers::Instance().Release(this, VpSkeleton::kUserScratchArenaExtra);
		}
		hasMainHistorySeq_ = false;
		lastMainHistorySeq_ = 0;
		lastMainOutPlanes_ = 0;
	}

	void TdHostConnection::ForgetHistory()
	{
		if (gpu_)
			gpu_->ForgetHistory(gpu_->ownerGpu);
		liveSpareShortfall_ = false;
		liveFarthestMissing_ = false;
		hasMainHistorySeq_ = false;
		lastMainHistorySeq_ = 0;
		lastMainOutPlanes_ = 0;
	}

	void TdHostConnection::Release(pl_gpu gpu)
	{
		omitChromaArenaForTest_ = false;
		ReleaseGpu(gpu);
		if (!active_.load() && declaredHost_ == nullptr)
			return;
		Withdraw();
		const bool wasActive = active_.exchange(false);
		mode_ = Mode::Off;
		effectiveTier_ = TdTier::Full;
		lastDeclaredSliceMs_ = 0.0;
		usableLeadE_ = 0;
		horizonInitialized_ = false;
		lastConfiguredTargetLeadE_ = -1;
		horizonDecision_ = HorizonDecision{};
		liveSpareShortfall_ = false;
		liveFarthestMissing_ = false;
		productStatusTail_.clear();
		livePictureSummary_.clear();
		aheadBoundBy_.clear();
		lastRebaseFactorX_ = 1.0;
		lastRebaseFactorY_ = 1.0;
		rebaseActive_ = false;
		lastRebaseScaled_ = false;
		lastDeliveredW_ = 0;
		lastDeliveredH_ = 0;
		lastSourceW_ = 0;
		lastSourceH_ = 0;
		lastCropOriginX_ = 0.0f;
		lastCropOriginY_ = 0.0f;
		lastFaceWanted_ = false;
		lastPrevCpuMotion_ = nullptr;
		lastNextCpuMotion_ = nullptr;
		declaredProducts_ = nullptr;
		lastProductInputs_ = LiveTdProductInputs{};
		input_ = TdHostFrameInput();
		lastFoMaskD3dTex_ = nullptr;
		hasMainHistorySeq_ = false;
		lastMainHistorySeq_ = 0;
		lastMainOutPlanes_ = 0;
		snapshot_ = LiveTdProductSnapshot();
		standIns_.Reset();
		status_.clear();
		PublishStatus();
		if (wasActive)
			TdProducts::RemoveRequestingHost();
	}

	void TdHostConnection::OnSettingsApplied(const VpvRenderer::Fields* settings, bool originalPathway, pl_gpu gpu)
	{
		if (!active_.load(std::memory_order_acquire) && declaredHost_ == nullptr && !gpu_ && !retiredGpu_)
			return;
		const TdV2RuntimeSettings rs = settings != nullptr ? VpvTdV2Settings::ToTdV2RuntimeSettings(*settings) : TdV2RuntimeSettings();
		const Config config = BuildTdV2Config(rs, originalPathway);
		const TdDependencyActivation dep = ResolveTdDependencies(rs, originalPathway, true);
		if (settings == nullptr || HasTemporalDetailSlotOff(settings) || config.mode == Mode::Off || !dep.enableAnalysisLane ||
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
		auto mixDouble = [&](double d)
		{
			uint64_t bits = 0;
			std::memcpy(&bits, &d, sizeof(bits));
			mix(bits);
		};
		mix(static_cast<uint64_t>(mode_));
		mix(static_cast<uint64_t>(picturePassConnected_ ? 1u : 0u));
		mix(static_cast<uint64_t>(horizonDecision_.level));
		mix(static_cast<uint64_t>(horizonDecision_.activeLeadE));
		mix(static_cast<uint64_t>(horizonDecision_.backwardOnly ? 1u : 0u));
		mix(input_.seq);
		mix(static_cast<uint64_t>(lastConfig_.preset));
		mix(static_cast<uint64_t>(lastConfig_.residualMode));
		mix(static_cast<uint64_t>(lastConfig_.estimator));
		mix(static_cast<uint64_t>(lastConfig_.solverMode));
		mix(static_cast<uint64_t>(lastConfig_.qualitySignalMode));
		mix(static_cast<uint64_t>(lastConfig_.bokehMode));
		mix(static_cast<uint64_t>(lastConfig_.cellPx));
		mix(static_cast<uint64_t>(lastConfig_.sourceBits));
		mixDouble(lastConfig_.pixelBoundKappa);
		mixDouble(lastConfig_.bokehMatchDelta);
		mixDouble(lastConfig_.hBandTopSigma);
		mixDouble(lastRebaseFactorX_);
		mixDouble(lastRebaseFactorY_);
		uint64_t flags = 0;
		flags |= (lastConfig_.enableA2eEmpiricalPrior ? 1ull : 0ull) << 0;
		flags |= (lastConfig_.enableTwoFrameSameRoleStatsPool ? 1ull : 0ull) << 1;
		flags |= (lastConfig_.enableAnchoredCarry ? 1ull : 0ull) << 2;
		flags |= (lastConfig_.enableSmoothWarpVectors ? 1ull : 0ull) << 3;
		flags |= (lastConfig_.enableHardFbOcclusionGate ? 1ull : 0ull) << 4;
		flags |= (lastConfig_.chromaReuseLumaWeights ? 1ull : 0ull) << 5;
		flags |= (lastConfig_.enableSmoothLayer4Guard ? 1ull : 0ull) << 6;
		flags |= (lastConfig_.enableSubpixelHAttenuationDebias ? 1ull : 0ull) << 7;
		flags |= (lastConfig_.enableEdgeAwareWeightUpsample ? 1ull : 0ull) << 8;
		flags |= (lastConfig_.enableNeighborhoodSoftClamp ? 1ull : 0ull) << 9;
		flags |= (lastConfig_.enableRegionTailoring ? 1ull : 0ull) << 10;
		flags |= (lastConfig_.enableJointCrossBandBound ? 1ull : 0ull) << 11;
		flags |= (lastConfig_.enableRegionDeband ? 1ull : 0ull) << 12;
		flags |= (lastConfig_.enableCarryForward ? 1ull : 0ull) << 13;
		flags |= (lastConfig_.enableBandRingCache ? 1ull : 0ull) << 14;
		flags |= (lastConfig_.enableNorm16RealTimeBands ? 1ull : 0ull) << 15;
		flags |= (lastConfig_.enableHalfResChromaL ? 1ull : 0ull) << 16;
		flags |= (lastConfig_.enableLeanChromaLumaReuse ? 1ull : 0ull) << 17;
		flags |= (faceDeclared_ ? 1ull : 0ull) << 18;
		mix(flags);
		mix(static_cast<uint64_t>(effectiveTier_));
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
		declaredProducts_ = f.products;
		lastFoMaskD3dTex_ = (f.fastObjects != nullptr && f.fastObjects->hasFrame && f.fastObjects->frameIndex == f.seq)
			? f.fastObjectMaskD3dTex : nullptr;
		lastPrevCpuMotion_ = (f.prevMotion != nullptr) ? f.prevMotion : f.motion;
		lastNextCpuMotion_ = f.nextMotion;
		SkeletonTdProducts own(demand, f.host);
		ITdSharedProducts* products = f.products != nullptr ? f.products : (demand != nullptr ? &own : nullptr);
		size_t fastObjProtectedCells = 0;
		std::string focusNote;
		std::string faceNote;
		bool codingValid = false;
		QualityPattern::View view;
		bool causal = false;
		PopulateFrameInputForSeq(
			f, f.seq, products, faceWanted, &standIns_, input_,
			&fastObjProtectedCells, &focusNote, &faceNote, &codingValid, &view, &causal);

		LiveTdProductInputs in;
		in.settings = rs;
		in.originalPathway = false;
		in.timeUs = f.timeUs;
		in.codingEvidenceValid = codingValid;
		in.qualityPatternValid = view.available && !causal;
		in.qualityPatternCausalValid = view.available && causal;
		in.lateCarried = (horizonDecision_.level == HorizonLevel::LateCarryH4 && horizonDecision_.allowLateCarry);
		in.lateExpired = (horizonDecision_.lateStreak > kMaxLateCarryFrames);
		in.wiredToLiveRenderer = true;
		in.picturePassConnected = picturePassConnected_;
		lastProductInputs_ = in;
		snapshot_ = BuildLiveTdProductSnapshot(in);
		if (snapshot_.engineRequested)
			TdProducts::PublishLiveSnapshot(snapshot_.snapshot);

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
			(in.codingEvidenceValid ? "available" : "absent") + ", " + focusNote + ", " + faceNote;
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
		if (f.settings == nullptr || HasTemporalDetailSlotOff(f.settings) || config.mode == Mode::Off || !dep.enableAnalysisLane ||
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
		++renderFrameGen_;
		const double rx = (std::isfinite(f.rebaseFactorX) && f.rebaseFactorX > 0.0) ? f.rebaseFactorX : 1.0;
		const double ry = (std::isfinite(f.rebaseFactorY) && f.rebaseFactorY > 0.0) ? f.rebaseFactorY : 1.0;
		if (gpu_ && (std::fabs(rx - lastRebaseFactorX_) > 1e-6 || std::fabs(ry - lastRebaseFactorY_) > 1e-6))
		{
			gpu_->ForgetHistory(gpu_->ownerGpu);
			hasMainHistorySeq_ = false;
			lastMainHistorySeq_ = 0;
			lastMainOutPlanes_ = 0;
		}
		lastRebaseFactorX_ = rx;
		lastRebaseFactorY_ = ry;
		rebaseActive_ = f.rebaseActive;
		lastRebaseScaled_ = f.rebaseScaled;
		lastDeliveredW_ = f.width;
		lastDeliveredH_ = f.height;
		lastSourceW_ = f.sourceWidth;
		lastSourceH_ = f.sourceHeight;
		lastCropOriginX_ = f.cropOriginX;
		lastCropOriginY_ = f.cropOriginY;
		lastFaceWanted_ = faceWanted;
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

		const int activeLeadOnFrame = horizonLadder_.ActiveLeadE();
		const uint8_t fullTierOnFrame = DeclaredFullTierForMode();
		const TdTier effectiveOnFrame = ResolveEffectiveOverloadTier(demand, fullTierOnFrame);
		if (demand != nullptr && declaredHost_ != nullptr)
		{
			const double declSlice = (activeLeadOnFrame > 0 && effectiveOnFrame != TdTier::OffBudget)
				? lastDeclaredSliceMs_
				: 0.0;
			demand->SetTdDeclaredSliceMs(declaredHost_, declSlice, fullTierOnFrame);
		}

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
		const std::function<void(const FallbackCatalog::Decision&)>& syncFallback,
		bool rebaseActive)
	{
		if (gpu != nullptr && retiredGpu_)
		{
			retiredGpu_->ReleaseAll(gpu, nullptr);
			retiredGpu_.reset();
		}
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
			{
				gpu_->ForgetHistory(gpu);
				hasMainHistorySeq_ = false;
				lastMainHistorySeq_ = 0;
				lastMainOutPlanes_ = 0;
			}
			gpu_->lastMotionEra = era;
			gpu_->hasMotionEra = true;
		}
		if (discontinuity)
		{
			gpu_->ForgetHistory(gpu);
			hasMainHistorySeq_ = false;
			lastMainHistorySeq_ = 0;
			lastMainOutPlanes_ = 0;
		}

		const pl_tex lumaTex = renderImage.planes[0].texture;
		const int w = lumaTex->params.w;
		const int h = lumaTex->params.h;
		if (w <= 0 || h <= 0)
			return;
		int resolvedBits = 10;
		double stage0CuY = 0.0;
		ResolveTdPlaneCodeDomain(lumaTex, renderImage.repr.bits, resolvedBits, stage0CuY);

		Vpv::Skeleton::IExternalDemand* demand = demandInjected_ ? declaredDemand_ : Vpv::Skeleton::Demand();
		const uint8_t fullTier = DeclaredFullTierForMode();
		const TdTier effectiveTier = ResolveEffectiveOverloadTier(demand, fullTier);

		Config cfg = lastConfig_;
		cfg.sourceBits = resolvedBits;
		(void)ApplyTierToConfig(cfg, effectiveTier, &standIns_);
		gpu_->lumaEngine.SetConfig(cfg);
		gpu_->chromaEngine.SetConfig(cfg);

		if (renderFrameGen_ == 0u)
			renderFrameGen_ = 1u;
		const uint64_t renderKey = renderFrameGen_;

		const bool ycbcr = pl_color_system_is_ycbcr_like(renderImage.repr.sys) &&
			(renderImage.repr.sys != PL_COLOR_SYSTEM_DOLBYVISION);
		const int cw = (ycbcr && renderImage.num_planes >= 2 && renderImage.planes[1].texture != nullptr)
			? renderImage.planes[1].texture->params.w : 0;
		const int ch = (ycbcr && renderImage.num_planes >= 2 && renderImage.planes[1].texture != nullptr)
			? renderImage.planes[1].texture->params.h : 0;
		const int effW = ScaledRebaseDim(w, lastRebaseFactorX_);
		const int effH = ScaledRebaseDim(h, lastRebaseFactorY_);
		const int effCW = (cw > 0) ? ScaledRebaseDim(cw, lastRebaseFactorX_) : 0;
		const int effCH = (ch > 0) ? ScaledRebaseDim(ch, lastRebaseFactorY_) : 0;
		const ChromaSubsampling codedSub = (effCW > 0 && effCW < effW)
			? ((effCH > 0 && effCH < effH) ? ChromaSubsampling::Yuv420 : ChromaSubsampling::Yuv422)
			: ChromaSubsampling::Yuv444;
		const DeliveredChromaFormat delivFmt = (codedSub == ChromaSubsampling::Yuv420)
			? DeliveredChromaFormat::Yuv420
			: ((codedSub == ChromaSubsampling::Yuv422) ? DeliveredChromaFormat::Yuv422 : DeliveredChromaFormat::Yuv444);

		// Declare stepped kUserTemporalDetail VRAM budget & honor VramGovernor grants.
		uint64_t lumaEst = 0, chromaEst = 0, lcEst = 0;
		const VpSkeleton::VramUser vUser = LiveGpuRuntime::MakeHostVramUser(
			effW, effH, effCW, effCH, delivFmt, codedSub, cfg, &lumaEst, &chromaEst, &lcEst);
		VpSkeleton::VramUsers::Instance().MarkActive(this, VpSkeleton::kUserTemporalDetail, true);
		VpSkeleton::VramUsers::Instance().Declare(this, vUser, gpu_->TotalAllocatedPersistentBytes());
		gpu_->vramDeclared = true;

		if (VpSkeleton::VramUsers::Instance().IsShed(VpSkeleton::kUserTemporalDetail))
		{
			gpu_->ReleaseGpuTextures(gpu, this);
			hasMainHistorySeq_ = false;
			lastMainHistorySeq_ = 0;
			lastMainOutPlanes_ = 0;
			VpSkeleton::VramUsers::Instance().Declare(this, vUser, 0u);
			gpu_->UnbindSpare();
			lastDeclaredSliceMs_ = 0.0;
			if (demand != nullptr && declaredHost_ != nullptr)
				demand->SetTdDeclaredSliceMs(declaredHost_, 0.0, 0u);
			if (standIns_.IsActive(StandInKind::GpuScratchShortage))
			{
				standIns_.Clear(StandInKind::GpuScratchShortage);
				if (syncFallback)
					syncFallback(FallbackCatalog::Released("scratch_arena"));
			}
			if (syncFallback)
				syncFallback(FallbackCatalog::Engaged("product.temporal_detail",
					"Temporal detail shed by VRAM governor (insufficient video memory)"));
			return;
		}

		rebaseActive_ = rebaseActive;
		const bool boolRebaseOnly = (rebaseActive || lastRebaseScaled_) &&
			(mode_ == Mode::On) && (effW == w) && (effH == h);
		const bool rebaseDownscale = boolRebaseOnly ||
			(lastRebaseFactorX_ < 1.0 - 1e-6) || (lastRebaseFactorY_ < 1.0 - 1e-6) ||
			(effW != w) || (effH != h);

		VpSkeleton::UserGrant vGrant{};
		const bool haveGrant = VpSkeleton::VramUsers::Instance().FindGrant(VpSkeleton::kUserTemporalDetail, vGrant);
		const bool allowChromaArm = (effCW > 0 && effCH > 0) &&
			(!haveGrant || (!vGrant.shed && (!vGrant.reduced || vGrant.bytes >= lumaEst + chromaEst)));
		if (!allowChromaArm)
			gpu_->ReleaseChromaGpu(gpu);
		if (haveGrant && (vGrant.shed || (vGrant.reduced && vGrant.bytes < lumaEst + chromaEst + lcEst)))
			gpu_->lateCarry.Reset(gpu);

		if (!boolRebaseOnly)
		{
			if (!gpu_->EnsureArenaReserved(gpu, effW, effH, allowChromaArm ? effCW : 0, allowChromaArm ? effCH : 0, delivFmt, codedSub, cfg, this, omitChromaArenaForTest_))
			{
				standIns_.Engage(StandInKind::GpuScratchShortage, "ScratchArena reservation refused");
				if (syncFallback)
					syncFallback(FallbackCatalog::Engaged("scratch_arena", "Temporal detail ScratchArena reservation failed"));
				RebuildStatusString();
				return;
			}
			VpSkeleton::VramUsers::Instance().Declare(this, vUser, gpu_->TotalAllocatedPersistentBytes());
		}
		standIns_.Clear(StandInKind::GpuScratchShortage);
		gpu_->arena.BeginFrame();
		if (syncFallback)
			syncFallback(gpu_->arena.FrameDecision());
		gpu_->bridgeSsboPool.BeginRenderFrame(renderKey);
		gpu_->lumaEngine.BeginRenderFrame(renderKey);
		gpu_->chromaEngine.BeginRenderFrame(renderKey);

		double snapPeriodMs = 0.0, snapRenderMs = 0.0, snapBudgetMs = 0.0;
		bool snapMeasured = false;
		if (demand != nullptr && declaredHost_ != nullptr)
			(void)demand->SlotBudgetSnapshotOf(declaredHost_, snapPeriodMs, snapRenderMs, snapBudgetMs, snapMeasured);

		// Check if incomplete TdV2SliceWork from previous post-present slot indicates spare budget shortfall.
		if (gpu_->sliceWork.HasWork())
		{
			if (!snapMeasured || snapBudgetMs > 0.0)
				liveSpareShortfall_ = true;
			gpu_->sliceWork.ClearPendingWork();
		}

		// Register / arm post-present P3 SpareHost job when UnifiedHorizonLadder::ActiveLeadE() > 0 in shadow | on
		// and SourceRebase is not downscaling stage-0 P13 frames.
		const int activeLead = horizonLadder_.ActiveLeadE();

		if (demand != nullptr && declaredHost_ != nullptr && activeLead > 0 && !rebaseDownscale && effectiveTier != TdTier::OffBudget)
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
				lastDeclaredSliceMs_ = sliceMs;
				demand->SetTdDeclaredSliceMs(declaredHost_, sliceMs, fullTier);

				const uint64_t baseSeq = input_.seq;
				const ActiveRect fullAr = ActiveRectFromFrame(renderImage, w, h);
				const void* hostKey = declaredHost_;
				LiveGpuRuntime* rt = gpu_.get();

				// PROD-13: Protect {baseSeq, baseSeq - 1} in both 6-slot codeRing and 6-slot bandRing_,
				// leaving kBandRingSlots - 2 == 4 free slots for {baseSeq + 1 .. baseSeq + 4} with zero self-eviction!
				const uint64_t prevProt = baseSeq >= 1u ? (baseSeq - 1u) : Gpu::kInvalidBandRingSeq;
				rt->SetProtectedCodeSeqs(baseSeq, prevProt);
				const uint64_t prot[2] = { baseSeq, prevProt };
				rt->lumaEngine.SetProtectedBandRingSeqs(prot, prevProt != Gpu::kInvalidBandRingSeq ? 2u : 1u);
				const pl_bit_encoding stage0BitsEnc = renderImage.repr.bits;

				const int maxFuture = (std::min)(activeLead, (std::max)(0, Gpu::TdV2GpuEngine::kBandRingSlots - 2));
				uint32_t futureCount = 0u;
				for (int fi = 0; fi < maxFuture; ++fi)
				{
					const Vpv::Skeleton::FrameMemo fmCheck = demand->MemoFor(hostKey, baseSeq + 1u + static_cast<uint64_t>(fi));
					if (!fmCheck.Valid())
						break;
					++futureCount;
				}
				if (futureCount > 0u)
				{
					rt->sliceWork.BeginFrameWork(futureCount,
						[rt, gpu, dispatch, demand, hostKey, baseSeq, w, h, fullAr, cfg, renderKey, stage0BitsEnc](uint32_t startRow, uint32_t rowCount) -> double
						{
							const auto t0 = std::chrono::steady_clock::now();
							rt->arena.BeginFrame();
							rt->bridgeSsboPool.BeginRenderFrame(renderKey);
							rt->lumaEngine.BeginRenderFrame(renderKey);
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
								const int fBits = cfg.sourceBits;
								double cu = 0.0;
								if (!ResolveP13CodeUnitForTargetBits(p13Tex, p13, stage0BitsEnc, fBits, cu))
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
				else
				{
					rt->sliceWork.ClearPendingWork();
				}
			}
			else
			{
				gpu_->UnbindSpare();
				lastDeclaredSliceMs_ = 0.0;
				demand->SetTdDeclaredSliceMs(declaredHost_, 0.0, fullTier);
			}
		}
		else
		{
			gpu_->UnbindSpare();
			lastDeclaredSliceMs_ = 0.0;
			if (demand != nullptr && declaredHost_ != nullptr)
				demand->SetTdDeclaredSliceMs(declaredHost_, 0.0, fullTier);
		}

		// In Mode::Shadow, run live non-mutating GPU shadow evaluation when stage-0 dims match reserved arena.
		if (mode_ == Mode::Shadow && !rebaseDownscale && effectiveTier != TdTier::OffBudget)
		{
			const double cu = stage0CuY;
			if (cu > 0.0)
			{
				gpu_->arena.BeginFrame();
				gpu_->bridgeSsboPool.BeginRenderFrame(renderKey);
				gpu_->lumaEngine.BeginRenderFrame(renderKey);
				gpu_->chromaEngine.BeginRenderFrame(renderKey);
				bool hasClean = false;
				int bridgeDisp = 0;
				pl_tex curCodeTex = gpu_->EnsureCodeRingLuma(
					gpu, dispatch, input_.seq, lumaTex, cfg.sourceBits, cu, nullptr, nullptr, hasClean, bridgeDisp);
				if (curCodeTex != nullptr)
				{
					ResampledCellMasks shadowMasks;
					BuildTargetCellMasks(input_, w, h, cfg.cellPx, shadowMasks);
					const int shPriorBits = (input_.p16SourceBits > 0) ? input_.p16SourceBits : 10;
					const double shStepDelta = (input_.hasStepPrior && shPriorBits != cfg.sourceBits)
						? (input_.estimatedStepDelta * (DepthScale(cfg.sourceBits) / DepthScale(shPriorBits)))
						: input_.estimatedStepDelta;
					const int foCw = (w + cfg.cellPx - 1) / cfg.cellPx;
					const int foCh = (h + cfg.cellPx - 1) / cfg.cellPx;
					Gpu::GpuFrameInput gi{};
					gi.seq = input_.seq;
					gi.w = w;
					gi.h = h;
					gi.activeRect = ActiveRectFromFrame(renderImage, w, h);
					gi.receivedYTex = curCodeTex;
					gi.cleanYTex = nullptr;
					gi.hasCleanSplit = false;
					gi.hasStepPrior = input_.hasStepPrior;
					gi.estimatedStepDelta = shStepDelta;
					gi.frameRole = input_.role.role;
					gi.isConfirmedPeak = input_.role.isConfirmedPeak;
					gi.explicitFocusChangeCells = shadowMasks.focusChangePtr;
					gi.p11FocusConfidence = shadowMasks.inFocusConfPtr;
					gi.faceMask = shadowMasks.facePtr;
					gi.fastObjectMaskTex = gpu_->ResolveSharedFastObjectMaskTex(gpu, lastFoMaskD3dTex_, foCw, foCh);
					gi.fastObjectMask = (gi.fastObjectMaskTex != nullptr) ? nullptr : shadowMasks.fastObjPtr;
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
		else
		{
			if (mode_ == Mode::Shadow && effectiveTier == TdTier::OffBudget)
				gpu_->lastDispatches = 0;
			RebuildStatusString();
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
			if (standIns_.IsActive(StandInKind::GpuScratchShortage))
			{
				standIns_.Clear(StandInKind::GpuScratchShortage);
				if (syncFallback)
					syncFallback(FallbackCatalog::Released("scratch_arena"));
			}
			return false;
		}
		if (source.num_planes <= 0 || source.planes[0].texture == nullptr || !source.planes[0].texture->params.sampleable)
			return false;
		const bool isDolbyVision = (source.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION);
		const bool ycbcr = pl_color_system_is_ycbcr_like(source.repr.sys) || isDolbyVision;
		if (!ycbcr || source.num_planes > 3)
			return false;

		if (gpu != nullptr && retiredGpu_)
		{
			retiredGpu_->ReleaseAll(gpu, nullptr);
			retiredGpu_.reset();
		}
		if (!gpu_)
			gpu_.reset(new LiveGpuRuntime());
		gpu_->EnsureDeviceMatch(gpu, this);

		const pl_tex srcY = source.planes[0].texture;
		const int w = srcY->params.w;
		const int h = srcY->params.h;
		if (w <= 0 || h <= 0)
			return false;

		Vpv::Skeleton::IExternalDemand* demand = demandInjected_ ? declaredDemand_ : Vpv::Skeleton::Demand();
		const uint8_t fullTier = DeclaredFullTierForMode();
		const TdTier effectiveTier = ResolveEffectiveOverloadTier(demand, fullTier);

		int resolvedBits = 10;
		double cuY = 0.0;
		ResolveTdPlaneCodeDomain(srcY, source.repr.bits, resolvedBits, cuY);
		Config cfg = lastConfig_;
		cfg.sourceBits = resolvedBits;
		const TierSpec tierSpec = ApplyTierToConfig(cfg, effectiveTier, &standIns_);
		gpu_->lumaEngine.SetConfig(cfg);
		gpu_->chromaEngine.SetConfig(cfg);
		if (effectiveTier == TdTier::OffBudget || !tierSpec.tdActive)
		{
			if (standIns_.IsActive(StandInKind::GpuScratchShortage))
			{
				standIns_.Clear(StandInKind::GpuScratchShortage);
				if (syncFallback)
					syncFallback(FallbackCatalog::Released("scratch_arena"));
			}
			gpu_->lastDispatches = 0;
			gpu_->lastActiveRefs = 0;
			gpu_->lastLateCarryApplied = false;
			char offBuf[96] = {};
			std::snprintf(offBuf, sizeof(offBuf), "%s, tier=%s (passthrough)",
				HorizonShortTag(horizonDecision_.level), TdTierName(effectiveTier));
			livePictureSummary_ = offBuf;
			RebuildStatusString();
			return false;
		}
		if (!(cuY > 0.0))
			return false;

		const bool hasChromaPlanes = !isDolbyVision &&
			((source.num_planes == 2 && source.planes[1].texture != nullptr &&
			  source.planes[1].texture->params.format != nullptr && source.planes[1].texture->params.format->num_components >= 2) ||
			 (source.num_planes == 3 && source.planes[1].texture != nullptr && source.planes[2].texture != nullptr));
		const bool semiPlanarUv = (source.num_planes == 2 && hasChromaPlanes);
		const int cw = hasChromaPlanes ? source.planes[1].texture->params.w : 0;
		const int ch = hasChromaPlanes ? source.planes[1].texture->params.h : 0;
		int dummyChromaBits = cfg.sourceBits;
		double cuC = 0.0;
		if (hasChromaPlanes)
			ResolveTdPlaneCodeDomain(source.planes[1].texture, source.repr.bits, dummyChromaBits, cuC);
		const bool swapUv = semiPlanarUv && (source.planes[1].component_mapping[0] == 2);

		const ChromaSubsampling codedSub = (cw > 0 && cw < w)
			? ((ch > 0 && ch < h) ? ChromaSubsampling::Yuv420 : ChromaSubsampling::Yuv422)
			: ChromaSubsampling::Yuv444;
		const DeliveredChromaFormat delivFmt = (codedSub == ChromaSubsampling::Yuv420)
			? DeliveredChromaFormat::Yuv420
			: ((codedSub == ChromaSubsampling::Yuv422) ? DeliveredChromaFormat::Yuv422 : DeliveredChromaFormat::Yuv444);

		uint64_t lumaEst = 0, chromaEst = 0, lcEst = 0;
		const VpSkeleton::VramUser vUserCheck = LiveGpuRuntime::MakeHostVramUser(
			w, h, cw, ch, delivFmt, codedSub, cfg, &lumaEst, &chromaEst, &lcEst);
		if (VpSkeleton::VramUsers::Instance().IsShed(VpSkeleton::kUserTemporalDetail))
		{
			gpu_->ReleaseGpuTextures(gpu, this);
			hasMainHistorySeq_ = false;
			lastMainHistorySeq_ = 0;
			lastMainOutPlanes_ = 0;
			if (gpu_->vramDeclared)
				VpSkeleton::VramUsers::Instance().Declare(this, vUserCheck, 0u);
			if (standIns_.IsActive(StandInKind::GpuScratchShortage))
			{
				standIns_.Clear(StandInKind::GpuScratchShortage);
				if (syncFallback)
					syncFallback(FallbackCatalog::Released("scratch_arena"));
			}
			if (syncFallback)
				syncFallback(FallbackCatalog::Engaged("product.temporal_detail",
					"Temporal detail shed by VRAM governor (insufficient video memory)"));
			return false;
		}
		VpSkeleton::UserGrant vGrant{};
		const bool haveGrant = VpSkeleton::VramUsers::Instance().FindGrant(VpSkeleton::kUserTemporalDetail, vGrant);
		const bool allowChromaByVram = tierSpec.enableChroma && hasChromaPlanes && (cuC > 0.0) &&
			(!haveGrant || (!vGrant.shed && (!vGrant.reduced || vGrant.bytes >= lumaEst + chromaEst)));
		const bool allowLateCarryByVram = !haveGrant ||
			(!vGrant.shed && (!vGrant.reduced || vGrant.bytes >= lumaEst + chromaEst + lcEst));
		if (!allowChromaByVram)
			gpu_->ReleaseChromaGpu(gpu);
		if (!allowLateCarryByVram)
			gpu_->lateCarry.Reset(gpu);

		if (!gpu_->EnsureArenaReserved(gpu, w, h, allowChromaByVram ? cw : 0, allowChromaByVram ? ch : 0, delivFmt, codedSub, cfg, this, omitChromaArenaForTest_))
		{
			standIns_.Engage(StandInKind::GpuScratchShortage, "ScratchArena reservation failed in Entrance");
			if (syncFallback)
				syncFallback(FallbackCatalog::Engaged("scratch_arena", "Temporal detail ScratchArena reservation failed"));
			RebuildStatusString();
			return false;
		}
		standIns_.Clear(StandInKind::GpuScratchShortage);
		gpu_->arena.BeginFrame();
		if (syncFallback)
			syncFallback(gpu_->arena.FrameDecision());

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

		if (renderFrameGen_ == 0u)
			renderFrameGen_ = 1u;
		const uint64_t renderKey = renderFrameGen_;
		gpu_->arena.BeginFrame();
		gpu_->bridgeSsboPool.BeginRenderFrame(renderKey);
		gpu_->lumaEngine.BeginRenderFrame(renderKey);
		gpu_->chromaEngine.BeginRenderFrame(renderKey);
		int totalDispatches = 0;

		const ActiveRect activeAr = ActiveRectFromFrame(source, w, h);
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
		// SEAM-11: Resolve per-sequence CPU products locally for Frame B (seq != input_.seq) without mutating Frame A's input_.
		TdHostFrameInput localSeqInput;
		if (!perPictureOnly && seq != input_.seq)
		{
			SkeletonTdProducts seqProducts(demand, declaredHost_);
			Frame bFrame;
			bFrame.host = declaredHost_;
			bFrame.seq = seq;
			bFrame.width = (lastDeliveredW_ > 0) ? lastDeliveredW_ : w;
			bFrame.height = (lastDeliveredH_ > 0) ? lastDeliveredH_ : h;
			bFrame.sourceWidth = (lastSourceW_ > 0) ? lastSourceW_ : (rebased ? input_.width : w);
			bFrame.sourceHeight = (lastSourceH_ > 0) ? lastSourceH_ : (rebased ? input_.height : h);
			bFrame.cropOriginX = lastCropOriginX_;
			bFrame.cropOriginY = lastCropOriginY_;
			PopulateFrameInputForSeq(
				bFrame, seq, (demand != nullptr && declaredHost_ != nullptr) ? &seqProducts : nullptr,
				lastFaceWanted_, nullptr, localSeqInput,
				nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
		}
		const TdHostFrameInput& activeIn = (!perPictureOnly && seq != input_.seq) ? localSeqInput : input_;

		VpSkeleton::AcquireResult p10Res;
		const GrainSplit::Gpu::Frame* p10Frame = nullptr;
		if (!perPictureOnly && curMemo.Valid() && seq != 0u)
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
		const bool needRecYScratch = (p10Frame != nullptr) || perPictureOnly;
		if (needRecYScratch &&
			!Gpu::Detail::EnsureTex(gpu, gpu_->recYScratchTex, w, h, fmtR32, true, true, false, false))
		{
			return false;
		}

		if (!perPictureOnly)
			gpu_->SetProtectedCodeSeqs(seq, seq >= 1u ? (seq - 1u) : Gpu::kInvalidBandRingSeq, seq + 1u);
		bool hasCleanY = false;
		pl_tex curCleanOrCodeTex = gpu_->EnsureCodeRingLuma(
			gpu, dispatch, seq, srcY, cfg.sourceBits, cuY,
			p10Frame, needRecYScratch ? gpu_->recYScratchTex : nullptr, hasCleanY, totalDispatches, !perPictureOnly);
		if (curCleanOrCodeTex == nullptr)
			return false;
		pl_tex recYCodeTex = needRecYScratch ? gpu_->recYScratchTex : curCleanOrCodeTex;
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
		bool prevIsFwd = false;
		bool hasPrevFb = false;
		bool hasNextFb = false;
		pl_tex prevFieldTex = gpu_->dummyFieldTex;
		pl_tex prevOppTex = gpu_->dummyFieldTex;
		pl_tex nextFieldTex = gpu_->dummyFieldTex;
		pl_tex nextOppTex = gpu_->dummyFieldTex;
		float prevSign = 1.0f;
		float nextSign = 1.0f;
		if (!perPictureOnly && gpu_->vectorEngine != nullptr && seq >= 1u)
		{
			if (gpu_->vectorEngine->FieldOf(seq, vfPrev) && vfPrev.pairFrom + 1u == seq && vfPrev.pairTo == seq)
			{
				if (vfPrev.bwd != nullptr)
				{
					prevFieldTex = vfPrev.bwd; // B -> A = t -> t-1 directly on t's grid!
					prevSign = vfPrev.scaleToSourcePx;
					hasPrevMotion = true;
					if (vfPrev.fwd != nullptr)
					{
						prevOppTex = vfPrev.fwd;
						hasPrevFb = true;
					}
				}
				else if (vfPrev.fwd != nullptr)
				{
					prevFieldTex = vfPrev.fwd; // A -> B = t-1 -> t on (t-1)'s grid; invert via forward-landing search!
					prevSign = -vfPrev.scaleToSourcePx;
					prevIsFwd = true;
					hasPrevMotion = true;
				}
			}
			if (!horizonDecision_.backwardOnly && horizonDecision_.activeLeadE > 0)
			{
				if (gpu_->vectorEngine->FieldOf(seq + 1u, vfNext) &&
					vfNext.pairFrom == seq && vfNext.pairTo == seq + 1u && vfNext.fwd != nullptr)
				{
					nextFieldTex = vfNext.fwd; // A -> B = t -> t+1 on t's grid!
					nextSign = vfNext.scaleToSourcePx;
					hasNextMotion = true;
					if (vfNext.bwd != nullptr)
					{
						nextOppTex = vfNext.bwd;
						hasNextFb = true;
					}
				}
			}
		}
		if (!perPictureOnly && seq == input_.seq)
		{
			if (!hasPrevMotion && lastPrevCpuMotion_ != nullptr)
			{
				pl_tex cpuPrev = gpu_->UploadCpuMotionField(gpu, fmtRGBA32, gpu_->prevCpuVecTex, lastPrevCpuMotion_);
				if (cpuPrev != nullptr)
				{
					prevFieldTex = cpuPrev;
					prevSign = 1.0f;
					prevIsFwd = false;
					hasPrevMotion = true;
				}
			}
			if (!hasNextMotion && !horizonDecision_.backwardOnly && horizonDecision_.activeLeadE > 0 && lastNextCpuMotion_ != nullptr)
			{
				pl_tex cpuNext = gpu_->UploadCpuMotionField(gpu, fmtRGBA32, gpu_->nextCpuVecTex, lastNextCpuMotion_);
				if (cpuNext != nullptr)
				{
					nextFieldTex = cpuNext;
					nextSign = 1.0f;
					hasNextMotion = true;
				}
			}
		}

		const double effScaleX = (factorX > 0.0 && std::isfinite(factorX)) ? factorX : 1.0;
		const double effScaleY = (factorY > 0.0 && std::isfinite(factorY)) ? factorY : 1.0;
		const ActiveRect nativeAr{
			static_cast<int>(std::lround(static_cast<double>(activeAr.x0) / effScaleX)),
			static_cast<int>(std::lround(static_cast<double>(activeAr.y0) / effScaleY)),
			static_cast<int>(std::lround(static_cast<double>(activeAr.x1) / effScaleX)),
			static_cast<int>(std::lround(static_cast<double>(activeAr.y1) / effScaleY))
		};
		Homography3x3 prevCamH{};
		Homography3x3 nextCamH{};
		if (demand != nullptr && declaredHost_ != nullptr && seq >= 1u && !perPictureOnly)
		{
			(void)ResolveTdPairCamera(demand, declaredHost_, seq - 1u, seq, /*forward=*/false, nativeAr, effScaleX, effScaleY, prevCamH);
			if (!horizonDecision_.backwardOnly && horizonDecision_.activeLeadE > 0)
				(void)ResolveTdPairCamera(demand, declaredHost_, seq, seq + 1u, /*forward=*/true, nativeAr, effScaleX, effScaleY, nextCamH);
		}

		const bool allowLateCarrySlot2 = !perPictureOnly &&
			(horizonDecision_.level == HorizonLevel::LateCarryH4 && horizonDecision_.allowLateCarry) &&
			(hasPrevMotion || prevCamH.valid);
		const bool hasCarry1 = !perPictureOnly &&
			(hasPrevMotion || prevCamH.valid) &&
			gpu_->lumaEngine.HasOneHopCarrySlot(seq, w, h);

		const float vecScaleX = static_cast<float>(effScaleX);
		const float vecScaleY = static_cast<float>(effScaleY);
		float uHasPrev = hasPrevMotion ? 1.0f : 0.0f;
		float uHasNext = hasNextMotion ? 1.0f : 0.0f;
		float uPrevIsFwd = prevIsFwd ? 1.0f : 0.0f;
		float uHasCarry1 = (hasCarry1 || allowLateCarrySlot2) ? 1.0f : 0.0f;
		float uPH0[4] = { static_cast<float>(prevCamH.h[0]), static_cast<float>(prevCamH.h[1]), static_cast<float>(prevCamH.h[2]), static_cast<float>(prevCamH.h[3]) };
		float uPH1[4] = { static_cast<float>(prevCamH.h[4]), static_cast<float>(prevCamH.h[5]), static_cast<float>(prevCamH.h[6]), static_cast<float>(prevCamH.h[7]) };
		float uPH2[4] = { static_cast<float>(prevCamH.h[8]), 0.0f, 0.0f, 0.0f };
		float uNH0[4] = { static_cast<float>(nextCamH.h[0]), static_cast<float>(nextCamH.h[1]), static_cast<float>(nextCamH.h[2]), static_cast<float>(nextCamH.h[3]) };
		float uNH1[4] = { static_cast<float>(nextCamH.h[4]), static_cast<float>(nextCamH.h[5]), static_cast<float>(nextCamH.h[6]), static_cast<float>(nextCamH.h[7]) };
		float uNH2[4] = { static_cast<float>(nextCamH.h[8]), 0.0f, 0.0f, 0.0f };
		{
			const int effCellPx = cfg.cellPx > 0 ? cfg.cellPx : kCanonicalBlockPx;
			std::string mvHdr = VpvGpu::DefineInt("TD_BR_MCW", cellsW) +
				VpvGpu::DefineInt("TD_BR_MCH", cellsH) +
				VpvGpu::DefineInt("TD_BR_CELL_PX", effCellPx) +
				VpvGpu::DefineInt("TD_BR_PREV_HAS_FB", hasPrevFb ? 1 : 0) +
				VpvGpu::DefineInt("TD_BR_NEXT_HAS_FB", hasNextFb ? 1 : 0) +
				VpvGpu::DefineInt("TD_BR_HAS_PREV_CAM", prevCamH.valid ? 1 : 0) +
				VpvGpu::DefineInt("TD_BR_HAS_NEXT_CAM", nextCamH.valid ? 1 : 0) +
				VpvGpu::DefineInt("TD_BR_CLS_CAMERA", static_cast<int>(RegionMotionClass::Camera)) +
				VpvGpu::DefineInt("TD_BR_CLS_OBJECT", static_cast<int>(RegionMotionClass::Object)) +
				VpvGpu::Define("TD_BR_STILL_SPEED", kStillObjectSpeedPx) +
				VpvGpu::Define("TD_BR_HOMOG_W_FLOOR", kHomographyDenominatorFloor);
			mvHdr += "bool td_br_is_bad(float v) { return (floatBitsToUint(v) & 0x7F800000u) == 0x7F800000u; }\n";
			std::vector<pl_shader_desc> mDescs;
			mDescs.reserve(6);
			mDescs.push_back(VpvGpu::Sampled("prev_field_tex", prevFieldTex));
			if (hasPrevFb)
				mDescs.push_back(VpvGpu::Sampled("prev_opp_tex", prevOppTex));
			mDescs.push_back(VpvGpu::Sampled("next_field_tex", nextFieldTex));
			if (hasNextFb)
				mDescs.push_back(VpvGpu::Sampled("next_opp_tex", nextOppTex));
			mDescs.push_back(VpvGpu::Storage("out_mv", gpu_->motionVecAtlasTex));
			mDescs.push_back(VpvGpu::Storage("out_mm", gpu_->motionMetaAtlasTex));

			std::vector<pl_shader_var> mVars;
			mVars.reserve(14);
			mVars.push_back(VpvGpu::Var("u_has_prev", &uHasPrev));
			mVars.push_back(VpvGpu::Var("u_has_next", &uHasNext));
			mVars.push_back(VpvGpu::Var("u_prev_is_fwd", &uPrevIsFwd));
			mVars.push_back(VpvGpu::Var("u_has_carry1", &uHasCarry1));
			mVars.push_back(VpvGpu::Var("u_prev_sign", &prevSign));
			mVars.push_back(VpvGpu::Var("u_next_sign", &nextSign));
			mVars.push_back(VpvGpu::Var("u_vec_scale_x", &vecScaleX));
			mVars.push_back(VpvGpu::Var("u_vec_scale_y", &vecScaleY));
			if (prevCamH.valid)
			{
				mVars.push_back({ pl_var_vec4("u_ph0"), uPH0, true });
				mVars.push_back({ pl_var_vec4("u_ph1"), uPH1, true });
				mVars.push_back({ pl_var_vec4("u_ph2"), uPH2, true });
			}
			if (nextCamH.valid)
			{
				mVars.push_back({ pl_var_vec4("u_nh0"), uNH0, true });
				mVars.push_back({ pl_var_vec4("u_nh1"), uNH1, true });
				mVars.push_back({ pl_var_vec4("u_nh2"), uNH2, true });
			}
			if (!VpvGpu::PassWithParamSsboOverflow(
				gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_pack_motion_atlas", mvHdr, kShaderPackMotionAtlasBody,
				mDescs.data(), static_cast<int>(mDescs.size()), mVars.data(), static_cast<int>(mVars.size()),
				Gpu::Detail::GroupsFor(cellsW, 16), Gpu::Detail::GroupsFor(cellsH, 16), 0, 16, 16))
			{
				return false;
			}
			++totalDispatches;
		}
		const uint32_t fbSlotMask = ((hasPrevFb && hasCarry1) ? 0x5u : (hasPrevFb ? 0x1u : 0u)) | (hasNextFb ? 0x2u : 0u);
		const bool effectiveCadenceRepeat = cadenceRepeat || (!perPictureOnly && hasMainHistorySeq_ && lastMainHistorySeq_ == seq);
		const int activePriorBits = (activeIn.p16SourceBits > 0) ? activeIn.p16SourceBits : 10;
		const double effEstimatedStepDelta = (!perPictureOnly && activeIn.hasStepPrior && activePriorBits != cfg.sourceBits)
			? (activeIn.estimatedStepDelta * (DepthScale(cfg.sourceBits) / DepthScale(activePriorBits)))
			: (!perPictureOnly ? activeIn.estimatedStepDelta : 0.0);
		ResampledCellMasks targetMasks;
		if (!perPictureOnly)
			BuildTargetCellMasks(activeIn, w, h, cfg.cellPx, targetMasks);
		const pl_tex sharedFoMaskTex = (!perPictureOnly && seq == input_.seq && !rebased)
			? gpu_->ResolveSharedFastObjectMaskTex(gpu, lastFoMaskD3dTex_, cellsW, cellsH)
			: nullptr;

		// ---- Branch A: HorizonLevel::LateCarryH4 (up to kMaxLateCarryFrames = 2 decayed late-carry warp) ----
		if (!perPictureOnly && horizonDecision_.level == HorizonLevel::LateCarryH4 && horizonDecision_.allowLateCarry)
		{
			if (isCut || !gpu_->lateCarry.HasStoredDelta() || (!hasPrevMotion && !prevCamH.valid))
			{
				if (isCut)
					gpu_->lateCarry.OnCutOrReset(gpu, &standIns_);
				return false;
			}
			const Gpu::Detail::ResolvedA2StepPrior a2 = Gpu::Detail::ResolveA2StepPrior(
				activeIn.hasStepPrior, effEstimatedStepDelta, kDeadZonePhiInter, 0.0, &standIns_, cfg.sourceBits);
			Gpu::GpuLateCarryInput lci{};
			lci.seq = seq;
			lci.curCleanTex = curCleanOrCodeTex;
			lci.active = activeAr;
			lci.motionVecTex = gpu_->motionVecAtlasTex;
			lci.motionMetaTex = gpu_->motionMetaAtlasTex;
			lci.fastObjectMaskTex = sharedFoMaskTex;
			lci.fastObjectMask = (sharedFoMaskTex != nullptr) ? nullptr : targetMasks.fastObjPtr;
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
			LiveTdProductInputs lcPub = lastProductInputs_;
			lcPub.settings = lastRuntimeSettings_;
			lcPub.originalPathway = false;
			lcPub.wiredToLiveRenderer = true;
			lcPub.picturePassConnected = true;
			lcPub.lateCarried = true;
			lcPub.deltaValid = true;
			lcPub.blocksValid = true;
			lcPub.refinedFieldValid = true;
			lastProductInputs_ = lcPub;
			snapshot_ = BuildLiveTdProductSnapshot(lcPub);
			if (snapshot_.engineRequested)
				TdProducts::PublishLiveSnapshot(snapshot_.snapshot);
			if (!perPictureOnly && !effectiveCadenceRepeat && slotIdx == 0)
			{
				lastMainHistorySeq_ = seq;
				hasMainHistorySeq_ = true;
				lastMainOutPlanes_ = 1;
			}
			livePictureSummary_ = sumBuf;
			RebuildStatusString();
			return true;
		}

		// ---- Branch B: Full / Trimmed / RenderAssist / BackwardOnly TD v2 Luma + Lean Chroma GPU Pass ----
		pl_tex curCleanTex = curCleanOrCodeTex;
		bool curHasClean = hasCleanY;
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
					double prevCu = 0.0;
					if (pTex != nullptr && pTex->params.w == w && pTex->params.h == h &&
						ResolveP13CodeUnitForTargetBits(pTex, p13Prev, source.repr.bits, cfg.sourceBits, prevCu))
					{
						bool dummyClean = false;
						prevCleanTex = gpu_->EnsureCodeRingLuma(
							gpu, dispatch, seq - 1u, pTex, cfg.sourceBits, prevCu, nullptr, nullptr, dummyClean, totalDispatches);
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
					double nextCu = 0.0;
					if (nTex != nullptr && nTex->params.w == w && nTex->params.h == h &&
						ResolveP13CodeUnitForTargetBits(nTex, p13Next, source.repr.bits, cfg.sourceBits, nextCu))
					{
						bool dummyClean = false;
						nextCleanTex = gpu_->EnsureCodeRingLuma(
							gpu, dispatch, fSeq, nTex, cfg.sourceBits, nextCu, nullptr, nullptr, dummyClean, totalDispatches);
						if (nextCleanTex != nullptr)
							nextCleanSeq = fSeq;
					}
				}
			}
			if (nextCleanTex != nullptr && !gpu_->lumaEngine.HasWarmBandRingFrame(fSeq, nextCleanTex, cfg.sourceBits, activeAr))
			{
				if (gpu_->sparePrecomputeRuns > 0u)
					liveFarthestMissing_ = true;
				if (!horizonDecision_.allowRenderAssist && horizonDecision_.level != HorizonLevel::FullH0)
				{
					nextCleanTex = nullptr;
					nextCleanSeq = Gpu::kInvalidBandRingSeq;
				}
			}
		}

		// Protect bound codeRing sequences during ExecuteGpuCore.
		const uint64_t renderProt[3] = {
			perPictureOnly ? Gpu::kInvalidBandRingSeq : seq,
			prevCleanSeq,
			nextCleanSeq
		};
		gpu_->lumaEngine.SetProtectedBandRingSeqs(renderProt, 3u);
		gpu_->SetProtectedCodeSeqs(renderProt[0], renderProt[1], renderProt[2]);

		Gpu::GpuFrameInput gi{};
		gi.seq = perPictureOnly ? Gpu::kInvalidBandRingSeq : seq;
		gi.w = w;
		gi.h = h;
		gi.activeRect = activeAr;
		gi.receivedYTex = recYCodeTex;
		gi.cleanYTex = curHasClean ? curCleanTex : nullptr;
		gi.hasCleanSplit = curHasClean;
		gi.prevPeak.cleanTex = prevCleanTex;
		gi.prevPeak.cleanSeq = prevCleanSeq;
		gi.prevPeak.isExactCopyOfCurrent = (!perPictureOnly && activeIn.codingGrid.valid && activeIn.codingGrid.exactCopyFracPrev1 >= 0.999);
		gi.prevPeak.cameraHomography = prevCamH;
		gi.nextPeak.cleanTex = nextCleanTex;
		gi.nextPeak.cleanSeq = nextCleanSeq;
		gi.nextPeak.cameraHomography = nextCamH;
		gi.stepCameraHomography = prevCamH;
		gi.motionVecTex = gpu_->motionVecAtlasTex;
		gi.motionMetaTex = gpu_->motionMetaAtlasTex;
		gi.motionMetaFbSlotMask = fbSlotMask;
		gi.explicitFocusChangeCells = targetMasks.focusChangePtr; // Owner 12-05: explicitDefocusedCells stays nullptr!
		gi.p11FocusConfidence = targetMasks.inFocusConfPtr;
		gi.faceMask = targetMasks.facePtr;
		gi.fastObjectMaskTex = sharedFoMaskTex;
		gi.fastObjectMask = (sharedFoMaskTex != nullptr) ? nullptr : targetMasks.fastObjPtr;
		gi.hasStepPrior = !perPictureOnly && activeIn.hasStepPrior;
		gi.estimatedStepDelta = effEstimatedStepDelta;
		gi.transformIdentified8x8 = (!perPictureOnly && activeIn.codingGrid.valid &&
			activeIn.codingGrid.detectedPeriodX == 8 && activeIn.codingGrid.detectedPeriodY == 8);
		gi.isCutOrSpanInvalid = isCut;
		gi.isFlash = isFlash;
		gi.fadeKeep = fadeKeep;
		gi.isPulldownRepeat = effectiveCadenceRepeat || perPictureOnly;
		gi.cacheCurBandsInRing = !perPictureOnly;
		gi.frameRole = !perPictureOnly ? activeIn.role.role : QualityPattern::FrameRole::Unknown;
		gi.isConfirmedPeak = !perPictureOnly && activeIn.role.isConfirmedPeak;

		Gpu::GpuFrameOutput go{};
		go.outputYTex = outYCodeTex;
		go.tdDeltaTex = tdDeltaTex;
		go.readbackCellDiagnostics = false;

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
		if (allowLateCarryByVram && !perPictureOnly && !effectiveCadenceRepeat)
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
			// Acquire optional shared kP10cGrainSplitChroma for current chroma plane(s) at chromaStage.
			VpSkeleton::AcquireResult p10cRes0;
			VpSkeleton::AcquireResult p10cRes1;
			const GrainSplit::Gpu::Frame* p10cFrame0 = nullptr;
			const GrainSplit::Gpu::Frame* p10cFrame1 = nullptr;
			if (!perPictureOnly && curMemo.Valid() && seq != 0u && cw > 0 && ch > 0)
			{
				const uint8_t chromaStage = (rebased && declaredHost_ != nullptr &&
					VpRebase::OwnerFills::HasPublishedRebasedPlane(seq, 1, source.planes[1].texture, cw, ch, declaredHost_))
					? VpRebase::OwnerFills::RebasedStage()
					: uint8_t(0);
				const double rawChromaScale = GrainPreserve::GrainScale(1080.0 * static_cast<double>(ch) / static_cast<double>((std::max)(1, h)));
				const double chromaScale = GrainSplit::Gpu::ScaleRepresentable(rawChromaScale)
					? rawChromaScale
					: (std::max)(0.5, std::floor(rawChromaScale * 8.0 + 0.5) / 8.0);
				const int expectedChromaB = GrainSplit::Gpu::BlockFor(chromaScale);
				GrainSplit::Gpu::ActiveRect chromaGsRect;
				if (!activeAr.Empty() && (activeAr.x0 > 0 || activeAr.y0 > 0 || activeAr.x1 < w || activeAr.y1 < h))
				{
					chromaGsRect.x0 = (activeAr.x0 * cw) / w;
					chromaGsRect.y0 = (activeAr.y0 * ch) / h;
					chromaGsRect.x1 = (std::min)(cw, (activeAr.x1 * cw + w - 1) / w);
					chromaGsRect.y1 = (std::min)(ch, (activeAr.y1 * ch + h - 1) / h);
				}
				const bool floatChroma = (source.planes[1].texture->params.format != nullptr &&
					source.planes[1].texture->params.format->type == PL_FMT_FLOAT);
				if (semiPlanarUv)
				{
					const VpSkeleton::VariantKey pairKey = GrainSplit::Gpu::ChromaPairVariantFor(
						cw, ch, chromaScale, cfg.sourceBits, chromaGsRect, chromaStage);
					VpSkeleton::AcquireResult pairRes = curMemo.memo->Acquire(
						VpSkeleton::kP10cGrainSplitChroma, seq, VpSkeleton::AcquireForm::Gpu, pairKey);
					if (pairRes.Ok() && pairRes.gpu.resource != nullptr)
					{
						const GrainSplit::Gpu::ChromaPairFrame* pair = GrainSplit::Gpu::ChromaPairFrameOf(pairRes);
						const bool floatCompact = (pair != nullptr && floatChroma &&
							(pair->cb.storage == GrainSplit::Storage::Compact || pair->cr.storage == GrainSplit::Storage::Compact));
						if (!floatCompact && pair != nullptr &&
							GrainSplit::Gpu::Fits(&pair->cb, cw, ch, expectedChromaB, chromaScale, cuC, 0, seq, chromaGsRect) &&
							GrainSplit::Gpu::Fits(&pair->cr, cw, ch, expectedChromaB, chromaScale, cuC, 1, seq, chromaGsRect))
						{
							p10cRes0 = std::move(pairRes);
							p10cFrame0 = &pair->cb;
							p10cFrame1 = &pair->cr;
						}
					}
					if (p10cFrame0 == nullptr || p10cFrame1 == nullptr)
					{
						const VpSkeleton::VariantKey k0 = GrainSplit::Gpu::ChromaVariantFor(
							1, cw, ch, chromaScale, cfg.sourceBits, chromaGsRect, chromaStage);
						const VpSkeleton::VariantKey k1 = GrainSplit::Gpu::ChromaVariantFor(
							2, cw, ch, chromaScale, cfg.sourceBits, chromaGsRect, chromaStage);
						p10cRes0 = curMemo.memo->Acquire(VpSkeleton::kP10cGrainSplitChroma, seq, VpSkeleton::AcquireForm::Gpu, k0);
						p10cRes1 = curMemo.memo->Acquire(VpSkeleton::kP10cGrainSplitChroma, seq, VpSkeleton::AcquireForm::Gpu, k1);
						const GrainSplit::Gpu::Frame* c0 = GrainSplit::Gpu::FrameOf(p10cRes0);
						const GrainSplit::Gpu::Frame* c1 = GrainSplit::Gpu::FrameOf(p10cRes1);
						const bool fc = floatChroma && ((c0 && c0->storage == GrainSplit::Storage::Compact) ||
						                                (c1 && c1->storage == GrainSplit::Storage::Compact));
						if (!fc &&
							GrainSplit::Gpu::Fits(c0, cw, ch, expectedChromaB, chromaScale, cuC, 0, seq, chromaGsRect) &&
							GrainSplit::Gpu::Fits(c1, cw, ch, expectedChromaB, chromaScale, cuC, 1, seq, chromaGsRect))
						{
							p10cFrame0 = c0;
							p10cFrame1 = c1;
						}
					}
				}
				else if (source.num_planes == 3 && source.planes[2].texture != nullptr)
				{
					int dummyCrBits = cfg.sourceBits;
					double cuCr = 0.0;
					ResolveTdPlaneCodeDomain(source.planes[2].texture, source.repr.bits, dummyCrBits, cuCr);
					const bool floatCr = (source.planes[2].texture->params.format != nullptr &&
						source.planes[2].texture->params.format->type == PL_FMT_FLOAT);
					const VpSkeleton::VariantKey k0 = GrainSplit::Gpu::ChromaVariantFor(
						1, cw, ch, chromaScale, cfg.sourceBits, chromaGsRect, chromaStage);
					const VpSkeleton::VariantKey k1 = GrainSplit::Gpu::ChromaVariantFor(
						2, cw, ch, chromaScale, cfg.sourceBits, chromaGsRect, chromaStage);
					p10cRes0 = curMemo.memo->Acquire(VpSkeleton::kP10cGrainSplitChroma, seq, VpSkeleton::AcquireForm::Gpu, k0);
					p10cRes1 = curMemo.memo->Acquire(VpSkeleton::kP10cGrainSplitChroma, seq, VpSkeleton::AcquireForm::Gpu, k1);
					const GrainSplit::Gpu::Frame* c0 = GrainSplit::Gpu::FrameOf(p10cRes0);
					const GrainSplit::Gpu::Frame* c1 = GrainSplit::Gpu::FrameOf(p10cRes1);
					const bool fc = (floatChroma && c0 && c0->storage == GrainSplit::Storage::Compact) ||
					                (floatCr && c1 && c1->storage == GrainSplit::Storage::Compact);
					if (!fc && cuCr > 0.0 &&
						GrainSplit::Gpu::Fits(c0, cw, ch, expectedChromaB, chromaScale, cuC, 0, seq, chromaGsRect) &&
						GrainSplit::Gpu::Fits(c1, cw, ch, expectedChromaB, chromaScale, cuCr, 0, seq, chromaGsRect))
					{
						p10cFrame0 = c0;
						p10cFrame1 = c1;
					}
				}
			}
			const bool haveP10c = (p10cFrame0 != nullptr && p10cFrame1 != nullptr);

			pl_tex curUvCodeTex = nullptr;
			pl_tex cleanUvCodeTex = nullptr;
			pl_tex codedDeltaTex = nullptr;
			pl_tex outDelivUvTex = nullptr;
			if (Gpu::Detail::EnsureTex(gpu, gpu_->curUvCodeTex, cw, ch, fmtRG32, true, true, false, false) &&
				(!haveP10c || Gpu::Detail::EnsureTex(gpu, gpu_->cleanUvCodeTex, cw, ch, fmtRG32, true, true, false, false)) &&
				Gpu::Detail::EnsureTex(gpu, gpu_->codedDeltaTex, cw, ch, fmtRG32, true, true, false, false) &&
				Gpu::Detail::EnsureTex(gpu, gpu_->outDelivUvTex, cw, ch, fmtRGBA32, true, true, false, false))
			{
				curUvCodeTex = gpu_->curUvCodeTex;
				cleanUvCodeTex = haveP10c ? gpu_->cleanUvCodeTex : nullptr;
				codedDeltaTex = gpu_->codedDeltaTex;
				outDelivUvTex = gpu_->outDelivUvTex;
			}

			if (curUvCodeTex != nullptr && codedDeltaTex != nullptr && outDelivUvTex != nullptr)
			{
				const std::string baseChHdr = VpvGpu::DefineInt("TD_BR_CW", cw) + VpvGpu::DefineInt("TD_BR_CH", ch) +
					VpvGpu::DefineInt("TD_BR_SEMIPLANAR", semiPlanarUv ? 1 : 0);
				std::string upChHdr = baseChHdr;
				float uCuCF = static_cast<float>(cuC);
				float uSwapF = swapUv ? 1.0f : 0.0f;
				float uSwapP10cF = (semiPlanarUv && swapUv) ? 1.0f : 0.0f;
				pl_shader_var repVars[2] = {
					VpvGpu::Var("u_code_unit_c", &uCuCF),
					VpvGpu::Var("u_swap_uv", &uSwapF)
				};
				pl_shader_var upVars[3] = {
					VpvGpu::Var("u_code_unit_c", &uCuCF),
					VpvGpu::Var("u_swap_uv", &uSwapF),
					VpvGpu::Var("u_swap_uv_p10c", &uSwapP10cF)
				};
				std::vector<pl_shader_desc> upDescs;
				if (semiPlanarUv)
				{
					upDescs.push_back(VpvGpu::Sampled("src_uv", source.planes[1].texture));
				}
				else
				{
					upDescs.push_back(VpvGpu::Sampled("src_cb", source.planes[1].texture));
					upDescs.push_back(VpvGpu::Sampled("src_cr", source.planes[2].texture));
				}
				upDescs.push_back(VpvGpu::Storage("out_uv_codes", curUvCodeTex));
				if (cleanUvCodeTex != nullptr)
				{
					upChHdr += VpvGpu::DefineInt("TD_BR_HAS_P10C", 1);
					upChHdr += GrainSplit::Gpu::ViewGlsl(p10cFrame0->storage, p10cFrame0->codeUnit);
					upChHdr += GrainSplit::Gpu::ViewGlslCr(p10cFrame1->storage, p10cFrame1->codeUnit);
					GrainSplit::Gpu::BindView(*p10cFrame0, upDescs);
					GrainSplit::Gpu::BindViewCr(*p10cFrame1, upDescs);
					upDescs.push_back(VpvGpu::Storage("out_clean_uv_codes", cleanUvCodeTex));
				}
				const bool unpackedUv = VpvGpu::PassWithParamSsboOverflow(
					gpu, dispatch, gpu_->bridgeSsboPool,
					semiPlanarUv ? "td_stage4_unpack_uv_semi" : "td_stage4_unpack_uv_planar",
					upChHdr, kShaderUnpackChromaCodesBody,
					upDescs.data(), static_cast<int>(upDescs.size()), upVars, cleanUvCodeTex != nullptr ? 3 : 2,
					Gpu::Detail::GroupsFor(cw, 16), Gpu::Detail::GroupsFor(ch, 16), 0, 16, 16);

				if (unpackedUv)
				{
					++totalDispatches;
					pl_tex prevUvTex = nullptr;
					uint64_t prevUvSeq = 0;
					if (!perPictureOnly)
					{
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
					}

					const int freshLumaK = (go.lumaActiveRefCount > 0)
						? go.lumaActiveRefCount
						: ((go.activeRefCount > 0u) ? gpu_->lumaEngine.LastLumaActiveRefCount() : 0);
					const bool hasFreshLumaExports = (freshLumaK > 0);
					RefRole lumaRoles[3] = { RefRole::PrevPeak, RefRole::NextPeak, RefRole::Carry };
					if (hasFreshLumaExports)
					{
						for (int ri = 0; ri < 3; ++ri)
						{
							const int lr = (go.lumaActiveRefCount > 0)
								? go.lumaRefRoles[ri]
								: gpu_->lumaEngine.LastLumaRefRole(ri);
							if (lr >= 0 && lr <= static_cast<int>(RefRole::Carry))
								lumaRoles[ri] = static_cast<RefRole>(lr);
						}
					}

					Gpu::ChromaGpuInput ci{};
					ci.seq = gi.seq;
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
					ci.cleanUvTex = cleanUvCodeTex;
					ci.hasCleanSplit = (cleanUvCodeTex != nullptr);
					ci.prevPeak.cleanUvTex = prevUvTex;
					if (prevUvTex != nullptr)
						ci.prevPeak.SetCleanSeq(prevUvSeq);
					ci.prevPeak.isExactCopyOfCurrent = gi.prevPeak.isExactCopyOfCurrent;
					if (prevCamH.valid)
					{
						ci.prevPeak.cameraHomography = prevCamH;
						ci.prevPeak.hasCameraHomography = true;
					}
					if (nextCamH.valid)
					{
						ci.nextPeak.cameraHomography = nextCamH;
						ci.nextPeak.hasCameraHomography = true;
					}
					ci.motionVecTex = gpu_->motionVecAtlasTex;
					ci.motionMetaTex = gpu_->motionMetaAtlasTex;
					ci.motionMetaFbSlotMask = fbSlotMask;
					ci.explicitFocusChangeCells = targetMasks.focusChangePtr;
					ci.p11FocusConfidence = targetMasks.inFocusConfPtr;
					ci.faceMask = targetMasks.facePtr;
					ci.fastObjectMaskTex = sharedFoMaskTex;
					ci.fastObjectMask = (sharedFoMaskTex != nullptr) ? nullptr : targetMasks.fastObjPtr;
					ci.hasStepPrior = gi.hasStepPrior;
					ci.estimatedStepDelta = gi.estimatedStepDelta;
					ci.transformIdentified8x8 = gi.transformIdentified8x8;
					ci.isCutOrSpanInvalid = isCut;
					ci.isFlash = isFlash;
					ci.fadeKeep = fadeKeep;
					ci.isPulldownRepeat = gi.isPulldownRepeat;
					ci.isAnchorFrame = gi.isConfirmedPeak;
					ci.lumaCellWeightsTex = hasFreshLumaExports
						? ((go.lumaCellWeightsTex != nullptr) ? go.lumaCellWeightsTex : gpu_->lumaEngine.LastLumaCellWeightsTex())
						: nullptr;
					ci.lumaCellDiagCTex = hasFreshLumaExports
						? ((go.lumaCellDiagCTex != nullptr) ? go.lumaCellDiagCTex : gpu_->lumaEngine.LastLumaCellDiagCTex())
						: nullptr;
					ci.lumaMotionGateTex = hasFreshLumaExports
						? ((go.lumaMotionGateTex != nullptr) ? go.lumaMotionGateTex : gpu_->lumaEngine.LastLumaMotionGateTex())
						: nullptr;
					ci.lumaFocusMapTex = hasFreshLumaExports
						? ((go.lumaFocusMapTex != nullptr) ? go.lumaFocusMapTex : gpu_->lumaEngine.LastLumaFocusMapTex())
						: nullptr;
					ci.lumaRefRoles = hasFreshLumaExports ? lumaRoles : nullptr;
					ci.lumaActiveRefCount = freshLumaK;
					ci.frameRole = gi.frameRole;

					Gpu::ChromaGpuOutput co{};
					co.outCodedDeltaTex = codedDeltaTex;
					co.outDeliveredUvTex = outDelivUvTex;

					const bool chromaOk = gpu_->chromaEngine.ProcessChromaGpu(gpu, dispatch, ci, co, &gpu_->arena, &standIns_);
					if (syncFallback)
						syncFallback(gpu_->arena.FrameDecision());
					if (chromaOk && co.succeeded)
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
								gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_repack_uv_semi", baseChHdr, kShaderRepackChromaPlanesBody,
								rpDescs, 2, repVars, 2, Gpu::Detail::GroupsFor(cw, 16), Gpu::Detail::GroupsFor(ch, 16), 0, 16, 16);
						}
						else
						{
							pl_shader_desc rpDescs[3] = {
								VpvGpu::Sampled("in_uv_codes", outDelivUvTex),
								VpvGpu::Storage("out_plane_cb", gpu_->outPlanes[slotIdx][1]),
								VpvGpu::Storage("out_plane_cr", gpu_->outPlanes[slotIdx][2])
							};
							repackedUv = VpvGpu::PassWithParamSsboOverflow(
								gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_repack_uv_planar", baseChHdr, kShaderRepackChromaPlanesBody,
								rpDescs, 3, repVars, 2, Gpu::Detail::GroupsFor(cw, 16), Gpu::Detail::GroupsFor(ch, 16), 0, 16, 16);
						}
						if (repackedUv)
						{
							++totalDispatches;
							for (int p = 1; p < source.num_planes; ++p)
								result.planes[p].texture = gpu_->outPlanes[slotIdx][p];
							chromaApplied = true;
						}
					}

					// Save already-unpacked clean/received UV codes into 2-slot history ring without re-unpacking raw source.planes.
					if (!perPictureOnly && !effectiveCadenceRepeat)
					{
						LiveGpuRuntime::ChromaHistSlot& dstHist = gpu_->chromaHist[static_cast<size_t>(gpu_->chromaHistWrite)];
						if (Gpu::Detail::EnsureTex(gpu, dstHist.uvTex, cw, ch, fmtRG32, true, true, false, false))
						{
							pl_tex histSrcUv = (cleanUvCodeTex != nullptr) ? cleanUvCodeTex : curUvCodeTex;
							pl_shader_desc hDescs[2] = {
								VpvGpu::Sampled("in_uv_codes", histSrcUv),
								VpvGpu::Storage("out_uv_codes", dstHist.uvTex)
							};
							const std::string copyHdr = VpvGpu::DefineInt("TD_BR_CW", cw) + VpvGpu::DefineInt("TD_BR_CH", ch);
							if (VpvGpu::PassWithParamSsboOverflow(
								gpu, dispatch, gpu_->bridgeSsboPool, "td_stage4_copy_hist_uv", copyHdr, kShaderCopyUvCodesBody,
								hDescs, 2, nullptr, 0, Gpu::Detail::GroupsFor(cw, 16), Gpu::Detail::GroupsFor(ch, 16), 0, 16, 16))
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

		// Update VramUsers heldBytes after persistent allocations settle.
		const VpSkeleton::VramUser vUser = LiveGpuRuntime::MakeHostVramUser(
			w, h, cw, ch, delivFmt, codedSub, cfg);
		VpSkeleton::VramUsers::Instance().MarkActive(this, VpSkeleton::kUserTemporalDetail, true);
		VpSkeleton::VramUsers::Instance().Declare(this, vUser, gpu_->TotalAllocatedPersistentBytes());
		gpu_->vramDeclared = true;

		if (!perPictureOnly && !effectiveCadenceRepeat && slotIdx == 0)
		{
			lastMainHistorySeq_ = seq;
			hasMainHistorySeq_ = true;
			lastMainOutPlanes_ = chromaApplied ? source.num_planes : 1;
		}

		// SEAM-25: Publish updated live engine product snapshot for downstream consumers (ReadToday).
		LiveTdProductInputs pubIn = lastProductInputs_;
		pubIn.settings = lastRuntimeSettings_;
		pubIn.originalPathway = false;
		pubIn.wiredToLiveRenderer = true;
		pubIn.picturePassConnected = true;
		pubIn.mapsValid = true;
		pubIn.deltaValid = true;
		pubIn.blocksValid = true;
		pubIn.memoryValid = gpu_->lumaEngine.HasCarry();
		pubIn.refinedFieldValid = hasPrevMotion || hasNextMotion || prevCamH.valid || nextCamH.valid;
		lastProductInputs_ = pubIn;
		snapshot_ = BuildLiveTdProductSnapshot(pubIn);
		if (snapshot_.engineRequested)
			TdProducts::PublishLiveSnapshot(snapshot_.snapshot);

		gpu_->lastDispatches = static_cast<uint64_t>(totalDispatches);
		gpu_->lastBandRingHits = go.bandRingHits;
		gpu_->lastBandRingMisses = go.bandRingMisses;
		gpu_->lastActiveRefs = go.activeRefCount;
		gpu_->lastLateCarryApplied = false;

		char sumBuf[192] = {};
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
