// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Regraft v2.0.11-beta (246353416): verifies that Bill's six new v2.0.11-beta settings
// (auto_raster_diagnostics, assume_p3_mastering, picture_alignment_mode,
// subtitle_in_picture_aspect_max, ar_oscillation_protection_seconds, and
// screen_edge_padding [-100000..100000]) validate, parse, and round-trip cleanly on the
// Original pathway without conflict with OriginalPathway::Overrides(), and that invalid
// or out-of-range values are rejected on the exact same validation paths.
#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigEditorCore.h>
#include <ConfigFile.h>
#include <MainConfigSchema.h>
#include <RendererConfigView.h>
#include <RendererProfileConfig.h>
#include <VP-V/core/OriginalPathway.h>
#include <VP-V/host/RendererSettingsExtension.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/tests/SettingsTestSupport.h>
#include <VP-V/tests/support/UniqueTempPath.h>

#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace OriginalPathwayV211KeysTest
{
	namespace
	{
		std::wstring Widen(const std::string& text)
		{
			return std::wstring(text.begin(), text.end());
		}

		ConfigFile LoadConfigText(const std::string& text)
		{
			VpvTestSupport::ScopedTempFile tempFile(
				VpvTestSupport::UniqueTempPath("vp-v211-keys", ".cfg"));
			{
				std::ofstream out(tempFile.path, std::ios::binary | std::ios::trunc);
				Assert::IsTrue(out.is_open(), L"failed to create temporary test config");
				out << text;
			}
			ConfigFile config;
			Assert::IsTrue(
				config.Load(tempFile.path, ConfigFile::ReadPolicy::Fresh),
				L"ConfigFile::Load failed for temporary test config");
			return config;
		}

		const OriginalPathway::Override* FindOverride(const char* key)
		{
			for (const OriginalPathway::Override& entry : OriginalPathway::Overrides())
			{
				if (std::strcmp(entry.key, key) == 0)
					return &entry;
			}
			return nullptr;
		}

		bool ValidateMainConfig(const std::string& text, std::string& error)
		{
			const ConfigFile config = LoadConfigText(text);
			return MainConfigSchema::Validate(config, error);
		}

		bool ReadProfileModel(const std::string& text,
			RendererProfileConfig::Model& model, std::string& error)
		{
			const ConfigFile config = LoadConfigText(text);
			return RendererProfileConfig::Read(config, model, error);
		}
	}

	TEST_CLASS(OriginalPathwayV211KeysTests)
	{
	public:
		struct ScopedSidecarPair
		{
			std::string dir;
			std::string hostPath;
			std::string vpvPath;
			ScopedSidecarPair(const std::string& hostText, const std::string& vpvText)
			{
				dir = VpvTestSupport::UniqueTempPath("vp-v211-dir", "");
				Assert::IsTrue(CreateDirectoryA(dir.c_str(), nullptr) != FALSE,
					L"failed to create temp sidecar directory");
				hostPath = dir + "\\VideoProcessor.cfg";
				vpvPath = dir + "\\vpv.cfg";
				{
					std::ofstream out(hostPath, std::ios::binary | std::ios::trunc);
					Assert::IsTrue(out.is_open(), L"failed to create temp VideoProcessor.cfg");
					out << hostText;
				}
				if (!vpvText.empty())
				{
					std::ofstream out(vpvPath, std::ios::binary | std::ios::trunc);
					Assert::IsTrue(out.is_open(), L"failed to create temp vpv.cfg");
					out << vpvText;
				}
			}
			~ScopedSidecarPair()
			{
				DeleteFileA(vpvPath.c_str());
				DeleteFileA(hostPath.c_str());
				RemoveDirectoryA(dir.c_str());
			}
		};

		TEST_METHOD(AllSixBillV211KeysValidateParseAndRoundTripOnOriginal)
		{
			const std::string billCfgText =
				"[logging]\n"
				"auto_raster_diagnostics: on\n"
				"\n"
				"[vprenderer]\n"
				"assume_p3_mastering: on\n"
				"\n"
				"[vprenderer.scaling.cinema]\n"
				"chroma_upscaler: ewa_lanczos\n"
				"\n"
				"[vprenderer.color.p3]\n"
				"assume_p3_mastering: on\n"
				"\n"
				"[vprenderer.viewport.scope]\n"
				"screen_aspect: 2.39:1\n"
				"picture_alignment_mode: auto\n"
				"screen_edge_padding: -120\n"
				"subtitle_in_picture_aspect_max: 2.39\n"
				"ar_oscillation_protection_seconds: 5\n"
				"\n"
				"[vprenderer.zoom.cinema]\n"
				"ar_oscillation_protection_seconds: 5\n";
			const std::string vpvCfgText =
				"[vpv]\n"
				"pipeline_original_pathway: on\n";

			ScopedSidecarPair pair(billCfgText, vpvCfgText);
			ConfigFile config;
			Assert::IsTrue(
				config.Load(pair.hostPath, ConfigFile::ReadPolicy::Fresh),
				L"ConfigFile::Load failed for VideoProcessor.cfg");

			std::string error;
			Assert::IsTrue(
				RendererProfileConfig::ValidateOwnedSections(config, error),
				(L"ValidateOwnedSections rejected pure Bill v2.0.11 config: " + Widen(error)).c_str());
			Assert::IsTrue(
				MainConfigSchema::Validate(config, error),
				(L"MainConfigSchema::Validate rejected pure Bill v2.0.11 config: " + Widen(error)).c_str());

			ConfigFile vpvCfg;
			Assert::IsTrue(
				vpvCfg.Load(pair.vpvPath, ConfigFile::ReadPolicy::Fresh),
				L"ConfigFile::Load failed for sibling vpv.cfg");
			Assert::IsTrue(
				Vpv::SidecarConfig::ValidateVpvConfig(vpvCfg, error),
				(L"ValidateVpvConfig rejected valid vpv.cfg: " + Widen(error)).c_str());

			// Negative controls: Bill's untouched schema rejects [vpv] via ValidateOwnedSections and in
			// VP-0079 target configs via RendererProfileConfig::Read, ignores standalone [vpv] in legacy
			// Read without populating any profile, and rejects VP-V keys inside [vprenderer.*].
			{
				const ConfigFile mixedHost = LoadConfigText(billCfgText + "\n" + vpvCfgText);
				RendererProfileConfig::Model rejectedModel;
				std::string rejectedErr;
				Assert::IsFalse(
					RendererProfileConfig::ValidateOwnedSections(mixedHost, rejectedErr),
					L"negative control: untouched Bill ValidateOwnedSections must reject [vpv] inside VideoProcessor.cfg");
				Assert::IsTrue(rejectedErr.find("[vpv]") != std::string::npos, Widen(rejectedErr).c_str());
				rejectedErr.clear();
				Assert::IsFalse(
					RendererProfileConfig::Read(mixedHost, rejectedModel, rejectedErr),
					L"negative control: untouched Bill RendererProfileConfig::Read must reject [vpv] in VP-0079 VideoProcessor.cfg");
				Assert::IsTrue(rejectedErr.find("[vpv]") != std::string::npos, Widen(rejectedErr).c_str());

				rejectedErr.clear();
				Assert::IsFalse(
					RendererProfileConfig::ValidateOwnedSections(vpvCfg, rejectedErr),
					L"negative control: untouched Bill ValidateOwnedSections must reject standalone [vpv]");
				Assert::IsTrue(rejectedErr.find("[vpv]") != std::string::npos, Widen(rejectedErr).c_str());
				rejectedErr.clear();
				Assert::IsTrue(
					RendererProfileConfig::Read(vpvCfg, rejectedModel, rejectedErr),
					L"untouched Bill RendererProfileConfig::Read ignores standalone [vpv] in legacy path");
				Assert::IsTrue(rejectedModel.profiles.empty() && rejectedModel.groups.empty(),
					L"untouched Bill RendererProfileConfig::Read must not populate any profile from [vpv]");

				const ConfigFile vpvKeyInProfile = LoadConfigText("[vprenderer.scaling.cinema]\nchroma_upscale_vp: cfl\n");
				rejectedErr.clear();
				Assert::IsFalse(
					RendererProfileConfig::Read(vpvKeyInProfile, rejectedModel, rejectedErr),
					L"negative control: untouched Bill RendererProfileConfig::Read must reject VP-V keys inside [vprenderer.*]");
				Assert::IsFalse(rejectedErr.empty());
			}

			bool autoRasterDiagnostics = false;
			Assert::IsTrue(
				config.TryGetBool("logging", "auto_raster_diagnostics", autoRasterDiagnostics),
				L"auto_raster_diagnostics missing or unparseable in [logging]");
			Assert::IsTrue(autoRasterDiagnostics, L"auto_raster_diagnostics should parse as true");

			RendererProfileConfig::Model model;
			Assert::IsTrue(
				RendererProfileConfig::Read(config, model, error),
				(L"RendererProfileConfig::Read rejected valid v2.0.11 config: " + Widen(error)).c_str());

			bool assumeP3Root = false;
			RendererConfigView view(config);
			Assert::IsTrue(
				view.TryGetDisplayBool("assume_p3_mastering", assumeP3Root),
				L"assume_p3_mastering missing in [vprenderer]");
			Assert::IsTrue(assumeP3Root, L"assume_p3_mastering in [vprenderer] should parse as true");

			const auto colorIt = model.profiles.find("color.p3");
			Assert::IsTrue(colorIt != model.profiles.end(), L"color.p3 profile missing");
			const auto colorP3It = colorIt->second.settings.find("assume_p3_mastering");
			Assert::IsTrue(
				colorP3It != colorIt->second.settings.end(),
				L"assume_p3_mastering missing in color.p3 profile");
			Assert::AreEqual(std::string("on"), colorP3It->second);

			RendererProfileConfig::ResolvedViewport viewport;
			Assert::IsTrue(
				RendererProfileConfig::ResolveViewport(model, "scope", 1u, viewport, error),
				(L"ResolveViewport(scope) failed: " + Widen(error)).c_str());
			Assert::IsTrue(viewport.autoPictureAlignment, L"picture_alignment_mode=auto did not set autoPictureAlignment");
			Assert::AreEqual(-120, viewport.screenEdgePadding);
			Assert::AreEqual(5000u, viewport.arOscillationProtectionMs);

			const auto vpIt = model.profiles.find("viewport.scope");
			Assert::IsTrue(vpIt != model.profiles.end(), L"viewport.scope profile missing");
			// Bill v2.0.11-beta skips subtitle_* keys in non-subtitles profile maps (IsLegacySubtitleKey);
			// subtitle_in_picture_aspect_max is validated via ValidateProfileSetting / ConfigEditorCore
			// and read directly from [vprenderer.viewport.*] by LibplaceboVideoRenderer::ApplyProfileRule.
			std::string subMaxRaw;
			Assert::IsTrue(
				config.TryGetString("vprenderer.viewport.scope", "subtitle_in_picture_aspect_max", subMaxRaw),
				L"subtitle_in_picture_aspect_max missing in [vprenderer.viewport.scope]");
			Assert::AreEqual(std::string("2.39"), subMaxRaw);
			std::string subMaxExpected;
			Assert::IsTrue(
				RendererProfileConfig::ValidateProfileSetting("viewport", "subtitle_in_picture_aspect_max", subMaxRaw, subMaxExpected),
				L"subtitle_in_picture_aspect_max=2.39 must pass ValidateProfileSetting");

			RendererProfileConfig::ResolvedViewport zoomViewport;
			Assert::AreEqual(
				RendererProfileConfig::DEFAULT_AR_OSCILLATION_PROTECTION_MS,
				zoomViewport.arOscillationProtectionMs);
			Assert::IsTrue(
				RendererProfileConfig::ResolveZoom(model, "cinema", zoomViewport, error),
				(L"ResolveZoom(cinema) failed: " + Widen(error)).c_str());
			Assert::AreEqual(5000u, zoomViewport.arOscillationProtectionMs);

			const auto scalingIt = model.profiles.find("scaling.cinema");
			Assert::IsTrue(scalingIt != model.profiles.end(), L"scaling.cinema profile missing");
			const auto scalingChromaIt = scalingIt->second.settings.find("chroma_upscaler");
			Assert::IsTrue(
				scalingChromaIt != scalingIt->second.settings.end(),
				L"chroma_upscaler missing in scaling.cinema profile");
			Assert::AreEqual(std::string("ewa_lanczos"), scalingChromaIt->second);

			// Bill v2.0.11-beta (VP-0215) QualityProfileMigration moves legacy [vprenderer] chroma_upscaler
			// into [vprenderer.scaling.default]; verify both the canonical scaling section and legacy migration.
			{
				const ConfigFile legacyMigrated = LoadConfigText("[vprenderer]\nchroma_upscaler: ewa_lanczos\n");
				std::string migratedChroma;
				Assert::IsTrue(
					legacyMigrated.TryGetString("vprenderer.scaling.default", "chroma_upscaler", migratedChroma),
					L"legacy [vprenderer] chroma_upscaler must migrate to [vprenderer.scaling.default]");
				Assert::AreEqual(std::string("ewa_lanczos"), migratedChroma);
			}

			VpvRenderer::Fields fields;
			VpvRendererSettings::ReadBase(config, fields);
			VpvRendererSettings::ReadGlobal(config, fields);
			VpvRendererSettings::ReadProfile(config, "vprenderer", "base", false, fields);
			std::string hostChroma;
			Assert::IsTrue(
				config.TryGetString("vprenderer.scaling.cinema", "chroma_upscaler", hostChroma),
				L"chroma_upscaler missing in [vprenderer.scaling.cinema]");
			Assert::AreEqual(std::string("ewa_lanczos"), hostChroma);
			const VpvRendererSettings::Overrides overrides =
				VpvRendererSettings::PostLoad(fields, false, &hostChroma);
			Assert::IsTrue(fields.pipelineOriginalPathway, L"Original pathway flag must be latched");
			Assert::IsTrue(
				fields.pipelineSettingsProblems.empty(),
				(L"Unexpected pipeline settings problems: " + Widen(fields.pipelineSettingsProblems)).c_str());
			Assert::IsNull(overrides.chromaUpscaler, L"Bill's ewa_lanczos chroma_upscaler must be preserved on Original");
		}

		TEST_METHOD(BillV211BoundaryValuesRoundTripCleanly)
		{
			const std::string minEdgeCfg =
				"[logging]\n"
				"auto_raster_diagnostics: off\n"
				"\n"
				"[vprenderer]\n"
				"assume_p3_mastering: off\n"
				"\n"
				"[vprenderer.viewport.edge_min]\n"
				"screen_aspect: 16:9\n"
				"picture_alignment_mode: manual\n"
				"screen_edge_padding: -100000\n"
				"subtitle_in_picture_aspect_max: none\n"
				"ar_oscillation_protection_seconds: 0\n"
				"\n"
				"[vprenderer.viewport.edge_max]\n"
				"screen_aspect: 16:9\n"
				"picture_alignment_mode: auto\n"
				"screen_edge_padding: 100000\n"
				"subtitle_in_picture_aspect_max: 4.0\n"
				"ar_oscillation_protection_seconds: 20\n"
				"\n"
				"[vprenderer.zoom.zmax]\n"
				"ar_oscillation_protection_seconds: 20\n";

			const ConfigFile config = LoadConfigText(minEdgeCfg);
			std::string error;
			Assert::IsTrue(
				MainConfigSchema::Validate(config, error),
				(L"Boundary config failed MainConfigSchema::Validate: " + Widen(error)).c_str());

			bool autoRaster = true;
			Assert::IsTrue(config.TryGetBool("logging", "auto_raster_diagnostics", autoRaster));
			Assert::IsFalse(autoRaster);

			bool assumeP3 = true;
			Assert::IsTrue(RendererConfigView(config).TryGetDisplayBool("assume_p3_mastering", assumeP3));
			Assert::IsFalse(assumeP3);

			RendererProfileConfig::Model model;
			Assert::IsTrue(
				RendererProfileConfig::Read(config, model, error),
				(L"Boundary config failed RendererProfileConfig::Read: " + Widen(error)).c_str());

			RendererProfileConfig::ResolvedViewport vpMin;
			Assert::IsTrue(
				RendererProfileConfig::ResolveViewport(model, "edge_min", 1u, vpMin, error),
				(L"ResolveViewport(edge_min) failed: " + Widen(error)).c_str());
			Assert::IsFalse(vpMin.autoPictureAlignment);
			Assert::AreEqual(-100000, vpMin.screenEdgePadding);
			Assert::AreEqual(0u, vpMin.arOscillationProtectionMs);

			RendererProfileConfig::ResolvedViewport vpMax;
			Assert::IsTrue(
				RendererProfileConfig::ResolveViewport(model, "edge_max", 2u, vpMax, error),
				(L"ResolveViewport(edge_max) failed: " + Widen(error)).c_str());
			Assert::IsTrue(vpMax.autoPictureAlignment);
			Assert::AreEqual(100000, vpMax.screenEdgePadding);
			Assert::AreEqual(20000u, vpMax.arOscillationProtectionMs);

			RendererProfileConfig::ResolvedViewport vpZoomMax;
			Assert::IsTrue(
				RendererProfileConfig::ResolveZoom(model, "zmax", vpZoomMax, error),
				(L"ResolveZoom(zmax) failed: " + Widen(error)).c_str());
			Assert::AreEqual(20000u, vpZoomMax.arOscillationProtectionMs);
		}

		TEST_METHOD(NegativeControlsRejectInvalidAndOutOfRangeBillV211Keys)
		{
			std::string error;
			std::string expected;
			RendererProfileConfig::Model model;

			// 1. auto_raster_diagnostics invalid boolean in [logging]
			Assert::IsFalse(
				ValidateMainConfig("[logging]\nauto_raster_diagnostics: invalid\n", error),
				L"auto_raster_diagnostics=invalid must fail MainConfigSchema::Validate");

			// 2. assume_p3_mastering invalid boolean in [vprenderer] and [vprenderer.color]
			Assert::IsFalse(
				RendererProfileConfig::ValidateTargetRendererSetting("assume_p3_mastering", "invalid"),
				L"assume_p3_mastering=invalid must fail ValidateTargetRendererSetting");
			Assert::IsFalse(
				RendererProfileConfig::ValidateColorConfigSetting("assume_p3_mastering", "invalid"),
				L"assume_p3_mastering=invalid must fail ValidateColorConfigSetting");
			Assert::IsFalse(
				ReadProfileModel("[vprenderer]\nassume_p3_mastering: invalid\n", model, error),
				L"assume_p3_mastering=invalid must fail RendererProfileConfig::Read");

			// 3. picture_alignment_mode invalid choice
			Assert::IsFalse(
				RendererProfileConfig::ValidateProfileSetting("viewport", "picture_alignment_mode", "invalid", expected),
				L"picture_alignment_mode=invalid must fail ValidateProfileSetting");
			Assert::IsFalse(
				ReadProfileModel("[vprenderer.viewport.bad]\npicture_alignment_mode: invalid\n", model, error),
				L"picture_alignment_mode=invalid must fail RendererProfileConfig::Read");

			// 4. subtitle_in_picture_aspect_max out of range [1.0..4.0], bogus text, and wrong section.
			// Use local ConfigDocument::Load (not LoadBytes, which marks remoteSource=true and bypasses
			// local ValidateCandidate) so ConfigEditorCore::ValidateCandidate genuinely runs its schema check.
			auto validateViewportCandidate = [](const char* aspectValue, std::wstring& werr) -> bool {
				VpvTestSupport::ScopedTempFile tempFile(
					VpvTestSupport::UniqueTempPath("vp-v211-candidate", ".cfg"));
				{
					std::ofstream out(tempFile.path, std::ios::binary | std::ios::trunc);
					Assert::IsTrue(out.is_open(), L"failed to write temp candidate config");
					out << "[vprenderer.viewport.bad]\nscreen_aspect: 2.39:1\nsubtitle_in_picture_aspect_max: "
						<< aspectValue << "\n";
				}
				ConfigEditorCore::ConfigDocument doc;
				std::wstring loadErr;
				Assert::IsTrue(
					doc.Load(Widen(tempFile.path), loadErr),
					(L"ConfigDocument::Load failed: " + loadErr).c_str());
				Assert::IsFalse(doc.remoteSource, L"ConfigDocument::Load must produce a local (non-remote) document");
				werr.clear();
				return ConfigEditorCore::ValidateCandidate(doc, werr);
			};
			for (const char* validAspect : { "2.39", "none" })
			{
				std::wstring werr;
				Assert::IsTrue(
					validateViewportCandidate(validAspect, werr),
					(L"positive control: valid subtitle_in_picture_aspect_max=" + Widen(validAspect) +
						L" must pass ValidateCandidate: " + werr).c_str());
			}
			for (const char* badAspect : { "0.5", "4.5", "bogus" })
			{
				Assert::IsFalse(
					RendererProfileConfig::ValidateProfileSetting(
						"viewport", "subtitle_in_picture_aspect_max", badAspect, expected),
					(L"subtitle_in_picture_aspect_max=" + Widen(badAspect) + L" must fail ValidateProfileSetting").c_str());
				std::wstring werr;
				Assert::IsFalse(
					validateViewportCandidate(badAspect, werr),
					(L"subtitle_in_picture_aspect_max=" + Widen(badAspect) + L" must fail ConfigEditorCore::ValidateCandidate").c_str());
				Assert::IsTrue(
					werr.find(L"subtitle_in_picture_aspect_max") != std::wstring::npos,
					(L"ValidateCandidate error must name subtitle_in_picture_aspect_max, got: " + werr).c_str());
			}
			Assert::IsFalse(
				RendererProfileConfig::ValidateTargetRendererSetting("subtitle_in_picture_aspect_max", "2.39"),
				L"subtitle_in_picture_aspect_max must be rejected in [vprenderer] (viewport-owned)");
			Assert::IsFalse(
				RendererProfileConfig::ValidateProfileSetting("zoom", "subtitle_in_picture_aspect_max", "2.39", expected),
				L"subtitle_in_picture_aspect_max must be rejected in [vprenderer.zoom.*] (viewport-owned)");

			// 5. ar_oscillation_protection_seconds out of range [0..20] and wrong section
			unsigned ms = 0u;
			for (const char* badSeconds : { "-1", "21", "bogus" })
			{
				Assert::IsFalse(
					RendererProfileConfig::ParseArOscillationProtection(badSeconds, ms),
					(L"ParseArOscillationProtection must reject " + Widen(badSeconds)).c_str());
				Assert::IsFalse(
					RendererProfileConfig::ValidateProfileSetting(
						"viewport", "ar_oscillation_protection_seconds", badSeconds, expected),
					(L"viewport ar_oscillation_protection_seconds must reject " + Widen(badSeconds)).c_str());
				Assert::IsFalse(
					RendererProfileConfig::ValidateProfileSetting(
						"zoom", "ar_oscillation_protection_seconds", badSeconds, expected),
					(L"zoom ar_oscillation_protection_seconds must reject " + Widen(badSeconds)).c_str());
				Assert::IsFalse(
					ReadProfileModel(
						std::string("[vprenderer.viewport.bad]\nar_oscillation_protection_seconds: ") + badSeconds + "\n",
						model, error),
					(L"Read must reject viewport ar_oscillation_protection_seconds=" + Widen(badSeconds)).c_str());
				Assert::IsFalse(
					ReadProfileModel(
						std::string("[vprenderer.zoom.bad]\nar_oscillation_protection_seconds: ") + badSeconds + "\n",
						model, error),
					(L"Read must reject zoom ar_oscillation_protection_seconds=" + Widen(badSeconds)).c_str());
			}
			Assert::IsFalse(
				RendererProfileConfig::ValidateTargetRendererSetting("ar_oscillation_protection_seconds", "5"),
				L"ar_oscillation_protection_seconds must be rejected in [vprenderer] (viewport/zoom-owned)");

			// 6. screen_edge_padding out of range [-100000..100000] and non-integer
			for (const char* badPadding : { "-100001", "100001", "12.5", "bogus" })
			{
				Assert::IsFalse(
					RendererProfileConfig::ValidateProfileSetting(
						"viewport", "screen_edge_padding", badPadding, expected),
					(L"screen_edge_padding=" + Widen(badPadding) + L" must fail ValidateProfileSetting").c_str());
				Assert::IsFalse(
					ReadProfileModel(
						std::string("[vprenderer.viewport.bad]\nscreen_edge_padding: ") + badPadding + "\n",
						model, error),
					(L"screen_edge_padding=" + Widen(badPadding) + L" must fail Read").c_str());
			}
		}

		TEST_METHOD(OriginalPathwayOverridesHaveZeroConflictsWithBillV211Keys)
		{
			// CF-C AMBIENT: 95 - the retired "ambient_adapt" row (the key does nothing on either pathway now).
			// FP2 sid-keys: + the five Source-ID keys (source_id_consensus, source_id_abr_notice, source_id_safety_rules,
			// source_identity_abr_relatch, source_resolution_single_axis), each forced off on the Original pathway: 94 + 5.
			Assert::AreEqual(size_t(99), OriginalPathway::Overrides().size());

			const char* const billV211Keys[] = {
				"auto_raster_diagnostics",
				"assume_p3_mastering",
				"picture_alignment_mode",
				"subtitle_in_picture_aspect_max",
				"ar_oscillation_protection_seconds",
				"screen_edge_padding",
			};
			for (const char* key : billV211Keys)
			{
				Assert::IsNull(
					FindOverride(key),
					(L"OriginalPathway::Overrides() must not override Bill v2.0.11 key: " + Widen(key)).c_str());
			}

			// In-test negative/non-vacuity control on the exact same lookup helper:
			// known VP-V keys MUST be found with their upstream-neutral override values.
			const OriginalPathway::Override* debandVp = FindOverride("deband_vp");
			Assert::IsNotNull(debandVp, L"FindOverride control failed for deband_vp");
			Assert::AreEqual(0, std::strcmp(debandVp->value, "off"));

			const OriginalPathway::Override* temporalDither = FindOverride("temporal_dither");
			Assert::IsNotNull(temporalDither, L"FindOverride control failed for temporal_dither");
			Assert::AreEqual(0, std::strcmp(temporalDither->value, "libplacebo"));

			const OriginalPathway::Override* hdrInference = FindOverride("hdr_inference");
			Assert::IsNotNull(hdrInference, L"FindOverride control failed for hdr_inference");
			Assert::AreEqual(0, std::strcmp(hdrInference->value, "original"));

			// Chroma filter preservation on Original pathway matches Bill v2.0.11-beta's five filters.
			for (const char* billFilter : { "bilinear", "bicubic", "lanczos", "ewa_lanczos", "ewa_lanczossharp" })
			{
				const std::string value(billFilter);
				Assert::IsTrue(OriginalPathway::IsBillChromaFilter(value));
				Assert::IsNull(OriginalPathway::ChromaOverride(&value));
			}
			for (const char* vpOnlyFilter : { "catmull_rom", "upscaler", "auto", "" })
			{
				const std::string value(vpOnlyFilter);
				Assert::IsFalse(OriginalPathway::IsBillChromaFilter(value));
				const char* replaced = OriginalPathway::ChromaOverride(&value);
				Assert::IsNotNull(replaced);
				Assert::AreEqual(0, std::strcmp(replaced, "bicubic"));
			}
		}

		// Blueprint §9.1 Catch #5: prove BOTH RendererSettingsHooks::ReadBase / ApplyGlobal AND the live
		// compiled VideoProcessorVPRenderer.dll (VideoProcessorLibplaceboSettingsDumpForTest) preserve
		// assumeP3Mastering, arOscillationProtectionMs, subtitleInPictureAspectMax, autoPictureAlignment,
		// and negative screenEdgePadding untouched on Original pathway (with opposing negative controls).
		TEST_METHOD(RendererSettingsHooksAndSettingsDumpPreserveBillV211FieldsOnOriginal)
		{
			// 1. Direct RendererSettingsHooks::ReadBase / ReadProfile / ApplyGlobal contract with RAII extension scope.
			struct ScopedSettingsExtension
			{
				RendererExtension::Registry saved;
				struct Adapter final : RendererExtension::IRendererExtension
				{
					void OnSettingsLoad(RendererExtension::SettingsLoadContext& c) override
					{
						auto& ext = *static_cast<RendererSettingsExtension*>(c.settings);
						switch (c.phase)
						{
						case RendererExtension::SettingsPhase::ReadBase:
							VpvRendererSettings::ReadBase(*c.config, ext);
							break;
						case RendererExtension::SettingsPhase::ReadProfile:
							VpvRendererSettings::ReadProfile(*c.config, *c.section, *c.rule, c.flag, ext);
							break;
						case RendererExtension::SettingsPhase::ReadGlobal:
							VpvRendererSettings::ReadGlobal(*c.config, ext);
							break;
						case RendererExtension::SettingsPhase::PostLoad:
						{
							const VpvRendererSettings::Overrides decided = VpvRendererSettings::PostLoad(
								ext, c.flag, static_cast<const std::string*>(c.other));
							if (auto* out = static_cast<RendererExtension::SettingsOverrides*>(c.result))
							{
								out->hasPresentEveryVsync = true;
								out->presentEveryVsync = decided.presentEveryVsync;
								out->chromaUpscaler = decided.chromaUpscaler;
							}
							break;
						}
						default:
							break;
						}
					}
				};
				ScopedSettingsExtension()
				{
					saved.swap(RendererExtension::Extensions());
					RendererExtension::Register(std::unique_ptr<RendererExtension::IRendererExtension>(new Adapter()));
				}
				~ScopedSettingsExtension()
				{
					RendererExtension::Extensions().swap(saved);
				}
			};

			struct HostSettings : RendererSettingsExtension
			{
				bool presentEveryVsync = false;
				std::string chromaUpscaler = "ewa_lanczos";
				bool assumeP3Mastering = true;
				bool autoPictureAlignment = true;
				int screenEdgePadding = -120;
				unsigned arOscillationProtectionMs = 5000u;
				double subtitleInPictureAspectMax = 2.39;
			};

			// Pure Bill v2.0.11-beta target config: viewport uses non-reserved identifier "scope"
			// (Bill's RendererProfileConfig::IsReservedViewportIdentifier rejects "default" in
			// [vprenderer.viewport.*]), chroma_upscaler lives in its VP-0215 scaling owner, and
			// assume_p3_mastering lives in [vprenderer.color.Default].
			const std::string billCfgText =
				"[general]\n"
				"persist_profile_selection: false\n"
				"[vprenderer.Default]\n"
				"quality: high\n"
				"[vprenderer.scaling.Default]\n"
				"chroma_upscaler: ewa_lanczos\n"
				"[vprenderer.color.Default]\n"
				"assume_p3_mastering: on\n"
				"[vprenderer.viewport.scope]\n"
				"screen_aspect: 2.39:1\n"
				"picture_alignment_mode: auto\n"
				"screen_edge_padding: -120\n"
				"subtitle_in_picture_aspect_max: 2.39\n"
				"ar_oscillation_protection_seconds: 5\n";
			const std::string vpvOriginalText =
				"[vpv]\n"
				"pipeline_original_pathway: on\n";
			ScopedSidecarPair sidecarPair(billCfgText, vpvOriginalText);
			ConfigFile config;
			Assert::IsTrue(config.Load(sidecarPair.hostPath, ConfigFile::ReadPolicy::Fresh));
			{
				std::string schemaErr;
				RendererProfileConfig::Model billModel;
				Assert::IsTrue(
					RendererProfileConfig::ValidateOwnedSections(config, schemaErr),
					(L"billCfgText must pass ValidateOwnedSections: " + Widen(schemaErr)).c_str());
				Assert::IsTrue(
					MainConfigSchema::Validate(config, schemaErr),
					(L"billCfgText must pass MainConfigSchema::Validate: " + Widen(schemaErr)).c_str());
				Assert::IsTrue(
					RendererProfileConfig::Read(config, billModel, schemaErr),
					(L"billCfgText must pass RendererProfileConfig::Read: " + Widen(schemaErr)).c_str());
			}

			{
				const ScopedSettingsExtension extScope;
				HostSettings host;
				RendererSettingsHooks::ReadBase(config, host);
				RendererSettingsHooks::ReadProfile(config, "vprenderer.Default", "Default", false, host);
				RendererSettingsHooks::ApplyGlobal(config, host);
				Assert::IsTrue(host.pipelineOriginalPathway, L"ApplyGlobal must latch Original pathway");
				Assert::AreEqual(std::string("ewa_lanczos"), host.chromaUpscaler, L"Bill chroma_upscaler preserved by ApplyGlobal");
				Assert::IsTrue(host.assumeP3Mastering, L"assumeP3Mastering must remain untouched by ApplyGlobal");
				Assert::IsTrue(host.autoPictureAlignment, L"autoPictureAlignment must remain untouched by ApplyGlobal");
				Assert::AreEqual(-120, host.screenEdgePadding, L"screenEdgePadding must remain untouched by ApplyGlobal");
				Assert::AreEqual(5000u, host.arOscillationProtectionMs, L"arOscillationProtectionMs must remain untouched by ApplyGlobal");
				Assert::AreEqual(2.39, host.subtitleInPictureAspectMax, 1e-9, L"subtitleInPictureAspectMax must remain untouched by ApplyGlobal");

				// In-test negative control: VP-only chromaUpscaler MUST be overridden to Bill's "bicubic" on Original.
				HostSettings vpChromaHost;
				vpChromaHost.chromaUpscaler = "catmull_rom";
				RendererSettingsHooks::ReadBase(config, vpChromaHost);
				RendererSettingsHooks::ApplyGlobal(config, vpChromaHost);
				Assert::AreEqual(std::string("bicubic"), vpChromaHost.chromaUpscaler,
					L"negative control: VP-only catmull_rom must be overridden to bicubic on Original");
			}

			// 2. Real built VideoProcessorVPRenderer.dll dump verification (end-to-end LoadRendererSettings -> VpvDumpRendererSettings).
			using DumpExport = int(__cdecl*)(const char*, char*, int);
			const std::string dllPath = SettingsTestSupport::ResolveBesideOrParent(
				SettingsTestSupport::Here(), "vprenderer\\VideoProcessorVPRenderer.dll");
			HMODULE mod = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			struct DllGuard { HMODULE m; ~DllGuard() { if (m) FreeLibrary(m); } } dllGuard{ mod };
			Assert::IsNotNull(mod, L"VideoProcessorVPRenderer.dll must load");
			const auto dumpFn = reinterpret_cast<DumpExport>(
				GetProcAddress(mod, "VideoProcessorLibplaceboSettingsDumpForTest"));
			Assert::IsNotNull(dumpFn, L"VideoProcessorLibplaceboSettingsDumpForTest export must exist");

			auto evalDump = [&](const std::string& hostText, const std::string& vpvText) -> std::string {
				ScopedSidecarPair dumpPair(hostText, vpvText);
				std::vector<char> buf(1u << 20, '\0');
				const int n = dumpFn(dumpPair.hostPath.c_str(), buf.data(), static_cast<int>(buf.size()));
				Assert::IsTrue(n > 0, L"VideoProcessorLibplaceboSettingsDumpForTest must succeed");
				std::string dump(buf.data());
				dump.erase(std::remove(dump.begin(), dump.end(), '\r'), dump.end());
				return dump;
			};

			const std::string configuredDump = evalDump(billCfgText, vpvOriginalText);
			Assert::AreEqual(std::string("1"), SettingsTestSupport::DescribeValue(configuredDump, "pipelineOriginalPathway"));
			Assert::AreEqual(std::string("1"), SettingsTestSupport::DescribeValue(configuredDump, "assumeP3Mastering"));
			Assert::AreEqual(std::string("ewa_lanczos"), SettingsTestSupport::DescribeValue(configuredDump, "chromaUpscaler"));
			Assert::AreEqual(std::string("1"), SettingsTestSupport::DescribeValue(configuredDump, "autoPictureAlignment"));
			Assert::AreEqual(std::string("-120"), SettingsTestSupport::DescribeValue(configuredDump, "screenEdgePadding"));
			Assert::AreEqual(std::string("5000"), SettingsTestSupport::DescribeValue(configuredDump, "arOscillationProtectionMs"));
			const std::string subMaxText = SettingsTestSupport::DescribeValue(configuredDump, "subtitleInPictureAspectMax");
			Assert::IsFalse(subMaxText.empty() || subMaxText == "(missing)", L"subtitleInPictureAspectMax must be present in dump");
			Assert::AreEqual(2.39, std::stod(subMaxText), 1e-9, L"subtitleInPictureAspectMax must equal 2.39 in dump");

			// Opposing negative control on the real DLL: default Original config (pure Bill host + sibling vpv.cfg) emits Bill's defaults.
			const std::string defaultDump = evalDump(
				"[general]\npersist_profile_selection: false\n[vprenderer.Default]\nquality: high\n",
				vpvOriginalText);
			Assert::AreEqual(std::string("1"), SettingsTestSupport::DescribeValue(defaultDump, "pipelineOriginalPathway"));
			Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(defaultDump, "assumeP3Mastering"));
			Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(defaultDump, "autoPictureAlignment"));
			Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(defaultDump, "screenEdgePadding"));
			Assert::AreEqual(std::to_string(RendererProfileConfig::DEFAULT_AR_OSCILLATION_PROTECTION_MS),
				SettingsTestSupport::DescribeValue(defaultDump, "arOscillationProtectionMs"));
			Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(defaultDump, "subtitleInPictureAspectMax"));
		}
	};
}
