// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <QString>

#include <vector>

namespace ConfigEditorCore { struct ConfigDocument; }

namespace ConfigEditorShortcuts
{
struct ShortcutIssue
{
    QString message;
    QString field;
    QString otherField; // the other side of a clash, marked too
};

// Every invalid or clashing shortcut of a document ([shortcuts], profile and rule shortcuts).
std::vector<ShortcutIssue> ShortcutIssues(const ConfigEditorCore::ConfigDocument& document);
}
