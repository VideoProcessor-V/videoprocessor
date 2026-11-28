// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <VideoProcessor-Config/ConfigEditorWindow.h>

#include <ConfigEditorCore.h>
#include <ConfigFile.h>
#include <ConfigurationRpcClient.h>
#include <VP-V/modules/control/config/editor/Helpers.h>

#include <QAbstractButton>
#include <QLabel>
#include <QMessageBox>
#include <QObject>
#include <QPushButton>
#include <QString>
#include <QStringList>
#include <QThread>
#include <QToolButton>
#include <QWidget>

#include <functional>
#include <memory>
#include <regex>
#include <string>
#include <vector>

void ConfigEditorWindow::setRemoteApplyBusy(bool busy)
{
    if (configurationHost_) configurationHost_->setEnabled(!busy);
    if (navigation_) navigation_->setEnabled(!busy);
    if (auto* cancel = findChild<QPushButton*>(QStringLiteral("cancelConfiguration")))
        cancel->setEnabled(!busy);
    // Second pass (audit 2026-10-16): no target switch or refresh mid-Apply.
    if (targetChoice_) targetChoice_->setEnabled(!busy);
    if (auto* refresh = findChild<QToolButton*>(QStringLiteral("config.refreshTargets")))
        refresh->setEnabled(!busy);
    if (busy)
    {
        if (applyButton_) applyButton_->setEnabled(false);
        if (saveButton_) saveButton_->setEnabled(false);
        return;
    }
    updateValidationState();
}

namespace ConfigEditorApply
{
int ResolveExternalDiskConflict(
    QWidget* parent,
    bool promptsEnabled,
    bool& overwriteExternalChanges)
{
    // Audit 2026-10-17: the file changed on disk after it was loaded (a hand
    // edit, another tool): ask instead of silently overwriting it.
    // Returns 0 to proceed, 1 to reload from disk, 2 to cancel.
    if (!promptsEnabled)
    {
        overwriteExternalChanges = true; // tests without prompts: as before
        return 0;
    }
    QMessageBox prompt(parent);
    prompt.setWindowTitle(QStringLiteral("Configuration changed on disk"));
    prompt.setText(QStringLiteral("VideoProcessor.cfg changed outside Config after it was loaded."));
    prompt.setInformativeText(QStringLiteral("Reload it (your unsaved edits are discarded), overwrite it "
        "with your edits (the other changes are lost), or cancel and keep editing."));
    prompt.setStandardButtons(QMessageBox::Reset | QMessageBox::Save | QMessageBox::Cancel);
    prompt.button(QMessageBox::Reset)->setText(QStringLiteral("Reload"));
    prompt.button(QMessageBox::Save)->setText(QStringLiteral("Overwrite"));
    prompt.setDefaultButton(QMessageBox::Cancel);
    const int answer = prompt.exec();
    if (answer == QMessageBox::Reset) return 1;
    if (answer != QMessageBox::Save) return 2;
    overwriteExternalChanges = true;
    return 0;
}

void PruneUnusedSeededDefaults(
    ConfigEditorCore::ConfigDocument& document,
    bool seededMotionDefault,
    bool seededOutputDisplayDefault)
{
    // The Motion page's starting profile was added only to show it: not
    // written while it holds no settings (audit 2026-10-17), unless it is the
    // only VP Renderer section (its header marks the unified layout that
    // [general]'s startup keys are validated with).
    if (seededMotionDefault &&
        document.SectionSettings("vprenderer.motion.Default").empty() &&
        document.SectionNamesWithPrefix("vprenderer").size() > 1)
        document.RemoveSection("vprenderer.motion.Default");

    // The Display page's starting profile, likewise: not written while it holds only the defaults.
    if (seededOutputDisplayDefault)
    {
        const auto settings = document.SectionSettings("output_display.Default");
        const auto only = [&settings](const char* key, const char* want)
        {
            for (const auto& setting : settings)
                if (ConfigFile::NormalizeName(setting.first) == key) return ConfigFile::Trim(setting.second) == want;
            return false;
        };
        if (settings.size() == 3 && only("mode_policy", "auto") && only("restore_previous_mode", "true") &&
            only("monitor", "auto") && document.SectionNamesWithPrefix("output_display").size() == 1)
            document.RemoveSection("output_display.Default");
    }
}

struct AsyncRemoteApplyArgs
{
    QWidget* receiver = nullptr;
    QThread** remoteApplyThread = nullptr;
    const ConfigurationRpcClient* remoteClient = nullptr;
    std::unique_ptr<ConfigEditorCore::ConfigDocument>* document = nullptr;
    std::shared_ptr<const ConfigEditorCore::ConfigDocument> rollback;
    QStringList draftedActions;
    bool testMode = false;
    QString* configPath = nullptr;
    bool* hasPendingMigrations = nullptr;
    bool* dirty = nullptr;
    QPushButton* saveButton = nullptr;
    QPushButton* applyButton = nullptr;
    std::function<void(bool)> setBusy;
    std::function<void(const QString&, bool)> setStatus;
    std::function<void()> updateValidationState;
    std::function<void()> refreshSavedSnapshot;
    std::function<void()> rebuildConfigurationShell;
    std::function<void()> updateEffectSummary;
    std::function<void(const QStringList&)> showDraftedActions;
    std::function<void()> refreshConfigToggleShortcut;
    std::function<QString(const QString&)> displayActionName;
    std::function<void()> afterRemoteApply;
};

void StartAsyncRemoteApply(AsyncRemoteApplyArgs args)
{
    // audit 2026-10-16: VP may take up to about a minute to answer an
    // Apply. Run it on a worker thread (like runTargetCommand) with a
    // copy of the stateless client, and keep the editor locked meanwhile
    // so the document cannot change under the request.
    // Second pass (audit 2026-10-16):
    // - ValidateCandidate skips remote documents, so the local drafting
    //   loop above never sees an unfinished action. The worker drafts on
    //   VP's own "[actions.x] ..." rejection and applies again (once per
    //   action).
    // - On a receive timeout it reads the target's configuration back: if
    //   it already equals the candidate the Apply took effect.
    // - The worker captures no window state, so exit can leave it running.
    struct Outcome
    {
        bool ok = false;
        bool timedOut = false;
        bool confirmedAfterTimeout = false;
        bool targetRead = false;
        ConfigurationRpcClient::ApplyResult applied;
        std::string error;
        std::string targetPath;
        std::string targetBytes;
        std::string candidate;
        std::vector<std::string> draftedSections;
        ConfigEditorCore::ConfigDocument document;
    };
    const auto outcome = std::make_shared<Outcome>();
    outcome->document = *(*args.document);
    const ConfigurationRpcClient client = *args.remoteClient;
    const std::string baseline = (*args.document)->loadedBytes;
    *args.remoteApplyThread = QThread::create([client, baseline, outcome]
    {
        const size_t maximumDrafts = outcome->document.SectionNamesWithPrefix("actions").size();
        const std::regex actionError(R"(\[(actions\.[^\]]+)\] (?!enabled(?: |$)))");
        for (size_t attempt = 0; attempt <= maximumDrafts; ++attempt)
        {
            outcome->candidate = outcome->document.Serialize();
            outcome->error.clear();
            outcome->ok = client.ApplyConfig(baseline, outcome->candidate, outcome->applied, outcome->error);
            if (outcome->ok || ConfigurationRpcClient::IsTimeoutError(outcome->error)) break;
            std::smatch match;
            if (!std::regex_search(outcome->error, match, actionError)) break;
            const std::string section = match[1].str();
            const std::string enabled = ConfigFile::NormalizeName(
                ConfigFile::Trim(outcome->document.Get(section.c_str(), "enabled")));
            if (enabled == "false" || enabled == "0" || enabled == "no" || enabled == "off") break;
            if (!outcome->document.SetKnown(section, "enabled", "false")) break;
            outcome->draftedSections.push_back(section);
        }
        if (!outcome->ok && ConfigurationRpcClient::IsTimeoutError(outcome->error))
        {
            outcome->timedOut = true;
            std::string readError;
            outcome->targetRead = client.GetConfig(outcome->targetPath, outcome->targetBytes, readError);
            outcome->confirmedAfterTimeout = outcome->targetRead && outcome->targetBytes == outcome->candidate;
        }
    });
    (*args.remoteApplyThread)->setParent(args.receiver);
    QThread* worker = *args.remoteApplyThread;
    args.setBusy(true);
    args.setStatus(QStringLiteral("Applying on the target\u2026 VP can take up to a minute to answer."), false);
    QObject::connect(worker, &QThread::finished, args.receiver, [args = std::move(args), worker, outcome]
    {
        if (*args.remoteApplyThread == worker) *args.remoteApplyThread = nullptr;
        worker->deleteLater();
        args.setBusy(false);
        if (!*args.document) return;
        if (!outcome->ok && !outcome->confirmedAfterTimeout)
        {
            *(*args.document) = *args.rollback;
            args.updateValidationState();
            if (!outcome->timedOut)
            {
                args.setStatus(QString::fromUtf8(outcome->error), true);
                return;
            }
            if (!outcome->targetRead)
            {
                args.setStatus(QStringLiteral("VP did not answer in time and its configuration could not be read back; "
                    "the outcome is unknown. Check VP and reload its configuration before applying again."), true);
                return;
            }
            // VP may still apply the change after this answer: offer the
            // target's current configuration instead of a blind retry.
            bool reload = false;
            if (!args.testMode)
            {
                QMessageBox prompt(args.receiver);
                prompt.setWindowTitle(QStringLiteral("Apply not confirmed"));
                prompt.setText(QStringLiteral("VP did not confirm the Apply in time, and its configuration does not "
                    "match your edits yet. VP may still be applying them."));
                prompt.setInformativeText(QStringLiteral("Reload the target's current configuration (your unapplied "
                    "edits are discarded), or keep your edits and check VP before applying again."));
                auto* reloadButton = prompt.addButton(QStringLiteral("Reload from VP"), QMessageBox::AcceptRole);
                prompt.addButton(QStringLiteral("Keep my edits"), QMessageBox::RejectRole);
                prompt.exec();
                reload = prompt.clickedButton() == reloadButton;
            }
            if (!reload)
            {
                args.setStatus(QStringLiteral("VP did not confirm the Apply; the outcome is unknown. Check VP and reload "
                    "its configuration before applying again."), true);
                return;
            }
            *args.configPath = QString::fromUtf8(outcome->targetPath);
            (*args.document)->LoadBytes(args.configPath->toStdWString(), outcome->targetBytes);
            args.refreshSavedSnapshot();
            *args.hasPendingMigrations = false;
            *args.dirty = false;
            args.rebuildConfigurationShell();
            args.setStatus(QStringLiteral("Reloaded the target's current configuration."), false);
            return;
        }
        *(*args.document) = outcome->document;
        QStringList drafted = args.draftedActions;
        for (const std::string& section : outcome->draftedSections)
            drafted.push_back(args.displayActionName(QString::fromStdString(section)));
        (*args.document)->loadedBytes = outcome->candidate;
        (*args.document)->requiresMigrationBackup = false;
        *args.dirty = false;
        if (args.saveButton) args.saveButton->setEnabled(true);
        if (args.applyButton) args.applyButton->setEnabled(false);
        args.refreshSavedSnapshot();
        if (auto* notice = args.receiver->findChild<QLabel*>(QStringLiteral("rendererNoInheritanceNote")))
        {
            notice->setProperty("migrationAcknowledged", true);
            notice->hide();
        }
        args.updateEffectSummary();
        args.showDraftedActions(drafted);
        showCanonicalShortcutSpelling(args.receiver);
        args.refreshConfigToggleShortcut();
        QString message;
        if (outcome->confirmedAfterTimeout)
            message = QStringLiteral("Saved on target: VP answered slowly, and its configuration now matches your edits.");
        else
        {
            const QString applied = outcome->applied.status == 0 ?
                QStringLiteral("Saved on target for next start") :
                outcome->applied.status == 1 ? QStringLiteral("Applied on target") :
                QStringLiteral("Saved on target; reset or restart requested");
            message = QStringLiteral("%1: %2.").arg(applied,
                QString::fromUtf8(outcome->applied.action));
        }
        if (!drafted.isEmpty())
            message += QStringLiteral(" Incomplete action%1 %2 saved as disabled draft%1.")
                .arg(drafted.size() == 1 ? QString() : QStringLiteral("s"),
                    drafted.join(QStringLiteral(", ")));
        args.setStatus(message, false);
        if (args.afterRemoteApply) args.afterRemoteApply();
    });
    worker->start();
}
} // namespace ConfigEditorApply
