// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// COMBINATION RUNNER (settings agent, 2026-10-24): runs the pairwise / high-risk / random
// combinations written by tools/vpv_tests (one per line: name=..;dim=value;...), CPU only.
//
// Per combination:
//   1. the renderer profile it implies (the unit tier presets from the VP-V table + the toggle
//      values) must be accepted by VP's own config reader (RendererProfileConfig::Read);
//   2. the queue/timing logic runs it (QueueStressHarness: rate, queue frames, low latency,
//      render-ahead, hiccup repair, look-ahead), 90 simulated seconds, with the seed's random
//      faults for rnd-* lines; any invariant failure fails the combination;
//   3. the delay planner gives the combination's queue frames a constant total.
// Failing lines are appended verbatim + " # reason" to VP_COMBO_LOG for replay
// (tools/run_combinations.ps1 -Replay). Without VP_COMBO_FILE a small built-in set runs, so the
// test always exercises the path. GPU combinations are the BenchKit's (VP_COMBO_GPU=1 is
// reserved; nothing here touches the GPU).

#include <ConfigFile.h>
#include <VP-V/core/DelayBudgetLadder.h>
#include <RendererProfileConfig.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>

#include <VP-V/modules/control/config/config_pages/VpvTierTable.generated.h>
#include <VP-V/tests/support/QueueStressHarness.h>
#include "SettingsTestSupport.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <vector>
#include <windows.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace CombinationRunnerTest
{
	namespace
	{
		std::string Env(const char* name)
		{
			char* value = nullptr;
			size_t length = 0;
			if (_dupenv_s(&value, &length, name) != 0 || !value) return {};
			std::string text = value;
			free(value);
			return text;
		}

		std::map<std::string, std::string> ParseLine(const std::string& line)
		{
			std::map<std::string, std::string> dims;
			std::stringstream in(line);
			std::string item;
			while (std::getline(in, item, ';'))
			{
				const size_t eq = item.find('=');
				if (eq == std::string::npos) continue;
				dims[Vpv::Trim(item.substr(0, eq))] = Vpv::Trim(item.substr(eq + 1));
			}
			return dims;
		}

		double RateHz(const std::string& text)
		{
			const double v = std::atof(text.c_str());
			// 23.976 / 29.97 / 59.94 are the 1000/1001 rates exactly.
			if (std::abs(v - 23.976) < 0.01) return 24000.0 / 1001.0;
			if (std::abs(v - 29.97) < 0.01) return 30000.0 / 1001.0;
			if (std::abs(v - 59.94) < 0.01) return 60000.0 / 1001.0;
			return v;
		}

		// The [vprenderer] profile keys a combination implies (tier-free: defaults + unit toggles).
		std::map<std::string, std::string> ProfileKeys(const std::map<std::string, std::string>& dims)
		{
			const Vpv::Table& table = Vpv::TierTable();
			std::map<std::string, std::string> keys;
			for (const Vpv::KeyValue& kv : table.defaults)
			{
				const auto v = dims.find(kv.key);
				if (v != dims.end()) keys[kv.key] = v->second;
			}
			for (const Vpv::Unit& u : table.units)
			{
				for (const Vpv::Toggle& t : u.toggles)
				{
					const auto v = dims.find(t.key);
					if (v != dims.end()) keys[t.key] = v->second;
				}
			}
			return keys;
		}

		// The [vprenderer] profile text of `keys`.
		std::string ProfileText(const std::map<std::string, std::string>& keys)
		{
			std::string text = "[vprenderer]\n";
			for (const auto& kv : keys) text += kv.first + ": " + kv.second + "\n";
			return text;
		}

		// P6 N3: the profile text is split as the product stores it (WriteSplitConfigFiles: Bill's
		// VideoProcessor.cfg + sibling vpv.cfg). Bill's own RendererProfileConfig::Read must accept the
		// host file and Vpv::SidecarConfig::ValidateVpvConfig the vpv.cfg. Expected values: every key of
		// `keys` is read back from exactly one of the two files with the value written, and a key/value
		// Bill's base validator rejects never stays in Bill's file. (Old form: ValidateVpvConfig on the
		// unsplit text only, so a Bill key Bill rejects passed.) `hostKeys` receives the keys found in
		// the host file.
		bool ConfigAccepted(const std::map<std::string, std::string>& keys, std::string& error,
			std::map<std::string, std::string>* hostKeys = nullptr)
		{
			SettingsTestSupport::ScopedSplitConfigDir dir("vp-combo", ProfileText(keys));
			ConfigFile host;
			if (!host.Load(dir.hostPath, ConfigFile::ReadPolicy::Fresh))
			{
				error = "host VideoProcessor.cfg did not load";
				return false;
			}
			RendererProfileConfig::Model model;
			std::string billError;
			if (!RendererProfileConfig::Read(host, model, billError))
			{
				error = "Bill's RendererProfileConfig::Read rejected the host file: " + billError;
				return false;
			}
			ConfigFile vpv;
			const bool hasVpv = !dir.vpvPath.empty();
			if (hasVpv)
			{
				if (!vpv.Load(dir.vpvPath, ConfigFile::ReadPolicy::Fresh))
				{
					error = "vpv.cfg did not load";
					return false;
				}
				std::string vpvError;
				if (!Vpv::SidecarConfig::ValidateVpvConfig(vpv, vpvError))
				{
					error = "ValidateVpvConfig rejected vpv.cfg: " + vpvError;
					return false;
				}
			}
			for (const auto& kv : keys)
			{
				std::string inHost, inVpv;
				const bool isInHost = host.TryGetString("vprenderer", kv.first, inHost);
				const bool isInVpv = hasVpv && vpv.TryGetString("vprenderer", kv.first, inVpv);
				if (isInHost == isInVpv)
				{
					error = kv.first + (isInHost ? " is in both files" : " is in neither file");
					return false;
				}
				const std::string& got = isInHost ? inHost : inVpv;
				if (got != kv.second)
				{
					error = kv.first + " reads back '" + got + "', expected '" + kv.second + "'";
					return false;
				}
				if (isInHost && !RendererProfileConfig::ValidateBaseSetting(kv.first, kv.second))
				{
					error = kv.first + "=" + kv.second + " stayed in Bill's file but Bill's validator rejects it";
					return false;
				}
				if (isInHost && hostKeys) (*hostKeys)[kv.first] = got;
			}
			return true;
		}

		// Empty when the combination passes, else the reason.
		std::string RunCombination(const std::map<std::string, std::string>& dims)
		{
			using namespace QueueStress;
			const auto get = [&](const char* k, const char* fallback)
			{
				const auto it = dims.find(k);
				return it == dims.end() ? std::string(fallback) : it->second;
			};
			std::string error;
			if (!ConfigAccepted(ProfileKeys(dims), error)) return "config rejected: " + error;

			const double rate = RateHz(get("rate", "23.976"));
			const int frames = std::atoi(get("queue_frames", "4").c_str());
			const bool lowLatency = get("low_latency", "off") == "on";
			Scenario s;
			const std::string name = get("name", "combo");
			if (name.rfind("rnd-", 0) == 0)
			{
				// The random line's own faults: its index seeds the scenario's event list.
				uint64_t seed = 1469598103934665603ull;
				for (char c : name) seed = (seed ^ static_cast<unsigned char>(c)) * 1099511628211ull;
				s = Random(seed, 90.0, 90.0);
			}
			s.name = name;
			s.seconds = 90.0;
			s.signalHz = rate;
			s.pictureHz = rate;
			s.displayHz = 60.0;
			s.sw.lowLatency = lowLatency;
			s.sw.renderAhead = get("render_ahead", "off") == "on";
			s.sw.fillGaps = get("interpolation_fill_gaps", "on") == "on";
			s.sw.lookaheadAuto = get("optical_flow", "on") != "off";
			s.sw.queueFixes = true;   // queue_timing_fixes default on (off is a legacy comparison only)
			s.sw.latchFixes = true;
			RunOptions options;
			options.present.normalTarget = static_cast<size_t>(frames) + 1;
			const Result r = Run(s, options);
			std::string reasons;
			for (const std::string& sig : r.Signatures())
				reasons += sig + " ";
			if (!reasons.empty()) return "queue invariants: " + reasons;

			const double budget = DelayBudget::BudgetForFrames(frames, DelayBudget::StandardRates());
			const DelayBudget::Plan plan = DelayBudget::Compute(DelayBudget::InputsFor(budget, rate));
			if (plan.queueFrames < frames || std::abs(DelayBudget::TotalMs(plan) - budget) > 1e-6)
				return "delay plan: " + std::to_string(plan.queueFrames) + " frames, total " +
					std::to_string(DelayBudget::TotalMs(plan));
			return {};
		}
	}

	TEST_CLASS(CombinationRunner)
	{
	public:
		TEST_METHOD(RunCombinationFile)
		{
			std::vector<std::string> lines;
			const std::string file = Env("VP_COMBO_FILE");
			if (!file.empty())
			{
				std::ifstream in(file);
				Assert::IsTrue(static_cast<bool>(in), L"VP_COMBO_FILE cannot be read");
				std::string line;
				while (std::getline(in, line))
				{
					line = Vpv::Trim(line);
					if (!line.empty() && line[0] != '#') lines.push_back(line);
				}
			}
			else
			{
				lines = {
					"name=builtin-1;rate=23.976;queue_frames=4;low_latency=off;optical_flow=on;motion_ahead_frames=4;dejudder_est_qpel=on;dejudder_est_split=on;deband_vp=on;source_resolution=auto;adaptive_downscale=on;adaptive_w_base=0.2;temporal_dither=auto;render_ahead=on",
					"name=builtin-2;rate=25;queue_frames=2;low_latency=off;optical_flow=on;motion_ahead_frames=4;dejudder_est_qpel=on;deband_vp=on;interpolation_fill_gaps=on;dejudder_estimate_ahead=on",
					"name=builtin-3;rate=60;queue_frames=3;low_latency=on;optical_flow=off;dejudder_est_qpel=on;deband_vp=off;source_resolution=native;adaptive_downscale=off;temporal_dither=libplacebo" };
			}
			Assert::IsFalse(lines.empty(), L"combination list must not be empty");
			const std::string logPath = Env("VP_COMBO_LOG");
			int failed = 0;
			std::string first;
			for (const std::string& line : lines)
			{
				const std::string reason = RunCombination(ParseLine(line));
				if (reason.empty()) continue;
				++failed;
				if (first.empty()) first = line + " # " + reason;
				if (!logPath.empty()) std::ofstream(logPath, std::ios::app) << line << " # " << reason << "\n";
			}
			const std::string summary = std::to_string(lines.size()) + " combinations, " + std::to_string(failed) + " failed";
			Logger::WriteMessage(summary.c_str());
			const std::string message = summary + ": " + first;
			Assert::AreEqual(0, failed, std::wstring(message.begin(), message.end()).c_str());
		}

		// P6 N3 controls for ConfigAccepted, each through the product split and Bill's reader:
		//   positive twin: Bill's own canonical non-migrated [vprenderer] key (tone_mapping: spline)
		//     stays in the host file with its value, beside individual VP-V keys (including T-B1 keys);
		//   negative: quality: zzz_invalid and tone_mapping: zzz_invalid are rejected by Bill's
		//     RendererProfileConfig::Read (the old form, ValidateVpvConfig on the unsplit text, accepted them).
		TEST_METHOD(ConfigCheckRunsBillsReaderOnTheHostFile)
		{
			std::map<std::string, std::string> keys = ProfileKeys(ParseLine(
				"optical_flow=on;motion_ahead_frames=4;dejudder_est_split=on;deband_vp=on;latency_mode=standard;grain_separation=off;output_depth=auto"));
			Assert::AreEqual<size_t>(7, keys.size(), L"individual VP-V settings imply all 7 profile keys");
			keys["tone_mapping"] = "spline";
			std::string error;
			std::map<std::string, std::string> hostKeys;
			const bool accepted = ConfigAccepted(keys, error, &hostKeys);
			Assert::IsTrue(accepted, std::wstring(error.begin(), error.end()).c_str());
			Assert::IsTrue(hostKeys.count("tone_mapping") == 1 && hostKeys.at("tone_mapping") == "spline",
				L"Bill's tone_mapping key stays in Bill's VideoProcessor.cfg with its value");
			Assert::AreEqual<size_t>(1, hostKeys.size(), L"all VP-V keys move to vpv.cfg");

			for (const std::pair<std::string, std::string>& bad : std::vector<std::pair<std::string, std::string>>{
				{ "quality", "zzz_invalid" }, { "tone_mapping", "zzz_invalid" } })
			{
				std::map<std::string, std::string> billBad = { bad };
				std::string badError;
				Assert::IsFalse(ConfigAccepted(billBad, badError), L"a value Bill rejects must fail the combination");
				Assert::IsTrue(badError.find("RendererProfileConfig::Read") != std::string::npos,
					std::wstring(badError.begin(), badError.end()).c_str());
			}
		}
	};
}
