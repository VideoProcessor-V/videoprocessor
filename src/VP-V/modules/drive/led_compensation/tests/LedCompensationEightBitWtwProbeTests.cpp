// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// PROBE SW-DRIVE SCO-O-3 (red-first, PLAUSIBLE; decides whether the HELD commit boards).
// Finding: DynamicDriveFrame::DecideFrame gives the LED compensation hook extended_floor / extended_ceiling at the
// 10-bit legal codes (4 and 1019 over 64..940: -60/876 and 955/876 = 1.090183) whatever the output's colour depth.
// The shader lowers its extended-range excursion (one factor k for all channels) only as far as keeps every channel
// at or below extended_ceiling "so the encode clip cannot tilt the hue". At 8-bit colour depth (VP's default
// swapchain: R10G10B10A2, colour depth 8) the top legal limited code is 254 (SigmaDeltaDomain::Limits(8, limited):
// 1..254), i.e. (254 - 16) / 219 = 1.086758: a channel the shader leaves between 1.086758 and 1.090183 asks for
// code 254.25 .. 254.75 and, if the output clamps at 254, is clipped alone - a hue tilt.
// The probe renders such a colour through the real path: the host's limits for an 8-bit limited target, the bundled
// LED compensation.glsl at PRE_OUTPUT (with OutputEncodingRepair as VP inserts it), pl_render_image into a
// R10G10B10A2 target at colour depth 8, limited range. It compares every channel's code with what the shader asked
// for (the same shader evaluated in float on the same input): kept hue = every channel within half a code plus the
// FP16 intermediate's rounding. At 10 bits the host's limits must stay exactly today's (bit-identical output).
// Reproduced at the base (expected): R is written as 254 where the shader asked for ~254.75 while G and B land
// where asked ("PROBE O-3 REPRODUCED"). After the HELD commit (limits from SigmaDeltaDomain::Limits(depth, range))
// the shader keeps R at 254.0 and the probe passes. Not reproduced (R written 255, or within the bar): the probe
// passes at the base and the HELD commit is dropped with this run's evidence.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/modules/drive/led_compensation/DynamicDriveFrame.h>
#include <VP-V/modules/output/dither/OutputEncodingRepair.h>
#include <VP-V/segments/OutputSegments.h>

#include <array>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		struct HostLimits
		{
			double floor = 0.0;
			double ceiling = 0.0;
		};

		// The limits DynamicDriveFrame::DecideFrame gives the compensation hook for an RGB limited-range target of
		// the given colour depth in a 10-bit sample (VP's swapchain), as the renderer calls it each frame.
		HostLimits HostLimitsFor(int colorDepth)
		{
			std::shared_ptr<QueuedFrameStatistics::IObserver> observer;
			FallbackStatus::Registry fallbacks;
			LedDrive::DynamicDriveFrame frame(observer, fallbacks, CustomHookChain::Loader{});
			LedDrive::DynamicDriveParams boosted;
			boosted.gammaBoost = 2.4;
			frame.PublishParams(boosted);
			pl_frame image{};
			pl_frame target{};
			pl_render_params params = pl_render_default_params;
			CustomHookChain::TemplateValues templates;
			const std::string range = "limited";
			HdrPeakAnalysisCrop::TrustedPicture trusted;
			image.crop = { 0.0f, 0.0f, 1920.0f, 1080.0f };
			image.color = pl_color_space_bt709;
			target.crop = image.crop;
			target.color = pl_color_space_bt709;
			target.repr.sys = PL_COLOR_SYSTEM_RGB;
			target.repr.levels = PL_COLOR_LEVELS_LIMITED;
			target.repr.bits.sample_depth = 10;
			target.repr.bits.color_depth = colorDepth;
			target.repr.bits.bit_shift = 10 - colorDepth;
			LedDrive::DynamicDriveFrameInputs in;
			in.image = &image;
			in.target = &target;
			in.screen = &target;
			in.params = &params;
			in.hookTemplates = &templates;
			in.sourceRange = &range;
			in.displayGamma = 2.2;
			in.trustedPicture = &trusted;
			in.sourceSequence = 1;
			in.compensationSlotRuns = true;
			OutputSegments::ColourFrame colour;
			frame.DecideFrame(in, colour);
			HostLimits limits;
			limits.floor = colour.compensation.extendedFloor;
			limits.ceiling = colour.compensation.extendedCeiling;
			return limits;
		}

		// IEEE half precision (libplacebo's default intermediate, rgba16f) rounding of a normal value: 11 significant
		// bits, round to nearest even. The hook reads the decoded source from that intermediate in the render path.
		float RoundToHalf(float value)
		{
			int exponent = 0;
			const double mantissa = std::frexp(static_cast<double>(value), &exponent);   // value = mantissa x 2^exponent
			return static_cast<float>(std::ldexp(std::nearbyint(std::ldexp(mantissa, 11)), exponent - 11));
		}

		void SetCompensationParameters(const pl_hook* hook, const HostLimits& limits, double gain)
		{
			Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "boost", 1.0));
			Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "boost_knee", 0.0));
			Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "shadow_lift", 0.0));
			Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "veil", 0.0));
			Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "gain", gain));
			Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "gain_domain", 1.0));
			Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "knee", 0.08));
			Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "compensation_eotf", 2.4));
			Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "wtw_passthrough", 1.0));
			Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "btb_passthrough", 1.0));
			Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "extended_floor", limits.floor));
			Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "extended_ceiling", limits.ceiling));
		}

		struct TexGuard
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			~TexGuard()
			{
				if (tex && gpu)
					pl_tex_destroy(gpu, &tex);
			}
			TexGuard(const TexGuard&) = delete;
			TexGuard& operator=(const TexGuard&) = delete;
		};

		// The hook run directly on an unclamped RGBA32F texture (as LedCompensationWhiteBoundaryFullRangeBtbOnly...
		// does): what the shader asks for, in float, for one input colour.
		std::array<float, 3> EvaluateHook(TargetLutGpuFixture& fixture, const pl_hook* hook, const std::array<float, 3>& in)
		{
			pl_gpu gpu = fixture.Gpu();
			pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmt, L"RGBA32F sampleable+renderable+readable format required");
			struct DispatchGuard
			{
				pl_dispatch dp = nullptr;
				~DispatchGuard() { if (dp) pl_dispatch_destroy(&dp); }
			} dispatch;
			dispatch.dp = pl_dispatch_create(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch.dp);
			struct TempPool
			{
				pl_gpu g = nullptr;
				pl_fmt f = nullptr;
				std::vector<pl_tex> allocated;
				~TempPool()
				{
					for (pl_tex t : allocated)
						if (t)
							pl_tex_destroy(g, &t);
				}
			} pool;
			pool.g = gpu;
			pool.f = fmt;
			auto getTex = [](void* priv, int w, int h) -> pl_tex
			{
				TempPool* p = static_cast<TempPool*>(priv);
				pl_tex_params tp{};
				tp.w = w;
				tp.h = h;
				tp.format = p->f;
				tp.sampleable = true;
				tp.renderable = true;
				tp.host_readable = true;
				pl_tex t = pl_tex_create(p->g, &tp);
				if (t)
					p->allocated.push_back(t);
				return t;
			};
			const float rgba[4] = { in[0], in[1], in[2], 1.0f };
			pl_tex_params sp{};
			sp.w = 1;
			sp.h = 1;
			sp.format = fmt;
			sp.sampleable = true;
			sp.initial_data = rgba;
			TexGuard srcGuard(gpu, pl_tex_create(gpu, &sp));
			pl_tex_params dp{};
			dp.w = 1;
			dp.h = 1;
			dp.format = fmt;
			dp.sampleable = true;
			dp.renderable = true;
			dp.host_readable = true;
			TexGuard dstGuard(gpu, pl_tex_create(gpu, &dp));
			Assert::IsTrue(srcGuard.tex != nullptr && dstGuard.tex != nullptr);
			pl_color_repr repr{};
			repr.sys = PL_COLOR_SYSTEM_RGB;
			repr.levels = PL_COLOR_LEVELS_FULL;
			pl_color_space space{};
			space.primaries = PL_COLOR_PRIM_BT_709;
			space.transfer = PL_COLOR_TRC_SRGB;
			pl_dispatch_reset_frame(dispatch.dp);
			if (hook->reset)
				hook->reset(hook->priv);
			pl_hook_params hp{};
			hp.gpu = gpu;
			hp.dispatch = dispatch.dp;
			hp.get_tex = getTex;
			hp.priv = &pool;
			hp.stage = PL_HOOK_PRE_OUTPUT;
			hp.tex = srcGuard.tex;
			hp.rect = { 0.0f, 0.0f, 1.0f, 1.0f };
			hp.src_rect = hp.rect;
			hp.dst_rect = { 0, 0, 1, 1 };
			hp.repr = repr;
			hp.orig_repr = &repr;
			hp.color = space;
			hp.orig_color = &space;
			hp.components = 4;
			pl_hook_res res = hook->hook(hook->priv, &hp);
			Assert::IsFalse(res.failed, L"LED compensation.glsl hook execution failed");
			pl_tex result = srcGuard.tex;
			if (res.output == PL_HOOK_SIG_COLOR)
			{
				pl_dispatch_params run{};
				run.shader = &res.sh;
				run.target = dstGuard.tex;
				Assert::IsTrue(pl_dispatch_finish(dispatch.dp, &run));
				result = dstGuard.tex;
			}
			else if (res.output == PL_HOOK_SIG_TEX)
				result = res.tex;
			pl_gpu_finish(gpu);
			float out[4] = {};
			pl_tex_transfer_params download{};
			download.tex = result;
			download.ptr = out;
			Assert::IsTrue(pl_tex_download(gpu, &download));
			return { { out[0], out[1], out[2] } };
		}

		// pl_render_image of one colour (limited-range RGB source in a float texture: code 255 carries 1.0913) into
		// VP's swapchain set-up (R10G10B10A2, colour depth 8, bit shift 2, limited), through `hooks`. Returns the
		// three channels' 10-bit codes.
		std::array<int, 3> RenderEightBit(TargetLutGpuFixture& fixture, const std::vector<const pl_hook*>& hooks,
			const std::array<float, 3>& sourceCodes8, const pl_color_repr& targetRepr)
		{
			pl_gpu gpu = fixture.Gpu();
			pl_fmt sourceFormat = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			pl_fmt targetFormat = nullptr;
			const auto caps = PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE;
			for (int i = 0; i < gpu->num_formats; ++i)
			{
				pl_fmt f = gpu->formats[i];
				if (f->type == PL_FMT_UNORM && f->num_components == 4 && f->component_depth[0] == 10 &&
					f->texel_size == 4 && (f->caps & caps) == caps && f->host_bits[0] == 10)
				{
					targetFormat = f;
					break;
				}
			}
			Assert::IsNotNull(sourceFormat);
			Assert::IsNotNull(targetFormat, L"No host-readable RGB10A2 target format");
			std::vector<float> texels(2 * 2 * 4);
			for (int i = 0; i < 4; ++i)
			{
				for (int c = 0; c < 3; ++c)
					texels[i * 4 + c] = sourceCodes8[c] / 255.0f;
				texels[i * 4 + 3] = 1.0f;
			}
			pl_tex_params sp{};
			sp.w = 2;
			sp.h = 2;
			sp.format = sourceFormat;
			sp.sampleable = true;
			sp.initial_data = texels.data();
			TexGuard sourceGuard(gpu, pl_tex_create(gpu, &sp));
			pl_tex_params tp{};
			tp.w = 2;
			tp.h = 2;
			tp.format = targetFormat;
			tp.renderable = true;
			tp.host_readable = true;
			TexGuard targetGuard(gpu, pl_tex_create(gpu, &tp));
			Assert::IsTrue(sourceGuard.tex != nullptr && targetGuard.tex != nullptr);
			pl_frame image = TargetLutGpuFixture::MakeRgbFrame(sourceGuard.tex);
			image.repr.levels = PL_COLOR_LEVELS_LIMITED;
			pl_frame output = TargetLutGpuFixture::MakeRgbFrame(targetGuard.tex);
			output.repr = targetRepr;
			pl_render_params params = pl_render_fast_params;
			params.dither_params = nullptr;
			params.error_diffusion = nullptr;
			params.hooks = hooks.empty() ? nullptr : hooks.data();
			params.num_hooks = static_cast<int>(hooks.size());
			Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &output, &params));
			pl_gpu_finish(gpu);
			uint32_t pixels[4] = {};
			pl_tex_transfer_params download{};
			download.tex = targetGuard.tex;
			download.ptr = pixels;
			Assert::IsTrue(pl_tex_download(gpu, &download));
			return { { static_cast<int>(pixels[0] & 1023u), static_cast<int>((pixels[0] >> 10) & 1023u),
				static_cast<int>((pixels[0] >> 20) & 1023u) } };
		}
	}

	TEST_CLASS(LedCompensationEightBitWtwProbeTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(EightBitOutputKeepsTheHueOfAnExtendedRangeExcursion)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EightBitOutputKeepsTheHueOfAnExtendedRangeExcursion)
		{
			// 10 bits: the host's limits stay exactly today's (the 10-bit output bit-identical to the base).
			const HostLimits ten = HostLimitsFor(10);
			Assert::AreEqual(-60.0 / 876.0, ten.floor, 0.0, L"10-bit extended_floor must stay -60/876 exactly");
			Assert::AreEqual(955.0 / 876.0, ten.ceiling, 0.0, L"10-bit extended_ceiling must stay 955/876 exactly");

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			CustomHookChain::Chain chain(SigmaLoader(fixture));
			ConfiguredShaderRule rule;
			rule.name = "led_compensation";
			rule.filename = "LED compensation.glsl";
			chain.Configure({ rule });
			CustomHookChain::TemplateValues values;
			values.outputWidth = values.outputHeight = 2;
			chain.Ensure(values);
			std::vector<const pl_hook*> collected;
			chain.Collect(false, collected);
			Assert::AreEqual(size_t{ 1 }, collected.size(), L"LED compensation.glsl parse");
			const pl_hook* hook = collected[0];

			// A colour partly above white: R at limited code 255 (signal (255 - 16) / 219 = 1.091324, above both
			// ceilings), G and B in range (0.80, 0.60; luma 0.847, so not true WTW). Gain 1.25 (the LED dimmed by 0.8)
			// lifts the in-range part to white, so the excursion is lowered by k to end exactly on extended_ceiling.
			const double gain = 1.25;
			const std::array<float, 3> codes8 = { { 255.0f, 16.0f + 219.0f * 0.80f, 16.0f + 219.0f * 0.60f } };
			// The hook's input as the render path holds it: the decoded signal in the FP16 intermediate.
			std::array<float, 3> signal;
			for (int c = 0; c < 3; ++c)
				signal[c] = RoundToHalf((codes8[c] - 16.0f) / 219.0f);

			const HostLimits eight = HostLimitsFor(8);
			SetCompensationParameters(hook, eight, gain);
			const std::array<float, 3> asked = EvaluateHook(fixture, hook, signal);

			pl_color_repr targetRepr{};
			targetRepr.sys = PL_COLOR_SYSTEM_RGB;
			targetRepr.levels = PL_COLOR_LEVELS_LIMITED;
			targetRepr.bits.sample_depth = 10;
			targetRepr.bits.color_depth = 8;
			targetRepr.bits.bit_shift = 2;
			OutputEncodingRepair::Hook repair;
			repair.SetTarget(targetRepr);
			std::vector<const pl_hook*> hooks = { hook };
			if (OutputEncodingRepair::Needed(hooks))
				hooks.insert(hooks.begin(), repair.Get());
			const std::array<int, 3> written = RenderEightBit(fixture, hooks, codes8, targetRepr);

			std::wstring report = L"host 8-bit limits " + std::to_wstring(eight.floor) + L" .. " + std::to_wstring(eight.ceiling) +
				L"; per channel: asked 8-bit code / written:";
			double worst = 0.0;
			int worstChannel = 0;
			for (int c = 0; c < 3; ++c)
			{
				const double askedCode = 16.0 + 219.0 * asked[c];
				const double writtenCode = written[c] / 4.0;   // colour depth 8 in 10 bits: the 8-bit code << 2
				report += L" " + std::to_wstring(askedCode) + L"/" + std::to_wstring(writtenCode);
				if (std::abs(writtenCode - askedCode) > worst)
				{
					worst = std::abs(writtenCode - askedCode);
					worstChannel = c;
				}
			}
			// Setup guard: the render path must carry the excursion to the hook and out (R well above white's 235),
			// else this probe measured something else and says so.
			Assert::IsTrue(written[0] / 4.0 >= 250.0, (L"PROBE O-3 SETUP: the render path did not carry R above white; " +
				report).c_str());
			Assert::IsTrue(16.0 + 219.0 * asked[0] > 250.0, (L"PROBE O-3 SETUP: the shader did not keep R above white; " +
				report).c_str());
			// Bar: half a code (rounding to the 8-bit code) plus the FP16 intermediate's rounding of the hook's output
			// near 1.09 (half an ulp in [1, 2): 2^-11 = 0.00049, x 219 = 0.107 codes; less below 1): 0.61 codes. The
			// input's FP16 rounding is reproduced above (RoundToHalf), so the shader asked exactly what it got.
			// A channel clipped alone at 254 where the shader asked for ~254.75 misses it by ~0.75.
			const double bar = 0.5 + 219.0 * std::ldexp(1.0, -11);
			Assert::IsTrue(worst <= bar, (L"PROBE O-3 REPRODUCED: channel " + std::to_wstring(worstChannel) +
				L" written " + std::to_wstring(worst) + L" codes from what the shader asked (bar " + std::to_wstring(bar) +
				L"): clipped alone, the hue tilts; " + report).c_str());

			// Negative control (same input colour, same 8-bit limited render path, unprotected 10-bit host limits):
			// proves the hue-tilting single-channel clip at code 254 occurs when 8-bit limits are not applied.
			SetCompensationParameters(hook, ten, gain);
			const std::array<float, 3> askedNaive = EvaluateHook(fixture, hook, signal);
			const std::array<int, 3> writtenNaive = RenderEightBit(fixture, hooks, codes8, targetRepr);
			double worstNaive = 0.0;
			for (int c = 0; c < 3; ++c)
			{
				const double askedCode = 16.0 + 219.0 * askedNaive[c];
				const double writtenCode = writtenNaive[c] / 4.0;
				const double diff = std::abs(writtenCode - askedCode);
				if (diff > worstNaive)
					worstNaive = diff;
			}
			Assert::IsTrue(worstNaive > bar,
				(L"negative control: 10-bit limits on the 8-bit path must reproduce the single-channel clip > bar (worstNaive " +
					std::to_wstring(worstNaive) + L", bar " + std::to_wstring(bar) + L")").c_str());
		}
	};
}
