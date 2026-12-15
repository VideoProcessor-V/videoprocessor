#include "pch.h"
#include "CppUnitTest.h"

#include <cmath>
#include <cstdio>

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/modules/output/dither/CustomHookChain.h>

#include <map>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace
{
	ConfiguredShaderRule CustomRule(const char* name, const char* file,
		unsigned stageOrder, unsigned selectionOrder = UINT_MAX)
	{
		ConfiguredShaderRule rule;
		rule.name = name;
		rule.label = name;
		rule.filename = file;
		rule.stageOrder = stageOrder;
		rule.profileSelectionOrder = selectionOrder;
		return rule;
	}

	// Stand-in for pl_mpv_user_shader_parse: the shader text names the stage
	// ("OUTPUT"/"CHROMA") and a "FAIL" marker makes parsing fail.
	struct FakeShaders
	{
		std::map<std::string, std::string> files;
		std::vector<std::string> parsed;
		int destroyed = 0;
		uint64_t nextSignature = 100;
		pl_var_data value{};
		pl_hook_par parameter{};

		FakeShaders()
		{
			parameter.name = "noise_amplitude";
			parameter.type = PL_VAR_FLOAT;
			parameter.data = &value;
			parameter.minimum.f = 0.0f;
			parameter.maximum.f = 0.5f;
		}

		CustomHookChain::Loader Loader()
		{
			return {
				[this](const std::string& file, std::string& source, std::string& reason)
				{
					const auto found = files.find(file);
					if (found == files.end()) { reason = "cannot open shader file"; return false; }
					source = found->second;
					return true;
				},
				[this](const std::string& source) -> const pl_hook*
				{
					parsed.push_back(source);
					if (source.find("FAIL") != std::string::npos) return nullptr;
					auto* hook = new pl_hook{};
					hook->stages = source.find("NOSTAGE") != std::string::npos ? static_cast<pl_hook_stage>(0) :
						source.find("OUTPUT") != std::string::npos ? PL_HOOK_OUTPUT : PL_HOOK_CHROMA_INPUT;
					hook->signature = nextSignature++;
					hook->parameters = &parameter;
					hook->num_parameters = 1;
					return hook;
				},
				[this](const pl_hook*& hook) { delete hook; hook = nullptr; ++destroyed; }
			};
		}
	};

	CustomHookChain::TemplateValues Output2560x1600()
	{
		CustomHookChain::TemplateValues values;
		values.outputWidth = 2560;
		values.outputHeight = 1600;
		values.sourceWidth = 3840;
		values.sourceHeight = 2160;
		values.refreshHz = 60.0;
		values.sourceFps = 23.976;
		return values;
	}
}

namespace VideoProcessorTest
{
	TEST_CLASS(CustomHookChainTests)
	{
	public:
		TEST_METHOD(ChainOrderFollowsSelectionThenStageAndExcludesNlsAndOff)
		{
			using CustomHookChain::VpvConfiguredShaderRule;
			VpvConfiguredShaderRule nls(CustomRule("nls", "NLS.glsl", 10, 0));
			nls.nls = true;
			VpvConfiguredShaderRule off;
			off.none = true;
			VpvConfiguredShaderRule fileless(CustomRule("base", "", 0, 0));
			const auto rules = CustomHookChain::SelectVpvRules({
				VpvConfiguredShaderRule(CustomRule("sigma", "Temporal sigma-delta.glsl", 90, 2)),
				nls, off, fileless,
				VpvConfiguredShaderRule(CustomRule("ssim", "SSimDownscaler.glsl", 20, 1)),
				VpvConfiguredShaderRule(CustomRule("cfl", "CfL_Prediction.glsl", 10, 0)),
				VpvConfiguredShaderRule(CustomRule("late", "Late.glsl", 5)),
				VpvConfiguredShaderRule(CustomRule("early", "Early.glsl", 1)) });
			Assert::AreEqual(size_t{ 5 }, rules.size());
			Assert::AreEqual(std::string("cfl"), rules[0].name);
			Assert::AreEqual(std::string("ssim"), rules[1].name);
			Assert::AreEqual(std::string("sigma"), rules[2].name);
			Assert::AreEqual(std::string("early"), rules[3].name, L"Stage order breaks ties");
			Assert::AreEqual(std::string("late"), rules[4].name);
		}

		// Efficiency audit 2026-10-24 #8a: LQPREV / MVPREV sized to the grids the sigma-delta
		// uses; never smaller than libplacebo's (n + 1.5) / 4 and (n + 7.5) / 16 pass sizes
		// whether it floors, rounds or ceils, so every index used is inside (byte-identical).
		TEST_METHOD(SigmaDeltaGridTemplatesCoverThePassSizes)
		{
			for (int n = 1; n <= 8192; ++n)
			{
				const double q = (n + 1.5) / 4.0, b = (n + 7.5) / 16.0;
				Assert::IsTrue(CustomHookChain::QuarterGrid(n) >= static_cast<int>(std::ceil(q)));
				Assert::IsTrue(CustomHookChain::QuarterGrid(n) <= static_cast<int>(std::ceil(q)) + 1);
				Assert::IsTrue(CustomHookChain::BlockGrid(n) >= static_cast<int>(std::ceil(b)));
				Assert::IsTrue(CustomHookChain::BlockGrid(n) <= static_cast<int>(std::ceil(b)) + 1);
			}
			const std::string text = "//!SIZE {{output_width_q4}} {{output_height_q4}}\n//!SIZE {{output_width_b16}} {{output_height_b16}}";
			std::string reason;
			// Modularity 2026-10-25: efficiency_fixes off (default) = the full output size as before.
			std::string off = text;
			Assert::IsTrue(CustomHookChain::ApplyTemplates(off, Output2560x1600(), {}, reason));
			Assert::AreEqual(std::string("//!SIZE 2560 1600\n//!SIZE 2560 1600"), off);
			CustomHookChain::TemplateValues on = Output2560x1600();
			on.sigmaDeltaGrids = true;
			std::string source = text;
			Assert::IsTrue(CustomHookChain::ApplyTemplates(source, on, {}, reason));
			Assert::AreEqual(std::string("//!SIZE 641 401\n//!SIZE 161 101"), source);
			// The switch is part of the template key: toggling it rebuilds the hook.
			FakeShaders shaders;
			shaders.files["sd.glsl"] = "OUTPUT " + text;
			CustomHookChain::Chain chain(shaders.Loader());
			chain.Configure({ CustomRule("sigma", "sd.glsl", 90) });
			Assert::IsTrue(chain.Ensure(Output2560x1600()));
			Assert::IsFalse(chain.Ensure(Output2560x1600()));
			Assert::IsTrue(chain.Ensure(on), L"toggling sigmaDeltaGrids rebuilds the hook");
			Assert::AreEqual(size_t{ 2 }, shaders.parsed.size());
		}

		TEST_METHOD(TemplatesResolveBuiltInsAndParametersAndRejectLeftovers)
		{
			std::string source = "//!SIZE {{output_width}} {{output_height}}\n"
				"// {{source_width}}x{{source_height}} {{refresh_hz}} {{source_fps}} {{gain}}";
			std::string reason;
			Assert::IsTrue(CustomHookChain::ApplyTemplates(source, Output2560x1600(),
				{ { "gain", "1.5" } }, reason));
			Assert::AreEqual(std::string("//!SIZE 2560 1600\n// 3840x2160 60 23.976 1.5"), source);

			std::string unresolved = "{{missing}}";
			Assert::IsFalse(CustomHookChain::ApplyTemplates(unresolved, Output2560x1600(), {}, reason));
			Assert::IsTrue(reason.find("unresolved") != std::string::npos);

			std::string early = "//!SIZE {{output_width}} 1";
			Assert::IsFalse(CustomHookChain::ApplyTemplates(early, {}, {}, reason));
			Assert::IsTrue(reason.find("not known yet") != std::string::npos);

			// GLSL initialiser braces are code, not templates.
			std::string glsl = "vec2 q[2] = {{0.0, 0.0}, {2.0, 0.0}};";
			Assert::IsTrue(CustomHookChain::ApplyTemplates(glsl, Output2560x1600(), {}, reason));
			Assert::AreEqual(std::string("vec2 q[2] = {{0.0, 0.0}, {2.0, 0.0}};"), glsl);

			// Built-ins are authoritative; a parameter cannot redefine them.
			std::string builtIn = "{{output_width}}";
			Assert::IsTrue(CustomHookChain::ApplyTemplates(builtIn, Output2560x1600(),
				{ { "output_width", "1" } }, reason));
			Assert::AreEqual(std::string("2560"), builtIn);
		}

		TEST_METHOD(HookParametersAreSetByNameAndClampedToDeclaredRange)
		{
			pl_var_data amplitude{}, steps{}, count{};
			pl_hook_par parameters[3]{};
			parameters[0].name = "noise_amplitude";
			parameters[0].type = PL_VAR_FLOAT;
			parameters[0].data = &amplitude;
			parameters[0].minimum.f = 0.0f;
			parameters[0].maximum.f = 0.5f;
			parameters[1].name = "steps";
			parameters[1].type = PL_VAR_SINT;
			parameters[1].data = &steps;
			parameters[1].minimum.i = -4;
			parameters[1].maximum.i = 4;
			parameters[2].name = "untouched";
			parameters[2].type = PL_VAR_UINT;
			parameters[2].data = &count;
			parameters[2].minimum.u = 0;
			parameters[2].maximum.u = 9;
			count.u = 7;
			pl_hook hook{};
			hook.parameters = parameters;
			hook.num_parameters = 3;

			const auto applied = CustomHookChain::ApplyHookParameters(&hook, {
				{ "noise_amplitude", "0.14999999999999999" }, { "steps", "-9" },
				{ "not_a_param", "1" }, { "untouched", "abc" } });
			Assert::AreEqual(size_t{ 2 }, applied.size());
			Assert::AreEqual(0.15f, amplitude.f, 1e-6f);
			Assert::AreEqual(-4, steps.i);
			Assert::AreEqual(7u, count.u);

			CustomHookChain::ApplyHookParameters(&hook, { { "noise_amplitude", "3" } });
			Assert::AreEqual(0.5f, amplitude.f, 1e-6f);
		}

		TEST_METHOD(OutputStageHookSuppressesDitherAndOtherStagesDoNot)
		{
			FakeShaders shaders;
			shaders.files["chroma.glsl"] = "CHROMA";
			shaders.files["quant.glsl"] = "OUTPUT {{output_width}} VP_OUTPUT_QUANTIZER";   // a quantiser (audit 2026-10-16)
			CustomHookChain::Chain chain(shaders.Loader());

			chain.Configure({ CustomRule("cfl", "chroma.glsl", 10) });
			chain.Ensure(Output2560x1600());
			Assert::IsFalse(chain.SuppressesDither(false));

			chain.Configure({ CustomRule("cfl", "chroma.glsl", 10),
				CustomRule("sigma", "quant.glsl", 90) });
			chain.Ensure(Output2560x1600());
			std::vector<const pl_hook*> hooks;
			chain.Collect(false, hooks);
			Assert::AreEqual(size_t{ 2 }, hooks.size());
			Assert::IsTrue(chain.SuppressesDither(false));
			Assert::IsTrue(CustomHookChain::HooksOutput(hooks[1]));
			Assert::AreEqual(std::string("OUTPUT 2560 VP_OUTPUT_QUANTIZER"), shaders.parsed.back());
		}

		TEST_METHOD(ParamValuesFromConfigurationReachTheParsedHook)
		{
			FakeShaders shaders;
			shaders.files["quant.glsl"] = "OUTPUT VP_OUTPUT_QUANTIZER";   // a quantiser (audit 2026-10-16: only those suppress the dither)
			CustomHookChain::Chain chain(shaders.Loader());
			ConfiguredShaderRule rule = CustomRule("sigma", "quant.glsl", 90);
			rule.parameters["noise_amplitude"] = "0.25";
			chain.Configure({ rule });
			chain.Ensure(Output2560x1600());
			Assert::AreEqual(0.25f, shaders.value.f, 1e-6f);
		}

		// W2-C8: the loaded quantiser's //!PARAM as the hook holds it (the dither vector chain's motion_compensation fact).
		TEST_METHOD(QuantizerParameterReadsTheLoadedQuantizerOnly)
		{
			FakeShaders shaders;
			shaders.files["chroma.glsl"] = "CHROMA";
			shaders.files["quant.glsl"] = "OUTPUT VP_OUTPUT_QUANTIZER";
			CustomHookChain::Chain chain(shaders.Loader());
			double value = -1.0;
			Assert::IsFalse(chain.QuantizerParameter("noise_amplitude", value), L"nothing loaded");
			chain.Configure({ CustomRule("cfl", "chroma.glsl", 10) });
			chain.Ensure(Output2560x1600());
			Assert::IsFalse(chain.QuantizerParameter("noise_amplitude", value), L"a non-quantiser hook is never read");
			ConfiguredShaderRule rule = CustomRule("sigma", "quant.glsl", 90);
			rule.parameters["noise_amplitude"] = "0.25";
			chain.Configure({ CustomRule("cfl", "chroma.glsl", 10), rule });
			chain.Ensure(Output2560x1600());
			Assert::IsTrue(chain.QuantizerParameter("noise_amplitude", value));
			Assert::AreEqual(0.25, value, 1e-6);
			Assert::IsFalse(chain.QuantizerParameter("motion_compensation", value), L"a parameter the hook does not declare");
			Assert::IsFalse(chain.QuantizerParameter(nullptr, value));
		}

		// W2-C8: Ensure expands `// VP_INCLUDE <id>` right after the read (the parsed text carries the module's passes)
		// and an unknown id fails only that load.
		TEST_METHOD(EnsureExpandsVpIncludesAndFailsAnUnknownId)
		{
			FakeShaders shaders;
			shaders.files["quant.glsl"] = "OUTPUT VP_OUTPUT_QUANTIZER\n// VP_INCLUDE motion.output_domain_search\nEND";
			shaders.files["bad.glsl"] = "CHROMA\n// VP_INCLUDE motion.nothing\n";
			CustomHookChain::Chain chain(shaders.Loader());
			chain.Configure({ CustomRule("sigma", "quant.glsl", 90), CustomRule("bad", "bad.glsl", 10) });
			chain.Ensure(Output2560x1600());
			bool expanded = false;
			for (const std::string& text : shaders.parsed)
				expanded = expanded || (text.find("//!SAVE MV") != std::string::npos && text.find("VP_INCLUDE") == std::string::npos);
			Assert::IsTrue(expanded, L"the parsed quantiser text carries the module's search passes");
			const std::vector<std::string> failures = chain.LoadFailures();
			Assert::AreEqual(size_t{ 1 }, failures.size());
			Assert::AreEqual(std::string("bad"), failures[0]);
		}

		// Owner 2026-11-11 22:39 (doc 91:108): the sigma-delta rule's motion compensation defaults ON; a rule's own value is kept;
		// the per-frame override never changes the configured value.
		TEST_METHOD(SigmaDeltaMotionCompensationDefaultsOnAndTheOverrideKeepsTheConfiguredValue)
		{
			FakeShaders shaders;
			pl_var_data mc{};
			pl_hook_par params[2]{};
			params[0] = shaders.parameter;
			params[1].name = "motion_compensation";
			params[1].type = PL_VAR_FLOAT;
			params[1].data = &mc;
			params[1].minimum.f = 0.0f;
			params[1].maximum.f = 1.0f;
			params[1].initial.f = 0.0f;   // the shader's own //!PARAM default stays 0.0
			auto loader = shaders.Loader();
			auto parse = loader.parse;
			loader.parse = [&](const std::string& source) -> const pl_hook*
			{
				const pl_hook* hook = parse(source);
				if (hook) { const_cast<pl_hook*>(hook)->parameters = params; const_cast<pl_hook*>(hook)->num_parameters = 2; }
				return hook;
			};
			shaders.files["sigma.glsl"] = "OUTPUT VP_OUTPUT_QUANTIZER\n//!PARAM motion_compensation\n";
			{
				CustomHookChain::Chain chain(loader);
				chain.Configure({ CustomRule("sigma", "sigma.glsl", 90) });
				chain.Ensure(Output2560x1600());
				double value = -1.0;
				Assert::IsTrue(chain.QuantizerConfigured("motion_compensation", value));
				Assert::AreEqual(1.0, value, 1e-9, L"default on (owner 2026-11-11 22:39, doc 91:108)");
				Assert::AreEqual(1.0f, mc.f, 1e-6f, L"applied to the hook");
				Assert::IsTrue(CustomHookChain::QuantizerOn(chain, "motion_compensation"));
				Assert::IsTrue(chain.SetQuantizerParameter("motion_compensation", 0.0));
				Assert::AreEqual(0.0f, mc.f, 1e-6f, L"the per-frame override reaches the hook");
				Assert::IsTrue(chain.QuantizerConfigured("motion_compensation", value) && value == 1.0, L"configured unchanged");
			}
			{
				CustomHookChain::Chain chain(loader);
				ConfiguredShaderRule rule = CustomRule("sigma", "sigma.glsl", 90);
				rule.parameters["motion_compensation"] = "0";   // param_motion_compensation: 0 keeps the plain gate
				chain.Configure({ rule });
				chain.Ensure(Output2560x1600());
				double value = -1.0;
				Assert::IsTrue(chain.QuantizerConfigured("motion_compensation", value) && value == 0.0);
				Assert::IsFalse(CustomHookChain::QuantizerOn(chain, "motion_compensation"));
			}
		}

		TEST_METHOD(LoadFailuresDropOnlyTheFailingHook)
		{
			FakeShaders shaders;
			shaders.files["good.glsl"] = "CHROMA";
			shaders.files["broken.glsl"] = "OUTPUT FAIL";
			shaders.files["template.glsl"] = "OUTPUT {{nope}}";
			shaders.files["nostage.glsl"] = "NOSTAGE";
			CustomHookChain::Chain chain(shaders.Loader());
			chain.Configure({ CustomRule("missing", "absent.glsl", 1),
				CustomRule("broken", "broken.glsl", 2),
				CustomRule("template", "template.glsl", 3),
				CustomRule("nostage", "nostage.glsl", 4),
				CustomRule("good", "good.glsl", 5) });
			chain.Ensure(Output2560x1600());
			std::vector<const pl_hook*> hooks;
			chain.Collect(false, hooks);
			Assert::AreEqual(size_t{ 1 }, hooks.size());
			// A failed OUTPUT hook must leave libplacebo's dither in place.
			Assert::IsFalse(chain.SuppressesDither(false));
			const size_t attempts = shaders.parsed.size();
			chain.Ensure(Output2560x1600());
			Assert::AreEqual(attempts, shaders.parsed.size(), L"Failures must not be retried every frame");
		}

		TEST_METHOD(HooksReloadOnlyWhenAUsedTemplateValueChanges)
		{
			FakeShaders shaders;
			shaders.files["quant.glsl"] = "OUTPUT {{output_width}}x{{output_height}}";
			CustomHookChain::Chain chain(shaders.Loader());
			chain.Configure({ CustomRule("sigma", "quant.glsl", 90) });

			Assert::IsFalse(chain.Ensure({}), L"Unknown output size must wait, not fail");
			Assert::AreEqual(size_t{ 0 }, shaders.parsed.size());
			auto values = Output2560x1600();
			Assert::IsTrue(chain.Ensure(values));
			values.sourceWidth = 1920;
			Assert::IsFalse(chain.Ensure(values));
			Assert::AreEqual(size_t{ 1 }, shaders.parsed.size());
			values.outputWidth = 1920;
			values.outputHeight = 1080;
			Assert::IsTrue(chain.Ensure(values));
			Assert::AreEqual(std::string("OUTPUT 1920x1080"), shaders.parsed.back());
			Assert::AreEqual(1, shaders.destroyed);
		}

		TEST_METHOD(CinemaOnlyHooksAreSkippedInLowLatency)
		{
			FakeShaders shaders;
			shaders.files["quant.glsl"] = "OUTPUT VP_OUTPUT_QUANTIZER";   // a quantiser (audit 2026-10-16: only those suppress the dither)
			shaders.files["judder.glsl"] = "CHROMA";
			CustomHookChain::Chain chain(shaders.Loader());
			CustomHookChain::VpvConfiguredShaderRule judder(CustomRule("judder", "judder.glsl", 50));
			judder.cinemaOnly = true;
			chain.Configure(std::vector<CustomHookChain::VpvConfiguredShaderRule>{
				CustomHookChain::VpvConfiguredShaderRule(CustomRule("sigma", "quant.glsl", 90)),
				judder
			});
			chain.Ensure(Output2560x1600());
			std::vector<const pl_hook*> cinema, game;
			chain.Collect(false, cinema);
			chain.Collect(true, game);
			Assert::AreEqual(size_t{ 2 }, cinema.size());
			Assert::AreEqual(size_t{ 1 }, game.size());
			Assert::IsTrue(chain.SuppressesDither(true), L"Dithering stages run in every profile");
			Assert::AreEqual(size_t{ 1 }, chain.ActiveDescriptions(true).size());
		}

		TEST_METHOD(RuntimeFailureLatchesUntilSelectionChanges)
		{
			FakeShaders shaders;
			shaders.files["quant.glsl"] = "OUTPUT VP_OUTPUT_QUANTIZER";   // a quantiser (audit 2026-10-16: only those suppress the dither)
			CustomHookChain::Chain chain(shaders.Loader());
			chain.Configure({ CustomRule("sigma", "quant.glsl", 90) });
			chain.Ensure(Output2560x1600());
			std::vector<const pl_hook*> hooks;
			chain.Collect(false, hooks);
			const uint64_t signature = hooks.front()->signature;
			const uint64_t unrelated = 7;
			Assert::IsFalse(chain.MarkRuntimeFailures(&unrelated, 1));
			Assert::IsTrue(chain.MarkRuntimeFailures(&signature, 1));
			hooks.clear();
			chain.Collect(false, hooks);
			Assert::IsTrue(hooks.empty());
			Assert::IsFalse(chain.SuppressesDither(false), L"Configured dither resumes after a runtime failure");
			chain.Ensure(Output2560x1600());
			Assert::AreEqual(size_t{ 1 }, shaders.parsed.size(), L"A latched hook is not rebuilt");

			const auto reset = chain.Configure({ CustomRule("sigma", "quant.glsl", 90) });
			Assert::AreEqual(size_t{ 1 }, reset.size());
			Assert::AreEqual(signature, reset.front());
			chain.Ensure(Output2560x1600());
			hooks.clear();
			chain.Collect(false, hooks);
			Assert::AreEqual(size_t{ 1 }, hooks.size());
		}

		TEST_METHOD(NoCustomRulesLeavesTheRenderPathUnchanged)
		{
			FakeShaders shaders;
			CustomHookChain::Chain chain(shaders.Loader());
			ConfiguredShaderRule nls = CustomRule("nls", "NLS.glsl", 10);
			nls.nls = true;
			chain.Configure({ nls });
			Assert::IsFalse(chain.Ensure(Output2560x1600()));
			std::vector<const pl_hook*> hooks;
			chain.Collect(false, hooks);
			Assert::IsTrue(hooks.empty());
			Assert::IsFalse(chain.SuppressesDither(false));
			Assert::AreEqual(size_t{ 0 }, chain.ConfiguredCount());
			Assert::IsTrue(shaders.parsed.empty());
		}

		TEST_METHOD(EnsureSettledSkipsRepeatedCallsAndReloadsOnUsedValuesOnly)
		{
			FakeShaders shaders;
			shaders.files["a.glsl"] = "OUTPUT {{output_width}} {{refresh_hz}}";
			auto loader = shaders.Loader();
			int reads = 0;
			const auto read = loader.read;
			loader.read = [&](const std::string& file, std::string& source, std::string& reason)
			{
				++reads;
				return read(file, source, reason);
			};
			CustomHookChain::Chain chain(loader);
			chain.Configure({ CustomRule("a", "a.glsl", 1) });
			auto values = Output2560x1600();
			Assert::IsTrue(chain.Ensure(values));
			Assert::IsFalse(chain.Ensure(values));
			Assert::IsFalse(chain.Ensure(values));
			Assert::AreEqual(1, reads);
			Assert::AreEqual(size_t{ 1 }, shaders.parsed.size());
			values.sourceFps = 50.0;   // not used by the source
			Assert::IsFalse(chain.Ensure(values));
			Assert::AreEqual(size_t{ 1 }, shaders.parsed.size());
			values.refreshHz = 50.0;   // used
			Assert::IsTrue(chain.Ensure(values));
			Assert::AreEqual(size_t{ 2 }, shaders.parsed.size());
			Assert::AreEqual(std::string("OUTPUT 2560 50"), shaders.parsed.back());
			// Configure invalidates the fast exit.
			chain.Configure({ CustomRule("a", "a.glsl", 1) });
			Assert::IsTrue(chain.Ensure(values));
			Assert::AreEqual(size_t{ 3 }, shaders.parsed.size());
		}

		TEST_METHOD(EnsureRetriesANotKnownYetEntryOnTheNextCall)
		{
			FakeShaders shaders;
			shaders.files["a.glsl"] = "OUTPUT {{output_width}}";
			shaders.files["b.glsl"] = "CHROMA";
			CustomHookChain::Chain chain(shaders.Loader());
			chain.Configure({ CustomRule("a", "a.glsl", 1), CustomRule("b", "b.glsl", 2) });
			CustomHookChain::TemplateValues values;
			Assert::IsTrue(chain.Ensure(values));   // b loads, a waits
			Assert::AreEqual(size_t{ 1 }, shaders.parsed.size());
			Assert::IsFalse(chain.Ensure(values));
			Assert::AreEqual(size_t{ 1 }, shaders.parsed.size());
			values.outputWidth = 1280;
			Assert::IsTrue(chain.Ensure(values));
			Assert::AreEqual(std::string("OUTPUT 1280"), shaders.parsed.back());
			Assert::IsFalse(chain.Ensure(values));
			Assert::AreEqual(size_t{ 2 }, shaders.parsed.size());
		}

		TEST_METHOD(LoadFailuresListsReadAndParseFailuresButNotQuantizers)
		{
			FakeShaders shaders;
			shaders.files["broken.glsl"] = "OUTPUT FAIL";
			shaders.files["quant.glsl"] = "OUTPUT FAIL VP_OUTPUT_QUANTIZER";
			shaders.files["good.glsl"] = "CHROMA";
			CustomHookChain::Chain chain(shaders.Loader());
			chain.Configure({ CustomRule("missing", "absent.glsl", 1),
				CustomRule("broken", "broken.glsl", 2),
				CustomRule("quant", "quant.glsl", 3),
				CustomRule("", "good.glsl", 4) });
			Assert::IsTrue(chain.LoadFailures().empty());
			chain.Ensure(Output2560x1600());
			const auto failures = chain.LoadFailures();
			Assert::AreEqual(size_t{ 2 }, failures.size());
			Assert::AreEqual(std::string("missing"), failures[0]);
			Assert::AreEqual(std::string("broken"), failures[1]);
			Assert::AreEqual(std::string("not loaded"), chain.QuantizerProblem());
		}

		// CF-D B (ADDENDUM 1): the "custom hooks" row is engaged by the host where the custom shader status is published
		// (LvrHostAccess.inl PublishCustomShaderStatus: SyncFallback(CustomHooksNotLoaded(customHooks.LoadFailures()))).
		// The site itself is pinned by tools/test_fallback_catalog_callers.py WiredCatalogSites; this is the same
		// composition on the chain: a hook that fails to load engages the row by name, a chain that loads releases it.
		TEST_METHOD(LoadFailuresEngageTheCustomHooksRowAndAFullLoadReleasesIt)
		{
			FakeShaders shaders;
			shaders.files["broken.glsl"] = "OUTPUT FAIL";
			shaders.files["good.glsl"] = "CHROMA";
			CustomHookChain::Chain chain(shaders.Loader());
			FallbackStatus::Registry reg;
			chain.Configure({ CustomRule("broken", "broken.glsl", 1), CustomRule("good", "good.glsl", 2) });
			chain.Ensure(Output2560x1600());
			const FallbackCatalog::Decision failed = FallbackCatalog::CustomHooksNotLoaded(chain.LoadFailures());
			Assert::IsTrue(failed.engaged, L"a hook that did not load is shown");
			Assert::AreEqual(std::string("custom hooks"), failed.id);
			Assert::IsTrue(failed.reason.find("broken") != std::string::npos, L"the failed hook is named");
			Assert::IsTrue(failed.reason.find("good") == std::string::npos, L"the loaded hook is not named");
			FallbackCatalog::Sync(reg, failed);
			Assert::IsTrue(reg.Engaged("custom hooks"), L"the Fallbacks registry carries the row");
			Assert::IsFalse(std::string(FallbackPlainText::Sentence(failed.id)).empty(), L"the one-time notice has its sentence");

			// Negative control: the same chain with only loadable hooks releases the row.
			chain.Configure({ CustomRule("good", "good.glsl", 2) });
			chain.Ensure(Output2560x1600());
			const FallbackCatalog::Decision loaded = FallbackCatalog::CustomHooksNotLoaded(chain.LoadFailures());
			Assert::IsFalse(loaded.engaged, L"every hook loaded: nothing to show");
			FallbackCatalog::Sync(reg, loaded);
			Assert::IsFalse(reg.Engaged("custom hooks"), L"released on the next publish");

			// Negative control: a failed output quantizer is reported by QuantizerProblem, not as a custom hook.
			FakeShaders quant;
			quant.files["quant.glsl"] = "OUTPUT FAIL VP_OUTPUT_QUANTIZER";
			CustomHookChain::Chain quantChain(quant.Loader());
			quantChain.Configure({ CustomRule("quant", "quant.glsl", 1) });
			quantChain.Ensure(Output2560x1600());
			Assert::IsFalse(FallbackCatalog::CustomHooksNotLoaded(quantChain.LoadFailures()).engaged);
		}

		TEST_METHOD(LoadFailuresNamesTheFileWhenTheRuleHasNoName)
		{
			FakeShaders shaders;
			shaders.files["broken.glsl"] = "OUTPUT FAIL";
			CustomHookChain::Chain chain(shaders.Loader());
			chain.Configure({ CustomRule("", "broken.glsl", 1) });
			chain.Ensure(Output2560x1600());
			const auto failures = chain.LoadFailures();
			Assert::AreEqual(size_t{ 1 }, failures.size());
			Assert::AreEqual(std::string("broken.glsl"), failures[0]);
		}

		TEST_METHOD(SetHookParameterMatchesTheTextRoundTrip)
		{
			struct Params
			{
				pl_var_data data[3]{};
				pl_hook_par par[3]{};
				pl_hook hook{};
				Params()
				{
					par[0].name = "f"; par[0].type = PL_VAR_FLOAT; par[0].data = &data[0];
					par[0].minimum.f = -2.0f; par[0].maximum.f = 10.0f;
					par[1].name = "s"; par[1].type = PL_VAR_SINT; par[1].data = &data[1];
					par[1].minimum.i = -5; par[1].maximum.i = 7;
					par[2].name = "u"; par[2].type = PL_VAR_UINT; par[2].data = &data[2];
					par[2].minimum.u = 1; par[2].maximum.u = 9;
					hook.parameters = par;
					hook.num_parameters = 3;
				}
			};
			const double nan = std::nan("");
			const double inputs[] = { 0.0, 3.0, -3.0, 2.5, -2.5, 100.0, -100.0, 1e12, -1e12, 0.3, nan, INFINITY };
			for (const char* name : { "f", "s", "u", "unknown" })
			{
				for (const double value : inputs)
				{
					Params direct, reference;
					char text[64];
					std::snprintf(text, sizeof(text), "%.9g", value);
					const bool expected = !CustomHookChain::ApplyHookParameters(&reference.hook, { { name, text } }).empty();
					const bool actual = CustomHookChain::SetHookParameter(&direct.hook, name, value);
					Assert::AreEqual(expected, actual);
					Assert::AreEqual(reference.data[0].f, direct.data[0].f);
					Assert::AreEqual(reference.data[1].i, direct.data[1].i);
					Assert::AreEqual(reference.data[2].u, direct.data[2].u);
				}
			}
			Params unnamed;
			unnamed.par[0].name = nullptr;
			Assert::IsFalse(CustomHookChain::SetHookParameter(&unnamed.hook, "f", 1.0));
			Assert::IsFalse(CustomHookChain::SetHookParameter(nullptr, "f", 1.0));
		}

		// GEM-029 + GEM-225 (G-T3 + verdict-V7.md:32): null name/hook/non-finite return false before any text path,
		// finite non-integral & clamped PL_VAR_FLOAT match "%.9g" + strtod + Bounded bit-for-bit, and int/uint keep text path.
		TEST_METHOD(SetHookParameterNullNonFiniteAndFloatDirectPath)
		{
			pl_hook_par par[3]{};
			pl_var_data data[3]{};
			par[0].name = "f"; par[0].type = PL_VAR_FLOAT; par[0].minimum.f = -2.0f; par[0].maximum.f = 5.0f; par[0].data = &data[0]; data[0].f = 1.0f;
			par[1].name = "s"; par[1].type = PL_VAR_SINT;  par[1].minimum.i = -4;    par[1].maximum.i = 4;    par[1].data = &data[1]; data[1].i = 1;
			par[2].name = "u"; par[2].type = PL_VAR_UINT;  par[2].minimum.u = 0;     par[2].maximum.u = 8;    par[2].data = &data[2]; data[2].u = 1;
			pl_hook hook{};
			hook.parameters = par;
			hook.num_parameters = 3;

			// Null name, null hook, and non-finite (including with null name) must return false without crashing or modifying data.
			const double nan = std::nan("");
			Assert::IsFalse(CustomHookChain::SetHookParameter(nullptr, nullptr, 1.5));
			Assert::IsFalse(CustomHookChain::SetHookParameter(&hook, nullptr, 1.5));
			Assert::IsFalse(CustomHookChain::SetHookParameter(&hook, nullptr, nan));
			Assert::IsFalse(CustomHookChain::SetHookParameter(nullptr, "f", nan));
			Assert::IsFalse(CustomHookChain::SetHookParameter(&hook, "f", nan));
			Assert::IsFalse(CustomHookChain::SetHookParameter(&hook, "f", INFINITY));
			Assert::IsFalse(CustomHookChain::SetHookParameter(&hook, "f", -INFINITY));
			Assert::AreEqual(1.0f, data[0].f);

			// Finite non-integral & clamped PL_VAR_FLOAT
			Assert::IsTrue(CustomHookChain::SetHookParameter(&hook, "f", 1.23456789123));
			char text[64];
			std::snprintf(text, sizeof(text), "%.9g", 1.23456789123);
			Assert::AreEqual(static_cast<float>(std::strtod(text, nullptr)), data[0].f);
			Assert::IsTrue(CustomHookChain::SetHookParameter(&hook, "f", 1e12));
			Assert::AreEqual(5.0f, data[0].f);
			Assert::IsTrue(CustomHookChain::SetHookParameter(&hook, "f", -1e12));
			Assert::AreEqual(-2.0f, data[0].f);

			// Non-integral int/uint keep text path (rounded and clamped)
			Assert::IsTrue(CustomHookChain::SetHookParameter(&hook, "s", -2.6));
			Assert::AreEqual(-3, data[1].i);
			Assert::IsTrue(CustomHookChain::SetHookParameter(&hook, "u", 3.6));
			Assert::AreEqual(4u, data[2].u);
		}

		TEST_METHOD(ChainPredicatesQuantizerDisabledSubmitsFileAndClearResetState)
		{
			FakeShaders shaders;
			shaders.files["C:\\shaders\\Prescale2x.glsl"] = "//!HOOK LUMA\n//!WIDTH LUMA.w 2 *\n//!HEIGHT LUMA.h 2 *\n";
			shaders.files["C:\\shaders\\SSimDownscaler.glsl"] = "CHROMA";
			shaders.files["C:\\shaders\\Quant.glsl"] = "OUTPUT VP_OUTPUT_QUANTIZER";

			CustomHookChain::Chain chain(shaders.Loader());
			Assert::IsFalse(chain.QuantizerLoaded());
			Assert::IsTrue(chain.QuantizerProblem().empty());
			Assert::IsFalse(chain.IsPrescalerHook(nullptr));
			Assert::IsFalse(chain.IsQuantizerHook(nullptr));

			CustomHookChain::VpvConfiguredShaderRule prescale(CustomRule("prescale", "C:\\shaders\\Prescale2x.glsl", 5, 0));
			CustomHookChain::VpvConfiguredShaderRule ssim(CustomRule("ssim", "C:\\shaders\\SSimDownscaler.glsl", 20, 1));
			ssim.cinemaOnly = true;
			CustomHookChain::VpvConfiguredShaderRule quant(CustomRule("sigma", "C:\\shaders\\Quant.glsl", 90, 2));

			chain.Configure(std::vector<CustomHookChain::VpvConfiguredShaderRule>{ prescale, ssim, quant });
			Assert::AreEqual(size_t{ 3 }, chain.ConfiguredCount());
			Assert::IsTrue(chain.Ensure(Output2560x1600()));

			std::vector<const pl_hook*> hooks;
			chain.Collect(false, hooks);
			Assert::AreEqual(size_t{ 3 }, hooks.size());
			Assert::AreEqual(size_t{ 3 }, chain.SubmittedCount(false));
			Assert::AreEqual(size_t{ 2 }, chain.SubmittedCount(true));

			// IsPrescalerHook & IsQuantizerHook with nullptr and wrong-stage negative controls.
			Assert::IsTrue(chain.IsPrescalerHook(hooks[0]));
			Assert::IsFalse(chain.IsPrescalerHook(nullptr));
			Assert::IsFalse(chain.IsPrescalerHook(hooks[1]));
			Assert::IsFalse(chain.IsPrescalerHook(hooks[2]));

			Assert::IsTrue(chain.IsQuantizerHook(hooks[2]));
			Assert::IsFalse(chain.IsQuantizerHook(nullptr));
			Assert::IsFalse(chain.IsQuantizerHook(hooks[0]));
			Assert::IsFalse(chain.IsQuantizerHook(hooks[1]));

			// Case-insensitive basename matching in SubmitsFile + cinema_only lowLatency negative control.
			Assert::IsTrue(chain.SubmitsFile("ssimdownscaler.glsl", false));
			Assert::IsTrue(chain.SubmitsFile("SSIMDOWNSCALER.GLSL", false));
			Assert::IsFalse(chain.SubmitsFile("ssimdownscaler.glsl", true));
			Assert::IsTrue(chain.SubmitsFile("prescale2x.glsl", true));
			Assert::IsFalse(chain.SubmitsFile("absent.glsl", false));

			// QuantizerLoaded() + MarkRuntimeFailures -> QuantizerProblem() == kQuantizerDisabled ("disabled").
			Assert::IsTrue(chain.QuantizerLoaded());
			Assert::IsTrue(chain.QuantizerProblem().empty());
			const uint64_t quantizerSig = hooks[2]->signature;
			Assert::IsTrue(chain.MarkRuntimeFailures(&quantizerSig, 1));
			Assert::IsFalse(chain.QuantizerLoaded());
			Assert::AreEqual(std::string(CustomHookChain::Chain::kQuantizerDisabled), chain.QuantizerProblem());
			Assert::AreEqual(std::string("disabled"), chain.QuantizerProblem());
			Assert::IsFalse(chain.SubmitsFile("quant.glsl", false));

			// Clear() destroys all loaded hooks and resets counts/flags.
			const int destroyedBeforeClear = shaders.destroyed;
			const pl_hook* oldPrescalerPtr = hooks[0];
			const pl_hook* oldQuantizerPtr = hooks[2];
			chain.Clear();
			Assert::AreEqual(destroyedBeforeClear + 3, shaders.destroyed);
			Assert::AreEqual(size_t{ 0 }, chain.ConfiguredCount());
			Assert::AreEqual(size_t{ 0 }, chain.SubmittedCount(false));
			Assert::IsFalse(chain.QuantizerLoaded());
			Assert::IsTrue(chain.QuantizerProblem().empty());
			Assert::IsFalse(chain.IsPrescalerHook(oldPrescalerPtr));
			Assert::IsFalse(chain.IsQuantizerHook(oldQuantizerPtr));
			Assert::IsFalse(chain.SubmitsFile("prescale2x.glsl", false));
		}
	};
}
