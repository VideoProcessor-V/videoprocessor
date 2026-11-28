// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <ConfigEditorCore.h>

#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QIntValidator>
#include <QLabel>
#include <QLineEdit>
#include <QObject>
#include <QSignalBlocker>
#include <QString>
#include <QStyle>
#include <QToolButton>

#include <functional>
#include <utility>

namespace ConfigEditorFormHelpers
{
void AttachBooleanUnsetButton(
    QObject* receiver,
    QCheckBox* check,
    const QString& key,
    std::function<QString()> currentSection,
    std::function<bool()> isLoading,
    std::function<ConfigEditorCore::ConfigDocument*()> getDocument,
    std::function<QString(const QString&)> deprecatedViewportAlias,
    bool (*parseBool)(const QString&, bool),
    std::function<void()> markDirty)
{
    // Audit 2026-10-17: a named profile's own tick can be removed again
    // ("Not set"), so the default profile's value (or VP's) applies. The
    // button sits inside the check box's row, right of its indicator.
    auto* unset = new QToolButton(check);
    unset->setObjectName(check->objectName() + QStringLiteral(".unset"));
    unset->setText(QStringLiteral("Not set"));
    unset->setToolTip(QStringLiteral(
        "Removes this profile's setting: the default profile's value (or the built-in default) applies."));
    {
        auto* inner = new QHBoxLayout(check);
        inner->setContentsMargins(28, 0, 0, 0);
        inner->addWidget(unset);
        inner->addStretch(1);
    }
    unset->setVisible(false);
    QObject::connect(unset, &QToolButton::clicked, receiver,
        [key, currentSection, isLoading, getDocument, deprecatedViewportAlias, parseBool, markDirty, check, unset]()
    {
        const QString section = currentSection();
        ConfigEditorCore::ConfigDocument* doc = getDocument();
        if (isLoading() || section.isEmpty() || !doc) return;
        const QString alias = deprecatedViewportAlias(key);
        if (!alias.isEmpty())
            doc->RemoveKnown(section.toStdString(), alias.toStdString().c_str());
        doc->RemoveKnown(section.toStdString(), key.toStdString().c_str());
        {
            const QSignalBlocker blocker(check);
            check->setChecked(parseBool(check->property("inheritedValue").toString(), false));
        }
        check->setProperty("inherited", true);
        check->style()->unpolish(check);
        check->style()->polish(check);
        unset->setVisible(false);
        markDirty();
    });
    QObject::connect(check, &QCheckBox::toggled, receiver,
        [key, currentSection, isLoading, getDocument, deprecatedViewportAlias, markDirty, check, unset](bool checked)
    {
        const QString section = currentSection();
        ConfigEditorCore::ConfigDocument* doc = getDocument();
        if (isLoading() || section.isEmpty() || !doc) return;
        unset->setVisible(check->property("namedProfile").toBool());
        if (check->property("inherited").toBool())
        {
            check->setProperty("inherited", false);
            check->style()->unpolish(check);
            check->style()->polish(check);
        }
        const QString alias = deprecatedViewportAlias(key);
        if (!alias.isEmpty())
            doc->RemoveKnown(section.toStdString(), alias.toStdString().c_str());
        doc->SetKnown(section.toStdString(), key.toStdString().c_str(), checked ? "true" : "false");
        markDirty();
    });
}

void NormalizeSwitchRefreshRateChoice(QComboBox* switchRate, const QString& rawRateValue)
{
    // Unset is VP's default, Full Screen Only: shown, not written (audit 2026-10-17).
    // The runtime's own aliases show as what they mean, also without writing:
    // true/yes/on/1/full_screen_only = Full Screen Only, false/no/off/0 = Never.
    const QString rawRate = rawRateValue.trimmed().toLower();
    QString shownRate;
    if (rawRate.isEmpty() || rawRate == QStringLiteral("true") || rawRate == QStringLiteral("yes") ||
        rawRate == QStringLiteral("on") || rawRate == QStringLiteral("1") ||
        rawRate == QStringLiteral("full_screen_only"))
        shownRate = QStringLiteral("fullscreen_only");
    else if (rawRate == QStringLiteral("false") || rawRate == QStringLiteral("no") ||
        rawRate == QStringLiteral("off") || rawRate == QStringLiteral("0"))
        shownRate = QStringLiteral("never");
    if (!shownRate.isEmpty())
    {
        const QSignalBlocker blocker(switchRate);
        // bindChoiceField appended the alias as a custom item; the alias is not a choice.
        for (int i = switchRate->count() - 1; i >= 0; --i)
            if (!rawRate.isEmpty() && switchRate->itemData(i).toString().trimmed().toLower() == rawRate &&
                rawRate != shownRate)
                switchRate->removeItem(i);
        switchRate->setCurrentIndex(switchRate->findData(shownRate));
    }
}

void AddEdgeBlankingRows(
    QFormLayout* form,
    const std::function<QLineEdit*(const QString&, const QString&, const QString&)>& addText,
    const std::function<QLabel*(const QString&)>& makeHelpLabel)
{
    for (const auto& blank : {
        std::make_pair(QStringLiteral("Blank left edge"), QStringLiteral("blank_left")),
        std::make_pair(QStringLiteral("Blank right edge"), QStringLiteral("blank_right")),
        std::make_pair(QStringLiteral("Blank top edge"), QStringLiteral("blank_top")),
        std::make_pair(QStringLiteral("Blank bottom edge"), QStringLiteral("blank_bottom")) })
    {
        auto* blankEdge = addText(blank.first, blank.second, QStringLiteral("px"));
        blankEdge->setValidator(new QIntValidator(0, 4000, blankEdge));
        blankEdge->setToolTip(QStringLiteral(
            "Output pixels at this panel edge that are always black. The picture "
            "is scaled into the remaining area, so nothing is cut off."));
    }
    form->addRow(QString(), makeHelpLabel(QStringLiteral(
        "Use for panel edges the display cannot show cleanly. Ignored if the "
        "blanked area would exceed half the output width or height.")));
}
} // namespace ConfigEditorFormHelpers
