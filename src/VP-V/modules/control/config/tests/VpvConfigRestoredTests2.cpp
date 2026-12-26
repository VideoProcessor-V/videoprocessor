// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-CONFIG H1, part 2 (the target table of all 58 restored tests is at the top of VpvConfigRestoredTests.cpp):
// queue, Dynamic Drive, General / start-up, editor lifecycle, Bill-window hook and coverage tests, plus the
// P-CONFIG guards: S06 N10 (the runner's Bill test list equals Bill's own main()), the restored-test count, the
// H3 one-control / no-VP-V-key-on-Bill's-window guard and the D11 load migration of the removed retired values.
//
// API assumed (the spec leaves the exact name open; the integrator reconciles them with blue):
// - A1 prompts in test mode: the VP-V dialog shows its prompts (changed-on-disk, unsaved edits) in a test-mode
//   editor when the dialog's dynamic property "vpvPromptsForTesting" is true (Bill's own setPromptsForTesting is
//   gone; the dialog is VP-V's).
// - A2 the D11 one-time migration notice is a QLabel inside the VP-V dialog whose text names the profile, the key,
//   the old and the new value (e.g. vpv.configurationStatus or a dedicated vpv.* notice label); "exactly once"
//   counts the dialog labels showing it.
// - A3 the D11 backup uses the existing load-migration backup name vpv.cfg.before-config-migration.*.bak.
// - A4 the external-change backup of an Overwrite is vpv.cfg.before-overwrite.*.bak (the old VideoProcessor.cfg
//   name, applied to the VP-V document).

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include "VpvRestoredTestSupport.h"

#include <VP-V/modules/control/config/config_pages/VpvConfigPages.h>
#include <VP-V/modules/control/config/config_pages/VpvQueueRows.h>   // CFB-LAT: QueueFallback
#include <VP-V/modules/control/config/config_pages/VpvSection.h>
#include <VP-V/modules/control/config/config_pages/VpvTierTable.generated.h>
#include <VP-V/modules/control/config/VpvStartupSchema.h>
#include <VP-V/core/DelayBudgetLadder.h>   // CFB-LAT: the standard delay and its plan
#include <VP-V/modules/drive/led_compensation/LedDriveConfig.h>
#include <VP-V/modules/colour/appearance/AmbientConfig.h>
#include <VP-V/modules/output/calibration_lut/calibration/CalibrationConfig.h>
#include <ConfigEditorCore.h>
#include <ConfigurationRpcProtocol.h>
#include <MainConfigSchema.h>
#include <QueueConfiguration.h>
#include <RendererProfileConfig.h>
#include <ToneMappingTuning.h>

#include <QCheckBox>
#include <QDoubleSpinBox>
#include <QInputDialog>
#include <QRadioButton>
#include <QRegularExpression>
#include <QSet>
#include <QSpinBox>
#include <QStackedWidget>
#include <QStandardItemModel>
#include <QTabWidget>
#include <QToolButton>

#include <algorithm>
#include <iostream>
#include <array>
#include <atomic>
#include <cmath>
#include <map>
#include <memory>
#include <regex>
#include <set>
#include <string>
#include <thread>
#include <vector>

std::vector<std::string> VpvBillConfigTestNames();   // VpvConfigTestsMain.cpp: the runner's Bill list + its special names

namespace
{
	using namespace VpvRestored;

	QListWidget* billQueueProfiles(ConfigEditorWindow& window)
	{
		window.selectPage(static_cast<int>(Vpv::ConfigPageDirectory::BillPageNames().indexOf(QStringLiteral("Queue"))));
		QCoreApplication::processEvents();
		return requireControl<QListWidget>(window, QStringLiteral("config.queue.profiles"));
	}

	QByteArray sectionBlock(const QByteArray& text, const QByteArray& header)
	{
		const int at = text.toLower().indexOf(header.toLower());
		if (at < 0)
			return QByteArray();
		const int next = text.indexOf("\n[", at + 1);
		return next < 0 ? text.mid(at) : text.mid(at, next - at + 1);
	}

	bool ownedByBillsWindow(ConfigEditorWindow& window, const QString& name)
	{
		for (QObject* object : window.findChildren<QObject*>(name))
		{
			QObject* p = object;
			while (p && !qobject_cast<QDialog*>(p) && p != &window)
				p = p->parent();
			if (p == &window)
				return true;
		}
		return false;
	}

	void selectDialogPage(QDialog& dlg, const char* name)
	{
		VpvConfigEditorAccess::SelectDialogPage(dlg, QString::fromLatin1(name));
		QCoreApplication::processEvents();
	}

	// ---- queue (#1 #5 #7 #39 #43 #44 #45 #46) ---------------------------------------------------------------------

	void testBillQueueControlsAreGreyedWhereVpvOwnsThem()
	{
		const QString pointer = QStringLiteral("Set on the VP-V page");
		{
			QTemporaryDir dir;
			const QString path = writeSplit(dir, "[vprenderer.First]\nquality: high\n"
				"[queue.Normal]\nqueue_size: 32\ntarget_frames: 5\ntarget_latency_ms: 200\n");
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			require(selectSection(billQueueProfiles(window), QStringLiteral("queue.normal")), "Normal missing");
			auto* billLook = requireControl<QSpinBox>(window, QStringLiteral("config.queue.active_picture_lookahead_frames"));
			auto* target = requireControl<QSpinBox>(window, QStringLiteral("config.queue.target_frames"));
			auto* vpvLook = requireControl<QSpinBox>(dlg, QStringLiteral("config.queue.active_picture_lookahead_frames.vpv"));
			auto* delay = requireControl<QSpinBox>(dlg, QStringLiteral("config.queue.target_latency_ms"));
			require(!billLook->isEnabled() && billLook->toolTip().contains(pointer), "VP-V: Bill's look-ahead is not greyed with the pointer");
			require(vpvLook->isEnabled() && delay->isEnabled(), "VP-V: VP-V's own controls are greyed");
			require(!target->isEnabled() && target->toolTip().contains(pointer), "VP-V: Target frames is not greyed while the delay is on");
			delay->setValue(0);
			QCoreApplication::processEvents();
			require(target->isEnabled() && !target->toolTip().contains(pointer), "VP-V: Target frames stays greyed with the delay off");
			delay->setValue(150);
			QCoreApplication::processEvents();
			require(!target->isEnabled(), "VP-V: Target frames is not greyed again when the delay is set");
		}
		{
			// An inherited delay (set on the default queue, absent here) greys Target frames too.
			QTemporaryDir dir;
			const QString path = writeSplit(dir, "[vprenderer.First]\nquality: high\n[queue]\ntarget_latency_ms: 200\n"
				"[queue.Normal]\nqueue_size: 32\n");
			ConfigEditorWindow window(path, 0, true);
			require(selectSection(billQueueProfiles(window), QStringLiteral("queue.normal")), "Normal missing");
			require(!requireControl<QSpinBox>(window, QStringLiteral("config.queue.target_frames"))->isEnabled(),
				"VP-V: Target frames is not greyed for an inherited delay");
		}
		{
			QTemporaryDir dir;
			const QString path = writeSplit(dir, "[vpv]\npipeline_original_pathway: on\n[vprenderer.First]\nquality: high\n"
				"[queue.Normal]\nqueue_size: 32\ntarget_frames: 5\ntarget_latency_ms: 200\n");
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			require(selectSection(billQueueProfiles(window), QStringLiteral("queue.normal")), "Normal missing");
			require(requireControl<QSpinBox>(window, QStringLiteral("config.queue.active_picture_lookahead_frames"))->isEnabled() &&
				requireControl<QSpinBox>(window, QStringLiteral("config.queue.target_frames"))->isEnabled(),
				"Original: Bill's controls are greyed");
			require(!requireControl<QSpinBox>(dlg, QStringLiteral("config.queue.active_picture_lookahead_frames.vpv"))->isEnabled(),
				"Original: VP-V's look-ahead is not greyed");
		}
	}

	void testOriginalQueuePageAndPresetsAreBills()
	{
		// Original pathway: Bill's queue controls are his (live, no VP-V pointer); his presets match his own values and
		// neither file gains a VP-V queue key.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vpv]\npipeline_original_pathway: on\n[vprenderer.First]\nquality: high\n"
			"[queue.Normal]\nqueue_size: 32\ntarget_frames: 5\n");
		const QString vpv = vpvPathFor(path);
		const QByteArray vpvBefore = readBytes(vpv);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		require(selectSection(billQueueProfiles(window), QStringLiteral("queue.normal")), "Normal missing");
		auto* policy = requireControl<QComboBox>(window, QStringLiteral("config.queue.policy_preset"));
		auto* target = requireControl<QSpinBox>(window, QStringLiteral("config.queue.target_frames"));
		auto* billLook = requireControl<QSpinBox>(window, QStringLiteral("config.queue.active_picture_lookahead_frames"));
		require(billLook->isEnabled() && target->isEnabled() && !billLook->toolTip().contains(QStringLiteral("VP-V page")),
			"Original: Bill's look-ahead or Target frames is greyed");
		for (const char* id : { "low_latency", "balanced", "reliable" })
		{
			const int index = policy->findData(QString::fromLatin1(id));
			require(index >= 0, (std::string("Bill's preset is missing: ") + id).c_str());
			policy->setCurrentIndex(index);
			QCoreApplication::processEvents();
			require(policy->currentData().toString() == QString::fromLatin1(id), "Original: the preset does not match its own values");
			require(billLook->isEnabled() && target->isEnabled(), "Original: a preset greyed Bill's controls");
			saveBill(window);
			const QByteArray saved = readText(path);
			require(!saved.contains("target_latency_ms") && !saved.contains("low_latency_path"),
				"Original: a preset wrote a VP-V queue key to VideoProcessor.cfg");
			require(vpvApply(dlg)->isEnabled() == false && readBytes(vpv) == vpvBefore,
				"Original: a Bill preset changed the VP-V document or vpv.cfg");
		}
	}

	void testActivePictureLookaheadIsAutomaticWhenAbsent()
	{
		// Owner decision 2026-10-17: absent = automatic (follows the queue); an explicit value, including 0, overrides.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer.First]\nquality: high\n[queue.Normal]\nqueue_size: 32\ntarget_frames: 5\n"
			"[queue.Other]\nqueue_size: 16\ntarget_frames: 4\nactive_picture_lookahead_frames: 3\n");
		const QString vpv = vpvPathFor(path);
		const QByteArray hostBefore = readBytes(path);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		QListWidget* profiles = billQueueProfiles(window);
		auto* spin = requireControl<QSpinBox>(dlg, QStringLiteral("config.queue.active_picture_lookahead_frames.vpv"));
		require(spin->toolTip().contains(QStringLiteral("(Key: active_picture_lookahead_frames.)")) &&
			spin->toolTip().contains(QStringLiteral("min(target frames - 1, queue size - 1, 8)")) &&
			spin->toolTip().contains(QStringLiteral("low-latency profile uses 0")), "the tooltip does not state the automatic rule and key");
		require(selectSection(profiles, QStringLiteral("queue.normal")) && spin->value() == spin->minimum() &&
			spin->text() == QStringLiteral("Auto"), "an absent key does not show Auto");
		const auto normalBlock = [&vpv]() { return sectionBlock(readText(vpv), "[queue.Normal]"); };
		spin->setValue(0);
		QCoreApplication::processEvents();
		saveVpv(dlg);
		require(normalBlock().contains("active_picture_lookahead_frames: 0"), "an explicit 0 is not saved");
		spin->setValue(6);
		QCoreApplication::processEvents();
		saveVpv(dlg);
		require(normalBlock().contains("active_picture_lookahead_frames: 6"), "an explicit value does not round-trip");
		spin->setValue(spin->minimum());
		QCoreApplication::processEvents();
		saveVpv(dlg);
		require(!normalBlock().contains("active_picture_lookahead_frames"), "returning to Auto did not remove the key");
		spin->setValue(5);
		QCoreApplication::processEvents();
		auto* policy = requireControl<QComboBox>(window, QStringLiteral("config.queue.policy_preset"));
		policy->setCurrentIndex(policy->findData(QStringLiteral("reliable")));
		QCoreApplication::processEvents();
		require(spin->value() == spin->minimum(), "a preset left an explicit look-ahead");
		saveVpv(dlg);
		require(!normalBlock().contains("active_picture_lookahead_frames"), "the preset wrote or kept the key in vpv.cfg");
		require(readBytes(path) == hostBefore, "a VP-V look-ahead save changed VideoProcessor.cfg");
	}

	void testPathwayFlipRefreshesTheQueuePage()
	{
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer.First]\nquality: high\n[queue.Normal]\nqueue_size: 2\nlead_frames: 0\n"
			"target_frames: 1\nstartup_preroll_frames: 0\nactive_picture_lookahead_frames: 0\nreset_after_render_restart_seconds: 5\n"
			"reset_queue_too_large_percent: 75\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		require(selectSection(billQueueProfiles(window), QStringLiteral("queue.normal")), "Normal missing");
		auto* billLook = requireControl<QSpinBox>(window, QStringLiteral("config.queue.active_picture_lookahead_frames"));
		auto* vpvLook = requireControl<QSpinBox>(dlg, QStringLiteral("config.queue.active_picture_lookahead_frames.vpv"));
		auto* policy = requireControl<QComboBox>(window, QStringLiteral("config.queue.policy_preset"));
		auto* pathway = requireControl<QComboBox>(dlg, Vpv::ObjectName(QStringLiteral("pathway")));
		require(!billLook->isEnabled() && vpvLook->isEnabled() && policy->currentData().toString().isEmpty(),
			"VP-V start state: Bill's look-ahead greyed, VP-V's on, no preset matches 2/0/1 at 75");
		pathway->setCurrentIndex(pathway->findData(QStringLiteral("on")));
		QCoreApplication::processEvents();
		require(billLook->isEnabled() && !vpvLook->isEnabled() && policy->currentData().toString() == QStringLiteral("low_latency"),
			"The flip to Original did not refresh the grey state and the preset match");
		pathway->setCurrentIndex(pathway->findData(QStringLiteral("off")));
		QCoreApplication::processEvents();
		require(!billLook->isEnabled() && vpvLook->isEnabled() && policy->currentData().toString().isEmpty(),
			"The flip back to VP-V did not refresh the grey state and the preset match");
	}

	void testQueueFrameRateRuleIsAPlainControl()
	{
		// The VP-V frame-rate rule of a queue (a VP-V rule override in vpv.cfg): the switch shows and writes it; a custom
		// formula is left alone with a note; switching it off removes it.
		QTemporaryDir dir;
		const QString path = writePair(dir, "[vprenderer.First]\nquality: high\n[queue.Normal]\nqueue_size: 32\ntarget_frames: 3\n"
			"[queue.Low_Latency]\nqueue_size: 1\ntarget_frames: 1\n[queue.Hdr]\nqueue_size: 8\n",
			"[queue.Low_Latency]\nwhen: ${cadence} > 59\n[queue.Hdr]\nwhen: ${eotf} == \"HDR\"\n");
		const QString vpv = vpvPathFor(path);
		const QByteArray hostBefore = readBytes(path);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		auto* profiles = requireControl<QListWidget>(dlg, QStringLiteral("vpv.profileUse.queue.profiles"));
		auto* rateRule = requireControl<QCheckBox>(dlg, QStringLiteral("config.queue.rate_rule"));
		auto* rateFps = requireControl<QDoubleSpinBox>(dlg, QStringLiteral("config.queue.rate_rule_fps"));
		require(selectSection(profiles, QStringLiteral("queue.low_latency")), "Low_Latency missing");
		require(rateRule->isChecked() && std::abs(rateFps->value() - 59.0) < 1e-9, "The above-59 rule does not show as the frame-rate switch");
		rateFps->setValue(50.0);
		QCoreApplication::processEvents();
		require(selectSection(profiles, QStringLiteral("queue.normal")), "Normal missing");
		require(!rateRule->isChecked() && rateRule->isEnabled(), "A queue without a rule shows the switch off");
		require(selectSection(profiles, QStringLiteral("queue.hdr")), "Hdr missing");
		require(!rateRule->isChecked() && !rateRule->isEnabled(), "A custom formula is not left alone by the frame-rate switch");
		require(!requireControl<QLabel>(dlg, QStringLiteral("config.queue.rate_rule_note"))->isHidden(),
			"A custom formula does not explain why the switch is off");
		saveVpv(dlg);
		QByteArray saved = readText(vpv);
		require(saved.contains("when: ${cadence} > 50"), "The new frame-rate rule was not saved to vpv.cfg");
		require(saved.contains("when: ${eotf} == \"HDR\""), "The custom rule was changed");
		require(selectSection(profiles, QStringLiteral("queue.low_latency")), "Low_Latency missing");
		rateRule->setChecked(false);
		QCoreApplication::processEvents();
		saveVpv(dlg);
		saved = readText(vpv);
		require(!saved.contains("${cadence} >"), "Switching the frame-rate rule off did not remove it");
		require(readBytes(path) == hostBefore, "the VP-V rule edits changed VideoProcessor.cfg");
	}

	void testQueueTargetByFramesOrTime()
	{
		// Owner 2026-10-16: the queue target is by frames or by time; by frames writes the time off, by time a delay.
		// CFB-LAT: an unset delay is now the standard (By time), so the frames queue states its Off explicitly.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[queue.Normal]\nqueue_size: 32\ntarget_frames: 5\ntarget_latency_ms: 0\n"
			"[queue.Timed]\nqueue_size: 16\ntarget_latency_ms: 300\n");
		const QString vpv = vpvPathFor(path);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		auto* profiles = requireControl<QListWidget>(dlg, QStringLiteral("config.queue.profiles"));
		auto* byFrames = requireControl<QRadioButton>(dlg, QStringLiteral("config.queue.target_mode.frames"));
		auto* byTime = requireControl<QRadioButton>(dlg, QStringLiteral("config.queue.target_mode.time"));
		auto* latency = requireControl<QSpinBox>(dlg, QStringLiteral("config.queue.target_latency_ms"));
		require(selectSection(profiles, QStringLiteral("queue.normal")), "Normal missing");
		require(byFrames->isChecked() && !byTime->isChecked(), "a frames queue is not shown as By frames");
		require(selectSection(profiles, QStringLiteral("queue.timed")), "Timed missing");
		require(byTime->isChecked() && latency->value() == 300, "a timed queue is not shown as By time with its delay");
		byFrames->click();
		QCoreApplication::processEvents();
		require(latency->value() == 0 && !byTime->isChecked(), "By frames did not switch the time off");
		byTime->click();
		QCoreApplication::processEvents();
		// CFB-LAT: By time from Off starts at the standard delay (DelayBudget::Inputs().budgetMs), not 200 ms.
		require(latency->value() == static_cast<int>(std::lround(DelayBudget::Inputs().budgetMs)), "By time did not start at the standard delay");
		saveVpv(dlg);
		const QByteArray startSaved = "target_latency_ms: " + QByteArray::number(static_cast<int>(std::lround(DelayBudget::Inputs().budgetMs)));
		require(sectionBlock(readText(vpv), "[queue.Timed]").contains(startSaved), "the time target (the standard) not saved");
	}

	void testQueueTargetDelayIsOnTheQueuePage()
	{
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer.First]\nquality: high\n"
			"[queue.Normal]\nqueue_size: 32\ntarget_frames: 3\ntarget_latency_ms: 120\n"
			"[queue.Low_Latency]\nwhen: ${source_rate} > 59\nqueue_size: 1\ntarget_frames: 1\n");
		const QString vpv = vpvPathFor(path);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		QListWidget* profiles = billQueueProfiles(window);
		auto* delay = requireControl<QSpinBox>(dlg, QStringLiteral("config.queue.target_latency_ms"));
		auto* note = requireControl<QLabel>(dlg, QStringLiteral("config.queue.target_latency_note"));
		require(selectSection(profiles, QStringLiteral("queue.normal")), "Normal missing");
		require(delay->value() == 120, "The saved delay is not shown");
		require(note->text().contains(QStringLiteral("24p 3 frames (125 ms)")) && note->text().contains(QStringLiteral("60p 8 frames (133 ms)")),
			"The note does not show the real delay in whole frames");
		require(selectSection(profiles, QStringLiteral("queue.low_latency")), "Low_Latency missing");
		require(delay->value() == 0 && delay->text() == QStringLiteral("Off"), "A queue without a delay does not show Off");
		require(note->text().startsWith(QStringLiteral("Off")), "The Off note is missing");
		require(selectSection(profiles, QStringLiteral("queue.normal")), "Normal missing");
		delay->setValue(200);
		QCoreApplication::processEvents();
		require(note->text().contains(QStringLiteral("24p 5 frames (209 ms)")), "The note does not follow the value");
		saveVpv(dlg);
		require(sectionBlock(readText(vpv), "[queue.Normal]").contains("target_latency_ms: 200"), "The new delay was not saved");
		// F72: a buffering preset leaves the queue's target delay as it was (200 ms).
		auto* policy = requireControl<QComboBox>(window, QStringLiteral("config.queue.policy_preset"));
		policy->setCurrentIndex(policy->findData(QStringLiteral("reliable")));
		QCoreApplication::processEvents();
		require(delay->value() == 200 && note->text().contains(QStringLiteral("24p 5 frames (209 ms)")),
			"F72: a preset must leave the queue's target delay as it was (200 ms)");
		require(policy->currentData().toString() == QStringLiteral("reliable"), "The preset did not stick");
		saveVpv(dlg);
		require(sectionBlock(readText(vpv), "[queue.Normal]").contains("target_latency_ms: 200"),
			"F72: saving after a preset must keep target_latency_ms: 200 in vpv.cfg");
	}

	void testQueueUseModeAndLowLatencyPath()
	{
		// Owner 2026-10-16: when a queue is used - Off / By rules / 50 Hz and faster - and its low-latency path.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[queue.Normal]\nqueue_size: 32\ntarget_frames: 5\n[queue.Game]\nqueue_size: 2\ntarget_frames: 1\n");
		const QString vpv = vpvPathFor(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			auto* useProfiles = requireControl<QListWidget>(dlg, QStringLiteral("vpv.profileUse.queue.profiles"));
			require(selectSection(useProfiles, QStringLiteral("queue.game")), "Game missing");
			auto* off = requireControl<QRadioButton>(dlg, QStringLiteral("config.queue.use_mode.off"));
			auto* rules = requireControl<QRadioButton>(dlg, QStringLiteral("config.queue.use_mode.rules"));
			auto* rate = requireControl<QRadioButton>(dlg, QStringLiteral("config.queue.use_mode.rate5060"));
			require(off->isChecked(), "a queue without a rule is not shown as Off");
			rate->click();
			QCoreApplication::processEvents();
			require(rate->isChecked() && !off->isChecked(), "50/60 Hz not selected");
			rules->click();
			QCoreApplication::processEvents();
			require(rules->isChecked(), "By rules not selected");
			rate->click();
			QCoreApplication::processEvents();
			require(selectSection(requireControl<QListWidget>(dlg, QStringLiteral("config.queue.profiles")), QStringLiteral("queue.game")),
				"Game missing from the queue card");
			selectComboData(requireControl<QComboBox>(dlg, QStringLiteral("config.queue.low_latency_path")), QStringLiteral("on"));
			saveVpv(dlg);
		}
		const QByteArray game = sectionBlock(readText(vpv), "[queue.Game]");
		require(game.contains("${cadence} >= 49"), ("the video-rate rule not saved: " + game).constData());
		require(!game.contains("49-61"), "the fixed 49-61 band written");
		require(game.contains("low_latency_path: on"), "low_latency_path not saved");
		writeBytes(vpv, "[queue.Game]\nwhen: ${cadence} == 49-61\n");
		ConfigEditorWindow reopened(path, 0, true);
		QDialog& again = openVpv(reopened);
		require(selectSection(requireControl<QListWidget>(again, QStringLiteral("vpv.profileUse.queue.profiles")), QStringLiteral("queue.game")),
			"Game missing after reopening");
		require(requireControl<QRadioButton>(again, QStringLiteral("config.queue.use_mode.rate5060"))->isChecked(),
			"a saved 49-61 rule is not shown as the rate button");
		require(!requireControl<QRadioButton>(again, QStringLiteral("config.queue.use_mode.rules"))->isChecked(),
			"a saved 49-61 rule is shown as By rules");
	}

	// ---- CFB-LAT (cf-b-spec.md Job 1): the VP-V default delay is the decided standard ----------------------------
	// Standard = DelayBudget::Inputs().budgetMs (the 250 ms tier, full strength); AVR-safe = 4/5 of it (a ceiling).
	// Old code (953515e85): QueueFallback gives "0", so an unset Target delay shows Off, By frames, Bill's Target
	// frames live and the Input tab card "Not set".

	int cfbStandardDelayMs() { return static_cast<int>(std::lround(DelayBudget::Inputs().budgetMs)); }
	int cfbAvrSafeDelayMs() { return static_cast<int>(std::lround((4.0 / 5.0) * DelayBudget::Inputs().budgetMs)); }

	// The per-rate rows of the VP-V Input tab's delay card: the rate as printed (3 decimals) -> its queued frames.
	std::map<QString, int> delayCardFrames(const QString& html)
	{
		std::map<QString, int> rows;
		const QRegularExpression row(QStringLiteral("<tr><td>([0-9.]+)p</td><td[^>]*>(\\d+)</td>"));
		for (auto it = row.globalMatch(html); it.hasNext();)
		{
			const QRegularExpressionMatch m = it.next();
			rows[m.captured(1)] = m.captured(2).toInt();
		}
		return rows;
	}

	void testCfbLatVpvTargetDelayShowsTheStandardWhenUnset()
	{
		const int standard = cfbStandardDelayMs();
		const int avrSafe = cfbAvrSafeDelayMs();
		require(standard > 0 && avrSafe > 0 && avrSafe < standard, "the derived standard / AVR-safe delays are not ordered");
		require(Vpv::QueueFallback(false, QStringLiteral("target_latency_ms")).toInt() == standard,
			("VP-V: the Target delay fallback is not the standard: " + S(Vpv::QueueFallback(false, QStringLiteral("target_latency_ms")))).c_str());
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer.First]\nquality: high\n"
			"[queue.Normal]\nqueue_size: 32\ntarget_frames: 5\n[queue.Game]\nqueue_size: 2\ntarget_frames: 1\n"
			"[queue.Timed]\nqueue_size: 16\ntarget_latency_ms: 300\n");
		const QString vpv = vpvPathFor(path);
		const QByteArray hostBefore = readBytes(path);
		const QByteArray vpvBefore = readBytes(vpv);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		QListWidget* profiles = billQueueProfiles(window);
		auto* delay = requireControl<QSpinBox>(dlg, QStringLiteral("config.queue.target_latency_ms"));
		auto* note = requireControl<QLabel>(dlg, QStringLiteral("config.queue.target_latency_note"));
		auto* byTime = requireControl<QRadioButton>(dlg, QStringLiteral("config.queue.target_mode.time"));
		auto* target = requireControl<QSpinBox>(window, QStringLiteral("config.queue.target_frames"));
		require(selectSection(profiles, QStringLiteral("queue.normal")), "Normal missing");
		require(delay->isEnabled() && delay->value() == standard,
			("VP-V, unset: Target delay does not show the standard: " + std::to_string(delay->value())).c_str());
		require(byTime->isChecked(), "VP-V, unset: the standard delay is not shown as By time");
		require(!target->isEnabled() && target->toolTip().contains(QStringLiteral("Set on the VP-V page")),
			"VP-V, unset: Bill's Target frames is not greyed while the standard delay runs");
		// The note / tooltip states the decided values: the standard and the AVR-safe ceiling (no silent change).
		const QString stated = delay->toolTip() + QLatin1Char('\n') + note->text();
		require(stated.contains(QStringLiteral("%1 ms").arg(standard)) && stated.contains(QStringLiteral("%1 ms").arg(avrSafe)) &&
			stated.contains(QStringLiteral("AVR-safe")),
			("VP-V: the Target delay note does not state the standard and the AVR-safe value: " + S(stated)).c_str());
		const double stale = DelayBudget::BudgetForFrames(DelayBudget::kDesignDepth, DelayBudget::StandardRates());
		require(!delay->toolTip().contains(QStringLiteral("Recommended: %1 ms").arg(stale, 0, 'f', 0)),
			"VP-V: the Target delay tooltip keeps the stale 4-frame recommendation");
		// The Input tab's delay card plans the standard: its frames at every rate are DelayBudget's plan (60 Hz reference).
		const QString card = requireControl<QLabel>(dlg, Vpv::ObjectName(QStringLiteral("input.delay")))->text();
		require(card.contains(QStringLiteral("<b>%1 ms</b>").arg(standard)),
			("VP-V, unset: the Input tab delay card does not show the standard: " + S(card)).c_str());
		// The card marks the unset delay as the default and states the AVR-safe ceiling.
		require(card.contains(QStringLiteral("(default)")) && card.contains(QStringLiteral("AVR-safe: %1 ms").arg(avrSafe)),
			("VP-V, unset: the Input tab delay card lacks the (default) marker or the AVR-safe value: " + S(card)).c_str());
		const std::map<QString, int> rows = delayCardFrames(card);
		for (const double fps : { 24000.0 / 1001.0, 25.0, 30000.0 / 1001.0, 50.0, 60000.0 / 1001.0 })
		{
			const DelayBudget::Plan want = DelayBudget::Compute(DelayBudget::InputsFor(DelayBudget::Inputs().budgetMs, fps));
			const QString key = QString::number(fps, 'f', 3);
			const auto found = rows.find(key);
			require(want.feasible && found != rows.end() && found->second == want.queueFrames,
				("VP-V, unset: the delay card's frames at " + S(key) + "p are not the plan's " + std::to_string(want.queueFrames) +
					": " + S(card)).c_str());
		}
		// F72: a non-low-latency variant with its own Target frames still inherits/shows the standard delay and keeps Target frames grey;
		// an explicit Target delay value wins. (Low_Latency / low_latency_path: on showing Off is tested in testCfbLatLowLatencyQueuesShowTheDelayOff.)
		require(selectSection(profiles, QStringLiteral("queue.game")), "Game missing");
		require(delay->value() == standard, "F72: non-low-latency variant with own Target frames must show the standard delay");
		require(!target->isEnabled(), "F72: Bill's Target frames must stay grey while the standard delay runs");
		require(selectSection(profiles, QStringLiteral("queue.timed")), "Timed missing");
		require(delay->value() == 300, "control: an explicit Target delay is not shown");
		require(readBytes(path) == hostBefore && readBytes(vpv) == vpvBefore, "showing the standard wrote a file");
	}

	// CFB-LAT (reviewer MEDIUM): a queue on VP's low-latency path sends no delay budget, so with no delay of its own its
	// Target delay row shows Off (By frames, Bill's Target frames live) - for the Low_Latency name default and for an explicit
	// low_latency_path: on. A plain variant with no target of its own still shows the inherited standard; the Original
	// pathway shows Off everywhere with Bill's Target frames live. Fails on blue 602390d22: the low-latency queues show the
	// standard (QueueFallback gives it to every unset queue). On 953515e85 it fails at the plain variant (shows Off).
	void testCfbLatLowLatencyQueuesShowTheDelayOff()
	{
		const int standard = cfbStandardDelayMs();
		const QByteArray queues = "[vprenderer.First]\nquality: high\n[queue.Normal]\nqueue_size: 32\ntarget_frames: 5\n"
			"[queue.Low_Latency]\nqueue_size: 2\n[queue.Fast]\nqueue_size: 2\nlow_latency_path: on\n[queue.Plain]\nqueue_size: 8\n";
		{
			QTemporaryDir dir;
			const QString path = writeSplit(dir, queues);
			const QString vpv = vpvPathFor(path);
			const QByteArray hostBefore = readBytes(path);
			const QByteArray vpvBefore = readBytes(vpv);
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QListWidget* profiles = billQueueProfiles(window);
			auto* delay = requireControl<QSpinBox>(dlg, QStringLiteral("config.queue.target_latency_ms"));
			auto* byFrames = requireControl<QRadioButton>(dlg, QStringLiteral("config.queue.target_mode.frames"));
			auto* target = requireControl<QSpinBox>(window, QStringLiteral("config.queue.target_frames"));
			for (const char* section : { "queue.low_latency", "queue.fast" })
			{
				require(selectSection(profiles, QString::fromLatin1(section)), (std::string(section) + " missing").c_str());
				require(delay->value() == 0 && delay->text() == QStringLiteral("Off"),
					("VP-V: the low-latency queue " + std::string(section) + " shows a delay it never sends: " +
						std::to_string(delay->value())).c_str());
				require(byFrames->isChecked(), ("VP-V: the low-latency queue " + std::string(section) + " is not shown By frames").c_str());
				require(target->isEnabled(), ("VP-V: Bill's Target frames greyed on the low-latency queue " + std::string(section)).c_str());
			}
			// Control: a plain variant with no target of its own inherits the standard (fails on 953515e85: Off).
			require(selectSection(profiles, QStringLiteral("queue.plain")), "Plain missing");
			require(delay->value() == standard,
				("VP-V: a plain variant does not show the inherited standard: " + std::to_string(delay->value())).c_str());
			require(readBytes(path) == hostBefore && readBytes(vpv) == vpvBefore, "VP-V: showing the queues wrote a file");
		}
		{
			// Original (passes on every tree): Bill's queue, VP-V's delay off and Off for every queue.
			QTemporaryDir dir;
			const QString path = writeSplit(dir, QByteArray("[vpv]\npipeline_original_pathway: on\n") + queues);
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QListWidget* profiles = billQueueProfiles(window);
			auto* delay = requireControl<QSpinBox>(dlg, QStringLiteral("config.queue.target_latency_ms"));
			auto* target = requireControl<QSpinBox>(window, QStringLiteral("config.queue.target_frames"));
			for (const char* section : { "queue.normal", "queue.low_latency", "queue.fast", "queue.plain" })
			{
				require(selectSection(profiles, QString::fromLatin1(section)), (std::string(section) + " missing (Original)").c_str());
				require(!delay->isEnabled() && delay->value() == 0, ("Original: VP-V's Target delay live or set on " + std::string(section)).c_str());
				require(target->isEnabled(), ("Original: Bill's Target frames greyed on " + std::string(section)).c_str());
			}
		}
	}

	// GUARD (passes on old and new code): on the Original pathway nothing VP-V supplies a fallback and Bill's queue row
	// is his - Target frames live with his value, no pointer, VP-V's Target delay off and showing Off.
	void testCfbLatOriginalQueueRowsStayBillsWhenUnset()
	{
		for (const char* key : { "target_latency_ms", "active_picture_lookahead_frames", "low_latency_path" })
			require(Vpv::QueueFallback(true, QString::fromLatin1(key)).isEmpty(), (std::string("Original: a VP-V fallback for ") + key).c_str());
		require(Vpv::QueueFallback(false, QStringLiteral("active_picture_lookahead_frames")) == QStringLiteral("auto"),
			"control: the VP-V pathway lost its look-ahead fallback");
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vpv]\npipeline_original_pathway: on\n[vprenderer.First]\nquality: high\n"
			"[queue.Normal]\nqueue_size: 32\ntarget_frames: 5\n");
		const QString vpv = vpvPathFor(path);
		const QByteArray hostBefore = readBytes(path);
		const QByteArray vpvBefore = readBytes(vpv);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		require(selectSection(billQueueProfiles(window), QStringLiteral("queue.normal")), "Normal missing");
		auto* target = requireControl<QSpinBox>(window, QStringLiteral("config.queue.target_frames"));
		auto* billLook = requireControl<QSpinBox>(window, QStringLiteral("config.queue.active_picture_lookahead_frames"));
		auto* delay = requireControl<QSpinBox>(dlg, QStringLiteral("config.queue.target_latency_ms"));
		require(target->isEnabled() && target->value() == 5 && !target->toolTip().contains(QStringLiteral("VP-V page")),
			"Original: Bill's Target frames is not his (greyed, pointed or changed)");
		require(billLook->isEnabled() && billLook->value() == 0, "Original: Bill's look-ahead is not his 0");
		require(!delay->isEnabled() && delay->value() == 0, "Original: VP-V's Target delay is live or shows a delay");
		require(readBytes(path) == hostBefore && readBytes(vpv) == vpvBefore, "Original: opening wrote a file");
	}

	// ---- Dynamic Drive (#3 #4 #8 #15) ------------------------------------------------------------------------------

	LedDrive::LedDriveConfig readLed(const QString& vpv)
	{
		ConfigFile config;
		require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "The saved LED file did not load");
		std::string error;
		require(LedDrive::Validate(config, error), ("VP rejects the saved LED settings: " + error).c_str());
		return LedDrive::ReadLedDriveConfig(config);
	}

	void testDynamicDriveAliasSectionIsKept()
	{
		// Bug hunt 2 2026-10-17: [dynamic_drive.Default] shows its values on the Dynamic Drive page and keeps being saved
		// there - no [led_drive] section is added; a fresh file gets [led_drive.default].
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[dynamic_drive.Default]\nenabled: true\ncommand_source: compensate\nled_floor: 90\n"
			"led_btb_passthrough: false\n[projector.Default]\nprotocol: barco_ascii\nport: COM1\n");
		const QString vpv = vpvPathFor(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			selectDialogPage(dlg, "Dynamic Drive");
			require(requireControl<QCheckBox>(dlg, QStringLiteral("config.led_drive.default.enabled"))->isChecked(),
				"The [dynamic_drive] enabled value was not read");
			require(requireControl<QComboBox>(dlg, QStringLiteral("config.led_drive.default.command_source"))->currentData().toString() ==
				QStringLiteral("compensate"), "The [dynamic_drive] command source was not read");
			require(requireControl<QSpinBox>(dlg, QStringLiteral("config.led_drive.default.led_floor"))->value() == 90,
				"The [dynamic_drive] LED floor was not read");
			auto* btb = requireControl<QCheckBox>(dlg, QStringLiteral("config.led_drive.default.led_btb_passthrough"));
			require(!btb->isChecked(), "The [dynamic_drive] led_btb_passthrough was not read");
			btb->setChecked(true);
			requireControl<QSpinBox>(dlg, QStringLiteral("config.led_drive.default.led_floor"))->setValue(100);
			saveVpv(dlg);
		}
		const QByteArray saved = readText(vpv);
		require(!saved.contains("[led_drive") && saved.count("[dynamic_drive.Default]") == 1 &&
			saved.contains("led_btb_passthrough: true") && saved.contains("led_floor: 100"),
			("The edits did not stay in [dynamic_drive.Default]: " + saved).constData());
		const LedDrive::LedDriveConfig led = readLed(vpv);
		require(led.enabled && led.btbPassthrough && led.ledFloor == 100, "VP does not read the saved alias section");
		QTemporaryDir freshDir;
		const QString fresh = writeSplit(freshDir, "[projector.Default]\nprotocol: barco_ascii\nport: COM1\n");
		{
			ConfigEditorWindow window(fresh, 0, true);
			QDialog& dlg = openVpv(window);
			selectDialogPage(dlg, "Dynamic Drive");
			requireControl<QCheckBox>(dlg, QStringLiteral("config.led_drive.default.led_btb_passthrough"))->setChecked(false);
			saveVpv(dlg);
		}
		const QByteArray freshSaved = readText(vpvPathFor(fresh));
		require(freshSaved.contains("led_btb_passthrough: false") && !freshSaved.contains("dynamic_drive") &&
			freshSaved.toLower().contains("[led_drive.default]"), ("A fresh file did not get [led_drive.default]: " + freshSaved).constData());
	}

	void testLedDrivePageAndLiveSwitches()
	{
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer.First]\nquality: high\n[vprenderer.Second]\nquality: high\n"
			"[vprenderer.zoom]\nlabel: Off (whole picture)\nautomatic_crop: false\n"
			"[vprenderer.zoom.black_bars]\nlabel: Black bars removed\nautomatic_crop: true\n"
			"[shader.standard]\ntype: multi\nlabel: Off\n"
			"[shader.standard.sigma_delta]\nshader_type: custom\nlabel: Temporal sigma-delta\nglsl_file: Temporal sigma-delta.glsl\n"
			"[led_drive.Default]\nenabled: false\nmode: log_only\n[projector.Default]\nprotocol: barco_ascii\nport: COM1\n");
		const QString vpv = vpvPathFor(path);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		selectDialogPage(dlg, "Dynamic Drive");
		auto* enabled = requireControl<QCheckBox>(dlg, QStringLiteral("config.led_drive.default.enabled"));
		require(!enabled->isChecked(), "Dynamic Drive did not load as off");
		auto* mode = requireControl<QComboBox>(dlg, QStringLiteral("config.led_drive.default.command_source"));
		require(mode->currentData().toString() == QStringLiteral("none"), "The LED command source did not load from mode");
		require(!mode->isEnabled(), "The command source is offered with Dynamic Drive off");
		enabled->setChecked(true);
		require(mode->isEnabled(), "Switching Dynamic Drive on did not offer the command source");
		require(!requireControl<QCheckBox>(dlg, QStringLiteral("config.led_drive.default.lookahead"))->isVisibleTo(&dlg) &&
			!requireControl<QComboBox>(dlg, QStringLiteral("config.led_drive.default.script_pacing"))->isVisibleTo(&dlg),
			"Look-ahead or script pacing is shown with no command source");
		require(!requireControl<QSpinBox>(dlg, QStringLiteral("config.led_drive.default.led_floor"))->isVisibleTo(&dlg) &&
			!requireControl<QComboBox>(dlg, QStringLiteral("config.led_drive.default.highlight_tolerance_stops"))->isVisibleTo(&dlg),
			"Compensate's settings show with no command source");
		selectComboData(mode, QStringLiteral("internal_script"));
		if (auto* driveTabs = dlg.findChild<QTabWidget*>(Vpv::ObjectName(QStringLiteral("drivepage.pages"))))
			driveTabs->setCurrentIndex(1);
		require(requireControl<QComboBox>(dlg, QStringLiteral("config.led_drive.default.script_pacing"))->isVisibleTo(&dlg) &&
			requireControl<QSpinBox>(dlg, QStringLiteral("config.led_drive.default.script_measure_ms"))->isVisibleTo(&dlg),
			"VP's copy of the script does not show its pacing");
		auto* scriptAhead = requireControl<QCheckBox>(dlg, QStringLiteral("config.led_drive.default.script_lookahead"));
		require(scriptAhead->isVisibleTo(&dlg) && scriptAhead->isChecked(), "The script copy's look-ahead is not offered (on)");
		require(!requireControl<QCheckBox>(dlg, QStringLiteral("config.led_drive.default.lookahead"))->isVisibleTo(&dlg),
			"Compensate's look-ahead switch shows for VP's copy of the script");
		auto* boost = requireControl<QComboBox>(dlg, QStringLiteral("config.led_drive.default.gamma_boost"));
		auto* port = requireControl<QLineEdit>(dlg, QStringLiteral("config.projector.default.port"));
		require(port->text() == QStringLiteral("COM1"), "COM port did not load");
		auto* readBack = requireControl<QCheckBox>(dlg, QStringLiteral("config.projector.default.read_back"));
		require(requireControl<QPushButton>(dlg, QStringLiteral("config.projector.default.connection_test"))->isEnabled(),
			"The RS-232 connection test button is disabled");
		require(requireControl<QLabel>(dlg, QStringLiteral("config.projector.default.connection_test.result"))->text().isEmpty(),
			"The RS-232 test result is not empty before a test");
		require(!readBack->isChecked(), "Read-back did not default to off");
		auto* floor = requireControl<QSpinBox>(dlg, QStringLiteral("config.led_drive.default.led_floor"));
		auto* floorBlack = requireControl<QSpinBox>(dlg, QStringLiteral("config.led_drive.default.led_floor_black"));
		require(floor->value() == 100 && floor->minimum() == 60 && floor->maximum() == 255, "Lowest LED level is not 60-255 with the script's 100");
		require(floorBlack->value() == 60 && floorBlack->minimum() == 60, "Fade-to-black level does not default to its minimum, 60");
		floor->setValue(80);
		require(floorBlack->maximum() == 80, "The fade-to-black level may exceed the lowest LED level");
		auto* latency = requireControl<QSpinBox>(dlg, QStringLiteral("config.projector.default.led_latency_ms"));
		require(latency->value() == 80, "LED response time does not default to 80 ms");
		latency->setValue(100);
		auto* smoothing = requireControl<QCheckBox>(dlg, QStringLiteral("config.led_drive.default.adaptive_gamma"));
		require(!smoothing->isChecked() && smoothing->isEnabled(), "Adaptive gamma does not show off for an older log_only file");
		smoothing->setChecked(true);
		selectComboData(mode, QStringLiteral("compensate"));
		auto* lookahead = requireControl<QCheckBox>(dlg, QStringLiteral("config.led_drive.default.lookahead"));
		require(lookahead->isVisibleTo(&dlg) && lookahead->isEnabled() && lookahead->isChecked(), "Look-ahead is not offered (on) for Compensate");
		lookahead->setChecked(false);
		auto* shadowLift = requireControl<QDoubleSpinBox>(dlg, QStringLiteral("config.led_drive.default.shadow_lift_ansi"));
		require(shadowLift->isEnabled(), "The shadow lift is greyed with adaptive gamma on");
		smoothing->setChecked(false);
		require(!shadowLift->isEnabled(), "The shadow lift is not greyed with adaptive gamma off");
		smoothing->setChecked(true);
		selectComboData(boost, QStringLiteral("2.4"));
		port->setText(QStringLiteral("COM3"));
		readBack->setChecked(true);
		auto* experiment = requireControl<QCheckBox>(dlg, QStringLiteral("config.led_drive.default.ftb_experimental"));
		auto* method = requireControl<QComboBox>(dlg, QStringLiteral("config.led_drive.default.ftb_custom_dim"));
		require(!experiment->isChecked() && !method->isEnabled(), "The experimental fade-to-black options are not greyed out while it is off");
		experiment->setChecked(true);
		selectComboData(method, QStringLiteral("turns"));
		QCoreApplication::processEvents();
		saveVpv(dlg);
		const QByteArray saved = readText(vpv);
		for (const char* expected : { "enabled: true", "gamma_boost: 2.4", "port: COM3", "read_back: true", "led_floor: 80",
				"ftb_custom_dim: turns", "led_latency_ms: 100", "adaptive_gamma: true", "command_source: compensate", "lookahead: false" })
			require(saved.contains(expected), (std::string("Dynamic Drive setting not saved: ") + expected).c_str());
		experiment->setChecked(false);
		require(!method->isEnabled(), "Switching the experiment off did not grey out its options");
		saveVpv(dlg);
		require(readText(vpv).contains("ftb_custom_dim: off"), "Switching the experiment off was not saved");
		// Live switch (rule 32: no per-feature hook in Bill's files): the VP-V dialog's "Use in VP" button beside its profile
		// picker selects the shown renderer profile in the running VP; Bill's window gains no live switch.
		auto* picker = requireControl<QComboBox>(dlg, Vpv::ObjectName(QStringLiteral("profile")));
		auto* liveSwitch = requireControl<QPushButton>(dlg, QStringLiteral("vpv.profile.live_toggle"));
		require(picker->count() >= 2, "the VP-V profile picker does not list both renderer profiles");
		const QString first = picker->itemData(0).toString();
		const QString second = picker->itemData(1).toString();
		picker->setCurrentIndex(1);
		QCoreApplication::processEvents();
		window.setActiveProfileStatusForTesting({}, first, {}, {}, {});
		QCoreApplication::processEvents();
		require(liveSwitch->text() == QStringLiteral("Use in VP") && liveSwitch->isEnabled(),
			("An inactive renderer profile does not offer Use in VP: " + S(liveSwitch->text())).c_str());
		window.setActiveProfileStatusForTesting({}, second, {}, {}, {});
		QCoreApplication::processEvents();
		require(liveSwitch->text() == QStringLiteral("In use in VP") && !liveSwitch->isEnabled(),
			("The active renderer profile is not shown as in use: " + S(liveSwitch->text())).c_str());
		for (const char* name : { "vpv.profile.live_toggle", "config.shader.standard.live_toggle", "config.vprenderer.zoom.live_toggle",
				"config.vprenderer.live_toggle" })
			require(!ownedByBillsWindow(window, QString::fromLatin1(name)), (std::string("Bill's window gained a live switch: ") + name).c_str());
	}

	void testAdvancedLedSettingsMatchTheParser()
	{
		// Bug 8: every runtime LED key has a control whose default is the parser's.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[led_drive.Default]\nenabled: true\ncommand_source: compensate\n"
			"compensation_eotf: 2.415\ndeadband: 80\n[projector.Default]\nprotocol: barco_ascii\nport: COM1\n");
		const QString vpv = vpvPathFor(path);
		const LedDrive::LedDriveConfig defaults;
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			selectDialogPage(dlg, "Dynamic Drive");
			auto number = [&dlg](const char* key)
			{
				return requireControl<QDoubleSpinBox>(dlg, QStringLiteral("config.led_drive.default.") + QString::fromLatin1(key))->value();
			};
			require(number("tick_ms") == defaults.tickMs && number("ftb_black_ms") == defaults.ftbBlackMs &&
				number("led_ceiling") == defaults.ledCeiling && number("anti_pump_band") == defaults.antiPumpBand &&
				number("steps_up_split_apl") == defaults.stepsUpSplitApl && number("highlight_persist_ms") == defaults.highlightPersistMs &&
				number("apl_persist_ms") == defaults.aplPersistMs && number("highlight_release_ms") == defaults.highlightReleaseMs &&
				number("fade_ms") == defaults.fadeMs && number("script_highlight_code") == defaults.scriptHighlightCode,
				"An advanced LED integer default differs from the parser's");
			require(std::abs(number("knee") - defaults.knee) < 1e-9 &&
				std::abs(number("highlight_percentile") - defaults.highlightPercentile) < 1e-9 &&
				std::abs(number("highlight_area_small") - defaults.highlightAreaSmall) < 1e-9 &&
				std::abs(number("highlight_area_large") - defaults.highlightAreaLarge) < 1e-9 &&
				std::abs(number("fade_min_slope") - defaults.fadeMinSlope) < 1e-9 &&
				std::abs(number("cut_threshold") - defaults.cutThreshold) < 1e-9, "An advanced LED number default differs from the parser's");
			for (const char* key : { "early_ramp", "cut_jump", "bright_cut_dump" })
				require(requireControl<QCheckBox>(dlg, QStringLiteral("config.led_drive.default.") + QString::fromLatin1(key))->isChecked(),
					"An advanced LED switch does not show its default (on)");
			LedDrive::StepTable dark;
			LedDrive::StepTable bright;
			LedDrive::StepTable down;
			std::vector<LedDrive::CurvePoint> curve;
			double weights[3] = {};
			auto placeholder = [&dlg](const char* key)
			{
				return requireControl<QLineEdit>(dlg, QStringLiteral("config.led_drive.default.") + QString::fromLatin1(key))->placeholderText().toStdString();
			};
			require(LedDrive::ParseStepTable(placeholder("steps_up_dark"), dark) && dark.rows == defaults.stepsUpDark.rows &&
				LedDrive::ParseStepTable(placeholder("steps_up_bright"), bright) && bright.rows == defaults.stepsUpBright.rows &&
				LedDrive::ParseStepTable(placeholder("steps_down"), down) && down.rows == defaults.stepsDown.rows,
				"An advanced LED step table's shown default differs from the parser's");
			require(LedDrive::ParseCurve(placeholder("curve"), curve) && curve.size() == defaults.curve.size() &&
				LedDrive::ParseWeights(placeholder("apl_weights"), weights) && weights[0] == defaults.aplWeights[0] &&
				weights[1] == defaults.aplWeights[1] && weights[2] == defaults.aplWeights[2],
				"An advanced LED curve / weights default differs from the parser's");
			for (size_t i = 0; i < curve.size(); ++i)
				require(curve[i].apl == defaults.curve[i].apl && curve[i].level == defaults.curve[i].level, "The shown curve differs from the parser's");
			auto* gamma = requireControl<QDoubleSpinBox>(dlg, QStringLiteral("config.led_drive.default.compensation_eotf"));
			require(gamma->decimals() >= 3 && std::abs(gamma->value() - 2.415) < 1e-9, "The projector gamma was rounded");
			auto* deadband = requireControl<QDoubleSpinBox>(dlg, QStringLiteral("config.led_drive.default.deadband"));
			require(deadband->value() == 50 && deadband->property("clampedFrom").toString() == QStringLiteral("80"),
				"An out-of-range dead band is not flagged");
			require(requireControl<QLabel>(dlg, QStringLiteral("config.led_drive.default.clamped_note"))->text().contains(QStringLiteral("deadband = 80")),
				"The page does not note the clamped value");
			requireControl<QDoubleSpinBox>(dlg, QStringLiteral("config.led_drive.default.tick_ms"))->setValue(500);
			auto* steps = requireControl<QLineEdit>(dlg, QStringLiteral("config.led_drive.default.steps_down"));
			steps->setText(QStringLiteral("100:6, 50:3, 0:1"));
			emit steps->textEdited(steps->text());
			requireControl<QToolButton>(dlg, QStringLiteral("config.led_drive.default.deadband.reset"))->click();
			require(deadband->value() == defaults.deadband, "Reset did not show the default");
			auto* weightsEdit = requireControl<QLineEdit>(dlg, QStringLiteral("config.led_drive.default.apl_weights"));
			weightsEdit->setText(QStringLiteral("0.5, 0.5, 0.5"));
			emit weightsEdit->textEdited(weightsEdit->text());
			require(!requireControl<QLabel>(dlg, QStringLiteral("config.led_drive.default.apl_weights.problem"))->isHidden(),
				"An invalid weight list is not flagged");
			requireControl<QToolButton>(dlg, QStringLiteral("config.led_drive.default.apl_weights.reset"))->click();
			require(weightsEdit->text().isEmpty(), "The table reset did not clear the field");
			saveVpv(dlg);
		}
		const LedDrive::LedDriveConfig led = readLed(vpv);
		require(led.tickMs == 500 && led.deadband == defaults.deadband && led.stepsDown.rows.size() == 3 &&
			led.stepsDown.rows[0].second == 6, "VP does not read the advanced LED edits");
		const QByteArray saved = readText(vpv);
		require(!saved.contains("deadband") && !saved.contains("apl_weights") && saved.contains("compensation_eotf: 2.415"),
			("Reset did not remove the keys, or a value was rounded: " + saved).constData());
	}

	void testEveryNewLedControlReachesVp()
	{
		// Owner 2026-10-14: every new Config control does what it says - set it, Apply, and VP's own reader gets the value.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[led_drive.Default]\nenabled: false\n[projector.Default]\nport: COM1\n");
		const QString vpv = vpvPathFor(path);
		const QByteArray hostBefore = readBytes(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			selectDialogPage(dlg, "Dynamic Drive");
			requireControl<QCheckBox>(dlg, QStringLiteral("config.led_drive.default.enabled"))->setChecked(true);
			auto* source = requireControl<QComboBox>(dlg, QStringLiteral("config.led_drive.default.command_source"));
			auto* protocol = requireControl<QComboBox>(dlg, QStringLiteral("config.projector.default.protocol"));
			require(protocol->currentData().toString() == QStringLiteral("none"), "A new file's protocol does not show no projector");
			selectComboData(source, QStringLiteral("internal_script"));
			require(protocol->currentData().toString() == QStringLiteral("barco_ascii"), "Picking VP's copy of the script did not switch to Barco");
			require(requireControl<QComboBox>(dlg, QStringLiteral("config.led_drive.default.script_pacing"))->currentData().toString() ==
				QStringLiteral("script"), "Script pacing does not show the script's rhythm as the default");
			requireControl<QSpinBox>(dlg, QStringLiteral("config.led_drive.default.script_measure_ms"))->setValue(120);
			requireControl<QSpinBox>(dlg, QStringLiteral("config.led_drive.default.script_echo_ms"))->setValue(40);
			requireControl<QCheckBox>(dlg, QStringLiteral("config.led_drive.default.script_lookahead"))->setChecked(false);
			requireControl<QCheckBox>(dlg, QStringLiteral("config.led_drive.default.adaptive_gamma"))->setChecked(true);
			selectComboData(source, QStringLiteral("compensate"));
			requireControl<QCheckBox>(dlg, QStringLiteral("config.led_drive.default.lookahead"))->setChecked(false);
			requireControl<QToolButton>(dlg, QStringLiteral("config.projector.default.advanced_toggle"))->setChecked(true);
			const std::pair<const char*, double> numbers[] = { { "baud", 38400 }, { "light_min", 60 }, { "light_max", 250 },
				{ "ack_timeout_ms", 400 }, { "min_command_gap_ms", 150 }, { "max_levels_per_command", 10 }, { "burst_commands", 5 },
				{ "burst_pause_ms", 3000 } };
			for (const auto& entry : numbers)
				requireControl<QDoubleSpinBox>(dlg, QStringLiteral("config.projector.default.") + QString::fromLatin1(entry.first))->setValue(entry.second);
			requireControl<QCheckBox>(dlg, QStringLiteral("config.projector.default.echo"))->setChecked(false);
			selectComboData(requireControl<QComboBox>(dlg, QStringLiteral("config.projector.default.terminator")), QStringLiteral("literal_cr"));
			requireControl<QLineEdit>(dlg, QStringLiteral("config.projector.default.flux_table"))->setText(QStringLiteral("60:0.21,255:1"));
			requireControl<QSpinBox>(dlg, QStringLiteral("config.projector.default.led_latency_ms"))->setValue(1200);
			saveVpv(dlg);
		}
		require(readBytes(path) == hostBefore, "the LED save changed VideoProcessor.cfg");
		const LedDrive::LedDriveConfig led = readLed(vpv);
		ConfigFile config;
		require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "vpv.cfg reloads");
		const LedDrive::ProjectorConfig projector = LedDrive::ReadProjectorConfig(config);
		require(led.enabled && led.mode == LedDrive::Mode::Compensate && led.commandSource == "compensate", "VP does not read Compensate as the source");
		require(led.adaptiveGamma && !led.lookahead && led.scriptPacing && led.scriptMeasureMs == 120 && led.scriptEchoMs == 40 &&
			!led.scriptLookahead, "VP does not read adaptive gamma / look-ahead / script pacing / script look-ahead as set");
		require(projector.protocol == "barco_ascii" && projector.baud == 38400 && projector.lightMin == 60 &&
			projector.lightMax == 250 && projector.ackTimeoutMs == 400 && projector.minCommandGapMs == 150 &&
			projector.maxLevelsPerCommand == 10 && projector.burstCommands == 5 && projector.burstPauseMs == 3000,
			"VP does not read every projector number as set");
		require(!projector.echo && projector.terminator == LedDrive::Terminator::LiteralCr && projector.fluxTable.size() == 2 &&
			projector.ledLatencyMs == 1200, "VP does not read the projector switches and tables as set");
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			selectDialogPage(dlg, "Dynamic Drive");
			require(requireControl<QComboBox>(dlg, QStringLiteral("config.led_drive.default.command_source"))->currentData().toString() ==
				QStringLiteral("compensate") &&
				requireControl<QSpinBox>(dlg, QStringLiteral("config.led_drive.default.script_measure_ms"))->value() == 120 &&
				requireControl<QDoubleSpinBox>(dlg, QStringLiteral("config.projector.default.baud"))->value() == 38400 &&
				requireControl<QSpinBox>(dlg, QStringLiteral("config.projector.default.led_latency_ms"))->value() == 1200,
				"A reopened Config does not show the saved LED settings");
			auto* lightMin = requireControl<QDoubleSpinBox>(dlg, QStringLiteral("config.projector.default.light_min"));
			lightMin->setValue(lightMin->minimum());
			saveVpv(dlg);
		}
		require(!readText(vpv).contains("light_min"), "Ask the projector did not remove light_min");
	}

	// ---- General / start-up (#12 #21 #29) --------------------------------------------------------------------------

	void testDeckLinkYCbCr12Control()
	{
		// Planner 2026-10-16: [decklink] ycbcr_12bit_capture has a Config control; unset shows the default.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[general]\ncapture_device: BlackMagic DeckLink\n");
		const QString vpv = vpvPathFor(path);
		const QByteArray hostBefore = readBytes(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			auto* control = requireControl<QComboBox>(dlg, QStringLiteral("config.decklink.ycbcr_12bit_capture"));
			require(control->currentData().toString() == QStringLiteral("v210"),
				("unset is not shown as the default v210: " + S(control->currentData().toString())).c_str());
			selectComboData(control, QStringLiteral("rgb12"));
			require(vpvApply(dlg)->isEnabled(), "the edit did not enable Apply");
			saveVpv(dlg);
		}
		const QByteArray saved = readText(vpv);
		require(saved.contains("[decklink]") && saved.contains("ycbcr_12bit_capture: rgb12"), ("ycbcr_12bit_capture not saved: " + saved).constData());
		require(readBytes(path) == hostBefore, "the VP-V save changed VideoProcessor.cfg");
		ConfigEditorWindow reopened(path, 0, true);
		require(requireControl<QComboBox>(openVpv(reopened), QStringLiteral("config.decklink.ycbcr_12bit_capture"))->currentData().toString() ==
			QStringLiteral("rgb12"), "the reopened Config does not show rgb12");
	}

	void testFilePlaybackControlsValidateResetAndSave()
	{
		// VP Renderer filter (2026-10-17): [general] file_av_offset_ms and file_led_holdover_ms with the schema's ranges,
		// defaults when unset, reset to the default and saved under their keys.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[general]\nfile_av_offset_ms: -120\n[vprenderer.Cinema]\nquality: high\n");
		const QString vpv = vpvPathFor(path);
		const QByteArray hostBefore = readBytes(path);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		auto* offset = requireControl<QSpinBox>(dlg, QStringLiteral("config.general.file_av_offset_ms"));
		auto* holdover = requireControl<QSpinBox>(dlg, QStringLiteral("config.general.file_led_holdover_ms"));
		require(offset->value() == -120, "the configured picture offset is not shown");
		require(holdover->value() == MainConfigSchema::FileLedHoldoverDefaultMs, "an unset LED hold-over does not show its default");
		require(offset->minimum() == MainConfigSchema::FileAvOffsetMinMs && offset->maximum() == MainConfigSchema::FileAvOffsetMaxMs,
			"the picture offset range is not the schema's");
		require(holdover->minimum() == MainConfigSchema::FileLedHoldoverMinMs && holdover->maximum() == MainConfigSchema::FileLedHoldoverMaxMs,
			"the LED hold-over range is not the schema's");
		require(!offset->toolTip().isEmpty() && !holdover->toolTip().isEmpty(), "a file playback control has no tooltip");
		require(!readText(vpv).contains("file_led_holdover_ms"), "opening Config wrote the unset hold-over");
		offset->setValue(5000);
		require(offset->value() == MainConfigSchema::FileAvOffsetMaxMs, "the picture offset accepted a value out of range");
		holdover->setValue(1500);
		requireControl<QToolButton>(dlg, QStringLiteral("config.general.file_av_offset_ms.reset"))->click();
		require(offset->value() == MainConfigSchema::FileAvOffsetDefaultMs, "reset did not restore the default offset");
		saveVpv(dlg);
		const QByteArray saved = readText(vpv);
		require(saved.contains("file_av_offset_ms: 0") && saved.contains("file_led_holdover_ms: 1500"),
			("the file playback keys did not save: " + saved).constData());
		require(readBytes(path) == hostBefore, "the VP-V save changed VideoProcessor.cfg");
	}

	void testHunt2StartupControlsWriteParserSpellings()
	{
		// Hunt 2 (every setting has a control): DeckLink RGB packing, the DirectShow P010 conversion, the PPM correction
		// and bounded_invalid_capture_recovery have controls; unset stays unset; each edit lands, in the file VP reads the
		// key from (vpv.cfg for VP-V keys, VideoProcessor.cfg for Bill's), as a value the schema accepts.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[general]\ncapture_device: BlackMagic DeckLink\n");
		const QString vpv = vpvPathFor(path);
		struct Edit { const char* section; const char* key; const char* value; bool choice; };
		const Edit edits[] = { { "decklink", "rgb_8bit_packing", "BGRA", true }, { "decklink", "rgb_10bit_packing", "R10L", true },
			{ "decklink", "rgb_12bit_packing", "R12L", true }, { "directshow.conversion", "conversion_method", "simd", true },
			{ "directshow.conversion", "chroma_downsampling", "ADVANCED", true }, { "directshow.conversion", "min_core_count", "2", false },
			{ "directshow.conversion", "max_core_count", "4", false }, { "directshow.ppm", "ppm", "AUTO", false } };
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			require(!vpvApply(dlg)->isEnabled(), "opening Config with the new controls unset marked the VP-V dialog dirty");
			const auto controlFor = [&window, &dlg](const Edit& edit) -> QWidget*
			{
				const QString name = QStringLiteral("config.%1.%2").arg(QString::fromLatin1(edit.section), QString::fromLatin1(edit.key));
				QWidget* found = dlg.findChild<QWidget*>(name);
				if (!found)
					found = window.findChild<QWidget*>(name);
				require(found != nullptr, ("Missing control (neither the VP-V dialog nor Bill's window): " + S(name)).c_str());
				return found;
			};
			for (const Edit& edit : edits)
			{
				QWidget* w = controlFor(edit);
				if (edit.choice)
				{
					auto* combo = qobject_cast<QComboBox*>(w);
					require(combo && combo->currentData().toString().isEmpty(), (std::string(edit.key) + " does not show Not set").c_str());
					selectComboData(combo, QString::fromLatin1(edit.value));
				}
				else
				{
					auto* line = qobject_cast<QLineEdit*>(w);
					require(line && line->text().isEmpty(), (std::string(edit.key) + " is not empty for an unset key").c_str());
					line->setText(QString::fromLatin1(edit.value));
				}
			}
			auto* recovery = requireControl<QCheckBox>(dlg, QStringLiteral("config.general.bounded_invalid_capture_recovery"));
			require(recovery->isChecked(), "bounded_invalid_capture_recovery does not show its runtime default (on)");
			recovery->setChecked(false);
			QCoreApplication::processEvents();
			saveVpv(dlg);
			if (requireControl<QPushButton>(window, QStringLiteral("applyConfiguration"))->isEnabled())
				saveBill(window);
		}
		ConfigFile host;
		require(host.Load(path.toStdString(), ConfigFile::ReadPolicy::Fresh), "VideoProcessor.cfg reloads");
		ConfigFile side;
		require(side.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "vpv.cfg reloads");
		for (const Edit& edit : edits)
		{
			const bool vpvOwned = Vpv::SidecarConfig::IsVpvOwnedKey(edit.section, edit.key, edit.value);
			std::string value;
			const bool found = (vpvOwned ? side : host).TryGetString(edit.section, edit.key, value);
			require(found && value == edit.value, (std::string("not saved where VP reads it: [") + edit.section + "] " + edit.key +
				" (" + (vpvOwned ? "vpv.cfg" : "VideoProcessor.cfg") + ")").c_str());
		}
		std::string value;
		require(side.TryGetString("general", "bounded_invalid_capture_recovery", value) && value == "false",
			"bounded_invalid_capture_recovery: false not saved to vpv.cfg");
		std::string error;
		require(MainConfigSchema::Validate(host, error), ("the parser rejects VideoProcessor.cfg: " + error).c_str());
		require(Vpv::SidecarConfig::ValidateVpvConfig(side, error), ("the parser rejects vpv.cfg: " + error).c_str());
	}

	// ---- editor lifecycle (#2 #6 #35 #50 #51 #58 #27) --------------------------------------------------------------

	QComboBox* cardCombo(QDialog& dlg, const char* key)
	{
		const QRegularExpression card(QStringLiteral("^vpv\\.[^.]+\\.%1$").arg(QString::fromLatin1(key)));
		const QList<QComboBox*> found = dlg.findChildren<QComboBox*>(card);
		require(found.size() == 1, (std::string("expected one VP-V card control for ") + key).c_str());
		return found.front();
	}

	void testCancelRunsEveryLoadMigration()
	{
		// Bug 3: Cancel (Discard) reloads with the same load migrations as opening Config; it writes neither file.
		QTemporaryDir dir;
		const QString path = writePair(dir, "[general]\nrenderer: VP Renderer\n[vprenderer.Default]\nquality: high\n",
			"[vprenderer.Default]\ncnn_residual_stabilise: off\n[vprenderer]\npipeline_order: repair.encoding, scaling.rebase\n");
		const QString vpv = vpvPathFor(path);
		const QByteArray hostBefore = readBytes(path);
		const QByteArray vpvBefore = readBytes(vpv);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		auto* order = requireControl<QLineEdit>(dlg, Vpv::ObjectName(QStringLiteral("expert.pipeline_order")));
		require(vpvApply(dlg)->isEnabled(), "Opening Config did not show the pending load migrations");
		require(order->text() == QStringLiteral("repair.encoding, scaling.rebase"), "Opening Config did not fold pipeline_order into [vpv]");
		require(cardCombo(dlg, "sharp_residual_stabilise")->currentData().toString() == QStringLiteral("off"),
			"Opening Config did not migrate cnn_residual_stabilise");
		requireControl<QSpinBox>(dlg, QStringLiteral("config.general.file_av_offset_ms"))->setValue(40);
		requireControl<QPushButton>(dlg, QStringLiteral("vpv.cancelConfiguration"))->click();
		QCoreApplication::processEvents();
		order = requireControl<QLineEdit>(dlg, Vpv::ObjectName(QStringLiteral("expert.pipeline_order")));
		require(order->text() == QStringLiteral("repair.encoding, scaling.rebase"), "Cancel reloaded without the [vpv] fold");
		require(cardCombo(dlg, "sharp_residual_stabilise")->currentData().toString() == QStringLiteral("off"),
			"Cancel reloaded without the residual-stabilise migration");
		require(requireControl<QSpinBox>(dlg, QStringLiteral("config.general.file_av_offset_ms"))->value() == 0, "Cancel kept the edit");
		require(vpvApply(dlg)->isEnabled(), "Cancel lost the pending migration");
		require(readBytes(path) == hostBefore && readBytes(vpv) == vpvBefore, "Cancel wrote a file");
	}

	void testUtf8BomAndEqualsSeparator()
	{
		// Bugs 5 and 7: a UTF-8 BOM is read past and written back; '=' separates like VP's reader. VP-V's own document
		// is vpv.cfg (Bill's VideoProcessor.cfg parsing is his own and is not re-tested; a VP-V save never touches it).
		QTemporaryDir dir;
		const QString path = writePair(dir, "[general]\nrenderer: VP Renderer\n",
			"\xEF\xBB\xBF[general]\nfile_av_offset_ms = -120\n");
		const QString vpv = vpvPathFor(path);
		const QByteArray hostBefore = readBytes(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			auto* offset = requireControl<QSpinBox>(dlg, QStringLiteral("config.general.file_av_offset_ms"));
			require(offset->value() == -120, "The first section after a BOM, with '=', was not read");
			offset->setValue(40);
			saveVpv(dlg);
		}
		const QByteArray saved = readBytes(vpv);
		require(saved.startsWith("\xEF\xBB\xBF[general]") && saved.count("[general]") == 1 && saved.count("file_av_offset_ms") == 1,
			("The BOM file did not round-trip: " + saved.left(200)).constData());
		ConfigFile reread;
		std::string value;
		require(reread.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh) && reread.TryGetString("general", "file_av_offset_ms", value) &&
			value == "40", "VP's reader does not read the saved value after the BOM");
		require(readBytes(path) == hostBefore, "a VP-V save changed VideoProcessor.cfg");
	}

	void testLoadWritesNothingUnrequested()
	{
		// Bug 6: the sample opens without writing; absent keys are not written; a real migration keeps a backup.
		{
			QTemporaryDir dir;
			const QString path = dir.filePath(QStringLiteral("VideoProcessor.cfg"));
			require(QFile::copy(QString::fromStdString(repositoryRoot() + "VideoProcessor.cfg"), path), "Cannot copy the sample");
			const QByteArray sample = readBytes(path);
			std::string billText;
			std::string vpvText;
			Vpv::SidecarConfig::SplitMixedConfigText(sample.toStdString(), billText, vpvText);
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			require(readBytes(path) == sample && !QFile::exists(vpvPathFor(path)), "Opening the sample wrote a file");
			require(vpvApply(dlg)->isEnabled() == !vpvText.empty(),
				"The VP-V dialog's pending state does not match the sample's VP-V content (nothing to migrate = clean)");
		}
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[general]\nprofile_change_display_seconds: 5\nfile_av_offset_ms: 10\n"
			"[vprenderer.Cinema]\nsdr_target_nits: 100\n");
		const QString vpv = vpvPathFor(path);
		const QByteArray hostBefore = readBytes(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			require(!vpvApply(dlg)->isEnabled(), "A minimal vpv.cfg opens dirty");
			requireControl<QSpinBox>(dlg, QStringLiteral("config.general.file_av_offset_ms"))->setValue(20);
			saveVpv(dlg);
		}
		const QByteArray saved = readText(vpv);
		const QByteArray expected = "[general]\nfile_av_offset_ms: 20\n";
		require(saved == expected, ("Unrequested keys were written to vpv.cfg: " + saved).constData());
		require(filesMatching(dir, QStringLiteral("*.bak")).isEmpty(), "A plain edit made a backup");
		require(readBytes(path) == hostBefore, "A VP-V edit wrote VideoProcessor.cfg");
		const QByteArray legacy = "[vprenderer.Cinema]\ncnn_residual_stabilise: on\n";
		writeBytes(vpv, legacy);
		{
			ConfigEditorWindow window(path, 0, true);
			saveVpv(openVpv(window));
		}
		require(readText(vpv).contains("sharp_residual_stabilise: on") && !readText(vpv).contains("cnn_residual_stabilise"),
			"The migration was not saved");
		const QStringList backups = filesMatching(dir, QStringLiteral("vpv.cfg.before-config-migration.*.bak"));
		require(backups.size() == 1 && readBytes(dir.filePath(backups.front())) == legacy, "A migration did not keep a backup of the original file");
	}

	void testRevealReloadsAnOutOfBandEdit()
	{
		// Bug 2: a hidden VP-V dialog keeps its document; showing it again reloads a clean dialog whose vpv.cfg changed.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[general]\nfile_av_offset_ms: 5\n[vprenderer.Cinema]\nquality: high\n");
		const QString vpv = vpvPathFor(path);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		require(requireControl<QSpinBox>(dlg, QStringLiteral("config.general.file_av_offset_ms"))->value() == 5, "fixture");
		dlg.hide();
		writeBytes(vpv, "[general]\nfile_av_offset_ms: 9\n");
		QDialog& again = openVpv(window);
		require(&again == &dlg, "the VP-V dialog was replaced instead of revealed");
		require(requireControl<QSpinBox>(again, QStringLiteral("config.general.file_av_offset_ms"))->value() == 9,
			"A reveal did not reload the changed vpv.cfg");
		require(!vpvApply(again)->isEnabled(), "The reload left edits");
	}

	void testSaveAsksWhenTheFileChangedOnDisk()
	{
		// Bug 2: a dirty VP-V dialog whose vpv.cfg changed on disk asks Reload / Overwrite / Cancel (API assumed A1, A4).
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[general]\nfile_av_offset_ms: 5\n[vprenderer.Cinema]\nquality: high\n");
		const QString vpv = vpvPathFor(path);
		const QByteArray hostBefore = readBytes(path);
		const QByteArray external = "# hand edit\n[general]\nfile_av_offset_ms: 7\n";
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		dlg.setProperty("vpvPromptsForTesting", true);
		auto offset = [&dlg]() { return requireControl<QSpinBox>(dlg, QStringLiteral("config.general.file_av_offset_ms")); };
		offset()->setValue(3);
		writeBytes(vpv, external);
		dismissNextMessageBox(QMessageBox::Cancel);
		vpvApply(dlg)->click();
		QCoreApplication::processEvents();
		require(readBytes(vpv) == external, "Cancel overwrote the changed vpv.cfg");
		require(vpvApply(dlg)->isEnabled() && offset()->value() == 3, "Cancel lost the edit");
		dismissNextMessageBox(QMessageBox::Save);
		vpvApply(dlg)->click();
		QCoreApplication::processEvents();
		require(readText(vpv).contains("file_av_offset_ms: 3"), "Overwrite did not save the edit");
		const QStringList overwriteBackups = filesMatching(dir, QStringLiteral("vpv.cfg.before-overwrite.*.bak"));
		require(overwriteBackups.size() == 1 && readBytes(dir.filePath(overwriteBackups.front())) == external,
			"Overwrite did not keep the external edit in a .before-overwrite backup");
		require(filesMatching(dir, QStringLiteral("*.before-config-migration.*.bak")).isEmpty(), "A plain overwrite made a migration backup");
		writeBytes(vpv, external);
		offset()->setValue(2);
		dismissNextMessageBox(QMessageBox::Reset);
		vpvApply(dlg)->click();
		QCoreApplication::processEvents();
		require(readBytes(vpv) == external, "Reload wrote vpv.cfg");
		require(offset()->value() == 7, "Reload did not show the file's value");
		require(readBytes(path) == hostBefore, "the VP-V conflict handling touched VideoProcessor.cfg");
	}

	void testUnsavedEditsAskOnCloseAndExit()
	{
		// Usability (a): closing the VP-V dialog, or Bill's window that owns it, with unsaved VP-V edits asks Save /
		// Discard / Keep editing (API assumed A1).
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[general]\nfile_av_offset_ms: 5\n[vprenderer.Cinema]\nquality: high\n");
		const QString vpv = vpvPathFor(path);
		ConfigEditorWindow window(path, 0, true);
		window.show();
		QDialog& dlg = openVpv(window);
		dlg.setProperty("vpvPromptsForTesting", true);
		dlg.show();
		QCoreApplication::processEvents();
		auto offset = [&dlg]() { return requireControl<QSpinBox>(dlg, QStringLiteral("config.general.file_av_offset_ms")); };
		offset()->setValue(8);
		dismissNextMessageBox(QMessageBox::Cancel);
		dlg.close();
		QCoreApplication::processEvents();
		require(dlg.isVisible() && vpvApply(dlg)->isEnabled() && offset()->value() == 8, "Keep editing closed the VP-V dialog or lost the edit");
		dismissNextMessageBox(QMessageBox::Cancel);
		window.close();
		QCoreApplication::processEvents();
		require(window.isVisible() && dlg.isVisible(), "Keep editing on closing Config closed it with unsaved VP-V edits");
		dismissNextMessageBox(QMessageBox::Save);
		dlg.close();
		QCoreApplication::processEvents();
		require(readText(vpv).contains("file_av_offset_ms: 8"), "Save on close did not save");
		dlg.show();
		QCoreApplication::processEvents();
		offset()->setValue(4);
		dismissNextMessageBox(QMessageBox::Discard);
		dlg.close();
		QCoreApplication::processEvents();
		require(readText(vpv).contains("file_av_offset_ms: 8") && !dlg.isVisible(), "Discard on close saved or kept the dialog open");
	}

	// A minimal configuration RPC server (GetCapabilities / GetConfig) on the loopback, as Bill's suite uses.
	// TD-31: RAII WinsockGuard + UniqueSocket + closesocket-before-join + SO_RCVTIMEO so throws never leak or hang.
	struct RemoteFixture
	{
		struct WinsockGuard
		{
			bool started = false;
			WinsockGuard()
			{
				WSADATA data{};
				require(WSAStartup(MAKEWORD(2, 2), &data) == 0, "Cannot initialize the RPC fixture");
				started = true;
			}
			WinsockGuard(const WinsockGuard&) = delete;
			WinsockGuard& operator=(const WinsockGuard&) = delete;
			~WinsockGuard()
			{
				if (started)
					WSACleanup();
			}
		};
		struct UniqueSocket
		{
			SOCKET handle = INVALID_SOCKET;
			UniqueSocket() = default;
			explicit UniqueSocket(SOCKET s) : handle(s) {}
			UniqueSocket(const UniqueSocket&) = delete;
			UniqueSocket& operator=(const UniqueSocket&) = delete;
			void Close()
			{
				if (handle != INVALID_SOCKET)
				{
					closesocket(handle);
					handle = INVALID_SOCKET;
				}
			}
			~UniqueSocket() { Close(); }
		};

		// Strict LIFO destruction order: server joins (4th->1st) -> finished -> listener -> wsa.
		WinsockGuard wsa;
		UniqueSocket listener;
		quint16 port = 0;
		std::shared_ptr<std::atomic<bool>> finished = std::make_shared<std::atomic<bool>>(false);
		std::thread server;

		RemoteFixture(const std::string& path, const std::string& bytes)
		{
			listener.handle = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
			require(listener.handle != INVALID_SOCKET, "Cannot open the RPC listener");
			sockaddr_in address{};
			address.sin_family = AF_INET;
			address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			require(bind(listener.handle, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 && listen(listener.handle, 4) == 0,
				"Cannot listen for RPC requests");
			int size = sizeof(address);
			require(getsockname(listener.handle, reinterpret_cast<sockaddr*>(&address), &size) == 0, "Cannot read the RPC port");
			port = ntohs(address.sin_port);
			server = std::thread([socketHandle = listener.handle, path, bytes, done = finished] { Serve(socketHandle, path, bytes, done); });
		}

		~RemoteFixture()
		{
			finished->store(true);
			if (server.joinable())
				server.join();
			listener.Close();
		}

		static bool ReceiveExact(SOCKET socketHandle, uint8_t* bytes, size_t count)
		{
			while (count != 0)
			{
				const int received = recv(socketHandle, reinterpret_cast<char*>(bytes), static_cast<int>(count), 0);
				if (received <= 0)
					return false;
				bytes += received;
				count -= static_cast<size_t>(received);
			}
			return true;
		}

		static void Serve(SOCKET socketHandle, const std::string& path, const std::string& bytes,
			const std::shared_ptr<std::atomic<bool>>& done)
		{
			using namespace ConfigurationRpcProtocol;
			while (!done->load())
			{
				fd_set readable;
				FD_ZERO(&readable);
				FD_SET(socketHandle, &readable);
				timeval timeout{ 0, 50000 };
				if (select(0, &readable, nullptr, nullptr, &timeout) <= 0)
					continue;
				UniqueSocket client(accept(socketHandle, nullptr, nullptr));
				if (client.handle == INVALID_SOCKET)
					break;
				const DWORD recvTimeoutMs = 2000;
				setsockopt(client.handle, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&recvTimeoutMs), sizeof(recvTimeoutMs));
				std::array<uint8_t, HeaderBytes> header{};
				uint8_t compatibility[2]{};
				if (ReceiveExact(client.handle, header.data(), header.size()) && ReceiveExact(client.handle, compatibility, sizeof(compatibility)))
				{
					const uint16_t operation = Read16(header.data() + 6);
					Frame response;
					response.operation = operation | ResponseFlag;
					if (operation == static_cast<uint16_t>(Operation::GetCapabilities))
					{
						Write16(response.payload, ConfigurationCompatibilityVersion);
						WriteString(response.payload, "1.3.test");
						for (int list = 0; list < 6; ++list)
							Write32(response.payload, 0);
					}
					else if (operation == static_cast<uint16_t>(Operation::GetConfig))
					{
						WriteString(response.payload, path);
						WriteString(response.payload, bytes);
					}
					std::vector<uint8_t> wire;
					Encode(response, wire);
					size_t sent = 0;
					while (sent < wire.size())
					{
						const int count = send(client.handle, reinterpret_cast<const char*>(wire.data() + sent), static_cast<int>(wire.size() - sent), 0);
						if (count <= 0)
							break;
						sent += static_cast<size_t>(count);
					}
				}
			}
		}
	};

	void testHunt3RemoteDiscardFoldsLikeALoad()
	{
		// CFG7: Discard runs the same folds as a load. Local: the VP-V dialog's Discard re-runs the [vpv] fold. Remote: the
		// VP-V dialog edits local targets only, so a remote target leaves it read-only (nothing to fold or write).
		{
			QTemporaryDir dir;
			const QString path = writePair(dir, "[general]\nrenderer: VP Renderer\n[vprenderer.Cinema]\nquality: high\n",
				"[vprenderer]\npipeline_slots_off: repair.texture_restore\n");
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			const auto slotsOff = [&dlg]()
			{
				return requireControl<QLineEdit>(dlg, Vpv::ObjectName(QStringLiteral("expert.pipeline_slots_off")))->text();
			};
			require(slotsOff() == QStringLiteral("repair.texture_restore"), ("the load did not fold [vprenderer] into [vpv]: " + S(slotsOff())).c_str());
			requireControl<QPushButton>(dlg, QStringLiteral("vpv.cancelConfiguration"))->click();
			QCoreApplication::processEvents();
			require(slotsOff() == QStringLiteral("repair.texture_restore"), ("Discard did not fold like a load: " + S(slotsOff())).c_str());
		}
		QTemporaryDir directory;
		const QString path = directory.filePath(QStringLiteral("VideoProcessor.cfg"));
		const std::string remoteBytes = "[general]\nfullscreen: false\n[vprenderer.input]\nvideo_conversion: V210_TO_P010\n"
			"[vprenderer.Cinema]\nquality: high\n";
		writeBytes(path, QByteArray::fromStdString(remoteBytes));
		RemoteFixture fixture(path.toStdString(), remoteBytes);
		{
			ConfigEditorWindow window(path, 0, true, {}, {}, QStringLiteral("localhost"), fixture.port, QStringLiteral("TEST VP"));
			QCoreApplication::processEvents();
			QDialog& dlg = openVpv(window);
			require(requireControl<QLabel>(dlg, QStringLiteral("vpv.configurationEffectSummary"))->text().contains(QStringLiteral("Local targets only")),
				"a remote target does not say the VP-V dialog edits local targets only");
			require(!requireControl<QPushButton>(dlg, QStringLiteral("vpv.cancelConfiguration"))->isEnabled() && !vpvApply(dlg)->isEnabled(),
				"a remote target offers VP-V Discard or Apply");
		}
		require(!QFile::exists(vpvPathFor(path)), "a remote target wrote a local vpv.cfg");
	}

	// ---- Bill window + VP-V hooks (#14 #20 #30 #38 #52 #53 #54 #55) -----------------------------------------------

	QStringList enabledChoices(QComboBox* combo)
	{
		QStringList data;
		auto* model = qobject_cast<QStandardItemModel*>(combo->model());
		for (int i = 0; i < combo->count(); ++i)
			if (!combo->itemData(i).toString().isEmpty() && (!model || model->item(i)->isEnabled()))
				data << combo->itemData(i).toString();
		return data;
	}

	void testDitheringKeepsBothChoiceSets()
	{
		// Owner decision (v1.4.02 merge): keep both. In VP-V mode VP-V's own Dithering control offers VP-V's full list and
		// shows each stored value as is; Bill's control never gains a VP-V value; neither mode rewrites the other's values.
		const QStringList vpvList = { "AUTO", "blue_noise", "ordered_lut", "ordered_fixed", "white_noise",
			"error_diffusion_simple", "error_diffusion_false_fs", "error_diffusion_sierra_lite",
			"error_diffusion_floyd_steinberg", "error_diffusion_atkinson", "error_diffusion_jarvis_judice_ninke",
			"error_diffusion_stucki", "error_diffusion_burkes", "error_diffusion_sierra2", "error_diffusion_sierra3", "off" };
		const QStringList vpvOnly = { "AUTO", "ordered_lut" };
		const auto billHasNoEnabledVpvValue = [&vpvOnly](QComboBox* bills, const QString& allowedStored)
		{
			auto* model = qobject_cast<QStandardItemModel*>(bills->model());
			for (int i = 0; i < bills->count(); ++i)
			{
				const QString value = bills->itemData(i).toString();
				const bool vpvValue = vpvOnly.contains(value, Qt::CaseInsensitive) || value.startsWith(QStringLiteral("error_diffusion"));
				if (bills->itemData(i, Qt::UserRole + 41).toBool())
					return false;
				if (!vpvValue)
					continue;
				// GRANT-F7B: Bill's window may retain ONLY a stored legacy value as a disabled item shown via
				// "Saved legacy method: ..." placeholder; never as an enabled choice.
				const bool isDisabledStored = !allowedStored.isEmpty() && value.compare(allowedStored, Qt::CaseInsensitive) == 0 &&
					model && model->item(i) && !model->item(i)->isEnabled();
				if (!isDisabledStored)
					return false;
			}
			return true;
		};
		for (const char* stored : { "AUTO", "ordered_lut", "error_diffusion_stucki", "off" })
		{
			QTemporaryDir dir;
			const QString path = writeSplit(dir, QByteArray("[general]\nrenderer: VP Renderer\n[vprenderer.scaling.Default]\ndithering: ") +
				stored + "\n");
			const QByteArray hostBefore = readBytes(path);
			const QByteArray vpvBefore = readBytes(vpvPathFor(path));
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			const bool pendingAtOpen = vpvApply(dlg)->isEnabled();
			VpvConfigEditorAccess::SelectPage(window, QStringLiteral("Scaling"));
			QCoreApplication::processEvents();
			auto* dithering = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.scaling.dithering.vpv"));
			auto* billsDithering = requireControl<QComboBox>(window, QStringLiteral("config.vprenderer.scaling.dithering"));
			require(enabledChoices(dithering) == vpvList, "VP-V mode does not offer VP-V's full dithering list");
			require(dithering->currentData().toString() == QString::fromLatin1(stored),
				(std::string("VP-V mode shows another dithering value for ") + stored).c_str());
			require(vpvApply(dlg)->isEnabled() == pendingAtOpen, "Showing a VP-V dithering value changed the VP-V document");
			const QString storedQ = QString::fromLatin1(stored);
			const bool storedIsLegacy = vpvOnly.contains(storedQ, Qt::CaseInsensitive) || storedQ.startsWith(QStringLiteral("error_diffusion"));
			require(billHasNoEnabledVpvValue(billsDithering, storedIsLegacy ? storedQ : QString()),
				"Bill's Dithering control gained an enabled or non-stored VP-V value");
			// AUDIT-3-8-R2-A §5 / AUDIT-3-8-R3-B §3 granted waiver: for ordered_lut and error_diffusion_*:
			// disabled, shown as 'Saved legacy method: ...', never an enabled choice; for AUTO and off: placeholder empty.
			const bool expectsLegacyPlaceholder =
				storedQ.compare(QStringLiteral("ordered_lut"), Qt::CaseInsensitive) == 0 ||
				storedQ.startsWith(QStringLiteral("error_diffusion"));
			if (expectsLegacyPlaceholder)
			{
				require(billsDithering->currentIndex() == -1 &&
					billsDithering->placeholderText().startsWith(QStringLiteral("Saved legacy method:")),
					("Legacy dithering value must show disabled 'Saved legacy method: ...' placeholder: " + S(billsDithering->placeholderText())).c_str());
			}
			else
			{
				require(billsDithering->placeholderText().isEmpty(),
					("AUTO/off dithering value must leave Bill's placeholder empty: " + S(billsDithering->placeholderText())).c_str());
			}
			require(readBytes(path) == hostBefore && readBytes(vpvPathFor(path)) == vpvBefore, "Opening Config wrote a file");
			require(dlg.findChild<QLabel*>(QStringLiteral("config.vprenderer.scaling.dithering.vpv.auto_status")) ||
				dlg.findChild<QLabel*>(QStringLiteral("config.vprenderer.scaling.dithering.auto_status")), "The Dithering Auto status is missing");
		}
		// GRANT-F7B: when a legacy VP-V dithering method sits directly inside raw VideoProcessor.cfg (unsplit),
		// Bill's own loader shows it disabled as 'Saved legacy method: ...' without adding it as an enabled choice.
		{
			QTemporaryDir dir;
			const QString rawPath = dir.filePath(QStringLiteral("VideoProcessor.cfg"));
			QFile f(rawPath);
			require(f.open(QIODevice::WriteOnly | QIODevice::Truncate), "open raw VideoProcessor.cfg");
			f.write("[general]\nrenderer: VP Renderer\n[vprenderer.scaling.Default]\ndithering: ordered_lut\n");
			f.close();
			ConfigEditorWindow window(rawPath, 0, true);
			QDialog& dlg = openVpv(window);
			VpvConfigEditorAccess::SelectPage(window, QStringLiteral("Scaling"));
			QCoreApplication::processEvents();
			auto* billsDithering = requireControl<QComboBox>(window, QStringLiteral("config.vprenderer.scaling.dithering"));
			require(billHasNoEnabledVpvValue(billsDithering, QStringLiteral("ordered_lut")),
				"Raw legacy file must not add ordered_lut as an enabled Bill choice");
			require(billsDithering->currentIndex() == -1 &&
				billsDithering->placeholderText().startsWith(QStringLiteral("Saved legacy method:")),
				("Raw legacy VideoProcessor.cfg did not show 'Saved legacy method:': " + S(billsDithering->placeholderText())).c_str());
		}
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[general]\nrenderer: VP Renderer\n[vprenderer.scaling.Default]\ndithering: error_diffusion_stucki\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		auto* bills = requireControl<QComboBox>(window, QStringLiteral("config.vprenderer.scaling.dithering"));
		auto* vpvDithering = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.scaling.dithering.vpv"));
		auto* pathway = requireControl<QComboBox>(dlg, Vpv::ObjectName(QStringLiteral("pathway")));
		const QStringList billsBefore = enabledChoices(bills);
		pathway->setCurrentIndex(pathway->findData(QStringLiteral("on")));
		QCoreApplication::processEvents();
		require(enabledChoices(bills) == billsBefore && billHasNoEnabledVpvValue(bills, QStringLiteral("error_diffusion_stucki")) && !vpvDithering->isEnabled(),
			("The Original pathway does not leave Bill's list and grey VP-V's: " + S(enabledChoices(bills).join(QStringLiteral(",")))).c_str());
		pathway->setCurrentIndex(pathway->findData(QStringLiteral("off")));
		QCoreApplication::processEvents();
		require(enabledChoices(vpvDithering) == vpvList && vpvDithering->currentData().toString() == QStringLiteral("error_diffusion_stucki") &&
			vpvDithering->isEnabled(), "Switching back to VP-V did not keep VP-V's list and value");
	}

	QString copyDeployedFixture(QTemporaryDir& dir)
	{
		const QString path = dir.filePath(QStringLiteral("VideoProcessor.cfg"));
		require(QFile::copy(QString::fromStdString(repositoryRoot() + "test-fixtures/deployed-VideoProcessor-20260807-current.cfg"), path),
			"Cannot copy deployed configuration fixture");
		QByteArray contents = readBytes(path);
		contents.replace("\r\n", "\n");
		QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadUser | QFileDevice::WriteUser);
		writeBytes(path, contents);
		return path;
	}

	void testFailedSaveRollsBackActionDraft()
	{
		// Audit 2026-10-16 (Bill's Actions page with the VP-V hooks active): a failed save rolls back the action draft.
		QTemporaryDir directory;
		const QString path = copyDeployedFixture(directory);
		ConfigEditorWindow window(path, 0, true);
		(void)openVpv(window);
		window.selectPage(static_cast<int>(Vpv::ConfigPageDirectory::BillPageNames().indexOf(QStringLiteral("Actions"))));
		window.show();
		QCoreApplication::processEvents();
		QTimer::singleShot(0, []
		{
			for (QWidget* widget : QApplication::topLevelWidgets())
				if (auto* dialog = qobject_cast<QInputDialog*>(widget))
				{
					dialog->setTextValue(QStringLiteral("Rollback action"));
					dialog->accept();
					return;
				}
		});
		requireControl<QPushButton>(window, QStringLiteral("config.actions.add"))->click();
		QCoreApplication::processEvents();
		requireControl<QListWidget>(window, QStringLiteral("config.actions.on"))->item(0)->setCheckState(Qt::Checked);
		requireControl<QLineEdit>(window, QStringLiteral("config.actions.run"))->setText(QStringLiteral("sd"));
		QCheckBox* enabled = requireControl<QCheckBox>(window, QStringLiteral("config.actions.enabled"));
		enabled->setChecked(true);
		struct ScopedWritablePermissions
		{
			QString filePath;
			~ScopedWritablePermissions()
			{
				if (!filePath.isEmpty())
					QFile::setPermissions(filePath, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadUser | QFileDevice::WriteUser);
			}
		} writableGuard{ path };
		require(QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::ReadUser), "Cannot make the configuration read-only");
		QPushButton* apply = requireControl<QPushButton>(window, QStringLiteral("applyConfiguration"));
		require(apply->isEnabled(), "Apply was not enabled after the action edit");
		apply->click();
		QCoreApplication::processEvents();
		const QString failed = requireControl<QLabel>(window, QStringLiteral("configurationStatus"))->text();
		require(QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadUser | QFileDevice::WriteUser),
			"Cannot make the configuration writable again");
		require(!failed.startsWith(QStringLiteral("Changes saved")), "Saving over a read-only configuration unexpectedly succeeded");
		require(enabled->isChecked(), "A failed save changed the action's Enabled box");
		require(!readBytes(path).contains("Rollback action"), "A failed save wrote the configuration");
		saveBill(window);
		const QString status = requireControl<QLabel>(window, QStringLiteral("configurationStatus"))->text();
		require(status.contains(QStringLiteral("disabled draft")), "After a failed save the incomplete action was saved without being drafted again");
		require(!enabled->isChecked() && readBytes(path).contains("enabled: false"), "After a failed save the drafted action did not show as disabled");
	}

	void testHunt2SubtitleDetectionFields()
	{
		// Hunt 2 + P-CONFIG H3: subtitle_hold_ms / subtitle_near_bar_px live as single VP-V controls in the VP-V dialog
		// (vpv.input.subtitle_hold_ms / vpv.input.subtitle_near_bar_px), showing runtime defaults 250 ms / 20 px and saving to vpv.cfg.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[general]\nrenderer: VP Renderer\n[vprenderer]\nquality: high\n[vprenderer.subtitles.Classic]\ntype: classic\n");
		const QString vpv = vpvPathFor(path);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		QApplication::processEvents();
		auto* hold = requireControl<QDoubleSpinBox>(dlg, Vpv::ObjectName(QStringLiteral("input.subtitle_hold_ms")));
		auto* nearBar = requireControl<QDoubleSpinBox>(dlg, Vpv::ObjectName(QStringLiteral("input.subtitle_near_bar_px")));
		require(std::abs(hold->value() - 250.0) < 1e-9, ("hold does not show the runtime default 250: " + std::to_string(hold->value())).c_str());
		require(std::abs(nearBar->value() - 20.0) < 1e-9, ("near-bar does not show the runtime default 20: " + std::to_string(nearBar->value())).c_str());
		require(!vpvApply(dlg)->isEnabled(), "showing the subtitle detection defaults marked the VP-V editor dirty");
		hold->setValue(400.0);
		nearBar->setValue(35.0);
		QCoreApplication::processEvents();
		saveVpv(dlg);
		const QByteArray saved = readText(vpv);
		require(saved.contains("subtitle_hold_ms: 400") && saved.contains("subtitle_near_bar_px: 35"), ("subtitle detection fields not saved: " + saved).constData());
		ConfigFile parsed;
		require(parsed.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "the saved vpv.cfg does not load");
		std::string holdVal, nearVal;
		require((parsed.TryGetString("vprenderer", "subtitle_hold_ms", holdVal) ||
				parsed.TryGetString("vprenderer.Default", "subtitle_hold_ms", holdVal) ||
				parsed.TryGetString("vprenderer.profile_1", "subtitle_hold_ms", holdVal)) && holdVal == "400" &&
			(parsed.TryGetString("vprenderer", "subtitle_near_bar_px", nearVal) ||
				parsed.TryGetString("vprenderer.Default", "subtitle_near_bar_px", nearVal) ||
				parsed.TryGetString("vprenderer.profile_1", "subtitle_near_bar_px", nearVal)) && nearVal == "35",
			"saved subtitle detection fields did not reload cleanly from vpv.cfg");
	}

	void testPagesAreAddressedByName()
	{
		// Bill's pages keep his order and numbers; VP-V's pages live in the VP-V dialog. Every lookup is by name.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[general]\nrenderer: VP Renderer\n");
		ConfigEditorWindow window(path, 0, true);
		auto* pages = requireControl<QStackedWidget>(window, QStringLiteral("settingsPages"));
		const QStringList billNames = Vpv::ConfigPageDirectory::BillPageNames();
		require(pages->count() == billNames.size(), "Bill's window does not have exactly his pages");
		for (const QString& name : { QStringLiteral("General"), QStringLiteral("Queue"), QStringLiteral("VP Renderer"),
				QStringLiteral("DirectShow"), QStringLiteral("Subtitles"), QStringLiteral("Updates"), QStringLiteral("Motion"),
				QStringLiteral("Display") })
		{
			const int index = VpvConfigEditorAccess::PageIndex(window, name);
			require(index == billNames.indexOf(name) && index >= 0, ("Page " + S(name) + " is not at its place in Bill's order").c_str());
			VpvConfigEditorAccess::SelectPage(window, name);
			QCoreApplication::processEvents();
			require(pages->currentIndex() == index, ("selectPage by name missed " + S(name)).c_str());
		}
		require(VpvConfigEditorAccess::PageIndex(window, QStringLiteral("No such page")) == -1, "An unknown page name resolved");
		require(requireControl<QPushButton>(window, QStringLiteral("config.openVpvSettings")) != nullptr, "Bill's window has no VP-V Settings entry");
		QDialog& dlg = openVpv(window);
		auto* vpvPages = requireControl<QStackedWidget>(dlg, QStringLiteral("vpv.settingsPages"));
		for (const QString& name : { QStringLiteral("Dynamic Drive"), QStringLiteral("Calibration"), QStringLiteral("VP-V") })
		{
			const int index = VpvConfigEditorAccess::DialogPageIndex(dlg, name);
			require(index >= 0 && VpvConfigEditorAccess::PageIndex(window, name) == index, ("VP-V page not addressed by name: " + S(name)).c_str());
			QPushButton* found = nullptr;
			for (auto* button : dlg.findChildren<QPushButton*>())
				if (button->property("pageName").toString() == name)
					found = button;
			require(found != nullptr, ("No navigation button for " + S(name)).c_str());
			VpvConfigEditorAccess::SelectDialogPage(dlg, QStringLiteral("VP-V"));
			found->click();
			QCoreApplication::processEvents();
			require(vpvPages->currentIndex() == index, ("The " + S(name) + " navigation button opened another page").c_str());
		}
		require(VpvConfigEditorAccess::DialogPageIndex(dlg, QStringLiteral("No such page")) == -1, "An unknown VP-V page name resolved");
	}

	// Bill's separated-profile migration (quality retirement) gives the same result with the VP-V layer present as
	// without it: VP-V's sidecar and hooks neither keep nor drop a selector-only shell. (The original expectation,
	// "kept as a Tone Mapping profile", was Bill v1.4.02's behaviour; his v2.0.11 suite owns that rule now.)
	void testSeparatedProfilesKeepToneMappingProfileUnderQualityRetirement()
	{
		const QByteArray configuration = "[vprenderer.rendering]\nquality: high\n\n[vprenderer.scaling_only]\nshortcut: Shift+1\n"
			"upscaler: ewa_lanczos\ndownscaler: ewa_lanczos\n\n[vprenderer.color_only]\nshortcut: Shift+2\nsdr_target_primaries: REC709\n\n"
			"[vprenderer.output_only]\nshortcut: Shift+3\noutput_presentation: DIRECT\n\n[vprenderer.viewport.scope]\nshortcut: F2\n"
			"screen_aspect: 2.35:1\nsubtitle_fit: true\n\n[vprenderer.viewport.scope_and_crop]\nshortcut: Shift+2\n"
			"crop_narrower_content_to_fill_screen: true\ncrop_narrower_content_aspect_limit: 2.20:1\n";
		const auto run = [&configuration](bool withSidecar, QStringList& profiles)
		{
			QTemporaryDir dir;
			const QString path = writePair(dir, configuration,
				withSidecar ? QByteArray("[vprenderer.scaling_only]\ndejudder_strength: 0.3\n") : QByteArray());
			const QByteArray vpvBefore = readBytes(vpvPathFor(path));
			{
				ConfigEditorWindow window(path, 0, true);
				if (withSidecar)
					(void)openVpv(window);
				for (const char* list : { "config.vprenderer.profiles", "config.vprenderer.scaling.profiles", "config.vprenderer.color.profiles",
						"config.vprenderer.viewport.profiles", "config.vprenderer.zoom.profiles" })
				{
					auto* widget = requireControl<QListWidget>(window, QString::fromLatin1(list));
					for (int row = 0; row < widget->count(); ++row)
						profiles << QString::fromLatin1(list) + QLatin1Char('=') + widget->item(row)->data(Qt::UserRole).toString();
				}
				saveBill(window);
			}
			require(readBytes(vpvPathFor(path)) == vpvBefore, "Bill's save changed vpv.cfg");
			return readText(path);
		};
		QStringList plainProfiles;
		QStringList vpvProfiles;
		const QByteArray plain = run(false, plainProfiles);
		const QByteArray withVpv = run(true, vpvProfiles);
		require(plainProfiles == vpvProfiles, ("The VP-V layer changed Bill's separated profiles: " + S(vpvProfiles.join(QLatin1Char(' ')))).c_str());
		require(plain == withVpv, ("The VP-V layer changed Bill's separated-profile migration result:\n" + withVpv).constData());
		require(!withVpv.contains("dejudder_strength"), "A VP-V key leaked into VideoProcessor.cfg");
	}

	// #53 / #54 (rule 32): the standard-shader settings panel and the VP add-ons list live on the VP-V dialog's Output >
	// Advanced card "Shader settings (VP-V shaders)" (objects vpv.shader.*), bound to the [shader.standard.*] profiles of
	// vpv.cfg. API assumed (round 3): vpv.shader.items (list, item data = section), vpv.shader.addons,
	// vpv.shader.setting.<param>, vpv.shader.settings_note.
	QListWidget* vpvShaderList(QDialog& dlg)
	{
		auto* items = requireControl<QListWidget>(dlg, QStringLiteral("vpv.shader.items"));
		auto* output = requireControl<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("output")));
		require(output->isAncestorOf(items), "the VP-V shader list is not on the Output unit");
		return items;
	}

	void testShaderAddonsList()
	{
		// Owner 2026-10-16: selecting a shader VP adds to lists VP's add-ons for it (cost, motion, recommended).
		QTemporaryDir dir;
		const QString path = writePair(dir, "[general]\nrenderer: VP Renderer\n",
			"[shader.standard]\ntype: multi\nlabel: Off\n"
			"[shader.standard.ssim]\nshader_type: custom\nlabel: SSimDownscaler\nstage: post_resize\norder: 20\nglsl_file: SSimDownscaler.glsl\n"
			"[shader.standard.invert]\nshader_type: custom\nlabel: Invert\nstage: post_resize\norder: 30\nglsl_file: Invert.glsl\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		QListWidget* items = vpvShaderList(dlg);
		auto* addons = requireControl<QLabel>(dlg, QStringLiteral("vpv.shader.addons"));
		require(selectSection(items, QStringLiteral("shader.standard.ssim")), "the SSimDownscaler profile of vpv.cfg is not listed");
		require(!addons->isHidden() && addons->text().contains(QStringLiteral("SSIM / faithful blend")) &&
			addons->text().contains(QStringLiteral("Grain map from motion")),
			("SSimDownscaler does not list its add-ons: " + S(addons->text().left(200))).c_str());
		require(selectSection(items, QStringLiteral("shader.standard.invert")), "the Invert profile of vpv.cfg is not listed");
		require(addons->isHidden(), "a shader without VP add-ons shows the list");
		for (const char* name : { "vpv.shader.addons", "vpv.shader.items", "config.shader.standard.addons" })
			require(!ownedByBillsWindow(window, QString::fromLatin1(name)), (std::string("Bill's window gained: ") + name).c_str());
	}

	void testShaderSettingsComeFromTheShaderFile()
	{
		QTemporaryDir dir;
		require(QDir(dir.path()).mkdir(QStringLiteral("shaders")), "shader folder");
		writeBytes(dir.filePath(QStringLiteral("shaders/Test dither.glsl")),
			"//!PARAM noise_amplitude\n//!DESC Noise strength\n//!TYPE float\n//!MINIMUM 0.0\n//!MAXIMUM 0.5\n0.15\n\n"
			"//!PARAM motion\n//!DESC 1 = follow the motion, 0 = plain\n//!TYPE float\n//!MINIMUM 0.0\n//!MAXIMUM 1.0\n0.0\n\n"
			"//!PARAM strength\n//!DESC Strength\n//!TYPE float\n//!MINIMUM 0.0\n//!MAXIMUM 1.0\n0.5\n\n"
			"//!PARAM bits\n//!DESC Output bits\n//!TYPE DEFINE\n//!MINIMUM 8\n//!MAXIMUM 10\n10\n\n"
			"//!HOOK OUTPUT\n//!BIND HOOKED\nvec4 hook() { return HOOKED_tex(HOOKED_pos); }\n");
		writeBytes(dir.filePath(QStringLiteral("shaders/Plain.glsl")), "//!HOOK OUTPUT\n//!BIND HOOKED\nvec4 hook() { return HOOKED_tex(HOOKED_pos); }\n");
		const QString path = writePair(dir, "[general]\nrenderer: VP Renderer\n[vprenderer.First]\nquality: high\n",
			"[shader.standard]\ntype: multi\nlabel: Off\n"
			"[shader.standard.dither]\nshader_type: custom\nlabel: Test dither\nglsl_file: Test dither.glsl\nparam_noise_amplitude: 0.3\n"
			"[shader.standard.plain]\nshader_type: custom\nlabel: Plain\nglsl_file: Plain.glsl\n");
		const QString vpv = vpvPathFor(path);
		const QByteArray hostBefore = readBytes(path);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		QListWidget* shaders = vpvShaderList(dlg);
		require(selectSection(shaders, QStringLiteral("shader.standard.dither")), "dither shader missing");
		auto* noise = requireControl<QDoubleSpinBox>(dlg, QStringLiteral("vpv.shader.setting.noise_amplitude"));
		require(std::abs(noise->value() - 0.3) < 1e-9, "The configured value is not shown");
		require(std::abs(noise->maximum() - 0.5) < 1e-9 && noise->minimum() == 0.0, "The shader's range is not used");
		require(requireControl<QSpinBox>(dlg, QStringLiteral("vpv.shader.setting.bits"))->value() == 10, "The shader's default is not shown");
		auto* motion = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.shader.setting.motion"));
		require(!motion->isChecked(), "The on/off setting does not show its default (off)");
		requireControl<QDoubleSpinBox>(dlg, QStringLiteral("vpv.shader.setting.strength"));
		motion->setChecked(true);
		noise->setValue(0.2);
		QCoreApplication::processEvents();
		saveVpv(dlg);
		const QByteArray saved = sectionBlock(readText(vpv), "[shader.standard.dither]");
		require(saved.contains("param_noise_amplitude: 0.2"), "The shader setting was not saved to vpv.cfg");
		require(saved.contains("param_motion: 1"), "The tick box did not save 1");
		require(readBytes(path) == hostBefore, "the VP-V shader save changed VideoProcessor.cfg");
		require(selectSection(shaders, QStringLiteral("shader.standard.plain")), "plain shader missing");
		require(requireControl<QLabel>(dlg, QStringLiteral("vpv.shader.settings_note"))->text().contains(QStringLiteral("no adjustable settings")),
			"A shader without settings does not say so");
		for (const char* name : { "vpv.shader.setting.noise_amplitude", "config.shader.standard.setting.noise_amplitude",
				"config.shader.standard.settings_note" })
			require(!ownedByBillsWindow(window, QString::fromLatin1(name)), (std::string("Bill's window gained: ") + name).c_str());
	}

	// #55 (rule 32): the VP-V dialog's Save / Apply checks vpv.cfg's [shortcuts] laid over a read-only copy of Bill's
	// document (ShortcutIssues): a duplicate of Bill's fixed shortcut or an invalid chord in a VP-V shortcut blocks the
	// save with the reason; a non-conflicting VP-V shortcut saves (negative control). Bill's window gains no check.
	void testShortcutConflictsBlockApply()
	{
		const QByteArray host = "[general]\nrenderer: VP Renderer\n[shortcuts]\nfullscreen_toggle: Ctrl+Alt+F\n";
		const auto attempt = [&host](const QByteArray& vpvShortcut, QString& status) -> bool
		{
			QTemporaryDir dir;
			const QByteArray vpvBefore = QByteArray("[shortcuts]\nstate_report: ") + vpvShortcut + "\n[general]\nfile_av_offset_ms: 5\n";
			const QString path = writePair(dir, host, vpvBefore);
			const QByteArray hostBefore = readBytes(path);
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			requireControl<QSpinBox>(dlg, QStringLiteral("config.general.file_av_offset_ms"))->setValue(9);
			QCoreApplication::processEvents();
			const bool saved = VpvConfigEditorAccess::SaveVpvDialog(dlg, &status);
			QCoreApplication::processEvents();
			require(readBytes(path) == hostBefore, "the VP-V save attempt changed VideoProcessor.cfg");
			if (!saved)
				require(readBytes(vpvPathFor(path)) == vpvBefore, "a blocked VP-V save still wrote vpv.cfg");
			require(!ownedByBillsWindow(window, QStringLiteral("vpv.shortcut_issues")), "Bill's window gained a VP-V shortcut check");
			return saved;
		};
		QString status;
		require(!attempt("Ctrl+Alt+F", status), "A VP-V shortcut duplicating Bill's fixed shortcut did not block the save");
		require(status.contains(QStringLiteral("state_report")) && status.contains(QStringLiteral("fixed shortcut")),
			("The blocked save does not say why: " + S(status)).c_str());
		status.clear();
		require(!attempt("Ctrl+", status), "An invalid VP-V shortcut did not block the save");
		require(status.contains(QStringLiteral("not a valid shortcut")), ("The invalid shortcut does not say why: " + S(status)).c_str());
		status.clear();
		require(attempt("Ctrl+Alt+Q", status), ("Negative control: a non-conflicting VP-V shortcut did not save: " + S(status)).c_str());
	}

	// ---- load migrations on both files (#26 #42) ---------------------------------------------------------------

	void testHunt3LegacyQueueFoldTargetsQueueSection()
	{
		// CFG6: legacy queue values fold into [queue] (what VP reads first), not the first queue section; CFG9: [general]
		// queue_size folds too. VP-V's sidecar is untouched by Bill's fold.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[queue.Game]\nwhen: ${source_rate} > 59\nqueue_size: 2\n[queue]\ntarget_frames: 3\n"
			"[directshow]\npresentation_lead_frames: 4\n[general]\nfullscreen: false\nqueue_size: 24\n[vprenderer.Cinema]\nquality: high\n");
		{
			ConfigEditorWindow window(path, 0, true);
			(void)openVpv(window);
			QCoreApplication::processEvents();
			saveBill(window);
		}
		ConfigFile saved;
		require(saved.Load(path.toStdString(), ConfigFile::ReadPolicy::Fresh), "the saved file does not load");
		std::string text = readText(path).toStdString();
		std::replace(text.begin(), text.end(), '\n', '|');
		std::string value;
		std::string defaultQueue;
		require(QueueConfiguration::ResolveDefaultSection(saved, defaultQueue) && defaultQueue != "queue.game",
			("the former [queue] is no longer VP's default queue: " + text).c_str());
		require(saved.TryGetString(defaultQueue, "target_frames", value) && value == "3", ("the default queue is not the former [queue]: " + text).c_str());
		require(saved.TryGetString(defaultQueue, "lead_frames", value) && value == "4", ("presentation_lead_frames did not fold into [queue]: " + text).c_str());
		require(saved.TryGetString(defaultQueue, "queue_size", value) && value == "24", ("[general] queue_size did not fold into [queue]: " + text).c_str());
		require(saved.TryGetString("queue.Game", "queue_size", value) && value == "2", "the first queue section was changed by the fold");
		require(!saved.TryGetString("queue.Game", "lead_frames", value), "the fold wrote into the first queue section");
		require(!saved.TryGetString("general", "queue_size", value), "[general] queue_size stayed after the fold");
		require(!QFile::exists(vpvPathFor(path)), "the queue fold created vpv.cfg");
	}

	void testProfileRewritesAreBackedUpLoadMigrations()
	{
		// Load-time rewrites (legacy queue fold, the former renderer name) show as unsaved changes, write nothing until
		// saved, and the save keeps one exact backup; the VP-V dialog's display writes nothing either.
		QTemporaryDir dir;
		const QByteArray original = "[general]\nprofile_change_display_seconds: 5\nrenderer: VideoProcessor Renderer (Alpha)\n"
			"[directshow]\npresentation_lead_frames: 2\n[queue.Steady]\nsteady_reserve_frames: 3\n[vprenderer.Cinema]\nquality: high\n";
		const QString path = writeSplit(dir, original);
		const QByteArray hostOriginal = readBytes(path);
		const auto showEveryProfile = [](QObject& root, const std::vector<const char*>& lists)
		{
			for (const char* name : lists)
			{
				auto* profiles = requireControl<QListWidget>(root, QString::fromLatin1(name));
				for (int row = profiles->count() - 1; row >= 0; --row)
					profiles->setCurrentRow(row);
			}
			QCoreApplication::processEvents();
		};
		const std::vector<const char*> billLists = { "config.queue.profiles", "config.vprenderer.profiles", "config.vprenderer.scaling.profiles" };
		{
			ConfigEditorWindow window(path, 0, true);
			require(requireControl<QPushButton>(window, QStringLiteral("applyConfiguration"))->isEnabled(),
				"A load-time migration did not show as an unsaved change");
			QDialog& dlg = openVpv(window);
			showEveryProfile(window, billLists);
			showEveryProfile(dlg, { "config.vprenderer.profiles", "config.queue.profiles" });
			require(readBytes(path) == hostOriginal && !QFile::exists(vpvPathFor(path)), "Opening and displaying profiles wrote a file");
			require(filesMatching(dir, QStringLiteral("*.bak")).isEmpty(), "A backup was made without a save");
			saveBill(window);
		}
		const QByteArray saved = readText(path);
		require(!saved.contains("presentation_lead_frames") && !saved.contains("steady_reserve_frames") &&
			saved.contains("lead_frames: 2") && saved.contains("target_frames: 3"), ("The legacy queue fold was not saved: " + saved).constData());
		require(saved.contains("renderer: VP Renderer") && !saved.contains("(Alpha)"), ("The former renderer name was not migrated: " + saved).constData());
		const QStringList backups = filesMatching(dir, QStringLiteral("VideoProcessor.cfg.before-config-migration.*.bak"));
		require(backups.size() == 1 && readBytes(dir.filePath(backups.front())) == hostOriginal,
			"The migration did not keep an exact backup of the original file");
		{
			ConfigEditorWindow reopened(path, 0, true);
			require(!requireControl<QPushButton>(reopened, QStringLiteral("applyConfiguration"))->isEnabled(), "A migrated file opens with unsaved changes");
			QDialog& dlg = openVpv(reopened);
			showEveryProfile(reopened, billLists);
			require(!requireControl<QPushButton>(reopened, QStringLiteral("applyConfiguration"))->isEnabled() && !vpvApply(dlg)->isEnabled(),
				"Displaying a profile changed a document");
		}
		require(readText(path) == saved, "Reopening the migrated file wrote it");
	}

	// ---- #17 every schema key has a Config control ------------------------------------------------------------

	std::set<std::string> keysInFunction(const std::string& text, const char* signature)
	{
		std::set<std::string> keys;
		const size_t start = text.find(signature);
		if (start == std::string::npos)
			return keys;
		size_t end = text.find("\n\tinline ", start + 10);
		const size_t endNested = text.find("\n\t\tinline ", start + 10);
		if (endNested != std::string::npos && (end == std::string::npos || endNested < end))
			end = endNested;
		const std::string body = text.substr(start, end == std::string::npos ? std::string::npos : end - start);
		static const std::regex marker(R"re(\bkey\s*==\s*"([^"]+)")re");
		for (std::sregex_iterator it(body.begin(), body.end(), marker), last; it != last; ++it)
			keys.insert((*it)[1].str());
		return keys;
	}

	struct CoverageSource
	{
		std::string name;
		std::vector<std::string> sections;
		std::set<std::string> keys;
	};

	std::set<std::string> ruleKeys(const std::vector<ConfigSchema::KeyRule>& rules)
	{
		std::set<std::string> keys;
		for (const ConfigSchema::KeyRule& rule : rules)
			keys.insert(rule.key);
		return keys;
	}

	// Bill's startup schema (MainConfigSchema.h): each `const std::vector<ConfigSchema::KeyRule> <list> = { ... }` and the
	// section its ValidateSection call checks; entries written as `commandLineRules[n]` resolve by index.
	std::vector<CoverageSource> billStartupSources()
	{
		const std::string text = readSource("src/VideoProcessor-Lib/MainConfigSchema.h");
		std::map<std::string, std::vector<std::string>> lists;
		static const std::regex listStart(R"re(const std::vector<ConfigSchema::KeyRule> (\w+) = \{)re");
		for (std::sregex_iterator it(text.begin(), text.end(), listStart), last; it != last; ++it)
		{
			const std::string name = (*it)[1].str();
			const size_t open = static_cast<size_t>(it->position(0) + it->length(0));
			const size_t close = text.find("\n\t\t};", open);
			// A validator lambda's body may name a throw-away rule (ConfigSchema::Integer("value", ...)): drop the bodies.
			static const std::regex lambda(R"re(\[\]\([^)]*\)\s*\{[^{}]*\})re");
			const std::string body = std::regex_replace(
				text.substr(open, close == std::string::npos ? std::string::npos : close - open), lambda, std::string("[]"));
			std::vector<std::string>& keys = lists[name];
			// A rule: ConfigSchema::<Kind>("key" ...), a hand-written { "key", [](...) ... } rule, or list[n].
			static const std::regex token(R"re(ConfigSchema::\w+\(\s*"([^"]+)"|\{\s*"([^"]+)"\s*,\s*\[|(\w+)\[(\d+)\])re");
			for (std::sregex_iterator t(body.begin(), body.end(), token), end; t != end; ++t)
			{
				if ((*t)[1].matched)
					keys.push_back((*t)[1].str());
				else if ((*t)[2].matched)
					keys.push_back((*t)[2].str());
				else
				{
					const auto& base = lists[(*t)[3].str()];
					const size_t index = static_cast<size_t>(std::stoul((*t)[4].str()));
					if (index < base.size())
						keys.push_back(base[index]);
				}
			}
		}
		std::map<std::string, std::vector<std::string>> sectionsOf;
		static const std::regex validate(R"re(ValidateSection\(\s*config,\s*("([^"]+)"|\w+),\s*(\w+))re");
		for (std::sregex_iterator it(text.begin(), text.end(), validate), last; it != last; ++it)
		{
			const std::string list = (*it)[3].str();
			std::string section = (*it)[2].matched ? (*it)[2].str() : std::string();
			if (section.empty())
				section = list.substr(0, list.find("Rules"));   // queueRules / lldvRules: their named sections
			sectionsOf[list].push_back(section);
		}
		require(lists.count("commandLineRules") && !lists["commandLineRules"].empty(), "MainConfigSchema.h's command-line rules were not found");
		std::vector<CoverageSource> sources;
		for (const auto& entryOf : sectionsOf)
		{
			// The command-line list and its [general] copy are one source below (both sections).
			if (entryOf.first == "commandLineRules" || entryOf.first == "generalRules")
				continue;
			CoverageSource source;
			source.name = entryOf.second.front();
			source.sections = entryOf.second;
			const auto keys = lists.find(entryOf.first);
			if (keys != lists.end())
				source.keys.insert(keys->second.begin(), keys->second.end());
			sources.push_back(source);
		}
		CoverageSource general;
		general.name = "general";
		general.sections = { "general", "command_line" };
		general.keys.insert(lists["commandLineRules"].begin(), lists["commandLineRules"].end());
		general.keys.insert("bounded_invalid_capture_recovery");   // the recovery rule Validate appends to [general]
		sources.push_back(general);
		return sources;
	}

	// The VP-V schema: VpvSchemaKeys.h's groups, the VP-V start-up rules (VpRules) and the VP-V sections' rule lists.
	std::vector<CoverageSource> vpvSources()
	{
		const std::string text = readSource("src/VP-V/modules/control/config/VpvSchemaKeys.h");
		std::vector<CoverageSource> sources;
		struct Group { const char* name; const char* signature; std::vector<std::string> sections; };
		const Group groups[] = {
			{ "vpv-profile", "inline Verdict Input(", { "vprenderer" } }, { "vpv-motion", "inline Verdict Motion(", { "vprenderer.motion" } },
			{ "vpv-scaling", "inline Verdict Scaling(", { "vprenderer.scaling" } },
			{ "vpv-viewport", "inline Verdict Viewport(", { "vprenderer.viewport" } },
			{ "vpv-queue", "inline Verdict Queue(", { "queue" } }, { "vpv-global", "inline Verdict Base(", { "vpv", "vprenderer" } } };
		for (const Group& group : groups)
			sources.push_back({ group.name, group.sections, keysInFunction(text, group.signature) });
		// TD-35: Parse quoted string-literal arrays inside IsKnownGlobalKey(...) (excluding "vpv").
		{
			std::set<std::string> globalKeys;
			const size_t start = text.find("inline bool IsKnownGlobalKey(");
			require(start != std::string::npos, "TD-35: VpvSchemaKeys.h IsKnownGlobalKey( not found");
			size_t end = text.find("\n\tinline ", start + 10);
			const size_t endNested = text.find("\n\t\tinline ", start + 10);
			if (endNested != std::string::npos && (end == std::string::npos || endNested < end))
				end = endNested;
			const std::string body = text.substr(start, end == std::string::npos ? std::string::npos : end - start);
			static const std::regex quoted(R"re("([a-z0-9_]+)")re");
			for (std::sregex_iterator it(body.begin(), body.end(), quoted), last; it != last; ++it)
			{
				const std::string key = (*it)[1].str();
				if (key != "vpv")
					globalKeys.insert(key);
			}
			require(!globalKeys.empty(), "TD-35 parser floor: IsKnownGlobalKey must yield [vpv] global keys");
			require(globalKeys.count("rpc_sidecar_allow_lan") == 1 && globalKeys.count("activity_toast") == 1,
				"TD-35 parser floor: IsKnownGlobalKey must include rpc_sidecar_allow_lan and activity_toast");
			sources.back().keys.insert(globalKeys.begin(), globalKeys.end());
		}
		require(sources.front().keys.size() > 100, "VpvSchemaKeys.h's renderer-profile keys were not found");
		for (const char* list : { "general", "queue", "shortcuts", "decklink", "logging" })
		{
			std::vector<std::string> sections = { list };
			if (std::string(list) == "general")
				sections.push_back("command_line");
			sources.push_back({ std::string("vpv-startup-") + list, sections, ruleKeys(MainConfigSchema::SchemaHooks::VpRules(list)) });
		}
		sources.push_back({ "led_drive", { "led_drive", "dynamic_drive" }, ruleKeys(LedDrive::LedDriveRules()) });
		sources.push_back({ "projector", { "projector" }, ruleKeys(LedDrive::ProjectorRules()) });
		sources.push_back({ "ambient", { "ambient" }, ruleKeys(Ambient::SchemaRules()) });
		sources.push_back({ "calibration", { "calibration" }, ruleKeys(Calibration::ConfigRules()) });
		return sources;
	}

	// Each object named config.<section>.<key>[.auto|.value|.unset|.unit|.vpv] (widget or coverage alias): key -> sections.
	std::map<std::string, std::set<std::string>> controlSections(QObject& root)
	{
		std::map<std::string, std::set<std::string>> found;
		for (QObject* object : root.findChildren<QObject*>())
		{
			const QString name = object->objectName();
			QStringList parts;
			if (name.startsWith(QStringLiteral("config.")))
				parts = name.mid(7).split(QLatin1Char('.'));
			else if (name.startsWith(QStringLiteral("vpv.")) && name.count(QLatin1Char('.')) == 2 && isValueControl(object))
				parts = QStringList{ QStringLiteral("vpv-card"), name.section(QLatin1Char('.'), 2) };
			const QStringList suffixes = { QStringLiteral("auto"), QStringLiteral("value"), QStringLiteral("unset"),
				QStringLiteral("unit"), QStringLiteral("vpv") };
			if (parts.size() > 2 && suffixes.contains(parts.last()))
				parts.removeLast();
			if (parts.size() < 2)
				continue;
			const QString key = parts.takeLast();
			found[key.toStdString()].insert(parts.join(QLatin1Char('.')).toStdString());
		}
		return found;
	}

	bool coveredIn(const std::map<std::string, std::set<std::string>>& controls, const CoverageSource& source, const std::string& key,
		bool cardsCount)
	{
		const auto found = controls.find(key);
		if (found == controls.end())
			return false;
		for (const std::string& section : found->second)
		{
			if (cardsCount && section == "vpv-card")
				return true;
			for (const std::string& prefix : source.sections)
				if (section == prefix || section.rfind(prefix + ".", 0) == 0)
					return true;
		}
		return false;
	}

	// Keys with no control of their own, "<source>:<key>" with the reason (restored from 57f9a545a, Bill-side entries;
	// VP-V-side entries: the VP-V keys recorded by other means). Only retired, alias, legacy-location and diagnostic-only
	// keys; a live key never belongs here. The list must stay exact (a stale entry fails).
	const std::map<std::string, const char*>& CoverageAllowList()
	{
		static const std::map<std::string, const char*> allowList = {
			{ "led_drive:listen_port", "retired (ignored)" }, { "led_drive:listen_log", "retired (ignored)" },
			{ "led_drive:python_drives_port", "retired (ignored)" }, { "led_drive:python_feed", "retired (ignored)" },
			{ "led_drive:listen_script", "retired (ignored)" }, { "led_drive:python", "retired (ignored)" },
			{ "led_drive:rate_up", "alias: older single rate, superseded by rate_gain/min/max_up" },
			{ "led_drive:rate_down", "alias: older single rate, superseded by rate_gain/min/max_down" },
			{ "led_drive:fade_frames", "alias: older fade length in frames at 24p (fade_ms has the control)" },
			{ "led_drive:fade_min_step", "alias: older per-frame fade slope (fade_min_slope has the control)" },
			{ "led_drive:script_smoothing", "legacy: set from adaptive_gamma (which has the control)" },
			{ "led_drive:mode", "legacy: older files' mode; Config shows it as command_source (which has the control)" },
			{ "general:windowedfullscreenmode", "alias of windowed_fullscreen_mode" },
			{ "general:no_ui", "alias of noui" }, { "general:start_minimized", "alias of startminimized" },
			{ "general:new_lldv", "alias of newlldv" }, { "general:scene", "alias of scene_detect" },
			{ "general:disable_detection_features", "compatibility editing only" },
			{ "general:scene_correction_mode", "compatibility editing only" },
			{ "general:scene_correction_basic", "compatibility editing only" },
			{ "general:dolby_vision_tunnel", "command-line / per-session capture state" },
			{ "general:interface", "command-line interface choice" },
			{ "general:frame_offset", "legacy location: Config moves [general] frame_offset to [directshow] frame_offset" },
			{ "general:queue_size", "legacy location: Config moves [general] / [command_line] queue_size into [queue.*]" },
			{ "general:renderer_start_stop_time_method", "legacy location: the [directshow] control replaces the [general] value" },
			{ "general:renderer_nominal_range", "legacy location: the [directshow] control replaces the [general] value" },
			{ "general:renderer_transfer_function", "legacy location: the [directshow] control replaces the [general] value" },
			{ "general:renderer_transfer_matrix", "legacy location: the [directshow] control replaces the [general] value" },
			{ "general:renderer_primaries", "legacy location: the [directshow] control replaces the [general] value" },
			{ "general:subtitle_reposition", "command-line option (/subtitle_reposition); validated, never read at runtime" },
			{ "general:fullscreen_monitor_name", "legacy: Config migrates it into the Display profile's monitor" },
			{ "general:fullscreen_monitor_session_mode", "retired after VP-0095 topology-mode regression; retained in schema for compatibility without a Config control" },
			{ "general:persist_profile_selection", "retained for manual compatibility editing without a Config control upstream" },
			{ "logging:auto_raster_diagnostics", "internal diagnostic capture flag validated in LoggingRules; no Config control upstream" },
			{ "queue:steady_reserve_frames", "alias: legacy spelling of target_frames; Config migrates it on load" },
			{ "queue_recovery:reset_after_render_restart_seconds", "legacy location: Config moves it into [queue.*], which has the control" },
			{ "queue_recovery:reset_queue_too_large_percent", "legacy location: Config moves it into [queue.*], which has the control" },
			{ "directshow:presentation_lead_frames", "legacy location: Config moves it to [queue.*] lead_frames" },
			{ "renderer:dolby_vision_tunnel", "edited by the DV mode buttons (config.dv.mode.*)" },
			{ "renderer:deband", "legacy toggle; deband_strength has the control" },
			{ "renderer:sdr_target_primaries", "legacy spelling of target_primaries" },
			{ "renderer:live_profile_updates", "alias: legacy switch for profile_update_mode live" },
			{ "renderer:steady_reserve_frames", "alias: legacy spelling of target_frames; Config migrates it on load" },
			{ "renderer:mode", "legacy Screen label (normal / scope): validated for compatibility; screen_aspect has the control" },
			{ "renderer:quality", "retired (Scaling presets replace it): accepted, migrated at load, no control" },
			{ "renderer:subtitle_detection_optimization", "legacy subtitle key, reset before the Subtitles profile applies" },
			{ "renderer:subtitle_bbox_test", "test / diagnostic overlay" },
			{ "renderer:subtitle_cut_paste_test", "test / diagnostic overlay" },
			{ "renderer:subtitle_cut_paste_background", "legacy subtitle key (migrated to the Subtitles profiles)" },
			{ "renderer:subtitle_fit", "retired Screen setting (ignored)" },
			{ "renderer:temporal_fill", "alias: legacy Subtitles switch for cleanup_fill temporal" },
			{ "lldv:dolby_vision_tunnel", "edited by the DV mode buttons (config.dv.mode.*)" },
			{ "renderer:calibration_lut_input_gamma", "retired: accepted but no longer controls LUT / HDR encoding" },
			{ "renderer:calibration_lut_input_transfer", "alias accepted for HDR target (Rendering)" },
			{ "renderer:profile_update_mode", "renderer policy read from [general]; the [general] control covers it" },
			{ "renderer:switch_refresh_rate", "renderer policy read from [general]; Config migrates it there" },
			{ "renderer:monitor", "[output_display.*] key: the Display page's config.output_display.monitor" },
			{ "renderer:mode_policy", "[output_display.*] key: the Display page's config.output_display.mode_policy" },
			{ "renderer:allowed_modes", "[output_display.*] key: the Display page's config.output_display.allowed_modes" },
			{ "renderer:restore_previous_mode", "[output_display.*] key: the Display page's config.output_display.restore_previous_mode" },
			{ "renderer:diagnostic_allow_full_g22", "retired Output diagnostic override preserved during Color/Output migration; no Config control upstream" },
			{ "renderer:background_fallback_top_pixels", "Bill's subtitle cut-and-paste fallback margin: no Config control upstream" },
			{ "renderer:background_fallback_side_pixels", "Bill's subtitle cut-and-paste fallback margin: no Config control upstream" },
			{ "renderer:subtitle_box_padding_mode", "legacy subtitle key (Subtitles profiles replace it)" },
			{ "renderer:subtitle_box_padding_sides", "legacy subtitle key" },
			{ "renderer:subtitle_box_padding_top", "legacy subtitle key" },
			{ "renderer:subtitle_box_padding_bottom", "legacy subtitle key" },
			{ "renderer:subtitle_box_padding_sides_percent", "legacy subtitle key" },
			{ "renderer:subtitle_box_padding_top_percent", "legacy subtitle key" },
			{ "renderer:subtitle_box_padding_bottom_percent", "legacy subtitle key" },
			{ "renderer:subtitle_move_inset", "legacy subtitle key" },
			{ "renderer:subtitle_padding_pixels", "legacy subtitle key" },
			{ "vpv-profile:cnn_residual_stabilise",
				"alias: legacy VP-V spelling for sharp_residual_stabilise (migrated at load; vpv.scaling.sharp_residual_stabilise has the control)" },
			{ "vpv-global:retirement_a", "the owner's Approve / Keep record of retirement group A (vpv.retirement.decision_A)" },
			{ "vpv-global:retirement_b", "the owner's Approve / Keep record of retirement group B (vpv.retirement.decision_B)" },
			{ "vpv-global:retirement_c", "the owner's Approve / Keep record of retirement group C (vpv.retirement.decision_C)" },
			{ "vpv-global:retirement_d", "the owner's Approve / Keep record of retirement group D (vpv.retirement.decision_D)" },
			{ "vpv-profile:dither_vectors", "D11 owner 12-05: retired values migrate; no choice left" },
			{ "vpv-profile:interpolation_grain", "D11 owner 12-05: retired values migrate; no choice left" },
			{ "vpv-global:pipeline_original_pathway", "the pathway: vpv.pathway (a choice, not a key-named control)" },
			// source_id_save_suspicious_clips now has a Developer page control (AUDIT-3-8-R2-C §4, owner rule: every setting has a control).
		};
		return allowList;
	}

	// VP-V keys whose value controls in the dialog: widgets named config.<s>.<key> / vpv.<unit>.<key> and the live
	// controls coverage aliases hang on (H3: exactly one per key).
	QSet<QWidget*> vpvKeyControls(QDialog& dlg, const QString& key)
	{
		QSet<QWidget*> controls;
		const QRegularExpression names(QStringLiteral("^(config\\.vprenderer|config\\.vpv|vpv\\.[^.]+)\\.%1$").arg(QRegularExpression::escape(key)));
		for (QObject* object : dlg.findChildren<QObject*>(names))
		{
			if (object->isWidgetType() && isValueControl(object))
				controls.insert(static_cast<QWidget*>(object));
			else if (!object->isWidgetType() && object->parent() && isValueControl(object->parent()))
				controls.insert(static_cast<QWidget*>(object->parent()));
		}
		return controls;
	}

	void testEverySchemaKeyHasAConfigControl()
	{
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[general]\nfullscreen: false\n[vprenderer]\nquality: high\n"
			"[led_drive.Default]\nenabled: true\ncommand_source: compensate\n[projector.Default]\nprotocol: barco_ascii\nport: COM1\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		const auto billControls = controlSections(window);
		const auto vpvControls = controlSections(dlg);
		const std::map<std::string, const char*>& allowList = CoverageAllowList();
		std::set<std::string> usedAllowList;
		std::vector<std::string> missing;
		std::vector<std::string> duplicated;

		// The VP-V schema: every key has a control in the VP-V dialog; renderer-profile and [vpv] keys exactly one (H3).
		// Section-qualify vpvKeys ("section:key") so Bill's logging:enabled isn't misclassified as VP-V's led_drive:enabled.
		std::set<std::string> vpvKeys;
		for (const CoverageSource& source : vpvSources())
			for (const std::string& key : source.keys)
			{
				for (const std::string& sec : source.sections)
					vpvKeys.insert(sec + ":" + key);
				const std::string id = source.name + ":" + key;
				if (allowList.count(id))
				{
					usedAllowList.insert(id);
					continue;
				}
				if (!coveredIn(vpvControls, source, key, true))
					missing.push_back("VP-V dialog " + id);
				const bool profileOrGlobal = source.name == "vpv-profile" || source.name == "vpv-global";
				if (profileOrGlobal && vpvKeyControls(dlg, QString::fromStdString(key)).size() > 1)
					duplicated.push_back(key);
			}

		// Bill's schema: every key (not a VP-V key) has a control on Bill's window.
		const std::string profileText = readSource("src/VideoProcessor-Lib/RendererProfileConfig.h");
		CoverageSource renderer{ "renderer", { "vprenderer", "queue", "lldv" }, {} };
		for (const char* function : { "inline bool ValidateProfileSetting(", "inline bool ValidateBaseSetting(" })
		{
			const std::set<std::string> keys = keysInFunction(profileText, function);
			renderer.keys.insert(keys.begin(), keys.end());
		}
		require(renderer.keys.size() > 100, "Bill's renderer validators' keys were not found");
		for (const auto& spec : ToneMappingTuning::Specs())
			renderer.keys.insert(spec.key);
		std::vector<CoverageSource> billSources = billStartupSources();
		billSources.push_back(renderer);
		for (const CoverageSource& source : billSources)
			for (const std::string& key : source.keys)
			{
				const std::string id = source.name + ":" + key;
				if (allowList.count(id))
				{
					usedAllowList.insert(id);
					continue;
				}
				// A key VP-V owns in that section (production predicate) is VP-V's to cover, in the dialog.
				bool inVpvSchema = false;
				for (const std::string& sec : source.sections)
					if (vpvKeys.count(sec + ":" + key))
						inVpvSchema = true;
				const bool vpvOwned = inVpvSchema || Vpv::SidecarConfig::IsVpvOwnedKey(source.sections.front(), key);
				if (vpvOwned ? !coveredIn(vpvControls, source, key, true) : !coveredIn(billControls, source, key, false))
					missing.push_back((vpvOwned ? "VP-V dialog " : "Bill's window ") + id);
			}
		std::string list;
		for (const std::string& key : missing)
			list += " " + key;
		require(missing.empty(), ("Settings without a Config control (add one or allow-list it with a reason):" + list).c_str());
		std::string twice;
		for (const std::string& key : duplicated)
			twice += " " + key;
		require(duplicated.empty(), ("H3: VP-V keys with more than one control in the VP-V dialog:" + twice).c_str());
		std::string stale;
		for (const auto& entry : allowList)
			if (!usedAllowList.count(entry.first))
				stale += " " + entry.first;
		require(stale.empty(), ("Allow-list entries for keys no schema validates (remove them):" + stale).c_str());
	}

	// ---- P-CONFIG guards ----------------------------------------------------------------------------------------

	std::set<std::string> billMainRunNames(const std::string& source)
	{
		std::set<std::string> names;
		const size_t mainAt = source.find("int main(");
		require(mainAt != std::string::npos, "Bill's ConfigEditorWindowTests.cpp has no main()");
		const std::string body = source.substr(mainAt);
		static const std::regex call(R"re(\brun\(\s*"((?:[^"\\]|\\.)*)")re");
		for (std::sregex_iterator it(body.begin(), body.end(), call), last; it != last; ++it)
			names.insert((*it)[1].str());
		return names;
	}

	std::string describeDifference(const std::set<std::string>& bills, const std::set<std::string>& runner)
	{
		std::string text;
		for (const std::string& name : bills)
			if (!runner.count(name))
				text += " [only in Bill's main] " + name;
		for (const std::string& name : runner)
			if (!bills.count(name))
				text += " [only in the runner] " + name;
		return text;
	}

	void testBillTestListMatchesBillsMain()
	{
		// S06 N10: the runner's Bill list (kBillConfigTests + its specially handled names) equals the run("...") calls of
		// Bill's own main(), read from his source at test time.
		const std::string source = readSource("src/VideoProcessor-ConfigTests/ConfigEditorWindowTests.cpp");
		const std::vector<std::string> runnerList = VpvBillConfigTestNames();
		const std::set<std::string> runner(runnerList.begin(), runnerList.end());
		require(runner.size() == runnerList.size(), "the runner's Bill list has a duplicate name");
		const std::set<std::string> bills = billMainRunNames(source);
		require(bills.size() > 100, "Bill's main() run calls were not found");
		require(bills == runner, ("the runner's Bill list differs from Bill's main():" + describeDifference(bills, runner)).c_str());
		// Negative control: one extra run("x") in Bill's main must fail the comparison.
		std::string injected = source;
		const size_t mainAt = injected.find("int main(");
		const size_t brace = injected.find('{', mainAt);
		injected.insert(brace + 1, "\n    failures += run(\"x\", testX);\n");
		require(billMainRunNames(injected) != runner, "Negative control: an extra run(\"x\") in Bill's main() did not fail the comparison");
	}

	std::vector<std::string>& restoredNames()
	{
		static std::vector<std::string> names;
		return names;
	}

	void testAllRestoredTestsAreRegistered()
	{
		// P-CONFIG H1 fail-closed count: exactly 58 restored names, unique, none of them Bill's.
		const std::vector<std::string>& names = restoredNames();
		const std::set<std::string> unique(names.begin(), names.end());
		require(names.size() == 58, ("the restored VP-V Config tests are not 58: " + std::to_string(names.size())).c_str());
		require(unique.size() == names.size(), "a restored test name is registered twice");
		const std::vector<std::string> billList = VpvBillConfigTestNames();
		for (const std::string& name : billList)
			require(!unique.count(name), ("a restored name collides with Bill's test: " + name).c_str());
	}

	void testOneControlPerVpvKeyAndNoneOnBillsWindow()
	{
		// P-CONFIG H3: on Bill's window (both pathways) no widget carries a VP-V-only renderer key; in the VP-V dialog no
		// widget showing outside a VP-V card carries one; every VP-V key's one control is enabled on VP-V and disabled with
		// the Original note on Original; Bill's scaling.deband_strength stays live (negative control).
		const std::string vpvText = readSource("src/VP-V/modules/control/config/VpvSchemaKeys.h");
		const std::string billText = readSource("src/VideoProcessor-Lib/RendererProfileConfig.h");
		std::set<std::string> vpvOnly = keysInFunction(vpvText, "inline Verdict Input(");
		for (const char* function : { "inline bool ValidateProfileSetting(", "inline bool ValidateBaseSetting(" })
			for (const std::string& key : keysInFunction(billText, function))
				vpvOnly.erase(key);
		require(vpvOnly.size() > 100, "the VP-V-only renderer keys were not derived");
		for (const char* pathwayValue : { "off", "on" })
		{
			QTemporaryDir dir;
			const QString path = writeSplit(dir, QByteArray("[vpv]\npipeline_original_pathway: ") + pathwayValue +
				"\n[vprenderer]\nsdr_target_nits: 100\nadaptive_upscale: on\ndeband_vp: on\n[vprenderer.Cinema]\nquality: high\nadaptive_upscale: on\ndeband_vp: on\n[queue]\ntarget_latency_ms: 250\n");
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			const bool original = std::string(pathwayValue) == "on";
			for (QWidget* widget : window.findChildren<QWidget*>())
			{
				if (widget == &dlg || dlg.isAncestorOf(widget))
					continue;
				const QString name = widget->objectName();
				if (!name.startsWith(QStringLiteral("config.vprenderer.")))
					continue;
				require(!vpvOnly.count(name.section(QLatin1Char('.'), -1).toStdString()) || !isValueControl(widget),
					("a VP-V-only key has a control on Bill's window: " + S(name)).c_str());
			}
			auto* section = requireControl<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("section")));
			for (const std::string& key : { std::string("upscale_sharp_antiring"), std::string("low_bitrate_handling"),
					std::string("capture_path"), std::string("dv_trims") })
			{
				const QSet<QWidget*> controls = vpvKeyControls(dlg, QString::fromStdString(key));
				require(controls.size() == 1, ("H3: not exactly one control for " + key + ": " + std::to_string(controls.size())).c_str());
				QWidget* one = *controls.begin();
				require(section->isAncestorOf(one), ("H3: the one control of " + key + " is not on the VP-V page").c_str());
				if (original)
					require(!one->isEnabled() && one->toolTip().startsWith(QStringLiteral("Disabled on the Original pathway")),
						("H3: on Original the control of " + key + " is not disabled with the Original note").c_str());
				else
					require(one->isEnabled(), ("H3: on VP-V the control of " + key + " is not enabled").c_str());
			}
			for (const std::string& key : vpvOnly)
				for (QWidget* control : vpvKeyControls(dlg, QString::fromStdString(key)))
				{
					bool onCard = false;
					for (QWidget* p = control; p; p = p->parentWidget())
						onCard = onCard || p->objectName().contains(QStringLiteral(".card.")) || p->property("vpvKeyHome").toBool();
					require(onCard || !control->isVisibleTo(&dlg),
						("H3: a VP-V key's control shows outside a VP-V card: " + S(control->objectName())).c_str());
				}
			auto* billDeband = requireControl<QWidget>(window, QStringLiteral("config.vprenderer.scaling.deband_strength"));
			require(billDeband->isEnabled() && !billDeband->property("vpvOrigDisabled").toBool(),
				"negative control: Bill's scaling.deband_strength must stay enabled");
		}
	}

	void testSharpAntiringRoundTripsThroughItsOneControl()
	{
		// P-CONFIG H3 contract 3: the card spinbox is the one control of upscale_sharp_antiring and writes vpv.cfg itself;
		// the value survives Apply, reopen, and an Original pathway switch and back (the restore-ordering case).
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer]\nsdr_target_nits: 100\nadaptive_upscale: on\n[vprenderer.Cinema]\nquality: high\nadaptive_upscale: on\n");
		const QString vpv = vpvPathFor(path);
		const auto oneSpin = [](QDialog& dlg)
		{
			const QSet<QWidget*> controls = vpvKeyControls(dlg, QStringLiteral("upscale_sharp_antiring"));
			require(controls.size() == 1, ("H3: upscale_sharp_antiring has " + std::to_string(controls.size()) + " controls").c_str());
			auto* spin = qobject_cast<QDoubleSpinBox*>(*controls.begin());
			require(spin != nullptr, "H3: the one upscale_sharp_antiring control is not the card spinbox");
			return spin;
		};
		const auto savedValue = [&vpv]()
		{
			for (const QByteArray& line : readText(vpv).split('\n'))
				if (line.trimmed().startsWith("upscale_sharp_antiring"))
					return line.mid(line.indexOf(':') + 1).trimmed().toDouble();
			return -1.0;
		};
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QDoubleSpinBox* spin = oneSpin(dlg);
			require(std::abs(spin->value() - 0.7) > 1e-9, "fixture: the antiring value starts away from 0.7");
			spin->setValue(0.7);
			QCoreApplication::processEvents();
			saveVpv(dlg);
		}
		require(std::abs(savedValue() - 0.7) < 1e-9, ("H3: vpv.cfg does not hold upscale_sharp_antiring: 0.7\n" + readText(vpv)).constData());
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			require(std::abs(oneSpin(dlg)->value() - 0.7) < 1e-9, "H3: the reopened dialog does not show 0.7");
			auto* pathway = requireControl<QComboBox>(dlg, Vpv::ObjectName(QStringLiteral("pathway")));
			pathway->setCurrentIndex(1);
			QCoreApplication::processEvents();
			pathway->setCurrentIndex(0);
			QCoreApplication::processEvents();
			require(std::abs(oneSpin(dlg)->value() - 0.7) < 1e-9 && oneSpin(dlg)->isEnabled(),
				"H3: an Original pathway round trip did not restore the antiring control and its 0.7");
			saveVpv(dlg);
		}
		require(std::abs(savedValue() - 0.7) < 1e-9, "H3: the pathway round trip lost the saved 0.7");
	}

	void testRetiredDitherAndGrainValuesMigrateOnLoad()
	{
		// P-CONFIG D11 (owner 12-05): interpolation_grain=blend and dither_vectors=own are removed; a saved file migrates to
		// the defaults (preserve / auto) with a backup and a ONE-TIME visible notice (API assumed A2, A3); no control offers
		// them; a file already at the defaults is neither rewritten nor noticed (negative control).
		const auto noticeLabels = [](QDialog& dlg, const QString& key)
		{
			int count = 0;
			for (QLabel* label : dlg.findChildren<QLabel*>())
			{
				const QString text = label->text();
				if (label->objectName().startsWith(QStringLiteral("vpv.")) && text.contains(key) && text.contains(QStringLiteral("Cinema")))
					++count;
			}
			return count;
		};
		QTemporaryDir dir;
		const QByteArray legacy = "[vprenderer.Cinema]\ninterpolation_grain: blend\n[vprenderer.Other]\ndither_vectors: own\n";
		const QString path = writePair(dir, "[general]\nrenderer: VP Renderer\n[vprenderer.Cinema]\nquality: high\n[vprenderer.Other]\nquality: high\n",
			legacy);
		const QString vpv = vpvPathFor(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			require(vpvApply(dlg)->isEnabled(), "D11: the retired values do not show as a pending load migration");
			require(noticeLabels(dlg, QStringLiteral("interpolation_grain")) == 1, "D11: no single visible notice names interpolation_grain");
			int named = 0;
			for (QLabel* label : dlg.findChildren<QLabel*>())
				if (label->objectName().startsWith(QStringLiteral("vpv.")) && label->text().contains(QStringLiteral("dither_vectors")) &&
					label->text().contains(QStringLiteral("own")) && label->text().contains(QStringLiteral("auto")))
					++named;
			require(named == 1, "D11: no single visible notice names dither_vectors own -> auto");
			for (QComboBox* combo : dlg.findChildren<QComboBox*>())
			{
				const bool grain = combo->findData(QStringLiteral("preserve")) >= 0 && combo->findData(QStringLiteral("blend")) >= 0;
				const bool vectors = combo->findData(QStringLiteral("own")) >= 0;
				require(!grain && !vectors, ("D11: a control still offers a removed value: " + S(combo->objectName())).c_str());
			}
			saveVpv(dlg);
		}
		const QByteArray saved = readText(vpv);
		require(!saved.contains("blend") && !saved.contains(": own"), ("D11: the removed values were not migrated: " + saved).constData());
		ConfigFile config;
		require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "vpv.cfg reloads");
		const std::string grain = configValue(vpv, "vprenderer.cinema", "interpolation_grain");
		const std::string vectors = configValue(vpv, "vprenderer.other", "dither_vectors");
		require((grain == "preserve" || grain == "(unset)") && (vectors == "auto" || vectors == "(unset)"),
			("D11: not migrated to the defaults: " + grain + " / " + vectors).c_str());
		std::string error;
		require(Vpv::SidecarConfig::ValidateVpvConfig(config, error), ("D11: the migrated vpv.cfg is invalid: " + error).c_str());
		const QStringList backups = filesMatching(dir, QStringLiteral("vpv.cfg.before-config-migration.*.bak"));
		require(backups.size() == 1 && readText(dir.filePath(backups.front())) == legacy, "D11: the migration kept no exact backup");
		{
			ConfigEditorWindow reopened(path, 0, true);
			QDialog& dlg = openVpv(reopened);
			require(!vpvApply(dlg)->isEnabled() && noticeLabels(dlg, QStringLiteral("interpolation_grain")) == 0,
				"D11: the notice or the migration came back after the save");
		}
		require(readText(vpv) == saved, "D11: reopening rewrote vpv.cfg");
		QTemporaryDir cleanDir;
		const QByteArray clean = "[vprenderer.Cinema]\ninterpolation_grain: preserve\n[vprenderer.Other]\ndither_vectors: auto\n";
		const QString cleanPath = writePair(cleanDir, "[general]\nrenderer: VP Renderer\n[vprenderer.Cinema]\nquality: high\n", clean);
		{
			ConfigEditorWindow window(cleanPath, 0, true);
			QDialog& dlg = openVpv(window);
			require(!vpvApply(dlg)->isEnabled() && noticeLabels(dlg, QStringLiteral("interpolation_grain")) == 0,
				"D11 negative control: a file at the defaults shows a migration or a notice");
		}
		require(readText(vpvPathFor(cleanPath)) == clean && filesMatching(cleanDir, QStringLiteral("*.bak")).isEmpty(),
			"D11 negative control: a file at the defaults was rewritten or backed up");
	}

	void testRetiredAmbientAdaptOnMigratesOnLoad()
	{
		// CF-C AMBIENT (owner 2026-11-12 + 2026-12-05 10:18; p3-audit\cf-c-spec.md "Job AMBIENT"): ambient_adapt is retired. A
		// saved ambient_adapt = on is rewritten on load like the D11 choices (RetiredChoice on -> off), with a backup and ONE
		// visible notice naming the profile and the key; no control offers ambient_adapt or ambient_adapt_strength any more.
		// Negative control: a saved ambient_adapt = off raises no notice. Fails on base: the key is a live toggle (a control
		// exists, nothing is migrated, no notice).
		const auto noticeLabels = [](QDialog& dlg)
		{
			int count = 0;
			for (QLabel* label : dlg.findChildren<QLabel*>())
			{
				const QString text = label->text();
				if (label->objectName().startsWith(QStringLiteral("vpv.")) && text.contains(QStringLiteral("ambient_adapt")) &&
					text.contains(QStringLiteral("Cinema")))
					++count;
			}
			return count;
		};
		QTemporaryDir dir;
		const QByteArray legacy = "[vprenderer.Cinema]\nambient_adapt: on\n";
		const QString path = writePair(dir, "[general]\nrenderer: VP Renderer\n[vprenderer.Cinema]\nquality: high\n", legacy);
		const QString vpv = vpvPathFor(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			require(vpvApply(dlg)->isEnabled(), "CF-C AMBIENT: a saved ambient_adapt = on does not show as a pending load migration");
			require(noticeLabels(dlg) == 1, "CF-C AMBIENT: no single visible notice names [vprenderer.Cinema] ambient_adapt");
			for (const QString& name : { Vpv::ObjectName("colour.ambient_adapt"), QStringLiteral("config.vprenderer.ambient_adapt"),
					QStringLiteral("config.vprenderer.ambient_adapt_strength") })
				require(dlg.findChild<QWidget*>(name) == nullptr, ("CF-C AMBIENT: a retired control is still offered: " + S(name)).c_str());
			saveVpv(dlg);
		}
		const QByteArray saved = readText(vpv);
		require(!saved.contains("ambient_adapt: on"), ("CF-C AMBIENT: ambient_adapt = on was not migrated: " + saved).constData());
		const std::string value = configValue(vpv, "vprenderer.cinema", "ambient_adapt");
		require(value == "off" || value == "(unset)", ("CF-C AMBIENT: not migrated to off: " + value).c_str());
		ConfigFile config;
		require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "vpv.cfg reloads");
		std::string error;
		require(Vpv::SidecarConfig::ValidateVpvConfig(config, error), ("CF-C AMBIENT: the migrated vpv.cfg is invalid: " + error).c_str());
		const QStringList backups = filesMatching(dir, QStringLiteral("vpv.cfg.before-config-migration.*.bak"));
		require(backups.size() == 1 && readText(dir.filePath(backups.front())) == legacy, "CF-C AMBIENT: the migration kept no exact backup");
		{
			ConfigEditorWindow reopened(path, 0, true);
			QDialog& dlg = openVpv(reopened);
			require(noticeLabels(dlg) == 0, "CF-C AMBIENT: the notice came back after the save");
		}
		QTemporaryDir offDir;
		const QString offPath = writePair(offDir, "[general]\nrenderer: VP Renderer\n[vprenderer.Cinema]\nquality: high\n",
			"[vprenderer.Cinema]\nambient_adapt: off\n");
		{
			ConfigEditorWindow window(offPath, 0, true);
			QDialog& dlg = openVpv(window);
			require(noticeLabels(dlg) == 0, "CF-C AMBIENT negative control: a saved ambient_adapt = off raised a notice");
		}
	}
}

int RunVpvRestoredConfigTestsA(
	const std::function<int(const char*, const std::function<void()>&)>& run,
	const std::function<void(bool, const char*)>& requireHelper,
	const std::function<void(ConfigEditorWindow&)>& saveHelper,
	int& registered);

int RunVpvRestoredConfigTests(
	const std::function<int(const char*, const std::function<void()>&)>& run,
	const std::function<void(bool, const char*)>& requireHelper,
	const std::function<void(ConfigEditorWindow&)>& saveHelper)
{
	VpvRestored::BillSaveHook() = saveHelper;
	std::vector<std::string>& names = restoredNames();
	names.clear();
	int registered = 0;
	const auto counted = [&names, &run](const char* name, const std::function<void()>& test)
	{
		names.push_back(name);
		return run(name, test);
	};
	int failures = RunVpvRestoredConfigTestsA(counted, requireHelper, saveHelper, registered);
	const auto add = [&](const char* name, void (*test)())
	{
		++registered;
		failures += counted(name, test);
	};
	add("Bill queue controls greyed where VP-V owns them", testBillQueueControlsAreGreyedWhereVpvOwnsThem);
	add("Original queue page and presets are Bill's", testOriginalQueuePageAndPresetsAreBills);
	add("active-picture lookahead automatic when absent", testActivePictureLookaheadIsAutomaticWhenAbsent);
	add("pathway flip refreshes the queue page", testPathwayFlipRefreshesTheQueuePage);
	add("queue frame-rate rule is a plain control", testQueueFrameRateRuleIsAPlainControl);
	add("queue target by frames or time", testQueueTargetByFramesOrTime);
	add("queue target delay is on the queue page", testQueueTargetDelayIsOnTheQueuePage);
	add("queue use mode and low-latency path", testQueueUseModeAndLowLatencyPath);
	add("Dynamic Drive alias section kept", testDynamicDriveAliasSectionIsKept);
	add("Dynamic Drive page and live switches", testLedDrivePageAndLiveSwitches);
	add("advanced LED settings match the parser", testAdvancedLedSettingsMatchTheParser);
	add("every new LED control reaches VP", testEveryNewLedControlReachesVp);
	add("decklink 12-bit YCbCr control", testDeckLinkYCbCr12Control);
	add("file playback controls validate, reset and save", testFilePlaybackControlsValidateResetAndSave);
	add("hunt2 startup controls write parser spellings", testHunt2StartupControlsWriteParserSpellings);
	add("Cancel runs every load migration", testCancelRunsEveryLoadMigration);
	add("UTF-8 BOM and equals separator", testUtf8BomAndEqualsSeparator);
	add("load writes nothing unrequested", testLoadWritesNothingUnrequested);
	add("reveal reloads an out-of-band edit", testRevealReloadsAnOutOfBandEdit);
	add("save asks when the file changed on disk", testSaveAsksWhenTheFileChangedOnDisk);
	add("unsaved edits ask on close and exit", testUnsavedEditsAskOnCloseAndExit);
	add("hunt 3: remote discard folds like a load", testHunt3RemoteDiscardFoldsLikeALoad);
	add("dithering keeps both choice sets", testDitheringKeepsBothChoiceSets);
	add("failed save rolls back action draft", testFailedSaveRollsBackActionDraft);
	add("hunt2 subtitle detection fields", testHunt2SubtitleDetectionFields);
	add("pages are addressed by name", testPagesAreAddressedByName);
	add("separated profiles keep a Tone Mapping profile under quality retirement",
		testSeparatedProfilesKeepToneMappingProfileUnderQualityRetirement);
	add("shader add-ons list", testShaderAddonsList);
	add("shader settings come from the shader file", testShaderSettingsComeFromTheShaderFile);
	add("shortcut conflicts block Apply", testShortcutConflictsBlockApply);
	add("hunt 3: legacy queue fold targets [queue]", testHunt3LegacyQueueFoldTargetsQueueSection);
	add("profile rewrites are backed-up load migrations", testProfileRewritesAreBackedUpLoadMigrations);
	add("every schema key has a Config control", testEverySchemaKeyHasAConfigControl);
	std::cerr << "RESTORED " << registered << std::endl;
	// The P-CONFIG guards (not part of the 58).
	failures += run("P-CONFIG N10: the runner's Bill test list equals Bill's main()", testBillTestListMatchesBillsMain);
	failures += run("P-CONFIG H1: all 58 restored VP-V Config tests are registered", testAllRestoredTestsAreRegistered);
	failures += run("P-CONFIG H3: one control per VP-V key and none on Bill's window", testOneControlPerVpvKeyAndNoneOnBillsWindow);
	failures += run("P-CONFIG H3: upscale_sharp_antiring round trip through its one control", testSharpAntiringRoundTripsThroughItsOneControl);
	failures += run("P-CONFIG D11: retired dither_vectors own and interpolation_grain blend migrate on load",
		testRetiredDitherAndGrainValuesMigrateOnLoad);
	// CFB-LAT (cf-b-spec.md Job 1; not part of the 58 restored tests).
	failures += run("CFB-LAT: VP-V Target delay shows the standard when unset", testCfbLatVpvTargetDelayShowsTheStandardWhenUnset);
	failures += run("CFB-LAT: Original queue rows stay Bill's when the delay is unset", testCfbLatOriginalQueueRowsStayBillsWhenUnset);
	failures += run("CFB-LAT: low-latency queues show the Target delay Off", testCfbLatLowLatencyQueuesShowTheDelayOff);
	failures += run("CF-C AMBIENT: a saved ambient_adapt = on migrates on load with one notice", testRetiredAmbientAdaptOnMigratesOnLoad);
	return failures;
}
