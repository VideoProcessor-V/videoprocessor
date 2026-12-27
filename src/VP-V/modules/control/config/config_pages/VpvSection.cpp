// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// First, before any Qt header: the core headers use "slots" as a name, which Qt defines as a macro.
#include <VP-V/core/SlotRegistry.h>

#include "VpvSection.h"
#include "VpvConfigProviders.h"

#include "VpvOrganisation.h"
#define VPV_RENDERING_DEFAULTS_PURE
#include "VpvRenderingDefaults.h"
#include "VpvSetBy.h"
#include "VpvTierTable.generated.h"

#include <VP-V/core/DelayBudgetLadder.h>
#include <VP-V/modules/input/queue_timing/QueueDefaults.h>
#include "VpvQueueRows.h"
#include <VP-V/modules/colour/appearance/AppearanceStatus.h>
#include <VP-V/modules/output/calibration_lut/CalibrationLutHostPolicy.h>
#include "VpvRenderingProfileSections.h"
#include <VP-V/modules/control/config/VpvLiveFallbacksShm.h>

#include <QAbstractButton>
#include <QAbstractItemModel>
#include <QAbstractItemView>
#include <QApplication>
#include <QButtonGroup>
#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QFrame>
#include <QDoubleSpinBox>
#include <QEvent>
#include <QFileInfo>
#include <QFontMetrics>
#include <QFormLayout>
#include <QHash>
#include <QHBoxLayout>
#include <QLabel>
#include <QLocale>
#include <QLineEdit>
#include <QListWidget>
#include <QMargins>
#include <QMetaObject>
#include <QPointer>
#include <QProgressBar>
#include <QRegularExpression>
#include <QScrollArea>
#include <QSet>
#include <QPushButton>
#include <QRadioButton>
#include <QSignalBlocker>
#include <QSlider>
#include <QStyle>
#include <QTabBar>
#include <QTabWidget>
#include <QTextDocument>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <utility>
#include <map>
#include <memory>
#include <set>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace Vpv
{
	namespace
	{
		const QString kDefaultProfile = QStringLiteral("vprenderer");

		QString Q(const char* text) { return text ? QString::fromUtf8(text) : QString(); }

		// Lazily enables Qt::TextSelectableByMouse on first hover/click so ~250 help and
		// "Set by" QLabels do not eagerly allocate QWidgetTextControl / QTextDocument during rebuild.
		class LazySelectableLabelFilter final : public QObject
		{
		public:
			explicit LazySelectableLabelFilter(QObject* parent) : QObject(parent) {}

		protected:
			bool eventFilter(QObject* obj, QEvent* ev) override
			{
				if (!ev) return false;
				const QEvent::Type t = ev->type();
				if (t == QEvent::Enter || t == QEvent::MouseButtonPress)
				{
					if (auto* label = qobject_cast<QLabel*>(obj))
					{
						label->removeEventFilter(this);
						if ((label->textInteractionFlags() & Qt::TextSelectableByMouse) == 0)
							label->setTextInteractionFlags(label->textInteractionFlags() | Qt::TextSelectableByMouse);
					}
				}
				return false;
			}
		};

		LazySelectableLabelFilter* LazySelectableFilter()
		{
			static QPointer<LazySelectableLabelFilter> filter;
			if (!filter && qApp)
				filter = new LazySelectableLabelFilter(qApp);
			return filter.data();
		}

		QLabel* Help(const QString& text)
		{
			auto* label = new QLabel(text);
			label->setWordWrap(true);
			if (auto* filter = LazySelectableFilter())
				label->installEventFilter(filter);
			return label;
		}

		QLabel* Bold(const QString& objectName)
		{
			auto* label = new QLabel;
			label->setObjectName(objectName);
			label->setWordWrap(true);
			QFont font = label->font();
			font.setBold(true);
			label->setFont(font);
			return label;
		}

		// Single-pass index of QWidget descendants by objectName, config.<section>...<key>,
		// <prefix><key>[.<part>], and vpv.<unit>.<key>. Replaces hundreds of full-tree
		// findChildren<QWidget*>(QRegularExpression) scans while preserving exact match
		// semantics and tree traversal order.
		class WidgetNameIndex
		{
		public:
			WidgetNameIndex() = default;
			explicit WidgetNameIndex(QWidget* root) { Rebuild(root); }

			bool Empty() const { return m_byName.isEmpty(); }

			void Clear()
			{
				m_byName.clear();
				m_byPrefixKey.clear();
				m_bySectionLast.clear();
				m_byVpvKey.clear();
				m_ledAdvancedToggles.clear();
			}

			void Rebuild(QWidget* root)
			{
				Clear();
				AddSubtree(root);
			}

			void AddSubtree(QWidget* subtree)
			{
				if (!subtree) return;
				AddWidget(subtree);
				for (QWidget* w : subtree->findChildren<QWidget*>())
					AddWidget(w);
			}

			void AddWidget(QWidget* w)
			{
				if (!w) return;
				const QString name = w->objectName();
				if (name.isEmpty()) return;
				m_byName[name].append(w);
				if (name.startsWith(QStringLiteral("config.")))
				{
					const int lastDot = name.lastIndexOf(QLatin1Char('.'));
					if (lastDot >= 7 && lastDot + 1 < name.size() && !name.contains(QStringLiteral("..")))
					{
						// 0-part match: <prefix><key>
						const QString prefix1 = name.left(lastDot + 1);
						const QString key1 = name.mid(lastDot + 1);
						m_byPrefixKey[MakePairKey(prefix1, key1)].append(w);

						// 1-part match: <prefix><key>.<part>
						const int prevDot = name.lastIndexOf(QLatin1Char('.'), lastDot - 1);
						if (prevDot >= 6)
						{
							const QString prefix2 = name.left(prevDot + 1);
							const QString key2 = name.mid(prevDot + 1, lastDot - prevDot - 1);
							if (!key2.isEmpty())
								m_byPrefixKey[MakePairKey(prefix2, key2)].append(w);
						}

						// Section + last segment match: ^config\.<section>(\.[^.]+)*\.<key>$
						const int firstDot = name.indexOf(QLatin1Char('.'), 7);
						if (firstDot > 7)
						{
							const QString topSection = name.mid(7, firstDot - 7);
							m_bySectionLast[MakePairKey(topSection, key1)].append(w);
							if (topSection == QStringLiteral("led_drive") &&
								key1 == QStringLiteral("advanced_toggle") &&
								prevDot == firstDot)
								m_ledAdvancedToggles.append(w);
						}
					}
				}
				else if (name.startsWith(QStringLiteral("vpv.")))
				{
					const int dot2 = name.indexOf(QLatin1Char('.'), 4);
					if (dot2 > 4 && dot2 + 1 < name.size() && name.indexOf(QLatin1Char('.'), dot2 + 1) < 0)
					{
						bool allLower = true;
						for (int i = 4; i < dot2; ++i)
						{
							const auto ch = name.at(i).unicode();
							if (ch < 'a' || ch > 'z') { allLower = false; break; }
						}
						if (allLower)
							m_byVpvKey[name.mid(dot2 + 1)].append(w);
					}
				}
			}

			// Exact name match under `root` (matches root->findChildren<QWidget*>(name)).
			QList<QWidget*> ByName(QWidget* root, const QString& name) const
			{
				QList<QWidget*> out;
				if (!root || name.isEmpty()) return out;
				const auto it = m_byName.constFind(name);
				if (it == m_byName.constEnd()) return out;
				for (const QPointer<QWidget>& wp : it.value())
					if (QWidget* w = wp.data(); w && w != root && root->isAncestorOf(w))
						out << w;
				return out;
			}

			template <typename T>
			T* FindFirst(QWidget* root, const QString& name) const
			{
				if (!root || name.isEmpty()) return nullptr;
				const auto it = m_byName.constFind(name);
				if (it == m_byName.constEnd()) return nullptr;
				for (const QPointer<QWidget>& wp : it.value())
					if (QWidget* w = wp.data(); w && w != root && root->isAncestorOf(w))
						if (auto* typed = qobject_cast<T*>(w))
							return typed;
				return nullptr;
			}

			// Exact match for ^config\.<section>(\.[^.]+)*\.<key>$ under `root`.
			QList<QWidget*> UpstreamControls(QWidget* root, const QString& section, const QString& key) const
			{
				QList<QWidget*> out;
				if (!root || section.isEmpty() || key.isEmpty()) return out;
				const int dot = section.indexOf(QLatin1Char('.'));
				const QString topSection = dot < 0 ? section : section.left(dot);
				const auto it = m_bySectionLast.constFind(MakePairKey(topSection, key));
				if (it == m_bySectionLast.constEnd()) return out;
				const QString wantPrefix = QStringLiteral("config.") + section + QLatin1Char('.');
				const QString wantSuffix = QLatin1Char('.') + key;
				const int minLen = wantPrefix.size() + key.size();
				for (const QPointer<QWidget>& wp : it.value())
				{
					QWidget* w = wp.data();
					if (!w || w == root || !root->isAncestorOf(w)) continue;
					const QString name = w->objectName();
					if (name.size() >= minLen && name.startsWith(wantPrefix) && name.endsWith(wantSuffix))
						out << w;
				}
				return out;
			}

			// Exact match for ^<prefix><key>(\.[^.]+)?$ under `root` (prefix ends with '.').
			QList<QWidget*> PrefixedWidgets(QWidget* root, const QString& prefix, const QString& key) const
			{
				QList<QWidget*> out;
				if (!root || prefix.isEmpty() || key.isEmpty()) return out;
				const auto it = m_byPrefixKey.constFind(MakePairKey(prefix, key));
				if (it == m_byPrefixKey.constEnd()) return out;
				for (const QPointer<QWidget>& wp : it.value())
					if (QWidget* w = wp.data(); w && w != root && root->isAncestorOf(w))
						out << w;
				return out;
			}

			// Exact match for ^vpv\.[a-z]+\.<key>$ under `root`.
			QList<QWidget*> VpvControls(QWidget* root, const QString& key) const
			{
				QList<QWidget*> out;
				if (!root || key.isEmpty()) return out;
				const auto it = m_byVpvKey.constFind(key);
				if (it == m_byVpvKey.constEnd()) return out;
				for (const QPointer<QWidget>& wp : it.value())
					if (QWidget* w = wp.data(); w && w != root && root->isAncestorOf(w))
						out << w;
				return out;
			}

			// Exact match for ^config\.led_drive\.[^.]+\.advanced_toggle$ under `root`.
			QToolButton* FirstLedAdvancedToggle(QWidget* root) const
			{
				if (!root) return nullptr;
				for (const QPointer<QWidget>& wp : m_ledAdvancedToggles)
					if (QWidget* w = wp.data(); w && w != root && root->isAncestorOf(w))
						if (auto* btn = qobject_cast<QToolButton*>(w))
							return btn;
				return nullptr;
			}

		private:
			static QString MakePairKey(const QString& a, const QString& b)
			{
				QString k;
				k.reserve(a.size() + 1 + b.size());
				k.append(a);
				k.append(QChar(0));
				k.append(b);
				return k;
			}

			QHash<QString, QList<QPointer<QWidget>>> m_byName;
			QHash<QString, QList<QPointer<QWidget>>> m_byPrefixKey;
			QHash<QString, QList<QPointer<QWidget>>> m_bySectionLast;
			QHash<QString, QList<QPointer<QWidget>>> m_byVpvKey;
			QList<QPointer<QWidget>> m_ledAdvancedToggles;
		};

		// Single event-filter hub tracking row visibility for all "Set by" notes on a VP-V page
		// (replaces ~60 per-row QObject followers).
		class RowFollowerManager : public QObject
		{
		public:
			explicit RowFollowerManager(QObject* parent) : QObject(parent) {}
			void Track(QWidget* field, QLabel* label)
			{
				if (!field || !label) return;
				const bool alreadyInstalled = m_labels.contains(field);
				m_labels.insert(field, label);
				if (!alreadyInstalled)
				{
					field->installEventFilter(this);
					QObject::connect(field, &QObject::destroyed, this, [this](QObject* obj)
					{
						m_labels.remove(obj);
					});
				}
			}
		protected:
			bool eventFilter(QObject* obj, QEvent* e) override
			{
				switch (e->type())
				{
				case QEvent::Show:
				case QEvent::Hide:
				case QEvent::ShowToParent:
				case QEvent::HideToParent:
					if (const QPointer<QLabel> label = m_labels.value(obj))
						if (auto* field = static_cast<QWidget*>(obj))
							label->setVisible(!field->isHidden() && !label->text().isEmpty());
					break;
				default:
					break;
				}
				return false;
			}
		private:
			QHash<QObject*, QPointer<QLabel>> m_labels;
		};

		bool IsHighContrastEnabled()
		{
#ifdef _WIN32
			HIGHCONTRASTW settings{};
			settings.cbSize = sizeof(settings);
			return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(settings),
				&settings, 0) != FALSE && (settings.dwFlags & HCF_HIGHCONTRASTON) != 0;
#else
			return false;
#endif
		}

		std::atomic<std::uint64_t> g_deferredHiddenPopupEvents{ 0 };

		bool IsVpvUpstreamCombo(const QComboBox* combo)
		{
			if (!combo) return false;
			const QString name = combo->objectName();
			if (name.startsWith(QStringLiteral("vpv.")) ||
				name.startsWith(QStringLiteral("calibration.")) ||
				name.startsWith(QStringLiteral("config.calibration.")))
				return true;
			static const QString kPrefix = QStringLiteral("config.vprenderer.");
			if (name.startsWith(kPrefix))
			{
				const QString tail = name.mid(kPrefix.size());
				if (IsVpvOnlyKey(tail) || IsVpvChoiceKey(tail))
					return true;
				const int lastDot = tail.lastIndexOf(QLatin1Char('.'));
				if (lastDot >= 0 && lastDot + 1 < tail.size())
				{
					const QString key = tail.mid(lastDot + 1);
					return IsVpvOnlyKey(key) || IsVpvChoiceKey(key);
				}
			}
			return false;
		}

		// Coalesces/defers scrollbar MetaCall storms on hidden VP-V QComboBox popup views
		// (including views lazily created later), and synchronously re-syncs layout/scrollbars on Show.
		// Strictly O(1) inside eventFilter; never intercepts Timer, Style/Font/Palette, Resize, or LayoutRequest.
		// Parented to vpv.section so lifetime and eventFilter cleanup are strictly bound to root.
		class HiddenComboPopupCoalescer final : public QObject
		{
		public:
			explicit HiddenComboPopupCoalescer(QObject* parent) : QObject(parent) {}

			void WatchCombo(QComboBox* combo)
			{
				if (!combo || m_attachedCombos.contains(combo)) return;
				if (auto* view = combo->findChild<QAbstractItemView*>())
				{
					AttachPopupOnce(combo, view);
					return;
				}
				InstallOnce(combo);
			}

			void WatchVpvCombosUnder(QWidget* subtree, bool allCombos)
			{
				if (!subtree) return;
				for (QComboBox* combo : subtree->findChildren<QComboBox*>())
				{
					if (allCombos || IsVpvUpstreamCombo(combo))
						WatchCombo(combo);
				}
			}

			void UnwatchSubtree(QWidget* subtree)
			{
				if (!subtree) return;
				auto unwatchObject = [this](QObject* obj)
				{
					if (!obj) return;
					if (m_watched.remove(obj))
						obj->removeEventFilter(this);
					m_attachedCombos.remove(obj);
					m_needsSync.remove(obj);
					m_syncing.remove(obj);
				};
				auto stripView = [&unwatchObject](QAbstractItemView* view)
				{
					if (!view) return;
					unwatchObject(view);
					QCoreApplication::removePostedEvents(view, QEvent::MetaCall);
				};
				if (auto* combo = qobject_cast<QComboBox*>(subtree))
					unwatchObject(combo);
				for (QComboBox* combo : subtree->findChildren<QComboBox*>())
					unwatchObject(combo);
				if (auto* view = qobject_cast<QAbstractItemView*>(subtree))
					stripView(view);
				for (QAbstractItemView* view : subtree->findChildren<QAbstractItemView*>())
					stripView(view);
			}

		protected:
			bool eventFilter(QObject* obj, QEvent* ev) override
			{
				if (!obj || !ev) return false;

				const QEvent::Type type = ev->type();

				if (type == QEvent::ChildAdded)
				{
					if (auto* combo = qobject_cast<QComboBox*>(obj))
					{
						auto* childEv = static_cast<QChildEvent*>(ev);
						QAbstractItemView* view = qobject_cast<QAbstractItemView*>(childEv->child());
						if (!view)
							view = combo->findChild<QAbstractItemView*>();
						if (view)
							AttachPopupOnce(combo, view);
					}
					return false;
				}

				if (type == QEvent::Show)
				{
					if (auto* view = qobject_cast<QAbstractItemView*>(obj))
					{
						if (!m_syncing.contains(view))
							SyncPopupForShow(view);
					}
					return false;
				}

				if (type == QEvent::MetaCall)
				{
					if (auto* view = qobject_cast<QAbstractItemView*>(obj))
					{
						if (!m_syncing.contains(view) && !view->isVisible())
						{
							m_needsSync.insert(view);
							g_deferredHiddenPopupEvents.fetch_add(1, std::memory_order_relaxed);
							return true;
						}
					}
				}

				return false;
			}

		private:
			void SyncPopupForShow(QAbstractItemView* view)
			{
				if (!view || !m_needsSync.remove(view))
					return;
				QPointer<HiddenComboPopupCoalescer> self(this);
				QPointer<QAbstractItemView> safeView(view);
				m_syncing.insert(view);
				safeView->doItemsLayout();
				if (safeView)
				{
					const bool geoOk = QMetaObject::invokeMethod(safeView, "updateGeometries", Qt::DirectConnection);
					const bool barsOk = safeView
						? QMetaObject::invokeMethod(safeView, "_q_showOrHideScrollBars", Qt::DirectConnection)
						: false;
					if (safeView && (!geoOk || !barsOk))
					{
						safeView->updateGeometry();
						QCoreApplication::postEvent(safeView, new QEvent(QEvent::LayoutRequest));
						qWarning("Vpv::HiddenComboPopupCoalescer: failed to sync popup layout/scrollbars");
					}
				}
				if (self)
					self->m_syncing.remove(view);
			}

			void AttachPopupOnce(QComboBox* combo, QAbstractItemView* view)
			{
				if (!combo || !view) return;
				if (!m_attachedCombos.contains(combo))
				{
					m_attachedCombos.insert(combo);
					if (m_watched.remove(combo))
						combo->removeEventFilter(this);
					else
						QObject::connect(combo, &QObject::destroyed, this, [this](QObject* dead) { m_attachedCombos.remove(dead); });
				}
				if (m_watched.contains(view)) return;
				InstallOnce(view);
				if (!view->isVisible())
				{
					m_needsSync.insert(view);
					QCoreApplication::removePostedEvents(view, QEvent::MetaCall);
				}
			}

			void InstallOnce(QObject* target)
			{
				if (!target || m_watched.contains(target)) return;
				m_watched.insert(target);
				target->installEventFilter(this);
				QObject::connect(target, &QObject::destroyed, this, [this](QObject* dead)
				{
					m_watched.remove(dead);
					m_attachedCombos.remove(dead);
					m_needsSync.remove(dead);
					m_syncing.remove(dead);
				});
			}

			QSet<QObject*> m_watched;
			QSet<QObject*> m_attachedCombos;
			QSet<QObject*> m_needsSync;
			QSet<QObject*> m_syncing;
		};

		// Clears redundant per-widget stylesheets on permanently-hidden vpvRow .reset_override
		// buttons (choiceRow parented to its QComboBox and hidden by ConfigEditorWindow).
		// Visible .reset_override buttons and Bill-owned choiceRows are never touched.
		void ClearHiddenVpvResetStylesheets(QWidget* subtree)
		{
			if (!subtree) return;
			static const QString kSuffix = QStringLiteral(".reset_override");
			for (QPushButton* reset : subtree->findChildren<QPushButton*>())
			{
				if (!reset->objectName().endsWith(kSuffix)) continue;
				const QWidget* holder = reset->parentWidget();
				if (!holder || !holder->isHidden()) continue;
				if (qobject_cast<const QComboBox*>(holder->parentWidget()) == nullptr) continue;
				if (!reset->styleSheet().isEmpty())
					reset->setStyleSheet(QString());
			}
		}

		bool IsAttachedAndVisible(const QWidget* w)
		{
			return w && w->isVisible() && w->window() && w->window() != w;
		}

		// Starts/stops a refresh QTimer strictly with watched widget visibility and top-level
		// attachment so hidden pages never tick and transient detach/re-attach resumes cleanly.
		class VisibilityTimerBinder final : public QObject
		{
		public:
			VisibilityTimerBinder(QWidget* watched, QTimer* timer)
				: QObject(timer), m_watched(watched), m_timer(timer)
			{
				if (m_watched && m_timer)
				{
					m_watched->installEventFilter(this);
					SyncState();
				}
			}

		protected:
			bool eventFilter(QObject* obj, QEvent* ev) override
			{
				if (!ev || obj != m_watched.data() || !m_timer)
					return false;
				switch (ev->type())
				{
				case QEvent::Show:
				case QEvent::ParentChange:
				case QEvent::WindowActivate:
					SyncState();
					break;
				case QEvent::Hide:
				case QEvent::ParentAboutToChange:
					if (m_timer->isActive())
						m_timer->stop();
					break;
				default:
					break;
				}
				return false;
			}

		private:
			void SyncState()
			{
				if (!m_timer) return;
				if (IsAttachedAndVisible(m_watched))
				{
					if (!m_timer->isActive())
						m_timer->start();
				}
				else if (m_timer->isActive())
				{
					m_timer->stop();
				}
			}

			QPointer<QWidget> m_watched;
			QPointer<QTimer> m_timer;
		};

		void BindVisibilityTimer(QWidget* watched, QTimer* timer)
		{
			if (!watched || !timer) return;
			new VisibilityTimerBinder(watched, timer);
		}

		// The upstream controls of a key: "config.<section>[.<group>...].<key>" (the Config naming;
		// a control's helpers such as ".reset" end differently and are not matched).
		QList<QWidget*> UpstreamControls(QWidget* root, const QString& section, const QString& key,
			const WidgetNameIndex* index = nullptr)
		{
			if (!root) return {};
			if (index && !index->Empty()) return index->UpstreamControls(root, section, key);
			const QRegularExpression name(QStringLiteral("^config\\.%1(\\.[^.]+)*\\.%2$")
				.arg(QRegularExpression::escape(section), QRegularExpression::escape(key)));
			return root->findChildren<QWidget*>(name);
		}

		// The Config page a widget is on (createPage's viewport is named "<title> settings"); a
		// control moved onto the VP-V page (organisation pass) says which unit tab, sub-tab(s), and card.
		QString PageOf(const QWidget* w)
		{
			QString card;
			QStringList tabs;
			for (const QWidget* p = w ? w->parentWidget() : nullptr; p; p = p->parentWidget())
			{
				if (card.isEmpty() && !p->property("vpvCardTitle").toString().isEmpty())
					card = p->property("vpvCardTitle").toString();
				const QString t = p->property("vpvTabTitle").toString();
				if (!t.isEmpty() && !tabs.contains(t))
					tabs.prepend(t);
				if (p->objectName() == ObjectName(QStringLiteral("section")))
				{
					QStringList parts;
					parts << QStringLiteral("VP-V");
					parts << tabs;
					if (!card.isEmpty()) parts << card;
					return parts.join(QStringLiteral(" > "));
				}
				if (p->objectName() == QStringLiteral("pageViewport") && qobject_cast<const QScrollArea*>(p))
				{
					QString page = p->accessibleName();
					if (page.endsWith(QStringLiteral(" settings"))) page.chop(9);
					return page;
				}
			}
			return QString();
		}

		QString RetirementCaption(const Retirement& r)
		{
			return std::string(r.group) == "D" ? QStringLiteral("proposed: hide as diagnostic") : QStringLiteral("proposed retirement");
		}

		QString RetirementTip(const Table& table, const Retirement& r)
		{
			const QString caption = RetirementCaption(r);
			return QStringLiteral("%1 (group %2, %3): %4 Nothing changes until you approve it and a later clean-up run is done; "
				"see the VP-V page's Developer > Proposed retirement tab.")
				.arg(caption.left(1).toUpper() + caption.mid(1), Q(r.group), Q(table.RetirementGroupTitle(r.group)), Q(r.reason));
		}

		// A unit tab's page: a themed card (VpTheme styles QFrame[card="true"]), so the tab's text is
		// on Config's dark surface instead of the platform style's white tab pane.
		QWidget* NewTabPage(const QString& tabTitle)
		{
			auto* frame = new QFrame;
			frame->setProperty("card", true);
			frame->setProperty("vpvTabTitle", tabTitle);
			return frame;
		}

		// ---- Organisation pass (VpvOrganisation.h): cards, and moving upstream rows/sections ----

		// One labelled card inside a unit tab. A collapsible card (the "Advanced" ones) opens from its
		// header, styled like the Rendering page's collapsible sections.
		struct CardBox
		{
			QFrame* frame = nullptr;
			QWidget* body = nullptr;
			QVBoxLayout* layout = nullptr;
			QFormLayout* form = nullptr;   // the current form for toggles and rows (a section or note ends it)
			QToolButton* toggle = nullptr;

			QFormLayout* Form()
			{
				if (!form)
				{
					auto* host = new QWidget;
					form = new QFormLayout(host);
					form->setContentsMargins(0, 0, 0, 0);
					form->setHorizontalSpacing(18);
					form->setVerticalSpacing(8);
					layout->addWidget(host);
				}
				return form;
			}
			void Add(QWidget* w) { form = nullptr; layout->addWidget(w); }
			bool hasHelp = false;
			bool Empty() const { return layout->count() <= (hasHelp ? 1 : 0); }   // only the help line (or nothing)
		};

		CardBox MakeCard(const QString& objectName, const QString& title, const QString& help, bool collapsible)
		{
			CardBox c;
			c.frame = new QFrame;
			c.frame->setObjectName(objectName);
			c.frame->setProperty("vpvCard", true);
			auto* outer = new QVBoxLayout(c.frame);
			outer->setContentsMargins(10, 8, 10, 10);
			outer->setSpacing(6);
			if (collapsible)
			{
				c.toggle = new QToolButton;
				c.toggle->setObjectName(objectName + QStringLiteral(".toggle"));
				c.toggle->setText(title);
				c.toggle->setProperty("profileSection", true);
				c.toggle->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
				c.toggle->setArrowType(Qt::RightArrow);
				c.toggle->setCheckable(true);
				c.toggle->setChecked(false);
				c.toggle->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
				c.toggle->setAccessibleDescription(QStringLiteral("Expand or collapse %1.").arg(title));
				c.toggle->setToolTip(help);
				outer->addWidget(c.toggle);
			}
			else
			{
				auto* heading = new QLabel(title);
				heading->setObjectName(objectName + QStringLiteral(".title"));
				heading->setProperty("vpvCardHeading", true);
				heading->setToolTip(help);
				outer->addWidget(heading);
			}
			c.body = new QWidget(c.frame);
			c.body->setObjectName(objectName + QStringLiteral(".body"));
			c.body->setProperty("vpvCardTitle", title);
			c.layout = new QVBoxLayout(c.body);
			c.layout->setContentsMargins(collapsible ? 8 : 0, 0, 0, 0);
			c.layout->setSpacing(6);
			if (!help.isEmpty())
			{
				auto* line = Help(help);
				line->setProperty("help", true);
				c.layout->addWidget(line);
				c.hasHelp = true;
			}
			outer->addWidget(c.body);
			if (c.toggle)
			{
				c.body->setVisible(false);
				QToolButton* toggle = c.toggle;
				QWidget* body = c.body;
				QObject::connect(toggle, &QToolButton::toggled, toggle, [toggle, body](bool open)
				{
					body->setVisible(open);
					toggle->setArrowType(open ? Qt::DownArrow : Qt::RightArrow);
				});
			}
			return c;
		}

		// A Rendering-page section ("rendererSection.<id>": its toggle; the section is its parent).
		QWidget* UpstreamSection(QWidget* root, const QString& id, const WidgetNameIndex* index = nullptr)
		{
			if (!root) return nullptr;
			const QString name = QStringLiteral("rendererSection.") + id;
			auto* toggle = (index && !index->Empty())
				? index->FindFirst<QToolButton>(root, name)
				: root->findChild<QToolButton*>(name);
			return toggle ? toggle->parentWidget() : nullptr;
		}

		QList<QWidget*> RowFieldsFromWidgets(QWidget* root, const QList<QWidget*>& matches, bool sortByRow)
		{
			QList<QWidget*> fields;
			if (!root) return fields;
			for (QWidget* w : matches)
				for (QWidget* f = w; f && f->parentWidget() && f != root; f = f->parentWidget())
					if (auto* form = qobject_cast<QFormLayout*>(f->parentWidget()->layout()))
					{
						int row = -1;
						QFormLayout::ItemRole role = QFormLayout::LabelRole;
						form->getWidgetPosition(f, &row, &role);
						if (row < 0) continue;
						if (role != QFormLayout::LabelRole && !fields.contains(f)) fields << f;
						break;
					}
			if (sortByRow)
				std::stable_sort(fields.begin(), fields.end(), [](QWidget* a, QWidget* b)
				{
					auto* fa = qobject_cast<QFormLayout*>(a->parentWidget()->layout());
					auto* fb = qobject_cast<QFormLayout*>(b->parentWidget()->layout());
					if (fa != fb) return false;
					int ra = -1, rb = -1;
					QFormLayout::ItemRole role;
					fa->getWidgetPosition(a, &ra, &role);
					fb->getWidgetPosition(b, &rb, &role);
					return ra < rb;
				});
			return fields;
		}

		// The form rows of a renderer key: every control named config.vprenderer.<key>[.<part>] is
		// walked up to the widget that is a field of a QFormLayout. Sorted in form order.
		QList<QWidget*> RowFields(QWidget* root, const QString& key, const WidgetNameIndex* index = nullptr)
		{
			if (!root) return {};
			QList<QWidget*> matches;
			if (index && !index->Empty())
				matches = index->PrefixedWidgets(root, QStringLiteral("config.vprenderer."), key);
			else
			{
				const QRegularExpression name(QStringLiteral("^config\\.vprenderer\\.%1(\\.[^.]+)?$").arg(QRegularExpression::escape(key)));
				matches = root->findChildren<QWidget*>(name);
			}
			return RowFieldsFromWidgets(root, matches, true);
		}

		// Moves one form row (label and field) to another form, keeping its visibility; the controls,
		// names and behaviour are unchanged (as Config's own moveRow, ConfigEditorWindow.cpp).
		// Stacked (VP-V cards): the label gets its own row above the field, so a long label never sits
		// beside a wide field (the page must not scroll sideways); the label is remembered on the field.
		bool MoveRow(QWidget* field, QFormLayout* to, bool stacked = true)
		{
			if (!field || !to || !field->parentWidget()) return false;
			auto* from = qobject_cast<QFormLayout*>(field->parentWidget()->layout());
			if (!from || from == to) return false;
			int row = -1;
			QFormLayout::ItemRole role;
			from->getWidgetPosition(field, &row, &role);
			if (row < 0) return false;
			const bool visible = from->isRowVisible(row);
			const QFormLayout::TakeRowResult taken = from->takeRow(row);
			QWidget* label = taken.labelItem ? taken.labelItem->widget() : nullptr;
			delete taken.labelItem;
			delete taken.fieldItem;
			if (label && stacked)
			{
				to->addRow(label);
				to->setRowVisible(label, visible);
				field->setProperty("vpvRowLabel", QVariant::fromValue(static_cast<QObject*>(label)));
				QObject::connect(label, &QObject::destroyed, field, [field](QObject* dead)
				{
					if (field->property("vpvRowLabel").value<QObject*>() == dead)
						field->setProperty("vpvRowLabel", QVariant());
				});
				to->addRow(field);
			}
			else if (label)
			{
				field->setProperty("vpvRowLabel", QVariant());
				to->addRow(label, field);
			}
			else
			{
				field->setProperty("vpvRowLabel", QVariant());
				to->addRow(field);
			}
			to->setRowVisible(field, visible);
			return true;
		}

		// Moves a whole upstream section into a card. A card that is the section's only home (not an
		// Advanced card) shows it open without its own collapse button.
		bool MoveSection(QWidget* root, const QString& id, CardBox& card, bool flatten, const WidgetNameIndex* index = nullptr)
		{
			QWidget* section = UpstreamSection(root, id, index);
			if (!section) return false;
			if (QLayout* old = section->parentWidget() ? section->parentWidget()->layout() : nullptr) old->removeWidget(section);
			card.Add(section);
			if (flatten)
				if (auto* toggle = section->findChild<QToolButton*>(QStringLiteral("rendererSection.") + id, Qt::FindDirectChildrenOnly))
				{
					toggle->setChecked(true);
					toggle->setVisible(false);
				}
			return true;
		}

		struct LockState;

		// One setting's "Set by" line (usability package 2026-10-25): a small label in the setting's own form,
		// under its row, saying where the value comes from (VpvSetBy.h). Filled by a refresher.
		struct FieldNote
		{
			QString key;
			QPointer<QWidget> field;
			QPointer<QLabel> label;
			std::weak_ptr<LockState> lock;
		};

		std::atomic<int> g_liveShellStateCount{ 0 };
		std::atomic<int> g_liveBodyStateCount{ 0 };

		// Shared state of one VP-V page (heavy unit tabs + refreshers).
		struct State : std::enable_shared_from_this<State>
		{
			State() { g_liveBodyStateCount.fetch_add(1, std::memory_order_relaxed); }
			~State() { g_liveBodyStateCount.fetch_sub(1, std::memory_order_relaxed); }
			State(const State&) = delete;
			State& operator=(const State&) = delete;

			Host host;
			QString defaultProfile = kDefaultProfile;   // the first renderer profile (file order picks the default)
			QString profile = kDefaultProfile;
			std::vector<std::function<void(const std::shared_ptr<State>&)>> refreshers;
			bool refreshing = false;
			QWidget* root = nullptr;
			QPointer<QTabWidget> tabs;                   // vpv.units (owns reusable unit/system/developer tabs)
			QPointer<QPushButton> liveToggle;            // current shell's "Use in VP" button
			QPointer<QListWidget> upstreamList;          // the Rendering page's profile list (the picker follows it)
			std::vector<QPointer<QWidget>> own;          // VP-V's own controls: disabled in the Original pathway
			std::vector<QPointer<QWidget>> vpvOnlyTabs;  // VP-V-only tab pages: disabled in Original (Both pathways tab stays unlocked)
			QStringList missing;                         // organisation items the editor does not have (tests)
			QStringList hidden;                          // upstream rows hidden while the VP-V pathway is on (Hide items)
			bool vpvOn = true;                           // the pathway
			bool reloading = false;                      // a profile (re)load: Custom boxes recompute both ways
			bool rebuildPending = false;                 // coalesce bursts of list model signals into one rebuild
			std::uint64_t activeShellGeneration = 0;     // monotonic shell generation; fences parked dying shells
			bool liveToggleRefresherRegistered = false;  // ensures syncLiveToggle refresher is registered at most once
			QPointer<RowFollowerManager> rowFollower;    // single event filter for all "Set by" field notes
			QPointer<HiddenComboPopupCoalescer> popupCoalescer;   // single event filter for hidden VP-V combo popups
			QPointer<QWidget> detachedHolder;            // single off-tree holder for detached staged duplicates
			bool billF106CombosCached = false;           // cached once at construction; safe across host teardown
			QPointer<QComboBox> billF106ChromaCombo;     // Bill's chroma_upscaler combo (QPointer auto-nulls on teardown)
			QPointer<QComboBox> billF106DitherCombo;     // Bill's dithering combo (QPointer auto-nulls on teardown)
			WidgetNameIndex upstreamIndex;               // populated during CreateSection, cleared before return
			WidgetNameIndex rootIndex;                   // populated during CreateSection finish, cleared before return
			std::vector<FieldNote> fieldNotes;           // the per-setting "Set by" lines

			// The profile's value, else the default profile's (renderer profiles inherit).
			std::string Get(const std::string& key) const
			{
				const QString k = QString::fromStdString(key);
				QString v = host.value ? host.value(profile, k) : QString();
				if (v.trimmed().isEmpty() && profile.compare(defaultProfile, Qt::CaseInsensitive) != 0 && host.value)
					v = host.value(defaultProfile, k);
				return v.trimmed().toStdString();
			}
			std::string Own(const std::string& key) const
			{
				return host.value ? host.value(profile, QString::fromStdString(key)).trimmed().toStdString() : std::string();
			}
			Vpv::Getter MakeGetter() const { return [this](const std::string& key) { return Get(key); }; }
			// The upstream Rendering rows (some now on this page) show the document's values again after
			// VP-V wrote keys: Config reloads a profile's fields when its list's current item changes.
			void ReloadUpstream()
			{
				if (!upstreamList) return;
				if (QListWidgetItem* item = upstreamList->currentItem())
					emit upstreamList->currentItemChanged(item, item);
			}
			void Write(const std::vector<std::pair<std::string, std::string>>& writes)
			{
				if (!host.setValue) return;
				for (const auto& w : writes)
					host.setValue(profile, QString::fromStdString(w.first), QString::fromStdString(w.second));
				if (!writes.empty()) ReloadUpstream();
			}
			void RefreshAll()
			{
				if (refreshing) return;
				refreshing = true;
				const auto self = shared_from_this();
				for (const auto& r : refreshers) r(self);
				refreshing = false;
			}
		};

		// Per-vpv.section shell owner: every PopulateSection and RebindSectionShell constructs a fresh
		// ShellState owned by that shell's header controls (never a QObject proxy), sharing the reusable
		// State body across RebindSectionShell while fencing parked dying shells via generation check.
		struct ShellState
		{
			ShellState(std::shared_ptr<State> stateBody, std::uint64_t shellGen)
				: body(std::move(stateBody)), generation(shellGen)
			{
				g_liveShellStateCount.fetch_add(1, std::memory_order_relaxed);
			}
			~ShellState()
			{
				g_liveShellStateCount.fetch_sub(1, std::memory_order_relaxed);
			}
			ShellState(const ShellState&) = delete;
			ShellState& operator=(const ShellState&) = delete;

			bool IsCurrent() const { return body && body->activeShellGeneration == generation; }

			std::shared_ptr<State> body;
			std::uint64_t generation = 0;
		};

		QString SlotLine(const Table& table, const char* id)
		{
			const SlotInfo* s = table.Slot(id);
			if (!s) return Q(id);
			const QString status = Q(s->status);
			QString line = QStringLiteral("<b>%1</b> (%2)").arg(Q(s->name).toHtmlEscaped(),
				status == QStringLiteral("placeholder") ? QStringLiteral("not yet implemented") : status);
			if (s->fallback)
				line += QStringLiteral(" &mdash; if it falls back: <i>%1</i>").arg(Q(s->fallback).toHtmlEscaped());
			return line;
		}

		QString DelaySummary(const Host& host, const Table& table, bool vpvOn)
		{
			// CF-U1: no live renderer channel carries measured rates or the refresh to the Config (the status lines
			// mirror the fallback heading only), so none are passed: the plan uses the labelled reference rates.
			bool referenceRates = false;
			const std::vector<double> rates = DelayBudget::LadderRates(std::vector<double>(), referenceRates);
			const double recommended = DelayBudget::BudgetForFrames(table.recommendedFrames, rates);
			QString text = QStringLiteral(
				"<b>Total delay.</b> One value, the same at every frame rate, so your AVR's fixed audio delay always matches. "
				"<b>Recommended: %1 ms</b> (4 queued frames at 23.976p, the slowest rate, on a %2 Hz display; VP plans with "
				"the display refresh it measures, so a faster display needs less). Shorter settings still work: the "
				"look-ahead features fall back to 3 or 2 frames.").arg(recommended, 0, 'f', 0).arg(DelayBudget::kReferenceRefreshHz, 0, 'f', 0);
			if (vpvOn)
			{
				// CFB-LAT: VP-V states the decided standard and the AVR-safe ceiling (Original keeps the text above).
				text = QStringLiteral(
					"<b>Total delay.</b> One value, the same at every frame rate, so your AVR's fixed audio delay always matches. "
					"Standard: <b>%1 ms</b> (VP-V default). AVR-safe: %2 ms, for AVRs that cap audio delay at %2 ms. "
					"Shorter settings still work: the look-ahead features fall back to fewer frames.")
					.arg(Vpv::QueueDefaults::kStandardDelayMs).arg(Vpv::QueueDefaults::kAvrSafeDelayMs);
			}
			if (referenceRates)
				text += QStringLiteral("<br>Planned at the reference rates (VP has not measured a source yet), on the "
					"reference %1 Hz refresh.").arg(DelayBudget::kReferenceRefreshHz, 0, 'f', 0);
			// The default queue profile's delay (prefer exact [queue] if present, else the first [queue.*] profile).
			const QString delayRoot = Q(table.delaySection);
			QStringList queues = host.profileSections ? host.profileSections(delayRoot) : QStringList();
			QString baselineQueue = delayRoot;
			if (!queues.isEmpty())
			{
				baselineQueue = queues.front();
				for (const QString& q : queues)
					if (q.compare(delayRoot, Qt::CaseInsensitive) == 0) { baselineQueue = q; break; }
			}
			QString stored = host.value ? host.value(baselineQueue, Q(table.delayKey)).trimmed() : QString();
			// CFB-LAT: on VP-V an unset delay is the standard (the same fallback the Config row shows).
			const bool isDefault = vpvOn && stored.isEmpty();
			if (isDefault)
			{
				const QString lowLatencyRaw = host.value
					? host.value(baselineQueue, QStringLiteral("low_latency_path")).trimmed()
					: QString();
				stored = Vpv::QueueFallback(false, QStringLiteral("target_latency_ms"),
					Vpv::QueueOnLowLatencyPath(false, baselineQueue, lowLatencyRaw));
			}
			bool ok = false;
			const double budget = QLocale::c().toDouble(stored, &ok);
			if (!ok || budget <= 0.0)
				return text + QStringLiteral("<br>Not set on Input > Main (uses Target frames on the Queue page).");
			text += QStringLiteral("<br>Input > Main \u2014 Target delay: <b>%1 ms</b>%2:").arg(budget, 0, 'f', 0)
				.arg(isDefault ? QStringLiteral(" (default)") : QString());
			text += QStringLiteral("<table cellspacing=6><tr><th align=left>Rate</th><th>Frames</th><th>Padding</th>"
				"<th align=left>Look-ahead</th></tr>");
			for (double fps : rates)
			{
				const DelayBudget::Plan p = DelayBudget::Compute(DelayBudget::InputsFor(budget, fps));
				text += QStringLiteral("<tr><td>%1p</td><td align=center>%2</td><td align=center>%3 ms</td><td>%4</td></tr>")
					.arg(fps, 0, 'f', 3).arg(p.queueFrames).arg(p.paddingMs, 0, 'f', 0)
					.arg(QString::fromLatin1(DelayBudget::LevelName(p)));
			}
			text += QStringLiteral("</table>Assumes a 60 Hz display, 2 swapchain frames, one frame of capture transfer and "
				"8 ms processing.");
			return text;
		}

		// H3: one control per key. The staged host builds every renderer-profile row (hidden, "managed") that a VP-V
		// card then builds again as its own switch, text row or number row. Before a card builds its control, the
		// staged row of the same key leaves the dialog: its widgets move to a parentless holder (marked detached so
		// staged profile loaders skip them, unwatched from HiddenComboPopupCoalescer with pending popup MetaCalls
		// cleared, and destroyed with vpv.section on page rebuild) so exactly one widget carries the key.
		void DetachStagedDuplicate(const std::shared_ptr<State>& state, const QString& key)
		{
			QWidget* const root = state->host.upstreamRoot;
			if (!root) return;
			// Standalone CreateSection callers may outlive vpv.section while holding pointers into upstreamRoot;
			// tie detachedHolder to upstreamRoot outside VpvConfigDialog, and to tabs inside VpvConfigDialog.
			const bool upstreamIsVpvDialog =
				root->objectName() == QStringLiteral("vpv.configDialog");
			QObject* const lifetimeOwner = !upstreamIsVpvDialog
				? static_cast<QObject*>(root)
				: (state->tabs
					? static_cast<QObject*>(state->tabs.data())
					: (state->root ? static_cast<QObject*>(state->root) : static_cast<QObject*>(root)));
			QWidget* holder = state->detachedHolder.data();
			for (QWidget* field : RowFields(root, key, &state->upstreamIndex))
			{
				if (!field || !field->parentWidget()) continue;
				if (state->root && state->root->isAncestorOf(field)) continue;
				auto* form = qobject_cast<QFormLayout*>(field->parentWidget()->layout());
				if (!form) continue;
				int row = -1;
				QFormLayout::ItemRole role = QFormLayout::LabelRole;
				form->getWidgetPosition(field, &row, &role);
				if (row < 0) continue;
				const QFormLayout::TakeRowResult taken = form->takeRow(row);
				QWidget* label = taken.labelItem ? taken.labelItem->widget() : nullptr;
				delete taken.labelItem;
				delete taken.fieldItem;
				field->setProperty("vpvDetachedDuplicate", true);
				for (QWidget* child : field->findChildren<QWidget*>())
					child->setProperty("vpvDetachedDuplicate", true);
				if (!holder)
				{
					holder = new QWidget;
					holder->setUpdatesEnabled(false);
					state->detachedHolder = holder;
					QObject::connect(lifetimeOwner, &QObject::destroyed, holder, [holder]()
					{
						holder->hide();
						delete holder;
					});
				}
				field->setParent(holder);
				if (label) label->setParent(holder);
				if (state->popupCoalescer)
				{
					state->popupCoalescer->UnwatchSubtree(field);
					if (label) state->popupCoalescer->UnwatchSubtree(label);
				}
				else
				{
					if (auto* view = qobject_cast<QAbstractItemView*>(field))
						QCoreApplication::removePostedEvents(view, QEvent::MetaCall);
					for (QAbstractItemView* view : field->findChildren<QAbstractItemView*>())
						QCoreApplication::removePostedEvents(view, QEvent::MetaCall);
				}
			}
		}

		// Schema-coverage alias for VP-V-only renderer-profile controls (Rule 32):
		// these live solely on the VP-V master page ("vpv.<unit>.<key>") with no duplicate
		// Bill-page widget. Attach a non-widget QObject alias named "config.vprenderer.<key>"
		// to the live control so schema coverage (findChildren<QObject*>) sees it while all
		// QWidget* UI/layout/inventory scans ignore it and lifetime stays bound to the control.
		void AttachCoverageAlias(const std::shared_ptr<State>& state, QWidget* control, const QString& key)
		{
			if (!control) return;
			// H3: the card control is the key's one control; the Original pathway disables it (applyOrigOnly).
			if (IsVpvOnlyKey(key)) control->setProperty("vpvOrigKey", key);
			const QString aliasName = state->host.upstreamControlName
				? state->host.upstreamControlName(key)
				: (QStringLiteral("config.vprenderer.") + key);
			if (aliasName.isEmpty()) return;
			if (!state->upstreamIndex.Empty())
			{
				if (state->upstreamIndex.FindFirst<QWidget>(state->host.upstreamRoot, aliasName)) return;
				if (state->upstreamIndex.FindFirst<QWidget>(state->root, aliasName)) return;
			}
			else
			{
				if (state->host.upstreamRoot && state->host.upstreamRoot->findChild<QWidget*>(aliasName)) return;
				if (state->root && state->root->findChild<QWidget*>(aliasName)) return;
			}
			auto* alias = new QObject(control);
			alias->setObjectName(aliasName);
		}

		// A VP-V toggle: a choice with "Not set (default: ...)" first; it writes the key in the profile.
		void AddToggleRow(const std::shared_ptr<State>& state, const QString& unitId, const Toggle& toggle, QFormLayout* form)
		{
			const Table& table = TierTable();
			auto* combo = new QComboBox;
			const QString key = Q(toggle.key);
			combo->setObjectName(ObjectName(unitId + QLatin1Char('.') + key));
			AttachCoverageAlias(state, combo, key);
			const Retirement* retiring = table.FindRetirement(toggle.key, "vprenderer");
			const QString baseLabel = std::string(toggle.key) == "hdr10_plus"
				? QStringLiteral("HDR10+ dynamic display mapping (off | auto)")
				: Q(toggle.label);
			const QString label = retiring ? QStringLiteral("%1 (%2)").arg(baseLabel, RetirementCaption(*retiring)) : baseLabel;
			combo->setAccessibleName(label);
			const QString shownDefault = std::string(toggle.key) == "fbo_float32" ? QStringLiteral("on")
				: std::string(toggle.key) == "appearance_room" ? QStringLiteral("Cinema (Dark)")
				: Q(table.Default(toggle.key));
			// One style for an empty value, as Config's own controls show it (usability audit 2026-10-24).
			combo->addItem(QStringLiteral("Default: %1").arg(shownDefault.left(1).toUpper() + shownDefault.mid(1)), QString());
			for (const char* v : toggle.values)
			{
				// Plain words where a value is jargon (usability audit 2026-10-24); the key's value stays.
				QString shown = Q(v);
				if (std::string(toggle.key) == "fbo_float32")
					shown = std::string(v) == "auto" ? QStringLiteral("On (full precision)") : std::string(v) == "on" ?
						QStringLiteral("On (always)") : QStringLiteral("Off (saves GPU time)");
				else if (std::string(toggle.key) == "appearance_room")
				{
					const std::string sv(v);
					shown = sv == "cinema" ? QStringLiteral("Cinema (Dark)")
						: sv == "living_low" ? QStringLiteral("Living Room (Dim)")
						: sv == "living_lit" ? QStringLiteral("Living Room (Lit)")
						: sv == "auto" ? QStringLiteral("Auto (Light Sensor)") : Q(v);
				}
				else if (std::string(toggle.key) == "upscale_route")
				{
					const std::string sv(v);
					shown = sv == "off" ? QStringLiteral("Off")
						: sv == "rebased_only" ? QStringLiteral("Rebased frames only")
						: sv == "always_4k" ? QStringLiteral("Always (when target exceeds input)") : Q(v);
				}
				else if (std::string(toggle.key) == "upscale_sharp" || std::string(toggle.key) == "upscale_safe")
				{
					const std::string sv(v);
					shown = sv == "lanczos3" ? QStringLiteral("Lanczos 3")
						: sv == "ewa_lanczossharp" ? QStringLiteral("EWA Lanczos Sharp")
						: sv == "catmull_rom" ? QStringLiteral("Catmull-Rom")
						: sv == "lanczos2" ? QStringLiteral("Lanczos 2")
						: sv == "lanczos4" ? QStringLiteral("Lanczos 4")
						: sv == "bicubic" ? QStringLiteral("Bicubic")
						: sv == "hermite" ? QStringLiteral("Hermite")
						: sv == "bilinear" ? QStringLiteral("Bilinear") : Q(v);
				}
				else if (std::string(toggle.key) == "latency_mode")
				{
					const std::string sv(v);
					shown = sv == "standard" ? QStringLiteral("Standard (cinema delay budget)")
						: sv == "avr_safe" ? QStringLiteral("AVR-safe (capped delay budget)")
						: sv == "games" ? QStringLiteral("Games (1-frame low-latency queue)")
						: sv == "competitive" ? QStringLiteral("Competitive (0-frame, motion-free)") : Q(v);
				}
				else if (std::string(toggle.key) == "td_games_mode")
				{
					const std::string sv(v);
					shown = sv == "off" ? QStringLiteral("Off")
						: sv == "on" ? QStringLiteral("On (backward-only in Games)") : Q(v);
				}
				else if (std::string(toggle.key) == "fast_objects")
				{
					const std::string sv(v);
					shown = sv == "off" ? QStringLiteral("Off")
						: sv == "on" ? QStringLiteral("On") : Q(v);
				}
				else if (std::string(toggle.key) == "grain_separation")
				{
					const std::string sv(v);
					shown = sv == "off" ? QStringLiteral("Off (single-frame)")
						: sv == "auto" ? QStringLiteral("Auto (multi-frame neighbours when retained)")
						: sv == "full" ? QStringLiteral("Full (multi-frame, 8 back + 4 ahead)")
						: sv == "lean" ? QStringLiteral("Lean (multi-frame, 8 back)")
						: sv == "minimal" ? QStringLiteral("Minimal (multi-frame, 6 back)") : Q(v);
				}
				else if (std::string(toggle.key) == "grain_sep_repeat_gate")
				{
					const std::string sv(v);
					shown = sv == "auto" ? QStringLiteral("Auto (filter repeated frames)")
						: sv == "off" ? QStringLiteral("Off (do not filter repeats)") : Q(v);
				}
				else if (std::string(toggle.key) == "grain_sep_neighbours")
				{
					const std::string sv(v);
					shown = sv == "auto" ? QStringLiteral("Auto (tier default)")
						: sv == "6" ? QStringLiteral("6 frames")
						: sv == "8" ? QStringLiteral("8 frames")
						: sv == "12" ? QStringLiteral("12 frames") : Q(v);
				}
				else if (std::string(toggle.key) == "grain_sep_dct_shifts")
				{
					const std::string sv(v);
					shown = sv == "4" ? QStringLiteral("4 shifts (full)")
						: sv == "2" ? QStringLiteral("2 shifts (lean)") : Q(v);
				}
				else if (std::string(toggle.key) == "td_lookahead_frames")
				{
					const std::string sv(v);
					shown = sv == "4" ? QStringLiteral("4 frames (standard)")
						: sv == "6" ? QStringLiteral("6 frames (extended)") : Q(v);
				}
				else if (std::string(toggle.key) == "hdr10_plus")
				{
					const std::string sv(v);
					shown = sv == "off" ? QStringLiteral("Off")
						: sv == "auto" ? QStringLiteral("Auto (ST 2094-40 + DTM fallback)") : Q(v);
				}
				else if (std::string(toggle.key) == "output_depth")
				{
					const std::string sv(v);
					shown = sv == "auto" ? QStringLiteral("Auto (match HDMI link depth)")
						: sv == "8" ? QStringLiteral("8-bit")
						: sv == "10" ? QStringLiteral("10-bit")
						: sv == "12" ? QStringLiteral("12-bit") : Q(v);
				}
				combo->addItem(shown, Q(v));
			}
			const SlotInfo* slot = table.Slot(toggle.slot);
			// Plain-English tooltips for toggles whose effect needs more than their label.
			auto toggleHelp = [](const std::string& k) -> QString
			{
				if (k == "cut_soft_reset")
					return QStringLiteral("Default on. When the scene judge is very sure a frame is a near-cut that is not a confirmed cut "
						"(a high bar), detail pulse and texture restore shrink their history instead of carrying the old scene's detail; "
						"below the bar nothing happens, because mid-scene firing would be worse than the vectors' own quick recovery. "
						"A confirmed cut still starts over and a fade still shrinks the history, whatever this says. Off: no soft "
						"reset (shown as \"soft reset: off\" on the detail pulse / texture restore status lines). It acts only on "
						"confirmed verdicts: where they stay provisional (low latency) the lines read \"soft reset: on (inactive: "
						"provisional verdicts only)\". 12-bit scene detection (S3F-D1) is active on the VP-V pathway.\n\n");
				if (k == "interpolation")
					return QStringLiteral("Default off. Auto: interpolates uneven video cadences (e.g. 50p on 60 Hz) and leaves even film " // GENERAL-REF: UI help/label string only (no hard-coded rate/size logic)
						"cadences to de-judder. Always: also interpolates whole ratios > 1 including 24/25/29.97/30p -> 48/50/60/72/100/120 Hz " // GENERAL-REF: UI help/label string only (no hard-coded rate/size logic)
						"when de-judder is off (explicit de-judder still takes precedence; 1:1 and decimation stay untouched).\n\n");
				if (k == "render_ahead")
					return QStringLiteral("Default off (under test). Draws de-judder frames early using a per-source-frame GPU budget "
						"to absorb timing hiccups.\n\n");
				if (k == "appearance_room")
					return QStringLiteral("Default Cinema (Dark). Living Room (Dim): a living room with low light. Living Room (Lit): a lit "
						"living room. Auto (Light Sensor): follow the room light sensor (with no reading the room is taken as dark and "
						"Fallbacks engaged says so).\n\n");
				if (k == "temporal_detail")
					return QStringLiteral("Default off. Temporal Detail v2: read path and picture pass connected. "
						"Peak-frame blending that cleans compression banding and softens keyframe pulsing while leaving film grain untouched. "
						"Shadow demands the analysis lane and reads shared products for status without changing the picture; "
						"on runs the connected picture pass. Original pathway forces off.\n\n");
				if (k == "td_limit_kappa")
					return QStringLiteral("Default 1.0 (strict). Sets the output-change limit multiplier kappa in [1.0, 3.0] when the codec transform is unknown "
						"(HEVC, AV1, or rescaled HDMI: status shows \"limit: statistical (transform unknown)\" vs \"limit: cell (AVC 8x8)\"). "
						"Applies both per-band |Delta_j| <= kappa * sqrt(U_j) and joint cross-band |sum Delta_j| <= kappa * sqrt(sum U_j) limits.\n\n");
				if (k == "td_mode")
					return QStringLiteral("Default cell. Applies ONLY when an 8x8 AVC/MPEG transform and real encoder prediction are identified "
						"(\"limit: cell (AVC 8x8)\"). On HEVC/AV1 or unknown transforms this switch shows \"inactive: transform unknown\" "
						"and the statistical kappa limit governs instead.\n\n");
				if (k == "td_overlay")
					return QStringLiteral("Default off. Diagnostic overlay (not rendered onto the picture yet - planned for Wave 4-6; currently has no visual output) for blend weights, td.maps fields, focus vetoes, or motion gates; selecting a non-off value records the setting and reports overlay=<mode> in Ctrl+I status.\n\n");
				if (k == "td_solver")
					return QStringLiteral("Default active_set (exact constrained QP solver over subsets, w_k >= 0, sum w_k <= 1). legacy_clip retains the old clip-then-rescale solver for ablation.\n\n");
				if (k == "td_quality_signal")
					return QStringLiteral("Default aligned_a2e. Currently toggles the A2e empirical own-error prior: aligned_a2e enables the A2e prior, while non_block_step and legacy_block_8px disable the A2e prior (both currently run without it).\n\n");
				if (k == "td_stats_pooling")
					return QStringLiteral("Default band_shrink (5x5 L / 3x3 M / 3x3-or-1x1 H pooling + Empirical-Bayes shrinkage). two_frame_same_role adds 2-frame same-role statistics-only pooling (never pixels or weights, off by default); legacy_1x1 disables both.\n\n");
				if (k == "td_anchored_carry")
					return QStringLiteral("Default off (until injected-fault tests pass). Enables single-resample anchored carry from the last confirmed peak with per-cell held-out structure checks and real kDrift auditing.\n\n");
				if (k == "td_smooth_warp")
					return QStringLiteral("Default on. Bilinearly interpolates 16-px cell motion vectors across cell centers during warping (skipping invalid neighbors) to prevent block-edge seams.\n\n");
				if (k == "td_hard_fb_gate")
					return QStringLiteral("Default on. Hard-zeros blend weights whenever forward/backward vector disagreement exceeds 1.0 px while keeping continuous confidence tapering below 1.0 px.\n\n");
				if (k == "td_chroma_weights")
					return QStringLiteral("Default independent. reuse_luma lets chroma reuse luma's blend weights to skip chroma moment/solve passes for laptop budget comparison.\n\n");
				if (k == "td_smooth_grain_guard")
					return QStringLiteral("Default on. Spatially bilinearly interpolates Layer-4 grain-guard add-back fractions across cells to eliminate 16-px block seams.\n\n");
				if (k == "td_subpixel_debias")
					return QStringLiteral("Default off. Sub-pixel bicubic H-band warp attenuation debiasing in A1 covariance estimation (SOTA-2).\n\n");
				if (k == "td_edge_upsample")
					return QStringLiteral("Default off. Clean-luma-guided edge-aware weight upsampling in Pass 3A (SOTA-4).\n\n");
				if (k == "td_neighborhood_clamp")
					return QStringLiteral("Default off. Grain-free 3x3 neighborhood 3-sigma C^1 soft clamp on warped reference M/H bands (SOTA-5).\n\n");
				if (k == "td_region_tailoring")
					return QStringLiteral("Default off. Enables continuous C^1 smoothstep per-region band modulation (P11 focus, P12 texture, kEdgeMap edge, P10g grain) and Pass 3A edge-aware bilateral/edge-stopped weight blending (Stage A4-1).\n\n");
				if (k == "td_bokeh_match_delta")
					return QStringLiteral("Default off. Matched-focus bokeh tailoring tolerance on |focus_ref - focus_cur| in [0, 1] focus space (off | 0.125 | 0.25 | 0.375): vetoes high-band import on rack-focus mismatch while allowing clean L-band stabilization on matched out-of-focus depth (Stage A4-1).\n\n");
				if (k == "td_region_deband")
					return QStringLiteral("Default off. Direct L-band region-aware temporal debanding on flat/shallow-gradient regions bounded by the quantization step, publishing coordination guidance to td.maps for downstream debanders (Stage A4-1).\n\n");
				if (k == "td_h_band_top_sigma")
					return QStringLiteral("Default 0.0 (disabled / full Nyquist, zero extra GPU work). Upper Gaussian cutoff sigma (< 1.0 px) for Temporal detail's high-frequency H band: splits H orthogonally into H_td = G(sigma) - G(1.0) (repaired by Temporal detail) and G_top = I - G(sigma) (fine top-octave film grain omitted from temporal accumulation and preserved 100% untouched).\n\n");
				if (k == "latency_mode")
					return QStringLiteral("Default Standard. Standard holds the constant cinema delay budget so AVR lip-sync stays fixed. AVR-safe caps the delay budget for AVRs with a shorter audio-delay limit. Games switches to a fixed 1-frame low-latency queue with backward-only processing and skips future look-ahead. Competitive drops to a 0-frame queue with motion estimation and temporal look-ahead turned off for the lowest possible input lag. Original pathway forces Standard.\n\n");
				if (k == "td_games_mode")
					return QStringLiteral("Default off. Only active when Latency mode is Games and Temporal detail is on: allows backward-only Temporal detail using already-received frames without adding queue delay. Always ignored in Competitive mode and forced off on the Original pathway.\n\n");
				if (k == "fast_objects")
					return QStringLiteral("Default off. Detects small, fast-moving objects such as sports balls and protects them from motion-smoothing blur or tearing. Uses 0 B of GPU memory and 0 GPU passes when off. Original pathway forces off.\n\n");
				if (k == "grain_separation")
					return QStringLiteral("Default off. Separates film grain from fine texture using retained per-frame D planes and composed motion vectors "
						"(falls back visibly to fewer neighbours or single-frame when retention or delay budget limits the window). "
						"Original pathway forces off.\n\n");
				if (k == "grain_sep_repeat_gate")
					return QStringLiteral("Default auto. Filters repeated frames out of the multi-frame grain separation window so repeated cadence frames do not double-count the same grain pattern. Turning it off disables that filter and shows a visible notice under Fallbacks engaged.\n\n");
				if (k == "grain_sep_neighbours")
					return QStringLiteral("Default auto. Overrides how many neighbouring frames standalone grain separation uses (auto follows the active tier; 6, 8, or 12 pins the neighbour count).\n\n");
				if (k == "grain_sep_dct_shifts")
					return QStringLiteral("Default 4 shifts. Selects 4 or 2 shifted 8x8 DCT passes for standalone grain separation.\n\n");
				if (k == "td_lookahead_frames")
					return QStringLiteral("Default 4 frames. Chooses how many future queued frames Temporal detail may inspect when choosing cleaner reference peaks (4 standard or 6 extended). Games and Competitive latency modes override look-ahead to 0 ahead. Original pathway forces 4.\n\n");
				if (k == "hdr10_plus")
					return QStringLiteral("Default off. Auto applies dynamic per-scene HDR10+ (ST 2094-40) display mapping when HDR10+ metadata is present, and uses a smooth measured-peak dynamic tone-mapping fallback on static HDR10 scenes when peak detection is on. Original pathway forces off.\n\n");
				if (k == "output_depth")
					return QStringLiteral("Default auto. Queries the active HDMI/DisplayPort link bit depth from the display driver and matches final output quantization and dithering to it (capped to the swapchain container, never quantizing floating-point surfaces). Manual 8, 10, or 12 locks the target depth and shows a visible notice if the real HDMI link disagrees. Status always reports the queried link depth and any fallback honestly. Original pathway leaves Bill's Dither target depth (Scaling / Quality) untouched.\n\n");
				return QString();
			};
			const QString what = toggleHelp(toggle.key);
			combo->setToolTip(what + QStringLiteral("Key %1 (renderer profile). Slot: %2. See docs/settings/VP-settings-reference.md.")
				.arg(key, slot ? Q(slot->name) : Q(toggle.slot)) +
				(retiring ? QStringLiteral("\n\n") + RetirementTip(table, *retiring) : QString()));
			form->addRow(label, combo);
			MarkGpuCostForKey(form, combo, toggle.key);
			state->own.push_back(combo);
			const std::string k = toggle.key;
			const QString defaultToken = Q(table.Default(toggle.key));
			combo->setProperty("effectiveValue", defaultToken);
			QObject::connect(combo, qOverload<int>(&QComboBox::currentIndexChanged), combo, [state, combo, key, k, defaultToken](int index)
			{
				if (state->refreshing || index < 0) return;
				const QString selected = combo->itemData(index).toString();
				if (state->host.setValue)
					state->host.setValue(state->profile, key, selected);
				if (!selected.trimmed().isEmpty())
					combo->setProperty("effectiveValue", selected.trimmed());
				else
				{
					const std::string eff = state->Get(k);
					combo->setProperty("effectiveValue", eff.empty() ? defaultToken : QString::fromStdString(eff));
				}
				if (!state->host.setValue) return;
				state->ReloadUpstream();
				state->RefreshAll();
			});
			state->refreshers.push_back([combo, k, defaultToken](const std::shared_ptr<State>& state)
			{
				const QString own = QString::fromStdString(state->Own(k));
				const QSignalBlocker blocker(combo);
				int customIdx = -1;
				for (int i = 1; i < combo->count(); ++i)
				{
					if (combo->itemText(i).endsWith(QStringLiteral(" (custom)")))
						customIdx = i;
				}
				std::string matchToken = own.toStdString();
				if (k == "grain_separation")
				{
					const QString norm = own.trimmed().toLower();
					if (norm == QStringLiteral("8+4")) matchToken = "full";
					else if (norm == QStringLiteral("8")) matchToken = "lean";
					else if (norm == QStringLiteral("6")) matchToken = "minimal";
				}
				int index = 0;
				for (int i = 1; i < combo->count(); ++i)
				{
					if (i != customIdx && SameValue(combo->itemData(i).toString().toStdString(), matchToken))
						index = i;
				}
				if (!own.isEmpty() && index == 0)
				{
					const QString customLabel = own + QStringLiteral(" (custom)");
					if (customIdx >= 0)
					{
						combo->setItemText(customIdx, customLabel);
						combo->setItemData(customIdx, own);
						index = customIdx;
					}
					else
					{
						combo->addItem(customLabel, own);
						index = combo->count() - 1;
					}
				}
				else if (customIdx >= 0)
				{
					combo->removeItem(customIdx);
					if (index > customIdx) --index;
				}
				combo->setCurrentIndex(own.isEmpty() ? 0 : index);
				const std::string effective = state->Get(k);
				combo->setProperty("effectiveValue", effective.empty() ? defaultToken : QString::fromStdString(effective));
			});
		}

		// VP-V's text rows (ItemKind::Text): renderer-profile keys with a free value, built here (never on Bill's pages).
		struct TextRowSpec { const char* key; const char* label; const char* shownDefault; const char* tip; };
		const TextRowSpec* FindTextRow(const char* key)
		{
			static const TextRowSpec kRows[] = {
				// SID r2 (owner 2026-11-11): the source sizes re-base RECOGNISES and names when it holds (never what it applies).
				{ "source_geometry_detect", "Source resolution: sizes recognised", "all",
					"Default all: every listed source size, including the anamorphic HD sizes (HDV 1440x1080, DVCPRO HD 1280x1080 "
					"and 960x720) that are recognised and named in the hold note and log but never re-based. conventional: only the "
					"sizes re-base may apply. Or a list of ids (hdv_1440x1080, dvcprohd_1280x1080, dvcprohd_960x720, 1920x1080, ...). "
					"This changes what is named, never what is applied; unknown ids are ignored and shown as a status line." },
			};
			for (const TextRowSpec& r : kRows)
				if (std::string(r.key) == key) return &r;
			return nullptr;
		}

		// A VP-V text row: empty = the key is not set in the profile (its default shows as the placeholder); it writes the
		// key in the profile the VP-V picker shows, as the toggles do.
		// For source_geometry_detect, builds a mode dropdown + conditional custom-IDs line edit.
		// Returns the field widget directly added to `form` (for AddFieldNote).
		QWidget* AddTextRow(const std::shared_ptr<State>& state, const QString& unitId, const TextRowSpec& spec, QFormLayout* form)
		{
			const QString key = Q(spec.key);
			const std::string k = spec.key;
			if (k == "source_geometry_detect")
			{
				auto* container = new QWidget;
				auto* vbox = new QVBoxLayout(container);
				vbox->setContentsMargins(0, 0, 0, 0);
				vbox->setSpacing(4);

				auto* modeRow = new QHBoxLayout;
				modeRow->setContentsMargins(0, 0, 0, 0);
				modeRow->setSpacing(4);

				auto* mode = new QComboBox;
				mode->setObjectName(ObjectName(unitId + QLatin1Char('.') + key + QStringLiteral(".mode")));
				mode->setAccessibleName(Q(spec.label));
				mode->addItem(QStringLiteral("All recognised sizes"), QStringLiteral("all"));
				mode->addItem(QStringLiteral("Conventional sizes only"), QStringLiteral("conventional"));
				mode->addItem(QStringLiteral("Custom IDs..."), QStringLiteral("custom"));
				mode->setToolTip(Q(spec.tip) + QStringLiteral("\n\nKey %1 (renderer profile).").arg(key));
				modeRow->addWidget(mode, 1);

				auto* reset = new QToolButton;
				reset->setObjectName(ObjectName(unitId + QLatin1Char('.') + key + QStringLiteral(".reset")));
				reset->setIcon(reset->style()->standardIcon(QStyle::SP_BrowserReload));
				reset->setFixedSize(26, 26);
				reset->setProperty("vpvResetForKey", key);
				reset->setToolTip(QStringLiteral("Reset %1 to inherited / default (clears this profile's override).").arg(Q(spec.label)));
				reset->setAccessibleName(QStringLiteral("Reset %1 to inherited or default").arg(Q(spec.label)));
				reset->setEnabled(false);
				modeRow->addWidget(reset);
				vbox->addLayout(modeRow);

				auto* edit = new QLineEdit;
				edit->setObjectName(ObjectName(unitId + QLatin1Char('.') + key));
				AttachCoverageAlias(state, edit, key);
				edit->setAccessibleName(Q(spec.label) + QStringLiteral(" (custom IDs)"));
				edit->setPlaceholderText(QStringLiteral("e.g. hdv_1440x1080, 1920x1080"));
				edit->setToolTip(Q(spec.tip) + QStringLiteral("\n\nKey %1 (renderer profile).").arg(key));
				edit->setVisible(false);
				edit->setEnabled(false);
				vbox->addWidget(edit);

				form->addRow(Q(spec.label), container);
				state->own.push_back(container);

				auto pendingCustom = std::make_shared<bool>(false);
				auto forceReset = std::make_shared<bool>(false);
				auto lastProfile = std::make_shared<QString>(state->profile);

				QObject::connect(reset, &QToolButton::clicked, reset, [state, key, pendingCustom, forceReset]()
				{
					if (state->refreshing || !state->host.setValue) return;
					*pendingCustom = false;
					*forceReset = true;
					state->host.setValue(state->profile, key, QString());
					state->ReloadUpstream();
					state->RefreshAll();
				});

				QObject::connect(mode, qOverload<int>(&QComboBox::currentIndexChanged), mode,
					[state, mode, edit, key, pendingCustom](int index)
				{
					if (state->refreshing || index < 0) return;
					const QString modeVal = mode->itemData(index).toString();
					if (modeVal == QStringLiteral("custom"))
					{
						*pendingCustom = true;
						edit->setVisible(true);
						edit->setEnabled(true);
						edit->setFocus();
						return;
					}
					*pendingCustom = false;
					edit->setVisible(false);
					edit->setEnabled(false);
					if (!state->host.setValue) return;
					QString toWrite = modeVal;
					if (modeVal == QStringLiteral("all"))
					{
						const bool isNamedProfile = state->profile.compare(state->defaultProfile, Qt::CaseInsensitive) != 0;
						const std::string defVal = (isNamedProfile && state->host.value)
							? state->host.value(state->defaultProfile, key).trimmed().toStdString()
							: std::string();
						const bool needExplicitAll = isNamedProfile && !defVal.empty() && !SameValue(defVal, "all");
						toWrite = needExplicitAll ? QStringLiteral("all") : QString();
					}
					state->host.setValue(state->profile, key, toWrite);
					state->ReloadUpstream();
					state->RefreshAll();
				});

				QObject::connect(edit, &QLineEdit::editingFinished, edit, [state, edit, key, k, pendingCustom]()
				{
					if (state->refreshing || !state->host.setValue) return;
					const QString text = edit->text().trimmed();
					*pendingCustom = false;
					if (QString::fromStdString(state->Own(k)) == text)
					{
						state->RefreshAll();
						return;
					}
					state->host.setValue(state->profile, key, text);
					state->ReloadUpstream();
					state->RefreshAll();
				});

				state->refreshers.push_back([mode, edit, reset, k, pendingCustom, forceReset, lastProfile](const std::shared_ptr<State>& state)
				{
					const bool resetNow = *forceReset;
					*forceReset = false;
					if (*lastProfile != state->profile || state->reloading)
					{
						*pendingCustom = false;
						*lastProfile = state->profile;
					}
					const QString stored = QString::fromStdString(state->Get(k));
					const QString lower = stored.toLower();
					const bool isAll = lower.isEmpty() || lower == QStringLiteral("all");
					const bool isConv = lower == QStringLiteral("conventional");
					const bool showCustom = (!isAll && !isConv) || *pendingCustom || (!resetNow && edit->isVisible() && edit->hasFocus());
					const QSignalBlocker modeBlocker(mode);
					const QSignalBlocker editBlocker(edit);
					if (showCustom)
					{
						mode->setCurrentIndex(2);
						edit->setVisible(true);
						edit->setEnabled(true);
						if (resetNow || (!edit->hasFocus() && !*pendingCustom)) edit->setText(stored);
					}
					else
					{
						mode->setCurrentIndex(isConv ? 1 : 0);
						edit->setVisible(false);
						edit->setEnabled(false);
						edit->setText(QString());
					}
					if (!reset->property("vpvLocked").toBool())
						reset->setEnabled(state->vpvOn && !state->Own(k).empty());
				});
				return container;
			}

			auto* edit = new QLineEdit;
			edit->setObjectName(ObjectName(unitId + QLatin1Char('.') + key));
			AttachCoverageAlias(state, edit, key);
			edit->setAccessibleName(Q(spec.label));
			edit->setPlaceholderText(QStringLiteral("Default: %1").arg(Q(spec.shownDefault)));
			edit->setToolTip(Q(spec.tip) + QStringLiteral("\n\nKey %1 (renderer profile).").arg(key));
			form->addRow(Q(spec.label), edit);
			state->own.push_back(edit);
			QObject::connect(edit, &QLineEdit::editingFinished, edit, [state, edit, key]()
			{
				if (state->refreshing || !state->host.setValue) return;
				const QString text = edit->text().trimmed();
				if (QString::fromStdString(state->Own(key.toStdString())) == text) return;
				state->host.setValue(state->profile, key, text);
				state->ReloadUpstream();
				state->RefreshAll();
			});
			state->refreshers.push_back([edit, k](const std::shared_ptr<State>& state)
			{
				const QSignalBlocker blocker(edit);
				edit->setText(QString::fromStdString(state->Own(k)));
			});
			return edit;
		}

		// VP-V's validated numeric spin-box rows (ItemKind::Number): renderer-profile keys built here.
		struct NumberRowSpec
		{
			const char* key;
			const char* label;
			double minValue;
			double maxValue;
			int decimals;
			double step;
			double defaultValue;
			const char* suffix;
			const char* tip;
		};
		const NumberRowSpec* FindNumberRow(const char* key)
		{
			static const NumberRowSpec kNumberRows[] = {
				// CF-1 CAM-4 (colour.appearance): appearance strength and screen white luminance.
				{ "appearance_strength", "Appearance strength", 0.0, 1.0, 2, 0.05, 1.0, nullptr,
					"Default 1.0: the full adaptation. 0 leaves the picture unchanged; values between blend the adaptation in." },
				{ "appearance_screen_white_nits", "Screen white", 1.0, 1000.0, 1, 1.0, 48.0, " nits",
					"Default 48 nits: the luminance of the screen white the picture is adapted to. Used as given until the measured switch in Advanced is on." },
				// Q2-B3 / C2 H-3 (scaling.output / scaling.route_4k): sharp-branch anti-ringing for the hybrid upscaler.
				{ "upscale_sharp_antiring", "Sharp branch anti-ringing", 0.0, 1.0, 2, 0.05, 0.5, nullptr,
					"Default 0.5: anti-ringing strength for the sharp hybrid upscaler branch (0 = off, 1 = full clamp; active when grain-aware upscale or 4K route pre-render upscale is on)." },
				// Hunt 2 (2026-10-17): the subtitle detection keys every profile reads; runtime defaults 250 ms / 20 px.
				{ "subtitle_hold_ms", "Subtitle detection hold", 0.0, 1000.0, 0, 10.0, 250.0, " ms",
					"Default 250: how long a detected subtitle box is kept after detection loses it (0-1000 ms), "
					"so a flicker in detection does not drop the box for a frame or two." },
				{ "subtitle_near_bar_px", "Subtitle near-bar distance", 0.0, 200.0, 0, 1.0, 20.0, " source pixels",
					"Default 20: how close to the black bar subtitle text must be to count as a bar subtitle (0-200 source pixels)." },
				// FC #10 (motion.estimation): the fast-object clutter-storm ceiling; vetoes are counted as storm in the fast-object diagnostics.
				{ "fast_object_storm_ceiling", "Fast objects: storm ceiling", 1.0, 32.0, 0, 1.0, 4.0, " blobs",
					"Default 4: more strong compact bright blobs than this at once count as a clutter storm (confetti, sparks, crowd pan) and "
					"do not wake or hold the fast-object tracker (1-32). Used only while Fast objects is on; each veto is counted as storm in the fast-object diagnostics." },
				// Wave B (T-A4, repair.grain_split): auto-mode GPU overload step-down budget share percent.
				{ "grain_separation_stepdown_share", "Step-down GPU budget share", 1.0, 50.0, 0, 1.0, 12.0, "%",
					"Default 12%: in Auto grain separation mode, if grain separation stays above this share of the measured source frame time "
					"for 2 seconds it steps down one tier (Full -> Lean -> Minimal -> Off) visibly, and steps back up after 10 calm seconds (1-50%)." },
				{ "grain_sep_kappa", "Grain separation kappa", 0.5, 3.0, 2, 0.25, 1.0, "",
					"Default 1.0: strictness multiplier for standalone temporal grain separation (0.5-3.0, step 0.25)." },
			};
			for (const NumberRowSpec& r : kNumberRows)
				if (std::string(r.key) == key) return &r;
			return nullptr;
		}

		QWidget* AddNumberRow(const std::shared_ptr<State>& state, const QString& unitId, const NumberRowSpec& spec, QFormLayout* form)
		{
			auto* row = new QWidget;
			auto* rowLayout = new QHBoxLayout(row);
			rowLayout->setContentsMargins(0, 0, 0, 0);
			rowLayout->setSpacing(4);

			auto* spin = new QDoubleSpinBox;
			const QString key = Q(spec.key);
			spin->setObjectName(ObjectName(unitId + QLatin1Char('.') + key));
			AttachCoverageAlias(state, spin, key);
			spin->setAccessibleName(Q(spec.label));
			spin->setKeyboardTracking(false);
			spin->setRange(spec.minValue, spec.maxValue);
			spin->setDecimals(spec.decimals);
			spin->setSingleStep(spec.step);
			if (spec.suffix && *spec.suffix) spin->setSuffix(Q(spec.suffix));
			spin->setValue(spec.defaultValue);
			spin->setToolTip(Q(spec.tip) + QStringLiteral("\n\nKey %1 (renderer profile).").arg(key));
			rowLayout->addWidget(spin, 1);

			auto* reset = new QToolButton;
			reset->setObjectName(ObjectName(unitId + QLatin1Char('.') + key + QStringLiteral(".reset")));
			reset->setIcon(reset->style()->standardIcon(QStyle::SP_BrowserReload));
			reset->setFixedSize(26, 26);
			reset->setProperty("vpvResetForKey", key);
			reset->setToolTip(QStringLiteral("Reset %1 to inherited / default (clears this profile's override).").arg(Q(spec.label)));
			reset->setAccessibleName(QStringLiteral("Reset %1 to inherited or default").arg(Q(spec.label)));
			reset->setEnabled(false);
			rowLayout->addWidget(reset);

			form->addRow(Q(spec.label), row);
			state->own.push_back(row);
			const std::string k = spec.key;
			const double defaultVal = spec.defaultValue;
			auto forceSync = std::make_shared<bool>(false);
			QObject::connect(reset, &QToolButton::clicked, reset, [state, key, forceSync]()
			{
				if (state->refreshing || !state->host.setValue) return;
				*forceSync = true;
				state->host.setValue(state->profile, key, QString());
				state->ReloadUpstream();
				state->RefreshAll();
			});
			QObject::connect(spin, qOverload<double>(&QDoubleSpinBox::valueChanged), spin, [state, key, k](double val)
			{
				if (state->refreshing || !state->host.setValue) return;
				const QString formatted = QString::number(val, 'g', 4);
				if (SameValue(state->Own(k), formatted.toStdString())) return;
				state->host.setValue(state->profile, key, formatted);
				state->ReloadUpstream();
				state->RefreshAll();
			});
			state->refreshers.push_back([spin, reset, k, defaultVal, forceSync](const std::shared_ptr<State>& state)
			{
				const bool force = *forceSync;
				*forceSync = false;
				const QString raw = QString::fromStdString(state->Get(k));
				bool ok = false;
				const double parsed = QLocale::c().toDouble(raw, &ok);
				const double target = (!raw.isEmpty() && ok && std::isfinite(parsed)) ? parsed : defaultVal;
				if (force || state->reloading || !spin->hasFocus())
				{
					const QSignalBlocker blocker(spin);
					spin->setValue(target);
				}
				if (!reset->property("vpvLocked").toBool())
					reset->setEnabled(state->vpvOn && !state->Own(k).empty());
			});
			return row;
		}

		const Toggle* FindToggle(const Unit& unit, const char* key)
		{
			for (const Toggle& t : unit.toggles)
				if (std::string(t.key) == key) return &t;
			return nullptr;
		}

		// Stylesheet rules live in Vpv::SectionStyleSheetForMode(bool highContrast).

		// ---- Masters and the settings they set (organisation pass 2) ----

		// A card's lock: the derived controls are greyed with "Set by <master>" (or "Used only when
		// <master> is on") until the card's Custom box is ticked. The lock disables a host widget (the
		// card body, or each listed key's controls), so upstream's own greying underneath is kept.
		struct LockState
		{
			Lock spec;
			QString unitId;
			QPointer<QWidget> body;
			QPointer<QCheckBox> custom;      // Slider / Defaults
			QPointer<QLabel> note;
			QStringList keys;                // the card's row keys (Defaults: what Custom clears)
			bool onMain = false;             // a Main card collapses to its one-line note while locked
			bool locked = false;             // as of the last ApplyLock (the per-field "Set by" reads it)
			QString master;                  // plain master name for a Slider / Defaults lock, else ""
			QString unusedBecause;           // plain "VP's debander is off" for a Feature lock that is off, else ""
			bool controlsCached = false;
			QList<QPointer<QWidget>> cachedControls;
			bool masterLabelCached = false;
			QPointer<QLabel> masterLabel;
		};

		bool EffectiveOff(const std::shared_ptr<State>& state, const Lock& lock)
		{
			const QString offValues = Q(lock.offValues);
			auto keyIsOff = [&](const std::string& key)
			{
				std::string v = state->Get(key);
				if (v.empty()) v = lock.fallback ? lock.fallback : "";
				if (v.empty()) v = TierTable().Default(key);
				if (offValues.startsWith(QLatin1Char('!')))   // "!auto": usable only at that value
					return !SameValue(v, offValues.mid(1).trimmed().toStdString());
				for (const QString& off : offValues.split(QLatin1Char(','), Qt::SkipEmptyParts))
					if (SameValue(v, off.trimmed().toStdString())) return true;
				return false;
			};
			// Pipe-separated keys ("a|b"): off only when EVERY listed master is off (usable when any one is on).
			const QStringList masters = Q(lock.masterKey).split(QLatin1Char('|'), Qt::SkipEmptyParts);
			if (masters.isEmpty()) return keyIsOff("");
			for (const QString& m : masters)
				if (!keyIsOff(m.trimmed().toStdString())) return false;
			return true;
		}

		// Reads pipeline_slots_off from [vpv] first, then the active/default renderer profile,
		// mirroring VpvRendererSettings::ReadGlobal (TryGetPipelineString).
		std::string PipelineSlotsOff(const std::shared_ptr<State>& state)
		{
			if (state->host.value)
			{
				const QString vpvSlots = state->host.value(Q(TierTable().section), QStringLiteral("pipeline_slots_off")).trimmed();
				if (!vpvSlots.isEmpty())
					return vpvSlots.toStdString();
			}
			return state->Get("pipeline_slots_off");
		}

		// Mirrors VpvRendererSettings::PostLoad (lines 1055-1062): colour.appearance replaces
		// the gamma boost / saturation steps only when appearance == "on", parsed appearance_strength > 0.0
		// (default 1.0 when unset or out of [0, 1]), on the VP-V pathway, and colour.appearance is not
		// listed in pipeline_slots_off.
		bool IsAppearanceActive(const std::shared_ptr<State>& state)
		{
			if (!state->vpvOn)
				return false;
			std::string app = state->Get("appearance");
			if (app.empty()) app = TierTable().Default("appearance");
			if (!SameValue(app, "on"))
				return false;
			const std::string rawStrength = state->Get("appearance_strength");
			double strength = 1.0;   // VpvRenderer::Fields::appearanceStrength built-in default
			if (!rawStrength.empty())
			{
				bool ok = false;
				const double parsed = QLocale::c().toDouble(QString::fromStdString(rawStrength), &ok);
				if (ok && std::isfinite(parsed) && parsed >= 0.0 && parsed <= 1.0)
					strength = parsed;
			}
			if (!(strength > 0.0))
				return false;
			return !CalibrationLutHost::ContainsSlotToken(PipelineSlotsOff(state), "colour.appearance");
		}

		bool IsReplacedByActive(const std::shared_ptr<State>& state, const char* key)
		{
			if (!key || !*key) return false;
			if (std::string(key) == "appearance")
				return IsAppearanceActive(state);
			std::string v = state->Get(key);
			if (v.empty()) v = TierTable().Default(key);
			return SameValue(v, "on");
		}

		QList<QWidget*> KeyControls(QWidget* root, const QString& key)
		{
			QList<QWidget*> found;
			if (!root) return found;
			const QRegularExpression name(QStringLiteral("^config\\.vprenderer\\.%1(\\.[^.]+)?$").arg(QRegularExpression::escape(key)));
			for (QWidget* w : root->findChildren<QWidget*>(name)) found << w;
			// A VP-V toggle/number/text control is named "vpv.<unit>.<key>", not "config.vprenderer.<key>".
			const QRegularExpression toggleName(QStringLiteral("^vpv\\.[^.]+\\.%1(\\.[^.]+)?$").arg(QRegularExpression::escape(key)));
			for (QWidget* w : root->findChildren<QWidget*>(toggleName))
				if (!found.contains(w)) found << w;
			// The row's label goes with it (for both upstream config.vprenderer.* rows and VP-V vpv.<unit>.* rows).
			for (QWidget* f : RowFieldsFromWidgets(root, found, false))
				if (auto* form = qobject_cast<QFormLayout*>(f->parentWidget()->layout()))
				{
					QWidget* label = form->labelForField(f);
					if (!label) label = qobject_cast<QWidget*>(f->property("vpvRowLabel").value<QObject*>());
					if (label && !found.contains(label)) found << label;
				}
			return found;
		}

		// The one line a disabled Main card collapses to: where the feature turns on.
		QString TurnsOnLine(const Lock& spec)
		{
			return QStringLiteral("Turns on with %1.").arg(Q(spec.master));
		}

		void ApplyLock(const std::shared_ptr<State>& state, const std::shared_ptr<LockState>& lock)
		{
			const Lock& spec = lock->spec;
			bool locked = false;
			QString why;
			lock->master.clear();
			lock->unusedBecause.clear();
			switch (spec.kind)
			{
			case LockKind::None: return;
			case LockKind::Slider:
			case LockKind::Defaults:
				locked = lock->custom && !lock->custom->isChecked();
				why = QStringLiteral("Set by %1. Tick Custom to change these by hand.").arg(Q(spec.master));
				if (locked) lock->master = Q(spec.master);
				break;
			case LockKind::Feature:
				if (IsReplacedByActive(state, spec.replacedByKey))
				{
					const QString replacer = Q(spec.replacedByName ? spec.replacedByName : spec.replacedByKey);
					locked = true;
					why = QStringLiteral("Replaced by %1 while active.").arg(replacer);
					lock->unusedBecause = QStringLiteral("replaced by %1 while active").arg(replacer);
				}
				else
				{
					locked = EffectiveOff(state, spec);
					// A Main card that locks only some of its keys stays visible with those keys greyed in place.
					if (lock->onMain && !spec.lockKeys.empty())
						why = QStringLiteral("Used only when %1 is on.").arg(Q(spec.master));
					else
						why = lock->onMain ? TurnsOnLine(spec) : QStringLiteral("Used only when %1 is on (Main).").arg(Q(spec.master));
					if (locked) lock->unusedBecause = QStringLiteral("%1 is off").arg(Q(spec.master));
				}
				break;
			case LockKind::ReplacedBy:
				locked = (spec.masterKey && std::string(spec.masterKey) == "appearance")
					? IsAppearanceActive(state)
					: EffectiveOff(state, spec);
				why = QStringLiteral("Replaced by %1 while active.").arg(Q(spec.master));
				if (locked) lock->unusedBecause = QStringLiteral("replaced by %1 while active").arg(Q(spec.master));
				break;
			}
			lock->locked = locked;
			const bool isFeatureOrReplaced = (spec.kind == LockKind::Feature || spec.kind == LockKind::ReplacedBy);
			if (lock->note) lock->note->setText(locked ? why : (isFeatureOrReplaced ? QString() :
				QStringLiteral("Custom: these are yours; unticking Custom puts back the values %1 sets.").arg(Q(spec.master))));
			if (lock->note) lock->note->setVisible(!lock->note->text().isEmpty());
			if (spec.lockKeys.empty())
			{
				// The body's content (everything after the help, the note and the Custom box).
				if (lock->body)
					for (QWidget* child : lock->body->findChildren<QWidget*>(QString(), Qt::FindDirectChildrenOnly))
						if (!child->property("vpvLockControl").toBool())
						{
							child->setEnabled(!locked);
							child->setToolTip(locked ? why : QString());
							// On Main a feature that is off collapses to its one line ("Turns on with ...").
							if (lock->onMain && spec.kind == LockKind::Feature) child->setVisible(!locked);
						}
			}
			else
			{
				if (!lock->controlsCached)
				{
					lock->controlsCached = true;
					lock->cachedControls.clear();
					for (const char* key : spec.lockKeys)
						for (QWidget* w : KeyControls(lock->body, Q(key)))
						{
							const QPointer<QWidget> wp(w);
							if (!lock->cachedControls.contains(wp)) lock->cachedControls << wp;
						}
				}
				for (const QPointer<QWidget>& wp : lock->cachedControls)
				{
					QWidget* w = wp.data();
					if (!w) continue;
					const bool origHeld = !state->vpvOn && w->property("vpvOrigDisabled").toBool();
					if (locked && !w->property("vpvLocked").toBool())
					{
						w->setProperty("vpvLocked", true);
						w->setProperty("vpvLockTip", origHeld ? w->property("vpvOrigToolTip").toString() : w->toolTip());
						w->setProperty("derivedSetting", true);   // Config's profile reload keeps it greyed
						w->setEnabled(false);
						if (!origHeld) w->setToolTip(why);
					}
					else if (locked)
					{
						w->setEnabled(false);
						if (!origHeld) w->setToolTip(why);
					}
					else if (!locked && w->property("vpvLocked").toBool())
					{
						w->setProperty("vpvLocked", false);
						w->setProperty("derivedSetting", false);
						const bool ownActive = !w->property("vpvResetForKey").isValid() ||
							!state->Own(w->property("vpvResetForKey").toString().toStdString()).empty();
						w->setEnabled(state->vpvOn && ownActive);
						if (!origHeld) w->setToolTip(w->property("vpvLockTip").toString());
					}
				}
			}
		}

		// Is the master reading Custom (its values differ from what it sets)?
		bool MasterIsCustom(const std::shared_ptr<State>& state, const std::shared_ptr<LockState>& lock, const Unit* /*unit*/)
		{
			switch (lock->spec.kind)
			{
			case LockKind::Slider:
			{
				if (!lock->masterLabelCached && state->root)
				{
					lock->masterLabelCached = true;
					const QString name = QStringLiteral("config.vprenderer.") + Q(lock->spec.masterKey);
					lock->masterLabel = !state->rootIndex.Empty()
						? state->rootIndex.FindFirst<QLabel>(state->root, name)
						: state->root->findChild<QLabel*>(name);
				}
				return lock->masterLabel && lock->masterLabel->text().startsWith(QStringLiteral("Custom"));
			}
			case LockKind::Defaults:
				for (const QString& key : lock->keys)
				{
					const std::string own = state->Get(key.toStdString());
					if (!own.empty() && !(lock->spec.fallback && SameValue(own, lock->spec.fallback))) return true;
				}
				return false;
			default:
				return false;
			}
		}

		// Unticking Custom puts back the master's values.
		void BackToMaster(const std::shared_ptr<State>& state, const std::shared_ptr<LockState>& lock, const Unit* /*unit*/)
		{
			switch (lock->spec.kind)
			{
			case LockKind::Slider:
				if (auto* reset = state->root->findChild<QPushButton*>(QStringLiteral("config.vprenderer.") + Q(lock->spec.resetKey)))
					reset->click();
				break;
			case LockKind::Defaults:
			{
				// Written explicitly (e.g. every fix "on"): a cleared key in a named profile would inherit the
				// default profile's value instead.
				std::vector<std::pair<std::string, std::string>> writes;
				for (const QString& key : lock->keys)
					writes.emplace_back(key.toStdString(), lock->spec.fallback ? std::string(lock->spec.fallback) : std::string());
				state->Write(writes);
				break;
			}
			default: break;
			}
		}

		// Puts a (still empty) "Set by" line under the row of `field` and lists it for the refresher.
		void AddFieldNote(const std::shared_ptr<State>& state, QWidget* field, const QString& key, const std::shared_ptr<LockState>& lock)
		{
			auto* form = field && field->parentWidget() ? qobject_cast<QFormLayout*>(field->parentWidget()->layout()) : nullptr;
			if (!form) return;
			int row = -1;
			QFormLayout::ItemRole role;
			form->getWidgetPosition(field, &row, &role);
			if (row < 0) return;
			auto* label = new QLabel;
			label->setObjectName(ObjectName(QStringLiteral("setby.line.") + key));   // two segments: never mistaken for a "vpv.<unit>.<key>" control
			label->setWordWrap(true);
			if (auto* filter = LazySelectableFilter())
				label->installEventFilter(filter);
			label->setProperty("vpvSetBy", true);
			label->setToolTip(QStringLiteral("Where this value comes from: the Original pathway, a master above it (a slider "
				"or a feature switch), a profile rule, your own entry in this profile, the default profile, or VP's built-in default."));
			label->setVisible(false);
			form->insertRow(row + 1, label);
			if (state->rowFollower) state->rowFollower->Track(field, label);
			state->fieldNotes.push_back({ key, field, label, lock });
		}

		// The plain name of the profile on screen ("vprenderer.Cinema" -> "Cinema").
		QString PlainProfileName(const std::shared_ptr<State>& state)
		{
			QString name = state->profile;
			if (name.startsWith(kDefaultProfile + QLatin1Char('.'), Qt::CaseInsensitive)) name = name.mid(kDefaultProfile.size() + 1);
			return name;
		}

		// Fills every setting's "Set by" line from where its value comes from now (VpvSetBy.h).
		void RefreshFieldNotes(const std::shared_ptr<State>& state)
		{
			const Table& table = TierTable();
			const bool defaultOnScreen = state->profile.compare(state->defaultProfile, Qt::CaseInsensitive) == 0;
			const QString rule = !defaultOnScreen && state->host.value ? state->host.value(state->profile, QStringLiteral("when")).trimmed() : QString();
			for (const FieldNote& note : state->fieldNotes)
			{
				if (!note.label) continue;
				const std::string key = note.key.toStdString();
				SetByQuery q;
				q.originalPathway = !state->vpvOn;
				q.key = key;
				q.ownValue = state->Own(key);
				q.defaultProfileOnScreen = defaultOnScreen;
				if (!defaultOnScreen && state->host.value)
					q.inheritedValue = state->host.value(state->defaultProfile, note.key).trimmed().toStdString();
				q.profileName = PlainProfileName(state).toStdString();
				q.profileRule = rule.toStdString();
				q.builtInDefault = table.Default(key);
				if (q.builtInDefault.empty())
				{
					QString def;
					if (Vpv::VpvRenderingDefault(note.key, def) && !def.isEmpty())
						q.builtInDefault = def.toStdString();
				}
				q.effectiveValue = state->Get(key);
				if (const auto lock = note.lock.lock())
					if (lock->locked)
					{
						q.master = lock->master.toStdString();
						q.notUsedBecause = lock->unusedBecause.toStdString();
					}
				const SetByResult result = SetBy(q);
				const QString newText = QString::fromStdString(result.text);
				if (note.label->text() != newText)
					note.label->setText(newText);
				const int srcVal = static_cast<int>(result.source);
				if (note.label->property("vpvSource").toInt() != srcVal || !note.label->property("vpvSource").isValid())
					note.label->setProperty("vpvSource", srcVal);
				const bool wantVis = note.field && !note.field->isHidden();
				if (note.label->isVisibleTo(note.label->parentWidget()) != wantVis)
					note.label->setVisible(wantVis);
			}
		}

		// Fills one card from the organisation table: toggles of `unit` (null on the retirement tab),
		// upstream rows and sections moved here, rows hidden, notes; then its lock.
		void FillCard(const std::shared_ptr<State>& state, const Unit* unit, const QString& unitId, const Card& spec,
			CardBox& card, std::set<std::string>& placedToggles, QWidget* scope = nullptr)
		{
			const Table& table = TierTable();
			auto lock = std::make_shared<LockState>();
			lock->spec = spec.lock;
			lock->unitId = unitId;
			lock->onMain = !spec.advanced;
			lock->body = card.body;
			if (spec.lock.kind != LockKind::None)
			{
				lock->note = Help(QString());
				lock->note->setProperty("help", true);
				lock->note->setProperty("vpvLockControl", true);
				lock->note->setObjectName(spec.lock.kind == LockKind::ReplacedBy
					? ObjectName(unitId + QLatin1Char('.') + Q(spec.id) + QStringLiteral(".replaced_note"))
					: (card.frame->objectName() + QStringLiteral(".lock")));
				card.Add(lock->note);
				if (spec.lock.kind != LockKind::Feature && spec.lock.kind != LockKind::ReplacedBy)
				{
					lock->custom = new QCheckBox(QStringLiteral("Custom (change these by hand)"));
					lock->custom->setObjectName(card.frame->objectName() + QStringLiteral(".custom"));
					lock->custom->setProperty("vpvLockControl", true);
					lock->custom->setToolTip(QStringLiteral("Off: the values %1 sets (greyed). On: edit them; the master then "
						"reads Custom. Unticking puts the master's values back.").arg(Q(spec.lock.master)));
					card.Add(lock->custom);
				}
			}
			auto itemLock = [&](const char* itemKey) -> std::shared_ptr<LockState>
			{
				if (spec.lock.kind == LockKind::None) return nullptr;
				if (spec.lock.lockKeys.empty()) return lock;
				for (const char* lk : spec.lock.lockKeys)
					if (std::string(lk) == itemKey) return lock;
				return nullptr;
			};
			int sections = 0;
			for (const CardItem& item : spec.items) sections += item.kind == ItemKind::Section ? 1 : 0;
			for (const CardItem& item : spec.items)
			{
				const QString id = Q(item.id);
				switch (item.kind)
				{
				case ItemKind::Toggle:
				{
					const Toggle* t = unit ? FindToggle(*unit, item.id) : nullptr;
					if (!t) { state->missing << QStringLiteral("toggle %1 (%2)").arg(id, unitId); break; }
					placedToggles.insert(t->key);
					// Owner: retirement candidates only on the Proposed retirement tab.
					if (table.FindRetirement(t->key, "vprenderer")) break;
					DetachStagedDuplicate(state, id);
					AddToggleRow(state, unitId, *t, card.Form());
					AddFieldNote(state, card.body->findChild<QComboBox*>(ObjectName(unitId + QLatin1Char('.') + Q(t->key))), Q(t->key), itemLock(t->key));
					break;
				}
				case ItemKind::Row:
				{
					// On the Rendering page, or in a section an earlier card already moved here.
					QList<QWidget*> fields = RowFields(state->host.upstreamRoot, id, &state->upstreamIndex);
					if (fields.isEmpty()) fields = RowFields(state->root, id, &state->upstreamIndex);
					bool moved = false;
					for (QWidget* f : fields) moved = MoveRow(f, card.Form()) || moved;
					if (!moved) state->missing << QStringLiteral("row %1").arg(id);
					else
					{
						QWidget* noteField = fields.front();
						for (QWidget* f : fields)
							if (!f->isHidden()) { noteField = f; break; }
						MarkGpuCostForKey(card.Form(), noteField, item.id);
						AddFieldNote(state, noteField, id, itemLock(item.id));
						{
							auto connectCostRefresh = [&](QWidget* w)
							{
								if (auto* combo = qobject_cast<QComboBox*>(w))
									QObject::connect(combo, qOverload<int>(&QComboBox::currentIndexChanged), combo,
										[state](int) { if (!state->refreshing) state->RefreshAll(); });
								else if (auto* edit = qobject_cast<QLineEdit*>(w))
									QObject::connect(edit, &QLineEdit::textChanged, edit,
										[state](const QString&) { if (!state->refreshing) state->RefreshAll(); });
								else if (auto* box = qobject_cast<QCheckBox*>(w))
									QObject::connect(box, &QCheckBox::toggled, box,
										[state](bool) { if (!state->refreshing) state->RefreshAll(); });
							};
							for (QWidget* f : fields)
							{
								connectCostRefresh(f);
								for (QWidget* child : f->findChildren<QWidget*>())
									connectCostRefresh(child);
							}
						}
					}
					lock->keys << id;
					break;
				}
				case ItemKind::Section:
					if (!MoveSection(state->host.upstreamRoot, id, card, !spec.collapsed && sections == 1, &state->upstreamIndex))
						state->missing << QStringLiteral("section %1").arg(id);
					break;
				case ItemKind::Elsewhere:
					placedToggles.insert(item.id);
					break;
				case ItemKind::Text:
				{
					const TextRowSpec* textSpec = FindTextRow(item.id);
					if (!textSpec) { state->missing << QStringLiteral("text %1 (%2)").arg(id, unitId); break; }
					DetachStagedDuplicate(state, id);
					QWidget* rowField = AddTextRow(state, unitId, *textSpec, card.Form());
					AddFieldNote(state, rowField, id, itemLock(item.id));
					lock->keys << id;
					break;
				}
				case ItemKind::Number:
				{
					const NumberRowSpec* numSpec = FindNumberRow(item.id);
					if (!numSpec) { state->missing << QStringLiteral("number %1 (%2)").arg(id, unitId); break; }
					DetachStagedDuplicate(state, id);
					QWidget* rowField = AddNumberRow(state, unitId, *numSpec, card.Form());
					AddFieldNote(state, rowField, id, itemLock(item.id));
					lock->keys << id;
					break;
				}
				case ItemKind::Hide:
					state->hidden << id;
					break;
				case ItemKind::Note:
				{
					if (id == QStringLiteral("@appearance_status"))
					{
						// CF-1 CAM-4: the live state of the appearance setting, OFF included (never silent).
						auto* status = Help(QString());
						status->setObjectName(ObjectName(unitId + QStringLiteral(".appearance.status")));
						status->setProperty("help", true);
						card.Add(status);
						state->refreshers.push_back([status](const std::shared_ptr<State>& state)
						{
							const auto on = [&state](const char* k) { return SameValue(state->Get(k), "on"); };
							const bool appOn = on("appearance");
							const bool appActive = IsAppearanceActive(state);
							if (appOn && !appActive)
							{
								if (!state->vpvOn)
									status->setText(QStringLiteral("appearance: off (Original pathway)"));
								else if (CalibrationLutHost::ContainsSlotToken(PipelineSlotsOff(state), "colour.appearance"))
									status->setText(QStringLiteral("appearance on, but colour.appearance is switched off in pipeline_slots_off (inactive; replaces nothing)"));
								else
									status->setText(QStringLiteral("appearance on at strength 0 (inactive: identity; replaces nothing)"));
								return;
							}
							status->setText(QString::fromStdString(AppearanceStatus::ConfigLine(
								appOn, on("appearance_screen_white_measured"))));
						});
						break;
					}
					auto* note = Help(id);
					note->setProperty("help", true);
					card.Add(note);
					break;
				}
				}
			}
			// Draft card: reserved, not wired in renderer, not a live control (SLICE7-M-01: repeat_render_reuse is now live under output_reuse).
			if (spec.id && std::string(spec.id) == "draft")
			{
				card.body->setEnabled(false);
				card.body->setToolTip(QStringLiteral("Draft, no effect yet: reserved switch, not yet wired in the renderer."));
			}
			if (spec.lock.kind == LockKind::None) return;
			if (lock->custom)
				QObject::connect(lock->custom, &QCheckBox::toggled, lock->custom, [state, lock, unit](bool on)
				{
					if (state->refreshing) return;
					if (!on) BackToMaster(state, lock, unit);
					ApplyLock(state, lock);
					state->RefreshAll();
				});
			// A feature's tuning follows its switch as soon as it changes (also through its upstream control).
			if (spec.lock.kind == LockKind::Feature || spec.lock.kind == LockKind::ReplacedBy)
			{
				QList<QComboBox*> connected;
				QStringList watchKeys = Q(spec.lock.masterKey).split(QLatin1Char('|'), Qt::SkipEmptyParts);
				if (spec.lock.replacedByKey && *spec.lock.replacedByKey)
					watchKeys << Q(spec.lock.replacedByKey);
				for (const QString& masterKey : watchKeys)
				{
					const QString masterName = QStringLiteral("config.vprenderer.") + masterKey.trimmed();
					for (QWidget* root : { state->host.upstreamRoot, state->root, scope, static_cast<QWidget*>(card.frame) })
					{
						QComboBox* master = nullptr;
						if (root && root != card.frame && root != scope && !state->upstreamIndex.Empty())
							master = state->upstreamIndex.FindFirst<QComboBox>(root, masterName);
						else if (root)
							master = root->findChild<QComboBox*>(masterName);
						if (master && !connected.contains(master))
						{
							connected << master;
							QObject::connect(master, qOverload<int>(&QComboBox::currentIndexChanged), card.body, [state, lock](int)
							{
								ApplyLock(state, lock);
							});
						}
					}
				}
			}
			const bool gatedByMotionEngine = (unitId == QStringLiteral("motion") && spec.id && std::string(spec.id) == "fast_objects");
			auto motionControlsCached = std::make_shared<bool>(false);
			auto motionOwnControls = std::make_shared<QList<QPointer<QWidget>>>();
			state->refreshers.push_back([lock, unit, gatedByMotionEngine, motionControlsCached, motionOwnControls](const std::shared_ptr<State>& state)
			{
				// Custom follows the values: on a profile (re)load both ways (ticked when they differ from the
				// master's, unticked when they sit exactly on it); otherwise it only ticks itself, so a box the
				// user just ticked is not taken away.
				if (lock->custom)
				{
					const bool custom = MasterIsCustom(state, lock, unit);
					if (state->reloading ? custom != lock->custom->isChecked() : (custom && !lock->custom->isChecked()))
					{
						const QSignalBlocker blocker(lock->custom);
						lock->custom->setChecked(custom);
					}
				}
				ApplyLock(state, lock);
				if (gatedByMotionEngine)
				{
					if (!*motionControlsCached)
					{
						*motionControlsCached = true;
						for (QWidget* w : KeyControls(lock->body, QStringLiteral("fast_objects")))
						{
							const QPointer<QWidget> wp(w);
							if (!motionOwnControls->contains(wp)) *motionOwnControls << wp;
						}
					}
					std::string vd = state->Get("vector_demand");
					if (vd.empty()) vd = TierTable().Default("vector_demand");
					const bool motionOff = SameValue(vd, "off");
					// F23: fast objects require both the motion engine and the camera model to be enabled
					// (preserving the F22 hold on camera_fit defaults).
					const bool cameraModelOn = state->host.value &&
						state->host.value(QStringLiteral("vpv.camera"), QStringLiteral("camera_model")).trimmed()
							.compare(QStringLiteral("on"), Qt::CaseInsensitive) == 0;
					const bool lockFastObj = motionOff || !cameraModelOn;
					const QString why = motionOff
						? QStringLiteral("Used only when the motion engine is on.")
						: QStringLiteral("Needs the camera model enabled first ([vpv.camera] camera_model = on).");
					auto setLocked = [&](QWidget* w, bool shouldLock)
					{
						if (!w) return;
						const bool origHeld = !state->vpvOn && w->property("vpvOrigDisabled").toBool();
						if (shouldLock && !w->property("vpvLocked").toBool())
						{
							w->setProperty("vpvLocked", true);
							w->setProperty("vpvLockTip", origHeld ? w->property("vpvOrigToolTip").toString() : w->toolTip());
							w->setProperty("derivedSetting", true);
							w->setEnabled(false);
							if (!origHeld) w->setToolTip(why);
						}
						else if (shouldLock)
						{
							w->setEnabled(false);
							if (!origHeld) w->setToolTip(why);
						}
						else if (!shouldLock && w->property("vpvLocked").toBool())
						{
							w->setProperty("vpvLocked", false);
							w->setProperty("derivedSetting", false);
							const bool ownActive = !w->property("vpvResetForKey").isValid() ||
								!state->Own(w->property("vpvResetForKey").toString().toStdString()).empty();
							w->setEnabled(state->vpvOn && ownActive);
							if (!origHeld) w->setToolTip(w->property("vpvLockTip").toString());
						}
					};
					for (const QPointer<QWidget>& wp : *motionOwnControls)
						setLocked(wp.data(), lockFastObj);
					if (lockFastObj)
					{
						for (const QPointer<QWidget>& wp : lock->cachedControls)
							setLocked(wp.data(), true);
						lock->locked = true;
						lock->unusedBecause = motionOff ? QStringLiteral("the motion engine is off") : QStringLiteral("the camera model is off");
						if (lock->note)
						{
							lock->note->setText(why);
							lock->note->setVisible(true);
						}
					}
				}
			});
		}

		QWidget* NewSubPage(const QString& objectName, const QString& title, QVBoxLayout** layout)
		{
			auto* page = new QWidget;
			page->setObjectName(objectName);
			page->setProperty("vpvTabTitle", title);
			*layout = new QVBoxLayout(page);
			(*layout)->setContentsMargins(4, 8, 4, 4);
			(*layout)->setSpacing(10);
			return page;
		}

		void SetGreyReason(QWidget* w, const QString& reason);   // defined below
		void ApplyF106OverrideNotices(const std::shared_ptr<State>& state, bool vpvOn,
			const WidgetNameIndex* upstreamIdx, const WidgetNameIndex* rootIdx);   // defined below

		// Camera K3 (docs 61 section 3.1): everyday preview toggle on Motion > Main (default off).
		// All 18 developer diagnostic switches live in Developer > Pipeline & Diagnostics (MakeCameraDebugCard)
		// and stay synchronised through state->RefreshAll().
		CardBox MakeCameraPreviewCard(const std::shared_ptr<State>& state, QVBoxLayout* parentLayout = nullptr)
		{
			const QString camSection = QStringLiteral("vpv.camera");
			CardBox card = MakeCard(ObjectName(QStringLiteral("motion.card.camera")),
				QStringLiteral("Global Camera Model (Experimental \u2014 Default Off)"),
				QStringLiteral("Experimental: fits one global camera motion per source frame pair. Off by default and off on the Original pathway."),
				false);
			if (parentLayout) parentLayout->addWidget(card.frame);

			auto* model = new QCheckBox(QStringLiteral("Camera model"));
			model->setObjectName(ObjectName(QStringLiteral("camera.camera_model")));
			model->setToolTip(QStringLiteral("Experimental (default off). Key camera_model (section [vpv.camera]). Fits one camera motion per source frame pair "
				"for camera-guided motion steps. Needs Camera link = Report in Developer > Pipeline & Diagnostics ([vpv.skeleton] camera_link = report) to attach."));
			card.Form()->addRow(QStringLiteral("Camera model"), model);

			auto* previewNote = Help(QStringLiteral(
				"Experimental feature (default off). Follows the motion engine: when the motion engine is off, the camera model is off. "
				"Developer switches and diagnostics live in Developer > Pipeline & Diagnostics (enable \"Show developer tools\" above)."));
			previewNote->setProperty("help", true);
			card.Add(previewNote);

			// W23-CFG-H3: surface inline guidance whenever camera_model = on while [vpv.skeleton] camera_link is off.
			auto* linkWarn = Help(QStringLiteral(
				"Camera link is currently off ([vpv.skeleton] camera_link = off), so the camera fit will stay detached. "
				"Enable Camera link = Report in Developer > Pipeline & Diagnostics to attach it."));
			linkWarn->setObjectName(ObjectName(QStringLiteral("camera.camera_link_warning")));
			linkWarn->setVisible(false);
			card.Add(linkWarn);

			QObject::connect(model, &QCheckBox::toggled, model, [state, camSection](bool on)
			{
				if (state->refreshing || !state->host.setValue) return;
				state->host.setValue(camSection, QStringLiteral("camera_model"), on ? QStringLiteral("on") : QString());
				state->RefreshAll();   // the dependants in Developer > Camera diagnostics grey or un-grey at once
			});

			state->refreshers.push_back([model, linkWarn, camSection](const std::shared_ptr<State>& state)
			{
				const auto get = [&](const QString& section, const QString& key)
				{
					return state->host.value ? state->host.value(section, key).trimmed() : QString();
				};
				const auto isOn = [](const QString& v) { return v.compare(QStringLiteral("on"), Qt::CaseInsensitive) == 0; };
				const bool original = !state->vpvOn;   // W23-CFG-L2
				std::string vd = state->Get("vector_demand");
				if (vd.empty()) vd = TierTable().Default("vector_demand");
				const bool motionOff = SameValue(vd, "off");
				const bool modelOn = isOn(get(camSection, QStringLiteral("camera_model")));
				const bool linkOn = get(QStringLiteral("vpv.skeleton"), QStringLiteral("camera_link")).compare(QStringLiteral("report"), Qt::CaseInsensitive) == 0;
				const QString originalReason = QStringLiteral("Greyed: the Original pathway is on (VP's additions are off).");
				const QString motionOffReason = QStringLiteral("Used only when the motion engine is on.");
				const QSignalBlocker blocker(model);
				model->setChecked(modelOn);
				model->setEnabled(!original && !motionOff);
				SetGreyReason(model, original ? originalReason : motionOff ? motionOffReason : QString());
				linkWarn->setVisible(!original && !motionOff && modelOn && !linkOn);
			});
			return card;
		}

		// Camera K3 developer diagnostics card on Developer > Pipeline & Diagnostics: hosts the 18 [vpv.camera]
		// debug switches + status readout, greyed while Camera model (Motion > Main) or VP-V pathway is off.
		CardBox MakeCameraDebugCard(const std::shared_ptr<State>& state, QVBoxLayout* parentLayout = nullptr)
		{
			struct Box { const char* key; const char* label; const char* tip; bool unwired; };
			static const Box kBoxes[] = {
				{ "camera_labels_gpu", "Compute the labels on the GPU", "Key camera_labels_gpu. The per-block camera / object labels are computed on the GPU instead of uploaded from the fit.", false },
				{ "camera_meas_model_global", "Measurement: the model as the global candidate", "Key camera_meas_model_global. The camera model replaces the separate global search (D1).", false },
				{ "camera_meas_guided_candidate", "Measurement: the model's prediction as a candidate", "Key camera_meas_guided_candidate. Adds the model's per-block prediction to the candidates only.", false },
				{ "camera_meas_narrow_window", "Measurement: narrow the search around the prediction", "Key camera_meas_narrow_window. Camera blocks are searched in a small window around the prediction; a failed check searches in full.", false },
				{ "camera_meas_e1_skip", "Measurement: skip the second sweep where the model agrees", "Key camera_meas_e1_skip.", false },
				{ "camera_meas_static_gate", "Measurement: static blocks from the model", "Key camera_meas_static_gate. Zero motion with high confidence is taken from the model.", false },
				{ "camera_meas_cut_skip", "Measurement: no search across a cut", "Key camera_meas_cut_skip.", false },
				{ "camera_meas_fade_normalised", "Measurement: gain-corrected cost in a fade", "Key camera_meas_fade_normalised.", false },
				{ "camera_meas_flash_bridge", "Measurement: bridge a flash frame", "Key camera_meas_flash_bridge.", false },
				{ "camera_meas_temporal_seed", "Measurement: seed from the previous vector", "Key camera_meas_temporal_seed.", false },
				{ "camera_meas_tiny_mover_roi", "Measurement: finer grid for tiny movers", "Key camera_meas_tiny_mover_roi.", false },
				// SLICE7-H-01: downstream consumers for these 5 switches are not yet wired; keep disabled in UI.
				{ "camera_use_grain", "Use in the grain map (not yet wired)", "Key camera_use_grain. Not yet wired in downstream modules (disabled).", true },
				{ "camera_use_detail", "Use in the detail steps (not yet wired)", "Key camera_use_detail. Not yet wired in downstream modules (disabled).", true },
				{ "camera_use_dither", "Use in the dither vectors (not yet wired)", "Key camera_use_dither. Not yet wired in downstream modules (disabled).", true },
				{ "camera_use_deband", "Use in the debander (not yet wired)", "Key camera_use_deband. Not yet wired in downstream modules (disabled).", true },
				{ "camera_use_filler", "Use in the occlusion filler (not yet wired)", "Key camera_use_filler. Not yet wired in downstream modules (disabled).", true },
				{ "camera_use_dejudder", "Use in the de-judder", "Key camera_use_dejudder.", false },
				{ "camera_use_drive", "Use in Dynamic Drive (pan damping)", "Key camera_use_drive. Enables P7 camera pan-energy damping in LED Dynamic Drive (default off).", false },
				{ "camera_fit_water_exclude", "Fit: leave out water blocks",
					"Key camera_fit_water_exclude. Water-like blocks are left out of the camera fit. Default on when Camera model is on (set off explicitly to disable).", false },
				{ "camera_fit_dyn_texture", "Fit: dynamic-texture veto",
					"Key camera_fit_dyn_texture. A water-like whole-frame field is never a usable camera. Default on when Camera model is on (set off explicitly to disable).", false },
				{ "camera_fit_static_camera", "Fit: static-camera hypothesis",
					"Key camera_fit_static_camera. A static background that explains the picture border better demotes the fit. Default off.", false },
			};
			const QString camSection = QStringLiteral("vpv.camera");
			CardBox card = MakeCard(ObjectName(QStringLiteral("developer.card.camera_debug")), QStringLiteral("Camera diagnostics (experimental, developer)"),
				QStringLiteral("Experimental diagnostics and per-stage switches for the global camera model (enable Camera model on Motion > Main first). "
					"Everything is off by default and the Original pathway keeps it off. The switches act only while Camera model is on."), true);
			if (parentLayout) parentLayout->addWidget(card.frame);

			auto* overlay = new QComboBox;
			overlay->setObjectName(ObjectName(QStringLiteral("camera.camera_model_overlay")));
			overlay->addItem(QStringLiteral("Off (default)"), QString());
			overlay->addItem(QStringLiteral("Labels (camera / object / untrusted)"), QStringLiteral("labels"));
			overlay->addItem(QStringLiteral("Residual magnitude"), QStringLiteral("residual"));
			overlay->addItem(QStringLiteral("Model vectors"), QStringLiteral("vectors"));
			overlay->setToolTip(QStringLiteral("Key camera_model_overlay. A diagnostic overlay; never a default. It cannot draw yet: a "
				"request is shown under Fallbacks engaged."));
			card.Form()->addRow(QStringLiteral("Diagnostic overlay"), overlay);

			std::vector<QCheckBox*> boxes;
			for (const Box& b : kBoxes)
			{
				auto* box = new QCheckBox;
				box->setObjectName(ObjectName(QStringLiteral("camera.") + QString::fromLatin1(b.key)));
				box->setToolTip(QString::fromLatin1(b.tip));
				boxes.push_back(box);
				card.Form()->addRow(QString::fromLatin1(b.label), box);
			}

			auto* status = Help(QStringLiteral("Status: the camera model's state is the 'camera:' line of the Ctrl+I overlay, the "
				"Fallbacks engaged list here (camera_model, camera_model_overlay, camera_settings, camera_dump) and the Ctrl+Alt+D section."));
			status->setObjectName(ObjectName(QStringLiteral("camera.status")));
			card.Add(status);

			// F143 / F176: write explicit "off" (matching expert.camera_ahead_fit) so unticking always disables,
			// including profile-defaulted fit switches (camera_fit_water_exclude, camera_fit_dyn_texture).
			const auto write = [state, camSection](const QString& key, const QString& value)
			{
				if (state->refreshing || !state->host.setValue) return;
				state->host.setValue(camSection, key, value);
			};
			QObject::connect(overlay, qOverload<int>(&QComboBox::currentIndexChanged), overlay, [write, overlay](int i)
			{
				if (i >= 0) write(QStringLiteral("camera_model_overlay"), overlay->itemData(i).toString());
			});
			for (size_t i = 0; i < boxes.size(); ++i)
			{
				const QString key = QString::fromLatin1(kBoxes[i].key);
				QObject::connect(boxes[i], &QCheckBox::toggled, boxes[i], [write, key](bool on)
				{
					write(key, on ? QStringLiteral("on") : QStringLiteral("off"));
				});
			}

			state->refreshers.push_back([overlay, boxes, camSection](const std::shared_ptr<State>& state)
			{
				const auto get = [&](const QString& section, const QString& key)
				{
					return state->host.value ? state->host.value(section, key).trimmed() : QString();
				};
				const auto isOn = [](const QString& v) { return v.compare(QStringLiteral("on"), Qt::CaseInsensitive) == 0; };
				const bool original = !state->vpvOn;   // W23-CFG-L2
				std::string vd = state->Get("vector_demand");
				if (vd.empty()) vd = TierTable().Default("vector_demand");
				const bool motionOff = SameValue(vd, "off");
				const bool modelOn = isOn(get(camSection, QStringLiteral("camera_model")));
				const QString originalReason = QStringLiteral("Greyed: the Original pathway is on (VP's additions are off).");
				const QString motionOffReason = QStringLiteral("Greyed: used only when the motion engine is on (the stored value is kept).");
				const QString modelReason = QStringLiteral("Greyed: used only when Camera model is on (the stored value is kept).");
				const bool enabled = !original && !motionOff && modelOn;
				const QString reason = original ? originalReason : motionOff ? motionOffReason : !modelOn ? modelReason : QString();
				{
					const QSignalBlocker blocker(overlay);
					const QString value = get(camSection, QStringLiteral("camera_model_overlay")).toLower();
					int index = 0;
					for (int i = 0; i < overlay->count(); ++i)
						if (overlay->itemData(i).toString() == value) index = i;
					overlay->setCurrentIndex(index);
					overlay->setEnabled(enabled);
					SetGreyReason(overlay, reason);
				}
				const int prefix = ObjectName(QStringLiteral("camera.")).size();
				const QString unwiredReason = QStringLiteral("Greyed: not yet wired in downstream modules.");
				for (size_t i = 0; i < boxes.size(); ++i)
				{
					QCheckBox* box = boxes[i];
					const QSignalBlocker blocker(box);
					// F143 / F176: show the running value; camera_fit_water_exclude and camera_fit_dyn_texture
					// default ON via CameraSettings::ActiveProfileFit() when not explicitly set to "off".
					const QString key = box->objectName().mid(prefix);
					const QString val = get(camSection, key);
					const bool defaultOn =
						key == QStringLiteral("camera_fit_water_exclude") ||
						key == QStringLiteral("camera_fit_dyn_texture");
					const bool isOff = val.compare(QStringLiteral("off"), Qt::CaseInsensitive) == 0;
					box->setChecked(isOn(val) ? true : isOff ? false : defaultOn);
					if (kBoxes[i].unwired)
					{
						box->setEnabled(false);
						SetGreyReason(box, unwiredReason);
					}
					else
					{
						box->setEnabled(enabled);
						SetGreyReason(box, reason);
					}
				}
			});
			return card;
		}

		void PopulateUnitPage(const std::shared_ptr<State>& state, const Unit& unit, QTabWidget* tabs)
		{
			const Table& table = TierTable();
			const QString unitId = Q(unit.id);
			QWidget* page = NewTabPage(Q(unit.name));
			page->setObjectName(ObjectName(unitId));
			state->vpvOnlyTabs.push_back(page);
			tabs->addTab(page, Q(unit.name));
			tabs->setTabToolTip(tabs->count() - 1, Q(unit.summary));
			auto* outer = new QVBoxLayout(page);
			outer->setSpacing(8);
			auto* summary = Help(Q(unit.summary));
			outer->addWidget(summary);
			auto* sub = new QTabWidget;
			sub->setObjectName(ObjectName(unitId + QStringLiteral(".pages")));
			sub->setProperty("vpvSubTabs", true);
			sub->setDocumentMode(true);
			outer->addWidget(sub);
			QVBoxLayout* layout = nullptr;
			QVBoxLayout* advanced = nullptr;
			QWidget* mainPage = NewSubPage(ObjectName(unitId + QStringLiteral(".main")), Q(unit.name), &layout);
			QWidget* advancedPage = NewSubPage(ObjectName(unitId + QStringLiteral(".advanced")), Q(unit.name), &advanced);
			sub->addTab(mainPage, QStringLiteral("Main"));
			sub->addTab(advancedPage, QStringLiteral("Advanced"));
			sub->setTabToolTip(0, QStringLiteral("%1 settings with GPU cost marks (+/++/+++); start here.").arg(Q(unit.name)));
			sub->setTabToolTip(1, QStringLiteral("What the controls on Main set (greyed until you tick Custom), and tuning used only "
				"while its feature is on. Normal viewing never needs it."));
			auto* advancedIntro = Help(QStringLiteral("Settings set by the controls on Main (greyed, \"Set by ...\", until you tick "
				"Custom), and tuning used only while its feature is on."));
			advancedIntro->setProperty("help", true);
			advanced->addWidget(advancedIntro);

			// Host-provided unit cards (VpvScalingRows.h, VpvQueueRows.h, VpvGeneralPageCards.cpp) fetched once.
			const std::vector<UnitCard> extraCards = state->host.unitCards ? state->host.unitCards(unitId) : std::vector<UnitCard>{};
			std::vector<bool> extraPlaced(extraCards.size(), false);
			auto addExtraCard = [&](size_t idx)
			{
				if (idx >= extraCards.size() || extraPlaced[idx]) return;
				extraPlaced[idx] = true;
				const UnitCard& extra = extraCards[idx];
				if (!extra.body) return;
				CardBox card = MakeCard(ObjectName(unitId + QStringLiteral(".card.") + extra.id), extra.title, extra.help, extra.advanced);
				(extra.advanced ? advanced : layout)->addWidget(card.frame);
				card.Add(extra.body);
				state->upstreamIndex.AddSubtree(extra.body);
			};

			QComboBox* ditherNeed = nullptr;
			const QString vpvSec = Q(table.section);
			auto buildDitherNeedCard = [&]()
			{
				// dither_need (output.dither, default off): global [vpv] setting grouped with the dither cards on Output > Main.
				CardBox ditherNeedCard = MakeCard(ObjectName(QStringLiteral("output.card.dither_need")),
					QStringLiteral("Adaptive dither where banding shows"),
					QStringLiteral("Applies to all profiles."), false);
				layout->addWidget(ditherNeedCard.frame);
				auto* combo = new QComboBox;
				ditherNeed = combo;
				combo->setObjectName(ObjectName(QStringLiteral("expert.dither_need")));
				combo->addItem(QStringLiteral("Off (default)"), QString());
				combo->addItem(QStringLiteral("Auto"), QStringLiteral("auto"));
				combo->setProperty("effectiveValue", QStringLiteral("off"));
				combo->setToolTip(QStringLiteral("Key dither_need ([vpv]). Adds sigma-delta amplitude only in blocks where a link step "
					"would be visible, from the source quality and the light level; judged by its own link-noise limit. A missing or "
					"stale input is shown under 'engaged' and the amplitude stays as today. Off = today's picture exactly."));
				ditherNeedCard.Form()->addRow(QStringLiteral("Dither where needed"), combo);
				QObject::connect(combo, qOverload<int>(&QComboBox::currentIndexChanged), combo, [state, combo, vpvSec](int i)
				{
					if (state->refreshing || i < 0) return;
					const QString selected = combo->itemData(i).toString();
					combo->setProperty("effectiveValue", selected.isEmpty() ? QStringLiteral("off") : selected);
					if (!state->host.setValue) return;
					state->host.setValue(vpvSec, QStringLiteral("dither_need"), selected);
				});
			};

			// 1. The unit's cards (VpvOrganisation.h): Main, then Advanced, in table order.
			std::set<std::string> placed;
			for (const Card& spec : Organisation())
			{
				if (unitId != Q(spec.unit)) continue;
				CardBox card = MakeCard(ObjectName(unitId + QStringLiteral(".card.") + Q(spec.id)), Q(spec.title), Q(spec.help), spec.collapsed);
				(spec.advanced ? advanced : layout)->addWidget(card.frame);
				FillCard(state, &unit, unitId, spec, card, placed, page);
				// Group all three dither cards together on Output > Main (Temporal dither, Adaptive dither, Dithering list).
				if (unitId == QStringLiteral("output") && spec.id && std::string(spec.id) == "dither")
				{
					buildDitherNeedCard();
					for (size_t i = 0; i < extraCards.size(); ++i)
						if (extraCards[i].id == QStringLiteral("dither_choice"))
							addExtraCard(i);
				}
			}
			// A toggle the table does not place (nothing is lost) - unless it is a retirement candidate.
			{
				bool hasOther = false;
				for (const Toggle& t : unit.toggles)
					if (!placed.count(t.key) && !table.FindRetirement(t.key, "vprenderer")) { hasOther = true; break; }
				if (hasOther)
				{
					CardBox other = MakeCard(ObjectName(unitId + QStringLiteral(".card.other")), QStringLiteral("Other settings"), QString(), false);
					layout->addWidget(other.frame);
					for (const Toggle& t : unit.toggles)
						if (!placed.count(t.key) && !table.FindRetirement(t.key, "vprenderer"))
						{
							DetachStagedDuplicate(state, Q(t.key));
							AddToggleRow(state, unitId, t, other.Form());
						}
				}
			}
			if (unit.id == std::string("input"))
			{
				CardBox delayCard = MakeCard(ObjectName(QStringLiteral("input.card.delay")), QStringLiteral("Total delay"), QString(), false);
				layout->addWidget(delayCard.frame);
				auto* delay = Help(QString());
				delay->setObjectName(ObjectName(QStringLiteral("input.delay")));
				delay->setTextFormat(Qt::RichText);
				delayCard.Add(delay);
				state->refreshers.push_back([delay](const std::shared_ptr<State>& state) { delay->setText(DelaySummary(state->host, TierTable(), state->vpvOn)); });
			}
			if (unit.id == std::string("output"))
			{
				if (!ditherNeed)
					buildDitherNeedCard();

				// calibration_lut_stage (R1, default auto): global [vpv] setting placed on Output > Advanced.
				CardBox lutStageCard = MakeCard(ObjectName(QStringLiteral("output.card.calibration_lut_stage")),
					QStringLiteral("Calibration 3D LUT placement"),
					QStringLiteral("Applies to all profiles."), false);
				advanced->addWidget(lutStageCard.frame);
				auto* lutStage = new QComboBox;
				lutStage->setObjectName(ObjectName(QStringLiteral("expert.calibration_lut_stage")));
				lutStage->addItem(QStringLiteral("Auto (VP on VP-V, libplacebo on Original)"), QStringLiteral("auto"));
				lutStage->addItem(QStringLiteral("VP"), QStringLiteral("vp"));
				lutStage->addItem(QStringLiteral("libplacebo"), QStringLiteral("libplacebo"));
				lutStage->setToolTip(QStringLiteral("Key calibration_lut_stage ([vpv]). Auto uses VP's last colour step while "
					"Dolby Vision trims or appearance run, or while Dynamic Drive measures (the LED sees target light, not LUT "
					"codes), else libplacebo. VP applies the LUT after Dynamic Drive, so LED "
					"measurement sees target light instead of projector codes (design R1)."));
				lutStageCard.Form()->addRow(QStringLiteral("Calibration LUT runs in"), lutStage);
				QObject::connect(lutStage, qOverload<int>(&QComboBox::currentIndexChanged), lutStage, [state, lutStage, vpvSec](int i)
				{
					if (state->refreshing || i < 0 || !state->host.setValue) return;
					state->host.setValue(vpvSec, QStringLiteral("calibration_lut_stage"), lutStage->itemData(i).toString());
				});

				state->refreshers.push_back([ditherNeed, lutStage, vpvSec](const std::shared_ptr<State>& state)
				{
					const auto get = [&](const char* key) { return state->host.value ? state->host.value(vpvSec, QString::fromLatin1(key)).trimmed() : QString(); };
					const bool original = !state->vpvOn;   // W23-CFG-L2
					const QString origReason = original ? QStringLiteral("Greyed: the Original pathway is on (VP's additions are off).") : QString();
					if (ditherNeed)
					{
						const QSignalBlocker blocker(ditherNeed);
						const bool isAuto = get("dither_need").compare(QStringLiteral("auto"), Qt::CaseInsensitive) == 0;
						ditherNeed->setCurrentIndex(isAuto ? 1 : 0);
						ditherNeed->setProperty("effectiveValue", isAuto ? QStringLiteral("auto") : QStringLiteral("off"));
						ditherNeed->setEnabled(!original);
						SetGreyReason(ditherNeed, origReason);
					}
					{
						const QSignalBlocker blocker(lutStage);
						const QString val = get("calibration_lut_stage");
						lutStage->setCurrentIndex(val.compare(QStringLiteral("vp"), Qt::CaseInsensitive) == 0 ? 1 :
							val.compare(QStringLiteral("libplacebo"), Qt::CaseInsensitive) == 0 ? 2 : 0);
						lutStage->setEnabled(!original);
						SetGreyReason(lutStage, origReason);
					}
					ApplyF106OverrideNotices(state, !original, &state->upstreamIndex, nullptr);
				});
			}
			// Global Camera Model preview card on Motion > Main (18 debug switches live in Developer > Pipeline & Diagnostics).
			if (unitId == QStringLiteral("motion"))
				MakeCameraPreviewCard(state, layout);
			// Remaining cards whose rows the editor built on another page (VpvScalingRows.h, VpvQueueRows.h, VpvGeneralPageCards.cpp).
			for (size_t i = 0; i < extraCards.size(); ++i)
				addExtraCard(i);
			// Pages of their own that the Config page host registered under this unit (Dynamic Drive and
			// Calibration launch from Overview > Dedicated VP-V Pages so there is no duplicate card on Output > Main).
			if (unitId != QStringLiteral("output") && state->host.subPages && state->host.openPage)
			{
				const std::vector<SubPage> subs = state->host.subPages(unitId);
				if (!subs.empty())
				{
					CardBox card = MakeCard(ObjectName(unitId + QStringLiteral(".card.subpages")), QStringLiteral("Settings pages"),
						QStringLiteral("Pages of their own that belong to this unit."), false);
					layout->addWidget(card.frame);
					for (const SubPage& sub : subs)
					{
						auto* open = new QPushButton(QStringLiteral("Open %1").arg(sub.title));
						open->setObjectName(ObjectName(unitId + QStringLiteral(".subpage.") + sub.pageName));
						open->setToolTip(sub.description);
						open->setMaximumWidth(260);
						const QString pageName = sub.pageName;
						QObject::connect(open, &QPushButton::clicked, open, [state, pageName]() { state->host.openPage(pageName); });
						card.Add(open);
					}
				}
			}
			if (unit.more && *unit.more)
			{
				// Clickable: each link opens the page it names (usability audit 2026-10-24); strictly at the bottom of Main.
				struct Link { const char* unit; const char* text; const char* nav; const char* tab; };
				static const Link kLinks[] = {
					{ "input", "Queue page (total delay)", "Queue", nullptr },
					{ "input", "DV page", "DV", nullptr },
					{ "motion", "VP Renderer > Motion", "VP Renderer", "Motion" },
					{ "repair", "VP Renderer > Scaling / Quality (Debanding)", "VP Renderer", "Scaling / Quality" },
					{ "scaling", "VP Renderer > Scaling / Quality (scaler filters and sharpness)", "VP Renderer", "Scaling / Quality" },
					{ "colour", "VP Renderer > Tone Mapping", "VP Renderer", "Tone Mapping" },
					{ "colour", "VP Renderer > Color / Output", "VP Renderer", "Color / Output" },
					{ "output", "VP Renderer > Scaling / Quality (libplacebo dither)", "VP Renderer", "Scaling / Quality" },
					{ "output", "VP Renderer > Color / Output (display bit depth)", "VP Renderer", "Color / Output" },
				};
				QStringList links;
				for (const Link& l : kLinks)
					if (unitId == Q(l.unit))
						links << QStringLiteral("<a href=\"%1|%2\" style=\"color:#6fb6ff;\">%3</a>").arg(Q(l.nav), Q(l.tab), Q(l.text));
				auto* more = Help(QStringLiteral("<b>More settings of this unit</b> (on the other pages): ") + Q(unit.more).toHtmlEscaped() +
					(links.isEmpty() ? QString() : QStringLiteral("<br>Open: ") + links.join(QStringLiteral(" &middot; "))));
				more->setTextFormat(Qt::RichText);
				more->setTextInteractionFlags(Qt::TextBrowserInteraction);
				more->setObjectName(ObjectName(unitId + QStringLiteral(".more")));
				QObject::connect(more, &QLabel::linkActivated, more, [more](const QString& target)
				{
					const QString nav = target.section(QLatin1Char('|'), 0, 0), tab = target.section(QLatin1Char('|'), 1, 1);
					QWidget* top = more->window();
					QWidget* sidebar = top ? top->findChild<QWidget*>(QStringLiteral("sidebar")) : nullptr;
					if (!sidebar && top && top->parentWidget())
					{
						top = top->parentWidget()->window();
						sidebar = top ? top->findChild<QWidget*>(QStringLiteral("sidebar")) : nullptr;
					}
					if (sidebar)
						for (QAbstractButton* button : sidebar->findChildren<QAbstractButton*>())
							if (button->text() == nav) { button->click(); break; }
					if (!tab.isEmpty() && top)
						if (auto* tabs = top->findChild<QTabBar*>(QStringLiteral("settingsSectionTabs")))
							for (int i = 0; i < tabs->count(); ++i)
								if (tabs->tabText(i) == tab) { tabs->setCurrentIndex(i); break; }
				});
				layout->addWidget(more);
			}
			layout->addStretch();
			advanced->addStretch();
		}

		// A reason in a greyed control's tooltip, ahead of its own tooltip (cleared again when it is usable).
		void SetGreyReason(QWidget* w, const QString& reason)
		{
			if (!w) return;
			if (!w->property("vpvGreyBase").isValid()) w->setProperty("vpvGreyBase", w->toolTip());
			const QString base = w->property("vpvGreyBase").toString();
			w->setToolTip(reason.isEmpty() ? base : base.isEmpty() ? reason : reason + QStringLiteral("\n\n") + base);
		}

		// The expert page: the skeleton's global pipeline keys (ADR-0019/0021, R1), stored in [vpv]
		// so Config's renderer-profile migrations never move them. The order is checked with the
		// renderer's own validator (SlotRegistry / OrderValidator) and its plain-language reason is
		// shown; an invalid order is never written, so the renderer never has to reject one.
		void PopulateExpertPage(const std::shared_ptr<State>& state, QVBoxLayout* parentLayout)
		{
			const QString section = Q(TierTable().section);
			CardBox card = MakeCard(ObjectName(QStringLiteral("expert")), QStringLiteral("Pipeline overrides (expert)"),
				QStringLiteral("For testing and measurement. Normal viewing never needs these: the unit settings "
					"and the Original pathway switch cover it."), false);
			parentLayout->addWidget(card.frame);
			state->own.push_back(card.frame);
			QFormLayout* form = card.Form();

			// F-8 (owner rule vp-either-or-overlaps): which HDR inference decides an unflagged BT.2020
			// signal - VP's or Bill's original newlldv heuristic. The Original pathway selects Bill's.
			auto* hdrInference = new QComboBox;
			hdrInference->setObjectName(ObjectName(QStringLiteral("expert.hdr_inference")));
			hdrInference->addItem(QStringLiteral("VP (default; bit-depth, DV-tunnel and settings gates, SDR veto)"), QString());
			hdrInference->addItem(QStringLiteral("Original (Bill's newlldv heuristic: BT.2020 + SDR + no InfoFrame)"), QStringLiteral("original"));
			hdrInference->setToolTip(QStringLiteral("Key hdr_inference. Both need [general] newlldv on. The Original pathway "
				"always uses the original heuristic. Applies live."));
			form->addRow(QStringLiteral("HDR inference (newlldv)"), hdrInference);
			QObject::connect(hdrInference, qOverload<int>(&QComboBox::currentIndexChanged), hdrInference, [state, hdrInference, section](int i)
			{
				if (state->refreshing || i < 0 || !state->host.setValue) return;
				state->host.setValue(section, QStringLiteral("hdr_inference"), hdrInference->itemData(i).toString());
			});

			// pipeline_entrance_once (B3, ADR-0024): a test key; on (B3) is the default. Off in the Original pathway.
			auto* entranceOnce = new QCheckBox(QStringLiteral("Run the input side once per source frame (B3)"));
			entranceOnce->setObjectName(ObjectName(QStringLiteral("expert.pipeline_entrance_once")));
			entranceOnce->setToolTip(QStringLiteral("Key pipeline_entrance_once. A test key: on (the default) runs the input-side "
				"stages once per source frame; off runs them per picture, as before B3. Leave it on for normal use."));
			form->addRow(QStringLiteral("Input side once"), entranceOnce);
			QObject::connect(entranceOnce, &QCheckBox::toggled, entranceOnce, [state, section](bool on)
			{
				if (state->refreshing || !state->host.setValue) return;
				state->host.setValue(section, QStringLiteral("pipeline_entrance_once"), on ? QStringLiteral("on") : QStringLiteral("off"));
			});

			// Output segments S2/S3 as one hook each (draft): off until the GPU check passes; never in the
			// Original pathway (the renderer also forces it off there).
			auto* merged = new QCheckBox(QStringLiteral("Merge the output chain into one hook per stage"));
			merged->setObjectName(ObjectName(QStringLiteral("expert.output_segments_merged")));
			merged->setToolTip(QStringLiteral("Key output_segments_merged. Run each output chain as one hook \u2014 off until its "
				"GPU check passes."));
			form->addRow(QStringLiteral("Output chain"), merged);
			QObject::connect(merged, &QCheckBox::toggled, merged, [state, section](bool on)
			{
				if (state->refreshing || !state->host.setValue) return;
				state->host.setValue(section, QStringLiteral("output_segments_merged"), on ? QStringLiteral("on") : QStringLiteral("off"));
			});

			// entrance_gpu_drain (bug hunt 2026-10-25, root cause open): drain the GPU after the entrance
			// stages so pictures between frames match plain draws exactly; off by default.
			auto* drain = new QComboBox;
			drain->setObjectName(ObjectName(QStringLiteral("expert.entrance_gpu_drain")));
			drain->addItem(QStringLiteral("Off (default)"), QString());
			drain->addItem(QStringLiteral("Flush the GPU queue after the entrance stages"), QStringLiteral("flush"));
			drain->addItem(QStringLiteral("Wait for the GPU after the entrance stages"), QStringLiteral("finish"));
			drain->setToolTip(QStringLiteral("Key entrance_gpu_drain. A workaround: pictures between frames then match the "
				"source frame's own picture exactly (otherwise +-1 of 16 bits on scattered pixels). Wait costs CPU time "
				"each draw; shown under 'engaged' while it is on."));
			form->addRow(QStringLiteral("GPU drain after the entrance"), drain);
			QObject::connect(drain, qOverload<int>(&QComboBox::currentIndexChanged), drain, [state, drain, section](int i)
			{
				if (state->refreshing || i < 0 || !state->host.setValue) return;
				state->host.setValue(section, QStringLiteral("entrance_gpu_drain"), drain->itemData(i).toString());
			});

			// F171: frame_analysis_store is retired — demand is managed automatically by active consumers.
			// Dead checkbox removed; saved vpv.cfg values remain accepted cleanly without blocking reload.
			auto* analysisNote = new QLabel(QStringLiteral("Automatic (managed by active consumers; retired key frame_analysis_store ignored)"));
			analysisNote->setWordWrap(true);
			form->addRow(QStringLiteral("Frame analysis store"), analysisNote);

			// resync_event (R1 shadow; R3/L1/R4a on): the central resync Indicator. Shadow only detects and
			// shows; on lets it drive the resets of the timing family, libplacebo's cache and the re-base fade.
			auto* resync = new QComboBox;
			resync->setObjectName(ObjectName(QStringLiteral("expert.resync_event")));
			resync->addItem(QStringLiteral("Off (default)"), QStringLiteral("off"));
			resync->addItem(QStringLiteral("Shadow (detect and show only)"), QStringLiteral("shadow"));
			resync->addItem(QStringLiteral("On (drives the resets; expert, before its gate)"), QStringLiteral("on"));
			resync->setToolTip(QStringLiteral("Key resync_event. shadow: detects resync and discontinuity events and shows them on the "
				"Resync status line and in the problem report, without changing the picture. on: the same events drive the resets of "
				"pulldown, render-ahead, the interpolation timeline, Dynamic Drive (look-ahead, gain, CNTR to its baseline), the "
				"source-resolution evidence, the scene detector and the sigma-delta carry; a full resync also flushes libplacebo's "
				"frame-mix cache and detected peak; the re-base crossfade runs in source time per axis. off: not computed."));
			form->addRow(QStringLiteral("Resync event"), resync);
			QObject::connect(resync, qOverload<int>(&QComboBox::currentIndexChanged), resync, [state, resync, section](int i)
			{
				if (state->refreshing || i < 0 || !state->host.setValue) return;
				state->host.setValue(section, QStringLiteral("resync_event"), resync->itemData(i).toString());
			});

			// CT-30: Zone-locked reorderable module order list backed by PipelineSlots::Registry::SetOrderByNames,
			// with a hidden bound QLineEdit synced bidirectionally (same pattern as CT-17 motion_engine) so schema
			// scanners and programmatic QLineEdit callers see exactly one value control named expert.pipeline_order.
			auto* orderContainer = new QWidget;
			auto* orderRow = new QHBoxLayout(orderContainer);
			orderRow->setContentsMargins(0, 0, 0, 0);
			orderRow->setSpacing(6);
			auto* order = new QLineEdit(orderContainer);
			order->setObjectName(ObjectName(QStringLiteral("expert.pipeline_order")));
			order->setVisible(false);
			order->setToolTip(QStringLiteral("Key pipeline_order: the slots to move, in their new order (comma separated). "
				"Each slot stays in its zone; the check below uses the renderer's own rules."));
			auto* orderList = new QListWidget;
			orderList->setObjectName(ObjectName(QStringLiteral("expert.pipeline_order.list")));
			orderList->setSelectionMode(QAbstractItemView::SingleSelection);
			orderList->setMaximumHeight(200);
			orderList->setToolTip(QStringLiteral("Key pipeline_order: reorder movable slots within their zone. "
				"Each slot stays in its zone; the check below uses the renderer's own rules."));
			auto* orderBtns = new QVBoxLayout;
			orderBtns->setContentsMargins(0, 0, 0, 0);
			orderBtns->setSpacing(4);
			auto* orderUp = new QPushButton(QStringLiteral("Move up"));
			orderUp->setObjectName(ObjectName(QStringLiteral("expert.pipeline_order.up")));
			auto* orderDown = new QPushButton(QStringLiteral("Move down"));
			orderDown->setObjectName(ObjectName(QStringLiteral("expert.pipeline_order.down")));
			auto* orderReset = new QPushButton(QStringLiteral("Reset"));
			orderReset->setObjectName(ObjectName(QStringLiteral("expert.pipeline_order.reset")));
			orderBtns->addWidget(orderUp);
			orderBtns->addWidget(orderDown);
			orderBtns->addWidget(orderReset);
			orderBtns->addStretch(1);
			orderRow->addWidget(orderList, 1);
			orderRow->addLayout(orderBtns);
			auto* orderStatus = Help(QString());
			orderStatus->setObjectName(ObjectName(QStringLiteral("expert.pipeline_order.status")));
			form->addRow(QStringLiteral("Module order"), orderContainer);
			form->addRow(QString(), orderStatus);
			const auto zoneLabel = [](PipelineSlots::Zone z) -> QString
			{
				switch (z)
				{
				case PipelineSlots::Zone::FrontEnd: return QStringLiteral("Front-end");
				case PipelineSlots::Zone::Libplacebo: return QStringLiteral("Libplacebo");
				case PipelineSlots::Zone::OutputHooks: return QStringLiteral("Output hooks");
				case PipelineSlots::Zone::Quantise: return QStringLiteral("Quantise");
				case PipelineSlots::Zone::Present: return QStringLiteral("Present");
				default: return QStringLiteral("Host");
				}
			};
			const auto buildOrderSetting = [](const std::vector<PipelineSlots::Id>& current) -> QString
			{
				const std::vector<PipelineSlots::Id> def = PipelineSlots::DefaultOrder();
				QStringList changed;
				const size_t n = (std::min)(current.size(), def.size());
				for (size_t i = 0; i < n; ++i)
				{
					if (current[i] != def[i])
						changed << QString::fromLatin1(PipelineSlots::Get(current[i]).name);
				}
				return changed.join(QStringLiteral(", "));
			};
			const auto readOrderIds = [orderList]() -> std::vector<PipelineSlots::Id>
			{
				std::vector<PipelineSlots::Id> out;
				out.reserve(static_cast<size_t>(orderList->count()));
				for (int i = 0; i < orderList->count(); ++i)
					out.push_back(static_cast<PipelineSlots::Id>(orderList->item(i)->data(Qt::UserRole).toInt()));
				return out;
			};
			const auto populateOrderList = [orderList, zoneLabel](const std::vector<PipelineSlots::Id>& fullOrder,
				int selectId = -1)
			{
				const QSignalBlocker blocker(orderList);
				orderList->clear();
				int selectedRow = -1;
				for (PipelineSlots::Id id : fullOrder)
				{
					const PipelineSlots::Zone z = PipelineSlots::ZoneOf(id);
					if (z == PipelineSlots::Zone::Host)
						continue;
					const bool movable = PipelineSlots::ContractOf(id).movable;
					const QString label = movable
						? QStringLiteral("[%1] %2").arg(zoneLabel(z), QString::fromLatin1(PipelineSlots::Get(id).name))
						: QStringLiteral("[%1] %2 (fixed)").arg(zoneLabel(z), QString::fromLatin1(PipelineSlots::Get(id).name));
					auto* item = new QListWidgetItem(label, orderList);
					item->setData(Qt::UserRole, static_cast<int>(id));
					if (!movable)
						item->setFlags(item->flags() & ~Qt::ItemIsEnabled);
					if (selectId >= 0 && static_cast<int>(id) == selectId)
						selectedRow = orderList->count() - 1;
				}
				if (selectedRow >= 0)
					orderList->setCurrentRow(selectedRow);
			};
			const auto updateOrderButtons = [orderList, orderUp, orderDown, orderReset, buildOrderSetting, readOrderIds](bool original)
			{
				bool canUp = false;
				bool canDown = false;
				if (!original)
				{
					const int row = orderList->currentRow();
					if (row >= 0 && row < orderList->count())
					{
						const auto id = static_cast<PipelineSlots::Id>(orderList->item(row)->data(Qt::UserRole).toInt());
						const auto zone = PipelineSlots::ZoneOf(id);
						if (PipelineSlots::ContractOf(id).movable)
						{
							if (row > 0)
							{
								const auto prevId = static_cast<PipelineSlots::Id>(orderList->item(row - 1)->data(Qt::UserRole).toInt());
								canUp = PipelineSlots::ZoneOf(prevId) == zone && PipelineSlots::ContractOf(prevId).movable;
							}
							if (row + 1 < orderList->count())
							{
								const auto nextId = static_cast<PipelineSlots::Id>(orderList->item(row + 1)->data(Qt::UserRole).toInt());
								canDown = PipelineSlots::ZoneOf(nextId) == zone && PipelineSlots::ContractOf(nextId).movable;
							}
						}
					}
				}
				orderUp->setEnabled(canUp);
				orderDown->setEnabled(canDown);
				std::vector<PipelineSlots::Id> full = PipelineSlots::DefaultOrder();
				const std::vector<PipelineSlots::Id> displayed = readOrderIds();
				size_t dispIdx = 0;
				for (PipelineSlots::Id& slotId : full)
				{
					if (PipelineSlots::ZoneOf(slotId) != PipelineSlots::Zone::Host && dispIdx < displayed.size())
						slotId = displayed[dispIdx++];
				}
				orderReset->setEnabled(!original && !buildOrderSetting(full).isEmpty());
			};
			const auto moveOrderItem = [state, order, orderList, orderStatus, section, readOrderIds, buildOrderSetting,
				populateOrderList, updateOrderButtons](int delta)
			{
				if (!state->host.setValue || state->refreshing) return;
				const int row = orderList->currentRow();
				const int target = row + delta;
				if (row < 0 || target < 0 || target >= orderList->count()) return;
				const std::vector<PipelineSlots::Id> displayed = readOrderIds();
				const PipelineSlots::Id idA = displayed[static_cast<size_t>(row)];
				const PipelineSlots::Id idB = displayed[static_cast<size_t>(target)];
				if (PipelineSlots::ZoneOf(idA) != PipelineSlots::ZoneOf(idB))
				{
					orderStatus->setText(QStringLiteral("Not saved: a slot cannot move out of its zone."));
					return;
				}
				if (!PipelineSlots::ContractOf(idA).movable || !PipelineSlots::ContractOf(idB).movable)
				{
					orderStatus->setText(QStringLiteral("Not saved: a fixed slot cannot move."));
					return;
				}
				std::vector<PipelineSlots::Id> nonHost = displayed;
				std::swap(nonHost[static_cast<size_t>(row)], nonHost[static_cast<size_t>(target)]);
				std::vector<PipelineSlots::Id> candidate = PipelineSlots::DefaultOrder();
				size_t dispIdx = 0;
				for (PipelineSlots::Id& slotId : candidate)
				{
					if (PipelineSlots::ZoneOf(slotId) != PipelineSlots::Zone::Host && dispIdx < nonHost.size())
						slotId = nonHost[dispIdx++];
				}
				const QString setting = buildOrderSetting(candidate);
				PipelineSlots::Registry check;
				std::string reason;
				if (!check.SetOrderByNames(setting.toStdString(), &reason))
				{
					orderStatus->setText(QStringLiteral("Not saved: ") + QString::fromStdString(reason) + QLatin1Char('.'));
					return;
				}
				{
					const QSignalBlocker blocker(order);
					order->setText(setting);
				}
				populateOrderList(check.CurrentOrder(), static_cast<int>(idA));
				orderStatus->setText(setting.isEmpty() ? QStringLiteral("The designed order.") : QStringLiteral("Accepted."));
				state->host.setValue(section, QStringLiteral("pipeline_order"), setting);
				updateOrderButtons(!state->vpvOn);
			};
			QObject::connect(order, &QLineEdit::editingFinished, order,
				[state, order, orderList, orderStatus, section, populateOrderList, updateOrderButtons]()
			{
				if (!state->host.setValue || state->refreshing) return;
				const QString normalized = order->text().trimmed().toLower();
				const std::string text = normalized.toStdString();
				PipelineSlots::Registry check;
				std::string reason;
				if (!check.SetOrderByNames(text, &reason))
				{
					orderStatus->setText(QStringLiteral("Not saved: ") + QString::fromStdString(reason) + QLatin1Char('.'));
					return;
				}
				int selectedId = -1;
				if (auto* cur = orderList->currentItem())
					selectedId = cur->data(Qt::UserRole).toInt();
				populateOrderList(check.CurrentOrder(), selectedId);
				orderStatus->setText(text.empty() ? QStringLiteral("The designed order.") : QStringLiteral("Accepted."));
				state->host.setValue(section, QStringLiteral("pipeline_order"), normalized);
				updateOrderButtons(!state->vpvOn);
			});
			QObject::connect(orderList, &QListWidget::currentRowChanged, orderList, [state, updateOrderButtons](int)
			{
				updateOrderButtons(!state->vpvOn);
			});
			QObject::connect(orderUp, &QPushButton::clicked, orderUp, [moveOrderItem]() { moveOrderItem(-1); });
			QObject::connect(orderDown, &QPushButton::clicked, orderDown, [moveOrderItem]() { moveOrderItem(1); });
			QObject::connect(orderReset, &QPushButton::clicked, orderReset,
				[state, order, orderStatus, section, populateOrderList, updateOrderButtons]()
			{
				if (!state->host.setValue || state->refreshing) return;
				{
					const QSignalBlocker blocker(order);
					order->clear();
				}
				populateOrderList(PipelineSlots::DefaultOrder());
				orderStatus->setText(QStringLiteral("The designed order."));
				state->host.setValue(section, QStringLiteral("pipeline_order"), QString());
				updateOrderButtons(!state->vpvOn);
			});

			// Slots switched off at slot level (zero cost: no pass, no hook).
			auto* slotsOff = new QLineEdit;
			slotsOff->setObjectName(ObjectName(QStringLiteral("expert.pipeline_slots_off")));
			slotsOff->setPlaceholderText(QStringLiteral("none, e.g. repair.texture_restore, colour.appearance"));
			slotsOff->setToolTip(QStringLiteral("Key pipeline_slots_off: slots switched off entirely (no pass, no hook), for "
				"A/B tests and fault isolation. Unknown names are not saved."));
			auto* slotsStatus = Help(QString());
			slotsStatus->setObjectName(ObjectName(QStringLiteral("expert.pipeline_slots_off.status")));
			form->addRow(QStringLiteral("Stages switched off"), slotsOff);
			form->addRow(QString(), slotsStatus);
			QObject::connect(slotsOff, &QLineEdit::editingFinished, slotsOff, [state, slotsOff, slotsStatus, section]()
			{
				if (!state->host.setValue) return;
				QStringList names;
				for (const QString& part : slotsOff->text().split(QRegularExpression(QStringLiteral("[,;\\s]+")), Qt::SkipEmptyParts))
				{
					const QString lowered = part.toLower();
					if (PipelineSlots::FromName(lowered.toStdString().c_str()) == PipelineSlots::Id::Count)
					{
						slotsStatus->setText(QStringLiteral("Not saved: unknown stage '%1'.").arg(part));
						return;
					}
					names << lowered;
				}
				slotsStatus->setText(names.isEmpty() ? QStringLiteral("Every stage on.") : QStringLiteral("Accepted."));
				state->host.setValue(section, QStringLiteral("pipeline_slots_off"), names.join(QStringLiteral(", ")));
				state->RefreshAll();
			});

			// W23-CFG-H3 / W6-4a: expose [vpv.skeleton] analysis_lane (default OFF until camera acceptance, OD 11-29 (1);
			// on runs under the unified OverloadArbiter; always off on the Original pathway) & experimental camera_link / [vpv.camera] camera_ahead_fit (default OFF).
			const QString skelSection = QStringLiteral("vpv.skeleton");
			const QString camSection = QStringLiteral("vpv.camera");
			auto* analysisLane = new QComboBox;
			analysisLane->setObjectName(ObjectName(QStringLiteral("expert.analysis_lane")));
			analysisLane->addItem(QStringLiteral("Off (default \u2014 until the camera is accepted)"), QString());
			analysisLane->addItem(QStringLiteral("Shadow (CPU lane only)"), QStringLiteral("shadow"));
			analysisLane->addItem(QStringLiteral("On (CPU lane, OverloadArbiter; GPU lane opt-in)"), QStringLiteral("on"));
			analysisLane->setToolTip(QStringLiteral("Key analysis_lane ([vpv.skeleton]). Off by default (it turns on with the camera, after its "
				"cost is measured); always off on the Original pathway. On runs CPU analysis lane work (GPU lane ahead work is opt-in via "
				"skeleton_gpu_gap) under the unified OverloadArbiter (sheds optional Fill-class lane work and render-ahead extras before "
				"frame drops). Also required for ahead camera guidance."));
			form->addRow(QStringLiteral("Analysis lane"), analysisLane);
			QObject::connect(analysisLane, qOverload<int>(&QComboBox::currentIndexChanged), analysisLane, [state, analysisLane, skelSection](int i)
			{
				if (state->refreshing || i < 0 || !state->host.setValue) return;
				state->host.setValue(skelSection, QStringLiteral("analysis_lane"), analysisLane->itemData(i).toString());
				state->RefreshAll();
			});

			auto* cameraLink = new QComboBox;
			cameraLink->setObjectName(ObjectName(QStringLiteral("expert.camera_link")));
			cameraLink->addItem(QStringLiteral("Off (experimental, default)"), QString());
			cameraLink->addItem(QStringLiteral("Report (attach camera link)"), QStringLiteral("report"));
			cameraLink->setToolTip(QStringLiteral("Key camera_link ([vpv.skeleton]). Experimental, off by default; required for Global Camera Model to attach."));
			form->addRow(QStringLiteral("Camera link"), cameraLink);
			QObject::connect(cameraLink, qOverload<int>(&QComboBox::currentIndexChanged), cameraLink, [state, cameraLink, skelSection](int i)
			{
				if (state->refreshing || i < 0 || !state->host.setValue) return;
				state->host.setValue(skelSection, QStringLiteral("camera_link"), cameraLink->itemData(i).toString());
				state->RefreshAll();
			});

			auto* cameraAheadFit = new QCheckBox(QStringLiteral("Ahead camera fit (experimental, default off)"));
			cameraAheadFit->setObjectName(ObjectName(QStringLiteral("expert.camera_ahead_fit")));
			cameraAheadFit->setToolTip(QStringLiteral("Key camera_ahead_fit ([vpv.camera]). Experimental, off by default; feeds the camera fit from ahead NVOF pairs."));
			form->addRow(QStringLiteral("Camera ahead fit"), cameraAheadFit);
			QObject::connect(cameraAheadFit, &QCheckBox::toggled, cameraAheadFit, [state, camSection](bool on)
			{
				if (state->refreshing || !state->host.setValue) return;
				state->host.setValue(camSection, QStringLiteral("camera_ahead_fit"), on ? QStringLiteral("on") : QStringLiteral("off"));
				state->RefreshAll();
			});

			// brief C: [vpv.skeleton] face_detect (default off): the shared face.mask product (YuNet on DirectML). Off removes the key.
			auto* faceDetect = new QCheckBox(QStringLiteral("Face detection (shared face mask, default off)"));
			faceDetect->setObjectName(ObjectName(QStringLiteral("expert.face_detect")));
			faceDetect->setToolTip(QStringLiteral("Key face_detect ([vpv.skeleton]). Off by default until measured. On: faces are detected once per source "
				"frame (YuNet, DirectML) and published as the shared face mask for the readers that ask for it. Needs the analysis lane. "
				"When faces cannot be detected, the status shows \"Faces: not detected (<reason>)\"."));
			form->addRow(QStringLiteral("Face detection"), faceDetect);
			QObject::connect(faceDetect, &QCheckBox::toggled, faceDetect, [state, skelSection](bool on)
			{
				if (state->refreshing || !state->host.setValue) return;
				state->host.setValue(skelSection, QStringLiteral("face_detect"), on ? QStringLiteral("on") : QString());
				state->RefreshAll();
			});

			state->refreshers.push_back([entranceOnce, merged, drain, resync, hdrInference, order, orderList, orderUp, orderDown, orderReset, orderStatus,
				populateOrderList, readOrderIds, updateOrderButtons, slotsOff,
				analysisLane, cameraLink, cameraAheadFit, faceDetect, section, skelSection, camSection](const std::shared_ptr<State>& state)
			{
				const auto get = [&](const char* key) { return state->host.value ? state->host.value(section, QString::fromLatin1(key)).trimmed() : QString(); };
				const auto getSec = [&](const QString& sec, const char* key) { return state->host.value ? state->host.value(sec, QString::fromLatin1(key)).trimmed() : QString(); };
				// W23-CFG-L2: use !state->vpvOn (ConfigOriginalPathwayOn) and cover all expert controls in Original tooltip loop.
				const bool original = !state->vpvOn;
				const QString origTip = original ? QStringLiteral("Greyed: the Original pathway is on (VP's additions are off).") : QString();
				{
					const QSignalBlocker blocker(entranceOnce);
					const QString value = get("pipeline_entrance_once");
					entranceOnce->setChecked(value.isEmpty() || value.compare(QStringLiteral("off"), Qt::CaseInsensitive) != 0);
					entranceOnce->setEnabled(!original);
					SetGreyReason(entranceOnce, origTip);
				}
				{
					const QSignalBlocker blocker(merged);
					merged->setChecked(get("output_segments_merged").compare(QStringLiteral("on"), Qt::CaseInsensitive) == 0);
					merged->setEnabled(!original);
					SetGreyReason(merged, origTip);
				}
				{
					const QSignalBlocker blocker(drain);
					const QString value = get("entrance_gpu_drain").toLower();
					drain->setCurrentIndex(value == QStringLiteral("finish") ? 2 : value == QStringLiteral("flush") ? 1 : 0);
					drain->setEnabled(!original);
					SetGreyReason(drain, origTip);
				}
				{
					const QSignalBlocker blocker(resync);
					const QString value = get("resync_event").toLower();
					resync->setCurrentIndex(value == QStringLiteral("on") ? 2 : value == QStringLiteral("shadow") ? 1 : 0);
					resync->setEnabled(!original);
					SetGreyReason(resync, origTip);
				}
				{
					const QSignalBlocker blocker(hdrInference);
					hdrInference->setCurrentIndex(get("hdr_inference").compare(QStringLiteral("original"), Qt::CaseInsensitive) == 0 ? 1 : 0);
					hdrInference->setEnabled(!original);
					SetGreyReason(hdrInference, original ? QStringLiteral("Greyed: the Original pathway always uses Bill's heuristic (the stored value is unchanged).") : QString());
				}
				{
					const QSignalBlocker blocker(analysisLane);
					const QString value = getSec(skelSection, "analysis_lane").toLower();
					analysisLane->setCurrentIndex(value == QStringLiteral("on") ? 2 : value == QStringLiteral("shadow") ? 1 : 0);
					analysisLane->setEnabled(!original);
					SetGreyReason(analysisLane, origTip);
				}
				{
					const QSignalBlocker blocker(cameraLink);
					const QString value = getSec(skelSection, "camera_link").toLower();
					cameraLink->setCurrentIndex(value == QStringLiteral("report") ? 1 : 0);
					cameraLink->setEnabled(!original);
					SetGreyReason(cameraLink, origTip);
				}
				{
					const QSignalBlocker blocker(cameraAheadFit);
					cameraAheadFit->setChecked(getSec(camSection, "camera_ahead_fit").compare(QStringLiteral("on"), Qt::CaseInsensitive) == 0);
					cameraAheadFit->setEnabled(!original);
					SetGreyReason(cameraAheadFit, origTip);
				}
				{
					const QSignalBlocker blocker(faceDetect);
					faceDetect->setChecked(getSec(skelSection, "face_detect").compare(QStringLiteral("on"), Qt::CaseInsensitive) == 0);
					faceDetect->setEnabled(!original);
					SetGreyReason(faceDetect, origTip);
				}
				{
					const QString orderText = get("pipeline_order").trimmed().toLower();
					if (!order->hasFocus())
					{
						const QSignalBlocker blocker(order);
						order->setText(orderText);
					}
					PipelineSlots::Registry reg;
					std::string reason;
					const bool ok = reg.SetOrderByNames(orderText.toStdString(), &reason);
					const std::vector<PipelineSlots::Id> desiredFull = ok ? reg.CurrentOrder() : PipelineSlots::DefaultOrder();
					std::vector<PipelineSlots::Id> desiredNonHost;
					for (PipelineSlots::Id id : desiredFull)
						if (PipelineSlots::ZoneOf(id) != PipelineSlots::Zone::Host)
							desiredNonHost.push_back(id);
					if (readOrderIds() != desiredNonHost)
					{
						int selectedId = -1;
						if (auto* cur = orderList->currentItem())
							selectedId = cur->data(Qt::UserRole).toInt();
						populateOrderList(desiredFull, selectedId);
					}
					if (!ok)
						orderStatus->setText(QStringLiteral("Not saved: ") + QString::fromStdString(reason) + QLatin1Char('.'));
					else if (orderText.isEmpty())
						orderStatus->setText(QStringLiteral("The designed order."));
					else
						orderStatus->setText(QStringLiteral("Accepted."));
					order->setEnabled(!original);
					orderList->setEnabled(!original);
					SetGreyReason(order, origTip);
					SetGreyReason(orderList, origTip);
					SetGreyReason(orderUp, origTip);
					SetGreyReason(orderDown, origTip);
					SetGreyReason(orderReset, origTip);
					updateOrderButtons(original);
				}
				if (!slotsOff->hasFocus()) slotsOff->setText(get("pipeline_slots_off"));
				slotsOff->setEnabled(!original);
				SetGreyReason(slotsOff, origTip);
			});
		}
	}

	namespace
	{
		// A group's plain description for the owner (the table's group titles are short; usability package
		// 2026-10-25). What Approve means is the same for every group: the decision is only recorded.
		QString RetirementGroupPlain(const std::string& group)
		{
			if (group == "A")
				return QStringLiteral("Each of these fixes replaced older behaviour and has been on for weeks. Approving them means: one day "
					"they are built in for good (they stay ON, exactly as now).");
			if (group == "B")
				return QStringLiteral("Experiments that did not beat the normal way. Approving them means: one day they are taken out and "
					"today's normal behaviour stays.");
			if (group == "C")
				return QStringLiteral("Settings the new design makes unnecessary. Approving them means: one day the old setting is taken out.");
			if (group == "D")
				return QStringLiteral("Settings kept, but only useful for testing. Approving them means: one day they are hidden from normal "
					"view (they keep working).");
			return QString();
		}

		// The plain name of a retirement candidate: its control's own label, else the key in words.
		QString PlainSettingName(const QWidget* control, const QString& key)
		{
			QString plain = control ? control->accessibleName().trimmed() : QString();
			// A check box carries its words as its text (the LED fixes: "Peak from every pixel of the picture (fix under test)").
			if (plain.isEmpty())
				if (const auto* button = qobject_cast<const QAbstractButton*>(control)) plain = button->text().trimmed();
			plain.remove(QStringLiteral(" (proposed retirement)")).remove(QStringLiteral(" (proposed: hide as diagnostic)"))
				.remove(QStringLiteral(" (fix under test)")).remove(QStringLiteral("Fix under test: "));
			plain = plain.trimmed();
			if (!plain.isEmpty()) plain = plain.left(1).toUpper() + plain.mid(1);
			if (!plain.isEmpty()) return plain;
			QString words = key;
			words.replace(QLatin1Char('_'), QLatin1Char(' '));
			return words.left(1).toUpper() + words.mid(1);
		}

		// The guide's section-12 candidates (coverage audit 2026-10-24): visible, never removed.
		// Each group has an Approve / Keep choice (usability package 2026-10-25, owner decision): it is only
		// RECORDED in [vpv] retirement_a..d; nothing is hidden or removed by it (a later clean-up run reads it).
		// Each line says where the setting's control is and, for renderer-profile and [general] keys, the value
		// in use; the same text is appended to the control's own tooltip (MarkRetirements). The
		// renderer-profile candidates' controls themselves live here (organisation pass: candidates
		// only on this tab); [general], [led_drive] and [queue] ones stay on their own pages.
		void PopulateRetirementPage(const std::shared_ptr<State>& state, QTabWidget* parentTabs,
			const std::vector<UnitCard>& retirementUnitCards)
		{
			const Table& table = TierTable();
			QVBoxLayout* layout = nullptr;
			QWidget* page = NewSubPage(ObjectName(QStringLiteral("retirement")), QStringLiteral("Proposed retirement"), &layout);
			parentTabs->addTab(page, QStringLiteral("Proposed retirement"));
			auto* intro = Help(Q(table.retirementNote));
			intro->setObjectName(ObjectName(QStringLiteral("retirement.note")));
			layout->addWidget(intro);

			// One card per group: what it is, the Approve / Keep choice, and the settings in it.
			struct GroupWidgets { QPointer<QLabel> status; QPointer<QLabel> list; QPointer<QRadioButton> none, approve, keep; };
			auto groupWidgets = std::make_shared<std::map<std::string, GroupWidgets>>();
			for (const KeyValue& g : table.retirementGroups)
			{
				const std::string group = g.key;
				const QString letter = Q(g.key);
				CardBox card = MakeCard(ObjectName(QStringLiteral("retirement.group.") + letter),
					QStringLiteral("%1. %2").arg(letter, Q(g.value)), RetirementGroupPlain(group), false);
				layout->addWidget(card.frame);
				GroupWidgets w;
				auto* choice = new QWidget;
				choice->setObjectName(ObjectName(QStringLiteral("retirement.decision_") + letter));
				card.Add(choice);
				auto* choiceLayout = new QHBoxLayout(choice);
				choiceLayout->setContentsMargins(0, 0, 0, 0);
				auto* buttons = new QButtonGroup(choice);
				buttons->setExclusive(true);
				auto addChoice = [&](const char* part, const QString& text, const QString& tip, Decision decision) -> QRadioButton*
				{
					auto* radio = new QRadioButton(text);
					radio->setObjectName(ObjectName(QStringLiteral("retirement.decision_") + letter + QLatin1Char('.') + Q(part)));
					radio->setToolTip(tip);
					buttons->addButton(radio);
					choiceLayout->addWidget(radio);
					QObject::connect(radio, &QRadioButton::clicked, radio, [state, group, decision]()
					{
						if (state->refreshing || !state->host.setValue) return;
						state->host.setValue(Q(TierTable().section), Q(DecisionKey(group[0])), Q(DecisionValue(decision)));
						state->RefreshAll();
					});
					return radio;
				};
				w.none = addChoice("none", QStringLiteral("Not decided yet"), QStringLiteral("No decision recorded for this group."), Decision::NotDecided);
				w.approve = addChoice("approve", QStringLiteral("Approve"),
					QStringLiteral("Records that you approve retiring this group. Nothing is hidden, turned off or removed now."), Decision::Approve);
				w.keep = addChoice("keep", QStringLiteral("Keep"),
					QStringLiteral("Records that you want this group kept as it is."), Decision::Keep);
				choiceLayout->addStretch(1);
				w.status = Help(QString());
				w.status->setObjectName(ObjectName(QStringLiteral("retirement.group.") + letter + QStringLiteral(".status")));
				card.Add(w.status);
				w.list = Help(QString());
				w.list->setObjectName(ObjectName(QStringLiteral("retirement.group.") + letter + QStringLiteral(".list")));
				w.list->setTextFormat(Qt::RichText);
				card.Add(w.list);
				(*groupWidgets)[group] = w;
			}

			// The switches themselves, which still work until a later clean-up run.
			auto* controlsHeading = Bold(ObjectName(QStringLiteral("retirement.controls_heading")));
			controlsHeading->setText(QStringLiteral("The switches themselves (they all still work)"));
			layout->addWidget(controlsHeading);

			// VP-V toggles that are candidates (their unit tabs leave them out).
			bool hasRetiringToggles = false;
			for (const Unit& u : table.units)
				for (const Toggle& t : u.toggles)
					if (table.FindRetirement(t.key, "vprenderer")) { hasRetiringToggles = true; break; }
			if (hasRetiringToggles)
			{
				CardBox toggles = MakeCard(ObjectName(QStringLiteral("retirement.card.toggles")),
					QStringLiteral("VP-V switches proposed for retirement"), QString(), false);
				layout->addWidget(toggles.frame);
				for (const Unit& u : table.units)
					for (const Toggle& t : u.toggles)
						if (table.FindRetirement(t.key, "vprenderer"))
						{
							DetachStagedDuplicate(state, Q(t.key));
							AddToggleRow(state, Q(u.id), t, toggles.Form());
						}
			}
			std::set<std::string> unused;
			for (const Card& spec : Organisation())
			{
				if (std::string(spec.unit) != "retirement") continue;
				CardBox card = MakeCard(ObjectName(QStringLiteral("retirement.card.") + Q(spec.id)), Q(spec.title), Q(spec.help), spec.collapsed);
				layout->addWidget(card.frame);
				FillCard(state, nullptr, QStringLiteral("retirement"), spec, card, unused);
			}
			// Retirement-only unit cards built by the editor host (e.g. capture_display_fixes -> vpv.input.card.capture_fixes).
			for (const UnitCard& extra : retirementUnitCards)
			{
				if (!extra.body) continue;
				const QString cardUnit = extra.unit.isEmpty() ? QStringLiteral("developer") : extra.unit;
				CardBox card = MakeCard(ObjectName(cardUnit + QStringLiteral(".card.") + extra.id), extra.title, extra.help, extra.advanced);
				layout->addWidget(card.frame);
				card.Add(extra.body);
				state->upstreamIndex.AddSubtree(extra.body);
			}
			layout->addStretch();
			struct CachedRetirement { QPointer<QWidget> control; QString where; QString plain; };
			auto cachedRetirements = std::make_shared<std::vector<CachedRetirement>>();
			state->refreshers.push_back([groupWidgets, cachedRetirements](const std::shared_ptr<State>& state)
			{
				const Table& t = TierTable();
				if (cachedRetirements->empty())
				{
					WidgetNameIndex localRootIdx, localUpIdx;
					const WidgetNameIndex* rootIdx = !state->rootIndex.Empty() ? &state->rootIndex : nullptr;
					const WidgetNameIndex* upIdx = !state->upstreamIndex.Empty() ? &state->upstreamIndex : nullptr;
					if (!rootIdx && state->root) { localRootIdx.Rebuild(state->root); rootIdx = &localRootIdx; }
					if (!upIdx && state->host.upstreamRoot) { localUpIdx.Rebuild(state->host.upstreamRoot); upIdx = &localUpIdx; }
					QWidget* hostParent = state->host.upstreamRoot ? state->host.upstreamRoot->parentWidget() : nullptr;
					QHash<QString, QList<QWidget*>> hostParentBySectionLast;
					bool hostParentIndexed = false;
					auto indexHostParent = [&]()
					{
						hostParentIndexed = true;
						if (!hostParent) return;
						// Pre-order DFS skipping state->host.upstreamRoot (already searched above) and indexing
						// only config.<section>...<key> widgets without QPointer overhead.
						std::vector<QObject*> stack;
						stack.reserve(256);
						const QObjectList& topChildren = hostParent->children();
						for (qsizetype i = topChildren.size() - 1; i >= 0; --i)
							stack.push_back(topChildren[i]);
						while (!stack.empty())
						{
							QObject* obj = stack.back();
							stack.pop_back();
							if (!obj || obj == state->host.upstreamRoot || obj == state->root)
								continue;
							if (auto* w = qobject_cast<QWidget*>(obj))
							{
								const QString name = w->objectName();
								if (name.startsWith(QStringLiteral("config.")))
								{
									const int lastDot = name.lastIndexOf(QLatin1Char('.'));
									if (lastDot >= 7 && lastDot + 1 < name.size() && !name.contains(QStringLiteral("..")))
									{
										const int firstDot = name.indexOf(QLatin1Char('.'), 7);
										if (firstDot > 7)
										{
											QString pairKey;
											pairKey.reserve(firstDot - 7 + 1 + (name.size() - lastDot - 1));
											pairKey.append(name.mid(7, firstDot - 7));
											pairKey.append(QChar(0));
											pairKey.append(name.mid(lastDot + 1));
											hostParentBySectionLast[pairKey].append(w);
										}
									}
								}
							}
							const QObjectList& ch = obj->children();
							for (qsizetype i = ch.size() - 1; i >= 0; --i)
								stack.push_back(ch[i]);
						}
					};
					cachedRetirements->reserve(t.retirements.size());
					for (const Retirement& r : t.retirements)
					{
						// The one live control: a VP-V switch when there is one, else the shown upstream control
						// (a hidden duplicate is never named as the place).
						QList<QWidget*> controls;
						if (state->root && rootIdx) controls = rootIdx->VpvControls(state->root, Q(r.key));
						if (controls.isEmpty() && state->root) controls = UpstreamControls(state->root, Q(r.section), Q(r.key), rootIdx);
						if (controls.isEmpty()) controls = UpstreamControls(state->host.upstreamRoot, Q(r.section), Q(r.key), upIdx);
						if (controls.isEmpty() && hostParent)
						{
							if (!hostParentIndexed)
								indexHostParent();
							const QString sec = Q(r.section);
							const QString key = Q(r.key);
							const int dot = sec.indexOf(QLatin1Char('.'));
							const QString topSection = dot < 0 ? sec : sec.left(dot);
							QString pairKey;
							pairKey.reserve(topSection.size() + 1 + key.size());
							pairKey.append(topSection);
							pairKey.append(QChar(0));
							pairKey.append(key);
							const auto it = hostParentBySectionLast.constFind(pairKey);
							if (it != hostParentBySectionLast.constEnd())
							{
								const QString wantPrefix = QStringLiteral("config.") + sec + QLatin1Char('.');
								const QString wantSuffix = QLatin1Char('.') + key;
								const int minLen = wantPrefix.size() + key.size();
								for (QWidget* w : it.value())
								{
									const QString name = w->objectName();
									if (name.size() >= minLen && name.startsWith(wantPrefix) && name.endsWith(wantSuffix))
										controls << w;
								}
							}
						}
						QWidget* primary = controls.isEmpty() ? nullptr : controls.front();
						QString where = primary ? PageOf(primary) : QStringLiteral("no control found");
						if (primary && !where.startsWith(QStringLiteral("VP-V"))) where += QStringLiteral(" page");
						cachedRetirements->push_back({ primary, where, PlainSettingName(primary, Q(r.key)) });
					}
				}
				for (const KeyValue& g : t.retirementGroups)
				{
					GroupWidgets& w = (*groupWidgets)[g.key];
					// The recorded decision (stored in [vpv]); absent = not decided.
					const QByteArray stored = state->host.value ? state->host.value(Q(t.section), Q(DecisionKey(g.key[0]))).toUtf8() : QByteArray();
					const Decision decision = ParseDecision(stored.constData());
					if (w.none && w.approve && w.keep)
					{
						const QSignalBlocker a(w.none), b(w.approve), c(w.keep);
						w.none->setChecked(decision == Decision::NotDecided);
						w.approve->setChecked(decision == Decision::Approve);
						w.keep->setChecked(decision == Decision::Keep);
					}
					if (w.status)
						w.status->setText(decision == Decision::Approve ?
							QStringLiteral("Recorded: Approve. Nothing is hidden, turned off or removed now; a later clean-up run will act on it.") :
							decision == Decision::Keep ? QStringLiteral("Recorded: Keep. These settings stay as they are.") :
							QStringLiteral("No decision recorded yet. Choosing Approve or Keep only records it."));
					QString rows;
					for (size_t ri = 0; ri < t.retirements.size(); ++ri)
					{
						const Retirement& r = t.retirements[ri];
						if (std::string(r.group) != g.key) continue;
						const CachedRetirement& info = (*cachedRetirements)[ri];
						const QString& where = info.where;
						const QString& plain = info.plain;
						// The value in use, from the section the setting lives in; "not set" names the default.
						QString value;
						{
							const std::string section = r.section;
							QString stored;
							if (section == "vprenderer") stored = QString::fromStdString(state->Get(r.key));
							else if (state->host.value)
							{
								QStringList sections = state->host.profileSections ? state->host.profileSections(Q(r.section)) : QStringList();
								stored = state->host.value(sections.isEmpty() ? Q(r.section) : sections.front(), Q(r.key)).trimmed();
							}
							QString fallback = Q(t.Default(r.key));
							if (fallback.isEmpty() && std::string(r.group) == "A") fallback = QStringLiteral("on");   // the proven fixes are on by default
							fallback = fallback.left(1).toUpper() + fallback.mid(1);
							value = !stored.isEmpty() ? stored : fallback.isEmpty() ? QStringLiteral("not set (the built-in default)") :
								QStringLiteral("%1 (the default)").arg(fallback);
						}
						// Group A's reason is the same for every line (it is in the group text above); the others differ.
						const QString reason = std::string(g.key) == "A" ? QString() :
							QStringLiteral("<br><i>%1</i>").arg(Q(r.reason).toHtmlEscaped());
						rows += QStringLiteral("<p><b>%1</b> &mdash; where: %2%3%4</p>")
							.arg(plain.toHtmlEscaped(), where.toHtmlEscaped(),
								value.isEmpty() ? QString() : QStringLiteral(" &mdash; now: %1").arg(value.toHtmlEscaped()), reason);
					}
					if (w.list) w.list->setText(rows);
				}
			});
		}

		// Rows of VP-V-managed keys that sit on the VP-V page (inside moved sections) are hidden
		// while the VP-V pathway is on: the VP-V tier or toggle above them is the live control. The
		// Original pathway shows them again (only the rows hidden here).
		// The home of a tier key's row (Advanced > Set by the tier): there the row is the key's one control.
		bool InKeyHome(const QWidget* w)
		{
			for (const QWidget* p = w; p; p = p->parentWidget())
				if (p->property("vpvKeyHome").toBool()) return true;
			return false;
		}

		void SetRowShown(QWidget* field, bool vpvOn)
		{
			auto* form = qobject_cast<QFormLayout*>(field->parentWidget()->layout());
			int row = -1;
			QFormLayout::ItemRole role;
			if (form) form->getWidgetPosition(field, &row, &role);
			if (row < 0) return;
			auto* label = qobject_cast<QWidget*>(field->property("vpvRowLabel").value<QObject*>());
			if (vpvOn && form->isRowVisible(row) && !field->property("vpvHidRow").toBool())
			{
				field->setProperty("vpvHidRow", true);
				form->setRowVisible(row, false);
				if (label) form->setRowVisible(label, false);
			}
			else if (!vpvOn && field->property("vpvHidRow").toBool())
			{
				field->setProperty("vpvHidRow", false);
				form->setRowVisible(row, true);
				if (label) form->setRowVisible(label, true);
			}
		}

		// Exactly one live control per key: while the VP-V pathway is on, every upstream row of a key a
		// VP-V toggle owns is hidden, wherever it is (the Rendering page's raw group or a VP-V card); so
		// are the headings of hidden rows. The Original pathway shows them again (only the rows hidden
		// here). A tier key's row in its "Set by the tier" card is its one control and stays.
		// Organisation pass 2 (coordinator 2026-10-24): in BOTH pathways - VP-V's own controls are the
		// one place for VP's keys (disabled in the Original pathway, where every VP addition is off), so
		// the duplicate rows never come back. The parameter stays for the pathway switch's symmetry.
		void ApplyManagedRows(const std::shared_ptr<State>& state, bool /*vpvOn*/,
			const WidgetNameIndex* upstreamIdx = nullptr, const WidgetNameIndex* rootIdx = nullptr)
		{
			QStringList keys = state->hidden;
			for (const std::string& key : ManagedKeys(TierTable())) keys << QString::fromStdString(key);
			const bool upstreamCoversRoot = state->host.upstreamRoot && state->root &&
				(state->host.upstreamRoot == state->root || state->host.upstreamRoot->isAncestorOf(state->root)) &&
				upstreamIdx == rootIdx;
			std::vector<std::pair<QWidget*, const WidgetNameIndex*>> targets;
			targets.push_back({ state->host.upstreamRoot, upstreamIdx });
			if (!upstreamCoversRoot)
				targets.push_back({ state->root, rootIdx });
			for (const auto& [root, idx] : targets)
				for (const QString& key : keys)
					for (QWidget* field : RowFields(root, key, idx))
						if (!InKeyHome(field)) SetRowShown(field, true);
			// The Rendering page's raw group shows only while it holds a shown control.
			QWidget* group = nullptr;
			if (state->host.upstreamRoot)
				group = (upstreamIdx && !upstreamIdx->Empty())
					? upstreamIdx->FindFirst<QWidget>(state->host.upstreamRoot, QStringLiteral("rendererSection.allRawGroup"))
					: state->host.upstreamRoot->findChild<QWidget*>(QStringLiteral("rendererSection.allRawGroup"));
			if (!group && state->host.upstreamRoot)
				group = state->host.upstreamRoot->findChild<QWidget*>(QStringLiteral("rendererSection.allRawGroup"));
			if (group)
			{
				bool any = false;
				for (QFormLayout* form : group->findChildren<QFormLayout*>())
					for (int r = 0; r < form->rowCount() && !any; ++r)
					{
						QLayoutItem* item = form->itemAt(r, QFormLayout::FieldRole);
						if (!item) item = form->itemAt(r, QFormLayout::SpanningRole);
						QWidget* field = item ? item->widget() : nullptr;
						if (!field || !form->isRowVisible(r)) continue;
						const bool named = field->objectName().startsWith(QStringLiteral("config.")) ||
							!field->findChildren<QWidget*>(QRegularExpression(QStringLiteral("^config\\."))).isEmpty();
						any = named;
					}
				group->setVisible(any);
			}
			// Batch B (c) / CT-17: Bill's motion_engine combo is wrapped inside motion_engine.buttons (QHBoxLayout),
			// so walk up to the row widget held directly by the QFormLayout before looking up its label.
			for (const auto& [root, idx] : targets)
				for (QWidget* field : RowFields(root, QStringLiteral("motion_engine"), idx))
				{
					QWidget* rowWidget = field;
					while (rowWidget && rowWidget->parentWidget())
					{
						if (auto* form = qobject_cast<QFormLayout*>(rowWidget->parentWidget()->layout()))
						{
							if (auto* label = qobject_cast<QLabel*>(form->labelForField(rowWidget)))
								label->setText(QStringLiteral("Motion source (VP or smooth motion)"));
							break;
						}
						rowWidget = rowWidget->parentWidget();
					}
				}
		}

		// F106 (Owner 12-05): reflect VP-V's runtime override of Bill's explicit lanczos -> auto and
		// white_noise -> blue_noise in tooltips and card notices, both when vpv.cfg exists and when it
		// does not yet exist. Never mutates Bill's combo selection/items/placeholder or clobbers an
		// explicit vpv.cfg choice; never alters vpv.output.dither.note ("legacy method" text preserved).
		void ApplyF106OverrideNotices(const std::shared_ptr<State>& state, bool vpvOn,
			const WidgetNameIndex* upstreamIdx, const WidgetNameIndex* rootIdx)
		{
			if (!state) return;
			auto findCombo = [&](QWidget* root, const WidgetNameIndex* idx, const QString& name) -> QComboBox*
			{
				if (!root) return nullptr;
				if (idx && !idx->Empty())
					if (auto* c = idx->FindFirst<QComboBox>(root, name)) return c;
				return root->findChild<QComboBox*>(name);
			};
			auto setTipNote = [](QWidget* w, bool active, const QString& note)
			{
				if (!w) return;
				const bool wasActive = w->property("vpvF106Active").toBool();
				if (!wasActive)
				{
					w->setProperty("vpvF106BaseTip", w->toolTip());
				}
				else if (!w->toolTip().contains(note))
				{
					w->setProperty("vpvF106BaseTip", w->toolTip());
				}
				if (active)
				{
					const QString base = w->property("vpvF106BaseTip").toString();
					w->setToolTip(base.isEmpty() ? note : base + QStringLiteral("\n\n") + note);
					w->setProperty("vpvF106Active", true);
				}
				else if (wasActive)
				{
					w->setToolTip(w->property("vpvF106BaseTip").toString());
					w->setProperty("vpvF106Active", false);
				}
			};
			auto setNoticeLabel = [](QComboBox* vpvCombo, const QString& objName, bool active, const QString& text)
			{
				if (!vpvCombo) return;
				QWidget* host = vpvCombo->parentWidget();
				QFormLayout* form = nullptr;
				while (host)
				{
					form = qobject_cast<QFormLayout*>(host->layout());
					if (form) break;
					host = host->parentWidget();
				}
				if (!host || !form) return;
				QLabel* notice = host->findChild<QLabel*>(objName);
				if (!notice)
				{
					if (!active) return;
					notice = new QLabel(text, host);
					notice->setObjectName(objName);
					notice->setWordWrap(true);
					form->addRow(notice);
				}
				notice->setText(text);
				notice->setVisible(active);
			};
			const struct {
				const char* billName;
				const char* vpvName;
				const char* vpvKey;
				const char* vpvDefaultVal;
				const char* billVal;
				const char* noticeName;
				const char* note;
			} kRules[] = {
				{
					"config.vprenderer.scaling.chroma_upscaler",
					"config.vprenderer.scaling.chroma_upscaler.vpv",
					"chroma_upscaler",
					"auto",
					"lanczos",
					"vpv.scaling.chroma.f106_notice",
					"VP-V override (F106): on the VP-V pathway, Bill's 'lanczos' chroma upscaler is overridden to 'auto' unless set explicitly in vpv.cfg (applies with or without vpv.cfg). Set on the VP-V Settings page > Scaling."
				},
				{
					"config.vprenderer.scaling.dithering",
					"config.vprenderer.scaling.dithering.vpv",
					"dithering",
					"blue_noise",
					"white_noise",
					"vpv.output.dither.f106_notice",
					"VP-V override (F106): on the VP-V pathway, Bill's 'white_noise' dithering is overridden to 'blue_noise' unless set explicitly in vpv.cfg (applies with or without vpv.cfg). Set on the VP-V Settings page > Output."
				}
			};
			if (!state->billF106CombosCached)
			{
				state->billF106CombosCached = true;
				auto lookupBillCombo = [&](const QString& billName) -> QComboBox*
				{
					if (QComboBox* c = findCombo(state->host.upstreamRoot, upstreamIdx, billName))
						return c;
					if (state->root)
					{
						if (QWidget* win = state->root->window())
							if (QWidget* hostParent = win->parentWidget())
								return hostParent->findChild<QComboBox*>(billName);
					}
					return nullptr;
				};
				state->billF106ChromaCombo = lookupBillCombo(QStringLiteral("config.vprenderer.scaling.chroma_upscaler"));
				state->billF106DitherCombo = lookupBillCombo(QStringLiteral("config.vprenderer.scaling.dithering"));
			}
			auto watchCombo = [&](QComboBox* combo)
			{
				if (!combo || combo->property("vpvF106Watched").toBool()) return;
				combo->setProperty("vpvF106Watched", true);
				std::weak_ptr<State> weakState(state);
				QObject::connect(combo, qOverload<int>(&QComboBox::currentIndexChanged), combo,
					[weakState](int)
					{
						if (auto st = weakState.lock())
							ApplyF106OverrideNotices(st, st->vpvOn, nullptr, nullptr);
					});
			};
			for (size_t ri = 0; ri < std::size(kRules); ++ri)
			{
				const auto& rule = kRules[ri];
				const QString vpvName = QString::fromLatin1(rule.vpvName);
				QComboBox* billCombo = (ri == 0) ? state->billF106ChromaCombo.data() : state->billF106DitherCombo.data();
				QComboBox* vpvCombo = findCombo(state->root, rootIdx, vpvName);
				if (!vpvCombo)
					vpvCombo = findCombo(state->host.upstreamRoot, upstreamIdx, vpvName);
				watchCombo(billCombo);
				watchCombo(vpvCombo);
				const QString billCurrent = billCombo ? billCombo->currentData().toString().trimmed().toLower() : QString();
				const QString vpvCurrent = vpvCombo ? vpvCombo->currentData().toString().trimmed().toLower() : QString();
				QString vpvStored;
				if (state->host.value)
				{
					const QString scalingSec = vpvCombo
						? vpvCombo->property("profileSection").toString()
						: QString();
					if (!scalingSec.isEmpty())
						vpvStored = state->host.value(scalingSec, QString::fromLatin1(rule.vpvKey)).trimmed().toLower();
					if (vpvStored.isEmpty())
						vpvStored = state->host.value(QStringLiteral("vprenderer.scaling"), QString::fromLatin1(rule.vpvKey)).trimmed().toLower();
				}
				const bool vpvExplicit = !vpvStored.isEmpty() ||
					(!vpvCurrent.isEmpty() &&
						vpvCurrent != QStringLiteral("auto") &&
						vpvCurrent != QString::fromLatin1(rule.vpvDefaultVal) &&
						vpvCurrent != billCurrent);
				const bool active = vpvOn && billCurrent == QString::fromLatin1(rule.billVal) && !vpvExplicit;
				const QString note = QString::fromLatin1(rule.note);
				setTipNote(billCombo, active, note);
				// 2A.10 / CT-02: visibly grey Bill's overridden control with a pointer to the VP-V Settings
				// page while the override is active, without mutating Bill's saved value; restore cleanly
				// on Original pathway or once vpv.cfg sets an explicit choice.
				if (billCombo)
				{
					if (active)
					{
						billCombo->setProperty("vpvF106Grey", true);
						billCombo->setProperty("vpvF106Note", note);
						billCombo->setProperty("derivedSetting", true);
						billCombo->setEnabled(false);
					}
					else if (billCombo->property("vpvF106Grey").toBool())
					{
						billCombo->setProperty("vpvF106Grey", false);
						billCombo->setProperty("vpvF106Note", QString());
						billCombo->setProperty("derivedSetting", false);
						billCombo->setEnabled(true);
					}
				}
				setNoticeLabel(vpvCombo, QString::fromLatin1(rule.noticeName), active, note);
			}
		}

		// The Rendering page after the moves: Bill's sections stay as his themed cards; every other
		// section left there goes into one collapsed "All raw settings (expert)" group at the bottom
		// (the safety net), after a line saying where VP's settings went.
		void OrganiseRendering(const Host& host, WidgetNameIndex* index = nullptr, QWidget* excludeRoot = nullptr)
		{
			QWidget* tone = UpstreamSection(host.upstreamRoot, QStringLiteral("toneMapping"), index);
			if (tone && excludeRoot && (tone == excludeRoot || excludeRoot->isAncestorOf(tone)))
				tone = nullptr;
			QWidget* fields = tone ? tone->parentWidget() : nullptr;
			if (!fields && host.upstreamRoot)
			{
				fields = (index && !index->Empty())
					? index->FindFirst<QWidget>(host.upstreamRoot, QStringLiteral("vpv.stagedRendererFields"))
					: host.upstreamRoot->findChild<QWidget*>(QStringLiteral("vpv.stagedRendererFields"));
			}
			auto* fieldsLayout = fields ? qobject_cast<QBoxLayout*>(fields->layout()) : nullptr;
			if (!fieldsLayout || fields->findChild<QToolButton*>(QStringLiteral("rendererSection.allRaw"))) return;
			std::set<QString> bill;
			for (const char* id : UpstreamRenderingSections()) bill.insert(Q(id));
			QList<QWidget*> rest;
			for (int i = 0; i < fieldsLayout->count(); ++i)
			{
				QWidget* w = fieldsLayout->itemAt(i)->widget();
				if (!w) continue;
				for (QToolButton* t : w->findChildren<QToolButton*>(QRegularExpression(QStringLiteral("^rendererSection\\.[A-Za-z0-9]+$")),
					Qt::FindDirectChildrenOnly))
					if (!bill.count(t->objectName().mid(16))) rest << w;
			}
			auto* pointer = Help(QStringLiteral("<b>VP's own settings</b> (motion and de-judder, deband and texture, re-base and "
				"grain-aware scaling, SDR tone shape, room light, temporal dither) are on the <b>VP-V</b> page, one tab per "
				"unit. Bill's settings stay here."));
			pointer->setTextFormat(Qt::RichText);
			pointer->setObjectName(ObjectName(QStringLiteral("rendering.pointer")));
			pointer->setProperty("help", true);
			fieldsLayout->addWidget(pointer);

			auto* group = new QWidget(fields);
			group->setObjectName(QStringLiteral("rendererSection.allRawGroup"));
			if (index) index->AddWidget(group);
			auto* groupLayout = new QVBoxLayout(group);
			groupLayout->setContentsMargins(0, 0, 0, 0);
			groupLayout->setSpacing(5);
			auto* toggle = new QToolButton;
			toggle->setObjectName(QStringLiteral("rendererSection.allRaw"));
			toggle->setText(QStringLiteral("All raw settings (expert)"));
			toggle->setProperty("profileSection", true);
			toggle->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
			toggle->setArrowType(Qt::RightArrow);
			toggle->setCheckable(true);
			toggle->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
			groupLayout->addWidget(toggle);
			auto* content = new QWidget(group);
			content->setObjectName(QStringLiteral("rendererSection.allRaw.content"));
			auto* contentLayout = new QVBoxLayout(content);
			contentLayout->setContentsMargins(12, 4, 4, 8);
			contentLayout->setSpacing(7);
			auto* note = Help(QStringLiteral("The rest of this profile's settings, as they were: controls VP-V manages (greyed "
				"\"Managed by VP-V\"; change them on the VP-V page), the switches it does not show elsewhere, and "
				"diagnostics. Nothing here needs changing for normal viewing."));
			note->setProperty("help", true);
			contentLayout->addWidget(note);
			for (QWidget* w : rest)
			{
				fieldsLayout->removeWidget(w);
				contentLayout->addWidget(w);
			}
			groupLayout->addWidget(content);
			fieldsLayout->addWidget(group);
			content->setVisible(false);
			QObject::connect(toggle, &QToolButton::toggled, toggle, [toggle, content](bool open)
			{
				content->setVisible(open);
				toggle->setArrowType(open ? Qt::DownArrow : Qt::RightArrow);
			});
		}

		// Video conversion / container colour space / HDR colour space / HDR luminance have a
		// control on General and an override on each renderer's Input processing page (Bill's
		// layered design, kept). A note names General as the one place to set them.
		void NoteAbove(QWidget* root, const QString& controlName, const QString& objectName, const QString& text,
			const WidgetNameIndex* index = nullptr)
		{
			auto* control = !root ? nullptr
				: (index && !index->Empty()) ? index->FindFirst<QWidget>(root, controlName)
				: root->findChild<QWidget*>(controlName);
			if (!control) return;
			const bool exists = (index && !index->Empty())
				? (index->FindFirst<QLabel>(root, objectName) != nullptr)
				: (root->findChild<QLabel*>(objectName) != nullptr);
			if (exists) return;
			for (QWidget* f = control; f && f->parentWidget(); f = f->parentWidget())
				if (auto* form = qobject_cast<QFormLayout*>(f->parentWidget()->layout()))
				{
					int row = -1;
					QFormLayout::ItemRole role;
					form->getWidgetPosition(f, &row, &role);
					if (row < 0) continue;
					auto* note = Help(text);
					note->setObjectName(objectName);
					note->setProperty("help", true);
					form->insertRow(row, note);
					return;
				}
		}

		void NoteInputPolicy(const Host& host, const WidgetNameIndex* index = nullptr)
		{
			NoteAbove(host.upstreamRoot, QStringLiteral("config.general.video_conversion"), ObjectName(QStringLiteral("note.input_policy.general")),
				QStringLiteral("Set these four once, here. The VP Renderer and DirectShow pages each have an override for them "
					"(Input processing); they show \"Inherited\" while they follow this page, which is normal."), index);
			for (const char* section : { "vprenderer.input_processing", "directshow" })
				NoteAbove(host.upstreamRoot, QStringLiteral("config.%1.video_conversion").arg(Q(section)),
					ObjectName(QStringLiteral("note.input_policy.") + Q(section)),
					QStringLiteral("Overrides of General > Input processing, for this renderer only. Leave them on Inherited "
						"unless this renderer must differ from General."), index);
		}
	}

	namespace
	{
		// ---- Dynamic Drive: the Advanced LED card regrouped under two masters (organisation pass 2) ----

		// The form rows of a control named <prefix><key>[.<part>] (prefix e.g. "config.led_drive.default.").
		QList<QWidget*> PrefixedRowFields(QWidget* root, const QString& prefix, const QString& key,
			const WidgetNameIndex* index = nullptr)
		{
			if (!root) return {};
			QList<QWidget*> matches;
			if (index && !index->Empty())
				matches = index->PrefixedWidgets(root, prefix, key);
			else
			{
				const QRegularExpression name(QStringLiteral("^%1%2(\\.[^.]+)?$").arg(QRegularExpression::escape(prefix), QRegularExpression::escape(key)));
				matches = root->findChildren<QWidget*>(name);
			}
			return RowFieldsFromWidgets(root, matches, false);
		}

		// The Config card frame titled `title` (createCard: a "card" frame with a "cardTitle" label).
		QWidget* CardTitled(const QList<QWidget*>& cards, const QString& title)
		{
			for (QWidget* card : cards)
				for (QLabel* label : card->findChildren<QLabel*>(QString(), Qt::FindDirectChildrenOnly))
					if (label->property("cardTitle").toBool() && label->text() == title) return card;
			return nullptr;
		}

		// The Dynamic Drive page in the same scheme as the VP-V units (organisation pass 2): Main holds the
		// masters (the drive and its command source, the LED profile, the LED speeds preset, the projector
		// connection); Advanced holds what they set or tune, greyed "Set by <master>" until Custom, and the
		// projector's measured limits. The page's own show/hide by command source keeps working (it shows
		// and hides the same card frames). Returns the new page body (for the width fit), or null.
		QWidget* OrganiseDynamicDrive(const Host& host, const std::shared_ptr<State>& state)
		{
			QWidget* root = host.upstreamRoot;
			const WidgetNameIndex* idx = (state && !state->upstreamIndex.Empty()) ? &state->upstreamIndex : nullptr;
			QToolButton* toggle = nullptr;
			if (idx)
				toggle = idx->FirstLedAdvancedToggle(root);
			else if (root)
			{
				const QList<QToolButton*> toggles = root->findChildren<QToolButton*>(
					QRegularExpression(QStringLiteral("^config\\.led_drive\\.[^.]+\\.advanced_toggle$")));
				toggle = toggles.isEmpty() ? nullptr : toggles.front();
			}
			const bool alreadyOrganised = root && (idx
				? idx->FindFirst<QWidget>(root, ObjectName(QStringLiteral("drive.advanced_values"))) != nullptr
				: root->findChild<QWidget*>(ObjectName(QStringLiteral("drive.advanced_values"))) != nullptr);
			if (!toggle || alreadyOrganised) return nullptr;
			const QString prefix = toggle->objectName().chopped(QStringLiteral("advanced_toggle").size());
			QWidget* holder = toggle->parentWidget();
			QWidget* advanced = holder && holder->layout() && holder->layout()->count() > 1 ? holder->layout()->itemAt(1)->widget() : nullptr;
			auto* advancedForm = advanced ? qobject_cast<QFormLayout*>(advanced->layout()) : nullptr;
			auto* source = idx ? idx->FindFirst<QComboBox>(root, prefix + QStringLiteral("command_source"))
				: root->findChild<QComboBox*>(prefix + QStringLiteral("command_source"));
			auto* enabled = idx ? idx->FindFirst<QCheckBox>(root, prefix + QStringLiteral("enabled"))
				: root->findChild<QCheckBox*>(prefix + QStringLiteral("enabled"));
			// The page's card grid and the page column it sits in.
			QWidget* grid = holder;
			while (grid && !qobject_cast<QGridLayout*>(grid->layout())) grid = grid->parentWidget();
			auto* column = grid && grid->parentWidget() ? qobject_cast<QBoxLayout*>(grid->parentWidget()->layout()) : nullptr;
			if (!advancedForm || !grid || !column) return nullptr;
			// Tag the Dynamic Drive page host up front so qApp's property-scoped stylesheet applies on initial polish.
			grid->parentWidget()->setProperty("vpvSection", true);
			grid->parentWidget()->setProperty("vpvDrivePage", true);
			QList<QWidget*> cards;
			for (int i = 0; i < grid->layout()->count(); ++i)
				if (QWidget* w = grid->layout()->itemAt(i)->widget()) cards << w;

			// Main | Advanced, replacing the two-column grid (which is deleted once its cards are taken out,
			// so it can never take them back on a resize).
			auto* pages = new QTabWidget;
			pages->setObjectName(ObjectName(QStringLiteral("drivepage.pages")));
			pages->setDocumentMode(true);
			column->insertWidget(column->indexOf(grid), pages);
			auto* mainPage = new QWidget;
			mainPage->setObjectName(ObjectName(QStringLiteral("drivepage.main")));
			auto* mainLayout = new QVBoxLayout(mainPage);
			mainLayout->setContentsMargins(0, 8, 0, 0);
			mainLayout->setSpacing(12);
			auto* advancedPage = new QWidget;
			advancedPage->setObjectName(ObjectName(QStringLiteral("drivepage.advanced")));
			auto* advancedLayout = new QVBoxLayout(advancedPage);
			advancedLayout->setContentsMargins(0, 8, 0, 0);
			advancedLayout->setSpacing(12);
			pages->addTab(mainPage, QStringLiteral("Main"));
			pages->addTab(advancedPage, QStringLiteral("Advanced"));
			pages->setTabToolTip(0, QStringLiteral("Whether Dynamic Drive runs, what drives it, its LED profile and speed preset, and the projector link."));
			pages->setTabToolTip(1, QStringLiteral("What those choices set (greyed until Custom), Compensate's tuning and the projector's measured limits."));
			auto* intro = Help(QStringLiteral("Settings set by the controls on Main (greyed, \"Set by ...\", until you choose "
				"Custom), the tuning of Compensate, and the projector's measured limits. Cards a command source does not "
				"use are hidden."));
			intro->setProperty("help", true);
			advancedLayout->addWidget(intro);
			auto* originalNote = Help(QStringLiteral("<b>Original pathway: Dynamic Drive is OFF</b> (it is a VP addition), and "
				"so is its gamma boost. The values below are kept for when you switch the VP-V page back to the VP-V pathway."));
			originalNote->setTextFormat(Qt::RichText);
			originalNote->setProperty("vpvOriginalNote", true);
			originalNote->setObjectName(ObjectName(QStringLiteral("drivepage.original_note")));
			originalNote->setVisible(false);
			column->insertWidget(column->indexOf(pages), originalNote);
			auto place = [&](const QString& title, QVBoxLayout* to)
			{
				if (QWidget* card = CardTitled(cards, title)) { to->addWidget(card); cards.removeAll(card); }
			};
			// MAIN holds only (owner 2026-10-25): on / off, the command source, the LED profile, the LED speeds
			// preset and the projector link. The first card is split: its on / off and command source stay here;
			// the rest of its form (adaptive gamma, look-ahead, how low the LED may dim, the gamma boost, the
			// script's pacing ...) moves whole to an Advanced card, so the page's own show / hide logic keeps working.
			QWidget* oldDriveCard = CardTitled(cards, QStringLiteral("Dynamic Drive"));
			QWidget* driveWidget = enabled ? enabled->parentWidget() : nullptr;
			auto* driveForm = driveWidget ? qobject_cast<QFormLayout*>(driveWidget->layout()) : nullptr;
			QWidget* cardConnection = CardTitled(cards, QStringLiteral("Projector connection"));
			QWidget* cardResponse = CardTitled(cards, QStringLiteral("Projector response"));
			QWidget* cardProfile = CardTitled(cards, QStringLiteral("LED profile"));
			QWidget* cardAssist = CardTitled(cards, QStringLiteral("Contrast and cuts"));
			QWidget* cardSpeeds = CardTitled(cards, QStringLiteral("LED speeds"));
			QWidget* cardAdvancedProjector = CardTitled(cards, QStringLiteral("Advanced projector"));
			QWidget* cardExperiment = CardTitled(cards, QStringLiteral("Experimental"));
			CardBox behaviour;
			QLabel* behaviourReasons = nullptr;
			bool split = false;
			if (oldDriveCard && driveWidget && driveForm && oldDriveCard->isAncestorOf(driveWidget))
			{
				CardBox mainDrive = MakeCard(ObjectName(QStringLiteral("drive.card.main")), QStringLiteral("Dynamic Drive"),
					QStringLiteral("Dim the projector's LED with the picture, as your dimming script does."), false);
				mainLayout->addWidget(mainDrive.frame);
				QWidget* sourceButtons = idx
					? idx->FindFirst<QWidget>(root, prefix + QStringLiteral("command_source.buttons"))
					: root->findChild<QWidget*>(prefix + QStringLiteral("command_source.buttons"));
				QWidget* sourceHelp = nullptr;
				if (sourceButtons)
				{
					int r = -1;
					QFormLayout::ItemRole role;
					driveForm->getWidgetPosition(sourceButtons, &r, &role);
					if (r >= 0)
						if (QLayoutItem* item = driveForm->itemAt(r + 1, QFormLayout::FieldRole)) sourceHelp = item->widget();
				}
				QFormLayout* mainForm = mainDrive.Form();
				MoveRow(enabled, mainForm, false);
				if (source) MoveRow(source, mainForm, false);   // the hidden value holder travels with its buttons
				if (sourceButtons) MoveRow(sourceButtons, mainForm, false);
				if (sourceHelp) MoveRow(sourceHelp, mainForm, false);
				behaviour = MakeCard(ObjectName(QStringLiteral("drive.card.behaviour")), QStringLiteral("Dynamic Drive: behaviour and tuning"),
					QStringLiteral("Adaptive gamma, look-ahead, how low the LED may dim, the gamma boost and the script's pacing. "
						"What applies depends on the command source chosen on Main; a greyed line says why."), false);
				advancedLayout->addWidget(behaviour.frame);
				behaviourReasons = Help(QString());
				behaviourReasons->setObjectName(ObjectName(QStringLiteral("drive.reason.behaviour")));
				behaviourReasons->setProperty("help", true);
				behaviourReasons->setVisible(false);
				behaviour.Add(behaviourReasons);
				if (auto* oldLayout = driveWidget->parentWidget() ? driveWidget->parentWidget()->layout() : nullptr) oldLayout->removeWidget(driveWidget);
				behaviour.Add(driveWidget);
				cards.removeAll(oldDriveCard);
				delete oldDriveCard;
				split = true;
			}
			for (const char* title : { "LED profile", "LED speeds", "Projector connection" })
				place(Q(title), mainLayout);
			if (!split) place(QStringLiteral("Dynamic Drive"), mainLayout);

			// The projector link on Main is the protocol, the port and the test button; the two response times
			// and the reply reading go to Advanced (with their own help lines).
			CardBox linkTiming = MakeCard(ObjectName(QStringLiteral("drive.card.link_timing")), QStringLiteral("Projector link: timing and replies"),
				QStringLiteral("How long the projector takes to answer a command, and whether VP reads its replies. "
					"The defaults suit the projector."), false);
			QFormLayout* timingForm = linkTiming.Form();
			{
				QString projectorPrefix = prefix;
				projectorPrefix.replace(QStringLiteral("led_drive"), QStringLiteral("projector"));
				for (const char* key : { "led_latency_ms", "cntr_latency_ms", "read_back" })
					for (QWidget* f : PrefixedRowFields(root, projectorPrefix, Q(key), idx))
					{
						auto* from = f->parentWidget() ? qobject_cast<QFormLayout*>(f->parentWidget()->layout()) : nullptr;
						if (!from) continue;
						QWidget* help = nullptr;
						int r = -1;
						QFormLayout::ItemRole role;
						from->getWidgetPosition(f, &r, &role);
						if (r >= 0)
							if (QLayoutItem* item = from->itemAt(r + 1, QFormLayout::FieldRole))
								if (qobject_cast<QLabel*>(item->widget())) help = item->widget();
						MoveRow(f, timingForm, false);
						if (help) MoveRow(help, timingForm, false);
					}
			}
			const bool linkTimingUsed = timingForm->rowCount() > 0;
			if (!linkTimingUsed) delete linkTiming.frame;

			// LED speeds: the preset stays on Main; its nine values go to Advanced, set by it until Custom.
			CardBox speedValues = MakeCard(ObjectName(QStringLiteral("drive.card.speed_values")), QStringLiteral("LED speeds: values"),
				QStringLiteral("Levels per second (gain x distance, kept between min and max). \"preset\" = the LED speeds "
					"preset on Main."), false);
			advancedLayout->addWidget(speedValues.frame);
			auto* speedNote = Help(QString());
			speedNote->setProperty("help", true);
			speedValues.Add(speedNote);
			auto* speedCustom = new QCheckBox(QStringLiteral("Custom (change these by hand)"));
			speedCustom->setObjectName(ObjectName(QStringLiteral("drive.card.speed_values.custom")));
			speedCustom->setToolTip(QStringLiteral("Off: every speed follows the LED speeds preset on Main (greyed). On: set them "
				"by hand. Unticking puts every field back to \"preset\"."));
			speedValues.Add(speedCustom);
			auto* speedRows = new QWidget;
			auto* speedForm = new QFormLayout(speedRows);
			speedForm->setContentsMargins(0, 0, 0, 0);
			speedValues.Add(speedRows);
			static const char* kSpeedKeys[] = { "rate_gain_up", "rate_gain_down", "recovery_rate_gain" };
			QList<QPointer<QDoubleSpinBox>> speedSpins;
			for (const char* key : kSpeedKeys)
				for (QWidget* f : PrefixedRowFields(root, prefix, Q(key), idx)) MoveRow(f, speedForm, false);
			// The explanation of the values goes with them (Main keeps only the preset).
			if (cardSpeeds)
				for (QLabel* label : cardSpeeds->findChildren<QLabel*>())
					if (label->text().startsWith(QStringLiteral("Levels per second")))
						if (MoveRow(label, speedForm, false)) break;
			for (const char* key : { "rate_gain_up", "rate_min_up", "rate_max_up", "rate_gain_down", "rate_min_down", "rate_max_down",
				"recovery_rate_gain", "recovery_rate_min", "recovery_rate_max" })
			{
				auto* spin = idx ? idx->FindFirst<QDoubleSpinBox>(root, prefix + Q(key))
					: root->findChild<QDoubleSpinBox*>(prefix + Q(key));
				if (spin) speedSpins << spin;
			}

			place(QStringLiteral("Contrast and cuts"), advancedLayout);

			// Advanced LED: its card keeps the two masters; each group becomes a card of its own.
			// Custom is a check box everywhere (audit 2026-10-24, LOW): off = the master's values (greyed).
			auto* values = new QCheckBox(QStringLiteral("Custom (change the advanced LED values by hand)"));
			values->setObjectName(ObjectName(QStringLiteral("drive.advanced_values")));
			values->setToolTip(QStringLiteral("The master of the advanced LED groups below. Off: each field shows the LED profile's "
				"value (your script's built-in values, or the profile file's) and is greyed. On: edit them; unticking removes "
				"every change (each field's Reset)."));
			auto* fixes = new QCheckBox(QStringLiteral("Custom (switch the LED fixes under test one by one)"));
			fixes->setObjectName(ObjectName(QStringLiteral("drive.led_fixes")));
			fixes->setToolTip(QStringLiteral("The master of the nine LED fixes under test (Dynamic Drive, Contrast and cuts, "
				"Experimental cards; proposed for retirement, which keeps them on). Off: all on, greyed. On: switch them one by "
				"one; unticking turns them all on again."));
			advancedForm->insertRow(1, QString(), values);
			advancedForm->insertRow(2, QString(), fixes);
			auto* profileFile = idx ? idx->FindFirst<QLineEdit>(root, prefix + QStringLiteral("profile_file"))
				: root->findChild<QLineEdit*>(prefix + QStringLiteral("profile_file"));
			// Say why a control is greyed (usability audit 2026-10-24).
			auto* adaptive = idx ? idx->FindFirst<QCheckBox>(root, prefix + QStringLiteral("adaptive_gamma"))
				: root->findChild<QCheckBox*>(prefix + QStringLiteral("adaptive_gamma"));
			if (adaptive)
				adaptive->setToolTip(adaptive->toolTip() + (adaptive->toolTip().isEmpty() ? QString() : QStringLiteral("\n\n")) +
					QStringLiteral("Greyed while Dynamic Drive is off (the tick box at the top) or in the Original pathway."));
			toggle->setChecked(true);    // the card is on Advanced already: no second "show advanced" step
			toggle->setVisible(false);
			QWidget* advancedLedCard = CardTitled(cards, QStringLiteral("Advanced LED"));
			place(QStringLiteral("Advanced LED"), advancedLayout);

			struct Group { QPointer<QWidget> card; QPointer<QWidget> rows; QPointer<QLabel> note; const char* mode; QStringList keys; };
			auto groups = std::make_shared<std::vector<Group>>();
			for (const LedGroup& g : LedAdvancedGroups())
			{
				CardBox card = MakeCard(ObjectName(QStringLiteral("drive.group.") + Q(g.id)), Q(g.title), Q(g.help), true);
				advancedLayout->addWidget(card.frame);
				auto* note = Help(QString());
				note->setProperty("help", true);
				card.Add(note);
				auto* rows = new QWidget;
				auto* rowsForm = new QFormLayout(rows);
				rowsForm->setContentsMargins(0, 0, 0, 0);
				card.Add(rows);
				Group group{ card.frame, rows, note, g.mode, {} };
				for (const char* key : g.keys)
				{
					group.keys << Q(key);
					for (QWidget* f : PrefixedRowFields(advanced, prefix, Q(key), idx)) MoveRow(f, rowsForm, false);
				}
				groups->push_back(group);
			}
			if (linkTimingUsed) advancedLayout->addWidget(linkTiming.frame);
			for (const char* title : { "Projector response", "Advanced projector", "Experimental" })
				place(Q(title), advancedLayout);
			for (QWidget* card : cards) advancedLayout->addWidget(card);   // anything else, last (nothing is lost)
			// Dynamic Drive cards from VpvOrganisation.h (e.g. Black protection / intent_black) live on Advanced here.
			if (state)
			{
				std::set<std::string> placedDrive;
				for (const Card& spec : Organisation())
				{
					if (std::string(spec.unit) != "drive") continue;
					CardBox bpCard = MakeCard(ObjectName(QStringLiteral("drive.card.") + Q(spec.id)),
						Q(spec.title), Q(spec.help), spec.collapsed);
					(spec.advanced ? advancedLayout : mainLayout)->addWidget(bpCard.frame);
					FillCard(state, nullptr, QStringLiteral("drive"), spec, bpCard, placedDrive, pages);
					if (std::string(spec.id) == "black_protection")
					{
						auto* profileNote = Help(QString());
						profileNote->setObjectName(ObjectName(QStringLiteral("drive.black_protection.profile_note")));
						profileNote->setProperty("help", true);
						bpCard.Add(profileNote);
						QPointer<QLabel> profileNotePtr(profileNote);
						state->refreshers.push_back([profileNotePtr](const std::shared_ptr<State>& s)
						{
							if (!profileNotePtr) return;
							QString activeName = PlainProfileName(s);
							if (activeName.compare(kDefaultProfile, Qt::CaseInsensitive) == 0)
								activeName = QStringLiteral("Default (vprenderer)");
							profileNotePtr->setText(QStringLiteral("Applies to Rendering profile: %1 (change profiles on VP-V or VP Renderer > Tone Mapping).")
								.arg(activeName));
						});
					}
				}
			}
			// Every card is out of the old grid now (a layout reparents its widgets and keeps a card the
			// page hid hidden); delete the grid so it can never take them back on a resize.
			delete grid;
			mainLayout->addStretch();
			advancedLayout->addStretch();

			QWidget* speedsCard = nullptr;
			if (QWidget* any = mainPage->findChild<QComboBox*>(prefix + QStringLiteral("rate_preset")))
				for (QWidget* p = any; p && !speedsCard; p = p->parentWidget())
					if (p->property("card").toBool()) speedsCard = p;
			auto fixBoxes = std::make_shared<std::vector<QPointer<QCheckBox>>>();
			for (const char* key : LedFixKeys())
			{
				auto* box = idx ? idx->FindFirst<QCheckBox>(root, prefix + Q(key))
					: root->findChild<QCheckBox*>(prefix + Q(key));
				if (box) fixBoxes->emplace_back(box);
			}
			auto groupResets = std::make_shared<std::vector<QPointer<QToolButton>>>();
			for (const Group& g : *groups)
				for (const QString& key : g.keys)
				{
					auto* reset = idx ? idx->FindFirst<QToolButton>(root, prefix + key + QStringLiteral(".reset"))
						: root->findChild<QToolButton*>(prefix + key + QStringLiteral(".reset"));
					if (reset) groupResets->emplace_back(reset);
				}
			QPointer<QCheckBox> valuesPtr(values);
			QPointer<QCheckBox> fixesPtr(fixes);
			QPointer<QComboBox> sourcePtr(source);
			QPointer<QCheckBox> enabledPtr(enabled);
			QPointer<QWidget> advancedLedCardPtr(advancedLedCard);
			QPointer<QWidget> speedsCardPtr(speedsCard);
			QPointer<QFrame> linkTimingPtr(linkTiming.frame);
			QPointer<QFrame> speedFramePtr(speedValues.frame);
			QPointer<QWidget> speedRowsPtr(speedRows);
			QPointer<QLabel> speedNotePtr(speedNote);
			QPointer<QCheckBox> speedCustomPtr(speedCustom);
			QPointer<QLineEdit> profileFilePtr(profileFile);
			auto apply = [groups, fixBoxes, valuesPtr, fixesPtr, sourcePtr, enabledPtr, advancedLedCardPtr, speedsCardPtr,
				linkTimingPtr, speedFramePtr, speedRowsPtr, speedNotePtr, speedCustomPtr, profileFilePtr]()
			{
				if (!valuesPtr || !fixesPtr || !speedCustomPtr) return;
				const bool driveOn = !enabledPtr || enabledPtr->isChecked();
				const bool custom = valuesPtr->isChecked();
				// Where the greyed values come from: the LED profile file when one is chosen, else the script's.
				const QString file = profileFilePtr ? profileFilePtr->text().trimmed() : QString();
				const QString from = file.isEmpty() ? QStringLiteral("your script's built-in values") :
					QStringLiteral("the LED profile file %1").arg(QFileInfo(file).fileName());
				const QString chosen = sourcePtr ? sourcePtr->currentData().toString() : QString();
				// The group cards follow the Advanced LED card (shown for VP's own sources, greyed with the drive off).
				const bool groupsShown = !advancedLedCardPtr || !advancedLedCardPtr->isHidden();
				for (Group& g : *groups)
				{
					if (!g.card) continue;
					g.card->setVisible(groupsShown);
					g.card->setEnabled(driveOn);
					const bool modeOk = !g.mode || chosen == Q(g.mode);
					if (g.rows) g.rows->setEnabled(custom && modeOk);
					if (g.note)
					{
						g.note->setText(!modeOk ? QStringLiteral("Used only in %1 mode.").arg(std::string(g.mode) == "compensate" ?
							QStringLiteral("Compensate") : QStringLiteral("Script")) :
							!custom ? QStringLiteral("Set by %1 (LED profile). Tick Custom in the Advanced LED card to change.").arg(from) : QString());
						g.note->setVisible(!g.note->text().isEmpty());
					}
				}
				if (linkTimingPtr) linkTimingPtr->setEnabled(driveOn);
				const bool fixesCustom = fixesPtr->isChecked();
				for (const QPointer<QCheckBox>& bp : *fixBoxes)
					if (QCheckBox* box = bp.data())
					{
						box->setEnabled(fixesCustom && driveOn);
						if (!box->property("vpvFixTip").isValid()) box->setProperty("vpvFixTip", box->toolTip());
						box->setToolTip(fixesCustom ? box->property("vpvFixTip").toString() :
							QStringLiteral("Set by LED fixes under test: all on (Advanced LED card). Choose Custom there to switch "
								"it.\n\n") + box->property("vpvFixTip").toString());
					}
				// LED speeds values follow their card on Main (Compensate only) and the preset until Custom.
				if (speedFramePtr)
				{
					speedFramePtr->setVisible(!speedsCardPtr || !speedsCardPtr->isHidden());
					speedFramePtr->setEnabled(driveOn);
				}
				if (speedRowsPtr) speedRowsPtr->setEnabled(speedCustomPtr->isChecked());
				if (speedNotePtr)
				{
					speedNotePtr->setText(speedCustomPtr->isChecked() ? QString() :
						QStringLiteral("Set by the LED speeds preset (Main). Tick Custom to change these by hand."));
					speedNotePtr->setVisible(!speedNotePtr->text().isEmpty());
				}
			};
			// Custom follows the saved values, both ways (audit MEDIUM 3): any field set (its Reset is enabled) /
			// any fix off / any speed not "preset". Run now, and again whenever the LED profile changes.
			auto recompute = [groupResets, fixBoxes, valuesPtr, fixesPtr, speedCustomPtr, speedSpins, apply]()
			{
				if (!valuesPtr || !fixesPtr || !speedCustomPtr) return;
				bool anySet = false;
				for (const QPointer<QToolButton>& rp : *groupResets)
					if (QToolButton* reset = rp.data())
						anySet = anySet || reset->isEnabled();
				bool anyFixOff = false;
				for (const QPointer<QCheckBox>& bp : *fixBoxes)
					if (QCheckBox* box = bp.data()) anyFixOff = anyFixOff || !box->isChecked();
				bool anySpeed = false;
				for (const QPointer<QDoubleSpinBox>& sp : speedSpins)
					if (QDoubleSpinBox* spin = sp.data()) anySpeed = anySpeed || spin->value() > spin->minimum();
				const QSignalBlocker a(valuesPtr.data()), b(fixesPtr.data()), c(speedCustomPtr.data());
				valuesPtr->setChecked(anySet);
				fixesPtr->setChecked(anyFixOff);
				speedCustomPtr->setChecked(anySpeed);
				apply();
			};
			recompute();
			QObject::connect(values, &QCheckBox::toggled, values, [groupResets, apply](bool on)
			{
				if (!on)
					for (const QPointer<QToolButton>& rp : *groupResets)
						if (QToolButton* reset = rp.data(); reset && reset->isEnabled()) reset->click();
				apply();
			});
			QObject::connect(fixes, &QCheckBox::toggled, fixes, [fixBoxes, apply](bool on)
			{
				if (!on)
					for (const QPointer<QCheckBox>& bp : *fixBoxes)
						if (QCheckBox* box = bp.data(); box && !box->isChecked())
						{
							box->setEnabled(true);
							box->click();   // the page's own handler writes the key
						}
				apply();
			});
			QObject::connect(speedCustom, &QCheckBox::toggled, speedCustom, [speedSpins, apply](bool on)
			{
				if (!on)
					for (const QPointer<QDoubleSpinBox>& sp : speedSpins)
						if (QDoubleSpinBox* spin = sp.data()) spin->setValue(spin->minimum());   // "preset": the page removes the key
				apply();
			});
			if (source)
				QObject::connect(source, qOverload<int>(&QComboBox::currentIndexChanged), values, [apply](int) { apply(); });
			if (enabled)
				QObject::connect(enabled, &QCheckBox::toggled, values, [apply](bool) { apply(); });
			// A profile file chosen or the built-in one restored: the values (and where they come from) change.
			if (profileFile)
				QObject::connect(profileFile, &QLineEdit::textChanged, values, [valuesPtr, recompute](const QString&)
				{
					if (valuesPtr) QTimer::singleShot(0, valuesPtr.data(), [recompute]() { recompute(); });
				});
			for (const char* part : { "profile_browse", "profile_builtin" })
			{
				auto* button = idx ? idx->FindFirst<QPushButton>(root, prefix + Q(part))
					: root->findChild<QPushButton*>(prefix + Q(part));
				if (button)
					QObject::connect(button, &QPushButton::clicked, values, [valuesPtr, recompute]()
					{
						if (valuesPtr) QTimer::singleShot(0, valuesPtr.data(), [recompute]() { recompute(); });
					});
			}

			// ---- Every greyed control says why (owner 2026-10-25) ----
			// One banner above both sub-pages while Dynamic Drive is off; a reason in the tooltip of each control
			// the page greys; the behaviour card lists what is greyed and why; "Contrast where white clips" and
			// "Highest useful contrast" stay visible (greyed, Compensate only) instead of vanishing, so the help
			// line that names them always has its control.
			auto* offNote = Help(QString());
			offNote->setObjectName(ObjectName(QStringLiteral("drivepage.off_note")));
			offNote->setProperty("vpvOffNote", true);
			offNote->setVisible(false);
			column->insertWidget(column->indexOf(pages), offNote);
			const QString projectorPrefix = QString(prefix).replace(QStringLiteral("led_drive"), QStringLiteral("projector"));
			auto* adaptiveBox = adaptive;
			auto* boostChoice = idx ? idx->FindFirst<QComboBox>(root, prefix + QStringLiteral("gamma_boost"))
				: root->findChild<QComboBox*>(prefix + QStringLiteral("gamma_boost"));
			auto* experimentBox = idx ? idx->FindFirst<QCheckBox>(root, prefix + QStringLiteral("ftb_experimental"))
				: root->findChild<QCheckBox*>(prefix + QStringLiteral("ftb_experimental"));
			auto* experimentMethod = idx ? idx->FindFirst<QComboBox>(root, prefix + QStringLiteral("ftb_custom_dim"))
				: root->findChild<QComboBox*>(prefix + QStringLiteral("ftb_custom_dim"));
			// The controls are looked up once (the editor holds thousands of widgets); the refresher keeps pointers.
			using Controls = std::vector<QPointer<QWidget>>;
			auto collect = [root, idx](const QString& pre, std::initializer_list<const char*> keys)
			{
				Controls found;
				for (const char* key : keys)
				{
					const QList<QWidget*> fields = PrefixedRowFields(root, pre, Q(key), idx);
					if (!fields.isEmpty()) found.emplace_back(fields.front());
				}
				return found;
			};
			const Controls driveOffControls = collect(prefix, { "adaptive_gamma", "lookahead", "script_pacing", "script_lookahead", "script_measure_ms", "script_echo_ms" });
			const Controls liftControls = collect(prefix, { "shadow_lift_ansi", "shadow_lift_ansi_ramp_lo", "shadow_lift_ansi_ramp_hi", "shadow_lift_ansi_rate" });
			const Controls boostControls = collect(prefix, { "gamma_boost_knee", "gamma_boost_knee_width" });
			const Controls experimentControls = collect(prefix, { "ftb_custom_dim", "ftb_step_ms", "ftb_custom_start", "ftb_custom_floor" });
			const Controls turnControls = collect(prefix, { "ftb_turn_step" });
			const Controls compensateControls = collect(projectorPrefix, { "cntr_max_usable", "dmd_clip_cntr" });
			QWidget* whiteClips = compensateControls.size() == 2 ? compensateControls[1].data() : nullptr;
			QPointer<QFormLayout> responseFormPtr(whiteClips && whiteClips->parentWidget()
				? qobject_cast<QFormLayout*>(whiteClips->parentWidget()->layout()) : nullptr);
			std::weak_ptr<State> weakState(state);
			QPointer<QLabel> offNotePtr(offNote);
			QPointer<QCheckBox> adaptiveBoxPtr(adaptiveBox);
			QPointer<QComboBox> boostChoicePtr(boostChoice);
			QPointer<QCheckBox> experimentBoxPtr(experimentBox);
			QPointer<QComboBox> experimentMethodPtr(experimentMethod);
			QPointer<QLabel> behaviourReasonsPtr(behaviourReasons);
			QPointer<QWidget> cardConnectionPtr(cardConnection);
			QPointer<QWidget> cardResponsePtr(cardResponse);
			QPointer<QWidget> cardProfilePtr(cardProfile);
			QPointer<QWidget> cardAssistPtr(cardAssist);
			QPointer<QWidget> cardSpeedsPtr(cardSpeeds);
			QPointer<QWidget> cardAdvancedProjectorPtr(cardAdvancedProjector);
			QPointer<QWidget> cardExperimentPtr(cardExperiment);
			auto refreshReasons = [weakState, enabledPtr, sourcePtr, offNotePtr, driveOffControls, liftControls,
				boostControls, experimentControls, turnControls, compensateControls, responseFormPtr,
				adaptiveBoxPtr, boostChoicePtr, experimentBoxPtr, experimentMethodPtr, behaviourReasonsPtr,
				cardConnectionPtr, cardResponsePtr, cardProfilePtr, cardAssistPtr, cardSpeedsPtr,
				cardAdvancedProjectorPtr, cardExperimentPtr]()
			{
				const auto st = weakState.lock();
				const bool original = st && !st->vpvOn;
				const bool driveOn = !enabledPtr || enabledPtr->isChecked();
				const QString chosen = sourcePtr ? sourcePtr->currentData().toString() : QString();
				const bool compensate = chosen == QStringLiteral("compensate");
				if (offNotePtr)
				{
					offNotePtr->setText(original ? QString() : QStringLiteral("Dynamic Drive is off, so the settings below are greyed. Tick "
						"\"Dynamic Drive on\" at the top of Main to use them."));
					offNotePtr->setVisible(!original && !driveOn);
				}
				const QString offWhy = QStringLiteral("Greyed: Dynamic Drive is off (the tick box at the top of Main).");
				for (const QPointer<QWidget>& w : driveOffControls) SetGreyReason(w, driveOn ? QString() : offWhy);
				for (const QPointer<QWidget>& card : { cardConnectionPtr, cardResponsePtr, cardProfilePtr, cardAssistPtr,
					cardSpeedsPtr, cardAdvancedProjectorPtr, cardExperimentPtr })
					SetGreyReason(card, driveOn ? QString() : offWhy);
				// The LED profile and the speeds preset stay on Main (owner 2026-10-25); a command source that does not
				// use them greys them with the reason instead of hiding them.
				const bool ownSource = compensate || chosen == QStringLiteral("internal_script");
				if (cardProfilePtr)
				{
					cardProfilePtr->setVisible(true);
					cardProfilePtr->setEnabled(driveOn && ownSource);
					SetGreyReason(cardProfilePtr, !driveOn ? offWhy : ownSource ? QString() :
						QStringLiteral("Greyed: used only with VP's copy of your script or Compensate (choose one above)."));
				}
				if (cardSpeedsPtr)
				{
					cardSpeedsPtr->setVisible(true);
					cardSpeedsPtr->setEnabled(driveOn && compensate);
					SetGreyReason(cardSpeedsPtr, !driveOn ? offWhy : compensate ? QString() :
						QStringLiteral("Greyed: used only with the Compensate command source (choose it above)."));
				}
				const bool adaptiveOn = !adaptiveBoxPtr || adaptiveBoxPtr->isChecked();
				const QString liftWhy = QStringLiteral("Greyed: used only when Adaptive gamma is on (tick it above).");
				for (const QPointer<QWidget>& w : liftControls) SetGreyReason(w, adaptiveOn ? QString() : liftWhy);
				const QString boost = boostChoicePtr ? boostChoicePtr->currentData().toString() : QString();
				const bool boostOn = !boost.isEmpty() && boost != QStringLiteral("off");
				const QString boostWhy = QStringLiteral("Greyed: used only when the Gamma boost is on (choose 2.4 above).");
				for (const QPointer<QWidget>& w : boostControls) SetGreyReason(w, boostOn ? QString() : boostWhy);
				const bool experimentOn = !experimentBoxPtr || experimentBoxPtr->isChecked();
				const QString experimentWhy = QStringLiteral("Greyed: tick \"Experimental: deeper fade to black\" first.");
				for (const QPointer<QWidget>& w : experimentControls) SetGreyReason(w, experimentOn ? QString() : experimentWhy);
				const bool turns = experimentMethodPtr && experimentMethodPtr->currentData().toString() == QStringLiteral("turns");
				for (const QPointer<QWidget>& w : turnControls)
					SetGreyReason(w, !experimentOn ? experimentWhy : turns ? QString() :
						QStringLiteral("Greyed: used only when the colours take turns (choose that Method)."));
				// Compensate-only response values: shown, greyed with the reason.
				const QString compensateWhy = QStringLiteral("Greyed: used only with the Compensate command source (choose it on Main).");
				for (const QPointer<QWidget>& w : compensateControls)
					if (w)
					{
						if (responseFormPtr) responseFormPtr->setRowVisible(w, true);
						w->setEnabled(compensate);
						SetGreyReason(w, compensate ? QString() : compensateWhy);
					}
				QStringList reasons;
				if (!adaptiveOn) reasons << QStringLiteral("Shadow lift is greyed: it needs Adaptive gamma, which is off.");
				if (!boostOn) reasons << QStringLiteral("The gamma boost's dark-protection values are greyed: the Gamma boost is Off.");
				if (behaviourReasonsPtr)
				{
					behaviourReasonsPtr->setText(reasons.join(QLatin1Char(' ')));
					behaviourReasonsPtr->setVisible(!reasons.isEmpty());
				}
			};
			refreshReasons();
			for (QObject* trigger : { static_cast<QObject*>(source), static_cast<QObject*>(enabled), static_cast<QObject*>(adaptiveBox),
				static_cast<QObject*>(boostChoice), static_cast<QObject*>(experimentBox), static_cast<QObject*>(experimentMethod) })
			{
				if (!trigger) continue;
				if (trigger == source || trigger == boostChoice || trigger == experimentMethod)
					QObject::connect(static_cast<QComboBox*>(trigger), qOverload<int>(&QComboBox::currentIndexChanged), pages, [refreshReasons](int) { refreshReasons(); });
				else
					QObject::connect(static_cast<QCheckBox*>(trigger), &QCheckBox::toggled, pages, [refreshReasons](bool) { refreshReasons(); });
			}
			// The Original pathway switch and anything else that changes while the page is shown.
			auto* reasonTimer = new QTimer(pages);
			reasonTimer->setInterval(1000);
			QPointer<QWidget> pagesPtr(pages);
			QObject::connect(reasonTimer, &QTimer::timeout, pages, [pagesPtr, reasonTimer, refreshReasons]()
			{
				if (!pagesPtr || !IsAttachedAndVisible(pagesPtr))
				{
					reasonTimer->stop();
					return;
				}
				refreshReasons();
			});
			BindVisibilityTimer(pages, reasonTimer);
			if (state) state->refreshers.push_back([refreshReasons](const std::shared_ptr<State>&) { refreshReasons(); });
			return pages;
		}

		// The VP-V page fits the default window (no sideways scroll): drop-downs size to a short text
		// (the popup still shows the whole entry), long form rows wrap their field under the label,
		// and the tab rows scroll instead of widening the page.
		void FitWidth(QWidget* root)
		{
			// GENERAL-REF: UI layout budget for the 760x540 minimum dialog minus the 168px sidebar (~592px, ~558px scroll viewport,
			// ~520px card interior; not video resolution). Derive the combo, label-wrap, and radio-stack thresholds from that budget.
			constexpr int kComboMinChars = 10;     // ~95px: fits two combos + labels inside the 558px viewport
			constexpr int kLabelWrapChars = 40;    // ~240px at 9pt UI font: wraps prose before card edges
			constexpr int kLabelWrapPx = 340;      // ~60% of 558px viewport (~65% of 520px card interior)
			constexpr int kRadioStackPx = 360;     // ~65% of 558px viewport: stacks multi-radio rows before overflow
			for (QComboBox* combo : root->findChildren<QComboBox*>())
			{
				combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
				const int cur = combo->minimumContentsLength();
				if (cur <= 0 || cur > kComboMinChars)
					combo->setMinimumContentsLength(kComboMinChars);
			}
			for (QTabWidget* tabs : root->findChildren<QTabWidget*>())
			{
				tabs->setUsesScrollButtons(true);
				tabs->tabBar()->setExpanding(false);
			}
			for (QLabel* label : root->findChildren<QLabel*>())
			{
				if (label->wordWrap()) continue;
				const QString text = label->text();
				if (text.isEmpty()) continue;
				if (text.size() > kLabelWrapChars)
				{
					label->setWordWrap(true);
					continue;
				}
				if (label->textFormat() == Qt::RichText ||
					(label->textFormat() == Qt::AutoText && Qt::mightBeRichText(text)))
				{
					if (label->sizeHint().width() > kLabelWrapPx)
						label->setWordWrap(true);
					continue;
				}
				const QMargins m = label->contentsMargins();
				const int estWidth = label->fontMetrics().horizontalAdvance(text) + m.left() + m.right() + label->margin() * 2;
				if (estWidth > kLabelWrapPx)
					label->setWordWrap(true);
			}
			// A row of choice buttons wider than ~65% of the minimum viewport stacks them top to bottom.
			QList<QHBoxLayout*> wide;
			for (QHBoxLayout* row : root->findChildren<QHBoxLayout*>())
			{
				int radios = 0;
				for (int i = 0; i < row->count(); ++i)
					radios += qobject_cast<QRadioButton*>(row->itemAt(i)->widget()) ? 1 : 0;
				if (radios >= 2 && (std::max)(row->minimumSize().width(), row->sizeHint().width()) >= kRadioStackPx) wide << row;
			}
			for (QHBoxLayout* row : wide)
			{
				QList<QWidget*> widgets;
				for (int i = 0; i < row->count(); ++i)
					if (QWidget* item = row->itemAt(i)->widget()) widgets << item;
				auto* column = new QVBoxLayout;
				column->setContentsMargins(0, 0, 0, 0);
				column->setSpacing(4);
				if (auto* parent = qobject_cast<QBoxLayout*>(row->parent()))
				{
					const int index = parent->indexOf(row);
					delete parent->takeAt(index);   // the row layout itself (its widgets stay)
					parent->insertLayout(index, column);
				}
				else if (QWidget* owner = row->parentWidget(); owner && owner->layout() == row)
				{
					delete row;
					owner->setLayout(column);
				}
				else
				{
					delete column;
					continue;
				}
				for (QWidget* item : widgets) column->addWidget(item, 0, Qt::AlignLeft);
			}
			// Forms: each field under its label (the cards are narrow; a label beside a wide field would
			// widen the page), the same on every card.
			for (QFormLayout* form : root->findChildren<QFormLayout*>())
				form->setRowWrapPolicy(QFormLayout::WrapAllRows);
		}

	}

	namespace
	{
		void MarkRetirementsIn(QWidget* root, const WidgetNameIndex* index = nullptr)
		{
			if (!root) return;
			WidgetNameIndex localIdx;
			if (!index || index->Empty())
			{
				localIdx.Rebuild(root);
				index = &localIdx;
			}
			const Table& table = TierTable();
			for (const Retirement& r : table.retirements)
				for (QWidget* w : UpstreamControls(root, Q(r.section), Q(r.key), index))
				{
					if (w->property("vpvRetirementMarked").toBool()) continue;
					w->setProperty("vpvRetirementMarked", true);
					w->setToolTip((w->toolTip().isEmpty() ? QString() : w->toolTip() + QStringLiteral("\n\n")) + RetirementTip(table, r));
				}
		}

		void ApplyManagedInImpl(const Host& host, QWidget* root, bool vpvOn, const WidgetNameIndex* index, bool runOrigOnly = true)
		{
			if (!root || !host.upstreamControlName) return;
			WidgetNameIndex localIdx;
			if (!index || index->Empty())
			{
				localIdx.Rebuild(root);
				index = &localIdx;
			}
			// W23-REG-H5 / W23-C2-S5-M1: order Original-only restore BEFORE managed-apply when switching
			// Original -> VP-V (and managed-restore BEFORE Original-only disable when switching VP-V -> Original),
			// skipping tier-owned InKeyHome controls. H3: the VP-V card controls (switch, text and number rows)
			// carry vpvOrigKey themselves: each VP-V key has one control, so the card control gets the tooltip.
			const QString origPrefix = QStringLiteral("Disabled on the Original pathway (VP-V addition; overridden at runtime).");
			auto applyOrigOnly = [&](bool restore)
			{
				for (QWidget* w : root->findChildren<QWidget*>())
				{
					if (!w) continue;
					const bool origDis = w->property("vpvOrigDisabled").toBool();
					if (restore ? !origDis : origDis) continue;
					if (!w->property("vpvOrigKey").isValid() || InKeyHome(w)) continue;
					if (!restore)
					{
						w->setProperty("vpvOrigWasEnabled", !w->testAttribute(Qt::WA_ForceDisabled));
						w->setProperty("vpvOrigToolTip", w->toolTip());
						w->setProperty("vpvOrigDisabled", true);
						w->setEnabled(false);
						if (!w->toolTip().startsWith(origPrefix))
							w->setToolTip(origPrefix + (w->toolTip().isEmpty() ? QString() : QStringLiteral("\n\n") + w->toolTip()));
					}
					else
					{
						w->setEnabled(w->property("vpvOrigWasEnabled").toBool());
						w->setToolTip(w->property("vpvOrigToolTip").toString());
						w->setProperty("vpvOrigDisabled", false);
					}
				}
			};
			if (vpvOn && runOrigOnly) applyOrigOnly(true);
			auto applyManagedByName = [&](const QString& name, const QString& prefix)
			{
				if (name.isEmpty()) return;
				for (QWidget* w : index->ByName(root, name))
				{
					if (w->objectName().startsWith(QStringLiteral("vpv.")) || (vpvOn && InKeyHome(w))) continue;
					const bool managed = w->property("vpvManaged").toBool();
					if (vpvOn && !managed)
					{
						w->setProperty("vpvWasEnabled", !w->testAttribute(Qt::WA_ForceDisabled));
						w->setProperty("vpvToolTip", w->toolTip());
						w->setProperty("vpvManaged", true);
						w->setEnabled(false);
						w->setToolTip(prefix + (w->toolTip().isEmpty() ? QString() : QStringLiteral("\n\n") + w->toolTip()));
					}
					else if (!vpvOn && managed)
					{
						w->setEnabled(w->property("vpvWasEnabled").toBool());
						w->setToolTip(w->property("vpvToolTip").toString());
						w->setProperty("vpvManaged", false);
					}
				}
			};
			const QString genericPrefix = QStringLiteral("Managed by VP-V: change it on the VP-V page (or switch VP-V to the "
				"Original pathway).");
			std::set<std::string> keys = ManagedKeys(TierTable());
			for (const std::string& key : keys)
			{
				// The key's control itself (exact name). Its parts (".engine" buttons, ".check" boxes beside a
				// hidden combo) stay as upstream built them: inside VP-V cards their rows are hidden instead.
				applyManagedByName(host.upstreamControlName(QString::fromStdString(key)), genericPrefix);
			}
			// Wave B (T-A5): Bill's Dither target depth (vprenderer.scaling / display_bit_depth) is managed by Output depth on VP-V
			// and restored cleanly when switching back to the Original pathway.
			applyManagedByName(QStringLiteral("config.vprenderer.scaling.display_bit_depth"),
				QStringLiteral("Managed by VP-V: use Output depth on the VP-V > Output > Main tab (or switch VP-V to the "
					"Original pathway)."));
			if (!vpvOn && runOrigOnly) applyOrigOnly(false);
		}
	}

	void MarkRetirements(const Host& host)
	{
		MarkRetirementsIn(host.upstreamRoot);
	}

	bool PathwayIsVpv(const Host& host)
	{
		const Table& table = TierTable();
		// The renderer's precedence: [vpv] -> [vprenderer] -> [vpvr.display] -> [display].
		QString v = host.value ? host.value(Q(table.section), Q(table.pathwayKey)).trimmed() : QString();
		if (v.isEmpty() && host.value) v = host.value(QStringLiteral("vprenderer"), Q(table.pathwayKey)).trimmed();
		if (v.isEmpty() && host.value) v = host.value(QStringLiteral("vpvr.display"), Q(table.pathwayKey)).trimmed();
		if (v.isEmpty() && host.value) v = host.value(QStringLiteral("display"), Q(table.pathwayKey)).trimmed();
		if (v.isEmpty()) v = Q(table.pathwayDefault);
		// pipeline_original_pathway on = the Original pathway (ADR-0019); off/absent = VP-V.
		return v.compare(QStringLiteral("on"), Qt::CaseInsensitive) != 0;
	}

	int LiveSectionStateCount()
	{
		return (std::max)(
			g_liveShellStateCount.load(std::memory_order_relaxed),
			g_liveBodyStateCount.load(std::memory_order_relaxed));
	}

	std::uint64_t DeferredHiddenPopupEventCount()
	{
		return g_deferredHiddenPopupEvents.load(std::memory_order_relaxed);
	}

	void ApplyManagedState(const Host& host, bool vpvOn)
	{
		ApplyManagedIn(host, host.upstreamRoot, vpvOn);
	}

	void ApplyManagedIn(const Host& host, QWidget* root, bool vpvOn)
	{
		ApplyManagedInImpl(host, root, vpvOn, nullptr);
	}

	QString SectionStyleSheetForMode(bool highContrast)
	{
		if (highContrast)
		{
			// High-contrast mode: structural/layout rules ONLY (zero hex colors, zero dark-theme
			// color/background overrides so system High-Contrast palette remains intact).
			// Every rule selector contains [vpv for 100% Bill-page isolation.
			return QStringLiteral(
				"/* vpv-section-style-begin */\n"
				"QPushButton[nav=\"true\"][vpvChild=\"true\"] { padding-left: 26px; }\n"
				"QWidget[vpvSection=\"true\"] QToolButton { border-radius: 4px; padding: 3px 8px; }\n"
				"QWidget[vpvSection=\"true\"] QToolButton[profileSection=\"true\"] { min-height: 30px; border-radius: 5px; padding: 4px 9px; text-align: left; font-weight: 600; }\n"
				"QWidget[vpvSection=\"true\"] QTabBar QToolButton { border-radius: 3px; padding: 0px; }\n"
				"QWidget[vpvDrivePage=\"true\"] QTabWidget::pane { border: 0; background: transparent; }\n"
				"QFrame[vpvCard=\"true\"] { border-radius: 6px; }\n"
				"QLabel[vpvCardHeading=\"true\"] { font-size: 14px; font-weight: 650; }\n"
				"QLabel[vpvSetBy=\"true\"] { font-size: 11px; }\n"
				"QTabWidget[vpvSubTabs=\"true\"]::pane { border: 0; background: transparent; }\n"
				"QTabWidget[vpvSubTabs=\"true\"] > QTabBar::tab { min-width: 0px; padding: 6px 10px; }\n"
				"QTabWidget[vpvUnitsTabs=\"true\"]::pane { border: 0; background: transparent; }\n"
				"QTabWidget[vpvUnitsTabs=\"true\"] > QTabBar::tab { min-width: 0px; padding: 6px 10px; }\n"
				"QWidget[vpvSection=\"true\"] QLabel[vpvOriginalNote=\"true\"] { padding: 8px; border-radius: 5px; }\n"
				"QWidget[vpvSection=\"true\"] QLabel[vpvOffNote=\"true\"] { padding: 8px; border-radius: 5px; }\n"
				"QWidget[vpvSection=\"true\"] QProgressBar[vpvBudgetBar=\"true\"] { min-height: 18px; text-align: center; }\n"
				"/* vpv-section-style */\n");
		}
		// Property-scoped VP-V stylesheet installed ONCE on qApp before widgets are created:
		// zero per-window or per-widget QStyleSheetStyle trees (no post-build StyleChange cascades,
		// no stylesheet re-merging during reparenting, zero effect on Bill's pages).
		// Every rule selector contains [vpv for 100% Bill-page isolation.
		return QStringLiteral(
			"/* vpv-section-style-begin */\n"
			"QPushButton[nav=\"true\"][vpvChild=\"true\"] { padding-left: 26px; }\n"
			"QLineEdit[vpvPairError=\"true\"] { color: #ff8a8a; }\n"
			"QWidget[vpvSection=\"true\"] QToolButton { color: #dce8f2; background: #142334; border: 1px solid #2b4258; border-radius: 4px; padding: 3px 8px; }\n"
			"QWidget[vpvSection=\"true\"] QToolButton:hover { background: #1a2e42; }\n"
			"QWidget[vpvSection=\"true\"] QToolButton:disabled { color: #6f8396; }\n"
			"QWidget[vpvSection=\"true\"] QToolButton[profileSection=\"true\"] { min-height: 30px; color: #d9e7f2; background: #111d29; border: 1px solid #2b4258; border-radius: 5px; padding: 4px 9px; text-align: left; font-weight: 600; }\n"
			"QWidget[vpvSection=\"true\"] QToolButton[profileSection=\"true\"]:hover { background: #162839; }\n"
			"QWidget[vpvSection=\"true\"] QToolButton[profileSection=\"true\"]:focus { border: 1px solid #3b9ce5; }\n"
			"QWidget[vpvSection=\"true\"] QToolButton[profileSection=\"true\"]:disabled { color: #6f8396; }\n"
			"QWidget[vpvSection=\"true\"] QTabBar QToolButton { color: #dce8f2; background: #142536; border: 1px solid #3a5269; border-radius: 3px; padding: 0px; }\n"
			"QWidget[vpvSection=\"true\"] QTabBar QToolButton:hover { background: #203c53; }\n"
			"QWidget[vpvSection=\"true\"] QTabBar QToolButton:disabled { color: #63798c; background: #101923; }\n"
			"QWidget[vpvDrivePage=\"true\"] QTabWidget::pane { border: 0; background: transparent; }\n"
			"QFrame[vpvCard=\"true\"] { background: #0c1620; border: 1px solid #22384c; border-radius: 6px; }\n"
			"QLabel[vpvCardHeading=\"true\"] { font-size: 14px; font-weight: 650; }\n"
			"QWidget[vpvSection=\"true\"] QLabel[vpvCardHeading=\"true\"] { color: #f0f6fb; }\n"
			"QWidget[vpvSection=\"true\"] QLabel[vpvCardHeading=\"true\"]:disabled { color: #7f95a8; }\n"
			"QLabel[vpvSetBy=\"true\"] { color: #8fa6bb; font-size: 11px; }\n"
			"QLabel[vpvSetBy=\"true\"]:disabled { color: #6f8396; }\n"
			"QTabWidget[vpvSubTabs=\"true\"]::pane { border: 0; background: transparent; }\n"
			"QTabWidget[vpvSubTabs=\"true\"] > QTabBar::tab { min-width: 0px; padding: 6px 10px; }\n"
			"QTabWidget[vpvUnitsTabs=\"true\"]::pane { border: 0; background: transparent; }\n"
			"QTabWidget[vpvUnitsTabs=\"true\"] > QTabBar::tab { min-width: 0px; padding: 6px 10px; }\n"
			"QWidget[vpvSection=\"true\"] QLabel[vpvOriginalNote=\"true\"] { background: #3a2a10; color: #ffd58a; padding: 8px; border-radius: 5px; }\n"
			"QWidget[vpvSection=\"true\"] QLabel[vpvOffNote=\"true\"] { background: #1d2a38; color: #cfe0ef; padding: 8px; border-radius: 5px; }\n"
			"QWidget[vpvSection=\"true\"] QLabel[vpvPrecisionNote=\"true\"] { color: #e0a040; }\n"
			"QWidget[vpvSection=\"true\"] QProgressBar[vpvBudgetBar=\"true\"] { background: #101923; color: #e6f0f8; border: 1px solid #2b4258; border-radius: 4px; min-height: 18px; text-align: center; }\n"
			"QWidget[vpvSection=\"true\"] QProgressBar[vpvBudgetBar=\"true\"]::chunk { background: #1f5c99; border-radius: 3px; }\n"
			"/* vpv-section-style */\n");
	}

	void EnsureSectionStyleSheet()
	{
		if (!qApp) return;
		const QString existing = qApp->styleSheet();
		if (existing.contains(QStringLiteral("/* vpv-section-style */"))) return;
		const QString sheet = SectionStyleSheetForMode(IsHighContrastEnabled());
		qApp->setStyleSheet(existing.isEmpty() ? sheet
			: existing + QLatin1Char('\n') + sheet);
	}

	namespace
	{
		// Holds reusable body references on vpv.units so RebindSectionShell can move vpv.units
		// into a brand-new vpv.section shell while the old shell + its ShellState are
		// parked pending DeferredDelete.
		struct SectionShellHolder final : QObject
		{
			explicit SectionShellHolder(QObject* parent) : QObject(parent)
			{
				setObjectName(QStringLiteral("vpv.internal.shellHolder"));
			}
			std::shared_ptr<State> state;
			QPointer<QTabWidget> tabs;
			int devTabIdx = -1;
			QPointer<QWidget> content;
			QPointer<QLabel> fallbacks;
			QPointer<QWidget> drivePage;
			QPointer<QWidget> driveOriginalNote;
			std::function<void()> mirror;
		};

		std::function<void(bool)> MakeApplyPathwayFn(
			const std::shared_ptr<State>& state,
			QPointer<QWidget> contentPtr,
			QPointer<QWidget> originalNotePtr,
			QPointer<QWidget> originalOpenCalPtr,
			QPointer<QWidget> drivePagePtr,
			QPointer<QWidget> driveOriginalNotePtr)
		{
			return [state, contentPtr, originalNotePtr, originalOpenCalPtr, drivePagePtr, driveOriginalNotePtr](bool vpvOn)
			{
				state->vpvOn = vpvOn;
				if (originalNotePtr) originalNotePtr->setVisible(!vpvOn);
				if (originalOpenCalPtr) originalOpenCalPtr->setVisible(!vpvOn);
				// Dynamic Drive is a VP addition: off (and its page disabled) in the Original pathway.
				// Calibration stays usable on both pathways with an inline note on Original (GEM-050, owner Q5).
				WidgetNameIndex localUpIdx, localRootIdx;
				const bool upstreamContainsRoot = state->host.upstreamRoot && state->root &&
					(state->host.upstreamRoot == state->root || state->host.upstreamRoot->isAncestorOf(state->root));
				const WidgetNameIndex* upIdx = !state->upstreamIndex.Empty() ? &state->upstreamIndex : nullptr;
				const WidgetNameIndex* rtIdx = !state->rootIndex.Empty() ? &state->rootIndex : nullptr;
				if (!upIdx && state->host.upstreamRoot) { localUpIdx.Rebuild(state->host.upstreamRoot); upIdx = &localUpIdx; }
				if (!rtIdx && state->root)
				{
					if (upstreamContainsRoot && upIdx == &localUpIdx)
						rtIdx = upIdx;
					else
					{
						localRootIdx.Rebuild(state->root);
						rtIdx = &localRootIdx;
					}
				}
				// GEM-037: refresh [shortcuts] global_actions placeholder on pathway toggle without writing absent keys.
				if (auto* globalActions = rtIdx ? rtIdx->FindFirst<QLineEdit>(state->root, QStringLiteral("config.shortcuts.global_actions")) : nullptr)
				{
					if (globalActions->property("vpvExplicitOverride").toBool() && globalActions->text().trimmed().isEmpty())
						globalActions->setPlaceholderText(QStringLiteral("Explicitly none (click Reset to restore pathway default)"));
					else
						globalActions->setPlaceholderText(vpvOn ?
							QStringLiteral("Default: state_report (for example: state_report, config_editor, toggle_noui)") :
							QStringLiteral("Default: none (Original pathway; for example: config_editor, toggle_noui)"));
				}
				if (QWidget* drive = drivePagePtr ? drivePagePtr.data()
					: (upIdx ? upIdx->FindFirst<QWidget>(state->host.upstreamRoot, ObjectName(QStringLiteral("drivepage.pages"))) : nullptr))
					drive->setEnabled(vpvOn);
				if (QWidget* note = driveOriginalNotePtr ? driveOriginalNotePtr.data()
					: (upIdx ? upIdx->FindFirst<QWidget>(state->host.upstreamRoot, ObjectName(QStringLiteral("drivepage.original_note"))) : nullptr))
					note->setVisible(!vpvOn);
				if (QWidget* calNote = upIdx ? upIdx->FindFirst<QWidget>(state->host.upstreamRoot, QStringLiteral("calibration.original_note")) : nullptr)
					calNote->setVisible(!vpvOn);
				// Restore-ordering invariant (P-CONFIG H3):
				//  - On VP-V: restore Original-only overrides first, then re-enable state->own/tabs/content, then refresh locks.
				//  - On Original: refresh locks first while pre-Original enabled state is intact, then apply Original-only
				//    disable + tooltip BEFORE force-disabling state->own/tabs/content so vpvOrigWasEnabled is never polluted.
				if (vpvOn)
				{
					ApplyManagedInImpl(state->host, state->host.upstreamRoot, true, upIdx, true);
					if (!(upstreamContainsRoot && rtIdx == upIdx))
						ApplyManagedInImpl(state->host, state->root, true, rtIdx, !upstreamContainsRoot);
					for (const QPointer<QWidget>& w : state->own)
						if (w) w->setEnabled(!w->property("contentGateIgnored").toBool());
					for (const QPointer<QWidget>& tab : state->vpvOnlyTabs)
						if (tab) tab->setEnabled(true);
					if (contentPtr) contentPtr->setEnabled(true);
					ApplyManagedRows(state, true, upIdx, rtIdx);
					state->RefreshAll();
					ApplyF106OverrideNotices(state, true, upIdx, rtIdx);
				}
				else
				{
					state->RefreshAll();
					ApplyManagedInImpl(state->host, state->host.upstreamRoot, false, upIdx, true);
					if (!(upstreamContainsRoot && rtIdx == upIdx))
						ApplyManagedInImpl(state->host, state->root, false, rtIdx, !upstreamContainsRoot);
					for (const QPointer<QWidget>& w : state->own)
						if (w) w->setEnabled(false);
					for (const QPointer<QWidget>& tab : state->vpvOnlyTabs)
						if (tab) tab->setEnabled(false);
					if (contentPtr) contentPtr->setEnabled(false);
					ApplyManagedRows(state, false, upIdx, rtIdx);
					ApplyF106OverrideNotices(state, false, upIdx, rtIdx);
				}
			};
		}

		void BindFallbacksTimer(QWidget* root, QLabel* fallbacks, const std::function<void()>& mirror,
			const std::shared_ptr<ShellState>& shell)
		{
			if (!root || !fallbacks || !shell) return;
			for (QTimer* existing : fallbacks->findChildren<QTimer*>(QString(), Qt::FindDirectChildrenOnly))
			{
				existing->stop();
				delete existing;
			}
			if (mirror) mirror();
			auto* timer = new QTimer(fallbacks);
			timer->setInterval(1000);
			QPointer<QWidget> rootPtr(root);
			std::weak_ptr<ShellState> weakShell(shell);
			QObject::connect(timer, &QTimer::timeout, fallbacks, [mirror, weakShell, rootPtr, timer]()
			{
				const auto sh = weakShell.lock();
				if (!rootPtr || !sh || !sh->IsCurrent() || !IsAttachedAndVisible(rootPtr))
				{
					timer->stop();
					return;
				}
				if (mirror) mirror();
				sh->body->RefreshAll();
			});
			BindVisibilityTimer(root, timer);
		}

		struct ShellHeaderWidgets
		{
			QComboBox* pathway = nullptr;
			QComboBox* profile = nullptr;
			QCheckBox* devToggle = nullptr;
			QLabel* originalNote = nullptr;
			QPushButton* originalOpenCal = nullptr;
			std::function<void()> fillPicker;
		};

		ShellHeaderWidgets BuildShellHeader(QWidget* root, QVBoxLayout* layout,
			const std::shared_ptr<ShellState>& shell, const Host& host,
			HiddenComboPopupCoalescer* popupCoalescer)
		{
			const std::shared_ptr<State>& state = shell->body;
			ShellHeaderWidgets out;
			// Pathway: VP-V (our units) or Original (upstream exactly as upstream).
			auto* pathway = new QComboBox;
			pathway->setObjectName(ObjectName(QStringLiteral("pathway")));
			pathway->setAccessibleName(QStringLiteral("Pathway"));
			pathway->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
			pathway->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
			pathway->setMinimumContentsLength(6);
			if (popupCoalescer) popupCoalescer->WatchCombo(pathway);
			pathway->addItem(QStringLiteral("VP-V pathway"), QStringLiteral("off"));
			pathway->addItem(QStringLiteral("Original (Bill's)"), QStringLiteral("on"));
			pathway->setToolTip(QStringLiteral(
				"VP-V: the settings below own the units they list, and the matching controls on the other pages are greyed "
				"(\"Managed by VP-V\"). Original: VP-V settings are disabled and the other pages behave exactly "
				"as upstream. In the renderer, Original switches every VP addition off and runs the mixed stages in their "
				"upstream form (ADR-0019). Stored as [vpv] pipeline_original_pathway."));
			// Compact header strip: row 1 holds Pathway + Profile; row 2 holds the developer-tools toggle
			// so the page stays comfortably within 760px window width.
			auto* stripCol = new QVBoxLayout;
			stripCol->setContentsMargins(0, 0, 0, 0);
			stripCol->setSpacing(4);
			auto* strip = new QHBoxLayout;
			strip->setContentsMargins(0, 0, 0, 0);
			strip->addWidget(new QLabel(QStringLiteral("Pathway")));
			strip->addWidget(pathway, 1);
			strip->addSpacing(14);
			stripCol->addLayout(strip);
			layout->addLayout(stripCol);

			auto* originalNote = Help(QStringLiteral("<b>Original pathway: every VP-V addition is OFF.</b> The values below are "
				"kept for when you switch back, but none of them is used now. Bill's own settings are on his pages (VP "
				"Renderer, DirectShow, General). Settings on the <b>System</b> tab and Display calibration remain usable."));
			originalNote->setTextFormat(Qt::RichText);
			originalNote->setProperty("vpvOriginalNote", true);
			originalNote->setObjectName(ObjectName(QStringLiteral("original_note")));
			originalNote->setVisible(false);
			layout->addWidget(originalNote);
			QPushButton* originalOpenCal = nullptr;
			if (host.openPage)
			{
				// GEM-050 (owner Q5 option 1): Calibration stays reachable from VP-V even when Original pathway
				// disables VP-V-only tabs (aligning Open Calibration with the Calibration sidebar leaf).
				originalOpenCal = new QPushButton(QStringLiteral("Open Calibration"));
				originalOpenCal->setObjectName(ObjectName(QStringLiteral("original.open_calibration")));
				originalOpenCal->setMaximumWidth(220);
				originalOpenCal->setToolTip(QStringLiteral("Display calibration (3D LUTs) works on both pathways; Dynamic Drive and room-light runs do nothing on Original."));
				originalOpenCal->setVisible(false);
				QObject::connect(originalOpenCal, &QPushButton::clicked, originalOpenCal, [shell]()
				{
					if (!shell->IsCurrent()) return;
					if (shell->body->host.openPage) shell->body->host.openPage(QStringLiteral("Calibration"));
				});
				layout->addWidget(originalOpenCal);
			}

			// The renderer profile. It follows the Rendering page's profile list, whose selected profile
			// the moved upstream rows edit (one current renderer profile on both pages).
			auto* profile = new QComboBox;
			profile->setObjectName(ObjectName(QStringLiteral("profile")));
			profile->setAccessibleName(QStringLiteral("Renderer profile"));
			profile->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
			profile->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
			profile->setMinimumContentsLength(6);
			profile->setToolTip(QStringLiteral("The renderer profile this page edits (the same one the Rendering page shows). "
				"A named profile inherits every setting it does not set from the default profile; profile rules choose the "
				"profile (e.g. per frame rate)."));
			if (popupCoalescer) popupCoalescer->WatchCombo(profile);
			if (host.upstreamRoot && host.upstreamControlName)
			{
				const QString listName = host.upstreamControlName(QStringLiteral("profiles"));
				state->upstreamList = !state->upstreamIndex.Empty()
					? state->upstreamIndex.FindFirst<QListWidget>(host.upstreamRoot, listName)
					: host.upstreamRoot->findChild<QListWidget*>(listName);
			}
			auto fillPicker = [shell, profile]()
			{
				if (!shell->IsCurrent()) return;
				const std::shared_ptr<State>& st = shell->body;
				QStringList sections, names;
				if (st->upstreamList)
					for (int i = 0; i < st->upstreamList->count(); ++i)
					{
						QListWidgetItem* item = st->upstreamList->item(i);
						sections << item->data(Qt::UserRole).toString();
						const QString roleLabel = item->data(Qt::UserRole + 1).toString();
						names << (roleLabel.isEmpty() ? item->text() : roleLabel);
					}
				if (sections.isEmpty())
				{
					sections = st->host.profileSections ? st->host.profileSections(kDefaultProfile) : QStringList();
					if (sections.isEmpty()) sections << kDefaultProfile;
					for (const QString& section : sections)
						names << (section.compare(kDefaultProfile, Qt::CaseInsensitive) == 0 ? QStringLiteral("(unnamed)") :
							section.mid(kDefaultProfile.size() + 1));
				}
				const QSignalBlocker blocker(profile);
				profile->clear();
				for (int i = 0; i < sections.size(); ++i)
					profile->addItem(i == 0 ? QStringLiteral("%1 (default profile)").arg(names[i]) : names[i], sections[i]);
				st->defaultProfile = sections.front();
				if (st->upstreamList && st->upstreamList->currentItem())
					st->profile = st->upstreamList->currentItem()->data(Qt::UserRole).toString();
				int index = profile->findData(st->profile, Qt::UserRole, Qt::MatchFixedString);
				if (index < 0) { index = 0; st->profile = sections.front(); }
				profile->setCurrentIndex(index);
			};
			fillPicker();
			auto* profileLabel = new QLabel(QStringLiteral("Profile"));
			profileLabel->setToolTip(QStringLiteral("One renderer profile for both pages: choosing it here selects it in VP Renderer > Rendering, and the other way round."));
			strip->addWidget(profileLabel);
			strip->addWidget(profile, 1);
			QPushButton* liveToggle = nullptr;
			if (host.useProfileLive)
			{
				// Live switch (#4): the profile picker's own "Use in VP" button; it selects the shown profile in the running VP.
				liveToggle = new QPushButton(QStringLiteral("Use in VP"));
				liveToggle->setObjectName(ObjectName(QStringLiteral("profile.live_toggle")));
				liveToggle->setAccessibleDescription(QStringLiteral(
					"Switches the selected profile in the running VideoProcessor, using its saved configuration."));
				liveToggle->setToolTip(QStringLiteral(
					"Takes effect in VideoProcessor at once and is remembered when VP restarts. Needs a running target."));
				liveToggle->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
				state->liveToggle = liveToggle;
				QObject::connect(liveToggle, &QPushButton::clicked, liveToggle, [shell]()
				{
					if (!shell->IsCurrent()) return;
					if (shell->body->host.useProfileLive) shell->body->host.useProfileLive(shell->body->profile);
				});
				auto syncLiveToggle = [](const std::shared_ptr<State>& st)
				{
					if (!st || !st->liveToggle) return;
					const bool active = st->host.isProfileActive && st->host.isProfileActive(st->profile);
					const bool available = st->host.liveTargetAvailable ? st->host.liveTargetAvailable() : true;
					st->liveToggle->setText(active ? QStringLiteral("In use in VP") : QStringLiteral("Use in VP"));
					st->liveToggle->setEnabled(available && !active);
				};
				if (!state->liveToggleRefresherRegistered)
				{
					state->liveToggleRefresherRegistered = true;
					state->refreshers.push_back(syncLiveToggle);
				}
				if (host.watchActiveProfile)
				{
					std::weak_ptr<ShellState> weakShell = shell;
					host.watchActiveProfile(liveToggle, [weakShell, syncLiveToggle]()
					{
						if (auto sh = weakShell.lock(); sh && sh->IsCurrent())
							syncLiveToggle(sh->body);
					});
				}
			}
			else
			{
				state->liveToggle = nullptr;
			}
			auto* devToggle = new QCheckBox(QStringLiteral("Show developer tools"));
			devToggle->setObjectName(ObjectName(QStringLiteral("developer.toggle")));
			devToggle->setChecked(false);
			devToggle->setToolTip(QStringLiteral("Show the Developer tab (pipeline overrides, camera diagnostics, measured internals, "
				"pipeline inspector, and retirement manager). Off by default."));
			auto* devRow = new QHBoxLayout;
			devRow->setContentsMargins(0, 0, 0, 0);
			devRow->addWidget(devToggle);
			devRow->addStretch(1);
			if (liveToggle)
				devRow->addWidget(liveToggle);
			stripCol->addLayout(devRow);

			QObject::connect(profile, qOverload<int>(&QComboBox::currentIndexChanged), profile, [shell, profile](int index)
			{
				if (!shell->IsCurrent() || index < 0) return;
				const std::shared_ptr<State>& st = shell->body;
				if (st->upstreamList && index < st->upstreamList->count())
				{
					st->upstreamList->setCurrentRow(index);   // loads the moved rows; the list's signal refreshes below
					return;
				}
				st->profile = profile->itemData(index).toString();
				st->RefreshAll();
			});
			if (QListWidget* list = state->upstreamList)
			{
				QObject::connect(list, &QListWidget::currentRowChanged, profile, [shell, profile](int row)
				{
					if (!shell->IsCurrent()) return;
					const std::shared_ptr<State>& st = shell->body;
					if (row < 0 || !st->upstreamList) return;
					st->profile = st->upstreamList->item(row)->data(Qt::UserRole).toString();
					const QSignalBlocker blocker(profile);
					profile->setCurrentIndex((std::min)(row, profile->count() - 1));
					st->reloading = true;
					st->RefreshAll();
					st->reloading = false;
				});
				auto rebuild = [profile, fillPicker, shell]()
				{
					if (!shell->IsCurrent()) return;
					const std::shared_ptr<State>& st = shell->body;
					if (st->rebuildPending) return;
					st->rebuildPending = true;
					QTimer::singleShot(0, profile, [fillPicker, shell]()
					{
						if (!shell->IsCurrent()) return;
						const std::shared_ptr<State>& st2 = shell->body;
						st2->rebuildPending = false;
						fillPicker();
						st2->reloading = true;
						st2->RefreshAll();
						st2->reloading = false;
					});
				};
				QAbstractItemModel* model = list->model();
				QObject::connect(model, &QAbstractItemModel::rowsInserted, profile, rebuild);
				QObject::connect(model, &QAbstractItemModel::rowsRemoved, profile, rebuild);
				QObject::connect(model, &QAbstractItemModel::rowsMoved, profile, rebuild);
				QObject::connect(model, &QAbstractItemModel::dataChanged, profile, rebuild);
				QObject::connect(model, &QAbstractItemModel::modelReset, profile, rebuild);
			}

			out.pathway = pathway;
			out.profile = profile;
			out.devToggle = devToggle;
			out.originalNote = originalNote;
			out.originalOpenCal = originalOpenCal;
			out.fillPicker = fillPicker;
			(void)root;
			return out;
		}
	}

	QWidget* CreateSection(const Host& host)
	{
		auto* root = new QWidget;
		PopulateSection(root, host);
		return root;
	}

	void PopulateSection(QWidget* root, const Host& host)
	{
		if (!root) return;
		EnsureSectionStyleSheet();
		const Table& table = TierTable();
		auto state = std::make_shared<State>();
		state->host = host;
		state->upstreamIndex.Rebuild(host.upstreamRoot);
		auto shell = std::make_shared<ShellState>(state, ++state->activeShellGeneration);

		root->setObjectName(ObjectName(QStringLiteral("section")));
		root->setProperty("vpvSection", true);
		state->root = root;
		const bool upstreamIsVpvDialog = host.upstreamRoot &&
			host.upstreamRoot->objectName() == QStringLiteral("vpv.configDialog");
		std::weak_ptr<State> weakSectionState(state);
		QObject::connect(root, &QObject::destroyed, [weakSectionState, root](QObject*)
		{
			if (auto s = weakSectionState.lock())
			{
				if (s->root == root)
				{
					s->refreshers.clear();
					s->own.clear();
					s->fieldNotes.clear();
					s->host = {};
				}
			}
		});
		auto* layout = new QVBoxLayout(root);
		layout->setContentsMargins(0, 0, 0, 0);

		// The unit tabs; Overview is a clean 4-card dashboard; System stays unlocked on both pathways;
		// Developer is hidden by default until "Show developer tools" is ticked.
		// Create tabs before header so popupCoalescer and rowFollower can be parented to tabs and
		// survive RebindSectionShell without unwatching/rewatching ~160 combos.
		auto* tabs = new QTabWidget;
		tabs->setObjectName(ObjectName(QStringLiteral("units")));
		tabs->setUsesScrollButtons(true);
		tabs->setProperty("vpvUnitsTabs", true);
		state->tabs = tabs;
		state->rowFollower = new RowFollowerManager(tabs);
		auto* popupCoalescer = new HiddenComboPopupCoalescer(tabs);
		state->popupCoalescer = popupCoalescer;
		// Pre-attach coalescer to existing upstream VP-V combo popups before rows/sections
		// are reparented into VP-V cards so hidden popups do not storm MetaCalls during moves.
		popupCoalescer->WatchVpvCombosUnder(host.upstreamRoot, upstreamIsVpvDialog);

		ShellHeaderWidgets hdr = BuildShellHeader(root, layout, shell, host, popupCoalescer);
		QComboBox* pathway = hdr.pathway;
		QCheckBox* devToggle = hdr.devToggle;
		QLabel* originalNote = hdr.originalNote;
		QPushButton* originalOpenCal = hdr.originalOpenCal;

		// Keep a named vpv.content wrapper inside Overview so VP-V-only content disables on Original while the
		// top-level QTabWidget (vpv.units) stays enabled so the user can open the unlocked "Both pathways" tab (GEM-058).
		auto* content = new QWidget;
		content->setObjectName(ObjectName(QStringLiteral("content")));
		auto* contentLayout = new QVBoxLayout(content);
		contentLayout->setContentsMargins(0, 0, 0, 0);
		state->vpvOnlyTabs.push_back(content);

		QObject::connect(tabs, &QObject::destroyed, [weakSectionState](QObject*)
		{
			if (auto s = weakSectionState.lock())
			{
				s->refreshers.clear();
				s->own.clear();
				s->fieldNotes.clear();
				s->host = {};
			}
		});
		layout->addWidget(tabs);   // directly in layout so the System tab stays clickable on Original
		QWidget* overview = NewTabPage(QStringLiteral("Overview"));
		overview->setObjectName(ObjectName(QStringLiteral("overview")));
		auto* overviewOuter = new QVBoxLayout(overview);
		overviewOuter->setContentsMargins(0, 0, 0, 0);
		overviewOuter->addWidget(content);
		auto* overviewLayout = contentLayout;
		overviewLayout->setSpacing(10);
		tabs->addTab(overview, QStringLiteral("Overview"));
		state->vpvOnlyTabs.push_back(overview);
		tabs->setTabToolTip(0, QStringLiteral("Live pipeline status, estimated GPU budget, 32-bit high-precision processing, and dedicated VP-V pages."));

		// ---- Overview Card 1: Live Pipeline Status ----
		CardBox statusCard = MakeCard(ObjectName(QStringLiteral("overview.card.status")),
			QStringLiteral("Live Pipeline Status"), QString(), false);
		overviewLayout->addWidget(statusCard.frame);
		auto* pathwayStatus = Help(QString());
		pathwayStatus->setObjectName(ObjectName(QStringLiteral("overview.status.pathway")));
		pathwayStatus->setTextFormat(Qt::RichText);
		statusCard.Add(pathwayStatus);
		// "Fallbacks engaged": mirrors the running renderer's heading (the r6 registry's footer
		// label, config.live.fallbacks); no second registry here.
		auto* fallbacks = Help(QString());
		fallbacks->setObjectName(ObjectName(QStringLiteral("fallbacks")));
		fallbacks->setAccessibleName(QStringLiteral("Fallbacks engaged"));
		statusCard.Add(fallbacks);
		auto liveFallbacks = std::make_shared<QPointer<QLabel>>();
		auto mirror = [fallbacks, liveFallbacks]()
		{
			if (!*liveFallbacks)
			{
				QWidget* top = fallbacks->window();
				if (top) *liveFallbacks = top->findChild<QLabel*>(QStringLiteral("config.live.fallbacks"));
				if (!*liveFallbacks && top && top->parentWidget())
					if (QWidget* hostTop = top->parentWidget()->window())
						*liveFallbacks = hostTop->findChild<QLabel*>(QStringLiteral("config.live.fallbacks"));
			}
			const QLabel* live = *liveFallbacks;
			QString text = live ? live->text().trimmed() : QString();
			if (text.isEmpty())
			{
				std::string shmText;
				if (Vpv::LiveFallbacksShm::Read(shmText))
					text = QString::fromUtf8(shmText.c_str()).trimmed();
			}
			fallbacks->setText(text.isEmpty() ? QStringLiteral("Fallbacks engaged: (no status from a running VP)") : text);
		};
		BindFallbacksTimer(root, fallbacks, mirror, shell);

		// ---- Overview Card 2: Estimated GPU Budget (replaces Overall Processing Preset; OD:474, CR:CF-C5/CF-C6) ----
		CardBox budgetCard = MakeCard(ObjectName(QStringLiteral("overview.card.budget")),
			QStringLiteral("Estimated GPU Budget (4K30 Laptop Reference)"),
			QStringLiteral("Static running total of enabled measured features at 4K30 on the reference laptop (RTX 3050 Ti) "
				"against one 29.97p frame period. Untimed features are counted separately without guessing milliseconds."), // GENERAL-REF: UI label naming OD:474 4K30 reference period
			false);
		overviewLayout->addWidget(budgetCard.frame);
		auto* budgetBar = new QProgressBar;
		budgetBar->setObjectName(ObjectName(QStringLiteral("overview.budget.bar")));
		budgetBar->setProperty("vpvBudgetBar", true);
		budgetBar->setMinimum(0);
		budgetBar->setMaximum(static_cast<int>(std::lround(kReference4k30PeriodMs * 100.0)));
		budgetCard.Add(budgetBar);
		auto* budgetSummary = Bold(ObjectName(QStringLiteral("overview.budget.summary")));
		budgetCard.Add(budgetSummary);
		auto* budgetBreakdown = Help(QString());
		budgetBreakdown->setObjectName(ObjectName(QStringLiteral("overview.budget.breakdown")));
		budgetBreakdown->setProperty("help", true);
		budgetCard.Add(budgetBreakdown);
		auto* budgetLegend = Help(QString::fromLatin1(GpuCostLegend()));
		budgetLegend->setObjectName(ObjectName(QStringLiteral("overview.budget.legend")));
		budgetLegend->setProperty("help", true);
		budgetCard.Add(budgetLegend);
		auto* migrationNote = Help(QStringLiteral(
			"Presets and tier sliders have been replaced by individual settings with GPU cost marks (+/++/+++); "
			"all of your saved settings are unchanged."));
		migrationNote->setObjectName(ObjectName(QStringLiteral("overview.migration_note")));
		migrationNote->setProperty("vpvOffNote", true);
		budgetCard.Add(migrationNote);

		QPointer<QLabel> pathwayStatusPtr(pathwayStatus);
		QPointer<QProgressBar> budgetBarPtr(budgetBar);
		QPointer<QLabel> budgetSummaryPtr(budgetSummary);
		QPointer<QLabel> budgetBreakdownPtr(budgetBreakdown);
		state->refreshers.push_back([pathwayStatusPtr, budgetBarPtr, budgetSummaryPtr, budgetBreakdownPtr](const std::shared_ptr<State>& state)
		{
			// Line 1: mode + active Rendering profile name.
			QString activeProfile = PlainProfileName(state);
			if (activeProfile.compare(kDefaultProfile, Qt::CaseInsensitive) == 0)
				activeProfile = QStringLiteral("Default (vprenderer)");
			const QString modeText = state->vpvOn ? QStringLiteral("VP-V Enhanced") : QStringLiteral("Original (Bill's Baseline)");
			const QString laneRaw = state->host.value
				? state->host.value(QStringLiteral("vpv.skeleton"), QStringLiteral("analysis_lane")).trimmed().toLower()
				: QString();
			const QString laneText = !state->vpvOn ? QStringLiteral("Off (Original pathway)")
				: laneRaw == QStringLiteral("on") ? QStringLiteral("On (CPU lane; OverloadArbiter)")
				: laneRaw == QStringLiteral("shadow") ? QStringLiteral("Shadow (CPU only)")
				: QStringLiteral("Off");
			const QString sceneText = state->vpvOn ? QStringLiteral("12-bit active") : QStringLiteral("Off (Original pathway)");
			if (pathwayStatusPtr)
				pathwayStatusPtr->setText(QStringLiteral("Mode: <b>%1</b> &nbsp;&middot;&nbsp; Rendering profile: <b>%2</b>"
					"<br>Core pipeline: Analysis lane <b>%3</b> &nbsp;&middot;&nbsp; Scene detection: <b>%4</b>")
					.arg(modeText.toHtmlEscaped(), activeProfile.toHtmlEscaped(), laneText.toHtmlEscaped(), sceneText.toHtmlEscaped()));

			const BudgetSummary b = ComputeBudget(TierTable(), state->MakeGetter(), kReference4k30PeriodMs);
			if (budgetBarPtr)
			{
				const int maxUnits = (std::max)(1, static_cast<int>(std::lround(b.budgetMs * 100.0)));
				const int curUnits = (std::min)(maxUnits, (std::max)(0, static_cast<int>(std::lround(b.measuredMs * 100.0))));
				const double pct = (b.budgetMs > 0.0) ? (100.0 * b.measuredMs / b.budgetMs) : 0.0;
				budgetBarPtr->setRange(0, maxUnits);
				budgetBarPtr->setValue(curUnits);
				budgetBarPtr->setFormat(QStringLiteral("%1 / %2 ms (%3%)")
					.arg(b.measuredMs, 0, 'f', 2)
					.arg(b.budgetMs, 0, 'f', 2)
					.arg(pct, 0, 'f', 0));
				budgetBarPtr->setProperty("measuredMs", b.measuredMs);
				budgetBarPtr->setProperty("budgetMs", b.budgetMs);
				budgetBarPtr->setProperty("measuredCount", b.measuredCount);
				budgetBarPtr->setProperty("untimedCount", b.untimedCount);
			}

			if (budgetSummaryPtr)
			{
				QString summaryText = QStringLiteral("Enabled measured total: %1 ms / %2 ms (4K30 laptop)")
					.arg(b.measuredMs, 0, 'f', 2)
					.arg(b.budgetMs, 0, 'f', 2);
				if (b.untimedCount > 0)
					summaryText += QStringLiteral(" + %1 untimed").arg(b.untimedCount);
				budgetSummaryPtr->setText(summaryText);
			}

			if (budgetBreakdownPtr)
			{
				QStringList lines;
				if (!b.measuredEnabled.empty())
				{
					QStringList items;
					for (const EnabledCostItem& it : b.measuredEnabled)
						items << QStringLiteral("%1 (%2, %3 ms)").arg(Q(it.cost->label), Q(it.mark)).arg(it.cost->costMs, 0, 'f', 2);
					lines << QStringLiteral("Measured enabled (%1): %2.").arg(b.measuredCount).arg(items.join(QStringLiteral("; ")));
				}
				else
				{
					lines << QStringLiteral("Measured enabled (0): none.");
				}
				if (!b.untimedEnabled.empty())
				{
					QStringList items;
					for (const FeatureCost* fc : b.untimedEnabled)
						items << Q(fc->label);
					lines << QStringLiteral("Untimed enabled (+ %1 untimed): %2.").arg(b.untimedCount).arg(items.join(QStringLiteral("; ")));
				}
				lines << QStringLiteral("Baseline scaling sub-profile (not per-rendering-profile): Chroma upscale (++, 0.65 ms on 4:2:0/4:2:2 sources; Scaling > Main).");
				budgetBreakdownPtr->setText(lines.join(QLatin1Char('\n')));
			}
		});

		// ---- Overview Card 3: 32-bit High-Precision Processing ----
		// Full precision (owner 2026-10-24): profile-wide precision choice, on by default (fbo_float32 auto = on);
		// off only by choice, e.g. on a laptop GPU. The renderer key is read as before.
		for (const Unit& u : table.units)
			for (const Toggle& t : u.toggles)
				if (std::string(t.key) == "fbo_float32")
				{
					CardBox precisionCard = MakeCard(ObjectName(QStringLiteral("overview.card.precision")),
						QStringLiteral("32-bit High-Precision Processing"),
						QStringLiteral("Profile-wide precision choice: keeps intermediate pictures in 32-bit float by default."),
						false);
					overviewLayout->addWidget(precisionCard.frame);
					DetachStagedDuplicate(state, Q(t.key));
					AddToggleRow(state, Q(u.id), t, precisionCard.Form());
					if (auto* combo = precisionCard.body->findChild<QComboBox*>(ObjectName(Q(u.id) + QStringLiteral(".fbo_float32"))))
					{
						const QString existingTip = combo->toolTip();
						const QString costLine = existingTip.startsWith(QStringLiteral("GPU cost"))
							? existingTip.section(QLatin1Char('\n'), 0, 0) + QLatin1Char('\n')
							: QString();
						combo->setToolTip(costLine + QStringLiteral("Full precision: each intermediate picture in 32-bit float. "
							"On (the default, \"auto\"): exact highlights. Off: half-float intermediates save GPU memory bandwidth "
							"(a few ms per frame at 4K on a laptop GPU), and values above white may round by up to 0.84 of a "
							"10-bit step. The final output stage is always 32-bit float. Key fbo_float32."));
					}
					auto* precisionNote = Help(QString());
					precisionNote->setObjectName(ObjectName(QStringLiteral("full_precision.note")));
					precisionNote->setProperty("vpvPrecisionNote", true);
					precisionCard.Form()->addRow(precisionNote);
					QPointer<QLabel> precisionNotePtr(precisionNote);
					state->refreshers.push_back([precisionNotePtr](const std::shared_ptr<State>& state)
					{
						if (!precisionNotePtr) return;
						std::string v = state->Get("fbo_float32");
						if (v.empty()) v = TierTable().Default("fbo_float32");
						const bool off = SameValue(v, "off");
						precisionNotePtr->setText(off ? QStringLiteral("Full precision is off for this profile: highlights may round by "
							"up to 0.84 of a 10-bit step (to save GPU time).") : QString());
						precisionNotePtr->setVisible(off);
					});
				}

		// ---- Overview Card 4: Dedicated VP-V Pages ----
		if (host.subPages && host.openPage)
		{
			const std::vector<SubPage> driveSubs = host.subPages(QStringLiteral("drive"));
			const std::vector<SubPage> outputSubs = host.subPages(QStringLiteral("output"));
			if (!driveSubs.empty() || !outputSubs.empty())
			{
				CardBox launchCard = MakeCard(ObjectName(QStringLiteral("overview.card.launch")),
					QStringLiteral("Dedicated VP-V Pages"),
					QStringLiteral("Open full-page tools for projector LED dimming and meter-based 3D LUT calibration."),
					false);
				overviewLayout->addWidget(launchCard.frame);
				auto* launchRowHost = new QWidget;
				auto* launchRow = new QHBoxLayout(launchRowHost);
				launchRow->setContentsMargins(0, 0, 0, 0);
				launchRow->setSpacing(10);
				auto addLaunchButtons = [&](const QString& unitId, const std::vector<SubPage>& subs)
				{
					for (const SubPage& sub : subs)
					{
						auto* open = new QPushButton(QStringLiteral("Open %1").arg(sub.title));
						open->setObjectName(ObjectName(unitId + QStringLiteral(".subpage.") + sub.pageName));
						open->setToolTip(sub.description);
						const QString pageName = sub.pageName;
						QObject::connect(open, &QPushButton::clicked, open, [state, pageName]() { state->host.openPage(pageName); });
						launchRow->addWidget(open);
					}
				};
				addLaunchButtons(QStringLiteral("drive"), driveSubs);
				addLaunchButtons(QStringLiteral("output"), outputSubs);
				launchRow->addStretch(1);
				launchCard.Add(launchRowHost);
			}
		}
		overviewLayout->addStretch();

		for (const Unit& u : table.units)
		{
			if (std::string(u.id) == "drive") continue;
			PopulateUnitPage(state, u, tabs);
		}
		// GEM-058 (owner Q7): "System" (both pathways) tab stays unlocked on Original (NOT in state->vpvOnlyTabs).
		// Renders 5 consolidated cards: Room Light Sensor, Capture & Signal Bridges, File Playback,
		// Global Shortcuts & Problem Reports, and Quick Profile Rules.
		if (host.bothPathwayCards)
		{
			QWidget* both = NewTabPage(QStringLiteral("System"));
			both->setObjectName(ObjectName(QStringLiteral("both")));
			tabs->addTab(both, QStringLiteral("System"));
			tabs->setTabToolTip(tabs->count() - 1, QStringLiteral("VP-V system settings that stay active on both VP-V and Original pathways."));
			auto* bothLayout = new QVBoxLayout(both);
			bothLayout->setContentsMargins(4, 8, 4, 4);
			bothLayout->setSpacing(8);
			auto* bothTitle = Help(QStringLiteral("<b>System (both pathways)</b> \u2014 these VP-V settings stay active on both VP-V and Original pathways."));
			bothTitle->setTextFormat(Qt::RichText);
			bothTitle->setObjectName(ObjectName(QStringLiteral("both.title")));
			bothLayout->addWidget(bothTitle);

			QWidget* captureBridgesCard = nullptr;
			QWidget* shortcutsReportsCard = nullptr;
			std::vector<QWidget*> extraBothCards;
			for (QWidget* card : host.bothPathwayCards())
			{
				if (!card) continue;
				if (card->objectName() == QStringLiteral("vpv.system.card.capture_bridges"))
					captureBridgesCard = card;
				else if (card->objectName() == QStringLiteral("vpv.system.card.shortcuts_reports"))
					shortcutsReportsCard = card;
				else
					extraBothCards.push_back(card);
			}

			UnitCard roomLightsUnit{};
			UnitCard filePlaybackUnit{};
			UnitCard vpvShortcutsUnit{};
			std::vector<UnitCard> profileUseUnits;
			std::vector<UnitCard> extraUnitCards;
			if (host.unitCards)
			{
				for (const UnitCard& extra : host.unitCards(QStringLiteral("both")))
				{
					if (!extra.body) continue;
					if (extra.id == QStringLiteral("room_lights"))
						roomLightsUnit = extra;
					else if (extra.id == QStringLiteral("file_playback"))
						filePlaybackUnit = extra;
					else if (extra.id == QStringLiteral("vpv_shortcuts"))
						vpvShortcutsUnit = extra;
					else if (extra.id.startsWith(QStringLiteral("profile_use_")))
						profileUseUnits.push_back(extra);
					else
						extraUnitCards.push_back(extra);
				}
			}

			// 1. Room Light Sensor
			if (roomLightsUnit.body)
			{
				CardBox card = MakeCard(ObjectName(QStringLiteral("system.card.room_lights")),
					roomLightsUnit.title, roomLightsUnit.help, false);
				bothLayout->addWidget(card.frame);
				card.Add(roomLightsUnit.body);
			}
			// 2. Capture & Signal Bridges
			if (captureBridgesCard) bothLayout->addWidget(captureBridgesCard);
			// 3. File Playback
			if (filePlaybackUnit.body)
			{
				CardBox card = MakeCard(ObjectName(QStringLiteral("system.card.file_playback")),
					filePlaybackUnit.title, filePlaybackUnit.help, false);
				bothLayout->addWidget(card.frame);
				card.Add(filePlaybackUnit.body);
			}
			// 4. Global Shortcuts & Problem Reports
			if (shortcutsReportsCard) bothLayout->addWidget(shortcutsReportsCard);
			// 4b. VP-V Keyboard Shortcuts (2A.10: five fixed VP-V shortcuts stored in vpv.cfg)
			if (vpvShortcutsUnit.body)
			{
				CardBox card = MakeCard(ObjectName(QStringLiteral("system.card.vpv_shortcuts")),
					vpvShortcutsUnit.title, vpvShortcutsUnit.help, false);
				bothLayout->addWidget(card.frame);
				card.Add(vpvShortcutsUnit.body);
			}
			// 5. Quick Profile Rules (Queue + VP Renderer grouped in one card)
			if (!profileUseUnits.empty())
			{
				CardBox card = MakeCard(ObjectName(QStringLiteral("system.card.profile_rules")),
					QStringLiteral("Quick Profile Rules"),
					QStringLiteral("Plain controls that write the Queue and VP Renderer profile selection rules."), false);
				bothLayout->addWidget(card.frame);
				for (const UnitCard& pu : profileUseUnits)
				{
					auto* subHeading = Bold(ObjectName(QStringLiteral("system.profile_rules.") + pu.id));
					subHeading->setText(pu.title);
					card.Add(subHeading);
					card.Add(pu.body);
				}
			}
			for (QWidget* card : extraBothCards) bothLayout->addWidget(card);
			for (const UnitCard& extra : extraUnitCards)
			{
				CardBox card = MakeCard(ObjectName(QStringLiteral("both.card.") + extra.id), extra.title, extra.help, false);
				bothLayout->addWidget(card.frame);
				card.Add(extra.body);
			}
			bothLayout->addStretch();
			state->upstreamIndex.AddSubtree(both);
		}

		// ---- Developer tab (vpv.developer): last tab on vpv.units, hidden by default ----
		int devTabIdx = -1;
		{
			QWidget* devPage = NewTabPage(QStringLiteral("Developer"));
			devPage->setObjectName(ObjectName(QStringLiteral("developer")));
			state->vpvOnlyTabs.push_back(devPage);
			devTabIdx = tabs->addTab(devPage, QStringLiteral("Developer"));
			tabs->setTabToolTip(devTabIdx, QStringLiteral("Developer tools: pipeline overrides, camera diagnostics, measured internals, pipeline inspector, and retirement manager."));
			tabs->setTabVisible(devTabIdx, false);
			QObject::connect(devToggle, &QCheckBox::toggled, devToggle, [shell, tabs, devTabIdx](bool checked)
			{
				if (!shell->IsCurrent()) return;
				if (!checked && tabs->currentIndex() == devTabIdx)
					tabs->setCurrentIndex(0);
				tabs->setTabVisible(devTabIdx, checked);
			});

			auto* devOuter = new QVBoxLayout(devPage);
			devOuter->setSpacing(8);
			devOuter->addWidget(Help(QStringLiteral(
				"Developer diagnostics, measured internals, pipeline stage inspection, and retirement decisions. Everyday viewing never needs these.")));

			auto* devPages = new QTabWidget;
			devPages->setObjectName(ObjectName(QStringLiteral("developer.pages")));
			devPages->setProperty("vpvSubTabs", true);
			devPages->setDocumentMode(true);
			devOuter->addWidget(devPages);

			// Sub-tab 1: Pipeline & Diagnostics
			QVBoxLayout* pipeDiagLayout = nullptr;
			QWidget* pipeDiagPage = NewSubPage(ObjectName(QStringLiteral("developer.pipeline_diagnostics")), QStringLiteral("Developer"), &pipeDiagLayout);
			devPages->addTab(pipeDiagPage, QStringLiteral("Pipeline & Diagnostics"));
			devPages->setTabToolTip(0, QStringLiteral("Expert pipeline overrides, camera diagnostics, readouts, and draft switches."));
			PopulateExpertPage(state, pipeDiagLayout);
			MakeCameraDebugCard(state, pipeDiagLayout);

			// Sub-tab 2: Measured Internals
			QVBoxLayout* internalsLayout = nullptr;
			QWidget* internalsPage = NewSubPage(ObjectName(QStringLiteral("developer.measured_internals")), QStringLiteral("Developer"), &internalsLayout);
			devPages->addTab(internalsPage, QStringLiteral("Measured Internals"));
			devPages->setTabToolTip(1, QStringLiteral("Measured estimator and scaler thresholds (leave alone for normal viewing)."));

			std::set<std::string> unusedDev;
			for (const Card& spec : Organisation())
			{
				if (std::string(spec.unit) != "developer") continue;
				const std::string cid = spec.id ? spec.id : "";
				const bool isInternals = (cid == "motion_internals" || cid == "scaling_internals");
				CardBox card = MakeCard(ObjectName(QStringLiteral("developer.card.") + Q(spec.id)),
					Q(spec.title), Q(spec.help), spec.collapsed);
				(isInternals ? internalsLayout : pipeDiagLayout)->addWidget(card.frame);
				if (cid == "input_diagnostics")
				{
					// Compatibility container for upstream ConfigEditorWindowTests (`vpv.input.card.diagnostics.body`)
					// while keeping `vpv.developer.card.input_diagnostics.body` as the outer card body.
					auto* compatBody = new QWidget;
					compatBody->setObjectName(ObjectName(QStringLiteral("input.card.diagnostics.body")));
					auto* compatForm = new QFormLayout(compatBody);
					compatForm->setContentsMargins(0, 0, 0, 0);
					compatForm->setHorizontalSpacing(18);
					compatForm->setVerticalSpacing(8);
					card.layout->addWidget(compatBody);
					card.form = compatForm;
				}
				FillCard(state, nullptr, QStringLiteral("developer"), spec, card, unusedDev, devPage);
			}
			// Host-provided developer cards: RPC sidecar access belongs on Pipeline & Diagnostics; retirement cards stay on Proposed retirement.
			std::vector<UnitCard> retirementUnitCards;
			if (state->host.unitCards)
				for (const UnitCard& extra : state->host.unitCards(QStringLiteral("developer")))
				{
					if (!extra.body) continue;
					if (extra.id == QStringLiteral("rpc_sidecar"))
					{
						const QString cardUnit = extra.unit.isEmpty() ? QStringLiteral("developer") : extra.unit;
						CardBox card = MakeCard(ObjectName(cardUnit + QStringLiteral(".card.") + extra.id), extra.title, extra.help, extra.advanced);
						pipeDiagLayout->addWidget(card.frame);
						card.Add(extra.body);
						state->upstreamIndex.AddSubtree(extra.body);
					}
					else
					{
						retirementUnitCards.push_back(extra);
					}
				}
			pipeDiagLayout->addStretch();
			internalsLayout->addStretch();

			// Sub-tab 3: Pipeline Inspector (consolidated planned & stages cards for all units)
			QVBoxLayout* inspectorLayout = nullptr;
			QWidget* inspectorPage = NewSubPage(ObjectName(QStringLiteral("developer.pipeline_inspector")), QStringLiteral("Developer"), &inspectorLayout);
			devPages->addTab(inspectorPage, QStringLiteral("Pipeline Inspector"));
			devPages->setTabToolTip(2, QStringLiteral("Planned pipeline slots and stage order per unit."));
			inspectorLayout->addWidget(Help(QStringLiteral(
				"Reserved planned stages and pipeline slot order for every VP-V unit (with each stage's fallback).")));
			for (const Unit& u : table.units)
			{
				const QString uId = Q(u.id);
				const QString uName = Q(u.name);
				if (!u.planned.empty())
				{
					CardBox planned = MakeCard(ObjectName(uId + QStringLiteral(".card.planned")),
						QStringLiteral("%1 \u2014 Planned (not yet implemented)").arg(uName),
						QStringLiteral("Reserved in the pipeline; their components are not built yet."), true);
					inspectorLayout->addWidget(planned.frame);
					for (const Planned& p : u.planned)
					{
						auto* box = new QCheckBox(QStringLiteral("(not yet implemented)"));
						box->setObjectName(ObjectName(uId + QStringLiteral(".planned.") + Q(p.key)));
						box->setEnabled(false);
						box->setToolTip(QStringLiteral("%1. Planned key %2 (slot %3): reserved in the pipeline; its component is not built yet.")
							.arg(Q(p.label), Q(p.key), Q(p.slot)));
						auto* name = new QLabel(Q(p.label));
						name->setWordWrap(true);
						planned.Form()->addRow(name, box);
					}
				}
				CardBox stages = MakeCard(ObjectName(uId + QStringLiteral(".card.stages")),
					QStringLiteral("%1 \u2014 Stages (pipeline order)").arg(uName), QString(), true);
				inspectorLayout->addWidget(stages.frame);
				auto* slotsHeading = Bold(ObjectName(uId + QStringLiteral(".slots_heading")));
				slotsHeading->setText(QStringLiteral("Each stage and what it falls back to"));
				stages.Add(slotsHeading);
				QStringList lines;
				for (const char* id : u.slotIds) lines << SlotLine(table, id);
				auto* slotLabel = Help(lines.join(QStringLiteral("<br>")));
				slotLabel->setTextFormat(Qt::RichText);
				slotLabel->setObjectName(ObjectName(uId + QStringLiteral(".slots")));
				stages.Add(slotLabel);
			}
			inspectorLayout->addStretch();

			// Sub-tab 4: Retirement Manager
			PopulateRetirementPage(state, devPages, retirementUnitCards);
			devPages->setTabToolTip(3, QStringLiteral("Switches proposed for retirement (still working until you decide), with why and where each is."));
		}
		QWidget* drivePage = OrganiseDynamicDrive(host, state);
		OrganiseRendering(host, &state->upstreamIndex, root);
		NoteInputPolicy(host, &state->upstreamIndex);
		// Picture evidence slider's enabled/tooltip state is owned by scaling.rebase's LockKind::Feature lock;
		// keep only the VP-V minimum-position clamp (Off is owned by Source resolution, not the evidence slider).
		auto tasteResolved = std::make_shared<bool>(false);
		auto tasteSlider = std::make_shared<QPointer<QSlider>>();
		state->refreshers.push_back([tasteResolved, tasteSlider](const std::shared_ptr<State>& state)
		{
			if (!*tasteResolved && state->root)
			{
				*tasteResolved = true;
				*tasteSlider = !state->rootIndex.Empty()
					? state->rootIndex.FindFirst<QSlider>(state->root, QStringLiteral("config.vprenderer.picture_preset"))
					: state->root->findChild<QSlider*>(QStringLiteral("config.vprenderer.picture_preset"));
			}
			if (QSlider* slider = *tasteSlider)
			{
				const QSignalBlocker blocker(slider);
				slider->setMinimum(state->vpvOn ? 1 : 0);
			}
		});
		// The per-setting "Set by" lines, last: they read what the locks above decided.
		state->refreshers.push_back([](const std::shared_ptr<State>& state) { RefreshFieldNotes(state); });
		FitWidth(root);
		if (drivePage)
		{
			FitWidth(drivePage);   // the Dynamic Drive page fits the default window too
			QWidget* driveStyleHost = drivePage->parentWidget() ? drivePage->parentWidget() : drivePage;
			driveStyleHost->setProperty("vpvSection", true);
			driveStyleHost->setProperty("vpvDrivePage", true);
		}
		root->setProperty("vpvMissing", state->missing.join(QStringLiteral("; ")));

		QPointer<QWidget> contentPtr(content);
		QPointer<QWidget> originalNotePtr(originalNote);
		QPointer<QWidget> originalOpenCalPtr(originalOpenCal);
		QPointer<QWidget> drivePagePtr(drivePage);
		QPointer<QWidget> driveOriginalNotePtr(
			(drivePage && drivePage->parentWidget())
				? drivePage->parentWidget()->findChild<QWidget*>(ObjectName(QStringLiteral("drivepage.original_note")))
				: nullptr);

		auto* shellHolder = new SectionShellHolder(tabs);
		shellHolder->state = state;
		shellHolder->tabs = tabs;
		shellHolder->devTabIdx = devTabIdx;
		shellHolder->content = contentPtr;
		shellHolder->fallbacks = fallbacks;
		shellHolder->drivePage = drivePagePtr;
		shellHolder->driveOriginalNote = driveOriginalNotePtr;
		shellHolder->mirror = mirror;

		auto applyPathway = MakeApplyPathwayFn(state, contentPtr, originalNotePtr, originalOpenCalPtr,
			drivePagePtr, driveOriginalNotePtr);
		{
			const QSignalBlocker blocker(pathway);
			pathway->setCurrentIndex(PathwayIsVpv(host) ? 0 : 1);
		}
		QObject::connect(pathway, qOverload<int>(&QComboBox::currentIndexChanged), pathway, [shell, pathway, applyPathway](int index)
		{
			if (!shell->IsCurrent() || index < 0 || !shell->body->host.setValue) return;
			const Table& t = TierTable();
			const QString value = pathway->itemData(index).toString();
			// Written explicitly, 'off' included: an absent [vpv] key would let a [vprenderer] value win
			// (the renderer reads [vpv] first, then [vprenderer]; skeleton audit item 6).
			shell->body->host.setValue(Q(t.section), Q(t.pathwayKey), value);
			applyPathway(value != QStringLiteral("on"));
		});
		// Before the managed greying, so the Original pathway restores tooltips that keep the mark.
		state->rootIndex.Rebuild(root);
		MarkRetirementsIn(host.upstreamRoot, &state->upstreamIndex);
		MarkRetirementsIn(root, &state->rootIndex);   // the candidates' controls moved onto this page
		state->reloading = true;
		applyPathway(PathwayIsVpv(host));
		state->reloading = false;
		// Coalesce hidden VP-V combo popup views across root, Dynamic Drive, and VP-V upstream rows,
		// and clear redundant per-widget stylesheets on permanently-hidden vpvRow .reset_override buttons.
		const bool upstreamContainsRoot = host.upstreamRoot &&
			(host.upstreamRoot == root || host.upstreamRoot->isAncestorOf(root));
		const bool upstreamContainsDrive = drivePage && host.upstreamRoot &&
			(host.upstreamRoot == drivePage || host.upstreamRoot->isAncestorOf(drivePage));
		if (!upstreamContainsRoot || !upstreamIsVpvDialog)
			popupCoalescer->WatchVpvCombosUnder(root, true);
		if (drivePage && (!upstreamContainsDrive || !upstreamIsVpvDialog))
			popupCoalescer->WatchVpvCombosUnder(drivePage, true);
		popupCoalescer->WatchVpvCombosUnder(host.upstreamRoot, upstreamIsVpvDialog);
		if (!upstreamContainsRoot)
			ClearHiddenVpvResetStylesheets(root);
		ClearHiddenVpvResetStylesheets(host.upstreamRoot);
		state->upstreamIndex.Clear();
		state->rootIndex.Clear();
	}

	bool RebindSectionShell(QWidget* oldRoot, QWidget* newRoot, const Host& host, bool forceRefresh)
	{
		if (!oldRoot || !newRoot || oldRoot == newRoot) return false;
		auto* holder = dynamic_cast<SectionShellHolder*>(
			oldRoot->findChild<QObject*>(QStringLiteral("vpv.internal.shellHolder")));
		if (!holder || !holder->state || !holder->tabs) return false;

		std::shared_ptr<State> state = holder->state;
		QTabWidget* tabs = holder->tabs.data();

		// Fence the outgoing shell immediately and clear any coalesced rebuild flag so parked
		// dying timers/slots can never mutate live State or wedge future picker rebuilds.
		state->rebuildPending = false;
		const std::uint64_t nextGen = ++state->activeShellGeneration;

		// Disconnect/silence the old shell's header controls before parking oldRoot.
		if (auto* oldProfile = oldRoot->findChild<QComboBox*>(ObjectName(QStringLiteral("profile")), Qt::FindDirectChildrenOnly))
		{
			oldProfile->blockSignals(true);
			if (state->upstreamList)
			{
				state->upstreamList->disconnect(oldProfile);
				if (state->upstreamList->model())
					state->upstreamList->model()->disconnect(oldProfile);
			}
			if (state->popupCoalescer)
				state->popupCoalescer->UnwatchSubtree(oldProfile);
		}
		if (auto* oldPathway = oldRoot->findChild<QComboBox*>(ObjectName(QStringLiteral("pathway")), Qt::FindDirectChildrenOnly))
		{
			oldPathway->blockSignals(true);
			if (state->popupCoalescer)
				state->popupCoalescer->UnwatchSubtree(oldPathway);
		}
		if (auto* oldLiveToggle = oldRoot->findChild<QPushButton*>(ObjectName(QStringLiteral("profile.live_toggle")), Qt::FindDirectChildrenOnly))
			oldLiveToggle->blockSignals(true);
		if (auto* oldOpenCal = oldRoot->findChild<QPushButton*>(ObjectName(QStringLiteral("original.open_calibration")), Qt::FindDirectChildrenOnly))
			oldOpenCal->blockSignals(true);
		if (auto* oldDevToggle = oldRoot->findChild<QCheckBox*>(ObjectName(QStringLiteral("developer.toggle")), Qt::FindDirectChildrenOnly))
			oldDevToggle->blockSignals(true);
		if (QLayout* oldLayout = oldRoot->layout())
			oldLayout->removeWidget(tabs);

		EnsureSectionStyleSheet();
		auto shell = std::make_shared<ShellState>(state, nextGen);
		newRoot->setObjectName(ObjectName(QStringLiteral("section")));
		newRoot->setProperty("vpvSection", true);
		newRoot->setProperty("vpvMissing", oldRoot->property("vpvMissing"));
		// Polish newRoot (single empty widget) BEFORE reparenting tabs (~1,300 widgets) so newRoot's
		// font and palette already match oldRoot and Qt skips a 2x 1,300-widget FontChange/PaletteChange cascade.
		newRoot->ensurePolished();
		state->root = newRoot;
		state->host = host;

		// Reuse tabs' existing HiddenComboPopupCoalescer (all ~160 combos on tabs/Dynamic Drive/Calibration
		// remain watched with zero unwatch/rewatch churn); watch only the 2 new header combos below.
		HiddenComboPopupCoalescer* popupCoalescer = state->popupCoalescer.data();
		if (!popupCoalescer)
		{
			popupCoalescer = new HiddenComboPopupCoalescer(tabs);
			state->popupCoalescer = popupCoalescer;
		}

		std::weak_ptr<State> weakSectionState(state);
		QObject::connect(newRoot, &QObject::destroyed, [weakSectionState, newRoot](QObject*)
		{
			if (auto s = weakSectionState.lock())
			{
				if (s->root == newRoot)
				{
					s->refreshers.clear();
					s->own.clear();
					s->fieldNotes.clear();
					s->host = {};
				}
			}
		});

		auto* layout = new QVBoxLayout(newRoot);
		layout->setContentsMargins(0, 0, 0, 0);

		const QString prevProfile = state->profile;
		const QString prevDefaultProfile = state->defaultProfile;
		ShellHeaderWidgets hdr = BuildShellHeader(newRoot, layout, shell, host, popupCoalescer);
		QComboBox* pathway = hdr.pathway;
		QCheckBox* devToggle = hdr.devToggle;
		QLabel* originalNote = hdr.originalNote;
		QPushButton* originalOpenCal = hdr.originalOpenCal;

		tabs->setAttribute(Qt::WA_WState_ExplicitShowHide, false);
		layout->addWidget(tabs);
		// Reparenting tabs via addWidget/setParent can mark WA_WState_Hidden when newRoot is hidden;
		// ensure tabs is visible-to-parent and ExplicitShowHide is clear so a later
		// visible-rebind -> hide -> hidden-rebind -> show sequence always reveals vpv.units cleanly.
		if (tabs->isHidden())
			tabs->setVisible(true);
		tabs->setAttribute(Qt::WA_WState_ExplicitShowHide, false);
		if (holder->devTabIdx >= 0 && holder->devTabIdx < tabs->count())
		{
			if (tabs->currentIndex() == holder->devTabIdx)
				tabs->setCurrentIndex(0);
			tabs->setTabVisible(holder->devTabIdx, false);
			const int devIdx = holder->devTabIdx;
			QObject::connect(devToggle, &QCheckBox::toggled, devToggle, [shell, tabs, devIdx](bool checked)
			{
				if (!shell->IsCurrent()) return;
				if (!checked && tabs->currentIndex() == devIdx)
					tabs->setCurrentIndex(0);
				tabs->setTabVisible(devIdx, checked);
			});
		}
		BindFallbacksTimer(newRoot, holder->fallbacks.data(), holder->mirror, shell);

		auto applyPathway = MakeApplyPathwayFn(state, holder->content,
			QPointer<QWidget>(originalNote), QPointer<QWidget>(originalOpenCal),
			holder->drivePage, holder->driveOriginalNote);
		const bool wantVpv = PathwayIsVpv(host);
		{
			const QSignalBlocker blocker(pathway);
			pathway->setCurrentIndex(wantVpv ? 0 : 1);
		}
		QObject::connect(pathway, qOverload<int>(&QComboBox::currentIndexChanged), pathway, [shell, pathway, applyPathway](int index)
		{
			if (!shell->IsCurrent() || index < 0 || !shell->body->host.setValue) return;
			const Table& t = TierTable();
			const QString value = pathway->itemData(index).toString();
			shell->body->host.setValue(Q(t.section), Q(t.pathwayKey), value);
			applyPathway(value != QStringLiteral("on"));
		});

		if (wantVpv == state->vpvOn)
		{
			if (originalNote) originalNote->setVisible(!wantVpv);
			if (originalOpenCal) originalOpenCal->setVisible(!wantVpv);
			const bool profileChanged =
				prevProfile.compare(state->profile, Qt::CaseInsensitive) != 0 ||
				prevDefaultProfile.compare(state->defaultProfile, Qt::CaseInsensitive) != 0;
			if (forceRefresh || profileChanged)
			{
				state->reloading = true;
				state->RefreshAll();
				state->reloading = false;
			}
			else if (state->liveToggle)
			{
				const bool active = state->host.isProfileActive && state->host.isProfileActive(state->profile);
				const bool available = state->host.liveTargetAvailable ? state->host.liveTargetAvailable() : true;
				state->liveToggle->setText(active ? QStringLiteral("In use in VP") : QStringLiteral("Use in VP"));
				state->liveToggle->setEnabled(available && !active);
			}
		}
		else
		{
			state->reloading = true;
			applyPathway(wantVpv);
			state->reloading = false;
		}

		return true;
	}

	QString DecodeConfigValue(const std::string& raw)
	{
		const QByteArray bytes(raw.data(), static_cast<int>(raw.size()));
		const QString utf8 = QString::fromUtf8(bytes);
		if (utf8.toUtf8() == bytes)
			return utf8;
		return QString::fromLocal8Bit(bytes);
	}

	void ManagedBillGrey::OnBillField(const QString& sectionPrefix, const QString& key, QWidget* widget,
		ConfigPageHost::ConfigFormApi& api)
	{
		const bool isBillDisplayBitDepth =
			(sectionPrefix == QStringLiteral("vprenderer.scaling") && key == QStringLiteral("display_bit_depth"));
		if (!widget || (sectionPrefix != QStringLiteral("vprenderer") && !isBillDisplayBitDepth)) return;
		if (widget->objectName().startsWith(QStringLiteral("vpv."))) return;
		for (QWidget* p = widget; p; p = p->parentWidget())
			if (p->property("vpvKeyHome").toBool()) return;
		// ManagedKeys(table) holds VP-V toggle keys (excluding taste); promoted individual Row keys
		// live directly in VP-V cards and are never greyed here.
		static const std::set<std::string> kManagedToggles = ManagedKeys(TierTable());
		const bool vpvOn = !ConfigOriginalPathwayOn(
			[&api](const QString& s, const QString& k) { return api.value(s, k); });
		const QString origPrefix = QStringLiteral("Disabled on the Original pathway (VP-V addition; overridden at runtime).");
		if (IsVpvOnlyKey(key))
			widget->setProperty("vpvOrigKey", key);
		if (!vpvOn)
		{
			if (widget->property("vpvManaged").toBool())
			{
				widget->setEnabled(widget->property("vpvWasEnabled").toBool());
				widget->setToolTip(widget->property("vpvToolTip").toString());
				widget->setProperty("vpvManaged", false);
			}
			// W23-CFG-M2 + W23-REG-H5: reversibly disable VP-V-only rows on Tone Mapping when Original pathway is selected.
			if (!IsVpvOnlyKey(key)) return;
			if (!widget->property("vpvOrigDisabled").toBool())
			{
				widget->setProperty("vpvOrigWasEnabled", widget->isEnabled());
				widget->setProperty("vpvOrigToolTip", widget->toolTip());
				widget->setProperty("vpvOrigDisabled", true);
			}
			else if (!widget->toolTip().startsWith(origPrefix))
			{
				widget->setProperty("vpvOrigToolTip", widget->toolTip());
			}
			widget->setEnabled(false);
			if (!widget->toolTip().startsWith(origPrefix))
				widget->setToolTip(origPrefix + (widget->toolTip().isEmpty() ? QString() : QStringLiteral("\n\n") + widget->toolTip()));
			return;
		}
		if (widget->property("vpvOrigDisabled").toBool())
		{
			widget->setEnabled(widget->property("vpvOrigWasEnabled").toBool());
			widget->setToolTip(widget->property("vpvOrigToolTip").toString());
			widget->setProperty("vpvOrigDisabled", false);
		}
		if (!kManagedToggles.count(key.toStdString()) && !isBillDisplayBitDepth) return;
		const QString prefix = isBillDisplayBitDepth
			? QStringLiteral("Managed by VP-V: use Output depth on the VP-V > Output > Main tab (or switch VP-V to the "
				"Original pathway).")
			: QStringLiteral("Managed by VP-V: change it on the VP-V page (or switch VP-V to the "
				"Original pathway).");
		if (!widget->property("vpvManaged").toBool())
		{
			widget->setProperty("vpvWasEnabled", widget->isEnabled());
			widget->setProperty("vpvToolTip", widget->toolTip());
			widget->setProperty("vpvManaged", true);
		}
		else
		{
			// Profile reload rebuilt settingHelp tooltip; keep the refreshed base tooltip for Original restore.
			const QString curTip = widget->toolTip();
			if (!curTip.startsWith(prefix))
				widget->setProperty("vpvToolTip", curTip);
		}
		widget->setEnabled(false);
		const QString baseTip = widget->property("vpvToolTip").toString();
		widget->setToolTip(prefix + (baseTip.isEmpty() ? QString() : QStringLiteral("\n\n") + baseTip));
	}

// Every setting key VP-V's editor code names that Bill's v1.4.02 editor does not (a superset of the keys of
// VP-V's rows; sorted). Bill's "Rendering profiles keep their own tone values" freeze must not write these:
// a VP-V setting a named profile leaves unset still inherits the default profile's value at run time.
bool IsVpvOnlyKey(const QString& key)
{
    static const char* const keys[] = {
        "ack_timeout_ms",
        "active_picture_startup_hold",
        "adaptive_chroma_ssim",
        "adaptive_downscale",
        "adaptive_edge_hi",
        "adaptive_edge_lo",
        "adaptive_faithful",
        "adaptive_faithful_refresh",
        "adaptive_gamma",
        "adaptive_grain_floor",
        "adaptive_grain_hi",
        "adaptive_grain_lo",
        "adaptive_grain_map",
        "adaptive_grain_map_smooth_ms",
        "adaptive_grain_shadow_bias",
        "adaptive_grain_smooth_ms",
        "adaptive_motion",
        "adaptive_motion_floor",
        "adaptive_motion_refresh",
        "adaptive_motion_smooth_ms",
        "adaptive_motion_speed_hi",
        "adaptive_motion_speed_lo",
        "adaptive_upscale",
        "adaptive_upscale_superres_scale",
        "adaptive_upscale_w_base",
        "adaptive_w_base",
        "advanced_toggle",
        "ambient",
        "ambient_adapt",
        "ambient_adapt_strength",
        "ambient_max_black_nits",
        "ambient_screen_reflect",
        "ambient_tau_down_s",
        "ambient_tau_up_s",
        "anti_pump_band",
        "apl_persist_ms",
        "apl_weights",
        "appearance",
        "appearance_honour_l11",
        "appearance_room",
        "appearance_screen_white_measured",
        "appearance_screen_white_nits",
        "appearance_strength",
        "applied",
        "apply",
        "argyll_path",
        "artcnn",
        "auto_report",
        "background_percent",
        "backup",
        "barco_ascii",
        "baud",
        "below",
        "black_prelift_max",
        "blank_bottom",
        "blank_left",
        "blank_right",
        "blank_top",
        "blend",
        "bounded_invalid_capture_recovery",
        "bright_cut_dump",
        "bt1886",
        "burst_commands",
        "burst_pause_ms",
        "cadence_class_fixes",
        "cancel",
        "cancelled",
        "capture_display_fixes",
        "capture_path",
        "capture_upload",
        "catmull",
        "chroma_downsampling",
        "chroma_upscale_vp",
        "closing",
        "cnn_residual_stabilise",
        "cntr_assist",
        "cntr_assist_max",
        "cntr_latency_ms",
        "cntr_max_usable",
        "cntr_pair_predict",
        "cntr_settle_ms",
        "codes",
        "colormunki_display",
        "colormunki_photo",
        "command_source",
        "compensate",
        "compensate_warning",
        "compensated",
        "compensation_eotf",
        "connection_test",
        "content",
        "continue",
        "conversion_method",
        "correction_weight_by_time",
        "cube13",
        "cube5",
        "curve",
        "cut_cntr_dump",
        "cut_cntr_level",
        "cut_jump",
        "cut_lead",
        "cut_soft_reset",
        "cut_threshold",
        "dark",
        "deadband",
        "deband_grain",
        "deband_vp",
        "deband_vp_exclusive",
        "deband_vp_grain_guard",
        "dejudder",
        "dejudder_block_taper",
        "dejudder_consistency_px",
        "dejudder_cut_histogram",
        "dejudder_est_candidates",
        "dejudder_est_gate",
        "dejudder_est_lambda",
        "dejudder_est_qpel",
        "dejudder_est_split",
        "dejudder_est_split_sad",
        "dejudder_est_still_zero",
        "dejudder_estimate_ahead",
        "dejudder_even_rates",
        "dejudder_fade_floor",
        "dejudder_fade_match",
        "dejudder_frame_trust",
        "dejudder_gate",
        "dejudder_global_prior",
        "dejudder_global_two",
        "dejudder_hold_feather_px",
        "dejudder_hold_hysteresis",
        "dejudder_landing_check",
        "dejudder_low_res",
        "dejudder_match_tolerance",
        "dejudder_motion_rolloff",
        "dejudder_motion_scale_hi",
        "dejudder_motion_scale_lo",
        "dejudder_object_strength",
        "dejudder_occlusion_fill",
        "dejudder_pixel_trust",
        "dejudder_pixel_trust_hi",
        "dejudder_pixel_trust_lo",
        "dejudder_pulldown",
        "dejudder_regional_hold",
        "dejudder_roll_floor",
        "dejudder_roll_hi",
        "dejudder_roll_lo",
        "dejudder_search_range",
        "dejudder_source_warp_filter",
        "dejudder_strength",
        "dejudder_strength_even",
        "dejudder_taper_sad",
        "dejudder_texture_tolerance",
        "dejudder_trust_scale",
        "dejudder_vector_smooth",
        "dejudder_verify",
        "dejudder_verify_share",
        "dejudder_warp_stage",
        "detail_pulse_cap",
        "detail_pulse_fast",
        "detail_pulse_stabilise",
        "detail_restore_refresh",
        "detect",
        "diff",
        "discard",
        "discarded",
        "display_kind",
        "display_name",
        "display_rules_auto",
        "display_type",
        "display_types",
        "dither_grain_tolerance_scale",
        "dither_vectors",
        "dmd_clip_cntr",
        "dolby_style",
        "done",
        "downscale_light",
        "drift_interval",
        "dtp94",
        "dv_compare_capture",
        "dv_compare_capture_folder",
        "dv_display_mapping",
        "dv_l11_whitepoint",
        "dv_l1_authority",
        "dv_l1_cie_y",
        "dv_l254_trim_level",
        "dv_l3_scene_min",
        "dv_l5_bounds",
        "dv_l8_gamut_match",
        "dv_l8_targets",
        "dv_l9_primaries",
        "dv_ms_weight",
        "dv_post_decode_deband",
        "dv_resync_relatch",
        "dv_scene_refresh_reset",
        "dv_tone_mapping",
        "dv_trims",
        "dv_trims_ictcp_hue",
        "dv_trims_tone_chroma",
        "dv_tunnel_fixes",
        "dv_tunnel_gpu_unpack",
        "dv_tunnel_handoff",
        "early",
        "early_ramp",
        "ease_fast",
        "ease_slow",
        "echo",
        "efficiency_fixes",
        "existing",
        "exiting",
        "extended_range_more_cases",
        "fade_min_slope",
        "fade_ms",
        "failed",
        "fast_object_storm_ceiling",
        "fast_objects",
        "fbo_float32",
        "file_av_offset_ms",
        "file_led_holdover_ms",
        "fitting",
        "flux_table",
        "format",
        "from",
        "fsrcnnx",
        "ftb_black_ms",
        "ftb_custom_dim",
        "ftb_custom_floor",
        "ftb_custom_start",
        "ftb_step_ms",
        "ftb_turn_step",
        "full_screen_only",
        "fullscreen_monitor_session_mode",
        "gamma",
        "gamma_boost",
        "gamma_boost_knee",
        "gamma_boost_knee_width",
        "general_rate_fixes",
        "global_actions",
        "global_hotkeys",
        "grain_sep_dct_shifts",
        "grain_sep_kappa",
        "grain_sep_neighbours",
        "grain_sep_repeat_gate",
        "grain_separation",
        "grain_separation_stepdown_share",
        "greyed_state_refresh",
        "hdr10_plus",
        "hdr_verify",
        "hdr_verify_source_peak",
        "hdr_verify_tone_curve",
        "hiccup_repair_heading",
        "highlight_area_large",
        "highlight_area_small",
        "highlight_percentile",
        "highlight_persist_ms",
        "highlight_release_ms",
        "highlight_tolerance_stops",
        "hold",
        "hold_s",
        "i1d2",
        "i1d3",
        "i1pro",
        "i1pro2",
        "i1pro3",
        "idle",
        "instruction",
        "intent_adaptive_refresh",
        "intent_black",
        "intent_content",
        "intent_content_hold_seconds",
        "intent_content_refresh",
        "intent_display",
        "intent_ease_s",
        "intent_motion",
        "intent_motion_min",
        "intent_motion_min_shot_s",
        "intent_motion_policy",
        "internal_script",
        "interpolation",
        "interpolation_fallback",
        "interpolation_fill_gaps",
        "interpolation_grain",
        "interpolation_heading",
        "interpolation_note",
        "interpolation_refresh",
        "jeti",
        "kind",
        "klein_k10",
        "knee",
        "large",
        "latency_mode",
        "led_btb_passthrough",
        "led_ceiling",
        "led_cntr_dwell_ms",
        "led_cntr_sweep_max",
        "led_dwell_ms",
        "led_floor",
        "led_floor_black",
        "led_floor_reactive",
        "led_flux_step",
        "led_highlight_grain_suppress",
        "led_idle_restore_s",
        "led_landing_ms",
        "led_latency_ms",
        "led_lookahead_ms",
        "led_peak_full_coverage",
        "led_picture_only",
        "led_protect",
        "led_reads_per_level",
        "led_sensor_baud",
        "led_sensor_port",
        "led_settle_ms",
        "led_step_repeats",
        "led_wtw_passthrough",
        "light_max",
        "light_min",
        "listen",
        "literal_cr",
        "live",
        "live_toggle",
        "log_only",
        "lookahead",
        "low_bitrate_handling",
        "low_latency_path",
        "lut_size",
        "lux_dark",
        "lux_lit",
        "magewell_recover_faults",
        "manual",
        "max_core_count",
        "max_cut_dip",
        "max_levels_per_command",
        "measured",
        "measuring",
        "message",
        "metadata",
        "meter_calibration",
        "meter_model",
        "meter_port",
        "min_command_gap_ms",
        "min_core_count",
        "mode",
        "moderate",
        "motion_ahead_frames",
        "motion_engine",
        "motion_estimate_ahead_spare",
        "motion_history_fixes",
        "motion_preset",
        "motion_preset_box",
        "motion_preset_default",
        "motion_preset_description",
        "motion_preset_name",
        "motion_preset_refresh",
        "motion_preset_reset",
        "motion_source_heading",
        "native",
        "native_rgb_ingest",
        "near_black_max_reads",
        "negligible",
        "newlldv_sdr_veto",
        "nls_sampling",
        "non_refresh",
        "occlusion_mask",
        "oled",
        "opening_meter",
        "optical_flow",
        "optical_flow_cost_trust",
        "optical_flow_fb_check",
        "optical_flow_global",
        "optical_flow_global_fallback",
        "optical_flow_on_demand",
        "optical_flow_refresh",
        "optimized",
        "optional",
        "original",
        "ortho",
        "other",
        "output_depth",
        "param_",
        "patch",
        "patch_window_percent",
        "patches",
        "period",
        "persist_profile_selection",
        "picture_only",
        "picture_preset",
        "picture_preset_box",
        "picture_preset_default",
        "picture_preset_description",
        "picture_preset_name",
        "picture_preset_refresh",
        "picture_preset_reset",
        "pipeline_original_pathway",
        "placement",
        "plan",
        "polar",
        "port",
        "preposition_black_only",
        "preserve",
        "preserve_extended_range",
        "preset",
        "probe",
        "probe_text",
        "processing",
        "profile_file",
        "profile_groups",
        "profile_update_mode",
        "projector",
        "protocol",
        "pulldown_fixes",
        "python",
        "queue_auto_reset",
        "queue_timing_fixes",
        "quick",
        "r210",
        "rate_gain_down",
        "rate_gain_up",
        "rate_max_down",
        "rate_max_up",
        "rate_min_down",
        "rate_min_up",
        "rate_preset",
        "rate_rule",
        "rate_rule_fps",
        "rate_rule_note",
        "raw_capture",
        "read_back",
        "read_timeout_s",
        "reading",
        "readings",
        "rebase_kernel_match",
        "rebuild",
        "record_transcripts",
        "recovery_bias_pct",
        "recovery_rate_gain",
        "recovery_rate_max",
        "recovery_rate_min",
        "refresh",
        "refresh_mode",
        "render",
        "render_ahead",
        "render_ahead_queue_credit",
        "render_ahead_utilisation",
        "rendered",
        "renderer_failure_keep_fullscreen",
        "repeat_render_reuse",
        "repeat_tolerance_percent",
        "report",
        "report_thumbnail",
        "reports",
        "residual_stabilise_grain_guard",
        "review",
        "rgb12",
        "rgb_10bit_packing",
        "rgb_12bit_packing",
        "rgb_8bit_packing",
        "room",
        "room_lights",
        "rules",
        "running",
        "saturation",
        "script",
        "script_echo_ms",
        "script_highlight_code",
        "script_lookahead",
        "script_measure_ms",
        "script_pacing",
        "script_resend_failed_writes",
        "script_smoothing",
        "sdr_contrast_recovery",
        "sdr_knee_start",
        "sdr_knee_strength",
        "sdr_tone_shape",
        "sdr_white_headroom",
        "search",
        "seconds_remaining",
        "sensor",
        "settle_ms",
        "shadow_lift_ansi",
        "shadow_lift_ansi_ramp_hi",
        "shadow_lift_ansi_ramp_lo",
        "shadow_lift_ansi_rate",
        "shaped_recovery", "sharp_residual_stabilise",
        "sigma_delta",
        "simd",
        "simulated",
        "skip",
        "small",
        "software_first",
        "source",
        "source_class",
        "source_coding_fixes",
        "source_geometry_detect",
        "source_id_save_suspicious_clips",
        "source_range",
        "source_resolution",
        "source_resolution_auto_min_confidence",
        "source_resolution_crossfade_s",
        "source_resolution_cut_fixes",
        "source_resolution_engage_max_wait_s",
        "source_resolution_evidence_seconds",
        "source_resolution_evidence_shots",
        "source_resolution_frame_bound",
        "source_resolution_latch_fixes",
        "source_resolution_mixed_guard",
        "source_resolution_release_fade_s",
        "source_resolution_text_guard",
        "spectral_correction",
        "spyder4",
        "spyder5",
        "spyderx",
        "spyderx2",
        "ssim_bitrate_aware",
        "ssim_bitrate_floor",
        "ssim_residual_stabilise",
        "ssimdownscaler",
        "ssimsuperres",
        "standard",
        "start",
        "state_report",
        "statistical",
        "stats_overlay",
        "status",
        "step",
        "steps_down",
        "steps_up_bright",
        "steps_up_dark",
        "steps_up_split_apl",
        "subtitle_hold_ms",
        "subtitle_near_bar_px",
        "target_gamma",
        "target_latency_ms",
        "target_lookahead_note",
        "target_mode",
        "target_mode_refresh",
        "target_transfer",
        "target_white_percent",
        "td_anchored_carry",
        "td_bokeh_match_delta",
        "td_chroma_weights",
        "td_edge_upsample",
        "td_games_mode",
        "td_h_band_top_sigma",
        "td_hard_fb_gate",
        "td_limit_kappa",
        "td_lookahead_frames",
        "td_mode",
        "td_neighborhood_clamp",
        "td_overlay",
        "td_quality_signal",
        "td_region_deband",
        "td_region_tailoring",
        "td_smooth_grain_guard",
        "td_smooth_warp",
        "td_solver",
        "td_stats_pooling",
        "td_subpixel_debias",
        "temporal_detail",
        "temporal_dither",
        "temporal_dither_refresh",
        "terminator",
        "texture_restore",
        "texture_restore_cap",
        "thorough",
        "tick",
        "tick_ms",
        "timing_continuity_fixes",
        "together",
        "transcript_folder",
        "turns",
        "upscale_light", "upscale_route", "upscale_safe", "upscale_sharp", "upscale_sharp_antiring",
        "use_frame_queue",
        "use_mode",
        "user_action",
        "v210",
        "vector_demand",
        "verify",
        "verify_after",
        "verifying",
        "veto",
        "visibility",
        "warm_up",
        "warmup_minutes",
        "warmup_remaining",
        "whole",
        "whole_and_1001",
        "window",
        "ycbcr_12bit_capture",
    };
    const QByteArray latin = key.toLatin1();
    return std::binary_search(std::begin(keys), std::end(keys), latin.constData(),
        [](const char* a, const char* b) { return std::strcmp(a, b) < 0; });
}

// The Choice keys VP-V's editor rows add to a profile page (Bill's v1.4.02 pages have none of them).
// Bill's profile-page rules for his own choice keys - the "Inherited / not set" item is removed,
// a saved `auto` is a retired value - must not reach these: for VP-V an explicit `auto` is a live
// value and its rows keep their own inherit / Not set behaviour. Sorted (binary search).
bool IsVpvChoiceKey(const QString& key)
{
    static const char* const keys[] = {
        "active_picture_startup_hold",
        "adaptive_chroma_ssim",
        "adaptive_downscale",
        "adaptive_faithful",
        "adaptive_grain_map",
        "adaptive_motion",
        "adaptive_upscale",
        "adaptive_upscale_superres_scale",
        "appearance",
        "appearance_honour_l11",
        "appearance_room",
        "appearance_screen_white_measured",
        "cadence_class_fixes",
        "capture_path",
        "capture_upload",
        "chroma_upscale_vp",
        "cnn_residual_stabilise",
        "cut_soft_reset",
        "deband_grain",
        "deband_vp",
        "deband_vp_exclusive",
        "deband_vp_grain_guard",
        "dejudder_block_taper",
        "dejudder_est_candidates",
        "dejudder_est_gate",
        "dejudder_est_qpel",
        "dejudder_est_split",
        "dejudder_est_still_zero",
        "dejudder_estimate_ahead",
        "dejudder_even_rates",
        "dejudder_fade_match",
        "dejudder_gate",
        "dejudder_global_prior",
        "dejudder_global_two",
        "dejudder_landing_check",
        "dejudder_low_res",
        "dejudder_motion_rolloff",
        "dejudder_occlusion_fill",
        "dejudder_pixel_trust",
        "dejudder_pulldown",
        "dejudder_regional_hold",
        "dejudder_source_warp_filter",
        "dejudder_vector_smooth",
        "dejudder_verify",
        "dejudder_warp_stage",
        "detail_pulse_fast",
        "detail_pulse_stabilise",
        "dither_vectors",
        "downscale_light",
        "dv_display_mapping",
        "dv_l11_whitepoint",
        "dv_l1_authority",
        "dv_l1_cie_y",
        "dv_l254_trim_level",
        "dv_l3_scene_min",
        "dv_l5_bounds",
        "dv_l8_gamut_match",
        "dv_l8_targets",
        "dv_l9_primaries",
        "dv_ms_weight",
        "dv_post_decode_deband",
        "dv_resync_relatch",
        "dv_scene_refresh_reset",
        "dv_tone_mapping",
        "dv_trims",
        "dv_trims_ictcp_hue",
        "dv_trims_tone_chroma",
        "dv_tunnel_fixes",
        "dv_tunnel_gpu_unpack",
        "efficiency_fixes",
        "extended_range_more_cases",
        "fast_objects",
        "fbo_float32",
        "general_rate_fixes",
        "grain_sep_dct_shifts",
        "grain_sep_neighbours",
        "grain_sep_repeat_gate",
        "grain_separation",
        "hdr10_plus",
        "intent_black",
        "intent_content",
        "intent_display",
        "intent_motion",
        "intent_motion_policy",
        "interpolation",
        "interpolation_fallback",
        "interpolation_fill_gaps",
        "interpolation_grain",
        "latency_mode",
        "low_bitrate_handling",
        "low_latency_path",
        "motion_ahead_frames",
        "motion_engine",
        "motion_estimate_ahead_spare",
        "motion_history_fixes",
        "native_rgb_ingest",
        "nls_sampling",
        "occlusion_mask",
        "optical_flow",
        "optical_flow_cost_trust",
        "optical_flow_fb_check",
        "optical_flow_global",
        "optical_flow_global_fallback",
        "optical_flow_on_demand",
        "output_depth",
        "pulldown_fixes",
        "queue_timing_fixes",
        "rebase_kernel_match",
        "render_ahead",
        "render_ahead_queue_credit",
        "repeat_render_reuse",
        "residual_stabilise_grain_guard",
        "sdr_contrast_recovery",
        "sdr_tone_shape", "sharp_residual_stabilise",
        "source_class",
        "source_coding_fixes",
        "source_id_save_suspicious_clips",
        "source_range",
        "source_resolution",
        "source_resolution_cut_fixes",
        "source_resolution_frame_bound",
        "source_resolution_latch_fixes",
        "source_resolution_mixed_guard",
        "source_resolution_text_guard",
        "ssim_bitrate_aware",
        "ssim_residual_stabilise",
        "td_games_mode",
        "td_lookahead_frames",
        "temporal_dither",
        "texture_restore",
        "timing_continuity_fixes",
        "upscale_light", "upscale_route", "upscale_safe", "upscale_sharp",
        "vector_demand",
    };
    const QByteArray latin = key.toLatin1();
    return std::binary_search(std::begin(keys), std::end(keys), latin.constData(),
        [](const char* a, const char* b) { return std::strcmp(a, b) < 0; });
}

// VP-V hook for the Rendering profile's unset-key defaults: what an unset VP-V
// key shows (the renderer's own defaults, so it never says "Auto" wrongly).
// Returns true when `key` is a VP-V key; Bill's RenderingBuiltInDefault covers
// the rest. Merge v1.4.02: this was the tail of the [vprenderer] default block.
bool VpvRenderingDefault(const QString& key, QString& out)
{
    if (key == QStringLiteral("saturation")) { out = QStringLiteral("0"); return true; }
    if (key == QStringLiteral("source_geometry_detect")) { out = QStringLiteral("all"); return true; }   // SID r2: wide recognition
    if (key == QStringLiteral("temporal_detail")) { out = QStringLiteral("off"); return true; }          // TD-S7: off by default
    if (key == QStringLiteral("td_lookahead_frames")) { out = QStringLiteral("4"); return true; }        // Wave B (T-A7): 4 frames default
    if (key == QStringLiteral("td_games_mode")) { out = QStringLiteral("off"); return true; }            // Wave B (T-A3): off by default
    if (key == QStringLiteral("latency_mode")) { out = QStringLiteral("standard"); return true; }        // Wave B (T-A3): standard default
    if (key == QStringLiteral("fast_objects")) { out = QStringLiteral("off"); return true; }             // Wave B: fast_objects off by default
    if (key == QStringLiteral("grain_separation")) { out = QStringLiteral("off"); return true; }         // Wave B (T-A4): off by default
    if (key == QStringLiteral("grain_separation_stepdown_share")) { out = QStringLiteral("12"); return true; } // Wave B (T-A4): 12% default
    if (key == QStringLiteral("subtitle_hold_ms")) { out = QStringLiteral("250"); return true; }         // Hunt 2: 250 ms default
    if (key == QStringLiteral("subtitle_near_bar_px")) { out = QStringLiteral("20"); return true; }      // Hunt 2: 20 px default
    if (key == QStringLiteral("grain_sep_repeat_gate")) { out = QStringLiteral("auto"); return true; }   // Wave B (T-A4): auto default
    if (key == QStringLiteral("grain_sep_neighbours")) { out = QStringLiteral("auto"); return true; }    // F34: auto default
    if (key == QStringLiteral("grain_sep_dct_shifts")) { out = QStringLiteral("4"); return true; }       // F34: 4 shifts default
    if (key == QStringLiteral("grain_sep_kappa")) { out = QStringLiteral("1.0"); return true; }          // F34: 1.0 default
    if (key == QStringLiteral("source_id_save_suspicious_clips")) { out = QStringLiteral("off"); return true; } // SID-44: off default
    if (key == QStringLiteral("output_depth")) { out = QStringLiteral("auto"); return true; }            // Wave B (T-A5): auto default
    if (key == QStringLiteral("hdr10_plus")) { out = QStringLiteral("off"); return true; }               // Wave B (T-A6): off by default
    if (key == QStringLiteral("td_limit_kappa")) { out = QStringLiteral("1.0"); return true; }           // TD-U3: strict default 1.0
    if (key == QStringLiteral("td_mode")) { out = QStringLiteral("cell"); return true; }                 // TD-S7: cell default
    if (key == QStringLiteral("td_overlay")) { out = QStringLiteral("off"); return true; }               // TD-S7: overlay off
    if (key == QStringLiteral("td_solver")) { out = QStringLiteral("active_set"); return true; }         // TD-U2: exact active-set QP
    if (key == QStringLiteral("td_quality_signal")) { out = QStringLiteral("aligned_a2e"); return true; }// TD-U1: aligned sharpness + A2e
    if (key == QStringLiteral("td_stats_pooling")) { out = QStringLiteral("band_shrink"); return true; } // TD-U4: band pool + EB shrink
    if (key == QStringLiteral("td_anchored_carry")) { out = QStringLiteral("off"); return true; }        // TD-U5: default off
    if (key == QStringLiteral("td_smooth_warp")) { out = QStringLiteral("on"); return true; }            // 6.1 / L-1
    if (key == QStringLiteral("td_hard_fb_gate")) { out = QStringLiteral("on"); return true; }           // 6.2 / M-3
    if (key == QStringLiteral("td_chroma_weights")) { out = QStringLiteral("independent"); return true; }// 6.6
    if (key == QStringLiteral("td_smooth_grain_guard")) { out = QStringLiteral("on"); return true; }     // L-3
    if (key == QStringLiteral("td_subpixel_debias")) { out = QStringLiteral("off"); return true; }       // SOTA-2
    if (key == QStringLiteral("td_edge_upsample")) { out = QStringLiteral("off"); return true; }         // SOTA-4
    if (key == QStringLiteral("td_neighborhood_clamp")) { out = QStringLiteral("off"); return true; }    // SOTA-5
    if (key == QStringLiteral("td_region_tailoring")) { out = QStringLiteral("off"); return true; }      // Stage A4-1
    if (key == QStringLiteral("td_bokeh_match_delta")) { out = QStringLiteral("off"); return true; }     // Stage A4-1
    if (key == QStringLiteral("td_region_deband")) { out = QStringLiteral("off"); return true; }         // Stage A4-1
    if (key == QStringLiteral("td_h_band_top_sigma")) { out = QStringLiteral("0.0"); return true; }      // H-band top grain-omission cutoff
        // The renderer's own defaults (LibplaceboVideoRenderer.cpp's
        // settings, AdaptiveDownscale.h), so an unset choice says what
        // it really is (audit 2026-10-14c: these all showed "Auto").
        static const std::pair<const char*, const char*> choiceDefaults[] = {
            { "capture_path", "gpu" }, { "capture_upload", "auto" }, { "source_range", "auto" }, { "source_resolution", "auto" }, { "deband_vp", "off" }, { "low_bitrate_handling", "auto" }, { "cnn_residual_stabilise", "on" }, { "sharp_residual_stabilise", "on" }, { "ssim_residual_stabilise", "on" }, { "ssim_bitrate_aware", "on" }, { "optical_flow", "on" }, { "optical_flow_global", "on" }, { "rebase_kernel_match", "off" }, { "source_resolution_text_guard", "on" }, { "dejudder_even_rates", "whole" }, { "occlusion_mask", "off" },
            { "dejudder_warp_stage", "rendered" }, { "dejudder_global_prior", "on" },
            { "dejudder_vector_smooth", "on" }, { "dejudder_occlusion_fill", "off" },
            { "dejudder_est_candidates", "on" }, { "dejudder_est_qpel", "on" }, { "dejudder_est_still_zero", "on" }, { "dejudder_est_gate", "on" },
            { "dejudder_est_split", "off" }, { "dejudder_motion_rolloff", "off" }, { "dejudder_global_two", "on" },
            { "dejudder_regional_hold", "on" }, { "dejudder_pixel_trust", "on" }, { "dejudder_verify", "off" },
            { "dejudder_landing_check", "on" }, { "native_rgb_ingest", "on" }, { "dv_tunnel_gpu_unpack", "on" }, { "dv_trims", "on" }, { "dv_display_mapping", "vp" }, { "dv_post_decode_deband", "off" },
            { "dv_l1_authority", "off" },
            { "dv_l1_cie_y", "off" },
            { "dv_l3_scene_min", "off" },
            { "dv_l9_primaries", "off" },
            { "dv_scene_refresh_reset", "off" },
            { "dv_l5_bounds", "off" },
            { "dv_ms_weight", "off" },
            { "dv_l8_targets", "off" },
            { "dv_l8_gamut_match", "off" },
            { "dv_l254_trim_level", "off" },
            { "dv_trims_ictcp_hue", "off" },
            { "dv_trims_tone_chroma", "off" },
            { "dv_l11_whitepoint", "off" },
            { "dv_resync_relatch", "off" },
            { "dv_tone_mapping", "libplacebo" }, { "dejudder_pulldown", "off" },
            { "dejudder_fade_match", "on" }, { "dejudder_low_res", "all" }, { "dejudder_estimate_ahead", "on" },
            { "dejudder_block_taper", "off" }, { "dither_vectors", "auto" }, { "adaptive_downscale", "off" },
            { "adaptive_chroma_ssim", "off" }, { "adaptive_faithful", "auto" }, { "adaptive_grain_map", "on" },
            { "adaptive_upscale", "off" }, { "adaptive_upscale_superres_scale", "on" }, { "upscale_light", "linear" }, { "upscale_route", "off" }, { "upscale_sharp", "lanczos3" }, { "upscale_safe", "catmull_rom" },
            { "downscale_light", "linear" }, { "extended_range_more_cases", "on" }, { "sdr_tone_shape", "off" },
            { "motion_ahead_frames", "4" }, { "source_resolution_mixed_guard", "on" }, { "source_resolution_latch_fixes", "on" }, { "source_resolution_cut_fixes", "on" }, { "active_picture_startup_hold", "on" }, { "pulldown_fixes", "on" }, { "timing_continuity_fixes", "on" }, { "cadence_class_fixes", "on" }, { "motion_history_fixes", "on" }, { "vector_demand", "on" }, { "queue_timing_fixes", "on" }, { "general_rate_fixes", "on" }, { "efficiency_fixes", "on" },
            // Render-ahead (docs/VP-render-ahead-design.md).
            { "render_ahead", "off" }, { "dejudder_gate", "auto" }, { "render_ahead_queue_credit", "off" },
            // 2026-10-17: the engine's extras, the grain switches, the DV tunnel restore switch.
            { "optical_flow_global_fallback", "on" }, { "optical_flow_cost_trust", "off" }, { "optical_flow_fb_check", "off" },
            { "optical_flow_on_demand", "auto" }, { "motion_estimate_ahead_spare", "auto" },
            { "interpolation_grain", "preserve" }, { "dejudder_source_warp_filter", "catmull" },
            { "residual_stabilise_grain_guard", "on" }, { "deband_vp_grain_guard", "on" }, { "deband_grain", "off" }, { "deband_vp_exclusive", "on" },
            { "dv_tunnel_fixes", "on" },
            // Hunt 2 M1: the NLS warp's sampling.
            { "nls_sampling", "catmull" }, { "source_coding_fixes", "on" },
            // VP's 50/60p interpolation (owner defaults 2026-10-16).
            { "interpolation", "off" }, { "interpolation_fallback", "hold" }, { "interpolation_fill_gaps", "on" },
            { "source_class", "legacy" },   // audit 2026-10-16: showed "Default: Auto" (the runtime's 4)
            // Content recognition (intent interpreter item 1, 2026-10-17).
            { "intent_content", "off" },
            // Detail pulse stabilisation and texture restore (docs/VP-detail-restore.md).
            // detail_pulse_stabilise default OFF (owner 2026-11-11 19:39, doc 91 :106; TD precursor, on only by explicit choice).
            { "detail_pulse_stabilise", "off" }, { "detail_pulse_fast", "on" }, { "texture_restore", "off" },
            { "cut_soft_reset", "on" },   // C5 batch B (owner 2026-11-15 08:35 U7 Q4): default on, high bar
            // Intent remainder (2026-10-17): all experimental, default off.
            { "intent_motion", "off" }, { "intent_motion_policy", "display" },
            { "appearance", "off" }, { "appearance_honour_l11", "on" }, { "appearance_screen_white_measured", "off" }, { "appearance_room", "cinema" },   // CF-1 CAM-4
            { "intent_black", "off" }, { "intent_display", "off" },
            // W4 profile-defaults-parity (GEM-033, defaults verified against VpvRendererFields.h / AdaptiveDownscale.h):
            { "adaptive_motion", "off" }, { "chroma_upscale_vp", "off" }, { "fbo_float32", "auto" }, { "repeat_render_reuse", "off" }, { "source_resolution_frame_bound", "on" }, { "temporal_dither", "auto" } };
        for (const auto& entry : choiceDefaults)
            if (key == QLatin1String(entry.first)) { out = QString::fromLatin1(entry.second); return true; }
        if ((key.startsWith(QStringLiteral("dejudder_")) || key.startsWith(QStringLiteral("dither_")) ||
                key.startsWith(QStringLiteral("adaptive_")) || key == QStringLiteral("sdr_white_headroom") ||
                key == QStringLiteral("sdr_knee_start") || key == QStringLiteral("sdr_knee_strength") || key == QStringLiteral("ssim_bitrate_floor") || key == QStringLiteral("upscale_sharp_antiring") || key == QStringLiteral("render_ahead_utilisation") ||
                key.startsWith(QStringLiteral("source_resolution_auto_")) ||
                key.startsWith(QStringLiteral("source_resolution_evidence_")) ||
                // Hunt 3 (CFG2): the latch timing fields show 20 / 1.5 / 0.25.
                key == QStringLiteral("source_resolution_engage_max_wait_s") ||
                key == QStringLiteral("source_resolution_crossfade_s") ||
                key == QStringLiteral("source_resolution_release_fade_s") ||
                key == QStringLiteral("intent_content_hold_seconds") ||
                key == QStringLiteral("detail_pulse_cap") || key == QStringLiteral("texture_restore_cap") ||
                key.startsWith(QStringLiteral("intent_motion_")) || key == QStringLiteral("intent_ease_s") ||
                key.startsWith(QStringLiteral("appearance_")) ||
                key.startsWith(QStringLiteral("ambient_"))) &&
            key != QStringLiteral("dejudder_preset"))
        { out = QString(); return true; }
    return false;
}
}
