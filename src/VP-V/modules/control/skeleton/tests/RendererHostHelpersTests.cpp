// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P8B-15 (07-M#19): Pure-CPU unit tests for Vpv::RendererHost helpers
// (src/VP-V/modules/control/skeleton/RendererHostHelpers.{h,cpp}).
// Zero GPU device creation; zero "Gpu" token in test class/method names.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/control/skeleton/RendererHostHelpers.h>

#include <cmath>
#include <limits>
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

		// GAP-13 (Part 1): 4-arg SetNlsActiveRange cross-axis sanitization & CopyNlsDynamicParams.
		BEGIN_TEST_METHOD_ATTRIBUTE(Gap13FourArgSetNlsActiveRangeAndCopyNlsDynamicParams)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Gap13FourArgSetNlsActiveRangeAndCopyNlsDynamicParams)
		{
			pl_var_data lo{}, hi{}, loCross{}, hiCross{}, stretch{}, hStretch{}, sampling{};
			auto initPar = [](pl_hook_par& p, const char* name, pl_var_data* data) {
				p.name = name;
				p.type = PL_VAR_FLOAT;
				p.data = data;
			};
			pl_hook_par dstPars[7] = {};
			initPar(dstPars[0], "active_lo", &lo);
			initPar(dstPars[1], "active_hi", &hi);
			initPar(dstPars[2], "active_lo_cross", &loCross);
			initPar(dstPars[3], "active_hi_cross", &hiCross);
			initPar(dstPars[4], "stretch_ratio", &stretch);
			initPar(dstPars[5], "horizontal_stretch", &hStretch);
			initPar(dstPars[6], "sampling", &sampling);
			pl_hook dstHook{};
			dstHook.parameters = dstPars;
			dstHook.num_parameters = 7;

			// Valid primary and cross-axis bounds.
			Vpv::RendererHost::SetNlsActiveRange(&dstHook, 0.1f, 0.9f, 0.125f, 0.875f);
			Assert::AreEqual(0.1f, lo.f, 1e-6f);
			Assert::AreEqual(0.9f, hi.f, 1e-6f);
			Assert::AreEqual(0.125f, loCross.f, 1e-6f);
			Assert::AreEqual(0.875f, hiCross.f, 1e-6f);

			// NaN cross-axis resets cross to (0, 1) without clobbering valid primary bounds.
			const float qnan = std::numeric_limits<float>::quiet_NaN();
			Vpv::RendererHost::SetNlsActiveRange(&dstHook, 0.15f, 0.85f, qnan, 0.8f);
			Assert::AreEqual(0.15f, lo.f, 1e-6f);
			Assert::AreEqual(0.85f, hi.f, 1e-6f);
			Assert::AreEqual(0.0f, loCross.f, 1e-6f);
			Assert::AreEqual(1.0f, hiCross.f, 1e-6f);

			// Inverted cross-axis (0.8, 0.2) resets cross to (0, 1) while preserving primary bounds.
			Vpv::RendererHost::SetNlsActiveRange(&dstHook, 0.2f, 0.8f, 0.8f, 0.2f);
			Assert::AreEqual(0.2f, lo.f, 1e-6f);
			Assert::AreEqual(0.8f, hi.f, 1e-6f);
			Assert::AreEqual(0.0f, loCross.f, 1e-6f);
			Assert::AreEqual(1.0f, hiCross.f, 1e-6f);

			// Inverted primary (0.9, 0.1) resets primary to (0, 1) while preserving valid cross bounds.
			Vpv::RendererHost::SetNlsActiveRange(&dstHook, 0.9f, 0.1f, 0.25f, 0.75f);
			Assert::AreEqual(0.0f, lo.f, 1e-6f);
			Assert::AreEqual(1.0f, hi.f, 1e-6f);
			Assert::AreEqual(0.25f, loCross.f, 1e-6f);
			Assert::AreEqual(0.75f, hiCross.f, 1e-6f);

			// Out-of-range values clamp to [0, 1].
			Vpv::RendererHost::SetNlsActiveRange(&dstHook, -0.5f, 1.5f, -0.25f, 1.25f);
			Assert::AreEqual(0.0f, lo.f, 1e-6f);
			Assert::AreEqual(1.0f, hi.f, 1e-6f);
			Assert::AreEqual(0.0f, loCross.f, 1e-6f);
			Assert::AreEqual(1.0f, hiCross.f, 1e-6f);

			// CopyNlsDynamicParams copies stretch_ratio & horizontal_stretch while preserving dst active_lo*/active_hi*/sampling.
			lo.f = 0.1f; hi.f = 0.9f; loCross.f = 0.125f; hiCross.f = 0.875f;
			stretch.f = 1.0f; hStretch.f = 0.0f; sampling.f = 1.0f;

			pl_var_data sLo{}, sHi{}, sLoCross{}, sHiCross{}, sStretch{}, sHStretch{}, sSampling{};
			sLo.f = 0.4f; sHi.f = 0.6f; sLoCross.f = 0.3f; sHiCross.f = 0.7f;
			sStretch.f = 1.33f; sHStretch.f = 0.42f; sSampling.f = 0.0f;
			pl_hook_par srcPars[7] = {};
			initPar(srcPars[0], "active_lo", &sLo);
			initPar(srcPars[1], "active_hi", &sHi);
			initPar(srcPars[2], "active_lo_cross", &sLoCross);
			initPar(srcPars[3], "active_hi_cross", &sHiCross);
			initPar(srcPars[4], "stretch_ratio", &sStretch);
			initPar(srcPars[5], "horizontal_stretch", &sHStretch);
			initPar(srcPars[6], "sampling", &sSampling);
			pl_hook srcHook{};
			srcHook.parameters = srcPars;
			srcHook.num_parameters = 7;

			Vpv::RendererHost::CopyNlsDynamicParams(&srcHook, &dstHook);
			Assert::AreEqual(1.33f, stretch.f, 1e-6f);
			Assert::AreEqual(0.42f, hStretch.f, 1e-6f);
			Assert::AreEqual(0.1f, lo.f, 1e-6f, L"CopyNlsDynamicParams must preserve dst active_lo");
			Assert::AreEqual(0.9f, hi.f, 1e-6f, L"CopyNlsDynamicParams must preserve dst active_hi");
			Assert::AreEqual(0.125f, loCross.f, 1e-6f, L"CopyNlsDynamicParams must preserve dst active_lo_cross");
			Assert::AreEqual(0.875f, hiCross.f, 1e-6f, L"CopyNlsDynamicParams must preserve dst active_hi_cross");
			Assert::AreEqual(1.0f, sampling.f, 1e-6f, L"CopyNlsDynamicParams must preserve dst sampling");
		}

		// GAP-13 (Part 2): StageVpNlsShaderSourceForWarmup & RestoreBillNlsShaderSource external reload preservation.
		BEGIN_TEST_METHOD_ATTRIBUTE(Gap13StageVpNlsShaderSourcePreservesExternalReload)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Gap13StageVpNlsShaderSourcePreservesExternalReload)
		{
			int hostToken = 0;
			std::string billNlsShaderSource = "BILL_V1";
			struct NlsCleanupGuard
			{
				const void* host;
				std::string& billSrc;
				~NlsCleanupGuard()
				{
					Vpv::RendererHost::RestoreBillNlsShaderSource(host, billSrc);
					Vpv::RendererHost::ClearVpNlsSafeFit(host, nullptr, nullptr);
				}
			} cleanup{ &hostToken, billNlsShaderSource };

			auto readMockShader = [](const std::string& name, std::string& source, std::string& resolvedPath, std::string&) -> bool {
				if (name.find("vp_NLSPlus.glsl") == std::string::npos)
					return false;
				source = "//!HOOK OUTPUT\nvec4 hook() { return vec4(1.0); }\n";
				resolvedPath = name;
				return true;
			};

			ConfiguredShaderRule nlsRule;
			nlsRule.filename = "shaders\\NLSPlus.glsl";
			const std::map<std::string, std::string> fixedParams;
			const CustomHookChain::TemplateValues templates;

			// 1. Stage vp_NLSPlus over "BILL_V1", mutate externally to "EXTERNAL_RELOAD_V2",
			//    and verify RestoreBillNlsShaderSource preserves "EXTERNAL_RELOAD_V2".
			Vpv::RendererHost::StageVpNlsShaderSourceForWarmup(
				&hostToken, billNlsShaderSource, nlsRule, fixedParams, templates, readMockShader);
			Assert::IsTrue(billNlsShaderSource.find("HOOK OUTPUT") != std::string::npos,
				L"StageVpNlsShaderSourceForWarmup must replace billNlsShaderSource with staged VP NLS source");

			billNlsShaderSource = "EXTERNAL_RELOAD_V2";
			Vpv::RendererHost::RestoreBillNlsShaderSource(&hostToken, billNlsShaderSource);
			Assert::AreEqual(std::string("EXTERNAL_RELOAD_V2"), billNlsShaderSource,
				L"RestoreBillNlsShaderSource must preserve an external Bill shader reload");

			// 2. Stage over "BILL_V1", overwrite billNlsShaderSource externally with "BILL_V2" while staged,
			//    re-stage, and verify subsequent RestoreBillNlsShaderSource yields "BILL_V2".
			billNlsShaderSource = "BILL_V1";
			Vpv::RendererHost::StageVpNlsShaderSourceForWarmup(
				&hostToken, billNlsShaderSource, nlsRule, fixedParams, templates, readMockShader);
			billNlsShaderSource = "BILL_V2";
			Vpv::RendererHost::StageVpNlsShaderSourceForWarmup(
				&hostToken, billNlsShaderSource, nlsRule, fixedParams, templates, readMockShader);
			Assert::IsTrue(billNlsShaderSource.find("HOOK OUTPUT") != std::string::npos);

			Vpv::RendererHost::RestoreBillNlsShaderSource(&hostToken, billNlsShaderSource);
			Assert::AreEqual(std::string("BILL_V2"), billNlsShaderSource,
				L"Re-staging over an externally updated Bill source must restore the updated BILL_V2");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ForgetVpNlsHostStateErasesAbaLatchedSafeFitAndStagedSource)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ForgetVpNlsHostStateErasesAbaLatchedSafeFitAndStagedSource)
		{
			int reusedHostAddr = 0;
			int otherLiveHostAddr = 0;
			struct Guard
			{
				const void* h1;
				const void* h2;
				~Guard()
				{
					Vpv::RendererHost::ForgetVpNlsHostState(h1);
					Vpv::RendererHost::ForgetVpNlsHostState(h2);
				}
			} guard{ &reusedHostAddr, &otherLiveHostAddr };

			pl_hook fakeHook{};
			fakeHook.signature = 0xCAFEBABE12345678ull;
			Vpv::RendererHost::RecordVpNlsSafeFitRetry(&reusedHostAddr, &fakeHook);
			Vpv::RendererHost::RecordVpNlsSafeFitRetry(&otherLiveHostAddr, &fakeHook);

			auto readMockShader = [](const std::string& name, std::string& source, std::string& resolvedPath, std::string&) -> bool {
				if (name.find("vp_NLS.glsl") == std::string::npos)
					return false;
				source = "//!HOOK OUTPUT\nvec4 hook() { return vec4(0.5); }\n";
				resolvedPath = name;
				return true;
			};
			ConfiguredShaderRule nlsRule;
			nlsRule.filename = "shaders\\NLS.glsl";
			std::string deadHostBillSource = "DEAD_HOST_BILL_NLS";
			Vpv::RendererHost::StageVpNlsShaderSourceForWarmup(
				&reusedHostAddr, deadHostBillSource, nlsRule, {}, {}, readMockShader);
			Assert::IsTrue(Vpv::RendererHost::IsVpNlsSafeFitLatched(&reusedHostAddr));
			Assert::IsTrue(Vpv::RendererHost::HasFailedVpNlsSignature(&reusedHostAddr));

			// Naive negative control: without ForgetVpNlsHostState on teardown, a new ImplState allocated
			// at &reusedHostAddr inherits safeFitLatched == true and failedSignature != 0 on frame 1.
			Assert::IsTrue(Vpv::RendererHost::IsVpNlsSafeFitLatched(&otherLiveHostAddr),
				L"negative control: un-forgotten sibling host retains safeFitLatched");

			// Teardown forgets reusedHostAddr; new ImplState at same address starts 100% clean.
			Vpv::RendererHost::ForgetVpNlsHostState(&reusedHostAddr);
			Assert::IsFalse(Vpv::RendererHost::IsVpNlsSafeFitLatched(&reusedHostAddr),
				L"ForgetVpNlsHostState must clear safeFitLatched for ABA pointer reuse");
			Assert::IsFalse(Vpv::RendererHost::HasFailedVpNlsSignature(&reusedHostAddr),
				L"ForgetVpNlsHostState must clear failedSignature for ABA pointer reuse");
			std::string newHostBillSource = deadHostBillSource;
			Vpv::RendererHost::RestoreBillNlsShaderSource(&reusedHostAddr, newHostBillSource);
			Assert::AreEqual(deadHostBillSource, newHostBillSource,
				L"ForgetVpNlsHostState must erase savedBillSource so a new host at the same address is never clobbered");
			Assert::IsTrue(Vpv::RendererHost::IsVpNlsSafeFitLatched(&otherLiveHostAddr),
				L"ForgetVpNlsHostState on host A must not disturb distinct live host B");
		}
	};
}
