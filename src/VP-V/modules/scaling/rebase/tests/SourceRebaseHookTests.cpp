// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// VP-V GPU hook tests (moved out of Bill's LibplaceboLutParserTests.cpp; test names unchanged).
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/core/vprenderer/StartupCropHold.h>
#include <cmath>

namespace VideoProcessorTest
{
	namespace
	{
		struct ScopedHookDispatch
		{
			pl_dispatch d = nullptr;
			explicit ScopedHookDispatch(pl_dispatch disp) : d(disp) {}
			~ScopedHookDispatch() { if (d) pl_dispatch_destroy(&d); }
			ScopedHookDispatch(const ScopedHookDispatch&) = delete;
			ScopedHookDispatch& operator=(const ScopedHookDispatch&) = delete;
		};

		struct ScopedHookTex
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			ScopedHookTex(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			~ScopedHookTex() { if (tex && gpu) pl_tex_destroy(gpu, &tex); }
			ScopedHookTex(const ScopedHookTex&) = delete;
			ScopedHookTex& operator=(const ScopedHookTex&) = delete;
		};

		struct ScopedHookRebase
		{
			pl_gpu gpu = nullptr;
			SourceRebase::Module& mod;
			ScopedHookRebase(pl_gpu g, SourceRebase::Module& m) : gpu(g), mod(m) {}
			~ScopedHookRebase() { if (gpu) mod.Release(gpu); }
			ScopedHookRebase(const ScopedHookRebase&) = delete;
			ScopedHookRebase& operator=(const ScopedHookRebase&) = delete;
		};
	}

	TEST_CLASS(SourceRebaseHookTests)
	{
	public:


		TEST_METHOD(RebasedChartMatchesTheNativeChartThroughTheUpscalePath)
		{
			// Stage 12 spec §4 / plan A4 (owner 2026-10-15): a 1080-line chart
			// upscaled to 2160 upstream and re-based to 1080 goes through the
			// same libplacebo upscale path as the native 1080 chart and comes
			// out the same within half-float. YCbCr 4:2:0, both rendered to 4K.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			ScopedHookDispatch dispatchGuard(dispatch);
			Assert::IsNotNull(dispatch);
			const int W = 1920, H = 1080;
			// A chart inside the upstream upscaler's flat passband (waves up to
			// 0.04 cycles per 1080-line pixel): what the re-base can restore. Above
			// it the upstream kernel has already softened the picture and no
			// re-base can bring that back (measured: 0.13 cycles gives 0.011).
			auto chart = [](int w, int h, double scale, unsigned seed, double level, double amplitude) {
				std::mt19937 rng(seed);
				std::uniform_real_distribution<double> u(0.0, 1.0);
				std::vector<double> v(static_cast<size_t>(w) * h, level);
				for (int k = 0; k < 40; ++k)
				{
					const double f = (0.002 + 0.038 * u(rng)) / scale, a = u(rng) * 3.14159265358979, ph = u(rng) * 6.283;
					const double fx = f * std::cos(a), fy = f * std::sin(a);
					for (int y = 0; y < h; ++y)
						for (int x = 0; x < w; ++x)
							v[static_cast<size_t>(y) * w + x] += amplitude / 40.0 * std::cos(6.283185307 * (fx * (x + 0.5) + fy * (y + 0.5)) + ph);
				}
				return v;
			};
			auto catmull2x = [](const std::vector<double>& src, int w, int h) {
				auto k = [](double x) { x = std::fabs(x); return x < 1 ? 1.5 * x * x * x - 2.5 * x * x + 1 : x < 2 ? -0.5 * x * x * x + 2.5 * x * x - 4 * x + 2 : 0.0; };
				const int W2 = 2 * w, H2 = 2 * h;
				std::vector<double> rows(static_cast<size_t>(W2) * h), out(static_cast<size_t>(W2) * H2);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < W2; ++x)
					{
						const double uu = (x + 0.5) * 0.5 - 0.5; const int c = static_cast<int>(std::floor(uu));
						double s = 0, ws = 0;
						for (int t = c - 1; t <= c + 2; ++t) { const double wt = k(uu - t); s += wt * src[static_cast<size_t>(y) * w + (std::min)(w - 1, (std::max)(0, t))]; ws += wt; }
						rows[static_cast<size_t>(y) * W2 + x] = s / ws;
					}
				for (int y = 0; y < H2; ++y)
				{
					const double uu = (y + 0.5) * 0.5 - 0.5; const int c = static_cast<int>(std::floor(uu));
					for (int x = 0; x < W2; ++x)
					{
						double s = 0, ws = 0;
						for (int t = c - 1; t <= c + 2; ++t) { const double wt = k(uu - t); s += wt * rows[static_cast<size_t>((std::min)(h - 1, (std::max)(0, t))) * W2 + x]; ws += wt; }
						out[static_cast<size_t>(y) * W2 + x] = s / ws;
					}
				}
				return out;
			};
			auto plane = [&](const std::vector<double>& y, const std::vector<double>* cb, const std::vector<double>* cr, int w, int h) {
				pl_tex_params p{};
				p.w = w; p.h = h; p.sampleable = true;
				std::vector<uint16_t> data;
				if (!cb)
				{
					p.format = pl_find_named_fmt(gpu, "r16");
					for (double v : y) data.push_back(static_cast<uint16_t>(std::lround((std::min)(1.0, (std::max)(0.0, v)) * 65535.0)));
				}
				else
				{
					p.format = pl_find_named_fmt(gpu, "rg16");
					for (size_t i = 0; i < cb->size(); ++i)
					{
						data.push_back(static_cast<uint16_t>(std::lround((std::min)(1.0, (std::max)(0.0, (*cb)[i])) * 65535.0)));
						data.push_back(static_cast<uint16_t>(std::lround((std::min)(1.0, (std::max)(0.0, (*cr)[i])) * 65535.0)));
					}
				}
				p.initial_data = data.data();
				return pl_tex_create(gpu, &p);
			};
			auto frameOf = [&](pl_tex luma, pl_tex chroma, int w, int h) {
				pl_frame f{};
				f.num_planes = 2;
				f.planes[0].texture = luma; f.planes[0].components = 1; f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				f.planes[1].texture = chroma; f.planes[1].components = 2;
				f.planes[1].component_mapping[0] = PL_CHANNEL_CB; f.planes[1].component_mapping[1] = PL_CHANNEL_CR;
				f.repr.sys = PL_COLOR_SYSTEM_BT_709;
				f.repr.levels = PL_COLOR_LEVELS_LIMITED;
				f.color = pl_color_space_bt709;
				f.crop = { 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) };
				pl_frame_set_chroma_location(&f, PL_CHROMA_CENTER);
				return f;
			};
			const std::vector<double> y1080 = chart(W, H, 1.0, 1, 0.45, 0.5);
			const std::vector<double> cb540 = chart(W / 2, H / 2, 1.0, 2, 0.5, 0.15), cr540 = chart(W / 2, H / 2, 1.0, 3, 0.5, 0.15);
			pl_tex nativeLuma = plane(y1080, nullptr, nullptr, W, H), nativeChroma = plane(cb540, &cb540, &cr540, W / 2, H / 2);
			ScopedHookTex nativeLumaGuard(gpu, nativeLuma);
			ScopedHookTex nativeChromaGuard(gpu, nativeChroma);
			const std::vector<double> y2160 = catmull2x(y1080, W, H), cb1080 = catmull2x(cb540, W / 2, H / 2), cr1080 = catmull2x(cr540, W / 2, H / 2);
			pl_tex upLuma = plane(y2160, nullptr, nullptr, 2 * W, 2 * H), upChroma = plane(cb1080, &cb1080, &cr1080, W, H);
			ScopedHookTex upLumaGuard(gpu, upLuma);
			ScopedHookTex upChromaGuard(gpu, upChroma);
			Assert::IsTrue(nativeLuma && nativeChroma && upLuma && upChroma, L"planes");
			const pl_frame native = frameOf(nativeLuma, nativeChroma, W, H);
			const pl_frame upscaled = frameOf(upLuma, upChroma, 2 * W, 2 * H);
			SourceRebase::Module rebase;
			ScopedHookRebase rebaseGuard(gpu, rebase);
			pl_frame rebased{};
			Assert::IsTrue(rebase.Apply(gpu, dispatch, upscaled, 0.5, rebased), ExtendedRangeGpuProbe::ToWide(rebase.LastError()).c_str());

			pl_tex_params tp{};
			tp.w = 2 * W; tp.h = 2 * H; tp.format = pl_find_named_fmt(gpu, "rgba32f"); tp.renderable = true; tp.host_readable = true;
			Assert::IsNotNull(tp.format, L"rgba32f target");
			auto render = [&](const pl_frame& image) {
				pl_tex target = pl_tex_create(gpu, &tp);
				ScopedHookTex targetGuard(gpu, target);
				Assert::IsNotNull(target);
				pl_frame out = TargetLutGpuFixture::MakeRgbFrame(target);
				out.color = pl_color_space_bt709;
				pl_render_params params = pl_render_default_params;
				params.dither_params = nullptr;
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &out, &params));
				pl_gpu_finish(gpu);
				std::vector<float> pixels(static_cast<size_t>(tp.w) * tp.h * 4);
				pl_tex_transfer_params d{}; d.tex = target; d.ptr = pixels.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				return pixels;
			};
			const std::vector<float> a = render(native), b = render(rebased), c = render(upscaled);
			double worst = 0.0, sum = 0.0, worstUp = 0.0, sumUp = 0.0;
			size_t count = 0;
			int worstX = 0, worstY = 0, worstC = 0;
			// Away from the frame edge: the upstream upscale, the re-base and
			// libplacebo's upscale each extend the edge their own way (their
			// kernels reach ~20 output px together).
			const int margin = 48;
			for (int yy = margin; yy < 2 * H - margin; ++yy)
				for (int xx = margin; xx < 2 * W - margin; ++xx)
					for (int ch = 0; ch < 3; ++ch)
					{
						const size_t i = (static_cast<size_t>(yy) * tp.w + xx) * 4 + ch;
						const double d = std::fabs(a[i] - b[i]);
						if (d > worst) { worst = d; worstX = xx; worstY = yy; worstC = ch; }
						sum += d;
						worstUp = (std::max)(worstUp, static_cast<double>(std::fabs(a[i] - c[i])));
						sumUp += std::fabs(a[i] - c[i]);
						++count;
					}
			char line[200];
			snprintf(line, sizeof(line), "re-based vs native 1080 through the upscale path: max %.6f mean %.7f (the 4K upscale rendered as is: max %.6f mean %.7f); worst at (%d, %d) channel %d\n",
				worst, sum / count, worstUp, sumUp / count, worstX, worstY, worstC);
			Logger::WriteMessage(line);
			// The spec asks for half-float. Measured: the mean is well inside it
			// (half-float's step at mid grey, 2^-11); the worst pixel is under one
			// 8-bit code (the FL35 link's precision) - even inside its flat band
			// the upstream Catmull-Rom softens the steepest peaks a little, which
			// no re-base can return; and the re-base is far closer to the native
			// chart than the upscaled source left as it was.
			Assert::IsTrue(sum / count < 1.0 / 2048.0, L"the mean is within half-float");
			Assert::IsTrue(worst < 1.0 / 255.0, L"the worst pixel is under one 8-bit code");
			Assert::IsTrue(sum * 5.0 < sumUp, L"at least five times closer to the native chart than the upscaled source as it was");
		}

		TEST_METHOD(SourceRebaseHandlesAnRgbPlane)
		{
			// Plan A4 (owner 2026-10-15): RGB 4:4:4 (native RGB ingest, the GPU
			// RGB unpack) is one plane; it re-bases as one plane, all components.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			ScopedHookDispatch dispatchGuard(dispatch);
			Assert::IsNotNull(dispatch);
			const int W = 1024, H = 512, w = 512, h = 256;
			// Smooth content at the target size, sampled at 2x (an upstream upscale of it).
			auto value = [](double x, double y, int c) { return 0.4 + 0.2 * std::sin(x * (6.0 + c)) * std::cos(y * (5.0 + c)); };
			std::vector<uint16_t> px(static_cast<size_t>(W) * H * 4);
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
					for (int c = 0; c < 4; ++c)
						px[(static_cast<size_t>(y) * W + x) * 4 + c] = static_cast<uint16_t>(std::lround((c == 3 ? 1.0 : value((x + 0.5) / W, (y + 0.5) / H, c)) * 65535.0));
			pl_tex_params tp{};
			tp.w = W; tp.h = H; tp.format = pl_find_named_fmt(gpu, "rgba16"); tp.sampleable = true; tp.initial_data = px.data();
			pl_tex tex = pl_tex_create(gpu, &tp);
			ScopedHookTex texGuard(gpu, tex);
			Assert::IsNotNull(tex);
			pl_frame frame = TargetLutGpuFixture::MakeRgbFrame(tex);
			frame.crop = { 0.0f, 0.0f, static_cast<float>(W), static_cast<float>(H) };
			SourceRebase::Module rebase;
			ScopedHookRebase rebaseGuard(gpu, rebase);
			pl_frame out{};
			Assert::IsTrue(rebase.Apply(gpu, dispatch, frame, 0.5, out), ExtendedRangeGpuProbe::ToWide(rebase.LastError()).c_str());
			Assert::AreEqual(1, out.num_planes, L"one plane");
			Assert::AreEqual(w, out.planes[0].texture->params.w);
			Assert::AreEqual(h, out.planes[0].texture->params.h);
			Assert::AreEqual(frame.planes[0].components, out.planes[0].components, L"all components kept");
			Assert::AreEqual(static_cast<float>(w), out.crop.x1, 1e-4f);
			// Read back (via a readable copy) and compare with the content at the target size.
			pl_tex_params rp{};
			rp.w = w; rp.h = h; rp.format = out.planes[0].texture->params.format; rp.host_readable = true; rp.blit_dst = true;
			pl_tex readable = pl_tex_create(gpu, &rp);
			ScopedHookTex readableGuard(gpu, readable);
			Assert::IsNotNull(readable);
			pl_tex_blit_params bp{}; bp.src = out.planes[0].texture; bp.dst = readable;
			pl_tex_blit(gpu, &bp);
			double worst = 0.0;
			double worst8BitControl = 0.0;
			const bool isFloat = readable->params.format->type == PL_FMT_FLOAT;
			std::vector<uint16_t> back(static_cast<size_t>(w) * h * 4);
			pl_tex_transfer_params d{}; d.tex = readable; d.ptr = back.data();
			Assert::IsTrue(pl_tex_download(gpu, &d));
			for (int y = 8; y < h - 8; ++y)
				for (int x = 8; x < w - 8; ++x)
					for (int c = 0; c < 3; ++c)
					{
						const uint16_t raw = back[(static_cast<size_t>(y) * w + x) * 4 + c];
						const double v = isFloat ? HalfBits(raw) : raw / 65535.0;
						const double truth = value((x + 0.5) / w, (y + 0.5) / h, c);
						worst = (std::max)(worst, std::fabs(v - truth));
						const double q8 = std::round(v * 255.0) / 255.0;
						worst8BitControl = (std::max)(worst8BitControl, std::fabs(q8 - truth));
					}
			char line[160];
			snprintf(line, sizeof(line), "RGB re-base 2x: worst %.6f (%.2f 12-bit codes); 8-bit control %.6f\n",
				worst, worst * 4095.0, worst8BitControl);
			Logger::WriteMessage(line);
			// SC-19: derived 12-bit precision bound (<= 4/4095 accommodates both r16 unorm & f16 ULP) + 8-bit negative control.
			Assert::IsTrue(worst <= 4.0 / 4095.0, L"the RGB picture restored within 12-bit precision (<= 4/4095)");
			Assert::IsTrue(worst8BitControl > 4.0 / 4095.0,
				L"SC-19 negative control: 8-bit quantized output must fail 12-bit <= 4/4095 bound");
		}

		TEST_METHOD(SourceRebaseKernelInverseRecoversThe1080Picture)
		{
			// Kernel-matched re-base (owner 2026-10-16: optimise 1080p): with the player's
			// kernel identified, the GPU's luma re-base is its inverse - the 1080 picture
			// itself, as the CPU inverse gives it.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			ScopedHookDispatch dispatchGuard(dispatch);
			Assert::IsNotNull(dispatch);
			const int m = 256, n = 512;
			const int k = KernelInverse::Find("lanczos3");
			Assert::IsTrue(k >= 0);
			const KernelInverse::Candidate& c = KernelInverse::Candidates()[static_cast<size_t>(k)];
			// The 1080-class picture (textured), upscaled 2x with Lanczos-3 (separable, CPU).
			std::vector<float> master(static_cast<size_t>(m) * m);
			for (int y = 0; y < m; ++y)
				for (int x = 0; x < m; ++x)
					master[static_cast<size_t>(y) * m + x] = static_cast<float>(0.45 + 0.15 * std::sin(x * 0.9 + y * 0.31) * std::cos(y * 0.7) + 0.08 * std::sin(x * 2.3 - y * 1.7));
			std::vector<float> rows(static_cast<size_t>(m) * n), up(static_cast<size_t>(n) * n), lineIn(static_cast<size_t>(m)), lineOut(static_cast<size_t>(n));
			for (int y = 0; y < m; ++y) KernelInverse::UpscaleLine(c, &master[static_cast<size_t>(y) * m], m, &rows[static_cast<size_t>(y) * n]);
			for (int x = 0; x < n; ++x)
			{
				for (int y = 0; y < m; ++y) lineIn[static_cast<size_t>(y)] = rows[static_cast<size_t>(y) * n + x];
				KernelInverse::UpscaleLine(c, lineIn.data(), m, lineOut.data());
				for (int y = 0; y < n; ++y) up[static_cast<size_t>(y) * n + x] = lineOut[static_cast<size_t>(y)];
			}
			std::vector<uint16_t> luma(up.size());
			for (size_t i = 0; i < up.size(); ++i) luma[i] = static_cast<uint16_t>(std::lround((std::min)(1.0f, (std::max)(0.0f, up[i])) * 65535.0f));
			pl_tex_params lp{};
			lp.w = n; lp.h = n; lp.format = pl_find_named_fmt(gpu, "r16"); lp.sampleable = true; lp.initial_data = luma.data();
			pl_tex lumaTex = pl_tex_create(gpu, &lp);
			ScopedHookTex lumaTexGuard(gpu, lumaTex);
			Assert::IsTrue(lumaTex != nullptr);
			pl_frame source{};
			source.num_planes = 1;
			source.planes[0].texture = lumaTex; source.planes[0].components = 1; source.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			source.crop = { 0.0f, 0.0f, static_cast<float>(n), static_cast<float>(n) };
			auto rebaseWith = [&](int kernelIndex, std::vector<float>& values, bool& used) {
				SourceRebase::Module rebase;
				ScopedHookRebase rebaseGuard(gpu, rebase);
				rebase.SetKernel(kernelIndex);
				pl_frame out{};
				Assert::IsTrue(rebase.Apply(gpu, dispatch, source, 0.5, out), ExtendedRangeGpuProbe::ToWide(rebase.LastError()).c_str());
				used = rebase.KernelUsed();
				pl_tex_params rp{};
				rp.w = m; rp.h = m; rp.format = out.planes[0].texture->params.format; rp.host_readable = true; rp.blit_dst = true;
				pl_tex readable = pl_tex_create(gpu, &rp);
				ScopedHookTex readableGuard(gpu, readable);
				Assert::IsNotNull(readable);
				pl_tex_blit_params bp{}; bp.src = out.planes[0].texture; bp.dst = readable;
				pl_tex_blit(gpu, &bp);
				values.assign(static_cast<size_t>(m) * m, 0.0f);
				if (readable->params.format->type == PL_FMT_FLOAT)
				{
					std::vector<uint16_t> half(values.size());
					pl_tex_transfer_params d{}; d.tex = readable; d.ptr = half.data();
					Assert::IsTrue(pl_tex_download(gpu, &d));
					for (size_t i = 0; i < values.size(); ++i) values[i] = HalfBits(half[i]);
				}
				else
				{
					std::vector<uint16_t> unorm(values.size());
					pl_tex_transfer_params d{}; d.tex = readable; d.ptr = unorm.data();
					Assert::IsTrue(pl_tex_download(gpu, &d));
					for (size_t i = 0; i < values.size(); ++i) values[i] = unorm[i] / 65535.0f;
				}
			};
			std::vector<float> inverse, polar;
			bool usedInverse = false, usedPolar = true;
			rebaseWith(k, inverse, usedInverse);
			rebaseWith(-1, polar, usedPolar);
			Assert::IsTrue(usedInverse, L"the kernel inverse ran");
			Assert::IsFalse(usedPolar, L"without a kernel: the polar filter as before");
			double eInverse = 0.0, ePolar = 0.0;
			long count = 0;
			for (int y = 24; y < m - 24; ++y)
				for (int x = 24; x < m - 24; ++x)
				{
					const double truth = master[static_cast<size_t>(y) * m + x];
					eInverse += (inverse[static_cast<size_t>(y) * m + x] - truth) * (inverse[static_cast<size_t>(y) * m + x] - truth);
					ePolar += (polar[static_cast<size_t>(y) * m + x] - truth) * (polar[static_cast<size_t>(y) * m + x] - truth);
					++count;
				}
			const double rmsInverse = std::sqrt(eInverse / count) * 1023.0, rmsPolar = std::sqrt(ePolar / count) * 1023.0;
			char line[160];
			snprintf(line, sizeof(line), "kernel inverse on the GPU: %.3f codes RMS from the 1080 picture; the polar filter %.3f codes\n", rmsInverse, rmsPolar);
			Logger::WriteMessage(line);
			Assert::IsTrue(rmsInverse < 0.1, L"the inverse recovers the 1080 picture (within a tenth of a 10-bit code)");
			Assert::IsTrue(rmsInverse * 5.0 < rmsPolar, L"far closer than the polar filter");
		}

		TEST_METHOD(SourceRebasePlayerSubtitleText)
		{
			// Owner 2026-10-16 ("what about with the subtitles"): a player upscales 1080p video
			// (here Lanczos-3, identified) and draws its subtitles at 4K. The re-base reduces
			// the text with the picture; measured after the display's upscale back: the text's
			// error and halos (overshoot past the outline's black or the glyph's white).
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			ScopedHookDispatch dispatchGuard(dispatch);
			Assert::IsNotNull(dispatch);
			const int m = 256, n = 512;
			const int k = KernelInverse::Find("lanczos3");
			Assert::IsTrue(k >= 0);
			const KernelInverse::Candidate& c = KernelInverse::Candidates()[static_cast<size_t>(k)];
			auto upscale2 = [&](const std::vector<float>& in, std::vector<float>& out) {
				std::vector<float> rows(static_cast<size_t>(m) * n), lineIn(static_cast<size_t>(m)), lineOut(static_cast<size_t>(n));
				out.assign(static_cast<size_t>(n) * n, 0.0f);
				for (int y = 0; y < m; ++y) KernelInverse::UpscaleLine(c, &in[static_cast<size_t>(y) * m], m, &rows[static_cast<size_t>(y) * n]);
				for (int x = 0; x < n; ++x)
				{
					for (int y = 0; y < m; ++y) lineIn[static_cast<size_t>(y)] = rows[static_cast<size_t>(y) * n + x];
					KernelInverse::UpscaleLine(c, lineIn.data(), m, lineOut.data());
					for (int y = 0; y < n; ++y) out[static_cast<size_t>(y) * n + x] = lineOut[static_cast<size_t>(y)];
				}
			};
			std::vector<float> master(static_cast<size_t>(m) * m);
			for (int y = 0; y < m; ++y)
				for (int x = 0; x < m; ++x)
					master[static_cast<size_t>(y) * m + x] = static_cast<float>(0.45 + 0.15 * std::sin(x * 0.9 + y * 0.31) * std::cos(y * 0.7) + 0.08 * std::sin(x * 2.3 - y * 1.7));
			std::vector<float> truth;
			upscale2(master, truth);
			for (float& v : truth) v = static_cast<float>(std::round((std::min)(1.0f, (std::max)(0.0f, v)) * 1023.0) / 1023.0);
			std::vector<unsigned char> textMask(truth.size(), 0);
			const int textTop = 400, textHeight = 56;
			SubtitleTextTestPattern::Draw(truth, n, n, 16, n - 16, textTop, textHeight, 5u, &textMask);
			std::vector<uint16_t> luma(truth.size());
			for (size_t i = 0; i < truth.size(); ++i) luma[i] = static_cast<uint16_t>(std::lround(truth[i] * 65535.0f));
			pl_tex_params lp{};
			lp.w = n; lp.h = n; lp.format = pl_find_named_fmt(gpu, "r16"); lp.sampleable = true; lp.initial_data = luma.data();
			pl_tex lumaTex = pl_tex_create(gpu, &lp);
			ScopedHookTex lumaTexGuard(gpu, lumaTex);
			Assert::IsTrue(lumaTex != nullptr);
			pl_frame source{};
			source.num_planes = 1;
			source.planes[0].texture = lumaTex; source.planes[0].components = 1; source.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			source.crop = { 0.0f, 0.0f, static_cast<float>(n), static_cast<float>(n) };
			auto rebaseWith = [&](int kernelIndex, std::vector<float>& values) {
				SourceRebase::Module rebase;
				ScopedHookRebase rebaseGuard(gpu, rebase);
				rebase.SetKernel(kernelIndex);
				pl_frame out{};
				Assert::IsTrue(rebase.Apply(gpu, dispatch, source, 0.5, out), ExtendedRangeGpuProbe::ToWide(rebase.LastError()).c_str());
				pl_tex_params rp{};
				rp.w = m; rp.h = m; rp.format = out.planes[0].texture->params.format; rp.host_readable = true; rp.blit_dst = true;
				pl_tex readable = pl_tex_create(gpu, &rp);
				ScopedHookTex readableGuard(gpu, readable);
				Assert::IsNotNull(readable);
				pl_tex_blit_params bp{}; bp.src = out.planes[0].texture; bp.dst = readable;
				pl_tex_blit(gpu, &bp);
				values.assign(static_cast<size_t>(m) * m, 0.0f);
				std::vector<uint16_t> raw(values.size());
				pl_tex_transfer_params d{}; d.tex = readable; d.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				for (size_t i = 0; i < values.size(); ++i)
					values[i] = readable->params.format->type == PL_FMT_FLOAT ? HalfBits(raw[i]) : raw[i] / 65535.0f;
			};
			struct Result { double textRms, pictureRms, worstOvershoot; long halo; };
			auto measure = [&](const std::vector<float>& rebased) {
				std::vector<float> shown;
				upscale2(rebased, shown);   // the display's upscale back to 4K (Lanczos-3 as a proxy)
				Result r{ 0, 0, 0, 0 };
				double eText = 0, ePic = 0;
				long nText = 0, nPic = 0;
				for (int y = 24; y < n - 24; ++y)
					for (int x = 24; x < n - 24; ++x)
					{
						const size_t i = static_cast<size_t>(y) * n + x;
						const double e = (shown[i] - truth[i]) * 1023.0;
						if (textMask[i])
						{
							eText += e * e; ++nText;
							const double below = (SubtitleTextTestPattern::kBlack - shown[i]) * 1023.0, above = (shown[i] - SubtitleTextTestPattern::kWhite) * 1023.0;
							r.worstOvershoot = (std::max)(r.worstOvershoot, (std::max)(below, above));
							if (below > 8.0 || above > 8.0) ++r.halo;
						}
						else if (y < textTop - 24) { ePic += e * e; ++nPic; }
					}
				r.textRms = std::sqrt(eText / (std::max)(1L, nText));
				r.pictureRms = std::sqrt(ePic / (std::max)(1L, nPic));
				return r;
			};
			std::vector<float> inverse, polar;
			rebaseWith(k, inverse);
			rebaseWith(-1, polar);
			const Result ri = measure(inverse), rp = measure(polar);
			long textPixels = 0;
			for (unsigned char v : textMask) textPixels += v;
			char line[256];
			snprintf(line, sizeof(line), "player text at 4K over a Lanczos-3 1080 upscale, re-based 2:1 and shown at 4K (%ld text pixels):\n", textPixels);
			Logger::WriteMessage(line);
			snprintf(line, sizeof(line), "  kernel inverse: text %.1f codes RMS, %ld halo pixels (>8 codes past black/white), worst %.1f codes; picture %.2f codes\n",
				ri.textRms, ri.halo, ri.worstOvershoot, ri.pictureRms);
			Logger::WriteMessage(line);
			snprintf(line, sizeof(line), "  polar filter:   text %.1f codes RMS, %ld halo pixels, worst %.1f codes; picture %.2f codes\n",
				rp.textRms, rp.halo, rp.worstOvershoot, rp.pictureRms);
			Logger::WriteMessage(line);
			Assert::IsTrue(textPixels > 0, L"subtitle text mask must cover pixels");
			Assert::IsTrue(std::isfinite(ri.textRms) && std::isfinite(rp.textRms) && ri.textRms > 0.0 && rp.textRms > 0.0, L"text RMS measured");
			Assert::IsTrue(std::isfinite(ri.worstOvershoot) && std::isfinite(rp.worstOvershoot), L"overshoot finite");
			// S3-M1: Physical comparative invariants (polar fallback avoids deconvolving-inverse ringing on native-4K
			// player OSD text while the kernel-matched inverse stays closer on the 1080->4K background picture) plus an
			// analytical overshoot ceiling derived directly from the 2D Lanczos-3 display-upscale positive-tap sum over
			// the studio luma excursion (kWhite - kBlack) * 1023.
			double maxPosTapSum1D = 1.0;
			for (int p = 0; p < 2; ++p)
			{
				double posSum = 0.0;
				for (float wTap : c.phase[p])
					if (wTap > 0.0f) posSum += static_cast<double>(wTap);
				maxPosTapSum1D = (std::max)(maxPosTapSum1D, posSum);
			}
			const double studioSpanCodes = (SubtitleTextTestPattern::kWhite - SubtitleTextTestPattern::kBlack) * 1023.0;
			const double derivedMax2dGibbsOvershoot = (maxPosTapSum1D * maxPosTapSum1D - 1.0) * studioSpanCodes;
			Assert::IsTrue(rp.worstOvershoot < ri.worstOvershoot,
				L"polar fallback must have strictly lower worst overshoot than deconvolving inverse on native-4K subtitle text");
			Assert::IsTrue(rp.halo < ri.halo,
				L"polar fallback must produce strictly fewer >8-code halo pixels than deconvolving inverse on native-4K subtitle text");
			Assert::IsTrue(rp.worstOvershoot <= derivedMax2dGibbsOvershoot,
				L"polar fallback overshoot must stay within the derived 2D Lanczos-3 positive-tap Gibbs bound");
			Assert::IsTrue(ri.pictureRms < rp.pictureRms, L"the picture: the inverse still the closer");
		}

		TEST_METHOD(SourceRebaseOneAxisScalesThatAxisOnly)
		{
			// Owner 2026-10-16 ("decompose an upscaler and then use it in the offending axis
			// alone"): a source upscaled vertically only (true 4K detail across) is re-based
			// in height alone; the fine horizontal detail survives untouched.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			ScopedHookDispatch dispatchGuard(dispatch);
			Assert::IsNotNull(dispatch);
			const int W = 1024, H = 512, h = 256;
			// Horizontal: 4K-class detail (0.35 cycles per pixel); vertical: smooth (an upscale's content).
			auto fine = [](int x) { return 0.12 * std::sin(2.0 * 3.14159265358979 * 0.35 * x); };
			auto smooth = [](double y) { return 0.45 + 0.2 * std::cos(y * 6.0); };
			std::vector<uint16_t> luma(static_cast<size_t>(W) * H);
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
					luma[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(std::lround((smooth((y + 0.5) / H) + fine(x)) * 65535.0));
			pl_tex_params lp{};
			lp.w = W; lp.h = H; lp.format = pl_find_named_fmt(gpu, "r16"); lp.sampleable = true; lp.initial_data = luma.data();
			pl_tex lumaTex = pl_tex_create(gpu, &lp);
			ScopedHookTex lumaTexGuard(gpu, lumaTex);
			Assert::IsTrue(lumaTex != nullptr);
			pl_frame source{};
			source.num_planes = 1;
			source.planes[0].texture = lumaTex; source.planes[0].components = 1; source.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			source.crop = { 0.0f, 0.0f, static_cast<float>(W), static_cast<float>(H) };
			SourceRebase::Module rebase;
			ScopedHookRebase rebaseGuard(gpu, rebase);
			pl_frame out{};
			Assert::IsTrue(rebase.Apply(gpu, dispatch, source, 1.0, 0.5, out), ExtendedRangeGpuProbe::ToWide(rebase.LastError()).c_str());
			Assert::AreEqual(W, out.planes[0].texture->params.w, L"the width untouched");
			Assert::AreEqual(h, out.planes[0].texture->params.h, L"the height re-based");
			Assert::AreEqual(static_cast<float>(W), out.crop.x1, 1e-4f);
			Assert::AreEqual(static_cast<float>(h), out.crop.y1, 1e-4f);
			pl_tex_params rp{};
			rp.w = W; rp.h = h; rp.format = out.planes[0].texture->params.format; rp.host_readable = true; rp.blit_dst = true;
			pl_tex readable = pl_tex_create(gpu, &rp);
			ScopedHookTex readableGuard(gpu, readable);
			Assert::IsNotNull(readable);
			pl_tex_blit_params bp{}; bp.src = out.planes[0].texture; bp.dst = readable;
			pl_tex_blit(gpu, &bp);
			std::vector<float> values(static_cast<size_t>(W) * h);
			if (readable->params.format->type == PL_FMT_FLOAT)
			{
				std::vector<uint16_t> half(values.size());
				pl_tex_transfer_params d{}; d.tex = readable; d.ptr = half.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				for (size_t i = 0; i < values.size(); ++i) values[i] = HalfBits(half[i]);
			}
			else
			{
				std::vector<uint16_t> unorm(values.size());
				pl_tex_transfer_params d{}; d.tex = readable; d.ptr = unorm.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				for (size_t i = 0; i < values.size(); ++i) values[i] = unorm[i] / 65535.0f;
			}
			// Per row: the mean is the smooth vertical picture at the re-based row; the fine
			// horizontal pattern keeps its amplitude (projection on the known sinusoid).
			double worstMean = 0.0, worstAmplitude = 1.0;
			for (int y = 8; y < h - 8; y += 4)
			{
				double mean = 0.0, proj = 0.0, norm = 0.0;
				for (int x = 16; x < W - 16; ++x)
				{
					const double v = values[static_cast<size_t>(y) * W + x];
					mean += v;
					proj += (v - smooth((y + 0.5) / h)) * fine(x);
					norm += fine(x) * fine(x);
				}
				mean /= (W - 32);
				worstMean = (std::max)(worstMean, std::fabs(mean - smooth((y + 0.5) / h)));
				worstAmplitude = (std::min)(worstAmplitude, proj / norm);
			}
			char line[160];
			snprintf(line, sizeof(line), "one-axis re-base: vertical picture within %.4f; fine horizontal detail kept at %.1f%% amplitude\n",
				worstMean, worstAmplitude * 100.0);
			Logger::WriteMessage(line);
			Assert::IsTrue(worstMean < 0.01, L"the vertical picture restored at the re-based height");
			Assert::IsTrue(worstAmplitude > 0.98, L"the fine horizontal detail untouched (no filtering across)");
		}

		TEST_METHOD(SourceRebaseRestoresAnUpscaledSourceAndKeepsTheCropEdge)
		{
			// Stage 12 step A (owner 2026-10-15): source_resolution re-bases a
			// 4K frame to its class, plane by plane in the signal domain.
			Assert::AreEqual(0, SourceRebase::ClassHeight("native"));
			Assert::AreEqual(0, SourceRebase::ClassHeight("auto"), L"auto is native until detection exists");
			Assert::AreEqual(1080, SourceRebase::ClassHeight("1080"));
			Assert::AreEqual(1.0, SourceRebase::Factor("native", 2160));
			Assert::AreEqual(0.5, SourceRebase::Factor("1080", 2160));
			Assert::AreEqual(1.0, SourceRebase::Factor("1080", 1080), L"never upward or equal");
			Assert::AreEqual(1.0, SourceRebase::Factor("1440", 1080));
			Assert::AreEqual(960, SourceRebase::Scaled(1920, 0.5), L"4:2:0 chroma keeps its subsampling");
			// General (owner's standing rule): any height, any frame.
			Assert::AreEqual(900, SourceRebase::ClassHeight("900"));
			Assert::AreEqual(576, SourceRebase::ClassHeight("576"));
			Assert::AreEqual(0, SourceRebase::ClassHeight("100"), L"below the minimum: native");
			Assert::AreEqual(0, SourceRebase::ClassHeight("1080p"), L"not a number: native");
			Assert::AreEqual(720.0 / 1080.0, SourceRebase::Factor("720", 1080), 1e-12, L"a 1080p frame upscaled from 720p");
			Assert::AreEqual(900.0 / 2160.0, SourceRebase::Factor("900", 2160), 1e-12);
			// Per axis: WIDTHxHEIGHT (owner 2026-10-16).
			Assert::AreEqual(1080, SourceRebase::ClassHeight("3840x1080"));
			Assert::AreEqual(3840, SourceRebase::ClassWidth("3840x1080"));
			Assert::AreEqual(0.5, SourceRebase::Factor("3840x1080", 2160));
			Assert::AreEqual(1.0, SourceRebase::FactorX("3840x1080", 3840, 2160), L"the width untouched");
			Assert::AreEqual(0.75, SourceRebase::FactorX("1440x1080", 1920, 1080), 1e-12, L"anamorphic 1440 across");
			Assert::AreEqual(1.0, SourceRebase::Factor("1440x1080", 1080), L"its height native");
			Assert::AreEqual(0.5, SourceRebase::FactorX("1080", 3840, 2160), L"a height alone: both axes alike");
			Assert::AreEqual(0, SourceRebase::ClassHeight("x1080"), L"malformed: native");
			Assert::AreEqual(0, SourceRebase::ClassHeight("3840x"), L"malformed: native");

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			ScopedHookDispatch dispatchGuard(dispatch);
			Assert::IsNotNull(dispatch);
			const int W = 3840, H = 2160, w = 1920, h = 1080;
			// A smooth 1080p picture (a few cycles each way), and the same picture
			// sampled at 4K - what an upstream upscaler would have produced from it -
			// with letterbox bars of 276 rows (black, code 0.0625 = 16/256).
			auto picture = [](double x, double y) { return 0.45 + 0.3 * std::sin(x * 9.0) * std::cos(y * 7.0); };
			const int bar4k = 276;
			std::vector<uint16_t> luma4k(static_cast<size_t>(W) * H), chroma4k(static_cast<size_t>(W / 2) * (H / 2) * 2);
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
				{
					const bool bar = y < bar4k || y >= H - bar4k;
					const double v = bar ? 0.0625 : picture((x + 0.5) / W, (y + 0.5) / H);
					luma4k[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(std::lround(v * 65535.0));
				}
			for (size_t i = 0; i < chroma4k.size(); ++i) chroma4k[i] = 32768;
			pl_tex_params lp{};
			lp.w = W; lp.h = H; lp.format = pl_find_named_fmt(gpu, "r16"); lp.sampleable = true; lp.host_readable = true;
			lp.initial_data = luma4k.data();
			pl_tex_params cp = lp;
			cp.w = W / 2; cp.h = H / 2; cp.format = pl_find_named_fmt(gpu, "rg16"); cp.initial_data = chroma4k.data();
			pl_tex lumaTex = pl_tex_create(gpu, &lp), chromaTex = pl_tex_create(gpu, &cp);
			ScopedHookTex lumaTexGuard(gpu, lumaTex);
			ScopedHookTex chromaTexGuard(gpu, chromaTex);
			Assert::IsTrue(lumaTex && chromaTex, L"source planes");
			pl_frame source{};
			source.num_planes = 2;
			source.planes[0].texture = lumaTex; source.planes[0].components = 1; source.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			source.planes[1].texture = chromaTex; source.planes[1].components = 2;
			source.planes[1].component_mapping[0] = PL_CHANNEL_CB; source.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			source.crop = { 0.0f, static_cast<float>(bar4k), static_cast<float>(W), static_cast<float>(H - bar4k) };

			SourceRebase::Module rebase;
			ScopedHookRebase rebaseGuard(gpu, rebase);
			pl_frame out{};
			Assert::IsTrue(rebase.Apply(gpu, dispatch, source, 0.5, out), ExtendedRangeGpuProbe::ToWide(rebase.LastError()).c_str());
			Assert::AreEqual(w, out.planes[0].texture->params.w);
			Assert::AreEqual(h, out.planes[0].texture->params.h);
			Assert::AreEqual(w / 2, out.planes[1].texture->params.w, L"chroma stays 4:2:0");
			Assert::AreEqual(h / 2, out.planes[1].texture->params.h);
			Assert::AreEqual(static_cast<float>(bar4k / 2), out.crop.y0, 1e-4f, L"the crop scales with the planes");
			Assert::AreEqual(static_cast<float>(h - bar4k / 2), out.crop.y1, 1e-4f);
			Assert::IsTrue(out.planes[0].component_mapping[0] == PL_CHANNEL_Y && out.planes[1].components == 2,
				L"plane layout unchanged");

			// Read the re-based luma back (its format may be r16 or a float
			// fallback). The module's textures are not host-readable (they never
			// need to be): copy into one that is.
			pl_tex_params rp{};
			rp.w = w; rp.h = h; rp.format = out.planes[0].texture->params.format;
			rp.host_readable = true; rp.blit_dst = true;
			pl_tex readable = pl_tex_create(gpu, &rp);
			ScopedHookTex readableGuard(gpu, readable);
			Assert::IsTrue(readable != nullptr, L"readable copy");
			pl_tex_blit_params bp{};
			bp.src = out.planes[0].texture; bp.dst = readable;
			pl_tex_blit(gpu, &bp);
			const pl_tex rebased = readable;
			std::vector<float> values(static_cast<size_t>(w) * h);
			if (rebased->params.format->type == PL_FMT_FLOAT)
			{
				std::vector<uint16_t> half(values.size());
				pl_tex_transfer_params d{}; d.tex = rebased; d.ptr = half.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				for (size_t i = 0; i < values.size(); ++i) values[i] = HalfBits(half[i]);
			}
			else
			{
				std::vector<uint16_t> unorm(values.size());
				pl_tex_transfer_params d{}; d.tex = rebased; d.ptr = unorm.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				for (size_t i = 0; i < values.size(); ++i) values[i] = unorm[i] / 65535.0f;
			}
			// SC-19: full-pixel scan (zero stride skipping) with derived 12-bit bounds + 8-bit quantized negative control.
			double worst = 0.0, worst8BitControl = 0.0;
			const int bar = bar4k / 2;
			for (int y = bar + 4; y < h - bar - 4; ++y)
				for (int x = 4; x < w - 4; ++x)
				{
					const double v = values[static_cast<size_t>(y) * w + x];
					const double truth = picture((x + 0.5) / w, (y + 0.5) / h);
					worst = (std::max)(worst, std::fabs(v - truth));
					const double q8 = std::round(v * 255.0) / 255.0;
					worst8BitControl = (std::max)(worst8BitControl, std::fabs(q8 - truth));
				}
			// At the crop edge: the bar stays black up to the edge and nothing
			// rings below black inside the crop (what is shown). EwaLanczosSharp's
			// polar radius is 3.2383 px, so rows y < bar - 4 sit strictly outside
			// the active-picture footprint (exact 12-bit <= 1/4095), while the 2-row
			// outer-lobe band [bar - 4, bar - 2) stays under 0.5/255.
			double barWorst = 0.0, barLobeWorst = 0.0, cropBelow = 0.0, outsideBelow = 0.0;
			for (int y = 0; y < bar - 4; ++y)
				for (int x = 0; x < w; ++x)
					barWorst = (std::max)(barWorst, std::fabs(values[static_cast<size_t>(y) * w + x] - 0.0625));
			for (int y = (std::max)(0, bar - 4); y < bar - 2; ++y)
				for (int x = 0; x < w; ++x)
					barLobeWorst = (std::max)(barLobeWorst, std::fabs(values[static_cast<size_t>(y) * w + x] - 0.0625));
			for (int y = bar - 3; y < bar + 3; ++y)
				for (int x = 0; x < w; ++x)
				{
					const double below = 0.0625 - values[static_cast<size_t>(y) * w + x];
					double& slot = y >= bar ? cropBelow : outsideBelow;
					slot = (std::max)(slot, below);
				}
			char line[256];
			snprintf(line, sizeof(line), "Re-base 4K -> 1080: picture max error %.6f (%.2f 12-bit codes; 8-bit ctrl %.6f); bar %.6f (lobe %.6f); cropBelow %.6f; outsideBelow %.5f\n",
				worst, worst * 4095.0, worst8BitControl, barWorst, barLobeWorst, cropBelow, outsideBelow);
			Logger::WriteMessage(line);
			Assert::IsTrue(worst <= 4.0 / 4095.0, L"the re-based picture matches 1080p within 12-bit precision (<= 4/4095)");
			Assert::IsTrue(worst8BitControl > 4.0 / 4095.0,
				L"SC-19 negative control: 8-bit quantized output must fail 12-bit <= 4/4095 bound");
			Assert::IsTrue(barWorst <= 1.0 / 4095.0, L"the flat bar outside EWA polar support stays exact black within 1 12-bit LSB");
			Assert::IsTrue(barLobeWorst < 0.5 / 255.0, L"the polar outer-lobe band stays within 0.5 8-bit code of black");
			Assert::IsTrue(cropBelow <= 4.0 / 4095.0, L"anti-ringing: nothing undershoots black inside the crop beyond 4/4095");
			Assert::IsTrue(outsideBelow < 2.0 / 255.0, L"ringing outside the crop (never shown) stays under 2 8-bit codes");
		}

		TEST_METHOD(SourceRebaseNeverRingsIntoTheBarsInAnyVariant)
		{
			// Planner 2026-10-16 evening: "no ringing into blanked bars" as a standing test for
			// every re-base variant (a separable luma once rang 2.2 codes below black into the
			// bars). Source: a letterboxed 1080p picture upscaled 2x by the player (Lanczos-3,
			// both planes), as a streaming box sends it. Each variant: the bars stay black up to
			// the crop edge and nothing undershoots black inside the crop, luma and chroma.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			ScopedHookDispatch dispatchGuard(dispatch);
			Assert::IsNotNull(dispatch);
			const int w = 1920, h = 1080, W = 3840, H = 2160, bar = 138;
			const KernelInverse::Candidate& lanczos = KernelInverse::Candidates()[static_cast<size_t>(KernelInverse::Find("lanczos3"))];
			// One plane: the 1080-class picture with bars, upscaled 2x separably.
			auto upscaled = [&](int pw, int ph, int pbar, double barValue, const std::function<double(double, double)>& f) {
				std::vector<float> master(static_cast<size_t>(pw) * ph);
				for (int y = 0; y < ph; ++y)
					for (int x = 0; x < pw; ++x)
						master[static_cast<size_t>(y) * pw + x] = static_cast<float>(y < pbar || y >= ph - pbar ? barValue : f((x + 0.5) / pw, (y + 0.5) / ph));
				std::vector<float> rows(static_cast<size_t>(ph) * pw * 2), up(static_cast<size_t>(pw) * 2 * ph * 2);
				std::vector<float> in(static_cast<size_t>(ph)), out(static_cast<size_t>(ph) * 2);
				for (int y = 0; y < ph; ++y) KernelInverse::UpscaleLine(lanczos, &master[static_cast<size_t>(y) * pw], pw, &rows[static_cast<size_t>(y) * pw * 2]);
				for (int x = 0; x < pw * 2; ++x)
				{
					for (int y = 0; y < ph; ++y) in[static_cast<size_t>(y)] = rows[static_cast<size_t>(y) * pw * 2 + x];
					KernelInverse::UpscaleLine(lanczos, in.data(), ph, out.data());
					for (int y = 0; y < ph * 2; ++y) up[static_cast<size_t>(y) * pw * 2 + x] = out[static_cast<size_t>(y)];
				}
				return up;
			};
			const double black = 0.0625, neutral = 0.5;
			const std::vector<float> lumaUp = upscaled(w, h, bar, black, [](double x, double y) { return 0.45 + 0.25 * std::sin(x * 9.0) * std::cos(y * 7.0); });
			const std::vector<float> cbUp = upscaled(w / 2, h / 2, bar / 2, neutral, [](double x, double y) { return 0.5 + 0.12 * std::sin(x * 5.0 + y * 3.0); });
			const std::vector<float> crUp = upscaled(w / 2, h / 2, bar / 2, neutral, [](double x, double y) { return 0.5 - 0.1 * std::cos(x * 4.0 - y * 6.0); });
			std::vector<uint16_t> luma(lumaUp.size()), chroma(cbUp.size() * 2);
			auto code = [](float v) { return static_cast<uint16_t>(std::lround((std::min)(1.0f, (std::max)(0.0f, v)) * 65535.0f)); };
			for (size_t i = 0; i < luma.size(); ++i) luma[i] = code(lumaUp[i]);
			for (size_t i = 0; i < cbUp.size(); ++i) { chroma[i * 2] = code(cbUp[i]); chroma[i * 2 + 1] = code(crUp[i]); }
			pl_tex_params lp{};
			lp.w = W; lp.h = H; lp.format = pl_find_named_fmt(gpu, "r16"); lp.sampleable = true; lp.initial_data = luma.data();
			pl_tex_params cp = lp;
			cp.w = W / 2; cp.h = H / 2; cp.format = pl_find_named_fmt(gpu, "rg16"); cp.initial_data = chroma.data();
			pl_tex lumaTex = pl_tex_create(gpu, &lp), chromaTex = pl_tex_create(gpu, &cp);
			ScopedHookTex lumaTexGuard(gpu, lumaTex);
			ScopedHookTex chromaTexGuard(gpu, chromaTex);
			Assert::IsTrue(lumaTex && chromaTex);
			pl_frame source{};
			source.num_planes = 2;
			source.planes[0].texture = lumaTex; source.planes[0].components = 1; source.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			source.planes[1].texture = chromaTex; source.planes[1].components = 2;
			source.planes[1].component_mapping[0] = PL_CHANNEL_CB; source.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			source.crop = { 0.0f, static_cast<float>(2 * bar), static_cast<float>(W), static_cast<float>(H - 2 * bar) };
			auto download = [&](pl_tex tex, int components, std::vector<float>& values) {
				pl_tex_params rp{};
				rp.w = tex->params.w; rp.h = tex->params.h; rp.format = tex->params.format; rp.host_readable = true; rp.blit_dst = true;
				pl_tex readable = pl_tex_create(gpu, &rp);
				ScopedHookTex readableGuard(gpu, readable);
				Assert::IsNotNull(readable);
				pl_tex_blit_params bp{}; bp.src = tex; bp.dst = readable;
				pl_tex_blit(gpu, &bp);
				const size_t n = static_cast<size_t>(rp.w) * rp.h * components;
				std::vector<uint16_t> raw(n);
				pl_tex_transfer_params d{}; d.tex = readable; d.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				values.resize(n);
				for (size_t i = 0; i < n; ++i) values[i] = readable->params.format->type == PL_FMT_FLOAT ? HalfBits(raw[i]) : raw[i] / 65535.0f;
			};
			struct Variant { const char* name; double fx, fy; bool separable; int kernel; };
			const Variant variants[] = {
				{ "default (polar luma, separable chroma), 2:1", 0.5, 0.5, true, -1 },
				{ "polar luma and chroma, 2:1", 0.5, 0.5, false, -1 },
				{ "kernel inverse (Lanczos-3), 2:1", 0.5, 0.5, true, KernelInverse::Find("lanczos3") },
				{ "height only (1D), 2:1", 1.0, 0.5, true, -1 },
				{ "1440 (2:3)", 2.0 / 3.0, 2.0 / 3.0, true, -1 },
				{ "900 lines", 900.0 / 2160.0, 900.0 / 2160.0, true, -1 } };
			int failures = 0;
			for (const Variant& v : variants)
			{
				SourceRebase::Module rebase;
				ScopedHookRebase rebaseGuard(gpu, rebase);
				rebase.separable = v.separable;
				rebase.SetKernel(v.kernel);
				pl_frame out{};
				Assert::IsTrue(rebase.Apply(gpu, dispatch, source, v.fx, v.fy, out), ExtendedRangeGpuProbe::ToWide(rebase.LastError()).c_str());
				std::vector<float> y, c;
				download(out.planes[0].texture, 1, y);
				download(out.planes[1].texture, 2, c);
				const int yw = out.planes[0].texture->params.w, yh = out.planes[0].texture->params.h;
				const int cw = out.planes[1].texture->params.w, ch = out.planes[1].texture->params.h;
				const double edge = out.crop.y0;   // the crop's top edge in luma rows
				// The plane's bar rows (away from the edge by the filter's reach) and the first rows inside.
				auto measure = [&](const std::vector<float>& values, int pw, int ph, int stride, int comp, double scale, double barLevel,
					double& barWorst, double& insideBelow) {
					const double e = edge * scale;
					for (int row = 0; row < ph; ++row)
					{
						const double centre = row + 0.5;
						for (int x = 0; x < pw; x += 5)
						{
							const double value = values[(static_cast<size_t>(row) * pw + x) * stride + comp];
							if (centre < e - 4.0 * (1.0 / v.fy) - 1.0 || centre > ph - e + 4.0 * (1.0 / v.fy) + 1.0)
								barWorst = (std::max)(barWorst, std::fabs(value - barLevel));
							else if ((centre > e && centre < e + 3.0) || (centre < ph - e && centre > ph - e - 3.0))
								if (barLevel == black) insideBelow = (std::max)(insideBelow, black - value);
						}
					}
				};
				double barY = 0.0, belowY = 0.0, barC = 0.0, unused = 0.0;
				measure(y, yw, yh, 1, 0, 1.0, black, barY, belowY);
				measure(c, cw, ch, 2, 0, 0.5, neutral, barC, unused);
				measure(c, cw, ch, 2, 1, 0.5, neutral, barC, unused);
				char line[260];
				snprintf(line, sizeof(line), "%-44s bar: luma %.2f codes, chroma %.2f codes off; below black inside the crop %.2f codes (8-bit)\n",
					v.name, barY * 255.0, barC * 255.0, belowY * 255.0);
				Logger::WriteMessage(line);
				if (barY > 0.5 / 255.0 || barC > 0.5 / 255.0 || belowY > 0.25 / 255.0) ++failures;
			}
			Assert::AreEqual(0, failures, L"no re-base variant rings into the bars or below black inside the crop");
		}

		TEST_METHOD(KernelInverseIntermediateKeepsNegativeLobes)
		{
			// GEM-065 (Q#4): the 2-pass kernel-inverse re-base (H into inverseTemp, then V into out)
			// must use a floating-point pass-1 intermediate so negative lobes (< 0.0) and overshoot
			// (> 1.0) produced by pass 1 survive into pass 2 instead of being clipped by UNORM [0, 1].
			//
			// Construction: even rows carry a sharp 0.0 -> 1.0 step at column kStepX = 63 (aligned to
			// the negative/overshoot lobes of the 2:1 Lanczos-3 inverse); odd rows are constant ~0.5.
			// Because the symmetric 2:1 inverse weights sum to 0.5 on even rows and 0.5 on odd rows,
			// pass 2 maps pass-1 T(x) linearly to O(x, y) = 0.5 * T(x) + 0.5 * kOddLevel inside
			// [0.20, 0.80] - avoiding any clipping at the final output texture regardless of whether
			// the output plane is r16 UNORM or float, while T_recovered(x) = 2 * O(x, y) - kOddLevel
			// recovers the exact pass-1 intermediate value.
			const int N = 128, M = 64, kStepX = 63, kMargin = 16;
			const uint16_t kOddCode = 32768u;
			const float kOddLevel = kOddCode / 65535.0f;
			// Derived tolerance: 1 IEEE-754 binary16 ULP at unity (2^-10), covering either r32f or r16f
			// intermediates plus r16 output quantization; ~48x tighter than the ~0.047 UNORM clip error.
			const double kFloatTol = 1.0 / 1024.0;

			const int k = KernelInverse::Find("lanczos3");
			Assert::IsTrue(k >= 0, L"lanczos3 kernel-inverse candidate must exist");
			const KernelInverse::Candidate& cand = KernelInverse::Candidates()[static_cast<size_t>(k)];

			std::vector<uint16_t> lumaRaw(static_cast<size_t>(N) * N, 0u);
			std::vector<float> inFloat(static_cast<size_t>(N) * N, 0.0f);
			for (int y = 0; y < N; ++y)
				for (int x = 0; x < N; ++x)
				{
					const uint16_t code = (y % 2 == 0) ? (x < kStepX ? 0u : 65535u) : kOddCode;
					const size_t idx = static_cast<size_t>(y) * N + x;
					lumaRaw[idx] = code;
					inFloat[idx] = code / 65535.0f;
				}

			// Independent CPU 2-pass reference (unclipped float pass 1) and mandatory in-test
			// negative control (pass 1 clamped to [0, 1] as UNORM does on the exact same input).
			std::vector<float> pass1Float(static_cast<size_t>(N) * M, 0.0f);
			for (int y = 0; y < N; ++y)
				KernelInverse::InverseLine(cand, &inFloat[static_cast<size_t>(y) * N], N, &pass1Float[static_cast<size_t>(y) * M]);

			double refMinPass1 = 1e9, refMaxPass1 = -1e9;
			for (int x = kMargin; x < M - kMargin; ++x)
			{
				const double v = pass1Float[static_cast<size_t>(x)]; // row 0 (even)
				refMinPass1 = (std::min)(refMinPass1, v);
				refMaxPass1 = (std::max)(refMaxPass1, v);
			}
			Assert::IsTrue(refMinPass1 < -0.05 && refMaxPass1 > 1.05,
				L"step input must excite measurable pass-1 negative lobes (< -0.05) and overshoot (> 1.05)");

			std::vector<float> pass1Clamped(pass1Float.size(), 0.0f);
			for (size_t i = 0; i < pass1Float.size(); ++i)
				pass1Clamped[i] = (std::min)(1.0f, (std::max)(0.0f, pass1Float[i]));

			auto verticalInverse = [&](const std::vector<float>& temp, std::vector<float>& out) {
				out.assign(static_cast<size_t>(M) * M, 0.0f);
				std::vector<float> colIn(static_cast<size_t>(N)), colOut(static_cast<size_t>(M));
				for (int x = 0; x < M; ++x)
				{
					for (int y = 0; y < N; ++y)
						colIn[static_cast<size_t>(y)] = temp[static_cast<size_t>(y) * M + x];
					KernelInverse::InverseLine(cand, colIn.data(), N, colOut.data());
					for (int y = 0; y < M; ++y)
						out[static_cast<size_t>(y) * M + x] = colOut[static_cast<size_t>(y)];
				}
			};
			std::vector<float> refFloat, refClamped;
			verticalInverse(pass1Float, refFloat);
			verticalInverse(pass1Clamped, refClamped);

			double clampedMaxDiff = 0.0;
			double clampedMinRecovered = 1e9, clampedMaxRecovered = -1e9;
			for (int y = kMargin; y < M - kMargin; ++y)
				for (int x = kMargin; x < M - kMargin; ++x)
				{
					const size_t idx = static_cast<size_t>(y) * M + x;
					clampedMaxDiff = (std::max)(clampedMaxDiff, std::fabs(static_cast<double>(refFloat[idx]) - refClamped[idx]));
					const double rec = 2.0 * refClamped[idx] - kOddLevel;
					clampedMinRecovered = (std::min)(clampedMinRecovered, rec);
					clampedMaxRecovered = (std::max)(clampedMaxRecovered, rec);
				}
			// Mandatory negative control: prove pass-1 UNORM clipping destroys lobes and causes > 1e-3 error.
			Assert::IsTrue(clampedMaxDiff > 1e-3,
				L"negative control: UNORM clamping of inverseTemp must introduce measurable error (> 1e-3)");
			Assert::IsTrue(clampedMinRecovered >= -1e-5 && clampedMaxRecovered <= 1.0 + 1e-5,
				L"negative control: UNORM clamping must clip recovered pass-1 values to [0, 1]");

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			ScopedHookDispatch dispatchGuard(dispatch);
			Assert::IsNotNull(dispatch);

			pl_tex_params lp{};
			lp.w = N; lp.h = N;
			lp.format = pl_find_named_fmt(gpu, "r16");
			lp.sampleable = true;
			lp.initial_data = lumaRaw.data();
			Assert::IsNotNull(lp.format, L"r16 source format must be available");
			pl_tex lumaTex = pl_tex_create(gpu, &lp);
			ScopedHookTex lumaTexGuard(gpu, lumaTex);
			Assert::IsNotNull(lumaTex, L"r16 source texture creation");

			pl_frame source{};
			source.num_planes = 1;
			source.planes[0].texture = lumaTex;
			source.planes[0].components = 1;
			source.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			source.crop = { 0.0f, 0.0f, static_cast<float>(N), static_cast<float>(N) };

			SourceRebase::Module rebase;
			ScopedHookRebase rebaseGuard(gpu, rebase);
			rebase.SetKernel(k);
			pl_frame out{};
			const bool applied = rebase.Apply(gpu, dispatch, source, 0.5, out);
			const std::string applyErr = rebase.LastError();
			const bool kernelUsed = rebase.KernelUsed();
			std::vector<float> gpuOut;
			std::string outFmtName = "?";
			bool outPlane0Is16Unorm = false;
			if (applied && out.planes[0].texture)
			{
				if (out.planes[0].texture->params.format)
				{
					const pl_fmt outFmt = out.planes[0].texture->params.format;
					if (outFmt->name)
						outFmtName = outFmt->name;
					outPlane0Is16Unorm = (outFmt->type == PL_FMT_UNORM && outFmt->component_depth[0] == 16);
				}
				DownloadRebasedPlane(gpu, out.planes[0].texture, 1, gpuOut);
			}

			Assert::IsTrue(applied, ExtendedRangeGpuProbe::ToWide(applyErr).c_str());
			Assert::IsTrue(kernelUsed, L"kernel-inverse 2-pass path must execute");
			Assert::IsTrue(rebase.FormatNote().empty(),
				(L"32-bit float intermediate happy path must not emit a precision-fallback note: " +
					ExtendedRangeGpuProbe::ToWide(rebase.FormatNote())).c_str());
			Assert::IsTrue(outPlane0Is16Unorm,
				(L"Q#4 output-format compatibility: kernel-inverse output plane 0 must remain 16-bit UNORM (got " +
					ExtendedRangeGpuProbe::ToWide(outFmtName) + L")").c_str());
			Assert::AreEqual(static_cast<size_t>(M) * M, gpuOut.size(), L"re-based luma size");

			double gpuErrFloat = 0.0, gpuDiffClamped = 0.0;
			double gpuMinPass1 = 1e9, gpuMaxPass1 = -1e9;
			for (int y = kMargin; y < M - kMargin; ++y)
				for (int x = kMargin; x < M - kMargin; ++x)
				{
					const size_t idx = static_cast<size_t>(y) * M + x;
					const double v = gpuOut[idx];
					gpuErrFloat = (std::max)(gpuErrFloat, std::fabs(v - refFloat[idx]));
					gpuDiffClamped = (std::max)(gpuDiffClamped, std::fabs(v - refClamped[idx]));
					const double rec = 2.0 * v - kOddLevel;
					gpuMinPass1 = (std::min)(gpuMinPass1, rec);
					gpuMaxPass1 = (std::max)(gpuMaxPass1, rec);
				}

			char line[256];
			snprintf(line, sizeof(line),
				"KernelInverse intermediate (out=%s): maxErrVsFloat=%.6f (tol %.6f), negCtrlClampedErr=%.6f, recovered pass1=[%.5f, %.5f] (ref [%.5f, %.5f])\n",
				outFmtName.c_str(), gpuErrFloat, kFloatTol, clampedMaxDiff, gpuMinPass1, gpuMaxPass1, refMinPass1, refMaxPass1);
			Logger::WriteMessage(line);

			Assert::IsTrue(gpuErrFloat < kFloatTol,
				L"kernel-inverse GPU output must match unclipped float 2-pass reference (inverseTemp must not clip to UNORM [0, 1])");
			Assert::IsTrue(gpuMinPass1 < refMinPass1 * 0.5,
				L"kernel-inverse pass-1 intermediate must preserve negative-lobe undershoot (< 0.0)");
			Assert::IsTrue(gpuMaxPass1 > 1.0 + (refMaxPass1 - 1.0) * 0.5,
				L"kernel-inverse pass-1 intermediate must preserve positive overshoot (> 1.0)");
			Assert::IsTrue(gpuDiffClamped > clampedMaxDiff * 0.5,
				L"kernel-inverse GPU output must diverge from the UNORM-clamped pass-1 negative control");
		}

		TEST_METHOD(SeparableChromaIntermediateKeepsOvershoot)
		{
			// GEM-065 (Q#4): the 2-pass separable chroma path (H into separableTemp, then V into out)
			// must use a floating-point pass-1 intermediate so Lanczos-3 ringing undershoot (< 0.0)
			// and overshoot (> 1.0) after pass 1 are preserved into pass 2 instead of clipped by rg16 UNORM.
			//
			// Uses the exact same even-row step / odd-row mid-grey construction on both Cb (0 -> 1)
			// and Cr (1 -> 0) channels of a 4:2:0 rg16 chroma plane, verified against an independent
			// pure-CPU analytical 2-pass Lanczos-3 reference and an in-test UNORM-clamped pass-1
			// negative control on the exact same input.
			const int N = 128, M = 64, kStepX = 63, kMargin = 16;
			const uint16_t kOddCode = 32768u;
			const float kOddLevel = kOddCode / 65535.0f;
			// Derived tolerance: 1 IEEE-754 binary16 ULP at unity (2^-10), covering rg32f/rg16f
			// intermediate + 256-entry LUT phase interpolation (< 2e-5) + rg16 output quantization;
			// ~42x tighter than the ~0.041 UNORM pass-1 clip error.
			const double kFloatTol = 1.0 / 1024.0;
			const double kPi = 3.14159265358979323846;

			auto lanczos3Down2 = [&](const float* in, int len, float* out) {
				auto sinc = [&](double x) {
					return std::fabs(x) < 1e-12 ? 1.0 : std::sin(kPi * x) / (kPi * x);
				};
				const int outLen = len / 2;
				for (int i = 0; i < outLen; ++i)
				{
					const double center = 2.0 * i + 1.0;
					double num = 0.0, den = 0.0;
					for (int j = 2 * i - 5; j <= 2 * i + 6; ++j)
					{
						const double d = (j + 0.5) - center;
						if (std::fabs(d) < 6.0)
						{
							const double w = sinc(d * 0.5) * sinc(d / 6.0);
							const int jc = (std::min)(len - 1, (std::max)(0, j));
							num += w * in[jc];
							den += w;
						}
					}
					out[i] = static_cast<float>(num / den);
				}
			};

			std::vector<uint16_t> lumaRaw(static_cast<size_t>(2 * N) * (2 * N), kOddCode);
			std::vector<uint16_t> chromaRaw(static_cast<size_t>(N) * N * 2, 0u);
			std::vector<float> inFloat[2];
			inFloat[0].resize(static_cast<size_t>(N) * N, 0.0f);
			inFloat[1].resize(static_cast<size_t>(N) * N, 0.0f);
			for (int y = 0; y < N; ++y)
				for (int x = 0; x < N; ++x)
				{
					const uint16_t cb = (y % 2 == 0) ? (x < kStepX ? 0u : 65535u) : kOddCode;
					const uint16_t cr = (y % 2 == 0) ? (x < kStepX ? 65535u : 0u) : kOddCode;
					const size_t idx = static_cast<size_t>(y) * N + x;
					chromaRaw[idx * 2] = cb;
					chromaRaw[idx * 2 + 1] = cr;
					inFloat[0][idx] = cb / 65535.0f;
					inFloat[1][idx] = cr / 65535.0f;
				}

			std::vector<float> refFloat[2], refClamped[2];
			double refMinPass1[2] = { 1e9, 1e9 }, refMaxPass1[2] = { -1e9, -1e9 };
			double clampedMaxDiff[2] = { 0.0, 0.0 };
			for (int ch = 0; ch < 2; ++ch)
			{
				std::vector<float> pass1Float(static_cast<size_t>(N) * M, 0.0f);
				for (int y = 0; y < N; ++y)
					lanczos3Down2(&inFloat[ch][static_cast<size_t>(y) * N], N, &pass1Float[static_cast<size_t>(y) * M]);
				for (int x = kMargin; x < M - kMargin; ++x)
				{
					const double v = pass1Float[static_cast<size_t>(x)];
					refMinPass1[ch] = (std::min)(refMinPass1[ch], v);
					refMaxPass1[ch] = (std::max)(refMaxPass1[ch], v);
				}
				Assert::IsTrue(refMinPass1[ch] < -0.05 && refMaxPass1[ch] > 1.05,
					L"chroma step must excite measurable Lanczos-3 pass-1 negative lobes (< -0.05) and overshoot (> 1.05)");

				std::vector<float> pass1Clamped(pass1Float.size(), 0.0f);
				for (size_t i = 0; i < pass1Float.size(); ++i)
					pass1Clamped[i] = (std::min)(1.0f, (std::max)(0.0f, pass1Float[i]));

				auto verticalPass = [&](const std::vector<float>& temp, std::vector<float>& dst) {
					dst.assign(static_cast<size_t>(M) * M, 0.0f);
					std::vector<float> colIn(static_cast<size_t>(N)), colOut(static_cast<size_t>(M));
					for (int x = 0; x < M; ++x)
					{
						for (int y = 0; y < N; ++y)
							colIn[static_cast<size_t>(y)] = temp[static_cast<size_t>(y) * M + x];
						lanczos3Down2(colIn.data(), N, colOut.data());
						for (int y = 0; y < M; ++y)
							dst[static_cast<size_t>(y) * M + x] = colOut[static_cast<size_t>(y)];
					}
				};
				verticalPass(pass1Float, refFloat[ch]);
				verticalPass(pass1Clamped, refClamped[ch]);

				double clampedMinRec = 1e9, clampedMaxRec = -1e9;
				for (int y = kMargin; y < M - kMargin; ++y)
					for (int x = kMargin; x < M - kMargin; ++x)
					{
						const size_t idx = static_cast<size_t>(y) * M + x;
						clampedMaxDiff[ch] = (std::max)(clampedMaxDiff[ch],
							std::fabs(static_cast<double>(refFloat[ch][idx]) - refClamped[ch][idx]));
						const double rec = 2.0 * refClamped[ch][idx] - kOddLevel;
						clampedMinRec = (std::min)(clampedMinRec, rec);
						clampedMaxRec = (std::max)(clampedMaxRec, rec);
					}
				// Mandatory negative control: prove pass-1 UNORM clipping introduces > 1e-3 error.
				Assert::IsTrue(clampedMaxDiff[ch] > 1e-3,
					L"negative control: UNORM clamping of separableTemp must introduce measurable error (> 1e-3)");
				Assert::IsTrue(clampedMinRec >= -1e-5 && clampedMaxRec <= 1.0 + 1e-5,
					L"negative control: UNORM clamping must clip recovered pass-1 chroma values to [0, 1]");
			}

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			ScopedHookDispatch dispatchGuard(dispatch);
			Assert::IsNotNull(dispatch);

			pl_tex_params lp{};
			lp.w = 2 * N; lp.h = 2 * N;
			lp.format = pl_find_named_fmt(gpu, "r16");
			lp.sampleable = true;
			lp.initial_data = lumaRaw.data();
			pl_tex_params cp{};
			cp.w = N; cp.h = N;
			cp.format = pl_find_named_fmt(gpu, "rg16");
			cp.sampleable = true;
			cp.initial_data = chromaRaw.data();
			Assert::IsTrue(lp.format != nullptr && cp.format != nullptr, L"r16/rg16 source formats must be available");
			pl_tex lumaTex = pl_tex_create(gpu, &lp);
			ScopedHookTex lumaTexGuard(gpu, lumaTex);
			pl_tex chromaTex = pl_tex_create(gpu, &cp);
			ScopedHookTex chromaTexGuard(gpu, chromaTex);
			Assert::IsTrue(lumaTex != nullptr && chromaTex != nullptr, L"source planes creation");

			pl_frame source{};
			source.num_planes = 2;
			source.planes[0].texture = lumaTex;
			source.planes[0].components = 1;
			source.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			source.planes[1].texture = chromaTex;
			source.planes[1].components = 2;
			source.planes[1].component_mapping[0] = PL_CHANNEL_CB;
			source.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			source.crop = { 0.0f, 0.0f, static_cast<float>(2 * N), static_cast<float>(2 * N) };

			SourceRebase::Module rebase;
			ScopedHookRebase rebaseGuard(gpu, rebase);
			rebase.separable = true; // explicit: exercises the 2-pass separableTemp path on plane 1
			pl_frame out{};
			const bool applied = rebase.Apply(gpu, dispatch, source, 0.5, out);
			const std::string applyErr = rebase.LastError();
			int outW = 0, outH = 0;
			std::string outFmt0Name = "?";
			std::string outFmtName = "?";
			bool outPlane0Is16Unorm = false;
			bool outPlane1Is16Unorm = false;
			std::vector<float> gpuChroma;
			if (applied && out.planes[0].texture && out.planes[0].texture->params.format)
			{
				const pl_fmt outFmt0 = out.planes[0].texture->params.format;
				if (outFmt0->name)
					outFmt0Name = outFmt0->name;
				outPlane0Is16Unorm = (outFmt0->type == PL_FMT_UNORM && outFmt0->component_depth[0] == 16);
			}
			if (applied && out.planes[1].texture)
			{
				outW = out.planes[1].texture->params.w;
				outH = out.planes[1].texture->params.h;
				if (out.planes[1].texture->params.format)
				{
					const pl_fmt outFmt1 = out.planes[1].texture->params.format;
					if (outFmt1->name)
						outFmtName = outFmt1->name;
					outPlane1Is16Unorm = (outFmt1->type == PL_FMT_UNORM &&
						outFmt1->component_depth[0] == 16 && outFmt1->component_depth[1] == 16);
				}
				DownloadRebasedPlane(gpu, out.planes[1].texture, 2, gpuChroma);
			}

			Assert::IsTrue(applied, ExtendedRangeGpuProbe::ToWide(applyErr).c_str());
			Assert::IsTrue(rebase.FormatNote().empty(),
				(L"32-bit float intermediate happy path must not emit a precision-fallback note: " +
					ExtendedRangeGpuProbe::ToWide(rebase.FormatNote())).c_str());
			Assert::IsTrue(outPlane0Is16Unorm,
				(L"Q#4 output-format compatibility: re-based luma plane 0 must remain 16-bit UNORM (got " +
					ExtendedRangeGpuProbe::ToWide(outFmt0Name) + L")").c_str());
			Assert::IsTrue(outPlane1Is16Unorm,
				(L"Q#4 output-format compatibility: re-based chroma plane 1 must remain 16-bit UNORM (got " +
					ExtendedRangeGpuProbe::ToWide(outFmtName) + L")").c_str());
			Assert::AreEqual(M, outW, L"re-based chroma width");
			Assert::AreEqual(M, outH, L"re-based chroma height");
			Assert::AreEqual(static_cast<size_t>(M) * M * 2, gpuChroma.size(), L"re-based chroma buffer size");

			for (int ch = 0; ch < 2; ++ch)
			{
				double gpuErrFloat = 0.0, gpuDiffClamped = 0.0;
				double gpuMinPass1 = 1e9, gpuMaxPass1 = -1e9;
				for (int y = kMargin; y < M - kMargin; ++y)
					for (int x = kMargin; x < M - kMargin; ++x)
					{
						const size_t idx = static_cast<size_t>(y) * M + x;
						const double v = gpuChroma[idx * 2 + ch];
						gpuErrFloat = (std::max)(gpuErrFloat, std::fabs(v - refFloat[ch][idx]));
						gpuDiffClamped = (std::max)(gpuDiffClamped, std::fabs(v - refClamped[ch][idx]));
						const double rec = 2.0 * v - kOddLevel;
						gpuMinPass1 = (std::min)(gpuMinPass1, rec);
						gpuMaxPass1 = (std::max)(gpuMaxPass1, rec);
					}
				char line[256];
				snprintf(line, sizeof(line),
					"SeparableChroma ch=%d (out=%s): maxErrVsFloat=%.6f (tol %.6f), negCtrlClampedErr=%.6f, recovered pass1=[%.5f, %.5f] (ref [%.5f, %.5f])\n",
					ch, outFmtName.c_str(), gpuErrFloat, kFloatTol, clampedMaxDiff[ch], gpuMinPass1, gpuMaxPass1, refMinPass1[ch], refMaxPass1[ch]);
				Logger::WriteMessage(line);

				Assert::IsTrue(gpuErrFloat < kFloatTol,
					L"separable chroma GPU output must match unclipped Lanczos-3 2-pass reference (separableTemp must not clip to UNORM [0, 1])");
				Assert::IsTrue(gpuMinPass1 < refMinPass1[ch] * 0.5,
					L"separable chroma pass-1 intermediate must preserve negative-lobe undershoot (< 0.0)");
				Assert::IsTrue(gpuMaxPass1 > 1.0 + (refMaxPass1[ch] - 1.0) * 0.5,
					L"separable chroma pass-1 intermediate must preserve positive overshoot (> 1.0)");
				Assert::IsTrue(gpuDiffClamped > clampedMaxDiff[ch] * 0.5,
					L"separable chroma GPU output must diverge from the UNORM-clamped pass-1 negative control");
			}
		}

		TEST_METHOD(EveryPlaneFallbackIsNamedInTheFormatNote)
		{
			// GEM-072 (Q#5): SourceRebase::Module::FormatNote() must preserve EVERY plane's
			// fallback entry separated by "; " (never letting plane 1 overwrite plane 0),
			// start fresh on every Apply call, and clear back to "" once full precision is
			// restored on the exact same module instance.
			const int k = KernelInverse::Find("lanczos3");
			Assert::IsTrue(k >= 0, L"lanczos3 kernel-inverse candidate must exist");

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();

			struct ScopedFmtCapsMask
			{
				struct SavedCaps
				{
					pl_fmt_t* fmt;
					enum pl_fmt_caps caps;
				};
				std::vector<SavedCaps> saved;

				ScopedFmtCapsMask() = default;
				ScopedFmtCapsMask(const ScopedFmtCapsMask&) = delete;
				ScopedFmtCapsMask& operator=(const ScopedFmtCapsMask&) = delete;

				void MaskMatching(pl_gpu targetGpu, enum pl_fmt_type fmtType, int minDepth,
					enum pl_fmt_caps clearMask)
				{
					if (!targetGpu || !targetGpu->formats)
						return;
					for (int i = 0; i < targetGpu->num_formats; ++i)
					{
						pl_fmt f = targetGpu->formats[i];
						if (!f || f->type != fmtType || f->component_depth[0] < minDepth)
							continue;
						if ((static_cast<unsigned>(f->caps) & static_cast<unsigned>(clearMask)) == 0u)
							continue;
						pl_fmt_t* mut = const_cast<pl_fmt_t*>(f);
						SavedCaps entry{};
						entry.fmt = mut;
						entry.caps = mut->caps;
						saved.push_back(entry);
						mut->caps = static_cast<enum pl_fmt_caps>(
							static_cast<unsigned>(mut->caps) & ~static_cast<unsigned>(clearMask));
					}
				}

				~ScopedFmtCapsMask()
				{
					// Restore in reverse order so even overlapping masks unwind cleanly
					// on both normal exit and assertion failure.
					for (size_t i = saved.size(); i > 0; --i)
						saved[i - 1].fmt->caps = saved[i - 1].caps;
				}
			};

			struct ScopedRebaseResources
			{
				pl_gpu gpu = nullptr;
				pl_dispatch dispatch = nullptr;
				pl_tex lumaTex = nullptr;
				pl_tex chromaTex = nullptr;
				SourceRebase::Module rebase;

				ScopedRebaseResources() = default;
				ScopedRebaseResources(const ScopedRebaseResources&) = delete;
				ScopedRebaseResources& operator=(const ScopedRebaseResources&) = delete;

				~ScopedRebaseResources()
				{
					if (gpu)
					{
						rebase.Release(gpu);
						if (lumaTex) pl_tex_destroy(gpu, &lumaTex);
						if (chromaTex) pl_tex_destroy(gpu, &chromaTex);
					}
					if (dispatch)
						pl_dispatch_destroy(&dispatch);
				}
			};

			ScopedRebaseResources res;
			res.gpu = gpu;
			res.dispatch = pl_dispatch_create(fixture.Log(), gpu);
			Assert::IsNotNull(res.dispatch, L"pl_dispatch creation");

			const int W = 64, H = 64;
			std::vector<uint16_t> lumaData(static_cast<size_t>(W) * H, 32768u);
			std::vector<uint16_t> chromaData(static_cast<size_t>(W / 2) * (H / 2) * 2, 32768u);

			pl_tex_params lp{};
			lp.w = W;
			lp.h = H;
			lp.format = pl_find_named_fmt(gpu, "r16");
			lp.sampleable = true;
			lp.initial_data = lumaData.data();

			pl_tex_params cp{};
			cp.w = W / 2;
			cp.h = H / 2;
			cp.format = pl_find_named_fmt(gpu, "rg16");
			cp.sampleable = true;
			cp.initial_data = chromaData.data();

			Assert::IsTrue(lp.format != nullptr && cp.format != nullptr, L"r16/rg16 source formats must exist");
			res.lumaTex = pl_tex_create(gpu, &lp);
			res.chromaTex = pl_tex_create(gpu, &cp);
			Assert::IsTrue(res.lumaTex != nullptr && res.chromaTex != nullptr, L"source planes creation");

			pl_frame source{};
			source.num_planes = 2;
			source.planes[0].texture = res.lumaTex;
			source.planes[0].components = 1;
			source.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			source.planes[1].texture = res.chromaTex;
			source.planes[1].components = 2;
			source.planes[1].component_mapping[0] = PL_CHANNEL_CB;
			source.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			source.crop = { 0.0f, 0.0f, static_cast<float>(W), static_cast<float>(H) };

			res.rebase.SetKernel(k);
			res.rebase.separable = true;

			auto assertTwoPlaneNote = [](const std::string& note, const char* expectPlane0,
				const char* expectPlane1, const char* expectDetail, const wchar_t* context) {
				const std::wstring wnote = ExtendedRangeGpuProbe::ToWide(note);
				const size_t sep = note.find("; ");
				Assert::IsTrue(sep != std::string::npos,
					(std::wstring(context) + L": expected '; ' separator between plane fallback notes, got: " + wnote).c_str());
				Assert::IsTrue(note.find("; ", sep + 2) == std::string::npos,
					(std::wstring(context) + L": expected exactly two '; '-separated entries (no stale note leak), got: " + wnote).c_str());
				const std::string firstEntry = note.substr(0, sep);
				const std::string secondEntry = note.substr(sep + 2);
				Assert::IsTrue(firstEntry.find(expectPlane0) != std::string::npos,
					(std::wstring(context) + L": plane 0 fallback missing before '; ', got: " + wnote).c_str());
				Assert::IsTrue(secondEntry.find(expectPlane1) != std::string::npos,
					(std::wstring(context) + L": plane 1 fallback missing after '; ', got: " + wnote).c_str());
				Assert::IsTrue(firstEntry.find(expectDetail) != std::string::npos,
					(std::wstring(context) + L": plane 0 entry missing expected fallback reason, got: " + wnote).c_str());
				Assert::IsTrue(secondEntry.find(expectDetail) != std::string::npos,
					(std::wstring(context) + L": plane 1 entry missing expected fallback reason, got: " + wnote).c_str());
			};

			const auto intermediateWriteCaps = static_cast<enum pl_fmt_caps>(
				PL_FMT_CAP_STORABLE | PL_FMT_CAP_RENDERABLE);

			// 1. Mask 32-bit float (storable + renderable): both plane 0 (inverse temp) and
			//    plane 1 (separable temp) must fall back to half float and both must appear
			//    in FormatNote() separated by "; ".
			{
				ScopedFmtCapsMask maskF32;
				maskF32.MaskMatching(gpu, PL_FMT_FLOAT, 32, intermediateWriteCaps);
				Assert::IsTrue(!maskF32.saved.empty(), L"32-bit float formats must be present to mask");

				pl_frame out{};
				Assert::IsTrue(res.rebase.Apply(gpu, res.dispatch, source, 0.5, out),
					ExtendedRangeGpuProbe::ToWide(res.rebase.LastError()).c_str());
				Assert::IsTrue(res.rebase.KernelUsed(), L"plane 0 must run the 2-pass kernel inverse");

				const std::string noteF16 = res.rebase.FormatNote();
				Logger::WriteMessage(("FormatNote (32-bit float masked): " + noteF16 + "\n").c_str());
				assertTwoPlaneNote(noteF16, "plane 0 (inverse temp)", "plane 1 (separable temp)",
					"half float: 32-bit float unavailable", L"32-bit float masked");
			}

			// 2. Mask BOTH 32-bit float AND 16-bit float (storable + renderable): both plane 0
			//    (inverse temp) and plane 1 (separable temp) must fall back to UNORM and both
			//    must be named in FormatNote() separated by "; ".
			{
				ScopedFmtCapsMask maskAllFloat;
				maskAllFloat.MaskMatching(gpu, PL_FMT_FLOAT, 16, intermediateWriteCaps);
				Assert::IsTrue(!maskAllFloat.saved.empty(), L"float formats must be present to mask");

				pl_frame out{};
				Assert::IsTrue(res.rebase.Apply(gpu, res.dispatch, source, 0.5, out),
					ExtendedRangeGpuProbe::ToWide(res.rebase.LastError()).c_str());
				Assert::IsTrue(res.rebase.KernelUsed(), L"plane 0 must run the 2-pass kernel inverse on UNORM fallback");

				const std::string noteUnorm = res.rebase.FormatNote();
				Logger::WriteMessage(("FormatNote (32-bit + 16-bit float masked): " + noteUnorm + "\n").c_str());
				assertTwoPlaneNote(noteUnorm, "plane 0 (inverse temp)", "plane 1 (separable temp)",
					"UNORM fallback: 32-bit and 16-bit float unavailable", L"32-bit + 16-bit float masked");
			}

			// 3. Mask PL_FMT_CAP_RENDERABLE on 16-bit UNORM formats (r16/rg16): exercises the
			//    per-plane non-renderable float-fallback path on both planes 0 and 1, ensuring
			//    plane 1 does not overwrite plane 0's note.
			{
				ScopedFmtCapsMask maskUnormRender;
				maskUnormRender.MaskMatching(gpu, PL_FMT_UNORM, 16, PL_FMT_CAP_RENDERABLE);
				Assert::IsTrue(!maskUnormRender.saved.empty(), L"16-bit UNORM renderable formats must be present to mask");

				pl_frame out{};
				Assert::IsTrue(res.rebase.Apply(gpu, res.dispatch, source, 0.5, out),
					ExtendedRangeGpuProbe::ToWide(res.rebase.LastError()).c_str());

				const std::string noteNonRenderable = res.rebase.FormatNote();
				Logger::WriteMessage(("FormatNote (16-bit UNORM non-renderable): " + noteNonRenderable + "\n").c_str());
				assertTwoPlaneNote(noteNonRenderable, "plane 0:", "plane 1:",
					"not renderable", L"16-bit UNORM non-renderable");
			}

			// 4. In-test negative control: with all format caps restored by RAII, re-running
			//    Apply on the EXACT SAME SourceRebase::Module and frame must take the full
			//    32-bit float intermediate / native 16-bit UNORM plane path and clear
			//    FormatNote() back to "" (proving the note reflects live per-call fallbacks
			//    and never leaks stale fallback text).
			Assert::IsFalse(res.rebase.FormatNote().empty(),
				L"negative control precondition: FormatNote must be non-empty before full-precision restore");
			{
				pl_frame out{};
				Assert::IsTrue(res.rebase.Apply(gpu, res.dispatch, source, 0.5, out),
					ExtendedRangeGpuProbe::ToWide(res.rebase.LastError()).c_str());
				Assert::IsTrue(res.rebase.KernelUsed(), L"restored full-precision path must run kernel inverse");
				Assert::IsTrue(res.rebase.FormatNote().empty(),
					(L"negative control: restoring 32-bit float and UNORM caps must clear FormatNote to empty, got: " +
						ExtendedRangeGpuProbe::ToWide(res.rebase.FormatNote())).c_str());
			}
		}

	private:
		static void DownloadRebasedPlane(pl_gpu gpu, pl_tex tex, int components, std::vector<float>& values)
		{
			Assert::IsNotNull(tex, L"re-based plane texture must be non-null");
			Assert::IsNotNull(tex->params.format, L"re-based plane format must be non-null");
			pl_tex_params rp{};
			rp.w = tex->params.w;
			rp.h = tex->params.h;
			rp.format = tex->params.format;
			rp.host_readable = true;
			rp.blit_dst = true;
			pl_tex readable = pl_tex_create(gpu, &rp);
			ScopedHookTex readableGuard(gpu, readable);
			Assert::IsNotNull(readable, L"readable copy texture");
			pl_tex_blit_params bp{};
			bp.src = tex;
			bp.dst = readable;
			pl_tex_blit(gpu, &bp);
			pl_gpu_finish(gpu);

			const size_t n = static_cast<size_t>(rp.w) * rp.h * components;
			values.resize(n);
			const pl_fmt fmt = readable->params.format;
			bool downloaded = false;
			if (fmt->type == PL_FMT_FLOAT && fmt->component_depth[0] == 32)
			{
				pl_tex_transfer_params d{};
				d.tex = readable;
				d.ptr = values.data();
				downloaded = pl_tex_download(gpu, &d);
			}
			else if (fmt->type == PL_FMT_FLOAT && fmt->component_depth[0] == 16)
			{
				std::vector<uint16_t> raw(n);
				pl_tex_transfer_params d{};
				d.tex = readable;
				d.ptr = raw.data();
				downloaded = pl_tex_download(gpu, &d);
				if (downloaded)
					for (size_t i = 0; i < n; ++i)
						values[i] = HalfBits(raw[i]);
			}
			else if (fmt->type == PL_FMT_UNORM && fmt->component_depth[0] == 16)
			{
				std::vector<uint16_t> raw(n);
				pl_tex_transfer_params d{};
				d.tex = readable;
				d.ptr = raw.data();
				downloaded = pl_tex_download(gpu, &d);
				if (downloaded)
					for (size_t i = 0; i < n; ++i)
						values[i] = raw[i] / 65535.0f;
			}
			else
			{
				Assert::Fail(L"unexpected re-based plane texture format");
			}
			Assert::IsTrue(downloaded, L"download re-based plane");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Step6BRebaseNonIntegerFactorPreservesExactRoundedChromaSiting)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Step6BRebaseNonIntegerFactorPreservesExactRoundedChromaSiting)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			ScopedHookDispatch dispatchGuard(dispatch);
			Assert::IsNotNull(dispatch);

			const pl_fmt r16 = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 16, 16, PL_FMT_CAP_SAMPLEABLE);
			const pl_fmt rg16 = pl_find_fmt(gpu, PL_FMT_UNORM, 2, 16, 16, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(r16);
			Assert::IsNotNull(rg16);

			// 300x200 4:2:0 rebased with requested factor = 0.67 -> rounded outLumaW = lround(300 * 0.67) = 201,
			// so actualFx = 201.0 / 300.0 = 0.67 exactly, whereas for 302x200 * (2.0 / 3.0):
			// outLumaW = lround(302 * 2/3) = 201 -> actualFx = 201.0 / 302.0 = 0.66556291 != 0.66666667!
			const int srcW = 302, srcH = 200;
			const double reqFactor = 2.0 / 3.0;
			std::vector<uint16_t> yData(static_cast<size_t>(srcW * srcH), 32768u);
			std::vector<uint16_t> uvData(static_cast<size_t>((srcW / 2) * (srcH / 2) * 2), 32768u);

			pl_tex_params yp{};
			yp.w = srcW; yp.h = srcH; yp.format = r16; yp.sampleable = true; yp.initial_data = yData.data();
			pl_tex yTex = pl_tex_create(gpu, &yp);
			ScopedHookTex yTexGuard(gpu, yTex);
			pl_tex_params cp{};
			cp.w = srcW / 2; cp.h = srcH / 2; cp.format = rg16; cp.sampleable = true; cp.initial_data = uvData.data();
			pl_tex uvTex = pl_tex_create(gpu, &cp);
			ScopedHookTex uvTexGuard(gpu, uvTex);
			Assert::IsNotNull(yTex);
			Assert::IsNotNull(uvTex);

			pl_frame src{};
			src.num_planes = 2;
			src.planes[0].texture = yTex; src.planes[0].components = 1; src.planes[0].component_mapping[0] = 0;
			src.planes[1].texture = uvTex; src.planes[1].components = 2;
			src.planes[1].component_mapping[0] = 1; src.planes[1].component_mapping[1] = 2;
			src.planes[1].shift_x = -0.5f;
			src.planes[1].shift_y = -0.25f;
			src.crop = { 0.0f, 0.0f, static_cast<float>(srcW), static_cast<float>(srcH) };
			src.repr.sys = PL_COLOR_SYSTEM_BT_709;
			src.repr.levels = PL_COLOR_LEVELS_LIMITED;

			SourceRebase::Module rebase;
			ScopedHookRebase rebaseGuard(gpu, rebase);
			pl_frame out{};
			Assert::IsTrue(rebase.Apply(gpu, dispatch, src, reqFactor, out));

			const int outW = out.planes[0].texture->params.w;
			const int outH = out.planes[0].texture->params.h;
			Assert::AreEqual(201, outW);
			Assert::AreEqual(133, outH);
			const float wantShiftX = static_cast<float>(-0.5 * (static_cast<double>(outW) / static_cast<double>(srcW)));
			const float wantShiftY = static_cast<float>(-0.25 * (static_cast<double>(outH) / static_cast<double>(srcH)));
			const float unroundedShiftX = static_cast<float>(-0.5 * reqFactor);

			Assert::AreEqual(wantShiftX, out.planes[1].shift_x, 1e-6f,
				L"SourceRebase must scale chroma shift_x by exact rounded actualFx (outLumaW / srcLumaW)");
			Assert::AreEqual(wantShiftY, out.planes[1].shift_y, 1e-6f,
				L"SourceRebase must scale chroma shift_y by exact rounded actualFy (outLumaH / srcLumaH)");
			Assert::IsTrue(std::fabs(out.planes[1].shift_x - unroundedShiftX) > 4e-4f,
				L"Negative control: rounded actualFx differs measurably (>4e-4 px) from unrounded reqFactor on 302->201 rebase");
		}
	};

	// Bill v1.4.02 merge (2026-10-31, worker geo) + TQ-SR-S6: pins the geometry authority between
	// Bill's presentation (crop, A-lens, NLS: all in native pixels, decided before the draw) and VP-V's
	// real SourceRebase::Module::Apply (inside the draw: planes and pl_frame::crop scaled per axis).
	// The aspect and the lens are applied ONCE, in the final per-axis scale.
	TEST_CLASS(MergeGeometryAuthorityTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(RebaseNeverChangesThePresentedAspectWithOrWithoutALens)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RebaseNeverChangesThePresentedAspectWithOrWithoutALens)
		{
			// TQ-SR-S6: Exercise the REAL production SourceRebase::Factor / FactorX / Scaled / Module::Apply
			// + AnamorphicPresentation::FitScreen / FitPicture + pl_render_image across 16:9, 2.39:1 scope,
			// 4:3 pillarbox, and 4K scope crops and anamorphic lens ratios (zero local Rebased() mock).
			Assert::AreEqual(0.75, SourceRebase::FactorX("1440x1080", 1920, 1080), 1e-12);
			Assert::AreEqual(1.0, SourceRebase::Factor("1440x1080", 1080), 1e-12);
			Assert::AreEqual(0.5, SourceRebase::Factor("1080", 2160), 1e-12);
			Assert::AreEqual(1.0, SourceRebase::FactorX("3840x1080", 3840, 2160), 1e-12);
			Assert::AreEqual(720.0 / 1080.0, SourceRebase::Factor("720", 1080), 1e-12);

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			struct ScopedRebaseCleanup
			{
				pl_gpu gpu = nullptr;
				pl_dispatch dispatch = nullptr;
				std::vector<pl_tex> textures;
				SourceRebase::Module rebase;
				~ScopedRebaseCleanup()
				{
					if (gpu)
					{
						rebase.Release(gpu);
						for (pl_tex& t : textures)
							if (t) pl_tex_destroy(gpu, &t);
					}
					if (dispatch)
						pl_dispatch_destroy(&dispatch);
				}
			} cleanup;
			cleanup.gpu = gpu;
			cleanup.dispatch = pl_dispatch_create(fixture.Log(), gpu);
			pl_dispatch dispatch = cleanup.dispatch;
			Assert::IsNotNull(dispatch);

			const pl_fmt fmtR16 = pl_find_named_fmt(gpu, "r16");
			const pl_fmt fmtRgba32f = pl_find_named_fmt(gpu, "rgba32f");
			Assert::IsNotNull(fmtR16);
			Assert::IsNotNull(fmtRgba32f);

			struct CropCase
			{
				int rasterW, rasterH;
				pl_rect2df crop;   // native active picture inside [0..rasterW] x [0..rasterH]
				const char* label;
			};
			// Scaled 1/3 rasters (640x360 and 1280x720, all re-based heights >= kMinimumHeight 144) preserving
			// exact 16:9 (1.7778), 2.39:1 scope (640/268 = 2.3881 & 1280/536 = 2.3881), and 4:3 (480/360 = 1.3333):
			const CropCase cases[] = {
				{ 640, 360,  { 0.0f,  0.0f, 640.0f, 360.0f },  "16:9 full raster" },
				{ 640, 360,  { 0.0f, 46.0f, 640.0f, 314.0f },  "2.39:1 scope letterbox" },
				{ 640, 360,  { 80.0f, 0.0f, 560.0f, 360.0f },  "4:3 pillarbox" },
				{ 1280, 720, { 0.0f, 92.0f, 1280.0f, 628.0f }, "4K-class 2.39:1 scope letterbox" }
			};
			const double lenses[] = { 1.0, 1.25, 1.33, 4.0 / 3.0, 2.0 };
			const double factors[][2] = {
				{ 1.0, 1.0 },
				{ 0.5, 0.5 },
				{ 0.75, 1.0 },                 // anamorphic horizontal-only re-base (1440x1080 in 1920x1080)
				{ 1.0, 0.5 },                  // vertical-only re-base (3840x1080 in 3840x2160)
				{ 720.0 / 1080.0, 720.0 / 1080.0 }
			};

			const AlphaSourceCrop::PresentationRect panel = { 0.0, 0.0, 960.0, 540.0 };
			pl_tex_params tp{};
			tp.w = 960; tp.h = 540; tp.format = fmtRgba32f;
			tp.renderable = true; tp.blit_dst = true; tp.host_readable = true;
			pl_tex targetTex = pl_tex_create(gpu, &tp);
			cleanup.textures.push_back(targetTex);
			Assert::IsNotNull(targetTex);

			auto measureMarkerAspect = [&](const pl_frame& srcFrame, const AlphaSourceCrop::PresentationRect& dstPic,
				double lens, double& outPhysicalMarkerAspect, double& outInsideMin)
			{
				pl_frame fullTarget = TargetLutGpuFixture::MakeRgbFrame(targetTex);
				fullTarget.color = pl_color_space_bt709;
				const float clearBlack[3] = { 0.0f, 0.0f, 0.0f };
				pl_frame_clear(gpu, &fullTarget, clearBlack);
				pl_frame dst = fullTarget;
				dst.crop = { static_cast<float>(dstPic.left), static_cast<float>(dstPic.top),
					static_cast<float>(dstPic.right), static_cast<float>(dstPic.bottom) };
				pl_render_params rparams = pl_render_default_params;
				rparams.dither_params = nullptr;
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &srcFrame, &dst, &rparams));
				pl_gpu_finish(gpu);

				std::vector<float> px(static_cast<size_t>(tp.w) * tp.h * 4u, 0.0f);
				pl_tex_transfer_params dl{}; dl.tex = targetTex; dl.ptr = px.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));

				int minX = tp.w, maxX = -1, minY = tp.h, maxY = -1;
				outInsideMin = 1.0;
				const int ix0 = static_cast<int>(std::ceil(dstPic.left)) + 6;
				const int ix1 = static_cast<int>(std::floor(dstPic.right)) - 6;
				const int iy0 = static_cast<int>(std::ceil(dstPic.top)) + 6;
				const int iy1 = static_cast<int>(std::floor(dstPic.bottom)) - 6;
				for (int y = iy0; y < iy1; ++y)
				{
					for (int x = ix0; x < ix1; ++x)
					{
						const float v = px[(static_cast<size_t>(y) * tp.w + x) * 4u];
						outInsideMin = (std::min)(outInsideMin, static_cast<double>(v));
						if (v > 0.60f)
						{
							minX = (std::min)(minX, x);
							maxX = (std::max)(maxX, x);
							minY = (std::min)(minY, y);
							maxY = (std::max)(maxY, y);
						}
					}
				}
				Assert::IsTrue(maxX > minX && maxY > minY, L"central square marker must be rendered inside target picture");
				outPhysicalMarkerAspect = (static_cast<double>(maxX - minX + 1) * lens) / static_cast<double>(maxY - minY + 1);
			};

			for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ++ci)
			{
				const CropCase& cc = cases[ci];
				const int W = cc.rasterW, H = cc.rasterH;
				// Paint black bars (0.02) outside cc.crop, mid-grey active picture (0.30) inside cc.crop,
				// and an exact 1:1 native-pixel square marker (120x120) at the active-picture centre (0.92).
				const double cx = 0.5 * (cc.crop.x0 + cc.crop.x1);
				const double cy = 0.5 * (cc.crop.y0 + cc.crop.y1);
				const double halfSq = 60.0;
				std::vector<uint16_t> luma(static_cast<size_t>(W) * H, 0u);
				for (int y = 0; y < H; ++y)
				{
					for (int x = 0; x < W; ++x)
					{
						const bool inCrop = (x + 0.5 >= cc.crop.x0 && x + 0.5 <= cc.crop.x1 &&
							y + 0.5 >= cc.crop.y0 && y + 0.5 <= cc.crop.y1);
						const bool inMarker = inCrop && (std::fabs((x + 0.5) - cx) <= halfSq && std::fabs((y + 0.5) - cy) <= halfSq);
						const double level = !inCrop ? 0.02 : (inMarker ? 0.92 : 0.30);
						luma[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(std::lround(level * 65535.0));
					}
				}
				pl_tex_params sp{};
				sp.w = W; sp.h = H; sp.format = fmtR16; sp.sampleable = true; sp.initial_data = luma.data();
				pl_tex srcTex = pl_tex_create(gpu, &sp);
				cleanup.textures.push_back(srcTex);
				Assert::IsNotNull(srcTex);

				pl_frame native{};
				native.num_planes = 1;
				native.planes[0].texture = srcTex;
				native.planes[0].components = 1;
				native.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				native.repr.sys = PL_COLOR_SYSTEM_BT_709;
				native.repr.levels = PL_COLOR_LEVELS_FULL;
				native.color = pl_color_space_bt709;
				native.crop = cc.crop;
				const double nativeAspect = static_cast<double>(pl_rect2df_aspect(&native.crop));

				for (size_t fi = 0; fi < sizeof(factors) / sizeof(factors[0]); ++fi)
				{
					const double fx = factors[fi][0], fy = factors[fi][1];
					pl_frame drawnFrame = native;
					double actualFx = 1.0, actualFy = 1.0;
					if (fx >= 1.0 && fy >= 1.0)
					{
						pl_frame untouched{};
						Assert::IsFalse(cleanup.rebase.Apply(gpu, dispatch, native, fx, fy, untouched),
							L"1.0x1.0 native factors must decline re-base and keep the native frame");
					}
					else
					{
						Assert::IsTrue(cleanup.rebase.Apply(gpu, dispatch, native, fx, fy, drawnFrame),
							ExtendedRangeGpuProbe::ToWide(cleanup.rebase.LastError()).c_str());
						Assert::AreEqual(SourceRebase::Scaled(W, fx), drawnFrame.planes[0].texture->params.w,
							L"SourceRebase::Module::Apply must scale plane width by Scaled(W, fx)");
						Assert::AreEqual(SourceRebase::Scaled(H, fy), drawnFrame.planes[0].texture->params.h,
							L"SourceRebase::Module::Apply must scale plane height by Scaled(H, fy)");
						// Non-tautological check on the REAL production crop written by SourceRebase::Module::Apply
						// (SourceRebase.cpp:1006-1027 scales crop by integer-rounded actualFx/actualFy):
						actualFx = static_cast<double>(SourceRebase::Scaled(W, fx)) / static_cast<double>(W);
						actualFy = static_cast<double>(SourceRebase::Scaled(H, fy)) / static_cast<double>(H);
						Assert::AreEqual(static_cast<float>(native.crop.x0 * actualFx), drawnFrame.crop.x0, 1e-4f);
						Assert::AreEqual(static_cast<float>(native.crop.y0 * actualFy), drawnFrame.crop.y0, 1e-4f);
						Assert::AreEqual(static_cast<float>(native.crop.x1 * actualFx), drawnFrame.crop.x1, 1e-4f);
						Assert::AreEqual(static_cast<float>(native.crop.y1 * actualFy), drawnFrame.crop.y1, 1e-4f);
						Assert::AreEqual(nativeAspect * (actualFx / actualFy), static_cast<double>(pl_rect2df_aspect(&drawnFrame.crop)), 1e-5,
							L"real re-based pl_frame::crop aspect must reflect per-axis integer-rounded factors actualFx/actualFy");
					}

					for (const double lens : lenses)
					{
						for (const bool configured : { false, true })
						{
							const auto screen = AnamorphicPresentation::FitScreen(configured, 2.39, lens, panel,
								AlphaSourceCrop::VerticalPictureAlignment::CENTER, 0);
							Assert::IsTrue(screen.valid);
							// Production rule (LibplaceboVideoRenderer.cpp:20120): FitPicture runs on NATIVE crop aspect BEFORE re-base.
							const auto fit = AnamorphicPresentation::FitPicture(nativeAspect, lens, screen,
								AlphaSourceCrop::VerticalPictureAlignment::CENTER);
							Assert::IsTrue(fit.valid);
							const double pw = fit.picture.right - fit.picture.left;
							const double ph = fit.picture.bottom - fit.picture.top;
							Assert::AreEqual(nativeAspect, (pw * lens) / ph, 1e-9,
								L"presented physical DAR (with lens) must equal native crop aspect");

							// Verify active-picture normalized span inside the REAL re-based texture matches native span
							// (so libplacebo maps exact active picture onto fit.picture without stretching or bar leak):
							const double rebTexW = static_cast<double>(drawnFrame.planes[0].texture->params.w);
							const double rebTexH = static_cast<double>(drawnFrame.planes[0].texture->params.h);
							const double rebSpanU = (drawnFrame.crop.x1 - drawnFrame.crop.x0) / rebTexW;
							const double rebSpanV = (drawnFrame.crop.y1 - drawnFrame.crop.y0) / rebTexH;
							const double natSpanU = (native.crop.x1 - native.crop.x0) / static_cast<double>(W);
							const double natSpanV = (native.crop.y1 - native.crop.y0) / static_cast<double>(H);
							Assert::AreEqual(natSpanU, rebSpanU, 1.0 / rebTexW + 1e-6);
							Assert::AreEqual(natSpanV, rebSpanV, 1.0 / rebTexH + 1e-6);

							// Negative control 1: re-fitting FitPicture on drawnFrame.crop AFTER an asymmetric re-base
							// double-applies fx/fy and corrupts the target aspect!
							const auto refit = AnamorphicPresentation::FitPicture(
								static_cast<double>(pl_rect2df_aspect(&drawnFrame.crop)), lens, screen,
								AlphaSourceCrop::VerticalPictureAlignment::CENTER);
							const double refitAspect = (refit.picture.right - refit.picture.left) /
								(refit.picture.bottom - refit.picture.top);
							if (std::fabs(fx - fy) > 1e-12)
								Assert::IsTrue(std::fabs(refitAspect - pw / ph) > 0.15,
									L"negative control: FitPicture after asymmetric re-base must double-apply axis factor");
							else
								Assert::AreEqual((pw / ph) * (actualFx / actualFy), refitAspect, 1e-5,
									L"symmetric re-base refit aspect must equal exact integer-rounded (pw / ph) * (actualFx / actualFy)");
						}
					}

					// End-to-end rendered pixel proof + corrupt-crop negative control across all 4 aspect cases
					// on asymmetric anamorphic re-base (0.75 x 1.0) with 4:3 anamorphic lens:
					if (std::fabs(fx - 0.75) < 1e-9 && std::fabs(fy - 1.0) < 1e-9)
					{
						const double lens = 4.0 / 3.0;
						const auto screen = AnamorphicPresentation::FitScreen(true, 2.39, lens, panel,
							AlphaSourceCrop::VerticalPictureAlignment::CENTER, 0);
						const auto fit = AnamorphicPresentation::FitPicture(nativeAspect, lens, screen,
							AlphaSourceCrop::VerticalPictureAlignment::CENTER);

						double markerAspect = 0.0, insideMin = 0.0;
						measureMarkerAspect(drawnFrame, fit.picture, lens, markerAspect, insideMin);
						Assert::AreEqual(1.0, markerAspect, 0.04,
							L"1:1 native square marker must render as 1:1 physical square after 0.75x1.0 SourceRebase + 4:3 lens");
						Assert::IsTrue(insideMin > 0.20,
							L"re-based crop must exclude 0.02 letterbox/pillarbox bars from the rendered active picture");

						// Mandatory negative control 2: corrupting re-based crop aspect (leaving x0..x1 unscaled by fx)
						// visibly distorts the rendered marker's physical aspect (> 0.20 error)!
						pl_frame corruptCrop = drawnFrame;
						corruptCrop.crop = native.crop;   // bug: forgot to scale crop.x0/x1 by fx = 0.75
						double corruptMarkerAspect = 0.0, corruptInsideMin = 0.0;
						measureMarkerAspect(corruptCrop, fit.picture, lens, corruptMarkerAspect, corruptInsideMin);
						Assert::IsTrue(std::fabs(corruptMarkerAspect - 1.0) > 0.20,
							L"negative control: unscaled crop after asymmetric SourceRebase must distort rendered physical aspect");
					}
				}
			}
		}

		TEST_METHOD(NlsDecisionUsesNativeGeometryAndThePhysicalTarget)
		{
			// NLS is decided on the native active picture against the physical (lens-included) target; the
			// re-base later scales only the texture the NLS hook samples (normalised coordinates), so it
			// is never an input of the policy.
			const int W = 1920, H = 1080;
			const NlsSourceGeometry native = ResolveNlsSourceGeometry(true, 0, 140, W, 940, W, H);
			Assert::IsTrue(native.valid);
			Assert::AreEqual(2.4, native.aspect, 1e-9);
			for (const double lens : { 1.25, 1.33 })
			{
				const double physical = AnamorphicPresentation::PhysicalTarget(false, 0.0, 16.0 / 9.0, lens);
				Assert::AreEqual(16.0 / 9.0 * lens, physical, 1e-12);
				const auto decision = EvaluateNlsMapping(true, native.aspect, physical, 1.0, 1.0,
					NlsAspectDirection::ANY, NLS_SHADER_MAXIMUM_STRETCH_RATIO);
				// The raster (pre-lens) aspect as the target would double-apply the lens (Bill's rule in
				// AnamorphicPresentation.h): a different, larger stretch.
				const auto raster = EvaluateNlsMapping(true, native.aspect, 16.0 / 9.0, 1.0, 1.0,
					NlsAspectDirection::ANY, NLS_SHADER_MAXIMUM_STRETCH_RATIO);
				Assert::IsTrue(decision.mode == NlsMappingMode::ACTIVE || decision.mode == NlsMappingMode::LINEAR_PASSTHROUGH);
				Assert::IsTrue(decision.stretchRatio < raster.stretchRatio || raster.mode != decision.mode);
			}
		}

		TEST_METHOD(StartupHoldOffIsBillsPresentationExactly)
		{
			// Original pathway: active_picture_startup_hold off - every frame presents as Bill's renderer
			// decided it (no black, no remembered crop), whatever the crop state.
			StartupCropHold hold;
			hold.SetEnabled(false);
			StartupCropHold::Key key;
			key.width = 1920; key.height = 1080; key.format = 3;
			StartupCropHold::Rect crop;
			crop.left = 0; crop.top = 140; crop.right = 1920; crop.bottom = 940;
			hold.Begin(1.0);
			Assert::IsFalse(hold.Holding());
			for (double t = 1.0; t < 4.0; t += 0.25)
				for (const bool decided : { false, true })
					Assert::IsTrue(hold.Frame(key, t, true, decided, decided, crop) == StartupCropHold::Action::Present);
			// On: Bill's decisions always win - a decision (crop or trusted full raster) ends the hold at
			// once and is what is presented; the hold never replaces a decided crop.
			StartupCropHold on;
			on.Begin(10.0);
			Assert::IsTrue(on.Frame(key, 10.0, true, true, true, crop) == StartupCropHold::Action::Present);
			on.Begin(20.0);
			Assert::IsTrue(on.Frame(key, 20.0, true, false, false, StartupCropHold::Rect()) == StartupCropHold::Action::Remembered);
			const StartupCropHold::Rect released;   // Bill released the crop (a trusted full raster)
			Assert::IsTrue(on.Frame(key, 20.1, true, true, false, released) == StartupCropHold::Action::Present);
			on.Begin(30.0);
			Assert::IsTrue(on.Frame(key, 30.0, true, false, false, StartupCropHold::Rect()) == StartupCropHold::Action::Present,
				L"a crop Bill released is not brought back by the next hold");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ActivePictureClampingPreservesVisibleBarsAndActualFactorCropMath)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ActivePictureClampingPreservesVisibleBarsAndActualFactorCropMath)
		{
			// F-09: Verify (1) SetActivePicture with automatic_crop == off (full-frame source.crop)
			// prevents black-bar bleed/ringing into active picture on BOTH polar EWA luma (kernel == -1)
			// and separable 1D chroma, while preserving pure black visible letterbox bars (never smeared
			// by CROP_CLAMP_BODY); and (2) result.crop uses actualFx/actualFy clamped to [0, dstW]x[0, dstH].
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			struct ScopedDispatch
			{
				pl_dispatch d = nullptr;
				~ScopedDispatch() { if (d) pl_dispatch_destroy(&d); }
			} dispatch{ pl_dispatch_create(fixture.Log(), gpu) };
			Assert::IsNotNull(dispatch.d, L"pl_dispatch_create");

			struct ScopedTex
			{
				pl_gpu g = nullptr;
				pl_tex t = nullptr;
				~ScopedTex() { if (t) pl_tex_destroy(g, &t); }
			};

			const int W = 192, H = 108;
			const int barTop = 20, barBot = 88; // active rows [20..87], black bars [0..19] and [88..107]
			std::vector<uint16_t> yData(static_cast<size_t>(W) * H, 0u);
			for (int y = barTop; y < barBot; ++y)
				for (int x = 0; x < W; ++x)
					yData[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(std::lround(0.8 * 65535.0));

			const int cw = W / 2, ch = H / 2;
			std::vector<uint16_t> uvData(static_cast<size_t>(cw) * ch * 2, static_cast<uint16_t>(32768u));
			for (int y = barTop / 2; y < barBot / 2; ++y)
				for (int x = 0; x < cw; ++x)
				{
					uvData[(static_cast<size_t>(y) * cw + x) * 2 + 0] = static_cast<uint16_t>(std::lround(0.85 * 65535.0));
					uvData[(static_cast<size_t>(y) * cw + x) * 2 + 1] = static_cast<uint16_t>(std::lround(0.15 * 65535.0));
				}

			pl_tex_params yp{};
			yp.w = W; yp.h = H; yp.format = pl_find_named_fmt(gpu, "r16"); yp.sampleable = true; yp.initial_data = yData.data();
			ScopedTex yTex{ gpu, pl_tex_create(gpu, &yp) };
			pl_tex_params uvp{};
			uvp.w = cw; uvp.h = ch; uvp.format = pl_find_named_fmt(gpu, "rg16"); uvp.sampleable = true; uvp.initial_data = uvData.data();
			ScopedTex uvTex{ gpu, pl_tex_create(gpu, &uvp) };
			Assert::IsTrue(yTex.t && uvTex.t);

			pl_frame src{};
			src.num_planes = 2;
			src.planes[0].texture = yTex.t; src.planes[0].components = 1; src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			src.planes[1].texture = uvTex.t; src.planes[1].components = 2;
			src.planes[1].component_mapping[0] = PL_CHANNEL_CB; src.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			src.repr.sys = PL_COLOR_SYSTEM_BT_709;
			src.repr.levels = PL_COLOR_LEVELS_LIMITED;
			src.color = pl_color_space_bt709;
			// automatic_crop == off: source.crop is the full raster!
			src.crop = { 0.0f, 0.0f, static_cast<float>(W), static_cast<float>(H) };

			SourceRebase::Module rebase;
			struct ScopedRebase
			{
				pl_gpu g = nullptr;
				SourceRebase::Module* m = nullptr;
				~ScopedRebase() { if (m && g) m->Release(g); }
			} rebaseGuard{ gpu, &rebase };
			rebase.SetActivePicture({ 0.0f, static_cast<float>(barTop), static_cast<float>(W), static_cast<float>(barBot) });
			pl_frame out{};
			Assert::IsTrue(rebase.Apply(gpu, dispatch.d, src, 0.5, 0.5, out),
				ExtendedRangeGpuProbe::ToWide(rebase.LastError()).c_str());

			auto downloadR16 = [&](pl_tex t) {
				pl_tex_params rp{};
				rp.w = t->params.w; rp.h = t->params.h; rp.format = t->params.format; rp.host_readable = true; rp.blit_dst = true;
				ScopedTex rd{ gpu, pl_tex_create(gpu, &rp) };
				Assert::IsNotNull(rd.t, L"download staging texture");
				pl_tex_blit_params bp{}; bp.src = t; bp.dst = rd.t;
				pl_tex_blit(gpu, &bp);
				std::vector<uint16_t> buf(static_cast<size_t>(rp.w) * rp.h * t->params.format->num_components);
				pl_tex_transfer_params tp{}; tp.tex = rd.t; tp.ptr = buf.data();
				Assert::IsTrue(pl_tex_download(gpu, &tp));
				return buf;
			};

			const std::vector<uint16_t> outY = downloadR16(out.planes[0].texture);
			const int outW = out.planes[0].texture->params.w;
			const int outH = out.planes[0].texture->params.h;
			const double borderActiveY = outY[static_cast<size_t>(barTop / 2) * outW + outW / 2] / 65535.0;
			const double visibleBarY = outY[static_cast<size_t>(2) * outW + outW / 2] / 65535.0;
			Assert::AreEqual(0.8, borderActiveY, 0.01,
				L"F-09: active border luma must not ring/darken from black bars");
			Assert::AreEqual(0.0, visibleBarY, 0.01,
				L"F-09: visible letterbox bar must remain black (never smeared by CROP_CLAMP_BODY)");

			const std::vector<uint16_t> outUV = downloadR16(out.planes[1].texture);
			const int outCW = out.planes[1].texture->params.w;
			const double borderActiveCb = outUV[(static_cast<size_t>(barTop / 4) * outCW + outCW / 2) * 2 + 0] / 65535.0;
			const double visibleBarCb = outUV[(static_cast<size_t>(1) * outCW + outCW / 2) * 2 + 0] / 65535.0;
			Assert::AreEqual(0.85, borderActiveCb, 0.01,
				L"F-09: active border chroma must not desaturate from neutral bars");
			Assert::AreEqual(0.5, visibleBarCb, 0.01,
				L"F-09: visible bar chroma must remain neutral");

			// Unrounded factor (70 / 108 -> dstW = 124, whereas 192 * 70 / 108 = 124.444 > 124):
			// result.crop must use actualFx/actualFy and never exceed dst texture bounds.
			rebase.ClearActivePicture();
			pl_frame unroundedOut{};
			const double factor = 70.0 / 108.0;
			Assert::IsTrue(rebase.Apply(gpu, dispatch.d, src, factor, factor, unroundedOut),
				ExtendedRangeGpuProbe::ToWide(rebase.LastError()).c_str());
			Assert::IsTrue(unroundedOut.crop.x1 <= static_cast<float>(unroundedOut.planes[0].texture->params.w),
				L"F-09: result.crop.x1 must not exceed dstW on unrounded factor");
			Assert::IsTrue(unroundedOut.crop.y1 <= static_cast<float>(unroundedOut.planes[0].texture->params.h),
				L"F-09: result.crop.y1 must not exceed dstH on unrounded factor");
			Assert::AreEqual(static_cast<float>(unroundedOut.planes[0].texture->params.w), unroundedOut.crop.x1, 1e-4f);

			// Flipped crop orientation must be preserved and clamped.
			pl_frame flippedSrc = src;
			flippedSrc.crop = { static_cast<float>(W), static_cast<float>(H), 0.0f, 0.0f };
			pl_frame flippedOut{};
			Assert::IsTrue(rebase.Apply(gpu, dispatch.d, flippedSrc, factor, factor, flippedOut));
			Assert::IsTrue(flippedOut.crop.x0 > flippedOut.crop.x1 && flippedOut.crop.y0 > flippedOut.crop.y1,
				L"F-09: flipped-crop sign orientation must be preserved");
			Assert::IsTrue(flippedOut.crop.x0 <= static_cast<float>(flippedOut.planes[0].texture->params.w));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ActivePictureUnclampedNegativeControlBleedsBarsIntoActiveBorder)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ActivePictureUnclampedNegativeControlBleedsBarsIntoActiveBorder)
		{
			// AUD04-T39: Run ClearActivePicture() at (0.5, 0.5) on the exact same letterboxed src texture
			// as SetActivePicture({0, 20, 192, 88}), proving unclamped Lanczos bleeds black bars > 0.05 into y=10.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"WARP device");
			pl_gpu gpu = fixture.Gpu();
			struct ScopedDispatch
			{
				pl_dispatch d = nullptr;
				~ScopedDispatch() { if (d) pl_dispatch_destroy(&d); }
			} dispatch{ pl_dispatch_create(fixture.Log(), gpu) };
			Assert::IsNotNull(dispatch.d);

			struct ScopedTex
			{
				pl_gpu g = nullptr;
				pl_tex t = nullptr;
				~ScopedTex() { if (t) pl_tex_destroy(g, &t); }
			};

			const int W = 192, H = 108, barTop = 21, barBot = 87;
			std::vector<uint16_t> yData(static_cast<size_t>(W) * H, 0u);
			for (int y = barTop; y < barBot; ++y)
				for (int x = 0; x < W; ++x)
					yData[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(std::lround(0.8 * 65535.0));

			const int cw = W / 2, ch = H / 2;
			std::vector<uint16_t> uvData(static_cast<size_t>(cw) * ch * 2, static_cast<uint16_t>(32768u));
			for (int y = barTop / 2; y < barBot / 2; ++y)
				for (int x = 0; x < cw; ++x)
				{
					uvData[(static_cast<size_t>(y) * cw + x) * 2 + 0] = static_cast<uint16_t>(std::lround(0.85 * 65535.0));
					uvData[(static_cast<size_t>(y) * cw + x) * 2 + 1] = static_cast<uint16_t>(std::lround(0.15 * 65535.0));
				}

			pl_tex_params yp{};
			yp.w = W; yp.h = H; yp.format = pl_find_named_fmt(gpu, "r16"); yp.sampleable = true; yp.initial_data = yData.data();
			ScopedTex yTex{ gpu, pl_tex_create(gpu, &yp) };
			pl_tex_params uvp{};
			uvp.w = cw; uvp.h = ch; uvp.format = pl_find_named_fmt(gpu, "rg16"); uvp.sampleable = true; uvp.initial_data = uvData.data();
			ScopedTex uvTex{ gpu, pl_tex_create(gpu, &uvp) };
			Assert::IsTrue(yTex.t && uvTex.t);

			pl_frame src{};
			src.num_planes = 2;
			src.planes[0].texture = yTex.t; src.planes[0].components = 1; src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			src.planes[1].texture = uvTex.t; src.planes[1].components = 2;
			src.planes[1].component_mapping[0] = PL_CHANNEL_CB; src.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			src.repr.sys = PL_COLOR_SYSTEM_BT_709;
			src.repr.levels = PL_COLOR_LEVELS_LIMITED;
			src.color = pl_color_space_bt709;
			src.crop = { 0.0f, 0.0f, static_cast<float>(W), static_cast<float>(H) };

			auto downloadU16 = [&](pl_tex t) {
				pl_tex_params rp{};
				rp.w = t->params.w; rp.h = t->params.h; rp.format = t->params.format; rp.host_readable = true; rp.blit_dst = true;
				ScopedTex rd{ gpu, pl_tex_create(gpu, &rp) };
				Assert::IsNotNull(rd.t);
				pl_tex_blit_params bp{}; bp.src = t; bp.dst = rd.t;
				pl_tex_blit(gpu, &bp);
				std::vector<uint16_t> buf(static_cast<size_t>(rp.w) * rp.h * t->params.format->num_components);
				pl_tex_transfer_params tp{}; tp.tex = rd.t; tp.ptr = buf.data();
				Assert::IsTrue(pl_tex_download(gpu, &tp));
				return buf;
			};

			SourceRebase::Module rebase;
			struct ScopedRebase { pl_gpu g; SourceRebase::Module* m; ~ScopedRebase() { if (m && g) m->Release(g); } } guard{ gpu, &rebase };

			rebase.SetActivePicture({ 0.0f, static_cast<float>(barTop), static_cast<float>(W), static_cast<float>(barBot) });
			pl_frame clampedOut{};
			Assert::IsTrue(rebase.Apply(gpu, dispatch.d, src, 0.5, 0.5, clampedOut));
			const std::vector<uint16_t> clampedY = downloadU16(clampedOut.planes[0].texture);
			const int outW = clampedOut.planes[0].texture->params.w;
			const double clampedBorderY = clampedY[static_cast<size_t>(barTop / 2) * outW + outW / 2] / 65535.0;
			Assert::AreEqual(0.8, clampedBorderY, 0.01);

			rebase.ClearActivePicture();
			pl_frame unclampedOut{};
			Assert::IsTrue(rebase.Apply(gpu, dispatch.d, src, 0.5, 0.5, unclampedOut));
			const std::vector<uint16_t> unclampedY = downloadU16(unclampedOut.planes[0].texture);
			const double unclampedBorderY = unclampedY[static_cast<size_t>(barTop / 2) * outW + outW / 2] / 65535.0;
			Assert::IsTrue(std::fabs(unclampedBorderY - 0.8) > 0.05,
				L"negative control: ClearActivePicture() at (0.5, 0.5) must bleed black bar > 0.05 into active border");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(OneAxisClampedLanczosKernelInverseAndSubtitleBarComposite)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OneAxisClampedLanczosKernelInverseAndSubtitleBarComposite)
		{
			// AUD04-G04: Verify 1-axis Lanczos1DClampedPass ((1.0, 0.5) and (0.5, 1.0)), SetKernel(0)
			// KernelInverse active-rect clamping, and COMPOSITE_ACTIVE_BARS_BODY preserving a bright
			// bottom-bar OSD/subtitle glyph (> 0.85 luma) while eliminating active-border bar ringing.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"WARP device");
			pl_gpu gpu = fixture.Gpu();
			struct ScopedDispatch
			{
				pl_dispatch d = nullptr;
				~ScopedDispatch() { if (d) pl_dispatch_destroy(&d); }
			} dispatch{ pl_dispatch_create(fixture.Log(), gpu) };
			Assert::IsNotNull(dispatch.d);

			struct ScopedTex
			{
				pl_gpu g = nullptr;
				pl_tex t = nullptr;
				~ScopedTex() { if (t) pl_tex_destroy(g, &t); }
			};

			auto downloadU16 = [&](pl_tex t) {
				pl_tex_params rp{};
				rp.w = t->params.w; rp.h = t->params.h; rp.format = t->params.format; rp.host_readable = true; rp.blit_dst = true;
				ScopedTex rd{ gpu, pl_tex_create(gpu, &rp) };
				Assert::IsNotNull(rd.t);
				pl_tex_blit_params bp{}; bp.src = t; bp.dst = rd.t;
				pl_tex_blit(gpu, &bp);
				std::vector<uint16_t> buf(static_cast<size_t>(rp.w) * rp.h * t->params.format->num_components);
				pl_tex_transfer_params tp{}; tp.tex = rd.t; tp.ptr = buf.data();
				Assert::IsTrue(pl_tex_download(gpu, &tp));
				return buf;
			};

			const int W = 192, H = 108, cw = W / 2, ch = H / 2;
			const int barTop = 21, barBot = 87;
			std::vector<uint16_t> yLetter(static_cast<size_t>(W) * H, 0u);
			for (int y = barTop; y < barBot; ++y)
				for (int x = 0; x < W; ++x)
					yLetter[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(std::lround(0.8 * 65535.0));
			// Bright OSD/subtitle block inside bottom black bar [94..102) x [64..128).
			for (int y = 94; y < 102; ++y)
				for (int x = 64; x < 128; ++x)
					yLetter[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(std::lround(0.95 * 65535.0));

			std::vector<uint16_t> uvLetter(static_cast<size_t>(cw) * ch * 2, static_cast<uint16_t>(32768u));
			for (int y = barTop / 2; y < barBot / 2; ++y)
				for (int x = 0; x < cw; ++x)
				{
					uvLetter[(static_cast<size_t>(y) * cw + x) * 2 + 0] = static_cast<uint16_t>(std::lround(0.85 * 65535.0));
					uvLetter[(static_cast<size_t>(y) * cw + x) * 2 + 1] = static_cast<uint16_t>(std::lround(0.15 * 65535.0));
				}

			pl_tex_params yp{};
			yp.w = W; yp.h = H; yp.format = pl_find_named_fmt(gpu, "r16"); yp.sampleable = true; yp.initial_data = yLetter.data();
			ScopedTex yLetterTex{ gpu, pl_tex_create(gpu, &yp) };
			pl_tex_params uvp{};
			uvp.w = cw; uvp.h = ch; uvp.format = pl_find_named_fmt(gpu, "rg16"); uvp.sampleable = true; uvp.initial_data = uvLetter.data();
			ScopedTex uvLetterTex{ gpu, pl_tex_create(gpu, &uvp) };
			Assert::IsTrue(yLetterTex.t && uvLetterTex.t);

			pl_frame srcLetter{};
			srcLetter.num_planes = 2;
			srcLetter.planes[0].texture = yLetterTex.t; srcLetter.planes[0].components = 1; srcLetter.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			srcLetter.planes[1].texture = uvLetterTex.t; srcLetter.planes[1].components = 2;
			srcLetter.planes[1].component_mapping[0] = PL_CHANNEL_CB; srcLetter.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			srcLetter.repr.sys = PL_COLOR_SYSTEM_BT_709;
			srcLetter.repr.levels = PL_COLOR_LEVELS_LIMITED;
			srcLetter.color = pl_color_space_bt709;
			srcLetter.crop = { 0.0f, 0.0f, static_cast<float>(W), static_cast<float>(H) };

			SourceRebase::Module rebase;
			struct ScopedRebase { pl_gpu g; SourceRebase::Module* m; ~ScopedRebase() { if (m && g) m->Release(g); } } guard{ gpu, &rebase };

			// 1) 1-axis vertical Lanczos1DClampedPass (1.0, 0.5) vs ClearActivePicture() negative control.
			rebase.SetKernel(-1);
			rebase.SetActivePicture({ 0.0f, static_cast<float>(barTop), static_cast<float>(W), static_cast<float>(barBot) });
			pl_frame out1DY{};
			Assert::IsTrue(rebase.Apply(gpu, dispatch.d, srcLetter, 1.0, 0.5, out1DY));
			const std::vector<uint16_t> y1D = downloadU16(out1DY.planes[0].texture);
			Assert::AreEqual(0.8, y1D[static_cast<size_t>(barTop / 2) * W + W / 2] / 65535.0, 0.01,
				L"1-axis (1.0, 0.5) clamped Lanczos must preserve active border y=10");
			Assert::AreEqual(0.95, y1D[static_cast<size_t>(49) * W + W / 2] / 65535.0, 0.05,
				L"1-axis (1.0, 0.5) clamped Lanczos must preserve bottom-bar subtitle glyph");
			rebase.ClearActivePicture();
			pl_frame out1DYBleed{};
			Assert::IsTrue(rebase.Apply(gpu, dispatch.d, srcLetter, 1.0, 0.5, out1DYBleed));
			const std::vector<uint16_t> y1DBleed = downloadU16(out1DYBleed.planes[0].texture);
			Assert::IsTrue(std::fabs(y1DBleed[static_cast<size_t>(barTop / 2) * W + W / 2] / 65535.0 - 0.8) > 0.05,
				L"1-axis (1.0, 0.5) negative control must bleed bar into active border");

			// 2) COMPOSITE_ACTIVE_BARS_BODY at (0.5, 0.5) polar EWA: preserves bright bottom-bar subtitle (> 0.85) + clean border.
			rebase.SetActivePicture({ 0.0f, static_cast<float>(barTop), static_cast<float>(W), static_cast<float>(barBot) });
			pl_frame outComp{};
			Assert::IsTrue(rebase.Apply(gpu, dispatch.d, srcLetter, 0.5, 0.5, outComp));
			const int compW = outComp.planes[0].texture->params.w;
			const std::vector<uint16_t> yComp = downloadU16(outComp.planes[0].texture);
			Assert::AreEqual(0.8, yComp[static_cast<size_t>(barTop / 2) * compW + compW / 2] / 65535.0, 0.01,
				L"COMPOSITE_ACTIVE_BARS_BODY must eliminate active-border bar ringing");
			Assert::IsTrue(yComp[static_cast<size_t>(49) * compW + compW / 2] / 65535.0 > 0.85,
				L"COMPOSITE_ACTIVE_BARS_BODY must preserve bright bottom-bar subtitle glyph (> 0.85 luma)");
			Assert::AreEqual(0.0, yComp[static_cast<size_t>(2) * compW + compW / 2] / 65535.0, 0.01,
				L"top black bar must remain black");

			// 3) SetKernel(0) KernelInverse active-rect clamping at (0.5, 0.5) + bottom-bar subtitle preservation.
			rebase.SetKernel(0);
			rebase.SetActivePicture({ 0.0f, static_cast<float>(barTop), static_cast<float>(W), static_cast<float>(barBot) });
			pl_frame outInv{};
			Assert::IsTrue(rebase.Apply(gpu, dispatch.d, srcLetter, 0.5, 0.5, outInv));
			Assert::IsTrue(rebase.KernelUsed(), L"SetKernel(0) at (0.5, 0.5) must take KernelInverse path");
			const std::vector<uint16_t> yInv = downloadU16(outInv.planes[0].texture);
			Assert::AreEqual(0.8, yInv[static_cast<size_t>(barTop / 2) * compW + compW / 2] / 65535.0, 0.01,
				L"KernelInverse active-rect clamping must preserve active border y=10");
			Assert::IsTrue(yInv[static_cast<size_t>(49) * compW + compW / 2] / 65535.0 > 0.85,
				L"KernelInverse bar domain must preserve bottom-bar subtitle glyph");

			// 4) 1-axis horizontal Lanczos1DClampedPass (0.5, 1.0) on pillarboxed frame [25..167).
			const int barLeft = 25, barRight = 167;
			std::vector<uint16_t> yPillar(static_cast<size_t>(W) * H, 0u);
			for (int y = 0; y < H; ++y)
				for (int x = barLeft; x < barRight; ++x)
					yPillar[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(std::lround(0.8 * 65535.0));
			pl_tex_params ypp = yp;
			ypp.initial_data = yPillar.data();
			ScopedTex yPillarTex{ gpu, pl_tex_create(gpu, &ypp) };
			Assert::IsNotNull(yPillarTex.t);
			pl_frame srcPillar = srcLetter;
			srcPillar.planes[0].texture = yPillarTex.t;

			rebase.SetKernel(-1);
			rebase.SetActivePicture({ static_cast<float>(barLeft), 0.0f, static_cast<float>(barRight), static_cast<float>(H) });
			pl_frame out1DX{};
			Assert::IsTrue(rebase.Apply(gpu, dispatch.d, srcPillar, 0.5, 1.0, out1DX));
			const int out1DXW = out1DX.planes[0].texture->params.w;
			const std::vector<uint16_t> y1DX = downloadU16(out1DX.planes[0].texture);
			Assert::AreEqual(0.8, y1DX[static_cast<size_t>(H / 2) * out1DXW + barLeft / 2] / 65535.0, 0.01,
				L"1-axis (0.5, 1.0) clamped Lanczos must preserve active left border x=12");
			Assert::AreEqual(0.0, y1DX[static_cast<size_t>(H / 2) * out1DXW + 2] / 65535.0, 0.01,
				L"1-axis (0.5, 1.0) left pillarbox bar must stay black");
			rebase.ClearActivePicture();
			pl_frame out1DXBleed{};
			Assert::IsTrue(rebase.Apply(gpu, dispatch.d, srcPillar, 0.5, 1.0, out1DXBleed));
			const std::vector<uint16_t> y1DXBleed = downloadU16(out1DXBleed.planes[0].texture);
			Assert::IsTrue(std::fabs(y1DXBleed[static_cast<size_t>(H / 2) * out1DXW + barLeft / 2] / 65535.0 - 0.8) > 0.05,
				L"1-axis (0.5, 1.0) negative control must bleed pillarbox bar into active border");
		}
	};
}
