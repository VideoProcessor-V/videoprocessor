// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <VideoProcessor-Config/ConfigEditorWindow.h>

#include <ConfigEditorCore.h>
#include <ConfigFile.h>
#include <RendererProfileConfig.h>
#include <ShortcutDefaults.h>
#include <VP-V/gui/VpExtendedShortcuts.h>

#include <QKeySequence>
#include <QLineEdit>
#include <QShortcut>
#include <QString>
#include <QWidget>

#include <cstring>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace ConfigEditorShortcuts
{
struct FixedShortcutField
{
    const char* label;
    const char* key;
    const char* defaultValue;
};

struct ShortcutIssue
{
    QString message;
    QString field;
    QString otherField; // the other side of a clash, marked too
};

namespace
{
QString controlName(const QString& section, const QString& key)
{
    return QStringLiteral("config.%1.%2").arg(section, key);
}

// The fixed [shortcuts] commands and VP's compiled defaults, shown on the
// Shortcuts page and validated before Apply (audit 2026-10-16). The defaults
// come from ShortcutDefaults.h, the table VP itself uses (2026-10-18).
const FixedShortcutField kApplicationShortcutFields[] = {
    { "Open configuration", "config_editor", ShortcutDefaultChord("config_editor") },
    { "Toggle video-only UI", "toggle_noui", ShortcutDefaultChord("toggle_noui") },
    { "Toggle fullscreen", "fullscreen_toggle", ShortcutDefaultChord("fullscreen_toggle") },
    { "Exit fullscreen", "fullscreen_exit", ShortcutDefaultChord("fullscreen_exit") },
    { "Toggle statistics", "toggle_stats_overlay", ShortcutDefaultChord("toggle_stats_overlay") },
    { "Toggle live activity toast", "toggle_activity_toast", VpvShortcuts::VpDefaultChord("toggle_activity_toast") },
    { "Screenshot", "capture_rendered_output", ShortcutDefaultChord("capture_rendered_output") },
    { "Save problem report", "state_report", ShortcutDefaultChord("state_report") },
    { "Re-apply rules", "reapply_rules", ShortcutDefaultChord("reapply_rules") },
    { "Room lights (dark / lit)", "room_lights", ShortcutDefaultChord("room_lights") },
    { "Show profiles", "show_profiles", ShortcutDefaultChord("show_profiles") },
    { "Automatic transfer (DirectShow only)", "auto_set", ShortcutDefaultChord("auto_set") },
    { "PQ transfer (DirectShow only)", "pq_set", ShortcutDefaultChord("pq_set") }
};

const FixedShortcutField kCaptureShortcutFields[] = {
    { "Restart renderer", "renderer_restart", ShortcutDefaultChord("renderer_restart") },
    { "Reset renderer", "renderer_reset", ShortcutDefaultChord("renderer_reset") },
    { "DeckLink input 1", "capture_1", ShortcutDefaultChord("capture_1") },
    { "DeckLink input 2", "capture_2", ShortcutDefaultChord("capture_2") },
    { "DeckLink input 3", "capture_3", ShortcutDefaultChord("capture_3") },
    { "DeckLink input 4", "capture_4", ShortcutDefaultChord("capture_4") },
    { "Video conversion off", "video_conversion_off", ShortcutDefaultChord("video_conversion_off") },
    { "V210 to P010 conversion", "video_conversion_p010", ShortcutDefaultChord("video_conversion_p010") },
    { "Raw capture recording (needs VP_RAW_CAPTURE_PATH)", "raw_capture", ShortcutDefaultChord("raw_capture") },
    { "DV comparison capture (needs its Diagnostics folder)", "dv_compare_capture", ShortcutDefaultChord("dv_compare_capture") },
    // Bug hunt 3 (SH8): it had no field. VP reads it from this file's
    // [shortcuts] (the separate renderer file stays the legacy fallback) and
    // uses it only for a configuration that is not unified.
    { "Automatic display rule (legacy layout only)", "display_rules_auto", ShortcutDefaultChord("display_rules_auto") }
};
} // namespace

const FixedShortcutField* ApplicationShortcutFields(size_t& count)
{
    count = std::size(kApplicationShortcutFields);
    return kApplicationShortcutFields;
}

const FixedShortcutField* CaptureShortcutFields(size_t& count)
{
    count = std::size(kCaptureShortcutFields);
    return kCaptureShortcutFields;
}

// As RendererProfileConfig::IsUnified plus VP's LLDV rule: whether VP takes
// this configuration's renderer settings from the main file (second pass,
// audit 2026-10-16).
bool DocumentUsesUnifiedRendererConfig(const ConfigEditorCore::ConfigDocument& document)
{
    for (const std::string& section : document.SectionNames())
    {
        const std::string name = ConfigFile::NormalizeName(section);
        if (name == "vprenderer" || name == "profile_groups" || name == "general" ||
            name == "event_actions" || name == "profiles.input" || name == "profiles.scaling" ||
            name == "profiles.display" || name == "profiles.viewport" || name == "lldv" ||
            name.rfind("profile_groups.", 0) == 0 || name.rfind("profiles.", 0) == 0 ||
            name.rfind("event_actions.", 0) == 0 || name.rfind("lldv.", 0) == 0)
            return true;
    }
    return false;
}

// audit 2026-10-16: the editor's port of the legacy Config's
// ValidateFixedShortcuts. Fixed shortcuts (an absent key keeps VP's default,
// an empty one disables it) and renderer-selection shortcuts (render.N) must
// be valid chords and unique; a profile's shortcut= or cycle_shortcut must be
// a valid chord and must not take a fixed shortcut. Several NLS modes may
// share one cycle_shortcut (that is one cycle), and profile-to-profile
// clashes are left to VP's own profile validation.
std::vector<ShortcutIssue> ShortcutIssues(const ConfigEditorCore::ConfigDocument& document)
{
    std::vector<ShortcutIssue> issues;
    const QString chordHelp = QStringLiteral(
        "Use one key (A-Z, 0-9, F1-F24, Esc or Enter) with optional Ctrl, Alt or Shift, such as Ctrl+Shift+A.");
    std::map<std::string, std::string> configured;
    for (const auto& setting : document.SectionSettings("shortcuts"))
        configured[ConfigFile::NormalizeName(setting.first)] = setting.second;

    std::map<std::string, std::pair<QString, QString>> used; // canonical chord -> owner label, field
    // render.N chords live apart (second pass, audit 2026-10-16): VP pairs a
    // renderer selection with a profile shortcut on the same chord on purpose
    // (VideoProcessorDlg: "Paired shortcut"), so they clash only with fixed
    // shortcuts and with each other.
    std::map<std::string, std::pair<QString, QString>> renderUsed;
    auto useFixed = [&](const QString& label, const QString& key, const std::string& text,
        bool rendererSelection = false)
    {
        const std::string trimmed = ConfigFile::Trim(text);
        if (trimmed.empty()) return;
        std::string canonical;
        if (!RendererProfileConfig::CanonicalizeKeyChord(trimmed, canonical))
        {
            issues.push_back({ QStringLiteral("[shortcuts] %1: '%2' is not a valid shortcut. %3")
                .arg(label, QString::fromLocal8Bit(trimmed.c_str()), chordHelp),
                controlName(QStringLiteral("shortcuts"), key) });
            return;
        }
        const QString field = controlName(QStringLiteral("shortcuts"), key);
        const std::pair<QString, QString>* owner = nullptr;
        if (const auto fixed = used.find(canonical); fixed != used.end())
            owner = &fixed->second;
        else if (rendererSelection)
            if (const auto renderer = renderUsed.find(canonical); renderer != renderUsed.end())
                owner = &renderer->second;
        if (owner)
        {
            issues.push_back({ QStringLiteral("[shortcuts] %1 and %2 both use %3. Fixed shortcuts must be unique.")
                .arg(owner->first, label, QString::fromStdString(canonical)),
                field, owner->second });
            return;
        }
        (rendererSelection ? renderUsed : used).emplace(canonical, std::make_pair(label, field));
    };
    auto useFixedFields = [&](const FixedShortcutField* fields, size_t count)
    {
        const bool unified = DocumentUsesUnifiedRendererConfig(document);
        for (size_t index = 0; index < count; ++index)
        {
            const FixedShortcutField& field = fields[index];
            // display_rules_auto acts only for a configuration that is not
            // unified, so only then does it take its chord.
            if (unified && std::strcmp(field.key, "display_rules_auto") == 0)
                continue;
            const auto entry = configured.find(field.key);
            useFixed(QString::fromLatin1(field.label), QString::fromLatin1(field.key),
                entry != configured.end() ? entry->second : std::string(field.defaultValue));
        }
    };
    useFixedFields(kApplicationShortcutFields, std::size(kApplicationShortcutFields));
    useFixedFields(kCaptureShortcutFields, std::size(kCaptureShortcutFields));
    // display_rules_auto is a field of kCaptureShortcutFields now (bug hunt
    // 3, SH8), checked above only for a configuration that is not unified.
    for (const auto& entry : configured)
    {
        unsigned int index = 0;
        if (!ConfigFile::TryParseIndexedKey(entry.first, "render", index)) continue;
        useFixed(QStringLiteral("Renderer %1 selection").arg(index),
            QString::fromStdString(entry.first), entry.second, true);
    }
    // [shaders.X] shortcuts count only for rules listed in [shaders] rules,
    // as VP reads them (second pass, audit 2026-10-16).
    std::set<std::string> listedShaderRules;
    {
        std::string rules;
        for (const auto& setting : document.SectionSettings("shaders"))
            if (ConfigFile::NormalizeName(setting.first) == "rules") rules = setting.second;
        std::istringstream stream(rules);
        std::string item;
        while (std::getline(stream, item, ','))
            if (!ConfigFile::Trim(item).empty())
                listedShaderRules.insert(ConfigFile::NormalizeName(ConfigFile::Trim(item)));
    }

    const char* profileRoots[] = { "queue", "lldv", "vprenderer", "shader", "shaders" };
    for (const std::string& section : document.SectionNames())
    {
        const std::string normalized = ConfigFile::NormalizeName(section);
        bool profileSection = false;
        for (const char* root : profileRoots)
        {
            const std::string prefix(root);
            if (normalized == prefix ||
                (normalized.size() > prefix.size() && normalized.compare(0, prefix.size(), prefix) == 0 &&
                    normalized[prefix.size()] == '.'))
                profileSection = true;
        }
        if (!profileSection) continue;
        if (normalized == "shaders") continue; // [shaders] holds the rule list, not a shortcut
        if (normalized.compare(0, 8, "shaders.") == 0 && !listedShaderRules.count(normalized.substr(8)))
            continue;
        for (const auto& setting : document.SectionSettings(section))
        {
            const std::string key = ConfigFile::NormalizeName(setting.first);
            if (key != "shortcut" && key != "cycle_shortcut") continue;
            const std::string trimmed = ConfigFile::Trim(setting.second);
            if (trimmed.empty()) continue;
            const QString sectionText = QString::fromStdString(section);
            const QString keyText = QString::fromStdString(key);
            std::string canonical;
            if (!RendererProfileConfig::CanonicalizeKeyChord(trimmed, canonical))
            {
                issues.push_back({ QStringLiteral("[%1] %2 '%3' is not a valid shortcut. %4")
                    .arg(sectionText, keyText, QString::fromLocal8Bit(trimmed.c_str()), chordHelp),
                    controlName(sectionText, keyText) });
                continue;
            }
            const auto fixed = used.find(canonical);
            if (fixed != used.end())
                issues.push_back({ QStringLiteral("[%1] %2 %3 is already the fixed shortcut for %4. Change one of them.")
                    .arg(sectionText, keyText, QString::fromStdString(canonical), fixed->second.first),
                    controlName(sectionText, keyText), fixed->second.second });
        }
    }
    return issues;
}

void LockDisplayRulesAutoIfUnified(const ConfigEditorCore::ConfigDocument* document, QWidget* captureCard)
{
    // Bug hunt 3 (SH8): a unified configuration may not hold the legacy
    // display_rules_auto key (RendererProfileConfig rejects it), and VP does
    // not use it there; the field is shown but locked.
    if (!document || !captureCard || !DocumentUsesUnifiedRendererConfig(*document)) return;
    if (auto* displayRulesAuto = captureCard->findChild<QLineEdit*>(
        controlName(QStringLiteral("shortcuts"), QStringLiteral("display_rules_auto"))))
    {
        displayRulesAuto->setEnabled(false);
        displayRulesAuto->setToolTip(QStringLiteral(
            "Used only by the legacy layout (renderer settings in VideoProcessorRenderer.cfg). "
            "This configuration uses unified profiles, which select display settings themselves."));
    }
}
} // namespace ConfigEditorShortcuts

void ConfigEditorWindow::refreshConfigToggleShortcut()
{
    if (!configToggleShortcut_) return;
    // An absent key keeps VP's compiled default, an empty value disables it,
    // and the chord is read with the grammar VP uses (CanonicalizeKeyChord).
    std::string chord = ShortcutDefaultChord("config_editor");
    if (configurationLoaded_ && document_)
        for (const auto& setting : document_->SectionSettings("shortcuts"))
            if (ConfigFile::NormalizeName(setting.first) == "config_editor")
                chord = setting.second;
    std::string canonical;
    const std::string trimmed = ConfigFile::Trim(chord);
    if (trimmed.empty() || !RendererProfileConfig::CanonicalizeKeyChord(trimmed, canonical))
    {
        configToggleShortcut_->setKey(QKeySequence());
        configToggleShortcut_->setEnabled(false);
        return;
    }
    configToggleShortcut_->setKey(QKeySequence(QString::fromStdString(canonical)));
    configToggleShortcut_->setEnabled(true);
}
