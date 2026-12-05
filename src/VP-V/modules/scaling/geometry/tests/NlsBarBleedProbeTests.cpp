// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// SW-SCALE PROBE for the HELD item SCO-S-8 (red-first, PLAUSIBLE): shaders/vp_NLS.glsl's widened Catmull-Rom taps clamp to
// the hooked TEXTURE (texelFetch(HOOKED_raw, clamp(.., 0, HOOKED_size - 1))), not to the trusted crop (the active picture),
// so on the warped axis the taps of the picture's edge rows can reach letterbox bar rows that the crop excludes, and up to
// four bar taps blend into the picture edge. This test is the reproducer the train's red-phase run decides on:
//   reproduced (fails at e25669215)  -> the HELD commit boards;  not reproduced (passes)  -> the HELD commit is dropped.
//
// Fixture (WARP unless VP_TEST_GPU=hardware): a 64 x 64 RGB full-range rgba32f picture, letterboxed by 12 black rows top and bottom,
// the trusted crop = the 40 picture rows (pl_frame.crop, as VP hands libplacebo the trusted picture), vertical warp
// (warp_axis 1, stretch 1.32, the catmull sampling default), target = the crop size (no scaling pass after the hook).
//   1. Bar energy (the reproducer): the picture is uniform P = 0.75 (except a below-black column stripe, excluded here). A
//      normalised Catmull-Rom of a constant is that constant, whatever the map does, so EVERY output pixel must be P unless a
//      tap reads a bar (0.0). The measure is the max over the FULL row of |out - P| for every output row; bar = 1/1023 (one
//      10-bit code, far above fp32 rounding of a normalised constant, far below one bar tap: a Catmull-Rom tap at 1..2 texels
//      weighs 0.07 .. 0.6 before normalisation, i.e. >= 0.05 of P). Negative control (rule 14): the same render with the bars
//      filled with P must pass the same bar at every row (the measure itself does not fire on the picture or its edges).
//   2. Interior bit-identity: a non-uniform picture (row stripes) with bars vs with the bars replaced by the picture's own
//      continuation; the output rows of the middle quarter must be bit-identical. Derivation of "interior": with geometry 1
//      and centre protection 0.35 (ParseBundledNlsShader's values) the map moves a normalised radius r <= 0.35 to r x ratio,
//      so r <= 0.25 lands within 0.25 x 1.32 = 0.33 of the half-span; on either span the shader might normalise to (the
//      40-row crop or the 64-row texture) that is <= 0.33 x 32 = 10.6 rows from the centre, plus the widest tap reach
//      (2 x 2 texels + 1) = 15.6 < 20 rows to the bars. So those rows never reach a bar before or after the fix.
//   3. BTB kept: the below-black stripe (-0.0625, columns 30..33; vertical warp moves no column) on the middle-quarter rows
//      equals what the same chain WITHOUT the NLS hook delivers (the shader neither clips nor moves BTB).
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/tests/VpLutGpuTestSupport.h>

#include <libplacebo/renderer.h>
#include <libplacebo/shaders/custom.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace NlsBarBleedProbe
{
	namespace
	{
		const int kW = 64;
		const int kH = 64;
		const int kBar = 12;                       // letterbox rows top and bottom
		const int kCropH = kH - 2 * kBar;          // 40 picture rows
		const int kStripeX0 = 30, kStripeX1 = 34;  // below-black column stripe
		const float kP = 0.75f;
		const float kBtb = -0.0625f;
		const double kTol = 1.0 / 1023.0;

		// Source pixel (x, y): bars black (or, bars == false, the picture continued), the picture from `picture(y)`, the BTB stripe.
		template <class Picture>
		std::vector<float> Source(Picture picture, bool bars)
		{
			std::vector<float> px(static_cast<size_t>(kW) * kH * 4u, 0.0f);
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW; ++x)
				{
					const bool inBar = y < kBar || y >= kH - kBar;
					float v = (bars && inBar) ? 0.0f : picture(y);
					if (x >= kStripeX0 && x < kStripeX1)
						v = (bars && inBar) ? 0.0f : kBtb;
					const size_t i = (static_cast<size_t>(y) * kW + x) * 4u;
					px[i] = px[i + 1] = px[i + 2] = v;
					px[i + 3] = 1.0f;
				}
			return px;
		}

		// Renders the crop of `px` to a crop-sized RGBA float target, with the NLS hook or without; RGBA floats out.
		bool Render(TargetLutGpuFixture& fixture, const std::vector<float>& px, const pl_hook* nls, std::vector<float>& out,
			std::wstring& why)
		{
			pl_gpu gpu = fixture.Gpu();
			pl_fmt srcFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			pl_fmt dstFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			if (!srcFmt || !dstFmt)
			{
				why = L"no rgba32f source or host-readable rgba32f target format";
				return false;
			}
			pl_tex_params sp{};
			sp.w = kW;
			sp.h = kH;
			sp.format = srcFmt;
			sp.sampleable = true;
			sp.initial_data = px.data();
			pl_tex src = pl_tex_create(gpu, &sp);
			pl_tex_params tp{};
			tp.w = kW;
			tp.h = kCropH;
			tp.format = dstFmt;
			tp.renderable = true;
			tp.host_readable = true;
			pl_tex dst = pl_tex_create(gpu, &tp);
			bool ok = src && dst;
			if (ok)
			{
				pl_frame image{};
				image.num_planes = 1;
				image.planes[0].texture = src;
				image.planes[0].components = 4;
				for (int c = 0; c < 4; ++c)
					image.planes[0].component_mapping[c] = c;
				image.repr.sys = PL_COLOR_SYSTEM_RGB;
				image.repr.levels = PL_COLOR_LEVELS_FULL;
				image.repr.alpha = PL_ALPHA_NONE;
				image.color.primaries = PL_COLOR_PRIM_BT_709;
				image.color.transfer = PL_COLOR_TRC_GAMMA22;
				image.crop = { 0.0f, static_cast<float>(kBar), static_cast<float>(kW), static_cast<float>(kH - kBar) };
				pl_frame target{};
				target.num_planes = 1;
				target.planes[0].texture = dst;
				target.planes[0].components = 4;
				for (int c = 0; c < 4; ++c)
					target.planes[0].component_mapping[c] = c;
				target.repr = image.repr;
				target.color = image.color;
				target.crop = { 0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kCropH) };
				pl_render_params params = pl_render_fast_params;
				params.dither_params = nullptr;
				const pl_hook* hooks[1] = { nls };
				params.hooks = nls ? hooks : nullptr;
				params.num_hooks = nls ? 1 : 0;
				ok = pl_render_image(fixture.Renderer(), &image, &target, &params);
				if (!ok)
					why = L"pl_render_image failed";
				if (ok)
				{
					out.assign(static_cast<size_t>(kW) * kCropH * 4u, 0.0f);
					pl_tex_transfer_params d{};
					d.tex = dst;
					d.ptr = out.data();
					ok = pl_tex_download(gpu, &d);
					if (!ok)
						why = L"download failed";
				}
			}
			else
				why = L"texture creation failed";
			if (src) pl_tex_destroy(gpu, &src);
			if (dst) pl_tex_destroy(gpu, &dst);
			return ok;
		}

		float At(const std::vector<float>& out, int x, int y) { return out[(static_cast<size_t>(y) * kW + x) * 4u]; }

		std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

		// The rows whose max over the full row (BTB stripe excluded) of |out - P| exceeds the bar, as "row:max" text.
		std::string RowsWithBarEnergy(const std::vector<float>& out)
		{
			std::string rows;
			for (int y = 0; y < kCropH; ++y)
			{
				double worst = 0.0;
				for (int x = 0; x < kW; ++x)
					if (x < kStripeX0 || x >= kStripeX1)
						for (int c = 0; c < 3; ++c)
							worst = (std::max)(worst, std::fabs(static_cast<double>(out[(static_cast<size_t>(y) * kW + x) * 4u + c]) - kP));
				if (worst > kTol)
					rows += " " + std::to_string(y) + ":" + std::to_string(worst);
			}
			return rows;
		}
	}

	TEST_CLASS(NlsBarBleedProbeTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(NlsWarpedAxisEdgeRowsCarryNoBarEnergy)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NlsWarpedAxisEdgeRowsCarryNoBarEnergy)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"could not create the libplacebo device");
			const pl_hook* nls = ParseBundledNlsShader(fixture.Gpu(), "vp_NLS.glsl", 0.0, 1.0);
			BindNlsShader(nls, 1.32f, 1.0f);   // vertical warp: the axis the letterbox bars sit on
			struct HookGuard
			{
				const pl_hook* h;
				~HookGuard() { pl_mpv_user_shader_destroy(&h); }
			} hookGuard{ nls };

			const auto uniform = [](int) { return kP; };
			const auto stripes = [](int y) { return 0.2f + 0.6f * static_cast<float>((y * 5) % 11) / 10.0f; };
			std::wstring why;

			// Negative control first: no bars (filled with P), the same measure must stay quiet on every row.
			std::vector<float> noBars;
			Assert::IsTrue(Render(fixture, Source(uniform, false), nls, noBars, why), why.c_str());
			const std::string controlRows = RowsWithBarEnergy(noBars);
			Assert::IsTrue(controlRows.empty(),
				(L"probe control: without bars the measure must not fire (rows:" + Wide(controlRows) + L")").c_str());

			// 1. The reproducer: letterboxed, every output row's max over the full row must stay at P.
			std::vector<float> letterboxed;
			Assert::IsTrue(Render(fixture, Source(uniform, true), nls, letterboxed, why), why.c_str());
			const std::string bleedRows = RowsWithBarEnergy(letterboxed);
			Logger::WriteMessage(("S-8 probe: rows with bar energy (row:max|out-P|):" + bleedRows + "\n").c_str());
			Assert::IsTrue(bleedRows.empty(),
				(L"S-8: the warped-axis taps read the letterbox bars outside the trusted crop (row:max|out-P|):" + Wide(bleedRows)).c_str());

			// 2. Interior bit-identity: middle-quarter output rows, bars vs the picture's own continuation.
			std::vector<float> stripedBars, stripedOpen;
			Assert::IsTrue(Render(fixture, Source(stripes, true), nls, stripedBars, why), why.c_str());
			Assert::IsTrue(Render(fixture, Source(stripes, false), nls, stripedOpen, why), why.c_str());
			const int rowLo = (3 * kCropH) / 8, rowHi = (5 * kCropH) / 8;
			for (int y = rowLo; y < rowHi; ++y)
				for (int x = 0; x < kW; ++x)
					Assert::IsTrue(At(stripedBars, x, y) == At(stripedOpen, x, y),
						(L"S-8: interior row " + std::to_wstring(y) + L" changed by the bars at x " + std::to_wstring(x)).c_str());

			// 3. BTB kept: the stripe on the interior rows equals the chain without the NLS hook.
			std::vector<float> plain;
			Assert::IsTrue(Render(fixture, Source(uniform, true), nullptr, plain, why), why.c_str());
			for (int y = rowLo; y < rowHi; ++y)
				for (int x = kStripeX0; x < kStripeX1; ++x)
					Assert::IsTrue(std::fabs(At(letterboxed, x, y) - At(plain, x, y)) <= kTol,
						(L"S-8: BTB stripe at (" + std::to_wstring(x) + L"," + std::to_wstring(y) + L") " +
							std::to_wstring(At(letterboxed, x, y)) + L" vs the chain without NLS " + std::to_wstring(At(plain, x, y))).c_str());
			Assert::AreEqual(0, pl_renderer_get_errors(fixture.Renderer()).num_disabled_hooks, L"the NLS hook was disabled");
		}
	};
}
