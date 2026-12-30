// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Complete C++14 D3D11/libplacebo compute implementation for PlayerUpsampleUndoGpu.
// Uses DISTINCT VRAM user ID VpSkeleton::kUserChromaUndo (NEVER kUserBasicChroma).
// Uses 16-bit integer texture (PL_FMT_UNORM 16-bit, NOT half float) per 2026-12-26 RELEASE.
// Matches CflModule::Release ownerGpu guard, IEEE-754 bit-pattern NaN/Inf guards,
// and device-recreate safety.
// ZERO LAW-0 / LAW-1b / LAW-2 code.

#include "PlayerUpsampleUndoGpu.h"

#include <VP-V/core/VramUsers.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>
#include <libplacebo/shaders.h>

#include <algorithm>
#include <cassert>

namespace Vpv
{
	namespace Chroma
	{
		namespace
		{
			const char* const kGlslSamplePickBody = R"GLSL(
ivec2 c = ivec2(gl_GlobalInvocationID.xy);
if (c.x >= u_coded.x || c.y >= u_coded.y)
    return;
if (u_deliv_hi.x <= u_deliv_lo.x || u_deliv_hi.y <= u_deliv_lo.y)
    return;
vec2 f = vec2(u_deliv) / vec2(u_coded);
// Inverse of BuildAxisWeights (PlayerUpsampleUndo.h:320-326) in luma-pixel coordinates.
vec2 dPos = floor((vec2(c) + vec2(0.5)) * f + u_shift);
ivec2 d = ivec2(dPos);
ivec2 delivMax = max(ivec2(0), u_deliv - ivec2(1));
ivec2 actLo = clamp(u_deliv_lo, ivec2(0), delivMax);
ivec2 actHi = max(actLo, clamp(u_deliv_hi - ivec2(1), ivec2(0), delivMax));
// F1-04: Clamp active coded samples to active delivered span, and bar samples strictly to their own bar side.
if (c.x < u_coded_lo.x)
    d.x = clamp(d.x, 0, max(0, actLo.x - 1));
else if (c.x >= u_coded_hi.x)
    d.x = clamp(d.x, min(delivMax.x, actHi.x + 1), delivMax.x);
else
    d.x = clamp(d.x, actLo.x, actHi.x);
if (c.y < u_coded_lo.y)
    d.y = clamp(d.y, 0, max(0, actLo.y - 1));
else if (c.y >= u_coded_hi.y)
    d.y = clamp(d.y, min(delivMax.y, actHi.y + 1), delivMax.y);
else
    d.y = clamp(d.y, actLo.y, actHi.y);
float cb = texelFetch(t_deliv_cb, d, 0).x;
float cr = texelFetch(t_deliv_cr, d, 0).x;
bool finCb = (floatBitsToUint(cb) & 0x7fffffffu) < 0x7f800000u;
bool finCr = (floatBitsToUint(cr) & 0x7fffffffu) < 0x7f800000u;
imageStore(o_coded_cb, c, vec4(finCb ? cb : 0.0));
imageStore(o_coded_cr, c, vec4(finCr ? cr : 0.0));
)GLSL";

                        // F1-02: Real GPU round-trip check for NearestRepeat: forward-map each delivered active cell
                        // back to its coded cell using the exact siting-aware BuildAxisWeights formula and write 1.0
                        // to revertedMask whenever |U(D(c)) - c| > u_bound or a value is non-finite.
                        const char* const kGlslRoundTripCheckBody = R"GLSL(
ivec2 d = ivec2(gl_GlobalInvocationID.xy);
if (d.x >= u_deliv.x || d.y >= u_deliv.y)
    return;
bool inActive = (d.x >= u_deliv_lo.x && d.x < u_deliv_hi.x &&
                 d.y >= u_deliv_lo.y && d.y < u_deliv_hi.y);
if (!inActive) {
    imageStore(o_reverted_mask, d, vec4(0.0));
    return;
}
vec2 srcFactor = vec2(u_deliv) / vec2(u_coded);
vec2 u = (vec2(d) + vec2(0.5) - u_shift) / srcFactor - vec2(0.5);
ivec2 cMax = max(ivec2(0), u_coded - ivec2(1));
ivec2 cLo = clamp(u_coded_lo, ivec2(0), cMax);
ivec2 cHi = max(cLo, clamp(u_coded_hi - ivec2(1), ivec2(0), cMax));
ivec2 c = clamp(ivec2(floor(u + vec2(0.5))), cLo, cHi);
float dCb = texelFetch(t_deliv_cb, d, 0).x;
float dCr = texelFetch(t_deliv_cr, d, 0).x;
float rCb = texelFetch(t_coded_cb, c, 0).x;
float rCr = texelFetch(t_coded_cr, c, 0).x;
bool fin = ((floatBitsToUint(dCb) & 0x7fffffffu) < 0x7f800000u) &&
           ((floatBitsToUint(dCr) & 0x7fffffffu) < 0x7f800000u) &&
           ((floatBitsToUint(rCb) & 0x7fffffffu) < 0x7f800000u) &&
           ((floatBitsToUint(rCr) & 0x7fffffffu) < 0x7f800000u);
float err = max(abs(rCb - dCb), abs(rCr - dCr));
float fail = (!fin || err > u_bound) ? 1.0 : 0.0;
imageStore(o_reverted_mask, d, vec4(fail));
)GLSL";

			pl_tex EnsureStorageTex(pl_gpu gpu, pl_tex& slot, int w, int h, pl_fmt fmt, bool blitDst = false)
			{
				if (slot && slot->params.w == w && slot->params.h == h && slot->params.format == fmt && slot->params.blit_dst == blitDst)
					return slot;
				if (slot)
					pl_tex_destroy(gpu, &slot);
				pl_tex_params p = {};
				p.w = w;
				p.h = h;
				p.format = fmt;
				p.sampleable = true;
				p.storable = true;
				p.blit_src = true;
				p.blit_dst = blitDst;
				slot = pl_tex_create(gpu, &p);
				return slot;
			}
		} // namespace

		struct PlayerUpsampleUndoGpu::Impl
		{
			pl_gpu ownerGpu = nullptr;
			pl_tex codedCb = nullptr;
			pl_tex codedCr = nullptr;
			pl_tex revertedMask = nullptr;
			int codedW = 0;
			int codedH = 0;
			int delivW = 0;
			int delivH = 0;
		};

		PlayerUpsampleUndoGpu::~PlayerUpsampleUndoGpu()
		{
			assert(m_impl == nullptr && "Call Release(gpu) before ~PlayerUpsampleUndoGpu()");
			delete m_impl;
		}

		UndoGpuConstants PlayerUpsampleUndoGpu::BuildConstants(
			const UndoParams& params, int deliveredW, int deliveredH, int codedW, int codedH)
		{
			UndoGpuConstants cb;
			cb.deliveredW = static_cast<uint32_t>((std::max)(0, deliveredW));
			cb.deliveredH = static_cast<uint32_t>((std::max)(0, deliveredH));
			cb.codedW = static_cast<uint32_t>((std::max)(0, codedW));
			cb.codedH = static_cast<uint32_t>((std::max)(0, codedH));
                        const SourceGeometry::ChromaSitingKind resolvedSiting =
                                SourceGeometry::ResolveChromaSiting(params.chain.statedSiting, params.chain.isBt2020Pq);
                        const int rawBitDepth = params.chain.deliveredBitDepth > 0 ? params.chain.deliveredBitDepth : 10;
                        const uint32_t clampedBitDepth = static_cast<uint32_t>((std::max)(8, (std::min)(16, rawBitDepth)));
                        cb.sitingKind =
                                (static_cast<uint32_t>(resolvedSiting) & 0xFFu) |
                                (params.chain.isBt2020Pq ? 0x100u : 0u) |
                                (clampedBitDepth << 16);
                        double shiftX = 0.0, shiftY = 0.0;
                        detail::CanonicalShiftLumaPx(resolvedSiting, shiftX, shiftY, params.chain.isBt2020Pq);
                        const int lW = (params.lumaWidth > 0) ? params.lumaWidth : static_cast<int>(cb.deliveredW);
                        const int lH = (params.lumaHeight > 0) ? params.lumaHeight : static_cast<int>(cb.deliveredH);
                        const bool validLumaRect =
                                (params.activeLumaRect.right > params.activeLumaRect.left) &&
                                (params.activeLumaRect.bottom > params.activeLumaRect.top);
                        const double aL = validLumaRect ? static_cast<double>(params.activeLumaRect.left) : 0.0;
                        const double aR = validLumaRect ? static_cast<double>(params.activeLumaRect.right) : static_cast<double>(lW);
                        const double aT = validLumaRect ? static_cast<double>(params.activeLumaRect.top) : 0.0;
                        const double aB = validLumaRect ? static_cast<double>(params.activeLumaRect.bottom) : static_cast<double>(lH);
                        int dxLo = validLumaRect ? params.activeLumaRect.left : 0;
                        int dxHi = validLumaRect ? params.activeLumaRect.right : static_cast<int>(cb.deliveredW);
                        int dyLo = validLumaRect ? params.activeLumaRect.top : 0;
                        int dyHi = validLumaRect ? params.activeLumaRect.bottom : static_cast<int>(cb.deliveredH);
                        if (cb.deliveredW > 0 && cb.deliveredH > 0 && lW > 0 && lH > 0 &&
                                (static_cast<int>(cb.deliveredW) != lW || static_cast<int>(cb.deliveredH) != lH))
                        {
                                ChromaSiting::SubsampledActiveSpan(aL, aR, lW, static_cast<int>(cb.deliveredW), shiftX, dxLo, dxHi);
                                ChromaSiting::SubsampledActiveSpan(aT, aB, lH, static_cast<int>(cb.deliveredH), shiftY, dyLo, dyHi);
                        }
                        cb.activeDelivLoX = dxLo;
                        cb.activeDelivLoY = dyLo;
                        cb.activeDelivHiX = dxHi;
                        cb.activeDelivHiY = dyHi;
			cb.filterKind = static_cast<uint32_t>(params.chain.estimatedPlayerFilter);
                        int cxLo = 0, cxHi = static_cast<int>(cb.codedW);
                        int cyLo = 0, cyHi = static_cast<int>(cb.codedH);
                        if (cb.codedW > 0 && cb.codedH > 0 && lW > 0 && lH > 0)
                        {
                                ChromaSiting::SubsampledActiveSpan(aL, aR, lW, static_cast<int>(cb.codedW), shiftX, cxLo, cxHi);
                                ChromaSiting::SubsampledActiveSpan(aT, aB, lH, static_cast<int>(cb.codedH), shiftY, cyLo, cyHi);
                        }
                        cb.activeCodedLoX = cxLo;
                        cb.activeCodedLoY = cyLo;
                        cb.activeCodedHiX = cxHi;
                        cb.activeCodedHiY = cyHi;
			cb.roundingBound = static_cast<float>(DerivedRoundingBoundCodes(params.chain.deliveredBitDepth, params.regLambda));
			cb.regLambda = static_cast<float>(params.regLambda);
			return cb;
		}

		bool PlayerUpsampleUndoGpu::DispatchSamplePickAndCheck(
			pl_gpu gpu,
			pl_dispatch dispatch,
			pl_tex deliveredCb,
			pl_tex deliveredCr,
			const UndoGpuConstants& cb,
			pl_tex& outCodedCb,
			pl_tex& outCodedCr,
			pl_tex& outRevertedMask)
		{
			m_lastError.clear();
			m_usedUnorm16 = false;
			if (!gpu || !dispatch || !deliveredCb || !deliveredCr)
			{
				m_lastError = "null gpu/dispatch/input texture";
				return false;
			}
			if (cb.codedW == 0 || cb.codedH == 0 || cb.deliveredW == 0 || cb.deliveredH == 0)
			{
				m_lastError = "zero frame dimensions";
				return false;
			}
			if (cb.activeDelivHiX <= cb.activeDelivLoX || cb.activeDelivHiY <= cb.activeDelivLoY)
			{
				m_lastError = "degenerate active rect (activeDelivHi <= activeDelivLo)";
				return false;
			}
                        // F1-02: Only NearestRepeat sample-pick is implemented on GPU; explicitly reject other filters.
                        if (cb.filterKind != static_cast<uint32_t>(SourceGeometry::PlayerChromaFilter::NearestRepeat))
                        {
                                m_lastError = "unsupported player chroma undo filter on GPU (only NearestRepeat is implemented)";
                                return false;
                        }

			// Device-recreate safety: if pl_gpu changed, drop stale handles without dereferencing dead gpu.
			if (m_impl && m_impl->ownerGpu && m_impl->ownerGpu != gpu)
			{
				if (m_declaredBytes > 0)
				{
					VpSkeleton::VramUsers::Instance().Withdraw(this, VpSkeleton::kUserChromaUndo);
					m_declaredBytes = 0;
				}
				delete m_impl;
				m_impl = nullptr;
			}
			if (!m_impl)
			{
				m_impl = new Impl();
				m_impl->ownerGpu = gpu;
			}

                        // F1-03: Preserve BTB/WTW/HDR for PL_FMT_FLOAT inputs by selecting PL_FMT_FLOAT 32-bit;
                        // retain 16-bit integer UNORM strictly for UNORM inputs (NEVER half float).
                        const bool inputIsFloat =
                                (deliveredCb->params.format && deliveredCb->params.format->type == PL_FMT_FLOAT) ||
                                (deliveredCr->params.format && deliveredCr->params.format->type == PL_FMT_FLOAT);
			const pl_fmt_caps rwCaps = static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE);
			const pl_fmt_caps maskCaps = static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_BLITTABLE);
                        pl_fmt fmtC = nullptr;
                        if (inputIsFloat)
			{
                                fmtC = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32, rwCaps);
			}
			else
			{
                                fmtC = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 16, 16, rwCaps);
                                if (fmtC)
                                        m_usedUnorm16 = true;
                                else
                                        fmtC = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32, rwCaps);
			}
			const pl_fmt fmtMask = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 8, 8, maskCaps);
			if (!fmtC || !fmtMask)
			{
				m_lastError = "missing unorm16/float32 or unorm8 clearable storable format";
				return false;
			}

			if (!EnsureStorageTex(gpu, m_impl->codedCb, static_cast<int>(cb.codedW), static_cast<int>(cb.codedH), fmtC) ||
			    !EnsureStorageTex(gpu, m_impl->codedCr, static_cast<int>(cb.codedW), static_cast<int>(cb.codedH), fmtC) ||
			    !EnsureStorageTex(gpu, m_impl->revertedMask, static_cast<int>(cb.deliveredW), static_cast<int>(cb.deliveredH), fmtMask, true))
			{
				m_lastError = "failed to allocate undo storage textures";
				return false;
			}
                        // Zero-initialize revertedMask before the round-trip check pass (no uninitialized VRAM ever exposed).
			const float kZeroMask[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
			pl_tex_clear(gpu, m_impl->revertedMask, kZeroMask);

			m_impl->codedW = static_cast<int>(cb.codedW);
			m_impl->codedH = static_cast<int>(cb.codedH);
			m_impl->delivW = static_cast<int>(cb.deliveredW);
			m_impl->delivH = static_cast<int>(cb.deliveredH);

			const uint64_t bytes =
				VpSkeleton::TexBytesOf(m_impl->codedCb) +
				VpSkeleton::TexBytesOf(m_impl->codedCr) +
				VpSkeleton::TexBytesOf(m_impl->revertedMask);
			if (bytes != m_declaredBytes)
			{
				VpSkeleton::VramUser u;
				u.id = VpSkeleton::kUserChromaUndo;
				u.name = VpSkeleton::VramUserName(VpSkeleton::kUserChromaUndo);
				u.tier = VpSkeleton::Tier::T1;
				u.levels.push_back(bytes);
				VpSkeleton::VramUsers::Instance().Declare(this, u, bytes);
				m_declaredBytes = bytes;
			}

                        // Resolve canonical siting shift for GPU shader.
                        const uint32_t rawSiting = cb.sitingKind & 0xFFu;
                        const bool isBt2020Pq = (cb.sitingKind & 0x100u) != 0;
                        uint32_t bitDepth = (cb.sitingKind >> 16) & 0xFFFFu;
                        if (bitDepth == 0)
                                bitDepth = 10u;
                        else if (bitDepth < 8u)
                                bitDepth = 8u;
                        else if (bitDepth > 16u)
                                bitDepth = 16u;
                        double shiftXd = 0.0, shiftYd = 0.0;
                        detail::CanonicalShiftLumaPx(
                                static_cast<SourceGeometry::ChromaSitingKind>(rawSiting), shiftXd, shiftYd, isBt2020Pq);

			int uCoded[2] = { static_cast<int>(cb.codedW), static_cast<int>(cb.codedH) };
			int uDeliv[2] = { static_cast<int>(cb.deliveredW), static_cast<int>(cb.deliveredH) };
			int uDelivLo[2] = { cb.activeDelivLoX, cb.activeDelivLoY };
			int uDelivHi[2] = { cb.activeDelivHiX, cb.activeDelivHiY };
                        int uCodedLo[2] = {
                                cb.activeCodedLoX,
                                cb.activeCodedLoY
                        };
                        int uCodedHi[2] = {
                                (cb.activeCodedHiX > cb.activeCodedLoX) ? cb.activeCodedHiX : static_cast<int>(cb.codedW),
                                (cb.activeCodedHiY > cb.activeCodedLoY) ? cb.activeCodedHiY : static_cast<int>(cb.codedH)
                        };
                        float uShift[2] = { static_cast<float>(shiftXd), static_cast<float>(shiftYd) };
                        const float fullSpan = static_cast<float>((1u << bitDepth) - 1u);
                        float uBound = cb.roundingBound / fullSpan;

                        auto makeVar = [](pl_var var, void* data) {
                                pl_shader_var v = {};
                                v.var = var;
                                v.data = data;
                                v.dynamic = true;
                                return v;
                        };

                        // Pass 1: siting-aware sample pick with active coded/delivered bar bounds.
                        {
                                pl_shader sh = pl_dispatch_begin(dispatch);
                                if (!sh)
                                {
                                        m_lastError = "pl_dispatch_begin failed (sample pick)";
                                        return false;
                                }
                                sh_require(sh, PL_SHADER_SIG_NONE, 0, 0);
                                if (!sh_try_compute(sh, 8, 8, false, 0))
                                {
                                        pl_dispatch_abort(dispatch, &sh);
                                        m_lastError = "compute shaders unsupported on device";
                                        return false;
                                }

                                sh_desc(sh, { "t_deliv_cb", PL_DESC_SAMPLED_TEX, PL_DESC_ACCESS_READONLY }, deliveredCb);
                                sh_desc(sh, { "t_deliv_cr", PL_DESC_SAMPLED_TEX, PL_DESC_ACCESS_READONLY }, deliveredCr);
                                sh_desc(sh, { "o_coded_cb", PL_DESC_STORAGE_IMG, PL_DESC_ACCESS_WRITEONLY }, m_impl->codedCb);
                                sh_desc(sh, { "o_coded_cr", PL_DESC_STORAGE_IMG, PL_DESC_ACCESS_WRITEONLY }, m_impl->codedCr);
                                sh_var(sh, makeVar(pl_var_ivec2("u_coded"), uCoded));
                                sh_var(sh, makeVar(pl_var_ivec2("u_deliv"), uDeliv));
                                sh_var(sh, makeVar(pl_var_ivec2("u_deliv_lo"), uDelivLo));
                                sh_var(sh, makeVar(pl_var_ivec2("u_deliv_hi"), uDelivHi));
                                sh_var(sh, makeVar(pl_var_ivec2("u_coded_lo"), uCodedLo));
                                sh_var(sh, makeVar(pl_var_ivec2("u_coded_hi"), uCodedHi));
                                sh_var(sh, makeVar(pl_var_vec2("u_shift"), uShift));
                                GLSL("%s", kGlslSamplePickBody);

                                pl_dispatch_compute_params cp = {};
                                cp.shader = &sh;
                                cp.dispatch_size[0] = static_cast<int>((cb.codedW + 7u) / 8u);
                                cp.dispatch_size[1] = static_cast<int>((cb.codedH + 7u) / 8u);
                                cp.dispatch_size[2] = 1;
                                if (!pl_dispatch_compute(dispatch, &cp))
                                {
                                        m_lastError = "pl_dispatch_compute failed (sample pick)";
                                        return false;
                                }
                        }

                        // Pass 2: real GPU round-trip truth check writing 1.0 to revertedMask on mismatch.
			{
                                pl_shader sh = pl_dispatch_begin(dispatch);
                                if (!sh)
                                {
                                        m_lastError = "pl_dispatch_begin failed (round-trip check)";
                                        return false;
                                }
                                sh_require(sh, PL_SHADER_SIG_NONE, 0, 0);
                                if (!sh_try_compute(sh, 8, 8, false, 0))
                                {
                                        pl_dispatch_abort(dispatch, &sh);
                                        m_lastError = "compute shaders unsupported on device";
                                        return false;
                                }

                                sh_desc(sh, { "t_deliv_cb", PL_DESC_SAMPLED_TEX, PL_DESC_ACCESS_READONLY }, deliveredCb);
                                sh_desc(sh, { "t_deliv_cr", PL_DESC_SAMPLED_TEX, PL_DESC_ACCESS_READONLY }, deliveredCr);
                                sh_desc(sh, { "t_coded_cb", PL_DESC_SAMPLED_TEX, PL_DESC_ACCESS_READONLY }, m_impl->codedCb);
                                sh_desc(sh, { "t_coded_cr", PL_DESC_SAMPLED_TEX, PL_DESC_ACCESS_READONLY }, m_impl->codedCr);
                                sh_desc(sh, { "o_reverted_mask", PL_DESC_STORAGE_IMG, PL_DESC_ACCESS_WRITEONLY }, m_impl->revertedMask);
                                sh_var(sh, makeVar(pl_var_ivec2("u_coded"), uCoded));
                                sh_var(sh, makeVar(pl_var_ivec2("u_deliv"), uDeliv));
                                sh_var(sh, makeVar(pl_var_ivec2("u_deliv_lo"), uDelivLo));
                                sh_var(sh, makeVar(pl_var_ivec2("u_deliv_hi"), uDelivHi));
                                sh_var(sh, makeVar(pl_var_ivec2("u_coded_lo"), uCodedLo));
                                sh_var(sh, makeVar(pl_var_ivec2("u_coded_hi"), uCodedHi));
                                sh_var(sh, makeVar(pl_var_vec2("u_shift"), uShift));
                                sh_var(sh, makeVar(pl_var_float("u_bound"), &uBound));
                                GLSL("%s", kGlslRoundTripCheckBody);

                                pl_dispatch_compute_params cp = {};
                                cp.shader = &sh;
                                cp.dispatch_size[0] = static_cast<int>((cb.deliveredW + 7u) / 8u);
                                cp.dispatch_size[1] = static_cast<int>((cb.deliveredH + 7u) / 8u);
                                cp.dispatch_size[2] = 1;
                                if (!pl_dispatch_compute(dispatch, &cp))
                                {
                                        m_lastError = "pl_dispatch_compute failed (round-trip check)";
                                        return false;
                                }
			}

			outCodedCb = m_impl->codedCb;
			outCodedCr = m_impl->codedCr;
			outRevertedMask = m_impl->revertedMask;
			return true;
		}

		void PlayerUpsampleUndoGpu::Release(pl_gpu gpu)
		{
			if (m_impl && gpu && (!m_impl->ownerGpu || m_impl->ownerGpu == gpu))
			{
				Impl& m = *m_impl;
				for (pl_tex* t : { &m.codedCb, &m.codedCr, &m.revertedMask })
				{
					if (*t)
						pl_tex_destroy(gpu, t);
				}
			}
			if (m_declaredBytes > 0)
			{
				VpSkeleton::VramUsers::Instance().Withdraw(this, VpSkeleton::kUserChromaUndo);
				m_declaredBytes = 0;
			}
			delete m_impl;
			m_impl = nullptr;
		}
	} // namespace Chroma
} // namespace Vpv
