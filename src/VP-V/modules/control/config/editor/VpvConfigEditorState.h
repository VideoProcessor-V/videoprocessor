// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Internal per-window VP-V sidecar state shared ONLY among compiled editor/*.cpp files.
// Never included by Bill's ConfigEditorWindow.{h,cpp}.

#include <VP-V/modules/control/config/config_pages/VpvConfigFormApi.h>
#include <VP-V/modules/control/config/config_pages/VpvConfigPages.h>
#include <VP-V/modules/control/config/config_pages/VpvDitherChoiceSet.h>

#include <ConfigFile.h>

#include <QDialog>
#include <QListWidget>
#include <QObject>
#include <QPointer>
#include <QPushButton>
#include <QShortcut>
#include <QStringList>
#include <QThread>

#include <map>
#include <set>
#include <string>

class ConfigEditorWindow;
namespace ConfigEditorCore { struct ConfigDocument; }

namespace VpvEditorInternal
{
	struct ActionEnabledEntry
	{
		bool hasExplicitEnabled = false;
		std::string rawValue;
	};

	struct WindowState
	{
		Vpv::FunctionFormApi formApi;
		Vpv::PathwayRefreshers pathwayRefreshers;
		std::map<QListWidget*, QPointer<QPushButton>> liveToggles;
		QPointer<QDialog> vpvDialog;
		QPointer<QThread> remoteApplyThread;
		QPointer<QShortcut> configToggleShortcut;
		QPointer<QObject> hostEventFilter;
		QPointer<QObject> queueListController;
		QPointer<QPushButton> wiredApplyButton;
		QPointer<QPushButton> wiredSaveButton;
		ConfigFile cachedSidecar;
		std::string cachedSidecarPath;
		const ConfigEditorCore::ConfigDocument* lastMigratedDoc = nullptr;
		std::string lastLoadedBytes;
		std::string lastPostMountBytes;
		QStringList testFilteredRenderers;
		QStringList testAllRenderers;
		std::map<std::string, ActionEnabledEntry> actionEnabledSnapshot;
		std::set<QString> preExistingUnifiedBackups;
		bool cachedSidecarExists = false;
		bool cachedSidecarValid = false;
		bool formApiBound = false;
		bool seededMotionDefault = false;
		bool seededOutputDisplayDefault = false;
		bool testDiscoveryInitialized = false;
		bool lastMountWasRemoteOrNoTarget = false;
		bool preSaveRequiresMigrationBackup = false;
		bool preSaveHadLegacyOutput = false;
	};

	// UI thread only. Entries are automatically erased on OnEditorClosing and QObject::destroyed.
	WindowState& GetOrCreateState(ConfigEditorWindow& win);
	WindowState* FindState(const ConfigEditorWindow& win);
	void EraseState(const ConfigEditorWindow* win);
}
