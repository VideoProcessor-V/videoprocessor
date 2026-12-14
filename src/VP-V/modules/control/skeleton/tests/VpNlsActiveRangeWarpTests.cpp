// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Wave A T-A1 (SW-SCALE S-8) Red-Team WARP GPU tests for shaders/vp_NLS.glsl active_lo/active_hi
// clamping and Vpv::RendererHost active-range host wiring.
// Category GpuWarp: runs on D3D11 WARP in CPU/WARP lanes (or hardware when VP_TEST_GPU=hardware).
// Strict RAII guards (ScopedLibplaceboD3d11, ScopedPlTex, ScopedPlHook) ensure zero GPU resource leaks
// when any assertion throws.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef VC_EXTRALEAN
#define VC_EXTRALEAN
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <afxwin.h>
#include "CppUnitTest.h"

#include <VP-V/modules/control/skeleton/RendererHostHelpers.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/log.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/custom.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VpNlsActiveRangeWarpTestsNs
{
	namespace
	{
		// Non-power-of-two warped-axis span with dual FP32 rounding stress:
		//   float(28)  / float(270) * 270.0f = 27.999998... (< 28: naive floor leaks bar texel 27)
		//   float(230) / float(270) * 270.0f = 230.000015... (> 230: naive ceil-1 leaks bar texel 230)
		constexpr int kWarpedSize = 270;
		constexpr int kCrossSize = 48;
		constexpr int kActiveStart = 28;
		constexpr int kActiveEnd = 230;
		constexpr int kEdgeBandTexels = 8;
		// Exact dyadic rationals representable with 0 rounding error in both FP16 and FP32 FBOs:
		//   3/4 = 0.75, 15/16 = 0.9375, -1/16 = -0.0625, 0 = 0.0.
		constexpr float kActiveEdgeVal = 0.75f;
		constexpr float kSubtitleVal = 0.9375f;
		constexpr float kBtbEdgeVal = -0.0625f;
		constexpr float kBarVal = 0.0f;
		constexpr float kStretchRatio = 1.33f;

		struct ScopedLibplaceboD3d11
		{
			pl_log log = nullptr;
			pl_d3d11 d3d11 = nullptr;
			pl_renderer renderer = nullptr;
			std::string errorLog;

			ScopedLibplaceboD3d11() = default;
			~ScopedLibplaceboD3d11()
			{
				if (renderer)
					pl_renderer_destroy(&renderer);
				if (d3d11)
					pl_d3d11_destroy(&d3d11);
				if (log)
					pl_log_destroy(&log);
			}
			ScopedLibplaceboD3d11(const ScopedLibplaceboD3d11&) = delete;
			ScopedLibplaceboD3d11& operator=(const ScopedLibplaceboD3d11&) = delete;

			static void LogCallback(void* priv, enum pl_log_level level, const char* msg)
			{
				if (!priv || !msg || level > PL_LOG_WARN)
					return;
				auto* self = static_cast<ScopedLibplaceboD3d11*>(priv);
				self->errorLog += msg;
				self->errorLog.push_back('\n');
			}

			bool Create()
			{
				pl_log_params logParams{};
				logParams.log_cb = &ScopedLibplaceboD3d11::LogCallback;
				logParams.log_priv = this;
				logParams.log_level = PL_LOG_WARN;
				log = pl_log_create(PL_API_VER, &logParams);
				if (!log)
					return false;

				std::string deviceName;
				const pl_d3d11_params deviceParams = ExtendedRangeGpuProbe::TestDeviceParams(&deviceName);
				d3d11 = pl_d3d11_create(log, &deviceParams);
				if (!d3d11)
					return false;

				renderer = pl_renderer_create(log, d3d11->gpu);
				return renderer != nullptr;
			}

			pl_gpu PlGpu() const { return d3d11 ? d3d11->gpu : nullptr; }

			void AssertCleanLog(const wchar_t* context) const
			{
				std::string remaining;
				std::istringstream lines(errorLog);
				for (std::string line; std::getline(lines, line);)
				{
					if (line.find("Spent ") != std::string::npos && line.find("ms ") != std::string::npos)
						continue;
					if (!line.empty())
						remaining += line + "\n";
				}
				if (!remaining.empty())
				{
					const std::wstring wrem(remaining.begin(), remaining.end());
					Assert::Fail((std::wstring(context) + L": libplacebo logged warnings/errors:\n" + wrem).c_str());
				}
			}
		};

		struct ScopedPlTex
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			ScopedPlTex(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			~ScopedPlTex()
			{
				if (gpu && tex)
					pl_tex_destroy(gpu, &tex);
			}
			ScopedPlTex(const ScopedPlTex&) = delete;
			ScopedPlTex& operator=(const ScopedPlTex&) = delete;
		};

		struct ScopedPlHook
		{
			const pl_hook* hook = nullptr;
			explicit ScopedPlHook(const pl_hook* h) : hook(h) {}
			ScopedPlHook(ScopedPlHook&& other) noexcept : hook(other.hook) { other.hook = nullptr; }
			~ScopedPlHook()
			{
				if (hook)
					pl_mpv_user_shader_destroy(&hook);
			}
			ScopedPlHook(const ScopedPlHook&) = delete;
			ScopedPlHook& operator=(const ScopedPlHook&) = delete;
			ScopedPlHook& operator=(ScopedPlHook&&) = delete;
		};

		bool TryReadFile(const std::string& path, std::string& out)
		{
			std::ifstream input(path, std::ios::binary);
			if (!input.is_open())
				return false;
			out.assign((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
			return !out.empty();
		}

		// Resolves shaders/vp_NLS.glsl cleanly across deployed and source-tree test runs:
		//   1. VP_TEST_SHADER_DIR env var (<dir>\vp_NLS.glsl, <dir>\shaders\vp_NLS.glsl)
		//   2. Test DLL directory (<dll_dir>\shaders\vp_NLS.glsl, <dll_dir>\vp_NLS.glsl)
		//   3. Repo root derived from __FILE__ (<repo>\shaders\vp_NLS.glsl)
		//   4. Current working directory (shaders\vp_NLS.glsl)
		std::string ResolveVpNlsShaderFile(const char* fileName)
		{
			const std::string fname(fileName);
			std::vector<std::string> candidates;

			// 1. VP_TEST_SHADER_DIR environment variable.
			char* envDir = nullptr;
			size_t envLen = 0;
			if (_dupenv_s(&envDir, &envLen, "VP_TEST_SHADER_DIR") == 0 && envDir)
			{
				std::string dir(envDir);
				std::free(envDir);
				while (!dir.empty() && (dir.back() == '\\' || dir.back() == '/'))
					dir.pop_back();
				if (!dir.empty())
				{
					candidates.push_back(dir + "\\" + fname);
					candidates.push_back(dir + "\\shaders\\" + fname);
				}
			}

			// 2. Test DLL directory.
			HMODULE hMod = nullptr;
			if (GetModuleHandleExA(
					GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
					reinterpret_cast<LPCSTR>(&ResolveVpNlsShaderFile), &hMod) && hMod)
			{
				char modPath[MAX_PATH] = {};
				const DWORD len = GetModuleFileNameA(hMod, modPath, MAX_PATH);
				if (len > 0 && len < MAX_PATH)
				{
					std::string dir(modPath, len);
					const size_t sep = dir.find_last_of("\\/");
					if (sep != std::string::npos)
					{
						dir.resize(sep);
						candidates.push_back(dir + "\\shaders\\" + fname);
						candidates.push_back(dir + "\\" + fname);
					}
				}
			}

			// 3. Repo root derived from __FILE__ (only when "\src\" is present).
			{
				std::string path = __FILE__;
				std::replace(path.begin(), path.end(), '/', '\\');
				const size_t pos = path.rfind("\\src\\");
				if (pos != std::string::npos)
				{
					path.resize(pos + 1);
					candidates.push_back(path + "shaders\\" + fname);
				}
			}

			// 4. Current working directory.
			candidates.push_back("shaders\\" + fname);

			std::string source;
			for (const std::string& candidate : candidates)
			{
				if (TryReadFile(candidate, source))
					return source;
			}

			std::string tried;
			for (const std::string& candidate : candidates)
				tried += "  " + candidate + "\n";
			const std::wstring wtried(tried.begin(), tried.end());
			const std::wstring wfname(fname.begin(), fname.end());
			Assert::Fail((L"Failed to locate shaders/" + wfname + L"; probed:\n" + wtried).c_str());
			return {};
		}

		std::string ResolveVpNlsShaderSource()
		{
			return ResolveVpNlsShaderFile("vp_NLS.glsl");
		}

		std::string ResolveVpNlsPlusShaderSource()
		{
			return ResolveVpNlsShaderFile("vp_NLSPlus.glsl");
		}

		void ReplaceAll(std::string& text, const std::string& from, const std::string& to)
		{
			size_t pos = 0;
			while ((pos = text.find(from, pos)) != std::string::npos)
			{
				text.replace(pos, from.size(), to);
				pos += to.size();
			}
		}

		// Parses bundled shaders/vp_NLS.glsl with classic power curve (strength=1, curve=2, geometry=0)
		// and asserts zero libplacebo init/parse warnings or errors.
		ScopedPlHook ParseVpNlsHook(ScopedLibplaceboD3d11& dev)
		{
			std::string source = ResolveVpNlsShaderSource();

			ReplaceAll(source, "{{strength}}", "1.0");
			ReplaceAll(source, "{{curve}}", "2.0");
			ReplaceAll(source, "{{geometry}}", "0");
			ReplaceAll(source, "{{center_protection}}", "0.0");
			Assert::IsTrue(source.find("{{") == std::string::npos,
				L"shaders/vp_NLS.glsl still contains an unsubstituted template token");

			ScopedPlHook hook(pl_mpv_user_shader_parse(dev.PlGpu(), source.data(), source.size()));
			Assert::IsNotNull(hook.hook, L"libplacebo failed to parse shaders/vp_NLS.glsl");
			dev.AssertCleanLog(L"ParseVpNlsHook");
			return hook;
		}

		// Parses bundled shaders/vp_NLSPlus.glsl with 2-axis balance and asserts zero libplacebo warnings/errors.
		ScopedPlHook ParseVpNlsPlusHook(ScopedLibplaceboD3d11& dev, const char* axisBalance = "0.25")
		{
			std::string source = ResolveVpNlsPlusShaderSource();

			ReplaceAll(source, "{{strength}}", "1.0");
			ReplaceAll(source, "{{curve}}", "2.0");
			ReplaceAll(source, "{{axis_balance}}", axisBalance);
			ReplaceAll(source, "{{max_center_zoom}}", "1.25");
			ReplaceAll(source, "{{geometry}}", "0");
			ReplaceAll(source, "{{horizontal_center_protection}}", "0.0");
			ReplaceAll(source, "{{vertical_center_protection}}", "0.0");
			Assert::IsTrue(source.find("{{") == std::string::npos,
				L"shaders/vp_NLSPlus.glsl still contains an unsubstituted template token");

			ScopedPlHook hook(pl_mpv_user_shader_parse(dev.PlGpu(), source.data(), source.size()));
			Assert::IsNotNull(hook.hook, L"libplacebo failed to parse shaders/vp_NLSPlus.glsl");
			dev.AssertCleanLog(L"ParseVpNlsPlusHook");
			return hook;
		}

		void SetRawFloatParam(const pl_hook* hook, const char* name, float value)
		{
			Assert::IsNotNull(hook, L"hook must not be null");
			bool found = false;
			for (int i = 0; i < hook->num_parameters; ++i)
			{
				const pl_hook_par& par = hook->parameters[i];
				if (par.name && par.data && par.type == PL_VAR_FLOAT && std::strcmp(par.name, name) == 0)
				{
					par.data->f = value;
					found = true;
				}
			}
			const std::wstring wname(name, name + std::strlen(name));
			Assert::IsTrue(found, (L"Expected dynamic float parameter not found in vp_NLS.glsl: " + wname).c_str());
		}

		float GetRawFloatParam(const pl_hook* hook, const char* name)
		{
			Assert::IsNotNull(hook, L"hook must not be null");
			for (int i = 0; i < hook->num_parameters; ++i)
			{
				const pl_hook_par& par = hook->parameters[i];
				if (par.name && par.data && par.type == PL_VAR_FLOAT && std::strcmp(par.name, name) == 0)
					return par.data->f;
			}
			const std::wstring wname(name, name + std::strlen(name));
			Assert::Fail((L"Expected dynamic float parameter not found in vp_NLS.glsl: " + wname).c_str());
			return 0.0f;
		}

		// Independent analytic classic NLS power-curve coordinate map (curve=2.0, geometry=0).
		double AnalyticClassicNlsMap(double coord, double stretchRatio)
		{
			const double centered = coord * 2.0 - 1.0;
			const double radius = std::fabs(centered);
			const double mappedRadius = stretchRatio * radius - (stretchRatio - 1.0) * (radius * radius);
			const double mapped = (centered < 0.0 ? -mappedRadius : mappedRadius) * 0.5 + 0.5;
			return (std::max)(0.0, (std::min)(1.0, mapped));
		}

		bool FloatBitIdentical(float a, float b)
		{
			uint32_t ba = 0;
			uint32_t bb = 0;
			std::memcpy(&ba, &a, sizeof(ba));
			std::memcpy(&bb, &b, sizeof(bb));
			return ba == bb;
		}

		pl_frame MakeLinearFloatRgbFrame(pl_tex tex)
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
			f.repr.alpha = PL_ALPHA_NONE;
			f.color.primaries = PL_COLOR_PRIM_BT_709;
			f.color.transfer = PL_COLOR_TRC_LINEAR;
			return f;
		}

		std::vector<float> RenderRgba32fCropped(ScopedLibplaceboD3d11& dev, const pl_hook* hook,
			int srcW, int srcH, const std::vector<float>& srcRgba,
			const pl_rect2df& srcCrop, int dstW, int dstH)
		{
			Assert::AreEqual(static_cast<size_t>(srcW) * static_cast<size_t>(srcH) * 4u, srcRgba.size(),
				L"source RGBA32F buffer size mismatch");
			pl_gpu gpu = dev.PlGpu();
			Assert::IsNotNull(gpu, L"pl_gpu is null");

			pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmt, L"No host-readable RGBA32F texture format available on D3D11 device");

			pl_tex_params sp{};
			sp.w = srcW;
			sp.h = srcH;
			sp.format = fmt;
			sp.sampleable = true;
			sp.initial_data = srcRgba.data();
			ScopedPlTex srcTex(gpu, pl_tex_create(gpu, &sp));
			Assert::IsNotNull(srcTex.tex, L"Failed to create RGBA32F source texture");

			pl_tex_params dp{};
			dp.w = dstW;
			dp.h = dstH;
			dp.format = fmt;
			dp.renderable = true;
			dp.host_readable = true;
			ScopedPlTex dstTex(gpu, pl_tex_create(gpu, &dp));
			Assert::IsNotNull(dstTex.tex, L"Failed to create RGBA32F target texture");

			pl_frame image = MakeLinearFloatRgbFrame(srcTex.tex);
			image.crop = srcCrop;
			pl_frame out = MakeLinearFloatRgbFrame(dstTex.tex);
			pl_render_params params = pl_render_fast_params;
			params.dither_params = nullptr;
			params.error_diffusion = nullptr;
			params.deband_params = nullptr;
			params.peak_detect_params = nullptr;
			params.color_map_params = nullptr;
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

			dev.errorLog.clear();
			Assert::IsTrue(pl_render_image(dev.renderer, &image, &out, &params),
				L"pl_render_image failed while running vp_NLS.glsl");
			pl_gpu_finish(gpu);

			const pl_render_errors errs = pl_renderer_get_errors(dev.renderer);
			Assert::AreEqual(static_cast<uint32_t>(PL_RENDER_ERR_NONE), static_cast<uint32_t>(errs.errors),
				L"pl_renderer reported render errors while running vp_NLS.glsl");
			Assert::AreEqual(0, errs.num_disabled_hooks,
				L"vp_NLS.glsl hook was disabled by libplacebo");
			dev.AssertCleanLog(L"RenderRgba32fCropped");

			std::vector<float> dstRgba(static_cast<size_t>(dstW) * static_cast<size_t>(dstH) * 4u, 0.0f);
			pl_tex_transfer_params dl{};
			dl.tex = dstTex.tex;
			dl.ptr = dstRgba.data();
			Assert::IsTrue(pl_tex_download(gpu, &dl), L"pl_tex_download failed");
			return dstRgba;
		}

		std::vector<float> RenderRgba32f(ScopedLibplaceboD3d11& dev, const pl_hook* hook,
			int w, int h, const std::vector<float>& srcRgba)
		{
			return RenderRgba32fCropped(dev, hook, w, h, srcRgba, pl_rect2df{}, w, h);
		}

		// Builds an RGBA32F image with dark bars outside [kActiveStart, kActiveEnd) along the warped
		// axis, uniform FP16-exact 0.75f active edge bands (kEdgeBandTexels wide at each edge), and a
		// non-constant 2D interior texture so 0-ULP interior bit-identity is genuinely non-vacuous.
		std::vector<float> BuildBarredPicture(int w, int h, bool verticalWarp)
		{
			std::vector<float> rgba(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0.0f);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					const int warpedCoord = verticalWarp ? y : x;
					const int crossCoord = verticalWarp ? x : y;
					float r = kBarVal;
					float g = kBarVal;
					float b = kBarVal;
					if (warpedCoord >= kActiveStart && warpedCoord < kActiveEnd)
					{
						if (warpedCoord < kActiveStart + kEdgeBandTexels ||
							warpedCoord >= kActiveEnd - kEdgeBandTexels)
						{
							r = g = b = kActiveEdgeVal;
						}
						else
						{
							const double u = static_cast<double>(warpedCoord) * 0.17 + static_cast<double>(crossCoord) * 0.11;
							r = static_cast<float>(0.45 + 0.30 * std::sin(u));
							g = static_cast<float>(0.45 + 0.30 * std::cos(u * 1.3 + 0.4));
							b = static_cast<float>(0.45 + 0.25 * std::sin(u * 0.7 - 0.8));
						}
					}
					const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4u;
					rgba[idx + 0] = r;
					rgba[idx + 1] = g;
					rgba[idx + 2] = b;
					rgba[idx + 3] = 1.0f;
				}
			}
			return rgba;
		}
	}

	TEST_CLASS(VpNlsActiveRangeWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(LetterboxVerticalWarpZeroBarBleedAndInteriorBitIdentity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LetterboxVerticalWarpZeroBarBleedAndInteriorBitIdentity)
		{
			ScopedLibplaceboD3d11 dev;
			Assert::IsTrue(dev.Create(), L"Could not create D3D11 libplacebo device");
			ScopedPlHook hook = ParseVpNlsHook(dev);

			const int w = kCrossSize;
			const int h = kWarpedSize;
			const std::vector<float> src = BuildBarredPicture(w, h, true);

			SetRawFloatParam(hook.hook, "stretch_ratio", kStretchRatio);
			SetRawFloatParam(hook.hook, "warp_axis", 1.0f);
			Vpv::RendererHost::SetNlsSampling(hook.hook, true);

			// Negative control on the exact same input: unclamped (0.0, 1.0).
			Vpv::RendererHost::SetNlsActiveRange(hook.hook, 0.0f, 1.0f);
			const std::vector<float> unclamped = RenderRgba32f(dev, hook.hook, w, h, src);

			// Protected leg via production host wiring: ComputeNlsActiveRange + SetNlsActiveRange.
			float activeLo = 0.0f;
			float activeHi = 1.0f;
			Vpv::RendererHost::ComputeNlsActiveRange(
				true, 0, kActiveStart, w, kActiveEnd, w, h, true, activeLo, activeHi);
			Vpv::RendererHost::SetNlsActiveRange(hook.hook, activeLo, activeHi);
			const std::vector<float> clamped = RenderRgba32f(dev, hook.hook, w, h, src);

			const double edgeWindow = 3.0 / static_cast<double>(h);
			float maxUnclampedTopBleed = 0.0f;
			float maxUnclampedBotBleed = 0.0f;
			float maxClampedEdgeErr = 0.0f;
			size_t topEdgePixels = 0;
			size_t botEdgePixels = 0;
			size_t interiorPixels = 0;
			size_t interiorBitMismatches = 0;

			for (int y = 0; y < h; ++y)
			{
				const double mapped = AnalyticClassicNlsMap((static_cast<double>(y) + 0.5) / static_cast<double>(h), kStretchRatio);
				const bool inTopEdge = mapped >= static_cast<double>(activeLo) && mapped < static_cast<double>(activeLo) + edgeWindow;
				const bool inBotEdge = mapped <= static_cast<double>(activeHi) && mapped > static_cast<double>(activeHi) - edgeWindow;
				const double c = mapped * static_cast<double>(h) - 0.5;
				const bool inInterior = c >= static_cast<double>(kActiveStart) + 4.0 &&
					c <= static_cast<double>(kActiveEnd - 1) - 4.0;

				for (int x = 0; x < w; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4u;
					if (inTopEdge || inBotEdge)
					{
						for (int ch = 0; ch < 3; ++ch)
						{
							const float uErr = std::fabs(unclamped[idx + ch] - kActiveEdgeVal);
							const float cErr = std::fabs(clamped[idx + ch] - kActiveEdgeVal);
							if (inTopEdge && uErr > maxUnclampedTopBleed) maxUnclampedTopBleed = uErr;
							if (inBotEdge && uErr > maxUnclampedBotBleed) maxUnclampedBotBleed = uErr;
							if (cErr > maxClampedEdgeErr) maxClampedEdgeErr = cErr;
						}
						if (inTopEdge) ++topEdgePixels;
						if (inBotEdge) ++botEdgePixels;
					}
					if (inInterior)
					{
						++interiorPixels;
						for (int ch = 0; ch < 3; ++ch)
						{
							if (!FloatBitIdentical(clamped[idx + ch], unclamped[idx + ch]))
								++interiorBitMismatches;
						}
					}
				}
			}

			Assert::IsTrue(topEdgePixels >= static_cast<size_t>(w), L"must sample full top active-edge row");
			Assert::IsTrue(botEdgePixels >= static_cast<size_t>(w), L"must sample full bottom active-edge row");
			Assert::IsTrue(interiorPixels >= static_cast<size_t>(w) * 100u, L"must cover wide interior region");

			// Same-input negative control must prove Catmull-Rom bleeds dark bars into BOTH active edges.
			Assert::IsTrue(maxUnclampedTopBleed > 0.015f,
				L"negative control: unclamped top active edge must visibly bleed dark letterbox bar");
			Assert::IsTrue(maxUnclampedBotBleed > 0.10f,
				L"negative control: unclamped bottom active edge must visibly bleed dark letterbox bar");

			// Protected leg: zero bar bleed on every active edge pixel, and 0-ULP interior bit-identity.
			Assert::IsTrue(maxClampedEdgeErr <= 1e-4f,
				L"protected letterbox active edge must have zero bar bleed (err <= 1e-4)");
			Assert::AreEqual(size_t(0), interiorBitMismatches,
				L"interior pixels >= 4 texels from bar edges must be 0-ULP bit-identical to (0, 1) baseline");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(PillarboxHorizontalWarpZeroBarBleedAndInteriorBitIdentity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PillarboxHorizontalWarpZeroBarBleedAndInteriorBitIdentity)
		{
			ScopedLibplaceboD3d11 dev;
			Assert::IsTrue(dev.Create(), L"Could not create D3D11 libplacebo device");
			ScopedPlHook hook = ParseVpNlsHook(dev);

			const int w = kWarpedSize;
			const int h = kCrossSize;
			const std::vector<float> src = BuildBarredPicture(w, h, false);

			SetRawFloatParam(hook.hook, "stretch_ratio", kStretchRatio);
			SetRawFloatParam(hook.hook, "warp_axis", 0.0f);
			Vpv::RendererHost::SetNlsSampling(hook.hook, true);

			// Negative control on the exact same input: unclamped (0.0, 1.0).
			Vpv::RendererHost::SetNlsActiveRange(hook.hook, 0.0f, 1.0f);
			const std::vector<float> unclamped = RenderRgba32f(dev, hook.hook, w, h, src);

			// Protected leg via production host wiring.
			float activeLo = 0.0f;
			float activeHi = 1.0f;
			Vpv::RendererHost::ComputeNlsActiveRange(
				true, kActiveStart, 0, kActiveEnd, h, w, h, false, activeLo, activeHi);
			Vpv::RendererHost::SetNlsActiveRange(hook.hook, activeLo, activeHi);
			const std::vector<float> clamped = RenderRgba32f(dev, hook.hook, w, h, src);

			const double edgeWindow = 3.0 / static_cast<double>(w);
			float maxUnclampedLeftBleed = 0.0f;
			float maxUnclampedRightBleed = 0.0f;
			float maxClampedEdgeErr = 0.0f;
			size_t leftEdgePixels = 0;
			size_t rightEdgePixels = 0;
			size_t interiorPixels = 0;
			size_t interiorBitMismatches = 0;

			for (int x = 0; x < w; ++x)
			{
				const double mapped = AnalyticClassicNlsMap((static_cast<double>(x) + 0.5) / static_cast<double>(w), kStretchRatio);
				const bool inLeftEdge = mapped >= static_cast<double>(activeLo) && mapped < static_cast<double>(activeLo) + edgeWindow;
				const bool inRightEdge = mapped <= static_cast<double>(activeHi) && mapped > static_cast<double>(activeHi) - edgeWindow;
				const double c = mapped * static_cast<double>(w) - 0.5;
				const bool inInterior = c >= static_cast<double>(kActiveStart) + 4.0 &&
					c <= static_cast<double>(kActiveEnd - 1) - 4.0;

				for (int y = 0; y < h; ++y)
				{
					const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4u;
					if (inLeftEdge || inRightEdge)
					{
						for (int ch = 0; ch < 3; ++ch)
						{
							const float uErr = std::fabs(unclamped[idx + ch] - kActiveEdgeVal);
							const float cErr = std::fabs(clamped[idx + ch] - kActiveEdgeVal);
							if (inLeftEdge && uErr > maxUnclampedLeftBleed) maxUnclampedLeftBleed = uErr;
							if (inRightEdge && uErr > maxUnclampedRightBleed) maxUnclampedRightBleed = uErr;
							if (cErr > maxClampedEdgeErr) maxClampedEdgeErr = cErr;
						}
						if (inLeftEdge) ++leftEdgePixels;
						if (inRightEdge) ++rightEdgePixels;
					}
					if (inInterior)
					{
						++interiorPixels;
						for (int ch = 0; ch < 3; ++ch)
						{
							if (!FloatBitIdentical(clamped[idx + ch], unclamped[idx + ch]))
								++interiorBitMismatches;
						}
					}
				}
			}

			Assert::IsTrue(leftEdgePixels >= static_cast<size_t>(h), L"must sample full left active-edge column");
			Assert::IsTrue(rightEdgePixels >= static_cast<size_t>(h), L"must sample full right active-edge column");
			Assert::IsTrue(interiorPixels >= static_cast<size_t>(h) * 100u, L"must cover wide interior region");

			Assert::IsTrue(maxUnclampedLeftBleed > 0.015f,
				L"negative control: unclamped left active edge must visibly bleed dark pillarbox bar");
			Assert::IsTrue(maxUnclampedRightBleed > 0.10f,
				L"negative control: unclamped right active edge must visibly bleed dark pillarbox bar");
			Assert::IsTrue(maxClampedEdgeErr <= 1e-4f,
				L"protected pillarbox active edge must have zero bar bleed (err <= 1e-4)");
			Assert::AreEqual(size_t(0), interiorBitMismatches,
				L"pillarbox interior pixels >= 4 texels from bar edges must be 0-ULP bit-identical to (0, 1) baseline");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(BarAndBarSubtitlePreservedOutsideActiveRange)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BarAndBarSubtitlePreservedOutsideActiveRange)
		{
			ScopedLibplaceboD3d11 dev;
			Assert::IsTrue(dev.Create(), L"Could not create D3D11 libplacebo device");
			ScopedPlHook hook = ParseVpNlsHook(dev);

			const int w = 64;
			const int h = kWarpedSize;
			constexpr int kSubX0 = 16;
			constexpr int kSubX1 = 48;
			constexpr int kTopSubY0 = 8;
			constexpr int kTopSubY1 = 16;
			constexpr int kBotSubY0 = 246;
			constexpr int kBotSubY1 = 254;

			std::vector<float> src(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0.0f);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					float v = kBarVal;
					if (y >= kActiveStart && y < kActiveEnd)
						v = kActiveEdgeVal;
					else if (x >= kSubX0 && x < kSubX1 &&
						((y >= kTopSubY0 && y < kTopSubY1) || (y >= kBotSubY0 && y < kBotSubY1)))
						v = kSubtitleVal;
					const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4u;
					src[idx + 0] = v;
					src[idx + 1] = v;
					src[idx + 2] = v;
					src[idx + 3] = 1.0f;
				}
			}

			SetRawFloatParam(hook.hook, "stretch_ratio", kStretchRatio);
			SetRawFloatParam(hook.hook, "warp_axis", 1.0f);
			Vpv::RendererHost::SetNlsSampling(hook.hook, true);

			// Unclamped (0.0, 1.0) baseline on exact same input.
			Vpv::RendererHost::SetNlsActiveRange(hook.hook, 0.0f, 1.0f);
			const std::vector<float> unclamped = RenderRgba32f(dev, hook.hook, w, h, src);

			// Protected leg with active_lo/active_hi clamped to [kActiveStart, kActiveEnd].
			float activeLo = 0.0f;
			float activeHi = 1.0f;
			Vpv::RendererHost::ComputeNlsActiveRange(
				true, 0, kActiveStart, w, kActiveEnd, w, h, true, activeLo, activeHi);
			Vpv::RendererHost::SetNlsActiveRange(hook.hook, activeLo, activeHi);
			const std::vector<float> clamped = RenderRgba32f(dev, hook.hook, w, h, src);

			float maxUnclampedActiveBleed = 0.0f;
			float maxClampedActiveErr = 0.0f;
			float maxDarkBarAbs = 0.0f;
			float minTopSubVal = 10.0f;
			float minBotSubVal = 10.0f;
			float maxSubErr = 0.0f;
			size_t darkBarPixels = 0;
			size_t topSubPixels = 0;
			size_t botSubPixels = 0;
			size_t barBitMismatches = 0;

			for (int y = 0; y < h; ++y)
			{
				const double mapped = AnalyticClassicNlsMap((static_cast<double>(y) + 0.5) / static_cast<double>(h), kStretchRatio);
				const double posY = mapped * static_cast<double>(h);
				const bool inActive = mapped >= static_cast<double>(activeLo) && mapped <= static_cast<double>(activeHi);
				const bool inDarkBarBand = (posY >= 18.0 && posY <= 24.0) || (posY >= 234.0 && posY <= 244.0);
				const bool inTopSubBand = posY >= 10.0 && posY <= 14.0;
				const bool inBotSubBand = posY >= 248.0 && posY <= 252.0;

				for (int x = 0; x < w; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4u;
					const float uR = unclamped[idx + 0];
					const float cR = clamped[idx + 0];

					if (inActive)
					{
						maxUnclampedActiveBleed = (std::max)(maxUnclampedActiveBleed, std::fabs(uR - kActiveEdgeVal));
						maxClampedActiveErr = (std::max)(maxClampedActiveErr, std::fabs(cR - kActiveEdgeVal));
					}
					if (inDarkBarBand)
					{
						++darkBarPixels;
						maxDarkBarAbs = (std::max)(maxDarkBarAbs, std::fabs(cR));
						if (!FloatBitIdentical(cR, uR))
							++barBitMismatches;
					}
					if ((inTopSubBand || inBotSubBand) && x >= kSubX0 + 4 && x < kSubX1 - 4)
					{
						if (inTopSubBand)
						{
							++topSubPixels;
							minTopSubVal = (std::min)(minTopSubVal, cR);
						}
						else
						{
							++botSubPixels;
							minBotSubVal = (std::min)(minBotSubVal, cR);
						}
						maxSubErr = (std::max)(maxSubErr, std::fabs(cR - kSubtitleVal));
						if (!FloatBitIdentical(cR, uR))
							++barBitMismatches;
					}
				}
			}

			Assert::IsTrue(darkBarPixels > 500u, L"must sample substantial dark bar region");
			Assert::IsTrue(topSubPixels > 50u && botSubPixels > 50u, L"must sample both top and bottom bar subtitles");

			// Negative control + active-edge protection hold simultaneously on the same frame.
			Assert::IsTrue(maxUnclampedActiveBleed > 0.10f,
				L"negative control: unclamped active edge must bleed bar on subtitle fixture");
			Assert::IsTrue(maxClampedActiveErr <= 1e-4f,
				L"protected active edge must eliminate bar bleed on subtitle fixture");

			// Dark bar and bright bar subtitles stay untouched (NOT smeared to 0.75f active edge!).
			Assert::IsTrue(maxDarkBarAbs <= 1e-4f,
				L"dark bar pixels outside [active_lo, active_hi] must stay ~0.0, not smeared with 0.75 active edge");
			Assert::IsTrue(minTopSubVal > 0.93f && minBotSubVal > 0.93f && maxSubErr <= 1e-4f,
				L"bright bar subtitles outside [active_lo, active_hi] must remain crisp at 0.9375 (not smeared to 0.75)");
			Assert::AreEqual(size_t(0), barBitMismatches,
				L"bar and bar-subtitle regions must remain 0-ULP bit-identical to (0, 1) baseline");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DefaultsBitIdentityInvalidRangeFallbackAndBtbPreservation)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DefaultsBitIdentityInvalidRangeFallbackAndBtbPreservation)
		{
			ScopedLibplaceboD3d11 dev;
			Assert::IsTrue(dev.Create(), L"Could not create D3D11 libplacebo device");
			ScopedPlHook hook = ParseVpNlsHook(dev);

			// 1. Verify freshly parsed vp_NLS.glsl exposes default active_lo == 0.0 and active_hi == 1.0.
			Assert::AreEqual(0.0f, GetRawFloatParam(hook.hook, "active_lo"), 0.0f,
				L"vp_NLS.glsl default active_lo must be 0.0");
			Assert::AreEqual(1.0f, GetRawFloatParam(hook.hook, "active_hi"), 0.0f,
				L"vp_NLS.glsl default active_hi must be 1.0");

			const int w = kCrossSize;
			const int h = kWarpedSize;
			const std::vector<float> src = BuildBarredPicture(w, h, true);

			SetRawFloatParam(hook.hook, "stretch_ratio", kStretchRatio);
			SetRawFloatParam(hook.hook, "warp_axis", 1.0f);
			Vpv::RendererHost::SetNlsSampling(hook.hook, true);

			// Default run (untouched active_lo/active_hi).
			const std::vector<float> defaultRun = RenderRgba32f(dev, hook.hook, w, h, src);

			// Explicit (0.0, 1.0) via SetNlsActiveRange.
			Vpv::RendererHost::SetNlsActiveRange(hook.hook, 0.0f, 1.0f);
			const std::vector<float> explicitFullRun = RenderRgba32f(dev, hook.hook, w, h, src);

			// Raw shader-level equal (0.5, 0.5) and inverted (0.8, 0.2) bypass host sanitization
			// to prove vp_NLS.glsl's own guard falls back to full-texture sampling without a 1-texel smear.
			SetRawFloatParam(hook.hook, "active_lo", 0.5f);
			SetRawFloatParam(hook.hook, "active_hi", 0.5f);
			const std::vector<float> rawEqualRun = RenderRgba32f(dev, hook.hook, w, h, src);

			SetRawFloatParam(hook.hook, "active_lo", 0.8f);
			SetRawFloatParam(hook.hook, "active_hi", 0.2f);
			const std::vector<float> rawInvertedRun = RenderRgba32f(dev, hook.hook, w, h, src);

			// Host-sanitized inverted (0.8, 0.2) via SetNlsActiveRange.
			Vpv::RendererHost::SetNlsActiveRange(hook.hook, 0.8f, 0.2f);
			const std::vector<float> hostInvertedRun = RenderRgba32f(dev, hook.hook, w, h, src);

			auto assertAllBitsIdentical = [&](const std::vector<float>& candidate, const wchar_t* label)
			{
				Assert::AreEqual(defaultRun.size(), candidate.size(), label);
				size_t mismatches = 0;
				for (size_t i = 0; i < defaultRun.size(); ++i)
				{
					if (!FloatBitIdentical(defaultRun[i], candidate[i]))
						++mismatches;
				}
				Assert::AreEqual(size_t(0), mismatches, label);
			};

			assertAllBitsIdentical(explicitFullRun, L"explicit (0, 1) must be 0-ULP bit-identical to default");
			assertAllBitsIdentical(rawEqualRun, L"raw shader equal (0.5, 0.5) must fall back 0-ULP identically to (0, 1)");
			assertAllBitsIdentical(rawInvertedRun, L"raw shader inverted (0.8, 0.2) must fall back 0-ULP identically to (0, 1)");
			assertAllBitsIdentical(hostInvertedRun, L"host-sanitized inverted (0.8, 0.2) must match (0, 1) 0-ULP");

			// Same-input negative control: applying a valid active range MUST change edge pixels on this hook.
			float activeLo = 0.0f;
			float activeHi = 1.0f;
			Vpv::RendererHost::ComputeNlsActiveRange(
				true, 0, kActiveStart, w, kActiveEnd, w, h, true, activeLo, activeHi);
			Vpv::RendererHost::SetNlsActiveRange(hook.hook, activeLo, activeHi);
			const std::vector<float> validClampedRun = RenderRgba32f(dev, hook.hook, w, h, src);
			float maxValidDiff = 0.0f;
			for (size_t i = 0; i < defaultRun.size(); ++i)
				maxValidDiff = (std::max)(maxValidDiff, std::fabs(validClampedRun[i] - defaultRun[i]));
			Assert::IsTrue(maxValidDiff > 0.10f,
				L"negative control: valid active range must measurably change edge pixels relative to (0, 1) default");

			// 2. BTB (below video black, < 0.0 in float) preservation under active-range clamping.
			std::vector<float> btbSrc(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0.0f);
			for (int y = 0; y < h; ++y)
			{
				float v = 0.0f;
				if (y >= kActiveStart && y < kActiveEnd)
				{
					if (y < kActiveStart + kEdgeBandTexels || y >= kActiveEnd - kEdgeBandTexels)
						v = kBtbEdgeVal;
					else
					{
						const double t = static_cast<double>(y - kActiveStart) / static_cast<double>(kActiveEnd - kActiveStart);
						v = static_cast<float>(-0.0625 + 0.046875 * t);
					}
				}
				for (int x = 0; x < w; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4u;
					btbSrc[idx + 0] = v;
					btbSrc[idx + 1] = v;
					btbSrc[idx + 2] = v;
					btbSrc[idx + 3] = 1.0f;
				}
			}

			Vpv::RendererHost::SetNlsActiveRange(hook.hook, 0.0f, 1.0f);
			const std::vector<float> btbUnclamped = RenderRgba32f(dev, hook.hook, w, h, btbSrc);

			Vpv::RendererHost::SetNlsActiveRange(hook.hook, activeLo, activeHi);
			const std::vector<float> btbClamped = RenderRgba32f(dev, hook.hook, w, h, btbSrc);

			const double edgeWindow = 3.0 / static_cast<double>(h);
			float maxUnclampedBtbBleed = 0.0f;
			float maxClampedBtbErr = 0.0f;
			float maxClampedBtbVal = -10.0f;
			size_t btbEdgePixels = 0;
			size_t btbInteriorPixels = 0;
			size_t btbInteriorMismatches = 0;

			for (int y = 0; y < h; ++y)
			{
				const double mapped = AnalyticClassicNlsMap((static_cast<double>(y) + 0.5) / static_cast<double>(h), kStretchRatio);
				const bool inTopEdge = mapped >= static_cast<double>(activeLo) && mapped < static_cast<double>(activeLo) + edgeWindow;
				const bool inBotEdge = mapped <= static_cast<double>(activeHi) && mapped > static_cast<double>(activeHi) - edgeWindow;
				const double c = mapped * static_cast<double>(h) - 0.5;
				const bool inInterior = c >= static_cast<double>(kActiveStart) + 4.0 &&
					c <= static_cast<double>(kActiveEnd - 1) - 4.0;

				for (int x = 0; x < w; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4u;
					if (inTopEdge || inBotEdge)
					{
						++btbEdgePixels;
						maxUnclampedBtbBleed = (std::max)(maxUnclampedBtbBleed, std::fabs(btbUnclamped[idx + 0] - kBtbEdgeVal));
						maxClampedBtbErr = (std::max)(maxClampedBtbErr, std::fabs(btbClamped[idx + 0] - kBtbEdgeVal));
						maxClampedBtbVal = (std::max)(maxClampedBtbVal, btbClamped[idx + 0]);
					}
					if (inInterior)
					{
						++btbInteriorPixels;
						Assert::IsTrue(btbClamped[idx + 0] < -0.005f,
							L"interior BTB pixels must remain strictly negative (< 0.0)");
						if (!FloatBitIdentical(btbClamped[idx + 0], btbUnclamped[idx + 0]))
							++btbInteriorMismatches;
					}
				}
			}

			Assert::IsTrue(btbEdgePixels >= static_cast<size_t>(w) * 2u, L"must cover BTB active edges");
			Assert::IsTrue(btbInteriorPixels >= static_cast<size_t>(w) * 100u, L"must cover BTB interior");
			Assert::IsTrue(maxUnclampedBtbBleed > 0.01f,
				L"negative control: unclamped 0.0 black bar must visibly pull -0.0625 BTB active edge toward 0");
			Assert::IsTrue(maxClampedBtbVal < -0.061f && maxClampedBtbErr <= 1e-4f,
				L"protected BTB active edge must preserve negative float value (-0.0625) without clamping or bar bleed");
			Assert::AreEqual(size_t(0), btbInteriorMismatches,
				L"BTB interior pixels must remain 0-ULP bit-identical to (0, 1) baseline");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(PartialRenderImageCropProjectsActiveRangeWithoutDoubleClamp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PartialRenderImageCropProjectsActiveRangeWithoutDoubleClamp)
		{
			ScopedLibplaceboD3d11 dev;
			Assert::IsTrue(dev.Create(), L"Could not create D3D11 libplacebo device");
			ScopedPlHook hook = ParseVpNlsHook(dev);

			// Full source raster is 64x270 with trusted active picture [28, 230).
			// renderImage.crop removes the top black bar [0, 28) while retaining 36 px of the
			// bottom subtitle bar [230, 266), yielding cropped HOOKED_size 64x238 where active
			// picture spans [0, 202) and the remaining bottom bar spans [202, 238).
			const int w = 64;
			const int srcH = kWarpedSize;
			constexpr int kCropY0 = kActiveStart;    // 28
			constexpr int kCropY1 = 266;             // retains 36 rows of bottom bar
			constexpr int kDstH = kCropY1 - kCropY0; // 238
			constexpr int kCroppedActiveEnd = kActiveEnd - kCropY0; // 202
			constexpr float kTopActiveBandVal = 0.5f; // exact FP16 dyadic 1/2
			constexpr int kSubX0 = 16;
			constexpr int kSubX1 = 48;
			constexpr int kBotSubSrcY0 = 246;        // cropped y = 218
			constexpr int kBotSubSrcY1 = 254;        // cropped y = 226

			std::vector<float> src(static_cast<size_t>(w) * static_cast<size_t>(srcH) * 4u, 0.0f);
			for (int y = 0; y < srcH; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					float v = kBarVal;
					if (y >= kActiveStart && y < kActiveStart + 12)
						v = kTopActiveBandVal;
					else if (y >= kActiveStart + 12 && y < kActiveEnd)
						v = kActiveEdgeVal;
					else if (x >= kSubX0 && x < kSubX1 && y >= kBotSubSrcY0 && y < kBotSubSrcY1)
						v = kSubtitleVal;
					const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4u;
					src[idx + 0] = v;
					src[idx + 1] = v;
					src[idx + 2] = v;
					src[idx + 3] = 1.0f;
				}
			}

			const pl_rect2df crop{ 0.0f, static_cast<float>(kCropY0), static_cast<float>(w), static_cast<float>(kCropY1) };

			SetRawFloatParam(hook.hook, "stretch_ratio", kStretchRatio);
			SetRawFloatParam(hook.hook, "warp_axis", 1.0f);
			Vpv::RendererHost::SetNlsSampling(hook.hook, true);

			// Negative control on the exact same cropped frame: unclamped (0.0, 1.0).
			Vpv::RendererHost::SetNlsActiveRange(hook.hook, 0.0f, 1.0f);
			const std::vector<float> unclamped = RenderRgba32fCropped(dev, hook.hook, w, srcH, src, crop, w, kDstH);

			// Production host projection through ComputeNlsActiveRange(..., crop) -> SetNlsActiveRange.
			float activeLo = 0.25f;
			float activeHi = 0.75f;
			Vpv::RendererHost::ComputeNlsActiveRange(
				true, 0, kActiveStart, w, kActiveEnd, w, srcH, true,
				crop.x0, crop.y0, crop.x1, crop.y1, activeLo, activeHi);
			Assert::AreEqual(0.0f, activeLo, 0.0f,
				L"cropped-away top bar must project activeLo to 0.0 (no double-clamping)");
			Assert::AreEqual(static_cast<float>(static_cast<double>(kCroppedActiveEnd) / static_cast<double>(kDstH)),
				activeHi, 1e-6f, L"remaining bottom bar must project activeHi to 202/238");

			Vpv::RendererHost::SetNlsActiveRange(hook.hook, activeLo, activeHi);
			const std::vector<float> clamped = RenderRgba32fCropped(dev, hook.hook, w, srcH, src, crop, w, kDstH);

			const double edgeWindow = 3.0 / static_cast<double>(kDstH);
			float maxUnclampedBotBleed = 0.0f;
			float maxClampedBotErr = 0.0f;
			float maxTopActiveErr = 0.0f;
			float minBotSubVal = 10.0f;
			float maxBotSubErr = 0.0f;
			float maxDarkBarAbs = 0.0f;
			size_t topBandPixels = 0;
			size_t botEdgePixels = 0;
			size_t botSubPixels = 0;
			size_t darkBarPixels = 0;
			size_t topBitMismatches = 0;

			for (int y = 0; y < kDstH; ++y)
			{
				const double mapped = AnalyticClassicNlsMap((static_cast<double>(y) + 0.5) / static_cast<double>(kDstH), kStretchRatio);
				const double posY = mapped * static_cast<double>(kDstH);
				const bool inTopBand = posY < 8.0;
				const bool inBotEdge = mapped <= static_cast<double>(activeHi) && mapped > static_cast<double>(activeHi) - edgeWindow;
				const bool inDarkBar = posY >= 206.0 && posY <= 214.0;
				const bool inBotSub = posY >= 220.0 && posY <= 224.0;

				for (int x = 0; x < w; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4u;
					const float uR = unclamped[idx + 0];
					const float cR = clamped[idx + 0];

					if (inTopBand)
					{
						++topBandPixels;
						maxTopActiveErr = (std::max)(maxTopActiveErr, std::fabs(cR - kTopActiveBandVal));
						if (!FloatBitIdentical(cR, uR))
							++topBitMismatches;
					}
					if (inBotEdge)
					{
						++botEdgePixels;
						maxUnclampedBotBleed = (std::max)(maxUnclampedBotBleed, std::fabs(uR - kActiveEdgeVal));
						maxClampedBotErr = (std::max)(maxClampedBotErr, std::fabs(cR - kActiveEdgeVal));
					}
					if (inDarkBar)
					{
						++darkBarPixels;
						maxDarkBarAbs = (std::max)(maxDarkBarAbs, std::fabs(cR));
					}
					if (inBotSub && x >= kSubX0 + 4 && x < kSubX1 - 4)
					{
						++botSubPixels;
						minBotSubVal = (std::min)(minBotSubVal, cR);
						maxBotSubErr = (std::max)(maxBotSubErr, std::fabs(cR - kSubtitleVal));
					}
				}
			}

			Assert::IsTrue(topBandPixels >= static_cast<size_t>(w) * 4u, L"must sample top active edge of cropped frame");
			Assert::IsTrue(botEdgePixels >= static_cast<size_t>(w), L"must sample bottom active edge of cropped frame");
			Assert::IsTrue(darkBarPixels > 200u, L"must sample remaining dark bottom bar");
			Assert::IsTrue(botSubPixels > 40u, L"must sample remaining bottom-bar subtitle");

			// Top edge has zero double-clamping and matches (0, 1) 0-ULP identically at 0.5f.
			Assert::IsTrue(maxTopActiveErr <= 1e-4f,
				L"cropped top active band must stay exact 0.5 without double-clamping or top-bar bleed");
			Assert::AreEqual(size_t(0), topBitMismatches,
				L"cropped top active band must be 0-ULP bit-identical to (0, 1) baseline");

			// Bottom active edge eliminates bleed from remaining bottom bar while unclamped bleeds > 0.10.
			Assert::IsTrue(maxUnclampedBotBleed > 0.10f,
				L"negative control: unclamped cropped frame must visibly bleed remaining bottom bar");
			Assert::IsTrue(maxClampedBotErr <= 1e-4f,
				L"projected activeHi must eliminate remaining bottom-bar bleed on cropped frame (err <= 1e-4)");

			// Remaining bottom bar and bottom-bar subtitle stay intact.
			Assert::IsTrue(maxDarkBarAbs <= 1e-4f,
				L"remaining dark bottom bar must stay ~0.0, not smeared to 0.75");
			Assert::IsTrue(minBotSubVal > 0.93f && maxBotSubErr <= 1e-4f,
				L"remaining bottom-bar subtitle must remain crisp at 0.9375");
		}

		// F-15 (T-05): Bilinear sampling mode (sampling = 0.0) in shaders/vp_NLS.glsl must also
		// clamp HOOKED_tex fetches to active_lo/active_hi so bars never bleed into active borders.
		BEGIN_TEST_METHOD_ATTRIBUTE(BilinearSamplingEliminatesBarBleedOnVpNls)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BilinearSamplingEliminatesBarBleedOnVpNls)
		{
			ScopedLibplaceboD3d11 dev;
			Assert::IsTrue(dev.Create(), L"Failed to create D3D11/libplacebo WARP test device");
			ScopedPlHook hook = ParseVpNlsHook(dev);

			for (const bool verticalWarp : { false, true })
			{
				const int w = verticalWarp ? kCrossSize : kWarpedSize;
				const int h = verticalWarp ? kWarpedSize : kCrossSize;
				const std::vector<float> src = BuildBarredPicture(w, h, verticalWarp);

				SetRawFloatParam(hook.hook, "stretch_ratio", kStretchRatio);
				SetRawFloatParam(hook.hook, "warp_axis", verticalWarp ? 1.0f : 0.0f);
				Vpv::RendererHost::SetNlsSampling(hook.hook, false); // bilinear (sampling = 0.0)

				Vpv::RendererHost::SetNlsActiveRange(hook.hook, 0.0f, 1.0f);
				const std::vector<float> unclamped = RenderRgba32f(dev, hook.hook, w, h, src);

				float activeLo = 0.0f;
				float activeHi = 1.0f;
				Vpv::RendererHost::ComputeNlsActiveRange(
					true,
					verticalWarp ? 0 : kActiveStart,
					verticalWarp ? kActiveStart : 0,
					verticalWarp ? w : kActiveEnd,
					verticalWarp ? kActiveEnd : h,
					w, h, verticalWarp, activeLo, activeHi);
				Vpv::RendererHost::SetNlsActiveRange(hook.hook, activeLo, activeHi);
				const std::vector<float> clamped = RenderRgba32f(dev, hook.hook, w, h, src);

				const double edgeWindow = 2.0 / static_cast<double>(kWarpedSize);
				float maxUnclampedBleed = 0.0f;
				float maxClampedEdgeErr = 0.0f;
				float maxDarkBarAbs = 0.0f;
				size_t edgePixels = 0;
				size_t barPixels = 0;

				for (int y = 0; y < h; ++y)
				{
					for (int x = 0; x < w; ++x)
					{
						const int warpedCoord = verticalWarp ? y : x;
						const double mapped = AnalyticClassicNlsMap(
							(static_cast<double>(warpedCoord) + 0.5) / static_cast<double>(kWarpedSize),
							kStretchRatio);
						const bool inEdge =
							(mapped >= static_cast<double>(activeLo) && mapped < static_cast<double>(activeLo) + edgeWindow) ||
							(mapped <= static_cast<double>(activeHi) && mapped > static_cast<double>(activeHi) - edgeWindow);
						const bool inBar =
							mapped < static_cast<double>(activeLo) - edgeWindow ||
							mapped > static_cast<double>(activeHi) + edgeWindow;

						const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4u;
						if (inEdge)
						{
							++edgePixels;
							maxUnclampedBleed = (std::max)(maxUnclampedBleed, std::fabs(unclamped[idx + 0] - kActiveEdgeVal));
							maxClampedEdgeErr = (std::max)(maxClampedEdgeErr, std::fabs(clamped[idx + 0] - kActiveEdgeVal));
						}
						else if (inBar)
						{
							++barPixels;
							maxDarkBarAbs = (std::max)(maxDarkBarAbs, std::fabs(clamped[idx + 0]));
						}
					}
				}

				Assert::IsTrue(edgePixels > 50u, L"must sample active edge pixels in bilinear mode");
				Assert::IsTrue(barPixels > 500u, L"must sample bar pixels in bilinear mode");
				Assert::IsTrue(maxUnclampedBleed > 0.05f,
					L"negative control: unclamped bilinear vp_NLS must visibly bleed bar into active edge");
				Assert::IsTrue(maxClampedEdgeErr <= 1e-4f,
					L"clamped bilinear vp_NLS must eliminate bar bleed (err <= 1e-4)");
				Assert::IsTrue(maxDarkBarAbs <= 1e-4f,
					L"clamped bilinear vp_NLS must keep dark bars at 0.0");
			}
		}

		// F-15 (T-05): 2-axis shaders/vp_NLSPlus.glsl (axis_balance = 0.25) must clamp cross-axis
		// bars via active_lo_cross/active_hi_cross in both Catmull-Rom and bilinear modes.
		BEGIN_TEST_METHOD_ATTRIBUTE(VpNlsPlusTwoAxisClampsCrossAxisBarsInCatmullRomAndBilinear)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VpNlsPlusTwoAxisClampsCrossAxisBarsInCatmullRomAndBilinear)
		{
			ScopedLibplaceboD3d11 dev;
			Assert::IsTrue(dev.Create(), L"Failed to create D3D11/libplacebo WARP test device");
			ScopedPlHook hook = ParseVpNlsPlusHook(dev, "0.25");

			const int w = kWarpedSize;
			const int h = kWarpedSize;
			std::vector<float> src(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0.0f);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					const bool inside = (x >= kActiveStart && x < kActiveEnd && y >= kActiveStart && y < kActiveEnd);
					const float v = inside ? kActiveEdgeVal : kBarVal;
					const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4u;
					src[idx + 0] = v;
					src[idx + 1] = v;
					src[idx + 2] = v;
					src[idx + 3] = 1.0f;
				}
			}

			SetRawFloatParam(hook.hook, "stretch_ratio", kStretchRatio);
			SetRawFloatParam(hook.hook, "warp_axis", 1.0f); // primary Y, cross X

			float activeLo = 0.0f, activeHi = 1.0f;
			float activeLoCross = 0.0f, activeHiCross = 1.0f;
			Vpv::RendererHost::ComputeNlsActiveRange(
				true, kActiveStart, kActiveStart, kActiveEnd, kActiveEnd, w, h, true, activeLo, activeHi);
			Vpv::RendererHost::ComputeNlsActiveRange(
				true, kActiveStart, kActiveStart, kActiveEnd, kActiveEnd, w, h, false, activeLoCross, activeHiCross);

			for (const bool catmull : { true, false })
			{
				Vpv::RendererHost::SetNlsSampling(hook.hook, catmull);

				// Negative control: primary Y clamped, cross X unclamped (0.0, 1.0).
				Vpv::RendererHost::SetNlsActiveRange(hook.hook, activeLo, activeHi, 0.0f, 1.0f);
				Assert::AreEqual(0.0f, GetRawFloatParam(hook.hook, "active_lo_cross"), 1e-6f);
				Assert::AreEqual(1.0f, GetRawFloatParam(hook.hook, "active_hi_cross"), 1e-6f);
				const std::vector<float> crossUnclamped = RenderRgba32f(dev, hook.hook, w, h, src);

				// Full 2-axis clamp via 4-arg SetNlsActiveRange.
				Vpv::RendererHost::SetNlsActiveRange(hook.hook, activeLo, activeHi, activeLoCross, activeHiCross);
				Assert::AreEqual(activeLoCross, GetRawFloatParam(hook.hook, "active_lo_cross"), 1e-6f);
				Assert::AreEqual(activeHiCross, GetRawFloatParam(hook.hook, "active_hi_cross"), 1e-6f);
				const std::vector<float> clamped = RenderRgba32f(dev, hook.hook, w, h, src);

				float maxCrossUnclampedBleed = 0.0f;
				float maxClampedBinaryErr = 0.0f;
				size_t activePixels = 0;
				size_t barPixels = 0;

				for (int y = 0; y < h; ++y)
				{
					for (int x = 0; x < w; ++x)
					{
						const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4u;
						const float cR = clamped[idx + 0];
						const float errActive = std::fabs(cR - kActiveEdgeVal);
						const float errBar = std::fabs(cR - kBarVal);
						maxClampedBinaryErr = (std::max)(maxClampedBinaryErr, (std::min)(errActive, errBar));
						if (errActive < errBar)
							++activePixels;
						else
							++barPixels;

						// Middle vertical band (far from top/bottom bars) isolates cross-axis X bleed.
						if (y >= 100 && y <= 170)
						{
							const float uR = crossUnclamped[idx + 0];
							const float uErr = (std::min)(std::fabs(uR - kActiveEdgeVal), std::fabs(uR - kBarVal));
							maxCrossUnclampedBleed = (std::max)(maxCrossUnclampedBleed, uErr);
						}
					}
				}

				Assert::IsTrue(activePixels > 20000u && barPixels > 20000u,
					L"both active picture and dark bars must be non-vacuously populated");
				Assert::IsTrue(maxCrossUnclampedBleed > 0.05f,
					L"negative control: unclamped cross-axis vp_NLSPlus must visibly bleed side bars");
				Assert::IsTrue(maxClampedBinaryErr <= 1e-4f,
					L"4-arg SetNlsActiveRange on vp_NLSPlus must eliminate primary and cross-axis bar bleed (err <= 1e-4)");
			}
		}
	};
}
