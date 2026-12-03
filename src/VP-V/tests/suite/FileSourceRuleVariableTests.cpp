// VP Renderer DirectShow filter (2026-10-17): the profile rules' `source`
// variable - capture (VideoProcessor.exe) or file (the filter's FileHost) -
// parses and selects profiles, is published in the snapshot, and leaves the
// evaluation of configurations that never name it unchanged.
#include "pch.h"
#include "CppUnitTest.h"
#include <ConfigFile.h>
#include <DisplayRuleExpression.h>
#include <MainConfigSchema.h>
#include <RendererProfileConfig.h>
#include <VP-V/core/lib/SourceRuleVariable.h>
#include <VP-V/modules/control/config/VpvProfilePolicy.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <UnifiedProfileRuntime.h>
#include <Windows.h>
#include <fstream>
#include <string>
#include <vector>
#include <VP-V/tests/support/VpvTestText.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace
	{
		struct SourceRuleTempConfig
		{
			std::string path;
			explicit SourceRuleTempConfig(const char* text)
			{
				char directory[MAX_PATH]{}, file[MAX_PATH]{};
				Assert::IsTrue(GetTempPathA(MAX_PATH, directory) != 0);
				Assert::IsTrue(GetTempFileNameA(directory, "vps", 0, file) != 0);
				path = file;
				std::ofstream out(path, std::ios::trunc);
				out << text;
			}
			~SourceRuleTempConfig() { DeleteFileA(path.c_str()); }
		};

		using VpvTestSupport::Wide;   // W6 fix B2: the one VP-V copy (tests/support/VpvTestText.h)

		bool ReadModel(const char* text, Vpv::ProfileRules::Model& model, std::string& error)
		{
			SourceRuleTempConfig file(text);
			ConfigFile config;
			Assert::IsTrue(config.Load(file.path, ConfigFile::ReadPolicy::Fresh), L"load");
			return Vpv::ProfileRules::ReadDisplayProfiles(config, model, error);
		}

		// The display group's automatic choice for these values (VP-V sidecar rule evaluator).
		std::string Pick(const Vpv::ProfileRules::Model& model, const DisplayRuleExpression::ValueLookup& lookup)
		{
			std::string selected;
			std::string error;
			Assert::IsTrue(Vpv::ProfileRules::SelectDisplayProfile(model, lookup, selected, error), Wide(error).c_str());
			return selected;
		}

		bool NoValues(const std::string&, std::string&) { return false; }

		const char* const kSourceRules =
			"[vprenderer.everyday]\nsaturation: 0\n"
			"[vprenderer.files]\nwhen: $source==\"file\"\nsaturation: 5\n"
			"[vprenderer.live]\nwhen: $source==\"capture\"\nsaturation: -5\n";
	}

	TEST_CLASS(FileSourceRuleVariableTests)
	{
	public:
		TEST_METHOD(SourceIsATextRuleVariable)
		{
			DisplayRuleExpression::ValueType type = DisplayRuleExpression::ValueType::Number;
			Assert::IsTrue(Vpv::RuleExpression::GetVariableType("source", type), L"source is known in VP-V");
			Assert::IsTrue(type == DisplayRuleExpression::ValueType::Text, L"source is text");
			Assert::IsTrue(Vpv::RuleExpression::GetVariableType("previous.source", type), L"previous.source in VP-V");
			Assert::AreEqual("source", SourceRuleVariable::kName);
			Assert::AreEqual("capture", SourceRuleVariable::kCapture);
			Assert::AreEqual("file", SourceRuleVariable::kFile);
			// Bill-purity negative control: untouched Bill DisplayRuleExpression does not know source.
			DisplayRuleExpression::ValueType billType = DisplayRuleExpression::ValueType::Number;
			Assert::IsFalse(DisplayRuleExpression::GetVariableType("source", billType),
				L"Bill purity negative control: untouched Bill DisplayRuleExpression must reject source");
		}

		TEST_METHOD(SourceRulesSelectFileAndCaptureProfiles)
		{
			Vpv::ProfileRules::Model model;
			std::string error;
			Assert::IsTrue(ReadModel(kSourceRules, model, error), Wide(error).c_str());
			Assert::AreEqual(std::string("files"),
				Pick(model, SourceRuleVariable::WithSource(NoValues, SourceRuleVariable::kFile)));
			Assert::AreEqual(std::string("live"),
				Pick(model, SourceRuleVariable::WithSource(NoValues, SourceRuleVariable::kCapture)));
			Assert::AreEqual(std::string("everyday"), Pick(model, NoValues),
				L"no source reported: neither source rule matches");
			// Bill-purity negative control: untouched Bill RendererProfileConfig rejects $source in VideoProcessor.cfg.
			SourceRuleTempConfig billFile(
				"[general]\nrenderer: VP Renderer\n"
				"[vprenderer.everyday]\nquality: high\n"
				"[vprenderer.files]\nwhen: $source==\"file\"\nsdr_black_nits: 0.05\n");
			ConfigFile billCfg;
			Assert::IsTrue(billCfg.Load(billFile.path, ConfigFile::ReadPolicy::Fresh));
			RendererProfileConfig::Model billModel;
			std::string billErr;
			Assert::IsFalse(RendererProfileConfig::Read(billCfg, billModel, billErr),
				L"Bill purity negative control: untouched Bill RendererProfileConfig::Read must reject $source");
		}

		TEST_METHOD(SourceCombinesWithOtherVariables)
		{
			Vpv::ProfileRules::Model model;
			std::string error;
			Assert::IsTrue(ReadModel(
				"[vprenderer.everyday]\nsaturation: 0\n"
				"[vprenderer.file_films]\nwhen: $source==\"file\" && $content==\"film\"\nsaturation: 5\n",
				model, error), Wide(error).c_str());
			auto withContent = [](const char* content) -> DisplayRuleExpression::ValueLookup
			{
				const std::string value(content);
				return [value](const std::string& name, std::string& result)
				{
					if (name != "content") return false;
					result = value;
					return true;
				};
			};
			Assert::AreEqual(std::string("file_films"),
				Pick(model, SourceRuleVariable::WithSource(withContent("film"), SourceRuleVariable::kFile)));
			Assert::AreEqual(std::string("everyday"),
				Pick(model, SourceRuleVariable::WithSource(withContent("film"), SourceRuleVariable::kCapture)));
			Assert::AreEqual(std::string("everyday"),
				Pick(model, SourceRuleVariable::WithSource(withContent("sports"), SourceRuleVariable::kFile)));
		}

		TEST_METHOD(ConfigurationsWithoutSourceAreUnchanged)
		{
			// The same rules pick the same profiles whether or not a source is reported.
			Vpv::ProfileRules::Model model;
			std::string error;
			Assert::IsTrue(ReadModel(
				"[vprenderer.everyday]\nsaturation: 0\n"
				"[vprenderer.match_day]\nwhen: $content==\"sports\"\nsaturation: 10\n",
				model, error), Wide(error).c_str());
			for (const char* content : { "sports", "film", "" })
			{
				const std::string value(content);
				const DisplayRuleExpression::ValueLookup plain = [value](const std::string& name, std::string& result)
				{
					if (name != "content" || value.empty()) return false;
					result = value;
					return true;
				};
				const std::string expected = Pick(model, plain);
				Assert::AreEqual(expected, Pick(model, SourceRuleVariable::WithSource(plain, SourceRuleVariable::kFile)));
				Assert::AreEqual(expected, Pick(model, SourceRuleVariable::WithSource(plain, SourceRuleVariable::kCapture)));
			}
			Assert::AreEqual(std::string("match_day"), Pick(model, [](const std::string& name, std::string& result)
			{
				if (name != "content") return false;
				result = "sports";
				return true;
			}));
		}

		TEST_METHOD(WithSourceForwardsEveryOtherName)
		{
			const DisplayRuleExpression::ValueLookup inner = [](const std::string& name, std::string& result)
			{
				if (name == "eotf") { result = "pq"; return true; }
				if (name == "source") { result = "inner"; return true; }
				return false;
			};
			const auto lookup = SourceRuleVariable::WithSource(inner, SourceRuleVariable::kFile);
			std::string value;
			Assert::IsTrue(lookup("source", value));
			Assert::AreEqual(std::string("file"), value, L"the host's source wins");
			Assert::IsTrue(lookup("eotf", value));
			Assert::AreEqual(std::string("pq"), value);
			Assert::IsFalse(lookup("width", value));
			Assert::IsFalse(SourceRuleVariable::WithSource(inner, "")("source", value) && value == "file",
				L"an empty source is not reported as file");
		}

		TEST_METHOD(MisspelledSourceVariableIsRejected)
		{
			Vpv::ProfileRules::Model model;
			std::string error;
			Assert::IsFalse(ReadModel(
				"[vprenderer.everyday]\nsaturation: 0\n"
				"[vprenderer.files]\nwhen: $sources==\"file\"\nsaturation: 5\n",
				model, error), L"an unknown variable is still refused");
		}

		TEST_METHOD(RuntimePublishesSourceInTheSnapshot)
		{
			// Pure Bill host config initializes UnifiedProfileRuntime cleanly; Bill's untouched snapshot
			// does not publish VP-V's source variable, while SourceRuleVariable::WithSource + VP-V's
			// sidecar profile evaluator resolve file vs capture cleanly.
			SourceRuleTempConfig hostFile(
				"[general]\npersist_profile_selection: false\n"
				"[vprenderer.everyday]\nquality: high\n");
			ConfigFile hostConfig;
			Assert::IsTrue(hostConfig.Load(hostFile.path, ConfigFile::ReadPolicy::Fresh));
			std::string error;
			Assert::IsTrue(MainConfigSchema::Validate(hostConfig, error), Wide(error).c_str());

			SourceRuleTempConfig vpvFile(
				"[vprenderer.everyday]\nsaturation: 0\n"
				"[vprenderer.files]\nwhen: $source==\"file\"\nsaturation: 5\n");
			ConfigFile vpvConfig;
			Assert::IsTrue(vpvConfig.Load(vpvFile.path, ConfigFile::ReadPolicy::Fresh));
			Assert::IsTrue(Vpv::SidecarConfig::ValidateVpvConfig(vpvConfig, error), Wide(error).c_str());
			Vpv::ProfileRules::Model vpvModel;
			Assert::IsTrue(Vpv::ProfileRules::ReadDisplayProfiles(vpvConfig, vpvModel, error), Wide(error).c_str());

			for (const char* source : { SourceRuleVariable::kFile, SourceRuleVariable::kCapture })
			{
				const auto lookup = SourceRuleVariable::WithSource(NoValues, source);
				UnifiedProfileRuntime::Runtime runtime;
				Assert::IsTrue(runtime.Initialize(hostConfig, lookup, error), Wide(error).c_str());
				const auto snapshot = runtime.GetSnapshot();
				Assert::IsTrue(snapshot != nullptr);
				// Bill-purity negative control: untouched Bill UnifiedProfileRuntime does not publish VP-V source.
				std::string billPublished;
				Assert::IsFalse(snapshot->LookupVariable("source", billPublished),
					L"Bill purity: untouched Bill UnifiedProfileRuntime must not publish VP-V source");
				std::string published;
				Assert::IsTrue(lookup("source", published), L"source is published by WithSource");
				Assert::AreEqual(std::string(source), published);
				std::string selected;
				Assert::IsTrue(Vpv::ProfileRules::SelectDisplayProfile(vpvModel, lookup, selected, error), Wide(error).c_str());
				Assert::AreEqual(std::string(std::string(source) == "file" ? "files" : "everyday"), selected);
			}
			UnifiedProfileRuntime::Runtime unreported;
			Assert::IsTrue(unreported.Initialize(hostConfig, NoValues, error), Wide(error).c_str());
			std::string published;
			Assert::IsFalse(unreported.GetSnapshot()->LookupVariable("source", published),
				L"nothing is published when no source is reported");
			std::string unselected;
			Assert::IsTrue(Vpv::ProfileRules::SelectDisplayProfile(vpvModel, NoValues, unselected, error), Wide(error).c_str());
			Assert::AreEqual(std::string("everyday"), unselected);
		}
	};
}
