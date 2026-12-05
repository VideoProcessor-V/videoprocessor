// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// S-3f b (lead 17 MUST-1; owner 2026-11-15: the default lives in VP-V code): the report key's default
// global action (src/VP-V/gui/ShortcutObserverStatus.h), driven by the existing one-call
// DialogExtension::OnTimer() tick, and its "global shortcuts" Fallbacks entry added to the poll's
// Fallbacks line by VpvGui::WithHostFallbacks (VpStatusAdapter.h).
//   wanted + failed -> one entry, one notice; Original pathway -> no entry; running -> no entry.
// The hook itself is a fake here (the real low-level keyboard hook is GUI-only).
#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/gui/ShortcutObserverStatus.h>
#include <VP-V/gui/VpStatusAdapter.h>
#include <VP-V/tests/support/UniqueTempPath.h>

#include <cstring>
#include <fstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace ShortcutObserverStatusTest
{
	namespace
	{
		// The VP-V default in force: global_actions absent in a VP-V pathway, global_hotkeys and
		// foreground_only off, the report key on Ctrl+Alt+D.
		ShortcutObserverStatus::Facts DefaultWanted()
		{
			ShortcutObserverStatus::Facts facts;
			facts.defaultApplies = true;
			facts.keyBound = true;
			facts.modifiers = static_cast<unsigned char>(FCONTROL | FALT);
			facts.key = 'D';
			return facts;
		}

		// The hook as the extension sees it: Start succeeds when `startWorks`; Running follows it.
		class FakeObserver : public ShortcutObserverStatus::IObserver
		{
		public:
			bool startWorks = false;
			bool running = false;
			int starts = 0;
			ShortcutObserverStatus::Plan started;

			bool Start(const ShortcutObserverStatus::Plan& plan) override
			{
				++starts;
				started = plan;
				running = startWorks;
				return running;
			}
			void Stop() override { running = false; }
			bool Running() const override { return running; }
		};

		// One registered extension for the test; the registry is cleared before and after. `facts` is
		// what the configuration says at the next tick; `readable` false = it cannot be read then.
		struct Registered
		{
			std::string note;
			int reads = 0;
			bool readable = true;
			ShortcutObserverStatus::Facts facts;
			FakeObserver observer;
			ShortcutObserverStatus::Extension extension;

			explicit Registered(const ShortcutObserverStatus::Facts& initial)
				: facts(initial),
				  extension([this](ShortcutObserverStatus::Facts& out) { ++reads; out = facts; return readable; },
					  observer, note)
			{
				DialogExtension::ResetForTesting();
				DialogExtension::Register(&extension);
			}
			~Registered() { DialogExtension::ResetForTesting(); }
		};

		std::string Heading(const VpvGui::Snapshot& snapshot)
		{
			return VpvGui::FallbacksHeading(snapshot);
		}

		// A configuration file with `text`, read fresh (not from the cache) the way the dialog reads one.
		ConfigFile LoadText(const std::string& text)
		{
			VpvTestSupport::ScopedTempFile tempFile(
				VpvTestSupport::UniqueTempPath("vp-shortcut-observer-status", ".cfg"));
			{
				std::ofstream file(tempFile.path, std::ios::binary | std::ios::trunc);
				file << text;
			}
			ConfigFile config;
			Assert::IsTrue(config.Load(tempFile.path, ConfigFile::ReadPolicy::Fresh));
			return config;
		}
	}

	TEST_CLASS(ShortcutObserverStatusTests)
	{
	public:
		TEST_METHOD(WantedAndFailedGivesOneEntryAndOneNotice)
		{
			Registered r(DefaultWanted());   // the fake hook does not start
			FallbackStatus::Notices notices;
			int noticesShown = 0;
			for (int tick = 0; tick < 3; ++tick)
			{
				DialogExtension::OnTimer();
				Assert::AreEqual(std::string(ShortcutObserverStatus::kNote), r.note);
				const std::string heading = Heading(VpvGui::WithHostFallbacks(VpvGui::Snapshot(), r.note));
				const std::vector<std::string> ids = FallbackStatus::Ids(heading);
				Assert::AreEqual(size_t(1), ids.size());
				Assert::AreEqual(std::string(ShortcutObserverStatus::kId), ids[0]);
				Assert::AreEqual(std::string("Fallbacks engaged: global shortcuts (") + ShortcutObserverStatus::kNote + ")", heading);
				noticesShown += static_cast<int>(notices.Take(heading).size());
			}
			Assert::AreEqual(1, noticesShown);
			Assert::AreEqual(3, r.reads);             // read every tick: both pathway and [shortcuts] keys are evaluated live (Owner Option A, 498741102)
			Assert::AreEqual(1, r.observer.starts);   // started once: the plan did not change
		}

		TEST_METHOD(EntryIsAddedAfterTheRendererFallbacks)
		{
			Registered r(DefaultWanted());
			DialogExtension::OnTimer();
			VpvGui::Snapshot snapshot;
			snapshot.rendererPresent = true;
			snapshot.vp.fallbacks.Set(true, L"Fallbacks engaged: render-ahead (off: no statistics)");
			const std::string heading = Heading(VpvGui::WithHostFallbacks(snapshot, r.note));
			const std::vector<std::string> ids = FallbackStatus::Ids(heading);
			Assert::AreEqual(size_t(2), ids.size());
			Assert::AreEqual(std::string("render-ahead"), ids[0]);
			Assert::AreEqual(std::string(ShortcutObserverStatus::kId), ids[1]);
		}

		TEST_METHOD(OriginalPathwayGivesNoEntry)
		{
			ShortcutObserverStatus::Facts original = DefaultWanted();
			original.defaultApplies = false;   // GlobalActionsForConfig: no default in the Original pathway
			Registered r(original);
			FallbackStatus::Notices notices;
			DialogExtension::OnTimer();
			Assert::IsTrue(r.note.empty());
			Assert::AreEqual(0, r.observer.starts);   // no default global hook in the Original pathway
			VpvGui::Snapshot snapshot;
			const VpvGui::Snapshot shown = VpvGui::WithHostFallbacks(snapshot, r.note);
			Assert::IsFalse(shown.vp.fallbacks.known);
			Assert::IsTrue(Heading(shown).empty());
			Assert::AreEqual(size_t(0), notices.Take(Heading(shown)).size());
		}

		TEST_METHOD(RunningObserverGivesNoEntry)
		{
			Registered r(DefaultWanted());
			r.observer.startWorks = true;
			DialogExtension::OnTimer();
			Assert::IsTrue(r.observer.running);
			Assert::IsTrue(r.note.empty());
			VpvGui::Snapshot snapshot;
			snapshot.rendererPresent = true;
			snapshot.vp.fallbacks.Set(true, L"Fallbacks engaged: none");
			Assert::AreEqual(std::string("Fallbacks engaged: none"), Heading(VpvGui::WithHostFallbacks(snapshot, r.note)));
		}

		TEST_METHOD(EntryClearsWhenTheObserverRuns)
		{
			Registered r(DefaultWanted());
			DialogExtension::OnTimer();
			Assert::IsFalse(r.note.empty());
			r.observer.running = true;   // the hook runs after all
			DialogExtension::OnTimer();
			Assert::IsTrue(r.note.empty());
		}

		TEST_METHOD(BillsConfigOnlyObserverAndNoGlobalKeysGiveNoEntry)
		{
			// [shortcuts] foreground_only: keys act only while VP has focus (Bill's config-only observer).
			ShortcutObserverStatus::Facts configOnly = DefaultWanted();
			configOnly.foregroundOnly = true;
			Assert::IsFalse(ShortcutObserverStatus::Decide(configOnly).wanted);
			Assert::IsTrue(ShortcutObserverStatus::Note(ShortcutObserverStatus::Decide(configOnly).wanted, false).empty());
			// An explicit global_actions value (here none): the list is the user's and the dialog's.
			ShortcutObserverStatus::Facts none = DefaultWanted();
			none.defaultApplies = false;
			Assert::IsTrue(ShortcutObserverStatus::Note(ShortcutObserverStatus::Decide(none).wanted, false).empty());
			// global_hotkeys on: the dialog's own observer makes every binding global, so the VP-V hook stands
			// down (that observer's state needs a seam payload: log-only, as at integ ab32bc33b).
			ShortcutObserverStatus::Facts hotkeys = DefaultWanted();
			hotkeys.globalHotkeys = true;
			Assert::IsFalse(ShortcutObserverStatus::Decide(hotkeys).wanted);
			Assert::IsTrue(ShortcutObserverStatus::Note(ShortcutObserverStatus::Decide(hotkeys).wanted, false).empty());
		}

		TEST_METHOD(OnTimerWithoutFactsStillReachesOnTimer)
		{
			// The seam's one-call OnTimer() is the extension's only input: it reads its facts itself.
			Registered r((ShortcutObserverStatus::Facts()));   // nothing wanted
			DialogExtension::OnTimer();
			Assert::AreEqual(1, r.reads);   // OnTimer() reached the extension (lead 18 SHOULD-B)
			Assert::IsTrue(r.note.empty());
		}

		// The facts from a real configuration file, through the shared readers.
		TEST_METHOD(FactsFromAConfigurationFile)
		{
			using ShortcutObserverStatus::FromConfig;
			// global_actions absent in a VP-V pathway: the default applies, on Ctrl+Alt+D.
			ShortcutObserverStatus::Facts facts = FromConfig(LoadText("[shortcuts]\nshow_profiles: Ctrl+P\n"));
			Assert::IsTrue(facts.defaultApplies);
			Assert::IsFalse(facts.globalHotkeys);
			Assert::IsFalse(facts.foregroundOnly);
			Assert::IsTrue(facts.keyBound);
			Assert::AreEqual(static_cast<int>(FCONTROL | FALT), static_cast<int>(facts.modifiers));
			Assert::AreEqual(static_cast<int>('D'), static_cast<int>(facts.key));
			Assert::IsTrue(ShortcutObserverStatus::Decide(facts).wanted);
			// An explicit value, even empty, is the user's (the dialog's own observer serves it).
			Assert::IsFalse(FromConfig(LoadText("[shortcuts]\nglobal_actions:\n")).defaultApplies);
			Assert::IsFalse(FromConfig(LoadText("[shortcuts]\nglobal_actions: config_editor\n")).defaultApplies);
			Assert::IsFalse(FromConfig(LoadText("[shortcuts]\nglobal_actions: state_report\n")).defaultApplies,
				L"listed explicitly: the dialog's observer serves it");
			// The Original pathway: no default, the value read as the renderer reads it (NormalizeName).
			Assert::IsFalse(FromConfig(LoadText("[vpv]\npipeline_original_pathway: on\n")).defaultApplies);
			Assert::IsFalse(FromConfig(LoadText("[vpv]\npipeline_original_pathway: -on\n")).defaultApplies,
				L"SHOULD-C: NormalizeName reads -on as on");
			Assert::IsTrue(FromConfig(LoadText("[vpv]\npipeline_original_pathway: off\n")).defaultApplies);
			// The switches the default depends on; an unreadable value is off, as the dialog reads it.
			Assert::IsTrue(FromConfig(LoadText("[shortcuts]\nglobal_hotkeys: true\n")).globalHotkeys);
			Assert::IsFalse(FromConfig(LoadText("[shortcuts]\nglobal_hotkeys: maybe\n")).globalHotkeys);
			Assert::IsTrue(FromConfig(LoadText("[shortcuts]\nforeground_only: yes\n")).foregroundOnly);
			// The report key's chord.
			Assert::IsFalse(FromConfig(LoadText("[shortcuts]\nstate_report:\n")).keyBound, L"empty: no report key");
			facts = FromConfig(LoadText("[shortcuts]\nstate_report: Ctrl+Shift+F9\n"));
			Assert::IsTrue(facts.keyBound);
			Assert::AreEqual(static_cast<int>(FCONTROL | FSHIFT), static_cast<int>(facts.modifiers));
			Assert::AreEqual(static_cast<int>(VK_F9), static_cast<int>(facts.key));
			facts = FromConfig(LoadText("[shortcuts]\nstate_report: Hyper+Q\n"));
			Assert::IsTrue(facts.keyBound, L"does not parse: the dialog binds the compiled default");
			Assert::AreEqual(static_cast<int>(FCONTROL | FALT), static_cast<int>(facts.modifiers));
			Assert::AreEqual(static_cast<int>('D'), static_cast<int>(facts.key));
		}

		TEST_METHOD(PlanFollowsTheFacts)
		{
			const ShortcutObserverStatus::Plan plan = ShortcutObserverStatus::Decide(DefaultWanted());
			Assert::IsTrue(plan.wanted);
			Assert::AreEqual(static_cast<int>(FCONTROL | FALT), static_cast<int>(plan.modifiers));
			Assert::AreEqual(static_cast<int>('D'), static_cast<int>(plan.key));
			ShortcutObserverStatus::Facts unbound = DefaultWanted();
			unbound.keyBound = false;   // [shortcuts] state_report empty: no report key at all
			Assert::IsFalse(ShortcutObserverStatus::Decide(unbound).wanted);
			Assert::IsTrue(ShortcutObserverStatus::Decide(unbound) == ShortcutObserverStatus::Plan());
			ShortcutObserverStatus::Facts otherChord = DefaultWanted();
			otherChord.key = VK_F9;
			Assert::IsTrue(ShortcutObserverStatus::Decide(otherChord) != plan);
		}

		// The hook's key rules are ConfigurationLiveApply's: AltGr is not Ctrl+Alt, VP or Config in front
		// keeps the key, and the key is never taken (dispatch and pass).
		TEST_METHOD(TheHookKeyRulesAreTheSharedOnes)
		{
			const ShortcutObserverStatus::Plan plan = ShortcutObserverStatus::Decide(DefaultWanted());   // Ctrl+Alt+D
			// virtual key, control, leftAlt, rightAlt, shift
			Assert::IsTrue(ShortcutObserverStatus::Matches(plan, 'D', true, true, false, false));
			Assert::IsTrue(ShortcutObserverStatus::Matches(plan, 'D', true, true, true, false), L"both Alt keys held");
			Assert::IsFalse(ShortcutObserverStatus::Matches(plan, 'D', true, false, true, false), L"AltGr+D types a character");
			Assert::IsFalse(ShortcutObserverStatus::Matches(plan, 'D', true, true, false, true), L"Ctrl+Alt+Shift+D is another chord");
			Assert::IsFalse(ShortcutObserverStatus::Matches(plan, 'E', true, true, false, false));
			Assert::IsFalse(ShortcutObserverStatus::Matches(ShortcutObserverStatus::Plan(), 'D', true, true, false, false),
				L"nothing wanted: nothing matches");
			// vpForeground, configurationForeground
			Assert::IsTrue(ShortcutObserverStatus::Dispatches(false, false), L"another application in front: report");
			Assert::IsFalse(ShortcutObserverStatus::Dispatches(true, false), L"VP in front: its own keys handle it");
			Assert::IsFalse(ShortcutObserverStatus::Dispatches(false, true), L"Config in front: the key is Config's");
		}

		TEST_METHOD(APlanChangeRestartsTheHook)
		{
			Registered r(DefaultWanted());
			r.observer.startWorks = true;
			DialogExtension::OnTimer();
			Assert::AreEqual(1, r.observer.starts);
			DialogExtension::OnTimer();
			Assert::AreEqual(1, r.observer.starts, L"same plan: the hook keeps running");
			// An explicit global_actions value arrives (Config Apply): the list is the dialog's now.
			r.facts.defaultApplies = false;
			DialogExtension::OnTimer();
			Assert::IsFalse(r.observer.running, L"the explicit value wins within a tick");
			Assert::AreEqual(1, r.observer.starts);
			Assert::IsTrue(r.note.empty());
			// The key is removed again: the default is back.
			r.facts.defaultApplies = true;
			DialogExtension::OnTimer();
			Assert::IsTrue(r.observer.running);
			Assert::AreEqual(2, r.observer.starts);
			// A new chord for the report key: the hook restarts on it.
			r.facts.modifiers = static_cast<unsigned char>(FCONTROL | FSHIFT);
			r.facts.key = VK_F9;
			DialogExtension::OnTimer();
			Assert::AreEqual(3, r.observer.starts);
			Assert::AreEqual(static_cast<int>(FCONTROL | FSHIFT), static_cast<int>(r.observer.started.modifiers));
			Assert::AreEqual(static_cast<int>(VK_F9), static_cast<int>(r.observer.started.key));
			Assert::IsTrue(r.extension.PlanInForce() == r.observer.started);
			// An explicit empty value (none): stopped at once.
			r.facts.defaultApplies = false;
			DialogExtension::OnTimer();
			Assert::IsFalse(r.observer.running);
			Assert::IsFalse(r.extension.PlanInForce().wanted);
			Assert::IsTrue(r.note.empty());
		}

		TEST_METHOD(AnUnreadableConfigurationKeepsThePlanInForce)
		{
			Registered r(DefaultWanted());
			r.readable = false;   // not readable yet: nothing is wanted, nothing starts
			DialogExtension::OnTimer();
			Assert::AreEqual(0, r.observer.starts);
			Assert::IsTrue(r.note.empty());
			r.readable = true;
			r.observer.startWorks = true;
			DialogExtension::OnTimer();
			Assert::AreEqual(1, r.observer.starts);
			// The file cannot be read for a moment (being replaced): the hook keeps the plan in force.
			r.readable = false;
			r.facts.defaultApplies = false;
			DialogExtension::OnTimer();
			Assert::IsTrue(r.observer.running);
			Assert::AreEqual(1, r.observer.starts);
			Assert::IsTrue(r.extension.PlanInForce().wanted);
		}

		// Owner Option A (498741102): the executable's reader (FileFactsReader) evaluates both
		// pipeline_original_pathway and [shortcuts] on every tick so live VP-V <-> Original switches
		// stop/start the VP-V default report-key hook immediately with zero Original-pathway leak.
		// SW-CONFIGGUI item 4 (S06 N6): renamed from ThePathwayInForceIsReadOnce, which said the opposite of what it checks.
		TEST_METHOD(ThePathwayInForceFollowsLiveConfig)
		{
			std::string text = "[shortcuts]\nshow_profiles: Ctrl+P\n";   // a VP-V pathway, global_actions absent
			bool readable = false;
			ShortcutObserverStatus::FileFactsReader read([&](ConfigFile& config)
				{
					if (!readable)
						return false;
					config = LoadText(text);
					return true;
				});
			ShortcutObserverStatus::Facts facts;
			Assert::IsFalse(read(facts), L"not readable: no facts");
			readable = true;
			Assert::IsTrue(read(facts));
			Assert::IsTrue(facts.defaultApplies, L"VP-V pathway with absent global_actions applies default");
			// Live switch VP-V -> Original takes effect immediately (zero Original-pathway hook leak).
			text = "[vpv]\npipeline_original_pathway: on\n";
			Assert::IsTrue(read(facts));
			Assert::IsFalse(facts.defaultApplies, L"498741102: live switch to Original disables VP-V default immediately");
			// Live switch Original -> VP-V restores the default immediately.
			text = "[vpv]\npipeline_original_pathway: off\n";
			Assert::IsTrue(read(facts));
			Assert::IsTrue(facts.defaultApplies, L"498741102: live switch back to VP-V restores default immediately");
			// Negative control: an explicit [shortcuts] global_actions overrides the VP-V pathway default.
			text = "[vpv]\npipeline_original_pathway: off\n[shortcuts]\nglobal_actions:\n";
			Assert::IsTrue(read(facts));
			Assert::IsFalse(facts.defaultApplies, L"explicit empty global_actions still wins over VP-V default");
			// Cold start in Original gets no default hook; live switch to VP-V enables it; back to Original stops it.
			text = "[vpv]\npipeline_original_pathway: on\n";
			ShortcutObserverStatus::FileFactsReader liveReader([&](ConfigFile& config)
				{
					config = LoadText(text);
					return true;
				});
			FakeObserver observer;
			observer.startWorks = true;
			std::string note;
			ShortcutObserverStatus::Extension ext(liveReader, observer, note);
			ext.OnTimer();
			Assert::IsFalse(observer.running, L"cold Original start never starts VP-V hook");
			Assert::AreEqual(0, observer.starts);
			Assert::IsTrue(note.empty());
			text = "[vpv]\npipeline_original_pathway: off\n";
			ext.OnTimer();
			Assert::IsTrue(observer.running, L"live switch Original -> VP-V starts VP-V hook on next tick");
			Assert::AreEqual(1, observer.starts);
			text = "[vpv]\npipeline_original_pathway: on\n";
			ext.OnTimer();
			Assert::IsFalse(observer.running, L"live switch VP-V -> Original stops VP-V hook on next tick");
			Assert::AreEqual(1, observer.starts);
			Assert::IsTrue(note.empty());
			// FromConfig: the two-argument form takes the explicit pathway argument, the one-argument form the file's own.
			Assert::IsTrue(ShortcutObserverStatus::FromConfig(LoadText("[vpv]\npipeline_original_pathway: on\n"), false).defaultApplies);
			Assert::IsFalse(ShortcutObserverStatus::FromConfig(LoadText("[shortcuts]\nshow_profiles: Ctrl+P\n"), true).defaultApplies);
			Assert::IsFalse(ShortcutObserverStatus::FromConfig(LoadText("[vpv]\npipeline_original_pathway: on\n")).defaultApplies);
		}

		// GEM-041: a bare press of the plan's key (e.g. 'D' without Ctrl+Alt) must never latch keyDown,
		// while a matched chord dispatches once and ignores auto-repeat until key-up.
		TEST_METHOD(BareKeyDoesNotLatchAndMatchedChordAutoRepeatsOnce)
		{
			const ShortcutObserverStatus::Plan plan = ShortcutObserverStatus::Decide(DefaultWanted());   // Ctrl+Alt+D
			bool keyDown = false;
			// Bare 'D' key-down: must not dispatch and must not latch keyDown.
			Assert::IsFalse(ShortcutObserverStatus::HandleKeyEvent(plan, keyDown, 'D', true, false, false, false, false, false));
			Assert::IsFalse(keyDown, L"bare 'D' must not latch keyDown");
			// Ctrl+Alt+D while 'D' was never released (or right after): dispatches and latches keyDown.
			Assert::IsTrue(ShortcutObserverStatus::HandleKeyEvent(plan, keyDown, 'D', true, false, true, true, false, false));
			Assert::IsTrue(keyDown, L"matched chord latches keyDown");
			// Auto-repeat while held: suppressed.
			Assert::IsFalse(ShortcutObserverStatus::HandleKeyEvent(plan, keyDown, 'D', true, false, true, true, false, false));
			// Key-up clears the latch; next matched press dispatches again.
			Assert::IsFalse(ShortcutObserverStatus::HandleKeyEvent(plan, keyDown, 'D', false, true, true, true, false, false));
			Assert::IsFalse(keyDown);
			Assert::IsTrue(ShortcutObserverStatus::HandleKeyEvent(plan, keyDown, 'D', true, false, true, true, false, false));
		}

		// GEM-041: when the hook is wanted but failed to start, OnTimer retries with a back-off
		// every kRetryIntervalTicks ticks and clears the fallback note once Start succeeds.
		TEST_METHOD(FailedStartRetriesWithBackOffAndClearsNote)
		{
			Registered r(DefaultWanted());   // startWorks = false initially
			DialogExtension::OnTimer();      // tick 0: initial Start attempt fails
			Assert::AreEqual(1, r.observer.starts);
			Assert::AreEqual(std::string(ShortcutObserverStatus::kNote), r.note);
			for (int i = 1; i < ShortcutObserverStatus::Extension::kRetryIntervalTicks; ++i)
			{
				DialogExtension::OnTimer();
				Assert::AreEqual(1, r.observer.starts, L"no retry before back-off interval elapses");
			}
			r.observer.startWorks = true;
			DialogExtension::OnTimer();      // back-off tick: retries and succeeds
			Assert::AreEqual(2, r.observer.starts);
			Assert::IsTrue(r.observer.running);
			Assert::IsTrue(r.note.empty(), L"fallback note clears once retry succeeds");
		}

		// SW-CONFIGGUI item 3 (T-20): two WH_KEYBOARD_LL hooks exist - the dialog's observer
		// (VpvShortcutHook.cpp GlobalShortcutObserver, started by DialogShortcuts::StartObserverForDialog) and the
		// report key's default hook (ShortcutObserverStatus.cpp, wanted per ShortcutObserverStatus::Decide). For every
		// global_hotkeys state (absent, false, true), with an explicit global_actions list and with foreground_only, EXACTLY
		// ONE of them observes the report key: never both (a double report), never neither (the default lost).
		// Facts come from real configuration text through FromConfig. The dialog's choice is not reachable from a test
		// (it lives inside StartObserverForDialog in the GUI executable); DialogObserverWatchesReportKey restates its
		// selection rule (observed = sameProcessOnly ? config_editor : enableAll && (global_hotkeys || listed)) with the
		// modern interface and the UI shown, the only mode where the dialog's observer can make keys global.
		// Base: passes (the two decisions are mutually exclusive at e25669215; a regression lock for item 3).
		// Negative control: a Decide that ignores global_hotkeys wants the default hook beside the dialog's observer (2).
		TEST_METHOD(ExactlyOneKeyboardHookIsWantedPerGlobalHotkeysState)
		{
			// StartObserverForDialog's selection for the report key's binding (bound, as by default).
			const auto DialogObserverWatchesReportKey = [](bool foregroundOnly, bool globalHotkeys, bool explicitlyListed)
			{
				const bool modernInterface = true;
				const bool hideUi = false;
				const bool enableAll = ConfigurationLiveApply::ShouldEnableBackgroundShortcuts(modernInterface, hideUi, foregroundOnly);
				const bool sameProcessOnly = !enableAll && foregroundOnly;
				// sameProcessOnly observes only the config_editor chord: a hook runs, but not for the report key.
				if (sameProcessOnly)
					return false;
				return enableAll && (globalHotkeys || explicitlyListed);
			};
			const auto DialogObserverRuns = [](bool foregroundOnly, bool globalHotkeys, bool explicitlyListed)
			{
				const bool enableAll = ConfigurationLiveApply::ShouldEnableBackgroundShortcuts(true, false, foregroundOnly);
				const bool sameProcessOnly = !enableAll && foregroundOnly;
				return sameProcessOnly || (enableAll && (globalHotkeys || explicitlyListed));
			};
			struct Case { const char* name; const char* text; bool explicitlyListed; bool reportKeyGlobal; };
			const Case cases[] = {
				{ "global_hotkeys absent", "[shortcuts]\nshow_profiles: Ctrl+P\n", false, true },
				{ "global_hotkeys false", "[shortcuts]\nglobal_hotkeys: false\n", false, true },
				{ "global_hotkeys true", "[shortcuts]\nglobal_hotkeys: true\n", false, true },
				{ "explicit list names state_report", "[shortcuts]\nglobal_actions: state_report\n", true, true },
				{ "explicit empty list", "[shortcuts]\nglobal_actions:\n", false, false },
				{ "foreground_only", "[shortcuts]\nforeground_only: true\n", false, false },
			};
			for (const Case& c : cases)
			{
				const std::wstring name(c.name, c.name + std::strlen(c.name));
				const ShortcutObserverStatus::Facts facts = ShortcutObserverStatus::FromConfig(LoadText(c.text), false);
				const bool vpvHook = ShortcutObserverStatus::Decide(facts).wanted;
				const bool dialogWatches = DialogObserverWatchesReportKey(facts.foregroundOnly, facts.globalHotkeys, c.explicitlyListed);
				const int watching = (vpvHook ? 1 : 0) + (dialogWatches ? 1 : 0);
				Assert::AreEqual(c.reportKeyGlobal ? 1 : 0, watching,
					(L"hooks observing the report key, " + name).c_str());
				const int hooks = (vpvHook ? 1 : 0) + (DialogObserverRuns(facts.foregroundOnly, facts.globalHotkeys, c.explicitlyListed) ? 1 : 0);
				Assert::IsTrue(hooks <= 1, (L"two low-level keyboard hooks wanted at once, " + name).c_str());
			}
			// The cases above reach both owners (the comparison is not vacuous).
			Assert::IsTrue(ShortcutObserverStatus::Decide(ShortcutObserverStatus::FromConfig(LoadText(cases[0].text), false)).wanted,
				L"global_hotkeys absent: the default hook is the one");
			Assert::IsTrue(DialogObserverWatchesReportKey(false, true, false), L"global_hotkeys true: the dialog's observer is the one");
			// Negative control: a Decide mutant that ignores global_hotkeys is caught (two hooks for one key).
			ShortcutObserverStatus::Facts on = ShortcutObserverStatus::FromConfig(LoadText(cases[2].text), false);
			Assert::IsTrue(on.globalHotkeys, L"the fixture reads global_hotkeys true");
			const bool mutantWants = on.defaultApplies && !on.foregroundOnly && on.keyBound;
			const int mutantWatching = (mutantWants ? 1 : 0) + (DialogObserverWatchesReportKey(on.foregroundOnly, on.globalHotkeys, false) ? 1 : 0);
			Assert::AreEqual(2, mutantWatching, L"negative control: a Decide without the global_hotkeys clause wants a second hook");
		}
	};
}
