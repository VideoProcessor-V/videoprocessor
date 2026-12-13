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
float td_pack_band_l(float v)
{
    float span = 1.5 * TD_NORM16_PEAK;
    return clamp(v / span + (10923.0 / 65535.0), 0.0, 1.0);
}
float td_unpack_band_l(float u)
{
    float span = 1.5 * TD_NORM16_PEAK;
    return (u * 65535.0 - 10923.0) * (span / 65535.0);
}
float td_pack_band_s(float v)
{
    float halfSpan = 0.75 * TD_NORM16_PEAK;
    return clamp((v / halfSpan) * (32767.0 / 65535.0) + (32767.0 / 65535.0), 0.0, 1.0);
}
float td_unpack_band_s(float u)
{
    float halfSpan = 0.75 * TD_NORM16_PEAK;
    return (u * 65535.0 - 32767.0) * (halfSpan / 32767.0);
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

float rawClean = texelFetch(src_clean, p, 0).x;
float cVal = td_is_bad(rawClean) ? 0.0 : rawClean;
#if !defined(TD_SEED_HAS_CARRY) || TD_SEED_HAS_CARRY
imageStore(dst_carry, p, vec4(cVal, 0.0, 0.0, 0.0));
#endif
#if TD_SEED_HAS_CLEAN
imageStore(dst_clean, p, vec4(cVal, 0.0, 0.0, 0.0));
#endif
#if TD_SEED_HAS_OUT_Y
#if TD_SEED_DISTINCT_REC
float rawRec = texelFetch(src_rec, p, 0).x;
#else
float rawRec = rawClean;
#endif
float rVal = td_is_bad(rawRec) ? 0.0 : rawRec;
imageStore(dst_out_y, p, vec4(rVal, 0.0, 0.0, 0.0));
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

	// ---- PASS 1A: Camera-Relative Motion Gate + Karis 3x3 Silhouette Dilation ----
	// Dispatch: ceil((K * TD_CW) / 16) x ceil(TD_CH / 16), group 16x16.
	// Inputs: motion_vec (3*cw x ch RGBA32F: fixed slots prev=0, next=1, carry=2), motion_meta (3*cw x ch RG32F: cls, valid).
	// Uniforms: u_k, u_ref_motion_slot_0/1/2 mapping compacted ref index rk -> fixed motion slot {0,1,2}.
	// Output: motion_gate (3*cw x ch RGBA32F: compacted rk -> gateL, gateMH, nonFiniteCell, gateH).
	extern const char* const kPass1MotionGateHeader = R"GLSL(
int td_motion_slot(int rk)
{
    if (rk == 0) return int(round(u_ref_motion_slot_0));
    if (rk == 1) return int(round(u_ref_motion_slot_1));
    return int(round(u_ref_motion_slot_2));
}

float td_ref_frame_span(int rk)
{
    if (rk == 0) return max(1.0, u_frame_span_0);
    if (rk == 1) return max(1.0, u_frame_span_1);
    return max(1.0, u_frame_span_2);
}

bool td_cell_rel_motion(
    int rk, int cx, int cy,
    out vec2 relVec, out float spanDist, out float spdPerFrame,
    out int clsOut, out float confOut, out float fbErrOut, out float fbGateOut,
    out bool fastMaskHit, out bool wasNonFinite)
{
    relVec = vec2(0.0);
    spanDist = 0.0;
    spdPerFrame = 0.0;
    confOut = 1.0;
    fbErrOut = 0.0;
    fbGateOut = 1.0;
    fastMaskHit = (u_has_fast_obj_mask > 0.5) && (texelFetch(fast_object_mask, ivec2(cx, cy), 0).x > 0.5);
    wasNonFinite = false;
    int slot = clamp(td_motion_slot(rk), 0, 2);
    vec4 mv = texelFetch(motion_vec, ivec2(slot * TD_CW + cx, cy), 0);
    vec4 mm = texelFetch(motion_meta, ivec2(slot * TD_CW + cx, cy), 0);
    clsOut = int(round(mm.x));
    if (mm.y < 0.5)
    {
        spdPerFrame = TD_FAST_CUTOFF * 2.0;
        confOut = 0.0;
        fbGateOut = 0.0;
        return false;
    }
    if (td_is_bad(mv.x) || td_is_bad(mv.y) || td_is_bad(mv.z) || td_is_bad(mv.w))
    {
        spdPerFrame = TD_FAST_CUTOFF * 2.0;
        confOut = 0.0;
        fbGateOut = 0.0;
        wasNonFinite = true;
        return false;
    }
    if (u_motion_meta_has_conf > 0.5)
    {
        if (td_is_bad(mm.z))
        {
            spdPerFrame = TD_FAST_CUTOFF * 2.0;
            confOut = 0.0;
            fbGateOut = 0.0;
            wasNonFinite = true;
            return false;
        }
        confOut = clamp(mm.z, 0.0, 1.0);
    }
    if ((int(round(u_motion_meta_has_fb)) & (1 << slot)) != 0)
    {
        if (td_is_bad(mm.w) || mm.w < 0.0)
        {
            spdPerFrame = TD_FAST_CUTOFF * 2.0;
            confOut = 0.0;
            fbGateOut = 0.0;
            wasNonFinite = true;
            return false;
        }
        fbErrOut = mm.w;
        if (u_enable_hard_fb_gate > 0.5)
            fbGateOut = 1.0 - td_hermite_ramp(TD_STILL_SPEED, TD_HARD_FB_OCCLUSION_PX, mm.w);
    }
    relVec = mv.xy - mv.zw;
    spanDist = sqrt(dot(relVec, relVec));
    spdPerFrame = spanDist / td_ref_frame_span(rk);
    return true;
}

float td_cell_shear(int rk, int cx, int cy, vec2 selfRelVec)
{
    int slot = clamp(td_motion_slot(rk), 0, 2);
    float invSpan = 1.0 / td_ref_frame_span(rk);
    float maxShear = 0.0;
    for (int k4 = 0; k4 < 4; ++k4)
    {
        int nx = cx + ((k4 == 0) ? -1 : ((k4 == 1) ? 1 : 0));
        int ny = cy + ((k4 == 2) ? -1 : ((k4 == 3) ? 1 : 0));
        if (nx < 0 || nx >= TD_CW || ny < 0 || ny >= TD_CH) continue;
        vec4 nmv = texelFetch(motion_vec, ivec2(slot * TD_CW + nx, ny), 0);
        vec4 nmm = texelFetch(motion_meta, ivec2(slot * TD_CW + nx, ny), 0);
        if (td_is_bad(nmm.x) || td_is_bad(nmm.y)) continue;
        if (u_motion_meta_has_conf > 0.5 && td_is_bad(nmm.z)) continue;
        if (((int(round(u_motion_meta_has_fb)) & (1 << slot)) != 0) && (td_is_bad(nmm.w) || nmm.w < 0.0)) continue;
        int nCls = int(round(nmm.x));
        if (nmm.y < 0.5 || nCls == TD_CLS_OVERLAY) continue;
        if (td_is_bad(nmv.x) || td_is_bad(nmv.y) || td_is_bad(nmv.z) || td_is_bad(nmv.w)) continue;
        vec2 nRel = nmv.xy - nmv.zw;
        float sh = length(nRel - selfRelVec) * invSpan;
        maxShear = max(maxShear, sh);
    }
    return maxShear;
}

float td_ring_raw_shear(int rk, int cx, int cy)
{
    // BandFromBase::kSigmaBase = 2.5 -> exact 17-tap radius ceil(3 * 2.5) = 8 px = cellPx / 2.
    // A cell's quadrant only overlaps its 3 adjacent quadrant neighbors; hard-zero the cell gate only
    // when all 4 quadrants touch a motion jump (sheared quadrants stay masked pixel-exact by pxFl = 0).
    int slot = clamp(td_motion_slot(rk), 0, 2);
    vec2 selfMv = texelFetch(motion_vec, ivec2(slot * TD_CW + cx, cy), 0).xy;
    float minQuadJump = 1e9;
    for (int qy = 0; qy < 2; ++qy)
    {
        int syDir = (qy == 0) ? -1 : 1;
        for (int qx = 0; qx < 2; ++qx)
        {
            int sxDir = (qx == 0) ? -1 : 1;
            float qJump = 0.0;
            for (int nIdx = 0; nIdx < 3; ++nIdx)
            {
                int nx = cx + ((nIdx == 1) ? 0 : sxDir);
                int ny = cy + ((nIdx == 0) ? 0 : syDir);
                if (nx < 0 || nx >= TD_CW || ny < 0 || ny >= TD_CH) continue;
                vec4 nmv = texelFetch(motion_vec, ivec2(slot * TD_CW + nx, ny), 0);
                vec4 nmm = texelFetch(motion_meta, ivec2(slot * TD_CW + nx, ny), 0);
                bool nOk = (nmm.y >= 0.5) && !td_is_bad(nmv.x) && !td_is_bad(nmv.y);
                float jmp = nOk ? length(nmv.xy - selfMv) : length(selfMv);
                qJump = max(qJump, jmp);
            }
            minQuadJump = min(minQuadJump, qJump);
        }
    }
    return minQuadJump;
}

#if defined(TD_HAS_MG_WARP_GAIN) && TD_HAS_MG_WARP_GAIN
void td_mg_band_axis(float v, out float outUf, out float outUb, out float outCfb)
{
    float f = v - floor(v);
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
    vec4 w = vec4(0.0, 1.0 - f, f, 0.0);
#else
    vec4 w = td_cubic_weights(f);
#endif
    float c0 = dot(w, w);
    float c1 = 2.0 * (w.x * w.y + w.y * w.z + w.z * w.w);
    float c2 = 2.0 * (w.x * w.z + w.y * w.w);
    float c3 = 2.0 * (w.x * w.w);
    outUf  = c0 * TD_AC_FF0 + c1 * TD_AC_FF1 + c2 * TD_AC_FF2 + c3 * TD_AC_FF3;
    outUb  = c0 * TD_AC_BB0 + c1 * TD_AC_BB1 + c2 * TD_AC_BB2 + c3 * TD_AC_BB3;
    outCfb = c0 * TD_AC_FB0 + c1 * TD_AC_FB1 + c2 * TD_AC_FB2 + c3 * TD_AC_FB3;
}
float td_mg_mid_warp_gain(int rk, int cx, int cy)
{
    int slot = clamp(td_motion_slot(rk), 0, 2);
    vec2 mv = texelFetch(motion_vec, ivec2(slot * TD_CW + cx, cy), 0).xy;
    if (td_is_bad(mv.x) || td_is_bad(mv.y)) return 1.0;
    if (!(TD_DEN_M > TD_NUM_FLOOR)) return 1.0;
    float ufx = 0.0, ubx = 0.0, cfbx = 0.0, ufy = 0.0, uby = 0.0, cfby = 0.0;
    td_mg_band_axis(mv.x, ufx, ubx, cfbx);
    td_mg_band_axis(mv.y, ufy, uby, cfby);
    float ratio = (ufx * ufy - 2.0 * cfbx * cfby + ubx * uby) / TD_DEN_M;
    return td_is_bad(ratio) ? 1.0 : clamp(ratio, 0.05, 1.0);
}
#endif
)GLSL";

	extern const char* const kPass1MotionGate = R"GLSL(
ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
int K = int(round(u_k));
int totalW = K * TD_CW;
if (gid.x >= totalW || gid.y >= TD_CH)
    return;

int rk = gid.x / TD_CW;
int cx = gid.x % TD_CW;
int cy = gid.y;

vec2 selfRelVec = vec2(0.0);
float selfSpanDist = 0.0;
float selfSpd = 0.0;
int selfCls = 0;
float selfConf = 1.0;
float selfFbErr = 0.0;
float selfFbGate = 1.0;
bool selfFastMask = false;
bool selfBad = false;
bool selfOk = td_cell_rel_motion(
    rk, cx, cy, selfRelVec, selfSpanDist, selfSpd,
    selfCls, selfConf, selfFbErr, selfFbGate, selfFastMask, selfBad);
if (!selfOk)
{
    float zFlag = selfBad ? 1.0 : ((selfCls == TD_CLS_OVERLAY) ? -1.0 : 0.0);
    imageStore(motion_gate, gid, vec4(0.0, 0.0, zFlag, 0.0));
    return;
}

if (selfCls == TD_CLS_OVERLAY || selfFastMask || selfFbGate <= 0.0)
{
    imageStore(motion_gate, gid, vec4(0.0, 0.0, (selfCls == TD_CLS_OVERLAY) ? -1.0 : 0.0, 0.0));
    return;
}

bool trajDilation = (u_enable_traj_dilation > 0.5);
int maxRad = trajDilation ? TD_MAX_TRAJ_CELLS : 1;
float invCellPx = 1.0 / max(1.0, float(TD_CELL_PX));

if (u_enable_evidence_motion_gate > 0.5)
{
    float selfShear = td_cell_shear(rk, cx, cy, selfRelVec);
    bool hasFbMeta = ((int(round(u_motion_meta_has_fb)) & (1 << clamp(td_motion_slot(rk), 0, 2))) != 0);
    bool lockedInterior = hasFbMeta && (u_enable_hard_fb_gate > 0.5) && (selfFbErr <= TD_STILL_SPEED) && (selfShear <= TD_STILL_SPEED);
    float fbDilatedSpd = 0.0;
    if (!lockedInterior)
    {
        float invSpanEv = 1.0 / td_ref_frame_span(rk);
        for (int dy = -maxRad; dy <= maxRad; ++dy)
        {
            int ny = cy + dy;
            if (ny < 0 || ny >= TD_CH) continue;
            for (int dx = -maxRad; dx <= maxRad; ++dx)
            {
                if (dx == 0 && dy == 0) continue;
                int nx = cx + dx;
                if (nx < 0 || nx >= TD_CW) continue;
                vec2 nRelVec = vec2(0.0);
                float nSpanDist = 0.0;
                float nSpd = 0.0;
                int nCls = 0;
                float nConf = 1.0;
                float nFbErr = 0.0;
                float nFbGate = 1.0;
                bool nFastMask = false;
                bool nBad = false;
                if (!td_cell_rel_motion(
                        rk, nx, ny, nRelVec, nSpanDist, nSpd,
                        nCls, nConf, nFbErr, nFbGate, nFastMask, nBad) || nCls == TD_CLS_OVERLAY)
                    continue;

                float nShear = td_cell_shear(rk, nx, ny, nRelVec);
                float nFbStr = nFastMask
                    ? 1.0
                    : ((u_enable_hard_fb_gate > 0.5)
                        ? td_hermite_ramp(TD_STILL_SPEED, TD_HARD_FB_OCCLUSION_PX, nFbErr)
                        : 0.0);
                float nShearStr = td_hermite_ramp(TD_STILL_SPEED, TD_FAST_CUTOFF, nShear);
                float emitStr = max(nShearStr, nFbStr);
                if (emitStr <= 0.0)
                    continue;

                if (!hasFbMeta && nFbStr <= 0.0 && selfShear <= TD_STILL_SPEED)
                {
                    float vDiff = length(nRelVec - selfRelVec) * invSpanEv;
                    if (vDiff <= TD_STILL_SPEED)
                        continue;
                }

                float emitSpd = max(nShear, nFbStr * TD_FAST_CUTOFF);
                if (!trajDilation)
                {
                    fbDilatedSpd = max(fbDilatedSpd, emitSpd * emitStr);
                    continue;
                }

                float reachCells = min(float(TD_MAX_TRAJ_CELLS), nSpanDist * invCellPx);
                float pCx = float(cx - nx);
                float pCy = float(cy - ny);
                float geomWeight = 0.0;
                if (nSpanDist > TD_STILL_SPEED)
                {
                    vec2 uDir = nRelVec / nSpanDist;
                    float dPar = abs(pCx * uDir.x + pCy * uDir.y);
                    float dSq = pCx * pCx + pCy * pCy;
                    float dPerp = sqrt(max(0.0, dSq - dPar * dPar));
                    float alongW = 1.0 - td_hermite_ramp(1.0 + reachCells, 1.5 + reachCells, dPar);
                    float perpW = 1.0 - td_hermite_ramp(0.25, 0.75, dPerp);
                    geomWeight = alongW * perpW;
                }
                else if (nFbStr > 0.0 && abs(dx) <= 1 && abs(dy) <= 1)
                {
                    geomWeight = nFbStr;
                }
                fbDilatedSpd = max(fbDilatedSpd, emitSpd * emitStr * geomWeight);
            }
        }
    }
    float effShear = max(selfShear, fbDilatedSpd);
    float shearGateLM = 1.0 - td_hermite_ramp(TD_STILL_SPEED, TD_FAST_CUTOFF, effShear);
    float shearGateH = 1.0 - td_hermite_ramp(TD_STILL_SPEED, TD_FAST_FINE_CUTOFF, effShear);
    float reliability = selfConf * selfFbGate;
    float gateL = shearGateLM * reliability;
    float gateMH = (selfCls == TD_CLS_DYN_TEX) ? 0.0 : (shearGateLM * reliability);
    float gateH = (selfCls == TD_CLS_DYN_TEX) ? 0.0 : (shearGateH * reliability);
#if defined(TD_HAS_BAND_RING_MASK) && TD_HAS_BAND_RING_MASK
    if ((int(round(u_band_ring_ref_mask)) & (1 << rk)) != 0)
    {
        float rShear = td_ring_raw_shear(rk, cx, cy);
        float rGateLM = 1.0 - td_hermite_ramp(1.0, 2.5, rShear);
        float rGateH = 1.0 - td_hermite_ramp(0.75, 2.0, rShear);
        gateL *= rGateLM; gateMH *= rGateLM; gateH *= rGateH;
    }
#endif
    float mgZEnc = 0.0;
#if defined(TD_HAS_MG_WARP_GAIN) && TD_HAS_MG_WARP_GAIN
    mgZEnc = 0.45 * clamp(1.0 - td_mg_mid_warp_gain(rk, cx, cy), 0.0, 0.95);
#endif
    imageStore(motion_gate, gid, vec4(gateL, gateMH, mgZEnc, gateH));
    return;
}

float dilatedSpd = selfSpd;
for (int dy = -maxRad; dy <= maxRad; ++dy)
{
    int ny = cy + dy;
    if (ny < 0 || ny >= TD_CH) continue;
    for (int dx = -maxRad; dx <= maxRad; ++dx)
    {
        if (dx == 0 && dy == 0) continue;
        int nx = cx + dx;
        if (nx < 0 || nx >= TD_CW) continue;
        vec2 nRelVec = vec2(0.0);
        float nSpanDist = 0.0;
        float nSpd = 0.0;
        int nCls = 0;
        float nConf = 1.0;
        float nFbErr = 0.0;
        float nFbGate = 1.0;
        bool nFastMask = false;
        bool nBad = false;
        if (!td_cell_rel_motion(
                rk, nx, ny, nRelVec, nSpanDist, nSpd,
                nCls, nConf, nFbErr, nFbGate, nFastMask, nBad) || nCls == TD_CLS_OVERLAY)
            continue;

        float nFbStr = nFastMask
            ? 1.0
            : ((u_enable_hard_fb_gate > 0.5)
                ? td_hermite_ramp(TD_STILL_SPEED, TD_HARD_FB_OCCLUSION_PX, nFbErr)
                : 0.0);
        float nSpdStr = td_hermite_ramp(TD_STILL_SPEED, TD_FAST_CUTOFF, nSpd);
        float emitStr = max(nSpdStr, nFbStr);
        if (emitStr <= 0.0)
            continue;

        float emitSpd = max(nSpd, nFbStr * TD_FAST_CUTOFF);
        if (!trajDilation)
        {
            dilatedSpd = max(dilatedSpd, emitSpd * emitStr);
            continue;
        }

        float reachCells = min(float(TD_MAX_TRAJ_CELLS), nSpanDist * invCellPx);
        float pCx = float(cx - nx);
        float pCy = float(cy - ny);
        float geomWeight = 0.0;
        if (nSpanDist > TD_STILL_SPEED)
        {
            vec2 uDir = nRelVec / nSpanDist;
            float dPar = abs(pCx * uDir.x + pCy * uDir.y);
            float dSq = pCx * pCx + pCy * pCy;
            float dPerp = sqrt(max(0.0, dSq - dPar * dPar));
            float alongW = 1.0 - td_hermite_ramp(1.0 + reachCells, 1.5 + reachCells, dPar);
            float perpW = 1.0 - td_hermite_ramp(0.25, 0.75, dPerp);
            geomWeight = alongW * perpW;
        }
        else if (nFbStr > 0.0 && abs(dx) <= 1 && abs(dy) <= 1)
        {
            geomWeight = nFbStr;
        }
        dilatedSpd = max(dilatedSpd, emitSpd * emitStr * geomWeight);
    }
}

float speedGateLM = 1.0 - td_hermite_ramp(TD_STILL_SPEED, TD_FAST_CUTOFF, dilatedSpd);
float speedGateH = 1.0 - td_hermite_ramp(TD_STILL_SPEED, TD_FAST_FINE_CUTOFF, dilatedSpd);
float reliability = selfConf * selfFbGate;
float gateL = ((selfCls == TD_CLS_OBJECT) ? speedGateLM : 1.0) * reliability;
float gateMH = ((selfCls == TD_CLS_DYN_TEX) ? 0.0 : speedGateLM) * reliability;
float gateH = ((selfCls == TD_CLS_DYN_TEX) ? 0.0 : speedGateH) * reliability;
#if defined(TD_HAS_BAND_RING_MASK) && TD_HAS_BAND_RING_MASK
if ((int(round(u_band_ring_ref_mask)) & (1 << rk)) != 0)
{
    float rShear = td_ring_raw_shear(rk, cx, cy);
    float rGateLM = 1.0 - td_hermite_ramp(1.0, 2.5, rShear);
    float rGateH = 1.0 - td_hermite_ramp(0.75, 2.0, rShear);
    gateL *= rGateLM; gateMH *= rGateLM; gateH *= rGateH;
}
#endif
float mgZEnc = 0.0;
#if defined(TD_HAS_MG_WARP_GAIN) && TD_HAS_MG_WARP_GAIN
mgZEnc = 0.45 * clamp(1.0 - td_mg_mid_warp_gain(rk, cx, cy), 0.0, 0.95);
#endif
imageStore(motion_gate, gid, vec4(gateL, gateMH, mgZEnc, gateH));
)GLSL";

	// ---- PASS 1B: 20x20 LDS-Tiled Active-Rect Safe Bicubic Warp + Packed 3-Ref Flags (Speedups 5 & 6) ----
	// Dispatch: ceil(TD_W / 16) x ceil(TD_H / 16), group 16x16.
	// Inputs: ref_clean (w x h R32F), cur_clean (w x h R32F), motion_vec (3*cw x ch RGBA32F), ref_flags_in (w x h R16).
	// Outputs: warped_val (w x h R32F), ref_flags_out (w x h R16, bits [3*k .. 3*k+2]: 1=valid, 2=borderBilin, 4=nonFinite).
	// Note: cur_clean is fetched ONLY on slow paths (bar pixel, non-finite MV, or non-finite ref tap).
	extern const char* const kPass1WarpHeader = R"GLSL(
shared float td_sh_w[24][25];
shared uint td_sh_any_bad;
shared float td_sh_mvx[9];
shared float td_sh_mvy[9];
shared uint td_sh_mvok[9];
shared int td_sh_tbase[4];
shared uint td_sh_lds_flags;

float td_fetch_cur_fallback(ivec2 gq)
{
    float v = (u_same_ref_cur > 0.5) ? texelFetch(ref_clean, gq, 0).x : texelFetch(cur_clean, gq, 0).x;
    return td_is_bad(v) ? 0.0 : v;
}

float td_fetch_active_safe(ivec2 qLocal, ivec4 activeRect, out bool isBad)
{
    ivec2 sz = activeRect.zw - activeRect.xy;
    ivec2 gq = activeRect.xy + clamp(qLocal, ivec2(0), sz - ivec2(1));
    float v = texelFetch(ref_clean, gq, 0).x;
    if (td_is_bad(v))
    {
        isBad = true;
        float fb = td_fetch_cur_fallback(gq);
        return td_is_bad(fb) ? 0.0 : fb;
    }
    isBad = false;
    return v;
}

float td_sample_bilinear_active(vec2 sLocal, ivec4 activeRect, out bool anyBad)
{
    ivec2 sz = activeRect.zw - activeRect.xy;
    vec2 cl = clamp(sLocal, vec2(0.0), vec2(float(sz.x - 1), float(sz.y - 1)));
    ivec2 i0 = ivec2(floor(cl));
    ivec2 i1 = min(sz - ivec2(1), i0 + ivec2(1));
    vec2 f = cl - vec2(i0);
    bool b00 = false, b10 = false, b01 = false, b11 = false;
    float v00 = td_fetch_active_safe(ivec2(i0.x, i0.y), activeRect, b00);
    float v10 = td_fetch_active_safe(ivec2(i1.x, i0.y), activeRect, b10);
    float v01 = td_fetch_active_safe(ivec2(i0.x, i1.y), activeRect, b01);
    float v11 = td_fetch_active_safe(ivec2(i1.x, i1.y), activeRect, b11);
    anyBad = b00 || b10 || b01 || b11;
    float top = v00 + (v10 - v00) * f.x;
    float bot = v01 + (v11 - v01) * f.x;
    return top * (1.0 - f.y) + bot * f.y;
}

void td_sample_bicubic_active_direct(vec2 sLocal, ivec4 activeRect, ivec2 p, out float outVal, out int outFlags)
{
    ivec2 sz = activeRect.zw - activeRect.xy;
    outFlags = 0;
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
    if (sLocal.x >= 0.0 && sLocal.y >= 0.0 &&
        sLocal.x <= float(sz.x - 1) && sLocal.y <= float(sz.y - 1))
    {
        bool anyBad = false;
        float bVal = td_sample_bilinear_active(sLocal, activeRect, anyBad);
        bool isBorder = !(sLocal.x >= 1.0 && sLocal.y >= 1.0 && sLocal.x < float(sz.x) - 2.0 && sLocal.y < float(sz.y) - 2.0);
        int bBit = isBorder ? 2 : 0;
        if (td_is_bad(bVal))
        {
            outVal = td_fetch_cur_fallback(p);
            outFlags = bBit | 4;
        }
        else
        {
            outVal = bVal;
            outFlags = bBit | (anyBad ? 4 : 1);
        }
    }
    else
    {
        bool anyBad = false;
        float bVal = td_sample_bilinear_active(sLocal, activeRect, anyBad);
        outVal = td_is_bad(bVal) ? td_fetch_cur_fallback(p) : bVal;
        outFlags = (anyBad || td_is_bad(bVal)) ? 4 : 0;
    }
#else
    if (sLocal.x >= 1.0 && sLocal.y >= 1.0 &&
        sLocal.x < float(sz.x) - 2.0 && sLocal.y < float(sz.y) - 2.0)
    {
        ivec2 i0 = ivec2(floor(sLocal));
        vec4 wx = td_cubic_weights(sLocal.x - float(i0.x));
        vec4 wy = td_cubic_weights(sLocal.y - float(i0.y));
        bool anyBad = false;
        float acc = 0.0;
        for (int j = 0; j < 4; ++j)
        {
            float row = 0.0;
            for (int i = 0; i < 4; ++i)
            {
                bool badTap = false;
                float tap = td_fetch_active_safe(ivec2(i0.x - 1 + i, i0.y - 1 + j), activeRect, badTap);
                anyBad = anyBad || badTap;
                row += wx[i] * tap;
            }
            acc += wy[j] * row;
        }
        if (td_is_bad(acc))
        {
            outVal = td_fetch_cur_fallback(p);
            outFlags = 4;
        }
        else
        {
            outVal = acc;
            outFlags = anyBad ? 4 : 1;
        }
    }
    else if (sLocal.x >= 0.0 && sLocal.y >= 0.0 &&
             sLocal.x <= float(sz.x - 1) && sLocal.y <= float(sz.y - 1))
    {
        bool anyBad = false;
        float bVal = td_sample_bilinear_active(sLocal, activeRect, anyBad);
        if (td_is_bad(bVal))
        {
            outVal = td_fetch_cur_fallback(p);
            outFlags = 2 | 4;
        }
        else
        {
            outVal = bVal;
            outFlags = 2 | (anyBad ? 4 : 1);
        }
    }
    else
    {
        bool anyBad = false;
        float bVal = td_sample_bilinear_active(sLocal, activeRect, anyBad);
        outVal = td_is_bad(bVal) ? td_fetch_cur_fallback(p) : bVal;
        outFlags = (anyBad || td_is_bad(bVal)) ? 4 : 0;
    }
#endif
}
)GLSL";

	extern const char* const kPass1WarpAndGate = R"GLSL(
ivec2 wg = ivec2(gl_WorkGroupID.xy);
ivec2 loc = ivec2(gl_LocalInvocationID.xy);
int baseX = wg.x * 16;
int baseY = wg.y * 16;
ivec2 p = ivec2(baseX + loc.x, baseY + loc.y);

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
ivec4 activeRect = ivec4(ax0, ay0, ax1, ay1);
bool validRect = (ax1 > ax0) && (ay1 > ay0);
int refIdx = int(round(u_ref_idx));
int motionSlot = clamp(int(round(u_motion_slot)), 0, 2);
bool flagsClear = (u_flags_clear > 0.5);

// Pass 3A Phase A + Speedup #4: True zero-fetch bar workgroup early-out BEFORE any LDS load or barrier!
#if defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
if (!validRect || (baseX + 15 < ax0) || (baseX >= ax1) || (baseY + 15 < ay0) || (baseY >= ay1))
{
    if (p.x < TD_W && p.y < TD_H)
    {
        uint prevP = flagsClear ? 0u : uint(round(texelFetch(ref_flags_in, p, 0).x * 65535.0));
        uint np = td_pack_ref_flags(prevP, refIdx, 0);
        imageStore(warped_val, p, vec4(td_pack_band_l(0.0), 0.0, 0.0, 0.0));
        imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
    }
    return;
}
#endif

// Workgroup-uniform 24x24 LDS tile fill + 3x3 cell MV cache for canonical TD_CELL_PX == 16 (supports BOTH nearest & smooth warp!).
// Disabled on Camera cells when P7 per-pixel homography is active so zooms/rotations/perspective have zero 16-px tile seams.
int tid = loc.y * 16 + loc.x;
int wgCx = min(TD_CW - 1, wg.x);
int wgCy = min(TD_CH - 1, wg.y);
vec2 wgMv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + wgCx, wgCy), 0).xy;
vec2 wgMeta = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + wgCx, wgCy), 0).xy;
int wgCls = int(round(wgMeta.x));
bool wgValid = (wgMeta.y >= 0.5);
bool useH = (u_use_homography > 0.5);
bool smoothWarp = (u_enable_smooth_warp > 0.5);
bool canSmoothLds = smoothWarp && (!useH || wgCls != TD_CLS_CAMERA) && (TD_CELL_PX == 16) && validRect;

if (canSmoothLds && tid < 9)
{
    int ddy = (tid / 3) - 1;
    int ddx = (tid % 3) - 1;
    int ncx = clamp(wgCx + ddx, 0, TD_CW - 1);
    int ncy = clamp(wgCy + ddy, 0, TD_CH - 1);
    vec2 nmv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + ncx, ncy), 0).xy;
    float nval = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + ncx, ncy), 0).y;
    bool nok = (nval >= 0.5) && (!td_is_bad(nmv.x)) && (!td_is_bad(nmv.y));
    td_sh_mvx[tid] = nok ? nmv.x : 0.0;
    td_sh_mvy[tid] = nok ? nmv.y : 0.0;
    td_sh_mvok[tid] = nok ? 1u : 0u;
}
memoryBarrierShared();
barrier();

if (tid == 0)
{
    uint ldsFl = 0u;
    int tbX = 0;
    int tbY = 0;
    int tW = 24;
    int tH = 24;
    if (canSmoothLds)
    {
        float minVx = 1e30;
        float minVy = 1e30;
        float maxVx = -1e30;
        float maxVy = -1e30;
        int okCnt = 0;
        for (int q = 0; q < 9; ++q)
        {
            if (td_sh_mvok[q] != 0u)
            {
                float vx = td_sh_mvx[q];
                float vy = td_sh_mvy[q];
                minVx = min(minVx, vx);
                minVy = min(minVy, vy);
                maxVx = max(maxVx, vx);
                maxVy = max(maxVy, vy);
                okCnt += 1;
            }
        }
        if (okCnt > 0 && abs(minVx) <= float(TD_W) && abs(maxVx) <= float(TD_W) &&
            abs(minVy) <= float(TD_H) && abs(maxVy) <= float(TD_H))
        {
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
            tbX = int(floor(float(baseX - ax0) + minVx));
            tbY = int(floor(float(baseY - ay0) + minVy));
            int mxX = int(floor(float(baseX + 15 - ax0) + maxVx)) + 1;
            int mxY = int(floor(float(baseY + 15 - ay0) + maxVy)) + 1;
#else
            tbX = int(floor(float(baseX - ax0) + minVx)) - 1;
            tbY = int(floor(float(baseY - ay0) + minVy)) - 1;
            int mxX = int(floor(float(baseX + 15 - ax0) + maxVx)) + 2;
            int mxY = int(floor(float(baseY + 15 - ay0) + maxVy)) + 2;
#endif
            int reqW = mxX - tbX + 1;
            int reqH = mxY - tbY + 1;
            if (reqW > 0 && reqW <= 24 && reqH > 0 && reqH <= 24)
            {
                tW = reqW;
                tH = reqH;
                ldsFl |= 1u;
            }
            if (okCnt == 9 && minVx == maxVx && minVy == maxVy)
                ldsFl |= 2u;
        }
    }
    else if ((!smoothWarp) && (!useH || wgCls != TD_CLS_CAMERA) && (TD_CELL_PX == 16) && validRect && wgValid &&
             (!td_is_bad(wgMv.x)) && (!td_is_bad(wgMv.y)) &&
             (abs(wgMv.x) <= float(TD_W)) && (abs(wgMv.y) <= float(TD_H)))
    {
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
        tbX = int(floor(float(baseX - ax0) + wgMv.x));
        tbY = int(floor(float(baseY - ay0) + wgMv.y));
        int mxX = int(floor(float(baseX + 15 - ax0) + wgMv.x)) + 1;
        int mxY = int(floor(float(baseY + 15 - ay0) + wgMv.y)) + 1;
#else
        tbX = int(floor(float(baseX - ax0) + wgMv.x)) - 1;
        tbY = int(floor(float(baseY - ay0) + wgMv.y)) - 1;
        int mxX = int(floor(float(baseX + 15 - ax0) + wgMv.x)) + 2;
        int mxY = int(floor(float(baseY + 15 - ay0) + wgMv.y)) + 2;
#endif
        int reqW = mxX - tbX + 1;
        int reqH = mxY - tbY + 1;
        if (reqW > 0 && reqW <= 24 && reqH > 0 && reqH <= 24)
        {
            tW = reqW;
            tH = reqH;
            ldsFl |= 1u;
        }
    }
    td_sh_tbase[0] = tbX;
    td_sh_tbase[1] = tbY;
    td_sh_tbase[2] = tW;
    td_sh_tbase[3] = tH;
    td_sh_lds_flags = ldsFl;
    td_sh_any_bad = 0u;
}
memoryBarrierShared();
barrier();

uint ldsFlags = td_sh_lds_flags;
bool useLds = ((ldsFlags & 1u) != 0u);
bool allSameMv = ((ldsFlags & 2u) != 0u);
int tileBaseX = td_sh_tbase[0];
int tileBaseY = td_sh_tbase[1];
int tileW = td_sh_tbase[2];
int tileH = td_sh_tbase[3];
if (useLds)
{
    int tileN = tileW * tileH;
    for (int idx = tid; idx < tileN; idx += 256)
    {
        int ty = idx / tileW;
        int tx = idx - ty * tileW;
        bool bad = false;
        td_sh_w[ty][tx] = td_fetch_active_safe(ivec2(tileBaseX + tx, tileBaseY + ty), activeRect, bad);
        if (bad)
            atomicOr(td_sh_any_bad, 1u);
    }
}
memoryBarrierShared();
barrier();

bool ldsClean = useLds && (td_sh_any_bad == 0u);

if (p.x >= TD_W || p.y >= TD_H)
    return;

uint prevPacked = flagsClear ? 0u : uint(round(texelFetch(ref_flags_in, p, 0).x * 65535.0));

if (!validRect || p.x < ax0 || p.x >= ax1 || p.y < ay0 || p.y >= ay1)
{
    float fb = td_fetch_cur_fallback(p);
    uint np = td_pack_ref_flags(prevPacked, refIdx, 0);
    imageStore(warped_val, p, vec4(td_pack_band_l(fb), 0.0, 0.0, 0.0));
    imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
    return;
}

vec2 mv = wgMv;
int mvCls = wgCls;
bool mvValid = wgValid;
if (TD_CELL_PX != 16)
{
    int cx = min(TD_CW - 1, p.x / TD_CELL_PX);
    int cy = min(TD_CH - 1, p.y / TD_CELL_PX);
    mv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + cx, cy), 0).xy;
    vec2 pm = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + cx, cy), 0).xy;
    mvCls = int(round(pm.x));
    mvValid = (pm.y >= 0.5);
}

// Detect non-finite pixels at `p` in ref_clean even if motion shifts away from `p` (zero-cost when ldsClean covers p).
int extraBad = 0;
int plx = p.x - ax0;
int ply = p.y - ay0;
if (!(ldsClean && plx >= tileBaseX && plx < tileBaseX + tileW && ply >= tileBaseY && ply < tileBaseY + tileH))
{
    float selfRef = texelFetch(ref_clean, p, 0).x;
    extraBad = td_is_bad(selfRef) ? 4 : 0;
}

if (!mvValid)
{
    float fb = td_fetch_cur_fallback(p);
    uint np = td_pack_ref_flags(prevPacked, refIdx, 0);
    if (extraBad != 0)
        np |= 512u;
    imageStore(warped_val, p, vec4(td_pack_band_l(fb), 0.0, 0.0, 0.0));
    imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
    return;
}

ivec2 sz = activeRect.zw - activeRect.xy;
vec2 sLocal = vec2(0.0);
if (useH && mvCls == TD_CLS_CAMERA)
{
    float px = float(p.x);
    float py = float(p.y);
    float hw = u_h6 * px + u_h7 * py + u_h8;
    float hsx = (abs(hw) > TD_HOMOGRAPHY_W_FLOOR) ? ((u_h0 * px + u_h1 * py + u_h2) / hw) : 0.0;
    float hsy = (abs(hw) > TD_HOMOGRAPHY_W_FLOOR) ? ((u_h3 * px + u_h4 * py + u_h5) / hw) : 0.0;
    bool hBad = td_is_bad(u_h0) || td_is_bad(u_h1) || td_is_bad(u_h2) ||
                td_is_bad(u_h3) || td_is_bad(u_h4) || td_is_bad(u_h5) ||
                td_is_bad(u_h6) || td_is_bad(u_h7) || td_is_bad(u_h8) ||
                td_is_bad(hw) || !(abs(hw) > TD_HOMOGRAPHY_W_FLOOR) || td_is_bad(hsx) || td_is_bad(hsy);
    if (hBad)
    {
        float fb = td_fetch_cur_fallback(p);
        uint np = td_pack_ref_flags(prevPacked, refIdx, 4) | 512u;
        imageStore(warped_val, p, vec4(td_pack_band_l(fb), 0.0, 0.0, 0.0));
        imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
        return;
    }
    sLocal = vec2(hsx - float(ax0), hsy - float(ay0));
}
else
{
    if (td_is_bad(mv.x) || td_is_bad(mv.y))
    {
        float fb = td_fetch_cur_fallback(p);
        uint np = td_pack_ref_flags(prevPacked, refIdx, 4);
        if (extraBad != 0)
            np |= 512u;
        imageStore(warped_val, p, vec4(td_pack_band_l(fb), 0.0, 0.0, 0.0));
        imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
        return;
    }
    vec2 effMv = mv;
    if (smoothWarp && !allSameMv)
    {
        float gx = (float(p.x) + 0.5) / float(TD_CELL_PX) - 0.5;
        float gy = (float(p.y) + 0.5) / float(TD_CELL_PX) - 0.5;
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
        if (canSmoothLds)
        {
            int l00 = (y0 - wgCy + 1) * 3 + (x0 - wgCx + 1);
            int l10 = (y0 - wgCy + 1) * 3 + (x1 - wgCx + 1);
            int l01 = (y1 - wgCy + 1) * 3 + (x0 - wgCx + 1);
            int l11 = (y1 - wgCy + 1) * 3 + (x1 - wgCx + 1);
            if (td_sh_mvok[l00] != 0u) { wSum += w00; accMv += w00 * vec2(td_sh_mvx[l00], td_sh_mvy[l00]); }
            if (td_sh_mvok[l10] != 0u) { wSum += w10; accMv += w10 * vec2(td_sh_mvx[l10], td_sh_mvy[l10]); }
            if (td_sh_mvok[l01] != 0u) { wSum += w01; accMv += w01 * vec2(td_sh_mvx[l01], td_sh_mvy[l01]); }
            if (td_sh_mvok[l11] != 0u) { wSum += w11; accMv += w11 * vec2(td_sh_mvx[l11], td_sh_mvy[l11]); }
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
            effMv = accMv / wSum;
    }
    sLocal = vec2(float(plx), float(ply)) + effMv;
}
float outVal = 0.0;
int outFlags = 0;

bool ldsBicubicOk = false;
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
    ldsBicubicOk = (ldsRx >= 0 && ldsRx + 3 < tileW && ldsRy >= 0 && ldsRy + 3 < tileH);
}
#endif
if (ldsBicubicOk)
{
    vec4 wx = td_cubic_weights(sLocal.x - float(ldsI0.x));
    vec4 wy = td_cubic_weights(sLocal.y - float(ldsI0.y));
    float r0 = wx.x * td_sh_w[ldsRy    ][ldsRx] + wx.y * td_sh_w[ldsRy    ][ldsRx + 1] + wx.z * td_sh_w[ldsRy    ][ldsRx + 2] + wx.w * td_sh_w[ldsRy    ][ldsRx + 3];
    float r1 = wx.x * td_sh_w[ldsRy + 1][ldsRx] + wx.y * td_sh_w[ldsRy + 1][ldsRx + 1] + wx.z * td_sh_w[ldsRy + 1][ldsRx + 2] + wx.w * td_sh_w[ldsRy + 1][ldsRx + 3];
    float r2 = wx.x * td_sh_w[ldsRy + 2][ldsRx] + wx.y * td_sh_w[ldsRy + 2][ldsRx + 1] + wx.z * td_sh_w[ldsRy + 2][ldsRx + 2] + wx.w * td_sh_w[ldsRy + 2][ldsRx + 3];
    float r3 = wx.x * td_sh_w[ldsRy + 3][ldsRx] + wx.y * td_sh_w[ldsRy + 3][ldsRx + 1] + wx.z * td_sh_w[ldsRy + 3][ldsRx + 2] + wx.w * td_sh_w[ldsRy + 3][ldsRx + 3];
    float acc = wy.x * r0 + wy.y * r1 + wy.z * r2 + wy.w * r3;
    if (td_is_bad(acc))
    {
        outVal = td_fetch_cur_fallback(p);
        outFlags = 4;
    }
    else
    {
        outVal = acc;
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
        float v00 = td_sh_w[r0y][r0x];
        float v10 = td_sh_w[r0y][r1x];
        float v01 = td_sh_w[r1y][r0x];
        float v11 = td_sh_w[r1y][r1x];
        float top = v00 + (v10 - v00) * f.x;
        float bot = v01 + (v11 - v01) * f.x;
        float bVal = top * (1.0 - f.y) + bot * f.y;
        bool isBorder = !(sLocal.x >= 1.0 && sLocal.y >= 1.0 && sLocal.x < float(sz.x) - 2.0 && sLocal.y < float(sz.y) - 2.0);
        int bBit = isBorder ? 2 : 0;
        if (td_is_bad(bVal))
        {
            outVal = td_fetch_cur_fallback(p);
            outFlags = bBit | 4;
        }
        else
        {
            outVal = bVal;
            outFlags = bBit | 1;
        }
    }
    else
    {
        td_sample_bicubic_active_direct(sLocal, activeRect, p, outVal, outFlags);
    }
}
else
{
    td_sample_bicubic_active_direct(sLocal, activeRect, p, outVal, outFlags);
}

outFlags = outFlags | extraBad;
uint newPacked = td_pack_ref_flags(prevPacked, refIdx, outFlags);
if (extraBad != 0)
    newPacked |= 512u; // Bit 9: ref_clean itself is non-finite at pixel p (for unique-cell nonFiniteCells parity)
imageStore(warped_val, p, vec4(td_pack_band_l(outVal), 0.0, 0.0, 0.0));
imageStore(ref_flags_out, p, vec4(float(newPacked) / 65535.0, 0.0, 0.0, 0.0));
)GLSL";

	// ---- PASS 1C (Reference): LDS-Tiled Single-Loop Separable Blurs (Speedup 1 — Bit-Exact FP32) ----
	// Dispatch: ceil(TD_W / 16) x ceil(TD_H / 16), group 16x16.
	// kPass1BandH: src_tex (.x) -> band_tmp_h (gFine_H, gBase_H, gLow_H, srcVal), 16x52 float LDS (3,328 B).
	// kPass1BandV: band_tmp_h   -> bands_out  (L, M, H, D3),                     52x16 vec4  LDS (13,312 B).
	extern const char* const kPass1BandHHeader = R"GLSL(
shared float td_sh_h[16][16 + 2 * TD_RAD_LOW];
)GLSL";

	extern const char* const kPass1BandH = R"GLSL(
int baseX = int(gl_WorkGroupID.x) * 16;
int baseY = int(gl_WorkGroupID.y) * 16;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
ivec2 p = ivec2(baseX + lx, baseY + ly);

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
bool validRect = (ax1 > ax0) && (ay1 > ay0);
int xMin = ax0;
int xMax = max(ax0, ax1 - 1);
int safeY = clamp(baseY + ly, 0, TD_H - 1);

int tileW = 16 + 2 * TD_RAD_LOW;
for (int col = lx; col < tileW; col += 16)
{
    int gx = baseX - TD_RAD_LOW + col;
    int sx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_W - 1);
    float sv = texelFetch(src_tex, ivec2(sx, safeY), 0).x;
    if (td_is_bad(sv))
    {
#if defined(TD_RING_TRACK_NONFINITE) && TD_RING_TRACK_NONFINITE
        if (validRect && gx >= ax0 && gx < ax1 && safeY >= ay0 && safeY < ay1)
            imageStore(ring_nonfinite_out, ivec2(clamp(int(round(u_ring_slot)), 0, TD_RING_SLOT_MAX), 0), vec4(1.0, 0.0, 0.0, 0.0));
#endif
        float fb = (u_same_src_cur > 0.5) ? 0.0 : texelFetch(cur_fallback, ivec2(sx, safeY), 0).x;
        sv = td_is_bad(fb) ? 0.0 : fb;
    }
    td_sh_h[ly][col] = sv;
}
memoryBarrierShared();
barrier();

if (p.x >= TD_W || p.y >= TD_H)
    return;

if (!validRect || p.x < ax0 || p.x >= ax1 || p.y < ay0 || p.y >= ay1)
{
    imageStore(band_tmp_h, p, vec4(0.0));
    return;
}

int center = lx + TD_RAD_LOW;
#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
float accTop = 0.0;
#else
float srcVal = td_sh_h[ly][center];
#endif
float accFine = 0.0;
float accBase = 0.0;
float accLow = 0.0;
for (int k = -TD_RAD_LOW; k <= TD_RAD_LOW; ++k)
{
    float v = td_sh_h[ly][center + k];
    accLow += TD_TAP_LOW[k + TD_RAD_LOW] * v;
    if (abs(k) <= TD_RAD_BASE)
        accBase += TD_TAP_BASE[k + TD_RAD_BASE] * v;
    if (abs(k) <= TD_RAD_FINE)
        accFine += TD_TAP_FINE[k + TD_RAD_FINE] * v;
#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
    if (abs(k) <= TD_RAD_TOP)
        accTop += TD_TAP_TOP[k + TD_RAD_TOP] * v;
#endif
}

#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
imageStore(band_tmp_h, p, vec4(accFine, accBase, accLow, accTop));
#else
imageStore(band_tmp_h, p, vec4(accFine, accBase, accLow, srcVal));
#endif
)GLSL";

	extern const char* const kPass1BandVHeader = R"GLSL(
shared vec4 td_sh_v[16 + 2 * TD_RAD_LOW][16];
)GLSL";

	extern const char* const kPass1BandV = R"GLSL(
int baseX = int(gl_WorkGroupID.x) * 16;
int baseY = int(gl_WorkGroupID.y) * 16;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
ivec2 p = ivec2(baseX + lx, baseY + ly);

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
bool validRect = (ax1 > ax0) && (ay1 > ay0);
int yMin = ay0;
int yMax = max(ay0, ay1 - 1);
int safeX = clamp(baseX + lx, 0, TD_W - 1);

int tileH = 16 + 2 * TD_RAD_LOW;
for (int row = ly; row < tileH; row += 16)
{
    int gy = baseY - TD_RAD_LOW + row;
    int sy = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_H - 1);
    td_sh_v[row][lx] = texelFetch(band_tmp_h, ivec2(safeX, sy), 0);
}
memoryBarrierShared();
barrier();

if (p.x >= TD_W || p.y >= TD_H)
    return;

if (!validRect || p.x < ax0 || p.x >= ax1 || p.y < ay0 || p.y >= ay1)
{
    imageStore(bands_out, p, vec4(0.0));
    return;
}

int center = ly + TD_RAD_LOW;
#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
float topSrc = 0.0;
#else
float topSrc = td_sh_v[center][lx].w;
#endif
float gFine = 0.0;
float gBase = 0.0;
float gLow = 0.0;
for (int k = -TD_RAD_LOW; k <= TD_RAD_LOW; ++k)
{
    vec4 v = td_sh_v[center + k][lx];
    gLow += TD_TAP_LOW[k + TD_RAD_LOW] * v.z;
    if (abs(k) <= TD_RAD_BASE)
        gBase += TD_TAP_BASE[k + TD_RAD_BASE] * v.y;
    if (abs(k) <= TD_RAD_FINE)
        gFine += TD_TAP_FINE[k + TD_RAD_FINE] * v.x;
#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
    if (abs(k) <= TD_RAD_TOP)
        topSrc += TD_TAP_TOP[k + TD_RAD_TOP] * v.w;
#endif
}

float bL  = gBase;
float bM  = gFine - bL;
float bH  = topSrc - gFine;
float bD3 = bL - gLow;
imageStore(bands_out, p, vec4(bL, bM, bH, bD3));
)GLSL";

	// ---- PASS 1C (RealTime Compact — SC-05): Half-Res FP32 (L, D3) + 1-Pass Fused 2D LDS Full-Res FP32 RG32F (M, H) ----
	// Honest SC-05 trade-off: half-res 2x2 area-reduced (L, D3) with U2 HalfSigma taps; all band storage & moment inputs stay FP32 (plan L60).
	// kPass1HalfH: reduces active-clamped 2x2 area into LDS + horizontal blur at half-res (wHalf x hHalf RG32F).
	extern const char* const kPass1HalfHHeader = R"GLSL(
shared float td_sh_hh[16][16 + 2 * TD_RAD_HLOW];
)GLSL";

	extern const char* const kPass1HalfH = R"GLSL(
int baseX = int(gl_WorkGroupID.x) * 16;
int baseY = int(gl_WorkGroupID.y) * 16;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
ivec2 hp = ivec2(baseX + lx, baseY + ly);

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
int hax0 = int(round(u_hax0));
int hay0 = int(round(u_hay0));
int hax1 = int(round(u_hax1));
int hay1 = int(round(u_hay1));
bool validRect = (ax1 > ax0) && (ay1 > ay0) && (hax1 > hax0) && (hay1 > hay0);

int xMin = ax0;
int xMax = max(ax0, ax1 - 1);
int yMin = ay0;
int yMax = max(ay0, ay1 - 1);
int hxMin = hax0;
int hxMax = max(hax0, hax1 - 1);
int hyMin = hay0;
int hyMax = max(hay0, hay1 - 1);

int chy = validRect ? clamp(baseY + ly, hyMin, hyMax) : clamp(baseY + ly, 0, TD_HALF_H - 1);
int fy0 = validRect ? clamp(2 * chy,     yMin, yMax) : clamp(2 * chy,     0, TD_H - 1);
int fy1 = validRect ? clamp(2 * chy + 1, yMin, yMax) : clamp(2 * chy + 1, 0, TD_H - 1);

int tileW = 16 + 2 * TD_RAD_HLOW;
for (int col = lx; col < tileW; col += 16)
{
    int ghx = baseX - TD_RAD_HLOW + col;
    int chx = validRect ? clamp(ghx, hxMin, hxMax) : clamp(ghx, 0, TD_HALF_W - 1);
    int fx0 = validRect ? clamp(2 * chx,     xMin, xMax) : clamp(2 * chx,     0, TD_W - 1);
    int fx1 = validRect ? clamp(2 * chx + 1, xMin, xMax) : clamp(2 * chx + 1, 0, TD_W - 1);
    float s00 = texelFetch(src_tex, ivec2(fx0, fy0), 0).x;
    float s10 = texelFetch(src_tex, ivec2(fx1, fy0), 0).x;
    float s01 = texelFetch(src_tex, ivec2(fx0, fy1), 0).x;
    float s11 = texelFetch(src_tex, ivec2(fx1, fy1), 0).x;
    if (td_is_bad(s00)) s00 = 0.0;
    if (td_is_bad(s10)) s10 = 0.0;
    if (td_is_bad(s01)) s01 = 0.0;
    if (td_is_bad(s11)) s11 = 0.0;
    td_sh_hh[ly][col] = (s00 + s10 + s01 + s11) / 4.0;
}
memoryBarrierShared();
barrier();

if (hp.x >= TD_HALF_W || hp.y >= TD_HALF_H)
    return;

if (!validRect || hp.x < hax0 || hp.x >= hax1 || hp.y < hay0 || hp.y >= hay1)
{
    imageStore(band_half_tmp, hp, vec4(0.0));
    return;
}

int center = lx + TD_RAD_HLOW;
float accBase = 0.0;
float accLow = 0.0;
for (int k = -TD_RAD_HLOW; k <= TD_RAD_HLOW; ++k)
{
    float v = td_sh_hh[ly][center + k];
    accLow += TD_TAP_HLOW[k + TD_RAD_HLOW] * v;
    if (abs(k) <= TD_RAD_HBASE)
        accBase += TD_TAP_HBASE[k + TD_RAD_HBASE] * v;
}

imageStore(band_half_tmp, hp, vec4(accBase, accLow, 0.0, 0.0));
)GLSL";

	// kPass1HalfV: vertical half-res blur -> (L, D3) strictly in FP32 RG32F (wHalf x hHalf).
	extern const char* const kPass1HalfVHeader = R"GLSL(
shared vec2 td_sh_hv[16 + 2 * TD_RAD_HLOW][16];
)GLSL";

	extern const char* const kPass1HalfV = R"GLSL(
int baseX = int(gl_WorkGroupID.x) * 16;
int baseY = int(gl_WorkGroupID.y) * 16;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
ivec2 hp = ivec2(baseX + lx, baseY + ly);

int hax0 = int(round(u_hax0));
int hay0 = int(round(u_hay0));
int hax1 = int(round(u_hax1));
int hay1 = int(round(u_hay1));
bool validHalf = (hax1 > hax0) && (hay1 > hay0);
int hyMin = hay0;
int hyMax = max(hay0, hay1 - 1);
int safeX = clamp(baseX + lx, 0, TD_HALF_W - 1);

int tileH = 16 + 2 * TD_RAD_HLOW;
for (int row = ly; row < tileH; row += 16)
{
    int ghy = baseY - TD_RAD_HLOW + row;
    int sy = validHalf ? clamp(ghy, hyMin, hyMax) : clamp(ghy, 0, TD_HALF_H - 1);
    td_sh_hv[row][lx] = texelFetch(band_half_tmp, ivec2(safeX, sy), 0).xy;
}
memoryBarrierShared();
barrier();

if (hp.x >= TD_HALF_W || hp.y >= TD_HALF_H)
    return;

if (!validHalf || hp.x < hax0 || hp.x >= hax1 || hp.y < hay0 || hp.y >= hay1)
{
    imageStore(bands_ld3_out, hp, vec4(0.0));
    return;
}

int center = ly + TD_RAD_HLOW;
float gBase = 0.0;
float gLow = 0.0;
for (int k = -TD_RAD_HLOW; k <= TD_RAD_HLOW; ++k)
{
    vec2 v = td_sh_hv[center + k][lx];
    gLow += TD_TAP_HLOW[k + TD_RAD_HLOW] * v.y;
    if (abs(k) <= TD_RAD_HBASE)
        gBase += TD_TAP_HBASE[k + TD_RAD_HBASE] * v.x;
}

imageStore(bands_ld3_out, hp, vec4(gBase, gBase - gLow, 0.0, 0.0));
)GLSL";

	// kPass1FullMH: 1-pass fused 2D LDS G_fine (22x22 halo) -> full-res FP32 RG32F (gFine, H); M = gFine - bL in 1 sub!
	extern const char* const kPass1FullMHHeader = R"GLSL(
shared float td_sh_f0[16 + 2 * TD_RAD_FINE][16 + 2 * TD_RAD_FINE + 1];
shared float td_sh_f1[16 + 2 * TD_RAD_FINE][17];
)GLSL";

	extern const char* const kPass1FullMH = R"GLSL(
int baseX = int(gl_WorkGroupID.x) * 16;
int baseY = int(gl_WorkGroupID.y) * 16;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
ivec2 p = ivec2(baseX + lx, baseY + ly);

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
bool validRect = (ax1 > ax0) && (ay1 > ay0);
int xMin = ax0;
int xMax = max(ax0, ax1 - 1);
int yMin = ay0;
int yMax = max(ay0, ay1 - 1);

int tileDim = 16 + 2 * TD_RAD_FINE;
int tileN = tileDim * tileDim;
for (int idx = tid; idx < tileN; idx += 256)
{
    int ty = idx / tileDim;
    int tx = idx % tileDim;
    int gx = baseX - TD_RAD_FINE + tx;
    int gy = baseY - TD_RAD_FINE + ty;
    int sx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_W - 1);
    int sy = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_H - 1);
    float svRaw = texelFetch(src_tex, ivec2(sx, sy), 0).x;
#if defined(TD_SRC_NORM16) && TD_SRC_NORM16
    float sv = td_unpack_band_l(svRaw);
#else
    float sv = svRaw;
#endif
    if (td_is_bad(sv))
    {
#if defined(TD_RING_TRACK_NONFINITE) && TD_RING_TRACK_NONFINITE
        if (validRect && gx >= ax0 && gx < ax1 && gy >= ay0 && gy < ay1)
            imageStore(ring_nonfinite_out, ivec2(clamp(int(round(u_ring_slot)), 0, TD_RING_SLOT_MAX), 0), vec4(1.0, 0.0, 0.0, 0.0));
#endif
        float fb = (u_same_src_cur > 0.5) ? 0.0 : texelFetch(cur_fallback, ivec2(sx, sy), 0).x;
        sv = td_is_bad(fb) ? 0.0 : fb;
    }
    td_sh_f0[ty][tx] = sv;
}
memoryBarrierShared();
barrier();

int hN = tileDim * 16;
for (int idx = tid; idx < hN; idx += 256)
{
    int ty = idx / 16;
    int tx = idx % 16;
    int c = tx + TD_RAD_FINE;
    float acc = 0.0;
    for (int k = -TD_RAD_FINE; k <= TD_RAD_FINE; ++k)
        acc += TD_TAP_FINE[k + TD_RAD_FINE] * td_sh_f0[ty][c + k];
    td_sh_f1[ty][tx] = acc;
}
memoryBarrierShared();
barrier();

int cyCenter = ly + TD_RAD_FINE;
float gFine = 0.0;
for (int k = -TD_RAD_FINE; k <= TD_RAD_FINE; ++k)
    gFine += TD_TAP_FINE[k + TD_RAD_FINE] * td_sh_f1[cyCenter + k][lx];

#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
barrier();
for (int idx = tid; idx < hN; idx += 256)
{
    int ty = idx / 16;
    int tx = idx % 16;
    int c = tx + TD_RAD_FINE;
    float accTop = 0.0;
    for (int k = -TD_RAD_TOP; k <= TD_RAD_TOP; ++k)
        accTop += TD_TAP_TOP[k + TD_RAD_TOP] * td_sh_f0[ty][c + k];
    td_sh_f1[ty][tx] = accTop;
}
memoryBarrierShared();
barrier();
float topSrc = 0.0;
for (int k = -TD_RAD_TOP; k <= TD_RAD_TOP; ++k)
    topSrc += TD_TAP_TOP[k + TD_RAD_TOP] * td_sh_f1[cyCenter + k][lx];
#else
float topSrc = td_sh_f0[cyCenter][lx + TD_RAD_FINE];
#endif

if (p.x >= TD_W || p.y >= TD_H)
    return;

if (!validRect || p.x < ax0 || p.x >= ax1 || p.y < ay0 || p.y >= ay1)
{
    imageStore(bands_mh_out, p, vec4(0.0));
    return;
}

imageStore(bands_mh_out, p, vec4(gFine, topSrc - gFine, 0.0, 0.0));
)GLSL";

	// ---- PASS 1C-OPT2 (Luma Fusion 2): Fused Cur Fine + 2x2 Area Downsample + 1-Pass 2D Half-Res (L, D3) ----
	// Eliminates 2nd full-res read of curCleanTex, eliminates p1_full_mh dispatch, and fuses p1_half_h + p1_half_v into 1 pass!
	extern const char* const kPass1CurFineDown = R"GLSL(
int wgX = int(gl_WorkGroupID.x);
int wgY = int(gl_WorkGroupID.y);
int baseX = wgX * 16;
int baseY = wgY * 16;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
ivec2 p = ivec2(baseX + lx, baseY + ly);

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
int hax0 = int(round(u_hax0));
int hay0 = int(round(u_hay0));
int hax1 = int(round(u_hax1));
int hay1 = int(round(u_hay1));
bool validRect = (ax1 > ax0) && (ay1 > ay0);
bool validHalf = (hax1 > hax0) && (hay1 > hay0);
int xMin = ax0;
int xMax = max(ax0, ax1 - 1);
int yMin = ay0;
int yMax = max(ay0, ay1 - 1);

#if defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
if (!validRect || (baseX + 15 < ax0) || (baseX >= ax1) || (baseY + 15 < ay0) || (baseY >= ay1))
{
    if (lx < 8 && ly < 8)
    {
        ivec2 hp = ivec2(wgX * 8 + lx, wgY * 8 + ly);
        if (hp.x < TD_HALF_W && hp.y < TD_HALF_H)
            imageStore(half_area_out, hp, vec4(td_pack_band_l(0.0), 0.0, 0.0, 0.0));
    }
    if (p.x < TD_W && p.y < TD_H)
        imageStore(bands_mh_out, p, vec4(td_pack_band_mh(vec2(0.0)), 0.0, 0.0));
    return;
}
#endif

int tileDim = 16 + 2 * TD_RAD_FINE;
int tileN = tileDim * tileDim;
for (int idx = tid; idx < tileN; idx += 256)
{
    int ty = idx / tileDim;
    int tx = idx % tileDim;
    int gx = baseX - TD_RAD_FINE + tx;
    int gy = baseY - TD_RAD_FINE + ty;
    int sx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_W - 1);
    int sy = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_H - 1);
    float svRaw = texelFetch(src_tex, ivec2(sx, sy), 0).x;
#if defined(TD_SRC_NORM16) && TD_SRC_NORM16
    float sv = td_unpack_band_l(svRaw);
#else
    float sv = svRaw;
#endif
    if (td_is_bad(sv))
    {
#if defined(TD_RING_TRACK_NONFINITE) && TD_RING_TRACK_NONFINITE
        if (validRect && gx >= ax0 && gx < ax1 && gy >= ay0 && gy < ay1)
            imageStore(ring_nonfinite_out, ivec2(clamp(int(round(u_ring_slot)), 0, TD_RING_SLOT_MAX), 0), vec4(1.0, 0.0, 0.0, 0.0));
#endif
        float fb = (u_same_src_cur > 0.5) ? 0.0 : texelFetch(cur_fallback, ivec2(sx, sy), 0).x;
        sv = td_is_bad(fb) ? 0.0 : fb;
    }
    td_sh_f0[ty][tx] = sv;
}
memoryBarrierShared();
barrier();

if (lx < 8 && ly < 8)
{
    ivec2 hp = ivec2(wgX * 8 + lx, wgY * 8 + ly);
    if (hp.x < TD_HALF_W && hp.y < TD_HALF_H)
    {
        if (!validRect || !validHalf || hp.x < hax0 || hp.x >= hax1 || hp.y < hay0 || hp.y >= hay1)
        {
            imageStore(half_area_out, hp, vec4(td_pack_band_l(0.0), 0.0, 0.0, 0.0));
        }
        else
        {
            int bx = TD_RAD_FINE + 2 * lx;
            int by = TD_RAD_FINE + 2 * ly;
            float s00 = td_sh_f0[by][bx];
            float s10 = td_sh_f0[by][bx + 1];
            float s01 = td_sh_f0[by + 1][bx];
            float s11 = td_sh_f0[by + 1][bx + 1];
            imageStore(half_area_out, hp, vec4(td_pack_band_l((s00 + s10 + s01 + s11) / 4.0), 0.0, 0.0, 0.0));
        }
    }
}

int hN = tileDim * 16;
for (int idx = tid; idx < hN; idx += 256)
{
    int ty = idx / 16;
    int tx = idx - ty * 16;
    int c = tx + TD_RAD_FINE;
    float acc = TD_TAP_FINE[TD_RAD_FINE] * td_sh_f0[ty][c];
    for (int k = 1; k <= TD_RAD_FINE; ++k)
        acc += TD_TAP_FINE[TD_RAD_FINE + k] * (td_sh_f0[ty][c - k] + td_sh_f0[ty][c + k]);
    td_sh_f1[ty][tx] = acc;
}
memoryBarrierShared();
barrier();

int cyCenter = ly + TD_RAD_FINE;
float gFine = TD_TAP_FINE[TD_RAD_FINE] * td_sh_f1[cyCenter][lx];
for (int k = 1; k <= TD_RAD_FINE; ++k)
    gFine += TD_TAP_FINE[TD_RAD_FINE + k] * (td_sh_f1[cyCenter - k][lx] + td_sh_f1[cyCenter + k][lx]);

#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
barrier();
for (int idx = tid; idx < hN; idx += 256)
{
    int ty = idx / 16;
    int tx = idx - ty * 16;
    int c = tx + TD_RAD_FINE;
    float accTop = TD_TAP_TOP[TD_RAD_TOP] * td_sh_f0[ty][c];
    for (int k = 1; k <= TD_RAD_TOP; ++k)
        accTop += TD_TAP_TOP[TD_RAD_TOP + k] * (td_sh_f0[ty][c - k] + td_sh_f0[ty][c + k]);
    td_sh_f1[ty][tx] = accTop;
}
memoryBarrierShared();
barrier();
float topSrc = TD_TAP_TOP[TD_RAD_TOP] * td_sh_f1[cyCenter][lx];
for (int k = 1; k <= TD_RAD_TOP; ++k)
    topSrc += TD_TAP_TOP[TD_RAD_TOP + k] * (td_sh_f1[cyCenter - k][lx] + td_sh_f1[cyCenter + k][lx]);
#else
float topSrc = td_sh_f0[cyCenter][lx + TD_RAD_FINE];
#endif

if (p.x >= TD_W || p.y >= TD_H)
    return;

if (!validRect || p.x < ax0 || p.x >= ax1 || p.y < ay0 || p.y >= ay1)
{
    imageStore(bands_mh_out, p, vec4(td_pack_band_mh(vec2(0.0)), 0.0, 0.0));
    return;
}

imageStore(bands_mh_out, p, vec4(td_pack_band_mh(vec2(gFine, topSrc - gFine)), 0.0, 0.0));
)GLSL";

	// kPass1Half2D: 1-pass 2D LDS half-res Gaussian (L, D3) from half_area_in.x (9.2 KB LDS, eliminates H+V split!).
	extern const char* const kPass1Half2DHeader = R"GLSL(
shared float td_sh_h2d0[16 + 2 * TD_RAD_HLOW][16 + 2 * TD_RAD_HLOW + 1];
shared vec2 td_sh_h2d1[16 + 2 * TD_RAD_HLOW][17];
)GLSL";

	extern const char* const kPass1Half2D = R"GLSL(
int baseX = int(gl_WorkGroupID.x) * 16;
int baseY = int(gl_WorkGroupID.y) * 16;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
ivec2 hp = ivec2(baseX + lx, baseY + ly);

int hax0 = int(round(u_hax0));
int hay0 = int(round(u_hay0));
int hax1 = int(round(u_hax1));
int hay1 = int(round(u_hay1));
bool validHalf = (hax1 > hax0) && (hay1 > hay0);
int hxMin = hax0;
int hxMax = max(hax0, hax1 - 1);
int hyMin = hay0;
int hyMax = max(hay0, hay1 - 1);

#if defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
if (!validHalf || (baseX + 15 < hax0) || (baseX >= hax1) || (baseY + 15 < hay0) || (baseY >= hay1))
{
    if (hp.x < TD_HALF_W && hp.y < TD_HALF_H)
        imageStore(bands_ld3_out, hp, vec4(td_pack_band_ld3(vec2(0.0)), 0.0, 0.0));
    return;
}
#endif

int tileDim = 16 + 2 * TD_RAD_HLOW;
int tileN = tileDim * tileDim;
for (int idx = tid; idx < tileN; idx += 256)
{
    int ty = idx / tileDim;
    int tx = idx % tileDim;
    int ghx = baseX - TD_RAD_HLOW + tx;
    int ghy = baseY - TD_RAD_HLOW + ty;
    int sx = validHalf ? clamp(ghx, hxMin, hxMax) : clamp(ghx, 0, TD_HALF_W - 1);
    int sy = validHalf ? clamp(ghy, hyMin, hyMax) : clamp(ghy, 0, TD_HALF_H - 1);
    td_sh_h2d0[ty][tx] = td_unpack_band_l(texelFetch(half_area_in, ivec2(sx, sy), 0).x);
}
memoryBarrierShared();
barrier();

int hN = tileDim * 16;
for (int idx = tid; idx < hN; idx += 256)
{
    int ty = idx / 16;
    int tx = idx - ty * 16;
    int c = tx + TD_RAD_HLOW;
    float cVal = td_sh_h2d0[ty][c];
    float accBase = TD_TAP_HBASE[TD_RAD_HBASE] * cVal;
    float accLow = TD_TAP_HLOW[TD_RAD_HLOW] * cVal;
    for (int k = 1; k <= TD_RAD_HBASE; ++k)
    {
        float s = td_sh_h2d0[ty][c - k] + td_sh_h2d0[ty][c + k];
        accBase += TD_TAP_HBASE[TD_RAD_HBASE + k] * s;
        accLow += TD_TAP_HLOW[TD_RAD_HLOW + k] * s;
    }
    for (int k = TD_RAD_HBASE + 1; k <= TD_RAD_HLOW; ++k)
    {
        accLow += TD_TAP_HLOW[TD_RAD_HLOW + k] * (td_sh_h2d0[ty][c - k] + td_sh_h2d0[ty][c + k]);
    }
    td_sh_h2d1[ty][tx] = vec2(accBase, accLow);
}
memoryBarrierShared();
barrier();

if (hp.x >= TD_HALF_W || hp.y >= TD_HALF_H)
    return;

if (!validHalf || hp.x < hax0 || hp.x >= hax1 || hp.y < hay0 || hp.y >= hay1)
{
    imageStore(bands_ld3_out, hp, vec4(td_pack_band_ld3(vec2(0.0)), 0.0, 0.0));
    return;
}

int cyCenter = ly + TD_RAD_HLOW;
vec2 cV = td_sh_h2d1[cyCenter][lx];
float gBase = TD_TAP_HBASE[TD_RAD_HBASE] * cV.x;
float gLow = TD_TAP_HLOW[TD_RAD_HLOW] * cV.y;
for (int k = 1; k <= TD_RAD_HBASE; ++k)
{
    vec2 s = td_sh_h2d1[cyCenter - k][lx] + td_sh_h2d1[cyCenter + k][lx];
    gBase += TD_TAP_HBASE[TD_RAD_HBASE + k] * s.x;
    gLow += TD_TAP_HLOW[TD_RAD_HLOW + k] * s.y;
}
for (int k = TD_RAD_HBASE + 1; k <= TD_RAD_HLOW; ++k)
{
    gLow += TD_TAP_HLOW[TD_RAD_HLOW + k] * (td_sh_h2d1[cyCenter - k][lx].y + td_sh_h2d1[cyCenter + k][lx].y);
}

imageStore(bands_ld3_out, hp, vec4(td_pack_band_ld3(vec2(gBase, gBase - gLow)), 0.0, 0.0));
)GLSL";

	// ---- PASS 1C (SOTA #10 — kBandMemo Shared Current-Frame Low-Band Zero-Duplicate Reuse) ----
	// Single fused 16x16 LDS compute pass taking curCleanY + precomputed curLowBandTex (G(kSigmaBase)):
	// - Computes exact G(kSigmaFine) via 22x22 LDS -> exact M = G_fine - L and H = src - G_fine.
	// - Computes D3 = L - G(kSigmaLow) via exact Gaussian semigroup G(sqrt(6.0^2 - 2.5^2)) at half-res (7.8 KB total LDS).
	// - Reference (TD_MEMO_COMPACT == 0): writes full-res RGBA32F bands_out in 1 dispatch (replaces 2 passes).
	// - RealTime  (TD_MEMO_COMPACT == 1): writes full-res RG32F bands_mh_out + half-res RG32F bands_ld3_out in 1 dispatch (replaces 3 passes).
	extern const char* const kPass1BandFromMemoHeader = R"GLSL(
shared float td_sh_m0[16 + 2 * TD_RAD_FINE][16 + 2 * TD_RAD_FINE];
shared float td_sh_m1[16 + 2 * TD_RAD_FINE][16];
#if TD_MEMO_FULL_D3
shared float td_sh_fd0[16 + 2 * TD_RAD_FDIFF][16 + 2 * TD_RAD_FDIFF];
shared float td_sh_fd1[16 + 2 * TD_RAD_FDIFF][16];
#else
shared float td_sh_mh0[10 + 2 * TD_RAD_HDIFF][10 + 2 * TD_RAD_HDIFF];
shared float td_sh_mh1[10 + 2 * TD_RAD_HDIFF][10];
shared float td_sh_ml[10][10];
#endif
)GLSL";

	extern const char* const kPass1BandFromMemo = R"GLSL(
int wgX = int(gl_WorkGroupID.x);
int wgY = int(gl_WorkGroupID.y);
int baseX = wgX * 16;
int baseY = wgY * 16;
int hBaseX = wgX * 8;
int hBaseY = wgY * 8;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
ivec2 p = ivec2(baseX + lx, baseY + ly);

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
int hax0 = int(round(u_hax0));
int hay0 = int(round(u_hay0));
int hax1 = int(round(u_hax1));
int hay1 = int(round(u_hay1));
ivec4 halfActive = ivec4(hax0, hay0, hax1, hay1);
bool validRect = (ax1 > ax0) && (ay1 > ay0);
bool validHalf = (hax1 > hax0) && (hay1 > hay0);
int xMin = ax0;
int xMax = max(ax0, ax1 - 1);
int yMin = ay0;
int yMax = max(ay0, ay1 - 1);
int hxMin = hax0;
int hxMax = max(hax0, hax1 - 1);
int hyMin = hay0;
int hyMax = max(hay0, hay1 - 1);

// 1. Load 22x22 fine tile of curCleanY + full-res (OPUS-L1) or half-res tile of cur_low_band into LDS.
int fTileDim = 16 + 2 * TD_RAD_FINE;
int fTileN = fTileDim * fTileDim;
for (int idx = tid; idx < fTileN; idx += 256)
{
    int ty = idx / fTileDim;
    int tx = idx % fTileDim;
    int gx = baseX - TD_RAD_FINE + tx;
    int gy = baseY - TD_RAD_FINE + ty;
    int sx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_W - 1);
    int sy = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_H - 1);
    float sv = texelFetch(src_tex, ivec2(sx, sy), 0).x;
    td_sh_m0[ty][tx] = td_is_bad(sv) ? 0.0 : sv;
}

#if TD_MEMO_FULL_D3
int fdTileDim = 16 + 2 * TD_RAD_FDIFF;
int fdTileN = fdTileDim * fdTileDim;
for (int idx = tid; idx < fdTileN; idx += 256)
{
    int ty = idx / fdTileDim;
    int tx = idx % fdTileDim;
    int gx = baseX - TD_RAD_FDIFF + tx;
    int gy = baseY - TD_RAD_FDIFF + ty;
    int sx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_W - 1);
    int sy = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_H - 1);
    float lv = texelFetch(cur_low_band, ivec2(sx, sy), 0).x;
    td_sh_fd0[ty][tx] = td_is_bad(lv) ? 0.0 : lv;
}
#else
int hTileDim = 10 + 2 * TD_RAD_HDIFF;
int hTileN = hTileDim * hTileDim;
for (int idx = tid; idx < hTileN; idx += 256)
{
    int ty = idx / hTileDim;
    int tx = idx % hTileDim;
    int ghx = (hBaseX - 1) - TD_RAD_HDIFF + tx;
    int ghy = (hBaseY - 1) - TD_RAD_HDIFF + ty;
    int chx = validHalf ? clamp(ghx, hxMin, hxMax) : clamp(ghx, 0, TD_HALF_W - 1);
    int chy = validHalf ? clamp(ghy, hyMin, hyMax) : clamp(ghy, 0, TD_HALF_H - 1);
    float lv = texelFetch(cur_low_band, ivec2(chx, chy), 0).x;
    td_sh_mh0[ty][tx] = td_is_bad(lv) ? 0.0 : lv;
}
#endif
memoryBarrierShared();
barrier();

// 2. Separable horizontal convolutions in LDS (G_fine on src_tex, G_diff on cur_low_band).
int fHN = fTileDim * 16;
for (int idx = tid; idx < fHN; idx += 256)
{
    int ty = idx / 16;
    int tx = idx % 16;
    int c = tx + TD_RAD_FINE;
    float acc = 0.0;
    for (int k = -TD_RAD_FINE; k <= TD_RAD_FINE; ++k)
        acc += TD_TAP_FINE[k + TD_RAD_FINE] * td_sh_m0[ty][c + k];
    td_sh_m1[ty][tx] = acc;
}
#if TD_MEMO_FULL_D3
int fdHN = fdTileDim * 16;
for (int idx = tid; idx < fdHN; idx += 256)
{
    int ty = idx / 16;
    int tx = idx % 16;
    int c = tx + TD_RAD_FDIFF;
    float acc = 0.0;
    for (int k = -TD_RAD_FDIFF; k <= TD_RAD_FDIFF; ++k)
        acc += TD_TAP_FDIFF[k + TD_RAD_FDIFF] * td_sh_fd0[ty][c + k];
    td_sh_fd1[ty][tx] = acc;
}
memoryBarrierShared();
barrier();
#else
int hHN = hTileDim * 10;
for (int idx = tid; idx < hHN; idx += 256)
{
    int ty = idx / 10;
    int tx = idx % 10;
    int c = tx + TD_RAD_HDIFF;
    float acc = 0.0;
    for (int k = -TD_RAD_HDIFF; k <= TD_RAD_HDIFF; ++k)
        acc += TD_TAP_HDIFF[k + TD_RAD_HDIFF] * td_sh_mh0[ty][c + k];
    td_sh_mh1[ty][tx] = acc;
}
memoryBarrierShared();
barrier();

// 3. Vertical half-res G_diff -> 10x10 gLow tile in td_sh_ml.
if (tid < 100)
{
    int ty = tid / 10;
    int tx = tid % 10;
    int c = ty + TD_RAD_HDIFF;
    float gLow = 0.0;
    for (int k = -TD_RAD_HDIFF; k <= TD_RAD_HDIFF; ++k)
        gLow += TD_TAP_HDIFF[k + TD_RAD_HDIFF] * td_sh_mh1[c + k][tx];
    td_sh_ml[ty][tx] = gLow;
}
memoryBarrierShared();
barrier();
#endif

// 4. Write compact half-res (L, D3) when TD_MEMO_COMPACT == 1 (first 8x8 threads of each WG).
#if TD_MEMO_COMPACT
if (lx < 8 && ly < 8)
{
    ivec2 hp = ivec2(hBaseX + lx, hBaseY + ly);
    if (hp.x < TD_HALF_W && hp.y < TD_HALF_H)
    {
        if (!validHalf || hp.x < hax0 || hp.x >= hax1 || hp.y < hay0 || hp.y >= hay1)
        {
            imageStore(bands_ld3_out, hp, vec4(td_pack_band_ld3(vec2(0.0)), 0.0, 0.0));
        }
        else
        {
            float lH = td_sh_mh0[ly + 1 + TD_RAD_HDIFF][lx + 1 + TD_RAD_HDIFF];
            float gLowH = td_sh_ml[ly + 1][lx + 1];
            imageStore(bands_ld3_out, hp, vec4(td_pack_band_ld3(vec2(lH, lH - gLowH)), 0.0, 0.0));
        }
    }
}
#endif

int cyCenter = ly + TD_RAD_FINE;
float gFine = 0.0;
for (int k = -TD_RAD_FINE; k <= TD_RAD_FINE; ++k)
    gFine += TD_TAP_FINE[k + TD_RAD_FINE] * td_sh_m1[cyCenter + k][lx];
#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
barrier();
for (int idx = tid; idx < fHN; idx += 256)
{
    int ty = idx / 16;
    int tx = idx % 16;
    int c = tx + TD_RAD_FINE;
    float accTop = 0.0;
    for (int k = -TD_RAD_TOP; k <= TD_RAD_TOP; ++k)
        accTop += TD_TAP_TOP[k + TD_RAD_TOP] * td_sh_m0[ty][c + k];
    td_sh_m1[ty][tx] = accTop;
}
memoryBarrierShared();
barrier();
float topSrc = 0.0;
for (int k = -TD_RAD_TOP; k <= TD_RAD_TOP; ++k)
    topSrc += TD_TAP_TOP[k + TD_RAD_TOP] * td_sh_m1[cyCenter + k][lx];
#else
float topSrc = td_sh_m0[cyCenter][lx + TD_RAD_FINE];
#endif

if (p.x >= TD_W || p.y >= TD_H)
    return;

if (!validRect || p.x < ax0 || p.x >= ax1 || p.y < ay0 || p.y >= ay1)
{
#if TD_MEMO_COMPACT
    imageStore(bands_mh_out, p, vec4(td_pack_band_mh(vec2(0.0)), 0.0, 0.0));
#else
    imageStore(bands_out, p, vec4(0.0));
#endif
    return;
}

#if TD_MEMO_FULL_D3
float bL = td_sh_fd0[ly + TD_RAD_FDIFF][lx + TD_RAD_FDIFF];
#elif TD_MEMO_IS_HALF
float rawL = td_sample_half_ld3_raw(cur_low_band, p, halfActive).x;
float bL = td_is_bad(rawL) ? 0.0 : rawL;
#else
float rawL = texelFetch(cur_low_band, p, 0).x;
float bL = td_is_bad(rawL) ? 0.0 : rawL;
#endif
float bM = gFine - bL;
float bH = topSrc - gFine;

#if TD_MEMO_COMPACT
imageStore(bands_mh_out, p, vec4(td_pack_band_mh(vec2(gFine, bH)), 0.0, 0.0));
#elif TD_MEMO_FULL_D3
int fdCenter = ly + TD_RAD_FDIFF;
float gLow = 0.0;
for (int k = -TD_RAD_FDIFF; k <= TD_RAD_FDIFF; ++k)
    gLow += TD_TAP_FDIFF[k + TD_RAD_FDIFF] * td_sh_fd1[fdCenter + k][lx];
imageStore(bands_out, p, vec4(bL, bM, bH, bL - gLow));
#else
vec2 hc = (vec2(p) - vec2(0.5)) / 2.0;
vec2 hLo = vec2(float(hax0), float(hay0));
vec2 hHi = vec2(float(max(hax0, hax1 - 1)), float(max(hay0, hay1 - 1)));
vec2 hCl = clamp(hc, hLo, hHi) - vec2(float(hBaseX - 1), float(hBaseY - 1));
vec2 locCl = clamp(hCl, vec2(0.0), vec2(9.0));
ivec2 i0 = ivec2(floor(locCl));
ivec2 i1 = min(ivec2(9), i0 + ivec2(1));
vec2 f = locCl - vec2(i0);
float g00 = td_sh_ml[i0.y][i0.x];
float g10 = td_sh_ml[i0.y][i1.x];
float g01 = td_sh_ml[i1.y][i0.x];
float g11 = td_sh_ml[i1.y][i1.x];
float gLow = (g00 + (g10 - g00) * f.x) * (1.0 - f.y) + (g01 + (g11 - g01) * f.x) * f.y;
imageStore(bands_out, p, vec4(bL, bM, bH, bL - gLow));
#endif
)GLSL";

	// ---- PASS 2A (Speedup 2): Coalesced 16x16 LDS Cell-Moment Reduction + Fused Focus Guard ----
	// Dispatch: TD_CW x TD_CH workgroups of 16x16 (1 WG per cell).
	// Reads curBands, refBands[0..K-1], packed ref_flags (R16), motion_gate, cell_prior ONCE per pixel.
	// Outputs: cell_focus (cw x ch RGBA32F: focusFlags[bit0=focusChange, bit1=isDefocused], cellOwnGrainVar, spatialDetailRms, isFace),
	//          warp_diag  (cw x ch RG32F: borderBilinCount, warpBadRefMask),
	//          cell_stats (3*cw x 3*ch RGBA32F: per band b, row0=(n,mu0,mu1,mu2), row1=(S00,S01,S02,S11), row2=(S12,S22,0,0)).
	// Shared band-fetch helpers used by Pass 1-ANC (td_v2_p1_anchor_heldout) and Pass 2A (td_v2_p2a_cell_stats).
	extern const char* const kBandFetchHelpers = R"GLSL(
vec4 td_fetch_cur_band(ivec2 p, ivec4 halfActive)
{
#if TD_COMPACT_BANDS
    vec2 mh = td_unpack_band_mh(texelFetch(cur_bands_mh, p, 0).xy);
    vec2 ld3 = td_sample_half_ld3(cur_bands_ld3, p, halfActive);
    return vec4(ld3.x, mh.x - ld3.x, mh.y, ld3.y);
#else
    return texelFetch(cur_bands, p, 0);
#endif
}

vec4 td_fetch_ref_band(int k, ivec2 p, ivec4 halfActive)
{
#if TD_COMPACT_BANDS
    vec2 mh = vec2(0.0);
    vec2 ld3 = vec2(0.0);
    if (k == 0) { mh = td_unpack_band_mh(texelFetch(ref_bands_mh_0, p, 0).xy); ld3 = td_sample_half_ld3(ref_bands_ld3_0, p, halfActive); }
    else if (k == 1) { mh = td_unpack_band_mh(texelFetch(ref_bands_mh_1, p, 0).xy); ld3 = td_sample_half_ld3(ref_bands_ld3_1, p, halfActive); }
    else { mh = td_unpack_band_mh(texelFetch(ref_bands_mh_2, p, 0).xy); ld3 = td_sample_half_ld3(ref_bands_ld3_2, p, halfActive); }
    return vec4(ld3.x, mh.x - ld3.x, mh.y, ld3.y);
#else
    if (k == 0) return texelFetch(ref_bands_0, p, 0);
    if (k == 1) return texelFetch(ref_bands_1, p, 0);
    return texelFetch(ref_bands_2, p, 0);
#endif
}

float td_band_comp(vec4 v, int b)
{
    if (b == 0) return v.x;
    if (b == 1) return v.y;
    return v.z;
}
)GLSL";

	// Carbon LOW-2: Stride-65 padding (30 * 65 = 1950 floats, +120 B LDS) eliminates 24-way/32-way LDS bank conflicts!
	extern const char* const kPass2CellStatsHeader = R"GLSL(
shared float td_p2a_sh[1950];
shared uint td_p2a_m[64];
shared float td_p2a_meta[4];

void td_welford_add(inout float n, inout vec3 mu, inout vec4 sA, inout vec2 sB, vec3 x)
{
    float nNew = n + 1.0;
    float invN = 1.0 / nNew;
    vec3 d = x - mu;
    float w = n * invN;
    mu += d * invN;
    vec3 dw = d * w;
#if defined(TD_REF_K) && (TD_REF_K == 1)
    sA.x += d.x * dw.x;
#elif defined(TD_REF_K) && (TD_REF_K == 2)
    sA.xy += vec2(d.x * dw.x, d.x * dw.y);
    sA.w += d.y * dw.y;
#else
    sA += vec4(d.x * dw.x, d.x * dw.y, d.x * dw.z, d.y * dw.y);
    sB += vec2(d.y * dw.z, d.z * dw.z);
#endif
    n = nNew;
}

void td_cp_merge(inout float nA, inout vec3 muA, inout vec4 sAA, inout vec2 sBA,
                 float nB, vec3 muB, vec4 sAB, vec2 sBB)
{
    if (nB <= 0.5) return;
    if (nA <= 0.5)
    {
        nA = nB; muA = muB; sAA = sAB; sBA = sBB;
        return;
    }
    float nNew = nA + nB;
    float invNew = 1.0 / nNew;
    vec3 d = muB - muA;
    float w = (nA * nB) * invNew;
    muA += d * (nB * invNew);
#if defined(TD_REF_K) && (TD_REF_K == 1)
    sAA.x += sAB.x + (d.x * d.x) * w;
#elif defined(TD_REF_K) && (TD_REF_K == 2)
    sAA.xy += sAB.xy + vec2(d.x * d.x, d.x * d.y) * w;
    sAA.w += sAB.w + (d.y * d.y) * w;
#else
    sAA += sAB + vec4(d.x * d.x, d.x * d.y, d.x * d.z, d.y * d.y) * w;
    sBA += sBB + vec2(d.y * d.z, d.z * d.z) * w;
#endif
    nA = nNew;
}

#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
vec2 td_p2a_ld3_lds_eval(int bL, int i00, int i10, int i01, int i11, vec2 f)
{
    int bD = 400 + bL;
    float lTop = td_p2a_sh[bL + i00] + (td_p2a_sh[bL + i10] - td_p2a_sh[bL + i00]) * f.x;
    float lBot = td_p2a_sh[bL + i01] + (td_p2a_sh[bL + i11] - td_p2a_sh[bL + i01]) * f.x;
    float dTop = td_p2a_sh[bD + i00] + (td_p2a_sh[bD + i10] - td_p2a_sh[bD + i00]) * f.x;
    float dBot = td_p2a_sh[bD + i01] + (td_p2a_sh[bD + i11] - td_p2a_sh[bD + i01]) * f.x;
    return vec2(lTop + (lBot - lTop) * f.y, dTop + (dBot - dTop) * f.y);
}
#endif
)GLSL";

	// Split into Part1 + Part2 to stay well below MSVC's 16,380-byte raw string literal limit (C2026).
	// Dispatch: TD_CW x TD_CH workgroups of 16x4 (64 threads/cell, 16-wide coalesced loads, 7.8 KB LDS, zero local arrays!).
	extern const char* const kPass2CellStatsPart1 = R"GLSL(
ivec2 cell = ivec2(gl_WorkGroupID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;

int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;

int K = int(round(u_k));
int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
ivec4 halfActive = ivec4(int(round(u_hax0)), int(round(u_hay0)), int(round(u_hax1)), int(round(u_hay1)));
ivec2 hLo = halfActive.xy;
ivec2 hHi = max(halfActive.xy, halfActive.zw - ivec2(1));
ivec2 hBase = ivec2(cell.x * 8 - 1, cell.y * 8 - 1);

int x0 = max(ax0, cell.x * TD_CELL_PX);
int y0 = max(ay0, cell.y * TD_CELL_PX);
int x1 = min(ax1, (cell.x + 1) * TD_CELL_PX);
int y1 = min(ay1, (cell.y + 1) * TD_CELL_PX);

int ancIdx = int(round(u_anchor_ref_idx));
bool cellAncBarred = (u_has_cell_drift > 0.5) && (ancIdx >= 0) && (texelFetch(cell_drift, cell, 0).y > 0.5);
bool rtLmOnly = (u_realtime_lm_only > 0.5);
int cellGateMaskL = 0;
int cellGateMaskMH = 0;
int cellGateMaskH = 0;
if (K > 0 && !(0 == ancIdx && cellAncBarred)) { vec4 mg = texelFetch(motion_gate, ivec2(cell.x, cell.y), 0); if (mg.x > 0.0) cellGateMaskL |= 1; if (mg.y > 0.0) cellGateMaskMH |= 1; if (!rtLmOnly && mg.w > 0.0) cellGateMaskH |= 1; }
if (K > 1 && !(1 == ancIdx && cellAncBarred)) { vec4 mg = texelFetch(motion_gate, ivec2(TD_CW + cell.x, cell.y), 0); if (mg.x > 0.0) cellGateMaskL |= 2; if (mg.y > 0.0) cellGateMaskMH |= 2; if (!rtLmOnly && mg.w > 0.0) cellGateMaskH |= 2; }
if (K > 2 && !(2 == ancIdx && cellAncBarred)) { vec4 mg = texelFetch(motion_gate, ivec2(2 * TD_CW + cell.x, cell.y), 0); if (mg.x > 0.0) cellGateMaskL |= 4; if (mg.y > 0.0) cellGateMaskMH |= 4; if (!rtLmOnly && mg.w > 0.0) cellGateMaskH |= 4; }
int cellAnyMask = cellGateMaskL | cellGateMaskMH | cellGateMaskH;

// Pass 3A Phase A zero-loss cell early-out (BLOCKER-C FXC cs_5_0 X3663 safe!):
// ONLY pure-uniform `earlyBar` (gl_WorkGroupID + cbuffer only) returns early before barrier().
// PROD-9.3 (C22): `earlyFace` skips ONLY reference fetches (keeping current-frame stats for td.maps F4/F6),
// and gate-rejected cells still compute focus-change & F4/F6 diagnostics matching CPU 1:1.
bool phaseASkipCell = false;
#if defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
{
    bool earlyBar = (x0 >= x1) || (y0 >= y1);
    if (earlyBar)
    {
        if (tid == 0)
        {
            imageStore(cell_focus, cell, vec4(0.0, 0.0, 0.0, 0.0));
            imageStore(warp_diag, cell, vec4(0.0, 0.0, 0.0, 0.0));
            imageStore(cell_ref_energy, ivec2(cell.x, cell.y), vec4(0.0));
            imageStore(cell_ref_energy, ivec2(TD_CW + cell.x, cell.y), vec4(0.0, 0.0, 0.0, 1.0));
#if TD_EXPORT_FOCUS_MAP
            imageStore(luma_focus_map_out, cell, vec4(0.0, 1.0, 0.0, 0.0));
#endif
#if TD_NEED_REGION_AUX
            imageStore(cell_region_aux, ivec2(cell.x, cell.y), vec4(1.0, 0.0, 0.0, 0.0));
            imageStore(cell_region_aux, ivec2(TD_CW + cell.x, cell.y), vec4(0.0));
#endif
        }
        if (tid < 3)
        {
            int b = tid;
            imageStore(cell_stats, ivec2(b * TD_CW + cell.x, cell.y), vec4(0.0));
            imageStore(cell_stats, ivec2(b * TD_CW + cell.x, TD_CH + cell.y), vec4(0.0));
            imageStore(cell_stats, ivec2(b * TD_CW + cell.x, 2 * TD_CH + cell.y), vec4(0.0));
        }
        return;
    }
    bool earlyFace = (u_has_face_mask > 0.5) && (texelFetch(face_mask, cell, 0).x > 0.5);
    phaseASkipCell = earlyFace;
}
#endif

#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
bool ldsHalfOk = (hBase.x <= hHi.x && hBase.x + 9 >= hLo.x && hBase.y <= hHi.y && hBase.y + 9 >= hLo.y);
if (ldsHalfOk)
{
    for (int idx = tid; idx < 100; idx += 64)
    {
        int hy = idx / 10;
        int hx = idx - hy * 10;
        ivec2 hq = clamp(ivec2(hBase.x + hx, hBase.y + hy), hLo, hHi);
        vec2 cLd = td_unpack_band_ld3(texelFetch(cur_bands_ld3, hq, 0).xy);
        td_p2a_sh[idx] = cLd.x;
        td_p2a_sh[400 + idx] = cLd.y;
        if (!phaseASkipCell)
        {
            if (K > 0 && (cellAnyMask & 1) != 0) { vec2 r0 = td_unpack_band_ld3(texelFetch(ref_bands_ld3_0, hq, 0).xy); td_p2a_sh[100 + idx] = r0.x; td_p2a_sh[500 + idx] = r0.y; }
#if !defined(TD_REF_K) || (TD_REF_K > 1)
            if (K > 1 && (cellAnyMask & 2) != 0) { vec2 r1 = td_unpack_band_ld3(texelFetch(ref_bands_ld3_1, hq, 0).xy); td_p2a_sh[200 + idx] = r1.x; td_p2a_sh[600 + idx] = r1.y; }
#endif
#if !defined(TD_REF_K) || (TD_REF_K > 2)
            if (K > 2 && (cellAnyMask & 4) != 0) { vec2 r2 = td_unpack_band_ld3(texelFetch(ref_bands_ld3_2, hq, 0).xy); td_p2a_sh[300 + idx] = r2.x; td_p2a_sh[700 + idx] = r2.y; }
#endif
        }
    }
}
memoryBarrierShared();
barrier();
#endif

float curM2 = 0.0, curD3_2 = 0.0, curH2 = 0.0, curOg2 = 0.0;
float activeCnt = 0.0, borderCnt = 0.0;
float muY = 0.0, sY = 0.0;
uint badMask = 0u;
bool hasCleanSplit = (u_has_clean_split > 0.5);
bool sameCleanRec = (u_same_clean_rec > 0.5);
float refM2_0 = 0.0, refM2_1 = 0.0, refM2_2 = 0.0;
float refD3_0 = 0.0, refD3_1 = 0.0, refD3_2 = 0.0;
float refH2_0 = 0.0, refH2_1 = 0.0, refH2_2 = 0.0;

float n0 = 0.0, n1 = 0.0, n2 = 0.0;
vec3 mu0 = vec3(0.0), mu1 = vec3(0.0), mu2 = vec3(0.0);
vec4 sA0 = vec4(0.0), sA1 = vec4(0.0), sA2 = vec4(0.0);
vec2 sB0 = vec2(0.0), sB1 = vec2(0.0), sB2 = vec2(0.0);

for (int oy = ly; oy < TD_CELL_PX; oy += 4)
{
    int py = cell.y * TD_CELL_PX + oy;
    if (py < y0 || py >= y1) continue;
    for (int ox = lx; ox < TD_CELL_PX; ox += 16)
    {
#if defined(TD_CHECKERBOARD_STATS) && TD_CHECKERBOARD_STATS
        if (((ox ^ oy) & 1) != 0) continue;
#endif
        int px = cell.x * TD_CELL_PX + ox;
        if (px < x0 || px >= x1) continue;

        ivec2 p = ivec2(px, py);
#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
        int ldI00 = 0, ldI10 = 0, ldI01 = 0, ldI11 = 0;
        vec2 ldF = vec2(0.0);
        if (ldsHalfOk)
        {
            vec2 hc = clamp((vec2(p) - vec2(0.5)) * 0.5, vec2(hLo), vec2(hHi));
            ivec2 hi0 = ivec2(floor(hc));
            ivec2 hi1 = min(hHi, hi0 + ivec2(1));
            int rx0 = hi0.x - hBase.x; int rx1 = hi1.x - hBase.x;
            int ry0 = hi0.y - hBase.y; int ry1 = hi1.y - hBase.y;
            ldF = hc - vec2(hi0);
            ldI00 = ry0 * 10 + rx0; ldI10 = ry0 * 10 + rx1;
            ldI01 = ry1 * 10 + rx0; ldI11 = ry1 * 10 + rx1;
        }
        vec2 cMh = td_unpack_band_mh(texelFetch(cur_bands_mh, p, 0).xy);
        vec2 cLd3 = ldsHalfOk ? td_p2a_ld3_lds_eval(0, ldI00, ldI10, ldI01, ldI11, ldF)
                              : td_sample_half_ld3(cur_bands_ld3, p, halfActive);
        vec4 cb = vec4(cLd3.x, cMh.x - cLd3.x, cMh.y, cLd3.y);
#else
        vec4 cb = td_fetch_cur_band(p, halfActive);
#endif
        activeCnt += 1.0;
#if TD_NEED_LUMA_STATS
        {
            float cleanYVal = cb.x + cb.y + cb.z;
            float dY = cleanYVal - muY;
            muY += dY / activeCnt;
            sY += dY * (cleanYVal - muY);
        }
#endif
        curM2 += cb.y * cb.y;
        curD3_2 += cb.w * cb.w;
        curH2 += cb.z * cb.z;
        {
            float rv = texelFetch(rec_y, p, 0).x;
            float cv = sameCleanRec ? rv : texelFetch(cur_clean, p, 0).x;
            if (td_is_bad(rv) || td_is_bad(cv))
                badMask |= 32u;
            else if (hasCleanSplit && !sameCleanRec)
            {
                float og = rv - cv;
                curOg2 += og * og;
            }
        }
        if (phaseASkipCell) continue; // PROD-9.3 (C22): face cell keeps current-frame F4/F6 stats only

        uint packedFl = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
        if ((packedFl & 512u) != 0u) badMask |= 16u;
        int refValidMask = 0;
        vec4 rb0 = vec4(0.0), rb1 = vec4(0.0), rb2 = vec4(0.0);
        if (K > 0)
        {
            int fl = td_unpack_ref_flags(packedFl, 0);
            if ((fl & 2) != 0) borderCnt += 1.0;
            if ((fl & 4) != 0) badMask |= 1u;
            if ((cellAnyMask & 1) != 0)
            {
                if ((fl & 1) != 0) refValidMask |= 1;
#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
                vec2 rMh = td_unpack_band_mh(texelFetch(ref_bands_mh_0, p, 0).xy);
                vec2 rLd = ldsHalfOk ? td_p2a_ld3_lds_eval(100, ldI00, ldI10, ldI01, ldI11, ldF) : td_sample_half_ld3(ref_bands_ld3_0, p, halfActive);
                rb0 = vec4(rLd.x, rMh.x - rLd.x, rMh.y, rLd.y);
#else
                rb0 = td_fetch_ref_band(0, p, halfActive);
#endif
                refM2_0 += rb0.y * rb0.y; refD3_0 += rb0.w * rb0.w; refH2_0 += rb0.z * rb0.z;
            }
        }
#if !defined(TD_REF_K) || (TD_REF_K > 1)
        if (K > 1)
        {
            int fl = td_unpack_ref_flags(packedFl, 1);
            if ((fl & 2) != 0) borderCnt += 1.0;
            if ((fl & 4) != 0) badMask |= 2u;
            if ((cellAnyMask & 2) != 0)
            {
                if ((fl & 1) != 0) refValidMask |= 2;
#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
                vec2 rMh = td_unpack_band_mh(texelFetch(ref_bands_mh_1, p, 0).xy);
                vec2 rLd = ldsHalfOk ? td_p2a_ld3_lds_eval(200, ldI00, ldI10, ldI01, ldI11, ldF) : td_sample_half_ld3(ref_bands_ld3_1, p, halfActive);
                rb1 = vec4(rLd.x, rMh.x - rLd.x, rMh.y, rLd.y);
#else
                rb1 = td_fetch_ref_band(1, p, halfActive);
#endif
                refM2_1 += rb1.y * rb1.y; refD3_1 += rb1.w * rb1.w; refH2_1 += rb1.z * rb1.z;
            }
        }
#endif
#if !defined(TD_REF_K) || (TD_REF_K > 2)
        if (K > 2)
        {
            int fl = td_unpack_ref_flags(packedFl, 2);
            if ((fl & 2) != 0) borderCnt += 1.0;
            if ((fl & 4) != 0) badMask |= 4u;
            if ((cellAnyMask & 4) != 0)
            {
                if ((fl & 1) != 0) refValidMask |= 4;
#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
                vec2 rMh = td_unpack_band_mh(texelFetch(ref_bands_mh_2, p, 0).xy);
                vec2 rLd = ldsHalfOk ? td_p2a_ld3_lds_eval(300, ldI00, ldI10, ldI01, ldI11, ldF) : td_sample_half_ld3(ref_bands_ld3_2, p, halfActive);
                rb2 = vec4(rLd.x, rMh.x - rLd.x, rMh.y, rLd.y);
#else
                rb2 = td_fetch_ref_band(2, p, halfActive);
#endif
                refM2_2 += rb2.y * rb2.y; refD3_2 += rb2.w * rb2.w; refH2_2 += rb2.z * rb2.z;
            }
        }
#endif

        if (cellGateMaskL != 0 && (refValidMask & cellGateMaskL) == cellGateMaskL)
        {
            vec3 d = vec3(0.0); bool ok = true;
            if ((cellGateMaskL & 1) != 0) { float v = cb.x - rb0.x; if (td_is_bad(v)) ok = false; else d.x = v; }
#if !defined(TD_REF_K) || (TD_REF_K > 1)
            if (ok && (cellGateMaskL & 2) != 0) { float v = cb.x - rb1.x; if (td_is_bad(v)) ok = false; else d.y = v; }
#endif
#if !defined(TD_REF_K) || (TD_REF_K > 2)
            if (ok && (cellGateMaskL & 4) != 0) { float v = cb.x - rb2.x; if (td_is_bad(v)) ok = false; else d.z = v; }
#endif
            if (ok) td_welford_add(n0, mu0, sA0, sB0, d);
        }
        if (cellGateMaskMH != 0 && (refValidMask & cellGateMaskMH) == cellGateMaskMH)
        {
            vec3 dM = vec3(0.0); bool okM = true;
            if ((cellGateMaskMH & 1) != 0) { float v = cb.y - rb0.y; if (td_is_bad(v)) okM = false; else dM.x = v; }
#if !defined(TD_REF_K) || (TD_REF_K > 1)
            if (okM && (cellGateMaskMH & 2) != 0) { float v = cb.y - rb1.y; if (td_is_bad(v)) okM = false; else dM.y = v; }
#endif
#if !defined(TD_REF_K) || (TD_REF_K > 2)
            if (okM && (cellGateMaskMH & 4) != 0) { float v = cb.y - rb2.y; if (td_is_bad(v)) okM = false; else dM.z = v; }
#endif
            if (okM) td_welford_add(n1, mu1, sA1, sB1, dM);
        }
        if (!rtLmOnly && cellGateMaskH != 0 && (refValidMask & cellGateMaskH) == cellGateMaskH)
        {
            vec3 dH = vec3(0.0); bool okH = true;
            if ((cellGateMaskH & 1) != 0) { float v = cb.z - rb0.z; if (td_is_bad(v)) okH = false; else dH.x = v; }
#if !defined(TD_REF_K) || (TD_REF_K > 1)
            if (okH && (cellGateMaskH & 2) != 0) { float v = cb.z - rb1.z; if (td_is_bad(v)) okH = false; else dH.y = v; }
#endif
#if !defined(TD_REF_K) || (TD_REF_K > 2)
            if (okH && (cellGateMaskH & 4) != 0) { float v = cb.z - rb2.z; if (td_is_bad(v)) okH = false; else dH.z = v; }
#endif
            if (okH) td_welford_add(n2, mu2, sA2, sB2, dH);
        }
    }
}
)GLSL";

	extern const char* const kPass2CellStatsPart2a = R"GLSL(
#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
memoryBarrierShared();
barrier();
#endif

// Phase 2: 30-thread parallel reduction of ALL 15 diag/focus/refH2 sums (1 reduction barrier; stride-65 bank-conflict-free!).
td_p2a_sh[0 * 65 + tid] = curM2;
td_p2a_sh[1 * 65 + tid] = curD3_2;
td_p2a_sh[2 * 65 + tid] = curH2;
td_p2a_sh[3 * 65 + tid] = activeCnt;
td_p2a_sh[4 * 65 + tid] = refM2_0;
td_p2a_sh[5 * 65 + tid] = refD3_0;
td_p2a_sh[6 * 65 + tid] = refM2_1;
td_p2a_sh[7 * 65 + tid] = refD3_1;
td_p2a_sh[8 * 65 + tid] = refM2_2;
td_p2a_sh[9 * 65 + tid] = refD3_2;
td_p2a_sh[10 * 65 + tid] = borderCnt;
td_p2a_sh[11 * 65 + tid] = curOg2;
td_p2a_sh[12 * 65 + tid] = refH2_0;
td_p2a_sh[13 * 65 + tid] = refH2_1;
td_p2a_sh[14 * 65 + tid] = refH2_2;
#if TD_NEED_LUMA_STATS
td_p2a_sh[15 * 65 + tid] = activeCnt;
td_p2a_sh[16 * 65 + tid] = muY;
td_p2a_sh[17 * 65 + tid] = sY;
#endif
td_p2a_m[tid] = badMask;
memoryBarrierShared();
barrier();

if (tid < 30)
{
    int s = tid % 15;
    int halfIdx = tid / 15;
    int bo = s * 65 + halfIdx * 32;
    float acc = 0.0;
    for (int i = 0; i < 32; ++i)
        acc += td_p2a_sh[bo + i];
    td_p2a_sh[bo] = acc;
}
else if (tid < 32)
{
    int bo = (tid - 30) * 32;
    uint ma = 0u;
    for (int i = 0; i < 32; ++i) ma |= td_p2a_m[bo + i];
    td_p2a_m[bo] = ma;
}
#if TD_NEED_LUMA_STATS
else if (tid < 40)
{
    int g = tid - 32;
    int go = g * 8;
    float rNY = 0.0, rMuY = 0.0, rSY = 0.0;
    for (int i = 0; i < 8; ++i)
    {
        float nb = td_p2a_sh[15 * 65 + go + i];
        if (nb > 0.5)
        {
            float mb = td_p2a_sh[16 * 65 + go + i];
            float sb = td_p2a_sh[17 * 65 + go + i];
            if (rNY <= 0.5) { rNY = nb; rMuY = mb; rSY = sb; }
            else { float nn = rNY + nb; float d = mb - rMuY; rMuY += d * (nb / nn); rSY += sb + d * d * (rNY * nb / nn); rNY = nn; }
        }
    }
    td_p2a_sh[15 * 65 + go] = rNY;
    td_p2a_sh[16 * 65 + go] = rMuY;
    td_p2a_sh[17 * 65 + go] = rSY;
}
#endif
memoryBarrierShared();
barrier();

if (tid == 0)
{
    float t0  = td_p2a_sh[0 * 65]  + td_p2a_sh[0 * 65 + 32];
    float t1  = td_p2a_sh[1 * 65]  + td_p2a_sh[1 * 65 + 32];
    float t2  = td_p2a_sh[2 * 65]  + td_p2a_sh[2 * 65 + 32];
    float t3  = td_p2a_sh[3 * 65]  + td_p2a_sh[3 * 65 + 32];
    float t4  = td_p2a_sh[4 * 65]  + td_p2a_sh[4 * 65 + 32];
    float t5  = td_p2a_sh[5 * 65]  + td_p2a_sh[5 * 65 + 32];
    float t6  = td_p2a_sh[6 * 65]  + td_p2a_sh[6 * 65 + 32];
    float t7  = td_p2a_sh[7 * 65]  + td_p2a_sh[7 * 65 + 32];
    float t8  = td_p2a_sh[8 * 65]  + td_p2a_sh[8 * 65 + 32];
    float t9  = td_p2a_sh[9 * 65]  + td_p2a_sh[9 * 65 + 32];
    float t10 = td_p2a_sh[10 * 65] + td_p2a_sh[10 * 65 + 32];
    float t11 = td_p2a_sh[11 * 65] + td_p2a_sh[11 * 65 + 32];
    float t12 = td_p2a_sh[12 * 65] + td_p2a_sh[12 * 65 + 32];
    float t13 = td_p2a_sh[13 * 65] + td_p2a_sh[13 * 65 + 32];
    float t14 = td_p2a_sh[14 * 65] + td_p2a_sh[14 * 65 + 32];
    uint totBadMask = td_p2a_m[0] | td_p2a_m[32];

    float cellMeanCleanY = 0.0;
    float cellStdCleanY = 0.0;
#if TD_NEED_LUMA_STATS
    {
        float tNY = 0.0, tMuY = 0.0, tSY = 0.0;
        for (int g = 0; g < 8; ++g)
        {
            int go = g * 8;
            float nb = td_p2a_sh[15 * 65 + go];
            if (nb > 0.5)
            {
                float mb = td_p2a_sh[16 * 65 + go];
                float sb = td_p2a_sh[17 * 65 + go];
                if (tNY <= 0.5) { tNY = nb; tMuY = mb; tSY = sb; }
                else { float nn = tNY + nb; float d = mb - tMuY; tMuY += d * (nb / nn); tSY += sb + d * d * (tNY * nb / nn); tNY = nn; }
            }
        }
        cellMeanCleanY = tMuY;
        cellStdCleanY = (tNY > 0.5) ? sqrt(max(0.0, tSY / tNY)) : 0.0;
    }
#endif

    float totAct = t3;
    float cellOwnGrainVar = (hasCleanSplit && totAct > 0.5) ? (t11 / totAct) : 0.0;
    float curEnergy = 0.0, cM2 = 0.0, curF = 1.0, spatialDetailRms = 0.0;
    if (totAct > 0.5)
    {
        float invC = 1.0 / totAct;
        cM2 = t0 * invC;
        float cM3 = t1 * invC;
        curEnergy = cM2 + cM3;
        curF = (curEnergy > TD_NUM_FLOOR) ? (cM2 / (curEnergy + TD_NUM_FLOOR)) : 1.0;
        spatialDetailRms = sqrt(max(0.0, t2 * invC));
    }

    vec4 priorT = texelFetch(cell_prior, cell, 0);
    float rawSc = (u_cell_prior_has_step_scale > 0.5) ? priorT.z : 1.0;
    float cellScale = (!td_is_bad(rawSc) && rawSc > 0.0) ? clamp(rawSc, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX) : 1.0;
    float cellStepScaleSq = cellScale * cellScale;
    float cellStepNoiseVar = max(0.0, u_step_noise_var) * cellStepScaleSq;
    float cellStructureFloor = u_structure_floor * cellStepScaleSq;
    float quantMidRmsBound = TD_PIXEL_BOUND_SIGMA * sqrt(cellStepNoiseVar) * TD_HM_PEAK;

    float cM3Val = max(0.0, curEnergy - cM2);
    float cleanM2 = max(0.0, cM2 - cellStepNoiseVar * TD_GAIN_MID);
    float cleanM3 = max(0.0, cM3Val - cellStepNoiseVar * TD_GAIN_D3);
    float curFDebiased = (cleanM2 + cleanM3 > TD_NUM_FLOOR) ? (cleanM2 / (cleanM2 + cleanM3 + TD_NUM_FLOOR)) : curF;
    bool opticalDefoc = (curEnergy > cellStructureFloor && curFDebiased <= TD_F_DEFOCUS);

    int expFocusBits = int(round(priorT.y));
    bool explicitFocusChange = ((expFocusBits & 1) != 0);
    bool focusChange = explicitFocusChange;
    float rFDeb0 = 1.0, rFDeb1 = 1.0, rFDeb2 = 1.0;
    float rE0 = 0.0, rE1 = 0.0, rE2 = 0.0;
    float rM2_0 = 0.0, rM2_1 = 0.0, rM2_2 = 0.0;
    float rH2_0 = 0.0, rH2_1 = 0.0, rH2_2 = 0.0;
    if (totAct > 0.5 && K > 0)
    {
        float invC = 1.0 / totAct;
        rH2_0 = (K > 0) ? (t12 * invC) : 0.0;
        rH2_1 = (K > 1) ? (t13 * invC) : 0.0;
        rH2_2 = (K > 2) ? (t14 * invC) : 0.0;
        for (int k = 0; k < K; ++k)
        {
            if ((cellAnyMask & (1 << k)) == 0)
                continue;
            float rM2 = ((k == 0) ? t4 : ((k == 1) ? t6 : t8)) * invC;
            float rM3 = ((k == 0) ? t5 : ((k == 1) ? t7 : t9)) * invC;
            float rEnergy = rM2 + rM3;
            float rF = (rEnergy > TD_NUM_FLOOR) ? (rM2 / (rEnergy + TD_NUM_FLOOR)) : 1.0;
            float mgZk = texelFetch(motion_gate, ivec2(k * TD_CW + cell.x, cell.y), 0).z;
            float betaMk = (mgZk >= 0.0 && mgZk <= 0.45) ? clamp(1.0 - (mgZk / 0.45), 0.05, 1.0) : 1.0;
            float cleanRefM2Raw = max(0.0, rM2 - TD_BASE_QUANT_VAR * TD_GAIN_MID * betaMk);
            float cleanRefM2Deb = cleanRefM2Raw / max(0.05, betaMk);
            float cleanRefM3 = max(0.0, rM3 - TD_BASE_QUANT_VAR * TD_GAIN_D3);
            float refFDebiasedRaw = (cleanRefM2Raw + cleanRefM3 > TD_NUM_FLOOR) ? (cleanRefM2Raw / (cleanRefM2Raw + cleanRefM3 + TD_NUM_FLOOR)) : rF;
            float refFDebiased = (cleanRefM2Deb + cleanRefM3 > TD_NUM_FLOOR) ? (cleanRefM2Deb / (cleanRefM2Deb + cleanRefM3 + TD_NUM_FLOOR)) : rF;
            float rM2Deb = TD_BASE_QUANT_VAR * TD_GAIN_MID + cleanRefM2Deb;
            float rEDeb = rM2Deb + rM3;
            if (k == 0) { rFDeb0 = refFDebiased; rE0 = rEDeb; rM2_0 = rM2Deb; }
            else if (k == 1) { rFDeb1 = refFDebiased; rE1 = rEDeb; rM2_1 = rM2Deb; }
            else { rFDeb2 = refFDebiased; rE2 = rEDeb; rM2_2 = rM2Deb; }
            if (!focusChange && rEnergy > cellStructureFloor && cM2 < rM2 && curFDebiased < TD_F_SHARP &&
                (refFDebiasedRaw - curFDebiased) > TD_F_SHIFT_DELTA &&
                (sqrt(rM2) - sqrt(cM2)) > quantMidRmsBound)
            {
                focusChange = true;
            }
        }
    }

    bool isDefocused = ((expFocusBits & 2) != 0);
    bool isFace = (u_has_face_mask > 0.5) && (texelFetch(face_mask, cell, 0).x > 0.5);
    float focusFlags = (focusChange ? 1.0 : 0.0) + (isDefocused ? 2.0 : 0.0) +
                       (explicitFocusChange ? 4.0 : 0.0) + (opticalDefoc ? 8.0 : 0.0);
    float effNoiseV = max(TD_BASE_QUANT_VAR, (u_a2_valid > 0.5) ? max(0.0, u_a2_total_var) : 0.0);
    float regStructFloor = 2.0 * (TD_GAIN_MID + TD_GAIN_D3) * effNoiseV * cellStepScaleSq;
    float rawCurF = td_smoothstep_c1(TD_F_DEFOCUS, TD_F_SHARP, curFDebiased);
    float curMidRms = sqrt(max(0.0, cM2));
    float bokehFocusConf = 1.0;
)GLSL";

	extern const char* const kPass2CellStatsPart2b = R"GLSL(
#if TD_NEED_REGION_AUX
    // H1/H3/L1/M1 + Pass 4 quantMidRmsBound: Pre-evaluate P11 focus descriptors & active/EB masks once in Pass 2A.
    vec4 extF = (u_has_region_focus > 0.5) ? texelFetch(region_focus_in, cell, 0) : vec4(-1.0);
    bool regFocusBad = (u_has_region_focus > 0.5) &&
        (td_is_bad(extF.x) || (K > 0 && td_is_bad(extF.y)) || (K > 1 && td_is_bad(extF.z)) || (K > 2 && td_is_bad(extF.w)));
    bool hasExtCurF = (!td_is_bad(extF.x) && extF.x >= 0.0);
    float regFocusConf = 1.0;
    if (hasExtCurF)
        regFocusConf = clamp(extF.x, 0.0, 1.0);
    else if (isDefocused)
        regFocusConf = 0.0;
    else
    {
        float eConf = td_smoothstep_c1(0.5 * regStructFloor, 2.0 * regStructFloor, curEnergy);
        regFocusConf = 1.0 - eConf * (1.0 - rawCurF);
    }
    bool regCurOutOfFocus = isDefocused || (!hasExtCurF && opticalDefoc) || (regFocusConf < 0.5);
    float fCurBase = hasExtCurF ? clamp(extF.x, 0.0, 1.0) : rawCurF;
    float quantProtFocus = regFocusConf;
    float regFD0 = 0.0, regFD1 = 0.0, regFD2 = 0.0;
    for (int kk = 0; kk < K; ++kk)
    {
        if ((cellAnyMask & (1 << kk)) == 0)
            continue;
        float extRk = (kk == 0) ? extF.y : ((kk == 1) ? extF.z : extF.w);
        float rEk = (kk == 0) ? rE0 : ((kk == 1) ? rE1 : rE2);
        float rFDk = (kk == 0) ? rFDeb0 : ((kk == 1) ? rFDeb1 : rFDeb2);
        float rM2k = (kk == 0) ? rM2_0 : ((kk == 1) ? rM2_1 : rM2_2);
        bool hR = (!td_is_bad(extRk) && extRk >= 0.0);
        float fdVal = 0.0;
        if (hasExtCurF && hR)
        {
            fdVal = abs(clamp(extRk, 0.0, 1.0) - fCurBase);
        }
        else
        {
            float pC = td_smoothstep_c1(0.5 * regStructFloor, 2.0 * regStructFloor, max(curEnergy, rEk));
            float fR = hR ? clamp(extRk, 0.0, 1.0) : td_smoothstep_c1(TD_F_DEFOCUS, TD_F_SHARP, rFDk);
            bool withinQ = (!hasExtCurF && !hR && quantMidRmsBound > TD_NUM_FLOOR &&
                            !isDefocused && !opticalDefoc && fR > fCurBase &&
                            (sqrt(max(0.0, rM2k)) - curMidRms) <= quantMidRmsBound);
            if (withinQ)
            {
                fdVal = 0.0;
                quantProtFocus = max(quantProtFocus, fR);
            }
            else
            {
                fdVal = pC * abs(fR - fCurBase);
            }
        }
        if (kk == 0) regFD0 = fdVal;
        else if (kk == 1) regFD1 = fdVal;
        else regFD2 = fdVal;
    }
    if (!hasExtCurF && !isDefocused && !opticalDefoc)
        regFocusConf = quantProtFocus;
    if (isDefocused || regFocusBad)
        bokehFocusConf = 0.0;
    else if (hasExtCurF)
        bokehFocusConf = td_smoothstep_c1(TD_BOKEH_FOCUS_LO, TD_BOKEH_FOCUS_HI, clamp(extF.x, 0.0, 1.0));
#if TD_FOCUS_MAP_BOKEH_GATE
    else
    {
        float eConfB = td_smoothstep_c1(0.5 * regStructFloor, 2.0 * regStructFloor, curEnergy);
        float localInFocusB = 1.0 - eConfB * (1.0 - rawCurF);
        bokehFocusConf = td_smoothstep_c1(TD_BOKEH_FOCUS_LO, TD_BOKEH_FOCUS_HI, localInFocusB);
    }
#else
    else if (u_enable_focus_standin_feed > 0.5 && opticalDefoc)
        bokehFocusConf = 0.0;
    else
        bokehFocusConf = 1.0;
#endif
    float bmd = max(0.0, u_bokeh_match_delta);
    bool bokehAllowL = (u_bokeh_mode > 0.5);
    bool bokehAllowM = (u_bokeh_mode > 1.5);
    bool vetoL = (bmd > 0.0) ? explicitFocusChange : (focusChange || (isDefocused && !bokehAllowL));
    bool vetoMH = (bmd > 0.0) ? (explicitFocusChange || (regCurOutOfFocus && !bokehAllowM)) : (focusChange || (isDefocused && !bokehAllowM));
    bool vetoH = vetoMH || rtLmOnly || (isDefocused && bokehAllowM) || (u_skip_fine_in_bokeh > 0.5 && bokehFocusConf <= TD_NUM_FLOOR);
    int effMaskL = 0, effMaskMH = 0, effMaskH = 0, ebMaskL = 0, ebMaskMH = 0, ebMaskH = 0;
    if (!isFace && !regFocusBad)
    {
        for (int kk = 0; kk < K; ++kk)
        {
            int bit = 1 << kk;
            float fdK = (kk == 0) ? regFD0 : ((kk == 1) ? regFD1 : regFD2);
            bool matchAct = (bmd <= 0.0) || (fdK < bmd);
            bool matchEb = (bmd <= 0.0) || (fdK < 0.5 * bmd);
            if (!vetoL && ((cellGateMaskL & bit) != 0) && matchAct)
            {
                effMaskL |= bit;
                if (matchEb) ebMaskL |= bit;
            }
            if (!vetoMH && ((cellGateMaskMH & bit) != 0) && matchAct)
            {
                effMaskMH |= bit;
                if (matchEb) ebMaskMH |= bit;
            }
            if (!vetoH && ((cellGateMaskH & bit) != 0) && matchAct)
            {
                effMaskH |= bit;
                if (matchEb) ebMaskH |= bit;
            }
        }
    }
    float packedMasks = float(effMaskL | (effMaskMH << 3) | (ebMaskL << 6) | (ebMaskMH << 9) | (effMaskH << 12) | (ebMaskH << 15));
    focusFlags += (regCurOutOfFocus ? 16.0 : 0.0) + (regFocusBad ? 32.0 : 0.0);
    imageStore(cell_region_aux, ivec2(cell.x, cell.y), vec4(regFocusConf, regFD0, regFD1, regFD2));
    imageStore(cell_region_aux, ivec2(TD_CW + cell.x, cell.y), vec4(packedMasks, curEnergy, 0.0, 0.0));
    td_p2a_m[1] = uint(effMaskL);
    td_p2a_m[2] = uint(effMaskMH);
    td_p2a_m[3] = uint(effMaskH);
    uint hasBorderBadBit = ((t10 > 0.5) || (totBadMask != 0u)) ? 64u : 0u;
#else
    bool hasCurExtF = false;
    bool extFocusBad = false;
    if (isDefocused)
        bokehFocusConf = 0.0;
#if TD_HAS_EXT_FOCUS
    else if (u_has_region_focus > 0.5)
    {
        float extF0 = texelFetch(region_focus_in, cell, 0).x;
        if (td_is_bad(extF0))
        {
            bokehFocusConf = 0.0;
            focusFlags += 32.0;
            hasCurExtF = true;
            extFocusBad = true;
        }
        else if (extF0 >= 0.0)
        {
            bokehFocusConf = td_smoothstep_c1(TD_BOKEH_FOCUS_LO, TD_BOKEH_FOCUS_HI, clamp(extF0, 0.0, 1.0));
            hasCurExtF = true;
        }
    }
#endif
    if (!isDefocused && !hasCurExtF)
    {
#if TD_FOCUS_MAP_BOKEH_GATE
        float eConfB = td_smoothstep_c1(0.5 * regStructFloor, 2.0 * regStructFloor, curEnergy);
        float localInFocusB = 1.0 - eConfB * (1.0 - rawCurF);
        bokehFocusConf = td_smoothstep_c1(TD_BOKEH_FOCUS_LO, TD_BOKEH_FOCUS_HI, localInFocusB);
#else
        bokehFocusConf = (u_enable_focus_standin_feed > 0.5 && opticalDefoc) ? 0.0 : 1.0;
#endif
    }
    uint hasBorderBadBit = 0u;
#endif
    bool cellNonFinP2a = (totBadMask != 0u) || (td_is_bad(priorT.x) || priorT.x < 0.0) ||
                         (u_cell_prior_has_step_scale > 0.5 && (td_is_bad(rawSc) || !(rawSc > 0.0)));
#if TD_NEED_REGION_AUX
    cellNonFinP2a = cellNonFinP2a || regFocusBad;
#else
    cellNonFinP2a = cellNonFinP2a || extFocusBad;
#endif
    for (int kkNf = 0; kkNf < K; ++kkNf)
    {
        if (texelFetch(motion_gate, ivec2(kkNf * TD_CW + cell.x, cell.y), 0).z > 0.5)
            cellNonFinP2a = true;
    }
    focusFlags += (bokehFocusConf <= TD_NUM_FLOOR) ? 64.0 : 0.0;
    focusFlags += cellNonFinP2a ? 128.0 : 0.0;
    imageStore(cell_ref_energy, ivec2(cell.x, cell.y), vec4(rM2_0, rM2_1, rM2_2, cM2));
    imageStore(cell_ref_energy, ivec2(TD_CW + cell.x, cell.y), vec4(rH2_0, rH2_1, rH2_2, bokehFocusConf));
    imageStore(cell_focus, cell, vec4(focusFlags, cellOwnGrainVar, spatialDetailRms, isFace ? 1.0 : 0.0));
#if TD_EXPORT_FOCUS_MAP
    imageStore(luma_focus_map_out, cell, vec4(focusChange ? 1.0 : 0.0, bokehFocusConf, isDefocused ? 1.0 : 0.0, cellNonFinP2a ? 1.0 : 0.0));
#endif
    uint diagMask = (totBadMask & 7u) | (isFace ? 8u : 0u) | (totBadMask & 48u);
    imageStore(warp_diag, cell, vec4(t10, float(diagMask), 0.0, 0.0));
    td_p2a_m[0] = (focusChange ? 1u : 0u) | (isFace ? 2u : 0u) | (isDefocused ? 4u : 0u) | (explicitFocusChange ? 8u : 0u) |
                  ((bokehFocusConf <= TD_NUM_FLOOR) ? 16u : 0u) | hasBorderBadBit | (cellNonFinP2a ? 128u : 0u);
    td_p2a_meta[0] = cellMeanCleanY;
    td_p2a_meta[1] = cellStdCleanY;
    td_p2a_meta[2] = cM2;
}
memoryBarrierShared();
barrier();

#if TD_NEED_REGION_AUX
// Rare border/bad-pixel exact parity guard when rack-focus veto drops a ref that also had out-of-bounds/NaN pixels.
if ((td_p2a_m[0] & 64u) != 0u)
{
    int effL = int(td_p2a_m[1]);
    int effMH = int(td_p2a_m[2]);
    int effH = int(td_p2a_m[3]);
    bool reaccL = (effL != 0) && (effL != cellGateMaskL);
    bool reaccM = (effMH != 0) && (effMH != cellGateMaskMH);
    bool reaccH = !rtLmOnly && (effH != 0) && (effH != cellGateMaskH);
    if (reaccL || reaccM || reaccH)
    {
        if (reaccL) { n0 = 0.0; mu0 = vec3(0.0); sA0 = vec4(0.0); sB0 = vec2(0.0); }
        if (reaccM) { n1 = 0.0; mu1 = vec3(0.0); sA1 = vec4(0.0); sB1 = vec2(0.0); }
        if (reaccH) { n2 = 0.0; mu2 = vec3(0.0); sA2 = vec4(0.0); sB2 = vec2(0.0); }
        for (int oy = ly; oy < TD_CELL_PX; oy += 4)
        {
            int py = cell.y * TD_CELL_PX + oy;
            if (py < y0 || py >= y1) continue;
            for (int ox = lx; ox < TD_CELL_PX; ox += 16)
            {
                int px = cell.x * TD_CELL_PX + ox;
                if (px < x0 || px >= x1) continue;
                ivec2 p = ivec2(px, py);
                uint packedFl = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
                int refValidMask = 0;
                if (K > 0 && ((td_unpack_ref_flags(packedFl, 0) & 1) != 0)) refValidMask |= 1;
                if (K > 1 && ((td_unpack_ref_flags(packedFl, 1) & 1) != 0)) refValidMask |= 2;
                if (K > 2 && ((td_unpack_ref_flags(packedFl, 2) & 1) != 0)) refValidMask |= 4;
                bool needL = reaccL && ((refValidMask & effL) == effL);
                bool needM = reaccM && ((refValidMask & effMH) == effMH);
                bool needH = reaccH && ((refValidMask & effH) == effH);
                if (!needL && !needM && !needH) continue;
                vec4 cb = td_fetch_cur_band(p, halfActive);
                int unionM = (needL ? effL : 0) | (needM ? effMH : 0) | (needH ? effH : 0);
                vec4 rb0 = ((unionM & 1) != 0) ? td_fetch_ref_band(0, p, halfActive) : vec4(0.0);
                vec4 rb1 = ((unionM & 2) != 0) ? td_fetch_ref_band(1, p, halfActive) : vec4(0.0);
                vec4 rb2 = ((unionM & 4) != 0) ? td_fetch_ref_band(2, p, halfActive) : vec4(0.0);
                if (needL)
                {
                    vec3 d = vec3(0.0); bool ok = true;
                    if ((effL & 1) != 0) { float v = cb.x - rb0.x; if (td_is_bad(v)) ok = false; else d.x = v; }
                    if (ok && (effL & 2) != 0) { float v = cb.x - rb1.x; if (td_is_bad(v)) ok = false; else d.y = v; }
                    if (ok && (effL & 4) != 0) { float v = cb.x - rb2.x; if (td_is_bad(v)) ok = false; else d.z = v; }
                    if (ok) td_welford_add(n0, mu0, sA0, sB0, d);
                }
                if (needM)
                {
                    vec3 dM = vec3(0.0); bool okM = true;
                    if ((effMH & 1) != 0) { float v = cb.y - rb0.y; if (td_is_bad(v)) okM = false; else dM.x = v; }
                    if (okM && (effMH & 2) != 0) { float v = cb.y - rb1.y; if (td_is_bad(v)) okM = false; else dM.y = v; }
                    if (okM && (effMH & 4) != 0) { float v = cb.y - rb2.y; if (td_is_bad(v)) okM = false; else dM.z = v; }
                    if (okM) td_welford_add(n1, mu1, sA1, sB1, dM);
                }
                if (needH)
                {
                    vec3 dH = vec3(0.0); bool okH = true;
                    if ((effH & 1) != 0) { float v = cb.z - rb0.z; if (td_is_bad(v)) okH = false; else dH.x = v; }
                    if (okH && (effH & 2) != 0) { float v = cb.z - rb1.z; if (td_is_bad(v)) okH = false; else dH.y = v; }
                    if (okH && (effH & 4) != 0) { float v = cb.z - rb2.z; if (td_is_bad(v)) okH = false; else dH.z = v; }
                    if (okH) td_welford_add(n2, mu2, sA2, sB2, dH);
                }
            }
        }
    }
}
#endif
)GLSL";

	extern const char* const kPass2CellStatsPart3 = R"GLSL(
// Phase 3: 24-thread warp-0 parallel 3-band Chan-Pebay reduction (2 barriers total; stride-65 bank-conflict-free!).
td_p2a_sh[0 * 65 + tid] = n0;   td_p2a_sh[1 * 65 + tid] = mu0.x; td_p2a_sh[2 * 65 + tid] = mu0.y; td_p2a_sh[3 * 65 + tid] = mu0.z;
td_p2a_sh[4 * 65 + tid] = sA0.x; td_p2a_sh[5 * 65 + tid] = sA0.y; td_p2a_sh[6 * 65 + tid] = sA0.z; td_p2a_sh[7 * 65 + tid] = sA0.w;
td_p2a_sh[8 * 65 + tid] = sB0.x; td_p2a_sh[9 * 65 + tid] = sB0.y;
td_p2a_sh[10 * 65 + tid] = n1;   td_p2a_sh[11 * 65 + tid] = mu1.x; td_p2a_sh[12 * 65 + tid] = mu1.y; td_p2a_sh[13 * 65 + tid] = mu1.z;
td_p2a_sh[14 * 65 + tid] = sA1.x; td_p2a_sh[15 * 65 + tid] = sA1.y; td_p2a_sh[16 * 65 + tid] = sA1.z; td_p2a_sh[17 * 65 + tid] = sA1.w;
td_p2a_sh[18 * 65 + tid] = sB1.x; td_p2a_sh[19 * 65 + tid] = sB1.y;
td_p2a_sh[20 * 65 + tid] = n2;   td_p2a_sh[21 * 65 + tid] = mu2.x; td_p2a_sh[22 * 65 + tid] = mu2.y; td_p2a_sh[23 * 65 + tid] = mu2.z;
td_p2a_sh[24 * 65 + tid] = sA2.x; td_p2a_sh[25 * 65 + tid] = sA2.y; td_p2a_sh[26 * 65 + tid] = sA2.z; td_p2a_sh[27 * 65 + tid] = sA2.w;
td_p2a_sh[28 * 65 + tid] = sB2.x; td_p2a_sh[29 * 65 + tid] = sB2.y;
memoryBarrierShared();
barrier();

if (tid < 24)
{
    int b = tid / 8;
    int g = tid - b * 8;
    int bs = b * 10;
    int go = g * 8;
    float rN = 0.0; vec3 rMu = vec3(0.0); vec4 rSA = vec4(0.0); vec2 rSB = vec2(0.0);
    for (int i = 0; i < 8; ++i)
    {
        int pIdx = go + i;
        td_cp_merge(rN, rMu, rSA, rSB,
            td_p2a_sh[(bs + 0) * 65 + pIdx],
            vec3(td_p2a_sh[(bs + 1) * 65 + pIdx], td_p2a_sh[(bs + 2) * 65 + pIdx], td_p2a_sh[(bs + 3) * 65 + pIdx]),
            vec4(td_p2a_sh[(bs + 4) * 65 + pIdx], td_p2a_sh[(bs + 5) * 65 + pIdx], td_p2a_sh[(bs + 6) * 65 + pIdx], td_p2a_sh[(bs + 7) * 65 + pIdx]),
            vec2(td_p2a_sh[(bs + 8) * 65 + pIdx], td_p2a_sh[(bs + 9) * 65 + pIdx]));
    }
    td_p2a_sh[(bs + 0) * 65 + go] = rN;
    td_p2a_sh[(bs + 1) * 65 + go] = rMu.x; td_p2a_sh[(bs + 2) * 65 + go] = rMu.y; td_p2a_sh[(bs + 3) * 65 + go] = rMu.z;
    td_p2a_sh[(bs + 4) * 65 + go] = rSA.x; td_p2a_sh[(bs + 5) * 65 + go] = rSA.y; td_p2a_sh[(bs + 6) * 65 + go] = rSA.z; td_p2a_sh[(bs + 7) * 65 + go] = rSA.w;
    td_p2a_sh[(bs + 8) * 65 + go] = rSB.x; td_p2a_sh[(bs + 9) * 65 + go] = rSB.y;
}
memoryBarrierShared();
barrier();

if (tid < 3)
{
    int b = tid;
    bool cellNonFinM = (td_p2a_m[0] & 128u) != 0u;
#if TD_NEED_REGION_AUX
    int effL = int(td_p2a_m[1]);
    int effMH = int(td_p2a_m[2]);
    int effH = int(td_p2a_m[3]);
    bool skipMoments = cellNonFinM || (((b == 0) ? effL : ((b == 1) ? effMH : effH)) == 0);
    float fMaskL = float(effL);
    float fMaskMH = float(effMH);
    float fMaskH = float(effH);
#else
    uint cellMaskFlags = td_p2a_m[0];
    bool cellFocusChange = (cellMaskFlags & 1u) != 0u;
    bool cellIsFace = (cellMaskFlags & 2u) != 0u;
    bool cellIsDefocused = (cellMaskFlags & 4u) != 0u;
    bool cellBokehSkipH = (cellMaskFlags & 16u) != 0u;
    bool bokehAllowL = (u_bokeh_mode > 0.5);
    bool skipHByBokeh = (u_skip_fine_in_bokeh > 0.5) && cellBokehSkipH;
    bool skipMoments = cellNonFinM || cellIsFace || cellFocusChange ||
                       (cellIsDefocused && (b >= ((u_bokeh_mode > 1.5) ? 2 : 1) || !bokehAllowL)) ||
                       ((rtLmOnly || skipHByBokeh) && b == 2);
    float fMaskL = float(cellGateMaskL);
    float fMaskMH = float(cellGateMaskMH);
    float fMaskH = (rtLmOnly || skipHByBokeh) ? 0.0 : float(cellGateMaskH);
#endif
    float cellMeanCleanY = td_p2a_meta[0];
    float cellStdCleanY = td_p2a_meta[1];
    float cellMidVar = td_p2a_meta[2];

    float tN = 0.0; vec3 tMu = vec3(0.0); vec4 tSA = vec4(0.0); vec2 tSB = vec2(0.0);
    if (!skipMoments)
    {
        int bs = b * 10;
        for (int g = 0; g < 8; ++g)
        {
            int pIdx = g * 8;
            td_cp_merge(tN, tMu, tSA, tSB,
                td_p2a_sh[(bs + 0) * 65 + pIdx],
                vec3(td_p2a_sh[(bs + 1) * 65 + pIdx], td_p2a_sh[(bs + 2) * 65 + pIdx], td_p2a_sh[(bs + 3) * 65 + pIdx]),
                vec4(td_p2a_sh[(bs + 4) * 65 + pIdx], td_p2a_sh[(bs + 5) * 65 + pIdx], td_p2a_sh[(bs + 6) * 65 + pIdx], td_p2a_sh[(bs + 7) * 65 + pIdx]),
                vec2(td_p2a_sh[(bs + 8) * 65 + pIdx], td_p2a_sh[(bs + 9) * 65 + pIdx]));
        }
    }

    if (skipMoments || tN <= 0.5)
    {
        imageStore(cell_stats, ivec2(b * TD_CW + cell.x, cell.y), vec4(0.0));
        imageStore(cell_stats, ivec2(b * TD_CW + cell.x, TD_CH + cell.y), vec4(0.0));
        imageStore(cell_stats, ivec2(b * TD_CW + cell.x, 2 * TD_CH + cell.y),
                   (b == 0) ? vec4(0.0, 0.0, cellMeanCleanY, cellStdCleanY)
                            : ((b == 1) ? vec4(0.0, 0.0, cellMidVar, fMaskMH) : vec4(0.0, 0.0, fMaskL, fMaskH)));
    }
    else
    {
        imageStore(cell_stats, ivec2(b * TD_CW + cell.x, cell.y), vec4(tN, tMu.x, tMu.y, tMu.z));
        imageStore(cell_stats, ivec2(b * TD_CW + cell.x, TD_CH + cell.y), tSA);
        imageStore(cell_stats, ivec2(b * TD_CW + cell.x, 2 * TD_CH + cell.y),
                   (b == 0) ? vec4(tSB.xy, cellMeanCleanY, cellStdCleanY)
                            : ((b == 1) ? vec4(tSB.xy, cellMidVar, fMaskMH) : vec4(tSB.xy, fMaskL, fMaskH)));
    }
}
)GLSL";

	const std::string& CachedPass2CellStatsBody()
	{
		static const std::string cached =
			std::string(kPass2CellStatsPart1) + kPass2CellStatsPart2a + kPass2CellStatsPart2b + kPass2CellStatsPart3;
		return cached;
	}

	std::string BuildPass2CellStatsBody()
	{
		return CachedPass2CellStatsBody();
	}

	// ---- PASS 2B (Speedup 2): Exact Chan-Pebay 3x3 Moment Merge + Blind A1/A2/A3 + KxK Solve + TdMaps ----
	// Dispatch: ceil(TD_CW / 8) x ceil(TD_CH / 8), group 8x8.
	// Inputs: cell_stats, cell_focus, motion_gate, cell_prior.
	// Outputs: cell_weights (3*cw x ch RGBA32F), cell_diag_c (3*cw x ch RGBA32F),
	//          td_maps (cw x 3*ch RGBA32F), cell_diag_flags (cw x ch RGBA32F).
	// Shared cancellation-free FP32 Parseval H-band / DoG warp variance transfer helper (luma P2B, chroma C2B, & QualityEvidence).
	// Factors g_t x g_t - g_f x g_f = 0.5 * (d x s + s x d) with d = g_t - g_f and s = g_t + g_f BEFORE squaring,
	// eliminating O(1) - O(1) FP32 catastrophic cancellation all the way across sigmaTop in (0.0, 1.0).
	extern const char* const kFineHpWarpGainHelpers = R"GLSL(
#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
void td_hp_band_warp_axis(float v, out float outWW, out float outUd2, out float outUs2, out float outUds, out float outDd, out float outSs, out float outDs)
{
    float f = v - floor(v);
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
    vec4 w = vec4(0.0, 1.0 - f, f, 0.0);
#else
    vec4 w = td_cubic_weights(f);
#endif
    outWW = dot(w, w);
    int rMax = max(TD_RAD_TOP, TD_RAD_FINE);
    outDd = 0.0;
    outSs = 0.0;
    outDs = 0.0;
    for (int k = -rMax; k <= rMax; ++k)
    {
        float vt = (abs(k) <= TD_RAD_TOP) ? TD_TAP_TOP[k + TD_RAD_TOP] : 0.0;
        float vf = (abs(k) <= TD_RAD_FINE) ? TD_TAP_FINE[k + TD_RAD_FINE] : 0.0;
        float dk = vt - vf;
        float sk = vt + vf;
        outDd += dk * dk;
        outSs += sk * sk;
        outDs += dk * sk;
    }
    outUd2 = 0.0;
    outUs2 = 0.0;
    outUds = 0.0;
    for (int m = -rMax - 1; m <= rMax + 2; ++m)
    {
        float ud = 0.0;
        float us = 0.0;
        for (int i = 0; i < 4; ++i)
        {
            int k = m - (i - 1);
            if (abs(k) <= rMax)
            {
                float vt = (abs(k) <= TD_RAD_TOP) ? TD_TAP_TOP[k + TD_RAD_TOP] : 0.0;
                float vf = (abs(k) <= TD_RAD_FINE) ? TD_TAP_FINE[k + TD_RAD_FINE] : 0.0;
                ud += w[i] * (vt - vf);
                us += w[i] * (vt + vf);
            }
        }
        outUd2 += ud * ud;
        outUs2 += us * us;
        outUds += ud * us;
    }
}

float td_fine_hp_warp_gain(vec2 mv)
{
    if (td_is_bad(mv.x) || td_is_bad(mv.y))
        return 1.0;
    float wwX = 0.0, ud2X = 0.0, us2X = 0.0, udsX = 0.0, ddX = 0.0, ssX = 0.0, dsX = 0.0;
    float wwY = 0.0, ud2Y = 0.0, us2Y = 0.0, udsY = 0.0, ddY = 0.0, ssY = 0.0, dsY = 0.0;
    td_hp_band_warp_axis(mv.x, wwX, ud2X, us2X, udsX, ddX, ssX, dsX);
    td_hp_band_warp_axis(mv.y, wwY, ud2Y, us2Y, udsY, ddY, ssY, dsY);
    float den = 0.5 * (ddX * ssY + dsX * dsY);
    if (!(den > 0.0))
        return clamp(wwX * wwY, 0.0, 1.0);
    float num = 0.25 * (ud2X * us2Y + 2.0 * udsX * udsY + us2X * ud2Y);
    float ratio = num / den;
    return td_is_bad(ratio) ? clamp(wwX * wwY, 0.0, 1.0) : clamp(ratio, 0.0, 1.0);
}
#else
void td_hp_warp_axis(float v, out float outWW, out float outUU, out float outWU, out float outGG, out float outG0)
{
    float f = v - floor(v);
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
    vec4 w = vec4(0.0, 1.0 - f, f, 0.0);
#else
    vec4 w = td_cubic_weights(f);
#endif
    float c0 = dot(w, w);
    float c1 = 2.0 * (w.x * w.y + w.y * w.z + w.z * w.w);
    float c2 = 2.0 * (w.x * w.z + w.y * w.w);
    float c3 = 2.0 * (w.x * w.w);
    outWW = c0;
    outGG = TD_AC_FF0;
    outG0 = TD_TAP_F0;
    outUU = c0 * TD_AC_FF0 + c1 * TD_AC_FF1 + c2 * TD_AC_FF2 + c3 * TD_AC_FF3;
    outWU = c0 * TD_TAP_F0 + c1 * TD_TAP_F1 + c2 * TD_TAP_F2 + c3 * TD_TAP_F3;
}

float td_fine_hp_warp_gain(vec2 mv)
{
    if (td_is_bad(mv.x) || td_is_bad(mv.y))
        return 1.0;
    float wwX = 0.0, uuX = 0.0, wuX = 0.0, ggX = 0.0, g0X = 0.0;
    float wwY = 0.0, uuY = 0.0, wuY = 0.0, ggY = 0.0, g0Y = 0.0;
    td_hp_warp_axis(mv.x, wwX, uuX, wuX, ggX, g0X);
    td_hp_warp_axis(mv.y, wwY, uuY, wuY, ggY, g0Y);
    float den = 1.0 - 2.0 * g0X * g0Y + ggX * ggY;
    if (!(den > TD_NUM_FLOOR))
        return clamp(wwX * wwY, 0.0, 1.0);
    float num = wwX * wwY - 2.0 * wuX * wuY + uuX * uuY;
    float ratio = num / den;
    return td_is_bad(ratio) ? clamp(wwX * wwY, 0.0, 1.0) : clamp(ratio, 0.0, 1.0);
}
#endif
)GLSL";

	// Split Pass-2B merge/solve shared header into Part1 + Part2 (< 6 KB each) so every literal stays far below MSVC's 16,380 B C2026 limit.
	extern const char* const kPass2MergeSolveHeaderPart1 = R"GLSL(
float td_band_gain(int b)
{
    if (b == 0) return TD_GAIN_LOW;
    if (b == 1) return TD_GAIN_MID;
    return TD_GAIN_FINE;
}

float td_band_origin(int b)
{
    if (b == 0) return TD_ORIGIN_LOW;
    if (b == 1) return TD_ORIGIN_MID;
    return TD_ORIGIN_FINE;
}

float td_a2_band_peak_sq(int b)
{
    return (b == 1) ? TD_A2_PEAK_MID_SQ : 1.0;
}

bool td_is_exact_copy(int k)
{
    if (k == 0) return u_exact_copy_0 > 0.5;
    if (k == 1) return u_exact_copy_1 > 0.5;
    return u_exact_copy_2 > 0.5;
}

int td_ref_role(int k)
{
    if (k == 0) return int(round(u_ref_role_0));
    if (k == 1) return int(round(u_ref_role_1));
    return int(round(u_ref_role_2));
}

int td_p2b_motion_slot(int rk)
{
    if (rk == 0) return int(round(u_ref_motion_slot_0));
    if (rk == 1) return int(round(u_ref_motion_slot_1));
    return int(round(u_ref_motion_slot_2));
}

float td_band_warp_gain(int b, vec2 mv)
{
    if (b <= 0 || td_is_bad(mv.x) || td_is_bad(mv.y))
        return 1.0;
    if (b == 2)
        return clamp(td_fine_hp_warp_gain(mv), 0.05, 1.0);
#if defined(TD_RAD_BASE)
    if (!(TD_DEN_M > TD_NUM_FLOOR))
        return 1.0;
    float fx = mv.x - floor(mv.x);
    float fy = mv.y - floor(mv.y);
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
    vec4 wx = vec4(0.0, 1.0 - fx, fx, 0.0);
    vec4 wy = vec4(0.0, 1.0 - fy, fy, 0.0);
#else
    vec4 wx = td_cubic_weights(fx);
    vec4 wy = td_cubic_weights(fy);
#endif
    float cx0 = dot(wx, wx);
    float cx1 = 2.0 * (wx.x * wx.y + wx.y * wx.z + wx.z * wx.w);
    float cx2 = 2.0 * (wx.x * wx.z + wx.y * wx.w);
    float cx3 = 2.0 * (wx.x * wx.w);
    float ufx  = cx0 * TD_AC_FF0 + cx1 * TD_AC_FF1 + cx2 * TD_AC_FF2 + cx3 * TD_AC_FF3;
    float ubx  = cx0 * TD_AC_BB0 + cx1 * TD_AC_BB1 + cx2 * TD_AC_BB2 + cx3 * TD_AC_BB3;
    float cfbx = cx0 * TD_AC_FB0 + cx1 * TD_AC_FB1 + cx2 * TD_AC_FB2 + cx3 * TD_AC_FB3;
    float cy0 = dot(wy, wy);
    float cy1 = 2.0 * (wy.x * wy.y + wy.y * wy.z + wy.z * wy.w);
    float cy2 = 2.0 * (wy.x * wy.z + wy.y * wy.w);
    float cy3 = 2.0 * (wy.x * wy.w);
    float ufy  = cy0 * TD_AC_FF0 + cy1 * TD_AC_FF1 + cy2 * TD_AC_FF2 + cy3 * TD_AC_FF3;
    float uby  = cy0 * TD_AC_BB0 + cy1 * TD_AC_BB1 + cy2 * TD_AC_BB2 + cy3 * TD_AC_BB3;
    float cfby = cy0 * TD_AC_FB0 + cy1 * TD_AC_FB1 + cy2 * TD_AC_FB2 + cy3 * TD_AC_FB3;
    float ratio = (ufx * ufy - 2.0 * cfbx * cfby + ubx * uby) / TD_DEN_M;
    return td_is_bad(ratio) ? 1.0 : clamp(ratio, 0.05, 1.0);
#else
    return clamp(td_fine_hp_warp_gain(mv), 0.05, 1.0);
#endif
}

float td_subpixel_band_atten_bias(int b, vec2 mvP, vec2 mvQ, float curBandVar, float grainBandVar)
{
    if (b <= 0 || td_is_bad(mvP.x) || td_is_bad(mvP.y) || td_is_bad(mvQ.x) || td_is_bad(mvQ.y) ||
        td_is_bad(curBandVar) || td_is_bad(grainBandVar))
        return 0.0;
    float gainP = (b == 2) ? td_fine_hp_warp_gain(mvP) : td_band_warp_gain(b, mvP);
    float gainQ = (b == 2) ? td_fine_hp_warp_gain(mvQ) : td_band_warp_gain(b, mvQ);
    float alphaP = sqrt(max(0.0, gainP));
    float alphaQ = sqrt(max(0.0, gainQ));
    float texVar = max(0.0, curBandVar - max(0.0, grainBandVar));
    float bias = (1.0 - alphaP) * (1.0 - alphaQ) * texVar;
    return (!td_is_bad(bias) && bias > 0.0) ? bias : 0.0;
}

float td_subpixel_h_atten_bias(vec2 mvP, vec2 mvQ, float curHVar, float grainHVar)
{
    return td_subpixel_band_atten_bias(2, mvP, mvQ, curHVar, grainHVar);
}
)GLSL"
	R"GLSL(
// Mirrors TdV2ReferenceEngine::findIndependentA1Partner (plan s1.1 L70, RED-BUG-6/7b):
// Canonical RefRole numbering matching TdV2Config.h: 0=PrevPeak, 1=NextPeak, 2=PrevPeak2, 3=Carry.
// Carry (role == 3) NEVER instruments another reference in A1 (shares recursive past error).
// Any reference cleared in activeMask (motionGate <= 0, drift-barred, or held-out-rejected) is strictly excluded.
int td_find_independent_a1_partner_masked(int K, int k, int activeMask)
{
    int myRole = td_ref_role(k);
    int primary = -1;
    int secondary = -1;
    for (int j = 0; j < K; ++j)
    {
        if (j == k) continue;
        if ((activeMask & (1 << j)) == 0) continue;
        int other = td_ref_role(j);
        if (other == 3) continue;
        if (myRole == 0)
        {
            if (other == 1) primary = j;
            else if (other == 2) secondary = j;
        }
        else if (myRole == 1)
        {
            if (other == 0) primary = j;
            else if (other == 2) secondary = j;
        }
        else if (myRole == 2)
        {
            if (other == 1) primary = j;
            else if (other == 0) secondary = j;
        }
        else if (myRole == 3)
        {
            if (other == 1) primary = j;
        }
    }
    return (primary >= 0) ? primary : secondary;
}

int td_find_independent_a1_partner(int K, int k)
{
    return td_find_independent_a1_partner_masked(K, k, 7);
}

// RED-BUG-7a / PROD-ALGO-BUG-10: Detect collinear/duplicate references where E[(d_k - d_j)^2] = C_kk + C_jj - 2*C_kj ~ 0.
// Uses physics-derived floor 0.01 * baseQuantVar * bandGain + 1e-6 * max(C_kk, C_jj) so exact/near-duplicate
// copies (|R0-R1| < 0.05 LSB) are rejected while genuinely independent clean peaks on damaged B-frames are preserved.
bool td_refs_collinear(float ckk, float cjj, float ckj, float bandGain)
{
    float mx = max(ckk, cjj);
    if (!(mx > TD_NUM_FLOOR))
        return false;
    float floorTerm = 0.01 * TD_BASE_QUANT_VAR * max(0.0, bandGain) + 1e-6 * mx;
    return (ckk + cjj - 2.0 * ckj) <= floorTerm;
}

// Pass 4 Fix 1: Orthogonal Bi-Prediction Residual U_perp^clean + Asymmetric Parseval Clean-Energy Deficit (1:1 CPU parity).
float td_est_ortho_bipred(float ckk, float cjj, float ckj, float retG, float bGain, float psdScale, float subBias)
{
    float denom = ckk + cjj - 2.0 * ckj;
    if (!(denom > TD_NUM_FLOOR))
        return 0.0;
    float alpha = clamp((cjj - ckj) / denom, 0.0, 1.0);
    float oneMA = 1.0 - alpha;
    float uPerp = alpha * alpha * ckk + oneMA * oneMA * cjj + 2.0 * alpha * oneMA * ckj;
    float gTerm = max(0.0, retG) * max(0.0, bGain) * max(0.0, psdScale);
    float grainProj = (1.0 + alpha * alpha + oneMA * oneMA) * gTerm;
    return max(0.0, uPerp - grainProj - max(0.0, subBias));
}

float td_bipred_indicator(float ckk, float cjj, float ckj, float nEff, float seFloor)
{
    if (!(ckj < 0.0))
        return 0.0;
    float se0 = max(sqrt(max(0.0, (max(0.0, ckk) * max(0.0, cjj)) / max(1.0, nEff))), max(0.0, seFloor));
    if (!(se0 > TD_SOLVE_FLOOR))
        return 1.0;
    return td_smoothstep_c1(1.0, 2.0, (-ckj) / se0);
}

float td_est_energy_deficit(float refBandE, float curBandE, float retG, float bGain, float psdScale)
{
    float gTerm = max(0.0, retG) * max(0.0, bGain) * max(0.0, psdScale);
    float cleanRef = max(0.0, refBandE - gTerm);
    float cleanCur = max(0.0, curBandE - gTerm);
    return max(0.0, cleanRef - cleanCur);
}

// Exact Pythagorean / Hilbert-space blur detector (1:1 CPU IsRefSpatiallyBlurrier, Rule 1):
// 2*<X_b - Y_kb, Y_kb> = (E[X_b^2] - E[Y_kb^2]) - E[(X_b - Y_kb)^2], 2-sigma null SE = 4*sqrt(ownCkk*refE/nEffOwn).
bool td_ref_spatially_blurrier(float curBandE, float refBandE, float ownCkk, float gTerm, float qMargin, float nEffOwn, float warpGain)
{
    if (td_is_bad(curBandE) || td_is_bad(refBandE) || td_is_bad(ownCkk) ||
        td_is_bad(gTerm) || td_is_bad(qMargin) || td_is_bad(nEffOwn))
        return false;
    float curE = max(0.0, curBandE);
    float refE = max(0.0, refBandE);
    float ckk = max(0.0, ownCkk);
    float gT = max(0.0, gTerm);
    float effGain = (!td_is_bad(warpGain) && warpGain > 0.05 && warpGain <= 1.0) ? warpGain : 1.0;
    float curCleanE = max(0.0, curE - gT);
    float refCleanE = max(0.0, refE - gT);
    float expCurCleanE = effGain * curCleanE;
    float effN = max(1.0, nEffOwn);
    if (!(expCurCleanE > refCleanE + qMargin) || !(4.0 * refCleanE < 3.0 * expCurCleanE))
        return false;
    float blurExcess = (effGain * (curE - ckk)) - refE + (1.0 - effGain) * gT;
    float seMargin = 4.0 * sqrt((ckk * refE) / effN);
    return blurExcess > max(qMargin, seMargin);
}
)GLSL";

	extern const char* const kPass2MergeSolveHeaderPart2 = R"GLSL(
bool td_ref_spatially_blurrier(float curBandE, float refBandE, float ownCkk, float gTerm, float qMargin, float nEffOwn)
{
    return td_ref_spatially_blurrier(curBandE, refBandE, ownCkk, gTerm, qMargin, nEffOwn, 1.0);
}

// Derived C^1 M-band phase-alignment gate for bi-prediction recovery (1:1 CPU ComputeBiPredRefAlignGate, Rule 1):
float td_bipred_ref_align_gate(float refMidEk, float refMidEp, float ownCkkM, float ownCppM, float ownCkpM, float midNoiseFloor)
{
    if (td_is_bad(refMidEk) || td_is_bad(refMidEp) || td_is_bad(ownCkkM) || td_is_bad(ownCppM) || td_is_bad(ownCkpM))
        return 0.0;
    float ek = max(0.0, refMidEk);
    float ep = max(0.0, refMidEp);
    if (ek <= midNoiseFloor || ep <= midNoiseFloor)
        return 1.0;
    float diffSq = max(0.0, ownCkkM + ownCppM - 2.0 * ownCkpM);
    float dotKP = 0.5 * (ek + ep - diffSq);
    float rho = dotKP / sqrt(ek * ep);
    return td_smoothstep_c1(0.25, 0.5, rho);
}

float td_psd_scale(int b)
{
    if (b == 0) return u_psd_low;
    if (b == 1) return u_psd_mid;
    return u_psd_fine;
}

float td_est_c_a1(float crossPN, float cPP, float cNN, float retGVar, float bandShare, float psdScale, float subpixelBias)
{
    if (td_is_bad(crossPN) || td_is_bad(cPP) || td_is_bad(cNN) || td_is_bad(retGVar) ||
        td_is_bad(bandShare) || td_is_bad(psdScale) || td_is_bad(subpixelBias))
        return 0.0;
    float upper = max(0.0, min(cPP, cNN));
    float gTerm = max(0.0, retGVar) * max(0.0, bandShare) * max(0.0, psdScale);
    float raw = crossPN - gTerm - max(0.0, subpixelBias);
    if (raw <= 0.0) return 0.0;
    return min(raw, upper);
}

// TD-U4 (H-3): Derived effective independent samples & Empirical-Bayes shrinkage helpers (1:1 CPU parity).
float td_effective_samples_for_band(int b, float sampleCountPx)
{
    if (td_is_bad(sampleCountPx) || sampleCountPx <= 0.0)
        return 1.0;
    float sigma = (b == 0) ? 2.5 : ((b == 1) ? 1.0 : TD_SIGMA_H);
    float corrArea = 6.283185307179586 * sigma * sigma;
    return max(1.0, sampleCountPx / corrArea);
}

float td_sampling_var_cross_moment(float cPP, float cNN, float cPN, float nEff)
{
    if (td_is_bad(cPP) || td_is_bad(cNN) || td_is_bad(cPN) || td_is_bad(nEff))
        return 0.0;
    float effN = max(1.0, nEff);
    float pp = max(0.0, cPP);
    float nn = max(0.0, cNN);
    float v = (pp * nn + cPN * cPN) / effN;
    return (!td_is_bad(v) && v > 0.0) ? v : 0.0;
}

float td_eb_shrink_c(float cRaw, float seSq, float priorU, float tauSq, float upperCap)
{
    if (td_is_bad(cRaw) || td_is_bad(seSq) || td_is_bad(priorU) || td_is_bad(tauSq) || td_is_bad(upperCap))
        return 0.0;
    float cap = max(0.0, upperCap);
    float u = max(0.0, priorU);
    float t2 = max(0.0, tauSq);
    float s2 = max(0.0, seSq);
    float denom = t2 + s2;
    float B = (denom > TD_NUM_FLOOR) ? clamp(t2 / denom, 0.0, 1.0) : 0.0;
    float maxShift = sqrt(2.0 * s2);
    float rawShift = (1.0 - B) * (cRaw - u);
    float shrunk = cRaw - clamp(rawShift, -maxShift, maxShift);
    if (td_is_bad(shrunk) || shrunk <= 0.0)
        return 0.0;
    return min(shrunk, cap);
}

float td_select_blind_c(int estMode, float cA1, float cA2)
{
    if (estMode == 0)
        return (!td_is_bad(cA1) && cA1 > 0.0) ? cA1 : 0.0;
    if (estMode == 1)
        return (!td_is_bad(cA2) && cA2 > 0.0) ? cA2 : 0.0;
    if (td_is_bad(cA1) || td_is_bad(cA2))
        return 0.0;
    return max(0.0, min(cA1, cA2));
}

float td_select_blind_c_bipred(int estMode, float cA1, float cA2, float betaBiPred)
{
    if (estMode != 2)
        return td_select_blind_c(estMode, cA1, cA2);
    float a1 = (!td_is_bad(cA1) && cA1 > 0.0) ? cA1 : 0.0;
    float a2 = (!td_is_bad(cA2) && cA2 > 0.0) ? cA2 : 0.0;
    float cMin = min(a1, a2);
    float b = (!td_is_bad(betaBiPred) && betaBiPred > 0.0) ? min(1.0, betaBiPred) : 0.0;
    return cMin + b * (a1 - cMin);
}

float td_select_blind_c_own_bipred(int estMode, float cA1, float cA2, float cOwn, float betaBiPred)
{
    if (estMode != 2)
        return td_select_blind_c(estMode, cA1, cA2);
    float a1 = (!td_is_bad(cA1) && cA1 > 0.0) ? cA1 : 0.0;
    float a2 = (!td_is_bad(cA2) && cA2 > 0.0) ? cA2 : 0.0;
    float cMin = min(a1, a2);
    float b = (!td_is_bad(betaBiPred) && betaBiPred > 0.0) ? min(1.0, betaBiPred) : 0.0;
    if (!(b > 0.0))
        return cMin;
    float own = (!td_is_bad(cOwn) && cOwn > 0.0) ? cOwn : 0.0;
    return cMin + b * (own - cMin);
}

float td_asymmetric_parseval_deficit_c(
    float curBandE, float refBandE, float ownCkk, float pooledCkk,
    float gTerm, float qMargin, float nEffOwn)
{
    if (td_is_bad(curBandE) || td_is_bad(refBandE) || td_is_bad(ownCkk) ||
        td_is_bad(pooledCkk) || td_is_bad(gTerm) || td_is_bad(qMargin) || td_is_bad(nEffOwn))
        return 0.0;
    float curE = max(0.0, curBandE);
    float refE = max(0.0, refBandE);
    float ckkOwn = max(0.0, ownCkk);
    float ckkPool = max(0.0, pooledCkk);
    float gT = max(0.0, gTerm);
    float qM = max(0.0, qMargin);
    float effN = max(1.0, nEffOwn);
    float cleanCurE = max(0.0, curE - gT);
    float cleanRefE = max(0.0, refE - gT);
    if (!(cleanRefE > cleanCurE + qM) || !(curE > TD_NUM_FLOOR))
        return 0.0;
    float sharpExcess = (refE - curE) - ckkOwn;
    float seMargin = 4.0 * sqrt((ckkOwn * curE) / effN);
    float threshold = max(qM, seMargin);
    if (!(sharpExcess > threshold))
        return 0.0;
    float p = 0.5 * sharpExcess;
    float ramp = td_smoothstep_c1(threshold, 2.0 * threshold, sharpExcess);
    float cProj = ((p * p) / curE) * ramp;
    return min(cProj, min(ckkOwn, ckkPool));
}
)GLSL";

	const std::string& CachedPass2MergeSolveHeader()
	{
		static const std::string cached =
			std::string(kFineHpWarpGainHelpers) + kPass2MergeSolveHeaderPart1 + kPass2MergeSolveHeaderPart2;
		return cached;
	}

	std::string BuildPass2MergeSolveHeader()
	{
		return CachedPass2MergeSolveHeader();
	}

	// Split solver header into Part1 + Part2 (CHR-LOW-2 / UPG-MED-1: stay well below MSVC C2026 16,380 B limit!).
	extern const char* const kPass2SolverHeaderPart1 = R"GLSL(
bool td_cholesky_solve_3(float L[3][3], float rhs[3], int sz, out float outX[3])
{
    outX[0] = 0.0; outX[1] = 0.0; outX[2] = 0.0;
    float y[3];
    y[0] = 0.0; y[1] = 0.0; y[2] = 0.0;
    for (int i = 0; i < sz; ++i)
    {
        float s = rhs[i];
        for (int p = 0; p < i; ++p)
            s -= L[i][p] * y[p];
        y[i] = s / L[i][i];
        if (td_is_bad(y[i]))
            return false;
    }
    for (int i = sz - 1; i >= 0; --i)
    {
        float s = y[i];
        for (int p = i + 1; p < sz; ++p)
            s -= L[p][i] * outX[p];
        outX[i] = s / L[i][i];
        if (td_is_bad(outX[i]))
            return false;
    }
    return true;
}

// TD-U2 (H-2): Constrained convex QP solver (solverMode 0 = ActiveSetExact, 1 = LegacyClipRescale).
// Returns 0 = ok, 1 = singular, 2 = non-finite.
int td_solve_convex(int K, float C[3][3], float cVec[3], int solverMode, out float outW[3])
{
    outW[0] = 0.0; outW[1] = 0.0; outW[2] = 0.0;
    float diagSum = 0.0;
    for (int i = 0; i < K; ++i)
    {
        if (td_is_bad(cVec[i]))
            return 2;
        for (int j = 0; j < K; ++j)
        {
            if (td_is_bad(C[i][j]))
                return 2;
        }
        diagSum += max(0.0, C[i][i]);
    }
    if (diagSum <= TD_SOLVE_FLOOR)
        return 0;

    float meanDiag = diagSum / float(K);
    float reg = max(TD_TRACE_REG * meanDiag, TD_SOLVE_FLOOR);
    float pivotFloor = max(TD_PIVOT_FLOOR, TD_PIVOT_FLOOR * meanDiag);

    if (solverMode == 1)
    {
        float a[3][4];
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 4; ++j)
                a[i][j] = 0.0;
        for (int i = 0; i < K; ++i)
        {
            for (int j = 0; j < K; ++j)
                a[i][j] = C[i][j] + ((i == j) ? reg : 0.0);
            a[i][K] = cVec[i];
        }
        for (int col = 0; col < K; ++col)
        {
            int pivotRow = col;
            float pivotAbs = abs(a[col][col]);
            for (int r = col + 1; r < K; ++r)
            {
                float cand = abs(a[r][col]);
                if (cand > pivotAbs)
                {
                    pivotAbs = cand;
                    pivotRow = r;
                }
            }
            if (pivotAbs <= pivotFloor)
                return 1;
            if (pivotRow != col)
            {
                for (int j = col; j <= K; ++j)
                {
                    float tmp = a[col][j];
                    a[col][j] = a[pivotRow][j];
                    a[pivotRow][j] = tmp;
                }
            }
            float invPivot = 1.0 / a[col][col];
            for (int r = col + 1; r < K; ++r)
            {
                float factor = a[r][col] * invPivot;
                for (int j = col; j <= K; ++j)
                    a[r][j] -= factor * a[col][j];
            }
        }
        float w[3];
        w[0] = 0.0; w[1] = 0.0; w[2] = 0.0;
        for (int i = K - 1; i >= 0; --i)
        {
            float rhs = a[i][K];
            for (int j = i + 1; j < K; ++j)
                rhs -= a[i][j] * w[j];
            w[i] = rhs / a[i][i];
            if (td_is_bad(w[i]))
                return 2;
        }
        float sumW = 0.0;
        for (int i = 0; i < K; ++i)
        {
            outW[i] = max(0.0, w[i]);
            sumW += outW[i];
        }
        if (sumW > 1.0)
        {
            float invSum = 1.0 / sumW;
            for (int i = 0; i < K; ++i)
                outW[i] *= invSum;
        }
        return 0;
    }

    // ActiveSetExact: symmetrize regularized A = 0.5*(C + C') + reg*I and verify full SPD via Cholesky.
)GLSL";

	extern const char* const kPass2SolverHeaderPart2 = R"GLSL(
    float A[3][3];
    float Lf[3][3];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
        {
            A[i][j] = 0.0;
            Lf[i][j] = 0.0;
        }
    for (int i = 0; i < K; ++i)
        for (int j = 0; j < K; ++j)
            A[i][j] = 0.5 * (C[i][j] + C[j][i]) + ((i == j) ? reg : 0.0);

    for (int i = 0; i < K; ++i)
    {
        for (int j = 0; j < i; ++j)
        {
            float s = A[i][j];
            for (int p = 0; p < j; ++p)
                s -= Lf[i][p] * Lf[j][p];
            Lf[i][j] = s / Lf[j][j];
        }
        float d = A[i][i];
        for (int p = 0; p < i; ++p)
            d -= Lf[i][p] * Lf[i][p];
        if (td_is_bad(d) || d <= pivotFloor)
            return 1;
        Lf[i][i] = sqrt(d);
    }

    float bestW[3];
    bestW[0] = 0.0; bestW[1] = 0.0; bestW[2] = 0.0;
    float bestObj = 0.0;
    int bestMask = 0;

    int totalMasks = 1 << K;
    for (int mask = 1; mask < totalMasks; ++mask)
    {
        int idx[3];
        idx[0] = 0; idx[1] = 0; idx[2] = 0;
        int sz = 0;
        for (int i = 0; i < K; ++i)
        {
            if ((mask & (1 << i)) != 0)
            {
                idx[sz] = i;
                sz += 1;
            }
        }

        float Ls[3][3];
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j)
                Ls[i][j] = 0.0;
        bool subOk = true;
        for (int i = 0; i < sz && subOk; ++i)
        {
            for (int j = 0; j < i; ++j)
            {
                float s = A[idx[i]][idx[j]];
                for (int p = 0; p < j; ++p)
                    s -= Ls[i][p] * Ls[j][p];
                Ls[i][j] = s / Ls[j][j];
            }
            float d = A[idx[i]][idx[i]];
            for (int p = 0; p < i; ++p)
                d -= Ls[i][p] * Ls[i][p];
            if (td_is_bad(d) || d <= pivotFloor)
                subOk = false;
            else
                Ls[i][i] = sqrt(d);
        }
        if (!subOk)
            continue;

        float cSub[3];
        cSub[0] = 0.0; cSub[1] = 0.0; cSub[2] = 0.0;
        for (int i = 0; i < sz; ++i)
            cSub[i] = cVec[idx[i]];

        float uSub[3];
        if (!td_cholesky_solve_3(Ls, cSub, sz, uSub))
            continue;

        // Candidate A: unconstrained on subset S; Candidate B: simplex sum==1 KKT border on S.
        for (int pass = 0; pass < 2; ++pass)
        {
            float cand[3];
            cand[0] = 0.0; cand[1] = 0.0; cand[2] = 0.0;
            bool hasCand = false;
            if (pass == 0)
            {
                for (int i = 0; i < sz; ++i)
                    cand[idx[i]] = uSub[i];
                hasCand = true;
            }
            else if (sz == 1)
            {
                cand[idx[0]] = 1.0;
                hasCand = true;
            }
            else if (sz == 2)
            {
                // Reduced-simplex nullspace solve (w_i0 = 1 - z1): avoids FP32 cancellation in uSub - mu * vSub
                // when A_S is near-singular along (1, 1)^T (e.g. anti-correlated bi-prediction).
                int i0 = idx[0];
                int i1 = idx[1];
                float h00 = A[i0][i0] + A[i1][i1] - 2.0 * A[i0][i1];
                float g0 = (cVec[i1] - cVec[i0]) + (A[i0][i0] - A[i0][i1]);
                if (!td_is_bad(h00) && h00 > pivotFloor)
                {
                    float z1 = g0 / h00;
                    cand[i0] = 1.0 - z1;
                    cand[i1] = z1;
                    hasCand = true;
                }
            }
            else
            {
                // sz == 3 reduced-simplex nullspace solve (w_i0 = 1 - z1 - z2) via 2x2 SPD Cholesky.
                int i0 = idx[0];
                int i1 = idx[1];
                int i2 = idx[2];
                float h00 = A[i0][i0] + A[i1][i1] - 2.0 * A[i0][i1];
                float h11 = A[i0][i0] + A[i2][i2] - 2.0 * A[i0][i2];
                float h01 = A[i0][i0] - A[i0][i1] - A[i0][i2] + A[i1][i2];
                float g0 = (cVec[i1] - cVec[i0]) + (A[i0][i0] - A[i0][i1]);
                float g1 = (cVec[i2] - cVec[i0]) + (A[i0][i0] - A[i0][i2]);
                if (!td_is_bad(h00) && h00 > pivotFloor)
                {
                    float l00 = sqrt(h00);
                    float l10 = h01 / l00;
                    float d1 = h11 - l10 * l10;
                    if (!td_is_bad(d1) && d1 > pivotFloor)
                    {
                        float l11 = sqrt(d1);
                        float y0 = g0 / l00;
                        float y1 = (g1 - l10 * y0) / l11;
                        float z2 = y1 / l11;
                        float z1 = (y0 - l10 * z2) / l00;
                        cand[i0] = 1.0 - z1 - z2;
                        cand[i1] = z1;
                        cand[i2] = z2;
                        hasCand = true;
                    }
                }
            }
            if (!hasCand)
                continue;

            bool feas = true;
            float sumC = 0.0;
            for (int i = 0; i < K; ++i)
            {
                if (td_is_bad(cand[i]) || cand[i] < -1e-6)
                {
                    feas = false;
                    break;
                }
                cand[i] = max(0.0, cand[i]);
                sumC += cand[i];
            }
            if (!feas || sumC > 1.0 + 1e-5)
                continue;
            bool unscaledCand = (sumC <= 1.0);
            if (sumC > 1.0)
            {
                float invS = 1.0 / sumC;
                for (int i = 0; i < K; ++i)
                    cand[i] *= invS;
            }
            float quad = 0.0;
            float lin = 0.0;
            for (int i = 0; i < K; ++i)
            {
                lin += cand[i] * cVec[i];
                for (int j = 0; j < K; ++j)
                    quad += cand[i] * A[i][j] * cand[j];
            }
            float obj = quad - 2.0 * lin;
            // Exact SPD KKT superset optimality: for SPD A, a strictly feasible unscaled unconstrained minimizer
            // u_S (pass == 0) over S satisfies f(w) - f(u_S) = (w - u_S)^T A (w - u_S) >= 0 for every w supported
            // on any proper subset of S, even when that positive gap is below FP32 ULP of |quad - 2*lin|.
            bool strictSupersetUnc = (pass == 0) && unscaledCand && (bestMask != 0) &&
                                     ((bestMask & mask) == bestMask) && (mask != bestMask);
            float fp32ObjTol = (64.0 * 1.1920929e-7) * max(1.0, abs(bestObj));
            if (!td_is_bad(obj) && (obj < bestObj || (strictSupersetUnc && obj <= bestObj + fp32ObjTol)))
            {
                bestObj = min(bestObj, obj);
                bestMask = mask;
                for (int i = 0; i < K; ++i)
                    bestW[i] = cand[i];
            }
        }
    }

    for (int i = 0; i < K; ++i)
        outW[i] = bestW[i];
    return 0;
}
)GLSL";

	const std::string& CachedPass2SolverHeader()
	{
		static const std::string cached = std::string(kPass2SolverHeaderPart1) + kPass2SolverHeaderPart2;
		return cached;
	}

	std::string BuildPass2SolverHeader()
	{
		return CachedPass2SolverHeader();
	}

	// ---- PASS 2-EB-PREP (TD-U4 / PROD-GPU-BUG-4 / PROD-GPU-BUG-5): Per-Cell Band-Pooled c_IV & Activity Class ----
	// Dispatch: ceil(TD_CW / 8) x ceil(TD_CH / 8), group 8x8 (100% parallel across all SMs, zero barriers).
	// Computes band-pooled (5x5 L / 3x3 M / 1x1 H) + optional 2-frame same-role merged C, subpixel H debias,
	// neighbor-gate mask parity ((nbrMask & centerMask) == centerMask), c_IV_raw, c_IV_clip, and seSq ONCE per cell.
	// Output: eb_scratch (3*cw x ch RGBA32F: (cClip, cRaw, seSq, valid ? (actClass + 1.0) : 0.0)).
	extern const char* const kPass2EbPriorPrepPart1 = R"GLSL(
ivec2 cell = ivec2(gl_GlobalInvocationID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;

int K = int(round(u_k));
bool mergePrevStats = (u_merge_prev_stats > 0.5);
bool bokehAllowL = (u_bokeh_mode > 0.5);
int ancIdx = int(round(u_anchor_ref_idx));
bool cellAncBarred = (u_has_cell_drift > 0.5) && (ancIdx >= 0) && (texelFetch(cell_drift, cell, 0).y > 0.5);

vec4 fInfo = texelFetch(cell_focus, cell, 0);
int fFlags = int(round(fInfo.x));
bool focusChange = ((fFlags & 1) != 0);
bool isDefocused = ((fFlags & 2) != 0);
bool isFace = (fInfo.w > 0.5);

vec4 priorT = texelFetch(cell_prior, cell, 0);
bool cellNonFin = ((fFlags & (32 | 128)) != 0) || td_is_bad(priorT.x) || priorT.x < 0.0;
#if TD_NEED_REGION_AUX
int regPackedMasks = int(round(texelFetch(cell_region_aux, ivec2(TD_CW + cell.x, cell.y), 0).x));
int regEffMaskL = regPackedMasks & 7;
int regEffMaskMH = (regPackedMasks >> 3) & 7;
int regEbMaskL = (regPackedMasks >> 6) & 7;
int regEbMaskMH = (regPackedMasks >> 9) & 7;
int regEffMaskH = (regPackedMasks >> 12) & 7;
int regEbMaskH = (regPackedMasks >> 15) & 7;
#endif
vec4 refE_M = texelFetch(cell_ref_energy, ivec2(cell.x, cell.y), 0);
vec4 refE_H = texelFetch(cell_ref_energy, ivec2(TD_CW + cell.x, cell.y), 0);
float bokehFocusConf = refE_H.w;
bool rtLmOnly = (u_realtime_lm_only > 0.5);
if (u_cell_prior_has_step_scale > 0.5)
{
    if (td_is_bad(priorT.z) || !(priorT.z > 0.0))
        cellNonFin = true;
}
for (int kk = 0; kk < K; ++kk)
{
    if (texelFetch(motion_gate, ivec2(kk * TD_CW + cell.x, cell.y), 0).z > 0.5)
        cellNonFin = true;
}

float rawRetG = (td_is_bad(priorT.x) || priorT.x < 0.0) ? 0.0 : priorT.x;
float retG = rawRetG * td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, max(0.0, fInfo.y) + rawRetG);
float mVar = max(0.0, texelFetch(cell_stats, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0).z);
float hVar = fInfo.z * fInfo.z;
float cleanTexMH = max(0.0, mVar - retG * TD_GAIN_MID * u_psd_mid) +
                   max(0.0, hVar - retG * TD_GAIN_FINE * u_psd_fine);
int cellAc = (cleanTexMH > u_activity_tex_floor) ? 1 : 0;

bool lowMotionForMerge = mergePrevStats;
if (lowMotionForMerge)
{
    float maxSpd = 0.5 * float(TD_CELL_PX);
    for (int kk = 0; kk < K; ++kk)
    {
        int slot = clamp(td_p2b_motion_slot(kk), 0, 2);
        vec2 mv = texelFetch(motion_vec, ivec2(slot * TD_CW + cell.x, cell.y), 0).xy;
        if (td_is_bad(mv.x) || td_is_bad(mv.y) || length(mv) >= maxSpd)
        {
            lowMotionForMerge = false;
            break;
        }
    }
}

bool refBlurrierM0 = false;
bool refBlurrierM1 = false;
bool refBlurrierM2 = false;
float ownCMEb[3][3];
for (int oi = 0; oi < 3; ++oi) for (int oj = 0; oj < 3; ++oj) ownCMEb[oi][oj] = 0.0;
bool hasOwnCMEb = false;
{
    vec4 mT0 = texelFetch(cell_stats, ivec2(TD_CW + cell.x, cell.y), 0);
    if (mT0.x > 0.5)
    {
        vec4 mT1 = texelFetch(cell_stats, ivec2(TD_CW + cell.x, TD_CH + cell.y), 0);
        vec4 mT2 = texelFetch(cell_stats, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0);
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
        float curMVm = max(0.0, mT2.z);
        float gTermM = retG * TD_GAIN_MID * u_psd_mid;
        float gTermHM = retG * TD_GAIN_FINE * u_psd_fine;
        float ebStepScM = (u_cell_prior_has_step_scale > 0.5 && !td_is_bad(priorT.z) && priorT.z > 0.0)
            ? clamp(priorT.z, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX) : 1.0;
        float effBlurNoiseM = max(2.0 * TD_BASE_QUANT_VAR, (u_a2_valid > 0.5) ? max(0.0, u_a2_total_var) : 0.0);
        float qMarginM = effBlurNoiseM * TD_GAIN_MID * ebStepScM * ebStepScM;
        float nEffOwnM = td_effective_samples_for_band(1, mT0.x);
        float curCleanHM = max(0.0, hVar - gTermHM);
        bool asymEb = (u_enable_asym_blind_c > 0.5);
        vec3 ownDhEb = vec3(0.0);
        float qMarginHM = effBlurNoiseM * TD_GAIN_FINE * ebStepScM * ebStepScM;
        if (asymEb)
        {
            vec4 hT0 = texelFetch(cell_stats, ivec2(2 * TD_CW + cell.x, cell.y), 0);
            if (hT0.x > 0.5)
            {
                vec4 hT1 = texelFetch(cell_stats, ivec2(2 * TD_CW + cell.x, TD_CH + cell.y), 0);
                vec4 hT2 = texelFetch(cell_stats, ivec2(2 * TD_CW + cell.x, 2 * TD_CH + cell.y), 0);
                float invNh = 1.0 / hT0.x;
                ownDhEb = vec3(
                    max(0.0, hT1.x * invNh + hT0.y * hT0.y),
                    max(0.0, hT1.w * invNh + hT0.z * hT0.z),
                    max(0.0, hT2.y * invNh + hT0.w * hT0.w));
            }
        }
        if (K > 0 && !td_is_exact_copy(0) && texelFetch(motion_gate, ivec2(cell.x, cell.y), 0).y > 0.0)
        {
            vec2 mv0Eb = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(0), 0, 2) * TD_CW + cell.x, cell.y), 0).xy;
            float wgM0 = td_band_warp_gain(1, mv0Eb), wgH0 = td_band_warp_gain(2, mv0Eb);
            bool hAtt0 = (max(0.0, refE_H.x - gTermHM) < wgH0 * curCleanHM) ||
                         (asymEb && (((refE_H.x - wgH0 * hVar) - ownDhEb.x) <= qMarginHM));
            refBlurrierM0 = hAtt0 && td_ref_spatially_blurrier(curMVm, refE_M.x, ownDm.x, gTermM, qMarginM, nEffOwnM, wgM0);
        }
        if (K > 1 && !td_is_exact_copy(1) && texelFetch(motion_gate, ivec2(TD_CW + cell.x, cell.y), 0).y > 0.0)
        {
            vec2 mv1Eb = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(1), 0, 2) * TD_CW + cell.x, cell.y), 0).xy;
            float wgM1 = td_band_warp_gain(1, mv1Eb), wgH1 = td_band_warp_gain(2, mv1Eb);
            bool hAtt1 = (max(0.0, refE_H.y - gTermHM) < wgH1 * curCleanHM) ||
                         (asymEb && (((refE_H.y - wgH1 * hVar) - ownDhEb.y) <= qMarginHM));
            refBlurrierM1 = hAtt1 && td_ref_spatially_blurrier(curMVm, refE_M.y, ownDm.y, gTermM, qMarginM, nEffOwnM, wgM1);
        }
        if (K > 2 && !td_is_exact_copy(2) && texelFetch(motion_gate, ivec2(2 * TD_CW + cell.x, cell.y), 0).y > 0.0)
        {
            vec2 mv2Eb = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(2), 0, 2) * TD_CW + cell.x, cell.y), 0).xy;
            float wgM2 = td_band_warp_gain(1, mv2Eb), wgH2 = td_band_warp_gain(2, mv2Eb);
            bool hAtt2 = (max(0.0, refE_H.z - gTermHM) < wgH2 * curCleanHM) ||
                         (asymEb && (((refE_H.z - wgH2 * hVar) - ownDhEb.z) <= qMarginHM));
            refBlurrierM2 = hAtt2 && td_ref_spatially_blurrier(curMVm, refE_M.z, ownDm.z, gTermM, qMarginM, nEffOwnM, wgM2);
        }
    }
}
bool asymEbPrep = (u_enable_asym_blind_c > 0.5);
)GLSL";

	static const char* const kPass2EbPriorPrepPart1b = R"GLSL(
for (int b = 0; b < 3; ++b)
{
    vec4 outRec = vec4(0.0);
    vec4 outRecPerRef[4];
    outRecPerRef[0] = vec4(0.0);
    outRecPerRef[1] = vec4(0.0);
    outRecPerRef[2] = vec4(0.0);
    outRecPerRef[3] = vec4(0.0);
    if (rtLmOnly && b == 2)
    {
        if (asymEbPrep)
        {
            imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, 0 * TD_CH + cell.y), vec4(0.0));
            imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, 1 * TD_CH + cell.y), vec4(0.0));
            imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, 2 * TD_CH + cell.y), vec4(0.0));
            imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, 3 * TD_CH + cell.y), vec4(0.0));
        }
        else
        {
            imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, cell.y), outRec);
        }
        continue;
    }
)GLSL";

	static const char* const kPass2EbPriorPrepPart1Tail = R"GLSL(
#if TD_NEED_REGION_AUX
    if (u_has_region_priors > 0.5)
    {
        vec4 cExtPEb = texelFetch(region_priors_in, cell, 0);
        if (td_is_bad(cExtPEb.x) || td_is_bad(cExtPEb.y))
            cellNonFin = true;
    }
    int centerMask = (b == 0) ? regEffMaskL : ((b == 1) ? regEffMaskMH : regEffMaskH);
    int centerEbMask = (b == 0) ? regEbMaskL : ((b == 1) ? regEbMaskMH : regEbMaskH);
    bool focusSkipEb = (centerMask == 0);
#else
    bool focusSkipEb = focusChange || (isDefocused && (b >= ((u_bokeh_mode > 1.5) ? 2 : 1) || !bokehAllowL)) ||
                       (b == 2 && u_skip_fine_in_bokeh > 0.5 && bokehFocusConf <= TD_NUM_FLOOR);
#endif
    if (!cellNonFin && !isFace && !focusSkipEb)
    {
#if !TD_NEED_REGION_AUX
        int centerMask = 0;
        for (int kk = 0; kk < K; ++kk)
        {
            if (kk == ancIdx && cellAncBarred) continue;
            vec4 mgK = texelFetch(motion_gate, ivec2(kk * TD_CW + cell.x, cell.y), 0);
            float mGK = (b == 0) ? mgK.x : ((b == 1) ? mgK.y : mgK.w);
            if (mGK > 0.0) centerMask |= (1 << kk);
        }
#endif
        if (centerMask != 0)
        {
            int bandPoolR = (b == 0) ? int(round(u_pool_r_l)) : ((b == 1) ? int(round(u_pool_r_m)) : int(round(u_pool_r_h)));
            float nPool = 0.0;
            vec3 muPool = vec3(0.0);
            float s00 = 0.0, s01 = 0.0, s02 = 0.0, s11 = 0.0, s12 = 0.0, s22 = 0.0;
            bool hasOwnEb = false;
            vec3 ownDiagEb = vec3(0.0);
            float ownNEb = 0.0;
            float centerTraceEb = 0.0;
            vec4 cT0Eb = texelFetch(cell_stats, ivec2(b * TD_CW + cell.x, cell.y), 0);
            if (cT0Eb.x > 0.5)
            {
                vec4 cT1Eb = texelFetch(cell_stats, ivec2(b * TD_CW + cell.x, TD_CH + cell.y), 0);
                vec4 cT2Eb = texelFetch(cell_stats, ivec2(b * TD_CW + cell.x, 2 * TD_CH + cell.y), 0);
                float invC0Eb = 1.0 / cT0Eb.x;
                ownDiagEb = vec3(
                    max(0.0, cT1Eb.x * invC0Eb + cT0Eb.y * cT0Eb.y),
                    max(0.0, cT1Eb.w * invC0Eb + cT0Eb.z * cT0Eb.z),
                    max(0.0, cT2Eb.y * invC0Eb + cT0Eb.w * cT0Eb.w));
                ownNEb = cT0Eb.x;
                hasOwnEb = true;
                if (b == 2)
                {
                    if ((centerMask & 1) != 0) centerTraceEb += ownDiagEb.x;
                    if ((centerMask & 2) != 0) centerTraceEb += ownDiagEb.y;
                    if ((centerMask & 4) != 0) centerTraceEb += ownDiagEb.z;
                }
            }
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
#if TD_NEED_REGION_AUX
                    if (u_has_region_priors > 0.5)
                    {
                        vec4 nExtPEb = texelFetch(region_priors_in, ivec2(ncx, ncy), 0);
                        if (td_is_bad(nExtPEb.x) || td_is_bad(nExtPEb.y)) continue;
                    }
#endif
                    vec4 t0 = texelFetch(cell_stats, ivec2(b * TD_CW + ncx, ncy), 0);
                    float nc = t0.x;
                    if (nc <= 0.5) continue;
                    vec4 t2full = texelFetch(cell_stats, ivec2(b * TD_CW + ncx, 2 * TD_CH + ncy), 0);
                    int nbrMask = (b == 0)
                        ? int(round(texelFetch(cell_stats, ivec2(2 * TD_CW + ncx, 2 * TD_CH + ncy), 0).z))
                        : int(round(t2full.w));
                    if ((nbrMask & centerMask) != centerMask) continue;
                    vec3 muc = t0.yzw;
                    vec4 t1 = texelFetch(cell_stats, ivec2(b * TD_CW + ncx, TD_CH + ncy), 0);
                    vec2 t2 = t2full.xy;
                    if ((dx != 0 || dy != 0) && centerTraceEb > 0.0)
                    {
                        float invNcEb = 1.0 / nc;
                        float nTrEb = 0.0;
                        if ((centerMask & 1) != 0) nTrEb += max(0.0, t1.x * invNcEb + muc.x * muc.x);
                        if ((centerMask & 2) != 0) nTrEb += max(0.0, t1.w * invNcEb + muc.y * muc.y);
                        if ((centerMask & 4) != 0) nTrEb += max(0.0, t2.y * invNcEb + muc.z * muc.z);
                        if (nTrEb > 9.0 * centerTraceEb) continue;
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
            if (lowMotionForMerge && nPool > 0.5)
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
                        vec4 pt0 = texelFetch(prev_cell_stats, ivec2(b * TD_CW + ncx, ncy), 0);
                        float pnc = pt0.x;
                        if (pnc <= 0.5) continue;
                        vec4 pt2full = texelFetch(prev_cell_stats, ivec2(b * TD_CW + ncx, 2 * TD_CH + ncy), 0);
                        int pNbrMask = (b == 0)
                            ? int(round(texelFetch(prev_cell_stats, ivec2(2 * TD_CW + ncx, 2 * TD_CH + ncy), 0).z))
                            : int(round(pt2full.w));
                        if ((pNbrMask & centerMask) != centerMask) continue;
                        vec3 pmuc = pt0.yzw;
                        vec4 pt1 = texelFetch(prev_cell_stats, ivec2(b * TD_CW + ncx, TD_CH + ncy), 0);
                        vec2 pt2 = pt2full.xy;
                        if ((dx != 0 || dy != 0) && centerTraceEb > 0.0)
                        {
                            float invPncEb = 1.0 / pnc;
                            float pTrEb = 0.0;
                            if ((centerMask & 1) != 0) pTrEb += max(0.0, pt1.x * invPncEb + pmuc.x * pmuc.x);
                            if ((centerMask & 2) != 0) pTrEb += max(0.0, pt1.w * invPncEb + pmuc.y * pmuc.y);
                            if ((centerMask & 4) != 0) pTrEb += max(0.0, pt2.y * invPncEb + pmuc.z * pmuc.z);
                            if (pTrEb > 9.0 * centerTraceEb) continue;
                        }
                        float nNew = nPool + pnc;
                        vec3 d = pmuc - muPool;
                        float w = (nPool * pnc) / nNew;
                        muPool += d * (pnc / nNew);
                        s00 += pt1.x + d.x * d.x * w;
                        s01 += pt1.y + d.x * d.y * w;
                        s02 += pt1.z + d.x * d.z * w;
                        s11 += pt1.w + d.y * d.y * w;
                        s12 += pt2.x + d.y * d.z * w;
                        s22 += pt2.y + d.z * d.z * w;
                        nPool = nNew;
                    }
                }
            }
)GLSL";

	extern const char* const kPass2EbPriorPrepPart2 = R"GLSL(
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
                float bGain = td_band_gain(b);
                float psdScale = td_psd_scale(b);
                for (int k = 0; k < K; ++k)
                {
                    if (td_is_exact_copy(k) || (centerMask & (1 << k)) == 0) continue;
                    int partner = td_find_independent_a1_partner_masked(K, k, centerMask);
                    if (partner < 0) continue;
                    if (td_refs_collinear(C[k][k], C[partner][partner], C[k][partner], bGain)) continue;
#if TD_NEED_REGION_AUX
                    if (((centerEbMask & (1 << k)) == 0) || ((centerEbMask & (1 << partner)) == 0)) continue;
#endif
                    float gTerm = retG * bGain * psdScale;
                    int skEb = clamp(td_p2b_motion_slot(k), 0, 2);
                    vec2 mvKEb = texelFetch(motion_vec, ivec2(skEb * TD_CW + cell.x, cell.y), 0).xy;
                    float subBias = 0.0;
                    if (b >= 1 && u_enable_subpixel_h_debias > 0.5)
                    {
                        int sp = clamp(td_p2b_motion_slot(partner), 0, 2);
                        vec2 mvP = texelFetch(motion_vec, ivec2(sp * TD_CW + cell.x, cell.y), 0).xy;
                        subBias = td_subpixel_band_atten_bias(b, mvKEb, mvP, (b == 1) ? mVar : hVar, gTerm);
                    }
                    float cRawBase = C[k][partner] - gTerm - subBias;
                    float upperCap = max(0.0, min(C[k][k], C[partner][partner]));
                    float cRaw = cRawBase;
                    float nEff = td_effective_samples_for_band(b, nPool);
                    float betaBiPred = td_bipred_indicator(C[k][k], C[partner][partner], C[k][partner], nEff, TD_BASE_QUANT_VAR * bGain);
                    if (betaBiPred > 0.0 && hasOwnCMEb)
                    {
                        float rEmK = (k == 0) ? refE_M.x : ((k == 1) ? refE_M.y : refE_M.z);
                        float rEmP = (partner == 0) ? refE_M.x : ((partner == 1) ? refE_M.y : refE_M.z);
                        betaBiPred *= td_bipred_ref_align_gate(rEmK, rEmP, ownCMEb[k][k], ownCMEb[partner][partner], ownCMEb[k][partner], 2.0 * TD_BASE_QUANT_VAR * TD_GAIN_MID);
                    }
                    float ebStepSc = (u_cell_prior_has_step_scale > 0.5 && !td_is_bad(priorT.z) && priorT.z > 0.0)
                        ? clamp(priorT.z, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX) : 1.0;
                    float effBlurNoiseEb = max(2.0 * TD_BASE_QUANT_VAR, (u_a2_valid > 0.5) ? max(0.0, u_a2_total_var) : 0.0);
                    float qMarginEb = effBlurNoiseEb * bGain * ebStepSc * ebStepSc;
                    float cleanCurEEb = 0.0;
                    float cleanRefEEb = 0.0;
                    bool blurrierEb = (k == 0) ? refBlurrierM0 : ((k == 1) ? refBlurrierM1 : refBlurrierM2);
                    if (b == 1)
                    {
                        float refBandE = (k == 0) ? refE_M.x : ((k == 1) ? refE_M.y : refE_M.z);
                        cleanCurEEb = max(0.0, mVar - gTerm);
                        cleanRefEEb = max(0.0, refBandE - gTerm);
                        if (!hasOwnCMEb)
                        {
                            float wgMEb = td_band_warp_gain(1, mvKEb), wgHEb = td_band_warp_gain(2, mvKEb);
                            float refBandHEb = (k == 0) ? refE_H.x : ((k == 1) ? refE_H.y : refE_H.z);
                            float gTermHEb = retG * TD_GAIN_FINE * u_psd_fine;
                            bool hAlsoAttenEb = (max(0.0, refBandHEb - gTermHEb) < wgHEb * max(0.0, hVar - gTermHEb));
                            float nEffOwnEb = td_effective_samples_for_band(1, nPool);
                            blurrierEb = hAlsoAttenEb && td_ref_spatially_blurrier(mVar, refBandE, C[k][k], gTerm, qMarginEb, nEffOwnEb, wgMEb);
                        }
                    }
                    else if (b == 2)
                    {
                        float refBandE = (k == 0) ? refE_H.x : ((k == 1) ? refE_H.y : refE_H.z);
                        cleanCurEEb = max(0.0, hVar - gTerm);
                        cleanRefEEb = max(0.0, refBandE - gTerm);
                        if (!blurrierEb && betaBiPred > 0.0)
                        {
                            float wgHEb = td_band_warp_gain(2, mvKEb);
                            float ownCkkEb = hasOwnEb ? ((k == 0) ? ownDiagEb.x : ((k == 1) ? ownDiagEb.y : ownDiagEb.z)) : C[k][k];
                            float nEffOwnEb = td_effective_samples_for_band(2, hasOwnEb ? ownNEb : nPool);
                            blurrierEb = td_ref_spatially_blurrier(hVar, refBandE, ownCkkEb, gTerm, qMarginEb, nEffOwnEb, wgHEb);
                        }
                    }
                    if (betaBiPred > 0.0)
                    {
                        float uPerpClean = td_est_ortho_bipred(C[k][k], C[partner][partner], C[k][partner], retG, bGain, psdScale, subBias);
                        float cBiPred = uPerpClean;
                        float cSelfCap = max(0.0, C[k][k]);
                        if (b >= 1)
                        {
                            float curBandE = (b == 1) ? mVar : hVar;
                            float refBandE = (b == 1)
                                ? ((k == 0) ? refE_M.x : ((k == 1) ? refE_M.y : refE_M.z))
                                : ((k == 0) ? refE_H.x : ((k == 1) ? refE_H.y : refE_H.z));
                            if (cleanRefEEb >= cleanCurEEb)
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
                        cRaw = mix(cRawBase, cBiPred, betaBiPred);
                        upperCap = mix(upperCap, cSelfCap, betaBiPred);
                    }
                    if (asymEbPrep && b >= 1 && !blurrierEb)
                    {
                        float curBandEEb = (b == 1) ? mVar : hVar;
                        float refBandEEb = (b == 1)
                            ? ((k == 0) ? refE_M.x : ((k == 1) ? refE_M.y : refE_M.z))
                            : ((k == 0) ? refE_H.x : ((k == 1) ? refE_H.y : refE_H.z));
                        float ownCkkAsym = hasOwnEb ? ((k == 0) ? ownDiagEb.x : ((k == 1) ? ownDiagEb.y : ownDiagEb.z)) : C[k][k];
                        float nEffOwnAsym = td_effective_samples_for_band(b, hasOwnEb ? ownNEb : nPool);
                        float cAsymEb = td_asymmetric_parseval_deficit_c(curBandEEb, refBandEEb, ownCkkAsym, C[k][k], gTerm, qMarginEb, nEffOwnAsym);
                        if (cAsymEb > 0.0)
                        {
                            cRaw = max(cRaw, cAsymEb);
                            upperCap = max(upperCap, cAsymEb);
                        }
                    }
                    if (blurrierEb)
                    {
                        cRaw = 0.0;
                        upperCap = 0.0;
                    }
                    float cClip = clamp(cRaw, 0.0, upperCap);
                    float seSq = td_sampling_var_cross_moment(C[k][k], C[partner][partner], C[k][partner], nEff);
                    if (!td_is_bad(cRaw) && !td_is_bad(seSq))
                    {
                        vec4 recK = vec4(cClip, cRaw, seSq, float(cellAc + 1));
                        if (asymEbPrep)
                        {
                            int rs = (k == int(round(u_anchor_ref_idx))) ? 3 : min(td_ref_role(k), 3);
                            outRecPerRef[rs] = recK;
                        }
                        else
                        {
                            outRec = recK;
                            break;
                        }
                    }
                    else if (!asymEbPrep)
                    {
                        break;
                    }
                }
            }
        }
    }
    if (asymEbPrep)
    {
        imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, 0 * TD_CH + cell.y), outRecPerRef[0]);
        imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, 1 * TD_CH + cell.y), outRecPerRef[1]);
        imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, 2 * TD_CH + cell.y), outRecPerRef[2]);
        imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, 3 * TD_CH + cell.y), outRecPerRef[3]);
    }
    else
    {
        imageStore(eb_scratch, ivec2(b * TD_CW + cell.x, cell.y), outRec);
    }
}
)GLSL";

	const std::string& CachedPass2EbPriorPrepBody()
	{
		static const std::string cached =
			std::string(kPass2EbPriorPrepPart1) + kPass2EbPriorPrepPart1b + kPass2EbPriorPrepPart1Tail + kPass2EbPriorPrepPart2;
		return cached;
	}

	std::string BuildPass2EbPriorPrepBody()
	{
		return CachedPass2EbPriorPrepBody();
	}

	// ---- PASS 2-EB (TD-U4 / OPT): Parallel (3 x 2) 1-Slice-Per-WG 4-Pass 8-Bit IEEE-754 Radix Exact Median + Centered tau^2 ----
	// Dispatch: 3 x 2 x 1 workgroups of 16x16 threads (b = gl_WorkGroupID.x, ac = gl_WorkGroupID.y).
	// Replaces 24-iteration Torben bisection (25 global scans, 250 barriers) with 2-4 pass 256-bin radix select (~6x fewer scans!).
	// Output: eb_prior_out (3 x 2 RGBA32F: (b, actClass) -> vec4(U_prior, tauSq, validFlag, cellCount)).
	extern const char* const kPass2EbPriorReduceHeader = R"GLSL(
#define TD_EB_TILES ((TD_CW * TD_CH + 255) / 256)
shared uint td_eb_hist[256];
shared float td_eb_r0[256];
shared float td_eb_r1[256];
shared float td_eb_r2[256];
shared float td_eb_r3[256];
shared float td_eb_r4[256];
shared uint td_eb_u0[256];
shared uint td_eb_u1[256];
shared uint td_eb_cfg[8];
shared float td_eb_mean_raw;
shared float td_eb_tau_out;
shared float td_eb_p1cnt;
shared float td_eb_sum_se;
shared float td_eb_pos_sum;
shared float td_eb_pos_cnt;
)GLSL";

	extern const char* const kPass2EbPriorReduce = R"GLSL(
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
int slotX = int(gl_WorkGroupID.x);
int b = slotX % 3;
int refSlot = slotX / 3;
int ac = int(gl_WorkGroupID.y);
int targetTag = ac + 1;
int totalCells = TD_CW * TD_CH;

// Pass 0: count, sum(cRaw), sum(seSq) + top-byte (bits 31:24) histogram of non-negative IEEE-754 cClip.
td_eb_hist[tid] = 0u;
memoryBarrierShared();
barrier();

float locRaw = 0.0;
float locSe = 0.0;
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
        vec4 ev = texelFetch(eb_scratch, ivec2(b * TD_CW + cx, refSlot * TD_CH + cy), 0);
        if (int(round(ev.w)) == targetTag)
        {
            locRaw += ev.y;
            locSe += ev.z;
            locCnt += 1.0;
            float cv = max(0.0, ev.x);
            if (cv > 0.0)
            {
                locPosSum += cv;
                locPosCnt += 1.0;
            }
            uint bits = (cv == 0.0) ? 0u : floatBitsToUint(cv);
            atomicAdd(td_eb_hist[(bits >> 24u) & 255u], 1u);
        }
    }
}
td_eb_r0[tid] = locRaw;
td_eb_r1[tid] = locSe;
td_eb_r2[tid] = locCnt;
td_eb_r3[tid] = locPosSum;
td_eb_r4[tid] = locPosCnt;
memoryBarrierShared();
barrier();

if (lx == 0)
{
    int ro = ly * 16;
    float s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0, s4 = 0.0;
    for (int i = 0; i < 16; ++i)
    {
        s0 += td_eb_r0[ro + i];
        s1 += td_eb_r1[ro + i];
        s2 += td_eb_r2[ro + i];
        s3 += td_eb_r3[ro + i];
        s4 += td_eb_r4[ro + i];
    }
    td_eb_r0[ro] = s0;
    td_eb_r1[ro] = s1;
    td_eb_r2[ro] = s2;
    td_eb_r3[ro] = s3;
    td_eb_r4[ro] = s4;
}
memoryBarrierShared();
barrier();

if (tid == 0)
{
    float totRaw = 0.0, totSe = 0.0, totCnt = 0.0, totPosSum = 0.0, totPosCnt = 0.0;
    for (int r = 0; r < 16; ++r)
    {
        totRaw += td_eb_r0[r * 16];
        totSe += td_eb_r1[r * 16];
        totCnt += td_eb_r2[r * 16];
        totPosSum += td_eb_r3[r * 16];
        totPosCnt += td_eb_r4[r * 16];
    }
    int nInt = int(round(totCnt));
    td_eb_p1cnt = totCnt;
    td_eb_sum_se = totSe;
    td_eb_pos_sum = totPosSum;
    td_eb_pos_cnt = totPosCnt;
    td_eb_mean_raw = (totCnt > 0.5) ? (totRaw / totCnt) : 0.0;
    td_eb_tau_out = 0.0;
    td_eb_cfg[5] = uint(max(0, nInt));
    td_eb_cfg[6] = 0u;
    td_eb_cfg[7] = 0u;
    if (nInt >= 1)
    {
        // Pass 4 Fix 1: Exact median FIRST (unbiased on textured frames), Q3 fallback ONLY when median == 0 (1:1 CPU).
        uint nU = uint(nInt);
        uint posCntU = uint(max(0, int(round(totPosCnt))));
        uint zeroCnt = (posCntU <= nU) ? (nU - posCntU) : 0u;
        uint medLo = (nU - 1u) / 2u;
        uint medHi = nU / 2u;
        uint kLo = (zeroCnt <= medHi) ? medLo : ((3u * (nU - 1u)) / 4u);
        uint kHi = (zeroCnt <= medHi) ? medHi : ((3u * (nU - 1u) + 3u) / 4u);
        uint acc = 0u;
        uint bLo = 0u, bHi = 0u;
        uint rLo = 0u, rHi = 0u;
        bool fLo = false, fHi = false;
        for (uint i = 0u; i < 256u; ++i)
        {
            uint h = td_eb_hist[i];
            if (!fLo && acc + h > kLo) { bLo = i; rLo = kLo - acc; fLo = true; }
            if (!fHi && acc + h > kHi) { bHi = i; rHi = kHi - acc; fHi = true; break; }
            acc += h;
        }
        td_eb_cfg[0] = bLo << 24u;
        td_eb_cfg[1] = bHi << 24u;
        td_eb_cfg[2] = rLo;
        td_eb_cfg[3] = rHi;
        td_eb_cfg[4] = (bLo != bHi) ? 1u : 0u;
    }
    else
    {
        td_eb_cfg[0] = 0u; td_eb_cfg[1] = 0u; td_eb_cfg[2] = 0u; td_eb_cfg[3] = 0u;
        td_eb_cfg[4] = 2u;
    }
}
memoryBarrierShared();
barrier();

// Passes 1..3: bits [23:16], [15:8], [7:0] (Pass 1 also computes centered varRaw for tau^2).
float meanRaw = td_eb_mean_raw;
for (int pass = 1; pass <= 3; ++pass)
{
    uint state = td_eb_cfg[4];
    bool needScan = (pass == 1) || (state != 2u);
    if (state == 0u)
        td_eb_hist[tid] = 0u;
    memoryBarrierShared();
    barrier();

    uint shift = uint((3 - pass) * 8);
    uint prevMask = (pass == 1) ? 0xFF000000u : ((pass == 2) ? 0xFFFF0000u : 0xFFFFFF00u);
    uint prefLo = td_eb_cfg[0];
    uint prefHi = td_eb_cfg[1];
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
                vec4 ev = texelFetch(eb_scratch, ivec2(b * TD_CW + cx, refSlot * TD_CH + cy), 0);
                if (int(round(ev.w)) == targetTag)
                {
                    if (pass == 1)
                    {
                        float dr = ev.y - meanRaw;
                        locM2 += dr * dr;
                    }
                    if (state != 2u)
                    {
                        float cv = max(0.0, ev.x);
                        uint bits = (cv == 0.0) ? 0u : floatBitsToUint(cv);
                        uint pm = bits & prevMask;
                        if (state == 0u)
                        {
                            if (pm == prefLo)
                                atomicAdd(td_eb_hist[(bits >> shift) & 255u], 1u);
                        }
                        else
                        {
                            if (pm == prefLo) locMaxLo = max(locMaxLo, bits);
                            if (pm == prefHi) locMinHi = min(locMinHi, bits);
                        }
                    }
                }
            }
        }
    }
    td_eb_r0[tid] = locM2;
    td_eb_u0[tid] = locMaxLo;
    td_eb_u1[tid] = locMinHi;
    memoryBarrierShared();
    barrier();

    if (lx == 0 && (pass == 1 || state == 1u))
    {
        int ro = ly * 16;
        float sm = 0.0;
        uint mx = 0u;
        uint mn = 0xFFFFFFFFu;
        for (int i = 0; i < 16; ++i)
        {
            sm += td_eb_r0[ro + i];
            mx = max(mx, td_eb_u0[ro + i]);
            mn = min(mn, td_eb_u1[ro + i]);
        }
        td_eb_r0[ro] = sm;
        td_eb_u0[ro] = mx;
        td_eb_u1[ro] = mn;
    }
    memoryBarrierShared();
    barrier();

    if (tid == 0)
    {
        if (pass == 1 && td_eb_cfg[5] >= 2u)
        {
            float totM2 = 0.0;
            for (int r = 0; r < 16; ++r)
                totM2 += td_eb_r0[r * 16];
            float p1Cnt = td_eb_p1cnt;
            float varRaw = max(0.0, totM2 / (p1Cnt - 1.0));
            float meanSe = td_eb_sum_se / p1Cnt;
            td_eb_tau_out = max(0.0, varRaw - meanSe);
        }
        if (state == 1u)
        {
            uint gMax = 0u;
            uint gMin = 0xFFFFFFFFu;
            for (int r = 0; r < 16; ++r)
            {
                gMax = max(gMax, td_eb_u0[r * 16]);
                gMin = min(gMin, td_eb_u1[r * 16]);
            }
            td_eb_cfg[6] = gMax;
            td_eb_cfg[7] = gMin;
            td_eb_cfg[4] = 2u;
        }
        else if (state == 0u)
        {
            uint kLo = td_eb_cfg[2];
            uint kHi = td_eb_cfg[3];
            uint acc = 0u;
            uint bLo = 0u, bHi = 0u;
            uint rLo = 0u, rHi = 0u;
            bool fLo = false, fHi = false;
            for (uint i = 0u; i < 256u; ++i)
            {
                uint h = td_eb_hist[i];
                if (!fLo && acc + h > kLo) { bLo = i; rLo = kLo - acc; fLo = true; }
                if (!fHi && acc + h > kHi) { bHi = i; rHi = kHi - acc; fHi = true; break; }
                acc += h;
            }
            uint newLo = prefLo | (bLo << shift);
            uint newHi = prefLo | (bHi << shift);
            td_eb_cfg[0] = newLo;
            td_eb_cfg[1] = newHi;
            td_eb_cfg[2] = rLo;
            td_eb_cfg[3] = rHi;
            if (pass == 3)
            {
                td_eb_cfg[6] = newLo;
                td_eb_cfg[7] = newHi;
                td_eb_cfg[4] = 2u;
            }
            else if (bLo != bHi)
            {
                td_eb_cfg[4] = 1u;
            }
        }
    }
    memoryBarrierShared();
    barrier();
}

if (tid == 0)
{
    float p1Cnt = td_eb_p1cnt;
    float outU = (td_eb_cfg[5] >= 1u)
        ? (0.5 * (uintBitsToFloat(td_eb_cfg[6]) + uintBitsToFloat(td_eb_cfg[7])))
        : 0.0;
    if (outU <= TD_NUM_FLOOR && td_eb_pos_cnt > 0.5)
        outU = td_eb_pos_sum / td_eb_pos_cnt;
    imageStore(eb_prior_out, ivec2(slotX, ac), vec4(max(0.0, outU), td_eb_tau_out, (p1Cnt > 0.5) ? 1.0 : 0.0, p1Cnt));
}
)GLSL";

	// Tiny cell-stats snapshot copy for optional default-OFF 2-frame same-role stats-only pooling (TD-U4 / D4(b)).
	extern const char* const kPass2CopyCellStats = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= 3 * TD_CW || p.y >= 3 * TD_CH)
    return;
imageStore(dst_stats, p, texelFetch(src_stats, p, 0));
)GLSL";

	// Tiny 3*cw x ch cell-weights copy so Plan 6.6 chroma reuse_luma reads a lifetime-safe persistent texture (CHR-HIGH-3).
	extern const char* const kPass2CopyCellWeights = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= 3 * TD_CW || p.y >= TD_CH)
    return;
imageStore(dst_weights, p, texelFetch(src_weights, p, 0));
)GLSL";

	// Tiny full-res R32F plane copy for single-resample anchored carry peak snapshots (UPG-BLKR-3).
	extern const char* const kPassCopyPlaneR32 = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_W || p.y >= TD_H)
    return;
imageStore(dst_plane, p, vec4(texelFetch(src_plane, p, 0).x, 0.0, 0.0, 0.0));
)GLSL";

	// Pass 3C: Initialize per-cell DPB bank precision map (cw x ch R32F: 1 / max(baseQuantVar, cellTotalU)).
	extern const char* const kPassDpbInitPrecision = R"GLSL(
ivec2 cell = ivec2(gl_GlobalInvocationID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;
float u0 = (u_has_cell_u > 0.5) ? max(0.0, texelFetch(cell_weights, ivec2(TD_CW + cell.x, cell.y), 0).w) : 0.0;
float u1 = (u_has_cell_u > 0.5) ? max(0.0, texelFetch(cell_weights, ivec2(2 * TD_CW + cell.x, cell.y), 0).w) : 0.0;
float u2 = (u_has_cell_u > 0.5) ? max(0.0, texelFetch(cell_diag_c, ivec2(2 * TD_CW + cell.x, cell.y), 0).w) : 0.0;
float totU = max(TD_BASE_QUANT_VAR, u0 + u1 + u2);
float pNew = (totU > TD_NUM_FLOOR) ? (1.0 / totU) : 1.0;
imageStore(anchor_prec_out, cell, vec4(pNew, 0.0, 0.0, 0.0));
)GLSL";

	// Pass 3C: Progressive multi-keyframe precision-weighted (1/sigma^2) grain-free Kalman bank update.
	// Dispatch: ceil(TD_W / 16) x ceil(TD_H / 16), group 16x16 (<= 10 SRVs, 2 UAVs, 0 LDS).
	// Reads warped previous bank from ref_bands[ancIdx] (exact L+M+H partition of unity -> ZERO extra warp & ZERO aliasing!)
	// and cur_clean (dstOutClean, strictly grain-free!), writing updated anchor_clean_out + anchor_prec_out.
	extern const char* const kPassDpbKalmanUpdate = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_W || p.y >= TD_H)
    return;
int cx = min(TD_CW - 1, p.x / TD_CELL_PX);
int cy = min(TD_CH - 1, p.y / TD_CELL_PX);
ivec2 cell = ivec2(cx, cy);
int ancIdx = int(round(u_anchor_ref_idx));
float curVal = texelFetch(cur_clean, p, 0).x;

float u0 = max(0.0, texelFetch(cell_weights, ivec2(TD_CW + cx, cy), 0).w);
float u1 = max(0.0, texelFetch(cell_weights, ivec2(2 * TD_CW + cx, cy), 0).w);
float u2 = max(0.0, texelFetch(cell_diag_c, ivec2(2 * TD_CW + cx, cy), 0).w);
float totU = max(TD_BASE_QUANT_VAR, u0 + u1 + u2);
float pNew = (totU > TD_NUM_FLOOR) ? (1.0 / totU) : 1.0;
float pOld = max(0.0, texelFetch(anchor_prec_in, cell, 0).x);

vec2 driftInfo = texelFetch(cell_drift, cell, 0).xy;
vec4 df = texelFetch(cell_diag_flags, cell, 0);
float mGateL = texelFetch(motion_gate, ivec2(ancIdx * TD_CW + cx, cy), 0).x;
bool barred = (driftInfo.y > 0.5) || (driftInfo.x > TD_ANCHOR_DRIFT_BAR_PX);
bool voterVetoed = ((int(round(df.w)) & 2) != 0);
bool focusVeto = (df.x > 0.5);
bool agreed = !barred && !voterVetoed && !focusVeto && (mGateL > 0.5) && (pOld > 0.0);

float outVal = curVal;
float outPrec = pNew;
int ax0 = int(round(u_ax0)), ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1)), ay1 = int(round(u_ay1));
bool inActive = (p.x >= ax0 && p.x < ax1 && p.y >= ay0 && p.y < ay1);

if (agreed && inActive)
{
    uint pf = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
    if ((td_unpack_ref_flags(pf, ancIdx) & 1) != 0)
    {
        ivec4 halfActive = ivec4(int(round(u_hax0)), int(round(u_hay0)), int(round(u_hax1)), int(round(u_hay1)));
#if defined(TD_KALMAN_DIRECT_WARP) && TD_KALMAN_DIRECT_WARP
        float ancVal = td_unpack_band_l(texelFetch(warped_anchor_clean, p, 0).x);
#elif TD_COMPACT_BANDS
        vec2 rMh = td_unpack_band_mh(texelFetch(ref_bands_mh_anc, p, 0).xy);
        float ancVal = rMh.x + rMh.y;
#else
        vec4 rB = texelFetch(ref_bands_anc, p, 0);
        float ancVal = rB.x + rB.y + rB.z;
#endif
        if (!td_is_bad(ancVal))
        {
            float alpha = pNew / (pOld + pNew);
            outVal = (1.0 - alpha) * ancVal + alpha * curVal;
            outPrec = min(u_max_bank_prec, pOld + pNew);
        }
    }
}
imageStore(anchor_clean_out, p, vec4(outVal, 0.0, 0.0, 0.0));
if (p.x == cx * TD_CELL_PX && p.y == cy * TD_CELL_PX)
{
    imageStore(anchor_prec_out, cell, vec4(outPrec, agreed ? 1.0 : 0.0, 0.0, 0.0));
}
)GLSL";

	// Split kPass2MergeAndSolve into Part1 + Part2 (UPG-MED-1: stay well below MSVC C2026 16,380 B limit!).
	extern const char* const kPass2MergeAndSolvePart1a = R"GLSL(
ivec2 cell = ivec2(gl_GlobalInvocationID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;

int K = int(round(u_k));
int estMode = int(round(u_estimator));
bool enableEbShrink = (u_enable_eb_shrink > 0.5);
bool mergePrevStats = (u_merge_prev_stats > 0.5);

vec4 fInfo = texelFetch(cell_focus, cell, 0);
int fFlags = int(round(fInfo.x));
bool focusChange = ((fFlags & 1) != 0);
bool isDefocused = ((fFlags & 2) != 0);
bool expFocusChange = ((fFlags & 4) != 0);
bool opticalDefoc = ((fFlags & 8) != 0);
bool bokehAllowL = (u_bokeh_mode > 0.5);
bool enableRegionTailoring = (u_enable_region_tailoring > 0.5);
bool enableRegionDeband = (u_enable_region_deband > 0.5);
float bokehMatchDelta = max(0.0, u_bokeh_match_delta);
bool anyRegionFeature = enableRegionTailoring || (bokehMatchDelta > 0.0) || enableRegionDeband;
float cellOwnGrainVar = max(0.0, fInfo.y);
float spatialDetailRms = fInfo.z;
bool isFace = (fInfo.w > 0.5);

bool cellNonFinite = ((fFlags & (32 | 128)) != 0);
bool cellOverlay = (K > 0);
bool cellStepScaleBad = false;
bool cellSingular = false;
bool cellSingleRefA2 = false;

for (int k = 0; k < K; ++k)
{
    float mgZ = texelFetch(motion_gate, ivec2(k * TD_CW + cell.x, cell.y), 0).z;
    if (mgZ > 0.5)
    {
        cellNonFinite = true;
        cellOverlay = false;
    }
    else if (!(mgZ < -0.5))
    {
        cellOverlay = false;
    }
}

vec4 priorTexel = texelFetch(cell_prior, cell, 0);
float rawGv = priorTexel.x;
float cellRetGVar = 0.0;
if (td_is_bad(rawGv) || rawGv < 0.0)
{
    cellNonFinite = true;
}
else
{
    cellRetGVar = rawGv;
}

float rawStepScale = (u_cell_prior_has_step_scale > 0.5) ? priorTexel.z : 1.0;
float cellStepScale = 0.0;
if (td_is_bad(rawStepScale) || !(rawStepScale > 0.0))
{
    cellNonFinite = true;
    cellStepScaleBad = true;
}
else
{
    cellStepScale = clamp(rawStepScale, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX);
}
float cellStepScaleSq = cellStepScale * cellStepScale;

vec2 cellLumaStat = texelFetch(cell_stats, ivec2(cell.x, 2 * TD_CH + cell.y), 0).zw;
float cellMeanCleanY = cellLumaStat.x;
float cellStdCleanY = cellLumaStat.y;

// Stage A4-1: Continuous per-cell region descriptors (P11 pre-evaluated in Pass 2A, plus P12/kEdgeMap/P10g).
bool cellRegNonFinite = ((fFlags & 32) != 0);
if (cellRegNonFinite)
    cellNonFinite = true;
float regFocusConf = 1.0;
float regTexDensity = 0.0;
float regEdgeStrength = 0.0;
float regP10gShare = 0.0;
bool regCurOutOfFocus = isDefocused || opticalDefoc;
float regFocusDelta0 = 0.0, regFocusDelta1 = 0.0, regFocusDelta2 = 0.0;
#if TD_NEED_REGION_AUX
int regEffMaskL = 0;
int regEffMaskMH = 0;
int regEffMaskH = 0;
if (anyRegionFeature)
{
    if ((fFlags & 32) != 0)
        cellRegNonFinite = true;
    regCurOutOfFocus = ((fFlags & 16) != 0);
    vec4 fAux = texelFetch(cell_region_aux, ivec2(cell.x, cell.y), 0);
    vec4 eAux = texelFetch(cell_region_aux, ivec2(TD_CW + cell.x, cell.y), 0);
    regFocusConf = fAux.x;
    regFocusDelta0 = fAux.y;
    regFocusDelta1 = fAux.z;
    regFocusDelta2 = fAux.w;
    int regPackedMasks = int(round(eAux.x));
    regEffMaskL = regPackedMasks & 7;
    regEffMaskMH = (regPackedMasks >> 3) & 7;
    regEffMaskH = (regPackedMasks >> 12) & 7;
    float curEnergyAux = eAux.y;

    vec4 extP = (u_has_region_priors > 0.5) ? texelFetch(region_priors_in, cell, 0) : vec4(-1.0);
    if (u_has_region_priors > 0.5 && (td_is_bad(extP.x) || td_is_bad(extP.y)))
        cellRegNonFinite = true;
    if (cellRegNonFinite)
        cellNonFinite = true;

    float stepSqEff = (cellStepScaleSq > 0.0) ? cellStepScaleSq : 1.0;
    float effNoiseV = max(TD_BASE_QUANT_VAR, (u_a2_valid > 0.5) ? max(0.0, u_a2_total_var) : 0.0);
    float gainMD3 = TD_GAIN_MID + TD_GAIN_D3;

    if (!td_is_bad(extP.x) && extP.x >= 0.0)
    {
        regTexDensity = clamp(extP.x, 0.0, 1.0);
    }
    else
    {
        float curMVarR = max(0.0, texelFetch(cell_stats, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0).z);
        float curHVarR = spatialDetailRms * spatialDetailRms;
        float cleanMR = max(0.0, curMVarR - cellRetGVar * TD_GAIN_MID * u_psd_mid);
        float cleanHR = max(0.0, curHVarR - cellRetGVar * TD_GAIN_FINE * u_psd_fine);
        float texFloor = 2.0 * (TD_GAIN_MID + TD_GAIN_FINE) * effNoiseV * stepSqEff;
        regTexDensity = td_smoothstep_c1(0.5 * texFloor, 2.0 * texFloor, cleanMR + cleanHR);
    }

    if (!td_is_bad(extP.y) && extP.y >= 0.0)
    {
        regEdgeStrength = clamp(extP.y, 0.0, 1.0);
    }
    else
    {
        float md3NV = gainMD3 * effNoiseV * stepSqEff;
        float edgeFloor = sqrt(max(TD_NUM_FLOOR, md3NV));
        float edgeProxy = sqrt(max(0.0, curEnergyAux - md3NV));
        regEdgeStrength = td_smoothstep_c1(edgeFloor, 3.0 * edgeFloor, edgeProxy);
    }

    regP10gShare = td_smoothstep_c1(0.5 * TD_BASE_QUANT_VAR, 9.0 * TD_BASE_QUANT_VAR, cellOwnGrainVar + cellRetGVar);
}
#endif
float regBandGain0 = 1.0;
float regBandGain1 = enableRegionTailoring ? regFocusConf : 1.0;
float regBandGain2 = enableRegionTailoring ? (regFocusConf * (1.0 - regP10gShare * (1.0 - regTexDensity))) : 1.0;

float cellWeightSumAll = 0.0;
float midWeightSum = 0.0;
float cellResEnergy = 0.0;
int activeBandBits = 0;
float cellDebandAddedShare = 0.0;
float cellDebandQuantStep = 0.0;
vec4 diagB1Out = vec4(0.0);
vec4 bandW[3];
bandW[0] = vec4(0.0);
bandW[1] = vec4(0.0);
bandW[2] = vec4(0.0);
float bandU[3];
bandU[0] = 0.0;
bandU[1] = 0.0;
bandU[2] = 0.0;

int p2bAncIdx = int(round(u_anchor_ref_idx));
bool p2bAncBarred = (u_has_cell_drift > 0.5) && (p2bAncIdx >= 0) && (texelFetch(cell_drift, cell, 0).y > 0.5);
float cellDpbVoterGate = 1.0;
bool cellDpbVoterVetoed = false;
vec4 refE_M = texelFetch(cell_ref_energy, ivec2(cell.x, cell.y), 0);
vec4 refE_H = texelFetch(cell_ref_energy, ivec2(TD_CW + cell.x, cell.y), 0);
float bokehFocusConf = refE_H.w;
bool rtLmOnly = (u_realtime_lm_only > 0.5);
bool refBlurrierM0 = false;
bool refBlurrierM1 = false;
bool refBlurrierM2 = false;
float ownCM[3][3];
for (int oi = 0; oi < 3; ++oi) for (int oj = 0; oj < 3; ++oj) ownCM[oi][oj] = 0.0;
bool hasOwnCM = false;
{
    vec4 mT0 = texelFetch(cell_stats, ivec2(TD_CW + cell.x, cell.y), 0);
    if (mT0.x > 0.5)
    {
        vec4 mT1 = texelFetch(cell_stats, ivec2(TD_CW + cell.x, TD_CH + cell.y), 0);
        vec4 mT2 = texelFetch(cell_stats, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0);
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
            float curMVm = max(0.0, mT2.z);
            float effRetGM = cellRetGVar * td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, cellOwnGrainVar + cellRetGVar);
            float gTermM = effRetGM * TD_GAIN_MID * u_psd_mid;
            float gTermHM = effRetGM * TD_GAIN_FINE * u_psd_fine;
            float effBlurNoiseM = max(2.0 * TD_BASE_QUANT_VAR, (u_a2_valid > 0.5) ? max(0.0, u_a2_total_var) : 0.0);
            float qMarginM = effBlurNoiseM * TD_GAIN_MID * cellStepScaleSq;
            float nEffOwnM = td_effective_samples_for_band(1, mT0.x);
            float curCleanHM = max(0.0, spatialDetailRms * spatialDetailRms - gTermHM);
            bool asym2bInit = (u_enable_asym_blind_c > 0.5);
            vec3 ownDh2b = vec3(0.0);
            float qMarginHM = effBlurNoiseM * TD_GAIN_FINE * cellStepScaleSq;
            if (asym2bInit)
            {
                vec4 hT0 = texelFetch(cell_stats, ivec2(2 * TD_CW + cell.x, cell.y), 0);
                if (hT0.x > 0.5)
                {
                    vec4 hT1 = texelFetch(cell_stats, ivec2(2 * TD_CW + cell.x, TD_CH + cell.y), 0);
                    vec4 hT2 = texelFetch(cell_stats, ivec2(2 * TD_CW + cell.x, 2 * TD_CH + cell.y), 0);
                    float invNh = 1.0 / hT0.x;
                    ownDh2b = vec3(
                        max(0.0, hT1.x * invNh + hT0.y * hT0.y),
                        max(0.0, hT1.w * invNh + hT0.z * hT0.z),
                        max(0.0, hT2.y * invNh + hT0.w * hT0.w));
                }
            }
            if (K > 0 && !td_is_exact_copy(0) && texelFetch(motion_gate, ivec2(cell.x, cell.y), 0).y > 0.0)
            {
                vec2 mv0 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(0), 0, 2) * TD_CW + cell.x, cell.y), 0).xy;
                float wgM0 = td_band_warp_gain(1, mv0), wgH0 = td_band_warp_gain(2, mv0);
                bool hAtt0 = (max(0.0, refE_H.x - gTermHM) < wgH0 * curCleanHM) ||
                             (asym2bInit && (((refE_H.x - wgH0 * spatialDetailRms * spatialDetailRms) - ownDh2b.x) <= qMarginHM));
                refBlurrierM0 = hAtt0 && td_ref_spatially_blurrier(curMVm, refE_M.x, ownDm.x, gTermM, qMarginM, nEffOwnM, wgM0);
            }
            if (K > 1 && !td_is_exact_copy(1) && texelFetch(motion_gate, ivec2(TD_CW + cell.x, cell.y), 0).y > 0.0)
            {
                vec2 mv1 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(1), 0, 2) * TD_CW + cell.x, cell.y), 0).xy;
                float wgM1 = td_band_warp_gain(1, mv1), wgH1 = td_band_warp_gain(2, mv1);
                bool hAtt1 = (max(0.0, refE_H.y - gTermHM) < wgH1 * curCleanHM) ||
                             (asym2bInit && (((refE_H.y - wgH1 * spatialDetailRms * spatialDetailRms) - ownDh2b.y) <= qMarginHM));
                refBlurrierM1 = hAtt1 && td_ref_spatially_blurrier(curMVm, refE_M.y, ownDm.y, gTermM, qMarginM, nEffOwnM, wgM1);
            }
            if (K > 2 && !td_is_exact_copy(2) && texelFetch(motion_gate, ivec2(2 * TD_CW + cell.x, cell.y), 0).y > 0.0)
            {
                vec2 mv2 = texelFetch(motion_vec, ivec2(clamp(td_p2b_motion_slot(2), 0, 2) * TD_CW + cell.x, cell.y), 0).xy;
                float wgM2 = td_band_warp_gain(1, mv2), wgH2 = td_band_warp_gain(2, mv2);
                bool hAtt2 = (max(0.0, refE_H.z - gTermHM) < wgH2 * curCleanHM) ||
                             (asym2bInit && (((refE_H.z - wgH2 * spatialDetailRms * spatialDetailRms) - ownDh2b.z) <= qMarginHM));
                refBlurrierM2 = hAtt2 && td_ref_spatially_blurrier(curMVm, refE_M.z, ownDm.z, gTermM, qMarginM, nEffOwnM, wgM2);
            }
        }
    }
}
)GLSL";

	extern const char* const kPass2MergeAndSolvePart1b = R"GLSL(
for (int b = 0; b < 3; ++b)
{
    if (rtLmOnly && b == 2)
    {
        bandW[2] = vec4(0.0);
        bandU[2] = 0.0;
        imageStore(cell_diag_c, ivec2(2 * TD_CW + cell.x, cell.y), vec4(0.0));
        continue;
    }
#if TD_NEED_REGION_AUX
    int centerMask = (b == 0) ? regEffMaskL : ((b == 1) ? regEffMaskMH : regEffMaskH);
#else
    bool focusVetoB = focusChange || (isDefocused && (b >= ((u_bokeh_mode > 1.5) ? 2 : 1) || !bokehAllowL)) ||
                      (b == 2 && u_skip_fine_in_bokeh > 0.5 && bokehFocusConf <= TD_NUM_FLOOR);
    int centerMask = 0;
    if (!focusVetoB)
    {
        for (int kk = 0; kk < K; ++kk)
        {
            if (kk == p2bAncIdx && p2bAncBarred) continue;
            vec4 mgK = texelFetch(motion_gate, ivec2(kk * TD_CW + cell.x, cell.y), 0);
            float mGK = (b == 0) ? mgK.x : ((b == 1) ? mgK.y : mgK.w);
            if (mGK > 0.0) centerMask |= (1 << kk);
        }
    }
#endif
    int bandPoolR = (b == 0) ? int(round(u_pool_r_l)) : ((b == 1) ? int(round(u_pool_r_m)) : int(round(u_pool_r_h)));
    float nPool = 0.0;
    vec3 muPool = vec3(0.0);
    float s00 = 0.0, s01 = 0.0, s02 = 0.0, s11 = 0.0, s12 = 0.0, s22 = 0.0;
    bool hasOwnStats = false;
    vec3 ownDiag = vec3(0.0);
    float ownN = 0.0;
    float centerTrace = 0.0;

    if (centerMask != 0)
    {
        vec4 cT0 = texelFetch(cell_stats, ivec2(b * TD_CW + cell.x, cell.y), 0);
        if (cT0.x > 0.5)
        {
            vec4 cT1 = texelFetch(cell_stats, ivec2(b * TD_CW + cell.x, TD_CH + cell.y), 0);
            vec4 cT2 = texelFetch(cell_stats, ivec2(b * TD_CW + cell.x, 2 * TD_CH + cell.y), 0);
            float invC0 = 1.0 / cT0.x;
            ownDiag = vec3(
                max(0.0, cT1.x * invC0 + cT0.y * cT0.y),
                max(0.0, cT1.w * invC0 + cT0.z * cT0.z),
                max(0.0, cT2.y * invC0 + cT0.w * cT0.w));
            ownN = cT0.x;
            hasOwnStats = true;
            if (b == 2)
            {
                if ((centerMask & 1) != 0) centerTrace += ownDiag.x;
                if ((centerMask & 2) != 0) centerTrace += ownDiag.y;
                if ((centerMask & 4) != 0) centerTrace += ownDiag.z;
            }
        }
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
#if TD_NEED_REGION_AUX
                if (u_has_region_priors > 0.5)
                {
                    vec4 nExtP = texelFetch(region_priors_in, ivec2(ncx, ncy), 0);
                    if (td_is_bad(nExtP.x) || td_is_bad(nExtP.y)) continue;
                }
#endif
                vec4 t0 = texelFetch(cell_stats, ivec2(b * TD_CW + ncx, ncy), 0);
                float nc = t0.x;
                if (nc <= 0.5) continue;
                vec4 t2full = texelFetch(cell_stats, ivec2(b * TD_CW + ncx, 2 * TD_CH + ncy), 0);
                int nbrMask = (b == 0)
                    ? int(round(texelFetch(cell_stats, ivec2(2 * TD_CW + ncx, 2 * TD_CH + ncy), 0).z))
                    : int(round(t2full.w));
                if ((nbrMask & centerMask) != centerMask) continue;
                vec3 muc = t0.yzw;
                vec4 t1 = texelFetch(cell_stats, ivec2(b * TD_CW + ncx, TD_CH + ncy), 0);
                vec2 t2 = t2full.xy;
                if ((dx != 0 || dy != 0) && centerTrace > 0.0)
                {
                    float invNc = 1.0 / nc;
                    float nTr = 0.0;
                    if ((centerMask & 1) != 0) nTr += max(0.0, t1.x * invNc + muc.x * muc.x);
                    if ((centerMask & 2) != 0) nTr += max(0.0, t1.w * invNc + muc.y * muc.y);
                    if ((centerMask & 4) != 0) nTr += max(0.0, t2.y * invNc + muc.z * muc.z);
                    if (nTr > 9.0 * centerTrace) continue;
                }

                // Exact Chan-Pebay parallel second-moment merge (zero catastrophic cancellation).
                if (nPool <= 0.5)
                {
                    nPool = nc;
                    muPool = muc;
                    s00 = t1.x; s01 = t1.y; s02 = t1.z; s11 = t1.w;
                    s12 = t2.x; s22 = t2.y;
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

    // Optional default-OFF 2-frame same-role statistics-only pooling (TD-U4 / Owner D4(b) / UPG-MED-2):
    // merges ONLY cell statistics from the previous same-role frame on low-motion cells (|v| < 0.5 * TD_CELL_PX).
    bool lowMotionForMerge = mergePrevStats && (centerMask != 0);
    if (lowMotionForMerge)
    {
        float maxSpd = 0.5 * float(TD_CELL_PX);
        for (int kk = 0; kk < K; ++kk)
        {
            int slot = clamp(td_p2b_motion_slot(kk), 0, 2);
            vec2 mv = texelFetch(motion_vec, ivec2(slot * TD_CW + cell.x, cell.y), 0).xy;
            if (td_is_bad(mv.x) || td_is_bad(mv.y) || length(mv) >= maxSpd)
            {
                lowMotionForMerge = false;
                break;
            }
        }
    }
    if (lowMotionForMerge && nPool > 0.5)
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
                vec4 pt0 = texelFetch(prev_cell_stats, ivec2(b * TD_CW + ncx, ncy), 0);
                float pnc = pt0.x;
                if (pnc <= 0.5) continue;
                vec4 pt2full = texelFetch(prev_cell_stats, ivec2(b * TD_CW + ncx, 2 * TD_CH + ncy), 0);
                int pNbrMask = (b == 0)
                    ? int(round(texelFetch(prev_cell_stats, ivec2(2 * TD_CW + ncx, 2 * TD_CH + ncy), 0).z))
                    : int(round(pt2full.w));
                if ((pNbrMask & centerMask) != centerMask) continue;
                vec3 pmuc = pt0.yzw;
                vec4 pt1 = texelFetch(prev_cell_stats, ivec2(b * TD_CW + ncx, TD_CH + ncy), 0);
                vec2 pt2 = pt2full.xy;
                if ((dx != 0 || dy != 0) && centerTrace > 0.0)
                {
                    float invPnc = 1.0 / pnc;
                    float pTr = 0.0;
                    if ((centerMask & 1) != 0) pTr += max(0.0, pt1.x * invPnc + pmuc.x * pmuc.x);
                    if ((centerMask & 2) != 0) pTr += max(0.0, pt1.w * invPnc + pmuc.y * pmuc.y);
                    if ((centerMask & 4) != 0) pTr += max(0.0, pt2.y * invPnc + pmuc.z * pmuc.z);
                    if (pTr > 9.0 * centerTrace) continue;
                }
                float nNew = nPool + pnc;
                vec3 d = pmuc - muPool;
                float w = (nPool * pnc) / nNew;
                muPool += d * (pnc / nNew);
                s00 += pt1.x + d.x * d.x * w;
                s01 += pt1.y + d.x * d.y * w;
                s02 += pt1.z + d.x * d.z * w;
                s11 += pt1.w + d.y * d.y * w;
                s12 += pt2.x + d.y * d.z * w;
                s22 += pt2.y + d.z * d.z * w;
                nPool = nNew;
            }
        }
    }
)GLSL";

	extern const char* const kPass2MergeAndSolvePart2a = R"GLSL(
    vec4 wOut = vec4(0.0);
    vec4 diagOut = vec4(0.0);

    // Pass-1 Face / Non-Rigid Mask (H13, plan Q2 / s1.3 L127) + PROD-9.1 non-finite cell isolation:
    if (!isFace && !cellNonFinite && !cellRegNonFinite && !cellStepScaleBad && nPool > 0.5)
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

        diagOut.x = (K > 0) ? (hasOwnStats ? min(ownDiag.x, C[0][0]) : C[0][0]) : 0.0;
        diagOut.y = (K > 1) ? (hasOwnStats ? min(ownDiag.y, C[1][1]) : C[1][1]) : 0.0;
        diagOut.z = (K > 2) ? (hasOwnStats ? min(ownDiag.z, C[2][2]) : C[2][2]) : 0.0;

        float bGain = td_band_gain(b);
        float psdScale = td_psd_scale(b);
        float curHVar = spatialDetailRms * spatialDetailRms;
        bool useSubpixelH = (u_enable_subpixel_h_debias > 0.5) && (b >= 1);
        vec2 refMv[3];
        refMv[0] = vec2(0.0); refMv[1] = vec2(0.0); refMv[2] = vec2(0.0);
        if (b >= 1)
        {
            for (int kk = 0; kk < K; ++kk)
            {
                int slot = clamp(td_p2b_motion_slot(kk), 0, 2);
                refMv[kk] = texelFetch(motion_vec, ivec2(slot * TD_CW + cell.x, cell.y), 0).xy;
            }
        }
        float curMVar = max(0.0, texelFetch(cell_stats, ivec2(TD_CW + cell.x, 2 * TD_CH + cell.y), 0).z);
        float effRetGVar = cellRetGVar * td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, cellOwnGrainVar + cellRetGVar);
        float cleanTexMH = max(0.0, curMVar - effRetGVar * TD_GAIN_MID * u_psd_mid) +
                           max(0.0, curHVar - effRetGVar * TD_GAIN_FINE * u_psd_fine);
        int cellAc = (cleanTexMH > u_activity_tex_floor) ? 1 : 0;
        vec4 ebInfo0 = texelFetch(eb_prior, ivec2(b, 0), 0);
        vec4 ebInfo1 = texelFetch(eb_prior, ivec2(b, 1), 0);
        vec4 ebInfo = (cellAc == 1) ? ebInfo1 : ebInfo0;
        float ebPriorU = enableRegionTailoring
            ? mix(max(0.0, ebInfo0.x), max(0.0, ebInfo1.x), regTexDensity)
            : max(0.0, ebInfo.x);
        float ebTauSq = enableRegionTailoring
            ? mix(max(0.0, ebInfo0.y), max(0.0, ebInfo1.y), regTexDensity)
            : max(0.0, ebInfo.y);
        bool ebValid = (ebInfo.z > 0.5);
        bool asymBlindC = (u_enable_asym_blind_c > 0.5);
        bool anyEbValid = ebValid;
        float voterEbPriorU = ebValid ? max(0.0, ebInfo.x) : 0.0;
        if (asymBlindC)
        {
            anyEbValid = false;
            voterEbPriorU = 0.0;
            int ancIdxEbV = int(round(u_anchor_ref_idx));
            for (int rk = 0; rk < K; ++rk)
            {
                int rs = (rk == ancIdxEbV) ? 3 : min(td_ref_role(rk), 3);
                vec4 ebR = texelFetch(eb_prior, ivec2(rs * 3 + b, cellAc), 0);
                if (ebR.z > 0.5)
                {
                    anyEbValid = true;
                    voterEbPriorU = max(voterEbPriorU, max(0.0, ebR.x));
                }
            }
        }
        bool useA2ePrior = (u_use_a2e_prior > 0.5) && ebValid;
        float nEff = td_effective_samples_for_band(b, nPool);

        // Pass 3C Layer 1: Coarse-band (L) 2-vs-1 Agreement Voter BEFORE solving QP (1:1 CPU/GPU parity).
        int ancRefIdx = int(round(u_anchor_ref_idx));
        vec2 driftCell = (u_has_cell_drift > 0.5) ? texelFetch(cell_drift, cell, 0).xy : vec2(0.0);
        bool ancBarred = (ancRefIdx >= 0) && (driftCell.y > 0.5);
        if (b == 0 && u_enable_dpb_bank_v2 > 0.5 && u_enable_dpb_voter > 0.5 && ancRefIdx >= 0)
        {
            float ancGateL = ancBarred ? 0.0 : texelFetch(motion_gate, ivec2(ancRefIdx * TD_CW + cell.x, cell.y), 0).x;
            if (ancGateL > 0.0)
            {
                if (focusChange || expFocusChange || driftCell.x > TD_ANCHOR_DRIFT_BAR_PX)
                {
                    cellDpbVoterGate = 0.0;
                }
                else
                {
                    float rmsLocalL = 0.0;
                    int localPeakCnt = 0;
                    for (int lk = 0; lk < K; ++lk)
                    {
                        if (lk == ancRefIdx || td_ref_role(lk) == 3)
                            continue;
                        if (texelFetch(motion_gate, ivec2(lk * TD_CW + cell.x, cell.y), 0).x > 0.0)
                        {
                            float dLoc = sqrt(max(0.0, C[lk][lk]));
                            if (localPeakCnt == 0 || dLoc > rmsLocalL)
                                rmsLocalL = dLoc;
                            localPeakCnt += 1;
                        }
                    }
                    if (localPeakCnt > 0)
                    {
                        float priorL = anyEbValid ? voterEbPriorU
                            : ((u_a2_valid > 0.5) ? (u_a2_total_var * cellStepScaleSq * TD_GAIN_LOW) : 0.0);
                        float sigmaL = sqrt(max(TD_BASE_QUANT_VAR * TD_GAIN_LOW, priorL));
                        float rmsCarryL = sqrt(max(0.0, C[ancRefIdx][ancRefIdx]));
                        float excess = rmsCarryL - 2.0 * rmsLocalL;
                        cellDpbVoterGate = 1.0 - td_smoothstep_c1(2.0 * sigmaL, 3.0 * sigmaL, excess);
                    }
                }
                if (cellDpbVoterGate < 1.0 - 1e-6)
                    cellDpbVoterVetoed = true;
            }
        }

        // RED-BUG-7b + Stage A4-1 + Pass 3C voter: Compute per-ref effective gate BEFORE A1/QP
        // so barred, occluded, voter-vetoed, or rack-focus-mismatched refs NEVER distort C^-1 or steal simplex weight!
        float cellMGate[3];
        cellMGate[0] = 0.0; cellMGate[1] = 0.0; cellMGate[2] = 0.0;
        int cellActMask = 0;
        for (int k = 0; k < K; ++k)
        {
            vec4 mg = texelFetch(motion_gate, ivec2(k * TD_CW + cell.x, cell.y), 0);
            float mGate = (b == 0) ? mg.x : ((b == 1) ? mg.y : mg.w);
            if (k == ancRefIdx && ancBarred)
                mGate = 0.0;
            if (u_enable_dpb_bank_v2 > 0.5 && k == ancRefIdx)
            {
                mGate *= cellDpbVoterGate;
            }
            if (bokehMatchDelta > 0.0)
            {
                int oofMinBand = (u_bokeh_mode > 1.5) ? 2 : 1;
                if (expFocusChange || (regCurOutOfFocus && b >= oofMinBand))
                {
                    mGate = 0.0;
                }
                else
                {
                    float fDeltaK = (k == 0) ? regFocusDelta0 : ((k == 1) ? regFocusDelta1 : regFocusDelta2);
                    float matchGate = 1.0 - td_smoothstep_c1(0.5 * bokehMatchDelta, bokehMatchDelta, fDeltaK);
                    mGate *= matchGate;
                }
            }
            cellMGate[k] = mGate;
            if (mGate > 0.0)
                cellActMask |= (1 << k);
        }

        float cVec[3];
        cVec[0] = 0.0; cVec[1] = 0.0; cVec[2] = 0.0;
        bool blurBand0 = refBlurrierM0;
        bool blurBand1 = refBlurrierM1;
        bool blurBand2 = refBlurrierM2;
        for (int k = 0; k < K; ++k)
        {
            if ((cellActMask & (1 << k)) == 0)
            {
                cVec[k] = 0.0;
                continue;
            }
            bool exactCopy = td_is_exact_copy(k);
            int partner = td_find_independent_a1_partner_masked(K, k, cellActMask);
            if (partner >= 0 && td_refs_collinear(C[k][k], C[partner][partner], C[k][partner], bGain))
                partner = -1;
            // UPG-BLKR-4 & UPG-HIGH-5 + Pass 4: Keep pure A2 rounding-cell prior when hasStepPrior == true,
            // while lifting b >= 1 2-ref cells by local Parseval energy deficit Delta E_{k,b}^+ whenever spatial
            // blur/dead-zone detail wipe exceeds white quantization noise (strictly per-cell local, zero cross-cell coupling).
            float a2Step = (u_a2_valid > 0.5)
                ? ((u_a2_sigma_sent + (exactCopy ? 0.0 : u_a2_sigma_zero)) * cellStepScaleSq * bGain)
                : 0.0;
            float rawA2 = a2Step;
            float gTermK = max(0.0, effRetGVar) * max(0.0, bGain) * max(0.0, psdScale);
            float effBlurNoiseK = max(2.0 * TD_BASE_QUANT_VAR, (u_a2_valid > 0.5) ? max(0.0, u_a2_total_var) : 0.0);
            float qMarginK = effBlurNoiseK * bGain * cellStepScaleSq;
            float cleanCurEK = 0.0;
            float cleanRefEK = 0.0;
            bool blurrierK = (k == 0) ? refBlurrierM0 : ((k == 1) ? refBlurrierM1 : refBlurrierM2);
            if (b >= 1)
            {
                float curBandEK = (b == 1) ? curMVar : curHVar;
                float refBandEK = (b == 1)
                    ? ((k == 0) ? refE_M.x : ((k == 1) ? refE_M.y : refE_M.z))
                    : ((k == 0) ? refE_H.x : ((k == 1) ? refE_H.y : refE_H.z));
                cleanCurEK = max(0.0, curBandEK - gTermK);
                cleanRefEK = max(0.0, refBandEK - gTermK);
            }
            // Per-reference EB prior when u_enable_asym_blind_c > 0.5 (9x2 layout: x = k*3 + b, y = ac).
            float ebPriorUK = ebPriorU;
            float ebTauSqK = ebTauSq;
            bool ebValidK = ebValid;
            if (asymBlindC)
            {
                int rsK = (k == ancRefIdx) ? 3 : min(td_ref_role(k), 3);
                vec4 ebK0 = texelFetch(eb_prior, ivec2(rsK * 3 + b, 0), 0);
                vec4 ebK1 = texelFetch(eb_prior, ivec2(rsK * 3 + b, 1), 0);
                vec4 ebK = (cellAc == 1) ? ebK1 : ebK0;
                ebPriorUK = enableRegionTailoring
                    ? mix(max(0.0, ebK0.x), max(0.0, ebK1.x), regTexDensity)
                    : max(0.0, ebK.x);
                ebTauSqK = enableRegionTailoring
                    ? mix(max(0.0, ebK0.y), max(0.0, ebK1.y), regTexDensity)
                    : max(0.0, ebK.y);
                ebValidK = (ebK.z > 0.5);
            }
            bool useA2ePriorK = (u_use_a2e_prior > 0.5) && ebValidK;
)GLSL";

	static const char* const kPass2MergeAndSolvePart2aTail = R"GLSL(
            if (useA2ePriorK)
            {
                if (exactCopy)
                {
                    rawA2 = 0.0;
                }
                else
                {
                    float upperEnv = (partner >= 0) ? (ebPriorUK + 3.0 * sqrt(ebTauSqK)) : ebPriorUK;
                    rawA2 = upperEnv * cellStepScaleSq;
                }
            }
            else if (!exactCopy && u_use_empirical_u > 0.5 && estMode != 1 &&
                     ((rtLmOnly && b == 1) || (b == 2 && partner >= 0)))
            {
                if (rtLmOnly && b == 1)
                {
                    float refBandEA2 = (k == 0) ? refE_M.x : ((k == 1) ? refE_M.y : refE_M.z);
                    float deltaEA2 = td_est_energy_deficit(refBandEA2, curMVar, effRetGVar, bGain, psdScale);
                    rawA2 = max(rawA2, deltaEA2);
                }
                else
                {
                    float diffCleanA2 = cleanRefEK - cleanCurEK;
                    if (diffCleanA2 > qMarginK && cleanRefEK > TD_NUM_FLOOR)
                    {
                        float dropGate = td_smoothstep_c1(0.25, 0.50, diffCleanA2 / cleanRefEK);
                        float snrGate = td_smoothstep_c1(qMarginK, 2.0 * qMarginK, diffCleanA2);
                        float refBandEA2 = (k == 0) ? refE_H.x : ((k == 1) ? refE_H.y : refE_H.z);
                        float deltaEA2 = td_est_energy_deficit(refBandEA2, curHVar, effRetGVar, bGain, psdScale) * dropGate * snrGate;
                        rawA2 = max(rawA2, deltaEA2);
                    }
                }
            }
            // Plan L81 physical upper bound: c_k in [0, C_{k,k}].
            float cA2 = min(rawA2, C[k][k]);
            float cA1 = cA2;
            float betaBiPred = 0.0;
            if (b == 2 && !blurrierK && asymBlindC && !exactCopy && estMode != 1)
            {
                float refBandEK = (k == 0) ? refE_H.x : ((k == 1) ? refE_H.y : refE_H.z);
                float ownCkkK = hasOwnStats ? ((k == 0) ? ownDiag.x : ((k == 1) ? ownDiag.y : ownDiag.z)) : C[k][k];
                float nEffOwnK = td_effective_samples_for_band(2, hasOwnStats ? ownN : nPool);
                blurrierK = td_ref_spatially_blurrier(curHVar, refBandEK, ownCkkK, gTermK, qMarginK, nEffOwnK, td_band_warp_gain(2, refMv[k]));
            }
            if (!exactCopy && blurrierK)
            {
                if (k == 0) blurBand0 = true;
                else if (k == 1) blurBand1 = true;
                else blurBand2 = true;
            }
            if (partner >= 0)
            {
                float subBias = useSubpixelH
                    ? td_subpixel_band_atten_bias(b, refMv[k], refMv[partner], (b == 1) ? curMVar : curHVar, effRetGVar * bGain * psdScale)
                    : 0.0;
                float cRawBase = C[k][partner] - gTermK - max(0.0, subBias);
                float cRaw = cRawBase;
                float upperCap = max(0.0, min(C[k][k], C[partner][partner]));
                betaBiPred = td_bipred_indicator(C[k][k], C[partner][partner], C[k][partner], nEff, TD_BASE_QUANT_VAR * bGain);
                if (betaBiPred > 0.0 && hasOwnCM)
                {
                    float rEmK = (k == 0) ? refE_M.x : ((k == 1) ? refE_M.y : refE_M.z);
                    float rEmP = (partner == 0) ? refE_M.x : ((partner == 1) ? refE_M.y : refE_M.z);
                    betaBiPred *= td_bipred_ref_align_gate(rEmK, rEmP, ownCM[k][k], ownCM[partner][partner], ownCM[k][partner], 2.0 * TD_BASE_QUANT_VAR * TD_GAIN_MID);
                }
                if (b == 2 && !blurrierK && betaBiPred > 0.0 && !exactCopy && estMode != 1)
                {
                    float refBandEK = (k == 0) ? refE_H.x : ((k == 1) ? refE_H.y : refE_H.z);
                    float ownCkkK = hasOwnStats ? ((k == 0) ? ownDiag.x : ((k == 1) ? ownDiag.y : ownDiag.z)) : C[k][k];
                    float nEffOwnK = td_effective_samples_for_band(2, hasOwnStats ? ownN : nPool);
                    blurrierK = td_ref_spatially_blurrier(curHVar, refBandEK, ownCkkK, gTermK, qMarginK, nEffOwnK, td_band_warp_gain(2, refMv[k]));
                }
                if (betaBiPred > 0.0)
                {
                    float uPerpClean = td_est_ortho_bipred(C[k][k], C[partner][partner], C[k][partner], effRetGVar, bGain, psdScale, subBias);
                    float cBiPred = uPerpClean;
                    float cSelfCap = max(0.0, C[k][k]);
                    if (b >= 1)
                    {
                        float curBandE = (b == 1) ? curMVar : curHVar;
                        float refBandE = (b == 1)
                            ? ((k == 0) ? refE_M.x : ((k == 1) ? refE_M.y : refE_M.z))
                            : ((k == 0) ? refE_H.x : ((k == 1) ? refE_H.y : refE_H.z));
                        if (cleanRefEK >= cleanCurEK)
                        {
                            float deltaE = td_est_energy_deficit(refBandE, curBandE, effRetGVar, bGain, psdScale);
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
                float cAsymK = 0.0;
                if (asymBlindC && b >= 1 && !blurrierK && !exactCopy)
                {
                    float curBandEK = (b == 1) ? curMVar : curHVar;
                    float refBandEK = (b == 1)
                        ? ((k == 0) ? refE_M.x : ((k == 1) ? refE_M.y : refE_M.z))
                        : ((k == 0) ? refE_H.x : ((k == 1) ? refE_H.y : refE_H.z));
                    float ownCkkK = hasOwnStats ? ((k == 0) ? ownDiag.x : ((k == 1) ? ownDiag.y : ownDiag.z)) : C[k][k];
                    float nEffOwnK = td_effective_samples_for_band(b, hasOwnStats ? ownN : nPool);
                    cAsymK = td_asymmetric_parseval_deficit_c(curBandEK, refBandEK, ownCkkK, C[k][k], gTermK, qMarginK, nEffOwnK);
                    if (cAsymK > 0.0)
                    {
                        cRaw = max(cRaw, cAsymK);
                        upperCap = max(upperCap, cAsymK);
                    }
                }
                if (blurrierK)
                {
                    cRaw = 0.0;
                    upperCap = 0.0;
                }
                float cOwnClip = clamp(cRaw, 0.0, upperCap);
                if (enableEbShrink && !exactCopy && ebValidK)
                {
                    float seSq = td_sampling_var_cross_moment(C[k][k], C[partner][partner], C[k][partner], nEff);
                    cA1 = td_eb_shrink_c(cRaw, seSq, ebPriorUK, ebTauSqK, upperCap);
                }
                else
                {
                    cA1 = cOwnClip;
                }
                if (!exactCopy && estMode != 1 && blurrierK)
                {
                    cA1 = 0.0;
                    betaBiPred = 0.0;
                    cOwnClip = 0.0;
                }
                if (asymBlindC)
                {
                    cVec[k] = exactCopy ? 0.0 : td_select_blind_c_own_bipred(estMode, cA1, cA2, cOwnClip, betaBiPred);
                    if (b >= 1 && !exactCopy && !blurrierK && estMode != 1 && cAsymK > cVec[k])
                        cVec[k] = cAsymK;
                }
                else
                {
                    cVec[k] = exactCopy ? 0.0 : td_select_blind_c_bipred(estMode, cA1, cA2, betaBiPred);
                }
            }
            else
            {
                if (estMode != 1)
                    cellSingleRefA2 = true;
                if (!exactCopy && estMode != 1 && blurrierK)
                {
                    cA1 = 0.0;
                    betaBiPred = 0.0;
                }
                cVec[k] = exactCopy ? 0.0 : (asymBlindC
                    ? td_select_blind_c_own_bipred(estMode, cA1, cA2, cA1, betaBiPred)
                    : td_select_blind_c_bipred(estMode, cA1, cA2, betaBiPred));
                if (!exactCopy && estMode != 1)
                {
                    for (int j = 0; j < K; ++j)
                    {
                        if (j == k || td_is_exact_copy(j) || (cellActMask & (1 << j)) == 0) continue;
                        if (td_refs_collinear(C[k][k], C[j][j], C[k][j], bGain)) continue;
                        float capBias = useSubpixelH
                            ? td_subpixel_band_atten_bias(b, refMv[k], refMv[j], (b == 1) ? curMVar : curHVar, effRetGVar * bGain * psdScale)
                            : 0.0;
                        float cCap = td_est_c_a1(C[k][j], C[k][k], C[j][j], effRetGVar, bGain, psdScale, capBias);
                        cVec[k] = min(cVec[k], cCap);
                    }
                    if (asymBlindC && b >= 1 && !blurrierK)
                    {
                        float curBandEK = (b == 1) ? curMVar : curHVar;
                        float refBandEK = (b == 1)
                            ? ((k == 0) ? refE_M.x : ((k == 1) ? refE_M.y : refE_M.z))
                            : ((k == 0) ? refE_H.x : ((k == 1) ? refE_H.y : refE_H.z));
                        float ownCkkK = hasOwnStats ? ((k == 0) ? ownDiag.x : ((k == 1) ? ownDiag.y : ownDiag.z)) : C[k][k];
                        float nEffOwnK = td_effective_samples_for_band(b, hasOwnStats ? ownN : nPool);
                        float cAsymS = td_asymmetric_parseval_deficit_c(curBandEK, refBandEK, ownCkkK, C[k][k], gTermK, qMarginK, nEffOwnK);
                        if (cAsymS > cVec[k])
                            cVec[k] = cAsymS;
                    }
                }
            }
        }

        // TD-U3 (H-1 / UPG-BLKR-4): Per-block own-error variance U_j(block) for the honest transform-unknown statistical limit.
)GLSL";

	extern const char* const kPass2MergeAndSolvePart2b = R"GLSL(
        float blockOwnU = (u_a2_valid > 0.5) ? (u_a2_total_var * cellStepScaleSq * bGain) : 0.0;
        if (u_use_empirical_u > 0.5 && anyEbValid)
        {
            float sumC = 0.0;
            float maxC = 0.0;
            float nC = 0.0;
            for (int k = 0; k < K; ++k)
            {
                if ((cellActMask & (1 << k)) != 0 && !td_is_exact_copy(k))
                {
                    float ck = max(0.0, cVec[k]);
                    sumC += ck;
                    maxC = max(maxC, ck);
                    nC += 1.0;
                }
            }
            blockOwnU = (nC > 0.5) ? (asymBlindC ? maxC : (sumC / nC)) : 0.0;
        }
        bandU[b] = blockOwnU;

        // Compact active subproblem so barred/occluded/blurrier references NEVER distort C^-1 or steal simplex budget.
        int subK = 0;
        int subMap[3];
        subMap[0] = 0; subMap[1] = 0; subMap[2] = 0;
        for (int k = 0; k < K; ++k)
        {
            bool blurKComp = (k == 0) ? blurBand0 : ((k == 1) ? blurBand1 : blurBand2);
            if (asymBlindC && b >= 1 && blurKComp && !td_is_exact_copy(k) && estMode != 1)
                continue;
            if ((cellActMask & (1 << k)) != 0)
            {
                subMap[subK] = k;
                subK += 1;
            }
        }
        float solvedW[3];
        solvedW[0] = 0.0; solvedW[1] = 0.0; solvedW[2] = 0.0;
        int status = 0;
        if (subK > 0)
        {
            float subC[3][3];
            float subCVec[3];
            subCVec[0] = 0.0; subCVec[1] = 0.0; subCVec[2] = 0.0;
            for (int i = 0; i < 3; ++i)
                for (int j = 0; j < 3; ++j)
                    subC[i][j] = 0.0;
            for (int i = 0; i < subK; ++i)
            {
                subCVec[i] = cVec[subMap[i]];
                for (int j = 0; j < subK; ++j)
                    subC[i][j] = C[subMap[i]][subMap[j]];
            }
            float subW[3];
            status = td_solve_convex(subK, subC, subCVec, int(round(u_solver_mode)), subW);
            if (status == 0)
            {
                for (int i = 0; i < subK; ++i)
                    solvedW[subMap[i]] = subW[i];
            }
        }
        if (status == 2)
        {
            cellNonFinite = true;
        }
        else if (status == 1)
        {
            cellSingular = true;
        }
        else
        {
            // Focus & Bokeh Rule (H8 & Q4) + Stage A4-1 continuous per-region modulation & L-band debanding (H2/M2).
            int oofMinBandV = (u_bokeh_mode > 1.5) ? 2 : 1;
            bool bandFocusVeto = (bokehMatchDelta > 0.0)
                ? (expFocusChange || (regCurOutOfFocus && b >= oofMinBandV))
                : (focusChange || (isDefocused && (b >= oofMinBandV || !bokehAllowL)));
            float focusGate = bandFocusVeto ? 0.0 : 1.0;
            float regGain = (b == 0) ? regBandGain0 : ((b == 1) ? regBandGain1 : regBandGain2);
            float bokehFineGain = (b == 2 && u_skip_fine_in_bokeh > 0.5 && !enableRegionTailoring) ? bokehFocusConf : 1.0;

            float bandWSum = 0.0;
            float wFinal[3];
            wFinal[0] = 0.0; wFinal[1] = 0.0; wFinal[2] = 0.0;
            for (int k = 0; k < K; ++k)
            {
                wFinal[k] = solvedW[k] * cellMGate[k] * focusGate * regGain * bokehFineGain;
                bandWSum += wFinal[k];
            }

            if (enableRegionDeband && b == 0 && focusGate > 0.0)
            {
                float a2VarCell = (u_a2_valid > 0.5) ? max(0.0, u_a2_total_var * cellStepScaleSq) : 0.0;
                float coherentVarL = max(TD_BASE_QUANT_VAR * cellStepScaleSq, max(a2VarCell, max(0.0, blockOwnU)));
                float quantStep = (u_has_step_prior > 0.5 && u_step_delta > 0.0)
                    ? max(TD_DEPTH_SCALE * cellStepScale, u_step_delta * cellStepScale)
                    : sqrt(12.0 * coherentVarL);
                float smoothL = 1.0 - td_smoothstep_c1(quantStep, 3.0 * quantStep, cellStdCleanY);
                float debandRegion = (1.0 - regEdgeStrength) * (1.0 - regTexDensity) * (1.0 - regP10gShare) * smoothL;
                if (debandRegion > TD_NUM_FLOOR)
                {
                    float ag0 = 0.0, ag1 = 0.0, ag2 = 0.0;
                    if (K > 0 && (cellActMask & 1) != 0 && !td_is_exact_copy(0))
                        ag0 = cellMGate[0] * (1.0 - td_smoothstep_c1(0.5 * quantStep, quantStep, sqrt(max(0.0, C[0][0]))));
                    if (K > 1 && (cellActMask & 2) != 0 && !td_is_exact_copy(1))
                        ag1 = cellMGate[1] * (1.0 - td_smoothstep_c1(0.5 * quantStep, quantStep, sqrt(max(0.0, C[1][1]))));
                    if (K > 2 && (cellActMask & 4) != 0 && !td_is_exact_copy(2))
                        ag2 = cellMGate[2] * (1.0 - td_smoothstep_c1(0.5 * quantStep, quantStep, sqrt(max(0.0, C[2][2]))));
                    float nAgree = ag0 + ag1 + ag2;
                    if (nAgree > TD_NUM_FLOOR)
                    {
                        float invDen = 1.0 / (1.0 + nAgree);
                        float wBaseSum = bandWSum;
                        float l0 = max(0.0, ag0 * invDen - wFinal[0]);
                        float l1 = max(0.0, ag1 * invDen - wFinal[1]);
                        float l2 = max(0.0, ag2 * invDen - wFinal[2]);
                        float liftSum = l0 + l1 + l2;
                        if (liftSum > TD_NUM_FLOOR)
                        {
                            float room = max(0.0, 1.0 - wBaseSum);
                            float liftScale = (liftSum > room) ? (room / liftSum) : 1.0;
                            wFinal[0] += debandRegion * liftScale * l0;
                            wFinal[1] += debandRegion * liftScale * l1;
                            wFinal[2] += debandRegion * liftScale * l2;
                            bandWSum = wFinal[0] + wFinal[1] + wFinal[2];
                            float debandAdded = max(0.0, bandWSum - wBaseSum);
                            if (debandAdded > TD_NUM_FLOOR)
                            {
                                cellDebandAddedShare = clamp(debandAdded / max(bandWSum, TD_NUM_FLOOR), 0.0, 1.0);
                                cellDebandQuantStep = quantStep;
                            }
                        }
                    }
                }
            }

            wOut = vec4(wFinal[0], wFinal[1], wFinal[2], 0.0);
            if (bandWSum > TD_NUM_FLOOR)
                activeBandBits |= (1 << b);
            cellWeightSumAll += bandWSum;
            cellResEnergy += ((cellActMask & 1) != 0) ? C[0][0] : 0.0;
        }
    }

    bandW[b] = wOut;
    if (b == 0)
    {
        diagOut.w = cellStdCleanY;
        imageStore(cell_diag_c, ivec2(cell.x, cell.y), diagOut);
    }
    else if (b == 1)
    {
        diagB1Out = diagOut;
    }
    else
    {
        diagOut.w = bandU[2];
        imageStore(cell_diag_c, ivec2(2 * TD_CW + cell.x, cell.y), diagOut);
    }
}
)GLSL";

	extern const char* const kPass2MergeAndSolvePart3 = R"GLSL(
// Layer 2/3 grain-leak transfer budget (refs/111 s7.3 & TdGuardPort::kMinVarianceRetention = 0.98^2):
// Skipped when rtLmOnly == true because W_H == 0 preserves 100% of fine-band grain algebraically.
if (!rtLmOnly && !isFace && estMode != 1 && cellRetGVar > TD_NUM_FLOOR)
{
    float alphaLeak = 0.0;
    if (u_has_clean_split < 0.5)
    {
        alphaLeak = 1.0;
    }
    else if (cellOwnGrainVar > cellRetGVar)
    {
        float sigmaLeak = sqrt(cellRetGVar);
        float sigmaOwn = sqrt(cellOwnGrainVar);
        float sigmaTotal = sigmaOwn + sigmaLeak;
        alphaLeak = (sigmaTotal > TD_NUM_FLOOR) ? (sigmaLeak / sigmaTotal) : 0.0;
    }
    // Pass 4 (Fix 2 / Owner P10g quantization-floor + C^1 continuity): 1:1 CPU parity.
    float totalGrainVar = (u_has_clean_split > 0.5) ? (cellOwnGrainVar + cellRetGVar) : cellRetGVar;
    float grainPresence = td_smoothstep_c1(2.0 * TD_BASE_QUANT_VAR, 4.0 * TD_BASE_QUANT_VAR, totalGrainVar);
    alphaLeak *= grainPresence;
    if (alphaLeak > TD_NUM_FLOOR)
    {
        float remGrainBudget = (1.0 - sqrt(TD_MIN_VAR_RETENTION)) / sqrt(2.0);
        activeBandBits = 0;
        cellWeightSumAll = 0.0;
        for (int b = 0; b < 3; ++b)
        {
            float bandWSum = bandW[b].x + bandW[b].y + bandW[b].z;
            float bandLossPerUnitW = alphaLeak * td_band_origin(b);
            if (bandLossPerUnitW > TD_NUM_FLOOR && bandWSum > TD_NUM_FLOOR)
            {
                float maxBandW = remGrainBudget / bandLossPerUnitW;
                if (bandWSum >= maxBandW)
                {
                    float scale = (maxBandW > 0.0) ? (maxBandW / bandWSum) : 0.0;
                    bandW[b].xyz *= scale;
                    bandWSum = (maxBandW > 0.0) ? maxBandW : 0.0;
                    remGrainBudget = 0.0;
                }
                else
                {
                    remGrainBudget = max(0.0, remGrainBudget - bandLossPerUnitW * bandWSum);
                }
            }
            if (bandWSum > TD_NUM_FLOOR)
                activeBandBits |= (1 << b);
            cellWeightSumAll += bandWSum;
        }
    }
}

// SOTA-7 + H1 (U7 gradual fadeKeep): taper BOTH recurrent Carry (RefRole::Carry == 3) AND anchored carry (k == p2bAncIdx)
// strictly AFTER enableRegionDeband & grain-budget scaling so no normalizer ever cancels fadeKeep!
if (u_fade_keep < 1.0)
{
    activeBandBits = 0;
    cellWeightSumAll = 0.0;
    for (int b = 0; b < 3; ++b)
    {
        if (K > 0 && (td_ref_role(0) == 3 || 0 == p2bAncIdx)) bandW[b].x *= u_fade_keep;
        if (K > 1 && (td_ref_role(1) == 3 || 1 == p2bAncIdx)) bandW[b].y *= u_fade_keep;
        if (K > 2 && (td_ref_role(2) == 3 || 2 == p2bAncIdx)) bandW[b].z *= u_fade_keep;
        float bandWSum = bandW[b].x + bandW[b].y + bandW[b].z;
        if (bandWSum > TD_NUM_FLOOR)
            activeBandBits |= (1 << b);
        cellWeightSumAll += bandWSum;
    }
}

float lowWeightSum = bandW[0].x + bandW[0].y + bandW[0].z;
midWeightSum = bandW[1].x + bandW[1].y + bandW[1].z;
float stabilityOut = clamp(cellWeightSumAll / 3.0, 0.0, 1.0);
diagB1Out.w = 0.0;
if (enableRegionDeband && cellDebandAddedShare > TD_NUM_FLOOR && lowWeightSum > TD_NUM_FLOOR)
{
    float debandApplied = clamp(cellDebandAddedShare * lowWeightSum, 0.0, 1.0);
    if (debandApplied > TD_NUM_FLOOR)
    {
        diagB1Out.w = debandApplied * 0.5 * cellDebandQuantStep;
        stabilityOut = max(stabilityOut, debandApplied);
        activeBandBits |= 8;
    }
}
imageStore(cell_diag_c, ivec2(TD_CW + cell.x, cell.y), diagB1Out);

bandW[0].w = cellMeanCleanY;
bandW[1].w = bandU[0];
bandW[2].w = bandU[1];
for (int b = 0; b < 3; ++b)
    imageStore(cell_weights, ivec2(b * TD_CW + cell.x, cell.y), bandW[b]);

// Populate U19 TdMapsView 12 channels across 3 RGBA16F slices (PROD-9.4 C21: plane p at y = p * TD_CH + cell.y).
// FXC-safe NaN guard before 65504.0 FP16 max clamp so NaN fails closed to 0.0 instead of saturating to 65504.0!
float measuredDriftPx = (u_has_cell_drift > 0.5) ? max(0.0, texelFetch(cell_drift, cell, 0).x) : 0.0;
float resEnergyClamped = td_is_bad(cellResEnergy) ? 0.0 : min(max(0.0, cellResEnergy / 3.0), 65504.0);
vec4 slice0 = vec4(
    (activeBandBits != 0) ? 1.0 : 0.0,
    clamp(cellWeightSumAll / 3.0, 0.0, 1.0),
    clamp(midWeightSum, 0.0, 1.0),
    resEnergyClamped);
vec4 slice1 = vec4(
    spatialDetailRms,
    stabilityOut,
    sqrt(max(0.0, cellRetGVar)),
    sqrt(max(0.0, u_a2_total_var * cellStepScaleSq)));
vec4 slice2 = vec4(1.0, 0.0, measuredDriftPx, float(activeBandBits));

imageStore(td_maps, ivec2(cell.x, cell.y), slice0);
imageStore(td_maps, ivec2(cell.x, TD_CH + cell.y), slice1);
imageStore(td_maps, ivec2(cell.x, 2 * TD_CH + cell.y), slice2);
imageStore(cell_diag_flags, cell, vec4(
    (focusChange || isDefocused) ? 1.0 : 0.0,
    cellNonFinite ? 1.0 : 0.0,
    cellSingular ? 1.0 : 0.0,
    (cellSingleRefA2 ? 1.0 : 0.0) + (cellDpbVoterVetoed ? 2.0 : 0.0) + (cellOverlay ? 4.0 : 0.0)));
)GLSL";

	const std::string& CachedPass2MergeAndSolveBody()
	{
		static const std::string cached =
			std::string(kPass2MergeAndSolvePart1a) + kPass2MergeAndSolvePart1b + kPass2MergeAndSolvePart2a + kPass2MergeAndSolvePart2aTail + kPass2MergeAndSolvePart2b + kPass2MergeAndSolvePart3;
		return cached;
	}

	std::string BuildPass2MergeAndSolveBody()
	{
		return CachedPass2MergeAndSolveBody();
	}

	// ---- PASS 1-ANC (UPG-BLKR-3 / H-4): GPU Per-Cell Held-Out Structure Check on Anchored Carry ----
	// Dispatch: TD_CW x TD_CH workgroups of 16x16 threads (1 WG per cell, strided for any TD_CELL_PX).
	// Mirrors CPU TdV2ReferenceEngine.h held-out check:
	//   - Checks persistent anchor_barred (drift > kAnchorDriftBarPx or prior held-out failure awaiting next peak).
	//   - Computes mid-band NCC (invariant to detail loss) and coarse-band mean diff vs kappa * sqrt(U_L).
	//   - Zeroes anchor ref motion_gate on failure and latches anchor_barred = 1.0 until next confirmed peak.
	extern const char* const kPassAnchorHeldOutHeader = R"GLSL(
shared vec4 td_anc_s1[256];
shared vec2 td_anc_s2[256];
shared float td_anc_mu[4];
)GLSL";

	extern const char* const kPassAnchorHeldOutPrefix = R"GLSL(
ivec2 cell = ivec2(gl_WorkGroupID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
int ancIdx = int(round(u_anchor_ref_idx));
int ax0 = int(round(u_ax0)), ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1)), ay1 = int(round(u_ay1));
ivec4 halfActive = ivec4(int(round(u_hax0)), int(round(u_hay0)), int(round(u_hax1)), int(round(u_hay1)));

vec4 mgOrig = texelFetch(motion_gate_in, ivec2(ancIdx * TD_CW + cell.x, cell.y), 0);
bool alreadyBarred = (texelFetch(anchor_barred_in, cell, 0).x > 0.5);
bool activeCell = (!alreadyBarred) && (mgOrig.x > 0.0 || mgOrig.y > 0.0);

vec4 loc1 = vec4(0.0); // (sumCurM, sumAncM, sumCurL, sumAncL)
float locCnt = 0.0;
const int subN = (TD_CELL_PX + 15) / 16;
for (int sy = 0; sy < subN; ++sy)
{
    int dy = sy * 16 + ly;
    int py = cell.y * TD_CELL_PX + dy;
    for (int sx = 0; sx < subN; ++sx)
    {
        int dx = sx * 16 + lx;
        int px = cell.x * TD_CELL_PX + dx;
        if (activeCell && dy < TD_CELL_PX && dx < TD_CELL_PX && py >= ay0 && py < ay1 && px >= ax0 && px < ax1)
        {
            ivec2 p = ivec2(px, py);
            uint pf = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
            if ((td_unpack_ref_flags(pf, ancIdx) & 1) != 0)
            {
                vec3 cb = td_fetch_cur_band(p, halfActive).xyz;
                vec3 ab = td_fetch_ref_band(ancIdx, p, halfActive).xyz;
                loc1 += vec4(cb.y, ab.y, cb.x, ab.x);
                locCnt += 1.0;
            }
        }
    }
}
td_anc_s1[tid] = loc1;
td_anc_s2[tid] = vec2(locCnt, 0.0);
memoryBarrierShared();
barrier();
for (int s = 128; s > 0; s >>= 1)
{
    if (tid < s)
    {
        td_anc_s1[tid] += td_anc_s1[tid + s];
        td_anc_s2[tid] = vec2(td_anc_s2[tid].x + td_anc_s2[tid + s].x, 0.0);
    }
    memoryBarrierShared();
    barrier();
}
if (tid == 0)
{
    float n = td_anc_s2[0].x;
    float invN = (n > 0.5) ? (1.0 / n) : 0.0;
    td_anc_mu[0] = td_anc_s1[0].x * invN;
    td_anc_mu[1] = td_anc_s1[0].y * invN;
    td_anc_mu[2] = td_anc_s1[0].z * invN;
    td_anc_mu[3] = td_anc_s1[0].w * invN;
}
memoryBarrierShared();
barrier();

float totN = td_anc_s2[0].x;
float muCurM = td_anc_mu[0];
float muAncM = td_anc_mu[1];
vec4 locCov = vec4(0.0); // (varCurM, varAncM, covM, 0)
for (int sy = 0; sy < subN; ++sy)
{
    int dy = sy * 16 + ly;
    int py = cell.y * TD_CELL_PX + dy;
    for (int sx = 0; sx < subN; ++sx)
    {
        int dx = sx * 16 + lx;
        int px = cell.x * TD_CELL_PX + dx;
        if (activeCell && dy < TD_CELL_PX && dx < TD_CELL_PX && py >= ay0 && py < ay1 && px >= ax0 && px < ax1)
        {
            ivec2 p = ivec2(px, py);
            uint pf = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
            if ((td_unpack_ref_flags(pf, ancIdx) & 1) != 0)
            {
                float dc = td_fetch_cur_band(p, halfActive).y - muCurM;
                float da = td_fetch_ref_band(ancIdx, p, halfActive).y - muAncM;
                if (totN > 0.5)
                    locCov += vec4(dc * dc, da * da, dc * da, 0.0);
            }
        }
    }
}
td_anc_s1[tid] = locCov;
memoryBarrierShared();
barrier();
for (int s = 128; s > 0; s >>= 1)
{
    if (tid < s) td_anc_s1[tid] += td_anc_s1[tid + s];
    memoryBarrierShared();
    barrier();
}
)GLSL";

	extern const char* const kPassAnchorHeldOutCheck = R"GLSL(
ivec2 cell = ivec2(gl_WorkGroupID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
int ancIdx = int(round(u_anchor_ref_idx));
int ax0 = int(round(u_ax0)), ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1)), ay1 = int(round(u_ay1));
ivec4 halfActive = ivec4(int(round(u_hax0)), int(round(u_hay0)), int(round(u_hax1)), int(round(u_hay1)));

vec4 mgOrig = texelFetch(motion_gate_in, ivec2(ancIdx * TD_CW + cell.x, cell.y), 0);
bool alreadyBarred = (texelFetch(anchor_barred_in, cell, 0).x > 0.5);
bool activeCell = (!alreadyBarred) && (mgOrig.x > 0.0 || mgOrig.y > 0.0);

vec4 loc1 = vec4(0.0); // (sumCurM, sumAncM, sumCurL, sumAncL)
float locCnt = 0.0;
const int subN = (TD_CELL_PX + 15) / 16;
for (int sy = 0; sy < subN; ++sy)
{
    int dy = sy * 16 + ly;
    int py = cell.y * TD_CELL_PX + dy;
    for (int sx = 0; sx < subN; ++sx)
    {
        int dx = sx * 16 + lx;
        int px = cell.x * TD_CELL_PX + dx;
        if (activeCell && dy < TD_CELL_PX && dx < TD_CELL_PX && py >= ay0 && py < ay1 && px >= ax0 && px < ax1)
        {
            ivec2 p = ivec2(px, py);
            uint pf = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
            if ((td_unpack_ref_flags(pf, ancIdx) & 1) != 0)
            {
                vec3 cb = td_fetch_cur_band(p, halfActive).xyz;
                vec3 ab = td_fetch_ref_band(ancIdx, p, halfActive).xyz;
                loc1 += vec4(cb.y, ab.y, cb.x, ab.x);
                locCnt += 1.0;
            }
        }
    }
}
td_anc_s1[tid] = loc1;
td_anc_s2[tid] = vec2(locCnt, 0.0);
memoryBarrierShared();
barrier();
for (int s = 128; s > 0; s >>= 1)
{
    if (tid < s)
    {
        td_anc_s1[tid] += td_anc_s1[tid + s];
        td_anc_s2[tid] = vec2(td_anc_s2[tid].x + td_anc_s2[tid + s].x, 0.0);
    }
    memoryBarrierShared();
    barrier();
}
if (tid == 0)
{
    float n = td_anc_s2[0].x;
    float invN = (n > 0.5) ? (1.0 / n) : 0.0;
    td_anc_mu[0] = td_anc_s1[0].x * invN;
    td_anc_mu[1] = td_anc_s1[0].y * invN;
    td_anc_mu[2] = td_anc_s1[0].z * invN;
    td_anc_mu[3] = td_anc_s1[0].w * invN;
}
memoryBarrierShared();
barrier();

float totN = td_anc_s2[0].x;
float muCurM = td_anc_mu[0];
float muAncM = td_anc_mu[1];
vec4 locCov = vec4(0.0); // (varCurM, varAncM, covM, 0)
for (int sy = 0; sy < subN; ++sy)
{
    int dy = sy * 16 + ly;
    int py = cell.y * TD_CELL_PX + dy;
    for (int sx = 0; sx < subN; ++sx)
    {
        int dx = sx * 16 + lx;
        int px = cell.x * TD_CELL_PX + dx;
        if (activeCell && dy < TD_CELL_PX && dx < TD_CELL_PX && py >= ay0 && py < ay1 && px >= ax0 && px < ax1)
        {
            ivec2 p = ivec2(px, py);
            uint pf = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
            if ((td_unpack_ref_flags(pf, ancIdx) & 1) != 0)
            {
                float dc = td_fetch_cur_band(p, halfActive).y - muCurM;
                float da = td_fetch_ref_band(ancIdx, p, halfActive).y - muAncM;
                if (totN > 0.5)
                    locCov += vec4(dc * dc, da * da, dc * da, 0.0);
            }
        }
    }
}
td_anc_s1[tid] = locCov;
memoryBarrierShared();
barrier();
for (int s = 128; s > 0; s >>= 1)
{
    if (tid < s) td_anc_s1[tid] += td_anc_s1[tid + s];
    memoryBarrierShared();
    barrier();
}

if (tid == 0)
{
    if (alreadyBarred)
    {
        imageStore(anchor_barred_out, cell, vec4(1.0, 0.0, 0.0, 0.0));
        return;
    }
    if (!activeCell)
    {
        imageStore(anchor_barred_out, cell, vec4(0.0));
        return;
    }
    bool ok = (totN > 0.5);
    if (ok)
    {
        float invN = 1.0 / totN;
        float varCurM = td_anc_s1[0].x * invN;
        float varAncM = td_anc_s1[0].y * invN;
        float covM = td_anc_s1[0].z * invN;
        if (varCurM > u_mid_noise_floor && varAncM > u_mid_noise_floor)
        {
            float ncc = covM / sqrt(varCurM * varAncM);
            float nEffM = max(1.0, totN / 6.283185307179586);
            float nccMin = min(0.5, 3.0 / sqrt(nEffM));
            if (td_is_bad(ncc) || ncc < nccMin)
                ok = false;
        }
        vec4 pt = texelFetch(cell_prior, cell, 0);
        float sc = (u_cell_prior_has_step_scale > 0.5 && !td_is_bad(pt.z) && pt.z > 0.0)
            ? clamp(pt.z, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX) : 1.0;
        float coarseVar = max(u_a2_total_var * sc * sc, u_base_quant_var) * TD_GAIN_LOW;
        if (u_enable_asym_blind_c > 0.5)
        {
            float nEffOwnL = max(1.0, totN / 39.269908169872416);
            coarseVar = max(u_a2_total_var * sc * sc, u_base_quant_var) / nEffOwnL;
        }
        float coarseLimit = u_kappa * sqrt(max(0.0, coarseVar));
        if (abs(td_anc_mu[3] - td_anc_mu[2]) > coarseLimit)
            ok = false;
    }
    imageStore(anchor_barred_out, cell, vec4(ok ? 0.0 : 1.0, 0.0, 0.0, 0.0));
}
)GLSL";

	// ---- PASS 1-DRIFT (UPG-BLKR-3 / UPG-HIGH-2): Real GPU kDrift Measurement & Bar Update ----
	// Dispatch: ceil(TD_CW / 8) x ceil(TD_CH / 8), group 8x8.
	// Mode 0 (u_drift_mode == 0): clear cell_drift to 0.0 (non-peak frames).
	// Mode 1 (u_drift_mode == 1): direct peak-to-peak vs composed trail vector difference.
	// Mode 2 (u_drift_mode == 2): seeded +/- 2 px bilinear sub-pixel search around exact float composed trail ("drift: reduced").
	extern const char* const kPassAnchorDriftAudit = R"GLSL(
ivec2 cell = ivec2(gl_GlobalInvocationID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;
int mode = int(round(u_drift_mode));
float curBarred = texelFetch(anchor_barred_in, cell, 0).x;
if (mode == 0)
{
    imageStore(cell_drift_out, cell, vec4(0.0, curBarred, 0.0, 0.0));
    return;
}

vec4 compMv = texelFetch(anchor_comp_mv, cell, 0);
float drift = 0.0;
bool valid = (compMv.z > 0.5) && !td_is_bad(compMv.x) && !td_is_bad(compMv.y);

if (valid && mode == 1)
{
    vec4 dirMv = texelFetch(direct_p2p_mv, cell, 0);
    if (dirMv.z > 0.5 && !td_is_bad(dirMv.x) && !td_is_bad(dirMv.y))
        drift = length(dirMv.xy - compMv.xy);
}
else if (valid && mode == 2)
{
    int ax0 = int(round(u_ax0)), ay0 = int(round(u_ay0));
    int ax1 = int(round(u_ax1)), ay1 = int(round(u_ay1));
    int x0 = max(ax0, cell.x * TD_CELL_PX);
    int y0 = max(ay0, cell.y * TD_CELL_PX);
    int x1 = min(ax1, (cell.x + 1) * TD_CELL_PX);
    int y1 = min(ay1, (cell.y + 1) * TD_CELL_PX);
    float absDiffGrid[25];
    int bestDx = 0, bestDy = 0;
    float bestDiff = 1e30;
    for (int dy = -2; dy <= 2; ++dy)
    {
        for (int dx = -2; dx <= 2; ++dx)
        {
            float absDiffSum = 0.0;
            float cnt = 0.0;
            for (int y = y0; y < y1; y += 2)
            {
                float sy = float(y) + compMv.y + float(dy);
                if (sy < float(ay0) || sy > float(ay1 - 1)) continue;
                int iy0 = int(floor(sy));
                int iy1 = min(ay1 - 1, iy0 + 1);
                float fy = sy - float(iy0);
                for (int x = x0; x < x1; x += 2)
                {
                    float sx = float(x) + compMv.x + float(dx);
                    if (sx < float(ax0) || sx > float(ax1 - 1)) continue;
                    int ix0 = int(floor(sx));
                    int ix1 = min(ax1 - 1, ix0 + 1);
                    float fx = sx - float(ix0);
                    float a00 = texelFetch(anchor_clean, ivec2(ix0, iy0), 0).x;
                    float a10 = texelFetch(anchor_clean, ivec2(ix1, iy0), 0).x;
                    float a01 = texelFetch(anchor_clean, ivec2(ix0, iy1), 0).x;
                    float a11 = texelFetch(anchor_clean, ivec2(ix1, iy1), 0).x;
                    float aVal = mix(mix(a00, a10, fx), mix(a01, a11, fx), fy);
                    float cVal = texelFetch(cur_clean, ivec2(x, y), 0).x;
                    if (!td_is_bad(aVal) && !td_is_bad(cVal))
                    {
                        absDiffSum += abs(cVal - aVal);
                        cnt += 1.0;
                    }
                }
            }
            float meanDiff = (cnt > 0.5) ? (absDiffSum / cnt) : 1e30;
            absDiffGrid[(dy + 2) * 5 + (dx + 2)] = meanDiff;
            if (meanDiff < bestDiff) { bestDiff = meanDiff; bestDx = dx; bestDy = dy; }
        }
    }
    float subDx = float(bestDx), subDy = float(bestDy);
    if (bestDx > -2 && bestDx < 2)
    {
        float cL = absDiffGrid[(bestDy + 2) * 5 + (bestDx + 1)];
        float c0 = absDiffGrid[(bestDy + 2) * 5 + (bestDx + 2)];
        float cR = absDiffGrid[(bestDy + 2) * 5 + (bestDx + 3)];
        float den = cL - 2.0 * c0 + cR;
        if (!td_is_bad(den) && den > TD_NUM_FLOOR)
            subDx += clamp(0.5 * (cL - cR) / den, -0.5, 0.5);
    }
    if (bestDy > -2 && bestDy < 2)
    {
        float cU = absDiffGrid[(bestDy + 1) * 5 + (bestDx + 2)];
        float c0 = absDiffGrid[(bestDy + 2) * 5 + (bestDx + 2)];
        float cD = absDiffGrid[(bestDy + 3) * 5 + (bestDx + 2)];
        float den = cU - 2.0 * c0 + cD;
        if (!td_is_bad(den) && den > TD_NUM_FLOOR)
            subDy += clamp(0.5 * (cU - cD) / den, -0.5, 0.5);
    }
    drift = length(vec2(subDx, subDy));
}

imageStore(cell_drift_out, cell, vec4(drift, curBarred, 0.0, 0.0));
imageStore(anchor_barred_out, cell, vec4((drift > TD_ANCHOR_DRIFT_BAR_PX) ? 1.0 : 0.0, 0.0, 0.0, 0.0));
)GLSL";

	// ---- PASS 3A: Spatial-Only Weight Interpolation + 3-Sigma Huber Taper + Pixel-Domain Bound ----
	// Dispatch: ceil(TD_W / 16) x ceil(TD_H / 16), group 16x16.
	// Inputs: curBands, refBands[0..2], packed ref_flags (R16), cell_weights, cell_diag_c.
	// Output: delta_out (w x h RG32F: .x = delta, .y = 1.0 when pixel-domain bound engaged).
	extern const char* const kPass3BlendHeader = R"GLSL(
#ifndef TD_REF_K
#define TD_REF_K 3
#endif
#if TD_NEED_NBR_CLAMP
shared vec2 td_sh_mh[18][18];
#endif
#if TD_NEED_DERIVED_PX_EDGE
shared float td_p3_clean_y[18][18];
#endif
#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
shared float td_p3_l[(1 + TD_REF_K) * 100];
#endif
#if TD_CELL_PX == 16
shared vec4 td_p3_cw[27];
shared vec4 td_p3_cd[27];
shared float td_p3_step_scale;
shared float td_p3_inv2s2[9];
shared float td_p3_bound[4];
#endif

vec4 td_fetch_cur_band(ivec2 p, ivec4 halfActive)
{
#if TD_COMPACT_BANDS
    vec2 mh = td_unpack_band_mh(texelFetch(cur_bands_mh, p, 0).xy);
    vec2 ld3 = td_sample_half_ld3(cur_bands_ld3, p, halfActive);
    return vec4(ld3.x, mh.x - ld3.x, mh.y, ld3.y);
#else
    return texelFetch(cur_bands, p, 0);
#endif
}

vec4 td_fetch_ref_band(int k, ivec2 p, ivec4 halfActive)
{
#if TD_COMPACT_BANDS
    vec2 mh = vec2(0.0);
    vec2 ld3 = vec2(0.0);
    if (k == 0) { mh = td_unpack_band_mh(texelFetch(ref_bands_mh_0, p, 0).xy); ld3 = td_sample_half_ld3(ref_bands_ld3_0, p, halfActive); }
    else if (k == 1) { mh = td_unpack_band_mh(texelFetch(ref_bands_mh_1, p, 0).xy); ld3 = td_sample_half_ld3(ref_bands_ld3_1, p, halfActive); }
    else { mh = td_unpack_band_mh(texelFetch(ref_bands_mh_2, p, 0).xy); ld3 = td_sample_half_ld3(ref_bands_ld3_2, p, halfActive); }
    return vec4(ld3.x, mh.x - ld3.x, mh.y, ld3.y);
#else
    if (k == 0) return texelFetch(ref_bands_0, p, 0);
    if (k == 1) return texelFetch(ref_bands_1, p, 0);
    return texelFetch(ref_bands_2, p, 0);
#endif
}

#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
float td_p3_sample_l_eval(int baseOff, int i00, int i10, int i01, int i11, vec2 f)
{
    float v00 = td_p3_l[baseOff + i00];
    float v10 = td_p3_l[baseOff + i10];
    float v01 = td_p3_l[baseOff + i01];
    float v11 = td_p3_l[baseOff + i11];
    float top = v00 + (v10 - v00) * f.x;
    float bot = v01 + (v11 - v01) * f.x;
    return top + (bot - top) * f.y;
}
#endif

float td_band_comp(vec4 v, int b)
{
    if (b == 0) return v.x;
    if (b == 1) return v.y;
    return v.z;
}

float td_band_gain(int b)
{
    if (b == 0) return TD_GAIN_LOW;
    if (b == 1) return TD_GAIN_MID;
    return TD_GAIN_FINE;
}

float td_a2_band_peak_sq(int b)
{
    return (b == 1) ? TD_A2_PEAK_MID_SQ : 1.0;
}

float td_vec_comp(vec4 v, int k)
{
    if (k == 0) return v.x;
    if (k == 1) return v.y;
    return v.z;
}

// SOTA #5: Grain-free 3x3 neighborhood 3-sigma C^1 soft clamp (matches CPU SoftClampToNeighborhood3Sigma 1:1).
float td_soft_clamp_nbr_3sigma(float refVal, float mu, float sig)
{
    if (td_is_bad(refVal) || td_is_bad(mu) || td_is_bad(sig))
        return td_is_bad(mu) ? 0.0 : mu;
    if (!(sig > TD_NUM_FLOOR))
        return mu;
    float gamma = sqrt(TD_HUBER_KNEE_SQ);
    float r0 = sqrt(8.0) * sig;
    float d = refVal - mu;
    float absD = abs(d);
    if (absD <= r0)
        return refVal;
    float shoulder = (gamma - sqrt(8.0)) * sig;
    float excess = absD - r0;
    float clampedMag = r0 + shoulder * (excess / (excess + shoulder));
    return mu + ((d >= 0.0) ? clampedMag : -clampedMag);
}

// Pass 3C Layer 3: Salvi TAA 3x3 min/max + 3-sigma variance envelope strictly inside quantization-cell slack qFloor.
// Exact 1:1 mirror of CPU ClampToSalvi3x3Envelope in TdV2BlendMath.h.
float td_dpb_salvi_3x3_clamp(float refVal, float minV, float maxV, float mu, float sig, float qFloor)
{
    if (td_is_bad(refVal) || td_is_bad(minV) || td_is_bad(maxV) || td_is_bad(mu) || td_is_bad(sig) || td_is_bad(qFloor))
        return td_is_bad(mu) ? 0.0 : mu;
    float q = max(0.0, qFloor);
    float gamma = sqrt(TD_HUBER_KNEE_SQ);
    float boxLo = minV - q;
    float boxHi = maxV + q;
    float varLo = mu - gamma * max(0.0, sig) - q;
    float varHi = mu + gamma * max(0.0, sig) + q;
    float lo = max(boxLo, varLo);
    float hi = min(boxHi, varHi);
    if (lo > hi) { lo = boxLo; hi = boxHi; }
    return clamp(refVal, lo, hi);
}

float td_p3_accum_ref(bool activeRef, float ownWk, float curV, float refV,
                      bool applyNbrClamp, bool applyDpbEnv, float nbrMean, float nbrSigma, float nbrMin, float nbrMax, float qFloor,
                      float c00, float c10, float c01, float c11, float q00v, float q10v, float q01v, float q11v,
                      float a00, float a10, float a01, float a11, bool enableHuber,
                      bool renormActive, float act00, float act10, float act01, float act11)
{
    if (!activeRef || ownWk <= 0.0)
        return 0.0;
#if TD_NEED_NBR_CLAMP
    float rv = applyDpbEnv
        ? td_dpb_salvi_3x3_clamp(refV, nbrMin, nbrMax, nbrMean, nbrSigma, qFloor)
        : (applyNbrClamp ? td_soft_clamp_nbr_3sigma(refV, nbrMean, nbrSigma) : refV);
#else
    float rv = refV;
#endif
    float diff = curV - rv;
    if (td_is_bad(diff))
        return 0.0;
    if (td_is_bad(c00) || td_is_bad(c10) || td_is_bad(c01) || td_is_bad(c11))
        return 0.0;
    float wEff = 0.0;
    if (enableHuber)
    {
        float diffSq = diff * diff;
        if (td_is_bad(diffSq))
            return 0.0;
#if TD_CELL_PX == 16
        float k00 = q00v, k10 = q10v, k01 = q01v, k11 = q11v;
        float kMin = min(min(k00, k10), min(k01, k11));
        if (kMin < 0.0)
            return 0.0;
#else
        if (td_is_bad(q00v) || td_is_bad(q10v) || td_is_bad(q01v) || td_is_bad(q11v))
            return 0.0;
        float k00 = TD_HUBER_KNEE_SQ * max(q00v, TD_NUM_FLOOR);
        float k10 = TD_HUBER_KNEE_SQ * max(q10v, TD_NUM_FLOOR);
        float k01 = TD_HUBER_KNEE_SQ * max(q01v, TD_NUM_FLOOR);
        float k11 = TD_HUBER_KNEE_SQ * max(q11v, TD_NUM_FLOOR);
        float kMin = min(min(k00, k10), min(k01, k11));
#endif
        if (diffSq > kMin)
        {
            float invDiffSq = 1.0 / diffSq;
            float p00 = (diffSq > k00) ? (k00 * invDiffSq) : 1.0;
            float p10 = (diffSq > k10) ? (k10 * invDiffSq) : 1.0;
            float p01 = (diffSq > k01) ? (k01 * invDiffSq) : 1.0;
            float p11 = (diffSq > k11) ? (k11 * invDiffSq) : 1.0;
            wEff = a00 * c00 * p00 + a10 * c10 * p10 + a01 * c01 * p01 + a11 * c11 * p11;
        }
        else
        {
            wEff = a00 * c00 + a10 * c10 + a01 * c01 + a11 * c11;
        }
#if TD_ACTIVE_CORNER_HUBER_RENORM
        if (renormActive)
        {
            float actSum = a00 * act00 + a10 * act10 + a01 * act01 + a11 * act11;
            wEff = (actSum > TD_NUM_FLOOR) ? (wEff / actSum) : 0.0;
        }
#endif
    }
    else
    {
        wEff = a00 * c00 + a10 * c10 + a01 * c01 + a11 * c11;
    }
    return (wEff > 0.0) ? (-wEff * diff) : 0.0;
}
)GLSL";

	// Split into Part1 + Part2 to stay well below MSVC's 16,380-byte raw string literal limit (C2026).
	extern const char* const kPass3BlendAndBoundPart1 = R"GLSL(
int wgX = int(gl_WorkGroupID.x);
int wgY = int(gl_WorkGroupID.y);
int baseX = wgX * 16;
int baseY = wgY * 16;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
ivec2 p = ivec2(baseX + lx, baseY + ly);

int K = int(round(u_k));
int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
ivec4 halfActive = ivec4(int(round(u_hax0)), int(round(u_hay0)), int(round(u_hax1)), int(round(u_hay1)));
bool validRect = (ax1 > ax0) && (ay1 > ay0);
bool enableNbrClamp = (u_enable_nbr_soft_clamp > 0.5);
bool enableRegionTailoring = (u_enable_region_tailoring > 0.5);

// Pass 3A Phase A zero-loss outside-active tile early-out BEFORE any LDS load or barrier!
#if defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
if (!validRect || (baseX + 15 < ax0) || (baseX >= ax1) || (baseY + 15 < ay0) || (baseY >= ay1))
{
    if (p.x < TD_W && p.y < TD_H)
        imageStore(delta_out, p, vec4(0.0));
    return;
}
#endif

// Workgroup-uniform cooperative LDS loads BEFORE any early return (FXC cs_5_0 barrier safe!).
// M1/H3/OPT: Both td_sh_mh and td_p3_clean_y are compiled out when OFF (drops default-OFF LDS 6,356 B -> 2,468 B = 100% occupancy!).
#if TD_NEED_NBR_CLAMP || TD_NEED_DERIVED_PX_EDGE
{
    int xMin = ax0;
    int xMax = max(ax0, ax1 - 1);
    int yMin = ay0;
    int yMax = max(ay0, ay1 - 1);
    for (int idx = tid; idx < 324; idx += 256)
    {
        int ty = idx / 18;
        int tx = idx % 18;
        int gx = baseX - 1 + tx;
        int gy = baseY - 1 + ty;
        int sx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_W - 1);
        int sy = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_H - 1);
#if TD_COMPACT_BANDS
        vec2 mhS = td_unpack_band_mh(texelFetch(cur_bands_mh, ivec2(sx, sy), 0).xy);
#if TD_NEED_NBR_CLAMP
        {
            float lS = td_sample_half_ld3(cur_bands_ld3, ivec2(sx, sy), halfActive).x;
            td_sh_mh[ty][tx] = vec2(mhS.x - lS, mhS.y);
        }
#endif
#if TD_NEED_DERIVED_PX_EDGE
        td_p3_clean_y[ty][tx] = mhS.x + mhS.y;
#endif
#else
        vec4 cbS = texelFetch(cur_bands, ivec2(sx, sy), 0);
#if TD_NEED_NBR_CLAMP
        td_sh_mh[ty][tx] = cbS.yz;
#endif
#if TD_NEED_DERIVED_PX_EDGE
        td_p3_clean_y[ty][tx] = cbS.x + cbS.y + cbS.z;
#endif
#endif
    }
}
#endif
#if TD_CELL_PX == 16
int wgCx = min(TD_CW - 1, wgX);
int wgCy = min(TD_CH - 1, wgY);
if (tid < 27)
{
    int bIdx = tid / 9;
    int q = tid % 9;
    int dx = (q % 3) - 1;
    int dy = (q / 3) - 1;
    int ncx = clamp(wgCx + dx, 0, TD_CW - 1);
    int ncy = clamp(wgCy + dy, 0, TD_CH - 1);
    td_p3_cw[tid] = texelFetch(cell_weights, ivec2(bIdx * TD_CW + ncx, ncy), 0);
    vec4 cdRaw = texelFetch(cell_diag_c, ivec2(bIdx * TD_CW + ncx, ncy), 0);
    td_p3_cd[tid] = vec4(
        td_is_bad(cdRaw.x) ? -1.0 : (TD_HUBER_KNEE_SQ * max(cdRaw.x, TD_NUM_FLOOR)),
        td_is_bad(cdRaw.y) ? -1.0 : (TD_HUBER_KNEE_SQ * max(cdRaw.y, TD_NUM_FLOOR)),
        td_is_bad(cdRaw.z) ? -1.0 : (TD_HUBER_KNEE_SQ * max(cdRaw.z, TD_NUM_FLOOR)),
        cdRaw.w);
    if (tid < 9)
    {
        float rawSc = (u_cell_prior_has_step_scale > 0.5) ? texelFetch(cell_prior, ivec2(wgCx, wgCy), 0).z : 1.0;
        float cSc = (td_is_bad(rawSc) || !(rawSc > 0.0)) ? 0.0 : clamp(rawSc, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX);
        if (tid == 0)
        {
            td_p3_step_scale = cSc;
            float u0 = max(0.0, texelFetch(cell_weights, ivec2(1 * TD_CW + wgCx, wgCy), 0).w);
            float u1 = max(0.0, texelFetch(cell_weights, ivec2(2 * TD_CW + wgCx, wgCy), 0).w);
            float u2 = max(0.0, texelFetch(cell_diag_c,  ivec2(2 * TD_CW + wgCx, wgCy), 0).w);
            float debL = max(0.0, texelFetch(cell_diag_c, ivec2(1 * TD_CW + wgCx, wgCy), 0).w);
            if (u_enable_region_deband > 0.5 && debL > 0.0 && u_pixel_bound_kappa > TD_NUM_FLOOR)
            {
                float dr = debL / u_pixel_bound_kappa;
                u0 = max(u0, dr * dr);
            }
            td_p3_bound[0] = u_pixel_bound_kappa * sqrt(u0);
            td_p3_bound[1] = u_pixel_bound_kappa * sqrt(u1);
            td_p3_bound[2] = u_pixel_bound_kappa * sqrt(u2);
            td_p3_bound[3] = u_pixel_bound_kappa * sqrt(u0 + u1 + u2);
        }
        float a2V = (u_a2_valid > 0.5) ? (u_a2_total_var * cSc * cSc) : 0.0;
        float effNf = sqrt(max(TD_BASE_QUANT_VAR, a2V));
        float sQ = max(cdRaw.w, effNf);
        td_p3_inv2s2[tid] = -0.5 / (sQ * sQ);
    }
}
#endif
#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
ivec2 hLo = halfActive.xy;
ivec2 hHi = max(halfActive.xy, halfActive.zw - ivec2(1));
ivec2 hBase = ivec2(wgX * 8 - 1, wgY * 8 - 1);
bool ldsHalfOk = (hBase.x <= hHi.x && hBase.x + 9 >= hLo.x && hBase.y <= hHi.y && hBase.y + 9 >= hLo.y);
if (ldsHalfOk && tid < 100)
{
    int hy = tid / 10;
    int hx = tid % 10;
    ivec2 hq = clamp(ivec2(hBase.x + hx, hBase.y + hy), hLo, hHi);
    td_p3_l[tid] = td_unpack_band_l(texelFetch(cur_bands_ld3, hq, 0).x);
    if (K > 0) td_p3_l[100 + tid] = td_unpack_band_l(texelFetch(ref_bands_ld3_0, hq, 0).x);
#if TD_REF_K > 1
    if (K > 1) td_p3_l[200 + tid] = td_unpack_band_l(texelFetch(ref_bands_ld3_1, hq, 0).x);
#endif
#if TD_REF_K > 2
    if (K > 2) td_p3_l[300 + tid] = td_unpack_band_l(texelFetch(ref_bands_ld3_2, hq, 0).x);
#endif
}
#endif
memoryBarrierShared();
barrier();

if (p.x >= TD_W || p.y >= TD_H)
    return;

if (p.x < ax0 || p.x >= ax1 || p.y < ay0 || p.y >= ay1)
{
    imageStore(delta_out, p, vec4(0.0));
    return;
}

#if (TD_CELL_PX == 16) && defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
{
    vec3 wMax = max(td_p3_cw[4].xyz, max(td_p3_cw[13].xyz, td_p3_cw[22].xyz));
    bool hasExtEdge = enableRegionTailoring && ((u_has_edge_map_plane > 0.5) || (u_has_edge_map_cells > 0.5));
    if (!hasExtEdge && !(wMax.x > 0.0) && !(wMax.y > 0.0) && !(wMax.z > 0.0))
    {
        imageStore(delta_out, p, vec4(0.0));
        return;
    }
}
#endif

bool enableHuber = (u_enable_per_corner_huber > 0.5);
int bx0 = int(round(u_bx0));
int by0 = int(round(u_by0));
int bx1 = int(round(u_bx1));
int by1 = int(round(u_by1));

int cx = min(TD_CW - 1, p.x / TD_CELL_PX);
int cy = min(TD_CH - 1, p.y / TD_CELL_PX);
#if TD_CELL_PX == 16
float cellStepScale = td_p3_step_scale;
#else
float rawStepScale = (u_cell_prior_has_step_scale > 0.5) ? texelFetch(cell_prior, ivec2(cx, cy), 0).z : 1.0;
float cellStepScale = (td_is_bad(rawStepScale) || !(rawStepScale > 0.0)) ? 0.0 : clamp(rawStepScale, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX);
#endif
float cellStepScaleSq = cellStepScale * cellStepScale;

bool inFull8x8 = (u_xform_8x8 > 0.5) && (bx0 < bx1) && (by0 < by1) &&
                 (p.x >= bx0) && (p.x < bx1) && (p.y >= by0) && (p.y < by1);

float gx = (float(p.x) + 0.5) / float(TD_CELL_PX) - 0.5;
float gy = (float(p.y) + 0.5) / float(TD_CELL_PX) - 0.5;
int x0 = clamp(int(floor(gx)), 0, TD_CW - 1);
int y0 = clamp(int(floor(gy)), 0, TD_CH - 1);
int x1 = min(TD_CW - 1, x0 + 1);
int y1 = min(TD_CH - 1, y0 + 1);
float tx = clamp(gx - float(x0), 0.0, 1.0);
float ty = clamp(gy - float(y0), 0.0, 1.0);

#if TD_CELL_PX == 16
int q00 = (y0 - wgCy + 1) * 3 + (x0 - wgCx + 1);
int q10 = (y0 - wgCy + 1) * 3 + (x1 - wgCx + 1);
int q01 = (y1 - wgCy + 1) * 3 + (x0 - wgCx + 1);
int q11 = (y1 - wgCy + 1) * 3 + (x1 - wgCx + 1);
vec4 ownW0 = td_p3_cw[4];
vec4 ownW1 = td_p3_cw[13];
vec4 ownW2 = td_p3_cw[22];
vec4 anyOwnW = max(ownW0, max(ownW1, ownW2));
#endif

#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
int p3I00 = 0, p3I10 = 0, p3I01 = 0, p3I11 = 0;
vec2 p3F = vec2(0.0);
if (ldsHalfOk)
{
    vec2 hc = clamp((vec2(p) - vec2(0.5)) * 0.5, vec2(hLo), vec2(hHi));
    ivec2 hi0 = ivec2(floor(hc));
    ivec2 hi1 = min(hHi, hi0 + ivec2(1));
    int rx0 = clamp(hi0.x - hBase.x, 0, 9); int rx1 = clamp(hi1.x - hBase.x, 0, 9);
    int ry0 = clamp(hi0.y - hBase.y, 0, 9); int ry1 = clamp(hi1.y - hBase.y, 0, 9);
    p3F = hc - vec2(hi0);
    p3I00 = ry0 * 10 + rx0; p3I10 = ry0 * 10 + rx1;
    p3I01 = ry1 * 10 + rx0; p3I11 = ry1 * 10 + rx1;
}
float curL = ldsHalfOk ? td_p3_sample_l_eval(0, p3I00, p3I10, p3I01, p3I11, p3F) : td_sample_half_ld3(cur_bands_ld3, p, halfActive).x;
#if TD_NEED_NBR_CLAMP
vec2 curMh = td_sh_mh[ly + 1][lx + 1];
vec4 curB = vec4(curL, curMh.x, curMh.y, 0.0);
#else
vec2 curMh = td_unpack_band_mh(texelFetch(cur_bands_mh, p, 0).xy);
vec4 curB = vec4(curL, curMh.x - curL, curMh.y, 0.0);
#endif
#else
vec4 curB = td_fetch_cur_band(p, halfActive);
#endif

uint packedFl = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
bool refOk0 = (K > 0) && ((td_unpack_ref_flags(packedFl, 0) & 1) != 0);
bool refOk1 = (K > 1) && ((td_unpack_ref_flags(packedFl, 1) & 1) != 0);
bool refOk2 = (K > 2) && ((td_unpack_ref_flags(packedFl, 2) & 1) != 0);
vec4 refB0 = vec4(0.0), refB1 = vec4(0.0), refB2 = vec4(0.0);
#if TD_CELL_PX == 16
if (refOk0 && anyOwnW.x > 0.0)
#else
if (refOk0)
#endif
{
#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
    vec2 rMh = td_unpack_band_mh(texelFetch(ref_bands_mh_0, p, 0).xy);
    float rL = ldsHalfOk ? td_p3_sample_l_eval(100, p3I00, p3I10, p3I01, p3I11, p3F) : td_sample_half_ld3(ref_bands_ld3_0, p, halfActive).x;
    refB0 = vec4(rL, rMh.x - rL, rMh.y, 0.0);
#else
    refB0 = td_fetch_ref_band(0, p, halfActive);
#endif
}
#if TD_REF_K > 1
#if TD_CELL_PX == 16
if (refOk1 && anyOwnW.y > 0.0)
#else
if (refOk1)
#endif
{
#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
    vec2 rMh = td_unpack_band_mh(texelFetch(ref_bands_mh_1, p, 0).xy);
    float rL = ldsHalfOk ? td_p3_sample_l_eval(200, p3I00, p3I10, p3I01, p3I11, p3F) : td_sample_half_ld3(ref_bands_ld3_1, p, halfActive).x;
    refB1 = vec4(rL, rMh.x - rL, rMh.y, 0.0);
#else
    refB1 = td_fetch_ref_band(1, p, halfActive);
#endif
}
#endif
#if TD_REF_K > 2
#if TD_CELL_PX == 16
if (refOk2 && anyOwnW.z > 0.0)
#else
if (refOk2)
#endif
{
#if TD_COMPACT_BANDS && (TD_CELL_PX == 16)
    vec2 rMh = td_unpack_band_mh(texelFetch(ref_bands_mh_2, p, 0).xy);
    float rL = ldsHalfOk ? td_p3_sample_l_eval(300, p3I00, p3I10, p3I01, p3I11, p3F) : td_sample_half_ld3(ref_bands_ld3_2, p, halfActive).x;
    refB2 = vec4(rL, rMh.x - rL, rMh.y, 0.0);
#else
    refB2 = td_fetch_ref_band(2, p, halfActive);
#endif
}
#endif

// Compute spatial (or Stage A4-1 edge-aware / SOTA #4 clean-luma-guided) 2x2 corner interpolation weights once per pixel.
float a00 = (1.0 - tx) * (1.0 - ty);
float a10 = tx * (1.0 - ty);
float a01 = (1.0 - tx) * ty;
float a11 = tx * ty;
)GLSL";

	extern const char* const kPass3BlendAndBoundPart2 = R"GLSL(
#if !defined(TD_P3_REGION_TAILORING) || TD_P3_REGION_TAILORING
if (enableRegionTailoring)
{
    float curCleanY = curB.x + curB.y + curB.z;
    float baseQVar = TD_BASE_QUANT_VAR;
    float a2PxVar = (u_a2_valid > 0.5) ? (u_a2_total_var * cellStepScaleSq) : 0.0;
    float effNoiseFloor = sqrt(max(baseQVar, a2PxVar));
    float pxEdge = 0.0;
    bool derivePxEdge = false;
    if (u_has_edge_map_plane > 0.5)
    {
        float ev = texelFetch(edge_map, p, 0).x;
        if (td_is_bad(ev))
        {
            imageStore(delta_out, p, vec4(0.0, 2.0, 0.0, 0.0));
            return;
        }
        pxEdge = clamp(ev, 0.0, 1.0);
    }
    else if (u_has_edge_map_cells > 0.5)
    {
        float ev = texelFetch(region_priors, ivec2(cx, cy), 0).y;
        if (td_is_bad(ev))
        {
            imageStore(delta_out, p, vec4(0.0, 2.0, 0.0, 0.0));
            return;
        }
        if (ev >= 0.0)
            pxEdge = clamp(ev, 0.0, 1.0);
        else
            derivePxEdge = true;
    }
    else
    {
        derivePxEdge = true;
    }
#if TD_NEED_DERIVED_PX_EDGE
    if (derivePxEdge)
    {
        float gxY = 0.5 * (td_p3_clean_y[ly + 1][lx + 2] - td_p3_clean_y[ly + 1][lx]);
        float gyY = 0.5 * (td_p3_clean_y[ly + 2][lx + 1] - td_p3_clean_y[ly][lx + 1]);
        pxEdge = td_smoothstep_c1(effNoiseFloor, 3.0 * effNoiseFloor, length(vec2(gxY, gyY)));
    }
#endif
#if TD_CELL_PX == 16
    float mOwn = td_p3_cw[4].w;
    float sdOwn = td_p3_cd[4].w;
    float m00 = td_p3_cw[q00].w, m10 = td_p3_cw[q10].w, m01 = td_p3_cw[q01].w, m11 = td_p3_cw[q11].w;
    float sd00 = td_p3_cd[q00].w, sd10 = td_p3_cd[q10].w, sd01 = td_p3_cd[q01].w, sd11 = td_p3_cd[q11].w;
#else
    float mOwn = texelFetch(cell_weights, ivec2(cx, cy), 0).w;
    float sdOwn = texelFetch(cell_diag_c, ivec2(cx, cy), 0).w;
    float m00 = texelFetch(cell_weights, ivec2(x0, y0), 0).w;
    float m10 = texelFetch(cell_weights, ivec2(x1, y0), 0).w;
    float m01 = texelFetch(cell_weights, ivec2(x0, y1), 0).w;
    float m11 = texelFetch(cell_weights, ivec2(x1, y1), 0).w;
    float sd00 = texelFetch(cell_diag_c, ivec2(x0, y0), 0).w;
    float sd10 = texelFetch(cell_diag_c, ivec2(x1, y0), 0).w;
    float sd01 = texelFetch(cell_diag_c, ivec2(x0, y1), 0).w;
    float sd11 = texelFetch(cell_diag_c, ivec2(x1, y1), 0).w;
#endif
    float s00 = max(sd00, effNoiseFloor), s10 = max(sd10, effNoiseFloor), s01 = max(sd01, effNoiseFloor), s11 = max(sd11, effNoiseFloor);
    float dL00 = curCleanY - m00, dL10 = curCleanY - m10, dL01 = curCleanY - m01, dL11 = curCleanY - m11;
    bool own00 = (x0 == cx && y0 == cy);
    bool own10 = (x1 == cx && y0 == cy);
    bool own01 = (x0 == cx && y1 == cy);
    bool own11 = (x1 == cx && y1 == cy);
    float es00 = own00 ? 1.0 : ((1.0 - pxEdge) * (1.0 - td_smoothstep_c1(1.0, 3.0, abs(m00 - mOwn) / max(max(sdOwn, sd00), effNoiseFloor))));
    float es10 = own10 ? 1.0 : ((1.0 - pxEdge) * (1.0 - td_smoothstep_c1(1.0, 3.0, abs(m10 - mOwn) / max(max(sdOwn, sd10), effNoiseFloor))));
    float es01 = own01 ? 1.0 : ((1.0 - pxEdge) * (1.0 - td_smoothstep_c1(1.0, 3.0, abs(m01 - mOwn) / max(max(sdOwn, sd01), effNoiseFloor))));
    float es11 = own11 ? 1.0 : ((1.0 - pxEdge) * (1.0 - td_smoothstep_c1(1.0, 3.0, abs(m11 - mOwn) / max(max(sdOwn, sd11), effNoiseFloor))));
    float sw00 = a00 * exp(-(dL00 * dL00) / (2.0 * s00 * s00)) * es00;
    float sw10 = a10 * exp(-(dL10 * dL10) / (2.0 * s10 * s10)) * es10;
    float sw01 = a01 * exp(-(dL01 * dL01) / (2.0 * s01 * s01)) * es01;
    float sw11 = a11 * exp(-(dL11 * dL11) / (2.0 * s11 * s11)) * es11;
    float swSum = sw00 + sw10 + sw01 + sw11;
    if (swSum > TD_NUM_FLOOR)
    {
        float invSw = 1.0 / swSum;
        a00 = sw00 * invSw; a10 = sw10 * invSw; a01 = sw01 * invSw; a11 = sw11 * invSw;
    }
    else
    {
        a00 = own00 ? 1.0 : 0.0;
        a10 = (!own00 && own10) ? 1.0 : 0.0;
        a01 = (!own00 && !own10 && own01) ? 1.0 : 0.0;
        a11 = (!own00 && !own10 && !own01) ? 1.0 : 0.0;
    }
}
#endif
#if !defined(TD_P3_EDGE_AWARE) || TD_P3_EDGE_AWARE
if (!enableRegionTailoring && u_enable_edge_aware_upsample > 0.5)
{
    float curCleanY = curB.x + curB.y + curB.z;
#if TD_CELL_PX == 16
    float dL00 = curCleanY - td_p3_cw[q00].w;
    float dL10 = curCleanY - td_p3_cw[q10].w;
    float dL01 = curCleanY - td_p3_cw[q01].w;
    float dL11 = curCleanY - td_p3_cw[q11].w;
    float sw00 = a00 * exp((dL00 * dL00) * td_p3_inv2s2[q00]);
    float sw10 = a10 * exp((dL10 * dL10) * td_p3_inv2s2[q10]);
    float sw01 = a01 * exp((dL01 * dL01) * td_p3_inv2s2[q01]);
    float sw11 = a11 * exp((dL11 * dL11) * td_p3_inv2s2[q11]);
#else
    float baseQVar = TD_BASE_QUANT_VAR;
    float a2PxVar = (u_a2_valid > 0.5) ? (u_a2_total_var * cellStepScaleSq) : 0.0;
    float effNoiseFloor = sqrt(max(baseQVar, a2PxVar));
    float m00 = texelFetch(cell_weights, ivec2(x0, y0), 0).w;
    float m10 = texelFetch(cell_weights, ivec2(x1, y0), 0).w;
    float m01 = texelFetch(cell_weights, ivec2(x0, y1), 0).w;
    float m11 = texelFetch(cell_weights, ivec2(x1, y1), 0).w;
    float s00 = max(texelFetch(cell_diag_c, ivec2(x0, y0), 0).w, effNoiseFloor);
    float s10 = max(texelFetch(cell_diag_c, ivec2(x1, y0), 0).w, effNoiseFloor);
    float s01 = max(texelFetch(cell_diag_c, ivec2(x0, y1), 0).w, effNoiseFloor);
    float s11 = max(texelFetch(cell_diag_c, ivec2(x1, y1), 0).w, effNoiseFloor);
    float dL00 = curCleanY - m00;
    float dL10 = curCleanY - m10;
    float dL01 = curCleanY - m01;
    float dL11 = curCleanY - m11;
    float sw00 = a00 * exp(-(dL00 * dL00) / (2.0 * s00 * s00));
    float sw10 = a10 * exp(-(dL10 * dL10) / (2.0 * s10 * s10));
    float sw01 = a01 * exp(-(dL01 * dL01) / (2.0 * s01 * s01));
    float sw11 = a11 * exp(-(dL11 * dL11) / (2.0 * s11 * s11));
#endif
    float swSum = sw00 + sw10 + sw01 + sw11;
    if (swSum > TD_NUM_FLOOR)
    {
        float invSw = 1.0 / swSum;
        a00 = sw00 * invSw;
        a10 = sw10 * invSw;
        a01 = sw01 * invSw;
        a11 = sw11 * invSw;
    }
}
#endif

// H5 + Speedup #5: Compute M and H 3x3 neighborhood stats ONLY when legacy SOTA #5 is ON OR carried ref has active M/H weight!
int p3AncIdx = int(round(u_anchor_ref_idx));
bool enableDpbEnvClamp = (u_enable_dpb_env_clamp > 0.5);
#if TD_CELL_PX == 16
float ancOwnM = (p3AncIdx == 0) ? td_p3_cw[13].x : ((p3AncIdx == 1) ? td_p3_cw[13].y : ((p3AncIdx == 2) ? td_p3_cw[13].z : 0.0));
float ancOwnH = (p3AncIdx == 0) ? td_p3_cw[22].x : ((p3AncIdx == 1) ? td_p3_cw[22].y : ((p3AncIdx == 2) ? td_p3_cw[22].z : 0.0));
#else
vec4 ancOwnW1 = (p3AncIdx >= 0) ? texelFetch(cell_weights, ivec2(1 * TD_CW + cx, cy), 0) : vec4(0.0);
vec4 ancOwnW2 = (p3AncIdx >= 0) ? texelFetch(cell_weights, ivec2(2 * TD_CW + cx, cy), 0) : vec4(0.0);
float ancOwnM = (p3AncIdx == 0) ? ancOwnW1.x : ((p3AncIdx == 1) ? ancOwnW1.y : ((p3AncIdx == 2) ? ancOwnW1.z : 0.0));
float ancOwnH = (p3AncIdx == 0) ? ancOwnW2.x : ((p3AncIdx == 1) ? ancOwnW2.y : ((p3AncIdx == 2) ? ancOwnW2.z : 0.0));
#endif
bool ancActiveMH = enableDpbEnvClamp && (p3AncIdx >= 0) && ((ancOwnM > 0.0) || (ancOwnH > 0.0));
vec2 nbrMeanMH = curB.yz;
vec2 nbrSigMH = vec2(0.0);
vec2 nbrMinMH = curB.yz;
vec2 nbrMaxMH = curB.yz;
#if TD_NEED_NBR_CLAMP
if (enableNbrClamp || ancActiveMH)
{
    vec2 sumS = vec2(0.0);
    vec2 sumSq = vec2(0.0);
    nbrMinMH = curB.yz;
    nbrMaxMH = curB.yz;
    for (int dy = 0; dy <= 2; ++dy)
    {
        for (int dx = 0; dx <= 2; ++dx)
        {
            vec2 vS = td_sh_mh[ly + dy][lx + dx];
            nbrMinMH = min(nbrMinMH, vS);
            nbrMaxMH = max(nbrMaxMH, vS);
            vec2 s = vS - curB.yz;
            sumS += s;
            sumSq += s * s;
        }
    }
    vec2 meanS = sumS / 9.0;
    nbrMeanMH = curB.yz + meanS;
    nbrSigMH = sqrt(max(vec2(0.0), (sumSq / 9.0) - meanS * meanS));
}
#endif

#if TD_CELL_PX == 16
float cellU0 = max(0.0, td_p3_cw[13].w);
float cellU1 = max(0.0, td_p3_cw[22].w);
float cellU2 = max(0.0, td_p3_cd[22].w);
float cellDebandBoundL = max(0.0, td_p3_cd[13].w);
#else
float cellU0 = max(0.0, texelFetch(cell_weights, ivec2(1 * TD_CW + cx, cy), 0).w);
float cellU1 = max(0.0, texelFetch(cell_weights, ivec2(2 * TD_CW + cx, cy), 0).w);
float cellU2 = max(0.0, texelFetch(cell_diag_c,  ivec2(2 * TD_CW + cx, cy), 0).w);
float cellDebandBoundL = max(0.0, texelFetch(cell_diag_c, ivec2(1 * TD_CW + cx, cy), 0).w);
#endif
if (u_enable_region_deband > 0.5 && cellDebandBoundL > 0.0 && u_pixel_bound_kappa > TD_NUM_FLOOR)
{
    float debRatio = cellDebandBoundL / u_pixel_bound_kappa;
    cellU0 = max(cellU0, debRatio * debRatio);
}

float totalDelta = 0.0;
float boundedDelta = 0.0;
float sumBandVar = cellU0 + cellU1 + cellU2;
float boundEngaged = 0.0;

bool rtLmOnlyP3 = (u_realtime_lm_only > 0.5);
for (int b = 0; b < 3; ++b)
{
    if (rtLmOnlyP3 && b == 2)
        continue;
    float curV = (b == 0) ? curB.x : ((b == 1) ? curB.y : curB.z);
    float r0v  = (b == 0) ? refB0.x : ((b == 1) ? refB0.y : refB0.z);
    float r1v  = (b == 0) ? refB1.x : ((b == 1) ? refB1.y : refB1.z);
    float r2v  = (b == 0) ? refB2.x : ((b == 1) ? refB2.y : refB2.z);
    bool applyLegacyNbr = enableNbrClamp && (b >= 1);
    float ancOwnB = (b == 1) ? ancOwnM : ((b == 2) ? ancOwnH : 0.0);
    bool applyDpbEnv = enableDpbEnvClamp && (b >= 1) && (p3AncIdx >= 0) && (ancOwnB > 0.0);
    float nbrMean = (b == 1) ? nbrMeanMH.x : nbrMeanMH.y;
    float nbrSigma = (b == 1) ? nbrSigMH.x : nbrSigMH.y;
    float nbrMin = (b == 1) ? nbrMinMH.x : nbrMinMH.y;
    float nbrMax = (b == 1) ? nbrMaxMH.x : nbrMaxMH.y;
    float bandVar = (b == 0) ? cellU0 : ((b == 1) ? cellU1 : cellU2);
    float qFloorB = applyDpbEnv ? (u_pixel_bound_kappa * sqrt(max(TD_BASE_QUANT_VAR * td_band_gain(b), max(0.0, bandVar)))) : 0.0;
#if TD_CELL_PX == 16
    int bOff = b * 9;
    vec4 ownW = td_p3_cw[bOff + 4];
    vec4 w00 = td_p3_cw[bOff + q00];
    vec4 w10 = td_p3_cw[bOff + q10];
    vec4 w01 = td_p3_cw[bOff + q01];
    vec4 w11 = td_p3_cw[bOff + q11];
    vec4 d00 = td_p3_cd[bOff + q00];
    vec4 d10 = td_p3_cd[bOff + q10];
    vec4 d01 = td_p3_cd[bOff + q01];
    vec4 d11 = td_p3_cd[bOff + q11];
#else
    vec4 ownW = texelFetch(cell_weights, ivec2(b * TD_CW + cx, cy), 0);
    vec4 w00 = texelFetch(cell_weights, ivec2(b * TD_CW + x0, y0), 0);
    vec4 w10 = texelFetch(cell_weights, ivec2(b * TD_CW + x1, y0), 0);
    vec4 w01 = texelFetch(cell_weights, ivec2(b * TD_CW + x0, y1), 0);
    vec4 w11 = texelFetch(cell_weights, ivec2(b * TD_CW + x1, y1), 0);
    vec4 d00 = texelFetch(cell_diag_c, ivec2(b * TD_CW + x0, y0), 0);
    vec4 d10 = texelFetch(cell_diag_c, ivec2(b * TD_CW + x1, y0), 0);
    vec4 d01 = texelFetch(cell_diag_c, ivec2(b * TD_CW + x0, y1), 0);
    vec4 d11 = texelFetch(cell_diag_c, ivec2(b * TD_CW + x1, y1), 0);
#endif

    // Pass 5 (Lever 2): Active-cell surviving-corner renormalization (matches CPU SpatialBilinearHuberWeightRenorm 1:1).
    bool renormActive = (TD_ACTIVE_CORNER_HUBER_RENORM != 0) && enableHuber && !enableRegionTailoring && !(u_enable_edge_aware_upsample > 0.5);
    float act00 = ((w00.x + w00.y + w00.z) > 0.0) ? 1.0 : 0.0;
    float act10 = ((w10.x + w10.y + w10.z) > 0.0) ? 1.0 : 0.0;
    float act01 = ((w01.x + w01.y + w01.z) > 0.0) ? 1.0 : 0.0;
    float act11 = ((w11.x + w11.y + w11.z) > 0.0) ? 1.0 : 0.0;

    // H5: Apply Layer-3 Salvi 3x3 envelope clamp STRICTLY to carried ref slot (k == p3AncIdx), NEVER local prevPeak/nextPeak!
    float bandDelta = 0.0;
    bandDelta += td_p3_accum_ref(refOk0, ownW.x, curV, r0v, applyLegacyNbr, applyDpbEnv && (p3AncIdx == 0), nbrMean, nbrSigma, nbrMin, nbrMax, qFloorB,
                                 w00.x, w10.x, w01.x, w11.x, d00.x, d10.x, d01.x, d11.x, a00, a10, a01, a11, enableHuber,
                                 renormActive, act00, act10, act01, act11);
#if TD_REF_K > 1
    bandDelta += td_p3_accum_ref(refOk1, ownW.y, curV, r1v, applyLegacyNbr, applyDpbEnv && (p3AncIdx == 1), nbrMean, nbrSigma, nbrMin, nbrMax, qFloorB,
                                 w00.y, w10.y, w01.y, w11.y, d00.y, d10.y, d01.y, d11.y, a00, a10, a01, a11, enableHuber,
                                 renormActive, act00, act10, act01, act11);
#endif
#if TD_REF_K > 2
    bandDelta += td_p3_accum_ref(refOk2, ownW.z, curV, r2v, applyLegacyNbr, applyDpbEnv && (p3AncIdx == 2), nbrMean, nbrSigma, nbrMin, nbrMax, qFloorB,
                                 w00.z, w10.z, w01.z, w11.z, d00.z, d10.z, d01.z, d11.z, a00, a10, a01, a11, enableHuber,
                                 renormActive, act00, act10, act01, act11);
#endif

    float clampedBand = bandDelta;
    if (abs(bandDelta) > 0.0)
    {
#if TD_CELL_PX == 16
        float bound = td_p3_bound[b];
#else
        float bound = u_pixel_bound_kappa * sqrt(max(0.0, bandVar));
#endif
        clampedBand = clamp(bandDelta, -bound, bound);
        if (!inFull8x8)
        {
            boundEngaged = 1.0;
            bandDelta = clampedBand;
        }
    }
    totalDelta += bandDelta;
    boundedDelta += clampedBand;
}

// TD-U3 (H-1 / Owner D3): Joint cross-band limit |sum_j Delta_j(p)| <= kappa * sqrt(sum_j U_j(block)).
if (u_enable_joint_bound > 0.5)
{
#if TD_CELL_PX == 16
    float jointBound = td_p3_bound[3];
#else
    float jointBound = u_pixel_bound_kappa * sqrt(max(0.0, sumBandVar));
#endif
    if (abs(boundedDelta) > 0.0)
        boundedDelta = clamp(boundedDelta, -jointBound, jointBound);
    if (!inFull8x8 && abs(totalDelta) > 0.0)
    {
        boundEngaged = 1.0;
        totalDelta = clamp(totalDelta, -jointBound, jointBound);
    }
}

float outX = td_is_bad(totalDelta) ? 0.0 : totalDelta;
float outY = inFull8x8 ? (td_is_bad(boundedDelta) ? 0.0 : boundedDelta) : boundEngaged;
imageStore(delta_out, p, vec4(outX, outY, 0.0, 0.0));
)GLSL";

	const std::string& CachedPass3BlendAndBoundBody()
	{
		static const std::string cached = std::string(kPass3BlendAndBoundPart1) + kPass3BlendAndBoundPart2;
		return cached;
	}

	std::string BuildPass3BlendAndBoundBody()
	{
		return CachedPass3BlendAndBoundBody();
	}

	// ---- PASS 3B: Optional Codec-Grid-Aligned 8x8 DCT-II STRICT/CELL POCS (Speedup 7: Empty-Block Fetch Skip) ----
	// Dispatch: ceil(TD_W / 8) x ceil(TD_H / 8), group 8x8 (1 workgroup per codec-aligned 8x8 block).
	// Inputs: delta_in (w x h RG32F), cur_clean (w x h R32F), pred_clean (w x h R32F, bit-exact refs[0].clean).
	// Output: delta_out (w x h RG32F: .x = delta, .y = 1.0 when pixel-domain bound engaged).
	extern const char* const kPass3bDctHeader = R"GLSL(
shared float td_s_sent[64];
shared float td_s_blend[64];
shared float td_s_tmp[64];
shared float td_s_sent_dct[64];
shared uint td_s_nz[64];

float td_project_coeff(float sentCoeff, float blendCoeff, float stepDelta, bool strictMode)
{
    if (td_is_bad(sentCoeff) || td_is_bad(blendCoeff) || td_is_bad(stepDelta) || td_is_bad(u_deadzone_phi) ||
        stepDelta <= 0.0 || u_deadzone_phi < 0.0 || u_deadzone_phi >= 1.0)
        return td_is_bad(sentCoeff) ? 0.0 : sentCoeff;

    float theta = (1.0 - u_deadzone_phi) * stepDelta;
    float absSent = abs(sentCoeff);
    // Keep quantization level in float (avoids 32-bit int overflow on very small stepDelta).
    float level = 0.0;
    if (absSent >= theta)
    {
        float mag = floor(absSent / stepDelta + u_deadzone_phi);
        level = (sentCoeff >= 0.0) ? mag : -mag;
    }
    if (level == 0.0)
        return clamp(blendCoeff, -theta, theta);
    if (strictMode)
        return sentCoeff;

    float lo = 0.0;
    float hi = 0.0;
    if (level > 0.0)
    {
        lo = (level - u_deadzone_phi) * stepDelta;
        hi = (level + 1.0 - u_deadzone_phi) * stepDelta;
    }
    else
    {
        lo = (level - 1.0 + u_deadzone_phi) * stepDelta;
        hi = (level + u_deadzone_phi) * stepDelta;
    }
    return clamp(blendCoeff, lo, hi);
}
)GLSL";

	extern const char* const kPass3bDctPocs = R"GLSL(
ivec2 wg = ivec2(gl_WorkGroupID.xy);
ivec2 loc = ivec2(gl_LocalInvocationID.xy);
int bx = wg.x * 8;
int by = wg.y * 8;
ivec2 p = ivec2(bx + loc.x, by + loc.y);
int tid = loc.y * 8 + loc.x;

int bx0 = int(round(u_bx0));
int by0 = int(round(u_by0));
int bx1 = int(round(u_bx1));
int by1 = int(round(u_by1));
int pocsIters = int(round(u_pocs_iters));
bool strictMode = (u_residual_mode > 0.5);

bool blockInInterior = (bx0 < bx1) && (by0 < by1) &&
                       (bx >= bx0) && (bx + 8 <= bx1) &&
                       (by >= by0) && (by + 8 <= by1);

int pCx = min(TD_CW - 1, max(0, p.x) / TD_CELL_PX);
int pCy = min(TD_CH - 1, max(0, p.y) / TD_CELL_PX);
bool isFacePx = (p.x < TD_W && p.y < TD_H) && (texelFetch(cell_focus, ivec2(pCx, pCy), 0).w > 0.5);

if (!blockInInterior)
{
    if (p.x < TD_W && p.y < TD_H)
    {
        vec2 d = texelFetch(delta_in, p, 0).xy;
        if (td_is_bad(d.x))
            d = vec2(0.0, 2.0);
        else if (isFacePx)
            d = vec2(0.0);
        imageStore(delta_out, p, vec4(d, 0.0, 0.0));
    }
    return;
}

vec2 dIn = texelFetch(delta_in, p, 0).xy;
float rawDIn = dIn.x;
float boundedDIn = (isFacePx || td_is_bad(dIn.y)) ? 0.0 : dIn.y;
bool badDIn = td_is_bad(rawDIn);
float dVal = (isFacePx || badDIn) ? 0.0 : rawDIn;
td_s_nz[tid] = ((dVal != 0.0) ? 1u : 0u) | (badDIn ? 2u : 0u) | ((boundedDIn != 0.0) ? 4u : 0u);
memoryBarrierShared();
barrier();
for (int stride = 32; stride > 0; stride >>= 1)
{
    if (tid < stride)
        td_s_nz[tid] = td_s_nz[tid] | td_s_nz[tid + stride];
    memoryBarrierShared();
    barrier();
}

// Keep all barriers in workgroup-uniform flow control (FXC cs_5_0 X3663 safe: zero early returns after groupshared reads!).
// Barrier after reading td_s_nz[0] prevents WAR data race before threads overwrite td_s_nz[tid] with cpBits below!
uint nzFlags = td_s_nz[0];
memoryBarrierShared();
barrier();
bool blkBadIn = ((nzFlags & 2u) != 0u);
bool blkHasDelta = ((nzFlags & 1u) != 0u);
bool blkActive = (blkHasDelta || ((nzFlags & 4u) != 0u)) && !blkBadIn;

// Speedup 7 empty-block fetch skip: defer cur_clean & pred_clean fetches unless block has active non-zero delta.
bool hasExplicitPb = (u_has_explicit_pb > 0.5);
float rawC = 0.0;
float rawP = 0.0;
uint cpBits = 0u; // bit 0 (1u) = non-finite cur/pred, bit 1 (2u) = invalid ref0 validity when using stand-in P_B
if (blkActive)
{
    rawC = texelFetch(cur_clean, p, 0).x;
    rawP = texelFetch(pred_clean, p, 0).x;
    if (td_is_bad(rawC) || td_is_bad(rawP))
        cpBits |= 1u;
    if (!hasExplicitPb)
    {
        uint fl = uint(round(texelFetch(ref_flags, p, 0).x * 65535.0));
        if ((fl & 1u) == 0u)
            cpBits |= 2u;
    }
}
// MEDIUM-6 + M2: NEVER substitute 0.0 for non-finite pred_clean/cur_clean; skip POCS if stand-in ref0 pixel invalid.
td_s_nz[tid] = cpBits;
memoryBarrierShared();
barrier();
for (int stride = 32; stride > 0; stride >>= 1)
{
    if (tid < stride)
        td_s_nz[tid] = td_s_nz[tid] | td_s_nz[tid + stride];
    memoryBarrierShared();
    barrier();
}

uint cpFlags = td_s_nz[0];
#if defined(TD_POCS_HAS_STEP_SCALE) && TD_POCS_HAS_STEP_SCALE
int bCx = min(TD_CW - 1, max(0, bx) / TD_CELL_PX);
int bCy = min(TD_CH - 1, max(0, by) / TD_CELL_PX);
float rawBlockScale = (u_cell_prior_has_step_scale > 0.5) ? texelFetch(cell_prior, ivec2(bCx, bCy), 0).z : 1.0;
bool blkBadScale = td_is_bad(rawBlockScale) || !(rawBlockScale > 0.0);
float blockStepDelta = blkBadScale ? 0.0 : (u_step_delta * clamp(rawBlockScale, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX));
bool blkBad = blkBadIn || ((cpFlags & 1u) != 0u) || blkBadScale;
#else
float blockStepDelta = u_step_delta;
bool blkBad = blkBadIn || ((cpFlags & 1u) != 0u);
#endif
bool blkInvalidRef0 = ((cpFlags & 2u) != 0u);
bool runPocs = blkHasDelta && !blkBad && !blkInvalidRef0;
float cVal = runPocs ? rawC : 0.0;
float pVal = runPocs ? rawP : 0.0;
td_s_sent[tid] = runPocs ? (cVal - pVal) : 0.0;
td_s_blend[tid] = runPocs ? ((cVal + dVal) - pVal) : 0.0;
memoryBarrierShared();
barrier();

// Forward DCT-II of sent residual once (invariant across POCS iterations; barriers unconditional for cs_5_0).
{
    float rowSum = 0.0;
    if (runPocs)
    {
        for (int x = 0; x < 8; ++x)
            rowSum += td_s_sent[loc.y * 8 + x] * TD_DCT8_BASIS[loc.x * 8 + x];
    }
    td_s_tmp[tid] = rowSum;
    memoryBarrierShared();
    barrier();

    float colSum = 0.0;
    if (runPocs)
    {
        for (int y = 0; y < 8; ++y)
            colSum += td_s_tmp[y * 8 + loc.x] * TD_DCT8_BASIS[loc.y * 8 + y];
    }
    td_s_sent_dct[tid] = colSum;
    memoryBarrierShared();
    barrier();
}

for (int it = 0; it < pocsIters; ++it)
{
    float rowSum = 0.0;
    if (runPocs)
    {
        for (int x = 0; x < 8; ++x)
            rowSum += td_s_blend[loc.y * 8 + x] * TD_DCT8_BASIS[loc.x * 8 + x];
    }
    td_s_tmp[tid] = rowSum;
    memoryBarrierShared();
    barrier();

    float projCoeff = 0.0;
    if (runPocs)
    {
        float blendCoeff = 0.0;
        for (int y = 0; y < 8; ++y)
            blendCoeff += td_s_tmp[y * 8 + loc.x] * TD_DCT8_BASIS[loc.y * 8 + y];
        // Set 1: Quantization-cell coefficient projection (STRICT / CELL) with per-cell AQ/PQ step scale.
        projCoeff = td_project_coeff(td_s_sent_dct[tid], blendCoeff, blockStepDelta, strictMode);
    }
    td_s_blend[tid] = projCoeff;
    memoryBarrierShared();
    barrier();

    // Inverse DCT-II of projected residual (transpose of orthonormal basis).
    float invRow = 0.0;
    if (runPocs)
    {
        for (int u = 0; u < 8; ++u)
            invRow += td_s_blend[loc.y * 8 + u] * TD_DCT8_BASIS[u * 8 + loc.x];
    }
    td_s_tmp[tid] = invRow;
    memoryBarrierShared();
    barrier();

    if (runPocs)
    {
        float projRes = 0.0;
        for (int v = 0; v < 8; ++v)
            projRes += td_s_tmp[v * 8 + loc.x] * TD_DCT8_BASIS[v * 8 + loc.y];

        dVal = (pVal + projRes) - cVal;

        // Set 2: Pixel-domain valid code-range projection [0, u_peak_code].
        if (u_peak_code > 0.0 && dVal != 0.0)
        {
            float cl = clamp(cVal + dVal, 0.0, u_peak_code);
            dVal = cl - cVal;
        }
    }

    td_s_blend[tid] = runPocs ? ((cVal + dVal) - pVal) : 0.0;
    memoryBarrierShared();
    barrier();
}

if (blkBad || td_is_bad(dVal))
    imageStore(delta_out, p, vec4(0.0, 2.0, 0.0, 0.0));
else if (blkInvalidRef0)
{
    float bOut = isFacePx ? 0.0 : boundedDIn;
    imageStore(delta_out, p, vec4(bOut, (abs(bOut) > 0.0) ? 1.0 : 0.0, 0.0, 0.0));
}
else if (!runPocs || isFacePx)
    imageStore(delta_out, p, vec4(0.0));
else
    imageStore(delta_out, p, vec4(dVal, 0.0, 0.0, 0.0));
)GLSL";

	// ---- PASS 4 (Speedup 4): Fused Recompose + Layer-4 TdGuardPort + Apply in ONE Dispatch! ----
	// Dispatch: TD_CW x TD_CH workgroups of 16x16 (1 WG per cell).
	// Direct candOut fine-band blur (zero (cv + dv + og) - rv cancellation, exact twin of CPU outFullBands.H):
	//   ownGrain = recY - curClean;  newClean = curClean + delta;  candOut = newClean + ownGrain;
	//   inFullH = recY - G_fine(recY);  outFullH = candOut - G_fine(candOut);  ownGrainH = ownGrain - G_fine(ownGrain);
	//   addBack = cellAddBack * (inFullH - outFullH).
	// Uses 22x22 LDS halo (TD_RAD_FINE = 3, 12,088 B shmem — reuses halo buffers for tree reduction!).
	// Eliminates inOwnGrainTex_, candOutScratch, guardFineH/V textures and 4 dispatches completely!
	// Mode::Shadow skips imageStore(out_y, ...) completely (caller retains bit-exact receivedY).
	extern const char* const kPass4FusedApplyGuardHeader = R"GLSL(
shared float td_sh_d[((16 + 2 * TD_RAD_FINE) * (16 + 2 * TD_RAD_FINE) > 512) ? ((16 + 2 * TD_RAD_FINE) * (16 + 2 * TD_RAD_FINE)) : 512];
shared float td_sh_dh[(16 + 2 * TD_RAD_FINE) * 17];
shared uint td_sh_gbits[256];
shared float td_sh_gout[3];
#if !TD_SAME_CLEAN_REC
shared float td_sh_g[((16 + 2 * TD_RAD_FINE) * (16 + 2 * TD_RAD_FINE) > 512) ? ((16 + 2 * TD_RAD_FINE) * (16 + 2 * TD_RAD_FINE)) : 512];
shared float td_sh_gh[(16 + 2 * TD_RAD_FINE) * 17];
#endif
)GLSL";

	// Split into Part1 + Part2 to stay well below MSVC's 16,380-byte raw string literal limit (C2026).
	extern const char* const kPass4FusedApplyGuardPart1 = R"GLSL(
ivec2 cell = ivec2(gl_WorkGroupID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;

int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
bool validRect = (ax1 > ax0) && (ay1 > ay0);
int xMin = ax0;
int xMax = max(ax0, ax1 - 1);
int yMin = ay0;
int yMax = max(ay0, ay1 - 1);
bool hasCleanSplit = (u_has_clean_split > 0.5);
bool sameCleanRec = (u_same_clean_rec > 0.5);
bool shadowMode = (u_shadow_mode > 0.5);
bool deferSmoothGuard = (u_smooth_guard > 0.5);
// Workgroup-uniform Pass-1 face/non-rigid mask flag from cell_focus.w, Pass-4 full-bokeh Layer-4 skip bit 64,
// and PROD-9.1 non-finite cell isolation bits (32 | 128).
vec4 p4Focus = texelFetch(cell_focus, cell, 0);
int p4FocusBits = int(round(p4Focus.x));
bool cellIsFace = (p4Focus.w > 0.5);
bool cellNonFinGuard = ((p4FocusBits & (32 | 128)) != 0) || (texelFetch(cell_diag_flags, cell, 0).y > 0.5);
bool cellBokehSkipGuard = (u_skip_fine_in_bokeh > 0.5) && ((p4FocusBits & 64) != 0);

// Pass 3A Phase A + Speedup #4 (BLOCKER-C FXC cs_5_0 X3663 safe!):
// ONLY pure-uniform `cellOutside` (gl_WorkGroupID + cbuffer only, ZERO barriers!) returns early.
// Texel-dependent `cellFastSkip = cellIsFace || cellZeroWeight` skips the 22x22 halo load + H/V G_fine blur
// while keeping every GroupMemoryBarrierWithGroupSync() strictly unconditional!
bool cellFastSkip = false;
#if defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
{
    int cBaseX = cell.x * TD_CELL_PX;
    int cBaseY = cell.y * TD_CELL_PX;
    bool cellOutside = !validRect || (cBaseX + TD_CELL_PX <= ax0) || (cBaseX >= ax1) ||
                       (cBaseY + TD_CELL_PX <= ay0) || (cBaseY >= ay1);
    if (cellOutside)
    {
        int subT = (TD_CELL_PX + 15) / 16;
        for (int sy = 0; sy < subT; ++sy)
        {
            for (int sx = 0; sx < subT; ++sx)
            {
                int lcx = sx * 16 + lx;
                int lcy = sy * 16 + ly;
                ivec2 ep = ivec2(cBaseX + lcx, cBaseY + lcy);
                if (lcx < TD_CELL_PX && lcy < TD_CELL_PX && ep.x < TD_W && ep.y < TD_H)
                {
                    float rRaw = texelFetch(rec_y, ep, 0).x;
#if TD_SAME_CLEAN_REC
                    float cRaw = rRaw;
#else
                    float cRaw = texelFetch(cur_clean, ep, 0).x;
#endif
                    float rV = td_is_bad(rRaw) ? 0.0 : rRaw;
                    float cV = td_is_bad(cRaw) ? 0.0 : cRaw;
#if !defined(TD_P4_WRITE_OUT_CLEAN) || TD_P4_WRITE_OUT_CLEAN
                    imageStore(out_clean, ep, vec4(cV, 0.0, 0.0, 0.0));
#endif
#if !defined(TD_P4_WRITE_CARRY_CLEAN) || TD_P4_WRITE_CARRY_CLEAN
                    imageStore(carry_clean, ep, vec4(cV, 0.0, 0.0, 0.0));
#endif
                    if (!shadowMode)
                        imageStore(out_y, ep, vec4(rV, 0.0, 0.0, 0.0));
                }
            }
        }
        if (tid == 0)
            imageStore(guard_cell, cell, vec4(0.0));
        return;
    }
#if defined(TD_P4_HAS_TD_MAPS) && TD_P4_HAS_TD_MAPS
    bool cellZeroWeight = (texelFetch(td_maps_in, cell, 0).x < 0.5);
#else
    bool cellZeroWeight = false;
#endif
    cellFastSkip = cellIsFace || cellNonFinGuard || cellZeroWeight;
}
#endif

int tileDim = 16 + 2 * TD_RAD_FINE;
int tileN = tileDim * tileDim;
int hN = tileDim * 16;
int subTiles = (TD_CELL_PX + 15) / 16;

float sumOgE = 0.0;
float sumOgFineE = 0.0;
float sumInFineE = 0.0;
float sumOutFineE = 0.0;
float sumInOutFineE = 0.0;
float sumInCovOwn = 0.0;
float sumOutCovOwn = 0.0;
float sumCovGd = 0.0;
float sumVarD = 0.0;
float sumCnt = 0.0;
uint pxBits = 0u; // bit 2 (4u) = non-finite input pixel closed; bit 3 (8u) = TransformUnknownBound engaged

// Cached per-pixel values for canonical TD_CELL_PX <= 16 (subTiles == 1, single iteration!).
float regRecY = 0.0;
float regCandOut = 0.0;
float regFineDiff = 0.0;
float regDelta = 0.0;
bool regInCellPx = false;
bool regInActive = false;
ivec2 regP = ivec2(0);

for (int subY = 0; subY < subTiles; ++subY)
{
    for (int subX = 0; subX < subTiles; ++subX)
    {
        int baseX = cell.x * TD_CELL_PX + subX * 16;
        int baseY = cell.y * TD_CELL_PX + subY * 16;
        ivec2 p = ivec2(baseX + lx, baseY + ly);

        // Step 1: Coalesced core load into registers + 228-pixel border halo load into LDS.
        // Algebraic linearity: inFullH = curH (from Pass 1 cur_bands) + (og - G_fine(og)), outFullH = inFullH + (effDv - G_fine(effDv)).
        // Eliminates td_sh_r / td_sh_rh (-3.5 KB LDS -> 100% Ampere occupancy) and cuts G_fine blurs 3->2 (!sameCleanRec) / 2->1 (sameCleanRec)!
        float myRawRv = 0.0;
        float myRawCv = 0.0;
        vec2 myRawDTex = vec2(0.0);
        if (!cellFastSkip)
        {
            // Core 16x16 pixel owned by thread (lx, ly): keep raw values in VGPRs, write effDv (& og) to LDS.
            {
                int sx = validRect ? clamp(p.x, xMin, xMax) : clamp(p.x, 0, TD_W - 1);
                int sy = validRect ? clamp(p.y, yMin, yMax) : clamp(p.y, 0, TD_H - 1);
                ivec2 sp = ivec2(sx, sy);
                myRawRv = texelFetch(rec_y, sp, 0).x;
                myRawCv = sameCleanRec ? myRawRv : texelFetch(cur_clean, sp, 0).x;
                myRawDTex = texelFetch(delta_tex, sp, 0).xy;
                bool badAny = td_is_bad(myRawRv) || td_is_bad(myRawCv) || td_is_bad(myRawDTex.x);
                float rv = td_is_bad(myRawRv) ? 0.0 : myRawRv;
                float cv = td_is_bad(myRawCv) ? 0.0 : myRawCv;
                float effDv = badAny ? 0.0 : myRawDTex.x;
                int cIdx = (ly + TD_RAD_FINE) * tileDim + (lx + TD_RAD_FINE);
                td_sh_d[cIdx] = effDv;
#if !TD_SAME_CLEAN_REC
                td_sh_g[cIdx] = rv - cv;
#endif
            }

            // Border halo pixels (228 pixels for TD_RAD_FINE=3 -> at most 1 fetch per thread!).
            int rF = TD_RAD_FINE;
            int topN = rF * tileDim;
            int botN = 2 * topN;
            int sideN = 16 * rF;
            int haloN = botN + 2 * sideN;
            for (int idx = tid; idx < haloN; idx += 256)
            {
                int tx, ty;
                if (idx < topN)
                {
                    ty = idx / tileDim;
                    tx = idx - ty * tileDim;
                }
                else if (idx < botN)
                {
                    int q = idx - topN;
                    int ry = q / tileDim;
                    ty = rF + 16 + ry;
                    tx = q - ry * tileDim;
                }
                else if (idx < botN + sideN)
                {
                    int q = idx - botN;
                    int ry = q / rF;
                    ty = rF + ry;
                    tx = q - ry * rF;
                }
                else
                {
                    int q = idx - botN - sideN;
                    int ry = q / rF;
                    ty = rF + ry;
                    tx = rF + 16 + (q - ry * rF);
                }
                int gx = baseX - rF + tx;
                int gy = baseY - rF + ty;
                int sx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_W - 1);
                int sy = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_H - 1);
                ivec2 sp = ivec2(sx, sy);
                float rawRv = texelFetch(rec_y, sp, 0).x;
                float rawCv = sameCleanRec ? rawRv : texelFetch(cur_clean, sp, 0).x;
                float rawDv = texelFetch(delta_tex, sp, 0).x;
                bool badAny = td_is_bad(rawRv) || td_is_bad(rawCv) || td_is_bad(rawDv);
                float rv = td_is_bad(rawRv) ? 0.0 : rawRv;
                float cv = td_is_bad(rawCv) ? 0.0 : rawCv;
                float effDv = badAny ? 0.0 : rawDv;
                int sIdx = ty * tileDim + tx;
                td_sh_d[sIdx] = effDv;
#if !TD_SAME_CLEAN_REC
                td_sh_g[sIdx] = rv - cv;
#endif
            }
        }
        memoryBarrierShared();
        barrier();

        // Step 2: Symmetric separable horizontal G_fine across 22x16 strip in LDS (stride 17 -> zero bank conflicts!).
        if (!cellFastSkip)
        {
            for (int idx = tid; idx < hN; idx += 256)
            {
                int ty = idx / 16;
                int tx = idx - ty * 16;
                int rowBase = ty * tileDim + (tx + TD_RAD_FINE);
                float w0 = TD_TAP_FINE[TD_RAD_FINE];
                float ad = w0 * td_sh_d[rowBase];
#if !TD_SAME_CLEAN_REC
                float ag = w0 * td_sh_g[rowBase];
#endif
                for (int k = 1; k <= TD_RAD_FINE; ++k)
                {
                    float w = TD_TAP_FINE[TD_RAD_FINE + k];
                    ad += w * (td_sh_d[rowBase - k] + td_sh_d[rowBase + k]);
#if !TD_SAME_CLEAN_REC
                    ag += w * (td_sh_g[rowBase - k] + td_sh_g[rowBase + k]);
#endif
                }
                int hOut = ty * 17 + tx;
                td_sh_dh[hOut] = ad;
#if !TD_SAME_CLEAN_REC
                td_sh_gh[hOut] = ag;
#endif
            }
        }
        memoryBarrierShared();
        barrier();

        float regGdFine = 0.0;
        float regGgFine = 0.0;
        float regGdTop = 0.0;
        float regGgTop = 0.0;
        if (!cellFastSkip)
        {
            int cyBase = ly + TD_RAD_FINE;
            int hCenter = cyBase * 17 + lx;
            float w0 = TD_TAP_FINE[TD_RAD_FINE];
            regGdFine = w0 * td_sh_dh[hCenter];
#if !TD_SAME_CLEAN_REC
            regGgFine = w0 * td_sh_gh[hCenter];
#endif
            for (int k = 1; k <= TD_RAD_FINE; ++k)
            {
                float w = TD_TAP_FINE[TD_RAD_FINE + k];
                int hM = (cyBase - k) * 17 + lx;
                int hP = (cyBase + k) * 17 + lx;
                regGdFine += w * (td_sh_dh[hM] + td_sh_dh[hP]);
#if !TD_SAME_CLEAN_REC
                regGgFine += w * (td_sh_gh[hM] + td_sh_gh[hP]);
#endif
            }
        }
#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
        barrier();
        if (!cellFastSkip)
        {
            for (int idx = tid; idx < hN; idx += 256)
            {
                int ty = idx / 16;
                int tx = idx - ty * 16;
                int rowBase = ty * tileDim + (tx + TD_RAD_FINE);
                float wt0 = TD_TAP_TOP[TD_RAD_TOP];
                float adT = wt0 * td_sh_d[rowBase];
#if !TD_SAME_CLEAN_REC
                float agT = wt0 * td_sh_g[rowBase];
#endif
                for (int k = 1; k <= TD_RAD_TOP; ++k)
                {
                    float wt = TD_TAP_TOP[TD_RAD_TOP + k];
                    adT += wt * (td_sh_d[rowBase - k] + td_sh_d[rowBase + k]);
#if !TD_SAME_CLEAN_REC
                    agT += wt * (td_sh_g[rowBase - k] + td_sh_g[rowBase + k]);
#endif
                }
                int hOutT = ty * 17 + tx;
                td_sh_dh[hOutT] = adT;
#if !TD_SAME_CLEAN_REC
                td_sh_gh[hOutT] = agT;
#endif
            }
        }
        memoryBarrierShared();
        barrier();
        if (!cellFastSkip)
        {
            int cyBase = ly + TD_RAD_FINE;
            int hCenter = cyBase * 17 + lx;
            float wt0 = TD_TAP_TOP[TD_RAD_TOP];
            regGdTop = wt0 * td_sh_dh[hCenter];
#if !TD_SAME_CLEAN_REC
            regGgTop = wt0 * td_sh_gh[hCenter];
#endif
            for (int k = 1; k <= TD_RAD_TOP; ++k)
            {
                float wt = TD_TAP_TOP[TD_RAD_TOP + k];
                int hM = (cyBase - k) * 17 + lx;
                int hP = (cyBase + k) * 17 + lx;
                regGdTop += wt * (td_sh_dh[hM] + td_sh_dh[hP]);
#if !TD_SAME_CLEAN_REC
                regGgTop += wt * (td_sh_gh[hM] + td_sh_gh[hP]);
#endif
            }
        }
#endif

        int localCellX = subX * 16 + lx;
        int localCellY = subY * 16 + ly;
        bool inCell = (localCellX < TD_CELL_PX) && (localCellY < TD_CELL_PX) && (p.x < TD_W) && (p.y < TD_H);
        bool inAct = inCell && validRect && (p.x >= ax0) && (p.x < ax1) && (p.y >= ay0) && (p.y < ay1);

)GLSL";

	extern const char* const kPass4FusedApplyGuardPart2 = R"GLSL(
        if (inCell && cellFastSkip)
        {
            float rawRec = texelFetch(rec_y, p, 0).x;
#if TD_SAME_CLEAN_REC
            float rawClean = rawRec;
#else
            float rawClean = texelFetch(cur_clean, p, 0).x;
#endif
            bool badRecOrClean = td_is_bad(rawRec) || td_is_bad(rawClean);
            float recV = td_is_bad(rawRec) ? 0.0 : rawRec;
            float cleanV = td_is_bad(rawClean) ? 0.0 : rawClean;
            if (inAct)
            {
                if (badRecOrClean)
                    pxBits |= 4u;
                float og = recV - cleanV;
                sumOgE += og * og;
                sumCnt += 1.0;
            }
#if !defined(TD_P4_WRITE_OUT_CLEAN) || TD_P4_WRITE_OUT_CLEAN
            imageStore(out_clean, p, vec4(cleanV, 0.0, 0.0, 0.0));
#endif
#if !defined(TD_P4_WRITE_CARRY_CLEAN) || TD_P4_WRITE_CARRY_CLEAN
            imageStore(carry_clean, p, vec4(cleanV, 0.0, 0.0, 0.0));
#endif
#if TD_SAME_CLEAN_REC
            if (deferSmoothGuard && !shadowMode)
#else
            if (deferSmoothGuard && !shadowMode && subTiles > 1)
#endif
            {
                imageStore(out_y, p, vec4(recV, 0.0, 0.0, 0.0));
            }
            else if (subTiles == 1)
            {
                regRecY = recV;
                regCandOut = recV;
                regFineDiff = 0.0;
                regDelta = 0.0;
                regInCellPx = true;
                regInActive = false;
                regP = p;
            }
            else if (!shadowMode)
            {
                imageStore(out_y, p, vec4(recV, 0.0, 0.0, 0.0));
            }
        }
        else if (inCell)
        {
            float rawRec = inAct ? myRawRv : texelFetch(rec_y, p, 0).x;
#if TD_SAME_CLEAN_REC
            float rawClean = rawRec;
#else
            float rawClean = inAct ? myRawCv : texelFetch(cur_clean, p, 0).x;
#endif
            bool badRecOrClean = td_is_bad(rawRec) || td_is_bad(rawClean);
            if (badRecOrClean)
                pxBits |= 4u;
            float recV = td_is_bad(rawRec) ? 0.0 : rawRec;
            float cleanV = td_is_bad(rawClean) ? 0.0 : rawClean;
            if (!inAct || cellIsFace || cellNonFinGuard)
            {
                // Bars, Pass-1 face-masked, and PROD-9.1 non-finite cells: bit-exact copy (delta == 0).
#if !defined(TD_P4_WRITE_OUT_CLEAN) || TD_P4_WRITE_OUT_CLEAN
                imageStore(out_clean, p, vec4(cleanV, 0.0, 0.0, 0.0));
#endif
#if !defined(TD_P4_WRITE_CARRY_CLEAN) || TD_P4_WRITE_CARRY_CLEAN
                imageStore(carry_clean, p, vec4(cleanV, 0.0, 0.0, 0.0));
#endif
#if TD_SAME_CLEAN_REC
                if (deferSmoothGuard && !shadowMode)
#else
                if (deferSmoothGuard && !shadowMode && subTiles > 1)
#endif
                {
                    imageStore(out_y, p, vec4(recV, 0.0, 0.0, 0.0));
                }
                else if (subTiles == 1)
                {
                    regRecY = recV;
                    regCandOut = recV;
                    regFineDiff = 0.0;
                    regDelta = 0.0;
                    regInCellPx = true;
                    regInActive = false;
                    regP = p;
                }
                else if (!shadowMode)
                {
                    imageStore(out_y, p, vec4(recV, 0.0, 0.0, 0.0));
                }
            }
            else
            {
                // Step 3: Separable vertical G_fine from LDS + immediate grain-free out_clean & carry_clean store.
                int centerIdx = (ly + TD_RAD_FINE) * tileDim + (lx + TD_RAD_FINE);
                float effDvCenter = td_sh_d[centerIdx];
#if TD_SAME_CLEAN_REC
                float og = 0.0;
#else
                float og = td_sh_g[centerIdx];
#endif
                vec2 dTex = myRawDTex;
                int dFlags = int(round(dTex.y));
                bool badD = td_is_bad(dTex.x) || ((dFlags & 2) != 0);
                if (badD)
                    pxBits |= 4u;
                if ((dFlags & 1) != 0)
                    pxBits |= 8u;
                float dRaw = (badRecOrClean || badD) ? 0.0 : dTex.x;
                float newClean = cleanV + dRaw;
                float carryCleanVal = (u_fade_keep < 1.0)
                    ? (u_fade_keep * newClean + (1.0 - u_fade_keep) * cleanV)
                    : newClean;

                // Write strictly grain-free out_clean & carry_clean NOW (BLOCKER-2: NEVER receives Layer-4 add-back!).
#if !defined(TD_P4_WRITE_OUT_CLEAN) || TD_P4_WRITE_OUT_CLEAN
                imageStore(out_clean, p, vec4(newClean, 0.0, 0.0, 0.0));
#endif
#if !defined(TD_P4_WRITE_CARRY_CLEAN) || TD_P4_WRITE_CARRY_CLEAN
                imageStore(carry_clean, p, vec4(carryCleanVal, 0.0, 0.0, 0.0));
#endif
                float gd = regGdFine;
                float gg = regGgFine;
#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
                float gdTopVal = regGdTop;
                float ggTopVal = regGgTop;
#else
                float gdTopVal = effDvCenter;
                float ggTopVal = og;
#endif

#if TD_COMPACT_BANDS
                float curH = td_unpack_band_mh(texelFetch(cur_bands_mh, p, 0).xy).y;
#else
                float curH = texelFetch(cur_bands, p, 0).z;
#endif
                float ogFineH = sameCleanRec ? 0.0 : (ggTopVal - gg);
                float inFullH = curH + ogFineH;
                float fineDelta = gdTopVal - gd;
                float outFullH = inFullH + fineDelta;

                sumOgE += og * og;
                if (hasCleanSplit)
                {
                    sumOgFineE += ogFineH * ogFineH;
                    sumInCovOwn += inFullH * ogFineH;
                    sumOutCovOwn += outFullH * ogFineH;
                    sumCovGd += og * dRaw;
                    sumVarD += dRaw * dRaw;
                }
                sumInFineE += inFullH * inFullH;
                sumOutFineE += outFullH * outFullH;
                sumInOutFineE += inFullH * outFullH;
                sumCnt += 1.0;

                float candOutVal = (badRecOrClean || badD || dRaw == 0.0) ? recV : (newClean + (recV - cleanV));
                float fineDiffVal = -fineDelta;
#if TD_SAME_CLEAN_REC
                if (deferSmoothGuard && !shadowMode)
#else
                if (deferSmoothGuard && !shadowMode && subTiles > 1)
#endif
                {
                    // Store (candOut, fineDiff) directly to RG32F scratch so Pass 4B needs ZERO G_fine re-blur!
                    imageStore(out_y, p, vec4(candOutVal, fineDiffVal, 0.0, 0.0));
                }
                else if (subTiles == 1)
                {
                    regRecY = recV;
                    regCandOut = candOutVal;
                    regFineDiff = fineDiffVal;
                    regDelta = dRaw;
                    regInCellPx = true;
                    regInActive = true;
                    regP = p;
                }
            }
        }
        memoryBarrierShared();
        barrier();
    }
}
// Step 4: 2-stage 16-way LDS reduction (zero td_sh_r/td_sh_rh needed!).
#if TD_SAME_CLEAN_REC
td_sh_d[tid]        = sumInFineE;
td_sh_d[256 + tid]  = sumOutFineE;
td_sh_dh[tid]       = sumCnt;
td_sh_gbits[tid]    = pxBits;
memoryBarrierShared();
barrier();

if (lx == 0)
{
    int ro = ly * 16;
    float s0 = 0.0, s1 = 0.0, s2 = 0.0;
    uint mb = 0u;
    for (int i = 0; i < 16; ++i)
    {
        s0 += td_sh_d[ro + i];
        s1 += td_sh_d[256 + ro + i];
        s2 += td_sh_dh[ro + i];
        mb |= td_sh_gbits[ro + i];
    }
    td_sh_d[ro] = s0;
    td_sh_d[256 + ro] = s1;
    td_sh_dh[ro] = s2;
    td_sh_gbits[ro] = mb;
}
memoryBarrierShared();
barrier();

// P-TD C6 phase 2: collect the phase-1 row sums, then reduce the in x out cross term (td_sh_g does not exist here).
float tot0In = 0.0;
float tot0Out = 0.0;
float tot0Cnt = 0.0;
uint tot0Bits = 0u;
if (tid == 0)
{
    for (int r = 0; r < 16; ++r)
    {
        int ro = r * 16;
        tot0In += td_sh_d[ro];
        tot0Out += td_sh_d[256 + ro];
        tot0Cnt += td_sh_dh[ro];
        tot0Bits |= td_sh_gbits[ro];
    }
}
memoryBarrierShared();
barrier();

td_sh_d[tid] = sumInOutFineE;
memoryBarrierShared();
barrier();

if (lx == 0)
{
    int ro = ly * 16;
    float sIO = 0.0;
    for (int i = 0; i < 16; ++i)
        sIO += td_sh_d[ro + i];
    td_sh_d[ro] = sIO;
}
memoryBarrierShared();
barrier();

// Step 5: Thread 0 evaluates Layer-4 TdGuardPort and writes guard_cell.
if (tid == 0)
{
    float totOgE = 0.0, totOgFineE = 0.0, totInFineE = tot0In, totOutFineE = tot0Out;
    float totCnt = tot0Cnt, totInCovOwn = 0.0, totOutCovOwn = 0.0;
    float totCovGd = 0.0, totVarD = 0.0;
    float totInOutFineE = 0.0;
    uint totBits = tot0Bits;
    for (int r = 0; r < 16; ++r)
        totInOutFineE += td_sh_d[r * 16];
#else
td_sh_d[tid]        = sumOgE;
td_sh_d[256 + tid]  = sumOgFineE;
td_sh_g[tid]        = sumInFineE;
td_sh_g[256 + tid]  = sumOutFineE;
td_sh_dh[tid]       = sumCnt;
td_sh_gh[tid]       = sumInCovOwn;
td_sh_gbits[tid]    = pxBits;
memoryBarrierShared();
barrier();
)GLSL";

	static const char* const kPass4FusedApplyGuardPart2Tail = R"GLSL(
if (lx == 0)
{
    int ro = ly * 16;
    float s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0, s4 = 0.0, s5 = 0.0;
    uint mb = 0u;
    for (int i = 0; i < 16; ++i)
    {
        s0 += td_sh_d[ro + i];
        s1 += td_sh_d[256 + ro + i];
        s2 += td_sh_g[ro + i];
        s3 += td_sh_g[256 + ro + i];
        s4 += td_sh_dh[ro + i];
        s5 += td_sh_gh[ro + i];
        mb |= td_sh_gbits[ro + i];
    }
    td_sh_d[ro] = s0;
    td_sh_d[256 + ro] = s1;
    td_sh_g[ro] = s2;
    td_sh_g[256 + ro] = s3;
    td_sh_dh[ro] = s4;
    td_sh_gh[ro] = s5;
    td_sh_gbits[ro] = mb;
}
memoryBarrierShared();
barrier();

float totOgE = 0.0, totOgFineE = 0.0, totInFineE = 0.0, totOutFineE = 0.0;
float totCnt = 0.0, totInCovOwn = 0.0, totOutCovOwn = 0.0;
float totCovGd = 0.0, totVarD = 0.0;
float totInOutFineE = 0.0;
uint totBits = 0u;
if (tid == 0)
{
    for (int r = 0; r < 16; ++r)
    {
        int ro = r * 16;
        totOgE += td_sh_d[ro];
        totOgFineE += td_sh_d[256 + ro];
        totInFineE += td_sh_g[ro];
        totOutFineE += td_sh_g[256 + ro];
        totCnt += td_sh_dh[ro];
        totInCovOwn += td_sh_gh[ro];
        totBits |= td_sh_gbits[ro];
    }
}
memoryBarrierShared();
barrier();

td_sh_d[tid]  = sumOutCovOwn;
td_sh_d[256 + tid] = sumInOutFineE;
td_sh_g[tid]  = sumCovGd;
td_sh_dh[tid] = sumVarD;
memoryBarrierShared();
barrier();

if (lx == 0)
{
    int ro = ly * 16;
    float s6 = 0.0, s7 = 0.0, s8 = 0.0;
    float s9 = 0.0;
    for (int i = 0; i < 16; ++i)
    {
        s6 += td_sh_d[ro + i];
        s7 += td_sh_g[ro + i];
        s8 += td_sh_dh[ro + i];
        s9 += td_sh_d[256 + ro + i];
    }
    td_sh_d[ro] = s6;
    td_sh_d[256 + ro] = s9;
    td_sh_g[ro] = s7;
    td_sh_dh[ro] = s8;
}
memoryBarrierShared();
barrier();

)GLSL";

	static const char* const kPass4FusedApplyGuardPart3 = R"GLSL(
// Step 5: Thread 0 evaluates Layer-4 TdGuardPort and writes guard_cell.
if (tid == 0)
{
    for (int r = 0; r < 16; ++r)
    {
        int ro = r * 16;
        totInOutFineE += td_sh_d[256 + ro];
        totOutCovOwn += td_sh_d[ro];
        totCovGd += td_sh_g[ro];
        totVarD += td_sh_dh[ro];
    }
#endif

    float addBack = 0.0;
    float projScale = 0.0;
    int gFlags = int(totBits & 12u); // Preserve bit 2 (4 = non-finite) and bit 3 (8 = pixel bound engaged)

    if (!cellIsFace && !cellNonFinGuard && !cellBokehSkipGuard && totCnt > 0.5)
    {
        float rawGv = texelFetch(cell_prior, cell, 0).x;
        float cellRetGVar = (!td_is_bad(rawGv) && rawGv > 0.0) ? rawGv : 0.0;
        float invC = 1.0 / totCnt;

        // Pass 5 (Lever 3): Temporal-coherent ownGrain overshoot de-duplication (1:1 CPU parity).
        if (hasCleanSplit && totCovGd > 0.0 && totVarD > TD_NUM_FLOOR)
        {
            float meanVarG = totOgE * invC;
            float meanVarD = totVarD * invC;
            float meanCovGd = totCovGd * invC;
            if (meanVarG > 2.0 * TD_BASE_QUANT_VAR && meanVarD > TD_NUM_FLOOR)
            {
                float nEffH = max(1.0, totCnt / (6.283185307179586 * TD_SIGMA_H * TD_SIGMA_H));
                float rMin = min(0.5, sqrt(TD_HUBER_KNEE_SQ) / sqrt(nEffH));
                float corr = meanCovGd / sqrt(meanVarG * meanVarD);
                float tCoh = clamp((corr - rMin) / max(rMin, TD_NUM_FLOOR), 0.0, 1.0);
                float cohGate = tCoh * tCoh * (3.0 - 2.0 * tCoh);
                if (cohGate > 0.0)
                    projScale = clamp(meanCovGd / meanVarD, 0.0, 1.0) * cohGate;
            }
        }

        if (!hasCleanSplit || totOgE * invC > TD_NUM_FLOOR || cellRetGVar > TD_NUM_FLOOR)
        {
            float leakedFineE = cellRetGVar * TD_GAIN_FINE;
            float inFineMean = totInFineE * invC;
            float ogFineMean = totOgFineE * invC;
            float targetFineE = inFineMean;
            if (hasCleanSplit)
            {
                float targetStd = sqrt(max(0.0, ogFineMean)) + sqrt(max(0.0, leakedFineE));
                targetFineE = min(inFineMean, targetStd * targetStd);
            }

            float curOutFineE = totOutFineE * invC;
            if (hasCleanSplit && ogFineMean > TD_NUM_FLOOR && cellRetGVar > TD_NUM_FLOOR &&
                totInCovOwn > TD_NUM_FLOOR)
            {
                float covRatio = (totOutCovOwn > 0.0) ? (totOutCovOwn / totInCovOwn) : 0.0;
                float covImpliedOutE = targetFineE * covRatio * covRatio;
                if (projScale <= TD_NUM_FLOOR && covImpliedOutE < ogFineMean)
                    covImpliedOutE = ogFineMean;
                if (covImpliedOutE < curOutFineE)
                    curOutFineE = covImpliedOutE;
            }

            gFlags |= 2; // evaluated
            float vIn = totInFineE * invC;
            float vOut = totOutFineE * invC;
            float cIO = totInOutFineE * invC;
            if (td_is_bad(targetFineE) || td_is_bad(curOutFineE) || td_is_bad(vIn) || td_is_bad(vOut) || td_is_bad(cIO))
            {
                gFlags |= 1;
                gFlags |= 32; // P-TD C6/C7: fraction from non-finite statistics (not a dilation source)
                addBack = 1.0;
            }
            else if (targetFineE > TD_NUM_FLOOR)
            {
                bool unreach = false;
                addBack = td_guard_addback_quadrature(vIn, vOut, cIO, targetFineE, curOutFineE, unreach);
                if (addBack > 0.0)
                    gFlags |= 1;
                if (unreach)
                    gFlags |= 16; // P-TD C6: target unreachable, counted into guardUnreachableCells
            }
        }
    }

    imageStore(guard_cell, cell, vec4(addBack, float(gFlags), 0.0, 0.0));
    td_sh_gout[0] = addBack;
    td_sh_gout[1] = float(gFlags);
    td_sh_gout[2] = projScale;
}
memoryBarrierShared();
barrier();

// Step 6: Write final out_y (Mode::Shadow skips completely; TD_SAME_CLEAN_REC deferSmoothGuard already wrote in Part 1!).
#if TD_SAME_CLEAN_REC
if (shadowMode || deferSmoothGuard)
    return;
#else
if (shadowMode)
    return;
#endif

float cellAddBack = td_sh_gout[0];
int cellGFlags = int(round(td_sh_gout[1]));
float cellProjScale = td_sh_gout[2];
bool applyAddBack = (!cellIsFace) && ((cellGFlags & 1) != 0) && (cellAddBack > 0.0);

#if !TD_SAME_CLEAN_REC
if (deferSmoothGuard)
{
    if (subTiles == 1)
    {
        if (regInCellPx)
        {
            float outC = (regInActive && !cellIsFace) ? (regCandOut - cellProjScale * regDelta) : regRecY;
            float outF = (regInActive && !cellIsFace) ? regFineDiff : 0.0;
            imageStore(out_y, regP, vec4(outC, outF, 0.0, 0.0));
        }
    }
    return;
}
#endif

if (subTiles == 1)
{
    if (regInCellPx)
    {
        float outVal = regRecY;
        if (regInActive && !cellIsFace)
        {
            outVal = regCandOut - cellProjScale * regDelta;
            if (applyAddBack)
                outVal += cellAddBack * regFineDiff;
        }
        imageStore(out_y, regP, vec4(outVal, 0.0, 0.0, 0.0));
    }
}
#if TD_CELL_PX > 16
else
{
    // General TD_CELL_PX > 16 path (unconditional barriers inside workgroup-uniform loop for FXC cs_5_0 safety).
    for (int subY = 0; subY < subTiles; ++subY)
    {
        for (int subX = 0; subX < subTiles; ++subX)
        {
            int baseX = cell.x * TD_CELL_PX + subX * 16;
            int baseY = cell.y * TD_CELL_PX + subY * 16;
            ivec2 p = ivec2(baseX + lx, baseY + ly);

            for (int idx = tid; idx < tileN; idx += 256)
            {
                float dVal = 0.0;
                if (applyAddBack)
                {
                    int ty = idx / tileDim;
                    int tx = idx % tileDim;
                    int gx = baseX - TD_RAD_FINE + tx;
                    int gy = baseY - TD_RAD_FINE + ty;
                    int sx = validRect ? clamp(gx, xMin, xMax) : clamp(gx, 0, TD_W - 1);
                    int sy = validRect ? clamp(gy, yMin, yMax) : clamp(gy, 0, TD_H - 1);
                    ivec2 sp = ivec2(sx, sy);
                    float rawR = texelFetch(rec_y, sp, 0).x;
                    float rawC = sameCleanRec ? rawR : texelFetch(cur_clean, sp, 0).x;
                    float rawD = texelFetch(delta_tex, sp, 0).x;
                    bool badAny = td_is_bad(rawR) || td_is_bad(rawC) || td_is_bad(rawD);
                    dVal = badAny ? 0.0 : rawD;
                }
                td_sh_d[idx] = dVal;
            }
            memoryBarrierShared();
            barrier();

            for (int idx = tid; idx < hN; idx += 256)
            {
                int ty = idx / 16;
                int tx = idx - ty * 16;
                float ad = 0.0;
                if (applyAddBack)
                {
                    int rowBase = ty * tileDim + (tx + TD_RAD_FINE);
                    for (int k = -TD_RAD_FINE; k <= TD_RAD_FINE; ++k)
                    {
                        float w = TD_TAP_FINE[k + TD_RAD_FINE];
                        ad += w * td_sh_d[rowBase + k];
                    }
                }
                int hOut2 = ty * 17 + tx;
                td_sh_dh[hOut2] = ad;
            }
            memoryBarrierShared();
            barrier();

            float subGdFine = 0.0;
            if (applyAddBack)
            {
                int cyBase = ly + TD_RAD_FINE;
                for (int k = -TD_RAD_FINE; k <= TD_RAD_FINE; ++k)
                {
                    float w = TD_TAP_FINE[k + TD_RAD_FINE];
                    int hIdx = (cyBase + k) * 17 + lx;
                    subGdFine += w * td_sh_dh[hIdx];
                }
            }
#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
            barrier();
            for (int idx = tid; idx < hN; idx += 256)
            {
                int ty = idx / 16;
                int tx = idx - ty * 16;
                float adT = 0.0;
                if (applyAddBack)
                {
                    int rowBase = ty * tileDim + (tx + TD_RAD_FINE);
                    for (int k = -TD_RAD_TOP; k <= TD_RAD_TOP; ++k)
                    {
                        float wt = TD_TAP_TOP[k + TD_RAD_TOP];
                        adT += wt * td_sh_d[rowBase + k];
                    }
                }
                int hOutT = ty * 17 + tx;
                td_sh_dh[hOutT] = adT;
            }
            memoryBarrierShared();
            barrier();
            float subGdTop = 0.0;
            if (applyAddBack)
            {
                int cyBase = ly + TD_RAD_FINE;
                for (int k = -TD_RAD_TOP; k <= TD_RAD_TOP; ++k)
                {
                    float wt = TD_TAP_TOP[k + TD_RAD_TOP];
                    int hIdx = (cyBase + k) * 17 + lx;
                    subGdTop += wt * td_sh_dh[hIdx];
                }
            }
#endif
            int localCellX = subX * 16 + lx;
            int localCellY = subY * 16 + ly;
            bool inCell = (localCellX < TD_CELL_PX) && (localCellY < TD_CELL_PX) && (p.x < TD_W) && (p.y < TD_H);
            bool inAct = inCell && validRect && (p.x >= ax0) && (p.x < ax1) && (p.y >= ay0) && (p.y < ay1);
            if (inAct && !cellIsFace && !cellNonFinGuard && !cellFastSkip)
            {
                float rawR = texelFetch(rec_y, p, 0).x;
                float rawC = sameCleanRec ? rawR : texelFetch(cur_clean, p, 0).x;
                float rawD = texelFetch(delta_tex, p, 0).x;
                bool badPx = td_is_bad(rawR) || td_is_bad(rawC) || td_is_bad(rawD);
                float rv = td_is_bad(rawR) ? 0.0 : rawR;
                float cv = td_is_bad(rawC) ? 0.0 : rawC;
                float dv = badPx ? 0.0 : rawD;
                float outVal = (badPx || dv == 0.0) ? rv : (((cv + dv) + (rv - cv)) - cellProjScale * dv);
                if (applyAddBack)
                {
#if defined(TD_HAS_TOP_SIGMA) && TD_HAS_TOP_SIGMA
                    outVal += cellAddBack * (subGdFine - subGdTop);
#else
                    int cIdx2 = (ly + TD_RAD_FINE) * tileDim + (lx + TD_RAD_FINE);
                    outVal += cellAddBack * (subGdFine - td_sh_d[cIdx2]);
#endif
                }
                imageStore(out_y, p, vec4(outVal, 0.0, 0.0, 0.0));
            }
            memoryBarrierShared();
            barrier();
        }
    }
}
#endif
)GLSL";

	const std::string& CachedPass4FusedApplyGuardBody()
	{
		static const std::string cached =
			std::string(kPass4FusedApplyGuardPart1) + kPass4FusedApplyGuardPart2 + kPass4FusedApplyGuardPart2Tail + kPass4FusedApplyGuardPart3;
		return cached;
	}

	std::string BuildPass4FusedApplyGuardBody()
	{
		return CachedPass4FusedApplyGuardBody();
	}

	// ---- PASS 4B (Fable L-3 / OPT-2): Zero-Blur Spatially Bilinear Layer-4 Grain-Guard Apply ----
	// Dispatch: ceil(TD_W / 16) x ceil(TD_H / 16), group 16x16.
	// Consumes precomputed (candOut, fineDiff = inFullH - outFullH) from RG32F cand_fdiff (zero halo, zero G_fine re-blur!).
	extern const char* const kPass4SmoothGuardHeader = R"GLSL(
#if TD_CELL_PX == 16
shared float td_sg_gc[9];
shared float td_sg_face;
#endif
)GLSL";

	extern const char* const kPass4SmoothGuardApply = R"GLSL(
int wgX = int(gl_WorkGroupID.x);
int wgY = int(gl_WorkGroupID.y);
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;
ivec2 p = ivec2(wgX * 16 + lx, wgY * 16 + ly);

#if TD_CELL_PX == 16
int wgCx = min(TD_CW - 1, wgX);
int wgCy = min(TD_CH - 1, wgY);
if (tid < 9)
{
    int dx = (tid % 3) - 1;
    int dy = (tid / 3) - 1;
    int ncx = clamp(wgCx + dx, 0, TD_CW - 1);
    int ncy = clamp(wgCy + dy, 0, TD_CH - 1);
    td_sg_gc[tid] = max(0.0, texelFetch(guard_dil, ivec2(ncx, ncy), 0).x);
}
if (tid == 0)
{
    vec4 sgF = texelFetch(cell_focus, ivec2(wgCx, wgCy), 0);
    vec4 sgDf = texelFetch(cell_diag_flags, ivec2(wgCx, wgCy), 0);
    bool sgNf = (sgDf.y > 0.5) || ((int(round(sgDf.w)) & 4) != 0);
#if TD_FOCUS_MAP_BOKEH_GATE
    bool sgBokehSkip = ((int(round(sgF.x)) & 64) != 0);
#else
    bool sgBokehSkip = false;
#endif
    td_sg_face = ((sgF.w > 0.5) || ((int(round(sgF.x)) & (32 | 128)) != 0) || sgNf || sgBokehSkip) ? 1.0 : 0.0;
}
memoryBarrierShared();
barrier();
#endif

if (p.x >= TD_W || p.y >= TD_H)
    return;

vec2 cf = texelFetch(cand_fdiff, p, 0).xy;
float curOut = cf.x;

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
bool validRect = (ax1 > ax0) && (ay1 > ay0);
if (!validRect || p.x < ax0 || p.x >= ax1 || p.y < ay0 || p.y >= ay1)
{
    imageStore(out_y, p, vec4(curOut, 0.0, 0.0, 0.0));
    return;
}

#if TD_CELL_PX == 16
if (td_sg_face > 0.5)
{
    imageStore(out_y, p, vec4(curOut, 0.0, 0.0, 0.0));
    return;
}
#else
int cx = min(TD_CW - 1, p.x / TD_CELL_PX);
int cy = min(TD_CH - 1, p.y / TD_CELL_PX);
vec4 sgF = texelFetch(cell_focus, ivec2(cx, cy), 0);
vec4 sgDf = texelFetch(cell_diag_flags, ivec2(cx, cy), 0);
bool sgNf = (sgDf.y > 0.5) || ((int(round(sgDf.w)) & 4) != 0);
#if TD_FOCUS_MAP_BOKEH_GATE
bool sgBokehSkip = ((int(round(sgF.x)) & 64) != 0);
#else
bool sgBokehSkip = false;
#endif
if (sgF.w > 0.5 || ((int(round(sgF.x)) & (32 | 128)) != 0) || sgNf || sgBokehSkip)
{
    imageStore(out_y, p, vec4(curOut, 0.0, 0.0, 0.0));
    return;
}
#endif

float gx = (float(p.x) + 0.5) / float(TD_CELL_PX) - 0.5;
float gy = (float(p.y) + 0.5) / float(TD_CELL_PX) - 0.5;
int x0 = clamp(int(floor(gx)), 0, TD_CW - 1);
int y0 = clamp(int(floor(gy)), 0, TD_CH - 1);
int x1 = min(TD_CW - 1, x0 + 1);
int y1 = min(TD_CH - 1, y0 + 1);
float tx = clamp(gx - float(x0), 0.0, 1.0);
float ty = clamp(gy - float(y0), 0.0, 1.0);

#if TD_CELL_PX == 16
float f00 = td_sg_gc[(y0 - wgCy + 1) * 3 + (x0 - wgCx + 1)];
float f10 = td_sg_gc[(y0 - wgCy + 1) * 3 + (x1 - wgCx + 1)];
float f01 = td_sg_gc[(y1 - wgCy + 1) * 3 + (x0 - wgCx + 1)];
float f11 = td_sg_gc[(y1 - wgCy + 1) * 3 + (x1 - wgCx + 1)];
#else
float f00 = max(0.0, texelFetch(guard_dil, ivec2(x0, y0), 0).x);
float f10 = max(0.0, texelFetch(guard_dil, ivec2(x1, y0), 0).x);
float f01 = max(0.0, texelFetch(guard_dil, ivec2(x0, y1), 0).x);
float f11 = max(0.0, texelFetch(guard_dil, ivec2(x1, y1), 0).x);
#endif
float top = f00 + (f10 - f00) * tx;
float bot = f01 + (f11 - f01) * tx;
float frac = top + (bot - top) * ty;

if (frac > 0.0)
    curOut += frac * cf.y;
imageStore(out_y, p, vec4(curOut, 0.0, 0.0, 0.0));
)GLSL";

	// ---- PASS 4C (P-TD C7; owner 12-05): 3x3 max-dilation of the guard add-back fractions, one thread per cell ----
	// Dispatch: GroupsFor(TD_CW, 8) x GroupsFor(TD_CH, 8), group 8x8, no LDS. Mirrors DilateCellFractions3x3: sources are
	// violated cells (flag 1) whose fraction is finite and did not come from non-finite statistics (flag 32).
	extern const char* const kPass4DilateGuard = R"GLSL(
ivec2 c = ivec2(gl_WorkGroupID.xy) * 8 + ivec2(gl_LocalInvocationID.xy);
if (c.x >= TD_CW || c.y >= TD_CH)
    return;
float m = 0.0;
for (int dy = -1; dy <= 1; ++dy)
{
    for (int dx = -1; dx <= 1; ++dx)
    {
        ivec2 n = clamp(c + ivec2(dx, dy), ivec2(0), ivec2(TD_CW - 1, TD_CH - 1));
        vec4 g = texelFetch(guard_cell, n, 0);
        int fl = int(round(g.y));
        if ((fl & 1) != 0 && (fl & 32) == 0 && !td_is_bad(g.x))
            m = max(m, max(0.0, g.x));
    }
}
imageStore(guard_dil, c, vec4(m, 0.0, 0.0, 0.0));
)GLSL";

	// ---- PASS 4-LM (Pass 4 / Owner Option 4 realTimeLmOnly): Ultra-Light Apply Without Layer-4 G_fine Blur ----
	// Dispatch: TD_CW x TD_CH workgroups of 16x16 threads (1 KB LDS, zero 22x22 halo, zero G_fine blur!).
	// Because realTimeLmOnly leaves H-band untouched, Layer-4 TdGuardPort is skipped completely while preserving
	// exact non-finite / pixel-bound telemetry bits in guard_cell and exact out_clean / carry_clean / out_y parity!
	extern const char* const kPass4ApplyLmOnlyHeader = R"GLSL(
shared uint td_lm_bits[256];
)GLSL";

	extern const char* const kPass4ApplyLmOnly = R"GLSL(
ivec2 cell = ivec2(gl_WorkGroupID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;

int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
bool validRect = (ax1 > ax0) && (ay1 > ay0);
bool shadowMode = (u_shadow_mode > 0.5);
vec4 lmF = texelFetch(cell_focus, cell, 0);
bool cellIsFace = (lmF.w > 0.5);
bool cellNonFinGuard = ((int(round(lmF.x)) & (32 | 128)) != 0) || (texelFetch(cell_diag_flags, cell, 0).y > 0.5);

uint pxBits = 0u;
int subTiles = (TD_CELL_PX + 15) / 16;
for (int subY = 0; subY < subTiles; ++subY)
{
    for (int subX = 0; subX < subTiles; ++subX)
    {
        int localX = subX * 16 + lx;
        int localY = subY * 16 + ly;
        ivec2 p = ivec2(cell.x * TD_CELL_PX + localX, cell.y * TD_CELL_PX + localY);
        if (localX >= TD_CELL_PX || localY >= TD_CELL_PX || p.x >= TD_W || p.y >= TD_H)
            continue;
        bool inAct = validRect && (p.x >= ax0) && (p.x < ax1) && (p.y >= ay0) && (p.y < ay1);
        float rawRec = texelFetch(rec_y, p, 0).x;
#if TD_SAME_CLEAN_REC
        float rawClean = rawRec;
#else
        float rawClean = texelFetch(cur_clean, p, 0).x;
#endif
        bool badRecOrClean = td_is_bad(rawRec) || td_is_bad(rawClean);
        float recV = td_is_bad(rawRec) ? 0.0 : rawRec;
        float cleanV = td_is_bad(rawClean) ? 0.0 : rawClean;
        if (!inAct || cellIsFace || cellNonFinGuard)
        {
            if (inAct && badRecOrClean)
                pxBits |= 4u;
#if !defined(TD_P4_WRITE_OUT_CLEAN) || TD_P4_WRITE_OUT_CLEAN
            imageStore(out_clean, p, vec4(cleanV, 0.0, 0.0, 0.0));
#endif
#if !defined(TD_P4_WRITE_CARRY_CLEAN) || TD_P4_WRITE_CARRY_CLEAN
            imageStore(carry_clean, p, vec4(cleanV, 0.0, 0.0, 0.0));
#endif
            if (!shadowMode)
                imageStore(out_y, p, vec4(recV, 0.0, 0.0, 0.0));
        }
        else
        {
            if (badRecOrClean)
                pxBits |= 4u;
            vec2 dTex = texelFetch(delta_in, p, 0).xy;
            int dFlags = int(round(dTex.y));
            bool badD = td_is_bad(dTex.x) || ((dFlags & 2) != 0);
            if (badD)
                pxBits |= 4u;
            if ((dFlags & 1) != 0)
                pxBits |= 8u;
            float dRaw = (badRecOrClean || badD) ? 0.0 : dTex.x;
            float newClean = cleanV + dRaw;
            float carryCleanVal = (u_fade_keep < 1.0)
                ? (u_fade_keep * newClean + (1.0 - u_fade_keep) * cleanV)
                : newClean;
#if !defined(TD_P4_WRITE_OUT_CLEAN) || TD_P4_WRITE_OUT_CLEAN
            imageStore(out_clean, p, vec4(newClean, 0.0, 0.0, 0.0));
#endif
#if !defined(TD_P4_WRITE_CARRY_CLEAN) || TD_P4_WRITE_CARRY_CLEAN
            imageStore(carry_clean, p, vec4(carryCleanVal, 0.0, 0.0, 0.0));
#endif
            if (!shadowMode)
            {
                float outVal = (badRecOrClean || badD || dRaw == 0.0) ? recV : (newClean + (recV - cleanV));
                imageStore(out_y, p, vec4(outVal, 0.0, 0.0, 0.0));
            }
        }
    }
}

td_lm_bits[tid] = pxBits;
memoryBarrierShared();
barrier();
if (lx == 0)
{
    int ro = ly * 16;
    uint mb = 0u;
    for (int i = 0; i < 16; ++i)
        mb |= td_lm_bits[ro + i];
    td_lm_bits[ro] = mb;
}
memoryBarrierShared();
barrier();
if (tid == 0)
{
    uint totBits = 0u;
    for (int r = 0; r < 16; ++r)
        totBits |= td_lm_bits[r * 16];
    imageStore(guard_cell, cell, vec4(0.0, float(totBits & 12u), 0.0, 0.0));
}
)GLSL";

	// ---- PASS 5 (Fable M-9 + HIGH-3): Compact 3-Texel (12-Float / 48-Byte) Live GPU Counter Summary Reduction ----
	// Dispatch: 1x1x1 workgroup of 16x16 threads (256 threads striding over cw*ch cells).
	// Output: counter_summary (3 x 1 RGBA32F):
	//   texel (0,0): [focusVetoes, nonFiniteCells, guardAddBacks, cellsLimited]
	//   texel (1,0): [singularCells, singleRefA2Cells, faceMaskedCells, borderBilinearPx]
	//   texel (2,0): [activeValidCells, 0, 0, residualSaturatedCells (td_maps F3 >= 65504, C21)]
	extern const char* const kPassCounterSummaryReduceHeader = R"GLSL(
shared vec4 td_csum0[256];
shared vec4 td_csum1[256];
shared vec4 td_csum2[256];
)GLSL";

	extern const char* const kPassCounterSummaryReduce = R"GLSL(
int tid = int(gl_LocalInvocationID.y) * 16 + int(gl_LocalInvocationID.x);
int totalCells = TD_CW * TD_CH;

vec4 a0 = vec4(0.0);
vec4 a1 = vec4(0.0);
vec4 a2 = vec4(0.0);
for (int idx = tid; idx < totalCells; idx += 256)
{
    int cx = idx % TD_CW;
    int cy = idx / TD_CW;
    ivec2 cell = ivec2(cx, cy);
    vec4 df = texelFetch(cell_diag_flags, cell, 0);
    vec2 gc = texelFetch(guard_cell, cell, 0).xy;
    vec2 wd = texelFetch(warp_diag, cell, 0).xy;
    float isFace = (texelFetch(cell_focus, cell, 0).w > 0.5) ? 1.0 : 0.0;
    vec4 tdMaps0 = texelFetch(td_maps, cell, 0);
    float isValid = (tdMaps0.x > 0.5) ? 1.0 : 0.0;
    float isResSat = (tdMaps0.w >= 65504.0 && tdMaps0.w < 1.0e30) ? 1.0 : 0.0;

    int gFlags = int(round(gc.y));
    int wMask = int(round(wd.y));
    bool nonFin = (df.y > 0.5) || ((wMask & (7 | 48)) != 0) || ((gFlags & 4) != 0);
    bool guardHit = ((gFlags & 1) != 0);
    bool limited = ((gFlags & 8) != 0);

    a0.x += (df.x > 0.5) ? 1.0 : 0.0;
    a0.y += nonFin ? 1.0 : 0.0;
    a0.z += guardHit ? 1.0 : 0.0;
    a0.w += limited ? 1.0 : 0.0;

    a1.x += (df.z > 0.5) ? 1.0 : 0.0;
    a1.y += ((int(round(df.w)) & 1) != 0) ? 1.0 : 0.0;
    a1.z += isFace;
    a1.w += max(0.0, wd.x);
    a2 += vec4(isValid, ((gFlags & 16) != 0) ? 1.0 : 0.0, 0.0, isResSat);
}

td_csum0[tid] = a0;
td_csum1[tid] = a1;
td_csum2[tid] = a2;
memoryBarrierShared();
barrier();
for (int s = 128; s > 0; s >>= 1)
{
    if (tid < s)
    {
        td_csum0[tid] += td_csum0[tid + s];
        td_csum1[tid] += td_csum1[tid + s];
        td_csum2[tid] += td_csum2[tid + s];
    }
    memoryBarrierShared();
    barrier();
}
if (tid == 0)
{
    imageStore(counter_summary, ivec2(0, 0), td_csum0[0]);
    imageStore(counter_summary, ivec2(1, 0), td_csum1[0]);
    imageStore(counter_summary, ivec2(2, 0), td_csum2[0]);
}
)GLSL";

	// ---- CHROMA GPU APPLY PASSES (TD-S4 GPU Twins: YUV sited upsample & unclipped RGB matrix) ----
	// diagFlags bitmask: bit 0 (1) = non-finite/overflow closed, bit 1 (2) = border-bilinear fallback.
	// Active rects & identity-grid switch passed via VpvGpu::Var float UBOs (zero recompiles on aspect changes).
	extern const char* const kPassChromaDeltaHeader = R"GLSL(
vec2 td_sample_coded_delta_sited(ivec2 dp, out int diagFlags)
{
    diagFlags = 0;
    int dax0 = int(round(u_dax0));
    int day0 = int(round(u_day0));
    int dax1 = int(round(u_dax1));
    int day1 = int(round(u_day1));
    if (dp.x < dax0 || dp.x >= dax1 || dp.y < day0 || dp.y >= day1)
        return vec2(0.0);

    if (u_all_zero_delta > 0.5)
        return vec2(0.0);

#if defined(TD_CHROMA_APPLY_HAS_VETO) && TD_CHROMA_APPLY_HAS_VETO
    bool vDefocLowOnly = false;
    if (u_has_face_mask > 0.5 || u_has_cell_prior > 0.5 || u_has_warp_diag > 0.5)
    {
        float vlx = (float(dp.x) + 0.5) * float(TD_DSUB_X) - 0.5 + u_dshift_x;
        float vly = (float(dp.y) + 0.5) * float(TD_DSUB_Y) - 0.5 + u_dshift_y;
        int vcx = clamp(max(0, int(floor(vlx))) / TD_CELL_PX, 0, TD_CW - 1);
        int vcy = clamp(max(0, int(floor(vly))) / TD_CELL_PX, 0, TD_CH - 1);
        ivec2 vcell = ivec2(vcx, vcy);
        if (u_has_face_mask > 0.5 && texelFetch(face_mask, vcell, 0).x > 0.5)
            return vec2(0.0);
        if (u_has_warp_diag > 0.5 && ((int(round(texelFetch(warp_diag, vcell, 0).y)) & (7 | 16 | 32)) != 0))
            return vec2(0.0);
        if (u_has_cell_prior > 0.5)
        {
            vec4 vPrior = texelFetch(cell_prior, vcell, 0);
            if (td_is_bad(vPrior.x) || (vPrior.x < 0.0) ||
                (u_cell_prior_has_cr_grain > 0.5 && (td_is_bad(vPrior.w) || (vPrior.w < 0.0))) ||
                (u_cell_prior_has_step_scale > 0.5 && (td_is_bad(vPrior.z) || !(vPrior.z > 0.0))))
                return vec2(0.0);
            int vBits = int(round(vPrior.y));
            bool vFocus = ((vBits & 1) != 0);
            bool vDefoc = ((vBits & 2) != 0);
            if (vFocus || (vDefoc && u_bokeh_mode < 0.5))
                return vec2(0.0);
            if (vDefoc && u_bokeh_mode >= 0.5)
                vDefocLowOnly = true;
        }
    }
#endif

    if (u_identity_grid > 0.5)
    {
        vec2 d = texelFetch(coded_delta, dp, 0).xy;
        if (td_is_bad(d.x)) { d.x = 0.0; diagFlags |= 1; }
        if (td_is_bad(d.y)) { d.y = 0.0; diagFlags |= 1; }
        return d;
    }

    int cax0 = int(round(u_cax0));
    int cay0 = int(round(u_cay0));
    int cax1 = int(round(u_cax1));
    int cay1 = int(round(u_cay1));
    int cAw = cax1 - cax0;
    int cAh = cay1 - cay0;
    if (cAw <= 0 || cAh <= 0)
        return vec2(0.0);

    float lx = (float(dp.x) + 0.5) * float(TD_DSUB_X) - 0.5 + u_dshift_x;
    float ly = (float(dp.y) + 0.5) * float(TD_DSUB_Y) - 0.5 + u_dshift_y;
    float cxLocal = (lx + 0.5 - u_cshift_x) / float(TD_CSUB_X) - 0.5 - float(cax0);
    float cyLocal = (ly + 0.5 - u_cshift_y) / float(TD_CSUB_Y) - 0.5 - float(cay0);

    vec2 outD = vec2(0.0);
    bool useCatmull = (cxLocal >= 1.0 && cyLocal >= 1.0 && cxLocal < float(cAw) - 2.0 && cyLocal < float(cAh) - 2.0);
#if defined(TD_CHROMA_APPLY_HAS_VETO) && TD_CHROMA_APPLY_HAS_VETO
    // CHR-MEDIUM-2 / MEDIUM-NEW-01: Under BokehMode::LowBandCellOnly & LowMidCellOnly, never let Catmull-Rom/bilinear
    // upsample taps pull M/H coded deltas from adjacent sharp cells 1-2 px across a bokeh boundary (1:1 CPU parity).
    if (vDefocLowOnly)
    {
        bool allDefoc = false;
        if (useCatmull)
        {
            allDefoc = true;
            ivec2 bi0 = ivec2(floor(vec2(cxLocal, cyLocal)));
            for (int j = 0; j < 4 && allDefoc; ++j)
            {
                for (int i = 0; i < 4; ++i)
                {
                    ivec2 gq = ivec2(cax0 + bi0.x - 1 + i, cay0 + bi0.y - 1 + j);
                    float tlx = (float(gq.x) + 0.5) * float(TD_CSUB_X) - 0.5 + u_cshift_x;
                    float tly = (float(gq.y) + 0.5) * float(TD_CSUB_Y) - 0.5 + u_cshift_y;
                    int tcx = clamp(max(0, int(floor(tlx))) / TD_CELL_PX, 0, TD_CW - 1);
                    int tcy = clamp(max(0, int(floor(tly))) / TD_CELL_PX, 0, TD_CH - 1);
                    int tBits = int(round(texelFetch(cell_prior, ivec2(tcx, tcy), 0).y));
                    if ((tBits & 2) == 0 || (tBits & 1) != 0)
                    {
                        allDefoc = false;
                        break;
                    }
                }
            }
        }
        if (!allDefoc)
        {
            vec2 cl = clamp(vec2(cxLocal, cyLocal), vec2(0.0), vec2(float(cAw - 1), float(cAh - 1)));
            ivec2 i0 = ivec2(floor(cl));
            ivec2 i1 = min(ivec2(cAw - 1, cAh - 1), i0 + ivec2(1));
            vec2 f = cl - vec2(i0);
            ivec2 pts[4];
            pts[0] = ivec2(cax0 + i0.x, cay0 + i0.y);
            pts[1] = ivec2(cax0 + i1.x, cay0 + i0.y);
            pts[2] = ivec2(cax0 + i0.x, cay0 + i1.y);
            pts[3] = ivec2(cax0 + i1.x, cay0 + i1.y);
            float bw[4];
            bw[0] = (1.0 - f.x) * (1.0 - f.y);
            bw[1] = f.x * (1.0 - f.y);
            bw[2] = (1.0 - f.x) * f.y;
            bw[3] = f.x * f.y;
            vec2 sumD = vec2(0.0);
            float sumW = 0.0;
            for (int t = 0; t < 4; ++t)
            {
                float tlx = (float(pts[t].x) + 0.5) * float(TD_CSUB_X) - 0.5 + u_cshift_x;
                float tly = (float(pts[t].y) + 0.5) * float(TD_CSUB_Y) - 0.5 + u_cshift_y;
                int tcx = clamp(max(0, int(floor(tlx))) / TD_CELL_PX, 0, TD_CW - 1);
                int tcy = clamp(max(0, int(floor(tly))) / TD_CELL_PX, 0, TD_CH - 1);
                int tBits = int(round(texelFetch(cell_prior, ivec2(tcx, tcy), 0).y));
                if ((tBits & 2) != 0 && (tBits & 1) == 0)
                {
                    sumD += bw[t] * texelFetch(coded_delta, pts[t], 0).xy;
                    sumW += bw[t];
                }
            }
            outD = (sumW > TD_NUM_FLOOR) ? (sumD / sumW) : vec2(0.0);
            if (td_is_bad(outD.x)) { outD.x = 0.0; diagFlags |= 1; }
            if (td_is_bad(outD.y)) { outD.y = 0.0; diagFlags |= 1; }
            return outD;
        }
    }
#endif
    if (useCatmull)
    {
        ivec2 i0 = ivec2(floor(vec2(cxLocal, cyLocal)));
        vec4 wx = td_cubic_weights(cxLocal - float(i0.x));
        vec4 wy = td_cubic_weights(cyLocal - float(i0.y));
        vec2 acc = vec2(0.0);
        for (int j = 0; j < 4; ++j)
        {
            vec2 row = vec2(0.0);
            for (int i = 0; i < 4; ++i)
            {
                ivec2 gq = ivec2(cax0 + i0.x - 1 + i, cay0 + i0.y - 1 + j);
                row += wx[i] * texelFetch(coded_delta, gq, 0).xy;
            }
            acc += wy[j] * row;
        }
        outD = acc;
    }
    else
    {
        diagFlags |= 2;
        vec2 cl = clamp(vec2(cxLocal, cyLocal), vec2(0.0), vec2(float(cAw - 1), float(cAh - 1)));
        ivec2 i0 = ivec2(floor(cl));
        ivec2 i1 = min(ivec2(cAw - 1, cAh - 1), i0 + ivec2(1));
        vec2 f = cl - vec2(i0);
        vec2 v00 = texelFetch(coded_delta, ivec2(cax0 + i0.x, cay0 + i0.y), 0).xy;
        vec2 v10 = texelFetch(coded_delta, ivec2(cax0 + i1.x, cay0 + i0.y), 0).xy;
        vec2 v01 = texelFetch(coded_delta, ivec2(cax0 + i0.x, cay0 + i1.y), 0).xy;
        vec2 v11 = texelFetch(coded_delta, ivec2(cax0 + i1.x, cay0 + i1.y), 0).xy;
        vec2 top = v00 + (v10 - v00) * f.x;
        vec2 bot = v01 + (v11 - v01) * f.x;
        outD = top * (1.0 - f.y) + bot * f.y;
    }

    if (td_is_bad(outD.x)) { outD.x = 0.0; diagFlags |= 1; }
    if (td_is_bad(outD.y)) { outD.y = 0.0; diagFlags |= 1; }
    return outD;
}
)GLSL";

	// Inputs: deliv_uv (dW x dH RG32F), coded_delta (cW x cH RG32F).
	// Outputs: out_uv (dW x dH RGBA32F: .xy = outCb/outCr, .z = diagFlags, .w = 0),
	//          out_delta (dW x dH RG32F: .xy = delivDeltaCb/delivDeltaCr).
	extern const char* const kPassChromaApplyYuv = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_DW || p.y >= TD_DH)
    return;

vec2 deliv = texelFetch(deliv_uv, p, 0).xy;
int diagFlags = 0;
vec2 delta = td_sample_coded_delta_sited(p, diagFlags);

float outCb = 0.0;
if (td_is_bad(deliv.x))
{
    outCb = 0.0;
    delta.x = 0.0;
    diagFlags |= 1;
}
else if (delta.x != 0.0)
{
    float cand = deliv.x + delta.x;
    if (td_is_bad(cand))
    {
        outCb = deliv.x;
        delta.x = 0.0;
        diagFlags |= 1;
    }
    else
    {
        outCb = cand;
    }
}
else
{
    outCb = deliv.x;
}

float outCr = 0.0;
if (td_is_bad(deliv.y))
{
    outCr = 0.0;
    delta.y = 0.0;
    diagFlags |= 1;
}
else if (delta.y != 0.0)
{
    float cand = deliv.y + delta.y;
    if (td_is_bad(cand))
    {
        outCr = deliv.y;
        delta.y = 0.0;
        diagFlags |= 1;
    }
    else
    {
        outCr = cand;
    }
}
else
{
    outCr = deliv.y;
}

imageStore(out_uv, p, vec4(outCb, outCr, float(diagFlags), 0.0));
#ifndef TD_CH_SKIP_DELIV_DELTA
imageStore(out_delta, p, vec4(delta, 0.0, 0.0));
#endif
)GLSL";

	// Inputs: deliv_rgb (dW x dH RGBA32F), coded_delta (cW x cH RG32F).
	// Outputs: out_rgb (dW x dH RGBA32F: .xyz = unclipped RGB preserving BTB/WTW, .w = diagFlags),
	//          out_delta (dW x dH RG32F).
	extern const char* const kPassChromaApplyRgb = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= TD_DW || p.y >= TD_DH)
    return;

vec3 rgb = texelFetch(deliv_rgb, p, 0).xyz;
int diagFlags = 0;
if (td_is_bad(rgb.x) || td_is_bad(rgb.y) || td_is_bad(rgb.z))
{
    vec3 safeRgb = vec3(
        td_is_bad(rgb.x) ? 0.0 : rgb.x,
        td_is_bad(rgb.y) ? 0.0 : rgb.y,
        td_is_bad(rgb.z) ? 0.0 : rgb.z);
    diagFlags |= 1;
    imageStore(out_rgb, p, vec4(safeRgb, float(diagFlags)));
#ifndef TD_CH_SKIP_DELIV_DELTA
    imageStore(out_delta, p, vec4(0.0));
#endif
    return;
}
vec2 delta = td_sample_coded_delta_sited(p, diagFlags);

if (delta.x == 0.0 && delta.y == 0.0)
{
    imageStore(out_rgb, p, vec4(rgb, float(diagFlags)));
#ifndef TD_CH_SKIP_DELIV_DELTA
    imageStore(out_delta, p, vec4(0.0));
#endif
    return;
}

if (td_is_bad(delta.x) || td_is_bad(delta.y) || td_is_bad(u_kr) || td_is_bad(u_kb) || td_is_bad(u_kg) || !(u_kg > TD_NUM_FLOOR))
{
    diagFlags |= 1;
    imageStore(out_rgb, p, vec4(rgb, float(diagFlags)));
#ifndef TD_CH_SKIP_DELIV_DELTA
    imageStore(out_delta, p, vec4(0.0));
#endif
    return;
}

float kR = 2.0 * (1.0 - u_kr);
float kB = 2.0 * (1.0 - u_kb);
float dR = kR * delta.y;
float dB = kB * delta.x;
float dG = -(u_kr * kR / u_kg) * delta.y - (u_kb * kB / u_kg) * delta.x;
vec3 nrgb = rgb + vec3(dR, dG, dB);

if (td_is_bad(nrgb.x) || td_is_bad(nrgb.y) || td_is_bad(nrgb.z))
{
    diagFlags |= 1;
    imageStore(out_rgb, p, vec4(rgb, float(diagFlags)));
#ifndef TD_CH_SKIP_DELIV_DELTA
    imageStore(out_delta, p, vec4(0.0));
#endif
    return;
}

imageStore(out_rgb, p, vec4(nrgb, float(diagFlags)));
#ifndef TD_CH_SKIP_DELIV_DELTA
imageStore(out_delta, p, vec4(delta, 0.0, 0.0));
#endif
)GLSL";

	// ---- TD-U1: GPU Cell-Grid Quality & Own-Error Evidence Reduction (AlignedSharpness + NonBlockPictureStep) ----
	// Dispatch: TD_CW x TD_CH workgroups of 16x16 (1 WG per 16x16 cell).
	// Output quality_cells (TD_CW x TD_CH RGBA32F):
	//   .x = E_cur (grain-corrected M+H energy of current cell)
	//   .y = E_prev_debiased (grain-corrected M+H/beta_HP energy of warped previous cell)
	//   .z = grid-free NonBlockPictureStep (plateau staircase jump + scale-invariant dead-zone deficit)
	//   .w = cell flags (bit0 = trusted & textured & !focusFlagged, bit1 = textured activity class, bit2 = nonFinite)
	extern const char* const kPassQualityEvidenceHeader = R"GLSL(
shared float td_qe_cur_m[256];
shared float td_qe_cur_h[256];
shared float td_qe_prv_m[256];
shared float td_qe_prv_h[256];
shared float td_qe_stair_sum[256];
shared float td_qe_stair_cnt[256];
shared float td_qe_px_cnt[256];
shared uint td_qe_bad[256];
)GLSL";

	extern const char* const kPassQualityEvidenceReduce = R"GLSL(
ivec2 cell = ivec2(gl_WorkGroupID.xy);
if (cell.x >= TD_CW || cell.y >= TD_CH)
    return;
int lx = int(gl_LocalInvocationID.x);
int ly = int(gl_LocalInvocationID.y);
int tid = ly * 16 + lx;

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
bool hasPrev = (u_has_prev_bands > 0.5);
float halfLsb = u_half_lsb;
float minBandJump = u_min_band_jump;
float maxBandJump = u_max_band_jump;

bool isOverlayCell = hasPrev && (int(round(texelFetch(motion_meta, cell, 0).x)) == 3);

float sCurM = 0.0, sCurH = 0.0, sPrvM = 0.0, sPrvH = 0.0;
float sStair = 0.0, sStairCnt = 0.0, sCnt = 0.0;
uint badFlag = 0u;

// UPG-HIGH-4: Stride across full TD_CELL_PX (never hardcoded 16x16!) for energy accumulation.
int cellX0 = cell.x * TD_CELL_PX;
int cellY0 = cell.y * TD_CELL_PX;
int cellX1 = min(ax1, cellX0 + TD_CELL_PX);
int cellY1 = min(ay1, cellY0 + TD_CELL_PX);
for (int dy = ly; dy < TD_CELL_PX; dy += 16)
{
    int py = cellY0 + dy;
    if (py < ay0 || py >= cellY1) continue;
    for (int dx = lx; dx < TD_CELL_PX; dx += 16)
    {
        int px = cellX0 + dx;
        if (px < ax0 || px >= cellX1) continue;
        ivec2 p = ivec2(px, py);
        vec4 cb = texelFetch(cur_bands, p, 0);
        float cv = texelFetch(cur_clean, p, 0).x;
        if (td_is_bad(cb.y) || td_is_bad(cb.z) || td_is_bad(cv))
        {
            badFlag = 1u;
            continue;
        }
        sCurM += cb.y * cb.y;
        sCurH += cb.z * cb.z;
        sCnt += 1.0;
        if (hasPrev)
        {
            vec4 pb = texelFetch(prev_bands, p, 0);
            if (!td_is_bad(pb.y) && !td_is_bad(pb.z))
            {
                sPrvM += pb.y * pb.y;
                sPrvH += pb.z * pb.z;
            }
            else
            {
                badFlag = 1u;
            }
        }
    }
}

// UPG-HIGH-4: Exact 1:1 mirror of CPU TdV2NonBlockStepEstimator monotonic 3-px-plateau per-row & per-column
// staircase check (excludes Overlay cells, 1-LSB native ramps, smooth gradients, upscaled frames, & single crisp edges!).
if (!isOverlayCell && lx == 0)
{
    for (int dy = ly; dy < TD_CELL_PX; dy += 16)
    {
        int py = cellY0 + dy;
        if (py < ay0 || py >= cellY1) continue;
        int posCnt = 0, negCnt = 0;
        float posSum = 0.0, posMin = maxBandJump, posMax = 0.0;
        float negSum = 0.0, negMin = maxBandJump, negMax = 0.0;
        for (int px = max(ax0, cellX0); px < cellX1; ++px)
        {
            if (px < ax0 + 3 || px + 2 >= ax1) continue;
            float vm3 = texelFetch(cur_clean, ivec2(px - 3, py), 0).x;
            float vm2 = texelFetch(cur_clean, ivec2(px - 2, py), 0).x;
            float vm1 = texelFetch(cur_clean, ivec2(px - 1, py), 0).x;
            float v0  = texelFetch(cur_clean, ivec2(px, py), 0).x;
            float vp1 = texelFetch(cur_clean, ivec2(px + 1, py), 0).x;
            float vp2 = texelFetch(cur_clean, ivec2(px + 2, py), 0).x;
            if (td_is_bad(vm3) || td_is_bad(vm2) || td_is_bad(vm1) || td_is_bad(v0) || td_is_bad(vp1) || td_is_bad(vp2))
                continue;
            if (!(abs(vm1 - vm2) <= halfLsb && abs(vm2 - vm3) <= halfLsb)) continue;
            float sj = 0.0;
            bool ok = false;
            if (abs(vp1 - v0) <= halfLsb && abs(vp2 - vp1) <= halfLsb) { sj = v0 - vm1; ok = true; }
            else if (px + 3 < ax1)
            {
                float vp3 = texelFetch(cur_clean, ivec2(px + 3, py), 0).x;
                if (!td_is_bad(vp3) && ((v0 - vm1) * (vp1 - v0) >= 0.0) &&
                    abs(vp2 - vp1) <= halfLsb && abs(vp3 - vp2) <= halfLsb)
                {
                    sj = vp1 - vm1; ok = true;
                }
            }
            if (!ok) continue;
            float aj = abs(sj);
            if (aj > minBandJump && aj <= maxBandJump)
            {
                if (sj > 0.0) { posCnt += 1; posSum += aj; posMin = min(posMin, aj); posMax = max(posMax, aj); }
                else          { negCnt += 1; negSum += aj; negMin = min(negMin, aj); negMax = max(negMax, aj); }
            }
        }
        if (posCnt >= 2 && posMax <= 2.0 * posMin) { sStair += posSum; sStairCnt += float(posCnt); }
        if (negCnt >= 2 && negMax <= 2.0 * negMin) { sStair += negSum; sStairCnt += float(negCnt); }
    }
}
if (!isOverlayCell && ly == 0)
{
    for (int dx = lx; dx < TD_CELL_PX; dx += 16)
    {
        int px = cellX0 + dx;
        if (px < ax0 || px >= cellX1) continue;
        int posCnt = 0, negCnt = 0;
        float posSum = 0.0, posMin = maxBandJump, posMax = 0.0;
        float negSum = 0.0, negMin = maxBandJump, negMax = 0.0;
        for (int py = max(ay0, cellY0); py < cellY1; ++py)
        {
            if (py < ay0 + 3 || py + 2 >= ay1) continue;
            float vm3 = texelFetch(cur_clean, ivec2(px, py - 3), 0).x;
            float vm2 = texelFetch(cur_clean, ivec2(px, py - 2), 0).x;
            float vm1 = texelFetch(cur_clean, ivec2(px, py - 1), 0).x;
            float v0  = texelFetch(cur_clean, ivec2(px, py), 0).x;
            float vp1 = texelFetch(cur_clean, ivec2(px, py + 1), 0).x;
            float vp2 = texelFetch(cur_clean, ivec2(px, py + 2), 0).x;
            if (td_is_bad(vm3) || td_is_bad(vm2) || td_is_bad(vm1) || td_is_bad(v0) || td_is_bad(vp1) || td_is_bad(vp2))
                continue;
            if (!(abs(vm1 - vm2) <= halfLsb && abs(vm2 - vm3) <= halfLsb)) continue;
            float sj = 0.0;
            bool ok = false;
            if (abs(vp1 - v0) <= halfLsb && abs(vp2 - vp1) <= halfLsb) { sj = v0 - vm1; ok = true; }
            else if (py + 3 < ay1)
            {
                float vp3 = texelFetch(cur_clean, ivec2(px, py + 3), 0).x;
                if (!td_is_bad(vp3) && ((v0 - vm1) * (vp1 - v0) >= 0.0) &&
                    abs(vp2 - vp1) <= halfLsb && abs(vp3 - vp2) <= halfLsb)
                {
                    sj = vp1 - vm1; ok = true;
                }
            }
            if (!ok) continue;
            float aj = abs(sj);
            if (aj > minBandJump && aj <= maxBandJump)
            {
                if (sj > 0.0) { posCnt += 1; posSum += aj; posMin = min(posMin, aj); posMax = max(posMax, aj); }
                else          { negCnt += 1; negSum += aj; negMin = min(negMin, aj); negMax = max(negMax, aj); }
            }
        }
        if (posCnt >= 2 && posMax <= 2.0 * posMin) { sStair += posSum; sStairCnt += float(posCnt); }
        if (negCnt >= 2 && negMax <= 2.0 * negMin) { sStair += negSum; sStairCnt += float(negCnt); }
    }
}

td_qe_cur_m[tid] = sCurM;
td_qe_cur_h[tid] = sCurH;
td_qe_prv_m[tid] = sPrvM;
td_qe_prv_h[tid] = sPrvH;
td_qe_stair_sum[tid] = sStair;
td_qe_stair_cnt[tid] = sStairCnt;
td_qe_px_cnt[tid] = sCnt;
td_qe_bad[tid] = badFlag;
memoryBarrierShared();
barrier();

for (int stride = 128; stride > 0; stride >>= 1)
{
    if (tid < stride)
    {
        td_qe_cur_m[tid] += td_qe_cur_m[tid + stride];
        td_qe_cur_h[tid] += td_qe_cur_h[tid + stride];
        td_qe_prv_m[tid] += td_qe_prv_m[tid + stride];
        td_qe_prv_h[tid] += td_qe_prv_h[tid + stride];
        td_qe_stair_sum[tid] += td_qe_stair_sum[tid + stride];
        td_qe_stair_cnt[tid] += td_qe_stair_cnt[tid + stride];
        td_qe_px_cnt[tid] += td_qe_px_cnt[tid + stride];
        td_qe_bad[tid] |= td_qe_bad[tid + stride];
    }
    memoryBarrierShared();
    barrier();
}

if (tid == 0)
{
    float cnt = td_qe_px_cnt[0];
    if (cnt <= 0.5 || td_qe_bad[0] != 0u)
    {
        imageStore(quality_cells, cell, vec4(0.0, 0.0, 0.0, (td_qe_bad[0] != 0u) ? 4.0 : 0.0));
        return;
    }
    float invC = 1.0 / cnt;
    float eCurM = td_qe_cur_m[0] * invC;
    float eCurH = td_qe_cur_h[0] * invC;
    float ePrvM = td_qe_prv_m[0] * invC;
    float ePrvH = td_qe_prv_h[0] * invC;

    vec4 priorT = texelFetch(cell_prior, cell, 0);
    float retGVar = (!td_is_bad(priorT.x) && priorT.x > 0.0) ? priorT.x : 0.0;
    int focusBits = int(round(priorT.y));
    bool focusFlagged = ((focusBits & 3) != 0);

    float gM = retGVar * TD_GAIN_MID;
    float gH = retGVar * TD_GAIN_FINE;
    float cleanCur = max(0.0, eCurM - gM) + max(0.0, eCurH - gH);

    float betaHp = 1.0;
    bool mvTrusted = false;
    if (hasPrev)
    {
        vec2 mm = texelFetch(motion_meta, cell, 0).xy;
        vec2 mv = texelFetch(motion_vec, cell, 0).xy;
        mvTrusted = (mm.y >= 0.5) && !td_is_bad(mv.x) && !td_is_bad(mv.y);
        if (mvTrusted)
            betaHp = max(td_fine_hp_warp_gain(mv), TD_NUM_FLOOR);
    }
    float cleanPrv = hasPrev ? (max(0.0, ePrvM - gM) + max(0.0, (ePrvH / betaHp) - gH)) : 0.0;

    // Strictly monotonic staircase step estimate (zero bogus E_H/E_M band-ratio dzStep).
    float stepEst = (td_qe_stair_cnt[0] > 0.5) ? (td_qe_stair_sum[0] / td_qe_stair_cnt[0]) : 0.0;

    int flags = 0;
    if (cleanCur > TD_ACT_TEX_FLOOR)
        flags |= 2;
    if (hasPrev && mvTrusted && !focusFlagged && cleanCur > TD_ACT_TEX_FLOOR && cleanPrv > TD_ACT_TEX_FLOOR)
        flags |= 1;
    imageStore(quality_cells, cell, vec4(cleanCur, cleanPrv, stepEst, float(flags)));
}
)GLSL";

	// ---- PASS 2-EB-HIST (Pillar-2 Speedup #2 + BLOCKER-2): 100% GPU-Resident 32-Slot Rolling-Median A2ePriorHistory ----
	// Dispatch: 1x1x1 workgroup of 6 threads (tid 0..5 -> b = tid % 3, ac = tid / 3).
	// Matches CPU A2ePriorHistory::ApplyCapAndRecord 1:1: role-isolated >=2 cap, post-cap history write,
	// monotonic (nowSec >= e.y && nowSec - e.y <= horizonSec) pruning, and frozen-history retention across long fades!
	extern const char* const kPass2EbHistoryUpdate = R"GLSL(
int tid = int(gl_LocalInvocationID.x);
int maxSlots = int(round(u_eb_hist_slots));
if (tid >= maxSlots)
    return;
int refSlot = tid / 6;
int sub = tid % 6;
int b = sub % 3;
int ac = sub / 3;
int row = tid;
int slotX = refSlot * 3 + b;
bool resetCut = (u_reset_cut > 0.5);
bool freezeHist = (u_freeze_hist > 0.5);
float nowSec = u_elapsed_sec;
float horizonSec = u_horizon_sec;
int curRole = int(round(u_frame_role));
int writeSlot = int(round(u_write_slot)) & 31;

vec4 raw0 = texelFetch(eb_prior_in, ivec2(slotX, 0), 0);
vec4 raw1 = texelFetch(eb_prior_in, ivec2(slotX, 1), 0);
vec4 rawSelf = (ac == 0) ? raw0 : raw1;
vec4 rawOther = (ac == 0) ? raw1 : raw0;
bool rawSelfValid = (rawSelf.z > 0.5) && !td_is_bad(rawSelf.x) && (rawSelf.x >= 0.0) && (rawSelf.w > 0.5);
bool rawOtherValid = (rawOther.z > 0.5) && !td_is_bad(rawOther.x) && (rawOther.x >= 0.0) && (rawOther.w > 0.5);
float candU = rawSelfValid ? rawSelf.x : (rawOtherValid ? rawOther.x : 0.0);
float candTau = (rawSelf.w >= 1.5 && !td_is_bad(rawSelf.y) && rawSelf.y > 0.0)
    ? rawSelf.y : ((rawOther.w >= 1.5 && !td_is_bad(rawOther.y) && rawOther.y > 0.0) ? rawOther.y : 0.0);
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
float outValid = candValid ? 1.0 : 0.0;

// HIGH-B: The loop above already cleared ringEntries[0..31] and zeroed nCap/nSame/nAny/hasFrozen when resetCut is true,
// so Frame 1 post-start/post-cut runs normally (nCap == 0 -> no stale cap) and records its valid outU into writeSlot!
if (freezeHist)
{
    if (!candValid && hasFrozen)
    {
        outU = lastFrozenU;
        outTau = 0.0;
        outValid = 1.0;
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
        outValid = 1.0;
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

imageStore(eb_prior_out, ivec2(slotX, ac), vec4(max(0.0, outU), max(0.0, outTau), outValid, rawSelf.w));
)GLSL";

	// ---- PASS 1-WARP-BANDS (Pillar-2 Speedup #3 / BLOCKER-1): TRUE Pre-Warp 3-Frame Band Ring Warp ----
	// Warps cached pre-split bands directly from bandRing_ (1 band split per unique decoded frame instead of 3-4!).
	// Uses 4x4 Catmull-Rom cubic resampling unless TD_BILINEAR_WARP == 1, preserves exact ref_flags bits (0=valid, 1=border, 2=bad, 9=nonFinite).
	extern const char* const kPass1WarpBands = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
ivec2 wg = ivec2(gl_WorkGroupID.xy);
int baseX = wg.x * 16;
int baseY = wg.y * 16;

int ax0 = int(round(u_ax0));
int ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1));
int ay1 = int(round(u_ay1));
bool validRect = (ax1 > ax0) && (ay1 > ay0);
int refIdx = int(round(u_ref_idx));
int motionSlot = clamp(int(round(u_motion_slot)), 0, 2);
bool flagsClear = (u_flags_clear > 0.5);

#if defined(TD_PHASE_A_EARLY_OUT) && TD_PHASE_A_EARLY_OUT
if (!validRect || (baseX + 15 < ax0) || (baseX >= ax1) || (baseY + 15 < ay0) || (baseY >= ay1))
{
    if (p.x < TD_W && p.y < TD_H)
    {
        uint prevP = flagsClear ? 0u : uint(round(texelFetch(ref_flags_in, p, 0).x * 65535.0));
        uint np = td_pack_ref_flags(prevP, refIdx, 0);
#if TD_COMPACT_BANDS
        imageStore(dst_bands_mh, p, vec4(td_pack_band_mh(vec2(0.0)), 0.0, 0.0));
#else
        imageStore(dst_bands_full, p, vec4(0.0));
#endif
        imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
    }
    return;
}
#endif

if (p.x >= TD_W || p.y >= TD_H)
    return;

uint prevPacked = flagsClear ? 0u : uint(round(texelFetch(ref_flags_in, p, 0).x * 65535.0));
if (!validRect || p.x < ax0 || p.x >= ax1 || p.y < ay0 || p.y >= ay1)
{
    uint np = td_pack_ref_flags(prevPacked, refIdx, 0);
#if TD_COMPACT_BANDS
    imageStore(dst_bands_mh, p, vec4(td_pack_band_mh(vec2(0.0)), 0.0, 0.0));
#else
    imageStore(dst_bands_full, p, vec4(0.0));
#endif
    imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
    return;
}

int cx = min(TD_CW - 1, p.x / TD_CELL_PX);
int cy = min(TD_CH - 1, p.y / TD_CELL_PX);
vec2 mv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + cx, cy), 0).xy;
vec2 mm = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + cx, cy), 0).xy;
int cls = int(round(mm.x));
bool mRawValid = (mm.y >= 0.5);
bool mBad = mRawValid && (td_is_bad(mv.x) || td_is_bad(mv.y));
bool mValid = mRawValid && !mBad;

// Pass 4 (Workstream 4) + HIGH-A (BLOCKER-1c): GPU-resident per-ring-slot non-finite flag skips
// all 17 raw ref_clean taps on clean frames (~1-2 ms saved at 4K60) while keeping NaN/Inf frames 100% exact!
bool slotHasNonFinite = (u_ring_check_nonfinite > 0.5) &&
                        (texelFetch(ring_nonfinite, ivec2(clamp(int(round(u_ring_slot)), 0, TD_RING_SLOT_MAX), 0), 0).x > 0.5);
bool selfBad = slotHasNonFinite && td_is_bad(texelFetch(ref_clean, p, 0).x);
float sx = float(p.x) + mv.x;
float sy = float(p.y) + mv.y;
bool useH = (u_use_homography > 0.5) && (cls == TD_CLS_CAMERA);
bool nonFiniteFlag = mBad || selfBad;
if (mValid && !useH)
{
    // Exact G(2.5) 17-tap radius = 8 px = cellPx / 2: check only the 3 neighbors adjacent to this pixel's quadrant.
    int localX = p.x - cx * TD_CELL_PX;
    int localY = p.y - cy * TD_CELL_PX;
    int sxDir = (localX * 2 < TD_CELL_PX) ? -1 : 1;
    int syDir = (localY * 2 < TD_CELL_PX) ? -1 : 1;
    float ringJump = 0.0;
    for (int nIdx = 0; nIdx < 3; ++nIdx)
    {
        int nx = cx + ((nIdx == 1) ? 0 : sxDir);
        int ny = cy + ((nIdx == 0) ? 0 : syDir);
        if (nx < 0 || nx >= TD_CW || ny < 0 || ny >= TD_CH) continue;
        vec2 qm = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + nx, ny), 0).xy;
        vec2 qv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + nx, ny), 0).xy;
        bool qOk = (qm.y >= 0.5) && !td_is_bad(qv.x) && !td_is_bad(qv.y);
        ringJump = max(ringJump, qOk ? length(qv - mv) : length(mv));
    }
    if (ringJump > 2.5)
        mValid = false;
}
if (mValid && useH)
{
    float px = float(p.x), py = float(p.y);
    float hw = u_h6 * px + u_h7 * py + u_h8;
    bool hBad = td_is_bad(u_h0) || td_is_bad(u_h1) || td_is_bad(u_h2) ||
                td_is_bad(u_h3) || td_is_bad(u_h4) || td_is_bad(u_h5) ||
                td_is_bad(u_h6) || td_is_bad(u_h7) || td_is_bad(u_h8) ||
                td_is_bad(hw) || abs(hw) <= TD_HOMOGRAPHY_W_FLOOR;
    if (!hBad)
    {
        sx = (u_h0 * px + u_h1 * py + u_h2) / hw;
        sy = (u_h3 * px + u_h4 * py + u_h5) / hw;
        if (td_is_bad(sx) || td_is_bad(sy)) { mValid = false; nonFiniteFlag = true; }
    }
    else
    {
        mValid = false;
        nonFiniteFlag = true;
    }
}
else if (mValid && u_enable_smooth_warp > 0.5)
{
    float gx = (float(p.x) + 0.5) / float(TD_CELL_PX) - 0.5;
    float gy = (float(p.y) + 0.5) / float(TD_CELL_PX) - 0.5;
    int x0 = clamp(int(floor(gx)), 0, TD_CW - 1);
    int y0 = clamp(int(floor(gy)), 0, TD_CH - 1);
    int x1 = min(TD_CW - 1, x0 + 1);
    int y1 = min(TD_CH - 1, y0 + 1);
    float tx = clamp(gx - float(x0), 0.0, 1.0);
    float ty = clamp(gy - float(y0), 0.0, 1.0);
    float a00 = (1.0 - tx) * (1.0 - ty), a10 = tx * (1.0 - ty), a01 = (1.0 - tx) * ty, a11 = tx * ty;
    vec2 sSum = vec2(0.0);
    float wSum = 0.0;
    ivec2 cs[4] = ivec2[4](ivec2(x0, y0), ivec2(x1, y0), ivec2(x0, y1), ivec2(x1, y1));
    float ws[4] = float[4](a00, a10, a01, a11);
    for (int qi = 0; qi < 4; ++qi)
    {
        vec2 qm = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + cs[qi].x, cs[qi].y), 0).xy;
        vec2 qv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + cs[qi].x, cs[qi].y), 0).xy;
        if (qm.y >= 0.5 && !td_is_bad(qv.x) && !td_is_bad(qv.y))
        {
            sSum += ws[qi] * qv;
            wSum += ws[qi];
        }
    }
    if (wSum > TD_NUM_FLOOR)
    {
        vec2 smv = sSum / wSum;
        sx = float(p.x) + smv.x;
        sy = float(p.y) + smv.y;
    }
}

bool inBounds = mValid && (sx >= float(ax0)) && (sx <= float(ax1 - 1)) && (sy >= float(ay0)) && (sy <= float(ay1 - 1));
bool inCubicInterior = inBounds && (sx >= float(ax0 + 1)) && (sy >= float(ay0 + 1)) &&
                       (sx < float(ax1 - 2)) && (sy < float(ay1 - 2));
int pxFl = mBad ? 4 : 0;
#if TD_COMPACT_BANDS
vec2 outMH = td_unpack_band_mh(texelFetch(cur_bands_mh, p, 0).xy);
if (inBounds)
{
    int bBit = inCubicInterior ? 0 : 2;
    bool anyBadTap = false;
#if defined(TD_BILINEAR_WARP) && TD_BILINEAR_WARP
    int ix0 = int(floor(sx)), iy0 = int(floor(sy));
    int ix1 = min(ax1 - 1, ix0 + 1), iy1 = min(ay1 - 1, iy0 + 1);
    float fx = sx - float(ix0), fy = sy - float(iy0);
    vec2 v00 = td_unpack_band_mh(texelFetch(src_bands_mh, ivec2(ix0, iy0), 0).xy);
    vec2 v10 = td_unpack_band_mh(texelFetch(src_bands_mh, ivec2(ix1, iy0), 0).xy);
    vec2 v01 = td_unpack_band_mh(texelFetch(src_bands_mh, ivec2(ix0, iy1), 0).xy);
    vec2 v11 = td_unpack_band_mh(texelFetch(src_bands_mh, ivec2(ix1, iy1), 0).xy);
    anyBadTap = (slotHasNonFinite && (
                    td_is_bad(texelFetch(ref_clean, ivec2(ix0, iy0), 0).x) ||
                    td_is_bad(texelFetch(ref_clean, ivec2(ix1, iy0), 0).x) ||
                    td_is_bad(texelFetch(ref_clean, ivec2(ix0, iy1), 0).x) ||
                    td_is_bad(texelFetch(ref_clean, ivec2(ix1, iy1), 0).x))) ||
                td_is_bad(v00.x) || td_is_bad(v00.y) || td_is_bad(v10.x) || td_is_bad(v10.y) ||
                td_is_bad(v01.x) || td_is_bad(v01.y) || td_is_bad(v11.x) || td_is_bad(v11.y);
    outMH = mix(mix(v00, v10, fx), mix(v01, v11, fx), fy);
#else
    if (inCubicInterior)
    {
        ivec2 i0 = ivec2(floor(vec2(sx, sy)));
        vec4 wx = td_cubic_weights(sx - float(i0.x));
        vec4 wy = td_cubic_weights(sy - float(i0.y));
        vec2 acc = vec2(0.0);
        for (int j = 0; j < 4; ++j)
        {
            vec2 row = vec2(0.0);
            for (int i = 0; i < 4; ++i)
            {
                ivec2 tc = ivec2(i0.x - 1 + i, i0.y - 1 + j);
                vec2 tap = td_unpack_band_mh(texelFetch(src_bands_mh, tc, 0).xy);
                if (slotHasNonFinite && td_is_bad(texelFetch(ref_clean, tc, 0).x)) anyBadTap = true;
                if (td_is_bad(tap.x) || td_is_bad(tap.y)) anyBadTap = true;
                else row += wx[i] * tap;
            }
            acc += wy[j] * row;
        }
        outMH = acc;
    }
    else
    {
        int ix0 = int(floor(sx)), iy0 = int(floor(sy));
        int ix1 = min(ax1 - 1, ix0 + 1), iy1 = min(ay1 - 1, iy0 + 1);
        float fx = sx - float(ix0), fy = sy - float(iy0);
        vec2 v00 = td_unpack_band_mh(texelFetch(src_bands_mh, ivec2(ix0, iy0), 0).xy);
        vec2 v10 = td_unpack_band_mh(texelFetch(src_bands_mh, ivec2(ix1, iy0), 0).xy);
        vec2 v01 = td_unpack_band_mh(texelFetch(src_bands_mh, ivec2(ix0, iy1), 0).xy);
        vec2 v11 = td_unpack_band_mh(texelFetch(src_bands_mh, ivec2(ix1, iy1), 0).xy);
        anyBadTap = (slotHasNonFinite && (
                        td_is_bad(texelFetch(ref_clean, ivec2(ix0, iy0), 0).x) ||
                        td_is_bad(texelFetch(ref_clean, ivec2(ix1, iy0), 0).x) ||
                        td_is_bad(texelFetch(ref_clean, ivec2(ix0, iy1), 0).x) ||
                        td_is_bad(texelFetch(ref_clean, ivec2(ix1, iy1), 0).x))) ||
                    td_is_bad(v00.x) || td_is_bad(v00.y) || td_is_bad(v10.x) || td_is_bad(v10.y) ||
                    td_is_bad(v01.x) || td_is_bad(v01.y) || td_is_bad(v11.x) || td_is_bad(v11.y);
        outMH = mix(mix(v00, v10, fx), mix(v01, v11, fx), fy);
    }
#endif
    if (!anyBadTap && !td_is_bad(outMH.x) && !td_is_bad(outMH.y))
    {
        pxFl = bBit | 1;
    }
    else
    {
        // Keep finite neighbor-interpolated outMH so Pass 2A refM2 = (gFine - L)^2 never spikes to (-L)^2 on NaN pixels!
        if (td_is_bad(outMH.x) || td_is_bad(outMH.y))
            outMH = vec2(0.0);
        pxFl = bBit | 4;
        nonFiniteFlag = true;
    }
}
imageStore(dst_bands_mh, p, vec4(td_pack_band_mh(outMH), 0.0, 0.0));
#else
vec4 outFull = texelFetch(cur_bands_full, p, 0);
if (inBounds)
{
    int bBit = inCubicInterior ? 0 : 2;
    bool anyBadTap = false;
    if (inCubicInterior)
    {
        ivec2 i0 = ivec2(floor(vec2(sx, sy)));
        vec4 wx = td_cubic_weights(sx - float(i0.x));
        vec4 wy = td_cubic_weights(sy - float(i0.y));
        vec4 acc = vec4(0.0);
        for (int j = 0; j < 4; ++j)
        {
            vec4 row = vec4(0.0);
            for (int i = 0; i < 4; ++i)
            {
                ivec2 tc = ivec2(i0.x - 1 + i, i0.y - 1 + j);
                vec4 tap = texelFetch(src_bands_full, tc, 0);
                if (slotHasNonFinite && td_is_bad(texelFetch(ref_clean, tc, 0).x)) anyBadTap = true;
                if (td_is_bad(tap.x) || td_is_bad(tap.y) || td_is_bad(tap.z) || td_is_bad(tap.w)) anyBadTap = true;
                else row += wx[i] * tap;
            }
            acc += wy[j] * row;
        }
        outFull = acc;
    }
    else
    {
        int ix0 = int(floor(sx)), iy0 = int(floor(sy));
        int ix1 = min(ax1 - 1, ix0 + 1), iy1 = min(ay1 - 1, iy0 + 1);
        float fx = sx - float(ix0), fy = sy - float(iy0);
        vec4 v00 = texelFetch(src_bands_full, ivec2(ix0, iy0), 0);
        vec4 v10 = texelFetch(src_bands_full, ivec2(ix1, iy0), 0);
        vec4 v01 = texelFetch(src_bands_full, ivec2(ix0, iy1), 0);
        vec4 v11 = texelFetch(src_bands_full, ivec2(ix1, iy1), 0);
        anyBadTap = (slotHasNonFinite && (
                        td_is_bad(texelFetch(ref_clean, ivec2(ix0, iy0), 0).x) ||
                        td_is_bad(texelFetch(ref_clean, ivec2(ix1, iy0), 0).x) ||
                        td_is_bad(texelFetch(ref_clean, ivec2(ix0, iy1), 0).x) ||
                        td_is_bad(texelFetch(ref_clean, ivec2(ix1, iy1), 0).x))) ||
                    td_is_bad(v00.x) || td_is_bad(v00.y) || td_is_bad(v00.z) || td_is_bad(v00.w) ||
                    td_is_bad(v10.x) || td_is_bad(v10.y) || td_is_bad(v10.z) || td_is_bad(v10.w) ||
                    td_is_bad(v01.x) || td_is_bad(v01.y) || td_is_bad(v01.z) || td_is_bad(v01.w) ||
                    td_is_bad(v11.x) || td_is_bad(v11.y) || td_is_bad(v11.z) || td_is_bad(v11.w);
        outFull = mix(mix(v00, v10, fx), mix(v01, v11, fx), fy);
    }
    if (!anyBadTap && !td_is_bad(outFull.x) && !td_is_bad(outFull.y) && !td_is_bad(outFull.z) && !td_is_bad(outFull.w))
    {
        pxFl = bBit | 1;
    }
    else
    {
        if (td_is_bad(outFull.x) || td_is_bad(outFull.y) || td_is_bad(outFull.z) || td_is_bad(outFull.w))
            outFull = vec4(0.0);
        pxFl = bBit | 4;
        nonFiniteFlag = true;
    }
}
imageStore(dst_bands_full, p, outFull);
#endif
if (mValid && selfBad)
    pxFl |= 4;
uint np = td_pack_ref_flags(prevPacked, refIdx, pxFl);
if (nonFiniteFlag)
    np |= 512u;
imageStore(ref_flags_out, p, vec4(float(np) / 65535.0, 0.0, 0.0, 0.0));
)GLSL";

	// Half-res (L, D3) companion warp for compact RealTime pre-warp band ring (quarter pixel count!).
	// BLOCKER-1(a) / BLOCKER-A: Mirrors u_enable_smooth_warp bilinear cell MV interpolation identically to kPass1WarpBands so M = gFine - L has zero boundary ghosts!
	extern const char* const kPass1WarpHalfLD3 = R"GLSL(
ivec2 hp = ivec2(gl_GlobalInvocationID.xy);
if (hp.x >= TD_HALF_W || hp.y >= TD_HALF_H)
    return;
int ax0 = int(round(u_ax0)), ay0 = int(round(u_ay0));
int ax1 = int(round(u_ax1)), ay1 = int(round(u_ay1));
int hax0 = int(round(u_hax0)), hay0 = int(round(u_hay0));
int hax1 = int(round(u_hax1)), hay1 = int(round(u_hay1));
if (hax1 <= hax0 || hay1 <= hay0 || hp.x < hax0 || hp.x >= hax1 || hp.y < hay0 || hp.y >= hay1)
{
    imageStore(dst_bands_ld3, hp, vec4(td_pack_band_ld3(vec2(0.0)), 0.0, 0.0));
    return;
}
float px = float(hp.x) * 2.0 + 0.5;
float py = float(hp.y) * 2.0 + 0.5;
int cx = min(TD_CW - 1, int(px) / TD_CELL_PX);
int cy = min(TD_CH - 1, int(py) / TD_CELL_PX);
int motionSlot = clamp(int(round(u_motion_slot)), 0, 2);
vec2 mv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + cx, cy), 0).xy;
vec2 mm = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + cx, cy), 0).xy;
int cls = int(round(mm.x));
bool mValid = (mm.y >= 0.5) && !td_is_bad(mv.x) && !td_is_bad(mv.y);
float sx = px + mv.x;
float sy = py + mv.y;
bool useHHalf = (u_use_homography > 0.5) && (cls == TD_CLS_CAMERA);
if (mValid && !useHHalf)
{
    // Exact G(2.5) 17-tap radius = 8 px = cellPx / 2: check only the 3 neighbors adjacent to this half-res sample's quadrant.
    int localX = int(hp.x * 2) - cx * TD_CELL_PX;
    int localY = int(hp.y * 2) - cy * TD_CELL_PX;
    int sxDir = (localX * 2 < TD_CELL_PX) ? -1 : 1;
    int syDir = (localY * 2 < TD_CELL_PX) ? -1 : 1;
    float ringJump = 0.0;
    for (int nIdx = 0; nIdx < 3; ++nIdx)
    {
        int nx = cx + ((nIdx == 1) ? 0 : sxDir);
        int ny = cy + ((nIdx == 0) ? 0 : syDir);
        if (nx < 0 || nx >= TD_CW || ny < 0 || ny >= TD_CH) continue;
        vec2 qm = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + nx, ny), 0).xy;
        vec2 qv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + nx, ny), 0).xy;
        bool qOk = (qm.y >= 0.5) && !td_is_bad(qv.x) && !td_is_bad(qv.y);
        ringJump = max(ringJump, qOk ? length(qv - mv) : length(mv));
    }
    if (ringJump > 2.5)
        mValid = false;
}
if (mValid && useHHalf)
{
    float hw = u_h6 * px + u_h7 * py + u_h8;
    if (!td_is_bad(hw) && abs(hw) > TD_HOMOGRAPHY_W_FLOOR)
    {
        sx = (u_h0 * px + u_h1 * py + u_h2) / hw;
        sy = (u_h3 * px + u_h4 * py + u_h5) / hw;
    }
    else mValid = false;
}
else if (mValid && u_enable_smooth_warp > 0.5)
{
    float gx = (px + 0.5) / float(TD_CELL_PX) - 0.5;
    float gy = (py + 0.5) / float(TD_CELL_PX) - 0.5;
    int x0 = clamp(int(floor(gx)), 0, TD_CW - 1);
    int y0 = clamp(int(floor(gy)), 0, TD_CH - 1);
    int x1 = min(TD_CW - 1, x0 + 1);
    int y1 = min(TD_CH - 1, y0 + 1);
    float tx = clamp(gx - float(x0), 0.0, 1.0);
    float ty = clamp(gy - float(y0), 0.0, 1.0);
    float a00 = (1.0 - tx) * (1.0 - ty), a10 = tx * (1.0 - ty), a01 = (1.0 - tx) * ty, a11 = tx * ty;
    vec2 sSum = vec2(0.0);
    float wSum = 0.0;
    ivec2 cs[4] = ivec2[4](ivec2(x0, y0), ivec2(x1, y0), ivec2(x0, y1), ivec2(x1, y1));
    float ws[4] = float[4](a00, a10, a01, a11);
    for (int qi = 0; qi < 4; ++qi)
    {
        vec2 qm = texelFetch(motion_meta, ivec2(motionSlot * TD_CW + cs[qi].x, cs[qi].y), 0).xy;
        vec2 qv = texelFetch(motion_vec, ivec2(motionSlot * TD_CW + cs[qi].x, cs[qi].y), 0).xy;
        if (qm.y >= 0.5 && !td_is_bad(qv.x) && !td_is_bad(qv.y))
        {
            sSum += ws[qi] * qv;
            wSum += ws[qi];
        }
    }
    if (wSum > TD_NUM_FLOOR)
    {
        vec2 smv = sSum / wSum;
        sx = px + smv.x;
        sy = py + smv.y;
    }
}
vec2 outLD3 = td_unpack_band_ld3(texelFetch(cur_bands_ld3, hp, 0).xy);
bool inBounds = mValid && !td_is_bad(sx) && !td_is_bad(sy) &&
                (ax1 > ax0) && (ay1 > ay0) &&
                (sx >= float(ax0)) && (sx <= float(ax1 - 1)) &&
                (sy >= float(ay0)) && (sy <= float(ay1 - 1));
if (inBounds)
{
    vec2 hc = clamp((vec2(sx, sy) - vec2(0.5)) / 2.0, vec2(float(hax0), float(hay0)), vec2(float(hax1 - 1), float(hay1 - 1)));
    ivec2 i0 = ivec2(floor(hc));
    ivec2 i1 = min(ivec2(hax1 - 1, hay1 - 1), i0 + ivec2(1));
    vec2 f = hc - vec2(i0);
    vec2 v00 = td_unpack_band_ld3(texelFetch(src_bands_ld3, ivec2(i0.x, i0.y), 0).xy);
    vec2 v10 = td_unpack_band_ld3(texelFetch(src_bands_ld3, ivec2(i1.x, i0.y), 0).xy);
    vec2 v01 = td_unpack_band_ld3(texelFetch(src_bands_ld3, ivec2(i0.x, i1.y), 0).xy);
    vec2 v11 = td_unpack_band_ld3(texelFetch(src_bands_ld3, ivec2(i1.x, i1.y), 0).xy);
    vec2 interp = mix(mix(v00, v10, f.x), mix(v01, v11, f.x), f.y);
    if (!td_is_bad(interp.x) && !td_is_bad(interp.y))
        outLD3 = interp;
}
imageStore(dst_bands_ld3, hp, vec4(td_pack_band_ld3(outLD3), 0.0, 0.0));
)GLSL";

	// ---- PASS 1-ANC-FUSED (Pillar-2 Speedup #5): Fused Held-Out Structure Check + Real kDrift Audit in ONE Dispatch ----
	// Combines kPassAnchorHeldOutCheck + kPassAnchorDriftAudit (saves 1 dispatch + 1 barrier on every anchored-carry frame!).
	extern const char* const kPassAnchorAuditFusedTail = R"GLSL(
if (tid == 0)
{
    bool curBar = alreadyBarred;
    if (!curBar && activeCell)
    {
        bool ok = (totN > 0.5);
        if (ok)
        {
            float invN = 1.0 / totN;
            float varCurM = td_anc_s1[0].x * invN;
            float varAncM = td_anc_s1[0].y * invN;
            float covM = td_anc_s1[0].z * invN;
            if (varCurM > u_mid_noise_floor && varAncM > u_mid_noise_floor)
            {
                float ncc = covM / sqrt(varCurM * varAncM);
                float nEffM = max(1.0, totN / 6.283185307179586);
                float nccMin = min(0.5, 3.0 / sqrt(nEffM));
                if (td_is_bad(ncc) || ncc < nccMin)
                    ok = false;
            }
            vec4 pt = texelFetch(cell_prior, cell, 0);
            float sc = (u_cell_prior_has_step_scale > 0.5 && !td_is_bad(pt.z) && pt.z > 0.0)
                ? clamp(pt.z, TD_STEP_SCALE_MIN, TD_STEP_SCALE_MAX) : 1.0;
            float coarseVar = max(u_a2_total_var * sc * sc, u_base_quant_var) * TD_GAIN_LOW;
            if (u_enable_asym_blind_c > 0.5)
            {
                float nEffOwnL = max(1.0, totN / 39.269908169872416);
                coarseVar = max(u_a2_total_var * sc * sc, u_base_quant_var) / nEffOwnL;
            }
            float coarseLimit = u_kappa * sqrt(max(0.0, coarseVar));
            if (abs(td_anc_mu[3] - td_anc_mu[2]) > coarseLimit)
                ok = false;
        }
        curBar = !ok;
    }

    int dMode = int(round(u_drift_mode));
    float drift = 0.0;
    float nextBar = curBar ? 1.0 : 0.0;
#if defined(TD_ANCHOR_HAS_DRIFT) && TD_ANCHOR_HAS_DRIFT
    if (dMode > 0)
    {
        vec4 compMv = texelFetch(anchor_comp_mv, cell, 0);
        bool cValid = (compMv.z > 0.5) && !td_is_bad(compMv.x) && !td_is_bad(compMv.y);
        if (cValid && dMode == 1)
        {
            vec4 dirMv = texelFetch(direct_p2p_mv, cell, 0);
            if (dirMv.z > 0.5 && !td_is_bad(dirMv.x) && !td_is_bad(dirMv.y))
                drift = length(dirMv.xy - compMv.xy);
        }
        else if (cValid && dMode == 2)
        {
            int x0 = max(ax0, cell.x * TD_CELL_PX), y0 = max(ay0, cell.y * TD_CELL_PX);
            int x1 = min(ax1, (cell.x + 1) * TD_CELL_PX), y1 = min(ay1, (cell.y + 1) * TD_CELL_PX);
            float absDiffGrid[25];
            int bestDx = 0, bestDy = 0;
            float bestDiff = 1e30;
            for (int dy = -2; dy <= 2; ++dy)
            {
                for (int dx = -2; dx <= 2; ++dx)
                {
                    float absDiffSum = 0.0, cnt = 0.0;
                    for (int y = y0; y < y1; y += 2)
                    {
                        float sy = float(y) + compMv.y + float(dy);
                        if (sy < float(ay0) || sy > float(ay1 - 1)) continue;
                        int iy0 = int(floor(sy)), iy1 = min(ay1 - 1, iy0 + 1);
                        float fy = sy - float(iy0);
                        for (int x = x0; x < x1; x += 2)
                        {
                            float sx = float(x) + compMv.x + float(dx);
                            if (sx < float(ax0) || sx > float(ax1 - 1)) continue;
                            int ix0 = int(floor(sx)), ix1 = min(ax1 - 1, ix0 + 1);
                            float fx = sx - float(ix0);
                            float aVal = mix(
                                mix(texelFetch(anchor_clean, ivec2(ix0, iy0), 0).x, texelFetch(anchor_clean, ivec2(ix1, iy0), 0).x, fx),
                                mix(texelFetch(anchor_clean, ivec2(ix0, iy1), 0).x, texelFetch(anchor_clean, ivec2(ix1, iy1), 0).x, fx), fy);
                            float cVal = texelFetch(cur_clean, ivec2(x, y), 0).x;
                            if (!td_is_bad(aVal) && !td_is_bad(cVal)) { absDiffSum += abs(cVal - aVal); cnt += 1.0; }
                        }
                    }
                    float meanDiff = (cnt > 0.5) ? (absDiffSum / cnt) : 1e30;
                    absDiffGrid[(dy + 2) * 5 + (dx + 2)] = meanDiff;
                    if (meanDiff < bestDiff) { bestDiff = meanDiff; bestDx = dx; bestDy = dy; }
                }
            }
            float subDx = float(bestDx), subDy = float(bestDy);
            if (bestDx > -2 && bestDx < 2)
            {
                float cL = absDiffGrid[(bestDy + 2) * 5 + (bestDx + 1)], c0 = absDiffGrid[(bestDy + 2) * 5 + (bestDx + 2)], cR = absDiffGrid[(bestDy + 2) * 5 + (bestDx + 3)];
                float den = cL - 2.0 * c0 + cR;
                if (!td_is_bad(den) && den > TD_NUM_FLOOR) subDx += clamp(0.5 * (cL - cR) / den, -0.5, 0.5);
            }
            if (bestDy > -2 && bestDy < 2)
            {
                float cU = absDiffGrid[(bestDy + 1) * 5 + (bestDx + 2)], c0 = absDiffGrid[(bestDy + 2) * 5 + (bestDx + 2)], cD = absDiffGrid[(bestDy + 3) * 5 + (bestDx + 2)];
                float den = cU - 2.0 * c0 + cD;
                if (!td_is_bad(den) && den > TD_NUM_FLOOR) subDy += clamp(0.5 * (cU - cD) / den, -0.5, 0.5);
            }
            drift = length(vec2(subDx, subDy));
        }
        nextBar = (drift > TD_ANCHOR_DRIFT_BAR_PX) ? 1.0 : 0.0;
    }
#endif
    imageStore(cell_drift_out, cell, vec4(drift, curBar ? 1.0 : 0.0, 0.0, 0.0));
    imageStore(anchor_barred_out, cell, vec4(nextBar, 0.0, 0.0, 0.0));
}
)GLSL";

	const std::string& CachedPassAnchorAuditFusedBody()
	{
		static const std::string cached = std::string(kPassAnchorHeldOutPrefix) + kPassAnchorAuditFusedTail;
		return cached;
	}

	std::string BuildPassAnchorAuditFusedBody()
	{
		return CachedPassAnchorAuditFusedBody();
	}

} // namespace Shaders
} // namespace Gpu
} // namespace TdV2
