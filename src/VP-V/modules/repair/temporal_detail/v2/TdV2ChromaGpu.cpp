// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Out-of-line chroma GLSL shaders and GPU chroma fusion implementations for TdV2ChromaGpu.h.
//
// TABLE OF CONTENTS (see temporal_detail/v2/README.md for preset matrix & calling guide):
//   - ChromaShaders namespace:
//       Tap caches, norm16 RG16/RGBA16 pack/unpack & sited coordinate helpers
//       PASS C0          : Sited reduction of delivered YUV/RGB -> coded chroma grid (0 dispatches when native)
//       PASS C1A         : Packed RG32F tight-LDS bicubic / SC-09 LDS bilinear warp
//       PASS C1B/C1C     : Separable L/M/H split, SC-07 half-res L + full-res M/H, Branch-A coarse-only
//       PASS C2A/C2EB/C2B: Parallel Cb+Cr Chan-Pebay stats, radix median EB prior, solve (skipped when SC-12 lean)
//       PASS C3          : Coded-grid chroma blend + per-corner Huber + Parseval bound
//       PASS C4/C4B/C5   : Fused Layer-4 TdGuardPort + smooth guard + LM-only + counter summary
//   - ChromaGpuDetail namespace: BuildChromaArenaRequests, BuildChromaArenaRequestsForConfig (RG16 L + RGBA16 MH)
//   - TdV2ChromaGpuEngine: lifecycle, ArenaRequestsForConfig, VRAM estimators, ProcessChromaGpu() orchestration
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>

namespace TdV2
{
namespace Gpu
{
	// Width of chCounterSummaryTex_: texels 0-1 = C5 live summary, texel 2 = P-TD2 D1 anchor held-out veto count.
	constexpr int kChCounterTexW = 3;

	namespace ChromaShaders
	{
		// Exact U2 BandFromBase L/M/H tap arrays for coded-grid chroma (sigmaFine = 1.0, sigmaBase = 2.5).
		const std::string& CachedChromaBandTapsHeader()
		{
			static const std::string cached = []() -> std::string {
				const auto tFine = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaFine, 3.0, true, 0.0);
				const auto tBase = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaBase, 3.0, true, 0.0);
				const int rFine = static_cast<int>(tFine.size() / 2);
				const int rBase = static_cast<int>(tBase.size() / 2);

				std::string s;
				s += VpvGpu::DefineInt("TD_RAD_FINE", rFine);
				s += VpvGpu::DefineInt("TD_RAD_BASE", rBase);
				s += VpvGpu::ConstArray("TD_TAP_FINE", static_cast<int>(tFine.size()),
					[&](int i) { return tFine[static_cast<size_t>(i)]; });
				s += VpvGpu::ConstArray("TD_TAP_BASE", static_cast<int>(tBase.size()),
					[&](int i) { return tBase[static_cast<size_t>(i)]; });
				return s;
			}();
			return cached;
		}

		std::string BuildChromaBandTapsHeader()
		{
			return CachedChromaBandTapsHeader();
		}

		// Pass 3A (SC-07): Exact U2 BandFromBase HalfSigma(kSigmaBase) taps for half-res RealTime Chroma L band (M & H stay 100% full coded res!).
		const std::string& CachedChromaHalfBaseTapHeader()
		{
			static const std::string cached = []() -> std::string {
				const double hsBase = VpUnit::BandFromBase::HalfSigma(VpUnit::BandFromBase::kSigmaBase);
				const auto tHBase = VpUnit::BandFromBase::Taps<double>(hsBase, 3.0, true, 0.0);
				const int rHBase = static_cast<int>(tHBase.size() / 2);
				std::string s;
				s += VpvGpu::DefineInt("TD_RAD_CH_HBASE", rHBase);
				s += VpvGpu::ConstArray("TD_TAP_CH_HBASE", static_cast<int>(tHBase.size()),
					[&](int i) { return tHBase[static_cast<size_t>(i)]; });
				return s;
			}();
			return cached;
		}

		std::string BuildChromaHalfBaseTapHeader()
		{
			return CachedChromaHalfBaseTapHeader();
		}

		// Pass 3A (SC-06 + SC-07): Chroma L band fetch helper supporting full-res or half-res L and optional RG16 norm16 unpack.
		extern const char* const kChromaLFetchHelper = R"GLSL(
vec2 td_ch_unpack_l(vec2 raw)
{
    return vec2(td_unpack_band_l(raw.x), td_unpack_band_l(raw.y));
}

vec2 td_ch_pack_l(vec2 val)
{
    return vec2(td_pack_band_l(val.x), td_pack_band_l(val.y));
}

vec4 td_ch_pack_mh(vec4 v)
{
#if defined(TD_CH_MH_NORM16) && TD_CH_MH_NORM16
#if defined(TD_CH_HALF_L) && TD_CH_HALF_L
    return vec4(td_pack_band_l(v.x), td_pack_band_l(v.y), td_pack_band_s(v.z), td_pack_band_s(v.w));
#else
    return vec4(td_pack_band_s(v.x), td_pack_band_s(v.y), td_pack_band_s(v.z), td_pack_band_s(v.w));
#endif
#else
    return v;
#endif
}

vec4 td_ch_unpack_mh(vec4 raw)
{
#if defined(TD_CH_MH_NORM16) && TD_CH_MH_NORM16
#if defined(TD_CH_HALF_L) && TD_CH_HALF_L
    return vec4(td_unpack_band_l(raw.x), td_unpack_band_l(raw.y), td_unpack_band_s(raw.z), td_unpack_band_s(raw.w));
#else
    return vec4(td_unpack_band_s(raw.x), td_unpack_band_s(raw.y), td_unpack_band_s(raw.z), td_unpack_band_s(raw.w));
#endif
#else
    return raw;
#endif
}

vec4 td_ch_pack_tmp(vec4 v)
{
#if defined(TD_CH_MH_NORM16) && TD_CH_MH_NORM16
    return vec4(td_pack_band_s(v.x), td_pack_band_s(v.y), td_pack_band_l(v.z), td_pack_band_l(v.w));
#else
    return v;
#endif
}

vec4 td_ch_unpack_tmp(vec4 raw)
{
#if defined(TD_CH_MH_NORM16) && TD_CH_MH_NORM16
    return vec4(td_unpack_band_s(raw.x), td_unpack_band_s(raw.y), td_unpack_band_l(raw.z), td_unpack_band_l(raw.w));
#else
    return raw;
#endif
}

vec2 td_ch_fetch_l(sampler2D lTex, ivec2 p, ivec4 cHalfActive)
{
#if defined(TD_CH_HALF_L) && TD_CH_HALF_L
    vec2 hc = (vec2(p) - vec2(0.5)) / 2.0;
    vec2 lo = vec2(cHalfActive.xy);
    vec2 hi = vec2(max(cHalfActive.xy, cHalfActive.zw - ivec2(1)));
    vec2 cl = clamp(hc, lo, hi);
    ivec2 i0 = ivec2(floor(cl));
    ivec2 i1 = min(ivec2(hi), i0 + ivec2(1));
    vec2 f = cl - vec2(i0);
    vec2 v00 = td_ch_unpack_l(texelFetch(lTex, ivec2(i0.x, i0.y), 0).xy);
    vec2 v10 = td_ch_unpack_l(texelFetch(lTex, ivec2(i1.x, i0.y), 0).xy);
    vec2 v01 = td_ch_unpack_l(texelFetch(lTex, ivec2(i0.x, i1.y), 0).xy);
    vec2 v11 = td_ch_unpack_l(texelFetch(lTex, ivec2(i1.x, i1.y), 0).xy);
    vec2 top = v00 + (v10 - v00) * f.x;
    vec2 bot = v01 + (v11 - v01) * f.x;
    return top * (1.0 - f.y) + bot * f.y;
#else
    return td_ch_unpack_l(texelFetch(lTex, p, 0).xy);
#endif
}
)GLSL";

		// Shared sited coordinate helpers (exact algebraic match to SitingSpec::CodedToLumaX/Y & LumaToCodedX/Y).
		extern const char* const kSitedCoordHelpers = R"GLSL(
float td_coded_to_luma_x(float cx)
{
    float s = (TD_CSUB_X > 1) ? u_cshift_x : 0.0;
    return (cx + 0.5) * float(TD_CSUB_X) - 0.5 + s;
}

float td_coded_to_luma_y(float cy)
{
    float s = (TD_CSUB_Y > 1) ? u_cshift_y : 0.0;
    return (cy + 0.5) * float(TD_CSUB_Y) - 0.5 + s;
}

float td_luma_to_coded_x(float lx)
{
    float s = (TD_CSUB_X > 1) ? u_cshift_x : 0.0;
    return (lx + 0.5 - s) / float(TD_CSUB_X) - 0.5;
}

float td_luma_to_coded_y(float ly)
{
    float s = (TD_CSUB_Y > 1) ? u_cshift_y : 0.0;
    return (ly + 0.5 - s) / float(TD_CSUB_Y) - 0.5;
}

ivec2 td_coded_to_luma_cell(ivec2 cp)
{
    float lx = td_coded_to_luma_x(float(cp.x));
    float ly = td_coded_to_luma_y(float(cp.y));
    int cx = clamp(max(0, int(floor(lx))) / TD_CELL_PX, 0, TD_CW - 1);
    int cy = clamp(max(0, int(floor(ly))) / TD_CELL_PX, 0, TD_CH - 1);
    return ivec2(cx, cy);
}
)GLSL";

		// ---- PASS C0: Sited Reduction of Delivered YUV (RG32F) or RGB (RGBA32F) -> Coded Grid (RG32F) ----
		// Skipped completely (0 dispatches) when deliveredFormat is YUV and codedSubsampling == deliveredSubsampling!
		extern const char* const kPassChromaReduceHeader = R"GLSL(
vec2 td_fetch_deliv_uv(ivec2 q)
{
#if TD_REDUCE_FROM_RGB
    vec3 rgb = texelFetch(src_deliv, q, 0).xyz;
    if (td_is_bad(rgb.x) || td_is_bad(rgb.y) || td_is_bad(rgb.z))
        return vec2(u_mid_code, u_mid_code);
    float y = u_kr * rgb.x + u_kg * rgb.y + u_kb * rgb.z;
    float denB = 2.0 * (1.0 - u_kb);
    float denR = 2.0 * (1.0 - u_kr);
    float cb = (denB > TD_NUM_FLOOR) ? (u_mid_code + (rgb.z - y) / denB) : u_mid_code;
    float cr = (denR > TD_NUM_FLOOR) ? (u_mid_code + (rgb.x - y) / denR) : u_mid_code;
    return vec2(cb, cr);
#else
    vec2 uv = texelFetch(src_deliv, q, 0).xy;
    return vec2(td_is_bad(uv.x) ? u_mid_code : uv.x, td_is_bad(uv.y) ? u_mid_code : uv.y);
#endif
}
)GLSL";

		extern const char* const kPassChromaReduce = R"GLSL(
ivec2 cp = ivec2(gl_GlobalInvocationID.xy);
if (cp.x >= TD_CH_W || cp.y >= TD_CH_H)
    return;

int dax0 = int(round(u_dax0));
int day0 = int(round(u_day0));
int dax1 = int(round(u_dax1));
int day1 = int(round(u_day1));
int dAw = max(1, dax1 - dax0);
int dAh = max(1, day1 - day0);

float lx = (float(cp.x) + 0.5) * float(TD_CSUB_X) - 0.5 + ((TD_CSUB_X > 1) ? u_cshift_x : 0.0);
float ly = (float(cp.y) + 0.5) * float(TD_CSUB_Y) - 0.5 + ((TD_CSUB_Y > 1) ? u_cshift_y : 0.0);
float dsx = (TD_DSUB_X > 1) ? u_dshift_x : 0.0;
float dsy = (TD_DSUB_Y > 1) ? u_dshift_y : 0.0;
float dxLocal = (lx + 0.5 - dsx) / float(TD_DSUB_X) - 0.5 - float(dax0);
float dyLocal = (ly + 0.5 - dsy) / float(TD_DSUB_Y) - 0.5 - float(day0);

vec2 outUv = vec2(u_mid_code);
if (dxLocal >= 1.0 && dyLocal >= 1.0 && dxLocal < float(dAw) - 2.0 && dyLocal < float(dAh) - 2.0)
{
    ivec2 i0 = ivec2(floor(vec2(dxLocal, dyLocal)));
    vec4 wx = td_cubic_weights(dxLocal - float(i0.x));
    vec4 wy = td_cubic_weights(dyLocal - float(i0.y));
    vec2 acc = vec2(0.0);
    for (int j = 0; j < 4; ++j)
    {
        vec2 row = vec2(0.0);
        for (int i = 0; i < 4; ++i)
        {
            ivec2 gq = ivec2(dax0 + i0.x - 1 + i, day0 + i0.y - 1 + j);
            row += wx[i] * td_fetch_deliv_uv(gq);
        }
        acc += wy[j] * row;
    }
    outUv = acc;
}
else
{
    vec2 cl = clamp(vec2(dxLocal, dyLocal), vec2(0.0), vec2(float(dAw - 1), float(dAh - 1)));
    ivec2 i0 = ivec2(floor(cl));
    ivec2 i1 = min(ivec2(dAw - 1, dAh - 1), i0 + ivec2(1));
    vec2 f = cl - vec2(i0);
    vec2 v00 = td_fetch_deliv_uv(ivec2(dax0 + i0.x, day0 + i0.y));
    vec2 v10 = td_fetch_deliv_uv(ivec2(dax0 + i1.x, day0 + i0.y));
    vec2 v01 = td_fetch_deliv_uv(ivec2(dax0 + i0.x, day0 + i1.y));
    vec2 v11 = td_fetch_deliv_uv(ivec2(dax0 + i1.x, day0 + i1.y));
    vec2 top = v00 + (v10 - v00) * f.x;
    vec2 bot = v01 + (v11 - v01) * f.x;
    outUv = top * (1.0 - f.y) + bot * f.y;
}

imageStore(dst_coded, cp, vec4(outUv, 0.0, 0.0));
)GLSL";

		// ---- PASS C1A: Packed RG32F LDS Bicubic Warp with Scaled Luma Motion Vectors ----
		// Dispatch: ceil(TD_CH_W / 16) x ceil(TD_CH_H / 16), group 16x16.
		// Uses 24x24 vec2 LDS tile + 4x4 luma cell MV LDS cache so enableSmoothWarpVectors also hits LDS!
		extern const char* const kPassChromaWarpHeader = R"GLSL(
shared vec2 td_ch_sh_uv[24][25];
shared uint td_ch_any_bad;
shared float td_ch_mvx[16];
shared float td_ch_mvy[16];
shared uint td_ch_mvok[16];
shared int td_ch_mvcls[16];
shared int td_ch_tbase[4];
shared uint td_ch_lds_flags; // bit 0 = useLds, bit 1 = allSameMv

vec2 td_ch_cur_fallback(ivec2 gq)
{
    vec2 v = (u_same_ref_cur > 0.5) ? texelFetch(ref_uv, gq, 0).xy : texelFetch(cur_uv, gq, 0).xy;
    return vec2(td_is_bad(v.x) ? 0.0 : v.x, td_is_bad(v.y) ? 0.0 : v.y);
}

vec2 td_ch_fetch_active(ivec2 qLocal, ivec4 cActive, out bool isBad)
{
    ivec2 sz = cActive.zw - cActive.xy;
    ivec2 gq = cActive.xy + clamp(qLocal, ivec2(0), sz - ivec2(1));
    vec2 v = texelFetch(ref_uv, gq, 0).xy;
    if (td_is_bad(v.x) || td_is_bad(v.y))
    {
        isBad = true;
        return td_ch_cur_fallback(gq);
    }
    isBad = false;
    return v;
}

vec2 td_ch_bilinear_active(vec2 sLocal, ivec4 cActive, out bool anyBad)
{
    ivec2 sz = cActive.zw - cActive.xy;
    vec2 cl = clamp(sLocal, vec2(0.0), vec2(float(sz.x - 1), float(sz.y - 1)));
    ivec2 i0 = ivec2(floor(cl));
    ivec2 i1 = min(sz - ivec2(1), i0 + ivec2(1));
    vec2 f = cl - vec2(i0);
    bool b00 = false, b10 = false, b01 = false, b11 = false;
    vec2 v00 = td_ch_fetch_active(ivec2(i0.x, i0.y), cActive, b00);
    vec2 v10 = td_ch_fetch_active(ivec2(i1.x, i0.y), cActive, b10);
    vec2 v01 = td_ch_fetch_active(ivec2(i0.x, i1.y), cActive, b01);
    vec2 v11 = td_ch_fetch_active(ivec2(i1.x, i1.y), cActive, b11);
    anyBad = b00 || b10 || b01 || b11;
    vec2 top = v00 + (v10 - v00) * f.x;
    vec2 bot = v01 + (v11 - v01) * f.x;
    return top * (1.0 - f.y) + bot * f.y;
}

void td_ch_bicubic_direct(vec2 sLocal, ivec4 cActive, ivec2 p, out vec2 outUv, out int outFlags)
{
    ivec2 sz = cActive.zw - cActive.xy;
    outFlags = 0;
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
    if (sLocal.x >= 0.0 && sLocal.y >= 0.0 && sLocal.x <= float(sz.x - 1) && sLocal.y <= float(sz.y - 1))
    {
        bool anyBad = false;
        vec2 bv = td_ch_bilinear_active(sLocal, cActive, anyBad);
        bool isBorder = !(sLocal.x >= 1.0 && sLocal.y >= 1.0 && sLocal.x < float(sz.x) - 2.0 && sLocal.y < float(sz.y) - 2.0);
        int bBit = isBorder ? 2 : 0;
        if (td_is_bad(bv.x) || td_is_bad(bv.y))
        {
            outUv = td_ch_cur_fallback(p);
            outFlags = bBit | 4;
        }
        else
        {
            outUv = bv;
            outFlags = bBit | (anyBad ? 4 : 1);
        }
    }
    else
    {
        vec2 fb = (u_same_ref_cur > 0.5) ? texelFetch(ref_uv, p, 0).xy : texelFetch(cur_uv, p, 0).xy;
        bool anyBad = false;
        vec2 bv = td_ch_bilinear_active(sLocal, cActive, anyBad);
        outUv = vec2(td_is_bad(fb.x) ? bv.x : fb.x, td_is_bad(fb.y) ? bv.y : fb.y);
        outFlags = 0;
    }
#else
    if (sLocal.x >= 1.0 && sLocal.y >= 1.0 && sLocal.x < float(sz.x) - 2.0 && sLocal.y < float(sz.y) - 2.0)
    {
        ivec2 i0 = ivec2(floor(sLocal));
        vec4 wx = td_cubic_weights(sLocal.x - float(i0.x));
        vec4 wy = td_cubic_weights(sLocal.y - float(i0.y));
        bool anyBad = false;
        bool bBase = false;
        vec2 base = td_ch_fetch_active(i0, cActive, bBase);
        anyBad = bBase;
        vec2 acc = vec2(0.0);
        for (int j = 0; j < 4; ++j)
        {
            vec2 row = vec2(0.0);
            for (int i = 0; i < 4; ++i)
            {
                bool bt = false;
                vec2 tap = td_ch_fetch_active(ivec2(i0.x - 1 + i, i0.y - 1 + j), cActive, bt);
                anyBad = anyBad || bt;
                row += wx[i] * (tap - base);
            }
            acc += wy[j] * row;
        }
        acc += base;
        if (td_is_bad(acc.x) || td_is_bad(acc.y))
        {
            outUv = td_ch_cur_fallback(p);
            outFlags = 4;
        }
        else
        {
            outUv = acc;
            outFlags = anyBad ? 4 : 1;
        }
    }
    else if (sLocal.x >= 0.0 && sLocal.y >= 0.0 && sLocal.x <= float(sz.x - 1) && sLocal.y <= float(sz.y - 1))
    {
        bool anyBad = false;
        vec2 bv = td_ch_bilinear_active(sLocal, cActive, anyBad);
        if (td_is_bad(bv.x) || td_is_bad(bv.y))
        {
            outUv = td_ch_cur_fallback(p);
            outFlags = 2 | 4;
        }
        else
        {
            outUv = bv;
            outFlags = 2 | (anyBad ? 4 : 1);
        }
    }
    else
    {
        // Out-of-bounds landing: mirror CPU TdV2Chroma.h:544 (keep cur_uv fallback when finite, else clamped ref border), valid = 0.
        vec2 fb = (u_same_ref_cur > 0.5) ? texelFetch(ref_uv, p, 0).xy : texelFetch(cur_uv, p, 0).xy;
        bool anyBad = false;
        vec2 bv = td_ch_bilinear_active(sLocal, cActive, anyBad);
        outUv = vec2(td_is_bad(fb.x) ? bv.x : fb.x, td_is_bad(fb.y) ? bv.y : fb.y);
        outFlags = 0;
    }
#endif
}
)GLSL";

		extern const char* const kPassChromaWarp = R"GLSL(
ivec2 wg = ivec2(gl_WorkGroupID.xy);
ivec2 loc = ivec2(gl_LocalInvocationID.xy);
int tid = loc.y * 16 + loc.x;
int baseX = wg.x * 16;
int baseY = wg.y * 16;
ivec2 p = ivec2(baseX + loc.x, baseY + loc.y);

int cax0 = int(round(u_cax0));
int cay0 = int(round(u_cay0));
int cax1 = int(round(u_cax1));
int cay1 = int(round(u_cay1));
ivec4 cActive = ivec4(cax0, cay0, cax1, cay1);
bool validRect = (cax1 > cax0) && (cay1 > cay0);
int refIdx = int(round(u_ref_idx));
int motionSlot = clamp(int(round(u_motion_slot)), 0, 2);
bool flagsClear = (u_flags_clear > 0.5);
bool useH = (u_use_homography > 0.5);
bool enableSmoothWarp = (u_enable_smooth_warp > 0.5);

#if defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
if (!validRect || (baseX + 15 < cax0) || (baseX >= cax1) || (baseY + 15 < cay0) || (baseY >= cay1))
{
    if (p.x < TD_CH_W && p.y < TD_CH_H)
    {
        uint prevP = flagsClear ? 0u : uint(round(texelFetch(ref_flags_in, p, 0).x * 65535.0));
        uint np = td_pack_ref_flags(prevP, refIdx, 0);
        imageStore(warped_uv, p, vec4(0.0));
        imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
    }
    return;
}
#endif

// Workgroup-uniform 4x4 luma cell MV cache + 24x24 LDS tile eligibility (supports enableSmoothWarp == true!).
ivec2 c00 = td_coded_to_luma_cell(ivec2(min(TD_CH_W - 1, baseX), min(TD_CH_H - 1, baseY)));
ivec2 c11 = td_coded_to_luma_cell(ivec2(min(TD_CH_W - 1, baseX + 15), min(TD_CH_H - 1, baseY + 15)));
int minCx = max(0, c00.x - 1);
int maxCx = min(TD_CW - 1, c11.x + 1);
int minCy = max(0, c00.y - 1);
int maxCy = min(TD_CH - 1, c11.y + 1);
int spanX = maxCx - minCx + 1;
int spanY = maxCy - minCy + 1;
bool mvCacheOk = (spanX <= 4) && (spanY <= 4);
int mvCount = spanX * spanY;
if (mvCacheOk && tid < mvCount)
{
    int dy = tid / spanX;
    int dx = tid - dy * spanX;
    int ncx = minCx + dx;
    int ncy = minCy + dy;
    vec2 mv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + ncx, ncy), 0).xy;
    vec2 mm = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + ncx, ncy), 0).xy;
    bool ok = (mm.y >= 0.5) && !td_is_bad(mv.x) && !td_is_bad(mv.y);
    td_ch_mvx[tid] = ok ? mv.x : 0.0;
    td_ch_mvy[tid] = ok ? mv.y : 0.0;
    td_ch_mvok[tid] = ok ? 1u : 0u;
    td_ch_mvcls[tid] = int(round(mm.x));
}
memoryBarrierShared();
barrier();

if (tid == 0)
{
    uint ldsFl = 0u;
    int tbX = 0, tbY = 0;
    int tW = 24, tH = 24;
    if (mvCacheOk && validRect && !useH && mvCount > 0)
    {
        bool allOk = true;
        bool allSame = true;
        float refX = td_ch_mvx[0];
        float refY = td_ch_mvy[0];
        float minX = refX, maxX = refX, minY = refY, maxY = refY;
        for (int i = 0; i < mvCount; ++i)
        {
            if (td_ch_mvok[i] == 0u) { allOk = false; break; }
            float vx = td_ch_mvx[i];
            float vy = td_ch_mvy[i];
            if (vx != refX || vy != refY) allSame = false;
            minX = min(minX, vx); maxX = max(maxX, vx);
            minY = min(minY, vy); maxY = max(maxY, vy);
        }
        if (allOk)
        {
            float invSubX = 1.0 / float(TD_CSUB_X);
            float invSubY = 1.0 / float(TD_CSUB_Y);
            float cMinX = minX * invSubX; float cMaxX = maxX * invSubX;
            float cMinY = minY * invSubY; float cMaxY = maxY * invSubY;
            if (abs(cMinX) <= float(TD_CH_W) && abs(cMaxX) <= float(TD_CH_W) &&
                abs(cMinY) <= float(TD_CH_H) && abs(cMaxY) <= float(TD_CH_H))
            {
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
                tbX = int(floor(float(baseX - cax0) + cMinX));
                tbY = int(floor(float(baseY - cay0) + cMinY));
                int tMaxX = int(floor(float(baseX + 15 - cax0) + cMaxX)) + 1;
                int tMaxY = int(floor(float(baseY + 15 - cay0) + cMaxY)) + 1;
#else
                tbX = int(floor(float(baseX - cax0) + cMinX)) - 1;
                tbY = int(floor(float(baseY - cay0) + cMinY)) - 1;
                int tMaxX = int(floor(float(baseX + 15 - cax0) + cMaxX)) + 2;
                int tMaxY = int(floor(float(baseY + 15 - cay0) + cMaxY)) + 2;
#endif
                int reqW = tMaxX - tbX + 1;
                int reqH = tMaxY - tbY + 1;
                if (reqW > 0 && reqW <= 24 && reqH > 0 && reqH <= 24)
                {
                    tW = reqW;
                    tH = reqH;
                    ldsFl |= 1u;
                }
            }
            if (allSame)
                ldsFl |= 2u;
        }
    }
    td_ch_tbase[0] = tbX;
    td_ch_tbase[1] = tbY;
    td_ch_tbase[2] = tW;
    td_ch_tbase[3] = tH;
    td_ch_lds_flags = ldsFl;
    td_ch_any_bad = 0u;
}
memoryBarrierShared();
barrier();

uint ldsFlags = td_ch_lds_flags;
bool useLds = (ldsFlags & 1u) != 0u;
bool allSameMv = (ldsFlags & 2u) != 0u;
int tileBaseX = td_ch_tbase[0];
int tileBaseY = td_ch_tbase[1];
int tileW = td_ch_tbase[2];
int tileH = td_ch_tbase[3];
if (useLds)
{
    int tileN = tileW * tileH;
    for (int idx = tid; idx < tileN; idx += 256)
    {
        int ty = idx / tileW;
        int tx = idx - ty * tileW;
        bool bad = false;
        td_ch_sh_uv[ty][tx] = td_ch_fetch_active(ivec2(tileBaseX + tx, tileBaseY + ty), cActive, bad);
        if (bad)
            atomicOr(td_ch_any_bad, 1u);
    }
}
memoryBarrierShared();
barrier();

bool ldsClean = useLds && (td_ch_any_bad == 0u);

if (p.x >= TD_CH_W || p.y >= TD_CH_H)
    return;

uint prevPacked = flagsClear ? 0u : uint(round(texelFetch(ref_flags_in, p, 0).x * 65535.0));

if (!validRect || p.x < cax0 || p.x >= cax1 || p.y < cay0 || p.y >= cay1)
{
    vec2 fb = td_ch_cur_fallback(p);
    uint np = td_pack_ref_flags(prevPacked, refIdx, 0);
    imageStore(warped_uv, p, vec4(fb, 0.0, 0.0));
    imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
    return;
}

ivec2 lc = td_coded_to_luma_cell(p);
vec2 mvLuma = vec2(0.0);
int mvCls = 0;
bool mvValid = false;
bool mvBad = false;
if (mvCacheOk && lc.x >= minCx && lc.x <= maxCx && lc.y >= minCy && lc.y <= maxCy)
{
    int ci = (lc.y - minCy) * spanX + (lc.x - minCx);
    mvCls = td_ch_mvcls[ci];
    if (td_ch_mvok[ci] != 0u)
    {
        mvValid = true;
        mvLuma = vec2(td_ch_mvx[ci], td_ch_mvy[ci]);
    }
    else
    {
        vec2 mvRaw = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + lc.x, lc.y), 0).xy;
        vec2 mmRaw = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + lc.x, lc.y), 0).xy;
        mvValid = (mmRaw.y >= 0.5);
        mvLuma = mvRaw;
        mvBad = td_is_bad(mvRaw.x) || td_is_bad(mvRaw.y);
    }
}
else
{
    mvLuma = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + lc.x, lc.y), 0).xy;
    vec2 mvMeta = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + lc.x, lc.y), 0).xy;
    mvCls = int(round(mvMeta.x));
    mvValid = (mvMeta.y >= 0.5);
    mvBad = td_is_bad(mvLuma.x) || td_is_bad(mvLuma.y);
}

int extraBad = 0;
int selfRx = (p.x - cax0) - tileBaseX;
int selfRy = (p.y - cay0) - tileBaseY;
if (!(ldsClean && selfRx >= 0 && selfRx < tileW && selfRy >= 0 && selfRy < tileH))
{
    vec2 selfRef = texelFetch(ref_uv, p, 0).xy;
    extraBad = (td_is_bad(selfRef.x) || td_is_bad(selfRef.y)) ? 4 : 0;
}
// Only check cur_uv on the first ref pass (flagsClear == true); bit 512 is preserved in prevPacked for subsequent refs!
bool curPixelBad = false;
if (flagsClear)
{
    vec2 selfCurCheck = (u_same_ref_cur > 0.5) ? texelFetch(ref_uv, p, 0).xy : texelFetch(cur_uv, p, 0).xy;
    curPixelBad = td_is_bad(selfCurCheck.x) || td_is_bad(selfCurCheck.y);
}

if (!mvValid)
{
    vec2 fb = td_ch_cur_fallback(p);
    uint np = td_pack_ref_flags(prevPacked, refIdx, 0);
    if (extraBad != 0 || curPixelBad) np |= 512u;
    imageStore(warped_uv, p, vec4(fb, 0.0, 0.0));
    imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
    return;
}
)GLSL"
R"GLSL(
ivec2 sz = cActive.zw - cActive.xy;
vec2 sLocal = vec2(0.0);
if (useH && mvCls == TD_CLS_CAMERA)
{
    float lx = td_coded_to_luma_x(float(p.x));
    float ly = td_coded_to_luma_y(float(p.y));
    float hw = u_h6 * lx + u_h7 * ly + u_h8;
    float refLx = (abs(hw) > TD_HOMOGRAPHY_W_FLOOR) ? ((u_h0 * lx + u_h1 * ly + u_h2) / hw) : 0.0;
    float refLy = (abs(hw) > TD_HOMOGRAPHY_W_FLOOR) ? ((u_h3 * lx + u_h4 * ly + u_h5) / hw) : 0.0;
    bool hBad = td_is_bad(u_h0) || td_is_bad(u_h1) || td_is_bad(u_h2) ||
                td_is_bad(u_h3) || td_is_bad(u_h4) || td_is_bad(u_h5) ||
                td_is_bad(u_h6) || td_is_bad(u_h7) || td_is_bad(u_h8) ||
                td_is_bad(hw) || !(abs(hw) > TD_HOMOGRAPHY_W_FLOOR) || td_is_bad(refLx) || td_is_bad(refLy);
    if (hBad)
    {
        vec2 sr = texelFetch(ref_uv, p, 0).xy;
        vec2 cfb = td_ch_cur_fallback(p);
        vec2 fb = vec2(td_is_bad(sr.x) ? cfb.x : sr.x, td_is_bad(sr.y) ? cfb.y : sr.y);
        uint np = td_pack_ref_flags(prevPacked, refIdx, 4) | 512u;
        imageStore(warped_uv, p, vec4(fb, 0.0, 0.0));
        imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
        return;
    }
    sLocal = vec2(td_luma_to_coded_x(refLx) - float(cax0), td_luma_to_coded_y(refLy) - float(cay0));
}
else
{
    if (mvBad)
    {
        vec2 sr = texelFetch(ref_uv, p, 0).xy;
        vec2 cfb = td_ch_cur_fallback(p);
        vec2 fb = vec2(td_is_bad(sr.x) ? cfb.x : sr.x, td_is_bad(sr.y) ? cfb.y : sr.y);
        uint np = td_pack_ref_flags(prevPacked, refIdx, 4);
        if (extraBad != 0 || curPixelBad) np |= 512u;
        imageStore(warped_uv, p, vec4(fb, 0.0, 0.0));
        imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
        return;
    }
    if (enableSmoothWarp && !allSameMv)
    {
        float lx = td_coded_to_luma_x(float(p.x));
        float ly = td_coded_to_luma_y(float(p.y));
        float gx = (lx + 0.5) / float(TD_CELL_PX) - 0.5;
        float gy = (ly + 0.5) / float(TD_CELL_PX) - 0.5;
        int x0 = clamp(int(floor(gx)), 0, TD_CW - 1);
        int y0 = clamp(int(floor(gy)), 0, TD_CH - 1);
        int x1 = min(TD_CW - 1, x0 + 1);
        int y1 = min(TD_CH - 1, y0 + 1);
        float tx = clamp(gx - float(x0), 0.0, 1.0);
        float ty = clamp(gy - float(y0), 0.0, 1.0);
        bool cornersOk = false;
        vec2 c00m = vec2(0.0), c10m = vec2(0.0), c01m = vec2(0.0), c11m = vec2(0.0);
        if (mvCacheOk && x0 >= minCx && x1 <= maxCx && y0 >= minCy && y1 <= maxCy)
        {
            int i00 = (y0 - minCy) * spanX + (x0 - minCx);
            int i10 = (y0 - minCy) * spanX + (x1 - minCx);
            int i01 = (y1 - minCy) * spanX + (x0 - minCx);
            int i11 = (y1 - minCy) * spanX + (x1 - minCx);
            cornersOk = (td_ch_mvok[i00] != 0u) && (td_ch_mvok[i10] != 0u) &&
                        (td_ch_mvok[i01] != 0u) && (td_ch_mvok[i11] != 0u);
            if (cornersOk)
            {
                c00m = vec2(td_ch_mvx[i00], td_ch_mvy[i00]);
                c10m = vec2(td_ch_mvx[i10], td_ch_mvy[i10]);
                c01m = vec2(td_ch_mvx[i01], td_ch_mvy[i01]);
                c11m = vec2(td_ch_mvx[i11], td_ch_mvy[i11]);
            }
        }
        else
        {
            c00m = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + x0, y0), 0).xy;
            c10m = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + x1, y0), 0).xy;
            c01m = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + x0, y1), 0).xy;
            c11m = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + x1, y1), 0).xy;
            vec2 m00m = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + x0, y0), 0).xy;
            vec2 m10m = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + x1, y0), 0).xy;
            vec2 m01m = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + x0, y1), 0).xy;
            vec2 m11m = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + x1, y1), 0).xy;
            cornersOk = (m00m.y >= 0.5) && (m10m.y >= 0.5) && (m01m.y >= 0.5) && (m11m.y >= 0.5) &&
                        (!td_is_bad(c00m.x)) && (!td_is_bad(c00m.y)) &&
                        (!td_is_bad(c10m.x)) && (!td_is_bad(c10m.y)) &&
                        (!td_is_bad(c01m.x)) && (!td_is_bad(c01m.y)) &&
                        (!td_is_bad(c11m.x)) && (!td_is_bad(c11m.y));
        }
        if (cornersOk)
        {
            vec2 topM = c00m + (c10m - c00m) * tx;
            vec2 botM = c01m + (c11m - c01m) * tx;
            mvLuma = topM + (botM - topM) * ty;
        }
    }
    vec2 mvCoded = vec2(mvLuma.x / float(TD_CSUB_X), mvLuma.y / float(TD_CSUB_Y));
    sLocal = vec2(float(p.x - cax0), float(p.y - cay0)) + mvCoded;
}
vec2 outUv = vec2(0.0);
int outFlags = 0;

bool ldsInBounds = false;
ivec2 ldsI0 = ivec2(0);
int ldsRx = 0;
int ldsRy = 0;
#if !(defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP)
if (ldsClean &&
    sLocal.x >= 1.0 && sLocal.y >= 1.0 &&
    sLocal.x < float(sz.x) - 2.0 && sLocal.y < float(sz.y) - 2.0)
{
    ldsI0 = ivec2(floor(sLocal));
    ldsRx = (ldsI0.x - 1) - tileBaseX;
    ldsRy = (ldsI0.y - 1) - tileBaseY;
    ldsInBounds = (ldsRx >= 0 && ldsRx + 3 < tileW && ldsRy >= 0 && ldsRy + 3 < tileH);
}
#endif
if (ldsInBounds)
{
    vec4 wx = td_cubic_weights(sLocal.x - float(ldsI0.x));
    vec4 wy = td_cubic_weights(sLocal.y - float(ldsI0.y));
    vec2 base = td_ch_sh_uv[ldsRy + 1][ldsRx + 1];
    vec2 r0 = wx.x * (td_ch_sh_uv[ldsRy    ][ldsRx] - base) + wx.y * (td_ch_sh_uv[ldsRy    ][ldsRx + 1] - base) + wx.z * (td_ch_sh_uv[ldsRy    ][ldsRx + 2] - base) + wx.w * (td_ch_sh_uv[ldsRy    ][ldsRx + 3] - base);
    vec2 r1 = wx.x * (td_ch_sh_uv[ldsRy + 1][ldsRx] - base) + wx.z * (td_ch_sh_uv[ldsRy + 1][ldsRx + 2] - base) + wx.w * (td_ch_sh_uv[ldsRy + 1][ldsRx + 3] - base);
    vec2 r2 = wx.x * (td_ch_sh_uv[ldsRy + 2][ldsRx] - base) + wx.y * (td_ch_sh_uv[ldsRy + 2][ldsRx + 1] - base) + wx.z * (td_ch_sh_uv[ldsRy + 2][ldsRx + 2] - base) + wx.w * (td_ch_sh_uv[ldsRy + 2][ldsRx + 3] - base);
    vec2 r3 = wx.x * (td_ch_sh_uv[ldsRy + 3][ldsRx] - base) + wx.y * (td_ch_sh_uv[ldsRy + 3][ldsRx + 1] - base) + wx.z * (td_ch_sh_uv[ldsRy + 3][ldsRx + 2] - base) + wx.w * (td_ch_sh_uv[ldsRy + 3][ldsRx + 3] - base);
    vec2 acc = base + (wy.x * r0 + wy.y * r1 + wy.z * r2 + wy.w * r3);
    if (td_is_bad(acc.x) || td_is_bad(acc.y))
    {
        outUv = td_ch_cur_fallback(p);
        outFlags = 4;
    }
    else
    {
        outUv = acc;
        outFlags = 1;
    }
}
else if (ldsClean &&
         sLocal.x >= 0.0 && sLocal.y >= 0.0 &&
         sLocal.x <= float(sz.x - 1) && sLocal.y <= float(sz.y - 1))
{
    vec2 cl = clamp(sLocal, vec2(0.0), vec2(float(sz.x - 1), float(sz.y - 1)));
    ivec2 i0 = ivec2(floor(cl));
    ivec2 i1 = min(sz - ivec2(1), i0 + ivec2(1));
    int r0x = i0.x - tileBaseX;
    int r0y = i0.y - tileBaseY;
    int r1x = i1.x - tileBaseX;
    int r1y = i1.y - tileBaseY;
    if (r0x >= 0 && r1x < tileW && r0y >= 0 && r1y < tileH)
    {
        vec2 f = cl - vec2(i0);
        vec2 v00 = td_ch_sh_uv[r0y][r0x];
        vec2 v10 = td_ch_sh_uv[r0y][r1x];
        vec2 v01 = td_ch_sh_uv[r1y][r0x];
        vec2 v11 = td_ch_sh_uv[r1y][r1x];
        vec2 top = v00 + (v10 - v00) * f.x;
        vec2 bot = v01 + (v11 - v01) * f.x;
        vec2 bv = top * (1.0 - f.y) + bot * f.y;
        bool isBorder = !(sLocal.x >= 1.0 && sLocal.y >= 1.0 && sLocal.x < float(sz.x) - 2.0 && sLocal.y < float(sz.y) - 2.0);
        int bBit = isBorder ? 2 : 0;
        if (td_is_bad(bv.x) || td_is_bad(bv.y))
        {
            outUv = td_ch_cur_fallback(p);
            outFlags = bBit | 4;
        }
        else
        {
            outUv = bv;
            outFlags = bBit | 1;
        }
    }
    else
    {
        td_ch_bicubic_direct(sLocal, cActive, p, outUv, outFlags);
    }
}
else
{
    td_ch_bicubic_direct(sLocal, cActive, p, outUv, outFlags);
}

outFlags = outFlags | extraBad;
uint newPacked = td_pack_ref_flags(prevPacked, refIdx, outFlags);
if (extraBad != 0 || curPixelBad)
    newPacked |= 512u;
imageStore(warped_uv, p, vec4(outUv, 0.0, 0.0));
imageStore(ref_flags_out, p, vec4(float(newPacked) / 65535.0, 0.0, 0.0, 0.0));
)GLSL";

		// ---- PASS C1B & C1C: Packed RG32F Separable U2 BandFromBase L/M/H Split (Cb & Cr in ONE pass pair!) ----
		extern const char* const kPassChromaBandHHeader = R"GLSL(
shared vec2 td_ch_h[16][16 + 2 * TD_RAD_BASE + 1];
)GLSL";

		extern const char* const kPassChromaBandH = R"GLSL(
int baseX = int(gl_WorkGroupID.x) * 16;
int baseY = int(gl_WorkGroupID.y) * 16;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
ivec2 p = ivec2(baseX + lx, baseY + ly);

int cax0 = int(round(u_cax0));
int cay0 = int(round(u_cay0));
int cax1 = int(round(u_cax1));
int cay1 = int(round(u_cay1));
bool validRect = (cax1 > cax0) && (cay1 > cay0);
int xMin = cax0;
int xMax = max(cax0, cax1 - 1);
int safeY = clamp(baseY + ly, 0, TD_CH_H - 1);

#if defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
if (!validRect || (baseX + 15 < cax0) || (baseX >= cax1) || (baseY + 15 < cay0) || (baseY >= cay1))
{
    if (p.x < TD_CH_W && p.y < TD_CH_H)
        imageStore(tmp_cb, p, td_ch_pack_tmp(vec4(0.0)));
    return;
}
#endif

int tileW = 16 + 2 * TD_RAD_BASE;
for (int col = lx; col < tileW; col += 16)
{
    int gx = baseX - TD_RAD_BASE + col;
    int sx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_CH_W - 1);
    vec2 sv = texelFetch(src_uv, ivec2(sx, safeY), 0).xy;
    td_ch_h[ly][col] = vec2(td_is_bad(sv.x) ? u_mid_code : sv.x, td_is_bad(sv.y) ? u_mid_code : sv.y);
}
memoryBarrierShared();
barrier();

if (p.x >= TD_CH_W || p.y >= TD_CH_H)
    return;

if (!validRect || p.x < cax0 || p.x >= cax1 || p.y < cay0 || p.y >= cay1)
{
    imageStore(tmp_cb, p, td_ch_pack_tmp(vec4(0.0)));
    return;
}

int center = lx + TD_RAD_BASE;
vec2 cVal = td_ch_h[ly][center];
vec2 dFineH = vec2(0.0);
vec2 dBaseH = vec2(0.0);
for (int k = 1; k <= TD_RAD_FINE; ++k)
{
    vec2 d = (td_ch_h[ly][center - k] - cVal) + (td_ch_h[ly][center + k] - cVal);
    dFineH += TD_TAP_FINE[TD_RAD_FINE + k] * d;
    dBaseH += TD_TAP_BASE[TD_RAD_BASE + k] * d;
}
for (int k = TD_RAD_FINE + 1; k <= TD_RAD_BASE; ++k)
{
    vec2 d = (td_ch_h[ly][center - k] - cVal) + (td_ch_h[ly][center + k] - cVal);
    dBaseH += TD_TAP_BASE[TD_RAD_BASE + k] * d;
}
vec2 dH = dFineH - dBaseH;
vec2 accBase = cVal + dBaseH;

imageStore(tmp_cb, p, td_ch_pack_tmp(vec4(dH.x, dH.y, accBase.x, accBase.y)));
)GLSL";

		extern const char* const kPassChromaBandVHeader = R"GLSL(
shared vec2 td_ch_vb[16 + 2 * TD_RAD_BASE][17];
shared vec2 td_ch_vf[16 + 2 * TD_RAD_FINE][17];
)GLSL";

		extern const char* const kPassChromaBandV = R"GLSL(
int baseX = int(gl_WorkGroupID.x) * 16;
int baseY = int(gl_WorkGroupID.y) * 16;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
ivec2 p = ivec2(baseX + lx, baseY + ly);

int cax0 = int(round(u_cax0));
int cay0 = int(round(u_cay0));
int cax1 = int(round(u_cax1));
int cay1 = int(round(u_cay1));
bool validRect = (cax1 > cax0) && (cay1 > cay0);
int yMin = cay0;
int yMax = max(cay0, cay1 - 1);
int safeX = clamp(baseX + lx, 0, TD_CH_W - 1);

#if defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
if (!validRect || (baseX + 15 < cax0) || (baseX >= cax1) || (baseY + 15 < cay0) || (baseY >= cay1))
{
    if (p.x < TD_CH_W && p.y < TD_CH_H)
    {
        imageStore(bands_l, p, vec4(td_ch_pack_l(vec2(0.0)), 0.0, 0.0));
        imageStore(bands_mh, p, td_ch_pack_mh(vec4(0.0)));
    }
    return;
}
#endif

int tileH = 16 + 2 * TD_RAD_BASE;
int fLo = TD_RAD_BASE - TD_RAD_FINE;
int fHi = TD_RAD_BASE + 16 + TD_RAD_FINE;
for (int row = ly; row < tileH; row += 16)
{
    int gy = baseY - TD_RAD_BASE + row;
    int sy = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_CH_H - 1);
    vec4 tv = td_ch_unpack_tmp(texelFetch(tmp_cb, ivec2(safeX, sy), 0));
    td_ch_vb[row][lx] = tv.zw;
    if (row >= fLo && row < fHi)
        td_ch_vf[row - fLo][lx] = tv.xy;
}
memoryBarrierShared();
barrier();

if (p.x >= TD_CH_W || p.y >= TD_CH_H)
    return;

if (!validRect || p.x < cax0 || p.x >= cax1 || p.y < cay0 || p.y >= cay1)
{
    imageStore(bands_l, p, vec4(td_ch_pack_l(vec2(0.0)), 0.0, 0.0));
    imageStore(bands_mh, p, td_ch_pack_mh(vec4(0.0)));
    return;
}

int centerB = ly + TD_RAD_BASE;
int centerF = ly + TD_RAD_FINE;
vec2 sv = texelFetch(src_uv, p, 0).xy;
vec2 srcVal = vec2(td_is_bad(sv.x) ? u_mid_code : sv.x, td_is_bad(sv.y) ? u_mid_code : sv.y);
vec2 b0 = td_ch_vb[centerB][lx];
vec2 vFineDH = TD_TAP_FINE[TD_RAD_FINE] * td_ch_vf[centerF][lx];
vec2 dVFineB = vec2(0.0);
vec2 dVBaseB = vec2(0.0);
for (int k = 1; k <= TD_RAD_FINE; ++k)
{
    vFineDH += TD_TAP_FINE[TD_RAD_FINE + k] * (td_ch_vf[centerF - k][lx] + td_ch_vf[centerF + k][lx]);
    vec2 d = (td_ch_vb[centerB - k][lx] - b0) + (td_ch_vb[centerB + k][lx] - b0);
    dVFineB += TD_TAP_FINE[TD_RAD_FINE + k] * d;
    dVBaseB += TD_TAP_BASE[TD_RAD_BASE + k] * d;
}
for (int k = TD_RAD_FINE + 1; k <= TD_RAD_BASE; ++k)
{
    vec2 d = (td_ch_vb[centerB - k][lx] - b0) + (td_ch_vb[centerB + k][lx] - b0);
    dVBaseB += TD_TAP_BASE[TD_RAD_BASE + k] * d;
}

vec2 bL = b0 + dVBaseB;
vec2 bM = vFineDH + (dVFineB - dVBaseB);
vec2 bH = (srcVal - b0) - (vFineDH + dVFineB);
imageStore(bands_l, p, vec4(td_ch_pack_l(bL), 0.0, 0.0));
imageStore(bands_mh, p, td_ch_pack_mh(vec4(bM.x, bM.y, bH.x, bH.y)));
)GLSL";

		// ---- PASS C1-OPT3 (SC-07): Half-Res Chroma L + Full-Coded-Res M/H (1-pass 2D LDS G_fine + 2x2 downsample -> 1-pass 2D LDS half-L) ----
		// Chroma M & H stay 100% full coded resolution (bands_mh stores (gFineCb, gFineCr, HCb, HCr); M = gFine - L in 1 sub!).
		extern const char* const kPassChromaFineDownHeader = R"GLSL(
shared vec2 td_ch_fd0[16 + 2 * TD_RAD_FINE][16 + 2 * TD_RAD_FINE + 1];
shared vec2 td_ch_fd1[16 + 2 * TD_RAD_FINE][17];
)GLSL";

		extern const char* const kPassChromaFineDown = R"GLSL(
int wgX = int(gl_WorkGroupID.x);
int wgY = int(gl_WorkGroupID.y);
int baseX = wgX * 16;
int baseY = wgY * 16;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
ivec2 p = ivec2(baseX + lx, baseY + ly);

int cax0 = int(round(u_cax0));
int cay0 = int(round(u_cay0));
int cax1 = int(round(u_cax1));
int cay1 = int(round(u_cay1));
int chax0 = int(round(u_chax0));
int chay0 = int(round(u_chay0));
int chax1 = int(round(u_chax1));
int chay1 = int(round(u_chay1));
bool validRect = (cax1 > cax0) && (cay1 > cay0);
bool validHalf = (chax1 > chax0) && (chay1 > chay0);
int xMin = cax0;
int xMax = max(cax0, cax1 - 1);
int yMin = cay0;
int yMax = max(cay0, cay1 - 1);

#if defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
if (!validRect || (baseX + 15 < cax0) || (baseX >= cax1) || (baseY + 15 < cay0) || (baseY >= cay1))
{
    if (lx < 8 && ly < 8)
    {
        ivec2 hp = ivec2(wgX * 8 + lx, wgY * 8 + ly);
        if (hp.x < TD_CH_HALF_W && hp.y < TD_CH_HALF_H)
            imageStore(half_area_out, hp, vec4(td_ch_pack_l(vec2(0.0)), 0.0, 0.0));
    }
    if (p.x < TD_CH_W && p.y < TD_CH_H)
        imageStore(bands_mh, p, td_ch_pack_mh(vec4(0.0)));
    return;
}
#endif

int tileDim = 16 + 2 * TD_RAD_FINE;
int tileN = tileDim * tileDim;
int pedX = validRect ? clamp(baseX, xMin, xMax) : clamp(baseX, 0, TD_CH_W - 1);
int pedY = validRect ? clamp(baseY, yMin, yMax) : clamp(baseY, 0, TD_CH_H - 1);
vec2 cR = texelFetch(src_uv, ivec2(pedX, pedY), 0).xy;
cR = vec2(td_is_bad(cR.x) ? u_mid_code : cR.x, td_is_bad(cR.y) ? u_mid_code : cR.y);
for (int idx = tid; idx < tileN; idx += 256)
{
    int ty = idx / tileDim;
    int tx = idx % tileDim;
    int gx = baseX - TD_RAD_FINE + tx;
    int gy = baseY - TD_RAD_FINE + ty;
    int sx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_CH_W - 1);
    int sy = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_CH_H - 1);
    vec2 sv = texelFetch(src_uv, ivec2(sx, sy), 0).xy;
    vec2 cleanSv = vec2(td_is_bad(sv.x) ? u_mid_code : sv.x, td_is_bad(sv.y) ? u_mid_code : sv.y);
    td_ch_fd0[ty][tx] = cleanSv - cR;
}
memoryBarrierShared();
barrier();

if (lx < 8 && ly < 8)
{
    ivec2 hp = ivec2(wgX * 8 + lx, wgY * 8 + ly);
    if (hp.x < TD_CH_HALF_W && hp.y < TD_CH_HALF_H)
    {
        if (!validRect || !validHalf || hp.x < chax0 || hp.x >= chax1 || hp.y < chay0 || hp.y >= chay1)
        {
            imageStore(half_area_out, hp, vec4(td_ch_pack_l(vec2(0.0)), 0.0, 0.0));
        }
        else
        {
            int bx = TD_RAD_FINE + 2 * lx;
            int by = TD_RAD_FINE + 2 * ly;
            vec2 s00 = td_ch_fd0[by][bx];
            vec2 s10 = td_ch_fd0[by][bx + 1];
            vec2 s01 = td_ch_fd0[by + 1][bx];
            vec2 s11 = td_ch_fd0[by + 1][bx + 1];
            vec2 avg = cR + (s00 + s10 + s01 + s11) / 4.0;
            imageStore(half_area_out, hp, vec4(td_ch_pack_l(avg), 0.0, 0.0));
        }
    }
}

int hN = tileDim * 16;
for (int idx = tid; idx < hN; idx += 256)
{
    int ty = idx / 16;
    int tx = idx % 16;
    int c = tx + TD_RAD_FINE;
    vec2 cVal = td_ch_fd0[ty][c];
    vec2 dFineH = vec2(0.0);
    for (int k = 1; k <= TD_RAD_FINE; ++k)
        dFineH += TD_TAP_FINE[TD_RAD_FINE + k] * ((td_ch_fd0[ty][c - k] - cVal) + (td_ch_fd0[ty][c + k] - cVal));
    td_ch_fd1[ty][tx] = cVal + dFineH;
}
memoryBarrierShared();
barrier();

if (p.x >= TD_CH_W || p.y >= TD_CH_H)
    return;

if (!validRect || p.x < cax0 || p.x >= cax1 || p.y < cay0 || p.y >= cay1)
{
    imageStore(bands_mh, p, td_ch_pack_mh(vec4(0.0)));
    return;
}

int cyCenter = ly + TD_RAD_FINE;
vec2 cV = td_ch_fd1[cyCenter][lx];
vec2 dFineV = vec2(0.0);
for (int k = 1; k <= TD_RAD_FINE; ++k)
    dFineV += TD_TAP_FINE[TD_RAD_FINE + k] * ((td_ch_fd1[cyCenter - k][lx] - cV) + (td_ch_fd1[cyCenter + k][lx] - cV));

vec2 srcRel = td_ch_fd0[cyCenter][lx + TD_RAD_FINE];
vec2 bH = (srcRel - cV) - dFineV;
vec2 gFine = cR + cV + dFineV;
imageStore(bands_mh, p, td_ch_pack_mh(vec4(gFine.x, gFine.y, bH.x, bH.y)));
)GLSL";

		extern const char* const kPassChromaHalfL2DHeader = R"GLSL(
shared vec2 td_ch_hl0[16 + 2 * TD_RAD_CH_HBASE][16 + 2 * TD_RAD_CH_HBASE + 1];
shared vec2 td_ch_hl1[16 + 2 * TD_RAD_CH_HBASE][17];
)GLSL";

		extern const char* const kPassChromaHalfL2D = R"GLSL(
int baseX = int(gl_WorkGroupID.x) * 16;
int baseY = int(gl_WorkGroupID.y) * 16;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
ivec2 hp = ivec2(baseX + lx, baseY + ly);

int chax0 = int(round(u_chax0));
int chay0 = int(round(u_chay0));
int chax1 = int(round(u_chax1));
int chay1 = int(round(u_chay1));
bool validHalf = (chax1 > chax0) && (chay1 > chay0);
int hxMin = chax0;
int hxMax = max(chax0, chax1 - 1);
int hyMin = chay0;
int hyMax = max(chay0, chay1 - 1);

#if defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
if (!validHalf || (baseX + 15 < chax0) || (baseX >= chax1) || (baseY + 15 < chay0) || (baseY >= chay1))
{
    if (hp.x < TD_CH_HALF_W && hp.y < TD_CH_HALF_H)
        imageStore(bands_l, hp, vec4(td_ch_pack_l(vec2(0.0)), 0.0, 0.0));
    return;
}
#endif

int tileDim = 16 + 2 * TD_RAD_CH_HBASE;
int tileN = tileDim * tileDim;
for (int idx = tid; idx < tileN; idx += 256)
{
    int ty = idx / tileDim;
    int tx = idx % tileDim;
    int ghx = baseX - TD_RAD_CH_HBASE + tx;
    int ghy = baseY - TD_RAD_CH_HBASE + ty;
    int sx = validHalf ? clamp(ghx, hxMin, hxMax) : clamp(ghx, 0, TD_CH_HALF_W - 1);
    int sy = validHalf ? clamp(ghy, hyMin, hyMax) : clamp(ghy, 0, TD_CH_HALF_H - 1);
    td_ch_hl0[ty][tx] = td_ch_unpack_l(texelFetch(half_area_in, ivec2(sx, sy), 0).xy);
}
memoryBarrierShared();
barrier();

int hN = tileDim * 16;
for (int idx = tid; idx < hN; idx += 256)
{
    int ty = idx / 16;
    int tx = idx % 16;
    int c = tx + TD_RAD_CH_HBASE;
    vec2 cVal = td_ch_hl0[ty][c];
    vec2 dBaseH = vec2(0.0);
    for (int k = 1; k <= TD_RAD_CH_HBASE; ++k)
        dBaseH += TD_TAP_CH_HBASE[TD_RAD_CH_HBASE + k] * ((td_ch_hl0[ty][c - k] - cVal) + (td_ch_hl0[ty][c + k] - cVal));
    td_ch_hl1[ty][tx] = cVal + dBaseH;
}
memoryBarrierShared();
barrier();

if (hp.x >= TD_CH_HALF_W || hp.y >= TD_CH_HALF_H)
    return;

if (!validHalf || hp.x < chax0 || hp.x >= chax1 || hp.y < chay0 || hp.y >= chay1)
{
    imageStore(bands_l, hp, vec4(td_ch_pack_l(vec2(0.0)), 0.0, 0.0));
    return;
}

int cyCenter = ly + TD_RAD_CH_HBASE;
vec2 cV = td_ch_hl1[cyCenter][lx];
vec2 dBaseV = vec2(0.0);
for (int k = 1; k <= TD_RAD_CH_HBASE; ++k)
    dBaseV += TD_TAP_CH_HBASE[TD_RAD_CH_HBASE + k] * ((td_ch_hl1[cyCenter - k][lx] - cV) + (td_ch_hl1[cyCenter + k][lx] - cV));
vec2 gBase = cV + dBaseV;

imageStore(bands_l, hp, vec4(td_ch_pack_l(gBase), 0.0, 0.0));
)GLSL";

		// ---- PASS C1B/C1C (Branch A Unidentified): Exact Separable Coarse-Only Blur (sigma = 32 luma px, M = H = 0) ----
		extern const char* const kPassChromaCoarseH = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_CH_W || p.y >= TD_CH_H)
    return;
int cax0 = int(round(u_cax0));
int cay0 = int(round(u_cay0));
int cax1 = int(round(u_cax1));
int cay1 = int(round(u_cay1));
bool validRect = (cax1 > cax0) && (cay1 > cay0);
if (!validRect || p.x < cax0 || p.x >= cax1 || p.y < cay0 || p.y >= cay1)
{
    imageStore(tmp_cb, p, vec4(0.0));
    return;
}
int xMax = max(cax0, cax1 - 1);
int rad = max(0, int(round(u_coarse_rad_x)));
float inv2SigSq = (u_coarse_sigma_x > TD_NUM_FLOOR) ? (0.5 / (u_coarse_sigma_x * u_coarse_sigma_x)) : 0.0;
vec2 centerVal = texelFetch(src_uv, p, 0).xy;
if (td_is_bad(centerVal.x)) centerVal.x = u_mid_code;
if (td_is_bad(centerVal.y)) centerVal.y = u_mid_code;
vec2 acc = vec2(0.0);
float wSum = 0.0;
for (int k = -rad; k <= rad; ++k)
{
    int sx = clamp(p.x + k, cax0, xMax);
    vec2 v = texelFetch(src_uv, ivec2(sx, p.y), 0).xy;
    if (td_is_bad(v.x)) v.x = u_mid_code;
    if (td_is_bad(v.y)) v.y = u_mid_code;
    float w = (rad == 0) ? 1.0 : exp(-float(k * k) * inv2SigSq);
    acc += w * (v - centerVal);
    wSum += w;
}
vec2 outUv = (wSum > TD_NUM_FLOOR) ? (centerVal + acc / wSum) : centerVal;
imageStore(tmp_cb, p, vec4(outUv, 0.0, 0.0));
)GLSL";

		extern const char* const kPassChromaCoarseV = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_CH_W || p.y >= TD_CH_H)
    return;
int cax0 = int(round(u_cax0));
int cay0 = int(round(u_cay0));
int cax1 = int(round(u_cax1));
int cay1 = int(round(u_cay1));
bool validRect = (cax1 > cax0) && (cay1 > cay0);
if (!validRect || p.x < cax0 || p.x >= cax1 || p.y < cay0 || p.y >= cay1)
{
    imageStore(bands_l, p, vec4(0.0));
    imageStore(bands_mh, p, vec4(0.0));
    return;
}
int yMax = max(cay0, cay1 - 1);
int rad = max(0, int(round(u_coarse_rad_y)));
float inv2SigSq = (u_coarse_sigma_y > TD_NUM_FLOOR) ? (0.5 / (u_coarse_sigma_y * u_coarse_sigma_y)) : 0.0;
vec2 centerVal = texelFetch(tmp_cb, p, 0).xy;
if (td_is_bad(centerVal.x)) centerVal.x = u_mid_code;
if (td_is_bad(centerVal.y)) centerVal.y = u_mid_code;
vec2 acc = vec2(0.0);
float wSum = 0.0;
for (int k = -rad; k <= rad; ++k)
{
    int sy = clamp(p.y + k, cay0, yMax);
    vec2 v = texelFetch(tmp_cb, ivec2(p.x, sy), 0).xy;
    if (td_is_bad(v.x)) v.x = u_mid_code;
    if (td_is_bad(v.y)) v.y = u_mid_code;
    float w = (rad == 0) ? 1.0 : exp(-float(k * k) * inv2SigSq);
    acc += w * (v - centerVal);
    wSum += w;
}
vec2 outUv = (wSum > TD_NUM_FLOOR) ? (centerVal + acc / wSum) : centerVal;
imageStore(bands_l, p, vec4(outUv, 0.0, 0.0));
imageStore(bands_mh, p, vec4(0.0));
)GLSL";

		// ---- PASS C1-FOCUS (Milestone 2B): Standalone Chroma Focus & Bokeh Map (skipped when Luma's focus map is reused!) ----
		// Dispatch: TD_CW x TD_CH workgroups of 8x8 (1 WG per luma cell, 11 SRVs, 1 UAV).
		// Output: ch_focus_map (cw x ch RGBA32F: .x=focusChange, .y=bokehFocusConf, .z=isDefocused, .w=nonFinite).
		extern const char* const kPassChromaFocusEvalHeader = R"GLSL(
shared float td_cf_red[1600];
)GLSL";

		extern const char* const kPassChromaFocusEval = R"GLSL(
ivec2 cell = ivec2(gl_WorkGroupID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 8 + lx;
int K = int(round(u_k));
int cax0 = int(round(u_cax0));
int cay0 = int(round(u_cay0));
int cax1 = int(round(u_cax1));
int cay1 = int(round(u_cay1));
vec4 priorT = texelFetch(cell_prior, cell, 0);
int expFocusBits = int(round(priorT.y));
bool explicitFocusChange = ((expFocusBits & 1) != 0);
bool isDefocused = ((expFocusBits & 2) != 0);
bool hasP11 = false;
bool focusNonFin = false;
float bokehFocusConf = isDefocused ? 0.0 : 1.0;
if (u_has_p11_focus > 0.5)
{
    float p11v = texelFetch(p11_focus_in, cell, 0).x;
    if (td_is_bad(p11v))
    {
        focusNonFin = true;
        bokehFocusConf = 0.0;
        hasP11 = true;
    }
    else if (p11v >= 0.0)
    {
        if (!isDefocused)
            bokehFocusConf = td_smoothstep_c1(TD_BOKEH_FOCUS_LO, TD_BOKEH_FOCUS_HI, clamp(p11v, 0.0, 1.0));
        hasP11 = true;
    }
}
bool needAutoRack = !explicitFocusChange && (u_has_explicit_focus < 0.5) && (u_coarse_only < 0.5) && (K > 0);
bool needOptBokeh = !isDefocused && !hasP11 && (u_coarse_only < 0.5);
bool needScan = needAutoRack || needOptBokeh;
float nAct = 0.0;
vec2 curLSum = vec2(0.0), curL2Sum = vec2(0.0), curM2Sum = vec2(0.0);
vec2 refLSum0 = vec2(0.0), refL2Sum0 = vec2(0.0), refM2Sum0 = vec2(0.0);
vec2 refLSum1 = vec2(0.0), refL2Sum1 = vec2(0.0), refM2Sum1 = vec2(0.0);
vec2 refLSum2 = vec2(0.0), refL2Sum2 = vec2(0.0), refM2Sum2 = vec2(0.0);

if (needScan)
{
    int cellStartX = (cell.x == 0) ? 0 : max(0, int(floor(td_luma_to_coded_x(float(cell.x * TD_CELL_PX)))));
    while (cellStartX < TD_CH_W && td_coded_to_luma_cell(ivec2(cellStartX, 0)).x < cell.x) ++cellStartX;
    int cellEndX = (cell.x == TD_CW - 1) ? TD_CH_W : min(TD_CH_W, int(ceil(td_luma_to_coded_x(float((cell.x + 1) * TD_CELL_PX)))) + 1);
    while (cellEndX > cellStartX && td_coded_to_luma_cell(ivec2(cellEndX - 1, 0)).x > cell.x) --cellEndX;
    int cellStartY = (cell.y == 0) ? 0 : max(0, int(floor(td_luma_to_coded_y(float(cell.y * TD_CELL_PX)))));
    while (cellStartY < TD_CH_H && td_coded_to_luma_cell(ivec2(0, cellStartY)).y < cell.y) ++cellStartY;
    int cellEndY = (cell.y == TD_CH - 1) ? TD_CH_H : min(TD_CH_H, int(ceil(td_luma_to_coded_y(float((cell.y + 1) * TD_CELL_PX)))) + 1);
    while (cellEndY > cellStartY && td_coded_to_luma_cell(ivec2(0, cellEndY - 1)).y > cell.y) --cellEndY;
    int cellW = max(0, cellEndX - cellStartX);
    int cellH = max(0, cellEndY - cellStartY);
    int subX = max(1, (cellW + 7) / 8);
    int subY = max(1, (cellH + 7) / 8);
    ivec4 cHalfActive = ivec4(int(round(u_chax0)), int(round(u_chay0)), int(round(u_chax1)), int(round(u_chay1)));
    ivec2 pedP = ivec2(clamp(cellStartX, cax0, max(cax0, cax1 - 1)), clamp(cellStartY, cay0, max(cay0, cay1 - 1)));
    vec2 curLPed = td_ch_fetch_l(cur_l, pedP, cHalfActive);
    if (td_is_bad(curLPed.x) || td_is_bad(curLPed.y)) curLPed = vec2(0.0);
    vec2 refLPed0 = (needAutoRack && K > 0) ? td_ch_fetch_l(ref_l_0, pedP, cHalfActive) : vec2(0.0);
    vec2 refLPed1 = (needAutoRack && K > 1) ? td_ch_fetch_l(ref_l_1, pedP, cHalfActive) : vec2(0.0);
    vec2 refLPed2 = (needAutoRack && K > 2) ? td_ch_fetch_l(ref_l_2, pedP, cHalfActive) : vec2(0.0);
    if (td_is_bad(refLPed0.x) || td_is_bad(refLPed0.y)) refLPed0 = vec2(0.0);
    if (td_is_bad(refLPed1.x) || td_is_bad(refLPed1.y)) refLPed1 = vec2(0.0);
    if (td_is_bad(refLPed2.x) || td_is_bad(refLPed2.y)) refLPed2 = vec2(0.0);

    for (int sy = 0; sy < subY; ++sy)
    {
        for (int sx = 0; sx < subX; ++sx)
        {
            ivec2 p = ivec2(cellStartX + sx * 8 + lx, cellStartY + sy * 8 + ly);
            if (p.x >= cellEndX || p.y >= cellEndY || p.x < cax0 || p.x >= cax1 || p.y < cay0 || p.y >= cay1)
                continue;
            if (td_coded_to_luma_cell(p) != cell)
                continue;
            nAct += 1.0;
            vec2 cL = td_ch_fetch_l(cur_l, p, cHalfActive);
            vec4 cMH = td_ch_unpack_mh(texelFetch(cur_mh, p, 0));
#if defined(TD_CH_HALF_L) && TD_CH_HALF_L
            cMH.xy = cMH.xy - cL;
#endif
            if (!td_is_bad(cL.x) && !td_is_bad(cL.y)) { vec2 d = cL - curLPed; curLSum += d; curL2Sum += d * d; }
            if (!td_is_bad(cMH.x) && !td_is_bad(cMH.y)) curM2Sum += cMH.xy * cMH.xy;
            if (needAutoRack)
            {
                if (K > 0) {
                    vec2 rL = td_ch_fetch_l(ref_l_0, p, cHalfActive);
                    vec4 rMH = td_ch_unpack_mh(texelFetch(ref_mh_0, p, 0));
#if defined(TD_CH_HALF_L) && TD_CH_HALF_L
                    rMH.xy = rMH.xy - rL;
#endif
                    if (!td_is_bad(rL.x) && !td_is_bad(rL.y)) { vec2 d = rL - refLPed0; refLSum0 += d; refL2Sum0 += d * d; }
                    if (!td_is_bad(rMH.x) && !td_is_bad(rMH.y)) refM2Sum0 += rMH.xy * rMH.xy;
                }
                if (K > 1) {
                    vec2 rL = td_ch_fetch_l(ref_l_1, p, cHalfActive);
                    vec4 rMH = td_ch_unpack_mh(texelFetch(ref_mh_1, p, 0));
#if defined(TD_CH_HALF_L) && TD_CH_HALF_L
                    rMH.xy = rMH.xy - rL;
#endif
                    if (!td_is_bad(rL.x) && !td_is_bad(rL.y)) { vec2 d = rL - refLPed1; refLSum1 += d; refL2Sum1 += d * d; }
                    if (!td_is_bad(rMH.x) && !td_is_bad(rMH.y)) refM2Sum1 += rMH.xy * rMH.xy;
                }
                if (K > 2) {
                    vec2 rL = td_ch_fetch_l(ref_l_2, p, cHalfActive);
                    vec4 rMH = td_ch_unpack_mh(texelFetch(ref_mh_2, p, 0));
#if defined(TD_CH_HALF_L) && TD_CH_HALF_L
                    rMH.xy = rMH.xy - rL;
#endif
                    if (!td_is_bad(rL.x) && !td_is_bad(rL.y)) { vec2 d = rL - refLPed2; refLSum2 += d; refL2Sum2 += d * d; }
                    if (!td_is_bad(rMH.x) && !td_is_bad(rMH.y)) refM2Sum2 += rMH.xy * rMH.xy;
                }
            }
        }
    }
}
int o = tid * 25;
td_cf_red[o + 0] = nAct;
td_cf_red[o + 1] = curLSum.x;  td_cf_red[o + 2] = curLSum.y;
td_cf_red[o + 3] = curL2Sum.x; td_cf_red[o + 4] = curL2Sum.y;
td_cf_red[o + 5] = curM2Sum.x; td_cf_red[o + 6] = curM2Sum.y;
td_cf_red[o + 7] = refLSum0.x; td_cf_red[o + 8] = refLSum0.y;
td_cf_red[o + 9] = refL2Sum0.x; td_cf_red[o + 10] = refL2Sum0.y;
td_cf_red[o + 11] = refM2Sum0.x; td_cf_red[o + 12] = refM2Sum0.y;
td_cf_red[o + 13] = refLSum1.x; td_cf_red[o + 14] = refLSum1.y;
td_cf_red[o + 15] = refL2Sum1.x; td_cf_red[o + 16] = refL2Sum1.y;
td_cf_red[o + 17] = refM2Sum1.x; td_cf_red[o + 18] = refM2Sum1.y;
td_cf_red[o + 19] = refLSum2.x; td_cf_red[o + 20] = refLSum2.y;
td_cf_red[o + 21] = refL2Sum2.x; td_cf_red[o + 22] = refL2Sum2.y;
td_cf_red[o + 23] = refM2Sum2.x; td_cf_red[o + 24] = refM2Sum2.y;
memoryBarrierShared();
barrier();
for (int s = 32; s > 0; s >>= 1)
{
    if (tid < s)
    {
        int dst = tid * 25;
        int src = (tid + s) * 25;
        int lim = needAutoRack ? 25 : 7;
        for (int i = 0; i < lim; ++i)
            td_cf_red[dst + i] += td_cf_red[src + i];
    }
    memoryBarrierShared();
    barrier();
}
if (tid == 0)
{
    float totN = td_cf_red[0];
    bool autoFocusDet = false;
    if (totN > 0.5)
    {
        float invN = 1.0 / totN;
        float rawSc = (u_cell_prior_has_step_scale > 0.5) ? priorT.z : 1.0;
        float cellScale = (!td_is_bad(rawSc) && rawSc > 0.0) ? clamp(rawSc, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX) : 1.0;
        float scSq = cellScale * cellScale;
        float stepNoiseVar = max(0.0, u_step_noise_var) * scSq;
        float structFloor = u_structure_floor * scSq;
        float quantMidBound = TD_PIXEL_BOUND_SIGMA * sqrt(stepNoiseVar) * TD_HM_PEAK;
        vec2 cLmu = vec2(td_cf_red[1], td_cf_red[2]) * invN;
        vec2 cE3v = max(vec2(0.0), vec2(td_cf_red[3], td_cf_red[4]) * invN - cLmu * cLmu);
        vec2 cM2v = vec2(td_cf_red[5], td_cf_red[6]) * invN;
        if (needOptBokeh)
        {
            float locInFocus = 1.0;
            for (int c = 0; c < 2; ++c)
            {
                float cM2 = (c == 0) ? cM2v.x : cM2v.y;
                float cE3 = (c == 0) ? cE3v.x : cE3v.y;
                float cEn = cM2 + cE3;
                float cF = (cEn > TD_NUM_FLOOR) ? (cM2 / (cEn + TD_NUM_FLOOR)) : 1.0;
                float clCM2 = max(0.0, cM2 - stepNoiseVar * TD_GAIN_MID);
                float clCE3 = max(0.0, cE3 - stepNoiseVar * TD_GAIN_D3);
                float cFDeb = (clCM2 + clCE3 > TD_NUM_FLOOR) ? (clCM2 / (clCM2 + clCE3 + TD_NUM_FLOOR)) : cF;
                float eC = td_smoothstep_c1(0.5 * structFloor, 2.0 * structFloor, cEn);
                float rC = td_smoothstep_c1(TD_F_DEFOCUS, TD_F_SHARP, cFDeb);
                locInFocus = min(locInFocus, 1.0 - eC * (1.0 - rC));
            }
            bokehFocusConf = td_smoothstep_c1(TD_BOKEH_FOCUS_LO, TD_BOKEH_FOCUS_HI, locInFocus);
        }
        if (needAutoRack)
        {
            for (int k = 0; k < K && !autoFocusDet; ++k)
            {
                int kb = 7 + k * 6;
                vec2 rLmu = vec2(td_cf_red[kb + 0], td_cf_red[kb + 1]) * invN;
                vec2 rE3v = max(vec2(0.0), vec2(td_cf_red[kb + 2], td_cf_red[kb + 3]) * invN - rLmu * rLmu);
                vec2 rM2v = vec2(td_cf_red[kb + 4], td_cf_red[kb + 5]) * invN;
                for (int c = 0; c < 2; ++c)
                {
                    float cM2 = (c == 0) ? cM2v.x : cM2v.y;
                    float cE3 = (c == 0) ? cE3v.x : cE3v.y;
                    float rM2 = (c == 0) ? rM2v.x : rM2v.y;
                    float rE3 = (c == 0) ? rE3v.x : rE3v.y;
                    float cEn = cM2 + cE3; float rEn = rM2 + rE3;
                    float cF = (cEn > TD_NUM_FLOOR) ? (cM2 / (cEn + TD_NUM_FLOOR)) : 1.0;
                    float rF = (rEn > TD_NUM_FLOOR) ? (rM2 / (rEn + TD_NUM_FLOOR)) : 1.0;
                    float clCM2 = max(0.0, cM2 - stepNoiseVar * TD_GAIN_MID);
                    float clCE3 = max(0.0, cE3 - stepNoiseVar * TD_GAIN_D3);
                    float cFDeb = (clCM2 + clCE3 > TD_NUM_FLOOR) ? (clCM2 / (clCM2 + clCE3 + TD_NUM_FLOOR)) : cF;
                    float clRM2 = max(0.0, rM2 - TD_BASE_QUANT_VAR * TD_GAIN_MID);
                    float clRE3 = max(0.0, rE3 - TD_BASE_QUANT_VAR * TD_GAIN_D3);
                    float rFDeb = (clRM2 + clRE3 > TD_NUM_FLOOR) ? (clRM2 / (clRM2 + clRE3 + TD_NUM_FLOOR)) : rF;
                    if (rEn > structFloor && cM2 < rM2 && cFDeb < TD_F_SHARP &&
                        (rFDeb - cFDeb) > TD_F_SHIFT_DELTA && (sqrt(rM2) - sqrt(cM2)) > quantMidBound)
                    {
                        autoFocusDet = true;
                        break;
                    }
                }
            }
        }
    }
    imageStore(ch_focus_map, cell, vec4((explicitFocusChange || autoFocusDet) ? 1.0 : 0.0, bokehFocusConf, isDefocused ? 1.0 : 0.0, focusNonFin ? 1.0 : 0.0));
}
)GLSL";

		// ---- PASS C2A: Coalesced 8x8 (64-thread) Parallel 6-Slice Chan-Pebay Reduction for Cb & Cr Simultaneously ----
		// Dispatch: TD_CW x TD_CH workgroups of 8x8 (1 WG per luma cell; 100% active on 4:2:0, 4-8 barriers vs ~180!).
		// Carbon LOW-2: Stride-65 padding (30 * 65 = 1950 floats, +120 B LDS) eliminates 24-32-way bank conflicts!
		extern const char* const kPassChromaCellStatsHeader = R"GLSL(
shared float td_c2a_sh[2340];
shared float td_c2a_row[480];
shared uint td_c2a_m[64];
shared float td_c2a_acc[60];
shared float td_c2a_meta[8];

void td_ch_cp_merge(inout float nA, inout vec3 muA, inout vec4 sAA, inout vec2 sBA,
                    float nB, vec3 muB, vec4 sAB, vec2 sBB)
{
    if (nB <= 0.5) return;
    if (nA <= 0.5) { nA = nB; muA = muB; sAA = sAB; sBA = sBB; return; }
    float nNew = nA + nB;
    vec3 d = muB - muA;
    float w = (nA * nB) / nNew;
    muA += d * (nB / nNew);
    sAA += sAB + vec4(d.x * d.x, d.x * d.y, d.x * d.z, d.y * d.y) * w;
    sBA += sBB + vec2(d.y * d.z, d.z * d.z) * w;
    nA = nNew;
}
)GLSL";

		extern const char* const kPassChromaCellStatsPart1 = R"GLSL(
ivec2 cell = ivec2(gl_WorkGroupID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;

int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 8 + lx;

int K = int(round(u_k));
int cax0 = int(round(u_cax0));
int cay0 = int(round(u_cay0));
int cax1 = int(round(u_cax1));
int cay1 = int(round(u_cay1));
bool hasCleanSplit = (u_has_clean_split > 0.5);
bool sameCleanRec = (u_same_clean_rec > 0.5);
bool bokehAllowL = (u_bokeh_mode > 0.5);
bool realTimeLmOnly = (u_realtime_lm_only > 0.5);
bool needAutoFocus = (u_has_explicit_focus < 0.5) && (u_coarse_only < 0.5) && (K > 0);
bool needProjIr = (u_has_clean_split < 0.5) && (u_coarse_only < 0.5);

int expFocusBits = int(round(texelFetch(cell_prior, cell, 0).y));
bool cellFocusChange = ((expFocusBits & 1) != 0);
bool cellIsDefocused = ((expFocusBits & 2) != 0);
bool cellBokehSkipH = false;
bool cellFocusMapNonFin = false;
#if defined(TD_USE_CHROMA_FOCUS_MAP) && TD_USE_CHROMA_FOCUS_MAP
{
    vec4 fm = texelFetch(ch_focus_map, cell, 0);
    if (fm.x > 0.5) cellFocusChange = true;
    if (fm.y <= TD_NUM_FLOOR) cellBokehSkipH = true;
    if (fm.w > 0.5) cellFocusMapNonFin = true;
}
#endif
bool cellIsFace = (u_has_face_mask > 0.5) && (texelFetch(face_mask, cell, 0).x > 0.5);

int cellGateMaskL = 0;
int cellGateMaskMH = 0;
int cellGateMaskH = 0;
if (K > 0) { vec4 mg = texelFetch(motion_gate, ivec2(cell.x, cell.y), 0); if (mg.x > 0.0) cellGateMaskL |= 1; if (mg.y > 0.0) cellGateMaskMH |= 1; if (!realTimeLmOnly && mg.w > 0.0) cellGateMaskH |= 1; }
if (K > 1) { vec4 mg = texelFetch(motion_gate, ivec2(TD_CW + cell.x, cell.y), 0); if (mg.x > 0.0) cellGateMaskL |= 2; if (mg.y > 0.0) cellGateMaskMH |= 2; if (!realTimeLmOnly && mg.w > 0.0) cellGateMaskH |= 2; }
if (K > 2) { vec4 mg = texelFetch(motion_gate, ivec2(2 * TD_CW + cell.x, cell.y), 0); if (mg.x > 0.0) cellGateMaskL |= 4; if (mg.y > 0.0) cellGateMaskMH |= 4; if (!realTimeLmOnly && mg.w > 0.0) cellGateMaskH |= 4; }

// Exact siting cell bounding box (8x8 on 4:2:0, 8x16 on 4:2:2, 16x16 on 4:4:4; exact for arbitrary siting & borders).
int cellStartX = (cell.x == 0) ? 0 : max(0, int(floor(td_luma_to_coded_x(float(cell.x * TD_CELL_PX)))));
while (cellStartX < TD_CH_W && td_coded_to_luma_cell(ivec2(cellStartX, 0)).x < cell.x) ++cellStartX;
int cellEndX = (cell.x == TD_CW - 1) ? TD_CH_W : min(TD_CH_W, int(ceil(td_luma_to_coded_x(float((cell.x + 1) * TD_CELL_PX)))) + 1);
while (cellEndX > cellStartX && td_coded_to_luma_cell(ivec2(cellEndX - 1, 0)).x > cell.x) --cellEndX;
int cellStartY = (cell.y == 0) ? 0 : max(0, int(floor(td_luma_to_coded_y(float(cell.y * TD_CELL_PX)))));
while (cellStartY < TD_CH_H && td_coded_to_luma_cell(ivec2(0, cellStartY)).y < cell.y) ++cellStartY;
int cellEndY = (cell.y == TD_CH - 1) ? TD_CH_H : min(TD_CH_H, int(ceil(td_luma_to_coded_y(float((cell.y + 1) * TD_CELL_PX)))) + 1);
while (cellEndY > cellStartY && td_coded_to_luma_cell(ivec2(0, cellEndY - 1)).y > cell.y) --cellEndY;

int cx0 = max(cax0, cellStartX);
int cy0 = max(cay0, cellStartY);
int cx1 = min(cax1, cellEndX);
int cy1 = min(cay1, cellEndY);
int cellW = max(0, cellEndX - cellStartX);
int cellH = max(0, cellEndY - cellStartY);
int subX = max(1, (cellW + 7) / 8);
int subY = max(1, (cellH + 7) / 8);
bool canCacheSingle = (subX == 1 && subY == 1);

float ogCb2 = 0.0, ogCr2 = 0.0, activeCnt = 0.0, borderCnt = 0.0;
uint badMask = 0u;
vec2 curMidE = vec2(0.0), curFineE = vec2(0.0), curLSum = vec2(0.0), curL2Sum = vec2(0.0);
vec2 refMidE0 = vec2(0.0), refMidE1 = vec2(0.0), refMidE2 = vec2(0.0);
vec2 refFineE0 = vec2(0.0), refFineE1 = vec2(0.0), refFineE2 = vec2(0.0);
vec2 refLSum0 = vec2(0.0), refLSum1 = vec2(0.0), refLSum2 = vec2(0.0);
vec2 refL2Sum0 = vec2(0.0), refL2Sum1 = vec2(0.0), refL2Sum2 = vec2(0.0);
float pHCnt = 0.0;
vec2 pCurH2 = vec2(0.0);
vec2 pRefH2_0 = vec2(0.0), pRefH2_1 = vec2(0.0), pRefH2_2 = vec2(0.0);
vec2 pCrossH_0 = vec2(0.0), pCrossH_1 = vec2(0.0), pCrossH_2 = vec2(0.0);

vec4 cb0 = vec4(0.0), cb1 = vec4(0.0), cb2 = vec4(0.0);
vec4 cr0 = vec4(0.0), cr1 = vec4(0.0), cr2 = vec4(0.0);

if (!canCacheSingle)
{
    if (tid < 60) td_c2a_acc[tid] = 0.0;
    memoryBarrierShared();
    barrier();
}

int fullMaskH = (K > 0) ? ((1 << K) - 1) : 0;
int anyGate = cellGateMaskL | cellGateMaskMH;
ivec4 cHalfActive = ivec4(int(round(u_chax0)), int(round(u_chay0)), int(round(u_chax1)), int(round(u_chay1)));

// Per-cell local DC pedestal (uniform across all threads in the workgroup) subtracted before squaring
// so float32 cell L-band variance (cE3v / rE3v) does not suffer catastrophic cancellation on 16-bit chroma.
vec2 curLPed = vec2(0.0);
vec2 refLPed0 = vec2(0.0), refLPed1 = vec2(0.0), refLPed2 = vec2(0.0);
if (cx0 < cx1 && cy0 < cy1)
{
    ivec2 pedPt = ivec2((cx0 + cx1) >> 1, (cy0 + cy1) >> 1);
    vec2 cp0 = td_ch_fetch_l(cur_l, pedPt, cHalfActive);
    if (!td_is_bad(cp0.x) && !td_is_bad(cp0.y)) curLPed = cp0;
    if (needAutoFocus)
    {
        uint pedFl = uint(round(texelFetch(ref_flags, pedPt, 0).x * 65535.0));
        if (K > 0)
        {
            vec2 rp = ((td_unpack_ref_flags(pedFl, 0) & 1) != 0) ? td_ch_fetch_l(ref_l_0, pedPt, cHalfActive) : curLPed;
            refLPed0 = (!td_is_bad(rp.x) && !td_is_bad(rp.y)) ? rp : curLPed;
        }
        if (K > 1)
        {
            vec2 rp = ((td_unpack_ref_flags(pedFl, 1) & 1) != 0) ? td_ch_fetch_l(ref_l_1, pedPt, cHalfActive) : curLPed;
            refLPed1 = (!td_is_bad(rp.x) && !td_is_bad(rp.y)) ? rp : curLPed;
        }
        if (K > 2)
        {
            vec2 rp = ((td_unpack_ref_flags(pedFl, 2) & 1) != 0) ? td_ch_fetch_l(ref_l_2, pedPt, cHalfActive) : curLPed;
            refLPed2 = (!td_is_bad(rp.x) && !td_is_bad(rp.y)) ? rp : curLPed;
        }
    }
}

for (int sy = 0; sy < subY; ++sy)
{
    for (int sx = 0; sx < subX; ++sx)
    {
        if (!canCacheSingle)
        {
            cb0 = vec4(0.0); cb1 = vec4(0.0); cb2 = vec4(0.0);
            cr0 = vec4(0.0); cr1 = vec4(0.0); cr2 = vec4(0.0);
        }
        int oy = sy * 8 + ly;
        int ox = sx * 8 + lx;
        int py = cellStartY + oy;
        int px = cellStartX + ox;
#if defined(TD_CHECKERBOARD_STATS) && TD_CHECKERBOARD_STATS
        bool cbTake = (((ox ^ oy) & 1) == 0);
#else
        bool cbTake = true;
#endif
        if (cbTake && oy < cellH && ox < cellW && py >= cy0 && py < cy1 && px >= cx0 && px < cx1)
        {
            ivec2 p = ivec2(px, py);
            if (td_coded_to_luma_cell(p) == cell)
            {
                {
                    vec2 rv = texelFetch(rec_uv, p, 0).xy;
                    vec2 cv = sameCleanRec ? rv : texelFetch(cur_uv, p, 0).xy;
                    if (td_is_bad(rv.x) || td_is_bad(rv.y) || td_is_bad(cv.x) || td_is_bad(cv.y))
                    {
                        badMask |= 32u;
                    }
                    else if (hasCleanSplit && !sameCleanRec)
                    {
                        vec2 og = rv - cv;
                        ogCb2 += og.x * og.x;
                        ogCr2 += og.y * og.y;
                    }
                }
                vec2 cLp = td_ch_fetch_l(cur_l, p, cHalfActive);
                vec4 cMHp = td_ch_unpack_mh(texelFetch(cur_mh, p, 0));
#if defined(TD_CH_HALF_L) && TD_CH_HALF_L
                cMHp.xy = cMHp.xy - cLp;
#endif
                if (!td_is_bad(cLp.x) && !td_is_bad(cLp.y)) { vec2 dL = cLp - curLPed; curLSum += dL; curL2Sum += dL * dL; }
                if (!td_is_bad(cMHp.x) && !td_is_bad(cMHp.y)) curMidE += cMHp.xy * cMHp.xy;
                if (!td_is_bad(cMHp.z) && !td_is_bad(cMHp.w)) curFineE += cMHp.zw * cMHp.zw;
                activeCnt += 1.0;

                uint packedFl = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
                if ((packedFl & 512u) != 0u) badMask |= 16u;
                int refValidMask = 0;
                vec2 rL0 = vec2(0.0), rL1 = vec2(0.0), rL2 = vec2(0.0);
                vec4 rMH0 = vec4(0.0), rMH1 = vec4(0.0), rMH2 = vec4(0.0);
                if (K > 0)
                {
                    int fl = td_unpack_ref_flags(packedFl, 0);
                    if ((fl & 1) != 0)
                    {
                        refValidMask |= 1;
                        bool needMH0 = needAutoFocus || (((cellGateMaskMH | cellGateMaskH) & 1) != 0);
                        bool needL0 = needAutoFocus || ((cellGateMaskL & 1) != 0)
#if defined(TD_CH_HALF_L) && TD_CH_HALF_L
                            || needMH0
#endif
                            ;
                        if (needL0) rL0 = td_ch_fetch_l(ref_l_0, p, cHalfActive);
                        if (needMH0)
                        {
                            rMH0 = td_ch_unpack_mh(texelFetch(ref_mh_0, p, 0));
#if defined(TD_CH_HALF_L) && TD_CH_HALF_L
                            rMH0.xy = rMH0.xy - rL0;
#endif
                            if (!td_is_bad(rMH0.x) && !td_is_bad(rMH0.y)) refMidE0 += rMH0.xy * rMH0.xy;
                            if (!td_is_bad(rMH0.z) && !td_is_bad(rMH0.w)) refFineE0 += rMH0.zw * rMH0.zw;
                        }
                        if (needAutoFocus && !td_is_bad(rL0.x) && !td_is_bad(rL0.y)) { vec2 dL = rL0 - refLPed0; refLSum0 += dL; refL2Sum0 += dL * dL; }
                    }
                    if ((fl & 2) != 0) borderCnt += 1.0;
                    if ((fl & 4) != 0) badMask |= 1u;
                }
                if (K > 1)
                {
                    int fl = td_unpack_ref_flags(packedFl, 1);
                    if ((fl & 1) != 0)
                    {
                        refValidMask |= 2;
                        bool needMH1 = needAutoFocus || (((cellGateMaskMH | cellGateMaskH) & 2) != 0);
                        bool needL1 = needAutoFocus || ((cellGateMaskL & 2) != 0)
#if defined(TD_CH_HALF_L) && TD_CH_HALF_L
                            || needMH1
#endif
                            ;
                        if (needL1) rL1 = td_ch_fetch_l(ref_l_1, p, cHalfActive);
                        if (needMH1)
                        {
                            rMH1 = td_ch_unpack_mh(texelFetch(ref_mh_1, p, 0));
#if defined(TD_CH_HALF_L) && TD_CH_HALF_L
                            rMH1.xy = rMH1.xy - rL1;
#endif
                            if (!td_is_bad(rMH1.x) && !td_is_bad(rMH1.y)) refMidE1 += rMH1.xy * rMH1.xy;
                            if (!td_is_bad(rMH1.z) && !td_is_bad(rMH1.w)) refFineE1 += rMH1.zw * rMH1.zw;
                        }
                        if (needAutoFocus && !td_is_bad(rL1.x) && !td_is_bad(rL1.y)) { vec2 dL = rL1 - refLPed1; refLSum1 += dL; refL2Sum1 += dL * dL; }
                    }
                    if ((fl & 2) != 0) borderCnt += 1.0;
                    if ((fl & 4) != 0) badMask |= 2u;
                }
                if (K > 2)
                {
                    int fl = td_unpack_ref_flags(packedFl, 2);
                    if ((fl & 1) != 0)
                    {
                        refValidMask |= 4;
                        bool needMH2 = needAutoFocus || (((cellGateMaskMH | cellGateMaskH) & 4) != 0);
                        bool needL2 = needAutoFocus || ((cellGateMaskL & 4) != 0)
#if defined(TD_CH_HALF_L) && TD_CH_HALF_L
                            || needMH2
#endif
                            ;
                        if (needL2) rL2 = td_ch_fetch_l(ref_l_2, p, cHalfActive);
                        if (needMH2)
                        {
                            rMH2 = td_ch_unpack_mh(texelFetch(ref_mh_2, p, 0));
#if defined(TD_CH_HALF_L) && TD_CH_HALF_L
                            rMH2.xy = rMH2.xy - rL2;
#endif
                            if (!td_is_bad(rMH2.x) && !td_is_bad(rMH2.y)) refMidE2 += rMH2.xy * rMH2.xy;
                            if (!td_is_bad(rMH2.z) && !td_is_bad(rMH2.w)) refFineE2 += rMH2.zw * rMH2.zw;
                        }
                        if (needAutoFocus && !td_is_bad(rL2.x) && !td_is_bad(rL2.y)) { vec2 dL = rL2 - refLPed2; refLSum2 += dL; refL2Sum2 += dL * dL; }
                    }
                    if ((fl & 2) != 0) borderCnt += 1.0;
                    if ((fl & 4) != 0) badMask |= 4u;
                }
)GLSL";

		extern const char* const kPassChromaCellStatsPart1b = R"GLSL(
                if (cellGateMaskL != 0 && (refValidMask & cellGateMaskL) == cellGateMaskL)
                {
                    vec3 db = vec3(0.0), dr = vec3(0.0); bool ok = true;
                    if ((cellGateMaskL & 1) != 0) { vec2 d = cLp - rL0; if (td_is_bad(d.x) || td_is_bad(d.y)) ok = false; else { db.x = d.x; dr.x = d.y; } }
                    if (ok && (cellGateMaskL & 2) != 0) { vec2 d = cLp - rL1; if (td_is_bad(d.x) || td_is_bad(d.y)) ok = false; else { db.y = d.x; dr.y = d.y; } }
                    if (ok && (cellGateMaskL & 4) != 0) { vec2 d = cLp - rL2; if (td_is_bad(d.x) || td_is_bad(d.y)) ok = false; else { db.z = d.x; dr.z = d.y; } }
                    if (ok) { cb0 = vec4(db, 1.0); cr0 = vec4(dr, 1.0); }
                }
                if (cellGateMaskMH != 0 && (refValidMask & cellGateMaskMH) == cellGateMaskMH)
                {
                    vec3 dbM = vec3(0.0), drM = vec3(0.0); bool okM = true;
                    if ((cellGateMaskMH & 1) != 0) { vec2 d = cMHp.xy - rMH0.xy; if (td_is_bad(d.x) || td_is_bad(d.y)) okM = false; else { dbM.x = d.x; drM.x = d.y; } }
                    if (okM && (cellGateMaskMH & 2) != 0) { vec2 d = cMHp.xy - rMH1.xy; if (td_is_bad(d.x) || td_is_bad(d.y)) okM = false; else { dbM.y = d.x; drM.y = d.y; } }
                    if (okM && (cellGateMaskMH & 4) != 0) { vec2 d = cMHp.xy - rMH2.xy; if (td_is_bad(d.x) || td_is_bad(d.y)) okM = false; else { dbM.z = d.x; drM.z = d.y; } }
                    if (okM) { cb1 = vec4(dbM, 1.0); cr1 = vec4(drM, 1.0); }
                }
                if (cellGateMaskH != 0 && (refValidMask & cellGateMaskH) == cellGateMaskH)
                {
                    vec3 dbH = vec3(0.0), drH = vec3(0.0); bool okH = true;
                    if ((cellGateMaskH & 1) != 0) { vec2 d = cMHp.zw - rMH0.zw; if (td_is_bad(d.x) || td_is_bad(d.y)) okH = false; else { dbH.x = d.x; drH.x = d.y; } }
                    if (okH && (cellGateMaskH & 2) != 0) { vec2 d = cMHp.zw - rMH1.zw; if (td_is_bad(d.x) || td_is_bad(d.y)) okH = false; else { dbH.y = d.x; drH.y = d.y; } }
                    if (okH && (cellGateMaskH & 4) != 0) { vec2 d = cMHp.zw - rMH2.zw; if (td_is_bad(d.x) || td_is_bad(d.y)) okH = false; else { dbH.z = d.x; drH.z = d.y; } }
                    if (okH) { cb2 = vec4(dbH, 1.0); cr2 = vec4(drH, 1.0); }
                }

                if (needProjIr && fullMaskH != 0 && cellGateMaskMH == fullMaskH && (refValidMask & fullMaskH) == fullMaskH &&
                    !td_is_bad(cMHp.z) && !td_is_bad(cMHp.w))
                {
                    vec2 rh0 = rMH0.zw;
                    vec2 rh1 = rMH1.zw;
                    vec2 rh2 = rMH2.zw;
                    bool hFin = !td_is_bad(rh0.x) && !td_is_bad(rh0.y) &&
                                (K <= 1 || (!td_is_bad(rh1.x) && !td_is_bad(rh1.y))) &&
                                (K <= 2 || (!td_is_bad(rh2.x) && !td_is_bad(rh2.y)));
                    if (hFin)
                    {
                        pHCnt += 1.0;
                        pCurH2 += cMHp.zw * cMHp.zw;
                        pRefH2_0 += rh0 * rh0; pCrossH_0 += cMHp.zw * rh0;
                        if (K > 1) { pRefH2_1 += rh1 * rh1; pCrossH_1 += cMHp.zw * rh1; }
                        if (K > 2) { pRefH2_2 += rh2 * rh2; pCrossH_2 += cMHp.zw * rh2; }
                    }
                }
            }
        }
        if (!canCacheSingle)
        {
            td_c2a_sh[0 * 256 + 0 * 64 + tid] = cb0.x; td_c2a_sh[0 * 256 + 1 * 64 + tid] = cb0.y; td_c2a_sh[0 * 256 + 2 * 64 + tid] = cb0.z; td_c2a_sh[0 * 256 + 3 * 64 + tid] = cb0.w;
            td_c2a_sh[1 * 256 + 0 * 64 + tid] = cb1.x; td_c2a_sh[1 * 256 + 1 * 64 + tid] = cb1.y; td_c2a_sh[1 * 256 + 2 * 64 + tid] = cb1.z; td_c2a_sh[1 * 256 + 3 * 64 + tid] = cb1.w;
            td_c2a_sh[2 * 256 + 0 * 64 + tid] = cb2.x; td_c2a_sh[2 * 256 + 1 * 64 + tid] = cb2.y; td_c2a_sh[2 * 256 + 2 * 64 + tid] = cb2.z; td_c2a_sh[2 * 256 + 3 * 64 + tid] = cb2.w;
            td_c2a_sh[3 * 256 + 0 * 64 + tid] = cr0.x; td_c2a_sh[3 * 256 + 1 * 64 + tid] = cr0.y; td_c2a_sh[3 * 256 + 2 * 64 + tid] = cr0.z; td_c2a_sh[3 * 256 + 3 * 64 + tid] = cr0.w;
            td_c2a_sh[4 * 256 + 0 * 64 + tid] = cr1.x; td_c2a_sh[4 * 256 + 1 * 64 + tid] = cr1.y; td_c2a_sh[4 * 256 + 2 * 64 + tid] = cr1.z; td_c2a_sh[4 * 256 + 3 * 64 + tid] = cr1.w;
            td_c2a_sh[5 * 256 + 0 * 64 + tid] = cr2.x; td_c2a_sh[5 * 256 + 1 * 64 + tid] = cr2.y; td_c2a_sh[5 * 256 + 2 * 64 + tid] = cr2.z; td_c2a_sh[5 * 256 + 3 * 64 + tid] = cr2.w;
            memoryBarrierShared(); barrier();
            if (lx < 6)
            {
                int s = lx; int bo = s * 256 + ly * 8;
                float rN = 0.0; vec3 rMu = vec3(0.0); vec4 rSA = vec4(0.0); vec2 rSB = vec2(0.0);
                for (int i = 0; i < 8; ++i)
                {
                    if (td_c2a_sh[bo + 192 + i] > 0.5)
                    {
                        vec3 x = vec3(td_c2a_sh[bo + i], td_c2a_sh[bo + 64 + i], td_c2a_sh[bo + 128 + i]);
                        float n1 = rN + 1.0; vec3 d = x - rMu; float w = rN / n1; rMu += d / n1; vec3 dw = d * w;
                        rSA += vec4(d.x * dw.x, d.x * dw.y, d.x * dw.z, d.y * dw.y);
                        rSB += vec2(d.y * dw.z, d.z * dw.z);
                        rN = n1;
                    }
                }
                int ro = s * 80 + ly * 10;
                td_c2a_row[ro + 0] = rN; td_c2a_row[ro + 1] = rMu.x; td_c2a_row[ro + 2] = rMu.y; td_c2a_row[ro + 3] = rMu.z;
                td_c2a_row[ro + 4] = rSA.x; td_c2a_row[ro + 5] = rSA.y; td_c2a_row[ro + 6] = rSA.z; td_c2a_row[ro + 7] = rSA.w;
                td_c2a_row[ro + 8] = rSB.x; td_c2a_row[ro + 9] = rSB.y;
            }
            memoryBarrierShared(); barrier();
            if (ly == 0 && lx < 6)
            {
                int s = lx; int ao = s * 10;
                float tN = td_c2a_acc[ao + 0];
                vec3 tMu = vec3(td_c2a_acc[ao + 1], td_c2a_acc[ao + 2], td_c2a_acc[ao + 3]);
                vec4 tSA = vec4(td_c2a_acc[ao + 4], td_c2a_acc[ao + 5], td_c2a_acc[ao + 6], td_c2a_acc[ao + 7]);
                vec2 tSB = vec2(td_c2a_acc[ao + 8], td_c2a_acc[ao + 9]);
                for (int r = 0; r < 8; ++r)
                {
                    int ro = s * 80 + r * 10;
                    td_ch_cp_merge(tN, tMu, tSA, tSB,
                        td_c2a_row[ro + 0], vec3(td_c2a_row[ro + 1], td_c2a_row[ro + 2], td_c2a_row[ro + 3]),
                        vec4(td_c2a_row[ro + 4], td_c2a_row[ro + 5], td_c2a_row[ro + 6], td_c2a_row[ro + 7]),
                        vec2(td_c2a_row[ro + 8], td_c2a_row[ro + 9]));
                }
                td_c2a_acc[ao + 0] = tN; td_c2a_acc[ao + 1] = tMu.x; td_c2a_acc[ao + 2] = tMu.y; td_c2a_acc[ao + 3] = tMu.z;
                td_c2a_acc[ao + 4] = tSA.x; td_c2a_acc[ao + 5] = tSA.y; td_c2a_acc[ao + 6] = tSA.z; td_c2a_acc[ao + 7] = tSA.w;
                td_c2a_acc[ao + 8] = tSB.x; td_c2a_acc[ao + 9] = tSB.y;
            }
            memoryBarrierShared(); barrier();
        }
    }
}
)GLSL";

		extern const char* const kPassChromaCellStatsPart2a = R"GLSL(
// Phase 1: Single 2-stage 8-way reduction for ALL Diag + CurL/MH + optional RefFocus (2 barriers total; stride-65 bank-conflict-free!).
td_c2a_sh[0 * 65 + tid] = ogCb2;
td_c2a_sh[1 * 65 + tid] = ogCr2;
td_c2a_sh[2 * 65 + tid] = activeCnt;
td_c2a_sh[3 * 65 + tid] = borderCnt;
td_c2a_sh[4 * 65 + tid] = curMidE.x;
td_c2a_sh[5 * 65 + tid] = curMidE.y;
td_c2a_sh[6 * 65 + tid] = curFineE.x;
td_c2a_sh[7 * 65 + tid] = curFineE.y;
td_c2a_sh[8 * 65 + tid] = curLSum.x;
td_c2a_sh[9 * 65 + tid] = curLSum.y;
td_c2a_sh[10 * 65 + tid] = curL2Sum.x;
td_c2a_sh[11 * 65 + tid] = curL2Sum.y;
td_c2a_sh[12 * 65 + tid] = refMidE0.x;  td_c2a_sh[13 * 65 + tid] = refMidE0.y;
td_c2a_sh[14 * 65 + tid] = refMidE1.x;  td_c2a_sh[15 * 65 + tid] = refMidE1.y;
td_c2a_sh[16 * 65 + tid] = refMidE2.x;  td_c2a_sh[17 * 65 + tid] = refMidE2.y;
td_c2a_sh[18 * 65 + tid] = refFineE0.x; td_c2a_sh[19 * 65 + tid] = refFineE0.y;
td_c2a_sh[20 * 65 + tid] = refFineE1.x; td_c2a_sh[21 * 65 + tid] = refFineE1.y;
td_c2a_sh[22 * 65 + tid] = refFineE2.x; td_c2a_sh[23 * 65 + tid] = refFineE2.y;
if (needAutoFocus)
{
    td_c2a_sh[24 * 65 + tid] = refLSum0.x;  td_c2a_sh[25 * 65 + tid] = refLSum0.y;
    td_c2a_sh[26 * 65 + tid] = refL2Sum0.x; td_c2a_sh[27 * 65 + tid] = refL2Sum0.y;
    td_c2a_sh[28 * 65 + tid] = refLSum1.x;  td_c2a_sh[29 * 65 + tid] = refLSum1.y;
    td_c2a_sh[30 * 65 + tid] = refL2Sum1.x; td_c2a_sh[31 * 65 + tid] = refL2Sum1.y;
    td_c2a_sh[32 * 65 + tid] = refLSum2.x;  td_c2a_sh[33 * 65 + tid] = refLSum2.y;
    td_c2a_sh[34 * 65 + tid] = refL2Sum2.x; td_c2a_sh[35 * 65 + tid] = refL2Sum2.y;
}
td_c2a_m[tid] = badMask;
memoryBarrierShared();
barrier();

int nCols = needAutoFocus ? 36 : 24;
for (int idx = tid; idx < nCols * 2; idx += 64)
{
    int s = idx % nCols;
    int halfIdx = idx / nCols;
    int bo = s * 65 + halfIdx * 32;
    float acc = 0.0;
    for (int i = 0; i < 32; ++i)
        acc += td_c2a_sh[bo + i];
    td_c2a_row[s * 2 + halfIdx] = acc;
}
if (tid < 2)
{
    int bo = tid * 32;
    uint ma = 0u;
    for (int i = 0; i < 32; ++i) ma |= td_c2a_m[bo + i];
    td_c2a_m[bo] = ma;
}
memoryBarrierShared();
barrier();

// Overlap Phase 1 finalization (tid == 0 reading td_c2a_row[0..59]) with Phase 2 6-slice residual store into td_c2a_sh[0..1535]!
if (canCacheSingle)
{
    td_c2a_sh[0 * 256 + 0 * 64 + tid] = cb0.x; td_c2a_sh[0 * 256 + 1 * 64 + tid] = cb0.y; td_c2a_sh[0 * 256 + 2 * 64 + tid] = cb0.z; td_c2a_sh[0 * 256 + 3 * 64 + tid] = cb0.w;
    td_c2a_sh[1 * 256 + 0 * 64 + tid] = cb1.x; td_c2a_sh[1 * 256 + 1 * 64 + tid] = cb1.y; td_c2a_sh[1 * 256 + 2 * 64 + tid] = cb1.z; td_c2a_sh[1 * 256 + 3 * 64 + tid] = cb1.w;
    td_c2a_sh[2 * 256 + 0 * 64 + tid] = cb2.x; td_c2a_sh[2 * 256 + 1 * 64 + tid] = cb2.y; td_c2a_sh[2 * 256 + 2 * 64 + tid] = cb2.z; td_c2a_sh[2 * 256 + 3 * 64 + tid] = cb2.w;
    td_c2a_sh[3 * 256 + 0 * 64 + tid] = cr0.x; td_c2a_sh[3 * 256 + 1 * 64 + tid] = cr0.y; td_c2a_sh[3 * 256 + 2 * 64 + tid] = cr0.z; td_c2a_sh[3 * 256 + 3 * 64 + tid] = cr0.w;
    td_c2a_sh[4 * 256 + 0 * 64 + tid] = cr1.x; td_c2a_sh[4 * 256 + 1 * 64 + tid] = cr1.y; td_c2a_sh[4 * 256 + 2 * 64 + tid] = cr1.z; td_c2a_sh[4 * 256 + 3 * 64 + tid] = cr1.w;
    td_c2a_sh[5 * 256 + 0 * 64 + tid] = cr2.x; td_c2a_sh[5 * 256 + 1 * 64 + tid] = cr2.y; td_c2a_sh[5 * 256 + 2 * 64 + tid] = cr2.z; td_c2a_sh[5 * 256 + 3 * 64 + tid] = cr2.w;
}

if (tid == 0)
{
    float s0 = td_c2a_row[0] + td_c2a_row[1];
    float s1 = td_c2a_row[2] + td_c2a_row[3];
    float nAct = td_c2a_row[4] + td_c2a_row[5];
    float totBdr = td_c2a_row[6] + td_c2a_row[7];
    vec2 totCurM = vec2(td_c2a_row[8] + td_c2a_row[9], td_c2a_row[10] + td_c2a_row[11]);
    vec2 totCurH = vec2(td_c2a_row[12] + td_c2a_row[13], td_c2a_row[14] + td_c2a_row[15]);
    vec2 totCurL = vec2(td_c2a_row[16] + td_c2a_row[17], td_c2a_row[18] + td_c2a_row[19]);
    vec2 totCurL2 = vec2(td_c2a_row[20] + td_c2a_row[21], td_c2a_row[22] + td_c2a_row[23]);
    uint totBadMask = td_c2a_m[0] | td_c2a_m[32];

    float invN = (nAct > 0.5) ? (1.0 / nAct) : 0.0;
    vec2 rM2_0 = vec2(td_c2a_row[24] + td_c2a_row[25], td_c2a_row[26] + td_c2a_row[27]) * invN;
    vec2 rM2_1 = vec2(td_c2a_row[28] + td_c2a_row[29], td_c2a_row[30] + td_c2a_row[31]) * invN;
    vec2 rM2_2 = vec2(td_c2a_row[32] + td_c2a_row[33], td_c2a_row[34] + td_c2a_row[35]) * invN;
    vec2 rH2_0 = vec2(td_c2a_row[36] + td_c2a_row[37], td_c2a_row[38] + td_c2a_row[39]) * invN;
    vec2 rH2_1 = vec2(td_c2a_row[40] + td_c2a_row[41], td_c2a_row[42] + td_c2a_row[43]) * invN;
    vec2 rH2_2 = vec2(td_c2a_row[44] + td_c2a_row[45], td_c2a_row[46] + td_c2a_row[47]) * invN;
    imageStore(ch_ref_energy, ivec2(cell.x, cell.y), vec4(rM2_0.x, rM2_1.x, rM2_2.x, totCurM.x * invN));
    imageStore(ch_ref_energy, ivec2(TD_CW + cell.x, cell.y), vec4(rH2_0.x, rH2_1.x, rH2_2.x, totCurH.x * invN));
    imageStore(ch_ref_energy, ivec2(cell.x, TD_CH + cell.y), vec4(rM2_0.y, rM2_1.y, rM2_2.y, totCurM.y * invN));
    imageStore(ch_ref_energy, ivec2(TD_CW + cell.x, TD_CH + cell.y), vec4(rH2_0.y, rH2_1.y, rH2_2.y, totCurH.y * invN));

    bool autoFocusDet = false;
    if (needAutoFocus && !cellFocusChange && nAct > 0.5)
    {
        vec4 priorT = texelFetch(cell_prior, cell, 0);
        float rawSc = (u_cell_prior_has_step_scale > 0.5) ? priorT.z : 1.0;
        float cellScale = (!td_is_bad(rawSc) && rawSc > 0.0) ? clamp(rawSc, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX) : 1.0;
        float scSq = cellScale * cellScale;
        float stepNoiseVar = max(0.0, u_step_noise_var) * scSq;
        float structFloor = u_structure_floor * scSq;
        float quantMidBound = TD_PIXEL_BOUND_SIGMA * sqrt(stepNoiseVar) * TD_HM_PEAK;
        vec2 cM2v = totCurM * invN;
        vec2 cLmu = totCurL * invN;
        vec2 cE3v = max(vec2(0.0), totCurL2 * invN - cLmu * cLmu);

        for (int k = 0; k < K && !autoFocusDet; ++k)
        {
            int kb = (24 + k * 4) * 2;
            vec2 rLs = vec2(td_c2a_row[kb + 0] + td_c2a_row[kb + 1], td_c2a_row[kb + 2] + td_c2a_row[kb + 3]);
            vec2 rL2 = vec2(td_c2a_row[kb + 4] + td_c2a_row[kb + 5], td_c2a_row[kb + 6] + td_c2a_row[kb + 7]);
            vec2 rM2v = (k == 0) ? rM2_0 : ((k == 1) ? rM2_1 : rM2_2);
            vec2 rLmu = rLs * invN;
            vec2 rE3v = max(vec2(0.0), rL2 * invN - rLmu * rLmu);
            for (int c = 0; c < 2; ++c)
            {
                float cM2 = (c == 0) ? cM2v.x : cM2v.y;
                float cE3 = (c == 0) ? cE3v.x : cE3v.y;
                float rM2 = (c == 0) ? rM2v.x : rM2v.y;
                float rE3 = (c == 0) ? rE3v.x : rE3v.y;
                float cEn = cM2 + cE3; float rEn = rM2 + rE3;
                float cF = (cEn > TD_NUM_FLOOR) ? (cM2 / (cEn + TD_NUM_FLOOR)) : 1.0;
                float rF = (rEn > TD_NUM_FLOOR) ? (rM2 / (rEn + TD_NUM_FLOOR)) : 1.0;
                float clCM2 = max(0.0, cM2 - stepNoiseVar * TD_GAIN_MID);
                float clCE3 = max(0.0, cE3 - stepNoiseVar * TD_GAIN_D3);
                float cFDeb = (clCM2 + clCE3 > TD_NUM_FLOOR) ? (clCM2 / (clCM2 + clCE3 + TD_NUM_FLOOR)) : cF;
                float clRM2 = max(0.0, rM2 - TD_BASE_QUANT_VAR * TD_GAIN_MID);
                float clRE3 = max(0.0, rE3 - TD_BASE_QUANT_VAR * TD_GAIN_D3);
                float rFDeb = (clRM2 + clRE3 > TD_NUM_FLOOR) ? (clRM2 / (clRM2 + clRE3 + TD_NUM_FLOOR)) : rF;
                if (rEn > structFloor && cM2 < rM2 && cFDeb < TD_F_SHARP &&
                    (rFDeb - cFDeb) > TD_F_SHIFT_DELTA && (sqrt(rM2) - sqrt(cM2)) > quantMidBound)
                {
                    autoFocusDet = true;
                    break;
                }
            }
        }
    }

    bool cellNonFinC2a = (totBadMask != 0u) || cellFocusMapNonFin;
    bool cellOverlayC2a = (K > 0);
    {
        vec4 priorTNf = texelFetch(cell_prior, cell, 0);
        if (td_is_bad(priorTNf.x) || priorTNf.x < 0.0)
            cellNonFinC2a = true;
        if (u_cell_prior_has_cr_grain > 0.5 && (td_is_bad(priorTNf.w) || priorTNf.w < 0.0))
            cellNonFinC2a = true;
        if (u_cell_prior_has_step_scale > 0.5 && (td_is_bad(priorTNf.z) || !(priorTNf.z > 0.0)))
            cellNonFinC2a = true;
        for (int kkNf = 0; kkNf < K; ++kkNf)
        {
            float mgZ = texelFetch(motion_gate, ivec2(kkNf * TD_CW + cell.x, cell.y), 0).z;
            if (mgZ > 0.5)
            {
                cellNonFinC2a = true;
                cellOverlayC2a = false;
            }
            else if (!(mgZ < -0.5))
            {
                cellOverlayC2a = false;
            }
        }
    }
    td_c2a_meta[0] = totCurM.x * invN;
    td_c2a_meta[1] = totCurM.y * invN;
    td_c2a_meta[2] = totCurH.x * invN;
    td_c2a_meta[3] = totCurH.y * invN;
    bool effFocus = cellFocusChange || autoFocusDet;
    td_c2a_meta[4] = (effFocus ? 1.0 : 0.0) + (cellNonFinC2a ? 2.0 : 0.0) + (cellOverlayC2a ? 4.0 : 0.0) + (cellBokehSkipH ? 8.0 : 0.0);
    imageStore(cell_own_grain, cell, vec4((!cellNonFinC2a && hasCleanSplit) ? s0 : 0.0, (!cellNonFinC2a && hasCleanSplit) ? s1 : 0.0, cellNonFinC2a ? 0.0 : nAct, td_c2a_meta[4]));
    uint dMask = (totBadMask & 7u) | (cellIsFace ? 8u : 0u) | (totBadMask & 16u) | (cellNonFinC2a ? 32u : 0u);
    imageStore(warp_diag, cell, vec4(totBdr, float(dMask), 0.0, 0.0));
}
memoryBarrierShared();
barrier();
cellFocusChange = ((int(round(td_c2a_meta[4])) & 1) != 0);
bool cellNonFinC2a = ((int(round(td_c2a_meta[4])) & 2) != 0);
)GLSL";

		extern const char* const kPassChromaCellStatsPart2b = R"GLSL(
// Phase 2: Parallel 6-slice (Cb & Cr x L/M/H) Chan-Pebay reduction (ONLY 2 barriers on 4:2:0!).
if (canCacheSingle)
{
    if (lx < 6)
    {
        int s = lx;
        int b = s % 3;
        bool skipMoments = cellNonFinC2a || cellIsFace || cellFocusChange || (cellIsDefocused && (b >= ((u_bokeh_mode > 1.5) ? 2 : 1) || !bokehAllowL)) || ((realTimeLmOnly || cellBokehSkipH) && b == 2);
        float rN = 0.0; vec3 rMu = vec3(0.0); vec4 rSA = vec4(0.0); vec2 rSB = vec2(0.0);
        if (!skipMoments)
        {
            int bo = s * 256 + ly * 8;
            for (int i = 0; i < 8; ++i)
            {
                if (td_c2a_sh[bo + 192 + i] > 0.5)
                {
                    vec3 x = vec3(td_c2a_sh[bo + i], td_c2a_sh[bo + 64 + i], td_c2a_sh[bo + 128 + i]);
                    float n1 = rN + 1.0; vec3 d = x - rMu; float w = rN / n1; rMu += d / n1; vec3 dw = d * w;
                    rSA += vec4(d.x * dw.x, d.x * dw.y, d.x * dw.z, d.y * dw.y);
                    rSB += vec2(d.y * dw.z, d.z * dw.z);
                    rN = n1;
                }
            }
        }
        int ro = s * 80 + ly * 10;
        td_c2a_row[ro + 0] = rN; td_c2a_row[ro + 1] = rMu.x; td_c2a_row[ro + 2] = rMu.y; td_c2a_row[ro + 3] = rMu.z;
        td_c2a_row[ro + 4] = rSA.x; td_c2a_row[ro + 5] = rSA.y; td_c2a_row[ro + 6] = rSA.z; td_c2a_row[ro + 7] = rSA.w;
        td_c2a_row[ro + 8] = rSB.x; td_c2a_row[ro + 9] = rSB.y;
    }
    memoryBarrierShared();
    barrier();
}

if (ly == 0 && lx < 6)
{
    int s = lx;
    int chIdx = s / 3;
    int b = s - chIdx * 3;
    bool skipMoments = cellNonFinC2a || cellIsFace || cellFocusChange || (cellIsDefocused && (b >= ((u_bokeh_mode > 1.5) ? 2 : 1) || !bokehAllowL)) || ((realTimeLmOnly || cellBokehSkipH) && b == 2);
    float tN = 0.0; vec3 tMu = vec3(0.0); vec4 tSA = vec4(0.0); vec2 tSB = vec2(0.0);
    if (!skipMoments)
    {
        if (canCacheSingle)
        {
            for (int r = 0; r < 8; ++r)
            {
                int ro = s * 80 + r * 10;
                td_ch_cp_merge(tN, tMu, tSA, tSB,
                    td_c2a_row[ro + 0], vec3(td_c2a_row[ro + 1], td_c2a_row[ro + 2], td_c2a_row[ro + 3]),
                    vec4(td_c2a_row[ro + 4], td_c2a_row[ro + 5], td_c2a_row[ro + 6], td_c2a_row[ro + 7]),
                    vec2(td_c2a_row[ro + 8], td_c2a_row[ro + 9]));
            }
        }
        else
        {
            int ao = s * 10;
            tN = td_c2a_acc[ao + 0];
            tMu = vec3(td_c2a_acc[ao + 1], td_c2a_acc[ao + 2], td_c2a_acc[ao + 3]);
            tSA = vec4(td_c2a_acc[ao + 4], td_c2a_acc[ao + 5], td_c2a_acc[ao + 6], td_c2a_acc[ao + 7]);
            tSB = vec2(td_c2a_acc[ao + 8], td_c2a_acc[ao + 9]);
        }
    }
    float bandVarZ = (b == 1) ? td_c2a_meta[chIdx] : ((b == 2) ? td_c2a_meta[2 + chIdx] : 0.0);
    float fMaskW = float((b == 0) ? cellGateMaskL : ((b == 1) ? cellGateMaskMH : cellGateMaskH));
    vec4 r0 = (skipMoments || tN <= 0.5) ? vec4(0.0) : vec4(tN, tMu.x, tMu.y, tMu.z);
    vec4 r1 = (skipMoments || tN <= 0.5) ? vec4(0.0) : tSA;
    vec4 r2 = (skipMoments || tN <= 0.5) ? vec4(0.0, 0.0, bandVarZ, fMaskW) : vec4(tSB.xy, bandVarZ, fMaskW);
    if (chIdx == 0)
    {
        imageStore(cell_stats_cb, ivec2(b * TD_CW + cell.x, cell.y), r0);
        imageStore(cell_stats_cb, ivec2(b * TD_CW + cell.x, TD_CH + cell.y), r1);
        imageStore(cell_stats_cb, ivec2(b * TD_CW + cell.x, 2 * TD_CH + cell.y), r2);
    }
    else
    {
        imageStore(cell_stats_cr, ivec2(b * TD_CW + cell.x, cell.y), r0);
        imageStore(cell_stats_cr, ivec2(b * TD_CW + cell.x, TD_CH + cell.y), r1);
        imageStore(cell_stats_cr, ivec2(b * TD_CW + cell.x, 2 * TD_CH + cell.y), r2);
    }
}

// Phase 3: Unsplit H-band Projection-IR stats (0 barriers when skipped!).
bool skipProjIr = cellNonFinC2a || cellIsFace || cellFocusChange || cellIsDefocused || !needProjIr;
if (skipProjIr)
{
    if (tid == 0)
    {
        imageStore(proj_ir, ivec2(cell.x, cell.y), vec4(0.0));
        imageStore(proj_ir, ivec2(TD_CW + cell.x, cell.y), vec4(0.0));
        imageStore(proj_ir, ivec2(cell.x, TD_CH + cell.y), vec4(0.0));
        imageStore(proj_ir, ivec2(TD_CW + cell.x, TD_CH + cell.y), vec4(0.0));
    }
}
else
{
    memoryBarrierShared();
    barrier();
    td_c2a_sh[0 * 65 + tid] = pHCnt;
    td_c2a_sh[1 * 65 + tid] = pCurH2.x;   td_c2a_sh[2 * 65 + tid] = pCurH2.y;
    td_c2a_sh[3 * 65 + tid] = pRefH2_0.x; td_c2a_sh[4 * 65 + tid] = pRefH2_0.y;
    td_c2a_sh[5 * 65 + tid] = pCrossH_0.x; td_c2a_sh[6 * 65 + tid] = pCrossH_0.y;
    td_c2a_sh[7 * 65 + tid] = pRefH2_1.x; td_c2a_sh[8 * 65 + tid] = pRefH2_1.y;
    td_c2a_sh[9 * 65 + tid] = pCrossH_1.x; td_c2a_sh[10 * 65 + tid] = pCrossH_1.y;
    td_c2a_sh[11 * 65 + tid] = pRefH2_2.x; td_c2a_sh[12 * 65 + tid] = pRefH2_2.y;
    td_c2a_sh[13 * 65 + tid] = pCrossH_2.x; td_c2a_sh[14 * 65 + tid] = pCrossH_2.y;
    memoryBarrierShared();
    barrier();
    if (tid < 30)
    {
        int s = tid % 15;
        int halfIdx = tid / 15;
        int bo = s * 65 + halfIdx * 32;
        float acc = 0.0;
        for (int i = 0; i < 32; ++i) acc += td_c2a_sh[bo + i];
        td_c2a_row[s * 2 + halfIdx] = acc;
    }
    memoryBarrierShared();
    barrier();
    if (tid == 0)
    {
        float p0  = td_c2a_row[0]  + td_c2a_row[1];  float p1  = td_c2a_row[2]  + td_c2a_row[3];
        float p2  = td_c2a_row[4]  + td_c2a_row[5];  float p3  = td_c2a_row[6]  + td_c2a_row[7];
        float p4  = td_c2a_row[8]  + td_c2a_row[9];  float p5  = td_c2a_row[10] + td_c2a_row[11];
        float p6  = td_c2a_row[12] + td_c2a_row[13]; float p7  = td_c2a_row[14] + td_c2a_row[15];
        float p8  = td_c2a_row[16] + td_c2a_row[17]; float p9  = td_c2a_row[18] + td_c2a_row[19];
        float p10 = td_c2a_row[20] + td_c2a_row[21]; float p11 = td_c2a_row[22] + td_c2a_row[23];
        float p12 = td_c2a_row[24] + td_c2a_row[25]; float p13 = td_c2a_row[26] + td_c2a_row[27];
        float p14 = td_c2a_row[28] + td_c2a_row[29];
        imageStore(proj_ir, ivec2(cell.x, cell.y), vec4(p0, p1, p3, p5));
        imageStore(proj_ir, ivec2(TD_CW + cell.x, cell.y), vec4(p7, p9, p11, p13));
        imageStore(proj_ir, ivec2(cell.x, TD_CH + cell.y), vec4(p0, p2, p4, p6));
        imageStore(proj_ir, ivec2(TD_CW + cell.x, TD_CH + cell.y), vec4(p8, p10, p12, p14));
    }
}
)GLSL";

		const std::string& CachedPassChromaCellStatsBody()
		{
			static const std::string cached =
				std::string(kPassChromaCellStatsPart1) + kPassChromaCellStatsPart1b + kPassChromaCellStatsPart2a + kPassChromaCellStatsPart2b;
			return cached;
		}

		std::string BuildPassChromaCellStatsBody()
		{
			return CachedPassChromaCellStatsBody();
		}

		// ---- PROD-GPU-BUG-18: Exact Unsplit Chroma Projection-IR Helper (1:1 with CPU TdV2Chroma.h:3697-3722) ----
		extern const char* const kChromaProjIrHelpers = R"GLSL(
float td_compute_projection_ir(float E, float C, float Eprev, float warpBeta)
{
    if (td_is_bad(E) || td_is_bad(C) || td_is_bad(Eprev) || td_is_bad(warpBeta) ||
        E < 0.0 || Eprev < 0.0 || warpBeta < 0.0)
        return 0.0;
    if (Eprev <= TD_NUM_FLOOR || C <= 0.0)
        return E;
    float det = E * Eprev - C * C;
    if (det <= 0.0)
        return 0.0;
    float bE = warpBeta * E;
    float diff = Eprev - bE;
    float disc = diff * diff + 4.0 * warpBeta * C * C;
    float denom = (Eprev + bE) + sqrt(disc);
    if (!(denom > TD_NUM_FLOOR * TD_NUM_FLOOR))
        return 0.0;
    float ir = (2.0 * det) / denom;
    return (ir > 0.0) ? ir : 0.0;
}

float td_chroma_unsplit_proj_ir(ivec2 cell, int chIdx, int K, int hPoolR)
{
    if (K <= 0 || TD_GAIN_FINE <= TD_NUM_FLOOR)
        return 0.0;
    float hCnt = 0.0;
    float sumCurH2 = 0.0;
    float sumRefH2[3]; sumRefH2[0] = 0.0; sumRefH2[1] = 0.0; sumRefH2[2] = 0.0;
    float sumCrossH[3]; sumCrossH[0] = 0.0; sumCrossH[1] = 0.0; sumCrossH[2] = 0.0;
    for (int dy = -2; dy <= 2; ++dy)
    {
        if (abs(dy) > hPoolR) continue;
        int ncy = cell.y + dy;
        if (ncy < 0 || ncy >= TD_CH) continue;
        for (int dx = -2; dx <= 2; ++dx)
        {
            if (abs(dx) > hPoolR) continue;
            int ncx = cell.x + dx;
            if (ncx < 0 || ncx >= TD_CW) continue;
            vec4 a0 = texelFetch(proj_ir, ivec2(ncx, chIdx * TD_CH + ncy), 0);
            if (a0.x <= 0.5) continue;
            vec4 a1 = texelFetch(proj_ir, ivec2(TD_CW + ncx, chIdx * TD_CH + ncy), 0);
            hCnt += a0.x;
            sumCurH2 += a0.y;
            sumRefH2[0] += a0.z;
            sumCrossH[0] += a0.w;
            sumRefH2[1] += a1.x;
            sumCrossH[1] += a1.y;
            sumRefH2[2] += a1.z;
            sumCrossH[2] += a1.w;
        }
    }
    if (hCnt <= 0.5)
        return 0.0;
    float invH = 1.0 / hCnt;
    float meanCur = sumCurH2 * invH;
    float refQuantFloor = (1.0 / 12.0) * TD_GAIN_FINE;
    float sumProj = 0.0;
    float validRefCnt = 0.0;
    for (int k = 0; k < K; ++k)
    {
        float meanRef = sumRefH2[k] * invH;
        float cross = sumCrossH[k] * invH;
        int mSlot = clamp(td_p2b_motion_slot(k), 0, 2);
        vec2 mv = texelFetch(motion_vec, ivec2(mSlot * TD_CW + cell.x, cell.y), 0).xy;
        vec2 mvC = (td_is_bad(mv.x) || td_is_bad(mv.y))
            ? vec2(0.0)
            : vec2(mv.x / float(TD_CSUB_X), mv.y / float(TD_CSUB_Y));
        float warpBeta = td_fine_hp_warp_gain(mvC);
        if (meanRef > refQuantFloor)
        {
            sumProj += td_compute_projection_ir(meanCur, cross, meanRef, warpBeta);
            validRefCnt += 1.0;
        }
    }
    return (validRefCnt > 0.5) ? ((sumProj / validRefCnt) / TD_GAIN_FINE) : 0.0;
}
)GLSL";

		// ---- PASS C2EB-PREP (PROD-GPU-BUG-1 / PROD-GPU-BUG-4 / PROD-GPU-BUG-5 / PROD-GPU-BUG-18): Per-Cell Band-Pooled Chroma c_IV Prep ----
		// Dispatch: ceil(TD_CW / 8) x ceil(TD_CH / 8), group 8x8 (100% parallel across SMs, zero barriers, constant -2..2 loops).
		// Output: eb_scratch (3*cw x 2*ch RGBA32F): (b*TD_CW+cx, chIdx*TD_CH+cy) -> (clipC, rawC, vSample, valid ? (ac+1) : 0).
		extern const char* const kPassChromaEbPriorPrepPart1 = R"GLSL(
ivec2 cell = ivec2(gl_GlobalInvocationID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;

int K = int(round(u_k));
int hPoolR = int(round(u_pool_r_h));
bool bokehAllowL = (u_bokeh_mode > 0.5);
bool coarseOnly = (u_coarse_only > 0.5);
bool isFace = (u_has_face_mask > 0.5) && (texelFetch(face_mask, cell, 0).x > 0.5);
vec4 pT = texelFetch(cell_prior, cell, 0);
int fBits = int(round(pT.y));
int ogMeta = int(round(texelFetch(cell_own_grain, cell, 0).w));
bool focusChange = ((fBits & 1) != 0) || ((ogMeta & 1) != 0);
bool isDefoc = ((fBits & 2) != 0);
bool bokehSkipHEb = ((ogMeta & 8) != 0);

// PROD-9.1: Exclude poisoned cells (warp/pixel/stepScale/motionGate/retainedGrainVar NaN) from EB/A2e prior prep.
int wMask = int(round(texelFetch(warp_diag, cell, 0).y));
float rawGvCb = pT.x;
float rawGvCr = (u_cell_prior_has_cr_grain > 0.5) ? pT.w : pT.x;
bool cellNonFin = ((wMask & (7 | 16 | 32)) != 0) || ((ogMeta & 2) != 0) ||
                  (td_is_bad(rawGvCb) || rawGvCb < 0.0) || (td_is_bad(rawGvCr) || rawGvCr < 0.0);
if (u_cell_prior_has_step_scale > 0.5)
{
    if (td_is_bad(pT.z) || !(pT.z > 0.0))
        cellNonFin = true;
}
for (int kk = 0; kk < K; ++kk)
{
    if (texelFetch(motion_gate, ivec2(kk * TD_CW + cell.x, cell.y), 0).z > 0.5)
        cellNonFin = true;
}

for (int chIdx = 0; chIdx < 2; ++chIdx)
{
    // PROD-GPU-BUG-18: Classify activity (flat vs textured) BEFORE unsplit Projection-IR grain estimation (TdV2Chroma.h:3637).
    float rawG = (chIdx == 0) ? rawGvCb : rawGvCr;
    float baseRetG = (td_is_bad(rawG) || rawG < 0.0) ? 0.0 : rawG;
    vec3 ogCell = texelFetch(cell_own_grain, cell, 0).xyz;
    float ownGC = (ogCell.z > 0.5) ? max(0.0, ((chIdx == 0) ? ogCell.x : ogCell.y) / ogCell.z) : 0.0;
    float retG = baseRetG * td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, ownGC + baseRetG);
    float mVar = (chIdx == 0) ? max(0.0, texelFetch(cell_stats_cb, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0).z)
                              : max(0.0, texelFetch(cell_stats_cr, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0).z);
    float hVar = (chIdx == 0) ? max(0.0, texelFetch(cell_stats_cb, ivec2(2 * TD_CW + cell.x, 2 * TD_CH + cell.y), 0).z)
                              : max(0.0, texelFetch(cell_stats_cr, ivec2(2 * TD_CW + cell.x, 2 * TD_CH + cell.y), 0).z);
    float cleanTexMH = max(0.0, mVar - retG * TD_GAIN_MID * u_psd_mid) +
                       max(0.0, hVar - retG * TD_GAIN_FINE * u_psd_fine);
    int cellAc = (cleanTexMH > u_activity_tex_floor) ? 1 : 0;
    if (!cellNonFin && u_has_clean_split < 0.5 && retG <= TD_NUM_FLOOR && !coarseOnly && !isFace && !focusChange && !isDefoc)
        retG = td_chroma_unsplit_proj_ir(cell, chIdx, K, hPoolR);

    bool refBlurrierM0 = false;
    bool refBlurrierM1 = false;
    bool refBlurrierM2 = false;
    float ownCMEb[3][3];
    for (int oi = 0; oi < 3; ++oi) for (int oj = 0; oj < 3; ++oj) ownCMEb[oi][oj] = 0.0;
    bool hasOwnCMEb = false;
    if (!cellNonFin && !coarseOnly)
    {
        vec4 mT0 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(TD_CW + cell.x, cell.y), 0)
                                : texelFetch(cell_stats_cr, ivec2(TD_CW + cell.x, cell.y), 0);
        if (mT0.x > 0.5)
        {
            vec4 mT1 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(TD_CW + cell.x, TD_CH + cell.y), 0)
                                    : texelFetch(cell_stats_cr, ivec2(TD_CW + cell.x, TD_CH + cell.y), 0);
            vec4 mT2 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0)
                                    : texelFetch(cell_stats_cr, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0);
            float invNm = 1.0 / mT0.x;
            vec3 ownDm = vec3(
                max(0.0, mT1.x * invNm + mT0.y * mT0.y),
                max(0.0, mT1.w * invNm + mT0.z * mT0.z),
                max(0.0, mT2.y * invNm + mT0.w * mT0.w));
            ownCMEb[0][0] = ownDm.x; ownCMEb[1][1] = ownDm.y; ownCMEb[2][2] = ownDm.z;
            ownCMEb[0][1] = mT1.y * invNm + mT0.y * mT0.z; ownCMEb[1][0] = ownCMEb[0][1];
            ownCMEb[0][2] = mT1.z * invNm + mT0.y * mT0.w; ownCMEb[2][0] = ownCMEb[0][2];
            ownCMEb[1][2] = mT2.x * invNm + mT0.z * mT0.w; ownCMEb[2][1] = ownCMEb[1][2];
            hasOwnCMEb = true;
            vec4 chRefEM0 = texelFetch(ch_ref_energy, ivec2(cell.x, chIdx * TD_CH + cell.y), 0);
            vec4 chRefEH0 = texelFetch(ch_ref_energy, ivec2(TD_CW + cell.x, chIdx * TD_CH + cell.y), 0);
            float gTermM = max(0.0, retG) * TD_GAIN_MID * max(0.0, u_psd_mid);
            float gTermHM = max(0.0, retG) * TD_GAIN_FINE * max(0.0, u_psd_fine);
            float ebChStepScM = (u_cell_prior_has_step_scale > 0.5 && !td_is_bad(pT.z) && pT.z > 0.0)
                ? clamp(pT.z, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX) : 1.0;
            float effBlurNoiseChM = max(2.0 * TD_BASE_QUANT_VAR, (u_a2_valid > 0.5) ? max(0.0, u_a2_total_var) : 0.0);
            float qMarginChM = effBlurNoiseChM * TD_GAIN_MID * ebChStepScM * ebChStepScM;
            float qMarginChHM = effBlurNoiseChM * TD_GAIN_FINE * ebChStepScM * ebChStepScM;
            float nEffOwnM = td_effective_samples_for_band(1, mT0.x);
            float curCleanHChM = max(0.0, chRefEH0.w - gTermHM);
            bool asymEbPrep = (u_enable_asym_blind_c > 0.5);
            vec3 ownDhEb = vec3(0.0);
            if (asymEbPrep)
            {
                vec4 hT0 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(2 * TD_CW + cell.x, cell.y), 0)
                                        : texelFetch(cell_stats_cr, ivec2(2 * TD_CW + cell.x, cell.y), 0);
                if (hT0.x > 0.5)
                {
                    vec4 hT1 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(2 * TD_CW + cell.x, TD_CH + cell.y), 0)
                                            : texelFetch(cell_stats_cr, ivec2(2 * TD_CW + cell.x, TD_CH + cell.y), 0);
                    vec4 hT2 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(2 * TD_CW + cell.x, 2 * TD_CH + cell.y), 0)
                                            : texelFetch(cell_stats_cr, ivec2(2 * TD_CW + cell.x, 2 * TD_CH + cell.y), 0);
                    float invNh = 1.0 / hT0.x;
                    ownDhEb = vec3(
                        max(0.0, hT1.x * invNh + hT0.y * hT0.y),
                        max(0.0, hT1.w * invNh + hT0.z * hT0.z),
                        max(0.0, hT2.y * invNh + hT0.w * hT0.w));
                }
            }
            vec2 cSubVecEb = vec2(max(1.0, float(TD_CSUB_X)), max(1.0, float(TD_CSUB_Y)));
            if (K > 0 && !td_is_exact_copy(0) && texelFetch(motion_gate, ivec2(cell.x, cell.y), 0).y > 0.0)
            {
                vec2 mvC0 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(0), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / cSubVecEb;
                float wgM0 = td_band_warp_gain(1, mvC0), wgH0 = td_band_warp_gain(2, mvC0);
                bool hAtt0 = (max(0.0, chRefEH0.x - gTermHM) < wgH0 * curCleanHChM) ||
                             (asymEbPrep && (((chRefEH0.x - wgH0 * chRefEH0.w) - ownDhEb.x) <= qMarginChHM));
                refBlurrierM0 = hAtt0 && td_ref_spatially_blurrier(chRefEM0.w, chRefEM0.x, ownDm.x, gTermM, qMarginChM, nEffOwnM, wgM0);
            }
            if (K > 1 && !td_is_exact_copy(1) && texelFetch(motion_gate, ivec2(TD_CW + cell.x, cell.y), 0).y > 0.0)
            {
                vec2 mvC1 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(1), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / cSubVecEb;
                float wgM1 = td_band_warp_gain(1, mvC1), wgH1 = td_band_warp_gain(2, mvC1);
                bool hAtt1 = (max(0.0, chRefEH0.y - gTermHM) < wgH1 * curCleanHChM) ||
                             (asymEbPrep && (((chRefEH0.y - wgH1 * chRefEH0.w) - ownDhEb.y) <= qMarginChHM));
                refBlurrierM1 = hAtt1 && td_ref_spatially_blurrier(chRefEM0.w, chRefEM0.y, ownDm.y, gTermM, qMarginChM, nEffOwnM, wgM1);
            }
            if (K > 2 && !td_is_exact_copy(2) && texelFetch(motion_gate, ivec2(2 * TD_CW + cell.x, cell.y), 0).y > 0.0)
            {
                vec2 mvC2 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(2), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / cSubVecEb;
                float wgM2 = td_band_warp_gain(1, mvC2), wgH2 = td_band_warp_gain(2, mvC2);
                bool hAtt2 = (max(0.0, chRefEH0.z - gTermHM) < wgH2 * curCleanHChM) ||
                             (asymEbPrep && (((chRefEH0.z - wgH2 * chRefEH0.w) - ownDhEb.z) <= qMarginChHM));
                refBlurrierM2 = hAtt2 && td_ref_spatially_blurrier(chRefEM0.w, chRefEM0.z, ownDm.z, gTermM, qMarginChM, nEffOwnM, wgM2);
            }
        }
    }
    bool asymEbLoop = (u_enable_asym_blind_c > 0.5);
    for (int b = 0; b < 3; ++b)
    {
        vec4 outRec = vec4(0.0);
        vec4 outRecPerRef[3];
        outRecPerRef[0] = vec4(0.0);
        outRecPerRef[1] = vec4(0.0);
        outRecPerRef[2] = vec4(0.0);
        if (!cellNonFin && !isFace && !focusChange && !(isDefoc && (b >= ((u_bokeh_mode > 1.5) ? 2 : 1) || !bokehAllowL)) && !(coarseOnly && b >= 1) && !((u_realtime_lm_only > 0.5 || bokehSkipHEb) && b == 2))
        {
            int centerMask = 0;
            for (int kk = 0; kk < K; ++kk)
            {
                vec4 mgK = texelFetch(motion_gate, ivec2(kk * TD_CW + cell.x, cell.y), 0);
                float mGK = (b == 0) ? mgK.x : ((b == 1) ? mgK.y : mgK.w);
                if (mGK > 0.0) centerMask |= (1 << kk);
            }
            if (centerMask != 0)
            {
                int bandPoolR = (b == 0) ? int(round(u_pool_r_l)) : ((b == 1) ? int(round(u_pool_r_m)) : int(round(u_pool_r_h)));
                float nPool = 0.0;
                vec3 muPool = vec3(0.0);
                float s00 = 0.0, s01 = 0.0, s02 = 0.0, s11 = 0.0, s12 = 0.0, s22 = 0.0;
                bool hasOwnEb = false;
                vec3 ownDiagEb = vec3(0.0);
                float ownNEb = 0.0;
                for (int dy = -2; dy <= 2; ++dy)
                {
                    if (abs(dy) > bandPoolR) continue;
                    int ncy = cell.y + dy;
                    if (ncy < 0 || ncy >= TD_CH) continue;
                    for (int dx = -2; dx <= 2; ++dx)
                    {
                        if (abs(dx) > bandPoolR) continue;
                        int ncx = cell.x + dx;
                        if (ncx < 0 || ncx >= TD_CW) continue;
                        vec4 t0 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(b * TD_CW + ncx, ncy), 0)
                                               : texelFetch(cell_stats_cr, ivec2(b * TD_CW + ncx, ncy), 0);
                        float nc = t0.x;
                        if (nc <= 0.5) continue;
                        vec4 t2full = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(b * TD_CW + ncx, 2 * TD_CH + ncy), 0)
                                                   : texelFetch(cell_stats_cr, ivec2(b * TD_CW + ncx, 2 * TD_CH + ncy), 0);
                        int nbrMask = int(round(t2full.w));
                        if ((nbrMask & centerMask) != centerMask) continue;
                        vec3 muc = t0.yzw;
                        vec4 t1 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(b * TD_CW + ncx, TD_CH + ncy), 0)
                                               : texelFetch(cell_stats_cr, ivec2(b * TD_CW + ncx, TD_CH + ncy), 0);
                        vec2 t2 = t2full.xy;
                        if (dx == 0 && dy == 0)
                        {
                            float invOwn = 1.0 / nc;
                            ownDiagEb = vec3(
                                max(0.0, t1.x * invOwn + muc.x * muc.x),
                                max(0.0, t1.w * invOwn + muc.y * muc.y),
                                max(0.0, t2.y * invOwn + muc.z * muc.z));
                            ownNEb = nc;
                            hasOwnEb = true;
                        }
                        if (nPool <= 0.5)
                        {
                            nPool = nc; muPool = muc;
                            s00 = t1.x; s01 = t1.y; s02 = t1.z; s11 = t1.w; s12 = t2.x; s22 = t2.y;
                        }
                        else
                        {
                            float nNew = nPool + nc;
                            vec3 d = muc - muPool;
                            float w = (nPool * nc) / nNew;
                            muPool += d * (nc / nNew);
                            s00 += t1.x + d.x * d.x * w;
                            s01 += t1.y + d.x * d.y * w;
                            s02 += t1.z + d.x * d.z * w;
                            s11 += t1.w + d.y * d.y * w;
                            s12 += t2.x + d.y * d.z * w;
                            s22 += t2.y + d.z * d.z * w;
                            nPool = nNew;
                        }
                    }
                }
)GLSL";

		extern const char* const kPassChromaEbPriorPrepPart2 = R"GLSL(
                if (nPool > 0.5)
                {
                    float invN = 1.0 / nPool;
                    float C[3][3];
                    C[0][0] = max(0.0, s00 * invN + muPool.x * muPool.x);
                    C[0][1] = s01 * invN + muPool.x * muPool.y;
                    C[0][2] = s02 * invN + muPool.x * muPool.z;
                    C[1][0] = C[0][1];
                    C[1][1] = max(0.0, s11 * invN + muPool.y * muPool.y);
                    C[1][2] = s12 * invN + muPool.y * muPool.z;
                    C[2][0] = C[0][2];
                    C[2][1] = C[1][2];
                    C[2][2] = max(0.0, s22 * invN + muPool.z * muPool.z);
                    for (int z = 0; z < K; ++z)
                    {
                        if ((centerMask & (1 << z)) == 0)
                        {
                            for (int j = 0; j < K; ++j)
                            {
                                C[z][j] = 0.0;
                                C[j][z] = 0.0;
                            }
                        }
                    }
                    float bGain = td_band_gain(b);
                    float psdScale = td_psd_scale(b);
                    float ebChStepSc = (u_cell_prior_has_step_scale > 0.5 && !td_is_bad(pT.z) && pT.z > 0.0)
                        ? clamp(pT.z, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX) : 1.0;
                    float effBlurNoiseChEb = max(2.0 * TD_BASE_QUANT_VAR, (u_a2_valid > 0.5) ? max(0.0, u_a2_total_var) : 0.0);
                    float qMarginChEb = effBlurNoiseChEb * bGain * ebChStepSc * ebChStepSc;
                    vec4 chRefEM = texelFetch(ch_ref_energy, ivec2(cell.x, chIdx * TD_CH + cell.y), 0);
                    vec4 chRefEH = texelFetch(ch_ref_energy, ivec2(TD_CW + cell.x, chIdx * TD_CH + cell.y), 0);
                    for (int k = 0; k < K; ++k)
                    {
                        if (td_is_exact_copy(k) || (centerMask & (1 << k)) == 0) continue;
                        int partner = td_find_independent_a1_partner_masked(K, k, centerMask);
                        if (partner < 0) continue;
                        if (td_refs_collinear(C[k][k], C[partner][partner], C[k][partner], bGain)) continue;
                        float gTerm = max(0.0, retG) * max(0.0, bGain) * max(0.0, psdScale);
                        float rawCBase = C[k][partner] - gTerm;
                        float rawC = rawCBase;
                        float upperCap = max(0.0, min(C[k][k], C[partner][partner]));
                        float nEff = td_effective_samples_for_band(b, nPool);
                        float betaBiPred = td_bipred_indicator(C[k][k], C[partner][partner], C[k][partner], nEff, TD_BASE_QUANT_VAR * bGain);
                        if (betaBiPred > 0.0 && hasOwnCMEb)
                        {
                            float rEmK = (k == 0) ? chRefEM.x : ((k == 1) ? chRefEM.y : chRefEM.z);
                            float rEmP = (partner == 0) ? chRefEM.x : ((partner == 1) ? chRefEM.y : chRefEM.z);
                            betaBiPred *= td_bipred_ref_align_gate(rEmK, rEmP, ownCMEb[k][k], ownCMEb[partner][partner], ownCMEb[k][partner], 2.0 * TD_BASE_QUANT_VAR * TD_GAIN_MID);
                        }
                        float cleanCurE = 0.0;
                        float cleanRefE = 0.0;
                        bool blurrierEb = (k == 0) ? refBlurrierM0 : ((k == 1) ? refBlurrierM1 : refBlurrierM2);
                        if (b == 1)
                        {
                            float refBandE = (k == 0) ? chRefEM.x : ((k == 1) ? chRefEM.y : chRefEM.z);
                            cleanCurE = max(0.0, chRefEM.w - gTerm);
                            cleanRefE = max(0.0, refBandE - gTerm);
                            if (!hasOwnCMEb)
                            {
                                vec2 mvCK = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(k), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / vec2(max(1.0, float(TD_CSUB_X)), max(1.0, float(TD_CSUB_Y)));
                                float wgMEb = td_band_warp_gain(1, mvCK), wgHEb = td_band_warp_gain(2, mvCK);
                                float refBandHEb = (k == 0) ? chRefEH.x : ((k == 1) ? chRefEH.y : chRefEH.z);
                                float gTermHEb = max(0.0, retG) * TD_GAIN_FINE * max(0.0, u_psd_fine);
                                bool hAlsoAttenEb = (max(0.0, refBandHEb - gTermHEb) < wgHEb * max(0.0, chRefEH.w - gTermHEb));
                                float nEffOwnEb = td_effective_samples_for_band(1, nPool);
                                blurrierEb = hAlsoAttenEb && td_ref_spatially_blurrier(chRefEM.w, refBandE, C[k][k], gTerm, qMarginChEb, nEffOwnEb, wgMEb);
                            }
                        }
                        else if (b == 2)
                        {
                            float refBandE = (k == 0) ? chRefEH.x : ((k == 1) ? chRefEH.y : chRefEH.z);
                            cleanCurE = max(0.0, chRefEH.w - gTerm);
                            cleanRefE = max(0.0, refBandE - gTerm);
                            if (!blurrierEb && betaBiPred > 0.0)
                            {
                                vec2 mvCK = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(k), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / vec2(max(1.0, float(TD_CSUB_X)), max(1.0, float(TD_CSUB_Y)));
                                float wgHEb = td_band_warp_gain(2, mvCK);
                                float ownCkkEb = hasOwnEb ? ((k == 0) ? ownDiagEb.x : ((k == 1) ? ownDiagEb.y : ownDiagEb.z)) : C[k][k];
                                float nEffOwnEb = td_effective_samples_for_band(2, hasOwnEb ? ownNEb : nPool);
                                blurrierEb = td_ref_spatially_blurrier(chRefEH.w, refBandE, ownCkkEb, gTerm, qMarginChEb, nEffOwnEb, wgHEb);
                            }
                        }
                        if (betaBiPred > 0.0)
                        {
                            float uPerpClean = td_est_ortho_bipred(C[k][k], C[partner][partner], C[k][partner], retG, bGain, psdScale, 0.0);
                            float cBiPred = uPerpClean;
                            float cSelfCap = max(0.0, C[k][k]);
                            if (b >= 1)
                            {
                                float curBandE = (b == 1) ? chRefEM.w : chRefEH.w;
                                float refBandE = (b == 1)
                                    ? ((k == 0) ? chRefEM.x : ((k == 1) ? chRefEM.y : chRefEM.z))
                                    : ((k == 0) ? chRefEH.x : ((k == 1) ? chRefEH.y : chRefEH.z));
                                if (cleanRefE >= cleanCurE)
                                {
                                    float deltaE = td_est_energy_deficit(refBandE, curBandE, retG, bGain, psdScale);
                                    cBiPred = max(uPerpClean, deltaE);
                                    cSelfCap = min(cSelfCap, uPerpClean + deltaE);
                                }
                                else if (blurrierEb)
                                {
                                    cBiPred = 0.0;
                                    cSelfCap = 0.0;
                                }
                                else
                                {
                                    cSelfCap = min(cSelfCap, uPerpClean);
                                }
                            }
                            cBiPred = min(cBiPred, cSelfCap);
                            rawC = mix(rawCBase, cBiPred, betaBiPred);
                            upperCap = mix(upperCap, cSelfCap, betaBiPred);
                        }
                        if (asymEbLoop && b >= 1 && !blurrierEb)
                        {
                            float curBandEEb = (b == 1) ? chRefEM.w : chRefEH.w;
                            float refBandEEb = (b == 1)
                                ? ((k == 0) ? chRefEM.x : ((k == 1) ? chRefEM.y : chRefEM.z))
                                : ((k == 0) ? chRefEH.x : ((k == 1) ? chRefEH.y : chRefEH.z));
                            float ownCkkAsym = hasOwnEb ? ((k == 0) ? ownDiagEb.x : ((k == 1) ? ownDiagEb.y : ownDiagEb.z)) : C[k][k];
                            float nEffOwnAsym = td_effective_samples_for_band(b, hasOwnEb ? ownNEb : nPool);
                            float cAsymEb = td_asymmetric_parseval_deficit_c(curBandEEb, refBandEEb, ownCkkAsym, C[k][k], gTerm, qMarginChEb, nEffOwnAsym);
                            if (cAsymEb > 0.0)
                            {
                                rawC = max(rawC, cAsymEb);
                                upperCap = max(upperCap, cAsymEb);
                            }
                        }
                        if (blurrierEb)
                        {
                            rawC = 0.0;
                            upperCap = 0.0;
                        }
                        float clipC = clamp(rawC, 0.0, upperCap);
                        float vSample = td_sampling_var_cross_moment(C[k][k], C[partner][partner], C[k][partner], nEff);
                        if (!td_is_bad(rawC) && !td_is_bad(vSample))
                        {
                            vec4 recK = vec4(clipC, rawC, vSample, float(cellAc + 1));
                            if (asymEbLoop)
                            {
                                int rs = min(td_ref_role(k), 2);
                                outRecPerRef[rs] = recK;
                            }
                            else
                            {
                                outRec = recK;
                                break;
                            }
                        }
                        else if (!asymEbLoop)
                        {
                            break;
                        }
                    }
                }
            }
        }
        if (asymEbLoop)
        {
            imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, (0 * 2 + chIdx) * TD_CH + cell.y), outRecPerRef[0]);
            imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, (1 * 2 + chIdx) * TD_CH + cell.y), outRecPerRef[1]);
            imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, (2 * 2 + chIdx) * TD_CH + cell.y), outRecPerRef[2]);
        }
        else
        {
            imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, chIdx * TD_CH + cell.y), outRec);
        }
    }
}
)GLSL";

		const std::string& CachedPassChromaEbPriorPrepBody()
		{
			static const std::string cached = std::string(kPassChromaEbPriorPrepPart1) + kPassChromaEbPriorPrepPart2;
			return cached;
		}

		std::string BuildPassChromaEbPriorPrepBody()
		{
			return CachedPassChromaEbPriorPrepBody();
		}

		// ---- PASS C2EB-REDUCE (OPT-4): Parallel (6 x 2) 1-Slice-Per-WG 4-Pass 8-Bit IEEE-754 Radix Exact Median + tau^2 ----
		// Dispatch: 6 x 2 x 1 workgroups of 16x16 threads (slot = gl_WorkGroupID.x = b*2+ac, chIdx = gl_WorkGroupID.y).
		// Output: eb_prior (6 x 2 RGBA32F): x = b*2 + ac, y = chIdx (0=Cb, 1=Cr); .x = U_j, .y = tau^2, .z = validCnt, .w = 0.0.
		extern const char* const kPassChromaEbPriorHeader = R"GLSL(
#define TD_EB_TILES ((TD_CW * TD_CH + 255) / 256)
shared uint td_ceb_hist[256];
shared float td_ceb_r0[256];
shared float td_ceb_r1[256];
shared float td_ceb_r2[256];
shared float td_ceb_r3[256];
shared float td_ceb_r4[256];
shared uint td_ceb_u0[256];
shared uint td_ceb_u1[256];
shared uint td_ceb_cfg[8];
shared float td_ceb_mean_raw;
shared float td_ceb_tau_out;
shared float td_ceb_p1cnt;
shared float td_ceb_sum_se;
shared float td_ceb_pos_sum;
shared float td_ceb_pos_cnt;
)GLSL";

		extern const char* const kPassChromaEbPriorReduce = R"GLSL(
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
int slot = int(gl_WorkGroupID.x);
int chIdx = int(gl_WorkGroupID.y);
int refSlot = slot / 6;
int subSlot = slot % 6;
int b = subSlot / 2;
int ac = subSlot & 1;
int scratchRowBase = (refSlot * 2 + chIdx) * TD_CH;
int targetTag = ac + 1;
int totalCells = TD_CW * TD_CH;

td_ceb_hist[tid] = 0u;
memoryBarrierShared();
barrier();

float locSumRaw = 0.0;
float locSumSe = 0.0;
float locCnt = 0.0;
float locPosSum = 0.0;
float locPosCnt = 0.0;
for (int tile = 0; tile < TD_EB_TILES; ++tile)
{
    int idx = tile * 256 + tid;
    if (idx < totalCells)
    {
        int cx = idx % TD_CW;
        int cy = idx / TD_CW;
        vec4 ev = texelFetch(eb_scratch, ivec2(b * TD_CW + cx, scratchRowBase + cy), 0);
        if (int(round(ev.w)) == targetTag)
        {
            locSumRaw += ev.y;
            locSumSe += ev.z;
            locCnt += 1.0;
            float xv = max(0.0, ev.x);
            if (xv > 0.0) { locPosSum += xv; locPosCnt += 1.0; }
            uint bits = floatBitsToUint(xv) & 0x7FFFFFFFu;
            atomicAdd(td_ceb_hist[bits >> 24u], 1u);
        }
    }
}
td_ceb_r0[tid] = locSumRaw;
td_ceb_r1[tid] = locSumSe;
td_ceb_r2[tid] = locCnt;
td_ceb_r3[tid] = locPosSum;
td_ceb_r4[tid] = locPosCnt;
memoryBarrierShared();
barrier();

if (lx == 0)
{
    int ro = ly * 16;
    float s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0, s4 = 0.0;
    for (int i = 0; i < 16; ++i) { s0 += td_ceb_r0[ro + i]; s1 += td_ceb_r1[ro + i]; s2 += td_ceb_r2[ro + i]; s3 += td_ceb_r3[ro + i]; s4 += td_ceb_r4[ro + i]; }
    td_ceb_r0[ro] = s0; td_ceb_r1[ro] = s1; td_ceb_r2[ro] = s2; td_ceb_r3[ro] = s3; td_ceb_r4[ro] = s4;
}
memoryBarrierShared();
barrier();

if (tid == 0)
{
    float totRaw = 0.0, totSe = 0.0, p1Cnt = 0.0, totPosSum = 0.0, totPosCnt = 0.0;
    for (int r = 0; r < 16; ++r)
    {
        totRaw += td_ceb_r0[r * 16]; totSe += td_ceb_r1[r * 16]; p1Cnt += td_ceb_r2[r * 16];
        totPosSum += td_ceb_r3[r * 16]; totPosCnt += td_ceb_r4[r * 16];
    }
    uint nU = uint(max(0, int(round(p1Cnt))));
    td_ceb_p1cnt = p1Cnt;
    td_ceb_sum_se = totSe;
    td_ceb_pos_sum = totPosSum;
    td_ceb_pos_cnt = totPosCnt;
    td_ceb_mean_raw = (p1Cnt > 0.5) ? (totRaw / p1Cnt) : 0.0;
    td_ceb_tau_out = 0.0;
    td_ceb_cfg[5] = nU;
    td_ceb_cfg[6] = 0u;
    td_ceb_cfg[7] = 0u;
    if (nU == 0u)
    {
        td_ceb_cfg[0] = 0u; td_ceb_cfg[1] = 0u; td_ceb_cfg[2] = 0u; td_ceb_cfg[3] = 0u; td_ceb_cfg[4] = 2u;
    }
    else
    {
        // Pass 4 Fix 1: Exact median FIRST (unbiased on textured frames), Q3 fallback ONLY when median == 0 (1:1 CPU).
        uint posCntU = uint(max(0, int(round(totPosCnt))));
        uint zeroCnt = (posCntU <= nU) ? (nU - posCntU) : 0u;
        uint medLo = (nU - 1u) / 2u;
        uint medHi = nU / 2u;
        uint kLo = (zeroCnt <= medHi) ? medLo : ((3u * (nU - 1u)) / 4u);
        uint kHi = (zeroCnt <= medHi) ? medHi : ((3u * (nU - 1u) + 3u) / 4u);
        uint acc = 0u;
        uint bLo = 0u, bHi = 0u, rLo = 0u, rHi = 0u;
        bool fLo = false, fHi = false;
        for (uint i = 0u; i < 256u; ++i)
        {
            uint h = td_ceb_hist[i];
            if (!fLo && acc + h > kLo) { bLo = i; rLo = kLo - acc; fLo = true; }
            if (!fHi && acc + h > kHi) { bHi = i; rHi = kHi - acc; fHi = true; break; }
            acc += h;
        }
        td_ceb_cfg[0] = bLo << 24u;
        td_ceb_cfg[1] = bHi << 24u;
        td_ceb_cfg[2] = rLo;
        td_ceb_cfg[3] = rHi;
        td_ceb_cfg[4] = (bLo == bHi) ? 0u : 1u;
    }
}
memoryBarrierShared();
barrier();

// Carbon LOW-3: Keep ALL barriers strictly workgroup-uniform (zero `break` inside barrier loop; mirrors Luma p2eb!).
float meanRaw = td_ceb_mean_raw;
for (int pass = 1; pass <= 3; ++pass)
{
    uint state = td_ceb_cfg[4];
    bool needTau = (pass == 1) && (td_ceb_cfg[5] >= 2u);
    bool needScan = (state != 2u) || needTau;
    uint shift = uint((3 - pass) * 8);
    uint mask = 0xFFFFFFFFu << (shift + 8u);
    uint prefLo = td_ceb_cfg[0];
    uint prefHi = td_ceb_cfg[1];

    if (needScan && state == 0u)
        td_ceb_hist[tid] = 0u;
    memoryBarrierShared();
    barrier();

    float locM2 = 0.0;
    uint locMaxLo = 0u;
    uint locMinHi = 0xFFFFFFFFu;
    if (needScan)
    {
        for (int tile = 0; tile < TD_EB_TILES; ++tile)
        {
            int idx = tile * 256 + tid;
            if (idx < totalCells)
            {
                int cx = idx % TD_CW;
                int cy = idx / TD_CW;
                vec4 ev = texelFetch(eb_scratch, ivec2(b * TD_CW + cx, scratchRowBase + cy), 0);
                if (int(round(ev.w)) == targetTag)
                {
                    if (needTau) { float dr = ev.y - meanRaw; locM2 += dr * dr; }
                    if (state == 0u)
                    {
                        uint bits = floatBitsToUint(max(0.0, ev.x)) & 0x7FFFFFFFu;
                        if ((bits & mask) == prefLo)
                            atomicAdd(td_ceb_hist[(bits >> shift) & 255u], 1u);
                    }
                    else if (state == 1u)
                    {
                        uint bits = floatBitsToUint(max(0.0, ev.x)) & 0x7FFFFFFFu;
                        if ((bits & mask) == prefLo) locMaxLo = max(locMaxLo, bits);
                        if ((bits & mask) == prefHi) locMinHi = min(locMinHi, bits);
                    }
                }
            }
        }
        if (needTau) td_ceb_r0[tid] = locM2;
        if (state == 1u) { td_ceb_u0[tid] = locMaxLo; td_ceb_u1[tid] = locMinHi; }
    }
    memoryBarrierShared();
    barrier();

    if (needScan && (needTau || state == 1u) && lx == 0)
    {
        int ro = ly * 16;
        if (needTau)
        {
            float sm = 0.0;
            for (int i = 0; i < 16; ++i) sm += td_ceb_r0[ro + i];
            td_ceb_r0[ro] = sm;
        }
        if (state == 1u)
        {
            uint mx = 0u, mn = 0xFFFFFFFFu;
            for (int i = 0; i < 16; ++i) { mx = max(mx, td_ceb_u0[ro + i]); mn = min(mn, td_ceb_u1[ro + i]); }
            td_ceb_u0[ro] = mx; td_ceb_u1[ro] = mn;
        }
    }
    memoryBarrierShared();
    barrier();

    if (needScan && tid == 0)
    {
        if (needTau)
        {
            float totM2 = 0.0;
            for (int r = 0; r < 16; ++r) totM2 += td_ceb_r0[r * 16];
            float p1Cnt = td_ceb_p1cnt;
            float varRaw = max(0.0, totM2 / (p1Cnt - 1.0));
            float meanSe = td_ceb_sum_se / p1Cnt;
            td_ceb_tau_out = max(0.0, varRaw - meanSe);
        }
        if (state == 1u)
        {
            uint gMax = 0u, gMin = 0xFFFFFFFFu;
            for (int r = 0; r < 16; ++r) { gMax = max(gMax, td_ceb_u0[r * 16]); gMin = min(gMin, td_ceb_u1[r * 16]); }
            td_ceb_cfg[6] = gMax; td_ceb_cfg[7] = gMin; td_ceb_cfg[4] = 2u;
        }
        else if (state == 0u)
        {
            uint kLo = td_ceb_cfg[2]; uint kHi = td_ceb_cfg[3];
            uint acc = 0u, bLo = 0u, bHi = 0u, rLo = 0u, rHi = 0u;
            bool fLo = false, fHi = false;
            for (uint i = 0u; i < 256u; ++i)
            {
                uint h = td_ceb_hist[i];
                if (!fLo && acc + h > kLo) { bLo = i; rLo = kLo - acc; fLo = true; }
                if (!fHi && acc + h > kHi) { bHi = i; rHi = kHi - acc; fHi = true; break; }
                acc += h;
            }
            uint newLo = prefLo | (bLo << shift);
            uint newHi = prefLo | (bHi << shift);
            td_ceb_cfg[0] = newLo; td_ceb_cfg[1] = newHi;
            td_ceb_cfg[2] = rLo; td_ceb_cfg[3] = rHi;
            if (pass == 3) { td_ceb_cfg[6] = newLo; td_ceb_cfg[7] = newHi; td_ceb_cfg[4] = 2u; }
            else if (bLo != bHi) { td_ceb_cfg[4] = 1u; }
        }
    }
    memoryBarrierShared();
    barrier();
}

if (tid == 0)
{
    float outU = (td_ceb_cfg[5] >= 1u)
        ? (0.5 * (uintBitsToFloat(td_ceb_cfg[6]) + uintBitsToFloat(td_ceb_cfg[7])))
        : 0.0;
    if (outU <= TD_NUM_FLOOR && td_ceb_pos_cnt > 0.5)
        outU = td_ceb_pos_sum / td_ceb_pos_cnt;
    imageStore(eb_prior, ivec2(slot, chIdx), vec4(max(0.0, outU), td_ceb_tau_out, td_ceb_p1cnt, 0.0));
}
)GLSL";

		// ---- PASS C2B: Chan-Pebay Merge + Blind A1/A2/A2e/A3 + EB Shrinkage + Active-Set Solve (Cb & Cr) ----
		// PROD-GPU-PERF-16: Parallelize chIdx across gl_GlobalInvocationID.y (2*TD_CH rows) so FXC cs_5_0
		// compiles 1 channel loop (3 bands) instead of 2x3 = 6 unrolled Cholesky solvers (~15x faster FXC compile!).
		extern const char* const kPassChromaMergeSolvePart1 = R"GLSL(
int chIdx = int(gl_GlobalInvocationID.y) / TD_CH;
ivec2 cell = ivec2(int(gl_GlobalInvocationID.x), int(gl_GlobalInvocationID.y) % TD_CH);
if (chIdx >= 2 || cell.x >= TD_CW || cell.y >= TD_CH)
    return;

int K = int(round(u_k));
int hPoolR = int(round(u_pool_r_h));
int estMode = int(round(u_estimator));
bool bokehAllowL = (u_bokeh_mode > 0.5);
bool enableEb = (u_enable_eb > 0.5);
bool useA2ePrior = (u_use_a2e_prior > 0.5);
bool coarseOnly = (u_coarse_only > 0.5);
bool realTimeLmOnly = (u_realtime_lm_only > 0.5);

vec4 priorTexel = texelFetch(cell_prior, cell, 0);
int expFocusBits = int(round(priorTexel.y));
int ogMeta = int(round(texelFetch(cell_own_grain, cell, 0).w));
bool focusChange = ((expFocusBits & 1) != 0) || ((ogMeta & 1) != 0);
bool isDefocused = ((expFocusBits & 2) != 0);
float bokehFocusConf = isDefocused ? 0.0 : 1.0;
bool bokehSkipH = ((ogMeta & 8) != 0);
bool focusMapNonFin = false;
#if defined(TD_USE_CHROMA_FOCUS_MAP) && TD_USE_CHROMA_FOCUS_MAP
{
    vec4 fm = texelFetch(ch_focus_map, cell, 0);
    if (fm.x > 0.5) focusChange = true;
    if (fm.w > 0.5) focusMapNonFin = true;
    if (!isDefocused && !focusMapNonFin)
        bokehFocusConf = clamp(fm.y, 0.0, 1.0);
    else
        bokehFocusConf = 0.0;
    if (bokehFocusConf <= TD_NUM_FLOOR) bokehSkipH = true;
}
#endif
bool isFace = (u_has_face_mask > 0.5) && (texelFetch(face_mask, cell, 0).x > 0.5);

int wMask = int(round(texelFetch(warp_diag, cell, 0).y));
bool cellNonFinite = ((wMask & (7 | 16 | 32)) != 0) || ((ogMeta & 2) != 0) || focusMapNonFin;
bool cellStepScaleBad = false;
bool cellSingular = false;
bool cellSingleRefA2 = false;

for (int k = 0; k < K; ++k)
{
    if (texelFetch(motion_gate, ivec2(k * TD_CW + cell.x, cell.y), 0).z > 0.5)
        cellNonFinite = true;
}

float rawGvCb = priorTexel.x;
float rawGvCr = (u_cell_prior_has_cr_grain > 0.5) ? priorTexel.w : priorTexel.x;
float retGVar[2];
retGVar[0] = 0.0;
retGVar[1] = 0.0;
if (td_is_bad(rawGvCb) || rawGvCb < 0.0) cellNonFinite = true;
else retGVar[0] = rawGvCb;
if (td_is_bad(rawGvCr) || rawGvCr < 0.0) cellNonFinite = true;
else retGVar[1] = rawGvCr;

float rawStepScale = (u_cell_prior_has_step_scale > 0.5) ? priorTexel.z : 1.0;
float cellStepScale = 0.0;
if (td_is_bad(rawStepScale) || !(rawStepScale > 0.0)) { cellNonFinite = true; cellStepScaleBad = true; }
else cellStepScale = clamp(rawStepScale, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX);
float cellStepScaleSq = cellStepScale * cellStepScale;

// CHR-LOW-3: Pool own-grain variance over hPoolR (matching CPU TdV2Chroma.h hPoolR!).
vec2 ogSumPool = vec2(0.0);
float ogCntPool = 0.0;
for (int dy = -hPoolR; dy <= hPoolR; ++dy)
{
    int ncy = cell.y + dy;
    if (ncy < 0 || ncy >= TD_CH) continue;
    for (int dx = -hPoolR; dx <= hPoolR; ++dx)
    {
        int ncx = cell.x + dx;
        if (ncx < 0 || ncx >= TD_CW) continue;
        vec3 ogT = texelFetch(cell_own_grain, ivec2(ncx, ncy), 0).xyz;
        ogSumPool += ogT.xy;
        ogCntPool += ogT.z;
    }
}
vec2 ownGrainVar = (ogCntPool > 0.5) ? max(vec2(0.0), ogSumPool / ogCntPool) : vec2(0.0);
)GLSL";

		extern const char* const kPassChromaMergeSolvePart2a = R"GLSL(
{
    vec4 bandW[3];
    bandW[0] = vec4(0.0); bandW[1] = vec4(0.0); bandW[2] = vec4(0.0);
    // PROD-GPU-BUG-18: Classify activity (flat vs textured) BEFORE unsplit Projection-IR grain estimation (TdV2Chroma.h:3637).
    float chRetGVar = retGVar[chIdx];
    float chOwnGVar = (chIdx == 0) ? ownGrainVar.x : ownGrainVar.y;
    float mVarCell = (chIdx == 0) ? max(0.0, texelFetch(cell_stats_cb, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0).z)
                                  : max(0.0, texelFetch(cell_stats_cr, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0).z);
    float hVarCell = (chIdx == 0) ? max(0.0, texelFetch(cell_stats_cb, ivec2(2 * TD_CW + cell.x, 2 * TD_CH + cell.y), 0).z)
                                  : max(0.0, texelFetch(cell_stats_cr, ivec2(2 * TD_CW + cell.x, 2 * TD_CH + cell.y), 0).z);
    float cleanTexMH = max(0.0, mVarCell - chRetGVar * TD_GAIN_MID * u_psd_mid) +
                       max(0.0, hVarCell - chRetGVar * TD_GAIN_FINE * u_psd_fine);
    int cellAc = (cleanTexMH > u_activity_tex_floor) ? 1 : 0;
    if (!cellNonFinite && u_has_clean_split < 0.5 && chRetGVar <= TD_NUM_FLOOR && !coarseOnly && !isFace && !focusChange && !isDefocused)
        chRetGVar = td_chroma_unsplit_proj_ir(cell, chIdx, K, hPoolR);

    bool refBlurrierM0 = false;
    bool refBlurrierM1 = false;
    bool refBlurrierM2 = false;
    float ownCM[3][3];
    for (int oi = 0; oi < 3; ++oi) for (int oj = 0; oj < 3; ++oj) ownCM[oi][oj] = 0.0;
    bool hasOwnCM = false;
    if (!coarseOnly)
    {
        vec4 mT0 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(TD_CW + cell.x, cell.y), 0)
                                : texelFetch(cell_stats_cr, ivec2(TD_CW + cell.x, cell.y), 0);
        if (mT0.x > 0.5)
        {
            vec4 mT1 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(TD_CW + cell.x, TD_CH + cell.y), 0)
                                    : texelFetch(cell_stats_cr, ivec2(TD_CW + cell.x, TD_CH + cell.y), 0);
            vec4 mT2 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0)
                                    : texelFetch(cell_stats_cr, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0);
            float invNm = 1.0 / mT0.x;
            vec3 ownDm = vec3(
                max(0.0, mT1.x * invNm + mT0.y * mT0.y),
                max(0.0, mT1.w * invNm + mT0.z * mT0.z),
                max(0.0, mT2.y * invNm + mT0.w * mT0.w));
            ownCM[0][0] = ownDm.x; ownCM[1][1] = ownDm.y; ownCM[2][2] = ownDm.z;
            ownCM[0][1] = mT1.y * invNm + mT0.y * mT0.z; ownCM[1][0] = ownCM[0][1];
            ownCM[0][2] = mT1.z * invNm + mT0.y * mT0.w; ownCM[2][0] = ownCM[0][2];
            ownCM[1][2] = mT2.x * invNm + mT0.z * mT0.w; ownCM[2][1] = ownCM[1][2];
            hasOwnCM = true;
            if (estMode != 1)
            {
                vec4 chRefEM0 = texelFetch(ch_ref_energy, ivec2(cell.x, chIdx * TD_CH + cell.y), 0);
                vec4 chRefEH0 = texelFetch(ch_ref_energy, ivec2(TD_CW + cell.x, chIdx * TD_CH + cell.y), 0);
                float effChRetGM = chRetGVar * td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, chOwnGVar + chRetGVar);
                float gTermM = effChRetGM * TD_GAIN_MID * u_psd_mid;
                float gTermHM = effChRetGM * TD_GAIN_FINE * u_psd_fine;
                float effBlurNoiseChM = max(2.0 * TD_BASE_QUANT_VAR, (u_a2_valid > 0.5) ? max(0.0, u_a2_total_var) : 0.0);
                float qMarginM = effBlurNoiseChM * TD_GAIN_MID * cellStepScaleSq;
                float qMarginHM = effBlurNoiseChM * TD_GAIN_FINE * cellStepScaleSq;
                float nEffOwnM = td_effective_samples_for_band(1, mT0.x);
                float curCleanHChM = max(0.0, chRefEH0.w - gTermHM);
                bool asym2bInit = (u_enable_asym_blind_c > 0.5);
                vec3 ownDh2b = vec3(0.0);
                if (asym2bInit)
                {
                    vec4 hT0 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(2 * TD_CW + cell.x, cell.y), 0)
                                            : texelFetch(cell_stats_cr, ivec2(2 * TD_CW + cell.x, cell.y), 0);
                    if (hT0.x > 0.5)
                    {
                        vec4 hT1 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(2 * TD_CW + cell.x, TD_CH + cell.y), 0)
                                                : texelFetch(cell_stats_cr, ivec2(2 * TD_CW + cell.x, TD_CH + cell.y), 0);
                        vec4 hT2 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(2 * TD_CW + cell.x, 2 * TD_CH + cell.y), 0)
                                                : texelFetch(cell_stats_cr, ivec2(2 * TD_CW + cell.x, 2 * TD_CH + cell.y), 0);
                        float invNh = 1.0 / hT0.x;
                        ownDh2b = vec3(
                            max(0.0, hT1.x * invNh + hT0.y * hT0.y),
                            max(0.0, hT1.w * invNh + hT0.z * hT0.z),
                            max(0.0, hT2.y * invNh + hT0.w * hT0.w));
                    }
                }
                vec2 cSubVec2b = vec2(max(1.0, float(TD_CSUB_X)), max(1.0, float(TD_CSUB_Y)));
                if (K > 0 && !td_is_exact_copy(0) && texelFetch(motion_gate, ivec2(cell.x, cell.y), 0).y > 0.0)
                {
                    vec2 mvC0 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(0), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / cSubVec2b;
                    float wgM0 = td_band_warp_gain(1, mvC0), wgH0 = td_band_warp_gain(2, mvC0);
                    bool hAtt0 = (max(0.0, chRefEH0.x - gTermHM) < wgH0 * curCleanHChM) ||
                                 (asym2bInit && (((chRefEH0.x - wgH0 * chRefEH0.w) - ownDh2b.x) <= qMarginHM));
                    refBlurrierM0 = hAtt0 && td_ref_spatially_blurrier(chRefEM0.w, chRefEM0.x, ownDm.x, gTermM, qMarginM, nEffOwnM, wgM0);
                }
                if (K > 1 && !td_is_exact_copy(1) && texelFetch(motion_gate, ivec2(TD_CW + cell.x, cell.y), 0).y > 0.0)
                {
                    vec2 mvC1 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(1), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / cSubVec2b;
                    float wgM1 = td_band_warp_gain(1, mvC1), wgH1 = td_band_warp_gain(2, mvC1);
                    bool hAtt1 = (max(0.0, chRefEH0.y - gTermHM) < wgH1 * curCleanHChM) ||
                                 (asym2bInit && (((chRefEH0.y - wgH1 * chRefEH0.w) - ownDh2b.y) <= qMarginHM));
                    refBlurrierM1 = hAtt1 && td_ref_spatially_blurrier(chRefEM0.w, chRefEM0.y, ownDm.y, gTermM, qMarginM, nEffOwnM, wgM1);
                }
                if (K > 2 && !td_is_exact_copy(2) && texelFetch(motion_gate, ivec2(2 * TD_CW + cell.x, cell.y), 0).y > 0.0)
                {
                    vec2 mvC2 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(2), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / cSubVec2b;
                    float wgM2 = td_band_warp_gain(1, mvC2), wgH2 = td_band_warp_gain(2, mvC2);
                    bool hAtt2 = (max(0.0, chRefEH0.z - gTermHM) < wgH2 * curCleanHChM) ||
                                 (asym2bInit && (((chRefEH0.z - wgH2 * chRefEH0.w) - ownDh2b.z) <= qMarginHM));
                    refBlurrierM2 = hAtt2 && td_ref_spatially_blurrier(chRefEM0.w, chRefEM0.z, ownDm.z, gTermM, qMarginM, nEffOwnM, wgM2);
                }
            }
        }
    }
    for (int b = 0; b < 3; ++b)
    {
        if (realTimeLmOnly && b == 2)
        {
            bandW[2] = vec4(0.0);
            vec4 diagZero = vec4(0.0, 0.0, 0.0, cellNonFinite ? -2.0 : (focusChange ? -1.0 : 0.0));
            if (chIdx == 0) imageStore(cell_diag_cb, ivec2(2 * TD_CW + cell.x, cell.y), diagZero);
            else            imageStore(cell_diag_cr, ivec2(2 * TD_CW + cell.x, cell.y), diagZero);
            continue;
        }
        int centerMask = 0;
        for (int kk = 0; kk < K; ++kk)
        {
            vec4 mgK = texelFetch(motion_gate, ivec2(kk * TD_CW + cell.x, cell.y), 0);
            float mGK = (b == 0) ? mgK.x : ((b == 1) ? mgK.y : mgK.w);
            if (mGK > 0.0) centerMask |= (1 << kk);
        }
        int bandPoolR = (b == 0) ? int(round(u_pool_r_l)) : ((b == 1) ? int(round(u_pool_r_m)) : int(round(u_pool_r_h)));
        float nPool = 0.0;
        vec3 muPool = vec3(0.0);
        float s00 = 0.0, s01 = 0.0, s02 = 0.0, s11 = 0.0, s12 = 0.0, s22 = 0.0;
        bool hasOwnStats = false;
        vec3 ownDiag = vec3(0.0);
        float ownN = 0.0;

        if (centerMask != 0)
        {
            for (int dy = -2; dy <= 2; ++dy)
            {
                if (abs(dy) > bandPoolR) continue;
                int ncy = cell.y + dy;
                if (ncy < 0 || ncy >= TD_CH) continue;
                for (int dx = -2; dx <= 2; ++dx)
                {
                    if (abs(dx) > bandPoolR) continue;
                    int ncx = cell.x + dx;
                    if (ncx < 0 || ncx >= TD_CW) continue;
                    vec4 t0 = (chIdx == 0)
                        ? texelFetch(cell_stats_cb, ivec2(b * TD_CW + ncx, ncy), 0)
                        : texelFetch(cell_stats_cr, ivec2(b * TD_CW + ncx, ncy), 0);
                    float nc = t0.x;
                    if (nc <= 0.5) continue;
                    vec4 t2full = (chIdx == 0)
                        ? texelFetch(cell_stats_cb, ivec2(b * TD_CW + ncx, 2 * TD_CH + ncy), 0)
                        : texelFetch(cell_stats_cr, ivec2(b * TD_CW + ncx, 2 * TD_CH + ncy), 0);
                    int nbrMask = int(round(t2full.w));
                    if ((nbrMask & centerMask) != centerMask) continue;
                    vec3 muc = t0.yzw;
                    vec4 t1 = (chIdx == 0)
                        ? texelFetch(cell_stats_cb, ivec2(b * TD_CW + ncx, TD_CH + ncy), 0)
                        : texelFetch(cell_stats_cr, ivec2(b * TD_CW + ncx, TD_CH + ncy), 0);
                    vec2 t2 = t2full.xy;
                    if (dx == 0 && dy == 0)
                    {
                        float invOwn = 1.0 / nc;
                        ownDiag = vec3(
                            max(0.0, t1.x * invOwn + muc.x * muc.x),
                            max(0.0, t1.w * invOwn + muc.y * muc.y),
                            max(0.0, t2.y * invOwn + muc.z * muc.z));
                        ownN = nc;
                        hasOwnStats = true;
                    }
                    if (nPool <= 0.5)
                    {
                        nPool = nc; muPool = muc;
                        s00 = t1.x; s01 = t1.y; s02 = t1.z; s11 = t1.w; s12 = t2.x; s22 = t2.y;
                    }
                    else
                    {
                        float nNew = nPool + nc;
                        vec3 d = muc - muPool;
                        float w = (nPool * nc) / nNew;
                        muPool += d * (nc / nNew);
                        s00 += t1.x + d.x * d.x * w;
                        s01 += t1.y + d.x * d.y * w;
                        s02 += t1.z + d.x * d.z * w;
                        s11 += t1.w + d.y * d.y * w;
                        s12 += t2.x + d.y * d.z * w;
                        s22 += t2.y + d.z * d.z * w;
                        nPool = nNew;
                    }
                }
            }
        }

        vec4 ebT = texelFetch(eb_prior, ivec2(b * 2 + cellAc, chIdx), 0);
        float ebPriorU = max(0.0, ebT.x);
        float ebTauSq = max(0.0, ebT.y);
        bool ebHasA2e = (ebT.z > 0.5) && (ebPriorU >= 0.0);
        bool ebValid = enableEb && !coarseOnly && (ebT.z > 0.5) && (ebPriorU > 0.0);
        float bGain = td_band_gain(b);
        float a2BandTransfer = (coarseOnly && b == 0) ? 1.0 : bGain;
        float psdScale = td_psd_scale(b);
        float blockOwnU = (useA2ePrior && !coarseOnly && ebHasA2e)
            ? (ebPriorU * cellStepScaleSq)
            : ((u_a2_valid > 0.5) ? (u_a2_total_var * cellStepScaleSq * a2BandTransfer) : 0.0);
)GLSL";

		extern const char* const kPassChromaMergeSolvePart2b = R"GLSL(
        vec4 wOut = vec4(0.0);
        vec4 diagOut = vec4(0.0, 0.0, 0.0, blockOwnU);
        if (!isFace && !cellNonFinite && !cellStepScaleBad && nPool > 0.5)
        {
            float invN = 1.0 / nPool;
            float C[3][3];
            C[0][0] = max(0.0, s00 * invN + muPool.x * muPool.x);
            C[0][1] = s01 * invN + muPool.x * muPool.y;
            C[0][2] = s02 * invN + muPool.x * muPool.z;
            C[1][0] = C[0][1];
            C[1][1] = max(0.0, s11 * invN + muPool.y * muPool.y);
            C[1][2] = s12 * invN + muPool.y * muPool.z;
            C[2][0] = C[0][2];
            C[2][1] = C[1][2];
            C[2][2] = max(0.0, s22 * invN + muPool.z * muPool.z);
            for (int z = 0; z < K; ++z)
            {
                if ((centerMask & (1 << z)) == 0)
                {
                    for (int j = 0; j < K; ++j)
                    {
                        C[z][j] = 0.0;
                        C[j][z] = 0.0;
                    }
                }
            }

            diagOut.x = (K > 0) ? (hasOwnStats ? min(ownDiag.x, C[0][0]) : C[0][0]) : 0.0;
            diagOut.y = (K > 1) ? (hasOwnStats ? min(ownDiag.y, C[1][1]) : C[1][1]) : 0.0;
            diagOut.z = (K > 2) ? (hasOwnStats ? min(ownDiag.z, C[2][2]) : C[2][2]) : 0.0;

            // PROD-GPU-BUG-6A & 6B: Always compute cVec for per-cell blockOwnU = sumC / nC even when
            // u_a2_valid > 0.5 or u_reuse_luma_weights > 0.5, matching CPU TdV2Chroma.h:2652 & 3990 1:1!
            float nEff = td_effective_samples_for_band(b, nPool);
            vec4 chRefEM = texelFetch(ch_ref_energy, ivec2(cell.x, chIdx * TD_CH + cell.y), 0);
            vec4 chRefEH = texelFetch(ch_ref_energy, ivec2(TD_CW + cell.x, chIdx * TD_CH + cell.y), 0);
            float effBlurNoiseCh = max(2.0 * TD_BASE_QUANT_VAR, (u_a2_valid > 0.5) ? max(0.0, u_a2_total_var) : 0.0);
            float qMarginCh = effBlurNoiseCh * bGain * cellStepScaleSq;
            float effChRetGVar = chRetGVar * td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, chOwnGVar + chRetGVar);
            float cVec[3];
            cVec[0] = 0.0; cVec[1] = 0.0; cVec[2] = 0.0;
            bool asymBlindC = (u_enable_asym_blind_c > 0.5);
            bool blurBand0 = refBlurrierM0;
            bool blurBand1 = refBlurrierM1;
            bool blurBand2 = refBlurrierM2;
            bool anyEbHasA2e = ebHasA2e;
            float anyEbPriorU = ebPriorU;
            if (asymBlindC)
            {
                anyEbHasA2e = false;
                anyEbPriorU = 0.0;
            }
            for (int k = 0; k < K; ++k)
            {
                if ((centerMask & (1 << k)) == 0) continue;
                bool exactCopy = td_is_exact_copy(k);
                int rsK = min(td_ref_role(k), 2);
                vec4 ebTk = asymBlindC ? texelFetch(eb_prior, ivec2(rsK * 6 + b * 2 + cellAc, chIdx), 0) : ebT;
                float ebPriorUK = max(0.0, ebTk.x);
                float ebTauSqK = max(0.0, ebTk.y);
                bool ebHasA2eK = (ebTk.z > 0.5) && (ebPriorUK >= 0.0);
                bool ebValidK = enableEb && !coarseOnly && (ebTk.z > 0.5) && (asymBlindC || ebPriorUK > 0.0);
                if (asymBlindC && ebHasA2eK)
                {
                    anyEbHasA2e = true;
                    anyEbPriorU = max(anyEbPriorU, ebPriorUK);
                }
                float cA2Step = (u_a2_valid > 0.5)
                    ? ((u_a2_sigma_sent + (exactCopy ? 0.0 : u_a2_sigma_zero)) * cellStepScaleSq * a2BandTransfer)
                    : 0.0;
                int partner = td_find_independent_a1_partner_masked(K, k, centerMask);
                if (partner >= 0 && td_refs_collinear(C[k][k], C[partner][partner], C[k][partner], bGain))
                    partner = -1;
                float gTerm = max(0.0, effChRetGVar) * max(0.0, bGain) * max(0.0, psdScale);
                float cleanCurE = 0.0;
                float cleanRefE = 0.0;
                bool blurrierK = (k == 0) ? refBlurrierM0 : ((k == 1) ? refBlurrierM1 : refBlurrierM2);
                if (b >= 1)
                {
                    float curBandE = (b == 1) ? chRefEM.w : chRefEH.w;
                    float refBandE = (b == 1)
                        ? ((k == 0) ? chRefEM.x : ((k == 1) ? chRefEM.y : chRefEM.z))
                        : ((k == 0) ? chRefEH.x : ((k == 1) ? chRefEH.y : chRefEH.z));
                    cleanCurE = max(0.0, curBandE - gTerm);
                    cleanRefE = max(0.0, refBandE - gTerm);
                }
                if (b == 2 && !blurrierK && asymBlindC && !exactCopy && estMode != 1)
                {
                    vec2 mvCK = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(k), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / vec2(max(1.0, float(TD_CSUB_X)), max(1.0, float(TD_CSUB_Y)));
                    float refBandEH = (k == 0) ? chRefEH.x : ((k == 1) ? chRefEH.y : chRefEH.z);
                    float ownCkkH = hasOwnStats ? ((k == 0) ? ownDiag.x : ((k == 1) ? ownDiag.y : ownDiag.z)) : C[k][k];
                    float nEffOwnH = td_effective_samples_for_band(2, hasOwnStats ? ownN : nPool);
                    blurrierK = td_ref_spatially_blurrier(chRefEH.w, refBandEH, ownCkkH, gTerm, qMarginCh, nEffOwnH, td_band_warp_gain(2, mvCK));
                }
                if (!exactCopy && blurrierK)
                {
                    if (k == 0) blurBand0 = true;
                    else if (k == 1) blurBand1 = true;
                    else blurBand2 = true;
                }
                float cAsymK = 0.0;
                if (asymBlindC && !exactCopy && estMode != 1 && b >= 1 && !blurrierK)
                {
                    float curBandEA = (b == 1) ? chRefEM.w : chRefEH.w;
                    float refBandEA = (b == 1)
                        ? ((k == 0) ? chRefEM.x : ((k == 1) ? chRefEM.y : chRefEM.z))
                        : ((k == 0) ? chRefEH.x : ((k == 1) ? chRefEH.y : chRefEH.z));
                    float ownCkkA = hasOwnStats ? ((k == 0) ? ownDiag.x : ((k == 1) ? ownDiag.y : ownDiag.z)) : C[k][k];
                    float nEffOwnA = td_effective_samples_for_band(b, hasOwnStats ? ownN : nPool);
                    cAsymK = td_asymmetric_parseval_deficit_c(curBandEA, refBandEA, ownCkkA, C[k][k], gTerm, qMarginCh, nEffOwnA);
                }
                float cA2 = cA2Step;
                if (useA2ePrior && !coarseOnly && ebHasA2eK)
                {
                    if (exactCopy)
                        cA2 = 0.0;
                    else
                        cA2 = ((partner >= 0) ? (ebPriorUK + 3.0 * sqrt(ebTauSqK)) : ebPriorUK) * cellStepScaleSq;
                }
                else if (!exactCopy && u_use_empirical_u > 0.5 && estMode != 1 &&
                         ((realTimeLmOnly && b == 1) || (b == 2 && partner >= 0)))
                {
                    if (realTimeLmOnly && b == 1)
                    {
                        float refBandEA2 = (k == 0) ? chRefEM.x : ((k == 1) ? chRefEM.y : chRefEM.z);
                        float deltaEA2 = td_est_energy_deficit(refBandEA2, chRefEM.w, effChRetGVar, bGain, psdScale);
                        cA2 = max(cA2, deltaEA2);
                    }
                    else
                    {
                        float diffCleanA2 = cleanRefE - cleanCurE;
                        if (diffCleanA2 > qMarginCh && cleanRefE > TD_NUM_FLOOR)
                        {
                            float dropGate = td_smoothstep_c1(0.25, 0.50, diffCleanA2 / cleanRefE);
                            float snrGate = td_smoothstep_c1(qMarginCh, 2.0 * qMarginCh, diffCleanA2);
                            float refBandEA2 = (k == 0) ? chRefEH.x : ((k == 1) ? chRefEH.y : chRefEH.z);
                            float deltaEA2 = td_est_energy_deficit(refBandEA2, chRefEH.w, effChRetGVar, bGain, psdScale) * dropGate * snrGate;
                            cA2 = max(cA2, deltaEA2);
                        }
                    }
                }
                cA2 = min(cA2, C[k][k]);
                float cA1 = cA2;
                float cOwnK = 0.0;
                float betaBiPred = 0.0;
                if (partner >= 0)
                {
                    float cRawBase = C[k][partner] - gTerm;
                    float cRaw = cRawBase;
                    float upperCap = max(0.0, min(C[k][k], C[partner][partner]));
                    betaBiPred = td_bipred_indicator(C[k][k], C[partner][partner], C[k][partner], nEff, TD_BASE_QUANT_VAR * bGain);
                    if (betaBiPred > 0.0 && hasOwnCM)
                    {
                        float rEmK = (k == 0) ? chRefEM.x : ((k == 1) ? chRefEM.y : chRefEM.z);
                        float rEmP = (partner == 0) ? chRefEM.x : ((partner == 1) ? chRefEM.y : chRefEM.z);
                        betaBiPred *= td_bipred_ref_align_gate(rEmK, rEmP, ownCM[k][k], ownCM[partner][partner], ownCM[k][partner], 2.0 * TD_BASE_QUANT_VAR * TD_GAIN_MID);
                    }
                    if (b == 2 && !blurrierK && betaBiPred > 0.0 && !exactCopy && estMode != 1)
                    {
                        vec2 mvCK = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(k), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / vec2(max(1.0, float(TD_CSUB_X)), max(1.0, float(TD_CSUB_Y)));
                        float refBandE = (k == 0) ? chRefEH.x : ((k == 1) ? chRefEH.y : chRefEH.z);
                        float ownCkkK = hasOwnStats ? ((k == 0) ? ownDiag.x : ((k == 1) ? ownDiag.y : ownDiag.z)) : C[k][k];
                        float nEffOwnK = td_effective_samples_for_band(2, hasOwnStats ? ownN : nPool);
                        blurrierK = td_ref_spatially_blurrier(chRefEH.w, refBandE, ownCkkK, gTerm, qMarginCh, nEffOwnK, td_band_warp_gain(2, mvCK));
                    }
                    if (betaBiPred > 0.0)
                    {
                        float uPerpClean = td_est_ortho_bipred(C[k][k], C[partner][partner], C[k][partner], effChRetGVar, bGain, psdScale, 0.0);
                        float cBiPred = uPerpClean;
                        float cSelfCap = max(0.0, C[k][k]);
                        if (b >= 1)
                        {
                            float curBandE = (b == 1) ? chRefEM.w : chRefEH.w;
                            float refBandE = (b == 1)
                                ? ((k == 0) ? chRefEM.x : ((k == 1) ? chRefEM.y : chRefEM.z))
                                : ((k == 0) ? chRefEH.x : ((k == 1) ? chRefEH.y : chRefEH.z));
                            if (cleanRefE >= cleanCurE)
                            {
                                float deltaE = td_est_energy_deficit(refBandE, curBandE, effChRetGVar, bGain, psdScale);
                                cBiPred = max(uPerpClean, deltaE);
                                cSelfCap = min(cSelfCap, uPerpClean + deltaE);
                            }
                            else if (blurrierK)
                            {
                                cBiPred = 0.0;
                                cSelfCap = 0.0;
                            }
                            else
                            {
                                cSelfCap = min(cSelfCap, uPerpClean);
                            }
                        }
                        cBiPred = min(cBiPred, cSelfCap);
                        cRaw = mix(cRawBase, cBiPred, betaBiPred);
                        upperCap = mix(upperCap, cSelfCap, betaBiPred);
                    }
                    if (asymBlindC && cAsymK > 0.0 && !blurrierK)
                    {
                        cRaw = max(cRaw, cAsymK);
                        upperCap = max(upperCap, cAsymK);
                    }
                    if (blurrierK)
                    {
                        cRaw = 0.0;
                        upperCap = 0.0;
                    }
                    cOwnK = clamp(cRaw, 0.0, upperCap);
                    if (ebValidK && !exactCopy)
                    {
                        float seSq = td_sampling_var_cross_moment(C[k][k], C[partner][partner], C[k][partner], nEff);
                        cA1 = td_eb_shrink_c(cRaw, seSq, ebPriorUK, ebTauSqK, upperCap);
                    }
                    else
                    {
                        cA1 = cOwnK;
                    }
                }
                else
                {
                    if (u_reuse_luma_weights < 0.5 && estMode != 1)
                        cellSingleRefA2 = true;
                    for (int j = 0; j < K; ++j)
                    {
                        if (j == k || (centerMask & (1 << j)) == 0 || td_is_exact_copy(j)) continue;
                        if (td_refs_collinear(C[k][k], C[j][j], C[k][j], bGain)) continue;
                        float cCap = td_est_c_a1(C[k][j], C[k][k], C[j][j], effChRetGVar, bGain, psdScale, 0.0);
                        cA1 = min(cA1, cCap);
                    }
                    if (u_has_clean_split < 0.5 && effChRetGVar > TD_NUM_FLOOR)
                    {
                        float excess = max(0.0, C[k][k] - 2.0 * effChRetGVar * bGain * psdScale);
                        cA1 = min(cA1, excess);
                    }
                    cOwnK = cA1;
                }
                if (!exactCopy && estMode != 1 && blurrierK)
                {
                    cA1 = 0.0;
                    cOwnK = 0.0;
                    betaBiPred = 0.0;
                }
                if (exactCopy)
                    cVec[k] = 0.0;
                else if (asymBlindC)
                {
                    cVec[k] = td_select_blind_c_own_bipred(estMode, cA1, cA2, cOwnK, betaBiPred);
                    if (!blurrierK && cAsymK > cVec[k])
                        cVec[k] = cAsymK;
                }
                else
                    cVec[k] = td_select_blind_c_bipred(estMode, cA1, cA2, betaBiPred);
            }
)GLSL";

		static const char* const kPassChromaMergeSolvePart2bTail = R"GLSL(
            if (useA2ePrior && !coarseOnly && anyEbHasA2e)
                diagOut.w = anyEbPriorU * cellStepScaleSq;
            if (u_use_empirical_u > 0.5 && (coarseOnly || anyEbHasA2e))
            {
                float sumC = 0.0;
                float maxC = 0.0;
                int nC = 0;
                for (int k = 0; k < K; ++k)
                {
                    if (!td_is_exact_copy(k))
                    {
                        float ckPos = max(0.0, cVec[k]);
                        sumC += ckPos;
                        maxC = max(maxC, ckPos);
                        ++nC;
                    }
                }
                diagOut.w = (nC > 0) ? (asymBlindC ? maxC : (sumC / float(nC))) : 0.0;
            }

            if (u_reuse_luma_weights < 0.5)
            {
                float solvedW[3];
                solvedW[0] = 0.0; solvedW[1] = 0.0; solvedW[2] = 0.0;
                int status = 0;
                bool doCompactBlur = asymBlindC && estMode != 1 && b >= 1 && (blurBand0 || blurBand1 || blurBand2);
                int subMap[3];
                subMap[0] = 0; subMap[1] = 1; subMap[2] = 2;
                int solveK = K;
                if (doCompactBlur)
                {
                    solveK = 0;
                    for (int k = 0; k < K; ++k)
                    {
                        bool bK = (k == 0) ? blurBand0 : ((k == 1) ? blurBand1 : blurBand2);
                        if ((centerMask & (1 << k)) != 0 && !bK) subMap[solveK++] = k;
                    }
                    if (solveK > 0)
                    {
                        float tmpC[3][3];
                        float tmpCVec[3];
                        for (int r = 0; r < 3; ++r)
                        {
                            tmpCVec[r] = 0.0;
                            for (int c = 0; c < 3; ++c) tmpC[r][c] = 0.0;
                        }
                        for (int r = 0; r < solveK; ++r)
                        {
                            tmpCVec[r] = cVec[subMap[r]];
                            for (int c = 0; c < solveK; ++c) tmpC[r][c] = C[subMap[r]][subMap[c]];
                        }
                        for (int r = 0; r < 3; ++r)
                        {
                            cVec[r] = tmpCVec[r];
                            for (int c = 0; c < 3; ++c) C[r][c] = tmpC[r][c];
                        }
                    }
                }
                if (solveK > 0)
                {
                    float rawW[3];
                    status = td_solve_convex(solveK, C, cVec, int(round(u_solver_mode)), rawW);
                    if (status == 0)
                    {
                        if (doCompactBlur)
                        {
                            for (int r = 0; r < solveK; ++r)
                                solvedW[subMap[r]] = rawW[r];
                        }
                        else
                        {
                            solvedW[0] = rawW[0];
                            solvedW[1] = rawW[1];
                            solvedW[2] = rawW[2];
                        }
                    }
                }
                if (status == 2) cellNonFinite = true;
                else if (status == 1) cellSingular = true;
                else
                {
                    bool bandVeto = focusChange || (isDefocused && (b >= ((u_bokeh_mode > 1.5) ? 2 : 1) || !bokehAllowL)) ||
                                    (coarseOnly && b >= 1) || (bokehSkipH && b == 2);
                    float focusGate = bandVeto ? 0.0 : 1.0;
                    float bokehFineGain = (b == 2) ? bokehFocusConf : 1.0;
                    float wFinal[3];
                    wFinal[0] = 0.0; wFinal[1] = 0.0; wFinal[2] = 0.0;
                    for (int k = 0; k < K; ++k)
                    {
                        vec4 mg = texelFetch(motion_gate, ivec2(k * TD_CW + cell.x, cell.y), 0);
                        float mGate = (b == 0) ? mg.x : ((b == 1) ? mg.y : mg.w);
                        wFinal[k] = solvedW[k] * mGate * focusGate * bokehFineGain;
                    }
                    wOut = vec4(wFinal[0], wFinal[1], wFinal[2], 0.0);
                }
            }
        }
        bandW[b] = wOut;
        // Carry non-finite (-2.0) and auto rack-focus (-1.0) veto sentinels in cell_diag_cb.w so Pass C3 stays within D3D11 CS 5.0 16-sampler limit!
        if (cellNonFinite)
            diagOut.w = -2.0;
        else if (focusChange)
            diagOut.w = -1.0;
        if (chIdx == 0) imageStore(cell_diag_cb, ivec2(b * TD_CW + cell.x, cell.y), diagOut);
        else            imageStore(cell_diag_cr, ivec2(b * TD_CW + cell.x, cell.y), diagOut);
    }
)GLSL";

		extern const char* const kPassChromaMergeSolvePart3 = R"GLSL(
    if (!cellNonFinite && !realTimeLmOnly && u_reuse_luma_weights < 0.5 && !isFace && estMode != 1 && chRetGVar > TD_NUM_FLOOR)
    {
        float alphaLeak = 0.0;
        if (u_has_clean_split < 0.5) alphaLeak = 1.0;
        else if (chOwnGVar > chRetGVar)
        {
            float sL = sqrt(chRetGVar);
            float sO = sqrt(chOwnGVar);
            float sT = sO + sL;
            alphaLeak = (sT > TD_NUM_FLOOR) ? (sL / sT) : 0.0;
        }
        if (alphaLeak > TD_NUM_FLOOR)
        {
            // Pass 4 exact 0-dB SNR quantization floor + C1 grain presence ramp (mirrors CPU TdV2Chroma.h).
            float totalGrainVar = (u_has_clean_split > 0.5) ? (chOwnGVar + chRetGVar) : chRetGVar;
            float grainPresence = td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, totalGrainVar);
            alphaLeak *= grainPresence;
        }
        if (alphaLeak > TD_NUM_FLOOR)
        {
            float remBudget = (1.0 - sqrt(TD_MIN_VAR_RETENTION)) / sqrt(2.0);
            for (int b = 0; b < 3; ++b)
            {
                if (realTimeLmOnly && b == 2) continue;
                float bSum = bandW[b].x + bandW[b].y + bandW[b].z;
                float lossPerW = alphaLeak * td_band_origin(b);
                if (lossPerW > TD_NUM_FLOOR && bSum > TD_NUM_FLOOR)
                {
                    float maxW = remBudget / lossPerW;
                    if (bSum >= maxW)
                    {
                        float sc = (maxW > 0.0) ? (maxW / bSum) : 0.0;
                        bandW[b].xyz *= sc;
                        bSum = (maxW > 0.0) ? maxW : 0.0;
                        remBudget = 0.0;
                    }
                    else
                    {
                        remBudget = max(0.0, remBudget - lossPerW * bSum);
                    }
                }
            }
        }
    }

    if (u_reuse_luma_weights < 0.5)
    {
        // HIGH-1 (s3.5): When Pass 3C DPB v2 is active, taper strictly carried/anchor chroma weights (refRole >= 2)
        // post-normalizer BEFORE blend & Layer-4 guard (leaving local prevPeak/nextPeak and Layer-4 grain add-back untouched!).
        if (u_enable_dpb_bank_v2 > 0.5 && u_fade_keep < 1.0)
        {
            for (int b = 0; b < 3; ++b)
            {
                if (K > 0 && td_ref_role(0) >= 2) bandW[b].x *= u_fade_keep;
                if (K > 1 && td_ref_role(1) >= 2) bandW[b].y *= u_fade_keep;
                if (K > 2 && td_ref_role(2) >= 2) bandW[b].z *= u_fade_keep;
            }
        }
        for (int b = 0; b < 3; ++b)
        {
            if (cellNonFinite)
                bandW[b] = vec4(0.0);
            bool bandVeto = cellNonFinite || isFace || focusChange || (isDefocused && (b >= ((u_bokeh_mode > 1.5) ? 2 : 1) || !bokehAllowL)) ||
                            (coarseOnly && b >= 1) || ((realTimeLmOnly || bokehSkipH) && b == 2);
            float bSum = bandW[b].x + bandW[b].y + bandW[b].z;
            int activeMask = 0;
            if (!bandVeto && bSum > 0.0)
            {
                for (int k = 0; k < K; ++k)
                {
                    vec4 mg = texelFetch(motion_gate, ivec2(k * TD_CW + cell.x, cell.y), 0);
                    float mGate = (b == 0) ? mg.x : ((b == 1) ? mg.y : mg.w);
                    if (!td_is_exact_copy(k) && mGate > 0.0)
                        activeMask |= (1 << k);
                }
            }
            bandW[b].w = float(activeMask);
            if (chIdx == 0) imageStore(cell_weights_cb, ivec2(b * TD_CW + cell.x, cell.y), bandW[b]);
            else            imageStore(cell_weights_cr, ivec2(b * TD_CW + cell.x, cell.y), bandW[b]);
        }
    }
    if (cellNonFinite && chIdx == 0)
        imageStore(cell_diag_cb, ivec2(cell.x, cell.y), vec4(0.0, 0.0, 0.0, -2.0));
}

if (chIdx == 0)
{
    imageStore(cell_diag_flags, cell, vec4(
        (focusChange || isDefocused) ? 1.0 : 0.0,
        cellNonFinite ? 1.0 : 0.0,
        cellSingular ? 1.0 : 0.0,
        cellSingleRefA2 ? 1.0 : 0.0));
}
)GLSL";

		const std::string& CachedPassChromaMergeSolveBody()
		{
			static const std::string cached =
				std::string(kPassChromaMergeSolvePart1) + kPassChromaMergeSolvePart2a + kPassChromaMergeSolvePart2b + kPassChromaMergeSolvePart2bTail + kPassChromaMergeSolvePart3;
			return cached;
		}

		std::string BuildPassChromaMergeSolveBody()
		{
			return CachedPassChromaMergeSolveBody();
		}

		// ---- PASS C3: Coded-Grid Chroma Blend + 3-Sigma Per-Corner Huber + Parseval Pixel Bound ----
		extern const char* const kPassChromaBlendHeader = R"GLSL(
#ifndef TD_REF_K
#define TD_REF_K 3
#endif
#ifndef TD_CH_REUSE_LUMA
#define TD_CH_REUSE_LUMA 0
#endif
#ifndef TD_CH_LEAN_REUSE
#define TD_CH_LEAN_REUSE 0
#endif
shared vec4 td_c3_cw_cb[48];
#if !TD_CH_REUSE_LUMA
shared vec4 td_c3_cw_cr[48];
#elif TD_CH_LEAN_REUSE
shared vec4 td_c3_grad_floor[16];
#endif
shared vec4 td_c3_cd_cb[48];
#if TD_CH_LEAN_REUSE
shared vec4 td_c3_cd_cr[16];
#else
shared vec4 td_c3_cd_cr[48];
#endif
#if TD_CH_REUSE_LUMA
shared vec4 td_c3_mg[TD_REF_K * 16];
#endif
shared vec4 td_c3_prior[16];
shared float td_c3_face[16];

float td_c3_accum_ref(bool refOk, int k, int wSlot, bool reuseLumaW, int ownActiveMask, float mGateOwn,
                      float curV, float refV, vec4 w00, vec4 w10, vec4 w01, vec4 w11,
                      vec4 d00, vec4 d10, vec4 d01, vec4 d11, vec4 gfCorners,
                      float a00, float a10, float a01, float a11, bool enableHuber,
                      float act00, float act10, float act01, float act11)
{
    if (!refOk || wSlot < 0)
        return 0.0;
    if (reuseLumaW)
    {
        if (mGateOwn <= 0.0) return 0.0;
    }
    else if ((ownActiveMask & (1 << k)) == 0)
    {
        return 0.0;
    }
    float diff = curV - refV;
    if (td_is_bad(diff))
        return 0.0;
    float t00 = td_vec_comp(w00, wSlot);
    float t10 = td_vec_comp(w10, wSlot);
    float t01 = td_vec_comp(w01, wSlot);
    float t11 = td_vec_comp(w11, wSlot);
    if (td_is_bad(t00) || td_is_bad(t10) || td_is_bad(t01) || td_is_bad(t11))
        return 0.0;
    if (enableHuber)
    {
        int dSlot = (TD_CH_LEAN_REUSE != 0) ? wSlot : k;
        float q00v = td_vec_comp(d00, dSlot);
        float q10v = td_vec_comp(d10, dSlot);
        float q01v = td_vec_comp(d01, dSlot);
        float q11v = td_vec_comp(d11, dSlot);
        if (td_is_bad(q00v) || td_is_bad(q10v) || td_is_bad(q01v) || td_is_bad(q11v))
            return 0.0;
        float diffSq = diff * diff;
        if (td_is_bad(diffSq))
            return 0.0;
        float k00 = TD_HUBER_KNEE_SQ * max(max(q00v, gfCorners.x), TD_NUM_FLOOR);
        float k10 = TD_HUBER_KNEE_SQ * max(max(q10v, gfCorners.y), TD_NUM_FLOOR);
        float k01 = TD_HUBER_KNEE_SQ * max(max(q01v, gfCorners.z), TD_NUM_FLOOR);
        float k11 = TD_HUBER_KNEE_SQ * max(max(q11v, gfCorners.w), TD_NUM_FLOOR);
        if (diffSq > min(min(k00, k10), min(k01, k11)))
        {
            float invDiffSq = 1.0 / diffSq;
            if (diffSq > k00) t00 *= k00 * invDiffSq;
            if (diffSq > k10) t10 *= k10 * invDiffSq;
            if (diffSq > k01) t01 *= k01 * invDiffSq;
            if (diffSq > k11) t11 *= k11 * invDiffSq;
        }
    }
    float wEff = a00 * t00 + a10 * t10 + a01 * t01 + a11 * t11;
    if (enableHuber && (TD_ACTIVE_CORNER_HUBER_RENORM != 0))
    {
        float actSum = a00 * act00 + a10 * act10 + a01 * act01 + a11 * act11;
        wEff = (actSum > TD_NUM_FLOOR) ? (wEff / actSum) : 0.0;
    }
    return (wEff > 0.0) ? (-wEff * diff) : 0.0;
}

bool td_c3_corner_band_vetoed(int b, bool leanLumaReuse, int K, vec4 cPrior, float cFaceVal, float cDiagCb0W, float cLeanWarpMask,
                              vec4 mg0, vec4 mg1, vec4 mg2)
{
    bool cFace = (u_has_face_mask > 0.5) && (cFaceVal > 0.5);
    float cRawScale = (u_cell_prior_has_step_scale > 0.5) ? cPrior.z : 1.0;
    int cExpBits = int(round(cPrior.y));
    bool cNonFin = (!leanLumaReuse && (cDiagCb0W < -1.5)) ||
                   (leanLumaReuse && ((int(round(cLeanWarpMask)) & (7 | 16 | 32)) != 0)) ||
                   td_is_bad(cPrior.x) || (cPrior.x < 0.0) ||
                   (u_cell_prior_has_cr_grain > 0.5 && (td_is_bad(cPrior.w) || (cPrior.w < 0.0))) ||
                   (u_cell_prior_has_step_scale > 0.5 && (td_is_bad(cRawScale) || !(cRawScale > 0.0))) ||
                   (K > 0 && mg0.z > 0.5) || (K > 1 && mg1.z > 0.5) || (K > 2 && mg2.z > 0.5);
    bool cFocusVeto = ((cExpBits & 1) != 0) || (!leanLumaReuse && (cDiagCb0W < -0.5));
    bool cDefoc = ((cExpBits & 2) != 0);
    bool cBokehAllowL = (u_bokeh_mode > 0.5);
    return cFace || cNonFin || cFocusVeto ||
           (cDefoc && (b >= ((u_bokeh_mode > 1.5) ? 2 : 1) || !cBokehAllowL)) ||
           ((u_realtime_lm_only > 0.5) && (b == 2));
}

vec4 td_c3_sanitize_luma_w(vec4 w)
{
    return vec4(
        (!td_is_bad(w.x) && w.x > 0.0) ? w.x : 0.0,
        (!td_is_bad(w.y) && w.y > 0.0) ? w.y : 0.0,
        (!td_is_bad(w.z) && w.z > 0.0) ? w.z : 0.0,
        w.w);
}

vec4 td_c3_set_comp(vec4 v, int k, float x)
{
    if (k == 0) v.x = x;
    else if (k == 1) v.y = x;
    else if (k == 2) v.z = x;
    return v;
}

vec4 td_c3_renorm_luma_w(vec4 w, int b, int K, int lumaActiveK, vec4 mg0, vec4 mg1, vec4 mg2)
{
    w = td_c3_sanitize_luma_w(w);
    if (K >= lumaActiveK)
        return w;
    float wLuma = ((lumaActiveK > 0) ? w.x : 0.0) +
                  ((lumaActiveK > 1) ? w.y : 0.0) +
                  ((lumaActiveK > 2) ? w.z : 0.0);
    float wCur = max(0.0, 1.0 - wLuma);
    int s0 = td_luma_slot(0);
    int s1 = td_luma_slot(1);
    int s2 = td_luma_slot(2);
    float g0 = (b == 0) ? mg0.x : ((b == 1) ? mg0.y : mg0.w);
    float g1 = (b == 0) ? mg1.x : ((b == 1) ? mg1.y : mg1.w);
    float g2 = (b == 0) ? mg2.x : ((b == 1) ? mg2.y : mg2.w);
    float wc0 = (K > 0 && s0 >= 0 && s0 < lumaActiveK && g0 > 0.0) ? td_vec_comp(w, s0) : 0.0;
    float wc1 = (K > 1 && s1 >= 0 && s1 < lumaActiveK && g1 > 0.0) ? td_vec_comp(w, s1) : 0.0;
    float wc2 = (K > 2 && s2 >= 0 && s2 < lumaActiveK && g2 > 0.0) ? td_vec_comp(w, s2) : 0.0;
    float wChroma = wc0 + wc1 + wc2;
    vec4 outW = vec4(0.0, 0.0, 0.0, w.w);
    if (wChroma > TD_NUM_FLOOR)
    {
        float scale = 1.0 / max(TD_NUM_FLOOR, wCur + wChroma);
        if (wChroma * scale > 1.0)
            scale = 1.0 / wChroma;
        if (K > 0 && s0 >= 0 && s0 < lumaActiveK && g0 > 0.0) outW = td_c3_set_comp(outW, s0, wc0 * scale);
        if (K > 1 && s1 >= 0 && s1 < lumaActiveK && g1 > 0.0) outW = td_c3_set_comp(outW, s1, wc1 * scale);
        if (K > 2 && s2 >= 0 && s2 < lumaActiveK && g2 > 0.0) outW = td_c3_set_comp(outW, s2, wc2 * scale);
    }
    return outW;
}

vec4 td_c3_fetch_masked_luma_w(int b, int ncx, int ncy, bool leanLumaReuse, int K, int lumaActiveK)
{
    vec4 cPrior = texelFetch(cell_prior, ivec2(ncx, ncy), 0);
    float cFace = (u_has_face_mask > 0.5) ? texelFetch(face_mask, ivec2(ncx, ncy), 0).x : 0.0;
    float cDiag0W = leanLumaReuse ? 0.0 : texelFetch(cell_diag_cb, ivec2(ncx, ncy), 0).w;
    float cLeanWMask = leanLumaReuse ? texelFetch(cell_diag_cr, ivec2(ncx, ncy), 0).y : 0.0;
    vec4 mg0 = (K > 0) ? texelFetch(motion_gate, ivec2(0 * TD_CW + ncx, ncy), 0) : vec4(0.0);
    vec4 mg1 = (K > 1) ? texelFetch(motion_gate, ivec2(1 * TD_CW + ncx, ncy), 0) : vec4(0.0);
    vec4 mg2 = (K > 2) ? texelFetch(motion_gate, ivec2(2 * TD_CW + ncx, ncy), 0) : vec4(0.0);
    if (td_c3_corner_band_vetoed(b, leanLumaReuse, K, cPrior, cFace, cDiag0W, cLeanWMask, mg0, mg1, mg2))
        return vec4(0.0);
    return td_c3_renorm_luma_w(texelFetch(cell_weights_cb, ivec2(b * TD_CW + ncx, ncy), 0),
                               b, K, lumaActiveK, mg0, mg1, mg2);
}
)GLSL";

		extern const char* const kPassChromaBlendBoundPart1 = R"GLSL(
ivec2 wg = ivec2(gl_WorkGroupID.xy);
ivec2 loc = ivec2(gl_LocalInvocationID.xy);
int tid = loc.y * 16 + loc.x;
int baseX = wg.x * 16;
int baseY = wg.y * 16;
ivec2 p = ivec2(baseX + loc.x, baseY + loc.y);

int K = int(round(u_k));
int lumaActiveK = max(K, int(round(u_luma_active_k)));
bool reuseLumaW = (u_reuse_luma_weights > 0.5);
bool leanLumaReuse = (u_lean_luma_reuse > 0.5);

#if defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
{
    int cax0E = int(round(u_cax0));
    int cay0E = int(round(u_cay0));
    int cax1E = int(round(u_cax1));
    int cay1E = int(round(u_cay1));
    if (cax1E <= cax0E || cay1E <= cay0E || (baseX + 15 < cax0E) || (baseX >= cax1E) || (baseY + 15 < cay0E) || (baseY >= cay1E))
    {
        if (p.x < TD_CH_W && p.y < TD_CH_H)
            imageStore(coded_delta_raw, p, vec4(0.0));
        return;
    }
}
#endif

// Workgroup-uniform 4x4 luma cell grid LDS cache (replaces ~64 global cell fetches/px with 1 fetch/px!).
ivec2 c00 = td_coded_to_luma_cell(ivec2(min(TD_CH_W - 1, baseX), min(TD_CH_H - 1, baseY)));
ivec2 c11 = td_coded_to_luma_cell(ivec2(min(TD_CH_W - 1, baseX + 15), min(TD_CH_H - 1, baseY + 15)));
int minCx = max(0, c00.x - 1);
int maxCx = min(TD_CW - 1, c11.x + 1);
int minCy = max(0, c00.y - 1);
int maxCy = min(TD_CH - 1, c11.y + 1);
int spanX = maxCx - minCx + 1;
int spanY = maxCy - minCy + 1;
bool cellCacheOk = (spanX <= 4) && (spanY <= 4);
int cellCount = spanX * spanY;
if (cellCacheOk)
{
    if (tid < cellCount * 3)
    {
        int bIdx = tid / cellCount;
        int ci = tid - bIdx * cellCount;
        int dy = ci / spanX;
        int dx = ci - dy * spanX;
        int ncx = minCx + dx;
        int ncy = minCy + dy;
        int slot = bIdx * 16 + ci;
        td_c3_cw_cb[slot] = texelFetch(cell_weights_cb, ivec2(bIdx * TD_CW + ncx, ncy), 0);
#if !TD_CH_REUSE_LUMA
        td_c3_cw_cr[slot] = texelFetch(cell_weights_cr, ivec2(bIdx * TD_CW + ncx, ncy), 0);
#endif
        td_c3_cd_cb[slot] = texelFetch(cell_diag_cb, ivec2(bIdx * TD_CW + ncx, ncy), 0);
#if !TD_CH_LEAN_REUSE
        td_c3_cd_cr[slot] = texelFetch(cell_diag_cr, ivec2(bIdx * TD_CW + ncx, ncy), 0);
#endif
#if TD_CH_REUSE_LUMA
        if (bIdx < TD_REF_K && bIdx < K)
        {
            td_c3_mg[slot] = texelFetch(motion_gate, ivec2(bIdx * TD_CW + ncx, ncy), 0);
        }
#endif
    }
    if (tid < cellCount)
    {
        int dy = tid / spanX;
        int dx = tid - dy * spanX;
        int ncx = minCx + dx;
        int ncy = minCy + dy;
        td_c3_prior[tid] = texelFetch(cell_prior, ivec2(ncx, ncy), 0);
        td_c3_face[tid] = (u_has_face_mask > 0.5) ? texelFetch(face_mask, ivec2(ncx, ncy), 0).x : 0.0;
#if TD_CH_LEAN_REUSE
        td_c3_cd_cr[tid] = texelFetch(cell_diag_cr, ivec2(ncx, ncy), 0);
#endif
#if TD_CH_REUSE_LUMA && TD_CH_LEAN_REUSE
        vec2 rawGf = texelFetch(cell_weights_cr, ivec2(ncx, ncy), 0).xy;
        td_c3_grad_floor[tid] = vec4(
            (!td_is_bad(rawGf.x) && rawGf.x > 0.0) ? rawGf.x : 0.0,
            (!td_is_bad(rawGf.y) && rawGf.y > 0.0) ? rawGf.y : 0.0,
            0.0, 0.0);
#endif
    }
}
memoryBarrierShared();
barrier();
// Mask, sanitize & renormalize reused luma weights per-cell per-band (mirrors CPU TdV2Chroma.cpp) so bilinear
// corners adjacent to bokeh/rack-focus/face/non-finite cells NEVER bleed unmasked weights across boundaries!
#if TD_CH_REUSE_LUMA
{
    if (cellCacheOk && tid < cellCount * 3)
    {
        int bIdx = tid / cellCount;
        int ci = tid - bIdx * cellCount;
        int slot = bIdx * 16 + ci;
        vec4 mg0 = (K > 0) ? td_c3_mg[ci] : vec4(0.0);
#if TD_REF_K > 1
        vec4 mg1 = (K > 1) ? td_c3_mg[16 + ci] : vec4(0.0);
#else
        vec4 mg1 = vec4(0.0);
#endif
#if TD_REF_K > 2
        vec4 mg2 = (K > 2) ? td_c3_mg[32 + ci] : vec4(0.0);
#else
        vec4 mg2 = vec4(0.0);
#endif
        float cLeanWMask = leanLumaReuse ? td_c3_cd_cr[ci].y : 0.0;
        if (td_c3_corner_band_vetoed(bIdx, leanLumaReuse, K, td_c3_prior[ci], td_c3_face[ci], td_c3_cd_cb[ci].w, cLeanWMask, mg0, mg1, mg2))
            td_c3_cw_cb[slot] = vec4(0.0);
        else
            td_c3_cw_cb[slot] = td_c3_renorm_luma_w(td_c3_cw_cb[slot], bIdx, K, lumaActiveK, mg0, mg1, mg2);
    }
    memoryBarrierShared();
    barrier();
}
#endif

if (p.x >= TD_CH_W || p.y >= TD_CH_H)
    return;

int cax0 = int(round(u_cax0));
int cay0 = int(round(u_cay0));
int cax1 = int(round(u_cax1));
int cay1 = int(round(u_cay1));
if (p.x < cax0 || p.x >= cax1 || p.y < cay0 || p.y >= cay1)
{
    imageStore(coded_delta_raw, p, vec4(0.0));
    return;
}

bool enableHuber = (u_enable_per_corner_huber > 0.5);
float lx = td_coded_to_luma_x(float(p.x));
float ly = td_coded_to_luma_y(float(p.y));
int cx = clamp(int(floor(lx)) / TD_CELL_PX, 0, TD_CW - 1);
int cy = clamp(int(floor(ly)) / TD_CELL_PX, 0, TD_CH - 1);

float gx = (lx + 0.5) / float(TD_CELL_PX) - 0.5;
float gy = (ly + 0.5) / float(TD_CELL_PX) - 0.5;
int x0 = clamp(int(floor(gx)), 0, TD_CW - 1);
int y0 = clamp(int(floor(gy)), 0, TD_CH - 1);
int x1 = min(TD_CW - 1, x0 + 1);
int y1 = min(TD_CH - 1, y0 + 1);
float tx = clamp(gx - float(x0), 0.0, 1.0);
float ty = clamp(gy - float(y0), 0.0, 1.0);

bool useCache = cellCacheOk &&
                cx >= minCx && cx <= maxCx && cy >= minCy && cy <= maxCy &&
                x0 >= minCx && x1 <= maxCx && y0 >= minCy && y1 <= maxCy;
int ciOwn = useCache ? ((cy - minCy) * spanX + (cx - minCx)) : 0;
int ci00  = useCache ? ((y0 - minCy) * spanX + (x0 - minCx)) : 0;
int ci10  = useCache ? ((y0 - minCy) * spanX + (x1 - minCx)) : 0;
int ci01  = useCache ? ((y1 - minCy) * spanX + (x0 - minCx)) : 0;
int ci11  = useCache ? ((y1 - minCy) * spanX + (x1 - minCx)) : 0;

float faceVal = useCache ? td_c3_face[ciOwn] : ((u_has_face_mask > 0.5) ? texelFetch(face_mask, ivec2(cx, cy), 0).x : 0.0);
if (u_has_face_mask > 0.5 && faceVal > 0.5)
{
    imageStore(coded_delta_raw, p, vec4(0.0));
    return;
}

vec4 priorT = useCache ? td_c3_prior[ciOwn] : texelFetch(cell_prior, ivec2(cx, cy), 0);
float rawScale = (u_cell_prior_has_step_scale > 0.5) ? priorT.z : 1.0;
float cellStepScale = (td_is_bad(rawScale) || !(rawScale > 0.0)) ? 0.0 : clamp(rawScale, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX);
float cellStepScaleSq = cellStepScale * cellStepScale;
int expFocusBits = int(round(priorT.y));
float diagCb0W = useCache ? td_c3_cd_cb[ciOwn].w : texelFetch(cell_diag_cb, ivec2(cx, cy), 0).w;
float leanWMaskOwn = leanLumaReuse ? (useCache ? td_c3_cd_cr[ciOwn].y : texelFetch(cell_diag_cr, ivec2(cx, cy), 0).y) : 0.0;
bool cellNonFin = (!leanLumaReuse && (diagCb0W < -1.5)) ||
                  (leanLumaReuse && ((int(round(leanWMaskOwn)) & (7 | 16 | 32)) != 0)) ||
                  td_is_bad(priorT.x) || (priorT.x < 0.0) ||
                  (u_cell_prior_has_cr_grain > 0.5 && (td_is_bad(priorT.w) || (priorT.w < 0.0))) ||
                  (u_cell_prior_has_step_scale > 0.5 && (td_is_bad(rawScale) || !(rawScale > 0.0)));
bool cellFocusVeto = ((expFocusBits & 1) != 0) || (!leanLumaReuse && (diagCb0W < -0.5));
bool cellDefoc = ((expFocusBits & 2) != 0);
bool bokehAllowL = (u_bokeh_mode > 0.5);

// Fetch cur and valid ref bands ONCE per pixel into pure VGPRs (eliminates 2x cur_mh/ref_mh fetches & local arrays!).
uint packedFl = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
int fl0 = (K > 0) ? td_unpack_ref_flags(packedFl, 0) : 0;
int fl1 = (K > 1) ? td_unpack_ref_flags(packedFl, 1) : 0;
int fl2 = (K > 2) ? td_unpack_ref_flags(packedFl, 2) : 0;
bool pxNonFin = ((packedFl & 512u) != 0u) || ((fl0 & 4) != 0) || ((fl1 & 4) != 0) || ((fl2 & 4) != 0);
#if TD_CH_REUSE_LUMA
vec4 mgOwn0 = useCache ? td_c3_mg[0 * 16 + ciOwn] : texelFetch(motion_gate, ivec2(0 * TD_CW + cx, cy), 0);
#if TD_REF_K > 1
vec4 mgOwn1 = (K > 1) ? (useCache ? td_c3_mg[1 * 16 + ciOwn] : texelFetch(motion_gate, ivec2(1 * TD_CW + cx, cy), 0)) : vec4(1.0, 1.0, 0.0, 1.0);
#else
vec4 mgOwn1 = vec4(1.0, 1.0, 0.0, 1.0);
#endif
#if TD_REF_K > 2
vec4 mgOwn2 = (K > 2) ? (useCache ? td_c3_mg[2 * 16 + ciOwn] : texelFetch(motion_gate, ivec2(2 * TD_CW + cx, cy), 0)) : vec4(1.0, 1.0, 0.0, 1.0);
#else
vec4 mgOwn2 = vec4(1.0, 1.0, 0.0, 1.0);
#endif
if ((K > 0 && mgOwn0.z > 0.5) || (K > 1 && mgOwn1.z > 0.5) || (K > 2 && mgOwn2.z > 0.5))
    cellNonFin = true;
#else
vec4 mgOwn0 = vec4(1.0, 1.0, 0.0, 1.0);
vec4 mgOwn1 = vec4(1.0, 1.0, 0.0, 1.0);
vec4 mgOwn2 = vec4(1.0, 1.0, 0.0, 1.0);
#endif
if (cellNonFin || pxNonFin)
{
    imageStore(coded_delta_raw, p, vec4(0.0));
    return;
}
bool refOk0 = (K > 0) && ((fl0 & 1) != 0);
bool refOk1 = (K > 1) && ((fl1 & 1) != 0);
bool refOk2 = (K > 2) && ((fl2 & 1) != 0);

ivec4 cHalfActive = ivec4(int(round(u_chax0)), int(round(u_chay0)), int(round(u_chax1)), int(round(u_chay1)));
vec2 curL  = td_ch_fetch_l(cur_l, p, cHalfActive);
vec4 curMH = td_ch_unpack_mh(texelFetch(cur_mh, p, 0));
vec2 refL0 = refOk0 ? td_ch_fetch_l(ref_l_0, p, cHalfActive) : vec2(0.0);
vec4 refMH0 = refOk0 ? td_ch_unpack_mh(texelFetch(ref_mh_0, p, 0)) : vec4(0.0);
#if TD_REF_K > 1
vec2 refL1 = refOk1 ? td_ch_fetch_l(ref_l_1, p, cHalfActive) : vec2(0.0);
vec4 refMH1 = refOk1 ? td_ch_unpack_mh(texelFetch(ref_mh_1, p, 0)) : vec4(0.0);
#else
vec2 refL1 = vec2(0.0);
vec4 refMH1 = vec4(0.0);
#endif
#if TD_REF_K > 2
vec2 refL2 = refOk2 ? td_ch_fetch_l(ref_l_2, p, cHalfActive) : vec2(0.0);
vec4 refMH2 = refOk2 ? td_ch_unpack_mh(texelFetch(ref_mh_2, p, 0)) : vec4(0.0);
#else
vec2 refL2 = vec2(0.0);
vec4 refMH2 = vec4(0.0);
#endif
#if defined(TD_CH_HALF_L) && TD_CH_HALF_L
curMH.xy = curMH.xy - curL;
if (refOk0) refMH0.xy = refMH0.xy - refL0;
#if TD_REF_K > 1
if (refOk1) refMH1.xy = refMH1.xy - refL1;
#endif
#if TD_REF_K > 2
if (refOk2) refMH2.xy = refMH2.xy - refL2;
#endif
#endif

float a00 = (1.0 - tx) * (1.0 - ty);
float a10 = tx * (1.0 - ty);
float a01 = (1.0 - tx) * ty;
float a11 = tx * ty;

int wSlot0 = reuseLumaW ? td_luma_slot(0) : 0;
int wSlot1 = reuseLumaW ? td_luma_slot(1) : 1;
int wSlot2 = reuseLumaW ? td_luma_slot(2) : 2;
)GLSL";

		extern const char* const kPassChromaBlendBoundPart2 = R"GLSL(
bool realTimeLmOnly = (u_realtime_lm_only > 0.5);
#if TD_CH_REUSE_LUMA && TD_CH_LEAN_REUSE
vec2 gf00, gf10, gf01, gf11;
if (useCache)
{
    gf00 = td_c3_grad_floor[ci00].xy;
    gf10 = td_c3_grad_floor[ci10].xy;
    gf01 = td_c3_grad_floor[ci01].xy;
    gf11 = td_c3_grad_floor[ci11].xy;
}
else
{
    vec2 r00 = texelFetch(cell_weights_cr, ivec2(x0, y0), 0).xy;
    vec2 r10 = texelFetch(cell_weights_cr, ivec2(x1, y0), 0).xy;
    vec2 r01 = texelFetch(cell_weights_cr, ivec2(x0, y1), 0).xy;
    vec2 r11 = texelFetch(cell_weights_cr, ivec2(x1, y1), 0).xy;
    gf00 = vec2((!td_is_bad(r00.x) && r00.x > 0.0) ? r00.x : 0.0, (!td_is_bad(r00.y) && r00.y > 0.0) ? r00.y : 0.0);
    gf10 = vec2((!td_is_bad(r10.x) && r10.x > 0.0) ? r10.x : 0.0, (!td_is_bad(r10.y) && r10.y > 0.0) ? r10.y : 0.0);
    gf01 = vec2((!td_is_bad(r01.x) && r01.x > 0.0) ? r01.x : 0.0, (!td_is_bad(r01.y) && r01.y > 0.0) ? r01.y : 0.0);
    gf11 = vec2((!td_is_bad(r11.x) && r11.x > 0.0) ? r11.x : 0.0, (!td_is_bad(r11.y) && r11.y > 0.0) ? r11.y : 0.0);
}
vec4 gfCornersCb = vec4(gf00.x, gf10.x, gf01.x, gf11.x);
vec4 gfCornersCr = vec4(gf00.y, gf10.y, gf01.y, gf11.y);
#endif
vec2 totalDelta = vec2(0.0);
vec2 sumBandVar = vec2(0.0);
for (int b = 0; b < 3; ++b)
{
    if (realTimeLmOnly && b == 2)
        continue;
    bool bandFocusVeto = cellFocusVeto || (cellDefoc && (b >= ((u_bokeh_mode > 1.5) ? 2 : 1) || !bokehAllowL));
    vec2 curB = (b == 0) ? curL : ((b == 1) ? curMH.xy : curMH.zw);
    vec2 r0B  = (b == 0) ? refL0 : ((b == 1) ? refMH0.xy : refMH0.zw);
    vec2 r1B  = (b == 0) ? refL1 : ((b == 1) ? refMH1.xy : refMH1.zw);
    vec2 r2B  = (b == 0) ? refL2 : ((b == 1) ? refMH2.xy : refMH2.zw);
    float mg0 = (b == 0) ? mgOwn0.x : ((b == 1) ? mgOwn0.y : mgOwn0.w);
    float mg1 = (b == 0) ? mgOwn1.x : ((b == 1) ? mgOwn1.y : mgOwn1.w);
    float mg2 = (b == 0) ? mgOwn2.x : ((b == 1) ? mgOwn2.y : mgOwn2.w);
    float fallbackBandVar = (u_a2_valid > 0.5) ? (u_a2_total_var * cellStepScaleSq * td_band_gain(b)) : 0.0;
    int bOff = b * 16;

#if TD_CH_REUSE_LUMA && TD_CH_LEAN_REUSE
    // Lean luma-weight reuse: Cb & Cr share IDENTICAL cell weights, diags, bounds, and active masks -> load ONCE!
    vec4 ownW, w00, w10, w01, w11, d00, d10, d01, d11;
    if (useCache)
    {
        ownW = td_c3_cw_cb[bOff + ciOwn];
        w00  = td_c3_cw_cb[bOff + ci00];
        w10  = td_c3_cw_cb[bOff + ci10];
        w01  = td_c3_cw_cb[bOff + ci01];
        w11  = td_c3_cw_cb[bOff + ci11];
        d00  = td_c3_cd_cb[bOff + ci00];
        d10  = td_c3_cd_cb[bOff + ci10];
        d01  = td_c3_cd_cb[bOff + ci01];
        d11  = td_c3_cd_cb[bOff + ci11];
    }
    else
    {
        ownW = td_c3_fetch_masked_luma_w(b, cx, cy, true, K, lumaActiveK);
        w00  = td_c3_fetch_masked_luma_w(b, x0, y0, true, K, lumaActiveK);
        w10  = td_c3_fetch_masked_luma_w(b, x1, y0, true, K, lumaActiveK);
        w01  = td_c3_fetch_masked_luma_w(b, x0, y1, true, K, lumaActiveK);
        w11  = td_c3_fetch_masked_luma_w(b, x1, y1, true, K, lumaActiveK);
        d00  = texelFetch(cell_diag_cb, ivec2(b * TD_CW + x0, y0), 0);
        d10  = texelFetch(cell_diag_cb, ivec2(b * TD_CW + x1, y0), 0);
        d01  = texelFetch(cell_diag_cb, ivec2(b * TD_CW + x0, y1), 0);
        d11  = texelFetch(cell_diag_cb, ivec2(b * TD_CW + x1, y1), 0);
    }
    float bandVar = fallbackBandVar;
    sumBandVar += vec2(bandVar);
    float bound = u_pixel_bound_kappa * sqrt(max(0.0, bandVar));
    bool allowBlend = !bandFocusVeto;
    if (allowBlend)
    {
        float ownBandSum = 0.0;
        if (K > 0 && wSlot0 >= 0) { float w = td_vec_comp(ownW, wSlot0); if (!td_is_bad(w) && w > 0.0) ownBandSum += w; }
#if TD_REF_K > 1
        if (K > 1 && wSlot1 >= 0) { float w = td_vec_comp(ownW, wSlot1); if (!td_is_bad(w) && w > 0.0) ownBandSum += w; }
#endif
#if TD_REF_K > 2
        if (K > 2 && wSlot2 >= 0) { float w = td_vec_comp(ownW, wSlot2); if (!td_is_bad(w) && w > 0.0) ownBandSum += w; }
#endif
        allowBlend = (ownBandSum > 0.0);
    }
    if (allowBlend)
    {
        float sum00 = 0.0, sum10 = 0.0, sum01 = 0.0, sum11 = 0.0;
        if (K > 0 && wSlot0 >= 0) { sum00 += max(0.0, td_vec_comp(w00, wSlot0)); sum10 += max(0.0, td_vec_comp(w10, wSlot0)); sum01 += max(0.0, td_vec_comp(w01, wSlot0)); sum11 += max(0.0, td_vec_comp(w11, wSlot0)); }
#if TD_REF_K > 1
        if (K > 1 && wSlot1 >= 0) { sum00 += max(0.0, td_vec_comp(w00, wSlot1)); sum10 += max(0.0, td_vec_comp(w10, wSlot1)); sum01 += max(0.0, td_vec_comp(w01, wSlot1)); sum11 += max(0.0, td_vec_comp(w11, wSlot1)); }
#endif
#if TD_REF_K > 2
        if (K > 2 && wSlot2 >= 0) { sum00 += max(0.0, td_vec_comp(w00, wSlot2)); sum10 += max(0.0, td_vec_comp(w10, wSlot2)); sum01 += max(0.0, td_vec_comp(w01, wSlot2)); sum11 += max(0.0, td_vec_comp(w11, wSlot2)); }
#endif
        float act00 = (sum00 > 0.0) ? 1.0 : 0.0;
        float act10 = (sum10 > 0.0) ? 1.0 : 0.0;
        float act01 = (sum01 > 0.0) ? 1.0 : 0.0;
        float act11 = (sum11 > 0.0) ? 1.0 : 0.0;
        vec2 bandDelta = vec2(0.0);
        bandDelta.x += td_c3_accum_ref(refOk0, 0, wSlot0, true, 0, mg0, curB.x, r0B.x, w00, w10, w01, w11, d00, d10, d01, d11, gfCornersCb, a00, a10, a01, a11, enableHuber, act00, act10, act01, act11);
        bandDelta.y += td_c3_accum_ref(refOk0, 0, wSlot0, true, 0, mg0, curB.y, r0B.y, w00, w10, w01, w11, d00, d10, d01, d11, gfCornersCr, a00, a10, a01, a11, enableHuber, act00, act10, act01, act11);
#if TD_REF_K > 1
        bandDelta.x += td_c3_accum_ref(refOk1, 1, wSlot1, true, 0, mg1, curB.x, r1B.x, w00, w10, w01, w11, d00, d10, d01, d11, gfCornersCb, a00, a10, a01, a11, enableHuber, act00, act10, act01, act11);
        bandDelta.y += td_c3_accum_ref(refOk1, 1, wSlot1, true, 0, mg1, curB.y, r1B.y, w00, w10, w01, w11, d00, d10, d01, d11, gfCornersCr, a00, a10, a01, a11, enableHuber, act00, act10, act01, act11);
#endif
#if TD_REF_K > 2
        bandDelta.x += td_c3_accum_ref(refOk2, 2, wSlot2, true, 0, mg2, curB.x, r2B.x, w00, w10, w01, w11, d00, d10, d01, d11, gfCornersCb, a00, a10, a01, a11, enableHuber, act00, act10, act01, act11);
        bandDelta.y += td_c3_accum_ref(refOk2, 2, wSlot2, true, 0, mg2, curB.y, r2B.y, w00, w10, w01, w11, d00, d10, d01, d11, gfCornersCr, a00, a10, a01, a11, enableHuber, act00, act10, act01, act11);
#endif
        if (abs(bandDelta.x) > 0.0) bandDelta.x = clamp(bandDelta.x, -bound, bound);
        if (abs(bandDelta.y) > 0.0) bandDelta.y = clamp(bandDelta.y, -bound, bound);
        totalDelta += bandDelta;
    }
#else
    for (int chIdx = 0; chIdx < 2; ++chIdx)
    {
        bool useCbWeights = (chIdx == 0) || reuseLumaW;
        bool useCbDiag = (chIdx == 0) || leanLumaReuse;
        vec4 ownW, ownD, w00, w10, w01, w11, d00, d10, d01, d11;
        if (useCache)
        {
#if TD_CH_REUSE_LUMA
            ownW = td_c3_cw_cb[bOff + ciOwn];
            w00  = td_c3_cw_cb[bOff + ci00];
            w10  = td_c3_cw_cb[bOff + ci10];
            w01  = td_c3_cw_cb[bOff + ci01];
            w11  = td_c3_cw_cb[bOff + ci11];
#else
            ownW = useCbWeights ? td_c3_cw_cb[bOff + ciOwn] : td_c3_cw_cr[bOff + ciOwn];
            w00  = useCbWeights ? td_c3_cw_cb[bOff + ci00]  : td_c3_cw_cr[bOff + ci00];
            w10  = useCbWeights ? td_c3_cw_cb[bOff + ci10]  : td_c3_cw_cr[bOff + ci10];
            w01  = useCbWeights ? td_c3_cw_cb[bOff + ci01]  : td_c3_cw_cr[bOff + ci01];
            w11  = useCbWeights ? td_c3_cw_cb[bOff + ci11]  : td_c3_cw_cr[bOff + ci11];
#endif
            ownD = useCbDiag ? td_c3_cd_cb[bOff + ciOwn] : td_c3_cd_cr[bOff + ciOwn];
            d00  = useCbDiag ? td_c3_cd_cb[bOff + ci00]  : td_c3_cd_cr[bOff + ci00];
            d10  = useCbDiag ? td_c3_cd_cb[bOff + ci10]  : td_c3_cd_cr[bOff + ci10];
            d01  = useCbDiag ? td_c3_cd_cb[bOff + ci01]  : td_c3_cd_cr[bOff + ci01];
            d11  = useCbDiag ? td_c3_cd_cb[bOff + ci11]  : td_c3_cd_cr[bOff + ci11];
        }
        else
        {
            ownW = reuseLumaW ? td_c3_fetch_masked_luma_w(b, cx, cy, leanLumaReuse, K, lumaActiveK)
                              : (useCbWeights ? texelFetch(cell_weights_cb, ivec2(b * TD_CW + cx, cy), 0) : texelFetch(cell_weights_cr, ivec2(b * TD_CW + cx, cy), 0));
            ownD = useCbDiag ? texelFetch(cell_diag_cb, ivec2(b * TD_CW + cx, cy), 0) : texelFetch(cell_diag_cr, ivec2(b * TD_CW + cx, cy), 0);
            w00  = reuseLumaW ? td_c3_fetch_masked_luma_w(b, x0, y0, leanLumaReuse, K, lumaActiveK)
                              : (useCbWeights ? texelFetch(cell_weights_cb, ivec2(b * TD_CW + x0, y0), 0) : texelFetch(cell_weights_cr, ivec2(b * TD_CW + x0, y0), 0));
            w10  = reuseLumaW ? td_c3_fetch_masked_luma_w(b, x1, y0, leanLumaReuse, K, lumaActiveK)
                              : (useCbWeights ? texelFetch(cell_weights_cb, ivec2(b * TD_CW + x1, y0), 0) : texelFetch(cell_weights_cr, ivec2(b * TD_CW + x1, y0), 0));
            w01  = reuseLumaW ? td_c3_fetch_masked_luma_w(b, x0, y1, leanLumaReuse, K, lumaActiveK)
                              : (useCbWeights ? texelFetch(cell_weights_cb, ivec2(b * TD_CW + x0, y1), 0) : texelFetch(cell_weights_cr, ivec2(b * TD_CW + x0, y1), 0));
            w11  = reuseLumaW ? td_c3_fetch_masked_luma_w(b, x1, y1, leanLumaReuse, K, lumaActiveK)
                              : (useCbWeights ? texelFetch(cell_weights_cb, ivec2(b * TD_CW + x1, y1), 0) : texelFetch(cell_weights_cr, ivec2(b * TD_CW + x1, y1), 0));
            d00 = useCbDiag ? texelFetch(cell_diag_cb, ivec2(b * TD_CW + x0, y0), 0) : texelFetch(cell_diag_cr, ivec2(b * TD_CW + x0, y0), 0);
            d10 = useCbDiag ? texelFetch(cell_diag_cb, ivec2(b * TD_CW + x1, y0), 0) : texelFetch(cell_diag_cr, ivec2(b * TD_CW + x1, y0), 0);
            d01 = useCbDiag ? texelFetch(cell_diag_cb, ivec2(b * TD_CW + x0, y1), 0) : texelFetch(cell_diag_cr, ivec2(b * TD_CW + x0, y1), 0);
            d11 = useCbDiag ? texelFetch(cell_diag_cb, ivec2(b * TD_CW + x1, y1), 0) : texelFetch(cell_diag_cr, ivec2(b * TD_CW + x1, y1), 0);
        }

        float ownU = leanLumaReuse ? 0.0 : max(0.0, ownD.w);
        float bandVar = (u_enable_asym_blind_c > 0.5)
            ? (leanLumaReuse ? fallbackBandVar : ownU)
            : ((ownU > 0.0) ? ownU : fallbackBandVar);
        if (chIdx == 0) sumBandVar.x += bandVar;
        else            sumBandVar.y += bandVar;
        float bound = u_pixel_bound_kappa * sqrt(max(0.0, bandVar));

        float curV = (chIdx == 0) ? curB.x : curB.y;
        int ownActiveMask = int(round(ownW.w));
        bool allowBlend = !bandFocusVeto;
        if (allowBlend && reuseLumaW)
        {
            float ownBandSum = 0.0;
            if (K > 0 && wSlot0 >= 0) { float w = td_vec_comp(ownW, wSlot0); if (!td_is_bad(w) && w > 0.0) ownBandSum += w; }
#if TD_REF_K > 1
            if (K > 1 && wSlot1 >= 0) { float w = td_vec_comp(ownW, wSlot1); if (!td_is_bad(w) && w > 0.0) ownBandSum += w; }
#endif
#if TD_REF_K > 2
            if (K > 2 && wSlot2 >= 0) { float w = td_vec_comp(ownW, wSlot2); if (!td_is_bad(w) && w > 0.0) ownBandSum += w; }
#endif
            allowBlend = (ownBandSum > 0.0);
        }
        float bandDelta = 0.0;
        if (allowBlend)
        {
            float sum00 = 0.0, sum10 = 0.0, sum01 = 0.0, sum11 = 0.0;
            if (K > 0 && wSlot0 >= 0) { sum00 += max(0.0, td_vec_comp(w00, wSlot0)); sum10 += max(0.0, td_vec_comp(w10, wSlot0)); sum01 += max(0.0, td_vec_comp(w01, wSlot0)); sum11 += max(0.0, td_vec_comp(w11, wSlot0)); }
#if TD_REF_K > 1
            if (K > 1 && wSlot1 >= 0) { sum00 += max(0.0, td_vec_comp(w00, wSlot1)); sum10 += max(0.0, td_vec_comp(w10, wSlot1)); sum01 += max(0.0, td_vec_comp(w01, wSlot1)); sum11 += max(0.0, td_vec_comp(w11, wSlot1)); }
#endif
#if TD_REF_K > 2
            if (K > 2 && wSlot2 >= 0) { sum00 += max(0.0, td_vec_comp(w00, wSlot2)); sum10 += max(0.0, td_vec_comp(w10, wSlot2)); sum01 += max(0.0, td_vec_comp(w01, wSlot2)); sum11 += max(0.0, td_vec_comp(w11, wSlot2)); }
#endif
            float act00 = (sum00 > 0.0) ? 1.0 : 0.0;
            float act10 = (sum10 > 0.0) ? 1.0 : 0.0;
            float act01 = (sum01 > 0.0) ? 1.0 : 0.0;
            float act11 = (sum11 > 0.0) ? 1.0 : 0.0;
            bandDelta += td_c3_accum_ref(refOk0, 0, wSlot0, reuseLumaW, ownActiveMask, mg0, curV, (chIdx == 0) ? r0B.x : r0B.y,
                                         w00, w10, w01, w11, d00, d10, d01, d11, vec4(0.0), a00, a10, a01, a11, enableHuber, act00, act10, act01, act11);
#if TD_REF_K > 1
            bandDelta += td_c3_accum_ref(refOk1, 1, wSlot1, reuseLumaW, ownActiveMask, mg1, curV, (chIdx == 0) ? r1B.x : r1B.y,
                                         w00, w10, w01, w11, d00, d10, d01, d11, vec4(0.0), a00, a10, a01, a11, enableHuber, act00, act10, act01, act11);
#endif
#if TD_REF_K > 2
            bandDelta += td_c3_accum_ref(refOk2, 2, wSlot2, reuseLumaW, ownActiveMask, mg2, curV, (chIdx == 0) ? r2B.x : r2B.y,
                                         w00, w10, w01, w11, d00, d10, d01, d11, vec4(0.0), a00, a10, a01, a11, enableHuber, act00, act10, act01, act11);
#endif
        }
        if (abs(bandDelta) > 0.0)
            bandDelta = clamp(bandDelta, -bound, bound);
        if (chIdx == 0) totalDelta.x += bandDelta;
        else            totalDelta.y += bandDelta;
    }
#endif
}

if (u_enable_joint_bound > 0.5)
{
    float jointBoundCb = u_pixel_bound_kappa * sqrt(max(0.0, sumBandVar.x));
    float jointBoundCr = u_pixel_bound_kappa * sqrt(max(0.0, sumBandVar.y));
    if (abs(totalDelta.x) > 0.0) totalDelta.x = clamp(totalDelta.x, -jointBoundCb, jointBoundCb);
    if (abs(totalDelta.y) > 0.0) totalDelta.y = clamp(totalDelta.y, -jointBoundCr, jointBoundCr);
}

vec2 safeD = vec2(td_is_bad(totalDelta.x) ? 0.0 : totalDelta.x,
                  td_is_bad(totalDelta.y) ? 0.0 : totalDelta.y);
imageStore(coded_delta_raw, p, vec4(safeD, 0.0, 0.0));
)GLSL";

		const std::string& CachedPassChromaBlendBoundBody()
		{
			static const std::string cached = std::string(kPassChromaBlendBoundPart1) + kPassChromaBlendBoundPart2;
			return cached;
		}

		std::string BuildPassChromaBlendBoundBody()
		{
			return CachedPassChromaBlendBoundBody();
		}

		// ---- PASS C4: Fused Layer-4 TdGuardPort Grain-Preserving Signed-Delta Output (Cb & Cr in ONE pass!) ----
		// Dispatch: TD_CW x TD_CH workgroups of 8x8 (64 threads/cell, 14x14 halo, 8.2 KB LDS -> 3x higher occupancy!).
		extern const char* const kPassChromaGuardHeader = R"GLSL(
#ifndef TD_CH_STORE_FINE_DIFF
#define TD_CH_STORE_FINE_DIFF 0
#endif
shared vec2 td_cg_r[(8 + 2 * TD_RAD_FINE) * (8 + 2 * TD_RAD_FINE)];
shared vec2 td_cg_d[(8 + 2 * TD_RAD_FINE) * (8 + 2 * TD_RAD_FINE)];
shared vec2 td_cg_rh[(8 + 2 * TD_RAD_FINE) * 9];
shared vec2 td_cg_dh[(8 + 2 * TD_RAD_FINE) * 9];
#if !TD_CH_STORE_FINE_DIFF
shared vec2 td_cg_raw_d[64];
#endif
shared vec4 td_cg_out;
#if !TD_SAME_CLEAN_REC
shared vec2 td_cg_g[(8 + 2 * TD_RAD_FINE) * (8 + 2 * TD_RAD_FINE)];
shared vec2 td_cg_gh[(8 + 2 * TD_RAD_FINE) * 9];
shared vec2 td_cg_cov2[64];
shared vec2 td_cg_inout[64]; // P-TD C6: in x out cross term (!TD_SAME_CLEAN_REC; SAME reuses td_cg_dh)
#endif
)GLSL";

		extern const char* const kPassChromaGuardPart1 = R"GLSL(
ivec2 cell = ivec2(gl_WorkGroupID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;

int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 8 + lx;

int cax0 = int(round(u_cax0));
int cay0 = int(round(u_cay0));
int cax1 = int(round(u_cax1));
int cay1 = int(round(u_cay1));
bool validRect = (cax1 > cax0) && (cay1 > cay0);
int xMin = cax0;
int xMax = max(cax0, cax1 - 1);
int yMin = cay0;
int yMax = max(cay0, cay1 - 1);
bool hasCleanSplit = (u_has_clean_split > 0.5);
bool sameCleanRec = (u_same_clean_rec > 0.5);
bool bokehAllowL = (u_bokeh_mode > 0.5);
bool storeFineDiff = (u_store_fine_diff > 0.5);

vec4 priorTexel = texelFetch(cell_prior, cell, 0);
int expFocusBits = int(round(priorTexel.y));
int ogMeta = int(round(texelFetch(cell_own_grain, cell, 0).w));
int wMask = int(round(texelFetch(warp_diag, cell, 0).y));
bool cellNonFin = (((wMask & (7 | 16 | 32)) != 0) || ((ogMeta & 2) != 0)) ||
                  td_is_bad(priorTexel.x) || (priorTexel.x < 0.0) ||
                  (u_cell_prior_has_cr_grain > 0.5 && (td_is_bad(priorTexel.w) || (priorTexel.w < 0.0))) ||
                  (u_cell_prior_has_step_scale > 0.5 && (td_is_bad(priorTexel.z) || !(priorTexel.z > 0.0)));
bool cellDefoc = ((expFocusBits & 2) != 0);
bool allBandVeto = cellNonFin || ((expFocusBits & 1) != 0) || ((ogMeta & 1) != 0) || (cellDefoc && !bokehAllowL);
bool cellIsFace = (u_has_face_mask > 0.5) && (texelFetch(face_mask, cell, 0).x > 0.5);
bool cellAllVeto = cellIsFace || allBandVeto;
bool cellSkipFineGuard = cellAllVeto || (cellDefoc && (u_skip_fine_in_bokeh > 0.5)) || ((ogMeta & 8) != 0);

// Exact siting cell bounding box (8x8 on 4:2:0 -> subX=1, subY=1; 8x16 on 4:2:2; 16x16 on 4:4:4).
int cellStartX = (cell.x == 0) ? 0 : max(0, int(floor(td_luma_to_coded_x(float(cell.x * TD_CELL_PX)))));
while (cellStartX < TD_CH_W && td_coded_to_luma_cell(ivec2(cellStartX, 0)).x < cell.x) ++cellStartX;
int cellEndX = (cell.x == TD_CW - 1) ? TD_CH_W : min(TD_CH_W, int(ceil(td_luma_to_coded_x(float((cell.x + 1) * TD_CELL_PX)))) + 1);
while (cellEndX > cellStartX && td_coded_to_luma_cell(ivec2(cellEndX - 1, 0)).x > cell.x) --cellEndX;
int cellStartY = (cell.y == 0) ? 0 : max(0, int(floor(td_luma_to_coded_y(float(cell.y * TD_CELL_PX)))));
while (cellStartY < TD_CH_H && td_coded_to_luma_cell(ivec2(0, cellStartY)).y < cell.y) ++cellStartY;
int cellEndY = (cell.y == TD_CH - 1) ? TD_CH_H : min(TD_CH_H, int(ceil(td_luma_to_coded_y(float((cell.y + 1) * TD_CELL_PX)))) + 1);
while (cellEndY > cellStartY && td_coded_to_luma_cell(ivec2(0, cellEndY - 1)).y > cell.y) --cellEndY;

int cellW = max(0, cellEndX - cellStartX);
int cellH = max(0, cellEndY - cellStartY);
int subX = max(1, (cellW + 7) / 8);
int subY = max(1, (cellH + 7) / 8);
bool canCacheSingle = (subX == 1 && subY == 1);

int tileDim = 8 + 2 * TD_RAD_FINE;
int tileN = tileDim * tileDim;
int hN = tileDim * 8;

vec2 sumOgE = vec2(0.0);
vec2 sumOgFineE = vec2(0.0);
vec2 sumInFineE = vec2(0.0);
vec2 sumOutFineE = vec2(0.0);
vec2 sumInOutFineE = vec2(0.0);
vec2 sumInCovOwn = vec2(0.0);
vec2 sumOutCovOwn = vec2(0.0);
float sumCnt = 0.0;

vec2 regRawDelta = vec2(0.0);
vec2 regFineDiff = vec2(0.0);
bool regWrite = false;
ivec2 regP = ivec2(0);

for (int sy = 0; sy < subY; ++sy)
{
    for (int sx = 0; sx < subX; ++sx)
    {
        int baseX = cellStartX + sx * 8;
        int baseY = cellStartY + sy * 8;
        ivec2 p = ivec2(baseX + lx, baseY + ly);

        int pedX = validRect ? clamp(baseX, xMin, xMax) : clamp(baseX, 0, TD_CH_W - 1);
        int pedY = validRect ? clamp(baseY, yMin, yMax) : clamp(baseY, 0, TD_CH_H - 1);
        vec2 cR = texelFetch(rec_uv, ivec2(pedX, pedY), 0).xy;
        if (td_is_bad(cR.x)) cR.x = 0.0;
        if (td_is_bad(cR.y)) cR.y = 0.0;

        for (int idx = tid; idx < tileN; idx += 64)
        {
            int ty = idx / tileDim;
            int tx = idx - ty * tileDim;
            int gx = baseX - TD_RAD_FINE + tx;
            int gy = baseY - TD_RAD_FINE + ty;
            int clx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_CH_W - 1);
            int cly = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_CH_H - 1);
            ivec2 sp = ivec2(clx, cly);
            vec2 rv = texelFetch(rec_uv, sp, 0).xy;
            vec2 cv = sameCleanRec ? rv : texelFetch(cur_uv, sp, 0).xy;
            vec2 dv = texelFetch(coded_delta_raw, sp, 0).xy;
            if (td_is_bad(rv.x)) rv.x = 0.0;
            if (td_is_bad(rv.y)) rv.y = 0.0;
            if (td_is_bad(cv.x)) cv.x = 0.0;
            if (td_is_bad(cv.y)) cv.y = 0.0;
            if (td_is_bad(dv.x)) dv.x = 0.0;
            if (td_is_bad(dv.y)) dv.y = 0.0;
            vec2 og = rv - cv;
            td_cg_r[idx] = rv - cR;
            td_cg_d[idx] = dv;
#if !TD_SAME_CLEAN_REC
            td_cg_g[idx] = og;
#endif
#if !TD_CH_STORE_FINE_DIFF
            if (tx >= TD_RAD_FINE && tx < TD_RAD_FINE + 8 && ty >= TD_RAD_FINE && ty < TD_RAD_FINE + 8)
                td_cg_raw_d[(ty - TD_RAD_FINE) * 8 + (tx - TD_RAD_FINE)] = dv;
#endif
        }
        memoryBarrierShared();
        barrier();

        for (int idx = tid; idx < hN; idx += 64)
        {
            int ty = idx / 8;
            int tx = idx - ty * 8;
            int rowBase = ty * tileDim + (tx + TD_RAD_FINE);
            float w0 = TD_TAP_FINE[TD_RAD_FINE];
            vec2 r0 = td_cg_r[rowBase];
            vec2 dar = vec2(0.0);
            vec2 ad = w0 * td_cg_d[rowBase];
#if !TD_SAME_CLEAN_REC
            vec2 ag = w0 * td_cg_g[rowBase];
#endif
            for (int k = 1; k <= TD_RAD_FINE; ++k)
            {
                float w = TD_TAP_FINE[TD_RAD_FINE + k];
                dar += w * ((td_cg_r[rowBase - k] - r0) + (td_cg_r[rowBase + k] - r0));
                ad += w * (td_cg_d[rowBase - k] + td_cg_d[rowBase + k]);
#if !TD_SAME_CLEAN_REC
                ag += w * (td_cg_g[rowBase - k] + td_cg_g[rowBase + k]);
#endif
            }
            int hOut = ty * 9 + tx;
            td_cg_rh[hOut] = r0 + dar;
            td_cg_dh[hOut] = ad;
#if !TD_SAME_CLEAN_REC
            td_cg_gh[hOut] = ag;
#endif
        }
        memoryBarrierShared();
        barrier();

        int ox = sx * 8 + lx;
        int oy = sy * 8 + ly;
        bool inCell = (ox < cellW) && (oy < cellH) && (p.x < TD_CH_W) && (p.y < TD_CH_H) &&
                      (td_coded_to_luma_cell(p) == cell);
        bool inAct = inCell && validRect && (p.x >= cax0) && (p.x < cax1) && (p.y >= cay0) && (p.y < cay1);

        if (inCell)
        {
            if (!inAct || cellAllVeto)
            {
                if (storeFineDiff)
                    imageStore(out_coded_delta, p, vec4(0.0));
                else if (canCacheSingle) { regRawDelta = vec2(0.0); regFineDiff = vec2(0.0); regWrite = true; regP = p; }
                else imageStore(out_coded_delta, p, vec4(0.0));
            }
            else
            {
                int centerIdx = (ly + TD_RAD_FINE) * tileDim + (lx + TD_RAD_FINE);
                vec2 rvRel = td_cg_r[centerIdx];
                vec2 dvCenter = td_cg_d[centerIdx];
#if TD_SAME_CLEAN_REC
                vec2 og = vec2(0.0);
#else
                vec2 og = td_cg_g[centerIdx];
#endif
#if TD_CH_STORE_FINE_DIFF
                vec2 dRaw = vec2(0.0);
#else
                vec2 dRaw = td_cg_raw_d[tid];
#endif

                int cyBase = ly + TD_RAD_FINE;
                int hCenter = cyBase * 9 + lx;
                float w0 = TD_TAP_FINE[TD_RAD_FINE];
                vec2 rh0 = td_cg_rh[hCenter];
                vec2 dgr = vec2(0.0);
                vec2 gd = w0 * td_cg_dh[hCenter];
                vec2 gg = vec2(0.0);
#if !TD_SAME_CLEAN_REC
                gg = w0 * td_cg_gh[hCenter];
#endif
                for (int k = 1; k <= TD_RAD_FINE; ++k)
                {
                    float w = TD_TAP_FINE[TD_RAD_FINE + k];
                    int hM = (cyBase - k) * 9 + lx;
                    int hP = (cyBase + k) * 9 + lx;
                    dgr += w * ((td_cg_rh[hM] - rh0) + (td_cg_rh[hP] - rh0));
                    gd += w * (td_cg_dh[hM] + td_cg_dh[hP]);
#if !TD_SAME_CLEAN_REC
                    gg += w * (td_cg_gh[hM] + td_cg_gh[hP]);
#endif
                }
                vec2 inFullH = (rvRel - rh0) - dgr;
                vec2 fineDelta = dvCenter - gd;
                vec2 outFullH = inFullH + fineDelta;
                vec2 ogFineH = sameCleanRec ? vec2(0.0) : (og - gg);

                sumOgE += og * og;
                if (hasCleanSplit)
                {
                    sumOgFineE += ogFineH * ogFineH;
                    sumInCovOwn += inFullH * ogFineH;
                    sumOutCovOwn += outFullH * ogFineH;
                }
                sumInFineE += inFullH * inFullH;
                sumOutFineE += outFullH * outFullH;
                sumInOutFineE += inFullH * outFullH;
                sumCnt += 1.0;

                vec2 fineDiffVal = -fineDelta;
                if (storeFineDiff)
                {
                    imageStore(out_coded_delta, p, vec4(fineDiffVal, 0.0, 0.0));
                }
                else if (canCacheSingle)
                {
                    regRawDelta = dRaw;
                    regFineDiff = fineDiffVal;
                    regWrite = true;
                    regP = p;
                }
            }
        }
        memoryBarrierShared();
        barrier();
    }
}
)GLSL";

		extern const char* const kPassChromaGuardPart2 = R"GLSL(
// 2-stage 8-way LDS reduction (2 barriers instead of 8!; half LDS/ALU when TD_SAME_CLEAN_REC == 1).
#if TD_SAME_CLEAN_REC
td_cg_r[tid]    = sumInFineE;
td_cg_d[tid]    = sumOutFineE;
td_cg_rh[tid]   = vec2(sumCnt, 0.0);
td_cg_dh[tid]   = sumInOutFineE;
memoryBarrierShared();
barrier();

if (lx == 0)
{
    int ro = ly * 8;
    vec2 s0 = vec2(0.0), s1 = vec2(0.0), s2 = vec2(0.0);
    vec2 sIO = vec2(0.0);
    for (int i = 0; i < 8; ++i)
    {
        s0 += td_cg_r[ro + i]; s1 += td_cg_d[ro + i]; s2 += td_cg_rh[ro + i];
        sIO += td_cg_dh[ro + i];
    }
    td_cg_r[ro] = s0; td_cg_d[ro] = s1; td_cg_rh[ro] = s2;
    td_cg_dh[ro] = sIO;
}
memoryBarrierShared();
barrier();

if (tid == 0)
{
    vec2 totOgE = vec2(0.0), totOgF = vec2(0.0), totInF = vec2(0.0), totOutF = vec2(0.0);
    vec2 totInC = vec2(0.0), totOutC = vec2(0.0);
    vec2 totInOut = vec2(0.0);
    float totCnt = 0.0;
    for (int r = 0; r < 8; ++r)
    {
        int ro = r * 8;
        totInF += td_cg_r[ro]; totOutF += td_cg_d[ro]; totCnt += td_cg_rh[ro].x;
        totInOut += td_cg_dh[ro];
    }
#else
td_cg_r[tid]    = sumOgE;
td_cg_d[tid]    = sumOgFineE;
td_cg_g[tid]    = sumInFineE;
td_cg_rh[tid]   = sumOutFineE;
td_cg_dh[tid]   = vec2(sumCnt, 0.0);
td_cg_gh[tid]   = sumInCovOwn;
td_cg_cov2[tid] = sumOutCovOwn;
td_cg_inout[tid] = sumInOutFineE;
memoryBarrierShared();
barrier();

if (lx == 0)
{
    int ro = ly * 8;
    vec2 s0 = vec2(0.0), s1 = vec2(0.0), s2 = vec2(0.0), s3 = vec2(0.0), s4 = vec2(0.0), s5 = vec2(0.0), s6 = vec2(0.0);
    vec2 sIO = vec2(0.0);
    for (int i = 0; i < 8; ++i)
    {
        sIO += td_cg_inout[ro + i];
        s0 += td_cg_r[ro + i]; s1 += td_cg_d[ro + i]; s2 += td_cg_g[ro + i];
        s3 += td_cg_rh[ro + i]; s4 += td_cg_dh[ro + i]; s5 += td_cg_gh[ro + i]; s6 += td_cg_cov2[ro + i];
    }
    td_cg_r[ro] = s0; td_cg_d[ro] = s1; td_cg_g[ro] = s2;
    td_cg_rh[ro] = s3; td_cg_dh[ro] = s4; td_cg_gh[ro] = s5; td_cg_cov2[ro] = s6;
    td_cg_inout[ro] = sIO;
}
memoryBarrierShared();
barrier();

if (tid == 0)
{
    vec2 totOgE = vec2(0.0), totOgF = vec2(0.0), totInF = vec2(0.0), totOutF = vec2(0.0);
    vec2 totInC = vec2(0.0), totOutC = vec2(0.0);
    vec2 totInOut = vec2(0.0);
    float totCnt = 0.0;
    for (int r = 0; r < 8; ++r)
    {
        int ro = r * 8;
        totInOut += td_cg_inout[ro];
        totOgE += td_cg_r[ro]; totOgF += td_cg_d[ro]; totInF += td_cg_g[ro];
        totOutF += td_cg_rh[ro]; totCnt += td_cg_dh[ro].x; totInC += td_cg_gh[ro]; totOutC += td_cg_cov2[ro];
    }
#endif
    vec2 addBack = vec2(0.0);
    ivec2 gFlags = ivec2(0);

    if (!cellSkipFineGuard && totCnt > 0.5)
    {
        float invC = 1.0 / totCnt;
        vec2 retG = vec2(
            (!td_is_bad(priorTexel.x) && priorTexel.x > 0.0) ? priorTexel.x : 0.0,
            (u_cell_prior_has_cr_grain > 0.5)
                ? ((!td_is_bad(priorTexel.w) && priorTexel.w > 0.0) ? priorTexel.w : 0.0)
                : ((!td_is_bad(priorTexel.x) && priorTexel.x > 0.0) ? priorTexel.x : 0.0));

        for (int c = 0; c < 2; ++c)
        {
            float ogMean = (c == 0 ? totOgE.x : totOgE.y) * invC;
            float ogFineMean = (c == 0 ? totOgF.x : totOgF.y) * invC;
            float inFineMean = (c == 0 ? totInF.x : totInF.y) * invC;
            float outFineMean = (c == 0 ? totOutF.x : totOutF.y) * invC;
            float inOutMean = (c == 0 ? totInOut.x : totInOut.y) * invC;
            float inCov = (c == 0 ? totInC.x : totInC.y);
            float outCov = (c == 0 ? totOutC.x : totOutC.y);
            float rGv = (c == 0) ? retG.x : retG.y;

            if (!hasCleanSplit || ogMean > TD_NUM_FLOOR || rGv > TD_NUM_FLOOR)
            {
                float leakedFineE = rGv * TD_GAIN_FINE;
                float targetFineE = inFineMean;
                if (hasCleanSplit)
                {
                    float tStd = sqrt(max(0.0, ogFineMean)) + sqrt(max(0.0, leakedFineE));
                    targetFineE = min(inFineMean, tStd * tStd);
                }
                float effOut = outFineMean;
                if (hasCleanSplit && ogFineMean > TD_NUM_FLOOR && rGv > TD_NUM_FLOOR && inCov > TD_NUM_FLOOR)
                {
                    float covRatio = (outCov > 0.0) ? (outCov / inCov) : 0.0;
                    float covImplied = targetFineE * covRatio * covRatio;
                    if (covImplied < ogFineMean)
                        covImplied = ogFineMean;
                    if (covImplied < effOut) effOut = covImplied;
                }
                int fl = 2;
                float ab = 0.0;
                if (td_is_bad(targetFineE) || td_is_bad(effOut) || td_is_bad(inFineMean) || td_is_bad(outFineMean) || td_is_bad(inOutMean))
                {
                    fl |= 1;
                    fl |= 32; // P-TD C6/C7: fraction from non-finite statistics (not a dilation source)
                    ab = 1.0;
                }
                else if (targetFineE > TD_NUM_FLOOR)
                {
                    bool unreach = false;
                    ab = td_guard_addback_quadrature(inFineMean, outFineMean, inOutMean, targetFineE, effOut, unreach);
                    if (ab > 0.0)
                        fl |= 1;
                    if (unreach)
                        fl |= 16; // P-TD C6: target unreachable, counted into guardUnreachableCells
                }
                if (c == 0) { addBack.x = ab; gFlags.x = fl; }
                else        { addBack.y = ab; gFlags.y = fl; }
            }
        }
    }

    vec4 packed = vec4(addBack.x, float(gFlags.x), addBack.y, float(gFlags.y));
    imageStore(guard_cell, cell, packed);
    td_cg_out = packed;
}
memoryBarrierShared();
barrier();

// When storeFineDiff is enabled (default!), fineDiff was already written directly in Part 1!
#if TD_CH_STORE_FINE_DIFF
return;
#else
if (storeFineDiff)
    return;

vec2 cellAddBack = vec2(td_cg_out.x, td_cg_out.z);
ivec2 cellGFlags = ivec2(int(round(td_cg_out.y)), int(round(td_cg_out.w)));

if (canCacheSingle)
{
    if (regWrite)
    {
        vec2 outD = regRawDelta;
        if (!cellAllVeto)
        {
            if (!cellSkipFineGuard)
            {
                if ((cellGFlags.x & 1) != 0 && cellAddBack.x > 0.0) outD.x += cellAddBack.x * regFineDiff.x;
                if ((cellGFlags.y & 1) != 0 && cellAddBack.y > 0.0) outD.y += cellAddBack.y * regFineDiff.y;
            }
            if (u_fade_keep < 1.0) outD *= u_fade_keep;
        }
        else
        {
            outD = vec2(0.0);
        }
        imageStore(out_coded_delta, regP, vec4(outD, 0.0, 0.0));
    }
}
else
{
    for (int sy = 0; sy < subY; ++sy)
    {
        for (int sx = 0; sx < subX; ++sx)
        {
            int baseX = cellStartX + sx * 8;
            int baseY = cellStartY + sy * 8;
            ivec2 p = ivec2(baseX + lx, baseY + ly);
            bool needAddBack = !cellSkipFineGuard &&
                               (((cellGFlags.x & 1) != 0 && cellAddBack.x > 0.0) ||
                                ((cellGFlags.y & 1) != 0 && cellAddBack.y > 0.0));
            for (int idx = tid; idx < tileN; idx += 64)
            {
                vec2 dVal = vec2(0.0);
                if (needAddBack)
                {
                    int ty = idx / tileDim;
                    int tx = idx - ty * tileDim;
                    int clx = validRect ? clamp(baseX - TD_RAD_FINE + tx, xMin, xMax) : clamp(baseX - TD_RAD_FINE + tx, 0, TD_CH_W - 1);
                    int cly = validRect ? clamp(baseY - TD_RAD_FINE + ty, yMin, yMax) : clamp(baseY - TD_RAD_FINE + ty, 0, TD_CH_H - 1);
                    ivec2 sp = ivec2(clx, cly);
                    vec2 dv = texelFetch(coded_delta_raw, sp, 0).xy;
                    if (td_is_bad(dv.x)) dv.x = 0.0;
                    if (td_is_bad(dv.y)) dv.y = 0.0;
                    dVal = dv;
                }
                td_cg_d[idx] = dVal;
            }
            memoryBarrierShared();
            barrier();

            for (int idx = tid; idx < hN; idx += 64)
            {
                int ty = idx / 8;
                int tx = idx - ty * 8;
                vec2 ad = vec2(0.0);
                if (needAddBack)
                {
                    int rowBase = ty * tileDim + (tx + TD_RAD_FINE);
                    for (int k = -TD_RAD_FINE; k <= TD_RAD_FINE; ++k)
                    {
                        float w = TD_TAP_FINE[k + TD_RAD_FINE];
                        ad += w * td_cg_d[rowBase + k];
                    }
                }
                int hOut2 = ty * 9 + tx;
                td_cg_dh[hOut2] = ad;
            }
            memoryBarrierShared();
            barrier();

            int ox = sx * 8 + lx;
            int oy = sy * 8 + ly;
            bool inCell = (ox < cellW) && (oy < cellH) && (p.x < TD_CH_W) && (p.y < TD_CH_H) &&
                          (td_coded_to_luma_cell(p) == cell);
            bool inAct = inCell && validRect && (p.x >= cax0) && (p.x < cax1) && (p.y >= cay0) && (p.y < cay1);
            if (inAct && !cellAllVeto)
            {
                vec2 outD = texelFetch(coded_delta_raw, p, 0).xy;
                if (td_is_bad(outD.x)) outD.x = 0.0;
                if (td_is_bad(outD.y)) outD.y = 0.0;
                if (needAddBack)
                {
                    int centerIdx = (ly + TD_RAD_FINE) * tileDim + (lx + TD_RAD_FINE);
                    vec2 dvCenter = td_cg_d[centerIdx];
                    vec2 gd = vec2(0.0);
                    int cyBase = ly + TD_RAD_FINE;
                    for (int k = -TD_RAD_FINE; k <= TD_RAD_FINE; ++k)
                    {
                        float w = TD_TAP_FINE[k + TD_RAD_FINE];
                        int hIdx = (cyBase + k) * 9 + lx;
                        gd += w * td_cg_dh[hIdx];
                    }
                    vec2 fineDiff = gd - dvCenter;
                    if ((cellGFlags.x & 1) != 0 && cellAddBack.x > 0.0) outD.x += cellAddBack.x * fineDiff.x;
                    if ((cellGFlags.y & 1) != 0 && cellAddBack.y > 0.0) outD.y += cellAddBack.y * fineDiff.y;
                }
                if (u_fade_keep < 1.0) outD *= u_fade_keep;
                imageStore(out_coded_delta, p, vec4(outD, 0.0, 0.0));
            }
            else if (inCell)
            {
                imageStore(out_coded_delta, p, vec4(0.0));
            }
            memoryBarrierShared();
            barrier();
        }
    }
}
#endif
)GLSL";

		const std::string& CachedPassChromaGuardBody()
		{
			static const std::string cached = std::string(kPassChromaGuardPart1) + kPassChromaGuardPart2;
			return cached;
		}

		std::string BuildPassChromaGuardBody()
		{
			return CachedPassChromaGuardBody();
		}

		// ---- PASS C4B (L-3 / CHR-MEDIUM-1): Bilinear Smooth Layer-4 Add-Back Apply on Coded Chroma Grid ----
		extern const char* const kPassChromaSmoothGuard = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_CH_W || p.y >= TD_CH_H)
    return;

int cax0 = int(round(u_cax0));
int cay0 = int(round(u_cay0));
int cax1 = int(round(u_cax1));
int cay1 = int(round(u_cay1));
if (p.x < cax0 || p.x >= cax1 || p.y < cay0 || p.y >= cay1)
{
    imageStore(out_coded_delta, p, vec4(0.0));
    return;
}

float lx = td_coded_to_luma_x(float(p.x));
float ly = td_coded_to_luma_y(float(p.y));
int cx = clamp(int(floor(lx)) / TD_CELL_PX, 0, TD_CW - 1);
int cy = clamp(int(floor(ly)) / TD_CELL_PX, 0, TD_CH - 1);
vec4 priorT = texelFetch(cell_prior, ivec2(cx, cy), 0);
int expFocusBits = int(round(priorT.y));
bool bokehAllowL = (u_bokeh_mode > 0.5);
int ogMeta = int(round(texelFetch(cell_own_grain, ivec2(cx, cy), 0).w));
int wMask = int(round(texelFetch(warp_diag, ivec2(cx, cy), 0).y));
bool cellNonFin = (((wMask & (7 | 16 | 32)) != 0) || ((ogMeta & 2) != 0)) ||
                  td_is_bad(priorT.x) || (priorT.x < 0.0) ||
                  (u_cell_prior_has_cr_grain > 0.5 && (td_is_bad(priorT.w) || (priorT.w < 0.0))) ||
                  (u_cell_prior_has_step_scale > 0.5 && (td_is_bad(priorT.z) || !(priorT.z > 0.0)));
bool cellDefoc = ((expFocusBits & 2) != 0);
bool cellAllVeto = cellNonFin || ((u_has_face_mask > 0.5) && (texelFetch(face_mask, ivec2(cx, cy), 0).x > 0.5)) ||
                   ((expFocusBits & 1) != 0) || ((ogMeta & 1) != 0) ||
                   (cellDefoc && !bokehAllowL);
if (cellAllVeto)
{
    imageStore(out_coded_delta, p, vec4(0.0));
    return;
}
bool cellSkipFineGuard = (cellDefoc && (u_skip_fine_in_bokeh > 0.5)) || ((ogMeta & 4) != 0) || ((ogMeta & 8) != 0);

vec2 outD = texelFetch(coded_delta_raw, p, 0).xy;
if (td_is_bad(outD.x)) outD.x = 0.0;
if (td_is_bad(outD.y)) outD.y = 0.0;
if (!cellSkipFineGuard)
{
    float gx = (lx + 0.5) / float(TD_CELL_PX) - 0.5;
    float gy = (ly + 0.5) / float(TD_CELL_PX) - 0.5;
    int x0 = clamp(int(floor(gx)), 0, TD_CW - 1);
    int y0 = clamp(int(floor(gy)), 0, TD_CH - 1);
    int x1 = min(TD_CW - 1, x0 + 1);
    int y1 = min(TD_CH - 1, y0 + 1);
    float tx = clamp(gx - float(x0), 0.0, 1.0);
    float ty = clamp(gy - float(y0), 0.0, 1.0);

    vec2 ab00 = texelFetch(guard_dil_uv, ivec2(x0, y0), 0).xy;
    vec2 ab10 = texelFetch(guard_dil_uv, ivec2(x1, y0), 0).xy;
    vec2 ab01 = texelFetch(guard_dil_uv, ivec2(x0, y1), 0).xy;
    vec2 ab11 = texelFetch(guard_dil_uv, ivec2(x1, y1), 0).xy;
    vec2 topAb = ab00 + (ab10 - ab00) * tx;
    vec2 botAb = ab01 + (ab11 - ab01) * tx;
    vec2 addBack = topAb + (botAb - topAb) * ty;

    vec2 fineDiff = texelFetch(fine_diff, p, 0).xy;
    if (td_is_bad(fineDiff.x)) fineDiff.x = 0.0;
    if (td_is_bad(fineDiff.y)) fineDiff.y = 0.0;
    outD += addBack * fineDiff;
}
if (u_fade_keep < 1.0) outD *= u_fade_keep;
imageStore(out_coded_delta, p, vec4(outD, 0.0, 0.0));
)GLSL";

		// ---- PASS C4C (P-TD C7): 3x3 max-dilation of per-channel add-back fractions (smooth guard only) ----
		// Sources: violated (bit 1), finite, not from non-finite statistics (bit 32). One thread per cell, 8x8 groups.
		extern const char* const kPassChromaDilateGuard = R"GLSL(
ivec2 c = ivec2(gl_WorkGroupID.xy) * 8 + ivec2(gl_LocalInvocationID.xy);
if (c.x >= TD_CW || c.y >= TD_CH)
    return;
vec2 m = vec2(0.0);
for (int dy = -1; dy <= 1; ++dy)
{
    for (int dx = -1; dx <= 1; ++dx)
    {
        ivec2 q = clamp(c + ivec2(dx, dy), ivec2(0), ivec2(TD_CW - 1, TD_CH - 1));
        vec4 g = texelFetch(guard_cell, q, 0);
        int fb = int(round(g.y));
        int fr = int(round(g.w));
        if ((fb & 1) != 0 && (fb & 32) == 0 && !td_is_bad(g.x))
            m.x = max(m.x, max(0.0, g.x));
        if ((fr & 1) != 0 && (fr & 32) == 0 && !td_is_bad(g.z))
            m.y = max(m.y, max(0.0, g.z));
    }
}
imageStore(guard_dil_uv, c, vec4(m, 0.0, 0.0));
)GLSL";

		// ---- PASS C4-LM-ONLY (Pass 4 SC-11 realTimeLmOnly): Ultra-light 0-LDS L+M apply skipping Layer-4 blur & smooth guard ----
		// Dispatch: TD_CW x TD_CH workgroups of 8x8 (0 LDS, 0 barriers; writes out_coded_delta and zeroes guard_cell).
		extern const char* const kPassChromaApplyLmOnly = R"GLSL(
ivec2 cell = ivec2(gl_WorkGroupID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
if (lx == 0 && ly == 0)
    imageStore(guard_cell, cell, vec4(0.0));

int cax0 = int(round(u_cax0));
int cay0 = int(round(u_cay0));
int cax1 = int(round(u_cax1));
int cay1 = int(round(u_cay1));
bool validRect = (cax1 > cax0) && (cay1 > cay0);
bool bokehAllowL = (u_bokeh_mode > 0.5);

vec4 priorTexel = texelFetch(cell_prior, cell, 0);
int expFocusBits = int(round(priorTexel.y));
int ogMeta = int(round(texelFetch(cell_own_grain, cell, 0).w));
int wMask = int(round(texelFetch(warp_diag, cell, 0).y));
bool cellNonFin = (((wMask & (7 | 16 | 32)) != 0) || ((ogMeta & 2) != 0)) ||
                  td_is_bad(priorTexel.x) || (priorTexel.x < 0.0) ||
                  (u_cell_prior_has_cr_grain > 0.5 && (td_is_bad(priorTexel.w) || (priorTexel.w < 0.0))) ||
                  (u_cell_prior_has_step_scale > 0.5 && (td_is_bad(priorTexel.z) || !(priorTexel.z > 0.0)));
bool cellVetoed = cellNonFin || ((u_has_face_mask > 0.5) && (texelFetch(face_mask, cell, 0).x > 0.5)) ||
                  ((expFocusBits & 1) != 0) ||
                  ((ogMeta & 1) != 0) ||
                  (((expFocusBits & 2) != 0) && !bokehAllowL);

int cellStartX = (cell.x == 0) ? 0 : max(0, int(floor(td_luma_to_coded_x(float(cell.x * TD_CELL_PX)))));
while (cellStartX < TD_CH_W && td_coded_to_luma_cell(ivec2(cellStartX, 0)).x < cell.x) ++cellStartX;
int cellEndX = (cell.x == TD_CW - 1) ? TD_CH_W : min(TD_CH_W, int(ceil(td_luma_to_coded_x(float((cell.x + 1) * TD_CELL_PX)))) + 1);
while (cellEndX > cellStartX && td_coded_to_luma_cell(ivec2(cellEndX - 1, 0)).x > cell.x) --cellEndX;
int cellStartY = (cell.y == 0) ? 0 : max(0, int(floor(td_luma_to_coded_y(float(cell.y * TD_CELL_PX)))));
while (cellStartY < TD_CH_H && td_coded_to_luma_cell(ivec2(0, cellStartY)).y < cell.y) ++cellStartY;
int cellEndY = (cell.y == TD_CH - 1) ? TD_CH_H : min(TD_CH_H, int(ceil(td_luma_to_coded_y(float((cell.y + 1) * TD_CELL_PX)))) + 1);
while (cellEndY > cellStartY && td_coded_to_luma_cell(ivec2(0, cellEndY - 1)).y > cell.y) --cellEndY;

int cellW = max(0, cellEndX - cellStartX);
int cellH = max(0, cellEndY - cellStartY);
int subX = max(1, (cellW + 7) / 8);
int subY = max(1, (cellH + 7) / 8);
for (int sy = 0; sy < subY; ++sy)
{
    for (int sx = 0; sx < subX; ++sx)
    {
        int ox = sx * 8 + lx;
        int oy = sy * 8 + ly;
        ivec2 p = ivec2(cellStartX + ox, cellStartY + oy);
        if (ox < cellW && oy < cellH && p.x < TD_CH_W && p.y < TD_CH_H && td_coded_to_luma_cell(p) == cell)
        {
            bool inAct = validRect && (p.x >= cax0) && (p.x < cax1) && (p.y >= cay0) && (p.y < cay1);
            vec2 outD = vec2(0.0);
            if (inAct && !cellVetoed)
            {
                outD = texelFetch(coded_delta_raw, p, 0).xy;
                if (td_is_bad(outD.x)) outD.x = 0.0;
                if (td_is_bad(outD.y)) outD.y = 0.0;
                if (u_fade_keep < 1.0) outD *= u_fade_keep;
            }
            imageStore(out_coded_delta, p, vec4(outD, 0.0, 0.0));
        }
    }
}
)GLSL";

		// ---- HIGH-NEW-01 (SC-12): Ultra-light cell non-finite & diagnostic reduction when leanLumaReuseGpu skips C2A/C2EB/C2B ----
		// Dispatch: TD_CW x TD_CH workgroups of 8x8 (checks EVERY active coded pixel in cell, zero checkerboard skip!).
		extern const char* const kPassChromaLeanDiagHeader = R"GLSL(
shared uint td_ld_m[64];
shared float td_ld_b[64];
shared vec4 td_ld_g[64];
float td_vec_comp(vec4 v, int k) { if (k == 0) return v.x; if (k == 1) return v.y; return v.z; }
int td_luma_slot(int k) { if (k == 0) return int(round(u_luma_slot_0)); if (k == 1) return int(round(u_luma_slot_1)); return int(round(u_luma_slot_2)); }
)GLSL";

		extern const char* const kPassChromaLeanDiag = R"GLSL(
ivec2 cell = ivec2(gl_WorkGroupID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;

int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 8 + lx;

int K = int(round(u_k));
int cax0 = int(round(u_cax0));
int cay0 = int(round(u_cay0));
int cax1 = int(round(u_cax1));
int cay1 = int(round(u_cay1));
bool sameCleanRec = (u_same_clean_rec > 0.5);

int cellStartX = (cell.x == 0) ? 0 : max(0, int(floor(td_luma_to_coded_x(float(cell.x * TD_CELL_PX)))));
while (cellStartX < TD_CH_W && td_coded_to_luma_cell(ivec2(cellStartX, 0)).x < cell.x) ++cellStartX;
int cellEndX = (cell.x == TD_CW - 1) ? TD_CH_W : min(TD_CH_W, int(ceil(td_luma_to_coded_x(float((cell.x + 1) * TD_CELL_PX)))) + 1);
while (cellEndX > cellStartX && td_coded_to_luma_cell(ivec2(cellEndX - 1, 0)).x > cell.x) --cellEndX;
int cellStartY = (cell.y == 0) ? 0 : max(0, int(floor(td_luma_to_coded_y(float(cell.y * TD_CELL_PX)))));
while (cellStartY < TD_CH_H && td_coded_to_luma_cell(ivec2(0, cellStartY)).y < cell.y) ++cellStartY;
int cellEndY = (cell.y == TD_CH - 1) ? TD_CH_H : min(TD_CH_H, int(ceil(td_luma_to_coded_y(float((cell.y + 1) * TD_CELL_PX)))) + 1);
while (cellEndY > cellStartY && td_coded_to_luma_cell(ivec2(0, cellEndY - 1)).y > cell.y) --cellEndY;

int cx0 = max(cax0, cellStartX);
int cy0 = max(cay0, cellStartY);
int cx1 = min(cax1, cellEndX);
int cy1 = min(cay1, cellEndY);
int cellW = max(0, cellEndX - cellStartX);
int cellH = max(0, cellEndY - cellStartY);
int subX = max(1, (cellW + 7) / 8);
int subY = max(1, (cellH + 7) / 8);

uint badMask = 0u;
float borderCnt = 0.0;
vec2 gradSum = vec2(0.0);
float validCnt = 0.0;
int xClampHi = max(cax0, cax1 - 1);
int yClampHi = max(cay0, cay1 - 1);
float invTwoSubX = 0.5 / float(max(1, TD_CSUB_X));
float invTwoSubY = 0.5 / float(max(1, TD_CSUB_Y));
for (int sy = 0; sy < subY; ++sy)
{
    for (int sx = 0; sx < subX; ++sx)
    {
        int oy = sy * 8 + ly;
        int ox = sx * 8 + lx;
        int py = cellStartY + oy;
        int px = cellStartX + ox;
        if (oy < cellH && ox < cellW && py >= cy0 && py < cy1 && px >= cx0 && px < cx1)
        {
            ivec2 p = ivec2(px, py);
            if (td_coded_to_luma_cell(p) == cell)
            {
                vec2 rv = texelFetch(rec_uv, p, 0).xy;
                vec2 cv = sameCleanRec ? rv : texelFetch(cur_uv, p, 0).xy;
                if (td_is_bad(rv.x) || td_is_bad(rv.y) || td_is_bad(cv.x) || td_is_bad(cv.y))
                    badMask |= 32u;
                int xm = max(cax0, px - 1);
                int xp = min(xClampHi, px + 1);
                int ym = max(cay0, py - 1);
                int yp = min(yClampHi, py + 1);
                vec2 cXm = sameCleanRec ? texelFetch(rec_uv, ivec2(xm, py), 0).xy : texelFetch(cur_uv, ivec2(xm, py), 0).xy;
                vec2 cXp = sameCleanRec ? texelFetch(rec_uv, ivec2(xp, py), 0).xy : texelFetch(cur_uv, ivec2(xp, py), 0).xy;
                vec2 cYm = sameCleanRec ? texelFetch(rec_uv, ivec2(px, ym), 0).xy : texelFetch(cur_uv, ivec2(px, ym), 0).xy;
                vec2 cYp = sameCleanRec ? texelFetch(rec_uv, ivec2(px, yp), 0).xy : texelFetch(cur_uv, ivec2(px, yp), 0).xy;
                if (!td_is_bad(cv.x) && !td_is_bad(cv.y) &&
                    !td_is_bad(cXm.x) && !td_is_bad(cXm.y) &&
                    !td_is_bad(cXp.x) && !td_is_bad(cXp.y) &&
                    !td_is_bad(cYm.x) && !td_is_bad(cYm.y) &&
                    !td_is_bad(cYp.x) && !td_is_bad(cYp.y))
                {
                    vec2 gx = (cXp - cXm) * invTwoSubX;
                    vec2 gy = (cYp - cYm) * invTwoSubY;
                    gradSum += (gx * gx + gy * gy) / 4.0;
                }
                validCnt += 1.0;
                uint packedFl = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
                if ((packedFl & 512u) != 0u)
                    badMask |= 16u;
                if (K > 0)
                {
                    int fl = td_unpack_ref_flags(packedFl, 0);
                    if ((fl & 2) != 0) borderCnt += 1.0;
                    if ((fl & 4) != 0) badMask |= 1u;
                }
                if (K > 1)
                {
                    int fl = td_unpack_ref_flags(packedFl, 1);
                    if ((fl & 2) != 0) borderCnt += 1.0;
                    if ((fl & 4) != 0) badMask |= 2u;
                }
                if (K > 2)
                {
                    int fl = td_unpack_ref_flags(packedFl, 2);
                    if ((fl & 2) != 0) borderCnt += 1.0;
                    if ((fl & 4) != 0) badMask |= 4u;
                }
            }
        }
    }
}

td_ld_m[tid] = badMask;
td_ld_b[tid] = borderCnt;
td_ld_g[tid] = vec4(gradSum, validCnt, 0.0);
memoryBarrierShared();
barrier();
if (tid < 32)
{
    td_ld_m[tid] |= td_ld_m[tid + 32];
    td_ld_b[tid] += td_ld_b[tid + 32];
    td_ld_g[tid] += td_ld_g[tid + 32];
}
memoryBarrierShared();
barrier();

if (tid == 0)
{
    uint totBadMask = 0u;
    float totBdr = 0.0;
    vec2 totGrad = vec2(0.0);
    float totValid = 0.0;
    for (int i = 0; i < 32; ++i)
    {
        totBadMask |= td_ld_m[i];
        totBdr += td_ld_b[i];
        totGrad += td_ld_g[i].xy;
        totValid += td_ld_g[i].z;
    }
    vec4 priorT = texelFetch(cell_prior, cell, 0);
    int expFocusBits = int(round(priorT.y));
    bool cellFocus = ((expFocusBits & 1) != 0);
    bool cellDefoc = ((expFocusBits & 2) != 0);
    bool cellIsFace = (u_has_face_mask > 0.5) && (texelFetch(face_mask, cell, 0).x > 0.5);
    bool cellNonFin = (totBadMask != 0u);
    if (td_is_bad(priorT.x) || priorT.x < 0.0)
        cellNonFin = true;
    if (u_cell_prior_has_cr_grain > 0.5 && (td_is_bad(priorT.w) || priorT.w < 0.0))
        cellNonFin = true;
    if (u_cell_prior_has_step_scale > 0.5 && (td_is_bad(priorT.z) || !(priorT.z > 0.0)))
        cellNonFin = true;
    bool cellOverlay = (K > 0);
    for (int kk = 0; kk < K; ++kk)
    {
        float mgZ = texelFetch(motion_gate, ivec2(kk * TD_CW + cell.x, cell.y), 0).z;
        if (mgZ > 0.5)
        {
            cellNonFin = true;
            cellOverlay = false;
        }
        else if (!(mgZ < -0.5))
        {
            cellOverlay = false;
        }
    }
    for (int b = 0; b < 3; ++b)
    {
        vec4 lw = texelFetch(luma_weights, ivec2(b * TD_CW + cell.x, cell.y), 0);
        vec4 ld = texelFetch(luma_diag_c, ivec2(b * TD_CW + cell.x, cell.y), 0);
        if (b == 0 && (td_is_bad(ld.w) || ld.w < -1.5))
            cellNonFin = true;
        for (int kk = 0; kk < K; ++kk)
        {
            int wSlot = td_luma_slot(kk);
            if (wSlot >= 0)
            {
                if (td_is_bad(td_vec_comp(lw, wSlot)) || td_is_bad(td_vec_comp(ld, wSlot)))
                    cellNonFin = true;
            }
        }
    }
    bool cellBokehSkipH = false;
#if defined(TD_USE_CHROMA_FOCUS_MAP) && TD_USE_CHROMA_FOCUS_MAP
    {
        vec4 fm = texelFetch(ch_focus_map, cell, 0);
        if (fm.x > 0.5) cellFocus = true;
        if (fm.w > 0.5) cellNonFin = true;
        if (fm.y <= TD_NUM_FLOOR) cellBokehSkipH = true;
    }
#endif
    float ogMeta = (cellFocus ? 1.0 : 0.0) + (cellNonFin ? 2.0 : 0.0) + (cellOverlay ? 4.0 : 0.0) + (cellBokehSkipH ? 8.0 : 0.0);
    vec2 meanGradE = (totValid > 0.5 && !cellNonFin) ? max(vec2(0.0), totGrad / totValid) : vec2(0.0);
    if (td_is_bad(meanGradE.x)) meanGradE.x = 0.0;
    if (td_is_bad(meanGradE.y)) meanGradE.y = 0.0;
    imageStore(cell_own_grain, cell, vec4(meanGradE.x, meanGradE.y, totValid, ogMeta));
    uint dMask = (totBadMask & 7u) | (cellIsFace ? 8u : 0u) | (totBadMask & 16u) | (cellNonFin ? 32u : 0u);
    imageStore(warp_diag, cell, vec4(totBdr, float(dMask), 0.0, 0.0));
    imageStore(cell_diag_flags, cell, vec4((cellFocus || cellDefoc) ? 1.0 : 0.0, cellNonFin ? 1.0 : 0.0, 0.0, 0.0));
}
)GLSL";

		// ---- HIGH-NEW-01: Compact 2-Texel (8-Float / 32-Byte) Live Zero-Copy Chroma GPU Counter Summary Reduction ----
		// Matches luma td_v2_p5_counter_summary so readbackCellDiagnostics == false still reports exact nonFiniteCells,
		// guardViolationCells, focusVetoCells, singularCells, singleRefA2Cells, faceMaskedCells, & borderBilinearPixels!
		extern const char* const kPassChromaCounterSummaryHeader = R"GLSL(
shared vec4 td_ch_csum0[256];
shared vec4 td_ch_csum1[256];
)GLSL";

		extern const char* const kPassChromaCounterSummary = R"GLSL(
int tid = int(gl_LocalInvocationID.y) * 16 + int(gl_LocalInvocationID.x);
int totalCells = TD_CW * TD_CH;

vec4 a0 = vec4(0.0);
vec4 a1 = vec4(0.0);
for (int idx = tid; idx < totalCells; idx += 256)
{
    int cx = idx % TD_CW;
    int cy = idx / TD_CW;
    ivec2 cell = ivec2(cx, cy);
    vec4 df = texelFetch(cell_diag_flags, cell, 0);
    vec4 gc = texelFetch(guard_cell, cell, 0);
    vec2 wd = texelFetch(warp_diag, cell, 0).xy;

    int gFlCb = int(round(gc.y));
    int gFlCr = int(round(gc.w));
    bool guardHit = (((gFlCb & 1) != 0 && gc.x > 0.0) || ((gFlCr & 1) != 0 && gc.z > 0.0));
    int wMask = int(round(wd.y));
    bool nonFin = (df.y > 0.5) || ((wMask & (7 | 16 | 32)) != 0);

    a0.x += (df.x > 0.5) ? 1.0 : 0.0;
    a0.y += nonFin ? 1.0 : 0.0;
    a0.z += guardHit ? 1.0 : 0.0;
    a0.w += (df.z > 0.5) ? 1.0 : 0.0;

    a1.x += (df.w > 0.5) ? 1.0 : 0.0;
    a1.y += ((wMask & 8) != 0) ? 1.0 : 0.0;
    a1.z += max(0.0, wd.x);
    a1.w += (((gFlCb | gFlCr) & 16) != 0) ? 1.0 : 0.0; // P-TD C6: add-back target unreachable
}

td_ch_csum0[tid] = a0;
td_ch_csum1[tid] = a1;
memoryBarrierShared();
barrier();
for (int s = 128; s > 0; s >>= 1)
{
    if (tid < s)
    {
        td_ch_csum0[tid] += td_ch_csum0[tid + s];
        td_ch_csum1[tid] += td_ch_csum1[tid + s];
    }
    memoryBarrierShared();
    barrier();
}
if (tid == 0)
{
    imageStore(counter_summary, ivec2(0, 0), td_ch_csum0[0]);
    imageStore(counter_summary, ivec2(1, 0), td_ch_csum1[0]);
}
)GLSL";

		// ---- P-TD2 D1: GPU mirror of the CPU CHR-HIGH-4 anchor held-out veto (TdV2Chroma.cpp; Cb only, like the CPU) ----
		// Dispatch: TD_CW x TD_CH workgroups of 8x8 (64 threads stride the cell's coded pixels; two LDS reductions, mean-centred like CPU).
		// Per cell on the anchor ref's slot: mid-band NCC(cur M, anchor M) below nccMin, or |mean(anchor L) - mean(cur L)| above cLim,
		// or no valid anchor pixel -> gateL = gateMH = gateH = 0 (nonfinite .z kept). veto_flag.x = 1 marks the cell for the counter pass.
		extern const char* const kPassChromaAnchorVetoHeader = R"GLSL(
shared vec4 td_av_s0[64];
shared float td_av_n[64];

bool td_av_fetch(ivec2 p, out float cM, out float aM, out float cL, out float aL)
{
    cM = 0.0;
    aM = 0.0;
    cL = 0.0;
    aL = 0.0;
    uint packedFl = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
    if ((td_unpack_ref_flags(packedFl, int(round(u_anchor_k))) & 1) == 0)
        return false;
    ivec4 cHalfActive = ivec4(int(round(u_chax0)), int(round(u_chay0)), int(round(u_chax1)), int(round(u_chay1)));
    vec2 cLv = td_ch_fetch_l(cur_l, p, cHalfActive);
    vec2 aLv = td_ch_fetch_l(ref_l, p, cHalfActive);
    vec4 cMH = td_ch_unpack_mh(texelFetch(cur_mh, p, 0));
    vec4 aMH = td_ch_unpack_mh(texelFetch(ref_mh, p, 0));
#if defined(TD_CH_HALF_L) && TD_CH_HALF_L
    cMH.xy = cMH.xy - cLv;
    aMH.xy = aMH.xy - aLv;
#endif
    cM = (u_coarse_only > 0.5) ? 0.0 : cMH.x;
    aM = (u_coarse_only > 0.5) ? 0.0 : aMH.x;
    cL = cLv.x;
    aL = aLv.x;
    return true;
}

void td_av_reduce(int tid)
{
    memoryBarrierShared();
    barrier();
    for (int s = 32; s > 0; s >>= 1)
    {
        if (tid < s)
        {
            td_av_s0[tid] += td_av_s0[tid + s];
            td_av_n[tid] += td_av_n[tid + s];
        }
        memoryBarrierShared();
        barrier();
    }
}
)GLSL";

		extern const char* const kPassChromaAnchorVeto = R"GLSL(
ivec2 cell = ivec2(gl_WorkGroupID.xy);
int tid = int(gl_LocalInvocationID.y) * 8 + int(gl_LocalInvocationID.x);
int anchorChK = int(round(u_anchor_k));
int mgAnchorK = int(round(u_mg_anchor_k));
ivec2 gp = ivec2(mgAnchorK * TD_CW + cell.x, cell.y);
vec4 mg = texelFetch(motion_gate_src, gp, 0);
bool gateOpen = (mg.x > 0.0) || (mg.y > 0.0);
ivec4 cAct = ivec4(int(round(u_cax0)), int(round(u_cay0)), int(round(u_cax1)), int(round(u_cay1)));
// Same pixel range as the CPU veto in TdV2Chroma.cpp (not the exact-siting set C2A uses).
int x0 = max(cAct.x, (cell.x * TD_CELL_PX) / TD_CSUB_X);
int x1 = min(cAct.z, ((cell.x + 1) * TD_CELL_PX + TD_CSUB_X - 1) / TD_CSUB_X);
int y0 = max(cAct.y, (cell.y * TD_CELL_PX) / TD_CSUB_Y);
int y1 = min(cAct.w, ((cell.y + 1) * TD_CELL_PX + TD_CSUB_Y - 1) / TD_CSUB_Y);
int rowW = max(1, x1 - x0);
int nPx = gateOpen ? (max(0, x1 - x0) * max(0, y1 - y0)) : 0;
float cM, aM, cL, aL;

vec4 acc = vec4(0.0);
float cnt = 0.0;
for (int i = tid; i < nPx; i += 64)
{
    if (td_av_fetch(ivec2(x0 + (i % rowW), y0 + (i / rowW)), cM, aM, cL, aL))
    {
        acc += vec4(cM, aM, cL, aL);
        cnt += 1.0;
    }
}
td_av_s0[tid] = acc;
td_av_n[tid] = cnt;
td_av_reduce(tid);
float n = td_av_n[0];
vec4 sums = td_av_s0[0];
memoryBarrierShared();
barrier();
float invN = 1.0 / max(n, 1.0);
float muCM = sums.x * invN;
float muAM = sums.y * invN;
vec4 acc2 = vec4(0.0);
for (int i = tid; i < nPx; i += 64)
{
    if (td_av_fetch(ivec2(x0 + (i % rowW), y0 + (i / rowW)), cM, aM, cL, aL))
    {
        float dc = cM - muCM;
        float da = aM - muAM;
        acc2 += vec4(dc * dc, da * da, dc * da, 0.0);
    }
}
td_av_s0[tid] = acc2;
td_av_n[tid] = 0.0;
td_av_reduce(tid);
if (tid != 0)
    return;
bool ok = false;
if (gateOpen)
{
    ok = (n > 0.5);
    if (ok)
    {
        vec4 r = td_av_s0[0] * invN;
        if (r.x > u_mid_floor && r.y > u_mid_floor)
        {
            float ncc = r.z / sqrt(r.x * r.y);
            float nEff = max(1.0, n / u_corr_area);
            float nccMin = min(u_ncc_cap, u_ncc_gamma / sqrt(nEff));
            if (td_is_bad(ncc) || ncc < nccMin)
                ok = false;
        }
        float rawSc = (u_cell_prior_has_step_scale > 0.5) ? texelFetch(cell_prior, cell, 0).z : 1.0;
        float stepSc = (td_is_bad(rawSc) || !(rawSc > 0.0)) ? 1.0 : clamp(rawSc, u_step_scale_min, u_step_scale_max);
        float nEffL = max(1.0, n / 39.269908169872416);
        float cLim = (u_enable_asym_blind_c > 0.5)
            ? (u_limit_kappa * sqrt(max(u_step_noise_var * stepSc * stepSc, u_quant_var) / nEffL))
            : (u_limit_kappa * sqrt(max(u_step_noise_var * stepSc * stepSc, u_quant_var) * u_gain_low));
        if (abs((sums.w - sums.z) * invN) > cLim)
            ok = false;
    }
}
// Write all 3 motion-gate slots to write-only motion_gate_dst (zero READWRITE UAV on RGBA32F for D3D11/WARP),
// remapping each slot s through u_mg_slot{0,1,2} when copying from luma's motion_gate texture.
int mgSlots[3] = int[3](int(round(u_mg_slot0)), int(round(u_mg_slot1)), int(round(u_mg_slot2)));
for (int s = 0; s < 3; ++s)
{
    ivec2 dstP = ivec2(s * TD_CW + cell.x, cell.y);
    int srcS = clamp(mgSlots[s], 0, 2);
    ivec2 srcP = ivec2(srcS * TD_CW + cell.x, cell.y);
    vec4 v = (s == anchorChK)
        ? ((gateOpen && !ok) ? vec4(0.0, 0.0, mg.z, 0.0) : mg)
        : texelFetch(motion_gate_src, srcP, 0);
    imageStore(motion_gate_dst, dstP, v);
}
imageStore(veto_flag, cell, vec4((gateOpen && !ok) ? 1.0 : 0.0, 0.0, 0.0, 0.0));
)GLSL";

		// P-TD2 D1: single-workgroup reduction of veto_flag.x into counter_summary texel (2,0).x (texels 0,1 belong to the C5 summary).
		extern const char* const kPassChromaAnchorVetoCountHeader = R"GLSL(
shared float td_avc[256];
)GLSL";

		extern const char* const kPassChromaAnchorVetoCount = R"GLSL(
int tid = int(gl_LocalInvocationID.y) * 16 + int(gl_LocalInvocationID.x);
int totalCells = TD_CW * TD_CH;
float a = 0.0;
for (int idx = tid; idx < totalCells; idx += 256)
    a += (texelFetch(veto_flag, ivec2(idx % TD_CW, idx / TD_CW), 0).x > 0.5) ? 1.0 : 0.0;
td_avc[tid] = a;
memoryBarrierShared();
barrier();
for (int s = 128; s > 0; s >>= 1)
{
    if (tid < s)
        td_avc[tid] += td_avc[tid + s];
    memoryBarrierShared();
    barrier();
}
if (tid == 0)
    imageStore(counter_summary, ivec2(2, 0), vec4(td_avc[0], 0.0, 0.0, 0.0));
)GLSL";

		// ---- Pillar-2 Speedup #2 + BLOCKER-2: 100% GPU-Resident 32-Slot Chroma Rolling-Median A2ePriorHistory ----
		// Dispatch: 1x1x1 WG of 12 threads (tid 0..11 -> chIdx = tid / 6, sub = tid % 6, b = sub / 2, ac = sub & 1).
		// Mirrors CPU A2ePriorHistory::ApplyCapAndRecord 1:1 (role-isolated >=2 cap, post-cap write, monotonic time pruning,
		// frozen-history retention across long fades) while preserving savedUnsplitG in (0, chIdx).w!
		extern const char* const kPassChromaEbHistoryUpdate = R"GLSL(
int tid = int(gl_LocalInvocationID.x);
int histSlots = int(round(u_eb_hist_slots));
if (tid >= histSlots)
    return;
int refSlot = tid / 12;
int rem12 = tid % 12;
int chIdx = rem12 / 6;
int sub = rem12 % 6;
int b = sub / 2;
int ac = sub & 1;
int ebBaseX = refSlot * 6;
int row = tid;
bool resetCut = (u_reset_cut > 0.5);
bool freezeHist = (u_freeze_hist > 0.5);
float nowSec = u_elapsed_sec;
float horizonSec = u_horizon_sec;
int curRole = int(round(u_frame_role));
int writeSlot = int(round(u_write_slot)) & 31;

vec4 rawSelf = texelFetch(eb_prior_in, ivec2(ebBaseX + b * 2 + ac, chIdx), 0);
vec4 rawOther = texelFetch(eb_prior_in, ivec2(ebBaseX + b * 2 + (1 - ac), chIdx), 0);
float savedUnsplitG = (refSlot == 0 && b == 0 && ac == 0) ? rawSelf.w : 0.0;
bool rawSelfValid = (rawSelf.z > 0.5) && !td_is_bad(rawSelf.x) && (rawSelf.x >= 0.0);
bool rawOtherValid = (rawOther.z > 0.5) && !td_is_bad(rawOther.x) && (rawOther.x >= 0.0);
float candU = rawSelfValid ? rawSelf.x : (rawOtherValid ? rawOther.x : 0.0);
float candTau = (rawSelf.z >= 1.5 && !td_is_bad(rawSelf.y) && rawSelf.y > 0.0)
    ? rawSelf.y : ((rawOther.z >= 1.5 && !td_is_bad(rawOther.y) && rawOther.y > 0.0) ? rawOther.y : 0.0);
bool candValid = rawSelfValid || rawOtherValid;

vec4 ringEntries[32];
float capVals[32];
int nCap = 0;
float sameVals[32];
int nSame = 0;
float anyVals[32];
int nAny = 0;
bool hasFrozen = false;
float bestFrozenT = -1e30;
float lastFrozenU = 0.0;

for (int i = 0; i < 32; ++i)
{
    vec4 e = resetCut ? vec4(0.0) : texelFetch(eb_hist_in, ivec2(i, row), 0);
    bool timeOk = freezeHist || ((nowSec >= e.y) && ((nowSec - e.y) <= horizonSec));
    bool ok = !resetCut && (e.w > 0.5) && !td_is_bad(e.x) && !td_is_bad(e.y) && timeOk;
    ringEntries[i] = ok ? e : vec4(0.0);
    if (ok)
    {
        int eRole = int(round(e.z));
        anyVals[nAny] = e.x;
        nAny += 1;
        if (curRole > 0 && eRole == curRole)
        {
            sameVals[nSame] = e.x;
            nSame += 1;
        }
        if (curRole == 0 || eRole == 0 || eRole == curRole)
        {
            capVals[nCap] = e.x;
            nCap += 1;
        }
        if (!hasFrozen || e.y >= bestFrozenT)
        {
            hasFrozen = true;
            bestFrozenT = e.y;
            lastFrozenU = e.x;
        }
    }
}

float outU = candU;
float outTau = candTau;
bool outOk = candValid;

// HIGH-B: The loop above already cleared ringEntries[0..31] and zeroed nCap/nSame/nAny/hasFrozen when resetCut is true,
// so Frame 1 post-start/post-cut runs normally (nCap == 0 -> no stale cap) and records its valid outU into writeSlot!
if (freezeHist)
{
    if (!candValid && hasFrozen)
    {
        outU = lastFrozenU;
        outTau = 0.0;
        outOk = true;
    }
    else if (candValid && hasFrozen && lastFrozenU > TD_NUM_FLOOR && outU > u_cap_factor * lastFrozenU)
    {
        outU = u_cap_factor * lastFrozenU;
    }
}
else if (!candValid)
{
    int nHold = (nSame > 0) ? nSame : nAny;
    if (nHold > 0)
    {
        float work[32];
        for (int i = 0; i < nHold; ++i)
            work[i] = (nSame > 0) ? sameVals[i] : anyVals[i];
        for (int i = 1; i < nHold; ++i)
        {
            float key = work[i];
            int j = i - 1;
            while (j >= 0 && work[j] > key)
            {
                work[j + 1] = work[j];
                j -= 1;
            }
            work[j + 1] = key;
        }
        int mid = nHold / 2;
        outU = ((nHold & 1) != 0) ? work[mid] : (0.5 * (work[mid - 1] + work[mid]));
        outTau = 0.0;
        outOk = true;
    }
}
else
{
    if (nCap >= 2)
    {
        float work[32];
        for (int i = 0; i < nCap; ++i)
            work[i] = capVals[i];
        for (int i = 1; i < nCap; ++i)
        {
            float key = work[i];
            int j = i - 1;
            while (j >= 0 && work[j] > key)
            {
                work[j + 1] = work[j];
                j -= 1;
            }
            work[j + 1] = key;
        }
        int mid = nCap / 2;
        float medCap = ((nCap & 1) != 0) ? work[mid] : (0.5 * (work[mid - 1] + work[mid]));
        if (medCap > TD_NUM_FLOOR && outU > u_cap_factor * medCap)
            outU = u_cap_factor * medCap;
    }
    // Record POST-CAP outU (matches CPU A2ePriorHistory::ApplyCapAndRecord line 838!).
    ringEntries[writeSlot] = vec4(max(0.0, outU), nowSec, float(curRole), 1.0);
}

for (int i = 0; i < 32; ++i)
    imageStore(eb_hist_out, ivec2(i, row), ringEntries[i]);

float outCnt = outOk ? max(1.0, rawSelf.z) : 0.0;
imageStore(eb_prior_out, ivec2(ebBaseX + b * 2 + ac, chIdx), vec4(outOk ? max(0.0, outU) : 0.0, outOk ? max(0.0, outTau) : 0.0, outCnt, savedUnsplitG));
)GLSL";

	} // namespace ChromaShaders

	namespace ChromaGpuDetail
	{
		std::vector<VpSkeleton::ArenaRequest> BuildChromaArenaRequests(
			int lumaW, int lumaH, ChromaSubsampling codedSubsampling, int cellPx,
			bool includeReduceScratch)
		{
			std::vector<VpSkeleton::ArenaRequest> reqs;
			if (lumaW <= 0 || lumaH <= 0)
				return reqs;
			const int effCellPx = cellPx > 0 ? cellPx : kCanonicalBlockPx;
			const int cW = ChromaDetail::SubsampledDim(lumaW, SubsampleX(codedSubsampling));
			const int cH = ChromaDetail::SubsampledDim(lumaH, SubsampleY(codedSubsampling));
			const uint32_t ucw = static_cast<uint32_t>((lumaW + effCellPx - 1) / effCellPx);
			const uint32_t uch = static_cast<uint32_t>((lumaH + effCellPx - 1) / effCellPx);
			const uint32_t ucW = static_cast<uint32_t>(cW);
			const uint32_t ucH = static_cast<uint32_t>(cH);

			auto pushReq = [&](uint32_t rw, uint32_t rh, VpSkeleton::TexFormat fmt, uint8_t count)
			{
				VpSkeleton::ArenaRequest r;
				r.scope = kChromaArenaScope;
				r.owner = kChromaArenaOwner;
				r.tier = VpSkeleton::Tier::T1;
				r.shape = VpSkeleton::TexShape{ rw, rh, fmt };
				r.count = count;
				reqs.push_back(r);
			};

			// Coded-grid RG32F (6 native YUV, or 9 when reduction scratch is needed):
			//   core (6): curL, refL[0..2], warpedUv, codedDeltaRaw
			//   optional reduce (3): reducedRec, reducedClean, reducedRef (TD-AUDIT-L2: -47..190 MiB on native YUV!)
			pushReq(ucW, ucH, VpSkeleton::TexFormat::RG32F, includeReduceScratch ? 9u : 6u);
			// Coded-grid RGBA32F (6): curMH, refMH[0..2], bandTmpCb, bandTmpCr
			pushReq(ucW, ucH, VpSkeleton::TexFormat::RGBA32F, 6);
			// Coded-grid R16 (2): refFlags[0..1]
			pushReq(ucW, ucH, VpSkeleton::TexFormat::R16, 2);
			// Cell-grid 3*cw x ch RGBA32F (5): motionGate, cellWeightsCb, cellWeightsCr, cellDiagCb, cellDiagCr
			pushReq(3u * ucw, uch, VpSkeleton::TexFormat::RGBA32F, 5);
			// Cell-grid 3*cw x 3*ch RGBA32F (2): cellStatsCb, cellStatsCr
			pushReq(3u * ucw, 3u * uch, VpSkeleton::TexFormat::RGBA32F, 2);
			// Cell-grid cw x ch RG32F (1): warpDiag
			pushReq(ucw, uch, VpSkeleton::TexFormat::RG32F, 1);
			// Cell-grid cw x ch RGBA32F (3): cellOwnGrain (sumCb2, sumCr2, nAct, 0), cellDiagFlags, guardCell
			pushReq(ucw, uch, VpSkeleton::TexFormat::RGBA32F, 3);
			return reqs;
		}

		std::vector<VpSkeleton::ArenaRequest> BuildUnidentifiedAgnosticArenaRequests(
			int lumaW, int lumaH, int cellPx)
		{
			std::vector<VpSkeleton::ArenaRequest> reqs;
			if (lumaW <= 0 || lumaH <= 0)
				return reqs;
			const int effCellPx = cellPx > 0 ? cellPx : kCanonicalBlockPx;
			const uint32_t ucw = static_cast<uint32_t>((lumaW + effCellPx - 1) / effCellPx);
			const uint32_t uch = static_cast<uint32_t>((lumaH + effCellPx - 1) / effCellPx);

			auto pushReq = [&](uint32_t rw, uint32_t rh, VpSkeleton::TexFormat fmt, uint8_t count)
			{
				VpSkeleton::ArenaRequest r;
				r.scope = kChromaArenaScope;
				r.owner = kChromaArenaOwner;
				r.tier = VpSkeleton::Tier::T1;
				r.shape = VpSkeleton::TexShape{ rw, rh, fmt };
				r.count = count;
				reqs.push_back(r);
			};

			// Deduplicate identical (cW, cH) dims (e.g. lumaW == 1 or lumaH == 1) using max(rgCount) so PlanArena
			// never double-counts mutually exclusive coded-grid pools.
			struct CodedGridSpec { uint32_t w; uint32_t h; uint8_t rgCount; };
			CodedGridSpec specs[3] = {};
			int specCount = 0;
			const ChromaSubsampling kSubs[3] = {
				ChromaSubsampling::Yuv420,
				ChromaSubsampling::Yuv422,
				ChromaSubsampling::Yuv444
			};
			const uint8_t kRgCounts[3] = { 6u, 6u, 9u };
			for (int i = 0; i < 3; ++i)
			{
				const uint32_t rw = static_cast<uint32_t>(ChromaDetail::SubsampledDim(lumaW, SubsampleX(kSubs[i])));
				const uint32_t rh = static_cast<uint32_t>(ChromaDetail::SubsampledDim(lumaH, SubsampleY(kSubs[i])));
				bool merged = false;
				for (int j = 0; j < specCount; ++j)
				{
					if (specs[j].w == rw && specs[j].h == rh)
					{
						if (kRgCounts[i] > specs[j].rgCount)
							specs[j].rgCount = kRgCounts[i];
						merged = true;
						break;
					}
				}
				if (!merged)
					specs[specCount++] = CodedGridSpec{ rw, rh, kRgCounts[i] };
			}

			for (int i = 0; i < specCount; ++i)
			{
				pushReq(specs[i].w, specs[i].h, VpSkeleton::TexFormat::RG32F, specs[i].rgCount);
				pushReq(specs[i].w, specs[i].h, VpSkeleton::TexFormat::RGBA32F, 6u);
				pushReq(specs[i].w, specs[i].h, VpSkeleton::TexFormat::R16, 2u);
			}

			// Single shared cell-grid set (identical across all delivered formats).
			pushReq(3u * ucw, uch, VpSkeleton::TexFormat::RGBA32F, 5u);
			pushReq(3u * ucw, 3u * uch, VpSkeleton::TexFormat::RGBA32F, 2u);
			pushReq(ucw, uch, VpSkeleton::TexFormat::RG32F, 1u);
			pushReq(ucw, uch, VpSkeleton::TexFormat::RGBA32F, 3u);
			return reqs;
		}

		std::vector<VpSkeleton::ArenaRequest> BuildChromaArenaRequestsForConfig(
			int lumaW, int lumaH, ChromaSubsampling codedSubsampling, const Config& cfg,
			bool includeReduceScratch, bool coarseOnly,
			bool allowNorm16L, bool allowNorm16Mh)
		{
			std::vector<VpSkeleton::ArenaRequest> reqs;
			if (lumaW <= 0 || lumaH <= 0)
				return reqs;
			const int effCellPx = cfg.cellPx > 0 ? cfg.cellPx : kCanonicalBlockPx;
			const int cW = ChromaDetail::SubsampledDim(lumaW, SubsampleX(codedSubsampling));
			const int cH = ChromaDetail::SubsampledDim(lumaH, SubsampleY(codedSubsampling));
			const int cHalfW = (cW + 1) / 2;
			const int cHalfH = (cH + 1) / 2;
			const uint32_t ucw = static_cast<uint32_t>((lumaW + effCellPx - 1) / effCellPx);
			const uint32_t uch = static_cast<uint32_t>((lumaH + effCellPx - 1) / effCellPx);
			const uint32_t ucW = static_cast<uint32_t>(cW);
			const uint32_t ucH = static_cast<uint32_t>(cH);
			const uint32_t ucHalfW = static_cast<uint32_t>(cHalfW);
			const uint32_t ucHalfH = static_cast<uint32_t>(cHalfH);

			const bool halfChromaL = (!coarseOnly && cfg.preset == Preset::RealTime && cfg.enableHalfResChromaL);
			const bool norm16L = (!coarseOnly && ShouldUseNorm16Bands(cfg) && allowNorm16L);
			const bool norm16Mh = (norm16L && allowNorm16Mh);
			const VpSkeleton::TexFormat lFmt = norm16L ? VpSkeleton::TexFormat::RG16 : VpSkeleton::TexFormat::RG32F;
			const VpSkeleton::TexFormat mhFmt = norm16Mh ? VpSkeleton::TexFormat::RGBA16 : VpSkeleton::TexFormat::RGBA32F;

			auto pushOrMergeReq = [&](uint32_t rw, uint32_t rh, VpSkeleton::TexFormat fmt, uint8_t count)
			{
				const VpSkeleton::TexShape sh{ rw, rh, fmt };
				for (VpSkeleton::ArenaRequest& ex : reqs)
				{
					if (ex.shape == sh)
					{
						ex.count = static_cast<uint8_t>(ex.count + count);
						return;
					}
				}
				VpSkeleton::ArenaRequest r;
				r.scope = kChromaArenaScope;
				r.owner = kChromaArenaOwner;
				r.tier = VpSkeleton::Tier::T1;
				r.shape = sh;
				r.count = count;
				reqs.push_back(r);
			};

			// Full coded-grid RG32F: warpedUv, codedDeltaRaw (+ optional 3 reduce scratch)
			pushOrMergeReq(ucW, ucH, VpSkeleton::TexFormat::RG32F, includeReduceScratch ? 5u : 2u);
			// Chroma L bands: curL, refL[0..2] (+ halfAreaTmp when halfChromaL)
			if (halfChromaL)
				pushOrMergeReq(ucHalfW, ucHalfH, lFmt, 5u);
			else
				pushOrMergeReq(ucW, ucH, lFmt, 4u);
			// Coded-grid MH + bandTmpCb (5): RGBA16 UNORM when SC-06 norm16 is active (50% less VRAM & BW!), else RGBA32F.
			pushOrMergeReq(ucW, ucH, mhFmt, 5u);
			// Coded-grid R16 (2): refFlags[0..1]
			pushOrMergeReq(ucW, ucH, VpSkeleton::TexFormat::R16, 2u);
			// Cell-grid 3*cw x ch RGBA32F (5): motionGate, weightsCb, weightsCr, diagCb, diagCr
			pushOrMergeReq(3u * ucw, uch, VpSkeleton::TexFormat::RGBA32F, 5u);
			// Cell-grid 3*cw x 3*ch RGBA32F (2): statsCb, statsCr
			pushOrMergeReq(3u * ucw, 3u * uch, VpSkeleton::TexFormat::RGBA32F, 2u);
			// Cell-grid cw x ch RG32F (1): warpDiag
			pushOrMergeReq(ucw, uch, VpSkeleton::TexFormat::RG32F, 1u);
			// Cell-grid cw x ch RGBA32F (3): ownGrain, diagFlags, guardCell
			pushOrMergeReq(ucw, uch, VpSkeleton::TexFormat::RGBA32F, 3u);
			return reqs;
		}

	} // namespace ChromaGpuDetail

	namespace
	{
		struct ChromaStaticPhysics
		{
			BandWhiteNoiseGains gains;
			double midPeak = 0.0;
			double a2PeakMidSq = 0.0;
			double gainMD3 = 0.0;
			double fSharp = 0.0;
			double fDefocus = 0.0;
			double fShiftDelta = 0.0;
			double pixelBoundSigma = 0.0;
			int rBase = 0;
			int rFine = 0;
			int rChHBase = 0;
		};

		const ChromaStaticPhysics& GetChromaStaticPhysics()
		{
			static const ChromaStaticPhysics phys = []() -> ChromaStaticPhysics {
				ChromaStaticPhysics p{};
				p.gains = ComputeBandWhiteNoiseGains();
				const double s1Sq = VpUnit::BandFromBase::kSigmaFine * VpUnit::BandFromBase::kSigmaFine;
				const double s2Sq = VpUnit::BandFromBase::kSigmaBase * VpUnit::BandFromBase::kSigmaBase;
				const double wStarSq = (2.0 * std::log(VpUnit::BandFromBase::kSigmaBase / VpUnit::BandFromBase::kSigmaFine)) / (s2Sq - s1Sq);
				p.midPeak = std::exp(-(s1Sq * wStarSq) / 2.0) - std::exp(-(s2Sq * wStarSq) / 2.0);
				p.a2PeakMidSq = p.midPeak * p.midPeak;
				p.gainMD3 = p.gains.mid + p.gains.d3;
				p.fSharp = AnalyticalEdgeFocusRatio(0.0);
				p.fDefocus = AnalyticalEdgeFocusRatio(VpUnit::BandFromBase::kSigmaBase);
				p.fShiftDelta = p.fSharp - p.fDefocus;
				p.pixelBoundSigma = std::sqrt(kHuberKneeSq);
				p.rBase = VpUnit::BandFromBase::BandRadius(VpUnit::BandFromBase::kSigmaBase);
				p.rFine = VpUnit::BandFromBase::BandRadius(VpUnit::BandFromBase::kSigmaFine);
				const double hsChBase = VpUnit::BandFromBase::HalfSigma(VpUnit::BandFromBase::kSigmaBase);
				p.rChHBase = VpUnit::BandFromBase::Radius(hsChBase, 3.0, true, 0.0);
				return p;
			}();
			return phys;
		}

		bool ClearChromaTexZeroRgba32(pl_gpu gpu, pl_tex tex, const float* fallbackZeros)
		{
			if (!gpu || !tex)
				return false;
			if (tex->params.blit_dst)
			{
				const float zero4[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
				pl_tex_clear(gpu, tex, zero4);
				return true;
			}
			return Detail::UploadFloats(gpu, tex, fallbackZeros);
		}
	} // namespace

	void TdV2ChromaGpuEngine::Reset()
	{
		a2eHistoryCb_.Reset();
		a2eHistoryCr_.Reset();
		for (auto& h : a2eHistoryCbPerRef_)
			h.Reset();
		for (auto& h : a2eHistoryCrPerRef_)
			h.Reset();
		hasChromaAnchor_ = false;
		chromaAnchorSourceTex_ = nullptr;
		chromaAnchorSeq_ = 0;
		hasChromaAnchorSeq_ = false;
		chromaAnchorW_ = 0;
		chromaAnchorH_ = 0;
		chromaAnchorAge_ = 0;
		chElapsedSec_ = 0.0;
		chEbHistSlot_ = 0;
		chEbHistWriteIdx_ = 0;
		chEbHistResetPending_ = true;
	}

	void TdV2ChromaGpuEngine::Release(pl_gpu gpu)
	{
		Reset();
		chromaEarlyHeaderCache_.Clear();
		chromaCoreHeaderCache_.Clear();
		std::vector<float>().swap(scratchMotVecBuf_);
		std::vector<float>().swap(scratchMotMetaBuf_);
		std::vector<float>().swap(scratchFloatBuf_);
		std::vector<float>().swap(scratchDiagBuf_);
		std::vector<float>().swap(scratchGuardBuf_);
		std::vector<float>().swap(scratchWarpBuf_);
		const bool sameGpu = (gpu != nullptr) && (ownerGpu_ == nullptr || ownerGpu_ == gpu);
		if (sameGpu)
		{
			DestroyPrivateScratch(gpu);
			for (pl_tex* t : {
				&inRecUvTex_, &inRecRgbTex_, &inCleanUvTex_, &inRefUvTex_, &chromaAnchorUvTex_,
				&inMotionVecTex_, &inMotionMetaTex_, &inCellPriorTex_, &inFaceMaskTex_, &inFastObjectMaskTex_,
				&outCodedDeltaTex_, &outDelivUvTex_, &outDelivRgbTex_, &outDelivDeltaTex_,
				&outDiagFlagsTex_, &outGuardCellTex_, &outWarpDiagTex_, &chCounterSummaryTex_, &ebPriorTex_, &ebPriorRawTex_,
				&chEbHistTex_[0], &chEbHistTex_[1], &ebScratchTex_, &chProjIrTex_, &chRefEnergyTex_, &inLumaCellWeightsTex_,
				&chFocusMapTex_, &inLumaFocusMapTex_, &inP11FocusTex_ })
			{
				if (*t != nullptr)
					pl_tex_destroy(gpu, t);
			}
			paramSsboPool_.Destroy(gpu);
		}
		else
		{
			for (pl_tex* t : {
				&privCurL_, &privRefL_[0], &privRefL_[1], &privRefL_[2], &privHalfAreaTmp_,
				&privWarpedUv_, &privCodedDeltaRaw_, &privReducedRec_, &privReducedClean_, &privReducedRef_,
				&privCurMH_, &privRefMH_[0], &privRefMH_[1], &privRefMH_[2], &privBandTmpCb_,
				&privRefFlags_[0], &privRefFlags_[1],
				&privMotionGate_, &privWeightsCb_, &privWeightsCr_, &privDiagCb_, &privDiagCr_,
				&privStatsCb_, &privStatsCr_, &privOwnGrain_, &privWarpDiag_, &privDiagFlags_, &privGuardCell_,
				&inRecUvTex_, &inRecRgbTex_, &inCleanUvTex_, &inRefUvTex_, &chromaAnchorUvTex_,
				&inMotionVecTex_, &inMotionMetaTex_, &inCellPriorTex_, &inFaceMaskTex_, &inFastObjectMaskTex_,
				&outCodedDeltaTex_, &outDelivUvTex_, &outDelivRgbTex_, &outDelivDeltaTex_,
				&outDiagFlagsTex_, &outGuardCellTex_, &outWarpDiagTex_, &chCounterSummaryTex_, &ebPriorTex_, &ebPriorRawTex_,
				&chEbHistTex_[0], &chEbHistTex_[1], &ebScratchTex_, &chProjIrTex_, &chRefEnergyTex_, &inLumaCellWeightsTex_,
				&chFocusMapTex_, &inLumaFocusMapTex_, &inP11FocusTex_ })
			{
				*t = nullptr;
			}
			paramSsboPool_.Forget();
		}
		ownerGpu_ = nullptr;
		renderKeyArmed_ = false;
		armedRenderKey_ = UINT64_MAX;
	}

	uint64_t TdV2ChromaGpuEngine::AllocatedPersistentVramBytes() const
	{
		uint64_t total = 0;
		for (pl_tex t : {
			inRecUvTex_, inRecRgbTex_, inCleanUvTex_, inRefUvTex_, chromaAnchorUvTex_,
			inMotionVecTex_, inMotionMetaTex_, inCellPriorTex_, inFaceMaskTex_, inFastObjectMaskTex_,
			outCodedDeltaTex_, outDelivUvTex_, outDelivRgbTex_, outDelivDeltaTex_,
			outDiagFlagsTex_, outGuardCellTex_, outWarpDiagTex_, chCounterSummaryTex_, ebPriorTex_, ebPriorRawTex_,
			chEbHistTex_[0], chEbHistTex_[1], ebScratchTex_, chProjIrTex_, chRefEnergyTex_, inLumaCellWeightsTex_,
			chFocusMapTex_, inLumaFocusMapTex_, inP11FocusTex_ })
		{
			total += VpSkeleton::TexBytesOf(t);
		}
		return total;
	}

	bool TdV2ChromaGpuEngine::HasReleasableGpuResources() const
	{
		if (AllocatedPersistentVramBytes() > 0u || paramSsboPool_.AnyAllocated())
			return true;
		for (pl_tex t : {
			privCurL_, privRefL_[0], privRefL_[1], privRefL_[2], privHalfAreaTmp_,
			privWarpedUv_, privCodedDeltaRaw_, privReducedRec_, privReducedClean_, privReducedRef_,
			privCurMH_, privRefMH_[0], privRefMH_[1], privRefMH_[2], privBandTmpCb_,
			privRefFlags_[0], privRefFlags_[1],
			privMotionGate_, privWeightsCb_, privWeightsCr_, privDiagCb_, privDiagCr_,
			privStatsCb_, privStatsCr_, privOwnGrain_, privWarpDiag_, privDiagFlags_, privGuardCell_ })
		{
			if (t != nullptr)
				return true;
		}
		return false;
	}

	uint64_t TdV2ChromaGpuEngine::EstimatedPersistentVramBytes(
		int lumaW, int lumaH, ChromaSubsampling codedSubsampling, DeliveredChromaFormat deliveredFormat,
		const Config& cfg,
		bool includeCpuStaging,
		bool includeDiagnosticReadback,
		ChromaGridStatus gridStatus,
		bool includeFastObjectMask)
	{
		if (lumaW <= 0 || lumaH <= 0)
			return 0;
		const int effCellPx = cfg.cellPx > 0 ? cfg.cellPx : kCanonicalBlockPx;
		const ChromaSubsampling delivSub = DeliveredSubsampling(deliveredFormat);
		const bool coarseOnly = (gridStatus == ChromaGridStatus::Unidentified);
		const ChromaSubsampling effCodedSub = coarseOnly ? delivSub : codedSubsampling;
		const uint64_t cW = static_cast<uint64_t>(ChromaDetail::SubsampledDim(lumaW, SubsampleX(effCodedSub)));
		const uint64_t cH = static_cast<uint64_t>(ChromaDetail::SubsampledDim(lumaH, SubsampleY(effCodedSub)));
		const uint64_t dW = static_cast<uint64_t>(ChromaDetail::SubsampledDim(lumaW, SubsampleX(delivSub)));
		const uint64_t dH = static_cast<uint64_t>(ChromaDetail::SubsampledDim(lumaH, SubsampleY(delivSub)));
		const uint64_t cw = static_cast<uint64_t>((lumaW + effCellPx - 1) / effCellPx);
		const uint64_t ch = static_cast<uint64_t>((lumaH + effCellPx - 1) / effCellPx);
		const uint64_t cPx = cW * cH;
		const uint64_t dPx = dW * dH;
		const uint64_t cells = cw * ch;

		const uint64_t bR32 = VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::R32F);
		const uint64_t bRG32 = VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RG32F);
		const uint64_t bRGBA32 = VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RGBA32F);

		uint64_t total = 0;
		const bool leanSkipC2 = (!coarseOnly && cfg.chromaReuseLumaWeights && cfg.enableLeanChromaLumaReuse);
		if (!leanSkipC2)
		{
			const uint64_t ebRefMul = cfg.enableAsymmetricBlindC ? static_cast<uint64_t>(kMaxChromaGpuRefs) : 1u;
			total += (6u * ebRefMul * 2u) * bRGBA32;                // ebPriorTex_
			total += (3u * cw * 2u * ebRefMul * ch) * bRGBA32;      // ebScratchTex_
			total += (2u * cw * 2u * ch) * bRGBA32;                 // chProjIrTex_
			total += (2u * cw * 2u * ch) * bRGBA32;                 // chRefEnergyTex_ (Pass 4 H4 Parseval deficit)
			if (!includeDiagnosticReadback && cfg.preset == Preset::RealTime)
			{
				total += (6u * ebRefMul * 2u) * bRGBA32;            // ebPriorRawTex_
				total += (2u * 32u * 12u * ebRefMul) * bRGBA32;     // chEbHistTex_[0..1]
			}
		}
		if (cfg.enableDpbDetailBankV2 && cfg.enableAnchoredCarry)
			total += cPx * bRG32;                        // chromaAnchorUvTex_
		if (cfg.enableFocusMapBokehGate)
			total += cells * bRGBA32;                    // chFocusMapTex_ (cw x ch RGBA32F)
		if (includeDiagnosticReadback)
			total += cells * (bRG32 + 2u * bRGBA32);     // outWarpDiagTex_, outDiagFlagsTex_, outGuardCellTex_
		if (includeDiagnosticReadback || cfg.enableGpuCounterSummary)
			total += static_cast<uint64_t>(kChCounterTexW) * bRGBA32; // chCounterSummaryTex_ (texel 2 = P-TD2 D1 veto count)
		if (includeCpuStaging)
		{
			const bool isRgb = (deliveredFormat == DeliveredChromaFormat::Rgb444);
			total += (3u * cells) * (2u * bRGBA32);      // inMotionVecTex_, inMotionMetaTex_
			total += cells * (bRGBA32 + bR32);           // inCellPriorTex_, inFaceMaskTex_
			if (cfg.enableFocusMapBokehGate)
				total += cells * (bRGBA32 + bR32);       // inLumaFocusMapTex_, inP11FocusTex_
			if (includeFastObjectMask)
				total += cells * bR32;                   // inFastObjectMaskTex_ (B3: lazily allocated)
			total += dPx * (isRgb ? bRGBA32 : bRG32);    // inRecRgbTex_ or inRecUvTex_
			total += dPx * bRG32;                        // inCleanUvTex_
			total += cPx * bRG32;                        // outCodedDeltaTex_
			total += dPx * (bRGBA32 + bRG32);            // outDelivUvTex_/outDelivRgbTex_, outDelivDeltaTex_
			if (cfg.chromaReuseLumaWeights)
				total += (3u * cells) * bRGBA32;         // inLumaCellWeightsTex_
		}
		return total;
	}

	std::vector<VpSkeleton::ArenaRequest> TdV2ChromaGpuEngine::ArenaRequests(
		pl_gpu gpu, int lumaW, int lumaH, ChromaSubsampling codedSubsampling, int cellPx,
		ChromaGridStatus gridStatus)
	{
		if (!gpu || lumaW <= 0 || lumaH <= 0)
			return {};
		if (!VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R16) ||
		    !VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F) ||
		    !VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F))
		{
			return {};
		}
		// OPUS-M1: When gridStatus == Unidentified and deliveredFormat is unspecified, emit the deduplicated union of
		// {Yuv420, Yuv422, Yuv444/Rgb444} coded-grid shapes (ScratchArena::Acquire matches TexShape by exact equality)
		// so arena-backed Unidentified frames of ANY delivered format never hit GpuScratchShortage.
		if (gridStatus == ChromaGridStatus::Unidentified)
			return ChromaGpuDetail::BuildUnidentifiedAgnosticArenaRequests(lumaW, lumaH, cellPx);
		return ChromaGpuDetail::BuildChromaArenaRequests(lumaW, lumaH, codedSubsampling, cellPx, true);
	}

	std::vector<VpSkeleton::ArenaRequest> TdV2ChromaGpuEngine::ArenaRequests(
		pl_gpu gpu, int lumaW, int lumaH, ChromaSubsampling codedSubsampling,
		DeliveredChromaFormat deliveredFormat, int cellPx,
		ChromaGridStatus gridStatus)
	{
		if (!gpu || lumaW <= 0 || lumaH <= 0)
			return {};
		if (!VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R16) ||
		    !VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F) ||
		    !VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F))
		{
			return {};
		}
		const ChromaSubsampling delivSub = DeliveredSubsampling(deliveredFormat);
		const ChromaSubsampling effCodedSub =
			(gridStatus == ChromaGridStatus::Unidentified) ? delivSub : codedSubsampling;
		const bool needReduce = (deliveredFormat == DeliveredChromaFormat::Rgb444) || (effCodedSub != delivSub);
		return ChromaGpuDetail::BuildChromaArenaRequests(lumaW, lumaH, effCodedSub, cellPx, needReduce);
	}

	uint64_t TdV2ChromaGpuEngine::EstimatedScratchVramBytes(
		int lumaW, int lumaH, ChromaSubsampling codedSubsampling, int cellPx,
		ChromaGridStatus gridStatus)
	{
		const std::vector<VpSkeleton::ArenaRequest> reqs =
			(gridStatus == ChromaGridStatus::Unidentified)
				? ChromaGpuDetail::BuildUnidentifiedAgnosticArenaRequests(lumaW, lumaH, cellPx)
				: ChromaGpuDetail::BuildChromaArenaRequests(lumaW, lumaH, codedSubsampling, cellPx, true);
		uint64_t total = 0;
		for (const VpSkeleton::ArenaRequest& r : reqs)
			total += VpSkeleton::ShapeBytes(r.shape) * static_cast<uint64_t>(r.count);
		return total;
	}

	uint64_t TdV2ChromaGpuEngine::EstimatedScratchVramBytesFor(
		int lumaW, int lumaH, ChromaSubsampling codedSubsampling,
		DeliveredChromaFormat deliveredFormat, int cellPx,
		ChromaGridStatus gridStatus)
	{
		const ChromaSubsampling delivSub = DeliveredSubsampling(deliveredFormat);
		const ChromaSubsampling effCodedSub =
			(gridStatus == ChromaGridStatus::Unidentified) ? delivSub : codedSubsampling;
		const bool needReduce = (deliveredFormat == DeliveredChromaFormat::Rgb444) || (effCodedSub != delivSub);
		uint64_t total = 0;
		for (const VpSkeleton::ArenaRequest& r : ChromaGpuDetail::BuildChromaArenaRequests(lumaW, lumaH, effCodedSub, cellPx, needReduce))
			total += VpSkeleton::ShapeBytes(r.shape) * static_cast<uint64_t>(r.count);
		return total;
	}

	std::vector<VpSkeleton::ArenaRequest> TdV2ChromaGpuEngine::ArenaRequestsForConfig(
		pl_gpu gpu, int lumaW, int lumaH, ChromaSubsampling codedSubsampling,
		DeliveredChromaFormat deliveredFormat, const Config& cfg,
		ChromaGridStatus gridStatus)
	{
		if (!gpu || lumaW <= 0 || lumaH <= 0)
			return {};
		if (!VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R16) ||
		    !VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F) ||
		    !VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F))
			return {};
		const ChromaSubsampling delivSub = DeliveredSubsampling(deliveredFormat);
		const bool coarseOnly = (gridStatus == ChromaGridStatus::Unidentified);
		const ChromaSubsampling effCodedSub = coarseOnly ? delivSub : codedSubsampling;
		const bool needReduce = (deliveredFormat == DeliveredChromaFormat::Rgb444) || (effCodedSub != delivSub);
		const bool allowNorm16L = (VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG16) != nullptr);
		const bool allowNorm16Mh = allowNorm16L && (VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA16) != nullptr);
		return ChromaGpuDetail::BuildChromaArenaRequestsForConfig(
			lumaW, lumaH, effCodedSub, cfg, needReduce, coarseOnly, allowNorm16L, allowNorm16Mh);
	}

	uint64_t TdV2ChromaGpuEngine::EstimatedScratchVramBytesForConfig(
		int lumaW, int lumaH, ChromaSubsampling codedSubsampling,
		DeliveredChromaFormat deliveredFormat, const Config& cfg,
		ChromaGridStatus gridStatus)
	{
		const ChromaSubsampling delivSub = DeliveredSubsampling(deliveredFormat);
		const bool coarseOnly = (gridStatus == ChromaGridStatus::Unidentified);
		const ChromaSubsampling effCodedSub = coarseOnly ? delivSub : codedSubsampling;
		const bool needReduce = (deliveredFormat == DeliveredChromaFormat::Rgb444) || (effCodedSub != delivSub);
		uint64_t total = 0;
		for (const VpSkeleton::ArenaRequest& r : ChromaGpuDetail::BuildChromaArenaRequestsForConfig(
			lumaW, lumaH, effCodedSub, cfg, needReduce, coarseOnly))
		{
			total += VpSkeleton::ShapeBytes(r.shape) * static_cast<uint64_t>(r.count);
		}
		return total;
	}

	bool TdV2ChromaGpuEngine::ProcessChromaGpu(
		pl_gpu gpu,
		pl_dispatch dispatch,
		const ChromaGpuInput& in,
		ChromaGpuOutput& out,
		VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena,
		StandInRegistry* standIns)
	{
		out.cellsW = 0;
		out.cellsH = 0;
		out.codedW = 0;
		out.codedH = 0;
		out.activeRefCount = 0;
		out.dispatchCount = 0;
		out.guardViolationCells = 0;
		out.guardUnreachableCells = 0;
		out.anchorHeldOutVetoCells = 0;
		out.focusVetoCells = 0;
		out.faceMaskedCells = 0;
		out.nonFiniteCells = 0;
		out.a2InvalidCells = 0;
		out.singularCells = 0;
		out.singleRefA2Cells = 0;
		out.motionStandInRefs = 0;
		out.borderBilinearPixels = 0;
		out.coarseBandOnly = false;
		out.usedHalfResChromaL = false;
		out.usedNorm16ChromaL = false;
		out.usedNorm16ChromaMH = false;
		out.usedLeanLumaReuse = false;
		out.reusedLumaMotionGate = false;
		out.reusedLumaFocusMap = false;
		out.anchorReset = false;
		out.flashAbstained = false;
		out.resyncReset = false;
		out.fadeFrozenAnchor = false;
		out.pulldownRepeatSkipped = false;
		out.realTimeLmOnlyActive = false;
		out.fastObjectMaskedCells = 0;
		out.scratchShort = false;
		out.succeeded = false;
		out.lastError.clear();
		lastDispatchCount_ = 0;
		scratchShort_ = false;
		lastError_.clear();

		const ChromaSubsampling delivSubInit = DeliveredSubsampling(in.deliveredFormat);
		const bool coarseOnly = (in.gridStatus == ChromaGridStatus::Unidentified);
		const ChromaSubsampling effCodedSub = coarseOnly ? delivSubInit : in.codedSubsampling;

		const int cellPx = cfg_.cellPx > 0 ? cfg_.cellPx : kCanonicalBlockPx;
		if (in.lumaW > 0 && in.lumaH > 0)
		{
			out.cellsW = (in.lumaW + cellPx - 1) / cellPx;
			out.cellsH = (in.lumaH + cellPx - 1) / cellPx;
			out.codedW = ChromaDetail::SubsampledDim(in.lumaW, SubsampleX(effCodedSub));
			out.codedH = ChromaDetail::SubsampledDim(in.lumaH, SubsampleY(effCodedSub));
		}

		if (gpu != nullptr && ownerGpu_ != nullptr && ownerGpu_ != gpu)
			Release(nullptr);

		// Mode::Off -> 0 GPU dispatches!
		if (!cfg_.IsEnabled())
		{
			out.succeeded = true;
			return true;
		}

		auto failVisible = [&](const std::string& msg, StandInKind kind) -> bool
		{
			lastError_ = msg;
			out.lastError = msg;
			out.succeeded = false;
			++failures_;
			if (standIns != nullptr)
				standIns->Engage(kind, msg.c_str());
			return false;
		};

		if (!gpu || !dispatch)
			return failVisible("TdV2ChromaGpuEngine::ProcessChromaGpu null pl_gpu or pl_dispatch", StandInKind::GpuDispatchFailed);
		if (ownerGpu_ != nullptr && ownerGpu_ != gpu)
			Release(nullptr);
		ownerGpu_ = gpu;
		if (in.lumaW <= 0 || in.lumaH <= 0 || in.receivedTex == nullptr || out.outCodedDeltaTex == nullptr)
			return failVisible("TdV2ChromaGpuEngine::ProcessChromaGpu invalid dimensions or null required texture", StandInKind::GpuDispatchFailed);
		if (!(PeakCodeForBits(cfg_.sourceBits) > 0.0) || !in.psdShape.IsValid())
			return failVisible(
				!(PeakCodeForBits(cfg_.sourceBits) > 0.0)
					? "TdV2ChromaGpuEngine::ProcessChromaGpu invalid sourceBits"
					: "TdV2ChromaGpuEngine::ProcessChromaGpu invalid/non-finite psdShape",
				StandInKind::NonFiniteClosure);
		if (!std::isfinite(in.siting.shiftX) || !std::isfinite(in.siting.shiftY))
			return failVisible("TdV2ChromaGpuEngine::ProcessChromaGpu non-finite siting", StandInKind::NonFiniteClosure);

		const bool isRgb = (in.deliveredFormat == DeliveredChromaFormat::Rgb444);
		const ChromaSubsampling delivSub = delivSubInit;
		const int dSubX = SubsampleX(delivSub);
		const int dSubY = SubsampleY(delivSub);
		const int cSubX = SubsampleX(effCodedSub);
		const int cSubY = SubsampleY(effCodedSub);
		// TD-AUDIT-H2: Never discard real chroma on Unidentified grids (coarse-only on delivered grid), and reject
		// physically impossible codedSubsampling finer than deliveredFormat (cSub < dSub).
		if (coarseOnly)
		{
			out.coarseBandOnly = true;
			if (standIns != nullptr)
				standIns->Engage(StandInKind::ChromaGridDetector, "TdV2ChromaGpuEngine coarse band only (coded chroma grid not identified)");
		}
		else if (cSubX < dSubX || cSubY < dSubY)
		{
			return failVisible("TdV2ChromaGpuEngine codedSubsampling finer than deliveredFormat", StandInKind::GpuDispatchFailed);
		}
		const int dW = ChromaDetail::SubsampledDim(in.lumaW, dSubX);
		const int dH = ChromaDetail::SubsampledDim(in.lumaH, dSubY);
		const int cW = out.codedW;
		const int cH = out.codedH;
		const int cw = out.cellsW;
		const int ch = out.cellsH;
		const size_t numCells = static_cast<size_t>(cw) * static_cast<size_t>(ch);

		if (isRgb && (!std::isfinite(in.matrix.kr) || !std::isfinite(in.matrix.kg) || !std::isfinite(in.matrix.kb) || !(in.matrix.kg > kEngineNumFloor)))
			return failVisible("TdV2ChromaGpuEngine::ProcessChromaGpu invalid YCbCr matrix", StandInKind::NonFiniteClosure);

		// Strict input/output aliasing check (Rule 4 / H6).
		{
			const pl_tex inputs[] = {
				in.receivedTex, in.cleanUvTex, in.prevPeak.cleanUvTex, in.nextPeak.cleanUvTex,
				chromaAnchorUvTex_, in.motionVecTex, in.motionMetaTex, in.cellPriorTex,
				in.faceMaskTex, in.fastObjectMaskTex, in.lumaFocusMapTex, in.lumaCellWeightsTex,
				in.lumaCellDiagCTex, in.lumaMotionGateTex
			};
			const pl_tex outputs[] = {
				out.outCodedDeltaTex, out.outDeliveredUvTex, out.outDeliveredRgbTex, out.outDeliveredDeltaTex
			};
			for (pl_tex inT : inputs)
			{
				if (!inT) continue;
				for (pl_tex outT : outputs)
				{
					if (outT && inT == outT)
						return failVisible("TdV2ChromaGpuEngine input/output texture aliasing forbidden", StandInKind::GpuInputOutputAlias);
				}
			}
			for (size_t i = 0; i < 4; ++i)
			{
				if (!outputs[i]) continue;
				for (size_t j = i + 1; j < 4; ++j)
				{
					if (outputs[j] && outputs[i] == outputs[j])
						return failVisible("TdV2ChromaGpuEngine output/output texture aliasing forbidden", StandInKind::GpuInputOutputAlias);
				}
			}
		}

		// Exact dimension checks on all caller textures.
		auto checkDim = [](pl_tex t, int ew, int eh) -> bool { return t == nullptr || (t->params.w == ew && t->params.h == eh); };
		if (!checkDim(in.receivedTex, dW, dH))
			return failVisible("TdV2ChromaGpuEngine receivedTex dimension mismatch", StandInKind::GpuDispatchFailed);
		if (!checkDim(out.outCodedDeltaTex, cW, cH))
			return failVisible("TdV2ChromaGpuEngine outCodedDeltaTex dimension mismatch", StandInKind::GpuDispatchFailed);
		if (in.cleanUvTex != nullptr && !(checkDim(in.cleanUvTex, cW, cH) || checkDim(in.cleanUvTex, dW, dH)))
			return failVisible("TdV2ChromaGpuEngine cleanUvTex dimension mismatch", StandInKind::GpuDispatchFailed);
		if ((in.motionVecTex != nullptr) != (in.motionMetaTex != nullptr))
			return failVisible("TdV2ChromaGpuEngine partial prepacked motion textures", StandInKind::GpuDispatchFailed);
		if (!checkDim(in.motionVecTex, 3 * cw, ch) || !checkDim(in.motionMetaTex, 3 * cw, ch))
			return failVisible("TdV2ChromaGpuEngine motion texture dimension mismatch", StandInKind::GpuDispatchFailed);
		if (!checkDim(in.cellPriorTex, cw, ch))
			return failVisible("TdV2ChromaGpuEngine cellPriorTex dimension mismatch", StandInKind::GpuDispatchFailed);
		if (!checkDim(in.faceMaskTex, cw, ch))
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::FaceMaskSizeMismatch, "TdV2ChromaGpuEngine faceMaskTex dimension mismatch");
			return failVisible("TdV2ChromaGpuEngine faceMaskTex dimension mismatch", StandInKind::GpuDispatchFailed);
		}
		if (!checkDim(in.fastObjectMaskTex, cw, ch))
			return failVisible("TdV2ChromaGpuEngine fastObjectMaskTex dimension mismatch", StandInKind::GpuDispatchFailed);
		if (!checkDim(out.outDeliveredUvTex, dW, dH) || !checkDim(out.outDeliveredRgbTex, dW, dH) || !checkDim(out.outDeliveredDeltaTex, dW, dH))
			return failVisible("TdV2ChromaGpuEngine delivered output texture dimension mismatch", StandInKind::GpuDispatchFailed);

		const pl_fmt fmtR16 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R16);
		const pl_fmt fmtRG16 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG16);
		const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
		const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
		const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		if (!fmtR16 || !fmtR32 || !fmtRG32 || !fmtRGBA32)
			return failVisible("TdV2ChromaGpuEngine required FP32/R16 texture formats unsupported", StandInKind::GpuDispatchFailed);
		const bool halfChromaL = (!coarseOnly && cfg_.preset == Preset::RealTime && cfg_.enableHalfResChromaL);
		const bool norm16ChromaL = (!coarseOnly && ShouldUseNorm16Bands(cfg_) && (fmtRG16 != nullptr));
		const int cHalfW = (cW + 1) / 2;
		const int cHalfH = (cH + 1) / 2;
		const int lTexW = halfChromaL ? cHalfW : cW;
		const int lTexH = halfChromaL ? cHalfH : cH;
		const pl_fmt fmtChromaL = norm16ChromaL ? fmtRG16 : fmtRG32;
		const VpSkeleton::TexFormat texFmtChromaL = norm16ChromaL ? VpSkeleton::TexFormat::RG16 : VpSkeleton::TexFormat::RG32F;
		out.usedHalfResChromaL = halfChromaL;
		out.usedNorm16ChromaL = norm16ChromaL;

		// Assemble references with strict H9 missing-motion skip (NEVER whole-frame Still blend!).
		struct ChromaRefSpec
		{
			pl_tex tex = nullptr;
			int motionSlot = 0;
			int refRole = 0;
			const CellMotionField* motion = nullptr;
			bool isExactCopy = false;
			Homography3x3 cameraHomography;
			int frameSpan = 1;
		};
		const bool hasPrepackedMotion = (in.motionVecTex != nullptr && in.motionMetaTex != nullptr);
		std::array<ChromaRefSpec, kMaxChromaGpuRefs> refSpecs{};
		int refCount = 0;

		auto tryAddRef = [&](const ChromaGpuRefInput& rIn, int slot, int role)
		{
			if (rIn.cleanUvTex == nullptr || refCount >= kMaxChromaGpuRefs)
				return;
			if (!(checkDim(rIn.cleanUvTex, cW, cH) || checkDim(rIn.cleanUvTex, dW, dH)))
			{
				++out.motionStandInRefs;
				if (standIns != nullptr)
					standIns->Engage(StandInKind::GpuDispatchFailed, "TdV2ChromaGpuEngine ref dimension mismatch; ref skipped");
				return;
			}
			ChromaRefSpec sp;
			sp.tex = rIn.cleanUvTex;
			sp.motionSlot = slot;
			sp.refRole = role;
			sp.isExactCopy = rIn.isExactCopyOfCurrent;
			sp.cameraHomography = rIn.ResolvedCameraHomography();
			sp.frameSpan = NormalizeFrameSpan(rIn.frameSpan);
			if (!hasPrepackedMotion)
			{
				if (rIn.lumaMotion == nullptr)
				{
					++out.motionStandInRefs;
					if (standIns != nullptr)
					{
						standIns->Engage(StandInKind::MissingMotionNoWholeBlend, "TdV2ChromaGpuEngine null motion field; ref skipped");
						standIns->Engage(StandInKind::MotionFieldStandIn, "TdV2ChromaGpuEngine null motion field; ref skipped");
					}
					return;
				}
				if (!rIn.lumaMotion->IsWellFormed(cw, ch))
				{
					++out.motionStandInRefs;
					if (standIns != nullptr)
						standIns->Engage(StandInKind::MotionFieldStandIn, "TdV2ChromaGpuEngine malformed motion field; ref rejected");
					return;
				}
				sp.motion = rIn.lumaMotion;
			}
			refSpecs[static_cast<size_t>(refCount++)] = sp;
		};

		bool fadeNonFinite = false;
		const double effFadeKeep = ResolveFadeKeep(in.fadeKeep, fadeNonFinite);
		if (fadeNonFinite)
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::NonFiniteClosure, "TdV2ChromaGpuEngine non-finite fadeKeep; failing closed to 0.0");
			out.nonFiniteCells = numCells;
		}
		const bool isFadeActive = (effFadeKeep > 0.0 && effFadeKeep < 1.0);
		const bool effectiveCut = in.isCutOrSpanInvalid || (effFadeKeep <= 0.0);
		if (in.isResync)
		{
			Reset();
			out.anchorReset = true;
			out.resyncReset = true;
		}
		else if (in.isFlash && !effectiveCut)
		{
			out.flashAbstained = true;
			if (standIns != nullptr)
				standIns->Engage(StandInKind::FlashFrameAbstained, "TdV2ChromaGpuEngine P4 flash abstained (K=0, anchor preserved)");
		}
		else
		{
			if (effectiveCut)
			{
				Reset();
				out.anchorReset = true;
			}
			const bool isAuxChromaPass = (in.seq == kInvalidBandRingSeq);
			if (in.isPulldownRepeat)
				out.pulldownRepeatSkipped = true;
			if (!effectiveCut)
			{
				tryAddRef(in.prevPeak, 0, 0);
				tryAddRef(in.nextPeak, 1, 1);
				// H2: Wire persistent GPU chroma anchor bank cleanly into refSpecs (RefRole::PrevPeak2) BEFORE any snapshot overwrite!
				const int maxChAnchorAge = cfg_.maxDpbBankAgeFrames > 0 ? cfg_.maxDpbBankAgeFrames : 4 * kContractBackRefs;
				if (!isAuxChromaPass && cfg_.enableDpbDetailBankV2 && cfg_.enableAnchoredCarry &&
				    hasChromaAnchor_ && chromaAnchorUvTex_ != nullptr &&
				    chromaAnchorW_ == cW && chromaAnchorH_ == cH &&
				    chromaAnchorAge_ >= 1 && chromaAnchorAge_ <= maxChAnchorAge &&
				    refCount < kMaxChromaGpuRefs &&
				    (hasPrepackedMotion || in.hasAnchorMotion) &&
				    chromaAnchorUvTex_ != in.prevPeak.cleanUvTex &&
				    chromaAnchorUvTex_ != in.nextPeak.cleanUvTex &&
				    chromaAnchorSourceTex_ != in.prevPeak.cleanUvTex &&
				    chromaAnchorSourceTex_ != in.nextPeak.cleanUvTex &&
				    !(in.prevPeak.hasCleanSeq && hasChromaAnchorSeq_ && in.prevPeak.cleanSeq == chromaAnchorSeq_) &&
				    !(in.nextPeak.hasCleanSeq && hasChromaAnchorSeq_ && in.nextPeak.cleanSeq == chromaAnchorSeq_))
				{
					ChromaGpuRefInput ancRef;
					ancRef.cleanUvTex = chromaAnchorUvTex_;
					ancRef.lumaMotion = in.hasAnchorMotion ? in.anchorLumaMotion : nullptr;
					ancRef.cameraHomography = in.anchorCameraHomography;
					ancRef.frameSpan = NormalizeFrameSpan(in.anchorFrameSpan);
					tryAddRef(ancRef, 2, static_cast<int>(RefRole::PrevPeak2));
				}
			}
		}
		const ActiveRect lumaActive = in.activeRect.Empty()
			? ActiveRect::Full(in.lumaW, in.lumaH)
			: in.activeRect.ClampedTo(in.lumaW, in.lumaH);
		const ActiveRect cActive = ChromaDetail::ToSubsampledActiveRect(lumaActive, in.lumaW, in.lumaH, cSubX, cSubY, cW, cH);
		const ActiveRect dActive = ChromaDetail::ToSubsampledActiveRect(lumaActive, in.lumaW, in.lumaH, dSubX, dSubY, dW, dH);

		const float uBokehMode = (cfg_.bokehMode == BokehMode::LowMidCellOnly)
			? 2.0f
			: ((cfg_.bokehMode == BokehMode::LowBandCellOnly) ? 1.0f : 0.0f);
		const float uSkipFineInBokeh = BokehFineRuleActive(cfg_) ? 1.0f : 0.0f;
		const float uCAx0 = static_cast<float>(cActive.x0), uCAy0 = static_cast<float>(cActive.y0);
		const float uCAx1 = static_cast<float>(cActive.x1), uCAy1 = static_cast<float>(cActive.y1);
		const float uDAx0 = static_cast<float>(dActive.x0), uDAy0 = static_cast<float>(dActive.y0);
		const float uDAx1 = static_cast<float>(dActive.x1), uDAy1 = static_cast<float>(dActive.y1);
		const float uCShiftX = in.siting.shiftX, uCShiftY = in.siting.shiftY;
		const float uDShiftX = in.siting.shiftX, uDShiftY = in.siting.shiftY;
		const float uKr = static_cast<float>(in.matrix.kr);
		const float uKg = static_cast<float>(in.matrix.kg);
		const float uKb = static_cast<float>(in.matrix.kb);
		const float uMidCodeAnchor = static_cast<float>(std::ldexp(1.0, cfg_.sourceBits - 1));

		const ChromaEarlyHeaderKey earlyHdrKey{
			in.lumaW, in.lumaH, cw, ch, cellPx, cW, cH, dW, dH, cSubX, cSubY, dSubX, dSubY
		};
		if (!chromaEarlyHeaderCache_.valid || !(chromaEarlyHeaderCache_.key == earlyHdrKey))
		{
			chromaEarlyHeaderCache_.Clear();
			chromaEarlyHeaderCache_.valid = true;
			chromaEarlyHeaderCache_.key = earlyHdrKey;
		}
		auto getCodedDimHdr = [&]() -> const std::string&
		{
			if (chromaEarlyHeaderCache_.codedDimHdr.empty())
				chromaEarlyHeaderCache_.codedDimHdr = VpvGpu::DefineInt("TD_CH_W", cW) + VpvGpu::DefineInt("TD_CH_H", cH);
			return chromaEarlyHeaderCache_.codedDimHdr;
		};
		auto getDelivDimHdr = [&]() -> const std::string&
		{
			if (chromaEarlyHeaderCache_.delivDimHdr.empty())
				chromaEarlyHeaderCache_.delivDimHdr = VpvGpu::DefineInt("TD_CH_W", dW) + VpvGpu::DefineInt("TD_CH_H", dH);
			return chromaEarlyHeaderCache_.delivDimHdr;
		};
		auto getAnchorReduceHdr = [&]() -> const std::string&
		{
			if (chromaEarlyHeaderCache_.anchorReduceHdr.empty())
			{
				std::string rHdr = Detail::StaticGeomDefines(in.lumaW, in.lumaH, cw, ch, cellPx);
				rHdr += VpvGpu::DefineInt("TD_CH_W", cW) + VpvGpu::DefineInt("TD_CH_H", cH);
				rHdr += VpvGpu::DefineInt("TD_CSUB_X", cSubX) + VpvGpu::DefineInt("TD_CSUB_Y", cSubY);
				rHdr += VpvGpu::DefineInt("TD_DSUB_X", dSubX) + VpvGpu::DefineInt("TD_DSUB_Y", dSubY);
				rHdr += VpvGpu::DefineInt("TD_REDUCE_FROM_RGB", 0);
				rHdr += Shaders::kCoreHelpers;
				rHdr += ChromaShaders::kPassChromaReduceHeader;
				chromaEarlyHeaderCache_.anchorReduceHdr = std::move(rHdr);
			}
			return chromaEarlyHeaderCache_.anchorReduceHdr;
		};
		auto getApplyHdr = [&](bool withVeto, bool writeDelivDelta) -> const std::string&
		{
			const size_t idx = (withVeto ? 2u : 0u) + (writeDelivDelta ? 1u : 0u);
			std::string& slot = chromaEarlyHeaderCache_.applyHdr[idx];
			if (slot.empty())
			{
				std::string aHdr;
				aHdr += VpvGpu::DefineInt("TD_DW", dW);
				aHdr += VpvGpu::DefineInt("TD_DH", dH);
				aHdr += VpvGpu::DefineInt("TD_DSUB_X", dSubX);
				aHdr += VpvGpu::DefineInt("TD_DSUB_Y", dSubY);
				aHdr += VpvGpu::DefineInt("TD_CSUB_X", cSubX);
				aHdr += VpvGpu::DefineInt("TD_CSUB_Y", cSubY);
				aHdr += VpvGpu::Define("TD_NUM_FLOOR", kEngineNumFloor);
				if (!writeDelivDelta)
					aHdr += VpvGpu::DefineInt("TD_CH_SKIP_DELIV_DELTA", 1);
				if (withVeto)
				{
					aHdr += VpvGpu::DefineInt("TD_CHROMA_APPLY_HAS_VETO", 1);
					aHdr += VpvGpu::DefineInt("TD_CW", cw);
					aHdr += VpvGpu::DefineInt("TD_CH", ch);
					aHdr += VpvGpu::DefineInt("TD_CELL_PX", cellPx);
				}
				aHdr += Shaders::kCoreHelpers;
				aHdr += Shaders::kPassChromaDeltaHeader;
				slot = std::move(aHdr);
			}
			return slot;
		};

		// H2 + HIGH-2: Persistent GPU chroma anchor snapshot helper — allows post-cut frame 0 I-frame seeding
		// (effFadeKeep > 0.0 && !isFadeActive) and supports BOTH cW x cH AND dW x dH cleanUvTex (reducing on-the-fly if needed)!
		auto updateChromaAnchor = [&](int& dispCount, pl_tex snapshotSrcTex) -> bool
		{
			if (!cfg_.enableDpbDetailBankV2 || !cfg_.enableAnchoredCarry || in.isResync || in.isFlash || (in.seq == kInvalidBandRingSeq))
				return true;
			if (in.isAnchorFrame && isFadeActive)
			{
				out.fadeFrozenAnchor = true;
				if (standIns != nullptr)
					standIns->Engage(StandInKind::CadenceSuspendedFade, "TdV2ChromaGpuEngine U7 fade froze chroma anchor bank");
				return true;
			}
			if (in.isAnchorFrame && !in.isPulldownRepeat && effFadeKeep > 0.0 && !isFadeActive && !in.hasCleanSplit)
			{
				++out.noSplitCarrySkips; // P-TD C8: chroma anchor snapshot not written without a grain-free split
				if (standIns != nullptr)
					standIns->Engage(StandInKind::NoSplitCarryAndBankSkipped, "TdV2ChromaGpuEngine no chroma split: anchor not written");
			}
			if (in.isAnchorFrame && !in.isPulldownRepeat && effFadeKeep > 0.0 && !isFadeActive &&
			    in.hasCleanSplit && snapshotSrcTex != nullptr)
			{
				const bool srcIsCoded = (snapshotSrcTex->params.w == cW && snapshotSrcTex->params.h == cH);
				const bool srcIsDeliv = (!srcIsCoded && snapshotSrcTex->params.w == dW && snapshotSrcTex->params.h == dH);
				if (srcIsCoded || srcIsDeliv)
				{
					if (!Detail::EnsureTex(gpu, chromaAnchorUvTex_, cW, cH, fmtRG32, true, true, false, false))
						return failVisible("TdV2ChromaGpuEngine chromaAnchorUvTex alloc failed", StandInKind::GpuDispatchFailed);
					if (srcIsCoded)
					{
						constexpr const char* kCopyRgBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_CH_W || p.y >= TD_CH_H) return;
imageStore(dst_uv, p, vec4(texelFetch(src_uv, p, 0).xy, 0.0, 0.0));
)GLSL";
						pl_shader_desc dc[2] = {
							VpvGpu::Sampled("src_uv", snapshotSrcTex),
							VpvGpu::Storage("dst_uv", chromaAnchorUvTex_)
						};
						if (!VpvGpu::Pass(dispatch, "td_v2_chroma_anchor_snapshot", getCodedDimHdr(), kCopyRgBody, dc, 2, nullptr, 0,
						                  Detail::GroupsFor(cW, 16), Detail::GroupsFor(cH, 16), 0, 16, 16))
							return failVisible("td_v2_chroma_anchor_snapshot dispatch failed", StandInKind::GpuDispatchFailed);
					}
					else
					{
						pl_shader_desc dr[2] = {
							VpvGpu::Sampled("src_deliv", snapshotSrcTex),
							VpvGpu::Storage("dst_coded", chromaAnchorUvTex_)
						};
						pl_shader_var vr[12] = {
							VpvGpu::Var("u_dax0", &uDAx0), VpvGpu::Var("u_day0", &uDAy0),
							VpvGpu::Var("u_dax1", &uDAx1), VpvGpu::Var("u_day1", &uDAy1),
							VpvGpu::Var("u_cshift_x", &uCShiftX), VpvGpu::Var("u_cshift_y", &uCShiftY),
							VpvGpu::Var("u_dshift_x", &uDShiftX), VpvGpu::Var("u_dshift_y", &uDShiftY),
							VpvGpu::Var("u_kr", &uKr), VpvGpu::Var("u_kg", &uKg), VpvGpu::Var("u_kb", &uKb),
							VpvGpu::Var("u_mid_code", &uMidCodeAnchor)
						};
						if (!VpvGpu::Pass(dispatch, "td_v2_chroma_anchor_reduce_snapshot", getAnchorReduceHdr(), ChromaShaders::kPassChromaReduce,
						                  dr, 2, vr, 12, Detail::GroupsFor(cW, 16), Detail::GroupsFor(cH, 16), 0, 16, 16))
							return failVisible("td_v2_chroma_anchor_reduce_snapshot dispatch failed", StandInKind::GpuDispatchFailed);
					}
					++dispCount;
					hasChromaAnchor_ = true;
					chromaAnchorSourceTex_ = snapshotSrcTex;
					chromaAnchorSeq_ = in.seq;
					hasChromaAnchorSeq_ = true;
					chromaAnchorW_ = cW;
					chromaAnchorH_ = cH;
					chromaAnchorAge_ = 1;
					return true;
				}
			}
			if (hasChromaAnchor_ && !in.isPulldownRepeat)
				++chromaAnchorAge_;
			return true;
		};
		out.activeRefCount = static_cast<size_t>(refCount);

		const bool wantZeroCopyApply = cfg_.ModifiesPixels() &&
			((!isRgb && out.outDeliveredUvTex != nullptr) || (isRgb && out.outDeliveredRgbTex != nullptr));

		// Shared helper for zero-copy delivered chroma apply (normal veto-clamped path + all-zero passthrough closure).
		auto runZeroCopyApply = [&](bool allZeroDelta, pl_tex vetoPriorTex, pl_tex vetoFaceTex,
		                            pl_tex vetoWarpDiagTex, float vetoHasPrior, float vetoHasFace,
		                            float vetoHasWarpDiag, float vetoHasCrGrain, float vetoHasStepScale,
		                            int& dispCount) -> bool
		{
			if (wantZeroCopyApply)
			{
				const bool writeDelivDelta = (out.outDeliveredDeltaTex != nullptr);
				const bool identityGrid = (effCodedSub == delivSub && cW == dW && cH == dH);
				const float uAllZero = allZeroDelta ? 1.0f : 0.0f;
				const float uIdent = identityGrid ? 1.0f : 0.0f;
				const float uDShX = dSubX > 1 ? in.siting.shiftX : 0.0f;
				const float uDShY = dSubY > 1 ? in.siting.shiftY : 0.0f;
				const float uCShX = cSubX > 1 ? in.siting.shiftX : 0.0f;
				const float uCShY = cSubY > 1 ? in.siting.shiftY : 0.0f;
				const bool withVeto = (!allZeroDelta && vetoPriorTex != nullptr && vetoFaceTex != nullptr && vetoWarpDiagTex != nullptr);
				const std::string& aHdr = getApplyHdr(withVeto, writeDelivDelta);

				const int dGx = Detail::GroupsFor(dW, 16);
				const int dGy = Detail::GroupsFor(dH, 16);
				if (!isRgb)
				{
					pl_shader_desc da[7];
					int nd = 0;
					da[nd++] = VpvGpu::Sampled("deliv_uv", in.receivedTex);
					da[nd++] = VpvGpu::Sampled("coded_delta", out.outCodedDeltaTex);
					da[nd++] = VpvGpu::Storage("out_uv", out.outDeliveredUvTex);
					if (writeDelivDelta)
						da[nd++] = VpvGpu::Storage("out_delta", out.outDeliveredDeltaTex);
					if (withVeto)
					{
						da[nd++] = VpvGpu::Sampled("cell_prior", vetoPriorTex);
						da[nd++] = VpvGpu::Sampled("face_mask", vetoFaceTex);
						da[nd++] = VpvGpu::Sampled("warp_diag", vetoWarpDiagTex);
					}
					pl_shader_var va[20] = {
						VpvGpu::Var("u_dshift_x", &uDShX), VpvGpu::Var("u_dshift_y", &uDShY),
						VpvGpu::Var("u_cshift_x", &uCShX), VpvGpu::Var("u_cshift_y", &uCShY),
						VpvGpu::Var("u_all_zero_delta", &uAllZero), VpvGpu::Var("u_identity_grid", &uIdent),
						VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
						VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
						VpvGpu::Var("u_dax0", &uDAx0), VpvGpu::Var("u_day0", &uDAy0),
						VpvGpu::Var("u_dax1", &uDAx1), VpvGpu::Var("u_day1", &uDAy1),
						VpvGpu::Var("u_has_face_mask", &vetoHasFace),
						VpvGpu::Var("u_has_cell_prior", &vetoHasPrior),
						VpvGpu::Var("u_bokeh_mode", &uBokehMode),
						VpvGpu::Var("u_has_warp_diag", &vetoHasWarpDiag),
						VpvGpu::Var("u_cell_prior_has_cr_grain", &vetoHasCrGrain),
						VpvGpu::Var("u_cell_prior_has_step_scale", &vetoHasStepScale)
					};
					if (!VpvGpu::Pass(dispatch, "td_v2_chroma_apply_yuv", aHdr, Shaders::kPassChromaApplyYuv,
					                  da, nd, va, withVeto ? 20 : 14, dGx, dGy, 0, 16, 16))
						return failVisible("td_v2_chroma_apply_yuv dispatch failed", StandInKind::GpuDispatchFailed);
				}
				else
				{
					pl_shader_desc da[7];
					int nd = 0;
					da[nd++] = VpvGpu::Sampled("deliv_rgb", in.receivedTex);
					da[nd++] = VpvGpu::Sampled("coded_delta", out.outCodedDeltaTex);
					da[nd++] = VpvGpu::Storage("out_rgb", out.outDeliveredRgbTex);
					if (writeDelivDelta)
						da[nd++] = VpvGpu::Storage("out_delta", out.outDeliveredDeltaTex);
					if (withVeto)
					{
						da[nd++] = VpvGpu::Sampled("cell_prior", vetoPriorTex);
						da[nd++] = VpvGpu::Sampled("face_mask", vetoFaceTex);
						da[nd++] = VpvGpu::Sampled("warp_diag", vetoWarpDiagTex);
					}
					pl_shader_var va[23] = {
						VpvGpu::Var("u_dshift_x", &uDShX), VpvGpu::Var("u_dshift_y", &uDShY),
						VpvGpu::Var("u_cshift_x", &uCShX), VpvGpu::Var("u_cshift_y", &uCShY),
						VpvGpu::Var("u_all_zero_delta", &uAllZero), VpvGpu::Var("u_identity_grid", &uIdent),
						VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
						VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
						VpvGpu::Var("u_dax0", &uDAx0), VpvGpu::Var("u_day0", &uDAy0),
						VpvGpu::Var("u_dax1", &uDAx1), VpvGpu::Var("u_day1", &uDAy1),
						VpvGpu::Var("u_kr", &uKr), VpvGpu::Var("u_kg", &uKg), VpvGpu::Var("u_kb", &uKb),
						VpvGpu::Var("u_has_face_mask", &vetoHasFace),
						VpvGpu::Var("u_has_cell_prior", &vetoHasPrior),
						VpvGpu::Var("u_bokeh_mode", &uBokehMode),
						VpvGpu::Var("u_has_warp_diag", &vetoHasWarpDiag),
						VpvGpu::Var("u_cell_prior_has_cr_grain", &vetoHasCrGrain),
						VpvGpu::Var("u_cell_prior_has_step_scale", &vetoHasStepScale)
					};
					if (!VpvGpu::Pass(dispatch, "td_v2_chroma_apply_rgb", aHdr, Shaders::kPassChromaApplyRgb,
					                  da, nd, va, withVeto ? 23 : 17, dGx, dGy, 0, 16, 16))
						return failVisible("td_v2_chroma_apply_rgb dispatch failed", StandInKind::GpuDispatchFailed);
				}
				++dispCount;
			}
			else if (allZeroDelta && out.outDeliveredDeltaTex != nullptr)
			{
				constexpr const char* kZeroDelivBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_CH_W || p.y >= TD_CH_H) return;
imageStore(out_coded_delta, p, vec4(0.0));
)GLSL";
				pl_shader_desc dzd[1] = { VpvGpu::Storage("out_coded_delta", out.outDeliveredDeltaTex) };
				if (!VpvGpu::Pass(dispatch, "td_v2_chroma_zero_deliv_delta", getDelivDimHdr(), kZeroDelivBody, dzd, 1, nullptr, 0,
				                  Detail::GroupsFor(dW, 16), Detail::GroupsFor(dH, 16), 0, 16, 16))
				{
					return failVisible("td_v2_chroma_zero_deliv_delta dispatch failed", StandInKind::GpuDispatchFailed);
				}
				++dispCount;
			}
			return true;
		};

		// Helper to zero outCodedDeltaTex AND refresh delivered outputs cleanly on no-ref / cut / invalid-A2 closure.
		auto zeroCodedDeltaAndApply = [&]() -> bool
		{
			constexpr const char* kZeroBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_CH_W || p.y >= TD_CH_H) return;
imageStore(out_coded_delta, p, vec4(0.0));
)GLSL";
			pl_shader_desc dz[1] = { VpvGpu::Storage("out_coded_delta", out.outCodedDeltaTex) };
			if (!VpvGpu::Pass(dispatch, "td_v2_chroma_zero_delta", getCodedDimHdr(), kZeroBody, dz, 1, nullptr, 0,
			                  Detail::GroupsFor(cW, 16), Detail::GroupsFor(cH, 16), 0, 16, 16))
			{
				return failVisible("td_v2_chroma_zero_delta dispatch failed", StandInKind::GpuDispatchFailed);
			}
			int zDispatches = 1;
			if (!runZeroCopyApply(true, nullptr, nullptr, nullptr, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, zDispatches))
				return false;
			if (!updateChromaAnchor(zDispatches, in.cleanUvTex))
				return false;
			out.dispatchCount = zDispatches;
			lastDispatchCount_ = zDispatches;
			out.succeeded = true;
			return true;
		};

		if (refCount == 0)
			return zeroCodedDeltaAndApply();

		// Validate coding step prior upfront (1:1 parity with TdV2ChromaEngine / TdV2GpuEngine).
		const Detail::ResolvedA2StepPrior a2 = Detail::ResolveA2StepPrior(
			in.hasStepPrior, in.estimatedStepDelta, in.deadZonePhi, in.zeroCoeffFraction, standIns, cfg_.sourceBits);
		if (!a2.stats.valid)
		{
			if (standIns != nullptr)
			{
				if (a2.inputNonFinite)
					standIns->Engage(StandInKind::NonFiniteClosure, "TdV2ChromaGpuEngine non-finite A2 step/phi stats");
				standIns->Engage(StandInKind::A2StatsInvalid, "TdV2ChromaGpuEngine invalid A2 stats; delta closed to 0");
			}
			out.a2InvalidCells = numCells;
			if (a2.inputNonFinite)
				out.nonFiniteCells = numCells;
			return zeroCodedDeltaAndApply();
		}

		// TD-AUDIT-L2: Determine upfront which coded-grid reduction scratch textures are actually needed
		// so native YUV frames acquire ZERO reduction scratch (-47..190 MiB VRAM at 4K!).
		const bool needReduceRec = isRgb || (in.receivedTex->params.w != cW || in.receivedTex->params.h != cH) || (effCodedSub != delivSub);
		const bool needReduceClean = (in.hasCleanSplit && in.cleanUvTex != nullptr) &&
		                             (in.cleanUvTex->params.w != cW || in.cleanUvTex->params.h != cH);
		bool needReduceRef = false;
		for (int k = 0; k < refCount; ++k)
		{
			const ChromaRefSpec& rs = refSpecs[static_cast<size_t>(k)];
			if (rs.tex->params.w != cW || rs.tex->params.h != cH)
			{
				needReduceRef = true;
				break;
			}
		}

		// Acquire per-frame scratch from shared ScratchArena (kChromaArenaScope = 0x0403, ZERO silent private fallback!).
		Detail::ArenaScopeGuard scopeGuard(arena, kChromaArenaScope);
		ChromaScratchSet sc{};
		if (arena != nullptr)
		{
			DestroyPrivateScratch(gpu);
			const uint32_t ucW = static_cast<uint32_t>(cW);
			const uint32_t ucH = static_cast<uint32_t>(cH);
			const uint32_t ulW = static_cast<uint32_t>(lTexW);
			const uint32_t ulH = static_cast<uint32_t>(lTexH);
			const uint32_t ucw = static_cast<uint32_t>(cw);
			const uint32_t uch = static_cast<uint32_t>(ch);
			const pl_fmt fmtRGBA16Arena = norm16ChromaL
				? VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA16)
				: nullptr;
			const VpSkeleton::TexFormat texFmtChromaMH = (norm16ChromaL && fmtRGBA16Arena != nullptr)
				? VpSkeleton::TexFormat::RGBA16
				: VpSkeleton::TexFormat::RGBA32F;
			const VpSkeleton::TexShape shRG{ ucW, ucH, VpSkeleton::TexFormat::RG32F };
			const VpSkeleton::TexShape shChL{ ulW, ulH, texFmtChromaL };
			const VpSkeleton::TexShape shRGBA{ ucW, ucH, texFmtChromaMH };
			const VpSkeleton::TexShape shR16{ ucW, ucH, VpSkeleton::TexFormat::R16 };
			const VpSkeleton::TexShape shCell3RGBA{ 3u * ucw, uch, VpSkeleton::TexFormat::RGBA32F };
			const VpSkeleton::TexShape shCellStats{ 3u * ucw, 3u * uch, VpSkeleton::TexFormat::RGBA32F };
			const VpSkeleton::TexShape shCellRG{ ucw, uch, VpSkeleton::TexFormat::RG32F };
			const VpSkeleton::TexShape shCellRGBA{ ucw, uch, VpSkeleton::TexFormat::RGBA32F };

			bool ok = scopeGuard.opened;
			if (ok)
			{
				sc.curL = arena->Acquire(kChromaArenaOwner, shChL);
				for (int i = 0; i < kMaxChromaGpuRefs; ++i)
					sc.refL[i] = arena->Acquire(kChromaArenaOwner, shChL);
				if (halfChromaL)
					sc.halfAreaTmp = arena->Acquire(kChromaArenaOwner, shChL);
				sc.warpedUv = arena->Acquire(kChromaArenaOwner, shRG);
				sc.codedDeltaRaw = arena->Acquire(kChromaArenaOwner, shRG);
				if (needReduceRec)
					sc.reducedRec = arena->Acquire(kChromaArenaOwner, shRG);
				if (needReduceClean)
					sc.reducedClean = arena->Acquire(kChromaArenaOwner, shRG);
				if (needReduceRef)
					sc.reducedRef = arena->Acquire(kChromaArenaOwner, shRG);

				sc.curMH = arena->Acquire(kChromaArenaOwner, shRGBA);
				for (int i = 0; i < kMaxChromaGpuRefs; ++i)
					sc.refMH[i] = arena->Acquire(kChromaArenaOwner, shRGBA);
				sc.bandTmpCb = arena->Acquire(kChromaArenaOwner, shRGBA);
				// Carbon LOW-1 + Pass 3A: dead sc.bandTmpCr eliminated (frees 33-133 MiB VRAM!).

				sc.refFlags[0] = arena->Acquire(kChromaArenaOwner, shR16);
				sc.refFlags[1] = arena->Acquire(kChromaArenaOwner, shR16);

				sc.motionGate = arena->Acquire(kChromaArenaOwner, shCell3RGBA);
				sc.weightsCb = arena->Acquire(kChromaArenaOwner, shCell3RGBA);
				sc.weightsCr = arena->Acquire(kChromaArenaOwner, shCell3RGBA);
				sc.diagCb = arena->Acquire(kChromaArenaOwner, shCell3RGBA);
				sc.diagCr = arena->Acquire(kChromaArenaOwner, shCell3RGBA);

				sc.statsCb = arena->Acquire(kChromaArenaOwner, shCellStats);
				sc.statsCr = arena->Acquire(kChromaArenaOwner, shCellStats);

				sc.ownGrain = arena->Acquire(kChromaArenaOwner, shCellRGBA);
				sc.warpDiag = arena->Acquire(kChromaArenaOwner, shCellRG);
				sc.diagFlags = arena->Acquire(kChromaArenaOwner, shCellRGBA);
				sc.guardCell = arena->Acquire(kChromaArenaOwner, shCellRGBA);
				ok = sc.AllNonNull(needReduceRec, needReduceClean, needReduceRef, halfChromaL);
			}
			if (!ok)
			{
				scratchShort_ = true;
				out.scratchShort = true;
				return failVisible("TdV2ChromaGpuEngine GPU scratch arena shortage (frame skipped visibly)", StandInKind::GpuScratchShortage);
			}
		}
		else
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::GpuPrivateScratchFallback, "TdV2ChromaGpuEngine arena == nullptr; using owned priv* scratch");
			const pl_fmt fmtRGBA16 = norm16ChromaL
				? pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16, static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE))
				: nullptr;
			const pl_fmt fmtChromaMH = (norm16ChromaL && fmtRGBA16 != nullptr) ? fmtRGBA16 : fmtRGBA32;
			if (!EnsurePrivateScratch(gpu, cW, cH, lTexW, lTexH, cw, ch, fmtR16, fmtChromaL, fmtRG32, fmtChromaMH, fmtRGBA32,
			                          needReduceRec, needReduceClean, needReduceRef, halfChromaL, sc))
				return failVisible("TdV2ChromaGpuEngine private scratch allocation failed", StandInKind::GpuDispatchFailed);
		}

		// Resolve host-readable tiny cell-grid diagnostic targets when readbackCellDiagnostics is requested.
		pl_tex dstWarpDiag = sc.warpDiag;
		pl_tex dstDiagFlags = sc.diagFlags;
		pl_tex dstGuardCell = sc.guardCell;
		if (out.readbackCellDiagnostics)
		{
			if (!Detail::EnsureTex(gpu, outWarpDiagTex_, cw, ch, fmtRG32, true, true, false, true) ||
			    !Detail::EnsureTex(gpu, outDiagFlagsTex_, cw, ch, fmtRGBA32, true, true, false, true) ||
			    !Detail::EnsureTex(gpu, outGuardCellTex_, cw, ch, fmtRGBA32, true, true, false, true))
			{
				return failVisible("TdV2ChromaGpuEngine diagnostic readback target alloc failed", StandInKind::GpuDispatchFailed);
			}
			dstWarpDiag = outWarpDiagTex_;
			dstDiagFlags = outDiagFlagsTex_;
			dstGuardCell = outGuardCellTex_;
		}

		// Upload motion, cellPrior, and faceMask ONLY when prepacked GPU textures are absent.
		const int K = refCount;
		pl_tex motionVecTex = in.motionVecTex;
		pl_tex motionMetaTex = in.motionMetaTex;
		int motionMetaFbMask = 0;
		const bool stagedMotion = (!motionVecTex || !motionMetaTex);
		if (stagedMotion)
		{
			if (!Detail::EnsureTex(gpu, inMotionVecTex_, 3 * cw, ch, fmtRGBA32, true, false, true, false) ||
			    !Detail::EnsureTex(gpu, inMotionMetaTex_, 3 * cw, ch, fmtRGBA32, true, false, true, false))
				return failVisible("TdV2ChromaGpuEngine motion staging alloc failed", StandInKind::GpuDispatchFailed);
			const size_t motElems = static_cast<size_t>(3 * cw) * static_cast<size_t>(ch) * 4u;
			scratchMotVecBuf_.assign(motElems, 0.0f);
			scratchMotMetaBuf_.assign(motElems, 0.0f);
			for (int k = 0; k < K; ++k)
			{
				const CellMotionField& mf = *refSpecs[static_cast<size_t>(k)].motion;
				const int slot = (std::max)(0, (std::min)(2, refSpecs[static_cast<size_t>(k)].motionSlot));
				const bool hasConf = !mf.confidence.empty();
				const bool hasFb = mf.fbErrorPx.size() == numCells;
				if (hasFb)
					motionMetaFbMask |= (1 << slot);
				for (int cy = 0; cy < ch; ++cy)
				{
					for (int cx = 0; cx < cw; ++cx)
					{
						const size_t srcIdx = static_cast<size_t>(cy) * cw + cx;
						const size_t dst = static_cast<size_t>(cy) * (3 * cw) + static_cast<size_t>(slot * cw + cx);
						scratchMotVecBuf_[dst * 4u + 0u] = static_cast<float>(mf.vx[srcIdx]);
						scratchMotVecBuf_[dst * 4u + 1u] = static_cast<float>(mf.vy[srcIdx]);
						scratchMotVecBuf_[dst * 4u + 2u] = static_cast<float>(mf.camVx[srcIdx]);
						scratchMotVecBuf_[dst * 4u + 3u] = static_cast<float>(mf.camVy[srcIdx]);
						scratchMotMetaBuf_[dst * 4u + 0u] = static_cast<float>(static_cast<int>(mf.cls[srcIdx]));
						scratchMotMetaBuf_[dst * 4u + 1u] = mf.valid[srcIdx] ? 1.0f : 0.0f;
						scratchMotMetaBuf_[dst * 4u + 2u] = hasConf ? static_cast<float>(mf.confidence[srcIdx]) : 1.0f;
						scratchMotMetaBuf_[dst * 4u + 3u] = hasFb ? static_cast<float>(mf.fbErrorPx[srcIdx]) : 0.0f;
					}
				}
			}
			if (!Detail::UploadFloats(gpu, inMotionVecTex_, scratchMotVecBuf_.data()) ||
			    !Detail::UploadFloats(gpu, inMotionMetaTex_, scratchMotMetaBuf_.data()))
				return failVisible("TdV2ChromaGpuEngine motion upload failed", StandInKind::GpuDispatchFailed);
			motionVecTex = inMotionVecTex_;
			motionMetaTex = inMotionMetaTex_;
		}
		const int motionMetaComps = (motionMetaTex->params.format != nullptr) ? motionMetaTex->params.format->num_components : 2;
		const float uMotionMetaHasConf = (motionMetaComps >= 3) ? 1.0f : 0.0f;
		if (!stagedMotion)
			motionMetaFbMask = (motionMetaComps >= 4) ? static_cast<int>(in.motionMetaFbSlotMask & 0x7u) : 0;
		const float uMotionMetaHasFb = static_cast<float>(motionMetaFbMask);
		const float uEnableHardFbGate = cfg_.enableHardFbOcclusionGate ? 1.0f : 0.0f;

		pl_tex cellPriorTex = in.cellPriorTex;
		if (!cellPriorTex)
		{
			if (!Detail::EnsureTex(gpu, inCellPriorTex_, cw, ch, fmtRGBA32, true, false, true, false))
				return failVisible("TdV2ChromaGpuEngine cellPrior staging alloc failed", StandInKind::GpuDispatchFailed);
			const int grainCellPx = cfg_.grainCellPx > 0 ? cfg_.grainCellPx : cellPx;
			const int gW = (in.lumaW + grainCellPx - 1) / grainCellPx;
			scratchFloatBuf_.resize(numCells * 4u);
			bool oob = false;
			for (int cy = 0; cy < ch; ++cy)
			{
				for (int cx = 0; cx < cw; ++cx)
				{
					const size_t cIdx = static_cast<size_t>(cy) * cw + cx;
					const int gcx = MapCellToGrainGrid(cx, cellPx, grainCellPx);
					const int gcy = MapCellToGrainGrid(cy, cellPx, grainCellPx);
					const size_t gIdx = static_cast<size_t>(gcy) * static_cast<size_t>(gW) + static_cast<size_t>(gcx);
					float gvCb = 0.0f;
					if (!in.retainedGrainVarCb.empty())
					{
						if (gIdx < in.retainedGrainVarCb.size()) gvCb = static_cast<float>(in.retainedGrainVarCb[gIdx]);
						else oob = true;
					}
					float gvCr = gvCb;
					if (!in.retainedGrainVarCr.empty())
					{
						if (gIdx < in.retainedGrainVarCr.size()) gvCr = static_cast<float>(in.retainedGrainVarCr[gIdx]);
						else oob = true;
					}
					float expFc = 0.0f;
					if (in.explicitFocusChangeCells != nullptr && cIdx < in.explicitFocusChangeCells->size() && (*in.explicitFocusChangeCells)[cIdx] != 0u)
						expFc += 1.0f;
					if (in.explicitDefocusedCells != nullptr && cIdx < in.explicitDefocusedCells->size() && (*in.explicitDefocusedCells)[cIdx] != 0u)
						expFc += 2.0f;
					float sScale = 1.0f;
					if (cIdx < in.cellStepScale.size())
						sScale = static_cast<float>(in.cellStepScale[cIdx]);
					scratchFloatBuf_[cIdx * 4u + 0u] = gvCb;
					scratchFloatBuf_[cIdx * 4u + 1u] = expFc;
					scratchFloatBuf_[cIdx * 4u + 2u] = sScale;
					scratchFloatBuf_[cIdx * 4u + 3u] = gvCr;
				}
			}
			if (oob && standIns != nullptr)
				standIns->Engage(StandInKind::GrainPriorOutOfRange, "TdV2ChromaGpuEngine retainedGrainVar undersized");
			if (!Detail::UploadFloats(gpu, inCellPriorTex_, scratchFloatBuf_.data()))
				return failVisible("TdV2ChromaGpuEngine cellPrior upload failed", StandInKind::GpuDispatchFailed);
			cellPriorTex = inCellPriorTex_;
		}
		const int priorComps = cellPriorTex->params.format ? cellPriorTex->params.format->num_components : 2;
		const float uPriorHasStep = (priorComps >= 3) ? 1.0f : 0.0f;
		const float uPriorHasCrGrain = (priorComps >= 4) ? 1.0f : 0.0f;

		pl_tex faceMaskTex = in.faceMaskTex;
		bool hasFaceMask = (faceMaskTex != nullptr);
		size_t cpuFaceMasked = 0;
		if (!hasFaceMask && in.faceMask != nullptr && !in.faceMask->empty())
		{
			if (in.faceMask->size() != numCells && standIns != nullptr)
				standIns->Engage(StandInKind::FaceMaskSizeMismatch, "TdV2ChromaGpuEngine faceMask size mismatch");
			scratchFloatBuf_.assign(numCells, 0.0f);
			for (size_t i = 0; i < numCells; ++i)
			{
				if (i >= in.faceMask->size() || (*in.faceMask)[i] != 0u) { scratchFloatBuf_[i] = 1.0f; ++cpuFaceMasked; }
			}
			if (cpuFaceMasked > 0)
			{
				if (!Detail::EnsureTex(gpu, inFaceMaskTex_, cw, ch, fmtR32, true, false, true, false) ||
				    !Detail::UploadFloats(gpu, inFaceMaskTex_, scratchFloatBuf_.data()))
					return failVisible("TdV2ChromaGpuEngine faceMask upload failed", StandInKind::GpuDispatchFailed);
				faceMaskTex = inFaceMaskTex_;
				hasFaceMask = true;
			}
		}
		const float uHasFaceMask = hasFaceMask ? 1.0f : 0.0f;
		pl_tex faceMaskBind = hasFaceMask ? faceMaskTex : sc.warpedUv;

		pl_tex fastObjMaskTex = in.fastObjectMaskTex;
		bool hasFastObjMask = (fastObjMaskTex != nullptr);
		size_t cpuFastObjMasked = 0;
		if (!hasFastObjMask && in.fastObjectMask != nullptr && !in.fastObjectMask->empty())
		{
			scratchFloatBuf_.assign(numCells, 0.0f);
			for (size_t i = 0; i < numCells; ++i)
			{
				if (i < in.fastObjectMask->size() && (*in.fastObjectMask)[i] != 0u)
				{
					scratchFloatBuf_[i] = 1.0f;
					++cpuFastObjMasked;
				}
			}
			if (cpuFastObjMasked > 0)
			{
				if (!Detail::EnsureTex(gpu, inFastObjectMaskTex_, cw, ch, fmtR32, true, false, true, false) ||
				    !Detail::UploadFloats(gpu, inFastObjectMaskTex_, scratchFloatBuf_.data()))
					return failVisible("TdV2ChromaGpuEngine fastObjectMask upload failed", StandInKind::GpuDispatchFailed);
				fastObjMaskTex = inFastObjectMaskTex_;
				hasFastObjMask = true;
			}
		}
		const float uHasFastObjMask = hasFastObjMask ? 1.0f : 0.0f;
		const float uEnableTrajDilation = cfg_.enableTrajectoryMotionDilation ? 1.0f : 0.0f;
		out.fastObjectMaskedCells = cpuFastObjMasked;
		if (hasFastObjMask && standIns != nullptr)
			standIns->Engage(StandInKind::FastObjectMaskActive, "TdV2ChromaGpuEngine fastObjectMask hard-0 veto active");
		// P-TD C8/C8b (owner 12-05 O2): without an upstream chroma split the fine band stays untouched (per-frame L+M-only).
		const bool chromaSplitAvailable = (in.hasCleanSplit && in.cleanUvTex != nullptr);
		const bool realTimeLmOnly = cfg_.realTimeLmOnly || !chromaSplitAvailable;
		const float uRealTimeLmOnly = realTimeLmOnly ? 1.0f : 0.0f;
		out.realTimeLmOnlyActive = realTimeLmOnly;
		out.noSplitFineBandUntouched = !chromaSplitAvailable;
		if (!chromaSplitAvailable && standIns != nullptr)
			standIns->Engage(StandInKind::NoSplitFineBandUntouched, "TdV2ChromaGpuEngine no chroma split: fine band untouched");
		if (cfg_.realTimeLmOnly && standIns != nullptr)
			standIns->Engage(StandInKind::RealTimeLmOnlyActive, "TdV2ChromaGpuEngine realTimeLmOnly L+M tier active (H untouched, Layer-4 skipped)");

		const ChromaStaticPhysics& phys = GetChromaStaticPhysics();
		const BandWhiteNoiseGains& gains = phys.gains;
		const double midPeak = phys.midPeak;
		const double a2PeakMidSq = phys.a2PeakMidSq;

		const float uK = static_cast<float>(K);
		const float uEstimator = static_cast<float>(static_cast<int>(cfg_.estimator));
		const float uRefSlot0 = (K > 0) ? static_cast<float>(refSpecs[0].motionSlot) : 0.0f;
		const float uRefSlot1 = (K > 1) ? static_cast<float>(refSpecs[1].motionSlot) : 1.0f;
		const float uRefSlot2 = (K > 2) ? static_cast<float>(refSpecs[2].motionSlot) : 2.0f;
		const float uRefRole0 = (K > 0) ? static_cast<float>(refSpecs[0].refRole) : 0.0f;
		const float uRefRole1 = (K > 1) ? static_cast<float>(refSpecs[1].refRole) : 1.0f;
		const float uRefRole2 = (K > 2) ? static_cast<float>(refSpecs[2].refRole) : 2.0f;
		const float uExact0 = (K > 0 && refSpecs[0].isExactCopy) ? 1.0f : 0.0f;
		const float uExact1 = (K > 1 && refSpecs[1].isExactCopy) ? 1.0f : 0.0f;
		const float uExact2 = (K > 2 && refSpecs[2].isExactCopy) ? 1.0f : 0.0f;
		const float uHasSplit = (in.hasCleanSplit && in.cleanUvTex != nullptr) ? 1.0f : 0.0f;
		const float uEnableHuber = cfg_.enablePerCornerHuber ? 1.0f : 0.0f;
		const float uA2Valid = a2.stats.valid ? 1.0f : 0.0f;
		const float uA2Sent = a2.stats.valid ? static_cast<float>(a2.stats.sigmaSentSq) : 0.0f;
		const float uA2Zero = a2.stats.valid ? static_cast<float>(a2.stats.sigmaZeroSq) : 0.0f;
		const float uA2Total = a2.stats.valid ? static_cast<float>(a2.stats.totalVar) : 0.0f;
		const float uMidCode = static_cast<float>(std::ldexp(1.0, cfg_.sourceBits - 1));
		const float uPsdLow = static_cast<float>(in.psdShape.bandShareLow);
		const float uPsdMid = static_cast<float>(in.psdShape.bandShareMid);
		const float uPsdFine = static_cast<float>(in.psdShape.bandShareFine);
		const float uFadeKeep = static_cast<float>(effFadeKeep);

		const int chax0 = (std::max)(0, (std::min)(cHalfW, cActive.x0 / 2));
		const int chay0 = (std::max)(0, (std::min)(cHalfH, cActive.y0 / 2));
		const int chax1 = (std::max)(chax0, (std::min)(cHalfW, (cActive.x1 + 1) / 2));
		const int chay1 = (std::max)(chay0, (std::min)(cHalfH, (cActive.y1 + 1) / 2));
		const float uCHAx0 = static_cast<float>(chax0), uCHAy0 = static_cast<float>(chay0);
		const float uCHAx1 = static_cast<float>(chax1), uCHAy1 = static_cast<float>(chay1);
		const int cHalfGx = Detail::GroupsFor(cHalfW, 16);
		const int cHalfGy = Detail::GroupsFor(cHalfH, 16);

		const bool phaseAEarlyOut = cfg_.enablePhaseATileEarlyOut;
		const bool checkerboardStats = cfg_.enableCheckerboardCellStats;
		const bool bilinearWarp = (cfg_.preset == Preset::RealTime) && cfg_.enableBilinearHardwareWarp;
		const bool norm16ChromaMH = (sc.curMH != nullptr && sc.curMH->params.format != nullptr &&
		                             sc.curMH->params.format->type == PL_FMT_UNORM &&
		                             sc.curMH->params.format->component_depth[0] == 16);
		out.usedNorm16ChromaMH = norm16ChromaMH;

		const bool hasLumaFocusTex = (in.lumaFocusMapTex != nullptr &&
		                              in.lumaFocusMapTex->params.w == cw &&
		                              in.lumaFocusMapTex->params.h == ch);
		const bool hasCpuLumaFocus = (!hasLumaFocusTex &&
		                              ((in.lumaBokehFocusConf != nullptr && in.lumaBokehFocusConf->size() == numCells) ||
		                               (in.lumaFocusChangeCells != nullptr && in.lumaFocusChangeCells->size() == numCells)));
		const bool reuseLumaFocusMap = hasLumaFocusTex || hasCpuLumaFocus;
		const bool useChromaFocusMap = cfg_.enableFocusMapBokehGate || reuseLumaFocusMap;
		out.reusedLumaFocusMap = reuseLumaFocusMap;

		const ChromaCoreHeaderKey coreHdrKey{
			in.lumaW, in.lumaH, cw, ch, cellPx,
			cW, cH, cHalfW, cHalfH, cSubX, cSubY, dSubX, dSubY,
			cfg_.sourceBits,
			coarseOnly, halfChromaL, norm16ChromaL, norm16ChromaMH,
			phaseAEarlyOut, checkerboardStats, bilinearWarp,
			cfg_.enableAqStepScaling, cfg_.enableActiveCornerHuberRenorm,
			cfg_.enableFocusMapBokehGate, useChromaFocusMap
		};
		if (!chromaCoreHeaderCache_.valid || !(chromaCoreHeaderCache_.key == coreHdrKey))
		{
			chromaCoreHeaderCache_.Clear();
			chromaCoreHeaderCache_.valid = true;
			chromaCoreHeaderCache_.key = coreHdrKey;
			chromaCoreHeaderCache_.coarseSigmaX = kUnidentifiedChromaSigmaLumaPx / static_cast<double>(cSubX);
			chromaCoreHeaderCache_.coarseSigmaY = kUnidentifiedChromaSigmaLumaPx / static_cast<double>(cSubY);
			chromaCoreHeaderCache_.coarseRadX = VpUnit::BandFromBase::BandRadius(chromaCoreHeaderCache_.coarseSigmaX);
			chromaCoreHeaderCache_.coarseRadY = VpUnit::BandFromBase::BandRadius(chromaCoreHeaderCache_.coarseSigmaY);
			chromaCoreHeaderCache_.effLowGain = gains.low;
			chromaCoreHeaderCache_.effLowOrigin = gains.originLow;
			if (coarseOnly)
			{
				const auto gxCoarse = VpUnit::BandFromBase::Taps<double>(chromaCoreHeaderCache_.coarseSigmaX, 3.0, true, 0.0);
				const auto gyCoarse = VpUnit::BandFromBase::Taps<double>(chromaCoreHeaderCache_.coarseSigmaY, 3.0, true, 0.0);
				double sumX2 = 0.0, sumY2 = 0.0;
				for (double v : gxCoarse) sumX2 += v * v;
				for (double v : gyCoarse) sumY2 += v * v;
				chromaCoreHeaderCache_.effLowGain = sumX2 * sumY2;
				const double g0X = !gxCoarse.empty() ? gxCoarse[gxCoarse.size() >> 1u] : 0.0;
				const double g0Y = !gyCoarse.empty() ? gyCoarse[gyCoarse.size() >> 1u] : 0.0;
				chromaCoreHeaderCache_.effLowOrigin = g0X * g0Y;
			}
			chromaCoreHeaderCache_.staticGeom = Detail::StaticGeomDefines(in.lumaW, in.lumaH, cw, ch, cellPx);
			std::string cg = chromaCoreHeaderCache_.staticGeom;
			cg += VpvGpu::DefineInt("TD_CH_W", cW);
			cg += VpvGpu::DefineInt("TD_CH_H", cH);
			cg += VpvGpu::DefineInt("TD_CH_HALF_W", cHalfW);
			cg += VpvGpu::DefineInt("TD_CH_HALF_H", cHalfH);
			cg += VpvGpu::DefineInt("TD_CSUB_X", cSubX);
			cg += VpvGpu::DefineInt("TD_CSUB_Y", cSubY);
			cg += VpvGpu::DefineInt("TD_DSUB_X", dSubX);
			cg += VpvGpu::DefineInt("TD_DSUB_Y", dSubY);
			chromaCoreHeaderCache_.chromaGeom = std::move(cg);

			std::string opt3;
			if (norm16ChromaL)
			{
				opt3 += VpvGpu::DefineInt("TD_BAND_NORM16", 1);
				opt3 += VpvGpu::Define("TD_NORM16_PEAK", PeakCodeForBits(cfg_.sourceBits));
			}
			if (norm16ChromaMH)
				opt3 += VpvGpu::DefineInt("TD_CH_MH_NORM16", 1);
			if (halfChromaL)
				opt3 += VpvGpu::DefineInt("TD_CH_HALF_L", 1);
			if (phaseAEarlyOut)
				opt3 += VpvGpu::DefineInt("TD_PHASE_A_EARLY_OUT", 1);
			chromaCoreHeaderCache_.chOpt3Defines = std::move(opt3);
		}
		const std::string& staticGeom = chromaCoreHeaderCache_.staticGeom;
		const std::string& chromaGeom = chromaCoreHeaderCache_.chromaGeom;
		const std::string& chOpt3Defines = chromaCoreHeaderCache_.chOpt3Defines;
		auto getChromaGeomCoreHdr = [&]() -> const std::string&
		{
			if (chromaCoreHeaderCache_.chromaGeomCoreHdr.empty())
				chromaCoreHeaderCache_.chromaGeomCoreHdr = chromaGeom + Shaders::kCoreHelpers;
			return chromaCoreHeaderCache_.chromaGeomCoreHdr;
		};
		auto getC4GeomSitedHdr = [&]() -> const std::string&
		{
			if (chromaCoreHeaderCache_.c4GeomSitedHdr.empty())
				chromaCoreHeaderCache_.c4GeomSitedHdr = chromaGeom + Shaders::kCoreHelpers + ChromaShaders::kSitedCoordHelpers;
			return chromaCoreHeaderCache_.c4GeomSitedHdr;
		};

		if (renderKeyArmed_)
			paramSsboPool_.BeginRenderFrame(armedRenderKey_);
		else
			paramSsboPool_.BeginFrame();
		int dispatches = 0;
		auto runPass = [&](const char* desc, const std::string& hdr, const char* body,
		                   const pl_shader_desc* descs, int nDescs,
		                   const pl_shader_var* vars, int nVars,
		                   int gx, int gy, int gw = 16, int gh = 16, size_t shmem = 0) -> bool
		{
			if (!VpvGpu::PassWithParamSsboOverflow(gpu, dispatch, paramSsboPool_, desc, hdr, body, descs, nDescs, vars, nVars, gx, gy, shmem, gw, gh))
				return false;
			++dispatches;
			return true;
		};

		const int cGx = Detail::GroupsFor(cW, 16);
		const int cGy = Detail::GroupsFor(cH, 16);

		// ---- PASS C0 (Optional): Reduce Delivered Chroma -> Coded Grid (0 dispatches when coded == delivered YUV!) ----
		auto reduceIfNeeded = [&](pl_tex srcTex, bool srcIsRgb, pl_tex dstScratch, pl_tex& outCodedTex) -> bool
		{
			const bool alreadyCodedYuv = (!srcIsRgb && srcTex->params.w == cW && srcTex->params.h == cH &&
			                              effCodedSub == delivSub);
			if (alreadyCodedYuv || (!srcIsRgb && srcTex->params.w == cW && srcTex->params.h == cH))
			{
				outCodedTex = srcTex; // Exact identity: zero reduction dispatches!
				return true;
			}
			if (dstScratch == nullptr)
				return false;
			std::string& rHdr = chromaCoreHeaderCache_.reduceHdr[srcIsRgb ? 1u : 0u];
			if (rHdr.empty())
			{
				rHdr = chromaGeom;
				rHdr += VpvGpu::DefineInt("TD_REDUCE_FROM_RGB", srcIsRgb ? 1 : 0);
				rHdr += Shaders::kCoreHelpers;
				rHdr += ChromaShaders::kPassChromaReduceHeader;
			}
			pl_shader_desc dr[2] = {
				VpvGpu::Sampled("src_deliv", srcTex),
				VpvGpu::Storage("dst_coded", dstScratch)
			};
			pl_shader_var vr[12] = {
				VpvGpu::Var("u_dax0", &uDAx0), VpvGpu::Var("u_day0", &uDAy0),
				VpvGpu::Var("u_dax1", &uDAx1), VpvGpu::Var("u_day1", &uDAy1),
				VpvGpu::Var("u_cshift_x", &uCShiftX), VpvGpu::Var("u_cshift_y", &uCShiftY),
				VpvGpu::Var("u_dshift_x", &uDShiftX), VpvGpu::Var("u_dshift_y", &uDShiftY),
				VpvGpu::Var("u_kr", &uKr), VpvGpu::Var("u_kg", &uKg), VpvGpu::Var("u_kb", &uKb),
				VpvGpu::Var("u_mid_code", &uMidCode)
			};
			if (!runPass(srcIsRgb ? "td_v2_c0_reduce_rgb" : "td_v2_c0_reduce_yuv", rHdr,
			             ChromaShaders::kPassChromaReduce, dr, 2, vr, 12, cGx, cGy))
			{
				return false;
			}
			outCodedTex = dstScratch;
			return true;
		};

		pl_tex codedRecTex = nullptr;
		if (!reduceIfNeeded(in.receivedTex, isRgb, sc.reducedRec, codedRecTex))
			return failVisible("td_v2_c0_reduce current received chroma failed", StandInKind::GpuDispatchFailed);

		pl_tex codedCleanTex = codedRecTex;
		if (in.hasCleanSplit && in.cleanUvTex != nullptr)
		{
			if (!reduceIfNeeded(in.cleanUvTex, false, sc.reducedClean, codedCleanTex))
				return failVisible("td_v2_c0_reduce current clean chroma failed", StandInKind::GpuDispatchFailed);
		}
		else if (standIns != nullptr)
		{
			standIns->Engage(StandInKind::P10gGrainSeparator, "TdV2ChromaGpuEngine no upstream chroma split");
		}

		int anchorSlotK = -1;
		for (int k = 0; k < K; ++k)
			if (refSpecs[static_cast<size_t>(k)].refRole == static_cast<int>(RefRole::PrevPeak2))
				anchorSlotK = k;

		// ---- Motion Gate (Pass 3A: directly reuse Luma's motionGate when provided & role-aligned, else run kPass1MotionGate!) ----
		bool canReuseLumaMg = (in.lumaMotionGateTex != nullptr &&
		                       in.lumaMotionGateTex->params.w == 3 * cw &&
		                       in.lumaMotionGateTex->params.h == ch);
		if (canReuseLumaMg && in.lumaRefRoles != nullptr && in.lumaActiveRefCount > 0)
		{
			if (in.lumaActiveRefCount < K)
				canReuseLumaMg = false;
			else
			{
				for (int k = 0; k < K; ++k)
				{
					const int rInt = refSpecs[static_cast<size_t>(k)].refRole;
					const RefRole cRole = (rInt == 0) ? RefRole::PrevPeak
						: ((rInt == 1) ? RefRole::NextPeak : ((rInt == 2) ? RefRole::PrevPeak2 : RefRole::Carry));
					if (in.lumaRefRoles[k] != cRole)
					{
						canReuseLumaMg = false;
						break;
					}
				}
			}
		}
		// When anchor veto will run on chroma's own Pass 1 motion gate, stage Pass 1 into sc.diagCr
		// (same 3*cw x ch RGBA32F, unused until C2B) so td_v2_c1e_anchor_veto samples motion_gate_src
		// and writes write-only motion_gate_dst (sc.motionGate) without READWRITE UAV or an extra copy pass.
		pl_tex pass1MgDst = (anchorSlotK >= 0) ? sc.diagCr : sc.motionGate;
		pl_tex activeMotionGateTex = canReuseLumaMg ? in.lumaMotionGateTex : pass1MgDst;
		out.reusedLumaMotionGate = canReuseLumaMg;
		if (!canReuseLumaMg)
		{
			const float uFrameSpan0 = static_cast<float>((K > 0) ? NormalizeFrameSpan(refSpecs[0].frameSpan) : 1);
			const float uFrameSpan1 = static_cast<float>((K > 1) ? NormalizeFrameSpan(refSpecs[1].frameSpan) : 1);
			const float uFrameSpan2 = static_cast<float>((K > 2) ? NormalizeFrameSpan(refSpecs[2].frameSpan) : 1);
			pl_tex fastObjBind = hasFastObjMask ? fastObjMaskTex : sc.ownGrain;
			if (chromaCoreHeaderCache_.mgHdr.empty())
			{
				std::string mgHdr = staticGeom;
				mgHdr += VpvGpu::DefineInt("TD_CLS_OBJECT", static_cast<int>(RegionMotionClass::Object));
				mgHdr += VpvGpu::DefineInt("TD_CLS_OVERLAY", static_cast<int>(RegionMotionClass::Overlay));
				mgHdr += VpvGpu::DefineInt("TD_CLS_DYN_TEX", static_cast<int>(RegionMotionClass::DynamicTexture));
				mgHdr += VpvGpu::DefineInt("TD_MAX_TRAJ_CELLS", kMaxTrajectoryDilationCells);
				mgHdr += VpvGpu::Define("TD_STILL_SPEED", kStillObjectSpeedPx);
				mgHdr += VpvGpu::Define("TD_FAST_CUTOFF", kFastObjectCutoffPx);
				mgHdr += VpvGpu::Define("TD_FAST_FINE_CUTOFF", kFastFineCutoffPx);
				mgHdr += VpvGpu::Define("TD_HARD_FB_OCCLUSION_PX", kHardFbOcclusionPx);
				mgHdr += Shaders::kCoreHelpers;
				mgHdr += Shaders::kPass1MotionGateHeader;
				chromaCoreHeaderCache_.mgHdr = std::move(mgHdr);
			}
			pl_shader_desc dmg[4] = {
				VpvGpu::Sampled("motion_vec", motionVecTex),
				VpvGpu::Sampled("motion_meta", motionMetaTex),
				VpvGpu::Sampled("fast_object_mask", fastObjBind),
				VpvGpu::Storage("motion_gate", pass1MgDst)
			};
			const float uEnableEvidenceMotionGate = cfg_.enableEvidenceMotionGate ? 1.0f : 0.0f;
			pl_shader_var vmg[13] = {
				VpvGpu::Var("u_k", &uK),
				VpvGpu::Var("u_ref_motion_slot_0", &uRefSlot0),
				VpvGpu::Var("u_ref_motion_slot_1", &uRefSlot1),
				VpvGpu::Var("u_ref_motion_slot_2", &uRefSlot2),
				VpvGpu::Var("u_frame_span_0", &uFrameSpan0),
				VpvGpu::Var("u_frame_span_1", &uFrameSpan1),
				VpvGpu::Var("u_frame_span_2", &uFrameSpan2),
				VpvGpu::Var("u_motion_meta_has_conf", &uMotionMetaHasConf),
				VpvGpu::Var("u_motion_meta_has_fb", &uMotionMetaHasFb),
				VpvGpu::Var("u_enable_hard_fb_gate", &uEnableHardFbGate),
				VpvGpu::Var("u_enable_traj_dilation", &uEnableTrajDilation),
				VpvGpu::Var("u_has_fast_obj_mask", &uHasFastObjMask),
				VpvGpu::Var("u_enable_evidence_motion_gate", &uEnableEvidenceMotionGate)
			};
			if (!runPass("td_v2_c1_motion_gate", chromaCoreHeaderCache_.mgHdr, Shaders::kPass1MotionGate, dmg, 4, vmg, 13,
			             Detail::GroupsFor(K * cw, 16), Detail::GroupsFor(ch, 16), 16, 16))
			{
				return failVisible("td_v2_c1_motion_gate dispatch failed", StandInKind::GpuDispatchFailed);
			}
		}

		// ---- PASS C1B/C1C Helper: Packed Separable L/M/H Band Split (or SC-07 Half-Res L + Full-Res M/H, or Branch-A Coarse-Only) ----
		if (standIns != nullptr)
			standIns->Engage(StandInKind::BandMemoW2);
		const int rBase = phys.rBase;
		const int rFine = phys.rFine;
		const int rChHBase = phys.rChHBase;
		const double coarseSigmaX = chromaCoreHeaderCache_.coarseSigmaX;
		const double coarseSigmaY = chromaCoreHeaderCache_.coarseSigmaY;
		const int coarseRadX = chromaCoreHeaderCache_.coarseRadX;
		const int coarseRadY = chromaCoreHeaderCache_.coarseRadY;
		const double effLowGain = chromaCoreHeaderCache_.effLowGain;
		const double effLowOrigin = chromaCoreHeaderCache_.effLowOrigin;
		const float uCoarseOnly = coarseOnly ? 1.0f : 0.0f;
		const float uCoarseSigmaX = static_cast<float>(coarseSigmaX);
		const float uCoarseSigmaY = static_cast<float>(coarseSigmaY);
		const float uCoarseRadX = static_cast<float>(coarseRadX);
		const float uCoarseRadY = static_cast<float>(coarseRadY);
		if (!coarseOnly)
		{
			if (halfChromaL)
			{
				if (chromaCoreHeaderCache_.cFineDownHdr.empty())
				{
					chromaCoreHeaderCache_.cFineDownHdr = chromaGeom + chOpt3Defines + Shaders::CachedFineTapHeader() +
						Shaders::kCoreHelpers + ChromaShaders::kChromaLFetchHelper + ChromaShaders::kPassChromaFineDownHeader;
				}
				if (chromaCoreHeaderCache_.cHalfL2DHdr.empty())
				{
					chromaCoreHeaderCache_.cHalfL2DHdr = chromaGeom + chOpt3Defines + ChromaShaders::CachedChromaHalfBaseTapHeader() +
						Shaders::kCoreHelpers + ChromaShaders::kChromaLFetchHelper + ChromaShaders::kPassChromaHalfL2DHeader;
				}
			}
			else
			{
				if (chromaCoreHeaderCache_.cBandHdrH.empty())
				{
					const std::string& cBandTaps = ChromaShaders::CachedChromaBandTapsHeader();
					chromaCoreHeaderCache_.cBandHdrH = chromaGeom + chOpt3Defines + cBandTaps +
						Shaders::kCoreHelpers + ChromaShaders::kChromaLFetchHelper + ChromaShaders::kPassChromaBandHHeader;
					chromaCoreHeaderCache_.cBandHdrV = chromaGeom + chOpt3Defines + cBandTaps +
						Shaders::kCoreHelpers + ChromaShaders::kChromaLFetchHelper + ChromaShaders::kPassChromaBandVHeader;
				}
			}
		}
		const size_t shBandH = static_cast<size_t>(16 * (16 + 2 * rBase + 1)) * 2u * sizeof(float);
		const size_t shBandV = (static_cast<size_t>((16 + 2 * rBase) * 17) + static_cast<size_t>((16 + 2 * rFine) * 17)) * 2u * sizeof(float);
		const size_t chFineTile = static_cast<size_t>(16 + 2 * rFine);
		const size_t shChFineDown = (chFineTile * (chFineTile + 1u) + chFineTile * 17u) * 2u * sizeof(float);
		const size_t chHalfTile = static_cast<size_t>(16 + 2 * rChHBase);
		const size_t shChHalfL = (chHalfTile * (chHalfTile + 1u) + chHalfTile * 17u) * 2u * sizeof(float);

		auto runChromaBands = [&](pl_tex srcUv, pl_tex dstL, pl_tex dstMH) -> bool
		{
			if (coarseOnly)
			{
				const std::string& cCoarseHdr = getChromaGeomCoreHdr();
				pl_shader_var rch[7] = {
					VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
					VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
					VpvGpu::Var("u_coarse_sigma_x", &uCoarseSigmaX),
					VpvGpu::Var("u_coarse_rad_x", &uCoarseRadX),
					VpvGpu::Var("u_mid_code", &uMidCodeAnchor)
				};
				pl_shader_desc dch[2] = {
					VpvGpu::Sampled("src_uv", srcUv),
					VpvGpu::Storage("tmp_cb", sc.bandTmpCb)
				};
				if (!runPass("td_v2_c1_coarse_h", cCoarseHdr, ChromaShaders::kPassChromaCoarseH, dch, 2, rch, 7, cGx, cGy))
					return false;
				pl_shader_var rcv[7] = {
					VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
					VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
					VpvGpu::Var("u_coarse_sigma_y", &uCoarseSigmaY),
					VpvGpu::Var("u_coarse_rad_y", &uCoarseRadY),
					VpvGpu::Var("u_mid_code", &uMidCodeAnchor)
				};
				pl_shader_desc dcv[3] = {
					VpvGpu::Sampled("tmp_cb", sc.bandTmpCb),
					VpvGpu::Storage("bands_l", dstL),
					VpvGpu::Storage("bands_mh", dstMH)
				};
				return runPass("td_v2_c1_coarse_v", cCoarseHdr, ChromaShaders::kPassChromaCoarseV, dcv, 3, rcv, 7, cGx, cGy);
			}
			if (halfChromaL)
			{
				// SC-07: 1-pass full coded-res G_fine (M/H full res!) + 2x2 downsample -> 1-pass 2D half-res L!
				pl_shader_var rvF[9] = {
					VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
					VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
					VpvGpu::Var("u_chax0", &uCHAx0), VpvGpu::Var("u_chay0", &uCHAy0),
					VpvGpu::Var("u_chax1", &uCHAx1), VpvGpu::Var("u_chay1", &uCHAy1),
					VpvGpu::Var("u_mid_code", &uMidCodeAnchor)
				};
				pl_shader_desc df[3] = {
					VpvGpu::Sampled("src_uv", srcUv),
					VpvGpu::Storage("bands_mh", dstMH),
					VpvGpu::Storage("half_area_out", sc.halfAreaTmp)
				};
				if (!runPass("td_v2_c1_fine_down", chromaCoreHeaderCache_.cFineDownHdr, ChromaShaders::kPassChromaFineDown, df, 3, rvF, 9, cGx, cGy, 16, 16, shChFineDown))
					return false;
				pl_shader_var rvH[4] = {
					VpvGpu::Var("u_chax0", &uCHAx0), VpvGpu::Var("u_chay0", &uCHAy0),
					VpvGpu::Var("u_chax1", &uCHAx1), VpvGpu::Var("u_chay1", &uCHAy1)
				};
				pl_shader_desc dh2[2] = {
					VpvGpu::Sampled("half_area_in", sc.halfAreaTmp),
					VpvGpu::Storage("bands_l", dstL)
				};
				return runPass("td_v2_c1_half_l_2d", chromaCoreHeaderCache_.cHalfL2DHdr, ChromaShaders::kPassChromaHalfL2D, dh2, 2, rvH, 4, cHalfGx, cHalfGy, 16, 16, shChHalfL);
			}
			pl_shader_var rv[5] = {
				VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
				VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
				VpvGpu::Var("u_mid_code", &uMidCodeAnchor)
			};
			pl_shader_desc dh[2] = {
				VpvGpu::Sampled("src_uv", srcUv),
				VpvGpu::Storage("tmp_cb", sc.bandTmpCb)
			};
			if (!runPass("td_v2_c1_band_h", chromaCoreHeaderCache_.cBandHdrH, ChromaShaders::kPassChromaBandH, dh, 2, rv, 5, cGx, cGy, 16, 16, shBandH))
				return false;
			pl_shader_desc dv[4] = {
				VpvGpu::Sampled("src_uv", srcUv),
				VpvGpu::Sampled("tmp_cb", sc.bandTmpCb),
				VpvGpu::Storage("bands_l", dstL),
				VpvGpu::Storage("bands_mh", dstMH)
			};
			return runPass("td_v2_c1_band_v", chromaCoreHeaderCache_.cBandHdrV, ChromaShaders::kPassChromaBandV, dv, 4, rv, 5, cGx, cGy, 16, 16, shBandV);
		};

		if (!runChromaBands(codedCleanTex, sc.curL, sc.curMH))
			return failVisible("td_v2_c1_band current chroma failed", StandInKind::GpuDispatchFailed);

		// ---- PASS C1A + C1B/C: Warp each reference + Band Split ----
		if (chromaCoreHeaderCache_.cWarpHdr.empty())
		{
			chromaCoreHeaderCache_.cWarpHdr = chromaGeom +
				(phaseAEarlyOut ? VpvGpu::DefineInt("TD_PHASE_A_EARLY_OUT", 1) : std::string()) +
				(bilinearWarp ? VpvGpu::DefineInt("TD_BILINEAR_WARP", 1) : std::string()) +
				VpvGpu::DefineInt("TD_CLS_CAMERA", static_cast<int>(RegionMotionClass::Camera)) +
				Shaders::kCoreHelpers + ChromaShaders::kSitedCoordHelpers + ChromaShaders::kPassChromaWarpHeader;
		}
		const size_t shChWarp = (24u * 25u * 2u + 64u + 7u) * sizeof(float);
		int curFlagsSlot = 0;
		for (int k = K - 1; k >= 0; --k)
		{
			const ChromaRefSpec& rSpec = refSpecs[static_cast<size_t>(k)];
			pl_tex refCodedTex = nullptr;
			if (!reduceIfNeeded(rSpec.tex, false, sc.reducedRef, refCodedTex))
				return failVisible("td_v2_c0_reduce ref chroma failed", StandInKind::GpuDispatchFailed);

			const bool isFirst = (k == K - 1);
			const int dstSlot = isFirst ? 0 : (1 - curFlagsSlot);
			const int srcSlot = isFirst ? 1 : curFlagsSlot;
			const bool sameRefCur = (refCodedTex == codedCleanTex);
			const float uRefIdx = static_cast<float>(k);
			const float uMotSlot = static_cast<float>(rSpec.motionSlot);
			const float uFlagsClear = isFirst ? 1.0f : 0.0f;
			const float uSameRefCur = sameRefCur ? 1.0f : 0.0f;
			const float uUseH = rSpec.cameraHomography.valid ? 1.0f : 0.0f;
			const float uH[9] = {
				static_cast<float>(rSpec.cameraHomography.h[0]),
				static_cast<float>(rSpec.cameraHomography.h[1]),
				static_cast<float>(rSpec.cameraHomography.h[2]),
				static_cast<float>(rSpec.cameraHomography.h[3]),
				static_cast<float>(rSpec.cameraHomography.h[4]),
				static_cast<float>(rSpec.cameraHomography.h[5]),
				static_cast<float>(rSpec.cameraHomography.h[6]),
				static_cast<float>(rSpec.cameraHomography.h[7]),
				static_cast<float>(rSpec.cameraHomography.h[8])
			};

			pl_shader_desc dw[7] = {
				VpvGpu::Sampled("ref_uv", refCodedTex),
				VpvGpu::Sampled("cur_uv", sameRefCur ? sc.diagFlags : codedCleanTex),
				VpvGpu::Sampled("motion_vec", motionVecTex),
				VpvGpu::Sampled("motion_meta", motionMetaTex),
				VpvGpu::Sampled("ref_flags_in", sc.refFlags[srcSlot]),
				VpvGpu::Storage("warped_uv", sc.warpedUv),
				VpvGpu::Storage("ref_flags_out", sc.refFlags[dstSlot])
			};
			const float uEnableSmoothWarp = cfg_.enableSmoothWarpVectors ? 1.0f : 0.0f;
			pl_shader_var wv[21] = {
				VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
				VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
				VpvGpu::Var("u_cshift_x", &uCShiftX), VpvGpu::Var("u_cshift_y", &uCShiftY),
				VpvGpu::Var("u_ref_idx", &uRefIdx), VpvGpu::Var("u_motion_slot", &uMotSlot),
				VpvGpu::Var("u_flags_clear", &uFlagsClear), VpvGpu::Var("u_same_ref_cur", &uSameRefCur),
				VpvGpu::Var("u_use_homography", &uUseH),
				VpvGpu::Var("u_enable_smooth_warp", &uEnableSmoothWarp),
				VpvGpu::Var("u_h0", &uH[0]), VpvGpu::Var("u_h1", &uH[1]), VpvGpu::Var("u_h2", &uH[2]),
				VpvGpu::Var("u_h3", &uH[3]), VpvGpu::Var("u_h4", &uH[4]), VpvGpu::Var("u_h5", &uH[5]),
				VpvGpu::Var("u_h6", &uH[6]), VpvGpu::Var("u_h7", &uH[7]), VpvGpu::Var("u_h8", &uH[8])
			};
			if (!runPass("td_v2_c1_warp", chromaCoreHeaderCache_.cWarpHdr, ChromaShaders::kPassChromaWarp, dw, 7, wv, 21, cGx, cGy, 16, 16, shChWarp))
				return failVisible("td_v2_c1_warp dispatch failed", StandInKind::GpuDispatchFailed);
			curFlagsSlot = dstSlot;

			if (!runChromaBands(sc.warpedUv, sc.refL[k], sc.refMH[k]))
				return failVisible("td_v2_c1_band ref chroma failed", StandInKind::GpuDispatchFailed);
		}
		pl_tex finalFlagsTex = sc.refFlags[curFlagsSlot];

		// Plan 6.6 / CHR-HIGH-3 / RED-BUG-6 (`cfg_.chromaReuseLumaWeights`):
		// Never apply on Branch A (`coarseOnly == true`), strictly map chroma refs by RefRole,
		// and ALWAYS compute chroma's own residual variance (sc.diagCb/Cr) & blockOwnU without requiring lumaCellDiagCTex!
		const bool reuseLumaWeightsGpu =
			!coarseOnly &&
			cfg_.chromaReuseLumaWeights &&
			in.lumaCellWeightsTex != nullptr &&
			in.lumaCellWeightsTex->params.w == 3 * cw && in.lumaCellWeightsTex->params.h == ch;
		int lumaSlotForChroma[3] = { -1, -1, -1 };
		if (reuseLumaWeightsGpu || canReuseLumaMg)
		{
			const int lumaK = (in.lumaRefRoles != nullptr && in.lumaActiveRefCount > 0)
				? (std::min)(in.lumaActiveRefCount, 3)
				: 3;
			for (int k = 0; k < K; ++k)
			{
				// PROD-GPU-BUG-3: Canonical RefRole (0=PrevPeak, 1=NextPeak, 2=PrevPeak2, 3=Carry).
				const int rInt = refSpecs[static_cast<size_t>(k)].refRole;
				const RefRole cRole = (rInt == 0) ? RefRole::PrevPeak
					: ((rInt == 1) ? RefRole::NextPeak : ((rInt == 2) ? RefRole::PrevPeak2 : RefRole::Carry));
				if (in.lumaRefRoles != nullptr && in.lumaActiveRefCount > 0)
				{
					for (int lk = 0; lk < lumaK; ++lk)
					{
						if (in.lumaRefRoles[lk] == cRole)
						{
							lumaSlotForChroma[k] = lk;
							break;
						}
					}
				}
				else if (k < 3)
				{
					lumaSlotForChroma[k] = k;
				}
			}
		}
		const float uReuseLumaWeights = reuseLumaWeightsGpu ? 1.0f : 0.0f;
		// Pass 3A: True lean chromaReuseLumaWeights fast-path skips C2A / C2EB / C2B + GPU-CPU sync stall completely!
		const bool leanLumaReuseGpu =
			reuseLumaWeightsGpu &&
			cfg_.enableLeanChromaLumaReuse &&
			in.lumaCellDiagCTex != nullptr &&
			in.lumaCellDiagCTex->params.w == 3 * cw && in.lumaCellDiagCTex->params.h == ch;
		const float uLeanLumaReuse = leanLumaReuseGpu ? 1.0f : 0.0f;
		out.usedLeanLumaReuse = leanLumaReuseGpu;
		if (leanLumaReuseGpu && standIns != nullptr)
			standIns->Engage(StandInKind::ChromaLeanLumaReuse, "TdV2ChromaGpuEngine lean luma-weight reuse (C2 stats & solve skipped)");
		const double maxAllowedStepScale = cfg_.enableAqStepScaling ? kCellStepScaleMax : 1.0;

		// Derived physics for standalone chroma focus guard (CHR-MEDIUM-3) & M+H activity classification (CHR-HIGH-1).
		const double dScaleCh = DepthScale(cfg_.sourceBits);
		const double baseQuantVarCh = (dScaleCh * dScaleCh) / 12.0;
		const double stepNoiseVarCh = a2.stats.valid ? (std::max)(0.0, a2.stats.totalVar) : 0.0;
		const double effNoiseVarCh = (std::max)(baseQuantVarCh, stepNoiseVarCh);
		const double gainMD3Ch = phys.gainMD3;
		const double structureFloorCh = 2.0 * gainMD3Ch * effNoiseVarCh;
		const double fSharpCh = phys.fSharp;
		const double fShiftDeltaCh = phys.fShiftDelta;
		const float uStepNoiseVarCh = static_cast<float>(stepNoiseVarCh > 0.0 ? effNoiseVarCh : 0.0);
		const float uStructureFloorCh = static_cast<float>(structureFloorCh);
		const float uRawExplicitFocus = (in.explicitFocusChangeCells != nullptr) ? 1.0f : 0.0f;
		const float uHasExplicitFocus = (in.explicitFocusChangeCells != nullptr || useChromaFocusMap) ? 1.0f : 0.0f;
		const float uActivityTexFloor = static_cast<float>(2.0 * (gains.mid + gains.fine) * baseQuantVarCh);
		const float uPoolRL = static_cast<float>(cfg_.PoolRadiusForBand(0));
		const float uPoolRM = static_cast<float>(cfg_.PoolRadiusForBand(1));
		const float uPoolRH = static_cast<float>(cfg_.PoolRadiusForBand(2));
		const float uEnableEb = cfg_.enableEmpiricalBayesShrinkage ? 1.0f : 0.0f;
		const float uUseA2ePrior = (!in.hasStepPrior && cfg_.enableA2eEmpiricalPrior && !in.transformIdentified8x8) ? 1.0f : 0.0f;
		const float uUseEmpiricalU = (cfg_.enableA2eEmpiricalPrior && (coarseOnly || !in.transformIdentified8x8)) ? 1.0f : 0.0f;

		const bool sameCleanRec = (codedCleanTex == codedRecTex);
		const float uSameCleanRec = sameCleanRec ? 1.0f : 0.0f;
		const float uLumaSlot0 = static_cast<float>(lumaSlotForChroma[0]);
		const float uLumaSlot1 = static_cast<float>(lumaSlotForChroma[1]);
		const float uLumaSlot2 = static_cast<float>(lumaSlotForChroma[2]);

		// ---- P-TD2 D1: CHR-HIGH-4 anchor held-out veto (GPU mirror of TdV2Chroma.cpp; Cb only). Zeroes the anchor ref's gates in the gate texture. ----
		bool vetoCountWritten = false;
		const bool wantVetoCount = out.readbackCellDiagnostics || cfg_.enableGpuCounterSummary;
		if (anchorSlotK >= 0)
		{
			const double vetoQuant = baseQuantVarCh;
			const float uAnchorK = static_cast<float>(anchorSlotK);
			const int mgAnchorSlot = (canReuseLumaMg && lumaSlotForChroma[anchorSlotK] >= 0)
				? lumaSlotForChroma[anchorSlotK]
				: anchorSlotK;
			const int mgSlot0 = (canReuseLumaMg && lumaSlotForChroma[0] >= 0) ? lumaSlotForChroma[0] : 0;
			const int mgSlot1 = (canReuseLumaMg && lumaSlotForChroma[1] >= 0) ? lumaSlotForChroma[1] : 1;
			const int mgSlot2 = (canReuseLumaMg && lumaSlotForChroma[2] >= 0) ? lumaSlotForChroma[2] : 2;
			const float uMgSlot0 = static_cast<float>(mgSlot0);
			const float uMgSlot1 = static_cast<float>(mgSlot1);
			const float uMgSlot2 = static_cast<float>(mgSlot2);
			const float uMgAnchorK = static_cast<float>(mgAnchorSlot);
			const float uAvMidFloor = static_cast<float>(kAnchorHeldOutMidFloorFactor * gains.mid * vetoQuant);
			const float uAvCorrArea = static_cast<float>(2.0 * kDctPi * VpUnit::BandFromBase::kSigmaFine * VpUnit::BandFromBase::kSigmaFine);
			const float uAvNccCap = static_cast<float>(kAnchorHeldOutNccCap);
			const float uAvNccGamma = static_cast<float>(std::sqrt(kHuberKneeSq));
			const float uAvKappa = static_cast<float>(ClampPixelBoundKappa(cfg_.pixelBoundKappa));
			const float uAvQuant = static_cast<float>(vetoQuant);
			const float uAvGainLow = static_cast<float>(gains.low);
			const float uAvStepMin = static_cast<float>(kCellStepScaleMin);
			const float uAvStepMax = static_cast<float>(maxAllowedStepScale);
			std::string& avHdr = chromaCoreHeaderCache_.anchorVetoHdr;
			if (avHdr.empty())
				avHdr = chromaGeom + chOpt3Defines + Shaders::kCoreHelpers + ChromaShaders::kChromaLFetchHelper +
				        ChromaShaders::kPassChromaAnchorVetoHeader;
			pl_shader_desc dav[9] = {
				VpvGpu::Sampled("cur_l", sc.curL), VpvGpu::Sampled("cur_mh", sc.curMH),
				VpvGpu::Sampled("ref_l", sc.refL[anchorSlotK]), VpvGpu::Sampled("ref_mh", sc.refMH[anchorSlotK]),
				VpvGpu::Sampled("ref_flags", finalFlagsTex), VpvGpu::Sampled("cell_prior", cellPriorTex),
				VpvGpu::Sampled("motion_gate_src", activeMotionGateTex),
				VpvGpu::Storage("motion_gate_dst", sc.motionGate),
				VpvGpu::Storage("veto_flag", sc.statsCr) // sc.statsCr is free until C2A (and unused on the lean path)
			};
			const float uEnableAsymBlindCAv = cfg_.enableAsymmetricBlindC ? 1.0f : 0.0f;
			pl_shader_var vav[26] = {
				VpvGpu::Var("u_anchor_k", &uAnchorK),
				VpvGpu::Var("u_mg_anchor_k", &uMgAnchorK),
				VpvGpu::Var("u_mg_slot0", &uMgSlot0),
				VpvGpu::Var("u_mg_slot1", &uMgSlot1),
				VpvGpu::Var("u_mg_slot2", &uMgSlot2),
				VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0), VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
				VpvGpu::Var("u_chax0", &uCHAx0), VpvGpu::Var("u_chay0", &uCHAy0), VpvGpu::Var("u_chax1", &uCHAx1), VpvGpu::Var("u_chay1", &uCHAy1),
				VpvGpu::Var("u_coarse_only", &uCoarseOnly), VpvGpu::Var("u_cell_prior_has_step_scale", &uPriorHasStep),
				VpvGpu::Var("u_mid_floor", &uAvMidFloor), VpvGpu::Var("u_corr_area", &uAvCorrArea),
				VpvGpu::Var("u_ncc_cap", &uAvNccCap), VpvGpu::Var("u_ncc_gamma", &uAvNccGamma), VpvGpu::Var("u_limit_kappa", &uAvKappa),
				VpvGpu::Var("u_step_noise_var", &uStepNoiseVarCh), VpvGpu::Var("u_quant_var", &uAvQuant),
				VpvGpu::Var("u_gain_low", &uAvGainLow), VpvGpu::Var("u_step_scale_min", &uAvStepMin), VpvGpu::Var("u_step_scale_max", &uAvStepMax),
				VpvGpu::Var("u_enable_asym_blind_c", &uEnableAsymBlindCAv)
			};
			const size_t shAv = (64u * 4u + 64u) * sizeof(float);
			if (!runPass("td_v2_c1e_anchor_veto", avHdr, ChromaShaders::kPassChromaAnchorVeto, dav, 9, vav, 26, cw, ch, 8, 8, shAv))
				return failVisible("td_v2_c1e_anchor_veto dispatch failed", StandInKind::GpuDispatchFailed);
			activeMotionGateTex = sc.motionGate;
			if (wantVetoCount)
			{
				if (!Detail::EnsureTex(gpu, chCounterSummaryTex_, kChCounterTexW, 1, fmtRGBA32, true, true, false, true))
					return failVisible("TdV2ChromaGpuEngine chCounterSummaryTex_ alloc failed", StandInKind::GpuDispatchFailed);
				std::string& avcHdr = chromaCoreHeaderCache_.anchorVetoCountHdr;
				if (avcHdr.empty())
					avcHdr = chromaGeom + ChromaShaders::kPassChromaAnchorVetoCountHeader;
				pl_shader_desc davc[2] = {
					VpvGpu::Sampled("veto_flag", sc.statsCr),
					VpvGpu::Storage("counter_summary", chCounterSummaryTex_)
				};
				if (!runPass("td_v2_c1f_anchor_veto_count", avcHdr, ChromaShaders::kPassChromaAnchorVetoCount, davc, 2, nullptr, 0,
				             1, 1, 16, 16, 256u * sizeof(float)))
					return failVisible("td_v2_c1f_anchor_veto_count dispatch failed", StandInKind::GpuDispatchFailed);
				vetoCountWritten = true;
			}
		}

		// ---- PASS C1-FOCUS (Milestone 2B): Standalone Chroma Focus & Bokeh Map (SKIPPED when Luma focus map reused!) ----
		pl_tex activeFocusMapTex = nullptr;
		if (reuseLumaFocusMap)
		{
			if (hasLumaFocusTex)
			{
				activeFocusMapTex = in.lumaFocusMapTex;
			}
			else
			{
				if (!Detail::EnsureTex(gpu, inLumaFocusMapTex_, cw, ch, fmtRGBA32, true, false, true, false))
					return failVisible("TdV2ChromaGpuEngine inLumaFocusMapTex_ alloc failed", StandInKind::GpuDispatchFailed);
				scratchFloatBuf_.resize(numCells * 4u);
				for (size_t ci = 0; ci < numCells; ++ci)
				{
					const bool fc = (in.lumaFocusChangeCells != nullptr && ci < in.lumaFocusChangeCells->size() &&
					                 (*in.lumaFocusChangeCells)[ci] != 0u) ||
					                (in.explicitFocusChangeCells != nullptr && ci < in.explicitFocusChangeCells->size() &&
					                 (*in.explicitFocusChangeCells)[ci] != 0u);
					const bool def = (in.explicitDefocusedCells != nullptr && ci < in.explicitDefocusedCells->size() &&
					                  (*in.explicitDefocusedCells)[ci] != 0u);
					float bConf = def ? 0.0f : 1.0f;
					float nf = 0.0f;
					if (!def)
					{
						if (in.lumaBokehFocusConf != nullptr && ci < in.lumaBokehFocusConf->size())
						{
							const double v = (*in.lumaBokehFocusConf)[ci];
							if (!std::isfinite(v)) { bConf = 0.0f; nf = 1.0f; }
							else bConf = static_cast<float>(RampMath::Clamp01(v));
						}
						else if (in.p11FocusConfidence != nullptr && ci < in.p11FocusConfidence->size())
						{
							const double v = (*in.p11FocusConfidence)[ci];
							if (!std::isfinite(v)) { bConf = 0.0f; nf = 1.0f; }
							else if (v >= 0.0) bConf = static_cast<float>(EvaluateBokehFocusGateH(v, true));
						}
					}
					scratchFloatBuf_[ci * 4u + 0u] = fc ? 1.0f : 0.0f;
					scratchFloatBuf_[ci * 4u + 1u] = bConf;
					scratchFloatBuf_[ci * 4u + 2u] = def ? 1.0f : 0.0f;
					scratchFloatBuf_[ci * 4u + 3u] = nf;
				}
				if (!Detail::UploadFloats(gpu, inLumaFocusMapTex_, scratchFloatBuf_.data()))
					return failVisible("TdV2ChromaGpuEngine inLumaFocusMapTex_ upload failed", StandInKind::GpuDispatchFailed);
				activeFocusMapTex = inLumaFocusMapTex_;
			}
		}
		else if (useChromaFocusMap)
		{
			if (!Detail::EnsureTex(gpu, chFocusMapTex_, cw, ch, fmtRGBA32, true, true, false, false))
				return failVisible("TdV2ChromaGpuEngine chFocusMapTex_ alloc failed", StandInKind::GpuDispatchFailed);
			bool hasP11Cpu = (in.p11FocusConfidence != nullptr && !in.p11FocusConfidence->empty());
			if (hasP11Cpu)
			{
				if (!Detail::EnsureTex(gpu, inP11FocusTex_, cw, ch, fmtR32, true, false, true, false))
					return failVisible("TdV2ChromaGpuEngine inP11FocusTex_ alloc failed", StandInKind::GpuDispatchFailed);
				scratchFloatBuf_.assign(numCells, -1.0f);
				const size_t nCopy = (std::min)(numCells, in.p11FocusConfidence->size());
				for (size_t ci = 0; ci < nCopy; ++ci)
					scratchFloatBuf_[ci] = static_cast<float>((*in.p11FocusConfidence)[ci]);
				if (!Detail::UploadFloats(gpu, inP11FocusTex_, scratchFloatBuf_.data()))
					return failVisible("TdV2ChromaGpuEngine inP11FocusTex_ upload failed", StandInKind::GpuDispatchFailed);
			}
			const float uHasP11Focus = hasP11Cpu ? 1.0f : 0.0f;
			pl_tex p11Bind = hasP11Cpu ? inP11FocusTex_ : cellPriorTex;
			if (chromaCoreHeaderCache_.cFocusHdr.empty())
			{
				std::string cfHdr = chromaGeom + chOpt3Defines;
				cfHdr += VpvGpu::Define("TD_GAIN_MID", gains.mid);
				cfHdr += VpvGpu::Define("TD_GAIN_D3", gains.d3);
				cfHdr += VpvGpu::Define("TD_F_SHARP", fSharpCh);
				cfHdr += VpvGpu::Define("TD_F_DEFOCUS", phys.fDefocus);
				cfHdr += VpvGpu::Define("TD_F_SHIFT_DELTA", fShiftDeltaCh);
				cfHdr += VpvGpu::Define("TD_HM_PEAK", midPeak);
				cfHdr += VpvGpu::Define("TD_PIXEL_BOUND_SIGMA", phys.pixelBoundSigma);
				cfHdr += VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVarCh);
				cfHdr += VpvGpu::Define("TD_STEP_SCALE_MIN", kCellStepScaleMin);
				cfHdr += VpvGpu::Define("TD_STEP_SCALE_MAX", maxAllowedStepScale);
				cfHdr += VpvGpu::Define("TD_BOKEH_FOCUS_LO", kBokehFocusLo);
				cfHdr += VpvGpu::Define("TD_BOKEH_FOCUS_HI", kBokehFocusHi);
				cfHdr += Shaders::kCoreHelpers;
				cfHdr += ChromaShaders::kChromaLFetchHelper;
				cfHdr += ChromaShaders::kSitedCoordHelpers;
				cfHdr += ChromaShaders::kPassChromaFocusEvalHeader;
				chromaCoreHeaderCache_.cFocusHdr = std::move(cfHdr);
			}
			pl_shader_desc dcf[12] = {
				VpvGpu::Sampled("cur_l", sc.curL), VpvGpu::Sampled("cur_mh", sc.curMH),
				VpvGpu::Sampled("ref_l_0", sc.refL[0]), VpvGpu::Sampled("ref_l_1", sc.refL[1]), VpvGpu::Sampled("ref_l_2", sc.refL[2]),
				VpvGpu::Sampled("ref_mh_0", sc.refMH[0]), VpvGpu::Sampled("ref_mh_1", sc.refMH[1]), VpvGpu::Sampled("ref_mh_2", sc.refMH[2]),
				VpvGpu::Sampled("cell_prior", cellPriorTex),
				VpvGpu::Sampled("p11_focus_in", p11Bind),
				VpvGpu::Storage("ch_focus_map", chFocusMapTex_)
			};
			pl_shader_var vcf[15] = {
				VpvGpu::Var("u_k", &uK),
				VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
				VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
				VpvGpu::Var("u_chax0", &uCHAx0), VpvGpu::Var("u_chay0", &uCHAy0),
				VpvGpu::Var("u_chax1", &uCHAx1), VpvGpu::Var("u_chay1", &uCHAy1),
				VpvGpu::Var("u_cshift_x", &uCShiftX), VpvGpu::Var("u_cshift_y", &uCShiftY),
				VpvGpu::Var("u_has_explicit_focus", &uRawExplicitFocus),
				VpvGpu::Var("u_coarse_only", &uCoarseOnly),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uPriorHasStep),
				VpvGpu::Var("u_step_noise_var", &uStepNoiseVarCh)
			};
			pl_shader_var vcfAll[17] = {
				vcf[0], vcf[1], vcf[2], vcf[3], vcf[4], vcf[5], vcf[6], vcf[7], vcf[8], vcf[9], vcf[10],
				vcf[11], vcf[12], vcf[13], vcf[14],
				VpvGpu::Var("u_structure_floor", &uStructureFloorCh),
				VpvGpu::Var("u_has_p11_focus", &uHasP11Focus)
			};
			if (!runPass("td_v2_c1_focus_eval", chromaCoreHeaderCache_.cFocusHdr, ChromaShaders::kPassChromaFocusEval,
			             dcf, 11, vcfAll, 17, cw, ch, 8, 8, 1600u * sizeof(float)))
				return failVisible("td_v2_c1_focus_eval dispatch failed", StandInKind::GpuDispatchFailed);
			activeFocusMapTex = chFocusMapTex_;
		}

		if (!leanLumaReuseGpu)
		{
		const bool chAsymBlindC = cfg_.enableAsymmetricBlindC;
		const float uEnableAsymBlindC = chAsymBlindC ? 1.0f : 0.0f;
		const int ebPriorW = chAsymBlindC ? (6 * kMaxChromaGpuRefs) : 6;
		const int ebScratchH = chAsymBlindC ? (2 * kMaxChromaGpuRefs * ch) : (2 * ch);
		const int chEbHistH = chAsymBlindC ? (12 * kMaxChromaGpuRefs) : 12;
		// Always ensure ebPriorTex_ (6x2 or 18x2 RGBA32F), ebScratchTex_ (3*cw x 2*ch or 6*ch), chProjIrTex_ & chRefEnergyTex_ are allocated!
		if (!Detail::EnsureTex(gpu, ebPriorTex_, ebPriorW, 2, fmtRGBA32, true, true, true, true) ||
		    !Detail::EnsureTex(gpu, ebScratchTex_, 3 * cw, ebScratchH, fmtRGBA32, true, true, false, false) ||
		    !Detail::EnsureTex(gpu, chProjIrTex_, 2 * cw, 2 * ch, fmtRGBA32, true, true, false, false) ||
		    !Detail::EnsureTex(gpu, chRefEnergyTex_, 2 * cw, 2 * ch, fmtRGBA32, true, true, false, false))
			return failVisible("TdV2ChromaGpuEngine ebPrior/ebScratch/chProjIr/chRefEnergy alloc failed", StandInKind::GpuDispatchFailed);

		// ---- PASS C2A: LDS Cell-Moment Reduction + Standalone Focus Fallback for Cb & Cr ----
		{
			if (chromaCoreHeaderCache_.c2aHdr.empty())
			{
				std::string c2aHdr = chromaGeom + chOpt3Defines;
				if (checkerboardStats)
					c2aHdr += VpvGpu::DefineInt("TD_CHECKERBOARD_STATS", 1);
				if (useChromaFocusMap)
					c2aHdr += VpvGpu::DefineInt("TD_USE_CHROMA_FOCUS_MAP", 1);
				c2aHdr += VpvGpu::Define("TD_GAIN_MID", gains.mid);
				c2aHdr += VpvGpu::Define("TD_GAIN_D3", gains.d3);
				c2aHdr += VpvGpu::Define("TD_F_SHARP", fSharpCh);
				c2aHdr += VpvGpu::Define("TD_F_SHIFT_DELTA", fShiftDeltaCh);
				c2aHdr += VpvGpu::Define("TD_HM_PEAK", midPeak);
				c2aHdr += VpvGpu::Define("TD_PIXEL_BOUND_SIGMA", phys.pixelBoundSigma);
				c2aHdr += VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVarCh);
				c2aHdr += VpvGpu::Define("TD_STEP_SCALE_MIN", kCellStepScaleMin);
				c2aHdr += VpvGpu::Define("TD_STEP_SCALE_MAX", maxAllowedStepScale);
				c2aHdr += Shaders::kCoreHelpers;
				c2aHdr += ChromaShaders::kChromaLFetchHelper;
				c2aHdr += ChromaShaders::kSitedCoordHelpers;
				c2aHdr += ChromaShaders::kPassChromaCellStatsHeader;
				chromaCoreHeaderCache_.c2aHdr = std::move(c2aHdr);
			}
			pl_shader_desc d2a[21] = {};
			int nD2a = 0;
			d2a[nD2a++] = VpvGpu::Sampled("cur_l", sc.curL);
			d2a[nD2a++] = VpvGpu::Sampled("cur_mh", sc.curMH);
			d2a[nD2a++] = VpvGpu::Sampled("ref_l_0", sc.refL[0]);
			d2a[nD2a++] = VpvGpu::Sampled("ref_l_1", sc.refL[1]);
			d2a[nD2a++] = VpvGpu::Sampled("ref_l_2", sc.refL[2]);
			d2a[nD2a++] = VpvGpu::Sampled("ref_mh_0", sc.refMH[0]);
			d2a[nD2a++] = VpvGpu::Sampled("ref_mh_1", sc.refMH[1]);
			d2a[nD2a++] = VpvGpu::Sampled("ref_mh_2", sc.refMH[2]);
			d2a[nD2a++] = VpvGpu::Sampled("ref_flags", finalFlagsTex);
			d2a[nD2a++] = VpvGpu::Sampled("motion_gate", activeMotionGateTex);
			d2a[nD2a++] = VpvGpu::Sampled("cell_prior", cellPriorTex);
			d2a[nD2a++] = VpvGpu::Sampled("face_mask", faceMaskBind);
			d2a[nD2a++] = VpvGpu::Sampled("rec_uv", codedRecTex);
			d2a[nD2a++] = VpvGpu::Sampled("cur_uv", sameCleanRec ? sc.weightsCb : codedCleanTex);
			if (useChromaFocusMap)
				d2a[nD2a++] = VpvGpu::Sampled("ch_focus_map", activeFocusMapTex); // SRV #15 (<= 16 CS 5.0 samplers!)
			d2a[nD2a++] = VpvGpu::Storage("cell_stats_cb", sc.statsCb);
			d2a[nD2a++] = VpvGpu::Storage("cell_stats_cr", sc.statsCr);
			d2a[nD2a++] = VpvGpu::Storage("cell_own_grain", sc.ownGrain);
			d2a[nD2a++] = VpvGpu::Storage("warp_diag", dstWarpDiag);
			d2a[nD2a++] = VpvGpu::Storage("proj_ir", chProjIrTex_);
			d2a[nD2a++] = VpvGpu::Storage("ch_ref_energy", chRefEnergyTex_);
			pl_shader_var v2a[22] = {
				VpvGpu::Var("u_k", &uK),
				VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
				VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
				VpvGpu::Var("u_chax0", &uCHAx0), VpvGpu::Var("u_chay0", &uCHAy0),
				VpvGpu::Var("u_chax1", &uCHAx1), VpvGpu::Var("u_chay1", &uCHAy1),
				VpvGpu::Var("u_cshift_x", &uCShiftX), VpvGpu::Var("u_cshift_y", &uCShiftY),
				VpvGpu::Var("u_has_face_mask", &uHasFaceMask),
				VpvGpu::Var("u_has_clean_split", &uHasSplit),
				VpvGpu::Var("u_same_clean_rec", &uSameCleanRec),
				VpvGpu::Var("u_bokeh_mode", &uBokehMode),
				VpvGpu::Var("u_has_explicit_focus", &uHasExplicitFocus),
				VpvGpu::Var("u_coarse_only", &uCoarseOnly),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uPriorHasStep),
				VpvGpu::Var("u_cell_prior_has_cr_grain", &uPriorHasCrGrain),
				VpvGpu::Var("u_step_noise_var", &uStepNoiseVarCh),
				VpvGpu::Var("u_structure_floor", &uStructureFloorCh),
				VpvGpu::Var("u_realtime_lm_only", &uRealTimeLmOnly)
			};
			const size_t sh2a = (2340u + 480u + 64u + 60u + 8u) * sizeof(float);
			if (!runPass("td_v2_c2a_cell_stats", chromaCoreHeaderCache_.c2aHdr, ChromaShaders::CachedPassChromaCellStatsBody().c_str(), d2a, nD2a, v2a, 22, cw, ch, 8, 8, sh2a))
				return failVisible("td_v2_c2a_cell_stats dispatch failed", StandInKind::GpuDispatchFailed);

			// ---- PASS C2EB (PROD-GPU-BUG-1 / PROD-GPU-BUG-4 / PROD-GPU-BUG-18): Parallel Prep + Radix Q3 + tau^2 ----
			if (chromaCoreHeaderCache_.c2ebPrepHdr.empty())
			{
				std::string c2bCommon = chromaGeom;
				c2bCommon += VpvGpu::Define("TD_GAIN_LOW", effLowGain);
				c2bCommon += VpvGpu::Define("TD_GAIN_MID", gains.mid);
				c2bCommon += VpvGpu::Define("TD_GAIN_FINE", gains.fine);
				c2bCommon += VpvGpu::Define("TD_ORIGIN_LOW", effLowOrigin);
				c2bCommon += VpvGpu::Define("TD_ORIGIN_MID", gains.originMid);
				c2bCommon += VpvGpu::Define("TD_ORIGIN_FINE", gains.originFine);
				c2bCommon += VpvGpu::Define("TD_A2_PEAK_MID_SQ", a2PeakMidSq);
				c2bCommon += VpvGpu::Define("TD_MIN_VAR_RETENTION", TdGuardPort::kMinVarianceRetention);
				c2bCommon += VpvGpu::Define("TD_TRACE_REG", kDefaultTraceRegScale);
				c2bCommon += VpvGpu::Define("TD_SOLVE_FLOOR", kSolveNumericalFloor);
				c2bCommon += VpvGpu::Define("TD_PIVOT_FLOOR", kSolvePivotFloor);
				c2bCommon += VpvGpu::Define("TD_STEP_SCALE_MIN", kCellStepScaleMin);
				c2bCommon += VpvGpu::Define("TD_STEP_SCALE_MAX", maxAllowedStepScale);
				if (bilinearWarp)
					c2bCommon += VpvGpu::DefineInt("TD_BILINEAR_WARP", 1);
				c2bCommon += VpvGpu::Define("TD_BASE_QUANT_VAR", baseQuantVarCh);
				c2bCommon += Shaders::CachedBandTapsHeader();
				c2bCommon += Shaders::kCoreHelpers;
				c2bCommon += Shaders::CachedPass2MergeSolveHeader();
				chromaCoreHeaderCache_.c2ebPrepHdr = c2bCommon + ChromaShaders::kChromaProjIrHelpers;
				chromaCoreHeaderCache_.c2bHdr = c2bCommon +
					(useChromaFocusMap ? VpvGpu::DefineInt("TD_USE_CHROMA_FOCUS_MAP", 1) : std::string()) +
					Shaders::CachedPass2SolverHeader() + ChromaShaders::kChromaProjIrHelpers;
			}

			pl_shader_desc d2ebPrep[11] = {
				VpvGpu::Sampled("cell_stats_cb", sc.statsCb),
				VpvGpu::Sampled("cell_stats_cr", sc.statsCr),
				VpvGpu::Sampled("motion_gate", activeMotionGateTex),
				VpvGpu::Sampled("motion_vec", motionVecTex),
				VpvGpu::Sampled("cell_prior", cellPriorTex),
				VpvGpu::Sampled("face_mask", faceMaskBind),
				VpvGpu::Sampled("cell_own_grain", sc.ownGrain),
				VpvGpu::Sampled("warp_diag", dstWarpDiag),
				VpvGpu::Sampled("proj_ir", chProjIrTex_),
				VpvGpu::Sampled("ch_ref_energy", chRefEnergyTex_),
				VpvGpu::Storage("eb_scratch", ebScratchTex_)
			};
			pl_shader_var v2ebPrep[27] = {
				VpvGpu::Var("u_k", &uK),
				VpvGpu::Var("u_pool_r_l", &uPoolRL), VpvGpu::Var("u_pool_r_m", &uPoolRM), VpvGpu::Var("u_pool_r_h", &uPoolRH),
				VpvGpu::Var("u_ref_role_0", &uRefRole0), VpvGpu::Var("u_ref_role_1", &uRefRole1), VpvGpu::Var("u_ref_role_2", &uRefRole2),
				VpvGpu::Var("u_ref_motion_slot_0", &uRefSlot0), VpvGpu::Var("u_ref_motion_slot_1", &uRefSlot1), VpvGpu::Var("u_ref_motion_slot_2", &uRefSlot2),
				VpvGpu::Var("u_exact_copy_0", &uExact0), VpvGpu::Var("u_exact_copy_1", &uExact1), VpvGpu::Var("u_exact_copy_2", &uExact2),
				VpvGpu::Var("u_has_clean_split", &uHasSplit), VpvGpu::Var("u_bokeh_mode", &uBokehMode),
				VpvGpu::Var("u_has_face_mask", &uHasFaceMask),
				VpvGpu::Var("u_cell_prior_has_cr_grain", &uPriorHasCrGrain),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uPriorHasStep),
				VpvGpu::Var("u_psd_low", &uPsdLow), VpvGpu::Var("u_psd_mid", &uPsdMid), VpvGpu::Var("u_psd_fine", &uPsdFine),
				VpvGpu::Var("u_coarse_only", &uCoarseOnly),
				VpvGpu::Var("u_activity_tex_floor", &uActivityTexFloor),
				VpvGpu::Var("u_realtime_lm_only", &uRealTimeLmOnly),
				VpvGpu::Var("u_a2_valid", &uA2Valid),
				VpvGpu::Var("u_a2_total_var", &uA2Total),
				VpvGpu::Var("u_enable_asym_blind_c", &uEnableAsymBlindC)
			};
			if (!runPass("td_v2_c2eb_prep", chromaCoreHeaderCache_.c2ebPrepHdr, ChromaShaders::CachedPassChromaEbPriorPrepBody().c_str(), d2ebPrep, 11, v2ebPrep, 27,
			             Detail::GroupsFor(cw, 8), Detail::GroupsFor(ch, 8), 8, 8))
				return failVisible("td_v2_c2eb_prep dispatch failed", StandInKind::GpuDispatchFailed);

			// Speedup #2 + M1: In live zero-copy RealTime mode, keep Chroma A2ePriorHistory 100% GPU-resident via
			// kPassChromaEbHistoryUpdate (ZERO mid-frame pl_tex_download/upload sync stall!). Freeze clock on pulldown repeat!
			const bool isAuxChEb = (in.seq == kInvalidBandRingSeq);
			const double chHz = (std::isfinite(cfg_.sourceHz) && cfg_.sourceHz > 0.0) ? cfg_.sourceHz : kDefaultSourceHz;
			if (!in.isPulldownRepeat && !isAuxChEb)
				chElapsedSec_ += (1.0 / chHz);
			const bool useGpuChEbHist = !out.readbackCellDiagnostics && (cfg_.preset == Preset::RealTime);
			bool gpuChHistReady = false;
			if (useGpuChEbHist)
			{
				const bool rgba32Blittable = (fmtRGBA32->caps & PL_FMT_CAP_BLITTABLE) != 0;
				const bool needClear0 = (chEbHistTex_[0] == nullptr || chEbHistTex_[0]->params.w != 32 ||
				                         chEbHistTex_[0]->params.h != chEbHistH || chEbHistTex_[0]->params.blit_dst != rgba32Blittable);
				const bool needClear1 = (chEbHistTex_[1] == nullptr || chEbHistTex_[1]->params.w != 32 ||
				                         chEbHistTex_[1]->params.h != chEbHistH || chEbHistTex_[1]->params.blit_dst != rgba32Blittable);
				if (Detail::EnsureTex(gpu, ebPriorRawTex_, ebPriorW, 2, fmtRGBA32, true, true, false, false) &&
				    Detail::EnsureTex(gpu, chEbHistTex_[0], 32, chEbHistH, fmtRGBA32, true, true, true, false, rgba32Blittable) &&
				    Detail::EnsureTex(gpu, chEbHistTex_[1], 32, chEbHistH, fmtRGBA32, true, true, true, false, rgba32Blittable))
				{
					static const float kZeroChEbHist[32u * 36u * 4u] = {};
					if (needClear0)
						ClearChromaTexZeroRgba32(gpu, chEbHistTex_[0], kZeroChEbHist);
					if (needClear1)
						ClearChromaTexZeroRgba32(gpu, chEbHistTex_[1], kZeroChEbHist);
					gpuChHistReady = true;
				}
			}

			if (chromaCoreHeaderCache_.c2ebRedHdr.empty())
				chromaCoreHeaderCache_.c2ebRedHdr = chromaGeom + ChromaShaders::kPassChromaEbPriorHeader;
			pl_shader_desc d2eb[2] = {
				VpvGpu::Sampled("eb_scratch", ebScratchTex_),
				VpvGpu::Storage("eb_prior", gpuChHistReady ? ebPriorRawTex_ : ebPriorTex_)
			};
			const size_t sh2eb = (256u * 8u + 14u) * sizeof(float);
			if (!runPass("td_v2_c2eb_prior_reduce", chromaCoreHeaderCache_.c2ebRedHdr, ChromaShaders::kPassChromaEbPriorReduce, d2eb, 2, nullptr, 0, ebPriorW, 2, 16, 16, sh2eb))
				return failVisible("td_v2_c2eb_prior_reduce dispatch failed", StandInKind::GpuDispatchFailed);

			if (gpuChHistReady)
			{
				const int srcH = chEbHistSlot_;
				const int dstH = 1 - srcH;
				const bool freezeHist = (effFadeKeep < 1.0) || in.isPulldownRepeat || isAuxChEb;
				const float uResetCut = chEbHistResetPending_ ? 1.0f : 0.0f;
				const float uFreezeHist = freezeHist ? 1.0f : 0.0f;
				const float uElapsedSec = static_cast<float>(chElapsedSec_);
				const float uHorizonSec = static_cast<float>(kA2eHistoryHorizonSec);
				const float uFrameRoleF = static_cast<float>(static_cast<int>(in.frameRole));
				const float uWriteSlot = static_cast<float>(chEbHistWriteIdx_);
				const float uCapFactor = static_cast<float>(kA2eOverEstimateCapFactor);
				const float uEbHistSlots = static_cast<float>(chEbHistH);
				pl_shader_desc dchh[4] = {
					VpvGpu::Sampled("eb_prior_in", ebPriorRawTex_),
					VpvGpu::Sampled("eb_hist_in", chEbHistTex_[srcH]),
					VpvGpu::Storage("eb_hist_out", chEbHistTex_[dstH]),
					VpvGpu::Storage("eb_prior_out", ebPriorTex_)
				};
				pl_shader_var vchh[8] = {
					VpvGpu::Var("u_reset_cut", &uResetCut),
					VpvGpu::Var("u_freeze_hist", &uFreezeHist),
					VpvGpu::Var("u_elapsed_sec", &uElapsedSec),
					VpvGpu::Var("u_horizon_sec", &uHorizonSec),
					VpvGpu::Var("u_frame_role", &uFrameRoleF),
					VpvGpu::Var("u_write_slot", &uWriteSlot),
					VpvGpu::Var("u_cap_factor", &uCapFactor),
					VpvGpu::Var("u_eb_hist_slots", &uEbHistSlots)
				};
				if (!runPass("td_v2_c2eb_hist", getChromaGeomCoreHdr(), ChromaShaders::kPassChromaEbHistoryUpdate,
				             dchh, 4, vchh, 8, 1, 1, chEbHistH, 1))
					return failVisible("td_v2_c2eb_hist dispatch failed", StandInKind::GpuDispatchFailed);
				chEbHistSlot_ = dstH;
				chEbHistResetPending_ = false;
				if (!freezeHist)
					chEbHistWriteIdx_ = (chEbHistWriteIdx_ + 1) & 31;
			}
			else
			{
				// Apply CPU-identical empty-class fallback + temporal rolling-median A2e cap & one-sided K=1 hold on host.
				float ebBuf[18u * 2u * 4u] = {};
				if (!Detail::DownloadFloats(gpu, ebPriorTex_, ebBuf))
					return failVisible("TdV2ChromaGpuEngine ebPriorTex download failed", StandInKind::GpuDispatchFailed);
				const int numRefSlots = chAsymBlindC ? kMaxChromaGpuRefs : 1;
				for (int chIdx = 0; chIdx < 2; ++chIdx)
				{
					const float savedUnsplitG = ebBuf[static_cast<size_t>(chIdx * ebPriorW) * 4u + 3u];
					for (int rSlot = 0; rSlot < numRefSlots; ++rSlot)
					{
						A2ePriorHistory& hist = chAsymBlindC
							? ((chIdx == 0) ? a2eHistoryCbPerRef_[static_cast<size_t>(rSlot)] : a2eHistoryCrPerRef_[static_cast<size_t>(rSlot)])
							: ((chIdx == 0) ? a2eHistoryCb_ : a2eHistoryCr_);
						EmpiricalOwnErrorPrior rawA2e;
						float tauGrid[3][2] = {};
						bool anyV = false;
						for (int b = 0; b < 3; ++b)
						{
							for (int ac = 0; ac < 2; ++ac)
							{
								const size_t idx = static_cast<size_t>(chIdx * ebPriorW + rSlot * 6 + b * 2 + ac) * 4u;
								const float uVal = ebBuf[idx + 0u];
								const float tVal = ebBuf[idx + 1u];
								const float cVal = ebBuf[idx + 2u];
								if (cVal > 0.5f && std::isfinite(uVal) && uVal >= 0.0f)
								{
									rawA2e.U[b][ac] = static_cast<double>(uVal);
									rawA2e.cellCount[b][ac] = static_cast<uint32_t>(Detail::NonNegRoundToSize(cVal));
									tauGrid[b][ac] = (std::isfinite(tVal) && tVal > 0.0f) ? tVal : 0.0f;
									anyV = true;
								}
							}
							if (rawA2e.cellCount[b][0] == 0 && rawA2e.cellCount[b][1] > 0)
								rawA2e.U[b][0] = rawA2e.U[b][1];
							else if (rawA2e.cellCount[b][1] == 0 && rawA2e.cellCount[b][0] > 0)
								rawA2e.U[b][1] = rawA2e.U[b][0];
							if (rawA2e.cellCount[b][0] < 2 && rawA2e.cellCount[b][1] >= 2)
								tauGrid[b][0] = tauGrid[b][1];
							else if (rawA2e.cellCount[b][1] < 2 && rawA2e.cellCount[b][0] >= 2)
								tauGrid[b][1] = tauGrid[b][0];
						}
						rawA2e.valid = anyV;
						const EmpiricalOwnErrorPrior effA2e = hist.ApplyCapAndRecord(
							rawA2e, in.frameRole, cfg_.sourceHz, (effFadeKeep < 1.0) || in.isPulldownRepeat || isAuxChEb, false, in.isPulldownRepeat || isAuxChEb);
						for (int b = 0; b < 3; ++b)
						{
							for (int ac = 0; ac < 2; ++ac)
							{
								const size_t idx = static_cast<size_t>(chIdx * ebPriorW + rSlot * 6 + b * 2 + ac) * 4u;
								const double effU = effA2e.valid ? effA2e.ForBandClass(b, ac) : 0.0;
								const bool cellOk = effA2e.valid && std::isfinite(effU) && effU >= 0.0;
								ebBuf[idx + 0u] = cellOk ? static_cast<float>(effU) : 0.0f;
								ebBuf[idx + 1u] = (cellOk && !effA2e.heldFromHistory && std::isfinite(tauGrid[b][ac]) && tauGrid[b][ac] > 0.0f)
									? tauGrid[b][ac] : 0.0f;
								ebBuf[idx + 2u] = cellOk ? static_cast<float>((std::max<uint32_t>)(1u, effA2e.cellCount[b][ac])) : 0.0f;
								ebBuf[idx + 3u] = (rSlot == 0 && b == 0 && ac == 0) ? savedUnsplitG : 0.0f;
							}
						}
					}
				}
				if (!Detail::UploadFloats(gpu, ebPriorTex_, ebBuf))
					return failVisible("TdV2ChromaGpuEngine ebPriorTex capped upload failed", StandInKind::GpuDispatchFailed);
			}
		}

		// ---- PASS C2B: Chan-Pebay Merge + Chroma cellDiagC/blockOwnU + Active-Set Solve (skipped when reuseLumaWeightsGpu) ----
		{
			float uSolverMode = (cfg_.solverMode == SolverMode::LegacyClipRescale) ? 1.0f : 0.0f;

			pl_shader_desc d2b[17] = {};
			int nD2b = 0;
			d2b[nD2b++] = VpvGpu::Sampled("cell_stats_cb", sc.statsCb);
			d2b[nD2b++] = VpvGpu::Sampled("cell_stats_cr", sc.statsCr);
			d2b[nD2b++] = VpvGpu::Sampled("motion_gate", activeMotionGateTex);
			d2b[nD2b++] = VpvGpu::Sampled("motion_vec", motionVecTex);
			d2b[nD2b++] = VpvGpu::Sampled("cell_prior", cellPriorTex);
			d2b[nD2b++] = VpvGpu::Sampled("face_mask", faceMaskBind);
			d2b[nD2b++] = VpvGpu::Sampled("cell_own_grain", sc.ownGrain);
			d2b[nD2b++] = VpvGpu::Sampled("warp_diag", dstWarpDiag);
			d2b[nD2b++] = VpvGpu::Sampled("eb_prior", ebPriorTex_);
			d2b[nD2b++] = VpvGpu::Sampled("proj_ir", chProjIrTex_);
			d2b[nD2b++] = VpvGpu::Sampled("ch_ref_energy", chRefEnergyTex_);
			if (useChromaFocusMap)
				d2b[nD2b++] = VpvGpu::Sampled("ch_focus_map", activeFocusMapTex); // SRV #12 (<= 16 CS 5.0 samplers!)
			d2b[nD2b++] = VpvGpu::Storage("cell_weights_cb", sc.weightsCb);
			d2b[nD2b++] = VpvGpu::Storage("cell_weights_cr", sc.weightsCr);
			d2b[nD2b++] = VpvGpu::Storage("cell_diag_cb", sc.diagCb);
			d2b[nD2b++] = VpvGpu::Storage("cell_diag_cr", sc.diagCr);
			d2b[nD2b++] = VpvGpu::Storage("cell_diag_flags", dstDiagFlags);
			const float uEnableDpbBankV2 = cfg_.enableDpbDetailBankV2 ? 1.0f : 0.0f;
			pl_shader_var v2b[37] = {
				VpvGpu::Var("u_k", &uK),
				VpvGpu::Var("u_pool_r_l", &uPoolRL), VpvGpu::Var("u_pool_r_m", &uPoolRM), VpvGpu::Var("u_pool_r_h", &uPoolRH),
				VpvGpu::Var("u_estimator", &uEstimator),
				VpvGpu::Var("u_solver_mode", &uSolverMode),
				VpvGpu::Var("u_ref_role_0", &uRefRole0), VpvGpu::Var("u_ref_role_1", &uRefRole1), VpvGpu::Var("u_ref_role_2", &uRefRole2),
				VpvGpu::Var("u_ref_motion_slot_0", &uRefSlot0), VpvGpu::Var("u_ref_motion_slot_1", &uRefSlot1), VpvGpu::Var("u_ref_motion_slot_2", &uRefSlot2),
				VpvGpu::Var("u_exact_copy_0", &uExact0), VpvGpu::Var("u_exact_copy_1", &uExact1), VpvGpu::Var("u_exact_copy_2", &uExact2),
				VpvGpu::Var("u_a2_valid", &uA2Valid), VpvGpu::Var("u_a2_sigma_sent", &uA2Sent), VpvGpu::Var("u_a2_sigma_zero", &uA2Zero),
				VpvGpu::Var("u_a2_total_var", &uA2Total),
				VpvGpu::Var("u_has_clean_split", &uHasSplit), VpvGpu::Var("u_bokeh_mode", &uBokehMode),
				VpvGpu::Var("u_has_face_mask", &uHasFaceMask),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uPriorHasStep),
				VpvGpu::Var("u_cell_prior_has_cr_grain", &uPriorHasCrGrain),
				VpvGpu::Var("u_psd_low", &uPsdLow),
				VpvGpu::Var("u_psd_mid", &uPsdMid),
				VpvGpu::Var("u_psd_fine", &uPsdFine),
				VpvGpu::Var("u_coarse_only", &uCoarseOnly),
				VpvGpu::Var("u_enable_eb", &uEnableEb),
				VpvGpu::Var("u_use_a2e_prior", &uUseA2ePrior),
				VpvGpu::Var("u_use_empirical_u", &uUseEmpiricalU),
				VpvGpu::Var("u_activity_tex_floor", &uActivityTexFloor),
				VpvGpu::Var("u_reuse_luma_weights", &uReuseLumaWeights),
				VpvGpu::Var("u_fade_keep", &uFadeKeep),
				VpvGpu::Var("u_enable_dpb_bank_v2", &uEnableDpbBankV2),
				VpvGpu::Var("u_realtime_lm_only", &uRealTimeLmOnly),
				VpvGpu::Var("u_enable_asym_blind_c", &uEnableAsymBlindC)
			};
			if (!runPass("td_v2_c2b_merge_solve", chromaCoreHeaderCache_.c2bHdr, ChromaShaders::CachedPassChromaMergeSolveBody().c_str(), d2b, nD2b, v2b, 37,
			             Detail::GroupsFor(cw, 8), Detail::GroupsFor(2 * ch, 8), 8, 8))
			{
				return failVisible("td_v2_c2b_merge_solve dispatch failed", StandInKind::GpuDispatchFailed);
			}
		}
		} // end if (!leanLumaReuseGpu)
		else
		{
			// HIGH-NEW-01 (SC-12): Always run ultra-light lean cell diagnostic / non-finite reduction so chroma NaN/Inf
			// in cur_uv, rec_uv, ref_uv, cell_prior, motion_gate, or luma exports NEVER skips cell-level closure or
			// zeroes nonFiniteCells / StandInKind::NonFiniteClosure!
			if (chromaCoreHeaderCache_.c2LdHdr.empty())
			{
				chromaCoreHeaderCache_.c2LdHdr = chromaGeom +
					(useChromaFocusMap ? VpvGpu::DefineInt("TD_USE_CHROMA_FOCUS_MAP", 1) : std::string()) +
					Shaders::kCoreHelpers + ChromaShaders::kSitedCoordHelpers +
					ChromaShaders::kPassChromaLeanDiagHeader;
			}
			pl_shader_desc d2ld[12] = {};
			int nD2ld = 0;
			d2ld[nD2ld++] = VpvGpu::Sampled("ref_flags", finalFlagsTex);
			d2ld[nD2ld++] = VpvGpu::Sampled("motion_gate", activeMotionGateTex);
			d2ld[nD2ld++] = VpvGpu::Sampled("cell_prior", cellPriorTex);
			d2ld[nD2ld++] = VpvGpu::Sampled("face_mask", faceMaskBind);
			d2ld[nD2ld++] = VpvGpu::Sampled("rec_uv", codedRecTex);
			d2ld[nD2ld++] = VpvGpu::Sampled("cur_uv", sameCleanRec ? sc.weightsCb : codedCleanTex);
			d2ld[nD2ld++] = VpvGpu::Sampled("luma_weights", in.lumaCellWeightsTex);
			d2ld[nD2ld++] = VpvGpu::Sampled("luma_diag_c", in.lumaCellDiagCTex);
			if (useChromaFocusMap)
				d2ld[nD2ld++] = VpvGpu::Sampled("ch_focus_map", activeFocusMapTex); // SRV #9 (all Sampled before Storage)
			d2ld[nD2ld++] = VpvGpu::Storage("cell_own_grain", sc.ownGrain);
			d2ld[nD2ld++] = VpvGpu::Storage("warp_diag", dstWarpDiag);
			d2ld[nD2ld++] = VpvGpu::Storage("cell_diag_flags", dstDiagFlags);
			pl_shader_var v2ld[14] = {
				VpvGpu::Var("u_k", &uK),
				VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
				VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
				VpvGpu::Var("u_cshift_x", &uCShiftX), VpvGpu::Var("u_cshift_y", &uCShiftY),
				VpvGpu::Var("u_has_face_mask", &uHasFaceMask),
				VpvGpu::Var("u_same_clean_rec", &uSameCleanRec),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uPriorHasStep),
				VpvGpu::Var("u_cell_prior_has_cr_grain", &uPriorHasCrGrain),
				VpvGpu::Var("u_luma_slot_0", &uLumaSlot0),
				VpvGpu::Var("u_luma_slot_1", &uLumaSlot1),
				VpvGpu::Var("u_luma_slot_2", &uLumaSlot2)
			};
			const size_t sh2ld = 64u * sizeof(uint32_t) + (64u + 64u * 4u) * sizeof(float);
			if (!runPass("td_v2_c2_lean_diag", chromaCoreHeaderCache_.c2LdHdr, ChromaShaders::kPassChromaLeanDiag, d2ld, nD2ld, v2ld, 14, cw, ch, 8, 8, sh2ld))
				return failVisible("td_v2_c2_lean_diag dispatch failed", StandInKind::GpuDispatchFailed);
		}

		// ---- PASS C3: Coded-Grid Chroma Blend + 3-Sigma Huber + Honest Output Limit (TD-U3) ----
		{
			const float uPixelBoundKappa = static_cast<float>(ClampPixelBoundKappa(cfg_.pixelBoundKappa));
			const float uEnableJointBound = cfg_.enableJointCrossBandBound ? 1.0f : 0.0f;

			const int effChK = (std::max)(1, (std::min)(kMaxChromaGpuRefs, K));
			const size_t c3HdrIdx =
				static_cast<size_t>(effChK - 1) * 4u +
				((reuseLumaWeightsGpu ? 1u : 0u) | (leanLumaReuseGpu ? 2u : 0u));
			std::string& c3Hdr = chromaCoreHeaderCache_.c3Hdr[c3HdrIdx];
			if (c3Hdr.empty())
			{
				c3Hdr = chromaGeom + chOpt3Defines;
				c3Hdr += VpvGpu::DefineInt("TD_REF_K", effChK);
				c3Hdr += VpvGpu::DefineInt("TD_CH_REUSE_LUMA", reuseLumaWeightsGpu ? 1 : 0);
				c3Hdr += VpvGpu::DefineInt("TD_CH_LEAN_REUSE", leanLumaReuseGpu ? 1 : 0);
				c3Hdr += VpvGpu::Define("TD_GAIN_LOW", effLowGain);
				c3Hdr += VpvGpu::Define("TD_GAIN_MID", gains.mid);
				c3Hdr += VpvGpu::Define("TD_GAIN_FINE", gains.fine);
				c3Hdr += VpvGpu::Define("TD_HUBER_KNEE_SQ", kHuberKneeSq);
				c3Hdr += VpvGpu::Define("TD_STEP_SCALE_MIN", kCellStepScaleMin);
				c3Hdr += VpvGpu::Define("TD_STEP_SCALE_MAX", maxAllowedStepScale);
				c3Hdr += VpvGpu::DefineInt("TD_ACTIVE_CORNER_HUBER_RENORM", cfg_.enableActiveCornerHuberRenorm ? 1 : 0);
				c3Hdr += Shaders::kCoreHelpers;
				c3Hdr += ChromaShaders::kChromaLFetchHelper;
				c3Hdr += ChromaShaders::kSitedCoordHelpers;
				c3Hdr += R"GLSL(
float td_band_gain(int b) { if (b == 0) return TD_GAIN_LOW; if (b == 1) return TD_GAIN_MID; return TD_GAIN_FINE; }
float td_vec_comp(vec4 v, int k) { if (k == 0) return v.x; if (k == 1) return v.y; return v.z; }
int td_luma_slot(int k) { if (k == 0) return int(round(u_luma_slot_0)); if (k == 1) return int(round(u_luma_slot_1)); return int(round(u_luma_slot_2)); }
)GLSL";
				c3Hdr += ChromaShaders::kPassChromaBlendHeader;
			}

			// RED-BUG-6 + Pass 3A lean reuse + HIGH-NEW-01 + M4-10: bind in.lumaCellWeightsTex on cell_weights_cb,
			// sc.ownGrain (local chroma gradient Huber floor) on idle cell_weights_cr when leanLumaReuseGpu,
			// in.lumaCellDiagCTex on cell_diag_cb, and dstWarpDiag on idle cell_diag_cr (16 SRVs exact, zero aliasing!).
			pl_tex bindWeightsCb = reuseLumaWeightsGpu ? in.lumaCellWeightsTex : sc.weightsCb;
			pl_tex bindWeightsCr = leanLumaReuseGpu ? sc.ownGrain : sc.weightsCr;
			pl_tex bindDiagCb = leanLumaReuseGpu ? in.lumaCellDiagCTex : sc.diagCb;
			pl_tex bindDiagCr = leanLumaReuseGpu ? dstWarpDiag : sc.diagCr;

			pl_shader_desc d3[17] = {
				VpvGpu::Sampled("cur_l", sc.curL), VpvGpu::Sampled("cur_mh", sc.curMH),
				VpvGpu::Sampled("ref_l_0", sc.refL[0]), VpvGpu::Sampled("ref_l_1", sc.refL[1]), VpvGpu::Sampled("ref_l_2", sc.refL[2]),
				VpvGpu::Sampled("ref_mh_0", sc.refMH[0]), VpvGpu::Sampled("ref_mh_1", sc.refMH[1]), VpvGpu::Sampled("ref_mh_2", sc.refMH[2]),
				VpvGpu::Sampled("ref_flags", finalFlagsTex),
				VpvGpu::Sampled("motion_gate", activeMotionGateTex),
				VpvGpu::Sampled("cell_weights_cb", bindWeightsCb), VpvGpu::Sampled("cell_weights_cr", bindWeightsCr),
				VpvGpu::Sampled("cell_diag_cb", bindDiagCb), VpvGpu::Sampled("cell_diag_cr", bindDiagCr),
				VpvGpu::Sampled("cell_prior", cellPriorTex), VpvGpu::Sampled("face_mask", faceMaskBind),
				VpvGpu::Storage("coded_delta_raw", sc.codedDeltaRaw)
			};
			const float uEnableAsymBlindC3 = cfg_.enableAsymmetricBlindC ? 1.0f : 0.0f;
			const int effLumaActiveK = (in.lumaActiveRefCount > 0) ? (std::min)(in.lumaActiveRefCount, 3) : K;
			const float uLumaActiveK = static_cast<float>(effLumaActiveK);
			pl_shader_var v3[28] = {
				VpvGpu::Var("u_k", &uK),
				VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
				VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
				VpvGpu::Var("u_chax0", &uCHAx0), VpvGpu::Var("u_chay0", &uCHAy0),
				VpvGpu::Var("u_chax1", &uCHAx1), VpvGpu::Var("u_chay1", &uCHAy1),
				VpvGpu::Var("u_cshift_x", &uCShiftX), VpvGpu::Var("u_cshift_y", &uCShiftY),
				VpvGpu::Var("u_a2_valid", &uA2Valid), VpvGpu::Var("u_a2_total_var", &uA2Total),
				VpvGpu::Var("u_enable_per_corner_huber", &uEnableHuber),
				VpvGpu::Var("u_has_face_mask", &uHasFaceMask),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uPriorHasStep),
				VpvGpu::Var("u_cell_prior_has_cr_grain", &uPriorHasCrGrain),
				VpvGpu::Var("u_pixel_bound_kappa", &uPixelBoundKappa),
				VpvGpu::Var("u_enable_joint_bound", &uEnableJointBound),
				VpvGpu::Var("u_reuse_luma_weights", &uReuseLumaWeights),
				VpvGpu::Var("u_lean_luma_reuse", &uLeanLumaReuse),
				VpvGpu::Var("u_bokeh_mode", &uBokehMode),
				VpvGpu::Var("u_luma_slot_0", &uLumaSlot0),
				VpvGpu::Var("u_luma_slot_1", &uLumaSlot1),
				VpvGpu::Var("u_luma_slot_2", &uLumaSlot2),
				VpvGpu::Var("u_luma_active_k", &uLumaActiveK),
				VpvGpu::Var("u_realtime_lm_only", &uRealTimeLmOnly),
				VpvGpu::Var("u_enable_asym_blind_c", &uEnableAsymBlindC3)
			};
			const size_t c3Vec4Slots =
				48u + (reuseLumaWeightsGpu ? (leanLumaReuseGpu ? 16u : 0u) : 48u) +
				48u + (leanLumaReuseGpu ? 16u : 48u) +
				(reuseLumaWeightsGpu ? static_cast<size_t>(effChK) * 16u : 0u) + 16u;
			const size_t shC3 = (c3Vec4Slots * 4u + 16u) * sizeof(float);
			if (!runPass("td_v2_c3_blend_bound", c3Hdr, ChromaShaders::CachedPassChromaBlendBoundBody().c_str(), d3, 17, v3, 28, cGx, cGy, 16, 16, shC3))
				return failVisible("td_v2_c3_blend_bound dispatch failed", StandInKind::GpuDispatchFailed);
			if (standIns != nullptr)
				standIns->Engage(StandInKind::TransformUnknownBound);
		}

		// ---- PASS C4 (+ optional C4B L-3 Smooth Layer-4 Guard): Fused LDS Layer-4 TdGuardPort (skipped on SC-11 realTimeLmOnly) ----
		if (realTimeLmOnly)
		{
			pl_tex c4FaceBind = hasFaceMask ? faceMaskTex : sc.bandTmpCb;
			const float uFadeKeepChroma = (reuseLumaWeightsGpu || cfg_.enableDpbDetailBankV2) ? 1.0f : uFadeKeep;
			pl_shader_desc d4lm[7] = {
				VpvGpu::Sampled("coded_delta_raw", sc.codedDeltaRaw),
				VpvGpu::Sampled("cell_prior", cellPriorTex),
				VpvGpu::Sampled("face_mask", c4FaceBind),
				VpvGpu::Sampled("cell_own_grain", sc.ownGrain),
				VpvGpu::Sampled("warp_diag", dstWarpDiag),
				VpvGpu::Storage("out_coded_delta", out.outCodedDeltaTex),
				VpvGpu::Storage("guard_cell", dstGuardCell)
			};
			pl_shader_var v4lm[11] = {
				VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
				VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
				VpvGpu::Var("u_cshift_x", &uCShiftX), VpvGpu::Var("u_cshift_y", &uCShiftY),
				VpvGpu::Var("u_bokeh_mode", &uBokehMode), VpvGpu::Var("u_has_face_mask", &uHasFaceMask),
				VpvGpu::Var("u_cell_prior_has_cr_grain", &uPriorHasCrGrain),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uPriorHasStep),
				VpvGpu::Var("u_fade_keep", &uFadeKeepChroma)
			};
			if (!runPass("td_v2_c4_apply_lm_only", getC4GeomSitedHdr(), ChromaShaders::kPassChromaApplyLmOnly, d4lm, 7, v4lm, 11, cw, ch, 8, 8))
				return failVisible("td_v2_c4_apply_lm_only dispatch failed", StandInKind::GpuDispatchFailed);
		}
		else
		{
			const bool smoothGuard = cfg_.enableSmoothLayer4Guard;
			const float uStoreFineDiff = smoothGuard ? 1.0f : 0.0f;
			const size_t fineTile = static_cast<size_t>(8 + 2 * rFine);
			const size_t shC4 = ((sameCleanRec ? 2u : 3u) * fineTile * fineTile +
			                     (sameCleanRec ? 2u : 3u) * fineTile * 9u +
			                     (smoothGuard ? 0u : 64u) + (sameCleanRec ? 0u : 128u) + 2u) /* P-TD C6: +64 td_cg_inout */ * 2u * sizeof(float);
			const size_t c4HdrIdx = (sameCleanRec ? 1u : 0u) | (smoothGuard ? 2u : 0u);
			std::string& c4Hdr = chromaCoreHeaderCache_.c4Hdr[c4HdrIdx];
			if (c4Hdr.empty())
			{
				c4Hdr = chromaGeom;
				c4Hdr += VpvGpu::DefineInt("TD_SAME_CLEAN_REC", sameCleanRec ? 1 : 0);
				c4Hdr += VpvGpu::DefineInt("TD_CH_STORE_FINE_DIFF", smoothGuard ? 1 : 0);
				c4Hdr += Shaders::CachedFineTapHeader();
				c4Hdr += VpvGpu::Define("TD_GAIN_FINE", gains.fine);
				c4Hdr += VpvGpu::Define("TD_MIN_VAR_RETENTION", TdGuardPort::kMinVarianceRetention);
				c4Hdr += Shaders::kCoreHelpers;
				c4Hdr += Shaders::kGuardAddBackLawGlsl;
				c4Hdr += ChromaShaders::kSitedCoordHelpers;
				c4Hdr += ChromaShaders::kPassChromaGuardHeader;
			}

			// Use sc.bandTmpCb (dead after C1) as dummy face_mask so Pass C4/C4B NEVER alias sc.warpedUv!
			pl_tex c4FaceBind = hasFaceMask ? faceMaskTex : sc.bandTmpCb;
			pl_shader_desc d4[9] = {
				VpvGpu::Sampled("rec_uv", codedRecTex),
				VpvGpu::Sampled("cur_uv", sameCleanRec ? sc.weightsCr : codedCleanTex),
				VpvGpu::Sampled("coded_delta_raw", sc.codedDeltaRaw),
				VpvGpu::Sampled("cell_prior", cellPriorTex),
				VpvGpu::Sampled("face_mask", c4FaceBind),
				VpvGpu::Sampled("cell_own_grain", sc.ownGrain),
				VpvGpu::Sampled("warp_diag", dstWarpDiag),
				VpvGpu::Storage("out_coded_delta", smoothGuard ? sc.warpedUv : out.outCodedDeltaTex),
				VpvGpu::Storage("guard_cell", dstGuardCell)
			};
			// H1 / HIGH-1: When Pass 3C DPB v2 is active (or chroma reuses post-fade Luma weights), NEVER scale post-guard delta!
			const float uFadeKeepChroma = (reuseLumaWeightsGpu || cfg_.enableDpbDetailBankV2) ? 1.0f : uFadeKeep;
			pl_shader_var v4[15] = {
				VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
				VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
				VpvGpu::Var("u_cshift_x", &uCShiftX), VpvGpu::Var("u_cshift_y", &uCShiftY),
				VpvGpu::Var("u_has_clean_split", &uHasSplit), VpvGpu::Var("u_same_clean_rec", &uSameCleanRec),
				VpvGpu::Var("u_bokeh_mode", &uBokehMode), VpvGpu::Var("u_has_face_mask", &uHasFaceMask),
				VpvGpu::Var("u_cell_prior_has_cr_grain", &uPriorHasCrGrain),
				VpvGpu::Var("u_cell_prior_has_step_scale", &uPriorHasStep),
				VpvGpu::Var("u_skip_fine_in_bokeh", &uSkipFineInBokeh),
				VpvGpu::Var("u_fade_keep", &uFadeKeepChroma),
				VpvGpu::Var("u_store_fine_diff", &uStoreFineDiff)
			};
			if (!runPass("td_v2_c4_guard_delta", c4Hdr, ChromaShaders::CachedPassChromaGuardBody().c_str(), d4, 9, v4, 15, cw, ch, 8, 8, shC4))
				return failVisible("td_v2_c4_guard_delta dispatch failed", StandInKind::GpuDispatchFailed);

			if (smoothGuard)
			{
				// Reuse intra-frame scratch sc.statsCb (3*cw x 3*ch RGBA32F, dead after C2B/C3) for C4C -> C4B guard dilation.
				pl_shader_desc d4c[2] = {
					VpvGpu::Sampled("guard_cell", dstGuardCell),
					VpvGpu::Storage("guard_dil_uv", sc.statsCb)
				};
				if (!runPass("td_v2_c4c_dilate_guard", getChromaGeomCoreHdr(),
				             ChromaShaders::kPassChromaDilateGuard, d4c, 2, nullptr, 0,
				             Detail::GroupsFor(cw, 8), Detail::GroupsFor(ch, 8), 8, 8))
					return failVisible("td_v2_c4c_dilate_guard dispatch failed", StandInKind::GpuDispatchFailed);
				pl_shader_desc d4b[8] = {
					VpvGpu::Sampled("coded_delta_raw", sc.codedDeltaRaw),
					VpvGpu::Sampled("fine_diff", sc.warpedUv),
					VpvGpu::Sampled("guard_dil_uv", sc.statsCb),
					VpvGpu::Sampled("cell_prior", cellPriorTex),
					VpvGpu::Sampled("face_mask", c4FaceBind),
					VpvGpu::Sampled("cell_own_grain", sc.ownGrain),
					VpvGpu::Sampled("warp_diag", dstWarpDiag),
					VpvGpu::Storage("out_coded_delta", out.outCodedDeltaTex)
				};
				pl_shader_var v4b[12] = {
					VpvGpu::Var("u_cax0", &uCAx0), VpvGpu::Var("u_cay0", &uCAy0),
					VpvGpu::Var("u_cax1", &uCAx1), VpvGpu::Var("u_cay1", &uCAy1),
					VpvGpu::Var("u_cshift_x", &uCShiftX), VpvGpu::Var("u_cshift_y", &uCShiftY),
					VpvGpu::Var("u_bokeh_mode", &uBokehMode), VpvGpu::Var("u_has_face_mask", &uHasFaceMask),
					VpvGpu::Var("u_cell_prior_has_cr_grain", &uPriorHasCrGrain),
					VpvGpu::Var("u_cell_prior_has_step_scale", &uPriorHasStep),
					VpvGpu::Var("u_skip_fine_in_bokeh", &uSkipFineInBokeh),
					VpvGpu::Var("u_fade_keep", &uFadeKeepChroma)
				};
				if (!runPass("td_v2_c4b_smooth_guard", getC4GeomSitedHdr(), ChromaShaders::kPassChromaSmoothGuard, d4b, 8, v4b, 12, cGx, cGy))
					return failVisible("td_v2_c4b_smooth_guard dispatch failed", StandInKind::GpuDispatchFailed);
			}
			if (standIns != nullptr)
				standIns->Engage(StandInKind::GrainGuardW4c);
		}

		// ---- Optional Zero-Copy GPU Chroma Delta Apply (ZERO CPU roundtrip; post-upsample face/focus/bokeh/non-finite veto parity!) ----
		if (!runZeroCopyApply(false, cellPriorTex, faceMaskBind, dstWarpDiag,
		                      1.0f, uHasFaceMask, 1.0f, uPriorHasCrGrain, uPriorHasStep, dispatches))
			return false;
		if (!updateChromaAnchor(dispatches, codedCleanTex))
			return false;

		out.dispatchCount = dispatches;
		lastDispatchCount_ = dispatches;

		if (out.readbackCellDiagnostics)
		{
			scratchDiagBuf_.resize(numCells * 4u);
			scratchGuardBuf_.resize(numCells * 4u);
			scratchWarpBuf_.resize(numCells * 2u);
			if (!Detail::DownloadFloats(gpu, dstDiagFlags, scratchDiagBuf_.data()) ||
			    !Detail::DownloadFloats(gpu, dstGuardCell, scratchGuardBuf_.data()) ||
			    !Detail::DownloadFloats(gpu, dstWarpDiag, scratchWarpBuf_.data()))
			{
				return failVisible("TdV2ChromaGpuEngine diagnostic download failed", StandInKind::GpuDispatchFailed);
			}
			float vetoBuf[4 * kChCounterTexW] = {};
			if (vetoCountWritten && Detail::DownloadFloats(gpu, chCounterSummaryTex_, vetoBuf))
				out.anchorHeldOutVetoCells = Detail::NonNegRoundToSize(vetoBuf[8]);
			for (size_t i = 0; i < numCells; ++i)
			{
				if (scratchDiagBuf_[i * 4u + 0u] > 0.5f) ++out.focusVetoCells;
				const bool nfDiag = scratchDiagBuf_[i * 4u + 1u] > 0.5f;
				if (scratchDiagBuf_[i * 4u + 2u] > 0.5f) ++out.singularCells;
				if (scratchDiagBuf_[i * 4u + 3u] > 0.5f) ++out.singleRefA2Cells;
				const unsigned gFlCb = static_cast<unsigned>(Detail::NonNegRoundToSize(scratchGuardBuf_[i * 4u + 1u]));
				const unsigned gFlCr = static_cast<unsigned>(Detail::NonNegRoundToSize(scratchGuardBuf_[i * 4u + 3u]));
				if (((gFlCb & 1u) != 0u && scratchGuardBuf_[i * 4u + 0u] > 0.0f) ||
				    ((gFlCr & 1u) != 0u && scratchGuardBuf_[i * 4u + 2u] > 0.0f))
					++out.guardViolationCells;
				if (((gFlCb | gFlCr) & 16u) != 0u)
					++out.guardUnreachableCells;
				out.borderBilinearPixels += Detail::NonNegRoundToSize(scratchWarpBuf_[i * 2u + 0u]);
				const unsigned wMask = static_cast<unsigned>(Detail::NonNegRoundToSize(scratchWarpBuf_[i * 2u + 1u]));
				if ((wMask & 8u) != 0u) ++out.faceMaskedCells;
				if (nfDiag || ((wMask & (7u | 16u | 32u)) != 0u)) ++out.nonFiniteCells;
			}
			if (standIns != nullptr)
			{
				if (out.borderBilinearPixels > 0) standIns->Engage(StandInKind::BorderBilinearFallback);
				if (out.nonFiniteCells > 0) standIns->Engage(StandInKind::NonFiniteClosure, "TdV2ChromaGpuEngine non-finite closure");
				if (out.singularCells > 0) standIns->Engage(StandInKind::SingularSolveClosure, "TdV2ChromaGpuEngine singular solve");
				if (out.singleRefA2Cells > 0) standIns->Engage(StandInKind::SingleRefA1ToA2Fallback);
				if (out.faceMaskedCells > 0) standIns->Engage(StandInKind::FaceNonRigidMask);
				if (out.guardUnreachableCells > 0)
					standIns->Engage(StandInKind::GuardTargetUnreachable, "TdV2ChromaGpuEngine add-back target unreachable");
			}
		}
		else
		{
			// HIGH-NEW-01: Compact 2-texel (8-float / 32-byte) live zero-copy chroma GPU counter summary readback!
			bool summaryRead = false;
			if (cfg_.enableGpuCounterSummary &&
			    Detail::EnsureTex(gpu, chCounterSummaryTex_, kChCounterTexW, 1, fmtRGBA32, true, true, false, true))
			{
				if (chromaCoreHeaderCache_.csumHdr.empty())
					chromaCoreHeaderCache_.csumHdr = chromaGeom + ChromaShaders::kPassChromaCounterSummaryHeader;
				pl_shader_desc dcs[4] = {
					VpvGpu::Sampled("cell_diag_flags", dstDiagFlags),
					VpvGpu::Sampled("guard_cell", dstGuardCell),
					VpvGpu::Sampled("warp_diag", dstWarpDiag),
					VpvGpu::Storage("counter_summary", chCounterSummaryTex_)
				};
				const size_t shmemCs = (256u * 8u) * sizeof(float);
				if (runPass("td_v2_c5_counter_summary", chromaCoreHeaderCache_.csumHdr, ChromaShaders::kPassChromaCounterSummary,
				            dcs, 4, nullptr, 0, 1, 1, 16, 16, shmemCs))
				{
					out.dispatchCount = dispatches;
					lastDispatchCount_ = dispatches;
					float sBuf[4 * kChCounterTexW] = {};
					if (Detail::DownloadFloats(gpu, chCounterSummaryTex_, sBuf))
					{
						out.focusVetoCells = Detail::NonNegRoundToSize(sBuf[0]);
						out.nonFiniteCells = Detail::NonNegRoundToSize(sBuf[1]);
						out.guardViolationCells = Detail::NonNegRoundToSize(sBuf[2]);
						out.singularCells = Detail::NonNegRoundToSize(sBuf[3]);
						out.singleRefA2Cells = Detail::NonNegRoundToSize(sBuf[4]);
						out.faceMaskedCells = Detail::NonNegRoundToSize(sBuf[5]);
						out.borderBilinearPixels = Detail::NonNegRoundToSize(sBuf[6]);
						out.guardUnreachableCells = Detail::NonNegRoundToSize(sBuf[7]);
						if (vetoCountWritten)
							out.anchorHeldOutVetoCells = Detail::NonNegRoundToSize(sBuf[8]);
						summaryRead = true;
						if (standIns != nullptr)
						{
							if (out.borderBilinearPixels > 0) standIns->Engage(StandInKind::BorderBilinearFallback);
							if (out.nonFiniteCells > 0) standIns->Engage(StandInKind::NonFiniteClosure, "TdV2ChromaGpuEngine live summary: non-finite cell(s)");
							if (out.singularCells > 0) standIns->Engage(StandInKind::SingularSolveClosure, "TdV2ChromaGpuEngine live summary: singular solve");
							if (out.singleRefA2Cells > 0) standIns->Engage(StandInKind::SingleRefA1ToA2Fallback);
							if (out.faceMaskedCells > 0) standIns->Engage(StandInKind::FaceNonRigidMask);
							if (out.guardUnreachableCells > 0)
								standIns->Engage(StandInKind::GuardTargetUnreachable, "TdV2ChromaGpuEngine live summary: add-back target unreachable");
						}
					}
				}
			}
			if (!summaryRead)
				out.faceMaskedCells = cpuFaceMasked;
			if (hasFaceMask && standIns != nullptr) standIns->Engage(StandInKind::FaceNonRigidMask);
			if (K == 1 && cfg_.estimator != VarianceEstimator::A2_RoundingCells && standIns != nullptr)
				standIns->Engage(StandInKind::SingleRefA1ToA2Fallback);
			if (standIns != nullptr && !cActive.Empty())
			{
				// TD-AUDIT-L1: Evaluate degenerate-homography bbox strictly over sited coded-to-luma coordinates.
				const int minLx = static_cast<int>(std::floor(in.siting.CodedToLumaX(static_cast<double>(cActive.x0), cSubX)));
				const int maxLx = static_cast<int>(std::ceil(in.siting.CodedToLumaX(static_cast<double>(cActive.x1 - 1), cSubX))) + 1;
				const int minLy = static_cast<int>(std::floor(in.siting.CodedToLumaY(static_cast<double>(cActive.y0), cSubY)));
				const int maxLy = static_cast<int>(std::ceil(in.siting.CodedToLumaY(static_cast<double>(cActive.y1 - 1), cSubY))) + 1;
				for (int k = 0; k < refCount; ++k)
				{
					const ChromaRefSpec& rs = refSpecs[static_cast<size_t>(k)];
					if (!rs.cameraHomography.HasDegenerateProjection(minLx, minLy, maxLx, maxLy))
						continue;
					bool mayHaveCamera = (rs.motion == nullptr || rs.motion->cls.empty());
					if (rs.motion != nullptr)
					{
						for (RegionMotionClass c : rs.motion->cls)
							if (c == RegionMotionClass::Camera) { mayHaveCamera = true; break; }
					}
					if (mayHaveCamera)
					{
						standIns->Engage(StandInKind::NonFiniteClosure, "TdV2ChromaGpuEngine degenerate or non-finite cameraHomography");
						break;
					}
				}
			}
		}

		out.succeeded = true;
		return true;
	}

	ChromaGpuProcessResult TdV2ChromaGpuEngine::ProcessChromaPlanes(
		pl_gpu gpu,
		pl_dispatch dispatch,
		const ChromaProcessInput& in,
		VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena,
		StandInRegistry* standIns)
	{
		ChromaGpuProcessResult res;
		const bool isRgb = (in.deliveredFormat == DeliveredChromaFormat::Rgb444);
		if (isRgb)
		{
			res.outputR = in.receivedR;
			res.outputG = in.receivedG;
			res.outputB = in.receivedB;
		}
		else
		{
			res.outputCb = in.receivedCb;
			res.outputCr = in.receivedCr;
		}

		if (gpu != nullptr && ownerGpu_ != nullptr && ownerGpu_ != gpu)
			Release(nullptr);

		if (!cfg_.IsEnabled())
		{
			res.succeeded = true;
			return res;
		}

		auto failRes = [&](const std::string& msg, StandInKind kind) -> ChromaGpuProcessResult
		{
			lastError_ = msg;
			res.lastError = msg;
			res.succeeded = false;
			++failures_;
			if (standIns != nullptr) standIns->Engage(kind, msg.c_str());
			return res;
		};

		if (!gpu || !dispatch || in.lumaW <= 0 || in.lumaH <= 0)
			return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes invalid args", StandInKind::GpuDispatchFailed);
		if (ownerGpu_ != nullptr && ownerGpu_ != gpu)
			Release(nullptr);
		ownerGpu_ = gpu;

		const ChromaSubsampling delivSub = DeliveredSubsampling(in.deliveredFormat);
		const ChromaSubsampling effCodedSub = (in.gridStatus == ChromaGridStatus::Unidentified) ? delivSub : in.codedSubsampling;
		const int dW = ChromaDetail::SubsampledDim(in.lumaW, SubsampleX(delivSub));
		const int dH = ChromaDetail::SubsampledDim(in.lumaH, SubsampleY(delivSub));
		const int cW = ChromaDetail::SubsampledDim(in.lumaW, SubsampleX(effCodedSub));
		const int cH = ChromaDetail::SubsampledDim(in.lumaH, SubsampleY(effCodedSub));

		const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
		const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		if (!fmtRG32 || !fmtRGBA32)
			return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes FP32 formats unsupported", StandInKind::GpuDispatchFailed);

		auto uploadUvPair = [&](pl_tex& tex, const TdV2Plane& cb, const TdV2Plane& cr) -> bool
		{
			if (cb.Empty() || cr.Empty() || cb.w != cr.w || cb.h != cr.h)
				return false;
			if (!Detail::EnsureTex(gpu, tex, cb.w, cb.h, fmtRG32, true, false, true, false))
				return false;
			std::vector<float> buf(cb.v.size() * 2u, 0.0f);
			for (size_t i = 0; i < cb.v.size(); ++i)
			{
				buf[i * 2u + 0u] = static_cast<float>(cb.v[i]);
				buf[i * 2u + 1u] = static_cast<float>(cr.v[i]);
			}
			return Detail::UploadFloats(gpu, tex, buf.data());
		};

		ChromaGpuInput gIn{};
		gIn.seq = in.seq;
		gIn.lumaW = in.lumaW;
		gIn.lumaH = in.lumaH;
		gIn.deliveredFormat = in.deliveredFormat;
		gIn.codedSubsampling = in.codedSubsampling;
		gIn.gridStatus = in.gridStatus;
		gIn.siting = in.siting;
		gIn.matrix = in.matrix;
		gIn.activeRect = in.activeRect;
		gIn.hasCleanSplit = in.hasCleanSplit;
		gIn.retainedGrainVarCb = in.retainedGrainVarCb;
		gIn.retainedGrainVarCr = in.retainedGrainVarCr;
		gIn.cellStepScale = in.cellStepScale;
		gIn.explicitFocusChangeCells = in.explicitFocusChangeCells;
		gIn.explicitDefocusedCells = in.explicitDefocusedCells;
		gIn.p11FocusConfidence = in.p11FocusConfidence;
		gIn.lumaFocusChangeCells = in.lumaFocusChangeCells;
		gIn.lumaBokehFocusConf = in.lumaBokehFocusConf;
		gIn.faceMask = in.faceMask;
		gIn.fastObjectMask = in.fastObjectMask;
		gIn.anchorFrameSpan = in.anchorFrameSpan;
		gIn.hasStepPrior = in.hasStepPrior;
		gIn.transformIdentified8x8 = in.transformIdentified8x8;
		gIn.estimatedStepDelta = in.estimatedStepDelta;
		gIn.deadZonePhi = in.deadZonePhi;
		gIn.zeroCoeffFraction = in.zeroCoeffFraction;
		gIn.isCutOrSpanInvalid = in.isCutOrSpanInvalid;
		gIn.fadeKeep = in.fadeKeep;
		gIn.isFlash = in.isFlash;
		gIn.isResync = in.isResync;
		gIn.isPulldownRepeat = in.isPulldownRepeat;
		gIn.isAnchorFrame = in.isAnchorFrame;
		gIn.psdShape = in.psdShape;
		gIn.lumaRefRoles = in.lumaRefRoles;
		gIn.lumaActiveRefCount = in.lumaActiveRefCount;
		gIn.frameRole = in.frameRole;

		// RED-BUG-6: Upload CPU lumaCellWeights into persistent inLumaCellWeightsTex_ (3*cw x ch RGBA32F) when supplied!
		if (cfg_.chromaReuseLumaWeights && in.lumaCellWeights != nullptr)
		{
			const int cellPxUpload = cfg_.cellPx > 0 ? cfg_.cellPx : kCanonicalBlockPx;
			const int uCw = (in.lumaW + cellPxUpload - 1) / cellPxUpload;
			const int uCh = (in.lumaH + cellPxUpload - 1) / cellPxUpload;
			const size_t nCells = static_cast<size_t>(uCw) * static_cast<size_t>(uCh);
			if (uCw > 0 && uCh > 0)
			{
				if (!Detail::EnsureTex(gpu, inLumaCellWeightsTex_, 3 * uCw, uCh, fmtRGBA32, true, false, true, false))
					return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes lumaCellWeights alloc failed", StandInKind::GpuDispatchFailed);
				scratchFloatBuf_.assign(static_cast<size_t>(3 * uCw) * static_cast<size_t>(uCh) * 4u, 0.0f);
				for (int b = 0; b < 3; ++b)
				{
					for (int k = 0; k < 3 && k < kMaxBlendRefs; ++k)
					{
						const auto& srcW = (*in.lumaCellWeights)[b][k];
						if (srcW.size() != nCells)
							continue;
						for (int cy = 0; cy < uCh; ++cy)
						{
							for (int cx = 0; cx < uCw; ++cx)
							{
								const size_t srcIdx = static_cast<size_t>(cy) * uCw + cx;
								const size_t dst = static_cast<size_t>(cy) * (3 * uCw) + static_cast<size_t>(b * uCw + cx);
								scratchFloatBuf_[dst * 4u + static_cast<size_t>(k)] = static_cast<float>(srcW[srcIdx]);
							}
						}
					}
				}
				if (!Detail::UploadFloats(gpu, inLumaCellWeightsTex_, scratchFloatBuf_.data()))
					return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes lumaCellWeights upload failed", StandInKind::GpuDispatchFailed);
				gIn.lumaCellWeightsTex = inLumaCellWeightsTex_;
			}
		}

		if (isRgb)
		{
			if (in.receivedR.w != dW || in.receivedR.h != dH || in.receivedG.w != dW || in.receivedG.h != dH || in.receivedB.w != dW || in.receivedB.h != dH)
				return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes RGB dimension mismatch", StandInKind::GpuDispatchFailed);
			if (!Detail::EnsureTex(gpu, inRecRgbTex_, dW, dH, fmtRGBA32, true, false, true, false))
				return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes RGB alloc failed", StandInKind::GpuDispatchFailed);
			std::vector<float> buf(in.receivedR.v.size() * 4u, 0.0f);
			for (size_t i = 0; i < in.receivedR.v.size(); ++i)
			{
				buf[i * 4u + 0u] = static_cast<float>(in.receivedR.v[i]);
				buf[i * 4u + 1u] = static_cast<float>(in.receivedG.v[i]);
				buf[i * 4u + 2u] = static_cast<float>(in.receivedB.v[i]);
			}
			if (!Detail::UploadFloats(gpu, inRecRgbTex_, buf.data()))
				return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes RGB upload failed", StandInKind::GpuDispatchFailed);
			gIn.receivedTex = inRecRgbTex_;
		}
		else
		{
			if (in.receivedCb.w != dW || in.receivedCb.h != dH || in.receivedCr.w != dW || in.receivedCr.h != dH)
				return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes YUV dimension mismatch", StandInKind::GpuDispatchFailed);
			if (!uploadUvPair(inRecUvTex_, in.receivedCb, in.receivedCr))
				return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes YUV upload failed", StandInKind::GpuDispatchFailed);
			gIn.receivedTex = inRecUvTex_;
		}

		if (in.hasCleanSplit && !in.cleanCb.Empty() && !in.cleanCr.Empty())
		{
			if (!uploadUvPair(inCleanUvTex_, in.cleanCb, in.cleanCr))
				return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes clean upload failed", StandInKind::GpuDispatchFailed);
			gIn.cleanUvTex = inCleanUvTex_;
		}

		pl_tex tmpPrevTex = nullptr;
		pl_tex tmpNextTex = nullptr;
		auto cleanupTempRefs = [&]()
		{
			if (tmpPrevTex) pl_tex_destroy(gpu, &tmpPrevTex);
			if (tmpNextTex) pl_tex_destroy(gpu, &tmpNextTex);
		};

		if (in.prevPeak.cleanCb != nullptr && in.prevPeak.cleanCr != nullptr)
		{
			if (!uploadUvPair(tmpPrevTex, *in.prevPeak.cleanCb, *in.prevPeak.cleanCr))
			{
				cleanupTempRefs();
				return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes prevPeak upload failed", StandInKind::GpuDispatchFailed);
			}
			gIn.prevPeak.cleanUvTex = tmpPrevTex;
			gIn.prevPeak.lumaMotion = in.prevPeak.lumaMotion;
			gIn.prevPeak.isExactCopyOfCurrent = in.prevPeak.isExactCopyOfCurrent;
			gIn.prevPeak.cameraHomography = in.prevPeak.ResolvedCameraHomography();
			gIn.prevPeak.hasCameraHomography = in.prevPeak.HasCameraHomography();
			gIn.prevPeak.frameSpan = in.prevPeak.frameSpan;
		}
		if (in.nextPeak.cleanCb != nullptr && in.nextPeak.cleanCr != nullptr)
		{
			if (!uploadUvPair(tmpNextTex, *in.nextPeak.cleanCb, *in.nextPeak.cleanCr))
			{
				cleanupTempRefs();
				return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes nextPeak upload failed", StandInKind::GpuDispatchFailed);
			}
			gIn.nextPeak.cleanUvTex = tmpNextTex;
			gIn.nextPeak.lumaMotion = in.nextPeak.lumaMotion;
			gIn.nextPeak.isExactCopyOfCurrent = in.nextPeak.isExactCopyOfCurrent;
			gIn.nextPeak.cameraHomography = in.nextPeak.ResolvedCameraHomography();
			gIn.nextPeak.hasCameraHomography = in.nextPeak.HasCameraHomography();
			gIn.nextPeak.frameSpan = in.nextPeak.frameSpan;
		}

		if (!Detail::EnsureTex(gpu, outCodedDeltaTex_, cW, cH, fmtRG32, true, true, false, true) ||
		    !Detail::EnsureTex(gpu, outDelivDeltaTex_, dW, dH, fmtRG32, true, true, false, true))
		{
			cleanupTempRefs();
			return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes output alloc failed", StandInKind::GpuDispatchFailed);
		}
		if (!isRgb && !Detail::EnsureTex(gpu, outDelivUvTex_, dW, dH, fmtRGBA32, true, true, false, true))
		{
			cleanupTempRefs();
			return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes outUv alloc failed", StandInKind::GpuDispatchFailed);
		}
		if (isRgb && !Detail::EnsureTex(gpu, outDelivRgbTex_, dW, dH, fmtRGBA32, true, true, false, true))
		{
			cleanupTempRefs();
			return failRes("TdV2ChromaGpuEngine::ProcessChromaPlanes outRgb alloc failed", StandInKind::GpuDispatchFailed);
		}

		ChromaGpuOutput gOut{};
		gOut.outCodedDeltaTex = outCodedDeltaTex_;
		gOut.outDeliveredUvTex = (!isRgb && cfg_.ModifiesPixels()) ? outDelivUvTex_ : nullptr;
		gOut.outDeliveredRgbTex = (isRgb && cfg_.ModifiesPixels()) ? outDelivRgbTex_ : nullptr;
		gOut.outDeliveredDeltaTex = cfg_.ModifiesPixels() ? outDelivDeltaTex_ : nullptr;
		gOut.readbackCellDiagnostics = true;

		const bool ok = ProcessChromaGpu(gpu, dispatch, gIn, gOut, arena, standIns);
		cleanupTempRefs();

		res.cellsW = gOut.cellsW;
		res.cellsH = gOut.cellsH;
		res.codedW = gOut.codedW;
		res.codedH = gOut.codedH;
		res.activeRefCount = gOut.activeRefCount;
		res.dispatchCount = gOut.dispatchCount;
		res.guardViolationCells = gOut.guardViolationCells;
		res.guardUnreachableCells = gOut.guardUnreachableCells;
		res.anchorHeldOutVetoCells = gOut.anchorHeldOutVetoCells;
		res.focusVetoCells = gOut.focusVetoCells;
		res.faceMaskedCells = gOut.faceMaskedCells;
		res.nonFiniteCells = gOut.nonFiniteCells;
		res.a2InvalidCells = gOut.a2InvalidCells;
		res.singularCells = gOut.singularCells;
		res.singleRefA2Cells = gOut.singleRefA2Cells;
		res.motionStandInRefs = gOut.motionStandInRefs;
		res.borderBilinearPixels = gOut.borderBilinearPixels;
		res.coarseBandOnly = gOut.coarseBandOnly;
		res.usedHalfResChromaL = gOut.usedHalfResChromaL;
		res.usedNorm16ChromaL = gOut.usedNorm16ChromaL;
		res.usedNorm16ChromaMH = gOut.usedNorm16ChromaMH;
		res.usedLeanLumaReuse = gOut.usedLeanLumaReuse;
		res.reusedLumaMotionGate = gOut.reusedLumaMotionGate;
		res.reusedLumaFocusMap = gOut.reusedLumaFocusMap;
		res.anchorReset = gOut.anchorReset;
		res.flashAbstained = gOut.flashAbstained;
		res.resyncReset = gOut.resyncReset;
		res.fadeFrozenAnchor = gOut.fadeFrozenAnchor;
		res.pulldownRepeatSkipped = gOut.pulldownRepeatSkipped;
		res.realTimeLmOnlyActive = gOut.realTimeLmOnlyActive;
		res.noSplitCarrySkips = gOut.noSplitCarrySkips;
		res.noSplitFineBandUntouched = gOut.noSplitFineBandUntouched;
		res.fastObjectMaskedCells = gOut.fastObjectMaskedCells;
		res.scratchShort = gOut.scratchShort;
		res.lastError = gOut.lastError;
		if (!ok)
		{
			res.succeeded = false;
			return res;
		}

		std::vector<float> cdBuf(static_cast<size_t>(cW) * static_cast<size_t>(cH) * 2u, 0.0f);
		if (!Detail::DownloadFloats(gpu, outCodedDeltaTex_, cdBuf.data()))
			return failRes("TdV2ChromaGpuEngine codedDelta download failed", StandInKind::GpuDispatchFailed);
		res.codedDeltaCb = TdV2Plane(cW, cH, 0.0);
		res.codedDeltaCr = TdV2Plane(cW, cH, 0.0);
		for (size_t i = 0; i < res.codedDeltaCb.v.size(); ++i)
		{
			res.codedDeltaCb.v[i] = static_cast<double>(cdBuf[i * 2u + 0u]);
			res.codedDeltaCr.v[i] = static_cast<double>(cdBuf[i * 2u + 1u]);
		}

		if (cfg_.ModifiesPixels())
		{
			std::vector<float> ddBuf(static_cast<size_t>(dW) * static_cast<size_t>(dH) * 2u, 0.0f);
			if (!Detail::DownloadFloats(gpu, outDelivDeltaTex_, ddBuf.data()))
				return failRes("TdV2ChromaGpuEngine deliveredDelta download failed", StandInKind::GpuDispatchFailed);
			res.deliveredDeltaCb = TdV2Plane(dW, dH, 0.0);
			res.deliveredDeltaCr = TdV2Plane(dW, dH, 0.0);
			for (size_t i = 0; i < res.deliveredDeltaCb.v.size(); ++i)
			{
				res.deliveredDeltaCb.v[i] = static_cast<double>(ddBuf[i * 2u + 0u]);
				res.deliveredDeltaCr.v[i] = static_cast<double>(ddBuf[i * 2u + 1u]);
			}

			std::vector<float> outBuf(static_cast<size_t>(dW) * static_cast<size_t>(dH) * 4u, 0.0f);
			if (!isRgb)
			{
				if (!Detail::DownloadFloats(gpu, outDelivUvTex_, outBuf.data()))
					return failRes("TdV2ChromaGpuEngine outUv download failed", StandInKind::GpuDispatchFailed);
				res.outputCb = TdV2Plane(dW, dH, 0.0);
				res.outputCr = TdV2Plane(dW, dH, 0.0);
				for (size_t i = 0; i < res.outputCb.v.size(); ++i)
				{
					// Preserve bit-exact double passthrough when GPU delivered delta is strictly 0.0f (face/focus/zero-conf parity).
					res.outputCb.v[i] = (ddBuf[i * 2u + 0u] == 0.0f && std::isfinite(in.receivedCb.v[i])) ? in.receivedCb.v[i] : static_cast<double>(outBuf[i * 4u + 0u]);
					res.outputCr.v[i] = (ddBuf[i * 2u + 1u] == 0.0f && std::isfinite(in.receivedCr.v[i])) ? in.receivedCr.v[i] : static_cast<double>(outBuf[i * 4u + 1u]);
				}
			}
			else
			{
				if (!Detail::DownloadFloats(gpu, outDelivRgbTex_, outBuf.data()))
					return failRes("TdV2ChromaGpuEngine outRgb download failed", StandInKind::GpuDispatchFailed);
				res.outputR = TdV2Plane(dW, dH, 0.0);
				res.outputG = TdV2Plane(dW, dH, 0.0);
				res.outputB = TdV2Plane(dW, dH, 0.0);
				for (size_t i = 0; i < res.outputR.v.size(); ++i)
				{
					const bool zeroD = (ddBuf[i * 2u + 0u] == 0.0f && ddBuf[i * 2u + 1u] == 0.0f) &&
					                   std::isfinite(in.receivedR.v[i]) && std::isfinite(in.receivedG.v[i]) && std::isfinite(in.receivedB.v[i]);
					res.outputR.v[i] = zeroD ? in.receivedR.v[i] : static_cast<double>(outBuf[i * 4u + 0u]);
					res.outputG.v[i] = zeroD ? in.receivedG.v[i] : static_cast<double>(outBuf[i * 4u + 1u]);
					res.outputB.v[i] = zeroD ? in.receivedB.v[i] : static_cast<double>(outBuf[i * 4u + 2u]);
				}
			}
		}
		else
		{
			res.deliveredDeltaCb = TdV2Plane(dW, dH, 0.0);
			res.deliveredDeltaCr = TdV2Plane(dW, dH, 0.0);
		}

		res.succeeded = true;
		return res;
	}

	bool TdV2ChromaGpuEngine::EnsurePrivateScratch(pl_gpu gpu, int cW, int cH, int lTexW, int lTexH, int cw, int ch,
	                          pl_fmt fmtR16, pl_fmt fmtChromaL, pl_fmt fmtRG32, pl_fmt fmtChromaMH, pl_fmt fmtRGBA32,
	                          bool needReduceRec, bool needReduceClean, bool needReduceRef,
	                          bool needHalfArea, ChromaScratchSet& out)
	{
		bool ok = Detail::EnsureTex(gpu, privCurL_, lTexW, lTexH, fmtChromaL, true, true, false, false) &&
		          (!needHalfArea || Detail::EnsureTex(gpu, privHalfAreaTmp_, lTexW, lTexH, fmtChromaL, true, true, false, false)) &&
		          Detail::EnsureTex(gpu, privWarpedUv_, cW, cH, fmtRG32, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privCodedDeltaRaw_, cW, cH, fmtRG32, true, true, false, false) &&
		          (!needReduceRec || Detail::EnsureTex(gpu, privReducedRec_, cW, cH, fmtRG32, true, true, false, false)) &&
		          (!needReduceClean || Detail::EnsureTex(gpu, privReducedClean_, cW, cH, fmtRG32, true, true, false, false)) &&
		          (!needReduceRef || Detail::EnsureTex(gpu, privReducedRef_, cW, cH, fmtRG32, true, true, false, false)) &&
		          Detail::EnsureTex(gpu, privCurMH_, cW, cH, fmtChromaMH, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privBandTmpCb_, cW, cH, fmtChromaMH, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privRefFlags_[0], cW, cH, fmtR16, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privRefFlags_[1], cW, cH, fmtR16, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privMotionGate_, 3 * cw, ch, fmtRGBA32, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privWeightsCb_, 3 * cw, ch, fmtRGBA32, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privWeightsCr_, 3 * cw, ch, fmtRGBA32, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privDiagCb_, 3 * cw, ch, fmtRGBA32, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privDiagCr_, 3 * cw, ch, fmtRGBA32, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privStatsCb_, 3 * cw, 3 * ch, fmtRGBA32, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privStatsCr_, 3 * cw, 3 * ch, fmtRGBA32, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privOwnGrain_, cw, ch, fmtRGBA32, true, true, false, false) &&
		          Detail::EnsureTex(gpu, privWarpDiag_, cw, ch, fmtRG32, true, true, false, true) &&
		          Detail::EnsureTex(gpu, privDiagFlags_, cw, ch, fmtRGBA32, true, true, false, true) &&
		          Detail::EnsureTex(gpu, privGuardCell_, cw, ch, fmtRGBA32, true, true, false, true);
		for (int i = 0; i < kMaxChromaGpuRefs && ok; ++i)
		{
			ok = Detail::EnsureTex(gpu, privRefL_[i], lTexW, lTexH, fmtChromaL, true, true, false, false) &&
			     Detail::EnsureTex(gpu, privRefMH_[i], cW, cH, fmtChromaMH, true, true, false, false);
		}
		if (!ok) return false;
		out.curL = privCurL_;
		out.halfAreaTmp = needHalfArea ? privHalfAreaTmp_ : nullptr;
		out.warpedUv = privWarpedUv_;
		out.codedDeltaRaw = privCodedDeltaRaw_;
		out.reducedRec = needReduceRec ? privReducedRec_ : nullptr;
		out.reducedClean = needReduceClean ? privReducedClean_ : nullptr;
		out.reducedRef = needReduceRef ? privReducedRef_ : nullptr;
		out.curMH = privCurMH_;
		out.bandTmpCb = privBandTmpCb_;
		out.refFlags[0] = privRefFlags_[0];
		out.refFlags[1] = privRefFlags_[1];
		out.motionGate = privMotionGate_;
		out.weightsCb = privWeightsCb_;
		out.weightsCr = privWeightsCr_;
		out.diagCb = privDiagCb_;
		out.diagCr = privDiagCr_;
		out.statsCb = privStatsCb_;
		out.statsCr = privStatsCr_;
		out.ownGrain = privOwnGrain_;
		out.warpDiag = privWarpDiag_;
		out.diagFlags = privDiagFlags_;
		out.guardCell = privGuardCell_;
		for (int i = 0; i < kMaxChromaGpuRefs; ++i)
		{
			out.refL[i] = privRefL_[i];
			out.refMH[i] = privRefMH_[i];
		}
		return true;
	}

	void TdV2ChromaGpuEngine::DestroyPrivateScratch(pl_gpu gpu)
	{
		if (!gpu) return;
		for (pl_tex* t : {
			&privCurL_, &privRefL_[0], &privRefL_[1], &privRefL_[2], &privHalfAreaTmp_,
			&privWarpedUv_, &privCodedDeltaRaw_, &privReducedRec_, &privReducedClean_, &privReducedRef_,
			&privCurMH_, &privRefMH_[0], &privRefMH_[1], &privRefMH_[2], &privBandTmpCb_,
			&privRefFlags_[0], &privRefFlags_[1],
			&privMotionGate_, &privWeightsCb_, &privWeightsCr_, &privDiagCb_, &privDiagCr_,
			&privStatsCb_, &privStatsCr_, &privOwnGrain_, &privWarpDiag_, &privDiagFlags_, &privGuardCell_ })
		{
			if (*t != nullptr) pl_tex_destroy(gpu, t);
		}
	}

} // namespace Gpu
} // namespace TdV2
