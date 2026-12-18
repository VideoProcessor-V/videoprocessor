// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Bill's Queue page versus VP-V's queue settings (owner 2026-11-11: "our settings in our own sub menus so we're
// not overlapping them, greying out overlapping settings"; owner H 2026-11-10: Bill's pages stay his, his
// conflicting controls are GREYED with a pointer to the VP-V control, never moved or hidden).
//
// A Config page provider that uses only the generic OnBillField seam (the one existing hook call in
// ConfigEditorWindow.cpp; no Bill line is added). For each bound field of the Queue page, on every
// profile load / refresh:
//   VP-V pathway:
//     - Bill's "Active-picture lookahead" (0..8) is greyed with a pointer: VP-V's Auto look-ahead on the
//       VP-V page owns the same key (DIV-D-10);
//     - Bill's "Target frames" is greyed while the Target delay (target_latency_ms) is above 0 (the delay
//       is turned into frames per source rate; the frames value is only the fallback).
//   Original pathway: nothing of Bill's is greyed or changed (his page is his); VP-V's own queue controls
//     (low-latency path, Target delay with its By frames / By time choice, look-ahead Auto) are greyed because
//     the Original pathway ignores them (the card sits on the VP-V page's Input unit, GEM-049).
// The grey uses the "derivedSetting" property so the editor's profile reload keeps it. UI thread only; C++17.

#include <VP-V/modules/control/config/config_pages/VpvDitherChoiceSet.h>
#include <VP-V/modules/control/config/config_pages/VpvQueueRows.h>
#include <VP-V/host/ConfigPageHost.h>

#include <QComboBox>
#include <QDialog>
#include <QLabel>
#include <QListWidget>
#include <QListWidgetItem>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QString>
#include <QToolButton>
#include <QWidget>

#include <algorithm>

namespace Vpv
{
	namespace QueueGreyDetail
	{
		inline QString PointerText() { return QStringLiteral("Set on the VP-V page > Input > Queue target and low latency"); }
		inline QString OriginalOffText() { return QStringLiteral("Not used in the Original pathway (Bill's queue is in use)."); }
		inline QString BillLookaheadName() { return QStringLiteral("config.queue.active_picture_lookahead_frames"); }
		inline QString VpvLookaheadName() { return QStringLiteral("config.queue.active_picture_lookahead_frames.vpv"); }
		inline QString TargetFramesName() { return QStringLiteral("config.queue.target_frames"); }
		inline QString TargetDelayName() { return QStringLiteral("config.queue.target_latency_ms"); }
		inline QString LowLatencyPathName() { return QStringLiteral("config.queue.low_latency_path"); }

		inline void SetNote(QWidget* widget, const QString& text, bool on)
		{
			QString tip = widget->toolTip();
			tip.remove(QLatin1Char('\n') + text);
			tip.remove(text);
			if (on) tip = tip.isEmpty() ? text : tip + QLatin1Char('\n') + text;
			widget->setToolTip(tip);
		}

		// Greys a control for one reason (property `flag`), with a note; clears only its own grey.
		inline void Grey(QWidget* widget, const char* flag, const QString& note, bool grey)
		{
			if (!widget) return;
			if (grey)
			{
				widget->setProperty(flag, true);
				widget->setProperty("derivedSetting", true);
				widget->setEnabled(false);
				SetNote(widget, note, true);
			}
			else if (widget->property(flag).toBool())
			{
				widget->setProperty(flag, false);
				widget->setProperty("derivedSetting", false);
				widget->setEnabled(true);
				SetNote(widget, note, false);
			}
		}
		inline void GreyBills(QWidget* widget, bool grey) { Grey(widget, "vpvQueueGrey", PointerText(), grey); }
		inline void OffInOriginal(QWidget* widget, bool original) { Grey(widget, "vpvQueueOriginalOff", OriginalOffText(), original); }

		inline QWidget* FindQueueWidget(QWidget* from, const QString& name)
		{
			QWidget* top = from ? from->window() : nullptr;
			return top ? top->findChild<QWidget*>(name) : nullptr;
		}

		inline QWidget* BillHostWindow(QWidget* from)
		{
			QWidget* top = from ? from->window() : nullptr;
			if (top && top->findChild<QComboBox*>(QStringLiteral("config.queue.policy_preset")) == nullptr &&
				top->parentWidget())
			{
				QWidget* parentWin = top->parentWidget()->window();
				if (parentWin) return parentWin;
			}
			return top;
		}

		inline bool BelongsToHostWindow(const QWidget* candidate, const QWidget* host)
		{
			if (!candidate || !host) return false;
			if (candidate->window() == host) return true;
			// During QMainWindow::setCentralWidget(root), QEvent::ChildAdded fires inside
			// QObjectPrivate::setParent_helper before QWidgetPrivate::setParent_sys clears Qt::Window
			// on `root`, so candidate->window() transiently points to `root`. Accept descendants of
			// `host` that do not cross any child QDialog or other non-central top-level window.
			for (const QWidget* p = candidate; p && p != host; p = p->parentWidget())
			{
				if (qobject_cast<const QDialog*>(p) != nullptr)
					return false;
				if (p->parentWidget() != host && p->isWindow())
					return false;
			}
			return true;
		}

		template <typename T>
		inline T* FindSameWindowWidget(QWidget* from, const QString& name)
		{
			QWidget* host = BillHostWindow(from);
			if (!host) return nullptr;
			const QList<T*> matches = host->findChildren<T*>(name);
			for (T* candidate : matches)
				if (BelongsToHostWindow(candidate, host))
					return candidate;
			return nullptr;
		}

		inline void SyncBillQueuePolicy(QWidget* from)
		{
			QComboBox* queuePolicy = FindSameWindowWidget<QComboBox>(
				from, QStringLiteral("config.queue.policy_preset"));
			if (!queuePolicy) return;
			QSpinBox* targetFrames = FindSameWindowWidget<QSpinBox>(
				queuePolicy, TargetFramesName());
			const bool timedTarget = targetFrames &&
				targetFrames->property("vpvQueueTimedTarget").toBool();
			auto spinVal = [queuePolicy](const char* key) -> int
			{
				QSpinBox* sb = FindSameWindowWidget<QSpinBox>(
					queuePolicy, QStringLiteral("config.queue.") + QString::fromLatin1(key));
				return sb ? sb->value() : -1;
			};
			QString policyId;
			QString policySummary;
			if (!timedTarget &&
				spinVal("startup_preroll_frames") == 0 &&
				spinVal("active_picture_lookahead_frames") == 0 &&
				spinVal("reset_after_render_restart_seconds") == 5 &&
				spinVal("reset_queue_too_large_percent") == 75)
			{
				const int cap = spinVal("queue_size");
				const int lead = spinVal("lead_frames");
				const int target = spinVal("target_frames");
				if (cap == 2 && lead == 0 && target == 1)
				{
					policyId = QStringLiteral("low_latency");
					policySummary = QStringLiteral("Keeps at most two VP queue frames; targets one frame.");
				}
				else if (cap == 16 && lead == 3 && target == 2)
				{
					policyId = QStringLiteral("balanced");
					policySummary = QStringLiteral("Uses a moderate queue for ordinary playback.");
				}
				else if (cap == 32 && lead == 4 && target == 3)
				{
					policyId = QStringLiteral("reliable");
					policySummary = QStringLiteral("Uses a larger queue for the most resilient playback.");
				}
			}
			{
				const QSignalBlocker blocker(queuePolicy);
				queuePolicy->setCurrentIndex((std::max)(0, queuePolicy->findData(policyId)));
			}
			if (QLabel* summary = FindSameWindowWidget<QLabel>(
				queuePolicy, QStringLiteral("config.queue.policy_summary")))
			{
				if (policyId.isEmpty())
				{
					summary->setText(QStringLiteral("Custom queue values are shown in Advanced."));
					QToolButton* adv = FindSameWindowWidget<QToolButton>(
						queuePolicy, QStringLiteral("rendererSection.queueAdvanced"));
					if (adv && !adv->isChecked())
						adv->setChecked(true);
				}
				else
				{
					summary->setText(policySummary);
				}
			}
		}

		inline void WireBillQueuePolicySync(QWidget* from)
		{
			QComboBox* queuePolicy = FindSameWindowWidget<QComboBox>(
				from, QStringLiteral("config.queue.policy_preset"));
			if (!queuePolicy || queuePolicy->property("vpvPolicySyncWired").toBool())
				return;
			queuePolicy->setProperty("vpvPolicySyncWired", true);
			if (QListWidget* list = FindSameWindowWidget<QListWidget>(
				queuePolicy, QStringLiteral("config.queue.profiles")))
			{
				QObject::connect(list, &QListWidget::currentItemChanged, queuePolicy,
					[queuePolicy](QListWidgetItem*, QListWidgetItem*) { SyncBillQueuePolicy(queuePolicy); });
			}
			static const char* const kSpinKeys[] = {
				"queue_size", "lead_frames", "startup_preroll_frames", "target_frames",
				"active_picture_lookahead_frames", "reset_after_render_restart_seconds",
				"reset_queue_too_large_percent"
			};
			for (const char* k : kSpinKeys)
			{
				if (QSpinBox* sb = FindSameWindowWidget<QSpinBox>(
					queuePolicy, QStringLiteral("config.queue.") + QString::fromLatin1(k)))
				{
					QObject::connect(sb, qOverload<int>(&QSpinBox::valueChanged), queuePolicy,
						[queuePolicy](int) { SyncBillQueuePolicy(queuePolicy); });
				}
			}
		}

		// Baseline queue section: prefer exact "queue" (case-insensitive), else first profile section, else "queue".
		inline QString BaselineQueueSection(const ConfigPageHost::ConfigFormApi& api)
		{
			const QStringList sections = api.profileSections(QStringLiteral("queue"));
			for (const QString& s : sections)
				if (s.compare(QStringLiteral("queue"), Qt::CaseInsensitive) == 0) return s;
			return sections.isEmpty() ? QStringLiteral("queue") : sections.front();
		}
	}

	class QueueBillGrey final : public ConfigPageHost::IConfigPageProvider
	{
	public:
		const char* ProviderName() const override { return "VP-V queue grey-out"; }
		void OnBillField(const QString& sectionPrefix, const QString& key, QWidget* widget,
			ConfigPageHost::ConfigFormApi& api) override
		{
			using namespace QueueGreyDetail;
			(void)key;
			if (!widget || sectionPrefix != QStringLiteral("queue")) return;
			const bool original = ConfigOriginalPathwayOn(
				[&api](const QString& s, const QString& k) { return api.value(s, k); });
			const QString name = widget->objectName();

			if (name == VpvLookaheadName() || name == LowLatencyPathName() || name == TargetDelayName())
				OffInOriginal(widget, original);
			if (name == BillLookaheadName())
				GreyBills(widget, !original);

			if (name == TargetDelayName())
			{
				// GEM-032: the By frames / By time choice writes target_latency_ms, so it is off with it.
				OffInOriginal(FindQueueWidget(widget, QStringLiteral("config.queue.target_mode")), original);
				auto* spin = qobject_cast<QSpinBox*>(widget);
				if (!spin) return;
				spin->setProperty("vpvQueueOriginal", original);
				if (!spin->property("vpvQueueGreyWired").toBool())
				{
					spin->setProperty("vpvQueueGreyWired", true);
					QObject::connect(spin, qOverload<int>(&QSpinBox::valueChanged), spin, [spin](int value)
					{
						const bool timed = !spin->property("vpvQueueOriginal").toBool() && value > 0;
						if (QSpinBox* tf = FindSameWindowWidget<QSpinBox>(spin, TargetFramesName()))
						{
							tf->setProperty("vpvQueueTimedTarget", timed);
							GreyBills(tf, timed);
						}
						SyncBillQueuePolicy(spin);
					});
				}
			}
			else if (name == TargetFramesName())
			{
				const QString section = widget->property("profileSection").toString();
				const QString baseline = BaselineQueueSection(api);
				const bool defaultProfile = section.isEmpty() || section.compare(baseline, Qt::CaseInsensitive) == 0;
				QString raw = section.isEmpty() ? QString()
					: api.value(section, QStringLiteral("target_latency_ms")).trimmed();
				auto ownFrames = [&]()
				{
					return !section.isEmpty() &&
						(!api.value(section, QStringLiteral("target_frames")).trimmed().isEmpty() ||
						 !api.value(section, QStringLiteral("steady_reserve_frames")).trimmed().isEmpty());
				};
				if (Vpv::QueueDelayShowsOff(original, sectionPrefix, defaultProfile, raw, QStringLiteral("target_latency_ms"), ownFrames))
					raw = QStringLiteral("0");
				else if (raw.isEmpty() && !defaultProfile)
					raw = api.value(baseline, QStringLiteral("target_latency_ms")).trimmed();
				// CFB-LAT: nothing set the delay anywhere, so VP-V shows (and runs) the standard delay.
				if (raw.isEmpty())
					raw = Vpv::QueueFallback(original, QStringLiteral("target_latency_ms"),
						Vpv::QueueOnLowLatencyPath(original, section, api.value(section, QStringLiteral("low_latency_path")).trimmed()));
				const bool timed = !original && raw.toInt() > 0;
				widget->setProperty("vpvQueueTimedTarget", timed);
				GreyBills(widget, timed);
				WireBillQueuePolicySync(widget);
				SyncBillQueuePolicy(widget);
			}
		}
	};

	inline QueueBillGrey& QueueBillGreyInstance()
	{
		static QueueBillGrey instance;
		return instance;
	}
}
