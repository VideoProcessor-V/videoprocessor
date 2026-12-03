// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <QByteArray>
#include <QFile>
#include <QFontDatabase>
#include <QString>

namespace VpvTest
{
	// Scoped real-font loader for VP-V viewport-fit tests only (replaces pre-main QT_QPA_FONTDIR
	// mutation, which broke Bill's fontless Pass-1 target-popup geometry checks and duplicated
	// fontGatedTests). When QT_QPA_FONTDIR is already set (Pass 2), this is a strict no-op.
	// When unset (standalone invocation or Pass 1), loads a single system UI font for the
	// duration of the VP-V test scope and removes it before returning so subsequent Bill tests
	// observe an untouched fontless QFontDatabase.
	struct ScopedVpvOffscreenFont
	{
		int fontId = -1;
		bool wasEmpty = false;

		ScopedVpvOffscreenFont()
		{
			wasEmpty = QFontDatabase::families().isEmpty();
			if (!wasEmpty)
				return;
			const QByteArray windir = qgetenv("WINDIR");
			const QString dir = QString::fromLocal8Bit(windir.isEmpty() ? QByteArray("C:\\Windows") : windir)
				+ QStringLiteral("\\Fonts\\");
			for (const char* candidate : { "segoeui.ttf", "tahoma.ttf", "arial.ttf" })
			{
				const QString path = dir + QString::fromLatin1(candidate);
				if (!QFile::exists(path))
					continue;
				fontId = QFontDatabase::addApplicationFont(path);
				if (fontId >= 0)
					break;
			}
		}

		~ScopedVpvOffscreenFont()
		{
			if (fontId >= 0)
			{
				QFontDatabase::removeApplicationFont(fontId);
				fontId = -1;
			}
		}

		ScopedVpvOffscreenFont(const ScopedVpvOffscreenFont&) = delete;
		ScopedVpvOffscreenFont& operator=(const ScopedVpvOffscreenFont&) = delete;
	};
}
