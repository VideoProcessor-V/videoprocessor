// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// The Dynamic Drive page as a Config page provider (M2 lane C, P7-3): it is registered as a sub-page of
// the master VP-V page (grouped under Drive, with a child entry under the VP-V entry in the list) ahead of Calibration, it keeps
// the editor's object names, write path (including Reset removing a key), card order and the projector
// cards, and its per-editor state goes with the editor.
// Registered from ConfigEditorWindowTests.cpp's main with one line: RunLedDrivePageTests().
// Run with --match LedDrivePageTests.

#include "ConfigEditorWindow.h"
#include <VP-V/modules/control/config/editor/VpvConfigEditorAccess.h>
#include <VP-V/modules/control/config/config_pages/VpvConfigProviders.h>

#include <QAbstractButton>
#include <QByteArray>
#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialog>
#include <QDoubleSpinBox>
#include <QFile>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QPushButton>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QThread>
#include <QToolButton>

#include <atomic>
#include <functional>

namespace
{
	std::function<void(bool, const char*)> g_require;
	std::function<void(ConfigEditorWindow&)> g_save;
	void require(bool condition, const char* message) { g_require(condition, message); }

	QString vpvPath(QTemporaryDir& dir)
	{
		return dir.filePath(QStringLiteral("vpv.cfg"));
	}

	QString writeFixture(QTemporaryDir& dir, const char* commandSource = "compensate")
	{
		const QString hostPath = dir.filePath(QStringLiteral("VideoProcessor.cfg"));
		{
			QFile file(hostPath);
			require(file.open(QIODevice::WriteOnly | QIODevice::Truncate), "Cannot write host fixture");
			const QByteArray text = "[general]\nrenderer: VP Renderer\n";
			require(file.write(text) == text.size(), "Cannot write host fixture");
		}
		{
			QFile file(vpvPath(dir));
			require(file.open(QIODevice::WriteOnly | QIODevice::Truncate), "Cannot write vpv fixture");
			const QByteArray text = QByteArray(
				"[led_drive.default]\nenabled: true\ncommand_source: ") + commandSource + QByteArray(
				"\nled_floor: 90\nshadow_lift_ansi: 0.25\ntick_ms: 500\n"
				"[projector.default]\nprotocol: barco_ascii\nport: COM7\nled_latency_ms: 120\nbaud: 38400\n");
			require(file.write(text) == text.size(), "Cannot write vpv fixture");
		}
		return hostPath;
	}

	QDialog& openVpv(ConfigEditorWindow& window)
	{
		QDialog* dlg = VpvConfigEditorAccess::OpenVpvDialog(window);
		require(dlg != nullptr, "OpenVpvDialog returned null");
		return *dlg;
	}

	void saveVpv(QDialog& dlg)
	{
		QString status;
		require(VpvConfigEditorAccess::SaveVpvDialog(dlg, &status),
			("SaveVpvDialog failed: " + status.toStdString()).c_str());
	}

	QByteArray readBytes(const QString& path)
	{
		QFile file(path);
		require(file.open(QIODevice::ReadOnly), "Cannot read the saved file");
		return file.readAll();
	}

	QString readAll(const QString& path)
	{
		return QString::fromUtf8(readBytes(path));
	}

	void testDynamicDriveIsASubPageBeforeCalibration()
	{
		Vpv::RegisterConfigProviders();
		QTemporaryDir dir;
		ConfigEditorWindow window(writeFixture(dir), 0, true);
		auto* billPages = window.findChild<QStackedWidget*>(QStringLiteral("settingsPages"));
		require(billPages != nullptr && billPages->count() == 23,
			"Bill's ConfigEditorWindow must stay exact 23 pages");
		QDialog& dlg = openVpv(window);
		auto* pages = dlg.findChild<QStackedWidget*>(QStringLiteral("vpv.settingsPages"));
		require(pages != nullptr, "no VP-V dialog page stack");
		const int drive = VpvConfigEditorAccess::DialogPageIndex(dlg, QStringLiteral("Dynamic Drive"));
		const int calibration = VpvConfigEditorAccess::DialogPageIndex(dlg, QStringLiteral("Calibration"));
		const int vpv = VpvConfigEditorAccess::DialogPageIndex(dlg, QStringLiteral("VP-V"));
		require(drive >= 0 && calibration == drive + 1 && vpv == calibration + 1,
			"the VP-V dialog stack order is not Dynamic Drive, Calibration, VP-V");
		// Owner 2026-11-07 + Unit 2 (Phase 1): Dynamic Drive has a left-hand entry under the VP-V group and its
		// launch button sits on VP-V > Overview (redundant vpv.drive stub tab removed); black_protection (intent_black)
		// lives directly on Dynamic Drive > Advanced.
		QPushButton* leaf = nullptr;
		for (QPushButton* button : dlg.findChildren<QPushButton*>())
			if (button->property("nav").toBool() && button->property("pageName").toString() == QStringLiteral("Dynamic Drive")) leaf = button;
		require(leaf != nullptr && leaf->property("vpvChild").toBool() && leaf->property("vpvParent").toString() == QStringLiteral("VP-V"),
			"Dynamic Drive has no navigation child under the VP-V group");
		require(dlg.findChild<QWidget*>(QStringLiteral("vpv.drive")) == nullptr,
			"redundant VP-V > Dynamic Drive stub tab (vpv.drive) should be removed");
		auto* overview = dlg.findChild<QWidget*>(QStringLiteral("vpv.overview"));
		auto* open = dlg.findChild<QPushButton*>(QStringLiteral("vpv.drive.subpage.Dynamic Drive"));
		require(overview != nullptr && open != nullptr && overview->isAncestorOf(open),
			"the Dynamic Drive launch button (vpv.drive.subpage.Dynamic Drive) must live on VP-V > Overview");
		auto* driveAdv = dlg.findChild<QWidget*>(QStringLiteral("vpv.drivepage.advanced"));
		auto* blackProt = dlg.findChild<QWidget*>(QStringLiteral("vpv.drive.card.black_protection.body"));
		auto* intentBlack = dlg.findChild<QWidget*>(QStringLiteral("config.vprenderer.intent_black"));
		require(driveAdv != nullptr && blackProt != nullptr && intentBlack != nullptr &&
			driveAdv->isAncestorOf(blackProt) && blackProt->isAncestorOf(intentBlack),
			"black_protection card (intent_black) must live inside Dynamic Drive > Advanced");
		VpvConfigEditorAccess::SelectDialogPage(dlg, QStringLiteral("VP-V"));
		open->click();
		QCoreApplication::processEvents();
		require(pages->currentIndex() == drive, "the Overview launch button opened another page");
		require(leaf->isChecked(), "opening the page from the button did not light its navigation child");
		VpvConfigEditorAccess::SelectDialogPage(dlg, QStringLiteral("VP-V"));
		leaf->click();
		QCoreApplication::processEvents();
		require(pages->currentIndex() == drive, "the navigation child opened another page than the button");
	}

	void testVpvGroupClosesBillsNavigationList()
	{
		Vpv::RegisterConfigProviders();
		QTemporaryDir dir;
		ConfigEditorWindow window(writeFixture(dir), 0, true);
		QStringList billOrder;
		for (QPushButton* button : window.findChildren<QPushButton*>())
			if (button->property("nav").toBool())
				billOrder << button->text();
		// Stage C: Bill's navigation list stays untouched (11 Bill leaves), with a detached
		// "VP-V Settings..." launcher button (not a Bill nav page), while the VP-V dialog owns
		// the VP-V group (VP-V, Dynamic Drive, Calibration).
		const QStringList expectedBill = { QStringLiteral("General"), QStringLiteral("Display"), QStringLiteral("Queue"),
			QStringLiteral("DV"), QStringLiteral("Shaders"), QStringLiteral("Actions"), QStringLiteral("Shortcuts"),
			QStringLiteral("Logs"), QStringLiteral("VP Renderer"), QStringLiteral("DirectShow"), QStringLiteral("Updates") };
		require(billOrder == expectedBill,
			("Bill's navigation list was altered: " + billOrder.join(QStringLiteral(", ")).toStdString()).c_str());
		auto* launcher = window.findChild<QPushButton*>(QStringLiteral("config.openVpvSettings"));
		require(launcher != nullptr && !launcher->property("nav").toBool(),
			"VP-V Settings launcher button missing or wrongly tagged as Bill nav");

		QDialog& dlg = openVpv(window);
		QStringList vpvOrder;
		for (QPushButton* button : dlg.findChildren<QPushButton*>())
			if (button->property("nav").toBool())
				vpvOrder << button->text();
		const QStringList expectedVpv = { QStringLiteral("VP-V"), QStringLiteral("Dynamic Drive"), QStringLiteral("Calibration") };
		require(vpvOrder == expectedVpv,
			("the VP-V dialog navigation list is not VP-V, Dynamic Drive, Calibration: " +
				vpvOrder.join(QStringLiteral(", ")).toStdString()).c_str());
	}

	void testControlsKeepNamesAndShowStoredValues()
	{
		Vpv::RegisterConfigProviders();
		QTemporaryDir dir;
		ConfigEditorWindow window(writeFixture(dir), 0, true);
		QDialog& dlg = openVpv(window);
		for (const char* name : { "config.led_drive.default.command_source", "config.led_drive.default.command_source.buttons",
				"config.led_drive.default.adaptive_gamma", "config.led_drive.default.enabled", "config.led_drive.default.led_floor",
				"config.led_drive.default.compensation_eotf", "config.led_drive.default.shadow_lift_ansi", "config.led_drive.default.profile_file",
				"config.led_drive.default.profile_browse", "config.led_drive.default.profile_status", "config.led_drive.default.ftb_experimental",
				"config.led_drive.default.advanced_toggle", "config.led_drive.default.tick_ms", "config.led_drive.default.curve",
				"config.projector.default.protocol", "config.projector.default.port", "config.projector.default.led_latency_ms",
				"config.projector.default.cntr_latency_ms", "config.projector.default.connection_test",
				"config.projector.default.connection_test.result", "config.projector.default.led_settle_ms",
				"config.projector.default.dmd_clip_cntr", "config.projector.default.advanced_toggle", "config.projector.default.baud" })
			require(dlg.findChild<QWidget*>(QString::fromLatin1(name)) != nullptr,
				(std::string("Dynamic Drive control missing: ") + name).c_str());
		auto* floor = dlg.findChild<QSpinBox*>(QStringLiteral("config.led_drive.default.led_floor"));
		require(floor && floor->value() == 90, "the LED floor does not show the stored value");
		auto* lift = dlg.findChild<QDoubleSpinBox*>(QStringLiteral("config.led_drive.default.shadow_lift_ansi"));
		require(lift && lift->value() > 0.249 && lift->value() < 0.251, "the shadow lift does not show the stored value");
		auto* latency = dlg.findChild<QSpinBox*>(QStringLiteral("config.projector.default.led_latency_ms"));
		require(latency && latency->value() == 120, "the LED response time does not show the stored value");
		auto* baud = dlg.findChild<QDoubleSpinBox*>(QStringLiteral("config.projector.default.baud"));
		require(baud && baud->value() == 38400.0, "the baud rate does not show the stored value");
		auto* source = dlg.findChild<QComboBox*>(QStringLiteral("config.led_drive.default.command_source"));
		require(source && source->currentData().toString() == QStringLiteral("compensate"), "the command source does not show compensate");
	}

	void testEditsReachTheFile()
	{
		Vpv::RegisterConfigProviders();
		QTemporaryDir dir;
		const QString path = writeFixture(dir);
		const QByteArray hostBefore = readBytes(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			auto* floor = dlg.findChild<QSpinBox*>(QStringLiteral("config.led_drive.default.led_floor"));
			require(floor != nullptr, "no LED floor box");
			floor->setValue(120);
			auto* latency = dlg.findChild<QSpinBox*>(QStringLiteral("config.projector.default.led_latency_ms"));
			require(latency != nullptr, "no LED response time box");
			latency->setValue(140);
			auto* lift = dlg.findChild<QDoubleSpinBox*>(QStringLiteral("config.led_drive.default.shadow_lift_ansi"));
			require(lift != nullptr, "no shadow lift box");
			lift->setValue(0.4);
			saveVpv(dlg);
		}
		const QString saved = readAll(vpvPath(dir));
		require(saved.contains(QStringLiteral("led_floor: 120")), "an LED floor edit was not saved to vpv.cfg");
		require(saved.contains(QStringLiteral("led_latency_ms: 140")), "a projector response time edit was not saved to vpv.cfg");
		require(saved.contains(QStringLiteral("shadow_lift_ansi: 0.40")), "a shadow lift edit was not saved to vpv.cfg");
		require(readBytes(path) == hostBefore, "Bill's VideoProcessor.cfg must stay byte-identical");
	}

	void testFixedLoopResetFollowsTheScriptGrouping()
	{
		Vpv::RegisterConfigProviders();
		// Under Compensate the VP-V page greys the script-only rows: the Reset is there but disabled.
		{
			QTemporaryDir dir;
			ConfigEditorWindow window(writeFixture(dir, "compensate"), 0, true);
			QDialog& dlg = openVpv(window);
			auto* reset = dlg.findChild<QToolButton*>(QStringLiteral("config.led_drive.default.tick_ms.reset"));
			require(reset != nullptr, "no Reset for the fixed loop interval");
			require(!reset->isEnabled(), "the script-only fixed loop interval is not greyed under Compensate");
		}
		// Under VP's copy of the script the row is live: Reset is enabled for a stored value and removes it.
		QTemporaryDir dir;
		const QString path = writeFixture(dir, "internal_script");
		const QByteArray hostBefore = readBytes(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			auto* reset = dlg.findChild<QToolButton*>(QStringLiteral("config.led_drive.default.tick_ms.reset"));
			require(reset != nullptr && reset->isEnabled(), "the stored fixed loop interval has no enabled Reset under the script source");
			reset->click();
			require(!reset->isEnabled(), "Reset stayed enabled after removing the setting");
			saveVpv(dlg);
		}
		require(!readAll(vpvPath(dir)).contains(QStringLiteral("tick_ms")), "Reset did not remove the setting from vpv.cfg");
		require(readBytes(path) == hostBefore, "Bill's VideoProcessor.cfg must stay byte-identical");
	}

	void testSourcePickWritesTheModeToo()
	{
		Vpv::RegisterConfigProviders();
		QTemporaryDir dir;
		const QString path = writeFixture(dir);
		const QByteArray hostBefore = readBytes(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			auto* adaptive = dlg.findChild<QCheckBox*>(QStringLiteral("config.led_drive.default.adaptive_gamma"));
			require(adaptive != nullptr && !adaptive->isChecked(), "adaptive_gamma must start unchecked in fixture");
			auto* none = dlg.findChild<QAbstractButton*>(QStringLiteral("config.led_drive.default.command_source.none"));
			require(none != nullptr, "no 'No LED commands' button");
			none->click();
			QCoreApplication::processEvents();
			saveVpv(dlg);
			const QString saved = readAll(vpvPath(dir));
			require(saved.contains(QStringLiteral("command_source: none")), "the command source pick was not saved to vpv.cfg");
			require(saved.contains(QStringLiteral("mode: log_only")) && !saved.contains(QStringLiteral("mode: picture_only")),
				"adaptive_gamma unchecked with command_source=none must deterministically write mode: log_only");
			adaptive->setChecked(true);
			QCoreApplication::processEvents();
			saveVpv(dlg);
		}
		const QString savedWithAdaptive = readAll(vpvPath(dir));
		require(savedWithAdaptive.contains(QStringLiteral("command_source: none")), "command_source: none lost on adaptive_gamma save");
		require(savedWithAdaptive.contains(QStringLiteral("mode: picture_only")) && !savedWithAdaptive.contains(QStringLiteral("mode: log_only")),
			"adaptive_gamma checked with command_source=none must deterministically write mode: picture_only");
		require(readBytes(path) == hostBefore, "Bill's VideoProcessor.cfg must stay byte-identical");
	}

	void testRs232TestSurvivesARebuildAndIsJoinedOnClose()
	{
		Vpv::RegisterConfigProviders();
		auto* provider = ConfigPageHost::Find<Vpv::LedDrivePage>();
		require(provider != nullptr, "no Dynamic Drive provider");
		const int before = provider->StateCountForTesting();
		QTemporaryDir dir;
		std::atomic<bool> release(false);
		{
			ConfigEditorWindow window(writeFixture(dir), 0, true);
			QDialog& dlg = openVpv(window);
			QThread* fake = QThread::create([&release] { while (!release.load()) QThread::msleep(5); });
			// Declared after the window, so it runs first: a failed check (including before adoption)
			// must signal and join an unadopted child QThread before ~ConfigEditorWindow destroys dlg.
			struct ReleaseAndJoin
			{
				std::atomic<bool>& flag;
				QPointer<QThread> fakePtr;
				bool adopted = false;
				~ReleaseAndJoin()
				{
					flag.store(true);
					if (!adopted && fakePtr)
						fakePtr->wait(5000);
				}
			} releaseOnExit{ release, QPointer<QThread>(fake), false };
			fake->setParent(&dlg);
			fake->start();
			releaseOnExit.adopted = provider->AdoptProjectorTestThreadForTesting(&dlg, fake);
			require(releaseOnExit.adopted, "the provider does not serve this VP-V dialog");
			require(provider->ProjectorTestRunningForTesting(&dlg), "the test thread is not recorded as running");
			// A rebuild (Discard) deletes the page; the new one shows the test as still running.
			auto* discard = dlg.findChild<QPushButton*>(QStringLiteral("vpv.cancelConfiguration"));
			require(discard != nullptr, "no Discard button in VP-V dialog");
			discard->click();
			QCoreApplication::processEvents();
			auto* button = dlg.findChild<QPushButton*>(QStringLiteral("config.projector.default.connection_test"));
			require(button != nullptr && !button->isEnabled(), "the rebuilt page enables the test button while a test runs");
			auto* result = dlg.findChild<QLabel*>(QStringLiteral("config.projector.default.connection_test.result"));
			require(result != nullptr && result->text().startsWith(QStringLiteral("Testing")), "the rebuilt page does not say the test runs");
			require(provider->ProjectorTestRunningForTesting(&dlg), "a rebuild lost the running test");
			// The editor closing destroys the dialog and joins the thread (released first by the guard above).
		}
		require(provider->StateCountForTesting() == before, "the provider kept state after its editor closed");
	}

	void testStateGoesWithTheEditor()
	{
		Vpv::RegisterConfigProviders();
		auto* provider = ConfigPageHost::Find<Vpv::LedDrivePage>();
		require(provider != nullptr, "ConfigPageHost::Find<LedDrivePage>() found no provider");
		const int before = provider->StateCountForTesting();
		QTemporaryDir dir;
		const QString path = writeFixture(dir);
		{
			ConfigEditorWindow window(path, 0, true);
			(void)openVpv(window);
			require(provider->StateCountForTesting() == before + 1, "the provider holds no state for an open VP-V dialog");
		}
		require(provider->StateCountForTesting() == before, "the provider kept state after its editor closed");
	}

	// GEM-050: unchecking Dynamic Drive disables all visible drive controls while leaving gamma_boost + toe enabled.
	void testOnOffGreysVisibleDriveControlsExceptGammaBoost()
	{
		Vpv::RegisterConfigProviders();
		QTemporaryDir dir;
		ConfigEditorWindow window(writeFixture(dir), 0, true);
		QDialog& dlg = openVpv(window);
		auto* enabled = dlg.findChild<QCheckBox*>(QStringLiteral("config.led_drive.default.enabled"));
		require(enabled != nullptr && enabled->isChecked(), "Dynamic Drive starts enabled in fixture");
		auto* gammaBoost = dlg.findChild<QComboBox*>(QStringLiteral("config.led_drive.default.gamma_boost"));
		auto* boostKnee = dlg.findChild<QWidget*>(QStringLiteral("config.led_drive.default.gamma_boost_knee"));
		auto* boostKneeWidth = dlg.findChild<QWidget*>(QStringLiteral("config.led_drive.default.gamma_boost_knee_width"));
		require(gammaBoost != nullptr && boostKnee != nullptr && boostKneeWidth != nullptr,
			"GEM-050: gamma_boost and toe controls missing");
		const int boostIdx = gammaBoost->findData(QStringLiteral("2.4"));
		require(boostIdx >= 0, "GEM-050: gamma_boost missing '2.4' choice");
		gammaBoost->setCurrentIndex(boostIdx);
		QCoreApplication::processEvents();
		const char* const driveControlNames[] = {
			"config.led_drive.default.command_source.buttons",
			"config.led_drive.default.led_floor",
			"config.led_drive.default.led_floor_reactive",
			"config.led_drive.default.led_floor_black",
			"config.led_drive.default.highlight_tolerance_stops",
			"config.led_drive.default.compensation_eotf",
			"config.led_drive.default.led_idle_restore_s"
		};
		for (const char* name : driveControlNames)
		{
			auto* w = dlg.findChild<QWidget*>(QString::fromLatin1(name));
			require(w != nullptr && w->isEnabled(),
				(std::string("GEM-050 precondition: Dynamic Drive on must enable ") + name).c_str());
		}
		require(gammaBoost->isEnabled() && boostKnee->isEnabled() && boostKneeWidth->isEnabled(),
			"GEM-050 precondition: gamma_boost and toe controls must be enabled when gamma_boost=2.4");
		enabled->setChecked(false);
		QCoreApplication::processEvents();
		for (const char* name : driveControlNames)
		{
			auto* w = dlg.findChild<QWidget*>(QString::fromLatin1(name));
			require(w != nullptr && !w->isEnabled(),
				(std::string("GEM-050: Dynamic Drive off must disable ") + name).c_str());
		}
		// led_compensation/README.md: gamma_boost + toe apply even when Dynamic Drive is off.
		require(gammaBoost->isEnabled() && boostKnee->isEnabled() && boostKneeWidth->isEnabled(),
			"GEM-050: gamma_boost, gamma_boost_knee, and gamma_boost_knee_width remain enabled when Dynamic Drive is off");
		enabled->setChecked(true);
		QCoreApplication::processEvents();
		for (const char* name : driveControlNames)
		{
			auto* w = dlg.findChild<QWidget*>(QString::fromLatin1(name));
			require(w != nullptr && w->isEnabled(),
				(std::string("GEM-050: re-enabling Dynamic Drive must re-enable ") + name).c_str());
		}
		require(gammaBoost->isEnabled() && boostKnee->isEnabled() && boostKneeWidth->isEnabled(),
			"GEM-050: gamma_boost and toe controls stay enabled after re-enabling Dynamic Drive");
	}

	// UTF-8 hygiene: LED drive profile_file and advanced table fields must persist UTF-8 bytes
	// intact without CP1252/toLocal8Bit() corruption.
	void testLedDriveSavesUtf8WithoutLocal8BitCorruption()
	{
		Vpv::RegisterConfigProviders();
		QTemporaryDir dir;
		const QString path = writeFixture(dir);
		const QByteArray hostBefore = readBytes(path);
		const QString utf8ProfilePath = QString::fromUtf8("C:/profiles/Caf\xC3\xA9_\xE6\x97\xA5\xE6\x9C\xAC.cfg");
		const QString customCurve = QStringLiteral("0:95, 50:180, 100:255");
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			auto* profileField = dlg.findChild<QLineEdit*>(QStringLiteral("config.led_drive.default.profile_file"));
			require(profileField != nullptr, "UTF-8 test: missing config.led_drive.default.profile_file");
			profileField->setText(utf8ProfilePath);

			auto* curveField = dlg.findChild<QLineEdit*>(QStringLiteral("config.led_drive.default.curve"));
			require(curveField != nullptr, "UTF-8 test: missing config.led_drive.default.curve");
			curveField->setText(customCurve);
			QMetaObject::invokeMethod(curveField, "textEdited", Qt::DirectConnection, Q_ARG(QString, customCurve));

			QCoreApplication::processEvents();
			saveVpv(dlg);
		}
		const QByteArray rawBytes = readBytes(vpvPath(dir));
		const QByteArray expectedUtf8Bytes = QByteArray("profile_file: ") + utf8ProfilePath.toUtf8();
		require(rawBytes.contains(expectedUtf8Bytes),
			"UTF-8 test: saved vpv.cfg bytes corrupted non-ASCII profile_file path (toLocal8Bit regression)");
		const QString decoded = QString::fromUtf8(rawBytes);
		require(decoded.contains(QStringLiteral("profile_file: ") + utf8ProfilePath),
			"UTF-8 test: UTF-8 decoded saved vpv.cfg did not preserve profile_file path");
		require(decoded.contains(QStringLiteral("curve: ") + customCurve),
			"UTF-8 test: saved vpv.cfg did not preserve advanced curve edit");
		require(readBytes(path) == hostBefore, "UTF-8 test: Bill's VideoProcessor.cfg must stay byte-identical");
		// Round-trip reload: reopening the editor must show the exact UTF-8 string intact.
		{
			ConfigEditorWindow reopened(path, 0, true);
			QDialog& reopenedDlg = openVpv(reopened);
			auto* profileField = reopenedDlg.findChild<QLineEdit*>(QStringLiteral("config.led_drive.default.profile_file"));
			require(profileField != nullptr && profileField->text() == utf8ProfilePath,
				"UTF-8 test: reopened VP-V dialog did not round-trip non-ASCII UTF-8 profile_file intact");
		}
	}

	// Unit 3 (Phase 2) Red-Team adversarial test: all 5 Dynamic Drive Advanced LED groups and the Advanced projector
	// section start collapsed (!isChecked()), and expanding vpv.drive.group.tables.toggle reveals vpv.drive.group.tables.body
	// holding the 5 script tables (curve, steps_up_dark, steps_up_bright, steps_down, apl_weights).
	void testAdvancedScriptTablesAndProjectorStartCollapsed()
	{
		Vpv::RegisterConfigProviders();
		QTemporaryDir dir;
		ConfigEditorWindow window(writeFixture(dir), 0, true);
		QDialog& dlg = openVpv(window);
		QCoreApplication::processEvents();

		for (const char* group : { "tables", "highlights", "cuts", "script", "compensate" })
		{
			const QString base = QStringLiteral("vpv.drive.group.") + QString::fromLatin1(group);
			auto* toggle = dlg.findChild<QToolButton*>(base + QStringLiteral(".toggle"));
			auto* body = dlg.findChild<QWidget*>(base + QStringLiteral(".body"));
			require(toggle != nullptr && toggle->isCheckable() && !toggle->isChecked(),
				(std::string("Unit 3: Dynamic Drive advanced group toggle missing or not collapsed by default: ") + group).c_str());
			require(body != nullptr && body->isHidden(),
				(std::string("Unit 3 negative control: Dynamic Drive advanced group body must start hidden: ") + group).c_str());
		}

		auto* projToggle = dlg.findChild<QToolButton*>(QStringLiteral("config.projector.default.advanced_toggle"));
		require(projToggle != nullptr && projToggle->isCheckable() && !projToggle->isChecked(),
			"Unit 3: config.projector.default.advanced_toggle must exist and start collapsed (!isChecked())");

		// MED-3: select Dynamic Drive > Advanced so isVisibleTo(&dlg) tests the projector collapsible body directly
		// (not an unselected page/tab). Verify collapsed initially, expanded after 1st click, re-collapsed after 2nd click.
		VpvConfigEditorAccess::SelectDialogPage(dlg, QStringLiteral("Dynamic Drive"));
		auto* drivePages = dlg.findChild<QTabWidget*>(QStringLiteral("vpv.drivepage.pages"));
		auto* driveAdv = dlg.findChild<QWidget*>(QStringLiteral("vpv.drivepage.advanced"));
		require(drivePages != nullptr && driveAdv != nullptr,
			"MED-3: Dynamic Drive vpv.drivepage.pages or vpv.drivepage.advanced missing");
		drivePages->setCurrentWidget(driveAdv);
		QCoreApplication::processEvents();
		require(projToggle->isVisibleTo(&dlg),
			"MED-3: config.projector.default.advanced_toggle must be visible to dialog on Dynamic Drive > Advanced");

		auto* projBaud = dlg.findChild<QWidget*>(QStringLiteral("config.projector.default.baud"));
		auto* projFlux = dlg.findChild<QWidget*>(QStringLiteral("config.projector.default.flux_table"));
		require(projBaud != nullptr && projFlux != nullptr,
			"MED-3: projector advanced controls (baud, flux_table) missing");
		require(!projBaud->isVisibleTo(&dlg) && !projFlux->isVisibleTo(&dlg),
			"MED-3 negative control: projector advanced controls (baud, flux_table) must start hidden/collapsed (!isVisibleTo(&dlg))");

		projToggle->click();
		QCoreApplication::processEvents();
		require(projToggle->isChecked() && projBaud->isVisibleTo(&dlg) && projFlux->isVisibleTo(&dlg),
			"MED-3: clicking config.projector.default.advanced_toggle must expand projector advanced controls (isVisibleTo(&dlg))");

		projToggle->click();
		QCoreApplication::processEvents();
		require(!projToggle->isChecked() && !projBaud->isVisibleTo(&dlg) && !projFlux->isVisibleTo(&dlg),
			"MED-3 negative control: clicking config.projector.default.advanced_toggle a second time must re-collapse projector advanced controls");

		auto* tablesCard = dlg.findChild<QWidget*>(QStringLiteral("vpv.drive.group.tables"));
		auto* tablesToggle = dlg.findChild<QToolButton*>(QStringLiteral("vpv.drive.group.tables.toggle"));
		auto* tablesBody = dlg.findChild<QWidget*>(QStringLiteral("vpv.drive.group.tables.body"));
		require(tablesCard != nullptr && tablesToggle != nullptr && tablesBody != nullptr,
			"Unit 3: vpv.drive.group.tables card, toggle, or body missing");

		tablesToggle->click();
		QCoreApplication::processEvents();
		require(tablesToggle->isChecked() && !tablesBody->isHidden() && tablesBody->isVisibleTo(tablesCard),
			"Unit 3: clicking vpv.drive.group.tables.toggle must expand vpv.drive.group.tables.body");

		for (const char* key : { "curve", "steps_up_dark", "steps_up_bright", "steps_down", "apl_weights" })
		{
			auto* field = dlg.findChild<QWidget*>(QStringLiteral("config.led_drive.default.") + QString::fromLatin1(key));
			require(field != nullptr && tablesBody->isAncestorOf(field),
				(std::string("Unit 3: script table control missing from vpv.drive.group.tables.body: ") + key).c_str());
		}

		// Negative control: clicking toggle a second time collapses the body again.
		tablesToggle->click();
		QCoreApplication::processEvents();
		require(!tablesToggle->isChecked() && tablesBody->isHidden(),
			"Unit 3 negative control: clicking vpv.drive.group.tables.toggle again must re-collapse the body");
	}
}

int RunLedDrivePageTests(const std::function<int(const char*, const std::function<void()>&)>& run,
	const std::function<void(bool, const char*)>& requireHelper, const std::function<void(ConfigEditorWindow&)>& saveHelper)
{
	g_require = requireHelper;
	g_save = saveHelper;
	int failures = 0;
	failures += run("LedDrivePageTests: Dynamic Drive is a sub-page before Calibration", testDynamicDriveIsASubPageBeforeCalibration);
	failures += run("LedDrivePageTests: the VP-V group closes Bill's navigation list", testVpvGroupClosesBillsNavigationList);
	failures += run("LedDrivePageTests: controls keep names and show stored values", testControlsKeepNamesAndShowStoredValues);
	failures += run("LedDrivePageTests: edits reach the file", testEditsReachTheFile);
	failures += run("LedDrivePageTests: the fixed-loop Reset follows the script grouping", testFixedLoopResetFollowsTheScriptGrouping);
	failures += run("LedDrivePageTests: a source pick writes the mode too", testSourcePickWritesTheModeToo);
	failures += run("LedDrivePageTests: an RS-232 test survives a rebuild and is joined on close", testRs232TestSurvivesARebuildAndIsJoinedOnClose);
	failures += run("LedDrivePageTests: state goes with the editor", testStateGoesWithTheEditor);
	failures += run("LedDrivePageTests: Dynamic Drive off greys visible drive controls except gamma_boost", testOnOffGreysVisibleDriveControlsExceptGammaBoost);
	failures += run("LedDrivePageTests: saves UTF-8 profile_file without toLocal8Bit corruption", testLedDriveSavesUtf8WithoutLocal8BitCorruption);
	failures += run("LedDrivePageTests: Unit 3 advanced script tables and projector start collapsed", testAdvancedScriptTablesAndProjectorStartCollapsed);
	return failures;
}
