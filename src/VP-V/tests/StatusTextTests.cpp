#include "pch.h"
#include "CppUnitTest.h"

// WP-11: VP's status text builders (src/VP-V/core/StatusText.h) and VP's shortcut table
// (src/VP-V/gui/VpShortcuts.h), pure and CPU-only. The expected strings are copies of the text
// the old dialog/overlay/renderer code produced at chore/early-migrations ac49a1de. The
// MFC-level before/after comparison is VpStatusAdapterTests.cpp.

#include <VP-V/core/StatusText.h>
#include <VP-V/gui/VpShortcuts.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/modules/colour/display_mapping/DvHostStage.h>
#include <VP-V/modules/control/diagnostics/DiagnosticHistory.h>
#include <VP-V/modules/control/diagnostics/DiagnosticsAdapter.h>
#include <VP-V/modules/output/dither/CustomHookChain.h>

#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace VpStatusText;

namespace StatusTextTest
{
	namespace
	{
		// docs/design/net-runner-wiring.patch (feat/nets 328b6d29), the Ctrl+I descriptions hunk,
		// except that the renderer's members are parameters and the milliseconds use one decimal
		// (the draft's to_string().substr(0, 4) cut 123.456 to "123.").
		std::string DraftMs(double ms)
		{
			char buffer[32];
			std::snprintf(buffer, sizeof(buffer), "%.1f", ms);
			return buffer;
		}
		std::string DraftNetsLine(bool repairLoaded, const std::string& repairName, bool fp16, double repairMs,
			bool dLoaded, const std::string& dName, double dMs)
		{
			std::string nets = "Nets:";
			if (repairLoaded) nets += " " + repairName + (fp16 ? " (fp16" : " (fp32") +
				", " + DraftMs(repairMs) + " ms)";
			if (dLoaded) nets += " " + dName + " (" + DraftMs(dMs) + " ms)";
			return nets == "Nets:" ? "Nets: none running" : nets;
		}

		std::string Narrow(const std::string& s) { return s; }
	}

	TEST_CLASS(StatusTextTests)
	{
	public:
		TEST_METHOD(RendererModuleRoundTripKeepsKnownAndEmptyLines)
		{
			RendererLines<char> lines;
			lines.dejudder.Set(true, "on (24p in 60 Hz), motion: NVOF");
			lines.fallbacks.Set(true, "Fallbacks engaged: dither (libplacebo dither; x=1)");
			lines.ledDrive.Set(true, "");                 // known but empty: kept as known
			lines.sourceResolution.Set(false, "ignored"); // unknown: absent
			const std::string text = ComposeRendererModule(lines);
			Assert::AreEqual(std::string("dejudder=on (24p in 60 Hz), motion: NVOF\n"
				"fallbacks=Fallbacks engaged: dither (libplacebo dither; x=1)\nled_drive="), text);
			const RendererLines<char> back = ReadRendererModule(text + "\nnewer_key=from a newer renderer");
			Assert::IsTrue(back.dejudder.known && back.dejudder.text == lines.dejudder.text);
			Assert::IsTrue(back.fallbacks.Shown());
			Assert::IsTrue(back.ledDrive.known && !back.ledDrive.Shown(), L"known but empty shows nothing, as before");
			Assert::IsFalse(back.sourceResolution.known);
		}

		TEST_METHOD(RendererModuleAnswersVpAndTheIndexOnly)
		{
			int fills = 0;
			const auto fill = [&fills](RendererLines<char>& l) { ++fills; l.fallbacks.Set(true, "Fallbacks engaged: none"); };
			std::string out;
			Assert::IsTrue(RendererModuleStatus<char>("vp", fill, out));
			Assert::AreEqual(std::string("fallbacks=Fallbacks engaged: none"), out);
			Assert::IsTrue(RendererModuleStatus<char>("", fill, out));
			Assert::AreEqual(std::string("module=vp"), out);
			Assert::IsTrue(RendererModuleStatus<char>(nullptr, fill, out));
			Assert::IsFalse(RendererModuleStatus<char>("vpx", fill, out));
			Assert::IsFalse(RendererModuleStatus<char>("v", fill, out));
			Assert::IsTrue(out.empty());
			Assert::AreEqual(1, fills, L"the getters are read only for module vp");
		}

		TEST_METHOD(RowsUseTheOldLabelsOrderAndColumn)
		{
			CtrlILines<char> lines;
			lines.keyOverrides = "fullscreen on";
			lines.room = "dark (key)";
			lines.content = "film (inferred)";
			lines.motionIntent = "m";
			lines.blackIntent = "b";
			lines.displayIntent = "d";
			lines.dejudder = "on";
			lines.fallbacks = "Fallbacks engaged: none";
			const CtrlIRows<char> rows = BuildCtrlIRows(lines);
			// The old StatsOverlayWindow.cpp format strings, filled. CF-C CLEANUP: the "Ambient:" row left with the
			// retired ambient_adapt status (7 filled rows -> 6).
			const char* expectedA[] = { "Key override:     fullscreen on", "Room:             dark (key)",
				"Content:          film (inferred)", "Motion intent:    m",
				"Black:            b", "Display:          d" };
			Assert::AreEqual(size_t(6), rows.afterShaderRule.size());
			for (size_t i = 0; i < 6; ++i)
				Assert::AreEqual(std::string(expectedA[i]), FormatRow(rows.afterShaderRule[i]));
			Assert::AreEqual(size_t(2), rows.afterShaders.size());
			Assert::AreEqual(std::string("De-judder:        on"), FormatRow(rows.afterShaders[0]));
			Assert::AreEqual(std::string("Fallbacks engaged: none"), FormatRow(rows.afterShaders[1]));
		}

		TEST_METHOD(ResyncKeysRoundTripAndAreOptional)
		{
			RendererLines<char> lines;
			lines.dejudder.Set(true, "on");
			lines.resync.Set(true, "shadow: no FULL yet; minor x0 / 10 min; timing x0");
			lines.resyncEvents.Set(true, "era=1 capacity=64 ancient_below=0; #1 seq=1 full start");
			const std::string text = ComposeRendererModule(lines);
			Assert::AreEqual(std::string("dejudder=on\n"
				"resync=shadow: no FULL yet; minor x0 / 10 min; timing x0\n"
				"resync_events=era=1 capacity=64 ancient_below=0; #1 seq=1 full start"), text);
			const RendererLines<char> back = ReadRendererModule(text);
			Assert::IsTrue(back.resync.known && back.resync.text == lines.resync.text);
			Assert::IsTrue(back.resyncEvents.known && back.resyncEvents.text == lines.resyncEvents.text);

			// Absent keys (an old renderer): unknown, and the old text is unchanged.
			RendererLines<char> old;
			old.dejudder.Set(true, "on");
			Assert::AreEqual(std::string("dejudder=on"), ComposeRendererModule(old));
			const RendererLines<char> oldBack = ReadRendererModule(std::string("dejudder=on"));
			Assert::IsFalse(oldBack.resync.known);
			Assert::IsFalse(oldBack.resyncEvents.known);
		}

		TEST_METHOD(ResyncRowFollowsDejudderAndPrecedesFallbacks)
		{
			CtrlILines<char> lines;
			lines.dejudder = "on";
			lines.resync = "shadow: no FULL yet; minor x0 / 10 min; timing x0";
			lines.fallbacks = "Fallbacks engaged: none";
			const CtrlIRows<char> rows = BuildCtrlIRows(lines);
			Assert::AreEqual(size_t(3), rows.afterShaders.size());
			Assert::AreEqual(std::string("De-judder:        on"), FormatRow(rows.afterShaders[0]));
			Assert::AreEqual(std::string("Resync:           shadow: no FULL yet; minor x0 / 10 min; timing x0"),
				FormatRow(rows.afterShaders[1]));
			Assert::AreEqual(std::string("Fallbacks engaged: none"), FormatRow(rows.afterShaders[2]));

			lines.resync.clear();   // empty = no row, as every other line
			Assert::AreEqual(size_t(2), BuildCtrlIRows(lines).afterShaders.size());
		}

		TEST_METHOD(BundleEmitsResyncKeysAfterOutputModeOnlyWhenKnown)
		{
			BundleInputs<char> in;
			in.outputMode.Set(true, "Target");
			Assert::AreEqual(size_t(1), BundleRendererSettings(in, Narrow).size());
			in.resync.Set(true, "shadow: no FULL yet; minor x0 / 10 min; timing x0");
			in.resyncEvents.Set(true, "era=2 capacity=64 ancient_below=0; ");
			const auto settings = BundleRendererSettings(in, Narrow);
			Assert::AreEqual(size_t(3), settings.size());
			Assert::AreEqual(std::string("output_mode"), settings[0].first);
			Assert::AreEqual(std::string("resync"), settings[1].first);
			Assert::AreEqual(std::string("resync_events"), settings[2].first);
		}

		TEST_METHOD(CrashStateKeysAreUnchangedByResync)
		{
			// CF-C CLEANUP: 10 = the 11 keys before, less the retired "ambient" key.
			Assert::AreEqual(size_t(10), sizeof(kCrashStateRendererKeys) / sizeof(kCrashStateRendererKeys[0]));
		}

		TEST_METHOD(EmptyLinesGiveNoRows)
		{
			CtrlILines<wchar_t> lines;
			lines.blackIntent = L"report: no shadow statistics";
			const CtrlIRows<wchar_t> rows = BuildCtrlIRows(lines);
			Assert::AreEqual(size_t(1), rows.afterShaderRule.size());
			Assert::AreEqual(std::wstring(L"Black:            report: no shadow statistics"), FormatRow(rows.afterShaderRule[0]));
			Assert::IsTrue(rows.afterShaders.empty());
		}

		TEST_METHOD(ContentLineMatchesTheOldWording)
		{
			ContentFacts f;
			Assert::AreEqual(std::string(), ContentLine(f), L"intent_content off");
			f.enabled = true;
			f.reason = "short window";
			Assert::AreEqual(std::string("classifying (short window)"), ContentLine(f));
			f.classified = true;
			f.content = "sports";
			f.source = "inferred";
			Assert::AreEqual(std::string("sports (inferred)"), ContentLine(f));
			f.pendingCandidate = "film";
			Assert::AreEqual(std::string("sports (inferred), next film at a cut"), ContentLine(f));
		}

		TEST_METHOD(AmbientLineMatchesTheOldWording)
		{
			AmbientFacts f;
			Assert::AreEqual(std::string(), AmbientLine(f), L"[ambient] mode off");
			f.enabled = true;
			f.value = "lit";
			Assert::AreEqual(std::string("lit (sensor: no port set; saved room)"), AmbientLine(f));
			f.portSet = true;
			Assert::AreEqual(std::string("lit (sensor not reporting; saved room)"), AmbientLine(f));
			f.sensed = true;
			f.lux = 12.345;
			Assert::AreEqual(std::string("lit (sensor 12.3 lux)"), AmbientLine(f));
			f.manual = true;
			Assert::AreEqual(std::string("lit (manual)"), AmbientLine(f));
			f.keyOverride = true;
			Assert::AreEqual(std::string("lit (key)"), AmbientLine(f), L"the key wins over every mode");
		}

		TEST_METHOD(KeyOverrideSummaryJoinsWithCommas)
		{
			Assert::AreEqual(std::wstring(), KeyOverrideSummary(std::vector<std::wstring>{}));
			Assert::AreEqual(std::wstring(L"motion Natural, fullscreen on, room lights dark"),
				KeyOverrideSummary(std::vector<std::wstring>{ L"motion Natural", L"fullscreen on", L"room lights dark" }));
		}

		TEST_METHOD(NetsLineIsTheDraftsLine)
		{
			const double times[] = { 0.0, 0.5, 1.23456, 5.0, 12.5, 100.0, 123.4, 123.456 };
			for (double a : times)
				for (double d : times)
					for (int mask = 0; mask < 8; ++mask)
					{
						NetsFacts f;
						f.repairLoaded = (mask & 1) != 0;
						f.repairName = "A_motion_small";
						f.repairFp16 = (mask & 2) != 0;
						f.repairMs = a;
						f.dLoaded = (mask & 4) != 0;
						f.dName = "D_hybrid_refine";
						f.dMs = d;
						Assert::AreEqual(DraftNetsLine(f.repairLoaded, f.repairName, f.repairFp16, a, f.dLoaded, f.dName, d),
							NetsLine(f));
					}
			NetsFacts g;
			g.repairLoaded = true;
			g.repairName = "A";
			g.repairMs = 5.0;
			g.dLoaded = true;
			g.dName = "D";
			g.dMs = 123.4;
			Assert::AreEqual(std::string("Nets: A (fp32, 5.0 ms) D (123.4 ms)"), NetsLine(g));
			g.repairMs = 100.0;
			Assert::AreEqual(std::string("Nets: A (fp32, 100.0 ms) D (123.4 ms)"), NetsLine(g));
			Assert::AreEqual(std::string("Nets: none running"), NetsLine(NetsFacts()));
		}

		TEST_METHOD(CrashStateLinesWithoutARendererAreAllDashes)
		{
			const auto lines = CrashStateRendererLines(false, CrashStateInputs<char>(), Narrow);
			Assert::AreEqual(size_t(10), lines.size(), L"one line per kCrashStateRendererKeys entry (CF-C CLEANUP: ambient retired)");
			for (const auto& line : lines)
				Assert::AreEqual(std::string("-"), line.second);
			Assert::AreEqual(std::string("display intent"), lines.back().first);
		}

		TEST_METHOD(CrashStateLinesDashUnknownAndEmpty)
		{
			CrashStateInputs<char> in;
			in.dejudder.Set(true, "on");
			in.fallbacks.Set(true, "");
			in.ledDrive.Set(false, "x");
			in.content = "film (inferred)";
			const auto lines = CrashStateRendererLines(true, in, Narrow);
			Assert::AreEqual(std::string("on"), lines[0].second);
			Assert::AreEqual(std::string("-"), lines[1].second, L"known but empty");
			Assert::AreEqual(std::string("-"), lines[4].second, L"unknown");
			Assert::AreEqual(std::string("film (inferred)"), lines[6].second);
			Assert::AreEqual(std::string("-"), lines[7].second, L"intent off");
		}

		TEST_METHOD(BundleKeepsKnownLinesEvenWhenEmpty)
		{
			BundleInputs<char> in;
			in.presentation.Set(true, "ready");
			in.fallbacks.Set(true, "");
			in.outputMode.Set(true, "Target");
			const auto settings = BundleRendererSettings(in, Narrow);
			Assert::AreEqual(size_t(3), settings.size());
			Assert::AreEqual(std::string("presentation"), settings[0].first);
			Assert::AreEqual(std::string("fallbacks"), settings[1].first);
			Assert::AreEqual(std::string(), settings[1].second);
			Assert::AreEqual(std::string("output_mode"), settings[2].first);
		}

		TEST_METHOD(VpShortcutsRebuildTheOldTableOrder)
		{
			struct Def { const char* configKey; unsigned short command; };
			// VideoProcessorDlg.cpp after the patch: the host's own table (fake ids for Bill's).
			const Def host[] = {
				{ "auto_set", 1 }, { "fullscreen_exit", 2 }, { "fullscreen_toggle", 3 }, { "toggle_stats_overlay", 4 },
				{ "capture_rendered_output", 5 }, { "reapply_rules", 6 }, { "show_profiles", 7 }, { "pq_set", 8 },
				{ "renderer_restart", 9 }, { "renderer_reset", 10 }, { "capture_1", 11 }, { "capture_2", 12 },
				{ "capture_3", 13 }, { "capture_4", 14 }, { "video_conversion_off", 15 }, { "video_conversion_p010", 16 },
				{ "config_editor", 17 }, { "toggle_noui", 18 }, { "display_rules_auto", 19 } };
			// SHORTCUT_DEFINITIONS at ac49a1de, in order.
			const char* old[] = { "auto_set", "fullscreen_exit", "fullscreen_toggle", "toggle_stats_overlay",
				"capture_rendered_output", "state_report", "raw_capture", "reapply_rules", "room_lights", "show_profiles",
				"pq_set", "renderer_restart", "renderer_reset", "capture_1", "capture_2", "capture_3", "capture_4",
				"video_conversion_off", "video_conversion_p010", "config_editor", "toggle_noui", "display_rules_auto" };
			const std::vector<Def> merged = VpvShortcuts::Merge(host);
			Assert::AreEqual(sizeof(old) / sizeof(old[0]), merged.size());
			for (size_t i = 0; i < merged.size(); ++i)
				Assert::AreEqual(std::string(old[i]), std::string(merged[i].configKey));
			Assert::AreEqual(33207, static_cast<int>(merged[5].command), L"state_report keeps 33207 (on-screen test posts it)");
			Assert::AreEqual(33208, static_cast<int>(merged[6].command));
			Assert::AreEqual(33206, static_cast<int>(merged[8].command));
		}

		TEST_METHOD(VpCommandBlockIsBelowTheUnifiedProfiles)
		{
			Assert::IsTrue(VpvShortcuts::IsVpCommand(ID_COMMAND_ROOM_LIGHTS));
			Assert::IsTrue(VpvShortcuts::IsVpCommand(ID_COMMAND_RAW_CAPTURE_TOGGLE));
			Assert::IsFalse(VpvShortcuts::IsVpCommand(33205), L"ID_COMMAND_SUBTITLE_TOGGLE (Bill's)");
			Assert::IsFalse(VpvShortcuts::IsVpCommand(33300), L"ID_COMMAND_UNIFIED_PROFILE_FIRST");
			for (const auto& def : VpvShortcuts::kDefinitions)
				Assert::IsTrue(VpvShortcuts::IsVpCommand(def.command));
		}

		// F33: product.camera stays live in FallbackCatalog and engages cleanly when TD camera homography is absent/invalid.
		TEST_METHOD(P1_F33_ProductCameraFallbackEntryIsLive)
		{
			Assert::IsNotNull(FallbackCatalog::FindProductEntry("product.camera"),
				L"F33/F165: product.camera must remain registered in FallbackCatalog");
			const FallbackCatalog::Decision d = FallbackCatalog::Engaged(
				"product.camera",
				"TD speed protection inactive: camera homography absent/invalid");
			Assert::IsTrue(d.engaged);
			Assert::AreEqual(std::string("product.camera"), d.id);
			// Negative control: released decision is not engaged.
			const FallbackCatalog::Decision rel = FallbackCatalog::Released("product.camera");
			Assert::IsFalse(rel.engaged);
		}

		// F58: CustomHookChain::Chain::MarkRuntimeFailures detects disabled hooks belonging to the chain
		// (used in CoreSegments.inl for sdrToneShape, dvTrims, and appearance chains) and ignores unrelated signatures.
		TEST_METHOD(P1_F58_CustomHookChainReportsDisabledHookSignaturesOnly)
		{
			static pl_hook kOwnedHook{};
			kOwnedHook.signature = 0x58A1B2C3D4E5F601ull;
			kOwnedHook.stages = PL_HOOK_OUTPUT;
			bool destroyed = false;
			CustomHookChain::Loader loader;
			loader.read = [](const std::string&, std::string& src, std::string&) {
				src = "//!HOOK OUTPUT\n//!BIND HOOKED\nvec4 hook() { return HOOKED_texOff(0); }\n";
				return true;
			};
			loader.parse = [](const std::string&) -> const pl_hook* { return &kOwnedHook; };
			loader.destroy = [&destroyed](const pl_hook*& h) { h = nullptr; destroyed = true; };

			CustomHookChain::Chain chain(loader);
			ConfiguredShaderRule rule;
			rule.name = "f58_probe_hook";
			rule.filename = "f58_probe_hook.glsl";
			chain.Configure(std::vector<ConfiguredShaderRule>{ rule });
			CustomHookChain::TemplateValues tv;
			tv.outputWidth = 1920;
			tv.outputHeight = 1080;
			tv.sourceWidth = 1920;
			tv.sourceHeight = 1080;
			chain.Ensure(tv);

			// Negative control: an unrelated disabled signature must NOT fail this chain.
			const uint64_t unrelatedSig = 0x1111222233334444ull;
			Assert::IsFalse(chain.MarkRuntimeFailures(&unrelatedSig, 1),
				L"F58 negative control: unrelated disabled hook must not trigger failure");
			Assert::IsTrue(chain.LoadFailures().empty());

			// Positive proof: disabling this chain's hook signature triggers failure and records the rule name.
			const uint64_t ownedSig = kOwnedHook.signature;
			Assert::IsTrue(chain.MarkRuntimeFailures(&ownedSig, 1),
				L"F58: disabled hook belonging to chain must return true");
			const std::vector<std::string> failures = chain.LoadFailures();
			Assert::IsFalse(failures.empty(), L"F58: LoadFailures() must name the disabled hook");
			Assert::AreEqual(std::string("f58_probe_hook"), failures.front());

			// Second report for the same already-latched signature returns false (no repeat spam).
			Assert::IsFalse(chain.MarkRuntimeFailures(&ownedSig, 1));
			(void)destroyed;
		}

		// F61: DiagnosticsAdapter RecordRendererFrame and RecordPresented populate DiagnosticHistory records accurately.
		TEST_METHOD(P1_F61_DiagnosticsAdapterRecordsDroppedAndPresentedFrames)
		{
			auto recorder = std::make_unique<DiagnosticHistory::Recorder>();
			// Negative control: fresh recorder starts empty.
			Assert::IsTrue(recorder->frames.Snapshot().empty());

			VpDiagnostics::RecordRendererFrame(
				DiagnosticHistory::StageDropped,
				42u,
				123456,
				3u,
				2u,
				7u,
				9u,
				0u,
				999000,
				*recorder);

			VpDiagnostics::PresentedFacts pf;
			pf.swapEndQpc = 1005000;
			pf.callbackQpc = 1000000;
			pf.qpcFrequency = 1000000; // 1 tick = 1 us -> latency = 5 ms
			pf.counter = 43u;
			pf.sourceTimestamp = 223456;
			pf.queueDepth = 2u;
			pf.renderMs = 3.5;
			pf.width = 3840;
			pf.height = 2160;
			pf.vectorsValid = true;
			pf.hdr = true;
			pf.rendererGeneration = 9u;
			VpDiagnostics::RecordPresented(pf, *recorder);

			const auto snap = recorder->frames.Snapshot();
			Assert::AreEqual(size_t(2), snap.size());
			const auto& drop = snap[0].record;
			Assert::AreEqual(uint32_t(DiagnosticHistory::StageDropped), drop.stage);
			Assert::AreEqual(uint64_t(42u), drop.counter);
			Assert::AreEqual(uint32_t(3u), drop.queueDepth);
			Assert::AreEqual(uint32_t(2u), drop.holdReason);
			Assert::AreEqual(uint64_t(7u), drop.droppedTotal);

			const auto& pres = snap[1].record;
			Assert::AreEqual(uint32_t(DiagnosticHistory::StagePresented), pres.stage);
			Assert::AreEqual(uint64_t(43u), pres.counter);
			Assert::AreEqual(uint32_t(3840u), pres.width);
			Assert::AreEqual(uint32_t(2160u), pres.height);
			Assert::IsTrue((pres.flags & DiagnosticHistory::FlagVectorsValid) != 0u);
			Assert::IsTrue((pres.flags & DiagnosticHistory::FlagHdr) != 0u);
			Assert::AreEqual(5.0f, pres.latencyMs, 1e-3f);
		}

		// F164: DvHostStage::OnTunnelState raises "Dolby Vision source range" for invalid range and
		// "Dolby Vision scene metadata" for missing L1, does NOT raise on valid limited-range DM,
		// does NOT double up with "DV metadata" or black-frame notice, clears on recovery and tunnel end;
		// plus CalibrationLutDropped raises "calibration LUT".
		TEST_METHOD(P1_F164_DvSourceRangeAndSceneMetadataNonDoublingAndLutDropped)
		{
			std::map<std::string, std::string> engaged;
			CustomHookChain::Loader loader;
			loader.read = [](const std::string&, std::string&, std::string&) { return false; };
			loader.parse = [](const std::string&) -> const pl_hook* { return nullptr; };
			loader.destroy = [](const pl_hook*&) {};
			DvHostStage stage(
				loader,
				[&](const char* id, const std::string& reason) { engaged[id] = reason; },
				[&](const char* id) { engaged.erase(id); });

			auto makeValidDm = []() {
				VpvDolbyVisionMetadata dm;
				dm.valid = true;
				dm.sourceMinPq = 64;
				dm.sourceMaxPq = 3079; // valid limited-range PQ metadata
				dm.hasSceneMetadata = true;
				dm.sceneMinPq = 100;
				dm.sceneAvgPq = 1500;
				dm.sceneMaxPq = 2800;
				return dm;
			};

			// 1. Valid limited-range DM + L1: neither F164 notice engaged.
			VpvDolbyVisionMetadata validDm = makeValidDm();
			stage.OnTunnelState(true, &validDm, false);
			Assert::IsTrue(engaged.find("Dolby Vision source range") == engaged.end(),
				L"F164: valid limited DM must NOT raise source range fallback");
			Assert::IsTrue(engaged.find("Dolby Vision scene metadata") == engaged.end(),
				L"F164: valid L1 DM must NOT raise scene metadata fallback");

			// 2. Invalid source range (max <= min) + missing L1: both raised.
			VpvDolbyVisionMetadata badDm = makeValidDm();
			badDm.sourceMinPq = 2000;
			badDm.sourceMaxPq = 1000;
			badDm.hasSceneMetadata = false;
			stage.OnTunnelState(true, &badDm, false);
			Assert::IsTrue(engaged.find("Dolby Vision source range") != engaged.end(),
				L"F164: invalid source range must raise Dolby Vision source range");
			Assert::IsTrue(engaged.find("Dolby Vision scene metadata") != engaged.end(),
				L"F164: missing L1 must raise Dolby Vision scene metadata");

			// 3. Non-doubling with "DV metadata" (held/reused DM): both F164 notices cleared.
			VpvDolbyVisionMetadata heldDm = badDm;
			heldDm.reusedPreviousDm = true;
			heldDm.dmHoldPhase = static_cast<uint8_t>(DvMetadataHold::Phase::Held);
			stage.OnTunnelState(true, &heldDm, false);
			Assert::IsTrue(engaged.find("DV metadata") != engaged.end(),
				L"F164 fixture: reused DM engages DV metadata");
			Assert::IsTrue(engaged.find("Dolby Vision source range") == engaged.end(),
				L"F164: must NOT double up source range with DV metadata");
			Assert::IsTrue(engaged.find("Dolby Vision scene metadata") == engaged.end(),
				L"F164: must NOT double up scene metadata with DV metadata");

			// 4. Non-doubling with black frame ("Dolby Vision metadata").
			VpvDolbyVisionMetadata blackDm = badDm;
			blackDm.requiresBlackFrame = true;
			stage.OnTunnelState(true, &blackDm, false);
			Assert::IsTrue(engaged.find("Dolby Vision source range") == engaged.end(),
				L"F164: must NOT double up source range with black-frame fallback");
			Assert::IsTrue(engaged.find("Dolby Vision scene metadata") == engaged.end(),
				L"F164: must NOT double up scene metadata with black-frame fallback");

			// 5. Recovery clears both.
			stage.OnTunnelState(true, &badDm, false);
			Assert::IsTrue(engaged.find("Dolby Vision source range") != engaged.end());
			stage.OnTunnelState(true, &validDm, false);
			Assert::IsTrue(engaged.find("Dolby Vision source range") == engaged.end(),
				L"F164: valid recovery must clear source range fallback");
			Assert::IsTrue(engaged.find("Dolby Vision scene metadata") == engaged.end(),
				L"F164: valid recovery must clear scene metadata fallback");

			// 6. Tunnel end clears both.
			stage.OnTunnelState(true, &badDm, false);
			Assert::IsTrue(engaged.find("Dolby Vision scene metadata") != engaged.end());
			stage.OnTunnelState(false, nullptr, false);
			Assert::IsTrue(engaged.find("Dolby Vision source range") == engaged.end(),
				L"F164: tunnel end must clear source range fallback");
			Assert::IsTrue(engaged.find("Dolby Vision scene metadata") == engaged.end(),
				L"F164: tunnel end must clear scene metadata fallback");

			// 7. Calibration LUT dropped raises "calibration LUT" with filename.
			const FallbackCatalog::Decision lutDrop = FallbackCatalog::CalibrationLutDropped(true, "living_room.cube");
			Assert::IsTrue(lutDrop.engaged);
			Assert::AreEqual(std::string("calibration LUT"), lutDrop.id);
			Assert::IsTrue(lutDrop.reason.find("living_room.cube") != std::string::npos);
			Assert::IsFalse(FallbackCatalog::CalibrationLutDropped(false, "living_room.cube").engaged);
		}

		// Batch 2A / Audit Part 1 Item 7 (F3): Force one fallback through FallbackCatalog +
		// FallbackStatus::Registry, prove status heading, module round-trip, Ctrl+I row, and
		// ActiveShaders()-style "FB: " line all carry it; release clears every line; Original
		// pathway emits zero fallback lines even while the registry holds an engaged entry.
		// NOTE: Vpv::Renderer::ActiveShaders() lives only inside the renderer DLLs with no
		// ForTest export in b61b9a3b1; this test exercises the shared Lib registry, catalog,
		// pathway latch, and StatusText builders (see handoff note for live DLL export).
		TEST_METHOD(Batch2a_F3_FallbackLinePresentInStatusAndGoneAfterRecoveryOrOriginal)
		{
			struct RunningPathwayGuard
			{
				int prev = Vpv::RunningPathway::Value().load(std::memory_order_acquire);
				~RunningPathwayGuard() { Vpv::RunningPathway::SetForTesting(prev); }
			} pathwayGuard;

			// Replace test-local formatter lambda with real production FallbackStatus::FormatActiveShaderLines.
			auto formatActiveShaderFallbackLines = [](const FallbackStatus::Registry& reg) -> std::vector<std::string>
			{
				if (Vpv::RunningPathway::Original())
					return std::vector<std::string>();
				return FallbackStatus::FormatActiveShaderLines(reg.Entries());
			};

			auto formatStatusFallbacksHeading = [](const FallbackStatus::Registry& reg) -> std::string
			{
				if (Vpv::RunningPathway::Original())
					return std::string();
				return reg.Heading();
			};

			FallbackStatus::Registry registry;
			Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kVpv);

			// 0. Baseline (nothing engaged): "none" heading, zero FB: lines.
			Assert::IsTrue(registry.Entries().empty());
			Assert::AreEqual(std::string("Fallbacks engaged: none"), registry.Heading());
			Assert::IsTrue(formatActiveShaderFallbackLines(registry).empty());

			// 1. Force one fallback via real FallbackCatalog decision (VP deband failed).
			const FallbackCatalog::Decision engaged = FallbackCatalog::VpDeband(
				true, false, true, true, false, "forced-f3-test", false);
			Assert::IsTrue(engaged.engaged, L"F3: FallbackCatalog::VpDeband must engage on VP failure");
			Assert::IsTrue(registry.Engage(engaged.id, engaged.reason),
				L"F3: Registry::Engage must report state change");

			const std::vector<std::string> linesWhenEngaged = formatActiveShaderFallbackLines(registry);
			Assert::AreEqual(size_t(1), linesWhenEngaged.size(),
				L"F3: engaged fallback must emit one FB: line on VP-V pathway");
			Assert::IsTrue(linesWhenEngaged[0].find("FB: vp deband") == 0u &&
				linesWhenEngaged[0].find("forced-f3-test") != std::string::npos,
				L"F3: FB: line must include fallback id and reason");

			const std::string headingEngaged = formatStatusFallbacksHeading(registry);
			Assert::IsTrue(headingEngaged.find("vp deband") != std::string::npos &&
				headingEngaged.find("forced-f3-test") != std::string::npos,
				L"F3: Fallbacks engaged heading must name the engaged fallback");

			RendererLines<char> modLines;
			modLines.fallbacks.Set(true, headingEngaged);
			const RendererLines<char> roundTrip = ReadRendererModule(ComposeRendererModule(modLines));
			Assert::IsTrue(roundTrip.fallbacks.known && roundTrip.fallbacks.text == headingEngaged);

			CtrlILines<char> ctrlI;
			ctrlI.fallbacks = roundTrip.fallbacks.text;
			const CtrlIRows<char> rows = BuildCtrlIRows(ctrlI);
			Assert::AreEqual(size_t(1), rows.afterShaders.size());
			Assert::IsTrue(FormatRow(rows.afterShaders[0]).find("vp deband") != std::string::npos);

			// 2. Recovery (release fallback): FB: line GONE, heading returns to "none".
			const FallbackCatalog::Decision released = FallbackCatalog::VpDeband(
				true, true, true, false, false, "", false);
			Assert::IsFalse(released.engaged);
			Assert::IsTrue(registry.Release(released.id),
				L"F3: Registry::Release must report state change");
			Assert::IsTrue(registry.Entries().empty());
			Assert::IsTrue(formatActiveShaderFallbackLines(registry).empty(),
				L"F3: FB: line must be gone after recovery");
			Assert::AreEqual(std::string("Fallbacks engaged: none"), formatStatusFallbacksHeading(registry));

			// 3. Re-engage, then switch to Original pathway: FB: line and heading are GONE.
			Assert::IsTrue(registry.Engage(engaged.id, engaged.reason));
			Assert::AreEqual(size_t(1), formatActiveShaderFallbackLines(registry).size(),
				L"F3 negative control: re-engaged fallback must appear again on VP-V pathway");
			Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kOriginal);
			Assert::IsTrue(formatActiveShaderFallbackLines(registry).empty(),
				L"F3: Original pathway must emit zero FB: fallback lines");
			Assert::IsTrue(formatStatusFallbacksHeading(registry).empty(),
				L"F3: Original pathway must suppress Fallbacks engaged status line");
		}
	};
}
