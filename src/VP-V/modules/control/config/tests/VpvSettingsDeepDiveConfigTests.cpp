// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Additive Qt Config Editor UI regression tests for VP-V Settings Deep-Dive (Carbon):
//   1. DriveConfigBase special-value spinbox snaps values < minimum to specialValueText and removes key.
//   2. VpvRenderingProfileSections pairCheck restores base tooltip after transient lo >= hi warning clears.
//   3. VpvGeneralPageCards global_actions reset button distinguishes explicit empty from pathway default,
//      activity_toast_seconds.reset removes key from [vpv], and problem-report checkboxes expose tooltips.
//   4. Dynamic Drive off greys link_timing card and LedFixKeys even when Custom is ticked, and
//      expert.hdr_inference tooltip states "Applies live.".

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include "VpvRestoredTestSupport.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QLineEdit>
#include <QSpinBox>
#include <QToolButton>

int RunVpvRestoredConfigTests(
	const std::function<int(const char*, const std::function<void()>&)>& run,
	const std::function<void(bool, const char*)>& requireHelper,
	const std::function<void(ConfigEditorWindow&)>& saveHelper);

namespace
{
	using namespace VpvRestored;

	void testDriveSpecialValueSpinboxSnapsBelowMinimumAndRemovesKey()
	{
		QTemporaryDir dir;
		const QString hostPath = writePair(dir,
			"[general]\nrenderer: VP Renderer\n",
			"[led_drive.default]\nenabled: true\nled_lookahead_ms: 250\n");
		const QString vpvPath = vpvPathFor(hostPath);

		{
			ConfigEditorWindow window(hostPath, 0, true);
			QDialog& dlg = openVpv(window);
			auto* spin = requireControl<QDoubleSpinBox>(dlg, QStringLiteral("config.led_drive.default.led_lookahead_ms"));
			require(std::abs(spin->value() - 250.0) < 1e-6, "precondition: led_lookahead_ms loaded 250");

			// Intermediate value below 0 (minimum=0, spin->minimum()=-10) must snap to special value and remove key.
			spin->setValue(-5.0);
			QCoreApplication::processEvents();
			require(std::abs(spin->value() - spin->minimum()) < 1e-6,
				"led_lookahead_ms below 0 must snap to specialValueText minimum");
			saveVpv(dlg);
		}

		require(configValue(vpvPath, "led_drive.default", "led_lookahead_ms") == "(unset)",
			"snapped special-value spinbox must remove led_lookahead_ms instead of writing negative number");
		ConfigFile savedVpv;
		require(savedVpv.Load(vpvPath.toStdString(), ConfigFile::ReadPolicy::Fresh), "vpv.cfg reloads");
		std::string err;
		require(Vpv::SidecarConfig::ValidateVpvConfig(savedVpv, err),
			("saved vpv.cfg must pass ValidateVpvConfig: " + err).c_str());
	}

	void testPairCheckRestoresBaseTooltipAfterTransientOrderError()
	{
		QTemporaryDir dir;
		const QString hostPath = writePair(dir,
			"[general]\nrenderer: VP Renderer\n",
			"[vprenderer.Default]\ndejudder_strength: 0.5\n");

		ConfigEditorWindow window(hostPath, 0, true);
		QDialog& dlg = openVpv(window);
		auto* lo = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.dejudder_motion_scale_lo"));
		auto* hi = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.dejudder_motion_scale_hi"));
		const QString originalTip = hi->toolTip();
		require(!originalTip.isEmpty() && !originalTip.contains(QStringLiteral("This must be above")),
			"precondition: dejudder_motion_scale_hi starts with clean base tooltip");

		lo->setText(QStringLiteral("5.0"));
		hi->setText(QStringLiteral("2.0"));
		QCoreApplication::processEvents();
		require(hi->property("pairWarning").toBool(), "lo >= hi must set pairWarning=true");
		require(hi->toolTip().contains(QStringLiteral("This must be above")),
			"lo >= hi must append pair order warning to tooltip");

		// Fixing hi > lo must clear pairWarning and restore original base tooltip without sticky warning text.
		hi->setText(QStringLiteral("8.0"));
		QCoreApplication::processEvents();
		require(!hi->property("pairWarning").toBool(), "fixing hi > lo must clear pairWarning");
		require(!hi->toolTip().contains(QStringLiteral("This must be above")),
			"fixing hi > lo must remove pair warning suffix from tooltip");
		require(!hi->toolTip().isEmpty(), "fixing hi > lo must preserve non-empty base tooltip");
	}

	void testGlobalActionsAndToastResetDistinguishUnsetFromExplicitOverride()
	{
		QTemporaryDir dir;
		const QString hostPath = writePair(dir,
			"[general]\nrenderer: VP Renderer\n",
			"[vpv]\nactivity_toast_seconds: 7\n[shortcuts]\nglobal_actions: \n");
		const QString vpvPath = vpvPathFor(hostPath);

		{
			ConfigEditorWindow window(hostPath, 0, true);
			QDialog& dlg = openVpv(window);

			auto* globalActions = requireControl<QLineEdit>(dlg, QStringLiteral("config.shortcuts.global_actions"));
			auto* resetGlobal = requireControl<QToolButton>(dlg, QStringLiteral("config.shortcuts.global_actions.reset"));
			require(globalActions->property("vpvExplicitOverride").toBool(),
				"explicit empty global_actions must set vpvExplicitOverride=true");
			require(resetGlobal->isEnabled(), "reset button must be enabled when global_actions is explicit");
			require(globalActions->placeholderText().contains(QStringLiteral("Explicitly none")),
				"explicit empty global_actions must show 'Explicitly none' placeholder");

			resetGlobal->click();
			QCoreApplication::processEvents();
			require(!globalActions->property("vpvExplicitOverride").toBool(),
				"clicking global_actions.reset must clear vpvExplicitOverride");
			require(globalActions->placeholderText().contains(QStringLiteral("Default: state_report")),
				"clicking global_actions.reset on VP-V pathway must restore pathway default placeholder");

			auto* resetToast = requireControl<QToolButton>(dlg, QStringLiteral("config.vpv.activity_toast_seconds.reset"));
			resetToast->click();
			QCoreApplication::processEvents();

			auto* autoReport = requireControl<QCheckBox>(dlg, QStringLiteral("config.logging.auto_report"));
			auto* reportThumb = requireControl<QCheckBox>(dlg, QStringLiteral("config.logging.report_thumbnail"));
			require(!autoReport->toolTip().isEmpty(), "auto_report checkbox must expose a non-empty tooltip");
			require(!reportThumb->toolTip().isEmpty(), "report_thumbnail checkbox must expose a non-empty tooltip");

			saveVpv(dlg);
		}

		require(configValue(vpvPath, "shortcuts", "global_actions") == "(unset)",
			"global_actions.reset must remove global_actions key from vpv.cfg");
		require(configValue(vpvPath, "vpv", "activity_toast_seconds") == "(unset)",
			"activity_toast_seconds.reset must remove activity_toast_seconds key from vpv.cfg");
	}

	void testDynamicDriveOffGreyingAndHdrInferenceLiveTooltip()
	{
		QTemporaryDir dir;
		const QString hostPath = writePair(dir,
			"[general]\nrenderer: VP Renderer\n",
			"[led_drive.default]\nenabled: true\nled_wtw_passthrough: false\n");

		ConfigEditorWindow window(hostPath, 0, true);
		QDialog& dlg = openVpv(window);

		auto* hdrInf = requireControl<QComboBox>(dlg, QStringLiteral("vpv.expert.hdr_inference"));
		require(hdrInf->toolTip().contains(QStringLiteral("Applies live.")),
			"expert.hdr_inference tooltip must state Applies live.");
		require(!hdrInf->toolTip().contains(QStringLiteral("next start of VideoProcessor")),
			"expert.hdr_inference tooltip must not claim restart required");

		auto* enabled = requireControl<QCheckBox>(dlg, QStringLiteral("config.led_drive.default.enabled"));
		auto* linkTiming = requireControl<QWidget>(dlg, QStringLiteral("vpv.drive.card.link_timing"));
		auto* wtwFix = requireControl<QCheckBox>(dlg, QStringLiteral("config.led_drive.default.led_wtw_passthrough"));
		require(linkTiming->isEnabled(), "precondition: link_timing card enabled while Dynamic Drive is on");
		require(wtwFix->isEnabled(), "precondition: custom LedFixKeys checkbox enabled while Dynamic Drive is on");

		enabled->setChecked(false);
		QCoreApplication::processEvents();
		require(!linkTiming->isEnabled(), "disabling Dynamic Drive must grey drive.card.link_timing");
		require(!wtwFix->isEnabled(), "disabling Dynamic Drive must grey LedFixKeys checkboxes even when Custom is active");
	}
}

int RunVpvRestoredAndDeepDiveConfigTests(
	const std::function<int(const char*, const std::function<void()>&)>& run,
	const std::function<void(bool, const char*)>& requireHelper,
	const std::function<void(ConfigEditorWindow&)>& saveHelper)
{
	int failures = RunVpvRestoredConfigTests(run, requireHelper, saveHelper);
	VpvRestored::BillSaveHook() = saveHelper;
	failures += run("VP-V deep-dive: special-value spinbox snaps below minimum and removes key",
		&testDriveSpecialValueSpinboxSnapsBelowMinimumAndRemovesKey);
	failures += run("VP-V deep-dive: pairCheck restores base tooltip after transient order error",
		&testPairCheckRestoresBaseTooltipAfterTransientOrderError);
	failures += run("VP-V deep-dive: global_actions and toast reset remove explicit overrides",
		&testGlobalActionsAndToastResetDistinguishUnsetFromExplicitOverride);
	failures += run("VP-V deep-dive: Dynamic Drive off greys link_timing and fixes; hdr_inference tooltip is live",
		&testDynamicDriveOffGreyingAndHdrInferenceLiveTooltip);
	return failures;
}
