// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <VideoProcessor-Config/ConfigEditorWindow.h>
#include <VideoProcessor-Config/ProfileListController.h>

#include <RendererProfileConfig.h>

#include <QListWidget>
#include <QListWidgetItem>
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

bool ConfigEditorWindow::liveProfileCommand(const QString& sectionPrefix,
    const QListWidgetItem* item, QString& group, QString& name, bool& enabled,
    QString& label) const
{
    if (!item) return false;
    const QString section = item->data(Qt::UserRole).toString();
    if (section.isEmpty()) return false;
    // Group identity from Bill's ProfileGroups table (superseded by Bill);
    // the out-parameter shape of our liveProfileCommand helper is kept.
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

QPushButton* ConfigEditorWindow::addLiveToggle(QListWidget* list, const QString& sectionPrefix)
{
    auto* toggle = new QPushButton(QStringLiteral("Switch on in VP"));
    toggle->setObjectName(profileToggleControlName(sectionPrefix, QStringLiteral("live_toggle")));
    toggle->setAccessibleDescription(QStringLiteral(
        "Switches the selected profile in the running VideoProcessor, using its saved configuration."));
    toggle->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    for (ProfileListBinding& binding : activeProfileLists_)
        if (binding.list == list) binding.liveToggle = toggle;
    connect(toggle, &QPushButton::clicked, this, [this, list, sectionPrefix]
    {
        QString group, name, label;
        bool enabled = true;
        if (liveProfileCommand(sectionPrefix, list->currentItem(), group, name, enabled, label))
            runTargetCommand(group, name, enabled, false);
    });
    connect(list, &QListWidget::currentItemChanged, this, [this] { refreshLiveToggles(); });
    return toggle;
}

void ConfigEditorWindow::refreshLiveToggles()
{
    for (const ProfileListBinding& binding : activeProfileLists_)
    {
        if (!binding.liveToggle || !binding.list) continue;
        const QListWidgetItem* item = binding.list->currentItem();
        QString group, name, label;
        bool enabled = true;
        const bool command = liveProfileCommand(binding.sectionPrefix, item, group, name, enabled, label);
        const bool standard = group == QStringLiteral("standard_shaders") && name != QStringLiteral("base");
        const bool active = item && item->data(ProfileListController::ActiveProfileRole).toBool();
        QString text = standard ? (active ? QStringLiteral("Switch off in VP") :
            QStringLiteral("Switch on in VP")) :
            (active ? QStringLiteral("In use in VP") : QStringLiteral("Use in VP"));
        const bool usable = command && !noTarget_ && !manualCommandThread_ && (standard || !active);
        if (binding.liveToggle->text() != text) binding.liveToggle->setText(text);
        binding.liveToggle->setEnabled(usable);
        binding.liveToggle->setToolTip(noTarget_ ?
            QStringLiteral("Start VideoProcessor (or choose it as the target) to switch this live.") :
            QStringLiteral("Takes effect in VideoProcessor at once and is remembered when VP restarts."));
    }
}
