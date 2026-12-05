// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// LS-IN-SRM red, contract item 6 (SR-13; spec D:\codex\vp-handover\p3-audit\ls-in-srm-spec.md). An unrecognised
// `source_resolution` value in a profile is never only a log line: the parse raises a visible one-time notice / status entry
// that names the bad value and the value used instead. Route (blue, integrator round 2): core/lib/InvalidChoiceNotice.h
// (InvalidChoice::Report / SessionText / SessionCount / ResetSessionForTests) -> FallbackCatalog::InvalidSettingValues, entry id
// "invalid setting value", text "[<section>] source_resolution: '<bad>' is not recognised; using '<used>'".
// Old behaviour that fails it: VpvRendererSettings.cpp ReadProfile logs "invalid source_resolution ...; retaining base
// setting" with DebugLog only (no session entry, nothing visible). Negative control: valid values (auto, native, 1080) raise
// no entry, and the retired-value route (RetiredChoice) is not used for it.
#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/lib/InvalidChoiceNotice.h>
#include <VP-V/core/lib/RetiredChoiceNotice.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/tests/support/UniqueTempPath.h>

#include <fstream>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		// One profile section holding `body`, parsed as the host parses an applied rule; returns the effective value.
		std::string ParseSourceResolution(const std::string& body)
		{
			VpvTestSupport::ScopedTempFile file(VpvTestSupport::UniqueTempPath("vpv_sr13_source_resolution", ".cfg"));
			{
				std::ofstream out(file.path, std::ios::binary | std::ios::trunc);
				Assert::IsTrue(out.is_open(), L"SR-13: failed to write the fixture");
				out << "[vprenderer.Cinema]\n" << body;
			}
			ConfigFile config;
			Assert::IsTrue(config.Load(file.path, ConfigFile::ReadPolicy::Fresh), L"SR-13: the fixture loads");
			VpvRenderer::Fields fields;
			VpvRendererSettings::ReadProfile(config, "vprenderer.cinema", "Cinema", false, fields);
			return fields.sourceResolution;
		}

		// ROUTE: the session text of the config-parse notices, and the visible entry built from it.
		std::string NoticeText() { return InvalidChoice::SessionText(); }
		FallbackCatalog::Decision NoticeEntry() { return FallbackCatalog::InvalidSettingValues(NoticeText()); }

		bool Has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }
		std::wstring W(const std::string& s) { return std::wstring(s.begin(), s.end()); }
	}

	TEST_CLASS(SourceResolutionParseNoticeTests)
	{
	public:
		// Tier: CPU.
		TEST_METHOD(SR13UnrecognisedSourceResolutionIsShownWithTheValueUsed)
		{
			InvalidChoice::ResetSessionForTests();
			RetiredChoice::ResetSessionForTests();
			// Negative control: valid values (the two keywords and a height in lines) parse to themselves and raise nothing.
			for (const char* valid : { "auto", "native", "1080" })
			{
				const std::string used = ParseSourceResolution(std::string("source_resolution: ") + valid + "\n");
				Assert::AreEqual(std::string(valid), used, W(std::string("control: a valid value is used: ") + valid).c_str());
				Assert::IsFalse(Has(NoticeText(), "source_resolution"), W("control: a valid value raises no entry: " + NoticeText()).c_str());
			}
			Assert::IsFalse(NoticeEntry().engaged, L"control: no entry engaged by valid values");
			Assert::IsTrue(InvalidChoice::SessionCount() == 0, L"control: valid values report nothing");
			// The bad value: the value used is whatever the parse kept (the Fields default); the entry names both.
			const std::string bad = "sharpest";
			const std::string used = ParseSourceResolution("source_resolution: " + bad + "\n");
			Assert::AreNotEqual(bad, used, L"fixture: the bad value is not applied");
			const FallbackCatalog::Decision shown = NoticeEntry();
			const std::string detail = "entry '" + shown.id + "': " + shown.reason;
			Logger::WriteMessage((detail + "\n").c_str());
			Assert::IsTrue(shown.engaged, W("an unrecognised source_resolution is a visible entry: " + detail).c_str());
			Assert::AreEqual(std::string("invalid setting value"), shown.id, L"the entry id");
			// The section's spelling (as given or normalised) is the parser's; the rest of the sentence is the contract's.
			const std::string sentence = "] source_resolution: '" + bad + "' is not recognised; using '" + used + "'";
			Assert::IsTrue(Has(NoticeText(), "[vprenderer.") && Has(NoticeText(), sentence),
				W("the session sentence (section, key, bad value, value used): " + NoticeText()).c_str());
			Assert::IsTrue(InvalidChoice::SessionCount() == 1, L"one report for the bad value");
			Assert::IsTrue(RetiredChoice::SessionCount() == 0, L"control: a bad value is not a retired value");
			Assert::IsTrue(Has(shown.reason, "source_resolution"), W("the entry names the key: " + detail).c_str());
			Assert::IsTrue(Has(shown.reason, bad), W("the entry names the bad value: " + detail).c_str());
			Assert::IsTrue(Has(shown.reason, used), W("the entry names the value used (" + used + "): " + detail).c_str());
			// One-time: parsing the same bad value again does not add a second notice.
			const std::string once = NoticeText();
			ParseSourceResolution("source_resolution: " + bad + "\n");
			Assert::AreEqual(once, NoticeText(), L"one notice per session for the same bad value");
			Assert::IsTrue(InvalidChoice::SessionCount() == 1, L"re-parsing adds no second report");
			InvalidChoice::ResetSessionForTests();
			RetiredChoice::ResetSessionForTests();
		}
	};
}
