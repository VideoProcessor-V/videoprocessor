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
ivec2 hi = max(u_deliv_lo, u_deliv_hi - ivec2(1));
ivec2 d = clamp(ivec2(floor((vec2(c) + vec2(0.5)) * f)), u_deliv_lo, hi);
float cb = texelFetch(t_deliv_cb, d, 0).x;
float cr = texelFetch(t_deliv_cr, d, 0).x;
bool finCb = (floatBitsToUint(cb) & 0x7fffffffu) < 0x7f800000u;
bool finCr = (floatBitsToUint(cr) & 0x7fffffffu) < 0x7f800000u;
imageStore(o_coded_cb, c, vec4(finCb ? cb : 0.0));
imageStore(o_coded_cr, c, vec4(finCr ? cr : 0.0));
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
			cb.activeDelivLoX = params.activeLumaRect.left;
			cb.activeDelivLoY = params.activeLumaRect.top;
			cb.activeDelivHiX = params.activeLumaRect.right;
			cb.activeDelivHiY = params.activeLumaRect.bottom;
			cb.filterKind = static_cast<uint32_t>(params.chain.estimatedPlayerFilter);
			cb.sitingKind = static_cast<uint32_t>(
				SourceGeometry::ResolveChromaSiting(params.chain.statedSiting, params.chain.isBt2020Pq));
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

			// 2026-12-26 RELEASE: prefer 16-bit integer texture (PL_FMT_UNORM 16-bit), NEVER half float.
			const pl_fmt_caps rwCaps = static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE);
			const pl_fmt_caps maskCaps = static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_BLITTABLE);
			pl_fmt fmtC = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 16, 16, rwCaps);
			if (fmtC)
			{
				m_usedUnorm16 = true;
			}
			else
			{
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
			// Zero-initialize revertedMask every dispatch (no uninitialized VRAM ever exposed).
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

			pl_shader sh = pl_dispatch_begin(dispatch);
			if (!sh)
			{
				m_lastError = "pl_dispatch_begin failed";
				return false;
			}
			sh_require(sh, PL_SHADER_SIG_NONE, 0, 0);
			if (!sh_try_compute(sh, 8, 8, false, 0))
			{
				pl_dispatch_abort(dispatch, &sh);
				m_lastError = "compute shaders unsupported on device";
				return false;
			}

			int uCoded[2] = { static_cast<int>(cb.codedW), static_cast<int>(cb.codedH) };
			int uDeliv[2] = { static_cast<int>(cb.deliveredW), static_cast<int>(cb.deliveredH) };
			int uDelivLo[2] = { cb.activeDelivLoX, cb.activeDelivLoY };
			int uDelivHi[2] = { cb.activeDelivHiX, cb.activeDelivHiY };

			pl_shader_var vCoded = {};
			vCoded.var = pl_var_ivec2("u_coded");
			vCoded.data = uCoded;
			pl_shader_var vDeliv = {};
			vDeliv.var = pl_var_ivec2("u_deliv");
			vDeliv.data = uDeliv;
			pl_shader_var vLo = {};
			vLo.var = pl_var_ivec2("u_deliv_lo");
			vLo.data = uDelivLo;
			pl_shader_var vHi = {};
			vHi.var = pl_var_ivec2("u_deliv_hi");
			vHi.data = uDelivHi;

			sh_desc(sh, { "t_deliv_cb", PL_DESC_SAMPLED_TEX, PL_DESC_ACCESS_READONLY }, deliveredCb);
			sh_desc(sh, { "t_deliv_cr", PL_DESC_SAMPLED_TEX, PL_DESC_ACCESS_READONLY }, deliveredCr);
			sh_desc(sh, { "o_coded_cb", PL_DESC_STORAGE_IMG, PL_DESC_ACCESS_WRITEONLY }, m_impl->codedCb);
			sh_desc(sh, { "o_coded_cr", PL_DESC_STORAGE_IMG, PL_DESC_ACCESS_WRITEONLY }, m_impl->codedCr);
			sh_var(sh, vCoded);
			sh_var(sh, vDeliv);
			sh_var(sh, vLo);
			sh_var(sh, vHi);
			GLSL("%s", kGlslSamplePickBody);

			pl_dispatch_compute_params cp = {};
			cp.shader = &sh;
			cp.dispatch_size[0] = static_cast<int>((cb.codedW + 7u) / 8u);
			cp.dispatch_size[1] = static_cast<int>((cb.codedH + 7u) / 8u);
			cp.dispatch_size[2] = 1;
			const bool ok = pl_dispatch_compute(dispatch, &cp);
			if (!ok)
			{
				m_lastError = "pl_dispatch_compute failed";
				return false;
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
