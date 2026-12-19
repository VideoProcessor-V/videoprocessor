// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <VP-V/modules/control/config/editor/Helpers.h>

#include <VP-V/modules/input/queue_timing/QueueLatency.h>
#include <RendererProfileConfig.h>

#include <QApplication>
#include <QFile>
#include <QIODevice>
#include <QLineEdit>
#include <QList>
#include <QSignalBlocker>
#include <QString>
#include <QLocale>
#include <QStringList>
#include <QWidget>

#include <string>

bool sandboxPreview()
{
    return qApp && qApp->property("vpSandboxPreview").toBool();
}

QString queueLatencyNoteText(int milliseconds)
{
    if (milliseconds <= 0)
        return QStringLiteral(
            // audit 2026-10-16: Target frames moved out of Advanced (Queue target: By frames).
            "Off: the queue holds Target frames (Queue target: By frames), so the delay changes with the frame rate.");
    QStringList parts;
    const struct { const char* name; double rate; } rates[] = {
        { "24p", 24000.0 / 1001.0 }, { "25p", 25.0 }, { "30p", 30000.0 / 1001.0 },
        { "50p", 50.0 }, { "60p", 60000.0 / 1001.0 } };
    for (const auto& rate : rates)
    {
        const size_t frames = QueueLatency::FramesForLatency(milliseconds, rate.rate);
        parts << QStringLiteral("%1 %2 frames (%3 ms)").arg(QString::fromLatin1(rate.name))
            .arg(frames).arg(qRound(QueueLatency::EffectiveLatencyMs(frames, rate.rate)));
    }
    return QStringLiteral(
        "Real delay, in whole frames: %1. Set the audio delay once to match. "
        "A profile's own Target frames (like Low latency's 1) still wins over a delay it would inherit.")
        .arg(parts.join(QStringLiteral(", ")));
}

void showCanonicalShortcutSpelling(QWidget* root)
{
    if (!root) return;
    for (QLineEdit* edit : root->findChildren<QLineEdit*>())
    {
        const QString name = edit->objectName();
        if (!name.startsWith(QStringLiteral("config.shortcuts.")) &&
            !name.endsWith(QStringLiteral(".shortcut")) &&
            !name.endsWith(QStringLiteral(".cycle_shortcut")))
            continue;
        const QString trimmed = edit->text().trimmed();
        QString canonical = trimmed;
        if (!trimmed.isEmpty())
        {
            std::string normalized;
            if (RendererProfileConfig::CanonicalizeKeyChord(trimmed.toStdString(), normalized))
                canonical = QString::fromStdString(normalized);
        }
        if (canonical == edit->text()) continue;
        const QSignalBlocker blocker(edit);
        edit->setText(canonical);
    }
}

QString retiredChoiceTarget(const QString& key, const QString& value)
{
    if (key == QStringLiteral("dejudder_even_rates"))
    {
        if (value.compare(QStringLiteral("30"), Qt::CaseInsensitive) == 0) return QStringLiteral("whole");
        if (value.compare(QStringLiteral("30_and_29.97"), Qt::CaseInsensitive) == 0) return QStringLiteral("whole_and_1001");
    }
    return {};
}

QList<GlslShaderParameter> readGlslShaderParameters(const QString& path, bool& found)
{
    QList<GlslShaderParameter> parameters;
    QFile file(path);
    found = file.open(QIODevice::ReadOnly | QIODevice::Text);
    if (!found) return parameters;
    GlslShaderParameter current;
    bool inParameter = false;
    for (QString line : QString::fromUtf8(file.readAll()).split(u'\n'))
    {
        line = line.trimmed();
        if (line.startsWith(QStringLiteral("//!")))
        {
            const QString header = line.mid(3);
            const int space = header.indexOf(u' ');
            const QString key = (space < 0 ? header : header.left(space)).toUpper();
            const QString argument = space < 0 ? QString() : header.mid(space + 1).trimmed();
            if (key == QStringLiteral("PARAM"))
            {
                current = GlslShaderParameter();
                current.name = argument;
                inParameter = !argument.isEmpty();
            }
            else if (!inParameter) continue;
            else if (key == QStringLiteral("DESC")) current.description = argument;
            else if (key == QStringLiteral("TYPE"))
                current.integer = !argument.contains(QStringLiteral("float"), Qt::CaseInsensitive);
            else if (key == QStringLiteral("MINIMUM"))
                current.minimum = QLocale::c().toDouble(argument, &current.hasMinimum);
            else if (key == QStringLiteral("MAXIMUM"))
                current.maximum = QLocale::c().toDouble(argument, &current.hasMaximum);
            else inParameter = false;
            continue;
        }
        if (!inParameter || line.isEmpty()) continue;
        bool numeric = false;
        current.defaultValue = QLocale::c().toDouble(line, &numeric);
        if (numeric) parameters.push_back(current);
        inParameter = false;
    }
    return parameters;
}
