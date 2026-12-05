// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// SW-CONFIGGUI item 1 (CB-D-8): VpvRendererSettings::ReadProfile parsed
// source_resolution_auto_min_confidence with a raw std::strtod while the rest of the file uses copies of the host's
// ParseDouble (LibplaceboVideoRenderer.cpp ParseDouble: std::stod over the trimmed text, every character consumed,
// finite). A refused value was log-only (DebugLog "retaining base setting"), so nothing on screen said the profile
// value was ignored (rule: no silent fallbacks). The fix parses it with the host rule and records a refused value in
// pipelineSettingsProblems (shown under "Fallbacks engaged").
#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/tests/support/UniqueTempPath.h>

#include <cmath>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VpvRendererSettingsParseTest
{
	namespace
	{
		const char* const kKey = "source_resolution_auto_min_confidence";

		// A value the parse cannot produce from any probe below: whether the profile value replaced it is visible.
		const double kSentinel = 0.25;

		std::wstring Wide(const std::string& text)
		{
			return std::wstring(text.begin(), text.end());
		}

		// The host's rule, as LibplaceboVideoRenderer.cpp ParseDouble states it (the oracle of the parity check), plus
		// the key's documented range 0..1 (VpvRendererSettings.cpp: "v >= 0.0 && v <= 1.0").
		bool HostRuleAccepts(const std::string& raw, double& parsed)
		{
			const std::string trimmed = ConfigFile::Trim(raw);
			try
			{
				size_t consumed = 0;
				parsed = std::stod(trimmed, &consumed);
				if (consumed != trimmed.size() || !std::isfinite(parsed))
					return false;
			}
			catch (const std::exception&)
			{
				return false;
			}
			return parsed >= 0.0 && parsed <= 1.0;
		}

		struct Outcome
		{
			double value = kSentinel;
			std::string problems;
		};

		// One profile section holding only the key, in a file named vpv.cfg inside its own temp folder: ReadProfile
		// then reads that file directly (IsLoadedVpvSidecarPath), never a stray %TEMP%\vpv.cfg.
		Outcome ReadOne(const std::string& raw)
		{
			VpvTestSupport::ScopedTempDir dir("vpv-swc-parse");
			const std::string path = dir.path + "\\" + Vpv::SidecarConfig::kFilename;
			{
				std::ofstream out(path, std::ios::binary | std::ios::trunc);
				Assert::IsTrue(out.is_open(), L"the fixture file opens");
				out << "[vprenderer.Default]\n" << kKey << ": " << raw << "\n";
			}
			ConfigFile config;
			Assert::IsTrue(config.Load(path, ConfigFile::ReadPolicy::Fresh), L"the fixture loads");
			std::string loaded;
			Assert::IsTrue(config.TryGetString("vprenderer.default", kKey, loaded), L"the fixture holds the key");
			VpvRenderer::Fields fields;
			fields.sourceResolutionAutoMinConfidence = kSentinel;
			VpvRendererSettings::ReadProfile(config, "vprenderer.default", "Default", false, fields);
			Outcome outcome;
			outcome.value = fields.sourceResolutionAutoMinConfidence;
			outcome.problems = fields.pipelineSettingsProblems;
			return outcome;
		}
	}

	TEST_CLASS(VpvRendererSettingsParseTests)
	{
	public:
		// The two values the plan names: "0.5x" (trailing text) and "2" (outside 0..1) are refused, the setting keeps
		// its value, and the refusal is a visible problem line naming the key and the value.
		// Fails on base: base refuses both but only through DebugLog; pipelineSettingsProblems stays empty.
		TEST_METHOD(MinConfidenceRejectsTrailingTextAndOutOfRangeVisibly)
		{
			for (const char* raw : { "0.5x", "2" })
			{
				const Outcome o = ReadOne(raw);
				const std::wstring label = Wide(std::string(" for '") + raw + "'");
				Assert::AreEqual(kSentinel, o.value, (L"the refused value replaced the setting" + label).c_str());
				Assert::IsTrue(o.problems.find(kKey) != std::string::npos,
					(L"no visible problem line names source_resolution_auto_min_confidence" + label + L": '" +
						Wide(o.problems) + L"'").c_str());
				Assert::IsTrue(o.problems.find(raw) != std::string::npos,
					(L"the problem line does not quote the refused value" + label).c_str());
			}
			// Negative control: a valid value is applied and leaves no problem line.
			const Outcome valid = ReadOne("0.5");
			Assert::AreEqual(0.5, valid.value, L"negative control: 0.5 is applied");
			Assert::IsTrue(valid.problems.find(kKey) == std::string::npos, L"negative control: a valid value raises no problem line");
		}

		// Parity with the host's rule over a string set derived from its four clauses (trim, whole-text consumption,
		// finite, std::stod's own range check) plus the key's 0..1 range: every string the host rule accepts is
		// applied with the host's value; every string it refuses leaves the setting and is a visible problem.
		// Fails on base: "1e-400" underflows; std::stod reports out_of_range (host refuses), the raw strtod path
		// ignored errno and applied 0.0. Base also has no problem line for any refused string.
		TEST_METHOD(MinConfidenceParsesExactlyAsTheHostRule)
		{
			const std::vector<std::string> probes = {
				// accepted by both forms of number text, inside the range
				"0", "1", "0.5", "1.0", ".5", "+0.5", "5e-1", "0.000001",
				// range edges and just outside
				"-0", "-0.1", "1.0000001", "2",
				// whole-text consumption
				"0.5x", "0.5.1", "0,5", "x0.5",
				// finite
				"nan", "inf", "-inf",
				// std::stod's out_of_range (overflow and underflow)
				"1e400", "1e-400",
			};
			int accepted = 0;
			int refused = 0;
			for (const std::string& raw : probes)
			{
				double expected = 0.0;
				const bool hostAccepts = HostRuleAccepts(raw, expected);
				const Outcome o = ReadOne(raw);
				const std::wstring label = Wide(" for '" + raw + "'");
				if (hostAccepts)
				{
					++accepted;
					Assert::AreEqual(expected, o.value, (L"the host rule accepts it; VP-V did not apply it" + label).c_str());
					Assert::IsTrue(o.problems.find(kKey) == std::string::npos,
						(L"the host rule accepts it; VP-V reported a problem" + label).c_str());
				}
				else
				{
					++refused;
					Assert::AreEqual(kSentinel, o.value, (L"the host rule refuses it; VP-V applied it" + label).c_str());
					Assert::IsTrue(o.problems.find(kKey) != std::string::npos,
						(L"the host rule refuses it; no visible problem line" + label).c_str());
				}
			}
			// Negative control on the oracle itself: both outcomes occur, so neither branch is vacuous.
			Assert::IsTrue(accepted >= 5 && refused >= 10, L"negative control: the probe set exercises both outcomes");
			double underflow = 0.0;
			Assert::IsFalse(HostRuleAccepts("1e-400", underflow), L"negative control: std::stod refuses an underflow");
		}
	};
}
