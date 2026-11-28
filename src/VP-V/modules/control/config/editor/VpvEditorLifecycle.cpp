// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <VideoProcessor-Config/ConfigEditorWindow.h>

#include <ConfigEditorCore.h>
#include <ConfigurationApplyPolicy.h>

#include <QAbstractButton>
#include <QByteArray>
#include <QFile>
#include <QIODevice>
#include <QMessageBox>
#include <QPushButton>
#include <QString>

#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace
{
constexpr const char* kSnapshotSectionOrderKey = "\x1eprofile_section_order";

std::map<std::string, std::map<std::string, std::string>> captureLifecycleSnapshot(
    const ConfigEditorCore::ConfigDocument& document)
{
    std::map<std::string, std::map<std::string, std::string>> snapshot;
    const std::vector<std::string> orderedSections = document.SectionNames();
    std::map<std::string, size_t> profileOrder;
    for (const std::string& section : orderedSections)
    {
        snapshot[section];
        const std::string profileGroup =
            ConfigurationApplyPolicy::OrderedProfileGroup(section);
        if (!profileGroup.empty())
            snapshot[section][kSnapshotSectionOrderKey] =
                std::to_string(profileOrder[profileGroup]++);
        for (const auto& setting : document.SectionSettings(section))
            snapshot[section][setting.first] = setting.second;
    }
    return snapshot;
}
} // namespace

void ConfigEditorWindow::discardEdits()
{
    // The working copy is discarded without touching the file or signaling
    // VideoProcessor.
    dirty_ = false;
    if (remoteClient_ && document_)
    {
        const std::string baseline = document_->loadedBytes;
        document_->LoadBytes(configPath_.toStdWString(), baseline);
        savedSnapshot_ = captureLifecycleSnapshot(*document_);
        seededMotionDefault_ = false;
        seededOutputDisplayDefault_ = false;
        // Hunt 3 (CFG7): the fold and empty-header removal a fresh load runs.
        const bool migrated = configurationLoaded_ && foldLegacyInputPolicy();
        dirty_ = migrated;
        hasPendingMigrations_ = migrated;
        if (migrated) document_->requiresMigrationBackup = document_->existedAtLoad;
    }
    else loadConfiguration();
    runLoadMigrations();
    rebuildConfigurationShell();
}

bool ConfigEditorWindow::configurationChangedOnDisk() const
{
    if (!document_ || remoteClient_ || noTarget_ || !configurationLoaded_ ||
        document_->remoteSource || document_->path.empty())
        return false;
    QFile file(QString::fromStdWString(document_->path));
    if (!file.exists()) return document_->existedAtLoad;
    if (!file.open(QIODevice::ReadOnly)) return false;
    const QByteArray current = file.readAll();
    if (!document_->existedAtLoad) return true;
    return current.size() != static_cast<qsizetype>(document_->loadedBytes.size()) ||
        std::memcmp(current.constData(), document_->loadedBytes.data(), document_->loadedBytes.size()) != 0;
}

bool ConfigEditorWindow::reloadIfChangedOnDisk()
{
    // Out-of-band edits (audit 2026-10-17): closing hides Config in the tray
    // with the old document, so a later reveal reloads a clean editor whose
    // file changed meanwhile. A dirty editor keeps its edits; saving asks.
    if (dirty_ || remoteApplyThread_ || !configurationChangedOnDisk()) return false;
    loadConfiguration();
    runLoadMigrations();
    rebuildConfigurationShell();
    setStatus(QStringLiteral("The configuration changed outside Config; reloaded it."));
    return true;
}

bool ConfigEditorWindow::resolveUnsavedEdits(const QString& action, bool reloadOnDiscard)
{
    if (!dirty_ || !promptsEnabled()) return true;
    QMessageBox prompt(this);
    prompt.setWindowTitle(QStringLiteral("Unsaved changes"));
    prompt.setText(QStringLiteral("The configuration has unsaved changes."));
    prompt.setInformativeText(QStringLiteral("Save them before %1, discard them, or keep editing?").arg(action));
    prompt.setStandardButtons(QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel);
    prompt.button(QMessageBox::Cancel)->setText(QStringLiteral("Keep editing"));
    prompt.setDefaultButton(QMessageBox::Save);
    const int answer = prompt.exec();
    if (answer == QMessageBox::Save)
        // A remote Apply finishes later and reports there; stay open meanwhile.
        return saveChanges() && !dirty_;
    if (answer == QMessageBox::Discard)
    {
        if (reloadOnDiscard) discardEdits();
        else dirty_ = false;
        return true;
    }
    return false;
}

void ConfigEditorWindow::requestExit()
{
    if (!resolveUnsavedEdits(QStringLiteral("exiting"), false)) return;
    exitApplication();
}
