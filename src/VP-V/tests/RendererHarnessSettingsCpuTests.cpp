// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Pure-CPU renderer settings export tests moved out of RendererCaptureHarnessTests.cpp (CC-10)
// so they run in the default Cpu lane with zero Cpu exemptions and RAII FreeLibrary teardown.
#include "pch.h"
#include "CppUnitTest.h"

#include "SettingsTestSupport.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace
	{
		struct ScopedRendererDll
		{
			HMODULE handle = nullptr;
			explicit ScopedRendererDll(const std::string& path)
				: handle(LoadLibraryExA(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH))
			{
			}
			~ScopedRendererDll()
			{
				if (handle)
					FreeLibrary(handle);
			}
			ScopedRendererDll(const ScopedRendererDll&) = delete;
			ScopedRendererDll& operator=(const ScopedRendererDll&) = delete;
		};

		using SettingsExport = int(__cdecl*)(const char*, char*, int);

		// ConfigFile caches a load by file index, size and file times, so a same-size rewrite of one path inside a
		// file-time tick can return the previous parse: write a PID+sequence-unique isolated split dir via
		// ScopedSplitConfigDir (pure-Bill VideoProcessor.cfg + sibling vpv.cfg).
		std::string CallSettingsExport(SettingsExport function, const char* tempPrefix, const std::string& text)
		{
			const SettingsTestSupport::ScopedSplitConfigDir tempCfg(tempPrefix, text);
			std::vector<char> buffer(1 << 20);
			const int length = function(tempCfg.hostPath.c_str(), buffer.data(), static_cast<int>(buffer.size()));
			Assert::IsTrue(length > 0, L"the export ran");
			return std::string(buffer.data());
		}

		std::string CallSettingsExportSplit(
			SettingsExport function,
			const char* tempPrefix,
			const std::string& billText,
			const std::string& vpvText)
		{
			const SettingsTestSupport::ScopedSplitConfigDir tempCfg(tempPrefix, billText, vpvText);
			std::vector<char> buffer(1 << 20);
			const int length = function(tempCfg.hostPath.c_str(), buffer.data(), static_cast<int>(buffer.size()));
			Assert::IsTrue(length > 0, L"the export ran");
			return std::string(buffer.data());
		}

		// Bill's merge (1940d790) put the file's content identity and its path first in the fingerprint
		// (<contentIdentity>|<configPath>|<fields>). Because each call uses a distinct temp path, comparing
		// unstripped strings would pass tautologically even when a key never reaches the fingerprint:
		// always strip identity|path| before comparing settings (06-NEW-02).
		std::pair<std::string, std::string> SplitFingerprint(const std::string& full)
		{
			const size_t identityEnd = full.find('|');
			const size_t pathEnd = identityEnd == std::string::npos ? std::string::npos : full.find('|', identityEnd + 1);
			Assert::IsTrue(pathEnd != std::string::npos, L"fingerprint starts with identity|path|");
			return std::make_pair(full.substr(0, identityEnd), full.substr(pathEnd + 1));
		}

		std::string SettingsPart(const std::string& full)
		{
			return SplitFingerprint(full).second;
		}
	}

	TEST_CLASS(RendererHarnessSettingsCpuTests)
	{
	public:
		TEST_METHOD(EveryProfileKeyChangesTheLiveSettingsFingerprint)
		{
			// Planner Q4 (2026-10-16): a profile edit is applied live only when it changes the
			// renderer's effective-settings fingerprint. Structural: every key of an applied profile
			// enters it, so the keys once missed (source_range, capture_upload, the Stage 12 keys) and
			// a key not invented yet all change it; the same file twice gives the same fingerprint.
			const std::string folder = SettingsTestSupport::Here();
			const ScopedRendererDll dll(SettingsTestSupport::ResolveBesideOrParent(folder, "vprenderer\\VideoProcessorVPRenderer.dll"));
			Assert::IsNotNull(dll.handle, L"the renderer DLL");
			const auto fingerprintOf = reinterpret_cast<SettingsExport>(GetProcAddress(dll.handle, "VideoProcessorLibplaceboSettingsFingerprintForTest"));
			Assert::IsNotNull(reinterpret_cast<void*>(fingerprintOf), L"the test export");
			auto fingerprint = [&](const std::string& extra) {
				const std::string body = "[general]\npersist_profile_selection: false\n[vprenderer.Default]\nquality: high\n" + extra;
				return SplitFingerprint(CallSettingsExport(fingerprintOf, "vp-fingerprint-test", body));
			};
			const auto baseFull = fingerprint("");
			const std::string base = baseFull.second;
			const auto again = fingerprint("");
			Assert::AreEqual(baseFull.first, again.first, L"the same content gives the same content identity");
			Assert::AreEqual(base, again.second, L"the same file gives the same fingerprint");
			const char* const changes[] = { "source_range: full\n", "capture_upload: early\n", "source_resolution: 1080\n",
				"source_resolution_auto_min_confidence: 0.9\n", "source_resolution_text_guard: off\n", "source_resolution_evidence_shots: 5\n", "source_resolution_evidence_seconds: 30\n", "optical_flow_global: off\n", "temporal_dither: off\n", "deband_vp: auto\n", "low_bitrate_handling: off\n",
				"cnn_residual_stabilise: off\n", "ssim_residual_stabilise: off\n", "ssim_bitrate_aware: off\n",
				"ssim_bitrate_floor: 0.5\n", "dejudder_strength: 0.25\n", "dejudder_object_strength: 0.5\n",
				// Integration 2026-10-17: the engine's extras, the grain switches, dv_tunnel_fixes.
				"optical_flow_global_fallback: off\n", "optical_flow_cost_trust: on\n", "optical_flow_fb_check: on\n",
				"dejudder_source_warp_filter: bilinear\n", "deband_vp_grain_guard: off\n",
				"deband_grain: on\n", "residual_stabilise_grain_guard: off\n", "dv_tunnel_fixes: off\n",
				"deband_vp_grain_guard: veto\n", "deband_vp_exclusive: off\n",
				"queue_timing_fixes: off\n", "cadence_class_fixes: off\n", "motion_history_fixes: off\n",   // hunt 2 group 5
				"detail_pulse_stabilise: on\n", "detail_pulse_cap: 1.2\n", "texture_restore: statistical\n", "texture_restore_cap: 1.8\n",
				"general_rate_fixes: off\n",   // fixed-constant batch 2026-10-18
				"detail_pulse_fast: off\n" };
			for (const char* change : changes)
				Assert::AreNotEqual(base, fingerprint(change).second,
					(L"no fingerprint change for: " + std::wstring(change, change + std::strlen(change))).c_str());
			// P-CONFIG D11 (owner 12-05): the removed values migrate to the defaults, so they read exactly as the defaults.
			for (const char* retired : { "interpolation_grain: blend\n", "dither_vectors: own\n" })
				Assert::AreEqual(base, fingerprint(retired).second,
					(L"a removed value changed the fingerprint: " + std::wstring(retired, retired + std::strlen(retired))).c_str());
			// Structural guarantee for future uninvented VP-V profile keys placed in sibling vpv.cfg:
			const std::string baseHost = "[general]\npersist_profile_selection: false\n[vprenderer.Default]\nquality: high\n";
			const auto futureKeyFp = SplitFingerprint(CallSettingsExportSplit(
				fingerprintOf, "vp-fingerprint-test", baseHost, "[vprenderer.Default]\na_key_not_invented_yet: 1\n"));
			Assert::AreNotEqual(base, futureKeyFp.second, L"no fingerprint change for: a_key_not_invented_yet: 1\n");
		}

		// W2-C5b: optical_flow_on_demand parses on / off, keeps the default (auto) for an invalid value, and on / off change the
		// live-apply fingerprint (an Apply reaches the renderer's PlanProducer block).
		TEST_METHOD(OnDemandSettingParsesOnOffAndKeepsAutoForAnInvalidValue)
		{
			const std::string folder = SettingsTestSupport::Here();
			const ScopedRendererDll dll(SettingsTestSupport::ResolveBesideOrParent(folder, "vprenderer\\VideoProcessorVPRenderer.dll"));
			Assert::IsNotNull(dll.handle, L"the renderer DLL");
			const auto fingerprintOf = reinterpret_cast<SettingsExport>(GetProcAddress(dll.handle, "VideoProcessorLibplaceboSettingsFingerprintForTest"));
			const auto describe = reinterpret_cast<SettingsExport>(GetProcAddress(dll.handle, "VideoProcessorLibplaceboDescribeSettingsForTest"));
			Assert::IsNotNull(reinterpret_cast<void*>(fingerprintOf), L"the fingerprint export");
			Assert::IsNotNull(reinterpret_cast<void*>(describe), L"the describe export");
			auto call = [&](SettingsExport function, const std::string& text) {
				return CallSettingsExport(function, "vp-on-demand-key-test", text);
			};
			auto value = [](const std::string& dump) {
				const std::string key = "\noptical_flow_on_demand=";
				const size_t at = dump.find(key);
				if (at == std::string::npos) return std::string("(missing)");
				const size_t start = at + key.size();
				return dump.substr(start, dump.find('\n', start) - start);
			};
			const std::string head = "[general]\npersist_profile_selection: false\n[vprenderer.Default]\nquality: high\n";
			const std::string baseFingerprint = SettingsPart(call(fingerprintOf, head));
			// Negative control: distinct temp files with identical settings compare equal after stripping identity|path|.
			Assert::AreEqual(baseFingerprint, SettingsPart(call(fingerprintOf, head)),
				L"negative control: identical settings in two distinct temp files must produce identical stripped fingerprints");
			Assert::AreEqual(std::string("auto"), value(call(describe, head)), L"the default");
			Assert::AreEqual(std::string("on"), value(call(describe, head + "optical_flow_on_demand: on\n")));
			Assert::AreEqual(std::string("off"), value(call(describe, head + "optical_flow_on_demand: off\n")));
			Assert::AreEqual(std::string("on"), value(call(describe, head + "optical_flow_on_demand: ON\n")), L"names are normalised");
			Assert::AreEqual(std::string("auto"), value(call(describe, head + "optical_flow_on_demand: sometimes\n")),
				L"an invalid value keeps the default");
			// (the invalid value is checked through the parsed value above, as the other key tests do; on / off must
			// change the settings part of the fingerprint)
			Assert::AreNotEqual(baseFingerprint, SettingsPart(call(fingerprintOf, head + "optical_flow_on_demand: on\n")), L"on reaches the renderer");
			Assert::AreNotEqual(baseFingerprint, SettingsPart(call(fingerprintOf, head + "optical_flow_on_demand: off\n")), L"off reaches the renderer");
		}

		// CFA-3B (owner ruling 2026-12-05: the P3 slot precompute ships OFF until tested): motion_estimate_ahead_spare = auto | on | off,
		// default auto (auto resolves off until the S1 acceptance row; LaneAheadPolicy.h KeyOn). It parses on / off, keeps auto for an
		// invalid value, and on reaches the renderer (the live fingerprint changes). Fails on the base: the key is read nowhere (the dump
		// has no such line, "(missing)"). Negative control: two identical settings files give identical fingerprints.
		TEST_METHOD(AheadSpareKeyDefaultsAutoParsesOnOffAndKeepsAutoForAnInvalidValue)
		{
			const std::string folder = SettingsTestSupport::Here();
			const ScopedRendererDll dll(SettingsTestSupport::ResolveBesideOrParent(folder, "vprenderer\\VideoProcessorVPRenderer.dll"));
			Assert::IsNotNull(dll.handle, L"the renderer DLL");
			const auto fingerprintOf = reinterpret_cast<SettingsExport>(GetProcAddress(dll.handle, "VideoProcessorLibplaceboSettingsFingerprintForTest"));
			const auto describe = reinterpret_cast<SettingsExport>(GetProcAddress(dll.handle, "VideoProcessorLibplaceboDescribeSettingsForTest"));
			Assert::IsNotNull(reinterpret_cast<void*>(fingerprintOf), L"the fingerprint export");
			Assert::IsNotNull(reinterpret_cast<void*>(describe), L"the describe export");
			auto call = [&](SettingsExport function, const std::string& text) {
				return CallSettingsExport(function, "vp-ahead-spare-key-test", text);
			};
			auto value = [](const std::string& dump) {
				const std::string key = "\nmotion_estimate_ahead_spare=";
				const size_t at = dump.find(key);
				if (at == std::string::npos) return std::string("(missing)");
				const size_t start = at + key.size();
				return dump.substr(start, dump.find('\n', start) - start);
			};
			const std::string head = "[general]\npersist_profile_selection: false\n[vprenderer.Default]\nquality: high\n";
			const std::string baseFingerprint = SettingsPart(call(fingerprintOf, head));
			Assert::AreEqual(baseFingerprint, SettingsPart(call(fingerprintOf, head)),
				L"negative control: identical settings in two distinct temp files must produce identical stripped fingerprints");
			Assert::AreEqual(std::string("auto"), value(call(describe, head)), L"the default is auto (resolves off: ships off until tested)");
			Assert::AreEqual(std::string("on"), value(call(describe, head + "motion_estimate_ahead_spare: on\n")));
			Assert::AreEqual(std::string("off"), value(call(describe, head + "motion_estimate_ahead_spare: off\n")));
			Assert::AreEqual(std::string("auto"), value(call(describe, head + "motion_estimate_ahead_spare: sometimes\n")),
				L"an invalid value keeps the default");
			Assert::AreNotEqual(baseFingerprint, SettingsPart(call(fingerprintOf, head + "motion_estimate_ahead_spare: on\n")),
				L"on reaches the renderer");
		}

		// Integration 2026-10-17: the keys the merge brought (the engine's extras, the
		// grain switches, dv_tunnel_fixes) are parsed, dumped and change the live and the
		// rebuild-independent settings; at profile defaults the interpolator keeps grain
		// (preserve) and the source warp is Catmull-Rom; the sample configuration's
		// [vprenderer.motion.Default] reaches the motion settings.
		TEST_METHOD(IntegrationKeysReachTheSettingsAndTheirDefaultsAreFaithful)
		{
			const std::string folder = SettingsTestSupport::Here();
			const ScopedRendererDll dll(SettingsTestSupport::ResolveBesideOrParent(folder, "vprenderer\\VideoProcessorVPRenderer.dll"));
			Assert::IsNotNull(dll.handle, L"the renderer DLL");
			const auto fingerprintOf = reinterpret_cast<SettingsExport>(GetProcAddress(dll.handle, "VideoProcessorLibplaceboSettingsFingerprintForTest"));
			const auto describe = reinterpret_cast<SettingsExport>(GetProcAddress(dll.handle, "VideoProcessorLibplaceboDescribeSettingsForTest"));
			Assert::IsNotNull(reinterpret_cast<void*>(fingerprintOf), L"the fingerprint export");
			Assert::IsNotNull(reinterpret_cast<void*>(describe), L"the describe export");
			auto call = [&](SettingsExport function, const std::string& text) {
				return CallSettingsExport(function, "vp-integration-keys-test", text);
			};
			const std::string head = "[general]\npersist_profile_selection: false\n[vprenderer.Default]\nquality: high\n";
			const std::string baseDump = call(describe, head);
			const std::string baseFingerprint = SettingsPart(call(fingerprintOf, head));
			// Negative control (06-NEW-02): distinct temp files with identical settings compare equal after stripping identity|path|.
			Assert::AreEqual(baseFingerprint, SettingsPart(call(fingerprintOf, head)),
				L"negative control: identical settings across two temp files must have identical stripped fingerprints");
			auto line = [](const std::string& dump, const std::string& key) {
				const size_t at = dump.find("\n" + key + "=");
				if (at == std::string::npos) return std::string();
				const size_t start = at + key.size() + 2;
				return dump.substr(start, dump.find('\n', start) - start);
			};
			// Profile defaults: the faithful grain paths and the restore switches on.
			const std::pair<const char*, const char*> defaults[] = {
				{ "interpolation_grain", "preserve" }, { "dejudder_source_warp_filter", "catmull" },
				{ "deband_vp_grain_guard", "on" }, { "deband_grain", "off" }, { "residual_stabilise_grain_guard", "on" },
				{ "deband_vp_exclusive", "on" },
				{ "optical_flow_global_fallback", "on" }, { "optical_flow_cost_trust", "off" }, { "optical_flow_fb_check", "off" },
				{ "dv_tunnel_fixes", "on" }, { "queue_timing_fixes", "on" }, { "general_rate_fixes", "on" }, { "efficiency_fixes", "on" } };
			for (const auto& entry : defaults)
				Assert::AreEqual(std::string(entry.second), line(baseDump, entry.first),
					(L"default of " + std::wstring(entry.first, entry.first + std::strlen(entry.first))).c_str());
			// Each key flipped: its dump line and the stripped settings fingerprint change.
			const std::pair<const char*, const char*> flips[] = {
				{ "dejudder_source_warp_filter", "bilinear" },
				{ "deband_vp_grain_guard", "off" }, { "deband_grain", "on" }, { "residual_stabilise_grain_guard", "off" },
				{ "deband_vp_grain_guard", "veto" }, { "deband_vp_exclusive", "off" },
				{ "optical_flow_global_fallback", "off" }, { "optical_flow_cost_trust", "on" }, { "optical_flow_fb_check", "on" },
				{ "dv_tunnel_fixes", "off" }, { "queue_timing_fixes", "off" }, { "general_rate_fixes", "off" }, { "efficiency_fixes", "off" } };
			for (const auto& flip : flips)
			{
				const std::string text = head + flip.first + ": " + flip.second + "\n";
				const std::wstring name(flip.first, flip.first + std::strlen(flip.first));
				Assert::AreEqual(std::string(flip.second), line(call(describe, text), flip.first), (L"parsed: " + name).c_str());
				Assert::AreNotEqual(baseFingerprint, SettingsPart(call(fingerprintOf, text)), (L"fingerprint: " + name).c_str());
			}
			// P-CONFIG D11: interpolation_grain blend is removed; a saved blend parses as the default preserve and leaves the
			// stripped settings fingerprint unchanged.
			{
				const std::string retired = head + "interpolation_grain: blend\n";
				Assert::AreEqual(std::string("preserve"), line(call(describe, retired), "interpolation_grain"), L"parsed: removed blend");
				Assert::AreEqual(baseFingerprint, SettingsPart(call(fingerprintOf, retired)), L"fingerprint: removed blend");
			}
			// The sample's renamed motion section reaches the motion settings (a value
			// changed from the default so the read is visible).
			const std::string sample = SettingsTestSupport::ReadFile(SettingsTestSupport::RepoRoot() + "docs\\vpv\\VideoProcessor-VPV.cfg.example");
			Assert::IsFalse(sample.empty(), L"the sample configuration");
			const std::string sampleDump = call(describe, sample);
			Assert::IsFalse(line(sampleDump, "motion").empty(), L"motion settings dumped");
			const std::string motionSection = "[vprenderer.motion.Default]";
			const size_t at = sample.find(motionSection);
			Assert::IsTrue(at != std::string::npos, L"the sample's motion profile");
			std::string changed = sample;
			const size_t smooth = changed.find("smooth_motion: off", at);
			Assert::IsTrue(smooth != std::string::npos, L"the sample's smooth_motion");
			changed.replace(smooth, std::strlen("smooth_motion: off"), "smooth_motion: always");
			const std::string motion = line(call(describe, changed), "motion");
			Assert::IsTrue(motion.rfind("always|", 0) == 0 || motion.find("|always|") != std::string::npos,
				(L"the motion profile's smooth_motion was read: " + std::wstring(motion.begin(), motion.end())).c_str());
		}

		// Hunt 2 (picture C): nls_sampling and source_coding_fixes are parsed and dumped, default
		// to the faithful / fixed paths, and change the fingerprint (applied live).
		TEST_METHOD(Hunt2PictureKeysReachTheSettings)
		{
			const std::string folder = SettingsTestSupport::Here();
			const ScopedRendererDll dll(SettingsTestSupport::ResolveBesideOrParent(folder, "vprenderer\\VideoProcessorVPRenderer.dll"));
			Assert::IsNotNull(dll.handle, L"the renderer DLL");
			const auto fingerprintOf = reinterpret_cast<SettingsExport>(GetProcAddress(dll.handle, "VideoProcessorLibplaceboSettingsFingerprintForTest"));
			const auto describe = reinterpret_cast<SettingsExport>(GetProcAddress(dll.handle, "VideoProcessorLibplaceboDescribeSettingsForTest"));
			Assert::IsNotNull(reinterpret_cast<void*>(fingerprintOf), L"the fingerprint export");
			Assert::IsNotNull(reinterpret_cast<void*>(describe), L"the describe export");
			auto call = [&](SettingsExport function, const std::string& text) {
				return CallSettingsExport(function, "vp-hunt2-picture-keys-test", text);
			};
			auto line = [](const std::string& dump, const std::string& key) {
				const size_t at = dump.find("\n" + key + "=");
				if (at == std::string::npos) return std::string();
				const size_t start = at + key.size() + 2;
				return dump.substr(start, dump.find('\n', start) - start);
			};
			const std::string head = "[general]\npersist_profile_selection: false\n[vprenderer.Default]\nquality: high\n";
			const std::string baseDump = call(describe, head);
			const std::string baseFingerprint = SettingsPart(call(fingerprintOf, head));
			// Negative control (06-NEW-02): identical settings in two distinct temp files compare equal after stripping.
			Assert::AreEqual(baseFingerprint, SettingsPart(call(fingerprintOf, head)),
				L"negative control: identical settings across two temp files must have identical stripped fingerprints");
			Assert::AreEqual(std::string("catmull"), line(baseDump, "nls_sampling"), L"nls_sampling defaults to Catmull-Rom");
			Assert::AreEqual(std::string("on"), line(baseDump, "source_coding_fixes"), L"source_coding_fixes defaults on");
			const std::pair<const char*, const char*> flips[] = { { "nls_sampling", "bilinear" }, { "source_coding_fixes", "off" } };
			for (const auto& flip : flips)
			{
				const std::string text = head + flip.first + ": " + flip.second + "\n";
				const std::wstring name(flip.first, flip.first + std::strlen(flip.first));
				Assert::AreEqual(std::string(flip.second), line(call(describe, text), flip.first), (L"parsed: " + name).c_str());
				Assert::AreNotEqual(baseFingerprint, SettingsPart(call(fingerprintOf, text)), (L"fingerprint: " + name).c_str());
			}
		}

		// SID r2 (owner 2026-11-11): source_geometry_detect round-trips through the profile read and the settings dump,
		// defaults to all (wide recognition), keeps a list as written, and changes the fingerprint.
		TEST_METHOD(SourceGeometryDetectReachesTheSettings)
		{
			const std::string folder = SettingsTestSupport::Here();
			const ScopedRendererDll dll(SettingsTestSupport::ResolveBesideOrParent(folder, "vprenderer\\VideoProcessorVPRenderer.dll"));
			Assert::IsNotNull(dll.handle, L"the renderer DLL");
			const auto fingerprintOf = reinterpret_cast<SettingsExport>(GetProcAddress(dll.handle, "VideoProcessorLibplaceboSettingsFingerprintForTest"));
			const auto describe = reinterpret_cast<SettingsExport>(GetProcAddress(dll.handle, "VideoProcessorLibplaceboDescribeSettingsForTest"));
			Assert::IsNotNull(reinterpret_cast<void*>(fingerprintOf), L"the fingerprint export");
			Assert::IsNotNull(reinterpret_cast<void*>(describe), L"the describe export");
			auto call = [&](SettingsExport function, const std::string& text) {
				return CallSettingsExport(function, "vp-geometry-detect-test", text);
			};
			auto line = [](const std::string& dump, const std::string& key) {
				const size_t at = dump.find("\n" + key + "=");
				if (at == std::string::npos) return std::string("<missing>");
				const size_t start = at + key.size() + 2;
				return dump.substr(start, dump.find('\n', start) - start);
			};
			const std::string head = "[general]\npersist_profile_selection: false\n[vprenderer.Default]\nquality: high\n";
			const std::string baseFingerprint = SettingsPart(call(fingerprintOf, head));
			// Negative control (06-NEW-02): identical settings in two distinct temp files compare equal after stripping.
			Assert::AreEqual(baseFingerprint, SettingsPart(call(fingerprintOf, head)),
				L"negative control: identical settings across two temp files must have identical stripped fingerprints");
			Assert::AreEqual(std::string("all"), line(call(describe, head), "source_geometry_detect"), L"default: all (wide)");
			const char* values[] = { "conventional", "hdv_1440x1080, dvcprohd_960x720", "all" };
			for (const char* v : values)
			{
				const std::string text = head + "source_geometry_detect: " + v + "\n";
				const std::wstring name(v, v + std::strlen(v));
				Assert::AreEqual(std::string(v), line(call(describe, text), "source_geometry_detect"), (L"round trip: " + name).c_str());
				if (std::string(v) != "all")
					Assert::AreNotEqual(baseFingerprint, SettingsPart(call(fingerprintOf, text)), (L"fingerprint: " + name).c_str());
			}
		}

		// docs/VP-detail-restore.md (2026-10-17): detail_pulse_stabilise / detail_pulse_cap /
		// texture_restore / texture_restore_cap are parsed, dumped and change the fingerprint
		// (applied live); the defaults are on / 1.35 / off / 1.5; out-of-range caps keep the default.
		TEST_METHOD(DetailRestoreKeysReachTheSettings)
		{
			const std::string folder = SettingsTestSupport::Here();
			const ScopedRendererDll dll(SettingsTestSupport::ResolveBesideOrParent(folder, "vprenderer\\VideoProcessorVPRenderer.dll"));
			Assert::IsNotNull(dll.handle, L"the renderer DLL");
			const auto fingerprintOf = reinterpret_cast<SettingsExport>(GetProcAddress(dll.handle, "VideoProcessorLibplaceboSettingsFingerprintForTest"));
			const auto describe = reinterpret_cast<SettingsExport>(GetProcAddress(dll.handle, "VideoProcessorLibplaceboDescribeSettingsForTest"));
			Assert::IsNotNull(reinterpret_cast<void*>(fingerprintOf), L"the fingerprint export");
			Assert::IsNotNull(reinterpret_cast<void*>(describe), L"the describe export");
			auto call = [&](SettingsExport function, const std::string& text) {
				return CallSettingsExport(function, "vp-detail-restore-keys-test", text);
			};
			auto line = [](const std::string& dump, const std::string& key) {
				const size_t at = dump.find("\n" + key + "=");
				if (at == std::string::npos) return std::string();
				const size_t start = at + key.size() + 2;
				return dump.substr(start, dump.find('\n', start) - start);
			};
			const std::string head = "[general]\npersist_profile_selection: false\n[vprenderer.Default]\nquality: high\n";
			const std::string baseDump = call(describe, head);
			const std::string baseFingerprint = SettingsPart(call(fingerprintOf, head));
			// Negative control (06-NEW-02): identical settings in two distinct temp files compare equal after stripping.
			Assert::AreEqual(baseFingerprint, SettingsPart(call(fingerprintOf, head)),
				L"negative control: identical settings across two temp files must have identical stripped fingerprints");
			const std::pair<const char*, const char*> defaults[] = {
				// DPTR-OFF: detail_pulse_stabilise default on -> off (owner 2026-11-11 19:39; doc 91 :106; decision log 11-11 evening).
				{ "detail_pulse_stabilise", "off" }, { "detail_pulse_cap", "1.35" }, { "texture_restore", "off" }, { "texture_restore_cap", "1.5" },
				{ "detail_pulse_fast", "on" } };
			for (const auto& entry : defaults)
				Assert::AreEqual(std::string(entry.second), line(baseDump, entry.first),
					(L"default of " + std::wstring(entry.first, entry.first + std::strlen(entry.first))).c_str());
			const std::pair<const char*, const char*> flips[] = {
				// DPTR-OFF: the flip must differ from the (new) default, so it is now "on" (same decision).
				{ "detail_pulse_stabilise", "on" }, { "detail_pulse_cap", "1.2" }, { "texture_restore", "statistical" }, { "texture_restore_cap", "1.8" },
				{ "detail_pulse_fast", "off" } };
			for (const auto& flip : flips)
			{
				const std::string text = head + flip.first + ": " + flip.second + "\n";
				const std::wstring name(flip.first, flip.first + std::strlen(flip.first));
				Assert::AreEqual(std::string(flip.second), line(call(describe, text), flip.first), (L"parsed: " + name).c_str());
				Assert::AreNotEqual(baseFingerprint, SettingsPart(call(fingerprintOf, text)), (L"fingerprint: " + name).c_str());
			}
			// Out of range / not a choice: the default is kept.
			Assert::AreEqual(std::string("1.35"), line(call(describe, head + "detail_pulse_cap: 1.9\n"), "detail_pulse_cap"), L"cap above the range");
			Assert::AreEqual(std::string("1.5"), line(call(describe, head + "texture_restore_cap: 0.5\n"), "texture_restore_cap"), L"cap below the range");
			Assert::AreEqual(std::string("off"), line(call(describe, head + "texture_restore: neural\n"), "texture_restore"), L"not a choice");
		}

		// LS-MO-CONS item 7 (FC #10): the fast-object dormant storm ceiling is a visible VP-V setting,
		// fast_object_storm_ceiling, read from the profile and dumped like every other key. Its default is today's literal,
		// FastObjectTracker::kMaxDormantScoutClusters / 2 = 8 / 2 = 4 (FastObjectTracker.cpp: strongBallCount > 4 stays
		// asleep). A written value round-trips and changes the settings fingerprint. Base: the key does not exist (the dump
		// has no line: red).
		TEST_METHOD(FastObjectStormCeilingKeyReachesTheSettingsWithTodaysDefault)
		{
			const std::string folder = SettingsTestSupport::Here();
			const ScopedRendererDll dll(SettingsTestSupport::ResolveBesideOrParent(folder, "vprenderer\\VideoProcessorVPRenderer.dll"));
			Assert::IsNotNull(dll.handle, L"the renderer DLL");
			const auto fingerprintOf = reinterpret_cast<SettingsExport>(GetProcAddress(dll.handle, "VideoProcessorLibplaceboSettingsFingerprintForTest"));
			const auto dumpOf = reinterpret_cast<SettingsExport>(GetProcAddress(dll.handle, "VideoProcessorLibplaceboSettingsDumpForTest"));
			const auto describe = reinterpret_cast<SettingsExport>(GetProcAddress(dll.handle, "VideoProcessorLibplaceboDescribeSettingsForTest"));
			Assert::IsNotNull(reinterpret_cast<void*>(fingerprintOf), L"the fingerprint export");
			Assert::IsNotNull(reinterpret_cast<void*>(dumpOf), L"the dump export");
			Assert::IsNotNull(reinterpret_cast<void*>(describe), L"the describe export");
			auto call = [&](SettingsExport function, const std::string& text) {
				return CallSettingsExport(function, "vp-storm-ceiling-key-test", text);
			};
			auto restartFingerprint = [&](const std::string& text) {
				const std::string dump = call(dumpOf, text);
				const std::string tag = "@@fingerprint-restart\n";
				const size_t at = dump.find(tag);
				Assert::IsTrue(at != std::string::npos, L"dump contains @@fingerprint-restart");
				std::string section = dump.substr(at + tag.size());
				while (!section.empty() && (section.back() == '\n' || section.back() == '\r')) section.pop_back();
				return SettingsPart(section);
			};
			auto line = [](const std::string& dump, const std::string& key) {
				const size_t at = dump.find("\n" + key + "=");
				if (at == std::string::npos) return std::string("<missing>");
				const size_t start = at + key.size() + 2;
				return dump.substr(start, dump.find('\n', start) - start);
			};
			const std::string head = "[general]\npersist_profile_selection: false\n[vprenderer.Default]\nquality: high\n";
			const std::string baseFingerprint = SettingsPart(call(fingerprintOf, head));
			const std::string baseRestart = restartFingerprint(head);
			// Negative control (06-NEW-02): identical settings in two distinct temp files compare equal after stripping.
			Assert::AreEqual(baseFingerprint, SettingsPart(call(fingerprintOf, head)),
				L"negative control: identical settings across two temp files must have identical stripped fingerprints");
			Assert::AreEqual(baseRestart, restartFingerprint(head),
				L"negative control: identical settings across two temp files must have identical restart fingerprints");
			Assert::AreEqual(std::string("4"), line(call(describe, head), "fast_object_storm_ceiling"),
				L"default: today's storm ceiling kMaxDormantScoutClusters / 2 = 4");
			const std::string written = head + "fast_object_storm_ceiling: 6\n";
			Assert::AreEqual(std::string("6"), line(call(describe, written), "fast_object_storm_ceiling"), L"round trip: 6");
			Assert::AreNotEqual(baseFingerprint, SettingsPart(call(fingerprintOf, written)), L"live fingerprint: fast_object_storm_ceiling 6");
			Assert::AreNotEqual(baseRestart, restartFingerprint(written), L"restart fingerprint: fast_object_storm_ceiling 6");
			// Negative control: writing the default value leaves the parsed effective (restart) fingerprint unchanged
			// (the live fingerprint intentionally includes raw profileValues per Planner Q4).
			const std::string explicitDefault = head + "fast_object_storm_ceiling: 4\n";
			Assert::AreEqual(std::string("4"), line(call(describe, explicitDefault), "fast_object_storm_ceiling"),
				L"explicit default round trip: 4");
			Assert::AreEqual(baseRestart, restartFingerprint(explicitDefault),
				L"negative control: the default written explicitly produces the same parsed effective fingerprint");
		}
	};
}
