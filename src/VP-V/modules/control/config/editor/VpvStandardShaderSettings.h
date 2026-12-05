// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <ConfigEditorCore.h>

#include <QLabel>
#include <QLineEdit>
#include <QObject>
#include <QString>
#include <QVBoxLayout>

#include <functional>
#include <memory>

// The selected shader's own settings (its //!PARAM blocks, read from the shader file) and the list of VP's add-ons for
// it, built on a VP-V dialog card (objects vpv.shader.*). It reads and writes the document it is given (vpv.cfg).
namespace ConfigEditorShaderSettings
{
struct StandardShaderSettingsArgs
{
    QObject* receiver = nullptr;
    QVBoxLayout* detailsLayout = nullptr;
    QLineEdit* glsl = nullptr;
    std::function<QString()> configPath;
    std::function<bool()> isRemote;
    std::function<QString()> currentSection;
    std::function<bool()> isLoading;
    std::function<ConfigEditorCore::ConfigDocument*()> getDocument;
    std::function<QString(const QString&, const QString&)> getValue;
    std::function<void()> markDirty;
    std::shared_ptr<std::function<void()>> refreshRawParameters;
    std::function<QLabel*(const QString&)> makeHelpLabel;
};

std::shared_ptr<std::function<void()>> AttachStandardShaderSettingsPanel(const StandardShaderSettingsArgs& args);
}
