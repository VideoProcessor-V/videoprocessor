// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <VideoProcessor-Config/ConfigEditorWindow.h>
#include <VideoProcessor-Config/ProfileListController.h>
#include <VP-V/modules/control/config/editor/VpvConfigEditorAccess.h>
#include <VP-V/modules/control/config/editor/VpvConfigEditorState.h>

#include <RendererProfileConfig.h>

#include <QListWidget>
#include <QListWidgetItem>
#include <QPointer>
#include <QPushButton>
#include <QSizePolicy>
#include <QString>

namespace
{
QString profileToggleControlName(const QString& section, const QString& key)
{
    return QStringLiteral("config.%1.%2").arg(section, key);
}
} // namespace

bool VpvConfigEditorAccess::LiveProfileCommand(const ConfigEditorWindow& win,
    const QString& sectionPrefix, const QListWidgetItem* item, QString& group,
    QString& name, bool& enabled, QString& label)
{
    (void)win;
    if (!item) return false;
    const QString section = item->data(Qt::UserRole).toString();
    if (section.isEmpty()) return false;
    const auto* identity = ProfileGroups::ForSection(sectionPrefix.toStdString());
    group = identity ? QString::fromLatin1(identity->name) : QString();
    if (group.isEmpty() ||
        (section.compare(sectionPrefix, Qt::CaseInsensitive) != 0 &&
         !section.startsWith(sectionPrefix + u'.', Qt::CaseInsensitive)))
        return false;
    name = section.compare(sectionPrefix,
        Qt::CaseInsensitive) == 0 ? QStringLiteral("base") :
        section.mid(sectionPrefix.size() + 1);
    const bool standard = group == QStringLiteral("standard_shaders");
    const bool defaultShader = standard && name == QStringLiteral("base");
    enabled = !standard || defaultShader ||
        !item->data(ProfileListController::ActiveProfileRole).toBool();
    label = standard && !defaultShader ?
        (enabled ? QStringLiteral("Enable in VP") :
            QStringLiteral("Disable in VP")) :
        QStringLiteral("Activate in VP");
    return true;
}

QPushButton* VpvConfigEditorAccess::AddLiveToggle(ConfigEditorWindow& win,
    QListWidget* list, const QString& sectionPrefix)
{
    auto* toggle = new QPushButton(QStringLiteral("Switch on in VP"));
    toggle->setObjectName(profileToggleControlName(sectionPrefix, QStringLiteral("live_toggle")));
    toggle->setAccessibleDescription(QStringLiteral(
        "Switches the selected profile in the running VideoProcessor, using its saved configuration."));
    toggle->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    auto& state = VpvEditorInternal::GetOrCreateState(win);
    state.liveToggles[list] = toggle;
    QPointer<ConfigEditorWindow> self(&win);
    QPointer<QListWidget> listPtr(list);
    QObject::connect(list, &QObject::destroyed, &win, [self, list]()
    {
        if (self)
            if (auto* st = VpvEditorInternal::FindState(*self))
                st->liveToggles.erase(list);
    });
    QObject::connect(toggle, &QPushButton::clicked, &win, [self, listPtr, sectionPrefix]
    {
        if (!self || !listPtr) return;
        QString group, name, label;
        bool enabled = true;
        if (VpvConfigEditorAccess::LiveProfileCommand(*self, sectionPrefix,
                listPtr->currentItem(), group, name, enabled, label))
            self->runTargetCommand(group, name, enabled, false);
    });
    QObject::connect(list, &QListWidget::currentItemChanged, &win, [self]
    {
        if (self) VpvConfigEditorAccess::RefreshLiveToggles(*self);
    });
    return toggle;
}

void VpvConfigEditorAccess::RefreshLiveToggles(ConfigEditorWindow& win)
{
    auto* state = VpvEditorInternal::FindState(win);
    if (!state) return;
    for (const ConfigEditorWindow::ProfileListBinding& binding : win.activeProfileLists_)
    {
        if (!binding.list) continue;
        const auto found = state->liveToggles.find(binding.list);
        if (found == state->liveToggles.end() || !found->second) continue;
        QPushButton* liveToggle = found->second;
        const QListWidgetItem* item = binding.list->currentItem();
        QString group, name, label;
        bool enabled = true;
        const bool command = LiveProfileCommand(win, binding.sectionPrefix, item, group, name, enabled, label);
        const bool standard = group == QStringLiteral("standard_shaders") && name != QStringLiteral("base");
        const bool active = item && item->data(ProfileListController::ActiveProfileRole).toBool();
        const QString text = standard ? (active ? QStringLiteral("Switch off in VP") :
            QStringLiteral("Switch on in VP")) :
            (active ? QStringLiteral("In use in VP") : QStringLiteral("Use in VP"));
        const bool usable = command && !win.noTarget_ && !win.manualCommandThread_ && (standard || !active);
        if (liveToggle->text() != text) liveToggle->setText(text);
        liveToggle->setEnabled(usable);
        liveToggle->setToolTip(win.noTarget_ ?
            QStringLiteral("Start VideoProcessor (or choose it as the target) to switch this live.") :
            QStringLiteral("Takes effect in VideoProcessor at once and is remembered when VP restarts."));
    }
}

void VpvConfigEditorAccess::UseProfileLive(ConfigEditorWindow& win, const QString& sectionPrefix, const QString& section)
{
    const auto* identity = ProfileGroups::ForSection(sectionPrefix.toStdString());
    if (!identity || section.isEmpty()) return;
    if (section.compare(sectionPrefix, Qt::CaseInsensitive) != 0 &&
        !section.startsWith(sectionPrefix + u'.', Qt::CaseInsensitive))
        return;
    const QString name = section.compare(sectionPrefix, Qt::CaseInsensitive) == 0 ?
        QStringLiteral("base") : section.mid(sectionPrefix.size() + 1);
    win.runTargetCommand(QString::fromLatin1(identity->name), name, true, false);
}

bool VpvConfigEditorAccess::LiveTargetAvailable(const ConfigEditorWindow& win)
{
    return !win.noTarget_ && !win.manualCommandThread_;
}

QListWidget* VpvConfigEditorAccess::FindHostProfileList(const ConfigEditorWindow& win, const QString& sectionPrefix)
{
    for (const ConfigEditorWindow::ProfileListBinding& binding : win.activeProfileLists_)
        if (binding.list && binding.sectionPrefix.compare(sectionPrefix, Qt::CaseInsensitive) == 0)
            return binding.list;
    return nullptr;
}

bool VpvConfigEditorAccess::IsProfileActive(const ConfigEditorWindow& win,
    const QString& sectionPrefix, const QString& section)
{
    if (section.isEmpty()) return false;
    QListWidget* list = FindHostProfileList(win, sectionPrefix);
    if (!list) return false;
    for (int i = 0; i < list->count(); ++i)
    {
        const QListWidgetItem* item = list->item(i);
        if (!item) continue;
        if (item->data(Qt::UserRole).toString().compare(section, Qt::CaseInsensitive) == 0)
            return item->data(ProfileListController::ActiveProfileRole).toBool();
    }
    return false;
}
