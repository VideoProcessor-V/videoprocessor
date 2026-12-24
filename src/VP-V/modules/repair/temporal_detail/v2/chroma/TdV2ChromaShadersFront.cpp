// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 Chroma GPU Shaders (Front) — Taps, Pass C0 Reduce, Pass C1 Warp/Band/Coarse/Focus, Pass C2A CellStats, C2EB-Prep.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>

namespace TdV2
{
namespace Gpu
{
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
vec2 td_fetch_deliv_uv_checked(ivec2 q, out bvec2 outBad)
{
#if TD_REDUCE_FROM_RGB
    vec3 rgb = texelFetch(src_deliv, q, 0).xyz;
    if (td_is_bad(rgb.x) || td_is_bad(rgb.y) || td_is_bad(rgb.z))
    {
        outBad = bvec2(true, true);
        return vec2(u_mid_code, u_mid_code);
    }
    float y = u_kr * rgb.x + u_kg * rgb.y + u_kb * rgb.z;
    float denB = 2.0 * (1.0 - u_kb);
    float denR = 2.0 * (1.0 - u_kr);
    float cb = (denB > TD_NUM_FLOOR) ? (u_mid_code + (rgb.z - y) / denB) : u_mid_code;
    float cr = (denR > TD_NUM_FLOOR) ? (u_mid_code + (rgb.x - y) / denR) : u_mid_code;
    outBad = bvec2(td_is_bad(cb), td_is_bad(cr));
    return vec2(outBad.x ? u_mid_code : cb, outBad.y ? u_mid_code : cr);
#else
    vec2 uv = td_in_code2(texelFetch(src_deliv, q, 0).xy);
    outBad = bvec2(td_is_bad(uv.x), td_is_bad(uv.y));
    return vec2(outBad.x ? u_mid_code : uv.x, outBad.y ? u_mid_code : uv.y);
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
bvec2 anyBad = bvec2(false, false);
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
            bvec2 tapBad;
            vec2 tapUv = td_fetch_deliv_uv_checked(gq, tapBad);
            if (wx[i] != 0.0 && wy[j] != 0.0)
                anyBad = bvec2(anyBad.x || tapBad.x, anyBad.y || tapBad.y);
            row += wx[i] * tapUv;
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
    bvec2 b00, b10, b01, b11;
    vec2 v00 = td_fetch_deliv_uv_checked(ivec2(dax0 + i0.x, day0 + i0.y), b00);
    vec2 v10 = td_fetch_deliv_uv_checked(ivec2(dax0 + i1.x, day0 + i0.y), b10);
    vec2 v01 = td_fetch_deliv_uv_checked(ivec2(dax0 + i0.x, day0 + i1.y), b01);
    vec2 v11 = td_fetch_deliv_uv_checked(ivec2(dax0 + i1.x, day0 + i1.y), b11);
    float w00 = (1.0 - f.x) * (1.0 - f.y);
    float w10 = f.x * (1.0 - f.y);
    float w01 = (1.0 - f.x) * f.y;
    float w11 = f.x * f.y;
    if (w00 != 0.0) anyBad = bvec2(anyBad.x || b00.x, anyBad.y || b00.y);
    if (w10 != 0.0) anyBad = bvec2(anyBad.x || b10.x, anyBad.y || b10.y);
    if (w01 != 0.0) anyBad = bvec2(anyBad.x || b01.x, anyBad.y || b01.y);
    if (w11 != 0.0) anyBad = bvec2(anyBad.x || b11.x, anyBad.y || b11.y);
    vec2 top = v00 + (v10 - v00) * f.x;
    vec2 bot = v01 + (v11 - v01) * f.x;
    outUv = top * (1.0 - f.y) + bot * f.y;
}
float qNan = uintBitsToFloat(0x7FC00000u);
if (anyBad.x || td_is_bad(outUv.x)) outUv.x = qNan;
if (anyBad.y || td_is_bad(outUv.y)) outUv.y = qNan;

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

vec2 td_ch_scale_ref(vec2 v)
{
#if defined(TD_IN_CODE_SCALE) && TD_IN_CODE_SCALE
    return td_unpack_bridge_code(v, u_ref_code_scale);
#else
    return v;
#endif
}

vec2 td_ch_cur_fallback(ivec2 gq)
{
    vec2 v = (u_same_ref_cur > 0.5) ? td_ch_scale_ref(texelFetch(ref_uv, gq, 0).xy) : td_in_code2(texelFetch(cur_uv, gq, 0).xy);
    return vec2(td_is_bad(v.x) ? 0.0 : v.x, td_is_bad(v.y) ? 0.0 : v.y);
}

vec2 td_ch_fetch_active(ivec2 qLocal, ivec4 cActive, out bool isBad)
{
    ivec2 sz = cActive.zw - cActive.xy;
    ivec2 gq = cActive.xy + clamp(qLocal, ivec2(0), sz - ivec2(1));
    vec2 v = td_ch_scale_ref(texelFetch(ref_uv, gq, 0).xy);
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
        vec2 fb = (u_same_ref_cur > 0.5) ? td_ch_scale_ref(texelFetch(ref_uv, p, 0).xy) : td_in_code2(texelFetch(cur_uv, p, 0).xy);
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
        vec2 fb = (u_same_ref_cur > 0.5) ? td_ch_scale_ref(texelFetch(ref_uv, p, 0).xy) : td_in_code2(texelFetch(cur_uv, p, 0).xy);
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
    vec2 selfRef = td_ch_scale_ref(texelFetch(ref_uv, p, 0).xy);
    extraBad = (td_is_bad(selfRef.x) || td_is_bad(selfRef.y)) ? 4 : 0;
}
// Only check cur_uv on the first ref pass (flagsClear == true); bit 512 is preserved in prevPacked for subsequent refs!
bool curPixelBad = false;
if (flagsClear)
{
    vec2 selfCurCheck = (u_same_ref_cur > 0.5) ? td_ch_scale_ref(texelFetch(ref_uv, p, 0).xy) : td_in_code2(texelFetch(cur_uv, p, 0).xy);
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
        vec2 sr = td_ch_scale_ref(texelFetch(ref_uv, p, 0).xy);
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
        vec2 sr = td_ch_scale_ref(texelFetch(ref_uv, p, 0).xy);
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
        float w00 = (1.0 - tx) * (1.0 - ty);
        float w10 = tx * (1.0 - ty);
        float w01 = (1.0 - tx) * ty;
        float w11 = tx * ty;
        float wSum = 0.0;
        vec2 accMv = vec2(0.0);
        if (mvCacheOk && x0 >= minCx && x1 <= maxCx && y0 >= minCy && y1 <= maxCy)
        {
            int i00 = (y0 - minCy) * spanX + (x0 - minCx);
            int i10 = (y0 - minCy) * spanX + (x1 - minCx);
            int i01 = (y1 - minCy) * spanX + (x0 - minCx);
            int i11 = (y1 - minCy) * spanX + (x1 - minCx);
            if (td_ch_mvok[i00] != 0u) { wSum += w00; accMv += w00 * vec2(td_ch_mvx[i00], td_ch_mvy[i00]); }
            if (td_ch_mvok[i10] != 0u) { wSum += w10; accMv += w10 * vec2(td_ch_mvx[i10], td_ch_mvy[i10]); }
            if (td_ch_mvok[i01] != 0u) { wSum += w01; accMv += w01 * vec2(td_ch_mvx[i01], td_ch_mvy[i01]); }
            if (td_ch_mvok[i11] != 0u) { wSum += w11; accMv += w11 * vec2(td_ch_mvx[i11], td_ch_mvy[i11]); }
        }
        else
        {
            ivec2 tc00 = ivec2(motionSlot * TD_CW + x0, y0);
            if (texelFetch(motion_meta, tc00, 0).y >= 0.5) { vec2 qv = texelFetch(motion_vec, tc00, 0).xy; if (!td_is_bad(qv.x) && !td_is_bad(qv.y)) { wSum += w00; accMv += w00 * qv; } }
            ivec2 tc10 = ivec2(motionSlot * TD_CW + x1, y0);
            if (texelFetch(motion_meta, tc10, 0).y >= 0.5) { vec2 qv = texelFetch(motion_vec, tc10, 0).xy; if (!td_is_bad(qv.x) && !td_is_bad(qv.y)) { wSum += w10; accMv += w10 * qv; } }
            ivec2 tc01 = ivec2(motionSlot * TD_CW + x0, y1);
            if (texelFetch(motion_meta, tc01, 0).y >= 0.5) { vec2 qv = texelFetch(motion_vec, tc01, 0).xy; if (!td_is_bad(qv.x) && !td_is_bad(qv.y)) { wSum += w01; accMv += w01 * qv; } }
            ivec2 tc11 = ivec2(motionSlot * TD_CW + x1, y1);
            if (texelFetch(motion_meta, tc11, 0).y >= 0.5) { vec2 qv = texelFetch(motion_vec, tc11, 0).xy; if (!td_is_bad(qv.x) && !td_is_bad(qv.y)) { wSum += w11; accMv += w11 * qv; } }
        }
        if (wSum > TD_NUM_FLOOR)
            mvLuma = accMv / wSum;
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
    vec2 sv = td_in_code2(texelFetch(src_uv, ivec2(sx, safeY), 0).xy);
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
vec2 sv = td_in_code2(texelFetch(src_uv, p, 0).xy);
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
vec2 cR = td_in_code2(texelFetch(src_uv, ivec2(pedX, pedY), 0).xy);
cR = vec2(td_is_bad(cR.x) ? u_mid_code : cR.x, td_is_bad(cR.y) ? u_mid_code : cR.y);
for (int idx = tid; idx < tileN; idx += 256)
{
    int ty = idx / tileDim;
    int tx = idx % tileDim;
    int gx = baseX - TD_RAD_FINE + tx;
    int gy = baseY - TD_RAD_FINE + ty;
    int sx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_CH_W - 1);
    int sy = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_CH_H - 1);
    vec2 sv = td_in_code2(texelFetch(src_uv, ivec2(sx, sy), 0).xy);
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

		// ---- F3 Lean Chroma: Fused Warp + G_fine + 2x2 Downsample with 30x31 Raw LDS Tile (LDS <= 15,084 B = 3 WGs/SM!) ----
		extern const char* const kPassChromaWarpFineDownHeader = R"GLSL(
shared vec2 td_ch_wfd_raw[30][31];
shared float td_wfd_mvx[36];
shared float td_wfd_mvy[36];
shared uint td_wfd_mvok[36];
shared int td_wfd_mvcls[36];
shared int td_wfd_tbase[4];
shared uint td_wfd_lds_flags;
shared uint td_wfd_any_bad;
shared vec2 td_ch_wfd0[16 + 2 * TD_RAD_FINE][16 + 2 * TD_RAD_FINE + 1];
shared vec2 td_ch_wfd1[16 + 2 * TD_RAD_FINE][17];

vec2 td_wfd_scale_ref(vec2 v)
{
#if defined(TD_IN_CODE_SCALE) && TD_IN_CODE_SCALE
    return td_unpack_bridge_code(v, u_ref_code_scale);
#else
    return v;
#endif
}

vec2 td_wfd_cur_fallback(ivec2 gq)
{
    vec2 v = (u_same_ref_cur > 0.5) ? td_wfd_scale_ref(texelFetch(ref_uv, gq, 0).xy) : td_in_code2(texelFetch(cur_uv, gq, 0).xy);
    return vec2(td_is_bad(v.x) ? 0.0 : v.x, td_is_bad(v.y) ? 0.0 : v.y);
}

vec2 td_wfd_fetch_active(ivec2 qLocal, ivec4 cActive, out bool isBad)
{
    ivec2 sz = cActive.zw - cActive.xy;
    ivec2 gq = cActive.xy + clamp(qLocal, ivec2(0), sz - ivec2(1));
    vec2 v = td_wfd_scale_ref(texelFetch(ref_uv, gq, 0).xy);
    if (td_is_bad(v.x) || td_is_bad(v.y))
    {
        isBad = true;
        return td_wfd_cur_fallback(gq);
    }
    isBad = false;
    return v;
}

vec2 td_wfd_bilinear_active(vec2 sLocal, ivec4 cActive, out bool anyBad)
{
    ivec2 sz = cActive.zw - cActive.xy;
    vec2 cl = clamp(sLocal, vec2(0.0), vec2(float(sz.x - 1), float(sz.y - 1)));
    ivec2 i0 = ivec2(floor(cl));
    ivec2 i1 = min(sz - ivec2(1), i0 + ivec2(1));
    vec2 f = cl - vec2(i0);
    bool b00 = false, b10 = false, b01 = false, b11 = false;
    vec2 v00 = td_wfd_fetch_active(ivec2(i0.x, i0.y), cActive, b00);
    vec2 v10 = td_wfd_fetch_active(ivec2(i1.x, i0.y), cActive, b10);
    vec2 v01 = td_wfd_fetch_active(ivec2(i0.x, i1.y), cActive, b01);
    vec2 v11 = td_wfd_fetch_active(ivec2(i1.x, i1.y), cActive, b11);
    anyBad = b00 || b10 || b01 || b11;
    vec2 top = v00 + (v10 - v00) * f.x;
    vec2 bot = v01 + (v11 - v01) * f.x;
    return top * (1.0 - f.y) + bot * f.y;
}

void td_wfd_sample_direct(vec2 sLocal, ivec4 cActive, ivec2 p, out vec2 outUv, out int outFlags)
{
    ivec2 sz = cActive.zw - cActive.xy;
    outFlags = 0;
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
    if (sLocal.x >= 0.0 && sLocal.y >= 0.0 && sLocal.x <= float(sz.x - 1) && sLocal.y <= float(sz.y - 1))
    {
        bool anyBad = false;
        vec2 bv = td_wfd_bilinear_active(sLocal, cActive, anyBad);
        bool isBorder = !(sLocal.x >= 1.0 && sLocal.y >= 1.0 && sLocal.x < float(sz.x) - 2.0 && sLocal.y < float(sz.y) - 2.0);
        int bBit = isBorder ? 2 : 0;
        if (td_is_bad(bv.x) || td_is_bad(bv.y))
        {
            outUv = td_wfd_cur_fallback(p);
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
        vec2 fb = (u_same_ref_cur > 0.5) ? td_wfd_scale_ref(texelFetch(ref_uv, p, 0).xy) : td_in_code2(texelFetch(cur_uv, p, 0).xy);
        bool anyBad = false;
        vec2 bv = td_wfd_bilinear_active(sLocal, cActive, anyBad);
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
        vec2 base = td_wfd_fetch_active(i0, cActive, bBase);
        anyBad = bBase;
        vec2 acc = vec2(0.0);
        for (int j = 0; j < 4; ++j)
        {
            vec2 row = vec2(0.0);
            for (int i = 0; i < 4; ++i)
            {
                bool bt = false;
                vec2 tap = td_wfd_fetch_active(ivec2(i0.x - 1 + i, i0.y - 1 + j), cActive, bt);
                anyBad = anyBad || bt;
                row += wx[i] * (tap - base);
            }
            acc += wy[j] * row;
        }
        acc += base;
        if (td_is_bad(acc.x) || td_is_bad(acc.y))
        {
            outUv = td_wfd_cur_fallback(p);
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
        vec2 bv = td_wfd_bilinear_active(sLocal, cActive, anyBad);
        if (td_is_bad(bv.x) || td_is_bad(bv.y))
        {
            outUv = td_wfd_cur_fallback(p);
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
        vec2 fb = (u_same_ref_cur > 0.5) ? td_wfd_scale_ref(texelFetch(ref_uv, p, 0).xy) : td_in_code2(texelFetch(cur_uv, p, 0).xy);
        bool anyBad = false;
        vec2 bv = td_wfd_bilinear_active(sLocal, cActive, anyBad);
        outUv = vec2(td_is_bad(fb.x) ? bv.x : fb.x, td_is_bad(fb.y) ? bv.y : fb.y);
        outFlags = 0;
    }
#endif
}
)GLSL";

		extern const char* const kPassChromaWarpFineDownPart1 = R"GLSL(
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
ivec4 cActive = ivec4(cax0, cay0, cax1, cay1);
bool validRect = (cax1 > cax0) && (cay1 > cay0);
bool validHalf = (chax1 > chax0) && (chay1 > chay0);
int xMin = cax0;
int xMax = max(cax0, cax1 - 1);
int yMin = cay0;
int yMax = max(cay0, cay1 - 1);
int refIdx = int(round(u_ref_idx));
int motionSlot = clamp(int(round(u_motion_slot)), 0, 2);
bool flagsClear = (u_flags_clear > 0.5);
bool useH = (u_use_homography > 0.5);
bool enableSmoothWarp = (u_enable_smooth_warp > 0.5);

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
    {
        uint prevP = flagsClear ? 0u : uint(round(texelFetch(ref_flags_in, p, 0).x * 65535.0));
        uint np = td_pack_ref_flags(prevP, refIdx, 0);
        imageStore(bands_mh, p, td_ch_pack_mh(vec4(0.0)));
        imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
    }
    return;
}
#endif

// Workgroup-uniform 6x6 luma cell MV cache covering the full 22x22 halo + smooth-warp neighbors.
ivec2 c00 = td_coded_to_luma_cell(ivec2(clamp(baseX - TD_RAD_FINE, 0, TD_CH_W - 1), clamp(baseY - TD_RAD_FINE, 0, TD_CH_H - 1)));
ivec2 c11 = td_coded_to_luma_cell(ivec2(clamp(baseX + 15 + TD_RAD_FINE, 0, TD_CH_W - 1), clamp(baseY + 15 + TD_RAD_FINE, 0, TD_CH_H - 1)));
int minCx = max(0, c00.x - 1);
int maxCx = min(TD_CW - 1, c11.x + 1);
int minCy = max(0, c00.y - 1);
int maxCy = min(TD_CH - 1, c11.y + 1);
int spanX = maxCx - minCx + 1;
int spanY = maxCy - minCy + 1;
bool mvCacheOk = (spanX <= 6) && (spanY <= 6);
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
    td_wfd_mvx[tid] = ok ? mv.x : 0.0;
    td_wfd_mvy[tid] = ok ? mv.y : 0.0;
    td_wfd_mvok[tid] = ok ? 1u : 0u;
    td_wfd_mvcls[tid] = int(round(mm.x));
}
memoryBarrierShared();
barrier();

if (tid == 0)
{
    uint ldsFl = 0u;
    int tbX = 0, tbY = 0, tW = 30, tH = 30;
    if (mvCacheOk && validRect && mvCount > 0)
    {
        float minVx = 1e30, minVy = 1e30, maxVx = -1e30, maxVy = -1e30;
        int okCnt = 0;
        bool anyCamH = false;
        for (int i = 0; i < mvCount; ++i)
        {
            if (useH && td_wfd_mvcls[i] == TD_CLS_CAMERA)
                anyCamH = true;
            if (td_wfd_mvok[i] != 0u)
            {
                float vx = td_wfd_mvx[i] / float(TD_CSUB_X);
                float vy = td_wfd_mvy[i] / float(TD_CSUB_Y);
                minVx = min(minVx, vx);
                minVy = min(minVy, vy);
                maxVx = max(maxVx, vx);
                maxVy = max(maxVy, vy);
                okCnt += 1;
            }
        }
        int hMinX = clamp(baseX - TD_RAD_FINE, xMin, xMax) - cax0;
        int hMaxX = clamp(baseX + 15 + TD_RAD_FINE, xMin, xMax) - cax0;
        int hMinY = clamp(baseY - TD_RAD_FINE, yMin, yMax) - cay0;
        int hMaxY = clamp(baseY + 15 + TD_RAD_FINE, yMin, yMax) - cay0;
        if (!anyCamH && okCnt > 0 && abs(minVx) <= float(TD_CH_W) && abs(maxVx) <= float(TD_CH_W) &&
            abs(minVy) <= float(TD_CH_H) && abs(maxVy) <= float(TD_CH_H))
        {
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
            tbX = int(floor(float(hMinX) + minVx));
            tbY = int(floor(float(hMinY) + minVy));
            int mxX = int(floor(float(hMaxX) + maxVx)) + 1;
            int mxY = int(floor(float(hMaxY) + maxVy)) + 1;
#else
            tbX = int(floor(float(hMinX) + minVx)) - 1;
            tbY = int(floor(float(hMinY) + minVy)) - 1;
            int mxX = int(floor(float(hMaxX) + maxVx)) + 2;
            int mxY = int(floor(float(hMaxY) + maxVy)) + 2;
#endif
            int reqW = mxX - tbX + 1;
            int reqH = mxY - tbY + 1;
            if (reqW > 0 && reqW <= 30 && reqH > 0 && reqH <= 30)
            {
                tW = reqW; tH = reqH; ldsFl |= 1u;
            }
            else
            {
                int midIdx = mvCount / 2;
                if (td_wfd_mvok[midIdx] != 0u)
                {
                    float mvxC = td_wfd_mvx[midIdx] / float(TD_CSUB_X);
                    float mvyC = td_wfd_mvy[midIdx] / float(TD_CSUB_Y);
                    tbX = int(floor(float(hMinX) + mvxC)) - 3;
                    tbY = int(floor(float(hMinY) + mvyC)) - 3;
                    tW = 30; tH = 30; ldsFl |= 1u;
                }
            }
            if (okCnt == mvCount && minVx == maxVx && minVy == maxVy)
            {
                ldsFl |= 2u;
                int rF0 = TD_RAD_FINE;
                if (baseX - rF0 >= cax0 && baseX + 15 + rF0 < cax1 &&
                    baseY - rF0 >= cay0 && baseY + 15 + rF0 < cay1 &&
                    (ldsFl & 1u) != 0u)
                {
                    float sMinX = float(hMinX) + minVx;
                    float sMaxX = float(hMaxX) + minVx;
                    float sMinY = float(hMinY) + minVy;
                    float sMaxY = float(hMaxY) + minVy;
                    int szX = cax1 - cax0;
                    int szY = cay1 - cay0;
                    if (sMinX >= 1.0 && sMinY >= 1.0 &&
                        sMaxX < float(szX) - 2.0 && sMaxY < float(szY) - 2.0)
                    {
                        int iMinX = int(floor(sMinX));
                        int iMinY = int(floor(sMinY));
                        int iMaxX = int(floor(sMaxX));
                        int iMaxY = int(floor(sMaxY));
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
                        int rMinX = iMinX - tbX;
                        int rMinY = iMinY - tbY;
                        int rMaxX = iMaxX + 1 - tbX;
                        int rMaxY = iMaxY + 1 - tbY;
#else
                        int rMinX = (iMinX - 1) - tbX;
                        int rMinY = (iMinY - 1) - tbY;
                        int rMaxX = (iMaxX + 2) - tbX;
                        int rMaxY = (iMaxY + 2) - tbY;
#endif
                        if (rMinX >= 0 && rMinY >= 0 && rMaxX < tW && rMaxY < tH)
                            ldsFl |= 4u;
                    }
                }
            }
        }
    }
    td_wfd_tbase[0] = tbX;
    td_wfd_tbase[1] = tbY;
    td_wfd_tbase[2] = tW;
    td_wfd_tbase[3] = tH;
    td_wfd_lds_flags = ldsFl;
    td_wfd_any_bad = 0u;
}
memoryBarrierShared();
barrier();
uint ldsFlags = td_wfd_lds_flags;
bool useLds = ((ldsFlags & 1u) != 0u);
bool allSameMv = ((ldsFlags & 2u) != 0u);
int tileBaseX = td_wfd_tbase[0];
int tileBaseY = td_wfd_tbase[1];
int tileW = td_wfd_tbase[2];
int tileH = td_wfd_tbase[3];
ivec2 sz = cActive.zw - cActive.xy;
if (useLds)
{
    int rawN = tileW * tileH;
    for (int idx = tid; idx < rawN; idx += 256)
    {
        int ry = idx / tileW;
        int rx = idx - ry * tileW;
        ivec2 gq = cActive.xy + clamp(ivec2(tileBaseX + rx, tileBaseY + ry), ivec2(0), sz - ivec2(1));
        vec2 rv = td_wfd_scale_ref(texelFetch(ref_uv, gq, 0).xy);
        if (td_is_bad(rv.x) || td_is_bad(rv.y))
        {
            atomicOr(td_wfd_any_bad, 1u);
            td_ch_wfd_raw[ry][rx] = vec2(0.0);
        }
        else
        {
            td_ch_wfd_raw[ry][rx] = rv;
        }
    }
}
memoryBarrierShared();
barrier();
bool ldsClean = useLds && (td_wfd_any_bad == 0u);
bool fastUniformLds = ldsClean && ((ldsFlags & 4u) != 0u);
)GLSL";

		static const char* const kPassChromaWarpFineDownPart1b = R"GLSL(
int tileDim = 16 + 2 * TD_RAD_FINE;
int tileN = tileDim * tileDim;
vec2 cR = vec2(u_mid_code);
if (fastUniformLds)
{
    vec2 mv0 = vec2(td_wfd_mvx[0] / float(TD_CSUB_X), td_wfd_mvy[0] / float(TD_CSUB_Y));
    float s0x = float(baseX - TD_RAD_FINE - cax0) + mv0.x;
    float s0y = float(baseY - TD_RAD_FINE - cay0) + mv0.y;
    int i0x = int(floor(s0x));
    int i0y = int(floor(s0y));
    float fxU = s0x - float(i0x);
    float fyU = s0y - float(i0y);
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
    int offX = i0x - tileBaseX;
    int offY = i0y - tileBaseY;
    float w00 = (1.0 - fxU) * (1.0 - fyU);
    float w10 = fxU * (1.0 - fyU);
    float w01 = (1.0 - fxU) * fyU;
    float w11 = fxU * fyU;
    {
        int ty0 = tid / tileDim;
        int tx0 = tid - ty0 * tileDim;
        int rx0 = tx0 + offX;
        int ry0 = ty0 + offY;
        vec2 bv0 = w00 * td_ch_wfd_raw[ry0][rx0] + w10 * td_ch_wfd_raw[ry0][rx0 + 1] +
                   w01 * td_ch_wfd_raw[ry0 + 1][rx0] + w11 * td_ch_wfd_raw[ry0 + 1][rx0 + 1];
        td_ch_wfd0[ty0][tx0] = bv0 - cR;
    }
    int idx1 = tid + 256;
    if (idx1 < tileN)
    {
        int ty1 = idx1 / tileDim;
        int tx1 = idx1 - ty1 * tileDim;
        int rx1 = tx1 + offX;
        int ry1 = ty1 + offY;
        vec2 bv1 = w00 * td_ch_wfd_raw[ry1][rx1] + w10 * td_ch_wfd_raw[ry1][rx1 + 1] +
                   w01 * td_ch_wfd_raw[ry1 + 1][rx1] + w11 * td_ch_wfd_raw[ry1 + 1][rx1 + 1];
        td_ch_wfd0[ty1][tx1] = bv1 - cR;
    }
#else
    int offX = (i0x - 1) - tileBaseX;
    int offY = (i0y - 1) - tileBaseY;
    vec4 wxU = td_cubic_weights(fxU);
    vec4 wyU = td_cubic_weights(fyU);
    for (int idx = tid; idx < tileN; idx += 256)
    {
        int ty0 = idx / tileDim;
        int tx0 = idx - ty0 * tileDim;
        int rx0 = tx0 + offX;
        int ry0 = ty0 + offY;
        vec2 base = td_ch_wfd_raw[ry0 + 1][rx0 + 1];
        vec2 r0 = wxU.x * (td_ch_wfd_raw[ry0    ][rx0] - base) + wxU.y * (td_ch_wfd_raw[ry0    ][rx0 + 1] - base) + wxU.z * (td_ch_wfd_raw[ry0    ][rx0 + 2] - base) + wxU.w * (td_ch_wfd_raw[ry0    ][rx0 + 3] - base);
        vec2 r1 = wxU.x * (td_ch_wfd_raw[ry0 + 1][rx0] - base) + wxU.z * (td_ch_wfd_raw[ry0 + 1][rx0 + 2] - base) + wxU.w * (td_ch_wfd_raw[ry0 + 1][rx0 + 3] - base);
        vec2 r2 = wxU.x * (td_ch_wfd_raw[ry0 + 2][rx0] - base) + wxU.y * (td_ch_wfd_raw[ry0 + 2][rx0 + 1] - base) + wxU.z * (td_ch_wfd_raw[ry0 + 2][rx0 + 2] - base) + wxU.w * (td_ch_wfd_raw[ry0 + 2][rx0 + 3] - base);
        vec2 r3 = wxU.x * (td_ch_wfd_raw[ry0 + 3][rx0] - base) + wxU.y * (td_ch_wfd_raw[ry0 + 3][rx0 + 1] - base) + wxU.z * (td_ch_wfd_raw[ry0 + 3][rx0 + 2] - base) + wxU.w * (td_ch_wfd_raw[ry0 + 3][rx0 + 3] - base);
        td_ch_wfd0[ty0][tx0] = (base + (wyU.x * r0 + wyU.y * r1 + wyU.z * r2 + wyU.w * r3)) - cR;
    }
#endif
    int selfRx = (p.x - cax0) - tileBaseX;
    int selfRy = (p.y - cay0) - tileBaseY;
    int extraBadF = 0;
    bool selfInRaw = (selfRx >= 0 && selfRx < tileW && selfRy >= 0 && selfRy < tileH);
    if (!selfInRaw)
    {
        vec2 sr = td_wfd_scale_ref(texelFetch(ref_uv, p, 0).xy);
        extraBadF = (td_is_bad(sr.x) || td_is_bad(sr.y)) ? 4 : 0;
    }
    bool curBadF = false;
    if (flagsClear)
    {
        vec2 sc = (u_same_ref_cur > 0.5)
            ? (selfInRaw ? td_ch_wfd_raw[selfRy][selfRx] : td_wfd_scale_ref(texelFetch(ref_uv, p, 0).xy))
            : td_in_code2(texelFetch(cur_uv, p, 0).xy);
        curBadF = td_is_bad(sc.x) || td_is_bad(sc.y);
    }
    uint prevP = flagsClear ? 0u : uint(round(texelFetch(ref_flags_in, p, 0).x * 65535.0));
    uint np = td_pack_ref_flags(prevP, refIdx, 1 | extraBadF);
    if (extraBadF != 0 || curBadF)
        np |= 512u;
    imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
}
else
)GLSL";

		static const char* const kPassChromaWarpFineDownPart1c = R"GLSL(
for (int idx = tid; idx < tileN; idx += 256)
{
    int ty = idx / tileDim;
    int tx = idx - ty * tileDim;
    int gx = baseX - TD_RAD_FINE + tx;
    int gy = baseY - TD_RAD_FINE + ty;
    int sx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_CH_W - 1);
    int sy = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_CH_H - 1);
    ivec2 sp = ivec2(sx, sy);

    bool isInner = (tx >= TD_RAD_FINE && tx < TD_RAD_FINE + 16 && ty >= TD_RAD_FINE && ty < TD_RAD_FINE + 16);
    ivec2 qp = ivec2(gx, gy);
    bool innerInBounds = isInner && (qp.x < TD_CH_W && qp.y < TD_CH_H);
    bool innerInActive = innerInBounds && validRect && (qp.x >= cax0 && qp.x < cax1 && qp.y >= cay0 && qp.y < cay1);

    vec2 wUv = vec2(u_mid_code);
    int wFlags = 0;
    int extraBad = 0;
    bool curPixelBad = false;
    bool mvValid = false;
    bool hBad = false;
    bool mvBad = false;

    if (!validRect)
    {
        wUv = td_wfd_cur_fallback(sp);
    }
    else
    {
        ivec2 lc = td_coded_to_luma_cell(sp);
        vec2 mvLuma = vec2(0.0);
        int mvCls = 0;
        if (mvCacheOk && lc.x >= minCx && lc.x <= maxCx && lc.y >= minCy && lc.y <= maxCy)
        {
            int ci = (lc.y - minCy) * spanX + (lc.x - minCx);
            mvCls = td_wfd_mvcls[ci];
            if (td_wfd_mvok[ci] != 0u)
            {
                mvValid = true;
                mvLuma = vec2(td_wfd_mvx[ci], td_wfd_mvy[ci]);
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

        if (innerInActive)
        {
            int selfRx = (sp.x - cax0) - tileBaseX;
            int selfRy = (sp.y - cay0) - tileBaseY;
            if (!(ldsClean && selfRx >= 0 && selfRx < tileW && selfRy >= 0 && selfRy < tileH))
            {
                vec2 selfRef = td_wfd_scale_ref(texelFetch(ref_uv, sp, 0).xy);
                extraBad = (td_is_bad(selfRef.x) || td_is_bad(selfRef.y)) ? 4 : 0;
            }
            if (flagsClear)
            {
                vec2 selfCurCheck = (u_same_ref_cur > 0.5)
                    ? ((ldsClean && selfRx >= 0 && selfRx < tileW && selfRy >= 0 && selfRy < tileH)
                        ? td_ch_wfd_raw[selfRy][selfRx]
                        : td_wfd_scale_ref(texelFetch(ref_uv, sp, 0).xy))
                    : td_in_code2(texelFetch(cur_uv, sp, 0).xy);
                curPixelBad = td_is_bad(selfCurCheck.x) || td_is_bad(selfCurCheck.y);
            }
        }

        if (!mvValid)
        {
            wUv = td_wfd_cur_fallback(sp);
        }
        else
        {
            bool needDirect = false;
            vec2 sLocal = vec2(0.0);
            if (useH && mvCls == TD_CLS_CAMERA)
            {
                float lxC = td_coded_to_luma_x(float(sp.x));
                float lyC = td_coded_to_luma_y(float(sp.y));
                float hw = u_h6 * lxC + u_h7 * lyC + u_h8;
                float refLx = (abs(hw) > TD_HOMOGRAPHY_W_FLOOR) ? ((u_h0 * lxC + u_h1 * lyC + u_h2) / hw) : 0.0;
                float refLy = (abs(hw) > TD_HOMOGRAPHY_W_FLOOR) ? ((u_h3 * lxC + u_h4 * lyC + u_h5) / hw) : 0.0;
                hBad = td_is_bad(u_h0) || td_is_bad(u_h1) || td_is_bad(u_h2) ||
                       td_is_bad(u_h3) || td_is_bad(u_h4) || td_is_bad(u_h5) ||
                       td_is_bad(u_h6) || td_is_bad(u_h7) || td_is_bad(u_h8) ||
                       td_is_bad(hw) || !(abs(hw) > TD_HOMOGRAPHY_W_FLOOR) || td_is_bad(refLx) || td_is_bad(refLy);
                if (hBad)
                {
                    vec2 sr = td_wfd_scale_ref(texelFetch(ref_uv, sp, 0).xy);
                    vec2 cfb = td_wfd_cur_fallback(sp);
                    wUv = vec2(td_is_bad(sr.x) ? cfb.x : sr.x, td_is_bad(sr.y) ? cfb.y : sr.y);
                    wFlags = 4;
                }
                else
                {
                    sLocal = vec2(td_luma_to_coded_x(refLx) - float(cax0), td_luma_to_coded_y(refLy) - float(cay0));
                    needDirect = true;
                }
            }
            else if (mvBad)
            {
                vec2 sr = td_wfd_scale_ref(texelFetch(ref_uv, sp, 0).xy);
                vec2 cfb = td_wfd_cur_fallback(sp);
                wUv = vec2(td_is_bad(sr.x) ? cfb.x : sr.x, td_is_bad(sr.y) ? cfb.y : sr.y);
                wFlags = 4;
            }
            else
            {
                if (enableSmoothWarp && !allSameMv)
                {
                    float lxC = td_coded_to_luma_x(float(sp.x));
                    float lyC = td_coded_to_luma_y(float(sp.y));
                    float gxM = (lxC + 0.5) / float(TD_CELL_PX) - 0.5;
                    float gyM = (lyC + 0.5) / float(TD_CELL_PX) - 0.5;
                    int x0 = clamp(int(floor(gxM)), 0, TD_CW - 1);
                    int y0 = clamp(int(floor(gyM)), 0, TD_CH - 1);
                    int x1 = min(TD_CW - 1, x0 + 1);
                    int y1 = min(TD_CH - 1, y0 + 1);
                    float fx = clamp(gxM - float(x0), 0.0, 1.0);
                    float fy = clamp(gyM - float(y0), 0.0, 1.0);
                    float w00 = (1.0 - fx) * (1.0 - fy);
                    float w10 = fx * (1.0 - fy);
                    float w01 = (1.0 - fx) * fy;
                    float w11 = fx * fy;
                    float wSum = 0.0;
                    vec2 accMv = vec2(0.0);
                    if (mvCacheOk && x0 >= minCx && x1 <= maxCx && y0 >= minCy && y1 <= maxCy)
                    {
                        int i00 = (y0 - minCy) * spanX + (x0 - minCx);
                        int i10 = (y0 - minCy) * spanX + (x1 - minCx);
                        int i01 = (y1 - minCy) * spanX + (x0 - minCx);
                        int i11 = (y1 - minCy) * spanX + (x1 - minCx);
                        if (td_wfd_mvok[i00] != 0u) { wSum += w00; accMv += w00 * vec2(td_wfd_mvx[i00], td_wfd_mvy[i00]); }
                        if (td_wfd_mvok[i10] != 0u) { wSum += w10; accMv += w10 * vec2(td_wfd_mvx[i10], td_wfd_mvy[i10]); }
                        if (td_wfd_mvok[i01] != 0u) { wSum += w01; accMv += w01 * vec2(td_wfd_mvx[i01], td_wfd_mvy[i01]); }
                        if (td_wfd_mvok[i11] != 0u) { wSum += w11; accMv += w11 * vec2(td_wfd_mvx[i11], td_wfd_mvy[i11]); }
                    }
                    else
                    {
                        ivec2 tc00 = ivec2(motionSlot * TD_CW + x0, y0);
                        if (texelFetch(motion_meta, tc00, 0).y >= 0.5) { vec2 qv = texelFetch(motion_vec, tc00, 0).xy; if (!td_is_bad(qv.x) && !td_is_bad(qv.y)) { wSum += w00; accMv += w00 * qv; } }
                        ivec2 tc10 = ivec2(motionSlot * TD_CW + x1, y0);
                        if (texelFetch(motion_meta, tc10, 0).y >= 0.5) { vec2 qv = texelFetch(motion_vec, tc10, 0).xy; if (!td_is_bad(qv.x) && !td_is_bad(qv.y)) { wSum += w10; accMv += w10 * qv; } }
                        ivec2 tc01 = ivec2(motionSlot * TD_CW + x0, y1);
                        if (texelFetch(motion_meta, tc01, 0).y >= 0.5) { vec2 qv = texelFetch(motion_vec, tc01, 0).xy; if (!td_is_bad(qv.x) && !td_is_bad(qv.y)) { wSum += w01; accMv += w01 * qv; } }
                        ivec2 tc11 = ivec2(motionSlot * TD_CW + x1, y1);
                        if (texelFetch(motion_meta, tc11, 0).y >= 0.5) { vec2 qv = texelFetch(motion_vec, tc11, 0).xy; if (!td_is_bad(qv.x) && !td_is_bad(qv.y)) { wSum += w11; accMv += w11 * qv; } }
                    }
                    if (wSum > TD_NUM_FLOOR)
                        mvLuma = accMv / wSum;
                }
                vec2 mvCoded = vec2(mvLuma.x / float(TD_CSUB_X), mvLuma.y / float(TD_CSUB_Y));
                sLocal = vec2(float(sp.x - cax0), float(sp.y - cay0)) + mvCoded;
                bool ldsHit = false;
#if !(defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP)
                if (ldsClean && sLocal.x >= 1.0 && sLocal.y >= 1.0 &&
                    sLocal.x < float(sz.x) - 2.0 && sLocal.y < float(sz.y) - 2.0)
                {
                    ivec2 ldsI0 = ivec2(floor(sLocal));
                    int ldsRx = (ldsI0.x - 1) - tileBaseX;
                    int ldsRy = (ldsI0.y - 1) - tileBaseY;
                    if (ldsRx >= 0 && ldsRx + 3 < tileW && ldsRy >= 0 && ldsRy + 3 < tileH)
                    {
                        vec4 wx = td_cubic_weights(sLocal.x - float(ldsI0.x));
                        vec4 wy = td_cubic_weights(sLocal.y - float(ldsI0.y));
                        vec2 base = td_ch_wfd_raw[ldsRy + 1][ldsRx + 1];
                        vec2 r0 = wx.x * (td_ch_wfd_raw[ldsRy    ][ldsRx] - base) + wx.y * (td_ch_wfd_raw[ldsRy    ][ldsRx + 1] - base) + wx.z * (td_ch_wfd_raw[ldsRy    ][ldsRx + 2] - base) + wx.w * (td_ch_wfd_raw[ldsRy    ][ldsRx + 3] - base);
                        vec2 r1 = wx.x * (td_ch_wfd_raw[ldsRy + 1][ldsRx] - base) + wx.z * (td_ch_wfd_raw[ldsRy + 1][ldsRx + 2] - base) + wx.w * (td_ch_wfd_raw[ldsRy + 1][ldsRx + 3] - base);
                        vec2 r2 = wx.x * (td_ch_wfd_raw[ldsRy + 2][ldsRx] - base) + wx.y * (td_ch_wfd_raw[ldsRy + 2][ldsRx + 1] - base) + wx.z * (td_ch_wfd_raw[ldsRy + 2][ldsRx + 2] - base) + wx.w * (td_ch_wfd_raw[ldsRy + 2][ldsRx + 3] - base);
                        vec2 r3 = wx.x * (td_ch_wfd_raw[ldsRy + 3][ldsRx] - base) + wx.y * (td_ch_wfd_raw[ldsRy + 3][ldsRx + 1] - base) + wx.z * (td_ch_wfd_raw[ldsRy + 3][ldsRx + 2] - base) + wx.w * (td_ch_wfd_raw[ldsRy + 3][ldsRx + 3] - base);
                        vec2 acc = base + (wy.x * r0 + wy.y * r1 + wy.z * r2 + wy.w * r3);
                        if (td_is_bad(acc.x) || td_is_bad(acc.y)) { wUv = td_wfd_cur_fallback(sp); wFlags = 4; }
                        else                                      { wUv = acc; wFlags = 1; }
                        ldsHit = true;
                    }
                }
#endif
                if (!ldsHit && ldsClean && sLocal.x >= 0.0 && sLocal.y >= 0.0 &&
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
                        vec2 v00 = td_ch_wfd_raw[r0y][r0x];
                        vec2 v10 = td_ch_wfd_raw[r0y][r1x];
                        vec2 v01 = td_ch_wfd_raw[r1y][r0x];
                        vec2 v11 = td_ch_wfd_raw[r1y][r1x];
                        vec2 top = v00 + (v10 - v00) * f.x;
                        vec2 bot = v01 + (v11 - v01) * f.x;
                        vec2 bv = top * (1.0 - f.y) + bot * f.y;
                        bool isBorder = !(sLocal.x >= 1.0 && sLocal.y >= 1.0 && sLocal.x < float(sz.x) - 2.0 && sLocal.y < float(sz.y) - 2.0);
                        int bBit = isBorder ? 2 : 0;
                        if (td_is_bad(bv.x) || td_is_bad(bv.y)) { wUv = td_wfd_cur_fallback(sp); wFlags = bBit | 4; }
                        else                                    { wUv = bv; wFlags = bBit | 1; }
                        ldsHit = true;
                    }
                }
                if (!ldsHit)
                    needDirect = true;
            }
            if (needDirect)
                td_wfd_sample_direct(sLocal, cActive, sp, wUv, wFlags);
        }
    }

    vec2 cleanW = vec2(td_is_bad(wUv.x) ? u_mid_code : wUv.x, td_is_bad(wUv.y) ? u_mid_code : wUv.y);
    td_ch_wfd0[ty][tx] = cleanW - cR;

    if (innerInBounds)
    {
        uint prevP = flagsClear ? 0u : uint(round(texelFetch(ref_flags_in, qp, 0).x * 65535.0));
        uint np = 0u;
        if (!innerInActive)
        {
            np = td_pack_ref_flags(prevP, refIdx, 0);
        }
        else
        {
            int finalFl = (!mvValid) ? 0 : ((hBad || mvBad) ? 4 : (wFlags | extraBad));
            np = td_pack_ref_flags(prevP, refIdx, finalFl);
            if (hBad || extraBad != 0 || curPixelBad)
                np |= 512u;
        }
        imageStore(ref_flags_out, qp, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
    }
}
memoryBarrierShared();
barrier();
)GLSL";

		extern const char* const kPassChromaWarpFineDownPart2 = R"GLSL(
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
            vec2 s00 = td_ch_wfd0[by][bx];
            vec2 s10 = td_ch_wfd0[by][bx + 1];
            vec2 s01 = td_ch_wfd0[by + 1][bx];
            vec2 s11 = td_ch_wfd0[by + 1][bx + 1];
            vec2 avg = cR + (s00 + s10 + s01 + s11) / 4.0;
            imageStore(half_area_out, hp, vec4(td_ch_pack_l(avg), 0.0, 0.0));
        }
    }
}

int hN = tileDim * 16;
for (int idx = tid; idx < hN; idx += 256)
{
    int ty = idx / 16;
    int tx = idx - ty * 16;
    int c = tx + TD_RAD_FINE;
    vec2 cVal = td_ch_wfd0[ty][c];
    vec2 dFineH = vec2(0.0);
    for (int k = 1; k <= TD_RAD_FINE; ++k)
        dFineH += TD_TAP_FINE[TD_RAD_FINE + k] * ((td_ch_wfd0[ty][c - k] - cVal) + (td_ch_wfd0[ty][c + k] - cVal));
    td_ch_wfd1[ty][tx] = cVal + dFineH;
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
vec2 cV = td_ch_wfd1[cyCenter][lx];
vec2 dFineV = vec2(0.0);
for (int k = 1; k <= TD_RAD_FINE; ++k)
    dFineV += TD_TAP_FINE[TD_RAD_FINE + k] * ((td_ch_wfd1[cyCenter - k][lx] - cV) + (td_ch_wfd1[cyCenter + k][lx] - cV));

vec2 srcRel = td_ch_wfd0[cyCenter][lx + TD_RAD_FINE];
vec2 bH = (srcRel - cV) - dFineV;
vec2 gFine = cR + cV + dFineV;
imageStore(bands_mh, p, td_ch_pack_mh(vec4(gFine.x, gFine.y, bH.x, bH.y)));
)GLSL";

		const std::string& CachedPassChromaWarpFineDownBody()
		{
			static const std::string cached = std::string(kPassChromaWarpFineDownPart1) + kPassChromaWarpFineDownPart1b + kPassChromaWarpFineDownPart1c + kPassChromaWarpFineDownPart2;
			return cached;
		}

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
vec2 centerVal = td_in_code2(texelFetch(src_uv, p, 0).xy);
if (td_is_bad(centerVal.x)) centerVal.x = u_mid_code;
if (td_is_bad(centerVal.y)) centerVal.y = u_mid_code;
vec2 acc = vec2(0.0);
float wSum = 0.0;
for (int k = -rad; k <= rad; ++k)
{
    int sx = clamp(p.x + k, cax0, xMax);
    vec2 v = td_in_code2(texelFetch(src_uv, ivec2(sx, p.y), 0).xy);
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
                float clCE3 = max(0.0, cE3 - stepNoiseVar * TD_GAIN_LOW_DEMEAN);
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
                    float clCE3 = max(0.0, cE3 - stepNoiseVar * TD_GAIN_LOW_DEMEAN);
                    float cFDeb = (clCM2 + clCE3 > TD_NUM_FLOOR) ? (clCM2 / (clCM2 + clCE3 + TD_NUM_FLOOR)) : cF;
                    float clRM2 = max(0.0, rM2 - TD_BASE_QUANT_VAR * TD_GAIN_MID);
                    float clRE3 = max(0.0, rE3 - TD_BASE_QUANT_VAR * TD_GAIN_LOW_DEMEAN);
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
                    vec2 rv = td_rec_code2(texelFetch(rec_uv, p, 0).xy);
                    vec2 cv = sameCleanRec ? rv : td_in_code2(texelFetch(cur_uv, p, 0).xy);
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
    imageStore(ch_ref_energy, ivec2(cell.x, 2 * TD_CH + cell.y), vec4(rM2_0.x, rM2_1.x, rM2_2.x, totCurM.x * invN));
    imageStore(ch_ref_energy, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), vec4(rH2_0.x, rH2_1.x, rH2_2.x, totCurH.x * invN));
    imageStore(ch_ref_energy, ivec2(cell.x, 3 * TD_CH + cell.y), vec4(rM2_0.y, rM2_1.y, rM2_2.y, totCurM.y * invN));
    imageStore(ch_ref_energy, ivec2(TD_CW + cell.x, 3 * TD_CH + cell.y), vec4(rH2_0.y, rH2_1.y, rH2_2.y, totCurH.y * invN));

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
                float clCE3 = max(0.0, cE3 - stepNoiseVar * TD_GAIN_LOW_DEMEAN);
                float cFDeb = (clCM2 + clCE3 > TD_NUM_FLOOR) ? (clCM2 / (clCM2 + clCE3 + TD_NUM_FLOOR)) : cF;
                float clRM2 = max(0.0, rM2 - TD_BASE_QUANT_VAR * TD_GAIN_MID);
                float clRE3 = max(0.0, rE3 - TD_BASE_QUANT_VAR * TD_GAIN_LOW_DEMEAN);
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
    td_c2a_meta[5] = nAct;
    td_c2a_meta[6] = float(totBadMask);
    td_c2a_meta[7] = 0.0;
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
    if (s == 1)
    {
        td_c2a_m[0] = (!skipMoments && tN > 0.5 && (tN < td_c2a_meta[5] - 0.5 || td_c2a_meta[6] > 0.5)) ? 1u : 0u;
        td_c2a_m[2] = floatBitsToUint(tN);
    }
    if (s == 2)
    {
        td_c2a_m[1] = (!skipMoments && tN > 0.5 && (tN < td_c2a_meta[5] - 0.5 || td_c2a_meta[6] > 0.5)) ? 1u : 0u;
        td_c2a_m[3] = floatBitsToUint(tN);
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
memoryBarrierShared();
barrier();
bool needAvM = (td_c2a_m[0] != 0u);
bool needAvH = (td_c2a_m[1] != 0u);
if (needAvM || needAvH)
{
    vec2 avCurM = vec2(0.0), avRefM0 = vec2(0.0), avRefM1 = vec2(0.0), avRefM2 = vec2(0.0);
    vec2 avCurH = vec2(0.0), avRefH0 = vec2(0.0), avRefH1 = vec2(0.0), avRefH2 = vec2(0.0);
    int avMask = (needAvM ? cellGateMaskMH : 0) | (needAvH ? cellGateMaskH : 0);
    for (int sy = 0; sy < subY; ++sy)
    {
        for (int sx = 0; sx < subX; ++sx)
        {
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
                    uint packedFl = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
                    int rVm = 0;
                    if (K > 0 && (td_unpack_ref_flags(packedFl, 0) & 1) != 0) rVm |= 1;
                    if (K > 1 && (td_unpack_ref_flags(packedFl, 1) & 1) != 0) rVm |= 2;
                    if (K > 2 && (td_unpack_ref_flags(packedFl, 2) & 1) != 0) rVm |= 4;
                    bool doM = needAvM && (cellGateMaskMH != 0) && ((rVm & cellGateMaskMH) == cellGateMaskMH);
                    bool doH = needAvH && (cellGateMaskH != 0) && ((rVm & cellGateMaskH) == cellGateMaskH);
                    if (doM || doH)
                    {
                        vec4 cMH = td_ch_unpack_mh(texelFetch(cur_mh, p, 0));
#if defined(TD_CH_HALF_L) && TD_CH_HALF_L
                        if (doM) cMH.xy = cMH.xy - td_ch_fetch_l(cur_l, p, cHalfActive);
#endif
                        vec4 r0 = vec4(0.0), r1 = vec4(0.0), r2 = vec4(0.0);
                        if ((avMask & 1) != 0)
                        {
                            r0 = td_ch_unpack_mh(texelFetch(ref_mh_0, p, 0));
#if defined(TD_CH_HALF_L) && TD_CH_HALF_L
                            if (doM) r0.xy = r0.xy - td_ch_fetch_l(ref_l_0, p, cHalfActive);
#endif
                        }
                        if ((avMask & 2) != 0)
                        {
                            r1 = td_ch_unpack_mh(texelFetch(ref_mh_1, p, 0));
#if defined(TD_CH_HALF_L) && TD_CH_HALF_L
                            if (doM) r1.xy = r1.xy - td_ch_fetch_l(ref_l_1, p, cHalfActive);
#endif
                        }
                        if ((avMask & 4) != 0)
                        {
                            r2 = td_ch_unpack_mh(texelFetch(ref_mh_2, p, 0));
#if defined(TD_CH_HALF_L) && TD_CH_HALF_L
                            if (doM) r2.xy = r2.xy - td_ch_fetch_l(ref_l_2, p, cHalfActive);
#endif
                        }
                        if (doM)
                        {
                            bool okM = true;
                            if ((cellGateMaskMH & 1) != 0) { vec2 d = cMH.xy - r0.xy; if (td_is_bad(d.x) || td_is_bad(d.y)) okM = false; }
                            if (okM && (cellGateMaskMH & 2) != 0) { vec2 d = cMH.xy - r1.xy; if (td_is_bad(d.x) || td_is_bad(d.y)) okM = false; }
                            if (okM && (cellGateMaskMH & 4) != 0) { vec2 d = cMH.xy - r2.xy; if (td_is_bad(d.x) || td_is_bad(d.y)) okM = false; }
                            if (okM)
                            {
                                avCurM += cMH.xy * cMH.xy;
                                if ((cellGateMaskMH & 1) != 0) avRefM0 += r0.xy * r0.xy;
                                if ((cellGateMaskMH & 2) != 0) avRefM1 += r1.xy * r1.xy;
                                if ((cellGateMaskMH & 4) != 0) avRefM2 += r2.xy * r2.xy;
                            }
                        }
                        if (doH)
                        {
                            bool okH = true;
                            if ((cellGateMaskH & 1) != 0) { vec2 d = cMH.zw - r0.zw; if (td_is_bad(d.x) || td_is_bad(d.y)) okH = false; }
                            if (okH && (cellGateMaskH & 2) != 0) { vec2 d = cMH.zw - r1.zw; if (td_is_bad(d.x) || td_is_bad(d.y)) okH = false; }
                            if (okH && (cellGateMaskH & 4) != 0) { vec2 d = cMH.zw - r2.zw; if (td_is_bad(d.x) || td_is_bad(d.y)) okH = false; }
                            if (okH)
                            {
                                avCurH += cMH.zw * cMH.zw;
                                if ((cellGateMaskH & 1) != 0) avRefH0 += r0.zw * r0.zw;
                                if ((cellGateMaskH & 2) != 0) avRefH1 += r1.zw * r1.zw;
                                if ((cellGateMaskH & 4) != 0) avRefH2 += r2.zw * r2.zw;
                            }
                        }
                    }
                }
            }
        }
    }
    td_c2a_sh[0  * 65 + tid] = avCurM.x;  td_c2a_sh[1  * 65 + tid] = avCurM.y;
    td_c2a_sh[2  * 65 + tid] = avRefM0.x; td_c2a_sh[3  * 65 + tid] = avRefM0.y;
    td_c2a_sh[4  * 65 + tid] = avRefM1.x; td_c2a_sh[5  * 65 + tid] = avRefM1.y;
    td_c2a_sh[6  * 65 + tid] = avRefM2.x; td_c2a_sh[7  * 65 + tid] = avRefM2.y;
    td_c2a_sh[8  * 65 + tid] = avCurH.x;  td_c2a_sh[9  * 65 + tid] = avCurH.y;
    td_c2a_sh[10 * 65 + tid] = avRefH0.x; td_c2a_sh[11 * 65 + tid] = avRefH0.y;
    td_c2a_sh[12 * 65 + tid] = avRefH1.x; td_c2a_sh[13 * 65 + tid] = avRefH1.y;
    td_c2a_sh[14 * 65 + tid] = avRefH2.x; td_c2a_sh[15 * 65 + tid] = avRefH2.y;
    memoryBarrierShared();
    barrier();
    if (tid < 32)
    {
        int s = tid & 15;
        int halfIdx = tid >> 4;
        int bo = s * 65 + halfIdx * 32;
        float acc = 0.0;
        for (int i = 0; i < 32; ++i) acc += td_c2a_sh[bo + i];
        td_c2a_row[s * 2 + halfIdx] = acc;
    }
    memoryBarrierShared();
    barrier();
    if (tid == 0)
    {
        if (needAvM)
        {
            float invAvM = 1.0 / uintBitsToFloat(td_c2a_m[2]);
            vec2 cM = vec2(td_c2a_row[0] + td_c2a_row[1], td_c2a_row[2] + td_c2a_row[3]) * invAvM;
            vec2 m0 = vec2(td_c2a_row[4] + td_c2a_row[5], td_c2a_row[6] + td_c2a_row[7]) * invAvM;
            vec2 m1 = vec2(td_c2a_row[8] + td_c2a_row[9], td_c2a_row[10] + td_c2a_row[11]) * invAvM;
            vec2 m2 = vec2(td_c2a_row[12] + td_c2a_row[13], td_c2a_row[14] + td_c2a_row[15]) * invAvM;
            imageStore(ch_ref_energy, ivec2(cell.x, 2 * TD_CH + cell.y), vec4(m0.x, m1.x, m2.x, cM.x));
            imageStore(ch_ref_energy, ivec2(cell.x, 3 * TD_CH + cell.y), vec4(m0.y, m1.y, m2.y, cM.y));
        }
        if (needAvH)
        {
            float invAvH = 1.0 / uintBitsToFloat(td_c2a_m[3]);
            vec2 cH = vec2(td_c2a_row[16] + td_c2a_row[17], td_c2a_row[18] + td_c2a_row[19]) * invAvH;
            vec2 h0 = vec2(td_c2a_row[20] + td_c2a_row[21], td_c2a_row[22] + td_c2a_row[23]) * invAvH;
            vec2 h1 = vec2(td_c2a_row[24] + td_c2a_row[25], td_c2a_row[26] + td_c2a_row[27]) * invAvH;
            vec2 h2 = vec2(td_c2a_row[28] + td_c2a_row[29], td_c2a_row[30] + td_c2a_row[31]) * invAvH;
            imageStore(ch_ref_energy, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), vec4(h0.x, h1.x, h2.x, cH.x));
            imageStore(ch_ref_energy, ivec2(TD_CW + cell.x, 3 * TD_CH + cell.y), vec4(h0.y, h1.y, h2.y, cH.y));
        }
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
    float refQuantFloor = TD_BASE_QUANT_VAR * TD_GAIN_FINE;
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
    float ownGC = (u_has_clean_split > 0.5 && ogCell.z > 0.5) ? max(0.0, ((chIdx == 0) ? ogCell.x : ogCell.y) / ogCell.z) : 0.0;
    float grainGateChEb = td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, ownGC + baseRetG);
    float retG = baseRetG * grainGateChEb;
    float retGLow = td_eff_low_band_base_grain_var(baseRetG, ownGC, TD_GAIN_LOW, grainGateChEb, u_has_clean_split > 0.5);
    float mVar = (chIdx == 0) ? max(0.0, texelFetch(cell_stats_cb, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0).z)
                              : max(0.0, texelFetch(cell_stats_cr, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0).z);
    float hVar = (chIdx == 0) ? max(0.0, texelFetch(cell_stats_cb, ivec2(2 * TD_CW + cell.x, 2 * TD_CH + cell.y), 0).z)
                              : max(0.0, texelFetch(cell_stats_cr, ivec2(2 * TD_CW + cell.x, 2 * TD_CH + cell.y), 0).z);
    float cleanTexMH = max(0.0, mVar - baseRetG * TD_GAIN_MID * u_psd_mid) +
                       max(0.0, hVar - baseRetG * TD_GAIN_FINE * u_psd_fine);
    int cellAc = (cleanTexMH > u_activity_tex_floor) ? 1 : 0;
    if (!cellNonFin && u_has_clean_split < 0.5 && baseRetG <= TD_NUM_FLOOR && !coarseOnly && !isFace && !focusChange && !isDefoc)
    {
        // MED-2: Gate unsplit Projection-IR grain by the 2..4 * TD_BASE_QUANT_VAR quantization-SNR
        // smoothstep, matching CPU TdV2Chroma.cpp and GPU Pass 2B (TdV2ChromaShadersBack.cpp).
        float rawProjIr = td_chroma_unsplit_proj_ir(cell, chIdx, K, hPoolR);
        float projGate = td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, rawProjIr);
        retG = rawProjIr * projGate;
        retGLow = retG;
    }

    bool refBlurrierM0 = false;
    bool refBlurrierM1 = false;
    bool refBlurrierM2 = false;
    bool refBlurrierPoolM0 = false;
    bool refBlurrierPoolM1 = false;
    bool refBlurrierPoolM2 = false;
    bool hAttEbM0 = false;
    bool hAttEbM1 = false;
    bool hAttEbM2 = false;
    float ownNmEbPoolRef = 0.0;
    float ownCMEb[3][3];
    for (int oi = 0; oi < 3; ++oi) for (int oj = 0; oj < 3; ++oj) ownCMEb[oi][oj] = 0.0;
    bool hasOwnCMEb = false;
    bool asymEbPrep = (u_enable_asym_blind_c > 0.5);
    vec3 ownDhEb = vec3(0.0);
    if (!cellNonFin && !coarseOnly)
    {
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
        vec4 mT0 = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(TD_CW + cell.x, cell.y), 0)
                                : texelFetch(cell_stats_cr, ivec2(TD_CW + cell.x, cell.y), 0);
        if (mT0.x > 0.5)
        {
            ownNmEbPoolRef = mT0.x;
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
            vec2 cSubVecEb = vec2(max(1.0, float(TD_CSUB_X)), max(1.0, float(TD_CSUB_Y)));
            if (K > 0 && !td_is_exact_copy(0) && texelFetch(motion_gate, ivec2(cell.x, cell.y), 0).y > 0.0)
            {
                vec2 mvC0 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(0), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / cSubVecEb;
                float wgM0 = td_band_warp_gain(1, mvC0), wgH0 = td_band_warp_gain(2, mvC0);
                bool hAtt0 = (max(0.0, chRefEH0.x - gTermHM) < wgH0 * curCleanHChM) ||
                             (asymEbPrep && (((chRefEH0.x - wgH0 * chRefEH0.w) - ownDhEb.x) <= qMarginChHM));
                hAttEbM0 = hAtt0;
                refBlurrierM0 = hAtt0 && td_ref_spatially_blurrier(chRefEM0.w, chRefEM0.x, ownDm.x, gTermM, qMarginChM, nEffOwnM, wgM0);
            }
            if (K > 1 && !td_is_exact_copy(1) && texelFetch(motion_gate, ivec2(TD_CW + cell.x, cell.y), 0).y > 0.0)
            {
                vec2 mvC1 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(1), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / cSubVecEb;
                float wgM1 = td_band_warp_gain(1, mvC1), wgH1 = td_band_warp_gain(2, mvC1);
                bool hAtt1 = (max(0.0, chRefEH0.y - gTermHM) < wgH1 * curCleanHChM) ||
                             (asymEbPrep && (((chRefEH0.y - wgH1 * chRefEH0.w) - ownDhEb.y) <= qMarginChHM));
                hAttEbM1 = hAtt1;
                refBlurrierM1 = hAtt1 && td_ref_spatially_blurrier(chRefEM0.w, chRefEM0.y, ownDm.y, gTermM, qMarginChM, nEffOwnM, wgM1);
            }
            if (K > 2 && !td_is_exact_copy(2) && texelFetch(motion_gate, ivec2(2 * TD_CW + cell.x, cell.y), 0).y > 0.0)
            {
                vec2 mvC2 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(2), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / cSubVecEb;
                float wgM2 = td_band_warp_gain(1, mvC2), wgH2 = td_band_warp_gain(2, mvC2);
                bool hAtt2 = (max(0.0, chRefEH0.z - gTermHM) < wgH2 * curCleanHChM) ||
                             (asymEbPrep && (((chRefEH0.z - wgH2 * chRefEH0.w) - ownDhEb.z) <= qMarginChHM));
                hAttEbM2 = hAtt2;
                refBlurrierM2 = hAtt2 && td_ref_spatially_blurrier(chRefEM0.w, chRefEM0.z, ownDm.z, gTermM, qMarginChM, nEffOwnM, wgM2);
            }
        }
    }
    bool asymEbLoop = (u_enable_asym_blind_c > 0.5);
    for (int bOrd = 0; bOrd < 3; ++bOrd)
    {
        int b = (bOrd == 0) ? 1 : ((bOrd == 1) ? 2 : 0);
        vec4 outRec = vec4(0.0);
        vec4 outRecPerRef[4];
        outRecPerRef[0] = vec4(0.0);
        outRecPerRef[1] = vec4(0.0);
        outRecPerRef[2] = vec4(0.0);
        outRecPerRef[3] = vec4(0.0);
        bool bestBlurPerRef[4];
        bestBlurPerRef[0] = true; bestBlurPerRef[1] = true; bestBlurPerRef[2] = true; bestBlurPerRef[3] = true;
        float bestCkkPerRef[4];
        bestCkkPerRef[0] = 1e30; bestCkkPerRef[1] = 1e30; bestCkkPerRef[2] = 1e30; bestCkkPerRef[3] = 1e30;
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
                float poolCurESum = 0.0;
                vec3 poolRefESum = vec3(0.0);
                float poolECnt = 0.0;
                float poolGrainSum = 0.0;
                float poolGrainCnt = 0.0;
                bool hasOwnEb = false;
                vec3 ownDiagEb = vec3(0.0);
                float ownNEb = 0.0;
                float centerTraceEb = 0.0;
                {
                    vec4 cT0Eb = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(b * TD_CW + cell.x, cell.y), 0)
                                              : texelFetch(cell_stats_cr, ivec2(b * TD_CW + cell.x, cell.y), 0);
                    if (cT0Eb.x > 0.5)
                    {
                        vec4 cT1Eb = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(b * TD_CW + cell.x, TD_CH + cell.y), 0)
                                                  : texelFetch(cell_stats_cr, ivec2(b * TD_CW + cell.x, TD_CH + cell.y), 0);
                        vec4 cT2Eb = (chIdx == 0) ? texelFetch(cell_stats_cb, ivec2(b * TD_CW + cell.x, 2 * TD_CH + cell.y), 0)
                                                  : texelFetch(cell_stats_cr, ivec2(b * TD_CW + cell.x, 2 * TD_CH + cell.y), 0);
                        float invC0Eb = 1.0 / cT0Eb.x;
                        ownDiagEb = vec3(
                            max(0.0, cT1Eb.x * invC0Eb + cT0Eb.y * cT0Eb.y),
                            max(0.0, cT1Eb.w * invC0Eb + cT0Eb.z * cT0Eb.z),
                            max(0.0, cT2Eb.y * invC0Eb + cT0Eb.w * cT0Eb.w));
                        ownNEb = cT0Eb.x;
                        hasOwnEb = true;
                        if ((centerMask & 1) != 0) centerTraceEb += ownDiagEb.x;
                        if ((centerMask & 2) != 0) centerTraceEb += ownDiagEb.y;
                        if ((centerMask & 4) != 0) centerTraceEb += ownDiagEb.z;
                    }
                }
                float centerGateScaleEb = max(centerTraceEb, TD_BASE_QUANT_VAR * td_band_gain(b));
)GLSL";

		extern const char* const kPassChromaEbPriorPrepPart1b = R"GLSL(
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
                        if (b != 1 && (dx != 0 || dy != 0) && hasOwnEb)
                        {
                            float invNcEb = 1.0 / nc;
                            float nTrEb = 0.0;
                            if ((centerMask & 1) != 0) nTrEb += max(0.0, t1.x * invNcEb + muc.x * muc.x);
                            if ((centerMask & 2) != 0) nTrEb += max(0.0, t1.w * invNcEb + muc.y * muc.y);
                            if ((centerMask & 4) != 0) nTrEb += max(0.0, t2.y * invNcEb + muc.z * muc.z);
                            if (nTrEb > 9.0 * centerGateScaleEb) continue;
                        }
                        {
                            vec4 nPtC = texelFetch(cell_prior, ivec2(ncx, ncy), 0);
                            float nRawG = (chIdx == 0) ? nPtC.x : ((u_cell_prior_has_cr_grain > 0.5) ? nPtC.w : nPtC.x);
                            float nBaseRetG = (td_is_bad(nRawG) || nRawG < 0.0) ? 0.0 : nRawG;
                            float nBandGC = (b == 0) ? retGLow : retG;
                            if (u_has_clean_split > 0.5 || baseRetG > TD_NUM_FLOOR || nBaseRetG > TD_NUM_FLOOR)
                            {
                                vec3 nOgC = texelFetch(cell_own_grain, ivec2(ncx, ncy), 0).xyz;
                                float nOwnGC = (u_has_clean_split > 0.5 && nOgC.z > 0.5) ? max(0.0, ((chIdx == 0) ? nOgC.x : nOgC.y) / nOgC.z) : 0.0;
                                float nGGC = td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, nOwnGC + nBaseRetG);
                                nBandGC = (b == 0)
                                    ? td_eff_low_band_base_grain_var(nBaseRetG, nOwnGC, TD_GAIN_LOW, nGGC, u_has_clean_split > 0.5)
                                    : (nBaseRetG * nGGC);
                            }
                            poolGrainSum += nc * nBandGC;
                            poolGrainCnt += nc;
                        }
                        if (b >= 1)
                        {
                            vec4 nRefEC = texelFetch(ch_ref_energy, ivec2(((b == 1) ? 0 : TD_CW) + ncx, (2 + chIdx) * TD_CH + ncy), 0);
                            poolCurESum += nc * nRefEC.w;
                            poolRefESum += nc * nRefEC.xyz;
                            poolECnt += nc;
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
                    float poolCurE = (b >= 1 && poolECnt > 0.5) ? (poolCurESum / poolECnt) : ((b == 1) ? chRefEM.w : chRefEH.w);
                    vec3 poolRefE = (b >= 1 && poolECnt > 0.5) ? (poolRefESum / poolECnt) : ((b == 1) ? chRefEM.xyz : chRefEH.xyz);
                    bool bestBlurrier = true;
                    float bestCkk = 1e30;
                    for (int k = 0; k < K; ++k)
                    {
                        if (td_is_exact_copy(k) || (centerMask & (1 << k)) == 0) continue;
                        int partner = td_find_independent_a1_partner_masked(K, k, centerMask);
                        if (partner < 0) continue;
                        if (td_refs_collinear(C[k][k], C[partner][partner], C[k][partner], bGain)) continue;
                        float effRetGChEb = (b == 0) ? retGLow : retG;
                        float gTerm = max(0.0, effRetGChEb) * max(0.0, bGain) * max(0.0, psdScale);
                        float poolBandGChEb = (poolGrainCnt > 0.5) ? (poolGrainSum / poolGrainCnt) : effRetGChEb;
                        float poolGTermChEb = max(0.0, poolBandGChEb) * max(0.0, bGain) * max(0.0, psdScale);
                        float rawCBase = C[k][partner] - poolGTermChEb;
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
                        bool blurrierEb = (k == 0)
                            ? (refBlurrierM0 || (b >= 1 && refBlurrierPoolM0))
                            : ((k == 1) ? (refBlurrierM1 || (b >= 1 && refBlurrierPoolM1))
                                        : (refBlurrierM2 || (b >= 1 && refBlurrierPoolM2)));
                        if (b == 1)
                        {
                            float refBandE = (k == 0) ? chRefEM.x : ((k == 1) ? chRefEM.y : chRefEM.z);
                            float ownCkkCoh1 = hasOwnCMEb ? ownCMEb[k][k] : C[k][k];
                            cleanCurE = max(0.0, chRefEM.w - gTerm);
                            cleanRefE = td_coherent_ref_band_energy(chRefEM.w, refBandE, ownCkkCoh1, gTerm);
                            if (!blurrierEb && hasOwnCMEb && asymEbLoop && nPool > ownNmEbPoolRef + 0.5)
                            {
                                bool hAttEbK = (k == 0) ? hAttEbM0 : ((k == 1) ? hAttEbM1 : hAttEbM2);
                                if (hAttEbK)
                                {
                                    vec2 mvCKPool = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(k), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / vec2(max(1.0, float(TD_CSUB_X)), max(1.0, float(TD_CSUB_Y)));
                                    float wgMEbPool = td_band_warp_gain(1, mvCKPool);
                                    float poolRefEK = (k == 0) ? poolRefE.x : ((k == 1) ? poolRefE.y : poolRefE.z);
                                    float nEffPoolEb = td_effective_samples_for_band(1, nPool);
                                    blurrierEb = td_ref_spatially_blurrier(poolCurE, poolRefEK, C[k][k], gTerm, qMarginChEb, nEffPoolEb, wgMEbPool);
                                    if (blurrierEb)
                                    {
                                        if (k == 0) refBlurrierPoolM0 = true;
                                        else if (k == 1) refBlurrierPoolM1 = true;
                                        else refBlurrierPoolM2 = true;
                                    }
                                }
                            }
                            if (!hasOwnCMEb)
                            {
                                vec2 mvCK = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(k), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / vec2(max(1.0, float(TD_CSUB_X)), max(1.0, float(TD_CSUB_Y)));
                                float wgMEb = td_band_warp_gain(1, mvCK), wgHEb = td_band_warp_gain(2, mvCK);
                                float refBandHEb = (k == 0) ? chRefEH.x : ((k == 1) ? chRefEH.y : chRefEH.z);
                                float gTermHEb = max(0.0, retG) * TD_GAIN_FINE * max(0.0, u_psd_fine);
                                float qMarginChHM = effBlurNoiseChEb * TD_GAIN_FINE * ebChStepSc * ebChStepSc;
                                float ownDhEbK = (k == 0) ? ownDhEb.x : ((k == 1) ? ownDhEb.y : ownDhEb.z);
                                bool hAlsoAttenEb = (max(0.0, refBandHEb - gTermHEb) < wgHEb * max(0.0, chRefEH.w - gTermHEb)) ||
                                                    (asymEbLoop && (((refBandHEb - wgHEb * chRefEH.w) - ownDhEbK) <= qMarginChHM));
                                float nEffOwnEb = td_effective_samples_for_band(1, nPool);
                                blurrierEb = hAlsoAttenEb && td_ref_spatially_blurrier(chRefEM.w, refBandE, C[k][k], gTerm, qMarginChEb, nEffOwnEb, wgMEb);
                                if (blurrierEb)
                                {
                                    if (k == 0) refBlurrierM0 = true;
                                    else if (k == 1) refBlurrierM1 = true;
                                    else refBlurrierM2 = true;
                                }
                            }
                        }
                        else if (b == 2)
                        {
                            float refBandE = (k == 0) ? chRefEH.x : ((k == 1) ? chRefEH.y : chRefEH.z);
                            float ownCkkEb = hasOwnEb ? ((k == 0) ? ownDiagEb.x : ((k == 1) ? ownDiagEb.y : ownDiagEb.z)) : C[k][k];
                            cleanCurE = max(0.0, chRefEH.w - gTerm);
                            cleanRefE = td_coherent_ref_band_energy(chRefEH.w, refBandE, ownCkkEb, gTerm);
                            if (!blurrierEb && betaBiPred > 0.0)
                            {
                                vec2 mvCK = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(k), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / vec2(max(1.0, float(TD_CSUB_X)), max(1.0, float(TD_CSUB_Y)));
                                float wgHEb = td_band_warp_gain(2, mvCK);
                                float nEffOwnEb = td_effective_samples_for_band(2, hasOwnEb ? ownNEb : nPool);
                                blurrierEb = td_ref_spatially_blurrier(chRefEH.w, refBandE, ownCkkEb, gTerm, qMarginChEb, nEffOwnEb, wgHEb);
                            }
                        }
)GLSL";

		extern const char* const kPassChromaEbPriorPrepPart2b = R"GLSL(
                        if (betaBiPred > 0.0)
                        {
                            float uPerpClean = td_est_ortho_bipred(C[k][k], C[partner][partner], C[k][partner], poolBandGChEb, bGain, psdScale, 0.0);
                            float vExKBi = 0.0;
                            if (b >= 1)
                            {
                                float poolRefEK = (k == 0) ? poolRefE.x : ((k == 1) ? poolRefE.y : poolRefE.z);
                                float poolRefEP = (partner == 0) ? poolRefE.x : ((partner == 1) ? poolRefE.y : poolRefE.z);
                                vec2 mvKBi = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(k), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / vec2(max(1.0, float(TD_CSUB_X)), max(1.0, float(TD_CSUB_Y)));
                                vec2 mvPBi = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(partner), 0, 2) * TD_CW + cell.x, cell.y), 0).xy / vec2(max(1.0, float(TD_CSUB_X)), max(1.0, float(TD_CSUB_Y)));
                                float bwK = td_band_warp_gain(b, mvKBi);
                                float bwP = td_band_warp_gain(b, mvPBi);
                                float vExK = td_nonsharper_excess_ref_noise(poolCurE, poolRefEK, C[k][k], poolGTermChEb, bwK, nEff, 0.0);
                                float vExP = td_nonsharper_excess_ref_noise(poolCurE, poolRefEP, C[partner][partner], poolGTermChEb, bwP, nEff, 0.0);
                                vExKBi = vExK;
                                float denomA = C[k][k] + C[partner][partner] - 2.0 * C[k][partner];
                                float aStar = (denomA > TD_NUM_FLOOR) ? clamp((C[partner][partner] - C[k][partner]) / denomA, 0.0, 1.0) : 0.5;
                                float exTerm = aStar * aStar * vExK + (1.0 - aStar) * (1.0 - aStar) * vExP;
                                uPerpClean = max(0.0, uPerpClean - exTerm);
                            }
                            float cBiPred = uPerpClean;
                            float cSelfCap = max(0.0, C[k][k]);
                            if (b >= 1)
                            {
                                float curBandEBi = (b == 1) ? chRefEM.w : chRefEH.w;
                                float refBandEBi = (b == 1)
                                    ? ((k == 0) ? chRefEM.x : ((k == 1) ? chRefEM.y : chRefEM.z))
                                    : ((k == 0) ? chRefEH.x : ((k == 1) ? chRefEH.y : chRefEH.z));
                                float ownCkkBi = (b == 1)
                                    ? (hasOwnCMEb ? ownCMEb[k][k] : C[k][k])
                                    : (hasOwnEb ? ((k == 0) ? ownDiagEb.x : ((k == 1) ? ownDiagEb.y : ownDiagEb.z)) : C[k][k]);
                                float cohRefBiCh = td_coherent_ref_band_energy(curBandEBi, refBandEBi, ownCkkBi, gTerm + uPerpClean, gTerm);
                                if (cohRefBiCh >= cleanCurE)
                                {
                                    float deltaE = max(0.0, (cohRefBiCh - cleanCurE) - vExKBi);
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
                                int rs = min(td_ref_role(k), 3);
                                bool betterRs = !(outRecPerRef[rs].w > 0.5);
                                if (!betterRs)
                                {
                                    if (blurrierEb != bestBlurPerRef[rs])
                                        betterRs = !blurrierEb;
                                    else if (abs(vSample - outRecPerRef[rs].z) <= 1e-6 * outRecPerRef[rs].z)
                                        betterRs = (C[k][k] < bestCkkPerRef[rs] * (1.0 - 3.45266983e-4)); // sqrt(FLT_EPSILON): FP32 variance tie floor
                                    else
                                        betterRs = (vSample < outRecPerRef[rs].z);
                                }
                                if (betterRs)
                                {
                                    outRecPerRef[rs] = recK;
                                    bestBlurPerRef[rs] = blurrierEb;
                                    bestCkkPerRef[rs] = C[k][k];
                                }
                            }
                            else
                            {
                                bool better = !(outRec.w > 0.5);
                                if (!better)
                                {
                                    if (blurrierEb != bestBlurrier)
                                        better = !blurrierEb;
                                    else if (abs(vSample - outRec.z) <= 1e-6 * outRec.z)
                                        better = (C[k][k] < bestCkk * (1.0 - 3.45266983e-4)); // sqrt(FLT_EPSILON): FP32 variance tie floor
                                    else
                                        better = (vSample < outRec.z);
                                }
                                if (better)
                                {
                                    outRec = recK;
                                    bestBlurrier = blurrierEb;
                                    bestCkk = C[k][k];
                                }
                            }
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
            imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, (3 * 2 + chIdx) * TD_CH + cell.y), outRecPerRef[3]);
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
			static const std::string cached =
				std::string(kPassChromaEbPriorPrepPart1) + kPassChromaEbPriorPrepPart1b + kPassChromaEbPriorPrepPart2 + kPassChromaEbPriorPrepPart2b;
			return cached;
		}

		std::string BuildPassChromaEbPriorPrepBody()
		{
			return CachedPassChromaEbPriorPrepBody();
		}

	} // namespace ChromaShaders
} // namespace Gpu
} // namespace TdV2
