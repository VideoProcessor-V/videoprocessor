// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Independent Red-Team Qt Config Editor UI & Host-Routing adversarial tests for:
//   - OD-01 = B: DirectShow 5 keys route to VideoProcessor.cfg via saveVpv only; DeckLink stays in vpv.cfg;
//                Discard reverts host edits cleanly; VP-V-only save leaves VideoProcessor.cfg byte-identical.
//   - OD-02 = B: [vpv.camera] camera_ahead_fit exposed in Developer > Camera card, defaults unchecked,
//                syncs bidirectionally with expert.camera_ahead_fit, persists to vpv.cfg, disabled on Original.
//   - OD-05 = B: "Rebuilds renderer" pre-apply banner for fbo_float32 & dejudder_warp_stage (negative control: live keys).
//   - OD-07 = B: Standalone Picture Gamma Boost sub-heading & enablement when Dynamic Drive is off.
//   - OD-10 = B: RetiredSettings::FindVpvGeneralKey notices & disabled checkboxes for magewell_recover_faults / capture_display_fixes.
//   - OD-12 = B: hdr10_plus form label clarified as "off | auto" with strict {"off", "auto"} choices.
//   - TD-Bug 7 & 9: All 20 Repair TD toggles map to slot "repair.temporal_detail" (0 to "repair.encoding"),
//                   custom valid floats (td_limit_kappa=1.75, td_h_band_top_sigma=0.6) display & persist honestly,
//                   and td_overlay / td_quality_signal tooltips state honest runtime status.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include "VpvRestoredTestSupport.h"

#include <MainConfigSchema.h>
#include <VP-V/core/lib/RetiredSettings.h>
#include <VP-V/modules/control/config/config_pages/VpvTierModel.h>
#include <VP-V/modules/control/config/config_pages/VpvTierTable.generated.h>

#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QWidget>

#include <string>
#include <vector>

int RunVpvRestoredAndDeepDiveConfigTests(
	const std::function<int(const char*, const std::function<void()>&)>& run,
	const std::function<void(bool, const char*)>& requireHelper,
	const std::function<void(ConfigEditorWindow&)>& saveHelper);

namespace
{
	using namespace VpvRestored;

	void selectDefaultIndex(QComboBox* combo)
	{
		require(combo != nullptr && combo->count() > 0 && combo->itemData(0).toString().isEmpty(),
			"selectDefaultIndex requires item 0 to be the unset/default entry");
		combo->setCurrentIndex(0);
		QMetaObject::invokeMethod(combo, "activated", Qt::DirectConnection, Q_ARG(int, 0));
		QCoreApplication::processEvents();
	}

	QString formLabelTextFor(QWidget* field)
	{
		QWidget* parent = field ? field->parentWidget() : nullptr;
		auto* form = parent ? qobject_cast<QFormLayout*>(parent->layout()) : nullptr;
		if (!form)
			return QString();
		QWidget* labelWidget = form->labelForField(field);
		auto* label = qobject_cast<QLabel*>(labelWidget);
		return label ? label->text() : QString();
	}

	// OD-01 = B: DirectShow 5 keys -> VideoProcessor.cfg via saveVpv only; DeckLink stays in vpv.cfg;
	// Discard reverts cleanly; VP-V-only edit leaves VideoProcessor.cfg byte-identical.
	void testOd01DirectShowRoutesToHostCfgDeckLinkStaysInVpvCfg()
	{
		// Ownership predicate contract + negative control.
		require(!Vpv::SidecarConfig::IsVpvOwnedKey("directshow.conversion", "conversion_method", "simd"),
			"OD-01: directshow.conversion.conversion_method must be host-owned (false)");
		require(!Vpv::SidecarConfig::IsVpvOwnedKey("directshow.conversion", "min_core_count", "2"),
			"OD-01: directshow.conversion.min_core_count must be host-owned (false)");
		require(!Vpv::SidecarConfig::IsVpvOwnedKey("directshow.conversion", "max_core_count", "6"),
			"OD-01: directshow.conversion.max_core_count must be host-owned (false)");
		require(!Vpv::SidecarConfig::IsVpvOwnedKey("directshow.conversion", "chroma_downsampling", "LEGACY"),
			"OD-01: directshow.conversion.chroma_downsampling must be host-owned (false)");
		require(!Vpv::SidecarConfig::IsVpvOwnedKey("directshow.ppm", "ppm", "AUTO"),
			"OD-01: directshow.ppm.ppm must be host-owned (false)");
		require(Vpv::SidecarConfig::IsVpvOwnedKey("decklink", "ycbcr_12bit_capture", "rgb12"),
			"OD-01 negative control: decklink.ycbcr_12bit_capture must stay VP-V sidecar-owned (true)");

		QTemporaryDir dir;
		const QString hostPath = writePair(dir,
			"[general]\nrenderer: VP Renderer\n",
			"[vpv]\npipeline_original_pathway: off\n");
		const QString vpvPath = vpvPathFor(hostPath);

		// 1. Clean open -> edit all 5 DirectShow keys -> saveVpv ONLY (no Bill Apply!).
		{
			ConfigEditorWindow window(hostPath, 0, true);
			QDialog& dlg = openVpv(window);

			auto* summary = requireControl<QLabel>(dlg, QStringLiteral("vpv.configurationEffectSummary"));
			require(!vpvApply(dlg)->isEnabled(), "OD-01: VP-V dialog must open clean (Apply disabled)");
			require(summary->text() == QStringLiteral("No pending changes"),
				"OD-01: clean dialog effectSummary must be 'No pending changes'");

			auto* convMethod = requireControl<QComboBox>(dlg, QStringLiteral("config.directshow.conversion.conversion_method"));
			auto* chromaDown = requireControl<QComboBox>(dlg, QStringLiteral("config.directshow.conversion.chroma_downsampling"));
			auto* minCores = requireControl<QLineEdit>(dlg, QStringLiteral("config.directshow.conversion.min_core_count"));
			auto* maxCores = requireControl<QLineEdit>(dlg, QStringLiteral("config.directshow.conversion.max_core_count"));
			auto* ppm = requireControl<QLineEdit>(dlg, QStringLiteral("config.directshow.ppm.ppm"));

			pickOffered(convMethod, QStringLiteral("simd"));
			pickOffered(chromaDown, QStringLiteral("LEGACY"));
			minCores->setText(QStringLiteral("2"));
			maxCores->setText(QStringLiteral("6"));
			ppm->setText(QStringLiteral("AUTO"));
			QCoreApplication::processEvents();

			require(vpvApply(dlg)->isEnabled(), "OD-01: editing DirectShow keys must mark VP-V dialog dirty");
			require(summary->text().contains(QStringLiteral("VideoProcessor.cfg")),
				"OD-01: DirectShow-only pending summary must indicate VideoProcessor.cfg");

			// Save ONLY through VP-V dialog (NOT saveBill).
			saveVpv(dlg);
			require(!vpvApply(dlg)->isEnabled(), "OD-01: Apply must clear after saveVpv");
		}

		// Verify all 5 keys landed in VideoProcessor.cfg, validate under MainConfigSchema, and did NOT write to vpv.cfg.
		require(configValue(hostPath, "directshow.conversion", "conversion_method") == "simd",
			"OD-01: conversion_method must save to VideoProcessor.cfg");
		require(configValue(hostPath, "directshow.conversion", "chroma_downsampling") == "LEGACY",
			"OD-01: chroma_downsampling must save to VideoProcessor.cfg");
		require(configValue(hostPath, "directshow.conversion", "min_core_count") == "2",
			"OD-01: min_core_count must save to VideoProcessor.cfg");
		require(configValue(hostPath, "directshow.conversion", "max_core_count") == "6",
			"OD-01: max_core_count must save to VideoProcessor.cfg");
		require(configValue(hostPath, "directshow.ppm", "ppm") == "AUTO",
			"OD-01: ppm must save to VideoProcessor.cfg");

		ConfigFile savedHost;
		require(savedHost.Load(hostPath.toStdString(), ConfigFile::ReadPolicy::Fresh),
			"OD-01: saved VideoProcessor.cfg must reload");
		std::string hostErr;
		require(MainConfigSchema::Validate(savedHost, hostErr),
			("OD-01: VideoProcessor.cfg with 5 DirectShow keys must pass MainConfigSchema::Validate: " + hostErr).c_str());

		require(configValue(vpvPath, "directshow.conversion", "conversion_method") == "(unset)",
			"OD-01: conversion_method must NOT be written to vpv.cfg");
		require(configValue(vpvPath, "directshow.conversion", "chroma_downsampling") == "(unset)",
			"OD-01: chroma_downsampling must NOT be written to vpv.cfg");
		require(configValue(vpvPath, "directshow.conversion", "min_core_count") == "(unset)",
			"OD-01: min_core_count must NOT be written to vpv.cfg");
		require(configValue(vpvPath, "directshow.conversion", "max_core_count") == "(unset)",
			"OD-01: max_core_count must NOT be written to vpv.cfg");
		require(configValue(vpvPath, "directshow.ppm", "ppm") == "(unset)",
			"OD-01: ppm must NOT be written to vpv.cfg");

		// 2. Reopen -> verify all 5 reload cleanly, then test Discard reverts DirectShow edits with zero leak.
		const QByteArray hostBytesBeforeDiscardTest = readBytes(hostPath);
		{
			ConfigEditorWindow window(hostPath, 0, true);
			QDialog& dlg = openVpv(window);

			auto* convMethod = requireControl<QComboBox>(dlg, QStringLiteral("config.directshow.conversion.conversion_method"));
			auto* chromaDown = requireControl<QComboBox>(dlg, QStringLiteral("config.directshow.conversion.chroma_downsampling"));
			auto* minCores = requireControl<QLineEdit>(dlg, QStringLiteral("config.directshow.conversion.min_core_count"));
			auto* maxCores = requireControl<QLineEdit>(dlg, QStringLiteral("config.directshow.conversion.max_core_count"));
			auto* ppm = requireControl<QLineEdit>(dlg, QStringLiteral("config.directshow.ppm.ppm"));

			require(convMethod->currentData().toString() == QStringLiteral("simd"),
				"OD-01: conversion_method must reload as simd");
			require(chromaDown->currentData().toString() == QStringLiteral("LEGACY"),
				"OD-01: chroma_downsampling must reload as LEGACY");
			require(minCores->text() == QStringLiteral("2"), "OD-01: min_core_count must reload as 2");
			require(maxCores->text() == QStringLiteral("6"), "OD-01: max_core_count must reload as 6");
			require(ppm->text() == QStringLiteral("AUTO"), "OD-01: ppm must reload as AUTO");
			require(!vpvApply(dlg)->isEnabled(), "OD-01: reopened dialog with saved DirectShow keys must be clean");

			// Mutate DirectShow keys then click Discard.
			ppm->setText(QStringLiteral("-250"));
			minCores->setText(QStringLiteral("4"));
			QCoreApplication::processEvents();
			require(vpvApply(dlg)->isEnabled(), "OD-01: editing ppm/min_core_count must enable Apply before Discard");

			requireControl<QPushButton>(dlg, QStringLiteral("vpv.cancelConfiguration"))->click();
			QCoreApplication::processEvents();

			// Controls are rebuilt on discardEdits(), so re-fetch them.
			auto* ppmAfter = requireControl<QLineEdit>(dlg, QStringLiteral("config.directshow.ppm.ppm"));
			auto* minAfter = requireControl<QLineEdit>(dlg, QStringLiteral("config.directshow.conversion.min_core_count"));
			require(ppmAfter->text() == QStringLiteral("AUTO"),
				"OD-01: Discard must revert DirectShow ppm back to saved value AUTO");
			require(minAfter->text() == QStringLiteral("2"),
				"OD-01: Discard must revert DirectShow min_core_count back to saved value 2");
			require(!vpvApply(dlg)->isEnabled(), "OD-01: Discard must leave dialog clean");
		}
		require(readBytes(hostPath) == hostBytesBeforeDiscardTest,
			"OD-01: Discard must leave VideoProcessor.cfg completely unchanged on disk");

		// 3. Negative control: editing ONLY a VP-V sidecar key (ycbcr_12bit_capture) leaves VideoProcessor.cfg byte-identical.
		QTemporaryDir negDir;
		const QString negHostPath = writePair(negDir,
			"[general]\nrenderer: VP Renderer\n",
			"[vpv]\npipeline_original_pathway: off\n");
		const QString negVpvPath = vpvPathFor(negHostPath);
		const QByteArray beforeNegHost = readBytes(negHostPath);
		{
			ConfigEditorWindow window(negHostPath, 0, true);
			QDialog& dlg = openVpv(window);

			auto* ycbcr12 = requireControl<QComboBox>(dlg, QStringLiteral("config.decklink.ycbcr_12bit_capture"));
			pickOffered(ycbcr12, QStringLiteral("rgb12"));
			saveVpv(dlg);
		}
		require(readBytes(negHostPath) == beforeNegHost,
			"OD-01 negative control: editing only decklink.ycbcr_12bit_capture must leave VideoProcessor.cfg byte-identical");
		require(configValue(negVpvPath, "decklink", "ycbcr_12bit_capture") == "rgb12",
			"OD-01 negative control: decklink.ycbcr_12bit_capture must persist to vpv.cfg");
	}

	// OD-02 / CT-09 / A13 (updated per CAMERA-BUILD-SPEC-2 s2.5, Owner 28 Dec 2026):
	// [vpv.camera] camera_ahead_fit is retired ("no longer used"): single control vpv.expert.camera_ahead_fit
	// (no duplicate vpv.camera.camera_ahead_fit), disabled on BOTH VP-V and Original pathways with "no longer used"
	// in label & tooltip, writes nothing when untouched, and preserves an existing camera_ahead_fit = on untouched.
	void testOd02CameraAheadFitInDeveloperCardSyncsAndRespectsOriginalPathway()
	{
		// 1. Unset camera_ahead_fit on VP-V pathway: single control, unchecked, disabled with "no longer used"
		//    in checkbox text / form label / tooltip, clean on open, and writes nothing on open/save.
		QTemporaryDir dir;
		const QString hostPath = writePair(dir,
			"[general]\nrenderer: VP Renderer\n",
			"[vpv]\npipeline_original_pathway: off\n");
		const QString vpvPath = vpvPathFor(hostPath);

		{
			ConfigEditorWindow window(hostPath, 0, true);
			QDialog& dlg = openVpv(window);

			require(dlg.findChild<QCheckBox*>(QStringLiteral("vpv.camera.camera_ahead_fit")) == nullptr,
				"CT-09/A13: duplicate vpv.camera.camera_ahead_fit must stay removed (one control per key)");
			auto* expertAhead = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.expert.camera_ahead_fit"));
			auto* faceDetect = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.expert.face_detect"));
			auto* cameraModel = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.camera.camera_model"));

			// Same-dialog negative controls: active VP-V controls on Expert and Motion > Main ARE enabled on VP-V pathway.
			require(faceDetect->isEnabled(),
				"OD-02 negative control: sibling vpv.expert.face_detect must be enabled on VP-V pathway");
			require(cameraModel->isEnabled() && cameraModel->isChecked(),
				"OD-02 negative control: active vpv.camera.camera_model must be enabled and default checked on VP-V pathway");

			require(!expertAhead->isChecked(), "OD-02: unset expert.camera_ahead_fit must display unchecked");
			require(!expertAhead->isEnabled(),
				"OD-02 (CAMERA-BUILD-SPEC-2 s2.5): retired expert.camera_ahead_fit must be disabled on VP-V pathway");
			require(expertAhead->text().contains(QStringLiteral("no longer used"), Qt::CaseInsensitive),
				"OD-02: expert.camera_ahead_fit checkbox text must state 'no longer used'");
			require(formLabelTextFor(expertAhead).contains(QStringLiteral("no longer used"), Qt::CaseInsensitive),
				"OD-02: expert.camera_ahead_fit form label must state 'no longer used'");
			require(expertAhead->toolTip().contains(QStringLiteral("no longer used"), Qt::CaseInsensitive),
				"OD-02: expert.camera_ahead_fit tooltip must state 'no longer used'");

			require(!vpvApply(dlg)->isEnabled(), "OD-02: untouched dialog must open clean");
			saveVpv(dlg);
			require(configValue(vpvPath, "vpv.camera", "camera_ahead_fit") == "(unset)",
				"OD-02: untouched open/save must write nothing for camera_ahead_fit to vpv.cfg");

			// Saving an unrelated VP-V edit also writes nothing for unset camera_ahead_fit.
			faceDetect->setChecked(true);
			QCoreApplication::processEvents();
			saveVpv(dlg);
		}

		require(configValue(vpvPath, "vpv.camera", "camera_ahead_fit") == "(unset)",
			"OD-02: saving an unrelated VP-V edit must still leave unset camera_ahead_fit unwritten");
		require(configValue(vpvPath, "vpv.skeleton", "face_detect") == "on",
			"OD-02 sanity check: unrelated face_detect edit persisted cleanly");

		// 2. Existing camera_ahead_fit = on in vpv.cfg on VP-V pathway: displays checked & disabled ("no longer used"),
		//    and is preserved untouched across open, unrelated save, and reopen.
		QTemporaryDir preSetDir;
		const QString preSetHostPath = writePair(preSetDir,
			"[general]\nrenderer: VP Renderer\n",
			"[vpv]\npipeline_original_pathway: off\n[vpv.camera]\ncamera_ahead_fit: on\n");
		const QString preSetVpvPath = vpvPathFor(preSetHostPath);

		{
			ConfigEditorWindow window(preSetHostPath, 0, true);
			QDialog& dlg = openVpv(window);
			auto* expertAhead = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.expert.camera_ahead_fit"));
			auto* faceDetect = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.expert.face_detect"));

			require(expertAhead->isChecked(),
				"OD-02: existing camera_ahead_fit=on must display checked while retired");
			require(!expertAhead->isEnabled(),
				"OD-02: existing camera_ahead_fit=on must remain disabled on VP-V pathway");
			require(expertAhead->toolTip().contains(QStringLiteral("no longer used"), Qt::CaseInsensitive),
				"OD-02: existing camera_ahead_fit=on tooltip must state 'no longer used'");
			require(!vpvApply(dlg)->isEnabled(),
				"OD-02: opening existing camera_ahead_fit=on must not mark dialog dirty");

			// Save clean, then save with an unrelated edit, verifying camera_ahead_fit=on is preserved untouched.
			saveVpv(dlg);
			require(configValue(preSetVpvPath, "vpv.camera", "camera_ahead_fit") == "on",
				"OD-02: clean open/save must preserve existing camera_ahead_fit=on in vpv.cfg");

			faceDetect->setChecked(true);
			QCoreApplication::processEvents();
			saveVpv(dlg);
		}

		require(configValue(preSetVpvPath, "vpv.camera", "camera_ahead_fit") == "on",
			"OD-02: saving an unrelated edit must preserve existing camera_ahead_fit=on untouched in vpv.cfg");

		// Reopen and verify preserved camera_ahead_fit=on reloads checked & disabled.
		{
			ConfigEditorWindow window(preSetHostPath, 0, true);
			QDialog& dlg = openVpv(window);
			auto* expertAhead = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.expert.camera_ahead_fit"));
			require(expertAhead->isChecked(), "OD-02: preserved camera_ahead_fit=on must reload checked on reopen");
			require(!expertAhead->isEnabled(), "OD-02: preserved camera_ahead_fit=on must stay disabled on reopen");
		}

		// 3. Original pathway: also disabled with "no longer used" tooltip, and preserves existing camera_ahead_fit=on.
		QTemporaryDir origDir;
		const QString origHostPath = writePair(origDir,
			"[general]\nrenderer: VP Renderer\n",
			"[vpv]\npipeline_original_pathway: on\n[vpv.camera]\ncamera_ahead_fit: on\n");
		const QString origVpvPath = vpvPathFor(origHostPath);
		{
			ConfigEditorWindow window(origHostPath, 0, true);
			QDialog& dlg = openVpv(window);
			auto* expertAhead = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.expert.camera_ahead_fit"));
			auto* faceDetect = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.expert.face_detect"));
			require(!faceDetect->isEnabled(),
				"OD-02: sibling vpv.expert.face_detect is disabled on Original pathway");
			require(!expertAhead->isEnabled(),
				"OD-02: vpv.expert.camera_ahead_fit must be disabled on Original pathway");
			require(expertAhead->isChecked(),
				"OD-02: existing camera_ahead_fit=on still displays checked on Original pathway");
			require(expertAhead->toolTip().contains(QStringLiteral("no longer used"), Qt::CaseInsensitive),
				"OD-02: vpv.expert.camera_ahead_fit tooltip must state 'no longer used' on Original pathway");
			saveVpv(dlg);
		}
		require(configValue(origVpvPath, "vpv.camera", "camera_ahead_fit") == "on",
			"OD-02: Original pathway open/save must preserve existing camera_ahead_fit=on untouched");
	}

	// OD-05 = B: "Rebuilds renderer" pre-apply banner for fbo_float32 & dejudder_warp_stage;
	// negative control: live-apply keys show "Pending changes (vpv.cfg)" without "Rebuilds renderer".
	void testOd05RendererRebuildBannerForFboFloat32AndDejudderWarpStage()
	{
		QTemporaryDir dir;
		const QString hostPath = writePair(dir,
			"[general]\nrenderer: VP Renderer\n",
			"[vprenderer.Default]\ndejudder_strength: 0.5\n");

		ConfigEditorWindow window(hostPath, 0, true);
		QDialog& dlg = openVpv(window);

		auto* summary = requireControl<QLabel>(dlg, QStringLiteral("vpv.configurationEffectSummary"));
		require(summary->text() == QStringLiteral("No pending changes"),
			"OD-05: clean dialog effectSummary must start as 'No pending changes'");

		// Negative control: live-apply key (hdr10_plus) must show "Pending changes (vpv.cfg)" without "Rebuilds renderer".
		auto* hdr10Plus = requireControl<QComboBox>(dlg, QStringLiteral("vpv.colour.hdr10_plus"));
		pickOffered(hdr10Plus, QStringLiteral("auto"));
		require(summary->text() == QStringLiteral("Pending changes (vpv.cfg)"),
			"OD-05 negative control: live-apply key edit must show 'Pending changes (vpv.cfg)'");
		require(!summary->text().contains(QStringLiteral("Rebuilds renderer")),
			"OD-05 negative control: live-apply key edit must NOT claim 'Rebuilds renderer'");

		// Revert live-apply key back to clean.
		selectDefaultIndex(hdr10Plus);
		require(summary->text() == QStringLiteral("No pending changes"),
			"OD-05: reverting live-apply key must restore 'No pending changes'");

		// Toggle fbo_float32 -> must show "Rebuilds renderer", then revert -> clears.
		auto* fboFloat32 = requireControl<QComboBox>(dlg, QStringLiteral("vpv.colour.fbo_float32"));
		pickOffered(fboFloat32, QStringLiteral("off"));
		require(summary->text().contains(QStringLiteral("Rebuilds renderer")),
			"OD-05: toggling fbo_float32 must display 'Rebuilds renderer' in effectSummary");
		selectDefaultIndex(fboFloat32);
		require(!summary->text().contains(QStringLiteral("Rebuilds renderer")),
			"OD-05: reverting fbo_float32 must clear 'Rebuilds renderer'");
		require(summary->text() == QStringLiteral("No pending changes"),
			"OD-05: reverting fbo_float32 must return to 'No pending changes'");

		// Toggle dejudder_warp_stage -> must show "Rebuilds renderer", then revert -> clears.
		auto* warpStage = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.dejudder_warp_stage"));
		pickOffered(warpStage, QStringLiteral("source"));
		require(summary->text().contains(QStringLiteral("Rebuilds renderer")),
			"OD-05: toggling dejudder_warp_stage must display 'Rebuilds renderer' in effectSummary");
		selectDefaultIndex(warpStage);
		require(!summary->text().contains(QStringLiteral("Rebuilds renderer")),
			"OD-05: reverting dejudder_warp_stage must clear 'Rebuilds renderer'");
	}

	// OD-07 = B: Standalone Picture Gamma Boost sub-heading & enablement when Dynamic Drive is off
	// (negative control: Dynamic-Drive-only controls like link_timing / highlight_tolerance_stops ARE disabled).
	void testOd07StandalonePictureGammaBoostSubheadingAndEnablement()
	{
		QTemporaryDir dir;
		const QString hostPath = writePair(dir,
			"[general]\nrenderer: VP Renderer\n",
			"[led_drive.default]\nenabled: true\n");

		ConfigEditorWindow window(hostPath, 0, true);
		QDialog& dlg = openVpv(window);

		auto* heading = requireControl<QLabel>(dlg, QStringLiteral("vpv.led_drive.gamma_boost.subheading"));
		require(heading->text() == QStringLiteral("Standalone Picture Gamma Boost (active even when Dynamic Drive is off)"),
			"OD-07: gamma_boost subheading text must match exact standalone heading");

		auto* enabled = requireControl<QCheckBox>(dlg, QStringLiteral("config.led_drive.default.enabled"));
		auto* gammaBoost = requireControl<QComboBox>(dlg, QStringLiteral("config.led_drive.default.gamma_boost"));
		auto* linkTiming = requireControl<QWidget>(dlg, QStringLiteral("vpv.drive.card.link_timing"));
		auto* highlightProt = requireControl<QComboBox>(dlg, QStringLiteral("config.led_drive.default.highlight_tolerance_stops"));

		require(enabled->isChecked(), "OD-07 precondition: Dynamic Drive starts enabled");
		require(heading->isEnabled() && gammaBoost->isEnabled(), "OD-07 precondition: gamma_boost controls enabled");
		require(linkTiming->isEnabled() && highlightProt->isEnabled(),
			"OD-07 precondition: Dynamic-Drive-only controls enabled while Dynamic Drive is on");

		enabled->setChecked(false);
		QCoreApplication::processEvents();

		require(heading->isEnabled(),
			"OD-07: Standalone Picture Gamma Boost subheading must remain enabled when Dynamic Drive is off");
		require(gammaBoost->isEnabled(),
			"OD-07: gamma_boost control must remain enabled when Dynamic Drive is off");
		require(!linkTiming->isEnabled(),
			"OD-07 negative control: vpv.drive.card.link_timing must be disabled when Dynamic Drive is off");
		require(!highlightProt->isEnabled(),
			"OD-07 negative control: Dynamic-Drive-only highlight_tolerance_stops must be disabled when Dynamic Drive is off");
	}

	// OD-10 = B: RetiredSettings::FindVpvGeneralKey notices & disabled checkboxes for retired [general] keys.
	void testOd10RetiredGeneralKeysNoticeAndDisabledCheckboxes()
	{
		const RetiredSettings::Key* magewell = RetiredSettings::FindVpvGeneralKey("magewell_recover_faults");
		const RetiredSettings::Key* captureFixes = RetiredSettings::FindVpvGeneralKey("capture_display_fixes");
		require(magewell != nullptr && magewell->replacement != nullptr && magewell->replacement[0] != '\0',
			"OD-10: FindVpvGeneralKey('magewell_recover_faults') must return non-null with replacement notice");
		require(captureFixes != nullptr && captureFixes->replacement != nullptr && captureFixes->replacement[0] != '\0',
			"OD-10: FindVpvGeneralKey('capture_display_fixes') must return non-null with replacement notice");

		// Negative controls: live [general] key returns null; [general] keys never leak into FindVpvKey.
		require(RetiredSettings::FindVpvGeneralKey("file_av_offset_ms") == nullptr,
			"OD-10 negative control: live [general] key file_av_offset_ms must not be retired");
		require(RetiredSettings::FindVpvKey("magewell_recover_faults") == nullptr,
			"OD-10 negative control: magewell_recover_faults must not leak into [vprenderer.*] FindVpvKey");
		require(RetiredSettings::FindVpvKey("capture_display_fixes") == nullptr,
			"OD-10 negative control: capture_display_fixes must not leak into [vprenderer.*] FindVpvKey");

		QTemporaryDir dir;
		const QString hostPath = writePair(dir,
			"[general]\nrenderer: VP Renderer\n",
			"[general]\nmagewell_recover_faults: false\ncapture_display_fixes: false\n");

		ConfigEditorWindow window(hostPath, 0, true);
		QDialog& dlg = openVpv(window);

		auto* captureBox = requireControl<QCheckBox>(dlg, QStringLiteral("config.general.capture_display_fixes"));
		auto* magewellBox = requireControl<QCheckBox>(dlg, QStringLiteral("config.general.magewell_recover_faults"));
		auto* captureNote = requireControl<QLabel>(dlg, QStringLiteral("vpv.input.capture_fixes.note"));
		auto* magewellNote = requireControl<QLabel>(dlg, QStringLiteral("vpv.both.magewell_recovery.note"));

		require(!captureBox->isEnabled(), "OD-10: capture_display_fixes checkbox must remain disabled");
		require(!magewellBox->isEnabled(), "OD-10: magewell_recover_faults checkbox must remain disabled");
		require(captureBox->toolTip().contains(QStringLiteral("Retired setting")),
			"OD-10: capture_display_fixes tooltip must state Retired setting");
		require(captureBox->toolTip().contains(QString::fromUtf8(captureFixes->replacement)),
			"OD-10: capture_display_fixes tooltip must include RetiredSettings replacement notice");
		require(magewellBox->toolTip().contains(QStringLiteral("Retired setting")),
			"OD-10: magewell_recover_faults tooltip must state Retired setting");
		require(magewellBox->toolTip().contains(QString::fromUtf8(magewell->replacement)),
			"OD-10: magewell_recover_faults tooltip must include RetiredSettings replacement notice");
		require(captureNote->text().contains(QStringLiteral("Retired setting")),
			"OD-10: capture_fixes card note must mention Retired setting");
		require(magewellNote->text().contains(QStringLiteral("Retired setting")),
			"OD-10: magewell_recovery card note must mention Retired setting");
	}

	// OD-12 = B: hdr10_plus label clarifies "off | auto", default remains "off", strict choices {"off", "auto"}.
	void testOd12Hdr10PlusLabelClarificationAndStrictChoices()
	{
		QTemporaryDir dir;
		const QString hostPath = writePair(dir,
			"[general]\nrenderer: VP Renderer\n",
			"[vpv]\npipeline_original_pathway: off\n");

		ConfigEditorWindow window(hostPath, 0, true);
		QDialog& dlg = openVpv(window);

		auto* hdr10Plus = requireControl<QComboBox>(dlg, QStringLiteral("vpv.colour.hdr10_plus"));
		const QString formLabel = formLabelTextFor(hdr10Plus);
		require(formLabel.contains(QStringLiteral("off | auto")),
			("OD-12: form label for hdr10_plus must contain 'off | auto', got: " + S(formLabel)).c_str());
		require(hdr10Plus->accessibleName().contains(QStringLiteral("off | auto")),
			"OD-12: accessibleName for hdr10_plus must contain 'off | auto'");
		require(hdr10Plus->currentIndex() == 0 && hdr10Plus->itemText(0).contains(QStringLiteral("Default: Off")),
			"OD-12: hdr10_plus default item must show 'Default: Off'");
		require(hdr10Plus->property("effectiveValue").toString().compare(QStringLiteral("off"), Qt::CaseInsensitive) == 0,
			"OD-12: hdr10_plus default effectiveValue must remain 'off'");

		// Negative control: strictly {"off", "auto"} choices (plus default slot at index 0), no "on".
		require(hdr10Plus->count() == 3, "OD-12 negative control: hdr10_plus must have exactly 3 items (default + off + auto)");
		require(hdr10Plus->itemData(1).toString() == QStringLiteral("off"), "OD-12: choice 1 must be 'off'");
		require(hdr10Plus->itemData(2).toString() == QStringLiteral("auto"), "OD-12: choice 2 must be 'auto'");
		require(hdr10Plus->findData(QStringLiteral("on"), Qt::UserRole, Qt::MatchFixedString) < 0,
			"OD-12 negative control: hdr10_plus must NOT offer 'on'");
	}

	// TD-Bug 7 & 9: All 20 Repair TD toggles -> "repair.temporal_detail" (0 -> "repair.encoding");
	// custom valid floats (td_limit_kappa=1.75, td_h_band_top_sigma=0.6) display & persist honestly;
	// td_overlay and td_quality_signal tooltips reflect honest runtime status.
	void testTdBug7And9CustomValidFloatDisplayPreservationSlotMetadataAndTooltips()
	{
		// 1. TierTable slot metadata verification across all 20 Repair TD toggles.
		const Vpv::Table& table = Vpv::TierTable();
		int tdToggleCount = 0;
		int tdMappedToEncoding = 0;
		bool sawDebandSlot = false;
		bool sawTextureRestoreSlot = false;
		for (const Vpv::Unit& u : table.units)
		{
			if (std::string(u.id) != "repair")
				continue;
			for (const Vpv::Toggle& t : u.toggles)
			{
				const std::string key = t.key ? t.key : "";
				const std::string slot = t.slot ? t.slot : "";
				if (key == "temporal_detail" || key.rfind("td_", 0) == 0)
				{
					++tdToggleCount;
					if (slot == "repair.encoding")
						++tdMappedToEncoding;
					require(slot == "repair.temporal_detail",
						("TD-Bug 7: toggle '" + key + "' must map to 'repair.temporal_detail', got '" + slot + "'").c_str());
				}
				else if (key == "deband_vp_grain_guard" && slot == "repair.deband")
				{
					sawDebandSlot = true;
				}
				else if (key == "detail_pulse_fast" && slot == "repair.texture_restore")
				{
					sawTextureRestoreSlot = true;
				}
			}
		}
		require(tdToggleCount == 20,
			("TD-Bug 7: expected 20 Repair TD toggles in TierTable, got " + std::to_string(tdToggleCount)).c_str());
		require(tdMappedToEncoding == 0, "TD-Bug 7: zero TD toggles may map to 'repair.encoding'");
		require(sawDebandSlot && sawTextureRestoreSlot,
			"TD-Bug 7 negative control: non-TD repair toggles must retain their own distinct slots");

		// 2. Custom valid float display & preservation across unrelated save + honest tooltips.
		QTemporaryDir dir;
		const QString hostPath = writePair(dir,
			"[general]\nrenderer: VP Renderer\n",
			"[vprenderer.Default]\n"
			"temporal_detail: on\n"
			"td_limit_kappa: 1.75\n"
			"td_h_band_top_sigma: 0.6\n");
		const QString vpvPath = vpvPathFor(hostPath);

		{
			ConfigEditorWindow window(hostPath, 0, true);
			QDialog& dlg = openVpv(window);

			auto* kappa = requireControl<QComboBox>(dlg, QStringLiteral("vpv.repair.td_limit_kappa"));
			auto* topSigma = requireControl<QComboBox>(dlg, QStringLiteral("vpv.repair.td_h_band_top_sigma"));
			auto* overlay = requireControl<QComboBox>(dlg, QStringLiteral("vpv.repair.td_overlay"));
			auto* qualitySig = requireControl<QComboBox>(dlg, QStringLiteral("vpv.repair.td_quality_signal"));

			require(kappa->currentText().contains(QStringLiteral("1.75")) &&
				!kappa->currentText().contains(QStringLiteral("Default:")),
				("TD-Bug 9: custom td_limit_kappa=1.75 must display '1.75' honestly, got: " + S(kappa->currentText())).c_str());
			require(kappa->currentData().toString() == QStringLiteral("1.75"),
				"TD-Bug 9: custom td_limit_kappa combo data must be '1.75'");

			require(topSigma->currentText().contains(QStringLiteral("0.6")) &&
				!topSigma->currentText().contains(QStringLiteral("Default:")),
				("TD-Bug 9: custom td_h_band_top_sigma=0.6 must display '0.6' honestly, got: " + S(topSigma->currentText())).c_str());
			require(topSigma->currentData().toString() == QStringLiteral("0.6"),
				"TD-Bug 9: custom td_h_band_top_sigma combo data must be '0.6'");

			// Negative control: unset TD toggle still shows its Default entry.
			require(overlay->currentIndex() == 0 && overlay->currentText().contains(QStringLiteral("Default:")),
				"TD-Bug 9 negative control: unset td_overlay must still display Default entry");

			// Honest runtime tooltips for td_overlay & td_quality_signal.
			require(overlay->toolTip().contains(QStringLiteral("not rendered onto the picture yet")) &&
				overlay->toolTip().contains(QStringLiteral("overlay=<mode>")),
				"TD-Bug 7: td_overlay tooltip must state visualization is not rendered yet and reports overlay=<mode>");
			require(qualitySig->toolTip().contains(QStringLiteral("A2e")) &&
				qualitySig->toolTip().contains(QStringLiteral("non_block_step")) &&
				qualitySig->toolTip().contains(QStringLiteral("legacy_block_8px")) &&
				qualitySig->toolTip().contains(QStringLiteral("disable")),
				"TD-Bug 7: td_quality_signal tooltip must honestly explain that non_block_step and legacy_block_8px both disable A2e");

			// Save an unrelated setting and verify custom float values are preserved untouched.
			auto* hdr10Plus = requireControl<QComboBox>(dlg, QStringLiteral("vpv.colour.hdr10_plus"));
			pickOffered(hdr10Plus, QStringLiteral("auto"));
			saveVpv(dlg);
		}

		require(configValue(vpvPath, "vprenderer.Default", "td_limit_kappa") == "1.75",
			"TD-Bug 9: saving an unrelated setting must preserve custom td_limit_kappa=1.75");
		require(configValue(vpvPath, "vprenderer.Default", "td_h_band_top_sigma") == "0.6",
			"TD-Bug 9: saving an unrelated setting must preserve custom td_h_band_top_sigma=0.6");
		require(configValue(vpvPath, "vprenderer.Default", "hdr10_plus") == "auto",
			"TD-Bug 9 sanity check: unrelated hdr10_plus edit saved cleanly");
	}
}

int RunVpvRestoredDeepDiveAndOdTdConfigTests(
	const std::function<int(const char*, const std::function<void()>&)>& run,
	const std::function<void(bool, const char*)>& requireHelper,
	const std::function<void(ConfigEditorWindow&)>& saveHelper)
{
	int failures = RunVpvRestoredAndDeepDiveConfigTests(run, requireHelper, saveHelper);
	VpvRestored::BillSaveHook() = saveHelper;
	failures += run("OD-01: DirectShow 5 keys route to VideoProcessor.cfg, Discard reverts cleanly, DeckLink stays in vpv.cfg",
		&testOd01DirectShowRoutesToHostCfgDeckLinkStaysInVpvCfg);
	failures += run("OD-02: camera_ahead_fit in Developer > Camera card syncs with Expert and respects Original pathway",
		&testOd02CameraAheadFitInDeveloperCardSyncsAndRespectsOriginalPathway);
	failures += run("OD-05: Rebuilds renderer banner for fbo_float32 & dejudder_warp_stage (negative control: live keys)",
		&testOd05RendererRebuildBannerForFboFloat32AndDejudderWarpStage);
	failures += run("OD-07: Standalone Picture Gamma Boost subheading & enablement when Dynamic Drive is off",
		&testOd07StandalonePictureGammaBoostSubheadingAndEnablement);
	failures += run("OD-10: RetiredSettings FindVpvGeneralKey notices & disabled checkboxes for retired [general] keys",
		&testOd10RetiredGeneralKeysNoticeAndDisabledCheckboxes);
	failures += run("OD-12: hdr10_plus form label clarifies off | auto with strict {off, auto} choices",
		&testOd12Hdr10PlusLabelClarificationAndStrictChoices);
	failures += run("TD-Bug 7 & 9: 20 Repair TD toggles -> repair.temporal_detail, custom floats preserved, honest tooltips",
		&testTdBug7And9CustomValidFloatDisplayPreservationSlotMetadataAndTooltips);
	return failures;
}
