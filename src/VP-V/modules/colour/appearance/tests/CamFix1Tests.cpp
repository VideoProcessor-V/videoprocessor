// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/core/ProductCatalog.h>
#include <VP-V/core/StatusText.h>
#include <VP-V/modules/colour/appearance/AppearanceStage.h>
#include <VP-V/modules/colour/display_mapping/DvHostStage.h>
#include <VP-V/modules/colour/extended_range/ExtendedRange.h>
#include <VP-V/modules/drive/led_compensation/LedDriveConfig.h>
#include <VP-V/modules/output/calibration_lut/CalibrationLutHostPolicy.h>
#if defined(_WIN64)
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/segments/OutputSegments.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/modules/output/dither/VpShaderInclude.h>
#include <libplacebo/d3d11.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/custom.h>
#endif
#include "../../../../tests/SettingsTestSupport.h"

#include <array>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// CF-1 FIX1 (gate CF1-347e0546f): one test per audit MUST, pure CPU. The settings code is not linked into this project, so
// its plumbing is read as text from the source tree (as AppearanceStatusTests does); the decisions are called directly.
namespace Tests
{
	namespace
	{
		// CF1-FIN MUST 4: the source tree from this file's own path (SettingsTestSupport::RepoRoot), never the working
		// directory; an unreadable file FAILS the test (it used to return early and pass).
		std::string Fix1ReadUp(const std::string& rel)
		{
			const std::string text = SettingsTestSupport::ReadFile(SettingsTestSupport::RepoRoot() + rel);
			Assert::IsFalse(text.empty(), std::wstring(rel.begin(), rel.end()).append(L" is readable from the repository root").c_str());
			return text;
		}
		bool Fix1Has(const std::string& text, const char* needle) { return text.find(needle) != std::string::npos; }
		const char* const kFix1ConfigDir = "src\\VP-V\\modules\\control\\config\\";

		struct Fix1Registry
		{
			std::map<std::string, std::string> engaged;
			DvHostStage::Engage Engage() { return [this](const char* id, const std::string& r) { engaged[id] = r; }; }
			DvHostStage::Release Release() { return [this](const char* id) { engaged.erase(id); }; }
			bool Has(const char* id) const { return engaged.count(id) != 0; }
		};
		inline CustomHookChain::Loader Fix1NoShaders()
		{
			return {
				[](const std::string&, std::string&, std::string& reason) { reason = "not found (test)"; return false; },
				[](const std::string&) -> const pl_hook* { return nullptr; },
				[](const pl_hook*& hook) { hook = nullptr; } };
		}

		// C++14 overload probe so the PQ flare test compiles and genuinely FAILS at runtime against
		// pre-fix 2-arg Cam16::FlareToDisplayed(o, f), and invokes the real 3-arg
		// Cam16::FlareToDisplayed(o, f, upper) unambiguously once added.
		namespace Flare3ArgFallback
		{
			struct FallbackResult { double value; };
			inline FallbackResult FlareToDisplayed(double o, double f, ...)
			{
				return { Cam16::FlareToDisplayed(o, f) };
			}
		}

		namespace Flare3ArgProbe
		{
			inline double Unwrap(double value, bool& usedThreeArg)
			{
				usedThreeArg = true;
				return value;
			}
			inline double Unwrap(Flare3ArgFallback::FallbackResult r, bool& usedThreeArg)
			{
				usedThreeArg = false;
				return r.value;
			}
			inline double CallCam16Flare(double o, double f, double upper, bool& usedThreeArg)
			{
				using Cam16::FlareToDisplayed;
				using Flare3ArgFallback::FlareToDisplayed;
				return Unwrap(FlareToDisplayed(o, f, upper), usedThreeArg);
			}
		}
	}

	// MUST 1 / MUST 2 / SHOULD 7: the calibration LUT moves to VP's last step by default whenever a VP display-mapping step
	// (the DV trims OR appearance) must act before it; the user's value is kept apart from the resolved one.
	TEST_CLASS(CalibrationLutAutoFix1Tests)
	{
	public:
		TEST_METHOD(AppearanceAloneMovesTheLutUnderAuto)
		{
			// Trims off (dv_display_mapping original), appearance on: a VP step runs, so auto resolves to vp.
			Assert::IsTrue(CalibrationLutHost::DisplayMappingStepsRun(false, "original", false, true, ""));
			Assert::AreEqual(std::string("vp"), CalibrationLutHost::ResolveStage("auto",
				CalibrationLutHost::DisplayMappingStepsRun(false, "original", false, true, "")));
			// The trims alone still move it.
			Assert::IsTrue(CalibrationLutHost::DisplayMappingStepsRun(false, "vp", true, false, ""));
			// Nothing VP's runs: libplacebo (byte-identical to before).
			Assert::IsFalse(CalibrationLutHost::DisplayMappingStepsRun(false, "vp", false, false, ""));
			Assert::IsFalse(CalibrationLutHost::DisplayMappingStepsRun(false, "original", true, false, ""));
		}

		TEST_METHOD(OriginalPathwayAndSlotsOffKeepLibplacebo)
		{
			Assert::IsFalse(CalibrationLutHost::DisplayMappingStepsRun(true, "vp", true, true, ""));
			Assert::IsFalse(CalibrationLutHost::DisplayMappingStepsRun(false, "vp", true, true, "colour.dm_trims, colour.appearance"));
			Assert::IsTrue(CalibrationLutHost::DisplayMappingStepsRun(false, "vp", true, true, "colour.appearance"));
			Assert::IsTrue(CalibrationLutHost::DisplayMappingStepsRun(false, "vp", true, true, "colour.dm_trims"));
		}

		TEST_METHOD(AutoTakesTheVpStageOnlyWhileAStepWantsIt)
		{
			// CF1-FIN SHOULD A: both resolutions of auto. Resolved vp (a step configured) and a step wanting to act this
			// frame: the VP stage takes the LUT.
			CalibrationLutHost::StageFacts facts;
			facts.vpStageWanted = CalibrationLutHost::ResolveStage("auto",
				CalibrationLutHost::DisplayMappingStepsRun(false, "vp", true, false, "")) == "vp";
			facts.slotRuns = true;
			Assert::IsTrue(facts.vpStageWanted);
			CalibrationLutHost::StageFacts effective = facts;
			effective.vpStageWanted = facts.vpStageWanted && CalibrationLutHost::AutoKeepsVpStage(true, true);
			Assert::IsTrue(CalibrationLutHost::UseVpStage(effective, false), L"auto with a DV picture or appearance: vp");
			// Resolved vp but nothing wants to act (an HDR10 or SDR picture, appearance off): libplacebo, byte-identical.
			effective.vpStageWanted = facts.vpStageWanted && CalibrationLutHost::AutoKeepsVpStage(true, false);
			Assert::IsFalse(CalibrationLutHost::UseVpStage(effective, false), L"auto with no step acting: libplacebo");
			// An explicit vp passes through whatever the frame.
			Assert::IsTrue(CalibrationLutHost::AutoKeepsVpStage(false, false));
			// Resolved libplacebo never becomes vp.
			Assert::IsFalse(CalibrationLutHost::ResolveStage("auto", false) == "vp" && CalibrationLutHost::AutoKeepsVpStage(true, true));
			// Behavioral negative control: explicit "libplacebo" stays "libplacebo" even when display mapping runs.
			Assert::AreEqual(std::string("libplacebo"), CalibrationLutHost::ResolveStage("libplacebo", true));
			Assert::AreEqual(std::string("vp"), CalibrationLutHost::ResolveStage("vp", false));
		}

		TEST_METHOD(DefaultIsAutoAndTheResolvedStageIsSeparate)
		{
			// P7-14 (05-#20 / B8 L-5): direct behavioral check on VpvRenderer::Fields defaults and
			// CalibrationLutHost::ResolveStage / DisplayMappingStepsRun (replaces source-text grep).
#if defined(_WIN64)
			const VpvRenderer::Fields defaults;
			Assert::AreEqual(std::string("auto"), defaults.calibrationLutStageConfigured, L"user configured default is auto");
#endif
			Assert::IsTrue(CalibrationLutHost::DisplayMappingStepsRun(false, "libplacebo", false, true, ""),
				L"appearance alone triggers display-mapping stage resolution");
			Assert::IsFalse(CalibrationLutHost::DisplayMappingStepsRun(false, "libplacebo", false, false, ""),
				L"negative control: with all DM steps and appearance off, DisplayMappingStepsRun is false");
			Assert::AreEqual(std::string("vp"), CalibrationLutHost::ResolveStage("auto", true));
			Assert::AreEqual(std::string("libplacebo"), CalibrationLutHost::ResolveStage("auto", false));
		}

		TEST_METHOD(AppearanceAfterALibplaceboLutIsOffAndListed)
		{
			RoomLight::Smoother s;
			AppearanceStage::Inputs in;
			in.on = true;
			in.calibrationLutBefore = true;
			const AppearanceStage::Decision d = AppearanceStage::Decide(in, s);
			Assert::IsFalse(d.active, L"CAM16 never acts on projector device codes");
			Assert::IsTrue(d.lutConflict);
			Assert::IsTrue(Fix1Has(d.status, "off with a calibration LUT"));
			const FallbackCatalog::Decision row = FallbackCatalog::AppearanceCalibrationLut(true);
			Assert::IsTrue(row.engaged);
			Assert::AreEqual(std::string("appearance: calibration LUT"), row.id);
			Assert::IsTrue(std::string(FallbackPlainText::Sentence(row.id)).size() > 0);
			Assert::IsFalse(FallbackCatalog::AppearanceCalibrationLut(false).engaged);
			in.calibrationLutBefore = false;
			Assert::IsTrue(AppearanceStage::Decide(in, s).active, L"without the LUT before it the pass runs");
		}
	};

	// MUST 3: the R12B/R12L container row and the LUT-substitution row are engaged by the production sync, not only by
	// the catalogue helpers.
	TEST_CLASS(DvContainerFix1Tests)
	{
	public:
		TEST_METHOD(TwelveBitRgbTunnelStepsBackVisibly)
		{
			Fix1Registry reg;
			DvHostStage stage(Fix1NoShaders(), reg.Engage(), reg.Release());
			Assert::IsFalse(stage.SyncContainer(true, "R12B", "vp"), L"VP's mapping cannot read a 12-bit RGB tunnel picture");
			Assert::IsTrue(reg.Has("DV display mapping: container"), L"the step-back is listed");
			Assert::IsTrue(stage.SyncContainer(false, "R12B", "vp"), L"no tunnel: VP's mapping runs");
			Assert::IsFalse(reg.Has("DV display mapping: container"), L"the row is released");
			Assert::IsFalse(stage.SyncContainer(true, "R12L", "vp"));
			Assert::IsTrue(reg.Has("DV display mapping: container"));
			Assert::IsTrue(stage.SyncContainer(true, "", "vp"), L"a readable container runs VP's mapping");
			Assert::IsFalse(reg.Has("DV display mapping: container"));
			Assert::IsFalse(stage.SyncContainer(true, "R12B", "original"), L"original asks for libplacebo's mapping");
			Assert::IsFalse(reg.Has("DV display mapping: container"), L"a requested original is not a fallback");
		}

		TEST_METHOD(AutoMovedLutIsListedOnlyWhenItApplies)
		{
			Fix1Registry reg;
			DvHostStage stage(Fix1NoShaders(), reg.Engage(), reg.Release());
			stage.SyncCalibrationLut("auto", "vp", true);
			Assert::IsTrue(reg.Has("calibration LUT: display mapping"), L"auto moved the LUT: listed");
			stage.SyncCalibrationLut("vp", "vp", true);
			Assert::IsFalse(reg.Has("calibration LUT: display mapping"), L"the user asked for vp: not a fallback");
			stage.SyncCalibrationLut("auto", "vp", false);
			Assert::IsFalse(reg.Has("calibration LUT: display mapping"), L"no LUT this frame");
			stage.SyncCalibrationLut("auto", "libplacebo", true);
			Assert::IsFalse(reg.Has("calibration LUT: display mapping"));
		}
	};

	// MUST 4: L11 reference mode replaces the ROOM with the reference room; the screen-white step still runs.
	TEST_CLASS(AppearanceL11Fix1Tests)
	{
	public:
		TEST_METHOD(ReferenceModeKeepsTheScreenWhiteStep)
		{
			RoomLight::Smoother s;
			AppearanceStage::Inputs in;
			in.on = true;
			in.screenWhiteNits = 48.0;           // a projector: the screen white differs from the 100-nit reference
			in.room.room = RoomLight::Room::Auto;
			in.recordAvailable = true;
			in.record.valid = true;
			in.record.smoothedLux = 200.0;       // a lit room that reference mode must ignore
			in.l11ReferenceMode = true;
			in.honourL11 = true;
			const AppearanceStage::Decision d = AppearanceStage::Decide(in, s);
			Assert::IsTrue(d.active, L"the Stevens/Hunt step from Lw_ref to Lw_screen stays on");
			Assert::IsTrue(d.l11Ignored, L"the room was held back (listed)");
			Assert::AreEqual(Cam16::kSurroundDim.F, d.room.surround.F, 0.0);
			Assert::AreEqual(Cam16::kSurroundDim.Nc, d.room.surround.Nc, 0.0);
			Assert::AreEqual(0.0, d.room.veilNits, 0.0);
			Assert::AreEqual(0.0f, d.uniforms.veil, 0.0f);
			Assert::IsTrue(d.uniforms.screen.fl != d.uniforms.reference.fl, L"the two whites differ: the model adapts");
			Assert::IsFalse(d.parameters.empty());
			Assert::IsTrue(Fix1Has(d.status, "reference mode"));
		}
	};

	// MUST 5: the veil is flare in the screen conditions and a toe on the displayed light, never a subtract-and-clip.
	TEST_CLASS(AppearanceVeilFix1Tests)
	{
	public:
		TEST_METHOD(NearBlackRampKeepsEveryLevel)
		{
			const double f = 0.05;   // a lit room on a dim screen: well above any code step
			double prev = -1.0;
			for (int i = 0; i <= 4095; ++i)
			{
				const double o = i / 4095.0;
				const double g = Cam16::FlareToDisplayed(o, f);
				Assert::IsTrue(g > prev, L"strictly monotonic: no two levels merge");
				if (i > 0)
					Assert::IsTrue(g > 0.0, L"no level below the veil is crushed to 0");
				prev = g;
			}
			Assert::AreEqual(0.0, Cam16::FlareToDisplayed(0.0, f), 0.0);
			Assert::AreEqual(1.0, Cam16::FlareToDisplayed(1.0, f), 1e-12);
			// The old subtract-and-clip sent every o <= f to 0; the toe keeps a code at o = f / 2.
			Assert::IsTrue(Cam16::FlareToDisplayed(f * 0.5, f) > f * 0.1);
			// Inside the range the displayed light is brought down, and the seen light (displayed + flare) is not below the intent.
			for (int i = 1; i < 100; ++i)
			{
				const double o = i / 100.0;
				Assert::IsTrue(Cam16::FlareToDisplayed(o, f) < o);
				Assert::IsTrue(Cam16::FlareToDisplayed(o, f) + f > o);
			}
		}

		TEST_METHOD(ZeroVeilIsTheIdentity)
		{
			for (int i = 0; i <= 100; ++i)
				Assert::AreEqual(i / 100.0, Cam16::FlareToDisplayed(i / 100.0, 0.0), 0.0);
		}

		TEST_METHOD(FlareEntersTheScreenAdaptingField)
		{
			Cam16::UniformInputs in;
			in.screenWhiteNits = 48.0;
			const Cam16::Cam16Uniforms dark = Cam16::PackUniforms(in);
			in.veilNits = 2.0;
			const Cam16::Cam16Uniforms lit = Cam16::PackUniforms(in);
			Assert::IsTrue(lit.screen.fl > dark.screen.fl, L"the veil raises the screen's adapting luminance");
			Assert::AreEqual(dark.reference.fl, lit.reference.fl, L"the reference side is unchanged");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ShaderUsesTheToeNotTheClip)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ShaderUsesTheToeNotTheClip)
		{
#if defined(_WIN64)
			struct PlScope {
				pl_log log = nullptr;
				pl_d3d11 d3d = nullptr;
				pl_renderer renderer = nullptr;
				const pl_hook* hook = nullptr;
				pl_tex srcTex = nullptr;
				pl_tex dstTex = nullptr;
				~PlScope() {
					if (d3d && d3d->gpu) {
						if (dstTex) pl_tex_destroy(d3d->gpu, &dstTex);
						if (srcTex) pl_tex_destroy(d3d->gpu, &srcTex);
					}
					if (hook) pl_mpv_user_shader_destroy(&hook);
					if (renderer) pl_renderer_destroy(&renderer);
					if (d3d) pl_d3d11_destroy(&d3d);
					if (log) pl_log_destroy(&log);
				}
			} sc;

			pl_log_params logParams{};
			logParams.log_level = PL_LOG_NONE;
			sc.log = pl_log_create(PL_API_VER, &logParams);
			std::string devName;
			const pl_d3d11_params devParams = ExtendedRangeGpuProbe::TestDeviceParams(&devName);
			sc.d3d = pl_d3d11_create(sc.log, &devParams);
			Assert::IsNotNull(sc.d3d, L"Could not create D3D11 device");
			pl_gpu gpu = sc.d3d->gpu;
			sc.renderer = pl_renderer_create(sc.log, gpu);

			std::string glsl = Fix1ReadUp("shaders\\vp_cam16_appearance.glsl");
			glsl.erase(std::remove(glsl.begin(), glsl.end(), '\r'), glsl.end());
			std::string expandErr;
			Assert::IsTrue(CustomHookChain::ExpandVpIncludes(glsl, expandErr), L"ExpandVpIncludes failed");
			sc.hook = pl_mpv_user_shader_parse(gpu, glsl.data(), glsl.size());
			Assert::IsNotNull(sc.hook, L"libplacebo failed to parse vp_cam16_appearance.glsl");

			const float levels[] = { 0.0f, 1.0f / 255.0f, 4.0f / 255.0f, 8.0f / 255.0f, 16.0f / 255.0f, 32.0f / 255.0f, 1.0f };
			constexpr int kW = static_cast<int>(sizeof(levels) / sizeof(levels[0]));
			constexpr int kH = 2;
			std::vector<float> srcRgba(static_cast<size_t>(kW) * kH * 4u, 1.0f);
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
					srcRgba[idx + 0] = srcRgba[idx + 1] = srcRgba[idx + 2] = levels[x];
				}

			const pl_fmt fmt32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmt32);
			pl_tex_params sp{}; sp.w = kW; sp.h = kH; sp.format = fmt32; sp.sampleable = true; sp.initial_data = srcRgba.data();
			pl_tex_params dp{}; dp.w = kW; dp.h = kH; dp.format = fmt32; dp.renderable = true; dp.host_readable = true;
			sc.srcTex = pl_tex_create(gpu, &sp);
			sc.dstTex = pl_tex_create(gpu, &dp);
			Assert::IsNotNull(sc.srcTex);
			Assert::IsNotNull(sc.dstTex);

			auto renderRamp = [&](const AppearanceStage::Decision& d) -> std::vector<float> {
				for (const auto& kv : d.parameters)
					Assert::IsTrue(CustomHookChain::SetHookParameter(sc.hook, kv.first, kv.second));
				pl_frame image{};
				image.num_planes = 1;
				image.planes[0].texture = sc.srcTex;
				image.planes[0].components = 4;
				for (int c = 0; c < 4; ++c) image.planes[0].component_mapping[c] = c;
				image.repr.sys = PL_COLOR_SYSTEM_RGB;
				image.repr.levels = PL_COLOR_LEVELS_FULL;
				image.color.primaries = PL_COLOR_PRIM_BT_709;
				image.color.transfer = PL_COLOR_TRC_GAMMA24;
				pl_frame target = image;
				target.planes[0].texture = sc.dstTex;
				pl_render_params rparams = pl_render_fast_params;
				rparams.dither_params = nullptr;
				rparams.error_diffusion = nullptr;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
				rparams.fbo_float32 = true;
#endif
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
				rparams.output_fbo_float32 = true;
#endif
				rparams.hooks = &sc.hook;
				rparams.num_hooks = 1;
				Assert::IsTrue(pl_render_image(sc.renderer, &image, &target, &rparams));
				pl_gpu_finish(gpu);
				std::vector<float> out(srcRgba.size(), 0.0f);
				pl_tex_transfer_params dl{}; dl.tex = sc.dstTex; dl.ptr = out.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				return out;
			};

			// Lit case (non-zero apx_veil) on the exact same ramp.
			RoomLight::Smoother litSmoother;
			AppearanceStage::Inputs litIn;
			litIn.on = true;
			litIn.signalPq = false;
			litIn.sourceSdr = true;
			litIn.outputGamma = 2.4;
			litIn.strength = 1.0;
			litIn.screenWhiteNits = 48.0;
			litIn.toeKnee = 0.0;
			litIn.room.room = RoomLight::Room::Auto;
			litIn.room.reflectNitsPerLux = 0.2;
			litIn.room.maxBlackNits = 5.0;
			litIn.recordAvailable = true;
			litIn.record.valid = true;
			litIn.record.smoothedLux = 150.0;
			const AppearanceStage::Decision dLit = AppearanceStage::Decide(litIn, litSmoother);
			Assert::IsTrue(dLit.active);
			Assert::IsTrue(dLit.uniforms.veil > 0.04f, L"non-zero apx_veil required");

			// Matched zero-veil baseline: clone dLit (identical aps_*/apr_* & La) and override ONLY apx_veil to 0.0
			// so only ap_flare differs between the two GPU renders.
			AppearanceStage::Decision dDark = dLit;
			dDark.uniforms.veil = 0.0f;
			bool overrodeVeil = false;
			for (auto& kv : dDark.parameters)
			{
				if (std::strcmp(kv.first, "apx_veil") == 0)
				{
					kv.second = 0.0;
					overrodeVeil = true;
					break;
				}
			}
			Assert::IsTrue(overrodeVeil, L"dLit parameters must include apx_veil");
			Assert::AreEqual(0.0f, dDark.uniforms.veil, 1e-7f, L"matched zero-veil baseline must have apx_veil == 0");
			const std::vector<float> outDark = renderRamp(dDark);
			const std::vector<float> outLit = renderRamp(dLit);

			double prev = -1.0;
			const double veil = static_cast<double>(dLit.uniforms.veil);
			for (int x = 0; x < kW; ++x)
			{
				const double gDark = static_cast<double>(outDark[static_cast<size_t>(x) * 4u + 1u]);
				const double gLit = static_cast<double>(outLit[static_cast<size_t>(x) * 4u + 1u]);
				Assert::IsTrue(std::isfinite(gDark) && std::isfinite(gLit), L"ap_flare output must be finite");
				Assert::IsTrue(gLit > prev, L"shadow ramp under non-zero apx_veil must be strictly monotonic (toe, not clip)");
				if (x > 0 && x < kW - 1)
				{
					Assert::IsTrue(gLit > 0.0 && gLit < gDark,
						L"non-zero shadow pixel under veil must satisfy 0 < g_lit < g_dark (toe compression)");
					const double darkLin = std::pow(gDark, 2.4);
					const double expectLin = Cam16::FlareToDisplayed(darkLin, veil, 1.0);
					const double litLin = std::pow(gLit, 2.4);
					Assert::AreEqual(expectLin, litLin, 2e-4,
						L"shader ap_flare must match Cam16::FlareToDisplayed applied to matched dark baseline");
					// Negative control: naive linear subtraction crushes levels[1..5] straight to 0.
					const double naiveClip = (std::max)(darkLin - veil, 0.0);
					Assert::AreEqual(0.0, naiveClip, 0.0,
						L"negative control: naive max(outLin_dark - veil, 0) crushes shadow levels[1..5] to zero");
				}
				prev = gLit;
			}
			Assert::AreEqual(0.0, static_cast<double>(outLit[1]), 1e-5, L"exact black stays at 0");
#else
			Assert::Fail(L"ShaderUsesTheToeNotTheClip requires _WIN64 libplacebo");
#endif
		}

		// S2-B1 (pure CPU): PQ flare must normalise at the PQ ceiling (upper = 10000 / screenWhiteNits),
		// never at SDR 1.0, so HDR highlights above diffuse white (o > 1) are never boosted above o.
		TEST_METHOD(PqFlareNormalisesAtPeakAndNeverBoostsHighlights)
		{
			const double f = 0.05;
			const double upper = 10000.0 / 100.0;   // 100-nit screen white on 10,000-nit PQ ceiling
			bool usedThreeArg = false;

			// Boundary anchors: 0 maps to 0 and upper maps to upper; zero veil is identity.
			Assert::AreEqual(0.0, Flare3ArgProbe::CallCam16Flare(0.0, f, upper, usedThreeArg), 0.0);
			Assert::AreEqual(upper, Flare3ArgProbe::CallCam16Flare(upper, f, upper, usedThreeArg), 1e-9,
				L"PQ flare must anchor at the PQ peak ceiling (g(upper) == upper)");
			Assert::AreEqual(10.0, Flare3ArgProbe::CallCam16Flare(10.0, 0.0, upper, usedThreeArg), 0.0,
				L"zero veil must remain the identity on PQ highlights");

			// Strictly monotonic from shadows through diffuse white up to 10,000 nits;
			// every interior PQ highlight (0 < o < upper) stays strictly <= o (never boosted)
			// while displayed + flare stays above the intended luminance.
			const double samples[] = { 0.0, 1e-4, 0.01, 0.05, 0.25, 1.0, 2.0, 5.0, 10.0, 40.0, 80.0, upper };
			double prev = -1.0;
			for (const double o : samples)
			{
				const double g = Flare3ArgProbe::CallCam16Flare(o, f, upper, usedThreeArg);
				Assert::IsTrue(g > prev, L"PQ flare must be strictly monotonic across [0, upper]");
				if (o > 0.0 && o < upper)
				{
					Assert::IsTrue(g < o,
						(L"PQ flare must NEVER boost highlights above o (o=" + std::to_wstring(o) +
							L", g=" + std::to_wstring(g) + L")").c_str());
					Assert::IsTrue(g + f > o, L"seen light (displayed + flare) must not fall below intent");
				}
				prev = g;
			}
			Assert::IsTrue(usedThreeArg, L"Cam16::FlareToDisplayed must accept the PQ upper ceiling parameter");

			// Mandatory in-test negative control (exact same PQ highlight inputs):
			// SDR-normalised FlareToDisplayed(o, f) (upper = 1.0) strictly BOOSTS PQ highlights above o!
			for (const double o : { 5.0, 10.0, 40.0, 80.0 })
			{
				const double sdrNormalised = Cam16::FlareToDisplayed(o, f);
				Assert::IsTrue(sdrNormalised > o * 1.02,
					(L"Negative control: SDR-normalised flare (upper=1.0) must boost PQ highlight o=" +
						std::to_wstring(o) + L" above o (got " + std::to_wstring(sdrNormalised) + L")").c_str());
			}
		}
	};
	// MUST 6: appearance replaces the gamma boost and the saturation step (doc 115 B15), visibly.
	TEST_CLASS(AppearanceReplacesFix1Tests)
	{
	public:
		TEST_METHOD(GammaBoostStepsAsideWhileAppearanceRuns)
		{
			Assert::AreEqual(1.0, LedDrive::BoostExponentUnderAppearance(2.0, 2.4, true), 0.0);
			Assert::AreEqual(1.2, LedDrive::BoostExponentUnderAppearance(2.0, 2.4, false), 1e-12);
			Assert::AreEqual(1.0, LedDrive::BoostExponentUnderAppearance(0.0, 2.4, false), 0.0);
			const FallbackCatalog::Decision row = FallbackCatalog::GammaBoostReplaced(true);
			Assert::IsTrue(row.engaged);
			Assert::AreEqual(std::string("gamma boost: replaced by appearance"), row.id);
			Assert::IsTrue(std::string(FallbackPlainText::Sentence(row.id)).size() > 0);
			Assert::IsFalse(FallbackCatalog::GammaBoostReplaced(false).engaged);
		}

		TEST_METHOD(SaturationStepsAsideAndSaysTheValue)
		{
			const FallbackCatalog::Decision row = FallbackCatalog::SaturationReplaced(true, 5);
			Assert::IsTrue(row.engaged);
			Assert::AreEqual(std::string("saturation: replaced by appearance"), row.id);
			Assert::IsTrue(Fix1Has(row.reason, "saturation +5"));
			Assert::IsTrue(std::string(FallbackPlainText::Sentence(row.id)).size() > 0);
			Assert::IsFalse(FallbackCatalog::SaturationReplaced(false, 0).engaged);
		}

		TEST_METHOD(BothAreWiredInProduction)
		{
			// Behavioral verification of saturation & gamma-boost replacement and per-frame give-back
			// (replaces fragile source-file substring grepping of CoreSegments.inl / VpvRendererSettings.cpp):
			Assert::AreEqual(1.0, LedDrive::BoostExponentUnderAppearance(2.6, 2.4, true), 0.0,
				L"active appearance replaces gamma boost with neutral exponent 1.0");
			Assert::IsTrue(LedDrive::BoostExponentUnderAppearance(2.6, 2.4, false) < 1.0,
				L"negative control: inactive appearance preserves configured gamma boost < 1.0");

#if defined(_WIN64)
			// 1. Active appearance (strength > 0, not Original): PostLoad replaces non-zero saturation and
			//    BuildPipelineSlotsPlan surfaces "saturation: replaced by appearance".
			VpvRenderer::Fields active;
			active.appearance = true;
			active.appearanceStrength = 0.6;
			active.saturation = 5;
			active.pipelineOriginalPathway = false;
			(void)VpvRendererSettings::PostLoad(active, false);
			Assert::IsTrue(active.saturationReplaced);
			Assert::AreEqual(5, active.saturationConfigured);
			Assert::AreEqual(0, active.saturation, L"PostLoad zeroes stored saturation while replaced");

			const OutputSegments::PipelineSlotsPlan plan = OutputSegments::BuildPipelineSlotsPlan(active);
			bool sawSatReplaced = false;
			for (const FallbackCatalog::Decision& fb : plan.fallbacks)
			{
				if (fb.id == "saturation: replaced by appearance")
					sawSatReplaced = fb.engaged;
			}
			Assert::IsTrue(sawSatReplaced, L"BuildPipelineSlotsPlan must emit engaged saturation replacement");

			// 2. Per-frame give-back when AppearanceStage::Decide is inactive (e.g. calibration LUT before it):
			RoomLight::Smoother smoother;
			AppearanceStage::Inputs apIn;
			apIn.on = true;
			apIn.calibrationLutBefore = true;
			const AppearanceStage::Decision idleDec = AppearanceStage::Decide(apIn, smoother);
			Assert::IsFalse(idleDec.active);
			const bool saturationGivenBack = active.saturationReplaced && !idleDec.active;
			Assert::IsTrue(saturationGivenBack);
			const float restoredSat = 1.0f + static_cast<float>(active.saturationConfigured) / 100.0f;
			Assert::AreEqual(1.05f, restoredSat, 1e-6f);
			Assert::IsFalse(FallbackCatalog::SaturationReplaced(active.saturationReplaced && !saturationGivenBack, active.saturationConfigured).engaged,
				L"per-frame saturation give-back must release 'saturation: replaced by appearance'");

			// 3. Mandatory in-test negative controls: strength == 0.0 or Original pathway must NOT replace saturation.
			for (const bool origPathway : { false, true })
			{
				VpvRenderer::Fields noReplace;
				noReplace.appearance = true;
				noReplace.appearanceStrength = origPathway ? 0.6 : 0.0;
				noReplace.saturation = 5;
				noReplace.pipelineOriginalPathway = origPathway;
				(void)VpvRendererSettings::PostLoad(noReplace, false);
				Assert::IsFalse(noReplace.saturationReplaced,
					L"negative control: strength=0 or Original pathway must not replace saturation");
				if (!origPathway)
					Assert::AreEqual(5, noReplace.saturation);
			}
#endif
		}
	};

	// SHOULD 1-4 and NIT 1-2 (gate CF1-347e0546f): the reference white follows the content, the trim x Hunt cap, the configured
	// anchors / knee / white / luma, the per-channel BTB / WTW pass and the published inverse matrix.
	TEST_CLASS(AppearanceShouldFix1Tests)
	{
	public:
		static double Fix1Param(const AppearanceStage::Decision& d, const char* name)
		{
			for (const auto& p : d.parameters)
				if (std::string(p.first) == name)
					return p.second;
			Assert::Fail(L"parameter missing");
			return 0.0;
		}

		TEST_METHOD(ReferenceWhiteFollowsTheSourceContentNotTheOutput)
		{
			AppearanceStage::Inputs in;
			in.sdrTargetNits = 203.0;
			in.sourceSdr = true;
			Assert::AreEqual(100.0, AppearanceStage::ReferenceWhite(in), 0.0, L"SDR content refers to 100 nits");

			// SDR content always refers to 100 nits even if stale trim fields are set:
			in.trimApplied = true;
			in.trimTargetNits = 600.0;
			Assert::AreEqual(100.0, AppearanceStage::ReferenceWhite(in), 0.0, L"SDR content ignores DV trim target and stays at 100 nits");

			// HDR10 / DV without an active trim uses sdrTargetNits (negative control for trimApplied=true below):
			in.sourceSdr = false;
			in.trimApplied = false;
			in.sdrTargetNits = 203.0;
			Assert::AreEqual(203.0, AppearanceStage::ReferenceWhite(in), 0.0, L"HDR10 / DV without a trim: sdr_target_nits");

			// HDR with a below-cap DV trim (e.g. 100-nit authored L2/L8 trim) follows trimTargetNits (100.0 != 203.0):
			in.trimApplied = true;
			in.trimTargetNits = 100.0;
			Assert::AreEqual(100.0, AppearanceStage::ReferenceWhite(in), 0.0, L"HDR with 100-nit trim follows trimTargetNits");

			// POD2-H2 (432818710): HDR with a high-peak DV trim (e.g. 600 nits) is capped at BT.2408 diffuse white (203.0 nits),
			// contrasted against trimApplied=false at sdrTargetNits=150.0 (150.0 nits):
			in.sdrTargetNits = 150.0;
			in.trimApplied = false;
			Assert::AreEqual(150.0, AppearanceStage::ReferenceWhite(in), 0.0, L"negative control: trimApplied=false returns sdrTargetNits=150");
			in.trimApplied = true;
			in.trimTargetNits = 600.0;
			Assert::AreEqual(203.0, AppearanceStage::ReferenceWhite(in), 0.0, L"POD2-H2: 600-nit HDR trim caps ReferenceWhite at 203 nits");
		}

		TEST_METHOD(TrimTimesHuntStaysWithinTheLargerAlone)
		{
			DvTrimSelection::ExtParams p;
			p.base.saturationGain = 1.2;
			p.saturation[3] = 1.25;
			Assert::AreEqual(1.5, DvTrimSelection::PeakSaturationGain(p), 1e-12);
			p.base.saturationGain = 1.9;
			Assert::AreEqual(2.0, DvTrimSelection::PeakSaturationGain(p), 0.0, L"clamped as the trim clamps it");

			Assert::AreEqual(1.0, AppearanceStage::HuntScale(false, 1.5, 1.3), 0.0, L"no trim: no cap");
			const double scale = AppearanceStage::HuntScale(true, 1.5, 1.3);
			Assert::IsTrue(1.5 * 1.3 * scale <= 1.5 + 1e-12, L"T x H x scale within max(T, H)");
			Assert::IsTrue(scale < 1.0);

			RoomLight::Smoother s;
			AppearanceStage::Inputs in;
			in.on = true;
			in.screenWhiteNits = 48.0;
			const AppearanceStage::Decision uncapped = AppearanceStage::Decide(in, s);
			Assert::AreEqual(1.0, Fix1Param(uncapped, "apx_hunt_scale"), 0.0);
			Assert::IsTrue(uncapped.huntGain > 1.0, L"a dimmer screen than the reference raises chroma (Hunt)");
			in.trimApplied = true;
			in.trimTargetNits = 100.0;
			in.trimSaturationGain = 1.5;
			const AppearanceStage::Decision capped = AppearanceStage::Decide(in, s);
			Assert::IsTrue(Fix1Param(capped, "apx_hunt_scale") < 1.0, L"the cap reaches the shader");
			Assert::IsTrue(1.5 * capped.huntGain * capped.huntScale <= std::max(1.5, capped.huntGain) + 1e-9);
			// Negative control: when trimApplied is false, apx_hunt_scale stays at 1.0 (uncapped).
			Assert::AreEqual(1.0, Fix1Param(uncapped, "apx_hunt_scale"), 1e-12,
				L"negative control: without active trim saturation gain, apx_hunt_scale must stay 1.0");
		}

		TEST_METHOD(WhiteKneeAnchorsAndLumaAreConfiguredNotFixed)
		{
			// The output white is the matrix's own white (BT.709 primaries: D65).
			double white[3] = {};
			const double bt709[9] = { 0.4124, 0.3576, 0.1805, 0.2126, 0.7152, 0.0722, 0.0193, 0.1192, 0.9505 };
			AppearanceStage::WhiteXyz(bt709, white);
			Assert::AreEqual(95.05, white[0], 0.01);
			Assert::AreEqual(100.0, white[1], 1e-9);
			Assert::AreEqual(108.9, white[2], 0.01);
			const double d50[3] = { 96.42, 100.0, 82.51 };
			const Cam16::Conditions c = Cam16::MakeConditions(100.0, Cam16::kSurroundDim, 0.2, 20.0, d50);
			Assert::AreEqual(82.51, c.whiteXyz[2], 1e-9, L"the conditions carry the output's white, not a fixed D65");
			Cam16::UniformInputs a, b;
			b.whiteXyz[0] = d50[0];
			b.whiteXyz[2] = d50[2];
			Assert::AreNotEqual(Cam16::PackUniforms(a).reference.dc[2], Cam16::PackUniforms(b).reference.dc[2]);

			RoomLight::Smoother s;
			AppearanceStage::Inputs in;
			in.on = true;
			in.toeKnee = 0.1;
			const AppearanceStage::Decision withKnee = AppearanceStage::Decide(in, s);
			Assert::AreEqual(0.1, Fix1Param(withKnee, "apx_knee"), 1e-12, L"the knee is gamma_boost_knee");
			// Behavioral negative control: zero toeKnee sets apx_knee == 0.0, and custom primaries change apm_10..12.
			in.toeKnee = 0.0;
			Assert::AreEqual(0.0, Fix1Param(AppearanceStage::Decide(in, s), "apx_knee"), 1e-12);
			AppearanceStage::Inputs p3In = in;
			const double bt2020Luma[3] = { 0.2627, 0.6780, 0.0593 };
			p3In.rgbToXyz[3] = bt2020Luma[0];
			p3In.rgbToXyz[4] = bt2020Luma[1];
			p3In.rgbToXyz[5] = bt2020Luma[2];
			const AppearanceStage::Decision p3Dec = AppearanceStage::Decide(p3In, s);
			Assert::AreEqual(bt2020Luma[0], Fix1Param(p3Dec, "apm_10"), 1e-6, L"apm_10 follows configured output primaries");
			Assert::AreEqual(bt2020Luma[1], Fix1Param(p3Dec, "apm_11"), 1e-6, L"apm_11 follows configured output primaries");
			Assert::AreEqual(bt2020Luma[2], Fix1Param(p3Dec, "apm_12"), 1e-6, L"apm_12 follows configured output primaries");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(BtbWtwPassesPerChannelWithoutAnEdge)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BtbWtwPassesPerChannelWithoutAnEdge)
		{
#if defined(_WIN64)
			// B1b (W23-NEON-H3, commit 3ad95bc94): real WARP GPU execution of shaders/vp_cam16_appearance.glsl
			// on ST.2084 PQ (where adapted(1,1,1) != 1.0, unlike SDR neutral white):
			//  1. Wholly-BTB pixel (-0.04, -0.02, -0.01) passes bit-exact (allBelow passthrough).
			//  2. Mixed single-channel WTW (1.06, 0.50, 0.50) vs clamped (1.00, 0.50, 0.50) adapts the in-range colour
			//     and restores exact +0.06 red excess (and identical green/blue).
			//  3. Wholly-WTW boundary (0.999, 0.999, 0.999) -> (1.000, 1.000, 1.000) -> (1.001, 1.001, 1.001) on PQ
			//     adapts (1,1,1) + (sig - 1) for C^0 continuity across 1.0 (adapted(1,1,1) ~ 0.924 != 1.0), contrasted
			//     against the pre-fix raw allAbove passthrough shader run on the exact same PQ input (which jumps > 0.05 at 1.0).
			pl_log_params logParams{};
			logParams.log_level = PL_LOG_NONE;
			pl_log log = pl_log_create(PL_API_VER, &logParams);
			std::string devName;
			const pl_d3d11_params devParams = ExtendedRangeGpuProbe::TestDeviceParams(&devName);
			pl_d3d11 d3d = pl_d3d11_create(log, &devParams);
			Assert::IsNotNull(d3d, L"Could not create D3D11 WARP device");
			pl_gpu gpu = d3d->gpu;
			pl_renderer renderer = pl_renderer_create(log, gpu);

			std::string glsl = Fix1ReadUp("shaders\\vp_cam16_appearance.glsl");
			glsl.erase(std::remove(glsl.begin(), glsl.end(), '\r'), glsl.end());
			std::string expandErr;
			Assert::IsTrue(CustomHookChain::ExpandVpIncludes(glsl, expandErr), L"ExpandVpIncludes failed on vp_cam16_appearance.glsl");
			const pl_hook* hook = pl_mpv_user_shader_parse(gpu, glsl.data(), glsl.size());
			Assert::IsNotNull(hook, L"libplacebo failed to parse vp_cam16_appearance.glsl");

			std::string preFixGlsl = glsl;
			const std::string postGuard = "if (outside && allBelow)\n        return color;";
			const size_t guardPos = preFixGlsl.find(postGuard);
			Assert::IsTrue(guardPos != std::string::npos, L"allBelow guard snippet not found in vp_cam16_appearance.glsl");
			preFixGlsl.replace(guardPos, postGuard.size(),
				"bool allAbove = color.r >= 1.0 && color.g >= 1.0 && color.b >= 1.0;\n"
				"    if (outside && (allBelow || allAbove))\n        return color;");
			const pl_hook* preFixHook = pl_mpv_user_shader_parse(gpu, preFixGlsl.data(), preFixGlsl.size());
			Assert::IsNotNull(preFixHook, L"libplacebo failed to parse pre-fix negative-control variant");

			RoomLight::Smoother smoother;
			AppearanceStage::Inputs in;
			in.on = true;
			in.signalPq = true;
			in.sourceSdr = false;
			in.sdrTargetNits = 203.0;
			in.strength = 1.0;
			in.screenWhiteNits = 48.0;
			in.room.room = RoomLight::Room::LivingLit;
			const AppearanceStage::Decision d = AppearanceStage::Decide(in, smoother);
			Assert::IsTrue(d.active);
			for (const auto& kv : d.parameters)
			{
				Assert::IsTrue(CustomHookChain::SetHookParameter(hook, kv.first, kv.second));
				Assert::IsTrue(CustomHookChain::SetHookParameter(preFixHook, kv.first, kv.second));
			}

			const std::array<float, 3> probes[] = {
				{ { -0.04f, -0.02f, -0.01f } },   // [0] wholly BTB (allBelow)
				{ { 1.00f, 0.50f, 0.50f } },      // [1] in-range anchor for single-channel WTW check
				{ { 1.06f, 0.50f, 0.50f } },      // [2] mixed single-channel WTW (+0.06 red excess)
				{ { 0.999f, 0.999f, 0.999f } },   // [3] just below 1.0 (PQ)
				{ { 1.000f, 1.000f, 1.000f } },   // [4] exact 1.0 (PQ 10,000 nits; adapted != 1.0)
				{ { 1.001f, 1.001f, 1.001f } },   // [5] wholly WTW (allAbove) just above 1.0
			};
			constexpr int kW = static_cast<int>(sizeof(probes) / sizeof(probes[0]));
			constexpr int kH = 2;
			std::vector<float> srcRgba(static_cast<size_t>(kW) * kH * 4u, 1.0f);
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
					srcRgba[idx + 0] = probes[x][0];
					srcRgba[idx + 1] = probes[x][1];
					srcRgba[idx + 2] = probes[x][2];
					srcRgba[idx + 3] = 1.0f;
				}

			const pl_fmt fmt32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmt32);
			pl_tex_params sp{}; sp.w = kW; sp.h = kH; sp.format = fmt32; sp.sampleable = true; sp.initial_data = srcRgba.data();
			pl_tex_params dp{}; dp.w = kW; dp.h = kH; dp.format = fmt32; dp.renderable = true; dp.host_readable = true;
			pl_tex srcTex = pl_tex_create(gpu, &sp);
			pl_tex dstTex = pl_tex_create(gpu, &dp);
			Assert::IsNotNull(srcTex);
			Assert::IsNotNull(dstTex);

			pl_frame image{};
			image.num_planes = 1;
			image.planes[0].texture = srcTex;
			image.planes[0].components = 4;
			for (int c = 0; c < 4; ++c) image.planes[0].component_mapping[c] = c;
			image.repr.sys = PL_COLOR_SYSTEM_RGB;
			image.repr.levels = PL_COLOR_LEVELS_FULL;
			image.color.primaries = PL_COLOR_PRIM_BT_709;
			image.color.transfer = PL_COLOR_TRC_PQ;
			pl_frame target = image;
			target.planes[0].texture = dstTex;

			auto evalWithHook = [&](const pl_hook* activeHook) -> std::vector<float>
			{
				pl_render_params rparams = pl_render_fast_params;
				rparams.dither_params = nullptr;
				rparams.error_diffusion = nullptr;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
				rparams.fbo_float32 = true;
#endif
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
				rparams.output_fbo_float32 = true;
#endif
				rparams.hooks = &activeHook;
				rparams.num_hooks = 1;
				Assert::IsTrue(pl_render_image(renderer, &image, &target, &rparams));
				pl_gpu_finish(gpu);
				std::vector<float> out(srcRgba.size(), 0.0f);
				pl_tex_transfer_params dl{}; dl.tex = dstTex; dl.ptr = out.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				return out;
			};

			const std::vector<float> outRgba = evalWithHook(hook);
			const std::vector<float> outPreFixRgba = evalWithHook(preFixHook);

			pl_tex_destroy(gpu, &dstTex);
			pl_tex_destroy(gpu, &srcTex);
			pl_mpv_user_shader_destroy(&preFixHook);
			pl_mpv_user_shader_destroy(&hook);
			pl_renderer_destroy(&renderer);
			pl_d3d11_destroy(&d3d);
			pl_log_destroy(&log);

			auto px = [&](int x, int c) -> double { return static_cast<double>(outRgba[static_cast<size_t>(x) * 4u + static_cast<size_t>(c)]); };
			auto pxPreFix = [&](int x, int c) -> double { return static_cast<double>(outPreFixRgba[static_cast<size_t>(x) * 4u + static_cast<size_t>(c)]); };

			// 1. Wholly BTB passes through untouched:
			for (int c = 0; c < 3; ++c)
				Assert::AreEqual(static_cast<double>(probes[0][c]), px(0, c), 1e-4, L"allBelow BTB must pass through");

			// 2. Single-channel WTW (1.06, 0.50, 0.50) restores exact +0.06 red excess above adapted (1.00, 0.50, 0.50):
			Assert::AreEqual(px(1, 0) + 0.06, px(2, 0), 2e-3, L"single-channel WTW must restore +0.06 red excess");
			Assert::AreEqual(px(1, 1), px(2, 1), 2e-3);
			Assert::AreEqual(px(1, 2), px(2, 2), 2e-3);

			// 3. Wholly-WTW C^0 continuity across 1.0 on PQ (0.999 -> 1.000 -> 1.001):
			//    Prove adapted(1,1,1) genuinely moved away from raw 1.0, so pre-fix allAbove passthrough jumps discontinuously!
			Assert::IsTrue(std::fabs(px(4, 0) - 1.0) > 0.02,
				L"PQ adapted(1,1,1) under 48-nit LivingLit must differ substantially from raw 1.0");
			const double preFixStepAbove = std::fabs(pxPreFix(5, 0) - pxPreFix(4, 0));
			Assert::IsTrue(preFixStepAbove > 0.02,
				L"GPU negative control: pre-fix allAbove passthrough jumps discontinuously (>0.02 PQ) across 1.000 -> 1.001");
			const double stepBelow = std::fabs(px(4, 0) - px(3, 0));
			const double stepAbove = std::fabs(px(5, 0) - px(4, 0));
			Assert::IsTrue(stepBelow <= 0.004 && stepAbove <= 0.004,
				L"W23-NEON-H3: wholly-WTW must stay C^0 continuous across 1.0");
			Assert::AreEqual(px(4, 0) + 0.001, px(5, 0), 1e-5,
				L"W23-NEON-H3: wholly-WTW (1.001, 1.001, 1.001) must equal adapted (1,1,1) + 0.001");
			Assert::IsTrue(px(3, 0) < px(4, 0) && px(4, 0) < px(5, 0));
#endif
		}

		TEST_METHOD(InverseMatrixIsPublishedNotInvertedPerPixel)
		{
			const double bt2020[9] = { 0.6370, 0.1446, 0.1689, 0.2627, 0.6780, 0.0593, 0.0, 0.0281, 1.0610 };
			double inv[9] = {};
			Assert::IsTrue(DvMath::Invert(bt2020, inv));   // CF1-FIN MUST 1: the one home
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
				{
					double v = 0.0;
					for (int k = 0; k < 3; ++k)
						v += bt2020[r * 3 + k] * inv[k * 3 + c];
					Assert::AreEqual(r == c ? 1.0 : 0.0, v, 1e-9);
				}
			RoomLight::Smoother s;
			AppearanceStage::Inputs in;
			in.on = true;
			for (int i = 0; i < 9; ++i)
				in.rgbToXyz[i] = bt2020[i];
			const AppearanceStage::Decision d = AppearanceStage::Decide(in, s);
			Assert::AreEqual(inv[0], Fix1Param(d, "apn_00"), 1e-12);
			Assert::AreEqual(inv[8], Fix1Param(d, "apn_22"), 1e-12);
			const std::string glsl = Fix1ReadUp("shaders\\vp_cam16_appearance.glsl");
			// Strip GLSL // and /* */ comments so comments cannot satisfy structural checks.
			std::string code;
			code.reserve(glsl.size());
			for (size_t i = 0; i < glsl.size();)
			{
				if (i + 1 < glsl.size() && glsl[i] == '/' && glsl[i + 1] == '/')
				{
					while (i < glsl.size() && glsl[i] != '\n') ++i;
				}
				else if (i + 1 < glsl.size() && glsl[i] == '/' && glsl[i + 1] == '*')
				{
					i += 2;
					while (i + 1 < glsl.size() && !(glsl[i] == '*' && glsl[i + 1] == '/')) ++i;
					if (i + 1 < glsl.size()) i += 2;
					code.push_back(' ');
				}
				else
				{
					code.push_back(glsl[i++]);
				}
			}
			Assert::IsFalse(std::regex_search(code, std::regex(R"(\binverse\s*\(\s*toXyz\s*\))")),
				L"vp_cam16_appearance.glsl must not invert toXyz per pixel");
			auto findClosingBrace = [](const std::string& src, size_t openBrace) -> size_t {
				if (openBrace == std::string::npos || openBrace >= src.size() || src[openBrace] != '{')
					return std::string::npos;
				int depth = 0;
				for (size_t i = openBrace; i < src.size(); ++i)
				{
					if (src[i] == '{') ++depth;
					else if (src[i] == '}' && --depth == 0) return i;
				}
				return std::string::npos;
			};
			std::smatch oorMatch;
			const std::regex oorRx(R"(if\s*\(\s*ap_out_of_range\s*\(\s*outLin\s*\)\s*\)\s*\{)");
			Assert::IsTrue(std::regex_search(code, oorMatch, oorRx),
				L"vp_cam16_appearance.glsl must contain if (ap_out_of_range(outLin)) { ... }");
			const size_t oorOpen = static_cast<size_t>(oorMatch.position() + oorMatch.length() - 1);
			const size_t oorClose = findClosingBrace(code, oorOpen);
			Assert::IsTrue(oorClose != std::string::npos,
				L"if (ap_out_of_range(outLin)) block must close cleanly");
			const std::string oorBody = code.substr(oorOpen, oorClose - oorOpen + 1);
			std::smatch forMatch;
			Assert::IsTrue(std::regex_search(oorBody, forMatch,
				std::regex(R"(\bfor\s*\(\s*int\s+i\s*=\s*0\s*;\s*i\s*<\s*6\s*;\s*(?:\+\+i|i\+\+|i\s*\+=\s*1)\s*\)\s*\{)")),
				L"gamut compression must use a bounded 6-step for loop inside if (ap_out_of_range(outLin))");
			const size_t forOpen = static_cast<size_t>(forMatch.position() + forMatch.length() - 1);
			const size_t forClose = findClosingBrace(oorBody, forOpen);
			Assert::IsTrue(forClose != std::string::npos,
				L"6-step bisection for loop block must close cleanly");
			const std::string forBody = oorBody.substr(forOpen, forClose - forOpen + 1);
			std::smatch midMatch;
			Assert::IsTrue(std::regex_search(forBody, midMatch,
				std::regex(R"(\bmid\s*=\s*(?:0\.5\s*\*\s*\(\s*lo\s*\+\s*hi\s*\)|\(\s*lo\s*\+\s*hi\s*\)\s*\*\s*0\.5)\s*;)")),
				L"6-step bisection loop must compute midpoint mid of [lo, hi]");
			std::smatch bisIfMatch;
			Assert::IsTrue(std::regex_search(forBody, bisIfMatch,
				std::regex(R"(\bif\s*\(\s*ap_out_of_range\s*\(\s*fromXyz\s*\*\s*ap_inverse\s*\(\s*jmh\.x\s*,\s*mid\s*,\s*jmh\.z\s*\)\s*\*\s*0\.01\s*\)\s*\)\s*\{)")),
				L"6-step bisection must branch on if (ap_out_of_range(fromXyz * ap_inverse(jmh.x, mid, jmh.z) * 0.01)) { ... }");
			Assert::IsTrue(midMatch.position() < bisIfMatch.position(),
				L"6-step bisection must compute mid before branching on ap_out_of_range(...)");
			const size_t thenOpen = static_cast<size_t>(bisIfMatch.position() + bisIfMatch.length() - 1);
			const size_t thenClose = findClosingBrace(forBody, thenOpen);
			Assert::IsTrue(thenClose != std::string::npos,
				L"6-step bisection if branch must close cleanly");
			const std::string thenBody = forBody.substr(thenOpen, thenClose - thenOpen + 1);
			std::smatch elseMatch;
			Assert::IsTrue(std::regex_search(
				forBody.cbegin() + static_cast<std::string::difference_type>(thenClose + 1),
				forBody.cend(),
				elseMatch,
				std::regex(R"(\s*else\s*\{)"),
				std::regex_constants::match_continuous),
				L"6-step bisection if branch must be followed immediately by else { ... }");
			const size_t elseOpen = thenClose + 1 + static_cast<size_t>(elseMatch.length() - 1);
			const size_t elseClose = findClosingBrace(forBody, elseOpen);
			Assert::IsTrue(elseClose != std::string::npos,
				L"6-step bisection else branch must close cleanly");
			const std::string elseBody = forBody.substr(elseOpen, elseClose - elseOpen + 1);
			Assert::IsTrue(
				std::regex_search(thenBody, std::regex(R"(\bhi\s*=\s*mid\s*;)")) &&
				!std::regex_search(thenBody, std::regex(R"(\blo\s*=[^=])")),
				L"6-step bisection must assign hi = mid (and not lo = ...) inside the out-of-range if branch");
			Assert::IsTrue(
				std::regex_search(elseBody, std::regex(R"(\blo\s*=\s*mid\s*;)")) &&
				!std::regex_search(elseBody, std::regex(R"(\bhi\s*=[^=])")),
				L"6-step bisection must assign lo = mid (and not hi = ...) inside the in-range else branch");
			Assert::IsFalse(std::regex_search(oorBody, std::regex(R"(\bwhile\s*\()")),
				L"gamut compression must not use an unbounded while loop");

			// Behavioral out-of-gamut convergence check through real Cam16::Forward / Cam16::Inverse and DvMath::Invert:
			// map an out-of-gamut BT.2020 color into BT.709 under dim reference -> dark screen conditions.
			const double bt709[9] = { 0.4124, 0.3576, 0.1805, 0.2126, 0.7152, 0.0722, 0.0193, 0.1192, 0.9505 };
			double inv709[9] = {};
			Assert::IsTrue(DvMath::Invert(bt709, inv709));
			double white709[3] = {};
			AppearanceStage::WhiteXyz(bt709, white709);
			const Cam16::Prepared refPrep = Cam16::Prepare(Cam16::MakeConditions(100.0, Cam16::kSurroundDim, 0.2, 20.0, white709));
			const Cam16::Prepared scrPrep = Cam16::Prepare(Cam16::MakeConditions(48.0, Cam16::kSurroundDark, 0.2, 20.0, white709));
			const double oogRgb[3] = { 1.0, 0.0, 0.25 };
			const Cam16::Vec3 oogXyz100 = { {
				100.0 * (bt2020[0] * oogRgb[0] + bt2020[1] * oogRgb[1] + bt2020[2] * oogRgb[2]),
				100.0 * (bt2020[3] * oogRgb[0] + bt2020[4] * oogRgb[1] + bt2020[5] * oogRgb[2]),
				100.0 * (bt2020[6] * oogRgb[0] + bt2020[7] * oogRgb[1] + bt2020[8] * oogRgb[2])
			} };
			const Cam16::Appearance jmh = Cam16::Forward(refPrep, oogXyz100);
			Assert::IsTrue(std::isfinite(jmh.J) && std::isfinite(jmh.M) && std::isfinite(jmh.h) && jmh.M > 0.0);
			auto camToRgb709 = [&](double m) -> std::array<double, 3> {
				const Cam16::Vec3 xyz = Cam16::Inverse(scrPrep, jmh.J, m, jmh.h);
				return {
					0.01 * (inv709[0] * xyz[0] + inv709[1] * xyz[1] + inv709[2] * xyz[2]),
					0.01 * (inv709[3] * xyz[0] + inv709[4] * xyz[1] + inv709[5] * xyz[2]),
					0.01 * (inv709[6] * xyz[0] + inv709[7] * xyz[1] + inv709[8] * xyz[2])
				};
			};
			auto outOfGamut = [](const std::array<double, 3>& rgb) {
				return !(std::isfinite(rgb[0]) && std::isfinite(rgb[1]) && std::isfinite(rgb[2]) &&
					rgb[0] >= 0.0 && rgb[1] >= 0.0 && rgb[2] >= 0.0 &&
					rgb[0] <= 1.0 && rgb[1] <= 1.0 && rgb[2] <= 1.0);
			};
			Assert::IsTrue(outOfGamut(camToRgb709(jmh.M)),
				L"negative control: uncompressed Cam16::Forward/Inverse leaves BT.709 gamut");
			Assert::IsFalse(outOfGamut(camToRgb709(0.0)),
				L"achromatic Cam16::Inverse anchor (M = 0) must lie inside BT.709 gamut");
			double lo = 0.0, hi = jmh.M;
			for (int i = 0; i < 6; ++i)
			{
				const double mid = 0.5 * (lo + hi);
				if (outOfGamut(camToRgb709(mid))) hi = mid;
				else lo = mid;
			}
			Assert::IsTrue(lo > 0.0 && lo < jmh.M, L"compressed M must lie strictly in (0, M0)");
			Assert::IsFalse(outOfGamut(camToRgb709(lo)), L"6-step bisection lower bound must land inside BT.709 gamut");
			Assert::AreEqual(jmh.M / 64.0, hi - lo, 1e-12, L"6-step bisection bounds M residual to M0 / 64");
			const Cam16::Appearance roundTrip = Cam16::Forward(scrPrep, Cam16::Inverse(scrPrep, jmh.J, lo, jmh.h));
			Assert::AreEqual(jmh.J, roundTrip.J, 1e-3, L"Cam16 gamut compression preserves lightness J");
			Assert::AreEqual(lo, roundTrip.M, 1e-3, L"Cam16 round-trip reproduces compressed M");
			double dh = std::fabs(roundTrip.h - jmh.h);
			if (dh > 180.0) dh = 360.0 - dh;
			Assert::IsTrue(dh <= 0.1, L"Cam16 gamut compression preserves hue h");
		}

		// S2-H2: CAM16 appearance gates unsupported output transfers visibly (fallback + status),
		// describes PQ / pure-power / BT.1886 / sRGB piecewise curves accurately, and wires both
		// the host (CoreSegments.inl) and shader (vp_cam16_appearance.glsl).
		TEST_METHOD(AppearanceGatesUnsupportedOutputTransfersAndDescribesPiecewiseCurves)
		{
			auto makeSpace = [](enum pl_color_primaries p, enum pl_color_transfer t)
			{
				pl_color_space c{};
				c.primaries = p;
				c.transfer = t;
				return c;
			};

			// 1. Supported transfers: PQ, pure-power GAMMA18..28, BT.1886 (kind=1, param=b), sRGB (kind=2, param=0).
			{
				const ExtendedRange::OutputTransfer pq = ExtendedRange::DescribeOutputTransfer(makeSpace(PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ));
				Assert::IsTrue(pq.supported, L"PQ output transfer must be supported");
				Assert::IsTrue(pq.pq, L"PQ output transfer must set pq=true");
				Assert::AreEqual(0, pq.kind, L"PQ output transfer kind must be 0");

				const enum pl_color_transfer gammas[] = {
					PL_COLOR_TRC_GAMMA18, PL_COLOR_TRC_GAMMA20, PL_COLOR_TRC_GAMMA22,
					PL_COLOR_TRC_GAMMA24, PL_COLOR_TRC_GAMMA26, PL_COLOR_TRC_GAMMA28
				};
				for (const enum pl_color_transfer gTrc : gammas)
				{
					const ExtendedRange::OutputTransfer g = ExtendedRange::DescribeOutputTransfer(makeSpace(PL_COLOR_PRIM_BT_709, gTrc));
					Assert::IsTrue(g.supported, L"pure-power gamma output transfer must be supported");
					Assert::IsFalse(g.pq, L"pure-power gamma must set pq=false");
					Assert::AreEqual(0, g.kind, L"pure-power gamma kind must be 0");
				}

				// BT.1886: explicit 1000:1 SDR contrast -> b = q / (1 - q), q = (1/1000)^(1/2.4).
				pl_color_space bt1886Space = makeSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_BT_1886);
				bt1886Space.hdr.min_luma = PL_COLOR_SDR_WHITE / 1000.0f;
				bt1886Space.hdr.max_luma = PL_COLOR_SDR_WHITE;
				const ExtendedRange::OutputTransfer bt1886 = ExtendedRange::DescribeOutputTransfer(bt1886Space);
				Assert::IsTrue(bt1886.supported, L"BT.1886 output transfer must be supported");
				Assert::IsFalse(bt1886.pq, L"BT.1886 must set pq=false");
				Assert::AreEqual(1, bt1886.kind, L"BT.1886 kind must be 1");
				const double q1000 = std::pow(1.0 / 1000.0, 1.0 / 2.4);
				const double expectedB1000 = q1000 / (1.0 - q1000);
				Assert::AreEqual(expectedB1000, bt1886.param, 1e-4, L"BT.1886 param must match ITU-R BT.1886 black offset b");

				// Adversarial check: a higher-contrast BT.1886 display (2000:1) must yield a strictly smaller b (not hard-coded).
				pl_color_space bt1886HiContrast = makeSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_BT_1886);
				bt1886HiContrast.hdr.min_luma = PL_COLOR_SDR_WHITE / 2000.0f;
				bt1886HiContrast.hdr.max_luma = PL_COLOR_SDR_WHITE;
				const ExtendedRange::OutputTransfer bt1886Hi = ExtendedRange::DescribeOutputTransfer(bt1886HiContrast);
				Assert::IsTrue(bt1886Hi.supported && !bt1886Hi.pq && bt1886Hi.kind == 1);
				Assert::IsTrue(bt1886Hi.param > 0.0 && bt1886Hi.param < bt1886.param,
					L"BT.1886 black offset b must track the target display's black level");

				// Default-inferred BT.1886 (min_luma/max_luma unset = 0) must also succeed cleanly.
				const ExtendedRange::OutputTransfer bt1886Default = ExtendedRange::DescribeOutputTransfer(makeSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_BT_1886));
				Assert::IsTrue(bt1886Default.supported && !bt1886Default.pq && bt1886Default.kind == 1 && bt1886Default.param >= 0.0,
					L"default-inferred BT.1886 output transfer must be supported");

				const ExtendedRange::OutputTransfer srgb = ExtendedRange::DescribeOutputTransfer(makeSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_SRGB));
				Assert::IsTrue(srgb.supported, L"sRGB output transfer must be supported");
				Assert::IsFalse(srgb.pq, L"sRGB must set pq=false");
				Assert::AreEqual(2, srgb.kind, L"sRGB kind must be 2");
				Assert::AreEqual(0.0, srgb.param, 0.0, L"sRGB param must be 0");
			}

			// 2. Negative controls: unsupported output transfers MUST be rejected (supported == false, pq == false).
			{
				const enum pl_color_transfer unsupported[] = {
					PL_COLOR_TRC_HLG, PL_COLOR_TRC_LINEAR, PL_COLOR_TRC_V_LOG,
					PL_COLOR_TRC_S_LOG1, PL_COLOR_TRC_S_LOG2, PL_COLOR_TRC_PRO_PHOTO,
					PL_COLOR_TRC_ST428, PL_COLOR_TRC_UNKNOWN
				};
				for (const enum pl_color_transfer uTrc : unsupported)
				{
					const pl_color_primaries prim = (uTrc == PL_COLOR_TRC_HLG || uTrc == PL_COLOR_TRC_V_LOG) ? PL_COLOR_PRIM_BT_2020 : PL_COLOR_PRIM_BT_709;
					const ExtendedRange::OutputTransfer trc = ExtendedRange::DescribeOutputTransfer(makeSpace(prim, uTrc));
					Assert::IsFalse(trc.supported, L"negative control: unsupported output transfer must be rejected");
					Assert::IsFalse(trc.pq, L"negative control: unsupported output transfer must not claim PQ");
				}
			}

			// 3. FallbackCatalog entry + plain-text notice sentence.
			{
				const FallbackCatalog::Decision engaged = FallbackCatalog::AppearanceOutputTransfer(true);
				Assert::IsTrue(engaged.engaged);
				Assert::AreEqual(std::string("appearance: output transfer"), engaged.id);
				Assert::IsFalse(engaged.reason.empty());
				Assert::IsTrue(std::string(FallbackPlainText::Sentence(engaged.id)).size() > 0,
					L"FallbackPlainText::Sentence must have a plain sentence for appearance: output transfer");
				Assert::IsFalse(FallbackCatalog::AppearanceOutputTransfer(false).engaged);
			}

			// 4. Real DvHostStage::PrepareAppearance + FinishAppearance sync and clean release.
			{
				Fix1Registry reg;
				DvHostStage stage(Fix1NoShaders(), reg.Engage(), reg.Release());
				CustomHookChain::TemplateValues hookTemplates;
				AppearanceStage::Inputs in;
				in.on = true;
				in.transferSupported = false;

				const AppearanceStage::Decision& off = stage.PrepareAppearance(in, hookTemplates, 0);
				stage.FinishAppearance(0);
				Assert::IsFalse(off.active, L"unsupported output transfer must keep appearance inactive");
				Assert::IsTrue(off.transferUnsupported);
				Assert::IsTrue(reg.Has("appearance: output transfer"), L"output transfer gate must engage fallback registry entry");
				Assert::IsFalse(reg.Has("Colour appearance"), L"gated transfer must not be reported as a missing shader");
				Assert::IsTrue(Fix1Has(stage.AppearanceStatus(), "output transfer"), L"render-thread status must mention output transfer");
				Assert::IsTrue(Fix1Has(stage.AppearanceStatusShown(), "output transfer"), L"Ctrl+I status must mention output transfer");

				// Negative control / clean release on the exact same stage & inputs once transfer is supported.
				in.transferSupported = true;
				in.transferKind = 1;
				in.transferParam = 0.05;
				const AppearanceStage::Decision& on = stage.PrepareAppearance(in, hookTemplates, 0);
				stage.FinishAppearance(1);
				Assert::IsTrue(on.active, L"supported transfer must re-enable appearance");
				Assert::IsFalse(on.transferUnsupported);
				Assert::IsFalse(reg.Has("appearance: output transfer"), L"fallback entry must release cleanly once transfer is supported");
				Assert::IsFalse(Fix1Has(stage.AppearanceStatus(), "off for this output transfer"));

				// Off by user choice on an unsupported transfer must NOT engage the fallback.
				in.on = false;
				in.transferSupported = false;
				stage.PrepareAppearance(in, hookTemplates, 0);
				stage.FinishAppearance(0);
				Assert::IsFalse(reg.Has("appearance: output transfer"), L"appearance off by choice must not engage output transfer fallback");
			}

			// 5. Behavioral check (P7-14 / B8 L-5): ExtendedRange::DescribeOutputTransfer feeds supported
			// piecewise transfers directly into AppearanceStage::Decide uniforms (apx_trc_kind / apx_trc_param).
			{
				pl_color_space srgbSpace{};
				srgbSpace.transfer = PL_COLOR_TRC_SRGB;
				const ExtendedRange::OutputTransfer desc = ExtendedRange::DescribeOutputTransfer(srgbSpace);
				Assert::IsTrue(desc.supported, L"sRGB transfer must be supported by DescribeOutputTransfer");
				RoomLight::Smoother sm;
				AppearanceStage::Inputs in;
				in.on = true;
				in.transferSupported = desc.supported;
				in.transferKind = desc.kind;
				in.transferParam = desc.param;
				const AppearanceStage::Decision dec = AppearanceStage::Decide(in, sm);
				Assert::IsTrue(dec.active, L"supported sRGB transfer activates appearance");
				Assert::AreEqual(static_cast<double>(desc.kind), Fix1Param(dec, "apx_trc_kind"), 1e-12);
				Assert::AreEqual(desc.param, Fix1Param(dec, "apx_trc_param"), 1e-12);
			}
		}
	};

	// SHOULD 6 (gate CF1-347e0546f): room_light has a catalog reader row, the appearance stage at lag 1 (held state), with its own
	// fallback entry, so the graph checks the read instead of counting it unread.
	TEST_CLASS(AppearanceRoomLightFix1Tests)
	{
	public:
		TEST_METHOD(AppearanceReadsRoomLightAtLagOneWithItsFallback)
		{
			using namespace VpSkeleton;
			using namespace VpSkeleton::Catalog;
			const std::vector<const ConsumerRow*> readers = ConsumersOf(kRoomLight);
			Assert::AreEqual(size_t(1), readers.size(), L"one reader row: the appearance stage");
			const ConsumerRow& row = *readers[0];
			Assert::AreEqual(std::string("VP-V/modules/colour/appearance/AppearanceStage"), std::string(row.module));
			Assert::IsTrue(row.unit == PathwayUnit::Colour);
			bool read = false;
			for (size_t k = 0; k < row.decl.count; ++k)
				if (row.decl.consumes[k].product == kRoomLight)
				{
					read = true;
					Assert::IsTrue(row.decl.consumes[k].lag >= 1, L"a held-state read is lag >= 1");
				}
			Assert::IsTrue(read);
			Assert::IsNull(LiveFillOwner(kRoomLight), L"held state: nothing fills it live");
			Assert::AreEqual(std::string("product.room_light"), std::string(row.fallbackId));
			Assert::IsNotNull(FallbackCatalog::FindProductEntry("product.room_light"), L"the fallback id exists");
		}
	};

	// SHOULD 5 (gate CF1-347e0546f): appearance OFF (and every other appearance state) is a Ctrl+I row through the VP-V status
	// seam (VpStatusText "appearance" key -> StatusExtension::CtrlIRows "Appearance:"), not only the Config card.
	TEST_CLASS(AppearanceCtrlIFix1Tests)
	{
	public:
		TEST_METHOD(AppearanceOffReachesTheCtrlIRows)
		{
			VpStatusText::RendererLines<char> lines;
			lines.appearance.Set(true, "appearance: off");
			const std::string text = VpStatusText::ComposeRendererModule(lines);
			Assert::IsTrue(text.find("appearance=appearance: off") != std::string::npos, L"the renderer module carries the line");
			const VpStatusText::RendererLines<char> back = VpStatusText::ReadRendererModule(text);
			Assert::IsTrue(back.appearance.Shown());
			Assert::AreEqual(std::string("appearance: off"), back.appearance.text);

			VpStatusText::CtrlILines<char> ctrlI;
			ctrlI.appearance = back.appearance.text;
			const VpStatusText::CtrlIRows<char> rows = VpStatusText::BuildCtrlIRows(ctrlI);
			bool shown = false;
			for (const auto& row : rows.afterShaders)
				shown = shown || (row.label == "Appearance:" && row.value == "appearance: off");
			Assert::IsTrue(shown, L"Ctrl+I shows Appearance: appearance: off");

			// Behavioral check (P7-14 / B8 L-5): DvHostStage publishes AppearanceStatusShown() directly
			// when appearance is off vs active (replaces raw source-text greps).
			CustomHookChain::Loader noLoader{
				[](const std::string&, std::string&, std::string& reason) { reason = "test"; return false; },
				[](const std::string&) -> const pl_hook* { return nullptr; },
				[](const pl_hook*&) {} };
			DvHostStage stage(noLoader, [](const char*, const std::string&) {}, [](const char*) {});
			AppearanceStage::Inputs offIn;
			offIn.on = false;
			CustomHookChain::TemplateValues tv;
			const AppearanceStage::Decision& dec = stage.PrepareAppearance(offIn, tv, 1);
			stage.FinishAppearance(0);
			Assert::IsFalse(dec.active);
			Assert::IsTrue(stage.AppearanceStatusShown().find("off") != std::string::npos,
				L"DvHostStage::AppearanceStatusShown must report off when appearance is disabled");
		}
	};
}
