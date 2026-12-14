// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// T5a: the settings structure, CPU tier. For every key the configuration validator knows (plus the
// [vpv] keys) a probe value the validator accepts must change the renderer's effective-settings
// fingerprint (otherwise a live edit of that key is not applied), the defaults the VP-V tables carry
// must be accepted by the validator and agree with the renderer's empty-config value, and every VP-V
// key must be documented. Exceptions live in the allow-lists below, each with its reason; an entry
// that no longer applies fails (the lists stay exact). Entries whose reason starts with "GAP:" are
// real gaps found by this test (reported, not fixed here).
//
// Config-control coverage (every setting has a Config widget) is NOT repeated here: the Qt Config tests
// enforce it (src/VP-V/modules/control/config/tests/VpvConfigRestoredTests2.cpp, CoverageAllowList).
//
// Needs the renderer DLL next to the test DLL (vprenderer\VideoProcessorVPRenderer.dll); loaded without
// creating a device.

#include "SettingsTestSupport.h"

#include <MainConfigSchema.h>
#include <RendererProfileConfig.h>
#include <VP-V/host/ProfileSchemaHooks.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/config/config_pages/VpvTierTable.generated.h>
#include <VP-V/core/OriginalPathway.h>

#include <cstring>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace SettingsFingerprintStructure
{
	using namespace SettingsTestSupport;

	struct Exception
	{
		const char* key;
		const char* outcome;   // NO_ACCEPTED_PROBE / LOAD_REJECTED / FINGERPRINT_UNCHANGED / DEFAULT_REJECTED / DEFAULT_MISMATCH / UNDOCUMENTED
		const char* reason;
	};

	// ALLOW-LISTS (generated from the first run, then reviewed; keep exact).
	inline const std::vector<Exception>& FingerprintExceptions()
	{
		static const std::vector<Exception> list = {
			// ALLOWLIST-FINGERPRINT-BEGIN
			// [queue] keys: ValidateProfileSetting group "queue" (not a [vprenderer.*] key, so ValidateBaseSetting refuses them);
			// probing them needs a [queue] section; the queue settings are covered by their own tests.
			{ "active_picture_lookahead_frames", "NO_ACCEPTED_PROBE", "[queue] key: validator group queue, not probed through [vprenderer.Default]" },
			{ "lead_frames", "NO_ACCEPTED_PROBE", "[queue] key: validator group queue, not probed through [vprenderer.Default]" },
			{ "low_latency_path", "NO_ACCEPTED_PROBE", "[queue] key: validator group queue, not probed through [vprenderer.Default]" },
			{ "queue_size", "NO_ACCEPTED_PROBE", "[queue] key: validator group queue, not probed through [vprenderer.Default]" },
			{ "reset_after_render_restart_seconds", "NO_ACCEPTED_PROBE", "[queue] key: validator group queue, not probed through [vprenderer.Default]" },
			{ "reset_queue_too_large_percent", "NO_ACCEPTED_PROBE", "[queue] key: validator group queue, not probed through [vprenderer.Default]" },
			{ "startup_preroll_frames", "NO_ACCEPTED_PROBE", "[queue] key: validator group queue, not probed through [vprenderer.Default]" },
			{ "steady_reserve_frames", "NO_ACCEPTED_PROBE", "[queue] key: validator group queue, not probed through [vprenderer.Default]" },
			{ "target_frames", "NO_ACCEPTED_PROBE", "[queue] key: validator group queue, not probed through [vprenderer.Default]" },
			{ "target_latency_ms", "NO_ACCEPTED_PROBE", "[queue] key: validator group queue, not probed through [vprenderer.Default]" },
			// Subtitle profile keys: validator group "subtitles" (a subtitle profile section, not [vprenderer.*]).
			{ "background_edge", "NO_ACCEPTED_PROBE", "subtitle profile key, not probed through [vprenderer.Default]" },
			{ "cleanup_fill", "NO_ACCEPTED_PROBE", "subtitle profile key, not probed through [vprenderer.Default]" },
			{ "minimum_headroom_pixels", "NO_ACCEPTED_PROBE", "subtitle profile key, not probed through [vprenderer.Default]" },
			{ "offset_pixels", "NO_ACCEPTED_PROBE", "subtitle profile key, not probed through [vprenderer.Default]" },
			{ "rounded_corners", "NO_ACCEPTED_PROBE", "subtitle profile key, not probed through [vprenderer.Default]" },
			{ "subtitle_generated_gray_border_color", "NO_ACCEPTED_PROBE", "subtitle profile key, not probed through [vprenderer.Default]" },
			{ "subtitle_generated_gray_color", "NO_ACCEPTED_PROBE", "subtitle profile key, not probed through [vprenderer.Default]" },
			{ "subtitle_script_hint", "NO_ACCEPTED_PROBE", "subtitle profile key, not probed through [vprenderer.Default]" },
			{ "subtitle_text_color", "NO_ACCEPTED_PROBE", "subtitle profile key, not probed through [vprenderer.Default]" },
			{ "temporal_fill", "NO_ACCEPTED_PROBE", "subtitle profile key, not probed through [vprenderer.Default]" },
			{ "text_reduction_percent", "NO_ACCEPTED_PROBE", "subtitle profile key, not probed through [vprenderer.Default]" },
			{ "type", "NO_ACCEPTED_PROBE", "subtitle profile key, not probed through [vprenderer.Default]" },
			{ "subtitle_detection_optimization", "NO_ACCEPTED_PROBE", "subtitle key with a mode parser (no generic probe); not probed" },
			// Bill v1.4.02 merge: his new subtitle profile keys and his Display (output_display) profile keys.
			{ "background_fallback_side_pixels", "NO_ACCEPTED_PROBE", "Bill v1.4.02 subtitle profile key, not probed through [vprenderer.Default]" },
			{ "background_fallback_top_pixels", "NO_ACCEPTED_PROBE", "Bill v1.4.02 subtitle profile key, not probed through [vprenderer.Default]" },
			{ "background_sanity_guard", "NO_ACCEPTED_PROBE", "Bill v1.4.02 subtitle profile key, not probed through [vprenderer.Default]" },
			{ "off_zoom_hold_seconds", "NO_ACCEPTED_PROBE", "Bill v1.4.02 subtitle profile key, not probed through [vprenderer.Default]" },
			{ "allowed_modes", "NO_ACCEPTED_PROBE", "Bill v1.4.02 output_display profile key (GUI display mode), not a renderer setting" },
			{ "mode_policy", "NO_ACCEPTED_PROBE", "Bill v1.4.02 output_display profile key (GUI display mode), not a renderer setting" },
			{ "monitor", "NO_ACCEPTED_PROBE", "Bill v1.4.02 output_display profile key (GUI display mode), not a renderer setting" },
			{ "restore_previous_mode", "NO_ACCEPTED_PROBE", "Bill v1.4.02 output_display profile key (GUI display mode), not a renderer setting" },
			// SW-CONFIGGUI item 7 (S06 N11), re-checked against Bill 246353416 (C:\dev\vp-bill-246353416): its fingerprint
			// carries downscaler (LibplaceboVideoRenderer.cpp:1155), so a real value does change it. The probe cannot reach
			// one: Bill's validator lists the choices on the lines after `key == "downscaler"` (RendererProfileConfig.h:680-689),
			// which ChoicesFor does not read, and of the generic probes it accepts only "auto" (the default) and "none" (a
			// removed spelling Bill keeps loadable and reads as Auto). A probe limit, not a live-apply gap.
			{ "downscaler", "FINGERPRINT_UNCHANGED",
				"probe limit (re-checked vs Bill 246353416): the multi-line choice list is not read; the accepted generic probes "
				"auto and none both read as Auto; the fingerprint does carry downscaler" },
			// Display-metadata (lldv) keys and the zoom crop: their own validator groups.
			{ "dolby_vision_tunnel", "NO_ACCEPTED_PROBE", "lldv group key (display/DV metadata), not probed through [vprenderer.Default]" },
			{ "mastering_max_luminance", "NO_ACCEPTED_PROBE", "lldv group key (display/DV metadata), not probed through [vprenderer.Default]" },
			{ "mastering_min_luminance", "NO_ACCEPTED_PROBE", "lldv group key (display/DV metadata), not probed through [vprenderer.Default]" },
			{ "max_cll", "NO_ACCEPTED_PROBE", "lldv group key (display/DV metadata), not probed through [vprenderer.Default]" },
			{ "max_fall", "NO_ACCEPTED_PROBE", "lldv group key (display/DV metadata), not probed through [vprenderer.Default]" },
			{ "fixed_crop_aspect", "NO_ACCEPTED_PROBE", "zoom group key, not probed through [vprenderer.Default]" },
			// Wave B retirement normalization (VpvRendererSettings.cpp IsRetiredDefaultNormalizedEntry):
			// intentionally retired keys accepted for legacy configs and normalized to defaults without perturbing the fingerprint.
			{ "dither_vectors", "FINGERPRINT_UNCHANGED", "Wave B retirement normalization: dither_vectors (own/auto) is accepted and normalized to default without altering fingerprint" },
			{ "interpolation_grain", "FINGERPRINT_UNCHANGED", "Wave B retirement normalization: interpolation_grain (blend/preserve) is accepted and normalized to default without altering fingerprint" },
			// Explicit UI-only [vpv] retirement decision records (persisted for Config UI, not live renderer settings):
			{ "retirement_a", "FINGERPRINT_UNCHANGED", "UI-only [vpv] retirement decision record (not a live renderer setting)" },
			{ "retirement_b", "FINGERPRINT_UNCHANGED", "UI-only [vpv] retirement decision record (not a live renderer setting)" },
			{ "retirement_c", "FINGERPRINT_UNCHANGED", "UI-only [vpv] retirement decision record (not a live renderer setting)" },
			{ "retirement_d", "FINGERPRINT_UNCHANGED", "UI-only [vpv] retirement decision record (not a live renderer setting)" },
			// Unwired placeholder candidate slot (scaling.chroma_upscale, Status::Placeholder):
			{ "chroma_upscale_vp", "FINGERPRINT_UNCHANGED", "unwired placeholder candidate (scaling.chroma_upscale Status::Placeholder); accepted by schema without altering active renderer fingerprint" },
			// ALLOWLIST-FINGERPRINT-END
		};
		return list;
	}

	inline const std::vector<Exception>& DefaultsExceptions()
	{
		static const std::vector<Exception> list = {
			// ALLOWLIST-DEFAULTS-BEGIN
			{ "fbo_float32", "DEFAULT_MISMATCH", "the settings dump prints the tri-state as -1 for the table's auto" },
			// ALLOWLIST-DEFAULTS-END
		};
		return list;
	}

	inline const std::vector<Exception>& DocsExceptions()
	{
		static const std::vector<Exception> list = {
			// ALLOWLIST-DOCS-BEGIN
			// ALLOWLIST-DOCS-END
		};
		return list;
	}

	inline std::string HeaderText()
	{
		return ProfileSchemaSourceText();
	}

	// The body of one validator function in the header (to the next top-level inline function).
	inline std::string FunctionBody(const std::string& text, const char* function)
	{
		const size_t start = text.find(function);
		if (start == std::string::npos) return std::string();
		const size_t end = text.find("\n\tinline ", start + 10);
		return text.substr(start, end == std::string::npos ? std::string::npos : end - start);
	}

	inline std::set<std::string> ValidatedKeys(const std::string& text)
	{
		std::set<std::string> keys;
		static const std::regex marker(R"re(\bkey\s*==\s*"([^"]+)")re");
		for (const char* function : { "inline bool ValidateProfileSetting(", "inline bool ValidateBaseSetting(" })
		{
			const std::string body = FunctionBody(text, function);
			for (std::sregex_iterator it(body.begin(), body.end(), marker), last; it != last; ++it)
				keys.insert((*it)[1].str());
		}
		// M2 P3-7: the VP-V keys live in VpvSchemaKeys.h (appended to the text by ProfileSchemaSourceText);
		// all of it is validator code.
		const size_t vpvPart = text.find("namespace ProfileSchemaHooks");
		if (vpvPart != std::string::npos)
			for (std::sregex_iterator it(text.begin() + vpvPart, text.end(), marker), last; it != last; ++it)
				keys.insert((*it)[1].str());
		return keys;
	}

	// Choice strings quoted on the validator line(s) of `key == "<key>"` (any spacing).
	inline std::vector<std::string> ChoicesFor(const std::string& text, const std::string& key)
	{
		std::vector<std::string> choices;
		const std::regex needle("key\\s*==\\s*\"" + key + "\"");
		static const std::regex quoted("\"([^\"]*)\"");
		for (std::sregex_iterator hit(text.begin(), text.end(), needle), none; hit != none; ++hit)
		{
			const size_t at = static_cast<size_t>(hit->position());
			const size_t lineEnd = text.find('\n', at);
			const size_t next = lineEnd == std::string::npos ? std::string::npos : text.find('\n', lineEnd + 1);
			const std::string span = text.substr(at + hit->length(), next == std::string::npos ? std::string::npos : next - at - hit->length());
			const size_t brace = span.find('{');
			if (brace == std::string::npos) continue;
			const size_t close = span.find('}', brace);
			const std::string list = span.substr(brace, close == std::string::npos ? std::string::npos : close - brace);
			for (std::sregex_iterator it(list.begin(), list.end(), quoted), last; it != last; ++it)
				choices.push_back((*it)[1].str());
		}
		return choices;
	}

	inline std::vector<std::string> ProbeCandidates(const std::string& text, const std::string& key)
	{
		std::vector<std::string> probes = ChoicesFor(text, key);
		if (key == "pipeline_slots_off") probes.push_back("scaling.rebase");
		for (const char* generic : { "on", "off", "auto", "true", "false", "0", "1", "2", "0.5", "3", "10", "100",
			"native", "full", "limited", "none", "high", "low" })
			probes.push_back(generic);
		std::vector<std::string> unique;
		for (const std::string& p : probes)
			if (std::find(unique.begin(), unique.end(), p) == unique.end()) unique.push_back(p);
		return unique;
	}

	// The validator group (subtitles, input, queue, ...) whose block holds `key == "<key>"`; for reasons.
	inline std::string GroupOf(const std::string& text, const std::string& key)
	{
		const size_t at = text.find("key == \"" + key + "\"");
		if (at == std::string::npos) return "?";
		const size_t g = text.rfind("group == \"", at);
		if (g == std::string::npos) return "?";
		const size_t from = g + 10;
		return text.substr(from, text.find('"', from) - from);
	}

	// The settings dump prints some switches as integers: 1 = on, 0 = off.
	inline std::string IntegerSwitch(const std::string& rendered)
	{
		return rendered == "1" ? "on" : rendered == "0" ? "off" : rendered;
	}

	inline bool Accepts(const std::string& key, const std::string& value)
	{
		if (RendererProfileConfig::ValidateBaseSetting(key, value))
			return true;
		using Verdict = RendererProfileConfig::ProfileSchemaHooks::Verdict;
		for (const char* group : { "input", "scaling", "motion", "display", "output", "viewport", "base" })
		{
			if (RendererProfileConfig::ProfileSchemaHooks::Validate(group, key, value) == Verdict::Valid)
				return true;
		}
		return false;
	}

	inline void SplitMixedConfig(const std::string& mixed, std::string& hostOut, std::string& vpvOut)
	{
		hostOut.clear();
		vpvOut.clear();
		std::string currentHeader;
		std::string currentNorm;
		bool hostHeaderEmitted = false;
		bool vpvHeaderEmitted = false;
		std::istringstream in(mixed);
		std::string line;
		while (std::getline(in, line))
		{
			if (!line.empty() && line.back() == '\r')
				line.pop_back();
			const std::string trimmed = ConfigFile::Trim(line);
			if (trimmed.empty() || trimmed[0] == '#')
				continue;
			if (trimmed.size() >= 2 && trimmed.front() == '[' && trimmed.back() == ']')
			{
				currentHeader = trimmed;
				currentNorm = ConfigFile::NormalizeName(trimmed.substr(1, trimmed.size() - 2));
				hostHeaderEmitted = false;
				vpvHeaderEmitted = false;
				continue;
			}
			const size_t sep = trimmed.find_first_of(":=");
			bool toVpv = Vpv::SidecarConfig::IsVpvOwnedSection(currentNorm);
			if (!toVpv && sep != std::string::npos)
			{
				const std::string normKey = ConfigFile::NormalizeName(trimmed.substr(0, sep));
				const std::string val = ConfigFile::Trim(trimmed.substr(sep + 1));
				toVpv = Vpv::SidecarConfig::IsVpvOwnedKey(currentNorm, normKey, val);
			}
			if (toVpv)
			{
				if (!vpvHeaderEmitted && !currentHeader.empty())
				{
					vpvOut += currentHeader + "\n";
					vpvHeaderEmitted = true;
				}
				vpvOut += line + "\n";
			}
			else
			{
				if (!hostHeaderEmitted && !currentHeader.empty())
				{
					hostOut += currentHeader + "\n";
					hostHeaderEmitted = true;
				}
				hostOut += line + "\n";
			}
		}
	}

	// TD-08: Extended evaluation carrying parsed renderer state from VideoProcessorLibplaceboSettingsDumpForTest.
	struct SplitEvaluation : Evaluation
	{
		std::string liveFingerprint;
		std::string restartFingerprint;
		std::string parsedDumpBody;
	};

	inline std::string DropLeadingFingerprintFields(const std::string& rawFp)
	{
		const std::vector<std::string> fields = Split(rawFp, '|');
		std::string out;
		for (size_t i = 2; i < fields.size(); ++i)
			out += (i > 2 ? "|" : "") + fields[i];
		return out;
	}

	class SplitRenderer
	{
	public:
		SplitRenderer()
		{
			const std::string dll = ResolveBesideOrParent(Here(), "vprenderer\\VideoProcessorVPRenderer.dll");
			module_ = LoadLibraryExA(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			if (!module_) return;
			describe_ = reinterpret_cast<Export>(GetProcAddress(module_, "VideoProcessorLibplaceboDescribeSettingsForTest"));
			fingerprint_ = reinterpret_cast<Export>(GetProcAddress(module_, "VideoProcessorLibplaceboSettingsFingerprintForTest"));
			dump_ = reinterpret_cast<SettingsDumpFn>(GetProcAddress(module_, "VideoProcessorLibplaceboSettingsDumpForTest"));
			char temp[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, temp);
			static unsigned long instanceId = 0;
			folder_ = std::string(temp) + "vp-split-settings-" + std::to_string(GetCurrentProcessId()) + "-" +
				std::to_string(++instanceId) + "\\";
			CreateDirectoryA(folder_.c_str(), nullptr);
		}
		~SplitRenderer()
		{
			for (const std::string& p : writtenFiles_) DeleteFileA(p.c_str());
			for (const std::string& d : writtenDirs_) RemoveDirectoryA(d.c_str());
			if (!folder_.empty()) RemoveDirectoryA(folder_.c_str());
			if (module_)
			{
				FreeLibrary(module_);
				module_ = nullptr;
			}
		}
		SplitRenderer(const SplitRenderer&) = delete;
		SplitRenderer& operator=(const SplitRenderer&) = delete;

		bool Ready() const { return module_ && describe_ && fingerprint_ && dump_; }

		SplitEvaluation EvaluateSplit(const std::string& hostText, const std::string& vpvText = std::string())
		{
			SplitEvaluation e;
			const std::string sub = folder_ + "r" + std::to_string(counter_++) + "\\";
			CreateDirectoryA(sub.c_str(), nullptr);
			writtenDirs_.push_back(sub);
			const std::string hostPath = sub + "VideoProcessor.cfg";
			writtenFiles_.push_back(hostPath);
			{
				std::ofstream out(hostPath, std::ios::trunc | std::ios::binary);
				out << hostText;
			}
			if (!vpvText.empty())
			{
				const std::string vpvPath = sub + "vpv.cfg";
				writtenFiles_.push_back(vpvPath);
				std::ofstream out(vpvPath, std::ios::trunc | std::ios::binary);
				out << vpvText;
			}
			std::vector<char> buffer(1 << 20);
			const int described = describe_(hostPath.c_str(), buffer.data(), static_cast<int>(buffer.size()));
			if (described <= 0) return e;
			e.describe = buffer.data();
			e.describe.erase(std::remove(e.describe.begin(), e.describe.end(), '\r'), e.describe.end());
			std::fill(buffer.begin(), buffer.end(), '\0');
			const int fingerprinted = fingerprint_(hostPath.c_str(), buffer.data(), static_cast<int>(buffer.size()));
			if (fingerprinted <= 0) return e;
			std::vector<std::string> fields = Split(buffer.data(), '|');
			if (fields.size() > 2) fields.erase(fields.begin(), fields.begin() + 2);
			e.fingerprint = fields;
			std::fill(buffer.begin(), buffer.end(), '\0');
			const int dumped = dump_(hostPath.c_str(), buffer.data(), static_cast<int>(buffer.size()));
			if (dumped <= 0) return e;
			std::string dumpText(buffer.data());
			dumpText.erase(std::remove(dumpText.begin(), dumpText.end(), '\r'), dumpText.end());
			static const std::string kLiveMarker = "@@fingerprint-live\n";
			static const std::string kRestartMarker = "@@fingerprint-restart\n";
			const size_t livePos = dumpText.find(kLiveMarker);
			const size_t restartPos = dumpText.find(kRestartMarker);
			if (livePos == std::string::npos || restartPos == std::string::npos || restartPos < livePos)
				return e;
			for (const std::string& line : Split(dumpText.substr(0, livePos), '\n'))
			{
				if (line.empty() || line.rfind("configurationIdentity=", 0) == 0 || line.rfind("configurationPath=", 0) == 0
					|| line.rfind("profileValues=", 0) == 0)
					continue;
				e.parsedDumpBody += line;
				e.parsedDumpBody += '\n';
			}
			std::string liveRaw = dumpText.substr(livePos + kLiveMarker.size(), restartPos - (livePos + kLiveMarker.size()));
			while (!liveRaw.empty() && liveRaw.back() == '\n') liveRaw.pop_back();
			e.liveFingerprint = DropLeadingFingerprintFields(liveRaw);
			std::string restartRaw = dumpText.substr(restartPos + kRestartMarker.size());
			while (!restartRaw.empty() && restartRaw.back() == '\n') restartRaw.pop_back();
			e.restartFingerprint = DropLeadingFingerprintFields(restartRaw);
			e.ok = true;
			return e;
		}

		SplitEvaluation EvaluateMixed(const std::string& mixedText)
		{
			std::string hostText, vpvText;
			SplitMixedConfig(mixedText, hostText, vpvText);
			return EvaluateSplit(hostText, vpvText);
		}

	private:
		using Export = int(__cdecl*)(const char*, char*, int);
		using SettingsDumpFn = int(__cdecl*)(const char* configPath, char* out, int size);
		HMODULE module_ = nullptr;
		Export describe_ = nullptr;
		Export fingerprint_ = nullptr;
		SettingsDumpFn dump_ = nullptr;
		std::string folder_;
		std::vector<std::string> writtenFiles_;
		std::vector<std::string> writtenDirs_;
		int counter_ = 0;
	};

	inline std::string ConfigWith(const std::string& key, const std::string& value, bool vpv)
	{
		return Base() + (vpv ? "[vpv]\n" : "") + key + ": " + value + "\n";
	}

	inline const Exception* FindException(const std::vector<Exception>& list, const std::string& key, const char* outcome)
	{
		for (const Exception& e : list)
			if (key == e.key && std::string(outcome) == e.outcome) return &e;
		return nullptr;
	}

	// Checks `found` (key, outcome) pairs against `list`: each must be listed with a reason, and every
	// listed entry must have been found.
	inline void CheckAgainst(const char* what, const std::vector<Exception>& list,
		const std::vector<std::pair<std::string, std::string>>& found, const char* outcomeFilter)
	{
		std::ostringstream problems;
		int reported = 0;
		for (const auto& f : found)
		{
			const Exception* e = FindException(list, f.first, f.second.c_str());
			if (!e || std::string(e->reason).empty())
			{
				problems << "\n  unlisted: { \"" << f.first << "\", \"" << f.second << "\", \"\" },";
				++reported;
			}
		}
		for (const Exception& e : list)
		{
			if (outcomeFilter && std::string(e.outcome).rfind(outcomeFilter, 0) != 0) continue;
			bool seen = false;
			for (const auto& f : found) seen = seen || (f.first == e.key && f.second == e.outcome);
			if (!seen)
			{
				problems << "\n  stale: { \"" << e.key << "\", \"" << e.outcome << "\" }";
				++reported;
			}
		}
		if (reported > 0)
		{
			const std::string message = std::string(what) + ": " + std::to_string(reported) + " allow-list problem(s)" + problems.str();
			Logger::WriteMessage((message + "\n").c_str());
			const std::wstring wide(message.begin(), message.end());
			Assert::Fail(wide.c_str());
		}
	}

	inline std::set<std::string> DocumentedTicks(const std::string& docs)
	{
		std::set<std::string> ticks;
		static const std::regex tick("`([A-Za-z0-9_.\\-]+)`");
		for (std::sregex_iterator it(docs.begin(), docs.end(), tick), last; it != last; ++it)
			ticks.insert((*it)[1].str());
		return ticks;
	}
}

namespace SettingsFingerprintStructureTest
{
	using namespace SettingsTestSupport;
	using namespace SettingsFingerprintStructure;

	TEST_CLASS(SettingsFingerprintStructureTests)
	{
	public:
		// 2a: the key universe.
		TEST_METHOD(ValidatedAndVpvKeysAreEnumerated)
		{
			const std::string text = HeaderText();
			Assert::IsTrue(!text.empty(), L"RendererProfileConfig.h found from __FILE__");
			const std::set<std::string> keys = ValidatedKeys(text);
			const std::vector<std::string> vpv = VpvKeys(text);
			std::set<std::string> all(keys.begin(), keys.end());
			all.insert(vpv.begin(), vpv.end());
			Logger::WriteMessage(("keys: " + std::to_string(keys.size()) + " validated + " + std::to_string(vpv.size()) + " [vpv]\n").c_str());
			Assert::IsTrue(all.size() > 100, L"more than 100 keys");
			Assert::IsTrue(vpv.size() >= 5, L"the [vpv] key list was parsed");
			// Guard for the GPU harness: IsVpvSectionKey() in RendererCaptureHarnessTests.cpp duplicates this list.
			const std::set<std::string> expected = { "pipeline_original_pathway", "pipeline_order", "pipeline_slots_off",
				"calibration_lut_stage", "pipeline_entrance_once", "output_segments_merged", "frame_analysis_store",
				"resync_event", "entrance_gpu_drain", "dither_need", "hdr_inference" };
			Assert::IsTrue(std::set<std::string>(vpv.begin(), vpv.end()) == expected,
				L"the [vpv] keys in VpvSchemaKeys.h changed: update IsVpvSectionKey() in RendererCaptureHarnessTests.cpp and this list");
		}

		// 2b: a validator-accepted probe changes the fingerprint (a live edit of the key is applied).
		TEST_METHOD(EveryAcceptedKeyChangesTheFingerprint)
		{
			SplitRenderer renderer;
			Assert::IsTrue(renderer.Ready(), L"the renderer DLL and its settings exports");
			const std::string text = HeaderText();
			std::vector<std::pair<std::string, bool>> universe;   // key, isVpv
			{
				const std::vector<std::string> vpv = VpvKeys(text);
				std::set<std::string> vpvSet(vpv.begin(), vpv.end());
				for (const std::string& k : vpv) universe.emplace_back(k, true);
				for (const std::string& k : ValidatedKeys(text))
					if (!vpvSet.count(k)) universe.emplace_back(k, false);
			}
			const SplitEvaluation base = renderer.EvaluateSplit(Base());
			Assert::IsTrue(base.ok, L"the base configuration loads");
			const SplitEvaluation again = renderer.EvaluateSplit(Base());
			Assert::IsTrue(again.ok && again.fingerprint == base.fingerprint
				&& again.restartFingerprint == base.restartFingerprint
				&& again.parsedDumpBody == base.parsedDumpBody,
				L"the same file twice gives the same fingerprint and parsed renderer dump");
			Assert::IsTrue(base.fingerprint.size() > 100, L"the fingerprint has many fields");
			// Negative control: a comment must not move fingerprint or parsed renderer dump.
			const SplitEvaluation control = renderer.EvaluateSplit(Base() + "# a comment that changes the file text only\n\n");
			Assert::IsTrue(control.ok && control.fingerprint == base.fingerprint
				&& control.restartFingerprint == base.restartFingerprint
				&& control.parsedDumpBody == base.parsedDumpBody,
				L"a comment leaves the fingerprint and parsed dump unchanged");

			// TD-08 same-input negative control: retirement_a under [vprenderer.Default] echoes into liveFingerprint
			// (raw profileValues) while leaving parsed renderer state (describe, restartFingerprint, parsedDumpBody) unchanged.
			{
				const SplitEvaluation unwired = renderer.EvaluateSplit(Base(), "[vprenderer.Default]\nretirement_a: approve\n");
				Assert::IsTrue(unwired.ok, L"TD-08 negative control: retirement_a config must load");
				Assert::AreNotEqual(base.liveFingerprint, unwired.liveFingerprint,
					L"TD-08 negative control: raw liveFingerprint tautologically changes on unwired profileValues echo");
				Assert::AreEqual(base.describe, unwired.describe,
					L"TD-08 negative control: unwired key must leave describe unchanged");
				Assert::AreEqual(base.restartFingerprint, unwired.restartFingerprint,
					L"TD-08 negative control: unwired key must leave restartFingerprint unchanged");
				Assert::AreEqual(base.parsedDumpBody, unwired.parsedDumpBody,
					L"TD-08 negative control: unwired key must leave parsedDumpBody unchanged");
			}

			std::vector<std::pair<std::string, std::string>> found;
			std::map<std::string, int> counts;
			for (const auto& entry : universe)
			{
				const std::string& key = entry.first;
				bool accepted = false, loaded = false, changed = false, describeChanged = false;
				for (const std::string& probe : ProbeCandidates(text, key))
				{
					if (!Accepts(key, probe)) continue;
					accepted = true;
					const SplitEvaluation e = entry.second
						? renderer.EvaluateSplit(Base(), "[vpv]\n" + key + ": " + probe + "\n")
						: (Vpv::SidecarConfig::IsVpvOwnedKey("vprenderer.default", key, probe)
							? renderer.EvaluateSplit(Base(), "[vprenderer.Default]\n" + key + ": " + probe + "\n")
							: renderer.EvaluateSplit(Base() + key + ": " + probe + "\n"));
					if (!e.ok) continue;
					loaded = true;
					// TD-08: Require parsed renderer state change (not just raw profileValues liveFingerprint echo).
					const bool parsedChanged = (e.describe != base.describe)
						|| (e.restartFingerprint != base.restartFingerprint)
						|| (e.parsedDumpBody != base.parsedDumpBody);
					if (parsedChanged) { changed = true; break; }
					if (e.describe != base.describe) describeChanged = true;
				}
				if (changed) { ++counts["changed"]; continue; }
				std::string outcome = !accepted ? "NO_ACCEPTED_PROBE" : !loaded ? "LOAD_REJECTED" : "FINGERPRINT_UNCHANGED";
				++counts[outcome];
				found.emplace_back(key, outcome);
				Logger::WriteMessage(("OUTCOME " + key + " " + outcome + " group=" + GroupOf(text, key) + "\n").c_str());
				if (outcome == "FINGERPRINT_UNCHANGED" && describeChanged)
					Logger::WriteMessage(("HINT GAP-CANDIDATE " + key + ": the settings dump changes but the fingerprint does not\n").c_str());
			}
			std::ostringstream summary;
			summary << "keys probed: " << universe.size();
			for (const auto& c : counts) summary << ", " << c.first << "=" << c.second;
			summary << "; allow-list entries: " << FingerprintExceptions().size() << "\n";
			Logger::WriteMessage(summary.str().c_str());
			CheckAgainst("fingerprint structure", FingerprintExceptions(), found, nullptr);
		}

		// 2c: the defaults the tables carry are valid and agree with the renderer's empty-config values.
		TEST_METHOD(TableDefaultsAreAcceptedAndMatchTheRenderer)
		{
			Renderer renderer;
			Assert::IsTrue(renderer.Ready());
			const Evaluation empty = renderer.Evaluate(Base());
			Assert::IsTrue(empty.ok);
			std::vector<std::pair<std::string, std::string>> found;
			auto check = [&](const std::string& key, const std::string& value, const char* source)
			{
				if (!Accepts(key, value))
					found.emplace_back(key, "DEFAULT_REJECTED");
				bool present = false;
				const std::string rendered = DescribeValue(empty.describe, key, &present);
				if (present && std::string(source) == "defaults" && !Vpv::SameValue(rendered, value) && !Vpv::SameValue(IntegerSwitch(rendered), value))
				{
					found.emplace_back(key, "DEFAULT_MISMATCH");
					Logger::WriteMessage(("DETAIL " + key + ": table '" + value + "', renderer '" + rendered + "'\n").c_str());
				}
			};
			for (const Vpv::KeyValue& kv : Vpv::TierTable().defaults) check(kv.key, kv.value, "defaults");
			for (const OriginalPathway::Override& o : OriginalPathway::Overrides()) check(o.key, o.value, "original");
			std::sort(found.begin(), found.end());
			found.erase(std::unique(found.begin(), found.end()), found.end());
			CheckAgainst("table defaults", DefaultsExceptions(), found, "DEFAULT_");
		}

		// 2d: every VP-V key is documented.
		TEST_METHOD(EveryVpvKeyIsInTheSettingsReference)
		{
			const std::string docs = ReadFile(RepoRoot() + "docs\\settings\\VP-settings-reference.md");
			Assert::IsTrue(!docs.empty(), L"docs\\settings\\VP-settings-reference.md found");
			const std::set<std::string> ticks = DocumentedTicks(docs);
			std::set<std::string> keys;
			const Vpv::Table& table = Vpv::TierTable();
			for (const Vpv::KeyValue& kv : table.defaults) keys.insert(kv.key);
			for (const Vpv::Unit& u : table.units)
			{
				for (const Vpv::Toggle& t : u.toggles) keys.insert(t.key);
			}
			for (const Vpv::FeatureCost& fc : table.featureCosts)
				if (fc.key && *fc.key) keys.insert(fc.key);
			for (const OriginalPathway::Override& o : OriginalPathway::Overrides()) keys.insert(o.key);
			for (const std::string& k : VpvKeys(HeaderText())) keys.insert(k);
			// TD-35: Union with every validated key and IsKnownGlobalKey entry in VpvSchemaKeys.h.
			{
				const std::string vpvSchemaText = ReadFile(RepoRoot() + "src\\VP-V\\modules\\control\\config\\VpvSchemaKeys.h");
				Assert::IsFalse(vpvSchemaText.empty(), L"VpvSchemaKeys.h must load");
				static const std::regex keyEq(R"re(\bkey\s*==\s*"([^"]+)")re");
				size_t schemaKeyCount = 0;
				for (std::sregex_iterator it(vpvSchemaText.begin(), vpvSchemaText.end(), keyEq), end; it != end; ++it)
				{
					keys.insert((*it)[1].str());
					++schemaKeyCount;
				}
				Assert::IsTrue(schemaKeyCount > 200u, L"TD-35 parser floor: VpvSchemaKeys.h must yield >200 keys");
				const std::string globalBody = FunctionBody(vpvSchemaText, "inline bool IsKnownGlobalKey(");
				Assert::IsFalse(globalBody.empty(), L"TD-35 parser floor: IsKnownGlobalKey( must be found");
				static const std::regex quoted(R"re("([a-z0-9_]+)")re");
				size_t globalCount = 0;
				for (std::sregex_iterator it(globalBody.begin(), globalBody.end(), quoted), end; it != end; ++it)
				{
					const std::string k = (*it)[1].str();
					if (k != "vpv") { keys.insert(k); ++globalCount; }
				}
				Assert::IsTrue(globalCount >= 15u, L"TD-35 parser floor: IsKnownGlobalKey must yield [vpv] global keys");
			}
			keys.insert(table.pathwayKey);
			std::vector<std::pair<std::string, std::string>> found;
			for (const std::string& k : keys)
				if (!ticks.count(k)) found.emplace_back(k, "UNDOCUMENTED");
			Logger::WriteMessage(("VP-V keys: " + std::to_string(keys.size()) + ", undocumented: " + std::to_string(found.size()) + "\n").c_str());
			CheckAgainst("settings reference", DocsExceptions(), found, nullptr);
		}
	};
}

#include <VP-V/core/SlotRegistry.h>
#include "SlotOverrideLayout.h"

namespace SlotOverrideLayoutTest
{
	using namespace SettingsTestSupport;

	// T4 pre-check on the CPU (RTX run 2026-10-31): the configurations EverySlotOffEqualsItsOriginalOverrides
	// renders must load as the harness's input profile, with every override applied. Written into the input
	// profile, downscale_light made the loader reject the file and the GPU test compared against the
	// fallback configuration. This replicates Run's own header lines (RendererCaptureHarnessTests.cpp).
	TEST_CLASS(SlotOverrideLayoutTests)
	{
	public:
		TEST_METHOD(EverySlotsWrittenOverridesLoadAndApply)
		{
			SettingsFingerprintStructure::SplitRenderer renderer;
			Assert::IsTrue(renderer.Ready(), L"the renderer DLL and its settings exports");
			const std::string rendering = "[vprenderer.Default]\ndithering: off\ndeband: off\n";
			auto head = [](const std::string& capturePath) {
				return "[general]\npersist_profile_selection: false\n[vprenderer.input.low_latency]\nwhen: $source_rate > 0\ncapture_path: " +
					capturePath + "\n";
			};
			std::string problems;
			int slots = 0, checked = 0;
			for (const PipelineSlots::Info& info : PipelineSlots::Slots())
			{
				if (!PipelineSlots::SwitchHonoured(info.id)) continue;
				++slots;
				const std::string slot = info.name;
				const SlotOverrideLayout::Layout layout = SlotOverrideLayout::ForSlot(slot, "gpu", "finish");
				const Evaluation off = renderer.EvaluateMixed(head("gpu") + rendering + "[vpv]\nentrance_gpu_drain: finish\npipeline_slots_off: " + slot + "\n");
				const Evaluation written = renderer.EvaluateMixed(head(layout.capturePath) + SlotOverrideLayout::Extra(layout, rendering));
				if (!off.ok || DescribeValue(off.describe, "rule").find("input/low_latency") == std::string::npos)
					problems += "\n  " + slot + ": the slot-off configuration does not load as the input profile";
				if (!written.ok || DescribeValue(written.describe, "rule").find("input/low_latency") == std::string::npos)
				{
					problems += "\n  " + slot + ": the written overrides do not load as the input profile (rule '" +
						DescribeValue(written.describe, "rule") + "')";
					continue;
				}
				for (const OriginalPathway::Override& o : OriginalPathway::Overrides())
				{
					if (slot != o.slot || !o.value[0]) continue;
					bool present = false;
					const std::string rendered = DescribeValue(written.describe, o.key, &present);
					if (!present) continue;
					++checked;
					const std::string asSwitch = rendered == "1" ? "on" : rendered == "0" ? "off" : rendered;
					if (!Vpv::SameValue(rendered, o.value) && !Vpv::SameValue(asSwitch, o.value))
						problems += "\n  " + slot + ": " + o.key + " written '" + o.value + "' but loaded '" + rendered + "'";
				}
			}
			Logger::WriteMessage(("slots: " + std::to_string(slots) + ", override values checked: " + std::to_string(checked) + "\n").c_str());
			Assert::IsTrue(slots > 5, L"the switchable slots were found");
			Assert::IsTrue(problems.empty(), std::wstring(problems.begin(), problems.end()).c_str());
		}

		// dither_need ([vpv], default off): parse and fingerprint. auto is a different configuration from off (case-insensitive), an
		// invalid value falls back to off, and on the Original pathway "auto" is the same configuration as off (the overlay).
		TEST_METHOD(DitherNeedParsesAndTheOriginalOverlayForcesItOff)
		{
			SettingsFingerprintStructure::SplitRenderer renderer;
			Assert::IsTrue(renderer.Ready(), L"the renderer DLL and its settings exports");
			auto with = [&](const std::string& vpv) { return renderer.EvaluateSplit(Base(), vpv.empty() ? std::string() : ("[vpv]\n" + vpv)); };
			const Evaluation none = with("");
			const Evaluation off = with("dither_need: off\n");
			const Evaluation on = with("dither_need: auto\n");
			const Evaluation upper = with("dither_need: AUTO\n");
			const Evaluation bad = with("dither_need: zzz_invalid\n");
			Assert::IsTrue(none.ok && off.ok && on.ok && upper.ok, L"off and auto load");
			Assert::IsTrue(none.fingerprint == off.fingerprint, L"absent is the same as off (the default)");
			Assert::IsTrue(on.fingerprint != off.fingerprint, L"auto changes the fingerprint");
			Assert::IsTrue(upper.fingerprint == on.fingerprint, L"the value is case-insensitive");
			// HF item 4 (refs/r2-composite-reds-locate2.md part 1 red 1, held fix 18:34): the schema validator (VpvSchemaKeys.h IsChoice
			// off|auto) refuses "zzz_invalid" and the loader then drops the profile rules, so the whole fingerprint differs from off's;
			// the intent (an invalid value gives off) is checked on the setting itself.
			Assert::AreEqual(std::string("off"), DescribeValue(bad.describe, "dither_need"), L"an invalid value gives off");
			const Evaluation originalOff = with("pipeline_original_pathway: on\n");
			const Evaluation originalAuto = with("pipeline_original_pathway: on\ndither_need: auto\n");
			Assert::IsTrue(originalAuto.fingerprint == originalOff.fingerprint, L"on the Original pathway auto is forced off");
		}

		// CB W4-4 (settings-plumbing-cleanup: GEM-035, GEM-046):
		// - uppercase 'X' accepted in source_resolution
		// - mixed-case accepted in pipeline_order and pipeline_slots_off
		// - upscale_light accepted in legacy [display]
		// - AppendDelta includes frame_analysis_store and resync_event, and VpvSettingsDump includes engineOffForced.
		TEST_METHOD(PlumbingCleanupCaseNormalisationLegacyUpscaleLightAndDeltaDumpTerms)
		{
			// GEM-046: uppercase 'X' in source_resolution and mixed-case pipeline_order / pipeline_slots_off.
			Assert::IsTrue(SettingsFingerprintStructure::Accepts("source_resolution", "1920X1080"),
				L"uppercase X in source_resolution must be accepted");
			Assert::IsTrue(SettingsFingerprintStructure::Accepts("source_resolution", "1920x1080"),
				L"lowercase x in source_resolution stays accepted");
			Assert::IsFalse(SettingsFingerprintStructure::Accepts("source_resolution", "1920Z1080"),
				L"invalid separator in source_resolution rejected");
			Assert::IsTrue(SettingsFingerprintStructure::Accepts("pipeline_order", "Repair.Deband, Scaling.Rebase"),
				L"mixed-case pipeline_order accepted");
			Assert::IsTrue(SettingsFingerprintStructure::Accepts("pipeline_slots_off", "Repair.Deband"),
				L"mixed-case pipeline_slots_off accepted");
			Assert::IsFalse(RendererProfileConfig::ValidateBaseSetting("source_resolution", "1920X1080"),
				L"Bill purity negative control: Bill's base validator must not accept VP-V source_resolution");

			// GEM-046 (S6-H5): legacy [display] section accepts upscale_light using a unique temp file + RAII cleanup.
			{
				ConfigFile cfg;
				char baseDir[MAX_PATH] = {};
				char uniqueFile[MAX_PATH] = {};
				Assert::IsTrue(GetTempPathA(MAX_PATH, baseDir) != 0);
				Assert::IsTrue(GetTempFileNameA(baseDir, "vpd", 0, uniqueFile) != 0);
				const std::string path = uniqueFile;
				struct TempDeleteGuard
				{
					std::string p;
					~TempDeleteGuard() { DeleteFileA(p.c_str()); }
				} cleanup{ path };
				{
					std::ofstream f(path, std::ios::binary | std::ios::trunc);
					f << "[display]\nupscale_light: gamma\ndownscale_light: linear\n";
				}
				Assert::IsTrue(cfg.Load(path, ConfigFile::ReadPolicy::Fresh), L"legacy display cfg loads");
				std::string err;
				Assert::IsTrue(Vpv::SidecarConfig::ValidateVpvConfig(cfg, err),
					std::wstring(err.begin(), err.end()).c_str());
				Assert::IsFalse(RendererProfileConfig::ValidateBaseSetting("upscale_light", "gamma"),
					L"Bill purity negative control: Bill's base validator must not accept VP-V upscale_light");
			}

			// GEM-035 (S6-H5): behavioral verification of VpvRendererSettings::AppendDelta and
			// VideoProcessorLibplaceboSettingsDumpForTest (replacing raw C++ source-file substring greps).
			{
				const VpvRenderer::Fields base{};
				std::vector<const char*> delta;

				// Negative control: identical settings produce an empty delta.
				VpvRendererSettings::AppendDelta(base, base, delta);
				Assert::IsTrue(delta.empty(), L"negative control: AppendDelta(base, base) must be empty");

				// Mutating frameAnalysisStore appends "frame_analysis_store" (and not "resync_event").
				VpvRenderer::Fields mutStore = base;
				mutStore.frameAnalysisStore = !base.frameAnalysisStore;
				delta.clear();
				VpvRendererSettings::AppendDelta(base, mutStore, delta);
				Assert::IsTrue(std::find_if(delta.begin(), delta.end(),
					[](const char* s) { return std::strcmp(s, "frame_analysis_store") == 0; }) != delta.end(),
					L"AppendDelta must report frame_analysis_store when mutated");
				Assert::IsTrue(std::find_if(delta.begin(), delta.end(),
					[](const char* s) { return std::strcmp(s, "resync_event") == 0; }) == delta.end(),
					L"AppendDelta must not report resync_event when only frameAnalysisStore changed");

				// Mutating resyncEvent appends "resync_event" (and not "frame_analysis_store").
				VpvRenderer::Fields mutResync = base;
				mutResync.resyncEvent = (base.resyncEvent == "on") ? "off" : "on";
				delta.clear();
				VpvRendererSettings::AppendDelta(base, mutResync, delta);
				Assert::IsTrue(std::find_if(delta.begin(), delta.end(),
					[](const char* s) { return std::strcmp(s, "resync_event") == 0; }) != delta.end(),
					L"AppendDelta must report resync_event when mutated");
				Assert::IsTrue(std::find_if(delta.begin(), delta.end(),
					[](const char* s) { return std::strcmp(s, "frame_analysis_store") == 0; }) == delta.end(),
					L"AppendDelta must not report frame_analysis_store when only resyncEvent changed");
			}

			// Behavioral settings-dump check for engineOffForced via VideoProcessorLibplaceboSettingsDumpForTest:
			{
				using DumpExport = int(__cdecl*)(const char*, char*, int);
				const std::string dllPath = ResolveBesideOrParent(Here(), "vprenderer\\VideoProcessorVPRenderer.dll");
				HMODULE mod = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
				struct DllGuard { HMODULE m; ~DllGuard() { if (m) FreeLibrary(m); } } dllGuard{ mod };
				Assert::IsNotNull(mod, L"VideoProcessorVPRenderer.dll must load");
				DumpExport dumpFn = reinterpret_cast<DumpExport>(GetProcAddress(mod, "VideoProcessorLibplaceboSettingsDumpForTest"));
				Assert::IsNotNull(dumpFn, L"VideoProcessorLibplaceboSettingsDumpForTest export must exist");

				unsigned long dumpCounter = 0;
				auto evalDump = [&](const std::string& hostCfgText, const std::string& vpvCfgText = std::string()) -> std::string {
					char baseDir[MAX_PATH] = {};
					Assert::IsTrue(GetTempPathA(MAX_PATH, baseDir) != 0);
					const std::string sub = std::string(baseDir) + "vp_dump_" + std::to_string(GetCurrentProcessId()) + "_" +
						std::to_string(++dumpCounter) + "\\";
					CreateDirectoryA(sub.c_str(), nullptr);
					const std::string hostPath = sub + "VideoProcessor.cfg";
					const std::string vpvPath = sub + "vpv.cfg";
					struct TempDirGuard
					{
						std::string dir, host, vpv;
						~TempDirGuard()
						{
							DeleteFileA(host.c_str());
							DeleteFileA(vpv.c_str());
							RemoveDirectoryA(dir.c_str());
						}
					} guard{ sub, hostPath, vpvPath };
					{
						std::ofstream out(hostPath, std::ios::binary | std::ios::trunc);
						out << hostCfgText;
					}
					if (!vpvCfgText.empty())
					{
						std::ofstream out(vpvPath, std::ios::binary | std::ios::trunc);
						out << vpvCfgText;
					}
					std::vector<char> buf(1 << 20, '\0');
					const int n = dumpFn(hostPath.c_str(), buf.data(), static_cast<int>(buf.size()));
					Assert::IsTrue(n > 0, L"SettingsDump export must succeed on valid config");
					std::string text = buf.data();
					text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
					return text;
				};

				const std::string dumpDefault = evalDump(Base());
				bool foundDefault = false;
				const std::string defaultVal = DescribeValue(dumpDefault, "engineOffForced", &foundDefault);
				Assert::IsTrue(foundDefault, L"VpvDumpRendererSettings must emit engineOffForced=<value>");
				Assert::IsTrue(defaultVal.empty(), L"negative control: default Base() leaves engineOffForced empty");

				const std::string dumpForced = evalDump(
					Base(), "[vprenderer.Default]\nvector_demand: off\ndejudder_strength: 0.5\ninterpolation: always\n");
				bool foundForced = false;
				const std::string forcedVal = DescribeValue(dumpForced, "engineOffForced", &foundForced);
				Assert::IsTrue(foundForced && !forcedVal.empty(),
					L"vector_demand=off with active de-judder/interpolation must populate engineOffForced in dump");
			}
		}
	};
}
