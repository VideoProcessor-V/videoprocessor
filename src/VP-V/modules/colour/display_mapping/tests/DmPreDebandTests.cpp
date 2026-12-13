// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Red-Team adversarial tests for CF-DV P5 (DmPreDeband policy + shaders/vp_dm_pre_deband.glsl)
// and CF-DV P6 (12-bit 4096-code monotonic GPU ramp at PRE_OUTPUT with fbo_float32).
// Every invariant includes an in-test naive/unprotected negative control on the exact same inputs
// and independent CPU reference math (DvMath / DvDolbyStyle / DmCurve).
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/modules/colour/display_mapping/DmPreDeband.h>
#include <VP-V/modules/colour/display_mapping/DmCurve.h>
#include <VP-V/modules/colour/display_mapping/DvDolbyStyle.h>
#include <VP-V/modules/colour/display_mapping/DvMath.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <random>
#include <string>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		constexpr double kCode12Max = 4095.0;
		constexpr double kEightBitStep12 = 16.0; // 2^(12 - 8) = 16 codes per 8-bit step in 12-bit space

		inline std::string ToLowerAscii(std::string s)
		{
			for (char& ch : s)
				ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
			return s;
		}

		inline bool StartsWith(const std::string& text, const char* prefix)
		{
			const size_t len = std::strlen(prefix);
			return text.size() >= len && text.compare(0, len, prefix) == 0;
		}

		inline const double* FindParam(const std::vector<std::pair<const char*, double>>& list, const char* name)
		{
			for (const auto& entry : list)
				if (entry.first && std::strcmp(entry.first, name) == 0)
					return &entry.second;
			return nullptr;
		}

		// Independent CPU BT.2020 PQ RGB <-> BT.2100 ICtCp helpers built directly on DvMath matrices.
		inline void Bt2020PqRgbToIctcp(const double rgbPq[3], double ictcp[3])
		{
			double lin[3] = {
				DvMath::NitsFromPq(rgbPq[0]) / 10000.0,
				DvMath::NitsFromPq(rgbPq[1]) / 10000.0,
				DvMath::NitsFromPq(rgbPq[2]) / 10000.0
			};
			double lms[3] = {};
			DvMath::Mul(DvMath::kRgb2020ToLms, lin, lms);
			double lmsPq[3] = {
				DvMath::PqFromNits(lms[0] * 10000.0),
				DvMath::PqFromNits(lms[1] * 10000.0),
				DvMath::PqFromNits(lms[2] * 10000.0)
			};
			DvMath::Mul(DvMath::kLmsToIctcp, lmsPq, ictcp);
		}

		inline void IctcpToBt2020PqRgb(const double ictcp[3], double rgbPq[3])
		{
			double invIctcp[3][3] = {};
			double invLms[3][3] = {};
			Assert::IsTrue(DvMath::Invert(DvMath::kLmsToIctcp, invIctcp), L"kLmsToIctcp must invert");
			Assert::IsTrue(DvMath::Invert(DvMath::kRgb2020ToLms, invLms), L"kRgb2020ToLms must invert");

			double lmsPq[3] = {};
			DvMath::Mul(invIctcp, ictcp, lmsPq);
			double lms[3] = {
				DvMath::NitsFromPq(lmsPq[0]) / 10000.0,
				DvMath::NitsFromPq(lmsPq[1]) / 10000.0,
				DvMath::NitsFromPq(lmsPq[2]) / 10000.0
			};
			double lin[3] = {};
			DvMath::Mul(invLms, lms, lin);
			for (int c = 0; c < 3; ++c)
				rgbPq[c] = DvMath::PqFromNits(lin[c] * 10000.0);
		}

		// W6 fix B2 (triage S6, 0b52acb73 loosened 1e-5 -> 1e-4 without a derivation): a DERIVED per-pixel bound for the RGB-mode chroma
		// drift by first-order error analysis of the shader's exact operation sequence (vp_dm_pre_deband.glsl dm_rgb_pq_to_ictcp, then
		// dm_ictcp_to_rgb_pq on (I_out, Ct, Cp), then the RGBA32F store), measured by the CPU's exact double-precision chain
		// (Bt2020PqRgbToIctcp of the output). Every fp32 rounding is an independent event eps_i in [-1, 1] times its own size:
		//   add / sub / multiply / divide: u |v|, u = 2^-24 (round to nearest); a non-dyadic constant: u |c x| more;
		//   log2 (pow lowers to exp2(y log2 x)): t max(1, |log2 x|) absolute; exp2: t |v| relative; t = kTransUlp x 2^-23,
		//   kTransUlp = 4 (2^-21 relative: the 21-bit accuracy D3D10+ requires of exp2 / log2; the upper end of the 2-4 ULP this test
		//   quoted for D3D11 / FXC). Whether the pipeline stores intermediate FBOs in rgba32f or rgba16f is fixed by the
		//   compile-time libplacebo FBO capability (PL_RENDER_PARAMS_FBO_FLOAT32 & PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32), never
		//   inferred from SUT pixels. Sub-test B compares active=1 output against the active=0 pass-through rgbPass (which is
		//   separately asserted bit-exact against rgbIn in fp32, or whole-frame consistent binary16 RNE/RTZ when rgba16f FBOs
		//   are active), removing input upload rounding from the shader drift while modelling the single output store as
		//   HalfUlpBinary16 (0.5 ULP under RNE), 2 * HalfUlpBinary16 (1.0 ULP under D3D11 RTZ), or fp32 (u |v|).
		// Each value carries its sensitivity to every event (forward-mode, signed), so the inverse matrices of the round trip cancel
		// as they do in the arithmetic; the bound is sum_i |d Ct / d eps_i| (likewise Cp). Nothing in it comes from a measurement.
		// Magnitude (why it is far above the old 1e-5): the PQ encode multiplies a relative error of linear light by up to
		// m1 m2 = 0.1593 x 78.84 = 12.6 and the ICtCp rows sum |c| to 6.65 (Ct) / 8.76 (Cp), so a few 2^-23 in a decoded value become
		// ~1e-4..1e-3 of Ct / Cp; WARP measures 4.7e-4 (and the 1e-4 bar of 0b52acb73 already failed on WARP at 57f9a545a).
		struct ErrVal { double v = 0.0; std::vector<double> g; };   // value, and d value / d eps_i for each rounding event i
		struct ErrModel { double u = 0.0, t = 0.0; };
		constexpr double kTransUlp = 4.0;
		constexpr ErrModel kGpuFp32{ 1.0 / 16777216.0, kTransUlp / 8388608.0 };
		constexpr ErrModel kExact{ 0.0, 0.0 };

		struct EEvents { size_t n = 0; };
		inline ErrVal ENew(EEvents& ev, double v, const ErrVal* a, double ca, const ErrVal* b, double cb, double event)
		{
			ErrVal r;
			r.v = v;
			r.g.assign(ev.n + (event != 0.0 ? 1u : 0u), 0.0);
			if (a) for (size_t i = 0; i < a->g.size(); ++i) r.g[i] += ca * a->g[i];
			if (b) for (size_t i = 0; i < b->g.size(); ++i) r.g[i] += cb * b->g[i];
			if (event != 0.0) r.g[ev.n++] = event;
			return r;
		}
		inline ErrVal EAdd(EEvents& ev, const ErrModel& m, const ErrVal& a, const ErrVal& b) { const double v = a.v + b.v; return ENew(ev, v, &a, 1.0, &b, 1.0, m.u * std::fabs(v)); }
		inline ErrVal ESub(EEvents& ev, const ErrModel& m, const ErrVal& a, const ErrVal& b) { const double v = a.v - b.v; return ENew(ev, v, &a, 1.0, &b, -1.0, m.u * std::fabs(v)); }
		// a * c with c a constant (dyadic: exact in fp32; otherwise its own rounding adds u |v|).
		inline ErrVal EMulC(EEvents& ev, const ErrModel& m, const ErrVal& a, double c, bool dyadic)
		{
			const double v = a.v * c;
			return ENew(ev, v, &a, c, nullptr, 0.0, m.u * std::fabs(v) * (dyadic ? 1.0 : 2.0));
		}
		inline ErrVal EConst(double c) { return { c, {} }; }   // the shader's constants here are dyadic (exact in fp32)
		inline ErrVal EDiv(EEvents& ev, const ErrModel& m, const ErrVal& a, const ErrVal& b)
		{
			const double v = a.v / b.v;
			return ENew(ev, v, &a, 1.0 / b.v, &b, -v / b.v, m.u * std::fabs(v));
		}
		inline ErrVal EPow(EEvents& ev, const ErrModel& m, const ErrVal& x, double y, bool yDyadic)
		{
			const double l = std::log2(x.v);
			const ErrVal lg = ENew(ev, l, &x, 1.0 / (x.v * std::log(2.0)), nullptr, 0.0, m.t * (std::max)(1.0, std::fabs(l)));
			const ErrVal z = EMulC(ev, m, lg, y, yDyadic);
			const double v = std::exp2(z.v);
			return ENew(ev, v, &z, v * std::log(2.0), nullptr, 0.0, m.t * std::fabs(v));
		}
		// ST 2084 with the shader's constants and operation order (in-range branch; the test pixels are strictly inside (0, 1)).
		constexpr double kPqM1 = 2610.0 / 16384.0, kPqM2 = 2523.0 / 4096.0 * 128.0;
		constexpr double kPqC1 = 3424.0 / 4096.0, kPqC2 = 2413.0 / 4096.0 * 32.0, kPqC3 = 2392.0 / 4096.0 * 32.0;
		inline ErrVal EPqToLin(EEvents& ev, const ErrModel& m, const ErrVal& a)
		{
			const ErrVal e = EPow(ev, m, a, 1.0 / kPqM2, false);
			const ErrVal num = ESub(ev, m, e, EConst(kPqC1));
			const ErrVal den = ESub(ev, m, EConst(kPqC2), EMulC(ev, m, e, kPqC3, true));
			return EPow(ev, m, EDiv(ev, m, num, den), 1.0 / kPqM1, false);
		}
		inline ErrVal ELinToPq(EEvents& ev, const ErrModel& m, const ErrVal& l)
		{
			const ErrVal p = EPow(ev, m, l, kPqM1, true);
			const ErrVal num = EAdd(ev, m, EConst(kPqC1), EMulC(ev, m, p, kPqC2, true));
			const ErrVal den = EAdd(ev, m, EConst(1.0), EMulC(ev, m, p, kPqC3, true));
			return EPow(ev, m, EDiv(ev, m, num, den), kPqM2, true);
		}
		// One matrix row: sum_k c_k x_k / scale (the shader's integer rows / 4096 or its decimal dot products).
		inline ErrVal ERow(EEvents& ev, const ErrModel& m, const double c[3], const ErrVal x[3], double scale, bool dyadic)
		{
			ErrVal s = EMulC(ev, m, x[0], c[0], dyadic);
			s = EAdd(ev, m, s, EMulC(ev, m, x[1], c[1], dyadic));
			s = EAdd(ev, m, s, EMulC(ev, m, x[2], c[2], dyadic));
			return scale == 1.0 ? s : EMulC(ev, m, s, 1.0 / scale, true);
		}
		inline void ERgbToIctcp(EEvents& ev, const ErrModel& m, const ErrVal rgb[3], ErrVal ictcp[3])
		{
			static const double kToLms[3][3] = { { 1688.0, 2146.0, 262.0 }, { 683.0, 2951.0, 462.0 }, { 99.0, 309.0, 3688.0 } };
			static const double kToIctcp[3][3] = { { 2048.0, 2048.0, 0.0 }, { 6610.0, -13613.0, 7003.0 }, { 17933.0, -17390.0, -543.0 } };
			const ErrVal lin[3] = { EPqToLin(ev, m, rgb[0]), EPqToLin(ev, m, rgb[1]), EPqToLin(ev, m, rgb[2]) };
			ErrVal lms[3], lmsPq[3];
			for (int r = 0; r < 3; ++r) lms[r] = ERow(ev, m, kToLms[r], lin, 4096.0, true);
			for (int r = 0; r < 3; ++r) lmsPq[r] = ELinToPq(ev, m, lms[r]);
			for (int r = 0; r < 3; ++r) ictcp[r] = ERow(ev, m, kToIctcp[r], lmsPq, 4096.0, true);
		}
		inline void EIctcpToRgb(EEvents& ev, const ErrModel& m, const ErrVal ictcp[3], ErrVal rgb[3])
		{
			static const double kToLms[3][3] = { { 1.0, 0.0086090370, 0.1110296250 }, { 1.0, -0.0086090370, -0.1110296250 },
				{ 1.0, 0.5600313357, -0.3206271750 } };
			static const double kToRgb[3][3] = { { 3.4366066943, -2.5064521187, 0.0698454243 },
				{ -0.7913295556, 1.9836004518, -0.1922708962 }, { -0.0259498997, -0.0989137147, 1.1248636144 } };
			ErrVal lmsPq[3], lms[3], lin[3];
			for (int r = 0; r < 3; ++r) lmsPq[r] = ERow(ev, m, kToLms[r], ictcp, 1.0, false);
			for (int r = 0; r < 3; ++r) lms[r] = EPqToLin(ev, m, lmsPq[r]);
			for (int r = 0; r < 3; ++r) lin[r] = ERow(ev, m, kToRgb[r], lms, 1.0, false);
			for (int r = 0; r < 3; ++r) rgb[r] = ELinToPq(ev, m, lin[r]);
		}
		inline double EBound(const ErrVal& x) { double s = 0.0; for (double g : x.g) s += std::fabs(g); return s; }
		// The bound on |Ct_out - Ct_pass| and |Cp_out - Cp_pass| of one RGB-mode pixel: rgbPass is the exact stored input
		// entering the hook (checked bit-exact against rgbIn in fp32 or whole-frame RNE/RTZ binary16), iOut the debanded
		// intensity the shader wrote (its own mix: one rounding event of 3 u |I|). When output16 is true (rgba16f FBO),
		// the output store error is HalfUlpBinary16 (0.5 ULP, RNE) or 2 * HalfUlpBinary16 (1.0 ULP, D3D11 RTZ).
		inline double HalfUlpBinary16(double v)
		{
			if (v == 0.0) return std::ldexp(1.0, -25);   // binary16 subnormal half-ULP = 0.5 * 2^-24
			int e = 0;
			std::frexp(std::fabs(v), &e);   // |v| in [2^(e-1), 2^e)
			return 0.5 * std::ldexp(1.0, (std::max)(e - 1, -14) - 10);
		}
		inline float ToBinary16(float v, bool nearestEven)
		{
			if (v == 0.0f) return v;
			int e = 0;
			std::frexp(std::fabs(v), &e);
			const double spacing = std::ldexp(1.0, (std::max)(e - 1, -14) - 10);
			const double q = static_cast<double>(v) / spacing;
			return static_cast<float>((nearestEven ? std::nearbyint(q) : std::trunc(q)) * spacing);
		}
		inline std::array<double, 2> RgbModeChromaDriftBound(const double rgbPass[3], double iOut, bool output16, bool outputRtz)
		{
			EEvents ev;
			ErrVal in[3] = { { rgbPass[0], {} }, { rgbPass[1], {} }, { rgbPass[2], {} } };
			ErrVal fwd[3];
			ERgbToIctcp(ev, kGpuFp32, in, fwd);
			const ErrVal iv{ iOut, {} };
			const ErrVal back[3] = { ENew(ev, iOut, &iv, 1.0, nullptr, 0.0, 3.0 * kGpuFp32.u * std::fabs(iOut)), fwd[1], fwd[2] };
			ErrVal out[3];
			EIctcpToRgb(ev, kGpuFp32, back, out);
			const double b16Mul = outputRtz ? 2.0 : 1.0;   // RTZ: 1.0 ULP = 2 * HalfUlpBinary16; RNE: 0.5 ULP
			for (ErrVal& o : out) o = ENew(ev, o.v, &o, 1.0, nullptr, 0.0, output16 ? (b16Mul * HalfUlpBinary16(o.v)) : kGpuFp32.u * std::fabs(o.v));   // the store
			ErrVal measured[3];
			ERgbToIctcp(ev, kExact, out, measured);
			return { { EBound(measured[1]), EBound(measured[2]) } };
		}

		// RAII guards for libplacebo textures, parsed hooks, and log capture so assertions never leak device state.
		struct ScopedTex
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			~ScopedTex()
			{
				if (gpu && tex)
					pl_tex_destroy(gpu, &tex);
			}
		};

		struct ScopedHook
		{
			const pl_hook* hook = nullptr;
			~ScopedHook()
			{
				if (hook)
					pl_mpv_user_shader_destroy(&hook);
			}
		};

		struct ScopedLogCapture
		{
			TargetLutGpuFixture* fixture = nullptr;
			ScopedLogCapture(TargetLutGpuFixture& f, std::string& sink) : fixture(&f)
			{
				fixture->CaptureLog(&sink);
			}
			~ScopedLogCapture()
			{
				if (fixture)
					fixture->CaptureLog(nullptr);
			}
		};

		inline pl_frame MakeFloatRgbFrame(pl_tex tex, enum pl_color_primaries prim, enum pl_color_transfer trc)
		{
			pl_frame f{};
			f.num_planes = 1;
			f.planes[0].texture = tex;
			f.planes[0].components = 4;
			f.planes[0].component_mapping[0] = 0;
			f.planes[0].component_mapping[1] = 1;
			f.planes[0].component_mapping[2] = 2;
			f.planes[0].component_mapping[3] = 3;
			f.repr.sys = PL_COLOR_SYSTEM_RGB;
			f.repr.levels = PL_COLOR_LEVELS_FULL;
			f.color.primaries = prim;
			f.color.transfer = trc;
			return f;
		}

		inline void LoadBundledHook(TargetLutGpuFixture& fixture, const char* fileName,
			enum pl_hook_stage expectedStage, ScopedHook& out)
		{
			const std::string source = LoadBundledShader(fileName);
			const std::wstring wName(fileName, fileName + std::strlen(fileName));
			Assert::IsFalse(source.empty(), (L"Bundled shader not found: " + wName).c_str());
			out.hook = pl_mpv_user_shader_parse(fixture.Gpu(), source.data(), source.size());
			Assert::IsNotNull(out.hook, (L"libplacebo rejected bundled shader: " + wName).c_str());
			Assert::IsTrue((out.hook->stages & expectedStage) != 0,
				(L"Bundled shader did not bind expected hook stage: " + wName).c_str());
		}

		inline void SetHookFloatParam(const pl_hook* hook, const char* name, double value)
		{
			const std::wstring wName(name, name + std::strlen(name));
			Assert::IsTrue(CustomHookChain::SetHookParameter(hook, name, value),
				(L"SetHookParameter failed for " + wName).c_str());
		}

		inline void BindPreDebandUniforms(const pl_hook* hook, bool active, double thresholdNorm,
			double radius, bool grainGuard, bool ictcpInput)
		{
			SetHookFloatParam(hook, "dm_deband_active", active ? 1.0 : 0.0);
			SetHookFloatParam(hook, "dm_deband_thr", thresholdNorm);
			SetHookFloatParam(hook, "dm_deband_radius", radius);
			SetHookFloatParam(hook, "dm_deband_grain_guard", grainGuard ? 1.0 : 0.0);
			SetHookFloatParam(hook, "dm_deband_ictcp_input", ictcpInput ? 1.0 : 0.0);
		}

		inline void BindNeutralDvTrims(const pl_hook* trimsHook, double targetPeakNits)
		{
			SetHookFloatParam(trimsHook, "dv_slope", 1.0);
			SetHookFloatParam(trimsHook, "dv_offset", 0.0);
			SetHookFloatParam(trimsHook, "dv_power", 1.0);
			SetHookFloatParam(trimsHook, "dv_chroma_weight", 0.0);
			SetHookFloatParam(trimsHook, "dv_sat_gain", 1.0);
			SetHookFloatParam(trimsHook, "dv_signal_pq", 1.0);
			SetHookFloatParam(trimsHook, "dv_peak_nits", targetPeakNits);
			SetHookFloatParam(trimsHook, "dv_peak_pq", DvMath::PqFromNits(targetPeakNits));
			SetHookFloatParam(trimsHook, "dv_near_black_nits", DvMath::NitsFromPq(64.0 / kCode12Max));
			SetHookFloatParam(trimsHook, "dv_ext", 0.0);
			SetHookFloatParam(trimsHook, "dv_rotate", 0.0);
			const auto spaceParams = DvDolbyStyle::ShaderParameters(true, pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020));
			for (const auto& kv : spaceParams)
				SetHookFloatParam(trimsHook, kv.first, kv.second);
		}

		// Renders an RGBA32F image 1:1 through a single hook into an RGBA32F target with float32 FBOs
		// and identical source/target colour space so only the hook acts.
		inline std::vector<float> RenderRgba32fWithHook(
			TargetLutGpuFixture& fixture,
			int width,
			int height,
			const std::vector<float>& rgbaIn,
			const pl_hook* hook,
			enum pl_color_primaries primaries,
			enum pl_color_transfer transfer)
		{
			Assert::AreEqual(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u, rgbaIn.size());
			pl_gpu gpu = fixture.Gpu();
			const pl_fmt fmt32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, static_cast<enum pl_fmt_caps>(
				PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmt32, L"No host-readable RGBA32F format is available");

			ScopedTex src{ gpu, nullptr };
			pl_tex_params sp{};
			sp.w = width;
			sp.h = height;
			sp.format = fmt32;
			sp.sampleable = true;
			sp.initial_data = rgbaIn.data();
			src.tex = pl_tex_create(gpu, &sp);
			Assert::IsNotNull(src.tex, L"Failed to create RGBA32F source texture");

			ScopedTex dst{ gpu, nullptr };
			pl_tex_params dp{};
			dp.w = width;
			dp.h = height;
			dp.format = fmt32;
			dp.renderable = true;
			dp.host_readable = true;
			dst.tex = pl_tex_create(gpu, &dp);
			Assert::IsNotNull(dst.tex, L"Failed to create RGBA32F target texture");

			pl_frame image = MakeFloatRgbFrame(src.tex, primaries, transfer);
			pl_frame out = MakeFloatRgbFrame(dst.tex, primaries, transfer);
			pl_render_params params = pl_render_fast_params;
			params.dither_params = nullptr;
			params.error_diffusion = nullptr;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
			params.fbo_float32 = true;
#endif
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
			params.output_fbo_float32 = true;
#endif
			if (hook)
			{
				params.hooks = &hook;
				params.num_hooks = 1;
			}
			Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &out, &params), L"pl_render_image failed");
			pl_gpu_finish(gpu);

			std::vector<float> rgbaOut(rgbaIn.size(), 0.0f);
			pl_tex_transfer_params dl{};
			dl.tex = dst.tex;
			dl.ptr = rgbaOut.data();
			Assert::IsTrue(pl_tex_download(gpu, &dl), L"pl_tex_download failed");
			return rgbaOut;
		}

		inline void AssertAllRgbFinite(const std::vector<float>& rgba, const wchar_t* label)
		{
			for (size_t i = 0; i + 3 < rgba.size(); i += 4)
			{
				for (int c = 0; c < 3; ++c)
				{
					Assert::IsTrue(std::isfinite(rgba[i + static_cast<size_t>(c)]),
						(std::wstring(label) + L": non-finite output at pixel " + std::to_wstring(i / 4) +
							L" ch " + std::to_wstring(c)).c_str());
				}
			}
		}
	}

	// =========================================================================
	// Pure CPU policy & 12-bit tap-law tests (CF-DV P5)
	// =========================================================================
	TEST_CLASS(DmPreDebandPolicyTests)
	{
	public:
		TEST_METHOD(DefaultOffAndOriginalPathwayStayInactiveWithoutFallback)
		{
			Assert::IsTrue(DmPreDeband::ParseMode("off") == DmPreDeband::Mode::Off);
			Assert::IsTrue(DmPreDeband::ParseMode("") == DmPreDeband::Mode::Off);
			Assert::IsTrue(DmPreDeband::ParseMode("unexpected") == DmPreDeband::Mode::Off);
			Assert::IsTrue(DmPreDeband::ParseMode("auto") == DmPreDeband::Mode::Auto);

			// Shared baseline that would strongly activate pre-deband when enabled.
			DmPreDeband::Inputs base;
			base.dolbyVisionPicture = true;
			base.slotRuns = true;
			base.originalPathway = false;
			base.tapAvailable = true;
			base.qualityAvailable = true;
			base.effectiveBits = 8.0;
			base.bitrateQuality = 0.4;

			// 1. Default mode = "off": inactive, no fallback, unified "DV deband: off (" status.
			{
				DmPreDeband::Inputs in = base;
				Assert::AreEqual(std::string("off"), in.mode, L"default mode must be off");
				const DmPreDeband::Decision d = DmPreDeband::Decide(in);
				Assert::IsFalse(d.active, L"mode=off must stay inactive");
				Assert::IsFalse(d.fallbackEngaged, L"mode=off is user choice, never a fallback");
				Assert::AreEqual(0.0, d.thresholdCodes, 0.0);
				Assert::AreEqual(0.0, d.thresholdNorm, 0.0);
				Assert::IsTrue(StartsWith(d.status, "DV deband: off ("), L"unified off status prefix");
				const auto params = DmPreDeband::ShaderParameters(d, 1080, false);
				const double* activeParam = FindParam(params, "dm_deband_active");
				Assert::IsNotNull(activeParam, L"ShaderParameters must emit dm_deband_active");
				Assert::AreEqual(0.0, *activeParam, 0.0, L"inactive decision emits dm_deband_active = 0");
			}

			// 2. Original pathway with mode = "auto": inactive, NO fallback (even if tap/quality absent).
			{
				DmPreDeband::Inputs in = base;
				in.mode = "auto";
				in.originalPathway = true;
				const DmPreDeband::Decision d = DmPreDeband::Decide(in);
				Assert::IsFalse(d.active, L"originalPathway=true must stay inactive");
				Assert::IsFalse(d.fallbackEngaged, L"originalPathway=true must never engage fallback");
				Assert::IsTrue(StartsWith(d.status, "DV deband: off ("), L"originalPathway off status prefix");

				in.tapAvailable = false;
				in.qualityAvailable = false;
				const DmPreDeband::Decision dNoTap = DmPreDeband::Decide(in);
				Assert::IsFalse(dNoTap.active);
				Assert::IsFalse(dNoTap.fallbackEngaged, L"originalPathway stays off, never fallback");
				Assert::IsTrue(StartsWith(dNoTap.status, "DV deband: off ("));
			}

			// 3. Slot disabled or non-DV picture: inactive, no fallback.
			{
				DmPreDeband::Inputs slotOff = base;
				slotOff.mode = "auto";
				slotOff.slotRuns = false;
				const DmPreDeband::Decision dSlotOff = DmPreDeband::Decide(slotOff);
				Assert::IsFalse(dSlotOff.active);
				Assert::IsFalse(dSlotOff.fallbackEngaged);
				Assert::IsTrue(StartsWith(dSlotOff.status, "DV deband: off ("));

				DmPreDeband::Inputs nonDv = base;
				nonDv.mode = "auto";
				nonDv.dolbyVisionPicture = false;
				const DmPreDeband::Decision dNonDv = DmPreDeband::Decide(nonDv);
				Assert::IsFalse(dNonDv.active);
				Assert::IsFalse(dNonDv.fallbackEngaged);
				Assert::IsTrue(StartsWith(dNonDv.status, "DV deband: off ("));
			}

			// Mandatory in-test negative control: exact same inputs with mode="auto" and originalPathway=false
			// MUST activate with a strictly positive 12-bit threshold and normalized threshold == codes / 4095.
			{
				DmPreDeband::Inputs activeIn = base;
				activeIn.mode = "auto";
				activeIn.originalPathway = false;
				const DmPreDeband::Decision d = DmPreDeband::Decide(activeIn);
				Assert::IsTrue(d.active, L"Negative control: mode=auto on banded DV picture must activate");
				Assert::IsFalse(d.fallbackEngaged, L"Active decision must not engage fallback");
				Assert::IsTrue(d.thresholdCodes > 0.0, L"Active decision must produce positive thresholdCodes");
				Assert::AreEqual(d.thresholdCodes / kCode12Max, d.thresholdNorm, 1e-12,
					L"thresholdNorm must equal thresholdCodes / 4095.0");
				Assert::IsFalse(StartsWith(d.status, "DV deband: off ("), L"Active status must not say off");

				const auto paramsRgb = DmPreDeband::ShaderParameters(d, 1080, false);
				const double* pActive = FindParam(paramsRgb, "dm_deband_active");
				const double* pThr = FindParam(paramsRgb, "dm_deband_thr");
				const double* pRad = FindParam(paramsRgb, "dm_deband_radius");
				const double* pGuard = FindParam(paramsRgb, "dm_deband_grain_guard");
				const double* pIctcp = FindParam(paramsRgb, "dm_deband_ictcp_input");
				Assert::IsTrue(pActive && pThr && pRad && pGuard && pIctcp,
					L"ShaderParameters must publish all five dm_deband_* uniforms");
				Assert::AreEqual(1.0, *pActive, 0.0);
				Assert::AreEqual(d.thresholdNorm, *pThr, 1e-12);
				Assert::IsTrue(*pRad > 0.0);
				Assert::AreEqual(1.0, *pGuard, 0.0);
				Assert::AreEqual(0.0, *pIctcp, 0.0);

				const auto paramsIctcp = DmPreDeband::ShaderParameters(d, 1080, true);
				const double* pIctcpOn = FindParam(paramsIctcp, "dm_deband_ictcp_input");
				Assert::IsNotNull(pIctcpOn);
				Assert::AreEqual(1.0, *pIctcpOn, 0.0);
			}
		}

		TEST_METHOD(AbsentTapOrQualityShowsVisibleStatusAndEngagesFallback)
		{
			DmPreDeband::Inputs base;
			base.dolbyVisionPicture = true;
			base.slotRuns = true;
			base.originalPathway = false;
			base.mode = "auto";
			base.effectiveBits = 8.0;
			base.bitrateQuality = 0.4;

			// Case 1: tap absent -> inactive, visible fallback mentioning tap / no private decode.
			// SW-REPAIR DB-11: tapAvailable is only "source colour depth >= 12" at its one writer (CoreSegments.inl), so the
			// text now says what is checked; the exact pinned reason / status replace the loose "tap" / "no private decode"
			// search (the old "D5 12-bit tap absent (no private decode)" text matched it). RED at e25669215 (old text).
			{
				DmPreDeband::Inputs in = base;
				in.tapAvailable = false;
				in.qualityAvailable = true;
				const DmPreDeband::Decision d = DmPreDeband::Decide(in);
				Assert::IsFalse(d.active, L"absent tap must not activate pre-deband");
				Assert::IsTrue(d.fallbackEngaged, L"absent tap must engage visible fallback");
				Assert::IsFalse(d.reason.empty(), L"absent tap must carry explicit reason");
				Assert::IsTrue(StartsWith(d.status, "DV deband: off ("), L"unified off status prefix");
				Assert::AreEqual(std::string("source depth below 12 bits (no 12-bit decode tap)"), d.reason,
					L"DB-11: the reason names the depth check");
				Assert::AreEqual(std::string("DV deband: off (source depth below 12 bits; no 12-bit decode tap)"), d.status,
					L"DB-11: the status names the depth check");
			}

			// Case 2: tap present, P14 quality absent -> inactive, visible fallback mentioning P14.
			{
				DmPreDeband::Inputs in = base;
				in.tapAvailable = true;
				in.qualityAvailable = false;
				const DmPreDeband::Decision d = DmPreDeband::Decide(in);
				Assert::IsFalse(d.active, L"absent P14 quality must not activate pre-deband");
				Assert::IsTrue(d.fallbackEngaged, L"absent P14 quality must engage visible fallback");
				Assert::IsFalse(d.reason.empty(), L"absent P14 quality must carry explicit reason");
				Assert::IsTrue(StartsWith(d.status, "DV deband: off ("), L"unified off status prefix");
				const std::string lowerStatus = ToLowerAscii(d.status);
				Assert::IsTrue(lowerStatus.find("p14") != std::string::npos,
					L"absent quality status must visibly mention P14");
			}

			// Case 3: both absent -> still visible fallback, never silent.
			{
				DmPreDeband::Inputs in = base;
				in.tapAvailable = false;
				in.qualityAvailable = false;
				const DmPreDeband::Decision d = DmPreDeband::Decide(in);
				Assert::IsFalse(d.active);
				Assert::IsTrue(d.fallbackEngaged);
				Assert::IsTrue(StartsWith(d.status, "DV deband: off ("));
				// DB-11: the depth check comes first (Decide), so both-absent shows the depth text.
				Assert::AreEqual(std::string("DV deband: off (source depth below 12 bits; no 12-bit decode tap)"), d.status,
					L"DB-11: both absent shows the depth text first");
			}

			// Mandatory in-test negative control: exact same inputs with BOTH tapAvailable=true and
			// qualityAvailable=true clears fallbackEngaged and activates pre-deband.
			{
				DmPreDeband::Inputs in = base;
				in.tapAvailable = true;
				in.qualityAvailable = true;
				const DmPreDeband::Decision d = DmPreDeband::Decide(in);
				Assert::IsTrue(d.active, L"Negative control: tap+quality present must activate");
				Assert::IsFalse(d.fallbackEngaged, L"Negative control: tap+quality present clears fallback");
				Assert::IsTrue(d.thresholdCodes > 0.0);
				Assert::AreEqual(d.thresholdCodes / kCode12Max, d.thresholdNorm, 1e-12);
				Assert::IsFalse(StartsWith(d.status, "DV deband: off ("));
			}
		}

		// SW-REPAIR DB-11 (lows-repair-colour-plan.md s4): the status of a 10-bit vs a 12-bit DV source. The one writer of
		// Inputs::tapAvailable (CoreSegments.inl, DmPreDeband inputs) sets it from the picture's colour depth >= 12 and a
		// present plane only, so "D5 12-bit tap absent (no private decode)" claimed a check that is not made. The pinned texts
		// say what is checked. The 10-bit row is the input that writer produces for a 10-bit source (tapAvailable false);
		// the 12-bit rows are what it produces for a 12-bit source (tapAvailable true).
		// RED at e25669215: the 10-bit status is the old "D5 12-bit tap absent; no private decode" text.
		// Negative control: a 12-bit source never shows the depth text: active with P14, the P14 reason without it.
		TEST_METHOD(TenBitSourceShowsTheDepthStatusAndTwelveBitNeverDoes)
		{
			DmPreDeband::Inputs base;
			base.dolbyVisionPicture = true;
			base.slotRuns = true;
			base.originalPathway = false;
			base.mode = "auto";
			base.qualityAvailable = true;
			base.effectiveBits = 8.0;
			base.bitrateQuality = 0.4;
			const std::string depthReason = "source depth below 12 bits (no 12-bit decode tap)";
			const std::string depthStatus = "DV deband: off (source depth below 12 bits; no 12-bit decode tap)";

			DmPreDeband::Inputs tenBit = base;
			tenBit.tapAvailable = false;   // 10-bit source: colour depth 10 < 12 at the writer
			const DmPreDeband::Decision d10 = DmPreDeband::Decide(tenBit);
			Assert::IsFalse(d10.active, L"DB-11: a 10-bit source does not run the 12-bit pre-deband");
			Assert::IsTrue(d10.fallbackEngaged, L"DB-11: the 10-bit downgrade stays visible (fallback engaged)");
			Assert::AreEqual(depthReason, d10.reason, L"DB-11: 10-bit reason names the depth check");
			Assert::AreEqual(depthStatus, d10.status, L"DB-11: 10-bit status names the depth check");

			DmPreDeband::Inputs twelveBit = base;
			twelveBit.tapAvailable = true;   // 12-bit source: colour depth 12 >= 12 at the writer
			const DmPreDeband::Decision d12 = DmPreDeband::Decide(twelveBit);
			Assert::IsTrue(d12.active, L"control: a 12-bit source with P14 quality activates");
			Assert::IsTrue(StartsWith(d12.status, "DV deband: active ("), L"control: 12-bit active status");
			Assert::IsTrue(d12.status.find("below 12 bits") == std::string::npos, L"control: 12-bit never shows the depth text");

			DmPreDeband::Inputs twelveNoP14 = twelveBit;
			twelveNoP14.qualityAvailable = false;
			const DmPreDeband::Decision d12q = DmPreDeband::Decide(twelveNoP14);
			Assert::IsTrue(d12q.fallbackEngaged, L"control: 12-bit without P14 is a visible fallback");
			Assert::IsTrue(d12q.reason != depthReason && d12q.status != depthStatus,
				L"control: 12-bit without P14 shows the P14 reason, not the depth text");
		}

		TEST_METHOD(TapLawRoundTripsAll4096TwelveBitCodes)
		{
			for (uint16_t c = 0; c <= 4095u; ++c)
			{
				const uint16_t shifted = DmPreDeband::Tap16FromCode12(c);
				Assert::AreEqual(static_cast<unsigned int>(c << 4), static_cast<unsigned int>(shifted),
					L"Tap16FromCode12 must place 12-bit code in MSBs (c << 4)");
				Assert::AreEqual(static_cast<unsigned int>(c),
					static_cast<unsigned int>(DmPreDeband::TapCode12FromIntensity16(shifted)),
					L"TapCode12FromIntensity16 must round-trip every 12-bit code");
				// Lower 4 padding bits must not perturb the 12-bit code.
				Assert::AreEqual(static_cast<unsigned int>(c),
					static_cast<unsigned int>(DmPreDeband::TapCode12FromIntensity16(static_cast<uint16_t>(shifted | 0x000Fu))),
					L"low 4 bits must shift out cleanly");
				// High 4 out-of-range bits above 12-bit must be masked cleanly by Tap16FromCode12.
				Assert::AreEqual(static_cast<unsigned int>(c << 4),
					static_cast<unsigned int>(DmPreDeband::Tap16FromCode12(static_cast<uint16_t>(c | 0xF000u))),
					L"Tap16FromCode12 must mask to 12 bits");
			}

			// Mandatory in-test negative control: 10-bit truncation (c & 0x0FFCu) << 4 on the exact
			// same 4096 codes destroys 3 out of every 4 codes (exact 3072 lost codes).
			int lost10Bit = 0;
			for (uint16_t c = 0; c <= 4095u; ++c)
			{
				const uint16_t truncated10 = static_cast<uint16_t>((c & 0x0FFCu) << 4);
				if (DmPreDeband::TapCode12FromIntensity16(truncated10) != c)
					++lost10Bit;
			}
			Assert::AreEqual(3072, lost10Bit,
				L"Negative control: 10-bit truncation loses exactly 3072 of 4096 twelve-bit codes");
		}

		TEST_METHOD(FlippedCropActiveRectAndNonFiniteThresholdSanitization)
		{
			// Bottom-up flipped crop (cropY1 < cropY0: (0, 940, 1920, 140)) must resolve identically
			// to top-down crop (0, 140, 1920, 940) rather than falling back to [0, 1].
			const DmPreDeband::ActiveRect flippedY = DmPreDeband::IntersectNormalizedActiveRect(
				0.0, 940.0, 1920.0, 140.0,
				false, 0, 0, 0, 0, 0, 0,
				1920, 1080);
			const DmPreDeband::ActiveRect normalY = DmPreDeband::IntersectNormalizedActiveRect(
				0.0, 140.0, 1920.0, 940.0,
				false, 0, 0, 0, 0, 0, 0,
				1920, 1080);
			Assert::AreEqual(0.0, flippedY.x0, 1e-12);
			Assert::AreEqual(140.0 / 1080.0, flippedY.y0, 1e-12, L"flipped cropY1 < cropY0 must preserve top bar y0");
			Assert::AreEqual(1.0, flippedY.x1, 1e-12);
			Assert::AreEqual(940.0 / 1080.0, flippedY.y1, 1e-12, L"flipped cropY1 < cropY0 must preserve bottom bar y1");
			Assert::AreEqual(normalY.y0, flippedY.y0, 1e-12);
			Assert::AreEqual(normalY.y1, flippedY.y1, 1e-12);

			// Flipped crop intersected with a tighter trusted active rect.
			const DmPreDeband::ActiveRect flippedWithTrust = DmPreDeband::IntersectNormalizedActiveRect(
				1800.0, 940.0, 120.0, 140.0,
				true, 160, 160, 1760, 920, 1920, 1080,
				1920, 1080);
			Assert::AreEqual(160.0 / 1920.0, flippedWithTrust.x0, 1e-12);
			Assert::AreEqual(160.0 / 1080.0, flippedWithTrust.y0, 1e-12);
			Assert::AreEqual(1760.0 / 1920.0, flippedWithTrust.x1, 1e-12);
			Assert::AreEqual(920.0 / 1080.0, flippedWithTrust.y1, 1e-12);

			// Negative control: unset zero crop (0, 0, 0, 0) without trusted rect keeps full [0, 1] active rect.
			const DmPreDeband::ActiveRect unsetCrop = DmPreDeband::IntersectNormalizedActiveRect(
				0.0, 0.0, 0.0, 0.0,
				false, 0, 0, 0, 0, 0, 0,
				1920, 1080);
			Assert::AreEqual(0.0, unsetCrop.x0, 0.0);
			Assert::AreEqual(0.0, unsetCrop.y0, 0.0);
			Assert::AreEqual(1.0, unsetCrop.x1, 0.0);
			Assert::AreEqual(1.0, unsetCrop.y1, 0.0);

			// Non-finite or non-positive thresholdNorm in ShaderParameters must sanitize dm_deband_thr to 0.0.
			for (double badThr : {
				std::numeric_limits<double>::quiet_NaN(),
				std::numeric_limits<double>::infinity(),
				-std::numeric_limits<double>::infinity(),
				-0.05,
				0.0 })
			{
				DmPreDeband::Decision bad;
				bad.active = true;
				bad.thresholdNorm = badThr;
				const auto params = DmPreDeband::ShaderParameters(bad, 1080, true, flippedY);
				const double* pThr = FindParam(params, "dm_deband_thr");
				Assert::IsNotNull(pThr);
				Assert::IsTrue(std::isfinite(*pThr), L"dm_deband_thr must always be finite");
				Assert::AreEqual(0.0, *pThr, 0.0, L"non-finite or <= 0 thresholdNorm must sanitize to 0.0");
			}

			// Negative control: positive finite thresholdNorm on active Decision passes through unchanged.
			DmPreDeband::Decision good;
			good.active = true;
			good.thresholdNorm = 0.025;
			const auto goodParams = DmPreDeband::ShaderParameters(good, 1080, true, flippedY);
			const double* pGoodThr = FindParam(goodParams, "dm_deband_thr");
			Assert::IsNotNull(pGoodThr);
			Assert::AreEqual(0.025, *pGoodThr, 1e-12);
		}

		TEST_METHOD(CropRelativeActiveRectAndThresholdCeilingGuards)
		{
			// 1. [S-P0-1] 2.39:1 4K letterbox {0, 276, 3840, 1884} already cropped by renderImage.crop -> [0, 1] (zero double-crop).
			const DmPreDeband::ActiveRect autoCropped = DmPreDeband::IntersectNormalizedActiveRectInCrop(
				0.0, 276.0, 3840.0, 1884.0,
				true, 0, 276, 0, 276,
				true, 0, 276, 3840, 1884, 3840, 2160,
				3840, 2160);
			Assert::AreEqual(0.0, autoCropped.x0, 0.0);
			Assert::AreEqual(0.0, autoCropped.y0, 0.0, L"auto-cropped 2.39:1 top edge must be 0.0 (no double-clamping)");
			Assert::AreEqual(1.0, autoCropped.x1, 0.0);
			Assert::AreEqual(1.0, autoCropped.y1, 0.0, L"auto-cropped 2.39:1 bottom edge must be 1.0 (no double-clamping)");

			// Same-input uncropped full-raster negative control {0, 0, 3840, 2160} clamps top/bottom 276 px bars.
			const DmPreDeband::ActiveRect uncropped = DmPreDeband::IntersectNormalizedActiveRectInCrop(
				0.0, 0.0, 3840.0, 2160.0,
				true, 0, 276, 0, 276,
				true, 0, 276, 3840, 1884, 3840, 2160,
				3840, 2160);
			Assert::AreEqual(276.0 / 2160.0, uncropped.y0, 1e-12);
			Assert::AreEqual(1884.0 / 2160.0, uncropped.y1, 1e-12);

			// Asymmetric partial bottom-subtitle crop {0, 276, 3840, 2000} -> (0.0, 1608/1724), and flipped crop {0, 2000, 3840, 276} -> (116/1724, 1.0).
			const DmPreDeband::ActiveRect partialSub = DmPreDeband::IntersectNormalizedActiveRectInCrop(
				0.0, 276.0, 3840.0, 2000.0,
				true, 0, 276, 0, 276,
				false, 0, 0, 0, 0, 0, 0,
				3840, 2160);
			Assert::AreEqual(0.0, partialSub.y0, 0.0);
			Assert::AreEqual(1608.0 / 1724.0, partialSub.y1, 1e-12);
			const DmPreDeband::ActiveRect partialFlipped = DmPreDeband::IntersectNormalizedActiveRectInCrop(
				0.0, 2000.0, 3840.0, 276.0,
				true, 0, 276, 0, 276,
				false, 0, 0, 0, 0, 0, 0,
				3840, 2160);
			Assert::AreEqual(116.0 / 1724.0, partialFlipped.y0, 1e-12);
			Assert::AreEqual(1.0, partialFlipped.y1, 0.0);

			// 2. [S-P2-1] Sparse fade-to-black effectiveBits = 1.0 caps thresholdCodes at 48.0 (3 x 8-bit steps in 12-bit), leaving 8-bit untouched.
			DmPreDeband::Inputs sparse;
			sparse.dolbyVisionPicture = true;
			sparse.slotRuns = true;
			sparse.mode = "auto";
			sparse.tapAvailable = true;
			sparse.qualityAvailable = true;
			sparse.effectiveBits = 1.0;
			sparse.bitrateQuality = 0.5;
			const DmPreDeband::Decision dSparse = DmPreDeband::Decide(sparse);
			Assert::IsTrue(dSparse.active);
			Assert::AreEqual(48.0, dSparse.thresholdCodes, 1e-12, L"sparse low effectiveBits must cap at 48/4095 codes");
			Assert::AreEqual(48.0 / kCode12Max, dSparse.thresholdNorm, 1e-12);

			sparse.effectiveBits = 8.0;
			sparse.bitrateQuality = 0.4;
			const DmPreDeband::Decision dEight = DmPreDeband::Decide(sparse);
			Assert::AreEqual(24.0, dEight.thresholdCodes, 1e-12, L"normal 8-bit-in-12-bit threshold (24 codes) stays untouched");
		}
	};

	// P-REPAIR R-E5 (prepair-spec.md E5): helpers for the banded BTB / WTW staircase hardening tests below.
	namespace
	{
		// SW-COLOUR S05 N12: the achromatic-neutral bound of the 4096-code ramp
		// (TwelveBitMonotonic4096CodeRampAtPreOutputWithFloat32Fbo), derived PER CODE instead of one flat bound.
		// - The hook's fp32 arithmetic (identical on both lanes: the same DV trims.glsl): dv_lms / dv_ilms with
		//   ||dv_ilms||_inf = 6.0145 plus the PQ pow ULP between two channels: 5e-5 under IEEE fp32 pow (WARP), raised
		//   2026-12-09 to the derived D3D11 SM5.0 SFU bound 7.201e-5 (hardware pow = exp2/log2, 2^-21; see RampNeutralBound).
		// - The FBO storage: rgba32f (Beta, PL_RENDER_PARAMS_*FBO_FLOAT32): one binary32 ULP(v) <= 2^-24 for v < 1, inside
		//   the fp32 term above, so the Beta bound is the hook term alone. rgba16f (standard libplacebo-360): two channels of a
		//   neutral pixel round to the same or to adjacent binary16 values: <= 1 binary16 ULP(v), v the larger channel.
		//   The hook is a near-identity on neutral pixels (neutral trims, identity tone curve), so its output lands back
		//   on those grid values and the output FBO's rounding adds no further step.
		// The old standard-lane bound, (1/2048) + 1e-4, used the binary16 ULP of [0.5, 1) for every code: about 9x the
		// derived bound at low codes, loose enough to pass a whole 12-bit code (1/4095 = 2.44e-4) of chroma there.
		inline float Binary16Ulp(float v)
		{
			const float a = std::fabs(v);
			if (a < 6.103515625e-05f)   // below the smallest binary16 normal (2^-14): the subnormal spacing 2^-24
				return 5.9604644775390625e-08f;
			int e = 0;
			(void)std::frexp(a, &e);    // a = m 2^e, m in [0.5, 1): floor(log2 a) = e - 1, ULP = 2^(e - 1 - 10)
			return std::ldexp(1.0f, e - 11);
		}

		inline float RampNeutralBound(float v)
		{
			// Owner-approved 2026-12-09 (logged for Claude Code assessment; replaces the flat 5e-5 that the RTX 3050 Ti exceeded at
			// c = 2310 by dRG = 5.2e-5 even with the vpv_identity_pq_passthrough opt-in on): DV trims.glsl encodes / decodes PQ with
			// GLSL pow() (trims.glsl:474-483), which D3D11 SM5.0 hardware lowers to the SFU exp2(y * log2(x)) with a 21-bit
			// mantissa (2^-21; WARP evaluates IEEE-754 fp32 on the CPU, which is why WARP stayed under 5e-5). Across two PQ
			// round-trips (tone-mapping LUT + DV trims.glsl) and two channels through dv_ilms (||dv_ilms||_inf = 6.0145, PQ
			// inverse-m1 = 16384/2610 = 6.2774):
			//   4 * 6.0145 * (16384 / 2610) * 2^-21 = 7.201e-5 (still >3x below one 12-bit code 1/4095 = 2.442e-4).
			constexpr float kSm5SfuUlp = 1.0f / 2097152.0f;
			constexpr float kDvIlmsInfNorm = 6.0145f;
			constexpr float kPqInvM1 = 16384.0f / 2610.0f;
			constexpr float kFp32HookError = 4.0f * kDvIlmsInfNorm * kPqInvM1 * kSm5SfuUlp;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32) && defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
			(void)v;
			return kFp32HookError;
#else
			return Binary16Ulp(v) + kFp32HookError;
#endif
		}

		// The shader's 4-tap ring of pixel (px, py) (vp_dm_pre_deband.glsl hook(): the VpDebander hash), in pixel units.
		struct RingTaps
		{
			double x[4] = {};
			double y[4] = {};
		};

		inline RingTaps RingTapsAt(int px, int py, double radius)
		{
			uint32_t h = static_cast<uint32_t>(px) * 1973u + static_cast<uint32_t>(py) * 9277u + 26699u;
			h = (h ^ (h >> 13u)) * 1540483477u;
			h ^= h >> 15u;
			const double r1 = static_cast<double>(h & 65535u) / 65535.0;
			const double r2 = static_cast<double>(h >> 16u) / 65535.0;
			const double d = 1.0 + (radius - 1.0) * r1;
			const double ox = std::cos(r2 * 6.28318530718) * d;
			const double oy = std::sin(r2 * 6.28318530718) * d;
			const double cx = px + 0.5;
			const double cy = py + 0.5;
			RingTaps t;
			t.x[0] = cx + ox;
			t.y[0] = cy + oy;
			t.x[1] = cx - ox;
			t.y[1] = cy - oy;
			t.x[2] = cx - oy;
			t.y[2] = cy + ox;
			t.x[3] = cx + oy;
			t.y[3] = cy - ox;
			return t;
		}

		// [lo, hi] of the input values the output of pixel (x, y) may legally take: the pixel itself and the bilinear footprint of
		// each ring tap, widened by one texel on every side (a half-texel convention or fp32 tap position cannot fall outside it).
		// mix(I_c, I_avg, w) with w in [0, 1] and I_avg a mean of bilinear samples lies inside this range: no clip, no overshoot.
		inline void RingBounds(const std::vector<double>& plate, int w, int h, int x, int y, double radius, double& lo, double& hi)
		{
			lo = plate[static_cast<size_t>(y) * w + x];
			hi = lo;
			const RingTaps t = RingTapsAt(x, y, radius);
			for (int k = 0; k < 4; ++k)
			{
				const int ix = static_cast<int>(std::floor(t.x[k] - 0.5));
				const int iy = static_cast<int>(std::floor(t.y[k] - 0.5));
				for (int j = iy - 1; j <= iy + 2; ++j)
					for (int i = ix - 1; i <= ix + 2; ++i)
					{
						const double v = plate[static_cast<size_t>((std::max)(0, (std::min)(h - 1, j))) * w + (std::max)(0, (std::min)(w - 1, i))];
						lo = (std::min)(lo, v);
						hi = (std::max)(hi, v);
					}
			}
		}

		// The I value of an output pixel: channel 0 in ICtCp mode; R for the grey RGB plates (R = G = B = I there, since the L and M
		// rows of BT.2100's RGB -> LMS each sum to 1 and Ct = Cp = 0 for grey).
		struct StaircaseCheck
		{
			int outside = 0;      // outputs outside their ring neighbourhood (clip or overshoot)
			int changed = 0;      // outputs moved by more than the tolerance (the deband acted)
			int pinned = 0;       // outputs exactly at `pin` whose input was not
			int pinnedAlone = 0;  // ... and whose neighbourhood does not straddle the pin (a clip, never an average)
			int pixels = 0;
			double minOut = 1e9, maxOut = -1e9;
			double worstOutside = 0.0;
		};

		inline StaircaseCheck CheckStaircase(const std::vector<double>& plate, const std::vector<float>& out, int w, int h, int y0, int y1,
			double radius, double tol, double pin)
		{
			StaircaseCheck c;
			for (int y = y0; y < y1; ++y)
				for (int x = 0; x < w; ++x)
				{
					const size_t i = static_cast<size_t>(y) * w + x;
					const double v = out[i * 4u];
					double lo = 0.0, hi = 0.0;
					RingBounds(plate, w, h, x, y, radius, lo, hi);
					const double miss = (std::max)(lo - v, v - hi);
					if (miss > tol)
					{
						++c.outside;
						c.worstOutside = (std::max)(c.worstOutside, miss);
					}
					c.changed += std::fabs(v - plate[i]) > tol ? 1 : 0;
					if (out[i * 4u] == static_cast<float>(pin) && plate[i] != pin)
					{
						++c.pinned;
						c.pinnedAlone += (lo < pin && pin < hi) ? 0 : 1;
					}
					c.minOut = (std::min)(c.minOut, v);
					c.maxOut = (std::max)(c.maxOut, v);
					++c.pixels;
				}
			return c;
		}

		// An RGBA plate from per-pixel I: (I, 0, 0, 1) in ICtCp mode, (I, I, I, 1) in RGB mode.
		inline std::vector<float> PlateRgba(const std::vector<double>& plate, bool ictcp)
		{
			std::vector<float> rgba(plate.size() * 4u, 1.0f);
			for (size_t i = 0; i < plate.size(); ++i)
			{
				const float v = static_cast<float>(plate[i]);
				rgba[i * 4u + 0] = v;
				rgba[i * 4u + 1] = ictcp ? 0.0f : v;
				rgba[i * 4u + 2] = ictcp ? 0.0f : v;
			}
			return rgba;
		}

		// The same plate and hook rendered into an RGBA16 UNORM target ([0, 1] storage): channel 0 as float.
		inline std::vector<float> RenderUnorm16WithHook(TargetLutGpuFixture& fixture, int width, int height, const std::vector<float>& rgbaIn,
			const pl_hook* hook)
		{
			pl_gpu gpu = fixture.Gpu();
			const pl_fmt fmt32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, static_cast<enum pl_fmt_caps>(
				PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			const pl_fmt fmtUnorm16 = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16, static_cast<enum pl_fmt_caps>(
				PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsTrue(fmt32 != nullptr && fmtUnorm16 != nullptr, L"RGBA32F source and RGBA16 UNORM target formats");
			ScopedTex src{ gpu, nullptr };
			pl_tex_params sp{};
			sp.w = width;
			sp.h = height;
			sp.format = fmt32;
			sp.sampleable = true;
			sp.initial_data = rgbaIn.data();
			src.tex = pl_tex_create(gpu, &sp);
			ScopedTex dst{ gpu, nullptr };
			pl_tex_params dp{};
			dp.w = width;
			dp.h = height;
			dp.format = fmtUnorm16;
			dp.renderable = true;
			dp.host_readable = true;
			dst.tex = pl_tex_create(gpu, &dp);
			Assert::IsTrue(src.tex != nullptr && dst.tex != nullptr, L"UNORM control textures");
			pl_frame image = MakeFloatRgbFrame(src.tex, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
			pl_frame out = MakeFloatRgbFrame(dst.tex, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
			pl_render_params params = pl_render_fast_params;
			params.dither_params = nullptr;
			params.error_diffusion = nullptr;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
			params.fbo_float32 = true;
#endif
			params.hooks = &hook;
			params.num_hooks = 1;
			Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &out, &params), L"UNORM control render");
			pl_gpu_finish(gpu);
			std::vector<uint16_t> raw(rgbaIn.size(), 0u);
			pl_tex_transfer_params dl{};
			dl.tex = dst.tex;
			dl.ptr = raw.data();
			Assert::IsTrue(pl_tex_download(gpu, &dl), L"UNORM control download");
			std::vector<float> outF(rgbaIn.size(), 0.0f);
			for (size_t i = 0; i < raw.size(); ++i)
				outF[i] = static_cast<float>(raw[i]) / 65535.0f;
			return outF;
		}
	}

	// =========================================================================
	// WARP GPU tests (CF-DV P5 shader invariants + CF-DV P6 4096-code ramp row)
	// =========================================================================
	TEST_CLASS(DmPreDebandGpuTests)
	{
	public:
		// CF-DV P6 required GPU row: all 4096 consecutive 12-bit PQ codes (0..4095) rendered through
		// libplacebo's DV display-mapping path (DvDolbyStyle::Function() + neutral DV trims.glsl at
		// PRE_OUTPUT) into rgba32f stay strictly monotonic with steps bounded by IEEE-754 FBO physics:
		//   - Beta libplacebo (PL_RENDER_PARAMS_FBO_FLOAT32 & PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32):
		//     rgba32f intermediate FBO -> <= 1.05 codes across all 4096 codes (>= 4090 advancing).
		//   - Standard libplacebo-360 (rgba16f intermediate FBO):
		//     <= 1.05 codes across lower half [0, 0.5) (binary16 1-ULP <= 1/4096),
		//     <= 1.05 * (1/2048) across upper half [0.5, 1.0) (binary16 1-ULP = 1/2048), >= 3060 advancing.
		// Same-input 8-bit rgba8 negative control jumps by > 15 twelve-bit codes and collapses >= 3800 steps.
		BEGIN_TEST_METHOD_ATTRIBUTE(TwelveBitMonotonic4096CodeRampAtPreOutputWithFloat32Fbo)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TwelveBitMonotonic4096CodeRampAtPreOutputWithFloat32Fbo)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP GPU fixture");
			std::string cleanLog;
			ScopedLogCapture logGuard(fixture, cleanLog);

			ScopedHook trimsHook;
			LoadBundledHook(fixture, "DV trims.glsl", PL_HOOK_PRE_OUTPUT, trimsHook);

			constexpr int kWidth = 4096;
			constexpr int kHeight = 4;
			std::vector<float> rampRgba(static_cast<size_t>(kWidth) * kHeight * 4u, 1.0f);
			for (int y = 0; y < kHeight; ++y)
			{
				for (int c = 0; c < kWidth; ++c)
				{
					const float pq = static_cast<float>(static_cast<double>(c) / kCode12Max);
					const size_t idx = (static_cast<size_t>(y) * kWidth + static_cast<size_t>(c)) * 4u;
					rampRgba[idx + 0] = pq;
					rampRgba[idx + 1] = pq;
					rampRgba[idx + 2] = pq;
					rampRgba[idx + 3] = 1.0f;
				}
			}

			pl_gpu gpu = fixture.Gpu();
			const pl_fmt fmt32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, static_cast<enum pl_fmt_caps>(
				PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmt32, L"No host-readable RGBA32F format is available");

			ScopedTex src{ gpu, nullptr };
			pl_tex_params sp{};
			sp.w = kWidth;
			sp.h = kHeight;
			sp.format = fmt32;
			sp.sampleable = true;
			sp.initial_data = rampRgba.data();
			src.tex = pl_tex_create(gpu, &sp);
			Assert::IsNotNull(src.tex, L"Failed to create 4096x4 RGBA32F ramp source texture");

			ScopedTex dst32{ gpu, nullptr };
			pl_tex_params dp32{};
			dp32.w = kWidth;
			dp32.h = kHeight;
			dp32.format = fmt32;
			dp32.renderable = true;
			dp32.host_readable = true;
			dst32.tex = pl_tex_create(gpu, &dp32);
			Assert::IsNotNull(dst32.tex, L"Failed to create 4096x4 RGBA32F ramp target texture");

			auto renderRampFloat32 = [&](float srcMaxNits, float dstMaxNits, int lutSize) -> std::vector<float>
			{
				BindNeutralDvTrims(trimsHook.hook, dstMaxNits);

				pl_frame image = MakeFloatRgbFrame(src.tex, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
				image.color.hdr.min_luma = 0.005f;
				image.color.hdr.max_luma = srcMaxNits;
				image.color.hdr.max_pq_y = static_cast<float>(DvMath::PqFromNits(srcMaxNits));
				image.color.hdr.avg_pq_y = 0.0f;

				pl_frame out = MakeFloatRgbFrame(dst32.tex, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
				out.color.hdr.min_luma = 0.005f;
				out.color.hdr.max_luma = dstMaxNits;

				pl_color_map_params cmap = pl_color_map_default_params;
#if defined(PL_COLOR_MAP_PARAMS_VPV_IDENTITY_PQ_PASSTHROUGH)
				// VP-V pathway colour-map configuration (CoreSegments.inl, A-H1): identity-PQ pass-through opt-in.
				cmap.vpv_identity_pq_passthrough = true;
#endif
				cmap.tone_mapping_function = &DvDolbyStyle::Function();
				cmap.contrast_recovery = 0.0f;
				if (lutSize > 0)
					cmap.lut_size = lutSize;

				pl_render_params params = pl_render_fast_params;
				params.color_map_params = &cmap;
				params.peak_detect_params = nullptr;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
				params.fbo_float32 = true;
#endif
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
				params.output_fbo_float32 = true;
#endif
				params.hooks = &trimsHook.hook;
				params.num_hooks = 1;

				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &out, &params),
					L"pl_render_image failed on 4096-code DV ramp");
				pl_gpu_finish(gpu);

				std::vector<float> dlBuf(rampRgba.size(), 0.0f);
				pl_tex_transfer_params dl{};
				dl.tex = dst32.tex;
				dl.ptr = dlBuf.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"pl_tex_download failed on 4096-code DV ramp");
				AssertAllRgbFinite(dlBuf, L"4096-code DV ramp float32");

				// P7-04 (05-#7b): derived achromatic neutral bound across the 4096-code ramp:
				// - Beta (rgba32f FBO): fp32 dv_lms/dv_ilms (||dv_ilms||_inf = 6.0145) + PQ pow ULP -> <= 7.201e-5f (SM5.0 SFU pow).
				// - Standard libplacebo-360 (rgba16f intermediate FBO): was 1 binary16 ULP in [0.5, 1.0) (2^-11 = 1/2048)
				//   + fp32 transcendental margin (1e-4f) -> (1.0f / 2048.0f) + 1e-4f = 5.88e-4f for every code.
				// SW-COLOUR S05 N12: per code now, RampNeutralBound(v) = binary16 ULP(v) + the fp32 hook error on the
				// standard lane (the Beta lane: the hook error alone); derivation at RampNeutralBound.
				std::vector<float> row(kWidth, 0.0f);
				const size_t rowOffset = static_cast<size_t>(2) * kWidth * 4u;
				for (int c = 0; c < kWidth; ++c)
				{
					const size_t idx = rowOffset + static_cast<size_t>(c) * 4u;
					const float dRg = std::fabs(dlBuf[idx + 0] - dlBuf[idx + 1]);
					const float dGb = std::fabs(dlBuf[idx + 1] - dlBuf[idx + 2]);
					const float largest = (std::max)((std::max)(std::fabs(dlBuf[idx + 0]), std::fabs(dlBuf[idx + 1])),
						std::fabs(dlBuf[idx + 2]));
					const float kNeutralBound = RampNeutralBound(largest);
					Assert::IsTrue(dRg < kNeutralBound && dGb < kNeutralBound,
						(L"4096-code ramp drifted off achromatic neutral beyond derived FBO bound at c=" +
							std::to_wstring(c) + L" dRG=" + std::to_wstring(dRg) + L" dGB=" + std::to_wstring(dGb)).c_str());
					row[static_cast<size_t>(c)] = dlBuf[idx + 0];
				}
				return row;
			};

			// Pass A: Identity display mapping (1000 -> 1000 nits) + neutral ICtCp DV trims at PRE_OUTPUT.
			// Exact theoretical derivative is 1.0 -> step = 1/4095 per adjacent 12-bit code (+5% fp32 margin).
			// On Beta libplacebo (rgba32f FBOs), 1-code resolution holds across all 4096 codes.
			// On Standard libplacebo-360 (rgba16f intermediate FBO), IEEE-754 binary16 has 1-ULP <= 2^-12 = 1/4096
			// across [0, 0.5) (c in [0..2046]) and 1-ULP = 2^-11 = 1/2048 across [0.5, 1.0) (c in [2047..4094]),
			// yielding 2048 + 1024 = 3072 unique levels (12x finer than 8-bit).
			{
				const std::vector<float> out = renderRampFloat32(1000.0f, 1000.0f, 0);
				Assert::IsTrue(out[4095] > out[0] + 0.5f, L"Identity ramp must span > 0.5 full PQ range");

				// Mandatory in-test GPU negative control (Rule 3): perturb green by +4*kNeutralBound on input
				// pixel c=2048 across all rows, upload and re-render through the EXACT same pl_render_image +
				// DV trims.glsl GPU pipeline, and prove the downloaded GPU output fails the neutral bound.
				{
					const float kNeutralBound = RampNeutralBound(static_cast<float>(2048.0 / kCode12Max));
					std::vector<float> perturbedRamp = rampRgba;
					for (int y = 0; y < kHeight; ++y)
					{
						const size_t idx = (static_cast<size_t>(y) * kWidth + static_cast<size_t>(2048)) * 4u;
						perturbedRamp[idx + 1] += 4.0f * kNeutralBound;
					}
					ScopedTex srcPerturbed{ gpu, nullptr };
					pl_tex_params spP = sp;
					spP.initial_data = perturbedRamp.data();
					srcPerturbed.tex = pl_tex_create(gpu, &spP);
					Assert::IsNotNull(srcPerturbed.tex, L"Failed to create green-perturbed ramp texture");

					BindNeutralDvTrims(trimsHook.hook, 1000.0);
					pl_frame imgP = MakeFloatRgbFrame(srcPerturbed.tex, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
					imgP.color.hdr.min_luma = 0.005f;
					imgP.color.hdr.max_luma = 1000.0f;
					imgP.color.hdr.max_pq_y = static_cast<float>(DvMath::PqFromNits(1000.0));
					imgP.color.hdr.avg_pq_y = 0.0f;
					pl_frame outP = MakeFloatRgbFrame(dst32.tex, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
					outP.color.hdr.min_luma = 0.005f;
					outP.color.hdr.max_luma = 1000.0f;
					pl_color_map_params cmapP = pl_color_map_default_params;
#if defined(PL_COLOR_MAP_PARAMS_VPV_IDENTITY_PQ_PASSTHROUGH)
					// VP-V pathway colour-map configuration (CoreSegments.inl, A-H1): identity-PQ pass-through opt-in.
					cmapP.vpv_identity_pq_passthrough = true;
#endif
					cmapP.tone_mapping_function = &DvDolbyStyle::Function();
					cmapP.contrast_recovery = 0.0f;
					pl_render_params paramsP = pl_render_fast_params;
					paramsP.color_map_params = &cmapP;
					paramsP.peak_detect_params = nullptr;
					paramsP.dither_params = nullptr;
					paramsP.error_diffusion = nullptr;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
					paramsP.fbo_float32 = true;
#endif
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
					paramsP.output_fbo_float32 = true;
#endif
					paramsP.hooks = &trimsHook.hook;
					paramsP.num_hooks = 1;
					Assert::IsTrue(pl_render_image(fixture.Renderer(), &imgP, &outP, &paramsP),
						L"Negative control GPU render failed");
					pl_gpu_finish(gpu);
					std::vector<float> dlP(perturbedRamp.size(), 0.0f);
					pl_tex_transfer_params dlReq{};
					dlReq.tex = dst32.tex;
					dlReq.ptr = dlP.data();
					Assert::IsTrue(pl_tex_download(gpu, &dlReq), L"Negative control GPU download failed");
					const size_t midIdx = (static_cast<size_t>(2) * kWidth + static_cast<size_t>(2048)) * 4u;
					const float gpuDriftRg = std::fabs(dlP[midIdx + 0] - dlP[midIdx + 1]);
					Assert::IsTrue(gpuDriftRg >= kNeutralBound,
						(L"GPU negative control: +4*kNeutralBound green input perturbation must exceed neutral bound, got dRG=" +
							std::to_wstring(gpuDriftRg)).c_str());
				}

				// SW-COLOUR S05 N12 negative control: ONE 12-bit code of green (1/4095 = 2.44e-4) at a LOW code must fail the
				// per-code neutral bound. Code 120 (v = 0.0293, ~0.02 nits, above the 0.005-nit black of both ends, so the
				// 1000 -> 1000 mapping is the identity there): RampNeutralBound(v) = 2^-16 + 7.201e-5 = 8.7e-5 on the standard
				// lane, 7.201e-5 on Beta (the derived SM5.0 SFU bound). The pipeline passes the green offset with derivative 1 (Pass A premise), so the
				// observed dRG >= 2.44e-4 - (the pixel's own neutral error <= bound) > bound whenever 2.44e-4 > 2 x bound
				// (1.75e-4 standard, 1.44e-4 Beta): the perturbation must be caught. The old standard-lane flat bound
				// (1/2048 + 1e-4 = 5.88e-4) was above 2.44e-4: it could not see this.
				{
					constexpr int kLowCode = 120;
					const float oneCode = static_cast<float>(1.0 / kCode12Max);
					const float lowV = static_cast<float>(kLowCode / kCode12Max);
					Assert::IsTrue(oneCode > 2.0f * RampNeutralBound(lowV + oneCode),
						L"derivation premise: one 12-bit code exceeds twice the per-code bound at the low code");
					std::vector<float> perturbedRamp = rampRgba;
					for (int y = 0; y < kHeight; ++y)
					{
						const size_t idx = (static_cast<size_t>(y) * kWidth + static_cast<size_t>(kLowCode)) * 4u;
						perturbedRamp[idx + 1] += oneCode;
					}
					ScopedTex srcLow{ gpu, nullptr };
					pl_tex_params spL = sp;
					spL.initial_data = perturbedRamp.data();
					srcLow.tex = pl_tex_create(gpu, &spL);
					Assert::IsNotNull(srcLow.tex, L"Failed to create the low-code perturbed ramp texture");
					BindNeutralDvTrims(trimsHook.hook, 1000.0);
					pl_frame imgL = MakeFloatRgbFrame(srcLow.tex, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
					imgL.color.hdr.min_luma = 0.005f;
					imgL.color.hdr.max_luma = 1000.0f;
					imgL.color.hdr.max_pq_y = static_cast<float>(DvMath::PqFromNits(1000.0));
					imgL.color.hdr.avg_pq_y = 0.0f;
					pl_frame outL = MakeFloatRgbFrame(dst32.tex, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
					outL.color.hdr.min_luma = 0.005f;
					outL.color.hdr.max_luma = 1000.0f;
					pl_color_map_params cmapL = pl_color_map_default_params;
#if defined(PL_COLOR_MAP_PARAMS_VPV_IDENTITY_PQ_PASSTHROUGH)
					// VP-V pathway colour-map configuration (CoreSegments.inl, A-H1): identity-PQ pass-through opt-in.
					cmapL.vpv_identity_pq_passthrough = true;
#endif
					cmapL.tone_mapping_function = &DvDolbyStyle::Function();
					cmapL.contrast_recovery = 0.0f;
					pl_render_params paramsL = pl_render_fast_params;
					paramsL.color_map_params = &cmapL;
					paramsL.peak_detect_params = nullptr;
					paramsL.dither_params = nullptr;
					paramsL.error_diffusion = nullptr;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
					paramsL.fbo_float32 = true;
#endif
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
					paramsL.output_fbo_float32 = true;
#endif
					paramsL.hooks = &trimsHook.hook;
					paramsL.num_hooks = 1;
					Assert::IsTrue(pl_render_image(fixture.Renderer(), &imgL, &outL, &paramsL),
						L"Low-code negative control GPU render failed");
					pl_gpu_finish(gpu);
					std::vector<float> dlL(perturbedRamp.size(), 0.0f);
					pl_tex_transfer_params dlReqL{};
					dlReqL.tex = dst32.tex;
					dlReqL.ptr = dlL.data();
					Assert::IsTrue(pl_tex_download(gpu, &dlReqL), L"Low-code negative control GPU download failed");
					const size_t lowIdx = (static_cast<size_t>(2) * kWidth + static_cast<size_t>(kLowCode)) * 4u;
					const float lowDriftRg = std::fabs(dlL[lowIdx + 0] - dlL[lowIdx + 1]);
					const float lowLargest = (std::max)((std::max)(dlL[lowIdx + 0], dlL[lowIdx + 1]), dlL[lowIdx + 2]);
					Assert::IsTrue(lowDriftRg >= RampNeutralBound(lowLargest),
						(L"S05 N12 negative control: one 12-bit green code at code 120 must exceed the per-code neutral bound, got dRG=" +
							std::to_wstring(lowDriftRg) + L" bound=" + std::to_wstring(RampNeutralBound(lowLargest))).c_str());
				}

				int advancingSteps = 0;
				const float identityStepBound = static_cast<float>((1.0 / kCode12Max) * 1.05);
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32) && defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
				float maxStep = 0.0f;
				for (int c = 0; c < kWidth - 1; ++c)
				{
					const float step = out[static_cast<size_t>(c + 1)] - out[static_cast<size_t>(c)];
					Assert::IsTrue(step >= -1e-6f,
						(L"Identity 12-bit ramp non-monotonic at code " + std::to_wstring(c)).c_str());
					maxStep = (std::max)(maxStep, step);
					if (step > static_cast<float>(0.5 / kCode12Max))
						++advancingSteps;
				}
				Assert::IsTrue(maxStep <= identityStepBound,
					(L"Identity 12-bit ramp step exceeded 1.05 codes: maxStep=" +
						std::to_wstring(maxStep * kCode12Max)).c_str());
				Assert::IsTrue(advancingSteps >= 4090,
					(L"Identity 12-bit ramp collapsed adjacent codes: advancing=" +
						std::to_wstring(advancingSteps)).c_str());
#else
				float maxStepLower = 0.0f;
				float maxStepUpper = 0.0f;
				const float upperBinary16StepBound = static_cast<float>((1.0 / 2048.0) * 1.05);
				for (int c = 0; c < kWidth - 1; ++c)
				{
					const float step = out[static_cast<size_t>(c + 1)] - out[static_cast<size_t>(c)];
					Assert::IsTrue(step >= -1e-6f,
						(L"Identity 12-bit ramp non-monotonic at code " + std::to_wstring(c)).c_str());
					if (c <= 2046)
						maxStepLower = (std::max)(maxStepLower, step);
					else
						maxStepUpper = (std::max)(maxStepUpper, step);
					if (step > static_cast<float>(0.5 / kCode12Max))
						++advancingSteps;
				}
				Assert::IsTrue(maxStepLower <= identityStepBound,
					(L"Identity 12-bit ramp lower half [0..2046] step exceeded 1.05 codes: maxStepLower=" +
						std::to_wstring(maxStepLower * kCode12Max)).c_str());
				Assert::IsTrue(maxStepUpper <= upperBinary16StepBound,
					(L"Identity 12-bit ramp upper half [2047..4094] step exceeded binary16 1-ULP (1.05/2048): maxStepUpper=" +
						std::to_wstring(maxStepUpper * kCode12Max)).c_str());
				Assert::IsTrue(advancingSteps >= 3060,
					(L"Identity 12-bit ramp (rgba16f FBO) collapsed below 3060 advancing steps: advancing=" +
						std::to_wstring(advancingSteps)).c_str());
#endif
			}

			// Pass B: Active compressing DvDolbyStyle::Function() curve (4000 -> 600 nits) with LUT size
			// selected by DmCurve::ChooseLutSize + neutral ICtCp DV trims at PRE_OUTPUT.
			// Step bound is derived from the exact ST 2094-10 analytic derivative plus DmCurve LUT budget
			// (plus IEEE-754 binary16 1-ULP = 1/2048 on Standard libplacebo-360 rgba16f intermediate FBOs).
			{
				const DvDolbyStyle::Curve curve = DvDolbyStyle::Build(
					DvMath::PqFromNits(0.005), 0.0, DvMath::PqFromNits(4000.0),
					DvMath::PqFromNits(0.005), DvMath::PqFromNits(600.0));
				Assert::IsFalse(curve.identity, L"4000->600 nit DV curve must actively compress");
				const DmCurve::LutChoice choice = DmCurve::ChooseLutSize(curve);
				Assert::IsTrue(choice.size >= 256, L"DmCurve::ChooseLutSize must select a valid LUT size");

				double maxAnalyticStep = 0.0;
				for (int c = 0; c < kWidth - 1; ++c)
				{
					const double s = curve.Map(static_cast<double>(c + 1) / kCode12Max) -
						curve.Map(static_cast<double>(c) / kCode12Max);
					maxAnalyticStep = (std::max)(maxAnalyticStep, s);
				}
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32) && defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
				const double physicsStepBound = maxAnalyticStep + (2.0 * DmCurve::kMaxErrorCodes) / kCode12Max;
#else
				const double physicsStepBound = maxAnalyticStep + (1.0 / 2048.0) + (2.0 * DmCurve::kMaxErrorCodes) / kCode12Max;
#endif

				const std::vector<float> out = renderRampFloat32(4000.0f, 600.0f, static_cast<int>(choice.size));
				Assert::IsTrue(out[4095] > out[0] + 0.5f, L"Compressing DV ramp must span > 0.5 PQ range");
				// Verify the tone curve actually compressed 4000 nits (code 3696) down toward 600 nits.
				Assert::IsTrue(out[3696] < static_cast<float>(3696.0 / kCode12Max) - 0.10f,
					L"Active DvDolbyStyle::Function() must compress 4000-nit highlight toward 600-nit target");

				double maxStep = 0.0;
				for (int c = 0; c < kWidth - 1; ++c)
				{
					const double step = static_cast<double>(out[static_cast<size_t>(c + 1)]) -
						static_cast<double>(out[static_cast<size_t>(c)]);
					Assert::IsTrue(step >= -1e-5,
						(L"Active DV ramp non-monotonic at code " + std::to_wstring(c) +
							L" step=" + std::to_wstring(step * kCode12Max)).c_str());
					maxStep = (std::max)(maxStep, step);
				}
				Assert::IsTrue(maxStep <= physicsStepBound,
					(L"Active DV ramp step exceeded analytic + LUT budget: observed=" +
						std::to_wstring(maxStep * kCode12Max) + L" codes, bound=" +
						std::to_wstring(physicsStepBound * kCode12Max)).c_str());
			}

			// Pass C (Mandatory in-test negative control): render the EXACT SAME 4096-code ramp through
			// the same pipeline into an 8-bit rgba8 target (no dither) and prove step jumps exceed >= 15
			// twelve-bit codes (> 15/4095) and collapse >= 3800 adjacent steps.
			{
				const pl_fmt fmt8 = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8, static_cast<enum pl_fmt_caps>(
					PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
				Assert::IsNotNull(fmt8, L"No host-readable RGBA8 format available for negative control");

				ScopedTex dst8{ gpu, nullptr };
				pl_tex_params dp8{};
				dp8.w = kWidth;
				dp8.h = kHeight;
				dp8.format = fmt8;
				dp8.renderable = true;
				dp8.host_readable = true;
				dst8.tex = pl_tex_create(gpu, &dp8);
				Assert::IsNotNull(dst8.tex, L"Failed to create 4096x4 RGBA8 target texture");

				BindNeutralDvTrims(trimsHook.hook, 1000.0);
				pl_frame image = MakeFloatRgbFrame(src.tex, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
				image.color.hdr.min_luma = 0.005f;
				image.color.hdr.max_luma = 1000.0f;
				pl_frame out8 = MakeFloatRgbFrame(dst8.tex, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
				out8.color.hdr.min_luma = 0.005f;
				out8.color.hdr.max_luma = 1000.0f;

				pl_color_map_params cmap = pl_color_map_default_params;
#if defined(PL_COLOR_MAP_PARAMS_VPV_IDENTITY_PQ_PASSTHROUGH)
				// VP-V pathway colour-map configuration (CoreSegments.inl, A-H1): identity-PQ pass-through opt-in.
				cmap.vpv_identity_pq_passthrough = true;
#endif
				cmap.tone_mapping_function = &DvDolbyStyle::Function();
				cmap.contrast_recovery = 0.0f;

				pl_render_params params = pl_render_fast_params;
				params.color_map_params = &cmap;
				params.peak_detect_params = nullptr;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.hooks = &trimsHook.hook;
				params.num_hooks = 1;

				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &out8, &params),
					L"Negative control rgba8 pl_render_image failed");
				pl_gpu_finish(gpu);

				std::vector<uint8_t> raw8(static_cast<size_t>(kWidth) * kHeight * 4u, 0);
				pl_tex_transfer_params dl{};
				dl.tex = dst8.tex;
				dl.ptr = raw8.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"Negative control rgba8 download failed");

				float maxStep8 = 0.0f;
				int collapsedSteps = 0;
				const size_t rowOffset = static_cast<size_t>(2) * kWidth * 4u;
				for (int c = 0; c < kWidth - 1; ++c)
				{
					const float a = static_cast<float>(raw8[rowOffset + static_cast<size_t>(c) * 4u]) / 255.0f;
					const float b = static_cast<float>(raw8[rowOffset + static_cast<size_t>(c + 1) * 4u]) / 255.0f;
					const float step = b - a;
					maxStep8 = (std::max)(maxStep8, step);
					if (step == 0.0f)
						++collapsedSteps;
				}
				Assert::IsTrue(maxStep8 > static_cast<float>(15.0 / kCode12Max),
					(L"Negative control expected 8-bit step jump > 15 twelve-bit codes, got " +
						std::to_wstring(maxStep8 * kCode12Max)).c_str());
				Assert::IsTrue(collapsedSteps >= 3800,
					(L"Negative control expected >= 3800 collapsed steps in 8-bit, got " +
						std::to_wstring(collapsedSteps)).c_str());
			}

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog, "TwelveBitMonotonic4096CodeRampAtPreOutputWithFloat32Fbo");
		}

		// CF-DV P5 GPU invariant: vp_dm_pre_deband.glsl smooths banded intensity I while leaving
		// Ct and Cp BIT-FOR-BIT UNTOUCHED in ICtCp mode (and preserved within a derived per-pixel fp32 bound in BT.2020 PQ
		// RGB mode). Negative control: dm_deband_active = 0.0 is byte-identical pass-through.
		BEGIN_TEST_METHOD_ATTRIBUTE(PreDebandModifiesIntensityOnlyAndLeavesCtCpUntouched)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PreDebandModifiesIntensityOnlyAndLeavesCtCpUntouched)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP GPU fixture");
			std::string cleanLog;
			ScopedLogCapture logGuard(fixture, cleanLog);

			ScopedHook debandHook;
			LoadBundledHook(fixture, "vp_dm_pre_deband.glsl", PL_HOOK_RGB, debandHook);

			constexpr int kW = 128;
			constexpr int kH = 64;
			constexpr int kMargin = 16;
			constexpr double kThrNorm = 32.0 / kCode12Max;
			constexpr double kRadius = 12.0;

			// Shallow 6-band staircase across x (~21 px per band, exact 8-bit step = 16/4096 = 1/256 in 12-bit PQ I).
			// Banded levels are exact dyadic multiples of 1/256 (exact in both IEEE-754 binary16 and binary32)
			// so active=0 pass-through stays 0.0f bit-exact even if libplacebo-360 uses an rgba16f intermediate FBO.
			auto smoothI = [&](int x) -> double {
				return (1600.0 + 96.0 * (static_cast<double>(x) / static_cast<double>(kW - 1))) / 4096.0;
			};
			auto bandedI = [&](int x) -> double {
				const double codes = smoothI(x) * 4096.0;
				return std::floor(codes / kEightBitStep12 + 0.5) * kEightBitStep12 / 4096.0;
			};

			// Sub-test A: ICtCp input mode (dm_deband_ictcp_input = 1.0) with high-contrast sharp Ct/Cp edges.
			// All Ct/Cp values are exact IEEE-754 binary16-and-binary32 dyadic multiples of 1/32 so Ct/Cp
			// remain 0.0f bit-exact even if libplacebo-360 uses an rgba16f intermediate FBO.
			std::vector<float> ictcpIn(static_cast<size_t>(kW) * kH * 4u, 1.0f);
			for (int y = 0; y < kH; ++y)
			{
				for (int x = 0; x < kW; ++x)
				{
					const float iVal = static_cast<float>(bandedI(x));
					// High-contrast sharp checkerboard + 1 px stripe in Ct, quadrant steps in Cp (exact multiples of 1/32).
					float ctVal = (((x / 8) + (y / 8)) % 2 == 0) ? -0.1875f : 0.25f;
					if (x == 40)
						ctVal = 0.3125f;
					const float cpVal = (x < kW / 2 ? 0.15625f : -0.25f) + (y < kH / 2 ? 0.0625f : -0.0625f);
					const size_t idx = (static_cast<size_t>(y) * kW + static_cast<size_t>(x)) * 4u;
					ictcpIn[idx + 0] = iVal;
					ictcpIn[idx + 1] = ctVal;
					ictcpIn[idx + 2] = cpVal;
					ictcpIn[idx + 3] = 1.0f;
				}
			}

			BindPreDebandUniforms(debandHook.hook, true, kThrNorm, kRadius, true, true);
			const std::vector<float> ictcpOut = RenderRgba32fWithHook(
				fixture, kW, kH, ictcpIn, debandHook.hook, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
			AssertAllRgbFinite(ictcpOut, L"ICtCp active deband");

			double bandedMae = 0.0;
			double debandedMae = 0.0;
			double maxDiffI = 0.0;
			int interiorCount = 0;
			for (int y = kMargin; y < kH - kMargin; ++y)
			{
				for (int x = kMargin; x < kW - kMargin; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * kW + static_cast<size_t>(x)) * 4u;
					const double gt = smoothI(x);
					bandedMae += std::fabs(static_cast<double>(ictcpIn[idx + 0]) - gt);
					debandedMae += std::fabs(static_cast<double>(ictcpOut[idx + 0]) - gt);
					maxDiffI = (std::max)(maxDiffI,
						std::fabs(static_cast<double>(ictcpOut[idx + 0]) - static_cast<double>(ictcpIn[idx + 0])));
					++interiorCount;
				}
			}
			bandedMae /= static_cast<double>(interiorCount);
			debandedMae /= static_cast<double>(interiorCount);

			float maxDiffCt = 0.0f;
			float maxDiffCp = 0.0f;
			for (size_t i = 0; i + 3 < ictcpIn.size(); i += 4)
			{
				maxDiffCt = (std::max)(maxDiffCt, std::fabs(ictcpOut[i + 1] - ictcpIn[i + 1]));
				maxDiffCp = (std::max)(maxDiffCp, std::fabs(ictcpOut[i + 2] - ictcpIn[i + 2]));
			}

			Assert::IsTrue(bandedMae > 2.0 / kCode12Max, L"Test setup: banded ramp must carry measurable banding MAE");
			Assert::IsTrue(debandedMae < bandedMae * 0.85,
				(L"ICtCp deband must reduce banding MAE below 0.85x (in=" +
					std::to_wstring(bandedMae * kCode12Max) + L", out=" +
					std::to_wstring(debandedMae * kCode12Max) + L" codes)").c_str());
			Assert::IsTrue(maxDiffI > 2.0 / kCode12Max,
				(L"ICtCp deband must actively move I > 2 codes (maxDiffI=" +
					std::to_wstring(maxDiffI * kCode12Max) + L")").c_str());
			Assert::AreEqual(0.0f, maxDiffCt, 0.0f, L"ICtCp mode must leave Ct bit-for-bit untouched");
			Assert::AreEqual(0.0f, maxDiffCp, 0.0f, L"ICtCp mode must leave Cp bit-for-bit untouched");

			// Mandatory in-test negative control: exact same banded ICtCp texture with dm_deband_active = 0.0
			// MUST pass through bit-identically (maxDiffI == 0.0f).
			{
				BindPreDebandUniforms(debandHook.hook, false, kThrNorm, kRadius, true, true);
				const std::vector<float> passThrough = RenderRgba32fWithHook(
					fixture, kW, kH, ictcpIn, debandHook.hook, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
				float maxDiffOffI = 0.0f;
				float maxDiffOffCt = 0.0f;
				float maxDiffOffCp = 0.0f;
				for (size_t i = 0; i + 3 < ictcpIn.size(); i += 4)
				{
					maxDiffOffI = (std::max)(maxDiffOffI, std::fabs(passThrough[i + 0] - ictcpIn[i + 0]));
					maxDiffOffCt = (std::max)(maxDiffOffCt, std::fabs(passThrough[i + 1] - ictcpIn[i + 1]));
					maxDiffOffCp = (std::max)(maxDiffOffCp, std::fabs(passThrough[i + 2] - ictcpIn[i + 2]));
				}
				Assert::AreEqual(0.0f, maxDiffOffI, 0.0f, L"Negative control: active=0 must leave I byte-identical");
				Assert::AreEqual(0.0f, maxDiffOffCt, 0.0f, L"Negative control: active=0 must leave Ct byte-identical");
				Assert::AreEqual(0.0f, maxDiffOffCp, 0.0f, L"Negative control: active=0 must leave Cp byte-identical");
			}

			// Sub-test B: BT.2020 PQ RGB input mode (dm_deband_ictcp_input = 0.0).
			// Synthesize an in-gamut BT.2020 PQ RGB banded frame with sharp chroma quadrant steps,
			// run vp_dm_pre_deband.glsl, convert back to ICtCp via independent DvMath matrices, and
			// verify I is smoothed while Ct/Cp stay preserved (within the derived per-pixel fp32 bound).
			{
				std::vector<float> rgbIn(static_cast<size_t>(kW) * kH * 4u, 1.0f);
				for (int y = 0; y < kH; ++y)
				{
					for (int x = 0; x < kW; ++x)
					{
						const double cIn[3] = {
							bandedI(x),
							(x < kW / 2) ? -0.04 : 0.04,
							(y < kH / 2) ? 0.03 : -0.03
						};
						double rgb[3] = {};
						IctcpToBt2020PqRgb(cIn, rgb);
						for (int ch = 0; ch < 3; ++ch)
							Assert::IsTrue(rgb[ch] > 0.05 && rgb[ch] < 0.95, L"RGB test pixel must stay strictly in-gamut");
						const size_t idx = (static_cast<size_t>(y) * kW + static_cast<size_t>(x)) * 4u;
						rgbIn[idx + 0] = static_cast<float>(rgb[0]);
						rgbIn[idx + 1] = static_cast<float>(rgb[1]);
						rgbIn[idx + 2] = static_cast<float>(rgb[2]);
						rgbIn[idx + 3] = 1.0f;
					}
				}

				// SHOULD-1 & SHOULD-3: FBO precision comes from the compile-time libplacebo capability (matching lines 761 & 825),
				// never inferred from SUT pixels (so an rgba32f -> rgba16f regression on Beta builds fails immediately).
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32) && defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
				static constexpr bool kBinary16Fbo = false;
#else
				static constexpr bool kBinary16Fbo = true;
#endif
				// Run active = 0 pass-through first: verify bit-exact fp32 (Beta) or whole-frame consistent binary16 RNE/RTZ
				// (Standard), and use rgbPass as the exact stored input entering the hook so input upload rounding is separated
				// cleanly from shader round-trip + output store drift.
				BindPreDebandUniforms(debandHook.hook, false, kThrNorm, kRadius, true, false);
				const std::vector<float> rgbPass = RenderRgba32fWithHook(
					fixture, kW, kH, rgbIn, debandHook.hook, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
				float passDiffFp32 = 0.0f, passDiffRne = 0.0f, passDiffRtz = 0.0f;
				for (size_t i = 0; i + 3 < rgbIn.size(); i += 4)
					for (size_t c = 0; c < 3; ++c)
					{
						const float in = rgbIn[i + c], out = rgbPass[i + c];
						passDiffFp32 = (std::max)(passDiffFp32, std::fabs(out - in));
						if (kBinary16Fbo)
						{
							passDiffRne = (std::max)(passDiffRne, std::fabs(out - ToBinary16(in, true)));
							passDiffRtz = (std::max)(passDiffRtz, std::fabs(out - ToBinary16(in, false)));
						}
					}
				const bool outputRtz = kBinary16Fbo && (passDiffRtz == 0.0f && passDiffRne > 0.0f);
				Logger::WriteMessage((L"RGB-mode active = 0 pass-through: fp32 diff=" + std::to_wstring(passDiffFp32) +
					(kBinary16Fbo
						? (L", rne diff=" + std::to_wstring(passDiffRne) + L", rtz diff=" + std::to_wstring(passDiffRtz) +
							(outputRtz ? L" (rgba16f RTZ)\n" : L" (rgba16f RNE)\n"))
						: L" (rgba32f FBO)\n")).c_str());
				if (!kBinary16Fbo)
					Assert::AreEqual(0.0f, passDiffFp32, 0.0f, L"Beta rgba32f FBO active=0 pass-through must be bit-exact fp32");
				else
					Assert::AreEqual(0.0f, (std::min)(passDiffRne, passDiffRtz), 0.0f,
						L"Standard rgba16f FBO active=0 pass-through must match one consistent binary16 rounding mode (all RNE or all RTZ)");

				BindPreDebandUniforms(debandHook.hook, true, kThrNorm, kRadius, true, false);
				const std::vector<float> rgbOut = RenderRgba32fWithHook(
					fixture, kW, kH, rgbIn, debandHook.hook, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
				AssertAllRgbFinite(rgbOut, L"RGB mode active deband");

				double bandedMaeRgb = 0.0;
				double debandedMaeRgb = 0.0;
				double maxDiffIRgb = 0.0;
				double maxDiffCtRgb = 0.0;
				double maxDiffCpRgb = 0.0;
				double maxBoundCt = 0.0, maxBoundCp = 0.0, worstRatio = 0.0;
				int overBound = 0, worstX = -1, worstY = -1;
				int rgbInteriorCount = 0;
				for (int y = 0; y < kH; ++y)
				{
					for (int x = 0; x < kW; ++x)
					{
						const size_t idx = (static_cast<size_t>(y) * kW + static_cast<size_t>(x)) * 4u;
						const double passPx[3] = { rgbPass[idx + 0], rgbPass[idx + 1], rgbPass[idx + 2] };
						const double outPx[3] = { rgbOut[idx + 0], rgbOut[idx + 1], rgbOut[idx + 2] };
						double passIctcp[3] = {};
						double outIctcp[3] = {};
						Bt2020PqRgbToIctcp(passPx, passIctcp);
						Bt2020PqRgbToIctcp(outPx, outIctcp);

						maxDiffCtRgb = (std::max)(maxDiffCtRgb, std::fabs(outIctcp[1] - passIctcp[1]));
						maxDiffCpRgb = (std::max)(maxDiffCpRgb, std::fabs(outIctcp[2] - passIctcp[2]));
						// W6 fix B2 / SHOULD-1: per-pixel derived bound against rgbPass (exact hook input) with
						// output store modelled as fp32 (Beta), HalfUlpBinary16 (RNE), or FullUlpBinary16 = 2*HalfUlp (RTZ).
						const std::array<double, 2> bound = RgbModeChromaDriftBound(passPx, outIctcp[0], kBinary16Fbo, outputRtz);
						maxBoundCt = (std::max)(maxBoundCt, bound[0]);
						maxBoundCp = (std::max)(maxBoundCp, bound[1]);
						const double ratio = (std::max)(std::fabs(outIctcp[1] - passIctcp[1]) / bound[0], std::fabs(outIctcp[2] - passIctcp[2]) / bound[1]);
						if (ratio > 1.0) ++overBound;
						if (ratio > worstRatio) { worstRatio = ratio; worstX = x; worstY = y; }

						if (x >= kMargin && x < kW - kMargin && y >= kMargin && y < kH - kMargin)
						{
							const double gt = smoothI(x);
							bandedMaeRgb += std::fabs(passIctcp[0] - gt);
							debandedMaeRgb += std::fabs(outIctcp[0] - gt);
							maxDiffIRgb = (std::max)(maxDiffIRgb, std::fabs(outIctcp[0] - passIctcp[0]));
							++rgbInteriorCount;
						}
					}
				}
				bandedMaeRgb /= static_cast<double>(rgbInteriorCount);
				debandedMaeRgb /= static_cast<double>(rgbInteriorCount);

				Assert::IsTrue(debandedMaeRgb < bandedMaeRgb * 0.85,
					(L"RGB mode deband must reduce ICtCp I banding MAE below 0.85x (in=" +
						std::to_wstring(bandedMaeRgb * kCode12Max) + L", out=" +
						std::to_wstring(debandedMaeRgb * kCode12Max) + L" codes)").c_str());
				Assert::IsTrue(maxDiffIRgb > 2.0 / kCode12Max,
					L"RGB mode deband must actively smooth I > 2 codes");
				// W6 fix B2 (triage S6): every pixel's Ct / Cp drift stays inside its DERIVED fp32 bound (RgbModeChromaDriftBound:
				// running error analysis of the shader's operation sequence, kTransUlp ULP per log2 / exp2), replacing the fitted
				// global 1e-4 (0b52acb73; it was 1e-5 before). Measured worst drift and worst bound are logged.
				const std::wstring chromaReport = L"RGB-mode chroma drift: measured max Ct " + std::to_wstring(maxDiffCtRgb) + L", Cp " +
					std::to_wstring(maxDiffCpRgb) + L"; derived bound max Ct " + std::to_wstring(maxBoundCt) + L", Cp " +
					std::to_wstring(maxBoundCp) + L"; worst drift/bound " + std::to_wstring(worstRatio) + L" at (" +
					std::to_wstring(worstX) + L", " + std::to_wstring(worstY) + L"); pixels over their bound " + std::to_wstring(overBound);
				Logger::WriteMessage((chromaReport + L"\n").c_str());
				Assert::AreEqual(0, overBound, (L"RGB mode drifted Ct / Cp beyond the derived fp32 bound: " + chromaReport).c_str());
				Assert::IsTrue(maxBoundCt < 0.01 && maxBoundCp < 0.01,
					(L"the derived bound stays far below the 0.01 naive RGB blur negative control: " + chromaReport).c_str());

				// Negative control on the exact same RGB frame: naive RGB-channel blur across the chroma step
				// boundary at x = kW / 2 corrupts Ct by > 0.01 (far above the derived per-pixel bound).
				const size_t leftIdx = (static_cast<size_t>(kH / 4) * kW + static_cast<size_t>(kW / 2 - 4)) * 4u;
				const size_t rightIdx = (static_cast<size_t>(kH / 4) * kW + static_cast<size_t>(kW / 2 + 4)) * 4u;
				const double naiveAvgRgb[3] = {
					0.5 * (static_cast<double>(rgbIn[leftIdx + 0]) + static_cast<double>(rgbIn[rightIdx + 0])),
					0.5 * (static_cast<double>(rgbIn[leftIdx + 1]) + static_cast<double>(rgbIn[rightIdx + 1])),
					0.5 * (static_cast<double>(rgbIn[leftIdx + 2]) + static_cast<double>(rgbIn[rightIdx + 2]))
				};
				const double origLeftRgb[3] = { rgbIn[leftIdx + 0], rgbIn[leftIdx + 1], rgbIn[leftIdx + 2] };
				double naiveIctcp[3] = {}, origIctcp[3] = {};
				Bt2020PqRgbToIctcp(naiveAvgRgb, naiveIctcp);
				Bt2020PqRgbToIctcp(origLeftRgb, origIctcp);
				Assert::IsTrue(std::fabs(naiveIctcp[1] - origIctcp[1]) > 0.01,
					L"Negative control: naive RGB blur across chroma edge must distort Ct > 0.01");

				// Active = 0.0 negative control on the exact same RGB frame (SHOULD-1: whole-frame rounding-mode
				// consistency across all channels — never per-channel RNE/RTZ mixing).
				BindPreDebandUniforms(debandHook.hook, false, kThrNorm, kRadius, true, false);
				const std::vector<float> rgbOff = RenderRgba32fWithHook(
					fixture, kW, kH, rgbIn, debandHook.hook, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
				float maxDiffFp32 = 0.0f, maxDiffRne = 0.0f, maxDiffRtz = 0.0f;
				for (size_t i = 0; i + 3 < rgbIn.size(); i += 4)
					for (int c = 0; c < 3; ++c)
					{
						const float in = rgbIn[i + static_cast<size_t>(c)], out = rgbOff[i + static_cast<size_t>(c)];
						if (!kBinary16Fbo)
							maxDiffFp32 = (std::max)(maxDiffFp32, std::fabs(out - in));
						else
						{
							maxDiffRne = (std::max)(maxDiffRne, std::fabs(out - ToBinary16(in, true)));
							maxDiffRtz = (std::max)(maxDiffRtz, std::fabs(out - ToBinary16(in, false)));
						}
					}
				const float maxRgbOffDiff = kBinary16Fbo ? (std::min)(maxDiffRne, maxDiffRtz) : maxDiffFp32;
				Logger::WriteMessage((L"RGB-mode active = 0 control: " +
					(kBinary16Fbo
						? (L"maxDiffRne=" + std::to_wstring(maxDiffRne) + L", maxDiffRtz=" + std::to_wstring(maxDiffRtz) + L" (rgba16f FBO)\n")
						: (L"maxDiffFp32=" + std::to_wstring(maxDiffFp32) + L" (rgba32f FBO)\n"))).c_str());
				Assert::AreEqual(0.0f, maxRgbOffDiff, 0.0f,
					L"Negative control: RGB mode active=0 must be bit-exact fp32 (Beta) or whole-frame consistent binary16 RNE/RTZ (Standard)");
			}

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(cleanLog, "PreDebandModifiesIntensityOnlyAndLeavesCtCpUntouched");
		}

		// CF-DV P5 GPU invariant: grain guard (dm_deband_grain_guard = 1.0) preserves fine deterministic
		// film grain (amplitude = 10/4095, within threshold = 36/4095) at >= 0.90 RMS retention, while
		// the unprotected baseline (dm_deband_grain_guard = 0.0) on the exact same texture smears grain
		// below 0.75 (strictly lower by >= 0.15).
		BEGIN_TEST_METHOD_ATTRIBUTE(PreDebandGrainGuardPreservesGrainAgainstUnprotectedNegativeControl)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PreDebandGrainGuardPreservesGrainAgainstUnprotectedNegativeControl)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP GPU fixture");
			std::string cleanLog;
			ScopedLogCapture logGuard(fixture, cleanLog);

			ScopedHook debandHook;
			LoadBundledHook(fixture, "vp_dm_pre_deband.glsl", PL_HOOK_RGB, debandHook);

			constexpr int kW = 128;
			constexpr int kH = 128;
			constexpr int kMargin = 16;
			constexpr double kBaseI = 0.4375;          // exact 7/16 in both IEEE-754 binary16 and binary32
			constexpr double kGrainAmp = 10.0 / kCode12Max;
			constexpr double kThrNorm = 36.0 / kCode12Max;
			constexpr double kRadius = 12.0;

			// Deterministic zero-mean high-frequency grain bounded in [-10/4095, +10/4095].
			// Every pairwise neighbor delta is <= 20/4095 < thr = 36/4095, so an unprotected debander
			// smears it heavily while the grain guard recognizes local extrema / Laplacian energy.
			std::mt19937 rng(20260512u);
			std::uniform_real_distribution<double> dist(-1.0, 1.0);
			std::vector<double> grain(static_cast<size_t>(kW) * kH, 0.0);
			double mean = 0.0;
			for (double& g : grain)
			{
				g = dist(rng) * kGrainAmp;
				mean += g;
			}
			mean /= static_cast<double>(grain.size());
			for (double& g : grain)
				g -= mean;

			std::vector<float> noisyIctcp(static_cast<size_t>(kW) * kH * 4u, 1.0f);
			for (int y = 0; y < kH; ++y)
			{
				for (int x = 0; x < kW; ++x)
				{
					const size_t p = static_cast<size_t>(y) * kW + static_cast<size_t>(x);
					noisyIctcp[p * 4u + 0] = static_cast<float>(kBaseI + grain[p]);
					// Exact IEEE-754 binary16-and-binary32 dyadic multiples of 1/32 so Ct/Cp remain 0.0f bit-exact
					// even if libplacebo-360 uses an rgba16f intermediate FBO.
					noisyIctcp[p * 4u + 1] = 0.0625f;
					noisyIctcp[p * 4u + 2] = -0.0625f;
					noisyIctcp[p * 4u + 3] = 1.0f;
				}
			}

			auto interiorGrainRms = [&](const std::vector<float>& rgba) -> double
			{
				double sumSq = 0.0;
				int count = 0;
				for (int y = kMargin; y < kH - kMargin; ++y)
				{
					for (int x = kMargin; x < kW - kMargin; ++x)
					{
						const size_t idx = (static_cast<size_t>(y) * kW + static_cast<size_t>(x)) * 4u;
						const double residual = static_cast<double>(rgba[idx + 0]) - kBaseI;
						sumSq += residual * residual;
						++count;
					}
				}
				return std::sqrt(sumSq / static_cast<double>(count));
			};

			const double inputRms = interiorGrainRms(noisyIctcp);
			Assert::IsTrue(inputRms > 4.0 / kCode12Max, L"Test setup: input grain RMS must be measurable");

			// Guarded run: dm_deband_grain_guard = 1.0.
			BindPreDebandUniforms(debandHook.hook, true, kThrNorm, kRadius, true, true);
			const std::vector<float> guardedOut = RenderRgba32fWithHook(
				fixture, kW, kH, noisyIctcp, debandHook.hook, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
			AssertAllRgbFinite(guardedOut, L"Grain guard enabled");
			const double guardedRetention = interiorGrainRms(guardedOut) / inputRms;

			// Mandatory in-test negative control (exact same noisy texture): dm_deband_grain_guard = 0.0.
			BindPreDebandUniforms(debandHook.hook, true, kThrNorm, kRadius, false, true);
			const std::vector<float> unprotectedOut = RenderRgba32fWithHook(
				fixture, kW, kH, noisyIctcp, debandHook.hook, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
			AssertAllRgbFinite(unprotectedOut, L"Grain guard disabled negative control");
			const double unprotectedRetention = interiorGrainRms(unprotectedOut) / inputRms;

			// DB-9 (P-REPAIR): the bar follows the guard's physics instead of 0.90. This guard is spatial (not a split): it vetoes
			// extrema and non-monotone pixels and still averages a pixel that is monotone along BOTH axes - for i.i.d. grain
			// P = (1/3)^2 = 1/9 of the pixels, each replaced by a 4-tap mean (variance / 4) - so the expected retention is
			// sqrt(1 - (1/9)(3/4)) = 0.957. The interior holds 96 x 96 = 9216 px: the RMS ratio's sampling sigma is about
			// 1 / sqrt(2 x 9216) = 0.0074, so the lower bar is 0.957 - 3 sigma = 0.935 -> 0.93 (the private split's 0.95 is
			// not reachable by a spatial guard on i.i.d. grain). Upper bar unchanged: the debander adds no grain.
			Assert::IsTrue(guardedRetention >= 0.93 && guardedRetention <= 1.05,
				(L"Grain guard must retain >= 0.93 of input grain RMS (guarded=" +
					std::to_wstring(guardedRetention) + L", unprotected=" +
					std::to_wstring(unprotectedRetention) + L")").c_str());
			Assert::IsTrue(unprotectedRetention < 0.75,
				(L"Negative control: unprotected debander must smear grain below 0.75 RMS retention (got " +
					std::to_wstring(unprotectedRetention) + L")").c_str());
			Assert::IsTrue(guardedRetention - unprotectedRetention >= 0.15,
				(L"Grain guard must beat unprotected baseline by >= 0.15 (guarded=" +
					std::to_wstring(guardedRetention) + L", unprotected=" +
					std::to_wstring(unprotectedRetention) + L")").c_str());

			// Chroma stays untouched in both passes.
			for (size_t i = 0; i + 3 < noisyIctcp.size(); i += 4)
			{
				Assert::AreEqual(noisyIctcp[i + 1], guardedOut[i + 1], 0.0f, L"Guarded pass must not touch Ct");
				Assert::AreEqual(noisyIctcp[i + 2], guardedOut[i + 2], 0.0f, L"Guarded pass must not touch Cp");
			}

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(cleanLog, "PreDebandGrainGuardPreservesGrainAgainstUnprotectedNegativeControl");
		}

		// CF-DV P5 GPU invariant: BTB (-0.0625) and WTW (+1.09375) regions pass through vp_dm_pre_deband.glsl
		// without clipping in both ICtCp and RGB modes. Real GPU negative control: rendering the exact same
		// btbWtw input texture into a [0, 1] RGBA16 UNORM target physically clips BTB (>= 0.060 error) and
		// WTW (>= 0.090 error), both > 100x pass-through tolerance and > 100x observed float32 error.
		BEGIN_TEST_METHOD_ATTRIBUTE(PreDebandPreservesBtbAndWtwWithoutClipping)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PreDebandPreservesBtbAndWtwWithoutClipping)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP GPU fixture");
			std::string cleanLog;
			ScopedLogCapture logGuard(fixture, cleanLog);

			ScopedHook debandHook;
			LoadBundledHook(fixture, "vp_dm_pre_deband.glsl", PL_HOOK_RGB, debandHook);

			pl_gpu gpu = fixture.Gpu();
			const pl_fmt fmt32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, static_cast<enum pl_fmt_caps>(
				PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmt32, L"No host-readable RGBA32F format is available");
			const pl_fmt fmtUnorm16 = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 16, 16, static_cast<enum pl_fmt_caps>(
				PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmtUnorm16, L"No host-readable RGBA16 UNORM format is available for negative control");

			// P7-03 (05-#6): 96x64 plate with three 32-px bands (BTB [0,32), Mid [32,64), WTW [64,96))
			// so interior verification stays strictly outside kGuard = ceil(kRadius) + 1 = 9 px from
			// all borders and both 0.50 PQ cliffs (exact bilinear tap support).
			constexpr int kW = 96;
			constexpr int kH = 64;
			constexpr int kBandW = 32;
			// Exact IEEE-754 binary16-and-binary32 dyadic floats (multiples of 1/32) so BTB/WTW/Ct/Cp
			// stay exact even if libplacebo-360 uses an rgba16f intermediate FBO.
			constexpr float kBtb = -0.0625f;     // -2/32
			constexpr float kMid = 0.4375f;      // 14/32
			constexpr float kWtw = 1.09375f;     // 35/32
			constexpr float kPassThroughTol = 4e-4f;
			constexpr double kThrNorm = 32.0 / kCode12Max;
			constexpr double kRadius = 8.0;
			const int kGuard = static_cast<int>(std::ceil(kRadius)) + 1;   // 9 px

			auto runProbe = [&](bool ictcpMode, const wchar_t* label)
			{
				std::vector<float> probe(static_cast<size_t>(kW) * kH * 4u, 1.0f);
				for (int y = 0; y < kH; ++y)
				{
					for (int x = 0; x < kW; ++x)
					{
						const size_t idx = (static_cast<size_t>(y) * kW + static_cast<size_t>(x)) * 4u;
						if (x < kBandW)
						{
							probe[idx + 0] = kBtb;
							probe[idx + 1] = ictcpMode ? 0.0f : kBtb;
							probe[idx + 2] = ictcpMode ? 0.0f : kBtb;
						}
						else if (x < 2 * kBandW)
						{
							probe[idx + 0] = kMid;
							probe[idx + 1] = ictcpMode ? 0.03125f : kMid;
							probe[idx + 2] = ictcpMode ? -0.03125f : kMid;
						}
						else
						{
							probe[idx + 0] = kWtw;
							probe[idx + 1] = ictcpMode ? 0.0f : kWtw;
							probe[idx + 2] = ictcpMode ? 0.0f : kWtw;
						}
						probe[idx + 3] = 1.0f;
					}
				}

				// Upload the btbWtw source texture once and share it between the float32 pass and the UNORM negative control.
				ScopedTex btbWtw{ gpu, nullptr };
				pl_tex_params sp{};
				sp.w = kW;
				sp.h = kH;
				sp.format = fmt32;
				sp.sampleable = true;
				sp.initial_data = probe.data();
				btbWtw.tex = pl_tex_create(gpu, &sp);
				Assert::IsNotNull(btbWtw.tex, L"Failed to create RGBA32F btbWtw source texture");

				ScopedTex dst32{ gpu, nullptr };
				pl_tex_params dp32{};
				dp32.w = kW;
				dp32.h = kH;
				dp32.format = fmt32;
				dp32.renderable = true;
				dp32.host_readable = true;
				dst32.tex = pl_tex_create(gpu, &dp32);
				Assert::IsNotNull(dst32.tex, L"Failed to create RGBA32F target texture");

				BindPreDebandUniforms(debandHook.hook, true, kThrNorm, kRadius, true, ictcpMode);

				pl_render_params params = pl_render_fast_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
				params.fbo_float32 = true;
#endif
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
				params.output_fbo_float32 = true;
#endif
				params.hooks = &debandHook.hook;
				params.num_hooks = 1;

				pl_frame image = MakeFloatRgbFrame(btbWtw.tex, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
				pl_frame out32 = MakeFloatRgbFrame(dst32.tex, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &out32, &params),
					(std::wstring(label) + L": float32 pl_render_image failed").c_str());
				pl_gpu_finish(gpu);

				std::vector<float> out(probe.size(), 0.0f);
				pl_tex_transfer_params dl32{};
				dl32.tex = dst32.tex;
				dl32.ptr = out.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl32), (std::wstring(label) + L": float32 download failed").c_str());
				AssertAllRgbFinite(out, label);

				float maxBtbErr = 0.0f;
				float maxWtwErr = 0.0f;
				float maxMidErr = 0.0f;
				const int channelsToCheck = ictcpMode ? 1 : 3;

				for (int y = kGuard; y < kH - kGuard; ++y)
				{
					for (int x = kGuard; x < kBandW - kGuard; ++x)
					{
						const size_t idx = (static_cast<size_t>(y) * kW + static_cast<size_t>(x)) * 4u;
						for (int c = 0; c < channelsToCheck; ++c)
						{
							const float v = out[idx + static_cast<size_t>(c)];
							Assert::IsTrue(v < -0.05f,
								(std::wstring(label) + L": BTB was clipped (got " + std::to_wstring(v) + L")").c_str());
							maxBtbErr = (std::max)(maxBtbErr, std::fabs(v - kBtb));
						}
					}
					for (int x = kBandW + kGuard; x < 2 * kBandW - kGuard; ++x)
					{
						const size_t idx = (static_cast<size_t>(y) * kW + static_cast<size_t>(x)) * 4u;
						for (int c = 0; c < channelsToCheck; ++c)
							maxMidErr = (std::max)(maxMidErr, std::fabs(out[idx + static_cast<size_t>(c)] - kMid));
					}
					for (int x = 2 * kBandW + kGuard; x < kW - kGuard; ++x)
					{
						const size_t idx = (static_cast<size_t>(y) * kW + static_cast<size_t>(x)) * 4u;
						for (int c = 0; c < channelsToCheck; ++c)
						{
							const float v = out[idx + static_cast<size_t>(c)];
							Assert::IsTrue(v > 1.08f,
								(std::wstring(label) + L": WTW was clipped (got " + std::to_wstring(v) + L")").c_str());
							maxWtwErr = (std::max)(maxWtwErr, std::fabs(v - kWtw));
						}
					}
					// Edge-preservation check across the 0.50 PQ cliff at x = 31 | 32: cliff-adjacent pixels
					// must not smear beyond dm_deband_thr (kThrNorm).
					const size_t leftCliff = (static_cast<size_t>(y) * kW + static_cast<size_t>(kBandW - 1)) * 4u;
					const size_t rightCliff = (static_cast<size_t>(y) * kW + static_cast<size_t>(kBandW)) * 4u;
					Assert::IsTrue(std::fabs(out[leftCliff] - kBtb) <= static_cast<float>(kThrNorm),
						(std::wstring(label) + L": left cliff pixel smeared across 0.50 PQ cliff").c_str());
					Assert::IsTrue(std::fabs(out[rightCliff] - kMid) <= static_cast<float>(kThrNorm),
						(std::wstring(label) + L": right cliff pixel smeared across 0.50 PQ cliff").c_str());
				}

				Assert::IsTrue(maxBtbErr <= kPassThroughTol,
					(std::wstring(label) + L": BTB drifted beyond tolerance: " + std::to_wstring(maxBtbErr)).c_str());
				Assert::IsTrue(maxWtwErr <= kPassThroughTol,
					(std::wstring(label) + L": WTW drifted beyond tolerance: " + std::to_wstring(maxWtwErr)).c_str());
				Assert::IsTrue(maxMidErr <= kPassThroughTol,
					(std::wstring(label) + L": Mid-tone drifted beyond tolerance: " + std::to_wstring(maxMidErr)).c_str());

				// Mandatory real GPU in-test negative control on the EXACT SAME btbWtw input texture and active
				// vp_dm_pre_deband.glsl hook: rendering into a [0, 1] RGBA16 UNORM target physically clamps
				// BTB (< 0 -> 0) and WTW (> 1 -> 1) on GPU, producing >= 0.060 BTB error and >= 0.090 WTW error
				// (> 100x pass-through tolerance and > 100x observed float32 error).
				ScopedTex dstUnorm16{ gpu, nullptr };
				pl_tex_params dpUnorm{};
				dpUnorm.w = kW;
				dpUnorm.h = kH;
				dpUnorm.format = fmtUnorm16;
				dpUnorm.renderable = true;
				dpUnorm.host_readable = true;
				dstUnorm16.tex = pl_tex_create(gpu, &dpUnorm);
				Assert::IsNotNull(dstUnorm16.tex, L"Failed to create RGBA16 UNORM negative-control target texture");

				pl_frame outUnorm = MakeFloatRgbFrame(dstUnorm16.tex, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &outUnorm, &params),
					(std::wstring(label) + L": RGBA16 UNORM negative-control pl_render_image failed").c_str());
				pl_gpu_finish(gpu);

				std::vector<uint16_t> unormRaw(static_cast<size_t>(kW) * kH * 4u, 0u);
				pl_tex_transfer_params dlUnorm{};
				dlUnorm.tex = dstUnorm16.tex;
				dlUnorm.ptr = unormRaw.data();
				Assert::IsTrue(pl_tex_download(gpu, &dlUnorm),
					(std::wstring(label) + L": RGBA16 UNORM negative-control download failed").c_str());

				float maxClampedBtbErr = 0.0f;
				float maxClampedWtwErr = 0.0f;
				for (int y = kGuard; y < kH - kGuard; ++y)
				{
					for (int x = kGuard; x < kBandW - kGuard; ++x)
					{
						const size_t idx = (static_cast<size_t>(y) * kW + static_cast<size_t>(x)) * 4u;
						for (int c = 0; c < channelsToCheck; ++c)
						{
							const float v = static_cast<float>(unormRaw[idx + static_cast<size_t>(c)]) / 65535.0f;
							maxClampedBtbErr = (std::max)(maxClampedBtbErr, std::fabs(v - kBtb));
						}
					}
					for (int x = 2 * kBandW + kGuard; x < kW - kGuard; ++x)
					{
						const size_t idx = (static_cast<size_t>(y) * kW + static_cast<size_t>(x)) * 4u;
						for (int c = 0; c < channelsToCheck; ++c)
						{
							const float v = static_cast<float>(unormRaw[idx + static_cast<size_t>(c)]) / 65535.0f;
							maxClampedWtwErr = (std::max)(maxClampedWtwErr, std::fabs(v - kWtw));
						}
					}
				}
				Assert::IsTrue(maxClampedBtbErr >= 0.060f &&
					maxClampedBtbErr > 100.0f * kPassThroughTol &&
					maxClampedBtbErr > 100.0f * maxBtbErr,
					(std::wstring(label) + L": GPU UNORM negative control BTB error expected >= 0.060 and > 100x observed, got " +
						std::to_wstring(maxClampedBtbErr)).c_str());
				Assert::IsTrue(maxClampedWtwErr >= 0.090f &&
					maxClampedWtwErr > 100.0f * kPassThroughTol &&
					maxClampedWtwErr > 100.0f * maxWtwErr,
					(std::wstring(label) + L": GPU UNORM negative control WTW error expected >= 0.090 and > 100x observed, got " +
						std::to_wstring(maxClampedWtwErr)).c_str());
			};

			runProbe(true, L"ICtCp BTB/WTW probe");
			runProbe(false, L"RGB BTB/WTW probe");

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(cleanLog, "PreDebandPreservesBtbAndWtwWithoutClipping");
		}

		// P-REPAIR R-E5-a (prepair-spec.md E5: there is no clamp and none may be added; owner: BTB/WTW preserved in all cases).
		// The existing BTB/WTW test uses FLAT bands, where I_avg == I_c makes preservation trivial. Here the deband must act:
		// banded staircases (1/64 steps, 16 px stairs) wholly below black (-6/64 .. -2/64) and wholly above white (66/64 .. 70/64),
		// threshold 3 steps (so a one-step neighbour mean is fully blended: w = 1 below 0.6 thr), radius 8, grain guard on (a
		// monotone staircase is neither an extremum nor non-monotone, so the guard leaves it to the deband), ICtCp and RGB-PQ input.
		// Asserted per pixel: the output lies within [min, max] of its 4-tap ring neighbourhood input (RingBounds) up to 1e-3
		// (one binary16 ULP in [1, 2): an rgba16f intermediate FBO; 1/16 of a step); the deband changed > 10 % of each patch;
		// min(output) < 0 on the BTB patch and max(output) > 1 on the WTW patch. Negative controls on the same plate: the output
		// clamped to [0, 1] on the CPU fails the neighbourhood check, and the plate rendered into an RGBA16 UNORM target clips.
		BEGIN_TEST_METHOD_ATTRIBUTE(PreDebandKeepsBandedBtbWtwStaircasesInsideTheRingNeighbourhood)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PreDebandKeepsBandedBtbWtwStaircasesInsideTheRingNeighbourhood)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP GPU fixture");
			std::string cleanLog;
			ScopedLogCapture logGuard(fixture, cleanLog);
			ScopedHook debandHook;
			LoadBundledHook(fixture, "vp_dm_pre_deband.glsl", PL_HOOK_RGB, debandHook);

			constexpr int kW = 80;          // 5 stairs of 16 px
			constexpr int kH = 64;          // BTB staircase in rows [0, 32), WTW staircase in rows [32, 64)
			constexpr int kStairPx = 16;
			constexpr double kStep = 1.0 / 64.0;
			constexpr double kThrNorm = 3.0 * kStep;
			constexpr double kRadius = 8.0;
			constexpr double kTol = 1.0 / 1024.0;
			std::vector<double> plate(static_cast<size_t>(kW) * kH, 0.0);
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW; ++x)
				{
					const int k = x / kStairPx;
					plate[static_cast<size_t>(y) * kW + x] = y < kH / 2 ? (-6 + k) * kStep : (66 + k) * kStep;
				}
			Assert::IsTrue(plate.front() < 0.0 && plate[static_cast<size_t>(kH / 2) * kW - 1] < 0.0, L"setup: BTB patch wholly below 0");
			Assert::IsTrue(plate[static_cast<size_t>(kH / 2) * kW] > 1.0, L"setup: WTW patch wholly above 1");

			for (bool ictcp : { true, false })
			{
				const std::wstring label = ictcp ? L"ICtCp" : L"RGB-PQ";
				const std::vector<float> in = PlateRgba(plate, ictcp);
				BindPreDebandUniforms(debandHook.hook, true, kThrNorm, kRadius, true, ictcp);
				const std::vector<float> out = RenderRgba32fWithHook(fixture, kW, kH, in, debandHook.hook, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
				AssertAllRgbFinite(out, label.c_str());
				const StaircaseCheck btb = CheckStaircase(plate, out, kW, kH, 0, kH / 2, kRadius, kTol, 0.0);
				const StaircaseCheck wtw = CheckStaircase(plate, out, kW, kH, kH / 2, kH, kRadius, kTol, 1.0);
				char text[240];
				snprintf(text, sizeof(text), "BTB: %d/%d changed, %d outside (worst %.6f), min %.5f max %.5f; WTW: %d/%d changed, %d outside (worst %.6f), max %.5f",
					btb.changed, btb.pixels, btb.outside, btb.worstOutside, btb.minOut, btb.maxOut, wtw.changed, wtw.pixels, wtw.outside,
					wtw.worstOutside, wtw.maxOut);
				Logger::WriteMessage(text);
				const std::wstring wtext = label + L": " + std::wstring(text, text + std::strlen(text));
				Assert::IsTrue(btb.changed * 10 > btb.pixels && wtw.changed * 10 > wtw.pixels, (L"the deband acted; " + wtext).c_str());
				Assert::AreEqual(0, btb.outside, (L"BTB outputs inside their ring neighbourhood; " + wtext).c_str());
				Assert::AreEqual(0, wtw.outside, (L"WTW outputs inside their ring neighbourhood; " + wtext).c_str());
				Assert::IsTrue(btb.minOut < 0.0 && btb.maxOut < 0.0, (L"the whole BTB patch stays below black; " + wtext).c_str());
				Assert::IsTrue(wtw.maxOut > 1.0, (L"WTW above white; " + wtext).c_str());

				// Negative control 1: the same output clamped to [0, 1] (what a clamp in the shader would write) fails the check.
				std::vector<float> clamped = out;
				for (size_t i = 0; i < clamped.size(); i += 4)
					clamped[i] = (std::min)(1.0f, (std::max)(0.0f, clamped[i]));
				Assert::IsTrue(CheckStaircase(plate, clamped, kW, kH, 0, kH / 2, kRadius, kTol, 0.0).outside > 0,
					(L"control: a [0, 1] clamp fails the BTB neighbourhood check; " + wtext).c_str());
				Assert::IsTrue(CheckStaircase(plate, clamped, kW, kH, kH / 2, kH, kRadius, kTol, 1.0).outside > 0,
					(L"control: a [0, 1] clamp fails the WTW neighbourhood check; " + wtext).c_str());
				// Negative control 2: the same plate and hook into an RGBA16 UNORM target clip physically.
				const std::vector<float> unorm = RenderUnorm16WithHook(fixture, kW, kH, in, debandHook.hook);
				Assert::IsTrue(CheckStaircase(plate, unorm, kW, kH, 0, kH / 2, kRadius, kTol, 0.0).outside > btb.pixels / 2,
					(L"control: the UNORM target clips the BTB staircase; " + wtext).c_str());
				Assert::IsTrue(CheckStaircase(plate, unorm, kW, kH, kH / 2, kH, kRadius, kTol, 1.0).outside > wtw.pixels / 2,
					(L"control: the UNORM target clips the WTW staircase; " + wtext).c_str());
			}
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(cleanLog, "PreDebandKeepsBandedBtbWtwStaircasesInsideTheRingNeighbourhood");
		}

		// P-REPAIR R-E5-b: staircases CROSSING black (-3/128, -1/128, 1/128, 3/128) and white (125/128 .. 131/128), deband active:
		// no output is pinned at exactly 0.0 or 1.0 where the input was not, unless its ring neighbourhood straddles the value (an
		// average may land there exactly: opposite ring taps on the -1/128 and +1/128 stairs cancel bit-exactly; a clip pins pixels
		// whose whole neighbourhood is on one side). Levels are odd multiples of 1/128 so no input pixel is 0 or 1 itself.
		// Negative control: the output clamped to [0, 1] pins neighbourhood-alone pixels.
		BEGIN_TEST_METHOD_ATTRIBUTE(PreDebandPinsNothingAtZeroOrOneOnCrossingStaircases)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PreDebandPinsNothingAtZeroOrOneOnCrossingStaircases)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP GPU fixture");
			std::string cleanLog;
			ScopedLogCapture logGuard(fixture, cleanLog);
			ScopedHook debandHook;
			LoadBundledHook(fixture, "vp_dm_pre_deband.glsl", PL_HOOK_RGB, debandHook);

			constexpr int kW = 64;          // 4 stairs of 16 px
			constexpr int kH = 64;          // crossing 0 in rows [0, 32), crossing 1 in rows [32, 64)
			constexpr int kStairPx = 16;
			constexpr double kStep = 1.0 / 64.0;
			constexpr double kThrNorm = 3.0 * kStep;
			constexpr double kRadius = 8.0;
			constexpr double kTol = 1.0 / 1024.0;
			std::vector<double> plate(static_cast<size_t>(kW) * kH, 0.0);
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW; ++x)
				{
					const int odd = 2 * (x / kStairPx) - 3;   // -3, -1, 1, 3
					plate[static_cast<size_t>(y) * kW + x] = y < kH / 2 ? odd / 128.0 : (128 + odd) / 128.0;
				}
			for (bool ictcp : { true, false })
			{
				const std::wstring label = ictcp ? L"ICtCp" : L"RGB-PQ";
				BindPreDebandUniforms(debandHook.hook, true, kThrNorm, kRadius, true, ictcp);
				const std::vector<float> out = RenderRgba32fWithHook(fixture, kW, kH, PlateRgba(plate, ictcp), debandHook.hook,
					PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
				AssertAllRgbFinite(out, label.c_str());
				const StaircaseCheck zero = CheckStaircase(plate, out, kW, kH, 0, kH / 2, kRadius, kTol, 0.0);
				const StaircaseCheck one = CheckStaircase(plate, out, kW, kH, kH / 2, kH, kRadius, kTol, 1.0);
				char text[200];
				snprintf(text, sizeof(text), "crossing 0: %d changed, %d pinned (%d alone), %d outside; crossing 1: %d changed, %d pinned (%d alone), %d outside",
					zero.changed, zero.pinned, zero.pinnedAlone, zero.outside, one.changed, one.pinned, one.pinnedAlone, one.outside);
				Logger::WriteMessage(text);
				const std::wstring wtext = label + L": " + std::wstring(text, text + std::strlen(text));
				Assert::IsTrue(zero.changed * 10 > zero.pixels && one.changed * 10 > one.pixels, (L"the deband acted; " + wtext).c_str());
				Assert::AreEqual(0, zero.pinnedAlone + one.pinnedAlone, (L"no clip-pinned output at 0.0 / 1.0; " + wtext).c_str());
				Assert::AreEqual(0, zero.outside + one.outside, (L"crossing staircases inside their ring neighbourhood; " + wtext).c_str());

				std::vector<float> clamped = out;
				for (size_t i = 0; i < clamped.size(); i += 4)
					clamped[i] = (std::min)(1.0f, (std::max)(0.0f, clamped[i]));
				const StaircaseCheck zeroClamped = CheckStaircase(plate, clamped, kW, kH, 0, kH / 2, kRadius, kTol, 0.0);
				const StaircaseCheck oneClamped = CheckStaircase(plate, clamped, kW, kH, kH / 2, kH, kRadius, kTol, 1.0);
				Assert::IsTrue(zeroClamped.pinnedAlone > 0 && zeroClamped.pinned * 100 >= zeroClamped.pixels,
					(L"control: a [0, 1] clamp pins the sub-black stairs at 0.0; " + wtext).c_str());
				Assert::IsTrue(oneClamped.pinnedAlone > 0 && oneClamped.pinned * 100 >= oneClamped.pixels,
					(L"control: a [0, 1] clamp pins the super-white stairs at 1.0; " + wtext).c_str());
			}
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(cleanLog, "PreDebandPinsNothingAtZeroOrOneOnCrossingStaircases");
		}

		// POD2-H3 regression test (WARP): active-picture rect uniforms (dm_active_x0..y1) prevent
		// vp_dm_pre_deband.glsl ring taps and grain-guard neighbor taps from bleeding bright letterbox /
		// blanked bars into adjacent dark PQ shadow pixels, while leaving bar pixels untouched.
		// Same-input negative control with default full-frame active rect [0, 1] exhibits > 0.01 bleed.
		BEGIN_TEST_METHOD_ATTRIBUTE(ActiveRectBlocksLetterboxBarBleedIntoDarkShadows)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ActiveRectBlocksLetterboxBarBleedIntoDarkShadows)
		{
			// Policy/helper verification: NormalizedActiveRect + IntersectNormalizedActiveRect + ShaderParameters.
			const DmPreDeband::ActiveRect rect = DmPreDeband::IntersectNormalizedActiveRect(
				0.0, 16.0, 128.0, 112.0,
				true, 0, 24, 128, 104, 128, 128,
				128, 128);
			Assert::AreEqual(0.0, rect.x0, 1e-12);
			Assert::AreEqual(24.0 / 128.0, rect.y0, 1e-12);
			Assert::AreEqual(1.0, rect.x1, 1e-12);
			Assert::AreEqual(104.0 / 128.0, rect.y1, 1e-12);
			DmPreDeband::Decision activeDec;
			activeDec.active = true;
			activeDec.thresholdNorm = 0.05;
			activeDec.grainGuardOn = true;
			const auto params = DmPreDeband::ShaderParameters(activeDec, 1080, true, rect);
			const double* px0 = FindParam(params, "dm_active_x0");
			const double* py0 = FindParam(params, "dm_active_y0");
			const double* px1 = FindParam(params, "dm_active_x1");
			const double* py1 = FindParam(params, "dm_active_y1");
			Assert::IsTrue(px0 && py0 && px1 && py1, L"ShaderParameters must emit all four dm_active_* uniforms");
			Assert::AreEqual(rect.x0, *px0, 1e-12);
			Assert::AreEqual(rect.y0, *py0, 1e-12);
			Assert::AreEqual(rect.x1, *px1, 1e-12);
			Assert::AreEqual(rect.y1, *py1, 1e-12);

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP GPU fixture");
			std::string cleanLog;
			ScopedLogCapture logGuard(fixture, cleanLog);

			ScopedHook debandHook;
			LoadBundledHook(fixture, "vp_dm_pre_deband.glsl", PL_HOOK_RGB, debandHook);

			constexpr int kW = 128, kH = 128, kBarH = 24;
			constexpr float kDarkI = 0.10f;
			constexpr float kBarI = 0.16f;   // 1-of-4 ring tap yields |I_avg - I_c| = 0.015 < 0.6 * 0.05 -> w = 1.0 bleed
			constexpr double kThrNorm = 0.05;
			constexpr double kRadius = 16.0;

			std::vector<float> ictcpIn(static_cast<size_t>(kW) * kH * 4u, 0.0f);
			for (int y = 0; y < kH; ++y)
			{
				const float valI = (y < kBarH || y >= kH - kBarH) ? kBarI : kDarkI;
				for (int x = 0; x < kW; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * kW + static_cast<size_t>(x)) * 4u;
					ictcpIn[idx + 0] = valI;
					ictcpIn[idx + 1] = 0.0f;
					ictcpIn[idx + 2] = 0.0f;
					ictcpIn[idx + 3] = 1.0f;
				}
			}

			// Guarded pass: active rect excludes top/bottom 24 px bars.
			BindPreDebandUniforms(debandHook.hook, true, kThrNorm, kRadius, true, true);
			SetHookFloatParam(debandHook.hook, "dm_active_x0", rect.x0);
			SetHookFloatParam(debandHook.hook, "dm_active_y0", rect.y0);
			SetHookFloatParam(debandHook.hook, "dm_active_x1", rect.x1);
			SetHookFloatParam(debandHook.hook, "dm_active_y1", rect.y1);
			const std::vector<float> guardedOut = RenderRgba32fWithHook(
				fixture, kW, kH, ictcpIn, debandHook.hook, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
			AssertAllRgbFinite(guardedOut, L"Active-rect guarded pre-deband");

			// Negative control (exact same input texture): full-frame [0, 1] active rect lets ring cross into bars.
			SetHookFloatParam(debandHook.hook, "dm_active_x0", 0.0);
			SetHookFloatParam(debandHook.hook, "dm_active_y0", 0.0);
			SetHookFloatParam(debandHook.hook, "dm_active_x1", 1.0);
			SetHookFloatParam(debandHook.hook, "dm_active_y1", 1.0);
			const std::vector<float> unguardedOut = RenderRgba32fWithHook(
				fixture, kW, kH, ictcpIn, debandHook.hook, PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);
			AssertAllRgbFinite(unguardedOut, L"Full-frame negative control pre-deband");

			float maxGuardedShadowBleed = 0.0f;
			float maxGuardedBarDrift = 0.0f;
			float maxUnguardedShadowBleed = 0.0f;
			for (int y = 0; y < kH; ++y)
			{
				for (int x = 0; x < kW; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * kW + static_cast<size_t>(x)) * 4u;
					if (y >= kBarH && y < kH - kBarH)
					{
						maxGuardedShadowBleed = (std::max)(maxGuardedShadowBleed, std::fabs(guardedOut[idx] - kDarkI));
						if (y < kBarH + 14 || y >= kH - kBarH - 14)
							maxUnguardedShadowBleed = (std::max)(maxUnguardedShadowBleed, std::fabs(unguardedOut[idx] - kDarkI));
					}
					else
					{
						maxGuardedBarDrift = (std::max)(maxGuardedBarDrift, std::fabs(guardedOut[idx] - kBarI));
					}
				}
			}

			Assert::IsTrue(maxGuardedShadowBleed < 1e-4f,
				(L"POD2-H3: guarded active rect must have zero bar bleed into dark shadows (got " +
					std::to_wstring(maxGuardedShadowBleed) + L")").c_str());
			Assert::IsTrue(maxGuardedBarDrift < 1e-4f,
				(L"POD2-H3: pixels outside active rect must remain untouched (got " +
					std::to_wstring(maxGuardedBarDrift) + L")").c_str());
			Assert::IsTrue(maxUnguardedShadowBleed > 0.010f,
				(L"POD2-H3 negative control: unguarded full-frame ring must bleed > 0.010 from bar into shadows (got " +
					std::to_wstring(maxUnguardedShadowBleed) + L")").c_str());

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(cleanLog, "ActiveRectBlocksLetterboxBarBleedIntoDarkShadows");
		}
	};
}
