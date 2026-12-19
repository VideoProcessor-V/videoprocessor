// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// See VpvGeneralPageCards.h. The row bodies are the ones Bill's ConfigEditorWindow::createGeneralPage built
// (moved, CC-GEM P2): keys, defaults, ranges, labels and tooltips unchanged; the editor's members they used
// are the EditorKit's (bindCheckField / bindChoiceField / bindTextField / value / setKnown / markDirty).

#include "VpvGeneralPageCards.h"
#include "VpvBothPathwayCards.h"
#include "VpvConfigFormApi.h"
#include "VpvRenderingProfileSections.h"
#include <VP-V/core/ActivityToastModel.h>
#include <VP-V/core/AheadCeiling.h>

#include <QAbstractSpinBox>
#include <QCheckBox>
#include <QComboBox>
#include <QDesktopServices>
#include <QDir>
#include <QDoubleValidator>
#include <QFileInfo>
#include <QFont>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QIntValidator>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QSignalBlocker>
#include <QMessageBox>
#include <QObject>
#include <QPushButton>
#include <QSpinBox>
#include <QStyle>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidget>
#include <MainConfigSchema.h>
#include <VP-V/modules/control/config/VpvStartupSchema.h>
#include <VP-V/core/lib/RetiredSettings.h>
#include <VP-V/core/lib/ShortcutDefaults.h>
#include <VP-V/host/ConfigPageHost.h>
#include <string>
#include <utility>

namespace Vpv
{
	namespace
	{
		using ConfigPageHost::EditorKit;

		QFormLayout* Form(QWidget* body)
		{
			auto* form = new QFormLayout(body);
			form->setContentsMargins(0, 0, 0, 0);
			form->setVerticalSpacing(8);
			return form;
		}

		QLabel* Note(EditorKit& kit, const QString& text)
		{
			QLabel* label = kit.helpLabel(text);
			if (!label) label = new QLabel(text);
			label->setWordWrap(true);
			return label;
		}

		// Developer (Retirement Manager): [general] capture_display_fixes is inactive (Bill's upstream
		// DeckLink translation and display topology selection remain untouched in both pathways; same honest
		// posture as magewell_recover_faults). The checkbox shows the stored value, greyed; key is never rewritten.
		UnitCard CaptureFixesCard(EditorKit& kit)
		{
			auto* body = new QWidget;
			auto* layout = new QVBoxLayout(body);
			layout->setContentsMargins(0, 0, 0, 0);
			layout->setSpacing(8);
			QCheckBox* captureDisplayFixes = kit.bindCheckField(
				QStringLiteral("Capture / display fixes in Bill's code (inactive: Bill's behaviour in force)"),
				QStringLiteral("general"), QStringLiteral("capture_display_fixes"), true);
			if (captureDisplayFixes)
			{
				captureDisplayFixes->setEnabled(false);
				const RetiredSettings::Key* retired = RetiredSettings::FindVpvGeneralKey("capture_display_fixes");
				const QString retiredReason = retired
					? QString::fromUtf8(retired->replacement)
					: QStringLiteral("Bill's DeckLink translation and display topology selection are in force in both pathways; capture_display_fixes is retired and ignored");
				captureDisplayFixes->setToolTip(QStringLiteral(
					"Retired setting (inactive). %1. The value in the configuration file is kept as it is.").arg(retiredReason));
				layout->addWidget(captureDisplayFixes);
			}
			auto* note = Note(kit, QStringLiteral(
				"Retired setting — Capture / display fixes: Bill's DeckLink translation and display topology selection are in force in both "
				"pathways; capture_display_fixes ignored."));
			note->setObjectName(QStringLiteral("vpv.input.capture_fixes.note"));
			layout->addWidget(note);
			return { QStringLiteral("input"), QStringLiteral("capture_fixes"), QStringLiteral("Capture fixes (inactive)"),
				QStringLiteral("Inactive: Bill's upstream capture and display behaviour is in force in both pathways."), body };
		}

		// Both pathways: room lights, the profile rules' `ambient` variable (Stage 9; was General > Room lights).
		UnitCard RoomLightsCard(EditorKit& kit)
		{
			auto* ambient = new QWidget;
			QFormLayout* ambientForm = Form(ambient);
			if (QComboBox* ambientMode = kit.bindChoiceField(QStringLiteral("ambient"), QStringLiteral("mode"),
				{ QStringLiteral("off"), QStringLiteral("manual"), QStringLiteral("sensor") },
				{ QStringLiteral("Off"), QStringLiteral("Manual"), QStringLiteral("Light sensor") }))
			{
				ambientMode->setToolTip(QStringLiteral(
					"Off: rules see no room state. Manual: the room is as set below. Light sensor: a light sensor "
					"decides (an ESP32 / Arduino with a VEML7700 or TSL2591 on its own USB port; the bundled sketch is "
					"tools/light-sensor/vp_light_sensor.ino). Without readings the room below is used."));
				ambientForm->addRow(QStringLiteral("Room lights"), ambientMode);
			}
			if (QComboBox* ambientRoom = kit.bindChoiceField(QStringLiteral("ambient"), QStringLiteral("room"),
				{ QStringLiteral("dark"), QStringLiteral("lit") }, { QStringLiteral("Dark"), QStringLiteral("Lit") }))
			{
				ambientRoom->setToolTip(QStringLiteral(
					"The room in Manual mode, and the fallback when the light sensor is not reporting. The Room "
					"lights key flips it until restart."));
				ambientForm->addRow(QStringLiteral("Room"), ambientRoom);
			}
			struct AmbientNumber { const char* label; const char* key; double hi; const char* placeholder; const char* tip; };
			const AmbientNumber ambientNumbers[] = {
				{ "Lit above (lux)", "lux_lit", 100000.0, "20", "Light sensor: above this the room is lit." },
				{ "Dark below (lux)", "lux_dark", 100000.0, "8", "Light sensor: below this the room is dark; in between it stays as it was." },
				{ "Hold (seconds)", "hold_s", 600.0, "5", "Light sensor: a change must last this long (a door, someone passing)." } };
			for (const AmbientNumber& number : ambientNumbers)
			{
				QLineEdit* edit = kit.bindTextField(QStringLiteral("ambient"), QString::fromLatin1(number.key), QString());
				if (!edit) continue;
				auto* validator = new QDoubleValidator(0.0, number.hi, 3, edit);
				validator->setNotation(QDoubleValidator::StandardNotation);
				validator->setLocale(QLocale::c());
				edit->setValidator(validator);
				ClampNumberFieldOnLeave(edit, 0.0, number.hi, 3);
				edit->setPlaceholderText(QString::fromLatin1(number.placeholder));
				edit->setToolTip(QString::fromLatin1(number.tip));
				ambientForm->addRow(QString::fromLatin1(number.label), edit);
			}
			if (QLineEdit* ambientPort = kit.bindTextField(QStringLiteral("ambient"), QStringLiteral("port"), QString()))
			{
				ambientPort->setPlaceholderText(QStringLiteral("COM5"));
				ambientPort->setToolTip(QStringLiteral(
					"Light sensor: its own USB serial port (Device Manager, Ports). Never the projector's RS-232 port: "
					"a port opens for one user at a time, so Apply refuses the same port."));
				ambientForm->addRow(QStringLiteral("Sensor port"), ambientPort);
			}
			if (QLineEdit* ambientBaud = kit.bindTextField(QStringLiteral("ambient"), QStringLiteral("baud"), QString()))
			{
				ambientBaud->setValidator(new QIntValidator(1200, 921600, ambientBaud));
				ambientBaud->setPlaceholderText(QStringLiteral("115200"));
				ambientBaud->setToolTip(QStringLiteral("Light sensor: the serial speed its sketch uses (the bundled sketch: 115200)."));
				ambientForm->addRow(QStringLiteral("Sensor speed (baud)"), ambientBaud);
			}
			auto* ambientNote = Note(kit, QStringLiteral(
				"Profiles choose by it: a rendering profile with <b>when: $ambient==\"lit\"</b> and a raised SDR "
				"black level renders to the lit room's black."));
			ambientNote->setTextFormat(Qt::RichText);
			ambientForm->addRow(ambientNote);
			// GEM-060 cross-link (Colour > Main > Room and appearance names this card back) and GEM-222.
			auto* linkNote = Note(kit, QStringLiteral(
				"The room-light picture adaptation (experimental), which follows the light sensor set here, is on the "
				"Colour tab: Main > Room and appearance. On Original, room lights only steer profile rules; the "
				"room-light picture adaptation is off."));
			linkNote->setObjectName(QStringLiteral("vpv.both.room_lights.note"));
			ambientForm->addRow(linkNote);
			return { QStringLiteral("both"), QStringLiteral("room_lights"), QStringLiteral("Room Light Sensor"),
				QStringLiteral("Dark or lit room, for profiles that render to the room's black."), ambient };
		}

		// Both pathways: [general] keys read only by the VP Renderer DirectShow filter's FileHost when MPC-HC /
		// MPC-BE play a local file through VP (2026-10-17; was General > File playback).
		UnitCard FilePlaybackCard(EditorKit& kit)
		{
			ConfigPageHost::EditorKit* k = &kit;
			auto* filePlayback = new QWidget;
			QFormLayout* fileForm = Form(filePlayback);
			auto fileMillisecondsField = [k](const QString& key, const QString& accessible, int minimum,
				int maximum, int fallback, const QString& special, const QString& tip) -> QWidget*
			{
				const QString general = QStringLiteral("general");
				auto* row = new QWidget;
				auto* rowLayout = new QHBoxLayout(row);
				rowLayout->setContentsMargins(0, 0, 0, 0);
				auto* spin = new QSpinBox;
				spin->setObjectName(k->controlName(general, key));
				spin->setAccessibleName(accessible);
				spin->setRange(minimum, maximum);
				spin->setSingleStep(10);
				spin->setSuffix(QStringLiteral(" ms"));
				spin->setButtonSymbols(QAbstractSpinBox::UpDownArrows);
				spin->setAlignment(Qt::AlignRight);
				spin->setMaximumWidth(128);
				if (!special.isEmpty())
					spin->setSpecialValueText(special);
				spin->setToolTip(tip + QStringLiteral(" %1 to %2 ms; default %3 ms.").arg(minimum).arg(maximum).arg(fallback));
				// Unset or out of range shows the default without writing it.
				bool valid = false;
				const int configured = k->value(general, key, QString()).trimmed().toInt(&valid);
				spin->setValue(valid && configured >= minimum && configured <= maximum ? configured : fallback);
				QObject::connect(spin, qOverload<int>(&QSpinBox::valueChanged), spin, [k, spin, general, key](int milliseconds)
				{
					// setKnown adds the section when it is missing (as the General page's AddSection fallback did).
					k->setKnown(general, key, QString::number(milliseconds));
					k->markDirty(spin);
				});
				auto* reset = new QToolButton;
				reset->setObjectName(spin->objectName() + QStringLiteral(".reset"));
				reset->setIcon(reset->style()->standardIcon(QStyle::SP_BrowserReload));
				reset->setFixedSize(26, 26);
				reset->setToolTip(QStringLiteral("Reset %1 to %2 ms (default)").arg(accessible).arg(fallback));
				reset->setAccessibleName(reset->toolTip());
				QObject::connect(reset, &QToolButton::clicked, spin, [spin, fallback] { spin->setValue(fallback); });
				rowLayout->addWidget(spin);
				rowLayout->addWidget(reset);
				rowLayout->addStretch(1);
				return row;
			};
			fileForm->addRow(QStringLiteral("Picture offset (A/V)"), fileMillisecondsField(
				QStringLiteral("file_av_offset_ms"), QStringLiteral("File playback picture offset"),
				MainConfigSchema::FileAvOffsetMinMs, MainConfigSchema::FileAvOffsetMaxMs,
				MainConfigSchema::FileAvOffsetDefaultMs, QString(),
				QStringLiteral("Moves the picture against the sound for files played through the VP Renderer filter: "
					"positive shows the picture later, negative earlier. Capture is not affected.")));
			fileForm->addRow(QStringLiteral("Dynamic Drive hold between files"), fileMillisecondsField(
				QStringLiteral("file_led_holdover_ms"), QStringLiteral("Dynamic Drive hold between files"),
				MainConfigSchema::FileLedHoldoverMinMs, MainConfigSchema::FileLedHoldoverMaxMs,
				MainConfigSchema::FileLedHoldoverDefaultMs, QStringLiteral("Off"),
				QStringLiteral("The player rebuilds its graph for every file. The filter keeps Dynamic Drive running this "
					"long so the next file carries on from the current LED level instead of flashing the projector to "
					"full light; with no next file it then restores full light as usual. Off: full light at once.")));
			auto* fileNote = Note(kit, QStringLiteral(
				"Profiles can tell the two apart: <b>when: $source==\"file\"</b> matches file playback, "
				"<b>$source==\"capture\"</b> VideoProcessor.exe."));
			fileNote->setTextFormat(Qt::RichText);
			fileForm->addRow(fileNote);
			return { QStringLiteral("both"), QStringLiteral("file_playback"), QStringLiteral("File Playback"),
				QStringLiteral("Local files played in MPC-HC / MPC-BE through VP's processing. Read by the filter when it starts and when this file changes."),
				filePlayback };
		}

		// VP-V only (Output > Main): Live Activity Corner Toast settings ([vpv] activity_toast*).
		// Hosted under the Output unit tab (vpvOnlyTabs), so Original pathway greys it cleanly;
		// runtime is strictly off on the Original pathway as well.
		UnitCard ActivityToastCard(EditorKit& kit)
		{
			EditorKit* k = &kit;
			const QString section = QStringLiteral("vpv");
			auto* body = new QWidget;
			QFormLayout* form = Form(body);

			// Mode: off (default) | brief | detailed
			{
				auto* combo = new QComboBox;
				combo->setObjectName(kit.controlName(section, QStringLiteral("activity_toast")));
				combo->setAccessibleName(QStringLiteral("Live activity corner toast mode"));
				combo->addItem(QStringLiteral("Off (default)"), QStringLiteral("off"));
				combo->addItem(QStringLiteral("Brief (major events)"), QStringLiteral("brief"));
				combo->addItem(QStringLiteral("Detailed (all transitions)"), QStringLiteral("detailed"));
				VpvActivityToast::Mode mode = VpvActivityToast::Mode::Off;
				const QString raw = kit.value(section, QStringLiteral("activity_toast"), QString());
				if (!raw.trimmed().isEmpty())
					VpvActivityToast::ParseMode(raw.toStdString(), mode);
				const int idx = combo->findData(QString::fromLatin1(VpvActivityToast::ModeName(mode)));
				combo->setCurrentIndex(idx >= 0 ? idx : 0);
				combo->setToolTip(QStringLiteral(
					"Shows brief plain-English corner notifications when VP-V adapts to a new aspect ratio, lens, "
					"cadence lock, refresh rate, re-base, Dolby Vision/HDR mode, Dynamic Drive, or fallback. "
					"Detailed adds subtitle relocation, active crop changes, resync, and de-judder transitions. "
					"Default: Off. Live-applied without restarting playback. Key: [vpv] activity_toast."));
				QObject::connect(combo, qOverload<int>(&QComboBox::currentIndexChanged), combo, [k, combo, section](int)
				{
					k->setKnown(section, QStringLiteral("activity_toast"), combo->currentData().toString());
					k->markDirty(combo);
				});
				form->addRow(QStringLiteral("Activity toast"), combo);
			}

			// Corner: bottom-left (default) | bottom-right
			{
				auto* combo = new QComboBox;
				combo->setObjectName(kit.controlName(section, QStringLiteral("activity_toast_corner")));
				combo->setAccessibleName(QStringLiteral("Live activity corner toast placement"));
				combo->addItem(QStringLiteral("Bottom-left (default)"), QStringLiteral("bottom-left"));
				combo->addItem(QStringLiteral("Bottom-right"), QStringLiteral("bottom-right"));
				VpvActivityToast::Corner corner = VpvActivityToast::Corner::BottomLeft;
				const QString raw = kit.value(section, QStringLiteral("activity_toast_corner"), QString());
				if (!raw.trimmed().isEmpty())
					VpvActivityToast::ParseCorner(raw.toStdString(), corner);
				const int idx = combo->findData(QString::fromLatin1(VpvActivityToast::CornerName(corner)));
				combo->setCurrentIndex(idx >= 0 ? idx : 0);
				combo->setToolTip(QStringLiteral(
					"Corner of the active picture where live activity toasts stack upward. "
					"Honours anamorphic lens scaling and screen bounds. Default: Bottom-left. Key: [vpv] activity_toast_corner."));
				QObject::connect(combo, qOverload<int>(&QComboBox::currentIndexChanged), combo, [k, combo, section](int)
				{
					k->setKnown(section, QStringLiteral("activity_toast_corner"), combo->currentData().toString());
					k->markDirty(combo);
				});
				form->addRow(QStringLiteral("Corner"), combo);
			}

			// Duration: 1..60 seconds (default 4)
			{
				auto* row = new QWidget;
				auto* rowLayout = new QHBoxLayout(row);
				rowLayout->setContentsMargins(0, 0, 0, 0);
				auto* spin = new QSpinBox;
				spin->setObjectName(kit.controlName(section, QStringLiteral("activity_toast_seconds")));
				spin->setAccessibleName(QStringLiteral("Live activity toast duration in seconds"));
				spin->setRange(VpvActivityToast::kMinDisplaySeconds, VpvActivityToast::kMaxDisplaySeconds);
				spin->setSingleStep(1);
				spin->setSuffix(QStringLiteral(" s"));
				spin->setButtonSymbols(QAbstractSpinBox::UpDownArrows);
				spin->setAlignment(Qt::AlignRight);
				spin->setMaximumWidth(128);
				int seconds = VpvActivityToast::kDefaultDisplaySeconds;
				const QString raw = kit.value(section, QStringLiteral("activity_toast_seconds"), QString());
				if (!raw.trimmed().isEmpty())
					VpvActivityToast::ParseSeconds(raw.toStdString(), seconds);
				spin->setValue(seconds);
				spin->setToolTip(QStringLiteral(
					"How long each notification stays visible before fading out (%1 to %2 seconds; default %3 s). "
					"Key: [vpv] activity_toast_seconds.")
					.arg(VpvActivityToast::kMinDisplaySeconds)
					.arg(VpvActivityToast::kMaxDisplaySeconds)
					.arg(VpvActivityToast::kDefaultDisplaySeconds));
				QObject::connect(spin, qOverload<int>(&QSpinBox::valueChanged), spin, [k, spin, section](int value)
				{
					k->setKnown(section, QStringLiteral("activity_toast_seconds"), QString::number(value));
					k->markDirty(spin);
				});
				auto* reset = new QToolButton;
				reset->setObjectName(spin->objectName() + QStringLiteral(".reset"));
				reset->setIcon(reset->style()->standardIcon(QStyle::SP_BrowserReload));
				reset->setFixedSize(26, 26);
				reset->setToolTip(QStringLiteral("Reset toast duration to %1 s (default)").arg(VpvActivityToast::kDefaultDisplaySeconds));
				reset->setAccessibleName(reset->toolTip());
				QObject::connect(reset, &QToolButton::clicked, spin, [k, spin, section] {
					{
						const QSignalBlocker blocker(spin);
						spin->setValue(VpvActivityToast::kDefaultDisplaySeconds);
					}
					k->removeKnown(section, QStringLiteral("activity_toast_seconds"));
					k->markDirty(spin);
				});
				rowLayout->addWidget(spin);
				rowLayout->addWidget(reset);
				rowLayout->addStretch(1);
				form->addRow(QStringLiteral("Display time"), row);
			}

			auto* note = Note(kit, QStringLiteral(
				"Press Ctrl+Alt+T during playback (customisable on the Shortcuts page) to cycle Off, Brief, and Detailed "
				"for the current session. Always off on the Original pathway."));
			note->setObjectName(QStringLiteral("vpv.output.activity_toast.note"));
			form->addRow(note);

			return { QStringLiteral("output"), QStringLiteral("activity_toast"), QStringLiteral("Live Activity Toast"),
				QStringLiteral("Translucent corner notifications for live VP-V transitions (default off; applies live)."),
				body };
		}
	}

	namespace
	{
		// VP-V master group, Developer tab: who may reach VP-V's RPC sidecar ([vpv] rpc_sidecar_allow_lan, owner Q7).
		UnitCard RpcSidecarCard(EditorKit& kit)
		{
			auto* body = new QWidget;
			auto* layout = new QVBoxLayout(body);
			layout->setContentsMargins(0, 0, 0, 0);
			layout->setSpacing(8);
			if (QCheckBox* allowLan = kit.bindCheckField(
				QStringLiteral("Allow LAN access to VP-V RPC sidecar (off: this PC only)"),
				QStringLiteral("vpv"), QStringLiteral("rpc_sidecar_allow_lan"), false))
			{
				allowLan->setToolTip(QStringLiteral(
					"Off (default): the sidecar listens on this PC only (loopback). On: other PCs on the private network may "
					"connect (for the projector test and calibration tools). Applied the next time VideoProcessor starts. "
					"Key: [vpv] rpc_sidecar_allow_lan."));
				layout->addWidget(allowLan);
			}
			auto* note = Note(kit, QStringLiteral(
				"Applied at the next start of VideoProcessor. Bill's configuration RPC is not affected by this setting."));
			note->setObjectName(QStringLiteral("vpv.developer.rpc_sidecar.note"));
			layout->addWidget(note);
			return { QStringLiteral("developer"), QStringLiteral("rpc_sidecar"), QStringLiteral("RPC sidecar access"),
				QStringLiteral("Who may reach VP-V's projector-test and calibration RPC (default: this PC only)."), body };
		}
	}

	std::vector<UnitCard> WithGeneralPageCards(EditorKit& kit, const QString& unitId, std::vector<UnitCard> taken)
	{
		if (unitId == QStringLiteral("developer"))
		{
			taken.push_back(CaptureFixesCard(kit));
			taken.push_back(RpcSidecarCard(kit));
		}
		else if (unitId == QStringLiteral("output"))
			taken.push_back(ActivityToastCard(kit));
		else if (unitId == QStringLiteral("both"))
		{
			taken.push_back(RoomLightsCard(kit));
			taken.push_back(FilePlaybackCard(kit));
		}
		return taken;
	}

	QLineEdit* BindUtf8TextField(EditorKit& kit, const QString& section, const QString& key,
		const QString& fallback, const QString& accessibleName)
	{
		auto* edit = new QLineEdit(kit.value(section, key, fallback));
		edit->setObjectName(kit.controlName(section, key));
		edit->setAccessibleName(accessibleName);
		EditorKit* k = &kit;
		QObject::connect(edit, &QLineEdit::textChanged, edit, [k, edit, section, key](const QString& text)
		{
			if (text.trimmed().isEmpty())
				k->removeKnown(section, key);
			else
				k->setKnown(section, key, text);
			k->markDirty(edit);
		});
		return edit;
	}

	void RefreshGlobalActionsPlaceholder(QWidget* root, bool vpvOn)
	{
		if (!root) return;
		if (auto* edit = root->findChild<QLineEdit*>(QStringLiteral("config.shortcuts.global_actions")))
		{
			if (edit->property("vpvExplicitOverride").toBool() && edit->text().trimmed().isEmpty())
			{
				edit->setPlaceholderText(QStringLiteral("Explicitly none (click Reset to restore pathway default)"));
				return;
			}
			edit->setPlaceholderText(vpvOn ?
				QStringLiteral("Default: state_report (for example: state_report, config_editor, toggle_noui)") :
				QStringLiteral("Default: none (Original pathway; for example: config_editor, toggle_noui)"));
		}
	}

	std::vector<QWidget*> BothPathwayCards(EditorKit& kit)
	{
		auto makeColumn = [](QWidget* body) -> QVBoxLayout*
		{
			auto* layout = new QVBoxLayout(body);
			layout->setContentsMargins(0, 0, 0, 0);
			layout->setSpacing(8);
			return layout;
		};
		auto addCard = [](std::vector<QWidget*>& cards, EditorKit& kitRef, const QString& id,
			const QString& title, const QString& description, QWidget* body)
		{
			QWidget* card = kitRef.createCard(title, description, body);
			if (!card) card = body;
			card->setObjectName(QStringLiteral("vpv.system.card.") + id);
			card->setProperty("vpvCardTitle", title);
			cards.push_back(card);
		};

		std::vector<QWidget*> cards;
		EditorKit* k = &kit;

		// ---- Capture & Signal Bridges ----
		{
			auto* body = new QWidget;
			QVBoxLayout* column = makeColumn(body);
			auto* form = new QFormLayout;
			form->setContentsMargins(0, 0, 0, 0);
			form->setVerticalSpacing(8);
			column->addLayout(form);
			if (QComboBox* ycbcr12 = kit.bindChoiceField(QStringLiteral("decklink"), QStringLiteral("ycbcr_12bit_capture"),
				{ QStringLiteral("v210"), QStringLiteral("auto"), QStringLiteral("rgb12"), QStringLiteral("off") },
				{ QStringLiteral("10-bit 4:2:2, keeps BTB/WTW (default)"),
				  QStringLiteral("Auto (same as 10-bit 4:2:2 v210)"),
				  QStringLiteral("12-bit RGB from the card, clips BTB/WTW (earlier default)"),
				  QStringLiteral("Refuse the signal (older behaviour)") }))
			{
				ycbcr12->setToolTip(QStringLiteral(
					"DeckLink only: a source sending 12-bit YCbCr 4:2:2 (some players and consoles); the SDK has no 12-bit "
					"YCbCr capture format. 10-bit 4:2:2 (default): the signal as sent minus the lowest two bits; "
					"below-black/above-white kept and VP owns the colour matrix. 12-bit RGB: the card converts to full-range "
					"12-bit RGB when it offers that for the mode (all 12 bits, but the card's conversion clips "
					"below-black/above-white and out-of-gamut values), otherwise 10-bit 4:2:2. Refuse: no picture."));
				form->addRow(QStringLiteral("12-bit YCbCr signals (DeckLink)"), ycbcr12);
			}
			// Startup hardware keys (DeckLink RGB packing, DirectShow P010 conversion, clock PPM): bound to decklink /
			// directshow.* in the VP-V dialog now that Bill's page no longer carries them.
			Vpv::AddStartupHardwareRows(form, kit);
			if (QCheckBox* handoff = kit.bindCheckField(
				QStringLiteral("Hand LLDV / HDR10 sent as RGB to the normal path"),
				QStringLiteral("general"), QStringLiteral("dv_tunnel_handoff"), true))
			{
				handoff->setToolTip(QStringLiteral(
					"With DV Tunneling, a signal that carries no tunnel metadata for about a second and is either 10-bit RGB "
					"or BT.2020 RGB without an HDR flag (LLDV or HDR10 converted to RGB, for example by an HDFury) leaves the "
					"tunnel path: it is shown normally and treated as PQ HDR (8-bit LLDV included) instead of staying black or "
					"being shown as SDR. A tunnel arriving later takes the signal back. LLDV and HDR10 sent as YCbCr are also "
					"declined by the tunnel (it is only ever 8-bit RGB), even under a profile set to DV Tunneling, and get the "
					"normal LLDV / newlldv handling. Default on. Applies live when you click Apply. Key: dv_tunnel_handoff."));
				column->addWidget(handoff);
			}
			if (QCheckBox* sdrVeto = kit.bindCheckField(
				QStringLiteral("Return real SDR to SDR from the picture (SDR veto)"),
				QStringLiteral("general"), QStringLiteral("newlldv_sdr_veto"), true))
			{
				sdrVeto->setToolTip(QStringLiteral(
					"With Bill's \"Alternate LLDV detection\" (DV page), SDR sent as BT.2020 returns to SDR when the picture "
					"shows SDR highlights (at a cut, after evidence in two shots; once per signal). Default on. Key: newlldv_sdr_veto."));
				column->addWidget(sdrVeto);
			}
			// The VP explanation of Bill's newlldv switch (his label and help are back on his DV page).
			column->addWidget(Note(kit, QStringLiteral(
				"Bill's \"Alternate LLDV detection\" (DV page, key newlldv): a BT.2020, 10/12-bit signal without an HDR "
				"InfoFrame is shown as PQ HDR after 1.5 s: LLDV, and HDR10 whose HDR flag was dropped (for example an HDFury "
				"with its HDR toggle off). Metadata comes from the LLDV profile; peak detection works as usual. Never for the "
				"DV tunnel, BT.709 or a source that sends an HDR InfoFrame. These switches apply to all LLDV profiles and to "
				"HDR10 without an HDR flag. VP-V's DV tunnel handoff and SDR veto apply live when you click Apply (Bill's newlldv on the DV page still requires restarting VideoProcessor).")));
			// Hunt 2 (2026-10-17): VP-0179 recovery policy, read once at startup (default on).
			if (QCheckBox* boundedRecovery = kit.bindCheckField(QStringLiteral("Bounded invalid-capture recovery"),
				QStringLiteral("general"), QStringLiteral("bounded_invalid_capture_recovery"), true))
			{
				boundedRecovery->setToolTip(QStringLiteral(
					"On (default): a bounded 1500 ms grace after an invalid capture state; only a valid capture state cancels "
					"recovery. Off: the earlier recovery, which keeps the frame counter. Takes effect when VP restarts."));
				column->addWidget(boundedRecovery);
			}
			// Delta 6 / startup switches (VpvStartupSchema.h): saved startup state for VP-V controls.
			if (QCheckBox* useFrameQueue = kit.bindCheckField(QStringLiteral("Use the frame queue"),
				QStringLiteral("general"), QStringLiteral("use_frame_queue"), true))
			{
				useFrameQueue->setToolTip(QStringLiteral(
					"Enables the renderer's frame queue (restarts the renderer when you click Apply and applies at start; the main window's use-queue check); on is the normal setting."));
				column->addWidget(useFrameQueue);
			}
			if (QCheckBox* queueAutoReset = kit.bindCheckField(QStringLiteral("Reset the queue automatically"),
				QStringLiteral("general"), QStringLiteral("queue_auto_reset"), true))
			{
				queueAutoReset->setToolTip(QStringLiteral(
					"Resets an over-full queue by itself at the queue recovery threshold."));
				column->addWidget(queueAutoReset);
			}
			if (QCheckBox* keepFullscreen = kit.bindCheckField(
				QStringLiteral("Stay fullscreen and retry after a renderer failure"),
				QStringLiteral("general"), QStringLiteral("renderer_failure_keep_fullscreen"), true))
			{
				keepFullscreen->setToolTip(QStringLiteral(
					"On (default): after a renderer failure VP stays fullscreen and retries; "
					"off: fullscreen is left and the renderer waits for a manual restart."));
				column->addWidget(keepFullscreen);
			}
			if (QCheckBox* statsOverlay = kit.bindCheckField(QStringLiteral("Show statistics overlay"),
				QStringLiteral("general"), QStringLiteral("stats_overlay"), false))
			{
				statsOverlay->setToolTip(QStringLiteral(
					"Shows the statistics overlay (applies live when you click Apply and at start; the statistics key also toggles it)."));
				column->addWidget(statsOverlay);
			}
			// P-LOST A14: the VP-V recovery switch is inactive (Bill's recovery is in force, the VP-V fix is
			// offered to Bill). The checkbox shows the stored value, greyed; the key is never rewritten.
			QCheckBox* magewellRecover = kit.bindCheckField(
				QStringLiteral("Magewell: recover from capture faults (inactive: Bill's recovery in force)"),
				QStringLiteral("general"), QStringLiteral("magewell_recover_faults"), true);
			if (magewellRecover)
			{
				magewellRecover->setEnabled(false);
				const RetiredSettings::Key* retired = RetiredSettings::FindVpvGeneralKey("magewell_recover_faults");
				const QString retiredReason = retired
					? QString::fromUtf8(retired->replacement)
					: QStringLiteral("Bill's Magewell recovery is in force in both pathways; magewell_recover_faults is retired and ignored");
				magewellRecover->setToolTip(QStringLiteral(
					"Retired setting (inactive). %1. The value in the configuration file is kept as it is.").arg(retiredReason));
				column->addWidget(magewellRecover);
			}
			auto* magewellNote = Note(kit, QStringLiteral(
				"Retired setting — Magewell recovery: Bill's in force; magewell_recover_faults ignored"));
			magewellNote->setObjectName(QStringLiteral("vpv.both.magewell_recovery.note"));
			column->addWidget(magewellNote);
			// Shown only when the stored value asks for non-default behaviour (false): no silent no-op.
			magewellNote->setVisible(magewellRecover != nullptr && !magewellRecover->isChecked());
			addCard(cards, kit, QStringLiteral("capture_bridges"), QStringLiteral("Capture & Signal Bridges"),
				QStringLiteral("Capture format, Dolby Vision hand-off, and capture recovery switches that act on both pathways."), body);
		}

		// ---- Global Shortcuts & Problem Reports ----
		{
			auto* body = new QWidget;
			QVBoxLayout* layout = makeColumn(body);
			if (QCheckBox* globalHotkeys = kit.bindCheckField(
				QStringLiteral("Every shortcut works while another application has focus"),
				QStringLiteral("shortcuts"), QStringLiteral("global_hotkeys"), false))
			{
				globalHotkeys->setToolTip(QStringLiteral(
					"Off (recommended): shortcuts act only while VideoProcessor (its window or its fullscreen "
					"picture) has focus, except the actions listed below; keys pressed in another application "
					"(MPC-HC, a browser) are left to that application. On: every shortcut also acts, and the "
					"Config and video-only keys are taken, while another application has focus."));
				layout->addWidget(globalHotkeys);
			}
			// Bug hunt 3 (SH6): the actions that stay global with global_hotkeys off.
			{
				auto* globalActionsRow = new QWidget;
				auto* globalActionsLayout = new QHBoxLayout(globalActionsRow);
				globalActionsLayout->setContentsMargins(0, 0, 0, 0);
				auto* globalActionsLabel = new QLabel(QStringLiteral("Global actions"));
				// GEM-037 + GF-P5 S13: absent key stays empty so saving never writes it, while the placeholder
				// follows the file's pathway via ShortcutDefaults.h OriginalPathwayForConfig (same rule as the player).
				const QString absent = QStringLiteral("\x01");   // not a value a key can hold: "the key is absent"
				const QString rawGlobalActions = kit.value(QStringLiteral("shortcuts"),
					QStringLiteral("global_actions"), absent);
				const bool explicitGlobalActions = (rawGlobalActions != absent);
				const QString storedActions = explicitGlobalActions ? rawGlobalActions : QString();
				auto* globalActions = new QLineEdit(storedActions);
				globalActions->setObjectName(kit.controlName(QStringLiteral("shortcuts"), QStringLiteral("global_actions")));
				globalActions->setAccessibleName(QStringLiteral("Global actions"));
				globalActions->setProperty("vpvExplicitOverride", explicitGlobalActions);
				auto updateGlobalActionsPlaceholder = [k, globalActions, absent]() {
					const bool isExplicit = globalActions->property("vpvExplicitOverride").toBool();
					if (isExplicit && globalActions->text().trimmed().isEmpty())
					{
						globalActions->setPlaceholderText(QStringLiteral("Explicitly none (click Reset to restore pathway default)"));
						return;
					}
					const bool originalOn = ::OriginalPathwayForConfig(
						[k, &absent](const char* section, const char* key, std::string& out)
						{
							const QString v = k->value(QString::fromLatin1(section), QString::fromLatin1(key), absent);
							if (v == absent)
								return false;
							out = v.toStdString();
							return true;
						});
					globalActions->setPlaceholderText(!originalOn ?
						QStringLiteral("Default: state_report (for example: state_report, config_editor, toggle_noui)") :
						QStringLiteral("Default: none (Original pathway; for example: config_editor, toggle_noui)"));
				};
				updateGlobalActionsPlaceholder();
				globalActions->setToolTip(QStringLiteral(
					"Comma-separated [shortcuts] actions that act while another application has focus, such as "
					"config_editor or toggle_noui. Default: state_report (Ctrl+Alt+D, report a problem) in the VP-V pathways, none in the "
					"Original pathway; empty: none. Use the Reset button beside the field to remove an explicit override and return to "
					"the pathway default. For MPC-HC file playback leave "
					"out actions whose keys MPC uses itself (Alt+Enter, Ctrl+1..4, Ctrl+I)."));
				auto* resetGlobalActions = new QToolButton;
				resetGlobalActions->setObjectName(globalActions->objectName() + QStringLiteral(".reset"));
				resetGlobalActions->setIcon(resetGlobalActions->style()->standardIcon(QStyle::SP_BrowserReload));
				resetGlobalActions->setFixedSize(26, 26);
				resetGlobalActions->setToolTip(QStringLiteral("Remove explicit global_actions override (restore pathway default)"));
				resetGlobalActions->setAccessibleName(resetGlobalActions->toolTip());
				resetGlobalActions->setEnabled(explicitGlobalActions);
				QObject::connect(globalActions, &QLineEdit::textChanged, globalActions,
					[k, globalActions, resetGlobalActions, updateGlobalActionsPlaceholder](const QString& text)
				{
					globalActions->setProperty("vpvExplicitOverride", true);
					resetGlobalActions->setEnabled(true);
					updateGlobalActionsPlaceholder();
					k->setKnown(QStringLiteral("shortcuts"), QStringLiteral("global_actions"), text.trimmed());
					k->markDirty(globalActions);
				});
				QObject::connect(resetGlobalActions, &QToolButton::clicked, globalActions,
					[k, globalActions, resetGlobalActions, updateGlobalActionsPlaceholder]()
				{
					{
						const QSignalBlocker blocker(globalActions);
						globalActions->clear();
					}
					globalActions->setProperty("vpvExplicitOverride", false);
					resetGlobalActions->setEnabled(false);
					updateGlobalActionsPlaceholder();
					k->removeKnown(QStringLiteral("shortcuts"), QStringLiteral("global_actions"));
					k->markDirty(globalActions);
				});
				globalActionsLayout->addWidget(globalActionsLabel);
				globalActionsLayout->addWidget(globalActions, 1);
				globalActionsLayout->addWidget(resetGlobalActions);
				layout->addWidget(globalActionsRow);
			}
			auto* abHelp = new QLabel(QStringLiteral(
				"Settings are the primary control; shortcuts are a backup for A/B comparison. A key's change "
				"lasts until restart, a profile change, or applying that setting here, and the statistics "
				"overlay shows it on its \"Key override\" line. Keys marked DirectShow only do nothing with "
				"VP Renderer."));
			abHelp->setWordWrap(true);
			abHelp->setObjectName(QStringLiteral("fieldHelp"));
			layout->addWidget(abHelp);

			// Report-a-problem (StateReportSettings.h): the switches beside the
			// Shortcuts page's "Save problem report" (default Ctrl+Alt+D).
			auto* reportsTitle = new QLabel(QStringLiteral("Problem reports"));
			reportsTitle->setObjectName(QStringLiteral("config.logging.reports_title"));
			QFont reportsFont = reportsTitle->font();
			reportsFont.setBold(true);
			reportsTitle->setFont(reportsFont);
			layout->addWidget(reportsTitle);
			if (QCheckBox* autoReport = kit.bindCheckField(QStringLiteral("Save a problem report automatically"),
				QStringLiteral("logging"), QStringLiteral("auto_report"), false))
			{
				const QString autoReportHelp = QStringLiteral(
					"When VP recovers from a stall or a source gap, or a renderer reset fails, it saves a problem report "
					"by itself: at most one every 10 minutes and five per run. Default: off.");
				autoReport->setToolTip(autoReportHelp);
				autoReport->setAccessibleDescription(autoReportHelp);
				layout->addWidget(autoReport);
			}
			if (QCheckBox* reportThumbnail = kit.bindCheckField(QStringLiteral("Include a small picture in problem reports"),
				QStringLiteral("logging"), QStringLiteral("report_thumbnail"), false))
			{
				const QString thumbHelp = QStringLiteral(
					"Adds a 480-pixel-wide copy of the next rendered frame to each report (VP Renderer only). "
					"Default: off - reports then hold no pictures.");
				reportThumbnail->setToolTip(thumbHelp);
				reportThumbnail->setAccessibleDescription(thumbHelp);
				layout->addWidget(reportThumbnail);
			}
			layout->addWidget(Note(kit, QStringLiteral(
				"Press the problem-report shortcut (Shortcuts page, default Ctrl+Alt+D) or choose \"Save problem report\" "
				"in VP's window menu right after you see a problem. VP saves the last few seconds of its state - timings, "
				"decisions, Dynamic Drive commands, settings, the log and system details, without your name or private "
				"folder paths - to logs\\reports (the newest 20 are kept). Send the .zip file with a short description.")));
			const bool remote = kit.remoteTarget().remote;
			auto* openReports = new QPushButton(QStringLiteral("Open reports folder"));
			openReports->setObjectName(QStringLiteral("config.logging.open_reports"));
			openReports->setEnabled(!remote);
			if (remote)
				openReports->setToolTip(QStringLiteral("Reports are on the VP computer."));
			openReports->setAccessibleDescription(QStringLiteral("Open the folder containing VideoProcessor problem reports."));
			auto* actions = new QHBoxLayout;
			actions->addWidget(openReports);
			actions->addStretch();
			layout->addLayout(actions);
			const QString logDirectory = QFileInfo(kit.configPath()).absoluteDir().filePath(QStringLiteral("logs"));
			const QString reportsDirectory = QDir(logDirectory).filePath(QStringLiteral("reports"));
			QObject::connect(openReports, &QPushButton::clicked, openReports, [k, reportsDirectory]
			{
				if (!QDir(reportsDirectory).exists())
				{
					QMessageBox::information(k->window(), QStringLiteral("Problem reports"),
						QStringLiteral("No problem report has been saved yet. Press the problem-report shortcut in VP first."));
					return;
				}
				if (!QDesktopServices::openUrl(QUrl::fromLocalFile(reportsDirectory)))
					QMessageBox::warning(k->window(), QStringLiteral("Problem reports"),
						QStringLiteral("Windows could not open the reports folder."));
			});
			addCard(cards, kit, QStringLiteral("shortcuts_reports"), QStringLiteral("Global Shortcuts & Problem Reports"),
				QStringLiteral("Global shortcut behaviour and saved state reports (Bill's own shortcut and logging settings stay on his pages)."), body);
		}
		return cards;
	}

	void ApplyMotionAheadText(QComboBox* motionAhead)
	{
		// B1 (owner 2026-11-10, doc 91 C): the value is the minimum; the look-ahead runs every frame queued ahead.
		motionAhead->setItemText(motionAhead->findData(QStringLiteral("4")), QStringLiteral("On (looks ahead across the queued frames)"));
		motionAhead->setItemText(motionAhead->findData(QStringLiteral("0")), QStringLiteral("Off"));
		// Settings guide audit 2026-10-24: the forced 5-frame queue minimum is gone (r6 fix 2) and the
		// look-ahead is a time (r6 fix 3), so the old "holds at least 5" text was wrong.
		// C2 gate SHOULD 3 (rule 6): the ceiling in the text is VpSkeleton::kAheadCeiling, never a literal.
		motionAhead->setToolTip(QStringLiteral(
			"NVIDIA GPUs: the optical-flow engine computes the motion ahead of the picture on its own hardware, off "
			"the render path. On: the look-ahead runs every frame queued ahead of render (up to the ahead-compute ceiling, %1 frames); the value "
			"is the minimum the queue keeps for it (about 67 ms: 2 frames at 24p, 4 at 50/60p). It never lengthens "   // GENERAL-REF: worked example in user-facing text; the depth is derived from the measured content rate
			"the queue beyond that minimum; on a short queue it looks less far ahead, and with no frames ahead the "
			"de-judder estimates at render time or holds. The low-latency queue switches it off. Off, or other GPUs: "
			"VP's matcher at render time.").arg(VpSkeleton::kAheadCeiling));
	}
}
