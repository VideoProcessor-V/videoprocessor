// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Q2-B3 + G12 + B4 (CPU): adversarial verification of hybrid upscaler config keys,
// cnn_residual_stabilise -> sharp_residual_stabilise migration, G12 VP-V default Lanczos downscaler
// vs Original Hermite negative control, and Rebase -> Route4k -> AdaptiveDownscaleStage chain
// no-double-upscale invariant.
#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <MainConfigSchema.h>
#include <RendererConfigView.h>
#include <RendererProfileConfig.h>
#include <VP-V/core/OriginalPathway.h>
#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/SlotRegistry.h>
#include <VP-V/host/ProfileSchemaHooks.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/config/editor/SharpResidualMigration.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscaleStage.h>
#include <VP-V/modules/scaling/rebase/SourceRebase.h>
#include <VP-V/modules/scaling/route_4k/Route4k.h>
#include <VP-V/segments/EntranceSegment.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>

#include <libplacebo/filters.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>
#include <windows.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace HybridUpscalerChainDetail
	{
		inline std::wstring Wide(const std::string& s)
		{
			return std::wstring(s.begin(), s.end());
		}

		inline bool HasDelta(const std::vector<const char*>& delta, const char* key)
		{
			for (const char* k : delta)
				if (k && std::strcmp(k, key) == 0)
					return true;
			return false;
		}

		struct TempCfgScope
		{
			std::string path;
			TempCfgScope()
			{
				char dir[MAX_PATH] = {};
				GetTempPathA(MAX_PATH, dir);
				static unsigned long counter = 0;
				++counter;
				path = std::string(dir) + "vpv_hybrid_chain_" + std::to_string(GetCurrentProcessId()) + "_"
					+ std::to_string(counter) + ".cfg";
			}
			~TempCfgScope()
			{
				if (!path.empty())
					std::remove(path.c_str());
			}
			TempCfgScope(const TempCfgScope&) = delete;
			TempCfgScope& operator=(const TempCfgScope&) = delete;
		};
	}

	TEST_CLASS(HybridUpscalerChainTests)
	{
	public:
		TEST_METHOD(B3SchemaValidationAndConservativeM4Defaults)
		{
			using namespace HybridUpscalerChainDetail;

			auto schemaValid = [](const char* key, const char* val) {
				return RendererProfileConfig::ProfileSchemaHooks::Validate("input", key, val) ==
					RendererProfileConfig::ProfileSchemaHooks::Verdict::Valid;
			};
			{
				std::string billExpected;
				Assert::IsFalse(RendererProfileConfig::ValidateProfileSetting("input", "upscale_route", "always_4k", billExpected),
					L"Bill purity negative control: Bill's input validator must not accept VP-V upscale_route");
			}

			// upscale_route
			for (const char* ok : { "off", "rebased_only", "always_4k" })
				Assert::IsTrue(schemaValid("upscale_route", ok), (L"upscale_route must accept " + Wide(ok)).c_str());
			for (const char* bad : { "on", "2x", "zzz", "" })
				Assert::IsFalse(schemaValid("upscale_route", bad), (L"negative control: upscale_route must reject " + Wide(bad)).c_str());

			// upscale_sharp
			for (const char* ok : { "lanczos3", "ewa_lanczossharp", "catmull_rom", "lanczos2", "lanczos4", "bicubic" })
				Assert::IsTrue(schemaValid("upscale_sharp", ok), (L"upscale_sharp must accept " + Wide(ok)).c_str());
			for (const char* bad : { "hermite", "bilinear", "box", "invalid_k", "" })
				Assert::IsFalse(schemaValid("upscale_sharp", bad), (L"negative control: upscale_sharp must reject " + Wide(bad)).c_str());

			// upscale_safe
			for (const char* ok : { "hermite", "lanczos3", "catmull_rom", "ewa_lanczossharp", "bicubic", "bilinear" })
				Assert::IsTrue(schemaValid("upscale_safe", ok), (L"upscale_safe must accept " + Wide(ok)).c_str());
			for (const char* bad : { "lanczos2", "lanczos4", "box", "invalid_k", "" })
				Assert::IsFalse(schemaValid("upscale_safe", bad), (L"negative control: upscale_safe must reject " + Wide(bad)).c_str());

			// upscale_sharp_antiring
			for (const char* ok : { "0.0", "0.5", "1.0", "0", "1" })
				Assert::IsTrue(schemaValid("upscale_sharp_antiring", ok), (L"upscale_sharp_antiring must accept " + Wide(ok)).c_str());
			for (const char* bad : { "-0.1", "1.5", "abc", "" })
				Assert::IsFalse(schemaValid("upscale_sharp_antiring", bad), (L"negative control: upscale_sharp_antiring must reject " + Wide(bad)).c_str());

			// sharp_residual_stabilise + legacy alias cnn_residual_stabilise
			for (const char* ok : { "on", "off" })
			{
				Assert::IsTrue(schemaValid("sharp_residual_stabilise", ok), (L"sharp_residual_stabilise must accept " + Wide(ok)).c_str());
				Assert::IsTrue(schemaValid("cnn_residual_stabilise", ok), (L"legacy cnn_residual_stabilise must still accept " + Wide(ok)).c_str());
			}
			for (const char* bad : { "auto", "1", "zzz", "" })
			{
				Assert::IsFalse(schemaValid("sharp_residual_stabilise", bad), (L"negative control: sharp_residual_stabilise must reject " + Wide(bad)).c_str());
				Assert::IsFalse(schemaValid("cnn_residual_stabilise", bad), (L"negative control: cnn_residual_stabilise must reject " + Wide(bad)).c_str());
			}

			// Conservative M4 defaults on VpvRenderer::Fields
			const VpvRenderer::Fields def{};
			Assert::IsFalse(def.adaptiveUpscale, L"M4 default: adaptiveUpscale == false");
			Assert::AreEqual(0.0f, def.adaptive.motionStrength, 1e-7f, L"M4 default: motionStrength == 0.0f");
			Assert::AreEqual(std::string("off"), def.upscaleRoute, L"M4 default: upscaleRoute == off");
			Assert::AreEqual(std::string("lanczos3"), def.upscaleSharp, L"M4 default: upscaleSharp == lanczos3");
			Assert::AreEqual(std::string("catmull_rom"), std::string(ScalerKernels::kDefaultAliasSafeToken),
				L"SC-06 / Owner SCALING #54: kDefaultAliasSafeToken must be catmull_rom");
			Assert::AreEqual(std::string("catmull_rom"), def.upscaleSafe,
				L"M4 default: upscaleSafe must be catmull_rom");
			Assert::AreEqual(std::string("catmull_rom"), def.adaptive.upscaleSafe,
				L"AdaptiveDownscale::Settings default upscaleSafe must be catmull_rom");
			Assert::AreEqual(def.upscaleSharp, def.adaptive.upscaleSharp,
				L"AdaptiveDownscale::Settings default upscaleSharp matches VpvRenderer::Fields");
			Assert::AreEqual(static_cast<int>(ScalerKernels::Kind::CatmullRom),
				static_cast<int>(Route4k::DefaultSafeFilter().kind),
				L"Route4k::DefaultSafeFilter must resolve to CatmullRom");
			Assert::AreEqual(0.5, def.upscaleSharpAntiring, 1e-9, L"M4 default: upscaleSharpAntiring == 0.5");
			Assert::IsTrue(def.adaptive.cnnResidualStabilise, L"M4 default: cnnResidualStabilise == true");
		}

		TEST_METHOD(B3RendererSettingsLifecycleOriginalResetAndDelta)
		{
			using namespace HybridUpscalerChainDetail;

			TempCfgScope tmp;
			auto writeAndLoad = [&](const std::string& body, VpvRenderer::Fields& outFields, bool checkSchema) {
				{
					std::ofstream out(tmp.path, std::ios::trunc | std::ios::binary);
					out << "[general]\nrenderer: VideoProcessor Renderer (Alpha)\n[vprenderer.Default]\nquality: high\n"
						<< body;
				}
				ConfigFile cfg;
				Assert::IsTrue(cfg.Load(tmp.path, ConfigFile::ReadPolicy::Fresh), L"temp config load failed");
				if (checkSchema)
				{
					TempCfgScope vpvTmp;
					{
						std::ofstream vpvOut(vpvTmp.path, std::ios::trunc | std::ios::binary);
						vpvOut << "[vprenderer.Default]\n" << body;
					}
					ConfigFile vpvCfg;
					Assert::IsTrue(vpvCfg.Load(vpvTmp.path, ConfigFile::ReadPolicy::Fresh), L"temp vpv config load failed");
					std::string err;
					Assert::IsTrue(Vpv::SidecarConfig::ValidateVpvConfig(vpvCfg, err),
						(L"Vpv::SidecarConfig::ValidateVpvConfig rejected valid B3 keys: " + Wide(err)).c_str());
				}
				VpvRendererSettings::ReadProfile(cfg, "vprenderer.Default", "Default", false, outFields);
			};

			// 1. Non-default load of all 5 B3 keys.
			VpvRenderer::Fields loaded{};
			writeAndLoad(
				"upscale_route: always_4k\n"
				"upscale_sharp: ewa_lanczossharp\n"
				"upscale_safe: hermite\n"
				"upscale_sharp_antiring: 0.75\n"
				"sharp_residual_stabilise: off\n",
				loaded, true);
			Assert::AreEqual(std::string("always_4k"), loaded.upscaleRoute);
			Assert::AreEqual(std::string("ewa_lanczossharp"), loaded.upscaleSharp);
			Assert::AreEqual(std::string("hermite"), loaded.upscaleSafe);
			Assert::AreEqual(0.75, loaded.upscaleSharpAntiring, 1e-9);
			Assert::IsFalse(loaded.adaptive.cnnResidualStabilise);

			// 2. sharp_residual_stabilise takes precedence over legacy cnn_residual_stabilise when both appear.
			{
				VpvRenderer::Fields precOn{};
				writeAndLoad("cnn_residual_stabilise: off\nsharp_residual_stabilise: on\n", precOn, true);
				Assert::IsTrue(precOn.adaptive.cnnResidualStabilise,
					L"sharp_residual_stabilise=on must override legacy cnn_residual_stabilise=off");

				VpvRenderer::Fields precOff{};
				writeAndLoad("sharp_residual_stabilise: off\ncnn_residual_stabilise: on\n", precOff, true);
				Assert::IsFalse(precOff.adaptive.cnnResidualStabilise,
					L"sharp_residual_stabilise=off must override legacy cnn_residual_stabilise=on regardless of line order");

				VpvRenderer::Fields legacyOnly{};
				writeAndLoad("cnn_residual_stabilise: off\n", legacyOnly, true);
				Assert::IsFalse(legacyOnly.adaptive.cnnResidualStabilise,
					L"legacy cnn_residual_stabilise alone must still set adaptive.cnnResidualStabilise");
			}

			// 3. Negative control: invalid values retain prior valid settings untouched.
			{
				VpvRenderer::Fields retain = loaded;
				writeAndLoad(
					"upscale_route: 2x\n"
					"upscale_sharp: bogus_sharp\n"
					"upscale_safe: bogus_safe\n"
					"upscale_sharp_antiring: 1.5\n",
					retain, false);
				Assert::AreEqual(std::string("always_4k"), retain.upscaleRoute, L"invalid upscale_route must retain prior value");
				Assert::AreEqual(std::string("ewa_lanczossharp"), retain.upscaleSharp, L"invalid upscale_sharp must retain prior value");
				Assert::AreEqual(std::string("hermite"), retain.upscaleSafe, L"invalid upscale_safe must retain prior value");
				Assert::AreEqual(0.75, retain.upscaleSharpAntiring, 1e-9, L"invalid upscale_sharp_antiring must retain prior value");
			}

			// 4. PostLoad: Original pathway resets all 5 keys while VP-V pathway preserves them (same-input negative control).
			{
				VpvRenderer::Fields vpv = loaded;
				vpv.adaptive.cnnResidualStabilise = true;
				VpvRenderer::Fields orig = vpv;

				vpv.pipelineOriginalPathway = false;
				VpvRendererSettings::PostLoad(vpv, false, nullptr);
				Assert::AreEqual(std::string("always_4k"), vpv.upscaleRoute, L"VP-V pathway preserves upscaleRoute");
				Assert::AreEqual(std::string("ewa_lanczossharp"), vpv.upscaleSharp, L"VP-V pathway preserves upscaleSharp");
				Assert::AreEqual(std::string("hermite"), vpv.upscaleSafe, L"VP-V pathway preserves upscaleSafe");
				Assert::AreEqual(0.75, vpv.upscaleSharpAntiring, 1e-9, L"VP-V pathway preserves upscaleSharpAntiring");
				Assert::IsTrue(vpv.adaptive.cnnResidualStabilise, L"VP-V pathway preserves cnnResidualStabilise");

				orig.pipelineOriginalPathway = true;
				VpvRendererSettings::PostLoad(orig, false, nullptr);
				Assert::AreEqual(std::string("off"), orig.upscaleRoute, L"Original pathway resets upscaleRoute to off");
				Assert::AreEqual(std::string("lanczos3"), orig.upscaleSharp, L"Original pathway resets upscaleSharp to lanczos3");
				Assert::AreEqual(std::string("catmull_rom"), orig.upscaleSafe, L"Original pathway resets upscaleSafe to catmull_rom");
				Assert::AreEqual(0.5, orig.upscaleSharpAntiring, 1e-9, L"Original pathway resets upscaleSharpAntiring to 0.5");
				Assert::IsFalse(orig.adaptive.cnnResidualStabilise, L"Original pathway resets cnnResidualStabilise to false");

				// Verify OriginalPathway::Overrides() table carries every B3 key.
				const auto& ov = OriginalPathway::Overrides();
				auto findOv = [&](const char* key) -> const OriginalPathway::Override* {
					for (const auto& entry : ov)
						if (std::strcmp(entry.key, key) == 0)
							return &entry;
					return nullptr;
				};
				Assert::IsTrue(findOv("upscale_route") && std::strcmp(findOv("upscale_route")->value, "off") == 0);
				Assert::IsTrue(findOv("upscale_sharp") && std::strcmp(findOv("upscale_sharp")->value, "lanczos3") == 0);
				Assert::IsTrue(findOv("upscale_safe") && std::strcmp(findOv("upscale_safe")->value, "catmull_rom") == 0);
				Assert::IsTrue(findOv("upscale_sharp_antiring") && std::strcmp(findOv("upscale_sharp_antiring")->value, "0.5") == 0);
				Assert::IsTrue(findOv("sharp_residual_stabilise") && std::strcmp(findOv("sharp_residual_stabilise")->value, "off") == 0);
			}

			// 5. Fingerprint, AppendDelta, CopyLive, and Describe reflect every B3 field.
			{
				const VpvRenderer::Fields base{};
				const std::string baseFp = VpvRendererSettings::Fingerprint(base, true);

				auto checkSensitivity = [&](const VpvRenderer::Fields& mod, const char* expectedDeltaKey) {
					Assert::AreNotEqual(baseFp, VpvRendererSettings::Fingerprint(mod, true),
						(L"Fingerprint must reflect change in " + Wide(expectedDeltaKey)).c_str());
					std::vector<const char*> delta;
					VpvRendererSettings::AppendDelta(base, mod, delta);
					Assert::IsTrue(HasDelta(delta, expectedDeltaKey),
						(L"AppendDelta must report " + Wide(expectedDeltaKey)).c_str());
				};

				{ VpvRenderer::Fields m = base; m.upscaleRoute = "rebased_only"; checkSensitivity(m, "upscale_route"); }
				{ VpvRenderer::Fields m = base; m.upscaleSharp = "catmull_rom"; checkSensitivity(m, "upscale_sharp"); }
				{ VpvRenderer::Fields m = base; m.upscaleSafe = "bicubic"; checkSensitivity(m, "upscale_safe"); }
				{ VpvRenderer::Fields m = base; m.upscaleSharpAntiring = 0.25; checkSensitivity(m, "upscale_sharp_antiring"); }
				{ VpvRenderer::Fields m = base; m.adaptive.cnnResidualStabilise = false; checkSensitivity(m, "adaptive_downscale"); }

				VpvRenderer::Fields dst{};
				VpvRendererSettings::CopyLive(dst, loaded);
				Assert::AreEqual(loaded.upscaleRoute, dst.upscaleRoute);
				Assert::AreEqual(loaded.upscaleSharp, dst.upscaleSharp);
				Assert::AreEqual(loaded.upscaleSafe, dst.upscaleSafe);
				Assert::AreEqual(loaded.upscaleSharpAntiring, dst.upscaleSharpAntiring, 1e-9);
				Assert::AreEqual(loaded.adaptive.cnnResidualStabilise, dst.adaptive.cnnResidualStabilise);

				const Dejudder::Settings ms{};
				const std::string desc = VpvRendererSettings::Describe(loaded, "", ms, "Default");
				Assert::IsTrue(desc.find("\nupscale_route=always_4k\n") != std::string::npos);
				Assert::IsTrue(desc.find("\nupscale_sharp=ewa_lanczossharp\n") != std::string::npos);
				Assert::IsTrue(desc.find("\nupscale_safe=hermite\n") != std::string::npos);
				Assert::IsTrue(desc.find("\nupscale_sharp_antiring=0.75\n") != std::string::npos);
				Assert::IsTrue(desc.find("\nsharp_residual_stabilise=off\n") != std::string::npos);
				Assert::IsTrue(desc.find("\ncnn_residual_stabilise=off\n") != std::string::npos);
			}
		}

		TEST_METHOD(B3SharpResidualMigrationHelperAndPrecedenceNegativeControl)
		{
			// 1. Legacy cnn_residual_stabilise migrates cleanly to sharp_residual_stabilise and removes legacy key.
			{
				std::map<std::string, std::string> sec;
				sec["cnn_residual_stabilise"] = "off";
				sec["quality"] = "high";
				Assert::IsTrue(Vpv::MigrateSharpResidualStabiliseSection(sec),
					L"legacy cnn_residual_stabilise must migrate and return true");
				Assert::IsTrue(sec.find("cnn_residual_stabilise") == sec.end(),
					L"legacy cnn_residual_stabilise must be removed after migration");
				Assert::IsTrue(sec.find("sharp_residual_stabilise") != sec.end() && sec["sharp_residual_stabilise"] == "off",
					L"migrated sharp_residual_stabilise must preserve legacy value 'off'");
				Assert::AreEqual(std::string("high"), sec["quality"], L"unrelated keys untouched");
			}

			// 2. Precedence vs legacy-only contrast: explicit sharp_residual_stabilise=on MUST survive
			//    stale cnn_residual_stabilise=off, whereas an otherwise-identical section carrying only
			//    cnn_residual_stabilise=off migrates to sharp_residual_stabilise=off.
			{
				std::map<std::string, std::string> withExplicit;
				withExplicit["sharp_residual_stabilise"] = "on";
				withExplicit["cnn_residual_stabilise"] = "off";

				std::map<std::string, std::string> legacyOnly;
				legacyOnly["cnn_residual_stabilise"] = "off";

				Assert::IsTrue(Vpv::MigrateSharpResidualStabiliseSection(legacyOnly),
					L"legacy-only section must report a migration");
				Assert::AreEqual(std::string("off"), legacyOnly["sharp_residual_stabilise"],
					L"contrast baseline: legacy-only cnn_residual_stabilise=off migrates to off");

				Assert::IsTrue(Vpv::MigrateSharpResidualStabiliseSection(withExplicit),
					L"removing stale legacy key must report a change (true)");
				Assert::IsTrue(withExplicit.find("cnn_residual_stabilise") == withExplicit.end(),
					L"stale cnn_residual_stabilise must be removed");
				Assert::AreEqual(std::string("on"), withExplicit["sharp_residual_stabilise"],
					L"existing sharp_residual_stabilise=on must take precedence over stale cnn_residual_stabilise=off");
			}

			// 3. Already-clean section with no cnn_residual_stabilise is a no-op (returns false).
			{
				std::map<std::string, std::string> clean;
				clean["sharp_residual_stabilise"] = "on";
				Assert::IsFalse(Vpv::MigrateSharpResidualStabiliseSection(clean),
					L"already-clean section must return false (no-op)");
				Assert::AreEqual(std::string("on"), clean["sharp_residual_stabilise"]);
			}

			// 4. Case-insensitive legacy key handling.
			{
				std::map<std::string, std::string> mixed;
				mixed["CNN_Residual_Stabilise"] = "off";
				Assert::IsTrue(Vpv::MigrateSharpResidualStabiliseSection(mixed));
				Assert::IsTrue(mixed.find("CNN_Residual_Stabilise") == mixed.end());
				Assert::AreEqual(std::string("off"), mixed["sharp_residual_stabilise"]);
			}
		}

		TEST_METHOD(G12VpvDefaultDownscalerLanczosVsOriginalHermiteNegativeControl)
		{
			AdaptiveDownscale::Module module;
			AdaptiveDownscaleStage::Stage stage{ module };

			// Premise: upstream libplacebo default downscaler is Hermite.
			Assert::IsTrue(pl_render_default_params.downscaler == &pl_filter_hermite,
				L"premise: pl_render_default_params.downscaler must start as &pl_filter_hermite");

			// Drive all 4 G12 eligibility axes through real ConfigFile + RendererConfigView + VpvRendererSettings
			// + PipelineSlots::Registry + AdaptiveDownscaleStage::UseVpvDefaultDownscaler + DownscalerForToken (the host's own
			// helpers, SW-SCALE S04 N7: no test-side mirror of the host's token mapping).
			// Note: legacy "[vprenderer] quality: high + downscaler: auto" is migrated by QualityProfileMigration
			// into explicit "[vprenderer.scaling.default] downscaler: hermite" (freezing Bill's retired preset).
			// A clean/modern VP-V config leaves downscaler="auto" and quality="high" unless explicitly overridden.
			auto applyForHostConfig = [&](bool originalPathway, const char* extraConfigText,
				const char* expectedDownscaler, const char* expectedQuality, bool slotEnabled) -> const pl_filter_config*
			{
				HybridUpscalerChainDetail::TempCfgScope cfgScope;
				{
					std::ofstream ofs(cfgScope.path, std::ios::binary | std::ios::trunc);
					ofs << "[vpv]\n"
						<< "pipeline_original_pathway: " << (originalPathway ? "on" : "off") << "\n"
						<< extraConfigText;
				}
				ConfigFile cfg;
				Assert::IsTrue(cfg.Load(cfgScope.path, ConfigFile::ReadPolicy::Fresh), L"temp config load failed");

				RendererConfigView rView(cfg);
				std::string downscalerVal = "auto";
				std::string qualityVal = "high";
				(void)rView.TryGetDisplayString("downscaler", downscalerVal);
				(void)cfg.TryGetString("vprenderer.scaling.default", "downscaler", downscalerVal);
				(void)rView.TryGetDisplayString("quality", qualityVal);
				Assert::AreEqual(std::string(expectedDownscaler), downscalerVal, L"resolved downscaler setting mismatch");
				Assert::AreEqual(std::string(expectedQuality), qualityVal, L"resolved quality setting mismatch");

				VpvRenderer::Fields fields{};
				VpvRendererSettings::ReadGlobal(cfg, fields);
				VpvRendererSettings::PostLoad(fields, false, nullptr);
				Assert::AreEqual(originalPathway, fields.pipelineOriginalPathway);

				PipelineSlots::Registry slots;
				if (fields.pipelineOriginalPathway)
					slots.ApplyOriginalPathway();
				if (!slotEnabled)
					slots.SetEnabled(PipelineSlots::Id::ScalingOutput, false);

				AdaptiveDownscaleStage::Light light;
				light.sourceCrop = { 0.0f, 0.0f, 3840.0f, 2160.0f };
				light.targetCrop = { 0.0f, 0.0f, 1920.0f, 1080.0f };
				light.slotRuns = slots.Runs(PipelineSlots::Id::ScalingOutput);
				light.vpvDefaultDownscaler = AdaptiveDownscaleStage::UseVpvDefaultDownscaler(
					slots.OriginalPathway(), downscalerVal, qualityVal);

				// SW-SCALE S04 N7: the token -> filter mapping is the production helper the host uses (contract:
				// AdaptiveDownscaleStage::DownscalerForToken(token, current)), no longer a test-side re-implementation.
				pl_render_params params = pl_render_default_params;
				params.downscaler = AdaptiveDownscaleStage::DownscalerForToken(downscalerVal, params.downscaler);
				stage.ApplyLight(params, light);
				return params.downscaler;
			};

			// 0. SW-SCALE S04 N7: the helper itself, on the tokens this test's configs resolve to (returns what the host assigns
			//    for that token; `current` for a token it leaves alone). Expected values are the libplacebo filter objects named by
			//    the token, written here by hand (not computed by the helper).
			Assert::IsTrue(AdaptiveDownscaleStage::DownscalerForToken("mitchell", &pl_filter_hermite) == &pl_filter_mitchell,
				L"N7: token mitchell must select &pl_filter_mitchell");
			Assert::IsTrue(AdaptiveDownscaleStage::DownscalerForToken("hermite", &pl_filter_lanczos) == &pl_filter_hermite,
				L"N7: token hermite must select &pl_filter_hermite");
			Assert::IsTrue(AdaptiveDownscaleStage::DownscalerForToken("auto", &pl_filter_hermite) == &pl_filter_hermite,
				L"N7: token auto leaves the current downscaler alone");
			// Negative control (rule 14): a token the helper does not know keeps `current`, i.e. Original hermite. Had the
			// mapping lost "mitchell" (the wrong-token case), the case-3 assertions below (== &pl_filter_mitchell) would fail.
			Assert::IsTrue(AdaptiveDownscaleStage::DownscalerForToken("mitchel", &pl_filter_hermite) == &pl_filter_hermite,
				L"N7 negative control: an unknown token keeps the current (Original hermite) downscaler");
			Assert::IsFalse(AdaptiveDownscaleStage::DownscalerForToken("mitchel", &pl_filter_hermite) == &pl_filter_mitchell,
				L"N7 negative control: a wrong token must not reach &pl_filter_mitchell");

			// 1. VP-V pathway (clean modern config: originalPathway == false, downscaler == "auto", quality == "high", slotRuns == true): Lanczos.
			Assert::IsTrue(applyForHostConfig(false, "", "auto", "high", true) == &pl_filter_lanczos,
				L"G12: VP-V default downscaler (auto, quality=high) must select &pl_filter_lanczos");
			Assert::IsTrue(applyForHostConfig(false, "[vpvr.display]\ndownscaler: auto\nquality: high\n", "auto", "high", true) == &pl_filter_lanczos,
				L"G12: explicit downscaler=auto, quality=high on VP-V must select &pl_filter_lanczos");

			// 2. Axis 1 negative control — Original pathway on the exact same auto/high configs: keeps upstream &pl_filter_hermite.
			Assert::IsTrue(applyForHostConfig(true, "", "auto", "high", true) == &pl_filter_hermite,
				L"negative control (Original pathway, clean config): must keep &pl_filter_hermite");
			Assert::IsTrue(applyForHostConfig(true, "[vpvr.display]\ndownscaler: auto\nquality: high\n", "auto", "high", true) == &pl_filter_hermite,
				L"negative control (Original pathway, explicit auto): must keep &pl_filter_hermite");

			// 3. Axis 2 negative control — explicit user downscaler != "auto" (both canonical [vprenderer.scaling.default]
			//    and legacy [vprenderer] migrated by QualityProfileMigration): preserves &pl_filter_mitchell.
			Assert::IsTrue(applyForHostConfig(false, "[vprenderer.scaling.default]\ndownscaler: mitchell\n", "mitchell", "high", true) == &pl_filter_mitchell,
				L"negative control (canonical downscaler=mitchell): explicit user downscaler choice must remain &pl_filter_mitchell");
			Assert::IsTrue(applyForHostConfig(false, "[vprenderer]\ndownscaler: mitchell\nquality: high\n", "mitchell", "high", true) == &pl_filter_mitchell,
				L"negative control (migrated downscaler=mitchell): explicit user downscaler choice must remain &pl_filter_mitchell");

			// 4. Axis 3 negative control — quality == "fast" with downscaler == "auto": keeps upstream &pl_filter_hermite.
			Assert::IsTrue(applyForHostConfig(false, "[vpvr.display]\ndownscaler: auto\nquality: fast\n", "auto", "fast", true) == &pl_filter_hermite,
				L"negative control (quality=fast): fast profile must keep &pl_filter_hermite");

			// 5. Axis 4 negative control — slotRuns == false (pipeline_slots_off: scaling.output): keeps &pl_filter_hermite,
			//    including when vpvDefaultDownscaler is passed true directly.
			Assert::IsTrue(applyForHostConfig(false, "", "auto", "high", false) == &pl_filter_hermite,
				L"negative control (slot off): disabling scaling.output must keep &pl_filter_hermite");
			pl_render_params paramsSlotOff = pl_render_default_params;
			AdaptiveDownscaleStage::Light slotOffLight;
			slotOffLight.sourceCrop = { 0.0f, 0.0f, 3840.0f, 2160.0f };
			slotOffLight.targetCrop = { 0.0f, 0.0f, 1920.0f, 1080.0f };
			slotOffLight.slotRuns = false;
			slotOffLight.vpvDefaultDownscaler = true;
			stage.ApplyLight(paramsSlotOff, slotOffLight);
			Assert::IsTrue(paramsSlotOff.downscaler == &pl_filter_hermite,
				L"G12: slotRuns == false must leave downscaler as &pl_filter_hermite even when vpvDefaultDownscaler == true");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(B4EndToEndScalingChainRebaseRoute4kOutputNoDoubleUpscale)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(B4EndToEndScalingChainRebaseRoute4kOutputNoDoubleUpscale)
		{
			using namespace HybridUpscalerChainDetail;

			// S3-B2: Real WARP GPU execution of SourceRebase::Module::Apply -> Route4k::Module::Apply ->
			// AdaptiveDownscaleStage::Stage::Register + pl_render_image using actual stage outputs (zero hand-stuffed
			// crop literals!), plus honest verification of the EntranceSegment Stage::Route4k wiring invariant.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch);

			const int delivW = 128, delivH = 72;   // 2:1 re-based to 64x36, routed back to 128x72 on WARP
			const int cw = delivW / 2, ch = delivH / 2;
			std::vector<uint16_t> lumaData(static_cast<size_t>(delivW) * delivH, 0u);
			std::vector<uint16_t> chromaData(static_cast<size_t>(cw) * ch * 2u, 32768u);
			for (int y = 0; y < delivH; ++y)
				for (int x = 0; x < delivW; ++x)
				{
					const double v = (((x / 8) + (y / 8)) & 1) ? 0.78 : 0.22;
					lumaData[static_cast<size_t>(y) * delivW + x] = static_cast<uint16_t>(std::lround(v * 65535.0));
				}
			for (int y = 0; y < ch; ++y)
				for (int x = 0; x < cw; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * cw + x) * 2u;
					chromaData[idx + 0] = static_cast<uint16_t>(std::lround((0.40 + 0.15 * ((x / 4) & 1)) * 65535.0));
					chromaData[idx + 1] = static_cast<uint16_t>(std::lround((0.60 - 0.15 * ((y / 4) & 1)) * 65535.0));
				}

			pl_tex_params lp{};
			lp.w = delivW; lp.h = delivH; lp.format = pl_find_named_fmt(gpu, "r16"); lp.sampleable = true; lp.initial_data = lumaData.data();
			pl_tex rawLuma = pl_tex_create(gpu, &lp);
			pl_tex_params cp{};
			cp.w = cw; cp.h = ch; cp.format = pl_find_named_fmt(gpu, "rg16"); cp.sampleable = true; cp.initial_data = chromaData.data();
			pl_tex rawChroma = pl_tex_create(gpu, &cp);
			pl_fmt outFmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			pl_tex_params tp{};
			tp.w = delivW; tp.h = delivH; tp.format = outFmt; tp.renderable = true; tp.host_readable = true;
			pl_tex targetTex = pl_tex_create(gpu, &tp);

			SourceRebase::Module rebaseMod;
			Route4k::Module routeMod;
			AdaptiveDownscale::Module outModRouted, outModUnrouted;

			struct ChainCleanup
			{
				pl_gpu g;
				pl_dispatch* disp;
				SourceRebase::Module& reb;
				Route4k::Module& rte;
				AdaptiveDownscale::Module& m1;
				AdaptiveDownscale::Module& m2;
				pl_tex* y;
				pl_tex* uv;
				pl_tex* tgt;
				~ChainCleanup()
				{
					m1.Release();
					m2.Release();
					rte.Release(g);
					reb.Release(g);
					if (tgt && *tgt) pl_tex_destroy(g, tgt);
					if (uv && *uv) pl_tex_destroy(g, uv);
					if (y && *y) pl_tex_destroy(g, y);
					if (disp && *disp) pl_dispatch_destroy(disp);
				}
			} cleanup{ gpu, &dispatch, rebaseMod, routeMod, outModRouted, outModUnrouted, &rawLuma, &rawChroma, &targetTex };

			Assert::IsTrue(rawLuma != nullptr && rawChroma != nullptr && targetTex != nullptr);

			pl_frame delivered{};
			delivered.num_planes = 2;
			delivered.planes[0].texture = rawLuma;
			delivered.planes[0].components = 1;
			delivered.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			delivered.planes[1].texture = rawChroma;
			delivered.planes[1].components = 2;
			delivered.planes[1].component_mapping[0] = PL_CHANNEL_CB;
			delivered.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			delivered.planes[1].shift_x = -0.5f;
			delivered.planes[1].shift_y = 0.0f;
			delivered.repr.sys = PL_COLOR_SYSTEM_BT_709;
			delivered.repr.levels = PL_COLOR_LEVELS_LIMITED;
			delivered.repr.bits.sample_depth = 16;
			delivered.repr.bits.color_depth = 16;
			delivered.color = pl_color_space_bt709;
			delivered.crop = { 0.0f, 0.0f, static_cast<float>(delivW), static_cast<float>(delivH) };

			// Step 1: Real SourceRebase::Module::Apply (2:1 downscale 128x72 -> 64x36).
			const double rebaseFactor = 0.5;
			pl_frame rebased{};
			Assert::IsTrue(rebaseMod.Apply(gpu, dispatch, delivered, rebaseFactor, rebaseFactor, rebased),
				Wide("SourceRebase::Apply failed: " + rebaseMod.LastError()).c_str());
			Assert::AreEqual(delivW / 2, rebased.planes[0].texture->params.w);
			Assert::AreEqual(delivH / 2, rebased.planes[0].texture->params.h);
			Assert::AreEqual(static_cast<float>(delivW / 2), rebased.crop.x1, 1e-5f);
			Assert::AreEqual(static_cast<float>(delivH / 2), rebased.crop.y1, 1e-5f);

			// Step 2: Real Route4k::Plan + Route4k::Module::Apply on the actual rebased pl_frame (64x36 -> 128x72).
			Route4k::Config rCfg;
			rCfg.mode = Route4k::Mode::RebasedOnly;
			const int rebW = rebased.planes[0].texture->params.w;
			const int rebH = rebased.planes[0].texture->params.h;
			const Route4k::PlanResult plan = Route4k::Plan(rebW, rebH, delivW, delivH, delivW, delivH, true, true, false, rCfg);
			Assert::IsTrue(plan.shouldRun && plan.geometry.dstW == delivW && plan.geometry.dstH == delivH);

			pl_frame routed{};
			Assert::IsTrue(routeMod.Apply(gpu, dispatch, rebased, plan, rCfg, routed, 0),
				Wide("Route4k::Apply failed: " + routeMod.LastError()).c_str());
			Assert::AreEqual(delivW, routed.planes[0].texture->params.w);
			Assert::AreEqual(delivH, routed.planes[0].texture->params.h);
			Assert::AreEqual(cw, routed.planes[1].texture->params.w);
			Assert::AreEqual(ch, routed.planes[1].texture->params.h);
			Assert::AreEqual(static_cast<float>(delivW), routed.crop.x1, 1e-5f);
			Assert::AreEqual(static_cast<float>(delivH), routed.crop.y1, 1e-5f);

			AdaptiveDownscale::Settings settings;
			AdaptiveDownscaleStage::Host host;
			host.fallbackFramePeriod = []() { return 1.0f / 24.0f; };
			host.bitrate = [](double& q) { q = 1.0; return false; };
			host.nlsMapping = []() { return NlsMaskMapping::Mapping{}; };
			host.ssimInChain = []() { return false; };
			host.motion = []() { return AdaptiveDownscaleStage::MotionSource{}; };
			host.publishStatus = []() {};

			pl_frame targetFrame = TargetLutGpuFixture::MakeRgbFrame(targetTex);
			targetFrame.crop = { 0.0f, 0.0f, static_cast<float>(delivW), static_cast<float>(delivH) };

			// Step 3a: Routed GPU chain output fed into AdaptiveDownscaleStage::Register + pl_render_image -> ZERO double-upscale!
			{
				AdaptiveDownscaleStage::Stage stage{ outModRouted };
				AdaptiveDownscaleStage::Frame f;
				f.adaptive = &settings;
				f.adaptiveUpscale = true;
				f.lowBitrateOff = true;
				f.sourceSequence = 1;
				f.nominalSourceRateHz = 24.0;
				f.sourceCrop = routed.crop;   // actual Route4k GPU output crop
				f.targetCrop = targetFrame.crop;
				// Effective post-Entrance factor: rebaseFactor (0.5) * plan.geometry.factorY (2.0) == 1.0 on raw crop, or 1.0 on routed.crop.
				f.rebaseFactor = 1.0;
				f.rebaseFactorX = 1.0;

				double weight = 1.0;
				bool grainWanted = false, noSsim = false;
				std::vector<const pl_hook*> hooks;
				stage.Register(f, host, { weight, grainWanted, noSsim }, hooks);
				Assert::IsFalse(stage.UpscaleThisFrame(),
					L"B4 WARP chain: after SourceRebase -> Route4k restores target size, AdaptiveDownscaleStage must NOT upscale a second time");
				Assert::AreEqual(size_t(0), hooks.size());

				pl_render_params rparams = pl_render_default_params;
				rparams.dither_params = nullptr;
				rparams.error_diffusion = nullptr;
				rparams.hooks = hooks.empty() ? nullptr : hooks.data();
				rparams.num_hooks = static_cast<int>(hooks.size());
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &routed, &targetFrame, &rparams),
					L"pl_render_image on SourceRebase -> Route4k output frame must succeed cleanly");
				pl_gpu_finish(gpu);
			}

			// Step 3b: Mandatory same-input negative control (upscale_route = off on the exact same rebased GPU frame):
			//          Route4k::Apply passes rebased 64x36 through -> AdaptiveDownscaleStage DOES register Measure + Blend upscale hooks!
			{
				Route4k::Config offCfg = rCfg;
				offCfg.mode = Route4k::Mode::Off;
				const Route4k::PlanResult offPlan = Route4k::Plan(rebW, rebH, delivW, delivH, delivW, delivH, true, true, false, offCfg);
				pl_frame unrouted{};
				Assert::IsTrue(routeMod.Apply(gpu, dispatch, rebased, offPlan, offCfg, unrouted, 1));
				Assert::IsTrue(unrouted.planes[0].texture == rebased.planes[0].texture);

				AdaptiveDownscaleStage::Stage unroutedStage{ outModUnrouted };
				AdaptiveDownscaleStage::Frame f;
				f.adaptive = &settings;
				f.adaptiveUpscale = true;
				f.lowBitrateOff = true;
				f.sourceSequence = 1;
				f.nominalSourceRateHz = 24.0;
				f.sourceCrop = unrouted.crop;   // actual unrouted 64x36 rebased crop
				f.targetCrop = targetFrame.crop;
				f.rebaseFactor = 1.0;
				f.rebaseFactorX = 1.0;

				double weight = 1.0;
				bool grainWanted = false, noSsim = false;
				std::vector<const pl_hook*> hooks;
				unroutedStage.Register(f, host, { weight, grainWanted, noSsim }, hooks);
				Assert::IsTrue(unroutedStage.UpscaleThisFrame(),
					L"negative control: with upscale_route=off on rebased frame, AdaptiveDownscaleStage DOES trigger upscale");
				Assert::AreEqual(size_t(2), hooks.size());

				pl_render_params rparams = pl_render_default_params;
				rparams.dither_params = nullptr;
				rparams.error_diffusion = nullptr;
				rparams.hooks = hooks.data();
				rparams.num_hooks = static_cast<int>(hooks.size());
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &unrouted, &targetFrame, &rparams),
					L"negative control pl_render_image with AdaptiveDownscaleStage upscale hooks must execute cleanly");
				pl_gpu_finish(gpu);
				Assert::IsTrue(outModUnrouted.Active() && outModUnrouted.Failures() == 0);
			}

			// Step 4 (S3-B2 host-seam invariant): if PipelineSlots marks Id::ScalingRoute4k as Status::Built,
			// EntranceSegment::Wired(Stage::Route4k) MUST be true (never a Built slot backed by a no-op Placeholder!).
			const PipelineSlots::Info& routeSlot = PipelineSlots::Get(PipelineSlots::Id::ScalingRoute4k);
			Assert::IsTrue(EntranceSegment::StageFor(PipelineSlots::Id::ScalingRoute4k) == EntranceSegment::Stage::Route4k);
			if (routeSlot.status == PipelineSlots::Status::Built)
			{
				Assert::IsTrue(EntranceSegment::Wired(EntranceSegment::Stage::Route4k),
					L"S3-B2: PipelineSlots::Id::ScalingRoute4k is Status::Built, so EntranceSegment::Wired(Stage::Route4k) must be true (not a no-op Placeholder)");
			}

			// Step 5 (S5-H1 / PROD-H1 / S1-M2 + S5-M2): Drive real EntranceSegment::Segment::PlanRoute4k -> PostScalingFactorX/Y ->
			// AdaptiveDownscaleStage::Stage::Register(raw delivered.crop, PostScalingFactorX/Y) -> EntranceSegment::Segment::Run
			// -> pl_render_image across:
			//   [0] 16:9 full-frame 128x72 -> 128x72 swapchain,
			//   [1] baked-bar 2.40:1 (128x54 inside 128x72) -> 256x108 active on 256x160 (16:10) swapchain (display-fit raster 256x144 != 256x160 != 256x108),
			//   [2] unbarred 16:9 (128x72 full active) -> 256x144 active letterboxed on 256x160 (16:10) swapchain (display-fit raster 256x144 != 256x160),
			//   [3] unbarred 2.29:1 scope (128x56 full active) -> 256x112 active letterboxed on 256x144 (16:9) swapchain (display-fit raster 256x112 != 256x144),
			// mirrored 1:1 against CoreSegments.inl where CollectFrameHooks runs before DrawFrame calls entrance.Run.
			{
				class TestEntranceHost final : public EntranceSegment::Host
				{
				public:
					pl_gpu gpu_ = nullptr;
					pl_dispatch dispatch_ = nullptr;
					std::string engagedFallback;
					TestEntranceHost(pl_gpu g, pl_dispatch d) : gpu_(g), dispatch_(d) {}
					pl_gpu Gpu() const override { return gpu_; }
					pl_dispatch Dispatch() override { return dispatch_; }
					void EngageFallback(const std::string& id, const std::string& text) override { engagedFallback = id + ": " + text; }
					void ReleaseFallback(const std::string&) override { engagedFallback.clear(); }
					bool FieldAhead(uint64_t, uint64_t, std::string& why) override { why = "unused"; return false; }
					Field FieldOf(uint64_t) const override { return Field{}; }
					NextUpload Next() const override { return NextUpload{}; }
				} entHost(gpu, dispatch);

				pl_tex_params tp16x10 = tp;
				tp16x10.w = 256;
				tp16x10.h = 160;
				pl_tex targetTex16x10 = pl_tex_create(gpu, &tp16x10);
				pl_tex_params tp16x9Up = tp;
				tp16x9Up.w = 256;
				tp16x9Up.h = 144;
				pl_tex targetTex16x9Up = pl_tex_create(gpu, &tp16x9Up);
				const int unbarredScopeH = 56;
				pl_tex_params yScopeParams{};
				yScopeParams.w = delivW;
				yScopeParams.h = unbarredScopeH;
				yScopeParams.format = rawLuma->params.format;
				yScopeParams.sampleable = true;
				yScopeParams.initial_data = lumaData.data();
				pl_tex scopeLuma = pl_tex_create(gpu, &yScopeParams);
				pl_tex_params uvScopeParams{};
				uvScopeParams.w = cw;
				uvScopeParams.h = unbarredScopeH / 2;
				uvScopeParams.format = rawChroma->params.format;
				uvScopeParams.sampleable = true;
				uvScopeParams.initial_data = chromaData.data();
				pl_tex scopeChroma = pl_tex_create(gpu, &uvScopeParams);

				PipelineSlots::Registry entSlots;
				const bool entranceOnceOff = false;
				const double zeroDeband = 0.0;
				const bool detailOff = false;
				EntranceSegment::Bindings entBindings{};
				entBindings.sourceRebase = &rebaseMod;
				entBindings.slots = &entSlots;
				entBindings.entranceOnceSetting = &entranceOnceOff;
				entBindings.rebaseFactor = &rebaseFactor;
				entBindings.rebaseFactorX = &rebaseFactor;
				entBindings.debandThreshold = &zeroDeband;
				entBindings.detailPulseRuns = &detailOff;
				entBindings.textureRestoreRuns = &detailOff;

				EntranceSegment::Segment entrance(entHost, entBindings);
				struct EntranceGuard
				{
					EntranceSegment::Segment& seg;
					pl_gpu g;
					pl_tex* t1610;
					pl_tex* t169;
					pl_tex* sY;
					pl_tex* sUv;
					~EntranceGuard()
					{
						seg.ReleaseDevice(g);
						if (sUv && *sUv) pl_tex_destroy(g, sUv);
						if (sY && *sY) pl_tex_destroy(g, sY);
						if (t169 && *t169) pl_tex_destroy(g, t169);
						if (t1610 && *t1610) pl_tex_destroy(g, t1610);
					}
				} entGuard{ entrance, gpu, &targetTex16x10, &targetTex16x9Up, &scopeLuma, &scopeChroma };
				Assert::IsTrue(targetTex16x10 != nullptr && targetTex16x9Up != nullptr && scopeLuma != nullptr && scopeChroma != nullptr);

				pl_frame unbarredScopeDelivered = delivered;
				unbarredScopeDelivered.planes[0].texture = scopeLuma;
				unbarredScopeDelivered.planes[1].texture = scopeChroma;

				struct DisplayFitCase
				{
					const pl_frame* srcBase;
					int srcW, srcH;
					pl_rect2df srcCrop;
					pl_tex tgtTex;
					int tgtTexW, tgtTexH;
					pl_rect2df tgtCrop;
					int expectedDstW, expectedDstH;
					double expectedPostScale;
				};
				const DisplayFitCase cases[4] = {
					// [0] 16:9 128x72 -> 128x72
					{ &delivered, delivW, delivH, { 0.0f, 0.0f, 128.0f, 72.0f }, targetTex, delivW, delivH, { 0.0f, 0.0f, 128.0f, 72.0f }, 128, 72, 1.0 },
					// [1] Baked-bar 2.40:1 (128x54 inside 128x72) -> 256x108 on 256x160 (16:10) swapchain: display-fit raster = 256x144 (!= 256x160 and != 256x108)
					{ &delivered, delivW, delivH, { 0.0f, 9.0f, 128.0f, 63.0f }, targetTex16x10, 256, 160, { 0.0f, 26.0f, 256.0f, 134.0f }, 256, 144, 2.0 },
					// [2] Unbarred 16:9 (128x72) -> 256x144 letterboxed on 256x160 (16:10) swapchain: display-fit raster = 256x144 (!= 256x160)
					{ &delivered, delivW, delivH, { 0.0f, 0.0f, 128.0f, 72.0f }, targetTex16x10, 256, 160, { 0.0f, 8.0f, 256.0f, 152.0f }, 256, 144, 2.0 },
					// [3] Unbarred 2.29:1 scope (128x56) -> 256x112 letterboxed on 256x144 (16:9) swapchain: display-fit raster = 256x112 (!= 256x144)
					{ &unbarredScopeDelivered, delivW, unbarredScopeH, { 0.0f, 0.0f, 128.0f, 56.0f }, targetTex16x9Up, 256, 144, { 0.0f, 16.0f, 256.0f, 128.0f }, 256, 112, 2.0 }
				};

				uint64_t seq = 10u;
				for (int caseIdx = 0; caseIdx < 4; ++caseIdx)
				{
					const DisplayFitCase& tc = cases[caseIdx];
					pl_frame scopeDelivered = *tc.srcBase;
					scopeDelivered.crop = tc.srcCrop;
					pl_frame scopeTarget = TargetLutGpuFixture::MakeRgbFrame(tc.tgtTex);
					scopeTarget.crop = tc.tgtCrop;

					// Pre-fix negative control on non-matching display rasters ([1..3]): omitting sourceCrop reverts to targetTexW x targetTexH,
					// distorting PostScalingFactorY != expectedPostScale (e.g. 160/72 = 2.222 or 144/56 = 2.571 instead of 2.0)!
					if (tc.tgtTexH != tc.expectedDstH)
					{
						entrance.PlanRoute4k("rebased_only", "catmull_rom", "hermite", 0.5, 1,
							tc.srcW, tc.srcH, scopeTarget.crop, tc.tgtTexW, tc.tgtTexH, false, pl_rect2df{});
						Assert::AreEqual(static_cast<double>(tc.tgtTexH) / static_cast<double>(tc.srcH), entrance.PostScalingFactorY(), 1e-6,
							L"negative control: pre-PROD-H1 targetTexH sizing distorts PostScalingFactorY on non-matching display aspect");
						Assert::IsTrue(std::fabs(entrance.PostScalingFactorY() - tc.expectedPostScale) > 0.2,
							L"negative control: pre-PROD-H1 PostScalingFactorY must diverge > 0.2 from isotropic display-fit scale");
					}

					// (a) upscale_route = rebased_only: PlanRoute4k derives display-fit full-raster dst from delivered * (targetCrop / sourceCrop),
					//     matching targetCrop active scale 1:1 -> zero double-upscale and zero vertical stretch!
					entrance.PlanRoute4k("rebased_only", "catmull_rom", "hermite", 0.5, 1,
						tc.srcW, tc.srcH, scopeTarget.crop, tc.tgtTexW, tc.tgtTexH, false, scopeDelivered.crop);
					Assert::AreEqual(tc.expectedPostScale, entrance.PostScalingFactorX(), 1e-6,
						L"EntranceSegment::PostScalingFactorX must match isotropic display-fit active scale");
					Assert::AreEqual(tc.expectedPostScale, entrance.PostScalingFactorY(), 1e-6,
						L"EntranceSegment::PostScalingFactorY must match isotropic display-fit active scale across 16:10 & unbarred scope");

					AdaptiveDownscale::Module segOutRouted;
					AdaptiveDownscaleStage::Stage segStageRouted{ segOutRouted };
					AdaptiveDownscaleStage::Frame fRouted{};
					fRouted.adaptive = &settings;
					fRouted.adaptiveUpscale = true;
					fRouted.lowBitrateOff = true;
					fRouted.sourceSequence = seq;
					fRouted.nominalSourceRateHz = 24.0;
					fRouted.sourceCrop = scopeDelivered.crop;   // raw pre-entrance renderImage.crop (CoreSegments.inl order)
					fRouted.targetCrop = scopeTarget.crop;
					fRouted.rebaseFactor = entrance.PostScalingFactorY();
					fRouted.rebaseFactorX = entrance.PostScalingFactorX();

					double weight = 1.0;
					bool grainWanted = false, noSsim = false;
					std::vector<const pl_hook*> hooks;
					segStageRouted.Register(fRouted, host, { weight, grainWanted, noSsim }, hooks);
					Assert::IsFalse(segStageRouted.UpscaleThisFrame(),
						L"EntranceSegment -> AdaptiveDownscaleStage: routed 16:9, 16:10, and unbarred scope frames must NOT double-upscale");
					Assert::AreEqual(size_t(0), hooks.size());

					EntranceSegment::Request req{};
					req.path = EntranceSegment::Path::Main;
					req.sequence = seq++;
					req.source = &scopeDelivered;
					pl_frame entOut = scopeDelivered;
					Assert::IsTrue(entrance.Run(req, entOut));
					Assert::IsTrue(entHost.engagedFallback.find("4K route: off") == std::string::npos, Wide(entHost.engagedFallback).c_str());
					Assert::AreEqual(tc.expectedDstW, entOut.planes[0].texture->params.w);
					Assert::AreEqual(tc.expectedDstH, entOut.planes[0].texture->params.h);
					Assert::AreEqual(static_cast<float>(scopeDelivered.crop.y0 * tc.expectedPostScale), entOut.crop.y0, 1e-4f);
					Assert::AreEqual(static_cast<float>(scopeDelivered.crop.y1 * tc.expectedPostScale), entOut.crop.y1, 1e-4f);

					pl_render_params rparams = pl_render_default_params;
					rparams.dither_params = nullptr;
					rparams.error_diffusion = nullptr;
					Assert::IsTrue(pl_render_image(fixture.Renderer(), &entOut, &scopeTarget, &rparams));
					pl_gpu_finish(gpu);
					segOutRouted.Release();

					// (b) Same-input negative control on EntranceSegment: upscale_route = off keeps PostScalingFactorX/Y == 0.5
					//     and immediately releases the "4K route" fallback (S1 P-H2), so AdaptiveDownscaleStage registers its upscale hooks!
					entrance.PlanRoute4k("off", "catmull_rom", "hermite", 0.5, 1,
						tc.srcW, tc.srcH, scopeTarget.crop, tc.tgtTexW, tc.tgtTexH, false, scopeDelivered.crop);
					Assert::IsTrue(entHost.engagedFallback.empty(), Wide(entHost.engagedFallback).c_str());
					Assert::AreEqual(0.5, entrance.PostScalingFactorX(), 1e-6);
					Assert::AreEqual(0.5, entrance.PostScalingFactorY(), 1e-6);

					AdaptiveDownscale::Module segOutOff;
					AdaptiveDownscaleStage::Stage segStageOff{ segOutOff };
					AdaptiveDownscaleStage::Frame fOff = fRouted;
					fOff.sourceSequence = seq;
					fOff.rebaseFactor = entrance.PostScalingFactorY();
					fOff.rebaseFactorX = entrance.PostScalingFactorX();
					hooks.clear();
					segStageOff.Register(fOff, host, { weight, grainWanted, noSsim }, hooks);
					Assert::IsTrue(segStageOff.UpscaleThisFrame(),
						L"negative control: EntranceSegment with upscale_route=off keeps PostScalingFactor=0.5 so output scaler runs");
					Assert::AreEqual(size_t(2), hooks.size());

					EntranceSegment::Request reqOff{};
					reqOff.path = EntranceSegment::Path::Main;
					reqOff.sequence = seq++;
					reqOff.source = &scopeDelivered;
					pl_frame entOffOut = scopeDelivered;
					Assert::IsTrue(entrance.Run(reqOff, entOffOut));
					Assert::AreEqual(tc.srcW / 2, entOffOut.planes[0].texture->params.w);
					Assert::AreEqual(tc.srcH / 2, entOffOut.planes[0].texture->params.h);

					rparams.hooks = hooks.data();
					rparams.num_hooks = static_cast<int>(hooks.size());
					Assert::IsTrue(pl_render_image(fixture.Renderer(), &entOffOut, &scopeTarget, &rparams));
					pl_gpu_finish(gpu);
					Assert::IsTrue(segOutOff.Active() && segOutOff.Failures() == 0);
					segOutOff.Release();
				}
			}
		}

		// SC-06 (PROD-BUG-3, WARP GPU): when upscale_route == "off" and adaptive_upscale == on,
		// AdaptiveDownscaleStage must honor upscale_safe, upscale_sharp, and upscale_sharp_antiring
		// with measurable output deltas (> 2/1023) and reduced step overshoot at antiring=0.8 vs 0.0.
		BEGIN_TEST_METHOD_ATTRIBUTE(AdaptiveUpscaleStageHonorsUpscaleSafeSharpAndAntiringWhenRouteIsOff)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AdaptiveUpscaleStageHonorsUpscaleSafeSharpAndAntiringWhenRouteIsOff)
		{
			using namespace HybridUpscalerChainDetail;

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create WARP GPU fixture");
			pl_gpu gpu = fixture.Gpu();
			std::string log;
			fixture.CaptureLog(&log);

			pl_fmt f4Sample = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt f4Target = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsTrue(f4Sample && f4Target, L"RGBA32F formats required on WARP");

			const int sw = 64, sh = 64, ow = 128, oh = 128;
			// High-contrast vertical step at x = 32 (exercises ringing overshoot + edge blend) plus fine diagonal
			// texture on the left half (exercises safe/sharp kernel divergence).
			std::vector<float> srcPx(static_cast<size_t>(sw) * sh * 4u, 1.0f);
			for (int y = 0; y < sh; ++y)
				for (int x = 0; x < sw; ++x)
				{
					float v = (x >= sw / 2) ? 0.85f : 0.15f;
					if (x >= 6 && x < 24 && y >= 6 && y < sh - 6)
						v = (((x + y) & 1) != 0) ? 0.72f : 0.28f;
					float* p = &srcPx[(static_cast<size_t>(y) * sw + x) * 4u];
					p[0] = p[1] = p[2] = v;
					p[3] = 1.0f;
				}
			pl_tex_params sp{};
			sp.w = sw; sp.h = sh; sp.format = f4Sample; sp.sampleable = true; sp.initial_data = srcPx.data();
			pl_tex srcTex = pl_tex_create(gpu, &sp);

			// Uniform clean kP10gGrainLevel (N_b = 0 -> g = 1.0) so blend weights stay well-behaved.
			std::vector<float> p10gData(4u * 4u * 4u, 0.0f);
			for (size_t i = 0; i < 16; ++i) p10gData[i * 4u + 3u] = 1.0f;
			pl_tex_params gp{};
			gp.w = 4; gp.h = 4; gp.format = f4Sample; gp.sampleable = true; gp.initial_data = p10gData.data();
			pl_tex p10gTex = pl_tex_create(gpu, &gp);

			pl_tex_params dp{};
			dp.w = ow; dp.h = oh; dp.format = f4Target; dp.renderable = true; dp.host_readable = true;
			pl_tex dstTex = pl_tex_create(gpu, &dp);
			Assert::IsTrue(srcTex && p10gTex && dstTex);

			auto renderConfig = [&](const char* sharpTok, const char* safeTok, float sharpAntiring, float wBase) -> std::vector<float> {
				AdaptiveDownscale::Module mod;
				AdaptiveDownscaleStage::Stage stage{ mod };
				AdaptiveDownscale::Settings st;
				st.float32Picture = true;
				st.edgeLo = 500.0f;   // hold edge term e = 0 so w = wBase cleanly isolates sharp vs safe branches
				st.edgeHi = 501.0f;
				st.antiring = 0.0f;   // keep safe branch un-clamped so sharp antiring test is isolated
				st.upscaleSharp = sharpTok;
				st.upscaleSafe = safeTok;
				st.upscaleSharpAntiring = sharpAntiring;

				AdaptiveDownscaleStage::Frame frame;
				frame.adaptive = &st;
				frame.adaptiveUpscale = true;
				frame.upscaleWBase = wBase;
				frame.lowBitrateOff = true;
				frame.fboFloat32 = 1;
				frame.sourceSequence = 1;
				frame.nominalSourceRateHz = 24.0;
				frame.sourceCrop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
				frame.targetCrop = { 0.0f, 0.0f, static_cast<float>(ow), static_cast<float>(oh) };

				AdaptiveDownscaleStage::Host host;
				host.fallbackFramePeriod = []() { return 1.0f / 24.0f; };
				host.bitrate = [](double& q) { q = 1.0; return false; };
				host.nlsMapping = []() { return NlsMaskMapping::Mapping{}; };
				host.ssimInChain = []() { return false; };
				host.motion = []() { return AdaptiveDownscaleStage::MotionSource{}; };
				host.publishStatus = []() {};
				host.acquire = [&](VpSkeleton::ProductId id, uint64_t, const VpSkeleton::VariantKey&) {
					VpSkeleton::AcquireResult ar;
					if (id == VpSkeleton::kP10gGrainLevel)
					{
						ar.status = VpSkeleton::AcquireStatus::Reused;
						ar.gpu.resource = const_cast<void*>(static_cast<const void*>(p10gTex));
						ar.gpu.width = 4;
						ar.gpu.height = 4;
					}
					return ar;
				};

				double weight = wBase;
				bool grainWanted = false, noSsim = false;
				std::vector<const pl_hook*> hooks;
				stage.Register(frame, host, { weight, grainWanted, noSsim }, hooks);
				Assert::IsTrue(stage.UpscaleThisFrame() && hooks.size() == 2u);

				pl_frame in = TargetLutGpuFixture::MakeRgbFrame(srcTex);
				pl_frame out = TargetLutGpuFixture::MakeRgbFrame(dstTex);
				in.color.transfer = out.color.transfer = PL_COLOR_TRC_BT_1886;
				pl_render_params rparams = pl_render_default_params;
				rparams.dither_params = nullptr;
				rparams.error_diffusion = nullptr;
				rparams.upscaler = &pl_filter_bilinear;   // intentionally different so sharpOverride must replace it!
				rparams.antiringing_strength = 0.0f;
				rparams.hooks = hooks.data();
				rparams.num_hooks = static_cast<int>(hooks.size());
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
				rparams.fbo_float32 = true;
#endif
				AdaptiveDownscaleStage::Light light;
				light.sourceCrop = frame.sourceCrop;
				light.targetCrop = frame.targetCrop;
				light.upscaleGamma = true;
				light.slotRuns = true;
				stage.ApplyLight(rparams, light);
				Assert::IsTrue(pl_render_image(fixture.Renderer(), &in, &out, &rparams));
				pl_gpu_finish(gpu);
				Assert::IsTrue(mod.Active() && mod.Failures() == 0);

				std::vector<float> px(static_cast<size_t>(ow) * oh * 4u, 0.0f);
				pl_tex_transfer_params xfer{};
				xfer.tex = dstTex;
				xfer.ptr = px.data();
				Assert::IsTrue(pl_tex_download(gpu, &xfer));
				mod.Release();
				return px;
			};

			auto maxDiff = [&](const std::vector<float>& a, const std::vector<float>& b) -> float {
				float m = 0.0f;
				for (int y = 8; y < oh - 8; ++y)
					for (int x = 8; x < ow - 8; ++x)
					{
						const size_t i = (static_cast<size_t>(y) * ow + x) * 4u;
						m = (std::max)(m, std::fabs(a[i] - b[i]));
					}
				return m;
			};

			// 1. Switching upscale_safe (catmull_rom vs bilinear vs hermite) at wBase=0.5 produces measurable deltas > 2/1023.
			const std::vector<float> safeCr = renderConfig("lanczos3", "catmull_rom", 0.0f, 0.5f);
			const std::vector<float> safeBi = renderConfig("lanczos3", "bilinear", 0.0f, 0.5f);
			const std::vector<float> safeHm = renderConfig("lanczos3", "hermite", 0.0f, 0.5f);
			Assert::IsTrue(maxDiff(safeCr, safeBi) > 2.0f / 1023.0f,
				L"SC-06: upscale_safe=catmull_rom vs bilinear must produce measurable output delta (> 2/1023)");
			Assert::IsTrue(maxDiff(safeCr, safeHm) > 2.0f / 1023.0f,
				L"SC-06: upscale_safe=catmull_rom vs hermite must produce measurable output delta (> 2/1023)");

			// 2. Switching upscale_sharp (lanczos3 vs catmull_rom) at wBase=0.8 produces measurable delta > 2/1023.
			const std::vector<float> sharpL3 = renderConfig("lanczos3", "catmull_rom", 0.0f, 0.8f);
			const std::vector<float> sharpCr = renderConfig("catmull_rom", "catmull_rom", 0.0f, 0.8f);
			Assert::IsTrue(maxDiff(sharpL3, sharpCr) > 2.0f / 1023.0f,
				L"SC-06: upscale_sharp=lanczos3 vs catmull_rom must produce measurable output delta (> 2/1023)");

			// 3. Switching upscale_sharp_antiring (0.0 negative control vs 0.8) reduces step overshoot near x = ow/2!
			const std::vector<float> ar0 = renderConfig("lanczos3", "hermite", 0.0f, 1.0f);
			const std::vector<float> ar8 = renderConfig("lanczos3", "hermite", 0.8f, 1.0f);
			auto stepOvershoot = [&](const std::vector<float>& px) -> float {
				float over = 0.0f;
				for (int y = 16; y < oh - 16; ++y)
					for (int x = ow / 2 - 8; x < ow / 2 + 8; ++x)
					{
						const float v = px[(static_cast<size_t>(y) * ow + x) * 4u];
						over = (std::max)(over, (std::max)(v - 0.85f, 0.15f - v));
					}
				return over;
			};
			const float over0 = stepOvershoot(ar0);
			const float over8 = stepOvershoot(ar8);
			Assert::IsTrue(over0 > 4.0f / 1023.0f,
				L"SC-06 negative control: lanczos3 with upscale_sharp_antiring=0.0 must exhibit step ringing");
			Assert::IsTrue(over8 < over0 * 0.5f && maxDiff(ar0, ar8) > 2.0f / 1023.0f,
				L"SC-06: upscale_sharp_antiring=0.8 must suppress step ringing relative to 0.0");

			pl_tex_destroy(gpu, &dstTex);
			pl_tex_destroy(gpu, &p10gTex);
			pl_tex_destroy(gpu, &srcTex);
			fixture.CaptureLog(nullptr);
			AssertCleanLibplaceboLog(log);
		}
	};
}
