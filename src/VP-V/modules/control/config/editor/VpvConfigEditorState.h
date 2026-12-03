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
#include <QPointer>
#include <QPushButton>
#include <QShortcut>
#include <QThread>

#include <map>
#include <string>

class ConfigEditorWindow;

namespace VpvEditorInternal
{
	struct WindowState
	{
		Vpv::FunctionFormApi formApi;
		Vpv::PathwayRefreshers pathwayRefreshers;
		std::map<QListWidget*, QPointer<QPushButton>> liveToggles;
		QPointer<QDialog> vpvDialog;
		QPointer<QThread> remoteApplyThread;
		QPointer<QShortcut> configToggleShortcut;
		ConfigFile cachedSidecar;
		std::string cachedSidecarPath;
		bool cachedSidecarExists = false;
		bool cachedSidecarValid = false;
		bool formApiBound = false;
		bool seededMotionDefault = false;
		bool seededOutputDisplayDefault = false;
	};

	// UI thread only. Entries are automatically erased on OnEditorClosing and QObject::destroyed.
	WindowState& GetOrCreateState(ConfigEditorWindow& win);
	WindowState* FindState(const ConfigEditorWindow& win);
	void EraseState(const ConfigEditorWindow* win);
}
