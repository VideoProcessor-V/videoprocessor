// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// M2 P3-0 identity kit, schema layer (doc 52 section 1.4): every renderer key of the frozen settings corpus
// (tests/vpv/settings-identity-corpus.txt, "key=value" cases) through RendererProfileConfig::ValidateBaseSetting
// and ValidateProfileSetting for every profile group, and every rule key of the startup schema
// (MainConfigSchema, [general] and the other rule lists) at probe values through MainConfigSchema::Validate,
// with the error text. Moving the VP-V validators out of RendererProfileConfig.h / MainConfigSchema.h
// (a registered SettingsExtension) must leave src\VP-V\tests\golden\schema-validation.golden.txt unchanged.
//
// The checked keys are the ones recorded in the golden (not the current rule lists), so a key that
// stops being validated shows up as a differing line. Regenerate with VP_TEST_REGOLDEN=1 after review.

#include "SettingsTestSupport.h"

#include <ConfigFile.h>
#include <MainConfigSchema.h>
#include <RendererProfileConfig.h>
#include <VP-V/host/ProfileSchemaHooks.h>
#include <VP-V/modules/control/config/VpvStartupSchema.h>

#include <cstdlib>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace SchemaValidationGoldenTest
{
	using namespace SettingsTestSupport;

	namespace
	{
		std::string GoldenPath() { return RepoRoot() + "src\\VP-V\\tests\\golden\\schema-validation.golden.txt"; }

		std::string Normalise(std::string text)
		{
			text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
			return text;
		}

		const char* const kGroups[] = { "input", "scaling", "motion", "display", "output", "viewport" };
		const char* const kMainProbes[] = { "on", "off", "true", "0", "1", "-1", "2.5", "1000", "auto", "zzz_invalid", "" };

		std::string OneLine(std::string s)
		{
			for (char& c : s) if (c == '\n' || c == '\r') c = ' ';
			return s;
		}

		bool ValidateCombinedProfileSetting(const char* group, const std::string& key,
			const std::string& value, std::string& expected)
		{
			if (RendererProfileConfig::ValidateProfileSetting(group, key, value, expected))
				return true;
			using Verdict = RendererProfileConfig::ProfileSchemaHooks::Verdict;
			const Verdict v = RendererProfileConfig::ProfileSchemaHooks::Validate(group, key, value);
			if (v == Verdict::Valid)
			{
				expected.clear();
				return true;
			}
			if (v == Verdict::Invalid)
			{
				expected.clear();
				return false;
			}
			return false;
		}

		bool ValidateCombinedBaseSetting(const std::string& key, const std::string& value)
		{
			if (RendererProfileConfig::ValidateBaseSetting(key, value))
				return true;
			using Verdict = RendererProfileConfig::ProfileSchemaHooks::Verdict;
			for (const char* group : kGroups)
			{
				if (RendererProfileConfig::ProfileSchemaHooks::Validate(group, key, value) == Verdict::Valid)
					return true;
			}
			return RendererProfileConfig::ProfileSchemaHooks::Validate("base", key, value) == Verdict::Valid;
		}

		std::string ProfileLine(const std::string& key, const std::string& value)
		{
			std::ostringstream o;
			o << key << "=" << value << " | base=" << (ValidateCombinedBaseSetting(key, value) ? 1 : 0);
			for (const char* group : kGroups)
			{
				std::string expected;
				const bool ok = ValidateCombinedProfileSetting(group, key, value, expected);
				o << " | " << group << "=" << (ok ? 1 : 0);
				if (!ok) o << ":" << OneLine(expected);
			}
			return o.str();
		}

		class MainEvaluator
		{
		public:
			MainEvaluator()
			{
				char temp[MAX_PATH] = {};
				GetTempPathA(MAX_PATH, temp);
				folder_ = std::string(temp) + "vp-schema-tests-" + std::to_string(GetCurrentProcessId()) + "\\";
				CreateDirectoryA(folder_.c_str(), nullptr);
			}
			~MainEvaluator()
			{
				for (int i = 0; i < counter_; ++i) DeleteFileA((folder_ + "c" + std::to_string(i) + ".cfg").c_str());
				RemoveDirectoryA(folder_.c_str());
			}
			std::string Line(const std::string& section, const std::string& key, const std::string& value)
			{
				const std::string path = folder_ + "c" + std::to_string(counter_++) + ".cfg";
				{
					std::ofstream out(path, std::ios::trunc | std::ios::binary);
					out << "[" << section << "]\n" << key << ": " << value << "\n";
				}
				ConfigFile config;
				std::ostringstream o;
				o << "[" << section << "] " << key << "=" << value << " -> ";
				if (!config.Load(path, ConfigFile::ReadPolicy::Fresh)) { o << "not loaded"; return o.str(); }
				std::string error;
				if (section != "general")
				{
					const auto verdict = MainConfigSchema::SchemaHooks::ValidateUnknownStartupKey(section, key, value, error);
					if (verdict == SettingsExtension::Verdict::Valid)
					{
						o << "ok";
						return o.str();
					}
					if (verdict == SettingsExtension::Verdict::Invalid)
					{
						o << OneLine(error);
						return o.str();
					}
				}
				const bool ok = MainConfigSchema::Validate(config, error);
				o << (ok ? "ok" : OneLine(error));
				return o.str();
			}
		private:
			std::string folder_;
			int counter_ = 0;
		};

		std::vector<ConfigSchema::KeyRule> RulesForKeys(const std::vector<const char*>& keys)
		{
			std::vector<ConfigSchema::KeyRule> rules;
			rules.reserve(keys.size());
			for (const char* key : keys)
				rules.push_back(ConfigSchema::Any(key));
			return rules;
		}

		// Complete Bill v2.0.11-beta rule lists matching MainConfigSchema.h so VP_TEST_REGOLDEN=1
		// never drops any Bill startup section or key.
		std::vector<std::pair<std::string, std::vector<ConfigSchema::KeyRule>>> MainRuleLists()
		{
			const std::vector<const char*> commandLineKeys = {
				"fullscreen", "windowedfullscreenmode", "windowed_fullscreen_mode",
				"fullscreen_monitor_name", "fullscreen_monitor_session_mode", "renderer",
				"hide_legacy_renderers", "queue_size", "capture_device", "frame_offset",
				"video_conversion", "container_colorspace", "hdr_colorspace", "hdr_luminance",
				"renderer_start_stop_time_method", "renderer_nominal_range",
				"renderer_transfer_function", "renderer_transfer_matrix", "renderer_primaries",
				"scene_detect", "scene", "disable_detection_features", "scene_correction_mode",
				"scene_correction_basic", "subtitle_reposition", "dolby_vision_tunnel",
				"newlldv", "new_lldv", "interface", "noui", "no_ui", "startminimized",
				"start_minimized", "capture_input", "switch_refresh_rate",
				"persist_profile_selection", "profile_change_display_seconds", "scale_osd",
				"stats_osd_size_percent", "present_every_vsync", "presentation_queue_depth"
			};
			std::vector<const char*> generalKeys = commandLineKeys;
			generalKeys.push_back("bounded_invalid_capture_recovery");

			const std::vector<const char*> queueKeys = {
				"when", "shortcut", "cycle_shortcut", "queue_size", "lead_frames",
				"target_frames", "active_picture_lookahead_frames", "startup_preroll_frames",
				"steady_reserve_frames", "reset_after_render_restart_seconds",
				"reset_queue_too_large_percent"
			};
			const std::vector<const char*> directShowKeys = {
				"presentation_lead_frames", "frame_offset", "video_conversion",
				"container_colorspace", "hdr_colorspace", "hdr_luminance",
				"renderer_start_stop_time_method", "renderer_nominal_range",
				"renderer_transfer_function", "renderer_transfer_matrix", "renderer_primaries"
			};
			const std::vector<const char*> vpRendererInputKeys = {
				"video_conversion", "container_colorspace", "hdr_colorspace", "hdr_luminance"
			};
			const std::vector<const char*> deckLinkKeys = {
				"rgb_8bit_packing", "rgb_10bit_packing", "rgb_12bit_packing"
			};
			const std::vector<const char*> conversionKeys = {
				"conversion_method", "min_core_count", "max_core_count", "chroma_downsampling"
			};
			const std::vector<const char*> ppmKeys = { "ppm" };
			const std::vector<const char*> recoveryKeys = {
				"reset_after_render_restart_seconds", "reset_queue_too_large_percent"
			};
			const std::vector<const char*> lldvKeys = {
				"dolby_vision_tunnel", "when", "shortcut", "cycle_shortcut",
				"max_cll", "max_fall", "mastering_min_luminance", "mastering_max_luminance"
			};
			const std::vector<const char*> loggingKeys = {
				"enabled", "debug", "auto_raster_diagnostics", "debug_log_retention"
			};
			return {
				{ "general", MainConfigSchema::WithVpKeys("general", RulesForKeys(generalKeys)) },
				{ "command_line", MainConfigSchema::WithVpKeys("general", RulesForKeys(commandLineKeys)) },
				{ "queue", MainConfigSchema::WithVpKeys("queue", RulesForKeys(queueKeys)) },
				{ "directshow", RulesForKeys(directShowKeys) },
				{ "vprenderer.input_processing", RulesForKeys(vpRendererInputKeys) },
				{ "decklink", MainConfigSchema::WithVpKeys("decklink", RulesForKeys(deckLinkKeys)) },
				{ "directshow.conversion", RulesForKeys(conversionKeys) },
				{ "directshow.ppm", RulesForKeys(ppmKeys) },
				{ "queue_recovery", RulesForKeys(recoveryKeys) },
				{ "lldv", RulesForKeys(lldvKeys) },
				{ "logging", MainConfigSchema::WithVpKeys("logging", RulesForKeys(loggingKeys)) },
			};
		}

		// Extra Bill v2.0.11-beta profile-key probes (beyond the frozen pre-v2.0.11 corpus),
		// covering the 4 new profile keys and negative screen_edge_padding bounds.
		const std::pair<const char*, const char*> kV211ProfileProbes[] = {
			{ "assume_p3_mastering", "on" },
			{ "assume_p3_mastering", "off" },
			{ "assume_p3_mastering", "zzz_invalid" },
			{ "picture_alignment_mode", "manual" },
			{ "picture_alignment_mode", "auto" },
			{ "picture_alignment_mode", "zzz_invalid" },
			{ "subtitle_in_picture_aspect_max", "none" },
			{ "subtitle_in_picture_aspect_max", "2.39" },
			{ "subtitle_in_picture_aspect_max", "0.5" },
			{ "subtitle_in_picture_aspect_max", "zzz_invalid" },
			{ "ar_oscillation_protection_seconds", "0" },
			{ "ar_oscillation_protection_seconds", "5" },
			{ "ar_oscillation_protection_seconds", "20" },
			{ "ar_oscillation_protection_seconds", "21" },
			{ "ar_oscillation_protection_seconds", "zzz_invalid" },
			{ "screen_edge_padding", "-120" },
			{ "screen_edge_padding", "-100000" },
			{ "screen_edge_padding", "-100001" },
		};

		// A line of a case list: "profile-key" (key=value) or "main-key" ([section] key=value).
		std::string Regenerate()
		{
			std::ostringstream out;
			out << "# schema validation golden (SchemaValidationGoldenTests); regenerate with VP_TEST_REGOLDEN=1 after review\n";
			out << "### profile\n";
			std::set<std::string> seen;
			for (const std::string& line : Split(Normalise(ReadFile(RepoRoot() + "tests\\vpv\\settings-identity-corpus.txt")), '\n'))
			{
				if (line.rfind("### ", 0) != 0) continue;
				const std::string name = line.substr(4);
				const size_t eq = name.find('=');
				if (eq == std::string::npos || name.find(' ') != std::string::npos) continue;
				if (seen.insert(name).second) out << ProfileLine(name.substr(0, eq), name.substr(eq + 1)) << "\n";
			}
			for (const auto& probe : kV211ProfileProbes)
			{
				const std::string name = std::string(probe.first) + "=" + probe.second;
				if (seen.insert(name).second) out << ProfileLine(probe.first, probe.second) << "\n";
			}
			out << "### main\n";
			MainEvaluator main;
			for (const auto& list : MainRuleLists())
				for (const ConfigSchema::KeyRule& rule : list.second)
					for (const char* probe : kMainProbes)
						out << main.Line(list.first, rule.key, probe) << "\n";
			return out.str();
		}

		// Re-evaluates the keys recorded in `golden` with today's code.
		std::string Recompute(const std::string& golden)
		{
			std::ostringstream out;
			MainEvaluator main;
			std::string mode;
			for (const std::string& line : Split(golden, '\n'))
			{
				if (line.rfind("### ", 0) == 0) { mode = line.substr(4); out << line << "\n"; continue; }   // a section header sets the mode, so it is tested before the '#' comment skip
				if (line.empty() || line[0] == '#') { if (!line.empty()) out << line << "\n"; continue; }
				if (mode == "profile")
				{
					const size_t bar = line.find(" | ");
					const std::string kv = line.substr(0, bar);
					const size_t eq = kv.find('=');
					out << ProfileLine(kv.substr(0, eq), kv.substr(eq + 1)) << "\n";
				}
				else if (mode == "main")
				{
					const size_t close = line.find("] ");
					const size_t arrow = line.rfind(" -> ");
					const std::string section = line.substr(1, close - 1);
					const std::string kv = line.substr(close + 2, arrow - close - 2);
					const size_t eq = kv.find('=');
					out << main.Line(section, kv.substr(0, eq), kv.substr(eq + 1)) << "\n";
				}
			}
			return out.str();
		}
	}

	TEST_CLASS(SchemaValidationGoldenTests)
	{
	public:
		TEST_METHOD(MainRuleListsCoverAllElevenBillSections)
		{
			const auto lists = MainRuleLists();
			Assert::AreEqual<size_t>(11, lists.size(), L"all 11 Bill startup sections must be covered by MainRuleLists()");
			Assert::IsTrue(lists[0].first == "general" && lists[0].second.size() > 42, L"[general] must include all 42 Bill keys plus VP-V keys");
			Assert::IsTrue(lists[1].first == "command_line" && lists[1].second.size() > 41, L"[command_line] must include all 41 Bill keys plus VP-V keys");
			Assert::IsTrue(lists[2].first == "queue" && lists[2].second.size() > 11, L"[queue] must include all 11 Bill keys plus VP-V keys");
			Assert::IsTrue(lists[3].first == "directshow" && lists[3].second.size() == 11, L"[directshow] must include all 11 Bill keys");
			Assert::IsTrue(lists[4].first == "vprenderer.input_processing" && lists[4].second.size() == 4, L"[vprenderer.input_processing] must include all 4 Bill keys");
			Assert::IsTrue(lists[5].first == "decklink" && lists[5].second.size() > 3, L"[decklink] must include all 3 Bill keys plus VP-V keys");
			Assert::IsTrue(lists[6].first == "directshow.conversion" && lists[6].second.size() == 4, L"[directshow.conversion] must include all 4 Bill keys");
			Assert::IsTrue(lists[7].first == "directshow.ppm" && lists[7].second.size() == 1, L"[directshow.ppm] must include ppm");
			Assert::IsTrue(lists[8].first == "queue_recovery" && lists[8].second.size() == 2, L"[queue_recovery] must include both Bill keys");
			Assert::IsTrue(lists[9].first == "lldv" && lists[9].second.size() == 8, L"[lldv] must include all 8 Bill keys");
			Assert::IsTrue(lists[10].first == "logging" && lists[10].second.size() > 4, L"[logging] must include all 4 Bill keys (incl. auto_raster_diagnostics) plus VP-V keys");
			// Bill-purity negative control: Bill's untouched schemas reject VP-V-only keys directly.
			Assert::IsFalse(RendererProfileConfig::ValidateBaseSetting("hdr_inference", "vp"),
				L"Bill purity negative control: Bill's base validator must reject VP-V hdr_inference");
			Assert::IsFalse(MainConfigSchema::OwnsSection("vpv"),
				L"Bill purity negative control: Bill's startup schema must not own [vpv]");
		}

		TEST_METHOD(ValidationOfEveryKnownKeyMatchesTheCheckedInGolden)
		{
			char* regolden = nullptr;
			size_t regoldenLength = 0;
			const bool regenerate = _dupenv_s(&regolden, &regoldenLength, "VP_TEST_REGOLDEN") == 0 && regolden && std::string(regolden) == "1";
			std::free(regolden);
			if (regenerate)
			{
				const std::string text = Regenerate();
				Assert::IsTrue(text.size() > 10000, L"the golden text was produced");
				std::ofstream file(GoldenPath(), std::ios::binary | std::ios::trunc);
				file << text;
				Logger::WriteMessage(("REGOLDEN wrote " + GoldenPath() + "\n").c_str());
				return;
			}
			const std::string expected = Normalise(ReadFile(GoldenPath()));
			Assert::IsTrue(!expected.empty(), L"src\\VP-V\\tests\\golden\\schema-validation.golden.txt exists (generate with VP_TEST_REGOLDEN=1)");
			const std::string actual = Recompute(expected);
			if (actual == expected) return;
			const std::vector<std::string> a = Split(actual, '\n'), e = Split(expected, '\n');
			std::ostringstream diff;
			int shown = 0, total = 0;
			for (size_t i = 0; i < std::max(a.size(), e.size()); ++i)
			{
				const std::string got = i < a.size() ? a[i] : std::string("(end)");
				const std::string want = i < e.size() ? e[i] : std::string("(end)");
				if (got == want) continue;
				++total;
				if (shown++ < 25) diff << "\n  golden '" << want << "'\n  now    '" << got << "'";
			}
			const std::string message = "schema validation differs from the golden in " + std::to_string(total) + " line(s):" + diff.str();
			Logger::WriteMessage((message + "\n").c_str());
			Assert::Fail(std::wstring(message.begin(), message.end()).c_str());
		}
	};
}
