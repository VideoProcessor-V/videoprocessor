// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Minimal global-scope friend bridge for Bill's ConfigEditorWindow.
// ConfigEditorWindow.h carries only `friend struct VpvConfigEditorAccess; // VPV-HOOK`.
// ConfigEditorWindow.cpp carries #include + MountVpvEntry + OnBillField + F46 OnHostProfileRenamed
// + F48 ConfirmOverwriteHostConfigIfChanged (6 // VPV-HOOK lines total).
// All VP-V pages live inside a detached QDialog (Vpv::ConfigDialog) backed directly by
// sibling vpv.cfg (Vpv::SidecarConfig), leaving Bill's 23-page QStackedWidget, navGroup,
// and VideoProcessor.cfg completely unmodified.

#include <functional>

class ConfigEditorWindow;
class QButtonGroup;
class QDialog;
class QListWidget;
class QListWidgetItem;
class QPushButton;
class QString;
class QVBoxLayout;
class QWidget;
namespace ConfigEditorCore { struct ConfigDocument; }

struct VpvConfigEditorAccess
{
	enum class HostOverwriteChoice
	{
		Reload,
		Overwrite,
		Cancel,
	};
	using HostOverwritePromptFn = std::function<HostOverwriteChoice(
		ConfigEditorWindow& win, const QString& path, bool fileExists)>;
	using RefreshKeyMigrationPromptFn = std::function<bool(ConfigEditorWindow& win)>;

	// Minimal ConfigEditorWindow.cpp seams (called via // VPV-HOOK lines).
	static void MountVpvEntry(ConfigEditorWindow& win, QVBoxLayout* navLayout, QButtonGroup* navGroup);
	static void OnBillField(ConfigEditorWindow& win, const QString& sectionPrefix, const QString& key, QWidget* widget);
	// F46 (GRANT-F46-RENAME): tracks host profile renames; written on Save/Apply, undone on Cancel/Discard.
	static void OnHostProfileRenamed(ConfigEditorWindow& win, const QString& oldSection, const QString& newSection);
	// F48 (GRANT-F48-OVERWRITE): detects external changes to VideoProcessor.cfg before SaveSafely.
	static bool ConfirmOverwriteHostConfigIfChanged(ConfigEditorWindow& win, ConfigEditorCore::ConfigDocument& doc);
	static void SetHostOverwritePromptForTesting(HostOverwritePromptFn fn);
	// B10: injectable prompt hook for legacy refresh-key migration confirmation.
	static void SetRefreshKeyMigrationPromptForTesting(RefreshKeyMigrationPromptFn fn);

	// Detached VP-V Config dialog lifecycle and navigation helpers.
	static QDialog* OpenVpvDialog(ConfigEditorWindow& win);
	static QDialog* FindVpvDialog(const ConfigEditorWindow& win);
	static bool SaveVpvDialog(QDialog& dialog, QString* statusOut = nullptr);
	static void RebuildVpvDialog(QDialog& dialog);
	static int DialogPageIndex(const QDialog& dialog, const QString& name);
	static void SelectDialogPage(QDialog& dialog, const QString& name);

	// Core VP-V pathway, page, and form-API helpers.
	static void BindFormApi(ConfigEditorWindow& win);
	static void OnEditorClosing(ConfigEditorWindow& win);
	static bool OriginalPathwayOn(const ConfigEditorWindow& win);
	static int PageIndex(const ConfigEditorWindow& win, const QString& name);
	static void SelectPage(ConfigEditorWindow& win, const QString& name);
	static void RefreshPathway(ConfigEditorWindow& win);

	// Relocated load-time migrations (defined in editor/Migrations.cpp).
	static void MigrateRefreshKeys(ConfigEditorWindow& win);
	static void MigrateLegacyQueueOwnership(ConfigEditorWindow& win);
	static void MigrateLegacyRendererName(ConfigEditorWindow& win);
	static void MigrateProfileValueNormalisations(ConfigEditorWindow& win);
	static bool FoldLegacyInputPolicy(ConfigEditorWindow& win);

	// Relocated editor lifecycle helpers (defined in editor/VpvEditorLifecycle.cpp).
	static void RunLoadMigrations(ConfigEditorWindow& win);
	static void DiscardEdits(ConfigEditorWindow& win);
	static bool ConfigurationChangedOnDisk(const ConfigEditorWindow& win);
	static bool ReloadIfChangedOnDisk(ConfigEditorWindow& win);
	static bool ResolveUnsavedEdits(ConfigEditorWindow& win, const QString& action, bool reloadOnDiscard);
	static void RequestExit(ConfigEditorWindow& win);

	// Relocated profile live-toggle helpers (defined in editor/VpvProfileLiveToggle.cpp).
	static bool LiveProfileCommand(const ConfigEditorWindow& win, const QString& sectionPrefix,
		const QListWidgetItem* item, QString& group, QString& name, bool& enabled, QString& label);
	static QPushButton* AddLiveToggle(ConfigEditorWindow& win, QListWidget* list, const QString& sectionPrefix);
	static void RefreshLiveToggles(ConfigEditorWindow& win);
	// The VP-V dialog's own profile picker (vpv.cfg profiles): select `section` of `sectionPrefix` in the running VP,
	// and whether a target is available to do it.
	static void UseProfileLive(ConfigEditorWindow& win, const QString& sectionPrefix, const QString& section);
	static bool LiveTargetAvailable(const ConfigEditorWindow& win);
	static bool IsProfileActive(const ConfigEditorWindow& win, const QString& sectionPrefix, const QString& section);
	static QListWidget* FindHostProfileList(const ConfigEditorWindow& win, const QString& sectionPrefix);

	// Relocated remote-apply and shortcut helpers (defined in VpvRemoteApply.cpp / VpvShortcutValidation.cpp).
	static void SetRemoteApplyBusy(ConfigEditorWindow& win, bool busy);
	static void RefreshConfigToggleShortcut(ConfigEditorWindow& win);
};
