// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// VP-V's "Profile use" controls for the Queue and Rendering profile pages (Stage C detached vpv.cfg):
// the frame-rate rule ("use this profile for sources above N fps") and, for queues, "Use this queue:
// only when chosen / by rules / 50 Hz and faster sources". They sit in a VP-V dialog card ("System"
// / On both pathways) with a profile picker backed by a dialog-owned profile list (read-only mirror
// of Bill's profile section names). All edits read and write `when` strictly inside `vpv.cfg`
// (`ProfileRuleStore`) and NEVER mutate Bill's live `rule`/`useRule` widgets or `VideoProcessor.cfg`
// (so Discard/Cancel rolls back `vpvDoc_` cleanly and Apply saves strictly to `vpv.cfg`). Object
// names are preserved (config.<page>.rate_rule, rate_rule_fps, rate_rule_note, use_mode.*).
// UI thread only; C++14.

#include <QButtonGroup>
#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QObject>
#include <QRadioButton>
#include <QRegularExpression>
#include <QLocale>
#include <QSignalBlocker>
#include <QString>
#include <QVBoxLayout>
#include <QWidget>
#include <VP-V/modules/control/config/config_pages/VpvSection.h>
#include <functional>
#include <map>
#include <memory>
#include <vector>

namespace Vpv
{
	struct ProfileRuleStore
	{
		// Read the profile's `when` rule strictly from vpv.cfg (vpvDoc_); empty = unset in vpv.cfg.
		std::function<QString(const QString& section)> readVpvRule;
		// Write (or remove when ruleText.trimmed().isEmpty()) the profile's `when` rule strictly
		// into vpv.cfg (vpvDoc_) and mark the detached VP-V dialog dirty. Never touches hostWin_.
		std::function<void(const QString& section, const QString& ruleText)> writeVpvRule;
	};

	namespace ProfileUseDetail
	{
		inline QString Name(const QString& sectionPrefix, const QString& key)
		{
			return QStringLiteral("config.%1.%2").arg(sectionPrefix, key);
		}

		// The picker lists profiles from a dialog-owned QListWidget and keeps selection in sync
		// within the dialog (never mutating Bill's host window).
		inline void FollowList(QComboBox* picker, QListWidget* list)
		{
			const auto rebuild = [picker, list]()
			{
				const QSignalBlocker blocker(picker);
				picker->clear();
				for (int row = 0; row < list->count(); ++row)
					picker->addItem(list->item(row)->text(), list->item(row)->data(Qt::UserRole));
				picker->setCurrentIndex(list->currentRow());
			};
			rebuild();
			QAbstractItemModel* model = list->model();
			QObject::connect(model, &QAbstractItemModel::rowsInserted, picker, rebuild);
			QObject::connect(model, &QAbstractItemModel::rowsRemoved, picker, rebuild);
			QObject::connect(model, &QAbstractItemModel::rowsMoved, picker, rebuild);
			QObject::connect(model, &QAbstractItemModel::dataChanged, picker, rebuild);
			QObject::connect(model, &QAbstractItemModel::modelReset, picker, rebuild);
			QObject::connect(list, &QListWidget::currentRowChanged, picker, [picker](int row)
			{
				const QSignalBlocker blocker(picker);
				picker->setCurrentIndex(row);
			});
			const auto selectRow = [list](int row)
			{
				if (row >= 0 && row < list->count() && list->currentRow() != row)
					list->setCurrentRow(row);
			};
			QObject::connect(picker, qOverload<int>(&QComboBox::activated), list, selectRow);
			QObject::connect(picker, qOverload<int>(&QComboBox::currentIndexChanged), list, selectRow);
		}

		inline bool CanWriteRuleForSection(const QString& section)
		{
			return !section.isEmpty() &&
				section.compare(QStringLiteral("queue"), Qt::CaseInsensitive) != 0 &&
				section.compare(QStringLiteral("vprenderer"), Qt::CaseInsensitive) != 0;
		}
	}

	// Builds a detached VP-V "Profile use" card for Queue ("queue") or Rendering ("vprenderer")
	// backed strictly by `store` (vpv.cfg / vpvDoc_). `list` is a dialog-owned QListWidget populated
	// read-only from Bill's profile sections. Never touches hostWin_ or VideoProcessor.cfg.
	inline void AddVpvProfileUseRows(const QString& sectionPrefix, const QString& pageTitle,
		QListWidget* list, ProfileRuleStore store,
		const std::function<QLabel*(const QString&)>& helpLabel,
		std::vector<UnitCard>& cards)
	{
		using namespace ProfileUseDetail;
		if (sectionPrefix != QStringLiteral("queue") && sectionPrefix != QStringLiteral("vprenderer")) return;
		if (!list) return;
		const auto help = [&helpLabel](const QString& text) -> QLabel*
		{
			QLabel* label = helpLabel ? helpLabel(text) : nullptr;
			if (!label) { label = new QLabel(text); label->setWordWrap(true); }
			return label;
		};

		struct CardState
		{
			ProfileRuleStore store;
			QString section;
			bool loading = false;
			bool queueRulesModeSelected = false;
			std::map<QString, QString> customRules;
		};
		auto state = std::make_shared<CardState>();
		state->store = std::move(store);

		const auto sectionAt = [list](int row) -> QString
		{
			if (row < 0 || row >= list->count()) return QString();
			QListWidgetItem* item = list->item(row);
			return item ? item->data(Qt::UserRole).toString() : QString();
		};
		const auto readRule = [state](const QString& section) -> QString
		{
			return (state->store.readVpvRule && !section.isEmpty())
				? state->store.readVpvRule(section).trimmed()
				: QString();
		};
		const auto writeRule = [state](const QString& section, const QString& text)
		{
			if (state->store.writeVpvRule && CanWriteRuleForSection(section))
				state->store.writeVpvRule(section, text.trimmed());
		};

		auto* body = new QWidget;
		auto* layout = new QVBoxLayout(body);
		layout->setContentsMargins(0, 0, 0, 0);
		layout->setSpacing(8);
		{
			auto* pickerRow = new QHBoxLayout;
			pickerRow->addWidget(new QLabel(QStringLiteral("Profile")));
			auto* picker = new QComboBox;
			picker->setObjectName(QStringLiteral("vpv.both.%1.profile").arg(sectionPrefix));
			picker->setAccessibleName(QStringLiteral("%1 profile").arg(pageTitle));
			picker->setToolTip(QStringLiteral(
				"The %1 profile whose VP-V rule override in vpv.cfg these controls edit (never modifies VideoProcessor.cfg).").arg(pageTitle));
			pickerRow->addWidget(picker, 1);
			layout->addLayout(pickerRow);
			FollowList(picker, list);
		}

		// The common queue / rendering frame-rate rule ("use this profile above N fps"), stored
		// strictly in vpv.cfg so Cancel rolls back cleanly and Apply writes only to vpv.cfg.
		auto* rateRow = new QWidget;
		auto* rateLayout = new QHBoxLayout(rateRow);
		rateLayout->setContentsMargins(0, 0, 0, 0);
		auto* rateRule = new QCheckBox(sectionPrefix == QStringLiteral("queue") ?
			QStringLiteral("Use this queue for sources above") : QStringLiteral("Use this profile for sources above"));
		rateRule->setObjectName(Name(sectionPrefix, QStringLiteral("rate_rule")));
		auto* rateThreshold = new QDoubleSpinBox;
		rateThreshold->setObjectName(Name(sectionPrefix, QStringLiteral("rate_rule_fps")));
		rateThreshold->setRange(1.0, 1000.0);
		rateThreshold->setDecimals(2);
		rateThreshold->setValue(59.0);
		rateThreshold->setSuffix(QStringLiteral(" fps"));
		rateThreshold->setMaximumWidth(120);
		rateLayout->addWidget(rateRule);
		rateLayout->addWidget(rateThreshold);
		rateLayout->addStretch();
		auto* rateNote = help(QStringLiteral(
			"This profile has a custom rule in vpv.cfg; clear or edit it in vpv.cfg to use the frame-rate switch."));
		rateNote->setObjectName(Name(sectionPrefix, QStringLiteral("rate_rule_note")));
		rateNote->setVisible(false);

		std::function<void()> syncUse;
		if (sectionPrefix == QStringLiteral("queue"))
		{
			// Fixed-constant batch 2026-10-18 (owner [[vp-general-not-fixed]]): the button writes the
			// class rule - every source at the video rate floor and above (DejudderPolicy::VideoRateFloorHz,
			// 49 Hz: 50, 59.94, 60, 100, 119.88, 120, 144, 240 ...) - instead of the fixed 49-61 band.
			static const QString kRate5060 = QStringLiteral("${cadence} >= 49");
			static const QString kRate5060Legacy = QStringLiteral("${cadence} == 49-61");
			const auto isRateRule = [](const QString& text) { return text == kRate5060 || text == kRate5060Legacy; };
			rateRow->setVisible(false);
			auto* useRow = new QWidget;
			useRow->setObjectName(Name(sectionPrefix, QStringLiteral("use_mode")));
			auto* useLayout = new QHBoxLayout(useRow);
			useLayout->setContentsMargins(0, 0, 0, 0);
			useLayout->addWidget(new QLabel(QStringLiteral("Use this queue:")));
			auto* offButton = new QRadioButton(QStringLiteral("Only when chosen (shortcut or by hand)"));
			offButton->setObjectName(Name(sectionPrefix, QStringLiteral("use_mode.off")));
			auto* rulesButton = new QRadioButton(QStringLiteral("By rules"));
			rulesButton->setObjectName(Name(sectionPrefix, QStringLiteral("use_mode.rules")));
			auto* rateButton = new QRadioButton(QStringLiteral("50 Hz and faster sources"));
			rateButton->setObjectName(Name(sectionPrefix, QStringLiteral("use_mode.rate5060")));
			rateButton->setToolTip(QStringLiteral(
				"Writes the rule ${cadence} >= 49 to vpv.cfg: every video-rate signal (50, 59.94, 60, 100, 120 Hz and faster), "
				"the same 50 Hz floor the film / video classification uses. Film sent in a 60 Hz signal (3:2) matches too "
				"until the cadence detection keeps it on the regular path. A rule saved as ${cadence} == 49-61 (50/60 Hz "
				"only) still shows here and is kept until this button is clicked again."));
			auto* group = new QButtonGroup(useRow);
			group->setExclusive(true);
			for (QRadioButton* b : { offButton, rulesButton, rateButton })
			{
				group->addButton(b);
				useLayout->addWidget(b);
			}
			useLayout->addStretch();
			layout->addWidget(useRow);
			auto* ruleRow = new QWidget;
			auto* ruleLayout = new QHBoxLayout(ruleRow);
			ruleLayout->setContentsMargins(0, 0, 0, 0);
			ruleLayout->addWidget(new QLabel(QStringLiteral("Rule")));
			auto* ruleEdit = new QLineEdit;
			ruleEdit->setObjectName(Name(sectionPrefix, QStringLiteral("use_mode.rule_edit")));
			ruleEdit->setAccessibleName(QStringLiteral("Queue rule expression"));
			ruleEdit->setPlaceholderText(QStringLiteral("e.g. ${cadence} >= 49 or ${width} >= 3840"));   // GENERAL-REF: illustrative UI placeholder example for user-authored width rule
			ruleEdit->setToolTip(QStringLiteral(
				"Rule expression saved to [queue.<name>] when in vpv.cfg when 'By rules' is selected."));
			ruleLayout->addWidget(ruleEdit, 1);
			layout->addWidget(ruleRow);
			layout->addWidget(help(QStringLiteral(
				"An empty rule is not saved in vpv.cfg: the queue is then used only when chosen. When By rules is "
				"selected, edit the rule above (a hand-written rule is kept aside while one of the other two choices "
				"is on, and By rules brings it back).")));

			syncUse = [state, readRule, offButton, rulesButton, rateButton, ruleEdit, isRateRule]()
			{
				const bool editable = CanWriteRuleForSection(state->section);
				const QString text = readRule(state->section);
				if (!text.isEmpty() && !isRateRule(text))
				{
					state->customRules[state->section] = text;
					state->queueRulesModeSelected = false;
				}
				const QSignalBlocker a(offButton), b(rulesButton), c(rateButton), d(ruleEdit);
				offButton->setEnabled(editable);
				rulesButton->setEnabled(editable);
				rateButton->setEnabled(editable);
				const bool isRate = isRateRule(text);
				const bool isRules = (!text.isEmpty() && !isRate) || state->queueRulesModeSelected;
				offButton->setChecked(text.isEmpty() && !state->queueRulesModeSelected);
				rateButton->setChecked(isRate && !state->queueRulesModeSelected);
				rulesButton->setChecked(isRules);
				ruleEdit->setEnabled(editable && isRules);
				ruleEdit->setText(isRules ? text : QString());
			};

			auto keepCustom = [state, readRule, isRateRule]()
			{
				const QString text = readRule(state->section);
				if (!text.isEmpty() && !isRateRule(text))
					state->customRules[state->section] = text;
			};

			QObject::connect(offButton, &QRadioButton::toggled, useRow, [state, writeRule, keepCustom, ruleEdit](bool on)
			{
				if (!on || state->loading) return;
				keepCustom();
				state->queueRulesModeSelected = false;
				writeRule(state->section, QString());
				const QSignalBlocker b(ruleEdit);
				ruleEdit->setEnabled(false);
				ruleEdit->clear();
			});
			QObject::connect(rulesButton, &QRadioButton::toggled, useRow, [state, readRule, writeRule, isRateRule, ruleEdit](bool on)
			{
				if (!on || state->loading) return;
				state->queueRulesModeSelected = true;
				const QString text = readRule(state->section);
				const auto it = state->customRules.find(state->section);
				if (it != state->customRules.end() && !it->second.isEmpty() && (text.isEmpty() || isRateRule(text)))
				{
					writeRule(state->section, it->second);
				}
				const bool editable = CanWriteRuleForSection(state->section);
				const QSignalBlocker b(ruleEdit);
				ruleEdit->setEnabled(editable);
				ruleEdit->setText(readRule(state->section));
			});
			QObject::connect(rateButton, &QRadioButton::toggled, useRow, [state, writeRule, keepCustom, ruleEdit](bool on)
			{
				if (!on || state->loading) return;
				keepCustom();
				state->queueRulesModeSelected = false;
				writeRule(state->section, kRate5060);
				const QSignalBlocker b(ruleEdit);
				ruleEdit->setEnabled(false);
				ruleEdit->clear();
			});
			QObject::connect(ruleEdit, &QLineEdit::textChanged, useRow, [state, rulesButton, writeRule, isRateRule](const QString& text)
			{
				if (state->loading || !rulesButton->isChecked()) return;
				const QString trimmed = text.trimmed();
				if (!trimmed.isEmpty() && !isRateRule(trimmed))
					state->customRules[state->section] = trimmed;
				else if (trimmed.isEmpty())
					state->customRules.erase(state->section);
				writeRule(state->section, trimmed);
			});
		}
		layout->addWidget(rateRow);
		layout->addWidget(rateNote);

		auto syncRate = [state, readRule, rateRule, rateThreshold, rateNote]()
		{
			const QSignalBlocker blockRule(rateRule);
			const QSignalBlocker blockThreshold(rateThreshold);
			const bool editable = CanWriteRuleForSection(state->section);
			const QString text = readRule(state->section);
			// ${cadence} is the exact rate (59.94); ${source_rate} is a whole
			// number (59.94 reads as 59), so the switch writes cadence. Rules
			// written with source_rate are still recognised.
			const QRegularExpressionMatch match = QRegularExpression(QStringLiteral(
				"^\\$\\{(?:cadence|source_rate)\\}\\s*>\\s*([0-9]+(?:\\.[0-9]+)?)$")).match(text);
			const bool custom = !text.isEmpty() && !match.hasMatch();
			rateRule->setChecked(match.hasMatch());
			if (match.hasMatch()) rateThreshold->setValue(QLocale::c().toDouble(match.captured(1)));
			rateRule->setEnabled(editable && !custom);
			rateThreshold->setEnabled(editable && !custom);
			rateNote->setVisible(custom);
		};

		auto applyRateRule = [state, writeRule, rateRule, rateThreshold]()
		{
			if (state->loading) return;
			if (rateRule->isChecked())
			{
				writeRule(state->section, QStringLiteral("${cadence} > %1")
					.arg(QString::number(rateThreshold->value(), 'g', 6)));
			}
			else
			{
				writeRule(state->section, QString());
			}
		};

		QObject::connect(rateRule, &QCheckBox::toggled, rateRow, [applyRateRule](bool) { applyRateRule(); });
		QObject::connect(rateThreshold, qOverload<double>(&QDoubleSpinBox::valueChanged), rateRow,
			[rateRule, applyRateRule](double) { if (rateRule->isChecked()) applyRateRule(); });

		auto loadSection = [state, syncUse, syncRate](const QString& section)
		{
			state->loading = true;
			state->section = section;
			state->queueRulesModeSelected = false;
			if (syncUse) syncUse();
			syncRate();
			state->loading = false;
		};

		QObject::connect(list, &QListWidget::currentRowChanged, body, [sectionAt, loadSection](int row)
		{
			loadSection(sectionAt(row));
		});
		loadSection(sectionAt(list->currentRow() >= 0 ? list->currentRow() : 0));

		cards.push_back({ QStringLiteral("both"), QStringLiteral("profile_use_") + sectionPrefix,
			QStringLiteral("Profile use (%1)").arg(pageTitle),
			QStringLiteral("When a %1 profile is used: VP-V rule controls stored strictly in vpv.cfg.").arg(pageTitle), body });
	}
}
