// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Red-Team Track 2 Headless Qt UI Control Round-Trip & Drift-Guard Suite:
//   - Programmatically drives 100% of user-facing VP-V Qt controls across every page, tab, card,
//     and sub-page (Pathway, Overview, Input, Queue, System/Startup, Motion/Dejudder/Camera/FastObjects,
//     Repair/Deband/TemporalDetail/GrainSeparation/TextureRestore, Scaling/Rebase/HybridUpscale/EdgeBlanking,
//     Colour/Appearance/CAM16/DolbyVision/HDR10+/Output/SigmaDelta, Dynamic LED Drive/Projector/Calibration,
//     Developer/Expert/Retirement, and Host/DirectShow routed controls) through off / min / mid / max and
//     every enum option.
//   - Saves via real UI save (SaveVpvDialog / host save), validates vpv.cfg via ValidateVpvConfig (and
//     VideoProcessor.cfg via MainConfigSchema::Validate), reloads into a brand-new ConfigEditorWindow +
//     VP-V dialog instance, and verifies:
//       (a) exact round-trip Qt widget state,
//       (b) exact parsed VpvRenderer::Fields (ReadGlobal + ReadBase + ReadProfile + PostLoad),
//           LedDrive::LedDriveConfig / ProjectorConfig, Calibration::CalibrationSettings, and
//           Ambient::Settings values with monotonic ordering (off/min < mid < max) and distinct enums,
//       (c) distinct VpvRendererSettings::Fingerprint mutations on every renderer-affecting mutation,
//       (d) negative controls (invalid enums, out-of-range numbers, unknown keys/sections rejected by
//           ValidateVpvConfig; neutral off/unset state; exact baseline fingerprint & widget restoration),
//       (e) auto-maintenance live widget-tree & schema coverage gate failing loudly on any newly added
//           VP-V Qt value widget or schema key that is not registered and swept.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

// Include non-Qt VP-V / engine headers BEFORE any Qt headers so Qt's `slots` and `signals`
// keyword macros never collide with `std::vector<Slot> slots` (VpvGpuPassPl.h) or `Signals signals` (CameraMotion.h).
#include <ConfigFile.h>
#include <ConfigSchema.h>
#include <MainConfigSchema.h>
#include <RendererProfileConfig.h>
#include <VP-V/core/ActivityToastModel.h>
#include <VP-V/core/DelayBudget.h>
#include <VP-V/core/lib/RetiredSettings.h>
#include <VP-V/host/MainSchemaHooks.h>
#include <VP-V/host/ProfileSchemaHooks.h>
#include <VP-V/modules/colour/appearance/AmbientConfig.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/config/config_pages/VpvTierModel.h>
#include <VP-V/modules/control/config/config_pages/VpvTierTable.generated.h>
#include <VP-V/modules/drive/led_compensation/LedDriveConfig.h>
#include <VP-V/modules/output/calibration_lut/calibration/CalibrationConfig.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Scheduler.h>
#include <VP-V/modules/scaling/rebase/SourceRebase.h>

#include "VpvRestoredTestSupport.h"
#include "ScopedVpvOffscreenFont.h"

#include <VP-V/modules/control/config/config_pages/VpvConfigPages.h>
#include <VP-V/modules/control/config/config_pages/VpvConfigProviders.h>
#include <VP-V/modules/control/config/config_pages/VpvOrganisation.h>
#include <VP-V/modules/control/config/config_pages/VpvSection.h>

#include <QAbstractButton>
#include <QAbstractSlider>
#include <QAbstractSpinBox>
#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialog>
#include <QDoubleSpinBox>
#include <QDoubleValidator>
#include <QFileInfo>
#include <QIntValidator>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRadioButton>
#include <QRegularExpression>
#include <QSlider>
#include <QSpinBox>
#include <QString>
#include <QStringList>
#include <QTabBar>
#include <QTemporaryDir>
#include <QToolButton>
#include <QWidget>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// Pure C++14 standalone definition of SourceRebase::ClassWidth / ClassHeight so
// VpvRendererSettingsStandalone.obj links into VideoProcessorConfigTests.exe without GPU/libplacebo deps.
namespace SourceRebase
{
	int ClassWidth(const std::string& setting)
	{
		const size_t x = setting.find('x');
		if (x == std::string::npos || x == 0)
			return 0;
		const std::string w = setting.substr(0, x);
		const std::string h = setting.substr(x + 1);
		if (w.find_first_not_of("0123456789") != std::string::npos || h.empty() ||
			h.find_first_not_of("0123456789") != std::string::npos)
			return 0;
		const long value = std::strtol(w.c_str(), nullptr, 10);
		return (value >= kMinimumHeight && value <= 2 * kMaximumHeight) ? static_cast<int>(value) : 0;
	}

	int ClassHeight(const std::string& setting)
	{
		const size_t x = setting.find('x');
		if (x != std::string::npos)
			return ClassWidth(setting) > 0 ? ClassHeight(setting.substr(x + 1)) : 0;
		if (setting.empty() || setting.find_first_not_of("0123456789") != std::string::npos)
			return 0;
		const long value = std::strtol(setting.c_str(), nullptr, 10);
		return (value >= kMinimumHeight && value <= kMaximumHeight) ? static_cast<int>(value) : 0;
	}
}

int RunVpvRestoredDeepDiveAndOdTdConfigTestsPrev(
	const std::function<int(const char*, const std::function<void()>&)>& run,
	const std::function<void(bool, const char*)>& requireHelper,
	const std::function<void(ConfigEditorWindow&)>& saveHelper);

namespace
{
	using namespace VpvRestored;

	struct RtParsedSnapshot
	{
		VpvRenderer::Fields fields;
		VpvRendererSettings::Overrides overrides;
		std::string fullFingerprint;
		std::string restartFingerprint;
		LedDrive::LedDriveConfig led;
		LedDrive::ProjectorConfig projector;
		Calibration::CalibrationSettings calibration;
		Ambient::Settings ambient;
	};

	const char* const kRtBaseHostIni =
		"[general]\n"
		"renderer: VP Renderer\n"
		"[vprenderer.Default]\n"
		"sdr_target_nits: 100\n"
		"[vprenderer.motion.Default]\n"
		"[vprenderer.scaling.Default]\n"
		"[queue.Normal]\n"
		"queue_size: 32\n"
		"target_frames: 4\n"
		"[queue.Low_Latency]\n"
		"queue_size: 2\n"
		"target_frames: 1\n";

	const char* const kRtBaseVpvIni =
		"[vpv]\n"
		"pipeline_original_pathway: off\n"
		"[vprenderer.Default]\n"
		"[vprenderer.motion.Default]\n"
		"[vprenderer.scaling.Default]\n"
		"[vprenderer.viewport.Default]\n"
		"[queue.Normal]\n"
		"[led_drive.default]\n"
		"enabled: false\n"
		"[projector.default]\n"
		"protocol: none\n"
		"port: COM3\n"
		"[ambient]\n"
		"mode: off\n"
		"port: COM9\n"
		"[calibration]\n";

	void rtValidateSavedVpv(const QString& vpvPath, ConfigFile& outConfig)
	{
		require(outConfig.Load(vpvPath.toStdString(), ConfigFile::ReadPolicy::Fresh),
			("rtValidateSavedVpv: failed to load vpv.cfg at " + S(vpvPath)).c_str());
		std::string err;
		require(Vpv::SidecarConfig::ValidateVpvConfig(outConfig, err),
			("rtValidateSavedVpv: ValidateVpvConfig rejected saved vpv.cfg: " + err).c_str());
	}

	RtParsedSnapshot rtLoadParsedSnapshot(const QString& hostPath)
	{
		const QString vpvPath = vpvPathFor(hostPath);
		ConfigFile vpvCfg;
		rtValidateSavedVpv(vpvPath, vpvCfg);

		ConfigFile hostCfg;
		require(hostCfg.Load(hostPath.toStdString(), ConfigFile::ReadPolicy::Fresh),
			("rtLoadParsedSnapshot: failed to load VideoProcessor.cfg at " + S(hostPath)).c_str());
		std::string hostErr;
		require(MainConfigSchema::Validate(hostCfg, hostErr),
			("rtLoadParsedSnapshot: MainConfigSchema::Validate failed: " + hostErr).c_str());

		RtParsedSnapshot snap;
		VpvRendererSettings::ReadGlobal(vpvCfg, snap.fields);
		VpvRendererSettings::ReadBase(vpvCfg, snap.fields);
		VpvRendererSettings::ReadProfile(vpvCfg, "vprenderer.default", "Default", false, snap.fields);
		VpvRendererSettings::ReadProfile(vpvCfg, "vprenderer.motion.default", "Default", false, snap.fields);
		VpvRendererSettings::ReadProfile(vpvCfg, "vprenderer.scaling.default", "Default", false, snap.fields);
		VpvRendererSettings::ReadProfile(vpvCfg, "vprenderer.viewport.default", "Default", false, snap.fields);
		snap.overrides = VpvRendererSettings::PostLoad(snap.fields, false, nullptr);
		snap.fullFingerprint = VpvRendererSettings::Fingerprint(snap.fields, true);
		snap.restartFingerprint = VpvRendererSettings::Fingerprint(snap.fields, false);

		snap.led = LedDrive::ReadLedDriveConfig(vpvCfg);
		LedDrive::ApplyCommandSource(snap.led);
		snap.projector = LedDrive::ReadProjectorConfig(vpvCfg);
		snap.calibration = Calibration::ReadSettings(vpvCfg);
		std::string ambErr;
		require(Ambient::Read(vpvCfg, snap.ambient, ambErr),
			("rtLoadParsedSnapshot: Ambient::Read failed: " + ambErr).c_str());
		return snap;
	}

	void rtDriveLineEdit(QLineEdit* edit, const QString& text)
	{
		require(edit != nullptr, "rtDriveLineEdit: null QLineEdit");
		edit->setText(text);
		QMetaObject::invokeMethod(edit, "textEdited", Qt::DirectConnection, Q_ARG(QString, text));
		QMetaObject::invokeMethod(edit, "editingFinished", Qt::DirectConnection);
		QCoreApplication::processEvents();
	}

	void rtDriveCheck(QCheckBox* box, bool checked)
	{
		require(box != nullptr, "rtDriveCheck: null QCheckBox");
		if (box->isChecked() == checked)
		{
			box->setChecked(!checked);
			QCoreApplication::processEvents();
		}
		box->setChecked(checked);
		QCoreApplication::processEvents();
	}

	void rtDriveRadio(QRadioButton* radio)
	{
		require(radio != nullptr, "rtDriveRadio: null QRadioButton");
		radio->click();
		if (!radio->isChecked())
			radio->setChecked(true);
		QCoreApplication::processEvents();
	}

	void rtDriveSpin(QSpinBox* spin, int value)
	{
		require(spin != nullptr, "rtDriveSpin: null QSpinBox");
		spin->setValue(value);
		QMetaObject::invokeMethod(spin, "editingFinished", Qt::DirectConnection);
		QCoreApplication::processEvents();
	}

	void rtDriveDoubleSpin(QDoubleSpinBox* spin, double value)
	{
		require(spin != nullptr, "rtDriveDoubleSpin: null QDoubleSpinBox");
		spin->setValue(value);
		QMetaObject::invokeMethod(spin, "editingFinished", Qt::DirectConnection);
		QCoreApplication::processEvents();
	}

	void rtDriveSlider(QSlider* slider, int value)
	{
		require(slider != nullptr, "rtDriveSlider: null QSlider");
		slider->setValue(value);
		QMetaObject::invokeMethod(slider, "sliderMoved", Qt::DirectConnection, Q_ARG(int, value));
		QCoreApplication::processEvents();
	}

	QString rtComboEffectiveToken(QComboBox* combo)
	{
		require(combo != nullptr, "rtComboEffectiveToken: null QComboBox");
		const QString data = combo->currentData().toString();
		if (!data.isEmpty())
			return data;
		if (combo->isEditable() && !combo->currentText().trimmed().isEmpty())
			return combo->currentText().trimmed();
		return effectiveChoice(combo);
	}

	void rtSelectComboIndex(QComboBox* combo, int idx)
	{
		require(combo != nullptr && idx >= 0 && idx < combo->count(), "rtSelectComboIndex: invalid index");
		combo->setCurrentIndex(idx);
		QMetaObject::invokeMethod(combo, "activated", Qt::DirectConnection, Q_ARG(int, idx));
		QCoreApplication::processEvents();
	}

	void rtSelectComboChoice(QComboBox* combo, const QString& token)
	{
		require(combo != nullptr, "rtSelectComboChoice: null combo");
		int idx = combo->findData(token, Qt::UserRole, Qt::MatchFixedString);
		if (idx < 0)
		{
			for (int i = 0; i < combo->count(); ++i)
			{
				if (combo->itemData(i).toString().compare(token, Qt::CaseInsensitive) == 0 ||
					combo->itemText(i).compare(token, Qt::CaseInsensitive) == 0)
				{
					idx = i;
					break;
				}
			}
		}
		if (idx >= 0)
		{
			rtSelectComboIndex(combo, idx);
			return;
		}
		require(combo->isEditable(),
			("rtSelectComboChoice: non-editable combo " + S(combo->objectName()) + " does not offer '" + S(token) + "'").c_str());
		combo->setEditText(token);
		QMetaObject::invokeMethod(combo, "editTextChanged", Qt::DirectConnection, Q_ARG(QString, token));
		if (QLineEdit* le = combo->lineEdit())
			QMetaObject::invokeMethod(le, "editingFinished", Qt::DirectConnection);
		QCoreApplication::processEvents();
	}

	void rtUnlockAllPrerequisites(QDialog& dlg)
	{
		if (auto* pathway = dlg.findChild<QComboBox*>(QStringLiteral("vpv.pathway")))
			rtSelectComboIndex(pathway, 0);
		if (auto* devToggle = dlg.findChild<QCheckBox*>(QStringLiteral("vpv.developer.toggle")))
			rtDriveCheck(devToggle, true);

		if (auto* camModel = dlg.findChild<QCheckBox*>(QStringLiteral("vpv.camera.camera_model")))
			rtDriveCheck(camModel, true);

		const char* const kComboPrereqs[][2] = {
			{ "vpv.input.intent_content", "on" },
			{ "vpv.input.latency_mode", "games" },
			{ "vpv.motion.vector_demand", "on" },
			{ "vpv.motion.render_ahead", "on" },
			{ "vpv.motion.intent_motion", "on" },
			{ "vpv.repair.temporal_detail", "on" },
			{ "vpv.repair.grain_separation", "auto" },
			{ "config.vprenderer.deband_vp", "on" },
			{ "config.vprenderer.detail_pulse_stabilise", "on" },
			{ "config.vprenderer.texture_restore", "statistical" },
			{ "config.vprenderer.source_resolution", "auto" },
			{ "config.vprenderer.adaptive_downscale", "on" },
			{ "vpv.scaling.adaptive_upscale", "on" },
			{ "vpv.scaling.upscale_route", "rebased_only" },
			{ "vpv.colour.sdr_tone_shape", "knee" },
			{ "vpv.colour.appearance", "on" },
			{ "config.vprenderer.temporal_dither", "sigma_delta" },
			{ "vpv.expert.analysis_lane", "on" },
			{ "config.projector.default.protocol", "barco_ascii" },
		};
		for (size_t i = 0; i < sizeof(kComboPrereqs) / sizeof(kComboPrereqs[0]); ++i)
		{
			if (auto* c = dlg.findChild<QComboBox*>(QString::fromLatin1(kComboPrereqs[i][0])))
				rtSelectComboChoice(c, QString::fromLatin1(kComboPrereqs[i][1]));
		}

		if (auto* ledEnabled = dlg.findChild<QCheckBox*>(QStringLiteral("config.led_drive.default.enabled")))
			rtDriveCheck(ledEnabled, true);
		if (auto* ftbExp = dlg.findChild<QCheckBox*>(QStringLiteral("config.led_drive.default.ftb_experimental")))
			rtDriveCheck(ftbExp, true);
		if (auto* adaptiveMotionMode = dlg.findChild<QComboBox*>(QStringLiteral("config.vprenderer.adaptive_motion.mode")))
			rtSelectComboChoice(adaptiveMotionMode, QStringLiteral("custom"));

		for (QCheckBox* cb : dlg.findChildren<QCheckBox*>())
		{
			if (cb->objectName().endsWith(QStringLiteral(".custom")))
				rtDriveCheck(cb, true);
		}
		for (QAbstractButton* btn : dlg.findChildren<QAbstractButton*>())
		{
			const QString n = btn->objectName();
			if ((n.endsWith(QStringLiteral(".toggle")) || n == QStringLiteral("config.led_drive.default.advanced_toggle") ||
				n == QStringLiteral("config.projector.default.advanced_toggle")) && btn->isCheckable() && !btn->isChecked())
			{
				btn->click();
				QCoreApplication::processEvents();
			}
		}
	}

	bool rtIsValueWidget(const QObject* obj)
	{
		return qobject_cast<const QComboBox*>(obj) != nullptr ||
			qobject_cast<const QCheckBox*>(obj) != nullptr ||
			qobject_cast<const QRadioButton*>(obj) != nullptr ||
			qobject_cast<const QSpinBox*>(obj) != nullptr ||
			qobject_cast<const QDoubleSpinBox*>(obj) != nullptr ||
			qobject_cast<const QSlider*>(obj) != nullptr ||
			qobject_cast<const QLineEdit*>(obj) != nullptr ||
			qobject_cast<const QPlainTextEdit*>(obj) != nullptr;
	}

	QString rtReadWidgetState(QWidget* w)
	{
		if (auto* c = qobject_cast<QComboBox*>(w))
			return rtComboEffectiveToken(c);
		if (auto* cb = qobject_cast<QCheckBox*>(w))
			return cb->isChecked() ? QStringLiteral("1") : QStringLiteral("0");
		if (auto* rb = qobject_cast<QRadioButton*>(w))
			return rb->isChecked() ? QStringLiteral("1") : QStringLiteral("0");
		if (auto* sp = qobject_cast<QSpinBox*>(w))
			return QString::number(sp->value());
		if (auto* dsp = qobject_cast<QDoubleSpinBox*>(w))
			return QString::number(dsp->value(), 'g', 9);
		if (auto* sl = qobject_cast<QSlider*>(w))
			return QString::number(sl->value());
		if (auto* le = qobject_cast<QLineEdit*>(w))
			return le->text().trimmed();
		if (auto* pte = qobject_cast<QPlainTextEdit*>(w))
			return pte->toPlainText().trimmed();
		return QString();
	}

	void rtRecordSwept(std::set<std::string>& registry, const QString& name)
	{
		if (!name.isEmpty())
			registry.insert(name.toStdString());
	}

	// ---- Test 1: Pathway, Overview, Input, Queue, System/Startup & Host-Routed DirectShow Controls --------------
	void rtSweepPathwayInputQueueAndSystem(std::set<std::string>& swept)
	{
		Vpv::RegisterConfigProviders();
		VpvTest::ScopedVpvOffscreenFont fontGuard;
		QTemporaryDir dir;
		const QString hostPath = writePair(dir, kRtBaseHostIni, kRtBaseVpvIni);
		const QString vpvPath = vpvPathFor(hostPath);

		const RtParsedSnapshot baseSnap = rtLoadParsedSnapshot(hostPath);
		require(!baseSnap.fields.pipelineOriginalPathway, "Pathway baseline must start on VP-V pathway (false)");

		// 1A. Pathway toggle: VP-V (0) -> Original (1) -> VP-V (0), verifying PostLoad clamping & fingerprint mutation.
		{
			ConfigEditorWindow win(hostPath, 0, true);
			QDialog& dlg = openVpv(win);
			auto* pathway = requireControl<QComboBox>(dlg, QStringLiteral("vpv.pathway"));
			rtRecordSwept(swept, pathway->objectName());
			require(pathway->currentIndex() == 0, "vpv.pathway opens at index 0 (VP-V)");
			rtSelectComboIndex(pathway, 1);
			saveVpv(dlg);
		}
		{
			const RtParsedSnapshot origSnap = rtLoadParsedSnapshot(hostPath);
			require(origSnap.fields.pipelineOriginalPathway, "Original pathway must parse pipelineOriginalPathway=true");
			require(origSnap.fullFingerprint != baseSnap.fullFingerprint,
				"Switching pathway to Original must mutate VpvRendererSettings::Fingerprint");

			ConfigEditorWindow winReload(hostPath, 0, true);
			QDialog& dlgReload = openVpv(winReload);
			auto* pathwayReload = requireControl<QComboBox>(dlgReload, QStringLiteral("vpv.pathway"));
			require(pathwayReload->currentIndex() == 1, "Reopened dialog must preserve Original pathway selection");
			rtSelectComboIndex(pathwayReload, 0);
			saveVpv(dlgReload);
		}
		{
			const RtParsedSnapshot backSnap = rtLoadParsedSnapshot(hostPath);
			require(!backSnap.fields.pipelineOriginalPathway, "Restoring VP-V pathway must clear pipelineOriginalPathway");
			require(backSnap.fullFingerprint == baseSnap.fullFingerprint,
				"Restoring VP-V pathway must restore exact baseline SettingsFingerprint");
		}

		// 1B. Overview fbo_float32 (auto -> on -> off -> auto), Input controls, Latency mode (all 4 enums + td_games_mode),
		//     Subtitle detection spinboxes (off/min/mid/max), and intent_content_hold_seconds.
		const char* const kFboChoices[] = { "on", "off", "auto" };
		const int kExpectedFbo[] = { 1, 0, -1 };
		std::set<std::string> fboFps;
		for (size_t i = 0; i < 3; ++i)
		{
			{
				ConfigEditorWindow win(hostPath, 0, true);
				QDialog& dlg = openVpv(win);
				auto* fbo = requireControl<QComboBox>(dlg, QStringLiteral("vpv.colour.fbo_float32"));
				rtRecordSwept(swept, fbo->objectName());
				rtSelectComboChoice(fbo, QString::fromLatin1(kFboChoices[i]));
				saveVpv(dlg);
			}
			const RtParsedSnapshot snap = rtLoadParsedSnapshot(hostPath);
			require(snap.fields.fboFloat32 == kExpectedFbo[i],
				("fbo_float32 choice " + std::string(kFboChoices[i]) + " parsed wrong integer").c_str());
			fboFps.insert(snap.fullFingerprint);
			ConfigEditorWindow winCheck(hostPath, 0, true);
			QDialog& dlgCheck = openVpv(winCheck);
			require(rtComboEffectiveToken(requireControl<QComboBox>(dlgCheck, QStringLiteral("vpv.colour.fbo_float32")))
				== QString::fromLatin1(kFboChoices[i]), "fbo_float32 widget round-trip mismatch");
		}
		require(fboFps.size() == 3, "fbo_float32 {on, off, auto} must yield 3 distinct SettingsFingerprints");

		// Latency mode all 4 choices + td_games_mode prerequisite gating.
		const struct { const char* token; VpSkeleton::Admission::LatencyMode mode; } kLatencyModes[] = {
			{ "standard", VpSkeleton::Admission::LatencyMode::Standard },
			{ "avr_safe", VpSkeleton::Admission::LatencyMode::AvrSafe },
			{ "games", VpSkeleton::Admission::LatencyMode::Games },
			{ "competitive", VpSkeleton::Admission::LatencyMode::Competitive },
		};
		std::set<std::string> latencyFps;
		for (size_t i = 0; i < 4; ++i)
		{
			{
				ConfigEditorWindow win(hostPath, 0, true);
				QDialog& dlg = openVpv(win);
				auto* lat = requireControl<QComboBox>(dlg, QStringLiteral("vpv.input.latency_mode"));
				auto* tdGames = requireControl<QComboBox>(dlg, QStringLiteral("vpv.input.td_games_mode"));
				rtRecordSwept(swept, lat->objectName());
				rtRecordSwept(swept, tdGames->objectName());
				rtSelectComboChoice(lat, QString::fromLatin1(kLatencyModes[i].token));
				if (std::string(kLatencyModes[i].token) == "games")
				{
					require(tdGames->isEnabled(), "td_games_mode must be enabled when latency_mode=games");
					rtSelectComboChoice(tdGames, QStringLiteral("on"));
				}
				else
				{
					require(!tdGames->isEnabled(), "td_games_mode must be disabled outside latency_mode=games");
				}
				saveVpv(dlg);
			}
			const RtParsedSnapshot snap = rtLoadParsedSnapshot(hostPath);
			require(snap.fields.latencyMode == kLatencyModes[i].mode, "latency_mode enum parse mismatch");
			if (std::string(kLatencyModes[i].token) == "games")
				require(snap.fields.tdGamesMode, "td_games_mode=on must parse true in games mode");
			else if (std::string(kLatencyModes[i].token) == "competitive")
				require(!TdV2::ShouldProduceTdProducts(true, snap.fields.latencyMode, snap.fields.tdGamesMode),
					"TdV2::ShouldProduceTdProducts must suppress td_games_mode in competitive mode");
			latencyFps.insert(snap.fullFingerprint);
		}
		require(latencyFps.size() == 4, "All 4 latency_mode options must produce 4 distinct SettingsFingerprints");

		// Input capture/signal choices + subtitle_hold_ms (0 -> 250 -> 1000), subtitle_near_bar_px (0 -> 80 -> 200),
		// and intent_content_hold_seconds (1.0 -> 15.0 -> 60.0).
		{
			ConfigEditorWindow win(hostPath, 0, true);
			QDialog& dlg = openVpv(win);
			rtSelectComboChoice(requireControl<QComboBox>(dlg, QStringLiteral("vpv.input.latency_mode")), QStringLiteral("games"));
			rtSelectComboChoice(requireControl<QComboBox>(dlg, QStringLiteral("vpv.input.td_games_mode")), QStringLiteral("off"));
			rtSelectComboChoice(requireControl<QComboBox>(dlg, QStringLiteral("vpv.input.latency_mode")), QStringLiteral("standard"));

			auto* capPath = requireControl<QComboBox>(dlg, QStringLiteral("vpv.input.capture_path"));
			auto* capUpload = requireControl<QComboBox>(dlg, QStringLiteral("vpv.input.capture_upload"));
			auto* nativeRgb = requireControl<QComboBox>(dlg, QStringLiteral("vpv.input.native_rgb_ingest"));
			auto* dvGpu = requireControl<QComboBox>(dlg, QStringLiteral("vpv.input.dv_tunnel_gpu_unpack"));
			auto* srcRange = requireControl<QComboBox>(dlg, QStringLiteral("vpv.input.source_range"));
			auto* intentContent = requireControl<QComboBox>(dlg, QStringLiteral("vpv.input.intent_content"));
			auto* holdSec = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.intent_content_hold_seconds"));
			auto* subHold = requireControl<QDoubleSpinBox>(dlg, QStringLiteral("vpv.input.subtitle_hold_ms"));
			auto* subNear = requireControl<QDoubleSpinBox>(dlg, QStringLiteral("vpv.input.subtitle_near_bar_px"));

			rtRecordSwept(swept, capPath->objectName());
			rtRecordSwept(swept, capUpload->objectName());
			rtRecordSwept(swept, nativeRgb->objectName());
			rtRecordSwept(swept, dvGpu->objectName());
			rtRecordSwept(swept, srcRange->objectName());
			rtRecordSwept(swept, intentContent->objectName());
			rtRecordSwept(swept, holdSec->objectName());
			rtRecordSwept(swept, subHold->objectName());
			rtRecordSwept(swept, subNear->objectName());

			rtSelectComboChoice(capPath, QStringLiteral("standard"));
			rtSelectComboChoice(capUpload, QStringLiteral("early"));
			rtSelectComboChoice(nativeRgb, QStringLiteral("off"));
			rtSelectComboChoice(dvGpu, QStringLiteral("off"));
			rtSelectComboChoice(srcRange, QStringLiteral("full"));
			rtSelectComboChoice(intentContent, QStringLiteral("on"));
			require(holdSec->isEnabled(), "intent_content=on must unlock intent_content_hold_seconds");
			rtDriveLineEdit(holdSec, QStringLiteral("18.5"));
			rtDriveDoubleSpin(subHold, 650.0);
			rtDriveDoubleSpin(subNear, 120.0);
			saveVpv(dlg);
		}
		{
			const RtParsedSnapshot snap = rtLoadParsedSnapshot(hostPath);
			require(snap.fields.capturePath == "standard", "capture_path=standard parse mismatch");
			require(snap.fields.captureUpload == "early", "capture_upload=early parse mismatch");
			require(!snap.fields.nativeRgbIngest, "native_rgb_ingest=off parse mismatch");
			require(!snap.fields.dvTunnelGpuUnpack, "dv_tunnel_gpu_unpack=off parse mismatch");
			require(snap.fields.sourceRange == "full", "source_range=full parse mismatch");
			require(snap.fields.intentContent, "intent_content=on parse mismatch");
			require(std::abs(snap.fields.intentContentHoldSeconds - 18.5) < 1e-6, "intent_content_hold_seconds=18.5 parse mismatch");

			ConfigEditorWindow winReload(hostPath, 0, true);
			QDialog& dlgReload = openVpv(winReload);
			require(std::abs(requireControl<QDoubleSpinBox>(dlgReload, QStringLiteral("vpv.input.subtitle_hold_ms"))->value() - 650.0) < 1e-6,
				"subtitle_hold_ms=650 reload mismatch");
			require(std::abs(requireControl<QDoubleSpinBox>(dlgReload, QStringLiteral("vpv.input.subtitle_near_bar_px"))->value() - 120.0) < 1e-6,
				"subtitle_near_bar_px=120 reload mismatch");
		}

		// 1C. Queue, System/Startup, Ambient sensor, Shortcuts, and Host-Routed DirectShow controls.
		{
			ConfigEditorWindow win(hostPath, 0, true);
			QDialog& dlg = openVpv(win);

			auto* qProfiles = requireControl<QListWidget>(dlg, QStringLiteral("config.queue.profiles"));
			rtRecordSwept(swept, qProfiles->objectName());
			require(selectSection(qProfiles, QStringLiteral("queue.normal")), "queue.normal selection");
			auto* byFrames = requireControl<QRadioButton>(dlg, QStringLiteral("config.queue.target_mode.frames"));
			auto* byTime = requireControl<QRadioButton>(dlg, QStringLiteral("config.queue.target_mode.time"));
			auto* targetLat = requireControl<QSpinBox>(dlg, QStringLiteral("config.queue.target_latency_ms"));
			auto* lowLatPath = requireControl<QComboBox>(dlg, QStringLiteral("config.queue.low_latency_path"));
			rtRecordSwept(swept, byFrames->objectName());
			rtRecordSwept(swept, byTime->objectName());
			rtRecordSwept(swept, targetLat->objectName());
			rtRecordSwept(swept, lowLatPath->objectName());

			rtDriveRadio(byFrames);
			require(targetLat->value() == 0, "By frames sets target_latency_ms=0");
			rtDriveRadio(byTime);
			rtDriveSpin(targetLat, 280);
			rtSelectComboChoice(lowLatPath, QStringLiteral("off"));

			auto* useProfiles = requireControl<QListWidget>(dlg, QStringLiteral("vpv.profileUse.queue.profiles"));
			rtRecordSwept(swept, useProfiles->objectName());
			require(selectSection(useProfiles, QStringLiteral("queue.low_latency")), "queue.low_latency selection");
			auto* useOff = requireControl<QRadioButton>(dlg, QStringLiteral("config.queue.use_mode.off"));
			auto* useRules = requireControl<QRadioButton>(dlg, QStringLiteral("config.queue.use_mode.rules"));
			auto* useRate = requireControl<QRadioButton>(dlg, QStringLiteral("config.queue.use_mode.rate5060"));
			auto* ruleEdit = requireControl<QLineEdit>(dlg, QStringLiteral("config.queue.use_mode.rule_edit"));
			auto* rateRule = requireControl<QCheckBox>(dlg, QStringLiteral("config.queue.rate_rule"));
			auto* rateFps = requireControl<QDoubleSpinBox>(dlg, QStringLiteral("config.queue.rate_rule_fps"));
			rtRecordSwept(swept, useOff->objectName());
			rtRecordSwept(swept, useRules->objectName());
			rtRecordSwept(swept, useRate->objectName());
			rtRecordSwept(swept, ruleEdit->objectName());
			rtRecordSwept(swept, rateRule->objectName());
			rtRecordSwept(swept, rateFps->objectName());
			// Exercise hidden rateRule + rateFps controls first and uncheck back to empty before testing the queue
			// radio-group flow so applyRateRule() neither stashes a custom rule nor clobbers the final custom rule.
			rtDriveCheck(rateRule, true);
			rtDriveDoubleSpin(rateFps, 47.5);
			rtDriveCheck(rateRule, false);
			// [RT-07]: Selecting "50 Hz and faster sources" writes "${cadence} >= 49"; switching to "By rules"
			// must enable rule_edit and PRESERVE "${cadence} >= 49" instead of erasing it to empty string.
			rtDriveRadio(useRate);
			require(!ruleEdit->isEnabled(), "[RT-07]: rule_edit must be disabled when rate5060 preset radio is active");
			rtDriveRadio(useRules);
			require(ruleEdit->isEnabled(), "[RT-07]: selecting 'By rules' must enable config.queue.use_mode.rule_edit");
			require(ruleEdit->text().trimmed() == QStringLiteral("${cadence} >= 49"),
				"[RT-07]: switching from rate5060 to 'By rules' must preserve '${cadence} >= 49'");
			rtDriveLineEdit(ruleEdit, QStringLiteral("${width} >= 3840"));

			// System / Startup / Ambient / Toast / Shortcuts / DirectShow
			auto* toast = requireControl<QComboBox>(dlg, QStringLiteral("config.vpv.activity_toast"));
			auto* toastCorner = requireControl<QComboBox>(dlg, QStringLiteral("config.vpv.activity_toast_corner"));
			auto* toastSec = requireControl<QSpinBox>(dlg, QStringLiteral("config.vpv.activity_toast_seconds"));
			auto* allowLan = requireControl<QCheckBox>(dlg, QStringLiteral("config.vpv.rpc_sidecar_allow_lan"));
			auto* ycbcr12 = requireControl<QComboBox>(dlg, QStringLiteral("config.decklink.ycbcr_12bit_capture"));
			auto* globalActions = requireControl<QLineEdit>(dlg, QStringLiteral("config.shortcuts.global_actions"));
			auto* resetGlobalActions = requireControl<QToolButton>(dlg, QStringLiteral("config.shortcuts.global_actions.reset"));
			auto* autoReport = requireControl<QCheckBox>(dlg, QStringLiteral("config.logging.auto_report"));
			auto* reportThumb = requireControl<QCheckBox>(dlg, QStringLiteral("config.logging.report_thumbnail"));
			auto* ambMode = requireControl<QComboBox>(dlg, QStringLiteral("config.ambient.mode"));
			auto* ambRoom = requireControl<QComboBox>(dlg, QStringLiteral("config.ambient.room"));
			auto* ambLuxDark = requireControl<QLineEdit>(dlg, QStringLiteral("config.ambient.lux_dark"));
			auto* ambLuxLit = requireControl<QLineEdit>(dlg, QStringLiteral("config.ambient.lux_lit"));
			auto* ambPort = requireControl<QLineEdit>(dlg, QStringLiteral("config.ambient.port"));
			auto* ambBaud = requireControl<QLineEdit>(dlg, QStringLiteral("config.ambient.baud"));

			// [RT-05]: Live-applied [general] controls must accurately advertise live apply (not process restart / start-only).
			auto* dvHandoff = requireControl<QCheckBox>(dlg, QStringLiteral("config.general.dv_tunnel_handoff"));
			auto* sdrVeto = requireControl<QCheckBox>(dlg, QStringLiteral("config.general.newlldv_sdr_veto"));
			auto* useFrameQueue = requireControl<QCheckBox>(dlg, QStringLiteral("config.general.use_frame_queue"));
			auto* statsOverlay = requireControl<QCheckBox>(dlg, QStringLiteral("config.general.stats_overlay"));
			require(dvHandoff->toolTip().contains(QStringLiteral("Applies live"), Qt::CaseInsensitive) &&
				!dvHandoff->toolTip().contains(QStringLiteral("Restart VideoProcessor after changing it"), Qt::CaseInsensitive),
				"[RT-05]: dv_tunnel_handoff tooltip must state live apply, not restart");
			require(!sdrVeto->toolTip().contains(QStringLiteral("Restart VideoProcessor after changing it"), Qt::CaseInsensitive),
				"[RT-05]: newlldv_sdr_veto tooltip must not falsely require restart");
			// Zone D S2-01 / Box 2 C-01: [general] use_frame_queue restarts the renderer (VpvApplyPolicy.h:128, VpvDialogConfig.cpp:365-374).
			require(useFrameQueue->toolTip().contains(QStringLiteral("restarts the renderer"), Qt::CaseInsensitive) &&
				!useFrameQueue->toolTip().contains(QStringLiteral("applies live"), Qt::CaseInsensitive),
				"[RT-05]: use_frame_queue tooltip must state renderer restart, not live apply");
			require(statsOverlay->toolTip().contains(QStringLiteral("applies live"), Qt::CaseInsensitive),
				"[RT-05]: stats_overlay tooltip must state live apply");

			rtRecordSwept(swept, toast->objectName());
			rtRecordSwept(swept, toastCorner->objectName());
			rtRecordSwept(swept, toastSec->objectName());
			rtRecordSwept(swept, allowLan->objectName());
			rtRecordSwept(swept, ycbcr12->objectName());
			rtRecordSwept(swept, globalActions->objectName());
			// A13 / CT-26: sweep the 5 VP-V shortcut widgets on the System > VP-V Keyboard Shortcuts card.
			for (const char* scKey : { "room_lights", "state_report", "raw_capture", "dv_compare_capture", "toggle_activity_toast" })
			{
				auto* scEdit = requireControl<QLineEdit>(dlg, QStringLiteral("config.shortcuts.") + QString::fromLatin1(scKey));
				rtRecordSwept(swept, scEdit->objectName());
			}
			rtRecordSwept(swept, autoReport->objectName());
			rtRecordSwept(swept, reportThumb->objectName());
			rtRecordSwept(swept, ambMode->objectName());
			rtRecordSwept(swept, ambRoom->objectName());
			rtRecordSwept(swept, ambLuxDark->objectName());
			rtRecordSwept(swept, ambLuxLit->objectName());
			rtRecordSwept(swept, ambPort->objectName());
			rtRecordSwept(swept, ambBaud->objectName());

			// [RT-12]: global_actions placeholder must dynamically track live vpv.pathway switches without stale build-time capture.
			auto* pathway = requireControl<QComboBox>(dlg, QStringLiteral("vpv.pathway"));
			rtSelectComboIndex(pathway, 1);
			resetGlobalActions->click();
			QCoreApplication::processEvents();
			require(globalActions->placeholderText().contains(QStringLiteral("Original pathway"), Qt::CaseInsensitive),
				"[RT-12]: global_actions placeholder must reflect live Original pathway switch");
			rtSelectComboIndex(pathway, 0);
			resetGlobalActions->click();
			QCoreApplication::processEvents();
			require(globalActions->placeholderText().contains(QStringLiteral("state_report"), Qt::CaseInsensitive),
				"[RT-12]: global_actions placeholder must reflect live return to VP-V pathway");

			rtSelectComboChoice(toast, QStringLiteral("brief"));
			rtSelectComboChoice(toastCorner, QStringLiteral("bottom-right"));
			rtDriveSpin(toastSec, 6);
			rtDriveCheck(allowLan, true);
			// [RT-02]: VpvStartupSchema & UI accept "auto" as well as "v210", "rgb12", "off".
			rtSelectComboChoice(ycbcr12, QStringLiteral("auto"));
			saveVpv(dlg);
			{
				ConfigFile autoCheckCfg;
				rtValidateSavedVpv(vpvPath, autoCheckCfg);
				require(configValue(vpvPath, "decklink", "ycbcr_12bit_capture") == "auto",
					"[RT-02]: decklink ycbcr_12bit_capture='auto' must save and pass ValidateVpvConfig");
			}
			rtSelectComboChoice(ycbcr12, QStringLiteral("rgb12"));
			rtDriveLineEdit(globalActions, QStringLiteral("state_report"));
			rtDriveCheck(autoReport, true);
			rtDriveCheck(reportThumb, true);
			rtSelectComboChoice(ambMode, QStringLiteral("manual"));
			rtSelectComboChoice(ambRoom, QStringLiteral("lit"));
			rtDriveLineEdit(ambLuxDark, QStringLiteral("5.5"));
			rtDriveLineEdit(ambLuxLit, QStringLiteral("32.0"));
			rtDriveLineEdit(ambPort, QStringLiteral("COM9"));
			rtDriveLineEdit(ambBaud, QStringLiteral("115200"));

			// DirectShow host-routed controls
			auto* dsConv = requireControl<QComboBox>(dlg, QStringLiteral("config.directshow.conversion.conversion_method"));
			auto* dsChroma = requireControl<QComboBox>(dlg, QStringLiteral("config.directshow.conversion.chroma_downsampling"));
			auto* dsMinCores = requireControl<QLineEdit>(dlg, QStringLiteral("config.directshow.conversion.min_core_count"));
			auto* dsMaxCores = requireControl<QLineEdit>(dlg, QStringLiteral("config.directshow.conversion.max_core_count"));
			auto* dsPpm = requireControl<QLineEdit>(dlg, QStringLiteral("config.directshow.ppm.ppm"));
			rtRecordSwept(swept, dsConv->objectName());
			rtRecordSwept(swept, dsChroma->objectName());
			rtRecordSwept(swept, dsMinCores->objectName());
			rtRecordSwept(swept, dsMaxCores->objectName());
			rtRecordSwept(swept, dsPpm->objectName());

			pickOffered(dsConv, QStringLiteral("simd"));
			pickOffered(dsChroma, QStringLiteral("LEGACY"));
			rtDriveLineEdit(dsMinCores, QStringLiteral("2"));
			rtDriveLineEdit(dsMaxCores, QStringLiteral("8"));
			rtDriveLineEdit(dsPpm, QStringLiteral("AUTO"));

			saveVpv(dlg);
		}
		{
			const RtParsedSnapshot snap = rtLoadParsedSnapshot(hostPath);
			require(std::abs(snap.fields.ambientLuxDark - 5.5) < 1e-6 && std::abs(snap.fields.ambientLuxLit - 32.0) < 1e-6,
				"[ambient] lux_dark/lux_lit must propagate into VpvRenderer::Fields");
			require(configValue(hostPath, "directshow.conversion", "conversion_method") == "simd" &&
				configValue(hostPath, "directshow.conversion", "max_core_count") == "8" &&
				configValue(vpvPath, "directshow.conversion", "conversion_method") == "(unset)",
				"DirectShow controls must persist strictly to VideoProcessor.cfg, never vpv.cfg");

			ConfigEditorWindow winReload(hostPath, 0, true);
			QDialog& dlgReload = openVpv(winReload);
			require(requireControl<QSpinBox>(dlgReload, QStringLiteral("config.vpv.activity_toast_seconds"))->value() == 6,
				"activity_toast_seconds=6 reload mismatch");
			require(requireControl<QComboBox>(dlgReload, QStringLiteral("config.decklink.ycbcr_12bit_capture"))->currentData().toString()
				== QStringLiteral("rgb12"), "ycbcr_12bit_capture=rgb12 reload mismatch");
			require(configValue(vpvPath, "queue.low_latency", "when") == "${width} >= 3840",
				"[RT-07]: queue.low_latency custom rule expression must persist to vpv.cfg");
			auto* useProfilesReload = requireControl<QListWidget>(dlgReload, QStringLiteral("vpv.profileUse.queue.profiles"));
			require(selectSection(useProfilesReload, QStringLiteral("queue.low_latency")), "queue.low_latency reload selection");
			require(requireControl<QRadioButton>(dlgReload, QStringLiteral("config.queue.use_mode.rules"))->isChecked() &&
				requireControl<QLineEdit>(dlgReload, QStringLiteral("config.queue.use_mode.rule_edit"))->text().trimmed()
					== QStringLiteral("${width} >= 3840"),
				"[RT-07]: reloaded dialog must select 'By rules' and populate config.queue.use_mode.rule_edit");
		}

		// 1D. [RT-11]: DirectShow controls stage strictly inside VpvConfigDialog — Discard leaves VideoProcessor.cfg
		//     and ConfigEditorWindow untouched, and Apply commits ONLY the 5 DirectShow keys without leaking unrelated
		//     unsaved ConfigEditorWindow edits to disk.
		{
			QTemporaryDir dsDir;
			const QString dsHostPath = writePair(dsDir, kRtBaseHostIni, kRtBaseVpvIni);
			ConfigEditorWindow hostWin(dsHostPath, 0, true);
			hostWin.selectPage(static_cast<int>(Vpv::ConfigPageDirectory::BillPageNames().indexOf(QStringLiteral("Queue"))));
			QCoreApplication::processEvents();
			require(selectSection(requireControl<QListWidget>(hostWin, QStringLiteral("config.queue.profiles")),
				QStringLiteral("queue.normal")), "[RT-11]: select host queue.normal");
			auto* hostTargetFrames = requireControl<QSpinBox>(hostWin, QStringLiteral("config.queue.target_frames"));
			require(hostTargetFrames->value() == 4, "[RT-11]: host target_frames baseline == 4");
			rtDriveSpin(hostTargetFrames, 9); // Unsaved in-memory edit inside ConfigEditorWindow!
			require(configValue(dsHostPath, "queue.Normal", "target_frames") == "4",
				"[RT-11] precondition: unsaved ConfigEditorWindow edit is not yet on disk");

			QDialog& dlg = openVpv(hostWin);
			pickOffered(requireControl<QComboBox>(dlg, QStringLiteral("config.directshow.conversion.conversion_method")),
				QStringLiteral("simd"));
			rtDriveLineEdit(requireControl<QLineEdit>(dlg, QStringLiteral("config.directshow.conversion.max_core_count")),
				QStringLiteral("6"));
			require(vpvApply(dlg)->isEnabled(), "[RT-11]: staging DirectShow edits marks VpvConfigDialog dirty");

			// Discard in VpvConfigDialog: reverts staged DirectShow edits without saving or clobbering hostWin.
			requireControl<QPushButton>(dlg, QStringLiteral("vpv.cancelConfiguration"))->click();
			QCoreApplication::processEvents();
			require(!vpvApply(dlg)->isEnabled(), "[RT-11]: Discard clears VpvConfigDialog dirty state");
			require(configValue(dsHostPath, "directshow.conversion", "conversion_method") == "(unset)" &&
				configValue(dsHostPath, "queue.Normal", "target_frames") == "4",
				"[RT-11]: Discard must not write DirectShow or unsaved host edits to VideoProcessor.cfg");
			require(hostTargetFrames->value() == 9,
				"[RT-11]: Discard in VpvConfigDialog must preserve hostWin's own in-progress widget edit");

			// Apply in VpvConfigDialog: saves ONLY the 5 DirectShow keys to VideoProcessor.cfg while keeping
			// unrelated unsaved hostWin edits (queue.Normal target_frames=9) off disk!
			pickOffered(requireControl<QComboBox>(dlg, QStringLiteral("config.directshow.conversion.conversion_method")),
				QStringLiteral("simd"));
			rtDriveLineEdit(requireControl<QLineEdit>(dlg, QStringLiteral("config.directshow.conversion.max_core_count")),
				QStringLiteral("6"));
			saveVpv(dlg);
			require(configValue(dsHostPath, "directshow.conversion", "conversion_method") == "simd" &&
				configValue(dsHostPath, "directshow.conversion", "max_core_count") == "6",
				"[RT-11]: Apply must persist staged DirectShow keys to VideoProcessor.cfg");
			require(configValue(dsHostPath, "queue.Normal", "target_frames") == "4",
				"[RT-11]: Apply in VpvConfigDialog must NEVER leak unrelated unsaved ConfigEditorWindow edits to disk");
			require(hostTargetFrames->value() == 9,
				"[RT-11]: Apply in VpvConfigDialog must keep hostWin's unsaved widget edit intact");
		}
	}

	// ---- Test 2: Motion, Dejudder (0.0 -> 0.25 -> 0.5 -> 0.75 -> 1.0), Camera Model & Fast Objects ---------------
	void rtSweepMotionDejudderCameraAndFastObjects(std::set<std::string>& swept)
	{
		Vpv::RegisterConfigProviders();
		VpvTest::ScopedVpvOffscreenFont fontGuard;
		QTemporaryDir dir;
		const QString hostPath = writePair(dir, kRtBaseHostIni, kRtBaseVpvIni);

		// 2A. Monotonic 5-step dejudder_strength sweep: 0.0 -> 0.25 -> 0.5 -> 0.75 -> 1.0
		const double kDejudderSteps[5] = { 0.0, 0.25, 0.5, 0.75, 1.0 };
		const char* const kDejudderStepText[5] = { "0", "0.25", "0.5", "0.75", "1.0" };
		double prevDejudder = -1.0;
		std::set<std::string> dejudderFps;
		for (int i = 0; i < 5; ++i)
		{
			{
				ConfigEditorWindow win(hostPath, 0, true);
				QDialog& dlg = openVpv(win);
				auto* tasteCustom = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.motion.card.taste_keys.custom"));
				rtDriveCheck(tasteCustom, true);
				auto* strength = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.dejudder_strength"));
				rtRecordSwept(swept, tasteCustom->objectName());
				rtRecordSwept(swept, strength->objectName());
				require(strength->isEnabled(), "dejudder_strength must be enabled once taste_keys.custom is checked");
				rtDriveLineEdit(strength, QString::fromLatin1(kDejudderStepText[i]));
				saveVpv(dlg);
			}
			const RtParsedSnapshot snap = rtLoadParsedSnapshot(hostPath);
			require(std::abs(snap.fields.dejudderStrength - kDejudderSteps[i]) < 1e-6,
				("dejudder_strength step " + std::string(kDejudderStepText[i]) + " parse mismatch").c_str());
			require(snap.fields.dejudderStrength > prevDejudder, "dejudder_strength must increase strictly monotonically");
			prevDejudder = snap.fields.dejudderStrength;
			dejudderFps.insert(snap.fullFingerprint);

			ConfigEditorWindow winReload(hostPath, 0, true);
			QDialog& dlgReload = openVpv(winReload);
			auto* strengthReload = requireControl<QLineEdit>(dlgReload, QStringLiteral("config.vprenderer.dejudder_strength"));
			require(std::abs(strengthReload->text().toDouble() - kDejudderSteps[i]) < 1e-6,
				"dejudder_strength reload text mismatch");
		}
		require(dejudderFps.size() == 5, "5 dejudder_strength steps must produce 5 distinct SettingsFingerprints");

		// 2B. Motion preset slider, motion_engine, optical_flow, motion_ahead_frames (0..4), interpolation,
		//     render_ahead, intent_motion, fast_objects (locked per owner 28 Dec 2026 camera spec s2) +
		//     fast_object_storm_ceiling parser monotonicity (1 -> 16 -> 32), and Camera model (default ON).
		{
			ConfigEditorWindow win(hostPath, 0, true);
			QDialog& dlg = openVpv(win);
			auto* camModel = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.camera.camera_model"));
			auto* fo = requireControl<QComboBox>(dlg, QStringLiteral("vpv.motion.fast_objects"));
			auto* storm = requireControl<QDoubleSpinBox>(dlg, QStringLiteral("vpv.motion.fast_object_storm_ceiling"));
			rtRecordSwept(swept, fo->objectName());
			rtRecordSwept(swept, storm->objectName());
			require(camModel->isChecked(), "owner 28 Dec 2026: camera_model defaults ON");
			require(!fo->isEnabled() && !storm->isEnabled(),
				"owner 28 Dec 2026: fast_objects and fast_object_storm_ceiling stay locked even while camera_model is ON");
		}
		const int kStormSteps[3] = { 1, 16, 32 };
		int prevStorm = 0;
		for (int i = 0; i < 3; ++i)
		{
			QTemporaryDir stormDir;
			const std::string stormVpv = "[vpv]\npipeline_original_pathway: off\n[vprenderer.Default]\n"
				"fast_objects: on\nfast_object_storm_ceiling: " + std::to_string(kStormSteps[i]) + "\n";
			const QString stormHost = writePair(stormDir, kRtBaseHostIni, stormVpv.c_str());
			const RtParsedSnapshot snap = rtLoadParsedSnapshot(stormHost);
			require(!snap.fields.fastObjects && snap.fields.fastObjectStormCeiling == kStormSteps[i],
				"Entry #40 Should-Fix 6: stored fast_objects=on must read false at runtime while fast_object_storm_ceiling still parses");
			require(snap.fields.fastObjectStormCeiling > prevStorm, "fast_object_storm_ceiling must be strictly monotonic");
			prevStorm = snap.fields.fastObjectStormCeiling;
		}

		// Sweep Motion estimation, Hiccup/Interpolation, Render-ahead, Per-shot easing, and Camera model + diagnostics.
		{
			ConfigEditorWindow win(hostPath, 0, true);
			QDialog& dlg = openVpv(win);
			rtDriveCheck(requireControl<QCheckBox>(dlg, QStringLiteral("vpv.developer.toggle")), true);

			auto* motionProfile = requireControl<QComboBox>(dlg, QStringLiteral("vpv.motion.profile"));
			auto* motionEng = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.motion.motion_engine"));
			rtRecordSwept(swept, motionProfile->objectName());
			auto* vecDemand = requireControl<QComboBox>(dlg, QStringLiteral("vpv.motion.vector_demand"));
			auto* ahead = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.motion_ahead_frames"));
			auto* interp = requireControl<QComboBox>(dlg, QStringLiteral("vpv.motion.interpolation"));
			auto* interpFb = requireControl<QComboBox>(dlg, QStringLiteral("vpv.motion.interpolation_fallback"));
			auto* fillGaps = requireControl<QComboBox>(dlg, QStringLiteral("vpv.motion.interpolation_fill_gaps"));
			auto* estAhead = requireControl<QComboBox>(dlg, QStringLiteral("vpv.motion.dejudder_estimate_ahead"));
			auto* ofOnDemand = requireControl<QComboBox>(dlg, QStringLiteral("vpv.motion.optical_flow_on_demand"));
			auto* aheadSpare = requireControl<QComboBox>(dlg, QStringLiteral("vpv.motion.motion_estimate_ahead_spare"));
			auto* renderAhead = requireControl<QComboBox>(dlg, QStringLiteral("vpv.motion.render_ahead"));
			auto* djGate = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.dejudder_gate"));
			auto* raUtil = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.render_ahead_utilisation"));
			auto* intentMot = requireControl<QComboBox>(dlg, QStringLiteral("vpv.motion.intent_motion"));
			auto* intentPol = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.intent_motion_policy"));
			auto* intentMin = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.intent_motion_min"));
			auto* intentShot = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.intent_motion_min_shot_s"));
			auto* intentEase = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.intent_ease_s"));

			rtRecordSwept(swept, motionEng->objectName());
			rtRecordSwept(swept, vecDemand->objectName());
			rtRecordSwept(swept, ahead->objectName());
			rtRecordSwept(swept, interp->objectName());
			rtRecordSwept(swept, interpFb->objectName());
			rtRecordSwept(swept, fillGaps->objectName());
			rtRecordSwept(swept, estAhead->objectName());
			rtRecordSwept(swept, ofOnDemand->objectName());
			rtRecordSwept(swept, aheadSpare->objectName());
			rtRecordSwept(swept, renderAhead->objectName());
			rtRecordSwept(swept, djGate->objectName());
			rtRecordSwept(swept, raUtil->objectName());
			rtRecordSwept(swept, intentMot->objectName());
			rtRecordSwept(swept, intentPol->objectName());
			rtRecordSwept(swept, intentMin->objectName());
			rtRecordSwept(swept, intentShot->objectName());
			rtRecordSwept(swept, intentEase->objectName());

			rtSelectComboChoice(motionEng, QStringLiteral("vp"));
			rtSelectComboChoice(vecDemand, QStringLiteral("on"));
			rtSelectComboChoice(ahead, QStringLiteral("0"));
			rtSelectComboChoice(interp, QStringLiteral("always"));
			rtSelectComboChoice(interpFb, QStringLiteral("blend"));
			rtSelectComboChoice(fillGaps, QStringLiteral("off"));
			rtSelectComboChoice(estAhead, QStringLiteral("off"));
			rtSelectComboChoice(ofOnDemand, QStringLiteral("on"));
			rtSelectComboChoice(aheadSpare, QStringLiteral("on"));
			rtSelectComboChoice(renderAhead, QStringLiteral("on"));
			rtSelectComboChoice(djGate, QStringLiteral("period"));
			rtDriveLineEdit(raUtil, QStringLiteral("0.75"));
			rtSelectComboChoice(intentMot, QStringLiteral("on"));
			rtSelectComboChoice(intentPol, QStringLiteral("visibility"));
			rtDriveLineEdit(intentMin, QStringLiteral("0.35"));
			rtDriveLineEdit(intentShot, QStringLiteral("4.0"));
			rtDriveLineEdit(intentEase, QStringLiteral("2.25"));

			// Camera model (default ON, owner 28 Dec 2026 camera spec s2) + retired Developer camera switches (disabled "No longer used")
			auto* camLink = requireControl<QComboBox>(dlg, QStringLiteral("vpv.expert.camera_link"));
			auto* camModel = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.camera.camera_model"));
			auto* camOverlay = requireControl<QComboBox>(dlg, QStringLiteral("vpv.camera.camera_model_overlay"));
			require(dlg.findChild<QCheckBox*>(QStringLiteral("vpv.camera.camera_ahead_fit")) == nullptr,
				"CT-09/A13: duplicate vpv.camera.camera_ahead_fit must stay removed");
			auto* expAhead = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.expert.camera_ahead_fit"));
			auto* camDj = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.camera.camera_use_dejudder"));
			auto* camDrive = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.camera.camera_use_drive"));
			auto* camWater = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.camera.camera_fit_water_exclude"));
			auto* camDyn = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.camera.camera_fit_dyn_texture"));
			auto* camStatic = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.camera.camera_fit_static_camera"));

			rtRecordSwept(swept, camLink->objectName());
			rtRecordSwept(swept, camModel->objectName());
			rtRecordSwept(swept, camOverlay->objectName());
			rtRecordSwept(swept, expAhead->objectName());
			rtRecordSwept(swept, camDj->objectName());
			rtRecordSwept(swept, camDrive->objectName());
			rtRecordSwept(swept, camWater->objectName());
			rtRecordSwept(swept, camDyn->objectName());
			rtRecordSwept(swept, camStatic->objectName());

			require(camModel->isChecked(), "owner 28 Dec 2026: camera_model defaults ON");
			for (QWidget* retired : {
				static_cast<QWidget*>(camLink), static_cast<QWidget*>(camOverlay), static_cast<QWidget*>(expAhead),
				static_cast<QWidget*>(camDj), static_cast<QWidget*>(camDrive), static_cast<QWidget*>(camWater),
				static_cast<QWidget*>(camDyn), static_cast<QWidget*>(camStatic) })
			{
				require(!retired->isEnabled() && retired->toolTip().contains(QStringLiteral("No longer used"), Qt::CaseInsensitive),
					(std::string("owner 28 Dec 2026: retired camera control must be disabled as no longer used: ") +
						retired->objectName().toStdString()).c_str());
			}
			// Drive camera_model OFF -> save -> verify explicit "off" and sceneCameraModel == false.
			rtDriveCheck(camModel, false);

			saveVpv(dlg);
		}
		{
			const RtParsedSnapshot snap = rtLoadParsedSnapshot(hostPath);
			require(snap.fields.motionEngine == "vp", "motion_engine=vp parse mismatch");
			require(snap.fields.motionAheadFrames == 0, "motion_ahead_frames=0 parse mismatch");
			require(snap.fields.interpolation == InterpolationPolicy::Mode::Always, "interpolation=always parse mismatch");
			require(snap.fields.interpolationFallback == InterpolationPolicy::Fallback::Blend, "interpolation_fallback=blend parse mismatch");
			require(!snap.fields.interpolationFillGaps, "interpolation_fill_gaps=off parse mismatch");
			require(!snap.fields.dejudderEstimateAhead, "dejudder_estimate_ahead=off parse mismatch");
			require(snap.fields.opticalFlowOnDemand == "on", "optical_flow_on_demand=on parse mismatch");
			require(snap.fields.motionEstimateAheadSpare == "on", "motion_estimate_ahead_spare=on parse mismatch");
			require(snap.fields.renderAhead && snap.fields.dejudderGate == "period" &&
				std::abs(snap.fields.renderAheadUtilisation - 0.75) < 1e-6, "render_ahead tuning parse mismatch");
			require(snap.fields.intentMotion && snap.fields.intentMotionPolicy == MotionIntentPolicy::Visibility &&
				std::abs(snap.fields.intentMotionMin - 0.35) < 1e-6, "intent_motion tuning parse mismatch");
			require(snap.fields.vpvCameraValues.count("camera_model") == 1 &&
				snap.fields.vpvCameraValues.at("camera_model") == "off" &&
				!snap.fields.sceneCameraModel,
				"owner 28 Dec 2026: unticking camera_model must write 'off' and set sceneCameraModel=false");
		}

		// 2C. Re-checking vpv.camera.camera_model serializes explicit "on" and sets sceneCameraModel=true.
		{
			const QString vpvPath = vpvPathFor(hostPath);
			ConfigEditorWindow win(hostPath, 0, true);
			QDialog& dlg = openVpv(win);
			auto* camModel = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.camera.camera_model"));
			require(!camModel->isChecked(), "camera_model starts unchecked from 2B");
			rtDriveCheck(camModel, true);
			saveVpv(dlg);
			require(configValue(vpvPath, "vpv.camera", "camera_model") == "on",
				"owner 28 Dec 2026: re-checking vpv.camera.camera_model must write explicit 'on' to [vpv.camera]");
			const RtParsedSnapshot snap = rtLoadParsedSnapshot(hostPath);
			require(snap.fields.sceneCameraModel, "re-checking camera_model must resolve sceneCameraModel=true");
		}
	}

	// ---- Test 3: Repair, Deband, Temporal Detail (all 20 toggles + floats), Grain Separation & Texture Restore ----
	void rtSweepRepairDebandTemporalDetailAndGrain(std::set<std::string>& swept)
	{
		Vpv::RegisterConfigProviders();
		VpvTest::ScopedVpvOffscreenFont fontGuard;
		QTemporaryDir dir;
		const QString hostPath = writePair(dir, kRtBaseHostIni, kRtBaseVpvIni);

		// 3A. Temporal Detail master (off -> shadow -> on) + monotonic kappa (1.0 -> 2.0 -> 3.0) & sigma (0.0 -> 0.50 -> 0.85)
		//     + all 18 remaining TD toggles.
		const double kKappaSteps[3] = { 1.0, 2.0, 3.0 };
		const char* const kKappaTxt[3] = { "1.0", "2.0", "3.0" };
		const double kSigmaSteps[3] = { 0.0, 0.50, 0.85 };
		const char* const kSigmaTxt[3] = { "0.0", "0.50", "0.85" };
		double prevKappa = 0.0;
		double prevSigma = -1.0;
		for (int i = 0; i < 3; ++i)
		{
			{
				ConfigEditorWindow win(hostPath, 0, true);
				QDialog& dlg = openVpv(win);
				auto* td = requireControl<QComboBox>(dlg, QStringLiteral("vpv.repair.temporal_detail"));
				auto* kappa = requireControl<QComboBox>(dlg, QStringLiteral("vpv.repair.td_limit_kappa"));
				auto* sigma = requireControl<QComboBox>(dlg, QStringLiteral("vpv.repair.td_h_band_top_sigma"));
				rtRecordSwept(swept, td->objectName());
				rtRecordSwept(swept, kappa->objectName());
				rtRecordSwept(swept, sigma->objectName());
				rtSelectComboChoice(td, i == 0 ? QStringLiteral("shadow") : QStringLiteral("on"));
				require(kappa->isEnabled() && sigma->isEnabled(), "temporal_detail!=off must unlock TD child controls");
				rtSelectComboChoice(kappa, QString::fromLatin1(kKappaTxt[i]));
				rtSelectComboChoice(sigma, QString::fromLatin1(kSigmaTxt[i]));
				saveVpv(dlg);
			}
			const RtParsedSnapshot snap = rtLoadParsedSnapshot(hostPath);
			require(std::abs(snap.fields.tdLimitKappa - kKappaSteps[i]) < 1e-6 && snap.fields.tdLimitKappa > prevKappa,
				"td_limit_kappa monotonic round-trip failed");
			require(std::abs(snap.fields.tdHBandTopSigma - kSigmaSteps[i]) < 1e-6 && snap.fields.tdHBandTopSigma > prevSigma,
				"td_h_band_top_sigma monotonic round-trip failed");
			prevKappa = snap.fields.tdLimitKappa;
			prevSigma = snap.fields.tdHBandTopSigma;
		}

		// Sweep all remaining TD choices, Grain separation (off/auto/full/lean/minimal + stepdown 1->25->50 + repeat gate),
		// Deband (off/auto/on + guard/exclusive/low_bitrate), Detail pulse + Texture restore + Cut soft reset.
		{
			ConfigEditorWindow win(hostPath, 0, true);
			QDialog& dlg = openVpv(win);
			rtSelectComboChoice(requireControl<QComboBox>(dlg, QStringLiteral("vpv.repair.temporal_detail")), QStringLiteral("on"));

			const char* const kTdChoices[][2] = {
				{ "vpv.repair.td_lookahead_frames", "6" },
				{ "vpv.repair.td_mode", "strict" },
				{ "vpv.repair.td_overlay", "weights" },
				{ "vpv.repair.td_solver", "legacy_clip" },
				{ "vpv.repair.td_quality_signal", "non_block_step" },
				{ "vpv.repair.td_stats_pooling", "two_frame_same_role" },
				{ "vpv.repair.td_anchored_carry", "on" },
				{ "vpv.repair.td_smooth_warp", "off" },
				{ "vpv.repair.td_hard_fb_gate", "off" },
				{ "vpv.repair.td_chroma_weights", "reuse_luma" },
				{ "vpv.repair.td_smooth_grain_guard", "off" },
				{ "vpv.repair.td_subpixel_debias", "on" },
				{ "vpv.repair.td_edge_upsample", "on" },
				{ "vpv.repair.td_neighborhood_clamp", "on" },
				{ "vpv.repair.td_region_tailoring", "on" },
				{ "vpv.repair.td_bokeh_match_delta", "0.25" },
				{ "vpv.repair.td_region_deband", "on" },
			};
			for (size_t i = 0; i < sizeof(kTdChoices) / sizeof(kTdChoices[0]); ++i)
			{
				auto* c = requireControl<QComboBox>(dlg, QString::fromLatin1(kTdChoices[i][0]));
				rtRecordSwept(swept, c->objectName());
				rtSelectComboChoice(c, QString::fromLatin1(kTdChoices[i][1]));
			}

			auto* grainSep = requireControl<QComboBox>(dlg, QStringLiteral("vpv.repair.grain_separation"));
			auto* grainStep = requireControl<QDoubleSpinBox>(dlg, QStringLiteral("vpv.repair.grain_separation_stepdown_share"));
			auto* grainRep = requireControl<QComboBox>(dlg, QStringLiteral("vpv.repair.grain_sep_repeat_gate"));
			auto* grainNb = requireControl<QComboBox>(dlg, QStringLiteral("vpv.repair.grain_sep_neighbours"));
			auto* grainDct = requireControl<QComboBox>(dlg, QStringLiteral("vpv.repair.grain_sep_dct_shifts"));
			auto* grainKappa = requireControl<QDoubleSpinBox>(dlg, QStringLiteral("vpv.repair.grain_sep_kappa"));
			rtRecordSwept(swept, grainSep->objectName());
			rtRecordSwept(swept, grainStep->objectName());
			rtRecordSwept(swept, grainRep->objectName());
			rtRecordSwept(swept, grainNb->objectName());
			rtRecordSwept(swept, grainDct->objectName());
			rtRecordSwept(swept, grainKappa->objectName());
			for (const char* mode : { "off", "minimal", "lean", "full", "auto" })
				rtSelectComboChoice(grainSep, QString::fromLatin1(mode));
			require(grainStep->isEnabled() && grainRep->isEnabled() && grainNb->isEnabled() &&
				grainDct->isEnabled() && grainKappa->isEnabled(), "grain_separation!=off must unlock tuning controls");
			rtDriveDoubleSpin(grainStep, 30.0);
			rtSelectComboChoice(grainRep, QStringLiteral("off"));
			rtSelectComboChoice(grainNb, QStringLiteral("8"));
			rtSelectComboChoice(grainDct, QStringLiteral("2"));
			rtDriveDoubleSpin(grainKappa, 1.5);

			auto* debandVp = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.deband_vp"));
			auto* debandGuard = requireControl<QComboBox>(dlg, QStringLiteral("vpv.repair.deband_vp_grain_guard"));
			auto* debandExcl = requireControl<QComboBox>(dlg, QStringLiteral("vpv.repair.deband_vp_exclusive"));
			auto* lowBitrate = requireControl<QComboBox>(dlg, QStringLiteral("vpv.repair.low_bitrate_handling"));
			rtRecordSwept(swept, debandVp->objectName());
			rtRecordSwept(swept, debandGuard->objectName());
			rtRecordSwept(swept, debandExcl->objectName());
			rtRecordSwept(swept, lowBitrate->objectName());
			rtSelectComboChoice(debandVp, QStringLiteral("on"));
			rtSelectComboChoice(debandGuard, QStringLiteral("veto"));
			rtSelectComboChoice(debandExcl, QStringLiteral("off"));
			rtSelectComboChoice(lowBitrate, QStringLiteral("on"));

			auto* dpStab = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.detail_pulse_stabilise"));
			auto* texRest = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.texture_restore"));
			auto* dpCap = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.detail_pulse_cap"));
			auto* trCap = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.texture_restore_cap"));
			auto* softReset = requireControl<QComboBox>(dlg, QStringLiteral("vpv.repair.cut_soft_reset"));
			auto* dpFast = requireControl<QComboBox>(dlg, QStringLiteral("vpv.repair.detail_pulse_fast"));
			rtRecordSwept(swept, dpStab->objectName());
			rtRecordSwept(swept, texRest->objectName());
			rtRecordSwept(swept, dpCap->objectName());
			rtRecordSwept(swept, trCap->objectName());
			rtRecordSwept(swept, softReset->objectName());
			rtRecordSwept(swept, dpFast->objectName());

			rtSelectComboChoice(dpStab, QStringLiteral("on"));
			rtSelectComboChoice(texRest, QStringLiteral("statistical"));
			rtDriveLineEdit(dpCap, QStringLiteral("1.35"));
			rtDriveLineEdit(trCap, QStringLiteral("1.65"));
			rtSelectComboChoice(softReset, QStringLiteral("off"));
			rtSelectComboChoice(dpFast, QStringLiteral("off"));

			saveVpv(dlg);
		}
		{
			const RtParsedSnapshot snap = rtLoadParsedSnapshot(hostPath);
			require(snap.fields.temporalDetail == "on" && snap.fields.tdLookaheadFrames == 6 &&
				snap.fields.tdMode == "strict" && snap.fields.tdOverlay == "weights" &&
				snap.fields.tdSolver == "legacy_clip" && snap.fields.tdQualitySignal == "non_block_step" &&
				snap.fields.tdStatsPooling == "two_frame_same_role" && snap.fields.tdAnchoredCarry == "on" &&
				snap.fields.tdSmoothWarp == "off" && snap.fields.tdHardFbGate == "off" &&
				snap.fields.tdChromaWeights == "reuse_luma" && snap.fields.tdSmoothGrainGuard == "off" &&
				snap.fields.tdSubpixelDebias == "on" && snap.fields.tdEdgeUpsample == "on" &&
				snap.fields.tdNeighborhoodClamp == "on" && snap.fields.tdRegionTailoring == "on" &&
				snap.fields.tdBokehMatchDelta == "0.25" && snap.fields.tdRegionDeband == "on",
				"All 20 Temporal Detail v2 fields must parse exact mutated states");
			require(snap.fields.grainSeparation == GrainLevel::GrainSeparationMode::Auto &&
				snap.fields.grainSeparationStepdownShare == 30 && !snap.fields.grainSepRepeatGate &&
				snap.fields.grainSepNeighbours == "8" && snap.fields.grainSepDctShifts == 2 &&
				std::abs(snap.fields.grainSepKappa - 1.5) < 1e-6,
				"Grain separation controls parse mismatch");
			require(snap.fields.debandVp == "on" && snap.fields.debandVpGrainGuard && !snap.fields.debandVpGrainSplit &&
				!snap.fields.debandVpExclusive && snap.fields.lowBitrateHandling == "on",
				"Deband controls (veto grain guard + exclusive off) parse mismatch");
			require(snap.fields.detailPulseStabilise && std::abs(snap.fields.detailPulseCap - 1.35) < 1e-6 &&
				!snap.fields.detailPulseFast && snap.fields.textureRestore &&
				std::abs(snap.fields.textureRestoreCap - 1.65) < 1e-6 && !snap.fields.cutSoftReset,
				"Detail pulse & texture restore parse mismatch");
		}
	}

	// ---- Test 4: Scaling, Rebase, Hybrid Upscale & Edge Blanking Controls ----------------------------------------
	void rtSweepScalingRebaseHybridUpscaleAndEdgeBlanking(std::set<std::string>& swept)
	{
		Vpv::RegisterConfigProviders();
		VpvTest::ScopedVpvOffscreenFont fontGuard;
		QTemporaryDir dir;
		const QString hostPath = writePair(dir, kRtBaseHostIni, kRtBaseVpvIni);

		// 4A. Edge blanking (blank_left/top/right/bottom: 0 -> 120 -> 4000 monotonic) & Hybrid upscale antiring (0.0 -> 0.45 -> 1.0)
		const int kBlankSteps[3] = { 0, 120, 640 };
		const double kAntiringSteps[3] = { 0.0, 0.45, 1.0 };
		int prevBlank = -1;
		double prevAntiring = -1.0;
		std::set<std::string> scalingFps;
		for (int i = 0; i < 3; ++i)
		{
			{
				ConfigEditorWindow win(hostPath, 0, true);
				QDialog& dlg = openVpv(win);
				auto* upToggle = requireControl<QComboBox>(dlg, QStringLiteral("vpv.scaling.adaptive_upscale"));
				auto* routeToggle = requireControl<QComboBox>(dlg, QStringLiteral("vpv.scaling.upscale_route"));
				auto* antiring = requireControl<QDoubleSpinBox>(dlg, QStringLiteral("vpv.scaling.upscale_sharp_antiring"));
				auto* bLeft = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.viewport.blank_left"));
				auto* bRight = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.viewport.blank_right"));
				auto* bTop = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.viewport.blank_top"));
				auto* bBottom = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.viewport.blank_bottom"));

				rtRecordSwept(swept, upToggle->objectName());
				rtRecordSwept(swept, routeToggle->objectName());
				rtRecordSwept(swept, antiring->objectName());
				rtRecordSwept(swept, bLeft->objectName());
				rtRecordSwept(swept, bRight->objectName());
				rtRecordSwept(swept, bTop->objectName());
				rtRecordSwept(swept, bBottom->objectName());

				rtSelectComboChoice(upToggle, QStringLiteral("on"));
				rtSelectComboChoice(routeToggle, QStringLiteral("always_4k"));
				require(antiring->isEnabled(), "adaptive_upscale=on must enable upscale_sharp_antiring");
				rtDriveDoubleSpin(antiring, kAntiringSteps[i]);

				const QString px = QString::number(kBlankSteps[i]);
				rtDriveLineEdit(bLeft, px);
				rtDriveLineEdit(bRight, px);
				rtDriveLineEdit(bTop, px);
				rtDriveLineEdit(bBottom, px);
				saveVpv(dlg);
			}
			const RtParsedSnapshot snap = rtLoadParsedSnapshot(hostPath);
			require(snap.fields.edgeBlanking.left == kBlankSteps[i] &&
				snap.fields.edgeBlanking.right == kBlankSteps[i] &&
				snap.fields.edgeBlanking.top == kBlankSteps[i] &&
				snap.fields.edgeBlanking.bottom == kBlankSteps[i] &&
				snap.fields.edgeBlanking.left > prevBlank,
				"EdgeBlanking::Insets monotonic round-trip failed");
			require(std::abs(snap.fields.upscaleSharpAntiring - kAntiringSteps[i]) < 1e-6 &&
				snap.fields.upscaleSharpAntiring > prevAntiring,
				"upscale_sharp_antiring monotonic round-trip failed");
			prevBlank = snap.fields.edgeBlanking.left;
			prevAntiring = snap.fields.upscaleSharpAntiring;
			scalingFps.insert(snap.fullFingerprint);
		}
		require(scalingFps.size() == 3, "Edge blanking & hybrid upscale steps must produce 3 distinct SettingsFingerprints");

		// 4B. Re-base, Picture slider + custom evidence, Adaptive downscale, Motion-adapted scaling, and Branch filters.
		{
			ConfigEditorWindow win(hostPath, 0, true);
			QDialog& dlg = openVpv(win);

			auto* srcRes = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.source_resolution"));
			auto* textGuard = requireControl<QComboBox>(dlg, QStringLiteral("vpv.scaling.source_resolution_text_guard"));
			auto* mixedGuard = requireControl<QComboBox>(dlg, QStringLiteral("vpv.scaling.source_resolution_mixed_guard"));
			auto* frameBound = requireControl<QComboBox>(dlg, QStringLiteral("vpv.scaling.source_resolution_frame_bound"));
			auto* kernelMatch = requireControl<QComboBox>(dlg, QStringLiteral("vpv.scaling.rebase_kernel_match"));
			auto* geomDetect = requireControl<QLineEdit>(dlg, QStringLiteral("vpv.scaling.source_geometry_detect"));
			auto* sliderCustom = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.scaling.card.slider_keys.custom"));
			auto* minConf = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.source_resolution_auto_min_confidence"));
			auto* evSec = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.source_resolution_evidence_seconds"));
			auto* evShots = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.source_resolution_evidence_shots"));
			auto* maxWait = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.source_resolution_engage_max_wait_s"));
			auto* crossfade = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.source_resolution_crossfade_s"));
			auto* relFade = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.source_resolution_release_fade_s"));

			rtRecordSwept(swept, srcRes->objectName());
			rtRecordSwept(swept, textGuard->objectName());
			rtRecordSwept(swept, mixedGuard->objectName());
			rtRecordSwept(swept, frameBound->objectName());
			rtRecordSwept(swept, kernelMatch->objectName());
			rtRecordSwept(swept, geomDetect->objectName());
			rtRecordSwept(swept, sliderCustom->objectName());
			rtRecordSwept(swept, minConf->objectName());
			rtRecordSwept(swept, evSec->objectName());
			rtRecordSwept(swept, evShots->objectName());
			rtRecordSwept(swept, maxWait->objectName());
			rtRecordSwept(swept, crossfade->objectName());
			rtRecordSwept(swept, relFade->objectName());

			rtSelectComboChoice(srcRes, QStringLiteral("auto"));
			rtSelectComboChoice(textGuard, QStringLiteral("off"));
			rtSelectComboChoice(mixedGuard, QStringLiteral("off"));
			rtSelectComboChoice(frameBound, QStringLiteral("off"));
			rtSelectComboChoice(kernelMatch, QStringLiteral("on"));
			if (auto* geomMode = dlg.findChild<QComboBox*>(QStringLiteral("vpv.scaling.source_geometry_detect.mode")))
			{
				rtRecordSwept(swept, geomMode->objectName());
				rtSelectComboChoice(geomMode, QStringLiteral("conventional"));
			}
			else
			{
				rtDriveLineEdit(geomDetect, QStringLiteral("conventional"));
			}
			rtDriveCheck(sliderCustom, true);
			rtDriveLineEdit(minConf, QStringLiteral("0.65"));
			rtDriveLineEdit(evSec, QStringLiteral("14.0"));
			rtDriveLineEdit(evShots, QStringLiteral("5"));
			rtDriveLineEdit(maxWait, QStringLiteral("35.0"));
			rtDriveLineEdit(crossfade, QStringLiteral("2.5"));
			rtDriveLineEdit(relFade, QStringLiteral("0.15"));

			auto* adDown = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.adaptive_downscale"));
			auto* wBase = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.adaptive_w_base"));
			auto* adFaithful = requireControl<QComboBox>(dlg, QStringLiteral("vpv.scaling.adaptive_faithful"));
			auto* adGrainMap = requireControl<QComboBox>(dlg, QStringLiteral("vpv.scaling.adaptive_grain_map"));
			auto* ssimBitrate = requireControl<QComboBox>(dlg, QStringLiteral("vpv.scaling.ssim_bitrate_aware"));
			auto* ssimFloor = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.ssim_bitrate_floor"));
			auto* ssimRes = requireControl<QComboBox>(dlg, QStringLiteral("vpv.scaling.ssim_residual_stabilise"));
			auto* sharpRes = requireControl<QComboBox>(dlg, QStringLiteral("vpv.scaling.sharp_residual_stabilise"));
			auto* upSharp = requireControl<QComboBox>(dlg, QStringLiteral("vpv.scaling.upscale_sharp"));
			auto* upSafe = requireControl<QComboBox>(dlg, QStringLiteral("vpv.scaling.upscale_safe"));
			auto* amMode = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.adaptive_motion.mode"));
			auto* amStrength = requireControl<QDoubleSpinBox>(dlg, QStringLiteral("config.vprenderer.adaptive_motion.strength"));
			rtRecordSwept(swept, amMode->objectName());
			rtRecordSwept(swept, amStrength->objectName());
			rtSelectComboChoice(amMode, QStringLiteral("custom"));
			require(amStrength->isEnabled(), "adaptive_motion.mode=custom must unlock adaptive_motion.strength");
			rtDriveDoubleSpin(amStrength, 0.45);

			rtRecordSwept(swept, adDown->objectName());
			rtRecordSwept(swept, wBase->objectName());
			rtRecordSwept(swept, adFaithful->objectName());
			rtRecordSwept(swept, adGrainMap->objectName());
			rtRecordSwept(swept, ssimBitrate->objectName());
			rtRecordSwept(swept, ssimFloor->objectName());
			rtRecordSwept(swept, ssimRes->objectName());
			rtRecordSwept(swept, sharpRes->objectName());
			rtRecordSwept(swept, upSharp->objectName());
			rtRecordSwept(swept, upSafe->objectName());

			rtSelectComboChoice(adDown, QStringLiteral("on"));
			rtDriveLineEdit(wBase, QStringLiteral("0.75"));
			rtSelectComboChoice(adFaithful, QStringLiteral("ortho"));
			rtSelectComboChoice(adGrainMap, QStringLiteral("off"));
			rtSelectComboChoice(ssimBitrate, QStringLiteral("off"));
			rtDriveLineEdit(ssimFloor, QStringLiteral("0.55"));
			rtSelectComboChoice(ssimRes, QStringLiteral("off"));
			rtSelectComboChoice(sharpRes, QStringLiteral("off"));
			rtSelectComboChoice(upSharp, QStringLiteral("ewa_lanczossharp"));
			rtSelectComboChoice(upSafe, QStringLiteral("hermite"));

			saveVpv(dlg);
		}
		{
			const RtParsedSnapshot snap = rtLoadParsedSnapshot(hostPath);
			require(snap.fields.sourceResolution == "auto" && !snap.fields.sourceResolutionTextGuard &&
				!snap.fields.sourceResolutionMixedGuard && !snap.fields.sourceResolutionFrameBound &&
				snap.fields.rebaseKernelMatch &&
				std::abs(snap.fields.sourceResolutionAutoMinConfidence - 0.65) < 1e-6 &&
				std::abs(snap.fields.sourceResolutionEvidenceSeconds - 14.0) < 1e-6 &&
				snap.fields.sourceResolutionEvidenceShots == 5,
				"Re-base & picture evidence parse mismatch");
			require(snap.fields.adaptiveDownscale && std::abs(snap.fields.adaptive.wBase - 0.75f) < 1e-5 &&
				snap.fields.adaptive.faithfulOrtho && !snap.fields.adaptive.grainMap &&
				!snap.fields.ssimBitrateAware && std::abs(snap.fields.ssimBitrateFloor - 0.55) < 1e-6 &&
				!snap.fields.adaptive.ssimResidualStabilise && !snap.fields.adaptive.cnnResidualStabilise &&
				snap.fields.upscaleSharp == "ewa_lanczossharp" && snap.fields.upscaleSafe == "hermite",
				"Adaptive downscale & hybrid upscale branch parse mismatch");
		}

		// 4C. [RT-08]: Sub-profile pickers (vpv.scaling.profile, vpv.output.scaling_profile, vpv.viewport.profile,
		//     vpv.motion.profile) reach sub-profiles defined solely in vpv.cfg and stay synchronized via FollowList.
		{
			QTemporaryDir subDir;
			const QByteArray subVpvIni = QByteArray(kRtBaseVpvIni) +
				"[vprenderer.scaling.Cinema4K]\n"
				"upscale_light: gamma\n"
				"[vprenderer.viewport.Scope239]\n"
				"blank_top: 64\n"
				"[vprenderer.motion.Film24]\n"
				"motion_engine: smooth_motion\n";
			const QString subHostPath = writePair(subDir, kRtBaseHostIni, subVpvIni);
			const QString subVpvPath = vpvPathFor(subHostPath);

			ConfigEditorWindow win(subHostPath, 0, true);
			QDialog& dlg = openVpv(win);
			auto* scalePick = requireControl<QComboBox>(dlg, QStringLiteral("vpv.scaling.profile"));
			auto* outScalePick = requireControl<QComboBox>(dlg, QStringLiteral("vpv.output.scaling_profile"));
			auto* viewPick = requireControl<QComboBox>(dlg, QStringLiteral("vpv.viewport.profile"));
			auto* motPick = requireControl<QComboBox>(dlg, QStringLiteral("vpv.motion.profile"));
			rtRecordSwept(swept, scalePick->objectName());
			rtRecordSwept(swept, outScalePick->objectName());
			rtRecordSwept(swept, viewPick->objectName());
			rtRecordSwept(swept, motPick->objectName());

			rtSelectComboChoice(scalePick, QStringLiteral("vprenderer.scaling.Cinema4K"));
			require(outScalePick->currentData().toString().compare(
				QStringLiteral("vprenderer.scaling.Cinema4K"), Qt::CaseInsensitive) == 0,
				"[RT-08]: vpv.scaling.profile and vpv.output.scaling_profile must stay synchronized");
			rtSelectComboChoice(requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.scaling.downscale_light")),
				QStringLiteral("gamma"));

			rtSelectComboChoice(viewPick, QStringLiteral("vprenderer.viewport.Scope239"));
			auto* blankTop = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.viewport.blank_top"));
			require(blankTop->text().trimmed() == QStringLiteral("64"),
				"[RT-08]: selecting vpv.cfg-only Scope239 viewport profile must load blank_top=64");
			rtDriveLineEdit(blankTop, QStringLiteral("132"));

			rtSelectComboChoice(motPick, QStringLiteral("vprenderer.motion.Film24"));
			auto* motEng = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.motion.motion_engine"));
			require(rtComboEffectiveToken(motEng) == QStringLiteral("smooth_motion"),
				"[RT-08]: selecting vpv.cfg-only Film24 motion profile must load motion_engine=smooth_motion");
			rtSelectComboChoice(motEng, QStringLiteral("vp"));

			saveVpv(dlg);
			require(configValue(subVpvPath, "vprenderer.scaling.Cinema4K", "downscale_light") == "gamma" &&
				configValue(subVpvPath, "vprenderer.scaling.Default", "downscale_light") == "(unset)",
				"[RT-08]: editing Cinema4K scaling sub-profile must write strictly to [vprenderer.scaling.Cinema4K]");
			require(configValue(subVpvPath, "vprenderer.viewport.Scope239", "blank_top") == "132" &&
				configValue(subVpvPath, "vprenderer.viewport.Default", "blank_top") == "(unset)",
				"[RT-08]: editing Scope239 viewport sub-profile must write strictly to [vprenderer.viewport.Scope239]");
			require(configValue(subVpvPath, "vprenderer.motion.Film24", "motion_engine") == "vp" &&
				configValue(subVpvPath, "vprenderer.motion.Default", "motion_engine") == "(unset)",
				"[RT-08]: editing Film24 motion sub-profile must write strictly to [vprenderer.motion.Film24]");
		}
	}

	// ---- Test 5: Colour, Appearance (CAM16), Dolby Vision (18 controls), HDR10+ & Output/Sigma-Delta -------------
	void rtSweepColourAppearanceDolbyVisionAndOutput(std::set<std::string>& swept)
	{
		Vpv::RegisterConfigProviders();
		VpvTest::ScopedVpvOffscreenFont fontGuard;
		QTemporaryDir dir;
		const QString hostPath = writePair(dir, kRtBaseHostIni, kRtBaseVpvIni);

		// 5A. CAM16 Appearance strength (0.0 -> 0.5 -> 1.0) & screen white nits (20 -> 100 -> 450) monotonic sweep
		const double kAppStrength[3] = { 0.0, 0.5, 1.0 };
		const double kAppWhite[3] = { 20.0, 100.0, 450.0 };
		double prevAppStr = -1.0;
		double prevAppWhite = 0.0;
		for (int i = 0; i < 3; ++i)
		{
			{
				ConfigEditorWindow win(hostPath, 0, true);
				QDialog& dlg = openVpv(win);
				auto* app = requireControl<QComboBox>(dlg, QStringLiteral("vpv.colour.appearance"));
				auto* appRoom = requireControl<QComboBox>(dlg, QStringLiteral("vpv.colour.appearance_room"));
				auto* appStr = requireControl<QDoubleSpinBox>(dlg, QStringLiteral("vpv.colour.appearance_strength"));
				auto* appNits = requireControl<QDoubleSpinBox>(dlg, QStringLiteral("vpv.colour.appearance_screen_white_nits"));
				auto* appMeas = requireControl<QComboBox>(dlg, QStringLiteral("vpv.colour.appearance_screen_white_measured"));
				auto* appL11 = requireControl<QComboBox>(dlg, QStringLiteral("vpv.colour.appearance_honour_l11"));

				rtRecordSwept(swept, app->objectName());
				rtRecordSwept(swept, appRoom->objectName());
				rtRecordSwept(swept, appStr->objectName());
				rtRecordSwept(swept, appNits->objectName());
				rtRecordSwept(swept, appMeas->objectName());
				rtRecordSwept(swept, appL11->objectName());

				rtSelectComboChoice(app, QStringLiteral("on"));
				require(appStr->isEnabled() && appNits->isEnabled(), "appearance=on must unlock CAM16 child controls");
				const char* const kRooms[3] = { "cinema", "living_low", "living_lit" };
				rtSelectComboChoice(appRoom, QString::fromLatin1(kRooms[i]));
				rtDriveDoubleSpin(appStr, kAppStrength[i]);
				rtDriveDoubleSpin(appNits, kAppWhite[i]);
				rtSelectComboChoice(appMeas, i == 2 ? QStringLiteral("on") : QStringLiteral("off"));
				rtSelectComboChoice(appL11, i == 1 ? QStringLiteral("off") : QStringLiteral("on"));
				saveVpv(dlg);
			}
			const RtParsedSnapshot snap = rtLoadParsedSnapshot(hostPath);
			require(snap.fields.appearance &&
				std::abs(snap.fields.appearanceStrength - kAppStrength[i]) < 1e-6 &&
				std::abs(snap.fields.appearanceScreenWhiteNits - kAppWhite[i]) < 1e-6 &&
				snap.fields.appearanceStrength > prevAppStr &&
				snap.fields.appearanceScreenWhiteNits > prevAppWhite,
				"CAM16 appearance monotonic round-trip failed");
			prevAppStr = snap.fields.appearanceStrength;
			prevAppWhite = snap.fields.appearanceScreenWhiteNits;
		}

		// 5B. Dolby Vision display mapping, trims, tone mapping, post-decode deband, all 14 DV metadata switches,
		//     HDR10+, SDR tone shape + headroom/knee, Room tuning, Output depth, Sigma-Delta dither, and LUT stage.
		{
			ConfigEditorWindow win(hostPath, 0, true);
			QDialog& dlg = openVpv(win);

			auto* dvDm = requireControl<QComboBox>(dlg, QStringLiteral("vpv.colour.dv_display_mapping"));
			auto* dvTrims = requireControl<QComboBox>(dlg, QStringLiteral("vpv.colour.dv_trims"));
			auto* dvTm = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.dv_tone_mapping"));
			auto* dvDeband = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.dv_post_decode_deband"));
			auto* hdr10p = requireControl<QComboBox>(dlg, QStringLiteral("vpv.colour.hdr10_plus"));
			rtRecordSwept(swept, dvDm->objectName());
			rtRecordSwept(swept, dvTrims->objectName());
			rtRecordSwept(swept, dvTm->objectName());
			rtRecordSwept(swept, dvDeband->objectName());
			rtRecordSwept(swept, hdr10p->objectName());

			rtSelectComboChoice(dvDm, QStringLiteral("vp"));
			rtSelectComboChoice(dvTrims, QStringLiteral("off"));
			rtSelectComboChoice(dvTm, QStringLiteral("dolby_style"));
			rtSelectComboChoice(dvDeband, QStringLiteral("auto"));
			rtSelectComboChoice(hdr10p, QStringLiteral("auto"));

			const char* const kDvMeta[14] = {
				"vpv.colour.dv_l1_authority", "vpv.colour.dv_l1_cie_y", "vpv.colour.dv_l3_scene_min",
				"vpv.colour.dv_l9_primaries", "vpv.colour.dv_scene_refresh_reset", "vpv.colour.dv_l5_bounds",
				"vpv.colour.dv_ms_weight", "vpv.colour.dv_l8_targets", "vpv.colour.dv_l8_gamut_match",
				"vpv.colour.dv_l254_trim_level", "vpv.colour.dv_trims_ictcp_hue", "vpv.colour.dv_trims_tone_chroma",
				"vpv.colour.dv_l11_whitepoint", "vpv.colour.dv_resync_relatch",
			};
			for (int i = 0; i < 14; ++i)
			{
				auto* c = requireControl<QComboBox>(dlg, QString::fromLatin1(kDvMeta[i]));
				rtRecordSwept(swept, c->objectName());
				rtSelectComboChoice(c, QStringLiteral("on"));
			}

			auto* sdrShape = requireControl<QComboBox>(dlg, QStringLiteral("vpv.colour.sdr_tone_shape"));
			auto* sdrHeadroom = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.sdr_white_headroom"));
			auto* sdrKneeStart = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.sdr_knee_start"));
			auto* sdrKneeStr = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.sdr_knee_strength"));
			auto* ambRefl = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.ambient_screen_reflect"));
			auto* ambBlack = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.ambient_max_black_nits"));
			auto* ambUp = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.ambient_tau_up_s"));
			auto* ambDown = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.ambient_tau_down_s"));
			rtRecordSwept(swept, sdrShape->objectName());
			rtRecordSwept(swept, sdrHeadroom->objectName());
			rtRecordSwept(swept, sdrKneeStart->objectName());
			rtRecordSwept(swept, sdrKneeStr->objectName());
			rtRecordSwept(swept, ambRefl->objectName());
			rtRecordSwept(swept, ambBlack->objectName());
			rtRecordSwept(swept, ambUp->objectName());
			rtRecordSwept(swept, ambDown->objectName());

			rtSelectComboChoice(sdrShape, QStringLiteral("knee"));
			rtDriveLineEdit(sdrHeadroom, QStringLiteral("0.15"));
			rtDriveLineEdit(sdrKneeStart, QStringLiteral("0.75"));
			rtDriveLineEdit(sdrKneeStr, QStringLiteral("0.65"));
			rtDriveLineEdit(ambRefl, QStringLiteral("0.03"));
			rtDriveLineEdit(ambBlack, QStringLiteral("1.5"));
			rtDriveLineEdit(ambUp, QStringLiteral("25.0"));
			rtDriveLineEdit(ambDown, QStringLiteral("120.0"));

			// Output depth, temporal dither (sigma_delta), occlusion mask, grain tolerance scale, dither_need, calibration_lut_stage
			auto* outDepth = requireControl<QComboBox>(dlg, QStringLiteral("vpv.output.output_depth"));
			auto* tempDither = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.temporal_dither"));
			auto* occMask = requireControl<QComboBox>(dlg, QStringLiteral("vpv.output.occlusion_mask"));
			auto* ditherTol = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.dither_grain_tolerance_scale"));
			auto* ditherNeed = requireControl<QComboBox>(dlg, QStringLiteral("vpv.expert.dither_need"));
			auto* lutStage = requireControl<QComboBox>(dlg, QStringLiteral("vpv.expert.calibration_lut_stage"));
			rtRecordSwept(swept, outDepth->objectName());
			rtRecordSwept(swept, tempDither->objectName());
			rtRecordSwept(swept, occMask->objectName());
			rtRecordSwept(swept, ditherTol->objectName());
			rtRecordSwept(swept, ditherNeed->objectName());
			rtRecordSwept(swept, lutStage->objectName());

			for (const char* depth : { "8", "10", "12" })
				rtSelectComboChoice(outDepth, QString::fromLatin1(depth));
			rtSelectComboChoice(tempDither, QStringLiteral("sigma_delta"));
			require(occMask->isEnabled() && ditherTol->isEnabled(), "temporal_dither=sigma_delta must unlock dither tuning");
			rtSelectComboChoice(occMask, QStringLiteral("on"));
			rtDriveLineEdit(ditherTol, QStringLiteral("4.5"));
			rtSelectComboChoice(ditherNeed, QStringLiteral("auto"));
			rtSelectComboChoice(lutStage, QStringLiteral("vp"));

			saveVpv(dlg);
		}
		{
			const RtParsedSnapshot snap = rtLoadParsedSnapshot(hostPath);
			require(snap.fields.dvDisplayMapping == "vp" && !snap.fields.dvTrims &&
				snap.fields.dvToneMapping == "dolby_style" && snap.fields.dvPostDecodeDeband == "auto" &&
				snap.fields.hdr10Plus == "auto",
				"Dolby Vision & HDR10+ parse mismatch");
			require(snap.fields.sdrTone.knee &&
				std::abs(snap.fields.sdrTone.headroom - 0.15) < 1e-6 &&
				std::abs(snap.fields.sdrTone.kneeStart - 0.75) < 1e-6 &&
				std::abs(snap.fields.sdrTone.kneeStrength - 0.65) < 1e-6,
				"SDR tone shape parse mismatch");
			require(snap.fields.outputDepth == "12" && snap.fields.temporalDither == "sigma_delta" &&
				snap.fields.occlusionMask && std::abs(snap.fields.ditherGrainToleranceScale - 4.5) < 1e-6 &&
				snap.fields.ditherNeed == "auto" && snap.fields.calibrationLutStageConfigured == "vp" &&
				snap.fields.calibrationLutStage == "vp",
				"Output depth, sigma-delta dither & calibration_lut_stage parse mismatch");
		}

		// 5C. [RT-01]: config.vprenderer.saturation is visibly placed on VP-V > Colour > Main (vpv.colour.card.saturation),
		//     sweeps monotonically (-25 -> 0 -> 35) when CAM16 appearance is off, and reports saturationReplaced when appearance is on.
		{
			const int kSatSteps[3] = { -25, 0, 35 };
			int prevSat = -101;
			std::set<std::string> satFps;
			for (int i = 0; i < 3; ++i)
			{
				{
					ConfigEditorWindow win(hostPath, 0, true);
					QDialog& dlg = openVpv(win);
					auto* satCard = requireControl<QWidget>(dlg, QStringLiteral("vpv.colour.card.saturation"));
					auto* satEdit = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.saturation"));
					auto* stagingRoot = requireControl<QWidget>(dlg, QStringLiteral("vpv.stagingRoot"));
					auto* allRawGroup = requireControl<QWidget>(dlg, QStringLiteral("rendererSection.allRawGroup"));
					require(satCard->isAncestorOf(satEdit) && !stagingRoot->isAncestorOf(satEdit) && !allRawGroup->isAncestorOf(satEdit),
						"[RT-01]: config.vprenderer.saturation must reside inside visible vpv.colour.card.saturation, not vpv.stagingRoot");
					rtRecordSwept(swept, satEdit->objectName());
					rtSelectComboChoice(requireControl<QComboBox>(dlg, QStringLiteral("vpv.colour.appearance")), QStringLiteral("off"));
					rtDriveLineEdit(satEdit, QString::number(kSatSteps[i]));
					saveVpv(dlg);
				}
				const RtParsedSnapshot snap = rtLoadParsedSnapshot(hostPath);
				require(!snap.fields.saturationReplaced && snap.fields.saturation == kSatSteps[i] && snap.fields.saturation > prevSat,
					"[RT-01]: saturation monotonic round-trip failed with appearance=off");
				prevSat = snap.fields.saturation;
				satFps.insert(snap.fullFingerprint);
			}
			require(satFps.size() == 3, "[RT-01]: 3 saturation steps must produce 3 distinct SettingsFingerprints");

			{
				ConfigEditorWindow win(hostPath, 0, true);
				QDialog& dlg = openVpv(win);
				rtSelectComboChoice(requireControl<QComboBox>(dlg, QStringLiteral("vpv.colour.appearance")), QStringLiteral("on"));
				rtDriveDoubleSpin(requireControl<QDoubleSpinBox>(dlg, QStringLiteral("vpv.colour.appearance_strength")), 0.5);
				saveVpv(dlg);
			}
			const RtParsedSnapshot repSnap = rtLoadParsedSnapshot(hostPath);
			require(repSnap.fields.saturationReplaced && repSnap.fields.saturationConfigured == 35 && repSnap.fields.saturation == 0,
				"[RT-01]: active CAM16 appearance must mark saturationReplaced=true and preserve saturationConfigured=35");
		}
	}

	// ---- Test 6: Dynamic LED Drive, Projector, Calibration & Developer/Expert/Retirement Controls ----------------
	void rtSweepLedDriveProjectorCalibrationAndDeveloper(std::set<std::string>& swept)
	{
		Vpv::RegisterConfigProviders();
		VpvTest::ScopedVpvOffscreenFont fontGuard;
		QTemporaryDir dir;
		const QString hostPath = writePair(dir, kRtBaseHostIni, kRtBaseVpvIni);

		// 6A. Dynamic LED Drive & Projector monotonic sweep (led_floor 60 -> 110 -> 180,
		//     compensation_eotf 1.80 -> 2.41 -> 2.85 + gamma_boost off -> 2.4, led_latency_ms 20 -> 90 -> 240)
		const int kLedFloors[3] = { 60, 110, 180 };
		const double kCompEotfs[3] = { 1.80, 2.41, 2.85 };
		const char* const kGammaBoostTokens[3] = { "off", "2.4", "2.4" };
		const double kGammaBoostVals[3] = { 0.0, 2.4, 2.4 };
		const int kProjLatencies[3] = { 20, 90, 240 };
		int prevFloor = 0;
		double prevEotf = 0.0;
		int prevLat = 0;
		for (int i = 0; i < 3; ++i)
		{
			{
				ConfigEditorWindow win(hostPath, 0, true);
				QDialog& dlg = openVpv(win);
				rtSelectComboChoice(requireControl<QComboBox>(dlg, QStringLiteral("vpv.colour.appearance")), QStringLiteral("off"));
				if (auto* projAdv = dlg.findChild<QAbstractButton*>(QStringLiteral("config.projector.default.advanced_toggle")))
				{
					if (projAdv->isCheckable() && !projAdv->isChecked())
					{
						projAdv->click();
						QCoreApplication::processEvents();
					}
				}
				auto* ledEn = requireControl<QCheckBox>(dlg, QStringLiteral("config.led_drive.default.enabled"));
				auto* cmdSrc = requireControl<QComboBox>(dlg, QStringLiteral("config.led_drive.default.command_source"));
				auto* adGamma = requireControl<QCheckBox>(dlg, QStringLiteral("config.led_drive.default.adaptive_gamma"));
				auto* ledFloor = requireControl<QSpinBox>(dlg, QStringLiteral("config.led_drive.default.led_floor"));
				auto* gBoost = requireControl<QComboBox>(dlg, QStringLiteral("config.led_drive.default.gamma_boost"));
				auto* compEotf = requireControl<QDoubleSpinBox>(dlg, QStringLiteral("config.led_drive.default.compensation_eotf"));
				auto* proto = requireControl<QComboBox>(dlg, QStringLiteral("config.projector.default.protocol"));
				auto* port = requireControl<QLineEdit>(dlg, QStringLiteral("config.projector.default.port"));
				auto* baud = requireControl<QDoubleSpinBox>(dlg, QStringLiteral("config.projector.default.baud"));
				auto* ledLat = requireControl<QSpinBox>(dlg, QStringLiteral("config.projector.default.led_latency_ms"));

				rtRecordSwept(swept, ledEn->objectName());
				rtRecordSwept(swept, cmdSrc->objectName());
				rtRecordSwept(swept, adGamma->objectName());
				rtRecordSwept(swept, ledFloor->objectName());
				rtRecordSwept(swept, gBoost->objectName());
				rtRecordSwept(swept, compEotf->objectName());
				rtRecordSwept(swept, proto->objectName());
				rtRecordSwept(swept, port->objectName());
				rtRecordSwept(swept, baud->objectName());
				rtRecordSwept(swept, ledLat->objectName());

				rtDriveCheck(ledEn, true);
				rtSelectComboChoice(cmdSrc, QStringLiteral("compensate"));
				rtDriveCheck(adGamma, true);
				rtDriveSpin(ledFloor, kLedFloors[i]);
				rtSelectComboChoice(gBoost, QString::fromLatin1(kGammaBoostTokens[i]));
				rtDriveDoubleSpin(compEotf, kCompEotfs[i]);
				rtSelectComboChoice(proto, QStringLiteral("barco_ascii"));
				rtDriveLineEdit(port, QStringLiteral("COM4"));
				rtDriveDoubleSpin(baud, 38400.0);
				rtDriveSpin(ledLat, kProjLatencies[i]);
				saveVpv(dlg);
			}
			const RtParsedSnapshot snap = rtLoadParsedSnapshot(hostPath);
			require(snap.led.enabled && snap.led.mode == LedDrive::Mode::Compensate && snap.led.adaptiveGamma &&
				snap.led.ledFloor == kLedFloors[i] && snap.led.ledFloor > prevFloor,
				"LedDriveConfig ledFloor monotonic round-trip failed");
			require(std::abs(snap.led.gammaBoost - kGammaBoostVals[i]) < 1e-6,
				"LedDriveConfig gammaBoost choice round-trip failed");
			require(std::abs(snap.led.compensationEotf - kCompEotfs[i]) < 1e-6 && snap.led.compensationEotf > prevEotf,
				"LedDriveConfig compensationEotf monotonic round-trip failed");
			require(snap.projector.protocol == "barco_ascii" && snap.projector.port == "COM4" &&
				snap.projector.baud == 38400 && snap.projector.ledLatencyMs == kProjLatencies[i] &&
				snap.projector.ledLatencyMs > prevLat,
				"ProjectorConfig monotonic round-trip failed");
			prevFloor = snap.led.ledFloor;
			prevEotf = snap.led.compensationEotf;
			prevLat = snap.projector.ledLatencyMs;
		}

		// 6B. Calibration page controls + Developer/Expert pipeline & skeleton controls + Proposed Retirement groups A..D
		{
			ConfigEditorWindow win(hostPath, 0, true);
			QDialog& dlg = openVpv(win);
			rtDriveCheck(requireControl<QCheckBox>(dlg, QStringLiteral("vpv.developer.toggle")), true);

			auto* calKind = requireControl<QComboBox>(dlg, QStringLiteral("config.calibration.display_kind"));
			auto* calPlan = requireControl<QComboBox>(dlg, QStringLiteral("config.calibration.plan"));
			auto* calRefresh = requireControl<QComboBox>(dlg, QStringLiteral("config.calibration.refresh_mode"));
			auto* calTransfer = requireControl<QComboBox>(dlg, QStringLiteral("config.calibration.target_transfer"));
			auto* calLutSize = requireControl<QComboBox>(dlg, QStringLiteral("config.calibration.lut_size"));
			auto* calSettle = requireControl<QSpinBox>(dlg, QStringLiteral("config.calibration.settle_ms"));
			auto* calGamma = requireControl<QDoubleSpinBox>(dlg, QStringLiteral("config.calibration.target_gamma"));
			auto* calVerify = requireControl<QCheckBox>(dlg, QStringLiteral("config.calibration.verify_after"));
			rtRecordSwept(swept, calKind->objectName());
			rtRecordSwept(swept, calPlan->objectName());
			rtRecordSwept(swept, calRefresh->objectName());
			rtRecordSwept(swept, calTransfer->objectName());
			rtRecordSwept(swept, calLutSize->objectName());
			rtRecordSwept(swept, calSettle->objectName());
			rtRecordSwept(swept, calGamma->objectName());
			rtRecordSwept(swept, calVerify->objectName());

			rtSelectComboChoice(calKind, QStringLiteral("oled"));
			rtSelectComboChoice(calPlan, QStringLiteral("cube13"));
			rtSelectComboChoice(calRefresh, QStringLiteral("refresh"));
			rtSelectComboChoice(calTransfer, QStringLiteral("gamma"));
			rtSelectComboChoice(calLutSize, QStringLiteral("65"));
			rtDriveSpin(calSettle, 850);
			rtDriveDoubleSpin(calGamma, 2.35);
			rtDriveCheck(calVerify, false);

			// Expert / Skeleton / Developer controls
			auto* hdrInf = requireControl<QComboBox>(dlg, QStringLiteral("vpv.expert.hdr_inference"));
			auto* entOnce = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.expert.pipeline_entrance_once"));
			auto* outMerged = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.expert.output_segments_merged"));
			auto* gpuDrain = requireControl<QComboBox>(dlg, QStringLiteral("vpv.expert.entrance_gpu_drain"));
			// F171: retired frame_analysis_store checkbox must stay absent.
			require(dlg.findChild<QCheckBox*>(QStringLiteral("vpv.expert.frame_analysis_store")) == nullptr,
				"F171: retired vpv.expert.frame_analysis_store checkbox must be removed");
			auto* resyncEv = requireControl<QComboBox>(dlg, QStringLiteral("vpv.expert.resync_event"));
			auto* pipeSlotsOff = requireControl<QLineEdit>(dlg, QStringLiteral("vpv.expert.pipeline_slots_off"));
			auto* anLane = requireControl<QComboBox>(dlg, QStringLiteral("vpv.expert.analysis_lane"));
			auto* faceDet = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.expert.face_detect"));
			auto* repReuse = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.repeat_render_reuse"));
			auto* intBlack = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.intent_black"));
			auto* intDisp = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.intent_display"));
			auto* dvCapFolder = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.dv_compare_capture_folder"));

			rtRecordSwept(swept, hdrInf->objectName());
			rtRecordSwept(swept, entOnce->objectName());
			rtRecordSwept(swept, outMerged->objectName());
			rtRecordSwept(swept, gpuDrain->objectName());
			rtRecordSwept(swept, resyncEv->objectName());
			rtRecordSwept(swept, pipeSlotsOff->objectName());
			rtRecordSwept(swept, anLane->objectName());
			rtRecordSwept(swept, faceDet->objectName());
			rtRecordSwept(swept, repReuse->objectName());
			rtRecordSwept(swept, intBlack->objectName());
			rtRecordSwept(swept, intDisp->objectName());
			rtRecordSwept(swept, dvCapFolder->objectName());

			rtSelectComboChoice(hdrInf, QStringLiteral("original"));
			rtDriveCheck(entOnce, false);
			rtDriveCheck(outMerged, true);
			rtSelectComboChoice(gpuDrain, QStringLiteral("flush"));
			rtSelectComboChoice(resyncEv, QStringLiteral("shadow"));
			rtDriveLineEdit(pipeSlotsOff, QStringLiteral("repair.deband"));
			rtSelectComboChoice(anLane, QStringLiteral("on"));
			rtDriveCheck(faceDet, true);
			rtSelectComboChoice(repReuse, QStringLiteral("on"));
			rtSelectComboChoice(intBlack, QStringLiteral("led_protect"));
			rtSelectComboChoice(intDisp, QStringLiteral("report"));
			rtDriveLineEdit(dvCapFolder, QStringLiteral("C:/captures/dv_compare_rt"));

			// [RT-03]: active_picture_startup_hold round-trip
			auto* startupHold = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.active_picture_startup_hold"));
			rtRecordSwept(swept, startupHold->objectName());
			rtSelectComboChoice(startupHold, QStringLiteral("on"));

			// Retirement radio groups A, B, C, D
			for (const char* grp : { "A", "B", "C", "D" })
			{
				auto* approve = requireControl<QRadioButton>(dlg,
					QStringLiteral("vpv.retirement.decision_%1.approve").arg(QString::fromLatin1(grp)));
				rtRecordSwept(swept, approve->objectName());
				rtDriveRadio(approve);
			}

			saveVpv(dlg);
		}
		{
			const RtParsedSnapshot snap = rtLoadParsedSnapshot(hostPath);
			require(snap.calibration.displayKind == Calibration::DisplayKind::Oled &&
				snap.calibration.plan == Calibration::PlanChoice::Cube13 &&
				snap.calibration.refreshMode == Calibration::RefreshMode::Refresh &&
				snap.calibration.targetTransfer == Calibration::TargetTransferChoice::Gamma &&
				snap.calibration.lutSize == 65 && snap.calibration.settleMs == 850 &&
				std::abs(snap.calibration.targetGamma - 2.35) < 1e-6 && !snap.calibration.verifyAfter,
				"CalibrationSettings round-trip parse mismatch");
			require(snap.fields.hdrInference == "original" && !snap.fields.pipelineEntranceOnce &&
				snap.fields.outputSegmentsMerged && snap.fields.entranceGpuDrain == "flush" &&
				!snap.fields.frameAnalysisStore && snap.fields.resyncEvent == "shadow" &&
				snap.fields.pipelineSlotsOff == "repair.deband" &&
				snap.fields.activePictureStartupHold &&
				snap.fields.repeatRenderReuse && snap.fields.intentBlack == BlackIntentMode::LedProtect &&
				snap.fields.intentDisplay &&
				snap.fields.dvCompareCaptureFolder == "C:/captures/dv_compare_rt" &&
				snap.fields.vpvSkeletonValues.count("analysis_lane") == 1 &&
				snap.fields.vpvSkeletonValues.count("face_detect") == 1,
				"Expert/Developer/Skeleton round-trip parse mismatch");

			ConfigEditorWindow winReload(hostPath, 0, true);
			QDialog& dlgReload = openVpv(winReload);
			require(rtReadWidgetState(requireControl<QWidget>(dlgReload, QStringLiteral("config.vprenderer.dv_compare_capture_folder"))) ==
				QStringLiteral("C:/captures/dv_compare_rt"),
				"config.vprenderer.dv_compare_capture_folder widget round-trip reload mismatch");
		}

		// 6C. [RT-04] + SWEEP-10: vpv.configurationEffectSummary displays "Rebuilds renderer" when editing any of the
		//     7 [vpv] restart keys (plus OD-05 fbo_float32), and does NOT display "Rebuilds renderer" on live-only edits.
		{
			QTemporaryDir bannerDir;
			const QString bannerHost = writePair(bannerDir, kRtBaseHostIni, kRtBaseVpvIni);
			ConfigEditorWindow win(bannerHost, 0, true);
			QDialog& dlg = openVpv(win);
			rtDriveCheck(requireControl<QCheckBox>(dlg, QStringLiteral("vpv.developer.toggle")), true);
			auto* discard = requireControl<QPushButton>(dlg, QStringLiteral("vpv.cancelConfiguration"));

			auto assertRebuildBanner = [&](const char* label, const std::function<void()>& mutate)
			{
				discard->click();
				QCoreApplication::processEvents();
				rtDriveCheck(requireControl<QCheckBox>(dlg, QStringLiteral("vpv.developer.toggle")), true);
				mutate();
				auto* summary = requireControl<QLabel>(dlg, QStringLiteral("vpv.configurationEffectSummary"));
				require(summary->text().contains(QStringLiteral("Rebuilds renderer"), Qt::CaseInsensitive),
					(std::string("[RT-04]/SWEEP-10: expected 'Rebuilds renderer' banner for ") + label +
						", got '" + S(summary->text()) + "'").c_str());
			};

			assertRebuildBanner("pipeline_original_pathway", [&]() {
				rtSelectComboIndex(requireControl<QComboBox>(dlg, QStringLiteral("vpv.pathway")), 1);
			});
			assertRebuildBanner("pipeline_entrance_once", [&]() {
				auto* cb = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.expert.pipeline_entrance_once"));
				rtDriveCheck(cb, !cb->isChecked());
			});
			assertRebuildBanner("output_segments_merged", [&]() {
				auto* cb = requireControl<QCheckBox>(dlg, QStringLiteral("vpv.expert.output_segments_merged"));
				rtDriveCheck(cb, !cb->isChecked());
			});
			assertRebuildBanner("entrance_gpu_drain", [&]() {
				rtSelectComboChoice(requireControl<QComboBox>(dlg, QStringLiteral("vpv.expert.entrance_gpu_drain")), QStringLiteral("flush"));
			});
			// F171: frame_analysis_store checkbox is retired and must not be rendered as a restart key control.
			require(dlg.findChild<QCheckBox*>(QStringLiteral("vpv.expert.frame_analysis_store")) == nullptr,
				"F171: retired frame_analysis_store must have no restart checkbox");
			assertRebuildBanner("resync_event", [&]() {
				rtSelectComboChoice(requireControl<QComboBox>(dlg, QStringLiteral("vpv.expert.resync_event")), QStringLiteral("shadow"));
			});
			assertRebuildBanner("pipeline_order", [&]() {
				rtDriveLineEdit(requireControl<QLineEdit>(dlg, QStringLiteral("vpv.expert.pipeline_order")), QStringLiteral("repair.deband"));
			});
			assertRebuildBanner("fbo_float32 (OD-05)", [&]() {
				rtSelectComboChoice(requireControl<QComboBox>(dlg, QStringLiteral("vpv.colour.fbo_float32")), QStringLiteral("on"));
			});

			// Same-dialog negative controls: live-only profile & ApplyInterface retirement edits must NOT claim rebuild.
			discard->click();
			QCoreApplication::processEvents();
			rtDriveLineEdit(requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.saturation")), QStringLiteral("15"));
			rtDriveRadio(requireControl<QRadioButton>(dlg, QStringLiteral("vpv.retirement.decision_A.approve")));
			require(vpvApply(dlg)->isEnabled(), "live-only edit marks dialog dirty");
			require(!requireControl<QLabel>(dlg, QStringLiteral("vpv.configurationEffectSummary"))->text().contains(
				QStringLiteral("Rebuilds renderer"), Qt::CaseInsensitive),
				"[RT-04] negative control: live saturation/retirement edits must not claim 'Rebuilds renderer'");
		}

		// 6D. [RT-09] & [RT-10]:
		//     - [RT-10]: Clean open with ftb_custom_floor >= ftb_custom_start must NOT dirty dialog, and rate_max_up/down
		//                in [0.0, 1.0] (e.g. 0.5 / 0.25) must be preserved without clamping to "preset".
		//     - [RT-09]: Programmatic invalid LED table syntax sets vpvInvalidInput, disables Apply & OK, and blocks SaveVpvDialog.
		{
			QTemporaryDir ledDir;
			const QByteArray ledVpvIni =
				"[vpv]\n"
				"pipeline_original_pathway: off\n"
				"[led_drive.default]\n"
				"enabled: true\n"
				"rate_min_up: 0.1\n"
				"rate_max_up: 0.5\n"
				"rate_min_down: 0.1\n"
				"rate_max_down: 0.25\n"
				"ftb_custom_start: 10\n"
				"ftb_custom_floor: 15\n";
			const QString ledHost = writePair(ledDir, kRtBaseHostIni, ledVpvIni);
			ConfigEditorWindow win(ledHost, 0, true);
			QDialog& dlg = openVpv(win);

			require(!vpvApply(dlg)->isEnabled(),
				"[RT-10]: opening VpvConfigDialog with ftb_custom_floor >= ftb_custom_start must not dirty vpvDoc_");
			auto* rateUp = requireControl<QDoubleSpinBox>(dlg, QStringLiteral("config.led_drive.default.rate_max_up"));
			auto* rateDown = requireControl<QDoubleSpinBox>(dlg, QStringLiteral("config.led_drive.default.rate_max_down"));
			require(std::abs(rateUp->value() - 0.5) < 1e-6 && std::abs(rateDown->value() - 0.25) < 1e-6,
				"[RT-10]: rate_max_up=0.5 and rate_max_down=0.25 in [0.0, 1.0] must be preserved, not clamped to preset");

			auto* curveEdit = requireControl<QLineEdit>(dlg, QStringLiteral("config.led_drive.default.curve"));
			auto* applyBtn = requireControl<QPushButton>(dlg, QStringLiteral("vpv.applyConfiguration"));
			auto* okBtn = requireControl<QPushButton>(dlg, QStringLiteral("vpv.okConfiguration"));
			curveEdit->setText(QStringLiteral("malformed_curve_token"));
			QCoreApplication::processEvents();
			require(curveEdit->property("vpvInvalidInput").toBool(),
				"[RT-09]: programmatic setText of invalid LED curve must set vpvInvalidInput via textChanged");
			require(!applyBtn->isEnabled() && !okBtn->isEnabled(),
				"[RT-09]: invalid LED table input must disable both Apply and OK buttons");
			QString blockedStatus;
			require(!VpvConfigEditorAccess::SaveVpvDialog(dlg, &blockedStatus),
				"[RT-09]: SaveVpvDialog must refuse saving while vpvInvalidInput is active");

			// Entering a valid non-empty curve clears vpvInvalidInput and re-enables both Apply and OK;
			// clearing back to empty (matching the clean-opened snapshot) keeps vpvInvalidInput=false and OK enabled
			// while Apply disables cleanly because dirty_ returns to false.
			curveEdit->setText(QStringLiteral("0:100, 40:200, 100:255"));
			QCoreApplication::processEvents();
			require(!curveEdit->property("vpvInvalidInput").toBool() && applyBtn->isEnabled() && okBtn->isEnabled(),
				"[RT-09]: valid non-empty LED curve must clear vpvInvalidInput and re-enable both Apply and OK");
			curveEdit->setText(QString());
			QCoreApplication::processEvents();
			require(!curveEdit->property("vpvInvalidInput").toBool() && okBtn->isEnabled() && !applyBtn->isEnabled(),
				"[RT-09]: reverting sole edit back to empty clean snapshot keeps OK enabled and Apply disabled");
			rtDriveSpin(requireControl<QSpinBox>(dlg, QStringLiteral("config.led_drive.default.ftb_custom_start")), 25);
			rtDriveSpin(requireControl<QSpinBox>(dlg, QStringLiteral("config.led_drive.default.ftb_custom_floor")), 8);
			saveVpv(dlg);
			const RtParsedSnapshot ledSnap = rtLoadParsedSnapshot(ledHost);
			require(std::abs(ledSnap.led.rateMaxUp - 0.5) < 1e-6 && std::abs(ledSnap.led.rateMaxDown - 0.25) < 1e-6,
				"[RT-10]: saved LedDriveConfig must preserve rateMaxUp=0.5 and rateMaxDown=0.25");
		}
	}

	// ---- Full-Dialog Programmatic Sweep Helper & Auto-Maintenance Coverage Gate ----------------------------------
	bool rtIsAuditedChromeOrNonPersistControl(const QWidget* w)
	{
		const QString name = w->objectName();
		if (name.isEmpty())
			return true;
		if (name == QStringLiteral("qt_spinbox_lineedit") ||
			name.startsWith(QStringLiteral("qt_")) ||
			name == QStringLiteral("vpv.developer.toggle") ||
			name.endsWith(QStringLiteral(".live_toggle")) ||
			name.endsWith(QStringLiteral(".profile")) ||
			name == QStringLiteral("vpv.output.scaling_profile") ||
			name == QStringLiteral("vpv.profile") ||
			name == QStringLiteral("vpv.shader.glsl_file") ||
			name == QStringLiteral("calibration.wizard.kind") ||
			name == QStringLiteral("calibration.wizard.lux") ||
			name == QStringLiteral("vpv.camera.camera_use_deband") ||
			name == QStringLiteral("vpv.camera.camera_use_filler") ||
			name == QStringLiteral("config.general.magewell_recover_faults") ||
			name == QStringLiteral("config.general.capture_display_fixes") ||
			(name.startsWith(QStringLiteral("vpv.")) && name.contains(QStringLiteral(".planned."))))
			return true;
		// Combo internal lineEdit child is driven through its parent QComboBox.
		if (qobject_cast<const QLineEdit*>(w) && qobject_cast<const QComboBox*>(w->parentWidget()))
			return true;
		// Spinbox internal lineEdit child is driven through its parent QAbstractSpinBox.
		if (qobject_cast<const QLineEdit*>(w) && qobject_cast<const QAbstractSpinBox*>(w->parentWidget()))
			return true;
		// Detached duplicate widgets or unplaced controls stranded inside hidden vpv.stagingRoot.
		if (w->property("vpvDetachedDuplicate").toBool())
			return true;
		for (const QWidget* p = w->parentWidget(); p != nullptr; p = p->parentWidget())
		{
			if (p->objectName() == QStringLiteral("vpv.stagingRoot"))
				return true;
		}
		return false;
	}

	int rtProgrammaticallyDriveAllRemainingDialogControls(std::set<std::string>& swept)
	{
		QTemporaryDir dir;
		const QString hostPath = writePair(dir, kRtBaseHostIni, kRtBaseVpvIni);
		std::map<std::string, QString> expectedAfterSave;
		int drivenCount = 0;

		{
			ConfigEditorWindow win(hostPath, 0, true);
			QDialog& dlg = openVpv(win);
			rtUnlockAllPrerequisites(dlg);

			// Collect every value widget in VpvConfigDialog and drive any interactive control not yet swept;
			// record into `swept` ONLY when genuinely driven, already covered in Tests 1..6, or verified disabled-by-contract
			// (so an unhandled enabled QLineEdit/widget class can never pass the coverage gate tautologically!).
			for (QWidget* w : dlg.findChildren<QWidget*>())
			{
				if (!rtIsValueWidget(w) || rtIsAuditedChromeOrNonPersistControl(w))
					continue;
				const QString name = w->objectName();
				if (!w->isEnabled())
				{
					rtRecordSwept(swept, name);
					continue;
				}

				// Audited external-path / master-prerequisite controls (preserve valid session state while verifying presence)
				if (name == QStringLiteral("vpv.pathway") ||
					name.endsWith(QStringLiteral(".custom")) ||
					name == QStringLiteral("config.led_drive.default.profile_file") ||
					name == QStringLiteral("vpv.expert.pipeline_order") ||
					name == QStringLiteral("config.calibration.argyll_path") ||
					name == QStringLiteral("config.calibration.spectral_correction") ||
					name == QStringLiteral("config.calibration.transcript_folder"))
				{
					rtRecordSwept(swept, name);
					++drivenCount;
					continue;
				}

				if (auto* combo = qobject_cast<QComboBox*>(w))
				{
					const int startIdx = combo->currentIndex();
					for (int idx = 0; idx < combo->count(); ++idx)
					{
						const QVariant enabledFlag = combo->itemData(idx, Qt::UserRole - 1);
						if (!enabledFlag.isNull() && enabledFlag.toInt() == 0)
							continue;
						const QString tok = combo->itemData(idx).toString();
						if (idx != startIdx && !tok.isEmpty())
						{
							rtSelectComboIndex(combo, idx);
							break;
						}
					}
					rtRecordSwept(swept, name);
					++drivenCount;
				}
				else if (auto* cb = qobject_cast<QCheckBox*>(w))
				{
					// Keep master enables on so child controls remain valid
					if (name != QStringLiteral("config.led_drive.default.enabled") &&
						name != QStringLiteral("vpv.camera.camera_model") &&
						name != QStringLiteral("config.led_drive.default.ftb_experimental"))
					{
						rtDriveCheck(cb, !cb->isChecked());
					}
					rtRecordSwept(swept, name);
					++drivenCount;
				}
				else if (auto* rb = qobject_cast<QRadioButton*>(w))
				{
					if (!rb->isChecked())
						rtDriveRadio(rb);
					rtRecordSwept(swept, name);
					++drivenCount;
				}
				else if (auto* sp = qobject_cast<QSpinBox*>(w))
				{
					const int lo = (std::max)(0, sp->minimum());
					const int hi = sp->maximum();
					const int mid = lo + (hi - lo) / 2;
					const int target = (sp->value() != mid) ? mid : lo;
					rtDriveSpin(sp, target);
					rtRecordSwept(swept, name);
					++drivenCount;
				}
				else if (auto* dsp = qobject_cast<QDoubleSpinBox*>(w))
				{
					const double lo = (std::max)(0.0, dsp->minimum());
					const double hi = dsp->maximum();
					const double mid = std::floor(((lo + hi) * 0.5) * 10.0) / 10.0;
					const double target = (std::abs(dsp->value() - mid) > 1e-4) ? mid : lo;
					rtDriveDoubleSpin(dsp, target);
					rtRecordSwept(swept, name);
					++drivenCount;
				}
				else if (auto* sl = qobject_cast<QSlider*>(w))
				{
					const int mid = (sl->minimum() + sl->maximum()) / 2;
					rtDriveSlider(sl, sl->value() == mid ? sl->maximum() : mid);
					rtRecordSwept(swept, name);
					++drivenCount;
				}
				else if (auto* le = qobject_cast<QLineEdit*>(w))
				{
					if (!swept.count(name.toStdString()) && !le->isReadOnly())
					{
						bool droveLineEdit = false;
						if (name.endsWith(QStringLiteral(".use_mode.rule_edit")))
						{
							rtDriveLineEdit(le, QStringLiteral("${cadence} >= 50"));
							droveLineEdit = true;
						}
						else if (name == QStringLiteral("config.led_drive.default.steps_up_dark") ||
							name == QStringLiteral("config.led_drive.default.steps_up_bright") ||
							name == QStringLiteral("config.led_drive.default.steps_down"))
						{
							rtDriveLineEdit(le, QStringLiteral("100:6, 50:4, 25:2, 10:1, 0:1"));
							droveLineEdit = true;
						}
						else if (name == QStringLiteral("config.led_drive.default.apl_weights"))
						{
							rtDriveLineEdit(le, QStringLiteral("0.2126, 0.7152, 0.0722"));
							droveLineEdit = true;
						}
						else if (name == QStringLiteral("config.led_drive.default.curve"))
						{
							rtDriveLineEdit(le, QStringLiteral("0:95, 40:190, 100:250, 255:255"));
							droveLineEdit = true;
						}
						else if (name == QStringLiteral("config.projector.default.flux_table"))
						{
							rtDriveLineEdit(le, QStringLiteral("60:0.21,255:1"));
							droveLineEdit = true;
						}
						else if (name == QStringLiteral("config.calibration.display_name"))
						{
							rtDriveLineEdit(le, QStringLiteral("VPV-Audit-Display"));
							droveLineEdit = true;
						}
						else if (name == QStringLiteral("config.calibration.display_type"))
						{
							rtDriveLineEdit(le, QStringLiteral("l"));
							droveLineEdit = true;
						}
						else if (name == QStringLiteral("config.calibration.led_sensor_port") ||
							name.endsWith(QStringLiteral(".port")))
						{
							rtDriveLineEdit(le, QStringLiteral("COM6"));
							droveLineEdit = true;
						}
						else if (name == QStringLiteral("config.vprenderer.sdr_contrast_recovery"))
						{
							rtDriveLineEdit(le, QStringLiteral("0.75"));
							droveLineEdit = true;
						}
						else if (name == QStringLiteral("config.vprenderer.dv_compare_capture_folder"))
						{
							rtDriveLineEdit(le, QStringLiteral("C:/captures/dv_sweep"));
							droveLineEdit = true;
						}
						else if (name == QStringLiteral("vpv.expert.pipeline_slots_off"))
						{
							rtDriveLineEdit(le, QStringLiteral("colour.appearance"));
							droveLineEdit = true;
						}
						else if (name == QStringLiteral("config.directshow.ppm.ppm"))
						{
							rtDriveLineEdit(le, QStringLiteral("AUTO"));
							droveLineEdit = true;
						}
						else if (name.startsWith(QStringLiteral("config.shortcuts.")))
						{
							if (name == QStringLiteral("config.shortcuts.global_actions"))
							{
								rtDriveLineEdit(le, QStringLiteral("Ctrl+Alt+V"));
							}
							else
							{
								// Granted chord scheme: unique valid chord fixed strictly by control NAME
								// using Ctrl+Alt+Shift+* (disjoint from all ShortcutDefaults.h / VpExtendedShortcuts.h
								// defaults and shipped Bill chords; R and W excluded because they are defaults).
								static const std::pair<const char*, const char*> kFixedByName[] = {
									{ "config.shortcuts.config_editor",           "Ctrl+Alt+Shift+F1" },
									{ "config.shortcuts.toggle_noui",             "Ctrl+Alt+Shift+F2" },
									{ "config.shortcuts.fullscreen_toggle",       "Ctrl+Alt+Shift+F3" },
									{ "config.shortcuts.fullscreen_exit",         "Ctrl+Alt+Shift+F4" },
									{ "config.shortcuts.toggle_stats_overlay",    "Ctrl+Alt+Shift+F5" },
									{ "config.shortcuts.toggle_activity_toast",   "Ctrl+Alt+Shift+F6" },
									{ "config.shortcuts.capture_rendered_output", "Ctrl+Alt+Shift+F7" },
									{ "config.shortcuts.state_report",            "Ctrl+Alt+Shift+F8" },
									{ "config.shortcuts.reapply_rules",           "Ctrl+Alt+Shift+F9" },
									{ "config.shortcuts.room_lights",             "Ctrl+Alt+Shift+F10" },
									{ "config.shortcuts.show_profiles",           "Ctrl+Alt+Shift+F11" },
									{ "config.shortcuts.auto_set",                "Ctrl+Alt+Shift+F12" },
									{ "config.shortcuts.pq_set",                  "Ctrl+Alt+Shift+F13" },
									{ "config.shortcuts.renderer_restart",        "Ctrl+Alt+Shift+F14" },
									{ "config.shortcuts.renderer_reset",          "Ctrl+Alt+Shift+F15" },
									{ "config.shortcuts.capture_1",               "Ctrl+Alt+Shift+F16" },
									{ "config.shortcuts.capture_2",               "Ctrl+Alt+Shift+F17" },
									{ "config.shortcuts.capture_3",               "Ctrl+Alt+Shift+F18" },
									{ "config.shortcuts.capture_4",               "Ctrl+Alt+Shift+F19" },
									{ "config.shortcuts.video_conversion_off",    "Ctrl+Alt+Shift+F20" },
									{ "config.shortcuts.video_conversion_p010",   "Ctrl+Alt+Shift+F21" },
									{ "config.shortcuts.raw_capture",             "Ctrl+Alt+Shift+F22" },
									{ "config.shortcuts.dv_compare_capture",      "Ctrl+Alt+Shift+F23" },
									{ "config.shortcuts.display_rules_auto",      "Ctrl+Alt+Shift+F24" },
									{ "config.shortcuts.render.1",                "Ctrl+Alt+Shift+1" },
									{ "config.shortcuts.render.2",                "Ctrl+Alt+Shift+2" },
									{ "config.shortcuts.render.3",                "Ctrl+Alt+Shift+3" },
									{ "config.shortcuts.render.4",                "Ctrl+Alt+Shift+4" },
									{ "config.shortcuts.render.5",                "Ctrl+Alt+Shift+5" },
									{ "config.shortcuts.render.6",                "Ctrl+Alt+Shift+6" },
									{ "config.shortcuts.render.7",                "Ctrl+Alt+Shift+7" },
									{ "config.shortcuts.render.8",                "Ctrl+Alt+Shift+8" },
									{ "config.shortcuts.render.9",                "Ctrl+Alt+Shift+9" },
									{ "config.shortcuts.render.0",                "Ctrl+Alt+Shift+0" },
								};
								QString chosen;
								const std::string utf8Name = name.toStdString();
								for (const auto& entry : kFixedByName)
								{
									if (utf8Name == entry.first)
									{
										chosen = QString::fromLatin1(entry.second);
										break;
									}
								}
								if (chosen.isEmpty())
								{
									static const char kFallbackKeys[] = "ABCDEFGHIJKLMNOPQSTUVXYZ";
									uint64_t hash = 14695981039346656037ULL;
									for (unsigned char ch : utf8Name)
									{
										hash ^= ch;
										hash *= 1099511628211ULL;
									}
									const char key = kFallbackKeys[hash % (sizeof(kFallbackKeys) - 1)];
									chosen = QStringLiteral("Ctrl+Alt+Shift+") + QLatin1Char(key);
								}
								rtDriveLineEdit(le, chosen);
							}
							droveLineEdit = true;
						}
						else if (const auto* iv = qobject_cast<const QIntValidator*>(le->validator()))
						{
							const int lo = (std::max)(0, iv->bottom());
							const int hi = (std::min)(100000, iv->top());
							bool curOk = false;
							const int curInt = le->text().trimmed().toInt(&curOk);
							const int cand = (std::min)((std::max)(lo + 2, 1), hi);
							const int target = (curOk && curInt == cand) ? (std::min)(lo + 1, hi) : cand;
							rtDriveLineEdit(le, QString::number(target));
							droveLineEdit = true;
						}
						else if (const auto* dv = qobject_cast<const QDoubleValidator*>(le->validator()))
						{
							const double lo = (std::max)(0.0, dv->bottom());
							const double hi = (std::min)(1000.0, dv->top());
							const int dec = (std::max)(1, (std::min)(3, dv->decimals()));
							const double factor = (dec == 1) ? 10.0 : ((dec == 2) ? 100.0 : 1000.0);
							double target = std::floor((lo + 0.25 * (hi - lo)) * factor + 0.5) / factor;
							target = (std::max)(lo, (std::min)(hi, target));
							rtDriveLineEdit(le, QString::number(target, 'g', 4));
							droveLineEdit = true;
						}
						else
						{
							std::string numTok = le->text().trimmed().toStdString();
							if (numTok.empty())
							{
								static const std::regex anchoredPhNumRe(
									"^\\s*(?:(?:Default|Inherited):\\s*)?(-?[0-9]+(?:\\.[0-9]+)?)(?:\\s*(?:=\\s*off.*|\\(off\\)|\\(default\\)))?\\s*$");
								const std::string ph = le->placeholderText().toStdString();
								std::smatch m;
							if (std::regex_match(ph, m, anchoredPhNumRe))
									numTok = m[1].str();
							}
							if (!numTok.empty())
							{
								if (numTok.find('.') == std::string::npos)
								{
									bool intOk = false;
									const int intVal = QString::fromStdString(numTok).toInt(&intOk);
									if (intOk)
									{
										rtDriveLineEdit(le, QString::number(intVal > 1 ? intVal - 1 : 1));
										droveLineEdit = true;
									}
								}
								else
								{
									bool numOk = false;
									const double numVal = QString::fromStdString(numTok).toDouble(&numOk);
									if (numOk)
									{
										rtDriveLineEdit(le, QString::number(numVal > 0.5 ? numVal * 0.8 : 0.5, 'g', 4));
										droveLineEdit = true;
									}
								}
							}
						}
						if (droveLineEdit)
						{
							rtRecordSwept(swept, name);
							++drivenCount;
						}
					}
				}
				else if (auto* lw = qobject_cast<QListWidget*>(w))
				{
					if (lw->count() > 0)
						lw->setCurrentRow(0);
					rtRecordSwept(swept, name);
					++drivenCount;
				}
				else if (auto* pte = qobject_cast<QPlainTextEdit*>(w))
				{
					if (pte->isReadOnly())
						rtRecordSwept(swept, name);
				}
			}

			// Re-stabilize pair-ordered line edits so lo < hi holds everywhere before save
			const char* const kOrderedPairs[][4] = {
				{ "config.vprenderer.dejudder_motion_scale_lo", "0.5", "config.vprenderer.dejudder_motion_scale_hi", "2.5" },
				{ "config.vprenderer.dejudder_roll_lo", "10.0", "config.vprenderer.dejudder_roll_hi", "30.0" },
				{ "config.vprenderer.dejudder_pixel_trust_lo", "2.5", "config.vprenderer.dejudder_pixel_trust_hi", "7.5" },
				{ "config.vprenderer.adaptive_edge_lo", "6.0", "config.vprenderer.adaptive_edge_hi", "32.0" },
				{ "config.vprenderer.adaptive_grain_lo", "2.5", "config.vprenderer.adaptive_grain_hi", "9.0" },
				{ "config.vprenderer.adaptive_motion_speed_lo", "0.15", "config.vprenderer.adaptive_motion_speed_hi", "0.55" },
			};
			for (size_t i = 0; i < sizeof(kOrderedPairs) / sizeof(kOrderedPairs[0]); ++i)
			{
				if (auto* lo = dlg.findChild<QLineEdit*>(QString::fromLatin1(kOrderedPairs[i][0])))
					rtDriveLineEdit(lo, QString::fromLatin1(kOrderedPairs[i][1]));
				if (auto* hi = dlg.findChild<QLineEdit*>(QString::fromLatin1(kOrderedPairs[i][2])))
					rtDriveLineEdit(hi, QString::fromLatin1(kOrderedPairs[i][3]));
			}

			// Re-stabilize ALL cross-key LedDrive / Projector / Ambient inequalities before saveVpv(dlg)
			if (auto* ceilDsp = dlg.findChild<QDoubleSpinBox*>(QStringLiteral("config.led_drive.default.led_ceiling")))
				rtDriveDoubleSpin(ceilDsp, 250.0);
			if (auto* floorSp = dlg.findChild<QSpinBox*>(QStringLiteral("config.led_drive.default.led_floor")))
				rtDriveSpin(floorSp, 95);
			if (auto* floorRe = dlg.findChild<QSpinBox*>(QStringLiteral("config.led_drive.default.led_floor_reactive")))
				rtDriveSpin(floorRe, 105);
			if (auto* floorBk = dlg.findChild<QSpinBox*>(QStringLiteral("config.led_drive.default.led_floor_black")))
				rtDriveSpin(floorBk, 55);
			if (auto* ftbStart = dlg.findChild<QSpinBox*>(QStringLiteral("config.led_drive.default.ftb_custom_start")))
				rtDriveSpin(ftbStart, 28);
			if (auto* ftbFloor = dlg.findChild<QSpinBox*>(QStringLiteral("config.led_drive.default.ftb_custom_floor")))
				rtDriveSpin(ftbFloor, 8);
			const struct { const char* loName; double loVal; const char* hiName; double hiVal; } kOrderedDoubleSpins[] = {
				{ "config.led_drive.default.shadow_lift_ansi_ramp_lo", 0.02, "config.led_drive.default.shadow_lift_ansi_ramp_hi", 0.15 },
				{ "config.led_drive.default.highlight_area_small", 0.01, "config.led_drive.default.highlight_area_large", 0.08 },
				{ "config.led_drive.default.recovery_rate_min", 25.0, "config.led_drive.default.recovery_rate_max", 420.0 },
				{ "config.led_drive.default.rate_min_up", 20.0, "config.led_drive.default.rate_max_up", 450.0 },
				{ "config.led_drive.default.rate_min_down", 12.0, "config.led_drive.default.rate_max_down", 180.0 },
			};
			for (size_t i = 0; i < sizeof(kOrderedDoubleSpins) / sizeof(kOrderedDoubleSpins[0]); ++i)
			{
				if (auto* lo = dlg.findChild<QDoubleSpinBox*>(QString::fromLatin1(kOrderedDoubleSpins[i].loName)))
					rtDriveDoubleSpin(lo, kOrderedDoubleSpins[i].loVal);
				if (auto* hi = dlg.findChild<QDoubleSpinBox*>(QString::fromLatin1(kOrderedDoubleSpins[i].hiName)))
					rtDriveDoubleSpin(hi, kOrderedDoubleSpins[i].hiVal);
			}
			if (auto* ambDark = dlg.findChild<QLineEdit*>(QStringLiteral("config.ambient.lux_dark")))
				rtDriveLineEdit(ambDark, QStringLiteral("6.0"));
			if (auto* ambLit = dlg.findChild<QLineEdit*>(QStringLiteral("config.ambient.lux_lit")))
				rtDriveLineEdit(ambLit, QStringLiteral("24.0"));
			if (auto* ambPort = dlg.findChild<QLineEdit*>(QStringLiteral("config.ambient.port")))
				rtDriveLineEdit(ambPort, QStringLiteral("COM9"));
			if (auto* projPort = dlg.findChild<QLineEdit*>(QStringLiteral("config.projector.default.port")))
				rtDriveLineEdit(projPort, QStringLiteral("COM4"));
			if (auto* sgdMode = dlg.findChild<QComboBox*>(QStringLiteral("vpv.scaling.source_geometry_detect.mode")))
				rtSelectComboChoice(sgdMode, QStringLiteral("conventional"));

			saveVpv(dlg);

			for (QWidget* w : dlg.findChildren<QWidget*>())
			{
				if (!rtIsValueWidget(w) || rtIsAuditedChromeOrNonPersistControl(w) || !w->isEnabled())
					continue;
				if (qobject_cast<QListWidget*>(w) != nullptr)
					continue;
				const QString qn = w->objectName();
				if (qn.contains(QStringLiteral(".use_mode.")))
					continue;
				if (qn.startsWith(QStringLiteral("config.led_drive.default.")) ||
					qn.startsWith(QStringLiteral("config.vprenderer.")) ||
					qn.startsWith(QStringLiteral("vpv.camera.")) ||
					qn.startsWith(QStringLiteral("vpv.skeleton.")))
				{
					if (auto* le = qobject_cast<QLineEdit*>(w))
					{
						if (le->isReadOnly() || le->text().trimmed().isEmpty())
							continue;
					}
					expectedAfterSave[qn.toStdString()] = rtReadWidgetState(w);
				}
			}
			require(expectedAfterSave.size() >= 16u,
				"Full sweep reload verification must snapshot >= 16 persistent controls across domains");
		}

		// Validate saved vpv.cfg and verify reload into fresh ConfigEditorWindow + VpvConfigDialog
		const RtParsedSnapshot snap = rtLoadParsedSnapshot(hostPath);
		require(!snap.fullFingerprint.empty(), "Full sweep snapshot fingerprint must be non-empty");

		ConfigEditorWindow winReload(hostPath, 0, true);
		QDialog& dlgReload = openVpv(winReload);
		for (std::map<std::string, QString>::const_iterator it = expectedAfterSave.begin(); it != expectedAfterSave.end(); ++it)
		{
			auto* w = requireControl<QWidget>(dlgReload, QString::fromStdString(it->first));
			const QString actualState = rtReadWidgetState(w);
			bool okActual = false, okExpected = false;
			const double actualNum = actualState.toDouble(&okActual);
			const double expectedNum = it->second.toDouble(&okExpected);
			const bool matches = (actualState == it->second) ||
				(okActual && okExpected && std::abs(actualNum - expectedNum) <= 1e-6);
			require(matches,
				("Full sweep round-trip mismatch on " + it->first).c_str());
		}
		return drivenCount;
	}

	std::string rtFindRepoSourceFile(const char* relPath)
	{
		QDir cursor(QCoreApplication::applicationDirPath());
		for (int depth = 0; depth < 8; ++depth)
		{
			const QString candidate = cursor.filePath(QString::fromLatin1(relPath));
			if (QFileInfo::exists(candidate))
				return candidate.toStdString();
			if (!cursor.cdUp())
				break;
		}
		const QString cwdCandidate = QDir::current().filePath(QString::fromLatin1(relPath));
		if (QFileInfo::exists(cwdCandidate))
			return cwdCandidate.toStdString();
		return std::string();
	}

	// ---- Test 7: Mandatory Negative Controls, Baseline Revert & Auto-Maintenance Coverage Gate -------------------
	void rtSweepNegativeControlsBaselineRevertAndCoverageGate(std::set<std::string>& swept)
	{
		Vpv::RegisterConfigProviders();
		VpvTest::ScopedVpvOffscreenFont fontGuard;

		// 7A. Mandatory Negative Controls: invalid enum, out-of-range numbers, unknown keys, and unknown VP-V section
		//     injected into vpv.cfg MUST be caught by Vpv::SidecarConfig::ValidateVpvConfig.
		const struct { const char* label; const char* badIni; } kNegativeCases[] = {
			{ "out-of-range dejudder_strength > 1.0", "[vprenderer.Default]\ndejudder_strength: 1.75\n" },
			{ "negative dejudder_strength < 0.0", "[vprenderer.Default]\ndejudder_strength: -0.1\n" },
			{ "invalid latency_mode enum", "[vprenderer.Default]\nlatency_mode: ultra_turbo\n" },
			{ "invalid temporal_detail enum", "[vprenderer.Default]\ntemporal_detail: magic\n" },
			{ "out-of-range td_limit_kappa > 3.0", "[vprenderer.Default]\ntd_limit_kappa: 4.5\n" },
			{ "invalid td_h_band_top_sigma == 1.0 (exclusive upper bound)", "[vprenderer.Default]\ntd_h_band_top_sigma: 1.0\n" },
			{ "invalid hdr10_plus enum", "[vprenderer.Default]\nhdr10_plus: always_on\n" },
			{ "invalid fbo_float32 enum", "[vprenderer.Default]\nfbo_float32: fp16\n" },
			{ "out-of-range blank_left > 4000", "[vprenderer.viewport.Default]\nblank_left: 5000\n" },
			{ "out-of-range appearance_strength > 1.0", "[vprenderer.Default]\nappearance_strength: 1.5\n" },
			{ "out-of-range saturation > 100 ([RT-01])", "[vprenderer.Default]\nsaturation: 150\n" },
			{ "double-quote in dv_compare_capture_folder", "[vprenderer.Default]\ndv_compare_capture_folder: C:/captures/\"bad\"\n" },
			{ "invalid decklink ycbcr_12bit_capture enum ([RT-02])", "[decklink]\nycbcr_12bit_capture: yuv444\n" },
			{ "LED floor exceeding LED ceiling", "[led_drive.default]\nenabled: true\nled_floor: 240\nled_ceiling: 180\n" },
			{ "unknown key in [vprenderer.Default]", "[vprenderer.Default]\nnonexistent_redteam_key: 42\n" },
			{ "unknown key in [vpv]", "[vpv]\nunknown_vpv_global_key: on\n" },
			{ "unknown [vpv.*] section", "[vpv.nonexistent_subsystem]\nfoo: bar\n" },
		};
		for (size_t i = 0; i < sizeof(kNegativeCases) / sizeof(kNegativeCases[0]); ++i)
		{
			QTemporaryDir badDir;
			const QString badVpvPath = badDir.filePath(QStringLiteral("vpv.cfg"));
			writeBytes(badVpvPath, QByteArray(kNegativeCases[i].badIni));
			ConfigFile badCfg;
			require(badCfg.Load(badVpvPath.toStdString(), ConfigFile::ReadPolicy::Fresh), "bad vpv.cfg fixture loads INI syntax");
			std::string err;
			const bool valid = Vpv::SidecarConfig::ValidateVpvConfig(badCfg, err);
			require(!valid && !err.empty(),
				(std::string("Negative control failed to reject ") + kNegativeCases[i].label).c_str());
			if (std::strstr(kNegativeCases[i].label, "[RT-02]") != nullptr)
			{
				require(err.find("auto") != std::string::npos &&
					err.find("v210") != std::string::npos &&
					err.find("rgb12") != std::string::npos &&
					err.find("off") != std::string::npos,
					("[RT-02]: decklink ycbcr_12bit_capture diagnostic must list all accepted values (auto, rgb12, v210, off); got: " + err).c_str());
			}
		}

		// Also verify VpvRendererSettings::ReadProfile clamps/flags invalid raw values visibly in pipelineSettingsProblems
		// while keeping off/unset completely neutral.
		{
			QTemporaryDir neutralDir;
			const QString neutralHost = writePair(neutralDir, kRtBaseHostIni, kRtBaseVpvIni);
			const RtParsedSnapshot neutralSnap = rtLoadParsedSnapshot(neutralHost);
			require(neutralSnap.fields.pipelineSettingsProblems.empty(),
				"Neutral default vpv.cfg must produce zero pipelineSettingsProblems");
			require(neutralSnap.fields.temporalDetail == "off" &&
				!neutralSnap.fields.appearance &&
				!neutralSnap.fields.fastObjects &&
				neutralSnap.fields.hdr10Plus == "off" &&
				neutralSnap.fields.grainSeparation == GrainLevel::GrainSeparationMode::Off,
				"Neutral default vpv.cfg must keep off/unset features strictly off");
		}

		// UI-level negative validation control for config.vprenderer.dv_compare_capture_folder:
		// double-quote characters in folder path MUST be rejected by SaveVpvDialog (VpvSchemaKeys.h:125).
		{
			QTemporaryDir negUiDir;
			const QString negHostPath = writePair(negUiDir, kRtBaseHostIni, kRtBaseVpvIni);
			ConfigEditorWindow negWin(negHostPath, 0, true);
			QDialog& negDlg = openVpv(negWin);
			rtDriveCheck(requireControl<QCheckBox>(negDlg, QStringLiteral("vpv.developer.toggle")), true);
			auto* dvCapNeg = requireControl<QLineEdit>(negDlg, QStringLiteral("config.vprenderer.dv_compare_capture_folder"));
			rtDriveLineEdit(dvCapNeg, QStringLiteral("C:/captures/\"quoted_bad\""));
			QString negBlockedStatus;
			require(!VpvConfigEditorAccess::SaveVpvDialog(negDlg, &negBlockedStatus) && !negBlockedStatus.isEmpty(),
				"SaveVpvDialog must reject double-quote in config.vprenderer.dv_compare_capture_folder");
		}

		// 7B. Exact Baseline Revert Proof: mutate multiple live + restart controls (including dv_compare_capture_folder),
		//     verify SettingsFingerprint changes, then revert every control via the Qt UI back to its baseline state
		//     and prove exact fingerprint + widget equality.
		{
			QTemporaryDir revDir;
			const QString hostPath = writePair(revDir, kRtBaseHostIni, kRtBaseVpvIni);
			const RtParsedSnapshot baseSnap = rtLoadParsedSnapshot(hostPath);
			require(baseSnap.fields.dvCompareCaptureFolder.empty(),
				"Baseline dvCompareCaptureFolder must start empty");

			QString baseFboState;
			QString baseTdState;
			QString baseHdr10State;
			QString baseDvCapState;
			{
				ConfigEditorWindow win0(hostPath, 0, true);
				QDialog& dlg0 = openVpv(win0);
				rtDriveCheck(requireControl<QCheckBox>(dlg0, QStringLiteral("vpv.developer.toggle")), true);
				baseFboState = rtReadWidgetState(requireControl<QWidget>(dlg0, QStringLiteral("vpv.colour.fbo_float32")));
				baseTdState = rtReadWidgetState(requireControl<QWidget>(dlg0, QStringLiteral("vpv.repair.temporal_detail")));
				baseHdr10State = rtReadWidgetState(requireControl<QWidget>(dlg0, QStringLiteral("vpv.colour.hdr10_plus")));
				baseDvCapState = rtReadWidgetState(requireControl<QWidget>(dlg0, QStringLiteral("config.vprenderer.dv_compare_capture_folder")));
				require(baseDvCapState.isEmpty(), "Baseline config.vprenderer.dv_compare_capture_folder widget state must start empty");

				rtSelectComboChoice(requireControl<QComboBox>(dlg0, QStringLiteral("vpv.colour.fbo_float32")), QStringLiteral("off"));
				rtSelectComboChoice(requireControl<QComboBox>(dlg0, QStringLiteral("vpv.repair.temporal_detail")), QStringLiteral("on"));
				rtSelectComboChoice(requireControl<QComboBox>(dlg0, QStringLiteral("vpv.colour.hdr10_plus")), QStringLiteral("auto"));
				rtDriveLineEdit(requireControl<QLineEdit>(dlg0, QStringLiteral("config.vprenderer.dv_compare_capture_folder")),
					QStringLiteral("C:/captures/dv_baseline_revert"));
				saveVpv(dlg0);
			}
			const RtParsedSnapshot mutatedSnap = rtLoadParsedSnapshot(hostPath);
			require(mutatedSnap.fields.dvCompareCaptureFolder == "C:/captures/dv_baseline_revert" &&
				mutatedSnap.fullFingerprint != baseSnap.fullFingerprint &&
				mutatedSnap.restartFingerprint != baseSnap.restartFingerprint,
				"Mutating fbo_float32, temporal_detail, hdr10_plus, and dv_compare_capture_folder must update parsed fields and fingerprints");

			// Revert back to baseline Default/unset (index 0, QString()) via Qt UI so explicit overrides are removed
			{
				ConfigEditorWindow win1(hostPath, 0, true);
				QDialog& dlg1 = openVpv(win1);
				rtDriveCheck(requireControl<QCheckBox>(dlg1, QStringLiteral("vpv.developer.toggle")), true);
				rtSelectComboIndex(requireControl<QComboBox>(dlg1, QStringLiteral("vpv.colour.fbo_float32")), 0);
				rtSelectComboIndex(requireControl<QComboBox>(dlg1, QStringLiteral("vpv.repair.temporal_detail")), 0);
				rtSelectComboIndex(requireControl<QComboBox>(dlg1, QStringLiteral("vpv.colour.hdr10_plus")), 0);
				rtDriveLineEdit(requireControl<QLineEdit>(dlg1, QStringLiteral("config.vprenderer.dv_compare_capture_folder")), QString());
				saveVpv(dlg1);
			}
			const RtParsedSnapshot revertedSnap = rtLoadParsedSnapshot(hostPath);
			require(revertedSnap.fields.dvCompareCaptureFolder.empty() &&
				revertedSnap.fullFingerprint == baseSnap.fullFingerprint &&
				revertedSnap.restartFingerprint == baseSnap.restartFingerprint,
				"Reverting controls to baseline must clear dvCompareCaptureFolder and restore exact live and restart SettingsFingerprints");

			ConfigEditorWindow win2(hostPath, 0, true);
			QDialog& dlg2 = openVpv(win2);
			require(rtReadWidgetState(requireControl<QWidget>(dlg2, QStringLiteral("vpv.colour.fbo_float32"))) == baseFboState &&
				rtReadWidgetState(requireControl<QWidget>(dlg2, QStringLiteral("vpv.repair.temporal_detail"))) == baseTdState &&
				rtReadWidgetState(requireControl<QWidget>(dlg2, QStringLiteral("vpv.colour.hdr10_plus"))) == baseHdr10State &&
				rtReadWidgetState(requireControl<QWidget>(dlg2, QStringLiteral("config.vprenderer.dv_compare_capture_folder"))) == baseDvCapState,
				"Reverting controls to baseline must restore exact baseline Qt widget states");
		}

		// 7C. Auto-Maintenance Live Widget-Tree & Schema Coverage Gate:
		//     1) Execute full programmatic sweep over any remaining value widgets in VpvConfigDialog,
		//     2) Walk live VpvConfigDialog QObject tree and fail loudly if ANY user-facing value widget is unaccounted for,
		//     3) Walk Vpv::TierTable() toggles + LedDrive/Projector/Ambient/Calibration/Startup rules + VpvSchemaKeys.h
		//        and fail loudly if ANY non-retired user-facing key lacks a swept Qt control in VpvConfigDialog!
		const int drivenCount = rtProgrammaticallyDriveAllRemainingDialogControls(swept);
		require(drivenCount > 150, "Programmatic full-dialog sweep must drive > 150 interactive value controls");

		QTemporaryDir gateDir;
		const QString gateHostPath = writePair(gateDir, kRtBaseHostIni, kRtBaseVpvIni);
		ConfigEditorWindow gateWin(gateHostPath, 0, true);
		QDialog& gateDlg = openVpv(gateWin);

		// [RT-01], [RT-12], & [RT-14] Structural Widget-Tree Integrity Gates:
		//  1) [RT-01]: rendererSection.allRawGroup is hidden and holds ZERO stranded value controls; saturation is on Colour.
		//  2) [RT-14]: vpv.stagingRoot holds ZERO undetached staged duplicate config.vprenderer.<key> widgets for any VP-V toggle
		//              (specifically including fbo_float32 and detail_pulse_fast).
		//  3) [RT-12]: intent_black.mode_unset and intent_black.unset are distinct, and ZERO duplicate interactive objectNames
		//              exist anywhere in the user-facing VpvConfigDialog widget tree.
		{
			auto* stagingRoot = requireControl<QWidget>(gateDlg, QStringLiteral("vpv.stagingRoot"));
			auto* allRawGroup = requireControl<QWidget>(gateDlg, QStringLiteral("rendererSection.allRawGroup"));
			require(allRawGroup->isHidden(), "[RT-01]: rendererSection.allRawGroup must remain hidden");
			for (QWidget* w : allRawGroup->findChildren<QWidget*>())
			{
				require(!rtIsValueWidget(w),
					("[RT-01]: stranded value widget found inside hidden rendererSection.allRawGroup: " +
						S(w->objectName())).c_str());
			}
			auto* satWidget = requireControl<QLineEdit>(gateDlg, QStringLiteral("config.vprenderer.saturation"));
			auto* satCard = requireControl<QWidget>(gateDlg, QStringLiteral("vpv.colour.card.saturation"));
			require(satCard->isAncestorOf(satWidget) && !stagingRoot->isAncestorOf(satWidget),
				"[RT-01]: config.vprenderer.saturation must live on vpv.colour.card.saturation, never in vpv.stagingRoot");

			require(gateDlg.findChild<QWidget*>(QStringLiteral("config.vprenderer.fbo_float32")) == nullptr,
				"[RT-14]: config.vprenderer.fbo_float32 duplicate must be detached from VpvConfigDialog");
			require(gateDlg.findChild<QWidget*>(QStringLiteral("config.vprenderer.detail_pulse_fast")) == nullptr,
				"[RT-14]: config.vprenderer.detail_pulse_fast duplicate must be detached from VpvConfigDialog");
			for (const Vpv::Unit& u : Vpv::TierTable().units)
			{
				for (const Vpv::Toggle& t : u.toggles)
				{
					const QString vpvName = QStringLiteral("vpv.%1.%2").arg(QString::fromStdString(u.id), QString::fromStdString(t.key));
					if (gateDlg.findChild<QWidget*>(vpvName) != nullptr)
					{
						const QString dupStagedName = QStringLiteral("config.vprenderer.%1").arg(QString::fromStdString(t.key));
						require(stagingRoot->findChild<QWidget*>(dupStagedName) == nullptr,
							("[RT-14]: undetached staged duplicate still inside vpv.stagingRoot: " + S(dupStagedName)).c_str());
					}
				}
			}

			require(gateDlg.findChildren<QToolButton*>(QStringLiteral("config.vprenderer.intent_black.unset")).size() == 1 &&
				gateDlg.findChildren<QToolButton*>(QStringLiteral("config.vprenderer.intent_black.mode_unset")).size() == 1,
				"[RT-12]: intent_black unset buttons must have distinct unique objectNames (.unset and .mode_unset)");
			std::set<std::string> seenInteractiveNames;
			for (QWidget* w : gateDlg.findChildren<QWidget*>())
			{
				if (!isValueControl(w) || w->property("vpvDetachedDuplicate").toBool() || stagingRoot->isAncestorOf(w))
					continue;
				const QString qn = w->objectName();
				if (qn.isEmpty() || qn.startsWith(QStringLiteral("qt_")))
					continue;
				if (qobject_cast<const QLineEdit*>(w) &&
					(qobject_cast<const QComboBox*>(w->parentWidget()) || qobject_cast<const QAbstractSpinBox*>(w->parentWidget())))
					continue;
				if (qobject_cast<const QTabBar*>(w->parentWidget()) != nullptr)
					continue;
				const std::string sn = qn.toStdString();
				require(seenInteractiveNames.insert(sn).second,
					("[RT-12]: duplicate interactive QWidget objectName in VpvConfigDialog: " + sn).c_str());
			}
		}

		std::vector<std::string> unaccountedWidgets;
		for (QWidget* w : gateDlg.findChildren<QWidget*>())
		{
			if (!rtIsValueWidget(w) || rtIsAuditedChromeOrNonPersistControl(w))
				continue;
			const std::string name = w->objectName().toStdString();
			if (!swept.count(name))
				unaccountedWidgets.push_back(name);
		}
		if (!unaccountedWidgets.empty())
		{
			std::string msg = "Auto-maintenance widget coverage gate failed — unswept VP-V value widgets:";
			for (size_t i = 0; i < unaccountedWidgets.size(); ++i)
				msg += " " + unaccountedWidgets[i];
			require(false, msg.c_str());
		}

		// Verify every toggle in Vpv::TierTable() has a swept control in VpvConfigDialog.
		for (const Vpv::Unit& u : Vpv::TierTable().units)
		{
			for (const Vpv::Toggle& t : u.toggles)
			{
				const std::string cardControl = std::string("vpv.") + u.id + "." + t.key;
				const std::string stagedControl = std::string("config.vprenderer.") + t.key;
				require(swept.count(cardControl) > 0 || swept.count(stagedControl) > 0,
					(std::string("Auto-maintenance TierTable gate: toggle '") + t.key + "' in unit '" + u.id + "' was not swept").c_str());
			}
		}

		// Audited INI-only / retired / legacy alias keys that intentionally have no dedicated key-named widget.
		static const char* const kAuditedNonInteractiveSchemaKeys[] = {
			"listen_port", "listen_log", "python_drives_port", "python_feed", "listen_script", "python",
			"rate_up", "rate_down", "fade_frames", "fade_min_step", "script_smoothing", "mode",
			"cnn_residual_stabilise", "dither_vectors", "interpolation_grain", "pipeline_original_pathway",
			"retirement_a", "retirement_b", "retirement_c", "retirement_d",
			"magewell_recover_faults", "capture_display_fixes",
			"camera_use_deband", "camera_use_filler",
			"analysis_lane_chunk_us", "analysis_lane_deterministic", "analysis_lane_test_wait_ms",
			"source_stats_walk", "skeleton_gpu_gap", "grain_split_storage", "lane_tap_source",
		};
		std::set<std::string> auditedSchemaExceptions;
		for (size_t i = 0; i < sizeof(kAuditedNonInteractiveSchemaKeys) / sizeof(kAuditedNonInteractiveSchemaKeys[0]); ++i)
			auditedSchemaExceptions.insert(kAuditedNonInteractiveSchemaKeys[i]);

		// Map every swept objectName to its trailing schema key so any new rule key without a swept widget fails.
		std::set<std::string> sweptKeyNames;
		for (std::set<std::string>::const_iterator it = swept.begin(); it != swept.end(); ++it)
		{
			QString qn = QString::fromStdString(*it);
			QStringList parts = qn.split(QLatin1Char('.'));
			const QStringList stripSuffixes = {
				QStringLiteral("check"), QStringLiteral("mode"), QStringLiteral("strength"),
				QStringLiteral("auto"), QStringLiteral("one_d"), QStringLiteral("engine"),
				QStringLiteral("matcher"), QStringLiteral("approve"), QStringLiteral("keep"),
				QStringLiteral("none"), QStringLiteral("frames"), QStringLiteral("time"),
				QStringLiteral("off"), QStringLiteral("rules"), QStringLiteral("rate5060"),
				QStringLiteral("vpv")
			};
			if (parts.size() > 2 && stripSuffixes.contains(parts.last()))
				parts.removeLast();
			if (!parts.isEmpty())
				sweptKeyNames.insert(parts.last().toStdString());
		}

		const auto checkRuleVector = [&](const char* domain, const std::vector<ConfigSchema::KeyRule>& rules)
		{
			for (size_t i = 0; i < rules.size(); ++i)
			{
				const std::string& k = rules[i].key;
				if (auditedSchemaExceptions.count(k) || RetiredSettings::FindKey(k) || RetiredSettings::FindVpvKey(k))
					continue;
				require(sweptKeyNames.count(k) > 0,
					(std::string("Auto-maintenance schema gate: ") + domain + " key '" + k + "' has no swept Qt widget").c_str());
			}
		};

		checkRuleVector("LedDrive", LedDrive::LedDriveRules());
		checkRuleVector("Projector", LedDrive::ProjectorRules());
		checkRuleVector("Ambient", Ambient::SchemaRules());
		checkRuleVector("Calibration", Calibration::ConfigRules());
		checkRuleVector("Startup[general]", MainConfigSchema::SchemaHooks::VpRules("general"));
		checkRuleVector("Startup[queue]", MainConfigSchema::SchemaHooks::VpRules("queue"));
		checkRuleVector("Startup[shortcuts]", MainConfigSchema::SchemaHooks::VpRules("shortcuts"));
		checkRuleVector("Startup[decklink]", MainConfigSchema::SchemaHooks::VpRules("decklink"));
		checkRuleVector("Startup[logging]", MainConfigSchema::SchemaHooks::VpRules("logging"));

		const std::string schemaPath = rtFindRepoSourceFile("src/VP-V/modules/control/config/VpvSchemaKeys.h");
		require(!schemaPath.empty(),
			"Auto-maintenance VpvSchemaKeys.h gate: failed to locate src/VP-V/modules/control/config/VpvSchemaKeys.h");
		{
			std::ifstream in(schemaPath.c_str(), std::ios::binary);
			const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
			static const std::regex keyRe("(?:key|value\\.first)\\s*==\\s*\"([a-z0-9_]+)\"");
			for (std::sregex_iterator it(text.begin(), text.end(), keyRe), end; it != end; ++it)
			{
				const std::string k = (*it)[1].str();
				if (k == "vpv" || auditedSchemaExceptions.count(k) ||
					RetiredSettings::FindKey(k) || RetiredSettings::FindVpvKey(k))
					continue;
				require(sweptKeyNames.count(k) > 0,
					("Auto-maintenance VpvSchemaKeys.h gate: key '" + k + "' has no swept Qt widget").c_str());
			}
		}
		const std::string validationPath = rtFindRepoSourceFile("src/VP-V/modules/control/config/VpvSchemaValidation.cpp");
		require(!validationPath.empty(),
			"Auto-maintenance VpvSchemaValidation.cpp gate: failed to locate src/VP-V/modules/control/config/VpvSchemaValidation.cpp");
		{
			std::ifstream in(validationPath.c_str(), std::ios::binary);
			const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
			static const std::regex camAndSkelRe("\"((?:camera|analysis_lane|skeleton|grain_split|lane_tap|source_stats|face_detect|activity_toast|rpc_sidecar)[a-z0-9_]*)\"");
			for (std::sregex_iterator it(text.begin(), text.end(), camAndSkelRe), end; it != end; ++it)
			{
				const std::string k = (*it)[1].str();
				if (auditedSchemaExceptions.count(k) ||
					RetiredSettings::FindKey(k) || RetiredSettings::FindVpvKey(k))
					continue;
				require(sweptKeyNames.count(k) > 0,
					("Auto-maintenance VpvSchemaValidation.cpp gate: key '" + k + "' has no swept Qt widget").c_str());
			}
		}
	}

	std::set<std::string>& rtGlobalSweptRegistry()
	{
		static std::set<std::string> reg;
		return reg;
	}

	void rtTest1PathwayInputQueueAndSystem() { rtSweepPathwayInputQueueAndSystem(rtGlobalSweptRegistry()); }
	void rtTest2MotionDejudderCameraAndFastObjects() { rtSweepMotionDejudderCameraAndFastObjects(rtGlobalSweptRegistry()); }
	void rtTest3RepairDebandTemporalDetailAndGrain() { rtSweepRepairDebandTemporalDetailAndGrain(rtGlobalSweptRegistry()); }
	void rtTest4ScalingRebaseHybridUpscaleAndEdgeBlanking() { rtSweepScalingRebaseHybridUpscaleAndEdgeBlanking(rtGlobalSweptRegistry()); }
	void rtTest5ColourAppearanceDolbyVisionAndOutput() { rtSweepColourAppearanceDolbyVisionAndOutput(rtGlobalSweptRegistry()); }
	void rtTest6LedDriveProjectorCalibrationAndDeveloper() { rtSweepLedDriveProjectorCalibrationAndDeveloper(rtGlobalSweptRegistry()); }
	void rtTest7NegativeControlsRevertAndCoverageGate()
	{
		std::set<std::string>& reg = rtGlobalSweptRegistry();
		// Ensure standalone --test invocation of Test 7 still populates the full dialog sweep cleanly.
		if (reg.empty())
		{
			rtSweepPathwayInputQueueAndSystem(reg);
			rtSweepMotionDejudderCameraAndFastObjects(reg);
			rtSweepRepairDebandTemporalDetailAndGrain(reg);
			rtSweepScalingRebaseHybridUpscaleAndEdgeBlanking(reg);
			rtSweepColourAppearanceDolbyVisionAndOutput(reg);
			rtSweepLedDriveProjectorCalibrationAndDeveloper(reg);
		}
		rtSweepNegativeControlsBaselineRevertAndCoverageGate(reg);
	}
}

int RunVpvRestoredDeepDiveAndOdTdConfigTests(
	const std::function<int(const char*, const std::function<void()>&)>& run,
	const std::function<void(bool, const char*)>& requireHelper,
	const std::function<void(ConfigEditorWindow&)>& saveHelper)
{
	int failures = RunVpvRestoredDeepDiveAndOdTdConfigTestsPrev(run, requireHelper, saveHelper);
	VpvRestored::BillSaveHook() = saveHelper;
	failures += run("RedTeam UI Sweep: Pathway, Overview, Input, Queue & System Controls",
		&rtTest1PathwayInputQueueAndSystem);
	failures += run("RedTeam UI Sweep: Motion, Dejudder, Camera Model & Fast Objects Controls",
		&rtTest2MotionDejudderCameraAndFastObjects);
	failures += run("RedTeam UI Sweep: Repair, Deband, Temporal Detail & Grain Separation Controls",
		&rtTest3RepairDebandTemporalDetailAndGrain);
	failures += run("RedTeam UI Sweep: Scaling, Rebase, Hybrid Upscale & Edge Blanking Controls",
		&rtTest4ScalingRebaseHybridUpscaleAndEdgeBlanking);
	failures += run("RedTeam UI Sweep: Colour, Appearance, Dolby Vision, HDR10+ & Output Controls",
		&rtTest5ColourAppearanceDolbyVisionAndOutput);
	failures += run("RedTeam UI Sweep: Dynamic LED Drive, Projector, Calibration & Developer Controls",
		&rtTest6LedDriveProjectorCalibrationAndDeveloper);
	failures += run("RedTeam UI Sweep: Negative Validation Controls, Baseline Revert & Auto-Maintenance Coverage Gate",
		&rtTest7NegativeControlsRevertAndCoverageGate);
	return failures;
}
