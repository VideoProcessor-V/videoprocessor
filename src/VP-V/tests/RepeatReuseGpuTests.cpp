// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// WP-24 captured-repeat render reuse: compiled GpuWarp byte-identity, non-vacuity,
// perturbed-cache negative control, and null-cache refusal tests.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/modules/motion/consumers/RenderedWarp.h>
#include <VP-V/modules/output/presentation/RepeatReuseAdapter.h>
#include <VP-V/modules/output/presentation/RepeatReuseGlue.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		struct TexGuard
		{
			pl_gpu g = nullptr;
			pl_tex t = nullptr;
			TexGuard() = default;
			TexGuard(pl_gpu gpu, pl_tex tex) : g(gpu), t(tex) {}
			~TexGuard()
			{
				if (g && t)
					pl_tex_destroy(g, &t);
			}
			TexGuard(const TexGuard&) = delete;
			TexGuard& operator=(const TexGuard&) = delete;
			void Reset(pl_gpu gpu, pl_tex tex)
			{
				if (g && t)
					pl_tex_destroy(g, &t);
				g = gpu;
				t = tex;
			}
		};

		struct RendererGuard
		{
			pl_renderer r = nullptr;
			explicit RendererGuard(pl_renderer renderer = nullptr) : r(renderer) {}
			~RendererGuard()
			{
				if (r)
					pl_renderer_destroy(&r);
			}
			RendererGuard(const RendererGuard&) = delete;
			RendererGuard& operator=(const RendererGuard&) = delete;
		};

		struct LutGuard
		{
			pl_custom_lut* lut = nullptr;
			~LutGuard()
			{
				if (lut)
					pl_lut_free(&lut);
			}
			LutGuard(const LutGuard&) = delete;
			LutGuard& operator=(const LutGuard&) = delete;
			LutGuard() = default;
		};

		struct CacheGuard
		{
			DejudderRendered::Cache cache;
			~CacheGuard() { cache.Release(); }
			CacheGuard() = default;
			CacheGuard(const CacheGuard&) = delete;
			CacheGuard& operator=(const CacheGuard&) = delete;
		};

		struct AdapterGuard
		{
			VpRepeatReuse::Adapter adapter;
			~AdapterGuard() { adapter.Release(); }
			AdapterGuard() = default;
			AdapterGuard(const AdapterGuard&) = delete;
			AdapterGuard& operator=(const AdapterGuard&) = delete;
		};

		struct RepeatCase
		{
			const char* name;
			int targetW;
			int targetH;
			bool hdrSource;
			bool lut;
			bool fractionalCrop;
			bool overlay;
			bool sigmaDelta;
			bool fbo32;
		};

		const char* const kSwapRgCube =
			"TITLE \"VP repeat reuse 3D LUT\"\n"
			"LUT_3D_SIZE 2\n"
			"0.0 0.0 0.0\n"
			"0.0 1.0 0.0\n"
			"1.0 0.0 0.0\n"
			"1.0 1.0 0.0\n"
			"0.0 0.0 1.0\n"
			"0.0 1.0 1.0\n"
			"1.0 0.0 1.0\n"
			"1.0 1.0 1.0\n";

		pl_fmt FindRgb10A2TargetFmt(pl_gpu gpu)
		{
			const auto caps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_BLITTABLE | PL_FMT_CAP_HOST_READABLE);
			for (int i = 0; i < gpu->num_formats; ++i)
			{
				pl_fmt f = gpu->formats[i];
				if (f->type == PL_FMT_UNORM && f->num_components == 4 && f->component_depth[0] == 10 &&
					f->texel_size == 4 && (f->caps & caps) == caps && f->host_bits[0] == 10)
					return f;
			}
			return nullptr;
		}

		pl_frame MakeP010Frame(pl_gpu gpu, int w, int h, bool hdr, int phaseOffset,
			TexGuard& yGuard, TexGuard& uvGuard)
		{
			const auto caps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR);
			pl_fmt yFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 16, 16, caps);
			pl_fmt uvFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 2, 16, 16, caps);
			Assert::IsNotNull(yFmt, L"No linear-sampleable R16 UNORM format");
			Assert::IsNotNull(uvFmt, L"No linear-sampleable RG16 UNORM format");

			std::vector<uint16_t> yData(static_cast<size_t>(w) * h);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					const double fx = static_cast<double>(x + phaseOffset * 5) / static_cast<double>(w);
					const double fy = static_cast<double>(y + phaseOffset * 3) / static_cast<double>(h);
					const double wave = 0.5 + 0.35 * std::sin(fx * 9.0 + 0.4) * std::cos(fy * 7.0 + 0.2) +
						0.12 * std::sin((fx + fy) * 19.0);
					const double clamped = (std::min)(1.0, (std::max)(0.0, wave));
					const uint16_t code10 = static_cast<uint16_t>(96 + std::lround(clamped * 800.0));
					yData[static_cast<size_t>(y) * w + x] = static_cast<uint16_t>(code10 << 6);
				}
			}

			const int cw = w / 2;
			const int ch = h / 2;
			std::vector<uint16_t> uvData(static_cast<size_t>(cw) * ch * 2);
			for (int y = 0; y < ch; ++y)
			{
				for (int x = 0; x < cw; ++x)
				{
					const double fx = static_cast<double>(x + phaseOffset * 3) / static_cast<double>(cw);
					const double fy = static_cast<double>(y + phaseOffset * 2) / static_cast<double>(ch);
					const uint16_t cb10 = static_cast<uint16_t>(512 + std::lround(190.0 * std::sin(fx * 6.0 + fy * 4.0)));
					const uint16_t cr10 = static_cast<uint16_t>(512 + std::lround(190.0 * std::cos(fx * 5.0 - fy * 6.0)));
					const size_t idx = (static_cast<size_t>(y) * cw + x) * 2;
					uvData[idx + 0] = static_cast<uint16_t>(cb10 << 6);
					uvData[idx + 1] = static_cast<uint16_t>(cr10 << 6);
				}
			}

			pl_tex_params yp{};
			yp.w = w;
			yp.h = h;
			yp.format = yFmt;
			yp.sampleable = true;
			yp.initial_data = yData.data();
			yGuard.Reset(gpu, pl_tex_create(gpu, &yp));
			Assert::IsNotNull(yGuard.t, L"Failed to create P010 Y texture");

			pl_tex_params uvp{};
			uvp.w = cw;
			uvp.h = ch;
			uvp.format = uvFmt;
			uvp.sampleable = true;
			uvp.initial_data = uvData.data();
			uvGuard.Reset(gpu, pl_tex_create(gpu, &uvp));
			Assert::IsNotNull(uvGuard.t, L"Failed to create P010 UV texture");

			pl_frame f{};
			f.num_planes = 2;
			f.planes[0].texture = yGuard.t;
			f.planes[0].components = 1;
			f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			f.planes[1].texture = uvGuard.t;
			f.planes[1].components = 2;
			f.planes[1].component_mapping[0] = PL_CHANNEL_CB;
			f.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			f.repr = hdr ? pl_color_repr_uhdtv : pl_color_repr_hdtv;
			f.repr.levels = PL_COLOR_LEVELS_LIMITED;
			f.repr.bits.sample_depth = 16;
			f.repr.bits.color_depth = 10;
			f.repr.bits.bit_shift = 6;
			f.color = hdr ? pl_color_space_hdr10 : pl_color_space_bt709;
			f.crop = { 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) };
			return f;
		}

		pl_frame MakeTarget(pl_gpu gpu, int w, int h, pl_custom_lut* lut, TexGuard& texGuard)
		{
			pl_fmt fmt = FindRgb10A2TargetFmt(gpu);
			Assert::IsNotNull(fmt, L"No host-readable RGB10A2 target format");
			pl_tex_params tp{};
			tp.w = w;
			tp.h = h;
			tp.format = fmt;
			tp.renderable = true;
			tp.blit_dst = true;
			tp.host_readable = true;
			texGuard.Reset(gpu, pl_tex_create(gpu, &tp));
			Assert::IsNotNull(texGuard.t, L"Failed to create target texture");

			pl_frame f{};
			f.num_planes = 1;
			f.planes[0].texture = texGuard.t;
			f.planes[0].components = 3;
			f.planes[0].component_mapping[0] = PL_CHANNEL_R;
			f.planes[0].component_mapping[1] = PL_CHANNEL_G;
			f.planes[0].component_mapping[2] = PL_CHANNEL_B;
			f.repr = pl_color_repr_rgb;
			f.repr.levels = PL_COLOR_LEVELS_FULL;
			f.repr.bits.sample_depth = 10;
			f.repr.bits.color_depth = 10;
			f.repr.bits.bit_shift = 0;
			f.color = pl_color_space_bt709;
			f.crop = { 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) };
			if (lut)
			{
				f.lut = lut;
				f.lut_type = PL_LUT_NORMALIZED;
			}
			return f;
		}

		void MakeOverlayTexture(pl_gpu gpu, int w, int h, TexGuard& texGuard)
		{
			const auto caps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR);
			pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8, caps);
			Assert::IsNotNull(fmt, L"No RGBA8 overlay format");
			std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					const size_t i = (static_cast<size_t>(y) * w + x) * 4;
					rgba[i + 0] = static_cast<uint8_t>((x * 255) / (std::max)(1, w - 1));
					rgba[i + 1] = static_cast<uint8_t>((y * 255) / (std::max)(1, h - 1));
					rgba[i + 2] = static_cast<uint8_t>(((x + y) * 127) / (std::max)(1, w + h - 2));
					rgba[i + 3] = 200;
				}
			}
			pl_tex_params tp{};
			tp.w = w;
			tp.h = h;
			tp.format = fmt;
			tp.sampleable = true;
			tp.initial_data = rgba.data();
			texGuard.Reset(gpu, pl_tex_create(gpu, &tp));
			Assert::IsNotNull(texGuard.t, L"Failed to create overlay texture");
		}

		std::vector<uint8_t> DownloadTarget(pl_gpu gpu, pl_tex tex)
		{
			pl_gpu_finish(gpu);
			const size_t bytes = static_cast<size_t>(tex->params.w) * tex->params.h * tex->params.format->texel_size;
			std::vector<uint8_t> out(bytes, 0);
			pl_tex_transfer_params dl{};
			dl.tex = tex;
			dl.ptr = out.data();
			Assert::IsTrue(pl_tex_download(gpu, &dl), L"pl_tex_download failed");
			return out;
		}

		void SetHookFloatParam(const pl_hook* hook, const char* name, float value)
		{
			Assert::IsNotNull(hook, L"SetHookFloatParam called with null hook");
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
			Assert::IsTrue(found,
				(L"Hook float parameter not found: " + ExtendedRangeGpuProbe::ToWide(name ? name : "<null>")).c_str());
		}

		void BuildSigmaDeltaChain(int srcW, int srcH, int targetW, int targetH,
			CustomHookChain::Chain& chain, std::vector<const pl_hook*>& hooks)
		{
			ConfiguredShaderRule sigma;
			sigma.name = "sigma_delta";
			sigma.filename = "Temporal sigma-delta.glsl";
			sigma.stageOrder = 90;
			sigma.parameters = {
				{ "enabled", "1" },
				{ "levels_full", "1" },
				{ "swapchain_bits", "10" },
				{ "noise_amplitude", "0.15" },
				{ "motion_threshold", "1" },
				{ "motion_compensation", "0" },
				{ "instance_tag", "1" },
				{ "static_refresh", "0" }
			};
			chain.Configure({ sigma });
			CustomHookChain::TemplateValues values;
			values.sourceWidth = srcW;
			values.sourceHeight = srcH;
			values.outputWidth = targetW;
			values.outputHeight = targetH;
			values.refreshHz = 60.0;
			values.sourceFps = 24.0;
			chain.Ensure(values);
			hooks.clear();
			chain.Collect(false, hooks);
			Assert::AreEqual(size_t{ 1 }, hooks.size(), L"libplacebo rejected sigma-delta hook");
		}
	}

	TEST_CLASS(RepeatReuseGpuTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(ReusedRepeatIsByteIdenticalAcrossAllSevenModes)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ReusedRepeatIsByteIdenticalAcrossAllSevenModes)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu g = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);

			const bool hw = ExtendedRangeGpuProbe::OnHardwareGpu();
			const int srcW = hw ? 3840 : 384;
			const int srcH = hw ? 2160 : 216;
			const int w1610 = hw ? 2560 : 256;
			const int h1610 = hw ? 1600 : 160;
			const int w169 = hw ? 3840 : 384;
			const int h169 = hw ? 2160 : 216;

			const RepeatCase cases[] = {
				{ "sdr 16:10",        w1610, h1610, false, false, false, false, false, true  },
				{ "hdr->sdr 16:10",   w1610, h1610, true,  false, false, false, false, true  },
				{ "lut",              w1610, h1610, false, true,  false, false, false, true  },
				{ "fractional crop",  w1610, h1610, false, false, true,  false, false, true  },
				{ "overlay",          w1610, h1610, false, false, false, true,  false, true  },
				{ "sigma-delta",      w1610, h1610, false, false, false, false, true,  true  },
				{ "fp16 fbo",         w169,  h169,  true,  false, true,  false, true,  false },
			};

			const float black[3] = { 0.0f, 0.0f, 0.0f };

			// SW-OUTPUT S05 N14: the lane and the number of DISTINCT modes this run really exercises. The "fp16 fbo" row
			// only differs as a mode through output_fbo_float32 (c.fbo32 = false), which is applied only where libplacebo
			// declares PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32; on a lane without it that row re-runs modes already covered
			// (hdr source, fractional crop, sigma-delta) at another size, so the run covers 6 modes, not 7.
			{
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
				const bool fboModeHonoured = true;
#else
				const bool fboModeHonoured = false;
#endif
				bool hdr = false, lut = false, crop = false, overlay = false, sigma = false, fp16 = false;
				for (const RepeatCase& c : cases)
				{
					hdr = hdr || c.hdrSource;
					lut = lut || c.lut;
					crop = crop || c.fractionalCrop;
					overlay = overlay || c.overlay;
					sigma = sigma || c.sigmaDelta;
					fp16 = fp16 || (fboModeHonoured && !c.fbo32);
				}
				// The plain SDR row is mode 1; each feature exercised by at least one row adds one.
				const int modes = 1 + int(hdr) + int(lut) + int(crop) + int(overlay) + int(sigma) + int(fp16);
				const std::string lane = std::string("RepeatReuseGpuTests lane: libplacebo API ") + std::to_string(PL_API_VER) +
					(hw ? ", hardware GPU" : ", WARP") + ", output_fbo_float32 " + (fboModeHonoured ? "honoured" : "NOT available") +
					"; distinct modes exercised: " + std::to_string(modes) + " of 7\n";
				Logger::WriteMessage(lane.c_str());
				Assert::AreEqual(fboModeHonoured ? 7 : 6, modes, ExtendedRangeGpuProbe::ToWide("mode count: " + lane).c_str());
			}

			for (const RepeatCase& c : cases)
			{
				const std::wstring wname = ExtendedRangeGpuProbe::ToWide(c.name);
				TexGuard srcY, srcUV, targetFullTex, targetReuseTex, overlayTex;
				LutGuard lutGuard;
				TemporaryFile lutFile;
				if (c.lut)
				{
					lutFile.Write(kSwapRgCube);
					LibplaceboDisplayLut::LoadResult loaded = LibplaceboDisplayLut::Load(fixture.Log(), lutFile.Path());
					Assert::IsTrue(loaded.status == LibplaceboDisplayLut::Status::ACTIVE && loaded.lut != nullptr,
						(L"Failed to load 3D LUT for " + wname).c_str());
					lutGuard.lut = loaded.lut;
				}

				pl_frame source = MakeP010Frame(g, srcW, srcH, c.hdrSource, 0, srcY, srcUV);
				pl_frame targetFull = MakeTarget(g, c.targetW, c.targetH, lutGuard.lut, targetFullTex);
				pl_frame targetReuse = MakeTarget(g, c.targetW, c.targetH, lutGuard.lut, targetReuseTex);

				pl_overlay_part ovPart{};
				pl_overlay ov{};
				if (c.overlay)
				{
					const int ovW = hw ? 300 : 32;
					const int ovH = hw ? 60 : 16;
					MakeOverlayTexture(g, ovW, ovH, overlayTex);
					ovPart.src = { 0.0f, 0.0f, static_cast<float>(ovW), static_cast<float>(ovH) };
					const float ox = hw ? 100.0f : 16.0f;
					const float oy = hw ? 1400.0f : 120.0f;
					ovPart.dst = { ox, oy, ox + static_cast<float>(ovW), oy + static_cast<float>(ovH) };
					ov.tex = overlayTex.t;
					ov.mode = PL_OVERLAY_NORMAL;
					ov.coords = PL_OVERLAY_COORDS_DST_FRAME;
					ov.repr = pl_color_repr_rgb;
					ov.repr.alpha = PL_ALPHA_INDEPENDENT;
					ov.color = pl_color_space_bt709;
					ov.parts = &ovPart;
					ov.num_parts = 1;
					targetFull.overlays = targetReuse.overlays = &ov;
					targetFull.num_overlays = targetReuse.num_overlays = 1;
				}

				if (c.fractionalCrop)
				{
					const float mx = hw ? 10.4f : 4.4f;
					const float my = hw ? 6.6f : 3.6f;
					targetFull.crop = { mx, my, c.targetW - (mx - 0.7f), c.targetH - (my - 1.4f) };
					targetReuse.crop = targetFull.crop;
				}

				CustomHookChain::Loader chainLoader{
					[](const std::string& file, std::string& outSource, std::string& reason) {
						outSource = LoadBundledShader(file.c_str());
						reason = "bundled shader not found";
						return !outSource.empty();
					},
					[g](const std::string& src) -> const pl_hook* {
						return pl_mpv_user_shader_parse(g, src.data(), src.size());
					},
					[](const pl_hook*& hook) { pl_mpv_user_shader_destroy(&hook); }
				};

				CustomHookChain::Chain chainFull(chainLoader);
				CustomHookChain::Chain chainReuse(chainLoader);
				std::vector<const pl_hook*> hooksFull, hooksReuse;
				if (c.sigmaDelta)
				{
					BuildSigmaDeltaChain(srcW, srcH, c.targetW, c.targetH, chainFull, hooksFull);
					BuildSigmaDeltaChain(srcW, srcH, c.targetW, c.targetH, chainReuse, hooksReuse);
				}

				pl_render_params params = pl_render_default_params;
				params.peak_detect_params = nullptr;
				if (c.sigmaDelta)
				{
					params.dither_params = nullptr;
					params.error_diffusion = nullptr;
				}
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
				params.output_fbo_float32 = c.fbo32;
#endif

				// Share one pl_renderer across refresh 1, refresh 2 full, and refresh 2 DrawFromCache (matching real VP-V)
				// so libplacebo's PL_DITHER_BLUE_NOISE uses the same 64x64 blue-noise LUT on both paths.
				RendererGuard r(pl_renderer_create(fixture.Log(), g));
				Assert::IsNotNull(r.r, L"Failed to create renderer");

				CacheGuard cacheGuard;
				cacheGuard.cache.Arm(1);
				std::vector<const pl_hook*> firstHooksFull = hooksFull;
				firstHooksFull.push_back(cacheGuard.cache.Hook());
				pl_render_params p1Full = params;
				p1Full.hooks = firstHooksFull.data();
				p1Full.num_hooks = static_cast<int>(firstHooksFull.size());

				pl_frame_clear(g, &targetFull, black);
				Assert::IsTrue(pl_render_image(r.r, &source, &targetFull, &p1Full),
					(L"R1 first present failed: " + wname).c_str());
				Assert::IsNotNull(cacheGuard.cache.Texture(1),
					(L"R1 cache not captured: " + wname).c_str());
				Assert::AreEqual(1ull, cacheGuard.cache.Copies(),
					(L"R1 first present must record exactly 1 cache copy: " + wname).c_str());

				// Refresh 2 (a): full re-render on r with the cache hook disarmed (returns PL_HOOK_SIG_NONE:
				// zero re-caching, full re-render from P010, identical PRE_OUTPUT FBO boundary as refresh 1).
				cacheGuard.cache.Disarm();
				if (c.sigmaDelta)
					SetHookFloatParam(hooksFull[0], "static_refresh", 1.0f);
				std::vector<const pl_hook*> p2FullHooks = hooksFull;
				p2FullHooks.push_back(cacheGuard.cache.Hook());
				pl_render_params p2Full = params;
				p2Full.hooks = p2FullHooks.data();
				p2Full.num_hooks = static_cast<int>(p2FullHooks.size());
				pl_frame_clear(g, &targetFull, black);
				Assert::IsTrue(pl_render_image(r.r, &source, &targetFull, &p2Full),
					(L"R1 full re-render failed: " + wname).c_str());
				Assert::AreEqual(1ull, cacheGuard.cache.Copies(),
					(L"Disarmed refresh 2 full re-render must not re-cache: " + wname).c_str());

				// Refresh 1 for sigma-delta reuse hook (phase-aligns hooksReuse[0] state identically to hooksFull[0],
				// using the same disarmed PRE_OUTPUT hook boundary so sigma-delta state matches refresh 1 bit-for-bit).
				if (c.sigmaDelta)
				{
					std::vector<const pl_hook*> p1ReuseHooks = hooksReuse;
					p1ReuseHooks.push_back(cacheGuard.cache.Hook());
					pl_render_params p1Reuse = params;
					p1Reuse.hooks = p1ReuseHooks.data();
					p1Reuse.num_hooks = static_cast<int>(p1ReuseHooks.size());
					pl_frame_clear(g, &targetReuse, black);
					Assert::IsTrue(pl_render_image(r.r, &source, &targetReuse, &p1Reuse),
						(L"R1 phase-aligning render failed: " + wname).c_str());
					Assert::AreEqual(1ull, cacheGuard.cache.Copies(),
						(L"Disarmed phase-aligning render must not re-cache: " + wname).c_str());
				}

				// Refresh 2 (b): repeat reuse draw on the same renderer r from captured PRE_OUTPUT cache.
				if (c.sigmaDelta)
					SetHookFloatParam(hooksReuse[0], "static_refresh", 1.0f);
				const DejudderRendered::Rects rounded = DejudderRendered::Rounded(
					source.crop, targetReuse.crop,
					static_cast<float>(c.targetW), static_cast<float>(c.targetH));
				AdapterGuard adapterGuard;
				adapterGuard.adapter.Init(g);
				pl_frame_clear(g, &targetReuse, black);
				Assert::IsTrue(adapterGuard.adapter.DrawFromCache(
					r.r, cacheGuard.cache.Texture(1), cacheGuard.cache.Repr(), cacheGuard.cache.Color(),
					rounded.target, params, hooksReuse, {}, nullptr, targetReuse),
					(L"R1 reuse draw failed: " + wname).c_str());

				const std::vector<uint8_t> a = DownloadTarget(g, targetFullTex.t);
				const std::vector<uint8_t> b = DownloadTarget(g, targetReuseTex.t);
				Assert::AreEqual(a.size(), b.size(), (L"Target byte sizes differ: " + wname).c_str());
				Assert::IsTrue(!a.empty() && (a.size() % sizeof(uint32_t)) == 0,
					(L"Downloaded RGB10A2 buffer is empty or misaligned: " + wname).c_str());

				size_t differing = 0;
				for (size_t i = 0; i < a.size(); ++i)
					if (a[i] != b[i]) ++differing;

				// Unpack 10-bit RGB10A2 pixels for honest non-triviality (a solid white 0x3FFFFFFF frame
				// has minByte != maxByte on raw bytes, so check unpacked R/G/B ranges and distinct pixel count).
				const size_t pixelCount = a.size() / sizeof(uint32_t);
				std::vector<uint32_t> pixels(pixelCount);
				std::memcpy(pixels.data(), a.data(), a.size());
				uint32_t minR = 1023u, maxR = 0u, minG = 1023u, maxG = 0u, minB = 1023u, maxB = 0u;
				for (uint32_t px : pixels)
				{
					const uint32_t rv = px & 0x3FFu;
					const uint32_t gv = (px >> 10) & 0x3FFu;
					const uint32_t bv = (px >> 20) & 0x3FFu;
					if (rv < minR) minR = rv;
					if (rv > maxR) maxR = rv;
					if (gv < minG) minG = gv;
					if (gv > maxG) maxG = gv;
					if (bv < minB) minB = bv;
					if (bv > maxB) maxB = bv;
				}
				std::sort(pixels.begin(), pixels.end());
				const size_t distinctPixels = static_cast<size_t>(std::unique(pixels.begin(), pixels.end()) - pixels.begin());
				Assert::IsTrue(minR < maxR && minG < maxG && minB < maxB && distinctPixels > 100,
					(L"Non-triviality failed (clipped/flat RGB10A2 buffer): " + wname).c_str());
				Assert::AreEqual(size_t{ 0 }, differing,
					(L"R1 reuse differs from full re-render: " + wname + L" (" + std::to_wstring(differing) + L" bytes)").c_str());

				// Same-input negative control (Rule 3): draw from a cache captured on a phase-shifted
				// source frame (phaseOffset = 17) into the exact same pipeline and target -> must differ.
				TexGuard negSrcY, negSrcUV, negScratchTex;
				pl_frame negSource = MakeP010Frame(g, srcW, srcH, c.hdrSource, 17, negSrcY, negSrcUV);
				pl_frame negScratch = MakeTarget(g, c.targetW, c.targetH, lutGuard.lut, negScratchTex);
				negScratch.crop = targetFull.crop;
				CacheGuard negCacheGuard;
				negCacheGuard.cache.Arm(2);
				const pl_hook* negHookArr[1] = { negCacheGuard.cache.Hook() };
				pl_render_params pNegCap = params;
				pNegCap.hooks = negHookArr;
				pNegCap.num_hooks = 1;
				pl_frame_clear(g, &negScratch, black);
				Assert::IsTrue(pl_render_image(r.r, &negSource, &negScratch, &pNegCap),
					(L"Negative-control cache capture failed: " + wname).c_str());
				Assert::IsNotNull(negCacheGuard.cache.Texture(2),
					(L"Negative-control cache not captured: " + wname).c_str());

				pl_frame_clear(g, &targetReuse, black);
				Assert::IsTrue(adapterGuard.adapter.DrawFromCache(
					r.r, negCacheGuard.cache.Texture(2), negCacheGuard.cache.Repr(), negCacheGuard.cache.Color(),
					rounded.target, params, hooksReuse, {}, nullptr, targetReuse),
					(L"Negative-control reuse draw failed: " + wname).c_str());
				const std::vector<uint8_t> negBytes = DownloadTarget(g, targetReuseTex.t);
				Assert::AreEqual(a.size(), negBytes.size());
				size_t differingNeg = 0;
				for (size_t i = 0; i < a.size(); ++i)
					if (a[i] != negBytes[i]) ++differingNeg;
				Assert::IsTrue(differingNeg > 0,
					(L"Negative control failed: shifted-cache draw must differ from unshifted render: " + wname).c_str());
			}

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(log, "RepeatReuseGpuTests");
		}

		// SW-OUTPUT S05 N14: a perturbed-hook-state negative control. The identity above holds only because the reuse
		// path's sigma-delta instance is phase-aligned with the full path's (one refresh before the repeat). The existing
		// negative control changes the INPUT (a shifted cache); this one keeps the input and the cache and perturbs only
		// the sigma-delta state: its instance runs ONE extra refresh before the repeat, so its noise phase (frame / 5,
		// Temporal sigma-delta.glsl) is one refresh ahead and its carried residual is one step further. That must break
		// the reuse identity; the aligned instance in the same run must still keep it (positive control, so a difference
		// cannot come from the run itself). Bar: exact identity for the aligned instance (0 differing bytes, the claim the
		// identity test makes) and at least one differing byte for the perturbed one (any difference breaks identity;
		// with noise_amplitude 0.15 codes over a smoothly varying picture, the pixels within 0.15 code of a rounding
		// boundary change with the phase).
		BEGIN_TEST_METHOD_ATTRIBUTE(ReusedRepeatBreaksWhenTheSigmaDeltaPhaseIsPerturbed)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ReusedRepeatBreaksWhenTheSigmaDeltaPhaseIsPerturbed)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu g = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);

			const bool hw = ExtendedRangeGpuProbe::OnHardwareGpu();
			const int srcW = hw ? 3840 : 384;
			const int srcH = hw ? 2160 : 216;
			const int targetW = hw ? 2560 : 256;
			const int targetH = hw ? 1600 : 160;
			const float black[3] = { 0.0f, 0.0f, 0.0f };

			TexGuard srcY, srcUV, targetFullTex, targetReuseTex;
			pl_frame source = MakeP010Frame(g, srcW, srcH, false, 0, srcY, srcUV);
			pl_frame targetFull = MakeTarget(g, targetW, targetH, nullptr, targetFullTex);
			pl_frame targetReuse = MakeTarget(g, targetW, targetH, nullptr, targetReuseTex);

			CustomHookChain::Loader chainLoader{
				[](const std::string& file, std::string& outSource, std::string& reason) {
					outSource = LoadBundledShader(file.c_str());
					reason = "bundled shader not found";
					return !outSource.empty();
				},
				[g](const std::string& src) -> const pl_hook* {
					return pl_mpv_user_shader_parse(g, src.data(), src.size());
				},
				[](const pl_hook*& hook) { pl_mpv_user_shader_destroy(&hook); }
			};
			CustomHookChain::Chain chainFull(chainLoader);
			CustomHookChain::Chain chainAligned(chainLoader);
			CustomHookChain::Chain chainPerturbed(chainLoader);
			std::vector<const pl_hook*> hooksFull, hooksAligned, hooksPerturbed;
			BuildSigmaDeltaChain(srcW, srcH, targetW, targetH, chainFull, hooksFull);
			BuildSigmaDeltaChain(srcW, srcH, targetW, targetH, chainAligned, hooksAligned);
			BuildSigmaDeltaChain(srcW, srcH, targetW, targetH, chainPerturbed, hooksPerturbed);

			pl_render_params params = pl_render_default_params;
			params.peak_detect_params = nullptr;
			params.dither_params = nullptr;
			params.error_diffusion = nullptr;
			RendererGuard r(pl_renderer_create(fixture.Log(), g));
			Assert::IsNotNull(r.r, L"Failed to create renderer");

			// One refresh of `hooks` with the (disarmed or armed) cache hook appended, into `target`.
			CacheGuard cacheGuard;
			auto refresh = [&](const std::vector<const pl_hook*>& hooks, pl_frame& target, const wchar_t* what) {
				std::vector<const pl_hook*> list = hooks;
				list.push_back(cacheGuard.cache.Hook());
				pl_render_params p = params;
				p.hooks = list.data();
				p.num_hooks = static_cast<int>(list.size());
				pl_frame_clear(g, &target, black);
				Assert::IsTrue(pl_render_image(r.r, &source, &target, &p), what);
			};

			// The full path: refresh 1 captures the cache, refresh 2 (a cadence repeat) renders in full.
			cacheGuard.cache.Arm(1);
			refresh(hooksFull, targetFull, L"refresh 1 (full, capturing) failed");
			Assert::IsNotNull(cacheGuard.cache.Texture(1), L"refresh 1 cache not captured");
			cacheGuard.cache.Disarm();
			SetHookFloatParam(hooksFull[0], "static_refresh", 1.0f);
			refresh(hooksFull, targetFull, L"refresh 2 (full) failed");
			const std::vector<uint8_t> full = DownloadTarget(g, targetFullTex.t);

			const DejudderRendered::Rects rounded = DejudderRendered::Rounded(
				source.crop, targetReuse.crop, static_cast<float>(targetW), static_cast<float>(targetH));
			AdapterGuard adapterGuard;
			adapterGuard.adapter.Init(g);
			// The repeat drawn from the cache with `hooks` after `priorRefreshes` refreshes of that instance; the number of
			// bytes that differ from the full path's refresh 2.
			auto reuseDiffers = [&](const std::vector<const pl_hook*>& hooks, int priorRefreshes) {
				for (int i = 0; i < priorRefreshes; ++i)
					refresh(hooks, targetReuse, L"phase refresh failed");
				Assert::AreEqual(1ull, cacheGuard.cache.Copies(), L"the disarmed cache must not re-capture");
				SetHookFloatParam(hooks[0], "static_refresh", 1.0f);
				pl_frame_clear(g, &targetReuse, black);
				Assert::IsTrue(adapterGuard.adapter.DrawFromCache(
					r.r, cacheGuard.cache.Texture(1), cacheGuard.cache.Repr(), cacheGuard.cache.Color(),
					rounded.target, params, hooks, {}, nullptr, targetReuse), L"reuse draw failed");
				const std::vector<uint8_t> reused = DownloadTarget(g, targetReuseTex.t);
				Assert::AreEqual(full.size(), reused.size());
				size_t differing = 0;
				for (size_t i = 0; i < full.size(); ++i)
					differing += full[i] != reused[i] ? 1u : 0u;
				return differing;
			};

			const size_t aligned = reuseDiffers(hooksAligned, 1);
			const size_t perturbed = reuseDiffers(hooksPerturbed, 2);
			Logger::WriteMessage(("S05 N14 sigma-delta phase: aligned differing bytes " + std::to_string(aligned) +
				", perturbed (one refresh ahead) " + std::to_string(perturbed) + " of " + std::to_string(full.size()) + "\n").c_str());
			Assert::AreEqual(size_t{ 0 }, aligned, L"positive control: the phase-aligned instance keeps the reuse identity");
			Assert::IsTrue(perturbed > 0, L"a sigma-delta one refresh out of phase must break the reuse identity");

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(log, "RepeatReuseGpuTests perturbed phase");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ReuseRefusesNullCacheTextureCleanly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ReuseRefusesNullCacheTextureCleanly)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu g = fixture.Gpu();

			TexGuard targetTex;
			pl_frame target = MakeTarget(g, 64, 64, nullptr, targetTex);
			const pl_rect2df crop{ 0.0f, 0.0f, 64.0f, 64.0f };
			const pl_render_params params = pl_render_default_params;

			AdapterGuard adapterGuard;
			adapterGuard.adapter.Init(g);

			Assert::IsFalse(adapterGuard.adapter.DrawFromCache(
				fixture.Renderer(), nullptr, pl_color_repr_rgb, pl_color_space_bt709,
				crop, params, {}, {}, nullptr, target),
				L"DrawFromCache must refuse nullptr cache texture cleanly");

			Assert::IsFalse(adapterGuard.adapter.DrawFromCache(
				nullptr, targetTex.t, pl_color_repr_rgb, pl_color_space_bt709,
				crop, params, {}, {}, nullptr, target),
				L"DrawFromCache must refuse nullptr renderer cleanly");
		}

		// TEST-01 / P1-01: Drives the production VpRepeatReuse::Glue lifecycle
		// (PrepareFirstPresent -> pl_render_image -> NoteRendered -> TryDrawRepeat) on WARP,
		// proving 2-present byte parity, NoteRendered gating (negative control), HookKind::Generation
		// dynamic parameter invalidation, NoteSubtitleComposition invalidation, and warmup hold gating.
		BEGIN_TEST_METHOD_ATTRIBUTE(GlueTwoPresentWarpParityAndLifecycleInvalidation)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GlueTwoPresentWarpParityAndLifecycleInvalidation)
		{
			std::string log;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu g = fixture.Gpu();
			struct LogGuard
			{
				TargetLutGpuFixture& f;
				explicit LogGuard(TargetLutGpuFixture& fix, std::string* dst) : f(fix) { f.CaptureLog(dst); }
				~LogGuard() { f.CaptureLog(nullptr); }
				LogGuard(const LogGuard&) = delete;
				LogGuard& operator=(const LogGuard&) = delete;
			};
			LogGuard logGuard(fixture, &log);

			struct GlueGuard
			{
				VpRepeatReuse::Glue glue;
				~GlueGuard() { glue.Release(); }
			};

			const int srcW = 192, srcH = 108, targetW = 128, targetH = 80;
			const float black[3] = { 0.0f, 0.0f, 0.0f };
			TexGuard srcY, srcUV, targetFullTex, targetReuseTex;
			pl_frame source = MakeP010Frame(g, srcW, srcH, false, 0, srcY, srcUV);
			pl_frame targetFull = MakeTarget(g, targetW, targetH, nullptr, targetFullTex);
			pl_frame targetReuse = MakeTarget(g, targetW, targetH, nullptr, targetReuseTex);

			pl_render_params params = pl_render_default_params;
			params.peak_detect_params = nullptr;
			params.deband_params = nullptr;
			params.frame_mixer = nullptr;
			params.dither_params = nullptr;
			params.error_diffusion = nullptr;

			RendererGuard r(pl_renderer_create(fixture.Log(), g));
			Assert::IsNotNull(r.r, L"Failed to create renderer");

			// Dynamic-parameter HookKind::Generation hook (no-op callback, exercises parameter hashing).
			pl_var_data paramVal{};
			paramVal.f = 0.25f;
			pl_hook_par hookPar{};
			hookPar.name = "dynamic_gain";
			hookPar.type = PL_VAR_FLOAT;
			hookPar.data = &paramVal;
			pl_hook genHook{};
			genHook.stages = PL_HOOK_PRE_OUTPUT;
			genHook.parameters = &hookPar;
			genHook.num_parameters = 1;
			genHook.hook = [](void*, const pl_hook_params*) -> pl_hook_res {
				pl_hook_res res{};
				res.output = PL_HOOK_SIG_NONE;
				return res;
			};

			CacheGuard cacheGuard;
			GlueGuard glueGuard;
			glueGuard.glue.SetOptions({ true, false, true });

			auto makeCtx = [&](bool warmupHold) {
				VpRepeatReuse::VpContext ctx{};
				ctx.temporal.startupHoldBlack = warmupHold;
				ctx.cache = &cacheGuard.cache;
				ctx.gpu = g;
				ctx.known[0] = { &genHook, VpRepeatReuse::HookKind::Generation, 7u, "test_gen_hook" };
				ctx.knownCount = 1;
				ctx.image = &source;
				ctx.target = &targetFull;
				return ctx;
			};

			// Negative control (P1-01): omitting NoteRendered leaves reuse at 0% even when cache texture exists.
			{
				GlueGuard unnotified;
				unnotified.glue.SetOptions({ true, false, true });
				std::vector<const pl_hook*> h1 = { &genHook };
				unnotified.glue.SetContext(makeCtx(false));
				const RepeatRenderReuse::RepeatFrameKey k1 =
					RepeatRenderReuse::KeyFrom(1, false, true, 1, 1, source, targetFull, params, 0);
				unnotified.glue.PrepareFirstPresent(k1, h1);
				pl_render_params p1 = params;
				p1.hooks = h1.data();
				p1.num_hooks = static_cast<int>(h1.size());
				pl_frame_clear(g, &targetFull, black);
				Assert::IsTrue(pl_render_image(r.r, &source, &targetFull, &p1), L"Unnotified present 1 failed");
				Assert::IsNotNull(cacheGuard.cache.Texture(1), L"Cache must be captured on present 1");

				std::vector<const pl_hook*> h2 = { &genHook };
				unnotified.glue.SetContext(makeCtx(false));
				const RepeatRenderReuse::RepeatFrameKey k2 =
					RepeatRenderReuse::KeyFrom(1, true, false, 1, 1, source, targetReuse, params, 0);
				unnotified.glue.PrepareFirstPresent(k2, h2);
				Assert::IsFalse(unnotified.glue.TryDrawRepeat(unnotified.glue.Key(), r.r, targetReuse, params),
					L"Negative control: without NoteRendered, Glue must not reuse");
				Assert::AreEqual(uint64_t{ 0 }, unnotified.glue.GetStats().reused);
			}

			// Positive path: Present 1 -> NoteRendered -> Present 2 (reuse) byte-identical to Present 1.
			std::vector<const pl_hook*> hooks1 = { &genHook };
			glueGuard.glue.SetContext(makeCtx(false));
			const RepeatRenderReuse::RepeatFrameKey key1 =
				RepeatRenderReuse::KeyFrom(2, false, true, 1, 1, source, targetFull, params, 0);
			glueGuard.glue.PrepareFirstPresent(key1, hooks1);
			Assert::IsTrue(hooks1.size() == 2 && hooks1.back() == cacheGuard.cache.Hook(),
				L"Glue must arm and append cache capture hook on first present");
			pl_render_params pFull = params;
			pFull.hooks = hooks1.data();
			pFull.num_hooks = static_cast<int>(hooks1.size());
			pl_frame_clear(g, &targetFull, black);
			Assert::IsTrue(pl_render_image(r.r, &source, &targetFull, &pFull), L"Glue present 1 failed");
			glueGuard.glue.NoteRendered(glueGuard.glue.Key(), true);
			const std::vector<uint8_t> fullBytes = DownloadTarget(g, targetFullTex.t);

			std::vector<const pl_hook*> hooks2 = { &genHook };
			glueGuard.glue.SetContext(makeCtx(false));
			const RepeatRenderReuse::RepeatFrameKey key2 =
				RepeatRenderReuse::KeyFrom(2, true, false, 1, 1, source, targetReuse, params, 0);
			glueGuard.glue.PrepareFirstPresent(key2, hooks2);
			pl_frame_clear(g, &targetReuse, black);
			Assert::IsTrue(glueGuard.glue.TryDrawRepeat(glueGuard.glue.Key(), r.r, targetReuse, params),
				L"Glue TryDrawRepeat must succeed after NoteRendered");
			Assert::AreEqual(uint64_t{ 1 }, glueGuard.glue.GetStats().reused);
			const std::vector<uint8_t> reuseBytes = DownloadTarget(g, targetReuseTex.t);
			Assert::AreEqual(fullBytes.size(), reuseBytes.size());
			Assert::IsTrue(std::memcmp(fullBytes.data(), reuseBytes.data(), fullBytes.size()) == 0,
				L"Glue 2-present repeat draw must be byte-identical to full render");

			// Dynamic parameter change on HookKind::Generation hook (same integer generation) must invalidate reuse.
			paramVal.f = 0.75f;
			std::vector<const pl_hook*> hooksMut = { &genHook };
			glueGuard.glue.SetContext(makeCtx(false));
			glueGuard.glue.PrepareFirstPresent(key2, hooksMut);
			Assert::IsFalse(glueGuard.glue.TryDrawRepeat(glueGuard.glue.Key(), r.r, targetReuse, params),
				L"HookKind::Generation dynamic parameter change must refuse reuse");
			paramVal.f = 0.25f;

			// NoteSubtitleComposition change must invalidate reuse via extension signature.
			SubtitleCutPasteGeometry move{};
			move.valid = true;
			move.destination = { 10, 20, 100, 60 };
			glueGuard.glue.NoteSubtitleComposition(move, 0, true);
			std::vector<const pl_hook*> hooksSub = { &genHook };
			glueGuard.glue.SetContext(makeCtx(false));
			glueGuard.glue.PrepareFirstPresent(key2, hooksSub);
			Assert::IsFalse(glueGuard.glue.TryDrawRepeat(glueGuard.glue.Key(), r.r, targetReuse, params),
				L"NoteSubtitleComposition must invalidate repeat reuse when subtitle geometry changes");

			// Warmup/startup hold active must refuse reuse.
			std::vector<const pl_hook*> hooksHold = { &genHook };
			glueGuard.glue.SetContext(makeCtx(true));
			glueGuard.glue.PrepareFirstPresent(key2, hooksHold);
			Assert::IsFalse(glueGuard.glue.TryDrawRepeat(glueGuard.glue.Key(), r.r, targetReuse, params),
				L"Active warmup/startup hold must refuse repeat reuse");

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(log, "RepeatReuseGpuTests Glue");
		}
	};
}
