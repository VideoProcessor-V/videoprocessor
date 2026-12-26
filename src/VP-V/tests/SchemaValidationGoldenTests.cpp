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
#include <VP-V/core/lib/RetiredSettings.h>
#include <VP-V/modules/control/config/VpvStartupSchema.h>
#include <VP-V/tests/support/VpvTestText.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <iterator>
#include <map>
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
				if (section == "vpv")
				{
					const bool ok = RendererProfileConfig::ProfileSchemaHooks::ValidateSections(config, error);
					o << (ok ? "ok" : OneLine(error));
					return o.str();
				}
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

		// --- P6 N2: the oracle for MainRuleLists() is Bill's own text -------------------------------------
		// Bill v2.0.11 keeps its startup rule vectors inside MainConfigSchema::Validate, so the key lists
		// are read from that function's source (src\VideoProcessor-Lib\MainConfigSchema.h, a Bill file
		// read only): every ConfigSchema::ValidateSection(config, <section>, <rules>, error) call names a
		// section and a rule vector; each top-level element of the vector names one key (its first string
		// literal, or commandLineRules[N] for the shared entries).

		// `text` without // and /* */ comments; string and character literals are kept verbatim.
		std::string StripComments(const std::string& text)
		{
			std::string out;
			size_t i = 0;
			const size_t n = text.size();
			while (i < n)
			{
				const char c = text[i];
				if (c == '/' && i + 1 < n && text[i + 1] == '/')
				{
					while (i < n && text[i] != '\n') ++i;
					continue;
				}
				if (c == '/' && i + 1 < n && text[i + 1] == '*')
				{
					const size_t end = text.find("*/", i + 2);
					i = end == std::string::npos ? n : end + 2;
					continue;
				}
				if (c == '"' || c == '\'')
				{
					const size_t start = i++;
					while (i < n && text[i] != c)
						i += (text[i] == '\\' && i + 1 < n) ? 2 : 1;
					i = std::min(n, i + 1);
					out += text.substr(start, i - start);
					continue;
				}
				out += c;
				++i;
			}
			return out;
		}

		// Index just past the literal that starts at `i` (text[i] is a quote).
		size_t SkipLiteral(const std::string& text, size_t i)
		{
			const char quote = text[i++];
			while (i < text.size() && text[i] != quote)
				i += (text[i] == '\\' && i + 1 < text.size()) ? 2 : 1;
			return std::min(text.size(), i + 1);
		}

		// The text between the bracket at `open` (one of "({") and its matching close; literals are skipped.
		std::string Bracketed(const std::string& text, size_t open)
		{
			if (open == std::string::npos || open >= text.size()) return std::string();
			int depth = 0;
			for (size_t i = open; i < text.size();)
			{
				const char c = text[i];
				if (c == '"' || c == '\'') { i = SkipLiteral(text, i); continue; }
				if (c == '(' || c == '{') ++depth;
				if (c == ')' || c == '}')
				{
					if (--depth == 0) return text.substr(open + 1, i - open - 1);
				}
				++i;
			}
			return std::string();
		}

		// Splits on commas outside (), {} and literals; elements are trimmed, empty ones dropped.
		std::vector<std::string> TopLevelElements(const std::string& text)
		{
			std::vector<std::string> parts;
			std::string current;
			int depth = 0;
			for (size_t i = 0; i < text.size();)
			{
				const char c = text[i];
				if (c == '"' || c == '\'')
				{
					const size_t end = SkipLiteral(text, i);
					current += text.substr(i, end - i);
					i = end;
					continue;
				}
				if (c == '(' || c == '{') ++depth;
				if (c == ')' || c == '}') --depth;
				if (c == ',' && depth == 0)
				{
					parts.push_back(current);
					current.clear();
				}
				else
				{
					current += c;
				}
				++i;
			}
			parts.push_back(current);
			std::vector<std::string> trimmed;
			for (std::string& p : parts)
			{
				const size_t b = p.find_first_not_of(" \t\r\n");
				if (b == std::string::npos) continue;
				const size_t e = p.find_last_not_of(" \t\r\n");
				trimmed.push_back(p.substr(b, e - b + 1));
			}
			return trimmed;
		}

		// The first string literal's contents in `element`, or "" when it has none.
		std::string FirstLiteral(const std::string& element)
		{
			const size_t q = element.find('"');
			if (q == std::string::npos) return std::string();
			const size_t end = SkipLiteral(element, q);
			return element.substr(q + 1, end - q - 2);
		}

		struct BillStartupLists
		{
			std::string fault;                                          // non-empty when the text could not be read
			std::map<std::string, std::vector<std::string>> sections;   // section -> Bill's keys, Bill's order
		};

		// Reads Bill's startup sections and keys from the text of MainConfigSchema.h.
		BillStartupLists ParseBillStartupLists(const std::string& headerText)
		{
			BillStartupLists result;
			const std::string marker = "inline bool Validate(const ConfigFile& config, std::string& error)";
			const size_t at = headerText.find(marker);
			if (at == std::string::npos) { result.fault = "Validate not found"; return result; }
			const std::string code = StripComments(headerText.substr(at));
			const std::string body = Bracketed(code, code.find('{'));
			if (body.empty()) { result.fault = "Validate body not found"; return result; }

			std::map<std::string, std::vector<std::string>> vectors;   // rule vector name -> keys
			std::vector<std::string> commandLine;
			const std::string vectorMarker = "const std::vector<ConfigSchema::KeyRule> ";
			for (size_t p = body.find(vectorMarker); p != std::string::npos; p = body.find(vectorMarker, p + 1))
			{
				const size_t nameStart = p + vectorMarker.size();
				const size_t eq = body.find('=', nameStart);
				std::string name = body.substr(nameStart, eq - nameStart);
				const auto isSpace = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
				name.erase(std::remove_if(name.begin(), name.end(), isSpace), name.end());
				std::vector<std::string> keys;
				for (const std::string& element : TopLevelElements(Bracketed(body, body.find('{', eq))))
				{
					const std::string ref = "commandLineRules[";
					if (element.rfind(ref, 0) == 0)
					{
						const size_t index = static_cast<size_t>(std::atoi(element.c_str() + ref.size()));
						keys.push_back(index < commandLine.size() ? commandLine[index] : std::string("(bad index)"));
						continue;
					}
					keys.push_back(FirstLiteral(element));
				}
				if (name == "commandLineRules") commandLine = keys;
				vectors[name] = keys;
			}

			// [general] = commandLineRules + recoveryRule (Bill: auto generalRules = commandLineRules; push_back).
			const size_t recovery = body.find("recoveryRule = ");
			const bool generalFromCommandLine = body.find("auto generalRules = commandLineRules;") != std::string::npos &&
				body.find("generalRules.push_back(recoveryRule);") != std::string::npos;
			if (recovery == std::string::npos || !generalFromCommandLine)
			{
				result.fault = "the [general] = commandLineRules + recoveryRule construction changed";
				return result;
			}
			std::vector<std::string> general = commandLine;
			general.push_back(FirstLiteral(body.substr(recovery, body.find(';', recovery) - recovery)));
			vectors["generalRules"] = general;

			// Bill's loops over named queue / lldv sections pass `section`; the base names are [queue] and [lldv].
			const std::map<std::string, std::string> loopSection = { { "queueRules", "queue" }, { "lldvRules", "lldv" } };
			const std::string call = "ConfigSchema::ValidateSection(";
			for (size_t p = body.find(call); p != std::string::npos; p = body.find(call, p + 1))
			{
				const std::vector<std::string> args = TopLevelElements(Bracketed(body, p + call.size() - 1));
				if (args.size() != 4) { result.fault = "unexpected ValidateSection call"; return result; }
				const std::string& rules = args[2];
				std::string section = FirstLiteral(args[1]);
				if (section.empty())
				{
					const auto loop = loopSection.find(rules);
					if (loop == loopSection.end()) { result.fault = "loop section for " + rules; return result; }
					section = loop->second;
				}
				const auto keys = vectors.find(rules);
				if (keys == vectors.end()) { result.fault = "rule vector " + rules + " not found"; return result; }
				result.sections[section] = keys->second;
			}
			return result;
		}

		std::vector<std::string> KeysOf(const std::vector<ConfigSchema::KeyRule>& rules)
		{
			std::vector<std::string> keys;
			for (const ConfigSchema::KeyRule& rule : rules) keys.push_back(rule.key);
			return keys;
		}

		// Empty when `lists` holds exactly Bill's sections, each with exactly Bill's keys plus the keys VP-V
		// appends to that list (MainConfigSchema::WithVpKeys; [command_line] shares VP-V's "general" list,
		// as ValidateUnknownStartupKey maps it). Compared as sorted multisets: order only affects the golden's
		// line order, which ValidationOfEveryKnownKeyMatchesTheCheckedInGolden freezes separately.
		std::string CompareWithBill(const std::vector<std::pair<std::string, std::vector<ConfigSchema::KeyRule>>>& lists,
			const BillStartupLists& bill)
		{
			if (!bill.fault.empty()) return "Bill text: " + bill.fault;
			std::ostringstream problems;
			std::set<std::string> listed;
			for (const auto& list : lists)
			{
				if (!listed.insert(list.first).second) problems << " duplicate section [" << list.first << "];";
				const auto billSection = bill.sections.find(list.first);
				if (billSection == bill.sections.end())
				{
					problems << " [" << list.first << "] is not a Bill startup section;";
					continue;
				}
				const std::string vpList = list.first == "command_line" ? "general" : list.first;
				std::vector<std::string> expected = KeysOf(MainConfigSchema::WithVpKeys(vpList.c_str(), RulesForKeys({})));
				expected.insert(expected.begin(), billSection->second.begin(), billSection->second.end());
				std::vector<std::string> actual = KeysOf(list.second);
				std::sort(expected.begin(), expected.end());
				std::sort(actual.begin(), actual.end());
				if (actual == expected) continue;
				std::vector<std::string> missing, extra;
				std::set_difference(expected.begin(), expected.end(), actual.begin(), actual.end(), std::back_inserter(missing));
				std::set_difference(actual.begin(), actual.end(), expected.begin(), expected.end(), std::back_inserter(extra));
				problems << " [" << list.first << "] missing:";
				for (const std::string& k : missing) problems << " " << k;
				problems << " extra:";
				for (const std::string& k : extra) problems << " " << k;
				problems << ";";
			}
			for (const auto& billSection : bill.sections)
				if (listed.count(billSection.first) == 0) problems << " Bill section [" << billSection.first << "] not covered;";
			return problems.str();
		}

		using VpvTestSupport::Wide;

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
			{ "td_h_band_top_sigma", "0.0" },
			{ "td_h_band_top_sigma", "0.50" },
			{ "td_h_band_top_sigma", "0.99" },
			{ "td_h_band_top_sigma", "-0.01" },
			{ "td_h_band_top_sigma", "1.0" },
			{ "td_h_band_top_sigma", "zzz_invalid" },
		};

		// TD-30: complete valid + invalid [vprenderer] profile probes for all VpvSchemaKeys.h profile keys
		// not covered by the frozen corpus (plus missing accept/reject probes on existing keys).
		// Note: [vpv]-only global keys (activity_toast*, rpc_sidecar_allow_lan) are probed in kVpvSectionProbes below.
		const std::pair<const char*, const char*> kVpvCompleteProfileProbes[] = {
			{ "ambient_max_black_nits", "0.0" },
			{ "ambient_max_black_nits", "5.0" },
			{ "ambient_max_black_nits", "10.0" },
			{ "ambient_max_black_nits", "-0.1" },
			{ "ambient_max_black_nits", "10.1" },
			{ "ambient_max_black_nits", "zzz_invalid" },
			{ "ambient_screen_reflect", "0.0" },
			{ "ambient_screen_reflect", "0.5" },
			{ "ambient_screen_reflect", "1.0" },
			{ "ambient_screen_reflect", "-0.1" },
			{ "ambient_screen_reflect", "1.1" },
			{ "ambient_screen_reflect", "zzz_invalid" },
			{ "ambient_tau_down_s", "1.0" },
			{ "ambient_tau_down_s", "60.0" },
			{ "ambient_tau_down_s", "1800.0" },
			{ "ambient_tau_down_s", "0.5" },
			{ "ambient_tau_down_s", "1801.0" },
			{ "ambient_tau_down_s", "zzz_invalid" },
			{ "ambient_tau_up_s", "1.0" },
			{ "ambient_tau_up_s", "30.0" },
			{ "ambient_tau_up_s", "600.0" },
			{ "ambient_tau_up_s", "0.5" },
			{ "ambient_tau_up_s", "601.0" },
			{ "ambient_tau_up_s", "zzz_invalid" },
			{ "appearance", "off" },
			{ "appearance", "on" },
			{ "appearance", "zzz_invalid" },
			{ "appearance_honour_l11", "off" },
			{ "appearance_honour_l11", "on" },
			{ "appearance_honour_l11", "zzz_invalid" },
			{ "appearance_room", "cinema" },
			{ "appearance_room", "living_low" },
			{ "appearance_room", "living_lit" },
			{ "appearance_room", "auto" },
			{ "appearance_room", "zzz_invalid" },
			{ "appearance_screen_white_measured", "off" },
			{ "appearance_screen_white_measured", "on" },
			{ "appearance_screen_white_measured", "zzz_invalid" },
			{ "appearance_screen_white_nits", "1.0" },
			{ "appearance_screen_white_nits", "100.0" },
			{ "appearance_screen_white_nits", "1000.0" },
			{ "appearance_screen_white_nits", "0.5" },
			{ "appearance_screen_white_nits", "1001.0" },
			{ "appearance_screen_white_nits", "zzz_invalid" },
			{ "appearance_strength", "0.0" },
			{ "appearance_strength", "0.5" },
			{ "appearance_strength", "1.0" },
			{ "appearance_strength", "-0.1" },
			{ "appearance_strength", "1.1" },
			{ "appearance_strength", "zzz_invalid" },
			{ "cut_soft_reset", "on" },
			{ "cut_soft_reset", "off" },
			{ "cut_soft_reset", "zzz_invalid" },
			{ "dither_need", "off" },
			{ "dither_need", "auto" },
			{ "dither_need", "zzz_invalid" },
			{ "dv_display_mapping", "vp" },
			{ "dv_display_mapping", "original" },
			{ "dv_display_mapping", "zzz_invalid" },
			{ "dv_l11_whitepoint", "on" },
			{ "dv_l11_whitepoint", "off" },
			{ "dv_l11_whitepoint", "zzz_invalid" },
			{ "dv_l1_authority", "on" },
			{ "dv_l1_authority", "off" },
			{ "dv_l1_authority", "zzz_invalid" },
			{ "dv_l1_cie_y", "on" },
			{ "dv_l1_cie_y", "off" },
			{ "dv_l1_cie_y", "zzz_invalid" },
			{ "dv_l254_trim_level", "on" },
			{ "dv_l254_trim_level", "off" },
			{ "dv_l254_trim_level", "zzz_invalid" },
			{ "dv_l3_scene_min", "on" },
			{ "dv_l3_scene_min", "off" },
			{ "dv_l3_scene_min", "zzz_invalid" },
			{ "dv_l5_bounds", "on" },
			{ "dv_l5_bounds", "off" },
			{ "dv_l5_bounds", "zzz_invalid" },
			{ "dv_l8_gamut_match", "on" },
			{ "dv_l8_gamut_match", "off" },
			{ "dv_l8_gamut_match", "zzz_invalid" },
			{ "dv_l8_targets", "on" },
			{ "dv_l8_targets", "off" },
			{ "dv_l8_targets", "zzz_invalid" },
			{ "dv_l9_primaries", "on" },
			{ "dv_l9_primaries", "off" },
			{ "dv_l9_primaries", "zzz_invalid" },
			{ "dv_ms_weight", "on" },
			{ "dv_ms_weight", "off" },
			{ "dv_ms_weight", "zzz_invalid" },
			{ "dv_post_decode_deband", "auto" },
			{ "dv_post_decode_deband", "off" },
			{ "dv_post_decode_deband", "zzz_invalid" },
			{ "dv_resync_relatch", "on" },
			{ "dv_resync_relatch", "off" },
			{ "dv_resync_relatch", "zzz_invalid" },
			{ "dv_scene_refresh_reset", "on" },
			{ "dv_scene_refresh_reset", "off" },
			{ "dv_scene_refresh_reset", "zzz_invalid" },
			{ "dv_trims_ictcp_hue", "on" },
			{ "dv_trims_ictcp_hue", "off" },
			{ "dv_trims_ictcp_hue", "zzz_invalid" },
			{ "dv_trims_tone_chroma", "on" },
			{ "dv_trims_tone_chroma", "off" },
			{ "dv_trims_tone_chroma", "zzz_invalid" },
			{ "fast_object_storm_ceiling", "1" },
			{ "fast_object_storm_ceiling", "16" },
			{ "fast_object_storm_ceiling", "32" },
			{ "fast_object_storm_ceiling", "0" },
			{ "fast_object_storm_ceiling", "33" },
			{ "fast_object_storm_ceiling", "zzz_invalid" },
			{ "fast_objects", "off" },
			{ "fast_objects", "on" },
			{ "fast_objects", "zzz_invalid" },
			{ "grain_sep_dct_shifts", "2" },
			{ "grain_sep_dct_shifts", "4" },
			{ "grain_sep_dct_shifts", "3" },
			{ "grain_sep_dct_shifts", "zzz_invalid" },
			{ "grain_sep_kappa", "0.5" },
			{ "grain_sep_kappa", "1.0" },
			{ "grain_sep_kappa", "3.0" },
			{ "grain_sep_kappa", "0.49" },
			{ "grain_sep_kappa", "3.01" },
			{ "grain_sep_kappa", "zzz_invalid" },
			{ "grain_sep_neighbours", "auto" },
			{ "grain_sep_neighbours", "6" },
			{ "grain_sep_neighbours", "8" },
			{ "grain_sep_neighbours", "12" },
			{ "grain_sep_neighbours", "5" },
			{ "grain_sep_neighbours", "zzz_invalid" },
			{ "grain_sep_repeat_gate", "auto" },
			{ "grain_sep_repeat_gate", "off" },
			{ "grain_sep_repeat_gate", "zzz_invalid" },
			{ "grain_separation", "off" },
			{ "grain_separation", "auto" },
			{ "grain_separation", "full" },
			{ "grain_separation", "lean" },
			{ "grain_separation", "minimal" },
			{ "grain_separation", "8+4" },
			{ "grain_separation", "8" },
			{ "grain_separation", "6" },
			{ "grain_separation", "zzz_invalid" },
			{ "grain_separation_stepdown_share", "1" },
			{ "grain_separation_stepdown_share", "25" },
			{ "grain_separation_stepdown_share", "50" },
			{ "grain_separation_stepdown_share", "0" },
			{ "grain_separation_stepdown_share", "51" },
			{ "grain_separation_stepdown_share", "zzz_invalid" },
			{ "hdr10_plus", "off" },
			{ "hdr10_plus", "auto" },
			{ "hdr10_plus", "zzz_invalid" },
			{ "latency_mode", "standard" },
			{ "latency_mode", "avr_safe" },
			{ "latency_mode", "games" },
			{ "latency_mode", "competitive" },
			{ "latency_mode", "zzz_invalid" },
			{ "motion_engine", "auto" },
			{ "motion_engine", "vp" },
			{ "motion_engine", "smooth_motion" },
			{ "motion_engine", "zzz_invalid" },
			{ "output_depth", "auto" },
			{ "output_depth", "8" },
			{ "output_depth", "10" },
			{ "output_depth", "12" },
			{ "output_depth", "zzz_invalid" },
			{ "sharp_residual_stabilise", "on" },
			{ "sharp_residual_stabilise", "off" },
			{ "sharp_residual_stabilise", "zzz_invalid" },
			{ "source_resolution_frame_bound", "on" },
			{ "source_resolution_frame_bound", "off" },
			{ "source_resolution_frame_bound", "zzz_invalid" },
			{ "subtitle_hold_ms", "0" },
			{ "subtitle_hold_ms", "250" },
			{ "subtitle_hold_ms", "1000" },
			{ "subtitle_hold_ms", "-1" },
			{ "subtitle_hold_ms", "1001" },
			{ "subtitle_hold_ms", "zzz_invalid" },
			{ "subtitle_near_bar_px", "0" },
			{ "subtitle_near_bar_px", "50" },
			{ "subtitle_near_bar_px", "200" },
			{ "subtitle_near_bar_px", "-1" },
			{ "subtitle_near_bar_px", "201" },
			{ "subtitle_near_bar_px", "zzz_invalid" },
			{ "td_anchored_carry", "on" },
			{ "source_id_save_suspicious_clips", "off" },
			{ "source_id_save_suspicious_clips", "on" },
			{ "source_id_save_suspicious_clips", "zzz_invalid" },
			{ "td_anchored_carry", "off" },
			{ "td_anchored_carry", "zzz_invalid" },
			{ "td_bokeh_match_delta", "off" },
			{ "td_bokeh_match_delta", "0.125" },
			{ "td_bokeh_match_delta", "0.25" },
			{ "td_bokeh_match_delta", "0.375" },
			{ "td_bokeh_match_delta", "zzz_invalid" },
			{ "td_chroma_weights", "independent" },
			{ "td_chroma_weights", "reuse_luma" },
			{ "td_chroma_weights", "zzz_invalid" },
			{ "td_edge_upsample", "on" },
			{ "td_edge_upsample", "off" },
			{ "td_edge_upsample", "zzz_invalid" },
			{ "td_games_mode", "off" },
			{ "td_games_mode", "on" },
			{ "td_games_mode", "zzz_invalid" },
			{ "td_hard_fb_gate", "on" },
			{ "td_hard_fb_gate", "off" },
			{ "td_hard_fb_gate", "zzz_invalid" },
			{ "td_limit_kappa", "1.0" },
			{ "td_limit_kappa", "2.0" },
			{ "td_limit_kappa", "3.0" },
			{ "td_limit_kappa", "0.5" },
			{ "td_limit_kappa", "3.5" },
			{ "td_limit_kappa", "zzz_invalid" },
			{ "td_lookahead_frames", "4" },
			{ "td_lookahead_frames", "6" },
			{ "td_lookahead_frames", "5" },
			{ "td_lookahead_frames", "zzz_invalid" },
			{ "td_mode", "cell" },
			{ "td_mode", "strict" },
			{ "td_mode", "zzz_invalid" },
			{ "td_neighborhood_clamp", "on" },
			{ "td_neighborhood_clamp", "off" },
			{ "td_neighborhood_clamp", "zzz_invalid" },
			{ "td_overlay", "off" },
			{ "td_overlay", "weights" },
			{ "td_overlay", "maps" },
			{ "td_overlay", "focus" },
			{ "td_overlay", "motion" },
			{ "td_overlay", "zzz_invalid" },
			{ "td_quality_signal", "aligned_a2e" },
			{ "td_quality_signal", "non_block_step" },
			{ "td_quality_signal", "legacy_block_8px" },
			{ "td_quality_signal", "zzz_invalid" },
			{ "td_region_deband", "on" },
			{ "td_region_deband", "off" },
			{ "td_region_deband", "zzz_invalid" },
			{ "td_region_tailoring", "on" },
			{ "td_region_tailoring", "off" },
			{ "td_region_tailoring", "zzz_invalid" },
			{ "td_smooth_grain_guard", "on" },
			{ "td_smooth_grain_guard", "off" },
			{ "td_smooth_grain_guard", "zzz_invalid" },
			{ "td_smooth_warp", "on" },
			{ "td_smooth_warp", "off" },
			{ "td_smooth_warp", "zzz_invalid" },
			{ "td_solver", "active_set" },
			{ "td_solver", "legacy_clip" },
			{ "td_solver", "zzz_invalid" },
			{ "td_stats_pooling", "band_shrink" },
			{ "td_stats_pooling", "two_frame_same_role" },
			{ "td_stats_pooling", "legacy_1x1" },
			{ "td_stats_pooling", "zzz_invalid" },
			{ "td_subpixel_debias", "on" },
			{ "td_subpixel_debias", "off" },
			{ "td_subpixel_debias", "zzz_invalid" },
			{ "temporal_detail", "off" },
			{ "temporal_detail", "shadow" },
			{ "temporal_detail", "on" },
			{ "temporal_detail", "zzz_invalid" },
			{ "upscale_route", "off" },
			{ "upscale_route", "rebased_only" },
			{ "upscale_route", "always_4k" },
			{ "upscale_route", "zzz_invalid" },
			{ "upscale_safe", "hermite" },
			{ "upscale_safe", "lanczos3" },
			{ "upscale_safe", "catmull_rom" },
			{ "upscale_safe", "ewa_lanczossharp" },
			{ "upscale_safe", "bicubic" },
			{ "upscale_safe", "bilinear" },
			{ "upscale_safe", "zzz_invalid" },
			{ "upscale_sharp", "lanczos3" },
			{ "upscale_sharp", "ewa_lanczossharp" },
			{ "upscale_sharp", "catmull_rom" },
			{ "upscale_sharp", "lanczos2" },
			{ "upscale_sharp", "lanczos4" },
			{ "upscale_sharp", "bicubic" },
			{ "upscale_sharp", "zzz_invalid" },
			{ "upscale_sharp_antiring", "0.0" },
			{ "upscale_sharp_antiring", "0.5" },
			{ "upscale_sharp_antiring", "1.0" },
			{ "upscale_sharp_antiring", "-0.1" },
			{ "upscale_sharp_antiring", "1.1" },
			{ "upscale_sharp_antiring", "zzz_invalid" },
			{ "sdr_knee_start", "0.75" },
			{ "pipeline_order", "bad!value" },
			{ "pipeline_slots_off", "bad!value" },
			{ "source_geometry_detect", "bad=value" },
		};

		struct SectionProbe { const char* section; const char* key; const char* value; };
		// TD-30 + GAP-16: complete accepted + rejected [vpv] section probes via ProfileSchemaHooks::ValidateSections
		// covering all 19 [vpv] global keys plus unknown-key rejection.
		const SectionProbe kVpvSectionProbes[] = {
			{ "vpv", "pipeline_original_pathway", "on" },
			{ "vpv", "pipeline_original_pathway", "off" },
			{ "vpv", "pipeline_original_pathway", "zzz_invalid" },
			{ "vpv", "pipeline_order", "repair.deband, scaling.rebase" },
			{ "vpv", "pipeline_order", "bad!value" },
			{ "vpv", "pipeline_slots_off", "repair.deband" },
			{ "vpv", "pipeline_slots_off", "bad!value" },
			{ "vpv", "calibration_lut_stage", "libplacebo" },
			{ "vpv", "calibration_lut_stage", "vp" },
			{ "vpv", "calibration_lut_stage", "auto" },
			{ "vpv", "calibration_lut_stage", "zzz_invalid" },
			{ "vpv", "pipeline_entrance_once", "on" },
			{ "vpv", "pipeline_entrance_once", "off" },
			{ "vpv", "pipeline_entrance_once", "zzz_invalid" },
			{ "vpv", "output_segments_merged", "on" },
			{ "vpv", "output_segments_merged", "off" },
			{ "vpv", "output_segments_merged", "zzz_invalid" },
			{ "vpv", "frame_analysis_store", "on" },
			{ "vpv", "frame_analysis_store", "off" },
			{ "vpv", "frame_analysis_store", "zzz_invalid" },
			{ "vpv", "resync_event", "off" },
			{ "vpv", "resync_event", "shadow" },
			{ "vpv", "resync_event", "on" },
			{ "vpv", "resync_event", "zzz_invalid" },
			{ "vpv", "entrance_gpu_drain", "off" },
			{ "vpv", "entrance_gpu_drain", "flush" },
			{ "vpv", "entrance_gpu_drain", "finish" },
			{ "vpv", "entrance_gpu_drain", "zzz_invalid" },
			{ "vpv", "dither_need", "off" },
			{ "vpv", "dither_need", "auto" },
			{ "vpv", "dither_need", "zzz_invalid" },
			{ "vpv", "hdr_inference", "vp" },
			{ "vpv", "hdr_inference", "original" },
			{ "vpv", "hdr_inference", "zzz_invalid" },
			{ "vpv", "retirement_a", "approve" },
			{ "vpv", "retirement_a", "keep" },
			{ "vpv", "retirement_a", "zzz_invalid" },
			{ "vpv", "retirement_b", "approve" },
			{ "vpv", "retirement_b", "keep" },
			{ "vpv", "retirement_b", "zzz_invalid" },
			{ "vpv", "retirement_c", "approve" },
			{ "vpv", "retirement_c", "keep" },
			{ "vpv", "retirement_c", "zzz_invalid" },
			{ "vpv", "retirement_d", "approve" },
			{ "vpv", "retirement_d", "keep" },
			{ "vpv", "retirement_d", "zzz_invalid" },
			{ "vpv", "rpc_sidecar_allow_lan", "on" },
			{ "vpv", "rpc_sidecar_allow_lan", "off" },
			{ "vpv", "rpc_sidecar_allow_lan", "true" },
			{ "vpv", "rpc_sidecar_allow_lan", "false" },
			{ "vpv", "rpc_sidecar_allow_lan", "zzz_invalid" },
			{ "vpv", "activity_toast", "off" },
			{ "vpv", "activity_toast", "brief" },
			{ "vpv", "activity_toast", "detailed" },
			{ "vpv", "activity_toast", "zzz_invalid" },
			{ "vpv", "activity_toast_corner", "bottom-left" },
			{ "vpv", "activity_toast_corner", "bottom-right" },
			{ "vpv", "activity_toast_corner", "bottom_right" },
			{ "vpv", "activity_toast_corner", "zzz_invalid" },
			{ "vpv", "activity_toast_seconds", "1" },
			{ "vpv", "activity_toast_seconds", "5" },
			{ "vpv", "activity_toast_seconds", "60" },
			{ "vpv", "activity_toast_seconds", "0" },
			{ "vpv", "activity_toast_seconds", "61" },
			{ "vpv", "activity_toast_seconds", "zzz_invalid" },
			{ "vpv", "unknown_vpv_key", "on" },
		};

		// Extracts every unique key checked in VpvSchemaKeys.h (key == "..." and IsKnownGlobalKey).
		std::set<std::string> ExtractVpvSchemaKeys(const std::string& headerText)
		{
			const std::string code = StripComments(headerText);
			std::set<std::string> keys;
			for (size_t p = code.find("key"); p != std::string::npos; p = code.find("key", p + 3))
			{
				if (p > 0 && (std::isalnum(static_cast<unsigned char>(code[p - 1])) || code[p - 1] == '_')) continue;
				size_t q = p + 3;
				while (q < code.size() && std::isspace(static_cast<unsigned char>(code[q]))) ++q;
				if (q + 1 >= code.size() || code[q] != '=' || code[q + 1] != '=') continue;
				q += 2;
				while (q < code.size() && std::isspace(static_cast<unsigned char>(code[q]))) ++q;
				if (q >= code.size() || code[q] != '"') continue;
				const size_t end = SkipLiteral(code, q);
				const std::string name = code.substr(q + 1, end - q - 2);
				if (!name.empty()) keys.insert(name);
			}
			const size_t gk = code.find("inline bool IsKnownGlobalKey(");
			if (gk != std::string::npos)
			{
				const std::string body = Bracketed(code, code.find('{', gk));
				for (size_t q = body.find('"'); q != std::string::npos; q = body.find('"', q))
				{
					const size_t end = SkipLiteral(body, q);
					const std::string name = body.substr(q + 1, end - q - 2);
					if (!name.empty() && name != "vpv") keys.insert(name);
					q = end;
				}
			}
			return keys;
		}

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
			for (const auto& probe : kVpvCompleteProfileProbes)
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
			for (const auto& probe : kVpvSectionProbes)
				out << main.Line(probe.section, probe.key, probe.value) << "\n";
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
		// P6 N2: MainRuleLists() is a hand list (Bill v2.0.11 keeps its rule vectors inside Validate), so it is
		// compared with the key lists read from Bill's own text, section for section and key for key. A key Bill
		// adds, removes or renames in MainConfigSchema.h fails here (old form: size-only asserts, which a hand
		// list can satisfy whatever Bill's text says).
		TEST_METHOD(MainRuleListsCoverAllElevenBillSections)
		{
			const std::string headerText = Normalise(ReadFile(RepoRoot() + "src\\VideoProcessor-Lib\\MainConfigSchema.h"));
			const BillStartupLists bill = ParseBillStartupLists(headerText);
			Assert::IsTrue(bill.fault.empty(), Wide("Bill's startup lists could not be read: " + bill.fault).c_str());
			// Parser floor: every section Bill validates yields at least one non-empty key (an empty parse
			// would otherwise compare equal to nothing and hide a parser break).
			Assert::IsFalse(bill.sections.empty(), L"Bill's Validate yields sections");
			for (const auto& section : bill.sections)
			{
				Assert::IsFalse(section.second.empty(), Wide("[" + section.first + "] has keys").c_str());
				for (const std::string& key : section.second)
					Assert::IsTrue(!key.empty() && key != "(bad index)", Wide("[" + section.first + "] key parsed").c_str());
			}
			const auto lists = MainRuleLists();
			const std::string problems = CompareWithBill(lists, bill);
			Assert::IsTrue(problems.empty(), Wide("MainRuleLists() differs from Bill's MainConfigSchema.h:" + problems).c_str());

			// Negative control 1: a hand list missing one Bill key is caught.
			auto missingOne = lists;
			missingOne.back().second.erase(missingOne.back().second.begin());
			Assert::IsFalse(CompareWithBill(missingOne, bill).empty(), L"negative control: a list missing one key must be caught");
			// Negative control 2: Bill's text gains a key (the case the size-only form missed) -> caught.
			const std::string loggingDebug = "ConfigSchema::Boolean(\"debug\"),";
			const size_t debugAt = headerText.find(loggingDebug);
			Assert::IsTrue(debugAt != std::string::npos, L"negative control fixture: Bill's [logging] debug rule found");
			std::string grown = headerText;
			grown.insert(debugAt, "ConfigSchema::Boolean(\"p6_new_bill_key\"),\n");
			Assert::IsFalse(CompareWithBill(lists, ParseBillStartupLists(grown)).empty(),
				L"negative control: a key Bill adds to his text must be caught");
			// Negative control 3: Bill's text loses a key -> caught.
			std::string shrunk = headerText;
			shrunk.erase(debugAt, loggingDebug.size());
			Assert::IsFalse(CompareWithBill(lists, ParseBillStartupLists(shrunk)).empty(),
				L"negative control: a key Bill removes from his text must be caught");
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
			// TD-30: call Regenerate() (not Recompute(expected)) so missing/added keys never bypass CI.
			const std::string actual = Regenerate();
			if (actual != expected)
			{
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

			// TD-30 completeness assertion: every key in VpvSchemaKeys.h must have >= 1 accepted probe,
			// and every non-retired constrained key (exempting free-form dv_compare_capture_folder)
			// must have >= 1 rejected probe in the regenerated golden.
			const std::string schemaHeader = Normalise(ReadFile(RepoRoot() + "src\\VP-V\\modules\\control\\config\\VpvSchemaKeys.h"));
			const std::set<std::string> schemaKeys = ExtractVpvSchemaKeys(schemaHeader);
			Assert::IsTrue(schemaKeys.size() >= 248,
				Wide("TD-30 parser floor: expected >= 248 VpvSchemaKeys.h keys, got " + std::to_string(schemaKeys.size())).c_str());
			std::set<std::string> acceptedKeys, rejectedKeys;
			std::set<std::string> vpvAcceptedKeys, vpvRejectedKeys;
			std::string mode;
			for (const std::string& line : Split(actual, '\n'))
			{
				if (line.rfind("### ", 0) == 0) { mode = line.substr(4); continue; }
				if (line.empty() || line[0] == '#') continue;
				if (mode == "profile")
				{
					const size_t bar = line.find(" | ");
					const size_t eq = line.find('=');
					if (bar == std::string::npos || eq == std::string::npos || eq >= bar) continue;
					const std::string k = line.substr(0, eq);
					if (line.find(" | base=1", bar) == bar) acceptedKeys.insert(k);
					else if (line.find(" | base=0", bar) == bar) rejectedKeys.insert(k);
				}
				else if (mode == "main")
				{
					const size_t close = line.find("] ");
					const size_t arrow = line.rfind(" -> ");
					if (close == std::string::npos || arrow == std::string::npos || arrow <= close + 2) continue;
					const std::string sec = line.substr(1, close - 1);
					const std::string kv = line.substr(close + 2, arrow - close - 2);
					const size_t eq = kv.find('=');
					if (eq == std::string::npos) continue;
					const std::string k = kv.substr(0, eq);
					const std::string verdict = line.substr(arrow + 4);
					if (verdict == "ok")
					{
						acceptedKeys.insert(k);
						if (sec == "vpv") vpvAcceptedKeys.insert(k);
					}
					else
					{
						rejectedKeys.insert(k);
						if (sec == "vpv") vpvRejectedKeys.insert(k);
					}
				}
			}
			std::ostringstream gaps;
			for (const std::string& k : schemaKeys)
			{
				if (acceptedKeys.count(k) == 0) gaps << " missing-accept:" << k;
				const bool exemptReject = (k == "dv_compare_capture_folder") ||
					RetiredSettings::FindKey(k) || RetiredSettings::FindVpvKey(k);
				if (!exemptReject && rejectedKeys.count(k) == 0) gaps << " missing-reject:" << k;
				if (RendererProfileConfig::ProfileSchemaHooks::IsKnownGlobalKey("vpv", k))
				{
					if (vpvAcceptedKeys.count(k) == 0) gaps << " missing-vpv-accept:" << k;
					if (!exemptReject && vpvRejectedKeys.count(k) == 0) gaps << " missing-vpv-reject:" << k;
				}
			}
			Assert::IsTrue(gaps.str().empty(),
				Wide("TD-30 VpvSchemaKeys.h golden completeness gaps:" + gaps.str()).c_str());

			// GAP-16 / TD-30 section-isolation guard: [vpv]-only GUI/sidecar keys must not leak into [vprenderer] base profile validation.
			Assert::IsFalse(ValidateCombinedBaseSetting("activity_toast", "brief"),
				L"GAP-16: activity_toast is [vpv]-only and must be rejected in [vprenderer]");
			Assert::IsFalse(ValidateCombinedBaseSetting("activity_toast_corner", "bottom-right"),
				L"GAP-16: activity_toast_corner is [vpv]-only and must be rejected in [vprenderer]");
			Assert::IsFalse(ValidateCombinedBaseSetting("activity_toast_seconds", "5"),
				L"GAP-16: activity_toast_seconds is [vpv]-only and must be rejected in [vprenderer]");
			Assert::IsFalse(ValidateCombinedBaseSetting("rpc_sidecar_allow_lan", "true"),
				L"TD-30: rpc_sidecar_allow_lan is [vpv]-only and must be rejected in [vprenderer]");
		}
	};
}
