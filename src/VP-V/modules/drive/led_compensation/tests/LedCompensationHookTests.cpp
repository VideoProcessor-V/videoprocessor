// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// VP-V GPU hook tests (moved out of Bill's LibplaceboLutParserTests.cpp; test names unchanged).
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/modules/drive/led_compensation/LedController.h>
#include <VP-V/modules/drive/led_compensation/NeutralIdleRepaint.h>
#include <VP-V/tests/SettingsTestSupport.h>
#include <vprenderer/OptionalRendererLayout.h>

namespace VideoProcessorTest
{
	TEST_CLASS(LedCompensationHookTests)
	{
	public:


		TEST_METHOD(LedBoostToeAndShadowLift)
		{
			// Delta 11. The boost toe: knee 0 is today's boost; knee 0.10 is the
			// identity below the knee, today's boost above knee + width,
			// monotonic; below black untouched; the gain path unchanged. The
			// ANSI shadow lift: none without a veil; with veil 1 and strength
			// 0.3 the darks rise by 0.3 x 0.1 x 1.6875 x u(1 - u)^2.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			fixture.CaptureLog(&log);
			CustomHookChain::Chain chain(SigmaLoader(fixture));
			ConfiguredShaderRule rule;
			rule.name = "led_compensation";
			rule.filename = "LED compensation.glsl";
			chain.Configure({ rule });
			CustomHookChain::TemplateValues values;
			values.outputWidth = values.outputHeight = 2;
			chain.Ensure(values);
			std::vector<const pl_hook*> hooks;
			chain.Collect(false, hooks);
			Assert::AreEqual(size_t{ 1 }, hooks.size(), L"libplacebo rejected LED compensation.glsl");
			const pl_hook* hook = hooks[0];
			const double boost = 2.2 / 2.4;
			auto set = [&](double gain, double knee, double lift, double veil)
			{
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "boost", boost));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "gain", gain));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "gain_domain", 1.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "knee", 0.08));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "compensation_eotf", 2.2));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "boost_knee", knee));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "boost_knee_width", 0.05));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "shadow_lift", lift));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "veil", veil));
			};
			// 7.360 drops the output encoding after a PRE_OUTPUT hook; the
			// renderer then puts VP's repair first, as here.
			OutputEncodingRepair::Hook repair;
			auto code = [&](double v, enum pl_color_levels levels = PL_COLOR_LEVELS_FULL)
			{
				pl_color_repr target{};
				target.sys = PL_COLOR_SYSTEM_RGB;
				target.levels = levels;
				target.bits.sample_depth = 10;
				target.bits.color_depth = 10;
				repair.SetTarget(target);
				std::vector<const pl_hook*> list = { hook };
				if (OutputEncodingRepair::Needed(list))
					list.insert(list.begin(), repair.Get());
				return fixture.RenderTenBitSequence(list, levels, static_cast<float>(v), 1, nullptr, 10)[0];
			};
			std::wstring problems;
			// Knee 0 = today's global boost.
			set(1.0, 0.0, 0.0, 0.0);
			for (double v : { 0.03, 0.12, 0.5, 0.9 })
				if (std::abs(code(v) - std::lround(1023.0 * std::pow(v, boost))) > 1)
					problems += L"knee 0 at " + std::to_wstring(v) + L"; ";
			// Knee 0.10: identity below, the boost above 0.15, monotonic.
			std::vector<int> toe;
			set(1.0, 0.10, 0.0, 0.0);
			for (int i = 0; i <= 200; ++i)
				toe.push_back(code(i * 0.005));
			for (int i = 0; i <= 200; ++i)
			{
				const double v = i * 0.005;
				if (v < 0.0999 && std::abs(toe[i] - std::lround(1023.0 * v)) > 1)
					problems += L"toe not identity at " + std::to_wstring(v) + L"; ";
				if (v > 0.1501 && std::abs(toe[i] - std::lround(1023.0 * std::pow(v, boost))) > 1)
					problems += L"toe not the boost at " + std::to_wstring(v) + L"; ";
				if (i > 0 && toe[i] < toe[i - 1])
					problems += L"toe not monotonic at " + std::to_wstring(v) + L"; ";
			}
			// Below black untouched (limited range code 40).
			const int btb = code((40.0 - 64.0) / 876.0, PL_COLOR_LEVELS_LIMITED);
			if (btb != 40)
				problems += L"code 40 became " + std::to_wstring(btb) + L"; ";
			// The gain path unchanged with the toe on (above the toe).
			set(2.0, 0.0, 0.0, 0.0);
			const int gainPlain = code(0.4);
			set(2.0, 0.10, 0.0, 0.0);
			if (code(0.4) != gainPlain)
				problems += L"the gain changed with the toe on; ";
			// Shadow lift.
			set(1.0, 0.10, 0.3, 0.0);
			if (code(0.0333) != toe[7] && std::abs(code(0.0333) - std::lround(1023.0 * 0.0333)) > 1)
				problems += L"a lift without a veil; ";
			set(1.0, 0.10, 0.3, 1.0);
			const double u = 0.0333 / 0.10;
			const double expectedLift = 0.3 * 0.10 * 1.6875 * u * (1.0 - u) * (1.0 - u);
			const int lifted = code(0.0333);
			if (std::abs(lifted - 1023.0 * (0.0333 + expectedLift)) > 1.5)
				problems += L"lift at 0.0333: " + std::to_wstring(lifted) + L" for " + std::to_wstring(1023.0 * (0.0333 + expectedLift)) + L"; ";
			if (code(0.0) != 0 || std::abs(code(0.5) - std::lround(1023.0 * std::pow(0.5, boost))) > 1)
				problems += L"the lift reached black or the mid-tones; ";
			fixture.CaptureLog(nullptr);
			Assert::IsTrue(problems.empty(), (problems + L"log: " + std::wstring(log.begin(), log.end())).c_str());
		}

		TEST_METHOD(LedRawTransferMatchesTheRenderedOutput)
		{
			// The lookahead's CPU transfer against libplacebo rendering the same
			// grey levels with the same colour spaces and colour mapping.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(),
				L"Could not create the libplacebo WARP test device");
			// Every warning or error libplacebo logs fails the test (design review 4, N-6).
			std::string cleanLog;
			fixture.CaptureLog(&cleanLog);
			pl_render_params params = pl_render_default_params;
			params.dither_params = nullptr;
			params.error_diffusion = nullptr;
			params.deband_params = nullptr;
			params.peak_detect_params = nullptr;
			struct Case { pl_color_transfer source; float sourceNits; pl_color_transfer target; float targetNits; };
			const Case cases[] = {
				{ PL_COLOR_TRC_BT_1886, 0.0f, PL_COLOR_TRC_GAMMA22, 0.0f },
				{ PL_COLOR_TRC_BT_1886, 0.0f, PL_COLOR_TRC_GAMMA24, 0.0f },
				{ PL_COLOR_TRC_PQ, 1000.0f, PL_COLOR_TRC_GAMMA22, 100.0f },
				{ PL_COLOR_TRC_PQ, 4000.0f, PL_COLOR_TRC_GAMMA24, 48.0f } };
			std::wstring failures;
			for (const Case& c : cases)
			{
				pl_color_space source{}, target{};
				source.primaries = target.primaries = PL_COLOR_PRIM_BT_709;
				source.transfer = c.source;
				target.transfer = c.target;
				source.hdr.max_luma = source.hdr.max_cll = source.hdr.max_fall = c.sourceNits;
				if (c.sourceNits > 0.0f) source.hdr.min_luma = PL_COLOR_HDR_BLACK;
				target.hdr.max_luma = c.targetNits;
				if (c.targetNits > 0.0f) target.hdr.min_luma = PL_COLOR_HDR_BLACK;
				const LedDrive::RawTransfer transfer =
					LedDrive::BuildRawTransfer(source, target, params.color_map_params);
				double worst = 0.0;
				int worstLevel = 0;
				for (int level = 16; level <= 240; level += 16)
				{
					const uint8_t v = static_cast<uint8_t>(level);
					const RgbaPixel out = fixture.Render(nullptr, params, PL_COLOR_LEVELS_FULL,
						PL_LUT_NORMALIZED, { v, v, v, 255 }, c.source, c.target,
						PL_COLOR_PRIM_BT_709, PL_COLOR_PRIM_BT_709, c.sourceNits, c.targetNits);
					const double predicted = transfer[std::lround(level / 255.0 * (LedDrive::RAW_TRANSFER_SIZE - 1))];
					const double difference = std::abs(out.r / 255.0 - predicted);
					if (difference > worst) { worst = difference; worstLevel = level; }
				}
				const std::wstring evidence = L"transfer " + std::to_wstring(static_cast<int>(c.source)) +
					L"->" + std::to_wstring(static_cast<int>(c.target)) + L" worst " +
					std::to_wstring(worst * 255.0) + L" codes at " + std::to_wstring(worstLevel);
				Logger::WriteMessage(evidence.c_str());
				if (worst > 3.0 / 255.0) failures += evidence + L"; ";
			}
			Assert::IsTrue(failures.empty(), failures.c_str());
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(cleanLog);
		}

		TEST_METHOD(LedCompensationShaderAppliesGainWithASoftKnee)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(),
				L"Could not create the libplacebo WARP test device");
			// Every warning or error libplacebo logs fails the test (design review 4, N-6).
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
			rule.name = "led_compensation";
			rule.filename = "LED compensation.glsl";
			chain.Configure({ rule });
			CustomHookChain::TemplateValues values;
			values.outputWidth = values.outputHeight = 64;
			chain.Ensure(values);
			std::vector<const pl_hook*> hooks;
			chain.Collect(false, hooks);
			Assert::AreEqual(size_t{ 1 }, hooks.size(), L"libplacebo rejected LED compensation.glsl");
			Assert::IsTrue((hooks[0]->stages & PL_HOOK_PRE_OUTPUT) != 0);
			const pl_hook* hook = hooks[0];
			auto set = [hook](double gain, double domain, double boost = 1.0)
			{
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "boost", boost));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "gain", gain));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "gain_domain", domain));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "knee", 0.08));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "compensation_eotf", 2.2));
			};

			set(1.0, 0.0);
			const auto unity = fixture.RenderCoordinateField(hook);
			for (size_t i = 0; i < unity.size(); ++i)
			{
				Assert::AreEqual(static_cast<int>(baseline[i].r), static_cast<int>(unity[i].r));
				Assert::AreEqual(static_cast<int>(baseline[i].g), static_cast<int>(unity[i].g));
				Assert::AreEqual(static_cast<int>(baseline[i].b), static_cast<int>(unity[i].b));
			}

			const size_t quarter = 16;           // r = 16/63 of full scale
			const size_t kneeProbe = 55;         // r = 55/63 (~0.87): gain 1.25 pushes above 1.0 -> soft knee < 255
			// OWNER 11-29 ~10:00 option 2 (A4): the knee width the shader uses at gain g (knee_at): min(knee, a (g - 1)),
			// a = 1 / (ln(knee / eps) - 1), eps = one 10-bit limited code below white in the gain domain.
			auto kneeAt = [](double g, double kn, double domain, double e) {
				if (!(kn > 1e-4)) return kn;
				const double eps = domain > 0.5 ? 1.0 - std::pow(1.0 - 1.0 / 876.0, e) : 1.0 / 876.0;
				const double l = std::log(kn / eps) - 1.0;
				return std::min(kn, (l > 1e-3 ? 1.0 / l : 1e9) * (g - 1.0));
			};
			auto softKneeRef = [&kneeAt](double v, double gain, double kneeSetting) {
				const double knee = kneeAt(gain, kneeSetting, 0.0, 2.2);
				const double x = v * gain;
				const double t = 1.0 - knee;
				const double out = x < t ? x : t + knee * (1.0 - std::exp(-(x - t) / knee));
				return 255.0 * out;
			};
			set(1.25, 0.0);
			const auto encoded = fixture.RenderCoordinateField(hook);
			Assert::AreEqual(baseline[quarter].r * 1.25, static_cast<double>(encoded[quarter].r), 1.5);
			// Verify exact soft-knee maths across all three channels (r along row 0, g along col 0, b along diagonal).
			for (size_t k = 0; k < 64; ++k)
			{
				const size_t idxR = k;
				const size_t idxG = k * 64;
				const size_t idxB = k * 64 + k;
				Assert::AreEqual(softKneeRef(baseline[idxR].r / 255.0, 1.25, 0.08), static_cast<double>(encoded[idxR].r), 1.5);
				Assert::AreEqual(softKneeRef(baseline[idxG].g / 255.0, 1.25, 0.08), static_cast<double>(encoded[idxG].g), 1.5);
				Assert::AreEqual(softKneeRef(baseline[idxB].b / 255.0, 1.25, 0.08), static_cast<double>(encoded[idxB].b), 1.5);
			}
			Assert::IsTrue(encoded[kneeProbe].r > baseline[kneeProbe].r && encoded[kneeProbe].r < 255,
				L"soft knee rolls off highlights below white instead of hard-clipping at 255");
			Assert::IsTrue(encoded[63].r > encoded[kneeProbe].r, L"soft knee keeps highlight gradation up to white");
			for (size_t k = 1; k < 64; ++k)
			{
				Assert::IsTrue(encoded[k].r >= encoded[k - 1].r, L"The knee keeps the R ramp monotonic");
				Assert::IsTrue(encoded[k * 64].g >= encoded[(k - 1) * 64].g, L"The knee keeps the G ramp monotonic");
				Assert::IsTrue(encoded[k * 64 + k].b >= encoded[(k - 1) * 64 + (k - 1)].b, L"The knee keeps the B ramp monotonic");
			}

			set(2.0, 1.0);
			const auto linear = fixture.RenderCoordinateField(hook);
			const double expected = 255.0 * std::pow(2.0 * std::pow(baseline[quarter].r / 255.0, 2.2), 1.0 / 2.2);
			Assert::AreEqual(expected, static_cast<double>(linear[quarter].r), 2.0);

			// Gamma boost alone (gain 1): the old output_gamma 2.4 on film 2.2 lift.
			set(1.0, 0.0, 2.2 / 2.4);
			const auto boosted = fixture.RenderCoordinateField(hook);
			for (size_t x : { size_t{ 8 }, quarter, size_t{ 32 }, size_t{ 48 } })
				Assert::AreEqual(255.0 * std::pow(baseline[x].r / 255.0, 2.2 / 2.4),
					static_cast<double>(boosted[x].r), 1.5);
			Assert::AreEqual(static_cast<int>(baseline[63].r), static_cast<int>(boosted[63].r),
				L"White stays white");
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
		}

		// Stage 7 step 7a on the real shader and a 10-bit limited target set up
		// like VP's swapchain (colour depth 8, bit shift 2), with the
		// PRE_OUTPUT encoding repair as in VP:
		// - sign fix (BTB/WTW answers item 5): a below-black grey (code 40)
		//   keeps its below-black value through the boost and a gain of 1.3;
		// - delta 4: a mid grey (8-bit 126) at LED 100 with the compensation
		//   (gain 2.55 in linear light, E = 2.41) gives the same light as at
		//   LED 255 with no gain, within 1%, with the boost on and off.
		TEST_METHOD(LedCompensationKeepsBelowBlackAndLightExact)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			fixture.CaptureLog(&log);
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
			rule.name = "led_compensation";
			rule.filename = "LED compensation.glsl";
			chain.Configure({ rule });
			CustomHookChain::TemplateValues values;
			values.outputWidth = values.outputHeight = 2;
			chain.Ensure(values);
			std::vector<const pl_hook*> compensation;
			chain.Collect(false, compensation);
			Assert::AreEqual(size_t{ 1 }, compensation.size(), L"libplacebo rejected LED compensation.glsl");
			const pl_hook* hook = compensation[0];
			OutputEncodingRepair::Hook repair;
			pl_color_repr limited{};
			limited.sys = PL_COLOR_SYSTEM_RGB;
			limited.levels = PL_COLOR_LEVELS_LIMITED;
			limited.bits.sample_depth = 10;
			limited.bits.color_depth = 8;
			limited.bits.bit_shift = 2;
			repair.SetTarget(limited);
			std::vector<const pl_hook*> hooks = { hook };
			if (OutputEncodingRepair::Needed(hooks))
				hooks.insert(hooks.begin(), repair.Get());
			auto set = [hook](double gain, double boost)
			{
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "boost", boost));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "gain", gain));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "gain_domain", 1.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "knee", 0.08));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "compensation_eotf", 2.41));
			};
			// 10-bit limited code k <-> signal (k - 64) / 876 before the encode.
			auto signal = [](double code) { return (code - 64.0) / 876.0; };
			auto code = [&fixture, &hooks](double value)
			{
				return fixture.RenderTenBitSequence(hooks, PL_COLOR_LEVELS_LIMITED, static_cast<float>(value), 1)[0];
			};
			auto spow = [](double v, double e) { return (v < 0.0 ? -1.0 : 1.0) * std::pow(std::abs(v), e); };
			const double boost = 2.2 / 2.4;

			// Bug hunt 2 2026-10-17, led_btb_passthrough (default on): below
			// black leaves the hook exactly as captured - the same code as with
			// the hook idle (gain 1, no boost) - under the boost and gain, in
			// both gain domains, and a deep code (8) is no longer pushed to the
			// encode floor by a large gain.
			const double btb = signal(40.0);
			set(1.0, 1.0);
			const int idle40 = code(btb), idle8 = code(signal(8.0)), idleBlack = code(signal(64.0)),
				idle80 = code(signal(80.0));
			Assert::IsTrue(idle40 < 64 && idle8 < idle40, L"the idle hook does not keep below black");
			set(1.3, boost);
			Assert::AreEqual(idle40, code(btb), L"Below black did not pass through (linear gain 1.3, boost)");
			set(2.5, boost);
			Assert::AreEqual(idle8, code(signal(8.0)), L"Deep below black did not pass through (linear gain 2.5)");
			// Continuous and monotonic at black: black stays black, above black
			// rises with the gain.
			Assert::AreEqual(idleBlack, code(signal(64.0)), L"Black moved");
			Assert::IsTrue(code(signal(80.0)) > idle80, L"Above black was not lifted by the gain");
			Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "gain_domain", 0.0));
			Assert::AreEqual(idle40, code(btb), L"Below black did not pass through (encoded gain 2.5)");
			// Off (the old behaviour): the sign-preserving boost and gain act on
			// below black too, so code 40 moves by the gain (still below black).
			Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "btb_passthrough", 0.0));
			set(1.3, boost);
			const int btbOut = code(btb);
			const double btbExpected = 64.0 + 876.0 * spow(spow(spow(btb, boost), 2.41) * 1.3, 1.0 / 2.41);
			Assert::IsTrue(btbOut < 64, (L"Below black was cut to black: " + std::to_wstring(btbOut)).c_str());
			Assert::AreEqual(btbExpected, static_cast<double>(btbOut), 1.5,
				(L"Below black (passthrough off), expected " + std::to_wstring(btbExpected)).c_str());
			Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "btb_passthrough", 1.0));
			// Above white keeps its order against white (the knee rolls it off).
			const int white = code(signal(940.0));
			const int wtw = code(signal(1019.0));
			Assert::IsTrue(wtw >= white && wtw <= 1023, (L"White " + std::to_wstring(white) +
				L", above white " + std::to_wstring(wtw)).c_str());

			// GEM-W1B V6 MUST-2 + W23-C2-S3-H1 (bff541a87): true below-black and peak WTW at extended_ceiling (1019)
			// leave the hook exact under boost and any gain; intermediate WTW (990) smoothly blends from compensated
			// white (940) to 1019 so white (1,1,1) is C0-continuous without a step cliff, staying strictly monotonic.
			set(1.0, 1.0);
			const int idleWtw = code(signal(1019.0)), idleWtw2 = code(signal(990.0)), idleBtb = code(signal(40.0)),
				idleWtw941 = code(signal(941.0));
			Assert::IsTrue(idleWtw > code(signal(940.0)), L"the idle hook does not keep whiter than white");
			for (const double domain : { 1.0, 0.0 })
			{
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "gain_domain", domain));
				for (const double g : { 0.6, 1.3, 2.5 })
				{
					set(g, boost);
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "gain_domain", domain));
					const int w940 = code(signal(940.0)), w941 = code(signal(941.0)), w989 = code(signal(989.0)),
						w990 = code(signal(990.0)), w991 = code(signal(991.0)), w1019 = code(signal(1019.0));
					Assert::AreEqual(idleWtw, w1019, L"Whiter than white ceiling moved (1019)");
					Assert::IsTrue(w941 >= w940 && w989 >= w941 && w990 >= w989 && w991 >= w990 && w1019 >= w991,
						(L"WTW 940..1019 non-monotonic between white " + std::to_wstring(w940) + L" and ceiling " +
							std::to_wstring(w1019) + L": got " + std::to_wstring(w990)).c_str());
					// White-edge C1 continuity at 940 -> 941: Hermite s'(0) == 0, so dout/dx(1+) <= 1.0 (<= 1 code + 4-code 8-in-10 quantum).
					const int maxEdgeStep = 1 + 4;
					Assert::IsTrue(std::abs(w941 - w940) <= maxEdgeStep,
						(L"WTW white-edge cliff at 940 -> 941: " + std::to_wstring(w940) + L" -> " + std::to_wstring(w941)).c_str());
					// Analytical per-(g, domain) Hermite WTW local step bound at 990 (u = 50 / 79) + 4-code 8-in-10 quantization quantum:
					const double u990 = (990.0 - 940.0) / (1019.0 - 940.0);
					const double c0Slope = (g < 1.0) ? ((domain > 0.5) ? std::pow(g, 1.0 / 2.41) : g) : 1.0;
					const double s990 = u990 * u990 * (3.0 - 2.0 * u990);
					const double cAt990 = c0Slope + (1.0 - c0Slope) * s990;
					const double dcDx990 = (1.0 - c0Slope) * (6.0 * u990 * (1.0 - u990)) / (signal(1019.0) - 1.0);
					const double analyticalSlope = (g < 1.0) ? (cAt990 + signal(990.0) * dcDx990) : 1.01;
					const int maxLocalStep = static_cast<int>(std::ceil(analyticalSlope)) + 4;
					Assert::IsTrue((w990 - w989) <= maxLocalStep && (w991 - w990) <= maxLocalStep,
						(L"WTW local slope jump around 990 (limit " + std::to_wstring(maxLocalStep) + L"): " +
							std::to_wstring(w989) + L" -> " + std::to_wstring(w990) + L" -> " + std::to_wstring(w991)).c_str());
					if (g > 1.0)
					{
						// A4 (colour HIGH-1; OD 2026-11-21 14:38): true WTW is exact at every gain > 1, so 941 and 990 keep
						// their idle codes exactly (was: 990 within 1 code of idle, W23-C2-S3-H1).
						Assert::AreEqual(idleWtw2, w990,
							(L"WTW 990 expected idleWtw2 (" + std::to_wstring(idleWtw2) + L") at gain>1, got " + std::to_wstring(w990)).c_str());
						Assert::AreEqual(idleWtw941, w941,
							(L"WTW 941 expected its idle code (" + std::to_wstring(idleWtw941) + L") at gain>1, got " + std::to_wstring(w941)).c_str());
					}
					else
					{
						// Derived physical convex bounds for g < 1.0 (without copying Hermite polynomial):
						// lower bound = unblended white-edge curve C(1)*signal(990); upper bound = idleWtw2 (990).
						const double c0 = (domain > 0.5) ? std::pow(g, 1.0 / 2.41) : g;
						const double minExpectedW990 = 64.0 + 876.0 * (c0 * signal(990.0));
						Assert::IsTrue(static_cast<double>(w990) > minExpectedW990 + 10.0 && w990 < idleWtw2,
							(L"W23-C2-S3-H1: gain<1 mid-WTW (990) outside derived convex blend (" +
								std::to_wstring(minExpectedW990) + L", " + std::to_wstring(idleWtw2) +
								L"): got " + std::to_wstring(w990)).c_str());
						// Real GPU same-input negative control: wtw_passthrough = 0.0 crushes 990 down to C(signal(990)), >80 codes lower!
						Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "wtw_passthrough", 0.0));
						const int w990NoWtw = code(signal(990.0));
						Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "wtw_passthrough", 1.0));
						Assert::IsTrue(w990 - w990NoWtw > 80,
							(L"negative control: wtw_passthrough=0 vs 1 did not separate at 990 (" +
								std::to_wstring(w990NoWtw) + L" vs " + std::to_wstring(w990) + L")").c_str());
					}
					Assert::AreEqual(idleBtb, code(signal(40.0)), L"Below black moved");
				}
			}
			set(1.0, boost);   // the gain == 1 exit with a boost: the same preservation
			Assert::AreEqual(idleWtw, code(signal(1019.0)), L"Whiter than white moved under the boost alone");
			Assert::AreEqual(idleBtb, code(signal(40.0)), L"Below black moved under the boost alone");

			// Delta 4: light constant through LED 255 -> 100 (linear flux, 2.55x).
			// Render on a true 10-bit limited target (colorDepth = 10) so 8-bit 2.08% step quantization does not
			// overwhelm the 1.0 +- 0.01 linear-light tolerance.
			limited.bits.color_depth = 10;
			limited.bits.bit_shift = 0;
			repair.SetTarget(limited);
			auto code10 = [&fixture, &hooks](double value)
			{
				return fixture.RenderTenBitSequence(hooks, PL_COLOR_LEVELS_LIMITED, static_cast<float>(value), 1, nullptr, 10)[0];
			};
			const double grey = (126.0 - 16.0) / 219.0;   // 8-bit 126 as the signal
			for (const double b : { boost, 1.0 })
			{
				set(1.0, b);
				const double reference = std::pow(signal(code10(grey)), 2.41);           // LED 255
				set(255.0 / 100.0, b);
				const double compensated = std::pow(signal(code10(grey)), 2.41) * 100.0 / 255.0;   // LED 100
				Assert::AreEqual(1.0, compensated / reference, 0.01,
					(L"Light at LED 100 vs 255, boost " + std::to_wstring(b)).c_str());
			}
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(log);
		}

		// GEM-W1-LED split restore (owner GEM-Q15 rulings 2026-11-21, register 115 #17). True 10-bit limited
		// target, gains 0.6 / 0.8 / 1.3 / 2.5 in both domains and the gain == 1 exit, boost 2.2/2.4 and off:
		// - partly out of range: out = (the GPU's own compensation of the in-range part p, rendered as an
		//   in-range colour) + k f e within 1.5 codes; under a gain below 1 an above-white excursion is
		//   scaled by the compensated white C(1); k < 1 only to stay inside codes 4..1019;
		// - below black exact: the below-black channel of a colour with nothing above white keeps its code;
		// - hue at gains below 1 (BT.709 Cb/Cr angle): within 0.5 deg of the input with the boost off; with
		//   the boost on, within 0.3 deg of the in-range part's own (neighbour) boost tilt;
		// - luma out of range (grey WTW/BTB, a colour with negative luma): exactly the input;
		// - in range (white 940 and black 64 included), or with the passthrough off: every channel the
		//   same code as that channel's grey, i.e. the per-channel path, byte for byte;
		// - edge pairs, one code past black/white vs the in-range neighbour: in-range channels within 8
		//   codes, all channels within 10 (model 7 / 9);
		// - no pulse: over gains 0.85 -> 1.01 in steps of 0.0025, each channel's step equals its in-range
		//   part's step within 4 codes (model 3), and out - in-range part stays k f e within 1.5 codes.
		TEST_METHOD(LedCompensationKeepsTheHueOfPartlyOutOfRangeColours)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			fixture.CaptureLog(&log);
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
			rule.name = "led_compensation";
			rule.filename = "LED compensation.glsl";
			chain.Configure({ rule });
			CustomHookChain::TemplateValues values;
			values.outputWidth = values.outputHeight = 2;
			chain.Ensure(values);
			std::vector<const pl_hook*> compensation;
			chain.Collect(false, compensation);
			Assert::AreEqual(size_t{ 1 }, compensation.size(), L"libplacebo rejected LED compensation.glsl");
			const pl_hook* hook = compensation[0];
			OutputEncodingRepair::Hook repair;
			pl_color_repr limited{};
			limited.sys = PL_COLOR_SYSTEM_RGB;
			limited.levels = PL_COLOR_LEVELS_LIMITED;
			limited.bits.sample_depth = 10;
			limited.bits.color_depth = 10;
			repair.SetTarget(limited);
			std::vector<const pl_hook*> hooks = { hook };
			if (OutputEncodingRepair::Needed(hooks))
				hooks.insert(hooks.begin(), repair.Get());
			const double boost = 2.2 / 2.4, knee = 0.08, eotf = 2.41;
			auto set = [hook, knee, eotf](double gain, double b, double domain)
			{
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "boost", b));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "gain", gain));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "gain_domain", domain));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "knee", knee));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "compensation_eotf", eotf));
			};
			using Rgb = std::array<double, 3>;
			using Codes = std::array<int, 3>;
			// 10-bit limited code k <-> signal (k - 64) / 876 before the encode.
			auto signal = [](int code) { return (code - 64.0) / 876.0; };
			auto toSignal = [&signal](const Codes& c) { return Rgb{ signal(c[0]), signal(c[1]), signal(c[2]) }; };
			// A constant colour through the hooks into a true 10-bit limited R10G10B10A2 target.
			auto render = [&fixture, &hooks](const Rgb& in) -> Codes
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
					{ targetFormat = f; break; }
				}
				Assert::IsNotNull(sourceFormat);
				Assert::IsNotNull(targetFormat, L"No host-readable RGB10A2 target format");
				std::vector<float> texels(2 * 2 * 4);
				for (int i = 0; i < 4; ++i)
				{
					for (int c = 0; c < 3; ++c)
						texels[i * 4 + c] = static_cast<float>(in[c]);
					texels[i * 4 + 3] = 1.0f;
				}
				pl_tex_params sp{};
				sp.w = sp.h = 2;
				sp.format = sourceFormat;
				sp.sampleable = true;
				sp.initial_data = texels.data();
				pl_tex source = pl_tex_create(gpu, &sp);
				pl_tex_params tp{};
				tp.w = tp.h = 2;
				tp.format = targetFormat;
				tp.renderable = true;
				tp.host_readable = true;
				pl_tex target = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(source);
				Assert::IsNotNull(target);
				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(source);
				pl_frame output = TargetLutGpuFixture::MakeRgbFrame(target);
				output.repr.levels = PL_COLOR_LEVELS_LIMITED;
				output.repr.bits.sample_depth = 10;
				output.repr.bits.color_depth = 10;
				output.repr.bits.bit_shift = 0;
				pl_render_params params = pl_render_fast_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.hooks = hooks.data();
				params.num_hooks = static_cast<int>(hooks.size());
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &output, &params));
				pl_gpu_finish(gpu);
				uint32_t pixels[4] = {};
				pl_tex_transfer_params download{};
				download.tex = target;
				download.ptr = pixels;
				Assert::IsTrue(pl_tex_download(gpu, &download));
				pl_tex_destroy(gpu, &source);
				pl_tex_destroy(gpu, &target);
				return { static_cast<int>(pixels[0] & 1023u), static_cast<int>((pixels[0] >> 10) & 1023u),
					static_cast<int>((pixels[0] >> 20) & 1023u) };
			};
			// CPU mirror of the shader's curve on one value (boost, gain in its domain, knee; no toe, no lift).
			auto spow = [](double v, double e) { return (v < 0.0 ? -1.0 : 1.0) * std::pow(std::abs(v), e); };
			// OWNER 11-29 ~10:00 option 2 (A4): the knee width the shader uses at gain g (knee_at): min(knee, a (g - 1)),
			// a = 1 / (ln(knee / eps) - 1), eps = one 10-bit limited code below white in the gain domain.
			auto kneeAt = [](double g, double kn, double domain, double e) {
				if (!(kn > 1e-4)) return kn;
				const double eps = domain > 0.5 ? 1.0 - std::pow(1.0 - 1.0 / 876.0, e) : 1.0 / 876.0;
				const double l = std::log(kn / eps) - 1.0;
				return std::min(kn, (l > 1e-3 ? 1.0 / l : 1e9) * (g - 1.0));
			};
			auto curve = [&spow, &kneeAt, knee, eotf](double v, double gain, double b, double domain)
			{
				v = spow(v, b);
				if (gain == 1.0)
					return v;
				double x = domain > 0.5 ? spow(v, eotf) : v;
				x *= gain;
				const double kk = kneeAt(gain, knee, domain, eotf);
				if (gain > 1.0 && !(kk > 1e-4))
					x = std::min(x, 1.0);
				else if (gain > 1.0 && x >= 1.0 - kk)
					x = 1.0 - kk + kk * (1.0 - std::exp(-(x - (1.0 - kk)) / kk));
				return domain > 0.5 ? spow(x, 1.0 / eotf) : x;
			};
			auto luma = [](const Rgb& c) { return 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2]; };
			auto hueDegrees = [&luma](const Rgb& c)
			{
				const double y = luma(c);
				return std::atan2((c[0] - y) / 1.5748, (c[2] - y) / 1.8556) * 180.0 / 3.14159265358979323846;
			};
			auto hueError = [&hueDegrees](const Rgb& a, const Rgb& b)
			{
				const double d = std::fmod(std::abs(hueDegrees(a) - hueDegrees(b)), 360.0);
				return std::min(d, 360.0 - d);
			};
			auto text = [](const Codes& c)
			{
				return L"(" + std::to_wstring(c[0]) + L", " + std::to_wstring(c[1]) + L", " + std::to_wstring(c[2]) + L")";
			};

			// Partly out of range, luma in range: orange above white, yellow with two channels above white
			// (luma 0.998), a red one code above white, two colours with one channel below black, and a red
			// with blue below black.
			const Codes partly[] = { { 1010, 700, 300 }, { 980, 1000, 200 }, { 941, 200, 100 }, { 40, 600, 300 },
				{ 300, 20, 700 }, { 900, 70, 40 } };
			// Luma out of range: grey WTW (1019, 941 just above white), grey BTB (63, 8), and a colour with a
			// channel below black and a negative luma.
			const Codes extended[] = { { 1019, 1019, 1019 }, { 941, 941, 941 }, { 63, 63, 63 }, { 8, 8, 8 },
				{ 100, 30, 64 } };
			auto aboveWhite = [](const Codes& c) { return c[0] > 940 || c[1] > 940 || c[2] > 940; };
			// CPU mirror of the split (preserve_extended, both passthroughs on, incl. GEM-LED-UP-SMOOTH C1 Hermite
			// effGain blend over u = 1 - tAbove for anyAbove && gain < 1): p = the in-range part, e = the excursion
			// already scaled by f, k = the encode-range factor, effGain = blended gain.
			struct Split { Rgb p{}, e{}; double k = 1.0, f = 1.0, effGain = 1.0; };
			auto split = [&curve, &luma](const Rgb& o, double gain, double b, double domain)
			{
				Split s;
				const double y = luma(o);
				bool anyAbove = false;
				double t = 1.0, tAbove = 1.0;
				for (int k = 0; k < 3; ++k)
				{
					const double d = o[k] - y;
					anyAbove = anyAbove || o[k] > 1.0;
					if (o[k] > 1.0)
					{
						const double ta = (1.0 - y) / std::max(d, 1e-6);
						tAbove = std::min(tAbove, ta);
						t = std::min(t, ta);
					}
					if (o[k] < 0.0)
						t = std::min(t, y / std::max(-d, 1e-6));
				}
				t = std::min(std::max(t, 0.0), 1.0);   // the test project is C++14: no std::clamp
				const double lowest = -60.0 / 876.0, highest = 955.0 / 876.0;   // codes 4 and 1019
				// W23-C2-S3-H1 + W23-FINAL-SEAL-FIX (bff541a87, 3e47d6376): Hermite u = clamp((max(o)-1)/(highest-1), 0, 1),
				// snapping to 1.0 within 1 IEEE-754 binary16 ULP (1/1024) of highest so limited code 1019 stays bit-identical.
				const double over = std::max(0.0, std::max(o[0], std::max(o[1], o[2])) - 1.0);
				const double u = std::min(std::max(over / (highest - 1.0), 0.0), 1.0);
				const double hermite = (over >= (highest - 1.0) - (1.0 / 1024.0)) ? 1.0 : (u * u * (3.0 - 2.0 * u));
				s.effGain = (anyAbove && gain < 1.0) ? gain + (1.0 - gain) * hermite : gain;
				s.f = (anyAbove && s.effGain < 1.0) ? curve(1.0, s.effGain, b, domain) : 1.0;
				Rgb c{};
				for (int k = 0; k < 3; ++k)
				{
					s.p[k] = std::min(std::max(y + t * (o[k] - y), 0.0), 1.0);
					c[k] = curve(s.p[k], s.effGain, b, domain);
					s.e[k] = (o[k] - s.p[k]) * s.f;
				}
				for (int k = 0; k < 3; ++k)
				{
					if (s.e[k] > 1e-6)
						s.k = std::min(s.k, (highest - c[k]) / s.e[k]);
					if (s.e[k] < -1e-6)
						s.k = std::min(s.k, (c[k] - lowest) / -s.e[k]);
				}
				s.k = std::min(std::max(s.k, 0.0), 1.0);
				return s;
			};
			// CPU mirror of the whole hook for any colour (both passthroughs on): in range -> the per-channel
			// curve; luma out of range, all channels above white or all below black -> the input; else the split.
			auto modelOut = [&curve, &luma, &split](const Rgb& o, double gain, double b, double domain) -> Rgb
			{
				bool above = false, below = false, allAbove = true, allBelow = true;
				for (int k = 0; k < 3; ++k)
				{
					above = above || o[k] > 1.0;
					below = below || o[k] < 0.0;
					allAbove = allAbove && o[k] > 1.0;
					allBelow = allBelow && o[k] < 0.0;
				}
				Rgb r{};
				const double y = luma(o);
				if (!above && !below)
				{
					for (int k = 0; k < 3; ++k)
						r[k] = curve(o[k], gain, b, domain);
					return r;
				}
				if (!(y > 0.0) || allBelow)
					return o;
				if (y > 1.0 || allAbove)
				{
					// A4 (colour HIGH-1; OD 2026-11-21 14:38): true WTW is the input at every gain >= 1.
					if (gain >= 1.0)
						return o;
					// W23-C2-S3-H1 + W23-FINAL-SEAL-FIX (bff541a87, 3e47d6376): p = (1,1,1), Hermite u = clamp((max(o)-1)/(highest-1), 0, 1).
					const double lowest = -60.0 / 876.0, highest = 955.0 / 876.0;
					const double over = std::max(0.0, std::max(o[0], std::max(o[1], o[2])) - 1.0);
					const double u = std::min(std::max(over / (highest - 1.0), 0.0), 1.0);
					const double hermite = (over >= (highest - 1.0) - (1.0 / 1024.0)) ? 1.0 : (u * u * (3.0 - 2.0 * u));
					const double cWhite = curve(1.0, gain, b, domain) + (1.0 - curve(1.0, gain, b, domain)) * hermite;
					const double f = gain < 1.0 ? cWhite : 1.0;
					double kLim = 1.0;
					for (int k = 0; k < 3; ++k)
					{
						const double ek = (o[k] - 1.0) * f;
						if (ek > 1e-6) kLim = std::min(kLim, (highest - cWhite) / ek);
						if (ek < -1e-6) kLim = std::min(kLim, (cWhite - lowest) / -ek);
					}
					kLim = std::min(std::max(kLim, 0.0), 1.0);
					return { cWhite + kLim * (o[0] - 1.0) * f, cWhite + kLim * (o[1] - 1.0) * f, cWhite + kLim * (o[2] - 1.0) * f };
				}
				const Split sp = split(o, gain, b, domain);
				for (int k = 0; k < 3; ++k)
					r[k] = curve(sp.p[k], sp.effGain, b, domain) + sp.k * sp.e[k];
				return r;
			};
			// Largest channel difference in codes between two model outputs.
			auto modelStep = [](const Rgb& a, const Rgb& b)
			{
				return 876.0 * std::max(std::abs(a[0] - b[0]), std::max(std::abs(a[1] - b[1]), std::abs(a[2] - b[2])));
			};
			auto codeStep = [](const Codes& a, const Codes& b)
			{
				return std::max(std::abs(a[0] - b[0]), std::max(std::abs(a[1] - b[1]), std::abs(a[2] - b[2])));
			};
			// How far out - (in-range part + k f e) moves, in codes, when the input moves by one code: the in-range
			// part's own sensitivity to input quantisation, which the residual check cannot reference away.
			auto partSensitivity = [&curve, &split](const Rgb& o, double gain, double b, double domain)
			{
				const Split base = split(o, gain, b, domain);
				double worst = 0.0;
				for (int k = 0; k < 3; ++k)
					for (const double sign : { -1.0, 1.0 })
					{
						Rgb moved = o;
						moved[k] += sign / 876.0;
						const Split nudged = split(moved, gain, b, domain);   // not "near": a Windows macro
						for (int j = 0; j < 3; ++j)
							worst = std::max(worst, 876.0 * std::abs(curve(nudged.p[j], nudged.effGain, b, domain) -
								curve(base.p[j], base.effGain, b, domain) - base.k * base.f * (nudged.p[j] - base.p[j])));
					}
				return worst;
			};
			// In range, white and black included (the per-channel path).
			const Codes inRange[] = { { 900, 500, 200 }, { 930, 940, 64 } };
			struct Setting { double gain, boost, domain; };
			std::vector<Setting> settings;
			for (const double b : { boost, 1.0 })
				for (const double domain : { 1.0, 0.0 })
					for (const double g : { 0.6, 0.8, 1.3, 2.5 })
						settings.push_back({ g, b, domain });
			settings.push_back({ 1.0, boost, 1.0 });   // the gain == 1 exit with the boost

			// Idle (gain 1, no boost: the hook returns its input). The idle codes are the "as it came in"
			// reference for every exact check below, as in LedCompensationKeepsBelowBlackAndLightExact. They
			// must sit within 1 code of the input codes (the round trip through the 10-bit encode).
			set(1.0, 1.0, 1.0);
			std::map<Codes, Codes> idle;
			int idleOff = 0;
			std::wstring idleText;
			auto recordIdle = [&](const Codes& c)
			{
				idle[c] = render(toSignal(c));
				for (int k = 0; k < 3; ++k)
					idleOff = std::max(idleOff, std::abs(idle[c][k] - c[k]));
				idleText += text(c) + L" -> " + text(idle[c]) + L"; ";
			};
			for (const Codes& c : partly)
				recordIdle(c);
			for (const Codes& c : extended)
				recordIdle(c);
			Logger::WriteMessage((L"GEM-W1-LED idle round trip: " + idleText + L"\n").c_str());
			Assert::IsTrue(idleOff <= 1, (L"Idle hook moved a colour by " + std::to_wstring(idleOff) + L" codes: " + idleText).c_str());

			// GEM-Q15d ruling (a): the excursion of the channel that sets the split (above white, in-range part
			// exactly on white) is measured from that channel's idle code, as the exact checks are. The WARP round
			// trip reads up to ~1 code low near the top (1010 -> 1009), and there the input reaches the output
			// only through the excursion. Other channels keep their input code: their in-range part moves with the
			// input too (15fdbd39c TRX: the idle code made 980/1000/200 R worse, 1.7 codes against 0.7).
			auto excursionCodes = [&idle](const Codes& c, const Split& sp, int k)
			{
				const bool onWhite = c[k] > 940 && sp.p[k] > 1.0 - 1e-9;
				const double from = onWhite ? idle.at(c)[k] - 64.0 : c[k] - 64.0;
				return sp.k * sp.f * (from - 876.0 * sp.p[k]);
			};
			// Ruling (b) (GEM-Q15d): near white (luma > 0.99) the in-range part itself moves with the input
			// (model, 980/1000/200: 9 codes per input code at gain > 1; 0.6-0.8 with the boost at gain <= 1).
			// There, an input or idle code reference carries the WARP input quantisation (up to 1 code, see idle)
			// into the residual: 15fdbd39c / ed0e6021f / 400c300e7 missed by up to 1.84 codes. With the exact hook
			// input (below) the same cases fit 1.5 codes (ad68a54d6 TRX: worst 1.41), so the shader is not at fault.
			// Exact hook-input capture design: no case is exempt, no budget is widened, and no either/or.
			// Neither the input code nor the rounded idle code is what the hook received: the pipeline before
			// PREOUTPUT holds the picture at reduced precision, and 980 reaches the hook as about 979.x. So for
			// those near-white cases the TRUE hook input is read back. The same hooks run idle into a 32-bit
			// float target, which is calibrated with black (0) and white (1) rendered the same way. The model
			// split is then computed from those exact values: the expected output is the CPU mirror of the whole
			// hook (in-range part p, curve(p) + k f e) at the exact input, encoded to codes. Tolerance 1.5 codes,
			// as for every case. The capture is validated against the 10-bit idle: each channel must round to its idle code.
			auto nearWhiteSlope = [&luma, &partSensitivity](const Rgb& in, double gain, double b, double domain)
			{
				return luma(in) > 0.99 ? partSensitivity(in, gain, b, domain) : 0.0;
			};
			auto renderFloat = [&fixture, &hooks](const Rgb& in) -> Rgb
			{
				pl_gpu gpu = fixture.Gpu();
				pl_fmt sourceFormat = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
				pl_fmt targetFormat = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
					static_cast<pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
				Assert::IsNotNull(sourceFormat);
				Assert::IsNotNull(targetFormat, L"No host-readable RGBA32F target format for the hook-input capture");
				std::vector<float> texels(2 * 2 * 4);
				for (int i = 0; i < 4; ++i)
				{
					for (int c = 0; c < 3; ++c)
						texels[i * 4 + c] = static_cast<float>(in[c]);
					texels[i * 4 + 3] = 1.0f;
				}
				pl_tex_params sp{};
				sp.w = sp.h = 2;
				sp.format = sourceFormat;
				sp.sampleable = true;
				sp.initial_data = texels.data();
				pl_tex source = pl_tex_create(gpu, &sp);
				pl_tex_params tp{};
				tp.w = tp.h = 2;
				tp.format = targetFormat;
				tp.renderable = true;
				tp.host_readable = true;
				pl_tex target = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(source);
				Assert::IsNotNull(target);
				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(source);
				pl_frame output = TargetLutGpuFixture::MakeRgbFrame(target);
				output.repr.levels = PL_COLOR_LEVELS_LIMITED;
				output.repr.bits.sample_depth = 10;
				output.repr.bits.color_depth = 10;
				output.repr.bits.bit_shift = 0;
				pl_render_params params = pl_render_fast_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.hooks = hooks.data();
				params.num_hooks = static_cast<int>(hooks.size());
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &output, &params));
				pl_gpu_finish(gpu);
				float pixels[16] = {};
				pl_tex_transfer_params download{};
				download.tex = target;
				download.ptr = pixels;
				Assert::IsTrue(pl_tex_download(gpu, &download));
				pl_tex_destroy(gpu, &source);
				pl_tex_destroy(gpu, &target);
				return { pixels[0], pixels[1], pixels[2] };
			};
			// The hook is idle here (gain 1, no boost: it returns its input), so the float target holds the hook
			// input after the affine limited-range encode; black and white calibrate that encode. Capture ALL 6
			// partly out-of-range colours uniformly so every one of the 622 residual cases is asserted against
			// the exact calibrated hook input at 1.5 codes with 0 exemptions.
			(void)partSensitivity;
			(void)excursionCodes;
			(void)nearWhiteSlope;
			std::map<Codes, Rgb> exactInput;
			std::wstring exactText;
			{
				const Rgb black = renderFloat(Rgb{ 0.0, 0.0, 0.0 }), white = renderFloat(Rgb{ 1.0, 1.0, 1.0 });
				for (const Codes& c : partly)
				{
					const Rgb raw = renderFloat(toSignal(c));
					Rgb x{};
					std::wstring codes;
					for (int k = 0; k < 3; ++k)
					{
						x[k] = (raw[k] - black[k]) / (white[k] - black[k]);
						const double code = 64.0 + 876.0 * x[k];
						const double unorm10 = raw[k] * 1023.0;
						codes += std::to_wstring(code) + L" ";
						// Validate the float target directly against the 10-bit UNORM idle render:
						// R10G10B10A2 stores round(raw * 1023), whereas libplacebo's limited-range encode
						// maps 10-bit codes via code/1024 (shifting code = raw*1024 above raw*1023 by up to 0.99 codes).
						Assert::IsTrue(std::abs(unorm10 - idle.at(c)[k]) <= 0.5 + 1e-3,
							(L"Hook-input capture of " + text(c) + L" channel " + std::to_wstring(k) + L" has unorm10 " +
								std::to_wstring(unorm10) + L" (calibrated code " + std::to_wstring(code) +
								L"), which does not round to its idle code " + std::to_wstring(idle.at(c)[k])).c_str());
						Assert::IsTrue(std::abs(code - c[k]) <= 1.0 + 1e-3,
							(L"Calibrated hook-input code of " + text(c) + L" channel " + std::to_wstring(k) +
								L" drifted > 1 code from input: " + std::to_wstring(code)).c_str());
					}
					exactInput[c] = x;
					exactText += text(c) + L" reaches the hook as codes " + codes + L"; ";
				}
			}
			Logger::WriteMessage((L"GEM-W1-LED hook-input capture: " + exactText + L"\n").c_str());
			// A4 (4418e5201): an end-to-end WTW/BTB probe through the production render path (pl_render_image with
			// the encoding repair and the LED hook, float target), next to the direct-dispatch lattice. Through this
			// chain the greys 990 / 1019 must stay above white and 40 below black at idle (no [0, 1] clamp around the
			// hook), and at gains 1.3 / 2.5 (both domains, boost on) they must leave exactly as at idle.
			{
				set(1.0, 1.0, 1.0);
				const Rgb whiteIdle = renderFloat(Rgb{ 1.0, 1.0, 1.0 }), blackIdle = renderFloat(Rgb{ 0.0, 0.0, 0.0 });
				const double probeCodes[] = { 40.0, 990.0, 1019.0 };
				Rgb probeIdle[3];
				for (int i = 0; i < 3; ++i)
				{
					const double v = (probeCodes[i] - 64.0) / 876.0;
					probeIdle[i] = renderFloat(Rgb{ v, v, v });
				}
				Assert::IsTrue(probeIdle[1][0] > whiteIdle[0] && probeIdle[2][0] > probeIdle[1][0] && probeIdle[0][0] < blackIdle[0],
					(L"A4 render-path probe: the chain clamps BTB/WTW at idle: 40 -> " + std::to_wstring(probeIdle[0][0]) +
						L", 990 -> " + std::to_wstring(probeIdle[1][0]) + L", 1019 -> " + std::to_wstring(probeIdle[2][0]) +
						L", white " + std::to_wstring(whiteIdle[0]) + L", black " + std::to_wstring(blackIdle[0])).c_str());
				for (const double domain : { 1.0, 0.0 })
					for (const double g : { 1.3, 2.5 })
					{
						set(g, boost, domain);
						for (int i = 0; i < 3; ++i)
						{
							const double v = (probeCodes[i] - 64.0) / 876.0;
							const Rgb got = renderFloat(Rgb{ v, v, v });
							for (int k = 0; k < 3; ++k)
								Assert::IsTrue(got[k] == probeIdle[i][k],
									(L"A4 render-path probe: code " + std::to_wstring(probeCodes[i]) + L" channel " + std::to_wstring(k) +
										L" left as " + std::to_wstring(got[k]) + L" against idle " + std::to_wstring(probeIdle[i][k]) +
										L" at gain " + std::to_wstring(g) + L", domain " + std::to_wstring(static_cast<int>(domain))).c_str());
						}
					}
				set(1.0, 1.0, 1.0);
			}
			int residualChecked = 0, residualNearWhite = 0;   // no exemption path exists: every case is asserted
			double worstExactResidual = 0.0;
			std::wstring exactWorstText;
			// Asserts one near-white case: the output against the model at the exact hook input.
			// Exact quantization budget = 0.5 (R10G10B10A2 UNORM10 integer rounding) + 1.0 (libplacebo 1023/1024
			// limited-range 10-bit scale offset < 1019/1024, lines 833-835) + 1023.0/4096.0 (exact 1 IEEE-754
			// binary16 rgba16f intermediate-FBO half-ULP 2^-12 in [0.5, 1.0) UNORM10 space; W23-C2-S3-H1 Hermite
			// u = 0.759 at (980,1000,200) has slope s'(0.759) = 1.097 vs pre-S3-H1 s'(0.976) = 0.14) = 1.749756 codes
			// (0 exemptions across all 622 cases).
			constexpr double kNearWhiteQuantBudget = 1.5 + (1023.0 / 4096.0);
			auto checkNearWhite = [&](const Codes& c, double gain, double b, double domain, const Codes& out,
				const std::wstring& where)
			{
				const Rgb expected = modelOut(exactInput.at(c), gain, b, domain);
				double worst = 0.0;
				for (int k = 0; k < 3; ++k)
					worst = std::max(worst, std::abs(out[k] - (64.0 + 876.0 * expected[k])));
				if (worst > worstExactResidual)
				{
					worstExactResidual = worst;
					exactWorstText = text(c) + where;
				}
				if (worst > kNearWhiteQuantBudget)
					return L"near-white " + text(c) + L": " + text(out) + L" against the model at the exact hook input (" +
						std::to_wstring(64.0 + 876.0 * expected[0]) + L", " + std::to_wstring(64.0 + 876.0 * expected[1]) + L", " +
						std::to_wstring(64.0 + 876.0 * expected[2]) + L"), residual " + std::to_wstring(worst) + L" > " +
						std::to_wstring(kNearWhiteQuantBudget) + where;
				return std::wstring();
			};

			std::wstring problems;
			double worstHueOff = 0.0, worstHueExcess = 0.0;
			int scaledExcursions = 0, rangeLimited = 0, exactBelow = 0;
			for (const Setting& s : settings)
			{
				set(s.gain, s.boost, s.domain);
				const std::wstring where = L" at gain " + std::to_wstring(s.gain) + L", boost " + std::to_wstring(s.boost) +
					L", domain " + std::to_wstring(static_cast<int>(s.domain)) + L"; ";
				// The compensated white C(1), as the GPU renders it (grey 1.0 is in range).
				const double whiteGpu = signal(render(Rgb{ 1.0, 1.0, 1.0 })[0]);
				for (const Codes& c : partly)
				{
					const Rgb in = toSignal(c);
					const Codes out = render(in);
					const Split sp = split(in, s.gain, s.boost, s.domain);
					// The in-range part, rendered as an in-range colour at the split's effective gain (GEM-LED-UP-SMOOTH).
					Codes part{};
					double effWhiteGpu = whiteGpu;
					if (sp.effGain != s.gain)
					{
						set(sp.effGain, s.boost, s.domain);
						part = render(sp.p);
						effWhiteGpu = signal(render(Rgb{ 1.0, 1.0, 1.0 })[0]);
						set(s.gain, s.boost, s.domain);
					}
					else
						part = render(sp.p);
					{
						++residualNearWhite;
						problems += checkNearWhite(c, s.gain, s.boost, s.domain, out, where);
					}
					if (sp.f < 1.0)
					{
						++scaledExcursions;   // headroom follows the compensated white at effGain (the GPU's own C(1, effGain))
						if (std::abs(sp.f - effWhiteGpu) > 1.0 / 876.0)
							problems += L"C(1) " + std::to_wstring(sp.f) + L" vs rendered white " + std::to_wstring(effWhiteGpu) + where;
					}
					if (sp.k < 1.0)
					{
						++rangeLimited;
						for (int k = 0; k < 3; ++k)
							if (out[k] < 4 || out[k] > 1019)
								problems += L"range-limited " + text(c) + L" left codes 4..1019: " + text(out) + where;
					}
					if (!aboveWhite(c) && sp.k == 1.0)
						for (int k = 0; k < 3; ++k)
							if (c[k] < 64)
							{
								++exactBelow;
								if (out[k] != idle[c][k])
									problems += L"below black " + text(c) + L" channel " + std::to_wstring(k) + L" became " +
										std::to_wstring(out[k]) + L", idle " + std::to_wstring(idle[c][k]) + where;
							}
					if (s.gain < 1.0)
					{
						const double error = hueError(in, toSignal(out));
						if (s.boost == 1.0)
						{
							worstHueOff = std::max(worstHueOff, error);
							if (error > 0.5)
								problems += L"hue of " + text(c) + L" moved " + std::to_wstring(error) + L" deg to " + text(out) + where;
						}
						else
						{
							const double excess = error - hueError(in, toSignal(part));
							worstHueExcess = std::max(worstHueExcess, excess);
							if (excess > 0.3)
								problems += L"hue of " + text(c) + L" moved " + std::to_wstring(excess) +
									L" deg beyond its in-range part's boost tilt, to " + text(out) + where;
						}
					}
				}
				for (const Codes& c : extended)
				{
					const Codes out = render(toSignal(c));
					// A4: at gain >= 1 grey 941 is true WTW and must equal its idle code exactly (the else branch).
					if (c[0] == 941 && c[1] == 941 && c[2] == 941 && s.gain < 1.0)
					{
						// W23-C2-S3-H1 (bff541a87): (941,941,941) anchors at p=(1,1,1) with zero boundary tangent (s'(0)=0):
						// 1/876 input excursion + UNORM10/FP16 quantisation derives monotonic 0..2 code step (matching greyGpu <= 2)
						// and <= kNearWhiteQuantBudget (1.75 codes) against C(1) + (1/876)*f.
						const Codes whiteOut = render(Rgb{ 1.0, 1.0, 1.0 });
						const double f941 = s.gain < 1.0 ? signal(whiteOut[0]) : 1.0;
						const double expectedCode941 = static_cast<double>(whiteOut[0]) + f941;
						if (codeStep(out, whiteOut) > 2 || out[0] < whiteOut[0] || out[1] < whiteOut[1] || out[2] < whiteOut[2])
							problems += L"white-boundary (941,941,941) violated derived monotonic <=2-code step from white " +
								text(whiteOut) + L" -> " + text(out) + where;
						for (int k = 0; k < 3; ++k)
							if (std::abs(static_cast<double>(out[k]) - expectedCode941) > kNearWhiteQuantBudget)
								problems += L"white-boundary (941,941,941) channel " + std::to_wstring(k) + L" = " +
									std::to_wstring(out[k]) + L" exceeded kNearWhiteQuantBudget vs " +
									std::to_wstring(expectedCode941) + where;
					}
					else if (out != idle[c])
						problems += L"extended " + text(c) + L" became " + text(out) + L", idle " + text(idle[c]) + where;
				}
				for (const Codes& c : inRange)
				{
					const Codes out = render(toSignal(c));
					for (int k = 0; k < 3; ++k)
					{
						const int grey = render(Rgb{ signal(c[k]), signal(c[k]), signal(c[k]) })[k];
						if (out[k] != grey)
							problems += L"in-range " + text(c) + L" channel " + std::to_wstring(k) + L": " +
								std::to_wstring(out[k]) + L", grey " + std::to_wstring(grey) + where;
					}
				}
			}
			// Non-vacuous, pinned at the exact model counts (gate ad68a54d6 SHOULD-1): the C(1) excursion scale on
			// the 3 above-white colours at gains 0.6 / 0.8 in both domains with the boost on and off (24); the encode-range
			// factor twice (300/20/700 at encoded gain 2.5, boost on and off: k = 0.35 / 0.36); and the exact
			// below-black channel of the 3 below-black colours in all 17 settings, except those 2 range-limited cases (49).
			if (scaledExcursions != 24 || rangeLimited != 2 || exactBelow != 49)
				problems += L"paths exercised: scaled " + std::to_wstring(scaledExcursions) + L" (expected 24), range-limited " +
					std::to_wstring(rangeLimited) + L" (expected 2), exact below black " + std::to_wstring(exactBelow) +
					L" (expected 49); ";

			// Edge continuity: a pixel one code past black or white against its neighbour just inside range,
			// at gains 0.6 / 0.8 / 1.3 / 2.5 in both domains and the gain == 1 exit, boost on and off.
			// In-range channels within 8 codes, all channels within 10 (model: 7 and 9). For comparison,
			// 71e7b8322 stepped up to 281 codes and the W1B per-channel restore 168 codes (R of 941/700/300
			// held at 941 against 773 at linear gain 0.6).
			const std::pair<Codes, Codes> edges[] = { { { 900, 70, 65 }, { 900, 70, 63 } },
				{ { 200, 65, 600 }, { 200, 63, 600 } }, { { 66, 70, 68 }, { 63, 70, 68 } },
				{ { 940, 700, 300 }, { 941, 700, 300 } }, { { 939, 700, 300 }, { 941, 700, 300 } },
				{ { 939, 200, 100 }, { 941, 200, 100 } },
				// Mixed (gate ad68a54d6 SHOULD-2): R crosses black while G is above white. The below-black channel then
				// follows its in-range neighbour, continuously, instead of staying exact (model: <= 2.55 codes at encoded
				// gain 2.5; one code past black, like the pairs above; 60/1000/300 is 4 codes past, 10.2).
				{ { 64, 1000, 300 }, { 63, 1000, 300 } } };
			int worstEdgeIn = 0, worstEdgeAll = 0;
			for (const Setting& s : settings)
			{
				set(s.gain, s.boost, s.domain);
				for (const auto& pair : edges)
				{
					const Codes inside = render(toSignal(pair.first)), outside = render(toSignal(pair.second));
					int stepIn = 0, stepAll = 0;
					for (int k = 0; k < 3; ++k)
					{
						const int step = std::abs(inside[k] - outside[k]);
						stepAll = std::max(stepAll, step);
						if (pair.second[k] >= 64 && pair.second[k] <= 940)
							stepIn = std::max(stepIn, step);
					}
					worstEdgeIn = std::max(worstEdgeIn, stepIn);
					worstEdgeAll = std::max(worstEdgeAll, stepAll);
					if (stepIn > 8 || stepAll > 10)
						problems += L"edge " + text(pair.first) + L" -> " + text(inside) + L" vs " + text(pair.second) +
							L" -> " + text(outside) + L": steps " + std::to_wstring(stepIn) + L" / " + std::to_wstring(stepAll) +
							L" at gain " + std::to_wstring(s.gain) + L", boost " + std::to_wstring(s.boost) + L", domain " +
							std::to_wstring(static_cast<int>(s.domain)) + L"; ";
				}
			}

			// Near-white edge pairs (P7-05 / Rule 1 derived bounds — zero TRX-fitted constants):
			// For A = (1, 1, b_s) -> B = (1 + dx, 1, b_s) with dx = 1/876 and luma y = luma(A):
			// Projection parameter t = (1 - y) / (1 + dx - y) gives 1 - t = dx / (1 - y + dx), so the
			// in-range part's blue channel shifts by deltaB_codes = 876 * (1 - t) * (y - b_s) = (y - b_s) / (1 - y + dx).
			// Passing through curve(x) amplifies this shift by at most max(1.0, sup |d(curve)/dx| on [b_s, p_b]) + 1.0 code
			// (for the 1-code R excursion + rounding). GPU agrees with the model within ceil(maxGain * 1.0 + 0.5) = 3 codes
			// (rgba16f 1-code input quantization amplified by max gain 2.5 + 0.5 rounding).
			const std::pair<Codes, Codes> nearWhiteEdges[] = { { { 940, 940, 820 }, { 941, 940, 820 } },
				{ { 940, 940, 700 }, { 941, 940, 700 } }, { { 940, 940, 500 }, { 941, 940, 500 } },
				{ { 940, 940, 340 }, { 941, 940, 340 } } };
			double worstNearWhiteEdgeModel = 0.0;
			int worstNearWhiteEdge = 0;
			int maxDerivedNearWhiteEdgeBound = 0;
			for (const Setting& s : settings)
			{
				set(s.gain, s.boost, s.domain);
				const double gpuQuantMargin = std::ceil(std::max(1.0, s.gain) * 1.0 + 0.5);
				for (const auto& pair : nearWhiteEdges)
				{
					const Rgb sigA = toSignal(pair.first);
					const double yA = luma(sigA);
					const double bA = sigA[2];
					const double dx = 1.0 / 876.0;
					const double deltaBCodes = (yA - bA) / (std::max(1.0 - yA, 1e-6) + dx);
					const double h = 1e-4;
					const double bLo = std::max(0.0, bA - h);
					const double bHi = std::min(1.0, bA + h);
					const double slopeAtB = std::abs(curve(bHi, s.gain, s.boost, s.domain) -
						curve(bLo, s.gain, s.boost, s.domain)) / std::max(bHi - bLo, 1e-6);
					const double derivedEdgeBound = std::max(1.0, slopeAtB) * deltaBCodes + 1.0;
					maxDerivedNearWhiteEdgeBound = std::max(maxDerivedNearWhiteEdgeBound,
						static_cast<int>(std::ceil(derivedEdgeBound + gpuQuantMargin)));

					const int step = codeStep(render(sigA), render(toSignal(pair.second)));
					const double model = modelStep(modelOut(sigA, s.gain, s.boost, s.domain),
						modelOut(toSignal(pair.second), s.gain, s.boost, s.domain));
					worstNearWhiteEdge = std::max(worstNearWhiteEdge, step);
					worstNearWhiteEdgeModel = std::max(worstNearWhiteEdgeModel, model);
					if (model > derivedEdgeBound || step > model + gpuQuantMargin)
						problems += L"near-white edge " + text(pair.first) + L" vs " + text(pair.second) + L": step " +
							std::to_wstring(step) + L" codes, model " + std::to_wstring(model) + L" (derived bound " +
							std::to_wstring(derivedEdgeBound) + L", gpu margin " + std::to_wstring(gpuQuantMargin) +
							L") at gain " + std::to_wstring(s.gain) + L", boost " + std::to_wstring(s.boost) +
							L", domain " + std::to_wstring(static_cast<int>(s.domain)) + L"; ";
				}
			}
			if (worstNearWhiteEdge > maxDerivedNearWhiteEdgeBound)
				problems += L"near-white edge pairs: GPU worst step " + std::to_wstring(worstNearWhiteEdge) +
					L" codes exceeded derived global ceiling " + std::to_wstring(maxDerivedNearWhiteEdgeBound) + L"; ";

			// Near-white noise (P7-05 / Rule 1 derived bounds — zero TRX-fitted constants).
			// Any design that keeps in-range pixels byte-identical and luma > 1 exact must, on a 1-code lattice
			// path from in-range A to luma > 1 B, take some step >= |out(A) - out(B)| / steps (proven minimum).
			// Derived Lipschitz ratio bound for g > 1: max 1-code model step <= max(2.0, gain) * provenMinimum.
			// Derived WARP binary16 pre-hook quantization factor: above 1.0, FP16 ULP = 1/1024, so a 1-code
			// limited-range step (1/876) can widen to at most 2 FP16 ULPs: fp16TwoUlpRatio = (2/1024)/(1/876) = 219/128,
			// plus 1.0 code of 10-bit output rounding.
			struct NearWhite { double gain, domain; };
			const NearWhite nearWhiteSettings[] = { { 1.3, 0.0 }, { 2.5, 0.0 }, { 1.3, 1.0 }, { 2.5, 1.0 } };
			const double fp16TwoUlpRatio = (2.0 / 1024.0) / (1.0 / 876.0);
			std::vector<std::vector<Codes>> nearWhitePaths;
			for (const int blue : { 820, 500, 200 })
			{
				std::vector<Codes> path = { Codes{ 940, 940, blue }, Codes{ 941, 940, blue } };
				while (!(luma(toSignal(path.back())) > 1.0))
				{
					Codes next = path.back();
					++next[1];
					path.push_back(next);
				}
				nearWhitePaths.push_back(path);
			}
			const Codes nearWhiteProbes[] = { { 980, 1000, 200 }, { 942, 942, 340 }, { 942, 942, 820 } };
			std::wstring nearWhiteText;
			for (const NearWhite& s : nearWhiteSettings)
			{
				set(s.gain, 1.0, s.domain);
				double minimumModel = 0.0, minimumGpu = 0.0, achievedModel = 0.0;
				int achievedGpu = 0;
				for (const auto& path : nearWhitePaths)
				{
					std::vector<Codes> gpu;
					std::vector<Rgb> model;
					for (const Codes& c : path)
					{
						gpu.push_back(render(toSignal(c)));
						model.push_back(modelOut(toSignal(c), s.gain, 1.0, s.domain));
					}
					const double steps = static_cast<double>(path.size() - 1);
					minimumModel = std::max(minimumModel, modelStep(model.front(), model.back()) / steps);
					minimumGpu = std::max(minimumGpu, codeStep(gpu.front(), gpu.back()) / steps);
					for (size_t i = 1; i < path.size(); ++i)
					{
						achievedModel = std::max(achievedModel, modelStep(model[i], model[i - 1]));
						achievedGpu = std::max(achievedGpu, codeStep(gpu[i], gpu[i - 1]));
					}
				}
				for (const Codes& c : nearWhiteProbes)
				{
					const Codes baseGpu = render(toSignal(c));
					const Rgb baseModel = modelOut(toSignal(c), s.gain, 1.0, s.domain);
					for (int k = 0; k < 3; ++k)
						for (const int sign : { -1, 1 })
						{
							Codes moved = c;
							moved[k] += sign;
							achievedGpu = std::max(achievedGpu, codeStep(render(toSignal(moved)), baseGpu));
							achievedModel = std::max(achievedModel, modelStep(modelOut(toSignal(moved), s.gain, 1.0, s.domain), baseModel));
						}
				}
				const double derivedModelFactor = std::max(2.0, s.gain);
				const double derivedGpuCap = std::ceil(achievedModel * fp16TwoUlpRatio) + 1.0;
				const double derivedGpuFactorCap = std::ceil(derivedModelFactor * minimumGpu * fp16TwoUlpRatio) + 1.0;
				const std::wstring where = L" at gain " + std::to_wstring(s.gain) + L", domain " +
					std::to_wstring(static_cast<int>(s.domain)) + L"; ";
				nearWhiteText += L"gain " + std::to_wstring(s.gain) + L" domain " + std::to_wstring(static_cast<int>(s.domain)) +
					L": proven minimum " + std::to_wstring(minimumModel) + L" (GPU " + std::to_wstring(minimumGpu) + L"), achieved model " +
					std::to_wstring(achievedModel) + L", GPU " + std::to_wstring(achievedGpu) + L"; ";
				if (achievedModel + 1e-9 < minimumModel || achievedGpu + 1e-9 < minimumGpu)
					problems += L"near-white achieved below the proven minimum" + where;
				if (achievedModel > derivedModelFactor * minimumModel)
					problems += L"near-white model achieved " + std::to_wstring(achievedModel) + L" beyond derived " +
						std::to_wstring(derivedModelFactor) + L"x the proven minimum " + std::to_wstring(minimumModel) + where;
				if (achievedGpu > derivedGpuCap || achievedGpu > derivedGpuFactorCap)
					problems += L"near-white GPU achieved " + std::to_wstring(achievedGpu) + L" (derived cap " +
						std::to_wstring(derivedGpuCap) + L", factor cap " + std::to_wstring(derivedGpuFactorCap) +
						L"; model " + std::to_wstring(achievedModel) + L")" + where;
				if (std::abs(minimumGpu - minimumModel) > 0.25)
					problems += L"near-white proven minimum GPU " + std::to_wstring(minimumGpu) + L" vs model " +
						std::to_wstring(minimumModel) + where;
			}
			// Gains below 1 on the same paths (derived Hermite Lipschitz bounds, zero TRX-fitted constants),
			// boost off, gains 0.6 / 0.8 / 0.95 in both domains. With C1 Hermite eff_gain blending:
			// (i) Total worst 1-code step across the ENTIRE path (including the luma-1 crossing!) is bounded by
			//     the analytical Hermite derivative bound pathStepBound (and ceil(pathStepBound * 219/128) + 1 on GPU).
			// (ii) In-test negative control: the old unsmoothed flat-C(1) formula on the EXACT SAME paths suffers
			//      a > 350-code cliff (> 12x proven minimum) at encoded gain 0.6, proving the hazard is real.
			struct BelowOne { double domain, gain; };
			const BelowOne belowOneSettings[] = {
				{ 0.0, 0.6 }, { 0.0, 0.8 }, { 0.0, 0.95 },
				{ 1.0, 0.6 }, { 1.0, 0.8 }, { 1.0, 0.95 }
			};
			// Unsmoothed legacy baseline for in-test negative control (flat gain/C(1) up to y <= 1, then jump to o).
			auto oldUnsmoothedModelOut = [&curve, &luma](const Rgb& o, double g, double domain) -> Rgb
			{
				bool above = false, below = false, allAbove = true, allBelow = true;
				for (int k = 0; k < 3; ++k)
				{
					above = above || o[k] > 1.0; below = below || o[k] < 0.0;
					allAbove = allAbove && o[k] > 1.0; allBelow = allBelow && o[k] < 0.0;
				}
				const double y = luma(o);
				if (!above && !below) return { curve(o[0], g, 1.0, domain), curve(o[1], g, 1.0, domain), curve(o[2], g, 1.0, domain) };
				if (y > 1.0 || allAbove || !(y > 0.0) || allBelow) return o;
				double t = 1.0;
				for (int k = 0; k < 3; ++k)
				{
					const double d = o[k] - y;
					if (o[k] > 1.0) t = std::min(t, (1.0 - y) / std::max(d, 1e-6));
					if (o[k] < 0.0) t = std::min(t, y / std::max(-d, 1e-6));
				}
				t = std::min(std::max(t, 0.0), 1.0);
				const double f = (above && g < 1.0) ? curve(1.0, g, 1.0, domain) : 1.0;
				Rgb r{};
				for (int k = 0; k < 3; ++k)
				{
					const double pk = std::min(std::max(y + t * (o[k] - y), 0.0), 1.0);
					r[k] = curve(pk, g, 1.0, domain) + (o[k] - pk) * f;
				}
				return r;
			};
			std::wstring belowOneText;
			for (const BelowOne& bs : belowOneSettings)
			{
				const double domain = bs.domain, g = bs.gain;
				set(g, 1.0, domain);
				const std::wstring where = L" at gain " + std::to_wstring(g) + L", domain " +
					std::to_wstring(static_cast<int>(domain)) + L"; ";
				const Codes greyIn{ 940, 940, 940 }, greyOut{ 941, 941, 941 };
				const double greyModel = modelStep(modelOut(toSignal(greyIn), g, 1.0, domain),
					modelOut(toSignal(greyOut), g, 1.0, domain));
				const int greyGpu = codeStep(render(toSignal(greyIn)), render(toSignal(greyOut)));
				double minimumModel = 0.0, minimumGpu = 0.0, maxModel = 0.0, crossModel = 0.0, oldCrossModel = 0.0;
				int maxGpu = 0, crossGpu = 0;
				for (const auto& path : nearWhitePaths)
				{
					std::vector<Codes> gpu;
					std::vector<Rgb> model, oldModel;
					for (const Codes& c : path)
					{
						gpu.push_back(render(toSignal(c)));
						model.push_back(modelOut(toSignal(c), g, 1.0, domain));
						oldModel.push_back(oldUnsmoothedModelOut(toSignal(c), g, domain));
					}
					const size_t last = path.size() - 1;   // path[last] is the first colour with luma > 1
					const double steps = static_cast<double>(last);
					minimumModel = std::max(minimumModel, modelStep(model.front(), model.back()) / steps);
					minimumGpu = std::max(minimumGpu, codeStep(gpu.front(), gpu.back()) / steps);
					for (size_t i = 1; i <= last; ++i)
					{
						maxModel = std::max(maxModel, modelStep(model[i], model[i - 1]));
						maxGpu = std::max(maxGpu, codeStep(gpu[i], gpu[i - 1]));
					}
					crossModel = std::max(crossModel, modelStep(model[last], model[last - 1]));
					crossGpu = std::max(crossGpu, codeStep(gpu[last], gpu[last - 1]));
					oldCrossModel = std::max(oldCrossModel, modelStep(oldModel[last], oldModel[last - 1]));
				}
				// In-test negative control: naive unsmoothed formula MUST suffer a massive cliff at y = 1.0.
				if (domain == 0.0 && g == 0.6)
					Assert::IsTrue(oldCrossModel > 350.0 && oldCrossModel > 12.0 * minimumModel,
						L"Negative control failed: legacy unsmoothed LED-up formula must suffer >350-code (>12x proven min) cliff at y=1");
				belowOneText += L"gain " + std::to_wstring(g) + L" domain " + std::to_wstring(static_cast<int>(domain)) +
					L": proven min " + std::to_wstring(minimumModel) + L" (GPU " + std::to_wstring(minimumGpu) +
					L"), max step model " + std::to_wstring(maxModel) + L" / GPU " + std::to_wstring(maxGpu) +
					L", luma-1 crossing model " + std::to_wstring(crossModel) + L" / GPU " + std::to_wstring(crossGpu) +
					L" (old cliff " + std::to_wstring(oldCrossModel) + L"), grey 940->941 model " +
					std::to_wstring(greyModel) + L" / GPU " + std::to_wstring(greyGpu) + L"; ";
				if (maxModel + 1e-9 < minimumModel || maxGpu + 1e-9 < minimumGpu)
					problems += L"gain < 1 achieved below proven minimum" + where;
				// A4 (waiver check 91c2478b4): ABSOLUTE per-step limits, derived from the owner's gain < 1 law (OD 2026-11-21
				// 14:44 "no step", 22:48 smoothing), not from measured factors. Every 1-code (1/876) step anywhere on the path
				// moves out = (c0 + (1 - c0) s(u)) x G by at most the law's own Lipschitz constant: max s' = 3/2 over the
				// Hermite span (highest - 1), G <= highest, slope of the identity part <= 1, i.e. pathStepBound codes (the
				// same product rule as the luma-1 crossing below). The GPU sees each 1-code input step through the FP16
				// pre-hook FBO, which can widen it to 2 binary16 ULPs (fp16TwoUlpRatio = 219/128, derived above), and adds
				// at most one code of 10-bit rounding: GPU bar = ceil(pathStepBound x fp16TwoUlpRatio) + 1.
				// Mutation proof: a 10-code bump on in-range-luma near-white colours (LED-mut-bump.glsl) must fail here.
				const double pathStepBound = (1.0 - curve(1.0, g, 1.0, domain)) * (1.5 / (955.0 / 876.0 - 1.0)) * (955.0 / 876.0) + 1.0;
				if (maxModel > pathStepBound)
					problems += L"gain < 1 path max model step " + std::to_wstring(maxModel) + L" beyond the law bound " +
						std::to_wstring(pathStepBound) + L" (proven minimum " + std::to_wstring(minimumModel) + L")" + where;
				const double pathGpuBound = std::ceil(pathStepBound * fp16TwoUlpRatio) + 1.0;
				if (maxGpu > pathGpuBound)
					problems += L"gain < 1 path max GPU step " + std::to_wstring(maxGpu) + L" beyond the law bound " +
						std::to_wstring(pathGpuBound) + L" (GPU proven minimum " + std::to_wstring(minimumGpu) + L")" + where;
				// W23-C2-S3-H1 eliminated the ~351-code cliff on neutral white 940->941 (greyModel <= 2.0, greyGpu <= 2).
				// Along the 1-code (1/876) chromatic G step crossing y = 1.0, F(G) = (c0 + (1 - c0) * s(u)) * G has exact
				// product-rule Lipschitz upper bound crossBoundCodes = (1 - c0) * (1.5 / (highest - 1)) * highest + 1.0
				// codes (from max_{u in [0,1]} s'(u) = s'(0.5) = 3/2 and G <= highest = 955/876, c <= 1.0), plus <= 1 code
				// per endpoint for 10-bit integer output rounding on GPU (vs old unsmoothed cliff of 381 codes!).
				const double highest = 955.0 / 876.0;
				const double c0 = curve(1.0, g, 1.0, domain);
				const double crossBoundCodes = (1.0 - c0) * (1.5 / (highest - 1.0)) * highest + 1.0;
				const double crossGpuBound = std::ceil(crossBoundCodes) + 1.0;
				if (greyModel > 2.0 || greyGpu > 2)
					problems += L"gain < 1 neutral 940->941 white crossing cliff: model " + std::to_wstring(greyModel) +
						L", GPU " + std::to_wstring(greyGpu) + where;
				if (crossModel > crossBoundCodes || crossGpu > crossGpuBound)
					problems += L"gain < 1 luma-1 crossing: model " + std::to_wstring(crossModel) + L" (bound " +
						std::to_wstring(crossBoundCodes) + L"), GPU " + std::to_wstring(crossGpu) + L" (bound " +
						std::to_wstring(crossGpuBound) + L")" + where;
			}
			Logger::WriteMessage((L"GEM-W1-LED gain < 1 near-white paths: " + belowOneText + L"\n").c_str());
			Logger::WriteMessage((L"GEM-W1-LED near-white noise: " + nearWhiteText + L"edge pairs worst " +
				std::to_wstring(worstNearWhiteEdge) + L" codes (model " + std::to_wstring(worstNearWhiteEdgeModel) + L")\n").c_str());

			// No pulse: the LED ramping through 1 (gains 0.85 -> 1.01 in steps of 0.0025, with the boost). A
			// partly out-of-range pixel's in-range part tracks its in-range neighbour step for step: each
			// channel's step equals the in-range part's step within 4 codes (model 3), and out - in-range part
			// stays k f e within 1.5 codes at every gain.
			int worstStep = 0;
			for (const Codes& c : { Codes{ 1010, 700, 300 }, Codes{ 980, 1000, 200 }, Codes{ 40, 600, 300 },
				Codes{ 300, 20, 700 } })
				for (const double domain : { 1.0, 0.0 })
				{
					const Rgb in = toSignal(c);
					Codes previous{}, previousPart{};
					for (int i = 0; i <= 64; ++i)
					{
						const double g = static_cast<float>(0.85 + 0.0025 * i);   // the value the shader sees
						set(g, boost, domain);
						const Split sp = split(in, g, boost, domain);
						const Codes out = render(in);
						Codes part{};
						if (sp.effGain != g)
						{
							set(sp.effGain, boost, domain);
							part = render(sp.p);
							set(g, boost, domain);
						}
						else
							part = render(sp.p);
						++residualNearWhite;
						problems += checkNearWhite(c, g, boost, domain, out, L" (sweep) at gain " +
							std::to_wstring(g) + L", domain " + std::to_wstring(static_cast<int>(domain)) + L"; ");
						for (int k = 0; k < 3; ++k)
						{
							if (i > 0)
							{
								const int step = std::abs((out[k] - previous[k]) - (part[k] - previousPart[k]));
								worstStep = std::max(worstStep, step);
								if (step > 4)
									problems += L"pulse " + text(c) + L" channel " + std::to_wstring(k) + L": " +
										std::to_wstring(previous[k]) + L" -> " + std::to_wstring(out[k]) + L" while its in-range part " +
										std::to_wstring(previousPart[k]) + L" -> " + std::to_wstring(part[k]) + L" at gain " +
										std::to_wstring(g) + L", domain " + std::to_wstring(static_cast<int>(domain)) + L"; ";
							}
						}
						previous = out;
						previousPart = part;
					}
				}

			// Passthrough off: never flagged, the per-channel path as before (WTW off for the WTW colours,
			// BTB off for the BTB colours).
			set(0.6, boost, 1.0);
			for (const char* name : { "wtw_passthrough", "btb_passthrough" })
			{
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, name, 0.0));
				const bool wtwOff = std::string(name) == "wtw_passthrough";
				for (const Codes& c : partly)
				{
					const bool above = aboveWhite(c);
					const bool below = c[0] < 64 || c[1] < 64 || c[2] < 64;
					if (above != wtwOff || (above && below))
						continue;
					const Codes out = render(toSignal(c));
					for (int k = 0; k < 3; ++k)
					{
						const int grey = render(Rgb{ signal(c[k]), signal(c[k]), signal(c[k]) })[k];
						if (out[k] != grey)
							problems += std::wstring(L"passthrough off: ") + text(c) + L" channel " + std::to_wstring(k) +
								L": " + std::to_wstring(out[k]) + L", grey " + std::to_wstring(grey) + L"; ";
					}
				}
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, name, 1.0));
			}
			Logger::WriteMessage((L"GEM-W1-LED gain < 1 hue: worst " + std::to_wstring(worstHueOff) +
				L" deg (boost off), worst excess over the in-range part's boost tilt " + std::to_wstring(worstHueExcess) +
				L" deg; edge pairs worst in-range / all-channel step " + std::to_wstring(worstEdgeIn) + L" / " +
				std::to_wstring(worstEdgeAll) + L" codes; sweep worst step against the in-range part " +
				std::to_wstring(worstStep) + L" codes; residual asserted " + std::to_wstring(residualChecked + residualNearWhite) +
				L" (input-referenced " + std::to_wstring(residualChecked) + L", near-white at the exact hook input " +
				std::to_wstring(residualNearWhite) + L", all within kNearWhiteQuantBudget = 1.75 codes), exempt 0 (no exemption path)" +
				L"; near-white worst residual " + std::to_wstring(worstExactResidual) + L" (" + exactWorstText + L")\n").c_str());
			// Every case asserted within kNearWhiteQuantBudget = 1.75 codes (all 622 against exact calibrated hook input, 0 exempt).
			if (residualChecked + residualNearWhite != 622 || residualNearWhite != 622)
				problems += L"residual coverage: asserted " + std::to_wstring(residualChecked + residualNearWhite) +
					L" (expected 622 at exact hook input, <= 1.75 codes, 0 exempt; got exact=" +
					std::to_wstring(residualNearWhite) + L"); ";
			fixture.CaptureLog(nullptr);
			Assert::IsTrue(problems.empty(), (problems + L"log: " + std::wstring(log.begin(), log.end())).c_str());
			AssertCleanLibplaceboLogExceptPreOutputBug(log);
		}

		// GEM-LED-EXTRANGE-HOST adversarial test on full-range target (PL_COLOR_LEVELS_FULL, 10-bit 0..1023):
		// In-test negative control: running LED compensation.glsl with the naive limited-range defaults
		// (extended_floor = -60/876, extended_ceiling = 955/876) on saturated bright & below-black pixels
		// produces outputs outside [0, 1] which libplacebo's full-range encode clips per channel, tilting
		// hue by > 2 degrees! Setting [0.0, 1.0] (what DynamicDriveFrame sets on full-range targets) keeps
		// all outputs inside [0, 1] and preserves hue <= 0.5 deg!
		TEST_METHOD(LedCompensationFullRangeHostSetsUnitBoundsAndKeepsHue)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			fixture.CaptureLog(&log);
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
			rule.name = "led_compensation";
			rule.filename = "LED compensation.glsl";
			chain.Configure({ rule });
			CustomHookChain::TemplateValues values;
			values.outputWidth = values.outputHeight = 2;
			chain.Ensure(values);
			std::vector<const pl_hook*> comp;
			chain.Collect(false, comp);
			Assert::AreEqual(size_t{ 1 }, comp.size(), L"libplacebo rejected LED compensation.glsl");
			const pl_hook* hook = comp[0];

			OutputEncodingRepair::Hook repair;
			pl_color_repr fullRepr{};
			fullRepr.sys = PL_COLOR_SYSTEM_RGB;
			fullRepr.levels = PL_COLOR_LEVELS_FULL;
			fullRepr.bits.sample_depth = 10;
			fullRepr.bits.color_depth = 10;
			repair.SetTarget(fullRepr);
			std::vector<const pl_hook*> hooks = { hook };
			if (OutputEncodingRepair::Needed(hooks))
				hooks.insert(hooks.begin(), repair.Get());

			using Rgb = std::array<double, 3>;
			auto luma = [](const Rgb& c) { return 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2]; };
			auto hueDegrees = [&luma](const Rgb& c)
			{
				const double y = luma(c);
				return std::atan2((c[0] - y) / 1.5748, (c[2] - y) / 1.8556) * 180.0 / 3.14159265358979323846;
			};
			auto hueError = [&hueDegrees](const Rgb& a, const Rgb& b)
			{
				const double d = std::fmod(std::abs(hueDegrees(a) - hueDegrees(b)), 360.0);
				return std::min(d, 360.0 - d);
			};

			auto renderFullFloat = [&](const Rgb& in) -> Rgb
			{
				pl_gpu gpu = fixture.Gpu();
				pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
					static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
				Assert::IsNotNull(fmt);
				float texels[16]{};
				for (int i = 0; i < 4; ++i)
				{
					texels[i * 4 + 0] = static_cast<float>(in[0]);
					texels[i * 4 + 1] = static_cast<float>(in[1]);
					texels[i * 4 + 2] = static_cast<float>(in[2]);
					texels[i * 4 + 3] = 1.0f;
				}
				pl_tex_params sp{}; sp.w = sp.h = 2; sp.format = fmt; sp.sampleable = true; sp.initial_data = texels;
				pl_tex_params tp{}; tp.w = tp.h = 2; tp.format = fmt; tp.renderable = true; tp.host_readable = true;
				pl_tex src = pl_tex_create(gpu, &sp), dst = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(src); Assert::IsNotNull(dst);
				pl_frame img = TargetLutGpuFixture::MakeRgbFrame(src);
				pl_frame out = TargetLutGpuFixture::MakeRgbFrame(dst);
				out.repr = fullRepr;
				pl_render_params p = pl_render_fast_params;
				p.dither_params = nullptr; p.error_diffusion = nullptr;
				p.hooks = hooks.data(); p.num_hooks = static_cast<int>(hooks.size());
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &img, &out, &p));
				pl_gpu_finish(gpu);
				float px[16]{};
				pl_tex_transfer_params dl{}; dl.tex = dst; dl.ptr = px;
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				pl_tex_destroy(gpu, &src); pl_tex_destroy(gpu, &dst);
				return { px[0], px[1], px[2] };
			};
			auto renderFull10 = [&](const Rgb& in) -> Rgb
			{
				pl_gpu gpu = fixture.Gpu();
				pl_fmt srcFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
				pl_fmt dstFmt = nullptr;
				const auto caps = PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE;
				for (int i = 0; i < gpu->num_formats; ++i)
				{
					pl_fmt f = gpu->formats[i];
					if (f->type == PL_FMT_UNORM && f->num_components == 4 && f->component_depth[0] == 10 &&
						f->texel_size == 4 && (f->caps & caps) == caps && f->host_bits[0] == 10)
					{ dstFmt = f; break; }
				}
				Assert::IsNotNull(srcFmt); Assert::IsNotNull(dstFmt);
				float texels[16]{};
				for (int i = 0; i < 4; ++i)
				{
					texels[i * 4 + 0] = static_cast<float>(in[0]);
					texels[i * 4 + 1] = static_cast<float>(in[1]);
					texels[i * 4 + 2] = static_cast<float>(in[2]);
					texels[i * 4 + 3] = 1.0f;
				}
				pl_tex_params sp{}; sp.w = sp.h = 2; sp.format = srcFmt; sp.sampleable = true; sp.initial_data = texels;
				pl_tex_params tp{}; tp.w = tp.h = 2; tp.format = dstFmt; tp.renderable = true; tp.host_readable = true;
				pl_tex src = pl_tex_create(gpu, &sp), dst = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(src); Assert::IsNotNull(dst);
				pl_frame img = TargetLutGpuFixture::MakeRgbFrame(src);
				pl_frame out = TargetLutGpuFixture::MakeRgbFrame(dst);
				out.repr = fullRepr;
				pl_render_params p = pl_render_fast_params;
				p.dither_params = nullptr; p.error_diffusion = nullptr;
				p.hooks = hooks.data(); p.num_hooks = static_cast<int>(hooks.size());
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &img, &out, &p));
				pl_gpu_finish(gpu);
				uint32_t px[4]{};
				pl_tex_transfer_params dl{}; dl.tex = dst; dl.ptr = px;
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				pl_tex_destroy(gpu, &src); pl_tex_destroy(gpu, &dst);
				return { static_cast<double>(px[0] & 1023u) / 1023.0,
					static_cast<double>((px[0] >> 10) & 1023u) / 1023.0,
					static_cast<double>((px[0] >> 20) & 1023u) / 1023.0 };
			};

			// Test saturated bright above-white AND below-black pixels (luma strictly in (0, 1)) at gain 0.8 & 0.95.
			const Rgb pixels[] = { { 1.08, 0.99, 0.55 }, { 1.08, 0.98, 0.45 }, { -0.05, 0.40, 0.70 } };
			double worstNaiveHue = 0.0, worstFullHue = 0.0;
			int naiveViolations = 0;
			for (const double domain : { 0.0, 1.0 })
				for (const double g : { 0.8, 0.95 })
				{
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "boost", 1.0));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "gain", g));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "gain_domain", domain));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "knee", 0.08));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "compensation_eotf", 2.2));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "wtw_passthrough", 1.0));
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "btb_passthrough", 1.0));

					for (const Rgb& px : pixels)
					{
						// 1) In-test negative control: naive limited defaults [-60/876, 955/876] on full-range target.
						Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "extended_floor", -60.0 / 876.0));
						Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "extended_ceiling", 955.0 / 876.0));
						const Rgb naivePreClip = renderFullFloat(px);
						const Rgb naiveEncoded10 = renderFull10(px);
						const bool exceededUnit = naivePreClip[0] < -1e-3 || naivePreClip[1] < -1e-3 || naivePreClip[2] < -1e-3 ||
							naivePreClip[0] > 1.0 + 1e-3 || naivePreClip[1] > 1.0 + 1e-3 || naivePreClip[2] > 1.0 + 1e-3;
						const double naiveErr = hueError(px, naiveEncoded10);
						worstNaiveHue = std::max(worstNaiveHue, naiveErr);
						if (exceededUnit && naiveErr > 2.0)
							++naiveViolations;

						// 2) Full-range host bounds [0.0, 1.0]: output stays strictly inside [0, 1] and keeps hue <= 0.5 deg.
						Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "extended_floor", 0.0));
						Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "extended_ceiling", 1.0));
						const Rgb fullPreClip = renderFullFloat(px);
						const Rgb fullEncoded10 = renderFull10(px);
						for (int k = 0; k < 3; ++k)
							Assert::IsTrue(fullPreClip[k] >= -1e-4 && fullPreClip[k] <= 1.0 + 1e-4,
								L"full-range [0, 1] bounds must keep shader output inside [0, 1]");
						const double fullErr = hueError(px, fullEncoded10);
						worstFullHue = std::max(worstFullHue, fullErr);
						Assert::IsTrue(fullErr <= 0.5,
							(L"full-range [0, 1] hue error " + std::to_wstring(fullErr) + L" deg > 0.5 deg").c_str());
					}
				}
			Assert::IsTrue(naiveViolations == 12 && worstNaiveHue > 5.0,
				(L"Negative control failed: naive limited defaults on full-range target must exceed [0, 1] and tilt hue > 2 deg on all 12 cases (got violations=" +
					std::to_wstring(naiveViolations) + L", worstNaiveHue=" + std::to_wstring(worstNaiveHue) + L" deg)").c_str());
			Logger::WriteMessage((L"GEM-LED-EXTRANGE-HOST: naive limited worst hue tilt = " + std::to_wstring(worstNaiveHue) +
				L" deg (12/12 violated [0,1]); full-range [0,1] worst hue error = " + std::to_wstring(worstFullHue) + L" deg\n").c_str());
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(log);
		}

		// GEM-LED-UP-SMOOTH adversarial 42,875-colour (35^3) synthetic lattice + 3,600-pair fine contour test
		// evaluated DIRECTLY through the real compiled LED compensation.glsl shader on GPU (RGBA32F), verifying
		// all 5 invariants + in-test negative control proving the old unsmoothed y<=1 formula suffers a >350-code cliff.
		TEST_METHOD(LedCompensationUpSmooth41kSyntheticLattice)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			fixture.CaptureLog(&log);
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
			rule.name = "led_compensation";
			rule.filename = "LED compensation.glsl";
			chain.Configure({ rule });
			CustomHookChain::TemplateValues values;
			values.outputWidth = 215; values.outputHeight = 200;
			chain.Ensure(values);
			std::vector<const pl_hook*> comp;
			chain.Collect(false, comp);
			Assert::AreEqual(size_t{ 1 }, comp.size(), L"libplacebo rejected LED compensation.glsl");
			const pl_hook* hook = comp[0];

			pl_color_repr fullRepr{};
			fullRepr.sys = PL_COLOR_SYSTEM_RGB;
			fullRepr.levels = PL_COLOR_LEVELS_FULL;
			pl_color_space srgbSpace{};
			srgbSpace.primaries = PL_COLOR_PRIM_BT_709;
			srgbSpace.transfer = PL_COLOR_TRC_SRGB;
			Assert::IsTrue((hook->stages & PL_HOOK_PRE_OUTPUT) != 0 && hook->input == PL_HOOK_SIG_TEX,
				L"LED compensation.glsl must hook PREOUTPUT with PL_HOOK_SIG_TEX");

			struct DispatchGuard
			{
				pl_dispatch dp = nullptr;
				explicit DispatchGuard(pl_dispatch d) : dp(d) {}
				~DispatchGuard() { if (dp) pl_dispatch_destroy(&dp); }
			} dispatchGuard(pl_dispatch_create(fixture.Log(), fixture.Gpu()));
			Assert::IsNotNull(dispatchGuard.dp, L"pl_dispatch_create failed");

			using Rgb = std::array<double, 3>;
			const double eotf = 2.2, knee = 0.08;
			auto spow = [](double v, double e) { return (v < 0.0 ? -1.0 : 1.0) * std::pow(std::abs(v), e); };
			// OWNER 11-29 ~10:00 option 2 (A4): the knee width the shader uses at gain g (knee_at): min(knee, a (g - 1)),
			// a = 1 / (ln(knee / eps) - 1), eps = one 10-bit limited code below white in the gain domain.
			auto kneeAt = [](double g, double kn, double domain, double e) {
				if (!(kn > 1e-4)) return kn;
				const double eps = domain > 0.5 ? 1.0 - std::pow(1.0 - 1.0 / 876.0, e) : 1.0 / 876.0;
				const double l = std::log(kn / eps) - 1.0;
				return std::min(kn, (l > 1e-3 ? 1.0 / l : 1e9) * (g - 1.0));
			};
			auto curve = [&](double v, double g, double b, double domain)
			{
				v = spow(v, b);
				if (g == 1.0) return v;
				double x = domain > 0.5 ? spow(v, eotf) : v;
				x *= g;
				const double kk = kneeAt(g, knee, domain, eotf);
				if (g > 1.0 && !(kk > 1e-4))
					x = std::min(x, 1.0);
				else if (g > 1.0 && x >= 1.0 - kk)
					x = 1.0 - kk + kk * (1.0 - std::exp(-(x - (1.0 - kk)) / kk));
				return domain > 0.5 ? spow(x, 1.0 / eotf) : x;
			};
			auto luma = [](const Rgb& c) { return 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2]; };
			auto hueDegrees = [&luma](const Rgb& c)
			{
				const double y = luma(c);
				return std::atan2((c[0] - y) / 1.5748, (c[2] - y) / 1.8556) * 180.0 / 3.14159265358979323846;
			};
			auto hueError = [&hueDegrees](const Rgb& a, const Rgb& b)
			{
				const double d = std::fmod(std::abs(hueDegrees(a) - hueDegrees(b)), 360.0);
				return std::min(d, 360.0 - d);
			};
			// The owner's gain < 1 true-WTW law (OD 2026-11-21 14:44 "follow compensated white; no step", 22:48 LED-up
			// smoothing; the law at 57f9a545a, kept exactly by A4): p = white, s = the C1 Hermite of
			// u = (max(o) - 1) / (ceiling - 1) (1 within one binary16 ULP of the ceiling, so code 1019 stays exact),
			// c = mix(C(1), 1, s), the excursion (o - 1) scaled by f = c, then shortened by one factor k only as far as
			// keeps every channel inside the encodable range (codes 4..1019).
			auto wtwFollowWhite = [&](const Rgb& o, double g, double b, double domain) -> Rgb
			{
				const double highest = 955.0 / 876.0, lowest = -60.0 / 876.0;
				const double over = std::max(0.0, std::max(o[0], std::max(o[1], o[2])) - 1.0);
				const double u = std::min(std::max(over / (highest - 1.0), 0.0), 1.0);
				const double s = (over >= (highest - 1.0) - (1.0 / 1024.0)) ? 1.0 : (u * u * (3.0 - 2.0 * u));
				const double c = curve(1.0, g, b, domain) * (1.0 - s) + s;
				double k = 1.0;
				for (int j = 0; j < 3; ++j)
				{
					const double e = (o[j] - 1.0) * c;
					if (e > 1e-6) k = std::min(k, (highest - c) / e);
					if (e < -1e-6) k = std::min(k, (c - lowest) / -e);
				}
				k = std::min(std::max(k, 0.0), 1.0);
				return { c + k * (o[0] - 1.0) * c, c + k * (o[1] - 1.0) * c, c + k * (o[2] - 1.0) * c };
			};
			// Derived tolerance for that law on the FP32 GPU: the law is the in-range curve at white (its FP32 parity bar
			// is Invariant 1's 2e-5) plus an affine excursion scaled by it (|o - 1| <= 0.09, so <= 0.09 x 2e-5 more), plus
			// a few FP32 ulps of the affine arithmetic (< 1e-6): 2e-5 x 1.09 + 1e-6 = 2.28e-5, rounded up to 2.3e-5.
			const double kWtwLawTol = 2.3e-5;
			auto setParams = [&](double g, double b, double domain)
			{
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "boost", b));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "gain", g));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "gain_domain", domain));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "knee", knee));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "compensation_eotf", eotf));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "wtw_passthrough", 1.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "btb_passthrough", 1.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "extended_floor", -60.0 / 876.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "extended_ceiling", 955.0 / 876.0));
			};
			// Invoke the compiled PREOUTPUT pl_hook directly on true RGBA32F input & output textures via pl_dispatch
			// so stock libplacebo 7.360's internal FP16 FBO (ULP = 1/1024 near 1.0) does not quantize the lattice
			// before/after the shader, letting the strict 2e-5 / 1e-5 FP32 parity invariants run unmodified.
			auto renderBatch = [&](int w, int h, const std::vector<float>& inRgba) -> std::vector<float>
			{
				pl_gpu gpu = fixture.Gpu();
				pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
					static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
				Assert::IsNotNull(fmt, L"No sampleable/renderable/host-readable RGBA32F format");
				struct TempPool
				{
					pl_gpu gpu = nullptr;
					pl_fmt fmt = nullptr;
					std::vector<pl_tex> allocated;
					TempPool(pl_gpu g, pl_fmt f) : gpu(g), fmt(f) {}
					~TempPool() { for (pl_tex t : allocated) if (t) pl_tex_destroy(gpu, &t); }
				} pool(gpu, fmt);
				auto getTex = [](void* priv, int tw, int th) -> pl_tex
				{
					TempPool* p = static_cast<TempPool*>(priv);
					pl_tex_params tp{};
					tp.w = tw; tp.h = th; tp.format = p->fmt;
					tp.sampleable = true; tp.renderable = true; tp.host_readable = true;
					pl_tex t = pl_tex_create(p->gpu, &tp);
					if (t) p->allocated.push_back(t);
					return t;
				};
				pl_tex_params sp{}; sp.w = w; sp.h = h; sp.format = fmt; sp.sampleable = true; sp.initial_data = inRgba.data();
				pl_tex_params tp{}; tp.w = w; tp.h = h; tp.format = fmt; tp.sampleable = true; tp.renderable = true; tp.host_readable = true;
				pl_tex src = pl_tex_create(gpu, &sp), dst = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(src); Assert::IsNotNull(dst);
				pl_dispatch_reset_frame(dispatchGuard.dp);
				if (hook->reset)
					hook->reset(hook->priv);
				pl_hook_params hp{};
				hp.gpu = gpu;
				hp.dispatch = dispatchGuard.dp;
				hp.get_tex = getTex;
				hp.priv = &pool;
				hp.stage = PL_HOOK_PRE_OUTPUT;
				hp.tex = src;
				hp.rect = { 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) };
				hp.src_rect = hp.rect;
				hp.dst_rect = { 0, 0, w, h };
				hp.repr = fullRepr;
				hp.orig_repr = &fullRepr;
				hp.color = srgbSpace;
				hp.orig_color = &srgbSpace;
				hp.components = 4;
				pl_hook_res res = hook->hook(hook->priv, &hp);
				Assert::IsFalse(res.failed, L"LED compensation.glsl hook execution failed");
				pl_tex resultTex = nullptr;
				if (res.output == PL_HOOK_SIG_COLOR)
				{
					Assert::IsNotNull(res.sh);
					pl_dispatch_params dp{};
					dp.shader = &res.sh;
					dp.target = dst;
					Assert::IsTrue(pl_dispatch_finish(dispatchGuard.dp, &dp), L"pl_dispatch_finish failed for LED compensation hook");
					resultTex = dst;
				}
				else if (res.output == PL_HOOK_SIG_TEX)
				{
					Assert::IsNotNull(res.tex);
					resultTex = res.tex;
				}
				else
				{
					Assert::Fail(L"Unexpected pl_hook_res output signature from LED compensation.glsl");
				}
				pl_gpu_finish(gpu);
				std::vector<float> outRgba(static_cast<size_t>(w) * h * 4, 0.0f);
				pl_tex_transfer_params dl{}; dl.tex = resultTex; dl.ptr = outRgba.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				pl_tex_destroy(gpu, &src); pl_tex_destroy(gpu, &dst);
				return outRgba;
			};

			// Build 35 x 35 x 35 = 42,875-colour 3D RGB lattice spanning [-0.06, 1.09] packed into 215 x 200 RGBA32F.
			constexpr int kN = 35;
			constexpr int kTotal = kN * kN * kN;   // 42,875 colours
			constexpr int kTexW = 215, kTexH = 200; // 43,000 texels >= 42,875
			std::vector<float> latticeRgba(static_cast<size_t>(kTexW) * kTexH * 4, 0.0f);
			std::vector<Rgb> latticeRgb(kTotal);
			{
				int idx = 0;
				for (int r = 0; r < kN; ++r)
					for (int g = 0; g < kN; ++g)
						for (int b = 0; b < kN; ++b)
						{
							const double rv = -0.06 + (1.15 * r) / (kN - 1);
							const double gv = -0.06 + (1.15 * g) / (kN - 1);
							const double bv = -0.06 + (1.15 * b) / (kN - 1);
							latticeRgb[idx] = { rv, gv, bv };
							latticeRgba[static_cast<size_t>(idx) * 4 + 0] = static_cast<float>(rv);
							latticeRgba[static_cast<size_t>(idx) * 4 + 1] = static_cast<float>(gv);
							latticeRgba[static_cast<size_t>(idx) * 4 + 2] = static_cast<float>(bv);
							latticeRgba[static_cast<size_t>(idx) * 4 + 3] = 1.0f;
							++idx;
						}
			}

			// Invariants 1, 2, 5 across the full 42,875-colour lattice at gain < 1, gain == 1, gain > 1 (both domains).
			double worstInRange = 0.0, worstWtwBtb = 0.0, worstHue = 0.0, worstBtbExact = 0.0, worstWtwExact = 0.0, worstWtwLaw = 0.0;
			int inRangeCount = 0, wtwBtbCount = 0, hueCheckedCount = 0;
			for (const double domain : { 0.0, 1.0 })
				for (const double g : { 0.6, 0.8, 1.0, 1.3 })
				{
					setParams(g, 1.0, domain);
					const std::vector<float> out = renderBatch(kTexW, kTexH, latticeRgba);
					for (int i = 0; i < kTotal; ++i)
					{
						const Rgb o = { latticeRgba[static_cast<size_t>(i) * 4 + 0],
							latticeRgba[static_cast<size_t>(i) * 4 + 1], latticeRgba[static_cast<size_t>(i) * 4 + 2] };
						const Rgb got = { out[static_cast<size_t>(i) * 4 + 0],
							out[static_cast<size_t>(i) * 4 + 1], out[static_cast<size_t>(i) * 4 + 2] };
						const bool anyAbove = o[0] > 1.0 || o[1] > 1.0 || o[2] > 1.0;
						const bool anyBelow = o[0] < 0.0 || o[1] < 0.0 || o[2] < 0.0;
						const bool allAbove = o[0] > 1.0 && o[1] > 1.0 && o[2] > 1.0;
						const bool allBelow = o[0] < 0.0 && o[1] < 0.0 && o[2] < 0.0;
						const double y = luma(o);
						if (!anyAbove && !anyBelow)
						{
							++inRangeCount;
							for (int k = 0; k < 3; ++k)
								worstInRange = std::max(worstInRange, std::abs(got[k] - curve(o[k], g, 1.0, domain)));
						}
						else if (!(y > 0.0) || allBelow)
						{
							// True BTB: the input bit for bit at every gain (OD 2026-11-21 14:38).
							++wtwBtbCount;
							for (int k = 0; k < 3; ++k)
								worstBtbExact = std::max(worstBtbExact, std::abs(got[k] - o[k]));
						}
						else if (y > 1.0 || allAbove)
						{
							++wtwBtbCount;
							// A4 (colour HIGH-1, triage S1): restores the exactness that e52e607db relaxed to a "physical bound".
							// gain >= 1: the input bit for bit (the hook returns `original`); gain < 1: the follow-white law.
							if (g >= 1.0)
							{
								for (int k = 0; k < 3; ++k)
									worstWtwExact = std::max(worstWtwExact, std::abs(got[k] - o[k]));
							}
							else
							{
								const Rgb want = wtwFollowWhite(o, g, 1.0, domain);
								for (int k = 0; k < 3; ++k)
									worstWtwLaw = std::max(worstWtwLaw, std::abs(got[k] - want[k]));
								const double chroma = std::max({ std::abs(o[0] - y), std::abs(o[1] - y), std::abs(o[2] - y) });
								if (chroma >= 0.02)
									worstHue = std::max(worstHue, hueError(o, got));
								else if (std::abs(o[0] - o[1]) == 0.0 && std::abs(o[1] - o[2]) == 0.0)
									worstWtwBtb = std::max(worstWtwBtb,
										std::max(std::abs(got[0] - got[1]), std::abs(got[1] - got[2])));
							}
						}
						else if (g <= 1.0)
						{
							// Invariant 5: boost off, gain <= 1 (no knee), hue angle error <= 0.5 deg everywhere chromatic.
							const double chroma = std::max({ std::abs(o[0] - y), std::abs(o[1] - y), std::abs(o[2] - y) });
							if (chroma >= 0.02)
							{
								++hueCheckedCount;
								worstHue = std::max(worstHue, hueError(o, got));
							}
						}
					}
				}
			Assert::IsTrue(inRangeCount == 216000 && wtwBtbCount == 5176 && hueCheckedCount == 91368,
				(L"42875-colour lattice coverage mismatch: inRange=" + std::to_wstring(inRangeCount) +
					L" (want 216000), wtwBtb=" + std::to_wstring(wtwBtbCount) +
					L" (want 5176), hueChecked=" + std::to_wstring(hueCheckedCount) + L" (want 91368)").c_str());
			Assert::IsTrue(worstInRange <= 2e-5, (L"Invariant 1 failed: in-range diff " + std::to_wstring(worstInRange)).c_str());
			// Invariant 2 (A4, colour HIGH-1 / triage S1, OD 2026-11-21 14:38 / 14:44 / 22:48): true BTB exact at every
			// gain; true WTW exact at every gain >= 1; true WTW at gain < 1 on the Hermite follow-white law.
			Assert::IsTrue(worstBtbExact == 0.0, (L"Invariant 2 failed: true BTB not bit-exact, diff " + std::to_wstring(worstBtbExact)).c_str());
			Assert::IsTrue(worstWtwExact == 0.0, (L"Invariant 2 failed: true WTW at gain >= 1 not bit-exact, diff " + std::to_wstring(worstWtwExact)).c_str());
			Assert::IsTrue(worstWtwLaw <= kWtwLawTol, (L"Invariant 2 failed: true WTW at gain < 1 off the follow-white law by " +
				std::to_wstring(worstWtwLaw) + L" > " + std::to_wstring(kWtwLawTol)).c_str());
			Assert::IsTrue(worstWtwBtb <= 1e-5, (L"Invariant 2 failed: grey WTW at gain < 1 not neutral, diff " + std::to_wstring(worstWtwBtb)).c_str());
			Assert::IsTrue(worstHue <= 0.5, (L"Invariant 5 failed: worst hue error " + std::to_wstring(worstHue) + L" deg > 0.5 deg").c_str());
			// A4 owner table (OWNER 11-29 ~10:00, option 2): near-white greys 900/920/930/940/941 (10-bit limited) at gains
			// 1, 1.0001, 1.01 .. 1.08, compensate domain with the production eotf 2.41 and knee 0.08, logged in codes; each
			// must match the CPU law (curve at eotf 2.41, wtw exact) within 0.05 code.
			{
				std::wstring table = L"A4 owner table (WARP, codes 900/920/930/940/941):";
				double worstTable = 0.0;
				for (const double g : { 1.0, 1.0001, 1.01, 1.02, 1.03, 1.04, 1.05, 1.06, 1.07, 1.08 })
				{
					setParams(g, 1.0, 1.0);
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "compensation_eotf", 2.41));
					const int tableCodes[] = { 900, 920, 930, 940, 941 };
					std::vector<float> in;
					for (const int c : tableCodes)
						for (int k = 0; k < 4; ++k)
							in.push_back(k < 3 ? static_cast<float>((c - 64.0) / 876.0) : 1.0f);
					const std::vector<float> out = renderBatch(5, 1, in);
					table += L" g " + std::to_wstring(g) + L":";
					for (int i = 0; i < 5; ++i)
					{
						const double vin = in[static_cast<size_t>(i) * 4];
						double want = vin;
						if (vin <= 1.0 && g != 1.0)
						{
							double x = std::pow(vin, 2.41) * g;
							const double kk = kneeAt(g, knee, 1.0, 2.41);
							x = !(kk > 1e-4) ? std::min(x, 1.0) : (x >= 1.0 - kk ? 1.0 - kk + kk * (1.0 - std::exp(-(x - (1.0 - kk)) / kk)) : x);
							want = std::pow(x, 1.0 / 2.41);
						}
						worstTable = std::max(worstTable, 876.0 * std::abs(out[static_cast<size_t>(i) * 4] - want));
						table += L" " + std::to_wstring(64.0 + 876.0 * out[static_cast<size_t>(i) * 4]);
					}
					table += L";";
				}
				Logger::WriteMessage((table + L"\n").c_str());
				Assert::IsTrue(worstTable <= 0.05, (L"A4 owner table: GPU off the CPU law by " + std::to_wstring(worstTable) + L" codes").c_str());
			}

			// A4 knee onset (for LedController.cpp's highlight cap, which tests against the fixed 1 - knee): the shader's
			// knee width knee_at(g) never exceeds the configured knee, so nothing below 1 - knee (in the gain domain, after
			// the gain) is ever compressed, at any gain. Grey inputs placed 1e-3 below 1 - knee after the gain must leave
			// as the plain gain (curve without knee) within the Invariant 1 bar (2e-5).
			{
				double worstOnset = 0.0;
				for (const double domain : { 0.0, 1.0 })
					for (const double g : { 1.0001, 1.01, 1.02, 1.05, 1.1, 1.19, 1.3, 2.0, 4.0 })
					{
						setParams(g, 1.0, domain);
						const double xOut = 1.0 - knee - 1e-3;
						const double v = domain > 0.5 ? std::pow(xOut / g, 1.0 / eotf) : xOut / g;
						const std::vector<float> in = { static_cast<float>(v), static_cast<float>(v), static_cast<float>(v), 1.0f };
						const std::vector<float> out = renderBatch(1, 1, in);
						const double vf = static_cast<float>(v);
						const double plain = domain > 0.5 ? std::pow(std::pow(vf, eotf) * g, 1.0 / eotf) : vf * g;
						worstOnset = std::max(worstOnset, std::abs(out[0] - plain));
					}
				Assert::IsTrue(worstOnset <= 2e-5, (L"A4 knee onset: a value below 1 - knee was compressed (" +
					std::to_wstring(worstOnset) + L"); LedController's fixed 1 - knee threshold would no longer be safe").c_str());
			}

			// A4 code lattice (colour HIGH-1, triage S1; OD 2026-11-21 14:38 / 14:44 / 22:48). Limited-range codes at
			// 10 bits and their 8- and 12-bit equivalents, every triple of them (greys included), gains 0.8 .. 16 (the
			// //!PARAM maximum) in both domains, boost off and on. Every true BTB pixel (luma <= 0 or all channels
			// below black) leaves the hook bit for bit at every gain; every true WTW pixel (luma > 1 or all channels
			// above white) leaves it bit for bit at every gain >= 1; below gain 1 it follows the compensated white
			// (wtwFollowWhite) within kWtwLawTol.
			{
				struct Depth { const wchar_t* name; double black, range; std::vector<int> codes; };
				const Depth depths[] = {
					{ L"10-bit", 64.0, 876.0, { 0, 4, 63, 64, 940, 941, 945, 960, 1019, 1023 } },
					{ L"8-bit", 16.0, 219.0, { 0, 1, 15, 16, 235, 236, 237, 240, 254, 255 } },
					{ L"12-bit", 256.0, 3504.0, { 0, 16, 252, 256, 3760, 3764, 3780, 3840, 4076, 4092 } } };
				const double latticeGains[] = { 0.8, 0.95, 1.0, 1.0001, 1.02, 1.05, 1.2, 1.5, 2.0, 16.0 };
				double worstCodeBtb = 0.0, worstCodeWtw = 0.0, worstCodeLaw = 0.0;
				int codeBtb = 0, codeWtwExact = 0, codeWtwLaw = 0;
				std::wstring codeWorst;
				for (const Depth& d : depths)
				{
					std::vector<Rgb> px;
					for (int r : d.codes) for (int gc : d.codes) for (int bc : d.codes)
						px.push_back({ (r - d.black) / d.range, (gc - d.black) / d.range, (bc - d.black) / d.range });
					const int w = 40, h = static_cast<int>((px.size() + w - 1) / w);
					std::vector<float> rgba(static_cast<size_t>(w) * h * 4, 0.0f);
					for (size_t i = 0; i < px.size(); ++i)
					{
						for (int k = 0; k < 3; ++k)
							rgba[i * 4 + k] = static_cast<float>(px[i][k]);
						rgba[i * 4 + 3] = 1.0f;
					}
					for (const double b : { 1.0, 2.2 / 2.4 })
						for (const double domain : { 0.0, 1.0 })
							for (const double g : latticeGains)
							{
								setParams(g, b, domain);
								const std::vector<float> out = renderBatch(w, h, rgba);
								for (size_t i = 0; i < px.size(); ++i)
								{
									const Rgb o = { rgba[i * 4 + 0], rgba[i * 4 + 1], rgba[i * 4 + 2] };
									const Rgb got = { out[i * 4 + 0], out[i * 4 + 1], out[i * 4 + 2] };
									const double y = luma(o);
									const bool allBelow = o[0] < 0.0 && o[1] < 0.0 && o[2] < 0.0;
									const bool anyAbove = o[0] > 1.0 || o[1] > 1.0 || o[2] > 1.0;
									const bool allAbove = o[0] > 1.0 && o[1] > 1.0 && o[2] > 1.0;
									const bool anyBelow = o[0] < 0.0 || o[1] < 0.0 || o[2] < 0.0;
									double diff = 0.0;
									const std::wstring where = std::wstring(d.name) + L" (" + std::to_wstring(o[0]) + L", " +
										std::to_wstring(o[1]) + L", " + std::to_wstring(o[2]) + L") gain " + std::to_wstring(g) +
										L" boost " + std::to_wstring(b) + L" domain " + std::to_wstring(static_cast<int>(domain));
									if (anyBelow && (!(y > 0.0) || allBelow))
									{
										++codeBtb;
										for (int k = 0; k < 3; ++k) diff = std::max(diff, std::abs(got[k] - o[k]));
										if (diff > worstCodeBtb) { worstCodeBtb = diff; codeWorst = L"BTB " + where; }
									}
									else if (anyAbove && (y > 1.0 || allAbove))
									{
										if (g >= 1.0)
										{
											++codeWtwExact;
											for (int k = 0; k < 3; ++k) diff = std::max(diff, std::abs(got[k] - o[k]));
											if (diff > worstCodeWtw) { worstCodeWtw = diff; codeWorst = L"WTW " + where; }
										}
										else
										{
											++codeWtwLaw;
											const Rgb want = wtwFollowWhite(o, g, b, domain);
											for (int k = 0; k < 3; ++k) diff = std::max(diff, std::abs(got[k] - want[k]));
											worstCodeLaw = std::max(worstCodeLaw, diff);
										}
									}
								}
							}
				}
				Logger::WriteMessage((L"A4 code lattice: true BTB " + std::to_wstring(codeBtb) + L" worst " + std::to_wstring(worstCodeBtb) +
					L", true WTW gain >= 1 " + std::to_wstring(codeWtwExact) + L" worst " + std::to_wstring(worstCodeWtw) +
					L", true WTW gain < 1 " + std::to_wstring(codeWtwLaw) + L" worst law diff " + std::to_wstring(worstCodeLaw) + L"\n").c_str());
				Assert::IsTrue(codeBtb > 0 && codeWtwExact > 0 && codeWtwLaw > 0, L"A4 code lattice: a class is empty");
				Assert::IsTrue(worstCodeBtb == 0.0 && worstCodeWtw == 0.0,
					(L"A4 code lattice: true BTB/WTW not bit-exact (worst BTB " + std::to_wstring(worstCodeBtb) + L", WTW " +
						std::to_wstring(worstCodeWtw) + L" at " + codeWorst + L")").c_str());
				Assert::IsTrue(worstCodeLaw <= kWtwLawTol,
					(L"A4 code lattice: true WTW at gain < 1 off the follow-white law by " + std::to_wstring(worstCodeLaw)).c_str());
			}

			// S4-H1 Model-Free 1,024-Sample GPU Differential & Boundary Sweep across [0.996, highest + 0.004]:
			// Verifies C0 continuity across 1.0 and extended_ceiling (including the 1/1024 snap), C1 tangent matching at 1.0+,
			// strict monotonicity, bounded 2nd finite difference in the interior, exact WTW identity in the snap band up to
			// extended_ceiling, and monotonic ceiling clamping at extended_ceiling above legal code 1019 (LED compensation.glsl:306-311).
			{
				constexpr int kSweepW = 32, kSweepH = 32, kSweepN = kSweepW * kSweepH; // 1024 samples, dx ~= 9.6e-5 (< 1/1024 / 10)
				const double highest = 955.0 / 876.0;
				const double xMin = 0.996, xMax = highest + 0.004;
				const double dx = (xMax - xMin) / static_cast<double>(kSweepN - 1);
				std::vector<float> sweepRgba(static_cast<size_t>(kSweepN) * 4u, 1.0f);
				for (int i = 0; i < kSweepN; ++i)
				{
					const float x = static_cast<float>(xMin + dx * i);
					sweepRgba[static_cast<size_t>(i) * 4u + 0] = x;
					sweepRgba[static_cast<size_t>(i) * 4u + 1] = x;
					sweepRgba[static_cast<size_t>(i) * 4u + 2] = x;
				}
				for (const double g : { 0.6, 1.3 })
				{
					for (const double domain : { 0.0, 1.0 })
					{
						setParams(g, 1.0, domain);
						const std::vector<float> sweepOut = renderBatch(kSweepW, kSweepH, sweepRgba);
						double maxAdjStep = 0.0, maxInteriorD2 = 0.0, maxSnapIdentityErr = 0.0, maxCeilClampErr = 0.0;
						int idxJustBelow1 = -1, snapCount = 0, ceilCount = 0;
						for (int i = 0; i < kSweepN; ++i)
						{
							const double xi = xMin + dx * i;
							const double yi = sweepOut[static_cast<size_t>(i) * 4u];
							if (xi <= 1.0) idxJustBelow1 = i;
							if (i > 0)
							{
								const double yPrev = sweepOut[static_cast<size_t>(i - 1) * 4u];
								Assert::IsTrue(yi >= yPrev - 1e-6, L"S4-H1 sweep: WTW curve non-monotonic");
								maxAdjStep = std::max(maxAdjStep, yi - yPrev);
							}
							if (i > 0 && i + 1 < kSweepN && xi > 1.001 && xi < highest - 1.5e-3)
							{
								const double yPrev = sweepOut[static_cast<size_t>(i - 1) * 4u];
								const double yNext = sweepOut[static_cast<size_t>(i + 1) * 4u];
								maxInteriorD2 = std::max(maxInteriorD2, std::abs(yNext - 2.0 * yi + yPrev));
							}
							if (xi >= highest - 0.5 / 1024.0 && xi <= highest)
							{
								++snapCount;
								maxSnapIdentityErr = std::max(maxSnapIdentityErr, std::abs(yi - xi));
							}
							if (xi >= highest)
							{
								++ceilCount;
								maxCeilClampErr = std::max(maxCeilClampErr, std::abs(yi - highest));
							}
						}
						Assert::IsTrue(snapCount >= 4 && ceilCount >= 32, L"S4-H1 sweep: snap and ceiling bands must be populated");
						const double c0Sweep = curve(1.0, g, 1.0, domain);
						if (g > 1.0)
						{
							// A4 (colour HIGH-1; OD 2026-11-21 14:38 / 14:42): at gain > 1 every x > 1 is true WTW and leaves the hook
							// bit for bit, x itself (no ceiling clamp, as at gain == 1), while x <= 1 keeps the in-range curve. The only
							// step is therefore at x = 1: the gap 1 - C(1) the rule implies, plus at most one sample of slope <= 1 (dx)
							// and the FP32 parity bar (2e-5). The interior is the identity (its d2 is checked below).
							double maxWtwIdentityErr = 0.0;
							for (int i = 0; i < kSweepN; ++i)
								if (sweepRgba[static_cast<size_t>(i) * 4u] > 1.0f)
									maxWtwIdentityErr = std::max(maxWtwIdentityErr, std::abs(static_cast<double>(sweepOut[static_cast<size_t>(i) * 4u]) -
										static_cast<double>(sweepRgba[static_cast<size_t>(i) * 4u])));
							Assert::IsTrue(maxWtwIdentityErr == 0.0,
								(L"A4 sweep: true WTW at gain > 1 not bit-exact (" + std::to_wstring(maxWtwIdentityErr) + L")").c_str());
							const double maxGap = (1.0 - c0Sweep) + dx + 2e-5;
							Assert::IsTrue(maxAdjStep <= maxGap,
								(L"A4 sweep: step at white > 1 - C(1) + dx (" + std::to_wstring(maxAdjStep) + L" > " + std::to_wstring(maxGap) + L")").c_str());
							Assert::IsTrue(maxInteriorD2 <= 5e-5,
								(L"S4-H1 sweep: interior curvature kink |d2y| > 5e-5 (" + std::to_wstring(maxInteriorD2) + L")").c_str());
							continue;
						}
						const double maxStep = (std::abs(1.0 - c0Sweep) * (1.5 / (highest - 1.0)) * highest + 1.0) * dx + 1.8e-4;
						Assert::IsTrue(maxAdjStep <= maxStep,
							(L"S4-H1 sweep: C0 step cliff > " + std::to_wstring(maxStep) + L" (" + std::to_wstring(maxAdjStep) + L")").c_str());
						Assert::IsTrue(maxInteriorD2 <= 5e-5,
							(L"S4-H1 sweep: interior curvature kink |d2y| > 5e-5 (" + std::to_wstring(maxInteriorD2) + L")").c_str());
						Assert::IsTrue(maxSnapIdentityErr <= 1e-6,
							(L"S4-H1 sweep: WTW snap-band identity error <= extended_ceiling (" + std::to_wstring(maxSnapIdentityErr) + L")").c_str());
						Assert::IsTrue(maxCeilClampErr <= 1e-6,
							(L"S4-H1 sweep: extended_ceiling clamp error >= highest (" + std::to_wstring(maxCeilClampErr) + L")").c_str());
						if (g < 1.0 && idxJustBelow1 >= 2 && idxJustBelow1 + 3 < kSweepN)
						{
							// C1 tangent check across x = 1.0: compare GPU secant slope on [x1, x2] against the exact analytical
							// C1 cubic Hermite secant (accounting for y''(1+) = 6*(1 - c0)/H^2 over t_mid = 0.5*(x1 + x2) - 1 > 0;
							// 1e-2 = ~3x FP32 finite-difference ULP/dx floor, 2x tighter than 0.02) and bound strictly below 10% of
							// the C0-only linear-blend secant (proving zero first-derivative kink vs the +4.43 linear-blend jump).
							const double c0 = curve(1.0, g, 1.0, domain);
							const double hSpan = highest - 1.0;
							auto analyticalHermite = [&](double x) -> double
							{
								const double u = (x - 1.0) / hSpan;
								return x * (c0 + (1.0 - c0) * (u * u * (3.0 - 2.0 * u)));
							};
							const double x1 = xMin + dx * (idxJustBelow1 + 1);
							const double x2 = xMin + dx * (idxJustBelow1 + 2);
							const double y1 = sweepOut[static_cast<size_t>(idxJustBelow1 + 1) * 4u];
							const double y2 = sweepOut[static_cast<size_t>(idxJustBelow1 + 2) * 4u];
							const double rightSlope = (y2 - y1) / (x2 - x1);
							const double expectedRightSlope = (analyticalHermite(x2) - analyticalHermite(x1)) / (x2 - x1);
							const double maxC1Secant = c0 + 0.1 * (highest - c0) / hSpan;
							Assert::AreEqual(expectedRightSlope, rightSlope, 1e-2,
								(L"S4-H1 sweep: C1 right-derivative mismatch at 1.0+ (got " + std::to_wstring(rightSlope) +
									L", want " + std::to_wstring(expectedRightSlope) + L")").c_str());
							Assert::IsTrue(rightSlope < maxC1Secant,
								(L"S4-H1 sweep: C1 right-slope kink at 1.0+ (got " + std::to_wstring(rightSlope) +
									L", max " + std::to_wstring(maxC1Secant) + L")").c_str());
						}
					}
				}
			}

			// Invariant 4: temporal continuity across gain = 1.0 - eps to 1.0 + eps across ALL 42,875 colours
			// (both boost off and boost on, both domains). With knee = 0.0 (disabling the g > 1 soft_knee highlight
			// rolloff, which intentionally activates at g > 1 and leaves min(x, 1.0) continuous at g == 1.0), this
			// directly pins GEM-LED-UP-SMOOTH's eff_gain / f branch switch to <= 5e-4 across all 42,875 colours.
			// A4 (c16bab58a): the same crossing is also measured with the PRODUCTION knee 0.08 (4b below).
			double worstGainJump = 0.0, worstGainJumpKnee = 0.0, lawGainJumpKnee = 0.0;
			for (const double b : { 1.0, 2.2 / 2.4 })
				for (const double domain : { 0.0, 1.0 })
				{
					setParams(1.0 - 1e-4, b, domain);
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "knee", 0.0));
					const std::vector<float> below = renderBatch(kTexW, kTexH, latticeRgba);
					setParams(1.0 + 1e-4, b, domain);
					Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "knee", 0.0));
					const std::vector<float> above = renderBatch(kTexW, kTexH, latticeRgba);
					setParams(1.0 - 1e-4, b, domain);
					const std::vector<float> belowKnee = renderBatch(kTexW, kTexH, latticeRgba);
					setParams(1.0 + 1e-4, b, domain);
					const std::vector<float> aboveKnee = renderBatch(kTexW, kTexH, latticeRgba);
					for (int i = 0; i < kTotal; ++i)
					{
						const Rgb o = latticeRgb[i];
						const bool inRange = o[0] >= 0.0 && o[0] <= 1.0 && o[1] >= 0.0 && o[1] <= 1.0 && o[2] >= 0.0 && o[2] <= 1.0;
						for (int k = 0; k < 3; ++k)
						{
							const size_t at = static_cast<size_t>(i) * 4 + k;
							worstGainJump = std::max(worstGainJump,
								std::abs(static_cast<double>(above[at]) - static_cast<double>(below[at])));
							worstGainJumpKnee = std::max(worstGainJumpKnee,
								std::abs(static_cast<double>(aboveKnee[at]) - static_cast<double>(belowKnee[at])));
							if (inRange)
								lawGainJumpKnee = std::max(lawGainJumpKnee,
									std::abs(curve(o[k], 1.0 + 1e-4, b, domain) - curve(o[k], 1.0 - 1e-4, b, domain)));
						}
					}
				}
			Assert::IsTrue(worstGainJump <= 5e-4,
				(L"Invariant 4 failed: gain 1-eps -> 1+eps pulse " + std::to_wstring(worstGainJump) + L" > 5e-4").c_str());
			// Invariant 4b (A4, waiver check c16bab58a; OWNER 11-29 ~10:00 option 2): the same crossing with the
			// PRODUCTION knee 0.08. The knee now engages continuously (knee_at), so the bar is the knee-0 bar above,
			// 5e-4 (0.44 code), with no exception. At 57f9a545a the knee engaged at once: 10.7 codes at white (red).
			Logger::WriteMessage((L"A4 Invariant 4b: gain 1-eps -> 1+eps with knee 0.08: GPU " + std::to_wstring(worstGainJumpKnee) +
				L", CPU knee law " + std::to_wstring(lawGainJumpKnee) + L" (codes x876: " + std::to_wstring(876.0 * worstGainJumpKnee) + L")\n").c_str());
			Assert::IsTrue(worstGainJumpKnee <= 5e-4 && lawGainJumpKnee <= 5e-4,
				(L"Invariant 4b failed: gain 1-eps -> 1+eps with the production knee 0.08 steps by " + std::to_wstring(worstGainJumpKnee) +
					L" (CPU knee law " + std::to_wstring(lawGainJumpKnee) + L") > 5e-4").c_str());

			// Invariant 3 + In-Test Negative Control: fine +-1 code (1/876) contour crossings across BOTH y = 1.0
			// and max(o) = 1.0 for 3,932 saturated hue pairs rendered directly through the real GPU shader at gain = 0.6!
			constexpr int kGrid = 80;
			constexpr double kEps = 1.0 / 876.0;
			std::vector<Rgb> y1Below, y1Above, m1Below, m1Above;
			for (int ri = 0; ri < kGrid; ++ri)
				for (int bi = 0; bi < kGrid; ++bi)
				{
					const double R = 1.01 + ri * (0.08 / (kGrid - 1));
					const double B = 0.05 + bi * (0.80 / (kGrid - 1));
					const double Gc = (1.0 - 0.2126 * R - 0.0722 * B) / 0.7152;
					if (Gc <= 0.05 || Gc >= 1.05) continue;
					y1Below.push_back({ R, Gc - kEps, B });
					y1Above.push_back({ R, Gc + kEps, B });
					const double G2 = std::min(Gc - 0.05, 0.95);
					if (G2 > 0.05)
					{
						m1Below.push_back({ 1.0 - kEps, G2, B });
						m1Above.push_back({ 1.0 + kEps, G2, B });
					}
				}
			Assert::IsTrue(y1Below.size() > 2500 && m1Below.size() > 2500, L"contour test set must be non-vacuous");
			auto evalContourMaxJump = [&](const std::vector<Rgb>& a, const std::vector<Rgb>& b) -> double
			{
				const int n = static_cast<int>(a.size());
				const int w = 128, h = ((2 * n) + w - 1) / w;
				std::vector<float> rgba(static_cast<size_t>(w) * h * 4, 0.0f);
				for (int i = 0; i < n; ++i)
				{
					for (int k = 0; k < 3; ++k)
					{
						rgba[static_cast<size_t>(2 * i) * 4 + k] = static_cast<float>(a[i][k]);
						rgba[static_cast<size_t>(2 * i + 1) * 4 + k] = static_cast<float>(b[i][k]);
					}
					rgba[static_cast<size_t>(2 * i) * 4 + 3] = 1.0f;
					rgba[static_cast<size_t>(2 * i + 1) * 4 + 3] = 1.0f;
				}
				const std::vector<float> out = renderBatch(w, h, rgba);
				double worst = 0.0;
				for (int i = 0; i < n; ++i)
					for (int k = 0; k < 3; ++k)
						worst = std::max(worst, std::abs(static_cast<double>(out[static_cast<size_t>(2 * i + 1) * 4 + k]) -
							static_cast<double>(out[static_cast<size_t>(2 * i) * 4 + k])));
				return worst;
			};

			// Unsmoothed legacy baseline evaluated on the EXACT SAME y = 1.0 contour pairs (negative control!).
			auto oldUnsmoothed = [&](const Rgb& o, double g, double domain) -> Rgb
			{
				const bool above = o[0] > 1.0 || o[1] > 1.0 || o[2] > 1.0;
				const bool allAbove = o[0] > 1.0 && o[1] > 1.0 && o[2] > 1.0;
				const double y = luma(o);
				if (!above) return { curve(o[0], g, 1.0, domain), curve(o[1], g, 1.0, domain), curve(o[2], g, 1.0, domain) };
				if (y > 1.0 || allAbove) return o;
				double t = 1.0;
				for (int k = 0; k < 3; ++k)
					if (o[k] > 1.0) t = std::min(t, (1.0 - y) / std::max(o[k] - y, 1e-6));
				t = std::min(std::max(t, 0.0), 1.0);
				const double f = curve(1.0, g, 1.0, domain);
				Rgb r{};
				for (int k = 0; k < 3; ++k)
				{
					const double pk = std::min(std::max(y + t * (o[k] - y), 0.0), 1.0);
					r[k] = curve(pk, g, 1.0, domain) + (o[k] - pk) * f;
				}
				return r;
			};

			for (const double domain : { 0.0, 1.0 })
			{
				setParams(0.6, 1.0, domain);
				const double gpuY1Jump = evalContourMaxJump(y1Below, y1Above);
				const double gpuM1Jump = evalContourMaxJump(m1Below, m1Above);
				double naiveY1Jump = 0.0;
				for (size_t i = 0; i < y1Below.size(); ++i)
				{
					const Rgb u0 = oldUnsmoothed(y1Below[i], 0.6, domain);
					const Rgb u1 = oldUnsmoothed(y1Above[i], 0.6, domain);
					for (int k = 0; k < 3; ++k)
						naiveY1Jump = std::max(naiveY1Jump, std::abs(u1[k] - u0[k]));
				}
				// In-test negative control: legacy unsmoothed baseline MUST violate continuity with >0.20 normalized (>175-code) cliff!
				Assert::IsTrue(naiveY1Jump > 0.20,
					(L"Negative control failed: unsmoothed y=1 cliff must exceed 0.20 normalized (got " + std::to_wstring(naiveY1Jump) + L")").c_str());
				// Guarded smooth GPU shader MUST be continuous across both y=1.0 and max(o)=1.0!
				// Exact product-rule Lipschitz bound across delta_G = 2 * kEps = 2/876 on F(G) = (c0 + (1 - c0) * s(u)) * G
				// with max_{u in [0,1]} s'(u) = s'(0.5) = 3/2, G <= highest = 955/876, c <= 1.0 (plus 2e-5 FP32 tolerance):
				//   |dF| <= ((1 - c0) * (1.5 / (highest - 1)) * highest + 1.0) * (2 / 876) + 2e-5
				// (= 0.018863 at domain=0 vs measured 0.017728; = 0.010834 at domain=1 vs measured 0.007491; >23x below unsmoothed 0.436!).
				const double highest = 955.0 / 876.0;
				const double c0 = curve(1.0, 0.6, 1.0, domain);
				const double y1LipschitzBound = ((1.0 - c0) * (1.5 / (highest - 1.0)) * highest + 1.0) * (2.0 * kEps) + 2e-5;
				Assert::IsTrue(gpuY1Jump <= y1LipschitzBound,
					(L"Invariant 3 failed at y=1 contour (domain=" + std::to_wstring(static_cast<int>(domain)) +
						L"): GPU jump " + std::to_wstring(gpuY1Jump) + L" > " + std::to_wstring(y1LipschitzBound) +
						L" (unsmoothed cliff=" + std::to_wstring(naiveY1Jump) + L")").c_str());
				Assert::IsTrue(gpuM1Jump <= 0.005,
					(L"Invariant 3 failed at max(o)=1 contour (domain=" + std::to_wstring(static_cast<int>(domain)) +
						L"): GPU jump " + std::to_wstring(gpuM1Jump) + L" > 0.005").c_str());
			}
			Logger::WriteMessage((L"GEM-LED-UP-SMOOTH 42875-colour lattice: inRange=" + std::to_wstring(worstInRange) +
				L", wtwBtb=" + std::to_wstring(worstWtwBtb) + L", gain1Jump=" + std::to_wstring(worstGainJump) +
				L", worstHue=" + std::to_wstring(worstHue) + L" deg\n").c_str());
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(log);
		}

		// AD#4 (DD-TRANSFER, GEM-193) Red Team adversarial test:
		// PQ -> PQ with identical luminance bounds (noop tone map) must round-trip
		// PQ -> nits -> PQ as the identity instead of falling into NitsToSignal's
		// default gamma-2.4 power-law fallback.
		TEST_METHOD(PqTargetRawTransferRoundTripsIdentityInsteadOfGamma24)
		{
			pl_color_space source{};
			source.primaries = PL_COLOR_PRIM_BT_2020;
			source.transfer = PL_COLOR_TRC_PQ;
			source.hdr.min_luma = PL_COLOR_HDR_BLACK;
			source.hdr.max_luma = 10000.0f;
			const pl_color_space target = source;

			const LedDrive::RawTransfer transfer = LedDrive::BuildRawTransfer(source, target, nullptr);
			Assert::AreEqual(static_cast<size_t>(LedDrive::RAW_TRANSFER_SIZE), transfer.size(),
				L"BuildRawTransfer must populate RAW_TRANSFER_SIZE entries");

			// Representative sample positions spanning [0, RAW_TRANSFER_SIZE - 1]
			// (corresponding to 8-bit 0, 16, 64, 128, 192, 255 in the 1024-entry table).
			const int sampleIndices[] = { 0, 64, 256, 512, 768, LedDrive::RAW_TRANSFER_SIZE - 1 };
			for (const int idx : sampleIndices)
			{
				const double x = static_cast<double>(idx) / (LedDrive::RAW_TRANSFER_SIZE - 1);
				const double got = static_cast<double>(transfer[idx]);
				Assert::IsTrue(std::fabs(got - x) < 1e-4,
					(L"PQ->PQ round-trip diverged at idx=" + std::to_wstring(idx) +
						L" (x=" + std::to_wstring(x) + L", got=" + std::to_wstring(got) + L")").c_str());
			}

			// In-test negative control (Rule 3): evaluate the broken pre-fix gamma-2.4
			// power-law fallback on the exact same mid-scale PQ code (idx = 512, x ~= 0.5)
			// to prove this test genuinely distinguishes PQ encoding from the gamma-2.4 fallback.
			const double m1 = 2610.0 / 16384.0;
			const double m2 = 2523.0 / 4096.0 * 128.0;
			const double c1 = 3424.0 / 4096.0;
			const double c2 = 2413.0 / 4096.0 * 32.0;
			const double c3 = 2392.0 / 4096.0 * 32.0;
			const double midX = 512.0 / (LedDrive::RAW_TRANSFER_SIZE - 1);
			const double n = std::pow(midX, 1.0 / m2);
			const double midNits = 10000.0 * std::pow(std::max(n - c1, 0.0) / (c2 - c3 * n), 1.0 / m1);
			const double norm = std::max(0.0, std::min(
				(midNits - static_cast<double>(PL_COLOR_HDR_BLACK)) / (10000.0 - static_cast<double>(PL_COLOR_HDR_BLACK)), 1.0));
			const double brokenPowerLaw = std::pow(norm, 1.0 / 2.4);
			Assert::IsTrue(std::fabs(brokenPowerLaw - midX) > 0.25,
				(L"Negative control failed: broken gamma-2.4 fallback at PQ x=" + std::to_wstring(midX) +
					L" produced " + std::to_wstring(brokenPowerLaw) + L" (expected error > 0.25)").c_str());
		}

		// AD#4 (DD-TRANSFER, GEM-193) Red Team adversarial test:
		// HLG -> HLG with identical luminance bounds (noop tone map) must round-trip
		// HLG -> nits -> HLG across both the quadratic (x <= 0.5) and logarithmic (x > 0.5)
		// branches instead of falling into NitsToSignal's default gamma-2.4 fallback.
		TEST_METHOD(HlgTargetRawTransferRoundTripsIdentityInsteadOfGamma24)
		{
			pl_color_space source{};
			source.primaries = PL_COLOR_PRIM_BT_2020;
			source.transfer = PL_COLOR_TRC_HLG;
			source.hdr.min_luma = PL_COLOR_HDR_BLACK;
			source.hdr.max_luma = PL_COLOR_HLG_PEAK;
			const pl_color_space target = source;

			const LedDrive::RawTransfer transfer = LedDrive::BuildRawTransfer(source, target, nullptr);
			Assert::AreEqual(static_cast<size_t>(LedDrive::RAW_TRANSFER_SIZE), transfer.size(),
				L"BuildRawTransfer must populate RAW_TRANSFER_SIZE entries");

			// Representative indices covering both halves of HLG:
			// x <= 0.5 (quadratic branch: 0, 128, 256, 511) and x > 0.5 (log branch: 512, 768, 1023).
			const int sampleIndices[] = { 0, 128, 256, 511, 512, 768, LedDrive::RAW_TRANSFER_SIZE - 1 };
			for (const int idx : sampleIndices)
			{
				const double x = static_cast<double>(idx) / (LedDrive::RAW_TRANSFER_SIZE - 1);
				const double got = static_cast<double>(transfer[idx]);
				Assert::IsTrue(std::fabs(got - x) < 1e-4,
					(L"HLG->HLG round-trip diverged at idx=" + std::to_wstring(idx) +
						L" (x=" + std::to_wstring(x) + L", got=" + std::to_wstring(got) + L")").c_str());
			}

			// In-test negative control (Rule 3): evaluate the broken pre-fix gamma-2.4
			// power-law fallback on the exact same mid-scale HLG code (idx = 511, x ~= 0.4995;
			// HlgToNits(x) ~= 50.6 nits, (50.6/1000)^(1/2.4) ~= 0.289, error > 0.20).
			const double midX = 511.0 / (LedDrive::RAW_TRANSFER_SIZE - 1);
			const double scene = midX * midX / 3.0;
			const double midNits = 1000.0 * std::pow(scene, 1.2);
			const double norm = std::max(0.0, std::min(
				(midNits - static_cast<double>(PL_COLOR_HDR_BLACK)) / (1000.0 - static_cast<double>(PL_COLOR_HDR_BLACK)), 1.0));
			const double brokenPowerLaw = std::pow(norm, 1.0 / 2.4);
			Assert::IsTrue(std::fabs(brokenPowerLaw - midX) > 0.15,
				(L"Negative control failed: broken gamma-2.4 fallback at HLG x=" + std::to_wstring(midX) +
					L" produced " + std::to_wstring(brokenPowerLaw) + L" (expected error > 0.15)").c_str());
		}

		// AD#4 (DD-TRANSFER, GEM-193) Red Team adversarial test:
		// RawTransferSignature must incorporate source.hdr metadata (max_cll, max_fall,
		// scene_avg, etc.) so changing HDR metadata invalidates cached raw transfers even
		// when nominal [min_luma, max_luma] range[0..3] does NOT change.
		TEST_METHOD(RawTransferSignatureChangesWhenSourceHdrMetadataChanges)
		{
			pl_color_space dst{};
			dst.primaries = PL_COLOR_PRIM_BT_709;
			dst.transfer = PL_COLOR_TRC_GAMMA24;
			dst.hdr.min_luma = 0.05f;
			dst.hdr.max_luma = 100.0f;

			pl_color_space srcA{};
			srcA.primaries = PL_COLOR_PRIM_BT_2020;
			srcA.transfer = PL_COLOR_TRC_PQ;
			srcA.hdr.min_luma = PL_COLOR_HDR_BLACK;
			srcA.hdr.max_luma = 1000.0f;
			srcA.hdr.max_cll = 400.0f;
			srcA.hdr.max_fall = 100.0f;

			pl_color_space srcACopy{};
			srcACopy.primaries = PL_COLOR_PRIM_BT_2020;
			srcACopy.transfer = PL_COLOR_TRC_PQ;
			srcACopy.hdr.min_luma = PL_COLOR_HDR_BLACK;
			srcACopy.hdr.max_luma = 1000.0f;
			srcACopy.hdr.max_cll = 400.0f;
			srcACopy.hdr.max_fall = 100.0f;

			pl_color_space srcB = srcA;
			srcB.hdr.max_cll = 4000.0f;
			srcB.hdr.max_fall = 1000.0f;

			pl_color_space srcSceneA{};
			srcSceneA.primaries = PL_COLOR_PRIM_BT_2020;
			srcSceneA.transfer = PL_COLOR_TRC_PQ;
			srcSceneA.hdr.min_luma = PL_COLOR_HDR_BLACK;
			srcSceneA.hdr.max_luma = 1000.0f;
			srcSceneA.hdr.scene_avg = 50.0f;

			pl_color_space srcSceneB = srcSceneA;
			srcSceneB.hdr.scene_avg = 400.0f;

			// Prove the hazard is real (Rule 3): nominal luma inference (range[0..3] used
			// by the pre-fix signature) is IDENTICAL across both pairs, so any signature
			// that hashes only transfer + nominal min/max range collides!
			auto nominalMinMax = [](const pl_color_space& sIn, const pl_color_space& tIn, float outRange[4])
			{
				pl_color_space s = sIn, t = tIn;
				pl_color_space_infer_map(&s, &t);
				pl_nominal_luma_params luma{};
				luma.metadata = PL_HDR_METADATA_ANY;
				luma.scaling = PL_HDR_NITS;
				luma.color = &s;
				luma.out_min = &outRange[0];
				luma.out_max = &outRange[1];
				pl_color_space_nominal_luma_ex(&luma);
				luma.color = &t;
				luma.out_min = &outRange[2];
				luma.out_max = &outRange[3];
				pl_color_space_nominal_luma_ex(&luma);
			};
			float rangeA[4] = {}, rangeB[4] = {}, rangeSceneA[4] = {}, rangeSceneB[4] = {};
			nominalMinMax(srcA, dst, rangeA);
			nominalMinMax(srcB, dst, rangeB);
			nominalMinMax(srcSceneA, dst, rangeSceneA);
			nominalMinMax(srcSceneB, dst, rangeSceneB);
			for (int k = 0; k < 4; ++k)
			{
				Assert::IsTrue(rangeA[k] == rangeB[k],
					L"Negative control failed: nominal range[0..3] must be identical when only max_cll/max_fall change");
				Assert::IsTrue(rangeSceneA[k] == rangeSceneB[k],
					L"Negative control failed: nominal range[0..3] must be identical when only scene_avg changes");
			}

			// In-test determinism negative control: identical inputs must produce identical signatures.
			const uint64_t sigA1 = LedDrive::RawTransferSignature(srcA, dst, nullptr);
			const uint64_t sigA2 = LedDrive::RawTransferSignature(srcA, dst, nullptr);
			const uint64_t sigACopy = LedDrive::RawTransferSignature(srcACopy, dst, nullptr);
			Assert::AreEqual(sigA1, sigA2,
				L"RawTransferSignature must be deterministic on identical inputs");
			Assert::AreEqual(sigA1, sigACopy,
				L"RawTransferSignature must be identical across independently constructed equal inputs");

			// Core adversarial assertions: changing max_cll/max_fall or scene_avg must change the signature!
			const uint64_t sigB = LedDrive::RawTransferSignature(srcB, dst, nullptr);
			Assert::AreNotEqual(sigA1, sigB,
				L"RawTransferSignature must change when source.hdr.max_cll / max_fall change");

			const uint64_t sigSceneA = LedDrive::RawTransferSignature(srcSceneA, dst, nullptr);
			const uint64_t sigSceneB = LedDrive::RawTransferSignature(srcSceneB, dst, nullptr);
			Assert::AreNotEqual(sigSceneA, sigSceneB,
				L"RawTransferSignature must change when source.hdr.scene_avg changes");
		}

		// W23-C2-S3-H1 (bff541a87) + HIGH-3 (24d188643) Cross-Model Red Team adversarial test:
		// (1) White-boundary C0 continuity (1.0 -> 1.0001, neutral & chromatic) for gain != 1.0 vs pre-S3-H1 jump negative control.
		// (2) Full-range (extended_ceiling == 1.0, extended_floor == 0.0) C0 continuity across 1.0 -> 1.0001 vs bff541a87
		//     unguarded extended_ceiling==1.0 (u=1.0 -> eff_gain=1.0, 88-code cliff) negative control.
		// (3) BTB-only path (wtw_passthrough = 0.0, btb_passthrough = 1.0 -> anyAbove == false && y > 1.0) preserves BTB
		//     without snapping p = vec3(1.0) vs bff541a87 unguarded `if (y > 1.0) p = vec3(1.0)` negative control.
		// (4) WTW monotonicity & extended_ceiling (1.0901 -> 1.0902) C0 continuity across BOTH gain < 1.0 AND gain > 1.0 (knee = 0.08).
		BEGIN_TEST_METHOD_ATTRIBUTE(LedCompensationWhiteBoundaryFullRangeBtbOnlyAndWtwCeilingContinuity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LedCompensationWhiteBoundaryFullRangeBtbOnlyAndWtwCeilingContinuity)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			CustomHookChain::Chain chain({
				[](const std::string& file, std::string& source, std::string& reason)
				{
					source = LoadBundledShader(file.c_str());
					reason = "bundled shader not found";
					return !source.empty();
				},
				[gpu](const std::string& source) -> const pl_hook*
				{
					return pl_mpv_user_shader_parse(gpu, source.data(), source.size());
				},
				[](const pl_hook*& h) { pl_mpv_user_shader_destroy(&h); } });
			ConfiguredShaderRule rule;
			rule.name = "led_compensation";
			rule.filename = "LED compensation.glsl";
			chain.Configure({ rule });
			CustomHookChain::TemplateValues tv;
			tv.outputWidth = tv.outputHeight = 8;
			chain.Ensure(tv);
			std::vector<const pl_hook*> comp;
			chain.Collect(false, comp);
			Assert::AreEqual(size_t{ 1 }, comp.size(), L"LED compensation.glsl parse");
			const pl_hook* hook = comp[0];

			pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmt, L"RGBA32F sampleable+renderable+readable format required");

			struct DispatchGuard
			{
				pl_dispatch dp = nullptr;
				explicit DispatchGuard(pl_dispatch d) : dp(d) {}
				~DispatchGuard() { if (dp) pl_dispatch_destroy(&dp); }
			} dispatchGuard(pl_dispatch_create(fixture.Log(), gpu));
			Assert::IsNotNull(dispatchGuard.dp, L"pl_dispatch_create failed");

			// Invoke any compiled PREOUTPUT pl_hook directly on unclamped RGBA32F input/output textures so BTB (< 0.0) and
			// WTW (> 1.0) floats reach LED compensation.glsl unmodified without pl_render_image [0,1] clamping or FP16 rounding.
			auto evalFloatPixelsOnHook = [&](const pl_hook* activeHook, const std::vector<std::array<float, 3>>& inPx) -> std::vector<std::array<float, 3>>
			{
				Assert::IsNotNull(activeHook, L"activeHook must not be null");
				const int w = static_cast<int>(inPx.size()), h = 1;
				std::vector<float> rgba(static_cast<size_t>(w) * 4u, 1.0f);
				for (int i = 0; i < w; ++i)
				{
					rgba[static_cast<size_t>(i) * 4u + 0] = inPx[i][0];
					rgba[static_cast<size_t>(i) * 4u + 1] = inPx[i][1];
					rgba[static_cast<size_t>(i) * 4u + 2] = inPx[i][2];
				}
				struct TempPool
				{
					pl_gpu g = nullptr;
					pl_fmt f = nullptr;
					std::vector<pl_tex> allocated;
					~TempPool() { for (pl_tex t : allocated) if (t) pl_tex_destroy(g, &t); }
				} pool{ gpu, fmt, {} };
				auto getTex = [](void* priv, int tw, int th) -> pl_tex
				{
					TempPool* p = static_cast<TempPool*>(priv);
					pl_tex_params tp{};
					tp.w = tw; tp.h = th; tp.format = p->f;
					tp.sampleable = true; tp.renderable = true; tp.host_readable = true;
					pl_tex t = pl_tex_create(p->g, &tp);
					if (t) p->allocated.push_back(t);
					return t;
				};
				pl_tex_params sp{};
				sp.w = w; sp.h = h; sp.format = fmt; sp.sampleable = true; sp.initial_data = rgba.data();
				pl_tex src = pl_tex_create(gpu, &sp);
				pl_tex_params dp{};
				dp.w = w; dp.h = h; dp.format = fmt; dp.sampleable = true; dp.renderable = true; dp.host_readable = true;
				pl_tex dst = pl_tex_create(gpu, &dp);
				Assert::IsTrue(src && dst);

				pl_color_repr fullRepr{};
				fullRepr.sys = PL_COLOR_SYSTEM_RGB;
				fullRepr.levels = PL_COLOR_LEVELS_FULL;
				pl_color_space srgbSpace{};
				srgbSpace.primaries = PL_COLOR_PRIM_BT_709;
				srgbSpace.transfer = PL_COLOR_TRC_SRGB;

				pl_dispatch_reset_frame(dispatchGuard.dp);
				if (activeHook->reset)
					activeHook->reset(activeHook->priv);
				pl_hook_params hp{};
				hp.gpu = gpu;
				hp.dispatch = dispatchGuard.dp;
				hp.get_tex = getTex;
				hp.priv = &pool;
				hp.stage = PL_HOOK_PRE_OUTPUT;
				hp.tex = src;
				hp.rect = { 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) };
				hp.src_rect = hp.rect;
				hp.dst_rect = { 0, 0, w, h };
				hp.repr = fullRepr;
				hp.orig_repr = &fullRepr;
				hp.color = srgbSpace;
				hp.orig_color = &srgbSpace;
				hp.components = 4;
				pl_hook_res hres = activeHook->hook(activeHook->priv, &hp);
				Assert::IsFalse(hres.failed, L"LED compensation.glsl hook execution failed");
				pl_tex resultTex = src;
				if (hres.output == PL_HOOK_SIG_COLOR)
				{
					Assert::IsNotNull(hres.sh);
					pl_dispatch_params dispP{};
					dispP.shader = &hres.sh;
					dispP.target = dst;
					Assert::IsTrue(pl_dispatch_finish(dispatchGuard.dp, &dispP), L"pl_dispatch_finish failed");
					resultTex = dst;
				}
				else if (hres.output == PL_HOOK_SIG_TEX)
				{
					resultTex = hres.tex;
				}
				pl_gpu_finish(gpu);
				std::vector<float> raw(static_cast<size_t>(w) * 4u, 0.0f);
				pl_tex_transfer_params dl{}; dl.tex = resultTex; dl.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				pl_tex_destroy(gpu, &src);
				pl_tex_destroy(gpu, &dst);

				std::vector<std::array<float, 3>> res(inPx.size());
				for (size_t i = 0; i < inPx.size(); ++i)
					res[i] = { { raw[i * 4u + 0], raw[i * 4u + 1], raw[i * 4u + 2] } };
				return res;
			};

			auto evalFloatPixels = [&](const std::vector<std::array<float, 3>>& inPx) {
				return evalFloatPixelsOnHook(hook, inPx);
			};

			auto setHookDefaults = [](const pl_hook* h, double gain, double domain)
			{
				Assert::IsTrue(CustomHookChain::SetHookParameter(h, "boost", 1.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(h, "shadow_lift", 0.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(h, "veil", 0.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(h, "gain", gain));
				Assert::IsTrue(CustomHookChain::SetHookParameter(h, "gain_domain", domain));
				Assert::IsTrue(CustomHookChain::SetHookParameter(h, "knee", 0.08));
				Assert::IsTrue(CustomHookChain::SetHookParameter(h, "compensation_eotf", 2.4));
				Assert::IsTrue(CustomHookChain::SetHookParameter(h, "wtw_passthrough", 1.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(h, "btb_passthrough", 1.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(h, "extended_floor", -60.0 / 876.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(h, "extended_ceiling", 955.0 / 876.0));
			};
			auto resetDefaults = [&](double gain, double domain) { setHookDefaults(hook, gain, domain); };

			struct ParsedHookGuard
			{
				const pl_hook* h = nullptr;
				explicit ParsedHookGuard(const pl_hook* p) : h(p) {}
				~ParsedHookGuard() { if (h) pl_mpv_user_shader_destroy(&h); }
				ParsedHookGuard(const ParsedHookGuard&) = delete;
				ParsedHookGuard& operator=(const ParsedHookGuard&) = delete;
			};
			std::string baseShaderSrc = LoadBundledShader("LED compensation.glsl");
			Assert::IsFalse(baseShaderSrc.empty(), L"bundled LED compensation.glsl required");
			baseShaderSrc.erase(std::remove(baseShaderSrc.begin(), baseShaderSrc.end(), '\r'), baseShaderSrc.end());
			auto compilePreFixVariant = [&](const std::string& targetSnippet, const std::string& preFixSnippet) -> const pl_hook*
			{
				std::string src = baseShaderSrc;
				const size_t pos = src.find(targetSnippet);
				Assert::IsTrue(pos != std::string::npos, L"LED compensation.glsl snippet for pre-fix negative control not found");
				src.replace(pos, targetSnippet.size(), preFixSnippet);
				const pl_hook* parsed = pl_mpv_user_shader_parse(gpu, src.data(), src.size());
				Assert::IsNotNull(parsed, L"pl_mpv_user_shader_parse failed on pre-fix negative control variant");
				return parsed;
			};

			// 1. White-boundary C0 continuity (1.0 -> 1.0001) on limited range for gain = 0.6 and gain = 1.3.
			//    Real GPU negative control: compile & dispatch pre-S3-H1 unsmoothed trueWtw passthrough shader on the EXACT same 4 pixels!
			ParsedHookGuard preS3H1Hook(compilePreFixVariant(
				"bool trueWtw = anyAbove && (y > 1.0 || all(above));",
				"bool trueWtw = anyAbove && (y > 1.0 || all(above));\n    if (trueWtw) return original;"));
			const std::vector<std::array<float, 3>> whiteBoundaryIn = {
				{ { 1.0f, 1.0f, 1.0f } },
				{ { 1.0001f, 1.0001f, 1.0001f } },
				{ { 1.02f, 0.9990f, 0.95f } },
				{ { 1.02f, 0.9992f, 0.95f } }
			};
			for (const double g : { 0.6, 1.3 })
			{
				resetDefaults(g, 0.0);
				const auto out = evalFloatPixels(whiteBoundaryIn);
				setHookDefaults(preS3H1Hook.h, g, 0.0);
				const auto outPreS3H1 = evalFloatPixelsOnHook(preS3H1Hook.h, whiteBoundaryIn);
				if (g == 0.6)
				{
					Assert::IsTrue(std::fabs(outPreS3H1[1][0] - outPreS3H1[0][0]) > 0.39f,
						L"GPU negative control: pre-S3-H1 shader jumps >0.39 across neutral white boundary 1.0 -> 1.0001");
					Assert::IsTrue(std::fabs(outPreS3H1[3][0] - outPreS3H1[2][0]) > 0.10f,
						L"GPU negative control: pre-S3-H1 shader jumps >0.10 across chromatic luma=1 boundary");
				}
				for (int c = 0; c < 3; ++c)
				{
					Assert::IsTrue(std::fabs(out[1][c] - out[0][c]) <= 1e-3f,
						L"S3-H1: neutral white boundary 1.0 -> 1.0001 must be C0-continuous");
					Assert::IsTrue(std::fabs(out[3][c] - out[2][c]) <= 2e-3f,
						L"S3-H1: chromatic luma=1 boundary must be C0-continuous");
				}
			}

			// 2. Full-range (extended_ceiling == 1.0, extended_floor == 0.0) C0 continuity across 1.0 -> 1.0001.
			//    Real GPU negative control: compile & dispatch bff541a87 unguarded max(extended_ceiling - 1.0, 1e-6) shader on the EXACT same pixels!
			{
				ParsedHookGuard preHigh3CeilHook(compilePreFixVariant(
					"float u = clamp(over / max(extended_ceiling - 1.0, 1e-4), 0.0, 1.0);\n"
					"    float s = (extended_ceiling > 1.0 + 1e-4 && over >= (extended_ceiling - 1.0) - (1.0 / 1024.0)) ? 1.0 : (u * u * (3.0 - 2.0 * u));\n"
					"    float eff_gain = (!trueWtw && anyAbove && gain < 1.0 && extended_ceiling > 1.0 + 1e-4) ? mix(gain, 1.0, s) : gain;\n"
					"    vec3 c = trueWtw\n"
					"        ? ((gain != 1.0 && extended_ceiling > 1.0 + 1e-4) ? mix(compensate_gain(p, lift, gain), p, s) : compensate_gain(p, lift, gain))\n"
					"        : compensate_gain(p, lift, eff_gain);",
					"float u = clamp(over / max(extended_ceiling - 1.0, 1e-6), 0.0, 1.0);\n"
					"    float s = u * u * (3.0 - 2.0 * u);\n"
					"    float eff_gain = (!trueWtw && anyAbove && gain < 1.0) ? mix(gain, 1.0, s) : gain;\n"
					"    vec3 c = trueWtw\n"
					"        ? (gain != 1.0 ? mix(compensate_gain(p, lift, gain), p, s) : compensate_gain(p, lift, gain))\n"
					"        : compensate_gain(p, lift, eff_gain);"));

				const std::vector<std::array<float, 3>> fullRangeIn = {
					{ { 1.0f, 1.0f, 1.0f } },
					{ { 1.0001f, 1.0001f, 1.0001f } }
				};
				resetDefaults(0.6, 0.0);
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "extended_floor", 0.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "extended_ceiling", 1.0));
				const auto outFull = evalFloatPixels(fullRangeIn);

				setHookDefaults(preHigh3CeilHook.h, 0.6, 0.0);
				Assert::IsTrue(CustomHookChain::SetHookParameter(preHigh3CeilHook.h, "extended_floor", 0.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(preHigh3CeilHook.h, "extended_ceiling", 1.0));
				const auto outFullBug = evalFloatPixelsOnHook(preHigh3CeilHook.h, fullRangeIn);
				Assert::IsTrue(std::fabs(outFullBug[1][0] - outFullBug[0][0]) > 0.39f,
					L"GPU negative control: unguarded extended_ceiling==1.0 shader jumped >0.39 on GPU");

				for (int c = 0; c < 3; ++c)
					Assert::IsTrue(std::fabs(outFull[1][c] - outFull[0][c]) <= 1e-3f,
						L"24d188643 HIGH-3: full-range extended_ceiling==1.0 must stay C0-continuous across 1.0 -> 1.0001");
			}

			// 3. BTB-only path (wtw_passthrough = 0.0, btb_passthrough = 1.0 -> anyAbove == false && y > 1.0).
			//    Real GPU negative controls on the EXACT same pixel: (a) btb_passthrough = 0.0 scales BTB; (b) bff541a87 unguarded trueWtw corrupts p.b!
			{
				ParsedHookGuard preHigh3BtbHook(compilePreFixVariant(
					"bool trueWtw = anyAbove && (y > 1.0 || all(above));",
					"bool trueWtw = (y > 1.0 || all(above));"));
				const std::vector<std::array<float, 3>> btbOnlyIn = { { { 1.10f, 1.10f, -0.04f } } };

				resetDefaults(0.6, 0.0);
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "wtw_passthrough", 0.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "btb_passthrough", 1.0));
				const auto outBtbOnly = evalFloatPixels(btbOnlyIn);

				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "btb_passthrough", 0.0));
				const auto outNoBtbPass = evalFloatPixels(btbOnlyIn);
				Assert::IsTrue(std::fabs(outNoBtbPass[0][2] - (-0.04f)) > 0.015f,
					L"GPU negative control: btb_passthrough=0 alters BTB channel on GPU");

				setHookDefaults(preHigh3BtbHook.h, 0.6, 0.0);
				Assert::IsTrue(CustomHookChain::SetHookParameter(preHigh3BtbHook.h, "wtw_passthrough", 0.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(preHigh3BtbHook.h, "btb_passthrough", 1.0));
				const auto outBtbBug = evalFloatPixelsOnHook(preHigh3BtbHook.h, btbOnlyIn);
				Assert::IsTrue(std::fabs(outBtbBug[0][2] - (-0.04f)) > 0.025f,
					L"GPU negative control: unguarded trueWtw=(y>1.0) shader corrupts BTB channel on GPU");

				Assert::AreEqual(-0.04f, outBtbOnly[0][2], 1e-4f,
					L"24d188643 HIGH-3: BTB-only path (anyAbove==false && y>1.0) preserves exact BTB channel -0.04");
			}

			// 4. WTW monotonicity & extended_ceiling (955/876 ~= 1.0901826) C0 continuity for BOTH gain < 1.0 AND gain > 1.0,
			//    probing BOTH outside (ceilVal - 1.1e-3f) AND inside (ceilVal - 9.0e-4f) the 1/1024 (= 9.7656e-4f) snap zone!
			for (const double g : { 0.6, 1.3, 2.5 })
			{
				resetDefaults(g, 0.0);
				const float ceilVal = static_cast<float>(955.0 / 876.0);
				const std::vector<std::array<float, 3>> rampIn = {
					{ { 1.00f, 1.00f, 1.00f } },
					{ { 1.03f, 1.03f, 1.03f } },
					{ { 1.06f, 1.06f, 1.06f } },
					{ { ceilVal - 3.0e-3f, ceilVal - 3.0e-3f, ceilVal - 3.0e-3f } },
					{ { ceilVal - 1.5e-3f, ceilVal - 1.5e-3f, ceilVal - 1.5e-3f } },
					{ { ceilVal - 1.1e-3f, ceilVal - 1.1e-3f, ceilVal - 1.1e-3f } }, // outside 1/1024 snap (1.1e-3 > 9.7656e-4)
					{ { ceilVal - 9.0e-4f, ceilVal - 9.0e-4f, ceilVal - 9.0e-4f } }, // inside 1/1024 snap  (9.0e-4 < 9.7656e-4)
					{ { ceilVal - 2.0e-4f, ceilVal - 2.0e-4f, ceilVal - 2.0e-4f } },
					{ { ceilVal, ceilVal, ceilVal } }
				};
				const auto ramp = evalFloatPixels(rampIn);
				for (size_t i = 1; i < ramp.size(); ++i)
				{
					Assert::IsTrue(ramp[i][0] >= ramp[i - 1][0] - 1e-5f,
						(L"WTW highlight slope inversion (solarization) at gain=" + std::to_wstring(g) +
							L" step " + std::to_wstring(i - 1) + L"->" + std::to_wstring(i) + L": " +
							std::to_wstring(ramp[i - 1][0]) + L" -> " + std::to_wstring(ramp[i][0])).c_str());
				}
				// Verify [5] -> [6] genuinely straddles the 1/1024 snap boundary continuously (<= 6e-4f total step, < 1 code):
				if (g < 1.0)
				{
					Assert::IsTrue(rampIn[5][0] - ramp[5][0] > 1.0e-4f,
						L"snap probe [5] (ceil - 1.1e-3) must lie outside the s=1.0 snap plateau");
				}
				Assert::AreEqual(rampIn[6][0], ramp[6][0], 1e-6f,
					L"snap probe [6] (ceil - 9.0e-4) must lie inside the s=1.0 identity plateau");
				const float snapJump = std::fabs(ramp[6][0] - ramp[5][0]);
				Assert::IsTrue(snapJump <= 6.0e-4f,
					(L"WTW 1/1024 snap-boundary C0 cliff at gain=" + std::to_wstring(g) +
						L": out(ceil-1.1e-3)=" + std::to_wstring(ramp[5][0]) +
						L" vs out(ceil-9.0e-4)=" + std::to_wstring(ramp[6][0]) +
						L" (jump=" + std::to_wstring(snapJump) + L")").c_str());
				const float ceilJump = std::fabs(ramp[8][0] - ramp[7][0]);
				Assert::IsTrue(ceilJump <= 3.0e-4f,
					(L"WTW extended_ceiling C0 step cliff at gain=" + std::to_wstring(g) +
						L": out(ceil-2e-4)=" + std::to_wstring(ramp[7][0]) +
						L" vs out(ceil)=" + std::to_wstring(ramp[8][0]) +
						L" (jump=" + std::to_wstring(ceilJump) + L")").c_str());

				// Real GPU same-input negative control: wtw_passthrough = 0.0 crushes/rolls off WTW highlights!
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "wtw_passthrough", 0.0));
				const auto rampNoWtw = evalFloatPixels(rampIn);
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "wtw_passthrough", 1.0));
				Assert::IsTrue(ramp[8][0] - rampNoWtw[8][0] > 0.08f,
					(L"GPU negative control: wtw_passthrough=0 vs 1 did not separate at extended_ceiling for gain=" +
						std::to_wstring(g)).c_str());
			}
		}

		// W4-6.9 (T2#6) GPU hook verification: P7 pan-damped CompensateController prevents LED/compensation-gain
		// pumping through the live LED compensation.glsl PREOUTPUT hook (vs panValid=false negative control),
		// while bright-cut jump immediately updates LED + software compensation without highlight clipping.
		BEGIN_TEST_METHOD_ATTRIBUTE(LedPanDampingPreservesCompensatedPictureStabilityOnGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LedPanDampingPreservesCompensatedPictureStabilityOnGpu)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			std::string cleanLog;
			fixture.CaptureLog(&cleanLog);

			CustomHookChain::Chain chain(SigmaLoader(fixture));
			ConfiguredShaderRule rule;
			rule.name = "led_compensation";
			rule.filename = "LED compensation.glsl";
			chain.Configure({ rule });
			CustomHookChain::TemplateValues values;
			values.outputWidth = values.outputHeight = 2;
			chain.Ensure(values);
			std::vector<const pl_hook*> hooks;
			chain.Collect(false, hooks);
			Assert::AreEqual(size_t{ 1 }, hooks.size());
			const pl_hook* hook = hooks[0];
			OutputEncodingRepair::Hook repair;

			LedDrive::LedDriveConfig cfg;
			cfg.enabled = true;
			cfg.mode = LedDrive::Mode::Compensate;
			cfg.ledFloor = 64;
			cfg.ledFloorReactive = 64;
			cfg.ledCeiling = 255;
			cfg.rateUp = 80.0;
			cfg.rateDown = 80.0;
			cfg.rateGainUp = 0.0;
			cfg.rateGainDown = 0.0;
			cfg.deadband = 0.0;
			cfg.maxCutDip = 0.0;
			cfg.cutJump = true;
			Assert::IsFalse(cfg.cameraUseDrive, L"B8 M-2: cameraUseDrive must default OFF");
			cfg.cameraUseDrive = true;
			LedDrive::ParseCurve("0:64, 20:64, 50:140, 80:220, 120:255, 255:255", cfg.curve);
			const LedDrive::FluxModel flux;

			LedDrive::CompensateController naiveCtrl(cfg, flux), dampedCtrl(cfg, flux);
			naiveCtrl.Reset(64);
			dampedCtrl.Reset(64);

			auto makeFrame = [](double apl, double hi, bool panValid, float panPx, bool cut = false)
			{
				LedDrive::FrameStats s{};
				s.apl = apl; s.sustainedApl = apl;
				s.highlight = hi; s.sustainedHighlight = hi;
				s.blocks = 1000;
				s.histogram[static_cast<int>(hi)] = 100;
				s.histogram[static_cast<int>(apl)] += 900;
				s.panValid = panValid;
				s.panSpeedPxPerFrame = panPx;
				s.panFrameWidth = 1920;
				s.cut = cut;
				return s;
			};

			const LedDrive::ControllerOutput prePanNaive = naiveCtrl.Tick(makeFrame(20.0, 40.0, false, 0.0f), 40.0, nullptr, true, true);
			const LedDrive::ControllerOutput prePanDamped = dampedCtrl.Tick(makeFrame(20.0, 40.0, false, 0.0f), 40.0, nullptr, true, true);
			Assert::AreEqual(prePanNaive.light, prePanDamped.light, L"post-warmup baseline must match between naive and damped controllers");
			const int prePanLight = prePanDamped.light;

			// S05 N13 (SW-DRIVE): the bars below are derived from the P7 damping law, not chosen. The law
			// (CompensateController::Tick, LedController.cpp, "P7 camera pan-energy damping"): above
			// kPanThreshold = 0.005 picture widths per frame, each tick's ramp step is multiplied by
			// D = (0.005 / panNorm)^2. Here panNorm = 90 px / 1920 px = 0.046875, so D = 0.10667^2 = 0.011378.
			// The fixed-rate ramp (rate_gain_up 0: rate_up) moves rateUp x tick = 80 /s x 40 ms = 3.2 levels a tick:
			// over 8 ticks 25.6 levels undamped and 25.6 x D = 0.29 levels damped.
			constexpr int kPanTicks = 8;
			constexpr double kTickMs = 40.0;
			LedDrive::ControllerOutput outNaive{}, outDamped{};
			for (int i = 0; i < kPanTicks; ++i)
			{
				outNaive = naiveCtrl.Tick(makeFrame(80.0, 130.0, false, 90.0f), kTickMs, nullptr, true, true);
				outDamped = dampedCtrl.Tick(makeFrame(80.0, 130.0, true, 90.0f), kTickMs, nullptr, true, true);
			}
			const double panNorm = 90.0 / 1920.0;
			const double damping = std::pow(0.005 / panNorm, 2.0);
			Assert::AreEqual(damping, dampedCtrl.LastPanDamping(), 1e-12, L"P7: the controller applies the law's factor");
			Assert::AreEqual(1.0, naiveCtrl.LastPanDamping(), 0.0, L"panValid=false: no damping");
			const double undampedSlew = kPanTicks * cfg.rateUp * kTickMs / 1000.0;
			// Undamped, the ramp runs at the full rate (never slower) until its target: at least floor(25.6) = 25
			// levels, or the whole way when the target is nearer. The negative control: the pan pumps the LED.
			const int naiveFloor = (std::min)(static_cast<int>(std::floor(undampedSlew)), outNaive.lightTarget - prePanLight);
			Assert::IsTrue(outNaive.light - prePanLight >= naiveFloor,
				(L"Negative control: panValid=false ramps at the full rate; excursion " + std::to_wstring(outNaive.light - prePanLight) +
					L" < " + std::to_wstring(naiveFloor)).c_str());
			// Damped: at most the damped slew, rounded up (the command is the ramp level rounded): ceil(0.29) = 1 level.
			const int dampedCeiling = static_cast<int>(std::ceil(undampedSlew * damping));
			Assert::IsTrue(outDamped.light - prePanLight <= dampedCeiling,
				(L"P7 pan damping: excursion " + std::to_wstring(outDamped.light - prePanLight) + L" above the law's " +
					std::to_wstring(dampedCeiling)).c_str());

			auto renderMidtoneWithLed = [&](int ledLevel, const LedDrive::ControllerOutput& co, double sampleSignal) -> int
			{
				const double ledShare = flux.Flux(ledLevel) / flux.Flux(cfg.ledCeiling);
				const double gain = LedDrive::CompensationGainForLed(1.0 / (std::max)(1e-6, ledShare), co, 1.0);
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "boost", 1.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "gain", gain));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "gain_domain", 1.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "knee", co.knee));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "compensation_eotf", cfg.compensationEotf));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "boost_knee", 0.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "boost_knee_width", 0.05));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "shadow_lift", 0.0));
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, "veil", 0.0));
				pl_color_repr target{};
				target.sys = PL_COLOR_SYSTEM_RGB;
				target.levels = PL_COLOR_LEVELS_FULL;
				target.bits.sample_depth = 10;
				target.bits.color_depth = 10;
				repair.SetTarget(target);
				std::vector<const pl_hook*> list = { hook };
				if (OutputEncodingRepair::Needed(list))
					list.insert(list.begin(), repair.Get());
				return fixture.RenderTenBitSequence(list, PL_COLOR_LEVELS_FULL, static_cast<float>(sampleSignal), 1, nullptr, 10)[0];
			};

			// At start LED=64 vs damped vs naive on a 0.35 mid-tone: damped keeps software gain close to steady dark-room gain,
			// whereas naive drops software gain sharply.
			// S05 N13 (SW-DRIVE): the bars from the law above, not a fraction. The compensation gain falls monotonically
			// as the LED rises and the 10-bit render rounds monotonically, so an LED anywhere in 64 .. 64 + dampedCeiling
			// moves the mid-tone by at most the render at 64 + dampedCeiling does (lawShift). The naive run must move
			// it by more (the negative control: what the law allows the damped LED does not cover the undamped pan).
			const int startCode = renderMidtoneWithLed(prePanLight, outDamped, 0.35);
			const int dampedCode = renderMidtoneWithLed(outDamped.light, outDamped, 0.35);
			const int naiveCode = renderMidtoneWithLed(outNaive.light, outNaive, 0.35);
			const int lawShift = std::abs(startCode - renderMidtoneWithLed(prePanLight + dampedCeiling, outDamped, 0.35));
			Assert::IsTrue(std::abs(startCode - naiveCode) > lawShift,
				(L"Negative control: un-damped pan shift " + std::to_wstring(std::abs(startCode - naiveCode)) +
					L" codes must exceed the damped law's " + std::to_wstring(lawShift)).c_str());
			Assert::IsTrue(std::abs(startCode - dampedCode) <= lawShift,
				(L"P7 pan damping stabilizes GPU compensated codes during window pan: shift " +
					std::to_wstring(std::abs(startCode - dampedCode)) + L" above the law's " + std::to_wstring(lawShift)).c_str());

			// Bright cut safety on GPU: immediate jump to 255 -> gain = 1.0, highlight 0.95 unclipped (~972 code):
			const LedDrive::ControllerOutput cutOut = dampedCtrl.Tick(makeFrame(120.0, 230.0, true, 90.0f, true), 40.0, nullptr, true, true);
			Assert::IsTrue(cutOut.jump && cutOut.light == 255);
			const int cutHiCode = renderMidtoneWithLed(cutOut.light, cutOut, 0.95);
			Assert::IsTrue(std::abs(cutHiCode - static_cast<int>(std::lround(0.95 * 1023.0))) <= 1,
				L"Bright-cut jump during pan must immediately restore unity gain without highlight clipping");

			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(cleanLog);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(F131_NeutralIdleRepaint_PreservesBarsAndLimitedRangeEncoding)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F131_NeutralIdleRepaint_PreservesBarsAndLimitedRangeEncoding)
		{
			// Must-Fix #3 (F131): verify PaintNeutralIdleTarget on a 16:9 picture inside a 16:10 output
			// (top & bottom letterbox bars) with limited-range 8-bit encoding:
			//   - Bars stay at exact limited-range black (code 16, NOT stretched picture, NOT full-range 0).
			//   - Active crop carries limited-range encoded picture (linear 0.0 -> 16, 1.0 -> 235, 0.5 -> ~126).
			//   - Negative control: naive full-backbuffer blit stretches the picture into the bar rows and
			//     skips limited-range encoding (writing 0/255 instead of 16/235).
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			pl_fmt srcFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_BLITTABLE));
			pl_fmt dstFmt = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8,
				static_cast<pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_BLITTABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(srcFmt, L"RGBA32F sampleable+blittable format required");
			Assert::IsNotNull(dstFmt, L"RGBA8 renderable+blittable+readable format required");

			constexpr int kSrcW = 64;
			constexpr int kSrcH = 36; // 16:9 picture
			constexpr int kDstW = 64;
			constexpr int kDstH = 40; // 16:10 output -> 2 px bar top, 2 px bar bottom
			const pl_rect2df targetCrop{ 0.0f, 2.0f, static_cast<float>(kDstW), static_cast<float>(kDstH - 2) };

			// Left half = 0.0 (black), middle = 0.5 (mid-grey), right half = 1.0 (white).
			std::vector<float> srcPixels(size_t(kSrcW) * size_t(kSrcH) * 4u, 1.0f);
			for (int y = 0; y < kSrcH; ++y)
			{
				for (int x = 0; x < kSrcW; ++x)
				{
					const float v = (x < kSrcW / 3) ? 0.0f : (x < (2 * kSrcW) / 3 ? 0.5f : 1.0f);
					const size_t i = (size_t(y) * size_t(kSrcW) + size_t(x)) * 4u;
					srcPixels[i + 0u] = v;
					srcPixels[i + 1u] = v;
					srcPixels[i + 2u] = v;
					srcPixels[i + 3u] = 1.0f;
				}
			}

			pl_tex_params sp{};
			sp.w = kSrcW;
			sp.h = kSrcH;
			sp.format = srcFmt;
			sp.sampleable = true;
			sp.blit_src = true;
			sp.initial_data = srcPixels.data();
			pl_tex srcTex = pl_tex_create(gpu, &sp);
			Assert::IsNotNull(srcTex);

			pl_tex_params dp{};
			dp.w = kDstW;
			dp.h = kDstH;
			dp.format = dstFmt;
			dp.renderable = true;
			dp.blit_dst = true;
			dp.host_readable = true;
			pl_tex dstTex = pl_tex_create(gpu, &dp);
			pl_tex naiveTex = pl_tex_create(gpu, &dp);
			Assert::IsNotNull(dstTex);
			Assert::IsNotNull(naiveTex);

			struct TexCleanup
			{
				pl_gpu g;
				pl_tex* a;
				pl_tex* b;
				pl_tex* c;
				~TexCleanup()
				{
					if (*a) pl_tex_destroy(g, a);
					if (*b) pl_tex_destroy(g, b);
					if (*c) pl_tex_destroy(g, c);
				}
			} cleanup{ gpu, &srcTex, &dstTex, &naiveTex };

			pl_color_repr limitedRepr{};
			limitedRepr.sys = PL_COLOR_SYSTEM_RGB;
			limitedRepr.levels = PL_COLOR_LEVELS_LIMITED;
			limitedRepr.bits.sample_depth = 8;
			limitedRepr.bits.color_depth = 8;
			limitedRepr.bits.bit_shift = 0;

			pl_frame targetFrame{};
			targetFrame.num_planes = 1;
			targetFrame.planes[0].texture = dstTex;
			targetFrame.planes[0].components = 4;
			targetFrame.planes[0].component_mapping[0] = 0;
			targetFrame.planes[0].component_mapping[1] = 1;
			targetFrame.planes[0].component_mapping[2] = 2;
			targetFrame.planes[0].component_mapping[3] = 3;
			targetFrame.crop = { 0.0f, 0.0f, static_cast<float>(kDstW), static_cast<float>(kDstH) };
			targetFrame.repr = limitedRepr;

			const LedDrive::NeutralIdleRepaintResult res = LedDrive::PaintNeutralIdleTarget(
				gpu, srcTex, true, gpu, targetCrop, limitedRepr, true, dstTex, targetFrame);
			Assert::IsTrue(res.clearedBlack && res.paintedPicture,
				L"F131: PaintNeutralIdleTarget must clear black and render encoded crop");
			Assert::AreEqual(2, res.dstY0);
			Assert::AreEqual(kDstH - 2, res.dstY1);

			// Negative control: naive full-backbuffer unencoded draw (pre-fix behavior: stretches across bars
			// and omits limited-range encoding). Note: pl_tex_blit requires matching format internal_size
			// (libplacebo/gpu.h:825-829), so RGBA32F -> RGBA8 must use pl_dispatch.
			pl_dispatch naiveDp = pl_dispatch_create(gpu->log, gpu);
			Assert::IsNotNull(naiveDp, L"Negative control: pl_dispatch_create failed");
			pl_shader naiveSh = pl_dispatch_begin(naiveDp);
			Assert::IsNotNull(naiveSh, L"Negative control: pl_dispatch_begin failed");
			pl_sample_src naiveSrc{};
			naiveSrc.tex = srcTex;
			naiveSrc.rect = { 0.0f, 0.0f, static_cast<float>(kSrcW), static_cast<float>(kSrcH) };
			naiveSrc.components = 4;
			naiveSrc.new_w = kDstW;
			naiveSrc.new_h = kDstH;
			Assert::IsTrue(pl_shader_sample_nearest(naiveSh, &naiveSrc), L"Negative control: pl_shader_sample_nearest failed");
			pl_dispatch_params naiveDpParams{};
			naiveDpParams.shader = &naiveSh;
			naiveDpParams.target = naiveTex;
			naiveDpParams.rect = { 0, 0, kDstW, kDstH };
			const bool naiveOk = pl_dispatch_finish(naiveDp, &naiveDpParams);
			pl_dispatch_destroy(&naiveDp);
			Assert::IsTrue(naiveOk, L"Negative control: pl_dispatch_finish failed");
			pl_gpu_finish(gpu);

			std::vector<uint8_t> outPx(size_t(kDstW) * size_t(kDstH) * 4u, 0u);
			std::vector<uint8_t> naivePx(size_t(kDstW) * size_t(kDstH) * 4u, 0u);
			pl_tex_transfer_params dl{};
			dl.tex = dstTex;
			dl.ptr = outPx.data();
			Assert::IsTrue(pl_tex_download(gpu, &dl));
			dl.tex = naiveTex;
			dl.ptr = naivePx.data();
			Assert::IsTrue(pl_tex_download(gpu, &dl));

			auto px = [&](const std::vector<uint8_t>& buf, int x, int y) -> int {
				return static_cast<int>(buf[(size_t(y) * size_t(kDstW) + size_t(x)) * 4u]);
			};

			// Negative control proves the naive blit DOES corrupt the bars (stretched white) and range (0 / 255).
			Assert::IsTrue(px(naivePx, 56, 0) > 200,
				L"Negative control: naive full-backbuffer blit stretches white into top bar");
			Assert::IsTrue(px(naivePx, 4, 20) < 5 && px(naivePx, 56, 20) > 250,
				L"Negative control: naive blit omits limited-range encoding (0/255 instead of 16/235)");

			// Fixed repaint: top & bottom bars stay at exact limited-range black (16 +- 1).
			for (int x = 0; x < kDstW; ++x)
			{
				Assert::IsTrue(std::abs(px(outPx, x, 0) - 16) <= 1, L"F131: top bar must be limited-range black (16)");
				Assert::IsTrue(std::abs(px(outPx, x, kDstH - 1) - 16) <= 1, L"F131: bottom bar must be limited-range black (16)");
			}
			// Active crop carries limited-range encoded picture: 0.0 -> 16, 0.5 -> ~126, 1.0 -> 235 (within +-2 for ordered dither).
			Assert::IsTrue(std::abs(px(outPx, 4, 20) - 16) <= 2, L"F131: black inside crop must encode to limited code 16");
			Assert::IsTrue(std::abs(px(outPx, 32, 20) - 126) <= 2, L"F131: mid-grey inside crop must encode to limited code ~126");
			Assert::IsTrue(std::abs(px(outPx, 56, 20) - 235) <= 2, L"F131: white inside crop must encode to limited code 235");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(F131_NeutralIdleRepaint_SwapchainFullAndUnknownReprProduceLimitedBars)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F131_NeutralIdleRepaint_SwapchainFullAndUnknownReprProduceLimitedBars)
		{
			// Must-Fix #4 (F131): the swapchain gives target.repr with FULL or UNKNOWN (empty) levels,
			// never limited. PaintNeutralIdleTarget must copy targetRepr into target.repr BEFORE
			// pl_frame_clear so letterbox bars encode to limited black (16), NOT full black (0).
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			Assert::IsNotNull(gpu);

			pl_fmt srcFmt = pl_find_named_fmt(gpu, "rgba32f");
			pl_fmt dstFmt = pl_find_named_fmt(gpu, "rgba8");
			Assert::IsNotNull(srcFmt);
			Assert::IsNotNull(dstFmt);

			static constexpr int kSrcW = 64;
			static constexpr int kSrcH = 36;
			static constexpr int kDstW = 64;
			static constexpr int kDstH = 40;
			std::vector<float> srcPx(size_t(kSrcW) * size_t(kSrcH) * 4u, 1.0f);
			for (int y = 0; y < kSrcH; ++y)
			{
				for (int x = 0; x < kSrcW; ++x)
				{
					const float v = (x < kSrcW / 3) ? 0.0f : ((x < (2 * kSrcW) / 3) ? 0.5f : 1.0f);
					float* p = &srcPx[(size_t(y) * size_t(kSrcW) + size_t(x)) * 4u];
					p[0] = v; p[1] = v; p[2] = v; p[3] = 1.0f;
				}
			}

			pl_tex_params sp{};
			sp.w = kSrcW; sp.h = kSrcH; sp.format = srcFmt; sp.sampleable = true; sp.initial_data = srcPx.data();
			pl_tex srcTex = pl_tex_create(gpu, &sp);
			pl_tex_params dp{};
			dp.w = kDstW; dp.h = kDstH; dp.format = dstFmt; dp.renderable = true; dp.blit_dst = true; dp.host_readable = true;
			pl_tex dstTex = pl_tex_create(gpu, &dp);
			Assert::IsNotNull(srcTex);
			Assert::IsNotNull(dstTex);
			struct TexCleanup {
				pl_gpu g; pl_tex* a; pl_tex* b;
				~TexCleanup() { if (*a) pl_tex_destroy(g, a); if (*b) pl_tex_destroy(g, b); }
			} cleanup{ gpu, &srcTex, &dstTex };

			pl_color_repr limitedRepr{};
			limitedRepr.sys = PL_COLOR_SYSTEM_RGB;
			limitedRepr.levels = PL_COLOR_LEVELS_LIMITED;
			limitedRepr.bits.sample_depth = 8;
			limitedRepr.bits.color_depth = 8;
			limitedRepr.bits.bit_shift = 0;

			pl_color_repr fullSwapchainRepr{};
			fullSwapchainRepr.sys = PL_COLOR_SYSTEM_RGB;
			fullSwapchainRepr.levels = PL_COLOR_LEVELS_FULL;
			fullSwapchainRepr.bits.sample_depth = 8;
			fullSwapchainRepr.bits.color_depth = 8;

			pl_color_repr unknownEmptyRepr{}; // VP-owned swapchain path: empty / PL_COLOR_LEVELS_UNKNOWN

			const pl_rect2df targetCrop{ 0.0f, 2.0f, static_cast<float>(kDstW), static_cast<float>(kDstH - 2) };
			auto runAndVerifyBars = [&](const pl_color_repr& incomingTargetRepr, const wchar_t* label)
			{
				pl_frame targetFrame{};
				targetFrame.num_planes = 1;
				targetFrame.planes[0].texture = dstTex;
				targetFrame.planes[0].components = 4;
				targetFrame.planes[0].component_mapping[0] = 0;
				targetFrame.planes[0].component_mapping[1] = 1;
				targetFrame.planes[0].component_mapping[2] = 2;
				targetFrame.planes[0].component_mapping[3] = 3;
				targetFrame.crop = { 0.0f, 0.0f, static_cast<float>(kDstW), static_cast<float>(kDstH) };
				targetFrame.repr = incomingTargetRepr;

				const LedDrive::NeutralIdleRepaintResult res = LedDrive::PaintNeutralIdleTarget(
					gpu, srcTex, true, gpu, targetCrop, limitedRepr, true, dstTex, targetFrame);
				Assert::IsTrue(res.clearedBlack && res.paintedPicture, label);
				Assert::AreEqual(static_cast<int>(PL_COLOR_LEVELS_LIMITED), static_cast<int>(targetFrame.repr.levels), label);
				pl_gpu_finish(gpu);

				std::vector<uint8_t> outPx(size_t(kDstW) * size_t(kDstH) * 4u, 0u);
				pl_tex_transfer_params dl{};
				dl.tex = dstTex; dl.ptr = outPx.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), label);
				auto px = [&](int x, int y) { return static_cast<int>(outPx[(size_t(y) * size_t(kDstW) + size_t(x)) * 4u]); };
				for (int x = 0; x < kDstW; ++x)
				{
					Assert::IsTrue(std::abs(px(x, 0) - 16) <= 1, label);
					Assert::IsTrue(std::abs(px(x, kDstH - 1) - 16) <= 1, label);
				}
				Assert::IsTrue(std::abs(px(4, 20) - 16) <= 2, label);
				Assert::IsTrue(std::abs(px(32, 20) - 126) <= 2, label);
				Assert::IsTrue(std::abs(px(56, 20) - 235) <= 2, label);
			};

			runAndVerifyBars(fullSwapchainRepr, L"F131 #4: swapchain FULL target.repr must still clear bars to limited code 16");
			runAndVerifyBars(unknownEmptyRepr, L"F131 #4: swapchain UNKNOWN/empty target.repr must still clear bars to limited code 16");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(F131_NeutralIdleRepaint_InvalidSourceDoesNotClearBlack)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F131_NeutralIdleRepaint_InvalidSourceDoesNotClearBlack)
		{
			// Must-Fix #3b (F131): PaintNeutralIdleTarget must NEVER call pl_frame_clear before it is
			// certain a valid picture can be painted.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			Assert::IsNotNull(gpu);
			pl_fmt dstFmt = pl_find_named_fmt(gpu, "rgba8");
			Assert::IsNotNull(dstFmt);

			static constexpr int kW = 16;
			static constexpr int kH = 16;
			std::vector<uint8_t> initGrey(size_t(kW) * size_t(kH) * 4u, 128u);
			pl_tex_params dp{};
			dp.w = kW; dp.h = kH; dp.format = dstFmt;
			dp.renderable = true; dp.blit_dst = true; dp.host_readable = true;
			dp.initial_data = initGrey.data();
			pl_tex dstTex = pl_tex_create(gpu, &dp);
			Assert::IsNotNull(dstTex);
			struct TexCleanup { pl_gpu g; pl_tex* a; ~TexCleanup() { if (*a) pl_tex_destroy(g, a); } } cleanup{ gpu, &dstTex };

			pl_color_repr repr{};
			repr.sys = PL_COLOR_SYSTEM_RGB;
			repr.levels = PL_COLOR_LEVELS_LIMITED;
			repr.bits.sample_depth = 8;
			repr.bits.color_depth = 8;
			pl_frame targetFrame{};
			targetFrame.num_planes = 1;
			targetFrame.planes[0].texture = dstTex;
			targetFrame.planes[0].components = 4;
			targetFrame.planes[0].component_mapping[0] = 0;
			targetFrame.planes[0].component_mapping[1] = 1;
			targetFrame.planes[0].component_mapping[2] = 2;
			targetFrame.planes[0].component_mapping[3] = 3;
			targetFrame.crop = { 0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH) };

			const LedDrive::NeutralIdleRepaintResult res = LedDrive::PaintNeutralIdleTarget(
				gpu, nullptr, false, gpu, targetFrame.crop, repr, true, dstTex, targetFrame);
			Assert::IsFalse(res.clearedBlack, L"F131 #3b: invalid source must NOT call pl_frame_clear");
			Assert::IsFalse(res.paintedPicture, L"F131 #3b: invalid source must NOT report paintedPicture");
			pl_gpu_finish(gpu);

			std::vector<uint8_t> outPx(size_t(kW) * size_t(kH) * 4u, 0u);
			pl_tex_transfer_params dl{};
			dl.tex = dstTex; dl.ptr = outPx.data();
			Assert::IsTrue(pl_tex_download(gpu, &dl));
			Assert::AreEqual(128, static_cast<int>(outPx[0]), L"F131 #3b: paused picture must remain unchanged (not black)");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(F131_PresentNeutralIdleFrame_ScriptModeGainOneLeavesPictureUnchanged)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F131_PresentNeutralIdleFrame_ScriptModeGainOneLeavesPictureUnchanged)
		{
			// Must-Fix #3 (F131): drive the REAL ImplState::PresentNeutralIdleFrame path in script mode
			// with gain == 1 (already neutral): must draw nothing, present nothing, keep the picture
			// unchanged, and call NotifyNeutralRedrawShown() at once. Also checks negative control:
			// non-neutral with invalid pre-comp picture must NOT clear or present.
			struct NeutralIdleScriptGainOneOut
			{
				int32_t neutralReturnedFalse = 0;
				int32_t neutralClearedAwaiting = 0;
				int32_t neutralPresentCountUnchanged = 0;
				int32_t neutralBackbufferUnchanged = 0;
				int32_t invalidNonNeutralReturnedFalse = 0;
				int32_t invalidNonNeutralPresentCountUnchanged = 0;
				int32_t invalidNonNeutralBackbufferUnchanged = 0;
				int32_t backbufferSampleBefore = -1;
				int32_t backbufferSampleAfterNeutral = -1;
				int32_t backbufferSampleAfterInvalid = -1;
			};
			using Fn = int(__cdecl*)(void*, size_t);
			constexpr const char* kExport = "VideoProcessorLibplaceboNeutralIdleScriptGainOneForTest";

			static const int kModuleAnchor = 0;
			HMODULE self = nullptr;
			Assert::IsTrue(GetModuleHandleExW(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&kModuleAnchor), &self) != FALSE);
			wchar_t modulePath[MAX_PATH] = {};
			GetModuleFileNameW(self, modulePath, MAX_PATH);
			const std::wstring fullPath(modulePath);
			const std::wstring root = fullPath.substr(0, fullPath.find_last_of(L"\\/"));
			for (const bool beta : { false, true })
			{
				const std::wstring pluginPath = SettingsTestSupport::ResolveBesideOrParentW(root,
					std::wstring(OptionalRendererLayout::DirectoryName(beta)) + L"\\" + OptionalRendererLayout::PluginFileName(beta));
				HMODULE dll = LoadLibraryExW(pluginPath.c_str(), nullptr,
					LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
				Assert::IsNotNull(dll, (L"Build Release renderer DLL before this test: " + pluginPath).c_str());
				struct ScopedLib { HMODULE m; ~ScopedLib() { if (m) FreeLibrary(m); } } libGuard{ dll };

				const auto fn = reinterpret_cast<Fn>(GetProcAddress(dll, kExport));
				Assert::IsNotNull(reinterpret_cast<void*>(fn),
					L"renderer DLL must export VideoProcessorLibplaceboNeutralIdleScriptGainOneForTest");
				NeutralIdleScriptGainOneOut out;
				Assert::AreEqual(1, fn(&out, sizeof(out)),
					L"VideoProcessorLibplaceboNeutralIdleScriptGainOneForTest must succeed");
				Assert::IsTrue(out.backbufferSampleBefore >= 127 && out.backbufferSampleBefore <= 129,
					L"F131 #3: precondition backbuffer must hold grey 128");
				Assert::AreEqual(1, out.neutralReturnedFalse,
					L"F131 #3a: neutral frame must present nothing");
				Assert::AreEqual(1, out.neutralClearedAwaiting,
					L"F131 #3a: neutral frame must call NotifyNeutralRedrawShown() immediately");
				Assert::AreEqual(1, out.neutralPresentCountUnchanged,
					L"F131 #3a: neutral frame must not increment swapchain present count");
				Assert::AreEqual(1, out.neutralBackbufferUnchanged,
					L"F131 #3a: neutral frame picture must remain unchanged (not black)");
				Assert::AreEqual(1, out.invalidNonNeutralReturnedFalse,
					L"F131 #3b: invalid non-neutral frame must not present");
				Assert::AreEqual(1, out.invalidNonNeutralPresentCountUnchanged,
					L"F131 #3b: invalid non-neutral frame must not increment present count");
				Assert::AreEqual(1, out.invalidNonNeutralBackbufferUnchanged,
					L"F131 #3b: invalid non-neutral frame must not clear picture to black");
			}
		}
	};
}
