// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Remote-title existing-window discovery (SH9) and --sandbox preview bootstrap,
// moved out of Bill's AppMain.cpp into compiled VP-V Config editor code.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <QApplication>
#include <QMessageBox>
#include <QString>

#include <string>

namespace
{
	// Bug hunt 3 (SH9): Config's window title is "VideoProcessor Configuration",
	// or "VideoProcessor Configuration <U+00B7> <target>" when editing a remote VP.
	bool isConfigurationEditorTitle(const std::wstring& title)
	{
		static const std::wstring base = L"VideoProcessor Configuration";
		if (title == base)
			return true;
		static const std::wstring remotePrefix =
			base + L" " + std::wstring(1, static_cast<wchar_t>(0x00B7)) + L" ";
		return title.size() > remotePrefix.size() &&
			title.compare(0, remotePrefix.size(), remotePrefix) == 0;
	}
}

namespace AppMainHelpers
{
	// Bug hunt 3 (SH9): an editor connected to a remote VP is titled
	// "VideoProcessor Configuration <middle dot> <target>"; FindWindowW on the
	// plain title missed it.
	HWND FindExistingConfigurationWindow()
	{
		struct Search { HWND found = nullptr; } search;
		EnumWindows([](HWND window, LPARAM parameter) -> BOOL
		{
			DWORD processId = 0;
			GetWindowThreadProcessId(window, &processId);
			if (processId == GetCurrentProcessId() || GetAncestor(window, GA_ROOT) != window)
				return TRUE;
			wchar_t title[512] = {};
			if (GetWindowTextW(window, title, ARRAYSIZE(title)) <= 0 ||
				!isConfigurationEditorTitle(title))
				return TRUE;
			reinterpret_cast<Search*>(parameter)->found = window;
			return FALSE;
		}, reinterpret_cast<LPARAM>(&search));
		return search.found;
	}

	// Settings preview (queue item 23): edit only the --config file; no LAN
	// search, no running-VP status, commands or live apply. Returns 0 when
	// configured cleanly or 2 when --config was omitted.
	int ConfigureSandboxPreview(QApplication& app, const QString& configPath)
	{
		if (configPath.isEmpty())
		{
			QMessageBox::warning(nullptr, QStringLiteral("Settings preview"),
				QStringLiteral("--sandbox needs --config <file>: the preview edits only that file."));
			return 2;
		}
		app.setProperty("vpSandboxPreview", true);
		QApplication::setQuitOnLastWindowClosed(true);   // no tray icon in the preview
		// Its own QSettings (window placement, target choice), apart from the real Config.
		QApplication::setApplicationName(QStringLiteral("VideoProcessor Configuration (settings preview)"));
		return 0;
	}
}
