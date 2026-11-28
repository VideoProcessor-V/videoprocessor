// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Config editor helpers shared with compiled editor/Helpers.cpp (declarations only).

#include <QList>
#include <QString>

class QWidget;

struct GlslShaderParameter
{
    QString name;
    QString description;
    bool integer = false;
    bool hasMinimum = false;
    bool hasMaximum = false;
    double minimum = 0.0;
    double maximum = 0.0;
    double defaultValue = 0.0;
};

bool sandboxPreview();
QString queueLatencyNoteText(int milliseconds);
void showCanonicalShortcutSpelling(QWidget* root);
QString retiredChoiceTarget(const QString& key, const QString& value);
QList<GlslShaderParameter> readGlslShaderParameters(const QString& path, bool& found);
