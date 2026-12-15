// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// VP-V GPU hook tests (moved out of Bill's LibplaceboLutParserTests.cpp; test names unchanged).
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/GpuAttribution.h>
#include <VP-V/core/vprenderer/PassTimerHook.h>

namespace VideoProcessorTest
{
	namespace OcclusionMaskHookTestDetail
	{
		struct PlTexGuard
		{
			pl_gpu gpu = nullptr;
			pl_tex* tex = nullptr;
			PlTexGuard(pl_gpu g, pl_tex* t) : gpu(g), tex(t) {}
			PlTexGuard(const PlTexGuard&) = delete;
			PlTexGuard& operator=(const PlTexGuard&) = delete;
			~PlTexGuard() { if (gpu && tex && *tex) pl_tex_destroy(gpu, tex); }
		};

		struct PlHookGuard
		{
			const pl_hook** hook = nullptr;
			explicit PlHookGuard(const pl_hook** h) : hook(h) {}
			PlHookGuard(const PlHookGuard&) = delete;
			PlHookGuard& operator=(const PlHookGuard&) = delete;
			~PlHookGuard() { if (hook && *hook) pl_mpv_user_shader_destroy(hook); }
		};

		struct ScopedLogCapture
		{
			TargetLutGpuFixture& fixture;
			bool active = true;
			ScopedLogCapture(TargetLutGpuFixture& f, std::string& log) : fixture(f) { fixture.CaptureLog(&log); }
			ScopedLogCapture(const ScopedLogCapture&) = delete;
			ScopedLogCapture& operator=(const ScopedLogCapture&) = delete;
			void Stop()
			{
				if (active)
				{
					fixture.CaptureLog(nullptr);
					active = false;
				}
			}
			~ScopedLogCapture() { Stop(); }
		};
	}

	TEST_CLASS(OcclusionMaskHookTests)
	{
	public:


		TEST_METHOD(OcclusionMaskReachesTheSigmaDeltaThroughAlpha)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			OcclusionMaskHookTestDetail::ScopedLogCapture logGuard(fixture, log);
			pl_gpu gpu = fixture.Gpu();
			std::vector<const pl_hook*> sigmaHooks;
			CustomHookChain::Chain chain(SigmaLoader(fixture));
			ConfigureSigma(chain, 2, 2, sigmaHooks);
			Assert::AreEqual(size_t{ 1 }, sigmaHooks.size(), L"libplacebo rejected the sigma-delta");
			pl_tex seen = MakeMaskTexture(gpu, 1, 1, { 65535 });
			OcclusionMaskHookTestDetail::PlTexGuard seenGuard(gpu, &seen);
			pl_tex fresh = MakeMaskTexture(gpu, 1, 1, { 0 });
			OcclusionMaskHookTestDetail::PlTexGuard freshGuard(gpu, &fresh);
			OcclusionMask::Hook mask;
			const pl_rect2df whole{ 0.0f, 0.0f, 2.0f, 2.0f };
			auto describe = [](const std::vector<int>& codes)
			{
				std::wstring text;
				for (int code : codes) text += std::to_wstring(code) + L" ";
				return text;
			};

			// 1. The mask hook alone does not change the picture. Input 0.5 = limited 8-bit 125.5, the exact half-step (the most
			//    rounding-sensitive input: any change to c.rgb flips the code). Both renders keep libplacebo's intermediate FBOs
			//    float32 (RenderTenBitSequence float32Fbo) so the hook's PL_HOOK_OUTPUT pass adds no binary16 rounding step the
			//    plain render does not have; the comparison is of the hook's own effect on the picture only.
			const std::vector<int> plain = fixture.RenderTenBitSequence({}, PL_COLOR_LEVELS_LIMITED, 0.5f, 1, nullptr, 8, true);
			mask.SetFrame(fresh, whole, whole);
			const std::vector<int> masked = fixture.RenderTenBitSequence({ mask.Get() }, PL_COLOR_LEVELS_LIMITED, 0.5f, 1, nullptr, 8, true);
			Assert::AreEqual(plain[0], masked[0], L"Writing the mask into alpha changed the picture");
			Assert::IsTrue(mask.Applied() > 0, L"The mask hook did not run");

			// 2. Mid grey (8-bit 125.5): the sigma-delta alternates 125/126. Mask 1
			// keeps that carry; mask 0 stops it (one code every refresh). Alpha out is 1.
			Assert::IsTrue(CustomHookChain::SetHookParameter(sigmaHooks[0], "occlusion_mask", 1.0));
			mask.SetFrame(seen, whole, whole);
			std::vector<int> alphas;
			const std::vector<int> carry = fixture.RenderTenBitSequence({ mask.Get(), sigmaHooks[0] },
				PL_COLOR_LEVELS_LIMITED, 0.5f, 8, &alphas);
			Assert::IsTrue(std::find(carry.begin(), carry.end(), 500) != carry.end() &&
				std::find(carry.begin(), carry.end(), 504) != carry.end(),
				(L"Mask 1 must keep the carry (125/126): " + describe(carry)).c_str());
			for (int alpha : alphas)
				Assert::AreEqual(3, alpha, L"The sigma-delta must write alpha back to 1");
			mask.SetFrame(fresh, whole, whole);
			alphas.clear();
			const std::vector<int> stopped = fixture.RenderTenBitSequence({ mask.Get(), sigmaHooks[0] },
				PL_COLOR_LEVELS_LIMITED, 0.5f, 8, &alphas);
			for (int code : stopped)
				Assert::AreEqual(stopped[0], code, (L"Mask 0 must stop the carry (one code every refresh): " +
					describe(stopped)).c_str());
			for (int alpha : alphas)
				Assert::AreEqual(3, alpha, L"The sigma-delta must write alpha back to 1");

			// 3. Without the parameter the sigma-delta ignores alpha (mask 0 present).
			Assert::IsTrue(CustomHookChain::SetHookParameter(sigmaHooks[0], "occlusion_mask", 0.0));
			const std::vector<int> ignored = fixture.RenderTenBitSequence({ mask.Get(), sigmaHooks[0] },
				PL_COLOR_LEVELS_LIMITED, 0.5f, 8);
			Assert::IsTrue(std::find(ignored.begin(), ignored.end(), 500) != ignored.end(),
				(L"occlusion_mask 0 must ignore alpha: " + describe(ignored)).c_str());
			pl_tex_destroy(gpu, &seen);
			pl_tex_destroy(gpu, &fresh);
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		// Delta 5 (D5-4): the occlusion mask with full-range output. Mid grey
		// is 8-bit 127.5 there (10-bit 508/512): mask 1 keeps the carry, mask 0
		// stops it, and alpha goes back to 1.
		TEST_METHOD(OcclusionMaskWorksWithFullRangeOutput)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			OcclusionMaskHookTestDetail::ScopedLogCapture logGuard(fixture, log);
			pl_gpu gpu = fixture.Gpu();
			std::vector<const pl_hook*> sigmaHooks;
			CustomHookChain::Chain chain(SigmaLoader(fixture));
			ConfigureSigma(chain, 2, 2, sigmaHooks);
			Assert::AreEqual(size_t{ 1 }, sigmaHooks.size(), L"libplacebo rejected the sigma-delta");
			Assert::IsTrue(CustomHookChain::SetHookParameter(sigmaHooks[0], "levels_full", 1.0));
			Assert::IsTrue(CustomHookChain::SetHookParameter(sigmaHooks[0], "occlusion_mask", 1.0));
			pl_tex seen = MakeMaskTexture(gpu, 1, 1, { 65535 });
			OcclusionMaskHookTestDetail::PlTexGuard seenGuard(gpu, &seen);
			pl_tex fresh = MakeMaskTexture(gpu, 1, 1, { 0 });
			OcclusionMaskHookTestDetail::PlTexGuard freshGuard(gpu, &fresh);
			OcclusionMask::Hook mask;
			const pl_rect2df whole{ 0.0f, 0.0f, 2.0f, 2.0f };
			auto describe = [](const std::vector<int>& codes)
			{
				std::wstring text;
				for (int code : codes) text += std::to_wstring(code) + L" ";
				return text;
			};
			mask.SetFrame(seen, whole, whole);
			std::vector<int> alphas;
			const std::vector<int> carry = fixture.RenderTenBitSequence({ mask.Get(), sigmaHooks[0] },
				PL_COLOR_LEVELS_FULL, 0.5f, 8, &alphas);
			Assert::IsTrue(std::find(carry.begin(), carry.end(), 508) != carry.end() &&
				std::find(carry.begin(), carry.end(), 512) != carry.end(),
				(L"Full range, mask 1 must keep the carry (127/128): " + describe(carry)).c_str());
			for (int alpha : alphas)
				Assert::AreEqual(3, alpha, L"The sigma-delta must write alpha back to 1");
			mask.SetFrame(fresh, whole, whole);
			const std::vector<int> stopped = fixture.RenderTenBitSequence({ mask.Get(), sigmaHooks[0] },
				PL_COLOR_LEVELS_FULL, 0.5f, 8);
			for (int code : stopped)
				Assert::AreEqual(stopped[0], code, (L"Full range, mask 0 must stop the carry: " +
					describe(stopped)).c_str());
			pl_tex_destroy(gpu, &seen);
			pl_tex_destroy(gpu, &fresh);
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		// The mask lands on the right output pixels after scaling (1.5x) and
		// edge blanking (16 px each side): source block column 1 (x 16..31)
		// is "new", so output x 40..63 (16 + 1.5 * [16, 32)) must stop the
		// carry while the rest of the picture keeps it.
		TEST_METHOD(OcclusionMaskAlignsWithThePictureAfterScalingAndBlanking)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			OcclusionMaskHookTestDetail::ScopedLogCapture logGuard(fixture, log);
			pl_gpu gpu = fixture.Gpu();
			const int srcW = 64, srcH = 32, outW = 128, outH = 64;
			std::vector<const pl_hook*> sigmaHooks;
			CustomHookChain::Chain chain(SigmaLoader(fixture));
			ConfigureSigma(chain, outW, outH, sigmaHooks);
			Assert::AreEqual(size_t{ 1 }, sigmaHooks.size());
			Assert::IsTrue(CustomHookChain::SetHookParameter(sigmaHooks[0], "occlusion_mask", 1.0));
			// 4 x 2 blocks; column 1 is new content.
			pl_tex maskTex = MakeMaskTexture(gpu, 4, 2, { 65535, 0, 65535, 65535, 65535, 0, 65535, 65535 });
			OcclusionMaskHookTestDetail::PlTexGuard maskTexGuard(gpu, &maskTex);
			OcclusionMask::Hook mask;
			const pl_rect2df sourceCrop{ 0.0f, 0.0f, static_cast<float>(srcW), static_cast<float>(srcH) };
			const pl_rect2df targetCrop{ 16.0f, 0.0f, 112.0f, static_cast<float>(outH) };
			mask.SetFrame(maskTex, sourceCrop, targetCrop);

			pl_fmt sourceFormat = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			pl_fmt targetFormat = nullptr;
			const auto caps = PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE;
			for (int i = 0; i < gpu->num_formats; ++i)
			{
				pl_fmt f = gpu->formats[i];
				if (f->type == PL_FMT_UNORM && f->num_components == 4 && f->component_depth[0] == 10 &&
					f->texel_size == 4 && (f->caps & caps) == caps && f->host_bits[0] == 10)
				{ targetFormat = f; break; }
			}
			Assert::IsNotNull(targetFormat);
			std::vector<float> texels(static_cast<size_t>(srcW) * srcH * 4);
			for (size_t i = 0; i < texels.size(); i += 4)
			{
				texels[i] = texels[i + 1] = texels[i + 2] = 0.5f;
				texels[i + 3] = 1.0f;
			}
			pl_tex_params sp{};
			sp.w = srcW; sp.h = srcH; sp.format = sourceFormat; sp.sampleable = true; sp.initial_data = texels.data();
			pl_tex source = pl_tex_create(gpu, &sp);
			OcclusionMaskHookTestDetail::PlTexGuard sourceGuard(gpu, &source);
			pl_tex_params tp{};
			tp.w = outW; tp.h = outH; tp.format = targetFormat; tp.renderable = true; tp.host_readable = true;
			tp.blit_dst = true;   // libplacebo clears outside the destination rectangle
			pl_tex target = pl_tex_create(gpu, &tp);
			OcclusionMaskHookTestDetail::PlTexGuard targetGuard(gpu, &target);
			pl_frame image = TargetLutGpuFixture::MakeRgbFrame(source);
			image.crop = sourceCrop;
			pl_frame output = TargetLutGpuFixture::MakeRgbFrame(target);
			output.repr.levels = PL_COLOR_LEVELS_LIMITED;
			output.repr.bits.sample_depth = 10;
			output.repr.bits.color_depth = 8;
			output.repr.bits.bit_shift = 2;
			output.crop = targetCrop;
			pl_render_params params = pl_render_fast_params;
			params.dither_params = nullptr;
			params.error_diffusion = nullptr;
			const pl_hook* hooks[2] = { mask.Get(), sigmaHooks[0] };
			params.hooks = hooks;
			params.num_hooks = 2;
			const int frames = 8;
			std::vector<std::vector<uint32_t>> rendered;
			for (int frame = 0; frame < frames; ++frame)
			{
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &output, &params));
				pl_gpu_finish(gpu);
				std::vector<uint32_t> pixels(static_cast<size_t>(outW) * outH);
				pl_tex_transfer_params download{};
				download.tex = target;
				download.ptr = pixels.data();
				Assert::IsTrue(pl_tex_download(gpu, &download));
				rendered.push_back(std::move(pixels));
			}
			auto constant = [&](int x, int y)
			{
				const uint32_t first = rendered[0][static_cast<size_t>(y) * outW + x] & 1023u;
				for (int frame = 1; frame < frames; ++frame)
					if ((rendered[frame][static_cast<size_t>(y) * outW + x] & 1023u) != first)
						return false;
				return true;
			};
			for (int y : { 8, 40 })
			{
				for (int x = 42; x < 62; ++x)
					Assert::IsTrue(constant(x, y), (L"Masked block not at x " + std::to_wstring(x)).c_str());
				for (int x : { 20, 30, 37, 66, 80, 100, 110 })
					Assert::IsFalse(constant(x, y), (L"Carry stopped outside the masked block at x " + std::to_wstring(x)).c_str());
			}
			pl_tex_destroy(gpu, &source);
			pl_tex_destroy(gpu, &target);
			pl_tex_destroy(gpu, &maskTex);
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		// Stage 6c-2: with NLS active the mask follows the NLS shader's own map.
		// A white square at source block (13, 1), off centre where the map is
		// non-linear, is rendered through the real NLS shader; the mask marks
		// that block new, so the sigma-delta's carry must stop exactly where the
		// square appears, in both axes. The owner's four NLS profiles
		// (standard, protected, NLS+, NLS-V) with a centred and an off-centre source
		// crop: the NLS coordinates span the crop (the off-centre case tells the
		// crop from the whole texture by 5 px).
		TEST_METHOD(OcclusionMaskFollowsTheNlsMap)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			OcclusionMaskHookTestDetail::ScopedLogCapture logGuard(fixture, log);
			pl_gpu gpu = fixture.Gpu();
			const int srcW = 256, srcH = 128, outW = 340, outH = 128;
			std::vector<const pl_hook*> sigmaHooks;
			CustomHookChain::Chain chain(SigmaLoader(fixture));
			ConfigureSigma(chain, outW, outH, sigmaHooks);
			Assert::AreEqual(size_t{ 1 }, sigmaHooks.size());
			// A square at source block (13, 1): x 208..223, y 16..31.
			std::vector<uint16_t> maskValues(16 * 8, 65535);
			maskValues[1 * 16 + 13] = 0;
			pl_tex maskTex = MakeMaskTexture(gpu, 16, 8, maskValues);
			OcclusionMaskHookTestDetail::PlTexGuard maskTexGuard(gpu, &maskTex);
			pl_fmt sourceFormat = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			pl_fmt targetFormat = nullptr;
			const auto caps = PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE;
			for (int i = 0; i < gpu->num_formats; ++i)
			{
				pl_fmt f = gpu->formats[i];
				if (f->type == PL_FMT_UNORM && f->num_components == 4 && f->component_depth[0] == 10 &&
					f->texel_size == 4 && (f->caps & caps) == caps && f->host_bits[0] == 10)
				{ targetFormat = f; break; }
			}
			Assert::IsNotNull(targetFormat);
			auto makeSource = [&](bool square)
			{
				std::vector<float> texels(static_cast<size_t>(srcW) * srcH * 4);
				for (int y = 0; y < srcH; ++y)
					for (int x = 0; x < srcW; ++x)
					{
						float* t = &texels[(static_cast<size_t>(y) * srcW + x) * 4];
						t[0] = t[1] = t[2] = square && x >= 208 && x < 224 && y >= 16 && y < 32 ? 1.0f : 0.5f;
						t[3] = 1.0f;
					}
				pl_tex_params sp{};
				sp.w = srcW; sp.h = srcH; sp.format = sourceFormat; sp.sampleable = true; sp.initial_data = texels.data();
				return pl_tex_create(gpu, &sp);
			};
			pl_tex squareSource = makeSource(true);
			OcclusionMaskHookTestDetail::PlTexGuard squareSourceGuard(gpu, &squareSource);
			pl_tex flatSource = makeSource(false);
			OcclusionMaskHookTestDetail::PlTexGuard flatSourceGuard(gpu, &flatSource);
			pl_tex_params tp{};
			tp.w = outW; tp.h = outH; tp.format = targetFormat; tp.renderable = true; tp.host_readable = true;
			tp.blit_dst = true;
			pl_tex target = pl_tex_create(gpu, &tp);
			OcclusionMaskHookTestDetail::PlTexGuard targetGuard(gpu, &target);
			const pl_rect2df targetCrop{ 0.0f, 0.0f, static_cast<float>(outW), static_cast<float>(outH) };
			OcclusionMask::Hook mask;

			// The owner's three NLS profiles (VideoProcessor.cfg), with the
			// shader loader's defaults filled in as the renderer sees them.
			struct Profile { const wchar_t* name; const char* file; bool plus; std::map<std::string, std::string> rule;
				bool vertical = false; };
			const Profile profiles[] = {
				{ L"standard", "NLS.glsl", false, { { "strength", "1" }, { "curve", "2" }, { "geometry", "0" },
					{ "center_protection", "0.35" } } },
				{ L"protected", "NLS.glsl", false, { { "strength", "1" }, { "curve", "2" }, { "geometry", "1" },
					{ "center_protection", "0.35" } } },
				{ L"plus", "NLSPlus.glsl", true, { { "strength", "1" }, { "curve", "2" }, { "geometry", "1" },
					{ "axis_balance", "0.25" }, { "max_center_zoom", "1.08" },
					{ "horizontal_center_protection", "0.35" }, { "vertical_center_protection", "0.25" } } },
				// NLS-V (VideoProcessor.cfg [shader.nls.vertical]): NLS.glsl warping
				// the vertical axis (warp_axis 1).
				{ L"vertical", "NLS.glsl", false, { { "strength", "1" }, { "curve", "2" }, { "geometry", "1" },
					{ "center_protection", "0.35" } }, true } };
			for (const Profile& profile : profiles)
			{
				std::string source = LoadBundledShader(profile.file);
				Assert::IsFalse(source.empty());
				std::map<std::string, std::string> tokens = profile.rule;
				tokens.emplace("center_protection", "0.35");
				tokens.emplace("axis_balance", "0");
				tokens.emplace("max_center_zoom", "1.08");
				tokens.emplace("horizontal_center_protection", "0.35");
				tokens.emplace("vertical_center_protection", "0.25");
				for (const auto& token : tokens)
					ReplaceShaderToken(source, token.first, token.second);
				const pl_hook* nls = pl_mpv_user_shader_parse(gpu, source.data(), source.size());
				OcclusionMaskHookTestDetail::PlHookGuard nlsGuard(&nls);
				Assert::IsNotNull(nls);
				BindNlsShader(nls, 1.33f, profile.vertical ? 1.0f : 0.0f);
				const NlsMaskMapping::Mapping mapping = NlsMaskMapping::FromParameters(profile.rule, 1.33,
					profile.vertical, profile.plus);
				Assert::IsTrue(mapping.valid, profile.name);
				for (const pl_rect2df sourceCrop : { pl_rect2df{ 0.0f, 0.0f, 256.0f, 128.0f },
					pl_rect2df{ 32.0f, 8.0f, 256.0f, 128.0f } })
				{
					auto render = [&](pl_tex sourceTex, const std::vector<const pl_hook*>& hooks)
					{
						pl_frame image = TargetLutGpuFixture::MakeRgbFrame(sourceTex);
						image.crop = sourceCrop;
						pl_frame output = TargetLutGpuFixture::MakeRgbFrame(target);
						output.repr.levels = PL_COLOR_LEVELS_LIMITED;
						output.repr.bits.sample_depth = 10;
						output.repr.bits.color_depth = 8;
						output.repr.bits.bit_shift = 2;
						output.crop = targetCrop;
						pl_render_params params = pl_render_fast_params;
						params.dither_params = nullptr;
						params.error_diffusion = nullptr;
						params.hooks = hooks.data();
						params.num_hooks = static_cast<int>(hooks.size());
						Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &output, &params));
						pl_gpu_finish(gpu);
						std::vector<uint32_t> pixels(static_cast<size_t>(outW) * outH);
						pl_tex_transfer_params download{};
						download.tex = target;
						download.ptr = pixels.data();
						Assert::IsTrue(pl_tex_download(gpu, &download));
						return pixels;
					};
					struct Box { int x0 = outW, y0 = outH, x1 = -1, y1 = -1; void Add(int x, int y)
						{ x0 = std::min(x0, x); y0 = std::min(y0, y); x1 = std::max(x1, x); y1 = std::max(y1, y); } };
					// Where NLS puts the square: red above mid grey (502).
					const std::vector<uint32_t> square = render(squareSource, { nls });
					Box seen;
					for (int y = 0; y < outH; ++y)
						for (int x = 0; x < outW; ++x)
							if ((square[static_cast<size_t>(y) * outW + x] & 1023u) > 700)
								seen.Add(x, y);
					// Where the mask stops the carry.
					Assert::IsTrue(CustomHookChain::SetHookParameter(sigmaHooks[0], "occlusion_mask", 1.0));
					mask.SetFrame(maskTex, sourceCrop, targetCrop);
					mask.SetNls(mapping, sourceCrop);
					std::vector<std::vector<uint32_t>> frames;
					for (int frame = 0; frame < 8; ++frame)
						frames.push_back(render(flatSource, { nls, mask.Get(), sigmaHooks[0] }));
					Box masked;
					for (int y = 0; y < outH; ++y)
						for (int x = 0; x < outW; ++x)
						{
							const uint32_t first = frames[0][static_cast<size_t>(y) * outW + x] & 1023u;
							bool constant = true;
							for (const auto& f : frames)
								constant = constant && (f[static_cast<size_t>(y) * outW + x] & 1023u) == first;
							if (constant)
								masked.Add(x, y);
						}
					const std::wstring where = std::wstring(profile.name) + L", crop " +
						std::to_wstring(static_cast<int>(sourceCrop.x0)) + L"," + std::to_wstring(static_cast<int>(sourceCrop.y0)) +
						L": square " + std::to_wstring(seen.x0) + L"," + std::to_wstring(seen.y0) + L".." +
						std::to_wstring(seen.x1) + L"," + std::to_wstring(seen.y1) + L", mask " +
						std::to_wstring(masked.x0) + L"," + std::to_wstring(masked.y0) + L".." +
						std::to_wstring(masked.x1) + L"," + std::to_wstring(masked.y1);
					Assert::IsTrue(seen.x1 >= 0 && masked.x1 >= 0 &&
						std::abs(masked.x0 - seen.x0) <= 2 && std::abs(masked.x1 - seen.x1) <= 2 &&
						std::abs(masked.y0 - seen.y0) <= 2 && std::abs(masked.y1 - seen.y1) <= 2, where.c_str());
				}
				pl_mpv_user_shader_destroy(&nls);
			}
			pl_tex_destroy(gpu, &squareSource);
			pl_tex_destroy(gpu, &flatSource);
			pl_tex_destroy(gpu, &target);
			pl_tex_destroy(gpu, &maskTex);
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		// W23-Final J#7 (MC-CHURN GEM-147): OcclusionMask::Hook cached kHeaders[4] table parity across all 3 active variants
		// (key=1 mask-only, key=2 grain-only, key=3 mask+grain), bit-exact repeatability, and exact alpha encodings.
		TEST_METHOD(McChurnOcclusionMaskCachedHeaderTableAllVariantsParity)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			OcclusionMaskHookTestDetail::ScopedLogCapture logGuard(fixture, log);
			pl_gpu gpu = fixture.Gpu();

			const int w = 32, h = 32;   // 2x2 blocks of 16x16 source pixels
			const pl_fmt f32Fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, static_cast<enum pl_fmt_caps>(
				PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(f32Fmt, L"rgba32f format required on WARP");

			std::vector<float> srcTexels(static_cast<size_t>(w) * h * 4);
			for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i)
			{
				srcTexels[i * 4 + 0] = 0.5f;
				srcTexels[i * 4 + 1] = 0.5f;
				srcTexels[i * 4 + 2] = 0.5f;
				srcTexels[i * 4 + 3] = 1.0f;
			}
			pl_tex_params sp{};
			sp.w = w; sp.h = h; sp.format = f32Fmt; sp.sampleable = true; sp.initial_data = srcTexels.data();
			pl_tex source = pl_tex_create(gpu, &sp);
			OcclusionMaskHookTestDetail::PlTexGuard sourceGuard(gpu, &source);
			Assert::IsNotNull(source);

			pl_tex_params tp{};
			tp.w = w; tp.h = h; tp.format = f32Fmt; tp.renderable = true; tp.host_readable = true; tp.blit_dst = true;
			pl_tex target = pl_tex_create(gpu, &tp);
			OcclusionMaskHookTestDetail::PlTexGuard targetGuard(gpu, &target);
			Assert::IsNotNull(target);

			pl_tex_params cp{};
			cp.w = w; cp.h = h; cp.format = f32Fmt; cp.storable = true; cp.host_readable = true;
			pl_tex capture = pl_tex_create(gpu, &cp);
			OcclusionMaskHookTestDetail::PlTexGuard captureGuard(gpu, &capture);
			Assert::IsNotNull(capture);

			// 2x2 mask: col 0 = 0 (new), col 1 = 1 (seen).
			pl_tex maskTex = MakeMaskTexture(gpu, 2, 2, { 0, 65535, 0, 65535 });
			OcclusionMaskHookTestDetail::PlTexGuard maskTexGuard(gpu, &maskTex);
			Assert::IsNotNull(maskTex);

			// 2x2 grain map with grainFloor = 0.4f:
			//   row 0: r = 1.0, g = 1.0 => grain amount g = (1.0 - 1.0) / 0.6 = 0.0
			//   row 1: r = 0.7, g = 1.0 => grain amount g = (1.0 - 0.7) / 0.6 = 0.5
			const float grainData[4 * 4] = {
				1.0f, 1.0f, 0.0f, 1.0f,   1.0f, 1.0f, 0.0f, 1.0f,
				0.7f, 1.0f, 0.0f, 1.0f,   0.7f, 1.0f, 0.0f, 1.0f,
			};
			pl_tex_params gp{};
			gp.w = 2; gp.h = 2; gp.format = f32Fmt; gp.sampleable = true; gp.initial_data = grainData;
			pl_tex grainTex = pl_tex_create(gpu, &gp);
			OcclusionMaskHookTestDetail::PlTexGuard grainTexGuard(gpu, &grainTex);
			Assert::IsNotNull(grainTex);

			// Read-only PL_HOOK_OUTPUT tap right after OcclusionMask::Hook to capture its exact float RGBA output.
			struct AlphaTap
			{
				pl_tex dst = nullptr;
				bool captured = false;
				static pl_hook_res Run(void* priv, const pl_hook_params* params)
				{
					auto* self = static_cast<AlphaTap*>(priv);
					pl_hook_res none{};
					none.output = PL_HOOK_SIG_NONE;
					if (!params || !params->tex || !params->dispatch || !self->dst)
						return none;
					pl_shader_desc descs[2]{};
					descs[0].desc.name = "src";
					descs[0].desc.type = PL_DESC_SAMPLED_TEX;
					descs[0].binding.object = params->tex;
					descs[0].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
					descs[1].desc.name = "dst";
					descs[1].desc.type = PL_DESC_STORAGE_IMG;
					descs[1].desc.access = PL_DESC_ACCESS_WRITEONLY;
					descs[1].binding.object = self->dst;
					pl_custom_shader custom{};
					custom.description = "test occlusion mask alpha tap";
					custom.body =
						"ivec2 q = ivec2(gl_GlobalInvocationID.xy);\n"
						"if (q.x < imageSize(dst).x && q.y < imageSize(dst).y)\n"
						"    imageStore(dst, q, texelFetch(src, q, 0));\n";
					custom.input = PL_SHADER_SIG_NONE;
					custom.output = PL_SHADER_SIG_NONE;
					custom.descriptors = descs;
					custom.num_descriptors = 2;
					custom.compute = true;
					custom.compute_group_size[0] = 16;
					custom.compute_group_size[1] = 16;
					pl_shader sh = pl_dispatch_begin(params->dispatch);
					if (pl_shader_custom(sh, &custom))
					{
						pl_dispatch_compute_params comp{};
						comp.shader = &sh;
						comp.dispatch_size[0] = (self->dst->params.w + 15) / 16;
						comp.dispatch_size[1] = (self->dst->params.h + 15) / 16;
						comp.dispatch_size[2] = 1;
						self->captured = pl_dispatch_compute(params->dispatch, &comp);
					}
					else
					{
						pl_dispatch_abort(params->dispatch, &sh);
					}
					return none;
				}
			};
			AlphaTap tap;
			tap.dst = capture;
			tap.captured = false;
			pl_hook tapHook{};
			tapHook.stages = PL_HOOK_OUTPUT;
			tapHook.input = PL_HOOK_SIG_TEX;
			tapHook.priv = &tap;
			tapHook.hook = &AlphaTap::Run;
			tapHook.signature = 0x5650414C50484154ull;

			OcclusionMask::Hook maskHook;
			const pl_rect2df whole{ 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) };
			auto runOnce = [&]() -> std::vector<float> {
				tap.captured = false;
				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(source);
				image.crop = whole;
				pl_frame output = TargetLutGpuFixture::MakeRgbFrame(target);
				output.crop = whole;
				pl_render_params params = pl_render_fast_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				const pl_hook* hooks[2] = { maskHook.Get(), &tapHook };
				params.hooks = hooks;
				params.num_hooks = 2;
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &output, &params));
				pl_gpu_finish(gpu);
				Assert::IsTrue(tap.captured, L"alpha tap hook must capture OcclusionMask output");
				std::vector<float> rgba(static_cast<size_t>(w) * h * 4);
				pl_tex_transfer_params d{};
				d.tex = capture;
				d.ptr = rgba.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				return rgba;
			};
			auto alphaAt = [w](const std::vector<float>& rgba, int x, int y) -> float {
				return rgba[(static_cast<size_t>(y) * w + x) * 4 + 3];
			};

			// Variant 1: mask-only (kHeaders[1]).
			maskHook.SetFrame(maskTex, whole, whole);
			maskHook.SetGrain(nullptr, 0.4f);
			const std::vector<float> mOnly1 = runOnce();
			const std::vector<float> mOnly2 = runOnce();
			Assert::IsTrue(mOnly1 == mOnly2, L"mask-only (key=1) repeat must be bit-exact");
			Assert::AreEqual(0.0f, alphaAt(mOnly1, 8, 8), 2e-3f, L"key=1 (m=0, row0) alpha == 0.0");
			Assert::AreEqual(1.0f, alphaAt(mOnly1, 24, 8), 2e-3f, L"key=1 (m=1, row0) alpha == 1.0");
			Assert::AreEqual(0.0f, alphaAt(mOnly1, 8, 24), 2e-3f, L"key=1 (m=0, row1) alpha == 0.0 (no grain)");
			Assert::AreEqual(1.0f, alphaAt(mOnly1, 24, 24), 2e-3f, L"key=1 (m=1, row1) alpha == 1.0 (no grain)");

			// Variant 2: grain-only (kHeaders[2]; mask dropped => m = 1 everywhere).
			maskHook.DropMask();
			maskHook.SetGrain(grainTex, 0.4f);
			const std::vector<float> gOnly1 = runOnce();
			const std::vector<float> gOnly2 = runOnce();
			Assert::IsTrue(gOnly1 == gOnly2, L"grain-only (key=2) repeat must be bit-exact");
			Assert::AreEqual(1.0f, alphaAt(gOnly1, 8, 8), 2e-3f, L"key=2 (g=0, col0) alpha == 1.0");
			Assert::AreEqual(1.0f, alphaAt(gOnly1, 24, 8), 2e-3f, L"key=2 (g=0, col1) alpha == 1.0");
			Assert::AreEqual(1.0f - 0.49f * 0.5f, alphaAt(gOnly1, 8, 24), 2e-3f, L"key=2 (g=0.5, col0) alpha == 1 - 0.49*g");
			Assert::AreEqual(1.0f - 0.49f * 0.5f, alphaAt(gOnly1, 24, 24), 2e-3f, L"key=2 (g=0.5, col1) alpha == 1 - 0.49*g");

			// Variant 3: mask + grain (kHeaders[3]; all 4 encodings simultaneously active).
			maskHook.SetFrame(maskTex, whole, whole);
			maskHook.SetGrain(grainTex, 0.4f);
			const std::vector<float> both1 = runOnce();
			const std::vector<float> both2 = runOnce();
			Assert::IsTrue(both1 == both2, L"mask+grain (key=3) repeat must be bit-exact");
			Assert::AreEqual(0.0f, alphaAt(both1, 8, 8), 2e-3f, L"key=3 (m=0, g=0) alpha == 0.0");
			Assert::AreEqual(1.0f, alphaAt(both1, 24, 8), 2e-3f, L"key=3 (m=1, g=0) alpha == 1.0");
			Assert::AreEqual(0.49f * 0.5f, alphaAt(both1, 8, 24), 2e-3f, L"key=3 (m=0, g=0.5) alpha == 0.49*g");
			Assert::AreEqual(1.0f - 0.49f * 0.5f, alphaAt(both1, 24, 24), 2e-3f, L"key=3 (m=1, g=0.5) alpha == 1 - 0.49*g");

			// Negative control: mask=0 vs mask=1 and grain=0 vs grain=0.5 produce strictly distinct encodings across variants.
			Assert::IsTrue(std::fabs(alphaAt(mOnly1, 24, 8) - alphaAt(mOnly1, 8, 8)) > 0.9f,
				L"negative control: mask=1 and mask=0 produce distinct alpha");
			Assert::IsTrue(std::fabs(alphaAt(gOnly1, 8, 8) - alphaAt(gOnly1, 8, 24)) > 0.2f,
				L"negative control: grain=0 and grain=0.5 produce distinct alpha");
			Assert::IsTrue(std::fabs(alphaAt(both1, 8, 24) - alphaAt(mOnly1, 8, 24)) > 0.2f &&
				std::fabs(alphaAt(both1, 8, 24) - alphaAt(gOnly1, 8, 24)) > 0.4f,
				L"negative control: key=3 (mask+grain) produces distinct encoding from both key=1 and key=2");
			Assert::AreEqual(6ull, maskHook.Applied(), L"all 3 variants x 2 runs applied cleanly");
			Assert::AreEqual(0ull, maskHook.Failed(), L"zero hook failures across cached header table");

			pl_tex_destroy(gpu, &grainTex);
			pl_tex_destroy(gpu, &maskTex);
			pl_tex_destroy(gpu, &capture);
			pl_tex_destroy(gpu, &target);
			pl_tex_destroy(gpu, &source);
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		// Soak-detector fixes B-T10 (soak-detectors-spec.md; RED on c9a7edae8). With compute-once on,
		// the hook's GpuAttribution::Watch(params->dispatch) replaced the renderer's own dispatch callback on rr->dp for the rest
		// of the frame, so the passes after the hook never reached PassTimerHook (its timer rows and the chained callback). One
		// pl_render_image on the real libplacebo-388 (WARP), no stub of the callback path: the hook's pass and at least one pass
		// after it reach PassTimerHook, every pass the attribution noted came through it, and only the hook's pass is the hook's.
		TEST_METHOD(SoakDetB10PassesAfterTheOcclusionMaskStillReachThePassTimerHook)
		{
			struct ComputeOnceOn
			{
				int prevFlag;
				ComputeOnceOn()
					: prevFlag(ComputeOnce::detail::Flag<void>::value.load(std::memory_order_relaxed))
				{
					ComputeOnce::SetEnabled(true);
					ComputeOnce::Global().Reset();
					GpuAttribution::Global().Reset();
				}
				~ComputeOnceOn()
				{
					GpuAttribution::Global().Reset();
					ComputeOnce::Global().Reset();
					ComputeOnce::detail::Flag<void>::value.store(prevFlag, std::memory_order_relaxed);
				}
			} computeOnce;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			OcclusionMaskHookTestDetail::ScopedLogCapture logGuard(fixture, log);
			pl_gpu gpu = fixture.Gpu();
			const int srcW = 64, srcH = 32, outW = 128, outH = 64;
			pl_tex maskTex = MakeMaskTexture(gpu, 4, 2, { 65535, 0, 65535, 65535, 65535, 0, 65535, 65535 });
			OcclusionMaskHookTestDetail::PlTexGuard maskTexGuard(gpu, &maskTex);
			OcclusionMask::Hook mask;
			const pl_rect2df sourceCrop{ 0.0f, 0.0f, static_cast<float>(srcW), static_cast<float>(srcH) };
			const pl_rect2df targetCrop{ 0.0f, 0.0f, static_cast<float>(outW), static_cast<float>(outH) };
			mask.SetFrame(maskTex, sourceCrop, targetCrop);
			pl_fmt sourceFormat = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			pl_fmt targetFormat = nullptr;
			const auto caps = PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE;
			for (int i = 0; i < gpu->num_formats && !targetFormat; ++i)
			{
				pl_fmt f = gpu->formats[i];
				if (f->type == PL_FMT_UNORM && f->num_components == 4 && f->component_depth[0] == 10 &&
					f->texel_size == 4 && (f->caps & caps) == caps && f->host_bits[0] == 10)
					targetFormat = f;
			}
			Assert::IsNotNull(sourceFormat);
			Assert::IsNotNull(targetFormat);
			std::vector<float> texels(static_cast<size_t>(srcW) * srcH * 4, 0.5f);
			pl_tex_params sp{};
			sp.w = srcW;
			sp.h = srcH;
			sp.format = sourceFormat;
			sp.sampleable = true;
			sp.initial_data = texels.data();
			pl_tex source = pl_tex_create(gpu, &sp);
			OcclusionMaskHookTestDetail::PlTexGuard sourceGuard(gpu, &source);
			pl_tex_params tp{};
			tp.w = outW;
			tp.h = outH;
			tp.format = targetFormat;
			tp.renderable = true;
			tp.host_readable = true;
			tp.blit_dst = true;
			pl_tex target = pl_tex_create(gpu, &tp);
			OcclusionMaskHookTestDetail::PlTexGuard targetGuard(gpu, &target);
			Assert::IsNotNull(source);
			Assert::IsNotNull(target);
			pl_frame image = TargetLutGpuFixture::MakeRgbFrame(source);
			image.crop = sourceCrop;
			pl_frame output = TargetLutGpuFixture::MakeRgbFrame(target);
			output.repr.levels = PL_COLOR_LEVELS_LIMITED;
			output.repr.bits.sample_depth = 10;
			output.repr.bits.color_depth = 8;
			output.repr.bits.bit_shift = 2;
			output.crop = targetCrop;

			// The host's chain: PassTimerHook in front, then the callback it found (here a recorder of each pass it forwards).
			struct Seen
			{
				std::vector<std::string> passes;
				static void Record(void* priv, const struct pl_render_info* info)
				{
					const char* d = info && info->pass && info->pass->shader ? info->pass->shader->description : nullptr;
					static_cast<Seen*>(priv)->passes.push_back(d ? d : "(no description)");
				}
			} seen;
			pl_render_params params = pl_render_fast_params;
			params.dither_params = nullptr;
			params.error_diffusion = nullptr;
			const pl_hook* hooks[1] = { mask.Get() };
			params.hooks = hooks;
			params.num_hooks = 1;
			params.info_callback = &Seen::Record;
			params.info_priv = &seen;
			PassTimerHook::Hook timer;
			Assert::IsTrue(timer.BeginFrame(), L"compute-once on: the refresh is timed");
			timer.Install(params);
			Assert::IsTrue(params.info_callback == &PassTimerHook::Hook::Callback, L"PassTimerHook is in front of the chain");
			Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &output, &params));
			pl_gpu_finish(gpu);

			Assert::AreEqual(1ull, mask.Applied(), L"the hook ran its pass");
			Assert::AreEqual(0ull, mask.Failed());
			std::string list;
			size_t hookAt = seen.passes.size();
			for (size_t i = 0; i < seen.passes.size(); ++i)
			{
				list += seen.passes[i] + " | ";
				if (hookAt == seen.passes.size() && seen.passes[i].find("VideoProcessor occlusion mask") != std::string::npos)
					hookAt = i;
			}
			const std::wstring passes(list.begin(), list.end());
			Assert::IsTrue(hookAt < seen.passes.size(), (L"the hook's pass reached PassTimerHook: " + passes).c_str());
			Assert::IsTrue(seen.passes.size() > hookAt + 1, (L"a pass after the hook reached PassTimerHook: " + passes).c_str());
			const GpuAttribution::Registry& g = GpuAttribution::Global();
			Assert::AreEqual<uint64_t>(seen.passes.size(), g.Passes(),
				(L"every attributed pass came through PassTimerHook (no hijacked dispatch callback): " + passes).c_str());
			uint64_t maskPasses = 0;
			for (const GpuAttribution::OwnerRow& o : g.Owners())
				if (o.owner == "occlusion_mask")
					maskPasses = o.passes;
			Assert::AreEqual<uint64_t>(1, maskPasses, L"only the hook's own pass is charged to occlusion_mask");

			pl_tex_destroy(gpu, &source);
			pl_tex_destroy(gpu, &target);
			pl_tex_destroy(gpu, &maskTex);
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}
		// GAP-18 (Batch-3 b5bace9f): OcclusionMask::Hook flipped targetCrop across BOTH !cropSized (128x64 output
		// texture with flipped targetCrop {112, 56, 16, 8} vs unflipped negative control {16, 8, 112, 56}) and
		// cropSized (64x32 texture with flipped targetCrop {64, 32, 0, 0} and reversed nlsDomain {64, 32, 0, 0}),
		// plus end-to-end pl_render_image PL_HOOK_OUTPUT verification with clean libplacebo log.
		BEGIN_TEST_METHOD_ATTRIBUTE(Gap18OcclusionMaskFlippedTargetCropAndReversedNlsDomain)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Gap18OcclusionMaskFlippedTargetCropAndReversedNlsDomain)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			OcclusionMaskHookTestDetail::ScopedLogCapture logGuard(fixture, log);
			pl_gpu gpu = fixture.Gpu();

			struct PlDispatchGuard
			{
				pl_dispatch dp = nullptr;
				explicit PlDispatchGuard(pl_dispatch d) : dp(d) {}
				PlDispatchGuard(const PlDispatchGuard&) = delete;
				PlDispatchGuard& operator=(const PlDispatchGuard&) = delete;
				~PlDispatchGuard() { if (dp) pl_dispatch_destroy(&dp); }
			} dispGuard(pl_dispatch_create(fixture.Log(), gpu));
			Assert::IsNotNull(dispGuard.dp, L"pl_dispatch required on WARP");

			const pl_fmt f32Fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, static_cast<enum pl_fmt_caps>(
				PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(f32Fmt, L"rgba32f format required on WARP");

			// 64x32 source (4x2 16px blocks): ONLY block (0, 0) is new (0); the other 7 blocks are seen (65535).
			const int srcW = 64, srcH = 32;
			pl_tex maskTex = MakeMaskTexture(gpu, 4, 2, { 0, 65535, 65535, 65535, 65535, 65535, 65535, 65535 });
			OcclusionMaskHookTestDetail::PlTexGuard maskTexGuard(gpu, &maskTex);
			Assert::IsNotNull(maskTex);

			auto runDirectHook = [&](int texW, int texH, const pl_rect2df& targetCrop, bool useReversedNls) -> std::vector<float>
			{
				std::vector<float> inTexels(static_cast<size_t>(texW) * texH * 4u, 0.5f);
				for (size_t i = 3; i < inTexels.size(); i += 4u)
					inTexels[i] = 1.0f;
				pl_tex_params ip{};
				ip.w = texW; ip.h = texH; ip.format = f32Fmt; ip.sampleable = true; ip.initial_data = inTexels.data();
				pl_tex inTex = pl_tex_create(gpu, &ip);
				OcclusionMaskHookTestDetail::PlTexGuard inGuard(gpu, &inTex);
				Assert::IsNotNull(inTex);

				pl_tex_params op{};
				op.w = texW; op.h = texH; op.format = f32Fmt; op.sampleable = true; op.storable = true; op.host_readable = true;
				pl_tex outTex = pl_tex_create(gpu, &op);
				OcclusionMaskHookTestDetail::PlTexGuard outGuard(gpu, &outTex);
				Assert::IsNotNull(outTex);

				const pl_rect2df sourceCrop{ 0.0f, 0.0f, float(srcW), float(srcH) };
				OcclusionMask::Hook mask;
				mask.SetFrame(maskTex, sourceCrop, targetCrop);
				if (useReversedNls)
				{
					const std::map<std::string, std::string> rule = {
						{ "strength", "1" }, { "curve", "2" }, { "geometry", "0" }, { "center_protection", "0.35" }
					};
					const NlsMaskMapping::Mapping mapping = NlsMaskMapping::FromParameters(rule, 1.33, false, false);
					Assert::IsTrue(mapping.valid);
					mask.SetNls(mapping, pl_rect2df{ float(srcW), float(srcH), 0.0f, 0.0f });
				}

				pl_hook_params hp{};
				hp.gpu = gpu;
				hp.dispatch = dispGuard.dp;
				hp.tex = inTex;
				hp.priv = &outTex;
				hp.get_tex = [](void* priv, int w, int h) -> pl_tex {
					pl_tex t = *static_cast<pl_tex*>(priv);
					return (t && t->params.w == w && t->params.h == h) ? t : nullptr;
				};
				const pl_hook* h = mask.Get();
				const pl_hook_res res = h->hook(h->priv, &hp);
				pl_gpu_finish(gpu);
				Assert::IsFalse(res.failed, L"GAP-18: OcclusionMask::Hook direct execution must succeed");
				Assert::IsTrue(res.output == PL_HOOK_SIG_TEX && res.tex == outTex);
				Assert::AreEqual(1ull, mask.Applied());
				Assert::AreEqual(0ull, mask.Failed());

				std::vector<float> rgba(static_cast<size_t>(texW) * texH * 4u, -1.0f);
				pl_tex_transfer_params dl{};
				dl.tex = outTex;
				dl.ptr = rgba.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				return rgba;
			};

			// 1. !cropSized (128x64 output texture, targetW=96 != 128, targetH=48 != 64) with flipped targetCrop {112, 56, 16, 8}:
			//    source block (0, 0) (new=0) maps to bottom-right [88..112) x [32..56).
			const std::vector<float> nonCropFlipped = runDirectHook(128, 64, { 112.0f, 56.0f, 16.0f, 8.0f }, false);
			Assert::AreEqual(0.0f, nonCropFlipped[(44u * 128u + 100u) * 4u + 3u], 1e-3f,
				L"GAP-18 (!cropSized): flipped targetCrop maps block (0,0) (new=0) to bottom-right (100,44)");
			Assert::AreEqual(1.0f, nonCropFlipped[(20u * 128u + 28u) * 4u + 3u], 1e-3f,
				L"GAP-18 (!cropSized): flipped targetCrop maps block (3,1) (seen=1) to top-left (28,20)");
			Assert::AreEqual(1.0f, nonCropFlipped[(20u * 128u + 100u) * 4u + 3u], 1e-3f,
				L"GAP-18 (!cropSized): flipped targetCrop maps block (0,1) (seen=1) to top-right (100,20)");
			Assert::AreEqual(1.0f, nonCropFlipped[(44u * 128u + 28u) * 4u + 3u], 1e-3f,
				L"GAP-18 (!cropSized): flipped targetCrop maps block (3,0) (seen=1) to bottom-left (28,44)");
			Assert::AreEqual(1.0f, nonCropFlipped[(4u * 128u + 4u) * 4u + 3u], 1e-3f,
				L"GAP-18 (!cropSized): outside dstRect bar pixel (4,4) keeps alpha == 1.0");

			// 2. !cropSized negative control: unflipped targetCrop {16, 8, 112, 56} maps block (0, 0) to top-left [16..40) x [8..32).
			const std::vector<float> nonCropUnflipped = runDirectHook(128, 64, { 16.0f, 8.0f, 112.0f, 56.0f }, false);
			Assert::AreEqual(0.0f, nonCropUnflipped[(20u * 128u + 28u) * 4u + 3u], 1e-3f,
				L"GAP-18 negative control (!cropSized): unflipped targetCrop maps block (0,0) to top-left (28,20)");
			Assert::AreEqual(1.0f, nonCropUnflipped[(44u * 128u + 100u) * 4u + 3u], 1e-3f,
				L"GAP-18 negative control (!cropSized): unflipped targetCrop maps block (3,1) to bottom-right (100,44)");

			// 3. cropSized (64x32 texture, targetW=64 == w, targetH=32 == h) with flipped targetCrop {64, 32, 0, 0}
			//    and reversed nlsDomain {64, 32, 0, 0}: block (0, 0) maps to bottom-right [48..64) x [16..32).
			const std::vector<float> cropFlippedNls = runDirectHook(64, 32, { 64.0f, 32.0f, 0.0f, 0.0f }, true);
			Assert::AreEqual(0.0f, cropFlippedNls[(24u * 64u + 58u) * 4u + 3u], 1e-3f,
				L"GAP-18 (cropSized + reversed nlsDomain): block (0,0) maps to bottom-right (58,24)");
			Assert::AreEqual(1.0f, cropFlippedNls[(8u * 64u + 6u) * 4u + 3u], 1e-3f,
				L"GAP-18 (cropSized + reversed nlsDomain): block (3,1) maps to top-left (6,8)");
			Assert::AreEqual(1.0f, cropFlippedNls[(8u * 64u + 58u) * 4u + 3u], 1e-3f,
				L"GAP-18 (cropSized + reversed nlsDomain): block (0,1) maps to top-right (58,8)");
			Assert::AreEqual(1.0f, cropFlippedNls[(24u * 64u + 6u) * 4u + 3u], 1e-3f,
				L"GAP-18 (cropSized + reversed nlsDomain): block (3,0) maps to bottom-left (6,24)");

			// 4. End-to-end pl_render_image PL_HOOK_OUTPUT integration check with flipped targetCrop {64, 32, 0, 0}
			//    and reversed nlsDomain {64, 32, 0, 0}, using pl_dispatch_compute_params AlphaTap.
			{
				std::vector<float> srcTexels(static_cast<size_t>(srcW) * srcH * 4u, 0.5f);
				for (size_t i = 3; i < srcTexels.size(); i += 4u) srcTexels[i] = 1.0f;
				pl_tex_params sp{};
				sp.w = srcW; sp.h = srcH; sp.format = f32Fmt; sp.sampleable = true; sp.initial_data = srcTexels.data();
				pl_tex source = pl_tex_create(gpu, &sp);
				OcclusionMaskHookTestDetail::PlTexGuard sourceGuard(gpu, &source);
				Assert::IsNotNull(source);

				pl_tex_params tp{};
				tp.w = srcW; tp.h = srcH; tp.format = f32Fmt; tp.renderable = true; tp.host_readable = true; tp.blit_dst = true;
				pl_tex target = pl_tex_create(gpu, &tp);
				OcclusionMaskHookTestDetail::PlTexGuard targetGuard(gpu, &target);
				Assert::IsNotNull(target);

				struct DynamicAlphaTap
				{
					pl_gpu gpu = nullptr;
					pl_fmt fmt = nullptr;
					pl_tex dst = nullptr;
					bool captured = false;
					~DynamicAlphaTap() { if (gpu && dst) pl_tex_destroy(gpu, &dst); }
					static pl_hook_res Run(void* priv, const pl_hook_params* params)
					{
						auto* self = static_cast<DynamicAlphaTap*>(priv);
						pl_hook_res none{};
						none.output = PL_HOOK_SIG_NONE;
						if (!params || !params->tex || !params->dispatch || !self->gpu || !self->fmt)
							return none;
						if (self->dst)
							pl_tex_destroy(self->gpu, &self->dst);
						pl_tex_params cp{};
						cp.w = params->tex->params.w;
						cp.h = params->tex->params.h;
						cp.format = self->fmt;
						cp.storable = true;
						cp.host_readable = true;
						self->dst = pl_tex_create(self->gpu, &cp);
						if (!self->dst)
							return none;
						pl_shader_desc descs[2]{};
						descs[0].desc.name = "src";
						descs[0].desc.type = PL_DESC_SAMPLED_TEX;
						descs[0].binding.object = params->tex;
						descs[0].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
						descs[1].desc.name = "dst";
						descs[1].desc.type = PL_DESC_STORAGE_IMG;
						descs[1].desc.access = PL_DESC_ACCESS_WRITEONLY;
						descs[1].binding.object = self->dst;
						pl_custom_shader custom{};
						custom.description = "gap18 occlusion mask alpha tap";
						custom.body =
							"ivec2 q = ivec2(gl_GlobalInvocationID.xy);\n"
							"if (q.x < imageSize(dst).x && q.y < imageSize(dst).y)\n"
							"    imageStore(dst, q, texelFetch(src, q, 0));\n";
						custom.input = PL_SHADER_SIG_NONE;
						custom.output = PL_SHADER_SIG_NONE;
						custom.descriptors = descs;
						custom.num_descriptors = 2;
						custom.compute = true;
						custom.compute_group_size[0] = 16;
						custom.compute_group_size[1] = 16;
						pl_shader sh = pl_dispatch_begin(params->dispatch);
						if (pl_shader_custom(sh, &custom))
						{
							pl_dispatch_compute_params comp{};
							comp.shader = &sh;
							comp.dispatch_size[0] = (self->dst->params.w + 15) / 16;
							comp.dispatch_size[1] = (self->dst->params.h + 15) / 16;
							comp.dispatch_size[2] = 1;
							self->captured = pl_dispatch_compute(params->dispatch, &comp);
						}
						else
						{
							pl_dispatch_abort(params->dispatch, &sh);
						}
						return none;
					}
				} tap{ gpu, f32Fmt, nullptr, false };

				const pl_rect2df sourceCrop{ 0.0f, 0.0f, float(srcW), float(srcH) };
				const pl_rect2df flippedTargetCrop{ float(srcW), float(srcH), 0.0f, 0.0f };
				OcclusionMask::Hook mask;
				mask.SetFrame(maskTex, sourceCrop, flippedTargetCrop);
				const std::map<std::string, std::string> rule = {
					{ "strength", "1" }, { "curve", "2" }, { "geometry", "0" }, { "center_protection", "0.35" }
				};
				const NlsMaskMapping::Mapping mapping = NlsMaskMapping::FromParameters(rule, 1.33, false, false);
				Assert::IsTrue(mapping.valid);
				mask.SetNls(mapping, flippedTargetCrop);

				pl_hook tapHook{};
				tapHook.stages = PL_HOOK_OUTPUT;
				tapHook.input = PL_HOOK_SIG_TEX;
				tapHook.priv = &tap;
				tapHook.hook = &DynamicAlphaTap::Run;
				tapHook.signature = 0x5650474150313854ull;

				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(source);
				image.crop = sourceCrop;
				pl_frame output = TargetLutGpuFixture::MakeRgbFrame(target);
				output.crop = flippedTargetCrop;
				pl_render_params rp = pl_render_fast_params;
				rp.dither_params = nullptr;
				rp.error_diffusion = nullptr;
				const pl_hook* hooks[2] = { mask.Get(), &tapHook };
				rp.hooks = hooks;
				rp.num_hooks = 2;
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &output, &rp));
				pl_gpu_finish(gpu);
				Assert::IsTrue(tap.captured && tap.dst != nullptr, L"GAP-18: AlphaTap captured PL_HOOK_OUTPUT");
				Assert::AreEqual(srcW, tap.dst->params.w);
				Assert::AreEqual(srcH, tap.dst->params.h);
				std::vector<float> rendered(static_cast<size_t>(srcW) * srcH * 4u, -1.0f);
				pl_tex_transfer_params dl{};
				dl.tex = tap.dst;
				dl.ptr = rendered.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				Assert::AreEqual(0.0f, rendered[(24u * 64u + 58u) * 4u + 3u], 1e-3f,
					L"GAP-18 (pl_render_image): flipped targetCrop places block (0,0) at bottom-right (58,24)");
				Assert::AreEqual(1.0f, rendered[(8u * 64u + 6u) * 4u + 3u], 1e-3f,
					L"GAP-18 (pl_render_image): flipped targetCrop places block (3,1) at top-left (6,8)");
			}

			logGuard.Stop();
			AssertCleanLibplaceboLog(log);
		}
	};
}
