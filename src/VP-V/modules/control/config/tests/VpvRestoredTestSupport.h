// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Shared helpers of the restored VP-V Config tests (P-CONFIG H1: the 58 VP-V tests the re-graft dropped from
// ConfigEditorWindowTests.cpp, ported to the detached VP-V dialog / Bill-window hook architecture), the N10
// Bill-test-list guard and the H3 / D11 guards. Test code only; header-only (inline), one copy per process.

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "ConfigEditorWindow.h"
#include <VP-V/modules/control/config/editor/VpvConfigEditorAccess.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <ConfigFile.h>

#include <QAbstractButton>
#include <QAbstractSlider>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QTimer>
#include <QWidget>

#include <fstream>
#include <functional>
#include <iterator>
#include <stdexcept>
#include <string>

namespace VpvRestored
{
	// The runner's helpers (VpvConfigTestsMain.cpp), handed in by the Run* entry points.
	inline std::function<void(ConfigEditorWindow&)>& BillSaveHook()
	{
		static std::function<void(ConfigEditorWindow&)> hook;
		return hook;
	}

	inline void require(bool condition, const char* message)
	{
		if (!condition)
			throw std::runtime_error(message ? message : "requirement failed");
	}

	inline void require(bool condition, const std::string& message)
	{
		require(condition, message.c_str());
	}

	inline std::string S(const QString& text) { return text.toStdString(); }

	template <typename T>
	T* requireControl(QObject& root, const QString& name)
	{
		T* found = root.findChild<T*>(name);
		if (!found)
			throw std::runtime_error(("Missing control: " + name).toStdString());
		return found;
	}

	// Selects the item whose data is `value` (adding an absent value when `allowAdd` is true, or failing
	// when `allowAdd` is false) and reports the activation the way a user pick does.
	inline void selectComboData(QComboBox* combo, const QString& value, bool allowAdd = true)
	{
		int index = combo->findData(value, Qt::UserRole, Qt::MatchFixedString);
		if (index < 0)
		{
			if (!allowAdd)
				require(false, ("The control does not offer " + S(value) + ": " + S(combo->objectName())).c_str());
			combo->addItem(value, value);
			index = combo->count() - 1;
		}
		combo->setCurrentIndex(index);
		if (allowAdd && combo->isEditable())
			combo->setEditText(value);
		QMetaObject::invokeMethod(combo, "activated", Qt::DirectConnection, Q_ARG(int, index));
		QCoreApplication::processEvents();
	}

	// Selects a value the combo must already offer (no item is added).
	inline void pickOffered(QComboBox* combo, const QString& value)
	{
		selectComboData(combo, value, false);
	}

	inline QByteArray readBytes(const QString& path)
	{
		QFile file(path);
		if (!file.open(QIODevice::ReadOnly))
			return QByteArray();
		return file.readAll();
	}

	// File text with Windows line endings folded, for snippet checks.
	inline QByteArray readText(const QString& path)
	{
		QByteArray bytes = readBytes(path);
		bytes.replace("\r\n", "\n");
		return bytes;
	}

	inline void writeBytes(const QString& path, const QByteArray& bytes)
	{
		QFile file(path);
		require(file.open(QIODevice::WriteOnly | QIODevice::Truncate), ("Cannot write fixture " + S(path)).c_str());
		require(file.write(bytes) == bytes.size(), ("Cannot write fixture " + S(path)).c_str());
	}

	inline QString vpvPathFor(const QString& hostPath)
	{
		return QString::fromStdWString(Vpv::SidecarConfig::ResolveVpvConfigPathW(hostPath.toStdWString()));
	}

	// Splits a mixed fixture with the production ownership rules (SplitMixedConfigText) into Bill's
	// VideoProcessor.cfg and the sibling vpv.cfg (written only when it holds something).
	inline QString writeSplit(QTemporaryDir& dir, const QByteArray& mixed)
	{
		require(dir.isValid(), "Cannot create a temporary directory");
		const QString host = dir.filePath(QStringLiteral("VideoProcessor.cfg"));
		std::string billText;
		std::string vpvText;
		Vpv::SidecarConfig::SplitMixedConfigText(mixed.toStdString(), billText, vpvText);
		writeBytes(host, QByteArray::fromStdString(billText));
		const QString vpv = vpvPathFor(host);
		if (vpvText.empty())
			QFile::remove(vpv);
		else
			writeBytes(vpv, QByteArray::fromStdString(vpvText));
		return host;
	}

	// Writes the two files exactly as given (an empty vpv text removes vpv.cfg).
	inline QString writePair(QTemporaryDir& dir, const QByteArray& host, const QByteArray& vpv)
	{
		require(dir.isValid(), "Cannot create a temporary directory");
		const QString hostPath = dir.filePath(QStringLiteral("VideoProcessor.cfg"));
		writeBytes(hostPath, host);
		if (vpv.isEmpty())
			QFile::remove(vpvPathFor(hostPath));
		else
			writeBytes(vpvPathFor(hostPath), vpv);
		return hostPath;
	}

	inline QDialog& openVpv(ConfigEditorWindow& window)
	{
		QDialog* dialog = VpvConfigEditorAccess::OpenVpvDialog(window);
		require(dialog != nullptr, "OpenVpvDialog returned null");
		QCoreApplication::processEvents();
		return *dialog;
	}

	inline void saveVpv(QDialog& dialog)
	{
		QString status;
		const bool saved = VpvConfigEditorAccess::SaveVpvDialog(dialog, &status);
		require(saved, ("SaveVpvDialog failed: " + S(status)).c_str());
		QCoreApplication::processEvents();
	}

	inline void saveBill(ConfigEditorWindow& window)
	{
		require(static_cast<bool>(BillSaveHook()), "the runner did not hand in Bill's save helper");
		BillSaveHook()(window);
	}

	inline QPushButton* vpvApply(QDialog& dialog)
	{
		return requireControl<QPushButton>(dialog, QStringLiteral("vpv.applyConfiguration"));
	}

	inline bool selectSection(QListWidget* list, const QString& section)
	{
		for (int row = 0; row < list->count(); ++row)
		{
			if (list->item(row)->data(Qt::UserRole).toString().compare(section, Qt::CaseInsensitive) != 0)
				continue;
			list->setCurrentRow(row);
			QCoreApplication::processEvents();
			return true;
		}
		return false;
	}

	inline int rowOfText(QListWidget* list, const QString& text)
	{
		for (int row = 0; row < list->count(); ++row)
			if (list->item(row)->text().contains(text))
				return row;
		return -1;
	}

	inline bool rowShown(QWidget* field)
	{
		QWidget* parent = field ? field->parentWidget() : nullptr;
		auto* layout = parent ? qobject_cast<QFormLayout*>(parent->layout()) : nullptr;
		return layout && layout->isRowVisible(field);
	}

	// The effective value of a profile choice: its own value, else the value it inherits.
	inline QString effectiveChoice(const QComboBox* combo)
	{
		const QString selected = combo->currentData().toString();
		if (!selected.isEmpty())
			return selected;
		return combo->property("inheritedValue").toString().trimmed().toLower();
	}

	inline std::string configValue(const QString& path, const char* section, const char* key)
	{
		ConfigFile config;
		if (!config.Load(path.toStdString(), ConfigFile::ReadPolicy::Fresh))
			return std::string("(file did not load)");
		std::string value;
		if (!config.TryGetString(section, key, value))
			return std::string("(unset)");
		return value;
	}

	inline QStringList filesMatching(const QTemporaryDir& dir, const QString& pattern)
	{
		return QDir(dir.path()).entryList({ pattern }, QDir::Files);
	}

	// Dismisses the next QMessageBox with `button` using a bounded poll timer so an unshown dialog never leaks a timer.
	inline void dismissNextMessageBox(QMessageBox::StandardButton button)
	{
		constexpr int kMaxPolls = 10000;
		auto* timer = new QTimer(qApp);
		timer->setInterval(1);
		int polls = 0;
		QObject::connect(timer, &QTimer::timeout, qApp, [timer, button, polls]() mutable
		{
			++polls;
			for (QWidget* widget : QApplication::topLevelWidgets())
			{
				auto* box = qobject_cast<QMessageBox*>(widget);
				if (!box)
					continue;
				if (QAbstractButton* btn = box->button(button))
					btn->click();
				else
					box->done(static_cast<int>(button));
				timer->stop();
				timer->deleteLater();
				return;
			}
			if (polls >= kMaxPolls)
			{
				timer->stop();
				timer->deleteLater();
			}
		});
		timer->start();
	}

	// An input widget (a value control), not a label, note or container.
	inline bool isValueControl(const QObject* object)
	{
		return qobject_cast<const QAbstractButton*>(object) || qobject_cast<const QComboBox*>(object) ||
			qobject_cast<const QLineEdit*>(object) || qobject_cast<const QAbstractSpinBox*>(object) ||
			qobject_cast<const QAbstractSlider*>(object) || qobject_cast<const QPlainTextEdit*>(object);
	}

	// The repository root, from this header's own path (as Bill's suite locates its fixtures).
	inline std::string repositoryRoot()
	{
		std::string path = __FILE__;
		for (char& c : path)
			if (c == '\\') c = '/';
		const std::string marker = "/src/VP-V/modules/control/config/tests/";
		const size_t at = path.rfind(marker);
		require(at != std::string::npos, "Cannot locate the repository root from __FILE__");
		return path.substr(0, at + 1);
	}

	inline std::string readSource(const std::string& relative)
	{
		std::ifstream file(repositoryRoot() + relative, std::ios::binary);
		require(file.good(), ("Cannot read the source file " + relative).c_str());
		return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	}
}
