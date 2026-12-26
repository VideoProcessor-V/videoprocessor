// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// VP-V GPU hook tests (moved out of Bill's LibplaceboLutParserTests.cpp; test names unchanged).
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <functional>
#include <VP-V/modules/output/dither/DitherNeed.h>
#include <VP-V/modules/output/dither/SigmaDeltaDomain.h>
#include <VP-V/modules/output/dither/DitherNeedGlsl.h>
#include <VP-V/modules/output/dither/DitherNeedGpu.h>
#include <VP-V/modules/output/dither/SigmaDeltaVectors.h>
#include <VP-V/modules/output/dither/OutputEncodingRepair.h>
#include <VP-V/modules/motion/consumers/OcclusionMaskHook.h>
#include <VP-V/segments/OutputSegments.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/core/hub/HubQuery.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include "DitherNeedGolden.generated.h"
#include "DitherNeedWarpModel.h"

#include <algorithm>
#include <atomic>
#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <locale>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace VideoProcessorTest
{
	TEST_CLASS(SigmaDeltaHookTests)
	{
	public:


		// Delta 8 R1: the extras' sigma-delta takes VP's vectors only with
		// dither_vectors auto, the fork patch, a field and the same source frame.
		TEST_METHOD(DitherVectorsAutoFallsBackWithoutThePatch)
		{
			Assert::IsTrue(DejudderRendered::UseExternalVectors(false, true, true, true));
			Assert::IsFalse(DejudderRendered::UseExternalVectors(true, true, true, true), L"own");
			Assert::IsFalse(DejudderRendered::UseExternalVectors(false, false, true, true), L"7.360: no patch 0004");
			Assert::IsFalse(DejudderRendered::UseExternalVectors(false, true, false, true), L"no matcher field");
			Assert::IsFalse(DejudderRendered::UseExternalVectors(false, true, true, false), L"another source frame");
			Assert::AreEqual(16, DejudderRendered::VectorField::Blocks(256));
			Assert::AreEqual(68, DejudderRendered::VectorField::Blocks(1080));
		}

		TEST_METHOD(PreOutputHooksKeepTheOutputEncodingWithTheRepair)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			LedDrive::MeasurementHook measurement;
			const double weights[3] = { 0.299, 0.587, 0.114 };
			measurement.SetFrame({}, weights);
			OutputEncodingRepair::Hook repair;
			std::string allLog;   // every render's libplacebo log (clean apart from the known message)
#if PL_API_VER < 377
			for (const enum pl_color_levels levels : { PL_COLOR_LEVELS_LIMITED, PL_COLOR_LEVELS_FULL })
			{
				pl_color_repr targetRepr{};
				targetRepr.sys = PL_COLOR_SYSTEM_RGB;
				targetRepr.levels = levels;
				repair.SetTarget(targetRepr);
				for (const RgbaPixel source : { RgbaPixel{ 255, 0, 0, 255 }, RgbaPixel{ 128, 64, 200, 255 } })
				{
					std::string& log = allLog;
					const RgbaPixel plain = RenderWithHooks(fixture, {}, levels, source, log);
					std::vector<const pl_hook*> hooks = { measurement.Hook() };
					Assert::IsTrue(OutputEncodingRepair::Needed(hooks));
					hooks.insert(hooks.begin(), repair.Get());
					const RgbaPixel repaired = RenderWithHooks(fixture, hooks, levels, source, log);
					const std::wstring label = (levels == PL_COLOR_LEVELS_LIMITED ? L"limited" : L"full") +
						std::wstring(L": plain ") + std::to_wstring(plain.r) + L"/" + std::to_wstring(plain.g) +
						L"/" + std::to_wstring(plain.b) + L", with the repair " + std::to_wstring(repaired.r) + L"/" +
						std::to_wstring(repaired.g) + L"/" + std::to_wstring(repaired.b);
					Assert::IsTrue(std::abs(plain.r - repaired.r) <= 1 && std::abs(plain.g - repaired.g) <= 1 &&
						std::abs(plain.b - repaired.b) <= 1, label.c_str());
				}
			}
			Assert::IsTrue(repair.Applied() > 0, L"The repair hook never ran");
			AssertCleanLibplaceboLogExceptPreOutputBug(allLog);

			// Without the repair libplacebo 7.360.1 still drops the encoding. If
			// this ever fails, libplacebo has fixed the bug: remove the repair,
			// or it will encode twice.
			pl_color_repr limited{};
			limited.sys = PL_COLOR_SYSTEM_RGB;
			limited.levels = PL_COLOR_LEVELS_LIMITED;
			std::string log;
			const RgbaPixel plain = RenderWithHooks(fixture, {}, PL_COLOR_LEVELS_LIMITED, { 255, 0, 0, 255 }, log);
			const RgbaPixel broken = RenderWithHooks(fixture, { measurement.Hook() }, PL_COLOR_LEVELS_LIMITED,
				{ 255, 0, 0, 255 }, log);
			Assert::AreEqual(235, static_cast<int>(plain.r));
			Assert::AreEqual(255, static_cast<int>(broken.r),
				L"libplacebo no longer drops the encoding after a PRE_OUTPUT hook: remove OutputEncodingRepair");
			measurement.Release();

			// The LED compensation shader (an mpv PRE_OUTPUT hook, active whenever
			// the gamma boost is on, LED drive or not) with neutral settings:
			// limited-range output must come out as without it.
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
			std::vector<const pl_hook*> compensation;
			chain.Collect(false, compensation);
			Assert::AreEqual(size_t{ 1 }, compensation.size(), L"libplacebo rejected LED compensation.glsl");
			for (const char* name : { "gain", "boost" })
				Assert::IsTrue(CustomHookChain::SetHookParameter(compensation[0], name, 1.0));
			Assert::IsTrue(CustomHookChain::SetHookParameter(compensation[0], "gain_domain", 0.0));
			Assert::IsTrue(CustomHookChain::SetHookParameter(compensation[0], "knee", 0.08));
			Assert::IsTrue(CustomHookChain::SetHookParameter(compensation[0], "compensation_eotf", 2.2));
			repair.SetTarget(limited);
			for (const RgbaPixel source : { RgbaPixel{ 255, 0, 0, 255 }, RgbaPixel{ 128, 64, 200, 255 } })
			{
				const RgbaPixel reference = RenderWithHooks(fixture, {}, PL_COLOR_LEVELS_LIMITED, source, log);
				const RgbaPixel repaired = RenderWithHooks(fixture, { repair.Get(), compensation[0] },
					PL_COLOR_LEVELS_LIMITED, source, log);
				Assert::IsTrue(std::abs(reference.r - repaired.r) <= 1 && std::abs(reference.g - repaired.g) <= 1 &&
					std::abs(reference.b - repaired.b) <= 1,
					(L"LED compensation, limited: plain " + std::to_wstring(reference.r) + L"/" +
						std::to_wstring(reference.g) + L"/" + std::to_wstring(reference.b) + L", with the repair " +
						std::to_wstring(repaired.r) + L"/" + std::to_wstring(repaired.g) + L"/" +
						std::to_wstring(repaired.b)).c_str());
			}

			// Domain contract (planner, 2026-10-10): the sigma-delta assumes the
			// OUTPUT stage is already encoded (limited = code/256). With the LED
			// hook, the repair first and the quantizer enabled, white must reach
			// the target as 235 (limited) or 255 (full), black as 16 or 0.
			for (const enum pl_color_levels levels : { PL_COLOR_LEVELS_LIMITED, PL_COLOR_LEVELS_FULL })
			{
				const bool isLimited = levels == PL_COLOR_LEVELS_LIMITED;
				CustomHookChain::Chain sigmaChain({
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
				ConfiguredShaderRule sigma;
				sigma.name = "sigma_delta";
				sigma.filename = "Temporal sigma-delta.glsl";
				sigma.parameters = { { "enabled", "1" }, { "levels_full", isLimited ? "0" : "1" },
					{ "swapchain_bits", "8" }, { "noise_amplitude", "0" } };
				sigmaChain.Configure({ sigma });
				CustomHookChain::TemplateValues sigmaValues;
				sigmaValues.outputWidth = sigmaValues.outputHeight = 2;
				sigmaChain.Ensure(sigmaValues);
				std::vector<const pl_hook*> sigmaHooks;
				sigmaChain.Collect(false, sigmaHooks);
				Assert::AreEqual(size_t{ 1 }, sigmaHooks.size(), L"libplacebo rejected the sigma-delta");
				pl_color_repr repr{};
				repr.sys = PL_COLOR_SYSTEM_RGB;
				repr.levels = levels;
				repair.SetTarget(repr);
				LedDrive::MeasurementHook led;
				led.SetFrame({}, weights);
				std::vector<const pl_hook*> chainHooks = { led.Hook(), sigmaHooks[0] };
				Assert::IsTrue(OutputEncodingRepair::Needed(chainHooks));
				chainHooks.insert(chainHooks.begin(), repair.Get());   // as the renderer does
				const RgbaPixel white = RenderWithHooks(fixture, chainHooks, levels, { 255, 255, 255, 255 }, log);
				const RgbaPixel black = RenderWithHooks(fixture, chainHooks, levels, { 0, 0, 0, 255 }, log);
				led.Release();
				Assert::AreEqual(isLimited ? 235 : 255, static_cast<int>(white.g),
					isLimited ? L"Limited white with LED hook, repair and sigma-delta" :
						L"Full white with LED hook, repair and sigma-delta");
				Assert::AreEqual(isLimited ? 16 : 0, static_cast<int>(black.g),
					isLimited ? L"Limited black with LED hook, repair and sigma-delta" :
						L"Full black with LED hook, repair and sigma-delta");
			}

			// No PRE_OUTPUT texture hook, no repair (an OUTPUT-stage hook alone
			// does not trigger the bug).
			Assert::IsFalse(OutputEncodingRepair::Needed({ repair.Get() }));
			// A hook libplacebo has disabled is skipped before the shader is
			// finished, so it does not trigger the bug: no repair (it would
			// encode twice). Nor with a CONVERSION target LUT.
			LedDrive::MeasurementHook disabledHook;
			const uint64_t signatures[1] = { disabledHook.Hook()->signature };
			pl_render_errors errors{};
			errors.errors = PL_RENDER_ERR_HOOKS;
			errors.disabled_hooks = signatures;
			errors.num_disabled_hooks = 1;
			Assert::IsTrue(OutputEncodingRepair::Needed({ disabledHook.Hook() }));
			Assert::IsFalse(OutputEncodingRepair::Needed({ disabledHook.Hook() }, &errors),
				L"A disabled PRE_OUTPUT hook must not bring the repair");
			Assert::IsTrue(OutputEncodingRepair::Needed({ disabledHook.Hook(), compensation[0] }, &errors),
				L"Another, active PRE_OUTPUT hook still does");
			Assert::IsFalse(OutputEncodingRepair::Needed({ compensation[0] }, nullptr, PL_LUT_CONVERSION));
#else
			// libplacebo >= 377 applies output encoding after PRE_OUTPUT hooks itself (matching
			// BetaGpuTests.cpp:275-298): OutputEncodingRepair::Needed must stay false and
			// PRE_OUTPUT / LED+sigma-delta chains must preserve exact limited (235/16) and full
			// (255/0) codes WITHOUT repair.Get().
			for (const enum pl_color_levels levels : { PL_COLOR_LEVELS_LIMITED, PL_COLOR_LEVELS_FULL })
			{
				for (const RgbaPixel source : { RgbaPixel{ 255, 0, 0, 255 }, RgbaPixel{ 128, 64, 200, 255 } })
				{
					const RgbaPixel plain = RenderWithHooks(fixture, {}, levels, source, allLog);
					const std::vector<const pl_hook*> hooks = { measurement.Hook() };
					Assert::IsFalse(OutputEncodingRepair::Needed(hooks),
						L"PL_API_VER >= 377 must NOT request OutputEncodingRepair for PRE_OUTPUT hooks");
					const RgbaPixel alone = RenderWithHooks(fixture, hooks, levels, source, allLog);
					const std::wstring label = (levels == PL_COLOR_LEVELS_LIMITED ? L"limited" : L"full") +
						std::wstring(L": plain ") + std::to_wstring(plain.r) + L"/" + std::to_wstring(plain.g) +
						L"/" + std::to_wstring(plain.b) + L", PRE_OUTPUT alone " + std::to_wstring(alone.r) + L"/" +
						std::to_wstring(alone.g) + L"/" + std::to_wstring(alone.b);
					Assert::IsTrue(std::abs(plain.r - alone.r) <= 1 && std::abs(plain.g - alone.g) <= 1 &&
						std::abs(plain.b - alone.b) <= 1, label.c_str());
				}
			}
			AssertCleanLibplaceboLog(allLog);

			pl_color_repr limited{};
			limited.sys = PL_COLOR_SYSTEM_RGB;
			limited.levels = PL_COLOR_LEVELS_LIMITED;
			std::string log;
			const RgbaPixel plainWhite = RenderWithHooks(fixture, {}, PL_COLOR_LEVELS_LIMITED, { 255, 255, 255, 255 }, log);
			const RgbaPixel aloneWhite = RenderWithHooks(fixture, { measurement.Hook() }, PL_COLOR_LEVELS_LIMITED,
				{ 255, 255, 255, 255 }, log);
			const RgbaPixel aloneBlack = RenderWithHooks(fixture, { measurement.Hook() }, PL_COLOR_LEVELS_LIMITED,
				{ 0, 0, 0, 255 }, log);
			const RgbaPixel fullWhite = RenderWithHooks(fixture, { measurement.Hook() }, PL_COLOR_LEVELS_FULL,
				{ 255, 255, 255, 255 }, log);
			const RgbaPixel fullBlack = RenderWithHooks(fixture, { measurement.Hook() }, PL_COLOR_LEVELS_FULL,
				{ 0, 0, 0, 255 }, log);
			Assert::AreEqual(235, static_cast<int>(plainWhite.r));
			Assert::AreEqual(235, static_cast<int>(aloneWhite.r),
				L"PRE_OUTPUT hook alone must preserve limited white 235 on libplacebo >= 377");
			Assert::AreEqual(16, static_cast<int>(aloneBlack.r),
				L"PRE_OUTPUT hook alone must preserve limited black 16 on libplacebo >= 377");
			Assert::AreEqual(255, static_cast<int>(fullWhite.r),
				L"PRE_OUTPUT hook alone must preserve full white 255 on libplacebo >= 377");
			Assert::AreEqual(0, static_cast<int>(fullBlack.r),
				L"PRE_OUTPUT hook alone must preserve full black 0 on libplacebo >= 377");

			// In-test negative control: forcing repair.Get() on libplacebo >= 377 double-encodes
			// limited white away from 235 (16 + 219 * 235/255 = 217.8, ~217-218).
			repair.SetTarget(limited);
			const RgbaPixel doubleEncoded = RenderWithHooks(fixture, { repair.Get(), measurement.Hook() },
				PL_COLOR_LEVELS_LIMITED, { 255, 255, 255, 255 }, log);
			Assert::IsTrue(repair.Applied() > 0, L"Negative control: forced repair hook must run");
			Assert::AreNotEqual(235, static_cast<int>(doubleEncoded.r),
				L"Negative control: forcing OutputEncodingRepair on >= 377 must double-encode limited white away from 235");
			Assert::IsTrue(doubleEncoded.r >= 215 && doubleEncoded.r <= 219,
				(L"Negative control: forced OutputEncodingRepair double-encoded white expected ~217-218, got " +
					std::to_wstring(doubleEncoded.r)).c_str());
			measurement.Release();

			// Neutral LED compensation shader alone (without repair.Get()) preserves limited range.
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
			std::vector<const pl_hook*> compensation;
			chain.Collect(false, compensation);
			Assert::AreEqual(size_t{ 1 }, compensation.size(), L"libplacebo rejected LED compensation.glsl");
			for (const char* name : { "gain", "boost" })
				Assert::IsTrue(CustomHookChain::SetHookParameter(compensation[0], name, 1.0));
			Assert::IsTrue(CustomHookChain::SetHookParameter(compensation[0], "gain_domain", 0.0));
			Assert::IsTrue(CustomHookChain::SetHookParameter(compensation[0], "knee", 0.08));
			Assert::IsTrue(CustomHookChain::SetHookParameter(compensation[0], "compensation_eotf", 2.2));
			Assert::IsFalse(OutputEncodingRepair::Needed({ compensation[0] }));
			for (const RgbaPixel source : { RgbaPixel{ 255, 0, 0, 255 }, RgbaPixel{ 128, 64, 200, 255 } })
			{
				const RgbaPixel reference = RenderWithHooks(fixture, {}, PL_COLOR_LEVELS_LIMITED, source, log);
				const RgbaPixel withComp = RenderWithHooks(fixture, { compensation[0] },
					PL_COLOR_LEVELS_LIMITED, source, log);
				Assert::IsTrue(std::abs(reference.r - withComp.r) <= 1 && std::abs(reference.g - withComp.g) <= 1 &&
					std::abs(reference.b - withComp.b) <= 1,
					(L"LED compensation, limited: plain " + std::to_wstring(reference.r) + L"/" +
						std::to_wstring(reference.g) + L"/" + std::to_wstring(reference.b) + L", without repair " +
						std::to_wstring(withComp.r) + L"/" + std::to_wstring(withComp.g) + L"/" +
						std::to_wstring(withComp.b)).c_str());
			}

			// Domain contract: LED + sigma-delta WITHOUT repair.Get() preserves limited 235/16 and full 255/0.
			for (const enum pl_color_levels levels : { PL_COLOR_LEVELS_LIMITED, PL_COLOR_LEVELS_FULL })
			{
				const bool isLimited = levels == PL_COLOR_LEVELS_LIMITED;
				CustomHookChain::Chain sigmaChain({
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
				ConfiguredShaderRule sigma;
				sigma.name = "sigma_delta";
				sigma.filename = "Temporal sigma-delta.glsl";
				sigma.parameters = { { "enabled", "1" }, { "levels_full", isLimited ? "0" : "1" },
					{ "swapchain_bits", "8" }, { "noise_amplitude", "0" } };
				sigmaChain.Configure({ sigma });
				CustomHookChain::TemplateValues sigmaValues;
				sigmaValues.outputWidth = sigmaValues.outputHeight = 2;
				sigmaChain.Ensure(sigmaValues);
				std::vector<const pl_hook*> sigmaHooks;
				sigmaChain.Collect(false, sigmaHooks);
				Assert::AreEqual(size_t{ 1 }, sigmaHooks.size(), L"libplacebo rejected the sigma-delta");
				LedDrive::MeasurementHook led;
				led.SetFrame({}, weights);
				const std::vector<const pl_hook*> chainHooks = { led.Hook(), sigmaHooks[0] };
				Assert::IsFalse(OutputEncodingRepair::Needed(chainHooks));
				const RgbaPixel white = RenderWithHooks(fixture, chainHooks, levels, { 255, 255, 255, 255 }, log);
				const RgbaPixel black = RenderWithHooks(fixture, chainHooks, levels, { 0, 0, 0, 255 }, log);
				if (isLimited)
				{
					// Negative control on the LED+sigma-delta chain: forcing repair.Get() double-encodes white.
					repair.SetTarget(limited);
					const RgbaPixel forcedWhite = RenderWithHooks(fixture, { repair.Get(), led.Hook(), sigmaHooks[0] },
						levels, { 255, 255, 255, 255 }, log);
					Assert::IsTrue(forcedWhite.g >= 215 && forcedWhite.g <= 219,
						(L"Negative control: forced repair on LED+sigma-delta double-encoded white expected ~217-218, got " +
							std::to_wstring(forcedWhite.g)).c_str());
				}
				led.Release();
				Assert::AreEqual(isLimited ? 235 : 255, static_cast<int>(white.g),
					isLimited ? L"Limited white with LED hook and sigma-delta (no repair on >= 377)" :
						L"Full white with LED hook and sigma-delta (no repair on >= 377)");
				Assert::AreEqual(isLimited ? 16 : 0, static_cast<int>(black.g),
					isLimited ? L"Limited black with LED hook and sigma-delta (no repair on >= 377)" :
						L"Full black with LED hook and sigma-delta (no repair on >= 377)");
			}

			Assert::IsFalse(OutputEncodingRepair::Needed({ repair.Get() }));
			Assert::IsFalse(OutputEncodingRepair::Needed({ compensation[0] }, nullptr, PL_LUT_CONVERSION));
#endif
		}

		// soak-shader B1 (spec 5c "B1 outcome"): the extension of the test above to VP's real output contract,
		// measured by readback, not inferred from the log. 10-bit limited YCbCr greys INCLUDING below-black
		// and above-white codes go through a texture-input PRE_OUTPUT hook (the LED measurement hook), with the
		// repair inserted by the host's own seam (OutputFinishSegment::Repair), into a 10-bit limited RGB
		// target with VP's extended-range restore on. Every column must come out at its source code (same
		// primaries and gamma: the identity), BTB below black and WTW above white, as without the hook.
		// libplacebo 7.360.1 still logs "Attempted to modify an immutable shader!" here: that is its own
		// symptom of the bug the repair compensates for, so this test does not demand a clean log.
		TEST_METHOD(PreOutputHookWithTheRepairKeepsTenBitLimitedCodesIncludingBtbAndWtw)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			const std::vector<int> codes = { 4, 16, 40, 64, 100, 300, 502, 700, 900, 940, 980, 1019 };
			const ExtendedRangeGpuProbe::Planes planes = ExtendedRangeGpuProbe::Greys(codes, 32, 16);
			ExtendedRangeGpuProbe::Case c;
			c.sourcePrimaries = PL_COLOR_PRIM_BT_709;
			c.outputPrimaries = PL_COLOR_PRIM_BT_709;
			c.sourceTransfer = PL_COLOR_TRC_GAMMA22;
			c.outputTransfer = PL_COLOR_TRC_GAMMA22;
			c.on = true;   // preserve_extended_range: BTB/WTW kept (owner rule)

			std::string log;
			fixture.CaptureLog(&log);
			const ExtendedRangeGpuProbe::Result plain = ExtendedRangeGpuProbe::Render(fixture.Gpu(), fixture.Renderer(), planes, c);
			fixture.CaptureLog(nullptr);
			Assert::IsTrue(plain.ok, ExtendedRangeGpuProbe::ToWide("reference render: " + plain.error).c_str());
			const std::vector<int> reference = ExtendedRangeGpuProbe::Columns(plain, static_cast<int>(codes.size()), 1.0);

			LedDrive::MeasurementHook measurement;
			const double weights[3] = { 0.2126, 0.7152, 0.0722 };
			measurement.SetFrame({}, weights);
			OutputEncodingRepair::Hook repair;
			OcclusionMask::Hook mask;
			OutputSegments::OutputFinishSegment s3(repair, mask);
			pl_color_repr targetRepr{};
			targetRepr.sys = PL_COLOR_SYSTEM_RGB;
			targetRepr.levels = PL_COLOR_LEVELS_LIMITED;
			targetRepr.bits.sample_depth = 10;
			targetRepr.bits.color_depth = 10;

			std::vector<const pl_hook*> hooks = { measurement.Hook() };
			s3.BeginFrame();
			const pl_render_errors before = pl_renderer_get_errors(fixture.Renderer());
			const bool inserted = s3.Repair(hooks, &before, PL_LUT_UNKNOWN, targetRepr);
#if PL_API_VER < 377
			Assert::IsTrue(inserted, L"7.360.1: a texture-input PRE_OUTPUT hook must bring the repair");
			Assert::IsTrue(hooks.front() == repair.Get(), L"the repair runs first at OUTPUT");
#else
			Assert::IsFalse(inserted, L"API 377 encodes after PRE_OUTPUT itself: no repair (it would encode twice)");
#endif
			const unsigned long long appliedBefore = repair.Applied();
			c.extraHooks = hooks;
			fixture.CaptureLog(&log);
			const ExtendedRangeGpuProbe::Result hooked = ExtendedRangeGpuProbe::Render(fixture.Gpu(), fixture.Renderer(), planes, c);
			fixture.CaptureLog(nullptr);
			Assert::IsTrue(hooked.ok, ExtendedRangeGpuProbe::ToWide("hooked render: " + hooked.error).c_str());
			const pl_render_errors after = pl_renderer_get_errors(fixture.Renderer());
			Assert::AreEqual(0, after.num_disabled_hooks, L"libplacebo disabled a hook: the repair cannot be judged");
#if PL_API_VER < 377
			Assert::IsTrue(repair.Applied() > appliedBefore, L"the repair hook really ran (readback below is not vacuous)");
#endif
			const std::vector<int> repaired = ExtendedRangeGpuProbe::Columns(hooked, static_cast<int>(codes.size()), 1.0);
			const std::string text = "codes " + ExtendedRangeGpuProbe::Join(codes) + " | plain " +
				ExtendedRangeGpuProbe::Join(reference) + " | PRE_OUTPUT hook + repair " + ExtendedRangeGpuProbe::Join(repaired);
			Logger::WriteMessage((text + "\n").c_str());
			for (size_t i = 0; i < codes.size(); ++i)
			{
				const int ideal = ExtendedRangeGpuProbe::Ideal(codes[i], 2.2, 2.2);
				const std::string at = "code " + std::to_string(codes[i]) + ": " + text;
				Assert::IsTrue(std::abs(repaired[i] - ideal) <= 1,
					ExtendedRangeGpuProbe::ToWide("target encoding/range contract (10-bit limited) broken at " + at).c_str());
				Assert::IsTrue(std::abs(repaired[i] - reference[i]) <= 1,
					ExtendedRangeGpuProbe::ToWide("differs from the same render without the hook at " + at).c_str());
			}
			const size_t black = 3, white = 9;   // codes 64 and 940
			Assert::IsTrue(repaired[0] < repaired[black] && repaired[2] < repaired[black],
				ExtendedRangeGpuProbe::ToWide("below-black codes must stay below black: " + text).c_str());
			Assert::IsTrue(repaired[10] > repaired[white] && repaired[11] > repaired[white],
				ExtendedRangeGpuProbe::ToWide("above-white codes must stay above white: " + text).c_str());
			AssertCleanLibplaceboLogExceptPreOutputBug(log, "PRE_OUTPUT hook + repair readback");

#if PL_API_VER < 377
			// Same-object negative control: the very same hook and frame WITHOUT the repair is broken on 7.360.1
			// (the range is dropped), so the readback above is what the repair puts back.
			c.extraHooks = { measurement.Hook() };
			const ExtendedRangeGpuProbe::Result broken = ExtendedRangeGpuProbe::Render(fixture.Gpu(), fixture.Renderer(), planes, c);
			Assert::IsTrue(broken.ok);
			const std::vector<int> dropped = ExtendedRangeGpuProbe::Columns(broken, static_cast<int>(codes.size()), 1.0);
			Assert::IsTrue(std::abs(dropped[black] - reference[black]) > 8 || std::abs(dropped[white] - reference[white]) > 8,
				ExtendedRangeGpuProbe::ToWide("without the repair 7.360.1 should drop the limited range: plain " +
					ExtendedRangeGpuProbe::Join(reference) + " | unrepaired " + ExtendedRangeGpuProbe::Join(dropped)).c_str());
#endif
			measurement.Release();
		}

		// The cinema path (stage 6a re-audit): limited range on a 10-bit
		// swapchain with colour depth 8. libplacebo hands the OUTPUT stage code
		// k as 4k/1023 (= k/255.75), and the sigma-delta must read it so: with
		// the LED hook, the repair and the quantizer, white stays 940 (235) and
		// black 64 (16) on every refresh, and a 10-bit mid grey averages exactly.
		// Delta 5 (D5-2): with a true 10-bit output (colour depth 10) the
		// sigma-delta quantises to 10-bit codes, in both ranges: white and
		// black exact on every refresh, and a grey whose 10-bit code is not a
		// multiple of 4 held exactly (an 8-bit quantiser would alternate the
		// neighbouring multiples of 4).
		TEST_METHOD(SigmaDeltaKeepsCodesExactOnATrueTenBitOutput)
		{
			for (const bool full : { false, true })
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
				ConfiguredShaderRule sigma;
				sigma.name = "sigma_delta";
				sigma.filename = "Temporal sigma-delta.glsl";
				sigma.parameters = { { "enabled", "1" }, { "levels_full", full ? "1" : "0" },
					{ "swapchain_bits", "10" }, { "color_bits", "10" }, { "noise_amplitude", "0" } };
				chain.Configure({ sigma });
				CustomHookChain::TemplateValues values;
				values.outputWidth = values.outputHeight = 2;
				chain.Ensure(values);
				std::vector<const pl_hook*> hooks;
				chain.Collect(false, hooks);
				Assert::AreEqual(size_t{ 1 }, hooks.size(), L"libplacebo rejected the sigma-delta");
				const pl_color_levels levels = full ? PL_COLOR_LEVELS_FULL : PL_COLOR_LEVELS_LIMITED;
				auto describe = [](const std::vector<int>& codes)
				{
					std::wstring text;
					for (int code : codes) text += std::to_wstring(code) + L" ";
					return text;
				};
				const int whiteCode = full ? 1023 : 940, blackCode = full ? 0 : 64;
				const int libplaceboWhite = fixture.RenderTenBitSequence({}, levels, 1.0f, 1, nullptr, 10)[0];
				const int libplaceboBlack = fixture.RenderTenBitSequence({}, levels, 0.0f, 1, nullptr, 10)[0];
				for (int code : fixture.RenderTenBitSequence(hooks, levels, 1.0f, 8, nullptr, 10))
					Assert::AreEqual(whiteCode, code, (L"White on a true 10-bit output (libplacebo alone: " +
						std::to_wstring(libplaceboWhite) + L", black " + std::to_wstring(libplaceboBlack) + L")").c_str());
				for (int code : fixture.RenderTenBitSequence(hooks, levels, 0.0f, 8, nullptr, 10))
					Assert::AreEqual(blackCode, code, L"Black on a true 10-bit output");
				// A grey with a 10-bit code that is not a multiple of 4.
				float grey = 0.0f;
				int reference = 0;
				for (int target = 501; target <= 507 && grey == 0.0f; ++target)
				{
					const float candidate = full ? target / 1023.0f : (target - 64) / 876.0f;
					const int code = fixture.RenderTenBitSequence({}, levels, candidate, 1, nullptr, 10)[0];
					if (code % 4 != 0)
					{
						grey = candidate;
						reference = code;
					}
				}
				Assert::IsTrue(grey > 0.0f, L"no reference grey off the 8-bit grid");
				const std::vector<int> codes = fixture.RenderTenBitSequence(hooks, levels, grey, 8, nullptr, 10);
				for (int code : codes)
					Assert::AreEqual(reference, code,
						(L"10-bit grey " + std::to_wstring(reference) + L": " + describe(codes)).c_str());
				fixture.CaptureLog(nullptr);
				AssertCleanLibplaceboLog(log);
			}
		}

		TEST_METHOD(SigmaDeltaKeepsCodesExactOnTheTenBitSwapchain)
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
			ConfiguredShaderRule sigma;
			sigma.name = "sigma_delta";
			sigma.filename = "Temporal sigma-delta.glsl";
			sigma.parameters = { { "enabled", "1" }, { "levels_full", "0" }, { "swapchain_bits", "10" },
				{ "noise_amplitude", "0" } };
			chain.Configure({ sigma });
			CustomHookChain::TemplateValues values;
			values.outputWidth = values.outputHeight = 2;
			chain.Ensure(values);
			std::vector<const pl_hook*> sigmaHooks;
			chain.Collect(false, sigmaHooks);
			Assert::AreEqual(size_t{ 1 }, sigmaHooks.size(), L"libplacebo rejected the sigma-delta");
			LedDrive::MeasurementHook led;
			const double weights[3] = { 0.299, 0.587, 0.114 };
			led.SetFrame({}, weights);
			OutputEncodingRepair::Hook repair;
			pl_color_repr limited{};
			limited.sys = PL_COLOR_SYSTEM_RGB;
			limited.levels = PL_COLOR_LEVELS_LIMITED;
			limited.bits.sample_depth = 10;
			limited.bits.color_depth = 8;
			limited.bits.bit_shift = 2;
			repair.SetTarget(limited);
			std::vector<const pl_hook*> hooks = { led.Hook(), sigmaHooks[0] };
			if (OutputEncodingRepair::Needed(hooks))
				hooks.insert(hooks.begin(), repair.Get());
			auto describe = [](const std::vector<int>& codes)
			{
				std::wstring text;
				for (int code : codes) text += std::to_wstring(code) + L" ";
				return text;
			};
			const std::vector<int> white = fixture.RenderTenBitSequence(hooks, PL_COLOR_LEVELS_LIMITED, 1.0f, 8);
			for (int code : white)
				Assert::AreEqual(940, code, (L"White on the 10-bit swapchain: " + describe(white)).c_str());
			const std::vector<int> black = fixture.RenderTenBitSequence(hooks, PL_COLOR_LEVELS_LIMITED, 0.0f, 8);
			for (int code : black)
				Assert::AreEqual(64, code, (L"Black on the 10-bit swapchain: " + describe(black)).c_str());
			// The same grey with no hook is the reference (libplacebo's own
			// 10-bit result); pass explicit colorDepth = 10 so libplacebo-388
			// MSB-aligned grid snapping does not round the reference to 8-bit.
			const std::vector<int> reference = fixture.RenderTenBitSequence({}, PL_COLOR_LEVELS_LIMITED, 0.5f, 1, nullptr, 10);
			const std::vector<int> grey = fixture.RenderTenBitSequence(hooks, PL_COLOR_LEVELS_LIMITED, 0.5f, 8);
			double mean = 0.0;
			for (int code : grey) mean += code / 8.0;
			Assert::AreEqual(static_cast<double>(reference[0]), mean, 0.6,
				(L"Mid grey: reference " + std::to_wstring(reference[0]) + L", sigma-delta " + describe(grey)).c_str());
			led.Release();
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLogExceptPreOutputBug(log);
		}

		TEST_METHOD(SigmaDeltaCarriesTheResidualAlongTheMotion)
		{
			const SigmaDeltaRun gate = RunSigmaDelta(false, 4, 9);
			const SigmaDeltaRun carried = RunSigmaDelta(true, 4, 9);
			Assert::IsTrue(gate.meanError > 0.2,
				(L"With the plain gate a moving picture should round (error " +
					std::to_wstring(gate.meanError) + L")").c_str());
			Assert::IsTrue(carried.meanError < 0.05,
				(L"With motion compensation the time-average along the motion should converge (error " +
					std::to_wstring(carried.meanError) + L")").c_str());

			// Speeds that are not a multiple of 4 px (the quarter-resolution
			// step) need the full-pixel refinement (stage 4 audit).
			for (int speed : { 5, 10 })
			{
				const SigmaDeltaRun odd = RunSigmaDelta(true, speed, 9);
				Assert::IsTrue(odd.meanError < 0.05,
					(std::to_wstring(speed) + L" px/refresh error " + std::to_wstring(odd.meanError)).c_str());
			}
			// Diagonal motion.
			const SigmaDeltaRun diagonal = RunSigmaDelta(true, 6, 9, false, 3);
			Assert::IsTrue(diagonal.meanError < 0.05,
				(L"Diagonal (6, 3) px/refresh error " + std::to_wstring(diagonal.meanError)).c_str());
			// With the default decorrelation noise (0.15) the carry still
			// converges; without it a moving picture keeps its rounding bias.
			const SigmaDeltaRun noisy = RunSigmaDelta(true, 5, 9, false, 0, 0.15);
			const SigmaDeltaRun noisyGate = RunSigmaDelta(false, 5, 9, false, 0, 0.15);
			Assert::IsTrue(noisy.meanError < 0.1 && noisyGate.meanError > 0.2,
				(L"With noise 0.15: carried " + std::to_wstring(noisy.meanError) +
					L", plain gate " + std::to_wstring(noisyGate.meanError)).c_str());

			// A still picture is unchanged by motion compensation (the plain
			// gate still carries the residual in place).
			// Faster motion (20 pixels per refresh) is beyond the +-8 pixel
			// fine search around zero.
			const SigmaDeltaRun fast = RunSigmaDelta(true, 20, 9);
			Assert::IsTrue(fast.meanError < 0.05,
				(L"Fast motion error " + std::to_wstring(fast.meanError)).c_str());
			// A fast pan (48 pixels per refresh) needs the coarse level of the
			// hierarchical search.
			const SigmaDeltaRun faster = RunSigmaDelta(true, 48, 9);
			Assert::IsTrue(faster.meanError < 0.05,
				(L"48 px/refresh error " + std::to_wstring(faster.meanError)).c_str());
			const SigmaDeltaRun still = RunSigmaDelta(true, 0, 9);
			Assert::IsTrue(still.meanError < 0.05,
				(L"Still picture error " + std::to_wstring(still.meanError)).c_str());
		}

		TEST_METHOD(SigmaDeltaGrainAwareCarry)
		{
			// S1: a moving texture with integer film grain (+-2 codes, new every
			// frame). With match_tolerance 1 the grain fails the block match and
			// the per-pixel gate, so the quarter code is rounded away (the
			// time-average along the motion is 0.25 low); with the grain map in
			// alpha (g = 1) and grain_tolerance_scale 4 the residual survives and
			// the average holds. Scale 1, or a map with no grain, changes nothing.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);
			const int speed = 4, frames = 9, width = 128 + speed * 8, height = 64;
			ConfiguredShaderRule sigma;
			sigma.name = "sigma_delta";
			sigma.filename = "Temporal sigma-delta.glsl";
			sigma.stageOrder = 90;
			sigma.parameters = { { "enabled", "1" }, { "levels_full", "1" }, { "swapchain_bits", "8" },
				{ "noise_amplitude", "0" }, { "motion_threshold", "1" }, { "match_tolerance", "1" },
				{ "motion_compensation", "1" } };
			CustomHookChain::TemplateValues values;
			values.outputWidth = values.sourceWidth = width;
			values.outputHeight = values.sourceHeight = height;
			values.refreshHz = values.sourceFps = 60.0;
			auto grain = [](int frame, int x, int y)
			{
				const unsigned h = (static_cast<unsigned>(x) * 73856093u) ^ (static_cast<unsigned>(y) * 19349663u) ^
					(static_cast<unsigned>(frame) * 83492791u);
				return static_cast<int>((h * 2654435761u >> 24) % 5u) - 2;
			};
			auto code = [&](int frame, int x, int y)
			{
				return SigmaDeltaTexture(x - speed * frame, y) + grain(frame, x, y);
			};
			// A grain map of one block: r = the floor (g = 1) or 1 (g = 0), trusted.
			auto makeMap = [&](float r)
			{
				const float texel[4] = { r, 1.0f, 0.0f, 1.0f };
				pl_tex_params mp{};
				mp.w = mp.h = 1;
				mp.format = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
				mp.sampleable = true;
				mp.initial_data = texel;
				return mp.format ? pl_tex_create(gpu, &mp) : nullptr;
			};
			pl_tex grainy = makeMap(0.4f), clean = makeMap(1.0f);
			Assert::IsTrue(grainy && clean);
			OcclusionMask::Hook hook;
			const pl_rect2df whole{ 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height) };
			// A fresh sigma-delta per run: its residual state lives in its textures.
			auto run = [&](pl_tex map, double scale, bool withHook)
			{
				CustomHookChain::Chain chain(SigmaLoader(fixture));
				chain.Configure({ sigma });
				chain.Ensure(values);
				std::vector<const pl_hook*> sigmaHooks;
				chain.Collect(false, sigmaHooks);
				Assert::AreEqual(size_t{ 1 }, sigmaHooks.size(), (L"libplacebo rejected the sigma-delta: " +
					std::wstring(log.begin(), log.end())).c_str());
				Assert::IsTrue(CustomHookChain::SetHookParameter(sigmaHooks[0], "grain_tolerance_scale", scale));
				hook.SetFrame(nullptr, whole, whole);
				hook.SetGrain(map, 0.4f);
				std::vector<const pl_hook*> hooks;
				if (withHook)
					hooks.push_back(hook.Get());
				hooks.push_back(sigmaHooks[0]);
				return fixture.RenderSequence(hooks, width, height, frames, code);
			};
			// The time-average along the motion over frames 1..8 against the
			// noise-free value plus the grain that was really there.
			auto meanError = [&](const std::vector<std::vector<int>>& out)
			{
				double error = 0.0;
				int count = 0;
				for (int y0 = 16; y0 < height - 16; ++y0)
					for (int x0 = 16; x0 < width - 16 - speed * 8; ++x0)
					{
						double sum = 0.0, expected = 0.0;
						for (int frame = 1; frame <= 8; ++frame)
						{
							const int x = x0 + speed * frame;
							sum += out[frame][y0 * width + x];
							expected += code(frame, x, y0);
						}
						error += std::abs((sum - expected) / 8.0);
						++count;
					}
				return error / count;
			};
			const auto today = run(nullptr, 1.0, false);
			const auto scaleOne = run(grainy, 1.0, true);
			const auto noGrain = run(clean, 4.0, true);
			const auto grainAware = run(grainy, 4.0, true);
			pl_tex_destroy(gpu, &grainy);
			pl_tex_destroy(gpu, &clean);
			const double todayError = meanError(today), awareError = meanError(grainAware);
			const std::wstring message = L"along-motion error: today " + std::to_wstring(todayError) +
				L", grain-aware " + std::to_wstring(awareError) + L"; log: " + std::wstring(log.begin(), log.end());
			Assert::IsTrue(scaleOne == today, (L"scale 1 must not change the output; " + message).c_str());
			Assert::IsTrue(noGrain == today, (L"a map without grain must not change the output; " + message).c_str());
			Assert::IsTrue(todayError > 0.15, (L"the grain should defeat today's carry; " + message).c_str());
			Assert::IsTrue(awareError < 0.08, (L"the grain-aware carry should hold the average; " + message).c_str());
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		TEST_METHOD(SigmaDeltaDropsTheResidualAtASceneCut)
		{
			// After a cut to an unrelated picture no residual is carried: every
			// pixel of the first new frame is the plain rounded value.
			const SigmaDeltaRun run = RunSigmaDelta(true, 4, 6, true);
			const int width = 128 + 4 * 8; // as RunSigmaDelta sizes it for speed 4
			int carriedPixels = 0, total = 0;
			for (int y = 0; y < 64; ++y)
				for (int x = 0; x < width; ++x)
				{
					const double value = SigmaDeltaTexture(x * 3 + 1000, y * 5 + 777);
					if (run.frames[4][y * width + x] != static_cast<int>(std::floor(value + 0.5)))
						++carriedPixels;
					++total;
				}
			Assert::IsTrue(carriedPixels * 50 <= total,
				(L"Pixels carrying a residual across the cut: " + std::to_wstring(carriedPixels)).c_str());
		}

		TEST_METHOD(SigmaDeltaDomainFollowsTheTarget)
		{
			auto repr = [](enum pl_color_levels levels, int sample, int color)
			{
				pl_color_repr r{};
				r.sys = PL_COLOR_SYSTEM_RGB;
				r.levels = levels;
				r.bits.sample_depth = sample;
				r.bits.color_depth = color;
				return r;
			};
			const auto limited8in10 = SigmaDeltaDomain::FromTarget(repr(PL_COLOR_LEVELS_LIMITED, 10, 8));
			Assert::IsTrue(limited8in10.supported && !limited8in10.full && limited8in10.sample == 10 && limited8in10.color == 8);
			const auto ten = SigmaDeltaDomain::FromTarget(repr(PL_COLOR_LEVELS_FULL, 10, 10));
			Assert::IsTrue(ten.supported && ten.full && ten.color == 10);
			const auto eight = SigmaDeltaDomain::FromTarget(repr(PL_COLOR_LEVELS_UNKNOWN, 0, 0));
			Assert::IsTrue(eight.supported && eight.full && eight.sample == 8 && eight.color == 8);
			Assert::IsFalse(SigmaDeltaDomain::FromTarget(repr(PL_COLOR_LEVELS_FULL, 16, 16)).supported);
			Assert::IsFalse(SigmaDeltaDomain::FromTarget(repr(PL_COLOR_LEVELS_FULL, 16, 0)).supported);
			// F55 / F74: explicit linkDepthOverride honours 8-bit link/setting on 10-bit target without exceeding sample depth.
			const auto override8in10 = SigmaDeltaDomain::FromTarget(repr(PL_COLOR_LEVELS_LIMITED, 10, 10), 8);
			Assert::IsTrue(override8in10.supported && override8in10.sample == 10 && override8in10.color == 8);
			const auto override10in8 = SigmaDeltaDomain::FromTarget(repr(PL_COLOR_LEVELS_LIMITED, 8, 8), 10);
			Assert::IsTrue(override10in8.supported && override10in8.sample == 8 && override10in8.color == 8);
			const auto overrideIgnored = SigmaDeltaDomain::FromTarget(repr(PL_COLOR_LEVELS_LIMITED, 10, 10), 7);
			Assert::IsTrue(overrideIgnored.supported && overrideIgnored.sample == 10 && overrideIgnored.color == 10);
		}

		// Hunt 2 L2: the quantiser's code limits are the codes libplacebo-beta's
		// output clamp keeps (fork patch 0002): reserved timing codes excluded,
		// footroom/headroom kept; derived from the depth, not listed per case.
		TEST_METHOD(SigmaDeltaCodeLimitsAreThePermissibleCodes)
		{
			const auto l8 = SigmaDeltaDomain::Limits(8, false);       // 8-bit, and 8-in-10 (stored as 4k)
			Assert::AreEqual(1.0, l8.min);
			Assert::AreEqual(254.0, l8.max);
			Assert::AreEqual(4.0, l8.min * 4.0);                      // 8-in-10: 4..1016
			Assert::AreEqual(1016.0, l8.max * 4.0);
			const auto l10 = SigmaDeltaDomain::Limits(10, false);
			Assert::AreEqual(4.0, l10.min);
			Assert::AreEqual(1019.0, l10.max);
			const auto l12 = SigmaDeltaDomain::Limits(12, false);
			Assert::AreEqual(16.0, l12.min);
			Assert::AreEqual(4079.0, l12.max);
			const auto f8 = SigmaDeltaDomain::Limits(8, true);
			Assert::AreEqual(0.0, f8.min);
			Assert::AreEqual(255.0, f8.max);
			const auto f10 = SigmaDeltaDomain::Limits(10, true);
			Assert::AreEqual(1023.0, f10.max);
		}

		// Hunt 2 L1: the residual bound includes the dither amplitude, so the
		// time average is unbiased at every fraction and every amplitude (the
		// old +-0.5 clamp gave up to ~0.06 code at amplitude 0.5).
		TEST_METHOD(SigmaDeltaMeanIsUnbiasedAtAnyDitherAmplitude)
		{
			const auto limits = DitherNeedWarpModel::ShaderLimits(8, false);
			const int n = 40000;
			double worst = 0.0;
			for (double amplitude : { 0.0, 0.15, 0.3, 0.5 })
				for (int i = 1; i < 40; ++i)
				{
					const double x = 100.0 + i * 0.025;
					for (float px : { 3.0f, 37.0f, 211.0f })
						worst = std::max(worst, std::fabs(SigmaDeltaMean(x, amplitude, limits, n, nullptr, nullptr, px) - x));
				}
			Logger::WriteMessage(("sigma-delta worst mean error: " + std::to_string(worst) + " code\n").c_str());
			// First-order loop with a bounded residual: |mean - x| <= bound / n.
			Assert::IsTrue(worst < 1e-3, L"the time average equals the input (no fraction-dependent bias)");

			// The old payload clamp (+-0.5) is what biased it: shown with the
			// same loop, so the test fails if the bound regresses.
			double oldWorst = 0.0;
			for (int i = 1; i < 40; ++i)
			{
				const double x = 100.0 + i * 0.025;
				double r = 0.0, sum = 0.0;
				for (int f = 0; f < n; ++f)
				{
					const double d = (SigmaDeltaDomain::Ign(37.0f, 11.0f, f) - 0.5) * 2.0 * 0.5;
					const double k = (std::min)((std::max)(std::floor(x + r + d + 0.5), limits.min), limits.max);
					r = (std::min)((std::max)(x + r - k, -0.5), 0.5);
					sum += k;
				}
				oldWorst = std::max(oldWorst, std::fabs(sum / n - x));
			}
			Assert::IsTrue(oldWorst > 0.01, L"the model reproduces the old clamp's bias (the test is meaningful)");
		}

		// Hunt 2 L2: near the outermost permissible codes the quantiser never
		// emits a reserved code, and the mean still lands on the input (the
		// feedback sees the code really emitted).
		TEST_METHOD(SigmaDeltaNeverEmitsReservedCodes)
		{
			const int n = 40000;
			struct Case { int bits; double x; };
			for (const Case c : { Case{ 8, 1.05 }, Case{ 8, 1.5 }, Case{ 8, 253.95 }, Case{ 8, 253.5 },
				Case{ 10, 4.2 }, Case{ 10, 1018.8 } })
				for (double amplitude : { 0.15, 0.5 })
				{
					const auto limits = DitherNeedWarpModel::ShaderLimits(c.bits, false);
					double lo = 0.0, hi = 0.0;
					const double mean = SigmaDeltaMean(c.x, amplitude, limits, n, &lo, &hi);
					Assert::IsTrue(lo >= limits.min && hi <= limits.max, L"no reserved timing code is emitted");
					Assert::IsTrue(std::fabs(mean - c.x) < 2e-3, L"the mean lands on the input next to the limits");
				}
			// Beyond the permissible range (an overshoot) the output pins to the
			// limit and the residual stays bounded (no wind-up): the moment the
			// input returns inside, the mean recovers.
			const auto limits = DitherNeedWarpModel::ShaderLimits(8, false);
			double r = 0.0;
			for (int f = 0; f < 1000; ++f)
				Assert::AreEqual(254.0, SigmaDeltaDomain::QuantiseStep(255.6, r, 0.0, limits, 0.15));
			Assert::IsTrue(r <= SigmaDeltaDomain::ResidualBound(0.15) + 1e-12, L"the residual is bounded at the limit");
			// Full range keeps every code, 0 and the top included.
			const auto full = DitherNeedWarpModel::ShaderLimits(8, true);
			double rf = 0.0;
			Assert::AreEqual(0.0, SigmaDeltaDomain::QuantiseStep(0.0, rf, 0.0, full, 0.15));
			rf = 0.0;
			Assert::AreEqual(255.0, SigmaDeltaDomain::QuantiseStep(255.0, rf, 0.0, full, 0.15));
		}

		// GEM-W1B V1 sigma-delta MUST-1 (CPU model, audit-W1B SHOULD-2): an exact code with a carried residual is emitted
		// unchanged and carries nothing on, so black 16 stays 16 and white 235 stays 235 (the old step dithered them into
		// 15/17 and 234/236). Residual preloaded as a carry from a neighbouring fractional level would leave it.
		TEST_METHOD(SigmaDeltaExactCodeTakesNoCarriedResidual)
		{
			const auto limits = DitherNeedWarpModel::ShaderLimits(8, false);
			for (const double x : { 16.0, 235.0 })
				for (const double amplitude : { 0.15, 0.5 })
					for (const double preload : { 0.3, -0.7 })
					{
						double r = preload;
						for (int frame = 0; frame < 64; ++frame)
						{
							const double d = (static_cast<double>(SigmaDeltaDomain::Ign(37.0f, 11.0f, frame)) - 0.5) * 2.0 * amplitude;
							const double k = SigmaDeltaDomain::QuantiseStep(x, r, d, limits, amplitude);
							Assert::AreEqual(x, k, 0.0, L"an exact code is never moved by a carried residual");
							Assert::AreEqual(0.0, r, 0.0, L"an exact code carries no residual on");
							if (frame % 2 == 1) r = preload;   // a fresh carry arrives again (a neighbour's residual)
						}
					}
			// A fractional level still carries (the guard is for exact codes only).
			double r = 0.3;
			const double k = SigmaDeltaDomain::QuantiseStep(16.4, r, 0.0, limits, 0.15);
			Assert::AreEqual(17.0, k, 0.0);
			Assert::AreEqual(16.4 + 0.3 - 17.0, r, 1e-12);
		}

		// P6-DITHERMODEL: CodeLimits carries the shader's black code (`Temporal sigma-delta.glsl` :566-568, black_code =
		// 16 * 2^(n-8) in limited range, 0 in full range), filled by Limits() from the same depth and range; a default
		// CodeLimits has black == min, so a caller that does not set it keeps the old clamp.
		TEST_METHOD(SigmaDeltaCodeLimitsCarryTheShadersBlackCode)
		{
			Assert::IsTrue(DitherNeedWarpModel::CodeLimitsHaveBlack(), L"SigmaDeltaDomain::CodeLimits has no black member");
			for (const int bits : { 8, 10 })
				for (const bool full : { false, true })
				{
					const SigmaDeltaDomain::CodeLimits l = SigmaDeltaDomain::Limits(bits, full);
					const double want = DitherNeedWarpModel::ShaderBlackCode(bits, full);
					Assert::AreEqual(want, DitherNeedWarpModel::BlackOf(l), 0.0, L"Limits() fills black as the shader's black_code");
					// Negative control: in limited range black is not the timing minimum, so black == min would fail above.
					if (!full)
						Assert::IsTrue(want > l.min, L"limited-range black lies above the timing minimum");
				}
			const SigmaDeltaDomain::CodeLimits d{};
			Assert::AreEqual(d.min, DitherNeedWarpModel::BlackOf(d), 0.0, L"a default CodeLimits has black == min");
		}

		// P6-DITHERMODEL: QuantiseStep mirrors the shader's code_min (:612-618): for x >= black the code never goes below black
		// (GEM-026, no dithering of legal content into BTB); for x < black the code may go down to the timing minimum (footroom
		// kept). The residual is x + r - k clamped to the bound, as in the shader. 8- and 10-bit limited range.
		TEST_METHOD(SigmaDeltaQuantiseStepClampsAtBlackOnlyFromBlackUp)
		{
			const double amplitude = 0.3;
			const double bound = SigmaDeltaDomain::ResidualBound(amplitude);
			for (const int bits : { 8, 10 })
			{
				const SigmaDeltaDomain::CodeLimits limits = DitherNeedWarpModel::ShaderLimits(bits, false);
				const double black = DitherNeedWarpModel::ShaderBlackCode(bits, false);
				// The contract case: x = black + 0.3, r = -0.6, d = 0.
				double r0 = -0.6;
				Assert::IsTrue(SigmaDeltaDomain::QuantiseStep(black + 0.3, r0, 0.0, limits, amplitude) >= black, L"x >= black: k >= black");
				int belowBlackWithoutClamp = 0;
				for (const double frac : { 1e-4, 0.3, 0.7, 0.999 })
					for (const double rIn : { -0.8, -0.6, -0.3, 0.0 })
						for (const double d : { -0.3, -0.15, 0.0 })
						{
							const double x = black + frac;
							double r = rIn;
							const double k = SigmaDeltaDomain::QuantiseStep(x, r, d, limits, amplitude);
							const double unclamped = std::floor(x + rIn + d + 0.5);
							Assert::IsTrue(k >= black, L"x >= black: the code never goes below black");
							Assert::AreEqual((std::max)(unclamped, black), k, 0.0, L"k = clamp(floor(x + r + d + 0.5), black, max)");
							Assert::AreEqual((std::min)((std::max)(x + rIn - k, -bound), bound), r, 0.0, L"r = clamp(x + r - k)");
							if (unclamped < black) ++belowBlackWithoutClamp;
						}
				Assert::IsTrue(belowBlackWithoutClamp > 0, L"some cases would go below black without the clamp (not vacuous)");

				// Below black the timing minimum is the only lower clamp: BTB content keeps its footroom.
				double r = -0.8;
				Assert::AreEqual(black - 1.0, SigmaDeltaDomain::QuantiseStep(black - 0.3, r, -0.3, limits, amplitude), 0.0,
					L"x < black may go below black");
				r = -0.8;
				Assert::AreEqual(limits.min, SigmaDeltaDomain::QuantiseStep(limits.min + 0.2, r, -0.3, limits, amplitude), 0.0,
					L"x < black clamps at the timing minimum");

				// Negative control: the old behaviour (black == min) lets x >= black go below black.
				const SigmaDeltaDomain::CodeLimits old = DitherNeedWarpModel::WithBlack(limits, limits.min);
				double ro = -0.8;
				Assert::AreEqual(black - 1.0, SigmaDeltaDomain::QuantiseStep(black + 0.3, ro, -0.3, old, amplitude), 0.0,
					L"negative control: without the black clamp x = black + 0.3 emits black - 1");
			}
			// Full range: black is the minimum 0, so nothing changes there.
			const SigmaDeltaDomain::CodeLimits full = DitherNeedWarpModel::ShaderLimits(10, true);
			double rf = -0.8;
			Assert::AreEqual(0.0, SigmaDeltaDomain::QuantiseStep(0.3, rf, -0.3, full, amplitude), 0.0);
		}

		// P6-DITHERMODEL: an exact code takes no dither either (`d = mix(d, 0, exact_code)`, shader :637-638), as well as no
		// carried residual in or out: at amplitude 0.5 float rounding can make d reach +0.5, which flipped floor(x + d + 0.5) by
		// one code. Every d, every preloaded r: k == x and r == 0 (BTB, black, mid grey, white, WTW).
		TEST_METHOD(SigmaDeltaQuantiseStepExactCodeIgnoresTheDither)
		{
			const double amplitude = 0.5;
			const SigmaDeltaDomain::CodeLimits limits = DitherNeedWarpModel::ShaderLimits(8, false);
			const double ds[] = { 0.49, 0.5, -0.5, -0.75, 0.9 };
			for (const double x : { 5.0, 16.0, 100.0, 235.0, 240.0 })
				for (const double d : ds)
					for (const double preload : { 0.0, 0.3, -0.7 })
					{
						double r = preload;
						Assert::AreEqual(x, SigmaDeltaDomain::QuantiseStep(x, r, d, limits, amplitude), 0.0, L"an exact code ignores d");
						Assert::AreEqual(0.0, r, 0.0, L"an exact code carries no residual on");
					}
			// Negative control: without the d guard, d = 0.5 and d = -0.75 move an exact code (the cases above discriminate).
			int moved = 0;
			for (const double d : ds)
				if (std::floor(100.0 + d + 0.5) != 100.0) ++moved;
			Assert::IsTrue(moved >= 2, L"negative control: un-zeroed dither moves an exact code");
		}

		// GEM-W1B V1 sigma-delta MUST-1 (WARP, audit-W1B SHOULD-2): the shader itself. A flat field at 16.4 builds a carried
		// residual, then the level steps to exactly 16 (inside the motion threshold, so the gate carries); with noise 0.15
		// every code of every later refresh is 16 (the old shader gave 15/17). Plain gate and motion compensation.
		TEST_METHOD(SigmaDeltaBlackSixteenStaysSixteenAfterACarry)
		{
			for (const bool motionCompensation : { false, true })
			{
				TargetLutGpuFixture fixture;
				Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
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
				ConfiguredShaderRule sigma;
				sigma.name = "sigma_delta";
				sigma.filename = "Temporal sigma-delta.glsl";
				sigma.stageOrder = 90;
				sigma.parameters = { { "enabled", "1" }, { "levels_full", "1" }, { "swapchain_bits", "8" },
					{ "noise_amplitude", "0.15" }, { "motion_threshold", "1" },
					{ "motion_compensation", motionCompensation ? "1" : "0" } };
				chain.Configure({ sigma });
				const int width = 128, height = 64;
				CustomHookChain::TemplateValues values;
				values.outputWidth = width;
				values.outputHeight = height;
				values.sourceWidth = width;
				values.sourceHeight = height;
				values.refreshHz = 60.0;
				values.sourceFps = 60.0;
				std::string log;
				fixture.CaptureLog(&log);
				chain.Ensure(values);
				fixture.CaptureLog(nullptr);
				std::vector<const pl_hook*> hooks;
				chain.Collect(false, hooks);
				Assert::AreEqual(size_t{ 1 }, hooks.size(), (L"libplacebo rejected the sigma-delta shader: " +
					std::wstring(log.begin(), log.end())).c_str());
				AssertCleanLibplaceboLog(log);
				const int build = 4, frames = build + 16;
				fixture.CaptureLog(&log);
				const std::vector<std::vector<int>> out = fixture.RenderSequence(hooks[0], width, height, frames,
					[build](int frame, int, int) { return frame < build ? 16.4 : 16.0; });
				fixture.CaptureLog(nullptr);
				AssertCleanLibplaceboLog(log);
				bool carried = false;
				for (int f = 0; f < build; ++f)
					for (int v : out[f]) carried = carried || v == 17;
				Assert::IsTrue(carried, L"16.4 must reach 17 on some refresh (a residual was built and carried)");
				for (int f = build; f < frames; ++f)
					for (size_t i = 0; i < out[f].size(); ++i)
						if (out[f][i] != 16)
							Assert::Fail((L"black 16 moved to " + std::to_wstring(out[f][i]) + L" at refresh " + std::to_wstring(f) +
								L" pixel " + std::to_wstring(i) + (motionCompensation ? L" (motion compensation)" : L" (plain gate)")).c_str());
			}
		}

		// W23-A3 S2-H3 (WARP): uninitialised rgba16f storage textures (RESID / RESID_NEXT / PREV / PREV_NEXT) can hold
		// NaN or Inf on frame 1. Pre-fix `abs(rs.a - VALID_TAG) >= 1e-3` evaluated to false on NaN (accepting garbage
		// rs.rgb), and pre-fix lacked any(isinf(rs.rgb)) / any(isinf(ps.rgb)) (clamping +Inf to +0.5). This test runs
		// the real expanded `shaders/Temporal sigma-delta.glsl` on WARP with a seed pass immediately before the
		// unmodified quantizer pass that pre-fills four 8x16 regions for the exact same input pixel (code 100.3,
		// full-range 8-bit, zero dither):
		//   Region 0 (x in [0, 8)):   NaN tag in rs.a + garbage +0.45 in rs.rgb -> must be rejected (output 100; pre-fix gave 101)
		//   Region 1 (x in [8, 16)):  +Inf in rs.rgb with VALID_TAG             -> must be rejected (output 100; pre-fix gave 101)
		//   Region 2 (x in [16, 24)): +Inf in ps.rgb with VALID_TAG & +0.45     -> must be rejected (output 100)
		//   Region 3 (x in [24, 32)): same-input negative control (Rule 3) -- VALID_TAG + finite ps.rgb + +0.45 residual ->
		//     MUST pass carried() and flip the exact same input pixel from 100 to 101, proving the seed pass ran and the
		//     carried() rejection in Regions 0..2 is non-vacuous.
		BEGIN_TEST_METHOD_ATTRIBUTE(SigmaDeltaCarriedRejectsNanAndInfStateTagOnFrameOne)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SigmaDeltaCarriedRejectsNanAndInfStateTagOnFrameOne)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			const int width = 32, height = 16;
			static const char* const kSeedPass = R"GLSL(//!HOOK OUTPUT
//!BIND HOOKED
//!BIND RESID
//!BIND PREV
//!BIND RESID_NEXT
//!BIND PREV_NEXT
//!SAVE S2H3_SEED
//!COMPONENTS 1
//!WIDTH HOOKED.w
//!HEIGHT HOOKED.h
//!DESC Test S2-H3: pre-fill sigma-delta rgba16f state with NaN/Inf/valid regions
//!COMPUTE 16 16

#define VALID_TAG (0.25 + 0.0078125 * mod(floor(instance_tag), 64.0))
#define INSTANCE_STAMP (1024.0 + mod(floor(instance_tag), 16776192.0))

void hook()
{
    ivec2 pos = ivec2(gl_GlobalInvocationID.xy);
    ivec2 size = imageSize(out_image);
    ivec2 state_size = imageSize(RESID);
    if (pos.x >= size.x || pos.y >= size.y || pos.x >= state_size.x || pos.y >= state_size.y)
        return;
    float qnan = uintBitsToFloat((pos.x < 100000) ? 0x7fc00000u : 0u);
    float pinf = uintBitsToFloat((pos.x < 100000) ? 0x7f800000u : 0u);
    vec4 rs;
    vec4 ps;
    if (pos.x < 8) {
        rs = vec4(0.45, 0.45, 0.45, qnan);
        ps = vec4(100.25, 100.25, 100.25, INSTANCE_STAMP);
    } else if (pos.x < 16) {
        rs = vec4(pinf, pinf, pinf, VALID_TAG);
        ps = vec4(100.25, 100.25, 100.25, INSTANCE_STAMP);
    } else if (pos.x < 24) {
        rs = vec4(0.45, 0.45, 0.45, VALID_TAG);
        ps = vec4(pinf, pinf, pinf, INSTANCE_STAMP);
    } else {
        rs = vec4(0.45, 0.45, 0.45, VALID_TAG);
        ps = vec4(100.25, 100.25, 100.25, INSTANCE_STAMP);
    }
    imageStore(RESID, pos, rs);
    imageStore(PREV, pos, ps);
    imageStore(RESID_NEXT, pos, rs);
    imageStore(PREV_NEXT, pos, ps);
    imageStore(out_image, pos, vec4(0.0));
}

)GLSL";
			CustomHookChain::Chain chain({
				[](const std::string& file, std::string& source, std::string& reason)
				{
					source = LoadBundledShader(file.c_str());
					if (source.empty())
					{
						reason = "bundled shader not found";
						return false;
					}
					const size_t descPos = source.find("//!DESC VideoProcessor temporal sigma-delta quantizer");
					if (descPos == std::string::npos)
					{
						reason = "quantizer pass marker not found";
						return false;
					}
					const size_t hookPos = source.rfind("//!HOOK OUTPUT", descPos);
					if (hookPos == std::string::npos)
					{
						reason = "quantizer pass //!HOOK OUTPUT not found";
						return false;
					}
					source.insert(hookPos, kSeedPass);
					return true;
				},
				[&fixture](const std::string& source) -> const pl_hook*
				{
					return pl_mpv_user_shader_parse(fixture.Gpu(), source.data(), source.size());
				},
				[](const pl_hook*& hook) { pl_mpv_user_shader_destroy(&hook); } });
			ConfiguredShaderRule sigma;
			sigma.name = "sigma_delta";
			sigma.filename = "Temporal sigma-delta.glsl";
			sigma.stageOrder = 90;
			sigma.parameters = { { "enabled", "1" }, { "levels_full", "1" }, { "swapchain_bits", "8" },
				{ "color_bits", "8" }, { "noise_amplitude", "0" }, { "motion_threshold", "1" },
				{ "motion_compensation", "0" } };
			chain.Configure({ sigma });
			CustomHookChain::TemplateValues values;
			values.outputWidth = width;
			values.outputHeight = height;
			values.sourceWidth = width;
			values.sourceHeight = height;
			values.refreshHz = 60.0;
			values.sourceFps = 60.0;
			std::string log;
			fixture.CaptureLog(&log);
			chain.Ensure(values);
			fixture.CaptureLog(nullptr);
			std::vector<const pl_hook*> hooks;
			chain.Collect(false, hooks);
			Assert::AreEqual(size_t{ 1 }, hooks.size(), (L"libplacebo rejected the S2-H3 seeded sigma-delta shader: " +
				std::wstring(log.begin(), log.end())).c_str());
			AssertCleanLibplaceboLog(log);

			fixture.CaptureLog(&log);
			const std::vector<std::vector<int>> out = fixture.RenderSequence(hooks[0], width, height, 1,
				[](int, int, int) { return 100.3; });
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
			Assert::AreEqual(size_t{ 1 }, out.size(), L"expected 1 rendered frame");
			Assert::AreEqual(static_cast<size_t>(width) * height, out[0].size(), L"unexpected output pixel count");

			for (int y = 0; y < height; ++y)
			{
				for (int x = 0; x < width; ++x)
				{
					const int got = out[0][static_cast<size_t>(y) * width + x];
					if (x < 8)
					{
						Assert::AreEqual(100, got,
							(L"S2-H3 Region 0 (NaN tag in rs.a + 0.45 garbage residual) corrupted pixel (" +
								std::to_wstring(x) + L"," + std::to_wstring(y) + L") to " + std::to_wstring(got)).c_str());
					}
					else if (x < 16)
					{
						Assert::AreEqual(100, got,
							(L"S2-H3 Region 1 (+Inf in rs.rgb with valid tag) corrupted pixel (" +
								std::to_wstring(x) + L"," + std::to_wstring(y) + L") to " + std::to_wstring(got)).c_str());
					}
					else if (x < 24)
					{
						Assert::AreEqual(100, got,
							(L"S2-H3 Region 2 (+Inf in ps.rgb with valid tag) corrupted pixel (" +
								std::to_wstring(x) + L"," + std::to_wstring(y) + L") to " + std::to_wstring(got)).c_str());
					}
					else
					{
						Assert::AreEqual(101, got,
							(L"S2-H3 Region 3 (same-input negative control: valid tag + finite ps + 0.45 residual) failed to carry at pixel (" +
								std::to_wstring(x) + L"," + std::to_wstring(y) + L"), got " + std::to_wstring(got)).c_str());
					}
				}
			}
		}

		// W23-A3 S2-H4 (WARP): exact output codes must never flicker at half-code dither amplitude (amp = 0.5).
		// Without zeroing d on exact codes, FP32 rounding of `x + d` for ign(pos, frame / 5) near 1.0 reaches
		// `x + 0.5f` (at x = 512.0f, 0.5 ULP is 2^-15 = 1/32768) and flips `floor(x + d + 0.5)` from 512 to 513
		// in both the enabled = 1 and enabled = 0 branches.
		// Runs the real expanded `shaders/Temporal sigma-delta.glsl` on WARP over a 64x64 (4,096 px) 10-bit
		// full-range grid for 12 refreshes (advancing frame / 5 across 0..11, which hits high ign values near 1.0),
		// with two Rule 3 same-input negative controls:
		//   (i)  The pre-fix un-zeroed FP32 formula on the exact same 64x64 x 12 (pos, frame/5) coordinates at
		//        x = 512.0f, amp = 0.5f MUST produce > 0 flipped pixels (proving the FP32 rounding hazard is real).
		//   (ii) A non-exact fractional 10-bit input (1026.25 / 2048.0, landing on 1026/2048 = 512.4990 codes on
		//        both truncating and rounding rgba16f stores, outside the exact-code snap window) on the exact same
		//        shader MUST still dither across {512, 513} on frame 0 (r = 0) in both enabled = 1 and enabled = 0
		//        branches (proving d was not globally disabled).
		BEGIN_TEST_METHOD_ATTRIBUTE(SigmaDeltaExactCodeNeverFlickersAtHalfCodeAmplitude)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SigmaDeltaExactCodeNeverFlickersAtHalfCodeAmplitude)
		{
			constexpr int width = 64;
			constexpr int height = 64;
			constexpr int frames = 12;
			constexpr int exactCode = 512;
			constexpr float exactValue = static_cast<float>(exactCode) / 1023.0f;
			// Quarter rgba16f step above 1026/2048 (= 512.4990 codes): truncating and rounding rgba16f stores
			// both hold 1026/2048 (offset +0.4990 > above 0.2598, so the exact-code snap does not fire), and
			// an rgba32f store holds 512.6239 (also strictly fractional and outside the 1e-3 snap).
			constexpr float fractionalValue = 1026.25f / 2048.0f;

			// Rule 3 negative control (i): prove the un-zeroed FP32 rounding hazard genuinely flips > 0 pixels
			// on this exact 64x64 x 12 (pos, frame/5) grid at x = 512.0f, amp = 0.5f.
			int unzeroedFlips = 0;
			for (int f = 0; f < frames; ++f)
			{
				for (int y = 0; y < height; ++y)
				{
					for (int x = 0; x < width; ++x)
					{
						const float ign = SigmaDeltaDomain::Ign(static_cast<float>(x), static_cast<float>(y), f);
						const float d = (ign - 0.5f) * 2.0f * 0.5f;
						const float xPlusD = static_cast<float>(exactCode) + d;
						const int unzeroed = static_cast<int>(std::floor(xPlusD + 0.5f));
						if (unzeroed != exactCode)
							++unzeroedFlips;
					}
				}
			}
			Assert::IsTrue(unzeroedFlips > 0,
				L"S2-H4 negative control (i): un-zeroed FP32 floor(512 + d + 0.5) must flip > 0 pixels on the 64x64 x 12 grid");

			auto renderTenBitFrames = [&](bool enabled, float sourceValue, int frameCount) -> std::vector<std::vector<uint32_t>>
			{
				TargetLutGpuFixture fixture;
				Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
				pl_gpu gpu = fixture.Gpu();

				struct LogCaptureGuard
				{
					TargetLutGpuFixture& owner;
					~LogCaptureGuard() { owner.CaptureLog(nullptr); }
				};
				struct TexGuard
				{
					pl_gpu owner;
					pl_tex tex = nullptr;
					~TexGuard()
					{
						if (tex)
							pl_tex_destroy(owner, &tex);
					}
				};

				CustomHookChain::Chain chain(SigmaLoader(fixture));
				ConfiguredShaderRule sigma;
				sigma.name = "sigma_delta";
				sigma.filename = "Temporal sigma-delta.glsl";
				sigma.stageOrder = 90;
				sigma.parameters = {
					{ "enabled", enabled ? "1" : "0" },
					{ "levels_full", "1" },
					{ "swapchain_bits", "10" },
					{ "color_bits", "10" },
					{ "noise_amplitude", "0.5" },
					{ "motion_compensation", "0" }
				};
				chain.Configure({ sigma });
				CustomHookChain::TemplateValues values;
				values.outputWidth = values.sourceWidth = width;
				values.outputHeight = values.sourceHeight = height;
				values.refreshHz = values.sourceFps = 60.0;

				std::string log;
				{
					LogCaptureGuard guard{ fixture };
					fixture.CaptureLog(&log);
					chain.Ensure(values);
				}
				std::vector<const pl_hook*> hooks;
				chain.Collect(false, hooks);
				Assert::AreEqual(size_t{ 1 }, hooks.size(),
					(L"libplacebo rejected Temporal sigma-delta.glsl: " + std::wstring(log.begin(), log.end())).c_str());
				AssertCleanLibplaceboLog(log);

				pl_fmt sourceFormat = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
				Assert::IsNotNull(sourceFormat, L"No sampleable RGBA32F source format");
				pl_fmt targetFormat = nullptr;
				const auto targetCaps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE);
				for (int i = 0; i < gpu->num_formats; ++i)
				{
					pl_fmt f = gpu->formats[i];
					if (f->type == PL_FMT_UNORM && f->num_components == 4 && f->component_depth[0] == 10 &&
						f->texel_size == 4 && (f->caps & targetCaps) == targetCaps && f->host_bits[0] == 10)
					{
						targetFormat = f;
						break;
					}
				}
				Assert::IsNotNull(targetFormat, L"No host-readable RGB10A2 target format");

				const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
				std::vector<float> texels(pixelCount * 4);
				for (size_t i = 0; i < pixelCount; ++i)
				{
					texels[i * 4 + 0] = sourceValue;
					texels[i * 4 + 1] = sourceValue;
					texels[i * 4 + 2] = sourceValue;
					texels[i * 4 + 3] = 1.0f;
				}

				pl_tex_params sp{};
				sp.w = width;
				sp.h = height;
				sp.format = sourceFormat;
				sp.sampleable = true;
				sp.initial_data = texels.data();
				TexGuard sourceGuard{ gpu, pl_tex_create(gpu, &sp) };
				Assert::IsNotNull(sourceGuard.tex, L"Failed to create 64x64 source texture");

				pl_tex_params tp{};
				tp.w = width;
				tp.h = height;
				tp.format = targetFormat;
				tp.renderable = true;
				tp.host_readable = true;
				TexGuard targetGuard{ gpu, pl_tex_create(gpu, &tp) };
				Assert::IsNotNull(targetGuard.tex, L"Failed to create 64x64 RGB10A2 target texture");

				pl_frame image = TargetLutGpuFixture::MakeRgbFrame(sourceGuard.tex);
				pl_frame output = TargetLutGpuFixture::MakeRgbFrame(targetGuard.tex);
				output.repr.levels = PL_COLOR_LEVELS_FULL;
				output.repr.bits.sample_depth = 10;
				output.repr.bits.color_depth = 10;
				output.repr.bits.bit_shift = 0;

				pl_render_params params = pl_render_fast_params;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.hooks = hooks.data();
				params.num_hooks = static_cast<int>(hooks.size());

				std::vector<std::vector<uint32_t>> rendered;
				rendered.reserve(static_cast<size_t>(frameCount));
				{
					LogCaptureGuard guard{ fixture };
					fixture.CaptureLog(&log);
					for (int f = 0; f < frameCount; ++f)
					{
						Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &output, &params),
							L"pl_render_image failed for S2-H4 10-bit frame");
						pl_gpu_finish(gpu);
						std::vector<uint32_t> pixels(pixelCount, 0u);
						pl_tex_transfer_params download{};
						download.tex = targetGuard.tex;
						download.ptr = pixels.data();
						Assert::IsTrue(pl_tex_download(gpu, &download), L"pl_tex_download failed for S2-H4");
						rendered.push_back(std::move(pixels));
					}
				}
				AssertCleanLibplaceboLog(log);
				return rendered;
			};

			// Protected behavior: BOTH enabled = 1 and enabled = 0 branches must emit exact code 512 on
			// EVERY pixel of the 64x64 grid across all 12 refreshes (zero pixels flicker to 513 or 511).
			for (const bool enabled : { true, false })
			{
				const std::wstring branch = enabled ? L"enabled=1" : L"enabled=0";
				const std::vector<std::vector<uint32_t>> exactFrames = renderTenBitFrames(enabled, exactValue, frames);
				Assert::AreEqual(static_cast<size_t>(frames), exactFrames.size(), L"unexpected frame count");
				for (int f = 0; f < frames; ++f)
				{
					Assert::AreEqual(static_cast<size_t>(width) * static_cast<size_t>(height), exactFrames[f].size(),
						L"unexpected pixel count");
					for (int y = 0; y < height; ++y)
					{
						for (int x = 0; x < width; ++x)
						{
							const uint32_t pixel = exactFrames[f][static_cast<size_t>(y) * width + x];
							const int r = static_cast<int>(pixel & 1023u);
							const int g = static_cast<int>((pixel >> 10) & 1023u);
							const int b = static_cast<int>((pixel >> 20) & 1023u);
							if (r != exactCode || g != exactCode || b != exactCode)
							{
								Assert::Fail((L"S2-H4 exact code 512 flickered at amp=0.5 (" + branch +
									L", refresh " + std::to_wstring(f) + L", pixel " +
									std::to_wstring(x) + L"," + std::to_wstring(y) +
									L"): got R=" + std::to_wstring(r) + L" G=" + std::to_wstring(g) +
									L" B=" + std::to_wstring(b)).c_str());
							}
						}
					}
				}

				// Rule 3 negative control (ii): a non-exact fractional input on the exact same shader
				// must still dither across {512, 513} on frame 0 (r = 0), proving d was not globally disabled.
				const std::vector<std::vector<uint32_t>> fracFrames = renderTenBitFrames(enabled, fractionalValue, 1);
				Assert::AreEqual(size_t{ 1 }, fracFrames.size(), L"expected 1 fractional negative-control frame");
				int count512 = 0;
				int count513 = 0;
				for (const uint32_t pixel : fracFrames[0])
				{
					const int r = static_cast<int>(pixel & 1023u);
					const int g = static_cast<int>((pixel >> 10) & 1023u);
					const int b = static_cast<int>((pixel >> 20) & 1023u);
					Assert::IsTrue((r == 512 || r == 513) && g == r && b == r,
						(L"S2-H4 fractional control (" + branch + L") emitted out-of-range code: R=" +
							std::to_wstring(r) + L" G=" + std::to_wstring(g) + L" B=" + std::to_wstring(b)).c_str());
					if (r == 512)
						++count512;
					else
						++count513;
				}
				Assert::IsTrue(count512 > 0 && count513 > 0,
					(L"S2-H4 negative control (ii) (" + branch + L"): fractional input must dither across {512, 513} " +
						L"(count512=" + std::to_wstring(count512) + L", count513=" + std::to_wstring(count513) + L")").c_str());
			}
		}

		// W23-A3 AC#2 / GEM-026 / GEM-SD-CARRY (WARP): in limited-range 8-bit output, a legal near-black
		// pixel (x = 16.25, outside the exact-code snap window) must never dither below studio black into
		// BTB (code < 16) even at half-code dither amplitude (amp = 0.5), while remaining actively dithered
		// and unbiased around 16.25. Simultaneously, true BTB footroom (x = 12.5 < 16) on the exact same
		// frame must pass through untouched (ADR-0002), never clamped up to 16.
		// Rule 3 same-input negative control: the pre-fix unclamped quantiser (code_min = timing_min = 1.0)
		// on the exact same left-half 16x16 x 32 (x, y, frame/5) grid at x = 16.25, amp = 0.5 MUST emit
		// BTB code 15 (unclampedBtbCount > 0), proving the BTB-excursion hazard was real.
		BEGIN_TEST_METHOD_ATTRIBUTE(SigmaDeltaNearBlackNeverEmitsBtbWhileTrueBtbPassesThrough)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SigmaDeltaNearBlackNeverEmitsBtbWhileTrueBtbPassesThrough)
		{
			constexpr int width = 32;
			constexpr int height = 16;
			constexpr int halfWidth = width / 2;
			constexpr int frames = 32;
			constexpr double leftCode = 16.25;
			constexpr double rightCode = 12.5;
			constexpr double amplitude = 0.5;
			constexpr double residBound = 0.5 + amplitude;

			// Rule 3 same-input negative control: pre-fix unclamped loop (code_min = 1.0, code_max = 254.0)
			// on the exact same left-half 16x16 x 32 coordinates at x = 16.25, amp = 0.5 must emit BTB code 15.
			int unclampedBtbCount = 0;
			for (int y = 0; y < height; ++y)
			{
				for (int x = 0; x < halfWidth; ++x)
				{
					double r = 0.0;
					for (int f = 0; f < frames; ++f)
					{
						const double d = (static_cast<double>(SigmaDeltaDomain::Ign(
							static_cast<float>(x), static_cast<float>(y), f)) - 0.5) * 2.0 * amplitude;
						const double k = (std::min)((std::max)(std::floor(leftCode + r + d + 0.5), 1.0), 254.0);
						r = (std::min)((std::max)(leftCode + r - k, -residBound), residBound);
						if (static_cast<int>(k) < 16)
							++unclampedBtbCount;
					}
				}
			}
			Assert::IsTrue(unclampedBtbCount > 0,
				L"GEM-026 negative control: pre-fix unclamped sigma-delta at x=16.25, amp=0.5 must emit BTB (< 16)");

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();

			struct LogCaptureGuard
			{
				TargetLutGpuFixture& owner;
				~LogCaptureGuard() { owner.CaptureLog(nullptr); }
			};
			struct TexGuard
			{
				pl_gpu owner;
				pl_tex tex = nullptr;
				~TexGuard()
				{
					if (tex)
						pl_tex_destroy(owner, &tex);
				}
			};

			CustomHookChain::Chain chain(SigmaLoader(fixture));
			ConfiguredShaderRule sigma;
			sigma.name = "sigma_delta";
			sigma.filename = "Temporal sigma-delta.glsl";
			sigma.stageOrder = 90;
			sigma.parameters = {
				{ "enabled", "1" },
				{ "levels_full", "0" },
				{ "swapchain_bits", "8" },
				{ "color_bits", "8" },
				{ "noise_amplitude", "0.5" },
				{ "motion_compensation", "0" }
			};
			chain.Configure({ sigma });
			CustomHookChain::TemplateValues values;
			values.outputWidth = values.sourceWidth = width;
			values.outputHeight = values.sourceHeight = height;
			values.refreshHz = values.sourceFps = 60.0;

			std::string log;
			{
				LogCaptureGuard guard{ fixture };
				fixture.CaptureLog(&log);
				chain.Ensure(values);
			}
			std::vector<const pl_hook*> hooks;
			chain.Collect(false, hooks);
			Assert::AreEqual(size_t{ 1 }, hooks.size(),
				(L"libplacebo rejected Temporal sigma-delta.glsl: " + std::wstring(log.begin(), log.end())).c_str());
			AssertCleanLibplaceboLog(log);

			pl_fmt sourceFormat = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(sourceFormat, L"No sampleable RGBA32F source format");
			pl_fmt targetFormat = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(targetFormat, L"No host-readable RGBA8 target format");

			// Full-range float RGB source values that libplacebo's 8-bit limited-range encoding maps to
			// 16.25 / 255.0 on the left half (legal near-black) and 12.5 / 255.0 on the right half (true BTB).
			constexpr float leftSource = static_cast<float>((leftCode - 16.0) / 219.0);
			constexpr float rightSource = static_cast<float>((rightCode - 16.0) / 219.0);
			const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
			std::vector<float> texels(pixelCount * 4);
			for (int y = 0; y < height; ++y)
			{
				for (int x = 0; x < width; ++x)
				{
					const float v = (x < halfWidth) ? leftSource : rightSource;
					float* dst = &texels[(static_cast<size_t>(y) * width + x) * 4];
					dst[0] = v;
					dst[1] = v;
					dst[2] = v;
					dst[3] = 1.0f;
				}
			}

			pl_tex_params sp{};
			sp.w = width;
			sp.h = height;
			sp.format = sourceFormat;
			sp.sampleable = true;
			sp.initial_data = texels.data();
			TexGuard sourceGuard{ gpu, pl_tex_create(gpu, &sp) };
			Assert::IsNotNull(sourceGuard.tex, L"Failed to create 32x16 RGBA32F source texture");

			pl_tex_params tp{};
			tp.w = width;
			tp.h = height;
			tp.format = targetFormat;
			tp.renderable = true;
			tp.host_readable = true;
			TexGuard targetGuard{ gpu, pl_tex_create(gpu, &tp) };
			Assert::IsNotNull(targetGuard.tex, L"Failed to create 32x16 RGBA8 target texture");

			pl_frame image = TargetLutGpuFixture::MakeRgbFrame(sourceGuard.tex);
			pl_frame output = TargetLutGpuFixture::MakeRgbFrame(targetGuard.tex);
			output.repr.levels = PL_COLOR_LEVELS_LIMITED;
			output.repr.bits.sample_depth = 8;
			output.repr.bits.color_depth = 8;
			output.repr.bits.bit_shift = 0;

			pl_render_params params = pl_render_fast_params;
			params.dither_params = nullptr;
			params.error_diffusion = nullptr;
			params.hooks = hooks.data();
			params.num_hooks = static_cast<int>(hooks.size());

			int leftCount16 = 0;
			int leftCount17 = 0;
			int rightCount12 = 0;
			int rightCount13 = 0;
			double leftSum = 0.0;
			double rightSum = 0.0;
			const int halfSamples = halfWidth * height * frames;

			{
				LogCaptureGuard guard{ fixture };
				fixture.CaptureLog(&log);
				std::vector<RgbaPixel> pixels(pixelCount);
				for (int f = 0; f < frames; ++f)
				{
					Assert::IsTrue(pl_render_image(fixture.Renderer(), &image, &output, &params),
						L"pl_render_image failed for GEM-026 limited-range 8-bit frame");
					pl_gpu_finish(gpu);
					pl_tex_transfer_params download{};
					download.tex = targetGuard.tex;
					download.ptr = pixels.data();
					Assert::IsTrue(pl_tex_download(gpu, &download), L"pl_tex_download failed for GEM-026");

					for (int y = 0; y < height; ++y)
					{
						for (int x = 0; x < width; ++x)
						{
							const RgbaPixel p = pixels[static_cast<size_t>(y) * width + x];
							const int code = static_cast<int>(p.r);
							Assert::IsTrue(p.g == p.r && p.b == p.r,
								(L"GEM-026 neutral gray channel mismatch at refresh " + std::to_wstring(f) +
									L" (" + std::to_wstring(x) + L"," + std::to_wstring(y) + L"): R=" +
									std::to_wstring(p.r) + L" G=" + std::to_wstring(p.g) + L" B=" +
									std::to_wstring(p.b)).c_str());

							if (x < halfWidth)
							{
								Assert::IsTrue(code >= 16,
									(L"GEM-026 near-black legal pixel (x=16.25) emitted BTB code " +
										std::to_wstring(code) + L" at refresh " + std::to_wstring(f) +
										L" (" + std::to_wstring(x) + L"," + std::to_wstring(y) + L")").c_str());
								if (code == 16)
									++leftCount16;
								else if (code == 17)
									++leftCount17;
								leftSum += static_cast<double>(code);
							}
							else
							{
								// True BTB (x = 12.5 < 16): must stay in BTB footroom (never clamped to 16),
								// bounded by the first-order loop envelope floor(12.5 +- (residBound + amp) + 0.5) in [11, 14].
								Assert::IsTrue(code >= 11 && code <= 14,
									(L"GEM-026 true BTB pixel (x=12.5) left BTB envelope [11,14] with code " +
										std::to_wstring(code) + L" at refresh " + std::to_wstring(f) +
										L" (" + std::to_wstring(x) + L"," + std::to_wstring(y) + L")").c_str());
								if (code == 12)
									++rightCount12;
								else if (code == 13)
									++rightCount13;
								rightSum += static_cast<double>(code);
							}
						}
					}
				}
			}
			AssertCleanLibplaceboLog(log);

			// First-order loop deterministic static mean bound: residBound / frames + rgba16f store step (~0.016) < 0.05.
			const double leftMean = leftSum / static_cast<double>(halfSamples);
			const double rightMean = rightSum / static_cast<double>(halfSamples);
			Assert::IsTrue(leftCount16 > 0 && leftCount17 > 0,
				(L"GEM-026 near-black legal pixel (x=16.25) must actively dither across 16 and 17 (count16=" +
					std::to_wstring(leftCount16) + L", count17=" + std::to_wstring(leftCount17) + L")").c_str());
			Assert::IsTrue(std::fabs(leftMean - leftCode) < 0.05,
				(L"GEM-026 near-black legal mean biased away from 16.25: got " + std::to_wstring(leftMean)).c_str());
			Assert::IsTrue(rightCount12 > 0 && rightCount13 > 0,
				(L"GEM-026 true BTB pixel (x=12.5) must actively dither across 12 and 13 (count12=" +
					std::to_wstring(rightCount12) + L", count13=" + std::to_wstring(rightCount13) + L")").c_str());
			Assert::IsTrue(std::fabs(rightMean - rightCode) < 0.05,
				(L"GEM-026 true BTB mean biased away from 12.5: got " + std::to_wstring(rightMean)).c_str());
		}

		// Gate verify 2026-10-17: the sigma-delta on the GPU is unbiased. Flat patches at every
		// 10-bit level and at off-grid levels (every 1/32 code around chosen codes, exactly
		// representable in the rgba16f OUTPUT texture) go through the shader for 192 static
		// refreshes in each output mode (8-in-10 limited, 8-in-10 full, true 10-bit
		// limited and full), on 7.360's rgba16f output pass. Asserted for the sigma-delta alone:
		// (1) off-grid levels a quarter code or more (and more than one rgba16f step) from a code
		// (near 10-bit white the store holds only half codes): each patch's spatio-temporal mean
		// equals the value the hook receives within the first-order loop's deterministic bound
		// (2 x 0.65 / 192 code) plus float slack, 0.02 code; (2) every level: the mean is within
		// one rgba16f step (x1.05) of the level - the exact-code snap may move a value by no more
		// than the store's own uncertainty (one step below a code with a truncating store, half a
		// step above). The old fixed 0.13-code window moved levels by up to 0.13 code (half a 10-bit
		// code at 8 bits), eight steps near black. The CPU model
		// (SigmaDeltaMeanIsUnbiasedAtAnyDitherAmplitude) does not run the snap; this does.
		// VP_TEST_SIGMA_SHADER_DIR loads the shaders from another tree (A/B against a base build);
		// VP_TEST_SIGMA_BIAS_OUT writes the report to a file. The LED hook + encoding repair chain (as
		// the renderer assembles it on 7.360) is reported, not asserted: its offset is the repair's
		// and the rgba16f stores', not the quantiser's (the Beta's rgba32f output pass removes it).
		TEST_METHOD(SigmaDeltaFlatFieldMeanIsUnbiasedOnTheGpu)
		{
			std::string dir;
			{
				char* value = nullptr;
				size_t length = 0;
				if (_dupenv_s(&value, &length, "VP_TEST_SIGMA_SHADER_DIR") == 0 && value) dir = value;
				std::free(value);
			}
			const ChainGpuProbe::ShaderSource source = [dir](const char* file) -> std::string
			{
				if (dir.empty()) return LoadBundledShader(file);
				std::ifstream input(dir + "\\" + file, std::ios::binary);
				std::string text{ std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>() };
				std::string reason;
				CustomHookChain::ExpandVpIncludes(text, reason);   // W2-C8: as the hook chain
				return text;
			};
			const double significant = 0.02;
			std::string report = "sigma-delta flat-field bias (shaders: " + (dir.empty() ? std::string("bundled") : dir) + ")\n";
			double worstLoop = 0.0, worstStore = 0.0, worstChainRatio = 0.0;
			size_t checkedLoop = 0, checkedChain = 0;
			for (const SigmaDeltaBiasProbe::Mode& mode : SigmaDeltaBiasProbe::Modes())
				for (const bool chain : { false, true })
				{
					TargetLutGpuFixture fixture;
					Assert::IsTrue(fixture.Create());
					const SigmaDeltaBiasProbe::Report rep = SigmaDeltaBiasProbe::Run(fixture.Gpu(), fixture.Renderer(), source, mode,
						false, chain, true);
					report += SigmaDeltaBiasProbe::Summarise(std::string(mode.name) + (chain ? ", LED hook + repair + sigma-delta" :
						", sigma-delta alone"), rep, significant);
					Assert::IsTrue(rep.ok, ExtendedRangeGpuProbe::ToWide(report).c_str());
					Assert::AreEqual(rep.levels.size(), rep.results.size());
					Assert::AreEqual(0, rep.nonGrid, L"8-in-10 output readback must land on exact 4k grid");
					if (chain)
					{
						// S4-L2 (Rule 1 analytical 2-store D3D11 rgba16f truncation + exact-snap triangle inequality): when chain == true on 7.360,
						// (1) PRE_OUTPUT stores full-range source v into an rgba16f RTV, truncating by <= HalfStep(v) * dOutDv output codes
						//     (at L=503..511 where v >= 0.5 while out < 0.5, HalfStep(v) == 2 * HalfStep(out));
						// (2) OutputEncodingRepair writes a second rgba16f OUTPUT RTV, truncating by <= 1.00 * storeStep;
						// (3) Temporal sigma-delta's exact-code window [-1.04, +0.52] * step16 can snap down by <= 0.52 * storeStep
						//     while xHook = HalfNearest(out) * scale rounds up by <= 0.50 * storeStep (sum = 2.02 * storeStep);
						// (4) plus the deterministic 192-frame static loop bound rep.bound + float slack significant.
						const double dOutDv = (mode.full ? 1.0 : (mode.colorDepth > 9 ? 876.0 / 1023.0 : 219.0 / 255.0)) *
							SigmaDeltaBiasProbe::InScale(mode);
						for (size_t i = 0; i < rep.levels.size(); ++i)
						{
							if (rep.levels[i].xExact >= rep.codeMin && rep.levels[i].xExact <= rep.codeMax)
							{
								++checkedChain;
								Assert::IsTrue(rep.results[i].hi - rep.results[i].lo <= 2 * static_cast<int>(rep.unit10),
									ExtendedRangeGpuProbe::ToWide("chain static quantization span exceeded 2 output codes\n" + report).c_str());
								const double levelChainLimit = SigmaDeltaBiasProbe::HalfStep(rep.levels[i].v) * dOutDv +
									(1.0 + 0.52 + 0.50) * rep.results[i].storeStep + rep.bound + significant;
								Assert::IsTrue(std::fabs(rep.results[i].errHook) <= levelChainLimit,
									ExtendedRangeGpuProbe::ToWide("chain level mean exceeded 2-pass rgba16f truncation + loop bound\n" + report).c_str());
								worstChainRatio = (std::max)(worstChainRatio, std::fabs(rep.results[i].errHook) / levelChainLimit);
							}
						}
						continue;
					}
					worstStore = (std::max)(worstStore, SigmaDeltaBiasProbe::WorstAgainstStore(rep, significant));
					for (size_t i = 0; i < rep.levels.size(); ++i)
						if (rep.levels[i].family == 1 && std::fabs(rep.levels[i].offset) >= 0.25 &&
							std::fabs(rep.levels[i].xExact - std::round(rep.levels[i].xExact)) > 1.05 * rep.results[i].storeStep &&
							rep.levels[i].xExact >= rep.codeMin && rep.levels[i].xExact <= rep.codeMax)
						{
							++checkedLoop;
							worstLoop = (std::max)(worstLoop, std::fabs(rep.results[i].errHook));
						}
				}
			Assert::IsTrue(checkedLoop > 0, L"expected at least one non-exact-code family-1 level to be checked");
			Assert::IsTrue(checkedChain > 0, L"expected chain==true levels to be checked");
			Assert::IsTrue(worstChainRatio <= 1.0, ExtendedRangeGpuProbe::ToWide(
				std::string("LED hook + repair + sigma-delta chain mean drifted beyond analytical 2-pass rgba16f truncation budget\n") + report).c_str());
			{
				char* value = nullptr;
				size_t length = 0;
				if (_dupenv_s(&value, &length, "VP_TEST_SIGMA_BIAS_OUT") == 0 && value)
					std::ofstream(value, std::ios::binary) << report;
				std::free(value);
			}
			Logger::WriteMessage(report.c_str());
			char verdict[200];
			std::snprintf(verdict, sizeof(verdict), "sigma-delta alone: loop worst %.4f code (limit %.2f); worst against the rgba16f step %.2f (limit 1)\n",
				worstLoop, significant, worstStore);
			Logger::WriteMessage(verdict);
			Assert::IsTrue(worstLoop <= significant, ExtendedRangeGpuProbe::ToWide(
				std::string("the sigma-delta's mean misses its input away from a code (a loop bias)\n") + verdict + report).c_str());
			Assert::IsTrue(worstStore <= 1.0, ExtendedRangeGpuProbe::ToWide(
				std::string("the exact-code snap moves a level by more than the rgba16f store's step (a snap bias)\n") + verdict + report).c_str());
		}

		// Cross-language fixed vectors: the same table is in tools/eval/sigma_delta_vectors.json and
		// is asserted by tools/eval/test_sigma_delta_vectors.py against the numpy port. Exact equality
		// (hex-float literals; QuantiseStep is double, Ign is float).
		TEST_METHOD(CrossLanguageFixedVectors)
		{
			struct Case
			{
				double x, amplitude;
				int bits;
				bool full;
				float px, py;
				int k[16];
				double r[16];
			};
			const Case cases[] = {
				{ 100.3, 0.15, 8, false, 3.0f, 5.0f, { 100, 101, 100, 100, 101, 100, 100, 100, 101, 100, 100, 101, 100, 100, 101, 100 }, { 0x1.3333333333300p-2, -0x1.9999999999a00p-2, -0x1.9999999999c00p-4, 0x1.9999999999800p-3, -0x1.0000000000080p-1, -0x1.9999999999c00p-3, 0x1.9999999999400p-4, 0x1.9999999999800p-2, -0x1.3333333333500p-2, -0x1.0000000000000p-45, 0x1.3333333333100p-2, -0x1.9999999999c00p-2, -0x1.999999999a400p-4, 0x1.9999999999400p-3, -0x1.0000000000180p-1, -0x1.999999999a000p-3 } },
				{ 1.05, 0.5, 8, false, 37.0f, 11.0f, { 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 }, { -0x1.e666666666666p-1, -0x1.cccccccccccccp-1, -0x1.b333333333332p-1, -0x1.9999999999998p-1, -0x1.7fffffffffffep-1, -0x1.6666666666664p-1, -0x1.4cccccccccccap-1, -0x1.3333333333330p-1, -0x1.1999999999996p-1, -0x1.ffffffffffff8p-2, -0x1.cccccccccccc4p-2, -0x1.9999999999990p-2, -0x1.666666666665cp-2, -0x1.3333333333328p-2, -0x1.fffffffffffe8p-3, -0x1.9999999999980p-3 } },
				{ 253.95, 0.15, 8, false, 211.0f, 2.0f, { 254, 254, 254, 254, 254, 254, 254, 254, 254, 254, 253, 254, 254, 254, 254, 254 }, { -0x1.999999999a000p-5, -0x1.999999999a000p-4, -0x1.3333333333800p-3, -0x1.999999999a000p-3, -0x1.0000000000400p-2, -0x1.3333333333800p-2, -0x1.6666666666c00p-2, -0x1.999999999a000p-2, -0x1.cccccccccd400p-2, -0x1.0000000000400p-1, 0x1.cccccccccc400p-2, 0x1.9999999999000p-2, 0x1.6666666665c00p-2, 0x1.3333333332800p-2, 0x1.fffffffffe800p-3, 0x1.9999999998000p-3 } },
				{ 255.6, 0.15, 8, false, 9.0f, 9.0f, { 254, 254, 254, 254, 254, 254, 254, 254, 254, 254, 254, 254, 254, 254, 254, 254 }, { 0x1.4cccccccccccdp-1, 0x1.4cccccccccccdp-1, 0x1.4cccccccccccdp-1, 0x1.4cccccccccccdp-1, 0x1.4cccccccccccdp-1, 0x1.4cccccccccccdp-1, 0x1.4cccccccccccdp-1, 0x1.4cccccccccccdp-1, 0x1.4cccccccccccdp-1, 0x1.4cccccccccccdp-1, 0x1.4cccccccccccdp-1, 0x1.4cccccccccccdp-1, 0x1.4cccccccccccdp-1, 0x1.4cccccccccccdp-1, 0x1.4cccccccccccdp-1, 0x1.4cccccccccccdp-1 } },
				{ 4.2, 0.3, 10, false, 64.0f, 7.0f, { 4, 4, 4, 5, 4, 4, 4, 4, 5, 4, 4, 4, 4, 5, 4, 4 }, { 0x1.99999999999a0p-3, 0x1.99999999999a0p-2, 0x1.3333333333338p-1, -0x1.9999999999980p-3, 0x1.0000000000000p-50, 0x1.99999999999c0p-3, 0x1.99999999999b0p-2, 0x1.3333333333340p-1, -0x1.9999999999960p-3, 0x1.0000000000000p-49, 0x1.99999999999e0p-3, 0x1.99999999999c0p-2, 0x1.3333333333348p-1, -0x1.9999999999940p-3, 0x1.8000000000000p-49, 0x1.9999999999a00p-3 } },
				{ 512.5, 0.15, 10, true, 100.0f, 50.0f, { 512, 513, 512, 513, 513, 512, 513, 512, 513, 512, 512, 513, 512, 513, 513, 512 }, { 0x1.0000000000000p-1, 0x0.0p+0, 0x1.0000000000000p-1, 0x0.0p+0, -0x1.0000000000000p-1, 0x0.0p+0, -0x1.0000000000000p-1, 0x0.0p+0, -0x1.0000000000000p-1, 0x0.0p+0, 0x1.0000000000000p-1, 0x0.0p+0, 0x1.0000000000000p-1, 0x0.0p+0, -0x1.0000000000000p-1, 0x0.0p+0 } },
				{ 0.2, 0.5, 8, true, 1.0f, 1.0f, { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 }, { -0x1.999999999999ap-1, -0x1.3333333333334p-1, -0x1.999999999999bp-2, -0x1.999999999999cp-3, -0x1.0000000000000p-54, -0x1.999999999999ap-1, -0x1.3333333333334p-1, -0x1.999999999999bp-2, -0x1.999999999999cp-3, -0x1.0000000000000p-54, -0x1.999999999999ap-1, -0x1.3333333333334p-1, -0x1.999999999999bp-2, -0x1.999999999999cp-3, -0x1.0000000000000p-54, -0x1.999999999999ap-1 } },
				{ 1018.8, 0.5, 10, false, 500.0f, 300.0f, { 1019, 1019, 1018, 1019, 1019, 1019, 1019, 1018, 1019, 1019, 1019, 1019, 1018, 1019, 1019, 1019 }, { -0x1.999999999a000p-3, -0x1.999999999a000p-2, 0x1.9999999999000p-2, 0x1.9999999998000p-3, -0x1.0000000000000p-42, -0x1.999999999c000p-3, -0x1.999999999b000p-2, 0x1.9999999998000p-2, 0x1.9999999996000p-3, -0x1.0000000000000p-41, -0x1.999999999e000p-3, -0x1.999999999c000p-2, 0x1.9999999997000p-2, 0x1.9999999994000p-3, -0x1.8000000000000p-41, -0x1.99999999a0000p-3 } },
			};
			for (const Case& c : cases)
			{
				const auto limits = DitherNeedWarpModel::ShaderLimits(c.bits, c.full);
				double r = 0.0;
				for (int t = 0; t < 16; ++t)
				{
					const double d = (SigmaDeltaDomain::Ign(c.px, c.py, t) - 0.5) * 2.0 * c.amplitude;
					const double k = SigmaDeltaDomain::QuantiseStep(c.x, r, d, limits, c.amplitude);
					Assert::AreEqual(static_cast<double>(c.k[t]), k, L"code matches the fixed vector");
					Assert::AreEqual(c.r[t], r, L"residual matches the fixed vector");
				}
			}
			struct IgnPoint { float px, py; int frame; float value; };
			const IgnPoint points[] = {
				{ 0.0f, 0.0f, 0, 0x0.0p+0f },
				{ 3.0f, 5.0f, 1, 0x1.9fb5000000000p-1f },
				{ 37.0f, 11.0f, 7, 0x1.e718000000000p-3f },
				{ 211.0f, 2.0f, 63, 0x1.ef88000000000p-3f },
				{ 1919.0f, 1079.0f, 64, 0x1.af8e400000000p-2f },
				{ 100.5f, 200.25f, 5, 0x1.b490000000000p-2f },
				{ 0.5f, 0.5f, 33, 0x1.ce6a800000000p-1f },
				{ 4095.0f, 2159.0f, 200, 0x1.9cb4000000000p-4f },
			};
			for (const IgnPoint& p : points)
				Assert::AreEqual(p.value, SigmaDeltaDomain::Ign(p.px, p.py, p.frame), L"Ign matches the fixed vector");
		}
	};

	// ---- DitherNeed (output.dither / dither need map): CPU law, state, sampling, golden cross-check -----------------------------
	namespace
	{
		std::wstring DnWide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

		bool DnClose(double actual, double expected, double rel = 1e-9)
		{
			return std::fabs(actual - expected) <= rel * std::fabs(expected) + 1e-14;
		}

		// One golden frame run through the real shared products: grain split, precursors, views, a LUT.
		struct DnFixture
		{
			GrainSplit::Plane luma;
			RegionEvidence::GrainProduct grain;
			RegionEvidence::Precursors pre;
			RegionEvidence::GrainView grainView;
			RegionEvidence::View view;
			LightLevel::Lut lut;
			RegionEvidence::Grid grid;
			void Make(int frame, int blockOverride = 0)
			{
				luma = GrainSplit::Plane(DitherNeedGolden::kW, DitherNeedGolden::kH);
				for (int i = 0; i < DitherNeedGolden::kW * DitherNeedGolden::kH; ++i)
					luma.v[static_cast<size_t>(i)] = DitherNeedGolden::kLuma[frame * DitherNeedGolden::kW * DitherNeedGolden::kH + i];
				const int B = blockOverride > 0 ? blockOverride : RegionEvidence::BlockSizeFor(luma.h);
				RegionEvidence::Externals ex;
				grain = RegionEvidence::ComputeGrain(luma, ex.picture, B);
				RegionEvidence::FrameParams fp;
				fp.blockOverride = B;
				pre = RegionEvidence::Compute(luma, &grain.split, ex, fp);
				grainView = RegionEvidence::GrainView(&grain);
				view = RegionEvidence::View(&pre);
				grid = RegionEvidence::MakeGrid(luma.w, luma.h, RegionEvidence::BlockSizeFor(luma.h));   // the expected grid
				lut = GoldenLut();
			}
			static LightLevel::Lut GoldenLut()
			{
				LightLevel::Lut l;
				for (int i = 0; i < LightLevel::kLutSize; ++i)
				{
					l.e[static_cast<size_t>(i)].V = DitherNeedGolden::kLutV[i];
					l.e[static_cast<size_t>(i)].Sout = DitherNeedGolden::kLutSout[i];
				}
				l.fingerprint = "golden";
				return l;
			}
			DitherNeed::Inputs Inputs() const
			{
				DitherNeed::Inputs in;
				in.grain = &grainView; in.evidence = &view; in.lut = &lut; in.colorBits = 8; in.domainSupported = true;
				return in;
			}
		};

		DitherNeed::FrameArgs DnArgs(const RegionEvidence::Grid& g, double dt, bool disc, const std::string& fp = "fp")
		{
			DitherNeed::FrameArgs a;
			a.grid = g; a.dtSeconds = dt; a.discontinuity = disc; a.lutFingerprint = fp;
			return a;
		}

		// A two-block frame whose first block has the given banding (the rest of the law is fully on: no grain, visible step).
		std::vector<DitherNeed::BlockIn> DnTwoBlocks(double banding0, double banding1 = 1.0)
		{
			std::vector<DitherNeed::BlockIn> b(2);
			for (auto& x : b) { x.N = 0.0; x.meanY = 300.0; x.V = 5.0; x.Sout = 1.0; x.inPicture = true; x.overlay = false; }
			b[0].banding = banding0; b[1].banding = banding1;
			return b;
		}
	}

	TEST_CLASS(DitherNeedTests)
	{
	public:

		TEST_METHOD(LawCases)
		{
			const DitherNeed::Params p;
			const double q = DitherNeed::QOut(8);
			Assert::AreEqual(4.0, q, 0.0, L"8-bit link step in 10-bit codes");
			// grain-free, banding visible: aMax - aBase
			Assert::AreEqual(0.35, DitherNeed::TargetBlock<double>(p, 0.0, 5.0, 1.0, 1.0, true, false, q), 1e-12, L"grain-free");
			// grain above the link step: the grain dithers, no extra
			Assert::AreEqual(0.0, DitherNeed::TargetBlock<double>(p, 9.0, 5.0, 1.0, 1.0, true, false, q), 0.0, L"grain above step");
			// partial grain: sigmaOut 0.25 -> aTarget 0.30 -> extra 0.15
			Assert::AreEqual(0.15, DitherNeed::TargetBlock<double>(p, 1.0, 5.0, 1.0, 1.0, true, false, q), 1e-12, L"partial grain");
			// banding weight scales it
			Assert::AreEqual(0.175, DitherNeed::TargetBlock<double>(p, 0.0, 5.0, 1.0, 0.5, true, false, q), 1e-12, L"banding 0.5");
			// overlay / outside the picture / BTB block / invisible step / flat LUT: nothing
			Assert::AreEqual(0.0, DitherNeed::TargetBlock<double>(p, 0.0, 5.0, 1.0, 1.0, true, true, q), 0.0, L"overlay");
			Assert::AreEqual(0.0, DitherNeed::TargetBlock<double>(p, 0.0, 5.0, 1.0, 1.0, false, false, q), 0.0, L"outside the picture");
			Assert::AreEqual(0.0, DitherNeed::TargetBlock<double>(p, 0.0, 0.01, 1.0, 1.0, true, false, q), 0.0, L"invisible step");
			Assert::AreEqual(0.0, DitherNeed::TargetBlock<double>(p, 0.0, 5.0, 0.0, 1.0, true, false, q), 0.0, L"flat LUT (Sout 0)");
			// V * q / |Sout| = 0.5 -> gVis 0.5; negative Sout uses |Sout|
			Assert::AreEqual(0.175, DitherNeed::TargetBlock<double>(p, 0.0, 0.25, -2.0, 1.0, true, false, q), 1e-12, L"half visible");
			// a real BTB block: the LUT gives V = 0 below code 64
			LightLevel::Lut lut = DnFixture::GoldenLut();
			const LightLevel::Entry btb = LightLevel::Fetch(lut, 30.0);
			Assert::AreEqual(0.0, DitherNeed::TargetBlock<double>(p, 0.0, btb.V, btb.Sout, 1.0, true, false, q), 0.0, L"BTB block");
			// aMax below aBase: no extra
			DitherNeed::Params hi; hi.aBase = 0.6;
			Assert::AreEqual(0.0, DitherNeed::TargetBlock<double>(hi, 0.0, 5.0, 1.0, 1.0, true, false, q), 0.0, L"aMax < aBase");
			// the float template follows the double one
			Assert::AreEqual(0.15, static_cast<double>(DitherNeed::TargetBlock<float>(p, 1.0f, 5.0f, 1.0f, 1.0f, true, false, 4.0f)), 1e-6, L"float");
		}

		TEST_METHOD(TenBitLinkUsesStepOne)
		{
			const DitherNeed::Params p;
			Assert::AreEqual(4.0, DitherNeed::QOut(8), 0.0);
			Assert::AreEqual(1.0, DitherNeed::QOut(10), 0.0);
			Assert::AreEqual(0.25, DitherNeed::QOut(12), 0.0);
			// V * q / Sout: 0.5 * 4 = 2 (fully visible at 8 bit), 0.5 * 1 = 0.5 (half visible at 10 bit)
			Assert::AreEqual(0.35, DitherNeed::TargetBlock<double>(p, 0.0, 0.5, 1.0, 1.0, true, false, DitherNeed::QOut(8)), 1e-12);
			Assert::AreEqual(0.175, DitherNeed::TargetBlock<double>(p, 0.0, 0.5, 1.0, 1.0, true, false, DitherNeed::QOut(10)), 1e-12);
			// grain rms in link codes: N = 0.0625 -> 0.25 at q 1, 0.0625 at q 4
			Assert::AreEqual(0.15 + 0.0, DitherNeed::TargetBlock<double>(p, 0.0625, 5.0, 1.0, 1.0, true, false, 1.0), 1e-12, L"q=1: sigmaOut .25");
			Assert::AreEqual(0.55 - 0.0625 - 0.15, DitherNeed::TargetBlock<double>(p, 0.0625, 5.0, 1.0, 1.0, true, false, 4.0), 1e-12, L"q=4: sigmaOut .0625");
			// 10-bit link through the Map: colorBits 10 is q 1
			DitherNeed::Map m;
			DitherNeed::FrameArgs a = DnArgs(RegionEvidence::MakeGrid(16, 8, 8), 1.0 / 60, false);
			a.colorBits = 10;
			std::vector<DitherNeed::BlockIn> b = DnTwoBlocks(1.0);
			b[0].V = 0.5;
			Assert::IsTrue(m.Update(a, b) == DitherNeed::Result::On);
			Assert::AreEqual(0.175, m.Extra()[0], 1e-12, L"10-bit link: step 1");
			Assert::AreEqual(0.35, m.Extra()[1], 1e-12);
		}

		TEST_METHOD(SmoothingResetDeadbandAndAlpha)
		{
			const RegionEvidence::Grid g = RegionEvidence::MakeGrid(16, 8, 8);   // 2 x 1 blocks
			Assert::AreEqual(1, g.gh);
			DitherNeed::Map m;
			const double dt = 1.0 / 60;
			Assert::IsTrue(m.Update(DnArgs(g, dt, false), DnTwoBlocks(1.0)) == DitherNeed::Result::On);
			Assert::AreEqual(0.35, m.Extra()[0], 1e-12, L"first frame resets to the target");

			// target 0 (banding 0): one smoothing step with alpha from dt
			Assert::IsTrue(m.Update(DnArgs(g, dt, false), DnTwoBlocks(0.0)) == DitherNeed::Result::On);
			const double alpha = 1.0 - std::exp(-dt / 0.25);
			Assert::AreEqual(DitherNeed::AlphaFor(dt, 0.25), alpha, 1e-15);
			Assert::AreEqual(0.35 * (1.0 - alpha), m.Extra()[0], 1e-12, L"one-pole step");
			Assert::AreEqual(0.35, m.Extra()[1], 1e-12, L"the other block holds its target");
			Assert::AreEqual(1.0, DitherNeed::AlphaFor(0.0, 0.25), 0.0, L"unknown dt: no smoothing");
			Assert::AreEqual(1.0, DitherNeed::AlphaFor(-1.0, 0.25), 0.0);

			// discontinuity: reset to the target
			Assert::IsTrue(m.Update(DnArgs(g, dt, true), DnTwoBlocks(0.0)) == DitherNeed::Result::On);
			Assert::AreEqual(0.0, m.Extra()[0], 0.0, L"discontinuity resets");

			// deadband: a target within 0.02 of e holds e exactly
			m.Update(DnArgs(g, dt, true), DnTwoBlocks(1.0));                     // e = 0.35
			m.Update(DnArgs(g, dt, false), DnTwoBlocks((0.35 - 0.015) / 0.35));  // target 0.335: |diff| 0.015 <= 0.02
			Assert::AreEqual(0.35, m.Extra()[0], 1e-12, L"hysteresis holds");
			m.Update(DnArgs(g, dt, false), DnTwoBlocks((0.35 - 0.03) / 0.35));   // target 0.32: moves
			Assert::IsTrue(m.Extra()[0] < 0.35 - 1e-6 && m.Extra()[0] > 0.32, L"moves beyond the deadband, not all the way");

			// every other reset reason, each with a target inside the deadband (so only the reset can move e)
			const double inside = (0.35 - 0.01) / 0.35;
			{
				DitherNeed::Map r; r.Update(DnArgs(g, dt, false), DnTwoBlocks(1.0));
				r.Update(DnArgs(g, dt, false, "other lut"), DnTwoBlocks(inside));
				Assert::AreEqual(0.34, r.Extra()[0], 1e-12, L"LUT fingerprint change resets");
			}
			{
				DitherNeed::Map r; r.Update(DnArgs(g, dt, false), DnTwoBlocks(1.0));
				DitherNeed::FrameArgs a = DnArgs(g, dt, false); a.colorBits = 10;   // visible at both depths: only the reset moves e
				r.Update(a, DnTwoBlocks(inside));
				Assert::AreEqual(0.34, r.Extra()[0], 1e-12, L"colour depth change resets");
			}
			{
				DitherNeed::Map r; r.Update(DnArgs(g, dt, false), DnTwoBlocks(1.0));
				DitherNeed::FrameArgs a = DnArgs(g, dt, false); a.params.aBase = 0.10;   // target (0.5 - 0.10) * 0.85 = 0.34
				r.Update(a, DnTwoBlocks(0.85));
				Assert::AreEqual(0.34, r.Extra()[0], 1e-12, L"aBase change resets");
			}
			{
				DitherNeed::Map r; r.Update(DnArgs(g, dt, false), DnTwoBlocks(1.0));
				const RegionEvidence::Grid g2 = RegionEvidence::MakeGrid(16, 8, 4);   // 4 x 2 blocks
				std::vector<DitherNeed::BlockIn> b(g2.Count(), DnTwoBlocks(inside)[0]);
				r.Update(DnArgs(g2, dt, false), b);
				Assert::AreEqual(g2.Count(), r.Extra().size());
				Assert::AreEqual(0.34, r.Extra()[0], 1e-12, L"grid change resets");
			}
		}

		TEST_METHOD(SameTimeConstantAtTwoFrameRates)
		{
			const RegionEvidence::Grid g = RegionEvidence::MakeGrid(16, 8, 8);
			DitherNeed::Map fast, slow;
			fast.Update(DnArgs(g, 1.0 / 60, false), DnTwoBlocks(1.0));
			slow.Update(DnArgs(g, 1.0 / 30, false), DnTwoBlocks(1.0));
			// 60 Hz, two steps toward 0  ==  30 Hz, one step toward 0
			fast.Update(DnArgs(g, 1.0 / 60, false), DnTwoBlocks(0.0));
			fast.Update(DnArgs(g, 1.0 / 60, false), DnTwoBlocks(0.0));
			slow.Update(DnArgs(g, 1.0 / 30, false), DnTwoBlocks(0.0));
			Assert::IsTrue(std::fabs(fast.Extra()[0] - slow.Extra()[0]) < 1e-12, L"same e after the same wall-clock time");
			Assert::IsTrue(fast.Extra()[0] > 0.0 && fast.Extra()[0] < 0.35);
			Assert::AreEqual(0.35 * std::exp(-2.0 / 60 / 0.25), fast.Extra()[0], 1e-12, L"exp(-t / tau)");
		}

		TEST_METHOD(MissingInputsGiveZeroNamedStatusAndRecover)
		{
			DnFixture f;
			f.Make(0);
			std::vector<DitherNeed::BlockIn> blocks;
			Assert::AreEqual(0u, DitherNeed::Gather(f.Inputs(), f.grid, blocks), L"complete inputs");
			Assert::AreEqual(static_cast<size_t>(DitherNeedGolden::kBlocks), blocks.size());

			DitherNeed::Map m;
			DitherNeed::FrameArgs a = DnArgs(f.grid, 1.0 / 60, false, "golden");
			Assert::IsTrue(m.Update(a, blocks) == DitherNeed::Result::On);
			double sum = 0.0; for (double e : m.Extra()) sum += e;
			Assert::IsTrue(sum > 1.0, L"some extra amplitude on a grain-free ramp");
			size_t raised = 0; for (double e : m.Extra()) if (e > 1e-3) ++raised;
			Assert::IsTrue(m.Status() == "dither need: on (" + std::to_string(raised) + " of " + std::to_string(DitherNeedGolden::kBlocks) +
				" blocks raised)", DnWide(m.Status()).c_str());

			{
				DitherNeed::Inputs in = f.Inputs(); in.grain = nullptr;
				std::vector<DitherNeed::BlockIn> b;
				Assert::AreEqual(static_cast<unsigned>(DitherNeed::kNoGrain), DitherNeed::Gather(in, f.grid, b), L"null grain");
				Assert::IsTrue(b.empty());
				const RegionEvidence::GrainView none(nullptr);
				in.grain = &none;
				Assert::AreEqual(static_cast<unsigned>(DitherNeed::kNoGrain), DitherNeed::Gather(in, f.grid, b), L"invalid grain view");
			}
			{
				DnFixture other; other.Make(0, 16);   // grain and precursors on 16 px blocks, expected grid 8 px
				DitherNeed::Inputs in = f.Inputs(); in.grain = &other.grainView;
				std::vector<DitherNeed::BlockIn> b;
				Assert::AreEqual(static_cast<unsigned>(DitherNeed::kGrainGridMismatch), DitherNeed::Gather(in, f.grid, b), L"grain grid");
				in = f.Inputs(); in.evidence = &other.view;
				Assert::AreEqual(static_cast<unsigned>(DitherNeed::kEvidenceGridMismatch), DitherNeed::Gather(in, f.grid, b), L"evidence grid");
			}
			{
				DitherNeed::Inputs in = f.Inputs(); in.evidence = nullptr;
				std::vector<DitherNeed::BlockIn> b;
				Assert::AreEqual(static_cast<unsigned>(DitherNeed::kNoPrecursors), DitherNeed::Gather(in, f.grid, b), L"no precursors");
				in = f.Inputs(); in.lut = nullptr;
				Assert::AreEqual(static_cast<unsigned>(DitherNeed::kNoLut), DitherNeed::Gather(in, f.grid, b), L"no lut");
				in = f.Inputs(); in.domainSupported = false;
				Assert::AreEqual(static_cast<unsigned>(DitherNeed::kUnsupportedDomain), DitherNeed::Gather(in, f.grid, b), L"domain");
				in = f.Inputs(); in.grain = nullptr; in.lut = nullptr;
				Assert::AreEqual(static_cast<unsigned>(DitherNeed::kNoGrain | DitherNeed::kNoLut), DitherNeed::Gather(in, f.grid, b));
			}
			Assert::IsTrue(DitherNeed::MissingText(DitherNeed::kNoGrain) == "no grain product");
			Assert::IsTrue(DitherNeed::MissingText(DitherNeed::kGrainGridMismatch) == "grain product on another grid");
			Assert::IsTrue(DitherNeed::MissingText(DitherNeed::kNoPrecursors) == "no region precursors");
			Assert::IsTrue(DitherNeed::MissingText(DitherNeed::kNoLut) == "no light-level table");
			Assert::IsTrue(DitherNeed::MissingText(DitherNeed::kUnsupportedDomain) == "output domain not supported");
			Assert::IsTrue(DitherNeed::MissingText(DitherNeed::kNoGrain | DitherNeed::kNoLut) == "no grain product; no light-level table");
			Assert::IsTrue(DitherNeed::MissingText(0).empty());

			// missing: target 0 everywhere, e reset, status names the input, base amplitude (today's behaviour)
			a.missing = DitherNeed::kNoGrain | DitherNeed::kUnsupportedDomain;
			Assert::IsTrue(m.Update(a, std::vector<DitherNeed::BlockIn>()) == DitherNeed::Result::Unavailable);
			for (double e : m.Extra()) Assert::AreEqual(0.0, e, 0.0);
			Assert::IsTrue(m.Status() == "dither need: unavailable (no grain product; output domain not supported); sigma-delta at its base amplitude",
				DnWide(m.Status()).c_str());
			Assert::IsFalse(m.Valid());
			// automatic recovery: the next complete frame is a reset, e = target (no leftover state)
			a.missing = 0;
			Assert::IsTrue(m.Update(a, blocks) == DitherNeed::Result::On);
			DitherNeed::Map fresh;
			fresh.Update(a, blocks);
			Assert::IsTrue(m.Extra() == fresh.Extra(), L"recovery equals a fresh start");

			// off and not-needed
			a.enabled = false;
			Assert::IsTrue(m.Update(a, blocks) == DitherNeed::Result::Off);
			Assert::IsTrue(m.Status() == "dither need: off");
			for (double e : m.Extra()) Assert::AreEqual(0.0, e, 0.0);
			a.enabled = true; a.needed = false;
			Assert::IsTrue(m.Update(a, blocks) == DitherNeed::Result::NotNeeded);
			Assert::IsTrue(m.Status() == "dither need: not needed (link step invisible)");
			for (double e : m.Extra()) Assert::AreEqual(0.0, e, 0.0);
			a.needed = true;
			Assert::IsTrue(m.Update(a, blocks) == DitherNeed::Result::On, L"recovers from not-needed");
			Assert::IsTrue(m.Extra() == fresh.Extra());
			// a block count that does not fit the grid is refused, never read out of range
			Assert::IsTrue(m.Update(a, std::vector<DitherNeed::BlockIn>(3)) == DitherNeed::Result::Unavailable);
		}

		TEST_METHOD(DeterministicTwoRunsAreBitIdentical)
		{
			std::vector<double> runs[2];
			for (int r = 0; r < 2; ++r)
			{
				DnFixture f; DitherNeed::Map m;
				for (int s = 0; s < DitherNeedGolden::kSteps; ++s)
				{
					f.Make(DitherNeedGolden::kStep[s].frame);
					std::vector<DitherNeed::BlockIn> b;
					Assert::AreEqual(0u, DitherNeed::Gather(f.Inputs(), f.grid, b));
					m.Update(DnArgs(f.grid, DitherNeedGolden::kStep[s].dt, DitherNeedGolden::kStep[s].discontinuity != 0, "golden"), b);
					runs[r].insert(runs[r].end(), m.Extra().begin(), m.Extra().end());
				}
			}
			Assert::AreEqual(runs[0].size(), runs[1].size());
			Assert::IsTrue(std::memcmp(runs[0].data(), runs[1].data(), runs[0].size() * sizeof(double)) == 0, L"bitwise identical");
		}

		TEST_METHOD(ParseDefaultsOffAndRejectsInvalid)
		{
			auto parse = [](const char* key, const char* value, DitherNeed::Settings& s, std::vector<std::string>& errs)
			{
				const std::string k = key ? key : "", v = value ? value : "";
				return DitherNeed::Parse([&](const std::string& name, std::string& out)
				{
					if (!key || name != k) return false;
					out = v;
					return true;
				}, s, errs);
			};
			DitherNeed::Settings s; std::vector<std::string> errs;
			s.on = true;
			Assert::IsTrue(parse(nullptr, nullptr, s, errs)); Assert::IsFalse(s.on, L"absent = off"); Assert::IsTrue(errs.empty());
			s.on = true; Assert::IsTrue(parse("dither_need", "", s, errs)); Assert::IsFalse(s.on, L"empty = off"); Assert::IsTrue(errs.empty());
			Assert::IsTrue(parse("dither_need", "off", s, errs)); Assert::IsFalse(s.on);
			Assert::IsTrue(parse("dither_need", "OFF", s, errs)); Assert::IsFalse(s.on);
			Assert::IsTrue(parse("dither_need", "auto", s, errs)); Assert::IsTrue(s.on);
			Assert::IsTrue(parse("dither_need", " Auto ", s, errs)); Assert::IsTrue(s.on, L"case-insensitive, blanks trimmed");
			Assert::IsTrue(errs.empty());
			Assert::IsFalse(parse("dither_need", "maybe", s, errs));
			Assert::IsFalse(s.on, L"invalid stays off");
			Assert::AreEqual(static_cast<size_t>(1), errs.size());
			Assert::IsTrue(errs[0] == "dither_need: invalid value 'maybe' (expected off or auto); using off", DnWide(errs[0]).c_str());
			s.on = true; errs.clear();
			Assert::IsFalse(parse("dither_need", "on", s, errs)); Assert::IsFalse(s.on);
			Assert::IsTrue(errs[0] == "dither_need: invalid value 'on' (expected off or auto); using off");
		}

		TEST_METHOD(AppendProductDeclaresOneNode)
		{
			std::vector<VpSkeleton::ProductDecl> decls;
			const VpSkeleton::Dims frame = { 1920, 1080 };
			const RegionEvidence::ProductIds ids = RegionEvidence::AppendProducts(decls, frame);
			const size_t before = decls.size();
			const VpSkeleton::ProductId id = DitherNeed::AppendProduct(decls, ids.grainSplit, ids.blockStats, frame);
			Assert::AreEqual(before + 1, decls.size(), L"exactly one node appended");
			int named = 0;
			for (const auto& d : decls) if (std::strcmp(d.token, "dither.need") == 0) ++named;
			Assert::AreEqual(1, named);
			const VpSkeleton::ProductDecl& d = decls.back();
			Assert::AreEqual(static_cast<int>(id), static_cast<int>(d.id));
			Assert::AreEqual(static_cast<int>(before), static_cast<int>(d.id), L"dense id");
			Assert::AreEqual(2, static_cast<int>(d.inputCount));
			Assert::AreEqual(static_cast<int>(ids.grainSplit), static_cast<int>(d.inputs[0].product));
			Assert::AreEqual(static_cast<int>(ids.blockStats), static_cast<int>(d.inputs[1].product));
			Assert::AreEqual(0, static_cast<int>(d.inputs[0].lag));
			Assert::AreEqual(0, static_cast<int>(d.inputs[1].lag));
			Assert::IsTrue(d.backend == VpSkeleton::Backend::GpuCompute);
			Assert::AreEqual(1, static_cast<int>(d.history));
			Assert::IsTrue(d.missingInputForm);
			Assert::IsFalse(d.sourceFrame, L"filled live by its consumer");
			Assert::AreEqual(static_cast<uint32_t>(RegionEvidence::CostAt(frame).blocks * 32), d.size.fixedBytes, L"2 x rgba32f per block");
			const VpSkeleton::ConsumerDecl c = DitherNeed::Consumer(id, 7);
			Assert::AreEqual(1, static_cast<int>(c.count));
			Assert::AreEqual(static_cast<int>(id), static_cast<int>(c.consumes[0].product));
		}

		// The quantiser model: with the total amplitude (noise_amplitude + extra) at 0.5 the dither stays inside (-0.5, 0.5), so
		// codes that are exact link codes are never moved, BTB / WTW survive, and the code limits still clamp.
		TEST_METHOD(QuantiserAtMaxAmplitudeKeepsExactCodesAndStaysUnbiased)
		{
			const DitherNeed::Params p;
			const double amplitude = p.aBase + (p.aMax - p.aBase);
			Assert::AreEqual(0.5, amplitude, 1e-15);
			const SigmaDeltaDomain::CodeLimits lim = DitherNeedWarpModel::ShaderLimits(8, false);
			Assert::AreEqual(1.0, lim.min, 0.0); Assert::AreEqual(254.0, lim.max, 0.0);
			// 1 = lowest kept BTB code, 16 limited black, 100, 235 white, 240 WTW, 254 highest kept WTW
			const double exact[] = { 1.0, 5.0, 16.0, 100.0, 235.0, 240.0, 254.0 };
			for (double x : exact)
			{
				double r = 0.0;
				for (int frame = 0; frame < 256; ++frame)
					for (int px = 0; px < 8; ++px)
					{
						const double d = (static_cast<double>(SigmaDeltaDomain::Ign(static_cast<float>(px * 37 + 3), static_cast<float>(px * 11 + 1), frame)) - 0.5) * 2.0 * amplitude;
						Assert::IsTrue(std::fabs(d) <= amplitude);
						const double k = SigmaDeltaDomain::QuantiseStep(x, r, d, lim, amplitude);
						Assert::AreEqual(x, k, 0.0, L"an exact code is never moved");
						Assert::AreEqual(0.0, r, 0.0, L"and carries no residual");
					}
			}
			// timing reference codes clamp into the kept range, the residual stays bounded
			for (double x : { 0.0, 255.0 })
			{
				double r = 0.0;
				for (int frame = 0; frame < 64; ++frame)
				{
					const double d = (static_cast<double>(SigmaDeltaDomain::Ign(5.0f, 9.0f, frame)) - 0.5) * 2.0 * amplitude;
					const double k = SigmaDeltaDomain::QuantiseStep(x, r, d, lim, amplitude);
					Assert::AreEqual(x == 0.0 ? lim.min : lim.max, k, 0.0);
					Assert::IsTrue(std::fabs(r) <= SigmaDeltaDomain::ResidualBound(amplitude) + 1e-12);
				}
			}
			// unbiased: the long-run mean of the output is the input (flat 100.3), at the base and at the raised amplitude
			for (double amp : { p.aBase, amplitude })
			{
				double r = 0.0, sum = 0.0;
				const int frames = 4096;
				for (int frame = 0; frame < frames; ++frame)
				{
					const double d = (static_cast<double>(SigmaDeltaDomain::Ign(17.0f, 23.0f, frame)) - 0.5) * 2.0 * amp;
					sum += SigmaDeltaDomain::QuantiseStep(100.3, r, d, lim, amp);
				}
				Assert::IsTrue(std::fabs(sum / frames - 100.3) < 0.01, L"unbiased");
			}
		}

		TEST_METHOD(NeededAnywhereAndItsCache)
		{
			const DitherNeed::Params p;
			LightLevel::Lut flat;
			for (auto& e : flat.e) { e.V = 0.01; e.Sout = 1.0; }
			flat.fingerprint = "flat";
			Assert::IsFalse(DitherNeed::NeededAnywhere(flat, 4.0, p), L"tiny V: the link step is invisible");
			// GEM-021: full-range dark codes (1..63) with visible V MUST count in Gate/NeededAnywhere.
			LightLevel::Lut fullRangeDark = flat;
			for (int c = 1; c < 64; ++c) fullRangeDark.e[static_cast<size_t>(c)].V = 5.0;
			// Same-input negative control (Rule 3): pre-fix loop starting at c = 64 misses dark codes completely.
			double naiveFrom64Max = 0.0;
			for (int c = 64; c < LightLevel::kLutSize; ++c)
				naiveFrom64Max = (std::max)(naiveFrom64Max, DitherNeed::GateVis<double>(p, fullRangeDark.e[static_cast<size_t>(c)].V, fullRangeDark.e[static_cast<size_t>(c)].Sout, 4.0));
			Assert::AreEqual(0.0, naiveFrom64Max, 0.0, L"Negative control: c >= 64 scan sees zero visibility on dark-only full-range LUT");
			Assert::IsTrue(DitherNeed::NeededAnywhere(fullRangeDark, 4.0, p), L"GEM-021: full-range dark codes 1..63 with visible V must count");
			const DitherNeed::LutGate darkGate = DitherNeed::Gate(fullRangeDark, 4.0, p);
			Assert::IsTrue(darkGate.needed && darkGate.worstCode >= 1 && darkGate.worstCode < 64, L"GEM-021: Gate worstCode must be < 64");
			// Limited-range LUT: BTB codes 0..63 have V == 0.0 (and 0 elsewhere) -> still returns false.
			LightLevel::Lut limitedBtbZero;
			for (auto& e : limitedBtbZero.e) { e.V = 0.0; e.Sout = 1.0; }
			limitedBtbZero.fingerprint = "limited-btb-zero";
			Assert::IsFalse(DitherNeed::NeededAnywhere(limitedBtbZero, 4.0, p), L"limited-range LUT with V == 0 in 0..63 and 0 elsewhere is not needed");
			LightLevel::Lut one = flat;
			one.e[600].V = 5.0;
			Assert::IsTrue(DitherNeed::NeededAnywhere(one, 4.0, p), L"one visible code is enough");
			Assert::IsTrue(DitherNeed::Gate(one, 4.0, p).worstCode == 600);
			Assert::IsFalse(DitherNeed::NeededAnywhere(one, 0.01, p), L"a finer link step is invisible");

			// HdrToSdr 1000 nits, defaults, 8-bit link (q 4): needed
			const LightLevel::Settings s = LightLevel::Read([](const std::string&, std::string&) { return false; });
			LightLevel::Context c;
			c.kind = LightLevel::Context::HdrToSdr;
			c.sourcePeakNits = 1000.0;
			const LightLevel::Lut hdr = LightLevel::Build(s, c);
			Assert::IsTrue(DitherNeed::NeededAnywhere(hdr, 4.0, p));

			DitherNeed::NeedCache cache;
			Assert::IsFalse(cache.Get(flat, 4.0, p)); Assert::IsTrue(cache.LastRebuilt());
			Assert::IsFalse(cache.Get(flat, 4.0, p)); Assert::IsFalse(cache.LastRebuilt(), L"cached per fingerprint");
			Assert::IsTrue(cache.Get(hdr, 4.0, p)); Assert::IsTrue(cache.LastRebuilt(), L"another LUT");
			Assert::IsTrue(cache.Get(hdr, 4.0, p)); Assert::IsFalse(cache.LastRebuilt());
			cache.Get(hdr, 1.0, p); Assert::IsTrue(cache.LastRebuilt(), L"another link step");
			DitherNeed::Params q = p; q.visHi = 0.9;
			cache.Get(hdr, 1.0, q); Assert::IsTrue(cache.LastRebuilt(), L"another visibility ramp");
		}

		TEST_METHOD(SampleExtraBilinearConstantGradientAndClamp)
		{
			const int gw = 4, gh = 3, B = 8;
			std::vector<float> constant(gw * gh, 0.3f);
			for (int y : { 0, 3, 11, 12, 23, 40, 1000 })
				for (int x : { 0, 1, 7, 8, 15, 31, 32, 1000 })
					Assert::AreEqual(0.3, static_cast<double>(DitherNeed::SampleExtra(constant.data(), gw, gh, B, 1.0f, 1.0f, 0.0f, 0.0f, x, y)), 1e-6, L"constant");
			// column index as value, row index * 10: gradients
			std::vector<float> grad(gw * gh);
			for (int j = 0; j < gh; ++j) for (int i = 0; i < gw; ++i) grad[static_cast<size_t>(j) * gw + i] = static_cast<float>(i + 10 * j);
			// offset 0.5: src = pos + 1; a block centre is src = 8 i + 4, i.e. pos = 8 i + 3
			for (int j = 0; j < gh; ++j) for (int i = 0; i < gw; ++i)
				Assert::AreEqual(static_cast<double>(i + 10 * j), static_cast<double>(DitherNeed::SampleExtra(grad.data(), gw, gh, B, 1.0f, 1.0f, 0.5f, 0.5f, 8 * i + 3, 8 * j + 3)), 1e-5, L"block centre");
			// halfway between two centres: pos = 8 i + 7
			Assert::AreEqual(1.5, static_cast<double>(DitherNeed::SampleExtra(grad.data(), gw, gh, B, 1.0f, 1.0f, 0.5f, 0.5f, 8 * 1 + 7, 3)), 1e-5, L"halfway in x");
			Assert::AreEqual(5.0, static_cast<double>(DitherNeed::SampleExtra(grad.data(), gw, gh, B, 1.0f, 1.0f, 0.5f, 0.5f, 3, 7)), 1e-5, L"halfway in y");
			Assert::AreEqual(6.5, static_cast<double>(DitherNeed::SampleExtra(grad.data(), gw, gh, B, 1.0f, 1.0f, 0.5f, 0.5f, 15, 7)), 1e-5, L"halfway in both");
			// clamped at the grid edges: before the first and beyond the last centre the edge value
			Assert::AreEqual(0.0, static_cast<double>(DitherNeed::SampleExtra(grad.data(), gw, gh, B, 1.0f, 1.0f, 0.0f, 0.0f, 0, 0)), 1e-6, L"top-left");
			Assert::AreEqual(3.0, static_cast<double>(DitherNeed::SampleExtra(grad.data(), gw, gh, B, 1.0f, 1.0f, 0.0f, 0.0f, 1000, 0)), 1e-6, L"right of the grid");
			Assert::AreEqual(23.0, static_cast<double>(DitherNeed::SampleExtra(grad.data(), gw, gh, B, 1.0f, 1.0f, 0.0f, 0.0f, 1000, 1000)), 1e-6, L"bottom-right");
			Assert::AreEqual(20.0, static_cast<double>(DitherNeed::SampleExtra(grad.data(), gw, gh, B, 1.0f, 1.0f, 0.0f, 0.0f, -40, 1000)), 1e-6, L"left of the grid");
			// scale / offset against the formula in double
			const float sx = 0.75f, ox = 3.0f, sy = 0.75f, oy = 1.5f;
			for (int y : { 2, 9, 17 }) for (int x : { 4, 13, 22 })
			{
				const double u = ((x + 0.5) * sx + ox) / B - 0.5, v = ((y + 0.5) * sy + oy) / B - 0.5;
				const double ex = std::min<double>(std::max<double>(u, 0.0), gw - 1) , ey = std::min<double>(std::max<double>(v, 0.0), gh - 1);
				Assert::AreEqual(ex + 10 * ey, static_cast<double>(DitherNeed::SampleExtra(grad.data(), gw, gh, B, sx, sy, ox, oy, x, y)), 1e-4, L"scale and offset");
			}
			Assert::AreEqual(0.0, static_cast<double>(DitherNeed::SampleExtra(nullptr, gw, gh, B, 1.0f, 1.0f, 0.0f, 0.0f, 0, 0)), 0.0);
		}

		TEST_METHOD(FloatTemplateFollowsTheDoubleReference)
		{
			DnFixture f; f.Make(1);
			std::vector<DitherNeed::BlockIn> bd;
			Assert::AreEqual(0u, DitherNeed::Gather(f.Inputs(), f.grid, bd));
			std::vector<DitherNeed::BlockInT<float>> bf(bd.size());
			for (size_t i = 0; i < bd.size(); ++i)
			{
				bf[i].N = static_cast<float>(bd[i].N); bf[i].meanY = static_cast<float>(bd[i].meanY);
				bf[i].banding = static_cast<float>(bd[i].banding); bf[i].V = static_cast<float>(bd[i].V);
				bf[i].Sout = static_cast<float>(bd[i].Sout); bf[i].inPicture = bd[i].inPicture; bf[i].overlay = bd[i].overlay;
			}
			DitherNeed::Map md; DitherNeed::MapF mf;
			const DitherNeed::FrameArgs a = DnArgs(f.grid, 1.0 / 60, false, "golden");
			md.Update(a, bd); mf.Update(a, bf);
			double worst = 0.0;
			for (size_t i = 0; i < bd.size(); ++i) worst = std::max(worst, std::fabs(md.Extra()[i] - static_cast<double>(mf.Extra()[i])));
			Assert::IsTrue(worst < 1e-5, L"float template vs double reference");
		}

		// The law + state + sampling against tools/eval/dither_need_ref.py (generated golden, double path 1e-9 relative).
		TEST_METHOD(GoldenCrossCheckLawStateAndSampling)
		{
			using namespace DitherNeedGolden;
			const DitherNeed::Params p;
			const LightLevel::Lut lut = DnFixture::GoldenLut();
			const double q = DitherNeed::QOut(kColorBits);
			// per-frame targets from the golden block inputs
			std::vector<std::vector<DitherNeed::BlockIn>> blocks(kFrames);
			for (int f = 0; f < kFrames; ++f)
			{
				blocks[static_cast<size_t>(f)].resize(kBlocks);
				for (int i = 0; i < kBlocks; ++i)
				{
					DitherNeed::BlockIn& b = blocks[static_cast<size_t>(f)][static_cast<size_t>(i)];
					const int k = f * kBlocks + i;
					b.N = kN[k]; b.meanY = kMeanY[k]; b.banding = kBanding[k]; b.inPicture = kInPicture[k] != 0; b.overlay = false;
					const LightLevel::Entry en = LightLevel::Fetch(lut, b.meanY);
					b.V = en.V; b.Sout = en.Sout;
					const double t = DitherNeed::TargetBlock<double>(p, b.N, b.V, b.Sout, b.banding, b.inPicture, b.overlay, q);
					Assert::IsTrue(DnClose(t, kTarget[k]), (L"target frame " + std::to_wstring(f) + L" block " + std::to_wstring(i)).c_str());
				}
			}
			// state over the step sequence, then the sampled extras
			DitherNeed::Map m;
			const RegionEvidence::Grid grid = RegionEvidence::MakeGrid(kW, kH, kB);
			Assert::AreEqual(kGw, grid.gw); Assert::AreEqual(kGh, grid.gh);
			double worstSample = 0.0;
			for (int s = 0; s < kSteps; ++s)
			{
				Assert::IsTrue(m.Update(DnArgs(grid, kStep[s].dt, kStep[s].discontinuity != 0, "golden"), blocks[static_cast<size_t>(kStep[s].frame)]) == DitherNeed::Result::On);
				for (int i = 0; i < kBlocks; ++i)
					Assert::IsTrue(DnClose(m.Extra()[static_cast<size_t>(i)], kE[s * kBlocks + i]), (L"e step " + std::to_wstring(s) + L" block " + std::to_wstring(i)).c_str());
				const std::vector<float> map = m.ExtraFloat();
				for (int k = 0; k < kSamples; ++k)
				{
					const float v = DitherNeed::SampleExtra(map.data(), kGw, kGh, kB, static_cast<float>(kScale), static_cast<float>(kScale),
						static_cast<float>(kOffX), static_cast<float>(kOffY), kSampleX[k], kSampleY[k]);
					worstSample = std::max(worstSample, std::fabs(static_cast<double>(v) - static_cast<double>(kSampled[s * kSamples + k])));
				}
			}
			char msg[120];
			std::snprintf(msg, sizeof(msg), "dither need golden: worst sampled-extra difference (float) %.3e", worstSample);
			Logger::WriteMessage(msg);
			Assert::IsTrue(worstSample <= 2e-6, L"float sampling within 2e-6 of the numpy float32 mirror");
		}

		// The python block inputs are a vectorised port of GrainSplit / StatsBlock / DeriveBlock; the C++ RegionEvidence chain on the
		// same luma must agree. Measured on the three golden frames: N relative 1.4e-16 (v3 law + NLF cap mirror), meanY exact, banding 2.4e-8 (Sample holds it as
		// float); the tolerances below are those rounded up.
		TEST_METHOD(GoldenRegionEvidenceInputsAgreeWithThePythonMirror)
		{
			using namespace DitherNeedGolden;
			double worstRelN = 0.0, worstMean = 0.0, worstBanding = 0.0;
			for (int f = 0; f < kFrames; ++f)
			{
				DnFixture fx; fx.Make(f);
				std::vector<DitherNeed::BlockIn> b;
				Assert::AreEqual(0u, DitherNeed::Gather(fx.Inputs(), fx.grid, b));
				Assert::AreEqual(static_cast<size_t>(kBlocks), b.size());
				for (int i = 0; i < kBlocks; ++i)
				{
					const int k = f * kBlocks + i;
					const DitherNeed::BlockIn& c = b[static_cast<size_t>(i)];
					worstRelN = std::max(worstRelN, std::fabs(c.N - kN[k]) / std::max(std::fabs(kN[k]), 1e-9));
					worstMean = std::max(worstMean, std::fabs(c.meanY - kMeanY[k]));
					worstBanding = std::max(worstBanding, std::fabs(c.banding - kBanding[k]));
					Assert::AreEqual(kInPicture[k] != 0, c.inPicture);
					Assert::IsFalse(c.overlay);
				}
			}
			char msg[200];
			std::snprintf(msg, sizeof(msg), "dither need inputs vs python: N rel %.3e, meanY abs %.3e, banding abs %.3e", worstRelN, worstMean, worstBanding);
			Logger::WriteMessage(msg);
			Assert::IsTrue(worstRelN <= 1e-12, L"N");
			Assert::IsTrue(worstMean <= 1e-9, L"meanY");
			Assert::IsTrue(worstBanding <= 1e-7, L"banding (float in Sample)");
		}

		// W4-6.5 (T2#2) CPU Red-Team verification: P3 block-field and P7 homography motion advection track a panning
		// banded sky (< 5% lag) without spilling onto textured trees, initialize newly revealed border blocks directly
		// to `tgt` (zero edge-clamp ghosting), keep null motion bit-exact to static Update, and beat the same-input
		// static naive negative control (> 40% lag after 3 frames).
		TEST_METHOD(MotionAdvectionTracksPanningSkyResetsRevealedBordersAndKeepsStaticNullExact)
		{
			const RegionEvidence::Grid g = RegionEvidence::MakeGrid(192, 96, 16);   // 12 x 6 blocks of 16 px
			Assert::AreEqual(12, g.gw);
			Assert::AreEqual(6, g.gh);
			const size_t n = g.Count();

			DitherNeed::FrameArgs fa = DnArgs(g, 1.0 / 60.0, false, "w4-advect");
			fa.colorBits = 8;
			fa.needed = true;
			const double q = DitherNeed::QOut(fa.colorBits);

			auto makeFrameBlocks = [&](int step, bool treeRevealedAtLeft)
			{
				std::vector<DitherNeed::BlockIn> bd(n);
				const int skyRightExcl = 4 + step;   // pans +1 block/frame right: 4 -> 5 -> 6 -> 7
				for (int by = 0; by < g.gh; ++by)
				{
					for (int bx = 0; bx < g.gw; ++bx)
					{
						DitherNeed::BlockIn& b = bd[static_cast<size_t>(by) * g.gw + bx];
						const bool isTree = (bx >= skyRightExcl) || (treeRevealedAtLeft && bx == 0);
						b.inPicture = true;
						b.overlay = false;
						b.meanY = 300.0;
						b.V = 5.0;
						b.Sout = 1.0;
						b.N = isTree ? 64.0 : 0.0;
						b.banding = isTree ? 0.0 : 1.0;
					}
				}
				return bd;
			};

			const std::vector<DitherNeed::BlockIn> f0 = makeFrameBlocks(0, false);
			const double tgtSky = DitherNeed::TargetBlock<double>(fa.params, 0.0, 5.0, 1.0, 1.0, true, false, q);
			Assert::IsTrue(tgtSky > 0.30, L"sky block target amplitude must be substantial");

			// P3 motion field (+16 px/frame = +1 block/frame rightward pan, trusted everywhere)
			std::vector<float> vx(n, 16.0f), vy(n, 0.0f), trust(n, 1.0f);
			DitherNeed::MotionAdvection p3Motion;
			p3Motion.fieldVx = vx.data();
			p3Motion.fieldVy = vy.data();
			p3Motion.fieldTrust = trust.data();
			p3Motion.fieldW = g.gw;
			p3Motion.fieldH = g.gh;
			p3Motion.fieldPitchX = 16.0f;
			p3Motion.fieldPitchY = 16.0f;

			// P7 camera homography (pure +16 px rightward translation in frame-pixel coords)
			DitherNeed::MotionAdvection p7Motion;
			p7Motion.hasHomography = true;
			p7Motion.homography[0] = 1.0f; p7Motion.homography[1] = 0.0f; p7Motion.homography[2] = 16.0f;
			p7Motion.homography[3] = 0.0f; p7Motion.homography[4] = 1.0f; p7Motion.homography[5] = 0.0f;
			p7Motion.homography[6] = 0.0f; p7Motion.homography[7] = 0.0f; p7Motion.homography[8] = 1.0f;

			DitherNeed::Map mapStaticRef, mapNullMotion, mapP3, mapP7;
			Assert::IsTrue(mapStaticRef.Update(fa, f0) == DitherNeed::Result::On);
			Assert::IsTrue(mapNullMotion.Update(fa, f0, nullptr) == DitherNeed::Result::On);
			Assert::IsTrue(mapP3.Update(fa, f0, &p3Motion) == DitherNeed::Result::On);
			Assert::IsTrue(mapP7.Update(fa, f0, &p7Motion) == DitherNeed::Result::On);

			for (int step = 1; step <= 3; ++step)
			{
				const auto fb = makeFrameBlocks(step, step == 3);
				Assert::IsTrue(mapStaticRef.Update(fa, fb) == DitherNeed::Result::On);
				Assert::IsTrue(mapNullMotion.Update(fa, fb, nullptr) == DitherNeed::Result::On);
				Assert::IsTrue(mapP3.Update(fa, fb, &p3Motion) == DitherNeed::Result::On);
				Assert::IsTrue(mapP7.Update(fa, fb, &p7Motion) == DitherNeed::Result::On);
			}

			// 1. Null motion pointer is 100% bit-exact to legacy 2-arg Update:
			for (size_t i = 0; i < n; ++i)
				Assert::AreEqual(mapStaticRef.Extra()[i], mapNullMotion.Extra()[i], 0.0, L"nullptr motion must be bit-exact to static Update");

			// 2. Same-input negative control: static state lags behind panning sky at bx = 4..6 by > 40% of tgtSky:
			const size_t rowMid = 3u * static_cast<size_t>(g.gw);
			for (int bx = 4; bx <= 6; ++bx)
			{
				const double staticLag = (tgtSky - mapStaticRef.Extra()[rowMid + bx]) / tgtSky;
				Assert::IsTrue(staticLag > 0.40,
					(L"Negative control: static dn_prev must lag > 40% at panning sky block " + std::to_wstring(bx)).c_str());

				const double p3Lag = std::fabs(tgtSky - mapP3.Extra()[rowMid + bx]) / tgtSky;
				const double p7Lag = std::fabs(tgtSky - mapP7.Extra()[rowMid + bx]) / tgtSky;
				Assert::IsTrue(p3Lag < 0.05, L"W4-6.5 P3 advection must track panning sky within < 5% of target");
				Assert::IsTrue(p7Lag < 0.05, L"W4-6.5 P7 homography advection must track panning sky within < 5% of target");
			}

			// 3. Zero spill onto textured trees (bx >= 7):
			for (int bx = 7; bx < g.gw; ++bx)
			{
				Assert::AreEqual(0.0, mapP3.Extra()[rowMid + bx], 1e-9, L"P3 advection must not spill dither onto textured trees");
				Assert::AreEqual(0.0, mapP7.Extra()[rowMid + bx], 1e-9, L"P7 advection must not spill dither onto textured trees");
			}

			// 4. Out-of-frame left border reveal (bx = 0 on step 3, prev_blk.x = -1 < 0): initializes directly to tgt = 0.0,
			//    whereas static / edge-clamped state stays stuck > 0.30!
			Assert::IsTrue(mapStaticRef.Extra()[rowMid + 0] > 0.85 * tgtSky,
				L"Negative control: without border-reveal reset, newly revealed tree block retains stale sky extra");
			Assert::AreEqual(0.0, mapP3.Extra()[rowMid + 0], 1e-9, L"P3 border reveal must initialize directly to new block tgt");
			Assert::AreEqual(0.0, mapP7.Extra()[rowMid + 0], 1e-9, L"P7 border reveal must initialize directly to new block tgt");
		}

		// The shared reset / off / missing decision needs no grain or evidence planes (the GPU callers use it alone).
		TEST_METHOD(StateTrackerDecidesResetOffAndMissingWithoutPlanes)
		{
			const RegionEvidence::Grid g = RegionEvidence::MakeGrid(96, 64, 8);
			DitherNeed::StateTracker t;
			DitherNeed::FrameArgs a = DnArgs(g, 1.0 / 60, false, "fp");
			a.needed = true;
			DitherNeed::Decision d = t.Decide(a);
			Assert::IsTrue(d.result == DitherNeed::Result::On && d.reset && !d.off, L"first frame resets");
			Assert::AreEqual(std::string("dither need: on"), d.status);
			d = t.Decide(a);
			Assert::IsFalse(d.reset, L"held");
			DitherNeed::FrameArgs b = a; b.discontinuity = true;
			Assert::IsTrue(t.Decide(b).reset, L"discontinuity");
			b = a; b.colorBits = 10;
			Assert::IsTrue(t.Decide(b).reset, L"colour depth");
			Assert::IsFalse(t.Decide(b).reset);
			b.params.aBase = 0.1;
			Assert::IsTrue(t.Decide(b).reset, L"aBase");
			b.lutFingerprint = "other";
			Assert::IsTrue(t.Decide(b).reset, L"LUT fingerprint");
			b.grid.B = 16;
			Assert::IsTrue(t.Decide(b).reset, L"grid");
			// missing: off, named, recovery resets
			b.missing = DitherNeed::kLutSizeMismatch | DitherNeed::kNoSetTexture | DitherNeed::kPassFailed;
			d = t.Decide(b);
			Assert::IsTrue(d.off && d.result == DitherNeed::Result::Unavailable && !t.Valid());
			Assert::IsTrue(d.status.find("light-level table of the wrong size") != std::string::npos);
			Assert::IsTrue(d.status.find("libplacebo without set_texture") != std::string::npos);
			Assert::IsTrue(d.status.find("GPU pass failed") != std::string::npos);
			b.missing = 0;
			Assert::IsTrue(t.Decide(b).reset, L"recovery");
			// not needed / off
			b.needed = false;
			d = t.Decide(b);
			Assert::IsTrue(d.off && d.result == DitherNeed::Result::NotNeeded);
			Assert::AreEqual(std::string("dither need: not needed (link step invisible)"), d.status);
			b.needed = true; b.enabled = false;
			d = t.Decide(b);
			Assert::IsTrue(d.off && d.result == DitherNeed::Result::Off);
			Assert::AreEqual(std::string("dither need: off"), d.status);
			t.Invalidate();
			b.enabled = true;
			Assert::IsTrue(t.Decide(b).reset);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Audit04SlowPanPerimeterAdvectionAndCorruptP3HomographyFallback)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Audit04SlowPanPerimeterAdvectionAndCorruptP3HomographyFallback)
		{
			const RegionEvidence::Grid g = RegionEvidence::MakeGrid(64, 32, 16);
			DitherNeed::FrameArgs fa;
			fa.grid = g;
			fa.dtSeconds = 1.0 / 60.0;
			fa.lutFingerprint = "audit04_advect";

			std::vector<DitherNeed::BlockIn> sky(g.Count()), calm(g.Count());
			for (size_t i = 0; i < g.Count(); ++i)
			{
				sky[i].inPicture = true;
				sky[i].V = 5.0;
				sky[i].Sout = 1.0;
				sky[i].N = 0.0;
				sky[i].banding = 1.0;

				calm[i].inPicture = true;
				calm[i].V = 5.0;
				calm[i].Sout = 1.0;
				calm[i].N = 64.0;
				calm[i].banding = 0.0;
			}

			// 1. Slow sub-half-block pan (+4 px on B=16 -> pbx = -0.25 within [-0.5, gw - 0.5]) keeps smoothed history.
			DitherNeed::Map slowMap;
			Assert::IsTrue(slowMap.Update(fa, sky) == DitherNeed::Result::On);
			Assert::AreEqual(0.35, slowMap.Extra()[0], 1e-9);

			std::vector<float> vxSlow(g.Count(), 4.0f), vyZero(g.Count(), 0.0f), trust(g.Count(), 1.0f);
			DitherNeed::MotionAdvection motSlow;
			motSlow.fieldVx = vxSlow.data();
			motSlow.fieldVy = vyZero.data();
			motSlow.fieldTrust = trust.data();
			motSlow.fieldW = g.gw;
			motSlow.fieldH = g.gh;
			Assert::IsTrue(slowMap.Update(fa, calm, &motSlow) == DitherNeed::Result::On);
			Assert::IsTrue(slowMap.Extra()[0] > 0.30,
				L"DITH-P1-02: slow pan inside [-0.5, gw - 0.5] must keep smoothed perimeter history instead of border-resetting");

			// Negative control: pan exceeding B/2 (+16 px -> pbx = -1.0 < -0.5) genuinely reveals off-raster border and resets to target (0).
			DitherNeed::Map revealMap;
			Assert::IsTrue(revealMap.Update(fa, sky) == DitherNeed::Result::On);
			std::vector<float> vxFast(g.Count(), 16.0f);
			DitherNeed::MotionAdvection motFast = motSlow;
			motFast.fieldVx = vxFast.data();
			Assert::IsTrue(revealMap.Update(fa, calm, &motFast) == DitherNeed::Result::On);
			Assert::AreEqual(0.0, revealMap.Extra()[0], 1e-9,
				L"Negative control: advection past -0.5 block boundary must trigger borderReveal reset to current target");

			// 2. Corrupt non-finite P3 vector texel must NOT claim havePrev, allowing fallback to valid P7 homography.
			DitherNeed::Map fallbackMap;
			Assert::IsTrue(fallbackMap.Update(fa, sky) == DitherNeed::Result::On);
			std::vector<float> vxCorrupt(g.Count(), std::nanf(""));
			DitherNeed::MotionAdvection motCorruptP3;
			motCorruptP3.fieldVx = vxCorrupt.data();
			motCorruptP3.fieldVy = vyZero.data();
			motCorruptP3.fieldTrust = trust.data();
			motCorruptP3.fieldW = g.gw;
			motCorruptP3.fieldH = g.gh;
			motCorruptP3.hasHomography = true;
			motCorruptP3.homography[0] = 1.0f;
			motCorruptP3.homography[2] = 4.0f;
			motCorruptP3.homography[4] = 1.0f;
			motCorruptP3.homography[8] = 1.0f;
			Assert::IsTrue(fallbackMap.Update(fa, calm, &motCorruptP3) == DitherNeed::Result::On);
			Assert::IsTrue(fallbackMap.Extra()[1] > 0.30,
				L"DITH-P1-02: NaN P3 displacement must fall back to valid P7 homography instead of poisoning havePrev");

			// 3. GLSL shader body parity check for [-0.5, re_grid - 0.5] bounds and dn_finite P3 guard.
			const std::string bodyGlsl = DitherNeed::BlockPassBodyGlsl();
			Assert::IsTrue(bodyGlsl.find("prev_blk.x >= -0.5 && prev_blk.x <= float(re_grid.x) - 0.5") != std::string::npos);
			Assert::IsTrue(bodyGlsl.find("dn_finite(dv.x) && dn_finite(dv.y)") != std::string::npos);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Audit04TargetBlockNanGrainEmptyLutCacheAndSampleExtraOverflow)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Audit04TargetBlockNanGrainEmptyLutCacheAndSampleExtraOverflow)
		{
			const DitherNeed::Params p;
			const double nanD = std::nan("");
			const float nanF = std::nanf("");

			// Positive control: clean 0-grain block gets +0.35 extra dither; high-grain block gets 0.0.
			Assert::AreEqual(0.35, DitherNeed::TargetBlock<double>(p, 0.0, 5.0, 1.0, 1.0, true, false, 4.0), 1e-9);
			Assert::AreEqual(0.0, DitherNeed::TargetBlock<double>(p, 64.0, 5.0, 1.0, 1.0, true, false, 4.0), 1e-9);

			// 1. Non-finite N, V, Sout, banding, or non-positive/NaN qOut must yield 0 rather than max +0.35 extra dither.
			Assert::AreEqual(0.0, DitherNeed::TargetBlock<double>(p, nanD, 5.0, 1.0, 1.0, true, false, 4.0), 1e-12);
			Assert::AreEqual(0.0f, DitherNeed::TargetBlock<float>(p, nanF, 5.0f, 1.0f, 1.0f, true, false, 4.0f), 1e-6f);
			Assert::AreEqual(0.0, DitherNeed::TargetBlock<double>(p, 0.0, nanD, 1.0, 1.0, true, false, 4.0), 1e-12);
			Assert::AreEqual(0.0, DitherNeed::TargetBlock<double>(p, 0.0, 5.0, nanD, 1.0, true, false, 4.0), 1e-12);
			Assert::AreEqual(0.0, DitherNeed::TargetBlock<double>(p, 0.0, 5.0, 1.0, nanD, true, false, 4.0), 1e-12);
			Assert::AreEqual(0.0, DitherNeed::TargetBlock<double>(p, 0.0, 5.0, 1.0, 1.0, true, false, 0.0), 1e-12);
			Assert::AreEqual(0.0, DitherNeed::TargetBlock<double>(p, 0.0, 5.0, 1.0, 1.0, true, false, -2.0), 1e-12);

			// 2. NeedCache must never false-hit when lut.fingerprint is empty, while still caching non-empty fingerprints.
			LightLevel::Lut emptyInvisible, emptyVisible;
			for (int i = 0; i < LightLevel::kLutSize; ++i)
			{
				emptyInvisible.e[static_cast<size_t>(i)].V = 0.0;
				emptyInvisible.e[static_cast<size_t>(i)].Sout = 1.0;
				emptyVisible.e[static_cast<size_t>(i)].V = 5.0;
				emptyVisible.e[static_cast<size_t>(i)].Sout = 1.0;
			}
			DitherNeed::NeedCache cache;
			Assert::IsFalse(cache.Get(emptyInvisible, 4.0, p));
			Assert::IsTrue(cache.LastRebuilt());
			Assert::IsTrue(cache.Get(emptyVisible, 4.0, p),
				L"DITH-P1-03: distinct LUTs with empty fingerprints must recompute rather than false-hitting stale cache");
			Assert::IsTrue(cache.LastRebuilt());
			emptyVisible.fingerprint = "named_lut";
			Assert::IsTrue(cache.Get(emptyVisible, 4.0, p));
			Assert::IsTrue(cache.LastRebuilt());
			Assert::IsTrue(cache.Get(emptyVisible, 4.0, p));
			Assert::IsFalse(cache.LastRebuilt(), L"Positive control: non-empty fingerprint caches repeat lookups");

			// 3. SampleExtra clamps large float coordinates before int cast (no INT_MIN wrap) and sanitizes non-finite inputs.
			const float gridVals[4] = { 0.05f, 0.25f, 0.10f, 0.35f };
			Assert::AreEqual(0.25f, DitherNeed::SampleExtra(gridVals, 2, 2, 16, 1.0e30f, 1.0f, 0.0f, 0.0f, 10, 0), 1e-6f);
			Assert::AreEqual(0.05f, DitherNeed::SampleExtra(gridVals, 2, 2, 16, -1.0e30f, 1.0f, 0.0f, 0.0f, 10, 0), 1e-6f);
			Assert::AreEqual(0.0f, DitherNeed::SampleExtra(gridVals, 2, 2, 16, nanF, 1.0f, 0.0f, 0.0f, 0, 0), 1e-6f);
		}
	};

	// ---- DitherNeed on the GPU (WARP unless VP_TEST_GPU=hardware): the block pass, the quantiser's use of the map -----------------
	//
	// Byte-identity of the quantiser with dither_need 0 (the owner's rule), by construction and by test: in `Temporal sigma-delta.glsl`
	// the only executed change at dither_need <= 0.5 is `float amp = noise_amplitude;` and its use in place of noise_amplitude in
	// the dither term and in resid_bound(a) (0.5 + a, the same float addition as before); the dn_extra() call and the VPDN fetches
	// sit inside `if (dither_need > 0.5)`. The tests compare a run with the dn_* parameters untouched with runs that set them (and
	// a bound texture) at dither_need 0, 16 refreshes at each of four levels, code for code.
	namespace
	{
		void DwCheck(bool ok, const std::string& what)
		{
			if (ok) return;
			Logger::WriteMessage((what + "\n").c_str());
			Assert::Fail(std::wstring(what.begin(), what.end()).c_str());
		}

		pl_tex DwRgba32f(pl_gpu gpu, int w, int h, const float* data, bool storable = false)
		{
			const auto caps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | (storable ? PL_FMT_CAP_STORABLE : 0));
			pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, caps);
			Assert::IsNotNull(fmt, L"no rgba32f format");
			pl_tex_params params{};
			params.w = w;
			params.h = h;
			params.format = fmt;
			params.sampleable = true;
			params.storable = storable;
			params.host_readable = storable;
			params.initial_data = data;
			pl_tex tex = pl_tex_create(gpu, &params);
			Assert::IsNotNull(tex, L"cannot create the texture");
			return tex;
		}

		std::vector<float> DwDownload(pl_gpu gpu, pl_tex tex)
		{
			std::vector<float> v(static_cast<size_t>(tex->params.w) * tex->params.h * 4);
			pl_tex_transfer_params d{};
			d.tex = tex;
			d.ptr = v.data();
			Assert::IsTrue(pl_tex_download(gpu, &d), L"the texture is not host-readable");
			return v;
		}

		std::string DwLf(std::string s)
		{
			size_t at = 0;
			while ((at = s.find("\r\n", at)) != std::string::npos) s.erase(at, 1);
			return s;
		}

		// ---- the quantiser with and without the map ----

		std::map<std::string, std::string> DwSigmaParams(bool full, const char* noise)
		{
			return { { "enabled", "1" }, { "levels_full", full ? "1" : "0" }, { "swapchain_bits", "10" }, { "color_bits", "10" },
				{ "noise_amplitude", noise } };
		}

		std::string DwInlineVpdnTextureBlock(const std::vector<float>& mapData, int mapW, int mapH)
		{
			static const char kHex[] = "0123456789abcdef";
			std::string block = "//!TEXTURE VPDN\n//!SIZE " + std::to_string(mapW) + " " + std::to_string(mapH) +
				"\n//!FORMAT rgba32f\n//!FILTER NEAREST\n//!BORDER CLAMP\n";
			const auto* bytes = reinterpret_cast<const uint8_t*>(mapData.data());
			const size_t nbytes = mapData.size() * sizeof(float);
			block.reserve(block.size() + nbytes * 2 + 2);
			for (size_t i = 0; i < nbytes; ++i)
			{
				block.push_back(kHex[bytes[i] >> 4]);
				block.push_back(kHex[bytes[i] & 0x0f]);
			}
			block.push_back('\n');
			return block;
		}

		// One fresh fixture, chain and sigma-delta hook (the libplacebo log checked clean at the end); body gets both.
		// `mutate` (SW-OUTPUT SCO-O-9, tests only): an optional text mutation of the loaded shader source (LF), applied after the
		// VPDN replacement; false = the mutation site was not found, and the load fails visibly.
		void DwWithSigma(const std::map<std::string, std::string>& params,
			const std::function<void(TargetLutGpuFixture&, std::vector<const pl_hook*>&)>& body,
			const std::string& vpdnReplacement = std::string(), const std::function<bool(std::string&)>& mutate = {})
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			std::string log;
			fixture.CaptureLog(&log);
			CustomHookChain::Chain chain({
				[&vpdnReplacement, &mutate](const std::string& file, std::string& source, std::string& reason)
				{
					source = LoadBundledShader(file.c_str());
					reason = "bundled shader not found";
					if (source.empty())
						return false;
					if (!vpdnReplacement.empty())
					{
						source = DwLf(source);
						static const std::string kPlaceholder =
							"//!TEXTURE VPDN\n//!SIZE 1 1\n//!FORMAT r8\n//!FILTER NEAREST\n//!BORDER CLAMP\n00\n";
						const size_t at = source.find(kPlaceholder);
						if (at == std::string::npos)
						{
							reason = "VPDN placeholder not found";
							return false;
						}
						source.replace(at, kPlaceholder.size(), vpdnReplacement);
					}
					if (mutate)
					{
						source = DwLf(source);
						if (!mutate(source))
						{
							reason = "shader mutation site not found";
							return false;
						}
					}
					return true;
				},
				[&fixture](const std::string& source) -> const pl_hook*
				{
					return pl_mpv_user_shader_parse(fixture.Gpu(), source.data(), source.size());
				},
				[](const pl_hook*& hook) { pl_mpv_user_shader_destroy(&hook); } });
			ConfiguredShaderRule sigma;
			sigma.name = "sigma_delta";
			sigma.filename = "Temporal sigma-delta.glsl";
			sigma.parameters = params;
			chain.Configure({ sigma });
			CustomHookChain::TemplateValues values;
			values.outputWidth = values.outputHeight = 2;
			chain.Ensure(values);
			std::vector<const pl_hook*> hooks;
			chain.Collect(false, hooks);
			Assert::AreEqual(size_t{ 1 }, hooks.size(), L"libplacebo rejected the sigma-delta (the dither need parameters or texture?)");
			body(fixture, hooks);
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}

		std::vector<int> DwRenderGreys(TargetLutGpuFixture& fixture, std::vector<const pl_hook*>& hooks, const std::vector<float>& greys,
			int frames, bool full)
		{
			const pl_color_levels levels = full ? PL_COLOR_LEVELS_FULL : PL_COLOR_LEVELS_LIMITED;
			std::vector<int> codes;
			for (const float grey : greys)
			{
				const std::vector<int> c = fixture.RenderTenBitSequence(hooks, levels, grey, frames, nullptr, 10);
				codes.insert(codes.end(), c.begin(), c.end());
			}
			return codes;
		}

		// A fresh hook; `frames` refreshes at each grey (the hook's state carries across the greys, the same way in every run).
		// On fork builds with PL_VP_MPV_USER_SHADER_SET_TEXTURE, binds VPDN dynamically; on standard 7.360 builds, populates
		// VPDN inline as an rgba32f //!TEXTURE block so all quantizer physics run on WARP with zero skips.
		std::vector<int> DwSigmaCodes(const std::map<std::string, std::string>& params, const std::vector<float>& greys, int frames,
			bool full, const std::vector<float>& mapData = std::vector<float>(), int mapW = 0, int mapH = 0,
			const std::function<bool(std::string&)>& mutate = {})
		{
			std::vector<int> codes;
			std::string inlineVpdn;
#ifndef PL_VP_MPV_USER_SHADER_SET_TEXTURE
			if (!mapData.empty())
				inlineVpdn = DwInlineVpdnTextureBlock(mapData, mapW, mapH);
#endif
			DwWithSigma(params, [&](TargetLutGpuFixture& fixture, std::vector<const pl_hook*>& hooks)
			{
				pl_tex map = nullptr;
				if (!mapData.empty())
				{
#ifdef PL_VP_MPV_USER_SHADER_SET_TEXTURE
					map = DwRgba32f(fixture.Gpu(), mapW, mapH, mapData.data());
					Assert::IsTrue(pl_mpv_user_shader_set_texture(hooks[0], "VPDN", map), L"VPDN not accepted");
#endif
				}
				codes = DwRenderGreys(fixture, hooks, greys, frames, full);
#ifdef PL_VP_MPV_USER_SHADER_SET_TEXTURE
				if (map)
				{
					pl_mpv_user_shader_set_texture(hooks[0], "VPDN", nullptr);
					pl_tex_destroy(fixture.Gpu(), &map);
				}
#else
				(void)map;
#endif
			}, inlineVpdn, mutate);
			return codes;
		}

		// The model of the DitherNeedWarp cases lives in DitherNeedWarpModel.h (shared with the Beta-host port).
		std::vector<float> DwGreys() { return DitherNeedWarpModel::Greys(); }

		std::wstring DwCodes(const std::vector<int>& c)
		{
			std::wstring s;
			for (const int v : c) s += std::to_wstring(v) + L" ";
			return s;
		}

		std::vector<float> DwConstantMap(int w, int h, float e) { return DitherNeedWarpModel::ConstantMap(w, h, e); }

		bool DwHaveSetTexture()
		{
#ifdef PL_VP_MPV_USER_SHADER_SET_TEXTURE
			return true;
#else
			return false;
#endif
		}

		// The GPU inputs of one golden frame (grain block texture, six precursors).
		struct DwFrameTex
		{
			pl_tex gs = nullptr, pre[RegionEvidence::kPrecursorTextures] = {};
			void Make(pl_gpu gpu, const DnFixture& fx)
			{
				const size_t n = fx.grid.Count();
				std::vector<float> g(n * 4, 0.0f);
				for (size_t i = 0; i < n; ++i) g[i * 4] = static_cast<float>(fx.grain.split.N[i]);
				gs = DwRgba32f(gpu, fx.grid.gw, fx.grid.gh, g.data());
				for (int t = 0; t < RegionEvidence::kPrecursorTextures; ++t)
				{
					std::vector<float> d(n * 4, 0.0f);
					for (size_t i = 0; i < n; ++i)
						for (int c = 0; c < 4; ++c)
							d[i * 4 + c] = static_cast<float>(fx.pre.data[i * RegionEvidence::kPrecursorChannels + t * 4 + c]);
					pre[t] = DwRgba32f(gpu, fx.grid.gw, fx.grid.gh, d.data());
				}
			}
			void Destroy(pl_gpu gpu)
			{
				pl_tex_destroy(gpu, &gs);
				for (pl_tex& t : pre) pl_tex_destroy(gpu, &t);
			}
		};

		// A pass argument set for frame `fx` with healthy inputs.
		DitherNeed::Gpu::Args DwArgs(const DwFrameTex& ft, const DnFixture& fx, pl_tex lut, pl_tex lutOut, const DitherNeed::FrameArgs& fa)
		{
			DitherNeed::Gpu::Args a;
			a.gsBlocks = ft.gs;
			for (int t = 0; t < RegionEvidence::kPrecursorTextures; ++t) a.precursors[t] = ft.pre[t];
			a.lut = lut; a.lutOut = lutOut;
			a.gridW = fx.grid.gw; a.gridH = fx.grid.gh; a.blockPx = fx.grid.B;
			a.derive = RegionEvidence::Uniforms(RegionEvidence::DeriveParams());
			a.params = fa.params;
			a.qOut = DitherNeed::QOut(fa.colorBits);
			a.alpha = DitherNeed::AlphaFor(fa.dtSeconds, fa.params.tauSeconds);
			return a;
		}

		std::vector<DitherNeed::BlockInT<float>> DwBlocksF(const DnFixture& fx)
		{
			std::vector<DitherNeed::BlockIn> b;
			Assert::AreEqual(0u, DitherNeed::Gather(fx.Inputs(), fx.grid, b));
			std::vector<DitherNeed::BlockInT<float>> bf(b.size());
			for (size_t i = 0; i < b.size(); ++i)
			{
				bf[i].N = static_cast<float>(b[i].N); bf[i].meanY = static_cast<float>(b[i].meanY);
				bf[i].banding = static_cast<float>(b[i].banding); bf[i].V = static_cast<float>(b[i].V);
				bf[i].Sout = static_cast<float>(b[i].Sout); bf[i].inPicture = b[i].inPicture; bf[i].overlay = b[i].overlay;
			}
			return bf;
		}

		double DwWorstDiff(pl_gpu gpu, pl_tex cur, const std::vector<float>& want)
		{
			const std::vector<float> got = DwDownload(gpu, cur);
			double worst = 0.0;
			for (size_t i = 0; i < want.size(); ++i) worst = (std::max)(worst, std::fabs(static_cast<double>(got[i * 4]) - want[i]));
			return worst;
		}
	}

	TEST_CLASS(DitherNeedWarpTests)
	{
	public:
		// P7-14 (05-#20): behavioral WARP GPU proof that exact integer codes (black 64, white 940, WTW 980, BTB 24)
		// never move under active sigma-delta carry, contrasted with a fractional level negative control that DOES dither.
		BEGIN_TEST_METHOD_ATTRIBUTE(ExactCodesAreNeverMovedByTheCarryTextInTheShader)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ExactCodesAreNeverMovedByTheCarryTextInTheShader)
		{
			const std::vector<float> exactLevels = { 0.0f, 1.0f, 1.0f + 40.0f / 876.0f, -40.0f / 876.0f };
			const int frames = 12;
			const std::vector<int> noDither = DwSigmaCodes(DwSigmaParams(false, "0"), exactLevels, frames, false);
			const std::vector<int> withCarry = DwSigmaCodes(DwSigmaParams(false, "0.5"), exactLevels, frames, false);
			for (size_t g = 0; g < exactLevels.size(); ++g)
				for (int j = 0; j < frames; ++j)
					Assert::AreEqual(noDither[g * frames + j], withCarry[g * frames + j],
						L"exact integer code moved under active sigma-delta carry");
			// Mandatory negative control (Rule 3): fractional level (code 502.35 on limited 64..940) MUST actively dither.
			const std::vector<float> fracLevel = { (502.35f - 64.0f) / 876.0f };
			const std::vector<int> fracCodes = DwSigmaCodes(DwSigmaParams(false, "0.5"), fracLevel, frames, false);
			bool fracMoved = false;
			for (int j = 1; j < frames; ++j)
				fracMoved = fracMoved || (fracCodes[static_cast<size_t>(j)] != fracCodes[0]);
			Assert::IsTrue(fracMoved, L"negative control: fractional level must dither under active sigma-delta carry");
		}

		TEST_METHOD(DitherNeedWarpAccessorTextIsInTheShader)
		{
			const std::string shader = DwLf(LoadBundledShader("Temporal sigma-delta.glsl"));
			Assert::IsFalse(shader.empty(), L"bundled shader not found");
			const std::string accessor = DwLf(DitherNeed::ExtraAccessorGlsl());
			Assert::IsTrue(shader.find(accessor) != std::string::npos, L"dn_extra in the shader differs from DitherNeedGlsl.h");
			Assert::IsTrue(shader.find(accessor, shader.find(accessor) + 1) == std::string::npos, L"dn_extra appears twice");
			for (const char* needed : { "//!PARAM dither_need\n", "//!PARAM dn_scale_x\n", "//!PARAM dn_scale_y\n", "//!PARAM dn_off_x\n",
				"//!PARAM dn_off_y\n", "//!PARAM dn_block\n", "//!TEXTURE VPDN\n//!SIZE 1 1\n//!FORMAT r8\n//!FILTER NEAREST\n//!BORDER CLAMP\n00\n",
				"//!BIND VPDN\n", "float resid_bound(float a)", "* 2.0 * amp);" })
				Assert::IsTrue(shader.find(needed) != std::string::npos, (std::wstring(L"the shader lacks: ") + DnWide(needed)).c_str());
			// The quantiser pass is the only pass that binds VPDN.
			size_t binds = 0;
			for (size_t at = shader.find("//!BIND VPDN"); at != std::string::npos; at = shader.find("//!BIND VPDN", at + 1)) ++binds;
			Assert::AreEqual(size_t{ 1 }, binds);
			Assert::IsTrue(shader.find("resid_bound(noise_amplitude)") == std::string::npos, L"resid_bound must take the pixel's amplitude");
		}

		// (a) The block pass against the float mirror (MapF) over the golden frames: a first frame, discontinuities (reset),
		// smoothing, hysteresis holds (the repeated frames), then an off frame (zeros) and the recovery (reset).
		BEGIN_TEST_METHOD_ATTRIBUTE(DitherNeedWarpBlockPassMatchesTheFloatMirror)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DitherNeedWarpBlockPassMatchesTheFloatMirror)
		{
			using namespace DitherNeedGolden;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch);
			DnFixture fx[3];
			pl_tex gsTex[3] = {};
			pl_tex pre[3][RegionEvidence::kPrecursorTextures] = {};
			for (int f = 0; f < 3; ++f)
			{
				fx[f].Make(f);
				const size_t n = fx[f].grid.Count();
				std::vector<float> gs(n * 4, 0.0f);
				for (size_t i = 0; i < n; ++i) gs[i * 4] = static_cast<float>(fx[f].grain.split.N[i]);
				gsTex[f] = DwRgba32f(gpu, fx[f].grid.gw, fx[f].grid.gh, gs.data());
				for (int t = 0; t < RegionEvidence::kPrecursorTextures; ++t)
				{
					std::vector<float> d(n * 4, 0.0f);
					for (size_t i = 0; i < n; ++i)
						for (int c = 0; c < 4; ++c)
							d[i * 4 + c] = static_cast<float>(fx[f].pre.data[i * RegionEvidence::kPrecursorChannels + t * 4 + c]);
					pre[f][t] = DwRgba32f(gpu, fx[f].grid.gw, fx[f].grid.gh, d.data());
				}
			}
			const LightLevel::Lut lut = DnFixture::GoldenLut();
			const std::vector<float> lutTexels = LightLevel::PackTexels(lut), outTexels = LightLevel::PackOutputTexels(lut);
			pl_tex lutTex = DwRgba32f(gpu, LightLevel::kLutSize, 1, lutTexels.data());
			pl_tex lutOutTex = DwRgba32f(gpu, LightLevel::kLutSize, 1, outTexels.data());

			DitherNeed::Gpu::BlockPass pass;
			pass.SetHostReadable(true);
			DitherNeed::MapF mirror;
			double worst = 0.0, worstOther = 0.0;
			float raisedMax = 0.0f;
			bool afterOff = false;
			for (int s = 0; s < kSteps + 2; ++s)
			{
				const bool offStep = s == kSteps;
				const int frame = s < kSteps ? kStep[s].frame : 1;
				const bool disc = s < kSteps && kStep[s].discontinuity != 0;
				const double dt = s < kSteps ? kStep[s].dt : 1.0 / 60;
				const DnFixture& in = fx[frame];
				DitherNeed::FrameArgs fa = DnArgs(in.grid, dt, disc, "golden");
				fa.colorBits = kColorBits;
				fa.enabled = !offStep;
				fa.needed = true;
				std::vector<DitherNeed::BlockIn> b;
				Assert::AreEqual(0u, DitherNeed::Gather(in.Inputs(), in.grid, b));
				std::vector<DitherNeed::BlockInT<float>> bf(b.size());
				for (size_t i = 0; i < b.size(); ++i)
				{
					bf[i].N = static_cast<float>(b[i].N); bf[i].meanY = static_cast<float>(b[i].meanY);
					bf[i].banding = static_cast<float>(b[i].banding); bf[i].V = static_cast<float>(b[i].V);
					bf[i].Sout = static_cast<float>(b[i].Sout); bf[i].inPicture = b[i].inPicture; bf[i].overlay = b[i].overlay;
				}
				const DitherNeed::Result res = mirror.Update(fa, bf);
				Assert::IsTrue(res == (offStep ? DitherNeed::Result::Off : DitherNeed::Result::On));

				DitherNeed::Gpu::Args a;
				a.gsBlocks = gsTex[frame];
				for (int t = 0; t < RegionEvidence::kPrecursorTextures; ++t) a.precursors[t] = pre[frame][t];
				a.lut = lutTex; a.lutOut = lutOutTex;
				a.gridW = in.grid.gw; a.gridH = in.grid.gh; a.blockPx = in.grid.B;
				a.derive = RegionEvidence::Uniforms(RegionEvidence::DeriveParams());
				a.params = fa.params;
				a.qOut = DitherNeed::QOut(kColorBits);
				a.alpha = DitherNeed::AlphaFor(dt, fa.params.tauSeconds);
				// reset / off come from the shared decision (DitherNeed::StateTracker::Decide), not from this test
				const DitherNeed::Gpu::BlockPass::StepResult st = pass.Step(gpu, dispatch, a, fa, false);
				Assert::IsTrue(st.decision.result == res, L"the GPU decision differs from the CPU class");
				const bool expectReset = s == 0 || disc || afterOff;
				afterOff = offStep;
				if (offStep)
				{
					Assert::IsFalse(st.ran);
					Assert::IsTrue(pass.Current() == nullptr, L"a skipped frame must leave no product to bind");
					Assert::AreEqual(std::string("dither need: off"), st.decision.status);
					for (const float v : mirror.Extra()) Assert::AreEqual(0.0f, v);
					continue;
				}
				Assert::AreEqual(expectReset, st.decision.reset, L"reset decision");
				DwCheck(st.ran, "the block pass failed: " + pass.LastError());
				const std::vector<float> got = DwDownload(gpu, pass.Current());
				const std::vector<float>& want = mirror.Extra();
				Assert::AreEqual(want.size(), in.grid.Count());
				for (size_t i = 0; i < want.size(); ++i)
				{
					worst = (std::max)(worst, std::fabs(static_cast<double>(got[i * 4]) - want[i]));
					worstOther = (std::max)(worstOther, static_cast<double>(std::fabs(got[i * 4 + 1]) + std::fabs(got[i * 4 + 2]) + std::fabs(got[i * 4 + 3])));
					raisedMax = (std::max)(raisedMax, want[i]);
				}
			}
			char msg[160];
			std::snprintf(msg, sizeof(msg), "DITHER_NEED_BLOCK_PASS steps=%d worst=%.3e other_channels=%.1e max_extra=%.3f vram=%zu\n", kSteps + 2, worst,
				worstOther, raisedMax, pass.VramBytes());
			Logger::WriteMessage(msg);
			DwCheck(worst <= 1e-5, std::string("the block pass differs from the float mirror: ") + msg);
			DwCheck(worstOther == 0.0, "channels y, z, w of the state must be zero");
			DwCheck(raisedMax > 0.05f, "the golden frames must raise at least one block");
			Assert::AreEqual(static_cast<size_t>(2) * fx[0].grid.Count() * 16, pass.VramBytes());
			pass.Release(gpu);
			pl_tex_destroy(gpu, &lutTex);
			pl_tex_destroy(gpu, &lutOutTex);
			for (int f = 0; f < 3; ++f)
			{
				pl_tex_destroy(gpu, &gsTex[f]);
				for (int t = 0; t < RegionEvidence::kPrecursorTextures; ++t) pl_tex_destroy(gpu, &pre[f][t]);
			}
			pl_dispatch_destroy(&dispatch);
		}

		// (b) dither_need 0 (with the other dn_* set, and a map bound where the fork allows) is byte-identical to the dn_* untouched.
		// (c) dither_need 1 with the 1x1 placeholder, and with an all-zero map, is identical too.
		BEGIN_TEST_METHOD_ATTRIBUTE(DitherNeedWarpOffAndZeroMapAreByteIdentical)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DitherNeedWarpOffAndZeroMapAreByteIdentical)
		{
			const std::vector<float> greys = DwGreys();
			const int frames = 16;
			const std::vector<int> base = DwSigmaCodes(DwSigmaParams(true, "0.15"), greys, frames, true);
			Assert::AreEqual(greys.size() * frames, base.size());
			bool varies = false;
			for (int j = 0; j < frames; ++j) varies = varies || base[static_cast<size_t>(j)] != base[0];
			Assert::IsTrue(varies, L"the reference run must dither (noise_amplitude 0.15 at an off-grid level)");

			auto withDn = [](std::map<std::string, std::string> p, const char* need)
			{
				p["dither_need"] = need;
				p["dn_scale_x"] = "3.7"; p["dn_scale_y"] = "0.5"; p["dn_off_x"] = "11"; p["dn_off_y"] = "-4"; p["dn_block"] = "32";
				return p;
			};
			const std::vector<int> offSet = DwSigmaCodes(withDn(DwSigmaParams(true, "0.15"), "0"), greys, frames, true);
			Assert::IsTrue(offSet == base, (L"dither_need 0 with dn_* set differs: " + DwCodes(offSet) + L" vs " + DwCodes(base)).c_str());

			// (c) placeholder: dither_need 1, nothing bound (VPDN is the 1x1 zero r8 texture).
			const std::vector<int> placeholder = DwSigmaCodes(withDn(DwSigmaParams(true, "0.15"), "1"), greys, frames, true);
			Assert::IsTrue(placeholder == base, (L"dither_need 1 with the placeholder differs: " + DwCodes(placeholder) + L" vs " + DwCodes(base)).c_str());

		}

		// (b2) the bound-map cases of (b): an all-zero map, and a non-zero map with dither_need 0, are byte-identical too.
		BEGIN_TEST_METHOD_ATTRIBUTE(DitherNeedWarpBoundMapCasesAreByteIdentical)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DitherNeedWarpBoundMapCasesAreByteIdentical)
		{
			const std::vector<float> greys = DwGreys();
			const int frames = 16;
			const std::vector<int> base = DwSigmaCodes(DwSigmaParams(true, "0.15"), greys, frames, true);
			auto withDn = [](std::map<std::string, std::string> p, const char* need)
			{
				p["dither_need"] = need;
				p["dn_scale_x"] = "3.7"; p["dn_scale_y"] = "0.5"; p["dn_off_x"] = "11"; p["dn_off_y"] = "-4"; p["dn_block"] = "32";
				return p;
			};
			const std::vector<int> zero = DwSigmaCodes(withDn(DwSigmaParams(true, "0.15"), "1"), greys, frames, true, DwConstantMap(4, 3, 0.0f), 4, 3);
			Assert::IsTrue(zero == base, (L"dither_need 1 with an all-zero map differs: " + DwCodes(zero) + L" vs " + DwCodes(base)).c_str());
			// dither_need 0 with a non-zero map bound: never read.
			const std::vector<int> unread = DwSigmaCodes(withDn(DwSigmaParams(true, "0.15"), "0"), greys, frames, true, DwConstantMap(4, 3, 0.3f), 4, 3);
			Assert::IsTrue(unread == base, (L"dither_need 0 with a bound map differs: " + DwCodes(unread) + L" vs " + DwCodes(base)).c_str());
			// Same-input negative control (Rule 3): dither_need 1 with the SAME non-zero 0.3f map MUST change codes,
			// proving VPDN is genuinely sampled and `unread == base` is not vacuous.
			const std::vector<int> active = DwSigmaCodes(withDn(DwSigmaParams(true, "0.15"), "1"), greys, frames, true, DwConstantMap(4, 3, 0.3f), 4, 3);
			Assert::IsTrue(active != base, L"negative control: dither_need 1 with non-zero VPDN map must alter codes");
		}

		// (d) A constant extra e: the codes equal the CPU quantiser model at amplitude aBase + e, exactly (P6-DITHERMODEL: the model
		// mirrors the shader, so the bar is code-for-code equality, no 1 + amp slack). For each grey the frame phase (the shader's
		// frame / 5 counter has an unknown but fixed start) and the quantiser input x (the exact rgba16f texel, or one store step
		// lower, +-dx of colour-math error) are fitted ONCE from the plain run; every raised-amplitude run of that grey must then
		// match the model at that same phase and x. Greys: the four full-range greys (549.46 off-code; 678, 800, 999 arrive inside
		// the whole-code snap window and are exact), a full-range grey exactly on a code (256), and a limited-range near-black
		// level an eighth of a code above black 64, where the shader clamps k at black (GEM-026) and the old model did not.
		BEGIN_TEST_METHOD_ATTRIBUTE(DitherNeedWarpConstantExtraFollowsTheCpuQuantiserModel)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DitherNeedWarpConstantExtraFollowsTheCpuQuantiserModel)
		{
			const int frames = 16;
			const float aBase = 0.15f;
			const float extras[] = { 0.1f, 0.25f, 0.35f };
			auto codesText = [](const int* c, int n)
			{
				std::string s;
				for (int j = 0; j < n; ++j) s += std::to_string(c[j]) + " ";
				return s;
			};
			struct Leg
			{
				bool full;
				std::vector<float> greys;    // the rendered RGB greys
				std::vector<float> texels;   // the OUTPUT texel each grey arrives as
				bool nearBlack;
			};
			std::vector<float> fullGreys = DwGreys();
			fullGreys.push_back(DitherNeedWarpModel::ExactCodeTexel());
			const float nearBlack = DitherNeedWarpModel::NearBlackTexel();
			const Leg legs[] = {
				{ true, fullGreys, fullGreys, false },
				{ false, { DitherNeedWarpModel::LimitedGreyFor(nearBlack) }, { nearBlack }, true },
			};
			bool differs = false;
			bool nearBlackControlled = false;
			for (const Leg& leg : legs)
			{
				const SigmaDeltaDomain::CodeLimits limits = DitherNeedWarpModel::ShaderLimits(10, leg.full);
				const double black = DitherNeedWarpModel::ShaderBlackCode(10, leg.full);
				const std::vector<int> base = DwSigmaCodes(DwSigmaParams(leg.full, "0.15"), leg.greys, frames, leg.full);
				Assert::AreEqual(leg.greys.size() * frames, base.size());
				std::vector<std::vector<int>> raised;
				std::vector<float> amps;
				for (const float e : extras)
				{
					std::map<std::string, std::string> p = DwSigmaParams(leg.full, "0.15");
					p["dither_need"] = "1";
					p["dn_block"] = "16";
					raised.push_back(DwSigmaCodes(p, leg.greys, frames, leg.full, DwConstantMap(4, 3, e), 4, 3));
					amps.push_back((std::min)(aBase + (std::max)(e, 0.0f), 0.5f));
				}
				for (size_t g = 0; g < leg.greys.size(); ++g)
				{
					const std::string where = std::string(leg.full ? "full" : "limited") + " grey " + std::to_string(g) + " (texel " +
						std::to_string(leg.texels[g]) + ")";
					const int* plain = &base[g * frames];
					const std::vector<DitherNeedWarpModel::Fit> fits = DitherNeedWarpModel::PlainFits(plain, frames, aBase,
						DitherNeedWarpModel::ArrivalCandidates(leg.texels[g]), limits);
					DwCheck(!fits.empty(), "no frame phase and input make the CPU model reproduce the plain run at " + where + ": " +
						codesText(plain, frames));
					std::vector<DitherNeedWarpModel::Run> runs;
					DitherNeedWarpModel::Run plainRun;
					plainRun.codes = plain;
					plainRun.amp = aBase;
					runs.push_back(plainRun);
					for (size_t i = 0; i < raised.size(); ++i)
					{
						DitherNeedWarpModel::Run run;
						run.codes = &raised[i][g * frames];
						run.amp = amps[i];
						runs.push_back(run);
						for (int j = 0; j < frames; ++j) differs = differs || run.codes[j] != plain[j];
					}
					const DitherNeedWarpModel::Fit fit = DitherNeedWarpModel::FitForAllRuns(fits, runs, frames, limits);
					std::string raisedText;
					for (size_t i = 1; i < runs.size(); ++i) raisedText += "| " + codesText(runs[i].codes, frames);
					DwCheck(fit.phase >= 0, "the raised-amplitude codes at " + where + " leave the CPU model at the plain run's phase and input: " +
						raisedText);
					Logger::WriteMessage((where + ": phase " + std::to_string(fit.phase) + ", x " + std::to_string(fit.x) + "\n").c_str());
					if (!leg.nearBlack)
						continue;
					// The shader never emits a code below black for x >= black (GEM-026).
					DwCheck(fit.x >= black && fit.x < black + 1.0, "the near-black input is not within one code above black");
					for (const DitherNeedWarpModel::Run& run : runs)
						for (int j = 0; j < frames; ++j)
							DwCheck(run.codes[j] >= black, "the shader emitted a code below black at " + where + ": " + codesText(run.codes, frames));
					// Negative control (rule 14): the old model (no black clamp, black == min) at the same phase and input emits a
					// code below black and misses the shader's codes, so this grey discriminates the model change.
					const SigmaDeltaDomain::CodeLimits old = DitherNeedWarpModel::WithBlack(limits, limits.min);
					bool oldBelow = false, oldMisses = false;
					for (const DitherNeedWarpModel::Run& run : runs)
					{
						std::vector<int> oldCodes(static_cast<size_t>(frames));
						DitherNeedWarpModel::ModelCodes(oldCodes.data(), frames, fit.x, old, fit.phase, run.amp);
						for (const int k : oldCodes) oldBelow = oldBelow || k < black;
						oldMisses = oldMisses || !DitherNeedWarpModel::ModelMatchesAt(run.codes, frames, fit.x, old, fit.phase, run.amp);
					}
					DwCheck(oldBelow && oldMisses, "negative control: the black-less model must emit below black and miss the shader at " +
						where);
					nearBlackControlled = true;
				}
			}
			DwCheck(nearBlackControlled, "the near-black grey was not checked");
			DwCheck(differs, "a raised amplitude must change at least one code (the test would be vacuous)");
		}

		// SW-OUTPUT SCO-O-9 (integrator ruling: option 2): the independent derivation of the sigma-delta's codes is
		// DitherNeedWarpConstantExtraFollowsTheCpuQuantiserModel (the CPU model SigmaDeltaDomain::QuantiseStep + Ign, fitted once
		// per grey, then code-for-code equal on every run). This is its shader-mutant negative control: the SAME harness and
		// greys with the quantiser's dither scaled by 1.5 (`* 2.0 * amp` -> `* 3.0 * amp` on the noise line, a text mutation of
		// the loaded copy only; the shader file is untouched). The unmutated shader must fit the model at every grey (positive
		// control, the existing claim recomputed in this run); the mutant must leave the model at one grey at least. Only greys
		// whose plain run dithers can discriminate (an exact code zeroes d, shader `d = mix(d, 0, exact_code)`), so at least one
		// such grey is required (non-vacuity). Bar: exact model equality (the model claims to mirror the shader), searched over
		// every phase (64) and arrival candidate by the same PlainFits / FitForAllRuns as the derivation - no tolerance.
		BEGIN_TEST_METHOD_ATTRIBUTE(DitherNeedWarpShaderMutantBreaksTheCpuQuantiserModel)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DitherNeedWarpShaderMutantBreaksTheCpuQuantiserModel)
		{
			static const std::string kNoise = "vec3 d = vec3((ign(vec2(pos), frame / 5) - 0.5) * 2.0 * amp);";
			static const std::string kMutant = "vec3 d = vec3((ign(vec2(pos), frame / 5) - 0.5) * 3.0 * amp);";
			const std::string shader = DwLf(LoadBundledShader("Temporal sigma-delta.glsl"));
			Assert::IsFalse(shader.empty(), L"bundled shader not found");
			size_t sites = 0;
			for (size_t at = shader.find(kNoise); at != std::string::npos; at = shader.find(kNoise, at + 1))
				++sites;
			Assert::AreEqual(size_t{ 1 }, sites, L"the quantiser's noise line (the mutation site) occurs exactly once");
			const std::function<bool(std::string&)> mutant = [](std::string& source)
			{
				const size_t at = source.find(kNoise);
				if (at == std::string::npos)
					return false;
				source.replace(at, kNoise.size(), kMutant);
				return true;
			};

			const int frames = 16;
			const float aBase = 0.15f;
			const float extras[] = { 0.1f, 0.25f, 0.35f };
			const std::vector<float> greys = DwGreys();
			const SigmaDeltaDomain::CodeLimits limits = DitherNeedWarpModel::ShaderLimits(10, true);
			struct Outcome
			{
				std::vector<bool> fits;
				std::vector<bool> dithers;
			};
			// The derivation's procedure for one shader variant: plain run + three raised-amplitude runs per grey, one fit.
			auto evaluate = [&](const std::function<bool(std::string&)>& mutate)
			{
				const std::vector<int> base = DwSigmaCodes(DwSigmaParams(true, "0.15"), greys, frames, true,
					std::vector<float>(), 0, 0, mutate);
				Assert::AreEqual(greys.size() * frames, base.size());
				std::vector<std::vector<int>> raised;
				std::vector<float> amps;
				for (const float e : extras)
				{
					std::map<std::string, std::string> p = DwSigmaParams(true, "0.15");
					p["dither_need"] = "1";
					p["dn_block"] = "16";
					raised.push_back(DwSigmaCodes(p, greys, frames, true, DwConstantMap(4, 3, e), 4, 3, mutate));
					amps.push_back((std::min)(aBase + (std::max)(e, 0.0f), 0.5f));
				}
				Outcome o;
				for (size_t g = 0; g < greys.size(); ++g)
				{
					const int* plain = &base[g * frames];
					bool varies = false;
					for (int j = 1; j < frames; ++j)
						varies = varies || plain[j] != plain[0];
					const std::vector<DitherNeedWarpModel::Fit> fits = DitherNeedWarpModel::PlainFits(plain, frames, aBase,
						DitherNeedWarpModel::ArrivalCandidates(greys[g]), limits);
					std::vector<DitherNeedWarpModel::Run> runs;
					DitherNeedWarpModel::Run plainRun;
					plainRun.codes = plain;
					plainRun.amp = aBase;
					runs.push_back(plainRun);
					for (size_t i = 0; i < raised.size(); ++i)
					{
						DitherNeedWarpModel::Run run;
						run.codes = &raised[i][g * frames];
						run.amp = amps[i];
						runs.push_back(run);
					}
					const bool fit = !fits.empty() && DitherNeedWarpModel::FitForAllRuns(fits, runs, frames, limits).phase >= 0;
					o.fits.push_back(fit);
					o.dithers.push_back(varies);
				}
				return o;
			};

			const Outcome original = evaluate({});
			const Outcome mutated = evaluate(mutant);
			size_t dithering = 0, broken = 0;
			for (size_t g = 0; g < greys.size(); ++g)
			{
				Assert::IsTrue(original.fits[g], (L"positive control: the unmutated shader must follow the model at grey " +
					std::to_wstring(g)).c_str());
				if (!original.dithers[g])
					continue;
				++dithering;
				broken += mutated.fits[g] ? 0u : 1u;
			}
			Logger::WriteMessage(("SCO-O-9 mutant: dithering greys " + std::to_string(dithering) + ", model broken at " +
				std::to_string(broken) + "\n").c_str());
			Assert::IsTrue(dithering > 0, L"no grey dithers: the mutant could not be detected (vacuous)");
			Assert::IsTrue(broken > 0, L"the dither-scaled shader mutant still follows the CPU model: the model equality cannot fail");
		}

		// (e) Total amplitude 0.5 (aBase 0.15 + e 0.35): codes that are exact without any dither stay exact: black, white, and
		// the footroom / headroom levels when libplacebo hands them through.
		BEGIN_TEST_METHOD_ATTRIBUTE(DitherNeedWarpExactCodesStayExactAtTheAmplitudeCap)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DitherNeedWarpExactCodesStayExactAtTheAmplitudeCap)
		{
			// black, white, WTW (code 980), BTB (code 24): signal levels 0, 1, 1 + 40/876, -40/876 on the limited 64..940 grid (TQ-CD-M5).
			const std::vector<float> levels = { 0.0f, 1.0f, 1.0f + 40.0f / 876.0f, -40.0f / 876.0f };
			const int frames = 16;
			const std::vector<int> exact = DwSigmaCodes(DwSigmaParams(false, "0"), levels, frames, false);
			std::map<std::string, std::string> p = DwSigmaParams(false, "0.15");
			p["dither_need"] = "1";
			p["dn_block"] = "16";
			const std::vector<int> capped = DwSigmaCodes(p, levels, frames, false, DwConstantMap(4, 3, 0.35f), 4, 3);
			int asserted = 0;
			for (size_t g = 0; g < levels.size(); ++g)
			{
				bool constant = true;
				for (int j = 1; j < frames; ++j) constant = constant && exact[g * frames + j] == exact[g * frames];
				if (!constant)
				{
					Logger::WriteMessage(("level " + std::to_string(levels[g]) + " is not constant without dither; not asserted\n").c_str());
					continue;
				}
				++asserted;
				for (int j = 0; j < frames; ++j)
					Assert::AreEqual(exact[g * frames], capped[g * frames + j],
						(L"an exact code moved at total amplitude 0.5, level index " + std::to_wstring(g) + L" refresh " + std::to_wstring(j)).c_str());
			}
			Assert::AreEqual(4, asserted, L"black, white, WTW and BTB must all be exact (constant) without dither");
			Assert::IsTrue(exact[2 * frames] > 940 && exact[3 * frames] < 64, L"the WTW level must stay above 940 and the BTB level below 64");
			// Same-input negative control (Rule 3): a fractional level (code 502.35 on limited 64..940) at the
			// exact same total amplitude 0.5 MUST still dither across >= 2 codes (dither is active, not disabled).
			const std::vector<float> frac = { (502.35f - 64.0f) / 876.0f };
			const std::vector<int> fracCodes = DwSigmaCodes(p, frac, frames, false, DwConstantMap(4, 3, 0.35f), 4, 3);
			bool fracVaries = false;
			for (int j = 1; j < frames; ++j)
				fracVaries = fracVaries || (fracCodes[static_cast<size_t>(j)] != fracCodes[0]);
			Assert::IsTrue(fracVaries, L"negative control: fractional level at amplitude 0.5 must actively dither");
		}

		// (f) dn_extra against DitherNeed::SampleExtra: the text of DitherNeedGlsl.h in a probe compute pass (a test asserts it is the
		// shader's text), VPDN a random map, positions inside and outside the grid, three placements.
		BEGIN_TEST_METHOD_ATTRIBUTE(DitherNeedWarpAccessorMatchesSampleExtra)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DitherNeedWarpAccessorMatchesSampleExtra)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch);
			const int gw = 12, gh = 8;
			std::vector<float> map(static_cast<size_t>(gw) * gh), mapTexels(map.size() * 4, 0.0f);
			for (size_t i = 0; i < map.size(); ++i)
			{
				map[i] = static_cast<float>((i * 37 + 11) % 100) / 100.0f * 0.35f;
				mapTexels[i * 4] = map[i];
			}
			std::vector<int> px, py;
			for (const int y : { 0, 1, 3, 9, 20, 31, 40, 63, 70, 79, 100 })
				for (const int x : { 0, 1, 7, 16, 33, 50, 64, 95, 100, 127, 200 })
				{
					px.push_back(x);
					py.push_back(y);
				}
			const int n = static_cast<int>(px.size());
			std::vector<float> posTexels(static_cast<size_t>(n) * 4, 0.0f);
			for (int i = 0; i < n; ++i)
			{
				posTexels[static_cast<size_t>(i) * 4] = static_cast<float>(px[static_cast<size_t>(i)]);
				posTexels[static_cast<size_t>(i) * 4 + 1] = static_cast<float>(py[static_cast<size_t>(i)]);
			}
			pl_tex mapTex = DwRgba32f(gpu, gw, gh, mapTexels.data());
			pl_tex posTex = DwRgba32f(gpu, n, 1, posTexels.data());
			pl_tex outTex = DwRgba32f(gpu, n, 1, nullptr, true);
			struct Cfg { float sx, sy, ox, oy; int block; };
			const std::string header = "#define DN_N " + std::to_string(n) + "\n" + DitherNeed::ExtraAccessorGlsl();
			const char* const body = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.y == 0 && g.x < DN_N) {
    vec4 p = texelFetch(dn_pos, ivec2(g.x, 0), 0);
    imageStore(dn_out, ivec2(g.x, 0), vec4(dn_extra(p.xy), 0.0, 0.0, 0.0));
}
)GLSL";
			double worst = 0.0;
			for (const Cfg c : { Cfg{ 0.75f, 0.75f, 3.0f, 1.5f, 8 }, Cfg{ 1.0f, 1.0f, 0.0f, 0.0f, 8 }, Cfg{ 2.5f, 1.25f, -3.5f, 7.25f, 16 } })
			{
				const float blockF = static_cast<float>(c.block);
				const pl_shader_var vars[5] = { { pl_var_float("dn_scale_x"), &c.sx, true }, { pl_var_float("dn_scale_y"), &c.sy, true },
					{ pl_var_float("dn_off_x"), &c.ox, true }, { pl_var_float("dn_off_y"), &c.oy, true },
					{ pl_var_float("dn_block"), &blockF, true } };
				const pl_shader_desc desc[3] = { VpvGpu::Sampled("VPDN", mapTex), VpvGpu::Sampled("dn_pos", posTex), VpvGpu::Storage("dn_out", outTex) };
				DwCheck(VpvGpu::Pass(dispatch, "VideoProcessor dither need: accessor probe", header, body, desc, 3, vars, 5, (n + 15) / 16, 1, 0),
					"the accessor probe pass failed");
				const std::vector<float> got = DwDownload(gpu, outTex);
				for (int i = 0; i < n; ++i)
				{
					const float want = DitherNeed::SampleExtra(map.data(), gw, gh, c.block, c.sx, c.sy, c.ox, c.oy,
						px[static_cast<size_t>(i)], py[static_cast<size_t>(i)]);
					worst = (std::max)(worst, std::fabs(static_cast<double>(got[static_cast<size_t>(i) * 4]) - want));
				}
			}
			char msg[120];
			std::snprintf(msg, sizeof(msg), "DITHER_NEED_ACCESSOR positions=%d worst=%.3e\n", n, worst);
			Logger::WriteMessage(msg);
			DwCheck(worst <= 1e-6, std::string("dn_extra differs from DitherNeed::SampleExtra: ") + msg);
			pl_tex_destroy(gpu, &mapTex);
			pl_tex_destroy(gpu, &posTex);
			pl_tex_destroy(gpu, &outTex);
			pl_dispatch_destroy(&dispatch);
		}
		// Resets caused by colour depth, aBase, the LUT fingerprint and the grid are taken by the shared decision (not hand-coded):
		// the GPU block pass equals the float mirror at every step and the decision says reset exactly there.
		BEGIN_TEST_METHOD_ATTRIBUTE(DitherNeedWarpResetsFollowTheSharedDecision)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DitherNeedWarpResetsFollowTheSharedDecision)
		{
			using namespace DitherNeedGolden;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch);
			DnFixture fx; fx.Make(1);
			DwFrameTex ft; ft.Make(gpu, fx);
			const LightLevel::Lut lut = DnFixture::GoldenLut();
			const std::vector<float> lt = LightLevel::PackTexels(lut), ot = LightLevel::PackOutputTexels(lut);
			pl_tex lutTex = DwRgba32f(gpu, LightLevel::kLutSize, 1, lt.data());
			pl_tex lutOutTex = DwRgba32f(gpu, LightLevel::kLutSize, 1, ot.data());
			const std::vector<DitherNeed::BlockInT<float>> bf = DwBlocksF(fx);
			DitherNeed::Gpu::BlockPass pass;
			pass.SetHostReadable(true);
			DitherNeed::MapF mirror;
			struct Case { const char* what; bool expectReset; int colorBits; double aBase; const char* fp; int gridB; double dt; };
			// the same frame each step; only the named input changes. dt differs between held steps so a missed reset would show.
			const Case cases[] = {
				{ "first frame", true, 8, 0.15, "fpA", fx.grid.B, 1.0 / 60 },
				{ "same inputs: held", false, 8, 0.15, "fpA", fx.grid.B, 1.0 / 60 },
				{ "colour depth change", true, 10, 0.15, "fpA", fx.grid.B, 1.0 / 60 },
				{ "same again", false, 10, 0.15, "fpA", fx.grid.B, 1.0 / 30 },
				{ "aBase change", true, 10, 0.10, "fpA", fx.grid.B, 1.0 / 60 },
				{ "same again", false, 10, 0.10, "fpA", fx.grid.B, 1.0 / 30 },
				{ "LUT fingerprint change", true, 10, 0.10, "fpB", fx.grid.B, 1.0 / 60 },
				{ "same again", false, 10, 0.10, "fpB", fx.grid.B, 1.0 / 30 },
				{ "grid change", true, 10, 0.10, "fpB", fx.grid.B * 2, 1.0 / 60 } };
			double worst = 0.0;
			for (const Case& c : cases)
			{
				DitherNeed::FrameArgs fa = DnArgs(fx.grid, c.dt, false, c.fp);
				fa.colorBits = c.colorBits; fa.params.aBase = c.aBase; fa.grid.B = c.gridB; fa.needed = true;
				DitherNeed::Gpu::Args a = DwArgs(ft, fx, lutTex, lutOutTex, fa);
				a.blockPx = fa.grid.B;
				Assert::IsTrue(mirror.Update(fa, bf) == DitherNeed::Result::On);
				const DitherNeed::Gpu::BlockPass::StepResult st = pass.Step(gpu, dispatch, a, fa, false);
				DwCheck(st.ran, std::string(c.what) + ": " + pass.LastError());
				Assert::AreEqual(c.expectReset, st.decision.reset, (L"reset decision: " + DnWide(c.what)).c_str());
				worst = (std::max)(worst, DwWorstDiff(gpu, pass.Current(), mirror.Extra()));
			}
			char msg[100];
			std::snprintf(msg, sizeof(msg), "DITHER_NEED_RESETS steps=%d worst=%.3e\n", static_cast<int>(sizeof(cases) / sizeof(cases[0])), worst);
			Logger::WriteMessage(msg);
			DwCheck(worst <= 1e-5, std::string("the block pass leaves the float mirror after a reset cause: ") + msg);
			pass.Release(gpu);
			ft.Destroy(gpu);
			pl_tex_destroy(gpu, &lutTex);
			pl_tex_destroy(gpu, &lutOutTex);
			pl_dispatch_destroy(&dispatch);
		}

		// Each GPU input absent or mismatched: the frame is skipped (no pass, no product), the status names the input, and the
		// next healthy frame recovers with a reset (== a fresh mirror).
		BEGIN_TEST_METHOD_ATTRIBUTE(DitherNeedWarpEachMissingGpuInputSkipsAndRecovers)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DitherNeedWarpEachMissingGpuInputSkipsAndRecovers)
		{
			using namespace DitherNeedGolden;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch);
			DnFixture fx; fx.Make(0);
			DwFrameTex ft; ft.Make(gpu, fx);
			const LightLevel::Lut lut = DnFixture::GoldenLut();
			const std::vector<float> lt = LightLevel::PackTexels(lut), ot = LightLevel::PackOutputTexels(lut);
			pl_tex lutTex = DwRgba32f(gpu, LightLevel::kLutSize, 1, lt.data());
			pl_tex lutOutTex = DwRgba32f(gpu, LightLevel::kLutSize, 1, ot.data());
			const std::vector<float> smallData(2 * 2 * 4, 0.0f), shortData(512 * 4, 0.0f);
			pl_tex wrongGrid = DwRgba32f(gpu, 2, 2, smallData.data());
			pl_tex shortLut = DwRgba32f(gpu, 512, 1, shortData.data());
			const std::vector<DitherNeed::BlockInT<float>> bf = DwBlocksF(fx);
			struct Case { const char* what; unsigned want; };
			const Case cases[] = { { "no grain texture", DitherNeed::kNoGrain }, { "grain texture on another grid", DitherNeed::kGrainGridMismatch },
				{ "a precursor texture missing", DitherNeed::kNoPrecursors }, { "a precursor on another grid", DitherNeed::kEvidenceGridMismatch },
				{ "no light-level table", DitherNeed::kNoLut }, { "light-level table of the wrong width", DitherNeed::kLutSizeMismatch } };
			for (const Case& c : cases)
			{
				DitherNeed::Gpu::BlockPass pass;
				pass.SetHostReadable(true);
				DitherNeed::FrameArgs fa = DnArgs(fx.grid, 1.0 / 60, false, "fp");
				fa.needed = true;
				DitherNeed::Gpu::Args good = DwArgs(ft, fx, lutTex, lutOutTex, fa);
				DitherNeed::Gpu::BlockPass::StepResult st = pass.Step(gpu, dispatch, good, fa, false);
				DwCheck(st.ran && pass.Current() != nullptr, std::string(c.what) + ": the healthy first frame must run");
				DitherNeed::Gpu::Args bad = good;
				switch (c.want)
				{
				case DitherNeed::kNoGrain: bad.gsBlocks = nullptr; break;
				case DitherNeed::kGrainGridMismatch: bad.gsBlocks = wrongGrid; break;
				case DitherNeed::kNoPrecursors: bad.precursors[3] = nullptr; break;
				case DitherNeed::kEvidenceGridMismatch: bad.precursors[2] = wrongGrid; break;
				case DitherNeed::kNoLut: bad.lutOut = nullptr; break;
				default: bad.lut = shortLut; break;
				}
				st = pass.Step(gpu, dispatch, bad, fa, false);
				Assert::IsFalse(st.ran, (L"skipped: " + DnWide(c.what)).c_str());
				Assert::IsTrue((st.missing & c.want) == c.want, (L"missing bit: " + DnWide(c.what)).c_str());
				Assert::IsTrue(st.decision.result == DitherNeed::Result::Unavailable);
				Assert::IsTrue(st.decision.status.find(DitherNeed::MissingText(c.want)) != std::string::npos, L"status names the input");
				Assert::IsTrue(pass.Current() == nullptr, L"a skipped frame leaves no product to bind");
				// recovery: a reset, equal to a fresh mirror
				DitherNeed::MapF fresh;
				Assert::IsTrue(fresh.Update(fa, bf) == DitherNeed::Result::On);
				st = pass.Step(gpu, dispatch, good, fa, false);
				DwCheck(st.ran, std::string(c.what) + ": recovery " + pass.LastError());
				Assert::IsTrue(st.decision.reset, L"recovery resets");
				DwCheck(DwWorstDiff(gpu, pass.Current(), fresh.Extra()) <= 1e-5, std::string(c.what) + ": the recovered map differs from a fresh reset");
				pass.Release(gpu);
			}
			// a missing product is Unavailable even when the LUT says the step is invisible (as on the CPU), and the fa / args grids must agree
			{
				DitherNeed::Gpu::BlockPass pass;
				DitherNeed::FrameArgs fa = DnArgs(fx.grid, 1.0 / 60, false, "fp");
				fa.needed = false;
				DitherNeed::Gpu::Args bad = DwArgs(ft, fx, lutTex, lutOutTex, fa);
				bad.gsBlocks = nullptr;
				DitherNeed::Gpu::BlockPass::StepResult st = pass.Step(gpu, dispatch, bad, fa, false);
				Assert::IsTrue(st.decision.result == DitherNeed::Result::Unavailable && (st.missing & DitherNeed::kNoGrain) != 0, L"missing product + not needed");
				fa.needed = true;
				DitherNeed::Gpu::Args good = DwArgs(ft, fx, lutTex, lutOutTex, fa);
				fa.grid.gw += 1;
				st = pass.Step(gpu, dispatch, good, fa, false);
				Assert::IsTrue((st.missing & DitherNeed::kGrainGridMismatch) != 0, L"fa / args grid disagreement");
				fa.grid.gw -= 1;
				st = pass.Step(gpu, dispatch, good, fa, true);
				Assert::AreEqual(DwHaveSetTexture(), st.ran, L"without the fork's set_texture the frame is Unavailable (kNoSetTexture)");
				if (!DwHaveSetTexture()) Assert::IsTrue((st.missing & DitherNeed::kNoSetTexture) != 0);
				pass.Release(gpu);
			}
			ft.Destroy(gpu);
			pl_tex_destroy(gpu, &lutTex);
			pl_tex_destroy(gpu, &lutOutTex);
			pl_tex_destroy(gpu, &wrongGrid);
			pl_tex_destroy(gpu, &shortLut);
			pl_dispatch_destroy(&dispatch);
		}

		// HookGuard: a skipped frame (no product) binds nothing and renders the off path; with the fork call the guard binds the map
		// and Release() / the destructor restore the hook byte for byte. Without the fork call (standard 7.360 build) Apply returns
		// false, reports kNoSetTexture, sets nothing, and that leg is asserted in full. The bound leg needs the fork call, so no native
		// lane runs it: it is Beta-host case g (BetaStage RunBetaDitherNeedWarpForkTests), which drives this same HookGuard class (not a
		// mirror; GRANT #11b) and prints BETA-RAN with this test's FQN. TQ-CD-M6 is closed only by a Beta run that shows case g passing.
		BEGIN_TEST_METHOD_ATTRIBUTE(DitherNeedWarpHookGuardAppliesAndRestores)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DitherNeedWarpHookGuardAppliesAndRestores)
		{
			const std::vector<float> greys = DwGreys();
			const int frames = 16;
			const std::map<std::string, std::string> params = DwSigmaParams(true, "0.15");
			const std::vector<int> base = DwSigmaCodes(params, greys, frames, true);
			DitherNeed::Gpu::Placement place;
			place.blockPx = 16;

			// skipped frame: no product -> Apply binds nothing
			bool nullApplied = true;
			std::vector<int> skipped;
			DwWithSigma(params, [&](TargetLutGpuFixture& fixture, std::vector<const pl_hook*>& hooks)
			{
				DitherNeed::Gpu::HookGuard guard;
				nullApplied = guard.Apply(hooks.data(), static_cast<int>(hooks.size()), nullptr, place);
				skipped = DwRenderGreys(fixture, hooks, greys, frames, true);
			});
			Assert::IsFalse(nullApplied, L"a null product binds nothing");
			Assert::IsTrue(skipped == base, (L"a skipped frame must render the off path: " + DwCodes(skipped) + L" vs " + DwCodes(base)).c_str());

			// a real product: applied (rendered with the guard alive) / released before the render / destroyed before the render
			std::vector<int> bound, released, destroyed;
			bool applied = false;
			unsigned missingBit = 0;
			DwWithSigma(params, [&](TargetLutGpuFixture& fixture, std::vector<const pl_hook*>& hooks)
			{
				const std::vector<float> data = DwConstantMap(4, 3, 0.3f);
				pl_tex map = DwRgba32f(fixture.Gpu(), 4, 3, data.data());
				DitherNeed::Gpu::HookGuard guard;
				applied = guard.Apply(hooks.data(), static_cast<int>(hooks.size()), map, place);
				if (!applied) missingBit = DitherNeed::Gpu::HookGuard::MissingAfterApply();
				bound = DwRenderGreys(fixture, hooks, greys, frames, true);
				guard.Release();
				pl_tex_destroy(fixture.Gpu(), &map);
			});
			DwWithSigma(params, [&](TargetLutGpuFixture& fixture, std::vector<const pl_hook*>& hooks)
			{
				const std::vector<float> data = DwConstantMap(4, 3, 0.3f);
				pl_tex map = DwRgba32f(fixture.Gpu(), 4, 3, data.data());
				DitherNeed::Gpu::HookGuard guard;
				guard.Apply(hooks.data(), static_cast<int>(hooks.size()), map, place);
				guard.Release();
				released = DwRenderGreys(fixture, hooks, greys, frames, true);
				pl_tex_destroy(fixture.Gpu(), &map);
			});
			DwWithSigma(params, [&](TargetLutGpuFixture& fixture, std::vector<const pl_hook*>& hooks)
			{
				const std::vector<float> data = DwConstantMap(4, 3, 0.3f);
				pl_tex map = DwRgba32f(fixture.Gpu(), 4, 3, data.data());
				{
					DitherNeed::Gpu::HookGuard guard;
					guard.Apply(hooks.data(), static_cast<int>(hooks.size()), map, place);
				}   // destructor
				destroyed = DwRenderGreys(fixture, hooks, greys, frames, true);
				pl_tex_destroy(fixture.Gpu(), &map);
			});
			Assert::IsTrue(released == base, (L"after Release() the hook must render the off path: " + DwCodes(released)).c_str());
			Assert::IsTrue(destroyed == base, (L"after the destructor the hook must render the off path: " + DwCodes(destroyed)).c_str());
			if (!DwHaveSetTexture())
			{
				Assert::IsFalse(applied, L"without set_texture Apply must return false");
				Assert::AreEqual(static_cast<unsigned>(DitherNeed::kNoSetTexture), missingBit);
				Assert::IsTrue(bound == base, L"without set_texture nothing is bound: the off path");
				return;   // the unsupported leg is fully asserted above; the bound leg is Beta-host case g (RunBetaDitherNeedWarpForkTests), on the real HookGuard
			}
			Assert::IsTrue(applied, L"Apply must bind the product");
			Assert::IsTrue(bound != base, L"a bound non-zero map must change the codes (the test would be vacuous)");
		}

		// W23-4p (G-T1) live end-to-end adversarial test: SkeletonModule (analysis_lane=off) + G6 FramePhase::Entrance
		// (RunDeferredLive) -> ReadDitherNeedGpuInputs -> OutputFinishSegment::RunDitherNeedGpu -> BlockPass::Step ->
		// HookGuard::Apply + NextVectorGuard::AttachRelease + VramUsers (kUserDitherNeed) + ReleaseGpu teardown.
		// In-test negative control: on the EXACT SAME live setup without Entrance/RunDeferredLive, RunDitherNeedGpu
		// visibly declines with kNoGrain/kNoPrecursors and FallbackCatalog::DitherNeed engaged.
		BEGIN_TEST_METHOD_ATTRIBUTE(LiveEndToEndG6EntranceDrivesDitherNeedGpuBlockPassAndRelease)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LiveEndToEndG6EntranceDrivesDitherNeedGpuBlockPassAndRelease)
		{
			namespace RE = RendererExtension;
			namespace Tap = VpFrameAnalysis::SourceFrameTap;
			using Vpv::Skeleton::SkeletonModule;
			using Vpv::Resync::ResyncExtension;

			struct TempCfg
			{
				std::string path;
				explicit TempCfg(const std::string& text)
				{
					static std::atomic<int> counter{ 0 };
					char dir[MAX_PATH] = {};
					GetTempPathA(MAX_PATH, dir);
					path = std::string(dir) + "vp-dn-live-test-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(counter++) + ".cfg";
					std::ofstream out(path, std::ios::binary | std::ios::trunc);
					out << text;
				}
				~TempCfg() { std::remove(path.c_str()); }
				Vpv::Skeleton::ConfigLoader Loader() const
				{
					const std::string p = path;
					return [p](ConfigFile& c) { return c.Load(p, ConfigFile::ReadPolicy::Fresh); };
				}
			};
			struct FakeHost
			{
				VpResync::Shadow resync;
				VpResync::Drive resyncDrive;
				Vpv::Resync::HostBinding binding{ this, resync, resyncDrive };
			};
			struct HubQueryScope
			{
				static SkeletonModule*& Target() { static SkeletonModule* s = nullptr; return s; }
				static void* Dispatch(const char* iid) { return Target() ? Target()->Query(iid) : nullptr; }
				Vpv::Hub::QueryFn prev;
				explicit HubQueryScope(SkeletonModule* sk)
				{
					Target() = sk;
					prev = Vpv::Hub::QuerySlot().exchange(&Dispatch, std::memory_order_acq_rel);
				}
				~HubQueryScope()
				{
					Vpv::Hub::QuerySlot().store(prev, std::memory_order_release);
					Target() = nullptr;
				}
			};
			auto vramHeldFor = [](uint16_t id) -> uint64_t
			{
				const VpSkeleton::VramUsers::Snapshot snap = VpSkeleton::VramUsers::Instance().Take();
				for (const auto& kv : snap.heldById)
					if (kv.first == id) return kv.second;
				return 0;
			};

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();

			// Configure analysis_lane = off so ONLY consumer-driven GPU raising demand from dither_need activates it.
			TempCfg cfg("[vpv.skeleton]\nanalysis_lane=off\n");
			std::atomic<uint64_t> clockUs{ 1000 };
			SkeletonModule sk(cfg.Loader(), [&]() { return clockUs.fetch_add(100) + 100; });
			sk.SetWorkerThreadsForTesting(false);
			ResyncExtension resync;
			FakeHost hostObj;
			const void* host = &hostObj;
			HubQueryScope hubScope(&sk);

			// Provide generous card VRAM budget so the skeleton admits GPU products on WARP/test device.
			VpSkeleton::CardProfile card;
			card.vramBudgetBytes = 1ull << 30;
			card.systemRamFreeBytes = 1ull << 30;
			card.uploadGBps = 10.0;
			card.computeScale = 1.0;
			sk.SetCardForTesting(card);

			auto sendLife = [&](RE::Lifecycle kind, int code = 0, pl_gpu g = nullptr)
			{
				RE::LifecycleFacts f;
				f.host = host; f.kind = kind; f.code = code; f.gpu = g;
				sk.OnLifecycle(f);
			};
			{
				RE::LifecycleFacts rf;
				rf.host = host; rf.kind = RE::Lifecycle::SettingsApplied; rf.subject = "on";
				resync.OnLifecycle(rf);
			}
			sendLife(RE::Lifecycle::GpuCreated, 0, gpu);
			sendLife(RE::Lifecycle::SettingsApplied, 0, gpu);

			OutputEncodingRepair::Hook repair;
			OcclusionMask::Hook mask;
			OutputSegments::OutputFinishSegment finish(repair, mask);

			// Build a clean grain-free banding-prone 10-bit luma ramp (64x48) so dither_need is needed and raised.
			constexpr uint32_t kW = 64, kH = 48;
			std::vector<uint16_t> luma(kW * kH);
			for (uint32_t y = 0; y < kH; ++y)
				for (uint32_t x = 0; x < kW; ++x)
					luma[y * kW + x] = static_cast<uint16_t>(120u + (x * 160u) / kW);
			auto deliverLuma = [&](uint64_t seq)
			{
				VpSkeleton::SourceFrameView v;
				v.seq = seq;
				v.luma = luma.data();
				v.width = kW;
				v.height = kH;
				v.strideSamples = kW;
				v.msbShift = 6;
				Tap::Deliver(host, v);
			};
			auto ingress = [&](int64_t seq)
			{
				RE::IngressContext c;
				c.host = host; c.seq = seq; c.queueGeneration = 1; c.stateKey = 0x2000; c.formatKey = 7;
				c.frameCounter = seq; c.timestamp = seq * 1000; c.ticksPerSecond = 24000; c.measuredRateHz = 24.0;
				resync.OnIngress(c);
			};
			auto makeReq = [&](uint64_t seq, bool requireBind)
			{
				OutputSegments::DitherNeedGpuRequest req;
				req.requested = true;
				req.originalPathway = false;
				req.sigmaDeltaActive = true;
				req.domainSupported = true;
				req.nlsActive = false;
				req.overrideInputs = false;   // MUST read real live P10/P11 from SkeletonModule!
				req.requireBind = requireBind;
				req.colorBits = 8;
				req.gpu = gpu;
				req.host = host;
				req.sourceSequence = seq;
				req.dtSeconds = 1.0 / 24.0;
				req.aBase = 0.15;
				req.sourceCrop = { 0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH) };
				req.targetCrop = { 0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH) };
				req.lightSettings = LightLevel::Read([](const std::string&, std::string&) { return false; });
				req.lightContext.kind = LightLevel::Context::HdrToSdr;
				req.lightContext.sourcePeakNits = 1000.0;
				return req;
			};

			// ---- IN-TEST NEGATIVE CONTROL ("Prove the Hazard Is Real") ----
			// Before G6 Entrance drives RunDeferredLive, RunDitherNeedGpu on the live host registers raising
			// external demand ("dither need"), yet MUST visibly decline with kNoGrain | kNoPrecursors and
			// FallbackCatalog::DitherNeed engaged (never silently claim On!).
			{
				const DitherNeedSeam::Outcome unready = finish.RunDitherNeedGpu(makeReq(1, false), nullptr, 0);
				Assert::IsTrue(finish.DitherNeedDemandActive(), L"dither_need=auto must declare raising external demand");
				Assert::AreEqual(std::string("dither need"), sk.RaiseReasonOf(host), L"skeleton must see raising reason 'dither need'");
				Assert::IsTrue(unready.result == DitherNeed::Result::Unavailable, L"Negative control: without G6 live fill, outcome must be Unavailable");
				Assert::IsFalse(unready.extraAllowed);
				Assert::IsTrue((unready.missing & DitherNeed::kNoGrain) != 0 && (unready.missing & DitherNeed::kNoPrecursors) != 0,
					L"Negative control: missing P10 grain and P11 precursors must be explicitly named");
				Assert::IsTrue(unready.fallback.engaged && unready.fallback.id == "dither need",
					L"Negative control: FallbackCatalog::DitherNeed must engage");
				Assert::IsNull(finish.DitherNeedCurrent(), L"Negative control: no product bound/current when inputs absent");
				Assert::AreEqual(static_cast<uint64_t>(1), finish.DitherNeedCounters().framesUnavailable);
			}

			// ---- LIVE G6 ENTRANCE PATH ----
			// Drive Begin + Entrance for frames 1..3 so the raised lane builds its GPU dispatcher (even with
			// analysis_lane=off) and FramePhase::Entrance executes RunDeferredLive(seq) in topological order!
			uint64_t liveSeq = 0;
			for (int64_t s = 1; s <= 3; ++s)
			{
				clockUs.fetch_add(40000);
				ingress(s);
				if (s == 1) deliverLuma(1);
				deliverLuma(static_cast<uint64_t>(s) + 1);
				RE::FrameContext beg;
				beg.host = host; beg.phase = RE::FramePhase::Begin; beg.seq = s; beg.captureRateHz = 24.0;
				resync.OnFrame(beg);
				sk.OnFrame(beg);
				if (VpSkeleton::AnalysisLane* lane = sk.LaneOf(host))
				{
					int steps = 0;
					while (lane->StepWorker(VpSkeleton::Backend::Cpu, 0) && ++steps < 10000) {}
				}
				RE::FrameContext ent;
				ent.host = host; ent.phase = RE::FramePhase::Entrance; ent.seq = s; ent.captureRateHz = 24.0;
				sk.OnFrame(ent);
				const Vpv::Skeleton::DitherNeedGpuInputs gi = sk.ReadDitherNeedGpuInputs(host, static_cast<uint64_t>(s));
				if (gi.haveGrain && gi.haveEvidence)
				{
					liveSeq = static_cast<uint64_t>(s);
					break;
				}
				RE::FrameContext aft;
				aft.host = host; aft.phase = RE::FramePhase::AfterRender; aft.seq = s;
				sk.OnFrame(aft);
			}
			Assert::IsNotNull(sk.GpuDispatcherFor(host),
				L"GPU raising demand from dither_need must create SkeletonGpuDispatcher even when analysis_lane=off");
			Assert::IsNotNull(sk.LaneOf(host));
			Assert::IsTrue(sk.LaneOf(host)->DeferredTotals().run > 0,
				L"FramePhase::Entrance must drive AnalysisLane::RunDeferredLive");
			Assert::IsTrue(liveSeq > 0, L"G6 Entrance must populate live P10/P11 GPU products readable via ReadDitherNeedGpuInputs");
			const Vpv::Skeleton::DitherNeedGpuInputs liveIn = sk.ReadDitherNeedGpuInputs(host, liveSeq);
			Assert::IsNotNull(liveIn.gsBlocks, L"live P10 blocks texture must be non-null");
			for (size_t i = 0; i < Vpv::Skeleton::DitherNeedGpuInputs::kPrecursors; ++i)
				Assert::IsNotNull(liveIn.precursors[i], L"every live P11 precursor texture must be non-null");

			// Run live OutputFinishSegment::RunDitherNeedGpu with requireBind = false (verifies BlockPass::Step on WARP/7.360 & 377).
			{
				const DitherNeedSeam::Outcome live = finish.RunDitherNeedGpu(makeReq(liveSeq, false), nullptr, 0);
				Assert::IsTrue(live.result == DitherNeed::Result::On && live.extraAllowed,
					(L"Live G6 inputs must drive RunDitherNeedGpu to On: " + DnWide(live.status) + L" / " + DnWide(finish.DitherNeedLastError())).c_str());
				Assert::IsFalse(live.fallback.engaged, L"FallbackCatalog::DitherNeed must release when live pass succeeds");
				Assert::IsNotNull(finish.DitherNeedCurrent(), L"BlockPass::Current() must be non-null after live pass");
				Assert::IsTrue(finish.DitherNeedVramBytes() > 0, L"DitherNeedVramBytes must report allocated ping-pong + LUT textures");
				Assert::AreEqual(static_cast<uint64_t>(finish.DitherNeedVramBytes()), vramHeldFor(VpSkeleton::kUserDitherNeed),
					L"VramUsers must declare exact kUserDitherNeed VRAM bytes");
				Assert::AreEqual(static_cast<uint64_t>(1), finish.DitherNeedCounters().framesOn);
			}

			// Verify HookGuard::Apply + NextVectorGuard::AttachRelease path with a real parsed sigma-delta hook
			// (expanded via CustomHookChain::Chain + TemplateValues so {{output_width*}}/{{output_height*}} resolve cleanly).
			{
				CustomHookChain::Chain sdChain({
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
					[](const pl_hook*& hook) { pl_mpv_user_shader_destroy(&hook); } });
				ConfiguredShaderRule sdRule;
				sdRule.name = "sigma_delta";
				sdRule.filename = "Temporal sigma-delta.glsl";
				sdChain.Configure({ sdRule });
				CustomHookChain::TemplateValues sdValues;
				sdValues.outputWidth = static_cast<int>(kW);
				sdValues.outputHeight = static_cast<int>(kH);
				sdValues.sourceWidth = static_cast<int>(kW);
				sdValues.sourceHeight = static_cast<int>(kH);
				sdChain.Ensure(sdValues);
				std::vector<const pl_hook*> hookArr;
				sdChain.Collect(false, hookArr);
				Assert::AreEqual(size_t{ 1 }, hookArr.size(), L"Temporal sigma-delta.glsl failed to parse via CustomHookChain");
				bool releaseAttached = false;
				SigmaDeltaVectors::NextVectorGuard nextVecGuard;
				const DitherNeedSeam::Outcome boundOut = finish.RunDitherNeedGpu(makeReq(liveSeq, true), hookArr.data(), hookArr.size(),
					[&](std::function<void()> fn)
					{
						releaseAttached = true;
						nextVecGuard.AttachRelease(std::move(fn));
					});
				if (!DwHaveSetTexture())
				{
					// Standard 7.360: MUST visibly decline with kNoSetTexture (never silent!).
					Assert::IsTrue(boundOut.result == DitherNeed::Result::Unavailable && !boundOut.extraAllowed);
					Assert::IsTrue((boundOut.missing & DitherNeed::kNoSetTexture) != 0);
					Assert::IsTrue(boundOut.fallback.engaged && boundOut.fallback.reason.find("set_texture") != std::string::npos);
					Assert::IsFalse(releaseAttached, L"must not attach release when Apply declined");
				}
				else
				{
					Assert::IsTrue(boundOut.result == DitherNeed::Result::On && boundOut.extraAllowed);
					Assert::IsTrue(releaseAttached, L"NextVectorGuard::AttachRelease must receive HookGuard unbind callback");
					nextVecGuard.Release();
				}
			}

			// Complete frame & verify ReleaseGpu withdraws VRAM + external demand cleanly BEFORE pl_gpu teardown (Rule 2).
			{
				RE::FrameContext aft;
				aft.host = host; aft.phase = RE::FramePhase::AfterRender; aft.seq = static_cast<int64_t>(liveSeq);
				sk.OnFrame(aft);
			}
			finish.ReleaseGpu(gpu);
			Assert::AreEqual(size_t{ 0 }, finish.DitherNeedVramBytes(), L"ReleaseGpu must free all VRAM");
			Assert::IsFalse(finish.DitherNeedDemandActive(), L"ReleaseGpu must withdraw raising external demand");
			Assert::AreEqual(uint64_t{ 0 }, vramHeldFor(VpSkeleton::kUserDitherNeed), L"ReleaseGpu must withdraw kUserDitherNeed from VramUsers");
			sendLife(RE::Lifecycle::GpuReleased, 0, nullptr);
		}

		// W23-4p adversarial WARP test: dither_need=off & Original pathway zero-work identity, BlockPass::VramBytes()
		// persistence after Invalidate() until Release(gpu) (GEM-030), live NLS guard decline & recovery (GEM-224),
		// and degenerate crop fail-closed rejection on OutputFinishSegment::RunDitherNeedGpu.
		BEGIN_TEST_METHOD_ATTRIBUTE(LiveOutputFinishOffOriginalNlsAndBlockPassVramAfterInvalidate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LiveOutputFinishOffOriginalNlsAndBlockPassVramAfterInvalidate)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch);

			DnFixture fx;
			fx.Make(0);
			DwFrameTex ft;
			ft.Make(gpu, fx);
			const LightLevel::Lut lut = DnFixture::GoldenLut();
			const std::vector<float> lt = LightLevel::PackTexels(lut), ot = LightLevel::PackOutputTexels(lut);
			pl_tex lutTex = DwRgba32f(gpu, LightLevel::kLutSize, 1, lt.data());
			pl_tex lutOutTex = DwRgba32f(gpu, LightLevel::kLutSize, 1, ot.data());

			// 1. GEM-030: BlockPass::VramBytes() MUST remain > 0 after Invalidate() while textures stay allocated,
			//    and drop to 0 ONLY after Release(gpu).
			{
				DitherNeed::Gpu::BlockPass pass;
				Assert::AreEqual(size_t{ 0 }, pass.VramBytes(), L"fresh BlockPass holds 0 VRAM");
				DitherNeed::FrameArgs fa = DnArgs(fx.grid, 1.0 / 60.0, false, "vram-fp");
				fa.needed = true;
				const DitherNeed::Gpu::Args a = DwArgs(ft, fx, lutTex, lutOutTex, fa);
				const DitherNeed::Gpu::BlockPass::StepResult st = pass.Step(gpu, dispatch, a, fa, false);
				DwCheck(st.ran && pass.Current() != nullptr, "initial BlockPass::Step must succeed: " + pass.LastError());
				const size_t expectedBytes = static_cast<size_t>(2) * fx.grid.Count() * 16u;
				Assert::AreEqual(expectedBytes, pass.VramBytes(), L"ping-pong rgba32f VRAM bytes after Step");
				pass.Invalidate();
				Assert::IsNull(pass.Current(), L"Invalidate must clear Current()");
				Assert::AreEqual(expectedBytes, pass.VramBytes(),
					L"GEM-030: VramBytes() must still report allocated ping-pong textures after Invalidate()");
				pass.Release(gpu);
				Assert::AreEqual(size_t{ 0 }, pass.VramBytes(), L"VramBytes() must drop to 0 only after Release(gpu)");
			}

			// 2. OutputFinishSegment: off & Original pathway zero-work identity (zero VRAM, zero demand, zero counters).
			OutputEncodingRepair::Hook repair;
			OcclusionMask::Hook mask;
			OutputSegments::OutputFinishSegment finish(repair, mask);

			auto makeOverrideReq = [&](bool requested, bool original, bool nlsActive)
			{
				OutputSegments::DitherNeedGpuRequest req;
				req.requested = requested;
				req.originalPathway = original;
				req.sigmaDeltaActive = true;
				req.domainSupported = true;
				req.nlsActive = nlsActive;
				req.overrideInputs = true;
				req.requireBind = false;
				req.colorBits = 8;
				req.gpu = gpu;
				req.dtSeconds = 1.0 / 24.0;
				req.aBase = 0.15;
				req.sourceCrop = { 0.0f, 0.0f, static_cast<float>(fx.grid.w), static_cast<float>(fx.grid.h) };
				req.targetCrop = { 0.0f, 0.0f, static_cast<float>(fx.grid.w), static_cast<float>(fx.grid.h) };
				req.lightSettings = LightLevel::Read([](const std::string&, std::string&) { return false; });
				req.lightContext.kind = LightLevel::Context::HdrToSdr;
				req.lightContext.sourcePeakNits = 1000.0;
				req.overrideGsBlocks = ft.gs;
				for (size_t i = 0; i < RegionEvidence::kPrecursorTextures; ++i)
					req.overridePrecursors[i] = ft.pre[i];
				req.overrideGrid = fx.grid;
				return req;
			};

			// dither_need=off: zero pass, zero VRAM, zero demand, zero counters.
			{
				const DitherNeedSeam::Outcome off = finish.RunDitherNeedGpu(makeOverrideReq(false, false, false), nullptr, 0);
				Assert::IsTrue(off.result == DitherNeed::Result::Off && !off.active && !off.extraAllowed && !off.fallback.engaged);
				Assert::IsTrue(off.status.empty());
				Assert::IsNull(finish.DitherNeedCurrent());
				Assert::AreEqual(size_t{ 0 }, finish.DitherNeedVramBytes(), L"off must allocate 0 VRAM");
				Assert::IsFalse(finish.DitherNeedDemandActive());
			}
			// Original pathway even with dither_need=auto requested: zero pass, zero VRAM, zero demand, zero counters.
			{
				const DitherNeedSeam::Outcome orig = finish.RunDitherNeedGpu(makeOverrideReq(true, true, false), nullptr, 0);
				Assert::IsTrue(orig.result == DitherNeed::Result::Off && !orig.active && !orig.extraAllowed && !orig.fallback.engaged);
				Assert::IsTrue(orig.status.empty());
				Assert::IsNull(finish.DitherNeedCurrent());
				Assert::AreEqual(size_t{ 0 }, finish.DitherNeedVramBytes(), L"Original pathway must allocate 0 VRAM");
				Assert::IsFalse(finish.DitherNeedDemandActive());
				const DitherNeedSeam::Counters& c = finish.DitherNeedCounters();
				Assert::AreEqual(uint64_t{ 0 }, c.framesOn + c.framesNotNeeded + c.framesUnavailable + c.framesStale + c.framesNlsDeclined + c.framesClassicalQuality,
					L"off and Original must increment zero counters");
			}

			// 3. Healthy -> NLS decline (W23-NEON-H3 VRAM release) -> recovery -> unsupported domain VRAM release -> recovery -> degenerate crop Invalidate().
			//    Uses a scoped live SkeletonModule + FakeHost + G6 Entrance fill (matching LiveEndToEndG6EntranceDrivesDitherNeedGpuBlockPassAndRelease)
			//    so overrideInputs=false exercises real EnsureDemand / ClearDemand transitions alongside GPU VRAM lifecycle.
			{
				namespace RE = RendererExtension;
				namespace Tap = VpFrameAnalysis::SourceFrameTap;
				using Vpv::Skeleton::SkeletonModule;
				using Vpv::Resync::ResyncExtension;

				struct TempCfg
				{
					std::string path;
					explicit TempCfg(const std::string& text)
					{
						static std::atomic<int> counter{ 0 };
						char dir[MAX_PATH] = {};
						GetTempPathA(MAX_PATH, dir);
						path = std::string(dir) + "vp-dn-nls-test-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(counter++) + ".cfg";
						std::ofstream out(path, std::ios::binary | std::ios::trunc);
						out << text;
					}
					~TempCfg() { std::remove(path.c_str()); }
					Vpv::Skeleton::ConfigLoader Loader() const
					{
						const std::string p = path;
						return [p](ConfigFile& c) { return c.Load(p, ConfigFile::ReadPolicy::Fresh); };
					}
				};
				struct FakeHost
				{
					VpResync::Shadow resync;
					VpResync::Drive resyncDrive;
					Vpv::Resync::HostBinding binding{ this, resync, resyncDrive };
				};
				struct HubQueryScope
				{
					static SkeletonModule*& Target() { static SkeletonModule* s = nullptr; return s; }
					static void* Dispatch(const char* iid) { return Target() ? Target()->Query(iid) : nullptr; }
					Vpv::Hub::QueryFn prev;
					explicit HubQueryScope(SkeletonModule* sk)
					{
						Target() = sk;
						prev = Vpv::Hub::QuerySlot().exchange(&Dispatch, std::memory_order_acq_rel);
					}
					~HubQueryScope()
					{
						Vpv::Hub::QuerySlot().store(prev, std::memory_order_release);
						Target() = nullptr;
					}
				};

				TempCfg cfg("[vpv.skeleton]\nanalysis_lane=off\n");
				std::atomic<uint64_t> clockUs{ 1000 };
				SkeletonModule sk(cfg.Loader(), [&]() { return clockUs.fetch_add(100) + 100; });
				sk.SetWorkerThreadsForTesting(false);
				ResyncExtension resync;
				FakeHost hostObj;
				const void* host = &hostObj;
				HubQueryScope hubScope(&sk);

				VpSkeleton::CardProfile card;
				card.vramBudgetBytes = 1ull << 30;
				card.systemRamFreeBytes = 1ull << 30;
				card.uploadGBps = 10.0;
				card.computeScale = 1.0;
				sk.SetCardForTesting(card);

				auto sendLife = [&](RE::Lifecycle kind, int code = 0, pl_gpu g = nullptr)
				{
					RE::LifecycleFacts f;
					f.host = host; f.kind = kind; f.code = code; f.gpu = g;
					sk.OnLifecycle(f);
				};
				{
					RE::LifecycleFacts rf;
					rf.host = host; rf.kind = RE::Lifecycle::SettingsApplied; rf.subject = "on";
					resync.OnLifecycle(rf);
				}
				sendLife(RE::Lifecycle::GpuCreated, 0, gpu);
				sendLife(RE::Lifecycle::SettingsApplied, 0, gpu);

				constexpr uint32_t kW = 64, kH = 48;
				std::vector<uint16_t> luma(kW * kH);
				for (uint32_t y = 0; y < kH; ++y)
					for (uint32_t x = 0; x < kW; ++x)
						luma[y * kW + x] = static_cast<uint16_t>(120u + (x * 160u) / kW);
				auto deliverLuma = [&](uint64_t seq)
				{
					VpSkeleton::SourceFrameView v;
					v.seq = seq; v.luma = luma.data(); v.width = kW; v.height = kH; v.strideSamples = kW; v.msbShift = 6;
					Tap::Deliver(host, v);
				};
				auto ingress = [&](int64_t seq)
				{
					RE::IngressContext c;
					c.host = host; c.seq = seq; c.queueGeneration = 1; c.stateKey = 0x2000; c.formatKey = 7;
					c.frameCounter = seq; c.timestamp = seq * 1000; c.ticksPerSecond = 24000; c.measuredRateHz = 24.0;
					resync.OnIngress(c);
				};
				auto makeLiveReq = [&](bool requested, bool original, bool nlsActive, uint64_t seq)
				{
					OutputSegments::DitherNeedGpuRequest req;
					req.requested = requested;
					req.originalPathway = original;
					req.sigmaDeltaActive = true;
					req.domainSupported = true;
					req.nlsActive = nlsActive;
					req.overrideInputs = false;
					req.requireBind = false;
					req.colorBits = 8;
					req.gpu = gpu;
					req.host = host;
					req.sourceSequence = seq;
					req.dtSeconds = 1.0 / 24.0;
					req.aBase = 0.15;
					req.sourceCrop = { 0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH) };
					req.targetCrop = { 0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH) };
					req.lightSettings = LightLevel::Read([](const std::string&, std::string&) { return false; });
					req.lightContext.kind = LightLevel::Context::HdrToSdr;
					req.lightContext.sourcePeakNits = 1000.0;
					return req;
				};

				uint64_t liveSeq = 0;
				struct ScopedLiveCleanup
				{
					SkeletonModule& sk;
					OutputSegments::OutputFinishSegment& finish;
					const void* host;
					pl_gpu gpu;
					uint64_t& liveSeq;
					~ScopedLiveCleanup()
					{
						if (liveSeq > 0)
						{
							RE::FrameContext aft;
							aft.host = host; aft.phase = RE::FramePhase::AfterRender; aft.seq = static_cast<int64_t>(liveSeq);
							sk.OnFrame(aft);
						}
						finish.ReleaseGpu(gpu);
						RE::LifecycleFacts rel;
						rel.host = host; rel.kind = RE::Lifecycle::GpuReleased; rel.code = 0; rel.gpu = nullptr;
						sk.OnLifecycle(rel);
					}
				} liveCleanup{ sk, finish, host, gpu, liveSeq };

				// Prime external demand so G6 Entrance populates live P10/P11 GPU products on the raised lane:
				(void)finish.RunDitherNeedGpu(makeLiveReq(true, false, false, 1), nullptr, 0);
				Assert::IsTrue(finish.DitherNeedDemandActive());
				for (int64_t s = 1; s <= 3; ++s)
				{
					clockUs.fetch_add(40000);
					ingress(s);
					if (s == 1) deliverLuma(1);
					deliverLuma(static_cast<uint64_t>(s) + 1);
					RE::FrameContext beg;
					beg.host = host; beg.phase = RE::FramePhase::Begin; beg.seq = s; beg.captureRateHz = 24.0;
					resync.OnFrame(beg);
					sk.OnFrame(beg);
					if (VpSkeleton::AnalysisLane* lane = sk.LaneOf(host))
					{
						int steps = 0;
						while (lane->StepWorker(VpSkeleton::Backend::Cpu, 0) && ++steps < 10000) {}
					}
					RE::FrameContext ent;
					ent.host = host; ent.phase = RE::FramePhase::Entrance; ent.seq = s; ent.captureRateHz = 24.0;
					sk.OnFrame(ent);
					const Vpv::Skeleton::DitherNeedGpuInputs gi = sk.ReadDitherNeedGpuInputs(host, static_cast<uint64_t>(s));
					if (gi.haveGrain && gi.haveEvidence)
					{
						liveSeq = static_cast<uint64_t>(s);
						break;
					}
					RE::FrameContext aft;
					aft.host = host; aft.phase = RE::FramePhase::AfterRender; aft.seq = s;
					sk.OnFrame(aft);
				}
				Assert::IsTrue(liveSeq > 0, L"G6 Entrance must populate live P10/P11 GPU products");

				const DitherNeedSeam::Outcome on = finish.RunDitherNeedGpu(makeLiveReq(true, false, false, liveSeq), nullptr, 0);
				Assert::IsTrue(on.result == DitherNeed::Result::On && on.extraAllowed && !on.fallback.engaged);
				Assert::IsNotNull(finish.DitherNeedCurrent());
				const size_t vramWhileOn = finish.DitherNeedVramBytes();
				Assert::IsTrue(vramWhileOn > 0);
				Assert::IsTrue(finish.DitherNeedDemandActive());

				const DitherNeedSeam::Outcome nls = finish.RunDitherNeedGpu(makeLiveReq(true, false, true, liveSeq), nullptr, 0);
				Assert::IsTrue(nls.result == DitherNeed::Result::Unavailable && !nls.extraAllowed);
				Assert::AreEqual(static_cast<unsigned>(DitherNeed::kNonLinearStretch), nls.missing);
				Assert::IsTrue(nls.fallback.engaged && nls.fallback.reason.find("non-linear stretch active") != std::string::npos);
				Assert::IsNull(finish.DitherNeedCurrent(), L"NLS decline must release BlockPass");
				Assert::AreEqual(uint64_t{ 1 }, finish.DitherNeedCounters().framesNlsDeclined);
				Assert::AreEqual(size_t{ 0 }, finish.DitherNeedVramBytes(),
					L"W23-NEON-H3 (3ad95bc94): NLS decline must release GPU VRAM and SyncVram(0)");
				Assert::IsFalse(finish.DitherNeedDemandActive(), L"W23-NEON-H3: NLS decline must clear demand");

				const DitherNeedSeam::Outcome rec = finish.RunDitherNeedGpu(makeLiveReq(true, false, false, liveSeq), nullptr, 0);
				Assert::IsTrue(rec.result == DitherNeed::Result::On && rec.extraAllowed && rec.decision.reset && !rec.fallback.engaged);
				Assert::IsNotNull(finish.DitherNeedCurrent());
				Assert::AreEqual(vramWhileOn, finish.DitherNeedVramBytes(),
					L"recovery after NLS must re-allocate exact DitherNeed GPU VRAM");
				Assert::IsTrue(finish.DitherNeedDemandActive());

				// W23-NEON-H3 sibling branch: !req.domainSupported must also release GPU VRAM & clear demand, then recover.
				// Note: W23-REG-M2 skips lutCache.Get() and releases LUT textures before Evaluate(), so missing is exact kUnsupportedDomain | kNoLut.
				OutputSegments::DitherNeedGpuRequest badDomain = makeLiveReq(true, false, false, liveSeq);
				badDomain.domainSupported = false;
				const DitherNeedSeam::Outcome domOut = finish.RunDitherNeedGpu(badDomain, nullptr, 0);
				Assert::IsTrue(domOut.result == DitherNeed::Result::Unavailable && !domOut.extraAllowed);
				Assert::AreEqual(static_cast<unsigned>(DitherNeed::kUnsupportedDomain | DitherNeed::kNoLut), domOut.missing);
				Assert::IsTrue(domOut.fallback.engaged);
				Assert::IsNull(finish.DitherNeedCurrent());
				Assert::AreEqual(size_t{ 0 }, finish.DitherNeedVramBytes(),
					L"W23-NEON-H3: !domainSupported must release GPU VRAM and SyncVram(0)");
				Assert::IsFalse(finish.DitherNeedDemandActive(), L"W23-NEON-H3: !domainSupported must clear demand");

				const DitherNeedSeam::Outcome recAfterDom = finish.RunDitherNeedGpu(makeLiveReq(true, false, false, liveSeq), nullptr, 0);
				Assert::IsTrue(recAfterDom.result == DitherNeed::Result::On && recAfterDom.extraAllowed && recAfterDom.decision.reset && !recAfterDom.fallback.engaged);
				Assert::AreEqual(vramWhileOn, finish.DitherNeedVramBytes());
				Assert::IsTrue(finish.DitherNeedDemandActive());

				// Degenerate target crop -> fail closed visibly (kPassFailed -> BlockPass::Invalidate() retains allocated VRAM until ReleaseGpu).
				OutputSegments::DitherNeedGpuRequest badCrop = makeLiveReq(true, false, false, liveSeq);
				badCrop.discontinuity = true;   // force primary evaluation path rather than secondary-draw reuse
				badCrop.targetCrop = { 10.0f, 10.0f, 10.0f, 100.0f };   // dstW == 0
				const DitherNeedSeam::Outcome badOut = finish.RunDitherNeedGpu(badCrop, nullptr, 0);
				Assert::IsTrue(badOut.result == DitherNeed::Result::Unavailable && !badOut.extraAllowed);
				Assert::IsTrue((badOut.missing & DitherNeed::kPassFailed) != 0);
				Assert::IsTrue(badOut.fallback.engaged);
				Assert::IsNull(finish.DitherNeedCurrent());
				Assert::AreEqual(vramWhileOn, finish.DitherNeedVramBytes(),
					L"GEM-030: kPassFailed Invalidate() retains allocated ping-pong VRAM until ReleaseGpu");
			}

			finish.ReleaseGpu(gpu);
			Assert::AreEqual(size_t{ 0 }, finish.DitherNeedVramBytes(), L"ReleaseGpu frees all VRAM");
			ft.Destroy(gpu);
			pl_tex_destroy(gpu, &lutTex);
			pl_tex_destroy(gpu, &lutOutTex);
			pl_dispatch_destroy(&dispatch);
		}

		// GEM-030 adversarial WARP test: BlockPass::Step MUST reject fa.grid.B != a.blockPx with
		// DitherNeed::kGrainGridMismatch (Result::Unavailable) even when all texture dimensions and gw/gh match,
		// and BlockPass::VramBytes() MUST remain > 0 after Invalidate() until Release(gpu) frees the ping-pong textures.
		BEGIN_TEST_METHOD_ATTRIBUTE(DitherNeedWarpBlockPassRejectsBlockSizeMismatchAndKeepsVramAcrossInvalidate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DitherNeedWarpBlockPassRejectsBlockSizeMismatchAndKeepsVramAcrossInvalidate)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch);

			DnFixture fx;
			fx.Make(0);
			DwFrameTex ft;
			ft.Make(gpu, fx);
			const LightLevel::Lut lut = DnFixture::GoldenLut();
			const std::vector<float> lt = LightLevel::PackTexels(lut), ot = LightLevel::PackOutputTexels(lut);
			pl_tex lutTex = DwRgba32f(gpu, LightLevel::kLutSize, 1, lt.data());
			pl_tex lutOutTex = DwRgba32f(gpu, LightLevel::kLutSize, 1, ot.data());

			DitherNeed::Gpu::BlockPass pass;
			Assert::AreEqual(size_t{ 0 }, pass.VramBytes(), L"fresh BlockPass holds 0 VRAM");

			// Positive control: exact same healthy inputs with matching fa.grid.B == a.blockPx succeed and allocate ping-pong state.
			DitherNeed::FrameArgs fa = DnArgs(fx.grid, 1.0 / 60.0, false, "gem030-fp");
			fa.needed = true;
			const DitherNeed::Gpu::Args good = DwArgs(ft, fx, lutTex, lutOutTex, fa);
			const DitherNeed::Gpu::BlockPass::StepResult ok = pass.Step(gpu, dispatch, good, fa, false);
			DwCheck(ok.ran && ok.decision.result == DitherNeed::Result::On && ok.missing == 0u && pass.Current() != nullptr,
				"matching fa.grid / Args must run: " + pass.LastError());
			const size_t expectedBytes = static_cast<size_t>(2) * fx.grid.Count() * 16u;
			Assert::IsTrue(pass.VramBytes() > 0 && pass.VramBytes() == expectedBytes,
				L"BlockPass::VramBytes() must report both allocated rgba32f ping-pong textures");

			// GEM-030 part 1: mismatch ONLY fa.grid.B != a.blockPx on the exact same healthy textures & gw/gh.
			// Same-input negative control (Rule 3): Validate(good) == 0 and gw/gh match, proving a pre-fix check
			// omitting fa.grid.B != a.blockPx would wrongly accept this mismatched block size and execute the pass.
			DitherNeed::FrameArgs badB = fa;
			badB.grid.B = good.blockPx * 2;
			Assert::AreEqual(0u, DitherNeed::Gpu::BlockPass::Validate(good),
				L"Negative control: texture dimensions are valid so only fa.grid.B != a.blockPx differs");
			Assert::IsTrue(badB.grid.gw == good.gridW && badB.grid.gh == good.gridH && badB.grid.B != good.blockPx,
				L"Negative control: gw/gh agree while block size B disagrees");

			const DitherNeed::Gpu::BlockPass::StepResult bad = pass.Step(gpu, dispatch, good, badB, false);
			Assert::IsFalse(bad.ran, L"GEM-030: fa.grid.B != a.blockPx must not run the pass");
			Assert::IsTrue(bad.decision.result == DitherNeed::Result::Unavailable && bad.decision.off,
				L"GEM-030: fa.grid.B != a.blockPx must yield Result::Unavailable");
			Assert::AreEqual(static_cast<unsigned>(DitherNeed::kGrainGridMismatch), bad.missing,
				L"GEM-030: fa.grid.B != a.blockPx must set DitherNeed::kGrainGridMismatch");
			Assert::IsTrue(bad.decision.status.find(DitherNeed::MissingText(DitherNeed::kGrainGridMismatch)) != std::string::npos,
				L"GEM-030: status must name the grain grid mismatch");
			Assert::IsNull(pass.Current(), L"GEM-030: rejected Step must invalidate Current()");
			Assert::IsTrue(pass.VramBytes() > 0 && pass.VramBytes() == expectedBytes,
				L"GEM-030: VramBytes() must remain > 0 while ping-pong textures remain allocated after rejected Step");

			// Also rejected as Unavailable (not NotNeeded) when needed == false and Args.blockPx differs in the other direction.
			DitherNeed::FrameArgs notNeededFa = fa;
			notNeededFa.needed = false;
			DitherNeed::Gpu::Args badArgsBlock = good;
			badArgsBlock.blockPx = fa.grid.B * 2;
			const DitherNeed::Gpu::BlockPass::StepResult badNotNeeded = pass.Step(gpu, dispatch, badArgsBlock, notNeededFa, false);
			Assert::IsFalse(badNotNeeded.ran);
			Assert::IsTrue(badNotNeeded.decision.result == DitherNeed::Result::Unavailable,
				L"GEM-030: block size mismatch must stay Unavailable even when needed == false");
			Assert::AreEqual(static_cast<unsigned>(DitherNeed::kGrainGridMismatch), badNotNeeded.missing);

			// Recover on the next healthy frame (resets temporal state), then verify explicit Invalidate() vs Release(gpu).
			const DitherNeed::Gpu::BlockPass::StepResult rec = pass.Step(gpu, dispatch, good, fa, false);
			DwCheck(rec.ran && rec.decision.result == DitherNeed::Result::On && rec.decision.reset && pass.Current() != nullptr,
				"recovery after GEM-030 mismatch must succeed with reset: " + pass.LastError());
			Assert::AreEqual(expectedBytes, pass.VramBytes());

			// GEM-030 part 2: explicit Invalidate() clears Current() (m_valid == false) while textures remain live in VRAM.
			pass.Invalidate();
			Assert::IsNull(pass.Current(), L"Invalidate() must hide Current()");
			Assert::IsTrue(pass.VramBytes() > 0, L"GEM-030: VramBytes() must remain > 0 after Invalidate()");
			Assert::AreEqual(expectedBytes, pass.VramBytes(),
				L"GEM-030: VramBytes() must report exact allocated ping-pong bytes after Invalidate()");

			// Release(gpu) destroys the textures and drops VramBytes() to 0.
			pass.Release(gpu);
			Assert::IsNull(pass.Current());
			Assert::AreEqual(size_t{ 0 }, pass.VramBytes(), L"GEM-030: VramBytes() must equal 0 after Release(gpu)");

			ft.Destroy(gpu);
			pl_tex_destroy(gpu, &lutTex);
			pl_tex_destroy(gpu, &lutOutTex);
			pl_dispatch_destroy(&dispatch);
		}

		// POD2-H2 regression test (WARP): OutputFinishSegment::RunDitherNeedGpu forwards req.sourceBits into
		// DitherNeedSeam::Feed so 10->8 (floor 0.75) and 12->8 (floor 15/16) engage live even for a clean
		// quality=1.0 source, while same-depth 8->8 and unspecified 0->8 (negative controls) stay NotNeeded.
		BEGIN_TEST_METHOD_ATTRIBUTE(DitherNeedLiveSourceBitsFloorEngagesFor10And12To8Bit)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DitherNeedLiveSourceBitsFloorEngagesFor10And12To8Bit)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();

			DnFixture fx;
			fx.Make(0);
			DwFrameTex ft;
			ft.Make(gpu, fx);

			OutputEncodingRepair::Hook repair;
			OcclusionMask::Hook mask;
			OutputSegments::OutputFinishSegment finish(repair, mask);

			SourceIdentity::QualityView cleanQuality;
			cleanQuality.quality = 1.0;   // DitherNeed(1.0) == 0.0 -> only bit-depth floor can engage dither_need
			cleanQuality.tier = 4;
			cleanQuality.fallback = FallbackCatalog::Released("source quality");

			auto runWithSourceBits = [&](int sourceBits)
			{
				OutputSegments::DitherNeedGpuRequest req;
				req.requested = true;
				req.originalPathway = false;
				req.sigmaDeltaActive = true;
				req.domainSupported = true;
				req.nlsActive = false;
				req.overrideInputs = true;
				req.requireBind = false;
				req.colorBits = 8;
				req.sourceBits = sourceBits;
				req.gpu = gpu;
				req.dtSeconds = 1.0 / 24.0;
				req.aBase = 0.15;
				req.quality = &cleanQuality;
				req.sourceCrop = { 0.0f, 0.0f, static_cast<float>(fx.grid.w), static_cast<float>(fx.grid.h) };
				req.targetCrop = { 0.0f, 0.0f, static_cast<float>(fx.grid.w), static_cast<float>(fx.grid.h) };
				req.lightSettings = LightLevel::Read([](const std::string&, std::string&) { return false; });
				req.lightContext.kind = LightLevel::Context::HdrToSdr;
				req.lightContext.sourcePeakNits = 1000.0;
				req.overrideGsBlocks = ft.gs;
				for (size_t i = 0; i < RegionEvidence::kPrecursorTextures; ++i)
					req.overridePrecursors[i] = ft.pre[i];
				req.overrideGrid = fx.grid;
				return finish.RunDitherNeedGpu(req, nullptr, 0);
			};

			// Negative controls (exact same clean source): 8->8 and unspecified 0->8 stay NotNeeded (floor 0.0).
			const DitherNeedSeam::Outcome neg0 = runWithSourceBits(0);
			Assert::IsTrue(neg0.result == DitherNeed::Result::NotNeeded && !neg0.extraAllowed,
				L"negative control: unspecified sourceBits=0 on clean source must stay NotNeeded");
			Assert::IsTrue(std::fabs(neg0.qualityNeed) < 1e-6, L"negative control: sourceBits=0 qualityNeed must be 0");

			const DitherNeedSeam::Outcome neg8 = runWithSourceBits(8);
			Assert::IsTrue(neg8.result == DitherNeed::Result::NotNeeded && !neg8.extraAllowed,
				L"negative control: 8->8 on clean source must stay NotNeeded");
			Assert::IsTrue(std::fabs(neg8.qualityNeed) < 1e-6, L"negative control: 8->8 qualityNeed must be 0");

			// 10->8 bit-depth quantization floor: 1 - 2^(8-10) = 0.75 -> On + live BlockPass product.
			const DitherNeedSeam::Outcome out10 = runWithSourceBits(10);
			Assert::IsTrue(out10.result == DitherNeed::Result::On && out10.extraAllowed && !out10.fallback.engaged,
				L"POD2-H2: 10->8 sourceBits must engage dither_need live even for clean quality=1.0 source");
			Assert::IsTrue(std::fabs(out10.qualityNeed - 0.75) < 1e-6,
				L"POD2-H2: 10->8 bit-depth floor must equal 0.75");
			Assert::IsNotNull(finish.DitherNeedCurrent(), L"10->8 live run must produce GPU dither_need texture");

			// 12->8 bit-depth quantization floor: 1 - 2^(8-12) = 15/16 = 0.9375 -> On + higher aNeed than 10->8.
			const DitherNeedSeam::Outcome out12 = runWithSourceBits(12);
			Assert::IsTrue(out12.result == DitherNeed::Result::On && out12.extraAllowed && !out12.fallback.engaged,
				L"POD2-H2: 12->8 sourceBits must engage dither_need live even for clean quality=1.0 source");
			Assert::IsTrue(std::fabs(out12.qualityNeed - (15.0 / 16.0)) < 1e-6,
				L"POD2-H2: 12->8 bit-depth floor must equal 15/16 = 0.9375");
			Assert::IsTrue(out12.params.aNeed > out10.params.aNeed,
				L"POD2-H2: 12->8 amplitude must exceed 10->8 amplitude");

			// M4 (3ad95bc94): Secondary-draw reuse on the same sourceSequence:
			// (a) healthy secondary draw reuses cached outcome without incrementing framesOn a second time;
			// (b) secondary draw failing PlacementFromCrops calls RecordGpuFailure(..., undoCountedOn=false) so
			//     framesUnavailable increments WITHOUT decrementing the primary draw's framesOn;
			// (c) changing req.sourceBits (8 -> 10 -> 12) on the SAME sourceSequence invalidates secondary-draw reuse
			//     and re-evaluates DitherNeed immediately instead of returning a stale cached outcome.
			{
				auto makeSeqReq = [&](uint64_t seq, int sourceBits, pl_rect2df dstCrop)
				{
					OutputSegments::DitherNeedGpuRequest req;
					req.requested = true;
					req.originalPathway = false;
					req.sigmaDeltaActive = true;
					req.domainSupported = true;
					req.nlsActive = false;
					req.overrideInputs = true;
					req.requireBind = false;
					req.colorBits = 8;
					req.sourceBits = sourceBits;
					req.sourceSequence = seq;
					req.gpu = gpu;
					req.dtSeconds = 1.0 / 24.0;
					req.aBase = 0.15;
					req.quality = &cleanQuality;
					req.sourceCrop = { 0.0f, 0.0f, static_cast<float>(fx.grid.w), static_cast<float>(fx.grid.h) };
					req.targetCrop = dstCrop;
					req.lightSettings = LightLevel::Read([](const std::string&, std::string&) { return false; });
					req.lightContext.kind = LightLevel::Context::HdrToSdr;
					req.lightContext.sourcePeakNits = 1000.0;
					req.overrideGsBlocks = ft.gs;
					for (size_t i = 0; i < RegionEvidence::kPrecursorTextures; ++i)
						req.overridePrecursors[i] = ft.pre[i];
					req.overrideGrid = fx.grid;
					return req;
				};
				const pl_rect2df fullCrop{ 0.0f, 0.0f, static_cast<float>(fx.grid.w), static_cast<float>(fx.grid.h) };
				const pl_rect2df zeroW{ 5.0f, 0.0f, 5.0f, static_cast<float>(fx.grid.h) };

				const uint64_t onBefore = finish.DitherNeedCounters().framesOn;
				const uint64_t unavailBefore = finish.DitherNeedCounters().framesUnavailable;

				// Primary draw on sequence 77 with sourceBits=10 -> increments framesOn by 1.
				const DitherNeedSeam::Outcome p1 = finish.RunDitherNeedGpu(makeSeqReq(77, 10, fullCrop), nullptr, 0);
				Assert::IsTrue(p1.result == DitherNeed::Result::On && p1.extraAllowed);
				Assert::AreEqual(onBefore + 1, finish.DitherNeedCounters().framesOn);

				// Secondary draw on sequence 77 with identical sourceBits=10 & valid crop -> reuses without ++framesOn.
				const DitherNeedSeam::Outcome s1 = finish.RunDitherNeedGpu(makeSeqReq(77, 10, fullCrop), nullptr, 0);
				Assert::IsTrue(s1.result == DitherNeed::Result::On && s1.extraAllowed);
				Assert::AreEqual(onBefore + 1, finish.DitherNeedCounters().framesOn,
					L"secondary draw reuse must not double-count framesOn");

				// Secondary draw on sequence 77 with degenerate targetCrop -> fails closed WITHOUT rolling back primary framesOn!
				const DitherNeedSeam::Outcome sBad = finish.RunDitherNeedGpu(makeSeqReq(77, 10, zeroW), nullptr, 0);
				Assert::IsTrue(sBad.result == DitherNeed::Result::Unavailable && !sBad.extraAllowed);
				Assert::IsTrue((sBad.missing & DitherNeed::kPassFailed) != 0);
				Assert::AreEqual(onBefore + 1, finish.DitherNeedCounters().framesOn,
					L"M4 (3ad95bc94): secondary-draw failure must NOT decrement primary draw's framesOn");
				Assert::AreEqual(unavailBefore + 1, finish.DitherNeedCounters().framesUnavailable);

				// Changing sourceBits on the SAME sequence (88: 10 -> 12 -> 8) must bypass reuse and re-evaluate immediately:
				const DitherNeedSeam::Outcome seq88_10 = finish.RunDitherNeedGpu(makeSeqReq(88, 10, fullCrop), nullptr, 0);
				Assert::IsTrue(seq88_10.result == DitherNeed::Result::On && std::fabs(seq88_10.qualityNeed - 0.75) < 1e-6);
				const DitherNeedSeam::Outcome seq88_12 = finish.RunDitherNeedGpu(makeSeqReq(88, 12, fullCrop), nullptr, 0);
				Assert::IsTrue(seq88_12.result == DitherNeed::Result::On && std::fabs(seq88_12.qualityNeed - 0.9375) < 1e-6,
					L"M4 (3ad95bc94): changing sourceBits 10->12 on same sourceSequence must invalidate secondary-draw reuse");
				Assert::IsTrue(seq88_12.params.aNeed > seq88_10.params.aNeed);
				const DitherNeedSeam::Outcome seq88_8 = finish.RunDitherNeedGpu(makeSeqReq(88, 8, fullCrop), nullptr, 0);
				Assert::IsTrue(seq88_8.result == DitherNeed::Result::NotNeeded && !seq88_8.extraAllowed,
					L"M4 (3ad95bc94): changing sourceBits 12->8 on same sourceSequence must re-evaluate to NotNeeded");
			}

			finish.ReleaseGpu(gpu);
			ft.Destroy(gpu);
		}

		// W4-6.5 (T2#2) WARP GPU Red-Team verification: DitherNeed::Gpu::BlockPass P3/P7 motion advection on real
		// RegionEvidence precursors tracks a panning sky (< 5% lag vs > 40% lag on static GPU negative control),
		// resets newly revealed border blocks directly to `tgt`, keeps static fallback bit-exact to pre-W4 CPU MapF,
		// and exposes visible MotionAdvectedFrames / HomographyAdvectedFrames / StaticFallbackFrames counters.
		BEGIN_TEST_METHOD_ATTRIBUTE(DitherNeedWarpMotionAdvectionMatchesCpuMirrorAndBeatsStaticLag)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DitherNeedWarpMotionAdvectionMatchesCpuMirrorAndBeatsStaticLag)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch);

			const int W = 192, H = 96, B = 16;   // 12 x 6 blocks
			const RegionEvidence::Grid grid = RegionEvidence::MakeGrid(W, H, B);
			const size_t n = grid.Count();

			LightLevel::Lut lut;
			for (int i = 0; i < LightLevel::kLutSize; ++i)
			{
				lut.e[static_cast<size_t>(i)].V = 5.0;
				lut.e[static_cast<size_t>(i)].Sout = 1.0;
			}
			lut.fingerprint = "w4-gpu-advect";
			const std::vector<float> lt = LightLevel::PackTexels(lut), ot = LightLevel::PackOutputTexels(lut);
			pl_tex lutTex = DwRgba32f(gpu, LightLevel::kLutSize, 1, lt.data());
			pl_tex lutOutTex = DwRgba32f(gpu, LightLevel::kLutSize, 1, ot.data());

			// Build 4 real RegionEvidence frames: sky (flat 300 codes) panning +1 block/frame right into textured trees (300 +- 28 codes),
			// with a newly revealed textured tree entering at the left border bx = 0 on step 3.
			DnFixture frames[4];
			DwFrameTex frameTex[4];
			for (int step = 0; step < 4; ++step)
			{
				GrainSplit::Plane luma(W, H);
				const int skyRightPx = (4 + step) * B;
				for (int y = 0; y < H; ++y)
				{
					for (int x = 0; x < W; ++x)
					{
						const bool tree = (x >= skyRightPx) || (step == 3 && x < B);
						const float parity = ((x + y) & 1) != 0 ? 28.0f : -28.0f;
						luma.at(x, y) = tree ? (300.0f + parity) : 300.0f;
					}
				}
				RegionEvidence::Externals ex;
				frames[step].luma = luma;
				frames[step].grain = RegionEvidence::ComputeGrain(luma, ex.picture, B);
				RegionEvidence::FrameParams fp;
				fp.blockOverride = B;
				frames[step].pre = RegionEvidence::Compute(luma, &frames[step].grain.split, ex, fp);
				frames[step].grainView = RegionEvidence::GrainView(&frames[step].grain);
				frames[step].view = RegionEvidence::View(&frames[step].pre);
				frames[step].lut = lut;
				frames[step].grid = grid;
				frameTex[step].Make(gpu, frames[step]);
			}

			std::vector<float> p3Texels(n * 4, 0.0f), vx(n, 16.0f), vy(n, 0.0f), trust(n, 1.0f);
			for (size_t i = 0; i < n; ++i)
			{
				p3Texels[i * 4 + 0] = 16.0f;
				p3Texels[i * 4 + 2] = 1.0f;
			}
			pl_tex motionTex = DwRgba32f(gpu, grid.gw, grid.gh, p3Texels.data());

			DitherNeed::MotionAdvection cpuP3, cpuP7;
			cpuP3.fieldVx = vx.data(); cpuP3.fieldVy = vy.data(); cpuP3.fieldTrust = trust.data();
			cpuP3.fieldW = grid.gw; cpuP3.fieldH = grid.gh;
			cpuP7.hasHomography = true;
			cpuP7.homography[0] = 1.0f; cpuP7.homography[2] = 16.0f;
			cpuP7.homography[4] = 1.0f; cpuP7.homography[8] = 1.0f;

			DitherNeed::Gpu::BlockPass passStatic, passP3, passP7;
			passStatic.SetHostReadable(true);
			passP3.SetHostReadable(true);
			passP7.SetHostReadable(true);
			DitherNeed::MapF mirrorStatic, mirrorP3, mirrorP7;

			double worstStaticParity = 0.0, worstP3Parity = 0.0, worstP7Parity = 0.0;
			for (int step = 0; step < 4; ++step)
			{
				DitherNeed::FrameArgs fa = DnArgs(grid, 1.0 / 60.0, false, lut.fingerprint.c_str());
				fa.colorBits = 8;
				fa.needed = true;
				const std::vector<DitherNeed::BlockInT<float>> bf = DwBlocksF(frames[step]);
				Assert::IsTrue(mirrorStatic.Update(fa, bf, nullptr) == DitherNeed::Result::On);
				Assert::IsTrue(mirrorP3.Update(fa, bf, &cpuP3) == DitherNeed::Result::On);
				Assert::IsTrue(mirrorP7.Update(fa, bf, &cpuP7) == DitherNeed::Result::On);

				DitherNeed::Gpu::Args aStatic = DwArgs(frameTex[step], frames[step], lutTex, lutOutTex, fa);
				DitherNeed::Gpu::Args aP3 = aStatic;
				aP3.hasMotion = true;
				aP3.motionField = motionTex;
				DitherNeed::Gpu::Args aP7 = aStatic;
				aP7.hasHomography = true;
				for (int k = 0; k < 9; ++k) aP7.homography[k] = cpuP7.homography[k];

				DwCheck(passStatic.Step(gpu, dispatch, aStatic, fa, false).ran, passStatic.LastError());
				DwCheck(passP3.Step(gpu, dispatch, aP3, fa, false).ran, passP3.LastError());
				DwCheck(passP7.Step(gpu, dispatch, aP7, fa, false).ran, passP7.LastError());

				worstStaticParity = (std::max)(worstStaticParity, DwWorstDiff(gpu, passStatic.Current(), mirrorStatic.Extra()));
				worstP3Parity = (std::max)(worstP3Parity, DwWorstDiff(gpu, passP3.Current(), mirrorP3.Extra()));
				worstP7Parity = (std::max)(worstP7Parity, DwWorstDiff(gpu, passP7.Current(), mirrorP7.Extra()));
			}

			Assert::AreEqual(4ull, passStatic.StaticFallbackFrames());
			Assert::AreEqual(4ull, passP3.MotionAdvectedFrames());
			Assert::AreEqual(4ull, passP7.HomographyAdvectedFrames());
			Assert::IsTrue(passStatic.LastMotionMode().find("static") != std::string::npos);
			Assert::AreEqual(std::string("p3"), passP3.LastMotionMode());
			Assert::AreEqual(std::string("p7"), passP7.LastMotionMode());

			DwCheck(worstStaticParity <= 1e-6, "static BlockPass must stay float-identical to pre-W4 CPU MapF");
			DwCheck(worstP3Parity <= 1e-5, "P3 BlockPass must match CPU MapF within 1e-5");
			DwCheck(worstP7Parity <= 1e-5, "P7 BlockPass must match CPU MapF within 1e-5");

			const std::vector<float> gpuStatic = DwDownload(gpu, passStatic.Current());
			const std::vector<float> gpuP3 = DwDownload(gpu, passP3.Current());
			const std::vector<float> gpuP7 = DwDownload(gpu, passP7.Current());
			const size_t rowMid = 3u * static_cast<size_t>(grid.gw);
			const double steadySky = gpuP3[(rowMid + 2) * 4u];
			Assert::IsTrue(steadySky > 0.25, L"steady sky block must carry raised dither amplitude");

			// Leading sky edge bx = 5..6: static GPU lags > 40% (negative control), while P3 & P7 GPU track within < 5%:
			for (int bx = 5; bx <= 6; ++bx)
			{
				const double staticLag = (steadySky - gpuStatic[(rowMid + bx) * 4u]) / steadySky;
				const double p3Lag = std::fabs(steadySky - gpuP3[(rowMid + bx) * 4u]) / steadySky;
				const double p7Lag = std::fabs(steadySky - gpuP7[(rowMid + bx) * 4u]) / steadySky;
				Assert::IsTrue(staticLag > 0.40, L"GPU negative control: static BlockPass lags > 40% on panning sky");
				Assert::IsTrue(p3Lag < 0.05, L"GPU P3 BlockPass tracks panning sky within < 5%");
				Assert::IsTrue(p7Lag < 0.05, L"GPU P7 BlockPass tracks panning sky within < 5%");
			}
			// Revealed border tree at bx = 0 resets immediately to 0 on P3/P7, whereas static retains stale sky extra:
			Assert::IsTrue(gpuStatic[(rowMid + 0) * 4u] > 0.80 * steadySky, L"static negative control retains stale sky at bx=0");
			Assert::AreEqual(0.0, static_cast<double>(gpuP3[(rowMid + 0) * 4u]), 1e-5, L"GPU P3 border reveal resets to tgt");
			Assert::AreEqual(0.0, static_cast<double>(gpuP7[(rowMid + 0) * 4u]), 1e-5, L"GPU P7 border reveal resets to tgt");
			// Interior tree block bx = 9 stays 0 (zero spill):
			Assert::AreEqual(0.0, static_cast<double>(gpuP3[(rowMid + 9) * 4u]), 1e-5, L"zero spill onto textured trees");

			passStatic.Release(gpu);
			passP3.Release(gpu);
			passP7.Release(gpu);
			for (int step = 0; step < 4; ++step)
				frameTex[step].Destroy(gpu);
			pl_tex_destroy(gpu, &motionTex);
			pl_tex_destroy(gpu, &lutTex);
			pl_tex_destroy(gpu, &lutOutTex);
			pl_dispatch_destroy(&dispatch);
		}
	};

	// GEM-029 (G-T3): pure CPU check that SigmaDeltaDomain supports only 8/10-bit sample and colour depths (no 9-bit).
	TEST_CLASS(SigmaDeltaDomainGem029Tests)
	{
	public:
		TEST_METHOD(SigmaDeltaDomainRejectsNineBitAndAcceptsEightTen)
		{
			auto eval = [](int sampleDepth, int colorDepth)
			{
				pl_color_repr repr{};
				repr.sys = PL_COLOR_SYSTEM_RGB;
				repr.levels = PL_COLOR_LEVELS_FULL;
				repr.bits.sample_depth = sampleDepth;
				repr.bits.color_depth = colorDepth;
				return SigmaDeltaDomain::FromTarget(repr);
			};
			// Unsupported: 9-bit combinations and 12-bit sample depth
			const int bad[4][2] = { { 9, 8 }, { 8, 9 }, { 9, 9 }, { 12, 10 } };
			for (const auto& p : bad)
				Assert::IsFalse(eval(p[0], p[1]).supported, L"9-bit and 12-bit domains must be rejected");
			// Supported: 8/8, 10/8, 10/10
			const int good[3][2] = { { 8, 8 }, { 10, 8 }, { 10, 10 } };
			for (const auto& p : good)
				Assert::IsTrue(eval(p[0], p[1]).supported, L"8-bit and 10-bit domains (color <= sample) must be supported");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Audit04ClassicLocaleHookParamsAndPreClampLlround)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Audit04ClassicLocaleHookParamsAndPreClampLlround)
		{
			struct ScopedNumericLocale
			{
				int prevPerThread = -1;
				std::string savedC;
				std::locale savedCpp;
				bool commaActive = false;
				ScopedNumericLocale()
				{
					prevPerThread = _configthreadlocale(_ENABLE_PER_THREAD_LOCALE);
					const char* cur = std::setlocale(LC_NUMERIC, nullptr);
					savedC = cur ? cur : "C";
					savedCpp = std::locale();
					static const char* const kCommaLocales[] = {
						"de-DE", "fr-FR", "de_DE.UTF-8", "fr_FR.UTF-8",
						"German_Germany.1252", "French_France.1252"
					};
					for (const char* tag : kCommaLocales)
					{
						if (std::setlocale(LC_NUMERIC, tag) != nullptr)
						{
							const std::lconv* lc = std::localeconv();
							if (lc && lc->decimal_point && lc->decimal_point[0] == ',')
							{
								try { std::locale::global(std::locale(tag)); } catch (...) {}
								commaActive = true;
								break;
							}
						}
					}
				}
				~ScopedNumericLocale()
				{
					try { std::locale::global(savedCpp); } catch (...) {}
					std::setlocale(LC_NUMERIC, savedC.c_str());
					if (prevPerThread != -1)
						_configthreadlocale(prevPerThread);
				}
			} localeGuard;

			Assert::IsTrue(localeGuard.commaActive,
				L"OUT-T1-02: Windows BCP-47 comma locale (de-DE/fr-FR) must activate before running locale-invariance checks");
			const std::lconv* activeLc = std::localeconv();
			Assert::IsTrue(activeLc != nullptr && activeLc->decimal_point != nullptr && activeLc->decimal_point[0] == ',');
			char cProbe[32]{};
			std::snprintf(cProbe, sizeof(cProbe), "%.2f", 1.25);
			Assert::IsTrue(std::string(cProbe).find(',') != std::string::npos,
				L"OUT-T1-02 negative control: C snprintf must emit comma under active comma locale");
			std::ostringstream cppProbe;
			cppProbe << 1.25;
			Assert::IsTrue(cppProbe.str().find(',') != std::string::npos,
				L"OUT-T1-02 negative control: std::ostringstream must emit comma under active global locale");

			double parsed = 0.0;
			Assert::IsTrue(CustomHookChain::HookParameterDetail::ParseNumber("1.5", parsed));
			Assert::AreEqual(1.5, parsed, 1e-12);
			Assert::IsTrue(CustomHookChain::HookParameterDetail::ParseNumber("  -2.25\t", parsed));
			Assert::AreEqual(-2.25, parsed, 1e-12);
			Assert::IsFalse(CustomHookChain::HookParameterDetail::ParseNumber("1,5", parsed),
				L"Negative control: comma decimal must never parse as 1.5 or partial 1");
			Assert::IsFalse(CustomHookChain::HookParameterDetail::ParseNumber("8garbage", parsed));
			Assert::IsFalse(CustomHookChain::HookParameterDetail::ParseNumber("nan", parsed));
			Assert::IsFalse(CustomHookChain::HookParameterDetail::ParseNumber("inf", parsed));
			Assert::AreEqual(std::string("23.976"), CustomHookChain::HookParameterDetail::FormatNumber(23.976, 6));
			Assert::AreEqual(std::string("0.375"), CustomHookChain::HookParameterDetail::FormatNumber(0.375, 6));

			pl_var_data varData[3]{};
			pl_hook_par pars[3]{};
			pars[0].name = "quantize_bits";
			pars[0].type = PL_VAR_SINT;
			pars[0].data = &varData[0];
			pars[0].initial.i = 10;
			pars[0].minimum.i = 8;
			pars[0].maximum.i = 12;

			pars[1].name = "u_mode";
			pars[1].type = PL_VAR_UINT;
			pars[1].data = &varData[1];
			pars[1].initial.u = 2u;
			pars[1].minimum.u = 1u;
			pars[1].maximum.u = 9u;

			pars[2].name = "noise_amplitude";
			pars[2].type = PL_VAR_FLOAT;
			pars[2].data = &varData[2];
			pars[2].initial.f = 0.5f;
			pars[2].minimum.f = 0.0f;
			pars[2].maximum.f = 2.0f;

			pl_hook hook{};
			hook.stages = PL_HOOK_OUTPUT;
			hook.parameters = pars;
			hook.num_parameters = 3;

			// Clamp BEFORE std::llround so |value| >= 2^63 clamps to maximum instead of overflowing llround to LLONG_MIN.
			CustomHookChain::ApplyHookParameters(&hook, {
				{ "quantize_bits", "1e25" },
				{ "u_mode", "1e25" },
				{ "noise_amplitude", "1.25" }
			});
			Assert::AreEqual(12, varData[0].i, L"DITH-P1-01: +1e25 must clamp to maximum (12), not wrap via llround overflow");
			Assert::AreEqual(9u, varData[1].u, L"DITH-P1-01: +1e25 UINT must clamp to maximum (9)");
			Assert::AreEqual(1.25f, varData[2].f, 1e-6f);

			Assert::IsTrue(CustomHookChain::SetHookParameter(&hook, "quantize_bits", -1e25));
			Assert::AreEqual(8, varData[0].i);
			Assert::IsTrue(CustomHookChain::SetHookParameter(&hook, "quantize_bits", 1e25));
			Assert::AreEqual(12, varData[0].i);
			Assert::IsTrue(CustomHookChain::SetHookParameter(&hook, "u_mode", -1e25));
			Assert::AreEqual(1u, varData[1].u);
			Assert::IsTrue(CustomHookChain::SetHookParameter(&hook, "u_mode", 1e25));
			Assert::AreEqual(9u, varData[1].u);
			Assert::IsFalse(CustomHookChain::SetHookParameter(&hook, "noise_amplitude", std::nan("")));

			// IsLumaPrescaler and QuantizerConfigured under active locale + clamping/rejection of malformed rule strings.
			Assert::IsTrue(CustomHookChain::IsLumaPrescaler("//!HOOK LUMA\n//!WIDTH HOOKED.w 1.5 *\n"));
			Assert::IsFalse(CustomHookChain::IsLumaPrescaler("//!HOOK LUMA\n//!WIDTH HOOKED.w 1,5 *\n"));

			CustomHookChain::Chain chain({
				[](const std::string&, std::string& src, std::string&)
				{
					src = "//!HOOK OUTPUT\n// VP_OUTPUT_QUANTIZER\n";
					return true;
				},
				[&hook](const std::string&) -> const pl_hook* { return &hook; },
				[](const pl_hook*& h) { h = nullptr; }
			});
			ConfiguredShaderRule rule;
			rule.name = "sd";
			rule.filename = "Temporal sigma-delta.glsl";
			rule.parameters["quantize_bits"] = "99";
			rule.parameters["u_mode"] = "8garbage";
			rule.parameters["noise_amplitude"] = "nan";
			chain.Configure({ rule });
			CustomHookChain::TemplateValues tv;
			tv.outputWidth = 1920;
			tv.outputHeight = 1080;
			chain.Ensure(tv);

			double qVal = -1.0;
			Assert::IsTrue(chain.QuantizerConfigured("quantize_bits", qVal));
			Assert::AreEqual(12.0, qVal, 1e-12, L"DITH-P1-01: QuantizerConfigured must clamp configured 99 to parameter maximum 12");
			Assert::IsTrue(chain.QuantizerConfigured("u_mode", qVal));
			Assert::AreEqual(2.0, qVal, 1e-12, L"Trailing garbage must fall back to parameter initial value");
			Assert::IsTrue(chain.QuantizerConfigured("noise_amplitude", qVal));
			Assert::AreEqual(0.5, qVal, 1e-12, L"Non-finite string must fall back to parameter initial value");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Audit04NextVectorGuardRejectsNullVectorsAndSkipsNullHooks)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Audit04NextVectorGuardRejectsNullVectorsAndSkipsNullHooks)
		{
			pl_var_data vsData{};
			vsData.f = 0.75f;
			pl_hook_par vsPar{};
			vsPar.name = "vector_source";
			vsPar.type = PL_VAR_FLOAT;
			vsPar.data = &vsData;
			vsPar.minimum.f = 0.0f;
			vsPar.maximum.f = 1.0f;

			pl_hook sdHook{};
			sdHook.stages = PL_HOOK_OUTPUT;
			sdHook.parameters = &vsPar;
			sdHook.num_parameters = 1;

			pl_hook plainHook{};
			plainHook.stages = PL_HOOK_OUTPUT;

			const pl_hook* withSd[2] = { nullptr, &sdHook };
			pl_tex_t dummyVec{};
			dummyVec.params.w = 16;
			dummyVec.params.h = 16;

			SigmaDeltaVectors::NextVectorGuard guard;
			// 1. Non-zero start (0.75f): null vectors must be rejected up front without promoting vector_source to 1.0f.
			Assert::IsFalse(guard.Apply(withSd, 2, nullptr));
			Assert::AreEqual(0.75f, vsData.f, 1e-6f,
				L"DITH-P1-05: Apply(..., nullptr) must reject up front without setting vector_source to 1.0");

			// 2. Non-zero start with valid non-null vectors on unbound hook: Apply attempts vector_source=1.0 then
			//    restores vector_source=0.0 when texture binding fails (proving live non-zero state is explicitly cleared).
			Assert::IsFalse(guard.Apply(withSd, 2, &dummyVec));
			Assert::AreEqual(0.0f, vsData.f, 1e-6f,
				L"Non-zero vector_source must be reset to 0.0 when VPVEC texture binding fails");

			// 3. Null hooks array or non-positive count must be rejected cleanly without flipping non-zero state to 1.0.
			vsData.f = 0.5f;
			Assert::IsFalse(guard.Apply(nullptr, 2, &dummyVec));
			Assert::IsFalse(guard.Apply(withSd, 0, &dummyVec));
			Assert::IsFalse(guard.Apply(withSd, -1, &dummyVec));
			Assert::AreEqual(0.5f, vsData.f, 1e-6f);

			// 4. Null hook entries inside a non-empty hook array with non-null vectors are skipped safely.
			const pl_hook* plainAndNulls[3] = { nullptr, &plainHook, nullptr };
			Assert::IsFalse(guard.Apply(plainAndNulls, 3, &dummyVec));

			// 5. Attached release callbacks survive re-Apply (UnbindApplied only unbinds hooks) and fire exactly once on Release().
			int releaseCalls = 0;
			guard.AttachRelease([&releaseCalls]() { ++releaseCalls; });
			Assert::IsFalse(guard.Apply(plainAndNulls, 3, nullptr));
			Assert::AreEqual(0, releaseCalls, L"Re-Apply must not prematurely consume attached frame-end release callbacks");
			guard.Release();
			Assert::AreEqual(1, releaseCalls);
			guard.Release();
			Assert::AreEqual(1, releaseCalls, L"Negative control: second Release() must not re-fire consumed callbacks");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Audit04EmptyShaderFailsVisiblySettledPreservedAndVpIncludeTrimmed)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Audit04EmptyShaderFailsVisiblySettledPreservedAndVpIncludeTrimmed)
		{
			int readCalls = 0;
			pl_hook parsedHook{};
			parsedHook.stages = PL_HOOK_CHROMA_INPUT;
			parsedHook.signature = 4242u;

			CustomHookChain::Chain chain({
				[&readCalls](const std::string& file, std::string& src, std::string&)
				{
					++readCalls;
					src = (file == "good.glsl") ? "//!HOOK CHROMA\n" : "   \r\n\t  ";
					return true;
				},
				[&parsedHook](const std::string&) -> const pl_hook* { return &parsedHook; },
				[](const pl_hook*& h) { h = nullptr; }
			});

			ConfiguredShaderRule quantRule;
			quantRule.name = "sd_quant";
			quantRule.filename = "Temporal sigma-delta.glsl";
			ConfiguredShaderRule emptyCustom;
			emptyCustom.name = "empty_custom";
			emptyCustom.filename = "empty.glsl";
			ConfiguredShaderRule goodCustom;
			goodCustom.name = "good_custom";
			goodCustom.filename = "good.glsl";

			chain.Configure({ quantRule, emptyCustom, goodCustom });
			CustomHookChain::TemplateValues tv;
			tv.outputWidth = 1920;
			tv.outputHeight = 1080;
			chain.Ensure(tv);

			// 1. Whitespace-only/0-byte quantizer and custom shaders must fail visibly instead of silently disappearing.
			Assert::AreEqual(std::string(CustomHookChain::Chain::kQuantizerNotLoaded), chain.QuantizerProblem(),
				L"DITH-P2-01: empty/whitespace quantizer file must report not loaded rather than not in profile");
			const std::vector<std::string> loadFailures = chain.LoadFailures();
			Assert::AreEqual(size_t{ 1 }, loadFailures.size());
			Assert::AreEqual(std::string("empty_custom"), loadFailures[0]);
			Assert::AreEqual(3, readCalls);

			// 2. MarkRuntimeFailures with empty or unrelated signatures must preserve settled fast-exit (zero redundant Ensure work).
			const uint64_t unrelatedSig = 9999u;
			Assert::IsFalse(chain.MarkRuntimeFailures(nullptr, 0));
			Assert::IsFalse(chain.MarkRuntimeFailures(&unrelatedSig, 1));
			Assert::IsFalse(chain.Ensure(tv));
			Assert::AreEqual(3, readCalls);

			// Negative control: matching runtime failure marks the active hook and returns true.
			const uint64_t matchingSig = 4242u;
			Assert::IsTrue(chain.MarkRuntimeFailures(&matchingSig, 1));
			Assert::AreEqual(size_t{ 2 }, chain.LoadFailures().size());
			Assert::AreEqual(size_t{ 0 }, chain.SubmittedCount(false));

			// 3. ExpandVpIncludes trims leading horizontal whitespace and rejects bare empty directives.
			std::string indented = "  \t// VP_INCLUDE   motion.output_domain_search  \r\n";
			std::string reason;
			Assert::IsTrue(CustomHookChain::ExpandVpIncludes(indented, reason));
			Assert::IsTrue(indented.find("//!SAVE MV") != std::string::npos);

			std::string bareSpace = "// VP_INCLUDE \n";
			reason.clear();
			Assert::IsFalse(CustomHookChain::ExpandVpIncludes(bareSpace, reason));
			Assert::IsFalse(reason.empty());

			std::string bareIndented = "   // VP_INCLUDE\n";
			reason.clear();
			Assert::IsFalse(CustomHookChain::ExpandVpIncludes(bareIndented, reason));
			Assert::IsFalse(reason.empty());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Audit04OutputEncodingRepairNullGuardsAndDisabledHooks)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Audit04OutputEncodingRepairNullGuardsAndDisabledHooks)
		{
			// 1. DisabledBy and Needed safely handle corrupt pl_render_errors with null disabled_hooks and positive count.
			pl_render_errors corruptErrors{};
			corruptErrors.disabled_hooks = nullptr;
			corruptErrors.num_disabled_hooks = 2;
			Assert::IsFalse(OutputEncodingRepair::DisabledBy(corruptErrors));

			const uint64_t repairSig = OutputEncodingRepair::kSignature;
			pl_render_errors matchingErrors{};
			matchingErrors.disabled_hooks = &repairSig;
			matchingErrors.num_disabled_hooks = 1;
			Assert::IsTrue(OutputEncodingRepair::DisabledBy(matchingErrors),
				L"Positive control: valid disabled_hooks containing kSignature must report true");

			pl_hook preOut{};
			preOut.stages = PL_HOOK_PRE_OUTPUT;
			preOut.input = PL_HOOK_SIG_TEX;
			preOut.signature = 77u;
			Assert::AreEqual(
				OutputEncodingRepair::Needed({ &preOut }, nullptr),
				OutputEncodingRepair::Needed({ &preOut }, &corruptErrors));

			// 2. Hook::Get()->hook safely handles null priv, null params, null tex, and missing dispatch/get_tex callbacks.
			OutputEncodingRepair::Hook repair;
			const pl_hook* h = repair.Get();
			Assert::IsNotNull(h);

			pl_tex_t inTex{};
			inTex.params.w = 64;
			inTex.params.h = 32;
			pl_hook_params hp{};
			hp.tex = &inTex;

			const pl_hook_res rNullPriv = h->hook(nullptr, &hp);
			Assert::IsFalse(rNullPriv.failed);
			Assert::IsTrue(rNullPriv.output == PL_HOOK_SIG_NONE);

			const pl_hook_res rNullParams = h->hook(h->priv, nullptr);
			Assert::IsFalse(rNullParams.failed);
			Assert::IsTrue(rNullParams.output == PL_HOOK_SIG_NONE);

			pl_hook_params hpNoTex{};
			const pl_hook_res rNoTex = h->hook(h->priv, &hpNoTex);
			Assert::IsFalse(rNoTex.failed);
			Assert::IsTrue(rNoTex.output == PL_HOOK_SIG_NONE);

			hp.get_tex = [](void*, int, int) -> pl_tex { return nullptr; };
			hp.dispatch = nullptr;
			const pl_hook_res rNoDispatch = h->hook(h->priv, &hp);
			Assert::IsTrue(rNoDispatch.failed, L"DITH-P2-03: null dispatch must fail cleanly instead of dereferencing nullptr");

			hp.dispatch = reinterpret_cast<pl_dispatch>(static_cast<size_t>(1));
			hp.get_tex = nullptr;
			const pl_hook_res rNoGetTex = h->hook(h->priv, &hp);
			Assert::IsTrue(rNoGetTex.failed, L"DITH-P2-03: null get_tex must fail cleanly before dispatch");
			Assert::AreEqual(uint64_t{ 0 }, repair.Applied());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(OutputEncodingRepairPreservesNonTrivialRectOnWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OutputEncodingRepairPreservesNonTrivialRectOnWarp)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmt);

			const int w = 8, h = 4;
			std::vector<float> srcData(static_cast<size_t>(w) * h * 4, 0.0f);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					float* px = &srcData[(static_cast<size_t>(y) * w + x) * 4];
					px[0] = (x >= 2 && x < 6 && y >= 1 && y < 3) ? 1.0f : 0.0f;
					px[1] = 0.0f;
					px[2] = 0.0f;
					px[3] = 1.0f;
				}
			pl_tex_params inParams{};
			inParams.w = w; inParams.h = h; inParams.format = fmt;
			inParams.sampleable = true; inParams.initial_data = srcData.data();
			ScopedPlTex inTex(gpu, pl_tex_create(gpu, &inParams));
			Assert::IsNotNull(inTex.get());

			struct GetTexCtx { pl_gpu gpu; pl_fmt fmt; pl_tex out; } ctx{ gpu, fmt, nullptr };
			ScopedPlDispatch disp(pl_dispatch_create(fixture.Log(), gpu));
			Assert::IsNotNull(disp.get());

			OutputEncodingRepair::Hook repair;
			pl_color_repr targetRepr{};
			targetRepr.sys = PL_COLOR_SYSTEM_RGB;
			targetRepr.levels = PL_COLOR_LEVELS_LIMITED;
			repair.SetTarget(targetRepr);

			pl_hook_params hp{};
			hp.gpu = gpu;
			hp.dispatch = disp.get();
			hp.priv = &ctx;
			hp.get_tex = [](void* p, int tw, int th) -> pl_tex {
				GetTexCtx* c = static_cast<GetTexCtx*>(p);
				pl_tex_params tp{};
				tp.w = tw; tp.h = th; tp.format = c->fmt;
				tp.sampleable = true; tp.renderable = true; tp.host_readable = true;
				c->out = pl_tex_create(c->gpu, &tp);
				return c->out;
			};
			hp.stage = PL_HOOK_OUTPUT;
			hp.tex = inTex.get();
			hp.components = 3;
			hp.repr.sys = PL_COLOR_SYSTEM_RGB;
			hp.repr.levels = PL_COLOR_LEVELS_FULL;
			hp.rect = { 2.0f, 1.0f, 6.0f, 3.0f };

			const pl_hook* hook = repair.Get();
			const pl_hook_res res = hook->hook(hook->priv, &hp);
			ScopedPlTex outTex(gpu, ctx.out);
			Assert::IsFalse(res.failed);
			Assert::IsTrue(res.output == PL_HOOK_SIG_TEX);
			Assert::IsNotNull(outTex.get());
			Assert::AreEqual(uint64_t{ 1 }, repair.Applied());
			Assert::AreEqual(hp.rect.x0, res.rect.x0, 1e-6f);
			Assert::AreEqual(hp.rect.y0, res.rect.y0, 1e-6f);
			Assert::AreEqual(hp.rect.x1, res.rect.x1, 1e-6f);
			Assert::AreEqual(hp.rect.y1, res.rect.y1, 1e-6f);

			pl_gpu_finish(gpu);
			std::vector<float> outData(static_cast<size_t>(w) * h * 4, -1.0f);
			pl_tex_transfer_params dl{};
			dl.tex = outTex.get();
			dl.ptr = outData.data();
			Assert::IsTrue(pl_tex_download(gpu, &dl));
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					const float wantR = (x >= 2 && x < 6 && y >= 1 && y < 3) ? (235.0f / 255.0f) : (16.0f / 255.0f);
					const float gotR = outData[(static_cast<size_t>(y) * w + x) * 4];
					Assert::IsTrue(std::fabs(gotR - wantR) <= (1.0f / 255.0f));
				}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SigmaDeltaSanitizesNanInfAndOutOfRangeHookedRawOnWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SigmaDeltaSanitizesNanInfAndOutOfRangeHookedRawOnWarp)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			const int width = 32, height = 8;
			CustomHookChain::Chain chain({
				[](const std::string& file, std::string& source, std::string& reason)
				{
					source = LoadBundledShader(file.c_str());
					if (source.empty()) { reason = "bundled shader not found"; return false; }
					return true;
				},
				[&fixture](const std::string& source) -> const pl_hook*
				{
					return pl_mpv_user_shader_parse(fixture.Gpu(), source.data(), source.size());
				},
				[](const pl_hook*& hook) { pl_mpv_user_shader_destroy(&hook); } });
			ConfiguredShaderRule sigma;
			sigma.name = "sigma_delta";
			sigma.filename = "Temporal sigma-delta.glsl";
			sigma.stageOrder = 90;
			sigma.parameters = { { "enabled", "1" }, { "levels_full", "1" }, { "swapchain_bits", "8" },
				{ "color_bits", "8" }, { "noise_amplitude", "0" }, { "motion_threshold", "1" },
				{ "motion_compensation", "0" } };
			chain.Configure({ sigma });
			CustomHookChain::TemplateValues values;
			values.outputWidth = width; values.outputHeight = height;
			values.sourceWidth = width; values.sourceHeight = height;
			values.refreshHz = 60.0; values.sourceFps = 60.0;
			std::string log;
			fixture.CaptureLog(&log);
			chain.Ensure(values);
			fixture.CaptureLog(nullptr);
			std::vector<const pl_hook*> hooks;
			chain.Collect(false, hooks);
			Assert::AreEqual(size_t{ 1 }, hooks.size());
			AssertCleanLibplaceboLog(log);

			const double qnan = std::numeric_limits<double>::quiet_NaN();
			const double pinf = std::numeric_limits<double>::infinity();
			const double ninf = -std::numeric_limits<double>::infinity();
			fixture.CaptureLog(&log);
			const std::vector<std::vector<int>> out = fixture.RenderSequence(hooks[0], width, height, 3,
				[qnan, pinf, ninf](int frame, int x, int) -> double
				{
					// Frame 0 poisons x < 28 (no RESID/PREV carry-over: motion gate resets frame 1 -> 100 then 101);
					// x >= 28 stays finite 100.3 (carries +0.3 then -0.4 -> 101 then 100; Temporal sigma-delta.glsl:567,730-732).
					if (frame == 0)
					{
						if (x < 6) return qnan;
						if (x < 12) return pinf;
						if (x < 18) return ninf;
						if (x < 24) return -50.0;
						if (x < 28) return 500.0;
					}
					return 100.3;
				});
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
			Assert::AreEqual(size_t{ 3 }, out.size());
			for (int f = 0; f < 3; ++f)
				for (int y = 0; y < height; ++y)
					for (int x = 0; x < width; ++x)
					{
						const int got = out[static_cast<size_t>(f)][static_cast<size_t>(y) * width + x];
						if (f == 0)
						{
							if (x < 24)
								Assert::AreEqual(0, got);
							else if (x < 28)
								Assert::AreEqual(255, got);
							else
								Assert::AreEqual(100, got);
						}
						else
						{
							const int expect = (x < 28) ? (f == 1 ? 100 : 101) : (f == 1 ? 101 : 100);
							Assert::AreEqual(expect, got,
								L"finite 100.3 on frames 1..2 must recover cleanly with zero RESID/PREV poison carry-over");
						}
					}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Audit04SigmaDeltaShaderDnExtraClampAndHookedRawFiniteGuards)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Audit04SigmaDeltaShaderDnExtraClampAndHookedRawFiniteGuards)
		{
			const std::string shader = DwLf(LoadBundledShader("Temporal sigma-delta.glsl"));
			Assert::IsFalse(shader.empty());
			const std::string accessor = DwLf(DitherNeed::ExtraAccessorGlsl());
			const size_t accAt = shader.find(accessor);
			Assert::AreNotEqual(std::string::npos, accAt);
			Assert::AreEqual(std::string::npos, shader.find(accessor, accAt + 1));
			Assert::AreEqual(std::string::npos, accessor.find("tsd_nonfinite"));

			std::string code;
			code.reserve(shader.size());
			for (size_t i = 0; i < shader.size();)
			{
				if (i + 1 < shader.size() && shader[i] == '/' && shader[i + 1] == '/')
					while (i < shader.size() && shader[i] != '\n') ++i;
				else if (i + 1 < shader.size() && shader[i] == '/' && shader[i + 1] == '*')
				{
					i += 2;
					while (i + 1 < shader.size() && !(shader[i] == '*' && shader[i + 1] == '/')) ++i;
					if (i + 1 < shader.size()) i += 2;
				}
				else
					code.push_back(shader[i++]);
			}
			Assert::AreEqual(std::string::npos, code.find("isnan("));
			Assert::AreEqual(std::string::npos, code.find("isinf("));

			const size_t clampAt = accessor.find("clamp(u, -1.0,");
			const size_t intAt = accessor.find("int(fx0)");
			Assert::IsTrue(clampAt != std::string::npos && intAt != std::string::npos && clampAt < intAt);
			Assert::AreNotEqual(std::string::npos, code.find("if (tsd_nonfinite3(src.rgb))"));
			Assert::AreNotEqual(std::string::npos, code.find("if (tsd_nonfinite(src.a))"));

			const float row[4] = { 0.05f, 0.15f, 0.25f, 0.45f };
			Assert::AreEqual(row[3], DitherNeed::SampleExtra(row, 4, 1, 1, 1.0e6f, 1.0f, 1.0e6f, 0.0f, 3000, 0), 1e-6f);
			Assert::AreEqual(row[0], DitherNeed::SampleExtra(row, 4, 1, 1, -1.0e6f, 1.0f, -1.0e6f, 0.0f, 3000, 0), 1e-6f);

			const float nanF = std::numeric_limits<float>::quiet_NaN();
			const float nanOne[1] = { nanF };
			Assert::AreEqual(0.0f, DitherNeed::SampleExtra(nanOne, 1, 1, 1, 1.0f, 1.0f, 0.0f, 0.0f, 0, 0), 1e-6f);
			const float nanPair[2] = { nanF, 0.40f };
			Assert::AreEqual(0.0f, DitherNeed::SampleExtra(nanPair, 2, 1, 1, 1.0f, 1.0f, 0.0f, 0.0f, 0, 0), 1e-6f);
			Assert::AreEqual(0.20f, DitherNeed::SampleExtra(nanPair, 2, 1, 1, 1.0f, 1.0f, 0.5f, 0.0f, 0, 0), 1e-6f);
		}

		// B3 / A2: verify DitherNeed (CPU Gather + GPU BlockPass) handles nested integer-multiple P10 grain grids
		// at 480p (B=8, grainB=16), 720p (B=8, grainB=16), and 1080p (B=16, grainB=16), matching LaneGpuRegionKernel.
		BEGIN_TEST_METHOD_ATTRIBUTE(DitherNeedNestedGrainGridCpuAndGpuAt480_720_1080)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DitherNeedNestedGrainGridCpuAndGpuAt480_720_1080)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch);

			struct Case { const wchar_t* label; int w; int h; int p11B; int p10B; };
			const Case cases[] = {
				{ L"480p", 854, 480, 8, 16 },
				{ L"720p", 1280, 720, 8, 16 },
				{ L"1080p", 1920, 1080, 16, 16 }
			};

			LightLevel::Lut lut;
			for (int i = 0; i < LightLevel::kLutSize; ++i)
			{
				lut.e[static_cast<size_t>(i)].V = 5.0;
				lut.e[static_cast<size_t>(i)].Sout = 1.0;
			}
			lut.fingerprint = "b3-nested-grid";
			const std::vector<float> lt = LightLevel::PackTexels(lut), ot = LightLevel::PackOutputTexels(lut);
			pl_tex lutTex = DwRgba32f(gpu, LightLevel::kLutSize, 1, lt.data());
			pl_tex lutOutTex = DwRgba32f(gpu, LightLevel::kLutSize, 1, ot.data());
			struct TexGuard { pl_gpu g; pl_tex t; ~TexGuard() { if (t) pl_tex_destroy(g, &t); } };
			TexGuard lutGuard{ gpu, lutTex }, lutOutGuard{ gpu, lutOutTex };

			for (const Case& tc : cases)
			{
				Assert::AreEqual(tc.p11B, RegionEvidence::BlockSizeFor(tc.h), tc.label);
				const RegionEvidence::Grid p11Grid = RegionEvidence::MakeGrid(tc.w, tc.h, tc.p11B);
				const RegionEvidence::Grid p10Grid = RegionEvidence::MakeGrid(tc.w, tc.h, tc.p10B);

				// Real RegionEvidence::Compute producer on a flat-ramp picture (banding-active) with non-uniform nested grain.
				GrainSplit::Plane luma(tc.w, tc.h);
				for (int y = 0; y < tc.h; ++y)
					for (int x = 0; x < tc.w; ++x)
						luma.at(x, y) = 250.0f + static_cast<float>((x / 8) % 6) * 2.0f;
				RegionEvidence::Externals ex;
				RegionEvidence::GrainProduct realGrain = RegionEvidence::ComputeGrain(luma, ex.picture, tc.p10B);
				// Override grain N with a checkerboard so any wrong nested block coordinate immediately diverges.
				std::vector<float> gsData(p10Grid.Count() * 4u, 0.0f);
				for (int gy = 0; gy < p10Grid.gh; ++gy)
					for (int gx = 0; gx < p10Grid.gw; ++gx)
					{
						const float N = ((gx + gy) & 1) ? 64.0f : 0.0f;
						const size_t idx = size_t(gy) * p10Grid.gw + gx;
						realGrain.split.N[idx] = N;
						gsData[idx * 4u + 0u] = N;
					}
				Assert::AreEqual(tc.p10B, realGrain.split.B, tc.label);
				Assert::AreEqual(p10Grid.gw, realGrain.split.bw, tc.label);
				Assert::AreEqual(p10Grid.gh, realGrain.split.bh, tc.label);
				pl_tex gsTex = DwRgba32f(gpu, p10Grid.gw, p10Grid.gh, gsData.data());
				TexGuard gsGuard{ gpu, gsTex };

				RegionEvidence::FrameParams fp;
				fp.blockOverride = tc.p11B;
				// RegionEvidence::Compute requires split->B == fp.blockOverride, so produce banding-active P11
				// precursors on tc.p11B via ComputeFrame while passing the nested tc.p10B realGrain to DitherNeed.
				const RegionEvidence::Precursors pre = RegionEvidence::ComputeFrame(luma, ex, fp);
				const RegionEvidence::GrainView cpuGrain(&realGrain);
				const RegionEvidence::View cpuView(&pre);

				DitherNeed::Inputs cpuIn;
				cpuIn.grain = &cpuGrain;
				cpuIn.evidence = &cpuView;
				cpuIn.lut = &lut;
				cpuIn.colorBits = 8;
				cpuIn.domainSupported = true;
				std::vector<DitherNeed::BlockIn> gathered;
				Assert::AreEqual(0u, DitherNeed::Gather(cpuIn, p11Grid, gathered),
					(std::wstring(tc.label) + L": CPU Gather must accept nested P10 grid").c_str());
				Assert::AreEqual(p11Grid.Count(), gathered.size());

				// Negative control: non-multiple grain block size (12 px vs 8 px) MUST fail with kGrainGridMismatch.
				if (tc.p10B > tc.p11B)
				{
					RegionEvidence::GrainProduct badGrainFrame = realGrain;
					badGrainFrame.split.B = 12;
					const RegionEvidence::Grid badG = RegionEvidence::MakeGrid(tc.w, tc.h, 12);
					badGrainFrame.split.bw = badG.gw;
					badGrainFrame.split.bh = badG.gh;
					badGrainFrame.split.N.assign(badG.Count(), 0.0);
					const RegionEvidence::GrainView badGrain(&badGrainFrame);
					DitherNeed::Inputs badIn = cpuIn;
					badIn.grain = &badGrain;
					std::vector<DitherNeed::BlockIn> badOut;
					Assert::IsTrue((DitherNeed::Gather(badIn, p11Grid, badOut) & DitherNeed::kGrainGridMismatch) != 0u,
						(std::wstring(tc.label) + L": negative control non-multiple grain B=12 must be rejected").c_str());
				}

				// Upload real P11 precursor textures matching DwFrameTex layout.
				pl_tex preTex[RegionEvidence::kPrecursorTextures] = {};
				for (int t = 0; t < RegionEvidence::kPrecursorTextures; ++t)
				{
					std::vector<float> d(p11Grid.Count() * 4u, 0.0f);
					for (size_t i = 0; i < p11Grid.Count(); ++i)
						for (int c = 0; c < 4; ++c)
							d[i * 4u + c] = static_cast<float>(pre.data[i * RegionEvidence::kPrecursorChannels + t * 4 + c]);
					preTex[t] = DwRgba32f(gpu, p11Grid.gw, p11Grid.gh, d.data());
				}
				TexGuard pg0{ gpu, preTex[0] }, pg1{ gpu, preTex[1] }, pg2{ gpu, preTex[2] },
					pg3{ gpu, preTex[3] }, pg4{ gpu, preTex[4] }, pg5{ gpu, preTex[5] };

				DitherNeed::Gpu::Args gpuArgs;
				gpuArgs.gsBlocks = gsTex;
				for (size_t i = 0; i < RegionEvidence::kPrecursorTextures; ++i)
					gpuArgs.precursors[i] = preTex[i];
				gpuArgs.lut = lutTex;
				gpuArgs.lutOut = lutOutTex;
				gpuArgs.srcW = tc.w;
				gpuArgs.srcH = tc.h;
				gpuArgs.gridW = p11Grid.gw;
				gpuArgs.gridH = p11Grid.gh;
				gpuArgs.blockPx = tc.p11B;
				gpuArgs.grainBlockPx = tc.p10B;
				gpuArgs.derive = RegionEvidence::Uniforms(RegionEvidence::DeriveParams{});

				// Negative control on GPU Validate: omitting grainBlockPx on nested grid (<764p) must fail kGrainGridMismatch!
				if (tc.p10B > tc.p11B)
				{
					DitherNeed::Gpu::Args mismatch = gpuArgs;
					mismatch.grainBlockPx = tc.p11B;
					Assert::IsTrue((DitherNeed::Gpu::BlockPass::Validate(mismatch) & DitherNeed::kGrainGridMismatch) != 0u,
						(std::wstring(tc.label) + L": GPU negative control without grainBlockPx must flag kGrainGridMismatch").c_str());
				}

				Assert::AreEqual(0u, DitherNeed::Gpu::BlockPass::Validate(gpuArgs),
					(std::wstring(tc.label) + L": GPU Validate must accept nested P10 grid").c_str());

				DitherNeed::Gpu::BlockPass pass;
				pass.SetHostReadable(true);
				DitherNeed::FrameArgs fa;
				fa.grid = p11Grid;
				fa.colorBits = 8;
				fa.lutFingerprint = lut.fingerprint;
				const DitherNeed::Gpu::BlockPass::StepResult sr = pass.Step(gpu, dispatch, gpuArgs, fa, false);
				Assert::IsTrue(sr.ran && sr.decision.result == DitherNeed::Result::On,
					(std::wstring(tc.label) + L": GPU BlockPass must succeed on nested P10 grid").c_str());

				// Read back GPU state and verify every P11 block matches the CPU nested-grid N lookup and TargetBlock law.
				pl_tex outTex = pass.Current();
				Assert::IsNotNull(outTex);
				std::vector<float> readback(p11Grid.Count() * 4u, -1.0f);
				pl_tex_transfer_params dl{};
				dl.tex = outTex;
				dl.ptr = readback.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				for (int by = 0; by < p11Grid.gh; ++by)
					for (int bx = 0; bx < p11Grid.gw; ++bx)
					{
						const int expGx = (std::min)((bx * tc.p11B) / tc.p10B, p10Grid.gw - 1);
						const int expGy = (std::min)((by * tc.p11B) / tc.p10B, p10Grid.gh - 1);
						const double expN = realGrain.split.N[size_t(expGy) * p10Grid.gw + expGx];
						const size_t idx = size_t(by) * p11Grid.gw + bx;
						Assert::AreEqual(expN, gathered[idx].N, 1e-6, tc.label);
						const DitherNeed::BlockIn& bi = gathered[idx];
						const double expExtra = DitherNeed::TargetBlock<double>(
							fa.params, bi.N, bi.meanY, bi.V, bi.Sout, bi.inPicture, bi.overlay, DitherNeed::QOut(8)) * bi.banding;
						Assert::AreEqual(expExtra, static_cast<double>(readback[idx * 4u]), 1e-4, tc.label);
					}
				pass.Release(gpu);
			}
			pl_dispatch_destroy(&dispatch);
		}
	};
}
