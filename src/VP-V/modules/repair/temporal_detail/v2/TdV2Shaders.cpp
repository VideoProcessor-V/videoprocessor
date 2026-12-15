// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Out-of-line GLSL compute shader sources and tap/basis header builders for TdV2Shaders.h.
//
// TABLE OF CONTENTS (see temporal_detail/v2/README.md for full pipeline & RTX 3050 Ti timings):
//   - kCoreHelpers & tap/basis header caches (CachedFineTapHeader, CachedBandTapsHeader, CachedHalfBandTapsHeader)
//   - PASS 0     : Zero-copy seed copy & cell-target zero
//   - PASS 1A    : Camera-relative motion gate + silhouette dilation
//   - PASS 1B    : Tight-LDS active-rect bicubic/bilinear warp + packed 3-ref flags (R16/R32F)
//   - PASS 1C    : Reference separable H+V / RealTime compact cur_fine_down + half_2d / kBandMemo reuse
//   - PASS 2A    : 16x4 LDS Chan-Pebay cell stats + focus guard
//   - PASS 2-EB  : EB prior prep, Torben median reduce, history update
//   - PASS 2B    : Chan-Pebay merge + A1/A2/A3 + active-set solve + td.maps
//   - PASS 3A/3B : Spatial/edge-aware weight blend + per-corner Huber + Parseval bound + 8x8 DCT POCS
//   - PASS 4/4B  : Algebraic 2-blur/1-blur fused recompose + Layer-4 TdGuardPort + smooth guard + LM-only
//   - PASS 5     : Counter summary, DPB Kalman bank update, BandRing warp shaders
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Shaders.h>

namespace TdV2
{
namespace Gpu
{
namespace Shaders
{
	// Shared GLSL helpers: IEEE-754 finite check, cubic Hermite ramp, Catmull-Rom weights (matching VpComposed::CubicWeights),
	// and exact 9-bit (3 refs x 3 bits) flag pack/unpack over 16-bit UNORM (65535.0 exact integer round-trip).
	extern const char* const kCoreHelpers = R"GLSL(
#ifndef TD_RING_SLOT_MAX
#define TD_RING_SLOT_MAX 5
#endif
bool td_is_bad(float v)
{
    // Exact IEEE-754 FP32 exponent check (exponent == 0xFF <=> NaN or +/-Inf), immune to D3D11 FXC fast-math isnan folding.
    uint bits = floatBitsToUint(v);
    return (bits & 0x7F800000u) == 0x7F800000u;
}

float td_hermite_ramp(float e0, float e1, float x)
{
    float d = e1 - e0;
    float t = (d > 1e-12) ? clamp((x - e0) / d, 0.0, 1.0) : (x >= e1 ? 1.0 : 0.0);
    return t * t * (3.0 - 2.0 * t);
}

// Stage A4-1: Canonical C^1 cubic Hermite smoothstep supporting both ascending and descending edges (1:1 CPU SmoothstepC1).
float td_smoothstep_c1(float e0, float e1, float x)
{
    if (td_is_bad(e0) || td_is_bad(e1) || td_is_bad(x))
        return 0.0;
    float d = e1 - e0;
    if (!(abs(d) > 1e-12))
        return (x >= e1) ? 1.0 : 0.0;
    float t = clamp((x - e0) / d, 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}

vec4 td_cubic_weights(float t)
{
    float t2 = t * t;
    float t3 = t2 * t;
    return vec4(
        -0.5 * t3 + t2 - 0.5 * t,
         1.5 * t3 - 2.5 * t2 + 1.0,
        -1.5 * t3 + 2.0 * t2 + 0.5 * t,
         0.5 * t3 - 0.5 * t2);
}

uint td_pack_ref_flags(uint prevPacked, int refIdx, int flags3)
{
    uint sh = uint(3 * refIdx);
    uint cleared = prevPacked & (~(7u << sh));
    return cleared | ((uint(flags3) & 7u) << sh);
}

int td_unpack_ref_flags(uint packed, int refIdx)
{
    return int((packed >> uint(3 * refIdx)) & 7u);
}

// Pass 3A (SC-06) + H4: 16-bit normalized integer (RG16 UNORM) BTB/WTW-safe band pack/unpack for Preset::RealTime & sourceBits <= 12.
// - L / gFine maps [-0.25*peak, +1.25*peak] with exact integer zero-point 10923/65535 so 0.0 round-trips bit-exact!
// - Signed H / D3 maps [-0.75*peak, +0.75*peak] with exact integer zero-point 32767/65535 so 0.0 round-trips bit-exact!
// - When TD_BAND_NORM16 == 0 (default / Reference / >12-bit), all helpers compile to pure FP32 identity.
#if defined(TD_BAND_NORM16) && TD_BAND_NORM16
const float TD_UNORM16_Z_L = 10923.0 / 65535.0;
const float TD_UNORM16_Z_S = 32767.0 / 65535.0;
float td_pack_band_l(float v)
{
    float invSpan = 1.0 / (1.5 * TD_NORM16_PEAK);
    return clamp(v * invSpan + TD_UNORM16_Z_L, 0.0, 1.0);
}
float td_unpack_band_l(float u)
{
    // Stage-2 Amendment V-10: bit-exact +0.0f at u == TD_UNORM16_Z_L (2 FP32 ops, zero naive-FMA drift).
    return (u - TD_UNORM16_Z_L) * (1.5 * TD_NORM16_PEAK);
}
float td_pack_band_s(float v)
{
    float invHalf = (32767.0 / 65535.0) / (0.75 * TD_NORM16_PEAK);
    return clamp(v * invHalf + TD_UNORM16_Z_S, 0.0, 1.0);
}
float td_unpack_band_s(float u)
{
    // Stage-2 Amendment V-10: bit-exact +0.0f at u == TD_UNORM16_Z_S (2 FP32 ops, zero naive-FMA drift).
    return (u - TD_UNORM16_Z_S) * (0.75 * TD_NORM16_PEAK * (65535.0 / 32767.0));
}
vec2 td_pack_band_mh(vec2 mh) { return vec2(td_pack_band_l(mh.x), td_pack_band_s(mh.y)); }
vec2 td_unpack_band_mh(vec2 u) { return vec2(td_unpack_band_l(u.x), td_unpack_band_s(u.y)); }
vec2 td_pack_band_ld3(vec2 ld3) { return vec2(td_pack_band_l(ld3.x), td_pack_band_s(ld3.y)); }
vec2 td_unpack_band_ld3(vec2 u) { return vec2(td_unpack_band_l(u.x), td_unpack_band_s(u.y)); }
#else
float td_pack_band_l(float v) { return v; }
float td_unpack_band_l(float u) { return u; }
float td_pack_band_s(float v) { return v; }
float td_unpack_band_s(float u) { return u; }
vec2 td_pack_band_mh(vec2 mh) { return mh; }
vec2 td_unpack_band_mh(vec2 u) { return u; }
vec2 td_pack_band_ld3(vec2 ld3) { return ld3; }
vec2 td_unpack_band_ld3(vec2 u) { return u; }
#endif

// Phase 2A (Stage-2 V-10): FTZ-safe R32F 2-LSB flag packing for deltaScratch (!runDctPocs):
// Uses normalized IEEE-754 sentinel (exp==1: 0x00800000u | fl, ~1.175e-38) whenever |x| < 2^-120 && fl != 0,
// so D3D11 subnormal flush-to-zero NEVER drops flags when outX == 0.0f && flags != 0; pre-rounds +2u for exp >= 12.
// Works natively with libplacebo-388 PL_DESC_STORAGE_IMG (image2D r32f) and lives directly inside ScratchArena!
float td_pack_delta_r32f(float x, uint flags)
{
    uint fl = flags & 3u;
    if (td_is_bad(x))
        return (fl != 0u) ? uintBitsToFloat(0x00800000u | fl) : 0.0;
    uint bits = floatBitsToUint(x);
    uint expField = (bits >> 23u) & 0xFFu;
    if (expField < 7u)
        return (fl != 0u) ? uintBitsToFloat(0x00800000u | fl) : 0.0;
    if (expField >= 12u && expField < 254u)
        bits = (bits + 2u) & 0xFFFFFFFCu;
    else
        bits = bits & 0xFFFFFFFCu;
    return uintBitsToFloat(bits | fl);
}
vec2 td_unpack_delta_r32f(float raw)
{
    uint packed = floatBitsToUint(raw);
    uint fl = packed & 3u;
    uint valBits = packed & 0xFFFFFFFCu;
    uint expField = (valBits >> 23u) & 0xFFu;
    float val = (expField <= 1u) ? 0.0 : uintBitsToFloat(valBits);
    return vec2(td_is_bad(val) ? 0.0 : val, float(fl));
}

#if defined(TD_DELTA_PACKED_R32F) && TD_DELTA_PACKED_R32F
#define TD_FETCH_DELTA(tex, coord) td_unpack_delta_r32f(texelFetch(tex, coord, 0).x)
#else
#define TD_FETCH_DELTA(tex, coord) texelFetch(tex, coord, 0).xy
#endif

// Phase 2A (F2 / PROD-03): Optional integer-exact native R16/RG16 Stage-4 bridge unpack.
//   - Affine clean/ref bridge (default when TD_IN_CODE_SCALE == 1): (v - TD_NATIVE16_ZERO_NORM) * scale
//   - Pure multiplicative bridge (TD_IN_CODE_NO_ZERO == 1, or td_rec_code when TD_REC_CODE_SCALE == 1): v * scale
const float TD_NATIVE16_ZERO_NORM = 11520.0 / 65535.0;
float td_unpack_bridge_code(float v, float scale) {
#if defined(TD_IN_CODE_NO_ZERO) && TD_IN_CODE_NO_ZERO
    return v * scale;
#else
    return (abs(scale - 1.0) > 1e-5) ? ((v - TD_NATIVE16_ZERO_NORM) * scale) : v;
#endif
}
vec2 td_unpack_bridge_code(vec2 v, float scale) {
#if defined(TD_IN_CODE_NO_ZERO) && TD_IN_CODE_NO_ZERO
    return v * scale;
#else
    return (abs(scale - 1.0) > 1e-5) ? ((v - vec2(TD_NATIVE16_ZERO_NORM)) * scale) : v;
#endif
}
#if defined(TD_IN_CODE_SCALE) && TD_IN_CODE_SCALE
float td_in_code(float v) { return td_is_bad(v) ? v : td_unpack_bridge_code(v, u_in_code_scale); }
vec2 td_in_code2(vec2 v) { return vec2(td_in_code(v.x), td_in_code(v.y)); }
#else
float td_in_code(float v) { return v; }
vec2 td_in_code2(vec2 v) { return v; }
#endif
#if defined(TD_REC_CODE_SCALE) && TD_REC_CODE_SCALE
float td_rec_code(float v) { return td_is_bad(v) ? v : (v * u_rec_code_scale); }
vec2 td_rec_code2(vec2 v) { return vec2(td_rec_code(v.x), td_rec_code(v.y)); }
#else
float td_rec_code(float v) { return td_in_code(v); }
vec2 td_rec_code2(vec2 v) { return td_in_code2(v); }
#endif
#if defined(TD_OUT_CODE_SCALE) && TD_OUT_CODE_SCALE
float td_out_code(float v) { return td_is_bad(v) ? v : (v * u_out_code_scale); }
#else
float td_out_code(float v) { return v; }
#endif

vec2 td_cam_subblock_res(vec2 mvPx, int cx, int cy, float h0, float h1, float h2, float h3, float h4, float h5, float h6, float h7, float h8)
{
#if defined(TD_BIMODAL_WARP_SEL) && TD_BIMODAL_WARP_SEL
    if (!td_is_bad(mvPx.x) && !td_is_bad(mvPx.y))
    {
        float ccx = float(cx * TD_CELL_PX) + 0.5 * float(TD_CELL_PX) - 0.5;
        float ccy = float(cy * TD_CELL_PX) + 0.5 * float(TD_CELL_PX) - 0.5;
        float chw = h6 * ccx + h7 * ccy + h8;
        if (abs(chw) > TD_HOMOGRAPHY_W_FLOOR)
        {
            vec2 vCam = vec2((h0 * ccx + h1 * ccy + h2) / chw - ccx,
                             (h3 * ccx + h4 * ccy + h5) / chw - ccy);
            vec2 dv = mvPx - vCam;
            if (!td_is_bad(dv.x) && !td_is_bad(dv.y) && dot(dv, dv) <= 0.09375)
                return dv;
        }
    }
#endif
    return vec2(0.0);
}
)GLSL";

	// P-TD C6 (spec C6 / API CONTRACT 2): add-back fraction in quadrature, FP32 twin of AddBackLaw::EvaluateQuadrature.
	// A(f) = (1-f)^2 vo + f^2 vi + 2 f (1-f) c, the energy of (1-f)*out + f*in; the larger root of A(f) = R is used,
	// in the cancellation-free form (identical algebra to (-b + sqrt(b^2 - 4 a cc)) / (2 a)). Grain domain (veff < vo, t <= vi):
	// f = min(fE, fg) with the own-grain amplitude law fg; R > vi always sets `unreachable` (fg or 1). Derivation and
	// continuity: TdGuardPort::EvaluateQuadrature (TdV2StandIns.h), the CPU twin this must match.
	extern const char* const kGuardAddBackLawGlsl = R"GLSL(
float td_guard_addback_quadrature(float vi, float vo, float c, float t, float veff, out bool unreachable)
{
    unreachable = false;
    if (!(t > TD_NUM_FLOOR))
        return 0.0;
    if (!(veff < TD_MIN_VAR_RETENTION * t))
        return 0.0;
    float req = vo + (TD_MIN_VAR_RETENTION * t - veff);
    bool hasGrainDomain = (veff < vo && t <= vi);
    float fg = 1.0;
    if (hasGrainDomain)
    {
        float tgtStd = sqrt(TD_MIN_VAR_RETENTION * t);
        float curStd = sqrt(max(0.0, veff));
        float denom = sqrt(t) - curStd;
        fg = clamp((denom > TD_NUM_FLOOR) ? ((tgtStd - curStd) / denom) : 1.0, 0.0, 1.0);
    }
    if (req > vi)
    {
        unreachable = true;
        return hasGrainDomain ? fg : 1.0;
    }
    float qa = vo + vi - 2.0 * c;
    float qb = 2.0 * (c - vo);
    float qc = vo - req;
    float disc = sqrt(max(0.0, qb * qb - 4.0 * qa * qc));
    float f = 1.0;
    if (qa > TD_NUM_FLOOR)
        f = (qb >= 0.0) ? (-2.0 * qc / (qb + disc)) : ((disc - qb) / (2.0 * qa));
    else if (abs(qb) > TD_NUM_FLOOR)
        f = -qc / qb;
    if (hasGrainDomain && fg < f)
        f = fg;
    return clamp(f, 0.0, 1.0);
}
)GLSL";

	// Shared half-res (L, D3) bilinear sampler clamped strictly inside halfActive (zero bar bleed, no PL_FMT_CAP_LINEAR needed).
	extern const char* const kHalfBandSamplerHelper = R"GLSL(
vec2 td_sample_half_ld3_raw(sampler2D halfTex, ivec2 p, ivec4 halfActive)
{
    vec2 hc = (vec2(p) - vec2(0.5)) / 2.0;
    vec2 lo = vec2(halfActive.xy);
    vec2 hi = vec2(max(halfActive.xy, halfActive.zw - ivec2(1)));
    vec2 cl = clamp(hc, lo, hi);
    ivec2 i0 = ivec2(floor(cl));
    ivec2 i1 = min(ivec2(hi), i0 + ivec2(1));
    vec2 f = cl - vec2(i0);
    vec2 v00 = texelFetch(halfTex, ivec2(i0.x, i0.y), 0).xy;
    vec2 v10 = texelFetch(halfTex, ivec2(i1.x, i0.y), 0).xy;
    vec2 v01 = texelFetch(halfTex, ivec2(i0.x, i1.y), 0).xy;
    vec2 v11 = texelFetch(halfTex, ivec2(i1.x, i1.y), 0).xy;
    vec2 top = v00 + (v10 - v00) * f.x;
    vec2 bot = v01 + (v11 - v01) * f.x;
    return top * (1.0 - f.y) + bot * f.y;
}

vec2 td_sample_half_ld3(sampler2D halfTex, ivec2 p, ivec4 halfActive)
{
    vec2 hc = (vec2(p) - vec2(0.5)) / 2.0;
    vec2 lo = vec2(halfActive.xy);
    vec2 hi = vec2(max(halfActive.xy, halfActive.zw - ivec2(1)));
    vec2 cl = clamp(hc, lo, hi);
    ivec2 i0 = ivec2(floor(cl));
    ivec2 i1 = min(ivec2(hi), i0 + ivec2(1));
    vec2 f = cl - vec2(i0);
    vec2 v00 = td_unpack_band_ld3(texelFetch(halfTex, ivec2(i0.x, i0.y), 0).xy);
    vec2 v10 = td_unpack_band_ld3(texelFetch(halfTex, ivec2(i1.x, i0.y), 0).xy);
    vec2 v01 = td_unpack_band_ld3(texelFetch(halfTex, ivec2(i0.x, i1.y), 0).xy);
    vec2 v11 = td_unpack_band_ld3(texelFetch(halfTex, ivec2(i1.x, i1.y), 0).xy);
    vec2 top = v00 + (v10 - v00) * f.x;
    vec2 bot = v01 + (v11 - v01) * f.x;
    return top * (1.0 - f.y) + bot * f.y;
}
)GLSL";

	// Build exact CPU-supplied U2 VpUnit::BandFromBase tap arrays for full-res Reference L/M/H/D3 decomposition.
	const std::string& CachedBandTapsHeader()
	{
		static const std::string cached = []() -> std::string {
			const auto tFine = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaFine, 3.0, true, 0.0);
			const auto tBase = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaBase, 3.0, true, 0.0);
			const auto tLow  = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaLow,  3.0, true, 0.0);
			const int rFine = static_cast<int>(tFine.size() / 2);
			const int rBase = static_cast<int>(tBase.size() / 2);
			const int rLow  = static_cast<int>(tLow.size() / 2);

			auto symCorr = [](const std::vector<double>& a, int ra, const std::vector<double>& b, int rb, int d) -> double {
				double acc = 0.0;
				for (int k = -ra; k <= ra; ++k)
				{
					const int kb = k + d;
					if (kb >= -rb && kb <= rb)
						acc += a[static_cast<size_t>(k + ra)] * b[static_cast<size_t>(kb + rb)];
				}
				return acc;
			};
			const double ff0 = symCorr(tFine, rFine, tFine, rFine, 0);
			const double bb0 = symCorr(tBase, rBase, tBase, rBase, 0);
			const double fb0 = symCorr(tFine, rFine, tBase, rBase, 0);

			std::string s;
			s += VpvGpu::DefineInt("TD_HAS_TOP_SIGMA", 0);
			s += VpvGpu::Define("TD_SIGMA_H", 0.5);
			s += VpvGpu::DefineInt("TD_RAD_FINE", rFine);
			s += VpvGpu::DefineInt("TD_RAD_BASE", rBase);
			s += VpvGpu::DefineInt("TD_RAD_LOW",  rLow);
			s += VpvGpu::ConstArray("TD_TAP_FINE", static_cast<int>(tFine.size()),
				[&](int i) { return tFine[static_cast<size_t>(i)]; });
			s += VpvGpu::ConstArray("TD_TAP_BASE", static_cast<int>(tBase.size()),
				[&](int i) { return tBase[static_cast<size_t>(i)]; });
			s += VpvGpu::ConstArray("TD_TAP_LOW", static_cast<int>(tLow.size()),
				[&](int i) { return tLow[static_cast<size_t>(i)]; });
			for (int d = 0; d < 4; ++d)
			{
				const std::string kFF = "TD_AC_FF" + std::to_string(d);
				const std::string kBB = "TD_AC_BB" + std::to_string(d);
				const std::string kFB = "TD_AC_FB" + std::to_string(d);
				const std::string kF  = "TD_TAP_F" + std::to_string(d);
				s += VpvGpu::Define(kFF.c_str(), symCorr(tFine, rFine, tFine, rFine, d));
				s += VpvGpu::Define(kBB.c_str(), symCorr(tBase, rBase, tBase, rBase, d));
				s += VpvGpu::Define(kFB.c_str(), symCorr(tFine, rFine, tBase, rBase, d));
				s += VpvGpu::Define(kF.c_str(), (d <= rFine) ? tFine[static_cast<size_t>(rFine + d)] : 0.0);
			}
			s += VpvGpu::Define("TD_DEN_M", ff0 * ff0 - 2.0 * fb0 * fb0 + bb0 * bb0);
			return s;
		}();
		return cached;
	}

	std::string BuildBandTapsHeader()
	{
		return CachedBandTapsHeader();
	}

	std::string BuildBandTapsHeader(double hBandTopSigma)
	{
		const double effTop = ClampHBandTopSigma(hBandTopSigma);
		if (!(effTop > 0.0))
			return CachedBandTapsHeader();

		const auto tTop  = VpUnit::BandFromBase::Taps<double>(effTop, 3.0, true, 0.0);
		const auto tFine = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaFine, 3.0, true, 0.0);
		const auto tBase = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaBase, 3.0, true, 0.0);
		const auto tLow  = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaLow,  3.0, true, 0.0);
		const int rTop  = static_cast<int>(tTop.size() / 2);
		const int rFine = static_cast<int>(tFine.size() / 2);
		const int rBase = static_cast<int>(tBase.size() / 2);
		const int rLow  = static_cast<int>(tLow.size() / 2);

		auto symCorr = [](const std::vector<double>& a, int ra, const std::vector<double>& b, int rb, int d) -> double {
			double acc = 0.0;
			for (int k = -ra; k <= ra; ++k)
			{
				const int kb = k + d;
				if (kb >= -rb && kb <= rb)
					acc += a[static_cast<size_t>(k + ra)] * b[static_cast<size_t>(kb + rb)];
			}
			return acc;
		};
		const double ff0 = symCorr(tFine, rFine, tFine, rFine, 0);
		const double bb0 = symCorr(tBase, rBase, tBase, rBase, 0);
		const double fb0 = symCorr(tFine, rFine, tBase, rBase, 0);

		std::string s;
		s += VpvGpu::DefineInt("TD_HAS_TOP_SIGMA", 1);
		s += VpvGpu::DefineInt("TD_RAD_TOP", rTop);
		s += VpvGpu::Define("TD_SIGMA_H", effTop > 0.5 ? effTop : 0.5);
		s += VpvGpu::DefineInt("TD_RAD_FINE", rFine);
		s += VpvGpu::DefineInt("TD_RAD_BASE", rBase);
		s += VpvGpu::DefineInt("TD_RAD_LOW",  rLow);
		s += VpvGpu::ConstArray("TD_TAP_TOP", static_cast<int>(tTop.size()),
			[&](int i) { return tTop[static_cast<size_t>(i)]; });
		s += VpvGpu::ConstArray("TD_TAP_FINE", static_cast<int>(tFine.size()),
			[&](int i) { return tFine[static_cast<size_t>(i)]; });
		s += VpvGpu::ConstArray("TD_TAP_BASE", static_cast<int>(tBase.size()),
			[&](int i) { return tBase[static_cast<size_t>(i)]; });
		s += VpvGpu::ConstArray("TD_TAP_LOW", static_cast<int>(tLow.size()),
			[&](int i) { return tLow[static_cast<size_t>(i)]; });
		for (int d = 0; d < 4; ++d)
		{
			const std::string kFF = "TD_AC_FF" + std::to_string(d);
			const std::string kBB = "TD_AC_BB" + std::to_string(d);
			const std::string kFB = "TD_AC_FB" + std::to_string(d);
			const std::string kF  = "TD_TAP_F" + std::to_string(d);
			s += VpvGpu::Define(kFF.c_str(), symCorr(tFine, rFine, tFine, rFine, d));
			s += VpvGpu::Define(kBB.c_str(), symCorr(tBase, rBase, tBase, rBase, d));
			s += VpvGpu::Define(kFB.c_str(), symCorr(tFine, rFine, tBase, rBase, d));
			s += VpvGpu::Define(kF.c_str(), (d <= rFine) ? tFine[static_cast<size_t>(rFine + d)] : 0.0);
		}
		s += VpvGpu::Define("TD_DEN_M", ff0 * ff0 - 2.0 * fb0 * fb0 + bb0 * bb0);
		return s;
	}

	// Build exact CPU-supplied U2 VpUnit::BandFromBase half-resolution tap arrays for compact RealTime (L, D3).
	const std::string& CachedHalfBandTapsHeader()
	{
		static const std::string cached = []() -> std::string {
			const double hsBase = VpUnit::BandFromBase::HalfSigma(VpUnit::BandFromBase::kSigmaBase);
			const double hsLow  = VpUnit::BandFromBase::HalfSigma(VpUnit::BandFromBase::kSigmaLow);
			const auto tHBase = VpUnit::BandFromBase::Taps<double>(hsBase, 3.0, true, 0.0);
			const auto tHLow  = VpUnit::BandFromBase::Taps<double>(hsLow,  3.0, true, 0.0);
			const int rHBase = static_cast<int>(tHBase.size() / 2);
			const int rHLow  = static_cast<int>(tHLow.size() / 2);

			std::string s;
			s += VpvGpu::DefineInt("TD_RAD_HBASE", rHBase);
			s += VpvGpu::DefineInt("TD_RAD_HLOW",  rHLow);
			s += VpvGpu::ConstArray("TD_TAP_HBASE", static_cast<int>(tHBase.size()),
				[&](int i) { return tHBase[static_cast<size_t>(i)]; });
			s += VpvGpu::ConstArray("TD_TAP_HLOW", static_cast<int>(tHLow.size()),
				[&](int i) { return tHLow[static_cast<size_t>(i)]; });
			return s;
		}();
		return cached;
	}

	std::string BuildHalfBandTapsHeader()
	{
		return CachedHalfBandTapsHeader();
	}

	// Build exact fine-band tap array only (for compact RealTime full-res (M, H) and Layer-4 TdGuardPort).
	// CachedFineTapHeader() keeps TD_HAS_TOP_SIGMA=0 (leaving 4:2:0 TdV2ChromaGpu untouched).
	const std::string& CachedFineTapHeader()
	{
		static const std::string cached = []() -> std::string {
			const auto tFine = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaFine, 3.0, true, 0.0);
			const int rFine = static_cast<int>(tFine.size() / 2);
			auto symCorr = [](const std::vector<double>& a, int ra, int d) -> double {
				double acc = 0.0;
				for (int k = -ra; k <= ra; ++k)
				{
					const int kb = k + d;
					if (kb >= -ra && kb <= ra)
						acc += a[static_cast<size_t>(k + ra)] * a[static_cast<size_t>(kb + ra)];
				}
				return acc;
			};
			std::string s;
			s += VpvGpu::DefineInt("TD_HAS_TOP_SIGMA", 0);
			s += VpvGpu::Define("TD_SIGMA_H", 0.5);
			s += VpvGpu::DefineInt("TD_RAD_FINE", rFine);
			s += VpvGpu::ConstArray("TD_TAP_FINE", static_cast<int>(tFine.size()),
				[&](int i) { return tFine[static_cast<size_t>(i)]; });
			for (int d = 0; d < 4; ++d)
			{
				const std::string kFF = "TD_AC_FF" + std::to_string(d);
				const std::string kF  = "TD_TAP_F" + std::to_string(d);
				s += VpvGpu::Define(kFF.c_str(), symCorr(tFine, rFine, d));
				s += VpvGpu::Define(kF.c_str(), (d <= rFine) ? tFine[static_cast<size_t>(rFine + d)] : 0.0);
			}
			return s;
		}();
		return cached;
	}

	std::string BuildFineTapHeader()
	{
		return CachedFineTapHeader();
	}

	std::string BuildFineTapHeader(double hBandTopSigma)
	{
		const double effTop = ClampHBandTopSigma(hBandTopSigma);
		if (!(effTop > 0.0))
			return CachedFineTapHeader();

		const auto tTop  = VpUnit::BandFromBase::Taps<double>(effTop, 3.0, true, 0.0);
		const auto tFine = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaFine, 3.0, true, 0.0);
		const int rTop  = static_cast<int>(tTop.size() / 2);
		const int rFine = static_cast<int>(tFine.size() / 2);
		auto symCorr = [](const std::vector<double>& a, int ra, int d) -> double {
			double acc = 0.0;
			for (int k = -ra; k <= ra; ++k)
			{
				const int kb = k + d;
				if (kb >= -ra && kb <= ra)
					acc += a[static_cast<size_t>(k + ra)] * a[static_cast<size_t>(kb + ra)];
			}
			return acc;
		};
		std::string s;
		s += VpvGpu::DefineInt("TD_HAS_TOP_SIGMA", 1);
		s += VpvGpu::DefineInt("TD_RAD_TOP", rTop);
		s += VpvGpu::Define("TD_SIGMA_H", effTop > 0.5 ? effTop : 0.5);
		s += VpvGpu::DefineInt("TD_RAD_FINE", rFine);
		s += VpvGpu::ConstArray("TD_TAP_TOP", static_cast<int>(tTop.size()),
			[&](int i) { return tTop[static_cast<size_t>(i)]; });
		s += VpvGpu::ConstArray("TD_TAP_FINE", static_cast<int>(tFine.size()),
			[&](int i) { return tFine[static_cast<size_t>(i)]; });
		for (int d = 0; d < 4; ++d)
		{
			const std::string kFF = "TD_AC_FF" + std::to_string(d);
			const std::string kF  = "TD_TAP_F" + std::to_string(d);
			s += VpvGpu::Define(kFF.c_str(), symCorr(tFine, rFine, d));
			s += VpvGpu::Define(kF.c_str(), (d <= rFine) ? tFine[static_cast<size_t>(rFine + d)] : 0.0);
		}
		return s;
	}

	// Build exact half-res Gaussian semigroup complement taps for kBandMemo D3 = L - G(kSigmaLow):
	//   G(kSigmaLow) = G(kSigmaBase) * G(sigmaDiff), sigmaDiff = sqrt(kSigmaLow^2 - kSigmaBase^2).
	// Evaluated at half resolution on the already-bandlimited L = G(kSigmaBase) (aliasing < -60 dB).
	const std::string& CachedHalfDiffTapHeader()
	{
		static const std::string cached = []() -> std::string {
			const double sigmaDiff = std::sqrt(
				VpUnit::BandFromBase::kSigmaLow * VpUnit::BandFromBase::kSigmaLow -
				VpUnit::BandFromBase::kSigmaBase * VpUnit::BandFromBase::kSigmaBase);
			const double sigmaHalfDiff = 0.5 * sigmaDiff;
			const auto tHDiff = VpUnit::BandFromBase::Taps<double>(sigmaHalfDiff, 3.0, true, 0.0);
			const int rHDiff = static_cast<int>(tHDiff.size() / 2);
			std::string s;
			s += VpvGpu::DefineInt("TD_RAD_HDIFF", rHDiff);
			s += VpvGpu::ConstArray("TD_TAP_HDIFF", static_cast<int>(tHDiff.size()),
				[&](int i) { return tHDiff[static_cast<size_t>(i)]; });
			return s;
		}();
		return cached;
	}

	std::string BuildHalfDiffTapHeader()
	{
		return CachedHalfDiffTapHeader();
	}

	// Build exact full-res Gaussian semigroup complement taps for Reference kBandMemo D3 = L - G(kSigmaLow):
	//   G(kSigmaLow) = G(kSigmaBase) * G(sigmaDiff), sigmaDiff = sqrt(kSigmaLow^2 - kSigmaBase^2) (OPUS-L1).
	const std::string& CachedFullDiffTapHeader()
	{
		static const std::string cached = []() -> std::string {
			const double sigmaDiff = std::sqrt(
				VpUnit::BandFromBase::kSigmaLow * VpUnit::BandFromBase::kSigmaLow -
				VpUnit::BandFromBase::kSigmaBase * VpUnit::BandFromBase::kSigmaBase);
			const auto tFDiff = VpUnit::BandFromBase::Taps<double>(sigmaDiff, 3.0, true, 0.0);
			const int rFDiff = static_cast<int>(tFDiff.size() / 2);
			std::string s;
			s += VpvGpu::DefineInt("TD_RAD_FDIFF", rFDiff);
			s += VpvGpu::ConstArray("TD_TAP_FDIFF", static_cast<int>(tFDiff.size()),
				[&](int i) { return tFDiff[static_cast<size_t>(i)]; });
			return s;
		}();
		return cached;
	}

	std::string BuildFullDiffTapHeader()
	{
		return CachedFullDiffTapHeader();
	}

	// Build orthonormal 8x8 DCT-II basis matrix C[u * 8 + x] = c(u) * cos(pi * (2x + 1) * u / 16).
	const std::string& CachedDctBasisHeader()
	{
		static const std::string cached = []() -> std::string {
			const double invSqrt8 = 1.0 / std::sqrt(8.0);
			const double scaleAc = 0.5;
			return VpvGpu::ConstArray("TD_DCT8_BASIS", 64, [&](int idx) {
				const int u = idx / 8;
				const int x = idx % 8;
				const double cu = (u == 0) ? invSqrt8 : scaleAc;
				return cu * std::cos(kDctPi * (2.0 * static_cast<double>(x) + 1.0) * static_cast<double>(u) / 16.0);
			});
		}();
		return cached;
	}

	std::string BuildDctBasisHeader()
	{
		return CachedDctBasisHeader();
	}

	// ---- PASS 0: Zero-Copy GPU Seed Copy & Cell-Target Zero (for ProcessFrameGpu on cut / first frame with no refs) ----
	// Dispatch: ceil(TD_W / 16) x ceil(TD_H / 16), group 16x16.
	// Compile-time target guards (TD_SEED_HAS_CLEAN / TD_SEED_HAS_OUT_Y / TD_SEED_HAS_DELTA / TD_SEED_DISTINCT_REC)
	// declare ONLY active descriptors so Mode::Shadow / partial-output RealTime callers NEVER allocate unused full-res
	// dummy storage targets (LOW-1).
	extern const char* const kPassSeedCopy = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_W || p.y >= TD_H)
    return;

float rawClean = td_in_code(texelFetch(src_clean, p, 0).x);
float cVal = td_is_bad(rawClean) ? 0.0 : rawClean;
#if !defined(TD_SEED_HAS_CARRY) || TD_SEED_HAS_CARRY
imageStore(dst_carry, p, vec4(cVal, 0.0, 0.0, 0.0));
#endif
#if TD_SEED_HAS_CLEAN
imageStore(dst_clean, p, vec4(cVal, 0.0, 0.0, 0.0));
#endif
#if TD_SEED_HAS_OUT_Y
#if TD_SEED_DISTINCT_REC
float rawRec = td_rec_code(texelFetch(src_rec, p, 0).x);
#else
float rawRec = rawClean;
#endif
float rVal = td_is_bad(rawRec) ? 0.0 : rawRec;
imageStore(dst_out_y, p, vec4(td_out_code(rVal), 0.0, 0.0, 0.0));
#endif
#if TD_SEED_HAS_DELTA
imageStore(dst_delta, p, vec4(0.0));
#endif
)GLSL";

	// Zero caller-supplied cell-grid output targets on seed/cut frames so stale GPU memory is never left behind.
	// Dispatch: ceil(TD_CW / 8) x ceil(TD_CH / 8), group 8x8.
	extern const char* const kPassSeedZeroCells = R"GLSL(
ivec2 cell = ivec2(gl_GlobalInvocationID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;

if (u_zero_maps > 0.5)
{
    imageStore(dst_td_maps, ivec2(cell.x, cell.y), vec4(0.0));
    imageStore(dst_td_maps, ivec2(cell.x, TD_CH + cell.y), vec4(0.0));
    imageStore(dst_td_maps, ivec2(cell.x, 2 * TD_CH + cell.y), vec4(u_maps_light_gain, 0.0, 0.0, 0.0));
}
if (u_zero_diag > 0.5)
    imageStore(dst_diag, cell, vec4(0.0));
if (u_zero_guard > 0.5)
    imageStore(dst_guard, cell, vec4(0.0));
if (u_zero_warp_diag > 0.5)
    imageStore(dst_warp_diag, cell, vec4(0.0));
)GLSL";

} // namespace Shaders
} // namespace Gpu
} // namespace TdV2
