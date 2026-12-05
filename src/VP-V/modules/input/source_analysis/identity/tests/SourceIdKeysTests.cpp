/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
// FP2 sid-keys (D:\codex\vp-handover\p3-audit\features\fp2-spec.md, Tests 1-13; red, tests only).
// The five Source-ID profile keys (source_id_consensus off|shadow|on, source_id_abr_notice, source_id_safety_rules,
// source_identity_abr_relatch, source_resolution_single_axis), their application to a real Monitor (ApplySourceIdKeys) and the
// host relay of the one-time ABR notice (AbrNoticeRelay, catalog id "abr_quality_drop").
// Decisions: OD:357 (relatch a switch, default off), OD:359-360 (single-axis re-base a switch, default off), OD:630 (safety rules
// default off), 115 SID 46 (consensus default off, ABR notice on the VP-V page; Original forces consensus off); OPERATING-RULES 16.
//
// Why each test fails on 6bd6f7e0e (rule 14) is stated above it. Tests 1-4 and 13 are RUNTIME string checks against code that
// exists at 6bd6f7e0e (VpvRendererSettings::Describe / ReadProfile / PostLoad, ProfileSchemaHooks::Validate, the sidecar
// ownership predicate, OriginalPathway::Overrides, Vpv::TierTable, FallbackCatalog::AllIds). Tests 5-12 need the new module API
// (identity/SourceIdKeys.h, identity/AbrNoticeRelay.h), which does not exist at 6bd6f7e0e: there the failure is the missing API.
// CPU only, no GPU, no files beyond one temporary .cfg per parse case, no renderer DLL.
#include "pch.h"
#include "CppUnitTest.h"

#include "ChainEstimatorFixtures.h"
#include "GeometryFixtures.h"

#include <ConfigFile.h>
#include <DebugLog.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/core/OriginalPathway.h>
#include <VP-V/host/ProfileSchemaHooks.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/config/config_pages/VpvTierTable.generated.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/modules/input/source_analysis/identity/AbrNoticePolicy.h>
#include <VP-V/modules/input/source_analysis/identity/AbrNoticeRelay.h>
#include <VP-V/modules/input/source_analysis/identity/SourceIdKeys.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainEstimator.h>
#include <VP-V/tests/support/UniqueTempPath.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace SidKeysFx
	{
		typedef SourceResolutionMonitor::Monitor Mon;
		typedef Mon::SourceIdMode Mode;
		namespace C = SourceIdentity::Chain;

		inline std::wstring W(const std::string& s) { return std::wstring(s.begin(), s.end()); }

		// The five keys, their defaults (spec table: every one off except the notice, which shows only while consensus is On),
		// the values each accepts, and one non-default value (the round-trip / mapping probe).
		struct KeySpec
		{
			const char* key;
			const char* def;
			std::vector<const char*> values;
			const char* other;
		};
		inline const std::vector<KeySpec>& Keys()
		{
			static const std::vector<KeySpec> keys = {
				{ "source_id_consensus", "off", { "off", "shadow", "on" }, "shadow" },
				{ "source_id_abr_notice", "on", { "on", "off" }, "off" },
				{ "source_id_safety_rules", "off", { "on", "off" }, "on" },
				{ "source_identity_abr_relatch", "off", { "on", "off" }, "on" },
				{ "source_resolution_single_axis", "off", { "on", "off" }, "on" },
			};
			return keys;
		}

		// The value of `key=` in a Describe dump, or "(missing)" (the same reading as SettingsTestSupport::DescribeValue).
		inline std::string DescribeValue(const std::string& dump, const std::string& key)
		{
			const std::string padded = "\n" + dump;
			const std::string needle = "\n" + key + "=";
			const size_t at = padded.find(needle);
			if (at == std::string::npos) return "(missing)";
			const size_t start = at + needle.size();
			return padded.substr(start, padded.find('\n', start) - start);
		}

		// The settings module's own dump of the fields (the body of the renderer's Describe test export).
		inline std::string Describe(const VpvRenderer::Fields& f)
		{
			const Dejudder::Settings matcher{};
			return VpvRendererSettings::Describe(f, "", matcher, "Default");
		}

		// The settings module reading one profile body under [vprenderer.Default] (as the host does for the applied rule), then
		// PostLoad with the Original pathway as given (the [vpv] key pipeline_original_pathway, set on the fields as the
		// global read does).
		inline VpvRenderer::Fields Load(const std::string& body, bool original)
		{
			const std::string path = VpvTestSupport::UniqueTempPath("vp-fp2-sidkeys", ".cfg");
			{
				std::ofstream out(path, std::ios::binary | std::ios::trunc);
				out << "[general]\npersist_profile_selection: false\n[vprenderer.Default]\nquality: high\n" << body;
			}
			ConfigFile config;
			const bool loaded = config.Load(path, ConfigFile::ReadPolicy::Fresh);
			DeleteFileA(path.c_str());
			Assert::IsTrue(loaded, L"fixture: the temporary configuration loads");
			VpvRenderer::Fields fields;
			VpvRendererSettings::ReadProfile(config, "vprenderer.Default", "Default", false, fields);
			fields.pipelineOriginalPathway = original;
			(void)VpvRendererSettings::PostLoad(fields, false, nullptr);
			return fields;
		}

		// DebugLog's external sink (synchronous): the lines the parser logs.
		std::mutex g_logMutex;
		std::vector<std::string> g_log;
		void __cdecl CollectLog(const char* line)
		{
			std::lock_guard<std::mutex> lock(g_logMutex);
			g_log.push_back(line ? line : "");
		}
		struct LogCapture
		{
			LogCapture()
			{
				Take();
				DebugLog::SetExternalSink(CollectLog);
			}
			~LogCapture() { DebugLog::SetExternalSink(nullptr); }
			static std::vector<std::string> Take()
			{
				std::lock_guard<std::mutex> lock(g_logMutex);
				std::vector<std::string> out;
				out.swap(g_log);
				return out;
			}
		};

		// Sets (or clears, value == nullptr) a process environment variable and restores the previous state on destruction.
		// _putenv_s updates both the CRT copy (_dupenv_s) and the Win32 block (GetEnvironmentVariableA).
		struct ScopedEnv
		{
			std::string name, previous;
			bool had = false;
			ScopedEnv(const char* n, const char* value) : name(n)
			{
				char* old = nullptr;
				size_t length = 0;
				had = _dupenv_s(&old, &length, n) == 0 && old != nullptr;
				if (had) previous = old;
				std::free(old);
				_putenv_s(n, value ? value : "");
			}
			~ScopedEnv() { _putenv_s(name.c_str(), had ? previous.c_str() : ""); }
		};

		// A real Monitor whose chain estimator runs synchronously on a manual clock (the ChainUnitTests injection seam), so a
		// chain RESTART is observable: a clean start stamps the clock (runStartMs), and with no evaluation (no lines are delivered
		// here) StatusInput().wallMsSinceLastEvaluation = now - that stamp. Members: the clock outlives the monitor's estimator.
		struct Rig
		{
			Tests::ChainFx::ManualClock clk;
			Mon m;
			C::ChainEstimator* est = nullptr;
			Rig()
			{
				std::unique_ptr<C::ChainEstimator> owner(new C::ChainEstimator(C::EstimatorSettings(), clk.Fn()));
				est = owner.get();
				est->SetSynchronous(true);
				m.SetChainEstimatorForTest(std::move(owner));
				Assert::IsTrue(&m.ChainEstimatorRef() == est, L"fixture: the monitor owns the injected estimator (env VP_SOURCE_ID_CONSENSUS unset)");
			}
			double SinceStart() const { return est->StatusInput().wallMsSinceLastEvaluation; }
		};

		// The ABR re-latch request held by an estimator, read through its own setter: SetLatchAbrStepTrigger(true) restarts a
		// RUNNING estimator only when the request was false (ChainEstimator State::SetAbr returns early on an equal value).
		// Probe at `atMs`, read at `readMs`: no restart = the run started before `atMs`; a restart = readMs - atMs.
		inline bool AbrRequestHeld(Rig& r, double atMs, double readMs)
		{
			r.clk.Set(atMs);
			r.est->SetLatchAbrStepTrigger(true);
			r.clk.Set(readMs);
			const double since = r.SinceStart();
			Assert::IsTrue(since >= 0.0, L"fixture: the probe needs a running estimator");
			return since > readMs - atMs;
		}

		// ---- the real-monitor frame script (SourceIdChainGateTests.cpp, namespace SidGate; copied: that file's helpers are local) ----
		constexpr int T = 128, kTiles = 8;
		inline int64_t Us(double sec) { return static_cast<int64_t>(sec * 1e6); }

		inline void Analyse(Mon& m, double seconds, uint64_t seq)
		{
			std::vector<float> data(static_cast<size_t>(T) * T * kTiles);
			uint32_t x = 12345u + static_cast<uint32_t>(seq);
			for (size_t i = 0; i < data.size(); ++i)
			{
				x = x * 1664525u + 1013904223u;
				data[i] = static_cast<float>(0.3 + 0.4 * (static_cast<double>(x >> 8) / 16777216.0));
			}
			const std::vector<float> none;
			m.AnalyseTilesForTest(data, kTiles, seconds, 3840, 2160, none, none, kTiles, T, 64.0 / 1023.0, seq);
		}

		inline SourceResolutionMonitor::Snapshot CleanSnapshot(unsigned long long frames, bool blank)
		{
			SourceResolutionMonitor::Snapshot s;
			s.reading = true;
			s.nativeWidth = 3840;
			s.nativeHeight = 2160;
			s.frames = frames;
			s.frameBlank = blank;
			return s;
		}

		// A chain record applied 1920 -> 3840 and 1080 -> 2160 (what only the consensus On path engages on).
		inline GeoFx::G::Record Upscaled(uint64_t evalSeq, double timeSec)
		{
			using namespace GeoFx;
			return MakeRecord(evalSeq, Us(timeSec), AppliedAxis(1920, 3840, 5), AppliedAxis(1080, 2160, 5));
		}

		// What one run of the script leaves: the snapshot after the frames, and the factors / texts / transition of the two asks.
		struct Run
		{
			SourceResolutionMonitor::Snapshot snap;
			double fx1 = 1.0, fy1 = 1.0, fx2 = 1.0, fy2 = 1.0;
			std::string why1, why2;
			double weight = 1.0, duration = 0.0;
		};

		// 13 analysed frames at 0.5 s with a chain record per second, then the factors twice (the second at a black moment).
		inline Run Script(Mon& m, GeoFx::G::HeldState& geo)
		{
			Run r;
			uint64_t seq = 2;
			for (int i = 0; i < 13; ++i)
			{
				const double t = 10.0 + 0.5 * i;
				if (i % 2 == 0)
					geo.Publish(Upscaled(seq, t - 0.1));
				Analyse(m, t, seq);
				++seq;
			}
			r.snap = m.Read();
			m.InjectResultForTest(CleanSnapshot(1, false), seq - 1);
			m.AutoFactors(3840, 2160, 0.8, r.why1, r.fx1, r.fy1, 16.1, seq);
			m.InjectResultForTest(CleanSnapshot(2, true), seq);
			m.AutoFactors(3840, 2160, 0.8, r.why2, r.fx2, r.fy2, 16.6, seq + 1);
			const Mon::Transition tr = m.AutoTransition(16.6);
			r.weight = tr.weight;
			r.duration = tr.duration;
			return r;
		}

		// Field-by-field identity of two runs (snapshot readings the trackers and the consensus feed, factors, texts, transition).
		inline std::string Differences(const Run& a, const Run& b)
		{
			std::string d;
			const SourceResolutionMonitor::Snapshot& x = a.snap;
			const SourceResolutionMonitor::Snapshot& y = b.snap;
			if (x.reading != y.reading || x.frames != y.frames || x.cuts != y.cuts) d += " reading/frames/cuts";
			if (x.declaredRatio != y.declaredRatio || x.confidence != y.confidence || x.liveRatio != y.liveRatio) d += " declared";
			if (x.axisRatioX != y.axisRatioX || x.axisRatioY != y.axisRatioY || x.axisConfidence != y.axisConfidence) d += " axis";
			if (x.bitrateQuality != y.bitrateQuality || x.frameQuality != y.frameQuality) d += " quality";
			if (x.frameBlank != y.frameBlank || x.discontinuities != y.discontinuities) d += " blank/discontinuities";
			if (x.chainNote != y.chainNote || x.conventionNote != y.conventionNote) d += " notes";
			if (a.fx1 != b.fx1 || a.fy1 != b.fy1 || a.fx2 != b.fx2 || a.fy2 != b.fy2) d += " factors";
			if (a.why1 != b.why1 || a.why2 != b.why2) d += " why";
			if (a.weight != b.weight || a.duration != b.duration) d += " transition";
			return d;
		}
	}

	TEST_CLASS(SourceIdKeysTests)
	{
	public:
		// Test 1. Fails on 6bd6f7e0e: Describe has no line for any of the five keys ("(missing)"), and the tier table has no
		// default for them. Defaults derived from the spec table (OD:357/359/630, 115 SID 46; rule 16 "unaccepted features default
		// OFF"). NC: a non-default value read through the same loader shows up in the same dump (the dump is not a constant).
		TEST_METHOD(SidKeysDefaultsOff)
		{
			using namespace SidKeysFx;
			const std::string dump = Describe(Load("", false));
			for (const KeySpec& k : Keys())
			{
				Assert::AreEqual(std::string(k.def), DescribeValue(dump, k.key), W(std::string("default of ") + k.key).c_str());
				const std::string changed = Describe(Load(std::string(k.key) + ": " + k.other + "\n", false));
				Assert::AreEqual(std::string(k.other), DescribeValue(changed, k.key), W(std::string("NC: read back ") + k.key).c_str());
			}
			// No tier may switch any of them on: the tier table's built-in defaults equal the spec defaults, and no preset sets one
			// of the keys to anything but its default.
			const Vpv::Table& table = Vpv::TierTable();
			for (const KeySpec& k : Keys())
			{
				int listed = 0;
				for (const Vpv::KeyValue& kv : table.defaults)
				{
					if (std::strcmp(kv.key, k.key) != 0) continue;
					++listed;
					Assert::AreEqual(std::string(k.def), std::string(kv.value), W(std::string("tier default of ") + k.key).c_str());
				}
				Assert::AreEqual(1, listed, W(std::string("one tier-table default for ") + k.key).c_str());
				for (const Vpv::Unit& unit : table.units)
					for (const Vpv::Preset& preset : unit.presets)
						for (const Vpv::KeyValue& kv : preset.set)
							if (std::strcmp(kv.key, k.key) == 0)
								Assert::AreEqual(std::string(k.def), std::string(kv.value), W(std::string("a tier sets ") + k.key).c_str());
			}
		}

		// Test 2. Fails on 6bd6f7e0e: ProfileSchemaHooks::Validate answers NotMine for the five keys (unknown key), and the
		// sidecar does not own them (they would stay in Bill's VideoProcessor.cfg). NC: "zzz_invalid" is Invalid (not NotMine),
		// a value of another key's domain is Invalid, and a non-key is NotMine (the probe tells unknown from valid).
		TEST_METHOD(SidKeysSchemaValidates)
		{
			using namespace SidKeysFx;
			using Verdict = RendererProfileConfig::ProfileSchemaHooks::Verdict;
			for (const KeySpec& k : Keys())
			{
				for (const char* v : k.values)
				{
					const Verdict verdict = RendererProfileConfig::ProfileSchemaHooks::Validate("input", k.key, v);
					Assert::IsTrue(verdict == Verdict::Valid, W(std::string(k.key) + "=" + v + " is valid in the input group").c_str());
					Assert::IsTrue(Vpv::SidecarConfig::IsVpvOwnedKey("vprenderer.default", k.key, v),
						W(std::string(k.key) + " routes to vpv.cfg (Stage C)").c_str());
				}
				const Verdict bad = RendererProfileConfig::ProfileSchemaHooks::Validate("input", k.key, "zzz_invalid");
				Assert::IsTrue(bad == Verdict::Invalid, W(std::string(k.key) + "=zzz_invalid is rejected").c_str());
			}
			const Verdict foreign = RendererProfileConfig::ProfileSchemaHooks::Validate("input", "source_id_safety_rules", "shadow");
			Assert::IsTrue(foreign == Verdict::Invalid, L"NC: shadow is only a source_id_consensus value");
			const Verdict none = RendererProfileConfig::ProfileSchemaHooks::Validate("input", "source_id_zzz_not_a_key", "on");
			Assert::IsTrue(none == Verdict::NotMine, L"NC: an unknown key is NotMine, so Valid above is a real answer");
		}

		// Test 3. Fails on 6bd6f7e0e: the parser has no branch for the keys - no "invalid <key>" log line and no dump line.
		// An invalid value logs (rule 16: never silent) and keeps the default; NC: a valid non-default value on the same path is read.
		TEST_METHOD(SidKeysParseInvalidKeepsDefault)
		{
			using namespace SidKeysFx;
			for (const KeySpec& k : Keys())
			{
				std::vector<std::string> lines;
				std::string dump;
				{
					LogCapture capture;
					dump = Describe(Load(std::string(k.key) + ": zzz_invalid\n", false));
					lines = LogCapture::Take();
				}
				Assert::AreEqual(std::string(k.def), DescribeValue(dump, k.key), W(std::string("invalid keeps the default: ") + k.key).c_str());
				const std::string needle = std::string("invalid ") + k.key;
				const auto logged = std::find_if(lines.begin(), lines.end(), [&](const std::string& l) {
					return l.find(needle) != std::string::npos && l.find("zzz_invalid") != std::string::npos;
				});
				Assert::IsTrue(logged != lines.end(), W(std::string("the invalid value is logged: ") + k.key).c_str());
				const std::string valid = Describe(Load(std::string(k.key) + ": " + k.other + "\n", false));
				Assert::AreEqual(std::string(k.other), DescribeValue(valid, k.key), W(std::string("NC: a valid value is read: ") + k.key).c_str());
			}
		}

		// Test 4. Fails on 6bd6f7e0e: OriginalPathway::Overrides() has no entry for the five keys (table lookup) and Describe has
		// no line. The Original table forces all five off in slot input.source_analysis, and PostLoad applies it; NC: the same
		// configuration without the Original pathway keeps the configured (on / shadow) values.
		TEST_METHOD(SidKeysOriginalForcesOff)
		{
			using namespace SidKeysFx;
			std::string body;
			for (const KeySpec& k : Keys())
			{
				const OriginalPathway::Override* found = nullptr;
				for (const OriginalPathway::Override& o : OriginalPathway::Overrides())
					if (o.key != nullptr && std::strcmp(o.key, k.key) == 0) found = &o;   // a value-initialised spare row has no key
				Assert::IsNotNull(found, W(std::string("Original table entry for ") + k.key).c_str());
				Assert::AreEqual(std::string("off"), std::string(found->value), W(std::string("Original value of ") + k.key).c_str());
				Assert::AreEqual(std::string("input.source_analysis"), std::string(found->slot), W(std::string("slot of ") + k.key).c_str());
				body += std::string(k.key) + ": on\n";   // "on" is a value of every one of the five keys
			}
			const std::string vpv = Describe(Load(body, false));
			const std::string original = Describe(Load(body, true));
			for (const KeySpec& k : Keys())
			{
				Assert::AreEqual(std::string("on"), DescribeValue(vpv, k.key), W(std::string("NC: VP-V pathway keeps ") + k.key).c_str());
				Assert::AreEqual(std::string("off"), DescribeValue(original, k.key), W(std::string("Original forces off: ") + k.key).c_str());
			}
		}

		// Test 5 (THE off proof). Fails on 6bd6f7e0e: ApplySourceIdKeys / SourceIdKeys do not exist. A fresh Monitor and a
		// Monitor after ApplySourceIdKeys(defaults) hold the same source-identity state (mode requested and effective, Original,
		// chain switch and estimator, single-axis, safety rules, ABR re-latch request read through the estimator's own setter) and
		// give byte-identical snapshots, factors, decision texts and transition on the same synthetic frames (the real-monitor
		// script of SourceIdChainGateTests "ShadowIsByteIdenticalToOffAndOnEngagesOnTheSameScript"). NC: the same script engages
		// under On, so equality is not vacuous; the ABR probe sees a request that was set.
		TEST_METHOD(SidKeysOffChangesNothing)
		{
			using namespace SidKeysFx;
			const SourceIdentity::SourceIdKeys defaults;
			Assert::IsTrue(defaults.mode == Mode::Off && defaults.notice && !defaults.safetyRules, L"SourceIdKeys defaults (spec table)");
			Assert::IsTrue(!defaults.abrRelatch && !defaults.singleAxis && !defaults.originalPathway, L"SourceIdKeys defaults (spec table)");
			Rig fresh, applied;
			fresh.clk.Set(1000.0);
			applied.clk.Set(1000.0);
			SourceIdentity::ApplySourceIdKeys(applied.m, defaults);
			const Mon& a = fresh.m;
			const Mon& b = applied.m;
			Assert::IsTrue(a.GetSourceIdMode() == b.GetSourceIdMode() && b.GetSourceIdMode() == Mode::Off, L"effective mode");
			Assert::IsTrue(a.RequestedSourceIdMode() == b.RequestedSourceIdMode(), L"requested mode");
			Assert::AreEqual(a.OriginalPathway(), b.OriginalPathway(), L"Original flag");
			Assert::AreEqual(a.ChainEnabled(), b.ChainEnabled(), L"chain switch");
			Assert::AreEqual(a.SingleAxisRebase(), b.SingleAxisRebase(), L"single-axis re-base");
			Assert::AreEqual(a.RebaseConventionOnly(), b.RebaseConventionOnly(), L"convention-only re-base");
			Assert::AreEqual(fresh.est->SafetyRules(), applied.est->SafetyRules(), L"safety rules");
			Assert::AreEqual(fresh.est->Running(), applied.est->Running(), L"estimator running");
			Assert::AreEqual(a.SourceIdStatusLine(11.0), b.SourceIdStatusLine(11.0), L"status line");

			// The same synthetic frames through both (geometry source wired after the keys, as the host's later wiring).
			GeoFx::G::HeldState geoA, geoB, geoC;
			fresh.m.SetGeometrySource(&geoA);
			applied.m.SetGeometrySource(&geoB);
			const Run ra = Script(fresh.m, geoA);
			const Run rb = Script(applied.m, geoB);
			const std::string diff = Differences(ra, rb);
			Assert::IsTrue(diff.empty(), W("ApplySourceIdKeys(defaults) changed:" + diff).c_str());
			Assert::AreEqual(1.0, rb.fx2, 1e-9, L"off: no re-base");
			Mon on;
			on.SetGeometrySource(&geoC);
			on.SetSourceIdMode(Mode::On);
			const Run rc = Script(on, geoC);
			Assert::AreEqual(0.5, rc.fx2, 1e-9, L"NC: the same script engages under On (the equality above is not vacuous)");

			// The ABR re-latch request (no getter on the estimator): both estimators are started directly (shadow) at 2000 ms, then
			// probed. Equal answers = the same request. Bars: the manual clock (start 2000, probe 3000, read 6000).
			fresh.clk.Set(2000.0);
			applied.clk.Set(2000.0);
			fresh.est->SetMode(C::EstimatorMode::Shadow);
			applied.est->SetMode(C::EstimatorMode::Shadow);
			const bool abrFresh = AbrRequestHeld(fresh, 3000.0, 6000.0);
			const bool abrApplied = AbrRequestHeld(applied, 3000.0, 6000.0);
			Assert::IsFalse(abrFresh, L"fixture: a fresh estimator holds no ABR re-latch request");
			Assert::AreEqual(abrFresh, abrApplied, L"ApplySourceIdKeys(defaults) left the ABR re-latch request unchanged");
			Assert::IsTrue(AbrRequestHeld(applied, 7000.0, 9000.0), L"NC: the probe sees a request once it was set (at 3000 ms)");
		}

		// Test 6. Fails on 6bd6f7e0e: no ApplySourceIdKeys. One key at a time reaches the monitor / its estimator; NC: every
		// other key stays at its default (the state of a fresh monitor).
		TEST_METHOD(SidKeysApplyMapsEachKey)
		{
			using namespace SidKeysFx;
			{
				Rig r;
				r.clk.Set(1000.0);
				SourceIdentity::SourceIdKeys k;
				k.mode = Mode::Shadow;
				SourceIdentity::ApplySourceIdKeys(r.m, k);
				Assert::IsTrue(r.m.GetSourceIdMode() == Mode::Shadow, L"shadow reaches the monitor");
				Assert::IsTrue(r.m.ChainEnabled() && r.est->Running() && r.est->Mode() == C::EstimatorMode::Shadow, L"shadow runs the chain");
				Assert::IsTrue(!r.m.SingleAxisRebase() && !r.est->SafetyRules() && r.m.SourceIdNoticeEnabled(), L"NC: others default");
				Assert::IsFalse(AbrRequestHeld(r, 2000.0, 5000.0), L"NC: no ABR re-latch request with the key off");
			}
			{
				Rig r;
				r.clk.Set(1000.0);
				SourceIdentity::SourceIdKeys k;
				k.mode = Mode::On;
				SourceIdentity::ApplySourceIdKeys(r.m, k);
				Assert::IsTrue(r.m.GetSourceIdMode() == Mode::On && r.m.SourceIdConsensus(), L"on reaches the monitor");
				Assert::IsTrue(r.m.ChainEnabled() && r.est->Mode() == C::EstimatorMode::On, L"on runs the chain");
				Assert::IsTrue(!r.m.SingleAxisRebase() && !r.est->SafetyRules() && r.m.SourceIdNoticeEnabled(), L"NC: others default");
			}
			{
				Rig r;
				SourceIdentity::SourceIdKeys k;
				k.safetyRules = true;
				SourceIdentity::ApplySourceIdKeys(r.m, k);
				Assert::IsTrue(r.est->SafetyRules(), L"safety rules reach the estimator");
				Assert::IsTrue(r.m.GetSourceIdMode() == Mode::Off && !r.m.ChainEnabled(), L"NC: consensus stays off");
				Assert::IsFalse(r.m.SingleAxisRebase(), L"NC: single-axis stays off");
			}
			{
				Rig r;
				SourceIdentity::SourceIdKeys k;
				k.singleAxis = true;
				SourceIdentity::ApplySourceIdKeys(r.m, k);
				Assert::IsTrue(r.m.SingleAxisRebase(), L"single-axis reaches the monitor");
				Assert::IsTrue(r.m.GetSourceIdMode() == Mode::Off && !r.est->SafetyRules(), L"NC: others default");
			}
			{
				Rig r;
				SourceIdentity::SourceIdKeys k;
				k.notice = false;
				SourceIdentity::ApplySourceIdKeys(r.m, k);
				Assert::IsFalse(r.m.SourceIdNoticeEnabled(), L"notice off reaches the monitor");
				Assert::IsTrue(r.m.GetSourceIdMode() == Mode::Off && !r.m.SingleAxisRebase(), L"NC: others default");
			}
			{
				// The relatch key, read through the estimator: shadow keeps it running so the probe can see a restart.
				Rig with, without;
				with.clk.Set(1000.0);
				without.clk.Set(1000.0);
				SourceIdentity::SourceIdKeys k;
				k.mode = Mode::Shadow;
				SourceIdentity::ApplySourceIdKeys(without.m, k);
				k.abrRelatch = true;
				SourceIdentity::ApplySourceIdKeys(with.m, k);
				Assert::IsTrue(AbrRequestHeld(with, 2000.0, 5000.0), L"the ABR re-latch request reached the estimator");
				Assert::IsFalse(AbrRequestHeld(without, 2000.0, 5000.0), L"NC: without the key the estimator holds no request");
				Assert::IsFalse(with.est->SafetyRules() || with.m.SingleAxisRebase(), L"NC: others default");
			}
		}

		// Test 7. Fails on 6bd6f7e0e: no ApplySourceIdKeys. A second identical apply applies nothing (returns false), restarts
		// no chain (the manual-clock run stamp stays) and resets no evidence (the published P14 record survives). NC: a changed
		// key restarts the chain on the same probe; cycling the mode through Off drops the record on the same probe.
		TEST_METHOD(SidKeysApplyIdempotent)
		{
			using namespace SidKeysFx;
			SourceIdentity::SourceIdKeys k;
			k.mode = Mode::Shadow;
			k.safetyRules = true;
			k.abrRelatch = true;
			k.singleAxis = true;
			{
				Rig r;
				r.clk.Set(1000.0);
				Assert::IsTrue(SourceIdentity::ApplySourceIdKeys(r.m, k), L"a new key set applies");
				r.clk.Set(2000.0);
				Assert::IsFalse(SourceIdentity::ApplySourceIdKeys(r.m, k), L"the same key set applies nothing");
				r.clk.Set(5000.0);
				Assert::AreEqual(4000.0, r.SinceStart(), 1e-9, L"no chain restart: the run still dates from 1000 ms");
				SourceIdentity::SourceIdKeys changed = k;
				changed.safetyRules = false;
				r.clk.Set(6000.0);
				Assert::IsTrue(SourceIdentity::ApplySourceIdKeys(r.m, changed), L"NC: a changed key set applies");
				r.clk.Set(9000.0);
				Assert::AreEqual(3000.0, r.SinceStart(), 1e-9, L"NC: a changed rule restarts the chain at 6000 ms (the probe sees it)");
			}
			{
				Mon m;
				SourceIdentity::ApplySourceIdKeys(m, k);
				uint64_t seq = 2;
				for (int i = 0; i < 6; ++i)
					Analyse(m, 10.0 + 0.5 * i, seq++);
				SourceIdentity::Record before, after;
				Assert::IsTrue(m.SourceIdRecord(before), L"fixture: shadow publishes a record per analysed frame");
				Assert::IsFalse(SourceIdentity::ApplySourceIdKeys(m, k), L"the same key set applies nothing");
				Assert::IsTrue(m.SourceIdRecord(after), L"no evidence reset: the record is still held");
				Assert::AreEqual(before.publishSerial, after.publishSerial, L"the same record (no reset, no republish)");
				m.SetSourceIdMode(Mode::Off);
				m.SetSourceIdMode(Mode::Shadow);
				Assert::IsFalse(m.SourceIdRecord(after), L"NC: an Off -> Shadow cycle resets the held record (the probe sees a reset)");
			}
		}

		// Test 8. Fails on 6bd6f7e0e: no ApplySourceIdKeys / SourceIdKeys::originalPathway. Consensus on + Original: effective
		// mode Off, the estimator does not run, the status says Original; leaving Original restores On (requested mode kept).
		TEST_METHOD(SidKeysOriginalWinsOverOn)
		{
			using namespace SidKeysFx;
			Mon m;
			SourceIdentity::SourceIdKeys k;
			k.mode = Mode::On;
			k.originalPathway = true;
			SourceIdentity::ApplySourceIdKeys(m, k);
			Assert::IsTrue(m.OriginalPathway(), L"the Original pathway reached the monitor");
			Assert::IsTrue(m.GetSourceIdMode() == Mode::Off && !m.SourceIdConsensus(), L"Original: effective mode Off");
			Assert::IsTrue(m.RequestedSourceIdMode() == Mode::On, L"the requested mode is kept");
			Assert::IsFalse(m.ChainEstimatorRef().Running(), L"Original: the estimator does not run");
			Assert::AreEqual(std::string("Source identity: off (Original pathway)"), m.SourceIdStatusLine(11.0));
			k.originalPathway = false;
			SourceIdentity::ApplySourceIdKeys(m, k);
			Assert::IsTrue(m.GetSourceIdMode() == Mode::On && m.SourceIdConsensus(), L"leaving Original restores On");
			Assert::IsTrue(m.ChainEnabled() && m.ChainEstimatorRef().Running(), L"the chain runs again");
		}

		// Test 9. Fails on 6bd6f7e0e: no ApplySourceIdKeys / status note. VP_SOURCE_ID_CONSENSUS=shadow (read at construction)
		// beats the key's off; the other keys still apply; the status lines name the override. The variable is restored.
		// NC: the same keys on a monitor built without the variable give Off and no override line.
		TEST_METHOD(SidKeysEnvOverride)
		{
			using namespace SidKeysFx;
			SourceIdentity::SourceIdKeys k;
			k.mode = Mode::Off;
			k.safetyRules = true;
			k.singleAxis = true;
			std::vector<std::string> lines, plainLines;
			const auto envNow = []() {
				char* value = nullptr;
				size_t length = 0;
				std::string text = "(unset)";
				if (_dupenv_s(&value, &length, "VP_SOURCE_ID_CONSENSUS") == 0 && value != nullptr) text = value;
				std::free(value);
				return text;
			};
			const std::string envBefore = envNow();
			Assert::AreEqual(std::string("(unset)"), envBefore, L"fixture: VP_SOURCE_ID_CONSENSUS is unset for the unit tests");
			{
				ScopedEnv env("VP_SOURCE_ID_CONSENSUS", "shadow");
				Mon m;
				Assert::IsTrue(m.GetSourceIdMode() == Mode::Shadow, L"fixture: the monitor read the variable at construction");
				SourceIdentity::ApplySourceIdKeys(m, k);
				Assert::IsTrue(m.GetSourceIdMode() == Mode::Shadow && m.ChainEnabled(), L"the variable wins over the key (off)");
				Assert::IsTrue(m.ChainEstimatorRef().SafetyRules(), L"the safety rules key still applies");
				Assert::IsTrue(m.SingleAxisRebase(), L"the single-axis key still applies");
				SourceIdentity::AppendSourceIdStatus(m, lines);
			}
			Assert::AreEqual(envBefore, envNow(), L"the variable was restored");
			const std::string expected = "Source identity: shadow (VP_SOURCE_ID_CONSENSUS override)";
			Assert::IsTrue(std::count(lines.begin(), lines.end(), expected) == 1, L"the status names the override once");
			Mon plain;
			SourceIdentity::ApplySourceIdKeys(plain, k);
			Assert::IsTrue(plain.GetSourceIdMode() == Mode::Off && !plain.ChainEnabled(), L"NC: without the variable the key decides");
			SourceIdentity::AppendSourceIdStatus(plain, plainLines);
			for (const std::string& l : plainLines)
				Assert::IsTrue(l.find("VP_SOURCE_ID_CONSENSUS") == std::string::npos, L"NC: no override line without the variable");
		}
	};

	TEST_CLASS(AbrNoticeRelayTests)
	{
	public:
		// Test 10. Fails on 6bd6f7e0e: AbrNoticeRelay does not exist. A fired notice with consensus On and the notice key on
		// engages exactly Engaged("abr_quality_drop", "<notice text> (change 1)") - the text is AbrNoticePolicy's own (AbrNoticeText);
		// FP2 DELTA 1 (D1b): the reason carries the change number of the title, so each change is a new reason.
		TEST_METHOD(AbrRelayEngagesOnFired)
		{
			SourceIdentity::NoticeContext context;
			context.fromHeight = 2160;
			context.toHeight = 1080;
			const std::string text = SourceIdentity::AbrNoticeText(context);
			SourceIdentity::AbrNoticeRelay relay;
			FallbackCatalog::Decision out;
			Assert::IsTrue(relay.Step(true, text, true, true, false, out), L"a fired notice is a new decision");
			Assert::AreEqual(std::string(SourceIdentity::AbrNoticeId()), out.id);
			Assert::AreEqual(std::string("abr_quality_drop"), out.id, L"the README contract id (identity/README.md)");
			Assert::IsTrue(out.engaged, L"engaged");
			Assert::AreEqual(text + " (change 1)", out.reason, L"the notice text, then the change number (DELTA 1, D1b)");
		}

		// Test 11 (NC). Fails on 6bd6f7e0e: no AbrNoticeRelay. Consensus not On (Shadow, Off, the Original pathway) or the notice
		// key off: nothing engages even when fired; the positive control with both on engages on the same input.
		TEST_METHOD(AbrRelayShadowSilent)
		{
			const std::string text = SourceIdentity::AbrNoticeText(SourceIdentity::NoticeContext());
			{
				SourceIdentity::AbrNoticeRelay relay;
				FallbackCatalog::Decision out;
				Assert::IsFalse(relay.Step(true, text, false, true, false, out), L"consensus not On: silent");
				Assert::IsFalse(out.engaged, L"consensus not On: nothing engaged");
			}
			{
				SourceIdentity::AbrNoticeRelay relay;
				FallbackCatalog::Decision out;
				Assert::IsFalse(relay.Step(true, text, true, false, false, out), L"notice key off: silent");
				Assert::IsFalse(out.engaged, L"notice key off: nothing engaged");
			}
			{
				SourceIdentity::AbrNoticeRelay relay;
				FallbackCatalog::Decision out;
				Assert::IsTrue(relay.Step(true, text, true, true, false, out) && out.engaged, L"positive control: both on engages");
			}
		}

		// Test 12. Fails on 6bd6f7e0e: no AbrNoticeRelay. Once engaged: a new title, consensus leaving On, the notice key off, or
		// the Original reset releases it exactly once; repeating a step without a fired notice returns false. FP2 DELTA 1 (D1b): a
		// further fired notice is a further change ("(change 2)", returns true), and the count starts again at 1 after a release.
		TEST_METHOD(AbrRelayReleasesOnNewTitle)
		{
			const std::string text = SourceIdentity::AbrNoticeText(SourceIdentity::NoticeContext());
			const std::string id = SourceIdentity::AbrNoticeId();
			enum class Cause { NewTitle, ConsensusOff, NoticeOff, Original };
			for (Cause cause : { Cause::NewTitle, Cause::ConsensusOff, Cause::NoticeOff, Cause::Original })
			{
				SourceIdentity::AbrNoticeRelay relay;
				FallbackCatalog::Decision out;
				Assert::IsTrue(relay.Step(true, text, true, true, false, out) && out.engaged, L"fixture: engaged");
				Assert::IsFalse(relay.Step(false, std::string(), true, true, false, out), L"nothing changed: false");
				Assert::IsTrue(relay.Step(true, text, true, true, false, out), L"DELTA 1: a further fired notice is a further change");
				Assert::AreEqual(text + " (change 2)", out.reason, L"DELTA 1: the second change of the title");
				FallbackCatalog::Decision released;
				bool changed = false;
				const bool consensus = cause != Cause::ConsensusOff;
				const bool notice = cause != Cause::NoticeOff;
				if (cause == Cause::Original)
					changed = relay.Release(released);
				else
					changed = relay.Step(false, std::string(), consensus, notice, cause == Cause::NewTitle, released);
				Assert::IsTrue(changed, L"the release is a new decision");
				Assert::AreEqual(id, released.id);
				Assert::IsFalse(released.engaged, L"released");
				FallbackCatalog::Decision again;
				const bool repeated = cause == Cause::Original ? relay.Release(again)
					: relay.Step(false, std::string(), consensus, notice, false, again);
				Assert::IsFalse(repeated, L"released once: the next step without a change returns false");
				FallbackCatalog::Decision next;
				Assert::IsTrue(relay.Step(true, text, true, true, false, next) && next.engaged, L"a notice after the release engages again");
				Assert::AreEqual(text + " (change 1)", next.reason, L"DELTA 1: the change count starts again after a release");
			}
		}

		// FP2 DELTA 1 (D1c). FallbackStatus::Notices::Take(heading, reannounceIds): an id of FallbackCatalog::PerChangeNoticeIds()
		// ("abr_quality_drop" only) is announced again whenever ITS reason text changes, and not when it is unchanged - also not when
		// only another entry's reason changes. NC: an ordinary id is announced once per session whatever its reason does, and the
		// one-argument Take never re-announces. Fails on 4d15e6a34 (compile): neither the two-argument Take nor PerChangeNoticeIds exists
		// there (the GUI announced every id once per session, so the recovery and later dips were never shown).
		TEST_METHOD(NoticesReannounceOnReasonChange)
		{
			const std::string abr = SourceIdentity::AbrNoticeId();
			const std::string ordinary = "zzz_ordinary_fallback";
			const std::vector<std::string>& perChange = FallbackCatalog::PerChangeNoticeIds();
			Assert::AreEqual(size_t(1), perChange.size(), L"exactly one per-change id");
			Assert::AreEqual(abr, perChange[0], L"the per-change id is the ABR notice's");
			FallbackStatus::Registry reg;
			FallbackStatus::Notices notices, plain;
			const auto take = [&]() { return notices.Take(reg.Heading(), perChange); };
			const auto has = [](const std::vector<std::string>& ids, const std::string& id) {
				return std::find(ids.begin(), ids.end(), id) != ids.end();
			};
			const std::string drop = SourceIdentity::AbrNoticeText(SourceIdentity::NoticeContext());
			reg.Engage(abr, drop + " (change 1)");
			reg.Engage(ordinary, "first reason");
			const std::vector<std::string> first = take();
			Assert::IsTrue(first.size() == 2 && has(first, abr) && has(first, ordinary), L"both are announced the first time");
			Assert::AreEqual(size_t(2), plain.Take(reg.Heading()).size(), L"NC fixture: the one-argument Take announces both too");
			Assert::IsTrue(take().empty(), L"nothing changed: nothing announced");
			reg.Engage(abr, drop + " (change 2)");
			const std::vector<std::string> second = take();
			Assert::IsTrue(second.size() == 1 && second[0] == abr, L"a new reason of the per-change id is announced again");
			Assert::IsTrue(plain.Take(reg.Heading()).empty(), L"NC: the one-argument Take never re-announces");
			Assert::IsTrue(take().empty(), L"the same reason is not announced again");
			reg.Engage(ordinary, "second reason");
			Assert::IsTrue(take().empty(), L"NC: an ordinary id is announced once per session; the ABR reason did not change");
			reg.Engage(abr, drop + " (change 3)");
			const std::vector<std::string> third = take();
			Assert::IsTrue(third.size() == 1 && third[0] == abr, L"each further change is announced");
		}

		// FP2 DELTA 1 review T1 (blue F1). The GUI's brief notice for a RECOVERY (FallbackPlainText::FormatHeadingNotice of the
		// abr_quality_drop id, read from the Fallbacks heading the relay engages) says recovered and never claims a lower-quality
		// stream. NC: the notice of a dip still says dropped. The words are taken from AbrNoticeText itself (the drop text carries
		// "lower-quality", the recovery text does not), so no wording is planted; the plain sentence itself is not pinned.
		// Fails on 22f1ffa24 (runtime): the plain sentence of abr_quality_drop is "...switched to a lower-quality stream...", which the
		// recovery notice inherits.
		TEST_METHOD(AbrNoticeRecoveryTextIsNotADrop)
		{
			const std::string id = SourceIdentity::AbrNoticeId();
			SourceIdentity::NoticeContext ctx;
			ctx.fromHeight = 1080;
			ctx.toHeight = 2160;
			const std::string recovery = SourceIdentity::AbrNoticeText(ctx, true);
			SourceIdentity::NoticeContext dropCtx;
			dropCtx.fromHeight = 2160;
			dropCtx.toHeight = 1080;
			const std::string drop = SourceIdentity::AbrNoticeText(dropCtx, false);
			const std::string lower = "lower-quality";
			Assert::IsTrue(drop.find(lower) != std::string::npos, L"fixture: the drop text names the lower-quality stream");
			Assert::IsTrue(recovery.find(lower) == std::string::npos, L"fixture: the recovery text does not");
			Assert::IsTrue(recovery.find("recovered") != std::string::npos, L"fixture: the recovery text says recovered");
			Assert::IsTrue(drop.find("dropped") != std::string::npos, L"fixture: the drop text says dropped");
			SourceIdentity::AbrNoticeRelay relay;
			FallbackStatus::Registry reg;
			FallbackCatalog::Decision out;
			Assert::IsTrue(relay.Step(true, recovery, true, true, false, out), L"fixture: the recovery engages");
			FallbackCatalog::Sync(reg, out);
			const std::string upNotice = FallbackPlainText::FormatHeadingNotice(id, reg.Heading());
			Assert::IsTrue(upNotice.find("recovered") != std::string::npos, L"the recovery notice says recovered");
			Assert::IsTrue(upNotice.find(lower) == std::string::npos, L"the recovery notice does not claim a lower-quality stream");
			Assert::IsTrue(relay.Step(true, drop, true, true, false, out), L"fixture: the dip engages");
			FallbackCatalog::Sync(reg, out);
			const std::string downNotice = FallbackPlainText::FormatHeadingNotice(id, reg.Heading());
			Assert::IsTrue(downNotice.find("dropped") != std::string::npos, L"NC: the dip notice still says dropped");
			Assert::IsTrue(downNotice.find("recovered") == std::string::npos, L"NC: the dip notice reads the current reason");
		}

		// FP2 DELTA 1 review T2 (blue F2). A per-change id that is RELEASED and later engaged again with the SAME reason (a new title
		// starts at "(change 1)" again) is a new change and is announced again. NC: an ordinary id released and re-engaged with the same
		// reason is not (once per session), and an id still engaged with an unchanged reason is not.
		// Fails on 22f1ffa24 (runtime): Take keeps the last announced reason across the release, so the same reason reads as unchanged.
		TEST_METHOD(NoticesReannounceAfterReleaseWithTheSameReason)
		{
			const std::string abr = SourceIdentity::AbrNoticeId();
			const std::string ordinary = "zzz_ordinary_fallback";
			const std::vector<std::string>& perChange = FallbackCatalog::PerChangeNoticeIds();
			const std::string reason = SourceIdentity::AbrNoticeText(SourceIdentity::NoticeContext()) + " (change 1)";
			FallbackStatus::Registry reg;
			FallbackStatus::Notices notices;
			const auto take = [&]() { return notices.Take(reg.Heading(), perChange); };
			reg.Engage(abr, reason);
			reg.Engage(ordinary, "the same reason");
			Assert::AreEqual(size_t(2), take().size(), L"fixture: both announced the first time");
			Assert::IsTrue(take().empty(), L"NC: still engaged, unchanged: nothing announced");
			reg.Release(abr);
			reg.Release(ordinary);
			Assert::IsTrue(take().empty(), L"a release announces nothing");
			reg.Engage(abr, reason);
			reg.Engage(ordinary, "the same reason");
			const std::vector<std::string> again = take();
			Assert::IsTrue(again.size() == 1 && again[0] == abr, L"the per-change id is announced again; NC: the ordinary id is not");
			Assert::IsTrue(take().empty(), L"and only once");
		}

		// FP2 DELTA 1 review (blue F3). The reason of the per-change id is read from ITS entry only: another entry whose reason
		// contains the text "abr_quality_drop (" never changes it. Here only the other entry's reason changes: nothing is announced.
		// Fails on 22f1ffa24 (runtime): Notices::ReasonOf finds the first "abr_quality_drop (" in the heading, which lies inside the
		// other entry's reason, so a change there reads as a new ABR reason.
		TEST_METHOD(NoticesReasonReadIgnoresOtherEntries)
		{
			const std::string abr = SourceIdentity::AbrNoticeId();
			const std::string other = "zzz_other_fallback";
			const std::vector<std::string>& perChange = FallbackCatalog::PerChangeNoticeIds();
			FallbackStatus::Registry reg;
			FallbackStatus::Notices notices;
			const auto take = [&]() { return notices.Take(reg.Heading(), perChange); };
			reg.Engage(other, "mentions " + abr + " (first)");
			reg.Engage(abr, SourceIdentity::AbrNoticeText(SourceIdentity::NoticeContext()) + " (change 1)");
			Assert::AreEqual(size_t(2), take().size(), L"fixture: both announced the first time");
			reg.Engage(other, "mentions " + abr + " (second)");
			Assert::IsTrue(take().empty(), L"only the other entry changed: the ABR reason is unchanged, nothing announced");
			reg.Engage(abr, SourceIdentity::AbrNoticeText(SourceIdentity::NoticeContext()) + " (change 2)");
			const std::vector<std::string> next = take();
			Assert::IsTrue(next.size() == 1 && next[0] == abr, L"NC: a real ABR change behind such an entry is still announced");
		}

		// Test 13. Fails on 6bd6f7e0e (runtime): FallbackCatalog::AllIds() does not list "abr_quality_drop" (no catalog entry).
		// NC: a known entry is listed and a non-id is not (the lookup is real).
		TEST_METHOD(FallbackCatalogHasAbrEntry)
		{
			const std::vector<std::string> ids = FallbackCatalog::AllIds();
			const auto listed = [&](const std::string& id) { return std::find(ids.begin(), ids.end(), id) != ids.end(); };
			Assert::IsTrue(listed(SourceIdentity::AbrNoticeId()), L"the catalog lists abr_quality_drop");
			Assert::IsTrue(listed("source resolution held"), L"NC: a known entry is listed");
			Assert::IsFalse(listed("zzz_not_a_catalog_id"), L"NC: a non-id is not listed");
		}
	};
}
