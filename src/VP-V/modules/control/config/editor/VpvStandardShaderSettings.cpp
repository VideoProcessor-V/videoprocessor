// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <ConfigEditorCore.h>
#include <VP-V/modules/control/config/editor/Helpers.h>

#include <QCheckBox>
#include <QCoreApplication>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFileInfo>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QList>
#include <QObject>
#include <QPushButton>
#include <QRegularExpression>
#include <QSizePolicy>
#include <QSpinBox>
#include <QString>
#include <QStringList>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <vector>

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

std::shared_ptr<std::function<void()>> AttachStandardShaderSettingsPanel(const StandardShaderSettingsArgs& args)
{
    // The selected shader's own settings (its //!PARAM blocks): description,
    // range and default from the shader file, saved as param_<name> - the
    // same keys the custom parameter table below shows.
    auto* settingsTitle = new QLabel(QStringLiteral("Shader settings"));
    settingsTitle->setObjectName(QStringLiteral("config.shader.standard.settings_title"));
    auto* settingsBox = new QWidget;
    settingsBox->setObjectName(QStringLiteral("config.shader.standard.settings"));
    auto* settingsForm = new QFormLayout(settingsBox);
    settingsForm->setContentsMargins(0, 0, 0, 0);
    settingsForm->setHorizontalSpacing(18);
    settingsForm->setVerticalSpacing(8);
    auto* settingsNote = args.makeHelpLabel(QString());
    settingsNote->setObjectName(QStringLiteral("config.shader.standard.settings_note"));
    auto* settingsReset = new QPushButton(QStringLiteral("Reset to shader defaults"));
    settingsReset->setObjectName(QStringLiteral("config.shader.standard.settings_reset"));
    settingsReset->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    args.detailsLayout->addWidget(settingsTitle);
    args.detailsLayout->addWidget(settingsBox);
    args.detailsLayout->addWidget(settingsNote);
    args.detailsLayout->addWidget(settingsReset, 0, Qt::AlignLeft);
    // Owner 2026-10-16: for the shaders VP adds to, a list of VP's add-ons for the selected shader -
    // the relative GPU cost (+ small, ++ moderate, +++ large; from earlier measurements), whether the
    // motion (the de-judder's vectors) must be on, whether it is recommended, and where it is set.
    auto* addonsLabel = new QLabel;
    addonsLabel->setObjectName(QStringLiteral("config.shader.standard.addons"));
    addonsLabel->setWordWrap(true);
    addonsLabel->setTextFormat(Qt::RichText);
    addonsLabel->setVisible(false);
    args.detailsLayout->addWidget(addonsLabel);

    auto reloadSettings = std::make_shared<std::function<void()>>();
    auto shaderFile = [configPathFn = args.configPath](const QString& name)
    {
        // VP loads shaders from the shaders folder next to VideoProcessor.exe;
        // Config lives in that folder's config subfolder or beside it.
        const QStringList candidates = {
            QDir(QFileInfo(configPathFn()).absolutePath()).filePath(QStringLiteral("shaders/") + name),
            QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("shaders/") + name),
            QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("../shaders/") + name) };
        for (const QString& candidate : candidates)
            if (QFileInfo::exists(candidate)) return candidate;
        return QString();
    };
    *reloadSettings = [args, settingsTitle, settingsBox, settingsForm, settingsNote,
        settingsReset, shaderFile, addonsLabel]
    {
        while (settingsForm->rowCount() > 0) settingsForm->removeRow(0);
        const QString name = args.glsl->text().trimmed();
        const QString section = args.currentSection();
        const bool available = !section.isEmpty();
        {
            // VP's add-ons for this shader: name, GPU cost, motion needed, recommended, where.
            struct Addon { const char* name; const char* cost; const char* motion; const char* recommended; const char* where; };
            std::vector<Addon> addons;
            const QString file = name.toLower();
            if (file.contains(QStringLiteral("ssimdownscaler")))
                addons = {
                    { "SSIM / faithful blend", "++", "no", "yes, for grainy film", "VP Renderer: Adaptive downscale" },
                    { "Grain-true filter: Auto (polar where able) / 1D", "Auto ++ (about 2.4 ms more), 1D +", "no", "Auto", "Adaptive downscale" },
                    { "Grain map from motion", "+ with the de-judder on; +++ with it off (runs the matcher, about 5.5 ms at 4K)", "yes", "yes, with the de-judder on", "Adaptive downscale" },
                    { "Blend chroma too", "+", "no", "no (can fringe colour)", "Adaptive downscale" },
                    // audit 2026-10-16: these switches moved out of Fixes under test.
                    { "Steady SSIM detail", "+", "yes", "yes (default on)", "Adaptive downscale" },
                    { "Gentler on poor streams", "negligible", "no", "yes (default on)", "Adaptive downscale" } };
            else if (file.contains(QStringLiteral("fsrcnnx")) || file.contains(QStringLiteral("artcnn")))
                addons = {
                    { "CNN / faithful blend", "++", "no", "optional", "VP Renderer: Adaptive upscale" },
                    { "Steady CNN detail", "+", "yes", "yes (default on)", "Adaptive upscale" },
                    { "Gentler on poor streams", "negligible", "no", "yes (default on)", "Adaptive downscale (SSIM and CNN)" } };
            else if (file.contains(QStringLiteral("ssimsuperres")))
                addons = {
                    { "SuperRes strength follows grain (with the CNN / faithful blend on)", "negligible", "no", "yes (default on)", "Adaptive upscale" } };
            else if (file.contains(QStringLiteral("sigma-delta")) || file.contains(QStringLiteral("sigma_delta")))
                addons = {
                    { "Dither carried along the motion", "+", "yes", "yes (default auto)", "VP Renderer: Temporal dither" } };
            if (available && !addons.empty())
            {
                QString html = QStringLiteral("<b>VP add-ons for this shader</b> (GPU cost: + small, ++ moderate, +++ large)"
                    "<table cellspacing='0' cellpadding='3'><tr><th align='left'>Add-on</th><th align='left'>Cost</th>"
                    "<th align='left'>Needs motion</th><th align='left'>Recommended</th><th align='left'>Set in</th></tr>");
                for (const Addon& a : addons)
                    html += QStringLiteral("<tr><td>%1</td><td>%2</td><td>%3</td><td>%4</td><td>%5</td></tr>")
                        .arg(QString::fromUtf8(a.name), QString::fromUtf8(a.cost), QString::fromUtf8(a.motion),
                            QString::fromUtf8(a.recommended), QString::fromUtf8(a.where));
                html += QStringLiteral("</table>\"Needs motion\": uses the de-judder's vectors (film profiles); without them it does nothing or measures per frame.");
                addonsLabel->setText(html);
                addonsLabel->setVisible(true);
            }
            else
                addonsLabel->setVisible(false);
        }
        settingsTitle->setVisible(available);
        settingsBox->setVisible(false);
        settingsReset->setVisible(false);
        settingsNote->setVisible(available);
        if (!available) return;
        if (name.isEmpty())
        {
            settingsNote->setText(QStringLiteral("Set the VP Renderer shader file to see its settings."));
            return;
        }
        const bool isRemote = args.isRemote();
        const QString path = isRemote ? QString() : shaderFile(name);
        bool found = false;
        const QList<GlslShaderParameter> parameters = path.isEmpty() ?
            QList<GlslShaderParameter>() : readGlslShaderParameters(path, found);
        if (!found)
        {
            settingsNote->setText(isRemote ?
                QStringLiteral("The shader files are on the VP computer; use Custom parameters below.") :
                QStringLiteral("%1 was not found in VP's shaders folder.").arg(name));
            return;
        }
        if (parameters.isEmpty())
        {
            settingsNote->setText(QStringLiteral("This shader has no adjustable settings."));
            return;
        }
        settingsNote->setVisible(false);
        settingsBox->setVisible(true);
        settingsReset->setVisible(true);
        for (const GlslShaderParameter& parameter : parameters)
        {
            const QString key = QStringLiteral("param_") + parameter.name;
            bool configured = false;
            const double stored = args.getValue(section, key).toDouble(&configured);
            const double minimum = parameter.hasMinimum ? parameter.minimum : -1.0e6;
            const double maximum = parameter.hasMaximum ? parameter.maximum : 1.0e6;
            const double current = std::max(minimum, std::min(configured ? stored : parameter.defaultValue, maximum));
            QWidget* control = nullptr;
            const QString objectName = QStringLiteral("config.shader.standard.setting.") + parameter.name;
            const auto save = [args, key](const QString& text)
            {
                const QString sec = args.currentSection();
                ConfigEditorCore::ConfigDocument* doc = args.getDocument();
                if (args.isLoading() || sec.isEmpty() || !doc) return;
                doc->SetKnown(sec.toStdString(), key.toLocal8Bit().constData(),
                    text.toLocal8Bit().constData());
                args.markDirty();
                (*args.refreshRawParameters)();
            };
            // An on/off setting: range 0-1 and a description that says what 0
            // or 1 means ("1 = ...", "0 for ..."). A tick box, not 0.000-1.000.
            const bool toggle = parameter.hasMinimum && parameter.hasMaximum &&
                parameter.minimum == 0.0 && parameter.maximum == 1.0 &&
                QRegularExpression(QStringLiteral("^\\s*[01]\\s*(=|for\\b|when\\b)"))
                    .match(parameter.description).hasMatch();
            if (toggle)
            {
                auto* check = new QCheckBox;
                check->setChecked(current >= 0.5);
                check->setAccessibleName(parameter.description);
                QObject::connect(check, &QCheckBox::toggled, args.receiver,
                    [save](bool on) { save(on ? QStringLiteral("1") : QStringLiteral("0")); });
                control = check;
            }
            else if (parameter.integer)
            {
                auto* spin = new QSpinBox;
                spin->setRange(static_cast<int>(minimum), static_cast<int>(maximum));
                spin->setValue(static_cast<int>(std::lround(current)));
                QObject::connect(spin, qOverload<int>(&QSpinBox::valueChanged), args.receiver,
                    [save](int number) { save(QString::number(number)); });
                control = spin;
            }
            else
            {
                auto* spin = new QDoubleSpinBox;
                spin->setDecimals(3);
                spin->setRange(minimum, maximum);
                spin->setSingleStep(parameter.hasMinimum && parameter.hasMaximum ?
                    std::max(0.001, (maximum - minimum) / 100.0) : 0.1);
                spin->setValue(current);
                QObject::connect(spin, qOverload<double>(&QDoubleSpinBox::valueChanged), args.receiver,
                    [save](double number) { save(QString::number(number, 'g', 6)); });
                control = spin;
            }
            control->setObjectName(objectName);
            control->setMaximumWidth(120);
            control->setToolTip(QStringLiteral("%1 (default %2)").arg(key)
                .arg(parameter.defaultValue, 0, 'g', 6));
            settingsForm->addRow(parameter.description.isEmpty() ? parameter.name : parameter.description, control);
        }
    };
    QObject::connect(args.glsl, &QLineEdit::textChanged, args.receiver, [reloadSettings] { (*reloadSettings)(); });
    QObject::connect(settingsReset, &QPushButton::clicked, args.receiver, [args, reloadSettings, shaderFile]
    {
        const QString sec = args.currentSection();
        ConfigEditorCore::ConfigDocument* doc = args.getDocument();
        if (sec.isEmpty() || !doc) return;
        bool found = false;
        for (const GlslShaderParameter& parameter :
            readGlslShaderParameters(shaderFile(args.glsl->text().trimmed()), found))
            doc->RemoveKnown(sec.toStdString(),
                (QStringLiteral("param_") + parameter.name).toLocal8Bit().constData());
        args.markDirty();
        (*reloadSettings)();
        (*args.refreshRawParameters)();
    });
    return reloadSettings;
}
} // namespace ConfigEditorShaderSettings
