// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// VP-V GPU hook tests (moved out of Bill's LibplaceboLutParserTests.cpp; test names unchanged).
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/tests/support/DvTrimsContractReference.h>
#include <VP-V/modules/drive/led_measure/LedMeasurementHook.h>
#include <VP-V/modules/output/calibration_lut/CalibrationLutStage.h>
#include <VP-V/segments/OutputSegments.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/custom.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		// GEM-015 / GEM-008 (G1 tests): a float readback of a hook render, the shader as a hook, and the pre-change SDR tone shape
		// shader (tests/fixtures) for the A/B checks. The fixture renders 8-bit; the headroom-only short-circuit and the recovery
		// sum order are float-level properties, so these render a float source into a float target.
		inline pl_frame FloatRgbFrame(pl_tex texture)
		{
			pl_frame frame{};
			frame.num_planes = 1;
			frame.planes[0].texture = texture;
			frame.planes[0].components = 4;
			frame.planes[0].component_mapping[0] = 0;
			frame.planes[0].component_mapping[1] = 1;
			frame.planes[0].component_mapping[2] = 2;
			frame.planes[0].component_mapping[3] = 3;
			frame.repr.sys = PL_COLOR_SYSTEM_RGB;
			frame.repr.levels = PL_COLOR_LEVELS_FULL;
			frame.color.primaries = PL_COLOR_PRIM_BT_709;
			frame.color.transfer = PL_COLOR_TRC_SRGB;
			return frame;
		}

		// The pre-change shader the A/B tests compare against: tests/fixtures next to this file. A missing file FAILS the test.
		inline std::string LoadToneShapeFixture(const std::string& name)
		{
			std::string path = __FILE__;
			const size_t separator = path.find_last_of("\\/");
			Assert::IsTrue(separator != std::string::npos);
			path.resize(separator);
			path += "\\fixtures\\" + name;
			std::ifstream input(path, std::ios::binary);
			std::string source{ std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>() };
			Assert::IsFalse(source.empty(), (std::wstring(L"fixture shader is readable: ") + std::wstring(name.begin(), name.end())).c_str());
			return source;
		}

		// One bundled (or fixture) shader as a libplacebo hook on the fixture's device. Fixture files are named "pre-GEM-015 ...".
		struct ShaderHook
		{
			CustomHookChain::Chain chain;
			const pl_hook* hook = nullptr;

			ShaderHook(TargetLutGpuFixture& fixture, const std::string& file, const char* ruleName)
				: chain({
					[](const std::string& name, std::string& source, std::string& reason)
					{
						source = name.rfind("pre-GEM-015", 0) == 0 ? LoadToneShapeFixture(name) : LoadBundledShader(name.c_str());
						reason = "shader not found";
						return !source.empty();
					},
					[&fixture](const std::string& source) -> const pl_hook*
					{
						return pl_mpv_user_shader_parse(fixture.Gpu(), source.data(), source.size());
					},
					[](const pl_hook*& h) { pl_mpv_user_shader_destroy(&h); } })
			{
				ConfiguredShaderRule rule;
				rule.name = ruleName;
				rule.filename = file;
				chain.Configure({ rule });
				CustomHookChain::TemplateValues values;
				values.outputWidth = values.outputHeight = 64;
				chain.Ensure(values);
				std::vector<const pl_hook*> hooks;
				chain.Collect(false, hooks);
				Assert::AreEqual(size_t{ 1 }, hooks.size(), (std::wstring(L"libplacebo rejected ") + std::wstring(file.begin(), file.end())).c_str());
				Assert::IsTrue((hooks[0]->stages & PL_HOOK_PRE_OUTPUT) != 0);
				hook = hooks[0];
			}
		};

		// A deterministic textured float RGBA field in [lo, hi] (alpha 1): below-black and above-white values included when the
		// range reaches past 0 / 1.
		inline std::vector<float> TexturedField(int width, int height, uint32_t seed, float lo, float hi)
		{
			std::vector<float> rgba(static_cast<size_t>(width) * height * 4);
			uint32_t state = seed;
			auto next = [&state]() { state = state * 1664525u + 1013904223u; return static_cast<float>((state >> 8) & 0xFFFF) / 65535.0f; };
			for (size_t i = 0; i < rgba.size(); i += 4)
			{
				for (int c = 0; c < 3; ++c)
					rgba[i + c] = lo + (hi - lo) * next();
				rgba[i + 3] = 1.0f;
			}
			return rgba;
		}

		// Renders the float field through `hook` (null: no hook) into a 32-bit float target and reads it back (RGBA floats).
		inline std::vector<float> RenderFloatField(TargetLutGpuFixture& fixture, const pl_hook* hook, int width, int height,
			const std::vector<float>& rgba, bool fboFloat32 = false)
		{
			pl_gpu gpu = fixture.Gpu();
			pl_fmt format = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, static_cast<enum pl_fmt_caps>(
				PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(format, L"No host-readable RGBA32F render format is available");
			pl_tex_params sourceParams{};
			sourceParams.w = width;
			sourceParams.h = height;
			sourceParams.format = format;
			sourceParams.sampleable = true;
			sourceParams.initial_data = rgba.data();
			pl_tex source = pl_tex_create(gpu, &sourceParams);
			Assert::IsNotNull(source);
			pl_tex_params targetParams{};
			targetParams.w = width;
			targetParams.h = height;
			targetParams.format = format;
			targetParams.renderable = true;
			targetParams.host_readable = true;
			pl_tex target = pl_tex_create(gpu, &targetParams);
			Assert::IsNotNull(target);
			pl_frame image = FloatRgbFrame(source);
			pl_frame out = FloatRgbFrame(target);
			pl_render_params params = pl_render_fast_params;
			params.dither_params = nullptr;   // deterministic readback
			if (fboFloat32)
			{
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
				params.fbo_float32 = true;
#endif
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
				params.output_fbo_float32 = true;
#endif
			}
			if (hook)
			{
				params.hooks = &hook;
				params.num_hooks = 1;
			}
			Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &out, &params));
			pl_gpu_finish(gpu);
			std::vector<float> result(rgba.size());
			pl_tex_transfer_params download{};
			download.tex = target;
			download.ptr = result.data();
			Assert::IsTrue(pl_tex_download(gpu, &download));
			pl_tex_destroy(gpu, &target);
			pl_tex_destroy(gpu, &source);
			return result;
		}

		inline void SetToneShape(const pl_hook* hook, double headroom, double kneeStart, double strength, double eotf, double recovery)
		{
			Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "headroom", headroom));
			Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "knee_start", kneeStart));
			Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "strength", strength));
			Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "eotf", eotf));
			Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "recovery", recovery));
		}
	}

	TEST_CLASS(SdrToneShapeHookTests)
	{
	public:


		// Delta 13: the SDR tone shape's reference curve.
		TEST_METHOD(SdrToneShapeReferencePlacesWhiteAndRollsOffIntoTheHeadroom)
		{
			const double g = 2.2;
			auto code = [](double c) { return (c - 16.0) / 219.0; };   // limited-range code -> signal
			// Off: identity (no hook is installed either).
			SdrToneShape::Settings off;
			Assert::IsFalse(SdrToneShape::Active(off));
			for (double c : { 16.0, 100.0, 235.0, 255.0 })
				Assert::AreEqual(code(c), SdrToneShape::Map(code(c), g, 0.0, 0.8, 0.0), 1e-12);
			// Headroom 0.15, no knee: code 235 at 85% of peak in light, 255
			// above it, monotonic, below-black kept (sign-preserving).
			const double white = SdrToneShape::Map(code(235.0), g, 0.15, 0.8, 0.0);
			Assert::AreEqual(0.85, std::pow(white, g), 1e-9);
			const double over = SdrToneShape::Map(code(255.0), g, 0.15, 0.8, 0.0);
			Assert::IsTrue(over > white);
			Assert::IsTrue(SdrToneShape::Map(code(4.0), g, 0.15, 0.8, 0.0) < 0.0, L"below-black kept");
			double last = -1.0;
			for (int c = 0; c <= 255; ++c)
			{
				const double v = SdrToneShape::Map(code(c), g, 0.15, 0.8, 0.0);
				Assert::IsTrue(v > last, L"monotonic");
				last = v;
			}
			// The knee (strength 0.5, headroom 0.15): a 200 -> 255 ramp is smooth
			// (no step larger than its neighbours'), monotonic, and nothing clips:
			// 235 and 255 both stay below peak.
			std::vector<double> ramp;
			for (int c = 200; c <= 255; ++c)
				ramp.push_back(SdrToneShape::Map(code(c), g, 0.15, 0.8, 0.5));
			for (size_t i = 1; i < ramp.size(); ++i)
			{
				Assert::IsTrue(ramp[i] > ramp[i - 1], L"knee monotonic");
				if (i >= 2)
					Assert::IsTrue(ramp[i] - ramp[i - 1] <= (ramp[i - 1] - ramp[i - 2]) * 1.05 + 1e-9,
						L"the knee's steps only shrink (no kink, no clip)");
			}
			Assert::IsTrue(ramp.back() > SdrToneShape::Map(code(235.0), g, 0.15, 0.8, 0.5) && ramp.back() <= SdrToneShape::Map(code(255.0), g, 0.15, 0.8, 0.0) + 1e-12, L"WTW above the shaped white, nothing created");
			Assert::IsTrue(SdrToneShape::Map(code(235.0), g, 0.15, 0.8, 0.5) < white, L"the knee lowers white a little");
			// Slope 1 at the knee start: continuous with the straight line.
			double slope = 0.0;
			SdrToneShape::Knee(0.8, 0.8, 0.5, &slope);
			Assert::AreEqual(1.0, slope, 1e-12);
			SdrToneShape::Knee(0.8 + 1e-6, 0.8, 0.5, &slope);
			Assert::AreEqual(1.0, slope, 1e-5);
			// Strength and recovery as the renderer passes them.
			SdrToneShape::Settings knee;
			knee.knee = true;
			knee.kneeStrength = 0.5;
			Assert::IsTrue(SdrToneShape::Active(knee));
			Assert::AreEqual(0.5, SdrToneShape::EffectiveStrength(knee), 1e-12);
			SdrToneShape::Settings headroomOnly;
			headroomOnly.headroom = 0.15;
			Assert::IsTrue(SdrToneShape::Active(headroomOnly));
			Assert::AreEqual(0.0, SdrToneShape::EffectiveStrength(headroomOnly), 1e-12);
			Assert::AreEqual(0.3, SdrToneShape::EffectiveRecovery(knee, 0.3), 1e-12, L"auto follows the profile");
			knee.recovery = 0.0;
			Assert::AreEqual(0.0, SdrToneShape::EffectiveRecovery(knee, 0.3), 1e-12, L"off");
		}

		// dv_trims (2026-10-17): DV trims.glsl matches DolbyVisionTrims::ApplyPixel
		// on the GPU (PQ and gamma signals, neutral = untouched).
		TEST_METHOD(DolbyVisionTrimShaderMatchesItsReference)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string cleanLog;
			fixture.CaptureLog(&cleanLog);
			const std::vector<RgbaPixel> baseline = fixture.RenderCoordinateField(nullptr);
			CustomHookChain::Chain chain({
				[](const std::string& file, std::string& source, std::string& reason)
				{
					source = LoadBundledShader(file.c_str());
					reason = "bundled shader not found";
					return !source.empty();
				},
				[&fixture](const std::string& source) -> const pl_hook*
				{
					return pl_mpv_user_shader_parse(fixture.Gpu(), source.data(), source.size());
				},
				[](const pl_hook*& hook) { pl_mpv_user_shader_destroy(&hook); } });
			ConfiguredShaderRule rule;
			rule.name = "dv_trims";
			rule.filename = "DV trims.glsl";
			chain.Configure({ rule });
			CustomHookChain::TemplateValues values;
			values.outputWidth = values.outputHeight = 64;
			chain.Ensure(values);
			std::vector<const pl_hook*> hooks;
			chain.Collect(false, hooks);
			Assert::AreEqual(size_t{ 1 }, hooks.size(), L"libplacebo rejected DV trims.glsl");
			Assert::IsTrue((hooks[0]->stages & PL_HOOK_PRE_OUTPUT) != 0);
			const pl_hook* hook = hooks[0];
			auto set = [hook](const DolbyVisionTrims::Params& p, const DolbyVisionTrims::Signal& s)
			{
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_slope", p.slope));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_offset", p.offset));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_power", p.power));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_chroma_weight", p.chromaWeight));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_sat_gain", p.saturationGain));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_signal_pq", s.pq ? 1.0 : 0.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_gamma", s.gamma));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_peak_nits", s.peakNits));
				// GEM-012: the per-pixel constants are host parameters now (the host pushes them next to dv_peak_nits).
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_peak_pq", DolbyVisionTrims::PqFromNits(s.peakNits)));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_near_black_nits", DolbyVisionTrims::NitsFromPq(DolbyVisionTrims::kNearBlackPq)));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_kr", s.kr));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_kb", s.kb));
			};
			int checked = 0;
			for (const bool pq : { true, false })
			{
				DolbyVisionTrims::Signal signal;
				signal.pq = pq;
				signal.peakNits = pq ? 600.0 : 100.0;
				if (!pq) { signal.kr = 0.2126; signal.kg = 0.7152; signal.kb = 0.0722; }
				else { signal.kr = 0.2627; signal.kg = 0.6780; signal.kb = 0.0593; }
				set(DolbyVisionTrims::Params(), signal);
				const auto unity = fixture.RenderCoordinateField(hook);
				// Neutral = untouched, exactly, on every channel.
				for (size_t i = 0; i < unity.size(); ++i)
					Assert::IsTrue(baseline[i].r == unity[i].r && baseline[i].g == unity[i].g && baseline[i].b == unity[i].b,
						(L"neutral = untouched (exact) at " + std::to_wstring(i) + L": " +
							std::to_wstring(baseline[i].r) + L"," + std::to_wstring(baseline[i].g) + L"," + std::to_wstring(baseline[i].b) + L" vs " +
							std::to_wstring(unity[i].r) + L"," + std::to_wstring(unity[i].g) + L"," + std::to_wstring(unity[i].b)).c_str());
				// A darkening trim, and a lifting one past 1 (the offset fade-in near
				// black and the shoulder below the peak, reviews C2 / S3).
				for (int variant = 0; variant < 2; ++variant)
				{
				DolbyVisionTrims::Params trim;
				if (variant == 0) { trim.slope = 0.85; trim.offset = 0.02; trim.power = 1.15; trim.chromaWeight = 0.2; trim.saturationGain = 1.2; }
				else { trim.slope = 1.3; trim.offset = 0.1; trim.power = 0.9; trim.chromaWeight = -0.3; trim.saturationGain = 1.15; }
				set(trim, signal);
				const auto trimmed = fixture.RenderCoordinateField(hook);
				int changed = 0, loose = 0;
				for (size_t i = 0; i < trimmed.size(); ++i)
				{
					// libplacebo hands PRE_OUTPUT an rgba16f intermediate: the reference
					// takes the same half-precision input (11-bit significand, D3D11 §3.2.3 RTZ).
					auto half = [](double x)
					{
						if (x == 0.0) return 0.0;
						int e = 0;
						const double m = std::frexp(x, &e);
						return std::ldexp(std::trunc(m * 2048.0) / 2048.0, e);
					};
					double v[3] = { half(baseline[i].r / 255.0), half(baseline[i].g / 255.0), half(baseline[i].b / 255.0) };
					double scale = 0.0;   // the pixel's light scale (largest channel, nits)
					for (int c = 0; c < 3; ++c)
						scale = (std::max)(scale, std::fabs(DolbyVisionTrims::ToNits(v[c], signal)));
					DolbyVisionTrims::ApplyPixel(v, trim, signal);
					const uint8_t got[3] = { trimmed[i].r, trimmed[i].g, trimmed[i].b };
					for (int c = 0; c < 3; ++c)
					{
						// Within 1.5 codes, or (where out = Y' + gain (L - Y) cancels large
						// numbers into a channel of a few nits, at a gamut edge or under a
						// strong saturation gain, and PQ is steep near black) within
						// 5e-4 of the pixel's light in linear light: the GPU's float PQ
						// maths cannot resolve that cancellation more exactly.
						const double expected = 255.0 * (std::min)(1.0, (std::max)(0.0, v[c]));
						const double diff = std::fabs(expected - static_cast<double>(got[c]));
						if (diff <= 1.5)
							continue;
						const double nitsDiff = std::fabs(DolbyVisionTrims::ToNits(expected / 255.0, signal) -
							DolbyVisionTrims::ToNits(got[c] / 255.0, signal));
						Assert::IsTrue(nitsDiff <= 2e-3 * scale + 1e-3, (std::wstring(pq ? L"PQ " : L"gamma ") + L"variant " +
							std::to_wstring(variant) + L" pixel " + std::to_wstring(i) + L" channel " + std::to_wstring(c) + L": " +
							std::to_wstring(expected) + L" vs " + std::to_wstring(got[c])).c_str());
						++loose;
					}
					changed += got[0] != baseline[i].r || got[1] != baseline[i].g || got[2] != baseline[i].b;
					++checked;
				}
				Assert::IsTrue(changed > static_cast<int>(trimmed.size()) / 2, L"the trim changes the picture");
				Assert::IsTrue(loose * 100 <= static_cast<int>(trimmed.size()) * 3 * 5, L"at most 5% of samples beyond 1.5 codes");
				Logger::WriteMessage((std::string(pq ? "PQ" : "gamma") + " variant " + std::to_string(variant) + ": " +
					std::to_string(loose) + " samples beyond 1.5 codes\n").c_str());
				}
			}
			// libplacebo's known PRE_OUTPUT log noise (the output-encoding bug the
			// renderer repairs), as in the SDR tone shape test.
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
			Logger::WriteMessage(("DV trims shader: " + std::to_string(checked) + " pixels matched the reference\n").c_str());
		}

		// DV trims.glsl: the default inverse-LMS parameters are the inverse of the default
		// forward LMS parameters (CPU only: parses the //!PARAM defaults from the shader text).
		TEST_METHOD(DolbyVisionTrimShaderInverseLmsDefaultsInvertForwardDefaults)
		{
			const std::string src = LoadBundledShader("DV trims.glsl");
			Assert::IsFalse(src.empty(), L"bundled DV trims.glsl not found");
			auto def = [&src](const std::string& name)
			{
				const size_t at = src.find("//!PARAM " + name + "\r\n");
				const size_t at2 = at == std::string::npos ? src.find("//!PARAM " + name + "\n") : at;
				Assert::IsTrue(at2 != std::string::npos, L"PARAM missing");
				size_t pos = at2;
				for (;;)
				{
					pos = src.find('\n', pos) + 1;
					Assert::IsTrue(pos != 0 && pos < src.size(), L"default missing");
					if (src.compare(pos, 3, "//!") != 0)
						break;
				}
				return std::stod(src.substr(pos, 32));
			};
			double f[3][3], g[3][3];
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
				{
					const std::string idx = std::to_string(r) + std::to_string(c);
					f[r][c] = def("dv_lms" + idx);
					g[r][c] = def("dv_ilms" + idx);
				}
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
				{
					double sum = 0.0;
					for (int k = 0; k < 3; ++k)
						sum += g[r][k] * f[k][c];
					Assert::AreEqual(r == c ? 1.0 : 0.0, sum, 1e-5);
				}
		}

		// feat/dv-l8 (audit 2026-10-24): DV trims.glsl's L8 path (dv_ext = 1: mid contrast, clip
		// trim, per-hue saturation / hue) matches DvTrimSelection::ApplyPixel, and its ICtCp path
		// (dv_space = 1, the Dolby-style mode) matches DvDolbyStyle::ApplyPixelIctcp, on the GPU,
		// PQ and gamma outputs, with the same tolerance rule as the L2 test above.
		TEST_METHOD(DolbyVisionTrimShaderL8AndIctcpPathsMatchTheirReferences)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string cleanLog;
			fixture.CaptureLog(&cleanLog);
			const std::vector<RgbaPixel> baseline = fixture.RenderCoordinateField(nullptr);
			CustomHookChain::Chain chain({
				[](const std::string& file, std::string& source, std::string& reason)
				{
					source = LoadBundledShader(file.c_str());
					reason = "bundled shader not found";
					return !source.empty();
				},
				[&fixture](const std::string& source) -> const pl_hook*
				{
					return pl_mpv_user_shader_parse(fixture.Gpu(), source.data(), source.size());
				},
				[](const pl_hook*& hook) { pl_mpv_user_shader_destroy(&hook); } });
			ConfiguredShaderRule rule;
			rule.name = "dv_trims";
			rule.filename = "DV trims.glsl";
			chain.Configure({ rule });
			CustomHookChain::TemplateValues values;
			values.outputWidth = values.outputHeight = 64;
			chain.Ensure(values);
			std::vector<const pl_hook*> hooks;
			chain.Collect(false, hooks);
			Assert::AreEqual(size_t{ 1 }, hooks.size(), L"libplacebo rejected DV trims.glsl");
			const pl_hook* hook = hooks[0];
			DvTrimSelection::ExtParams ext;
			ext.base.slope = 1.1; ext.base.offset = 0.02; ext.base.power = 0.95; ext.base.chromaWeight = 0.15; ext.base.saturationGain = 1.1;
			ext.midContrast = 0.2; ext.clipTrim = -0.15;
			const double sat[6] = { 1.2, 1.0, 0.85, 1.0, 1.15, 1.0 }, hue[6] = { 0.0, 8.0, 0.0, -6.0, 0.0, 4.0 };
			for (int k = 0; k < 6; ++k) { ext.saturation[k] = sat[k]; ext.hueDegrees[k] = hue[k]; }
			int checked = 0;
			for (const bool ictcp : { false, true })
				for (const bool pq : { true, false })
				{
					DolbyVisionTrims::Signal signal;
					signal.pq = pq;
					signal.peakNits = pq ? 600.0 : 100.0;
					const pl_raw_primaries* prim = pl_raw_primaries_get(pq ? PL_COLOR_PRIM_BT_2020 : PL_COLOR_PRIM_BT_709);
					const double r[2] = { prim->red.x, prim->red.y }, g[2] = { prim->green.x, prim->green.y };
					const double b[2] = { prim->blue.x, prim->blue.y }, w[2] = { prim->white.x, prim->white.y };
					DolbyVisionTrims::LuminanceWeights(r, g, b, w, signal.kr, signal.kg, signal.kb);
					for (const auto& kv : DvTrimSelection::ShaderParameters(ext))
						Assert::IsTrue(CustomHookChain::SetHookParameter(hook, kv.first, kv.second));
					for (const auto& kv : DvDolbyStyle::ShaderParameters(ictcp, prim))
						Assert::IsTrue(CustomHookChain::SetHookParameter(hook, kv.first, kv.second));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_signal_pq", pq ? 1.0 : 0.0));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_gamma", signal.gamma));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_peak_nits", signal.peakNits));
					// GEM-012: the per-pixel constants are host parameters now (the host pushes them next to dv_peak_nits).
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_peak_pq", DolbyVisionTrims::PqFromNits(signal.peakNits)));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_near_black_nits", DolbyVisionTrims::NitsFromPq(DolbyVisionTrims::kNearBlackPq)));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_kr", signal.kr));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_kb", signal.kb));
					const DvDolbyStyle::IctcpSignal is = DvDolbyStyle::MakeSignal(signal, r, g, b, w);
					const auto trimmed = fixture.RenderCoordinateField(hook);
					int changed = 0, loose = 0;
					int bracketSamples = 0, bracketInside = 0, extraClauseSamples = 0;
					int extraNearest05 = 0, extraRtz05 = 0, extraNitsTol = 0;
					for (size_t i = 0; i < trimmed.size(); ++i)
					{
						// Match D3D11 float->binary16 RTZ truncation on libplacebo's rgba16f intermediate input
						// (consistent with the output RTZ handling below; RNE vs RTZ pushed L8 PQ to 200 and
						// ICtCp PQ past 5% of samples beyond 1.5 codes on the 64x64 coordinate field).
						auto half = [](double x)
						{
							if (x == 0.0) return 0.0;
							const double ax = std::fabs(x);
							int e = 0;
							(void)std::frexp(ax, &e);
							const double ulp = std::ldexp(1.0, (std::max)(e - 11, -24));
							const double q = std::floor(ax / ulp) * ulp;
							return x < 0.0 ? -q : q;
						};
						double inBase[3] = { half(baseline[i].r / 255.0), half(baseline[i].g / 255.0), half(baseline[i].b / 255.0) };
						double v[3] = { inBase[0], inBase[1], inBase[2] };
						double scale = 0.0;
						for (int c = 0; c < 3; ++c)
							scale = (std::max)(scale, std::fabs(DolbyVisionTrims::ToNits(v[c], signal)));
						auto evalRef = [&](const double inRgb[3], double outRgb[3]) {
							outRgb[0] = inRgb[0]; outRgb[1] = inRgb[1]; outRgb[2] = inRgb[2];
							if (ictcp)
								DvDolbyStyle::ApplyPixelIctcp(outRgb, ext, is);
							else
								DvTrimSelection::ApplyPixel(outRgb, ext, signal);
						};
						evalRef(inBase, v);
						const uint8_t got[3] = { trimmed[i].r, trimmed[i].g, trimmed[i].b };
						for (int c = 0; c < 3; ++c)
						{
							const double expected = 255.0 * (std::min)(1.0, (std::max)(0.0, v[c]));
							const double diff = std::fabs(expected - static_cast<double>(got[c]));
							if (diff <= 1.5)
								continue;
							const double nitsDiff = std::fabs(DolbyVisionTrims::ToNits(expected / 255.0, signal) -
								DolbyVisionTrims::ToNits(got[c] / 255.0, signal));
							bool ok = nitsDiff <= 2e-3 * scale + 1e-3;
							if (!ok)
							{
								++bracketSamples;
								// AUDIT-3-8-R2-A §5 granted waiver: shader must lie between the CPU results for
								// the input one half-float step down and up, plus today's tolerance (no wider constant).
								auto halfStep = [](double x, int dir) -> double {
									const double ax = std::fabs(x);
									if (ax == 0.0) return dir > 0 ? std::ldexp(1.0, -24) : -std::ldexp(1.0, -24);
									int e = 0;
									(void)std::frexp(ax, &e);
									const double ulp = std::ldexp(1.0, (std::max)(e - 11, -24));
									return x + dir * ulp;
								};
								double loExp = expected, hiExp = expected;
								double loIn[3] = { inBase[0], inBase[1], inBase[2] };
								double hiIn[3] = { inBase[0], inBase[1], inBase[2] };
								for (int ch = 0; ch < 3; ++ch)
								{
									const double orig = inBase[ch];
									double rDown[3], rUp[3];
									loIn[ch] = halfStep(orig, -1); evalRef(loIn, rDown); loIn[ch] = orig;
									hiIn[ch] = halfStep(orig, +1); evalRef(hiIn, rUp); hiIn[ch] = orig;
									const double eDown = 255.0 * (std::min)(1.0, (std::max)(0.0, rDown[c]));
									const double eUp = 255.0 * (std::min)(1.0, (std::max)(0.0, rUp[c]));
									loExp = (std::min)(loExp, (std::min)(eDown, eUp));
									hiExp = (std::max)(hiExp, (std::max)(eDown, eUp));
								}
								const double gotF = static_cast<double>(got[c]);
								const double tol = 2e-3 * scale + 1e-3;
								if (gotF >= loExp && gotF <= hiExp)
								{
									++bracketInside;
									ok = true;
								}
								else
								{
									const double nearestExp = (gotF < loExp) ? loExp : hiExp;
									const double nearestNitsDiff = std::fabs(
										DolbyVisionTrims::ToNits(nearestExp / 255.0, signal) -
										DolbyVisionTrims::ToNits(gotF / 255.0, signal));
									// Exact 8-bit integer rounding (<= 0.5 code) on the half-float bracket boundary
									// (including D3D11 RTZ float->binary16 conversion on the rgba16f intermediate output,
									// e.g. 181.5076/255 truncates to 181.4136/255 -> 181).
									auto halfRtz = [](double x) -> double {
										if (x == 0.0) return 0.0;
										const double ax = std::fabs(x);
										int e = 0;
										(void)std::frexp(ax, &e);
										const double ulp = std::ldexp(1.0, (std::max)(e - 11, -24));
										const double q = std::floor(ax / ulp) * ulp;
										return x < 0.0 ? -q : q;
									};
									const double nearestRtzExp = 255.0 * halfRtz(nearestExp / 255.0);
									const bool hitNearest05 = std::fabs(gotF - nearestExp) <= 0.5;
									const bool hitRtz05 = std::fabs(gotF - nearestRtzExp) <= 0.5;
									const bool hitNitsTol = nearestNitsDiff <= tol;
									ok = hitNearest05 || hitRtz05 || hitNitsTol;
									if (ok)
									{
										++extraClauseSamples;
										if (hitNearest05) ++extraNearest05;
										else if (hitRtz05) ++extraRtz05;
										else if (hitNitsTol) ++extraNitsTol;
									}
								}
							}
							Assert::IsTrue(ok, (std::wstring(ictcp ? L"ICtCp " : L"L8 ") + (pq ? L"PQ" : L"gamma") +
								L" pixel " + std::to_wstring(i) + L" channel " + std::to_wstring(c) + L": " +
								std::to_wstring(expected) + L" vs " + std::to_wstring(got[c])).c_str());
							++loose;
						}
						changed += got[0] != baseline[i].r || got[1] != baseline[i].g || got[2] != baseline[i].b;
						++checked;
					}
					Assert::IsTrue(changed > static_cast<int>(trimmed.size()) / 2, L"the trim changes the picture");
					Assert::IsTrue(loose * 100 <= static_cast<int>(trimmed.size()) * 3 * 5, L"at most 5% of samples beyond 1.5 codes");
					Logger::WriteMessage((std::string(ictcp ? "ICtCp " : "L8 ") + (pq ? "PQ" : "gamma") + ": " + std::to_string(loose) +
						" samples beyond 1.5 codes (bracket=" + std::to_string(bracketSamples) +
						", inside=" + std::to_string(bracketInside) +
						", extraClause=" + std::to_string(extraClauseSamples) +
						" [nearest0.5=" + std::to_string(extraNearest05) +
						", rtz0.5=" + std::to_string(extraRtz05) +
						", nitsTol=" + std::to_string(extraNitsTol) + "])\n").c_str());
				}
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
			Logger::WriteMessage(("DV trims shader (L8 / ICtCp): " + std::to_string(checked) + " pixels matched the references\n").c_str());
		}

		// SW-COLOUR SCO-C-8 (owner OQ-1 YES, 2026-12-05): shaders/DV trims.glsl keeps the above-white chroma excess on the
		// GPU (WARP unless VP_TEST_GPU=hardware): the L2 path (dv_space 0, dv_ext 0) and the ICtCp path (dv_space 1), PQ
		// output, peak 600 nits, saturation 0.25, luminance trims neutral. The coordinate field's pixels whose luminance
		// (or ICtCp intensity) is above PQ(600 nits) are above the trims' peak (t > 1).
		// The reference is the CONTRACT (tests/support/DvTrimsContractReference.h: Y2 + gain * C_in + C_ex; ICtCp
		// (Ct, Cp) / t trimmed, the remainder unchanged), not the production CPU mirror, so a shader left at the base
		// formula fails whatever the mirrors do. Tolerance: the neighbours' rule and its derivation
		// (DolbyVisionTrimShaderMatchesItsReference): within 1.5 codes, or within 2e-3 of the pixel's light + 1e-3 nits
		// in linear light (float PQ cannot resolve the cancellation more exactly); at most 5% of samples beyond 1.5 codes.
		// Fails at e25669215: the shader scales the whole chroma by the gain above white.
		// Negative control (on the references, per channel): a channel discriminates when no 8-bit code is acceptable
		// under that rule for both the frozen base reference and the contract. At least 1% of the field's pixels must have
		// a discriminating channel on each path, so a shader that still matches the base formula (as the parity tests
		// above require of the base shader) cannot pass. ICtCp pixels whose reference ran the out-of-gamut bisection
		// (base or contract) are excluded: the contract does not pin how the bisection treats the remainder.
		BEGIN_TEST_METHOD_ATTRIBUTE(DolbyVisionTrimShaderKeepsTheAboveWhiteChromaExcess)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DolbyVisionTrimShaderKeepsTheAboveWhiteChromaExcess)
		{
			using namespace DvTrimsContractRef;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string cleanLog;
			fixture.CaptureLog(&cleanLog);
			const std::vector<RgbaPixel> baseline = fixture.RenderCoordinateField(nullptr);
			CustomHookChain::Chain chain({
				[](const std::string& file, std::string& source, std::string& reason)
				{
					source = LoadBundledShader(file.c_str());
					reason = "bundled shader not found";
					return !source.empty();
				},
				[&fixture](const std::string& source) -> const pl_hook*
				{
					return pl_mpv_user_shader_parse(fixture.Gpu(), source.data(), source.size());
				},
				[](const pl_hook*& hook) { pl_mpv_user_shader_destroy(&hook); } });
			ConfiguredShaderRule rule;
			rule.name = "dv_trims";
			rule.filename = "DV trims.glsl";
			chain.Configure({ rule });
			CustomHookChain::TemplateValues values;
			values.outputWidth = values.outputHeight = 64;
			chain.Ensure(values);
			std::vector<const pl_hook*> hooks;
			chain.Collect(false, hooks);
			Assert::AreEqual(size_t{ 1 }, hooks.size(), L"libplacebo rejected DV trims.glsl");
			const pl_hook* hook = hooks[0];

			const pl_raw_primaries* prim = pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020);
			const double r[2] = { prim->red.x, prim->red.y }, g[2] = { prim->green.x, prim->green.y };
			const double b[2] = { prim->blue.x, prim->blue.y }, w[2] = { prim->white.x, prim->white.y };
			DolbyVisionTrims::Signal signal = DvTrimsContractRef::PqSignal(600.0);
			DolbyVisionTrims::LuminanceWeights(r, g, b, w, signal.kr, signal.kg, signal.kb);
			const DvDolbyStyle::IctcpSignal is = DvDolbyStyle::MakeSignal(signal, r, g, b, w);
			DvTrimSelection::ExtParams trim;
			trim.base.saturationGain = 0.25;
			Assert::IsTrue(DvTrimSelection::ExtrasNeutral(trim), L"precondition: the L2 arithmetic (dv_ext 0)");

			auto half = [](double x)
			{
				if (x == 0.0) return 0.0;
				int e = 0;
				const double m = std::frexp(x, &e);
				return std::ldexp(std::round(m * 2048.0) / 2048.0, e);
			};
			auto codeOf = [](double v) { return 255.0 * (std::min)(1.0, (std::max)(0.0, v)); };
			auto acceptable = [&signal](double expectedCode, double got, double scale)
			{
				if (std::fabs(expectedCode - got) <= 1.5)
					return true;
				const double nitsDiff = std::fabs(DolbyVisionTrims::ToNits(expectedCode / 255.0, signal) -
					DolbyVisionTrims::ToNits(got / 255.0, signal));
				return nitsDiff <= 2e-3 * scale + 1e-3;
			};
			for (const bool ictcp : { false, true })
			{
				for (const auto& kv : DvTrimSelection::ShaderParameters(trim))
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, kv.first, kv.second));
				for (const auto& kv : DvDolbyStyle::ShaderParameters(ictcp, prim))
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, kv.first, kv.second));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_signal_pq", 1.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_gamma", signal.gamma));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_peak_nits", signal.peakNits));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_peak_pq", DolbyVisionTrims::PqFromNits(signal.peakNits)));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_near_black_nits",
					DolbyVisionTrims::NitsFromPq(DolbyVisionTrims::kNearBlackPq)));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_kr", signal.kr));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_kb", signal.kb));
				const auto trimmed = fixture.RenderCoordinateField(hook);
				int compared = 0, excluded = 0, loose = 0, aboveWhite = 0, discriminating = 0;
				for (size_t i = 0; i < trimmed.size(); ++i)
				{
					const double v[3] = { half(baseline[i].r / 255.0), half(baseline[i].g / 255.0), half(baseline[i].b / 255.0) };
					double scale = 0.0;
					for (int c = 0; c < 3; ++c)
						scale = (std::max)(scale, std::fabs(DolbyVisionTrims::ToNits(v[c], signal)));
					double base[3] = { v[0], v[1], v[2] }, contract[3] = { v[0], v[1], v[2] };
					bool above = false;
					if (ictcp)
					{
						bool baseBisected = false, contractBisected = false;
						IctcpPixel(base, trim, is, nullptr, false, false, &baseBisected);
						IctcpPixel(contract, trim, is, nullptr, false, true, &contractBisected);
						if (baseBisected || contractBisected)
						{
							++excluded;
							continue;
						}
						double pos[3], ictcpIn[3];
						for (int c = 0; c < 3; ++c)
							pos[c] = (std::max)(0.0, DolbyVisionTrims::ToNits(v[c], signal));
						if (pos[0] + pos[1] + pos[2] > 0.0)
						{
							DvDolbyStyle::ToIctcp(pos, is.toLms, ictcpIn);
							above = ictcpIn[0] > DolbyVisionTrims::PqFromNits(signal.peakNits);
						}
					}
					else
					{
						BaseL2::ApplyPixel(base, trim.base, signal);
						const RgbSplit a = Analyse(v, signal, trim.base.saturationGain, trim.base.chromaWeight, &L2CurveThunk, &trim.base);
						above = a.Y > 0.0 && a.t > 1.0;
						if (above)
						{
							Assert::IsTrue(a.loopIdle, L"precondition: a desaturating gain never reaches the limit loop");
							double nits[3];
							ContractRgbNits(a, nits);
							for (int c = 0; c < 3; ++c)
								contract[c] = DolbyVisionTrims::FromNits(nits[c], signal);
						}
						else
						{
							for (int c = 0; c < 3; ++c)
								contract[c] = base[c];
						}
					}
					aboveWhite += above ? 1 : 0;
					const double got[3] = { static_cast<double>(trimmed[i].r), static_cast<double>(trimmed[i].g),
						static_cast<double>(trimmed[i].b) };
					bool pixelDiscriminates = false;
					for (int c = 0; c < 3; ++c)
					{
						const double expected = codeOf(contract[c]);
						Assert::IsTrue(acceptable(expected, got[c], scale), (std::wstring(ictcp ? L"ICtCp" : L"L2") +
							L" SCO-C-8: GPU vs the above-white contract at pixel " + std::to_wstring(i) + L" channel " +
							std::to_wstring(c) + L": contract " + std::to_wstring(expected) + L", base " +
							std::to_wstring(codeOf(base[c])) + L", GPU " + std::to_wstring(got[c])).c_str());
						loose += std::fabs(expected - got[c]) > 1.5 ? 1 : 0;
						const double baseCode = codeOf(base[c]);
						bool overlap = std::fabs(baseCode - expected) <= 3.0;   // a code within 1.5 of both exists
						for (int k = 0; k <= 255 && !overlap; ++k)
							overlap = acceptable(baseCode, k, scale) && acceptable(expected, k, scale);
						pixelDiscriminates = pixelDiscriminates || !overlap;
					}
					discriminating += pixelDiscriminates ? 1 : 0;
					++compared;
				}
				const int field = static_cast<int>(trimmed.size());
				Logger::WriteMessage((std::string(ictcp ? "ICtCp" : "L2") + " above-white: " + std::to_string(aboveWhite) +
					" pixels above the peak, " + std::to_string(discriminating) + " discriminating, " + std::to_string(excluded) +
					" excluded (bisection), " + std::to_string(loose) + " samples beyond 1.5 codes\n").c_str());
				Assert::IsTrue(compared * 2 >= field, L"most of the field is compared");
				Assert::IsTrue(discriminating * 100 >= field, L"negative control: >= 1% of the pixels tell the base from the contract");
				Assert::IsTrue(loose * 100 <= compared * 3 * 5, L"at most 5% of samples beyond 1.5 codes");
			}
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
		}

		// Delta 13: the shader matches its reference on the GPU.
		TEST_METHOD(SdrToneShapeShaderMatchesItsReference)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			std::string cleanLog;
			fixture.CaptureLog(&cleanLog);
			const std::vector<RgbaPixel> baseline = fixture.RenderCoordinateField(nullptr);
			CustomHookChain::Chain chain({
				[](const std::string& file, std::string& source, std::string& reason)
				{
					source = LoadBundledShader(file.c_str());
					reason = "bundled shader not found";
					return !source.empty();
				},
				[&fixture](const std::string& source) -> const pl_hook*
				{
					return pl_mpv_user_shader_parse(fixture.Gpu(), source.data(), source.size());
				},
				[](const pl_hook*& hook) { pl_mpv_user_shader_destroy(&hook); } });
			ConfiguredShaderRule rule;
			rule.name = "sdr_tone_shape";
			rule.filename = "SDR tone shape.glsl";
			chain.Configure({ rule });
			CustomHookChain::TemplateValues values;
			values.outputWidth = values.outputHeight = 64;
			chain.Ensure(values);
			std::vector<const pl_hook*> hooks;
			chain.Collect(false, hooks);
			Assert::AreEqual(size_t{ 1 }, hooks.size(), L"libplacebo rejected SDR tone shape.glsl");
			Assert::IsTrue((hooks[0]->stages & PL_HOOK_PRE_OUTPUT) != 0);
			const pl_hook* hook = hooks[0];
			auto set = [hook](double headroom, double strength, double recovery = 0.0, double kneeStart = 0.8)
			{
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "headroom", headroom));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "knee_start", kneeStart));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "strength", strength));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "eotf", 2.2));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "recovery", recovery));
			};
			set(0.0, 0.0);
			const auto unity = fixture.RenderCoordinateField(hook);
			for (size_t i = 0; i < unity.size(); ++i)
			{
				Assert::AreEqual(static_cast<int>(baseline[i].r), static_cast<int>(unity[i].r), L"neutral R = untouched");
				Assert::AreEqual(static_cast<int>(baseline[i].g), static_cast<int>(unity[i].g), L"neutral G = untouched");
				Assert::AreEqual(static_cast<int>(baseline[i].b), static_cast<int>(unity[i].b), L"neutral B = untouched");
			}
			for (const double strength : { 0.0, 0.5, 1.0 })
			{
				set(0.15, strength);
				const auto shaped = fixture.RenderCoordinateField(hook);
				for (size_t x = 0; x < shaped.size(); ++x)
				{
					const double expectedR = 255.0 * SdrToneShape::Map(baseline[x].r / 255.0, 2.2, 0.15, 0.8, strength);
					const double expectedG = 255.0 * SdrToneShape::Map(baseline[x].g / 255.0, 2.2, 0.15, 0.8, strength);
					const double expectedB = 255.0 * SdrToneShape::Map(baseline[x].b / 255.0, 2.2, 0.15, 0.8, strength);
					Assert::AreEqual(expectedR, static_cast<double>(shaped[x].r), 1.5,
						(L"R x " + std::to_wstring(x) + L" strength " + std::to_wstring(strength)).c_str());
					Assert::AreEqual(expectedG, static_cast<double>(shaped[x].g), 1.5,
						(L"G x " + std::to_wstring(x) + L" strength " + std::to_wstring(strength)).c_str());
					Assert::AreEqual(expectedB, static_cast<double>(shaped[x].b), 1.5,
						(L"B x " + std::to_wstring(x) + L" strength " + std::to_wstring(strength)).c_str());
					if (x % 64 != 0)
						Assert::IsTrue(shaped[x].r >= shaped[x - 1].r, L"R monotonic");
					if (x % 64 != 0)
						Assert::IsTrue(shaped[x].b >= shaped[x - 1].b, L"B monotonic");
					if (x >= 64)
						Assert::IsTrue(shaped[x].g >= shaped[x - 64].g, L"G monotonic");
				}
			}
			// Contrast recovery on a smooth ramp: almost no local detail, so the
			// picture stays within a code of the knee alone.
			set(0.15, 0.5, 2.0);
			const auto recovered = fixture.RenderCoordinateField(hook);
			set(0.15, 0.5, 0.0);
			const auto plain = fixture.RenderCoordinateField(hook);
			for (size_t x = 2; x + 2 < plain.size(); ++x)
			{
				Assert::IsTrue(std::abs(static_cast<int>(recovered[x].r) - static_cast<int>(plain[x].r)) <= 1,
					L"recovery adds nothing on a smooth ramp (R)");
				Assert::IsTrue(std::abs(static_cast<int>(recovered[x].g) - static_cast<int>(plain[x].g)) <= 1,
					L"recovery adds nothing on a smooth ramp (G)");
				Assert::IsTrue(std::abs(static_cast<int>(recovered[x].b) - static_cast<int>(plain[x].b)) <= 1,
					L"recovery adds nothing on a smooth ramp (B)");
			}
			// Contrast recovery on a 2-pixel vertical stripe pattern inside the knee (knee_start=0.5):
			// the 5x5 stride-2 blur sees opposite stripes at +-2 px, so recovery=2.0 must raise local contrast.
			{
				pl_gpu gpu = fixture.Gpu();
				const enum pl_fmt_caps caps = static_cast<enum pl_fmt_caps>(
					PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE);
				pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8, caps);
				Assert::IsNotNull(fmt);
				std::vector<RgbaPixel> stripes(64 * 64);
				for (int y = 0; y < 64; ++y)
					for (int x = 0; x < 64; ++x)
					{
						const uint8_t v = ((x / 2) & 1) ? 245 : 215;
						stripes[static_cast<size_t>(y) * 64 + x] = { v, v, v, 255 };
					}
				pl_tex_params sp{}; sp.w = 64; sp.h = 64; sp.format = fmt; sp.sampleable = true; sp.initial_data = stripes.data();
				pl_tex_params tp{}; tp.w = 64; tp.h = 64; tp.format = fmt; tp.renderable = true; tp.host_readable = true;
				pl_tex srcTex = pl_tex_create(gpu, &sp), dstTex = pl_tex_create(gpu, &tp);
				Assert::IsTrue(srcTex && dstTex);
				auto renderStripes = [&](double rec) {
					set(0.15, 0.8, rec, 0.5);
					pl_frame img = TargetLutGpuFixture::MakeRgbFrame(srcTex);
					pl_frame out = TargetLutGpuFixture::MakeRgbFrame(dstTex);
					pl_render_params rp = pl_render_fast_params;
					rp.hooks = &hook;
					rp.num_hooks = 1;
					Assert::IsTrue(pl_render_image(fixture.Renderer(), &img, &out, &rp));
					pl_gpu_finish(gpu);
					std::vector<RgbaPixel> px(64 * 64);
					pl_tex_transfer_params dl{}; dl.tex = dstTex; dl.ptr = px.data();
					Assert::IsTrue(pl_tex_download(gpu, &dl));
					return px;
				};
				const auto sPlain = renderStripes(0.0);
				const auto sRec = renderStripes(2.0);
				pl_tex_destroy(gpu, &srcTex);
				pl_tex_destroy(gpu, &dstTex);
				double plainContrast = 0.0, recContrast = 0.0;
				int pairs = 0;
				for (int y = 8; y < 56; ++y)
					for (int x = 8; x < 56; x += 4)
					{
						const size_t lo = static_cast<size_t>(y) * 64 + x;
						const size_t hi = static_cast<size_t>(y) * 64 + (x + 2);
						plainContrast += static_cast<double>(sPlain[hi].r) - static_cast<double>(sPlain[lo].r);
						recContrast += static_cast<double>(sRec[hi].r) - static_cast<double>(sRec[lo].r);
						++pairs;
					}
				plainContrast /= pairs;
				recContrast /= pairs;
				Assert::IsTrue(recContrast > plainContrast + 1.0,
					(L"contrast recovery must raise stripe contrast inside the knee: plain=" +
						std::to_wstring(plainContrast) + L" rec=" + std::to_wstring(recContrast)).c_str());
			}
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
		}

		// GEM-008: DV trims.glsl on a BT.1886 or sRGB output (dv_trc_kind 1 / 2, dv_trc_param = the BT.1886 b) matches
		// DolbyVisionTrims::ApplyPixel with the same transfer Signal on the GPU, with the tolerance rule of the other DV trims
		// reference tests, and the transfer parameters are what makes the difference (the same trim with dv_trc_kind 0, the
		// pure-power path of the old shader, lands several codes away). The display black is 5 nits on a 100-nit peak (b about
		// 0.4) so the difference is large against the tolerance. Before the fix the shader had no dv_trc_kind / dv_trc_param.
		TEST_METHOD(DolbyVisionTrimShaderBt1886MatchesItsReference)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string cleanLog;
			fixture.CaptureLog(&cleanLog);
			const std::vector<RgbaPixel> baseline = fixture.RenderCoordinateField(nullptr);
			ShaderHook trims(fixture, "DV trims.glsl", "dv_trims");
			const pl_hook* hook = trims.hook;
			auto half = [](double x)
			{
				if (x == 0.0) return 0.0;
				int e = 0;
				const double m = std::frexp(x, &e);
				return std::ldexp(std::round(m * 2048.0) / 2048.0, e);   // libplacebo hands PRE_OUTPUT an rgba16f intermediate
			};
			int checked = 0;
			for (const enum pl_color_transfer trc : { PL_COLOR_TRC_BT_1886, PL_COLOR_TRC_SRGB })
			{
				const bool bt1886 = trc == PL_COLOR_TRC_BT_1886;
				const std::wstring name = bt1886 ? L"BT.1886" : L"sRGB";
				pl_color_space colour{};
				colour.primaries = PL_COLOR_PRIM_BT_709;
				colour.transfer = trc;
				colour.hdr.max_luma = 100.0f;
				colour.hdr.min_luma = 5.0f;
				pl_color_space_infer(&colour);
				DolbyVisionTrims::Signal signal;
				signal.pq = false;
				signal.gamma = bt1886 ? 2.4 : 2.2;
				signal.peakNits = 100.0;
				signal.kr = 0.2126; signal.kg = 0.7152; signal.kb = 0.0722;
				Assert::IsTrue(ExtendedRange::DescribeTransfer(colour, true, signal.transfer));
				Assert::IsTrue(signal.transfer.kind == (bt1886 ? ExtendedRange::TransferKind::Bt1886 : ExtendedRange::TransferKind::Srgb));
				if (bt1886)
					Assert::IsTrue(signal.transfer.param > 0.3f, L"a 5-nit black on a 100-nit peak gives a large offset b");
				auto set = [hook](const DolbyVisionTrims::Params& p, const DolbyVisionTrims::Signal& s, double kind)
				{
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_slope", p.slope));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_offset", p.offset));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_power", p.power));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_chroma_weight", p.chromaWeight));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_sat_gain", p.saturationGain));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_signal_pq", 0.0));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_gamma", s.gamma));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_trc_kind", kind));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_trc_param", kind > 0.5 ? static_cast<double>(s.transfer.param) : 0.0));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_peak_nits", s.peakNits));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_peak_pq", DolbyVisionTrims::PqFromNits(s.peakNits)));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_near_black_nits", DolbyVisionTrims::NitsFromPq(DolbyVisionTrims::kNearBlackPq)));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_kr", s.kr));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "dv_kb", s.kb));
				};
				const double kind = static_cast<double>(static_cast<int>(signal.transfer.kind));
				// Neutral = untouched (within a code: the round trip through the transfer is not bit exact).
				set(DolbyVisionTrims::Params(), signal, kind);
				const auto unity = fixture.RenderCoordinateField(hook);
				for (size_t i = 0; i < unity.size(); ++i)
					Assert::IsTrue(std::abs(static_cast<int>(unity[i].r) - baseline[i].r) <= 1 && std::abs(static_cast<int>(unity[i].g) - baseline[i].g) <= 1 &&
						std::abs(static_cast<int>(unity[i].b) - baseline[i].b) <= 1, (name + L": neutral = untouched at " + std::to_wstring(i)).c_str());
				for (int variant = 0; variant < 2; ++variant)
				{
					DolbyVisionTrims::Params trim;
					if (variant == 0) { trim.slope = 0.85; trim.offset = 0.02; trim.power = 1.15; trim.chromaWeight = 0.2; trim.saturationGain = 1.2; }
					else { trim.slope = 1.3; trim.offset = 0.1; trim.power = 0.9; trim.chromaWeight = -0.3; trim.saturationGain = 1.15; }
					set(trim, signal, kind);
					const auto trimmed = fixture.RenderCoordinateField(hook);
					int changed = 0, loose = 0;
					for (size_t i = 0; i < trimmed.size(); ++i)
					{
						double v[3] = { half(baseline[i].r / 255.0), half(baseline[i].g / 255.0), half(baseline[i].b / 255.0) };
						double scale = 0.0;
						for (int c = 0; c < 3; ++c)
							scale = (std::max)(scale, std::fabs(DolbyVisionTrims::ToNits(v[c], signal)));
						DolbyVisionTrims::ApplyPixel(v, trim, signal);
						const uint8_t got[3] = { trimmed[i].r, trimmed[i].g, trimmed[i].b };
						for (int c = 0; c < 3; ++c)
						{
							const double expected = 255.0 * (std::min)(1.0, (std::max)(0.0, v[c]));
							const double diff = std::fabs(expected - static_cast<double>(got[c]));
							if (diff <= 1.5)
								continue;
							const double nitsDiff = std::fabs(DolbyVisionTrims::ToNits(expected / 255.0, signal) -
								DolbyVisionTrims::ToNits(got[c] / 255.0, signal));
							Assert::IsTrue(nitsDiff <= 2e-3 * scale + 1e-3, (name + L" variant " +
								std::to_wstring(variant) + L" pixel " + std::to_wstring(i) + L" channel " + std::to_wstring(c) + L": " +
								std::to_wstring(expected) + L" vs " + std::to_wstring(got[c])).c_str());
							++loose;
						}
						changed += got[0] != baseline[i].r || got[1] != baseline[i].g || got[2] != baseline[i].b;
						++checked;
					}
					Assert::IsTrue(changed > static_cast<int>(trimmed.size()) / 2, L"the trim changes the picture");
					Assert::IsTrue(loose * 100 <= static_cast<int>(trimmed.size()) * 3 * 5, L"at most 5% of samples beyond 1.5 codes");
					// The transfer parameters are what matters (BT.1886 with its large black: the pure-power path, dv_trc_kind 0, of the
					// same trim is far from it; sRGB is close to a 2.2 power away from its toe, so only the reference match applies).
					int apart = 0;
					if (bt1886)
					{
						set(trim, signal, 0.0);
						const auto asPower = fixture.RenderCoordinateField(hook);
						for (size_t i = 0; i < trimmed.size(); ++i)
							apart += std::abs(static_cast<int>(asPower[i].r) - trimmed[i].r) > 3 || std::abs(static_cast<int>(asPower[i].g) - trimmed[i].g) > 3 ||
								std::abs(static_cast<int>(asPower[i].b) - trimmed[i].b) > 3;
						Assert::IsTrue(apart * 100 >= static_cast<int>(trimmed.size()) * 10, (name +
							L": the transfer curve is what the shader uses, not the pure power (pixels more than 3 codes apart: " + std::to_wstring(apart) + L")").c_str());
					}
					Logger::WriteMessage(((bt1886 ? std::string("BT.1886") : std::string("sRGB")) + " variant " + std::to_string(variant) + ": " +
						std::to_string(loose) + " samples beyond 1.5 codes, " + std::to_string(apart) + " pixels differ from the power path\n").c_str());
				}
			}
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
			Logger::WriteMessage(("DV trims shader (BT.1886 / sRGB): " + std::to_string(checked) + " pixels matched the reference\n").c_str());
		}


		// GEM-015 ([C]:166): the headroom-only short-circuit (strength 0: one factor, (1 - headroom)^(1/eotf), in the signal) equals the
		// full form within one half-float ulp (the FBO is rgba16f: derivation at the check). "The full form" is the pre-change shader (tests/fixtures, the fixture copy: the same
		// maths through the linear-light round trip); both run on the same float source through the same libplacebo pipeline and
		// are read back as 32-bit floats, so what differs is only the algebra. The result also matches the CPU reference
		// SdrToneShape::Map within the fp16 intermediate's precision (the shader acted: it is not an identity). Below-black and
		// above-white source values are included (sign kept).
		TEST_METHOD(SdrToneShapeHeadroomOnlyMatchesTheFullFormWithinAnUlp)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string cleanLog;
			fixture.CaptureLog(&cleanLog);
			ShaderHook current(fixture, "SDR tone shape.glsl", "sdr_tone_shape");
			ShaderHook full(fixture, "pre-GEM-015 SDR tone shape.glsl", "sdr_tone_shape");
			const int width = 64, height = 64;
			const std::vector<float> source = TexturedField(width, height, 20261121u, -0.05f, 1.1f);
			const std::vector<float> baseline = RenderFloatField(fixture, nullptr, width, height, source);
			size_t compared = 0, rgb = 0, moved = 0, differing = 0;
			double worst = 0.0;   // in half-float ulps
			for (const double headroom : { 0.05, 0.15, 0.3 })
				for (const double eotf : { 2.2, 2.4 })
					for (const double recovery : { 0.0, 1.5 })   // recovery is ignored without a knee: both forms
					{
						SetToneShape(current.hook, headroom, 0.8, 0.0, eotf, recovery);
						SetToneShape(full.hook, headroom, 0.8, 0.0, eotf, recovery);
						const std::vector<float> a = RenderFloatField(fixture, current.hook, width, height, source);
						const std::vector<float> b = RenderFloatField(fixture, full.hook, width, height, source);
						Assert::AreEqual(b.size(), a.size());
						for (size_t i = 0; i < a.size(); ++i)
						{
							// Tolerance, derived (gate G1 MUST-3): a PRE_OUTPUT hook renders into libplacebo's FBO, which is FLOAT 16 first
							// (an rgba16f intermediate, 11-bit significand), so each output is rounded to a half float. The two shaders differ
							// algebraically by a few float32 ulps (about 1e-7 relative) BEFORE that rounding; after it they either agree or
							// land on neighbouring half floats. The error is therefore at most ONE half-float ulp of the value:
							// ulp16(x) = 2^(floor(log2 |x|) - 10), with the subnormal floor 2^-24 below |x| = 2^-14. The 1e-6 of Gemini's
							// float32 reading cannot survive that rounding, and one half ulp (about 1e-3 relative) is what "within an ulp"
							// means in the precision this pipeline really has. The share of samples that differ AT ALL is bounded below.
							const double reference = static_cast<double>(b[i]);
							const double magnitude = (std::max)(std::fabs(reference), std::fabs(static_cast<double>(a[i])));
							const int exponent = magnitude > 0.0 ? (std::max)(std::ilogb(magnitude), -14) : -14;
							const double halfUlp = std::ldexp(1.0, exponent - 10);
							const double error = std::fabs(static_cast<double>(a[i]) - reference);
							worst = (std::max)(worst, error / halfUlp);
							Assert::IsTrue(error <= halfUlp * 1.0001, (L"headroom " + std::to_wstring(headroom) + L" eotf " + std::to_wstring(eotf) +
								L" sample " + std::to_wstring(i) + L": " + std::to_wstring(a[i]) + L" vs the full form " + std::to_wstring(b[i]) +
								L" (one half-float ulp here is " + std::to_wstring(halfUlp) + L")").c_str());
							differing += error > 0.0 ? 1 : 0;
							++compared;
							if (i % 4 != 3)
							{
								// The short-circuit really shaped the picture, and as the CPU reference says (fp16 intermediate: 3e-3).
								const double expected = SdrToneShape::Map(static_cast<double>(baseline[i]), eotf, headroom, 0.8, 0.0);
								Assert::AreEqual(expected, static_cast<double>(a[i]), 3e-3 * (std::max)(1.0, std::fabs(expected)),
									(L"the CPU reference at sample " + std::to_wstring(i)).c_str());
								++rgb;
								moved += std::fabs(static_cast<double>(a[i]) - static_cast<double>(baseline[i])) > 0.005 ? 1 : 0;
							}
						}
					}
			Assert::IsTrue(compared > 100000, L"the sweep compared real samples");
			Assert::IsTrue(moved * 2 > rgb, L"the shader changed most of the picture (not an identity on both sides)");
			// The short-circuit and the full form agree except where the float32 difference flips a half-float rounding: rare.
			Assert::IsTrue(differing * 100 <= compared, (L"at most 1 percent of the samples differ at all (" + std::to_wstring(differing) + L" of " +
				std::to_wstring(compared) + L")").c_str());
			// Behavioral negative control (P7-14): turning strength > 0.0 on the exact same bundled shader
			// MUST diverge visibly from the headroom-only (strength = 0) output (proving the short-circuit vs active shaping).
			{
				const double eotf = 2.2, headroom = 0.25;
				SetToneShape(current.hook, headroom, 0.5, 0.0, eotf, 0.0);
				const std::vector<float> headOnly = RenderFloatField(fixture, current.hook, width, height, source);
				SetToneShape(current.hook, headroom, 0.5, 1.0, eotf, 0.0);
				const std::vector<float> shaped = RenderFloatField(fixture, current.hook, width, height, source);
				double maxShapeDelta = 0.0;
				for (size_t i = 0; i < headOnly.size(); ++i)
					if ((i & 3) != 3)
						maxShapeDelta = (std::max)(maxShapeDelta, std::fabs(static_cast<double>(shaped[i]) - static_cast<double>(headOnly[i])));
				Assert::IsTrue(maxShapeDelta > 0.01,
					L"negative control: active strength > 0 must visibly diverge from headroom-only short-circuit");
			}
			Logger::WriteMessage(("SDR tone shape headroom-only vs the full form: worst error " + std::to_string(worst) + " half-float ulps; " +
				std::to_string(differing) + " of " + std::to_string(compared) + " samples differ at all\n").c_str());
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
		}


		// GEM-015 (AMEND) + WAIVER-W4-6.7-SDR-TONESHAPE: W4-6.7 replaced the strided 5x5 per-channel box with a stride-1 3x3
		// binomial Gaussian ([1,2,1]x[1,2,1]/16) + Rec.709 luminance-proportional recovery (`4.0 * L + 2.0 * s1 + s2`).
		// Verify that reusing the centre tap `4.0 * L` in bundled SDR tone shape.glsl stays 100% bit-identical to a 9-fetch
		// reference shader (`4.0 * to_linear(HOOKED_texOff(vec2(0.0, 0.0)).rgb)`) across all 9 (headroom, recovery) pairs!
		TEST_METHOD(SdrToneShapeRecoveryIsBitIdenticalToTheRefetch)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string cleanLog;
			fixture.CaptureLog(&cleanLog);
			ShaderHook current(fixture, "SDR tone shape.glsl", "sdr_tone_shape");
			std::string refetchSrc = LoadBundledShader("SDR tone shape.glsl");
			const size_t reuseAt = refetchSrc.find("4.0 * L + 2.0 * s1 + s2");
			Assert::IsTrue(reuseAt != std::string::npos, L"expected 3x3 binomial centre-tap reuse in SDR tone shape.glsl");
			refetchSrc.replace(reuseAt, std::strlen("4.0 * L"), "4.0 * to_linear(HOOKED_texOff(vec2(0.0, 0.0)).rgb)");
			const pl_hook* refetchHook = pl_mpv_user_shader_parse(fixture.Gpu(), refetchSrc.data(), refetchSrc.size());
			Assert::IsNotNull(refetchHook, L"failed to parse 9-tap centre-refetch reference shader");
			struct HookGuard { const pl_hook* h; ~HookGuard() { if (h) pl_mpv_user_shader_destroy(&h); } } refetchGuard{ refetchHook };
			const int width = 64, height = 64;
			const std::vector<float> source = TexturedField(width, height, 7777u, 0.2f, 1.1f);   // a non-flat 3x3 everywhere, most values over the knee
			size_t compared = 0;
			for (const double headroom : { 0.0, 0.05, 0.15 })
				for (const double recovery : { 0.5, 1.0, 2.0 })
				{
					SetToneShape(current.hook, headroom, 0.5, 0.7, 2.2, recovery);
					SetToneShape(refetchHook, headroom, 0.5, 0.7, 2.2, recovery);
					const std::vector<float> a = RenderFloatField(fixture, current.hook, width, height, source);
					const std::vector<float> b = RenderFloatField(fixture, refetchHook, width, height, source);
					Assert::AreEqual(b.size(), a.size());
					for (size_t i = 0; i < a.size(); ++i)
					{
						Assert::IsTrue(a[i] == b[i], (L"headroom " + std::to_wstring(headroom) + L" recovery " + std::to_wstring(recovery) +
							L" sample " + std::to_wstring(i) + L": " + std::to_wstring(a[i]) + L" vs the re-fetch " + std::to_wstring(b[i])).c_str());
						++compared;
					}
				}
			Assert::IsTrue(compared >= 9 * 64 * 64 * 4);
			// Non-vacuity: with recovery on, the picture differs from recovery off on many samples (the blur path ran).
			SetToneShape(current.hook, 0.05, 0.5, 0.7, 2.2, 0.0);
			const std::vector<float> off = RenderFloatField(fixture, current.hook, width, height, source);
			SetToneShape(current.hook, 0.05, 0.5, 0.7, 2.2, 1.0);
			const std::vector<float> on = RenderFloatField(fixture, current.hook, width, height, source);
			size_t differing = 0;
			for (size_t i = 0; i < on.size(); ++i)
				differing += i % 4 != 3 && std::fabs(on[i] - off[i]) > 1e-4f ? 1 : 0;
			Assert::IsTrue(differing * 10 > on.size() * 3 / 4, L"contrast recovery acted on at least 10 percent of the samples");
			Logger::WriteMessage(("SDR tone shape recovery: " + std::to_string(compared) + " samples bit-identical to the re-fetch; " +
				std::to_string(differing) + " samples moved by recovery\n").c_str());
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
		}

		// H6 (POD2-M2, commit 432818710): negative high-pass detail on non-BTB pixels (color.rgb >= 0.0) adjacent
		// to bright/WTW highlights must NEVER invert sign into BTB (< 0.0), while genuine BTB pixels (< 0.0) still
		// pass through untouched. Contrasts current SDR tone shape.glsl against pre-GEM-015 SDR tone shape.glsl
		// (which lacks the POD2-M2 clamp) on the exact same spatial highlight-halo image.
		BEGIN_TEST_METHOD_ATTRIBUTE(SdrToneShapeNegativeDetailNearBrightHighlightNeverInvertsNonBtbIntoBtb)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SdrToneShapeNegativeDetailNearBrightHighlightNeverInvertsNonBtbIntoBtb)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			std::string cleanLog;
			fixture.CaptureLog(&cleanLog);

			ShaderHook current(fixture, "SDR tone shape.glsl", "sdr_tone_shape");
			ShaderHook preFix(fixture, "pre-GEM-015 SDR tone shape.glsl", "sdr_tone_shape");

			// 32x32 RGBA32F test field:
			// - Left half (x in [0..15]): bright WTW highlight field (3.5f) surrounding isolated non-BTB pixels:
			//     (4, 8): (0.75f, 0.75f, 0.75f) — above knee_start=0.5 so (1 - slope) > 0 while 8 surrounding taps at +-2 px
			//             are 3.5f (L = 3.5^2.2 = 15.75 >> 0.75^2.2 = 0.531), creating strong negative detail d < 0!
			//     (8, 8): (0.002f, 0.80f, 0.002f) — mixed dark R/B=0.002f with above-knee G=0.80f surrounded by 3.5f
			//             (W4-6.7 hue-preserving luminance gain clamps all channels proportionally to 0.0f without BTB)!
			//     (10, 8): (0.002f, 0.002f, 0.002f) — below-knee dark pixel surrounded by 3.5f (preserved > 0.0f)!
			//     (12, 8): (0.0f, 0.0f, 0.0f) — exact reference black adjacent to 3.5f WTW highlight!
			// - Right half (x in [16..31]): uniform genuine BTB footroom patch (-0.04f, ~10-bit code 29) that MUST stay < 0.0f.
			const int width = 32, height = 32;
			std::vector<float> source(static_cast<size_t>(width) * height * 4u, 1.0f);
			for (int y = 0; y < height; ++y)
			{
				for (int x = 0; x < width; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * width + x) * 4u;
					if (x < 16)
					{
						source[idx + 0] = 3.5f;
						source[idx + 1] = 3.5f;
						source[idx + 2] = 3.5f;
					}
					else
					{
						source[idx + 0] = -0.04f;
						source[idx + 1] = -0.04f;
						source[idx + 2] = -0.04f;
					}
					source[idx + 3] = 1.0f;
				}
			}
			auto setPixel = [&](int x, int y, float r, float g, float b)
			{
				const size_t idx = (static_cast<size_t>(y) * width + x) * 4u;
				source[idx + 0] = r;
				source[idx + 1] = g;
				source[idx + 2] = b;
			};
			setPixel(4, 8, 0.75f, 0.75f, 0.75f);
			setPixel(8, 8, 0.002f, 0.80f, 0.002f);
			setPixel(10, 8, 0.002f, 0.002f, 0.002f);
			setPixel(12, 8, 0.0f, 0.0f, 0.0f);

			SetToneShape(current.hook, /*headroom=*/0.0, /*kneeStart=*/0.5, /*strength=*/1.0, /*eotf=*/2.2, /*recovery=*/2.0);
			SetToneShape(preFix.hook, /*headroom=*/0.0, /*kneeStart=*/0.5, /*strength=*/1.0, /*eotf=*/2.2, /*recovery=*/2.0);

			const std::vector<float> outCur = RenderFloatField(fixture, current.hook, width, height, source);
			const std::vector<float> outPre = RenderFloatField(fixture, preFix.hook, width, height, source);

			auto chAt = [&](const std::vector<float>& buf, int x, int y, int c) -> float
			{
				return buf[(static_cast<size_t>(y) * width + x) * 4u + static_cast<size_t>(c)];
			};

			// 1. Mandatory in-test negative control: pre-fix shader without POD2-M2 clamp pushes non-BTB pixels
			//    (4, 8) and (8, 8).g into negative BTB (< -0.5f) due to negative high-pass detail halo!
			Assert::IsTrue(chAt(outPre, 4, 8, 0) < -0.5f && chAt(outPre, 4, 8, 1) < -0.5f && chAt(outPre, 4, 8, 2) < -0.5f,
				(L"POD2-M2 negative control: unguarded shader must invert (4,8) into negative BTB, got " +
					std::to_wstring(chAt(outPre, 4, 8, 0))).c_str());
			Assert::IsTrue(chAt(outPre, 8, 8, 1) < -0.5f,
				(L"POD2-M2 negative control: unguarded shader must invert (8,8).g into negative BTB, got " +
					std::to_wstring(chAt(outPre, 8, 8, 1))).c_str());

			// 2. Protected current shader: EVERY non-BTB pixel across the entire left half (x in [0..15]) stays >= 0.0f!
			for (int y = 0; y < height; ++y)
			{
				for (int x = 0; x < 16; ++x)
				{
					for (int c = 0; c < 3; ++c)
					{
						const float v = chAt(outCur, x, y, c);
						Assert::IsTrue(std::isfinite(v) && v >= 0.0f,
							(L"POD2-M2: non-BTB pixel (" + std::to_wstring(x) + L"," + std::to_wstring(y) +
								L") ch " + std::to_wstring(c) + L" inverted into BTB: " + std::to_wstring(v)).c_str());
					}
				}
			}
			Assert::AreEqual(0.0f, chAt(outCur, 4, 8, 0), 1e-4f, L"(4,8) clamped cleanly at 0.0 reference black");
			Assert::AreEqual(0.0f, chAt(outCur, 8, 8, 1), 1e-4f, L"(8,8).g clamped cleanly at 0.0 reference black");
			Assert::AreEqual(0.0f, chAt(outCur, 8, 8, 0), 1e-4f, L"(8,8).r scaled proportionally to 0.0 (hue-preserving zero clamp, no BTB)");
			Assert::IsTrue(chAt(outCur, 10, 8, 0) > 0.0f && chAt(outCur, 10, 8, 0) < 0.01f, L"(10,8).r below-knee dark pixel preserved");
			Assert::AreEqual(0.002f, chAt(outCur, 10, 8, 0), 2e-4f, L"(10,8).r exact below-knee level preserved");
			Assert::AreEqual(0.0f, chAt(outCur, 12, 8, 0), 1e-5f, L"(12,8) exact black preserved");

			// 3. Genuine BTB footroom patch (-0.04f at centre of right half (24, 16)) still passes through negative untouched!
			for (int c = 0; c < 3; ++c)
			{
				Assert::AreEqual(-0.04f, chAt(outCur, 24, 16, c), 2e-3f,
					L"POD2-M2: genuine BTB (< 0.0) must still pass through without clamping to 0.0");
			}

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
		}

		// W4-6.7 (T2#4) Red-Team GPU verification for SDR tone shape.glsl + SdrToneShape::GrainGate:
		//  1. Saturated warm highlight (R=0.95, G=0.72, B=0.35 over warm surround) preserves exact R:G:B chromaticity
		//     ratios (< 1e-5 drift vs recovery == 0 in FP32 GPU execution) while recovering luminance contrast, whereas
		//     the same-input naive per-channel shader (pre-GEM-015 SDR tone shape.glsl) shifts R/G > 0.10 and R/B > 0.50!
		//  2. P10g SdrToneShape::GrainGate scales across bit depths (8/10/12-bit) and suppresses highlight grain
		//     amplification on noisy skies (var_gated / var_off <= 1.05 vs clean grain_gate=1.0 boosting > 1.35x).
		//  3. recovery == 0 matches SdrToneShape::Map bit/FP32-exactly even on high-detail textures, leaving BTB (< 0)
		//     untouched and WTW (> 1 - headroom) C^1 tangent monotonic.
		BEGIN_TEST_METHOD_ATTRIBUTE(W4T2SdrToneShapePreservesHighlightHueGatesGrainAndMatchesReference)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(W4T2SdrToneShapePreservesHighlightHueGatesGrainAndMatchesReference)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch);

			const pl_fmt fmt32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmt32);

			// Helper dispatching the exact verbatim GLSL body of any SDR tone shape shader in pure RGBA32F (bypassing fp16 FBO rounding):
			auto evalToneShaderFp32 = [&](const std::string& rawSrc, bool hasGrainGate,
				int w, int h, const std::vector<float>& inRgba,
				float headroom, float kneeStart, float strength, float eotf, float recovery, float grainGate) -> std::vector<float>
			{
				const size_t fnStart = rawSrc.find("vec3 to_linear");
				Assert::IsTrue(fnStart != std::string::npos);
				const std::string header =
					"#define p10g_use_tex 0.0\n"
					"#define p10g_scale 1.0\n"
					"#define p10g_scale_x 0.0\n"
					"#define p10g_scale_y 0.0\n"
					"#define p10g_off_x 0.0\n"
					"#define p10g_off_y 0.0\n"
					"#define P10G_TEX ts_src\n"
					"#define HOOKED_pos ((vec2(gl_GlobalInvocationID.xy) + vec2(0.5)) / vec2(imageSize(ts_dst)))\n"
					"#define HOOKED_texOff(off) texelFetch(ts_src, clamp(ivec2(gl_GlobalInvocationID.xy) + ivec2(round(vec2(off))), ivec2(0), imageSize(ts_dst) - ivec2(1)), 0)\n" +
					rawSrc.substr(fnStart);
				const char* const body = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
ivec2 sz = imageSize(ts_dst);
if (g.x < sz.x && g.y < sz.y) {
    imageStore(ts_dst, g, hook());
}
)GLSL";
				pl_tex_params sp{}; sp.w = w; sp.h = h; sp.format = fmt32; sp.sampleable = true; sp.initial_data = inRgba.data();
				pl_tex srcTex = pl_tex_create(gpu, &sp);
				pl_tex_params dp{}; dp.w = w; dp.h = h; dp.format = fmt32; dp.storable = true; dp.host_readable = true;
				pl_tex dstTex = pl_tex_create(gpu, &dp);
				Assert::IsNotNull(srcTex);
				Assert::IsNotNull(dstTex);

				pl_shader_var vars[6] = {
					{ pl_var_float("headroom"), &headroom, true },
					{ pl_var_float("knee_start"), &kneeStart, true },
					{ pl_var_float("strength"), &strength, true },
					{ pl_var_float("eotf"), &eotf, true },
					{ pl_var_float("recovery"), &recovery, true },
					{ pl_var_float("grain_gate"), &grainGate, true }
				};
				pl_shader_desc descs[2]{};
				descs[0].desc.name = "ts_src"; descs[0].desc.type = PL_DESC_SAMPLED_TEX;
				descs[0].binding.object = srcTex; descs[0].binding.address_mode = PL_TEX_ADDRESS_CLAMP; descs[0].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
				descs[1].desc.name = "ts_dst"; descs[1].desc.type = PL_DESC_STORAGE_IMG; descs[1].desc.access = PL_DESC_ACCESS_WRITEONLY;
				descs[1].binding.object = dstTex;

				pl_custom_shader cs{};
				cs.description = "W4T2 SDR tone shape FP32 probe";
				cs.header = header.c_str();
				cs.body = body;
				cs.descriptors = descs; cs.num_descriptors = 2;
				cs.variables = vars; cs.num_variables = hasGrainGate ? 6 : 5;
				cs.compute = true; cs.compute_group_size[0] = 16; cs.compute_group_size[1] = 16;

				pl_shader sh = pl_dispatch_begin(dispatch);
				Assert::IsTrue(pl_shader_custom(sh, &cs));
				pl_dispatch_compute_params cp{};
				cp.shader = &sh; cp.dispatch_size[0] = (w + 15) / 16; cp.dispatch_size[1] = (h + 15) / 16; cp.dispatch_size[2] = 1;
				Assert::IsTrue(pl_dispatch_compute(dispatch, &cp));

				std::vector<float> out(inRgba.size(), 0.0f);
				pl_tex_transfer_params dl{}; dl.tex = dstTex; dl.ptr = out.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				pl_tex_destroy(gpu, &dstTex);
				pl_tex_destroy(gpu, &srcTex);
				return out;
			};

			const std::string curSrc = LoadBundledShader("SDR tone shape.glsl");
			const std::string naiveSrc = LoadToneShapeFixture("pre-GEM-015 SDR tone shape.glsl");

			// 1. Saturated warm sunset highlight hue preservation (< 1e-5 R:G:B ratio drift vs > 0.10 naive per-channel drift):
			{
				const int W = 16, H = 16;
				std::vector<float> warm(static_cast<size_t>(W) * H * 4u, 1.0f);
				for (int y = 0; y < H; ++y)
				{
					for (int x = 0; x < W; ++x)
					{
						const size_t idx = (static_cast<size_t>(y) * W + x) * 4u;
						const bool peak = (x == 8 && y == 8);
						warm[idx + 0] = peak ? 0.98f : 0.86f;
						warm[idx + 1] = peak ? 0.82f : 0.72f;
						warm[idx + 2] = peak ? 0.36f : 0.31f;
						warm[idx + 3] = 1.0f;
					}
				}
				const std::vector<float> outNoRec = evalToneShaderFp32(curSrc, true, W, H, warm, 0.0f, 0.5f, 1.0f, 2.2f, 0.0f, 1.0f);
				const std::vector<float> outW4Rec = evalToneShaderFp32(curSrc, true, W, H, warm, 0.0f, 0.5f, 1.0f, 2.2f, 1.5f, 1.0f);
				const std::vector<float> outNaive = evalToneShaderFp32(naiveSrc, false, W, H, warm, 0.0f, 0.5f, 1.0f, 2.2f, 1.5f, 1.0f);

				const size_t cIdx = (8u * static_cast<size_t>(W) + 8u) * 4u;
				const size_t bgIdx = (2u * static_cast<size_t>(W) + 2u) * 4u;
				auto lin = [](float v) { return std::pow(static_cast<double>(v), 2.2); };
				const double baseRg = lin(outNoRec[cIdx + 0]) / lin(outNoRec[cIdx + 1]);
				const double baseRb = lin(outNoRec[cIdx + 0]) / lin(outNoRec[cIdx + 2]);
				const double w4Rg = lin(outW4Rec[cIdx + 0]) / lin(outW4Rec[cIdx + 1]);
				const double w4Rb = lin(outW4Rec[cIdx + 0]) / lin(outW4Rec[cIdx + 2]);
				const double naiveRg = lin(outNaive[cIdx + 0]) / lin(outNaive[cIdx + 1]);
				const double naiveRb = lin(outNaive[cIdx + 0]) / lin(outNaive[cIdx + 2]);

				// Mandatory same-input negative control: naive per-channel recovery severely shifts R/G and R/B ratios!
				Assert::IsTrue(std::fabs(naiveRg - baseRg) > 0.10 && std::fabs(naiveRb - baseRb) > 0.50,
					(L"Negative control: naive per-channel recovery must shift warm highlight hue (dRG=" +
						std::to_wstring(std::fabs(naiveRg - baseRg)) + L")").c_str());

				// W4-6.7 luminance-proportional recovery preserves exact R:G:B ratios (< 1e-5) in both linear and encoded domains:
				Assert::IsTrue(std::fabs(w4Rg - baseRg) < 1e-5 && std::fabs(w4Rb - baseRb) < 1e-5,
					(L"W4-6.7 must preserve linear R:G:B ratio within < 1e-5 (dRG=" + std::to_wstring(std::fabs(w4Rg - baseRg)) +
						L", dRB=" + std::to_wstring(std::fabs(w4Rb - baseRb)) + L")").c_str());
				const double encBaseRg = static_cast<double>(outNoRec[cIdx + 0]) / outNoRec[cIdx + 1];
				const double encW4Rg = static_cast<double>(outW4Rec[cIdx + 0]) / outW4Rec[cIdx + 1];
				Assert::IsTrue(std::fabs(encW4Rg - encBaseRg) < 1e-5, L"encoded R/G ratio must also stay within < 1e-5");

				// Non-vacuity: luminance contrast at peak (8, 8) vs surround (2, 2) genuinely increased under recovery:
				auto luma = [&](const std::vector<float>& b, size_t i) {
					return 0.2126 * lin(b[i + 0]) + 0.7152 * lin(b[i + 1]) + 0.0722 * lin(b[i + 2]);
				};
				Assert::IsTrue((luma(outW4Rec, cIdx) - luma(outW4Rec, bgIdx)) > 1.25 * (luma(outNoRec, cIdx) - luma(outNoRec, bgIdx)),
					L"luminance-proportional recovery must genuinely boost highlight luminance contrast");
			}

			// 2. P10g SdrToneShape::GrainGate physics + GPU highlight grain suppression on ShaderHook:
			{
				Assert::AreEqual(1.0, SdrToneShape::GrainGate(0.0, 10), 0.0);
				Assert::AreEqual(1.0, SdrToneShape::GrainGate(-2.0, 10), 0.0);
				Assert::AreEqual(1.0, SdrToneShape::GrainGate(std::numeric_limits<double>::quiet_NaN(), 10), 0.0);
				Assert::AreEqual(1.0, SdrToneShape::GrainGate(0.5, 10), 1e-12);
				Assert::AreEqual(0.0, SdrToneShape::GrainGate(2.5, 10), 1e-12);
				Assert::AreEqual(0.0, SdrToneShape::GrainGate(6.0, 10), 0.0);
				// Bit-depth scaling 2^(depth - 10): midpoint 1.5 @ 10-bit == 6.0 @ 12-bit == 0.375 @ 8-bit -> exact 0.5:
				Assert::AreEqual(0.5, SdrToneShape::GrainGate(1.5, 10), 1e-12);
				Assert::AreEqual(0.5, SdrToneShape::GrainGate(6.0, 12), 1e-12);
				Assert::AreEqual(0.5, SdrToneShape::GrainGate(0.375, 8), 1e-12);

				std::string cleanLog;
				fixture.CaptureLog(&cleanLog);
				ShaderHook hook(fixture, "SDR tone shape.glsl", "sdr_tone_shape");
				const int W = 32, H = 32;
				const std::vector<float> grainySky = TexturedField(W, H, 424242u, 0.80f, 0.92f);

				SetToneShape(hook.hook, 0.0, 0.5, 1.0, 2.2, 0.0);
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook.hook, "grain_gate", 1.0));
				const std::vector<float> plain = RenderFloatField(fixture, hook.hook, W, H, grainySky);

				SetToneShape(hook.hook, 0.0, 0.5, 1.0, 2.2, 2.0);
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook.hook, "grain_gate", SdrToneShape::GrainGate(0.0, 10)));
				const std::vector<float> cleanUngated = RenderFloatField(fixture, hook.hook, W, H, grainySky);

				Assert::IsTrue(CustomHookChain::SetHookParameter(hook.hook, "grain_gate", SdrToneShape::GrainGate(2.4, 10)));
				const std::vector<float> heavyGated = RenderFloatField(fixture, hook.hook, W, H, grainySky);

				auto lumaVar = [&](const std::vector<float>& img) -> double
				{
					std::vector<double> ys;
					double mean = 0.0;
					for (int y = 2; y < H - 2; ++y)
						for (int x = 2; x < W - 2; ++x)
						{
							const size_t i = (static_cast<size_t>(y) * W + x) * 4u;
							const double yl = 0.2126 * img[i] + 0.7152 * img[i + 1] + 0.0722 * img[i + 2];
							ys.push_back(yl);
							mean += yl;
						}
					mean /= static_cast<double>(ys.size());
					double v = 0.0;
					for (double yl : ys) v += (yl - mean) * (yl - mean);
					return v / static_cast<double>(ys.size());
				};
				const double vPlain = lumaVar(plain);
				const double vClean = lumaVar(cleanUngated);
				const double vGated = lumaVar(heavyGated);
				Assert::IsTrue(vClean / vPlain > 1.35, L"Negative control: clean grain_gate=1.0 boosts highlight texture variance > 1.35x");
				Assert::IsTrue(vGated / vPlain <= 1.05,
					(L"W4-6.7 heavy-grain P10g gate must cap grain amplification <= 1.05x (got " + std::to_wstring(vGated / vPlain) + L")").c_str());

				fixture.CaptureLog(nullptr);
				AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
			}

			// 3. recovery == 0 matches SdrToneShape::Map to FP32 precision, BTB untouched, WTW C^1 tangent monotonic:
			{
				const float testVals[10] = { -0.08f, -0.02f, 0.0f, 0.35f, 0.75f, 0.90f, 0.999f, 1.000f, 1.001f, 1.25f };
				std::vector<float> strip(10u * 4u, 1.0f);
				for (int i = 0; i < 10; ++i)
					strip[i * 4 + 0] = strip[i * 4 + 1] = strip[i * 4 + 2] = testVals[i];
				const std::vector<float> got = evalToneShaderFp32(curSrc, true, 10, 1, strip, 0.10f, 0.65f, 0.85f, 2.2f, 0.0f, 1.0f);
				for (int i = 0; i < 10; ++i)
				{
					const double expected = SdrToneShape::Map(static_cast<double>(testVals[i]), 2.2, 0.10, 0.65, 0.85);
					Assert::AreEqual(expected, static_cast<double>(got[i * 4]), 2e-6,
						(L"recovery==0 must match SdrToneShape::Map at index " + std::to_wstring(i)).c_str());
				}
				Assert::IsTrue(got[0] < 0.0f && got[1] < 0.0f, L"BTB must stay negative");
				Assert::IsTrue(got[9 * 4] > got[8 * 4] && got[8 * 4] > got[7 * 4] && got[7 * 4] > got[6 * 4],
					L"WTW C^1 tangent must stay strictly monotonic across 1.0");
			}

			pl_dispatch_destroy(&dispatch);
		}

		// W4-SEAL-FIX (B-1): OutputColourSegment::Collect must explicitly unbind P10G_TEX on persistent
		// SDR tone shape hooks BEFORE dropping toneP10gKeepAlive (both when p10gTex == nullptr on the
		// next frame and when toneShape toggles off then back on without P10g), preventing GPU UAF!
		BEGIN_TEST_METHOD_ATTRIBUTE(W4SealB1P10gTextureUnbindsCleanlyBeforeDestroyOnNextFrame)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(W4SealB1P10gTextureUnbindsCleanlyBeforeDestroyOnNextFrame)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string cleanLog;
			fixture.CaptureLog(&cleanLog);

			CustomHookChain::Loader loader;
			loader.read = [](const std::string& file, std::string& src, std::string&) {
				src = LoadBundledShader(file.c_str());
				return !src.empty();
			};
			loader.parse = [gpu](const std::string& src) {
				return pl_mpv_user_shader_parse(gpu, src.data(), src.size());
			};
			loader.destroy = [](const pl_hook*& h) {
				if (h) pl_mpv_user_shader_destroy(&h);
			};

			CustomHookChain::Chain toneChain(loader), dvChain(loader), compChain(loader);
			ConfiguredShaderRule rule;
			rule.name = "sdr_tone_shape";
			rule.filename = "SDR tone shape.glsl";
			toneChain.Configure({ rule });
			CustomHookChain::TemplateValues tv;
			tv.outputWidth = 32; tv.outputHeight = 32; tv.sourceWidth = 32; tv.sourceHeight = 32;
			toneChain.Ensure(tv);
			LedDrive::MeasurementHook measureHook;
			CalibrationLutStage::Hook lutHook;
			OutputSegments::OutputColourSegment s2(toneChain, dvChain, measureHook, compChain, lutHook);
			PipelineSlots::Registry registry;

			const pl_fmt r32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(r32f, L"WARP must provide r32f sampleable format for P10G_TEX");

			int destroyedCount = 0;
			auto makeGrainTex = [&](float sigmaVal) -> std::pair<pl_tex, std::shared_ptr<void>> {
				pl_tex_params tp{};
				tp.w = 8; tp.h = 8; tp.format = r32f; tp.sampleable = true; tp.host_writable = true;
				pl_tex tex = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(tex);
				std::vector<float> vals(64u, sigmaVal);
				pl_tex_transfer_params up{}; up.tex = tex; up.ptr = vals.data();
				Assert::IsTrue(pl_tex_upload(gpu, &up));
				std::shared_ptr<void> keep(const_cast<void*>(static_cast<const void*>(tex)), [gpu, &destroyedCount](void* p) {
					pl_tex t = static_cast<pl_tex>(p);
					pl_tex_destroy(gpu, &t);
					++destroyedCount;
				});
				return { tex, keep };
			};

			const int W = 32, H = 32;
			const std::vector<float> grainySky = TexturedField(W, H, 13579u, 0.80f, 0.92f);

			// Frame 1: bind live P10G_TEX and render through OutputColourSegment::Collect.
			{
				auto texKeep = makeGrainTex(3.0f);
				OutputSegments::ColourFrame f;
				f.toneShape = true;
				f.tone.headroom = 0.0; f.tone.kneeStart = 0.5; f.tone.strength = 1.0;
				f.tone.eotf = 2.2; f.tone.recovery = 2.0; f.tone.grainGate = 1.0;
				f.tone.p10gTex = texKeep.first;
				f.tone.p10gKeepAlive = texKeep.second;
				f.tone.p10gScale = 1.0;
				std::vector<const pl_hook*> hooks;
				const OutputSegments::ColourCounts counts = s2.Collect(f, registry, hooks, [](size_t, PipelineSlots::Id) {});
				Assert::AreEqual(size_t{ 1 }, counts.toneShape);
				Assert::AreEqual(size_t{ 1 }, hooks.size());
				// Drop test's local refs so OutputColourSegment::toneP10gKeepAlive is the sole owner when bound:
				f.tone.p10gKeepAlive.reset();
				texKeep.second.reset();
#ifdef PL_VP_MPV_USER_SHADER_SET_TEXTURE
				Assert::IsTrue(counts.toneGrainFallback.empty(), L"Live P10G_TEX bind must succeed without fallback");
				Assert::AreEqual(0, destroyedCount, L"Frame 1 P10G_TEX must stay alive in OutputColourSegment until next Collect()");
#else
				Assert::IsFalse(counts.toneGrainFallback.empty(), L"Unsupported set_texture must visibly report toneGrainFallback");
				Assert::AreEqual(1, destroyedCount, L"Unbound P10G_TEX must not be retained when set_texture is unavailable");
#endif
				const std::vector<float> out1 = RenderFloatField(fixture, hooks[0], W, H, grainySky);
				Assert::AreEqual(grainySky.size(), out1.size());
			}

			// Frame 2: toneShape still ON (headroom=0.10, recovery=0.0) with p10gTex == nullptr.
			// Collect() MUST unbind P10G_TEX BEFORE destroying Frame 1's texture; render MUST succeed cleanly!
			{
				OutputSegments::ColourFrame f;
				f.toneShape = true;
				f.tone.headroom = 0.10; f.tone.kneeStart = 0.5; f.tone.strength = 0.8;
				f.tone.eotf = 2.2; f.tone.recovery = 0.0; f.tone.grainGate = 1.0;
				f.tone.p10gTex = nullptr;
				std::vector<const pl_hook*> hooks;
				s2.Collect(f, registry, hooks, [](size_t, PipelineSlots::Id) {});
				Assert::AreEqual(1, destroyedCount, L"Frame 1 P10G_TEX must be destroyed on Frame 2 Collect()");
				Assert::AreEqual(size_t{ 1 }, hooks.size());
				const std::vector<float> out2 = RenderFloatField(fixture, hooks[0], W, H, grainySky);
				Assert::AreEqual(grainySky.size(), out2.size());
				const double expected = SdrToneShape::Map(static_cast<double>(grainySky[0]), 2.2, 0.10, 0.5, 0.8);
				Assert::AreEqual(expected, static_cast<double>(out2[0]), 3e-3, L"Frame 2 post-unbind render must match SdrToneShape::Map");
			}

			// Frame 3 -> Frame 4 (toneShape OFF releases & unbinds) -> Frame 5 (toneShape ON without P10g):
			{
				auto texKeep2 = makeGrainTex(2.8f);
				OutputSegments::ColourFrame f3;
				f3.toneShape = true;
				f3.tone.headroom = 0.0; f3.tone.kneeStart = 0.5; f3.tone.strength = 1.0;
				f3.tone.eotf = 2.2; f3.tone.recovery = 1.5; f3.tone.grainGate = 1.0;
				f3.tone.p10gTex = texKeep2.first;
				f3.tone.p10gKeepAlive = texKeep2.second;
				std::vector<const pl_hook*> hooks;
				s2.Collect(f3, registry, hooks, [](size_t, PipelineSlots::Id) {});
				f3.tone.p10gKeepAlive.reset();
				texKeep2.second.reset();
#ifdef PL_VP_MPV_USER_SHADER_SET_TEXTURE
				Assert::AreEqual(1, destroyedCount, L"Frame 3 P10G_TEX must stay alive until Frame 4 Collect()");
#else
				Assert::AreEqual(2, destroyedCount);
#endif
				(void)RenderFloatField(fixture, hooks[0], W, H, grainySky);

				// Frame 4: toneShape OFF -> must unbind P10G_TEX before destroying texKeep2.
				OutputSegments::ColourFrame f4;
				f4.toneShape = false;
				hooks.clear();
				s2.Collect(f4, registry, hooks, [](size_t, PipelineSlots::Id) {});
				Assert::AreEqual(2, destroyedCount, L"toneShape=false must release Frame 3 P10G_TEX after unbinding");

				// Frame 5: toneShape ON again with p10gTex == nullptr -> renders cleanly with zero UAF.
				OutputSegments::ColourFrame f5;
				f5.toneShape = true;
				f5.tone.headroom = 0.05; f5.tone.kneeStart = 0.6; f5.tone.strength = 0.7;
				f5.tone.eotf = 2.2; f5.tone.recovery = 0.0; f5.tone.grainGate = 1.0;
				hooks.clear();
				s2.Collect(f5, registry, hooks, [](size_t, PipelineSlots::Id) {});
				Assert::AreEqual(size_t{ 1 }, hooks.size());
				const std::vector<float> out5 = RenderFloatField(fixture, hooks[0], W, H, grainySky);
				Assert::AreEqual(grainySky.size(), out5.size());
			}

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
		}
		TEST_METHOD(SdrToneShapeDomainAndFinitenessGuards)
		{
			const double nan = std::numeric_limits<double>::quiet_NaN();
			const double inf = std::numeric_limits<double>::infinity();

			SdrToneShape::Settings s;
			s.recovery = nan;
			Assert::AreEqual(0.0, SdrToneShape::EffectiveRecovery(s, 0.5), 0.0);
			s.recovery = inf;
			Assert::AreEqual(0.0, SdrToneShape::EffectiveRecovery(s, 0.5), 0.0);
			s.recovery = 2.75;
			Assert::AreEqual(2.0, SdrToneShape::EffectiveRecovery(s, 0.5), 0.0);
			s.recovery = 1.35;
			Assert::AreEqual(1.35, SdrToneShape::EffectiveRecovery(s, 0.5), 0.0);
			s.recovery = -1.0;
			Assert::AreEqual(0.45, SdrToneShape::EffectiveRecovery(s, 0.45), 0.0);
			Assert::AreEqual(0.0, SdrToneShape::EffectiveRecovery(s, -0.25), 0.0);
			Assert::AreEqual(0.0, SdrToneShape::EffectiveRecovery(s, nan), 0.0);
			Assert::AreEqual(2.0, SdrToneShape::EffectiveRecovery(s, 3.2), 0.0);

			double slope = -1.0;
			Assert::IsTrue(std::isnan(SdrToneShape::Knee(nan, 0.8, 0.5, &slope)));
			Assert::AreEqual(1.0, slope, 0.0);
			Assert::AreEqual(0.9, SdrToneShape::Knee(0.9, nan, 0.5, &slope, 1.0), 0.0);
			Assert::AreEqual(0.9, SdrToneShape::Knee(0.9, 0.8, nan, &slope, 1.0), 0.0);
			Assert::AreEqual(0.9, SdrToneShape::Knee(0.9, 0.8, 0.5, &slope, nan), 0.0);
			Assert::AreEqual(1.1, SdrToneShape::Knee(1.1, 1.0, 0.8, &slope, 1.2), 0.0);
			Assert::AreEqual(1.0, slope, 0.0);
			Assert::AreEqual(1.1, SdrToneShape::Knee(1.1, 1.15, 0.8, &slope, 1.2), 0.0);

			Assert::IsTrue(std::isnan(SdrToneShape::Map(nan, 2.2, 0.15, 0.8, 0.5)));
			Assert::IsTrue(std::isinf(SdrToneShape::Map(inf, 2.2, 0.15, 0.8, 0.5)));
			Assert::AreEqual(0.75, SdrToneShape::Map(0.75, 0.0, 0.15, 0.8, 0.5), 0.0);
			Assert::AreEqual(0.75, SdrToneShape::Map(0.75, -2.2, 0.15, 0.8, 0.5), 0.0);
			Assert::AreEqual(0.75, SdrToneShape::Map(0.75, nan, 0.15, 0.8, 0.5), 0.0);
			Assert::AreEqual(0.75, SdrToneShape::Map(0.75, inf, 0.15, 0.8, 0.5), 0.0);
			Assert::AreEqual(0.0, SdrToneShape::Map(0.85, 2.2, 1.25, 0.8, 0.5), 0.0);
			Assert::AreEqual(0.0, SdrToneShape::Map(-0.05, 2.2, 1.25, 0.8, 0.5), 0.0);
			Assert::AreEqual(0.5, SdrToneShape::Map(0.5, 2.2, nan, 0.8, 0.0), 1e-12);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DolbyVisionTrimShaderFloat32Tier2ConeSpaceCarryAndWtwMatchReference)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DolbyVisionTrimShaderFloat32Tier2ConeSpaceCarryAndWtwMatchReference)
		{
			std::string cleanLog;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			struct ScopedLogCapture
			{
				TargetLutGpuFixture* fx = nullptr;
				~ScopedLogCapture() { if (fx) fx->CaptureLog(nullptr); }
			} logGuard{ &fixture };
			fixture.CaptureLog(&cleanLog);
			ShaderHook trims(fixture, "DV trims.glsl", "dv_trims");
			const pl_hook* hook = trims.hook;

			const double peakNits = 100.0;
			const DvDolbyStyle::Curve curve = DvDolbyStyle::Build(
				DolbyVisionTrims::PqFromNits(0.005),
				DolbyVisionTrims::PqFromNits(80.0),
				DolbyVisionTrims::PqFromNits(4000.0),
				DolbyVisionTrims::PqFromNits(0.005),
				DolbyVisionTrims::PqFromNits(peakNits));
			Assert::IsFalse(curve.identity);
			const DvFidelity::ToneCurveParams activeTc = curve.ToToneCurveParams();
			Assert::IsTrue(activeTc.active);

			DvTrimSelection::ExtParams ext;
			ext.base.slope = 1.05;
			ext.base.offset = 0.01;
			ext.base.power = 0.96;
			ext.base.chromaWeight = 0.40;
			ext.base.saturationGain = 1.0;
			ext.midContrast = 0.12;
			ext.clipTrim = -0.08;
			const double satVec[6] = { 1.20, 0.80, 1.15, 0.85, 1.18, 0.82 };
			const double hueVec[6] = { 10.0, -8.0, 6.0, -10.0, 8.0, -6.0 };
			for (int k = 0; k < 6; ++k)
			{
				ext.saturation[k] = satVec[k];
				ext.hueDegrees[k] = hueVec[k];
			}

			const pl_raw_primaries* prim = pl_raw_primaries_get(PL_COLOR_PRIM_DISPLAY_P3);
			Assert::IsNotNull(prim);
			const double r[2] = { prim->red.x, prim->red.y }, g[2] = { prim->green.x, prim->green.y };
			const double b[2] = { prim->blue.x, prim->blue.y }, w[2] = { prim->white.x, prim->white.y };

			auto roundFp16 = [](double x) -> float
			{
				if (x == 0.0)
					return 0.0f;
				int e = 0;
				const double m = std::frexp(x, &e);
				return static_cast<float>(std::ldexp(std::round(m * 2048.0) / 2048.0, e));
			};

			auto configureHook = [&](const DolbyVisionTrims::Signal& signal, const DvFidelity::ToneCurveParams& tc, bool ictcpHue)
			{
				std::vector<std::pair<const char*, double>> params = DvTrimSelection::ShaderParameters(ext);
				const auto ictcpParams = DvDolbyStyle::ShaderParameters(true, prim);
				params.insert(params.end(), ictcpParams.begin(), ictcpParams.end());
				params.emplace_back("dv_signal_pq", signal.pq ? 1.0 : 0.0);
				params.emplace_back("dv_gamma", signal.gamma);
				params.emplace_back("dv_trc_kind", 0.0);
				params.emplace_back("dv_trc_param", 0.0);
				params.emplace_back("dv_peak_nits", signal.peakNits);
				params.emplace_back("dv_peak_pq", DolbyVisionTrims::PqFromNits(signal.peakNits));
				params.emplace_back("dv_near_black_nits", DolbyVisionTrims::NitsFromPq(DolbyVisionTrims::kNearBlackPq));
				params.emplace_back("dv_kr", signal.kr);
				params.emplace_back("dv_kb", signal.kb);
				DvHostFidelity::AppendToneCurveParams(tc, params);
				params.emplace_back("dv_hue_ictcp", ictcpHue ? 1.0 : 0.0);
				for (const auto& kv : params)
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, kv.first, kv.second));
			};

			for (const bool pq : { false, true })
			{
				DolbyVisionTrims::Signal signal;
				signal.pq = pq;
				signal.gamma = 2.4;
				signal.peakNits = peakNits;
				DolbyVisionTrims::LuminanceWeights(r, g, b, w, signal.kr, signal.kg, signal.kb);
				const DvDolbyStyle::IctcpSignal ictcpSig = DvDolbyStyle::MakeSignal(signal, r, g, b, w);

				const float pixels[11][3] = {
					{ pq ? roundFp16(DolbyVisionTrims::PqFromNits(88.0)) : 0.875f,
					  pq ? roundFp16(DolbyVisionTrims::PqFromNits(44.0)) : 0.625f,
					  pq ? roundFp16(DolbyVisionTrims::PqFromNits(20.0)) : 0.375f },
					{ pq ? roundFp16(DolbyVisionTrims::PqFromNits(30.0)) : 0.375f,
					  pq ? roundFp16(DolbyVisionTrims::PqFromNits(86.0)) : 0.875f,
					  pq ? roundFp16(DolbyVisionTrims::PqFromNits(42.0)) : 0.500f },
					{ pq ? roundFp16(DolbyVisionTrims::PqFromNits(36.0)) : 0.4375f,
					  pq ? roundFp16(DolbyVisionTrims::PqFromNits(46.0)) : 0.5625f,
					  pq ? roundFp16(DolbyVisionTrims::PqFromNits(90.0)) : 0.90625f },
					{ pq ? roundFp16(DolbyVisionTrims::PqFromNits(84.0)) : 0.84375f,
					  pq ? roundFp16(DolbyVisionTrims::PqFromNits(32.0)) : 0.4375f,
					  pq ? roundFp16(DolbyVisionTrims::PqFromNits(78.0)) : 0.78125f },
					{ -0.0625f, -0.03125f, -0.015625f },
					{ -0.75f,
					  pq ? roundFp16(DolbyVisionTrims::PqFromNits(70.0)) : 0.8125f,
					  pq ? roundFp16(DolbyVisionTrims::PqFromNits(55.0)) : 0.6875f },
					{ pq ? roundFp16(DolbyVisionTrims::PqFromNits(280.0)) : 1.1875f,
					  pq ? roundFp16(DolbyVisionTrims::PqFromNits(210.0)) : 0.9375f,
					  pq ? roundFp16(DolbyVisionTrims::PqFromNits(150.0)) : 0.750f },
					{ pq ? 1.015625f : 1.25f,
					  pq ? 1.0078125f : 1.125f,
					  pq ? 0.984375f : 1.0625f },
					// AUDIT-3-8-R3-B §2d granted waiver: saturated pixels strictly below 60% of 100-nit peak
					// so dv_hue_ictcp is exercised without hitting F57 peak clipping (all 8 original pixels
					// and all existing limits kept unchanged).
					{ pq ? roundFp16(DolbyVisionTrims::PqFromNits(7.0)) : roundFp16(std::pow(7.0 / 100.0, 1.0 / 2.4)),
					  pq ? roundFp16(DolbyVisionTrims::PqFromNits(45.0)) : roundFp16(std::pow(45.0 / 100.0, 1.0 / 2.4)),
					  pq ? roundFp16(DolbyVisionTrims::PqFromNits(1.0)) : roundFp16(std::pow(1.0 / 100.0, 1.0 / 2.4)) },
					{ pq ? roundFp16(DolbyVisionTrims::PqFromNits(48.0)) : roundFp16(std::pow(48.0 / 100.0, 1.0 / 2.4)),
					  pq ? roundFp16(DolbyVisionTrims::PqFromNits(4.0)) : roundFp16(std::pow(4.0 / 100.0, 1.0 / 2.4)),
					  pq ? roundFp16(DolbyVisionTrims::PqFromNits(2.0)) : roundFp16(std::pow(2.0 / 100.0, 1.0 / 2.4)) },
					{ pq ? roundFp16(DolbyVisionTrims::PqFromNits(3.0)) : roundFp16(std::pow(3.0 / 100.0, 1.0 / 2.4)),
					  pq ? roundFp16(DolbyVisionTrims::PqFromNits(12.0)) : roundFp16(std::pow(12.0 / 100.0, 1.0 / 2.4)),
					  pq ? roundFp16(DolbyVisionTrims::PqFromNits(50.0)) : roundFp16(std::pow(50.0 / 100.0, 1.0 / 2.4)) },
				};
				const int width = 11, height = 1;
				std::vector<float> source(static_cast<size_t>(width) * height * 4u, 1.0f);
				for (int i = 0; i < width; ++i)
				{
					source[static_cast<size_t>(i) * 4u + 0u] = pixels[i][0];
					source[static_cast<size_t>(i) * 4u + 1u] = pixels[i][1];
					source[static_cast<size_t>(i) * 4u + 2u] = pixels[i][2];
					source[static_cast<size_t>(i) * 4u + 3u] = 1.0f;
				}

				const std::vector<float> baseline = RenderFloatField(fixture, nullptr, width, height, source);
				configureHook(signal, activeTc, true);
				const std::vector<float> gpuTier2 = RenderFloatField(fixture, hook, width, height, source);
				configureHook(signal, DvFidelity::ToneCurveParams(), true);
				const std::vector<float> gpuNoTm = RenderFloatField(fixture, hook, width, height, source);
				configureHook(signal, activeTc, false);
				const std::vector<float> gpuNoIctcpHue = RenderFloatField(fixture, hook, width, height, source);

				double maxDeltaTm = 0.0, maxDeltaHue = 0.0;
				double maxDeltaHueOld8 = 0.0, maxDeltaHueSat = 0.0;
				double maxHueTurnDiffDeg = 0.0;
				auto ictcpHueAngleDeg = [&](const double sigRgb[3]) -> double
				{
					double nits[3] = {
						DolbyVisionTrims::ToNits(sigRgb[0], signal),
						DolbyVisionTrims::ToNits(sigRgb[1], signal),
						DolbyVisionTrims::ToNits(sigRgb[2], signal)
					};
					double ic[3] = {};
					DvDolbyStyle::ToIctcp(nits, ictcpSig.toLms, ic);
					return std::atan2(ic[2], ic[1]) * (180.0 / 3.14159265358979323846);
				};
				auto wrapAngleDiffDeg = [](double a, double b) -> double
				{
					return std::fabs(std::fmod(a - b + 540.0, 360.0) - 180.0);
				};
				for (int i = 0; i < width; ++i)
				{
					const size_t base = static_cast<size_t>(i) * 4u;
					double cpuTier2[3] = { baseline[base + 0u], baseline[base + 1u], baseline[base + 2u] };
					double cpuNoTm[3] = { cpuTier2[0], cpuTier2[1], cpuTier2[2] };
					double cpuNoHue[3] = { cpuTier2[0], cpuTier2[1], cpuTier2[2] };
					double cpuUnguarded[3] = { cpuTier2[0], cpuTier2[1], cpuTier2[2] };
					DvDolbyStyle::ApplyPixelIctcp(cpuTier2, ext, ictcpSig, &curve, true);
					DvDolbyStyle::ApplyPixelIctcp(cpuNoTm, ext, ictcpSig, nullptr, true);
					DvDolbyStyle::ApplyPixelIctcp(cpuNoHue, ext, ictcpSig, &curve, false);
					DvDolbyStyle::ApplyPixelIctcp(cpuUnguarded, ext, ictcpSig, &curve, true, true, false);

					if (i < 4)
					{
						const double angGuarded = ictcpHueAngleDeg(cpuTier2);
						const double angUnguarded = ictcpHueAngleDeg(cpuUnguarded);
						const double hueTurnDiffDeg = wrapAngleDiffDeg(angGuarded, angUnguarded);
						maxHueTurnDiffDeg = (std::max)(maxHueTurnDiffDeg, hueTurnDiffDeg);
						std::ostringstream hmsg;
						hmsg << "Tier2 F57 hue invariance domain=" << (pq ? "PQ" : "gamma")
							<< " pixel=" << i << " guardedDeg=" << angGuarded
							<< " unguardedDeg=" << angUnguarded << " diffDeg=" << hueTurnDiffDeg << "\n";
						Logger::WriteMessage(hmsg.str().c_str());
						Assert::IsTrue(hueTurnDiffDeg < 0.05,
							L"F57 peak guard must preserve the hue angle turned on original pixels 0..3");
					}

					auto assertGpuMatchesCpu = [&signal, i, pq](const char* caseName, const double expected[3], const std::vector<float>& gpuBuf, size_t offset)
					{
						double linScale = 1.0;
						for (int k = 0; k < 3; ++k)
							linScale = (std::max)(linScale, std::fabs(DolbyVisionTrims::ToNits(expected[k], signal)));
						for (int k = 0; k < 3; ++k)
						{
							const double gotVal = static_cast<double>(gpuBuf[offset + static_cast<size_t>(k)]);
							const double sigTol = 3e-3 * (std::max)(1.0, std::fabs(expected[k]));
							const double sigDiff = std::fabs(gotVal - expected[k]);
							const double linDiff = std::fabs(
								DolbyVisionTrims::ToNits(gotVal, signal) - DolbyVisionTrims::ToNits(expected[k], signal));
							const bool ok = (sigDiff <= sigTol || linDiff <= 2e-3 * linScale + 1e-3);
							if (!ok)
							{
								std::ostringstream msg;
								msg << "Float32 Tier2 mismatch case=" << caseName
									<< " domain=" << (pq ? "PQ" : "gamma")
									<< " pixel=" << i << " ch=" << k
									<< " gpu=" << gotVal << " cpu=" << expected[k]
									<< " sigDiff=" << sigDiff << " sigTol=" << sigTol
									<< " linDiff=" << linDiff << " linTol=" << (2e-3 * linScale + 1e-3);
								Logger::WriteMessage((msg.str() + "\n").c_str());
								const std::string s = msg.str();
								Assert::Fail(std::wstring(s.begin(), s.end()).c_str());
							}
						}
					};
					assertGpuMatchesCpu("tier2", cpuTier2, gpuTier2, base);
					assertGpuMatchesCpu("noTm", cpuNoTm, gpuNoTm, base);
					assertGpuMatchesCpu("noIctcpHue", cpuNoHue, gpuNoIctcpHue, base);
					for (int c = 0; c < 3; ++c)
					{
						const double got = static_cast<double>(gpuTier2[base + static_cast<size_t>(c)]);
						const double dTm = std::fabs(got - static_cast<double>(gpuNoTm[base + static_cast<size_t>(c)]));
						const double dHue = std::fabs(got - static_cast<double>(gpuNoIctcpHue[base + static_cast<size_t>(c)]));
						maxDeltaTm = (std::max)(maxDeltaTm, dTm);
						maxDeltaHue = (std::max)(maxDeltaHue, dHue);
						if (i < 8)
							maxDeltaHueOld8 = (std::max)(maxDeltaHueOld8, dHue);
						else
							maxDeltaHueSat = (std::max)(maxDeltaHueSat, dHue);
					}
				}

				{
					std::ostringstream smsg;
					smsg << "Tier2 summary domain=" << (pq ? "PQ" : "gamma")
						<< " maxDeltaTm=" << maxDeltaTm
						<< " maxDeltaHue=" << maxDeltaHue
						<< " maxDeltaHueOld8=" << maxDeltaHueOld8
						<< " maxDeltaHueSatBelow60=" << maxDeltaHueSat
						<< " maxHueTurnDiffDegOld0to3=" << maxHueTurnDiffDeg << "\n";
					Logger::WriteMessage(smsg.str().c_str());
				}

				Assert::AreEqual(-0.0625, static_cast<double>(gpuTier2[4u * 4u + 0u]), 2e-4);
				Assert::IsTrue(gpuTier2[5u * 4u + 0u] < -0.45f);
				Assert::IsTrue(gpuTier2[7u * 4u + 0u] > (pq ? 1.01f : 1.20f) && gpuTier2[7u * 4u + 1u] > (pq ? 1.005f : 1.10f));
				Assert::IsTrue(maxDeltaTm > (pq ? 0.015 : 0.05));
				Assert::IsTrue(maxDeltaHue > (pq ? 0.004 : 0.05));
			}

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SdrToneShapeMixedSignRecoveryNeverExplodesAndCapsArtificialWtw)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SdrToneShapeMixedSignRecoveryNeverExplodesAndCapsArtificialWtw)
		{
			// 1. CPU contract check on bundled shader parameters (luma_kr, luma_kb, signed p10g_scale_x/y, centre-tap reuse).
			const std::string src = LoadBundledShader("SDR tone shape.glsl");
			Assert::IsFalse(src.empty());
			Assert::IsTrue(src.find("//!PARAM luma_kr") != std::string::npos);
			Assert::IsTrue(src.find("//!PARAM luma_kb") != std::string::npos);
			Assert::IsTrue(src.find("4.0 * L + 2.0 * s1 + s2") != std::string::npos);
			Assert::IsTrue(src.find("abs(p10g_scale_x) > 0.0 && abs(p10g_scale_y) > 0.0") != std::string::npos);

			// 2. GPU WARP verification: above-knee mixed-sign pixel (-1.1715, 0.80, -0.45) (0.80^2.2 = 0.612 > 0.5 knee)
			//    next to black actually enters the recovery branch and matches closed-form non-negative recovery without
			//    blowing up Y_shaped, and 0.995 white adjacent to 0.0 black border never invents artificial WTW > 1.0.
			std::string cleanLog;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			struct ScopedLogCapture
			{
				TargetLutGpuFixture* fx = nullptr;
				~ScopedLogCapture() { if (fx) fx->CaptureLog(nullptr); }
			} logGuard{ &fixture };
			fixture.CaptureLog(&cleanLog);
			ShaderHook current(fixture, "SDR tone shape.glsl", "sdr_tone_shape");

			const int W = 16, H = 16;
			std::vector<float> field(static_cast<size_t>(W) * H * 4u, 0.0f);
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
				{
					const size_t i = (static_cast<size_t>(y) * W + x) * 4u;
					if (x >= 8)
						field[i + 0] = field[i + 1] = field[i + 2] = 0.995f;
					field[i + 3] = 1.0f;
				}
			// Above-knee mixed-sign stimulus: 0.80^2.2 = 0.6121 > kneeStart (0.5), forcing entry into recovery branch.
			// Closed-form non-negative 3x3 binomial recovery caps gain at peak_unshaped/peak_shaped, recovering exact 0.80f.
			const size_t mIdx = (4u * static_cast<size_t>(W) + 4u) * 4u;
			field[mIdx + 0] = -1.1715f;
			field[mIdx + 1] = 0.80f;
			field[mIdx + 2] = -0.45f;

			SetToneShape(current.hook, /*headroom=*/0.0, /*kneeStart=*/0.5, /*strength=*/1.0, /*eotf=*/2.2, /*recovery=*/2.0);
			Assert::IsTrue(CustomHookChain::SetHookParameter(current.hook, "luma_kr", 0.2126));
			Assert::IsTrue(CustomHookChain::SetHookParameter(current.hook, "luma_kb", 0.0722));
			const std::vector<float> out = RenderFloatField(fixture, current.hook, W, H, field);

			Assert::IsTrue(std::isfinite(out[mIdx + 1]), L"mixed-sign above-knee recovery must stay finite");
			Assert::AreEqual(0.80f, out[mIdx + 1], 2e-3f,
				(L"T2-02: above-knee mixed-sign green recovery must match closed-form 0.80f without blow-up or crush, got " +
					std::to_wstring(out[mIdx + 1])).c_str());
			Assert::AreEqual(-1.1715f, out[mIdx + 0], 2e-3f, L"negative BTB red channel preserved untouched");
			Assert::AreEqual(-0.45f, out[mIdx + 2], 2e-3f, L"negative BTB blue channel preserved untouched");

			const size_t bIdx = (8u * static_cast<size_t>(W) + 8u) * 4u;
			for (int c = 0; c < 3; ++c)
				Assert::IsTrue(std::isfinite(out[bIdx + c]) && out[bIdx + c] <= 1.001f,
					(L"1-px dark border recovery must never create artificial WTW > 1.0, got " + std::to_wstring(out[bIdx + c])).c_str());

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
		}

		// F57 continuity across the display peak (599..601 nits at 600-nit peak, mild 3% brightening trim):
		// Smoothly fading the peak-channel guard out over kOffsetFadePq eliminates the hard cliff at L[c] == peak.
		BEGIN_TEST_METHOD_ATTRIBUTE(DolbyVisionTrimPeakGuardContinuityAcrossPeak)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DolbyVisionTrimPeakGuardContinuityAcrossPeak)
		{
			DolbyVisionTrims::Signal sig;
			sig.pq = true;
			sig.peakNits = 600.0;
			const pl_raw_primaries* prim = pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020);
			Assert::IsNotNull(prim);
			const double r[2] = { prim->red.x, prim->red.y }, g[2] = { prim->green.x, prim->green.y };
			const double b[2] = { prim->blue.x, prim->blue.y }, w[2] = { prim->white.x, prim->white.y };
			DolbyVisionTrims::LuminanceWeights(r, g, b, w, sig.kr, sig.kg, sig.kb);

			DvTrimSelection::ExtParams ext;
			ext.base.slope = 1.03;
			ext.base.offset = 0.0;
			ext.base.power = 1.0;
			ext.base.chromaWeight = 0.0;
			ext.base.saturationGain = 1.0;

			// CPU L2 & L8 ramp from 595 to 606 nits in 1-nit steps (G=300, B=150 -> Y < 600 -> t <= 1.0).
			auto evalCpuL2 = [&](double rNits) {
				double v[3] = {
					DolbyVisionTrims::PqFromNits(rNits),
					DolbyVisionTrims::PqFromNits(300.0),
					DolbyVisionTrims::PqFromNits(150.0)
				};
				DolbyVisionTrims::ApplyPixel(v, ext.base, sig);
				return v[2];
			};
			auto evalCpuL8 = [&](double rNits) {
				double v[3] = {
					DolbyVisionTrims::PqFromNits(rNits),
					DolbyVisionTrims::PqFromNits(300.0),
					DolbyVisionTrims::PqFromNits(150.0)
				};
				DvTrimSelection::ApplyPixel(v, ext, sig);
				return v[2];
			};

			// Check 599 -> 600 -> 601 nits (blue channel in 10-bit PQ codes must move smoothly, never jump ~50 codes).
			const double l2_599 = evalCpuL2(599.0), l2_600 = evalCpuL2(600.0), l2_601 = evalCpuL2(601.0);
			const double l8_599 = evalCpuL8(599.0), l8_600 = evalCpuL8(600.0), l8_601 = evalCpuL8(601.0);
			Assert::IsTrue(std::fabs(l2_601 - l2_599) * 1023.0 < 8.0,
				(L"F57 L2 peak step too large (599->601 nits): delta10=" + std::to_wstring((l2_601 - l2_599) * 1023.0)).c_str());
			Assert::IsTrue(std::fabs(l8_601 - l8_599) * 1023.0 < 8.0,
				(L"F57 L8 peak step too large (599->601 nits): delta10=" + std::to_wstring((l8_601 - l8_599) * 1023.0)).c_str());
			Assert::IsTrue(std::fabs(l2_600 - l2_599) * 1023.0 < 4.0 && std::fabs(l2_601 - l2_600) * 1023.0 < 6.0);
			Assert::IsTrue(std::fabs(l8_600 - l8_599) * 1023.0 < 4.0 && std::fabs(l8_601 - l8_600) * 1023.0 < 6.0);

			// Full ramp monotonicity / bounded step check across 595..606 nits.
			double prevL2 = evalCpuL2(595.0), prevL8 = evalCpuL8(595.0);
			for (int nits = 596; nits <= 606; ++nits)
			{
				const double curL2 = evalCpuL2(static_cast<double>(nits));
				const double curL8 = evalCpuL8(static_cast<double>(nits));
				Assert::IsTrue(std::fabs(curL2 - prevL2) * 1023.0 < 6.0, L"F57 L2 ramp step exceeds smooth bound");
				Assert::IsTrue(std::fabs(curL8 - prevL8) * 1023.0 < 6.0, L"F57 L8 ramp step exceeds smooth bound");
				prevL2 = curL2;
				prevL8 = curL8;
			}

			// Negative control: unguarded vs guarded at 599 nits differs significantly, proving the guard is active.
			double unguarded599[3] = {
				DolbyVisionTrims::PqFromNits(599.0),
				DolbyVisionTrims::PqFromNits(300.0),
				DolbyVisionTrims::PqFromNits(150.0)
			};
			DolbyVisionTrims::ApplyPixel(unguarded599, ext.base, sig, true, false);
			Assert::IsTrue(std::fabs(unguarded599[2] - l2_599) * 1023.0 > 15.0,
				L"Negative control: old unguarded/hard-edge jump at 599 nits must be > 15 10-bit codes");

			// GPU WARP verification of the exact same ramp through shaders/DV trims.glsl (both L2 and L8).
			std::string cleanLog;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP device for F57 ramp");
			fixture.CaptureLog(&cleanLog);
			ShaderHook trims(fixture, "DV trims.glsl", "dv_trims");
			const pl_hook* hook = trims.hook;
			const int W = 12, H = 1; // 595..606 nits
			std::vector<float> src(static_cast<size_t>(W) * H * 4u, 1.0f);
			for (int i = 0; i < W; ++i)
			{
				const size_t base = static_cast<size_t>(i) * 4u;
				src[base + 0u] = static_cast<float>(DolbyVisionTrims::PqFromNits(595.0 + i));
				src[base + 1u] = static_cast<float>(DolbyVisionTrims::PqFromNits(300.0));
				src[base + 2u] = static_cast<float>(DolbyVisionTrims::PqFromNits(150.0));
				src[base + 3u] = 1.0f;
			}
			for (const bool isExt : { false, true })
			{
				std::vector<std::pair<const char*, double>> params = isExt
					? DvTrimSelection::ShaderParameters(ext)
					: std::vector<std::pair<const char*, double>>{
						{ "dv_ext", 0.0 },
						{ "dv_slope", ext.base.slope },
						{ "dv_offset", ext.base.offset },
						{ "dv_power", ext.base.power },
						{ "dv_chroma_weight", ext.base.chromaWeight },
						{ "dv_sat_gain", ext.base.saturationGain }
					};
				const auto ic = DvDolbyStyle::ShaderParameters(false, prim);
				params.insert(params.end(), ic.begin(), ic.end());
				params.emplace_back("dv_signal_pq", 1.0);
				params.emplace_back("dv_gamma", sig.gamma);
				params.emplace_back("dv_peak_nits", sig.peakNits);
				params.emplace_back("dv_peak_pq", DolbyVisionTrims::PqFromNits(sig.peakNits));
				params.emplace_back("dv_near_black_nits", DolbyVisionTrims::NitsFromPq(DolbyVisionTrims::kNearBlackPq));
				params.emplace_back("dv_kr", sig.kr);
				params.emplace_back("dv_kb", sig.kb);
				for (const auto& kv : params)
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, kv.first, kv.second));
				const std::vector<float> out = RenderFloatField(fixture, hook, W, H, src, /*fboFloat32=*/true);
				const double gpu599 = static_cast<double>(out[4u * 4u + 2u]); // index 4 = 599 nits
				const double gpu601 = static_cast<double>(out[6u * 4u + 2u]); // index 6 = 601 nits
				Assert::IsTrue(std::fabs(gpu601 - gpu599) * 1023.0 < 8.0,
					(L"F57 GPU " + std::wstring(isExt ? L"L8" : L"L2") + L" peak step 599->601 nits too large: delta10=" +
						std::to_wstring((gpu601 - gpu599) * 1023.0)).c_str());
				// GPU must match CPU within 1e-3 PQ signal across the entire ramp.
				for (int i = 0; i < W; ++i)
				{
					const double cpuB = isExt ? evalCpuL8(595.0 + i) : evalCpuL2(595.0 + i);
					const double gpuB = static_cast<double>(out[static_cast<size_t>(i) * 4u + 2u]);
					Assert::AreEqual(cpuB, gpuB, 2e-3, L"F57 GPU/CPU mismatch along 595..606 nit peak ramp");
				}
			}

			// Must-Fix #6 (AUDIT-3-8-R3-B §1 row 4): ICtCp path (dv_space = 1), both normal and
			// cone-space extended-carry branches (CPU + GPU fboFloat32=true), 595..606 nits.
			const DvDolbyStyle::IctcpSignal ictcpSig = DvDolbyStyle::MakeSignal(sig, r, g, b, w);
			std::vector<float> srcExtCarry(static_cast<size_t>(W) * H * 4u, 1.0f);
			for (int i = 0; i < W; ++i)
			{
				const size_t base = static_cast<size_t>(i) * 4u;
				srcExtCarry[base + 0u] = static_cast<float>(DolbyVisionTrims::PqFromNits(595.0 + i));
				srcExtCarry[base + 1u] = static_cast<float>(DolbyVisionTrims::PqFromNits(300.0));
				srcExtCarry[base + 2u] = -0.25f; // negative BTB signal -> enters cone-space extended-carry branch
				srcExtCarry[base + 3u] = 1.0f;
			}
			for (const bool extCarry : { false, true })
			{
				const double blueSig = extCarry ? -0.25 : DolbyVisionTrims::PqFromNits(150.0);
				auto evalCpuIctcp = [&](double rNits, bool guardOn) {
					double v[3] = {
						DolbyVisionTrims::PqFromNits(rNits),
						DolbyVisionTrims::PqFromNits(300.0),
						blueSig
					};
					DvDolbyStyle::ApplyPixelIctcp(v, ext, ictcpSig, nullptr, false, extCarry, guardOn);
					return v[extCarry ? 0 : 2];
				};
				const double ic599 = evalCpuIctcp(599.0, true);
				const double ic600 = evalCpuIctcp(600.0, true);
				const double ic601 = evalCpuIctcp(601.0, true);
				const wchar_t* label = extCarry ? L"ICtCp-extCarry" : L"ICtCp";
				Assert::IsTrue(std::fabs(ic601 - ic599) * 1023.0 < 8.0,
					(L"F57 CPU " + std::wstring(label) + L" step 599->601 nits too large: delta10=" +
						std::to_wstring((ic601 - ic599) * 1023.0)).c_str());
				Assert::IsTrue(std::fabs(ic600 - ic599) * 1023.0 < 4.0 && std::fabs(ic601 - ic600) * 1023.0 < 6.0,
					(L"F57 CPU " + std::wstring(label) + L" discontinuity at peak boundary").c_str());
				double prevIc = evalCpuIctcp(595.0, true);
				for (int nits = 596; nits <= 606; ++nits)
				{
					const double curIc = evalCpuIctcp(static_cast<double>(nits), true);
					Assert::IsTrue(std::fabs(curIc - prevIc) * 1023.0 < 6.0,
						(L"F57 CPU " + std::wstring(label) + L" ramp step exceeds smooth bound").c_str());
					prevIc = curIc;
				}
				// Negative control: unguarded vs guarded at 599 nits differs significantly on both normal and extCarry paths.
				const double icUnguarded599 = evalCpuIctcp(599.0, false);
				Assert::IsTrue(std::fabs(icUnguarded599 - ic599) * 1023.0 > 15.0,
					(L"Negative control: " + std::wstring(label) + L" unguarded jump at 599 nits must be > 15 10-bit codes").c_str());

				std::vector<std::pair<const char*, double>> params = DvTrimSelection::ShaderParameters(ext);
				const auto icParams = DvDolbyStyle::ShaderParameters(true, prim);
				params.insert(params.end(), icParams.begin(), icParams.end());
				params.emplace_back("dv_signal_pq", 1.0);
				params.emplace_back("dv_gamma", sig.gamma);
				params.emplace_back("dv_peak_nits", sig.peakNits);
				params.emplace_back("dv_peak_pq", DolbyVisionTrims::PqFromNits(sig.peakNits));
				params.emplace_back("dv_near_black_nits", DolbyVisionTrims::NitsFromPq(DolbyVisionTrims::kNearBlackPq));
				params.emplace_back("dv_kr", sig.kr);
				params.emplace_back("dv_kb", sig.kb);
				for (const auto& kv : params)
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, kv.first, kv.second));
				const std::vector<float> outIc = RenderFloatField(
					fixture, hook, W, H, extCarry ? srcExtCarry : src, /*fboFloat32=*/true);
				const size_t ch = extCarry ? 0u : 2u;
				const double gpuIc599 = static_cast<double>(outIc[4u * 4u + ch]);
				const double gpuIc601 = static_cast<double>(outIc[6u * 4u + ch]);
				Assert::IsTrue(std::fabs(gpuIc601 - gpuIc599) * 1023.0 < 8.0,
					(L"F57 GPU " + std::wstring(label) + L" peak step 599->601 nits too large: delta10=" +
						std::to_wstring((gpuIc601 - gpuIc599) * 1023.0)).c_str());
				for (int i = 0; i < W; ++i)
				{
					const double cpuV = evalCpuIctcp(595.0 + i, true);
					const double gpuV = static_cast<double>(outIc[static_cast<size_t>(i) * 4u + ch]);
					Assert::AreEqual(cpuV, gpuV, 2e-3, L"F57 GPU/CPU ICtCp mismatch along 595..606 nit peak ramp");
				}
				std::ostringstream lmsg;
				lmsg << "F57 " << (extCarry ? "ICtCp-extCarry" : "ICtCp")
					<< " 599=" << (ic599 * 1023.0) << " 600=" << (ic600 * 1023.0)
					<< " 601=" << (ic601 * 1023.0) << " delta599_601=" << ((ic601 - ic599) * 1023.0) << " codes\n";
				Logger::WriteMessage(lmsg.str().c_str());
			}
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
		}

	};
}
