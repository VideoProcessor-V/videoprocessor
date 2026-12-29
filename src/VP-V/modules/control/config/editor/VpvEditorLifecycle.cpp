// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <VideoProcessor-Config/ConfigEditorWindow.h>
#include <VideoProcessor-Config/ProfileListController.h>
#include <VP-V/modules/control/config/editor/VpvConfigEditorAccess.h>
#include <VP-V/modules/control/config/editor/VpvConfigEditorState.h>
#include <VP-V/modules/control/config/editor/Helpers.h>
#include <VP-V/modules/control/config/editor/RetiredChoiceMigration.h>
#include <VP-V/modules/control/config/editor/SharpResidualMigration.h>
#include <VP-V/modules/control/config/editor/VpvShortcutValidation.h>
#include <VP-V/modules/control/config/editor/VpvStandardShaderSettings.h>
#include <VP-V/modules/control/config/VpvApplyPolicy.h>
#include <VP-V/modules/control/config/VpvProfilePolicy.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/config/VpvStartupSchema.h>
#include <VP-V/core/lib/ShortcutDefaults.h>
#include <VP-V/gui/VpExtendedShortcuts.h>
#include <VP-V/modules/control/config/config_pages/VpvBothPathwayCards.h>
#include <VP-V/modules/control/config/config_pages/VpvConfigProviders.h>
#include <VP-V/modules/control/config/config_pages/VpvDitherChoiceSet.h>
#include <VP-V/modules/control/config/config_pages/VpvGeneralPageCards.h>
#include <VP-V/modules/control/config/config_pages/VpvProfileUseRows.h>
#include <VP-V/modules/control/config/config_pages/VpvQueueBillGrey.h>
#include <VP-V/modules/control/config/config_pages/VpvQueueRows.h>
#define VPV_RENDERING_DEFAULTS_PURE
#include <VP-V/modules/control/config/config_pages/VpvRenderingDefaults.h>
#include <VP-V/modules/control/config/config_pages/VpvRenderingProfileSections.h>
#include <VP-V/modules/control/config/config_pages/VpvScalingRows.h>
#include <VP-V/modules/control/config/config_pages/VpvSection.h>
#include <VP-V/modules/control/config/config_pages/VpvTierTable.generated.h>
#include <VP-V/modules/drive/led_compensation/VpvDynamicDriveSection.h>
#include <VP-V/core/OriginalPathway.h>
#include <VP-V/core/lib/RefreshKey.h>
#include <VP-V/host/ConfigPageHost.h>

#include <ConfigEditorCore.h>
#include <ConfigFile.h>
#include <ConfigurationApplyPolicy.h>
#include <QualityProfileMigration.h>
#include <RendererProfileConfig.h>

#include <QAbstractButton>
#include <QAbstractItemModel>
#include <QAbstractItemView>
#include <QAbstractSpinBox>
#include <QAction>
#include <QButtonGroup>
#include <QByteArray>
#include <QCheckBox>
#include <QChildEvent>
#include <QComboBox>
#include <QCoreApplication>
#include <QDateTime>
#include <QDialog>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QIODevice>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QRadioButton>
#include <QResizeEvent>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSizePolicy>
#include <QSpinBox>
#include <QStackedWidget>
#include <QString>
#include <QLocale>
#include <QStringList>
#include <QStyle>
#include <QThread>
#include <QShowEvent>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace ConfigEditorFormHelpers
{
void AddEdgeBlankingRows(
    QFormLayout* form,
    const std::function<QLineEdit*(const QString&, const QString&, const QString&)>& addText,
    const std::function<QLabel*(const QString&)>& makeHelpLabel);
}

namespace Vpv
{
	bool FoldLegacyInputPolicy(ConfigEditorCore::ConfigDocument& document);
}

// Defined in src/VP-V/core/AtomicFileFlush.cpp.
bool TryFlushAtomicTempFileW(const std::wstring& path, unsigned long* win32ErrorOut = nullptr);

namespace
{
constexpr const char* kSnapshotSectionOrderKey = "\x1eprofile_section_order";
// GENERAL-REF: UI 2-column card-grid logical px breakpoint matching ConfigEditorWindow.cpp::kResponsiveContentWidth (not video resolution)
constexpr int kResponsiveContentWidth = 720;
// GENERAL-REF: Detached VP-V dialog left navigation rail width matching ConfigEditorWindow's 172px sidebar budget so 760x540 fits cleanly.
constexpr int kVpvDialogSidebarWidth = 168;
// GENERAL-REF: Page horizontal margin matching ConfigEditorWindow.cpp::kPageMargin (16 px).
constexpr int kVpvPageMargin = 16;

std::map<const ConfigEditorWindow*, std::unique_ptr<VpvEditorInternal::WindowState>>& stateRegistry()
{
    static std::map<const ConfigEditorWindow*, std::unique_ptr<VpvEditorInternal::WindowState>> states;
    return states;
}

using PendingRenameList = std::vector<std::pair<std::string, std::string>>;

std::map<const ConfigEditorWindow*, PendingRenameList>& pendingHostRenamesRegistry()
{
    static std::map<const ConfigEditorWindow*, PendingRenameList> renames;
    return renames;
}

std::set<const ConfigEditorWindow*>& hostSaveInProgressSet()
{
    static std::set<const ConfigEditorWindow*> active;
    return active;
}

VpvConfigEditorAccess::HostOverwritePromptFn& hostOverwritePromptHook()
{
    static VpvConfigEditorAccess::HostOverwritePromptFn hook;
    return hook;
}

VpvConfigEditorAccess::RefreshKeyMigrationPromptFn& refreshKeyMigrationPromptHook()
{
    static VpvConfigEditorAccess::RefreshKeyMigrationPromptFn hook;
    return hook;
}

void appendHostRename(PendingRenameList& list, const std::string& oldSec, const std::string& newSec)
{
    const std::string normOld = ConfigFile::NormalizeName(oldSec);
    const std::string normNew = ConfigFile::NormalizeName(newSec);
    if (normOld.empty() || normNew.empty() || normOld == normNew)
        return;
    // F46: preserve exact sequential order so swaps (A->tmp, B->A, tmp->B) and chains replay accurately.
    list.emplace_back(oldSec, newSec);
}

class VpvResponsiveCardGrid final : public QWidget
{
public:
    VpvResponsiveCardGrid()
    {
        layout_ = new QGridLayout(this);
        layout_->setContentsMargins(0, 0, 0, 0);
        layout_->setHorizontalSpacing(14);
        layout_->setVerticalSpacing(14);
        layout_->setAlignment(Qt::AlignTop);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Maximum);
    }

    void addCard(QWidget* card)
    {
        if (!card) return;
        card->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
        if (card->layout()) card->layout()->setAlignment(Qt::AlignTop);
        cards_.push_back(card);
        reflow(width());
    }

protected:
    void resizeEvent(QResizeEvent* event) override
    {
        QWidget::resizeEvent(event);
        reflow(event->size().width());
    }

private:
    void reflow(int availableWidth)
    {
        if (reflowing_) return;
        reflowing_ = true;
        struct ReflowGuard { bool& active; ~ReflowGuard() { active = false; } } guard{ reflowing_ };
        const int threshold = kResponsiveContentWidth + (columns_ == 1 ? 40 : 0);
        const int columns = cards_.size() > 1 && availableWidth >= threshold ? 2 : 1;
        if (columns != columns_ || layout_->count() != cards_.size())
        {
            columns_ = columns;
            for (QWidget* card : cards_) layout_->removeWidget(card);
            for (int index = 0; index < cards_.size(); ++index)
                layout_->addWidget(cards_[index], index / columns_, index % columns_, Qt::AlignTop);
            for (int column = 0; column < 2; ++column)
                layout_->setColumnStretch(column, column < columns_ ? 1 : 0);
        }
        for (QWidget* card : cards_) card->setMinimumHeight(0);
        for (int row = 0; row < cards_.size(); ++row) layout_->setRowMinimumHeight(row, 0);
        if (columns_ != 2) return;
        layout_->activate();
        const int rowCount = (cards_.size() + columns_ - 1) / columns_;
        for (int row = 0; row < rowCount; ++row) layout_->setRowMinimumHeight(row, 0);
        for (int first = 0; first < cards_.size(); first += columns_)
        {
            const int second = first + 1;
            const int rowHeight = second < cards_.size() ?
                qMax(cards_[first]->sizeHint().height(), cards_[second]->sizeHint().height()) :
                cards_[first]->sizeHint().height();
            layout_->setRowMinimumHeight(first / columns_, rowHeight);
            cards_[first]->setMinimumHeight(rowHeight);
            if (second < cards_.size()) cards_[second]->setMinimumHeight(rowHeight);
        }
    }

    QGridLayout* layout_ = nullptr;
    QList<QWidget*> cards_;
    int columns_ = 0;
    bool reflowing_ = false;
};

QString vpvControlName(const QString& section, const QString& key)
{
    return QStringLiteral("config.%1.%2").arg(section, key);
}

QLabel* vpvHelpLabel(const QString& text)
{
    auto* label = new QLabel(text);
    label->setProperty("help", true);
    label->setWordWrap(true);
    return label;
}

QString vpvAccessibleSettingName(QString key)
{
    key.replace(u'_', u' ');
    key.replace(u'.', u' ');
    if (!key.isEmpty()) key[0] = key[0].toUpper();
    return key;
}

QString vpvFriendlyChoiceLabel(const QString& raw)
{
    const QString trimmed = raw.trimmed();
    const QString lower = trimmed.toLower();
    if (lower.isEmpty()) return QStringLiteral("Not set");
    if (lower == QStringLiteral("auto")) return QStringLiteral("Auto");
    if (lower == QStringLiteral("on")) return QStringLiteral("On");
    if (lower == QStringLiteral("off")) return QStringLiteral("Off");
    if (lower == QStringLiteral("true")) return QStringLiteral("On");
    if (lower == QStringLiteral("false")) return QStringLiteral("Off");
    if (lower == QStringLiteral("blue_noise")) return QStringLiteral("Blue noise");
    if (lower == QStringLiteral("ordered_fixed")) return QStringLiteral("Ordered (fixed)");
    if (lower == QStringLiteral("white_noise")) return QStringLiteral("White noise");
    if (lower == QStringLiteral("catmull_rom")) return QStringLiteral("Catmull-Rom");
    if (lower == QStringLiteral("ewa_lanczos")) return QStringLiteral("EWA Lanczos");
    if (lower == QStringLiteral("ewa_lanczossharp")) return QStringLiteral("EWA Lanczos sharp");
    QString text = trimmed;
    text.replace(u'_', u' ');
    if (!text.isEmpty()) text[0] = text[0].toUpper();
    return text;
}

bool vpvParseBool(const QString& raw, bool fallback)
{
    const QString lower = raw.trimmed().toLower();
    if (lower == QStringLiteral("true") || lower == QStringLiteral("1") ||
        lower == QStringLiteral("yes") || lower == QStringLiteral("on"))
        return true;
    if (lower == QStringLiteral("false") || lower == QStringLiteral("0") ||
        lower == QStringLiteral("no") || lower == QStringLiteral("off"))
        return false;
    return fallback;
}

bool hasVpvConfigProviders()
{
    return ConfigPageHost::Find<Vpv::ManagedBillGrey>() != nullptr ||
        ConfigPageHost::Find<Vpv::QueueBillGrey>() != nullptr ||
        ConfigPageHost::Find<Vpv::LedDrivePage>() != nullptr ||
        ConfigPageHost::Find<Vpv::CalibrationPage>() != nullptr;
}

bool hasAnyConfigProviders()
{
    return !ConfigPageHost::Detail::Registry().empty();
}

std::vector<std::string> sectionNamesAllowingBom(const ConfigEditorCore::ConfigDocument& document)
{
    std::vector<std::string> result;
    for (size_t i = 0; i < document.lines.size(); ++i)
    {
        std::string raw = document.lines[i];
        if (i == 0 && raw.size() >= 3 &&
            static_cast<unsigned char>(raw[0]) == 0xEF &&
            static_cast<unsigned char>(raw[1]) == 0xBB &&
            static_cast<unsigned char>(raw[2]) == 0xBF)
        {
            raw.erase(0, 3);
        }
        const std::string text = ConfigFile::Trim(ConfigEditorCore::ConfigDocument::StripComment(raw));
        if (text.size() >= 2 && text.front() == '[' && text.back() == ']')
            result.push_back(text.substr(1, text.size() - 2));
    }
    return result;
}

std::vector<std::pair<std::string, std::string>> sectionSettingsAllowingEquals(
    const ConfigEditorCore::ConfigDocument& document,
    const std::string& wantedSection)
{
    std::vector<std::pair<std::string, std::string>> result;
    const std::string normalizedWanted = ConfigFile::NormalizeName(wantedSection);
    bool inside = false;
    for (size_t i = 0; i < document.lines.size(); ++i)
    {
        std::string raw = document.lines[i];
        if (i == 0 && raw.size() >= 3 &&
            static_cast<unsigned char>(raw[0]) == 0xEF &&
            static_cast<unsigned char>(raw[1]) == 0xBB &&
            static_cast<unsigned char>(raw[2]) == 0xBF)
        {
            raw.erase(0, 3);
        }
        const std::string text = ConfigFile::Trim(ConfigEditorCore::ConfigDocument::StripComment(raw));
        if (text.size() >= 2 && text.front() == '[' && text.back() == ']')
        {
            inside = ConfigFile::NormalizeName(text.substr(1, text.size() - 2)) == normalizedWanted;
            continue;
        }
        if (!inside || text.empty())
            continue;
        const size_t colon = text.find(':');
        const size_t equal = text.find('=');
        const size_t sep = colon == std::string::npos ? equal :
            (equal == std::string::npos ? colon : (std::min)(colon, equal));
        if (sep == std::string::npos)
            continue;
        const std::string key = ConfigFile::Trim(text.substr(0, sep));
        if (!key.empty())
            result.emplace_back(key, ConfigFile::Trim(text.substr(sep + 1)));
    }
    return result;
}

std::map<std::string, std::map<std::string, std::string>> captureLifecycleSnapshot(
    const ConfigEditorCore::ConfigDocument& document)
{
    std::map<std::string, std::map<std::string, std::string>> snapshot;
    const std::vector<std::string> orderedSections = sectionNamesAllowingBom(document);
    std::map<std::string, size_t> profileOrder;
    for (const std::string& section : orderedSections)
    {
        snapshot[section];
        const std::string profileGroup =
            ConfigurationApplyPolicy::OrderedProfileGroup(section);
        if (!profileGroup.empty())
            snapshot[section][kSnapshotSectionOrderKey] =
                std::to_string(profileOrder[profileGroup]++);
        for (const auto& setting : sectionSettingsAllowingEquals(document, section))
            snapshot[section][setting.first] = setting.second;
    }
    return snapshot;
}

QFormLayout* createStagedForm(QWidget* parent)
{
    auto* form = new QFormLayout(parent);
    form->setContentsMargins(0, 0, 0, 0);
    form->setHorizontalSpacing(14);
    form->setVerticalSpacing(8);
    form->setRowWrapPolicy(QFormLayout::WrapLongRows);
    return form;
}

QString profileDisplayLabel(const QString& sectionPrefix, const QString& section)
{
    if (section.compare(sectionPrefix, Qt::CaseInsensitive) == 0)
        return QStringLiteral("Default");
    const QString dotPrefix = sectionPrefix + QLatin1Char('.');
    if (section.startsWith(dotPrefix, Qt::CaseInsensitive))
        return section.mid(dotPrefix.size());
    return section;
}

// 0-based page directory for VpvConfigDialog's own QStackedWidget (never shares indices with Bill's 23 pages).
class DialogPageDirectory
{
public:
    struct SubPageInfo
    {
        QString name, parent, group, description;
    };

    void reset()
    {
        names_.clear();
        subPages_.clear();
        unitCards_.clear();
    }

    int index(const QString& name) const
    {
        return names_.indexOf(name);
    }

    QString name(int index) const
    {
        return (index >= 0 && index < names_.size()) ? names_.at(index) : QString();
    }

    int append(QStackedWidget* pages, const QString& name, QWidget* page)
    {
        const int idx = pages->addWidget(page);
        names_.push_back(name);
        return idx;
    }

    int appendProviderPages(QStackedWidget* pages, ConfigPageHost::ConfigFormApi& api)
    {
        std::vector<ConfigPageHost::ConfigPage> extra;
        ConfigPageHost::AppendPages(api, extra);
        int added = 0;
        for (const ConfigPageHost::ConfigPage& page : extra)
        {
            if (!page.widget || page.name.isEmpty())
            {
                delete page.widget;
                continue;
            }
            append(pages, page.name, page.widget);
            if (!page.parentPage.isEmpty())
                subPages_.push_back({ page.name, page.parentPage, page.group, page.description });
            ++added;
        }
        return added;
    }

    std::vector<SubPageInfo> subPagesOf(const QString& parent, const QString& group = QString()) const
    {
        std::vector<SubPageInfo> found;
        for (const SubPageInfo& sub : subPages_)
            if (sub.parent == parent && (group.isEmpty() || sub.group.compare(group, Qt::CaseInsensitive) == 0))
                found.push_back(sub);
        return found;
    }

    std::vector<Vpv::UnitCard>& unitCardStash() { return unitCards_; }

    std::vector<Vpv::UnitCard> takeUnitCards(const QString& unit)
    {
        std::vector<Vpv::UnitCard> taken, kept;
        for (const Vpv::UnitCard& card : unitCards_)
            (card.unit == unit ? taken : kept).push_back(card);
        unitCards_.swap(kept);
        return taken;
    }

    template <class AddLeaf>
    void addNavigationLeaves(AddLeaf&& addLeaf) const
    {
        for (const QString& title : names_)
        {
            bool sub = false;
            for (const SubPageInfo& info : subPages_)
                sub = sub || info.name == title;
            if (sub) continue;
            QPushButton* button = addLeaf(title, index(title));
            if (title != QStringLiteral("VP-V")) continue;
            button->setObjectName(QStringLiteral("config.openVpv"));
            for (const SubPageInfo& info : subPages_)
            {
                if (info.parent != title) continue;
                QPushButton* child = addLeaf(info.name, index(info.name));
                child->setProperty("vpvChild", true);
                child->setProperty("vpvParent", title);
            }
        }
    }

private:
    QStringList names_;
    std::vector<SubPageInfo> subPages_;
    std::vector<Vpv::UnitCard> unitCards_;
};

bool isHostRoutedDirectShowKey(const QString& section, const QString& key)
{
    const std::string sec = ConfigFile::NormalizeName(section.toStdString());
    const std::string k = ConfigFile::NormalizeName(key.toStdString());
    if (sec == "directshow.conversion")
        return k == "conversion_method" || k == "min_core_count" ||
            k == "max_core_count" || k == "chroma_downsampling";
    if (sec == "directshow.ppm")
        return k == "ppm";
    return false;
}

struct HostDirectShowSnapshot
{
    bool hasConversionSection = false;
    bool hasPpmSection = false;
    std::map<std::string, std::map<std::string, std::string>> values;
    bool operator==(const HostDirectShowSnapshot& o) const { return values == o.values; }
    bool operator!=(const HostDirectShowSnapshot& o) const { return !(*this == o); }
};

HostDirectShowSnapshot captureHostDirectShow(const ConfigEditorCore::ConfigDocument* doc)
{
    HostDirectShowSnapshot snap;
    if (!doc)
        return snap;
    for (const std::string& sec : sectionNamesAllowingBom(*doc))
    {
        const std::string norm = ConfigFile::NormalizeName(sec);
        if (norm == "directshow.conversion")
            snap.hasConversionSection = true;
        else if (norm == "directshow.ppm")
            snap.hasPpmSection = true;
    }
    static const std::pair<const char*, const char*> kKeys[] = {
        { "directshow.conversion", "conversion_method" },
        { "directshow.conversion", "min_core_count" },
        { "directshow.conversion", "max_core_count" },
        { "directshow.conversion", "chroma_downsampling" },
        { "directshow.ppm", "ppm" },
    };
    for (const auto& entry : kKeys)
    {
        const std::string val = doc->Get(entry.first, entry.second);
        if (!val.empty())
            snap.values[entry.first][entry.second] = val;
    }
    return snap;
}

void applyHostDirectShow(ConfigEditorCore::ConfigDocument& doc,
    const HostDirectShowSnapshot& target, const HostDirectShowSnapshot& sectionBaseline)
{
    static const std::pair<const char*, const char*> kKeys[] = {
        { "directshow.conversion", "conversion_method" },
        { "directshow.conversion", "min_core_count" },
        { "directshow.conversion", "max_core_count" },
        { "directshow.conversion", "chroma_downsampling" },
        { "directshow.ppm", "ppm" },
    };
    for (const auto& entry : kKeys)
    {
        const auto secIt = target.values.find(entry.first);
        std::string desired;
        if (secIt != target.values.end())
        {
            const auto keyIt = secIt->second.find(entry.second);
            if (keyIt != secIt->second.end())
                desired = keyIt->second;
        }
        if (!desired.empty())
        {
            if (!doc.SetKnown(entry.first, entry.second, desired))
            {
                doc.AddSection(entry.first);
                doc.SetKnown(entry.first, entry.second, desired);
            }
        }
        else
        {
            doc.RemoveKnown(entry.first, entry.second);
        }
    }
    if (!sectionBaseline.hasConversionSection && sectionSettingsAllowingEquals(doc, "directshow.conversion").empty())
        doc.RemoveSection("directshow.conversion");
    if (!sectionBaseline.hasPpmSection && sectionSettingsAllowingEquals(doc, "directshow.ppm").empty())
        doc.RemoveSection("directshow.ppm");
}

// Friend-captured callbacks from VpvConfigEditorAccess so anonymous-namespace helpers and
// VpvConfigDialog never require direct friendship with Bill's ConfigEditorWindow.
struct HostBridge
{
    std::function<QString()> configPath;
    std::function<bool()> noTarget;
    std::function<bool()> configurationLoaded;
    std::function<bool()> isRemote;
    std::function<bool()> testMode;
    std::function<ConfigPageHost::EditorKit::RemoteTarget()> remoteTarget;
    std::function<const ConfigEditorCore::ConfigDocument*()> document;
    std::function<QString(const QString&, const QString&)> value;
    std::function<bool(const HostDirectShowSnapshot&, QString*)> validateHostDirectShow;
    std::function<bool(const HostDirectShowSnapshot&, QString*)> saveHostDirectShow;
    std::function<QStringList(const QString&)> profileSections;
    std::function<QWidget*(const QString&, const QString&, QWidget*)> createCard;
    std::function<QWidget*(const QString&, const QString&, QWidget*)> createPage;
    std::function<QWidget*()> pagesRoot;
    std::function<void()> notifyVideoProcessor;
};

bool isPureBillSharedValue(const std::string& normSec, const std::string& normKey, const std::string& rawValue)
{
    const std::string trimmed = ConfigFile::Trim(rawValue);
    if (trimmed.empty())
        return false;
    std::string lower = trimmed;
    for (char& ch : lower)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (normKey == "chroma_upscaler")
        return OriginalPathway::IsBillChromaFilter(lower);
    if (normKey == "dithering")
        return Vpv::IsOriginalDither(lower);
    if (normKey == "active_picture_lookahead_frames")
    {
        int parsed = 0;
        return RendererProfileConfig::ParseInteger(trimmed, 0, 8, parsed);
    }
    if (normKey == "when")
        return !Vpv::SidecarConfig::IsVpvOwnedKey(normSec, normKey, rawValue);
    return false;
}

// Detached VP-V Settings dialog backed strictly by sibling vpv.cfg (never mutates Bill's VideoProcessor.cfg
// or Bill's 23-page QStackedWidget / QButtonGroup).
class VpvConfigDialog final : public QDialog
{
public:
    VpvConfigDialog(ConfigEditorWindow& hostWin, HostBridge hostBridge);
    ~VpvConfigDialog() override;
    void reject() override;
    void showEvent(QShowEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

    // The dialog's prompts run unless the host window is in test mode; a test turns them on with the dynamic
    // property vpvPromptsForTesting = true (as Bill's window asks only when its testMode_ is off).
    bool promptsEnabled() const;
    bool sidecarChangedOnDisk() const;
    bool reloadIfChangedOnDisk();
    bool resolveUnsavedEdits(const QString& action);

    bool isLoaded() const { return loaded_ && vpvDoc_ != nullptr; }
    bool isDirty() const { return dirty_; }
    ConfigEditorCore::ConfigDocument* sidecarDocument() { return loaded_ ? vpvDoc_.get() : nullptr; }
    const ConfigEditorCore::ConfigDocument* sidecarDocument() const { return loaded_ ? vpvDoc_.get() : nullptr; }

    QString readSidecarValue(const QString& section, const QString& key, const QString& fallback = {}) const;
    QStringList mergedProfileSections(const QString& root) const;

    int pageIndex(const QString& name) const { return pageDir_.index(name); }
    void selectPage(const QString& name);
    void selectPageIndex(int idx);
    void commitFocusedControl();
    bool saveChanges(QString* statusOut = nullptr);
    void discardEdits();
    bool stageHostRename(const std::string& oldSection, const std::string& newSection);
    void applyPendingHostRenames();
    void undoStagedHostRenames();
    void syncAfterHostRenameCommit(const std::string& committedBytes, const PendingRenameList& applied);
    void showExternalStatus(const QString& text, bool error) { setStatus(text, error); }
    void rebuildPages();
    Vpv::UnitCard buildShaderSettingsCard();
    std::wstring loadedSidecarPath() const { return vpvDoc_ ? vpvDoc_->path : std::wstring(); }

private:
    struct StagedField
    {
        enum Kind { Text, Choice, Integer };
        QString key;
        QPointer<QWidget> widget;
        Kind kind = Text;
        double displayScale = 1.0;
    };

    struct StagedProfileState
    {
        QString section;
        bool loading = false;
    };

    struct StructuralKey
    {
        std::uint64_t docRevision = 0;
        std::uint64_t vpvDocRevision = 0;
        std::uint64_t vpvDocContentHash = 0;
        std::uint64_t hostContentHash = 0;
        bool loaded = false;
        bool noTarget = false;
        bool configurationLoaded = false;
        bool isRemote = false;
        unsigned short remotePort = 0;
        QString configPath;
        QString remoteHost;
        QStringList shaderSections;

        bool operator==(const StructuralKey& o) const
        {
            return docRevision == o.docRevision &&
                vpvDocRevision == o.vpvDocRevision &&
                vpvDocContentHash == o.vpvDocContentHash &&
                hostContentHash == o.hostContentHash &&
                loaded == o.loaded &&
                noTarget == o.noTarget &&
                configurationLoaded == o.configurationLoaded &&
                isRemote == o.isRemote &&
                remotePort == o.remotePort &&
                configPath == o.configPath &&
                remoteHost == o.remoteHost &&
                shaderSections == o.shaderSections;
        }
    };

    struct ProfileRulesKey
    {
        QStringList rendererSections;
        QStringList rendererWhenRules;
        QStringList queueSections;
        QStringList queueWhenRules;
        QStringList queueHostFrames;
        QStringList scalingSections;
        QStringList viewportSections;
        QStringList motionSections;

        bool operator==(const ProfileRulesKey& o) const
        {
            return rendererSections == o.rendererSections &&
                rendererWhenRules == o.rendererWhenRules &&
                queueSections == o.queueSections &&
                queueWhenRules == o.queueWhenRules &&
                queueHostFrames == o.queueHostFrames &&
                scalingSections == o.scalingSections &&
                viewportSections == o.viewportSections &&
                motionSections == o.motionSections;
        }
    };

    StructuralKey captureStructuralKey() const;
    ProfileRulesKey captureProfileRulesKey() const;

    bool isRemoteTarget() const { return hostBridge_.isRemote && hostBridge_.isRemote(); }
    QString readHostBillFallback(const QString& section, const QString& key) const;
    QString readEffectiveRuleValue(const QString& section) const;
    void bindDialogFormApi();
    void loadSidecarDocument();
    bool hasPendingSidecarChange() const;
    bool hasPendingRendererRebuildChange() const;
    QWidget* firstInvalidInputWidget() const;
    void updateDirtyUi();
    void markDirty(QObject* edited = nullptr);
    void setStatus(const QString& text, bool error = false);
    void setWarningStatus(const QString& text);
    QString defaultRendererSectionName() const;
    QString readRendererValue(const QString& section, const QString& key, bool allowBareFallback) const;
    void writeSidecarKnown(const QString& section, const QString& key, const QString& value);
    void removeSidecarKnown(const QString& section, const QString& key);
    QComboBox* bindDialogChoiceField(const QString& section, const QString& key,
        const QStringList& values, const QStringList& labels);
    QCheckBox* bindDialogCheckField(const QString& label, const QString& section,
        const QString& key, bool defaultValue);

    QWidget* createDialogPage(const QString& title, const QString& description, QWidget* body);
    int fixedUnitFieldWidth();
    QListWidget* createMirroredProfileList(QWidget* parent, const QString& sectionPrefix,
        const QString& defaultSection, const QString& listObjectName = QString());
    void buildStagedRendererHost(QWidget* stagingParent, int fixedUnitFieldWidth);
    void buildStagedQueueCard(QWidget* stagingParent, int fixedUnitFieldWidth);
    void buildStagedScalingCards(QWidget* stagingParent);
    void buildStagedViewportCard(QWidget* stagingParent);
    void buildStagedMotionCard(QWidget* stagingParent);
    void buildProfileUseCards(QWidget* stagingParent);
    void buildStagedVpvShortcutsCard(QWidget* stagingParent);
    QStringList collectContentGateWarnings() const;
    QPushButton* addDialogNavButton(const QString& title, int pageIdx);
    Vpv::Host buildVpvHost();

    QPointer<ConfigEditorWindow> hostWin_;
    HostBridge hostBridge_;
    std::unique_ptr<ConfigEditorCore::ConfigDocument> vpvDoc_;
    std::map<std::string, std::map<std::string, std::string>> savedSnapshot_;
    HostDirectShowSnapshot savedHostDirectShowSnapshot_;
    HostDirectShowSnapshot stagedHostDirectShow_;
    bool hostDirectShowDirty_ = false;
    bool loaded_ = false;
    bool dirty_ = false;
    bool migrating_ = false;
    bool closingNotified_ = false;
    Vpv::FunctionFormApi formApi_;
    DialogPageDirectory pageDir_;

    QWidget* navRail_ = nullptr;
    QVBoxLayout* navLayout_ = nullptr;
    QButtonGroup* navGroup_ = nullptr;
    QStackedWidget* pages_ = nullptr;
    QWidget* stagingRoot_ = nullptr;
    QLabel* effectSummary_ = nullptr;
    QLabel* status_ = nullptr;
    QLabel* migrationNotice_ = nullptr;   // vpv.migrationNotice: the D11 notice, shown again after every load that migrates
    QPushButton* discardBtn_ = nullptr;
    QPushButton* applyBtn_ = nullptr;
    QPushButton* okBtn_ = nullptr;
    QPointer<QListWidget> stagedRendererList_;
    std::vector<std::function<void(bool)>> rebindHostListHooks_;
    PendingRenameList stagedHostRenames_;
    std::uint64_t docRevision_ = 0;
    std::uint64_t vpvDocRevision_ = 0;
    StructuralKey builtStructuralKey_;
    ProfileRulesKey builtProfileRulesKey_;
    bool builtStructuralKeyValid_ = false;
    int cachedUnitFieldWidth_ = 0;
    QFont cachedUnitFieldFont_;
};

void refreshSidecarCache(const QString& configPath, bool isRemote, VpvEditorInternal::WindowState& state)
{
    if (isRemote)
    {
        state.cachedSidecarPath.clear();
        state.cachedSidecarExists = false;
        state.cachedSidecarValid = false;
        state.cachedSidecar = ConfigFile();
        return;
    }
    const std::wstring hostPathW = configPath.toStdWString();
    const std::wstring vpvPathW = Vpv::SidecarConfig::ResolveVpvConfigPathW(hostPathW);
    state.cachedSidecarPath = QString::fromStdWString(vpvPathW).toStdString();
    state.cachedSidecarExists = Vpv::SidecarConfig::SidecarExistsForW(hostPathW);
    state.cachedSidecarValid = false;
    if (state.cachedSidecarExists)
    {
        ConfigFile loaded;
        if (Vpv::SidecarConfig::LoadConfigFileW(vpvPathW, loaded) && loaded.GetWarnings().empty())
        {
            state.cachedSidecar = loaded;
            state.cachedSidecarValid = true;
        }
    }
}

QString readHostSidecarOrDocumentValue(const ConfigEditorWindow& win,
    bool configurationLoaded, const ConfigEditorCore::ConfigDocument* document,
    const QString& section, const QString& key, const QString& fallback)
{
    auto* state = VpvEditorInternal::FindState(win);
    const std::string normSec = ConfigFile::NormalizeName(section.toStdString());
    const std::string normKey = ConfigFile::NormalizeName(key.toStdString());
    bool sidecarAuthoritative = false;
    if (state && state->vpvDialog)
    {
        VpvConfigDialog* dlg = dynamic_cast<VpvConfigDialog*>(state->vpvDialog.data());
        if (dlg && dlg->isLoaded())
        {
            const QString sentinel = QStringLiteral("\x01");
            const QString fromDialog = dlg->readSidecarValue(section, key, sentinel);
            if (fromDialog != sentinel)
                return fromDialog.isEmpty() && fallback != sentinel ? fallback : fromDialog;
            sidecarAuthoritative = true;
        }
    }
    if (!sidecarAuthoritative && state && state->cachedSidecarExists)
    {
        if (state->cachedSidecarValid)
        {
            std::string found;
            if (state->cachedSidecar.TryGetString(normSec, normKey, found))
                return Vpv::DecodeConfigValue(found);
        }
        sidecarAuthoritative = true;
    }
    if (sidecarAuthoritative)
    {
        // Single-authority rule: once vpv.cfg exists on disk (or the detached VP-V dialog is
        // loaded), never fall back to stale VP-V keys in VideoProcessor.cfg.
        if (Vpv::SidecarConfig::IsVpvOwnedSection(normSec) ||
            Vpv::SidecarConfig::IsVpvOwnedKey(normSec, normKey))
            return fallback;
    }
    if (!configurationLoaded || !document)
        return fallback;
    const std::string stored = Vpv::ConfigAlias::StoredSection(*document, section.toStdString());
    const std::string keyStr = key.toStdString();
    const std::string result = document->Get(stored.c_str(), keyStr.c_str());
    if (result.empty())
    {
        if (fallback == QStringLiteral("\x01"))
        {
            size_t line = 0, start = 0, end = 0;
            if (document->Find(stored, keyStr, line, start, end))
                return QString();
        }
        return fallback;
    }
    if (sidecarAuthoritative)
    {
        // Never leak stale VP-V-specific values for shared keys (e.g. chroma_upscaler: cfl/auto,
        // dithering: temporal/ordered_lut, active_picture_lookahead_frames: -1/auto) from VideoProcessor.cfg.
        if (Vpv::SidecarConfig::IsVpvOwnedKey(normSec, normKey, result))
            return fallback;
        if (Vpv::SidecarConfig::IsVpvSharedKey(normSec, normKey) &&
            !isPureBillSharedValue(normSec, normKey, result))
            return fallback;
    }
    return Vpv::DecodeConfigValue(result);
}

// ---- VpvConfigDialog implementation ----

VpvConfigDialog::VpvConfigDialog(ConfigEditorWindow& hostWin, HostBridge hostBridge)
    : QDialog(&hostWin)
    , hostWin_(&hostWin)
    , hostBridge_(std::move(hostBridge))
{
    Vpv::EnsureSectionStyleSheet();
    setObjectName(QStringLiteral("vpv.configDialog"));
    setWindowTitle(QStringLiteral("VP-V Settings"));
    setMinimumSize(760, 540);
    resize(1040, 700);

    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(8, 8, 8, 8);
    outer->setSpacing(8);

    auto* bodyRow = new QHBoxLayout;
    bodyRow->setContentsMargins(0, 0, 0, 0);
    bodyRow->setSpacing(8);

    navRail_ = new QWidget(this);
    navRail_->setObjectName(QStringLiteral("vpv.navigation"));
    navRail_->setFixedWidth(kVpvDialogSidebarWidth);
    navLayout_ = new QVBoxLayout(navRail_);
    navLayout_->setContentsMargins(4, 4, 4, 4);
    navLayout_->setSpacing(4);
    navGroup_ = new QButtonGroup(this);
    navGroup_->setExclusive(true);

    pages_ = new QStackedWidget(this);
    pages_->setObjectName(QStringLiteral("vpv.settingsPages"));

    bodyRow->addWidget(navRail_);
    bodyRow->addWidget(pages_, 1);
    outer->addLayout(bodyRow, 1);

    auto* footer = new QHBoxLayout;
    footer->setContentsMargins(4, 4, 4, 0);
    footer->setSpacing(8);

    auto* statusCol = new QVBoxLayout;
    statusCol->setContentsMargins(0, 0, 0, 0);
    statusCol->setSpacing(2);
    effectSummary_ = new QLabel(QStringLiteral("No pending changes"), this);
    effectSummary_->setObjectName(QStringLiteral("vpv.configurationEffectSummary"));
    status_ = new QLabel(this);
    status_->setObjectName(QStringLiteral("vpv.configurationStatus"));
    status_->setWordWrap(true);
    migrationNotice_ = new QLabel(this);
    migrationNotice_->setObjectName(QStringLiteral("vpv.migrationNotice"));
    migrationNotice_->setWordWrap(true);
    migrationNotice_->setVisible(false);
    statusCol->addWidget(effectSummary_);
    statusCol->addWidget(migrationNotice_);
    statusCol->addWidget(status_);
    footer->addLayout(statusCol, 1);

    discardBtn_ = new QPushButton(QStringLiteral("Discard"), this);
    discardBtn_->setObjectName(QStringLiteral("vpv.cancelConfiguration"));
    applyBtn_ = new QPushButton(QStringLiteral("Apply"), this);
    applyBtn_->setObjectName(QStringLiteral("vpv.applyConfiguration"));
    okBtn_ = new QPushButton(QStringLiteral("OK"), this);
    okBtn_->setObjectName(QStringLiteral("vpv.okConfiguration"));

    footer->addWidget(discardBtn_);
    footer->addWidget(applyBtn_);
    footer->addWidget(okBtn_);
    outer->addLayout(footer);

    connect(discardBtn_, &QPushButton::clicked, this, [this]() { discardEdits(); });
    connect(applyBtn_, &QPushButton::clicked, this, [this]() { saveChanges(); });
    connect(okBtn_, &QPushButton::clicked, this, [this]()
    {
        commitFocusedControl();
        if (firstInvalidInputWidget())
        {
            saveChanges();
            return;
        }
        if (!dirty_ || saveChanges())
            accept();
    });

    bindDialogFormApi();
    loadSidecarDocument();
    rebuildPages();
    if (hostWin_)
        hostWin_->installEventFilter(this);
}

VpvConfigDialog::~VpvConfigDialog()
{
    if (hostWin_)
        hostWin_->removeEventFilter(this);
    if (!closingNotified_)
    {
        closingNotified_ = true;
        ConfigPageHost::OnEditorClosing(formApi_);
    }
    loaded_ = false;
    vpvDoc_.reset();
}

bool VpvConfigDialog::promptsEnabled() const
{
    const bool testMode = hostBridge_.testMode && hostBridge_.testMode();
    return !testMode || property("vpvPromptsForTesting").toBool();
}

bool VpvConfigDialog::sidecarChangedOnDisk() const
{
    if (!vpvDoc_ || !loaded_ || isRemoteTarget() || vpvDoc_->path.empty())
        return false;
    QFile file(QString::fromStdWString(vpvDoc_->path));
    if (!file.exists()) return vpvDoc_->existedAtLoad;
    if (!file.open(QIODevice::ReadOnly)) return false;
    const QByteArray current = file.readAll();
    if (!vpvDoc_->existedAtLoad) return true;
    return current.size() != static_cast<qsizetype>(vpvDoc_->loadedBytes.size()) ||
        std::memcmp(current.constData(), vpvDoc_->loadedBytes.data(), vpvDoc_->loadedBytes.size()) != 0;
}

bool VpvConfigDialog::reloadIfChangedOnDisk()
{
    if (dirty_ || !sidecarChangedOnDisk()) return false;
    loadSidecarDocument();
    rebuildPages();
    setStatus(QStringLiteral("vpv.cfg changed outside Config; reloaded it."), false);
    return true;
}

void VpvConfigDialog::showEvent(QShowEvent* event)
{
    QDialog::showEvent(event);
    reloadIfChangedOnDisk();
}

bool VpvConfigDialog::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == hostWin_.data() && event && event->type() == QEvent::Close)
    {
        if (!resolveUnsavedEdits(QStringLiteral("closing")))
        {
            event->ignore();
            return true;
        }
    }
    return QDialog::eventFilter(watched, event);
}

bool VpvConfigDialog::resolveUnsavedEdits(const QString& action)
{
    commitFocusedControl();
    if (!dirty_) return true;
    if (!promptsEnabled())
    {
        discardEdits();
        return true;
    }
    QMessageBox prompt(this);
    prompt.setWindowTitle(QStringLiteral("Unsaved changes"));
    const bool sidecarDirty = hasPendingSidecarChange();
    if (hostDirectShowDirty_ && !sidecarDirty)
        prompt.setText(QStringLiteral("The DirectShow capture settings (VideoProcessor.cfg) have unsaved changes."));
    else if (hostDirectShowDirty_ && sidecarDirty)
        prompt.setText(QStringLiteral("The VP-V settings (vpv.cfg) and DirectShow capture settings (VideoProcessor.cfg) have unsaved changes."));
    else
        prompt.setText(QStringLiteral("The VP-V settings (vpv.cfg) have unsaved changes."));
    prompt.setInformativeText(QStringLiteral("Save them before %1, discard them, or keep editing?").arg(action));
    prompt.setStandardButtons(QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel);
    prompt.button(QMessageBox::Cancel)->setText(QStringLiteral("Keep editing"));
    // F14/N5: do not default to Save when pending migrations are present.
    const bool hasPendingMig = (vpvDoc_ && vpvDoc_->requiresMigrationBackup);
    prompt.setDefaultButton(hasPendingMig ? QMessageBox::Cancel : QMessageBox::Save);
    const int answer = prompt.exec();
    if (answer == QMessageBox::Save)
        return saveChanges() && !dirty_;
    if (answer == QMessageBox::Discard)
    {
        discardEdits();
        return true;
    }
    return false;
}

void VpvConfigDialog::reject()
{
    if (!resolveUnsavedEdits(QStringLiteral("closing")))
        return;
    QDialog::reject();
}

QString VpvConfigDialog::defaultRendererSectionName() const
{
    if (stagedRendererList_ && stagedRendererList_->count() > 0)
        return stagedRendererList_->item(0)->data(Qt::UserRole).toString();
    const QStringList sections = mergedProfileSections(QStringLiteral("vprenderer"));
    return sections.isEmpty() ? QStringLiteral("vprenderer.Default") : sections.front();
}

QString VpvConfigDialog::readRendererValue(const QString& section, const QString& key, bool allowBareFallback) const
{
    const QString direct = readSidecarValue(section, key, QString());
    if (!direct.isEmpty())
        return direct;
    if (allowBareFallback && section.compare(QStringLiteral("vprenderer"), Qt::CaseInsensitive) != 0)
        return readSidecarValue(QStringLiteral("vprenderer"), key, QString());
    return QString();
}

QString VpvConfigDialog::readSidecarValue(const QString& section, const QString& key, const QString& fallback) const
{
    if (isHostRoutedDirectShowKey(section, key))
    {
        const std::string normSec = ConfigFile::NormalizeName(section.toStdString());
        const std::string normKey = ConfigFile::NormalizeName(key.toStdString());
        const auto secIt = stagedHostDirectShow_.values.find(normSec);
        if (secIt != stagedHostDirectShow_.values.end())
        {
            const auto keyIt = secIt->second.find(normKey);
            if (keyIt != secIt->second.end() && !keyIt->second.empty())
                return Vpv::DecodeConfigValue(keyIt->second);
        }
        return fallback;
    }
    if (!loaded_ || !vpvDoc_)
        return fallback;
    const std::string stored = Vpv::ConfigAlias::StoredSection(*vpvDoc_, section.toStdString());
    const std::string keyStr = key.toStdString();
    const std::string result = vpvDoc_->Get(stored.c_str(), keyStr.c_str());
    if (!result.empty())
        return Vpv::DecodeConfigValue(result);
    if (fallback == QStringLiteral("\x01"))
    {
        size_t line = 0, start = 0, end = 0;
        if (vpvDoc_->Find(stored, keyStr, line, start, end))
            return QString();
    }
    return fallback;
}

void VpvConfigDialog::writeSidecarKnown(const QString& section, const QString& key, const QString& value)
{
    if (isHostRoutedDirectShowKey(section, key))
    {
        const std::string normSec = ConfigFile::NormalizeName(section.toStdString());
        const std::string normKey = ConfigFile::NormalizeName(key.toStdString());
        const std::string bytes = value.toUtf8().toStdString();
        if (bytes.empty())
        {
            auto secIt = stagedHostDirectShow_.values.find(normSec);
            if (secIt != stagedHostDirectShow_.values.end())
            {
                secIt->second.erase(normKey);
                if (secIt->second.empty())
                    stagedHostDirectShow_.values.erase(secIt);
            }
        }
        else
        {
            stagedHostDirectShow_.values[normSec][normKey] = bytes;
        }
        if (vpvDoc_)
        {
            const std::string stored = Vpv::ConfigAlias::StoredSection(*vpvDoc_, section.toStdString());
            const std::string keyStr = key.toStdString();
            if (!vpvDoc_->Get(stored.c_str(), keyStr.c_str()).empty())
            {
                vpvDoc_->RemoveKnown(stored, keyStr.c_str());
                if (sectionSettingsAllowingEquals(*vpvDoc_, stored).empty())
                    vpvDoc_->RemoveSection(stored);
                ++vpvDocRevision_;
            }
        }
        return;
    }
    if (!vpvDoc_) return;
    const std::string stored = Vpv::ConfigAlias::StoredSection(*vpvDoc_, section.toStdString());
    const std::string bytes = value.toUtf8().toStdString();
    const std::string keyStr = key.toStdString();
    if (!vpvDoc_->SetKnown(stored, keyStr.c_str(), bytes))
    {
        vpvDoc_->AddSection(stored);
        vpvDoc_->SetKnown(stored, keyStr.c_str(), bytes);
    }
    if (section.compare(QStringLiteral("vprenderer"), Qt::CaseInsensitive) != 0 &&
        section.compare(defaultRendererSectionName(), Qt::CaseInsensitive) == 0 &&
        vpvDoc_->RemoveKnown("vprenderer", keyStr.c_str()) &&
        sectionSettingsAllowingEquals(*vpvDoc_, "vprenderer").empty())
    {
        vpvDoc_->RemoveSection("vprenderer");
    }
    ++vpvDocRevision_;
}

void VpvConfigDialog::removeSidecarKnown(const QString& section, const QString& key)
{
    if (isHostRoutedDirectShowKey(section, key))
    {
        const std::string normSec = ConfigFile::NormalizeName(section.toStdString());
        const std::string normKey = ConfigFile::NormalizeName(key.toStdString());
        auto secIt = stagedHostDirectShow_.values.find(normSec);
        if (secIt != stagedHostDirectShow_.values.end())
        {
            secIt->second.erase(normKey);
            if (secIt->second.empty())
                stagedHostDirectShow_.values.erase(secIt);
        }
        if (vpvDoc_)
        {
            const std::string stored = Vpv::ConfigAlias::StoredSection(*vpvDoc_, section.toStdString());
            const std::string keyStr = key.toStdString();
            if (!vpvDoc_->Get(stored.c_str(), keyStr.c_str()).empty())
            {
                vpvDoc_->RemoveKnown(stored, keyStr.c_str());
                if (sectionSettingsAllowingEquals(*vpvDoc_, stored).empty())
                    vpvDoc_->RemoveSection(stored);
                ++vpvDocRevision_;
            }
        }
        return;
    }
    if (!vpvDoc_) return;
    const std::string stored = Vpv::ConfigAlias::StoredSection(*vpvDoc_, section.toStdString());
    const std::string keyStr = key.toStdString();
    vpvDoc_->RemoveKnown(stored, keyStr.c_str());
    if (section.compare(QStringLiteral("vprenderer"), Qt::CaseInsensitive) != 0 &&
        section.compare(defaultRendererSectionName(), Qt::CaseInsensitive) == 0 &&
        vpvDoc_->RemoveKnown("vprenderer", keyStr.c_str()) &&
        sectionSettingsAllowingEquals(*vpvDoc_, "vprenderer").empty())
    {
        vpvDoc_->RemoveSection("vprenderer");
    }
    ++vpvDocRevision_;
}

QString VpvConfigDialog::readHostBillFallback(const QString& section, const QString& key) const
{
    // Single-authority rule: once vpv.cfg exists on disk, VpvConfigDialog is backed solely by
    // vpv.cfg and never falls back to stale values in VideoProcessor.cfg.
    if (vpvDoc_ && vpvDoc_->existedAtLoad)
        return QString();
    if (!hostBridge_.value)
        return QString();
    const QString hostVal = hostBridge_.value(section, key);
    if (hostVal.isEmpty())
        return QString();
    const std::string normSec = ConfigFile::NormalizeName(section.toStdString());
    const std::string normKey = ConfigFile::NormalizeName(key.toStdString());
    const std::string rawVal = hostVal.toStdString();
    if (Vpv::SidecarConfig::IsVpvOwnedSection(normSec) ||
        Vpv::SidecarConfig::IsVpvOwnedKey(normSec, normKey, rawVal))
        return QString();
    if (Vpv::SidecarConfig::IsVpvSharedKey(normSec, normKey) &&
        !isPureBillSharedValue(normSec, normKey, rawVal))
        return QString();
    return hostVal;
}

QString VpvConfigDialog::readEffectiveRuleValue(const QString& section) const
{
    const QString sidecarVal = readSidecarValue(section, QStringLiteral("when"));
    if (!sidecarVal.isEmpty())
        return sidecarVal;
    if (!hostBridge_.value)
        return QString();
    const QString hostVal = hostBridge_.value(section, QStringLiteral("when"));
    if (hostVal.isEmpty())
        return QString();
    const std::string normSec = ConfigFile::NormalizeName(section.toStdString());
    const std::string rawVal = hostVal.toStdString();
    if (!(vpvDoc_ && vpvDoc_->existedAtLoad) || isPureBillSharedValue(normSec, "when", rawVal))
        return hostVal;
    return QString();
}

QStringList VpvConfigDialog::mergedProfileSections(const QString& root) const
{
    QStringList merged;
    std::set<std::string> seen;
    auto appendUnique = [&](const QString& sec)
    {
        const std::string norm = ConfigFile::NormalizeName(sec.toStdString());
        if (norm.empty() || !seen.insert(norm).second) return;
        merged.push_back(sec);
    };
    if (hostBridge_.profileSections)
    {
        for (const QString& sec : hostBridge_.profileSections(root))
            appendUnique(sec);
    }
    if (loaded_ && vpvDoc_)
    {
        for (const std::string& sec : vpvDoc_->SectionNamesWithPrefix(root.toStdString()))
        {
            const std::string norm = ConfigFile::NormalizeName(sec);
            // Keep sub-group sections (vprenderer.scaling.*, vprenderer.color.*, etc.) out of bare "vprenderer".
            if (root.compare(QStringLiteral("vprenderer"), Qt::CaseInsensitive) == 0 &&
                norm.rfind("vprenderer.", 0) == 0)
            {
                const std::string rest = norm.substr(11);
                const size_t dot = rest.find('.');
                const std::string head = dot == std::string::npos ? rest : rest.substr(0, dot);
                if (head == "input_processing" || head == "input" || head == "scaling" ||
                    head == "color" || head == "output" || head == "viewport" ||
                    head == "zoom" || head == "subtitles" || head == "motion")
                    continue;
            }
            appendUnique(QString::fromStdString(sec));
        }
    }
    return merged;
}

bool VpvConfigDialog::hasPendingSidecarChange() const
{
    if (!loaded_ || !vpvDoc_)
        return false;
    return captureLifecycleSnapshot(*vpvDoc_) != savedSnapshot_;
}

bool VpvConfigDialog::hasPendingRendererRebuildChange() const
{
    if (!loaded_ || !vpvDoc_)
        return false;
    auto normalizeSnap = [](const std::map<std::string, std::map<std::string, std::string>>& snap)
    {
        std::map<std::string, std::map<std::string, std::string>> out;
        for (const auto& secEntry : snap)
        {
            const std::string normSec = ConfigFile::NormalizeName(secEntry.first);
            for (const auto& kv : secEntry.second)
            {
                if (kv.first == kSnapshotSectionOrderKey)
                    continue;
                out[normSec][ConfigFile::NormalizeName(kv.first)] = kv.second;
            }
        }
        return out;
    };
    const auto before = normalizeSnap(savedSnapshot_);
    const auto after = normalizeSnap(captureLifecycleSnapshot(*vpvDoc_));
    std::set<std::string> sections;
    for (const auto& s : before) sections.insert(s.first);
    for (const auto& s : after) sections.insert(s.first);
    for (const std::string& sec : sections)
    {
        const auto bIt = before.find(sec);
        const auto aIt = after.find(sec);
        std::set<std::string> keys;
        if (bIt != before.end())
            for (const auto& kv : bIt->second) keys.insert(kv.first);
        if (aIt != after.end())
            for (const auto& kv : aIt->second) keys.insert(kv.first);
        for (const std::string& key : keys)
        {
            const std::string bv = (bIt != before.end() && bIt->second.count(key)) ? bIt->second.at(key) : std::string();
            const std::string av = (aIt != after.end() && aIt->second.count(key)) ? aIt->second.at(key) : std::string();
            if (bv != av && Vpv::ApplyPolicy::IsVpvDialogRendererRebuildKey(sec, key))
                return true;
        }
    }
    return false;
}

QWidget* VpvConfigDialog::firstInvalidInputWidget() const
{
    for (QWidget* w : findChildren<QWidget*>())
    {
        if (w && (w->property("vpvInvalidInput").toBool() || w->property("invalidValue").toBool()))
            return w;
    }
    return nullptr;
}

void VpvConfigDialog::updateDirtyUi()
{
    const bool remote = isRemoteTarget();
    const bool hasInvalid = (firstInvalidInputWidget() != nullptr);
    if (effectSummary_)
    {
        if (remote)
            effectSummary_->setText(QStringLiteral("Local targets only (vpv.cfg save disabled)"));
        else if (!dirty_)
            effectSummary_->setText(QStringLiteral("No pending changes"));
        else if (hasPendingRendererRebuildChange())
            effectSummary_->setText(hostDirectShowDirty_
                ? QStringLiteral("Rebuilds renderer (vpv.cfg + VideoProcessor.cfg)")
                : QStringLiteral("Rebuilds renderer (vpv.cfg)"));
        else if (hostDirectShowDirty_ && !hasPendingSidecarChange())
            effectSummary_->setText(QStringLiteral("Pending changes (VideoProcessor.cfg)"));
        else if (hostDirectShowDirty_)
            effectSummary_->setText(QStringLiteral("Pending changes (vpv.cfg + VideoProcessor.cfg)"));
        else
            effectSummary_->setText(QStringLiteral("Pending changes (vpv.cfg)"));
    }
    if (applyBtn_)
        applyBtn_->setEnabled(!remote && dirty_ && loaded_ && !hasInvalid);
    if (okBtn_)
        okBtn_->setEnabled(!hasInvalid);
    if (discardBtn_)
        discardBtn_->setEnabled(!remote && loaded_);
}

void VpvConfigDialog::markDirty(QObject*)
{
    if (!loaded_ || !vpvDoc_ || migrating_) return;
    ++vpvDocRevision_;
    hostDirectShowDirty_ = (stagedHostDirectShow_ != savedHostDirectShowSnapshot_);
    dirty_ = hasPendingSidecarChange() || hostDirectShowDirty_;
    updateDirtyUi();
}

VpvConfigDialog::StructuralKey VpvConfigDialog::captureStructuralKey() const
{
    StructuralKey key;
    key.docRevision = docRevision_;
    key.vpvDocRevision = vpvDocRevision_;
    key.loaded = loaded_;
    key.noTarget = hostBridge_.noTarget && hostBridge_.noTarget();
    key.configurationLoaded = !hostBridge_.configurationLoaded || hostBridge_.configurationLoaded();
    key.isRemote = isRemoteTarget();
    key.configPath = hostBridge_.configPath ? hostBridge_.configPath() : QString();
    if (hostBridge_.remoteTarget)
    {
        const ConfigPageHost::EditorKit::RemoteTarget rt = hostBridge_.remoteTarget();
        key.remoteHost = rt.host;
        key.remotePort = rt.port;
    }
    if (vpvDoc_)
    {
        std::uint64_t h = 14695981039346656037ull;
        auto mixByte = [&h](unsigned char b)
        {
            h ^= static_cast<std::uint64_t>(b);
            h *= 1099511628211ull;
        };
        mixByte(vpvDoc_->existedAtLoad ? 1u : 0u);
        for (wchar_t wc : vpvDoc_->path)
        {
            mixByte(static_cast<unsigned char>(wc & 0xFFu));
            mixByte(static_cast<unsigned char>((wc >> 8) & 0xFFu));
        }
        mixByte(0u);
        for (const std::string& line : vpvDoc_->lines)
        {
            for (char ch : line)
                mixByte(static_cast<unsigned char>(ch));
            mixByte(0x0Au);
        }
        key.vpvDocContentHash = h;
    }
    const ConfigEditorCore::ConfigDocument* hostDoc = hostBridge_.document ? hostBridge_.document() : nullptr;
    if (hostDoc)
    {
        std::uint64_t hh = 14695981039346656037ull;
        auto mixHostLine = [&hh](const std::string& line)
        {
            for (char ch : line)
            {
                hh ^= static_cast<std::uint64_t>(static_cast<unsigned char>(ch));
                hh *= 1099511628211ull;
            }
            hh ^= 0x0Au;
            hh *= 1099511628211ull;
        };
        const bool hashAllHostFallback = !vpvDoc_ || !vpvDoc_->existedAtLoad;
        bool inShaderSection = false;
        for (const std::string& line : hostDoc->lines)
        {
            if (hashAllHostFallback)
            {
                mixHostLine(line);
                continue;
            }
            std::size_t p = 0;
            while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) ++p;
            if (p < line.size() && line[p] == '[')
            {
                const std::size_t close = line.find(']', p + 1);
                if (close != std::string::npos)
                {
                    const std::string secNorm = ConfigFile::NormalizeName(line.substr(p + 1, close - p - 1));
                    inShaderSection = secNorm == "shader.standard" ||
                        (secNorm.size() > 16 && secNorm.compare(0, 16, "shader.standard.") == 0);
                }
            }
            if (inShaderSection)
                mixHostLine(line);
        }
        key.hostContentHash = hh;
    }
    std::set<std::string> seenShaders;
    auto collectShaders = [&](const ConfigEditorCore::ConfigDocument* doc)
    {
        if (!doc) return;
        for (const std::string& name : doc->SectionNamesWithPrefix("shader.standard"))
        {
            const std::string norm = ConfigFile::NormalizeName(name);
            if (seenShaders.insert(norm).second)
                key.shaderSections << QString::fromStdString(name);
        }
    };
    collectShaders(hostDoc);
    collectShaders(vpvDoc_.get());
    return key;
}

VpvConfigDialog::ProfileRulesKey VpvConfigDialog::captureProfileRulesKey() const
{
    ProfileRulesKey key;
    key.rendererSections = mergedProfileSections(QStringLiteral("vprenderer"));
    key.rendererWhenRules.reserve(key.rendererSections.size());
    for (const QString& sec : key.rendererSections)
        key.rendererWhenRules << readEffectiveRuleValue(sec);
    key.queueSections = mergedProfileSections(QStringLiteral("queue"));
    key.queueWhenRules.reserve(key.queueSections.size());
    key.queueHostFrames.reserve(key.queueSections.size());
    for (const QString& sec : key.queueSections)
    {
        key.queueWhenRules << readEffectiveRuleValue(sec);
        const QString tf = hostBridge_.value ? hostBridge_.value(sec, QStringLiteral("target_frames")).trimmed() : QString();
        const QString sr = hostBridge_.value ? hostBridge_.value(sec, QStringLiteral("steady_reserve_frames")).trimmed() : QString();
        key.queueHostFrames << (tf + QLatin1Char('\x1f') + sr);
    }
    key.scalingSections = mergedProfileSections(QStringLiteral("vprenderer.scaling"));
    key.viewportSections = mergedProfileSections(QStringLiteral("vprenderer.viewport"));
    key.motionSections = mergedProfileSections(QStringLiteral("vprenderer.motion"));
    return key;
}

void VpvConfigDialog::setStatus(const QString& text, bool error)
{
    if (!status_) return;
    status_->setProperty("statusError", error);
    status_->setText(text);
    status_->style()->unpolish(status_);
    status_->style()->polish(status_);
}

void VpvConfigDialog::setWarningStatus(const QString& text)
{
    setStatus(text, false);
}

QComboBox* VpvConfigDialog::bindDialogChoiceField(const QString& section, const QString& key,
    const QStringList& values, const QStringList& labels)
{
    auto* combo = new QComboBox;
    combo->setObjectName(vpvControlName(section, key));
    combo->setAccessibleName(vpvAccessibleSettingName(key));
    combo->setInsertPolicy(QComboBox::NoInsert);
    for (int i = 0; i < values.size(); ++i)
    {
        const QString display = i < labels.size() ? labels[i] : vpvFriendlyChoiceLabel(values[i]);
        combo->addItem(display, values[i]);
    }
    const QString configured = readSidecarValue(section, key, QString());
    if (!configured.isEmpty())
    {
        int idx = combo->findData(configured, Qt::UserRole, Qt::MatchFixedString);
        if (idx < 0)
        {
            combo->addItem(vpvFriendlyChoiceLabel(configured), configured);
            idx = combo->count() - 1;
        }
        combo->setCurrentIndex(idx);
    }
    else if (combo->count() > 0)
    {
        combo->setCurrentIndex(0);
    }
    QPointer<VpvConfigDialog> self(this);
    connect(combo, qOverload<int>(&QComboBox::currentIndexChanged), combo,
        [self, combo, section, key](int index)
    {
        if (!self || index < 0) return;
        const QString selected = combo->itemData(index).toString();
        if (selected.trimmed().isEmpty()) self->removeSidecarKnown(section, key);
        else self->writeSidecarKnown(section, key, selected);
        self->markDirty(combo);
    });
    return combo;
}

QCheckBox* VpvConfigDialog::bindDialogCheckField(const QString& label, const QString& section,
    const QString& key, bool defaultValue)
{
    auto* check = new QCheckBox(label);
    check->setObjectName(vpvControlName(section, key));
    check->setChecked(vpvParseBool(readSidecarValue(section, key, QString()), defaultValue));
    QPointer<VpvConfigDialog> self(this);
    connect(check, &QCheckBox::toggled, check, [self, check, section, key](bool checked)
    {
        if (!self) return;
        self->writeSidecarKnown(section, key, checked ? QStringLiteral("true") : QStringLiteral("false"));
        self->markDirty(check);
    });
    return check;
}

void VpvConfigDialog::bindDialogFormApi()
{
    QPointer<VpvConfigDialog> self(this);

    auto readVal = [self](const QString& section, const QString& key, const QString& fallback) -> QString
    {
        return self ? self->readSidecarValue(section, key, fallback) : fallback;
    };

    formApi_.valueFn = [readVal](const QString& section, const QString& key)
    {
        return readVal(section, key, QString());
    };
    formApi_.setValueFn = [self](const QString& section, const QString& key, const QString& text)
    {
        if (!self || !self->vpvDoc_) return;
        if (text.isEmpty()) self->removeSidecarKnown(section, key);
        else self->writeSidecarKnown(section, key, text);
        self->markDirty();
    };
    formApi_.markDirtyFn = [self]() { if (self) self->markDirty(); };
    formApi_.profileSectionsFn = [self](const QString& root)
    {
        return self ? self->mergedProfileSections(root) : QStringList();
    };
    formApi_.documentFn = [self]() -> ConfigEditorCore::ConfigDocument*
    {
        return (self && self->loaded_) ? self->vpvDoc_.get() : nullptr;
    };

    Vpv::FunctionEditorKit& kit = formApi_.kit;
    kit.valueFn = readVal;
    kit.bindTextFn = [self](const QString& s, const QString& k, const QString& fallback) -> QLineEdit*
    {
        return self ? Vpv::BindUtf8TextField(self->formApi_.kit, s, k, fallback, vpvAccessibleSettingName(k)) : nullptr;
    };
    kit.bindChoiceFn = [self](const QString& s, const QString& k, const QStringList& values, const QStringList& labels) -> QComboBox*
    {
        return self ? self->bindDialogChoiceField(s, k, values, labels) : nullptr;
    };
    kit.bindCheckFn = [self](const QString& label, const QString& s, const QString& k, bool on) -> QCheckBox*
    {
        return self ? self->bindDialogCheckField(label, s, k, on) : nullptr;
    };
    kit.controlNameFn = [](const QString& s, const QString& k) { return vpvControlName(s, k); };
    kit.helpLabelFn = [](const QString& text) { return vpvHelpLabel(text); };
    kit.createCardFn = [self](const QString& title, const QString& help, QWidget* content)
    {
        return (self && self->hostBridge_.createCard) ? self->hostBridge_.createCard(title, help, content) : content;
    };
    kit.createPageFn = [self](const QString& title, const QString& help, QWidget* body)
    {
        return self ? self->createDialogPage(title, help, body) : body;
    };
    kit.createCardGridFn = []() { return static_cast<QWidget*>(new VpvResponsiveCardGrid); };
    kit.addCardFn = [](QWidget* grid, QWidget* card) { static_cast<VpvResponsiveCardGrid*>(grid)->addCard(card); };
    kit.setKnownFn = [self](const QString& s, const QString& k, const QString& text)
    {
        if (self) self->writeSidecarKnown(s, k, text);
    };
    kit.removeKnownFn = [self](const QString& s, const QString& k)
    {
        if (self) self->removeSidecarKnown(s, k);
    };
    kit.configPathFn = [self]() -> QString
    {
        if (!self || self->isRemoteTarget())
            return QString();
        if (self->vpvDoc_ && !self->vpvDoc_->path.empty())
            return QString::fromStdWString(self->vpvDoc_->path);
        const QString hostPath = self->hostBridge_.configPath ? self->hostBridge_.configPath() : QString();
        if (!hostPath.isEmpty())
            return QString::fromStdWString(Vpv::SidecarConfig::ResolveVpvConfigPathW(hostPath.toStdWString()));
        return QString();
    };
    kit.markDirtyFn = [self](QObject* edited) { if (self) self->markDirty(edited); };
    kit.windowFn = [self]() -> QWidget* { return static_cast<QWidget*>(self.data()); };
    kit.currentPageFn = [self]() -> QWidget* { return (self && self->pages_) ? self->pages_->currentWidget() : nullptr; };
    kit.settingsPreviewFn = []() { return sandboxPreview(); };
    kit.noTargetFn = [self]() { return (self && self->hostBridge_.noTarget) ? self->hostBridge_.noTarget() : false; };
    kit.remoteTargetFn = [self]()
    {
        return (self && self->hostBridge_.remoteTarget) ? self->hostBridge_.remoteTarget() : ConfigPageHost::EditorKit::RemoteTarget{};
    };
    kit.documentDirtyFn = [self]() { return self ? self->dirty_ : false; };
    kit.discardEditsFn = [self]() { if (self) self->discardEdits(); };
    kit.setStatusFn = [self](const QString& text) { if (self) self->setStatus(text, false); };
    kit.setWarningStatusFn = [self](const QString& text) { if (self) self->setWarningStatus(text); };
}

void VpvConfigDialog::loadSidecarDocument()
{
    ++docRevision_;
    ++vpvDocRevision_;
    loaded_ = false;
    dirty_ = false;
    hostDirectShowDirty_ = false;
    savedSnapshot_.clear();
    {
        // Capture persisted DirectShow baseline from on-disk VideoProcessor.cfg (falling back to
        // host document only if not yet created on disk) so unrelated unsaved edits in hostWin_
        // never leak into stagedHostDirectShow_.
        auto loadDocUtf16 = [](const std::wstring& pathW,
            ConfigEditorCore::ConfigDocument& doc, std::wstring& errOut) -> bool
        {
            QFile qf(QString::fromStdWString(pathW));
            if (!qf.open(QIODevice::ReadOnly))
            {
                errOut = L"Cannot open " + pathW + L": " + qf.errorString().toStdWString();
                return false;
            }
            const QByteArray raw = qf.readAll();
            if (qf.error() != QFileDevice::NoError)
            {
                errOut = L"Cannot read " + pathW + L": " + qf.errorString().toStdWString();
                return false;
            }
            doc.LoadBytes(pathW, std::string(raw.constData(), static_cast<size_t>(raw.size())));
            doc.remoteSource = false;
            return true;
        };
        const std::wstring dsHostPathW = (!isRemoteTarget() && !(hostBridge_.noTarget && hostBridge_.noTarget()) && hostBridge_.configPath)
            ? hostBridge_.configPath().toStdWString() : std::wstring();
        ConfigEditorCore::ConfigDocument diskHost;
        std::wstring diskErr;
        if (!dsHostPathW.empty() && QFile::exists(QString::fromStdWString(dsHostPathW)) &&
            loadDocUtf16(dsHostPathW, diskHost, diskErr))
        {
            if (!diskHost.lines.empty() && diskHost.lines[0].size() >= 3 &&
                static_cast<unsigned char>(diskHost.lines[0][0]) == 0xEF &&
                static_cast<unsigned char>(diskHost.lines[0][1]) == 0xBB &&
                static_cast<unsigned char>(diskHost.lines[0][2]) == 0xBF)
            {
                diskHost.lines[0].erase(0, 3);
            }
            savedHostDirectShowSnapshot_ = captureHostDirectShow(&diskHost);
        }
        else
        {
            savedHostDirectShowSnapshot_ = captureHostDirectShow(hostBridge_.document ? hostBridge_.document() : nullptr);
        }
        stagedHostDirectShow_ = savedHostDirectShowSnapshot_;
    }
    vpvDoc_.reset();

    if (!hostWin_ ||
        (hostBridge_.noTarget && hostBridge_.noTarget()) ||
        (hostBridge_.configurationLoaded && !hostBridge_.configurationLoaded()))
    {
        migrating_ = true;
        struct MigratingGuard { bool& active; ~MigratingGuard() { active = false; } } guard{ migrating_ };
        ConfigPageHost::MigrateOnLoad(formApi_);
        updateDirtyUi();
        return;
    }

    if (isRemoteTarget())
    {
        setStatus(QStringLiteral(
            "Editing vpv.cfg applies only to local targets; switch to a local VideoProcessor instance to edit and save VP-V settings."), false);
        updateDirtyUi();
        return;
    }

    const std::wstring hostPathW = (hostBridge_.configPath ? hostBridge_.configPath() : QString()).toStdWString();
    const std::wstring vpvPathW = Vpv::SidecarConfig::ResolveVpvConfigPathW(hostPathW);
    vpvDoc_ = std::make_unique<ConfigEditorCore::ConfigDocument>();

    auto loadDocWide = [](const std::wstring& pathW,
        ConfigEditorCore::ConfigDocument& doc, std::wstring& errOut) -> bool
    {
        QFile qf(QString::fromStdWString(pathW));
        if (!qf.open(QIODevice::ReadOnly))
        {
            errOut = L"Cannot open " + pathW + L": " + qf.errorString().toStdWString();
            return false;
        }
        const QByteArray raw = qf.readAll();
        if (qf.error() != QFileDevice::NoError)
        {
            errOut = L"Cannot read " + pathW + L": " + qf.errorString().toStdWString();
            return false;
        }
        doc.LoadBytes(pathW, std::string(raw.constData(), static_cast<size_t>(raw.size())));
        doc.remoteSource = false;
        return true;
    };
    const bool sidecarExists = QFile::exists(QString::fromStdWString(vpvPathW));
    if (sidecarExists)
    {
        std::wstring loadErr;
        if (!loadDocWide(vpvPathW, *vpvDoc_, loadErr))
        {
            setStatus(QString::fromStdWString(loadErr.empty()
                ? std::wstring(L"Could not load vpv.cfg.") : loadErr), true);
            vpvDoc_.reset();
            updateDirtyUi();
            return;
        }
        if (!vpvDoc_->lines.empty() && vpvDoc_->lines[0].size() >= 3 &&
            static_cast<unsigned char>(vpvDoc_->lines[0][0]) == 0xEF &&
            static_cast<unsigned char>(vpvDoc_->lines[0][1]) == 0xBB &&
            static_cast<unsigned char>(vpvDoc_->lines[0][2]) == 0xBF)
        {
            vpvDoc_->lines[0].erase(0, 3);
        }
        loaded_ = true;
        savedSnapshot_ = captureLifecycleSnapshot(*vpvDoc_);
        stagedHostRenames_.clear();
    }
    else
    {
        vpvDoc_->path = vpvPathW;
        vpvDoc_->existedAtLoad = false;
        loaded_ = true;
        // Non-destructive migration from raw on-disk VideoProcessor.cfg (falling back to in-memory
        // host document only when the file does not exist on disk yet). VideoProcessor.cfg is never touched.
        auto docHasVpvOwnedContent = [](const ConfigEditorCore::ConfigDocument& src) -> bool
        {
            for (const std::string& sec : sectionNamesAllowingBom(src))
            {
                const std::string normSec = ConfigFile::NormalizeName(sec);
                if (Vpv::SidecarConfig::IsVpvOwnedSection(normSec))
                    return true;
                for (const auto& kv : sectionSettingsAllowingEquals(src, sec))
                {
                    const std::string normKey = ConfigFile::NormalizeName(kv.first);
                    if (Vpv::SidecarConfig::IsVpvOwnedKey(normSec, normKey, kv.second))
                        return true;
                }
            }
            return false;
        };
        bool hostHadVpvOwned = false;
        ConfigEditorCore::ConfigDocument rawHost;
        std::wstring rawErr;
        const ConfigEditorCore::ConfigDocument* hostDoc = hostBridge_.document ? hostBridge_.document() : nullptr;
        if (!hostPathW.empty() && QFile::exists(QString::fromStdWString(hostPathW)) && loadDocWide(hostPathW, rawHost, rawErr))
        {
            if (!rawHost.lines.empty() && rawHost.lines[0].size() >= 3 &&
                static_cast<unsigned char>(rawHost.lines[0][0]) == 0xEF &&
                static_cast<unsigned char>(rawHost.lines[0][1]) == 0xBB &&
                static_cast<unsigned char>(rawHost.lines[0][2]) == 0xBF)
            {
                rawHost.lines[0].erase(0, 3);
            }
            hostHadVpvOwned = docHasVpvOwnedContent(rawHost);
            Vpv::SidecarConfig::MigrateFromHostDocument(rawHost, *vpvDoc_);
        }
        else if (hostDoc)
        {
            hostHadVpvOwned = docHasVpvOwnedContent(*hostDoc);
            Vpv::SidecarConfig::MigrateFromHostDocument(*hostDoc, *vpvDoc_);
        }
        if (!hostHadVpvOwned)
            savedSnapshot_ = captureLifecycleSnapshot(*vpvDoc_);
    }

    migrating_ = true;
    struct MigratingGuard { bool& active; ~MigratingGuard() { active = false; } } guard{ migrating_ };
    const std::string before = vpvDoc_->Serialize();
    if (hasVpvConfigProviders())
    {
        Vpv::FoldLegacyInputPolicy(*vpvDoc_);
        Vpv::MigrateSharpResidualStabilise(*vpvDoc_);
        // D11: interpolation_grain=blend and dither_vectors=own were removed; the file migrates to the defaults here (like
        // the other load migrations: dirty, backup before the rewrite) and Config says so once.
        std::vector<std::string> retiredNotes;
        Vpv::MigrateRetiredChoices(*vpvDoc_, retiredNotes);
        if (migrationNotice_)
        {
            migrationNotice_->setText(retiredNotes.empty()
                ? QString()
                : QString::fromStdString(Vpv::RetiredChoiceStatusText(retiredNotes)));
            migrationNotice_->setVisible(!retiredNotes.empty());
        }
    }
    const bool providerMigrated = ConfigPageHost::MigrateOnLoad(formApi_);
    const std::string after = vpvDoc_->Serialize();

    if (vpvDoc_->existedAtLoad)
    {
        if (after != before || providerMigrated)
        {
            dirty_ = true;
            vpvDoc_->requiresMigrationBackup = true;
        }
    }
    else
    {
        // Only mark dirty on open when legacy VP-V-owned settings or a load migration actually need
        // writing to vpv.cfg (never when F106 merely pre-seeded shared Bill defaults from a pure Bill file).
        if (captureLifecycleSnapshot(*vpvDoc_) != savedSnapshot_ || after != before || providerMigrated)
            dirty_ = true;
    }
    updateDirtyUi();
    const QStringList gateWarnings = collectContentGateWarnings();
    if (!gateWarnings.isEmpty())
    {
        for (const QString& w : gateWarnings)
            qWarning("vpv.cfg content-gate warning: %s", w.toUtf8().constData());
        setWarningStatus(QStringLiteral("Content-gate warning: ") + gateWarnings.join(QStringLiteral(" | ")));
    }
}

QListWidget* VpvConfigDialog::createMirroredProfileList(QWidget* parent, const QString& sectionPrefix,
    const QString& defaultSection, const QString& listObjectName)
{
    auto* list = new QListWidget(parent);
    list->setObjectName(listObjectName.isEmpty()
        ? vpvControlName(sectionPrefix, QStringLiteral("profiles"))
        : listObjectName);

    auto billListPtr = std::make_shared<QPointer<QListWidget>>();
    QPointer<VpvConfigDialog> self(this);
    auto syncList = [self, list, billListPtr, sectionPrefix, defaultSection]()
    {
        if (!self || !list || list->window() != self.data()) return;
        QListWidget* billList = billListPtr->data();
        const QString prevSection = list->currentItem()
            ? list->currentItem()->data(Qt::UserRole).toString()
            : QString();
        int targetRow = 0;
        {
            const QSignalBlocker blocker(list);
            list->clear();
            if (billList && billList->count() > 0)
            {
                std::set<std::string> seen;
                for (int r = 0; r < billList->count(); ++r)
                {
                    const QString sec = billList->item(r)->data(Qt::UserRole).toString();
                    seen.insert(ConfigFile::NormalizeName(sec.toStdString()));
                    auto* item = new QListWidgetItem(billList->item(r)->text());
                    item->setData(Qt::UserRole, sec);
                    list->addItem(item);
                }
                for (const QString& sec : self->mergedProfileSections(sectionPrefix))
                {
                    const std::string norm = ConfigFile::NormalizeName(sec.toStdString());
                    if (seen.insert(norm).second)
                    {
                        auto* item = new QListWidgetItem(profileDisplayLabel(sectionPrefix, sec));
                        item->setData(Qt::UserRole, sec);
                        list->addItem(item);
                    }
                }
            }
            else
            {
                QStringList sections = self->mergedProfileSections(sectionPrefix);
                if (sections.isEmpty() && !defaultSection.isEmpty())
                    sections << defaultSection;
                for (const QString& sec : sections)
                {
                    auto* item = new QListWidgetItem(profileDisplayLabel(sectionPrefix, sec));
                    item->setData(Qt::UserRole, sec);
                    list->addItem(item);
                }
            }
            bool matchedPrev = false;
            if (!prevSection.isEmpty())
            {
                for (int r = 0; r < list->count(); ++r)
                {
                    if (list->item(r)->data(Qt::UserRole).toString().compare(prevSection, Qt::CaseInsensitive) == 0)
                    {
                        targetRow = r;
                        matchedPrev = true;
                        break;
                    }
                }
            }
            if (!matchedPrev && billList && billList->currentRow() >= 0 && billList->currentRow() < list->count())
            {
                targetRow = billList->currentRow();
            }
            if (matchedPrev && list->count() > 0)
                list->setCurrentRow(targetRow);
            else if (list->count() == 0)
                list->setCurrentRow(-1);
        }
        if (list->count() > 0 && list->currentRow() != targetRow)
            list->setCurrentRow(targetRow);
    };
    auto attachToHostList = [self, list, billListPtr, sectionPrefix, syncList](bool forceSync)
    {
        if (!self || !list) return;
        QWidget* hostSearchRoot = (self->hostBridge_.pagesRoot && self->hostBridge_.pagesRoot())
            ? self->hostBridge_.pagesRoot()
            : static_cast<QWidget*>(self->hostWin_.data());
        QListWidget* newBillList = hostSearchRoot
            ? hostSearchRoot->findChild<QListWidget*>(vpvControlName(sectionPrefix, QStringLiteral("profiles")))
            : nullptr;
        const bool hostChanged = (billListPtr->data() != newBillList);
        if (hostChanged)
        {
            if (QListWidget* prev = billListPtr->data())
            {
                prev->disconnect(list);
                if (prev->model()) prev->model()->disconnect(list);
            }
            *billListPtr = newBillList;
            if (newBillList)
            {
                // Strictly read-only one-way mirror from Bill's profile list into VpvConfigDialog.
                // Selecting a profile inside VpvConfigDialog never mutates billList or hostWin_.
                QAbstractItemModel* model = newBillList->model();
                QObject::connect(model, &QAbstractItemModel::rowsInserted, list, syncList);
                QObject::connect(model, &QAbstractItemModel::rowsRemoved, list, syncList);
                QObject::connect(model, &QAbstractItemModel::rowsMoved, list, syncList);
                QObject::connect(model, &QAbstractItemModel::dataChanged, list, syncList);
                QObject::connect(model, &QAbstractItemModel::modelReset, list, syncList);
                QObject::connect(newBillList, &QListWidget::currentRowChanged, list, [self, list](int row)
                {
                    if (!self || !list || list->window() != self.data()) return;
                    if (row >= 0 && row < list->count() && list->currentRow() != row)
                        list->setCurrentRow(row);
                });
            }
        }
        if (hostChanged || forceSync || list->count() == 0)
            syncList();
    };
    attachToHostList(false);
    rebindHostListHooks_.push_back(attachToHostList);
    return list;
}

QWidget* VpvConfigDialog::createDialogPage(const QString& title, const QString& description, QWidget* body)
{
    auto* scroll = new QScrollArea(pages_);
    scroll->hide();
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    scroll->setAccessibleName(QStringLiteral("%1 settings").arg(title));
    scroll->setObjectName(QStringLiteral("pageViewport"));
    auto* page = new QWidget(scroll);
    page->setObjectName(QStringLiteral("pageViewport"));
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(kVpvPageMargin, 10, kVpvPageMargin, 8);
    layout->setSpacing(4);
    auto* heading = new QLabel(title, page);
    heading->setObjectName(QStringLiteral("pageTitle"));
    heading->setAccessibleName(QStringLiteral("%1 settings").arg(title));
    layout->addWidget(heading);
    auto* subtitle = new QLabel(description, page);
    subtitle->setObjectName(QStringLiteral("pageDescription"));
    subtitle->setWordWrap(true);
    layout->addWidget(subtitle);
    layout->addSpacing(10);
    bool workspace = body && body->property("adaptiveWorkspace").toBool();
    if (body && !workspace)
        for (auto* child : body->findChildren<QWidget*>())
            if (child->property("adaptiveWorkspace").toBool()) { workspace = true; break; }
    if (body) layout->addWidget(body, workspace ? 1 : 0);
    if (!workspace) layout->addStretch();
    scroll->setWidget(page);
    return scroll;
}

int VpvConfigDialog::fixedUnitFieldWidth()
{
    if (cachedUnitFieldWidth_ <= 0 || cachedUnitFieldFont_ != font())
    {
        cachedUnitFieldFont_ = font();
        cachedUnitFieldWidth_ = QLineEdit().sizeHint().width();
    }
    return cachedUnitFieldWidth_;
}

void VpvConfigDialog::buildStagedRendererHost(QWidget* stagingParent, int fixedUnitFieldWidth)
{
    const QString sectionPrefix = QStringLiteral("vprenderer");
    QListWidget* list = createMirroredProfileList(
        stagingParent, sectionPrefix, QStringLiteral("vprenderer.Default"));
    stagedRendererList_ = list;

    auto* profileFields = new QWidget(stagingParent);
    profileFields->setObjectName(QStringLiteral("vpv.stagedRendererFields"));
    auto* profileFieldsLayout = new QVBoxLayout(profileFields);
    profileFieldsLayout->setContentsMargins(0, 0, 0, 0);
    profileFieldsLayout->setSpacing(6);

    auto* plainHost = new QWidget(profileFields);
    QFormLayout* form = createStagedForm(plainHost);
    profileFieldsLayout->addWidget(plainHost);

    auto state = std::make_shared<StagedProfileState>();
    auto fields = std::make_shared<std::vector<StagedField>>();
    QPointer<VpvConfigDialog> self(this);

    auto addCollapsibleSection = [profileFields, profileFieldsLayout](const QString& id, const QString& heading,
        const QString& description, bool expanded) -> QFormLayout*
    {
        auto* section = new QWidget(profileFields);
        auto* sectionLayout = new QVBoxLayout(section);
        sectionLayout->setContentsMargins(0, 0, 0, 0);
        sectionLayout->setSpacing(5);
        auto* toggle = new QToolButton;
        toggle->setObjectName(QStringLiteral("rendererSection.%1").arg(id));
        toggle->setText(heading);
        toggle->setProperty("profileSection", true);
        toggle->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        toggle->setArrowType(expanded ? Qt::DownArrow : Qt::RightArrow);
        toggle->setCheckable(true);
        toggle->setChecked(expanded);
        toggle->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        toggle->setAccessibleDescription(QStringLiteral("Expand or collapse the %1 settings.").arg(heading));
        sectionLayout->addWidget(toggle);
        auto* content = new QWidget(section);
        content->setObjectName(QStringLiteral("rendererSection.%1.content").arg(id));
        auto* contentLayout = new QVBoxLayout(content);
        contentLayout->setContentsMargins(12, 4, 4, 8);
        contentLayout->setSpacing(7);
        if (!description.isEmpty()) contentLayout->addWidget(vpvHelpLabel(description));
        auto* formContent = new QWidget;
        QFormLayout* sectionForm = createStagedForm(formContent);
        contentLayout->addWidget(formContent);
        sectionLayout->addWidget(content);
        content->setVisible(expanded);
        QObject::connect(toggle, &QToolButton::toggled, toggle, [toggle, content](bool open)
        {
            content->setVisible(open);
            toggle->setArrowType(open ? Qt::DownArrow : Qt::RightArrow);
        });
        profileFieldsLayout->addWidget(section);
        return sectionForm;
    };

    auto addText = [self, &form, state, fields, sectionPrefix, fixedUnitFieldWidth](const QString& label,
        const QString& key, const QString& unit, double displayScale) -> QLineEdit*
    {
        auto* edit = new QLineEdit;
        edit->setObjectName(vpvControlName(sectionPrefix, key));
        edit->setAccessibleName(label);
        if (!unit.isEmpty())
            edit->setAccessibleDescription(QStringLiteral("Value in %1.").arg(unit));
        QWidget* control = edit;
        if (!unit.isEmpty())
        {
            auto* row = new QWidget;
            auto* rowLayout = new QHBoxLayout(row);
            rowLayout->setContentsMargins(0, 0, 0, 0);
            rowLayout->setSpacing(8);
            edit->setFixedWidth(fixedUnitFieldWidth);
            edit->setAlignment(Qt::AlignRight);
            rowLayout->addWidget(edit);
            auto* unitLabel = new QLabel(unit);
            unitLabel->setObjectName(vpvControlName(sectionPrefix, key) + QStringLiteral(".unit"));
            rowLayout->addWidget(unitLabel);
            rowLayout->addStretch();
            control = row;
        }
        form->addRow(label, control);
        fields->push_back({ key, edit, StagedField::Text, displayScale });
        QObject::connect(edit, &QLineEdit::textChanged, edit,
            [self, state, key, sectionPrefix, displayScale, edit](const QString& text)
        {
            if (!self || state->loading || state->section.isEmpty() || !self->vpvDoc_) return;
            const bool inherited = text.trimmed().isEmpty() && !edit->property("isDefaultProfile").toBool();
            if (edit->property("inherited").toBool() != inherited)
            {
                edit->setProperty("inherited", inherited);
                edit->style()->unpolish(edit);
                edit->style()->polish(edit);
            }
            if (text.trimmed().isEmpty())
            {
                self->removeSidecarKnown(state->section, key);
            }
            else
            {
                QString stored = text.trimmed().compare(QStringLiteral("Auto"), Qt::CaseInsensitive) == 0
                    ? QStringLiteral("AUTO") : text;
                if (displayScale != 1.0)
                {
                    bool ok = false;
                    const double displayed = QLocale::c().toDouble(text.trimmed(), &ok);
                    if (ok) stored = QString::number(displayed / displayScale, 'g', 12);
                }
                self->writeSidecarKnown(state->section, key, stored);
            }
            self->markDirty(edit);
        });
        return edit;
    };

    auto addChoice = [self, &form, state, fields, sectionPrefix](const QString& label,
        const QString& key, const QStringList& choices, bool allowInherited) -> QComboBox*
    {
        auto* combo = new QComboBox;
        combo->setObjectName(vpvControlName(sectionPrefix, key));
        combo->setAccessibleName(label);
        combo->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        combo->setMinimumContentsLength(0);
        combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        if (allowInherited)
            combo->addItem(QStringLiteral("Inherited / not set"), QString());
        for (const QString& choice : choices)
            combo->addItem(vpvFriendlyChoiceLabel(choice), choice);
        auto* reset = new QPushButton(QStringLiteral("Reset"));
        reset->setAccessibleName(QStringLiteral("Reset override"));
        reset->setMinimumWidth(56);
        reset->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        reset->setObjectName(combo->objectName() + QStringLiteral(".reset_override"));
        reset->setToolTip(QStringLiteral("Remove this setting's override and follow the inherited or built-in value."));
        const bool vpvRow = allowInherited && Vpv::IsVpvChoiceKey(key);
        if (vpvRow)
        {
            auto* hiddenHolder = new QWidget(combo);
            hiddenHolder->hide();
            reset->setParent(hiddenHolder);
            form->addRow(label, combo);
        }
        else
        {
            auto* choiceRow = new QWidget;
            auto* choiceLayout = new QHBoxLayout(choiceRow);
            choiceLayout->setContentsMargins(0, 0, 0, 0);
            choiceLayout->setSpacing(6);
            choiceLayout->addWidget(combo, 1);
            reset->setParent(choiceRow);
            choiceLayout->addWidget(reset);
            form->addRow(label, choiceRow);
        }
        reset->setVisible(allowInherited);
        fields->push_back({ key, combo, StagedField::Choice, 1.0 });

        QObject::connect(reset, &QPushButton::clicked, reset, [self, state, key, combo, reset]()
        {
            if (!self || state->loading || state->section.isEmpty() || !self->vpvDoc_) return;
            self->removeSidecarKnown(state->section, key);
            state->loading = true;
            const bool isDef = combo->property("isDefaultProfile").toBool();
            const QString resolved = combo->property("resetValue").toString();
            combo->setProperty("effectiveValue", resolved);
            combo->setProperty("inheritedValue", resolved);
            combo->setProperty("inherited", !isDef);
            combo->setProperty("inheritedFromDefault", !isDef && combo->property("hasDefaultValue").toBool());
            if (combo->count() > 0 && combo->itemData(0).toString().isEmpty())
                combo->setCurrentIndex(0);
            else
                combo->setCurrentIndex(combo->findData(resolved, Qt::UserRole, Qt::MatchFixedString));
            state->loading = false;
            reset->setEnabled(false);
            self->markDirty(combo);
        });
        QObject::connect(combo, qOverload<int>(&QComboBox::currentIndexChanged), combo,
            [self, state, key, combo, reset, sectionPrefix](int index)
        {
            if (!self || state->loading || state->section.isEmpty() || !self->vpvDoc_ || index < 0) return;
            const QString selected = combo->itemData(index).toString();
            const bool inherited = selected.isEmpty() && !combo->property("isDefaultProfile").toBool();
            if (combo->property("inherited").toBool() != inherited)
            {
                combo->setProperty("inherited", inherited);
                combo->style()->unpolish(combo);
                combo->style()->polish(combo);
            }
            combo->setProperty("inheritedFromDefault", inherited && combo->property("hasDefaultValue").toBool());
            if (selected.isEmpty()) self->removeSidecarKnown(state->section, key);
            else self->writeSidecarKnown(state->section, key, selected);
            reset->setEnabled(!selected.isEmpty());
            self->markDirty(combo);
        });
        QObject::connect(combo, qOverload<int>(&QComboBox::activated), combo,
            [self, state, key, combo, reset](int index)
        {
            if (!self || state->loading || state->section.isEmpty() || !self->vpvDoc_ || index < 0) return;
            const QString selected = combo->itemData(index).toString();
            if (selected.isEmpty()) return;
            self->writeSidecarKnown(state->section, key, selected);
            combo->setProperty("inherited", false);
            combo->setProperty("inheritedFromDefault", false);
            reset->setEnabled(true);
            self->markDirty(combo);
        });
        return combo;
    };

    Vpv::RenderingSectionKit renderKit;
    renderKit.receiver = stagingParent;
    renderKit.sectionPrefix = sectionPrefix;
    renderKit.form = &form;
    renderKit.profileFields = profileFields;
    renderKit.profileFieldsLayout = profileFieldsLayout;
    renderKit.addCollapsibleSection = addCollapsibleSection;
    renderKit.addText = addText;
    renderKit.addChoice = addChoice;

    const Vpv::RenderingSectionHandles handles = Vpv::AddVpvRenderingSections(renderKit);
    Vpv::AddVpvProcessingAndReorganise(renderKit, handles);

    auto loadRendererProfile = [self, list, state, fields, profileFields, sectionPrefix](const QString& section)
    {
        if (!self || section.isEmpty()) return;
        state->loading = true;
        state->section = section;
        struct LoadingGuard { bool& active; ~LoadingGuard() { active = false; } } guard{ state->loading };
        const QString defaultSec = (list->count() > 0)
            ? list->item(0)->data(Qt::UserRole).toString()
            : QStringLiteral("vprenderer.Default");
        const bool defaultProfile = section.compare(defaultSec, Qt::CaseInsensitive) == 0;

        for (const StagedField& field : *fields)
        {
            if (!field.widget) continue;
            const bool detachedDup = field.widget->property("vpvDetachedDuplicate").toBool();
            const QString raw = self->readRendererValue(section, field.key, defaultProfile);
            const QString defaultRaw = defaultProfile ? raw : self->readRendererValue(defaultSec, field.key, true);
            QString builtIn;
            if (!Vpv::VpvRenderingDefault(field.key, builtIn))
            {
                const char* tblDef = Vpv::TierTable().Default(field.key.toStdString());
                if (tblDef && *tblDef) builtIn = QString::fromUtf8(tblDef);
            }
            const QString inheritedVal = !defaultRaw.isEmpty() ? defaultRaw : builtIn;
            const QString effective = !raw.isEmpty() ? raw : inheritedVal;

            if (detachedDup)
            {
                // Keep effectiveValue / inheritedValue current on detached duplicate staged combos
                // (e.g. sdr_tone_shape) so intra-section refresh actions (greySdr) stay accurate
                // without touching QComboBox items or posting popup MetaCalls.
                field.widget->setProperty("effectiveValue", effective);
                field.widget->setProperty("inheritedValue", effective);
                continue;
            }

            field.widget->setProperty("profileSection", section);
            field.widget->setProperty("effectiveValue", effective);
            field.widget->setProperty("inheritedValue", inheritedVal);
            field.widget->setProperty("resetValue", inheritedVal);
            field.widget->setProperty("isDefaultProfile", defaultProfile);
            field.widget->setProperty("hasDefaultValue", !defaultProfile && !defaultRaw.isEmpty());
            field.widget->setProperty("inherited", raw.isEmpty() && !defaultProfile);
            field.widget->setProperty("inheritedFromDefault", raw.isEmpty() && !defaultProfile && !defaultRaw.isEmpty());

            if (field.kind == StagedField::Text)
            {
                auto* edit = qobject_cast<QLineEdit*>(field.widget.data());
                if (!edit) continue;
                if (!edit->property("vpvDefaultPlaceholderSaved").toBool())
                {
                    edit->setProperty("vpvDefaultPlaceholder", edit->placeholderText());
                    edit->setProperty("vpvDefaultPlaceholderSaved", true);
                }
                const QString defaultPlaceholder = edit->property("vpvDefaultPlaceholder").toString();
                QString displayed;
                if (!raw.isEmpty())
                {
                    displayed = raw.compare(QStringLiteral("AUTO"), Qt::CaseInsensitive) == 0
                        ? QStringLiteral("Auto") : raw;
                    if (field.displayScale != 1.0)
                    {
                        bool ok = false;
                        const double stored = QLocale::c().toDouble(raw, &ok);
                        if (ok) displayed = QString::number(stored * field.displayScale, 'g', 12);
                    }
                }
                QString placeholderVal = inheritedVal;
                if (field.displayScale != 1.0 && !placeholderVal.isEmpty())
                {
                    bool ok = false;
                    const double stored = QLocale::c().toDouble(placeholderVal, &ok);
                    if (ok) placeholderVal = QString::number(stored * field.displayScale, 'g', 12);
                }
                if (!placeholderVal.isEmpty())
                    edit->setPlaceholderText(defaultProfile
                        ? QStringLiteral("Default: %1").arg(placeholderVal)
                        : QStringLiteral("Inherited: %1").arg(placeholderVal));
                else
                    edit->setPlaceholderText(defaultPlaceholder);
                const QSignalBlocker blocker(edit);
                edit->setText(displayed);
            }
            else if (field.kind == StagedField::Choice)
            {
                auto* combo = qobject_cast<QComboBox*>(field.widget.data());
                if (!combo) continue;
                const bool hasUnspecified = combo->count() > 0 && combo->itemData(0).toString().isEmpty();
                const QString normalizedTarget = Vpv::RetiredChoiceTarget(field.key, effective);
                const QString lookup = normalizedTarget.isEmpty() ? effective : normalizedTarget;
                if (hasUnspecified)
                {
                    const QString friendly = vpvFriendlyChoiceLabel(lookup);
                    if (raw.isEmpty() && !lookup.isEmpty())
                        combo->setItemText(0, defaultProfile
                            ? QStringLiteral("Default: %1").arg(friendly)
                            : QStringLiteral("Inherited: %1").arg(friendly));
                    else
                        combo->setItemText(0, defaultProfile
                            ? QStringLiteral("Use default") : QStringLiteral("Use inherited value"));
                }
                int idx = 0;
                if (raw.isEmpty() && hasUnspecified)
                {
                    idx = 0;
                }
                else
                {
                    const QString rawRetiredTarget = !raw.isEmpty() ? Vpv::RetiredChoiceTarget(field.key, raw) : QString();
                    if (!rawRetiredTarget.isEmpty())
                    {
                        idx = combo->findData(raw, Qt::UserRole, Qt::MatchFixedString);
                        if (idx < 0)
                        {
                            const int targetIdx = combo->findData(rawRetiredTarget, Qt::UserRole, Qt::MatchFixedString);
                            const QString targetLabel = (targetIdx >= 0)
                                ? combo->itemText(targetIdx)
                                : vpvFriendlyChoiceLabel(rawRetiredTarget);
                            combo->addItem(QStringLiteral("%1 (retired - maps to %2)").arg(raw, targetLabel), raw);
                            idx = combo->count() - 1;
                        }
                    }
                    else
                    {
                        idx = combo->findData(lookup, Qt::UserRole, Qt::MatchFixedString);
                        if (idx < 0 && !lookup.isEmpty())
                        {
                            combo->addItem(vpvFriendlyChoiceLabel(lookup), lookup);
                            idx = combo->count() - 1;
                        }
                    }
                    if (idx < 0) idx = 0;
                }
                {
                    const QSignalBlocker blocker(combo);
                    combo->setCurrentIndex(idx);
                }
                const QString resetName = combo->objectName() + QStringLiteral(".reset_override");
                QPushButton* reset = combo->findChild<QPushButton*>(resetName);
                if (!reset && combo->parentWidget())
                    reset = combo->parentWidget()->findChild<QPushButton*>(resetName);
                if (reset)
                    reset->setEnabled(!raw.isEmpty());
            }
            ConfigPageHost::OnBillField(sectionPrefix, field.key, field.widget.data(), self->formApi_);
        }

        // Read the profile's `when` rule from sidecar first, falling back to Bill's VideoProcessor.cfg for $content-gate refresh.
        const QString whenValue = self->readEffectiveRuleValue(section);
        Vpv::RefreshVpvRenderingProfileState(self.data(), profileFields, sectionPrefix, whenValue);
    };

    connect(list, &QListWidget::currentItemChanged, list, [loadRendererProfile](QListWidgetItem* current, QListWidgetItem*)
    {
        if (current)
            loadRendererProfile(current->data(Qt::UserRole).toString());
    });
}

void VpvConfigDialog::buildStagedQueueCard(QWidget* stagingParent, int fixedUnitFieldWidth)
{
    const QString sectionPrefix = QStringLiteral("queue");
    QListWidget* queueList = createMirroredProfileList(
        stagingParent, sectionPrefix, QStringLiteral("queue"));

    auto state = std::make_shared<StagedProfileState>();
    auto fields = std::make_shared<std::vector<StagedField>>();
    auto* dummyHost = new QWidget(stagingParent);
    QFormLayout* form = createStagedForm(dummyHost);
    QPointer<VpvConfigDialog> self(this);

    auto addChoice = [self, &form, state, fields, sectionPrefix](const QString& label,
        const QString& key, const QStringList& choices) -> QComboBox*
    {
        auto* combo = new QComboBox;
        combo->setObjectName(vpvControlName(sectionPrefix, key));
        combo->setAccessibleName(label);
        combo->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        combo->setMinimumContentsLength(0);
        combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        combo->addItem(QStringLiteral("Not set"), QString());
        for (const QString& choice : choices)
            combo->addItem(vpvFriendlyChoiceLabel(choice), choice);
        form->addRow(label, combo);
        fields->push_back({ key, combo, StagedField::Choice, 1.0 });
        QObject::connect(combo, qOverload<int>(&QComboBox::currentIndexChanged), combo,
            [self, state, key, combo](int index)
        {
            if (!self || state->loading || state->section.isEmpty() || !self->vpvDoc_ || index < 0) return;
            const QString selected = combo->itemData(index).toString();
            if (selected.isEmpty()) self->removeSidecarKnown(state->section, key);
            else self->writeSidecarKnown(state->section, key, selected);
            self->markDirty(combo);
        });
        return combo;
    };

    auto addInteger = [self, &form, state, fields, sectionPrefix, fixedUnitFieldWidth](const QString& label,
        const QString& key, int minimum, int maximum, const QString& unit)
    {
        auto* spin = new QSpinBox;
        spin->setObjectName(vpvControlName(sectionPrefix, key));
        spin->setAccessibleName(label);
        spin->setRange(minimum, maximum);
        spin->setButtonSymbols(QAbstractSpinBox::NoButtons);
        spin->setAlignment(Qt::AlignRight);
        spin->setFixedWidth(fixedUnitFieldWidth);
        QWidget* control = spin;
        if (!unit.isEmpty())
        {
            auto* row = new QWidget;
            auto* rowLayout = new QHBoxLayout(row);
            rowLayout->setContentsMargins(0, 0, 0, 0);
            rowLayout->setSpacing(8);
            rowLayout->addWidget(spin);
            auto* unitLabel = new QLabel(unit);
            unitLabel->setObjectName(vpvControlName(sectionPrefix, key) + QStringLiteral(".unit"));
            rowLayout->addWidget(unitLabel);
            rowLayout->addStretch();
            control = row;
        }
        form->addRow(label, control);
        fields->push_back({ key, spin, StagedField::Integer, 1.0 });
        QObject::connect(spin, qOverload<int>(&QSpinBox::valueChanged), spin,
            [self, state, key, spin](int selected)
        {
            if (!self || state->loading || state->section.isEmpty() || !self->vpvDoc_) return;
            const bool original = Vpv::ConfigOriginalPathwayOn([self](const QString& s, const QString& k)
            {
                return self->readSidecarValue(s, k);
            });
            if (Vpv::QueueIntegerEdited(original, self.data(), key, selected))
                self->removeSidecarKnown(state->section, key);
            else
                self->writeSidecarKnown(state->section, key, QString::number(selected));
            self->markDirty(spin);
            if (key == QStringLiteral("target_latency_ms") && self->hostWin_)
                VpvConfigEditorAccess::RefreshPathway(*self->hostWin_);
        });
    };

    Vpv::AddVpvQueueRows(form, addChoice, addInteger, fields, queueList,
        [](int ms) { return queueLatencyNoteText(ms); }, MainConfigSchema::QueueTargetLatencyMaxMs,
        [](const QString& text) { return vpvHelpLabel(text); }, pageDir_.unitCardStash());

    auto loadQueueProfile = [self, queueList, state, fields, sectionPrefix](const QString& section)
    {
        if (!self || section.isEmpty()) return;
        state->loading = true;
        state->section = section;
        struct LoadingGuard { bool& active; ~LoadingGuard() { active = false; } } guard{ state->loading };
        const QString defaultSec = (queueList && queueList->count() > 0)
            ? queueList->item(0)->data(Qt::UserRole).toString() : QStringLiteral("queue");
        const bool defaultProfile = section.compare(defaultSec, Qt::CaseInsensitive) == 0;
        const bool original = Vpv::ConfigOriginalPathwayOn([self](const QString& s, const QString& k)
        {
            return self->readSidecarValue(s, k);
        });

        for (const StagedField& field : *fields)
        {
            if (!field.widget) continue;
            QString raw = self->readSidecarValue(section, field.key);
            if (raw.isEmpty() && field.key == Vpv::QueueRowsDetail::LookaheadKey())
                raw = self->readHostBillFallback(section, field.key);
            if (raw.isEmpty() && defaultProfile && section.compare(QStringLiteral("queue"), Qt::CaseInsensitive) != 0)
            {
                raw = self->readSidecarValue(QStringLiteral("queue"), field.key);
                if (raw.isEmpty() && field.key == Vpv::QueueRowsDetail::LookaheadKey())
                    raw = self->readHostBillFallback(QStringLiteral("queue"), field.key);
            }
            const bool lowLatencyPath = Vpv::QueueOnLowLatencyPath(
                original, section, self->readSidecarValue(section, QStringLiteral("low_latency_path")));
            QString configured = raw;
            if (Vpv::QueueDelayShowsOff(original, sectionPrefix, raw, field.key, lowLatencyPath))
                configured = QStringLiteral("0");
            else if (configured.isEmpty() && !defaultProfile &&
                !Vpv::QueueOwnOnlyField(original, sectionPrefix, field.key))
            {
                configured = self->readSidecarValue(defaultSec, field.key);
                if (configured.isEmpty() && field.key == Vpv::QueueRowsDetail::LookaheadKey())
                    configured = self->readHostBillFallback(defaultSec, field.key);
            }
            if (configured.isEmpty())
                configured = Vpv::QueueFallback(original, field.key, lowLatencyPath);

            field.widget->setProperty("profileSection", section);
            field.widget->setProperty("effectiveValue", configured);
            if (field.kind == StagedField::Integer)
            {
                auto* spin = qobject_cast<QSpinBox*>(field.widget.data());
                if (!spin) continue;
                const QSignalBlocker blocker(spin);
                spin->setValue(Vpv::QueueLoadedInteger(original, spin, configured));
            }
            else if (field.kind == StagedField::Choice)
            {
                auto* combo = qobject_cast<QComboBox*>(field.widget.data());
                if (!combo) continue;
                if (field.key == QStringLiteral("low_latency_path") && combo->count() > 0)
                    combo->setItemText(0, Vpv::QueueLowLatencyUnsetText(original, section));
                const int idx = raw.isEmpty() ? 0 : combo->findData(raw, Qt::UserRole, Qt::MatchFixedString);
                const QSignalBlocker blocker(combo);
                combo->setCurrentIndex(idx >= 0 ? idx : 0);
            }
        }
        Vpv::RefreshQueueRows(original, *fields);
    };

    auto boundPolicyPreset = std::make_shared<QPointer<QComboBox>>();
    auto bindPolicyPreset = [self, queueList, state, fields, boundPolicyPreset]()
    {
        if (!self || !queueList) return;
        QWidget* hostSearchRoot = (self->hostBridge_.pagesRoot && self->hostBridge_.pagesRoot())
            ? self->hostBridge_.pagesRoot()
            : static_cast<QWidget*>(self->hostWin_.data());
        if (!hostSearchRoot) return;
        auto* policyPreset = hostSearchRoot->findChild<QComboBox*>(QStringLiteral("config.queue.policy_preset"));
        if (!policyPreset || boundPolicyPreset->data() == policyPreset) return;
        if (QComboBox* prev = boundPolicyPreset->data())
            prev->disconnect(queueList);
        *boundPolicyPreset = policyPreset;
        connect(policyPreset, qOverload<int>(&QComboBox::currentIndexChanged), queueList,
            [self, queueList, policyPreset, state, fields, boundPolicyPreset](int idx)
        {
            if (!self || !queueList || boundPolicyPreset->data() != policyPreset || queueList->window() != self.data() ||
                state->loading || !self->vpvDoc_ || idx < 0) return;
            const QString presetId = policyPreset->itemData(idx).toString();
            if (presetId.isEmpty()) return;
            const bool original = Vpv::ConfigOriginalPathwayOn([self](const QString& s, const QString& k)
            {
                return self->readSidecarValue(s, k);
            });
            if (original) return;
            // F173 / F72: target Bill's currently selected queue section (not VP-V dialog's state->section)
            // and never zero target_latency_ms on non-low-latency queues. Write low_latency_path directly
            // to targetSection in vpvDoc_, and update VP-V's live controls ONLY if both sections match.
            QString hostSelectedQueue;
            if (self->hostWin_)
            {
                if (QListWidget* hostQueueList = VpvConfigEditorAccess::FindHostProfileList(
                        *self->hostWin_, QStringLiteral("queue")))
                {
                    if (QListWidgetItem* cur = hostQueueList->currentItem())
                        hostSelectedQueue = cur->data(Qt::UserRole).toString();
                }
            }
            const QString targetSectionQ = !hostSelectedQueue.isEmpty() ? hostSelectedQueue : state->section;
            if (targetSectionQ.isEmpty()) return;
            const std::string targetSection = targetSectionQ.toStdString();
            const bool namedLowLatency = ConfigFile::NormalizeName(targetSection) == "queue.low_latency";
            const bool isLowLatencyPreset = (presetId == QStringLiteral("low_latency"));
            Vpv::QueuePresetWrites(original, *self->vpvDoc_, targetSection);
            if (isLowLatencyPreset)
                self->writeSidecarKnown(targetSectionQ, QStringLiteral("low_latency_path"), QStringLiteral("on"));
            else if (namedLowLatency)
                self->writeSidecarKnown(targetSectionQ, QStringLiteral("low_latency_path"), QStringLiteral("off"));
            else
                self->removeSidecarKnown(targetSectionQ, QStringLiteral("low_latency_path"));
            if (!state->section.isEmpty() && targetSectionQ.compare(state->section, Qt::CaseInsensitive) == 0)
            {
                if (isLowLatencyPreset)
                {
                    if (auto* latSpin = qobject_cast<QSpinBox*>(Vpv::QueueRowsDetail::FieldWidget(*fields,
                        QStringLiteral("config.queue.target_latency_ms"))))
                    {
                        const QSignalBlocker blocker(latSpin);
                        latSpin->setValue(0);
                    }
                }
                Vpv::QueuePresetApplied(original, *fields, targetSectionQ, presetId);
            }
            self->markDirty(policyPreset);
            if (self->hostWin_)
                VpvConfigEditorAccess::RefreshPathway(*self->hostWin_);
        });
    };
    bindPolicyPreset();
    rebindHostListHooks_.push_back([bindPolicyPreset](bool)
    {
        bindPolicyPreset();
    });

    connect(queueList, &QListWidget::currentItemChanged, queueList, [loadQueueProfile](QListWidgetItem* current, QListWidgetItem*)
    {
        if (current)
            loadQueueProfile(current->data(Qt::UserRole).toString());
    });
    if (queueList->count() > 0)
        loadQueueProfile(queueList->item(queueList->currentRow() >= 0 ? queueList->currentRow() : 0)->data(Qt::UserRole).toString());
}

void VpvConfigDialog::buildStagedScalingCards(QWidget* stagingParent)
{
    const QString sectionPrefix = QStringLiteral("vprenderer.scaling");
    QListWidget* scalingList = createMirroredProfileList(
        stagingParent, sectionPrefix, QStringLiteral("vprenderer.scaling.Default"));

    auto state = std::make_shared<StagedProfileState>();
    auto fields = std::make_shared<std::vector<StagedField>>();
    auto* dummyHost = new QWidget(stagingParent);
    QFormLayout* form = createStagedForm(dummyHost);
    QPointer<VpvConfigDialog> self(this);

    auto scalingEffectiveFallback = [self, scalingList](const QString& section, const QString& key) -> QString
    {
        const QString defaultSec = (scalingList && scalingList->count() > 0)
            ? scalingList->item(0)->data(Qt::UserRole).toString() : QStringLiteral("vprenderer.scaling.Default");
        const bool defaultProfile = section.compare(defaultSec, Qt::CaseInsensitive) == 0;
        QString effective;
        if (!defaultProfile)
        {
            effective = self->readSidecarValue(defaultSec, key);
            if (effective.isEmpty())
                effective = self->readHostBillFallback(defaultSec, key);
        }
        if (effective.isEmpty())
        {
            if (key == QStringLiteral("chroma_upscaler") || key == QStringLiteral("dithering"))
                effective = QStringLiteral("AUTO");
            else if (key == QStringLiteral("downscale_light") || key == QStringLiteral("upscale_light"))
                effective = QStringLiteral("linear");
            else if (key == QStringLiteral("chroma_upscale_vp"))
                effective = QStringLiteral("off");
        }
        return effective;
    };

    auto addChoice = [self, &form, state, fields, sectionPrefix, scalingEffectiveFallback](const QString& label,
        const QString& key, const QStringList& choices) -> QComboBox*
    {
        auto* combo = new QComboBox;
        combo->setObjectName(vpvControlName(sectionPrefix, key));
        combo->setAccessibleName(label);
        combo->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        combo->setMinimumContentsLength(0);
        combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        for (const QString& choice : choices)
            combo->addItem(vpvFriendlyChoiceLabel(choice), choice);
        auto* row = new QWidget;
        auto* rowLayout = new QHBoxLayout(row);
        rowLayout->setContentsMargins(0, 0, 0, 0);
        rowLayout->setSpacing(6);
        rowLayout->addWidget(combo, 1);
        auto* reset = new QPushButton(QStringLiteral("Reset"), row);
        reset->setObjectName(combo->objectName() + QStringLiteral(".reset_override"));
        reset->setMinimumWidth(56);
        reset->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        rowLayout->addWidget(reset);
        form->addRow(label, row);
        fields->push_back({ key, combo, StagedField::Choice, 1.0 });

        QObject::connect(reset, &QPushButton::clicked, reset,
            [self, state, key, combo, reset, scalingEffectiveFallback]()
        {
            if (!self || state->loading || state->section.isEmpty() || !self->vpvDoc_) return;
            self->removeSidecarKnown(state->section, key);
            state->loading = true;
            const QString fallback = scalingEffectiveFallback(state->section, key);
            int idx = combo->findData(fallback, Qt::UserRole, Qt::MatchFixedString);
            if (idx < 0) idx = 0;
            {
                const QSignalBlocker blocker(combo);
                combo->setCurrentIndex(idx);
            }
            combo->setProperty("effectiveValue", fallback);
            combo->setProperty("inherited", true);
            state->loading = false;
            reset->setEnabled(false);
            self->markDirty(combo);
        });
        QObject::connect(combo, qOverload<int>(&QComboBox::currentIndexChanged), combo,
            [self, state, key, combo, reset](int index)
        {
            if (!self || state->loading || state->section.isEmpty() || !self->vpvDoc_ || index < 0) return;
            const QString selected = combo->itemData(index).toString();
            if (selected.isEmpty()) self->removeSidecarKnown(state->section, key);
            else self->writeSidecarKnown(state->section, key, selected);
            reset->setEnabled(!selected.isEmpty());
            self->markDirty(combo);
        });
        return combo;
    };

    auto addAutoStatus = [&form, sectionPrefix](const QString& key, QWidget* control)
    {
        if (!form || !control) return;
        auto* status = vpvHelpLabel(QString());
        status->setObjectName(vpvControlName(sectionPrefix, key) + QStringLiteral(".auto_status"));
        status->setVisible(false);
        form->addRow(QString(), status);
    };

    const size_t firstScalingCard = pageDir_.unitCardStash().size();
    Vpv::AddVpvScalingRows(form, addChoice, addAutoStatus,
        [](QFormLayout* f, QWidget* w, double ms, bool measured) { Vpv::MarkGpuCost(f, w, ms, measured); },
        [](const QString& v) { return vpvFriendlyChoiceLabel(v); },
        pageDir_.unitCardStash());
    auto attachScalingPicker = [scalingList](QWidget* cardBody, const QString& objectName)
    {
        auto* cardForm = cardBody ? qobject_cast<QFormLayout*>(cardBody->layout()) : nullptr;
        if (!cardForm) return;
        auto* picker = new QComboBox;
        picker->setObjectName(objectName);
        picker->setAccessibleName(QStringLiteral("Scaling profile"));
        picker->setToolTip(QStringLiteral(
            "The Scaling profile ([vprenderer.scaling.*]) in vpv.cfg that these controls edit."));
        cardForm->insertRow(0, QStringLiteral("Scaling profile"), picker);
        Vpv::ProfileUseDetail::FollowList(picker, scalingList);
    };
    for (size_t i = firstScalingCard; i < pageDir_.unitCardStash().size(); ++i)
    {
        const Vpv::UnitCard& card = pageDir_.unitCardStash()[i];
        if (card.unit == QStringLiteral("scaling") && card.id == QStringLiteral("chroma"))
            attachScalingPicker(card.body, QStringLiteral("vpv.scaling.profile"));
        else if (card.unit == QStringLiteral("output") && card.id == QStringLiteral("dither_choice"))
            attachScalingPicker(card.body, QStringLiteral("vpv.output.scaling_profile"));
    }

    auto loadScalingProfile = [self, scalingList, state, fields, scalingEffectiveFallback](const QString& section)
    {
        if (!self || section.isEmpty()) return;
        state->loading = true;
        state->section = section;
        struct LoadingGuard { bool& active; ~LoadingGuard() { active = false; } } guard{ state->loading };
        const QString defaultSec = (scalingList && scalingList->count() > 0)
            ? scalingList->item(0)->data(Qt::UserRole).toString() : QStringLiteral("vprenderer.scaling.Default");
        const bool defaultProfile = section.compare(defaultSec, Qt::CaseInsensitive) == 0;

        for (const StagedField& field : *fields)
        {
            auto* combo = qobject_cast<QComboBox*>(field.widget.data());
            if (!combo) continue;
            QString raw = self->readSidecarValue(section, field.key);
            if (raw.isEmpty() && defaultProfile && section.compare(QStringLiteral("vprenderer.scaling"), Qt::CaseInsensitive) != 0)
                raw = self->readSidecarValue(QStringLiteral("vprenderer.scaling"), field.key);
            QString hostVal;
            if (raw.isEmpty())
                hostVal = self->readHostBillFallback(section, field.key);
            QString effective = !raw.isEmpty() ? raw : hostVal;
            if (effective.isEmpty())
                effective = scalingEffectiveFallback(section, field.key);
            int idx = combo->findData(effective, Qt::UserRole, Qt::MatchFixedString);
            if (idx < 0 && !effective.isEmpty())
            {
                combo->addItem(vpvFriendlyChoiceLabel(effective), effective);
                idx = combo->count() - 1;
            }
            {
                const QSignalBlocker blocker(combo);
                combo->setCurrentIndex(idx >= 0 ? idx : 0);
            }
            combo->setProperty("profileSection", section);
            combo->setProperty("effectiveValue", effective);
            combo->setProperty("inherited", raw.isEmpty() && hostVal.isEmpty() && !defaultProfile);
            if (QWidget* parent = combo->parentWidget())
                if (auto* reset = parent->findChild<QPushButton*>(combo->objectName() + QStringLiteral(".reset_override")))
                    reset->setEnabled(!raw.isEmpty());
        }
    };

    connect(scalingList, &QListWidget::currentItemChanged, scalingList, [loadScalingProfile](QListWidgetItem* current, QListWidgetItem*)
    {
        if (current)
            loadScalingProfile(current->data(Qt::UserRole).toString());
    });
    if (scalingList->count() > 0)
        loadScalingProfile(scalingList->item(scalingList->currentRow() >= 0 ? scalingList->currentRow() : 0)->data(Qt::UserRole).toString());
}

void VpvConfigDialog::buildStagedViewportCard(QWidget* stagingParent)
{
    const QString sectionPrefix = QStringLiteral("vprenderer.viewport");
    QListWidget* viewportList = createMirroredProfileList(
        stagingParent, sectionPrefix, QStringLiteral("vprenderer.viewport.Default"));

    auto state = std::make_shared<StagedProfileState>();
    auto fields = std::make_shared<std::vector<StagedField>>();
    auto* body = new QWidget;
    QFormLayout* form = createStagedForm(body);
    QPointer<VpvConfigDialog> self(this);

    auto* viewportPicker = new QComboBox;
    viewportPicker->setObjectName(QStringLiteral("vpv.viewport.profile"));
    viewportPicker->setAccessibleName(QStringLiteral("Screen profile"));
    viewportPicker->setToolTip(QStringLiteral(
        "The Screen profile ([vprenderer.viewport.*]) in vpv.cfg that edge blanking edits."));
    form->addRow(QStringLiteral("Screen profile"), viewportPicker);
    Vpv::ProfileUseDetail::FollowList(viewportPicker, viewportList);

    auto addText = [self, form, state, fields, sectionPrefix](const QString& label,
        const QString& key, const QString& unit) -> QLineEdit*
    {
        auto* edit = new QLineEdit;
        edit->setObjectName(vpvControlName(sectionPrefix, key));
        edit->setAccessibleName(label);
        edit->setPlaceholderText(QStringLiteral("0"));
        edit->setMaximumWidth(100);
        if (!unit.isEmpty())
            edit->setAccessibleDescription(QStringLiteral("Value in %1.").arg(unit));
        auto* row = new QWidget;
        auto* rowLayout = new QHBoxLayout(row);
        rowLayout->setContentsMargins(0, 0, 0, 0);
        rowLayout->setSpacing(6);
        rowLayout->addWidget(edit);
        if (!unit.isEmpty())
            rowLayout->addWidget(new QLabel(unit, row));
        rowLayout->addStretch(1);
        form->addRow(label, row);
        fields->push_back({ key, edit, StagedField::Text, 1.0 });

        QObject::connect(edit, &QLineEdit::textChanged, edit,
            [self, state, key, edit](const QString& text)
        {
            if (!self || state->loading || state->section.isEmpty() || !self->vpvDoc_) return;
            const QString trimmed = text.trimmed();
            if (trimmed.isEmpty())
                self->removeSidecarKnown(state->section, key);
            else
                self->writeSidecarKnown(state->section, key, trimmed);
            self->markDirty(edit);
        });
        return edit;
    };

    ConfigEditorFormHelpers::AddEdgeBlankingRows(form, addText,
        [](const QString& text) { return vpvHelpLabel(text); });

    pageDir_.unitCardStash().push_back({
        QStringLiteral("scaling"),
        QStringLiteral("edge_blanking"),
        QStringLiteral("Edge blanking (Screen)"),
        QStringLiteral("Output pixels kept black at each panel edge for the selected Screen profile in vpv.cfg."),
        body,
        true
    });

    auto loadViewportProfile = [self, viewportList, state, fields](const QString& section)
    {
        if (!self || section.isEmpty()) return;
        state->loading = true;
        state->section = section;
        struct LoadingGuard { bool& active; ~LoadingGuard() { active = false; } } guard{ state->loading };
        const QString defaultSec = (viewportList && viewportList->count() > 0)
            ? viewportList->item(0)->data(Qt::UserRole).toString()
            : QStringLiteral("vprenderer.viewport.Default");
        const bool defaultProfile = section.compare(defaultSec, Qt::CaseInsensitive) == 0;

        for (const StagedField& field : *fields)
        {
            auto* edit = qobject_cast<QLineEdit*>(field.widget.data());
            if (!edit) continue;
            QString raw = self->readSidecarValue(section, field.key);
            if (raw.isEmpty() && defaultProfile &&
                section.compare(QStringLiteral("vprenderer.viewport"), Qt::CaseInsensitive) != 0)
            {
                raw = self->readSidecarValue(QStringLiteral("vprenderer.viewport"), field.key);
            }
            const QString defaultVal = defaultProfile ? raw : self->readSidecarValue(defaultSec, field.key);
            edit->setProperty("profileSection", section);
            edit->setProperty("inherited", raw.isEmpty() && !defaultProfile);
            if (!defaultProfile && !defaultVal.isEmpty())
                edit->setPlaceholderText(QStringLiteral("Inherited: %1").arg(defaultVal));
            else
                edit->setPlaceholderText(QStringLiteral("0"));
            const QSignalBlocker blocker(edit);
            edit->setText(raw);
        }
    };

    connect(viewportList, &QListWidget::currentItemChanged, viewportList,
        [loadViewportProfile](QListWidgetItem* current, QListWidgetItem*)
    {
        if (current)
            loadViewportProfile(current->data(Qt::UserRole).toString());
    });
    if (viewportList->count() > 0)
        loadViewportProfile(viewportList->item(viewportList->currentRow() >= 0 ? viewportList->currentRow() : 0)->data(Qt::UserRole).toString());
}

void VpvConfigDialog::buildStagedMotionCard(QWidget* stagingParent)
{
    const QString sectionPrefix = QStringLiteral("vprenderer.motion");
    QListWidget* motionList = createMirroredProfileList(
        stagingParent, sectionPrefix, QStringLiteral("vprenderer.motion.Default"));

    auto state = std::make_shared<StagedProfileState>();
    auto* body = new QWidget;
    QFormLayout* form = createStagedForm(body);
    QPointer<VpvConfigDialog> self(this);

    auto* motionPicker = new QComboBox;
    motionPicker->setObjectName(QStringLiteral("vpv.motion.profile"));
    motionPicker->setAccessibleName(QStringLiteral("Motion profile"));
    motionPicker->setToolTip(QStringLiteral(
        "The Motion profile ([vprenderer.motion.*]) in vpv.cfg that motion handling edits."));
    form->addRow(QStringLiteral("Motion profile"), motionPicker);
    Vpv::ProfileUseDetail::FollowList(motionPicker, motionList);

    auto* combo = new QComboBox;
    combo->setObjectName(vpvControlName(sectionPrefix, QStringLiteral("motion_engine")));
    combo->setAccessibleName(QStringLiteral("Motion handling"));
    combo->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    combo->setMinimumContentsLength(0);
    combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    combo->addItem(QStringLiteral("Default: Auto"), QString());
    combo->addItem(QStringLiteral("Auto (VP when both are configured)"), QStringLiteral("auto"));
    combo->addItem(QStringLiteral("VP motion (de-judder / interpolation)"), QStringLiteral("vp"));
    combo->addItem(QStringLiteral("libplacebo smooth motion"), QStringLiteral("smooth_motion"));
    combo->setToolTip(QStringLiteral(
        "Chooses VP's motion handling (de-judder / interpolation) or libplacebo's smooth motion - "
        "one or the other, never both. Auto picks whichever is configured (VP when both). Key: motion_engine."));
    // CT-17: mutually exclusive buttons for motion_engine (same pattern as LedDrivePage.cpp command_source);
    // combo stays hidden as the authoritative value holder.
    auto* engineButtons = new QWidget;
    engineButtons->setObjectName(vpvControlName(sectionPrefix, QStringLiteral("motion_engine.buttons")));
    combo->setParent(engineButtons);
    combo->setVisible(false);
    auto* engineLayout = new QHBoxLayout(engineButtons);
    engineLayout->setContentsMargins(0, 0, 0, 0);
    auto* engineGroup = new QButtonGroup(engineButtons);
    engineGroup->setExclusive(true);
    const QStringList engineLabels = {
        QStringLiteral("Default / Inherited"),
        QStringLiteral("Auto"),
        QStringLiteral("VP motion"),
        QStringLiteral("libplacebo smooth motion"),
    };
    const QStringList engineIds = {
        QStringLiteral("default"),
        QStringLiteral("auto"),
        QStringLiteral("vp"),
        QStringLiteral("smooth_motion"),
    };
    std::vector<QRadioButton*> engineRadios;
    engineRadios.reserve(static_cast<size_t>(engineLabels.size()));
    for (int i = 0; i < engineLabels.size(); ++i)
    {
        auto* radio = new QRadioButton(engineLabels[i]);
        radio->setObjectName(vpvControlName(sectionPrefix, QStringLiteral("motion_engine.") + engineIds[i]));
        radio->setToolTip(combo->toolTip());
        engineGroup->addButton(radio, i);
        engineLayout->addWidget(radio);
        engineRadios.push_back(radio);
        QObject::connect(radio, &QRadioButton::clicked, engineButtons, [combo, i]() {
            if (combo->currentIndex() != i)
                combo->setCurrentIndex(i);
        });
    }
    engineLayout->addStretch(1);
    auto syncEngineRadios = [combo, engineRadios]() {
        if (!engineRadios.empty() && combo->count() > 0)
            engineRadios[0]->setText(combo->itemText(0));
        const int cur = combo->currentIndex();
        for (int i = 0; i < static_cast<int>(engineRadios.size()); ++i)
        {
            const QSignalBlocker blocker(engineRadios[static_cast<size_t>(i)]);
            engineRadios[static_cast<size_t>(i)]->setChecked(i == cur);
        }
    };
    form->addRow(QStringLiteral("Motion handling"), engineButtons);
    form->addRow(vpvHelpLabel(QStringLiteral(
        "Applies to the selected Motion profile ([vprenderer.motion.*]) in vpv.cfg.")));

    QObject::connect(combo, qOverload<int>(&QComboBox::currentIndexChanged), combo,
        [self, state, combo, syncEngineRadios](int index)
    {
        syncEngineRadios();
        if (!self || state->loading || state->section.isEmpty() || !self->vpvDoc_ || index < 0) return;
        const QString selected = combo->itemData(index).toString();
        if (selected.isEmpty())
            self->removeSidecarKnown(state->section, QStringLiteral("motion_engine"));
        else
            self->writeSidecarKnown(state->section, QStringLiteral("motion_engine"), selected);
        self->markDirty(combo);
    });

    pageDir_.unitCardStash().push_back({
        QStringLiteral("motion"),
        QStringLiteral("motion_handling"),
        QStringLiteral("Motion handling"),
        QStringLiteral("Selects VP's motion processing or libplacebo smooth motion for the Motion profile in vpv.cfg."),
        body,
        true
    });

    auto loadMotionProfile = [self, motionList, state, combo, syncEngineRadios](const QString& section)
    {
        if (!self || section.isEmpty()) return;
        state->loading = true;
        state->section = section;
        struct LoadingGuard { bool& active; ~LoadingGuard() { active = false; } } guard{ state->loading };
        const QString defaultSec = (motionList && motionList->count() > 0)
            ? motionList->item(0)->data(Qt::UserRole).toString()
            : QStringLiteral("vprenderer.motion.Default");
        const bool defaultProfile = section.compare(defaultSec, Qt::CaseInsensitive) == 0;
        QString raw = self->readSidecarValue(section, QStringLiteral("motion_engine"));
        if (raw.isEmpty() && defaultProfile &&
            section.compare(QStringLiteral("vprenderer.motion"), Qt::CaseInsensitive) != 0)
        {
            raw = self->readSidecarValue(QStringLiteral("vprenderer.motion"), QStringLiteral("motion_engine"));
        }
        const QString defaultVal = defaultProfile
            ? raw
            : self->readSidecarValue(defaultSec, QStringLiteral("motion_engine"));
        const QString inherited = !defaultVal.isEmpty() ? defaultVal : QStringLiteral("auto");
        combo->setItemText(0, defaultProfile
            ? QStringLiteral("Default: %1").arg(vpvFriendlyChoiceLabel(inherited))
            : QStringLiteral("Inherited: %1").arg(vpvFriendlyChoiceLabel(inherited)));
        int idx = 0;
        if (!raw.isEmpty())
        {
            idx = combo->findData(raw, Qt::UserRole, Qt::MatchFixedString);
            if (idx < 0) idx = 0;
        }
        combo->setProperty("profileSection", section);
        combo->setProperty("inherited", raw.isEmpty() && !defaultProfile);
        const QSignalBlocker blocker(combo);
        combo->setCurrentIndex(idx);
        syncEngineRadios();
    };

    connect(motionList, &QListWidget::currentItemChanged, motionList,
        [loadMotionProfile](QListWidgetItem* current, QListWidgetItem*)
    {
        if (current)
            loadMotionProfile(current->data(Qt::UserRole).toString());
    });
    if (motionList->count() > 0)
        loadMotionProfile(motionList->item(motionList->currentRow() >= 0 ? motionList->currentRow() : 0)->data(Qt::UserRole).toString());
}

void VpvConfigDialog::buildProfileUseCards(QWidget* stagingParent)
{
    QPointer<VpvConfigDialog> self(this);
    auto wirePrefix = [this, self, stagingParent](const QString& prefix, const QString& title, const QString& defaultSection)
    {
        QListWidget* list = createMirroredProfileList(
            stagingParent, prefix, defaultSection,
            QStringLiteral("vpv.profileUse.%1.profiles").arg(prefix));
        Vpv::ProfileRuleStore store;
        store.readVpvRule = [self](const QString& section) -> QString
        {
            return self ? self->readSidecarValue(section, QStringLiteral("when")) : QString();
        };
        store.writeVpvRule = [self](const QString& section, const QString& text)
        {
            if (!self || !self->vpvDoc_ || section.isEmpty()) return;
            const QString trimmed = text.trimmed();
            if (trimmed.isEmpty())
                self->removeSidecarKnown(section, QStringLiteral("when"));
            else
                self->writeSidecarKnown(section, QStringLiteral("when"), trimmed);
            self->markDirty();
        };
        Vpv::AddVpvProfileUseRows(prefix, title, list, std::move(store),
            [](const QString& text) { return vpvHelpLabel(text); }, pageDir_.unitCardStash());
    };
    wirePrefix(QStringLiteral("queue"), QStringLiteral("Queue"), QStringLiteral("queue"));
    wirePrefix(QStringLiteral("vprenderer"), QStringLiteral("VP Renderer"), QStringLiteral("vprenderer.Default"));
}

void VpvConfigDialog::buildStagedVpvShortcutsCard(QWidget* stagingParent)
{
    (void)stagingParent;
    QPointer<VpvConfigDialog> self(this);
    auto* body = new QWidget;
    auto* form = new QFormLayout(body);
    form->setContentsMargins(0, 0, 0, 0);
    form->setHorizontalSpacing(14);
    form->setVerticalSpacing(8);

    struct VpvShortcutSpec
    {
        const char* label;
        const char* key;
        const char* defaultChord;
        const char* tip;
    };
    const VpvShortcutSpec kSpecs[] = {
        {
            "Save problem report",
            "state_report",
            ShortcutDefaultChord("state_report"),
            "Saves a diagnostic problem report zip to logs\\reports. Stored in vpv.cfg [shortcuts] state_report."
        },
        {
            "Toggle live activity toast",
            "toggle_activity_toast",
            VpvShortcuts::VpDefaultChord("toggle_activity_toast"),
            "Cycles the live activity corner toast (Off / Brief / Detailed) during playback. Stored in vpv.cfg [shortcuts] toggle_activity_toast."
        },
        {
            "Room lights (dark / lit)",
            "room_lights",
            ShortcutDefaultChord("room_lights"),
            "Manually toggles dark / lit room-light override for the session. Stored in vpv.cfg [shortcuts] room_lights."
        },
        {
            "Raw capture recording",
            "raw_capture",
            ShortcutDefaultChord("raw_capture"),
            "Toggles raw capture recording (requires VP_RAW_CAPTURE_PATH). Stored in vpv.cfg [shortcuts] raw_capture."
        },
        {
            "DV comparison capture",
            "dv_compare_capture",
            ShortcutDefaultChord("dv_compare_capture"),
            "Starts or stops a Dolby Vision comparison capture (requires dv_compare_capture_folder). Stored in vpv.cfg [shortcuts] dv_compare_capture."
        }
    };

    const QString absent = QStringLiteral("\x01");
    for (const VpvShortcutSpec& spec : kSpecs)
    {
        const QString key = QString::fromLatin1(spec.key);
        const QString defaultChord = spec.defaultChord ? QString::fromLatin1(spec.defaultChord) : QString();
        const QString rawVal = readSidecarValue(QStringLiteral("shortcuts"), key, absent);
        const bool isExplicit = (rawVal != absent);
        const QString storedText = isExplicit ? rawVal : QString();

        auto* row = new QWidget;
        auto* rowLayout = new QHBoxLayout(row);
        rowLayout->setContentsMargins(0, 0, 0, 0);
        rowLayout->setSpacing(6);

        auto* edit = new QLineEdit(storedText);
        edit->setObjectName(QStringLiteral("config.shortcuts.") + key);
        edit->setAccessibleName(QString::fromLatin1(spec.label));
        edit->setProperty("vpvExplicitOverride", isExplicit);
        edit->setToolTip(QString::fromLatin1(spec.tip));

        auto updatePlaceholder = [edit, defaultChord]()
        {
            const bool explicitSet = edit->property("vpvExplicitOverride").toBool();
            if (explicitSet && edit->text().trimmed().isEmpty())
            {
                edit->setPlaceholderText(QStringLiteral("Explicitly disabled (click Reset to restore default)"));
                return;
            }
            edit->setPlaceholderText(defaultChord.isEmpty()
                ? QStringLiteral("Default: none (enter a shortcut such as Ctrl+Alt+L)")
                : QStringLiteral("Default: %1").arg(defaultChord));
        };
        updatePlaceholder();

        auto* resetBtn = new QToolButton;
        resetBtn->setObjectName(edit->objectName() + QStringLiteral(".reset"));
        resetBtn->setIcon(resetBtn->style()->standardIcon(QStyle::SP_BrowserReload));
        resetBtn->setFixedSize(26, 26);
        resetBtn->setToolTip(QStringLiteral("Remove explicit override and restore default shortcut"));
        resetBtn->setAccessibleName(resetBtn->toolTip());
        resetBtn->setEnabled(isExplicit);

        QObject::connect(edit, &QLineEdit::textChanged, edit,
            [self, key, edit, resetBtn, updatePlaceholder](const QString& text)
        {
            edit->setProperty("vpvExplicitOverride", true);
            resetBtn->setEnabled(true);
            updatePlaceholder();
            if (!self || !self->vpvDoc_) return;
            self->writeSidecarKnown(QStringLiteral("shortcuts"), key, text.trimmed());
            self->markDirty(edit);
        });
        QObject::connect(resetBtn, &QToolButton::clicked, edit,
            [self, key, edit, resetBtn, updatePlaceholder]()
        {
            {
                const QSignalBlocker blocker(edit);
                edit->clear();
            }
            edit->setProperty("vpvExplicitOverride", false);
            resetBtn->setEnabled(false);
            updatePlaceholder();
            if (!self || !self->vpvDoc_) return;
            self->removeSidecarKnown(QStringLiteral("shortcuts"), key);
            self->markDirty(edit);
        });

        rowLayout->addWidget(edit, 1);
        rowLayout->addWidget(resetBtn);
        form->addRow(QString::fromLatin1(spec.label), row);
    }

    form->addRow(vpvHelpLabel(QStringLiteral(
        "Use one key (A-Z, 0-9, F1-F24, Esc or Enter) with optional Ctrl, Alt or Shift, or leave empty after editing to disable. "
        "Shortcut conflicts with Bill's shortcuts are checked on Save.")));

    pageDir_.unitCardStash().push_back({
        QStringLiteral("both"),
        QStringLiteral("vpv_shortcuts"),
        QStringLiteral("VP-V Keyboard Shortcuts"),
        QStringLiteral("VP-V's own fixed shortcuts, stored in vpv.cfg (Bill's shortcuts stay on his Shortcuts page)."),
        body,
        false
    });
}

QStringList VpvConfigDialog::collectContentGateWarnings() const
{
    QStringList warnings;
    if (!loaded_ || !vpvDoc_)
        return warnings;
    // 2A.1 (Hunt 2, 02-dv L6): warn for every content-gated profile in vpv.cfg that sets one
    // of the content classifier's own inputs (ignored by the renderer to prevent rule loops).
    for (const std::string& sec : sectionNamesAllowingBom(*vpvDoc_))
    {
        const std::string normSec = ConfigFile::NormalizeName(sec);
        if (normSec.rfind("vprenderer.", 0) != 0 && normSec.rfind("profiles.", 0) != 0)
            continue;
        std::string whenExpr;
        std::vector<std::pair<std::string, std::string>> settings;
        for (const auto& kv : sectionSettingsAllowingEquals(*vpvDoc_, sec))
        {
            const std::string normKey = ConfigFile::NormalizeName(kv.first);
            if (normKey == "when")
                whenExpr = ConfigFile::Trim(kv.second);
            else
                settings.emplace_back(normKey, kv.second);
        }
        if (whenExpr.empty())
            continue;
        Vpv::RuleExpression::Expression compiled;
        std::string exprErr;
        if (!compiled.Compile(whenExpr, exprErr, false))
            continue;
        if (compiled.Variables().count("content") == 0)
            continue;
        for (const auto& kv : settings)
        {
            if (RendererProfileConfig::IsContentClassifierInput(kv.first))
            {
                warnings.push_back(QStringLiteral("[%1] %2 is ignored: the profile's when= reads content, which this key changes")
                    .arg(QString::fromStdString(sec), QString::fromStdString(kv.first)));
            }
        }
    }
    return warnings;
}

QPushButton* VpvConfigDialog::addDialogNavButton(const QString& title, int pageIdx)
{
    auto* button = new QPushButton(title, navRail_);
    button->setObjectName(QStringLiteral("vpv.nav.%1").arg(pageIdx));
    button->setAccessibleName(title);
    button->setProperty("nav", true);
    button->setProperty("pageIndex", pageIdx);
    button->setProperty("pageName", pageDir_.name(pageIdx));
    button->setCheckable(true);
    button->setFlat(true);
    button->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    QPointer<VpvConfigDialog> self(this);
    connect(button, &QPushButton::clicked, button, [self, pageIdx]()
    {
        if (self) self->selectPageIndex(pageIdx);
    });
    navGroup_->addButton(button, pageIdx);
    navLayout_->addWidget(button);
    return button;
}

Vpv::Host VpvConfigDialog::buildVpvHost()
{
    QPointer<VpvConfigDialog> self(this);
    Vpv::Host vpvHost;
    vpvHost.value = [self](const QString& section, const QString& key) -> QString
    {
        if (!self) return QString();
        if (key.compare(QStringLiteral("when"), Qt::CaseInsensitive) == 0)
            return self->readEffectiveRuleValue(section);
        const bool isDefaultRenderer =
            section.compare(self->defaultRendererSectionName(), Qt::CaseInsensitive) == 0;
        if (isDefaultRenderer)
            return self->readRendererValue(section, key, true);
        return self->readSidecarValue(section, key);
    };
    vpvHost.hasKey = [self](const QString& section, const QString& key) -> bool
    {
        if (!self) return false;
        const QString sentinel = QStringLiteral("\x01");
        if (key.compare(QStringLiteral("when"), Qt::CaseInsensitive) == 0)
            return !self->readEffectiveRuleValue(section).isEmpty();
        const bool isDefaultRenderer =
            section.compare(self->defaultRendererSectionName(), Qt::CaseInsensitive) == 0;
        if (isDefaultRenderer)
        {
            if (self->readSidecarValue(section, key, sentinel) != sentinel)
                return true;
            if (section.compare(QStringLiteral("vprenderer"), Qt::CaseInsensitive) != 0)
                return self->readSidecarValue(QStringLiteral("vprenderer"), key, sentinel) != sentinel;
            return false;
        }
        return self->readSidecarValue(section, key, sentinel) != sentinel;
    };
    vpvHost.setValue = [self](const QString& section, const QString& key, const QString& text)
    {
        if (!self || !self->vpvDoc_) return;
        if (text.isEmpty()) self->removeSidecarKnown(section, key);
        else self->writeSidecarKnown(section, key, text);
        self->markDirty();
        if (key == QStringLiteral("pipeline_original_pathway") && self->hostWin_)
            VpvConfigEditorAccess::RefreshPathway(*self->hostWin_);
    };
    vpvHost.profileSections = [self](const QString& root)
    {
        return self ? self->mergedProfileSections(root) : QStringList();
    };
    vpvHost.upstreamControlName = [](const QString& key)
    {
        return vpvControlName(QStringLiteral("vprenderer"), key);
    };
    vpvHost.upstreamRoot = this;
    vpvHost.subPages = [self](const QString& unitId)
    {
        std::vector<Vpv::SubPage> subs;
        if (!self) return subs;
        for (const auto& sub : self->pageDir_.subPagesOf(QStringLiteral("VP-V"), unitId))
            subs.push_back({ sub.name, sub.name, sub.description });
        return subs;
    };
    vpvHost.useProfileLive = [self](const QString& section)
    {
        if (self && self->hostWin_)
            VpvConfigEditorAccess::UseProfileLive(*self->hostWin_, QStringLiteral("vprenderer"), section);
    };
    vpvHost.liveTargetAvailable = [self]()
    {
        return self && self->hostWin_ && VpvConfigEditorAccess::LiveTargetAvailable(*self->hostWin_);
    };
    vpvHost.isProfileActive = [self](const QString& section)
    {
        return self && self->hostWin_ &&
            VpvConfigEditorAccess::IsProfileActive(*self->hostWin_, QStringLiteral("vprenderer"), section);
    };
    vpvHost.watchActiveProfile = [self](QObject* context, std::function<void()> onChange)
    {
        if (!self || !self->hostWin_ || !context || !onChange) return;
        QListWidget* hostList = VpvConfigEditorAccess::FindHostProfileList(
            *self->hostWin_, QStringLiteral("vprenderer"));
        if (!hostList || !hostList->model()) return;
        QObject::connect(hostList->model(), &QAbstractItemModel::dataChanged, context, [onChange]() { onChange(); });
        QObject::connect(hostList->model(), &QAbstractItemModel::modelReset, context, [onChange]() { onChange(); });
    };
    vpvHost.openPage = [self](const QString& pageName)
    {
        if (self) self->selectPage(pageName);
    };
    vpvHost.bothPathwayCards = [self]()
    {
        return self ? Vpv::BothPathwayCards(self->formApi_.kit) : std::vector<QWidget*>{};
    };
    vpvHost.unitCards = [self](const QString& unitId)
    {
        if (!self) return std::vector<Vpv::UnitCard>{};
        std::vector<Vpv::UnitCard> cards =
            Vpv::WithGeneralPageCards(self->formApi_.kit, unitId, self->pageDir_.takeUnitCards(unitId));
        if (unitId == QStringLiteral("output"))
            cards.push_back(self->buildShaderSettingsCard());
        return cards;
    };
    return vpvHost;
}

void VpvConfigDialog::rebuildPages()
{
    struct UpdatesGuard
    {
        QWidget* widget = nullptr;
        bool wasEnabled = true;
        explicit UpdatesGuard(QWidget* w) : widget(w), wasEnabled(w ? w->updatesEnabled() : false)
        {
            if (widget && wasEnabled)
                widget->setUpdatesEnabled(false);
        }
        ~UpdatesGuard()
        {
            if (widget && wasEnabled)
                widget->setUpdatesEnabled(true);
        }
    } pagesUpdatesGuard(pages_);

    // Fast shell rebind path: when structural state (target/remote, docRevision_, vpvDoc_ mutations,
    // [shader.standard.*] sections) is unchanged and static pages (Dynamic Drive, Calibration,
    // stagingRoot_, vpv.units) are already built, replace vpv.section with a brand-new shell +
    // ShellState and park the old shell in graveyard pending DeferredDelete, avoiding recreating ~2,000 widgets.
    const StructuralKey curStructural = captureStructuralKey();
    const ProfileRulesKey curProfiles = captureProfileRulesKey();
    const int existingVpvIdx = pageDir_.index(QStringLiteral("VP-V"));
    QWidget* existingVpvPage = (existingVpvIdx >= 0 && existingVpvIdx < pages_->count())
        ? pages_->widget(existingVpvIdx) : nullptr;
    QWidget* existingSection = existingVpvPage
        ? existingVpvPage->findChild<QWidget*>(QStringLiteral("vpv.section")) : nullptr;
    if (hasVpvConfigProviders() &&
        stagingRoot_ != nullptr &&
        stagedRendererList_ != nullptr &&
        builtStructuralKeyValid_ &&
        builtStructuralKey_ == curStructural &&
        existingSection != nullptr)
    {
        const bool profilesOrRulesChanged = !(builtProfileRulesKey_ == curProfiles);
        const QString prevStagedSection = stagedRendererList_->currentItem()
            ? stagedRendererList_->currentItem()->data(Qt::UserRole).toString()
            : QString();

        // Disconnect outgoing shell header controls from both stagedRendererList_ and Bill's host list
        // BEFORE rebinding host lists so dying header slots never fire or wedge rebuildPending.
        if (auto* oldProfile = existingSection->findChild<QComboBox*>(
                Vpv::ObjectName(QStringLiteral("profile")), Qt::FindDirectChildrenOnly))
        {
            oldProfile->blockSignals(true);
            stagedRendererList_->disconnect(oldProfile);
            if (QAbstractItemModel* stagedModel = stagedRendererList_->model())
                stagedModel->disconnect(oldProfile);
        }
        if (auto* oldLiveToggle = existingSection->findChild<QPushButton*>(
                Vpv::ObjectName(QStringLiteral("profile.live_toggle")), Qt::FindDirectChildrenOnly))
        {
            oldLiveToggle->blockSignals(true);
            if (hostWin_)
            {
                if (QListWidget* hostList = VpvConfigEditorAccess::FindHostProfileList(
                        *hostWin_, QStringLiteral("vprenderer")))
                {
                    hostList->disconnect(oldLiveToggle);
                    if (QAbstractItemModel* hostModel = hostList->model())
                        hostModel->disconnect(oldLiveToggle);
                }
            }
        }

        // Block BOTH stagedRendererList_ and its model while rebinding host lists so model resets/inserts
        // never trigger stale callbacks during shell handoff.
        {
            const QSignalBlocker listBlocker(stagedRendererList_.data());
            const QSignalBlocker modelBlocker(stagedRendererList_->model());
            for (const auto& hook : rebindHostListHooks_)
                if (hook) hook(profilesOrRulesChanged);
        }

        const QString curStagedSection = stagedRendererList_->currentItem()
            ? stagedRendererList_->currentItem()->data(Qt::UserRole).toString()
            : QString();
        const bool stagedSectionChanged =
            curStagedSection.compare(prevStagedSection, Qt::CaseInsensitive) != 0;
        const bool needsProfileRefresh = profilesOrRulesChanged || stagedSectionChanged;
        if (needsProfileRefresh)
        {
            if (profilesOrRulesChanged)
            {
                for (QListWidget* stagedList : stagingRoot_->findChildren<QListWidget*>())
                {
                    if (!stagedList || stagedList->count() <= 0) continue;
                    QListWidgetItem* item = stagedList->currentItem()
                        ? stagedList->currentItem()
                        : stagedList->item(0);
                    if (item)
                        emit stagedList->currentItemChanged(item, item);
                }
            }
            else if (stagedRendererList_->count() > 0)
            {
                QListWidgetItem* item = stagedRendererList_->currentItem()
                    ? stagedRendererList_->currentItem()
                    : stagedRendererList_->item(0);
                if (item)
                    emit stagedRendererList_->currentItemChanged(item, item);
            }
        }

        QWidget* sectionHost = existingSection->parentWidget();
        auto* sectionHostLayout = sectionHost ? qobject_cast<QVBoxLayout*>(sectionHost->layout()) : nullptr;
        const int sectionPos = sectionHostLayout ? sectionHostLayout->indexOf(existingSection) : -1;
        if (sectionHostLayout && sectionPos >= 0)
        {
            sectionHostLayout->removeWidget(existingSection);

            auto* newVpvRoot = new QWidget(sectionHost);
            sectionHostLayout->insertWidget(sectionPos, newVpvRoot);

            Vpv::Host vpvHost = buildVpvHost();
            if (Vpv::RebindSectionShell(existingSection, newVpvRoot, vpvHost, needsProfileRefresh))
            {
                existingSection->setUpdatesEnabled(false);
                existingSection->hide();
                auto* graveyard = new QWidget;
                graveyard->setUpdatesEnabled(false);
                existingSection->setParent(graveyard);
                graveyard->deleteLater();

                builtProfileRulesKey_ = curProfiles;
                selectPageIndex(existingVpvIdx);
                updateDirtyUi();
                return;
            }

            // Defensive fallback if RebindSectionShell declines: restore and perform full rebuild below.
            sectionHostLayout->removeWidget(newVpvRoot);
            delete newVpvRoot;
            sectionHostLayout->insertWidget(sectionPos, existingSection);
        }
    }

    // Park only the lightweight vpv.section shell under a single hidden off-tree graveyard widget
    // (never shown) so deferred-delete tests still observe the old Vpv::State pending DeferredDelete
    // while invisible to WidgetNameIndex::Rebuild(this). Delete heavy interior tabs (vpv.units),
    // stagingRoot_, nav buttons, and non-VP-V pages directly to avoid reparenting ~1,500 dying widgets.
    QWidget* graveyard = nullptr;
    auto stripPostedViewMetaCalls = [](QWidget* subtree)
    {
        if (!subtree) return;
        if (auto* selfView = qobject_cast<QAbstractItemView*>(subtree))
            QCoreApplication::removePostedEvents(selfView, QEvent::MetaCall);
        for (QAbstractItemView* view : subtree->findChildren<QAbstractItemView*>())
            QCoreApplication::removePostedEvents(view, QEvent::MetaCall);
    };
    auto destroySubtree = [&stripPostedViewMetaCalls](QWidget* subtree)
    {
        if (!subtree) return;
        subtree->setUpdatesEnabled(false);
        subtree->hide();
        subtree->blockSignals(true);
        stripPostedViewMetaCalls(subtree);
        delete subtree;
    };
    auto retirePage = [&graveyard, &stripPostedViewMetaCalls, &destroySubtree](QWidget* page)
    {
        if (!page) return;
        page->setUpdatesEnabled(false);
        page->hide();
        QWidget* oldSection = page->findChild<QWidget*>(QStringLiteral("vpv.section"));
        if (!oldSection)
        {
            destroySubtree(page);
            return;
        }
        if (QWidget* oldUnits = oldSection->findChild<QWidget*>(QStringLiteral("vpv.units"), Qt::FindDirectChildrenOnly))
            destroySubtree(oldUnits);
        if (!graveyard)
        {
            graveyard = new QWidget;
            graveyard->setUpdatesEnabled(false);
        }
        page->setParent(graveyard);
        stripPostedViewMetaCalls(page);
    };

    // Tear down old stacked pages FIRST (deleting non-VP-V pages and vpv.units directly, while parking
    // the lightweight vpv.section shell in graveyard pending DeferredDelete).
    while (pages_->count() > 0)
    {
        QWidget* old = pages_->widget(0);
        pages_->removeWidget(old);
        retirePage(old);
    }

    // Destroy old stagingRoot_ directly after blocking list/model signals so dying staging lists
    // never notify the parked vpv.section shell.
    stagedRendererList_ = nullptr;
    rebindHostListHooks_.clear();
    if (stagingRoot_)
    {
        QWidget* oldStaging = stagingRoot_;
        stagingRoot_ = nullptr;
        for (QListWidget* list : oldStaging->findChildren<QListWidget*>())
        {
            list->blockSignals(true);
            if (list->model())
                list->model()->blockSignals(true);
        }
        destroySubtree(oldStaging);
    }

    // Tear down old navigation buttons and layout items directly.
    for (QAbstractButton* btn : navGroup_->buttons())
    {
        navGroup_->removeButton(btn);
        navLayout_->removeWidget(btn);
        destroySubtree(btn);
    }
    while (QLayoutItem* item = navLayout_->takeAt(0))
    {
        if (QWidget* w = item->widget())
            destroySubtree(w);
        delete item;
    }
    if (graveyard)
        graveyard->deleteLater();

    pageDir_.reset();

    stagingRoot_ = new QWidget(this);
    stagingRoot_->setObjectName(QStringLiteral("vpv.stagingRoot"));
    stagingRoot_->hide();

    pageDir_.appendProviderPages(pages_, formApi_);

    if (hasVpvConfigProviders())
    {
        const int unitFieldWidth = fixedUnitFieldWidth();
        buildStagedRendererHost(stagingRoot_, unitFieldWidth);
        buildStagedQueueCard(stagingRoot_, unitFieldWidth);
        buildStagedScalingCards(stagingRoot_);
        buildStagedViewportCard(stagingRoot_);
        buildStagedMotionCard(stagingRoot_);
        buildProfileUseCards(stagingRoot_);
        buildStagedVpvShortcutsCard(stagingRoot_);

        Vpv::Host vpvHost = buildVpvHost();

        auto* vpvRoot = new QWidget;
        QWidget* vpvPage = createDialogPage(QStringLiteral("VP-V"),
            QStringLiteral("Everything VP-V adds, by unit: individual settings with GPU cost marks (+/++/+++), "
                "the running GPU budget, and the fallbacks engaged."), vpvRoot);
        pageDir_.append(pages_, QStringLiteral("VP-V"), vpvPage);
        Vpv::PopulateSection(vpvRoot, vpvHost);
        if (stagedRendererList_ && stagedRendererList_->count() > 0)
        {
            QListWidgetItem* item = stagedRendererList_->currentItem()
                ? stagedRendererList_->currentItem()
                : stagedRendererList_->item(0);
            if (item)
                emit stagedRendererList_->currentItemChanged(item, item);
        }
    }

    pageDir_.addNavigationLeaves([this](const QString& title, int idx)
    {
        return addDialogNavButton(title, idx);
    });
    navLayout_->addStretch(1);

    const int vpvIdx = pageDir_.index(QStringLiteral("VP-V"));
    if (vpvIdx >= 0) selectPageIndex(vpvIdx);
    else if (pages_->count() > 0) selectPageIndex(0);

    builtStructuralKey_ = captureStructuralKey();
    builtProfileRulesKey_ = captureProfileRulesKey();
    builtStructuralKeyValid_ = true;
    updateDirtyUi();
}

void VpvConfigDialog::selectPage(const QString& name)
{
    const int idx = pageDir_.index(name);
    if (idx >= 0)
        selectPageIndex(idx);
}

void VpvConfigDialog::selectPageIndex(int idx)
{
    if (!pages_ || idx < 0 || idx >= pages_->count()) return;
    pages_->setCurrentIndex(idx);
    if (QAbstractButton* btn = navGroup_->button(idx))
        btn->setChecked(true);
}

void VpvConfigDialog::commitFocusedControl()
{
    QWidget* fw = focusWidget();
    if (!fw) return;
    if (auto* spin = qobject_cast<QAbstractSpinBox*>(fw))
    {
        spin->interpretText();
        return;
    }
    if (auto* parentSpin = qobject_cast<QAbstractSpinBox*>(fw->parentWidget()))
    {
        parentSpin->interpretText();
        return;
    }
    if (auto* edit = qobject_cast<QLineEdit*>(fw))
    {
        emit edit->editingFinished();
    }
}

bool VpvConfigDialog::saveChanges(QString* statusOut)
{
    commitFocusedControl();
    if (isRemoteTarget())
    {
        const QString msg = QStringLiteral(
            "Editing vpv.cfg applies only to local targets; remote vpv.cfg saving is disabled.");
        setStatus(msg, true);
        if (statusOut) *statusOut = msg;
        return false;
    }
    if (!loaded_ || !vpvDoc_)
    {
        const QString err = QStringLiteral("No VP-V configuration is loaded.");
        setStatus(err, true);
        if (statusOut) *statusOut = err;
        return false;
    }
    if (!dirty_)
    {
        const QString msg = QStringLiteral("No pending changes");
        if (statusOut) *statusOut = msg;
        return true;
    }
    if (QWidget* w = firstInvalidInputWidget())
    {
        const QString fieldLabel = !w->accessibleName().isEmpty()
            ? w->accessibleName()
            : w->objectName();
        const QString err = QStringLiteral("Invalid value in %1; fix or clear it before saving.").arg(fieldLabel);
        setStatus(err, true);
        if (statusOut) *statusOut = err;
        return false;
    }
    const bool sidecarNeedsSave = hasPendingSidecarChange() || vpvDoc_->requiresMigrationBackup;
    const bool hostNeedsSave = hostDirectShowDirty_ && hostBridge_.saveHostDirectShow;
    if (hostNeedsSave && hostBridge_.validateHostDirectShow)
    {
        QString hostErr;
        if (!hostBridge_.validateHostDirectShow(stagedHostDirectShow_, &hostErr))
        {
            const QString errText = hostErr.isEmpty()
                ? QStringLiteral("VideoProcessor.cfg validation failed.") : hostErr;
            setStatus(errText, true);
            if (statusOut) *statusOut = errText;
            return false;
        }
    }
    bool needsOverwriteBackup = false;
    // F47: detect external file creation after load as well as edits to an existing file.
    if (sidecarNeedsSave && sidecarChangedOnDisk())
    {
        // The file changed after it was loaded (a hand edit, another tool): ask instead of silently overwriting it.
        // Overwriting keeps the other version as vpv.cfg.before-overwrite.<stamp>.bak.
        if (promptsEnabled())
        {
            QMessageBox prompt(this);
            prompt.setWindowTitle(QStringLiteral("vpv.cfg changed on disk"));
            prompt.setText(QStringLiteral("vpv.cfg changed outside Config after it was loaded."));
            prompt.setInformativeText(QStringLiteral("Reload it (your unsaved edits are discarded), overwrite it "
                "with your edits (the other version is kept as a backup), or cancel and keep editing."));
            prompt.setStandardButtons(QMessageBox::Reset | QMessageBox::Save | QMessageBox::Cancel);
            prompt.button(QMessageBox::Reset)->setText(QStringLiteral("Reload"));
            prompt.button(QMessageBox::Save)->setText(QStringLiteral("Overwrite"));
            prompt.setDefaultButton(QMessageBox::Cancel);
            const int answer = prompt.exec();
            if (answer == QMessageBox::Reset)
            {
                dirty_ = false;
                loadSidecarDocument();
                rebuildPages();
                const QString msg = QStringLiteral("vpv.cfg changed outside Config; reloaded it.");
                setStatus(msg, false);
                if (statusOut) *statusOut = msg;
                return false;
            }
            if (answer != QMessageBox::Save)
            {
                const QString msg = QStringLiteral("Save cancelled: vpv.cfg changed on disk; your edits were kept.");
                setStatus(msg, true);
                if (statusOut) *statusOut = msg;
                return false;
            }
        }
        needsOverwriteBackup = true;
    }
    // Shortcut conflicts block Apply (#55). The check runs on Bill's document (read only, for his fixed shortcuts) with
    // vpv.cfg's [shortcuts] laid over a copy; only issues that name a shortcut VP-V's file sets are reported.
    if (sidecarNeedsSave)
    {
        ConfigEditorCore::ConfigDocument merged;
        if (const ConfigEditorCore::ConfigDocument* hostDoc = hostBridge_.document ? hostBridge_.document() : nullptr)
            merged = *hostDoc;
        std::set<QString> ownFields;
        for (const auto& setting : sectionSettingsAllowingEquals(*vpvDoc_, "shortcuts"))
        {
            merged.SetKnown("shortcuts", setting.first.c_str(), setting.second);
            ownFields.insert(QStringLiteral("config.shortcuts.") + QString::fromStdString(ConfigFile::NormalizeName(setting.first)));
        }
        for (const ConfigEditorShortcuts::ShortcutIssue& issue : ConfigEditorShortcuts::ShortcutIssues(merged))
            if (ownFields.count(issue.field) || ownFields.count(issue.otherField))
            {
                setStatus(issue.message, true);
                if (statusOut) *statusOut = issue.message;
                return false;
            }
    }
    QString backupWarning;
    // F47: guard copy with QFile::exists(source) so an externally deleted vpv.cfg does not deadlock save.
    if (needsOverwriteBackup && QFile::exists(QString::fromStdWString(vpvDoc_->path)))
    {
        const QString source = QString::fromStdWString(vpvDoc_->path);
        const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
        QString backupPath = source + QStringLiteral(".before-overwrite.") + stamp + QStringLiteral(".bak");
        for (unsigned int suffix = 1u; QFile::exists(backupPath) && suffix != 0u; ++suffix)
        {
            backupPath = source + QStringLiteral(".before-overwrite.") + stamp +
                QStringLiteral("-") + QString::number(suffix) + QStringLiteral(".bak");
        }
        QFile sourceFile(source);
        if (!sourceFile.copy(backupPath))
        {
            const QString errStr = sourceFile.errorString();
            const QString abortMsg = QStringLiteral("Save aborted: pre-overwrite backup failed (") + errStr + QStringLiteral(").");
            qWarning("vpv.cfg pre-overwrite backup failed (%s -> %s): %s",
                source.toUtf8().constData(),
                backupPath.toUtf8().constData(),
                errStr.toUtf8().constData());
            setStatus(abortMsg, true);
            if (statusOut) *statusOut = abortMsg;
            return false;
        }
        unsigned long flushErr = 0;
        if (!TryFlushAtomicTempFileW(backupPath.toStdWString(), &flushErr))
        {
            backupWarning = QStringLiteral(" (backup flush warning: Win32 ") +
                QString::number(flushErr) + QStringLiteral(")");
        }
    }
    const bool existedBefore = vpvDoc_->existedAtLoad;
    bool deferredHostRename = false;
    bool sidecarSavedToDisk = false;
    if (sidecarNeedsSave)
    {
        ConfigPageHost::BeforeSave(formApi_);
        std::string error;
        if (!stagedHostRenames_.empty())
        {
            // F46: never commit staged host profile renames prematurely from the VP-V dialog.
            // Save unrelated VP-V edits using a copy with staged host renames undone; the rename
            // itself is written only when the main Config window saves.
            ConfigEditorCore::ConfigDocument saveDoc = *vpvDoc_;
            for (auto it = stagedHostRenames_.rbegin(); it != stagedHostRenames_.rend(); ++it)
                saveDoc.RenameSection(it->second, it->first);
            const std::string saveBytes = saveDoc.Serialize();
            if (saveDoc.existedAtLoad && saveBytes == saveDoc.loadedBytes && !saveDoc.requiresMigrationBackup)
            {
                deferredHostRename = true;
            }
            else
            {
                if (!Vpv::SidecarConfig::SaveDocument(saveDoc, error))
                {
                    const QString errText = QString::fromUtf8(error.c_str());
                    setStatus(errText, true);
                    if (statusOut) *statusOut = errText;
                    return false;
                }
                vpvDoc_->loadedBytes = saveDoc.loadedBytes;
                vpvDoc_->existedAtLoad = saveDoc.existedAtLoad;
                vpvDoc_->requiresMigrationBackup = false;
                savedSnapshot_ = captureLifecycleSnapshot(saveDoc);
                deferredHostRename = true;
                sidecarSavedToDisk = true;
            }
        }
        else
        {
            if (!Vpv::SidecarConfig::SaveDocument(*vpvDoc_, error))
            {
                const QString errText = QString::fromUtf8(error.c_str());
                setStatus(errText, true);
                if (statusOut) *statusOut = errText;
                return false;
            }
            savedSnapshot_ = captureLifecycleSnapshot(*vpvDoc_);
            sidecarSavedToDisk = true;
        }
    }
    if (hostNeedsSave)
    {
        QString hostErr;
        if (!hostBridge_.saveHostDirectShow(stagedHostDirectShow_, &hostErr))
        {
            const QString errText = hostErr.isEmpty()
                ? QStringLiteral("Could not save VideoProcessor.cfg.") : hostErr;
            setStatus(errText, true);
            if (statusOut) *statusOut = errText;
            return false;
        }
        savedHostDirectShowSnapshot_ = stagedHostDirectShow_;
        hostDirectShowDirty_ = false;
    }
    dirty_ = deferredHostRename || hostDirectShowDirty_;
    updateDirtyUi();
    QString okMsg;
    if (deferredHostRename && !sidecarSavedToDisk && !hostNeedsSave)
    {
        okMsg = QStringLiteral("Pending profile rename waits for Save/Apply in the main Config window.");
    }
    else if (sidecarNeedsSave && hostNeedsSave)
    {
        okMsg = (existedBefore
            ? QStringLiteral("Changes saved safely to vpv.cfg and VideoProcessor.cfg.")
            : QStringLiteral("Configuration created safely in vpv.cfg and saved to VideoProcessor.cfg.")) + backupWarning;
    }
    else if (hostNeedsSave)
    {
        okMsg = QStringLiteral("Changes saved safely to VideoProcessor.cfg.");
    }
    else
    {
        okMsg = (existedBefore
            ? QStringLiteral("Changes saved safely to vpv.cfg.")
            : QStringLiteral("Configuration created safely in vpv.cfg.")) + backupWarning;
    }
    if (deferredHostRename && (sidecarSavedToDisk || hostNeedsSave))
        okMsg += QStringLiteral(" (Pending profile rename waits for main Config Save/Apply.)");
    const QStringList gateWarnings = collectContentGateWarnings();
    if (!gateWarnings.isEmpty())
    {
        for (const QString& w : gateWarnings)
            qWarning("vpv.cfg content-gate warning: %s", w.toUtf8().constData());
        okMsg += QStringLiteral(" Warning: ") + gateWarnings.join(QStringLiteral(" | "));
    }
    setStatus(okMsg, !backupWarning.isEmpty() || !gateWarnings.isEmpty());
    if (statusOut) *statusOut = okMsg;
    if (sidecarSavedToDisk)
        ConfigPageHost::AfterApply(formApi_);
    if (hostWin_)
    {
        VpvConfigEditorAccess::RefreshPathway(*hostWin_);
        const bool testMode = hostBridge_.testMode && hostBridge_.testMode();
        if (!isRemoteTarget() && !testMode && hostBridge_.notifyVideoProcessor)
            hostBridge_.notifyVideoProcessor();
    }
    return true;
}

// #53/#54: the settings of a shader profile ([shader.standard.*]) across VideoProcessor.cfg and vpv.cfg,
// read from its shader file, and the list of VP's add-ons for it. Parameter overrides are written strictly to vpv.cfg.
Vpv::UnitCard VpvConfigDialog::buildShaderSettingsCard()
{
    auto* body = new QWidget;
    auto* layout = new QVBoxLayout(body);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(8);
    auto* profile = new QListWidget;
    profile->setObjectName(QStringLiteral("vpv.shader.items"));
    profile->setAccessibleName(QStringLiteral("Shader profiles"));
    profile->setMaximumHeight(120);
    auto* glsl = new QLineEdit;
    glsl->setObjectName(QStringLiteral("vpv.shader.glsl_file"));
    glsl->setAccessibleName(QStringLiteral("VP Renderer shader file"));
    glsl->setReadOnly(true);
    auto* none = vpvHelpLabel(QStringLiteral("No shader profile ([shader.standard.*]) is configured."));
    none->setObjectName(QStringLiteral("vpv.shader.none"));
    {
        std::set<std::string> seen;
        auto addFromDoc = [&](const ConfigEditorCore::ConfigDocument* doc)
        {
            if (!doc) return;
            for (const std::string& name : doc->SectionNamesWithPrefix("shader.standard"))
            {
                const std::string norm = ConfigFile::NormalizeName(name);
                if (!seen.insert(norm).second)
                    continue;
                auto* item = new QListWidgetItem(QString::fromStdString(name));
                item->setData(Qt::UserRole, QString::fromStdString(name));
                profile->addItem(item);
            }
        };
        addFromDoc(hostBridge_.document ? hostBridge_.document() : nullptr);
        addFromDoc(vpvDoc_.get());
    }
    if (profile->count() > 0)
        profile->setCurrentRow(0);
    layout->addWidget(none);
    none->setVisible(profile->count() == 0);
    layout->addWidget(profile);
    layout->addWidget(glsl);

    QPointer<VpvConfigDialog> self(this);
    auto readMergedShaderValue = [self](const QString& section, const QString& key) -> QString
    {
        if (!self || section.isEmpty())
            return QString();
        const QString sidecarVal = self->readSidecarValue(section, key);
        if (!sidecarVal.isEmpty())
            return sidecarVal;
        return self->hostBridge_.value ? self->hostBridge_.value(section, key) : QString();
    };
    ConfigEditorShaderSettings::StandardShaderSettingsArgs args;
    args.receiver = body;
    args.detailsLayout = layout;
    args.glsl = glsl;
    args.configPath = [self] { return self && self->hostBridge_.configPath ? self->hostBridge_.configPath() : QString(); };
    args.isRemote = [self] { return !self || self->isRemoteTarget(); };
    args.currentSection = [profile]
    {
        return profile->currentItem() ? profile->currentItem()->data(Qt::UserRole).toString() : QString();
    };
    args.isLoading = [] { return false; };
    args.getDocument = [self] { return self && self->loaded_ ? self->vpvDoc_.get() : nullptr; };
    args.getValue = readMergedShaderValue;
    args.markDirty = [self] { if (self) self->markDirty(); };
    args.refreshRawParameters = std::make_shared<std::function<void()>>([] {});
    args.makeHelpLabel = [](const QString& text) { return vpvHelpLabel(text); };
    const auto reloadSettings = ConfigEditorShaderSettings::AttachStandardShaderSettingsPanel(args);
    auto showProfile = [profile, glsl, readMergedShaderValue, reloadSettings]
    {
        const QString section = profile->currentItem() ? profile->currentItem()->data(Qt::UserRole).toString() : QString();
        {
            const QSignalBlocker block(glsl);
            glsl->setText(!section.isEmpty() ? readMergedShaderValue(section, QStringLiteral("glsl_file")) : QString());
        }
        if (reloadSettings && *reloadSettings)
            (*reloadSettings)();
    };
    QObject::connect(profile, &QListWidget::currentRowChanged, body, [showProfile](int) { showProfile(); });
    showProfile();

    Vpv::UnitCard card;
    card.unit = QStringLiteral("output");
    card.id = QStringLiteral("shader_settings");
    card.title = QStringLiteral("Shader settings (VP-V shaders)");
    card.help = QStringLiteral("The settings of a shader profile across VideoProcessor.cfg and vpv.cfg (overrides save to vpv.cfg), and VP's add-ons for it.");
    card.body = body;
    card.advanced = true;
    return card;
}

void VpvConfigDialog::discardEdits()
{
    stagedHostRenames_.clear();
    loadSidecarDocument();
    rebuildPages();
    if (!isRemoteTarget())
        setStatus(QStringLiteral("Discarded unsaved VP-V edits."), false);
    if (hostWin_)
        VpvConfigEditorAccess::RefreshPathway(*hostWin_);
}

bool VpvConfigDialog::stageHostRename(const std::string& oldSection, const std::string& newSection)
{
    if (!vpvDoc_ || !loaded_ || isRemoteTarget())
        return false;
    if (!vpvDoc_->RenameSection(oldSection, newSection))
        return false;
    appendHostRename(stagedHostRenames_, oldSection, newSection);
    ++vpvDocRevision_;
    dirty_ = true;
    rebuildPages();
    updateDirtyUi();
    return true;
}

void VpvConfigDialog::applyPendingHostRenames()
{
    if (!vpvDoc_ || !loaded_ || isRemoteTarget() || !hostWin_)
        return;
    const auto& registry = pendingHostRenamesRegistry();
    const auto found = registry.find(hostWin_.data());
    if (found == registry.end() || found->second.empty())
        return;
    if (stagedHostRenames_ == found->second)
        return;
    undoStagedHostRenames();
    bool anyApplied = false;
    for (const auto& pair : found->second)
    {
        if (vpvDoc_->RenameSection(pair.first, pair.second))
        {
            appendHostRename(stagedHostRenames_, pair.first, pair.second);
            anyApplied = true;
        }
    }
    if (anyApplied)
    {
        ++vpvDocRevision_;
        dirty_ = true;
        rebuildPages();
        updateDirtyUi();
    }
}

void VpvConfigDialog::undoStagedHostRenames()
{
    if (stagedHostRenames_.empty())
        return;
    if (!vpvDoc_ || !loaded_)
    {
        stagedHostRenames_.clear();
        return;
    }
    const PendingRenameList toUndo = stagedHostRenames_;
    stagedHostRenames_.clear();
    bool anyReverted = false;
    for (auto it = toUndo.rbegin(); it != toUndo.rend(); ++it)
    {
        if (vpvDoc_->RenameSection(it->second, it->first))
            anyReverted = true;
    }
    if (anyReverted)
    {
        ++vpvDocRevision_;
        dirty_ = hasPendingSidecarChange() || hostDirectShowDirty_;
        rebuildPages();
        updateDirtyUi();
    }
}

void VpvConfigDialog::syncAfterHostRenameCommit(const std::string& committedBytes, const PendingRenameList& applied)
{
    if (!vpvDoc_ || !loaded_)
        return;
    stagedHostRenames_.clear();
    vpvDoc_->loadedBytes = committedBytes;
    vpvDoc_->existedAtLoad = true;
    for (const auto& pair : applied)
    {
        const std::string normOld = ConfigFile::NormalizeName(pair.first);
        for (auto it = savedSnapshot_.begin(); it != savedSnapshot_.end(); ++it)
        {
            if (ConfigFile::NormalizeName(it->first) == normOld)
            {
                auto moved = std::move(it->second);
                savedSnapshot_.erase(it);
                savedSnapshot_[pair.second] = std::move(moved);
                break;
            }
        }
    }
    if (!hasPendingSidecarChange() && !hostDirectShowDirty_)
    {
        loadSidecarDocument();
        rebuildPages();
    }
    else
    {
        updateDirtyUi();
    }
}
} // namespace

namespace VpvEditorInternal
{
WindowState& GetOrCreateState(ConfigEditorWindow& win)
{
    auto& states = stateRegistry();
    const auto found = states.find(&win);
    if (found != states.end()) return *found->second;
    auto created = std::make_unique<WindowState>();
    WindowState& ref = *created;
    states.emplace(&win, std::move(created));
    const ConfigEditorWindow* key = &win;
    QObject::connect(&win, &QObject::destroyed, [key]() { EraseState(key); });
    return ref;
}

WindowState* FindState(const ConfigEditorWindow& win)
{
    auto& states = stateRegistry();
    const auto found = states.find(&win);
    return found != states.end() ? found->second.get() : nullptr;
}

void EraseState(const ConfigEditorWindow* win)
{
    stateRegistry().erase(win);
}
} // namespace VpvEditorInternal

void VpvConfigEditorAccess::BindFormApi(ConfigEditorWindow& win)
{
    auto& state = VpvEditorInternal::GetOrCreateState(win);
    const bool isRemote = win.remoteClient_ != nullptr || (win.document_ && win.document_->remoteSource);
    refreshSidecarCache(win.configPath_, isRemote, state);
    state.formApiBound = true;
    QPointer<ConfigEditorWindow> self(&win);
    auto readValue = [self](const QString& section, const QString& key, const QString& fallback) -> QString
    {
        return self
            ? readHostSidecarOrDocumentValue(*self, self->configurationLoaded_, self->document_.get(), section, key, fallback)
            : fallback;
    };
    Vpv::FunctionFormApi& formApi = state.formApi;
    formApi.valueFn = [readValue](const QString& section, const QString& key) { return readValue(section, key, QString()); };
    // Bill-window formApi is strictly read-only on VideoProcessor.cfg (VP-V writes only go through VpvConfigDialog -> vpv.cfg).
    formApi.setValueFn = [](const QString&, const QString&, const QString&) {};
    formApi.markDirtyFn = []() {};
    formApi.profileSectionsFn = [self](const QString& root) { return self ? self->profileSections(root) : QStringList(); };
    formApi.documentFn = [self]() -> ConfigEditorCore::ConfigDocument*
    {
        if (!self) return nullptr;
        VpvEditorInternal::WindowState* st = VpvEditorInternal::FindState(*self);
        if (st && st->vpvDialog)
            if (auto* dlg = dynamic_cast<VpvConfigDialog*>(st->vpvDialog.data()))
                return dlg->sidecarDocument();
        return nullptr;
    };
    formApi.kit.valueFn = readValue;
    formApi.kit.controlNameFn = [](const QString& s, const QString& k) { return vpvControlName(s, k); };
    formApi.kit.windowFn = [self]() { return static_cast<QWidget*>(self.data()); };
}

namespace
{
void snapshotActionEnabledState(const ConfigEditorCore::ConfigDocument* doc,
    std::map<std::string, VpvEditorInternal::ActionEnabledEntry>& out)
{
    out.clear();
    if (!doc)
        return;
    for (const std::string& sec : doc->SectionNamesWithPrefix("actions"))
    {
        VpvEditorInternal::ActionEnabledEntry entry;
        size_t lineIdx = 0, valStart = 0, valEnd = 0;
        entry.hasExplicitEnabled = doc->Find(sec, "enabled", lineIdx, valStart, valEnd);
        if (entry.hasExplicitEnabled)
            entry.rawValue = doc->Get(sec.c_str(), "enabled");
        out[sec] = entry;
    }
}

void restoreActionEnabledState(ConfigEditorCore::ConfigDocument* doc,
    const std::map<std::string, VpvEditorInternal::ActionEnabledEntry>& snap)
{
    if (!doc)
        return;
    for (const std::string& sec : doc->SectionNamesWithPrefix("actions"))
    {
        std::map<std::string, VpvEditorInternal::ActionEnabledEntry>::const_iterator it = snap.find(sec);
        if (it == snap.end())
        {
            const std::string norm = ConfigFile::NormalizeName(sec);
            for (std::map<std::string, VpvEditorInternal::ActionEnabledEntry>::const_iterator cit = snap.begin();
                cit != snap.end(); ++cit)
            {
                if (ConfigFile::NormalizeName(cit->first) == norm)
                {
                    it = cit;
                    break;
                }
            }
        }
        if (it == snap.end())
            continue;
        if (it->second.hasExplicitEnabled)
            doc->SetKnown(sec, "enabled", it->second.rawValue);
        else
            doc->RemoveKnown(sec, "enabled");
    }
}

bool documentHasLegacyOutputSections(const ConfigEditorCore::ConfigDocument* doc)
{
    return doc != nullptr &&
        (!doc->SectionNamesWithPrefix("legacy_output").empty() ||
         !doc->SectionNamesWithPrefix("vprenderer.output").empty());
}

void syncPreSaveBaseline(const ConfigEditorCore::ConfigDocument* doc,
    const QString& configPath,
    bool isRemote,
    VpvEditorInternal::WindowState& state)
{
    snapshotActionEnabledState(doc, state.actionEnabledSnapshot);
    state.preSaveRequiresMigrationBackup = doc != nullptr && doc->requiresMigrationBackup;
    state.preSaveHadLegacyOutput = documentHasLegacyOutputSections(doc);
    state.preExistingUnifiedBackups.clear();
    if (!isRemote && !configPath.isEmpty())
    {
        const QFileInfo info(configPath);
        const QDir dir = info.dir();
        if (dir.exists())
        {
            const QStringList existing = dir.entryList(
                QStringList{ info.fileName() + QStringLiteral(".before-unified-color-output.*.bak") },
                QDir::Files);
            for (const QString& f : existing)
                state.preExistingUnifiedBackups.insert(f);
        }
    }
}

void commitPendingHostRenames(const ConfigEditorWindow& win, const QString& configPath,
    const std::function<void(const QString&, bool)>& setHostStatus = std::function<void(const QString&, bool)>())
{
    auto& registry = pendingHostRenamesRegistry();
    const auto found = registry.find(&win);
    if (found == registry.end() || found->second.empty())
        return;
    PendingRenameList pending = found->second;
    const std::wstring hostPathW = configPath.toStdWString();
    if (hostPathW.empty() || !Vpv::SidecarConfig::SidecarExistsForW(hostPathW))
    {
        registry.erase(found);
        return;
    }
    auto surfaceError = [&](const QString& msg)
    {
        if (setHostStatus)
            setHostStatus(msg, true);
        if (auto* st = VpvEditorInternal::FindState(win))
            if (auto* vpv = dynamic_cast<VpvConfigDialog*>(st->vpvDialog.data()))
                vpv->showExternalStatus(msg, true);
    };
    const std::wstring vpvPathW = Vpv::SidecarConfig::ResolveVpvConfigPathW(hostPathW);
    std::string rawBytes;
    if (!Vpv::SidecarConfig::ReadConfigRawBytesW(vpvPathW, rawBytes))
    {
        qWarning("vpv.cfg: could not read sidecar to apply pending profile rename(s).");
        // S9 (F46): surface vpv.cfg rename failure visibly in the Config status line.
        surfaceError(QStringLiteral(
            "VideoProcessor.cfg saved, but vpv.cfg could not be read to apply the profile rename; "
            "the renamed profile kept its old section in vpv.cfg."));
        return;
    }
    ConfigEditorCore::ConfigDocument diskDoc;
    diskDoc.LoadBytes(vpvPathW, rawBytes);
    diskDoc.existedAtLoad = true;
    diskDoc.remoteSource = false;
    PendingRenameList applied;
    for (const auto& pair : pending)
    {
        if (diskDoc.RenameSection(pair.first, pair.second))
            applied.push_back(pair);
    }
    if (!applied.empty())
    {
        std::string saveErr;
        if (!Vpv::SidecarConfig::SaveDocument(diskDoc, saveErr))
        {
            qWarning("vpv.cfg: failed to save pending profile rename(s): %s", saveErr.c_str());
            // S9 (F46): surface vpv.cfg save failure visibly in the Config status line.
            const QString detail = saveErr.empty()
                ? QStringLiteral("unknown error")
                : QString::fromUtf8(saveErr.c_str());
            surfaceError(QStringLiteral(
                "VideoProcessor.cfg saved, but vpv.cfg failed to save the profile rename (%1); "
                "the renamed profile may be missing its VP-V settings.").arg(detail));
            return;
        }
        if (auto* st = VpvEditorInternal::FindState(win))
            if (auto* vpv = dynamic_cast<VpvConfigDialog*>(st->vpvDialog.data()))
                vpv->syncAfterHostRenameCommit(diskDoc.loadedBytes, applied);
    }
    registry.erase(&win);
}

void undoPendingHostRenames(ConfigEditorWindow& win)
{
    pendingHostRenamesRegistry().erase(&win);
    if (auto* st = VpvEditorInternal::FindState(win))
        if (auto* vpv = dynamic_cast<VpvConfigDialog*>(st->vpvDialog.data()))
            vpv->undoStagedHostRenames();
}

void afterHostSaveAttempt(ConfigEditorCore::ConfigDocument* doc,
    const QString& configPath,
    bool isRemote,
    bool stillDirty,
    VpvEditorInternal::WindowState& state,
    const ConfigEditorWindow* hostWin = nullptr,
    const std::function<void(const QString&, bool)>& setHostStatus = std::function<void(const QString&, bool)>())
{
    if (!doc)
        return;
    if (stillDirty)
    {
        restoreActionEnabledState(doc, state.actionEnabledSnapshot);
        return;
    }
    if (!isRemote &&
        state.preSaveRequiresMigrationBackup &&
        !doc->requiresMigrationBackup &&
        !state.preSaveHadLegacyOutput &&
        !configPath.isEmpty())
    {
        const QFileInfo info(configPath);
        const QDir dir = info.dir();
        if (dir.exists())
        {
            const QStringList current = dir.entryList(
                QStringList{ info.fileName() + QStringLiteral(".before-unified-color-output.*.bak") },
                QDir::Files);
            QString created;
            for (const QString& f : current)
            {
                if (state.preExistingUnifiedBackups.find(f) == state.preExistingUnifiedBackups.end())
                {
                    created = f;
                    break;
                }
            }
            if (!created.isEmpty())
            {
                const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
                QString target = info.absoluteFilePath() + QStringLiteral(".before-config-migration.") + stamp + QStringLiteral(".bak");
                int suffix = 2;
                while (QFile::exists(target))
                {
                    target = info.absoluteFilePath() + QStringLiteral(".before-config-migration.") +
                        stamp + QStringLiteral("-") + QString::number(suffix++) + QStringLiteral(".bak");
                }
                QFile::rename(dir.filePath(created), target);
            }
        }
    }
    if (hostWin != nullptr)
        hostSaveInProgressSet().erase(hostWin);
    if (!stillDirty && !isRemote && hostWin != nullptr)
        commitPendingHostRenames(*hostWin, configPath, setHostStatus);
    syncPreSaveBaseline(doc, configPath, isRemote, state);
}

class HostSaveHookFilter final : public QObject
{
public:
    HostSaveHookFilter(QObject* hostObj, std::function<void()> onShellUpdated)
        : QObject(hostObj), onShellUpdated_(std::move(onShellUpdated))
    {
        if (hostObj)
            hostObj->installEventFilter(this);
    }

    void setOnShellUpdated(std::function<void()> onShellUpdated)
    {
        onShellUpdated_ = std::move(onShellUpdated);
    }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        if (watched == parent() && event && onShellUpdated_ &&
            (event->type() == QEvent::ChildAdded ||
             event->type() == QEvent::Polish ||
             event->type() == QEvent::Show))
        {
            onShellUpdated_();
        }
        return QObject::eventFilter(watched, event);
    }

private:
    std::function<void()> onShellUpdated_;
};
} // namespace

void VpvConfigEditorAccess::MountVpvEntry(ConfigEditorWindow& win, QVBoxLayout* navLayout, QButtonGroup* navGroup)
{
    (void)navGroup; // Stage C invariant: never add VP-V buttons to Bill's navGroup or pages to win.pages_.
    if (!hasAnyConfigProviders())
        return;
    auto& state = VpvEditorInternal::GetOrCreateState(win);
    const bool isRemote = win.remoteClient_ != nullptr || (win.document_ && win.document_->remoteSource);
    const bool isRemoteOrNone = win.noTarget_ || isRemote;
    if (!isRemoteOrNone && !win.configPath_.isEmpty())
        Vpv::SidecarConfig::RegisterActiveHostConfigPathW(win.configPath_.toStdWString());
    if (!state.formApiBound)
        BindFormApi(win);
    else
        refreshSidecarCache(win.configPath_, isRemote, state);

    if (win.testMode_)
    {
        if (!state.testDiscoveryInitialized)
        {
            state.testFilteredRenderers = win.filteredRenderers_;
            state.testAllRenderers = win.allRenderers_;
            state.testDiscoveryInitialized = true;
        }
        else if (state.lastMountWasRemoteOrNoTarget && !isRemoteOrNone)
        {
            win.captureDevices_.clear();
            win.captureConnections_.clear();
            win.monitors_.clear();
            win.filteredRenderers_ = state.testFilteredRenderers;
            win.allRenderers_ = state.testAllRenderers;
        }
        else if (!isRemoteOrNone)
        {
            state.testFilteredRenderers = win.filteredRenderers_;
            state.testAllRenderers = win.allRenderers_;
        }
    }
    state.lastMountWasRemoteOrNoTarget = isRemoteOrNone;

    const std::string currentSerialized = win.document_ ? win.document_->Serialize() : std::string();
    const bool freshDocumentLoad = win.configurationLoaded_ && win.document_ &&
        (state.lastMigratedDoc != win.document_.get() ||
         state.lastLoadedBytes != win.document_->loadedBytes ||
         (state.lastPostMountBytes != win.document_->loadedBytes &&
          currentSerialized == win.document_->loadedBytes));
    if (freshDocumentLoad)
    {
        if (hostSaveInProgressSet().erase(&win) > 0)
        {
            if (!win.dirty_ && !isRemoteOrNone)
                commitPendingHostRenames(win, win.configPath_,
                    [&win](const QString& msg, bool err) { win.setStatus(msg, err); });
        }
        else
        {
            // F46: Bill Cancel, Discard, or target-switch reload drops any uncommitted host profile renames.
            undoPendingHostRenames(win);
        }
        ConfigEditorCore::ConfigDocument baselineDoc;
        baselineDoc.LoadBytes(win.document_->path, win.document_->loadedBytes);
        if (!baselineDoc.lines.empty() && baselineDoc.lines[0].size() >= 3 &&
            static_cast<unsigned char>(baselineDoc.lines[0][0]) == 0xEF &&
            static_cast<unsigned char>(baselineDoc.lines[0][1]) == 0xBB &&
            static_cast<unsigned char>(baselineDoc.lines[0][2]) == 0xBF)
        {
            baselineDoc.lines[0].erase(0, 3);
        }
        const QString origRenderer = QString::fromStdString(baselineDoc.Get("general", "renderer")).trimmed();
        const bool hadLegacyRenderer =
            origRenderer.compare(QStringLiteral("VideoProcessor Renderer (Alpha)"), Qt::CaseInsensitive) == 0 ||
            origRenderer.compare(QStringLiteral("VP Renderer (Beta)"), Qt::CaseInsensitive) == 0 ||
            origRenderer.compare(QStringLiteral("VP Renderer (Legacy)"), Qt::CaseInsensitive) == 0 ||
            origRenderer.compare(QStringLiteral("libplacebo"), Qt::CaseInsensitive) == 0;

        std::vector<std::string> origQueues;
        bool hadRootQueue = false;
        for (const std::string& sec : sectionNamesAllowingBom(baselineDoc))
        {
            const std::string norm = ConfigFile::NormalizeName(sec);
            if (norm == "queue")
            {
                hadRootQueue = true;
                origQueues.push_back(sec);
            }
            else if (norm.size() > 6 && norm.compare(0, 6, "queue.") == 0)
            {
                origQueues.push_back(sec);
            }
        }
        bool hadLegacyQueueKeys =
            !baselineDoc.Get("queue_recovery", "reset_after_render_restart_seconds").empty() ||
            !baselineDoc.Get("queue_recovery", "reset_queue_too_large_percent").empty() ||
            !baselineDoc.Get("directshow", "presentation_lead_frames").empty() ||
            !baselineDoc.Get("command_line", "queue_size").empty() ||
            !baselineDoc.Get("general", "queue_size").empty();
        for (const std::string& qSec : origQueues)
        {
            if (!baselineDoc.Get(qSec.c_str(), "steady_reserve_frames").empty())
                hadLegacyQueueKeys = true;
        }

        bool queueStructureChanged = false;
        if (hadRootQueue && origQueues.size() >= 2 &&
            ConfigFile::NormalizeName(origQueues.front()) != "queue")
        {
            size_t rootIdx = 0;
            for (size_t i = 0; i < origQueues.size(); ++i)
            {
                if (ConfigFile::NormalizeName(origQueues[i]) == "queue")
                {
                    rootIdx = i;
                    break;
                }
            }
            const QStringList curQueues = win.profileSections(QStringLiteral("queue"));
            if (rootIdx > 0 && static_cast<int>(rootIdx) < curQueues.size())
            {
                const std::string firstQueue = curQueues.front().toStdString();
                const std::string origFirstQueue = origQueues.front();
                const std::string renamedQueue = curQueues[static_cast<int>(rootIdx)].toStdString();
                struct FoldSpec
                {
                    const char* oldSec;
                    const char* oldKey;
                    const char* newKey;
                };
                static const FoldSpec kBillFolds[] = {
                    { "queue_recovery", "reset_after_render_restart_seconds", "reset_after_render_restart_seconds" },
                    { "queue_recovery", "reset_queue_too_large_percent", "reset_queue_too_large_percent" },
                    { "directshow", "presentation_lead_frames", "lead_frames" },
                    { "command_line", "queue_size", "queue_size" },
                };
                for (const FoldSpec& f : kBillFolds)
                {
                    const std::string legacyVal = baselineDoc.Get(f.oldSec, f.oldKey);
                    if (legacyVal.empty())
                        continue;
                    if (baselineDoc.Get(origFirstQueue.c_str(), f.newKey).empty())
                        win.document_->RemoveKnown(firstQueue, f.newKey);
                    if (baselineDoc.Get("queue", f.newKey).empty() &&
                        win.document_->Get(renamedQueue.c_str(), f.newKey).empty())
                    {
                        win.document_->SetKnown(renamedQueue, f.newKey, legacyVal);
                    }
                }
                if (win.document_->MoveSectionBefore(renamedQueue, firstQueue))
                    queueStructureChanged = true;
            }
        }

        const bool hadGeneralQueueSize = !win.value(QStringLiteral("general"), QStringLiteral("queue_size")).isEmpty();
        VpvConfigEditorAccess::MigrateLegacyQueueOwnership(win);
        if (hadGeneralQueueSize && win.value(QStringLiteral("general"), QStringLiteral("queue_size")).isEmpty())
            queueStructureChanged = true;

        // B10: preserve explicit dithering=auto across Bill's QualityProfileMigration on the VP-V pathway
        // using HideDitherAutoFromPlan / RestoreDitherAuto (Original pathway keeps Bill's rewrite).
        bool b10RestoredAny = false;
        if (win.document_ && !VpvConfigEditorAccess::OriginalPathwayOn(win))
        {
            bool baselineHasDitherAuto = false;
            QualityProfileMigration::Sections sections;
            std::vector<std::string> order;
            for (const std::string& sec : sectionNamesAllowingBom(baselineDoc))
            {
                const std::string norm = ConfigFile::NormalizeName(sec);
                order.push_back(norm);
                auto& values = sections[norm];
                for (const auto& setting : sectionSettingsAllowingEquals(baselineDoc, sec))
                {
                    const std::string normKey = ConfigFile::NormalizeName(setting.first);
                    values[normKey] = setting.second;
                    if (normKey == "dithering" &&
                        QString::fromStdString(setting.second).trimmed().compare(QStringLiteral("auto"), Qt::CaseInsensitive) == 0)
                    {
                        baselineHasDitherAuto = true;
                    }
                }
            }
            if (baselineHasDitherAuto)
            {
                Vpv::HideDitherAutoFromPlan(sections, /*original=*/false);
                const auto plan = QualityProfileMigration::Build(sections, order);
                std::map<std::string, std::string> liveSectionNames;
                for (const std::string& sec : sectionNamesAllowingBom(*win.document_))
                    liveSectionNames[ConfigFile::NormalizeName(sec)] = sec;
                // Restore moved entries emitted by QualityProfileMigration::Build.
                for (const auto& item : plan.sets)
                {
                    if (std::get<1>(item) == "dithering" && std::get<2>(item) == Vpv::DitherAutoMarker())
                    {
                        const auto found = liveSectionNames.find(ConfigFile::NormalizeName(std::get<0>(item)));
                        if (found != liveSectionNames.end())
                        {
                            win.document_->SetKnown(found->second, "dithering", Vpv::RestoreDitherAuto(std::get<2>(item)));
                            b10RestoredAny = true;
                        }
                    }
                }
                // Also restore direct [vprenderer.scaling.*] / [vprenderer.*] sections where Bill's
                // BuildPresetDefaults rewrote dithering=auto to blue_noise without emitting a move in plan.sets.
                for (const auto& entry : sections)
                {
                    const auto dit = entry.second.find("dithering");
                    if (dit == entry.second.end() || dit->second != Vpv::DitherAutoMarker())
                        continue;
                    const auto found = liveSectionNames.find(entry.first);
                    if (found != liveSectionNames.end())
                    {
                        win.document_->SetKnown(found->second, "dithering", Vpv::RestoreDitherAuto(dit->second));
                        b10RestoredAny = true;
                    }
                }
                if (b10RestoredAny)
                {
                    for (const ConfigEditorWindow::ProfileListBinding& binding : win.activeProfileLists_)
                    {
                        if (!binding.list) continue;
                        if (binding.sectionPrefix == QStringLiteral("vprenderer.scaling"))
                        {
                            QListWidgetItem* current = binding.list->currentItem();
                            binding.list->currentItemChanged(current, current);
                        }
                    }
                }
            }
        }

        // B10: offer MigrateRefreshKeys during Config load behind a default-No confirmation prompt
        // (requiresMigrationBackup is set inside MigrateRefreshKeys when accepted).
        if (win.document_)
        {
            bool hasLegacyRefreshKeys = false;
            for (const std::string& sec : win.document_->SectionNames())
            {
                if (!RefreshKey::IsKeyedSection(ConfigFile::NormalizeName(sec)))
                    continue;
                std::vector<std::string> keys;
                for (const auto& setting : win.document_->SectionSettings(sec))
                    keys.push_back(ConfigFile::NormalizeName(setting.first));
                if (!RefreshKey::PlanSection(keys).empty())
                {
                    hasLegacyRefreshKeys = true;
                    break;
                }
            }
            if (hasLegacyRefreshKeys && !VpvConfigEditorAccess::OriginalPathwayOn(win))
            {
                bool approved = false;
                if (auto& hook = refreshKeyMigrationPromptHook())
                {
                    approved = hook(win);
                }
                else if (!win.testMode_)
                {
                    const QMessageBox::StandardButton answer = QMessageBox::question(
                        &win,
                        QStringLiteral("Legacy refresh-rate keys"),
                        QStringLiteral("This configuration uses legacy refresh-rate key names.\n\n"
                            "Migrate them to the current key names now? (A backup will be saved before writing.)"),
                        QMessageBox::Yes | QMessageBox::No,
                        QMessageBox::No);
                    approved = (answer == QMessageBox::Yes);
                }
                if (approved)
                    VpvConfigEditorAccess::MigrateRefreshKeys(win);
            }
        }

        if (hadLegacyRenderer || hadRootQueue || hadLegacyQueueKeys)
        {
            win.dirty_ = true;
            win.hasPendingMigrations_ = true;
            if (win.document_->existedAtLoad)
                win.document_->requiresMigrationBackup = true;
        }
        else if (b10RestoredAny && win.document_ && !queueStructureChanged)
        {
            // B10 restored dithering=auto back to its loaded value after Bill's migration rewrote it.
            // If no other load migration actually changed the document, clear Bill's stale dirty state
            // so reopening (e.g., remote Apply) does not open dirty on an unchanged file.
            if (captureLifecycleSnapshot(*win.document_) == captureLifecycleSnapshot(baselineDoc))
            {
                win.dirty_ = false;
                win.hasPendingMigrations_ = false;
                win.document_->requiresMigrationBackup = false;
                win.updateEffectSummary();
                if (win.applyButton_)
                    win.applyButton_->setEnabled(false);
            }
        }
        if (queueStructureChanged && state.queueListController)
        {
            if (ProfileListController* plc = dynamic_cast<ProfileListController*>(state.queueListController.data()))
                plc->refresh();
        }

        state.lastMigratedDoc = win.document_.get();
        state.lastLoadedBytes = win.document_->loadedBytes;
        state.lastPostMountBytes = win.document_->Serialize();
    }

    Vpv::QueueGreyDetail::SyncBillQueuePolicy(&win);
    syncPreSaveBaseline(win.document_.get(), win.configPath_, isRemote, state);

    QPointer<ConfigEditorWindow> self(&win);
    auto wireActionControls = [self]()
    {
        if (!self) return;
        VpvEditorInternal::WindowState* st = VpvEditorInternal::FindState(*self);
        if (!st) return;
        auto refreshSnap = [self]()
        {
            if (!self) return;
            if (VpvEditorInternal::WindowState* s = VpvEditorInternal::FindState(*self))
                snapshotActionEnabledState(self->document_.get(), s->actionEnabledSnapshot);
        };
        if (QPushButton* addBtn = Vpv::QueueGreyDetail::FindSameWindowWidget<QPushButton>(
            self.data(), QStringLiteral("config.actions.add")))
        {
            if (!addBtn->property("vpvActionSnapWired").toBool())
            {
                addBtn->setProperty("vpvActionSnapWired", true);
                QObject::connect(addBtn, &QPushButton::clicked, addBtn, refreshSnap);
            }
        }
        if (QCheckBox* enBox = Vpv::QueueGreyDetail::FindSameWindowWidget<QCheckBox>(
            self.data(), QStringLiteral("config.actions.enabled")))
        {
            if (!enBox->property("vpvActionSnapWired").toBool())
            {
                enBox->setProperty("vpvActionSnapWired", true);
                QObject::connect(enBox, &QCheckBox::toggled, enBox, [refreshSnap](bool) { refreshSnap(); });
            }
        }
        if (QLineEdit* nameEdit = Vpv::QueueGreyDetail::FindSameWindowWidget<QLineEdit>(
            self.data(), QStringLiteral("config.actions.name")))
        {
            if (!nameEdit->property("vpvActionSnapWired").toBool())
            {
                nameEdit->setProperty("vpvActionSnapWired", true);
                QObject::connect(nameEdit, &QLineEdit::editingFinished, nameEdit, refreshSnap);
            }
        }
        if (QListWidget* itemsList = Vpv::QueueGreyDetail::FindSameWindowWidget<QListWidget>(
            self.data(), QStringLiteral("config.actions.items")))
        {
            if (!itemsList->property("vpvActionSnapWired").toBool() && itemsList->model())
            {
                itemsList->setProperty("vpvActionSnapWired", true);
                QObject::connect(itemsList->model(), &QAbstractItemModel::rowsInserted, itemsList,
                    [refreshSnap](const QModelIndex&, int, int) { refreshSnap(); });
                QObject::connect(itemsList->model(), &QAbstractItemModel::rowsRemoved, itemsList,
                    [refreshSnap](const QModelIndex&, int, int) { refreshSnap(); });
            }
        }
    };
    auto wireFooterButtons = [self]()
    {
        if (!self) return;
        VpvEditorInternal::WindowState* st = VpvEditorInternal::FindState(*self);
        if (!st) return;
        const bool remoteNow = self->remoteClient_ != nullptr ||
            (self->document_ && self->document_->remoteSource);
        auto onAfterSave = [self]()
        {
            if (!self) return;
            VpvEditorInternal::WindowState* s = VpvEditorInternal::FindState(*self);
            if (!s) return;
            const bool rem = self->remoteClient_ != nullptr ||
                (self->document_ && self->document_->remoteSource);
            afterHostSaveAttempt(self->document_.get(), self->configPath_, rem, self->dirty_, *s, self.data(),
                [self](const QString& msg, bool err) { if (self) self->setStatus(msg, err); });
        };
        if (self->applyButton_ && st->wiredApplyButton != self->applyButton_)
        {
            st->wiredApplyButton = self->applyButton_;
            syncPreSaveBaseline(self->document_.get(), self->configPath_, remoteNow, *st);
            QObject::connect(self->applyButton_, &QPushButton::clicked, self->applyButton_, onAfterSave);
        }
        if (self->saveButton_ && st->wiredSaveButton != self->saveButton_)
        {
            st->wiredSaveButton = self->saveButton_;
            syncPreSaveBaseline(self->document_.get(), self->configPath_, remoteNow, *st);
            QObject::connect(self->saveButton_, &QPushButton::clicked, self->saveButton_, onAfterSave);
        }
        // F46: wire Bill's footer Cancel button so pending host renames are cleared immediately on Cancel.
        QWidget* footerParent = self->saveButton_
            ? self->saveButton_->parentWidget()
            : (self->applyButton_ ? self->applyButton_->parentWidget() : nullptr);
        if (footerParent)
        {
            for (QPushButton* btn : footerParent->findChildren<QPushButton*>(QString(), Qt::FindDirectChildrenOnly))
            {
                if (!btn || btn == self->saveButton_ || btn == self->applyButton_)
                    continue;
                const bool isCancelButton =
                    btn->objectName() == QStringLiteral("cancelConfiguration") ||
                    btn->text().remove(QLatin1Char('&')).compare(QStringLiteral("Cancel"), Qt::CaseInsensitive) == 0;
                if (isCancelButton && !btn->property("vpvCancelRenameWired").toBool())
                {
                    btn->setProperty("vpvCancelRenameWired", true);
                    QObject::connect(btn, &QPushButton::clicked, btn, [self]()
                    {
                        if (self)
                            undoPendingHostRenames(*self);
                    });
                }
            }
        }
        Vpv::QueueGreyDetail::SyncBillQueuePolicy(self.data());
    };
    auto wireLiveToggles = [self]()
    {
        if (!self) return;
        // Rule 32: Bill's host Config window (self->activeProfileLists_) must NEVER gain any
        // VP-V live toggle button (e.g. config.shader.standard.live_toggle). VP-V's own detached
        // dialog owns vpv.profile.live_toggle directly in VpvSection.cpp.
        VpvConfigEditorAccess::RefreshLiveToggles(*self);
    };
    auto wireShellControls = [wireActionControls, wireFooterButtons, wireLiveToggles]()
    {
        wireActionControls();
        wireFooterButtons();
        wireLiveToggles();
    };
    if (!state.hostEventFilter)
        state.hostEventFilter = new HostSaveHookFilter(&win, wireShellControls);
    else
        static_cast<HostSaveHookFilter*>(state.hostEventFilter.data())->setOnShellUpdated(wireShellControls);
    wireShellControls();

    if (!navLayout)
        return;
    auto* launch = new QPushButton(QStringLiteral("VP-V Settings..."));
    launch->setObjectName(QStringLiteral("config.openVpvSettings"));
    launch->setAccessibleName(QStringLiteral("VP-V Settings"));
    launch->setAccessibleDescription(QStringLiteral("Open the detached VP-V settings dialog (backed by vpv.cfg)."));
    launch->setFlat(true);
    launch->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    QObject::connect(launch, &QPushButton::clicked, &win, [self]()
    {
        if (!self) return;
        if (QDialog* dlg = VpvConfigEditorAccess::OpenVpvDialog(*self))
        {
            dlg->show();
            dlg->raise();
            dlg->activateWindow();
        }
    });
    navLayout->addWidget(launch);
    if (auto* vpv = dynamic_cast<VpvConfigDialog*>(state.vpvDialog.data()))
    {
        const std::wstring expectedPath = isRemoteOrNone
            ? std::wstring()
            : Vpv::SidecarConfig::ResolveVpvConfigPathW(win.configPath_.toStdWString());
        if (isRemoteOrNone ? vpv->isLoaded() : (!vpv->isLoaded() || vpv->loadedSidecarPath() != expectedPath))
            vpv->discardEdits();
        else
            vpv->rebuildPages();
    }
}

void VpvConfigEditorAccess::OnBillField(ConfigEditorWindow& win, const QString& sectionPrefix,
    const QString& key, QWidget* widget)
{
    if (!hasAnyConfigProviders() || !widget)
        return;
    auto& state = VpvEditorInternal::GetOrCreateState(win);
    if (!state.formApiBound)
        BindFormApi(win);
    if (sectionPrefix == QStringLiteral("queue") && win.pages_ && win.pages_->count() == 1)
    {
        const QObjectList& kids = win.children();
        for (int i = kids.size() - 1; i >= 0; --i)
        {
            if (ProfileListController* plc = dynamic_cast<ProfileListController*>(kids[i]))
            {
                state.queueListController = plc;
                break;
            }
        }
    }
    ConfigPageHost::OnBillField(sectionPrefix, key, widget, state.formApi);
    // 2A.10 / CT-02: Bill's profile-list reload rewrites field.widget->setToolTip() right before
    // calling OnBillField. Preserve any active F106/CT-02 pointer tooltip on Bill's Scaling combos.
    if (sectionPrefix == QStringLiteral("vprenderer.scaling") &&
        (key == QStringLiteral("chroma_upscaler") || key == QStringLiteral("dithering")) &&
        widget->property("vpvF106Grey").toBool())
    {
        const QString note = widget->property("vpvF106Note").toString();
        if (!note.isEmpty() && !widget->toolTip().contains(note))
        {
            const QString base = widget->toolTip();
            widget->setToolTip(base.isEmpty() ? note : base + QStringLiteral("\n\n") + note);
        }
    }
}

QDialog* VpvConfigEditorAccess::OpenVpvDialog(ConfigEditorWindow& win)
{
    if (!hasAnyConfigProviders())
        return nullptr;
    auto& state = VpvEditorInternal::GetOrCreateState(win);
    if (!state.formApiBound)
        BindFormApi(win);
    if (!state.vpvDialog)
    {
        QPointer<ConfigEditorWindow> host(&win);
        HostBridge bridge;
        bridge.configPath = [host]() { return host ? host->configPath_ : QString(); };
        bridge.noTarget = [host]() { return host ? host->noTarget_ : false; };
        bridge.configurationLoaded = [host]() { return host ? host->configurationLoaded_ : false; };
        bridge.isRemote = [host]()
        {
            return host != nullptr &&
                (host->remoteClient_ != nullptr || (host->document_ && host->document_->remoteSource));
        };
        bridge.testMode = [host]() { return host ? host->testMode_ : false; };
        bridge.remoteTarget = [host]()
        {
            return host ? ConfigPageHost::EditorKit::RemoteTarget{ host->remoteClient_ != nullptr,
                host->remoteHost_, host->remotePort_ } : ConfigPageHost::EditorKit::RemoteTarget{};
        };
        bridge.document = [host]() -> const ConfigEditorCore::ConfigDocument*
        {
            return host ? host->document_.get() : nullptr;
        };
        bridge.value = [host](const QString& section, const QString& key)
        {
            return host ? host->value(section, key) : QString();
        };
        auto buildSurgicalDirectShowDoc = [host](const HostDirectShowSnapshot& staged,
            ConfigEditorCore::ConfigDocument& diskDoc, QString* errOut) -> bool
        {
            if (!host) return false;
            const std::wstring hostPathW = host->configPath_.toStdWString();
            if (hostPathW.empty())
            {
                if (errOut) *errOut = QStringLiteral("No VideoProcessor.cfg path is configured.");
                return false;
            }
            if (QFile::exists(QString::fromStdWString(hostPathW)))
            {
                QFile qf(QString::fromStdWString(hostPathW));
                if (!qf.open(QIODevice::ReadOnly))
                {
                    if (errOut) *errOut = QStringLiteral("Cannot open ") +
                        QString::fromStdWString(hostPathW) + QStringLiteral(": ") + qf.errorString();
                    return false;
                }
                const QByteArray raw = qf.readAll();
                if (qf.error() != QFileDevice::NoError)
                {
                    if (errOut) *errOut = QStringLiteral("Cannot read ") +
                        QString::fromStdWString(hostPathW) + QStringLiteral(": ") + qf.errorString();
                    return false;
                }
                diskDoc.LoadBytes(hostPathW, std::string(raw.constData(), static_cast<size_t>(raw.size())));
                diskDoc.remoteSource = false;
                if (!diskDoc.lines.empty() && diskDoc.lines[0].size() >= 3 &&
                    static_cast<unsigned char>(diskDoc.lines[0][0]) == 0xEF &&
                    static_cast<unsigned char>(diskDoc.lines[0][1]) == 0xBB &&
                    static_cast<unsigned char>(diskDoc.lines[0][2]) == 0xBF)
                {
                    diskDoc.lines[0].erase(0, 3);
                }
            }
            else
            {
                diskDoc.path = hostPathW;
                diskDoc.existedAtLoad = false;
            }
            const HostDirectShowSnapshot diskBaseline = captureHostDirectShow(&diskDoc);
            applyHostDirectShow(diskDoc, staged, diskBaseline);
            return true;
        };
        bridge.validateHostDirectShow = [buildSurgicalDirectShowDoc](
            const HostDirectShowSnapshot& staged, QString* errOut) -> bool
        {
            ConfigEditorCore::ConfigDocument diskDoc;
            if (!buildSurgicalDirectShowDoc(staged, diskDoc, errOut))
                return false;
            std::wstring valErr;
            if (ConfigEditorCore::ValidateCandidate(diskDoc, valErr))
                return true;
            if (errOut) *errOut = QString::fromStdWString(valErr);
            return false;
        };
        bridge.saveHostDirectShow = [host, buildSurgicalDirectShowDoc](
            const HostDirectShowSnapshot& staged, QString* errOut) -> bool
        {
            if (!host) return false;
            ConfigEditorCore::ConfigDocument diskDoc;
            if (!buildSurgicalDirectShowDoc(staged, diskDoc, errOut))
                return false;
            std::wstring valErr;
            if (!ConfigEditorCore::ValidateCandidate(diskDoc, valErr))
            {
                if (errOut) *errOut = QString::fromStdWString(valErr);
                return false;
            }
            ConfigEditorCore::SaveResult saveResult;
            std::wstring saveErr;
            if (!ConfigEditorCore::SaveSafely(diskDoc, saveResult, saveErr, true))
            {
                if (errOut) *errOut = QString::fromStdWString(saveErr);
                return false;
            }
            // Surgically sync ONLY the 5 DirectShow keys and on-disk baseline into hostWin_
            // without touching unrelated unsaved edits or hostWin_->dirty_.
            if (host->document_)
            {
                const HostDirectShowSnapshot hostBaseline = captureHostDirectShow(host->document_.get());
                applyHostDirectShow(*host->document_, staged, hostBaseline);
                host->document_->loadedBytes = diskDoc.loadedBytes;
                host->document_->existedAtLoad = true;
            }
            static const char* const kDsSections[] = { "directshow.conversion", "directshow.ppm" };
            for (const char* secName : kDsSections)
            {
                for (auto it = host->savedSnapshot_.begin(); it != host->savedSnapshot_.end(); )
                {
                    if (ConfigFile::NormalizeName(it->first) == secName)
                        it = host->savedSnapshot_.erase(it);
                    else
                        ++it;
                }
                for (const std::string& diskSec : diskDoc.SectionNames())
                {
                    if (ConfigFile::NormalizeName(diskSec) != secName)
                        continue;
                    auto& dst = host->savedSnapshot_[diskSec];
                    for (const auto& kv : diskDoc.SectionSettings(diskSec))
                        dst[kv.first] = kv.second;
                }
            }
            return true;
        };
        bridge.profileSections = [host](const QString& root)
        {
            return host ? host->profileSections(root) : QStringList();
        };
        bridge.createCard = [host](const QString& title, const QString& help, QWidget* content)
        {
            return host ? host->createCard(title, help, content) : content;
        };
        bridge.createPage = [host](const QString& title, const QString& help, QWidget* body)
        {
            return host ? host->createPage(title, help, body) : body;
        };
        bridge.pagesRoot = [host]() -> QWidget*
        {
            return (host && host->pages_) ? static_cast<QWidget*>(host->pages_) : static_cast<QWidget*>(host.data());
        };
        bridge.notifyVideoProcessor = [host]()
        {
            if (host) host->notifyVideoProcessor();
        };
        state.vpvDialog = new VpvConfigDialog(win, std::move(bridge));
        if (auto* vpv = dynamic_cast<VpvConfigDialog*>(state.vpvDialog.data()))
            vpv->applyPendingHostRenames();
    }
    else if (auto* vpv = dynamic_cast<VpvConfigDialog*>(state.vpvDialog.data()))
    {
        const bool isRemote = win.remoteClient_ != nullptr || (win.document_ && win.document_->remoteSource);
        const std::wstring expectedPath = isRemote
            ? std::wstring()
            : Vpv::SidecarConfig::ResolveVpvConfigPathW(win.configPath_.toStdWString());
        if (isRemote ? vpv->isLoaded() : (!vpv->isLoaded() || vpv->loadedSidecarPath() != expectedPath))
            vpv->discardEdits();
        else
            vpv->reloadIfChangedOnDisk();
        vpv->applyPendingHostRenames();
    }
    return state.vpvDialog;
}

QDialog* VpvConfigEditorAccess::FindVpvDialog(const ConfigEditorWindow& win)
{
    const auto* state = VpvEditorInternal::FindState(win);
    return state ? state->vpvDialog.data() : nullptr;
}

bool VpvConfigEditorAccess::SaveVpvDialog(QDialog& dialog, QString* statusOut)
{
    if (auto* vpv = dynamic_cast<VpvConfigDialog*>(&dialog))
        return vpv->saveChanges(statusOut);
    if (statusOut) *statusOut = QStringLiteral("Not a VP-V Config dialog.");
    return false;
}

void VpvConfigEditorAccess::RebuildVpvDialog(QDialog& dialog)
{
    if (auto* vpv = dynamic_cast<VpvConfigDialog*>(&dialog))
        vpv->rebuildPages();
}

int VpvConfigEditorAccess::DialogPageIndex(const QDialog& dialog, const QString& name)
{
    if (const auto* vpv = dynamic_cast<const VpvConfigDialog*>(&dialog))
        return vpv->pageIndex(name);
    return -1;
}

void VpvConfigEditorAccess::SelectDialogPage(QDialog& dialog, const QString& name)
{
    if (auto* vpv = dynamic_cast<VpvConfigDialog*>(&dialog))
        vpv->selectPage(name);
}

void VpvConfigEditorAccess::OnEditorClosing(ConfigEditorWindow& win)
{
    if (!win.configPath_.isEmpty())
        Vpv::SidecarConfig::UnregisterActiveHostConfigPathW(win.configPath_.toStdWString());
    pendingHostRenamesRegistry().erase(&win);
    hostSaveInProgressSet().erase(&win);
    if (auto* state = VpvEditorInternal::FindState(win))
    {
        if (state->vpvDialog)
        {
            QDialog* dlg = state->vpvDialog.data();
            state->vpvDialog = nullptr;
            delete dlg;
        }
        if (state->remoteApplyThread)
        {
            QThread* worker = state->remoteApplyThread;
            worker->setParent(nullptr);
            state->remoteApplyThread = nullptr;
        }
        VpvEditorInternal::EraseState(&win);
    }
}

bool VpvConfigEditorAccess::OriginalPathwayOn(const ConfigEditorWindow& win)
{
    return Vpv::ConfigOriginalPathwayOn([&win](const QString& s, const QString& k)
    {
        return readHostSidecarOrDocumentValue(win, win.configurationLoaded_, win.document_.get(), s, k, QString());
    });
}

int VpvConfigEditorAccess::PageIndex(const ConfigEditorWindow& win, const QString& name)
{
    const int billIdx = Vpv::ConfigPageDirectory::BillPageNames().indexOf(name);
    if (billIdx >= 0)
        return billIdx;
    if (QDialog* dlg = FindVpvDialog(win))
        return DialogPageIndex(*dlg, name);
    return -1;
}

void VpvConfigEditorAccess::SelectPage(ConfigEditorWindow& win, const QString& name)
{
    const int billIdx = Vpv::ConfigPageDirectory::BillPageNames().indexOf(name);
    if (billIdx >= 0)
    {
        win.selectPage(billIdx);
        return;
    }
    if (QDialog* dlg = FindVpvDialog(win))
        SelectDialogPage(*dlg, name);
}

void VpvConfigEditorAccess::RefreshPathway(ConfigEditorWindow& win)
{
    VpvEditorInternal::WindowState* state = VpvEditorInternal::FindState(win);
    if (state)
    {
        const bool isRemote = win.remoteClient_ != nullptr || (win.document_ && win.document_->remoteSource);
        refreshSidecarCache(win.configPath_, isRemote, *state);
    }
    for (const ConfigEditorWindow::ProfileListBinding& binding : win.activeProfileLists_)
    {
        if (!binding.list) continue;
        if (binding.sectionPrefix == QStringLiteral("queue") ||
            binding.sectionPrefix == QStringLiteral("vprenderer") ||
            binding.sectionPrefix == QStringLiteral("vprenderer.scaling"))
        {
            QListWidgetItem* current = binding.list->currentItem();
            binding.list->currentItemChanged(current, current);
        }
    }
    // Run pathwayRefreshers AFTER Bill's profile-list reload loop so Bill's Scaling section
    // reload cannot wipe VP-V's CT-02 / F106 greying and pointer tooltips.
    if (state)
        state->pathwayRefreshers.refresh();
    Vpv::QueueGreyDetail::SyncBillQueuePolicy(&win);
    const bool vpvOn = !OriginalPathwayOn(win);
    Vpv::RefreshGlobalActionsPlaceholder(&win, vpvOn);
    if (QDialog* dlg = FindVpvDialog(win))
        Vpv::RefreshGlobalActionsPlaceholder(dlg, vpvOn);
}

void VpvConfigEditorAccess::RunLoadMigrations(ConfigEditorWindow& win)
{
    if (QDialog* dlg = FindVpvDialog(win))
        if (auto* vpv = dynamic_cast<VpvConfigDialog*>(dlg))
            vpv->discardEdits();
}

void VpvConfigEditorAccess::DiscardEdits(ConfigEditorWindow& win)
{
    undoPendingHostRenames(win);
    if (QDialog* dlg = FindVpvDialog(win))
        if (auto* vpv = dynamic_cast<VpvConfigDialog*>(dlg))
            vpv->discardEdits();
}

bool VpvConfigEditorAccess::ConfigurationChangedOnDisk(const ConfigEditorWindow& win)
{
    if (!win.document_ || win.remoteClient_ || win.noTarget_ || !win.configurationLoaded_ ||
        win.document_->remoteSource || win.document_->path.empty())
        return false;
    QFile file(QString::fromStdWString(win.document_->path));
    if (!file.exists()) return win.document_->existedAtLoad;
    if (!file.open(QIODevice::ReadOnly)) return false;
    const QByteArray current = file.readAll();
    if (!win.document_->existedAtLoad) return true;
    return current.size() != static_cast<qsizetype>(win.document_->loadedBytes.size()) ||
        std::memcmp(current.constData(), win.document_->loadedBytes.data(), win.document_->loadedBytes.size()) != 0;
}

bool VpvConfigEditorAccess::ReloadIfChangedOnDisk(ConfigEditorWindow& win)
{
    auto* state = VpvEditorInternal::FindState(win);
    if (QDialog* dlg = FindVpvDialog(win))
        if (auto* vpv = dynamic_cast<VpvConfigDialog*>(dlg))
            vpv->reloadIfChangedOnDisk();
    if (win.dirty_ || (state && state->remoteApplyThread) || !ConfigurationChangedOnDisk(win))
        return false;
    win.loadConfiguration();
    win.rebuildConfigurationShell();
    win.setStatus(QStringLiteral("The configuration changed outside Config; reloaded it."));
    return true;
}

bool VpvConfigEditorAccess::ResolveUnsavedEdits(ConfigEditorWindow& win,
    const QString& action, bool reloadOnDiscard)
{
    if (QDialog* dlg = FindVpvDialog(win))
        if (auto* vpv = dynamic_cast<VpvConfigDialog*>(dlg))
            if (!vpv->resolveUnsavedEdits(action)) return false;
    if (!win.dirty_ || win.testMode_) return true;
    QMessageBox prompt(&win);
    prompt.setWindowTitle(QStringLiteral("Unsaved changes"));
    prompt.setText(QStringLiteral("The configuration has unsaved changes."));
    prompt.setInformativeText(QStringLiteral("Save them before %1, discard them, or keep editing?").arg(action));
    prompt.setStandardButtons(QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel);
    prompt.button(QMessageBox::Cancel)->setText(QStringLiteral("Keep editing"));
    // F14/N5: do not default to Save when pending migrations are present.
    prompt.setDefaultButton(win.hasPendingMigrations_ ? QMessageBox::Cancel : QMessageBox::Save);
    const int answer = prompt.exec();
    if (answer == QMessageBox::Save)
    {
        if (auto* state = VpvEditorInternal::FindState(win))
        {
            const bool rem = win.remoteClient_ != nullptr || (win.document_ && win.document_->remoteSource);
            syncPreSaveBaseline(win.document_.get(), win.configPath_, rem, *state);
            const bool saved = win.saveChanges();
            afterHostSaveAttempt(win.document_.get(), win.configPath_, rem, win.dirty_, *state, &win,
                [&win](const QString& msg, bool err) { win.setStatus(msg, err); });
            return saved && !win.dirty_;
        }
        return win.saveChanges() && !win.dirty_;
    }
    if (answer == QMessageBox::Discard)
    {
        undoPendingHostRenames(win);
        if (reloadOnDiscard)
        {
            win.dirty_ = false;
            win.loadConfiguration();
            win.rebuildConfigurationShell();
        }
        else
        {
            win.dirty_ = false;
        }
        return true;
    }
    return false;
}

void VpvConfigEditorAccess::RequestExit(ConfigEditorWindow& win)
{
    if (!ResolveUnsavedEdits(win, QStringLiteral("exiting"), false)) return;
    win.exitApplication();
}

void VpvConfigEditorAccess::OnHostProfileRenamed(ConfigEditorWindow& win,
    const QString& oldSection, const QString& newSection)
{
    // F46 (GRANT-F46-RENAME): filter "vprenderer." inside VP-V; never write vpv.cfg immediately.
    if (!oldSection.startsWith(QStringLiteral("vprenderer."), Qt::CaseInsensitive) ||
        !newSection.startsWith(QStringLiteral("vprenderer."), Qt::CaseInsensitive))
        return;
    if (OriginalPathwayOn(win))
        return;
    const std::string oldStd = oldSection.toStdString();
    const std::string newStd = newSection.toStdString();
    if (ConfigFile::NormalizeName(oldStd) == ConfigFile::NormalizeName(newStd))
        return;

    auto& registry = pendingHostRenamesRegistry();
    const bool firstEntry = (registry.find(&win) == registry.end());
    PendingRenameList& list = registry[&win];
    if (firstEntry)
    {
        const ConfigEditorWindow* key = &win;
        QObject::connect(&win, &QObject::destroyed, [key]() { pendingHostRenamesRegistry().erase(key); });
    }
    appendHostRename(list, oldStd, newStd);
    if (list.empty())
        registry.erase(&win);

    if (auto* st = VpvEditorInternal::FindState(win))
        if (auto* vpv = dynamic_cast<VpvConfigDialog*>(st->vpvDialog.data()))
            vpv->stageHostRename(oldStd, newStd);
}

void VpvConfigEditorAccess::SetHostOverwritePromptForTesting(HostOverwritePromptFn fn)
{
    hostOverwritePromptHook() = std::move(fn);
}

void VpvConfigEditorAccess::SetRefreshKeyMigrationPromptForTesting(RefreshKeyMigrationPromptFn fn)
{
    refreshKeyMigrationPromptHook() = std::move(fn);
}

bool VpvConfigEditorAccess::ConfirmOverwriteHostConfigIfChanged(
    ConfigEditorWindow& win, ConfigEditorCore::ConfigDocument& doc)
{
    // F48 (GRANT-F48-OVERWRITE): never early-return true in testMode_.
    // Always detect external edits (including creation after load) and resolve via
    // injectable prompt callback (or QMessageBox when interactive; safe Cancel default otherwise).
    hostSaveInProgressSet().erase(&win);
    if (win.remoteClient_ || win.noTarget_ || doc.remoteSource || doc.path.empty())
        return true;

    const QString path = QString::fromStdWString(doc.path);
    QFile file(path);
    const bool fileExists = file.exists();
    bool changed = false;
    if (!fileExists)
    {
        changed = doc.existedAtLoad;
    }
    else
    {
        if (!file.open(QIODevice::ReadOnly))
        {
            const QString errMsg = QStringLiteral("Save aborted: could not read ") + path +
                QStringLiteral(" to check for external edits (") + file.errorString() +
                QStringLiteral("); your edits were kept.");
            qWarning("VideoProcessor.cfg external-edit check read failed (%s): %s",
                path.toUtf8().constData(), file.errorString().toUtf8().constData());
            win.setStatus(errMsg, true);
            return false;
        }
        const QByteArray current = file.readAll();
        file.close();
        if (!doc.existedAtLoad)
            changed = true;
        else
            changed = current.size() != static_cast<qsizetype>(doc.loadedBytes.size()) ||
                std::memcmp(current.constData(), doc.loadedBytes.data(), doc.loadedBytes.size()) != 0;
    }
    if (!changed)
    {
        hostSaveInProgressSet().insert(&win);
        return true;
    }

    HostOverwriteChoice choice = HostOverwriteChoice::Cancel;
    if (auto& hook = hostOverwritePromptHook())
    {
        choice = hook(win, path, fileExists);
    }
    else if (!win.testMode_)
    {
        QMessageBox prompt(&win);
        prompt.setWindowTitle(QStringLiteral("VideoProcessor.cfg changed on disk"));
        prompt.setText(QStringLiteral("VideoProcessor.cfg changed outside Config after it was loaded."));
        prompt.setInformativeText(QStringLiteral("Reload it (your unsaved edits are discarded), overwrite it "
            "with your edits (the other version is kept as a backup), or cancel and keep editing."));
        prompt.setStandardButtons(QMessageBox::Reset | QMessageBox::Save | QMessageBox::Cancel);
        prompt.button(QMessageBox::Reset)->setText(QStringLiteral("Reload"));
        prompt.button(QMessageBox::Save)->setText(QStringLiteral("Overwrite"));
        prompt.setDefaultButton(QMessageBox::Cancel);
        const int answer = prompt.exec();
        if (answer == QMessageBox::Reset)
            choice = HostOverwriteChoice::Reload;
        else if (answer == QMessageBox::Save)
            choice = HostOverwriteChoice::Overwrite;
        else
            choice = HostOverwriteChoice::Cancel;
    }

    if (choice == HostOverwriteChoice::Reload)
    {
        undoPendingHostRenames(win);
        win.dirty_ = false;
        win.loadConfiguration();
        win.rebuildConfigurationShell();
        win.setStatus(QStringLiteral("VideoProcessor.cfg changed outside Config; reloaded it."));
        return false;
    }
    if (choice != HostOverwriteChoice::Overwrite)
    {
        win.setStatus(QStringLiteral("Save cancelled: VideoProcessor.cfg changed on disk; your edits were kept."), true);
        return false;
    }

    if (fileExists)
    {
        const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
        QString backupPath = path + QStringLiteral(".before-overwrite.") + stamp + QStringLiteral(".bak");
        for (unsigned int suffix = 1u; QFile::exists(backupPath) && suffix != 0u; ++suffix)
        {
            backupPath = path + QStringLiteral(".before-overwrite.") + stamp +
                QStringLiteral("-") + QString::number(suffix) + QStringLiteral(".bak");
        }
        QFile sourceFile(path);
        if (!sourceFile.copy(backupPath))
        {
            const QString errStr = sourceFile.errorString();
            const QString abortMsg = QStringLiteral("Save aborted: pre-overwrite backup failed (") +
                errStr + QStringLiteral("); your edits were kept.");
            qWarning("VideoProcessor.cfg pre-overwrite backup failed (%s -> %s): %s",
                path.toUtf8().constData(),
                backupPath.toUtf8().constData(),
                errStr.toUtf8().constData());
            win.setStatus(abortMsg, true);
            return false;
        }
        unsigned long flushErr = 0;
        if (!TryFlushAtomicTempFileW(backupPath.toStdWString(), &flushErr))
        {
            const QString abortMsg = QStringLiteral("Save aborted: pre-overwrite backup flush failed (Win32 ") +
                QString::number(flushErr) + QStringLiteral("); your edits were kept.");
            qWarning("VideoProcessor.cfg pre-overwrite backup flush failed (%s): Win32 %lu",
                backupPath.toUtf8().constData(), flushErr);
            win.setStatus(abortMsg, true);
            return false;
        }
    }
    hostSaveInProgressSet().insert(&win);
    return true;
}
