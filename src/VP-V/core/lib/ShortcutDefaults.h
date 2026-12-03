#pragma once
/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
// VP's compiled [shortcuts] defaults, the one table both the player
// (VideoProcessorDlg's accelerators) and Config (the Shortcuts page and its
// clash check) read (DV input fixes 2026-10-18). Before this the two programs
// each held their own copy, and the raw-capture recorder's default
// (Ctrl+Alt+D) was added to both while the report-a-problem shortcut
// (state_report, feat/state-report) already used it. ShortcutDefaultsTests
// checks that no two defaults (nor a reserved chord below) collide.
//
// Chords use Config's text form (CanonicalizeKeyChord): one key (A-Z, 0-9,
// F1-F24, Esc, Enter) with optional Ctrl, Alt, Shift. An empty chord means
// "no compiled default".
//
// Bug hunt 3 (SH7, owner rule "modifier combinations only", 2026-10-18):
// every compiled default is a Ctrl and/or Alt combination. The bare and
// Shift-only defaults (R, Shift+R, V, Shift+V, F4) moved to modifier
// combinations; a user's explicit [shortcuts] binding is kept as written.
// The one exception is fullscreen_exit = Esc, marked fullscreenFocusOnly: it
// acts only while fullscreen is on and VP itself has the keyboard (its
// fullscreen output, a renderer window in it, or VP's own window - Windows
// can raise the topmost output without moving the foreground to it). That is
// the existing behaviour: keys reach VP only while a VP window is in front.
// In VP's window without fullscreen VP consumes Esc and does nothing, so the
// dialog manager cannot turn it into a close; the background observer never
// sees it unless the user marks it global.
//
// Bug hunt 3 (SH6): no shortcut is global except the one named in
// kDefaultGlobalActions. While another application (MPC-HC, a browser) has
// focus VP acts on - and swallows - no other key, unless the user lists the
// action in [shortcuts] global_actions (or turns global_hotkeys on, which
// marks every binding global). S-3f b (owner decision 2026-11-11 Q4): the
// report-a-problem key (state_report, Ctrl+Alt+D) is the one default global
// action, so a problem can be reported from whatever application has focus.
// The default applies only while [shortcuts] global_actions is ABSENT; an
// explicit (even empty) value is the user's and replaces it. VP-V code applies
// the default (owner 2026-11-15: Bill's file keeps its text): the report key's
// own background hook, src/VP-V/gui/ShortcutObserverStatus.h; the dialog reads
// only an explicit value.
// For MPC file playback, keep VP's keys off
// MPC's own (Alt+Enter, Ctrl+1..4 and Ctrl+I are MPC keys too) or leave
// them non-global.
#include <ConfigFile.h>

#include <array>
#include <cstddef>
#include <cstring>
#include <set>
#include <string>

struct ShortcutDefault
{
	const char* key;            // [shortcuts] key
	const char* chord;          // compiled default ("" = none)
	bool rendererSpecific;      // read from the separate renderer file (legacy layout)
	bool fullscreenFocusOnly = false; // SH7: a bare default allowed only while fullscreen and VP has focus
};

constexpr ShortcutDefault kShortcutDefaults[] = {
	{ "auto_set",                "Ctrl+Shift+A", false },
	{ "fullscreen_exit",         "Esc",          false, true },   // only while fullscreen and VP has focus
	{ "fullscreen_toggle",       "Alt+Enter",    false },   // ConfigurationLiveApply::ViewToggleDefault*
	{ "toggle_stats_overlay",    "Ctrl+I",       false },
	{ "capture_rendered_output", "Ctrl+Alt+S",   false },
	// Report-a-problem (StateReport.h; StateReportSettings::kShortcutDefault*).
	{ "state_report",            "Ctrl+Alt+D",   false },
	// Raw capture recording (RawCaptureRecorder.h; needs VP_RAW_CAPTURE_PATH).
	// Ctrl+Alt+D is the report-a-problem shortcut (state_report); Ctrl+Alt+R
	// is free among the defaults but is a documented user binding for
	// reapply_rules (Config tests), which a default would then take over.
	{ "raw_capture",             "Ctrl+Alt+W",   false },
	// feat/dv-l8 WIP: DV comparison capture (DvCompareCapture.h; needs its Diagnostics folder).
	{ "dv_compare_capture",      "Ctrl+Alt+Shift+W", false },
	{ "reapply_rules",           "",             false },
	{ "room_lights",             "",             false },
	{ "show_profiles",           "Ctrl+Alt+I",   false },
	{ "pq_set",                  "Ctrl+Shift+P", false },
	{ "renderer_restart",        "Ctrl+Alt+Shift+R", false },   // was Shift+R (SH7)
	{ "renderer_reset",          "Ctrl+Shift+R", false },       // was R (SH7)
	{ "capture_1",               "Ctrl+1",       false },
	{ "capture_2",               "Ctrl+2",       false },
	{ "capture_3",               "Ctrl+3",       false },
	{ "capture_4",               "Ctrl+4",       false },
	{ "video_conversion_off",    "Ctrl+Alt+V",   false },       // was V (SH7)
	{ "video_conversion_p010",   "Ctrl+Shift+V", false },       // was Shift+V (SH7)
	{ "config_editor",           "Ctrl+Shift+S", false },
	{ "toggle_noui",             "Ctrl+Shift+U", false },   // ConfigurationLiveApply::VideoOnlyToggleDefault*
	// SH8: Config shows it; VP reads it from the main file's [shortcuts]
	// first (the separate renderer file is the legacy fallback).
	{ "display_rules_auto",      "Ctrl+Shift+F4", true },       // was F4 (SH7)
};

// [shortcuts] global_actions when the key is absent (comma-separated action names).
constexpr const char* kDefaultGlobalActions = "state_report";

// The list in force: the file's value when the key is present (even empty),
// else the default. defaultApplies is the ONE place a pathway gate goes (R14-34:
// no default in the Original pathway, GlobalActionsForConfig).
inline std::string EffectiveGlobalActions(bool keyPresent, const std::string& value,
	bool defaultApplies = true)
{
	if (keyPresent)
		return value;
	return defaultApplies ? std::string(kDefaultGlobalActions) : std::string();
}

// The Original pathway ([vpv] then [vprenderer] pipeline_original_pathway = on), read as the
// renderer and HdrInferenceChoice read it (ConfigFile::NormalizeName == "on"), so the default hook
// and the pathway in force never disagree (lead 18 c5-audit-s3f SHOULD-C).
template <class TryGet>
bool OriginalPathwayForConfig(TryGet&& tryGet)
{
	std::string pathway;
	const bool known = tryGet("vpv", "pipeline_original_pathway", pathway) ||
		tryGet("vprenderer", "pipeline_original_pathway", pathway) || tryGet("vpvr.display", "pipeline_original_pathway", pathway) || tryGet("display",
			"pipeline_original_pathway", pathway);
	return known && ConfigFile::NormalizeName(pathway) == "on";
}

// The list for a configuration. tryGet(section, key, out) is the config read (true = key present).
// Pathway gate (lead 14 R14-34, principle 8): the Original pathway is Bill's behaviour, so the
// default global action does not apply there and no low-level keyboard hook is installed by
// default; an explicit global_actions value is still the user's and is honoured in every pathway.
template <class TryGet>
std::string GlobalActionsForConfig(TryGet&& tryGet)
{
	const bool original = OriginalPathwayForConfig(tryGet);
	std::string value;
	const bool present = tryGet("shortcuts", "global_actions", value);
	return EffectiveGlobalActions(present, value, !original);
}

// The [shortcuts] facts the default global action depends on, for VP-V's report-key hook
// (src/VP-V/gui/ShortcutObserverStatus.h; owner 2026-11-15: the default lives in VP-V code, the
// dialog reads only an explicit global_actions value).
// - defaultActions: the default list while global_actions is ABSENT (EffectiveGlobalActions: none
//   in the Original pathway); empty while the key is present, because the list is then the user's
//   and the dialog's own observer serves it.
// - globalHotkeys / foregroundOnly: [shortcuts] global_hotkeys / foreground_only through
//   ConfigFile::TryGetBool, an unreadable value off, as the dialog's readers keep it. global_hotkeys
//   on: the dialog's observer already makes every binding global; foreground_only on: keys act only
//   while VP has focus (ConfigurationLiveApply::ShouldEnableBackgroundShortcuts).
struct DefaultGlobalActionFacts
{
	std::string defaultActions;
	bool globalHotkeys = false;
	bool foregroundOnly = false;
};

// originalPathway: the pathway in force. VP-V reads it once, at its first read of the file, since a
// [vpv] change takes effect at the next start (ConfigurationApplyPolicy: SaveOnly), so the default
// follows the pathway the process runs; the [shortcuts] keys apply live, as the dialog applies them.
inline DefaultGlobalActionFacts DefaultGlobalActionFactsFor(const ConfigFile& config, bool originalPathway)
{
	DefaultGlobalActionFacts facts;
	std::string listed;
	if (!config.TryGetString("shortcuts", "global_actions", listed))
		facts.defaultActions = EffectiveGlobalActions(false, std::string(), !originalPathway);
	bool on = false;
	facts.globalHotkeys = config.TryGetBool("shortcuts", "global_hotkeys", on) && on;
	on = false;
	facts.foregroundOnly = config.TryGetBool("shortcuts", "foreground_only", on) && on;
	return facts;
}

// The same with the file's own pathway.
inline DefaultGlobalActionFacts DefaultGlobalActionFactsFor(const ConfigFile& config)
{
	return DefaultGlobalActionFactsFor(config, OriginalPathwayForConfig(
		[&config](const char* section, const char* key, std::string& out)
		{ return config.TryGetString(section, key, out); }));
}

// What a live configuration publication does to the global-action set (R14-45 MUST-3). With
// replaceAccelerators the accelerator replacement installs the staged set itself (returns false).
// Without it (ApplyProfiles / ResetQueues, shortcuts retained) the staged set still applies, so a live switch of
// pipeline_original_pathway removes the default global hook at once (Original == Bill) and the
// switch back re-installs it. Returns true when the host must restart the background observer;
// `next` is then the set to adopt. Only the actions set is touched, never the accelerators.
// No production caller: the dialog's publication path keeps Bill's text (owner 2026-11-15), the
// default lives in VP-V's own report-key hook (src/VP-V/gui/ShortcutObserverStatus.h), and a
// pathway switch still applies at the next start there (the [vpv] key itself is next-start). Kept,
// with its Lib tests, for a later host seam that restarts the dialog's observer.
inline bool GlobalActionsOnPublish(bool replaceAccelerators, const std::set<std::string>& current,
	const std::set<std::string>& staged, std::set<std::string>& next)
{
	next = current;
	if (replaceAccelerators || staged == current)
		return false;
	next = staged;
	return true;
}

// Chords other branches already use for compiled defaults that are not on
// this branch yet. A new default must not take them; when the feature is
// merged its entry moves into kShortcutDefaults.
struct ReservedShortcut
{
	const char* owner;
	const char* chord;
};
// None at present: state_report (Ctrl+Alt+D) merged in integration round 4
// and is now in kShortcutDefaults.
constexpr std::array<ReservedShortcut, 0> kReservedShortcuts{};

inline constexpr bool ShortcutKeyEquals(const char* a, const char* b)
{
	while (*a && *b && *a == *b) {
		++a;
		++b;
	}
	return *a == *b;
}

// The compiled default for a [shortcuts] key, nullptr when the key has none
// in this table (unknown key).
inline constexpr const ShortcutDefault* FindShortcutDefault(const char* key)
{
	for (const ShortcutDefault& entry : kShortcutDefaults)
		if (ShortcutKeyEquals(entry.key, key))
			return &entry;
	return nullptr;
}

inline constexpr const char* ShortcutDefaultChord(const char* key)
{
	const ShortcutDefault* entry = FindShortcutDefault(key);
	return entry ? entry->chord : "";
}

// SH7: a default that needs no Ctrl or Alt. Only fullscreenFocusOnly
// entries may (ShortcutDefaultsTests).
inline bool ShortcutChordHasCtrlOrAlt(const char* chord)
{
	// Canonical form: modifiers first, each followed by '+'.
	return std::strstr(chord, "Ctrl+") != nullptr || std::strstr(chord, "Alt+") != nullptr;
}
