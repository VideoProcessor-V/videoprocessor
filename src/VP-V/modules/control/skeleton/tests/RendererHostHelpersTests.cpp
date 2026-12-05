// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P8B-15 (07-M#19): Pure-CPU unit tests for Vpv::RendererHost helpers
// (src/VP-V/modules/control/skeleton/RendererHostHelpers.{h,cpp}).
// Zero GPU device creation; zero "Gpu" token in test class/method names.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/control/skeleton/RendererHostHelpers.h>

#include <string>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace RendererHostHelpersTestsNs
{
	TEST_CLASS(RendererHostHelpersTests)
	{
	public:
		TEST_METHOD(TagSlotHooksTagsOnlyNewlyAddedRange)
		{
			pl_hook h0{}, h1{}, h2{};
			const std::vector<const pl_hook*> frameHooks = { &h0, &h1, &h2 };
			std::vector<std::pair<const pl_hook*, PipelineSlots::Id>> tagged;

			Vpv::RendererHost::TagSlotHooks(frameHooks, tagged, 1u, PipelineSlots::Id::ColourSdrToneShape);
			Assert::AreEqual(size_t(2), tagged.size(), L"must tag only indices >= start");
			Assert::IsTrue(tagged[0].first == &h1 && tagged[0].second == PipelineSlots::Id::ColourSdrToneShape);
			Assert::IsTrue(tagged[1].first == &h2 && tagged[1].second == PipelineSlots::Id::ColourSdrToneShape);

			// Negative control: start >= size appends nothing.
			Vpv::RendererHost::TagSlotHooks(frameHooks, tagged, frameHooks.size(), PipelineSlots::Id::OutputDither);
			Assert::AreEqual(size_t(2), tagged.size(), L"negative control: empty tail range adds zero tags");
		}

		TEST_METHOD(FallbackHelpersEngageReleaseAndSyncRegistry)
		{
			FallbackStatus::Registry reg;
			Assert::AreEqual(std::string("Fallbacks engaged: none"), reg.Heading());

			Vpv::RendererHost::EngageFallback(reg, "deband", "shader error");
			Assert::IsTrue(reg.Heading().find("deband") != std::string::npos);

			Vpv::RendererHost::ReleaseFallback(reg, "deband");
			Assert::AreEqual(std::string("Fallbacks engaged: none"), reg.Heading());

			Vpv::RendererHost::SyncFallback(reg, FallbackCatalog::Engaged("output scaling", "test fallback"));
			Assert::IsTrue(reg.Heading().find("output scaling") != std::string::npos);

			// Negative control: syncing Released clears the fallback entry.
			Vpv::RendererHost::SyncFallback(reg, FallbackCatalog::Released("output scaling"));
			Assert::AreEqual(std::string("Fallbacks engaged: none"), reg.Heading());
		}

		TEST_METHOD(TemporalDitherSelectionRespectsModesAndAvoidsDuplicates)
		{
			ConfiguredShaderRule other;
			other.name = "custom.sharpen";
			other.filename = "Sharpen.glsl";

			ConfiguredShaderRule sd;
			sd.name = "user.sd";
			sd.filename = "Temporal Sigma-Delta.glsl";
			Assert::IsTrue(Vpv::RendererHost::IsSigmaDeltaRule(sd), L"case-insensitive sigma-delta match");
			Assert::IsFalse(Vpv::RendererHost::IsSigmaDeltaRule(other), L"negative control: unrelated shader is not sigma-delta");

			const std::vector<ConfiguredShaderRule> withSd = { other, sd };
			// "off" and "libplacebo" strip sigma-delta while keeping other shaders.
			const auto offRules = Vpv::RendererHost::TemporalDitherSelection(withSd, "off");
			Assert::AreEqual(size_t(1), offRules.size());
			Assert::AreEqual(std::string("custom.sharpen"), offRules[0].name);

			const auto lpRules = Vpv::RendererHost::TemporalDitherSelection(withSd, "libplacebo");
			Assert::AreEqual(size_t(1), lpRules.size());

			// "sigma_delta" adds VP's sigma-delta rule when absent, and does NOT duplicate when already present.
			const auto added = Vpv::RendererHost::TemporalDitherSelection({ other }, "sigma_delta");
			Assert::AreEqual(size_t(2), added.size());
			Assert::IsTrue(Vpv::RendererHost::IsSigmaDeltaRule(added[1]));

			const auto keptOnce = Vpv::RendererHost::TemporalDitherSelection(withSd, "sigma_delta");
			Assert::AreEqual(size_t(2), keptOnce.size(), L"must not duplicate existing sigma-delta rule");
		}

		// CF-C DITHER (owner 2026-12-05 10:18): temporal_dither "auto" (the VP-V default) loads VP's sigma-delta rule
		// itself, the SAME rule object "sigma_delta" adds; it never duplicates a user's rule; off/libplacebo still strip it.
		TEST_METHOD(TemporalDitherSelectionAutoAddsVpSigmaDeltaRule)
		{
			const auto countSd = [](const std::vector<ConfiguredShaderRule>& rules)
			{
				size_t n = 0;
				for (const ConfiguredShaderRule& r : rules)
					if (Vpv::RendererHost::IsSigmaDeltaRule(r)) ++n;
				return n;
			};

			// A fresh profile with no shader selection: auto must get exactly one sigma-delta rule.
			const auto autoEmpty = Vpv::RendererHost::TemporalDitherSelection({}, "auto");
			Assert::AreEqual(size_t(1), autoEmpty.size(), L"auto on an empty list adds exactly VP's rule");
			Assert::AreEqual(size_t(1), countSd(autoEmpty), L"auto on an empty list holds exactly one sigma-delta rule");

			// Same rule object as sigma_delta (derived from the production sigma_delta path, not retyped).
			const auto chosenEmpty = Vpv::RendererHost::TemporalDitherSelection({}, "sigma_delta");
			Assert::AreEqual(size_t(1), chosenEmpty.size(), L"fixture: sigma_delta adds its rule to an empty list");
			Assert::AreEqual(chosenEmpty[0].name, autoEmpty[0].name, L"auto adds the same rule name as sigma_delta");
			Assert::AreEqual(chosenEmpty[0].label, autoEmpty[0].label, L"auto adds the same rule label as sigma_delta");
			Assert::AreEqual(chosenEmpty[0].filename, autoEmpty[0].filename, L"auto adds the same shader file as sigma_delta");
			Assert::AreEqual(chosenEmpty[0].stageOrder, autoEmpty[0].stageOrder, L"auto adds the rule at the same stage order");

			// Other shaders are kept, VP's rule appended.
			ConfiguredShaderRule other;
			other.name = "custom.sharpen";
			other.filename = "Sharpen.glsl";
			const auto autoOther = Vpv::RendererHost::TemporalDitherSelection({ other }, "auto");
			Assert::AreEqual(size_t(2), autoOther.size(), L"auto keeps the other shader and adds VP's rule");
			Assert::AreEqual(std::string("custom.sharpen"), autoOther[0].name);
			Assert::AreEqual(size_t(1), countSd(autoOther), L"auto with another shader holds exactly one sigma-delta rule");

			// A user's own sigma-delta rule is kept and not duplicated.
			ConfiguredShaderRule userSd;
			userSd.name = "user.sd";
			userSd.filename = "Temporal Sigma-Delta.glsl";
			const auto autoUser = Vpv::RendererHost::TemporalDitherSelection({ other, userSd }, "auto");
			Assert::AreEqual(size_t(2), autoUser.size(), L"auto with a user sigma-delta rule adds nothing");
			Assert::AreEqual(size_t(1), countSd(autoUser), L"auto keeps exactly one sigma-delta rule");
			Assert::AreEqual(std::string("user.sd"), autoUser[1].name, L"the user's own rule is the one kept");

			// Negative control (production): off and libplacebo never get the rule, even on an empty list.
			Assert::AreEqual(size_t(0), countSd(Vpv::RendererHost::TemporalDitherSelection({}, "off")), L"off adds no rule");
			Assert::AreEqual(size_t(0), countSd(Vpv::RendererHost::TemporalDitherSelection({}, "libplacebo")),
				L"libplacebo adds no rule");
			Assert::AreEqual(size_t(0), countSd(Vpv::RendererHost::TemporalDitherSelection({ other, userSd }, "libplacebo")),
				L"libplacebo strips the user's rule");
		}

		TEST_METHOD(KnownNlsMappingAndSetNlsSamplingHandleValidAndInvalidInputs)
		{
			ConfiguredShaderRule nls;
			nls.filename = "shaders\\NLS.glsl";
			const std::map<std::string, std::string> nlsParams = {
				{ "curve", "1.5" },
				{ "geometry", "0" },
				{ "center_protection", "0.2" },
			};
			const NlsMaskMapping::Mapping validMap = Vpv::RendererHost::KnownNlsMapping(nls, nlsParams, 1.33, false);
			Assert::IsTrue(validMap.valid, L"NLS.glsl with valid parameters must produce a valid NLS mask mapping");

			// Negative controls: non-NLS shader or missing required NLS parameters return invalid mapping.
			ConfiguredShaderRule nonNls;
			nonNls.filename = "shaders\\Unrelated.glsl";
			const NlsMaskMapping::Mapping invalidName = Vpv::RendererHost::KnownNlsMapping(nonNls, nlsParams, 1.33, false);
			Assert::IsFalse(invalidName.valid, L"negative control: non-NLS shader must not produce a valid mapping");
			const std::map<std::string, std::string> emptyParams;
			const NlsMaskMapping::Mapping invalidParams = Vpv::RendererHost::KnownNlsMapping(nls, emptyParams, 1.33, false);
			Assert::IsFalse(invalidParams.valid, L"negative control: missing required NLS parameters must return invalid mapping");

			// SetNlsSampling updates float "sampling" parameter and leaves unrelated parameters untouched.
			pl_var_data samplingData{};
			samplingData.f = -1.0f;
			pl_var_data otherData{};
			otherData.f = 7.5f;
			pl_hook_par pars[2] = {};
			pars[0].name = "sampling";
			pars[0].type = PL_VAR_FLOAT;
			pars[0].data = &samplingData;
			pars[1].name = "strength";
			pars[1].type = PL_VAR_FLOAT;
			pars[1].data = &otherData;
			pl_hook hook{};
			hook.parameters = pars;
			hook.num_parameters = 2;

			Vpv::RendererHost::SetNlsSampling(&hook, true);
			Assert::AreEqual(1.0f, samplingData.f, 0.0f);
			Assert::AreEqual(7.5f, otherData.f, 0.0f);
			Vpv::RendererHost::SetNlsSampling(&hook, false);
			Assert::AreEqual(0.0f, samplingData.f, 0.0f);
			Vpv::RendererHost::SetNlsSampling(nullptr, true); // null guard
		}

		TEST_METHOD(PresentCalibrationPatternReturnsFalseWhenDeviceOrSwapchainUnavailable)
		{
			CalibrationLutHost::Adapter adapter;
			FallbackStatus::Registry fallbacks;
			// Negative controls: null d3d11, null swapchain, or retired output resources must fail closed cleanly.
			Assert::IsFalse(Vpv::RendererHost::PresentCalibrationPattern(
				adapter, nullptr, nullptr, nullptr, DXGI_FORMAT_R10G10B10A2_UNORM, false, nullptr, fallbacks));
			Assert::IsFalse(Vpv::RendererHost::PresentCalibrationPattern(
				adapter, nullptr, nullptr, nullptr, DXGI_FORMAT_R10G10B10A2_UNORM, true, nullptr, fallbacks));
			Assert::AreEqual(std::string("Fallbacks engaged: none"), fallbacks.Heading());
		}
	};
}
