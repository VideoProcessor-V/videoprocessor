// VP-V section tests (settings agent, 2026-10-24): the tier data table and model, the delay
// budget display, and the VP-V page inside the editor (off screen like the rest of the suite).
// Registered from ConfigEditorWindowTests.cpp's main with one line: RunVpvConfigTests().
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>

#include "ConfigEditorWindow.h"
#include <VP-V/modules/control/config/editor/VpvConfigEditorAccess.h>
#include "ConfigEditorCore.h"
#include <VP-V/modules/control/config/config_pages/VpvConfigFormApi.h>
#include <VP-V/modules/control/config/config_pages/VpvConfigProviders.h>
#include <VP-V/modules/control/config/config_pages/VpvSection.h>
#include <VP-V/modules/control/config/config_pages/VpvTierTable.generated.h>
#include <VP-V/modules/control/config/config_pages/VpvOrganisation.h>
#define VPV_RENDERING_DEFAULTS_PURE
#include <VP-V/modules/control/config/config_pages/VpvRenderingDefaults.h>
#include <VP-V/modules/control/config/config_pages/VpvSetBy.h>

#include <ConfigFile.h>
#include <MainConfigSchema.h>
#include <VP-V/core/AdmissionTable.h>
#include <VP-V/core/DelayBudgetLadder.h>
#include <VP-V/host/ProfileSchemaHooks.h>
#include <VP-V/modules/colour/appearance/AppearanceStatus.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/config/VpvLiveFallbacksShm.h>
#include <VP-V/core/lib/RetiredSettings.h>
#include <VP-V/modules/output/calibration_lut/CalibrationLutHostPolicy.h>
#include <VP-V/modules/output/dither/TemporalDitherDefault.h>
#include <VP-V/modules/control/skeleton/SkeletonSettings.h>
#include <RendererProfileConfig.h>
#include <QualityProfileMigration.h>
#include <VP-V/modules/control/config/VpvProfilePolicy.h>
// CameraMotion.h has a member named `signals`, which Qt's keyword macro would rewrite: parse the header without it.
#pragma push_macro("signals")
#undef signals
#include <VP-V/modules/motion/estimation/global_model/link/CameraSettings.h>
#pragma pop_macro("signals")

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QApplication>
#include <QDialog>
#include <QMessageBox>
#include <QEvent>
#include <QFrame>
#include <QFile>
#include <QFontDatabase>
#include <QLabel>
#include <QPushButton>
#include <QRadioButton>
#include <QSet>
#include <QTabBar>
#include <QTabWidget>
#include <QStackedWidget>
#include <QStandardItemModel>
#include <QScrollBar>
#include <QScrollArea>
#include <QRegularExpression>
#include <QFormLayout>

#include <VP-V/modules/control/config/tests/ScopedVpvOffscreenFont.h>
#include <QAbstractButton>
#include <QAbstractItemView>
#include <QAbstractSpinBox>
#include <QColor>
#include <QElapsedTimer>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QLayout>
#include <QListView>
#include <QListWidget>
#include <QPointer>
#include <QProgressBar>
#include <QToolButton>
#include <QSlider>
#include <QDir>
#include <QDoubleSpinBox>
#include <QSpinBox>
#include <QTemporaryDir>
#include <QTimer>
#include <QWidget>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>

// The suite's helpers (ConfigEditorWindowTests.cpp), handed in by RunVpvConfigTests.
namespace
{
	std::function<void(bool, const char*)> g_require;
	std::function<void(ConfigEditorWindow&)> g_save;
	void require(bool condition, const char* message) { g_require(condition, message); }
	bool RowShown(QWidget* w);   // below (organisation tests)
	void saveBill(ConfigEditorWindow& window) { g_save(window); }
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
	void save(ConfigEditorWindow& window)
	{
		if (QDialog* dlg = VpvConfigEditorAccess::FindVpvDialog(window))
		{
			saveVpv(*dlg);
			return;
		}
		g_save(window);
	}
}

namespace
{
	template <typename T>
	T* control(QObject& root, const QString& name)
	{
		T* found = root.findChild<T*>(name);
		if (!found) throw std::runtime_error(("Missing control: " + name).toStdString());
		return found;
	}

	std::string S(const QString& text) { return text.toStdString(); }

	// A map-backed profile for the pure model tests.
	struct Profile
	{
		std::map<std::string, std::string> values;
		Vpv::Getter Get() const
		{
			return [this](const std::string& key)
			{
				const auto it = values.find(key);
				return it == values.end() ? std::string() : it->second;
			};
		}
		void Apply(const std::vector<std::pair<std::string, std::string>>& writes)
		{
			for (const auto& w : writes) values[w.first] = w.second;
		}
	};

	void testTableCoversEverySlot()
	{
		const Vpv::Table& t = Vpv::TierTable();
		require(t.slotList.size() >= 30, "every slots.json slot is in the table");
		std::map<std::string, int> owners;
		for (const Vpv::Unit& u : t.units)
			for (const char* s : u.slotIds) ++owners[s];
		for (const Vpv::SlotInfo& s : t.slotList)
		{
			const bool control = s.order >= 900 && std::string(s.unit) != "drive";
			require(control || owners[s.id] == 1, (std::string("slot in exactly one VP-V unit: ") + s.id).c_str());
			require(control || s.fallback != nullptr, (std::string("slot has a fallback entry: ") + s.id).c_str());
		}
		// Blueprint 5 (T-A2): every toggle has a default and is never a taste key; every featureCost entry
		// is backed by defaults and strictly obeys Admission::CostMark (blank when untimed; zero guessed marks).
		require(!t.featureCosts.empty(), "featureCosts table is populated");
		std::set<std::string> costKeys;
		for (const Vpv::FeatureCost& fc : t.featureCosts)
		{
			require(fc.key && *fc.key && fc.label && *fc.label && fc.unit && *fc.unit, "featureCost entry has key, label, and unit");
			require(costKeys.insert(fc.key).second, (std::string("duplicate featureCost key: ") + fc.key).c_str());
			require(*t.Default(fc.key) != 0, (std::string("featureCost key has a default: ") + fc.key).c_str());
			const std::string mark = Vpv::CostMarkFor(&fc);
			const std::string admissionMark = VpSkeleton::Admission::CostMark(fc.costMs, fc.measured);
			require(mark == admissionMark, (std::string("CostMarkFor must delegate directly to Admission::CostMark: ") + fc.key).c_str());
			if (fc.measured)
			{
				require(fc.costMs >= 0.0 && fc.provenance && *fc.provenance,
					(std::string("measured featureCost requires non-negative ms and provenance: ") + fc.key).c_str());
				require(mark == "+" || mark == "++" || mark == "+++",
					(std::string("measured featureCost must emit +/++/+++: ") + fc.key).c_str());
			}
			else
			{
				require(fc.costMs < 0.0 && mark.empty(),
					(std::string("untimed featureCost must have negative ms and blank mark (zero guessed marks): ") + fc.key).c_str());
			}
		}
		for (const Vpv::Unit& u : t.units)
		{
			std::set<std::string> tasteSet;
			for (const char* k : u.taste) tasteSet.insert(k);
			for (const Vpv::Toggle& tg : u.toggles)
			{
				require(*t.Default(tg.key) != 0, (std::string("toggle has a default: ") + tg.key).c_str());
				require(tasteSet.count(tg.key) == 0, (std::string("toggle is never also a taste key: ") + tg.key).c_str());
			}
		}
	}

	void testCostMarksAndGpuBudgetModel()
	{
		const Vpv::Table& t = Vpv::TierTable();
		// 1. Direct Admission::CostMark boundary contract (< 0.5 "+", 0.5..2.0 "++", > 2.0 "+++", untimed "").
		require(std::string(VpSkeleton::Admission::CostMark(0.0, true)) == "+", "0.0 ms measured -> +");
		require(std::string(VpSkeleton::Admission::CostMark(0.36, true)) == "+", "0.36 ms measured -> +");
		require(std::string(VpSkeleton::Admission::CostMark(0.49, true)) == "+", "0.49 ms measured -> +");
		require(std::string(VpSkeleton::Admission::CostMark(0.50, true)) == "++", "0.50 ms measured -> ++");
		require(std::string(VpSkeleton::Admission::CostMark(1.88, true)) == "++", "1.88 ms measured -> ++");
		require(std::string(VpSkeleton::Admission::CostMark(2.00, true)) == "++", "2.00 ms measured -> ++");
		require(std::string(VpSkeleton::Admission::CostMark(2.01, true)) == "+++", "2.01 ms measured -> +++");
		require(std::string(VpSkeleton::Admission::CostMark(4.20, true)) == "+++", "4.20 ms measured -> +++");
		// Untimed / invalid negative controls: never fabricate a cost mark.
		require(std::string(VpSkeleton::Admission::CostMark(-1.0, false)).empty(), "untimed (-1, false) -> blank");
		require(std::string(VpSkeleton::Admission::CostMark(1.25, false)).empty(), "unmeasured (1.25, false) -> blank");
		require(std::string(VpSkeleton::Admission::CostMark(-0.1, true)).empty(), "negative ms (-0.1, true) -> blank");
		require(std::string(Vpv::CostMarkFor(nullptr)).empty(), "CostMarkFor(nullptr) -> blank");

		// 2. Real ledger marks on Vpv::TierTable() entries (measured + / ++ / +++ vs untimed blank).
		require(std::string(Vpv::CostMarkForKey(t, "capture_path")) == "+", "capture_path (0.36 ms) -> +");
		require(std::string(Vpv::CostMarkForKey(t, "dv_tunnel_gpu_unpack")) == "+", "dv_tunnel_gpu_unpack (0.41 ms) -> +");
		require(std::string(Vpv::CostMarkForKey(t, "deband_vp")) == "++", "deband_vp (0.80 ms) -> ++");
		require(std::string(Vpv::CostMarkForKey(t, "optical_flow")) == "++", "optical_flow (1.88 ms) -> ++");
		require(std::string(Vpv::CostMarkForKey(t, "texture_restore")) == "++", "texture_restore (1.88 ms) -> ++");
		require(std::string(Vpv::CostMarkForKey(t, "adaptive_downscale")) == "+++", "adaptive_downscale (2.40 ms) -> +++");
		require(std::string(Vpv::CostMarkForKey(t, "fbo_float32")) == "+++", "fbo_float32 (2.80 ms) -> +++");
		require(std::string(Vpv::CostMarkForKey(t, "source_resolution")) == "+++", "source_resolution (3.50 ms) -> +++");
		require(std::string(Vpv::CostMarkForKey(t, "temporal_dither")) == "+++", "temporal_dither (4.20 ms) -> +++");
		require(std::string(Vpv::CostMarkForKey(t, "dejudder_strength")) == "+++", "dejudder_strength (7.00 ms) -> +++");
		for (const char* untimedKey : { "temporal_detail", "grain_separation", "fast_objects", "hdr10_plus",
			"detail_pulse_stabilise", "interpolation", "render_ahead", "dejudder_est_qpel", "dejudder_est_split" })
			require(std::string(Vpv::CostMarkForKey(t, untimedKey)).empty(),
				(std::string("untimed feature must return blank cost mark: ") + untimedKey).c_str());

		// 3. Static GPU budget computation at 4K30 reference period (33.3667 ms): exact measured sums + separate untimed count.
		Profile p;   // nothing set: VP's built-in defaults
		const Vpv::BudgetSummary defBudget = Vpv::ComputeBudget(t, p.Get());
		require(std::abs(defBudget.budgetMs - (1000.0 * 1001.0 / 30000.0)) < 1e-9,
			"budget period is exact NTSC 4K30 period (33.3667 ms)");
		const double expectedDefaultMs = 0.36 + 0.41 + 1.88 + 3.50 + 2.80 + 4.20;   // capture_path + dv_tunnel + optical_flow + source_res + fbo_float32 + temporal_dither
		require(defBudget.measuredCount == 6 && std::abs(defBudget.measuredMs - expectedDefaultMs) < 1e-9,
			"shipped defaults enable 6 measured features totalling 13.15 ms");
		require(defBudget.untimedCount == 1 && defBudget.untimedEnabled.size() == 1 &&
			std::string(defBudget.untimedEnabled[0]->key) == "dejudder_est_qpel",
			"shipped defaults count dejudder_est_qpel as + 1 untimed without fabricating ms");

		// Enabling a measured feature adds its exact ledger ms; enabling an untimed feature increments untimedCount only.
		p.values["deband_vp"] = "on";
		const Vpv::BudgetSummary withDeband = Vpv::ComputeBudget(t, p.Get());
		require(withDeband.measuredCount == 7 && std::abs(withDeband.measuredMs - (expectedDefaultMs + 0.80)) < 1e-9 &&
			withDeband.untimedCount == 1, "enabling deband_vp adds exactly 0.80 ms and leaves untimedCount unchanged");

		p.values["grain_separation"] = "auto";
		p.values["fast_objects"] = "on";
		const Vpv::BudgetSummary withUntimed = Vpv::ComputeBudget(t, p.Get());
		require(withUntimed.measuredCount == 7 && std::abs(withUntimed.measuredMs - (expectedDefaultMs + 0.80)) < 1e-9 &&
			withUntimed.untimedCount == 3, "enabling untimed features adds 0 ms and increments untimedCount to 3");

		// Turning every costed feature off yields 0.00 ms and 0 untimed.
		Profile allOff;
		for (const Vpv::FeatureCost& fc : t.featureCosts)
		{
			const std::string offs = fc.offValues ? fc.offValues : "off";
			const size_t comma = offs.find(',');
			allOff.values[fc.key] = Vpv::Trim(comma == std::string::npos ? offs : offs.substr(0, comma));
		}
		const Vpv::BudgetSummary zeroBudget = Vpv::ComputeBudget(t, allOff.Get());
		require(zeroBudget.measuredCount == 0 && std::abs(zeroBudget.measuredMs) < 1e-12 && zeroBudget.untimedCount == 0,
			"turning all costed features off yields 0.00 ms and 0 untimed");

		require(Vpv::SameValue("true", "on") && Vpv::SameValue("0.20", "0.2") && !Vpv::SameValue("0.2", "0.25"),
			"value comparison");
		require(Vpv::ManagedKeys(t).count("latency_mode") == 1 && Vpv::ManagedKeys(t).count("output_depth") == 1 &&
			Vpv::ManagedKeys(t).count("dejudder_strength") == 0,
			"managed keys include VP-V toggles (including T-B1), never taste keys");
	}

	void testDelayBudget()
	{
		const auto rates = DelayBudget::StandardRates();
		const double recommended = DelayBudget::BudgetForFrames(4, rates);
		require(std::abs(recommended - 267.0) < 1e-9, "4 frames at 23.976 on a 60 Hz display recommend 267 ms (display phase included)");
		for (int frames : { 4, 3, 2 })
		{
			const double budget = DelayBudget::BudgetForFrames(frames, rates);
			for (double fps : rates)
			{
				const DelayBudget::Plan plan = DelayBudget::Compute(DelayBudget::InputsFor(budget, fps));
				require(plan.queueFrames >= frames, "the budget gives at least its frames at every rate");
				require(std::abs(DelayBudget::TotalMs(plan) - budget) < 1e-6, "the total delay is the same at every rate");
				require(plan.paddingMs >= 0.0, "padding is never negative");
			}
		}
		const DelayBudget::Plan zeroAhead = DelayBudget::Compute(DelayBudget::InputsFor(100.0, rates.front()));
		require(zeroAhead.feasible && zeroAhead.queueFrames == 0 && zeroAhead.degraded,
			"F8: 100 ms exceeds fixed costs so timed hold stays active with 0 look-ahead frames");
		const DelayBudget::Plan tight = DelayBudget::Compute(DelayBudget::InputsFor(80.0, rates.front()));
		require(!tight.feasible && std::string(DelayBudget::LevelName(tight)) == "too short",
			"a delay at or below fixed costs says so instead of pretending");
	}

	const char* kFixture =
		"[vprenderer]\nsdr_target_nits: 100\n"
		"[vprenderer.Cinema]\nquality: high\n"
		"[queue]\ntarget_latency_ms: 250\n";

	QString VpvPath(const QString& hostPath)
	{
		return QString::fromStdWString(Vpv::SidecarConfig::ResolveVpvConfigPathW(hostPath.toStdWString()));
	}

	QString WriteRawFixture(QTemporaryDir& dir, const char* text)
	{
		const QString path = dir.filePath(QStringLiteral("VideoProcessor.cfg"));
		QFile file(path);
		require(file.open(QIODevice::WriteOnly | QIODevice::Truncate), "Cannot create the raw fixture");
		file.write(text);
		return path;
	}

	// Stage C: splits mixed fixtures into pure Bill VideoProcessor.cfg + sibling vpv.cfg
	// using Vpv::SidecarConfig ownership predicates, keeping Bill's VideoProcessor.cfg pure.
	QString WriteFixture(QTemporaryDir& dir, const char* text = kFixture)
	{
		const QString hostPath = dir.filePath(QStringLiteral("VideoProcessor.cfg"));
		const QString vpvPath = VpvPath(hostPath);
		QByteArray hostOut;
		QByteArray vpvOut;
		std::string currentSection;
		std::string currentHeader;
		bool hostHasHeader = false;
		bool vpvHasHeader = false;

		auto emitHostHeader = [&]()
		{
			if (!hostHasHeader && !currentHeader.empty())
			{
				hostOut.append(currentHeader.c_str(), static_cast<int>(currentHeader.size()));
				hostOut.append('\n');
				hostHasHeader = true;
			}
		};
		auto emitVpvHeader = [&]()
		{
			if (!vpvHasHeader && !currentHeader.empty())
			{
				vpvOut.append(currentHeader.c_str(), static_cast<int>(currentHeader.size()));
				vpvOut.append('\n');
				vpvHasHeader = true;
			}
		};

		std::istringstream in(text ? text : "");
		std::string line;
		while (std::getline(in, line))
		{
			if (!line.empty() && line.back() == '\r') line.pop_back();
			const std::string trimmed = ConfigFile::Trim(line);
			if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';')
			{
				hostOut.append(line.c_str(), static_cast<int>(line.size()));
				hostOut.append('\n');
				continue;
			}
			if (trimmed.front() == '[' && trimmed.back() == ']')
			{
				currentHeader = trimmed;
				currentSection = ConfigFile::NormalizeName(trimmed.substr(1, trimmed.size() - 2));
				hostHasHeader = false;
				vpvHasHeader = false;
				if (Vpv::SidecarConfig::IsVpvOwnedSection(currentSection))
					emitVpvHeader();
				else
					emitHostHeader();
				continue;
			}
			const size_t sep = line.find_first_of(":=");
			if (sep == std::string::npos)
			{
				if (Vpv::SidecarConfig::IsVpvOwnedSection(currentSection))
				{
					emitVpvHeader();
					vpvOut.append(line.c_str(), static_cast<int>(line.size()));
					vpvOut.append('\n');
				}
				else
				{
					emitHostHeader();
					hostOut.append(line.c_str(), static_cast<int>(line.size()));
					hostOut.append('\n');
				}
				continue;
			}
			const std::string normKey = ConfigFile::NormalizeName(line.substr(0, sep));
			const std::string rawVal = ConfigFile::Trim(line.substr(sep + 1));
			if (Vpv::SidecarConfig::IsVpvOwnedSection(currentSection) ||
				Vpv::SidecarConfig::IsVpvOwnedKey(currentSection, normKey, rawVal))
			{
				emitVpvHeader();
				vpvOut.append(line.c_str(), static_cast<int>(line.size()));
				vpvOut.append('\n');
			}
			else
			{
				emitHostHeader();
				hostOut.append(line.c_str(), static_cast<int>(line.size()));
				hostOut.append('\n');
			}
		}
		{
			QFile file(hostPath);
			require(file.open(QIODevice::WriteOnly | QIODevice::Truncate), "Cannot create the host fixture");
			file.write(hostOut);
		}
		if (!vpvOut.isEmpty())
		{
			QFile file(vpvPath);
			require(file.open(QIODevice::WriteOnly | QIODevice::Truncate), "Cannot create the vpv.cfg fixture");
			file.write(vpvOut);
		}
		else
		{
			QFile::remove(vpvPath);
		}
		return hostPath;
	}

	// Default renderer profile section in sibling vpv.cfg (or hostPath if vpv.cfg is absent).
	std::string DefaultProfile(const QString& path)
	{
		const QString vpv = QFile::exists(VpvPath(path)) ? VpvPath(path) : path;
		QFile file(vpv);
		if (!file.open(QIODevice::ReadOnly)) return "vprenderer";
		std::vector<std::string> rendererSections;
		bool hasBare = false;
		for (const QByteArray& line : file.readAll().split('\n'))
		{
			const QString text = QString::fromUtf8(line).trimmed();
			if (text.compare(QStringLiteral("[vprenderer]"), Qt::CaseInsensitive) == 0)
				hasBare = true;
			else if (text.startsWith(QStringLiteral("[vprenderer."), Qt::CaseInsensitive) && text.endsWith(QLatin1Char(']')))
				rendererSections.push_back(text.mid(1, text.size() - 2).toLower().toStdString());
		}
		for (const char* preferred : { "vprenderer.profile_1", "vprenderer.default" })
			for (const std::string& sec : rendererSections)
				if (sec == preferred) return sec;
		if (hasBare) return "vprenderer";
		return rendererSections.empty() ? std::string("vprenderer") : rendererSections.front();
	}

	std::string FileText(const QString& path)
	{
		QFile file(path);
		return file.open(QIODevice::ReadOnly) ? file.readAll().toStdString() : std::string();
	}

	void requireVpReads(const QString& path)
	{
		ConfigFile hostConfig;
		require(hostConfig.Load(path.toStdString(), ConfigFile::ReadPolicy::Fresh), "saved host config reloads");
		std::string error;
		require(MainConfigSchema::Validate(hostConfig, error), ("Bill MainConfigSchema rejects VideoProcessor.cfg: " + error).c_str());
		RendererProfileConfig::Model model;
		require(RendererProfileConfig::Read(hostConfig, model, error), ("Bill RendererProfileConfig rejects VideoProcessor.cfg: " + error).c_str());
		const QString vpv = VpvPath(path);
		if (QFile::exists(vpv))
		{
			ConfigFile vpvConfig;
			require(vpvConfig.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "saved vpv.cfg reloads");
			require(Vpv::SidecarConfig::ValidateVpvConfig(vpvConfig, error), ("VP-V sidecar validator rejects vpv.cfg: " + error).c_str());
		}
	}

	void testPromotedMainControlsSaveAndReadBack()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir);
		const QString vpv = VpvPath(path);
		const std::string hostBefore = FileText(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			// Blueprint 5 (T-A2): zero global tier buttons, zero unit tier sliders, zero tier_keys cards.
			for (const char* removed : { "global_tier.btn.classic", "global_tier.btn.low", "global_tier.btn.mid",
				"global_tier.btn.upper", "global_tier.reset", "global_tier.name", "global_tier.summary", "global_tier.chips",
				"motion.tier", "repair.tier", "scaling.tier", "output.tier",
				"motion.card.tier_keys", "repair.card.tier_keys", "scaling.card.tier_keys", "output.card.tier_keys" })
				require(dlg.findChild<QWidget*>(Vpv::ObjectName(QString::fromLatin1(removed))) == nullptr,
					(std::string("Blueprint 5: removed tier control still present: ") + removed).c_str());

			// All 11 formerly tier-locked keys live directly on their promoted Main cards and are directly editable.
			struct PromotedKey { const char* key; const char* cardBody; };
			const PromotedKey kPromoted[11] = {
				{ "optical_flow", "motion.card.estimation.body" },
				{ "motion_ahead_frames", "motion.card.estimation.body" },
				{ "dejudder_est_qpel", "motion.card.estimation.body" },
				{ "dejudder_est_split", "motion.card.estimation.body" },
				{ "deband_vp", "repair.card.deband.body" },
				{ "detail_pulse_stabilise", "repair.card.restore.body" },
				{ "texture_restore", "repair.card.restore.body" },
				{ "source_resolution", "scaling.card.rebase.body" },
				{ "adaptive_downscale", "scaling.card.grain.body" },
				{ "adaptive_w_base", "scaling.card.grain.body" },
				{ "temporal_dither", "output.card.dither.body" },
			};
			for (const PromotedKey& pk : kPromoted)
			{
				auto* body = control<QWidget>(dlg, Vpv::ObjectName(QString::fromLatin1(pk.cardBody)));
				auto* ctrl = control<QWidget>(dlg, QStringLiteral("config.vprenderer.") + QString::fromLatin1(pk.key));
				require(body->isAncestorOf(ctrl),
					(std::string("Blueprint 5: promoted key not on its Main card: ") + pk.key + " -> " + pk.cardBody).c_str());
				// adaptive_w_base is enabled when adaptive_downscale is on; the other 10 are enabled immediately on default config.
				if (std::string(pk.key) != "adaptive_w_base")
					require(ctrl->isEnabled(), (std::string("Blueprint 5: promoted key must be directly editable without Custom: ") + pk.key).c_str());
			}

			// Edit promoted keys directly on their Main cards and save to vpv.cfg (Bill untouched).
			auto pick = [&](const char* key, const char* value)
			{
				auto* combo = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.") + QString::fromLatin1(key));
				const int idx = combo->findData(QString::fromLatin1(value));
				require(idx >= 0, (std::string("promoted combo missing value: ") + key + "=" + value).c_str());
				combo->setCurrentIndex(idx);
				QCoreApplication::processEvents();
			};
			pick("deband_vp", "on");
			pick("dejudder_est_split", "on");
			pick("adaptive_downscale", "on");
			auto* wBase = control<QLineEdit>(dlg, QStringLiteral("config.vprenderer.adaptive_w_base"));
			require(wBase->isEnabled(), "adaptive_w_base is directly editable once adaptive_downscale is on");
			wBase->setText(QStringLiteral("0.2"));
			emit wBase->editingFinished();
			pick("temporal_dither", "sigma_delta");
			QCoreApplication::processEvents();
			saveVpv(dlg);
		}
		require(FileText(path) == hostBefore, "Bill's VideoProcessor.cfg must remain untouched after VP-V promoted-control save");
		ConfigFile config;
		require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "reload vpv.cfg");
		const std::string main = DefaultProfile(path);
		for (const auto& kv : std::map<std::string, std::string>{ { "optical_flow", "on" }, { "texture_restore", "off" },
			{ "deband_vp", "on" }, { "source_resolution", "auto" }, { "adaptive_downscale", "on" }, { "temporal_dither", "sigma_delta" },
			{ "dejudder_est_split", "on" }, { "adaptive_w_base", "0.2" } })
		{
			std::string v;
			if (!config.TryGetString(main, kv.first, v)) v = Vpv::TierTable().Default(kv.first);
			require(Vpv::SameValue(v, kv.second), ("promoted key effective after save: " + kv.first + " = " + v + "\n" + FileText(vpv)).c_str());
		}
		std::string written;
		require(!config.TryGetString(main, "optical_flow", written), "an untouched key already at VP's default is not written");
		requireVpReads(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			auto* deband = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.deband_vp"));
			require(deband->currentData().toString() == QStringLiteral("on"),
				"promoted deband_vp=on reads back after reopening");
			// A named profile inherits the default profile's promoted setting and can override it independently.
			auto* profile = control<QComboBox>(dlg, Vpv::ObjectName("profile"));
			profile->setCurrentIndex(profile->findData(QStringLiteral("vprenderer.Cinema")));
			QCoreApplication::processEvents();
			require(deband->property("effectiveValue").toString().compare(QStringLiteral("on"), Qt::CaseInsensitive) == 0,
				"a named profile inherits the default profile's deband_vp=on");
			deband->setCurrentIndex(deband->findData(QStringLiteral("off")));
			QCoreApplication::processEvents();
			saveVpv(dlg);
		}
		std::string v;
		require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh) && config.TryGetString("vprenderer.cinema", "deband_vp", v) && v == "off",
			"a named profile's promoted edit is written to that profile in vpv.cfg");
		require(config.TryGetString(main, "deband_vp", v) && v == "on", "the default profile is unchanged");
		require(FileText(path) == hostBefore, "Bill's VideoProcessor.cfg must remain untouched");
	}

	void testManagedControlsAndOriginalPathway()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir);
		const QString vpv = VpvPath(path);
		const std::string hostBefore = FileText(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			// P-CONFIG H3: one control per VP-V key — no duplicate config.vprenderer.adaptive_upscale widget; single live control is vpv.scaling.adaptive_upscale.
			require(dlg.findChild<QWidget*>(QStringLiteral("config.vprenderer.adaptive_upscale")) == nullptr &&
				window.findChild<QWidget*>(QStringLiteral("config.vprenderer.adaptive_upscale")) == nullptr,
				"H3: no duplicate config.vprenderer.adaptive_upscale widget remains");
			auto* vpvUpscale = control<QWidget>(dlg, Vpv::ObjectName("scaling.adaptive_upscale"));
			require(vpvUpscale->isEnabled(), "the single VP-V control for adaptive_upscale is enabled on the VP-V pathway");
			auto* taste = dlg.findChild<QWidget*>(QStringLiteral("config.vprenderer.dejudder_strength"));
			require(!taste || !taste->property("vpvManaged").toBool(), "the motion taste fields are never greyed");
			auto* pathway = control<QComboBox>(dlg, Vpv::ObjectName("pathway"));
			pathway->setCurrentIndex(1);
			QCoreApplication::processEvents();
			// Organisation pass 2: the Original pathway switches every VP addition off, so the whole VP-V
			// page (tiers, switches and the VP rows it hosts) is disabled; Bill's controls stay live.
			require(!control<QWidget>(dlg, Vpv::ObjectName("content"))->isEnabled() &&
				!control<QWidget>(dlg, QStringLiteral("config.vprenderer.texture_restore_cap"))->isEnabled(),
				"Original pathway disables the VP-V page and the VP rows it hosts");
			require(control<QWidget>(dlg, Vpv::ObjectName("original_note"))->isVisibleTo(control<QWidget>(dlg, Vpv::ObjectName("section"))),
				"Original pathway says why the page is disabled");
			require(control<QWidget>(window, QStringLiteral("config.vprenderer.scaling.deband_strength"))->isEnabled(),
				"Bill's own controls stay live in the Original pathway");
			require(!vpvUpscale->isEnabled(), "the single VP-V control for adaptive_upscale is disabled in the Original pathway");
			saveVpv(dlg);
		}
		std::string v;
		ConfigFile config;
		require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh) && config.TryGetString("vpv", "pipeline_original_pathway", v) && v == "on",
			"the pathway is stored in the namespaced [vpv] section of vpv.cfg");
		require(FileText(path) == hostBefore, "Bill's VideoProcessor.cfg must remain untouched");
		requireVpReads(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			require(!control<QWidget>(dlg, Vpv::ObjectName("content"))->isEnabled() &&
				control<QWidget>(window, QStringLiteral("config.vprenderer.scaling.deband_strength"))->isEnabled(),
				"reopened in Original pathway: the VP-V page disabled, Bill's controls live");
			control<QComboBox>(dlg, Vpv::ObjectName("pathway"))->setCurrentIndex(0);
			saveVpv(dlg);
		}
		ConfigFile reloaded;
		require(reloaded.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh) && reloaded.TryGetString("vpv", "pipeline_original_pathway", v) && v == "off",
			"back to VP-V writes 'off' explicitly in vpv.cfg, so a [vprenderer] value cannot win (skeleton audit item 6)");
	}

	void testUnbuiltSlotsAndToggles()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir);
		const QString vpv = VpvPath(path);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		auto* planned = control<QCheckBox>(dlg, Vpv::ObjectName("repair.planned.encoding_repair"));
		require(!planned->isEnabled() && planned->text().contains(QStringLiteral("not yet implemented")),
			"an unbuilt slot's setting is shown disabled as not yet implemented");
		require(dlg.findChild<QWidget*>(Vpv::ObjectName("scaling.tier.planned")) == nullptr &&
			dlg.findChild<QSlider*>(Vpv::ObjectName("scaling.tier")) == nullptr,
			"Blueprint 5: unit tier sliders and planned tier labels are removed");
		require(control<QLabel>(dlg, Vpv::ObjectName("repair.slots"))->text().contains(QStringLiteral("not yet implemented")),
			"placeholder slots are listed as not yet implemented");
		require(control<QLabel>(dlg, Vpv::ObjectName("fallbacks"))->text().startsWith(QStringLiteral("Fallbacks engaged:")),
			"the Fallbacks engaged heading is shown");
		const QString delay = control<QLabel>(dlg, Vpv::ObjectName("input.delay"))->text();
		// CFB-LAT: the card states the decided standard and the AVR-safe ceiling (derived), not the stale 4-frame
		// recommendation; the fixture's explicit value is the chosen one, not marked as the default.
		const int standardMs = static_cast<int>(std::lround(DelayBudget::Inputs().budgetMs));
		const int avrSafeMs = static_cast<int>(std::lround((4.0 / 5.0) * DelayBudget::Inputs().budgetMs));
		const double staleMs = DelayBudget::BudgetForFrames(DelayBudget::kDesignDepth, DelayBudget::StandardRates());
		require(delay.contains(QStringLiteral("Standard: <b>%1 ms</b>").arg(standardMs)) &&
			delay.contains(QStringLiteral("AVR-safe: %1 ms").arg(avrSafeMs)) &&
			!delay.contains(QStringLiteral("Recommended: %1 ms").arg(staleMs, 0, 'f', 0)) &&
			delay.contains(QStringLiteral("Target delay: <b>%1 ms</b>").arg(standardMs)) && !delay.contains(QStringLiteral("(default)")),
			("the delay card does not state the standard, the AVR-safe value and the chosen one: " + S(delay)).c_str());
		auto* deband = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.deband_vp"));
		const QString debandBefore = deband->currentData().toString();
		auto* guard = control<QComboBox>(dlg, Vpv::ObjectName("repair.deband_vp_grain_guard"));
		require(dlg.findChild<QSlider*>(Vpv::ObjectName("repair.tier")) == nullptr, "Blueprint 5: no repair.tier slider");
		guard->setCurrentIndex(guard->findData(QStringLiteral("veto")));
		QCoreApplication::processEvents();
		require(deband->currentData().toString() == debandBefore, "a toggle edit never alters sibling deband_vp");
		saveVpv(dlg);
		ConfigFile config;
		std::string v;
		require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh) && config.TryGetString(DefaultProfile(path), "deband_vp_grain_guard", v) && v == "veto",
			"a toggle writes its key to vpv.cfg");
	}
}

namespace
{
	void testExpertPipelineKeys()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir);
		const QString vpv = VpvPath(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			auto* order = control<QLineEdit>(dlg, Vpv::ObjectName("expert.pipeline_order"));
			auto* status = control<QLabel>(dlg, Vpv::ObjectName("expert.pipeline_order.status"));
			order->setText(QStringLiteral("output.dither, input.capture"));
			QMetaObject::invokeMethod(order, "editingFinished", Qt::DirectConnection);
			require(status->text().startsWith(QStringLiteral("Not saved:")),
				("an order the renderer would reject shows its reason: " + status->text()).toStdString().c_str());
			order->setText(QStringLiteral("repair.encoding, scaling.rebase"));
			QMetaObject::invokeMethod(order, "editingFinished", Qt::DirectConnection);
			require(status->text() == QStringLiteral("Accepted."), ("the repair-first order is accepted: " + status->text()).toStdString().c_str());
			auto* off = control<QLineEdit>(dlg, Vpv::ObjectName("expert.pipeline_slots_off"));
			off->setText(QStringLiteral("repair.texture_restore, colour.appearance"));
			QMetaObject::invokeMethod(off, "editingFinished", Qt::DirectConnection);
			auto* lut = control<QComboBox>(dlg, Vpv::ObjectName("expert.calibration_lut_stage"));
			lut->setCurrentIndex(1);
			auto* merged = control<QCheckBox>(dlg, Vpv::ObjectName("expert.output_segments_merged"));
			require(!merged->isChecked(), "the merged output chain is off by default");
			require(merged->toolTip().contains(QStringLiteral("off until its GPU check passes")), "the merged output chain says why it is off");
			merged->setChecked(true);
			control<QComboBox>(dlg, Vpv::ObjectName("expert.entrance_gpu_drain"))->setCurrentIndex(2);
			auto* ditherNeed = control<QComboBox>(dlg, Vpv::ObjectName("expert.dither_need"));
			require(ditherNeed->currentIndex() == 0, "dither_need is off by default");
			ditherNeed->setCurrentIndex(1);
			require(dlg.findChild<QCheckBox*>(Vpv::ObjectName("expert.frame_analysis_store")) == nullptr,
				"F171: retired frame_analysis_store checkbox must be removed from Developer page");
			auto* resync = control<QComboBox>(dlg, Vpv::ObjectName("expert.resync_event"));
			require(resync->currentIndex() == 0, "the resync event is off by default");
			require(resync->count() == 3 && resync->itemData(2).toString() == QStringLiteral("on"), "the resync event offers off, shadow and on");
			resync->setCurrentIndex(1);
			auto* hdr = control<QComboBox>(dlg, Vpv::ObjectName("expert.hdr_inference"));
			require(hdr->currentIndex() == 0, "hdr_inference shows vp by default");
			hdr->setCurrentIndex(1);
			saveVpv(dlg);
		}
		ConfigFile config;
		std::string v;
		require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh) && config.TryGetString("vpv", "pipeline_order", v) &&
			v == "repair.encoding, scaling.rebase", "the accepted order is stored in [vpv] of vpv.cfg");
		require(config.TryGetString("vpv", "pipeline_slots_off", v) && v == "repair.texture_restore, colour.appearance",
			"the stages switched off are stored in [vpv]");
		require(config.TryGetString("vpv", "calibration_lut_stage", v) && v == "vp", "the LUT stage is stored in [vpv]");
		require(config.TryGetString("vpv", "output_segments_merged", v) && v == "on", "the merged output chain is stored in [vpv]");
		require(config.TryGetString("vpv", "entrance_gpu_drain", v) && v == "finish", "the entrance GPU drain is stored in [vpv]");
		require(config.TryGetString("vpv", "dither_need", v) && v == "auto", "dither_need is stored in [vpv]");
		require(!config.TryGetString("vpv", "frame_analysis_store", v), "F171: retired frame_analysis_store is not written by the UI");
		require(config.TryGetString("vpv", "resync_event", v) && v == "shadow", "the resync event shadow is stored in [vpv]");
		require(config.TryGetString("vpv", "hdr_inference", v) && v == "original", "the HDR inference choice is stored in [vpv]");
		requireVpReads(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			auto* pathway = control<QComboBox>(dlg, Vpv::ObjectName("pathway"));
			pathway->setCurrentIndex(1);
			QCoreApplication::processEvents();
			require(!control<QCheckBox>(dlg, Vpv::ObjectName("expert.output_segments_merged"))->isEnabled(),
				"the merged output chain is disabled in the Original pathway");
		}
	}

	// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2/s9): camera_model defaults ON when missing (untouched
	// save writes nothing, unticking writes explicit "off"), Original pathway forces it off, and all retired legacy
	// [vpv.camera] switches stay disabled ("no longer used") while preserving any stored file values untouched.
	void testCameraModelControlsReachVp()
	{
		static const char* const kBoolKeys[] = { "camera_labels_gpu", "camera_meas_model_global", "camera_meas_guided_candidate",
			"camera_meas_narrow_window", "camera_meas_e1_skip", "camera_meas_static_gate", "camera_meas_cut_skip",
			"camera_meas_fade_normalised", "camera_meas_flash_bridge", "camera_meas_temporal_seed", "camera_meas_tiny_mover_roi",
			"camera_use_grain", "camera_use_detail", "camera_use_dither", "camera_use_deband", "camera_use_filler", "camera_use_dejudder", "camera_use_drive",
			"camera_fit_water_exclude", "camera_fit_dyn_texture", "camera_fit_static_camera" };
		QTemporaryDir dir;
		const QString path = WriteFixture(dir);
		const QString vpv = VpvPath(path);
		// 1. Default ON, untouched save writes nothing, all retired switches disabled "no longer used".
		{
			ConfigEditorWindow window(path, 0, true);
			(void)openVpv(window);
			auto* model = control<QCheckBox>(window, Vpv::ObjectName("camera.camera_model"));
			auto* overlay = control<QComboBox>(window, Vpv::ObjectName("camera.camera_model_overlay"));
			require(model->isChecked() && model->isEnabled(), "camera_model is ON and enabled by default (owner 28 Dec 2026)");
			require(overlay->currentIndex() == 0 && !overlay->isEnabled() &&
				overlay->toolTip().contains(QStringLiteral("No longer used"), Qt::CaseInsensitive),
				"retired camera_model_overlay is off and disabled as no longer used");
			require(control<QWidget>(window, Vpv::ObjectName("motion.card.camera.body"))->isAncestorOf(model),
				"the controls sit in the Scene Camera Model group of the Motion unit");
			require(control<QLabel>(window, Vpv::ObjectName("camera.status")) != nullptr, "the group has a status row");
			for (const char* key : kBoolKeys)
			{
				auto* box = control<QCheckBox>(window, Vpv::ObjectName(QStringLiteral("camera.") + QString::fromLatin1(key)));
				require(!box->isChecked(), (std::string("retired key unchecked when absent: ") + key).c_str());
				require(!box->isEnabled() && box->toolTip().contains(QStringLiteral("No longer used"), Qt::CaseInsensitive),
					(std::string("retired key disabled as no longer used: ") + key).c_str());
			}
			// Untouched save writes nothing for camera_model.
			save(window);
			if (QFile::exists(vpv))
			{
				ConfigFile untouched;
				std::string v;
				require(untouched.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "reload untouched vpv.cfg");
				require(!untouched.TryGetString("vpv.camera", "camera_model", v), "untouched camera_model writes nothing");
			}
			// Unticking camera_model writes explicit "off".
			model->setChecked(false);
			QCoreApplication::processEvents();
			save(window);
		}
		{
			ConfigFile config;
			std::string v;
			require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "reload vpv.cfg after untick");
			require(config.TryGetString("vpv.camera", "camera_model", v) && v == "off",
				"unticking camera_model writes explicit 'off'");
			const Vpv::Camera::CameraSettings parsed = Vpv::Camera::Parse(config);
			require(!parsed.model && parsed.problems.empty() && parsed.unknownKeys.empty(),
				"parser reads explicit camera_model = off cleanly");
			requireVpReads(path);
		}
		// 2. Stored retired legacy keys are preserved untouched in the file and displayed disabled; card keys match CameraSettings.
		{
			QFile vf(vpv);
			require(vf.open(QIODevice::WriteOnly | QIODevice::Truncate), "write retired camera keys fixture");
			vf.write("[vpv.camera]\n"
				"camera_model: off\n"
				"camera_model_overlay: residual\n"
				"camera_labels_gpu: on\n"
				"camera_meas_guided_candidate: on\n"
				"camera_meas_static_gate: on\n"
				"camera_use_dejudder: on\n"
				"camera_fit_static_camera: on\n");
		}
		{
			ConfigEditorWindow window(path, 0, true);
			(void)openVpv(window);
			auto* model = control<QCheckBox>(window, Vpv::ObjectName("camera.camera_model"));
			auto* overlay = control<QComboBox>(window, Vpv::ObjectName("camera.camera_model_overlay"));
			auto* dejudder = control<QCheckBox>(window, Vpv::ObjectName("camera.camera_use_dejudder"));
			require(!model->isChecked(), "explicit camera_model=off reads back unchecked");
			require(dejudder->isChecked() && !dejudder->isEnabled(), "stored retired switch reads back checked while disabled");
			require(overlay->currentIndex() == 2 && !overlay->isEnabled(), "stored retired overlay reads back while disabled");
			// Re-tick camera_model -> writes "on" while preserving stored retired keys untouched.
			model->setChecked(true);
			QCoreApplication::processEvents();
			require(!dejudder->isEnabled() && !overlay->isEnabled(), "retired switches stay disabled even when camera_model is on");
			save(window);
		}
		{
			ConfigFile config;
			std::string v;
			require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "reload vpv.cfg after re-tick");
			require(config.TryGetString("vpv.camera", "camera_model", v) && v == "on", "re-ticking camera_model writes 'on'");
			require(config.TryGetString("vpv.camera", "camera_model_overlay", v) && v == "residual", "stored retired overlay preserved");
			require(config.TryGetString("vpv.camera", "camera_use_dejudder", v) && v == "on", "stored retired use key preserved");
			require(config.TryGetString("vpv.camera", "camera_fit_static_camera", v) && v == "on", "stored retired fit key preserved");
			const Vpv::Camera::CameraSettings read = Vpv::Camera::Parse(config);
			require(read.model && read.overlay == Vpv::Camera::OverlayMode::Residual && read.labelsGpu &&
				read.meas.guidedCandidate && read.meas.staticGate && read.use.dejudder && read.fit.staticCamera &&
				read.problems.empty() && read.unknownKeys.empty(), "parser reads preserved keys cleanly");
			std::set<std::string> cardKeys = { "camera_model", "camera_model_overlay" };
			for (const char* key : kBoolKeys) cardKeys.insert(key);
			std::set<std::string> parserKeys;
			for (size_t i = 0; i < Vpv::Camera::kCameraKeyCount; ++i) parserKeys.insert(Vpv::Camera::kCameraKeys[i]);
			for (size_t i = 0; i < Vpv::Camera::kCameraFitKeyCount; ++i) parserKeys.insert(Vpv::Camera::kCameraFitKeys[i]);
			require(cardKeys == parserKeys, "the card's keys equal CameraSettings kCameraKeys + kCameraFitKeys");
			requireVpReads(path);
		}
		{
			ConfigEditorWindow window(path, 0, true);
			(void)openVpv(window);
			control<QComboBox>(window, Vpv::ObjectName("pathway"))->setCurrentIndex(1);
			QCoreApplication::processEvents();
			require(!control<QCheckBox>(window, Vpv::ObjectName("camera.camera_model"))->isEnabled() &&
				!control<QCheckBox>(window, Vpv::ObjectName("camera.camera_model"))->isChecked() &&
				!control<QCheckBox>(window, Vpv::ObjectName("camera.camera_use_grain"))->isEnabled() &&
				!control<QComboBox>(window, Vpv::ObjectName("camera.camera_model_overlay"))->isEnabled(),
				"the Original pathway greys the whole group and forces camera_model unchecked");
		}
	}
}

namespace
{
	// Coverage audit 2026-10-24 (docs/settings/coverage-audit.md): VP's own per-profile keys that
	// had a control only on the Rendering page are now VP-V toggles (the upstream control greys as
	// managed), each unit names where the rest of its settings are, the guide's retirement
	// candidates are listed and marked on their controls (never removed), and the LUT stage is no
	// longer shown as "not yet implemented" (the expert tab sets it).
	void testCoverageAuditAdditions()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir);
		const QString vpv = VpvPath(path);
		{
			ConfigEditorWindow window(path, 0, true);
			(void)openVpv(window);
			for (const char* name : { "input.source_range", "colour.dv_trims", "input.intent_content", "motion.interpolation_fallback",
				"motion.intent_motion", "repair.low_bitrate_handling", "scaling.source_resolution_text_guard",
				"scaling.source_resolution_mixed_guard", "scaling.adaptive_grain_map", "scaling.ssim_bitrate_aware",
				"scaling.ssim_residual_stabilise", "scaling.sharp_residual_stabilise", "scaling.adaptive_upscale",
				"colour.fbo_float32", "output.occlusion_mask" })   // CF-C AMBIENT: colour.ambient_adapt retired (no toggle)
			{
				auto* combo = control<QComboBox>(window, Vpv::ObjectName(QString::fromLatin1(name)));
				require(combo->currentIndex() == 0 && combo->currentText().startsWith(QStringLiteral("Default: ")),
					(std::string("a new toggle shows Not set with its default: ") + name).c_str());
			}
			// P-CONFIG H3: one control per VP-V key — duplicate config.vprenderer.adaptive_upscale is detached; vpv.scaling.adaptive_upscale is live.
			require(window.findChild<QWidget*>(QStringLiteral("config.vprenderer.adaptive_upscale")) == nullptr,
				"H3: no duplicate config.vprenderer.adaptive_upscale widget exists");
			require(control<QComboBox>(window, Vpv::ObjectName("scaling.adaptive_upscale"))->isEnabled(),
				"the single VP-V toggle for adaptive_upscale is enabled");
			for (const char* unit : { "input", "motion", "repair", "scaling", "colour", "output" })
				require(!control<QLabel>(window, Vpv::ObjectName(QString::fromLatin1(unit) + QStringLiteral(".more")))->text().isEmpty(),
					(std::string("each unit names where the rest of its settings are: ") + unit).c_str());
			require(!window.findChild<QCheckBox*>(Vpv::ObjectName("output.planned.calibration_lut_stage")),
				"the LUT stage is not listed as not yet implemented (the expert tab sets it)");
			// The candidates are listed per group in plain words (no key names, no docs paths), each with its page.
			QString list;
			for (const char* group : { "A", "B", "C", "D" })
				list += control<QLabel>(window, Vpv::ObjectName(QStringLiteral("retirement.group.") + QString::fromLatin1(group) + QStringLiteral(".list")))->text();
			// CC-GEM P2 + Unit 3 (Phase 2) + LOW-4: capture_display_fixes sits on Capture fixes (inactive) inside Developer,
			// and magewell_recover_faults sits on System > Capture & Signal Bridges; group A's list names that exact card.
			const QString groupAList = control<QLabel>(window, Vpv::ObjectName("retirement.group.A.list"))->text();
			require(groupAList.contains(QStringLiteral("VP-V &gt; System &gt; Capture &amp; Signal Bridges")),
				("LOW-4: retirement group A list must name 'VP-V > System > Capture & Signal Bridges' for magewell_recover_faults, got: " +
					S(groupAList)).c_str());
			require(list.contains(QStringLiteral("VP-V &gt; Developer &gt; Proposed retirement")) &&
				list.contains(QStringLiteral("VP-V &gt; Developer")) &&
				list.contains(QStringLiteral("Capture fixes (inactive)")) &&
				list.contains(QStringLiteral("VP-V &gt; System")) &&
				list.contains(QStringLiteral("Queue page")),
				"the Proposed retirement tab lists the candidates with their pages");
			require(!list.contains(QStringLiteral("no control found")), "every retirement candidate's control is found");
			require(control<QWidget>(window, QStringLiteral("config.vprenderer.pulldown_fixes"))->toolTip().contains(QStringLiteral("Proposed retirement")) &&
				control<QWidget>(window, QStringLiteral("config.general.magewell_recover_faults"))->toolTip().contains(QStringLiteral("Proposed retirement")),
				"retirement candidates are marked on their upstream controls");
			require(control<QComboBox>(window, Vpv::ObjectName("repair.detail_pulse_fast"))->accessibleName().contains(QStringLiteral("(proposed retirement)")),
				"a VP-V toggle that is a retirement candidate says so");
			auto* upscale = control<QComboBox>(window, Vpv::ObjectName("scaling.adaptive_upscale"));
			upscale->setCurrentIndex(upscale->findData(QStringLiteral("on")));
			QCoreApplication::processEvents();
			save(window);
		}
		ConfigFile config;
		std::string v;
		require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh) && config.TryGetString(DefaultProfile(path), "adaptive_upscale", v) && v == "on",
			"a new toggle writes its key to vpv.cfg");
		requireVpReads(path);
	}
}

namespace
{
	// Is the form row holding w shown (its row's field not hidden by setRowVisible)?
	bool RowShown(QWidget* w)
	{
		for (QWidget* f = w; f && f->parentWidget(); f = f->parentWidget())
			if (auto* form = qobject_cast<QFormLayout*>(f->parentWidget()->layout()))
			{
				int row = -1;
				QFormLayout::ItemRole role;
				form->getWidgetPosition(f, &row, &role);
				if (row >= 0) return form->isRowVisible(row);
			}
		return !w->isHidden();
	}

}

namespace
{
	// Organisation pass (2026-10-24, VpvOrganisation.h, docs/settings/organisation.md): VP's own
	// Rendering-page rows and sections live in labelled cards on the VP-V unit tabs (moved, never
	// copied), the renderer-profile retirement candidates on the Proposed retirement tab, the rest
	// of VP's in a collapsed "All raw settings (expert)" group under Bill's sections; the VP-V
	// profile picker follows the Rendering page's list; a VP-V write reloads the moved rows.
	void testOrganisation()
	{
		Vpv::RegisterConfigProviders();
		QTemporaryDir dir;
		const QString path = WriteFixture(dir,
			"[vprenderer]\nquality: high\ntexture_restore_cap: 1.5\n"
			"[vprenderer.Cinema]\ntexture_restore_cap: 2\n"
			"[queue]\ntarget_latency_ms: 250\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		auto* section = control<QWidget>(dlg, Vpv::ObjectName("section"));
		const QString missing = section->property("vpvMissing").toString();
		require(missing.isEmpty(), ("every organisation item was found: " + missing).toStdString().c_str());
		for (const Vpv::Card& card : Vpv::Organisation())
		{
			auto* body = control<QWidget>(dlg, Vpv::ObjectName(QString::fromLatin1(card.unit) + QStringLiteral(".card.") +
				QString::fromLatin1(card.id) + QStringLiteral(".body")));
			for (const Vpv::CardItem& item : card.items)
			{
				QWidget* w = nullptr;
				if (item.kind == Vpv::ItemKind::Row)
					w = dlg.findChild<QWidget*>(QStringLiteral("config.vprenderer.") + QString::fromLatin1(item.id));
				else if (item.kind == Vpv::ItemKind::Section)
					w = dlg.findChild<QWidget*>(QStringLiteral("rendererSection.") + QString::fromLatin1(item.id));
				else if (item.kind == Vpv::ItemKind::Toggle && !Vpv::TierTable().FindRetirement(item.id, "vprenderer"))
					w = dlg.findChild<QWidget*>(Vpv::ObjectName(QString::fromLatin1(card.unit) + QLatin1Char('.') + QString::fromLatin1(item.id)));
				else if (item.kind == Vpv::ItemKind::Text)
					w = dlg.findChild<QLineEdit*>(Vpv::ObjectName(QString::fromLatin1(card.unit) + QLatin1Char('.') + QString::fromLatin1(item.id)));
				else if (item.kind != Vpv::ItemKind::Hide && item.kind != Vpv::ItemKind::Note && item.kind != Vpv::ItemKind::Elsewhere)
					w = dlg.findChild<QWidget*>(Vpv::ObjectName(QString::fromLatin1(card.unit) + QLatin1Char('.') + QString::fromLatin1(item.id)));
				else
					continue;
				require(w && body->isAncestorOf(w), (std::string("in its card: ") + card.unit + "/" + card.id + " " + item.id).c_str());
			}
		}
		// Bill's sections stay on the Rendering page; the rest of VP's is in the raw group inside VP-V dialog.
		auto* raw = control<QWidget>(dlg, QStringLiteral("rendererSection.allRaw.content"));
		auto* tone = control<QWidget>(window, QStringLiteral("rendererSection.toneMapping"));
		require(!section->isAncestorOf(tone) && !raw->isAncestorOf(tone), "Bill's tone mapping stays in place on the Rendering page");
		// P-CONFIG H3: capture_path lives solely as vpv.input.capture_path in Input > Capture (no duplicate in All raw settings).
		require(dlg.findChild<QWidget*>(QStringLiteral("config.vprenderer.capture_path")) == nullptr,
			"H3: no duplicate config.vprenderer.capture_path widget exists in All raw settings");
		require(control<QWidget>(dlg, Vpv::ObjectName("input.card.capture.body"))->isAncestorOf(
			control<QWidget>(dlg, Vpv::ObjectName("input.capture_path"))),
			"H3: single capture_path control lives on Input > Capture");
		require(!control<QToolButton>(dlg, QStringLiteral("rendererSection.allRaw"))->isChecked(), "All raw settings starts collapsed");
		// Retirement candidates (renderer profile): only on the Proposed retirement tab, except the
		// ones a tier or toggle manages (hidden there) and the diagnostics pair kept with the estimator.
		auto* retirement = control<QWidget>(dlg, Vpv::ObjectName("retirement"));
		const std::set<std::string> exceptions = { "motion_ahead_frames", "dither_vectors", "detail_pulse_fast",
			"dejudder_verify", "dejudder_verify_share" };
		for (const Vpv::Retirement& r : Vpv::TierTable().retirements)
		{
			if (std::string(r.section) != "vprenderer" || exceptions.count(r.key)) continue;
			auto* w = dlg.findChild<QWidget*>(QStringLiteral("config.vprenderer.") + QString::fromLatin1(r.key));
			require(w && retirement->isAncestorOf(w), (std::string("a retirement candidate on the retirement tab: ") + r.key).c_str());
		}
		// One live control per key (P-CONFIG H3): low_bitrate_handling lives solely as vpv.repair.low_bitrate_handling (no staged duplicate).
		// Blueprint 5: feature-locked while deband_vp is off; unlocks below once deband_vp is switched on.
		require(dlg.findChild<QWidget*>(QStringLiteral("config.vprenderer.low_bitrate_handling")) == nullptr,
			"H3: no duplicate config.vprenderer.low_bitrate_handling widget exists");
		auto* lowBitrateCtrl = control<QWidget>(dlg, Vpv::ObjectName("repair.low_bitrate_handling"));
		require(!lowBitrateCtrl->isEnabled() &&
			lowBitrateCtrl->toolTip().contains(QStringLiteral("Used only when VP's debander is on.")),
			"H3 + Blueprint 5: single low_bitrate_handling control is feature-locked while deband_vp is off");
		// The picker follows the Rendering list, and the moved rows edit the picked profile.
		auto* list = control<QListWidget>(dlg, QStringLiteral("config.vprenderer.profiles"));
		auto* picker = control<QComboBox>(dlg, Vpv::ObjectName("profile"));
		require(picker->count() == list->count(), "the picker lists the Rendering profiles");
		picker->setCurrentIndex(1);
		QCoreApplication::processEvents();
		require(list->currentRow() == 1, "the Rendering list follows the VP-V picker");
		require(control<QLineEdit>(dlg, QStringLiteral("config.vprenderer.texture_restore_cap"))->text() == QStringLiteral("2"),
			"a moved row shows the picked profile's value");
		list->setCurrentRow(0);
		QCoreApplication::processEvents();
		require(picker->currentIndex() == 0, "the VP-V picker follows the Rendering list");
		// Blueprint 5: no repair.tier slider; editing deband_vp directly on Repair > Main > Deband updates the GPU budget bar live.
		require(dlg.findChild<QSlider*>(Vpv::ObjectName("repair.tier")) == nullptr, "Blueprint 5: repair.tier slider is gone");
		auto* budgetBar = control<QProgressBar>(dlg, Vpv::ObjectName("overview.budget.bar"));
		const double msBefore = budgetBar->property("measuredMs").toDouble();
		auto* debandCtrl = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.deband_vp"));
		require(control<QWidget>(dlg, Vpv::ObjectName("repair.card.deband.body"))->isAncestorOf(debandCtrl),
			"deband_vp lives directly on Repair > Main > Deband");
		debandCtrl->setCurrentIndex(debandCtrl->findData(QStringLiteral("on")));
		QCoreApplication::processEvents();
		require(debandCtrl->currentData().toString() == QStringLiteral("on"),
			"the promoted deband_vp control reflects its direct edit");
		require(lowBitrateCtrl->isEnabled(),
			"H3: single low_bitrate_handling control unlocks and is enabled on VP-V once deband_vp is on");
		require(std::abs(budgetBar->property("measuredMs").toDouble() - (msBefore + 0.80)) < 1e-6,
			"editing deband_vp updates the Overview GPU budget bar live by +0.80 ms");
		// Stage C isolation: Bill's untouched pages receive zero injected VP-V input-policy notes.
		for (const char* note : { "note.input_policy.general", "note.input_policy.vprenderer.input_processing", "note.input_policy.directshow" })
			require(window.findChild<QLabel*>(Vpv::ObjectName(QString::fromLatin1(note))) == nullptr,
				(std::string("Stage C isolation: VP-V must not inject note onto Bill's pages: ") + note).c_str());
		control<QComboBox>(dlg, Vpv::ObjectName("pathway"))->setCurrentIndex(1);
		QCoreApplication::processEvents();
		require(!debandCtrl->isEnabled() && !lowBitrateCtrl->isEnabled(),
			"deband_vp and low_bitrate_handling are disabled in the Original pathway (single controls on VP-V dialog)");
		// Bill's own controls of these keys are never on the VP-V page. v1.4.02: Bill retired `quality` (no
		// control) and moved debanding, dithering and dither depth to his Scaling page. Two of his keys also
		// have a VP-V control of their own on the VP-V page under another object name (P8 step 2: `.vpv`, e.g.
		// config.vprenderer.scaling.dithering.vpv, chroma_upscaler.vpv); this checks Bill's, by his name.
		for (const char* key : { "scaling.deband_strength", "scaling.dithering", "scaling.display_bit_depth", "tone_mapping", "gamut_mapping",
			"peak_detection", "contrast_recovery", "sdr_target_nits", "sdr_black_nits" })
		{
			auto* w = window.findChild<QWidget*>(QStringLiteral("config.vprenderer.") + QString::fromLatin1(key));
			require(w && w->window() == &window && !section->isAncestorOf(w),
				(std::string("Bill's key stays on the Rendering page: ") + key).c_str());
		}
		{
			// Bill retired saturation from his Rendering page; VP-V hosts config.vprenderer.saturation on Colour > Saturation.
			auto* sat = dlg.findChild<QWidget*>(QStringLiteral("config.vprenderer.saturation"));
			auto* satCard = dlg.findChild<QWidget*>(Vpv::ObjectName(QStringLiteral("colour.card.saturation.body")));
			require(sat && satCard && satCard->isAncestorOf(sat) && section->isAncestorOf(sat),
				"VP-V hosts config.vprenderer.saturation on the Colour > Saturation card");
		}
		saveVpv(dlg);
		requireVpReads(path);
	}
}

namespace
{
	// P8-3 (2026-11-11): the placement table is ONE table (Organisation()). A key sits on one card only and a
	// Section id on one card only; the Motion unit's de-judder slider rows, estimation rows and intent rows
	// are on Motion cards. tools/check_config_placement.py holds the module README tables to the same table.
	void testPlacementTable()
	{
		std::map<std::string, std::string> keyCard, sectionCard;
		for (const Vpv::Card& card : Vpv::Organisation())
		{
			const std::string where = std::string(card.unit) + "/" + card.id;
			for (const Vpv::CardItem& item : card.items)
			{
				if (item.kind == Vpv::ItemKind::Section)
				{
					const auto inserted = sectionCard.emplace(item.id, where);
					require(inserted.second, ("a section is on one card only: " + std::string(item.id)).c_str());
				}
				else if (item.kind != Vpv::ItemKind::Hide && item.kind != Vpv::ItemKind::Note && item.kind != Vpv::ItemKind::Elsewhere)
				{
					const auto inserted = keyCard.emplace(item.id, where);
					require(inserted.second, ("a key is on one card only: " + std::string(item.id) + " (" + inserted.first->second + " and " + where + ")").c_str());
				}
			}
		}
		const char* const kMotionKeys[] = { "intent_motion", "intent_motion_policy", "intent_motion_min", "intent_motion_min_shot_s",
			"intent_ease_s", "dejudder_strength", "dejudder_strength_even", "dejudder_even_rates", "dejudder_object_strength",
			"dejudder_motion_rolloff", "dejudder_roll_floor", "dejudder_roll_lo", "dejudder_roll_hi", "optical_flow",
			"motion_ahead_frames", "dejudder_est_split", "dejudder_est_qpel", "dejudder_estimate_ahead", "vector_demand" };
		for (const char* key : kMotionKeys)
		{
			const auto found = keyCard.find(key);
			require(found != keyCard.end() && found->second.compare(0, 7, "motion/") == 0,
				(std::string("a motion key is on a Motion card: ") + key).c_str());
		}
		{
			const auto found = sectionCard.find("dejudder");
			require(found != sectionCard.end() && found->second.compare(0, 7, "motion/") == 0,
				"a motion section is on a Motion card: dejudder");
		}
		{
			// Unit 3 (Phase 2): measured estimator internals live under Developer.
			const auto found = sectionCard.find("dejudderEstimation");
			require(found != sectionCard.end() && found->second.compare(0, 10, "developer/") == 0,
				"the dejudderEstimation internals section is on a Developer card");
		}
		// P8-4 (2026-11-11): the source-resolution picture-slider keys sit on Scaling cards; the Fixes under test
		// keys that have no card yet (tools/check_config_placement.py FIXES_CONTAINER_STAYS) are on none.
		const char* const kSourceResolutionKeys[] = { "source_resolution", "source_resolution_auto_min_confidence",
			"source_resolution_evidence_seconds", "source_resolution_evidence_shots", "source_resolution_engage_max_wait_s",
			"source_resolution_crossfade_s", "source_resolution_release_fade_s", "source_resolution_text_guard",
			"source_resolution_mixed_guard" };
		for (const char* key : kSourceResolutionKeys)
		{
			const auto found = keyCard.find(key);
			require(found != keyCard.end() && found->second.compare(0, 8, "scaling/") == 0,
				(std::string("a source-resolution key is on a Scaling card: ") + key).c_str());
		}
		// Unit 2 (Phase 1): all 5 previously stranded Fixes-under-test keys are now placed on their proper cards
		// (FIXES_CONTAINER_STAYS is empty).
		for (const char* key : { "optical_flow_fb_check", "optical_flow_global", "optical_flow_global_fallback", "source_class" })
		{
			const auto found = keyCard.find(key);
			require(found != keyCard.end() && found->second.compare(0, 7, "motion/") == 0,
				(std::string("previously stranded motion key is now on a Motion card: ") + key).c_str());
		}
		{
			const auto found = keyCard.find("ssim_bitrate_floor");
			require(found != keyCard.end() && found->second.compare(0, 8, "scaling/") == 0,
				"previously stranded ssim_bitrate_floor is now on a Scaling card");
		}
		// P8-5 + Unit 3 (Phase 2): the adaptive scaler measured-threshold sections moved from Scaling > Advanced
		// to Developer (developer/scaling_internals).
		const char* const kAdaptiveSections[] = { "adaptiveDownscale", "adaptiveUpscale" };
		for (const char* section : kAdaptiveSections)
		{
			const auto found = sectionCard.find(section);
			require(found != sectionCard.end() && found->second.compare(0, 10, "developer/") == 0,
				(std::string("an adaptive scaler internals section is on a Developer card: ") + section).c_str());
		}
		const char* const kOutputKeys[] = { "temporal_dither", "dither_grain_tolerance_scale" };
		for (const char* key : kOutputKeys)
		{
			const auto found = keyCard.find(key);
			require(found != keyCard.end() && found->second.compare(0, 7, "output/") == 0,
				(std::string("a dither key is on an Output card: ") + key).c_str());
		}
		const auto grainGuard = keyCard.find("deband_vp_grain_guard");
		require(grainGuard != keyCard.end() && grainGuard->second.compare(0, 7, "repair/") == 0, "the deband grain guard is on a Repair card");
	}
}

namespace
{
	// Organisation pass 2 (2026-10-24): masters and the settings they set; one control per unit; the
	// VP-V page fits the default window; the Dynamic Drive Advanced LED card under its two masters.
	void testMastersAndFit()
	{
		const bool emptyBefore = QFontDatabase::families().isEmpty();
		{
			VpvTest::ScopedVpvOffscreenFont scopedFont;
#if defined(_WIN32)
			require(!QFontDatabase::families().isEmpty(),
				"ScopedVpvOffscreenFont must load a Windows system font so viewport-fit checks never skip-pass");
#endif
			QTemporaryDir dir;
		const QString path = WriteFixture(dir,
			"[vprenderer]\nquality: high\n"
			"[vprenderer.Cinema]\nquality: high\n"
			"[queue]\ntarget_latency_ms: 250\n"
			"[led_drive.Default]\nenabled: true\ncommand_source: compensate\n"
			"[projector.Default]\nprotocol: barco_ascii\nport: COM1\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		// Blueprint 5: deband_vp is directly editable on Repair > Main > Deband (no tier_keys lock),
		// and its own Feature lock still governs its derived switches (deband_vp_grain_guard).
		auto* debandVp = control<QComboBox>(window, QStringLiteral("config.vprenderer.deband_vp"));
		auto* grainGuard = control<QComboBox>(window, Vpv::ObjectName("repair.deband_vp_grain_guard"));
		require(window.findChild<QWidget*>(Vpv::ObjectName("repair.card.tier_keys.custom")) == nullptr,
			"Blueprint 5: repair tier_keys card must not exist");
		require(debandVp->isEnabled(), "deband_vp is directly editable without Custom");
		require(!grainGuard->isEnabled(), "deband_vp_grain_guard is locked while deband_vp is off");
		debandVp->setCurrentIndex(debandVp->findData(QStringLiteral("on")));
		QCoreApplication::processEvents();
		require(grainGuard->isEnabled(), "turning deband_vp on unlocks deband_vp_grain_guard");
		debandVp->setCurrentIndex(debandVp->findData(QStringLiteral("off")));
		QCoreApplication::processEvents();
		require(!grainGuard->isEnabled(), "turning deband_vp off locks deband_vp_grain_guard again");
		// A feature's tuning is greyed while the feature is off.
		auto* knee = control<QWidget>(window, QStringLiteral("config.vprenderer.sdr_knee_start"));
		require(!knee->isEnabled(), "the SDR knee values are greyed while SDR tone shape is off");
		auto* shape = control<QComboBox>(window, Vpv::ObjectName("colour.sdr_tone_shape"));
		shape->setCurrentIndex(shape->findData(QStringLiteral("knee")));
		QCoreApplication::processEvents();
		require(knee->isEnabled(), "turning SDR tone shape on frees its values");
		// The motion slider's fields are set by it (greyed) until Custom; changing motion estimation never disables taste.
		auto* strength = control<QWidget>(window, QStringLiteral("config.vprenderer.dejudder_strength"));
		require(!strength->isEnabled() || control<QCheckBox>(window, Vpv::ObjectName("motion.card.taste_keys.custom"))->isChecked(),
			"the de-judder fields are set by the de-judder amount");
		require(window.findChild<QSlider*>(Vpv::ObjectName("motion.tier")) == nullptr, "Blueprint 5: no motion.tier slider");
		auto* optFlow = control<QComboBox>(window, QStringLiteral("config.vprenderer.optical_flow"));
		optFlow->setCurrentIndex(optFlow->findData(QStringLiteral("off")));
		QCoreApplication::processEvents();
		require(control<QWidget>(window, QStringLiteral("config.vprenderer.motion_preset_box"))->isEnabled(),
			"switching optical_flow off leaves the de-judder amount usable");
		optFlow->setCurrentIndex(optFlow->findData(QStringLiteral("on")));
		QCoreApplication::processEvents();
		require(control<QSlider>(window, QStringLiteral("config.vprenderer.picture_preset"))->minimum() == 1,
			"the picture slider never offers its own Off (Source resolution owns re-base on/off)");
		auto* srcRes = control<QComboBox>(window, QStringLiteral("config.vprenderer.source_resolution"));
		srcRes->setCurrentIndex(srcRes->findData(QStringLiteral("native")));
		QCoreApplication::processEvents();
		require(!control<QWidget>(window, QStringLiteral("config.vprenderer.picture_preset_box"))->isEnabled(),
			"setting source_resolution=native locks picture_preset_box via scaling.rebase Feature lock");
		srcRes->setCurrentIndex(srcRes->findData(QStringLiteral("auto")));
		QCoreApplication::processEvents();
		require(control<QWidget>(window, QStringLiteral("config.vprenderer.picture_preset_box"))->isEnabled(),
			"setting source_resolution=auto unlocks picture_preset_box");
		// The slider-set fields and the independent shaping are separate cards.
		require(control<QWidget>(window, Vpv::ObjectName("motion.card.taste_keys.body"))->isAncestorOf(strength) &&
			control<QWidget>(window, Vpv::ObjectName("motion.card.shaping.body"))->isAncestorOf(
				control<QWidget>(window, QStringLiteral("config.vprenderer.dejudder_fade_match"))),
			"the de-judder amount's fields and the shaping are separate cards");
		// One live control per key: no shown upstream row for a key a VP-V toggle owns.
		for (const std::string& key : Vpv::ManagedKeys(Vpv::TierTable()))
		{
			const QRegularExpression name(QStringLiteral("^config\\.vprenderer\\.%1(\\.[^.]+)?$").arg(QString::fromStdString(key)));
			auto* home = window.findChild<QWidget*>(Vpv::ObjectName("section"));
			for (QWidget* w : window.findChildren<QWidget*>(name))
			{
				bool keyHome = false;
				for (QWidget* p = w; p; p = p->parentWidget()) keyHome = keyHome || p->property("vpvKeyHome").toBool();
				if (keyHome) continue;
				require(!RowShown(w) || !w->isEnabled(),
					("a second live control: " + w->objectName().toStdString()).c_str());
				(void)home;
			}
		}
		// Dynamic Drive: the Advanced LED card's masters grey their groups.
		auto* values = control<QCheckBox>(window, Vpv::ObjectName("drive.advanced_values"));
		auto* highlights = control<QWidget>(window, QStringLiteral("config.led_drive.default.highlight_percentile"));
		require(!values->isChecked() && !highlights->isEnabled(), "the LED groups are set by the LED profile");
		values->setChecked(true);
		QCoreApplication::processEvents();
		require(highlights->isEnabled() && !control<QWidget>(window, QStringLiteral("config.led_drive.default.tick_ms"))->isEnabled(),
			"Custom frees the groups the chosen source uses (Script-only stays greyed in Compensate)");
		// The Dynamic Drive page: masters on Main, what they set on Advanced (the speeds set by their preset).
		auto* driveMain = control<QWidget>(window, Vpv::ObjectName("drivepage.main"));
		auto* driveAdvanced = control<QWidget>(window, Vpv::ObjectName("drivepage.advanced"));
		require(driveMain->isAncestorOf(control<QWidget>(window, QStringLiteral("config.led_drive.default.command_source"))) &&
			driveMain->isAncestorOf(control<QWidget>(window, QStringLiteral("config.led_drive.default.rate_preset"))),
			"the Dynamic Drive masters are on Main");
		auto* rateUp = control<QWidget>(window, QStringLiteral("config.led_drive.default.rate_gain_up"));
		require(driveAdvanced->isAncestorOf(rateUp) && !rateUp->isEnabled(), "the LED speeds values are set by their preset (Advanced)");
		control<QCheckBox>(window, Vpv::ObjectName("drive.card.speed_values.custom"))->setChecked(true);
		QCoreApplication::processEvents();
		require(rateUp->isEnabled(), "Custom frees the LED speeds values");
		require(driveAdvanced->isAncestorOf(control<QWidget>(window, Vpv::ObjectName("drive.group.highlights"))),
			"each advanced LED group is a card of its own on Advanced");
		auto* fixes = control<QCheckBox>(window, Vpv::ObjectName("drive.led_fixes"));
		require(!fixes->isChecked() && !control<QWidget>(window, QStringLiteral("config.led_drive.default.cntr_pair_predict"))->isEnabled(),
			"the LED fixes are set by their master");
		// The VP-V page fits the default window: no sideways scroll on any unit sub-page. Measured only with
		// real fonts (run_config_tests.ps1 reruns this test with QT_QPA_FONTDIR); off screen without
		// fonts the text measures as placeholder boxes.
		if (QFontDatabase::families().isEmpty())
		{
			saveVpv(dlg);
			requireVpReads(path);
			return;
		}
		// The VP-V page fits the default window: no sideways scroll on any unit sub-page.
		struct WindowHideGuard { QWidget& w; ~WindowHideGuard() { w.hide(); } } hideGuard{ dlg };
		dlg.resize(1040, 700);
		dlg.show();
		auto* pages = dlg.findChild<QStackedWidget*>(QStringLiteral("vpv.settingsPages"));
		auto* section = control<QWidget>(dlg, Vpv::ObjectName("section"));
		for (int i = 0; pages && i < pages->count(); ++i)
			if (pages->widget(i)->isAncestorOf(section)) pages->setCurrentIndex(i);
		QScrollArea* scroll = nullptr;
		for (QWidget* p = section; p && !scroll; p = p->parentWidget()) scroll = qobject_cast<QScrollArea*>(p);
		auto* units = control<QTabWidget>(dlg, Vpv::ObjectName("units"));
		for (int u = 0; u < units->count(); ++u)
		{
			units->setCurrentIndex(u);
			QTabWidget* sub = units->widget(u)->findChild<QTabWidget*>();
			for (int s2 = 0; s2 < (sub ? sub->count() : 1); ++s2)
			{
				if (sub) sub->setCurrentIndex(s2);
				for (QToolButton* t : units->widget(u)->findChildren<QToolButton*>())
					if (t->isCheckable() && t->objectName().endsWith(QStringLiteral(".toggle"))) t->setChecked(true);
				QCoreApplication::processEvents();
				QString widest;
				if (scroll && scroll->horizontalScrollBar()->maximum() > 0)
				{
					const int limit = scroll->viewport()->width();
					for (QWidget* w : section->findChildren<QWidget*>())
					{
						if (w->minimumSizeHint().width() <= limit - 40) continue;
						bool childWide = false;
						for (QWidget* c : w->findChildren<QWidget*>(QString(), Qt::FindDirectChildrenOnly))
							childWide = childWide || c->minimumSizeHint().width() > limit - 40;
						if (!childWide) widest += QStringLiteral(" %1[%2]=%3 under %4").arg(w->objectName(), QString::fromLatin1(w->metaObject()->className())).arg(w->minimumSizeHint().width()).arg(w->parentWidget() ? w->parentWidget()->objectName() + QLatin1Char('/') + (w->parentWidget()->parentWidget() ? w->parentWidget()->parentWidget()->objectName() : QString()) : QString());
					}
				}
				require(scroll && scroll->horizontalScrollBar()->maximum() == 0,
					(QStringLiteral("the VP-V page scrolls sideways on %1 / %2 (%3 px)").arg(units->tabText(u),
						sub ? sub->tabText(s2) : QString()).arg(scroll ? scroll->horizontalScrollBar()->maximum() : -1) + widest).toStdString().c_str());
			}
		}
		// The Dynamic Drive page, in the same scheme (Main | Advanced), fits too.
		auto* drivePages = control<QTabWidget>(dlg, Vpv::ObjectName("drivepage.pages"));
		for (int i = 0; pages && i < pages->count(); ++i)
			if (pages->widget(i)->isAncestorOf(drivePages)) pages->setCurrentIndex(i);
		QScrollArea* driveScroll = nullptr;
		for (QWidget* p = drivePages; p && !driveScroll; p = p->parentWidget()) driveScroll = qobject_cast<QScrollArea*>(p);
		for (int t = 0; t < drivePages->count(); ++t)
		{
			drivePages->setCurrentIndex(t);
			QCoreApplication::processEvents();
			require(driveScroll && driveScroll->horizontalScrollBar()->maximum() == 0,
				(QStringLiteral("the Dynamic Drive page scrolls sideways on %1 (%2 px)").arg(drivePages->tabText(t))
					.arg(driveScroll ? driveScroll->horizontalScrollBar()->maximum() : -1)).toStdString().c_str());
		}
		dlg.hide();
		saveVpv(dlg);
		requireVpReads(path);
		}
		require(!emptyBefore || QFontDatabase::families().isEmpty(),
			"ScopedVpvOffscreenFont must restore empty QFontDatabase for subsequent Pass-1 Bill tests");
	}
}

namespace
{
	// The shown control of a key in a row: the row's field, when it is shown and enabled.
	QSet<QWidget*> LiveRows(QWidget& window, const QString& key)
	{
		QSet<QWidget*> rows;
		const QRegularExpression name(QStringLiteral("^config\\.vprenderer\\.%1(\\.[^.]+)?$").arg(QRegularExpression::escape(key)));
		for (QWidget* w : window.findChildren<QWidget*>(name))
		{
			if (!w->isEnabled() || w->isHidden()) continue;
			for (QWidget* f = w; f && f->parentWidget(); f = f->parentWidget())
				if (auto* form = qobject_cast<QFormLayout*>(f->parentWidget()->layout()))
				{
					int row = -1;
					QFormLayout::ItemRole role;
					form->getWidgetPosition(f, &row, &role);
					if (row < 0) continue;
					if (form->isRowVisible(row)) rows.insert(f);
					break;
				}
		}
		return rows;
	}

	// Logic audit 2026-10-24 (HIGH 1-2, MEDIUM 3-6, LOW): tiers never written unasked, the taste kept,
	// Custom recomputed, one live control per key in both pathways, defaults equal the renderer's,
	// the LED profile named, Dynamic Drive off in the Original pathway, fixes restored explicitly.
	void testLogicAuditFixes()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir,
			"[vprenderer]\nquality: high\n"
			"[vprenderer.Cinema]\nquality: high\n"
			"[queue]\ntarget_latency_ms: 250\n"
			"[led_drive.Default]\nenabled: true\ncommand_source: compensate\n"
			"[projector.Default]\nprotocol: barco_ascii\nport: COM1\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		const Vpv::Table& table = Vpv::TierTable();
		// MEDIUM 5 (on the fresh config, before any edit): the layout's defaults equal the renderer's (Config's mirrored default table).
		for (const Vpv::KeyValue& kv : table.defaults)
			if (auto* w = dlg.findChild<QWidget*>(QStringLiteral("config.vprenderer.") + QString::fromLatin1(kv.key)))
			{
				const QString effective = w->property("effectiveValue").toString().trimmed();
				if (effective.isEmpty()) continue;
				require(Vpv::SameValue(effective.toStdString(), kv.value),
					(std::string("default of ") + kv.key + ": layout " + kv.value + ", renderer " + effective.toStdString()).c_str());
			}
		// Blueprint 5: zero unit tier sliders or tier_keys cards; temporal_dither stays directly editable at shipped default (auto).
		for (const Vpv::Unit& u : table.units)
		{
			const QString id = QString::fromLatin1(u.id);
			require(window.findChild<QSlider*>(Vpv::ObjectName(id + QStringLiteral(".tier"))) == nullptr,
				(std::string("Blueprint 5: no unit tier slider: ") + u.id).c_str());
			require(window.findChild<QWidget*>(Vpv::ObjectName(id + QStringLiteral(".card.tier_keys"))) == nullptr,
				(std::string("Blueprint 5: no unit tier_keys card: ") + u.id).c_str());
		}
		auto* dither = control<QComboBox>(window, QStringLiteral("config.vprenderer.temporal_dither"));
		auto effective = [](QComboBox* combo) { const QString v = combo->currentData().toString(); return v.isEmpty() ? combo->property("effectiveValue").toString() : v; };
		require(dither->isEnabled() && Vpv::SameValue(effective(dither).toStdString(), "auto"),
			"temporal_dither is directly editable and starts at VP-V default auto (sigma-delta)");
		// HIGH 2: estimation edits never overwrite the taste; toggling optical_flow keeps the even-cadence strength.
		auto* even = control<QLineEdit>(window, QStringLiteral("config.vprenderer.dejudder_strength_even"));
		control<QCheckBox>(window, Vpv::ObjectName("motion.card.taste_keys.custom"))->setChecked(true);
		even->setText(QStringLiteral("0.5"));
		QMetaObject::invokeMethod(even, "editingFinished", Qt::DirectConnection);
		auto* optFlow = control<QComboBox>(window, QStringLiteral("config.vprenderer.optical_flow"));
		optFlow->setCurrentIndex(optFlow->findData(QStringLiteral("off")));
		optFlow->setCurrentIndex(optFlow->findData(QStringLiteral("on")));
		QCoreApplication::processEvents();
		require(even->text() == QStringLiteral("0.5"), "toggling optical_flow off and back keeps the even-cadence strength (the taste)");
		// MEDIUM 3: Custom recomputes both ways on a profile switch (LockKind::Defaults proven-fixes card).
		auto* list = control<QListWidget>(dlg, QStringLiteral("config.vprenderer.profiles"));
		auto* fixesSwitchCheck = control<QCheckBox>(dlg, Vpv::ObjectName("retirement.card.fixes.custom"));
		fixesSwitchCheck->setChecked(true);
		list->setCurrentRow(1);
		QCoreApplication::processEvents();
		list->setCurrentRow(0);
		QCoreApplication::processEvents();
		require(!fixesSwitchCheck->isChecked(), "a profile switch unticks Custom when the values sit on the master defaults");
		// One visible, enabled control per key, in both pathways.
		auto oneEach = [&](const char* pathway)
		{
			std::set<std::string> keys;
			for (QWidget* w : dlg.findChildren<QWidget*>(QRegularExpression(QStringLiteral("^config\\.vprenderer\\.[a-z0-9_]+$"))))
				keys.insert(w->objectName().mid(18).toStdString());
			for (const std::string& key : keys)
			{
				int live = LiveRows(dlg, QString::fromStdString(key)).size();
				for (QWidget* w : dlg.findChildren<QWidget*>(QRegularExpression(QStringLiteral("^vpv\\.[a-z]+\\.%1$").arg(QString::fromStdString(key)))))
					live += (w->isEnabled() && !w->isHidden()) ? 1 : 0;
				require(live <= 1, (std::string(pathway) + ": more than one live control for " + key).c_str());
			}
		};
		oneEach("VP-V pathway");
		// LOW: the proven fixes come back explicitly on.
		auto* fixesCustom = control<QCheckBox>(window, Vpv::ObjectName("retirement.card.fixes.custom"));
		fixesCustom->setChecked(true);
		{ auto* pulldown = control<QComboBox>(window, QStringLiteral("config.vprenderer.pulldown_fixes")); pulldown->setCurrentIndex(pulldown->findData(QStringLiteral("off"))); }
		fixesCustom->setChecked(false);
		QCoreApplication::processEvents();
		require(control<QComboBox>(window, QStringLiteral("config.vprenderer.pulldown_fixes"))->currentData().toString() == QStringLiteral("on"),
			"unticking Proven fixes writes every fix on again");
		// LED profile: the greyed groups say where their values come from.
		bool named = false;
		for (QLabel* label : control<QWidget>(window, Vpv::ObjectName("drive.group.highlights"))->findChildren<QLabel*>())
			named = named || label->text().contains(QStringLiteral("your script's built-in values"));
		require(named, "the greyed LED values say they are the script's built-in values (no profile file)");
		if (auto* file = window.findChild<QLineEdit*>(QStringLiteral("config.led_drive.default.profile_file")))
		{
			file->setText(QStringLiteral("C:/profiles/cinema.json"));
			QCoreApplication::processEvents();
			QCoreApplication::processEvents();
			bool fromFile = false;
			for (QLabel* label : control<QWidget>(window, Vpv::ObjectName("drive.group.highlights"))->findChildren<QLabel*>())
				fromFile = fromFile || label->text().contains(QStringLiteral("cinema.json"));
			require(fromFile, "the greyed LED values name the LED profile file");
		}
		// MEDIUM 6: the Original pathway turns every VP addition off, Dynamic Drive included.
		control<QComboBox>(window, Vpv::ObjectName("pathway"))->setCurrentIndex(1);
		QCoreApplication::processEvents();
		require(!control<QWidget>(window, Vpv::ObjectName("drivepage.pages"))->isEnabled(), "the Original pathway disables Dynamic Drive");
		oneEach("Original pathway");
	}
}

namespace
{
	// ---- Config usability package (2026-10-25) ----

	// "Set by" wording and order (pure: VpvSetBy.h).
	void testSetByWording()
	{
		Vpv::SetByQuery q;
		q.key = "deband_vp";
		q.builtInDefault = "off";
		Vpv::SetByResult r = Vpv::SetBy(q);
		require(r.source == Vpv::ValueSource::BuiltInDefault && r.text == "Set by VP's built-in default: Off", ("built-in default: " + r.text).c_str());
		q.master = "the de-judder amount";
		r = Vpv::SetBy(q);
		require(r.source == Vpv::ValueSource::Master && r.text == "Set by the de-judder amount: Off", ("master: " + r.text).c_str());
		q.master.clear();
		q.ownValue = "on";
		r = Vpv::SetBy(q);
		require(r.source == Vpv::ValueSource::ThisProfile && r.text == "Set by you: On", ("you: " + r.text).c_str());
		q.defaultProfileOnScreen = false;
		q.profileName = "Film24";
		r = Vpv::SetBy(q);
		require(r.source == Vpv::ValueSource::ThisProfile && r.text == "Set by you, in profile \"Film24\": On", ("you in a profile: " + r.text).c_str());
		q.profileRule = "$source_rate < 25";
		r = Vpv::SetBy(q);
		require(r.source == Vpv::ValueSource::RuleProfile && r.text.find("used when its rule matches") != std::string::npos, ("rule profile: " + r.text).c_str());
		q.ownValue.clear();
		q.inheritedValue = "on";
		r = Vpv::SetBy(q);
		require(r.source == Vpv::ValueSource::DefaultProfile && r.text == "Set by the default profile: On", ("default profile: " + r.text).c_str());
		q.notUsedBecause = "VP's debander is off";
		r = Vpv::SetBy(q);
		require(r.text == "Set by the default profile: On. Not used now: VP's debander is off", ("not used: " + r.text).c_str());
		q.originalPathway = true;
		r = Vpv::SetBy(q);
		require(r.source == Vpv::ValueSource::OriginalPathway && r.text.find("Original pathway") != std::string::npos &&
			r.text.find(": Off") != std::string::npos, ("Original pathway: " + r.text).c_str());
		q.key = "quality";   // Bill's key: the baseline does not override it
		r = Vpv::SetBy(q);
		require(r.source != Vpv::ValueSource::OriginalPathway, "a key the Original pathway does not set is unaffected by it");
		std::string value;
		for (char group : { 'A', 'B', 'C', 'D' })
			require(!Vpv::OriginalPathwayValue(Vpv::DecisionKey(group), value), "a retirement decision has no render effect, so no Original-pathway entry");
	}

	// GEM-173: source_geometry_detect has a row in the Original pathway table, so the "Set by" line names it whatever
	// the profile holds; with the pathway off the same inputs fall through to the profile / default.
	void testSourceGeometryDetectRowShowsSetByOriginal()
	{
		Vpv::SetByQuery q;
		q.key = "source_geometry_detect";
		q.builtInDefault = "all";
		q.ownValue = "hdv_1440x1080";
		q.originalPathway = true;
		std::string original;
		require(Vpv::OriginalPathwayValue("source_geometry_detect", original) && original == "all", "the table carries the key with the value all");
		Vpv::SetByResult r = Vpv::SetBy(q);
		require(r.source == Vpv::ValueSource::OriginalPathway, ("Original pathway source: " + r.text).c_str());
		require(r.text == "Set by the Original pathway (VP's additions are off): All", ("Original pathway text: " + r.text).c_str());
		q.originalPathway = false;
		r = Vpv::SetBy(q);
		require(r.source == Vpv::ValueSource::ThisProfile && r.text == "Set by you: Hdv_1440x1080", ("pathway off, own value: " + r.text).c_str());
		q.ownValue.clear();
		r = Vpv::SetBy(q);
		require(r.source == Vpv::ValueSource::BuiltInDefault && r.text == "Set by VP's built-in default: All", ("pathway off, nothing set: " + r.text).c_str());
	}

	// Every setting on a VP-V unit tab says where its value comes from, and every setting a lock greys says why.
	void testSetByOnThePage()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir,
			"[vprenderer]\nquality: high\ntexture_restore_cap: 1.5\nadaptive_upscale: on\n"
			"[vprenderer.Film24]\nwhen: $source_rate < 25\nquality: high\ntexture_restore_cap: 2\n"
			"[queue]\ntarget_latency_ms: 250\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		auto note = [&](const char* key) { return control<QLabel>(dlg, Vpv::ObjectName(QStringLiteral("setby.line.") + QString::fromLatin1(key)))->text(); };
		// Blueprint 5: deband_vp is no longer tier-locked (reads built-in default on a fresh profile),
		// while a slider-locked setting (dejudder_strength) names its master.
		require(note("deband_vp") == QStringLiteral("Set by VP's built-in default: Off"), ("promoted default: " + S(note("deband_vp"))).c_str());
		require(note("dejudder_strength").startsWith(QStringLiteral("Set by the de-judder amount")),
			("slider master: " + S(note("dejudder_strength"))).c_str());
		// A setting nothing sets: the built-in default; one the profile writes: you.
		require(note("adaptive_upscale") == QStringLiteral("Set by you: On"), ("you (toggle): " + S(note("adaptive_upscale"))).c_str());
		require(note("rebase_kernel_match").startsWith(QStringLiteral("Set by VP's built-in default: ")), ("built-in: " + S(note("rebase_kernel_match"))).c_str());
		require(note("texture_restore_cap") == QStringLiteral("Set by you: 1.5"), ("you: " + S(note("texture_restore_cap"))).c_str());
		// A feature's tuning that its switch leaves unused says so.
		require(note("intent_content_hold_seconds").contains(QStringLiteral("Not used now: Content labels is off")),
			("feature off: " + S(note("intent_content_hold_seconds"))).c_str());
		// Every row a card places has its line, and no line shows a Qt placeholder or an empty string.
		int lines = 0;
		for (QLabel* label : window.findChildren<QLabel*>(QRegularExpression(QStringLiteral("^vpv\\.setby\\.line\\."))))
		{
			++lines;
			require(label->text().startsWith(QStringLiteral("Set by ")), ("a Set by line: " + S(label->objectName()) + " = " + S(label->text())).c_str());
		}
		require(lines > 40, "the unit tabs carry a Set by line for their settings");
		// A named profile: its own value under its rule, the default profile's value when it sets nothing.
		auto* picker = control<QComboBox>(window, Vpv::ObjectName("profile"));
		picker->setCurrentIndex(picker->findData(QStringLiteral("vprenderer.Film24")));
		QCoreApplication::processEvents();
		require(note("texture_restore_cap") == QStringLiteral("Set by you, in profile \"Film24\" (used when its rule matches): 2"),
			("rule profile: " + S(note("texture_restore_cap"))).c_str());
		require(note("adaptive_upscale") == QStringLiteral("Set by the default profile: On"), ("inherited: " + S(note("adaptive_upscale"))).c_str());
		picker->setCurrentIndex(0);
		QCoreApplication::processEvents();
		// The Original pathway: the baseline's value, whatever the profile says.
		control<QComboBox>(window, Vpv::ObjectName("pathway"))->setCurrentIndex(1);
		QCoreApplication::processEvents();
		require(note("deband_vp") == QStringLiteral("Set by the Original pathway (VP's additions are off): Off"), ("Original pathway: " + S(note("deband_vp"))).c_str());
		require(note("texture_restore_cap").startsWith(QStringLiteral("Set by you")), "a key the Original pathway does not set keeps its own line");
		control<QComboBox>(window, Vpv::ObjectName("pathway"))->setCurrentIndex(0);
		QCoreApplication::processEvents();
		// Direct edit on promoted deband_vp: the setting is yours.
		auto* deband = control<QComboBox>(window, QStringLiteral("config.vprenderer.deband_vp"));
		deband->setCurrentIndex(deband->findData(QStringLiteral("on")));
		control<QComboBox>(window, Vpv::ObjectName("pathway"))->setCurrentIndex(1);
		control<QComboBox>(window, Vpv::ObjectName("pathway"))->setCurrentIndex(0);
		QCoreApplication::processEvents();
		require(note("deband_vp") == QStringLiteral("Set by you: On"), ("Direct edit: " + S(note("deband_vp"))).c_str());
	}

	// The Dynamic Drive page's Main holds only on / off, the command source, the LED profile, the speeds preset and
	// the projector link; every greyed control says why; the white-clips control is always there.
	void testDynamicDriveMainPage()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir,
			"[vprenderer]\nquality: high\n[queue]\ntarget_latency_ms: 250\n"
			"[led_drive.Default]\nenabled: true\ncommand_source: compensate\n"
			"[projector.Default]\nprotocol: barco_ascii\nport: COM1\n");
		ConfigEditorWindow window(path, 0, true);
		(void)openVpv(window);
		auto* main = control<QWidget>(window, Vpv::ObjectName("drivepage.main"));
		auto* advanced = control<QWidget>(window, Vpv::ObjectName("drivepage.advanced"));
		std::set<std::string> allowed;
		for (const char* key : Vpv::DriveMainKeys()) allowed.insert(key);
		int onMain = 0;
		for (QWidget* w : main->findChildren<QWidget*>(QRegularExpression(QStringLiteral("^config\\.(led_drive|projector)\\.default\\."))))
		{
			++onMain;
			const std::string key = S(w->objectName().section(QLatin1Char('.'), 3, 3));
			require(allowed.count(key) != 0, ("not a Dynamic Drive Main control: " + S(w->objectName())).c_str());
		}
		require(onMain > 0, "the Main page holds the Dynamic Drive controls");
		for (const char* key : Vpv::DriveMainKeys())
		{
			const bool projector = std::string(key) == "protocol" || std::string(key) == "port" || std::string(key) == "connection_test";
			auto* w = control<QWidget>(window, QStringLiteral("config.%1.default.%2").arg(QLatin1String(projector ? "projector" : "led_drive"), QString::fromLatin1(key)));
			require(main->isAncestorOf(w), (std::string("on the Dynamic Drive Main page: ") + key).c_str());
		}
		for (const char* name : { "config.led_drive.default.adaptive_gamma", "config.led_drive.default.lookahead", "config.led_drive.default.gamma_boost",
			"config.led_drive.default.shadow_lift_ansi", "config.led_drive.default.led_floor", "config.led_drive.default.script_pacing",
			"config.projector.default.led_latency_ms", "config.projector.default.cntr_latency_ms", "config.projector.default.read_back",
			"config.projector.default.dmd_clip_cntr", "config.projector.default.cntr_max_usable", "config.led_drive.default.cntr_assist",
			"config.led_drive.default.ftb_experimental" })
			require(advanced->isAncestorOf(control<QWidget>(window, QString::fromLatin1(name))), (std::string("on Advanced, not Main: ") + name).c_str());
		// "Contrast where white clips" always has its control; with another source it is greyed and says why.
		auto* whiteClips = control<QWidget>(window, QStringLiteral("config.projector.default.dmd_clip_cntr"));
		require(whiteClips->isEnabled() && RowShown(whiteClips), "Compensate: the white-clips control is usable");
		control<QRadioButton>(window, QStringLiteral("config.led_drive.default.command_source.internal_script"))->click();
		QCoreApplication::processEvents();
		require(RowShown(whiteClips) && !whiteClips->isEnabled() && whiteClips->toolTip().contains(QStringLiteral("Compensate")),
			"another source: the white-clips control stays, greyed, saying it is for Compensate");
		// "No LED commands": the LED profile and the speeds preset stay on Main, greyed with the reason (not hidden).
		control<QRadioButton>(window, QStringLiteral("config.led_drive.default.command_source.none"))->click();
		QCoreApplication::processEvents();
		for (const char* key : { "profile_file", "rate_preset" })
		{
			auto* w = control<QWidget>(window, QStringLiteral("config.led_drive.default.") + QString::fromLatin1(key));
			require(w->isVisibleTo(main) && !w->isEnabled(), (std::string("greyed, not hidden, with another source: ") + key).c_str());
			bool reason = false;
			for (QWidget* p = w; p && p != main; p = p->parentWidget()) reason = reason || p->toolTip().contains(QStringLiteral("Greyed: used only with"));
			require(reason, (std::string("the greyed control says why: ") + key).c_str());
		}
		control<QRadioButton>(window, QStringLiteral("config.led_drive.default.command_source.compensate"))->click();
		QCoreApplication::processEvents();
		require(control<QWidget>(window, QStringLiteral("config.led_drive.default.rate_preset"))->isEnabled(), "Compensate: the speeds preset is usable");
		// Greyed controls say why: adaptive gamma off greys the shadow lift; Dynamic Drive off greys the rest.
		auto* adaptive = control<QCheckBox>(window, QStringLiteral("config.led_drive.default.adaptive_gamma"));
		adaptive->setChecked(false);
		QCoreApplication::processEvents();
		auto* lift = control<QWidget>(window, QStringLiteral("config.led_drive.default.shadow_lift_ansi"));
		require(lift->toolTip().contains(QStringLiteral("Adaptive gamma")), "the shadow lift says it needs Adaptive gamma");
		require(!control<QLabel>(window, Vpv::ObjectName("drive.reason.behaviour"))->isHidden() &&
			control<QLabel>(window, Vpv::ObjectName("drive.reason.behaviour"))->text().contains(QStringLiteral("Adaptive gamma")),
			"the behaviour card lists why the shadow lift is greyed");
		auto* drive = control<QCheckBox>(window, QStringLiteral("config.led_drive.default.enabled"));
		drive->setChecked(false);
		QCoreApplication::processEvents();
		require(!control<QLabel>(window, Vpv::ObjectName("drivepage.off_note"))->isHidden() &&
			control<QLabel>(window, Vpv::ObjectName("drivepage.off_note"))->text().contains(QStringLiteral("Dynamic Drive is off")),
			"Dynamic Drive off: the page says why the rest is greyed");
		require(adaptive->toolTip().contains(QStringLiteral("Greyed: Dynamic Drive is off")), "a greyed control names Dynamic Drive being off");
		drive->setChecked(true);
		QCoreApplication::processEvents();
		require(control<QLabel>(window, Vpv::ObjectName("drivepage.off_note"))->isHidden() &&
			!adaptive->toolTip().contains(QStringLiteral("Greyed: Dynamic Drive is off")), "switching it on removes the reason");
		save(window);
		requireVpReads(path);
	}

	// Blueprint 5 (T-A2): zero global or unit tier sliders remain anywhere, Overview shows the GPU budget card,
	// and Original pathway greys expert controls with explicit reasons and restores them on VP-V.
	void testZeroTierSlidersAndOriginalGreyedReasons()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		for (const Vpv::Unit& u : Vpv::TierTable().units)
		{
			const QString id = QString::fromLatin1(u.id);
			require(dlg.findChild<QSlider*>(Vpv::ObjectName(id + QStringLiteral(".tier"))) == nullptr,
				(std::string("Blueprint 5: no unit tier slider on ") + u.id).c_str());
			require(dlg.findChild<QLabel*>(Vpv::ObjectName(id + QStringLiteral(".tier.planned"))) == nullptr,
				(std::string("Blueprint 5: no planned tier label on ") + u.id).c_str());
			require(dlg.findChild<QLabel*>(Vpv::ObjectName(id + QStringLiteral(".untiered"))) == nullptr,
				(std::string("Blueprint 5: no untiered label on ") + u.id).c_str());
			require(dlg.findChild<QWidget*>(Vpv::ObjectName(id + QStringLiteral(".card.tier_keys"))) == nullptr,
				(std::string("Blueprint 5: no tier_keys card on ") + u.id).c_str());
		}
		for (const char* step : { "classic", "low", "mid", "upper" })
			require(dlg.findChild<QPushButton*>(Vpv::ObjectName(QStringLiteral("global_tier.btn.") + QString::fromLatin1(step))) == nullptr,
				(std::string("Blueprint 5: global tier preset button must be removed: ") + step).c_str());
		require(dlg.findChild<QWidget*>(Vpv::ObjectName("overview.card.presets")) == nullptr,
			"Blueprint 5: overview.card.presets must be removed");
		require(dlg.findChild<QWidget*>(Vpv::ObjectName("overview.card.budget")) != nullptr &&
			dlg.findChild<QLabel*>(Vpv::ObjectName("overview.migration_note")) != nullptr,
			"Blueprint 5: Overview must show overview.card.budget and overview.migration_note");
		// F171: retired frame_analysis_store checkbox is gone; verify Original pathway greying on resync_event.
		control<QComboBox>(window, Vpv::ObjectName("pathway"))->setCurrentIndex(1);
		QCoreApplication::processEvents();
		require(window.findChild<QCheckBox*>(Vpv::ObjectName("expert.frame_analysis_store")) == nullptr,
			"F171: retired frame_analysis_store checkbox must stay absent");
		auto* resyncShadow = control<QComboBox>(window, Vpv::ObjectName("expert.resync_event"));
		require(!resyncShadow->isEnabled() && resyncShadow->toolTip().contains(QStringLiteral("Greyed: the Original pathway is on")),
			"the resync event shadow is greyed in the Original pathway and says why");
		control<QComboBox>(window, Vpv::ObjectName("pathway"))->setCurrentIndex(0);
		QCoreApplication::processEvents();
		require(resyncShadow->isEnabled() && !resyncShadow->toolTip().contains(QStringLiteral("Greyed")), "back on the VP-V pathway the reason is gone");
		save(window);
		requireVpReads(path);
	}

	// Blueprint 5 (T-A2): Overview GPU budget bar (33.37 ms 4K30 period + N untimed), live updates on toggle,
	// migration note, and UI Admission::CostMark badges (+/++/+++ on measured controls; blank on untimed controls).
	void testOverviewGpuBudgetBarLiveUpdatesAndCostMarks()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		QCoreApplication::processEvents();

		auto* budgetCard = control<QWidget>(dlg, Vpv::ObjectName("overview.card.budget"));
		auto* budgetBar = control<QProgressBar>(dlg, Vpv::ObjectName("overview.budget.bar"));
		auto* budgetSummary = control<QLabel>(dlg, Vpv::ObjectName("overview.budget.summary"));
		auto* budgetBreakdown = control<QLabel>(dlg, Vpv::ObjectName("overview.budget.breakdown"));
		auto* budgetLegend = control<QLabel>(dlg, Vpv::ObjectName("overview.budget.legend"));
		auto* migrationNote = control<QLabel>(dlg, Vpv::ObjectName("overview.migration_note"));

		require(budgetCard->isAncestorOf(budgetBar) && budgetCard->isAncestorOf(budgetSummary) &&
			budgetCard->isAncestorOf(budgetBreakdown) && budgetCard->isAncestorOf(budgetLegend) &&
			budgetCard->isAncestorOf(migrationNote),
			"Overview budget card must hold bar, summary, breakdown, legend, and migration_note");
		require(std::abs(budgetBar->property("budgetMs").toDouble() - Vpv::kReference4k30PeriodMs) < 1e-6,
			"budget bar budgetMs property must equal exact 4K30 period (33.3667 ms)");
		require(budgetSummary->text().contains(QStringLiteral("33.37 ms")) &&
			budgetSummary->text().contains(QStringLiteral("+ 1 untimed")),
			("Overview budget summary must show 33.37 ms and + 1 untimed on defaults, got: " + S(budgetSummary->text())).c_str());
		require(migrationNote->text().contains(QStringLiteral("replaced by individual settings")) &&
			migrationNote->text().contains(QStringLiteral("unchanged")),
			("overview.migration_note must explain tier removal and saved settings preservation, got: " + S(migrationNote->text())).c_str());
		require(budgetLegend->text().contains(QStringLiteral("blank = untimed")),
			"budget legend must explain blank = untimed (zero guessed marks)");

		const double initialMs = budgetBar->property("measuredMs").toDouble();
		const int initialUntimed = budgetBar->property("untimedCount").toInt();
		const int initialBarVal = budgetBar->value();
		require(std::abs(initialMs - 13.15) < 1e-6 && initialUntimed == 1,
			"shipped default budget bar must read 13.15 ms and 1 untimed");

		// 1. Toggle measured feature ON (deband_vp: +0.80 ms) -> live bar + summary + breakdown update.
		auto* deband = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.deband_vp"));
		deband->setCurrentIndex(deband->findData(QStringLiteral("on")));
		QCoreApplication::processEvents();
		require(std::abs(budgetBar->property("measuredMs").toDouble() - (initialMs + 0.80)) < 1e-6 &&
			budgetBar->value() > initialBarVal && budgetBar->property("untimedCount").toInt() == initialUntimed,
			"toggling deband_vp=on must update GPU budget bar live by +0.80 ms without changing untimedCount");
		require(budgetBreakdown->text().contains(QStringLiteral("VP grain-safe debander (++, 0.80 ms)")),
			("budget breakdown must name enabled deband_vp with ++ and 0.80 ms, got: " + S(budgetBreakdown->text())).c_str());

		// 2. Toggle untimed feature ON (grain_separation: auto) -> untimedCount increments, measuredMs unchanged!
		auto* grainSep = control<QComboBox>(dlg, Vpv::ObjectName("repair.grain_separation"));
		grainSep->setCurrentIndex(grainSep->findData(QStringLiteral("auto")));
		QCoreApplication::processEvents();
		require(std::abs(budgetBar->property("measuredMs").toDouble() - (initialMs + 0.80)) < 1e-6 &&
			budgetBar->property("untimedCount").toInt() == initialUntimed + 1,
			"toggling untimed grain_separation=auto must increment untimedCount and NEVER fabricate ms");
		require(budgetSummary->text().contains(QStringLiteral("+ %1 untimed").arg(initialUntimed + 1)) &&
			budgetBreakdown->text().contains(QStringLiteral("Temporal grain separation")),
			("budget summary and breakdown must reflect enabled untimed grain_separation, got: " + S(budgetSummary->text())).c_str());

		// 3. Toggle both back OFF -> returns cleanly to exact initial values.
		grainSep->setCurrentIndex(grainSep->findData(QStringLiteral("off")));
		deband->setCurrentIndex(deband->findData(QStringLiteral("off")));
		QCoreApplication::processEvents();
		require(std::abs(budgetBar->property("measuredMs").toDouble() - initialMs) < 1e-6 &&
			budgetBar->property("untimedCount").toInt() == initialUntimed && budgetBar->value() == initialBarVal,
			"toggling deband_vp and grain_separation back off must restore exact initial GPU budget");

		// 4. UI CostMark badges & tooltips: measured controls carry +/++/+++; untimed controls carry zero guessed marks.
		struct CostExpect { const char* objName; const char* mark; };
		for (const CostExpect& ce : std::initializer_list<CostExpect>{
			{ "vpv.input.capture_path", "+" },
			{ "vpv.input.dv_tunnel_gpu_unpack", "+" },
			{ "config.vprenderer.deband_vp", "++" },
			{ "config.vprenderer.optical_flow", "++" },
			{ "config.vprenderer.source_resolution", "+++" },
			{ "config.vprenderer.adaptive_downscale", "+++" },
			{ "config.vprenderer.temporal_dither", "+++" },
			{ "vpv.colour.fbo_float32", "+++" },
		})
		{
			auto* w = control<QWidget>(dlg, QString::fromLatin1(ce.objName));
			const QString gotMark = w->property("gpuCostMark").toString();
			const QString tipPrefix = QStringLiteral("GPU cost (4K30 laptop ledger): %1 ").arg(QString::fromLatin1(ce.mark));
			require(gotMark == QString::fromLatin1(ce.mark) && w->toolTip().contains(tipPrefix),
				(std::string("measured UI control missing exact Admission::CostMark ") + ce.mark + " on " + ce.objName +
					" (got mark='" + S(gotMark) + "')").c_str());
		}
		for (const char* untimedObj : { "vpv.repair.grain_separation", "vpv.colour.hdr10_plus",
			"vpv.motion.fast_objects", "vpv.repair.temporal_detail", "vpv.output.output_depth" })
		{
			auto* w = control<QWidget>(dlg, QString::fromLatin1(untimedObj));
			require(!w->property("gpuCostMark").isValid() && !w->toolTip().contains(QStringLiteral("GPU cost (4K30 laptop ledger):")),
				(std::string("untimed UI control must NOT carry a guessed cost mark: ") + untimedObj).c_str());
		}
	}

	// Approve / Keep per retirement group: only recorded; nothing is hidden; stored as [vpv] retirement_a..d.
	void testRetirementDecisions()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir);
		const QString vpv = VpvPath(path);
		// The sidecar validator: approve / keep (any case) only, and only groups A-D.
		// Negative control: untouched Bill RendererProfileConfig rejects [vpv] outright.
		{
			QTemporaryDir bad;
			const QString badPath = WriteFixture(bad, "[vprenderer]\nquality: high\n[vpv]\nretirement_a: maybe\n");
			ConfigFile config;
			require(config.Load(VpvPath(badPath).toStdString(), ConfigFile::ReadPolicy::Fresh), "load");
			std::string error;
			require(!Vpv::SidecarConfig::ValidateVpvConfig(config, error) && error.find("retirement_a") != std::string::npos,
				"a decision other than approve or keep is refused");
			const QString unknownPath = WriteFixture(bad, "[vprenderer]\nquality: high\n[vpv]\nretirement_e: keep\n");
			ConfigFile unknown;
			require(unknown.Load(VpvPath(unknownPath).toStdString(), ConfigFile::ReadPolicy::Fresh), "load");
			require(!Vpv::SidecarConfig::ValidateVpvConfig(unknown, error), "an unknown retirement group is refused");
			const QString goodPath = WriteFixture(bad, "[vprenderer]\nquality: high\n[vpv]\nretirement_a: Approve\nretirement_d: keep\n");
			requireVpReads(goodPath);
			ConfigFile goodVpv;
			require(goodVpv.Load(VpvPath(goodPath).toStdString(), ConfigFile::ReadPolicy::Fresh), "load good vpv.cfg");
			std::string billErr;
			require(!RendererProfileConfig::ValidateOwnedSections(goodVpv, billErr) && billErr.find("vpv") != std::string::npos,
				"Negative control: untouched Bill ValidateOwnedSections must reject [vpv] section");
			QTemporaryDir mixedDir;
			const QString mixedPath = WriteRawFixture(mixedDir,
				"[vprenderer]\nquality: high\n[vpv]\nretirement_a: Approve\nretirement_d: keep\n");
			ConfigFile mixedVp0079WithVpv;
			require(mixedVp0079WithVpv.Load(mixedPath.toStdString(), ConfigFile::ReadPolicy::Fresh), "load mixed VP-0079 + [vpv] fixture");
			RendererProfileConfig::Model billModel;
			billErr.clear();
			require(!RendererProfileConfig::Read(mixedVp0079WithVpv, billModel, billErr) && billErr.find("vpv") != std::string::npos,
				"Negative control: untouched Bill RendererProfileConfig::Read must reject [vpv] in VP-0079 config");
		}
		auto liveCandidates = [](QWidget& root)
		{
			std::set<std::string> live;
			for (const Vpv::Retirement& r : Vpv::TierTable().retirements)
				if (std::string(r.section) == "vprenderer")
					if (auto* w = root.findChild<QWidget*>(QStringLiteral("config.vprenderer.") + QString::fromLatin1(r.key)))
						if (RowShown(w)) live.insert(r.key);
			return live;
		};
		std::set<std::string> before;
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			before = liveCandidates(dlg);
			require(before.size() > 10, "the retirement candidates have shown controls");
			for (char group : { 'A', 'B', 'C', 'D' })
			{
				const QString g = QString(QLatin1Char(group));
				require(control<QRadioButton>(dlg, Vpv::ObjectName(QStringLiteral("retirement.decision_") + g + QStringLiteral(".none")))->isChecked(),
					"no decision is recorded at first");
				require(control<QLabel>(dlg, Vpv::ObjectName(QStringLiteral("retirement.group.") + g + QStringLiteral(".status")))->text().contains(QStringLiteral("No decision")),
					"the group says nothing is decided");
			}
			control<QRadioButton>(dlg, Vpv::ObjectName("retirement.decision_A.approve"))->click();
			control<QRadioButton>(dlg, Vpv::ObjectName("retirement.decision_B.keep"))->click();
			QCoreApplication::processEvents();
			const QString status = control<QLabel>(dlg, Vpv::ObjectName("retirement.group.A.status"))->text();
			require(status.contains(QStringLiteral("Recorded: Approve")) && status.contains(QStringLiteral("Nothing is hidden")), "Approve says it only records");
			require(control<QLabel>(dlg, Vpv::ObjectName("retirement.group.B.status"))->text().contains(QStringLiteral("Recorded: Keep")), "Keep is recorded");
			// Approve hides nothing: every candidate's control and its listing are still there.
			require(liveCandidates(dlg) == before, "approving a group hides no control");
			for (char group : { 'A', 'B', 'C', 'D' })
			{
				const QString list = control<QLabel>(dlg, Vpv::ObjectName(QStringLiteral("retirement.group.") + QString(QLatin1Char(group)) + QStringLiteral(".list")))->text();
				require(!list.isEmpty() && !list.contains(QStringLiteral("no control found")), "each group still lists its settings");
				require(!list.contains(QStringLiteral("docs/")) && !list.contains(QStringLiteral(".md")) && !list.contains(QStringLiteral("_fixes")) &&
					!list.contains(QStringLiteral("dither_vectors")), "the listing uses plain names (no key names, no docs paths)");
			}
			// The control of dither_vectors is where the listing says it is (not on the Rendering page).
			const QString groupC = control<QLabel>(dlg, Vpv::ObjectName("retirement.group.C.list"))->text();
			require(groupC.contains(QStringLiteral("VP-V &gt; ")), ("group C names the VP-V tab: " + S(groupC)).c_str());
			// The Original pathway keeps the record and greys the controls with the rest of the page.
			control<QComboBox>(dlg, Vpv::ObjectName("pathway"))->setCurrentIndex(1);
			QCoreApplication::processEvents();
			require(control<QRadioButton>(dlg, Vpv::ObjectName("retirement.decision_A.approve"))->isChecked() &&
				!control<QRadioButton>(dlg, Vpv::ObjectName("retirement.decision_A.approve"))->isEnabled(),
				"the Original pathway keeps the recorded decision and greys the choice with the page");
			control<QComboBox>(dlg, Vpv::ObjectName("pathway"))->setCurrentIndex(0);
			saveVpv(dlg);
		}
		ConfigFile config;
		std::string v;
		require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "reload vpv.cfg");
		require(config.TryGetString("vpv", "retirement_a", v) && v == "approve", "Approve is stored in [vpv] retirement_a");
		require(config.TryGetString("vpv", "retirement_b", v) && v == "keep", "Keep is stored in [vpv] retirement_b");
		require(!config.TryGetString("vpv", "retirement_c", v) && !config.TryGetString("vpv", "retirement_d", v), "an undecided group writes nothing");
		requireVpReads(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			require(control<QRadioButton>(dlg, Vpv::ObjectName("retirement.decision_A.approve"))->isChecked() &&
				control<QRadioButton>(dlg, Vpv::ObjectName("retirement.decision_B.keep"))->isChecked() &&
				control<QRadioButton>(dlg, Vpv::ObjectName("retirement.decision_C.none"))->isChecked(), "the decisions read back after reopening");
			require(liveCandidates(dlg) == before, "after reopening with an Approve recorded, nothing is hidden");
			control<QRadioButton>(dlg, Vpv::ObjectName("retirement.decision_A.none"))->click();
			saveVpv(dlg);
		}
		ConfigFile cleared;
		require(cleared.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh) && !cleared.TryGetString("vpv", "retirement_a", v), "Not decided yet removes the stored decision");
		requireVpReads(path);
	}
	// P8 step 2: the VP-V rows that left Bill's pages. The both-pathway cards exist once and stay usable on the
	// Original pathway; the reports help names the folder with a backslash; Bill's newlldv label is his again;
	// global_actions marks the document edited and is saved to vpv.cfg.
	void testBothPathwayCardsLeaveBillsPages()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir, "[general]\nrenderer: VP Renderer\n[vpv]\npipeline_original_pathway: on\n");
		const QString vpv = VpvPath(path);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		for (const char* id : { "capture_bridges", "shortcuts_reports" })
			require(dlg.findChildren<QWidget*>(QStringLiteral("vpv.system.card.") + QString::fromLatin1(id)).size() == 1,
				(std::string("System card not there exactly once: ") + id).c_str());
		for (const char* name : { "config.decklink.ycbcr_12bit_capture", "config.general.dv_tunnel_handoff",
				"config.general.newlldv_sdr_veto", "config.logging.auto_report", "config.logging.report_thumbnail",
				"config.logging.open_reports", "config.shortcuts.global_hotkeys", "config.shortcuts.global_actions",
				"config.general.bounded_invalid_capture_recovery" })
		{
			const QList<QWidget*> found = dlg.findChildren<QWidget*>(QString::fromLatin1(name));
			require(found.size() == 1, (std::string("moved control not there exactly once: ") + name).c_str());
			require(found.front()->isEnabled(), (std::string("moved control greyed on the Original pathway: ") + name).c_str());
		}
		bool folder = false;
		for (QLabel* label : dlg.findChildren<QLabel*>())
		{
			require(!label->text().contains(QLatin1Char('\r')), "a label holds a carriage return");
			folder = folder || label->text().contains(QStringLiteral("to logs\\reports (the newest 20"));
		}
		require(folder, "the problem-report help does not name logs\\reports");
		require(control<QCheckBox>(window, QStringLiteral("config.general.newlldv"))->text() == QStringLiteral("Alternate LLDV detection"),
			"Bill's newlldv label is not his");
		auto* apply = control<QPushButton>(dlg, QStringLiteral("vpv.applyConfiguration"));
		control<QLineEdit>(dlg, QStringLiteral("config.shortcuts.global_actions"))->setText(QStringLiteral("config_editor"));
		QCoreApplication::processEvents();
		require(apply->isEnabled(), "editing global_actions did not mark the VP-V document edited");
		saveVpv(dlg);
		QFile file(vpv);
		require(file.open(QIODevice::ReadOnly) && file.readAll().contains("global_actions: config_editor"), "global_actions not saved to vpv.cfg");
	}

	// GF-P5 S13 + GEM-037: for an ABSENT key, global_actions stays empty (so untouched saves never write it)
	// and its placeholder follows the file's pathway as the player reads it: none in the Original pathway,
	// state_report otherwise; an explicit key is always shown as written; the pathway key is found in [vpv]
	// and in [vprenderer], its value matched case-insensitively (NormalizeName).
	void testGlobalActionsDefaultFollowsThePathway()
	{
		auto globalActionsState = [](const char* fixture) {
			QTemporaryDir dir;
			const QString path = WriteFixture(dir, fixture);
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			auto* edit = control<QLineEdit>(dlg, QStringLiteral("config.shortcuts.global_actions"));
			return std::pair<QString, QString>{ edit->text(), edit->placeholderText() };
		};
		// A: the Original pathway, no [shortcuts]: empty text, placeholder "none".
		{
			const auto [text, placeholder] = globalActionsState("[general]\nrenderer: VP Renderer\n[vpv]\npipeline_original_pathway: on\n");
			require(text.isEmpty(), "Original pathway, key absent: global_actions text is not empty");
			require(placeholder.contains(QStringLiteral("Default: none")), "Original pathway, key absent: placeholder does not show none");
		}
		// B: no pathway key: empty text, placeholder "state_report".
		{
			const auto [text, placeholder] = globalActionsState("[general]\nrenderer: VP Renderer\n");
			require(text.isEmpty(), "no pathway key, key absent: global_actions text is not empty");
			require(placeholder.contains(QStringLiteral("Default: state_report")), "no pathway key, key absent: placeholder does not show state_report");
		}
		// C: the pathway key in [vprenderer], value spelt On.
		{
			const auto [text, placeholder] = globalActionsState("[general]\nrenderer: VP Renderer\n[vprenderer]\npipeline_original_pathway: On\n");
			require(text.isEmpty(), "Original pathway in [vprenderer] (On), key absent: global_actions text is not empty");
			require(placeholder.contains(QStringLiteral("Default: none")), "Original pathway in [vprenderer] (On): placeholder does not show none");
		}
		// D: an explicit key wins in the Original pathway.
		{
			const auto [text, placeholder] = globalActionsState("[general]\nrenderer: VP Renderer\n[vpv]\npipeline_original_pathway: on\n"
				"[shortcuts]\nglobal_actions: config_editor\n");
			(void)placeholder;
			require(text == QStringLiteral("config_editor"),
				"Original pathway, key present: global_actions is not shown as written");
		}
	}

	// CC-GEM P2 (GEM-060 / GEM-222, owner Q13): the VP rows left on Bill's General page (the two capture fixes,
	// Room lights, File playback) are on the VP-V page only; saved values load into them and edits save under the same
	// keys; the Original pathway greys the capture / display fix (Input tab) but not Magewell recovery, Room lights or
	// File playback (both pathways; MUST-C); the Room lights card carries the GEM-222 note and Colour's Room-light adaptation card names it back.
	void testGeneralPageRowsOnTheVpvPage()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir, "[general]\nrenderer: VP Renderer\nmagewell_recover_faults: false\n"
			"capture_display_fixes: false\nfile_av_offset_ms: -120\n[ambient]\nmode: manual\nroom: lit\nport: COM7\n");
		const QString vpv = VpvPath(path);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		QCoreApplication::processEvents();
		const auto ancestorNamed = [](QWidget* w, const QString& name) -> QWidget*
		{
			for (QWidget* p = w ? w->parentWidget() : nullptr; p; p = p->parentWidget())
				if (p->objectName() == name) return p;
			return nullptr;
		};
		// Bill's General page: the scroll area around one of his own General behavior rows (SHOULD-E: "Start as Video
		// Only", [general] noui, is Bill's at a591ad3b5; renderer_failure_keep_fullscreen is a VP row and could move).
		QWidget* general = ancestorNamed(control<QWidget>(window, QStringLiteral("config.general.noui")),
			QStringLiteral("pageViewport"));
		require(general != nullptr, "Bill's General page not found");
		const char* const inputCard = "vpv.input.card.capture_fixes";
		const char* const magewellCard = "vpv.system.card.capture_bridges";
		const char* const roomCard = "vpv.system.card.room_lights";
		const char* const fileCard = "vpv.system.card.file_playback";
		const std::pair<const char*, const char*> moved[] = {
			{ "config.general.magewell_recover_faults", magewellCard }, { "config.general.capture_display_fixes", inputCard },
			{ "config.ambient.mode", roomCard }, { "config.ambient.room", roomCard }, { "config.ambient.lux_lit", roomCard },
			{ "config.ambient.lux_dark", roomCard }, { "config.ambient.hold_s", roomCard }, { "config.ambient.port", roomCard },
			{ "config.ambient.baud", roomCard }, { "config.general.file_av_offset_ms", fileCard },
			{ "config.general.file_led_holdover_ms", fileCard }, { "config.general.file_av_offset_ms.reset", fileCard } };
		for (const auto& row : moved)
		{
			const QList<QWidget*> found = dlg.findChildren<QWidget*>(QString::fromLatin1(row.first));
			require(found.size() == 1, (std::string("moved General row not there exactly once: ") + row.first).c_str());
			require(!general->isAncestorOf(found.front()), (std::string("row still on Bill's General page: ") + row.first).c_str());
			require(ancestorNamed(found.front(), QString::fromLatin1(row.second)) != nullptr,
				(std::string("row not on its VP-V card: ") + row.first + " -> " + row.second).c_str());
			require(ancestorNamed(found.front(), Vpv::ObjectName(QStringLiteral("section"))) != nullptr,
				(std::string("row not on the VP-V page: ") + row.first).c_str());
		}
		// Saved values load into the moved controls.
		auto* magewell = control<QCheckBox>(dlg, QStringLiteral("config.general.magewell_recover_faults"));
		auto* displayFixes = control<QCheckBox>(dlg, QStringLiteral("config.general.capture_display_fixes"));
		require(!magewell->isChecked() && !displayFixes->isChecked(), "a saved capture fix off is not shown");
		require(control<QComboBox>(dlg, QStringLiteral("config.ambient.mode"))->currentData().toString() == QStringLiteral("manual") &&
			control<QComboBox>(dlg, QStringLiteral("config.ambient.room"))->currentData().toString() == QStringLiteral("lit"),
			"the saved room-light mode / room is not shown");
		require(control<QLineEdit>(dlg, QStringLiteral("config.ambient.port"))->text() == QStringLiteral("COM7"), "the saved sensor port is not shown");
		auto* offset = control<QSpinBox>(dlg, QStringLiteral("config.general.file_av_offset_ms"));
		require(offset->value() == -120, "the saved picture offset is not shown");
		// GEM-222 note and the GEM-060 cross-link (both directions).
		auto* note = control<QLabel>(dlg, QStringLiteral("vpv.both.room_lights.note"));
		require(note->text().contains(QStringLiteral("On Original, room lights only steer profile rules; the room-light picture adaptation is off")),
			"the Room lights card lacks the Original-pathway note");
		require(note->text().contains(QStringLiteral("Main > Room and appearance")), "the Room lights card does not name Main > Room and appearance");
		bool backLink = false;
		for (QLabel* label : dlg.findChildren<QLabel*>())
			backLink = backLink || label->text().contains(QStringLiteral("System > Room Light Sensor card"));
		require(backLink, "Colour's Room-light adaptation card does not name the Room lights card");
		// Edits save under the same keys.
		// P-LOST A14: the Magewell recovery checkbox is disabled; its stored value is not edited here.
		control<QLineEdit>(dlg, QStringLiteral("config.ambient.port"))->setText(QStringLiteral("COM9"));
		offset->setValue(40);
		QCoreApplication::processEvents();
		require(control<QPushButton>(dlg, QStringLiteral("vpv.applyConfiguration"))->isEnabled(), "editing a moved row did not mark the VP-V document edited");
		// P-LOST A14 (VpvGeneralPageCards.cpp:66-94,554): both capture_display_fixes and magewell_recover_faults are inactive
		// in both pathways (Bill's upstream behaviour is in force); each card states so honestly and greys its checkbox.
		auto* captureNote = control<QLabel>(dlg, QStringLiteral("vpv.input.capture_fixes.note"));
		require(captureNote->text().contains(QStringLiteral("Bill's DeckLink translation and display topology selection are in force in both")) &&
			captureNote->text().contains(QStringLiteral("capture_display_fixes ignored")),
			("P-LOST A14: capture fixes note must state Bill's behaviour is in force and key ignored, got: " + S(captureNote->text())).c_str());
		auto* magewellNote = control<QLabel>(dlg, QStringLiteral("vpv.both.magewell_recovery.note"));
		require(magewellNote->text().contains(QStringLiteral("Bill's in force; magewell_recover_faults ignored")) &&
			!magewellNote->text().contains(QStringLiteral("PENDING")),
			("P-LOST A14: Magewell card must state Bill's recovery is in force and key ignored, got: " + S(magewellNote->text())).c_str());
		// Both capture_display_fixes and magewell_recover_faults stay disabled on VP-V and Original; Room lights and File playback stay live.
		require(!displayFixes->isEnabled(), "P-LOST A14: capture_display_fixes must be disabled on the VP-V pathway (Bill's behaviour in force)");
		require(!magewell->isEnabled(), "P-LOST A14: Magewell recovery must be disabled on the VP-V pathway (Bill's recovery in force)");
		control<QComboBox>(dlg, Vpv::ObjectName("pathway"))->setCurrentIndex(1);
		QCoreApplication::processEvents();
		require(!displayFixes->isEnabled(), "capture_display_fixes stays live on the Original pathway");
		require(!magewell->isEnabled(), "P-LOST A14: Magewell recovery must stay disabled on the Original pathway");
		for (const char* name : { "config.ambient.mode", "config.ambient.room", "config.ambient.port", "config.general.file_av_offset_ms",
				"config.general.file_led_holdover_ms" })
			require(control<QWidget>(dlg, QString::fromLatin1(name))->isEnabled(),
				(std::string("a both-pathway row is greyed on the Original pathway: ") + name).c_str());
		saveVpv(dlg);
		QFile file(vpv);
		require(file.open(QIODevice::ReadOnly), "the saved vpv.cfg cannot be read");
		const QByteArray saved = file.readAll();
		require(saved.contains("magewell_recover_faults: false") && saved.contains("capture_display_fixes: false") &&
			saved.contains("port: COM9") && saved.contains("room: lit") && saved.contains("file_av_offset_ms: 40"),
			(QByteArray("the moved General rows did not save under their keys in vpv.cfg: ") + saved).constData());
	}

	// P-LOST A14 (OD-18 a): the VP-V Magewell recovery setters are gone; Bill's recovery is in force on both pathways.
	const char* const kMagewellInactiveLabel = "Magewell: recover from capture faults (inactive: Bill's recovery in force)";
	const char* const kMagewellIgnoredLine = "Magewell recovery: Bill's in force; magewell_recover_faults ignored";

	// Every magewell_recover_faults line in the host and VP-V files, in order (the key's bytes as stored).
	std::vector<std::string> MagewellRecoverLines(const QString& hostPath)
	{
		std::vector<std::string> lines;
		for (const QString& path : { hostPath, VpvPath(hostPath) })
		{
			std::istringstream text(FileText(path));
			std::string line;
			while (std::getline(text, line))
			{
				if (line.compare(0, std::strlen("magewell_recover_faults"), "magewell_recover_faults") == 0)
					lines.push_back(line);
			}
		}
		return lines;
	}

	// Labels in the dialog that carry the ignored-setting status line and are not hidden themselves.
	int MagewellIgnoredStatusLabels(QDialog& dlg)
	{
		int count = 0;
		for (QLabel* label : dlg.findChildren<QLabel*>())
		{
			if (!label->isHidden() && label->text().contains(QString::fromLatin1(kMagewellIgnoredLine)))
				++count;
		}
		return count;
	}

	// Red contract: the card's checkbox is disabled with the inactive label; editing another General field and Apply
	// leaves magewell_recover_faults byte-identical (false and true); the status line shows only for a stored false.
	void testA14MagewellRecoveryInactiveCardAndStatus()
	{
		struct Case { const char* stored; bool statusLine; };
		const Case cases[] = { { "false", true }, { "true", false }, { nullptr, false } };
		for (const Case& c : cases)
		{
			const std::string what = std::string("P-LOST A14 [magewell_recover_faults ") + (c.stored ? c.stored : "absent") + "]: ";
			std::string fixture = "[general]\nrenderer: VP Renderer\n";
			if (c.stored)
				fixture += std::string("magewell_recover_faults: ") + c.stored + "\n";
			fixture += "file_av_offset_ms: -120\n";
			QTemporaryDir dir;
			const QString path = WriteFixture(dir, fixture.c_str());
			const std::vector<std::string> before = MagewellRecoverLines(path);
			require(before.size() == (c.stored ? 1u : 0u), (what + "the fixture holds the key as written").c_str());
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QCoreApplication::processEvents();
			auto* magewell = control<QCheckBox>(dlg, QStringLiteral("config.general.magewell_recover_faults"));
			require(!magewell->isEnabled(), (what + "the Magewell recovery checkbox must be disabled").c_str());
			require(magewell->text().contains(QStringLiteral("inactive")), (what + "the checkbox label must say inactive: " + S(magewell->text())).c_str());
			require(magewell->text() == QString::fromLatin1(kMagewellInactiveLabel), (what + "label text: " + S(magewell->text())).c_str());
			if (c.stored)
				require(magewell->isChecked() == (std::string(c.stored) == "true"), (what + "the stored value is shown").c_str());
			const int statusLabels = MagewellIgnoredStatusLabels(dlg);
			require(statusLabels == (c.statusLine ? 1 : 0),
				(what + "status line '" + kMagewellIgnoredLine + "' shown " + std::to_string(statusLabels) + " time(s)").c_str());
			// Contrast: another General field is edited and saved, so the save did run.
			auto* offset = control<QSpinBox>(dlg, QStringLiteral("config.general.file_av_offset_ms"));
			offset->setValue(40);
			QCoreApplication::processEvents();
			saveVpv(dlg);
			const std::string saved = FileText(path) + FileText(VpvPath(path));
			require(saved.find("file_av_offset_ms: 40") != std::string::npos, (what + "the edited General field was not saved").c_str());
			const std::vector<std::string> after = MagewellRecoverLines(path);
			require(after == before, (what + "magewell_recover_faults changed on Apply").c_str());
		}
	}

	// D3 + Stage C H3: Bill's tests find Bill's own Chroma upscaler (his five filters); VP-V's list is its own
	// control in detached VpvConfigDialog backed strictly by vpv.cfg, never injecting kVpvAddedRole items or
	// mutating Bill's live combo or VideoProcessor.cfg.
	void testChromaBillsControlAndVpvList()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir, "[general]\nrenderer: VP Renderer\n[vprenderer.scaling.Default]\nchroma_upscaler: lanczos\n");
		const QString vpvPath = VpvPath(path);
		const std::string hostBefore = FileText(path);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		VpvConfigEditorAccess::SelectPage(window, QStringLiteral("Scaling"));
		QCoreApplication::processEvents();
		require(window.findChildren<QComboBox*>(QStringLiteral("config.vprenderer.scaling.chroma_upscaler")).size() == 1,
			"more than one control is named as Bill's Chroma upscaler");
		auto* bills = control<QComboBox>(window, QStringLiteral("config.vprenderer.scaling.chroma_upscaler"));
		QStringList offered;
		for (int i = 0; i < bills->count(); ++i)
			if (!bills->itemData(i).toString().isEmpty()) offered << bills->itemData(i).toString();
		require(offered == QStringList({ "ewa_lanczossharp", "ewa_lanczos", "lanczos", "bicubic", "bilinear" }),
			("Bill's Chroma upscaler does not offer his five filters: " + offered.join(QStringLiteral(","))).toStdString().c_str());
		require(bills->currentData().toString() == QStringLiteral("lanczos"), "Bill's control does not show the stored filter");
		auto* vpv = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.scaling.chroma_upscaler.vpv"));
		require(vpv->currentData().toString() == QStringLiteral("lanczos"), "VP-V's list does not show the stored filter");
		const int catmull = vpv->findData(QStringLiteral("catmull_rom"));
		require(catmull >= 0, "VP-V's list lacks Catmull-Rom");
		vpv->setCurrentIndex(catmull);
		emit vpv->activated(catmull);
		QCoreApplication::processEvents();
		require(bills->currentData().toString() == QStringLiteral("lanczos"),
			"Stage C H3: editing VP-V chroma_upscaler must NOT mutate Bill's live chroma combo");
		for (int i = 0; i < bills->count(); ++i)
			require(!bills->itemData(i, Qt::UserRole + 41).toBool(),
				"Stage C H3: VP-V must NOT inject kVpvAddedRole items into Bill's chroma combo");
		saveVpv(dlg);
		QFile file(vpvPath);
		require(file.open(QIODevice::ReadOnly) && file.readAll().contains("chroma_upscaler: catmull_rom"),
			"VP-V's chroma choice not saved to vpv.cfg");
		require(FileText(path) == hostBefore,
			"Stage C H3: saving VP-V chroma choice must leave VideoProcessor.cfg byte-identical");
	}
	// CF-C DITHER (owner 2026-12-05 10:18): temporal_dither auto is the VP-V default "with a clear statement". The Config
	// says so on the auto item, the Auto radio's tip and the note, with the reason taken from TemporalDitherDefault::kReason
	// (the same text Ctrl+I shows). Negative control: a profile with libplacebo shows no auto statement in the note, and
	// the other choices keep their own texts.
	void testTemporalDitherAutoStatesTheVpvDefault()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir,
			"[vprenderer.Cinema]\nquality: high\n[vprenderer.Other]\ntemporal_dither: libplacebo\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		const QString statement = QStringLiteral("VP's temporal sigma-delta runs (") + QString::fromUtf8(TemporalDitherDefault::kReason) +
			QStringLiteral("). Choose libplacebo for libplacebo's dither.");
		auto* value = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.temporal_dither"));
		auto* autoRadio = control<QRadioButton>(dlg, QStringLiteral("config.vprenderer.temporal_dither.auto"));
		auto* lpRadio = control<QRadioButton>(dlg, QStringLiteral("config.vprenderer.temporal_dither.libplacebo"));
		auto* note = control<QLabel>(dlg, QStringLiteral("config.vprenderer.temporal_dither.note"));
		auto* list = control<QListWidget>(dlg, QStringLiteral("config.vprenderer.profiles"));

		const int autoIndex = value->findData(QStringLiteral("auto"));
		require(autoIndex >= 0, "the dither choice offers auto");
		require(value->itemText(autoIndex) == QStringLiteral("Auto (VP-V default: VP's sigma-delta)"),
			("the auto item does not state the VP-V default: " + S(value->itemText(autoIndex))).c_str());
		require(autoRadio->toolTip().contains(statement),
			("the Auto radio's tip does not state what runs and why: " + S(autoRadio->toolTip())).c_str());

		list->setCurrentRow(0);
		QCoreApplication::processEvents();
		require(autoRadio->isChecked(), "fixture: the unset profile shows Auto");
		require(note->text().contains(statement), ("the auto note does not state what runs and why: " + S(note->text())).c_str());

		// Negative control: the libplacebo profile's note carries no auto statement; the other choices keep their texts.
		list->setCurrentRow(1);
		QCoreApplication::processEvents();
		require(lpRadio->isChecked(), "fixture: the Other profile shows libplacebo");
		require(!note->text().contains(statement), "the auto statement is shown for a libplacebo profile");
		require(!lpRadio->toolTip().contains(statement), "the libplacebo tip carries the auto statement");
		require(value->itemText(value->findData(QStringLiteral("libplacebo"))) == QStringLiteral("libplacebo"),
			"the libplacebo item text changed");
		require(value->itemText(value->findData(QStringLiteral("sigma_delta"))) == QStringLiteral("VP's motion-aware dither (sigma-delta)"),
			"the sigma_delta item text changed");
	}

	// D4 (WAIVER-P8-05) + Stage C H3: Bill's Dithering control stays strictly his four choices on his window
	// (never mutated by VpvConfigDialog when VP-V values live in vpv.cfg), while a raw legacy VideoProcessor.cfg
	// with a retired/VP-V method still renders through Bill's own loader as "Saved legacy method" and nothing is written.
	void testBillsDitheringStaysHis()
	{
		for (const char* mode : { "ordered_lut", "error_diffusion_stucki", "blue_noise" })
		{
			QTemporaryDir dir;
			const std::string text = std::string("[general]\nrenderer: VP Renderer\n[vprenderer.scaling.Default]\ndithering: ") + mode + "\n";
			const QString path = WriteFixture(dir, text.c_str());
			const QString vpvPath = VpvPath(path);
			const std::string hostBefore = FileText(path);
			const std::string vpvBefore = FileText(vpvPath);
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			VpvConfigEditorAccess::SelectPage(window, QStringLiteral("Scaling"));
			QCoreApplication::processEvents();
			auto* bills = control<QComboBox>(window, QStringLiteral("config.vprenderer.scaling.dithering"));
			QStringList offered;
			// Offered = enabled items: his loader keeps a stored retired value as a disabled, hidden item.
			auto* model = qobject_cast<QStandardItemModel*>(bills->model());
			for (int i = 0; i < bills->count(); ++i)
				if (!bills->itemData(i).toString().isEmpty() && (!model || model->item(i)->isEnabled())) offered << bills->itemData(i).toString();
			require(offered == QStringList({ "blue_noise", "ordered_fixed", "white_noise", "off" }),
				(std::string("Bill's Dithering does not keep his four choices: ") + S(offered.join(QStringLiteral(",")))).c_str());
			auto* vpv = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.scaling.dithering.vpv"));
			require(vpv->currentData().toString() == QString::fromLatin1(mode), (std::string("VP-V's Dithering does not show the stored ") + mode).c_str());
			if (QString::fromLatin1(mode) == QStringLiteral("blue_noise"))
				require(bills->currentData().toString() == QStringLiteral("blue_noise"), "Bill's control does not show his own value");
			else
			{
				// Stage C H3: dithering is split into vpv.cfg; VpvConfigDialog must NOT mutate Bill's live combo via ShowOnBills.
				require(bills->currentData().toString() == QStringLiteral("blue_noise") && bills->placeholderText().isEmpty(),
					(std::string("Stage C H3: Bill's dithering combo must remain untouched when VP-V value lives in vpv.cfg: ") + mode).c_str());
			}
			for (int i = 0; i < bills->count(); ++i)
				require(!bills->itemData(i, Qt::UserRole + 41).toBool(),
					"Stage C H3: VP-V must NOT inject kVpvAddedRole items into Bill's dithering combo");
			require(control<QLabel>(dlg, QStringLiteral("vpv.output.dither.note"))->text().contains(QStringLiteral("legacy method")),
				"the VP-V dither card does not explain Bill's legacy-method display");
			require(FileText(path) == hostBefore && FileText(vpvPath) == vpvBefore, "opening Config wrote the files");
		}
		// Legacy single-file VideoProcessor.cfg control: when ordered_lut sits inside VideoProcessor.cfg itself,
		// Bill's own loader displays his "Saved legacy method" placeholder while VP-V's dialog reads ordered_lut.
		{
			QTemporaryDir dir;
			const QString path = WriteRawFixture(dir,
				"[general]\nrenderer: VP Renderer\n[vprenderer.scaling.Default]\ndithering: ordered_lut\n");
			const std::string hostBefore = FileText(path);
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			VpvConfigEditorAccess::SelectPage(window, QStringLiteral("Scaling"));
			QCoreApplication::processEvents();
			auto* bills = control<QComboBox>(window, QStringLiteral("config.vprenderer.scaling.dithering"));
			auto* vpv = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.scaling.dithering.vpv"));
			require(vpv->currentData().toString() == QStringLiteral("ordered_lut"),
				"legacy fallback: VP-V dithering combo must show ordered_lut from raw VideoProcessor.cfg");
			require(bills->currentIndex() < 0 && bills->placeholderText().startsWith(QStringLiteral("Saved legacy method")),
				"Bill's own loader must still show 'Saved legacy method' for legacy ordered_lut in VideoProcessor.cfg");
			require(FileText(path) == hostBefore, "opening legacy single-file Config must not write VideoProcessor.cfg");
		}
	}
	// Audit P8-2 + Stage C H3: the Profile use card is on the VP-V page (System) and its picker follows Bill's
	// Queue list strictly ONE-WAY read-only (never mutating Bill's list/widgets); Bill's and VP-V's chroma and
	// dithering combos and Resets are completely decoupled with zero kVpvAddedRole injection onto Bill's widgets.
	void testProfileUseAndSyncDirections()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir, "[general]\nrenderer: VP Renderer\n[queue.Normal]\nqueue_size: 32\ntarget_frames: 3\n"
			"[queue.Game]\nqueue_size: 2\ntarget_frames: 1\n[vprenderer.scaling.Default]\nchroma_upscaler: lanczos\ndithering: off\n"
			"[vprenderer.scaling.Named]\nchroma_upscaler: bicubic\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		auto* section = control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("section")));
		auto* card = control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("system.card.profile_rules")));
		require(section->isAncestorOf(card), "the queue Profile use card is not on the VP-V page");
		require(section->isAncestorOf(control<QWidget>(dlg, QStringLiteral("config.queue.rate_rule"))), "the queue rate rule is not on the VP-V page");
		auto* picker = control<QComboBox>(dlg, Vpv::ObjectName(QStringLiteral("both.queue.profile")));
		auto* queues = control<QListWidget>(window, QStringLiteral("config.queue.profiles"));
		require(picker->count() == queues->count() && picker->count() == 2, "the picker does not list Bill's queue profiles");
		queues->setCurrentRow(1);
		QCoreApplication::processEvents();
		require(picker->currentIndex() == 1, "the picker does not follow Bill's queue list (read-only mirror)");
		picker->setCurrentIndex(0);
		emit picker->activated(0);
		QCoreApplication::processEvents();
		require(picker->currentIndex() == 0, "the picker did not select row 0 inside VpvConfigDialog");
		require(queues->currentRow() == 1,
			"Stage C H3: selecting in VpvConfigDialog's picker must NOT mutate Bill's queue profile list");

		VpvConfigEditorAccess::SelectPage(window, QStringLiteral("Scaling"));
		QCoreApplication::processEvents();
		auto* bills = control<QComboBox>(window, QStringLiteral("config.vprenderer.scaling.chroma_upscaler"));
		auto* vpv = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.scaling.chroma_upscaler.vpv"));
		const int bicubic = bills->findData(QStringLiteral("bicubic"));
		bills->setCurrentIndex(bicubic);
		emit bills->activated(bicubic);
		QCoreApplication::processEvents();
		require(vpv->currentData().toString() == QStringLiteral("lanczos"),
			"Stage C H3: Bill's chroma edit must stay decoupled from VP-V's dialog combo");
		vpv->setCurrentIndex(vpv->findData(QStringLiteral("catmull_rom")));
		QCoreApplication::processEvents();
		require(vpv->currentData().toString() == QStringLiteral("catmull_rom"),
			"VP-V's chroma combo did not accept catmull_rom");
		require(bills->currentData().toString() == QStringLiteral("bicubic"),
			"Stage C H3: VP-V's chroma edit must NOT mutate Bill's live chroma combo");
		auto* vpvReset = control<QPushButton>(dlg, QStringLiteral("config.vprenderer.scaling.chroma_upscaler.vpv.reset_override"));
		require(vpvReset->isEnabled(), "VP-V's chroma Reset is not enabled after an edit");
		vpvReset->click();
		QCoreApplication::processEvents();
		require(vpv->currentData().toString().compare(QStringLiteral("AUTO"), Qt::CaseInsensitive) == 0,
			"VP-V's chroma Reset did not restore VP-V's Auto default");
		require(bills->currentData().toString() == QStringLiteral("bicubic"),
			"Stage C H3: VP-V's chroma Reset must NOT mutate Bill's live chroma combo");
		for (int i = 0; i < bills->count(); ++i)
			require(!bills->itemData(i, Qt::UserRole + 41).toBool(),
				"Stage C H3: zero kVpvAddedRole items may ever be injected into Bill's chroma list");

		auto* billsDither = control<QComboBox>(window, QStringLiteral("config.vprenderer.scaling.dithering"));
		auto* vpvDither = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.scaling.dithering.vpv"));
		const int automatic = vpvDither->findData(QStringLiteral("AUTO"));
		require(automatic >= 0, "VP-V's dither list lacks Auto");
		vpvDither->setCurrentIndex(automatic);
		emit vpvDither->activated(automatic);
		QCoreApplication::processEvents();
		require(billsDither->currentData().toString() == QStringLiteral("off"),
			"Stage C H3: editing VP-V's dithering to Auto must NOT mutate Bill's live dithering combo");
		auto* billsReset = control<QPushButton>(window, QStringLiteral("config.vprenderer.scaling.dithering.reset_override"));
		require(billsReset->isEnabled(), "Bill's Dithering Reset is not enabled for a set value");
		billsReset->click();
		QCoreApplication::processEvents();
		require(billsDither->currentIndex() >= 0, "Bill's Dithering Reset left no value");
		require(vpvDither->currentData().toString().compare(QStringLiteral("AUTO"), Qt::CaseInsensitive) == 0,
			"Stage C H3: Bill's Dithering Reset must stay decoupled from VP-V's dithering combo");
	}
	// Row c (RESTORED-CFG-04, WAIVER-C-1): VP-V's queue rows sit on the VP-V card "Queue target and low latency",
	// bound to the queue profile selected on Bill's list; Bill's Queue form is his a591ad3b form again. VP-V's
	// look-ahead (.vpv) shows an absent key, a stored -1 or "auto" as Auto while Bill's 0..8 control shows 0 the
	// way his loader does, and opening writes nothing. (A stored -1 / "auto" is outside Bill's queue schema, 0..8,
	// so Apply refuses such a file before and after row c; Auto is saved as an absent key.) Opening and saving
	// untouched keeps every stored value (Bill's displayed 0 is never written back); the two controls follow each
	// other both ways; an explicit 0 shows the notice.
	// SID r2 + Unit 2 (Phase 1): source_geometry_detect lives on Scaling > Advanced > Re-base timing as a mode
	// dropdown (vpv.scaling.source_geometry_detect.mode) plus a conditional custom IDs QLineEdit
	// (vpv.scaling.source_geometry_detect, rule 32: no row on Bill's pages).
	void testSourceGeometryDetectRowOnRebaseCard()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir, "[vprenderer]\nsdr_target_nits: 100\n"
			"[vprenderer.Main]\nsource_geometry_detect: conventional\n"
			"[vprenderer.Cinema]\nquality: high\n");
		const QString vpv = VpvPath(path);
		const QString name = Vpv::ObjectName(QStringLiteral("scaling.source_geometry_detect"));
		const QString modeName = Vpv::ObjectName(QStringLiteral("scaling.source_geometry_detect.mode"));
		{
			ConfigEditorWindow window(path, 0, true);
			(void)openVpv(window);
			auto* card = control<QWidget>(window, Vpv::ObjectName(QStringLiteral("scaling.card.rebase_timing.body")));
			auto* scalingMain = control<QWidget>(window, Vpv::ObjectName(QStringLiteral("scaling.main")));
			auto* scalingAdv = control<QWidget>(window, Vpv::ObjectName(QStringLiteral("scaling.advanced")));
			auto* mode = control<QComboBox>(window, modeName);
			auto* edit = control<QLineEdit>(window, name);
			require(window.findChildren<QLineEdit*>(name).size() == 1, "the source_geometry_detect custom edit is not there exactly once");
			require(scalingAdv->isAncestorOf(card) && card->isAncestorOf(mode) && card->isAncestorOf(edit),
				"source_geometry_detect mode + custom edit must sit on Scaling > Advanced > Re-base timing");
			require(!scalingMain->isAncestorOf(mode) && !scalingMain->isAncestorOf(edit),
				"source_geometry_detect must not sit on Scaling > Main");
			require(window.findChild<QWidget*>(QStringLiteral("config.vprenderer.source_geometry_detect")) == nullptr,
				"a source_geometry_detect row is on Bill's Rendering page");
			const int conventionalIdx = mode->findData(QStringLiteral("conventional"));
			const int customIdx = mode->findData(QStringLiteral("custom"));
			const int unsetIdx = mode->findData(QString());
			const int allIdx = mode->findData(QStringLiteral("all"));
			require(conventionalIdx >= 0 && customIdx >= 0 && (unsetIdx >= 0 || allIdx >= 0),
				"source_geometry_detect mode combo must offer default/all, conventional, and custom");
			auto* profile = control<QComboBox>(window, Vpv::ObjectName("profile"));
			profile->setCurrentIndex(profile->findData(QStringLiteral("vprenderer.Main")));
			QCoreApplication::processEvents();
			require(mode->currentData().toString() == QStringLiteral("conventional") && edit->isHidden(),
				"conventional profile selects conventional mode and hides custom edit");
			profile->setCurrentIndex(profile->findData(QStringLiteral("vprenderer.Cinema")));
			QCoreApplication::processEvents();
			require((mode->currentData().toString().isEmpty() || mode->currentData().toString() == QStringLiteral("all")) && edit->isHidden(),
				"unset profile selects default/all mode and hides custom edit");
			mode->setCurrentIndex(customIdx);
			QCoreApplication::processEvents();
			require(!edit->isHidden() && edit->isEnabled(), "custom mode shows and enables the custom IDs edit");
			edit->setText(QStringLiteral("hdv_1440x1080, 1920x1080"));
			emit edit->editingFinished();
			QCoreApplication::processEvents();
			profile->setCurrentIndex(profile->findData(QStringLiteral("vprenderer.Main")));
			QCoreApplication::processEvents();
			mode->setCurrentIndex(unsetIdx >= 0 ? unsetIdx : allIdx);
			QCoreApplication::processEvents();
			require(edit->isHidden(), "switching back to default/all hides the custom IDs edit");
			save(window);
		}
		ConfigFile config;
		require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "reload vpv.cfg");
		std::string v;
		require(config.TryGetString("vprenderer.cinema", "source_geometry_detect", v) && v == "hdv_1440x1080, 1920x1080",
			("the row does not save the picked profile's key\n" + FileText(vpv)).c_str());
		require(!config.TryGetString("vprenderer.main", "source_geometry_detect", v), "resetting mode to default/all does not remove the key");
		require(!config.TryGetString("vprenderer", "source_geometry_detect", v), "the row wrote the base section");
		requireVpReads(path);
		{
			ConfigEditorWindow window(path, 0, true);
			(void)openVpv(window);
			auto* profile = control<QComboBox>(window, Vpv::ObjectName("profile"));
			profile->setCurrentIndex(profile->findData(QStringLiteral("vprenderer.Cinema")));
			QCoreApplication::processEvents();
			auto* mode = control<QComboBox>(window, modeName);
			auto* edit = control<QLineEdit>(window, name);
			require(mode->currentData().toString() == QStringLiteral("custom") && !edit->isHidden() &&
				edit->text() == QStringLiteral("hdv_1440x1080, 1920x1080"),
				"saved custom source_geometry_detect value does not reopen in custom mode");
		}

		// HIGH #3 regression: named profile inheriting source_geometry_detect=conventional from [vprenderer]
		// must stay on "all" (index 0, zero bounce back to "conventional") and save explicit source_geometry_detect: all.
		{
			QTemporaryDir dir2;
			const QString inheritPath = WriteFixture(dir2,
				"[vprenderer]\nsdr_target_nits: 100\nsource_geometry_detect: conventional\n"
				"[vprenderer.Cinema]\nquality: high\n");
			const QString inheritVpv = VpvPath(inheritPath);
			{
				ConfigEditorWindow window(inheritPath, 0, true);
				(void)openVpv(window);
				auto* profile = control<QComboBox>(window, Vpv::ObjectName("profile"));
				auto* mode = control<QComboBox>(window, modeName);
				auto* edit = control<QLineEdit>(window, name);
				const int cinemaIdx = profile->findData(QStringLiteral("vprenderer.Cinema"));
				require(cinemaIdx >= 0, "HIGH #3: Cinema profile missing from profile picker");
				profile->setCurrentIndex(cinemaIdx);
				QCoreApplication::processEvents();
				// Negative control: Cinema initially inherits "conventional" from [vprenderer].
				require(mode->currentData().toString() == QStringLiteral("conventional") && edit->isHidden(),
					("HIGH #3 negative control: Cinema must initially inherit 'conventional', got '" +
						S(mode->currentData().toString()) + "'").c_str());

				const int allIdx = mode->findData(QStringLiteral("all"));
				require(allIdx == 0, "HIGH #3: 'all' must be index 0 on vpv.scaling.source_geometry_detect.mode");
				mode->setCurrentIndex(allIdx);
				QCoreApplication::processEvents();
				require(mode->currentIndex() == 0 && mode->currentData().toString() == QStringLiteral("all") && edit->isHidden(),
					("HIGH #3: switching Cinema from inherited 'conventional' to 'all' bounced back to index " +
						std::to_string(mode->currentIndex()) + " ('" + S(mode->currentData().toString()) + "')").c_str());
				save(window);
			}
			ConfigFile reloaded;
			std::string v2;
			require(reloaded.Load(inheritVpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "HIGH #3: reload saved inherited-conventional vpv.cfg");
			require(reloaded.TryGetString("vprenderer.cinema", "source_geometry_detect", v2) &&
				Vpv::SameValue(v2, "all"),
				("HIGH #3: saved [vprenderer.Cinema] must explicitly write 'source_geometry_detect: all', got '" +
					v2 + "'\n" + FileText(inheritVpv)).c_str());
			require(reloaded.TryGetString(DefaultProfile(inheritPath), "source_geometry_detect", v2) &&
				Vpv::SameValue(v2, "conventional"),
				"HIGH #3: base [vprenderer] must keep 'source_geometry_detect: conventional'");
			requireVpReads(inheritPath);
		}
	}

	// GEM-032 / GEM-049 (Gemini's tests): on the Original pathway the By frames / By time choice is off with Target
	// delay, and a click on it writes nothing to target_latency_ms; on the VP-V pathway it stays live.
	void testQueueTargetModeOffInOriginal()
	{
		const char* text = "[general]\nrenderer: VP Renderer\n[queue.Normal]\nqueue_size: 32\ntarget_frames: 4\n";
		const auto modeButtons = [](QWidget& root) {
			return std::make_pair(control<QRadioButton>(root, QStringLiteral("config.queue.target_mode.frames")),
				control<QRadioButton>(root, QStringLiteral("config.queue.target_mode.time")));
		};
		{
			// Opened on the Original pathway.
			QTemporaryDir dir;
			const QString path = WriteFixture(dir, (std::string(text) + "[vpv]\npipeline_original_pathway: on\n").c_str());
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QCoreApplication::processEvents();
			auto* latency = control<QSpinBox>(dlg, QStringLiteral("config.queue.target_latency_ms"));
			const auto buttons = modeButtons(dlg);
			require(!control<QWidget>(dlg, QStringLiteral("config.queue.target_mode"))->isEnabled() &&
				!buttons.first->isEnabled() && !buttons.second->isEnabled(), "By frames / By time is live on the Original pathway");
			require(!latency->isEnabled(), "Target delay is live on the Original pathway");
			const int before = latency->value();
			buttons.second->click();
			QCoreApplication::processEvents();
			require(latency->value() == before, "a By time click on the Original pathway changed target_latency_ms");
		}
		{
			// Opened on the VP-V pathway, then switched to the Original pathway on the page.
			QTemporaryDir dir;
			const QString path = WriteFixture(dir, text);
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QCoreApplication::processEvents();
			const auto buttons = modeButtons(dlg);
			require(buttons.first->isEnabled() && buttons.second->isEnabled(), "By frames / By time is not live on the VP-V pathway");
			control<QComboBox>(dlg, Vpv::ObjectName("pathway"))->setCurrentIndex(1);
			QCoreApplication::processEvents();
			require(!buttons.first->isEnabled() && !buttons.second->isEnabled(), "switching to the Original pathway leaves By frames / By time live");
			auto* latency = control<QSpinBox>(dlg, QStringLiteral("config.queue.target_latency_ms"));
			const int before = latency->value();
			buttons.second->click();
			QCoreApplication::processEvents();
			require(latency->value() == before, "a By time click after switching to the Original pathway changed target_latency_ms");
		}
	}

	// GEM-031 (VpvSetBy.h): on the Original pathway chroma_upscaler reads "Set by the Original pathway" only when the
	// override applies (unset or a VP-only value); a saved one of Bill's five filters is the profile's own value.
	void testSetByChromaOnOriginal()
	{
		Vpv::SetByQuery q;
		q.originalPathway = true;
		q.key = "chroma_upscaler";
		q.builtInDefault = "auto";
		Vpv::SetByResult r = Vpv::SetBy(q);
		require(r.source == Vpv::ValueSource::OriginalPathway && r.text.find(": Bicubic") != std::string::npos, ("unset chroma: " + r.text).c_str());
		for (const char* vp : { "catmull_rom", "upscaler", "auto" })
		{
			q.ownValue = vp;
			r = Vpv::SetBy(q);
			require(r.source == Vpv::ValueSource::OriginalPathway, (std::string("VP-only chroma ") + vp + ": " + r.text).c_str());
		}
		for (const char* bill : { "ewa_lanczossharp", "ewa_lanczos", "lanczos", "bicubic", "bilinear" })
		{
			q.ownValue = bill;
			r = Vpv::SetBy(q);
			require(r.source == Vpv::ValueSource::ThisProfile, (std::string("Bill's chroma ") + bill + ": " + r.text).c_str());
		}
		q.ownValue.clear();
		q.defaultProfileOnScreen = false;
		q.inheritedValue = "lanczos";
		r = Vpv::SetBy(q);
		require(r.source == Vpv::ValueSource::DefaultProfile, ("inherited Bill chroma: " + r.text).c_str());
		q.originalPathway = false;
		q.inheritedValue.clear();
		q.ownValue = "catmull_rom";
		q.defaultProfileOnScreen = true;
		r = Vpv::SetBy(q);
		require(r.source == Vpv::ValueSource::ThisProfile, ("VP-V pathway chroma: " + r.text).c_str());
	}

	void testQueueRowsOnTheVpvCard()
	{
		const auto readFile = [](const QString& path) { QFile file(path); return file.open(QIODevice::ReadOnly) ? file.readAll().replace("\r\n", "\n") : QByteArray(); };
		const auto selectQueue = [](QListWidget* queues, const QString& name)
		{
			for (int row = 0; row < queues->count(); ++row)
				if (queues->item(row)->data(Qt::UserRole).toString().compare(name, Qt::CaseInsensitive) == 0)
				{
					queues->setCurrentRow(row);
					QCoreApplication::processEvents();
					return true;
				}
			return false;
		};
		{
			QTemporaryDir dir;
			const char* text = "[general]\nrenderer: VP Renderer\n[queue.Normal]\nqueue_size: 32\ntarget_frames: 4\n"
				"[queue.Minus]\nqueue_size: 16\nactive_picture_lookahead_frames: -1\n"
				"[queue.Word]\nqueue_size: 16\nactive_picture_lookahead_frames: auto\n"
				"[queue.Three]\nqueue_size: 16\nactive_picture_lookahead_frames: 3\n";
			const QString path = WriteFixture(dir, text);
			const QString vpvPath = VpvPath(path);
			const QByteArray hostBefore = readFile(path);
			const QByteArray vpvBefore = readFile(vpvPath);
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			auto* section = control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("section")));
			// GEM-049: the card is on the Input unit (off on the Original pathway), not "On both pathways".
			auto* card = control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("input.card.queue_target")));
			require(section->isAncestorOf(card), "the queue target card is not on the VP-V page");
			require(dlg.findChildren<QWidget*>(Vpv::ObjectName(QStringLiteral("both.card.queue_target"))).isEmpty(),
				"the queue target card is still under On both pathways");
			for (const char* name : { "config.queue.low_latency_path", "config.queue.target_latency_ms", "config.queue.target_latency_note",
					"config.queue.target_mode", "config.queue.target_lookahead_note", "config.queue.active_picture_lookahead_frames.vpv",
					"config.queue.active_picture_lookahead_notice" })
			{
				require(dlg.findChildren<QWidget*>(QString::fromLatin1(name)).size() == 1, (std::string("not there exactly once: ") + name).c_str());
				require(card->isAncestorOf(control<QWidget>(dlg, QString::fromLatin1(name))), (std::string("not on the VP-V queue card: ") + name).c_str());
			}
			auto* bills = control<QSpinBox>(window, QStringLiteral("config.queue.active_picture_lookahead_frames"));
			auto* vpv = control<QSpinBox>(dlg, QStringLiteral("config.queue.active_picture_lookahead_frames.vpv"));
			require(!card->isAncestorOf(bills) && !card->isAncestorOf(control<QSpinBox>(window, QStringLiteral("config.queue.target_frames"))),
				"Bill's look-ahead or Target frames left his Queue page");
			require(bills->minimum() == 0 && bills->maximum() == 8 && bills->specialValueText().isEmpty(),
				"Bill's look-ahead is not his plain 0..8 control");
			require(vpv->minimum() == -1 && vpv->maximum() == 8 && vpv->specialValueText() == QStringLiteral("Auto"), "VP-V's look-ahead has no Auto");
			auto* queues = control<QListWidget>(window, QStringLiteral("config.queue.profiles"));
			auto* picker = control<QComboBox>(dlg, QStringLiteral("vpv.both.queue_target.profile"));
			auto* notice = control<QLabel>(dlg, QStringLiteral("config.queue.active_picture_lookahead_notice"));
			for (const char* name : { "queue.normal", "queue.minus", "queue.word" })
			{
				require(selectQueue(queues, QString::fromLatin1(name)), (std::string("profile missing: ") + name).c_str());
				require(picker->currentIndex() == queues->currentRow(), (std::string("the card's picker does not follow Bill's list: ") + name).c_str());
				require(vpv->value() == -1 && vpv->text() == QStringLiteral("Auto"), (std::string("VP-V's look-ahead does not show Auto: ") + name).c_str());
				require(bills->value() == 0, (std::string("Bill's control does not show Auto as his 0: ") + name).c_str());
				require(!notice->isVisibleTo(card), "the explicit-0 notice shows for Auto");
			}
			// Stage C B2/H3 single-authority: vpv.cfg exists on disk (from queue.Minus/queue.Word) and does NOT set
			// active_picture_lookahead_frames for queue.Three, so VP-V's spinbox stays Auto (-1) while Bill's shows 3.
			require(selectQueue(queues, QStringLiteral("queue.three")) && vpv->value() == -1 && bills->value() == 3,
				"Stage C B2/H3: when vpv.cfg exists without queue.Three lookahead, VP-V stays Auto (-1) and Bill keeps 3");
			require(readFile(path) == hostBefore && readFile(vpvPath) == vpvBefore, "opening Config wrote the files");
		}
		{
			// Positive control: when vpv.cfg explicitly sets [queue.Three] active_picture_lookahead_frames: 3,
			// VP-V's spinbox loads 3 cleanly from vpv.cfg alongside Bill's 3.
			QTemporaryDir dirVpvThree;
			const QString path3 = WriteRawFixture(dirVpvThree,
				"[general]\nrenderer: VP Renderer\n[queue.Normal]\nqueue_size: 32\ntarget_frames: 4\n"
				"[queue.Three]\nqueue_size: 16\nactive_picture_lookahead_frames: 3\n");
			{
				QFile vf(VpvPath(path3));
				require(vf.open(QIODevice::WriteOnly | QIODevice::Truncate), "write vpv.cfg for queue.Three");
				vf.write("[queue.Three]\nactive_picture_lookahead_frames: 3\n");
			}
			ConfigEditorWindow window3(path3, 0, true);
			QDialog& dlg3 = openVpv(window3);
			auto* queues3 = control<QListWidget>(window3, QStringLiteral("config.queue.profiles"));
			auto* bills3 = control<QSpinBox>(window3, QStringLiteral("config.queue.active_picture_lookahead_frames"));
			auto* vpv3 = control<QSpinBox>(dlg3, QStringLiteral("config.queue.active_picture_lookahead_frames.vpv"));
			require(selectQueue(queues3, QStringLiteral("queue.three")) && vpv3->value() == 3 && bills3->value() == 3,
				"explicit active_picture_lookahead_frames: 3 in vpv.cfg must show 3 on VP-V's spinbox");
		}
		QTemporaryDir dir;
		const char* text = "[general]\nrenderer: VP Renderer\n[queue.Normal]\nqueue_size: 32\ntarget_frames: 4\n"
			"[queue.Zero]\nqueue_size: 16\nactive_picture_lookahead_frames: 0\n"
			"[queue.Three]\nqueue_size: 16\nactive_picture_lookahead_frames: 3\n";
		const QString path = WriteFixture(dir, text);
		const QString vpvPath = VpvPath(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			auto* card = control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("input.card.queue_target")));
			auto* queues = control<QListWidget>(window, QStringLiteral("config.queue.profiles"));
			auto* vpv = control<QSpinBox>(dlg, QStringLiteral("config.queue.active_picture_lookahead_frames.vpv"));
			auto* notice = control<QLabel>(dlg, QStringLiteral("config.queue.active_picture_lookahead_notice"));
			require(selectQueue(queues, QStringLiteral("queue.zero")) && vpv->value() == 0 && notice->isVisibleTo(card),
				"an explicit 0 does not show 0 and the notice on VP-V's control");
			require(selectQueue(queues, QStringLiteral("queue.normal")) && vpv->value() == -1 && !notice->isVisibleTo(card),
				"Auto after an explicit 0 keeps the notice");
			saveBill(window);
			saveVpv(dlg);
			const QByteArray saved = readFile(path);
			for (const char* part : { "[queue.Normal]\nqueue_size: 32\ntarget_frames: 4\n", "[queue.Zero]\nqueue_size: 16\nactive_picture_lookahead_frames: 0\n",
					"[queue.Three]\nqueue_size: 16\nactive_picture_lookahead_frames: 3\n" })
				require(saved.contains(part), (std::string("saving untouched changed a queue profile: ") + part + " in " + saved.toStdString()).c_str());
			require(saved.count("active_picture_lookahead_frames") == 2, "saving untouched wrote Bill's displayed 0 for the Auto profile");
		}
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			auto* bills = control<QSpinBox>(window, QStringLiteral("config.queue.active_picture_lookahead_frames"));
			auto* vpv = control<QSpinBox>(dlg, QStringLiteral("config.queue.active_picture_lookahead_frames.vpv"));
			require(selectQueue(control<QListWidget>(window, QStringLiteral("config.queue.profiles")), QStringLiteral("queue.three")), "Three missing");
			// Stage C H3: vpv.cfg does not exist yet on disk, so first-run fallback shows Bill's 3 on VP-V's spinbox;
			// once open, Bill's lookahead spinbox and VP-V's detached lookahead spinbox are completely decoupled.
			require(bills->value() == 3 && vpv->value() == 3,
				"first-run fallback without vpv.cfg must show Bill's 3 on both spinboxes");
			bills->setValue(5);
			QCoreApplication::processEvents();
			require(bills->value() == 5 && vpv->value() == 3,
				"Stage C H3: editing Bill's look-ahead must NOT mutate VP-V's spinbox");
			vpv->setValue(2);
			QCoreApplication::processEvents();
			require(vpv->value() == 2 && bills->value() == 5,
				"Stage C H3: editing VP-V's look-ahead must NOT mutate Bill's spinbox");
			vpv->setValue(-1);
			QCoreApplication::processEvents();
			require(bills->value() == 5 && vpv->value() == -1,
				"Stage C H3: setting VP-V's look-ahead to Auto must NOT mutate Bill's spinbox");
			// F72: a buffering preset keeps VP-V's look-ahead Auto (key removed) and leaves target_latency_ms as it was.
			vpv->setValue(4);
			QCoreApplication::processEvents();
			auto* delaySpin = control<QSpinBox>(dlg, QStringLiteral("config.queue.target_latency_ms"));
			const int delayBeforePreset = delaySpin->value();
			auto* policy = control<QComboBox>(window, QStringLiteral("config.queue.policy_preset"));
			policy->setCurrentIndex(policy->findData(QStringLiteral("reliable")));
			QCoreApplication::processEvents();
			require(vpv->value() == -1 && bills->value() == 0 && delaySpin->value() == delayBeforePreset,
				"a preset must keep look-ahead Auto and leave the queue's target delay as it was");
			saveVpv(dlg);
			const QByteArray savedVpv = readFile(vpvPath);
			// F72 + F106: [queue.Three] must have active_picture_lookahead_frames removed (Auto) and must NOT
			// write target_latency_ms: 0, while [queue.Zero] preserves its explicit 0 from first-save migration.
			const int threePos = savedVpv.indexOf("[queue.Three]");
			require(threePos >= 0,
				(std::string("[queue.Three] section missing in vpv.cfg: ") + savedVpv.toStdString()).c_str());
			const QByteArray threeSection = savedVpv.mid(threePos);
			require(!threeSection.contains("active_picture_lookahead_frames") && !savedVpv.contains("target_latency_ms: 0"),
				(std::string("VP-V's Auto did not remove the key on [queue.Three] or preset cleared target_latency_ms in vpv.cfg: ") + savedVpv.toStdString()).c_str());
			const QByteArray savedHost = readFile(path);
			require(savedHost.contains("[queue.Zero]\nqueue_size: 16\nactive_picture_lookahead_frames: 0\n"),
				(std::string("Another profile's value changed in VideoProcessor.cfg: ") + savedHost.toStdString()).c_str());
		}
	}

	// P9 row a: the VP-only load-time migrations (editor/Migrations.h) moved out of ConfigEditorWindow.cpp byte for
	// byte. This opens one old-style file that needs four of them and checks the saved result: the old renderer name,
	// queue ownership folded into the first queue profile, the calibration LUT path separators, and the input policy
	// keys moved to their new section.
	void testLoadMigrationsMoved()
	{
		QTemporaryDir dir;
		const char* text = "[general]\nrenderer: VideoProcessor Renderer (Alpha)\n[queue_recovery]\nreset_after_render_restart_seconds: 7\n"
			"[queue.Normal]\nqueue_size: 32\n[vprenderer]\nvideo_conversion: auto\n"
			"[vprenderer.color.Default]\ncalibration_lut_bt709: C:\\luts\\a.cube\n";
		const QString path = WriteRawFixture(dir, text);
		{
			ConfigEditorWindow window(path, 0, true);
			VpvConfigEditorAccess::MigrateLegacyQueueOwnership(window);
			VpvConfigEditorAccess::MigrateProfileValueNormalisations(window);
			saveBill(window);
		}
		QFile file(path);
		require(file.open(QIODevice::ReadOnly), "cannot read the migrated file");
		const QByteArray saved = file.readAll().replace("\r\n", "\n");
		require(!saved.contains("VideoProcessor Renderer (Alpha)") && saved.contains("renderer: VP Renderer\n"),
			(std::string("the old renderer name was not migrated: ") + saved.toStdString()).c_str());
		const int queueAt = saved.indexOf("[queue.Normal]");
		const int movedAt = saved.indexOf("reset_after_render_restart_seconds: 7");
		require(queueAt >= 0 && movedAt > queueAt && saved.count("reset_after_render_restart_seconds") == 1,
			(std::string("the legacy queue key did not move into the first queue profile: ") + saved.toStdString()).c_str());
		require(saved.contains("calibration_lut_bt709: C:/luts/a.cube"),
			(std::string("the calibration LUT path kept backslashes: ") + saved.toStdString()).c_str());
		const int inputAt = saved.indexOf("[vprenderer.input_processing]");
		require(inputAt >= 0 && saved.indexOf("video_conversion: auto") > inputAt,
			(std::string("the input policy key did not move to [vprenderer.input_processing]: ") + saved.toStdString()).c_str());
	}

	// migrateRefreshKeys (moved to editor/Migrations.h) rewrites a saved integer refresh key that stands for a 1000/1001
	// rate (59 -> 59.94, 23 -> 23.976) in [ppm_correction] and [display_refresh_rate_override], leaves a whole rate
	// (60) alone, and drops the old key when its migrated spelling is already there (the explicit entry wins).
	void testRefreshKeyMigrationMoved()
	{
		QTemporaryDir dir;
		const char* text = "[general]\nrenderer: VP Renderer\n[ppm_correction]\n59: 12\n60: 3\n"
			"[display_refresh_rate_override]\n23: 24\n29: 30\n29.97: 31\n";
		const QString path = WriteRawFixture(dir, text);
		{
			ConfigEditorWindow window(path, 0, true);
			VpvConfigEditorAccess::MigrateRefreshKeys(window);
			saveBill(window);
		}
		QFile file(path);
		require(file.open(QIODevice::ReadOnly), "cannot read the migrated file");
		const QByteArray saved = file.readAll().replace("\r\n", "\n");
		const std::string shown = std::string(": ") + saved.toStdString();
		require(saved.contains("59.94: 12") && !saved.contains("\n59: "),
			("the ppm_correction key 59 was not rewritten as 59.94" + shown).c_str());
		require(saved.contains("\n60: 3"), ("the whole-rate key 60 was changed" + shown).c_str());
		require(saved.contains("23.976: 24") && !saved.contains("\n23: "),
			("the override key 23 was not rewritten as 23.976" + shown).c_str());
		require(saved.contains("29.97: 31") && !saved.contains("\n29: "),
			("the old key 29 was not dropped in favour of the explicit 29.97" + shown).c_str());
	}

	// Batch B (lead18 plan-motion-engine-switch.md (c) + Q3; WAIVER-B1-ENGINE-03, an addition): the motion engine is one switch
	// (vector_demand). Off greys the de-judder amount and the hiccup repair switches in place with "Used only when the motion engine
	// is on."; on frees them. The defaults (engine on) leave them usable (testMastersAndFit's motion_preset_box check).
	void testMotionEngineOffGreysDejudderAndHiccup()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		auto* engine = control<QComboBox>(dlg, Vpv::ObjectName("motion.vector_demand"));
		auto* amount = control<QWidget>(dlg, QStringLiteral("config.vprenderer.motion_preset_box"));
		auto* hiccup = control<QComboBox>(dlg, Vpv::ObjectName("motion.interpolation_fill_gaps"));
		require(amount->isEnabled(), "engine on (default): the de-judder amount is usable");
		require(hiccup->isEnabled(), "engine on (default): hiccup repair is usable");
		const int off = engine->findData(QStringLiteral("off"));
		require(off >= 0, "the Motion engine switch offers off");
		engine->setCurrentIndex(off);
		QCoreApplication::processEvents();
		const QString why = QStringLiteral("Used only when the motion engine is on");
		require(!amount->isEnabled() && amount->toolTip().startsWith(why),
			("engine off greys the de-judder amount and says why: " + amount->toolTip().toStdString()).c_str());
		require(!hiccup->isEnabled() && hiccup->toolTip().startsWith(why),
			("engine off greys hiccup repair and says why: " + hiccup->toolTip().toStdString()).c_str());
		const int on = engine->findData(QStringLiteral("on"));
		require(on >= 0, "the Motion engine switch offers on");
		engine->setCurrentIndex(on);
		QCoreApplication::processEvents();
		require(amount->isEnabled() && hiccup->isEnabled(), "engine on again frees both");
	}

	// W4 profile-defaults-parity (GEM-033, 042, 043): automated parity across VpvRenderer::Fields{},
	// VpvSchemaKeys.h, VpvRenderingDefaults.h, and VpvTierTable.generated.h, plus intent_black unset button.
	void testProfileDefaultsParity()
	{
		// 1. Key membership in IsVpvOnlyKey / IsVpvChoiceKey (sorted binary search).
		require(Vpv::IsVpvOnlyKey(QStringLiteral("chroma_upscale_vp")), "chroma_upscale_vp in IsVpvOnlyKey");
		// CF-C AMBIENT: ambient_adapt (retired) left this list with its Config row.
		for (const char* k : { "chroma_upscale_vp", "intent_black", "intent_display",
			"intent_motion", "sdr_contrast_recovery", "source_resolution_frame_bound",
			"latency_mode", "td_games_mode", "grain_separation", "grain_sep_repeat_gate",
			"output_depth", "hdr10_plus", "td_lookahead_frames", "fast_objects" })
		{
			require(Vpv::IsVpvOnlyKey(QString::fromLatin1(k)),
				(std::string("missing from IsVpvOnlyKey: ") + k).c_str());
			require(Vpv::IsVpvChoiceKey(QString::fromLatin1(k)),
				(std::string("missing from IsVpvChoiceKey: ") + k).c_str());
		}

		// 2. Choice defaults match VpvRenderer::Fields{} and pass VpvSchemaKeys validation (S5-M4: covers all default-OFF VP-V switches too).
		const VpvRenderer::Fields fields{};
		const Vpv::Skeleton::Settings skelDefaults{};
		Vpv::Skeleton::Settings origSkel{};
		origSkel.originalPathway = true;
		const Vpv::Camera::CameraSettings camDefaults{};
		const Vpv::Camera::CameraSettings camAllOff = Vpv::Camera::CameraSettings::AllOff();
		require(skelDefaults.lane.mode == VpSkeleton::LaneSettings::Mode::Off && !skelDefaults.LaneWanted() &&
			!origSkel.LaneWanted() &&
			skelDefaults.camera == Vpv::Skeleton::CameraLinkMode::Off && !skelDefaults.CameraWanted(),
			"Vpv::Skeleton::Settings defaults must keep analysis_lane OFF (OD 11-29 (1); off on Original pathway) and camera_link OFF");
		// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): camera_model defaults ON, retired switches stay OFF, AllOff() is all-false.
		require(camDefaults.model && !camDefaults.aheadFit && !camDefaults.AnyLegacySet() &&
			!camAllOff.model && !camAllOff.AnySet(),
			"Vpv::Camera::CameraSettings defaults must keep camera_model ON (owner 28 Dec 2026), retired switches OFF, and AllOff() all-false");
		const std::vector<std::pair<const char*, std::string>> expected = {
			{ "adaptive_motion", fields.adaptive.motionStrength > 0.0f ? "on" : "off" },
			{ "chroma_upscale_vp", "off" },
			{ "fbo_float32", fields.fboFloat32 < 0 ? "auto" : (fields.fboFloat32 ? "on" : "off") },
			{ "repeat_render_reuse", fields.repeatRenderReuse ? "on" : "off" },
			{ "source_resolution_frame_bound", fields.sourceResolutionFrameBound ? "on" : "off" },
			{ "temporal_dither", fields.temporalDither },
			{ "optical_flow", fields.opticalFlow ? "on" : "off" },
			{ "optical_flow_on_demand", fields.opticalFlowOnDemand },
			{ "deband_vp", fields.debandVp },
			{ "source_resolution", fields.sourceResolution },
			// A2 (OD 11-15 12:20): preserve_extended_range is retired (no Config default, no validator; RetiredSettings::FindVpvKey).
			{ "downscale_light", fields.downscaleLight },
			{ "upscale_light", fields.upscaleLight },
			{ "detail_pulse_stabilise", fields.detailPulseStabilise ? "on" : "off" },
			{ "texture_restore", fields.textureRestore ? "statistical" : "off" },
			{ "adaptive_downscale", fields.adaptiveDownscale ? "on" : "off" },
			{ "adaptive_upscale", fields.adaptiveUpscale ? "on" : "off" },
			{ "appearance", fields.appearance ? "on" : "off" },
			{ "interpolation", InterpolationPolicy::Name(fields.interpolation) },
			{ "render_ahead", fields.renderAhead ? "on" : "off" },
			{ "upscale_route", fields.upscaleRoute },
			{ "dv_post_decode_deband", fields.dvPostDecodeDeband },
			{ "rebase_kernel_match", fields.rebaseKernelMatch ? "on" : "off" },
			{ "latency_mode", fields.latencyMode == VpSkeleton::Admission::LatencyMode::Standard ? "standard" : "other" },
			{ "td_games_mode", fields.tdGamesMode ? "on" : "off" },
			{ "grain_separation", fields.grainSeparation == GrainLevel::GrainSeparationMode::Off ? "off" : "other" },
			{ "grain_sep_repeat_gate", fields.grainSepRepeatGate ? "auto" : "off" },
			{ "output_depth", fields.outputDepth },
			{ "hdr10_plus", fields.hdr10Plus },
			{ "td_lookahead_frames", std::to_string(fields.tdLookaheadFrames) },
			{ "fast_objects", fields.fastObjects ? "on" : "off" },
		};
		require(!fields.frameAnalysisStore && fields.resyncEvent == "off" &&
			fields.ditherNeed == "off" && !fields.pipelineOriginalPathway,
			"VpvRenderer::Fields global [vpv] switches default to frame_analysis_store=off, resync_event=off, dither_need=off, original=off");
		for (const auto& pair : expected)
		{
			QString def;
			require(Vpv::VpvRenderingDefault(QString::fromLatin1(pair.first), def),
				(std::string("VpvRenderingDefault missing key: ") + pair.first).c_str());
			require(def.toStdString() == pair.second,
				(std::string("VpvRenderingDefault mismatch for ") + pair.first + ": got " + def.toStdString() + ", expected " + pair.second).c_str());
			using Verdict = RendererProfileConfig::ProfileSchemaHooks::Verdict;
			bool accepted = false;
			for (const char* group : { "base", "scaling", "motion", "input", "viewport" })
				if (RendererProfileConfig::ProfileSchemaHooks::Validate(group, pair.first, pair.second) == Verdict::Valid)
				{
					accepted = true;
					break;
				}
			require(accepted,
				(std::string("ProfileSchemaHooks rejected default for ") + pair.first + "=" + pair.second).c_str());
		}

		// 3. Tier table defaults agree with VpvRenderingDefault where both define a default.
		const Vpv::Table& table = Vpv::TierTable();
		for (const auto& unit : table.units)
			for (const auto& toggle : unit.toggles)
			{
				const std::string tdef = table.Default(toggle.key);
				if (tdef.empty())
					continue;
				QString rd;
				if (Vpv::VpvRenderingDefault(QString::fromLatin1(toggle.key), rd) && !rd.isEmpty())
				{
					require(rd.toStdString() == tdef,
						(std::string("Tier table default disagrees with VpvRenderingDefault for ") + toggle.key +
							": tier=" + tdef + " rendering=" + rd.toStdString()).c_str());
				}
			}

		// 4. intent_black keeps its "Not set" button (was stripped when absent from IsVpvChoiceKey) and clears overrides.
		QTemporaryDir dir;
		const QString path = WriteFixture(dir,
			"[general]\nfullscreen: false\n[vprenderer]\nquality: high\n"
			"[vprenderer.Movie]\nwhen: source_fps <= 30\nintent_black: report\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		auto* unsetBtn = dlg.findChild<QToolButton*>(QStringLiteral("config.vprenderer.intent_black.unset"));
		require(unsetBtn != nullptr, "config.vprenderer.intent_black.unset exists (IsVpvChoiceKey keeps item 0)");
		auto* combo = dlg.findChild<QComboBox*>(QStringLiteral("config.vprenderer.intent_black"));
		require(combo != nullptr && combo->findData(QString()) == 0, "intent_black keeps empty inherited item at index 0");
	}

	// CB W4-2 (config-placement-fixes: GEM-038, 039, 047, 048, 051, 052, 053, 055, 056, 057, 061, 223).
	void testConfigPlacementFixes()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir,
			"[general]\nfullscreen: false\n"
			"[vprenderer]\nsdr_target_nits: 100\n"
			"[vprenderer.Cinema]\nquality: high\n"
			"[queue.Cinema]\ntarget_latency_ms: 150\n"
			"[queue]\ntarget_latency_ms: 250\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		struct HideBothGuard { QWidget& a; QWidget& b; ~HideBothGuard() { b.hide(); a.hide(); } } hideGuard{ window, dlg };
		window.show();
		dlg.show();
		QCoreApplication::processEvents();

		// GEM-047 & GEM-051: toneCurves is NOT in allRaw; allRawGroup auto-hides once repeat_render_reuse is placed.
		auto* allRawContent = dlg.findChild<QWidget*>(QStringLiteral("rendererSection.allRaw.content"));
		auto* toneCurves = window.findChild<QWidget*>(QStringLiteral("rendererSection.toneCurves"));
		require(toneCurves != nullptr, "Bill's toneCurves section exists");
		require(!allRawContent || !allRawContent->isAncestorOf(toneCurves),
			"toneCurves is NOT swept into All raw settings (expert)");
		auto* allRawGroup = dlg.findChild<QWidget*>(QStringLiteral("rendererSection.allRawGroup"));
		require(allRawGroup && allRawGroup->isHidden(),
			"allRawGroup auto-hides once repeat_render_reuse is placed");
		auto* reuseBody = control<QWidget>(dlg, Vpv::ObjectName("developer.card.output_reuse.body"));
		auto* reuse = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.repeat_render_reuse"));
		require(reuseBody->isAncestorOf(reuse) && reuseBody->isEnabled() && reuse->isEnabled(),
			"SLICE7-M-01: repeat_render_reuse is wired and enabled under Developer > Output reuse");

		// GEM-048 + 223: click every <a href> link in vpv.<unit>.more and verify target page/tab on Bill's window.
		const QRegularExpression hrefRe(QStringLiteral("href=\"([^\"]+)\""));
		int linkClicks = 0;
		for (const char* unit : { "input", "motion", "repair", "scaling", "colour", "output" })
		{
			auto* more = dlg.findChild<QLabel*>(Vpv::ObjectName(QString::fromLatin1(unit) + QStringLiteral(".more")));
			if (!more) continue;
			auto it = hrefRe.globalMatch(more->text());
			while (it.hasNext())
			{
				const QString target = it.next().captured(1);
				const QString wantNav = target.section(QLatin1Char('|'), 0, 0);
				const QString wantTab = target.section(QLatin1Char('|'), 1, 1);
				QMetaObject::invokeMethod(more, "linkActivated", Qt::DirectConnection, Q_ARG(QString, target));
				QCoreApplication::processEvents();
				if (!wantTab.isEmpty())
				{
					auto* tabs = window.findChild<QTabBar*>(QStringLiteral("settingsSectionTabs"));
					require(tabs != nullptr && tabs->currentIndex() >= 0 &&
						tabs->tabText(tabs->currentIndex()) == wantTab,
						("more link did not open tab " + wantTab.toStdString() + " for unit " + unit).c_str());
				}
				else
				{
					auto* sidebar = window.findChild<QWidget*>(QStringLiteral("sidebar"));
					bool checked = false;
					if (sidebar)
						for (QAbstractButton* b : sidebar->findChildren<QAbstractButton*>())
							if (b->text() == wantNav && b->isChecked()) { checked = true; break; }
					require(checked, ("more link did not select sidebar page " + wantNav.toStdString()).c_str());
				}
				++linkClicks;
			}
		}
		require(linkClicks >= 9, "all cross-page more links exercised");

		// GEM-052: optical_flow_on_demand is a live QComboBox under Motion > Advanced > De-judder shaping.
		auto* shapingBody = control<QWidget>(dlg, Vpv::ObjectName("motion.card.shaping.body"));
		auto* ofod = control<QComboBox>(dlg, Vpv::ObjectName("motion.optical_flow_on_demand"));
		require(shapingBody->isAncestorOf(ofod) && ofod->isEnabled(),
			"optical_flow_on_demand is a live QComboBox under Motion > Advanced > De-judder shaping");
		require(ofod->findData(QStringLiteral("auto")) >= 0 &&
			ofod->findData(QStringLiteral("on")) >= 0 &&
			ofod->findData(QStringLiteral("off")) >= 0,
			"optical_flow_on_demand exposes auto/on/off");

		// GEM-053: source_resolution_frame_bound is a QComboBox under Scaling > Advanced > Re-base timing.
		auto* rebaseTimingBody = control<QWidget>(dlg, Vpv::ObjectName("scaling.card.rebase_timing.body"));
		auto* frameBound = control<QComboBox>(dlg, Vpv::ObjectName("scaling.source_resolution_frame_bound"));
		require(rebaseTimingBody->isAncestorOf(frameBound) &&
			frameBound->findData(QStringLiteral("on")) >= 0 &&
			frameBound->findData(QStringLiteral("off")) >= 0,
			"source_resolution_frame_bound is a QComboBox (on/off) under Scaling > Advanced > Re-base timing");
		require(!dlg.findChild<QLineEdit*>(Vpv::ObjectName("input.source_resolution_frame_bound")),
			"source_resolution_frame_bound is no longer a QLineEdit under Input");

		// GEM-039 + 055: chroma_upscale_vp is disabled under Scaling > Advanced (planned).
		auto* scalingAdv = control<QWidget>(dlg, Vpv::ObjectName("scaling.advanced"));
		auto* chromaPlanned = control<QWidget>(dlg, Vpv::ObjectName("scaling.card.chroma_planned.body"));
		auto* chromaVp = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.scaling.chroma_upscale_vp"));
		require(scalingAdv->isAncestorOf(chromaPlanned) && chromaPlanned->isAncestorOf(chromaVp) && !chromaVp->isEnabled(),
			"chroma_upscale_vp is disabled under Scaling > Advanced (planned)");

		// GEM-056: intent_black lives under Dynamic Drive, not Input > Readouts.
		auto* driveBlack = control<QWidget>(dlg, Vpv::ObjectName("drive.card.black_protection.body"));
		auto* intentBlack = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.intent_black"));
		require(driveBlack->isAncestorOf(intentBlack),
			"intent_black moved to Dynamic Drive > Advanced > Black protection");

		// GEM-038: stale wording removed and DelaySummary prefers exact [queue] (250 ms) over [queue.Cinema] (150 ms).
		auto* lookaheadNote = control<QLabel>(dlg, QStringLiteral("config.queue.target_lookahead_note"));
		require(!lookaheadNote->text().contains(QStringLiteral("at least 5 frames")),
			"stale 'at least 5 frames' wording removed");
		auto* delayLabel = control<QLabel>(dlg, Vpv::ObjectName("input.delay"));
		require(!delayLabel->text().contains(QStringLiteral("Until the total-delay budget lands")),
			"stale 'Until the total-delay budget lands' wording removed");
		require(delayLabel->text().contains(QStringLiteral("250 ms")),
			"DelaySummary prefers exact [queue] (250 ms) over [queue.Cinema] (150 ms)");

		// GEM-061: upscale_light reunited with downscale_light on Scaling > Chroma, duplicate hidden,
		// downscale_light tooltip fixed, and cut_soft_reset locked on detail_pulse_stabilise|texture_restore.
		auto* chromaCard = control<QWidget>(dlg, Vpv::ObjectName("scaling.card.chroma.body"));
		auto* downLight = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.scaling.downscale_light"));
		auto* upLight = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.scaling.upscale_light"));
		require(chromaCard->isAncestorOf(downLight) && chromaCard->isAncestorOf(upLight),
			"upscale_light sits beside downscale_light in Scaling > Chroma and scaling light");
		require(!downLight->toolTip().contains(QStringLiteral("Upscaled frames always use linear light")),
			"downscale_light tooltip no longer falsely claims upscaled frames always use linear light");
		auto* dupUpLight = dlg.findChild<QWidget*>(QStringLiteral("config.vprenderer.upscale_light"));
		require(!dupUpLight || !RowShown(dupUpLight),
			"VP-V staged duplicate upscale_light row is hidden in VP-V pathway");

		auto* softReset = control<QComboBox>(dlg, Vpv::ObjectName("repair.cut_soft_reset"));
		auto* detailPulse = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.detail_pulse_stabilise"));
		auto* textureRestore = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.texture_restore"));
		require(dlg.findChild<QWidget*>(Vpv::ObjectName("repair.card.tier_keys.custom")) == nullptr,
			"Blueprint 5: repair tier_keys card removed");
		require(detailPulse->isEnabled() && textureRestore->isEnabled(),
			"detail_pulse_stabilise and texture_restore are directly editable on Repair > Main > Restore");
		require(!softReset->isEnabled(),
			"cut_soft_reset is disabled while both detail_pulse_stabilise and texture_restore are off");
		detailPulse->setCurrentIndex(detailPulse->findData(QStringLiteral("on")));
		QCoreApplication::processEvents();
		require(softReset->isEnabled(),
			"cut_soft_reset unlocks when detail_pulse_stabilise is turned on");
		detailPulse->setCurrentIndex(detailPulse->findData(QStringLiteral("off")));
		QCoreApplication::processEvents();
		require(!softReset->isEnabled(),
			"cut_soft_reset greys again when both are off");
		textureRestore->setCurrentIndex(textureRestore->findData(QStringLiteral("statistical")));
		QCoreApplication::processEvents();
		require(softReset->isEnabled(),
			"cut_soft_reset unlocks when texture_restore is turned on");
		textureRestore->setCurrentIndex(textureRestore->findData(QStringLiteral("off")));
		QCoreApplication::processEvents();

		// Blueprint 5: zero unit tier sliders; promoted Main controls stick cleanly on direct edits.
		for (const Vpv::Unit& u : Vpv::TierTable().units)
			require(dlg.findChild<QSlider*>(Vpv::ObjectName(QString::fromLatin1(u.id) + QStringLiteral(".tier"))) == nullptr,
				(std::string("Blueprint 5: unit tier slider must be absent: ") + u.id).c_str());
		auto* debandDirect = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.deband_vp"));
		for (const char* val : { "auto", "on", "off" })
		{
			debandDirect->setCurrentIndex(debandDirect->findData(QString::fromLatin1(val)));
			QCoreApplication::processEvents();
			require(debandDirect->currentData().toString() == QString::fromLatin1(val),
				(std::string("promoted deband_vp choice did not stick: ") + val).c_str());
		}
	}

	// CB W4-3 (editor-state-fixes: GEM-036, 037, 040, 050 Calibration).
	void testEditorStateFixes()
	{
		Vpv::RegisterConfigProviders();

		// GEM-036 / F72: named default queue [queue.Main] with target_latency_ms greys Target frames on first open,
		// a non-low-latency child queue with own target_frames inherits the delay and stays grey, while [queue.Low_Latency]
		// shows Off and keeps Target frames enabled.
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[general]\nfullscreen: false\n"
				"[vprenderer]\nsdr_target_nits: 100\n"
				"[queue.Main]\ntarget_latency_ms: 250\n"
				"[queue.Override]\ntarget_frames: 6\n"
				"[queue.Low_Latency]\ntarget_frames: 1\n");
			ConfigEditorWindow window(path, 0, true);
			auto* targetFrames = control<QSpinBox>(window, QStringLiteral("config.queue.target_frames"));
			require(!targetFrames->isEnabled(),
				"GEM-036: named default queue with target_latency_ms greys Target frames on first open");
			auto* qList = control<QListWidget>(window, QStringLiteral("config.queue.profiles"));
			require(qList->count() >= 3, "three queue profiles loaded");
			qList->setCurrentRow(1);
			QCoreApplication::processEvents();
			require(!targetFrames->isEnabled(),
				"GEM-036/F72: non-low-latency child queue with own target_frames inherits the delay and keeps Target frames grey");
			qList->setCurrentRow(2);
			QCoreApplication::processEvents();
			require(targetFrames->isEnabled(),
				"GEM-036/F72: Low_Latency queue honors QueueDelayShowsOff and keeps Target frames enabled");
		}

		// GEM-037: absent [shortcuts] global_actions shows empty text + pathway placeholder and is never written on save.
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[general]\nfullscreen: false\n"
				"[vprenderer]\nsdr_target_nits: 100\n"
				"[vprenderer.Cinema]\nquality: high\n");
			{
				ConfigEditorWindow window(path, 0, true);
				QDialog& dlg = openVpv(window);
				auto* globalActions = control<QLineEdit>(dlg, QStringLiteral("config.shortcuts.global_actions"));
				require(globalActions->text().isEmpty(),
					"GEM-037: absent global_actions stays empty instead of pre-filling 'state_report'");
				require(globalActions->placeholderText().contains(QStringLiteral("state_report")),
					"GEM-037: VP-V pathway placeholder shows state_report");
				auto* pathway = control<QComboBox>(dlg, Vpv::ObjectName("pathway"));
				pathway->setCurrentIndex(1);   // Original
				QCoreApplication::processEvents();
				require(globalActions->text().isEmpty() &&
					globalActions->placeholderText().contains(QStringLiteral("none")),
					"GEM-037: Original pathway refreshes placeholder to none without setting text");
				// GEM-050 (Calibration): Calibration inline note shows on Original and Open Calibration stays reachable.
				auto* calNote = control<QLabel>(dlg, QStringLiteral("calibration.original_note"));
				require(!calNote->isHidden(),
					"GEM-050: Calibration shows inline Original-pathway note");
				auto* openCal = control<QPushButton>(dlg, Vpv::ObjectName("original.open_calibration"));
				require(!openCal->isHidden() && openCal->isEnabled(),
					"GEM-050: Open Calibration stays enabled when Original pathway disables content");
				pathway->setCurrentIndex(0);   // back to VP-V
				QCoreApplication::processEvents();
				require(calNote->isHidden(),
					"GEM-050: Calibration Original-pathway note hides back on VP-V");

				// GEM-040 + P-CONFIG H3: switching Rendering profiles keeps the single VP-V control enabled without derivedSetting.
				auto* rList = control<QListWidget>(dlg, QStringLiteral("config.vprenderer.profiles"));
				require(rList->count() >= 2, "two rendering profiles loaded");
				rList->setCurrentRow(1);
				QCoreApplication::processEvents();
				require(dlg.findChild<QWidget*>(QStringLiteral("config.vprenderer.adaptive_upscale")) == nullptr,
					"H3: no duplicate config.vprenderer.adaptive_upscale widget after profile switch");
				auto* vpvUpscale = control<QWidget>(dlg, Vpv::ObjectName("scaling.adaptive_upscale"));
				require(vpvUpscale->isEnabled() && !vpvUpscale->property("derivedSetting").toBool(),
					"GEM-040 + H3: Rendering profile switch keeps vpv.scaling.adaptive_upscale live without derivedSetting");

				saveVpv(dlg);
			}
			ConfigFile savedHost;
			require(savedHost.Load(path.toStdString()), "saved host config reloads");
			std::string ga;
			require(!savedHost.TryGetString("shortcuts", "global_actions", ga),
				"GEM-037: saving without editing never writes absent global_actions to VideoProcessor.cfg");
			if (QFile::exists(VpvPath(path)))
			{
				ConfigFile savedVpv;
				require(savedVpv.Load(VpvPath(path).toStdString()), "saved vpv.cfg reloads");
				require(!savedVpv.TryGetString("shortcuts", "global_actions", ga),
					"GEM-037: saving without editing never writes absent global_actions to vpv.cfg");
			}
		}
	}

	// CB W4-5 (OPT-BOTH-PATHWAYS-TAB: GEM-058 owner Q7 + GEM-049 queue_target move to Input).
	void testBothPathwaysTabAndQueueTargetInInput()
	{
		Vpv::RegisterConfigProviders();
		QTemporaryDir dir;
		const QString path = WriteFixture(dir,
			"[general]\nrenderer: VP Renderer\n"
			"[vprenderer]\nsdr_target_nits: 100\n"
			"[queue]\ntarget_latency_ms: 250\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		auto* units = control<QTabWidget>(dlg, Vpv::ObjectName("units"));
		auto* bothTab = control<QWidget>(dlg, Vpv::ObjectName("both"));
		int bothIdx = -1;
		for (int i = 0; i < units->count(); ++i)
			if (units->widget(i) == bothTab) { bothIdx = i; break; }
		require(bothIdx >= 0 && units->tabText(bothIdx) == QStringLiteral("System"),
			"GEM-058 + Unit 3: 'On both pathways' cards live on the System tab of vpv.units");

		// Consolidated System cards appear once inside System (vpv.both) and never under any unit tab.
		for (const char* id : { "room_lights", "capture_bridges", "file_playback", "shortcuts_reports", "profile_rules" })
		{
			const QString name = QStringLiteral("vpv.system.card.") + QString::fromLatin1(id);
			const QList<QWidget*> found = dlg.findChildren<QWidget*>(name);
			require(found.size() == 1 && bothTab->isAncestorOf(found.front()),
				(std::string("GEM-058 + Unit 3: System card not solely on System tab: ") + id).c_str());
			for (const char* u : { "input", "motion", "repair", "scaling", "colour", "output" })
			{
				auto* unitPage = control<QWidget>(dlg, Vpv::ObjectName(QString::fromLatin1(u)));
				require(!unitPage->isAncestorOf(found.front()),
					(std::string("GEM-058 + Unit 3: System card leaked under unit tab ") + u).c_str());
			}
		}

		// GEM-049: queue_target moved from Both pathways to Input > Main.
		auto* inputTab = control<QWidget>(dlg, Vpv::ObjectName("input"));
		auto* queueCard = control<QWidget>(dlg, Vpv::ObjectName("input.card.queue_target"));
		require(inputTab->isAncestorOf(queueCard) && !bothTab->isAncestorOf(queueCard),
			"GEM-049: queue_target lives under Input, not System");

		// Proposed retirement and Pipeline (expert) moved from Overview to Developer sub-tabs (Unit 3).
		auto* devPages = control<QTabWidget>(dlg, Vpv::ObjectName("developer.pages"));
		auto* retirementPage = control<QWidget>(dlg, Vpv::ObjectName("retirement"));
		auto* expertPage = control<QWidget>(dlg, Vpv::ObjectName("expert"));
		bool hasRetirementTab = false;
		for (int i = 0; i < devPages->count(); ++i)
			if (devPages->tabText(i) == QStringLiteral("Proposed retirement")) hasRetirementTab = true;
		require(devPages->count() >= 2 && hasRetirementTab &&
			devPages->isAncestorOf(retirementPage) && devPages->isAncestorOf(expertPage),
			"GEM-058 + Unit 3: Developer sub-tabs (vpv.developer.pages) hold Proposed retirement and Expert");

		// Original pathway disables Input + queue_target radios while keeping Both pathways tab unlocked.
		control<QComboBox>(dlg, Vpv::ObjectName("pathway"))->setCurrentIndex(1);
		QCoreApplication::processEvents();
		auto* byFrames = control<QRadioButton>(dlg, QStringLiteral("config.queue.target_mode.frames"));
		auto* byTime = control<QRadioButton>(dlg, QStringLiteral("config.queue.target_mode.time"));
		auto* delaySpin = control<QSpinBox>(dlg, QStringLiteral("config.queue.target_latency_ms"));
		require(!inputTab->isEnabled() && !byFrames->isEnabled() && !byTime->isEnabled(),
			"GEM-049: Original pathway disables Input tab and queue target_mode radios");
		const int beforeMs = delaySpin->value();
		byFrames->click();
		QCoreApplication::processEvents();
		require(delaySpin->value() == beforeMs,
			"GEM-049: clicking disabled By frames radio in Original leaves target_latency_ms unchanged");
		require(bothTab->isEnabled() &&
			control<QWidget>(dlg, QStringLiteral("config.shortcuts.global_actions"))->isEnabled(),
			"GEM-058: Both pathways tab stays unlocked and editable in Original pathway");
	}

	// Rule 8 Red Team (Failure 1): cut_soft_reset and source_resolution_frame_bound are real, live, interactive
	// rule-32 controls on the VP-V page (vpv.repair.cut_soft_reset, vpv.scaling.source_resolution_frame_bound per GEM-053)
	// that round-trip edits and clears cleanly to [vprenderer.Default] in vpv.cfg without leaking duplicate QWidgets
	// onto Bill's pages or detached dummy QObject coverage aliases.
	void testRule32ProfileControlsRoundTripWithoutBillDuplicates()
	{
		auto checkNoBillDuplicatesAndAliasOwnership = [](ConfigEditorWindow& window, QDialog& dlg,
			QWidget* cutWidget, QWidget* frameBoundWidget)
		{
			require(window.findChild<QWidget*>(QStringLiteral("config.vprenderer.cut_soft_reset")) == nullptr &&
				dlg.findChildren<QWidget*>(QStringLiteral("config.vprenderer.cut_soft_reset")).isEmpty(),
				"duplicate QWidget leaked onto Bill's pages for cut_soft_reset");
			require(window.findChild<QWidget*>(QStringLiteral("config.vprenderer.source_resolution_frame_bound")) == nullptr &&
				dlg.findChildren<QWidget*>(QStringLiteral("config.vprenderer.source_resolution_frame_bound")).isEmpty(),
				"duplicate QWidget leaked onto Bill's pages for source_resolution_frame_bound");
			const std::pair<QString, QWidget*> pairs[] = {
				{ QStringLiteral("config.vprenderer.cut_soft_reset"), cutWidget },
				{ QStringLiteral("config.vprenderer.source_resolution_frame_bound"), frameBoundWidget },
			};
			for (const auto& pair : pairs)
			{
				require(dlg.findChildren<QObject*>(pair.first).size() == 1,
					("expected exactly one coverage alias QObject for: " + S(pair.first)).c_str());
				for (QObject* alias : dlg.findChildren<QObject*>(pair.first))
				{
					require(qobject_cast<QWidget*>(alias) == nullptr,
						("coverage alias must not be a QWidget: " + S(pair.first)).c_str());
					require(alias->parent() == pair.second,
						("coverage alias must be a direct child of the live VP-V control: " + S(pair.first)).c_str());
				}
			}
		};

		QTemporaryDir dir;
		// W23 feature lock: cut_soft_reset is active while detail_pulse_stabilise or texture_restore is on.
		const QString path = WriteFixture(dir, "[general]\nrenderer: VP Renderer\n[vprenderer.Default]\ndetail_pulse_stabilise: on\n");
		const QString vpv = VpvPath(path);
		const QString cutName = Vpv::ObjectName(QStringLiteral("repair.cut_soft_reset"));
		const QString frameBoundName = Vpv::ObjectName(QStringLiteral("scaling.source_resolution_frame_bound"));
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			auto* section = control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("section")));
			require(dlg.findChildren<QComboBox*>(cutName).size() == 1,
				"vpv.repair.cut_soft_reset is not present exactly once");
			require(dlg.findChildren<QComboBox*>(frameBoundName).size() == 1,
				"vpv.scaling.source_resolution_frame_bound is not present exactly once");
			auto* cut = control<QComboBox>(dlg, cutName);
			auto* frameBound = control<QComboBox>(dlg, frameBoundName);
			require(section->isAncestorOf(cut) && cut->isEnabled(),
				"vpv.repair.cut_soft_reset is not a live control on the VP-V page");
			require(section->isAncestorOf(frameBound) && frameBound->isEnabled(),
				"vpv.scaling.source_resolution_frame_bound is not a live control on the VP-V page");
			// Baseline defaults before editing (guards against pre-baked "off" values).
			require(cut->currentData().toString().isEmpty(),
				"vpv.repair.cut_soft_reset did not start at its unset default");
			require(frameBound->currentData().toString().isEmpty(),
				"vpv.scaling.source_resolution_frame_bound did not start at its unset default");
			checkNoBillDuplicatesAndAliasOwnership(window, dlg, cut, frameBound);

			const int offIdx = cut->findData(QStringLiteral("off"));
			require(offIdx >= 0, "vpv.repair.cut_soft_reset does not offer 'off'");
			const int fbOffIdx = frameBound->findData(QStringLiteral("off"));
			require(fbOffIdx >= 0, "vpv.scaling.source_resolution_frame_bound does not offer 'off'");
			cut->setCurrentIndex(offIdx);
			frameBound->setCurrentIndex(fbOffIdx);
			QCoreApplication::processEvents();
			require(control<QPushButton>(dlg, QStringLiteral("vpv.applyConfiguration"))->isEnabled(),
				"editing rule-32 VP-V controls did not mark the VP-V sidecar document edited");
			saveVpv(dlg);
		}
		{
			ConfigFile config;
			require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "cannot reload saved vpv.cfg");
			std::string v;
			require(config.TryGetString("vprenderer.default", "cut_soft_reset", v) && Vpv::SameValue(v, "off"),
				("cut_soft_reset=off was not written to [vprenderer.Default]\n" + FileText(vpv)).c_str());
			require(config.TryGetString("vprenderer.default", "source_resolution_frame_bound", v) && Vpv::SameValue(v, "off"),
				("source_resolution_frame_bound=off was not written to [vprenderer.Default]\n" + FileText(vpv)).c_str());
			require(!config.TryGetString("vprenderer", "cut_soft_reset", v),
				"cut_soft_reset leaked into the base [vprenderer] section");
			require(!config.TryGetString("vprenderer", "source_resolution_frame_bound", v),
				"source_resolution_frame_bound leaked into the base [vprenderer] section");
			requireVpReads(path);
		}
		{
			ConfigEditorWindow reopened(path, 0, true);
			QDialog& reopenedDlg = openVpv(reopened);
			auto* cut = control<QComboBox>(reopenedDlg, cutName);
			auto* frameBound = control<QComboBox>(reopenedDlg, frameBoundName);
			require(cut->currentData().toString().compare(QStringLiteral("off"), Qt::CaseInsensitive) == 0,
				"cut_soft_reset=off did not reload into the VP-V UI");
			require(frameBound->currentData().toString().compare(QStringLiteral("off"), Qt::CaseInsensitive) == 0,
				"source_resolution_frame_bound=off did not reload into the VP-V UI");
			checkNoBillDuplicatesAndAliasOwnership(reopened, reopenedDlg, cut, frameBound);

			// Bidirectional round-trip: reset both back to unset defaults and verify removal from disk.
			cut->setCurrentIndex(0);
			frameBound->setCurrentIndex(0);
			QCoreApplication::processEvents();
			saveVpv(reopenedDlg);
		}
		{
			ConfigFile cleared;
			require(cleared.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "cannot reload cleared vpv.cfg");
			std::string v;
			require(!cleared.TryGetString("vprenderer.default", "cut_soft_reset", v),
				("resetting cut_soft_reset to default did not remove the key\n" + FileText(vpv)).c_str());
			require(!cleared.TryGetString("vprenderer.default", "source_resolution_frame_bound", v),
				("resetting source_resolution_frame_bound to default did not remove the key\n" + FileText(vpv)).c_str());
			requireVpReads(path);
		}
	}

	// Rule 8 Red Team (Failure 3): legacy [vprenderer] pipeline_original_pathway migrates cleanly to [vpv],
	// never strands in [vprenderer.profile_1] or any other section, obeys [vpv] precedence, preserves co-located
	// renderer profile settings, and never treats a named [vprenderer.*] profile section as global [vpv].
	void testLegacyVprendererPathwayMigratesToVpvAndSurvivesSave()
	{
		auto hasNonVpvPathway = [](const ConfigFile& cfg)
		{
			for (const std::string& section : cfg.GetSectionNames())
			{
				if (ConfigFile::NormalizeName(section) == "vpv") continue;
				std::string v;
				if (cfg.TryGetString(section, "pipeline_original_pathway", v)) return true;
			}
			return false;
		};
		auto pathwayValue = [](QDialog& dlg)
		{
			return control<QComboBox>(dlg, Vpv::ObjectName(QStringLiteral("pathway")))->currentData().toString();
		};
		auto requireDefaultGlobalActions = [](QDialog& dlg, bool expectStateReport, const char* context)
		{
			auto* edit = control<QLineEdit>(dlg, QStringLiteral("config.shortcuts.global_actions"));
			require(edit->text().isEmpty(), context);
			const QString expected = expectStateReport ? QStringLiteral("Default: state_report") : QStringLiteral("Default: none");
			require(edit->placeholderText().contains(expected), context);
		};

		// Case 1: Save round-trip & zero stranding in [vprenderer] or [vprenderer.profile_1].
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[general]\nrenderer: VP Renderer\n[vprenderer]\npipeline_original_pathway: On\n");
			const QString vpv = VpvPath(path);
			{
				ConfigEditorWindow window(path, 0, true);
				QDialog& dlg = openVpv(window);
				requireDefaultGlobalActions(dlg, false,
					"Case 1: legacy [vprenderer] pathway=On did not show Original global_actions default (none)");
				require(pathwayValue(dlg).compare(QStringLiteral("on"), Qt::CaseInsensitive) == 0,
					"Case 1: vpv.pathway did not show Original (on)");
				require(!control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("content")))->isEnabled(),
					"Case 1: VP-V content was not disabled on Original pathway");
				saveVpv(dlg);
			}
			ConfigFile config;
			require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "Case 1: cannot reload saved vpv.cfg");
			std::string v;
			require(config.TryGetString("vpv", "pipeline_original_pathway", v) &&
				QString::fromStdString(v).trimmed().compare(QStringLiteral("on"), Qt::CaseInsensitive) == 0,
				("Case 1: [vpv] pipeline_original_pathway was not migrated to 'on'\n" + FileText(vpv)).c_str());
			require(!config.TryGetString("vprenderer", "pipeline_original_pathway", v),
				("Case 1: [vprenderer] retained pipeline_original_pathway\n" + FileText(vpv)).c_str());
			require(!config.TryGetString("vprenderer.profile_1", "pipeline_original_pathway", v),
				("Case 1: pipeline_original_pathway stranded in [vprenderer.profile_1]\n" + FileText(vpv)).c_str());
			require(!hasNonVpvPathway(config),
				("Case 1: pipeline_original_pathway stranded in a non-[vpv] section\n" + FileText(vpv)).c_str());
			requireVpReads(path);
			{
				ConfigEditorWindow reopened(path, 0, true);
				QDialog& reopenedDlg = openVpv(reopened);
				requireDefaultGlobalActions(reopenedDlg, false,
					"Case 1: reopened config lost Original global_actions default after save");
				require(pathwayValue(reopenedDlg).compare(QStringLiteral("on"), Qt::CaseInsensitive) == 0,
					"Case 1: reopened config did not stay on Original pathway");
				require(!control<QWidget>(reopenedDlg, Vpv::ObjectName(QStringLiteral("content")))->isEnabled(),
					"Case 1: reopened VP-V content was not disabled");
			}
		}

		// Case 2: [vpv] precedence over legacy [vprenderer].
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[general]\nrenderer: VP Renderer\n[vpv]\npipeline_original_pathway: off\n[vprenderer]\npipeline_original_pathway: on\n");
			const QString vpv = VpvPath(path);
			{
				ConfigEditorWindow window(path, 0, true);
				QDialog& dlg = openVpv(window);
				requireDefaultGlobalActions(dlg, true,
					"Case 2: [vpv] pipeline_original_pathway=off did not take precedence over [vprenderer]=on");
				require(pathwayValue(dlg).compare(QStringLiteral("off"), Qt::CaseInsensitive) == 0,
					"Case 2: vpv.pathway did not honour [vpv] off over [vprenderer] on");
				require(control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("content")))->isEnabled(),
					"Case 2: VP-V content was disabled despite [vpv] off");
				saveVpv(dlg);
			}
			ConfigFile config;
			require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "Case 2: cannot reload saved vpv.cfg");
			std::string v;
			require(config.TryGetString("vpv", "pipeline_original_pathway", v) &&
				QString::fromStdString(v).trimmed().compare(QStringLiteral("off"), Qt::CaseInsensitive) == 0,
				("Case 2: [vpv] off was overwritten on save\n" + FileText(vpv)).c_str());
			require(!config.TryGetString("vprenderer", "pipeline_original_pathway", v) &&
				!config.TryGetString("vprenderer.profile_1", "pipeline_original_pathway", v) &&
				!hasNonVpvPathway(config),
				("Case 2: legacy [vprenderer] pathway leaked or stranded on save\n" + FileText(vpv)).c_str());
			requireVpReads(path);
			{
				ConfigEditorWindow reopened(path, 0, true);
				QDialog& reopenedDlg = openVpv(reopened);
				requireDefaultGlobalActions(reopenedDlg, true,
					"Case 2: reopened config did not preserve [vpv] precedence");
			}
		}

		// Case 3a: Mixed [vprenderer] with upscaler: lanczos + pipeline_original_pathway: On.
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[general]\nrenderer: VP Renderer\n[vprenderer]\nupscaler: lanczos\npipeline_original_pathway: On\n");
			const QString vpv = VpvPath(path);
			{
				ConfigEditorWindow window(path, 0, true);
				QDialog& dlg = openVpv(window);
				requireDefaultGlobalActions(dlg, false,
					"Case 3a: mixed [vprenderer] pathway=On did not show Original global_actions default");
				require(pathwayValue(dlg).compare(QStringLiteral("on"), Qt::CaseInsensitive) == 0,
					"Case 3a: mixed [vprenderer] did not select Original pathway");
				saveVpv(dlg);
			}
			ConfigFile config;
			require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "Case 3a: cannot reload saved vpv.cfg");
			std::string v;
			require(config.TryGetString("vpv", "pipeline_original_pathway", v) &&
				QString::fromStdString(v).trimmed().compare(QStringLiteral("on"), Qt::CaseInsensitive) == 0,
				("Case 3a: [vpv] pipeline_original_pathway was not migrated\n" + FileText(vpv)).c_str());
			require(!hasNonVpvPathway(config),
				("Case 3a: pipeline_original_pathway stranded outside [vpv]\n" + FileText(vpv)).c_str());
			ConfigFile hostCfg;
			require(hostCfg.Load(path.toStdString(), ConfigFile::ReadPolicy::Fresh), "Case 3a: cannot reload host config");
			bool preservedUpscaler = false;
			for (const std::string& section : hostCfg.GetSectionNames())
			{
				const std::string norm = ConfigFile::NormalizeName(section);
				if (norm != "vprenderer" && norm.rfind("vprenderer.", 0) != 0) continue;
				std::string u;
				if (hostCfg.TryGetString(section, "upscaler", u) && Vpv::SameValue(u, "lanczos"))
					preservedUpscaler = true;
			}
			require(preservedUpscaler,
				("Case 3a: upscaler: lanczos was lost during legacy [vprenderer] migration\n" + FileText(path)).c_str());
			requireVpReads(path);
			{
				ConfigEditorWindow reopened(path, 0, true);
				QDialog& reopenedDlg = openVpv(reopened);
				requireDefaultGlobalActions(reopenedDlg, false,
					"Case 3a: reopened config lost Original global_actions default");
				VpvConfigEditorAccess::SelectPage(reopened, QStringLiteral("Scaling"));
				QCoreApplication::processEvents();
				require(control<QComboBox>(reopened, QStringLiteral("config.vprenderer.scaling.upscaler"))->currentData().toString()
					== QStringLiteral("lanczos"),
					"Case 3a: upscaler: lanczos did not survive into reopened Scaling UI");
			}
		}

		// Case 3b: Mixed [vprenderer] with rendering-owned sdr_target_nits: 120 + pipeline_original_pathway: On
		// (guards against a shortcut migration that drops the whole [vprenderer] section unconditionally).
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[general]\nrenderer: VP Renderer\n[vprenderer]\nsdr_target_nits: 120\npipeline_original_pathway: On\n");
			const QString vpv = VpvPath(path);
			{
				ConfigEditorWindow window(path, 0, true);
				QDialog& dlg = openVpv(window);
				requireDefaultGlobalActions(dlg, false,
					"Case 3b: mixed [vprenderer] pathway=On did not show Original global_actions default");
				saveVpv(dlg);
			}
			ConfigFile config;
			require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "Case 3b: cannot reload saved vpv.cfg");
			std::string v;
			require(config.TryGetString("vpv", "pipeline_original_pathway", v) &&
				QString::fromStdString(v).trimmed().compare(QStringLiteral("on"), Qt::CaseInsensitive) == 0,
				("Case 3b: [vpv] pipeline_original_pathway was not migrated\n" + FileText(vpv)).c_str());
			require(!hasNonVpvPathway(config),
				("Case 3b: pipeline_original_pathway stranded outside [vpv]\n" + FileText(vpv)).c_str());
			ConfigFile hostCfg;
			require(hostCfg.Load(path.toStdString(), ConfigFile::ReadPolicy::Fresh), "Case 3b: cannot reload host config");
			bool preservedNits = false;
			for (const std::string& section : hostCfg.GetSectionNames())
			{
				const std::string norm = ConfigFile::NormalizeName(section);
				if (norm != "vprenderer" && norm.rfind("vprenderer.", 0) != 0) continue;
				std::string nits;
				if (hostCfg.TryGetString(section, "sdr_target_nits", nits) && Vpv::SameValue(nits, "120"))
					preservedNits = true;
			}
			require(preservedNits,
				("Case 3b: sdr_target_nits: 120 was dropped when migrating [vprenderer] pathway\n" + FileText(path)).c_str());
			requireVpReads(path);
		}

		// Case 4 (Negative control): named profile [vprenderer.Default] must NOT be treated as global [vpv].
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[general]\nrenderer: VP Renderer\n[vprenderer.Default]\npipeline_original_pathway: on\n");
			const QString vpv = VpvPath(path);
			{
				ConfigEditorWindow window(path, 0, true);
				QDialog& dlg = openVpv(window);
				requireDefaultGlobalActions(dlg, true,
					"Case 4: named [vprenderer.Default] was wrongly treated as global Original pathway");
				require(pathwayValue(dlg).compare(QStringLiteral("off"), Qt::CaseInsensitive) == 0,
					"Case 4: vpv.pathway wrongly read pipeline_original_pathway from [vprenderer.Default]");
				require(control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("content")))->isEnabled(),
					"Case 4: VP-V content was wrongly disabled by [vprenderer.Default]");
				saveVpv(dlg);
			}
			ConfigFile config;
			require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "Case 4: cannot reload saved vpv.cfg");
			std::string v;
			require(!config.TryGetString("vpv", "pipeline_original_pathway", v),
				("Case 4: named [vprenderer.Default] key was wrongly promoted to [vpv]\n" + FileText(vpv)).c_str());
			{
				ConfigEditorWindow reopened(path, 0, true);
				QDialog& reopenedDlg = openVpv(reopened);
				requireDefaultGlobalActions(reopenedDlg, true,
					"Case 4: reopened config wrongly switched away from state_report");
			}
		}
	}

	// Rule 8 Red Team (W1R-FIX5-2): VP-V styles are hoisted ONCE onto qApp with strictly VP-V-scoped property
	// selectors; per-widget stylesheets on vpv.section, vpv.units, cards, and setby labels stay empty; a second
	// window does not grow qApp->styleSheet(); and Bill's General and Rendering pages carry zero VP-V style tags.
	void testHoistedStylesStaySingleSheetAndIsolatedFromBillPages()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir, "[general]\nrenderer: VP Renderer\n[vprenderer.Default]\n");
		require(qApp != nullptr, "QApplication instance is missing");

		qsizetype sheetSizeAfterFirst = 0;
		QString sheetAfterFirst;
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			const QString appSheet = qApp->styleSheet();
			for (const char* selector : {
				"QFrame[vpvCard=\"true\"]",
				"QLabel[vpvSetBy=\"true\"]",
				"QWidget[vpvSection=\"true\"]",
				"QTabWidget[vpvUnitsTabs=\"true\"]" })
			{
				require(appSheet.contains(QString::fromLatin1(selector)),
					(std::string("qApp->styleSheet() is missing hoisted VP-V selector: ") + selector).c_str());
			}
			sheetSizeAfterFirst = appSheet.size();
			sheetAfterFirst = appSheet;

			auto* section = control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("section")));
			auto* units = control<QTabWidget>(dlg, Vpv::ObjectName(QStringLiteral("units")));
			require(section->property("vpvSection").toBool(), "vpv.section lacks vpvSection=true property");
			require(section->styleSheet().isEmpty(),
				("vpv.section retains a per-widget stylesheet: " + S(section->styleSheet())).c_str());
			require(units->property("vpvUnitsTabs").toBool(), "vpv.units lacks vpvUnitsTabs=true property");
			require(units->styleSheet().isEmpty(),
				("vpv.units retains a per-widget stylesheet: " + S(units->styleSheet())).c_str());

			int cardCount = 0;
			for (QFrame* frame : section->findChildren<QFrame*>())
			{
				if (!frame->property("vpvCard").toBool()) continue;
				++cardCount;
				require(frame->styleSheet().isEmpty(),
					("a vpvCard frame retains a per-widget stylesheet: " + S(frame->objectName())).c_str());
			}
			require(cardCount > 0, "no vpvCard=true card frames were found inside vpv.section");

			int setByCount = 0;
			for (QLabel* label : section->findChildren<QLabel*>())
			{
				if (!label->objectName().startsWith(QStringLiteral("vpv.setby.line."))) continue;
				++setByCount;
				require(label->property("vpvSetBy").toBool(),
					("setby label lacks vpvSetBy=true property: " + S(label->objectName())).c_str());
				require(label->styleSheet().isEmpty(),
					("setby label retains a per-widget stylesheet: " + S(label->objectName())).c_str());
			}
			require(setByCount > 0, "no vpv.setby.line.* labels were found inside vpv.section");

			// Negative control (Rule 3 — Bill-page isolation): Bill's General (index 0) and Rendering (index 2)
			// pages must carry zero VP-V style-scoping properties so qApp's hoisted rules cannot bleed onto Bill's UI.
			auto* pages = control<QStackedWidget>(window, QStringLiteral("settingsPages"));
			require(pages->count() > 2, "settingsPages does not contain Bill's General and Rendering pages");
			for (const int billIndex : { 0, 2 })
			{
				QWidget* billPage = pages->widget(billIndex);
				require(billPage != nullptr && billPage != section && !billPage->isAncestorOf(section),
					"expected Bill page index unexpectedly points to vpv.section");
				const QList<QWidget*> widgets = billPage->findChildren<QWidget*>();
				require(!widgets.isEmpty(), "Bill page has no descendant widgets (vacuous isolation check)");
				auto checkNoVpvTags = [&](QWidget* w)
				{
					require(!w->property("vpvSection").toBool(),
						("Bill page widget leaked vpvSection=true: " + S(w->objectName())).c_str());
					require(!w->property("vpvCard").toBool(),
						("Bill page widget leaked vpvCard=true: " + S(w->objectName())).c_str());
					require(!w->property("vpvDrivePage").toBool(),
						("Bill page widget leaked vpvDrivePage=true: " + S(w->objectName())).c_str());
				};
				checkNoVpvTags(billPage);
				for (QWidget* child : widgets)
					checkNoVpvTags(child);
			}
		}

		// Idempotency: constructing a second ConfigEditorWindow + VpvConfigDialog must NOT append duplicate stylesheet text to qApp.
		{
			ConfigEditorWindow window2(path, 0, true);
			(void)openVpv(window2);
			require(qApp->styleSheet().size() == sheetSizeAfterFirst && qApp->styleSheet() == sheetAfterFirst,
				"constructing a second ConfigEditorWindow grew or duplicated qApp->styleSheet()");
		}
	}

	// Rule 8 Red Team (W1R-FIX5-5): Vpv::State has no reference cycle and frees cleanly on normal close, on
	// detached dialog rebuild (previous->deleteLater()), and when ConfigEditorWindow closes while an orphaned
	// previous shell (and its timers) is still pending DeferredDelete.
	void testSectionStateFreesOnCloseAndShellRebuildWithoutDanglingTimers()
	{
		QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
		QCoreApplication::processEvents();
		QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
		QCoreApplication::processEvents();
		const int baseline = Vpv::LiveSectionStateCount();

		QTemporaryDir dir;
		const QString path = WriteFixture(dir, "[general]\nrenderer: VP Renderer\n[vprenderer.Default]\n");

		// 1. Normal open/close lifecycle + negative control proving LiveSectionStateCount tracks live states.
		{
			ConfigEditorWindow window(path, 0, true);
			(void)openVpv(window);
			require(Vpv::LiveSectionStateCount() == baseline + 1,
				"LiveSectionStateCount did not increment to baseline + 1 when VpvConfigDialog opened");
		}
		QCoreApplication::processEvents();
		QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
		QCoreApplication::processEvents();
		require(Vpv::LiveSectionStateCount() == baseline,
			"normal ConfigEditorWindow close leaked Vpv::State");

		// 2. Shell rebuild leak test + orphaned-shell dangling-timer hazard on close.
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			require(Vpv::LiveSectionStateCount() == baseline + 1,
				"LiveSectionStateCount did not increment to baseline + 1 on second window open");

			// Rebuild #1: previous shell is queued for deleteLater(); draining events must free the old Vpv::State.
			const QPointer<QWidget> secBeforeRebuild1(control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("section"))));
			VpvConfigEditorAccess::RebuildVpvDialog(dlg);
			require(Vpv::LiveSectionStateCount() == baseline + 2,
				"shell rebuild #1 did not allocate a second Vpv::State while previous shell is pending DeferredDelete");
			QCoreApplication::processEvents();
			QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
			QCoreApplication::processEvents();
			QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
			QCoreApplication::processEvents();
			require(control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("section"))) != nullptr,
				"shell rebuild did not recreate vpv.section");
			require(secBeforeRebuild1.isNull() &&
				control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("section"))) != secBeforeRebuild1.data(),
				"shell rebuild #1 did not destroy and replace the previous vpv.section");
			require(Vpv::LiveSectionStateCount() == baseline + 1,
				"shell rebuild leaked previous Vpv::State (cycle or retained strong reference)");

			// Rebuild #2 WITHOUT draining processEvents(): leave an orphaned previous shell + its timers pending
			// DeferredDelete when ~ConfigEditorWindow() executes on scope exit.
			const QPointer<QWidget> secBeforeRebuild2(control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("section"))));
			VpvConfigEditorAccess::RebuildVpvDialog(dlg);
			require(control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("section"))) != nullptr,
				"second shell rebuild did not recreate vpv.section");
			require(Vpv::LiveSectionStateCount() == baseline + 2 &&
				control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("section"))) != secBeforeRebuild2.data(),
				"second shell rebuild did not leave previous Vpv::State pending DeferredDelete on a distinct vpv.section");
		}
		// Drain pending 0-ms timers and deferred deletes after ~ConfigEditorWindow(): must neither crash nor leak.
		QCoreApplication::processEvents();
		QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
		QCoreApplication::processEvents();
		QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
		QCoreApplication::processEvents();
		require(Vpv::LiveSectionStateCount() == baseline,
			"closing ConfigEditorWindow with a pending orphaned shell leaked Vpv::State");
	}

	// Rule 8 Red Team (D2): an explicit empty key in [vpv] (pipeline_original_pathway:) MUST NOT be
	// overwritten by a legacy [vprenderer] value; same-input negative control verifies an absent [vpv]
	// key still migrates legacy [vprenderer] = on.
	void testD2EmptyVpvKeyNotOverwrittenByLegacyVprenderer()
	{
		auto hasNonVpvPathway = [](const ConfigFile& cfg)
		{
			for (const std::string& section : cfg.GetSectionNames())
			{
				if (ConfigFile::NormalizeName(section) == "vpv") continue;
				std::string v;
				if (cfg.TryGetString(section, "pipeline_original_pathway", v)) return true;
			}
			return false;
		};
		auto pathwayValue = [](QDialog& dlg)
		{
			return control<QComboBox>(dlg, Vpv::ObjectName(QStringLiteral("pathway")))->currentData().toString();
		};
		auto requireDefaultGlobalActions = [](QDialog& dlg, bool expectStateReport, const char* context)
		{
			auto* edit = control<QLineEdit>(dlg, QStringLiteral("config.shortcuts.global_actions"));
			require(edit->text().isEmpty(), context);
			const QString expected = expectStateReport ? QStringLiteral("Default: state_report") : QStringLiteral("Default: none");
			require(edit->placeholderText().contains(expected), context);
		};

		// Case A (bug): explicit empty [vpv] key must win over legacy [vprenderer] = on.
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[general]\nrenderer: VP Renderer\n[vpv]\npipeline_original_pathway:\n[vprenderer]\npipeline_original_pathway: on\n");
			const QString vpv = VpvPath(path);
			{
				ConfigEditorWindow window(path, 0, true);
				QDialog& dlg = openVpv(window);
				require(pathwayValue(dlg).compare(QStringLiteral("off"), Qt::CaseInsensitive) == 0,
					"D2 Case A: empty [vpv] pipeline_original_pathway was overwritten by legacy [vprenderer]=on");
				require(control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("content")))->isEnabled(),
					"D2 Case A: vpv.content was disabled despite explicit empty [vpv] key");
				requireDefaultGlobalActions(dlg, true,
					"D2 Case A: config.shortcuts.global_actions did not retain VP-V default (state_report)");
				saveVpv(dlg);
			}
			ConfigFile config;
			require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh),
				"D2 Case A: cannot reload saved vpv.cfg");
			std::string v;
			const bool hasVpvKey = config.TryGetString("vpv", "pipeline_original_pathway", v);
			require(!hasVpvKey || QString::fromStdString(v).trimmed().isEmpty(),
				("D2 Case A: saved [vpv] pipeline_original_pathway was overwritten with '" + v + "'\n" + FileText(vpv)).c_str());
			require(!config.TryGetString("vprenderer", "pipeline_original_pathway", v),
				("D2 Case A: legacy [vprenderer] pipeline_original_pathway was not removed\n" + FileText(vpv)).c_str());
			require(!config.TryGetString("vprenderer.profile_1", "pipeline_original_pathway", v),
				("D2 Case A: pipeline_original_pathway stranded in [vprenderer.profile_1]\n" + FileText(vpv)).c_str());
			require(!hasNonVpvPathway(config),
				("D2 Case A: pipeline_original_pathway stranded outside [vpv]\n" + FileText(vpv)).c_str());
			requireVpReads(path);
			{
				ConfigEditorWindow reopened(path, 0, true);
				QDialog& reopenedDlg = openVpv(reopened);
				require(pathwayValue(reopenedDlg).compare(QStringLiteral("off"), Qt::CaseInsensitive) == 0,
					"D2 Case A: reopened config did not stay on VP-V pathway");
				require(control<QWidget>(reopenedDlg, Vpv::ObjectName(QStringLiteral("content")))->isEnabled(),
					"D2 Case A: reopened vpv.content was disabled");
				requireDefaultGlobalActions(reopenedDlg, true,
					"D2 Case A: reopened config.shortcuts.global_actions lost VP-V default (state_report)");
			}
		}

		// Case B (same-input negative control): key ABSENT from [vpv] must still migrate legacy [vprenderer] = on.
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[general]\nrenderer: VP Renderer\n[vpv]\n[vprenderer]\npipeline_original_pathway: on\n");
			const QString vpv = VpvPath(path);
			{
				ConfigEditorWindow window(path, 0, true);
				QDialog& dlg = openVpv(window);
				require(pathwayValue(dlg).compare(QStringLiteral("on"), Qt::CaseInsensitive) == 0,
					"D2 Case B (negative control): absent [vpv] key did not migrate legacy [vprenderer]=on");
				require(!control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("content")))->isEnabled(),
					"D2 Case B (negative control): vpv.content was not disabled on Original pathway");
				requireDefaultGlobalActions(dlg, false,
					"D2 Case B (negative control): config.shortcuts.global_actions did not switch to Original default (none)");
				saveVpv(dlg);
			}
			ConfigFile config;
			require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh),
				"D2 Case B (negative control): cannot reload saved vpv.cfg");
			std::string v;
			require(config.TryGetString("vpv", "pipeline_original_pathway", v) &&
				QString::fromStdString(v).trimmed().compare(QStringLiteral("on"), Qt::CaseInsensitive) == 0,
				("D2 Case B (negative control): [vpv] pipeline_original_pathway did not migrate to 'on'\n" + FileText(vpv)).c_str());
			require(!config.TryGetString("vprenderer", "pipeline_original_pathway", v) &&
				!config.TryGetString("vprenderer.profile_1", "pipeline_original_pathway", v) &&
				!hasNonVpvPathway(config),
				("D2 Case B (negative control): legacy [vprenderer] key was not removed\n" + FileText(vpv)).c_str());
			requireVpReads(path);
		}

		// Case C (edge case): duplicate [vprenderer] pathway lines + whitespace-only explicit [vpv] key
		// + co-located rendering key (sdr_target_nits: 120) must preserve [vpv], strip every legacy duplicate,
		// and preserve co-located rendering settings.
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[general]\nrenderer: VP Renderer\n"
				"[vpv]\npipeline_original_pathway:   \n"
				"[vprenderer]\nsdr_target_nits: 120\n"
				"pipeline_original_pathway: on\n"
				"pipeline_original_pathway: on\n");
			const QString vpv = VpvPath(path);
			{
				ConfigEditorWindow window(path, 0, true);
				QDialog& dlg = openVpv(window);
				require(pathwayValue(dlg).compare(QStringLiteral("off"), Qt::CaseInsensitive) == 0,
					"D2 Case C: whitespace-only [vpv] key was overwritten by duplicate legacy [vprenderer]=on");
				require(control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("content")))->isEnabled(),
					"D2 Case C: vpv.content was disabled despite explicit whitespace-only [vpv] key");
				requireDefaultGlobalActions(dlg, true,
					"D2 Case C: config.shortcuts.global_actions did not retain VP-V default (state_report)");
				saveVpv(dlg);
			}
			ConfigFile config;
			require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh),
				"D2 Case C: cannot reload saved vpv.cfg");
			std::string v;
			const bool hasVpvKey = config.TryGetString("vpv", "pipeline_original_pathway", v);
			require(!hasVpvKey || QString::fromStdString(v).trimmed().isEmpty(),
				("D2 Case C: saved [vpv] pipeline_original_pathway was overwritten with '" + v + "'\n" + FileText(vpv)).c_str());
			require(!config.TryGetString("vprenderer", "pipeline_original_pathway", v) &&
				!config.TryGetString("vprenderer.profile_1", "pipeline_original_pathway", v) &&
				!hasNonVpvPathway(config),
				("D2 Case C: duplicate legacy pipeline_original_pathway survived outside [vpv]\n" + FileText(vpv)).c_str());
			ConfigFile hostCfg;
			require(hostCfg.Load(path.toStdString(), ConfigFile::ReadPolicy::Fresh),
				"D2 Case C: cannot reload host config");
			bool preservedNits = false;
			for (const std::string& section : hostCfg.GetSectionNames())
			{
				const std::string norm = ConfigFile::NormalizeName(section);
				if (norm != "vprenderer" && norm.rfind("vprenderer.", 0) != 0) continue;
				std::string nits;
				if (hostCfg.TryGetString(section, "sdr_target_nits", nits) && Vpv::SameValue(nits, "120"))
					preservedNits = true;
			}
			require(preservedNits,
				("D2 Case C: co-located sdr_target_nits: 120 was dropped during duplicate legacy pathway cleanup\n" + FileText(path)).c_str());
			requireVpReads(path);
			{
				ConfigEditorWindow reopened(path, 0, true);
				QDialog& reopenedDlg = openVpv(reopened);
				require(pathwayValue(reopenedDlg).compare(QStringLiteral("off"), Qt::CaseInsensitive) == 0,
					"D2 Case C: reopened config did not stay on VP-V pathway");
				require(control<QWidget>(reopenedDlg, Vpv::ObjectName(QStringLiteral("content")))->isEnabled(),
					"D2 Case C: reopened vpv.content was disabled");
				requireDefaultGlobalActions(reopenedDlg, true,
					"D2 Case C: reopened config.shortcuts.global_actions lost VP-V default (state_report)");
			}
		}
	}

	// Rule 8 Red Team (D3): VP-V and Dynamic Drive 1000 ms refresh timers must not tick while hidden,
	// must stop when an ACTIVE page is detached or hidden, must resume and run their live callbacks
	// after transient detach + timeout + re-attach, and must free cleanly with zero Vpv::State leaks.
	void testD3RefreshTimersSurviveTransientDetachWithoutFiringWhileHidden()
	{
		QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
		QCoreApplication::processEvents();
		QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
		QCoreApplication::processEvents();
		const int baseline = Vpv::LiveSectionStateCount();

		QTemporaryDir dir;
		const QString path = WriteFixture(dir, "[general]\nrenderer: VP Renderer\n[vprenderer.Default]\n");
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			auto* root = control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("section")));
			auto* fallbacks = control<QLabel>(dlg, Vpv::ObjectName(QStringLiteral("fallbacks")));
			auto* drivePages = control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("drivepage.pages")));
			auto* driveOffNote = control<QLabel>(dlg, Vpv::ObjectName(QStringLiteral("drivepage.off_note")));

			auto find1000msTimer = [](QObject* parent) -> QTimer*
			{
				for (QTimer* t : parent->findChildren<QTimer*>(QString(), Qt::FindDirectChildrenOnly))
					if (t->interval() == 1000) return t;
				return nullptr;
			};
			QTimer* rootTimer = find1000msTimer(fallbacks);
			QTimer* driveTimer = find1000msTimer(drivePages);
			require(rootTimer != nullptr, "D3: missing 1000 ms refresh QTimer on vpv.fallbacks");
			require(driveTimer != nullptr, "D3: missing 1000 ms refresh QTimer on vpv.drivepage.pages");

			// Hidden safety before show: neither timer may tick while the dialog is hidden.
			require(!root->isVisible() && !drivePages->isVisible(),
				"D3: expected vpv.section and vpv.drivepage.pages to start hidden before dlg.show()");
			require(!rootTimer->isActive(),
				"D3: vpv.fallbacks refresh timer is active while dialog is still hidden");
			require(!driveTimer->isActive(),
				"D3: vpv.drivepage.pages refresh timer is active while dialog is still hidden");

			// VP-V page: show FIRST -> verify ACTIVE -> detach ACTIVE root -> timeout -> re-attach -> verify callback -> hide ACTIVE root.
			{
				VpvConfigEditorAccess::SelectDialogPage(dlg, QStringLiteral("VP-V"));
				dlg.show();
				QCoreApplication::processEvents();
				require(root->isVisible(), "D3: vpv.section did not become visible on initial show");
				require(rootTimer->isActive(), "D3: vpv.fallbacks timer did not activate when VP-V page was shown");
				require(!driveTimer->isActive(),
					"D3: vpv.drivepage.pages timer should remain stopped while VP-V page is active");

				struct ScopedWidgetReattach
				{
					QWidget* widget = nullptr;
					QWidget* parent = nullptr;
					QLayout* layout = nullptr;
					bool attached = true;
					void Detach()
					{
						widget->setParent(nullptr);
						attached = false;
					}
					void Reattach()
					{
						if (attached || !widget) return;
						if (layout) layout->addWidget(widget);
						else if (parent) widget->setParent(parent);
						attached = true;
					}
					~ScopedWidgetReattach() { Reattach(); }
				};
				QWidget* origParent = root->parentWidget();
				QLayout* origLayout = origParent ? origParent->layout() : nullptr;
				require(origParent != nullptr, "D3: vpv.section has no parent widget before detach");
				ScopedWidgetReattach reattachRoot{ root, origParent, origLayout, true };
				reattachRoot.Detach();
				QCoreApplication::processEvents();
				require(!rootTimer->isActive(),
					"D3: detaching an ACTIVE vpv.section did not stop vpv.fallbacks timer");
				QMetaObject::invokeMethod(rootTimer, "timeout", Qt::DirectConnection);
				require(!rootTimer->isActive(),
					"D3: vpv.fallbacks timer restarted unexpectedly while vpv.section was detached");

				reattachRoot.Reattach();
				root->setVisible(true);
				VpvConfigEditorAccess::SelectDialogPage(dlg, QStringLiteral("VP-V"));
				dlg.show();
				QCoreApplication::processEvents();
				require(root->isVisible(), "D3: vpv.section did not become visible after re-attach and show");
				require(rootTimer->isActive(),
					"D3: vpv.fallbacks refresh timer did not restart after transient detach and re-attach");
				require(!driveTimer->isActive(),
					"D3: vpv.drivepage.pages timer should remain stopped while VP-V page is shown");

				// Unconditional callback proof (never silently skipped): mirror() must overwrite sentinel text.
				fallbacks->setText(QStringLiteral("D3-sentinel-before-tick"));
				QMetaObject::invokeMethod(rootTimer, "timeout", Qt::DirectConnection);
				require(fallbacks->text() != QStringLiteral("D3-sentinel-before-tick"),
					"D3: rootTimer timeout did not execute mirror() after re-attach");
				// F4: unconditional callback proof (no silent `if` skip).
				// When no in-process config.live.fallbacks label exists, mirror() MUST read Vpv::LiveFallbacksShm.
				// Restore empty SHM text via RAII guard so later tests are never polluted.
				struct ScopedShmReset
				{
					~ScopedShmReset() { Vpv::LiveFallbacksShm::Write(std::string()); }
				} shmReset;
				if (auto* liveFallbacks = window.findChild<QLabel*>(QStringLiteral("config.live.fallbacks")))
				{
					liveFallbacks->setText(QStringLiteral("Fallbacks engaged: D3 live probe"));
					QMetaObject::invokeMethod(rootTimer, "timeout", Qt::DirectConnection);
					require(fallbacks->text() == QStringLiteral("Fallbacks engaged: D3 live probe"),
						"D3: vpv.fallbacks timer callback did not mirror config.live.fallbacks after re-attach");
				}
				else
				{
					// Negative control: empty SHM + no in-process label shows graceful no-player message.
					require(Vpv::LiveFallbacksShm::Write(std::string()), "F4: LiveFallbacksShm::Write(empty) must succeed");
					QMetaObject::invokeMethod(rootTimer, "timeout", Qt::DirectConnection);
					require(fallbacks->text() == QStringLiteral("Fallbacks engaged: (no status from a running VP)"),
						"F4 negative control: empty SHM without in-process label must show no-status message");
					// Positive proof: LiveFallbacksShm round-trip feeds mirror() without an in-process label.
					const std::string probe = "Fallbacks engaged: F4 shm probe";
					require(Vpv::LiveFallbacksShm::Write(probe), "F4: LiveFallbacksShm::Write must succeed");
					std::string readBack;
					require(Vpv::LiveFallbacksShm::Read(readBack) && readBack == probe,
						"F4: LiveFallbacksShm::Read must return exact written heading");
					QMetaObject::invokeMethod(rootTimer, "timeout", Qt::DirectConnection);
					require(fallbacks->text() == QString::fromStdString(probe),
						"F4: vpv.fallbacks timer callback must mirror LiveFallbacksShm when config.live.fallbacks is absent");
				}
				require(rootTimer->isActive(),
					"D3: vpv.fallbacks timer stopped on timeout while visible and attached");

				// Negative control: hiding an ACTIVE VP-V page must stop rootTimer.
				dlg.hide();
				QCoreApplication::processEvents();
				require(!rootTimer->isActive(), "D3: ACTIVE vpv.fallbacks timer stayed active after dlg.hide()");
				require(!driveTimer->isActive(), "D3: vpv.drivepage.pages timer stayed active after dlg.hide()");
			}

			// Dynamic Drive page: show FIRST -> verify ACTIVE -> detach ACTIVE drivePages -> timeout -> re-attach -> verify callback -> hide ACTIVE drivePages.
			{
				VpvConfigEditorAccess::SelectDialogPage(dlg, QStringLiteral("Dynamic Drive"));
				dlg.show();
				QCoreApplication::processEvents();
				require(drivePages->isVisible(), "D3: vpv.drivepage.pages did not become visible on initial show");
				require(driveTimer->isActive(), "D3: vpv.drivepage.pages timer did not activate when Dynamic Drive page was shown");
				require(!rootTimer->isActive(),
					"D3: vpv.fallbacks timer should remain stopped while Dynamic Drive page is active");

				struct ScopedWidgetReattach
				{
					QWidget* widget = nullptr;
					QWidget* parent = nullptr;
					QLayout* layout = nullptr;
					bool attached = true;
					void Detach()
					{
						widget->setParent(nullptr);
						attached = false;
					}
					void Reattach()
					{
						if (attached || !widget) return;
						if (layout) layout->addWidget(widget);
						else if (parent) widget->setParent(parent);
						attached = true;
					}
					~ScopedWidgetReattach() { Reattach(); }
				};
				QWidget* origParent = drivePages->parentWidget();
				QLayout* origLayout = origParent ? origParent->layout() : nullptr;
				require(origParent != nullptr, "D3: vpv.drivepage.pages has no parent widget before detach");
				ScopedWidgetReattach reattachDrive{ drivePages, origParent, origLayout, true };
				reattachDrive.Detach();
				QCoreApplication::processEvents();
				require(!driveTimer->isActive(),
					"D3: detaching an ACTIVE vpv.drivepage.pages did not stop driveTimer");
				QMetaObject::invokeMethod(driveTimer, "timeout", Qt::DirectConnection);
				require(!driveTimer->isActive(),
					"D3: vpv.drivepage.pages timer restarted unexpectedly while detached");

				reattachDrive.Reattach();
				drivePages->setVisible(true);
				VpvConfigEditorAccess::SelectDialogPage(dlg, QStringLiteral("Dynamic Drive"));
				dlg.show();
				QCoreApplication::processEvents();
				require(drivePages->isVisible(), "D3: vpv.drivepage.pages did not become visible after re-attach and show");
				require(driveTimer->isActive(),
					"D3: vpv.drivepage.pages refresh timer did not restart after transient detach and re-attach");
				require(!rootTimer->isActive(),
					"D3: vpv.fallbacks timer did not stop when navigating away to Dynamic Drive");

				// Unconditional driveTimer callback proof: refreshReasons() must overwrite drivepage.off_note sentinel.
				driveOffNote->setText(QStringLiteral("D3-drive-sentinel-before-tick"));
				QMetaObject::invokeMethod(driveTimer, "timeout", Qt::DirectConnection);
				require(driveOffNote->text() != QStringLiteral("D3-drive-sentinel-before-tick"),
					"D3: driveTimer timeout did not execute refreshReasons() after re-attach");
				require(driveTimer->isActive(),
					"D3: vpv.drivepage.pages timer stopped on timeout while visible and attached");

				// Negative control: hiding an ACTIVE Dynamic Drive page must stop driveTimer.
				dlg.hide();
				QCoreApplication::processEvents();
				require(!driveTimer->isActive(), "D3: ACTIVE vpv.drivepage.pages timer stayed active after dlg.hide()");
				require(!rootTimer->isActive(), "D3: vpv.fallbacks timer stayed active after dlg.hide()");
			}

			// Live visible page-switch check (without hiding dialog): switching VP-V -> Dynamic Drive
			// must stop rootTimer and start driveTimer cleanly.
			{
				VpvConfigEditorAccess::SelectDialogPage(dlg, QStringLiteral("VP-V"));
				dlg.show();
				QCoreApplication::processEvents();
				require(root->isVisible() && rootTimer->isActive() && !driveTimer->isActive(),
					"D3: live page switch baseline expected VP-V timer active and Dynamic Drive timer stopped");
				VpvConfigEditorAccess::SelectDialogPage(dlg, QStringLiteral("Dynamic Drive"));
				QCoreApplication::processEvents();
				require(drivePages->isVisible() && driveTimer->isActive() && !rootTimer->isActive(),
					"D3: live page switch VP-V -> Dynamic Drive did not stop rootTimer and start driveTimer");
				dlg.hide();
				QCoreApplication::processEvents();
				require(!rootTimer->isActive() && !driveTimer->isActive(),
					"D3: timers stayed active after dlg.hide() following live page switch");
			}
		}
		QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
		QCoreApplication::processEvents();
		QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
		QCoreApplication::processEvents();
		require(Vpv::LiveSectionStateCount() == baseline,
			"D3: Vpv::LiveSectionStateCount() did not return to baseline after window destroy");
	}

	// Rule 8 Red Team (D4-D5): zero per-widget VP-V styles (including vpvChild sidebar leaves and
	// all vpv.section descendants), hoisted qApp stylesheet slices cleanly at the begin marker and
	// matches SectionStyleSheetForMode(), preserves focus/tab-bar/disabled-heading/note-specificity
	// cascade priority, keeps high-contrast free of color overrides, and keeps every VP-V selector scoped.
	void testD4D5StylesheetCascadePriorityAndZeroPerWidgetVpvStyles()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir, "[general]\nrenderer: VP Renderer\n[vprenderer.Default]\n");
		require(qApp != nullptr, "QApplication instance is missing");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);

		// 1. Zero per-widget stylesheets on vpvChild sidebar leaves (Dynamic Drive, Calibration)
		//    and on all VP-V descendants inside vpv.section (excluding Bill's bindChoiceField
		//    QAbstractItemView popups and visible Bill .reset_override buttons).
		int vpvChildCount = 0;
		for (QPushButton* btn : dlg.findChildren<QPushButton*>())
		{
			if (!btn->property("vpvChild").toBool()) continue;
			++vpvChildCount;
			require(btn->styleSheet().isEmpty(),
				("D4-D5: vpvChild sidebar button retains a per-widget stylesheet (" + S(btn->text()) + "): " + S(btn->styleSheet())).c_str());
		}
		require(vpvChildCount >= 2, "D4-D5: expected at least 2 vpvChild sidebar buttons (Dynamic Drive, Calibration)");

		auto* section = control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("section")));
		require(section->styleSheet().isEmpty(),
			("D4-D5: vpv.section itself retains a per-widget stylesheet: " + S(section->styleSheet())).c_str());
		int scannedVpvWidgets = 0;
		for (QWidget* w : section->findChildren<QWidget*>())
		{
			if (qobject_cast<QAbstractItemView*>(w) != nullptr) continue;
			const bool isVisibleBillReset = qobject_cast<QPushButton*>(w) != nullptr &&
				w->objectName().endsWith(QStringLiteral(".reset_override")) &&
				w->parentWidget() && !w->parentWidget()->isHidden();
			if (isVisibleBillReset) continue;
			++scannedVpvWidgets;
			require(w->styleSheet().isEmpty(),
				("D4-D5: widget inside vpv.section retains a per-widget stylesheet (" +
					std::string(w->metaObject()->className()) + " '" + S(w->objectName()) + "'): " +
					S(w->styleSheet())).c_str());
		}
		require(scannedVpvWidgets > 50,
			"D4-D5: unexpectedly few descendant widgets scanned inside vpv.section");
		for (const char* driveNote : { "drivepage.original_note", "drivepage.off_note" })
		{
			auto* note = control<QLabel>(dlg, Vpv::ObjectName(QString::fromLatin1(driveNote)));
			require(note->styleSheet().isEmpty(),
				(std::string("D4-D5: VpvSection Dynamic Drive note retains a per-widget stylesheet (") +
					driveNote + "): " + S(note->styleSheet())).c_str());
		}

		// 2. Slice qApp->styleSheet() strictly at /* vpv-section-style-begin */ (non-tautological boundary)
		//    and verify live wiring to Vpv::SectionStyleSheetForMode().
		const QString appSheet = qApp->styleSheet();
		const QString beginMarker = QStringLiteral("/* vpv-section-style-begin */");
		const int markerPos = appSheet.indexOf(beginMarker);
		require(markerPos >= 0,
			"D4-D5: qApp->styleSheet() is missing /* vpv-section-style-begin */ marker");
		const QString billSheet = appSheet.left(markerPos);
		const QString vpvSheet = appSheet.mid(markerPos);
		require(billSheet.contains(QStringLiteral("QLabel[help=\"true\"]")) && !billSheet.contains(QStringLiteral("[vpv")),
			"D4-D5 negative control: expected Bill's VpTheme rules (without [vpv) strictly before /* vpv-section-style-begin */");

		const QString dark = Vpv::SectionStyleSheetForMode(false);
		const QString hc = Vpv::SectionStyleSheetForMode(true);
		const bool expectHighContrast = !billSheet.contains(QLatin1Char('#'));
		require(vpvSheet.trimmed() == (expectHighContrast ? hc : dark).trimmed(),
			"D4-D5: installed qApp VP-V stylesheet does not match the active high-contrast/dark mode from SectionStyleSheetForMode()");

		// Structural CSS rule/declaration parser (eliminates comment/comma/pseudo-state regex loopholes).
		struct CssRule
		{
			QString selector;
			QString body;
		};
		auto parseCssRules = [](const QString& css, const char* label) -> std::vector<CssRule>
		{
			QString cleaned = css;
			cleaned.remove(QRegularExpression(QStringLiteral(R"(/\*[\s\S]*?\*/)")));
			std::vector<CssRule> rules;
			for (const QString& block : cleaned.split(QLatin1Char('}')))
			{
				const QString trimmed = block.trimmed();
				if (trimmed.isEmpty()) continue;
				const int brace = trimmed.indexOf(QLatin1Char('{'));
				require(brace > 0, (std::string("D4-D5 (") + label + "): malformed CSS rule: " + S(trimmed)).c_str());
				const QString selectorList = trimmed.left(brace);
				const QString body = trimmed.mid(brace + 1).trimmed();
				for (const QString& sel : selectorList.split(QLatin1Char(',')))
				{
					const QString s = sel.trimmed();
					require(!s.isEmpty(), (std::string("D4-D5 (") + label + "): empty selector in rule list").c_str());
					rules.push_back(CssRule{ s, body });
				}
			}
			return rules;
		};
		auto parseDecls = [](const QString& body) -> std::vector<std::pair<QString, QString>>
		{
			std::vector<std::pair<QString, QString>> decls;
			for (const QString& part : body.split(QLatin1Char(';')))
			{
				const QString t = part.trimmed();
				if (t.isEmpty()) continue;
				const int colon = t.indexOf(QLatin1Char(':'));
				if (colon <= 0) continue;
				decls.emplace_back(t.left(colon).trimmed(), t.mid(colon + 1).trimmed());
			}
			return decls;
		};
		auto findDeclValue = [&](const QString& body, const QString& propName) -> QString
		{
			QString result;
			for (const auto& kv : parseDecls(body))
				if (kv.first.compare(propName, Qt::CaseInsensitive) == 0) result = kv.second;
			return result;
		};
		auto hasPseudoState = [](const QString& sel) -> bool
		{
			QString s = sel;
			s.replace(QStringLiteral("::"), QString());
			return s.contains(QLatin1Char(':'));
		};
		auto requireAllSelectorsVpvScoped = [&](const std::vector<CssRule>& rules, int minRules, const char* label)
		{
			require(static_cast<int>(rules.size()) >= minRules,
				(std::string("D4-D5 (") + label + "): unexpectedly few CSS rules parsed: " + std::to_string(rules.size())).c_str());
			for (const CssRule& r : rules)
			{
				require(r.selector.contains(QStringLiteral("[vpv")),
					(std::string("D4-D5 (") + label + "): unscoped selector risks bleeding onto Bill's pages: " + S(r.selector)).c_str());
			}
		};

		const std::vector<CssRule> vpvRules = parseCssRules(vpvSheet, "qApp vpvSheet");
		const std::vector<CssRule> darkRules = parseCssRules(dark, "darkMode");
		const std::vector<CssRule> hcRules = parseCssRules(hc, "highContrast");
		requireAllSelectorsVpvScoped(vpvRules, 4, "qApp vpvSheet");
		requireAllSelectorsVpvScoped(darkRules, 10, "darkMode");
		requireAllSelectorsVpvScoped(hcRules, 4, "highContrast");

		// 3. Dark-mode cascade priority checks on parsed SectionStyleSheetForMode(false) rules.
		require(dark.contains(QLatin1Char('#')),
			"D4-D5 negative control: dark-mode VP-V stylesheet must carry dark theme hex colors that high-contrast omits");

		auto hasVpvChildPaddingRule = [&](const std::vector<CssRule>& rules) -> bool
		{
			for (const CssRule& r : rules)
			{
				if (r.selector.startsWith(QStringLiteral("QPushButton")) &&
					r.selector.contains(QStringLiteral("[vpvChild=\"true\"]")) &&
					!hasPseudoState(r.selector) &&
					!findDeclValue(r.body, QStringLiteral("padding-left")).isEmpty())
					return true;
			}
			return false;
		};
		require(hasVpvChildPaddingRule(darkRules),
			"D4-D5: dark-mode VP-V stylesheet is missing a hoisted QPushButton[vpvChild=\"true\"] padding-left rule");

		bool hasPairErrorColor = false;
		for (const CssRule& r : darkRules)
		{
			if (r.selector.contains(QStringLiteral("QLineEdit[vpvPairError=\"true\"]")) &&
				!hasPseudoState(r.selector))
			{
				const QColor c(findDeclValue(r.body, QStringLiteral("color")));
				if (c.isValid()) { hasPairErrorColor = true; break; }
			}
		}
		require(hasPairErrorColor,
			"D4-D5: dark-mode VP-V stylesheet is missing a valid color on QLineEdit[vpvPairError=\"true\"]");

		// Preserve visible :focus border on QToolButton[profileSection="true"]:focus (not clobbering VpTheme.cpp:244).
		require(appSheet.contains(QStringLiteral("QToolButton[profileSection=\"true\"]:focus")),
			"D4-D5: QToolButton[profileSection=\"true\"]:focus is missing from qApp->styleSheet()");
		bool overridesProfileSection = false;
		bool preservesProfileSectionFocus = false;
		for (const CssRule& r : darkRules)
		{
			if (r.selector.contains(QStringLiteral("QToolButton[profileSection=\"true\"]")) &&
				!hasPseudoState(r.selector))
			{
				overridesProfileSection = true;
			}
			if (r.selector.contains(QStringLiteral("QWidget[vpvSection=\"true\"]")) &&
				r.selector.contains(QStringLiteral("QToolButton[profileSection=\"true\"]:focus")) &&
				!r.selector.contains(QStringLiteral(":hover")) &&
				!r.selector.contains(QStringLiteral(":disabled")))
			{
				const QString border = findDeclValue(r.body, QStringLiteral("border"));
				const QStringList parts = border.split(QRegularExpression(QStringLiteral(R"(\s+)")), Qt::SkipEmptyParts);
				if (parts.size() >= 3 &&
					parts[0].compare(QStringLiteral("1px"), Qt::CaseInsensitive) == 0 &&
					parts[1].compare(QStringLiteral("solid"), Qt::CaseInsensitive) == 0)
				{
					const QColor bc(parts[2]);
					if (bc.isValid() && bc.alpha() > 0) preservesProfileSectionFocus = true;
				}
			}
		}
		require(!overridesProfileSection || preservesProfileSectionFocus,
			"D4-D5: dark-mode VP-V stylesheet overrides QToolButton[profileSection=\"true\"] without preserving visible 1px solid :focus border");

		// Explicit QTabBar QToolButton rule under vpvSection with a valid foreground color.
		bool hasTabBarToolButtonColor = false;
		for (const CssRule& r : darkRules)
		{
			if (r.selector.contains(QStringLiteral("QWidget[vpvSection=\"true\"]")) &&
				(r.selector.contains(QStringLiteral("QTabBar QToolButton")) ||
					r.selector.contains(QStringLiteral("QTabBar > QToolButton"))) &&
				!hasPseudoState(r.selector))
			{
				if (QColor(findDeclValue(r.body, QStringLiteral("color"))).isValid())
				{
					hasTabBarToolButtonColor = true;
					break;
				}
			}
		}
		require(hasTabBarToolButtonColor,
			"D4-D5: dark-mode VP-V stylesheet is missing a QWidget[vpvSection=\"true\"] QTabBar QToolButton rule with a valid color");

		// Enabled vs :disabled dimming verification for vpvCardHeading and vpvSetBy (extracted directly
		// from winning enabled and matching :disabled rules by lightness, respecting vpvSection specificity).
		auto requireDimmedDisabledLabel = [&](const char* prop, bool requireScopedDisabled)
		{
			const QString token = QStringLiteral("QLabel[%1=\"true\"]").arg(QString::fromLatin1(prop));
			const QString disabledToken = token + QStringLiteral(":disabled");
			QColor enabledColor;
			int enabledSpec = -1;
			for (const CssRule& r : darkRules)
			{
				if (!r.selector.contains(token) || hasPseudoState(r.selector)) continue;
				const QColor c(findDeclValue(r.body, QStringLiteral("color")));
				if (!c.isValid()) continue;
				const int spec = r.selector.contains(QStringLiteral("QWidget[vpvSection=\"true\"]")) ? 2 : 1;
				if (spec >= enabledSpec) { enabledSpec = spec; enabledColor = c; }
			}
			require(enabledColor.isValid(),
				(std::string("D4-D5: dark-mode VP-V stylesheet is missing an enabled color rule for ") + prop).c_str());

			const bool needScopedDisabled = requireScopedDisabled || (enabledSpec >= 2);
			QColor disabledColor;
			int disabledSpec = -1;
			for (const CssRule& r : darkRules)
			{
				if (!r.selector.contains(disabledToken) ||
					r.selector.contains(QStringLiteral(":hover")) ||
					r.selector.contains(QStringLiteral(":focus")))
					continue;
				const bool scoped = r.selector.contains(QStringLiteral("QWidget[vpvSection=\"true\"]"));
				if (needScopedDisabled && !scoped) continue;
				const QColor c(findDeclValue(r.body, QStringLiteral("color")));
				if (!c.isValid()) continue;
				const int spec = scoped ? 2 : 1;
				if (spec >= disabledSpec) { disabledSpec = spec; disabledColor = c; }
			}
			require(disabledColor.isValid(),
				(std::string("D4-D5: dark-mode VP-V stylesheet is missing a matching :disabled color rule for ") + prop).c_str());
			require(disabledColor.lightness() < enabledColor.lightness(),
				(std::string("D4-D5: dark-mode :disabled color for ") + prop + " does not dim below its enabled color").c_str());
		};
		requireDimmedDisabledLabel("vpvCardHeading", true);
		requireDimmedDisabledLabel("vpvSetBy", false);

		// vpvPrecisionNote, vpvOriginalNote, vpvOffNote scoped under QWidget[vpvSection="true"] with a
		// valid foreground color (strictly higher specificity than VpTheme's QLabel[help="true"]),
		// AND verified against the live widgets and their vpvSection ancestor (zero dead CSS).
		for (const char* prop : { "vpvPrecisionNote", "vpvOriginalNote", "vpvOffNote" })
		{
			const QString token = QStringLiteral("QLabel[%1=\"true\"]").arg(QString::fromLatin1(prop));
			bool foundValidNoteColor = false;
			for (const CssRule& r : darkRules)
			{
				if (r.selector.contains(QStringLiteral("QWidget[vpvSection=\"true\"]")) &&
					r.selector.contains(token) &&
					!hasPseudoState(r.selector) &&
					QColor(findDeclValue(r.body, QStringLiteral("color"))).isValid())
				{
					foundValidNoteColor = true;
					break;
				}
			}
			require(foundValidNoteColor,
				(std::string("D4-D5: ") + prop + " is missing a vpvSection-scoped QLabel valid color rule").c_str());
		}
		auto hasVpvSectionAncestor = [](const QWidget* w) -> bool
		{
			for (const QWidget* anc = w ? w->parentWidget() : nullptr; anc; anc = anc->parentWidget())
				if (anc->property("vpvSection").toBool()) return true;
			return false;
		};
		const std::pair<const char*, const char*> liveNoteChecks[] = {
			{ "full_precision.note", "vpvPrecisionNote" },
			{ "original_note", "vpvOriginalNote" },
			{ "drivepage.original_note", "vpvOriginalNote" },
			{ "drivepage.off_note", "vpvOffNote" },
		};
		for (const auto& nc : liveNoteChecks)
		{
			auto* label = control<QLabel>(dlg, Vpv::ObjectName(QString::fromLatin1(nc.first)));
			require(label->property(nc.second).toBool(),
				(std::string("D4-D5: live note widget vpv.") + nc.first + " lacks property " + nc.second + "=true").c_str());
			require(hasVpvSectionAncestor(label),
				(std::string("D4-D5: live note widget vpv.") + nc.first + " has no QWidget[vpvSection=\"true\"] ancestor").c_str());
		}

		// 4. D4 high-contrast mode verification via parsed SectionStyleSheetForMode(true) declarations:
		//    zero color/gradient declarations, background strictly transparent, border/outline strictly 0/0px/none.
		require(!hc.isEmpty(), "D4-D5: high-contrast VP-V stylesheet must not be empty");
		require(hc.contains(beginMarker) && hc.contains(QStringLiteral("/* vpv-section-style */")),
			"D4-D5: high-contrast VP-V stylesheet is missing begin/end style markers");
		for (const CssRule& r : hcRules)
		{
			for (const auto& kv : parseDecls(r.body))
			{
				const QString& key = kv.first;
				const QString& val = kv.second;
				require(!key.contains(QStringLiteral("color"), Qt::CaseInsensitive),
					("D4-D5: high-contrast rule sets forbidden color property (" + S(key) + ": " + S(val) + ")").c_str());
				require(!val.contains(QLatin1Char('#')) &&
					!val.contains(QStringLiteral("rgb("), Qt::CaseInsensitive) &&
					!val.contains(QStringLiteral("rgba("), Qt::CaseInsensitive) &&
					!val.contains(QStringLiteral("hsl("), Qt::CaseInsensitive) &&
					!val.contains(QStringLiteral("hsla("), Qt::CaseInsensitive) &&
					!val.contains(QStringLiteral("hsv("), Qt::CaseInsensitive) &&
					!val.contains(QStringLiteral("hsva("), Qt::CaseInsensitive) &&
					!val.contains(QStringLiteral("gradient("), Qt::CaseInsensitive),
					("D4-D5: high-contrast rule contains forbidden color/gradient literal (" + S(key) + ": " + S(val) + ")").c_str());
				if (key.compare(QStringLiteral("background"), Qt::CaseInsensitive) == 0)
				{
					require(val.compare(QStringLiteral("transparent"), Qt::CaseInsensitive) == 0,
						("D4-D5: high-contrast background must be strictly transparent, got: " + S(val)).c_str());
				}
				const QString lowerKey = key.toLower();
				if (lowerKey == QStringLiteral("border") ||
					lowerKey == QStringLiteral("border-top") ||
					lowerKey == QStringLiteral("border-right") ||
					lowerKey == QStringLiteral("border-bottom") ||
					lowerKey == QStringLiteral("border-left") ||
					lowerKey == QStringLiteral("outline"))
				{
					const QString lowerVal = val.toLower();
					require(lowerVal == QStringLiteral("0") ||
						lowerVal == QStringLiteral("0px") ||
						lowerVal == QStringLiteral("none"),
						("D4-D5: high-contrast " + S(key) + " must be 0/0px/none, got: " + S(val)).c_str());
				}
			}
		}
		require(hasVpvChildPaddingRule(hcRules),
			"D4-D5: high-contrast VP-V stylesheet is missing structural QPushButton[vpvChild=\"true\"] padding-left rule");
	}

	// Rule 8 Red Team (Item 5): hidden VP-V combo popups intercept queued QComboBoxListView MetaCalls
	// during shell rebuilds (while unfiltered Bill combos prove the Qt hazard is real), model mutations
	// on closed VP-V combos never busy-spin delayedLayout timers, hidden vpvRow .reset_override buttons
	// carry zero per-widget stylesheets, and coalesced VP-V combos lay out items, scrollbars, and open
	// interactive selection cleanly on showPopup().
	void testItem5HiddenVpvComboPopupsCoalesceEventsAndSyncOnShow()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir,
			"[general]\nrenderer: VP Renderer\n[vprenderer.Default]\ndetail_pulse_stabilise: on\n");
		require(qApp != nullptr, "QApplication instance is missing");

		ConfigEditorWindow window(path, 0, true);
		QCoreApplication::processEvents();
		window.setRendererDiscoveryForTesting({
			QStringLiteral("VP Renderer"),
			QStringLiteral("DirectShow - madVR"),
			QStringLiteral("DirectShow - Video Renderer"),
			QStringLiteral("DirectShow - Video Mixing Renderer 9") }, {
			QStringLiteral("VP Renderer"),
			QStringLiteral("DirectShow - madVR") });
		QDialog& dlg = openVpv(window);
		QCoreApplication::processEvents();
		auto* pages = control<QStackedWidget>(window, QStringLiteral("settingsPages"));
		require(pages->count() > 7, "Item 5: settingsPages has fewer than 8 pages");
		pages->setCurrentIndex(7);
		auto* hideLegacyRenderers = control<QCheckBox>(window, QStringLiteral("config.general.hide_legacy_renderers"));

		auto isVpvCombo = [&dlg](QComboBox* combo) -> bool
		{
			return combo != nullptr && dlg.isAncestorOf(combo);
		};

		int billComboMetaCalls = 0;
		int vpvComboMetaCalls = 0;
		struct ComboMetaCallSpy : QObject
		{
			std::function<bool(QComboBox*)> classifyVpv;
			int* billCount = nullptr;
			int* vpvCount = nullptr;
			bool eventFilter(QObject* receiver, QEvent* event) override
			{
				if (event && event->type() == QEvent::MetaCall && receiver && receiver->metaObject() &&
					std::strcmp(receiver->metaObject()->className(), "QComboBoxListView") == 0)
				{
					QComboBox* owner = nullptr;
					for (QObject* p = receiver->parent(); p; p = p->parent())
					{
						if (auto* cb = qobject_cast<QComboBox*>(p))
						{
							owner = cb;
							break;
						}
					}
					if (owner)
					{
						if (classifyVpv(owner)) ++(*vpvCount);
						else ++(*billCount);
					}
				}
				return QObject::eventFilter(receiver, event);
			}
		};
		struct ObjectEventFilterGuard
		{
			QObject* target = nullptr;
			QObject* filter = nullptr;
			ObjectEventFilterGuard(QObject* t, QObject* f) : target(t), filter(f)
			{
				if (target && filter) target->installEventFilter(filter);
			}
			~ObjectEventFilterGuard()
			{
				if (target && filter) target->removeEventFilter(filter);
			}
		};

		auto* rendererCombo = control<QComboBox>(window, QStringLiteral("config.general.renderer"));
		auto* rendererListView = qobject_cast<QListView*>(rendererCombo->view());
		require(rendererListView != nullptr, "Item 5: config.general.renderer does not use a QListView");
		auto countVisibleRows = [](QComboBox* cb, QListView* lv)
		{
			int n = 0;
			for (int i = 0; i < cb->count(); ++i)
				if (!lv->isRowHidden(i)) ++n;
			return n;
		};
		require(hideLegacyRenderers->isChecked(),
			"Item 5: expected hide_legacy_renderers to start checked before toggling false");
		const int visibleRenderersBefore = countVisibleRows(rendererCombo, rendererListView);

		qint64 toggleElapsedMs = 0;
		std::uint64_t deferredBefore = 0;
		std::uint64_t deferredAfter = 0;
		{
			ComboMetaCallSpy spy;
			spy.classifyVpv = isVpvCombo;
			spy.billCount = &billComboMetaCalls;
			spy.vpvCount = &vpvComboMetaCalls;
			ObjectEventFilterGuard guard(qApp, &spy);
			deferredBefore = Vpv::DeferredHiddenPopupEventCount();
			QElapsedTimer toggleTimer;
			toggleTimer.start();
			hideLegacyRenderers->setChecked(false);
			VpvConfigEditorAccess::RebuildVpvDialog(dlg);
			QCoreApplication::processEvents();
			toggleElapsedMs = toggleTimer.elapsed();
			deferredAfter = Vpv::DeferredHiddenPopupEventCount();
		}
		require(!hideLegacyRenderers->isChecked(),
			"Item 5: hide_legacy_renderers did not uncheck after setChecked(false)");
		const int visibleRenderersAfter = countVisibleRows(rendererCombo, rendererListView);
		require(visibleRenderersAfter > visibleRenderersBefore,
			("Item 5: unchecking hide_legacy_renderers did not reveal legacy renderers (before=" +
				std::to_string(visibleRenderersBefore) + ", after=" + std::to_string(visibleRenderersAfter) + ")").c_str());
		const std::uint64_t deferredDelta = deferredAfter - deferredBefore;

		// 1. In-test negative control: unfiltered Bill combos genuinely incur >= 50 QComboBoxListView MetaCalls
		//    (after H3 moved VP-V combos off Bill's window and DetachStagedDuplicate stopped leaking orphan VP-V
		//    MetaCalls into Bill's count, ~56 genuine Bill-window combo MetaCalls remain).
		require(billComboMetaCalls >= 50,
			("Item 5 negative control failed: expected >= 50 Bill QComboBoxListView MetaCalls during shell rebuild, got " +
				std::to_string(billComboMetaCalls) + " (vpv=" + std::to_string(vpvComboMetaCalls) + ")").c_str());

		// 2. Aligned MetaCall interception + Rule 4 observability + latency bound:
		//    qApp's spy and deferredBefore/deferredAfter bracket the exact same event-drain window;
		//    both vpvComboMetaCalls and deferredDelta must be > 0, and every VP-V MetaCall reaching
		//    the loop must be intercepted by HiddenComboPopupCoalescer.
		require(vpvComboMetaCalls > 0,
			("Item 5 non-vacuous guard: expected > 0 VP-V QComboBoxListView MetaCalls reaching event loop during drain, got " +
				std::to_string(vpvComboMetaCalls) + " (bill=" + std::to_string(billComboMetaCalls) + ")").c_str());
		require(deferredDelta > 0,
			("Item 5 Rule 4 observability: expected > 0 deferred hidden popup events during drain, got " +
				std::to_string(deferredDelta) + " (before=" + std::to_string(deferredBefore) +
				", after=" + std::to_string(deferredAfter) + ")").c_str());
		require(deferredDelta == static_cast<std::uint64_t>(vpvComboMetaCalls),
			("Item 5 interception mismatch: deferredDelta=" + std::to_string(deferredDelta) +
				" != vpvComboMetaCalls=" + std::to_string(vpvComboMetaCalls) +
				" (expected exact 1-to-1 interception of closed VP-V QComboBoxListView MetaCalls)").c_str());
		require(toggleElapsedMs < 250,
			("Item 5 latency bound: hideLegacyRenderers toggle + processEvents took " +
				std::to_string(toggleElapsedMs) + " ms (limit < 250 ms)").c_str());

		// 2b. Independent closed-popup MetaCall suppression proof across EVERY closed combo in window
		//     + symmetric Bill negative control (ZERO reliance on production's own counter):
		//     queue a real MetaCall to every closed combo's existing QAbstractItemView, drain once,
		//     and verify 100% of VP-V combos suppressed it while 100% of Bill combos delivered it.
		{
			struct ClosedMetaCallProbe
			{
				QString name;
				bool delivered = false;
			};
			std::deque<ClosedMetaCallProbe> vpvProbes;
			std::deque<ClosedMetaCallProbe> billProbes;
			for (QComboBox* cb : window.findChildren<QComboBox*>())
			{
				QAbstractItemView* v = cb->findChild<QAbstractItemView*>();
				if (!v || v->isVisible()) continue;
				const QString label = cb->objectName().isEmpty() ? QStringLiteral("<unnamed>") : cb->objectName();
				auto& bucket = isVpvCombo(cb) ? vpvProbes : billProbes;
				bucket.push_back(ClosedMetaCallProbe{ label, false });
				bool* deliveredPtr = &bucket.back().delivered;
				QMetaObject::invokeMethod(v, [deliveredPtr]() { *deliveredPtr = true; }, Qt::QueuedConnection);
			}
			QCoreApplication::processEvents();
			require(vpvProbes.size() >= 100,
				("Item 5 closed-suppression probe: expected >= 100 closed VP-V combos, found " +
					std::to_string(vpvProbes.size())).c_str());
			require(billProbes.size() >= 20,
				("Item 5 closed-suppression negative control: expected >= 20 closed Bill combos, found " +
					std::to_string(billProbes.size())).c_str());
			for (const ClosedMetaCallProbe& p : vpvProbes)
			{
				require(!p.delivered,
					("Item 5: closed VP-V popup view failed to suppress queued MetaCall on " + S(p.name)).c_str());
			}
			for (const ClosedMetaCallProbe& p : billProbes)
			{
				require(p.delivered,
					("Item 5 negative control: closed Bill popup view did not deliver queued MetaCall on " + S(p.name)).c_str());
			}
		}

		// 3. BLOCKER #1 busy-spin regression check + in-test negative control:
		//    Phase 1 simulates swallowing QEvent::Timer on profileView and proves Qt's delayedLayout
		//    0-ms timer genuinely busy-spins across 3 consecutive passes; Phase 2 removes the swallow
		//    filter and proves production's coalescer lets delayedLayout fire once and settle to 0.
		{
			auto* profileCombo = control<QComboBox>(dlg, Vpv::ObjectName(QStringLiteral("profile")));
			QAbstractItemView* profileView = profileCombo->view();
			require(profileView != nullptr && !profileView->isVisible(),
				"Item 5 busy-spin check: expected vpv.profile popup view to be hidden");

			std::vector<std::pair<QString, QVariant>> savedItems;
			savedItems.reserve(static_cast<size_t>(profileCombo->count()));
			for (int i = 0; i < profileCombo->count(); ++i)
				savedItems.emplace_back(profileCombo->itemText(i), profileCombo->itemData(i));
			require(!savedItems.empty(), "Item 5 busy-spin check: vpv.profile has no items to mutate");
			const int savedIdx = profileCombo->currentIndex();

			struct ViewTimerSpy : QObject
			{
				int timerEvents = 0;
				bool eventFilter(QObject* receiver, QEvent* event) override
				{
					if (event && event->type() == QEvent::Timer) ++timerEvents;
					return QObject::eventFilter(receiver, event);
				}
			};
			struct SwallowTimerFilter : QObject
			{
				bool eventFilter(QObject* receiver, QEvent* event) override
				{
					if (event && event->type() == QEvent::Timer) return true;
					return QObject::eventFilter(receiver, event);
				}
			};
			ViewTimerSpy timerSpy;

			// Phase 1 (negative control): install SwallowTimerFilter first, then timerSpy second so
			// timerSpy runs first and observes every spin tick before SwallowTimerFilter consumes it.
			{
				SwallowTimerFilter swallow;
				ObjectEventFilterGuard swallowGuard(profileView, &swallow);
				ObjectEventFilterGuard spyGuard(profileView, &timerSpy);
				{
					const QSignalBlocker blocker(profileCombo);
					profileCombo->addItem(QStringLiteral("busy_spin_probe"), QStringLiteral("probe"));
					profileCombo->clear();
					for (const auto& item : savedItems)
						profileCombo->addItem(item.first, item.second);
					profileCombo->setCurrentIndex(savedIdx);
				}
				int badPassTimers[3] = {};
				for (int pass = 0; pass < 3; ++pass)
				{
					timerSpy.timerEvents = 0;
					QCoreApplication::processEvents();
					badPassTimers[pass] = timerSpy.timerEvents;
				}
				require(badPassTimers[0] > 0 && badPassTimers[1] > 0 && badPassTimers[2] > 0,
					("Item 5 busy-spin negative control: swallowing QEvent::Timer did not trigger delayedLayout spin "
						"(badPasses=[" + std::to_string(badPassTimers[0]) + "," +
						std::to_string(badPassTimers[1]) + "," + std::to_string(badPassTimers[2]) + "])").c_str());
			}

			// Phase 2 (production behavior): without SwallowTimerFilter, delayedLayout fires and stops cleanly.
			{
				ObjectEventFilterGuard spyGuard(profileView, &timerSpy);
				int passTimers[5] = {};
				for (int pass = 0; pass < 5; ++pass)
				{
					timerSpy.timerEvents = 0;
					QCoreApplication::processEvents();
					passTimers[pass] = timerSpy.timerEvents;
				}
				require(passTimers[0] + passTimers[1] > 0,
					("Item 5 busy-spin check: delayedLayout timer did not fire and clear after removing swallow filter "
						"(passes=[" + std::to_string(passTimers[0]) + "," + std::to_string(passTimers[1]) + "])").c_str());
				require(passTimers[2] == 0 && passTimers[3] == 0 && passTimers[4] == 0,
					("Item 5 busy-spin regression: hidden VP-V QAbstractItemView kept receiving QEvent::Timer "
						"(passes=[" + std::to_string(passTimers[0]) + "," + std::to_string(passTimers[1]) + "," +
						std::to_string(passTimers[2]) + "," + std::to_string(passTimers[3]) + "," +
						std::to_string(passTimers[4]) + "])").c_str());
			}
		}

		// 4. Hidden vpvRow .reset_override positive-count guard + zero per-widget stylesheets + Bill negative control.
		int hiddenVpvResetTotal = 0;
		int hiddenVpvResetStyled = 0;
		int visibleBillResetStyled = 0;
		for (QPushButton* btn : window.findChildren<QPushButton*>())
		{
			if (!btn->objectName().endsWith(QStringLiteral(".reset_override"))) continue;
			const QWidget* holder = btn->parentWidget();
			const bool isHiddenVpvReset = holder && holder->isHidden() &&
				(qobject_cast<const QComboBox*>(holder->parentWidget()) != nullptr);
			if (isHiddenVpvReset)
			{
				++hiddenVpvResetTotal;
				if (!btn->styleSheet().isEmpty()) ++hiddenVpvResetStyled;
			}
			else if (holder && !holder->isHidden() && !btn->styleSheet().isEmpty())
			{
				++visibleBillResetStyled;
			}
		}
		require(hiddenVpvResetTotal > 0,
			"Item 5 non-vacuous guard failed: expected > 0 hidden vpvRow .reset_override buttons");
		require(visibleBillResetStyled > 0,
			"Item 5 negative control failed: expected at least one visible Bill .reset_override button to retain its stylesheet");
		require(hiddenVpvResetStyled == 0,
			("Item 5: found " + std::to_string(hiddenVpvResetStyled) + " of " + std::to_string(hiddenVpvResetTotal) +
				" hidden vpvRow .reset_override buttons retaining non-empty stylesheets").c_str());

		// 5. Real show-sync proof on 3 combos (header, VP-V toggle with forced overflow scrollbar,
		//    and moved config.vprenderer.* VP-V combo with >= 4 items): verify layout rects, vertical
		//    scrollbar sync on overflow, and non-suppression of events while popup is open.
		VpvConfigEditorAccess::SelectDialogPage(dlg, QStringLiteral("VP-V"));
		dlg.show();
		QCoreApplication::processEvents();
		auto* pathway = control<QComboBox>(dlg, Vpv::ObjectName(QStringLiteral("pathway")));
		auto* units = control<QTabWidget>(dlg, Vpv::ObjectName(QStringLiteral("units")));
		auto* repairTab = control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("repair")));
		auto* scalingTab = control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("scaling")));
		auto* cutSoftReset = control<QComboBox>(dlg, Vpv::ObjectName(QStringLiteral("repair.cut_soft_reset")));
		auto* chromaVpv = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.scaling.chroma_upscaler.vpv"));

		auto verifyPopupSync = [](QComboBox* combo, const char* label, int minItems)
		{
			require(combo->count() >= minItems,
				(std::string("Item 5 show-sync: combo has too few items (") + std::to_string(combo->count()) +
					" < " + std::to_string(minItems) + "): " + label).c_str());

			combo->showPopup();
			QCoreApplication::processEvents();
			QAbstractItemView* view = combo->view();
			require(view && view->isVisible(),
				(std::string("Item 5 show-sync: popup view did not become visible on showPopup(): ") + label).c_str());
			require(view->width() > 0 && view->height() > 0,
				(std::string("Item 5 show-sync: popup view has degenerate geometry: ") + label).c_str());
			const auto* listView = qobject_cast<QListView*>(view);
			int rowA = -1;
			int rowB = -1;
			for (int r = 0; r < combo->count(); ++r)
			{
				if (listView && listView->isRowHidden(r)) continue;
				if (rowA < 0) rowA = r;
				else { rowB = r; break; }
			}
			require(rowA >= 0 && rowB > rowA,
				(std::string("Item 5 show-sync: fewer than 2 non-hidden popup rows on ") + label).c_str());
			const QRect r0 = view->visualRect(combo->model()->index(rowA, 0));
			const QRect r1 = view->visualRect(combo->model()->index(rowB, 0));
			require(!r0.isEmpty() && !r1.isEmpty() && r0.bottom() < r1.top(),
				(std::string("Item 5 show-sync: unlaid-out or overlapping item visualRects on ") + label).c_str());

			// Direct MetaCall delivery check while open: coalescer must NOT suppress QEvent::MetaCall on
			// an actively open popup view.
			bool openMetaCallDelivered = false;
			QMetaObject::invokeMethod(view, [&openMetaCallDelivered]() { openMetaCallDelivered = true; }, Qt::QueuedConnection);
			QCoreApplication::processEvents();
			require(openMetaCallDelivered,
				(std::string("Item 5 show-sync: coalescer suppressed MetaCall on open popup view: ") + label).c_str());

			// Interactive selection while open: open popup view must genuinely track the selection.
			const int origIdx = combo->currentIndex();
			const int altIdx = (origIdx == rowA) ? rowB : rowA;
			combo->setCurrentIndex(altIdx);
			QCoreApplication::processEvents();
			require(view->isVisible() && combo->currentIndex() == altIdx && view->currentIndex().row() == altIdx,
				(std::string("Item 5 show-sync: open popup view did not track interactive selection on ") + label).c_str());
			combo->setCurrentIndex(origIdx);
			QCoreApplication::processEvents();

			combo->hidePopup();
			QCoreApplication::processEvents();
			bool postHideDelivered = false;
			QMetaObject::invokeMethod(view, [&postHideDelivered]() { postHideDelivered = true; }, Qt::QueuedConnection);
			QCoreApplication::processEvents();
			require(!postHideDelivered,
				(std::string("Item 5 show-sync: coalescer did not re-engage after hidePopup() on ") + label).c_str());
		};

		verifyPopupSync(pathway, "vpv.pathway", 2);
		units->setCurrentWidget(repairTab);
		QCoreApplication::processEvents();
		verifyPopupSync(cutSoftReset, "vpv.repair.cut_soft_reset", 3);
		units->setCurrentWidget(scalingTab);
		QCoreApplication::processEvents();
		verifyPopupSync(chromaVpv, "config.vprenderer.scaling.chroma_upscaler.vpv", 4);

		// Genuine Fusion-overflowing scrollbar sync check (matching ConfigEditorWindowTests.cpp:1291):
		// in Qt 6 Fusion (SH_ComboBox_Popup == true), a popup overflows only when its item height
		// exceeds screen height; add 60 items while closed, then open and assert verticalScrollBar syncs.
		{
			auto* profileCombo = control<QComboBox>(dlg, Vpv::ObjectName(QStringLiteral("profile")));
			std::vector<std::pair<QString, QVariant>> savedItems;
			savedItems.reserve(static_cast<size_t>(profileCombo->count()));
			for (int i = 0; i < profileCombo->count(); ++i)
				savedItems.emplace_back(profileCombo->itemText(i), profileCombo->itemData(i));
			const int savedIdx = profileCombo->currentIndex();
			struct RestoreProfileCombo
			{
				QComboBox* cb;
				const std::vector<std::pair<QString, QVariant>>* items;
				int idx;
				~RestoreProfileCombo()
				{
					if (!cb) return;
					cb->hidePopup();
					const QSignalBlocker blocker(cb);
					cb->clear();
					for (const auto& it : *items) cb->addItem(it.first, it.second);
					cb->setCurrentIndex(idx);
				}
			} restoreGuard{ profileCombo, &savedItems, savedIdx };

			{
				const QSignalBlocker blocker(profileCombo);
				for (int i = 0; i < 60; ++i)
					profileCombo->addItem(QStringLiteral("Overflow probe %1").arg(i), QStringLiteral("probe_%1").arg(i));
			}
			QCoreApplication::processEvents();

			profileCombo->showPopup();
			QCoreApplication::processEvents();
			QAbstractItemView* view = profileCombo->view();
			require(view && view->isVisible(),
				"Item 5 overflow show-sync: vpv.profile popup view did not become visible");
			require(view->width() > 0 && view->height() > 0,
				"Item 5 overflow show-sync: vpv.profile popup view has degenerate geometry");
			QScrollBar* bar = view->verticalScrollBar();
			require(bar != nullptr && bar->maximum() > 0,
				"Item 5 overflow show-sync: verticalScrollBar did not sync maximum > 0 on 60-item Fusion popup");
			if (view->verticalScrollBarPolicy() != Qt::ScrollBarAlwaysOff)
			{
				require(bar->isVisible(),
					"Item 5 overflow show-sync: verticalScrollBar is not visible when policy allows scrollbars");
			}
			else
			{
				QWidget* container = view->parentWidget();
				require(container != nullptr,
					"Item 5 overflow show-sync: popup view has no container parent under ScrollBarAlwaysOff");
				bool hasVisibleScroller = false;
				for (QWidget* child : container->findChildren<QWidget*>())
				{
					if (child->metaObject() &&
						std::strcmp(child->metaObject()->className(), "QComboBoxPrivateScroller") == 0 &&
						child->isVisible())
					{
						hasVisibleScroller = true;
						break;
					}
				}
				require(hasVisibleScroller,
					"Item 5 overflow show-sync: expected a visible QComboBoxPrivateScroller under Fusion ScrollBarAlwaysOff");
			}
			const int beforeScroll = bar->value();
			bar->setValue(bar->maximum());
			QCoreApplication::processEvents();
			require(bar->value() > beforeScroll,
				"Item 5 overflow show-sync: open 60-item popup did not scroll");
			profileCombo->hidePopup();
			QCoreApplication::processEvents();
		}

		// CT-M9 hardened show-sync proof + in-test negative control:
		// Prime a 2-item popup under Qt::ScrollBarAsNeeded (using combobox-popup: 0 so VpStyle/Fusion
		// honours ScrollBarAsNeeded instead of forcing ScrollBarAlwaysOff), add 60 items while closed,
		// open WITHOUT any intermediate processEvents(), and assert bar->isVisible() && bar->maximum() > 0.
		// Then run an identical QComboBox with a naive SwallowHiddenMetaCallOnlyFilter (swallows hidden
		// MetaCalls, does nothing on QEvent::Show) at the cached 2-item popup geometry (no resize) to
		// prove SyncPopupForShow is genuinely exercised and load-bearing.
		{
			auto* profileCombo = control<QComboBox>(dlg, Vpv::ObjectName(QStringLiteral("profile")));
			QAbstractItemView* prodView = profileCombo->view();
			require(prodView != nullptr, "CT-M9: vpv.profile has no popup view");

			std::vector<std::pair<QString, QVariant>> savedItems;
			savedItems.reserve(static_cast<size_t>(profileCombo->count()));
			for (int i = 0; i < profileCombo->count(); ++i)
				savedItems.emplace_back(profileCombo->itemText(i), profileCombo->itemData(i));
			const int savedIdx = profileCombo->currentIndex();
			const int savedMaxVisible = profileCombo->maxVisibleItems();
			const QString savedStyle = profileCombo->styleSheet();
			const Qt::ScrollBarPolicy savedPolicy = prodView->verticalScrollBarPolicy();
			struct RestoreCtM9Combo
			{
				QComboBox* cb;
				QAbstractItemView* view;
				const std::vector<std::pair<QString, QVariant>>* items;
				int idx;
				int maxVisible;
				QString style;
				Qt::ScrollBarPolicy policy;
				~RestoreCtM9Combo()
				{
					if (!cb) return;
					if (view && view->parentWidget()) view->parentWidget()->hide();
					cb->hidePopup();
					cb->setStyleSheet(style);
					cb->setMaxVisibleItems(maxVisible);
					if (view) view->setVerticalScrollBarPolicy(policy);
					const QSignalBlocker blocker(cb);
					cb->clear();
					for (const auto& it : *items) cb->addItem(it.first, it.second);
					cb->setCurrentIndex(idx);
				}
			} restoreCtM9{ profileCombo, prodView, &savedItems, savedIdx, savedMaxVisible, savedStyle, savedPolicy };

			auto primeTwoItems = [](QComboBox* cb, const char* label)
			{
				cb->setStyleSheet(QStringLiteral("QComboBox { combobox-popup: 0; }"));
				cb->setMaxVisibleItems(8);
				QAbstractItemView* v = cb->view();
				require(v != nullptr, (std::string("CT-M9: missing view on ") + label).c_str());
				v->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
				{
					const QSignalBlocker blocker(cb);
					cb->clear();
					cb->addItem(QStringLiteral("Prime A"), QStringLiteral("prime_a"));
					cb->addItem(QStringLiteral("Prime B"), QStringLiteral("prime_b"));
				}
				cb->showPopup();
				QCoreApplication::processEvents();
				QScrollBar* bar = v->verticalScrollBar();
				require(v->verticalScrollBarPolicy() == Qt::ScrollBarAsNeeded,
					(std::string("CT-M9: expected ScrollBarAsNeeded on ") + label).c_str());
				require(bar != nullptr && !bar->isVisible() && bar->maximum() == 0,
					(std::string("CT-M9: primed 2-item popup must cache hidden zero-range scrollbar on ") + label).c_str());
				cb->hidePopup();
				QCoreApplication::processEvents();
			};

			// Part A: real showPopup() WITHOUT any intermediate processEvents() after adding 60 items.
			primeTwoItems(profileCombo, "vpv.profile (Part A)");
			{
				const std::uint64_t deferredBefore = Vpv::DeferredHiddenPopupEventCount();
				bool armedDelivered = false;
				QMetaObject::invokeMethod(prodView, [&armedDelivered]() { armedDelivered = true; }, Qt::QueuedConnection);
				QCoreApplication::processEvents();
				require(!armedDelivered && Vpv::DeferredHiddenPopupEventCount() > deferredBefore,
					"CT-M9 Part A: hidden coalescer did not suppress closed MetaCall to arm show-sync");

				{
					const QSignalBlocker blocker(profileCombo);
					for (int i = 0; i < 60; ++i)
						profileCombo->addItem(QStringLiteral("CT-M9 item %1").arg(i), QStringLiteral("ctm9_%1").arg(i));
				}
				// Deliberately NO QCoreApplication::processEvents() before or after showPopup().
				profileCombo->showPopup();
				QScrollBar* bar = prodView->verticalScrollBar();
				require(prodView->isVisible(),
					"CT-M9 Part A: popup view did not become visible on showPopup() without processEvents()");
				require(bar != nullptr && bar->isVisible() && bar->maximum() > 0,
					"CT-M9 Part A: verticalScrollBar must be visible with maximum > 0 immediately on showPopup() without processEvents()");
				profileCombo->hidePopup();
				QCoreApplication::processEvents();
			}

			// Part B: same-input in-test negative control at cached 2-item geometry (no resize runs).
			struct SwallowHiddenMetaCallOnlyFilter : QObject
			{
				int swallowedCount = 0;
				bool eventFilter(QObject* obj, QEvent* ev) override
				{
					if (ev && ev->type() == QEvent::MetaCall)
					{
						if (auto* v = qobject_cast<QAbstractItemView*>(obj))
						{
							if (!v->isVisible())
							{
								++swallowedCount;
								return true;
							}
						}
					}
					// Deliberately does NOTHING on QEvent::Show (naive unprotected baseline).
					return false;
				}
			};

			primeTwoItems(profileCombo, "vpv.profile (Part B)");

			QComboBox naiveCombo(&dlg);
			naiveCombo.setGeometry(profileCombo->geometry());
			naiveCombo.show();
			QCoreApplication::processEvents();
			QAbstractItemView* naiveView = naiveCombo.view();
			require(naiveView != nullptr, "CT-M9 negative control: naive combo has no view");
			SwallowHiddenMetaCallOnlyFilter naiveFilter;
			ObjectEventFilterGuard naiveFilterGuard(naiveView, &naiveFilter);
			primeTwoItems(&naiveCombo, "naiveCombo (Part B)");

			bool prodDelivered = false;
			bool naiveDelivered = false;
			QMetaObject::invokeMethod(prodView, [&prodDelivered]() { prodDelivered = true; }, Qt::QueuedConnection);
			QMetaObject::invokeMethod(naiveView, [&naiveDelivered]() { naiveDelivered = true; }, Qt::QueuedConnection);
			QCoreApplication::processEvents();
			require(!prodDelivered && !naiveDelivered && naiveFilter.swallowedCount > 0,
				"CT-M9 Part B: both production and naive filters must swallow hidden MetaCall");

			// Mutate both combos with the exact same 60 items while closed.
			{
				const QSignalBlocker blockerA(profileCombo);
				const QSignalBlocker blockerB(&naiveCombo);
				for (int i = 0; i < 60; ++i)
				{
					const QString text = QStringLiteral("CT-M9 neg %1").arg(i);
					const QString data = QStringLiteral("ctm9_neg_%1").arg(i);
					profileCombo->addItem(text, data);
					naiveCombo.addItem(text, data);
				}
			}

			// 1. Clear Qt 6's delayedPendingLayout flag on both hidden views so QAbstractItemView::showEvent()
			//    cannot mask a missing SyncPopupForShow, and drain any resulting events while closed.
			prodView->doItemsLayout();
			naiveView->doItemsLayout();
			QCoreApplication::processEvents();

			// 2. Reset both hidden scrollbars to their stale 2-item cached state and post the exact queued
			//    MetaCalls (updateGeometries + _q_showOrHideScrollBars) while both views remain hidden.
			QScrollBar* prodBar = prodView->verticalScrollBar();
			QScrollBar* naiveBar = naiveView->verticalScrollBar();
			require(prodBar != nullptr && naiveBar != nullptr,
				"CT-M9 Part B: primed popup views must have verticalScrollBar");
			prodBar->setRange(0, 0);
			require(QMetaObject::invokeMethod(prodView, "_q_showOrHideScrollBars", Qt::DirectConnection),
				"CT-M9 Part B: failed to prime hidden prod scrollbar container");
			naiveBar->setRange(0, 0);
			require(QMetaObject::invokeMethod(naiveView, "_q_showOrHideScrollBars", Qt::DirectConnection),
				"CT-M9 Part B: failed to prime hidden naive scrollbar container");

			const std::uint64_t deferredBeforeLayout = Vpv::DeferredHiddenPopupEventCount();
			const int naiveSwallowedBeforeLayout = naiveFilter.swallowedCount;
			require(QMetaObject::invokeMethod(prodView, "updateGeometries", Qt::QueuedConnection) &&
				QMetaObject::invokeMethod(prodView, "_q_showOrHideScrollBars", Qt::QueuedConnection) &&
				QMetaObject::invokeMethod(naiveView, "updateGeometries", Qt::QueuedConnection) &&
				QMetaObject::invokeMethod(naiveView, "_q_showOrHideScrollBars", Qt::QueuedConnection),
				"CT-M9 Part B: failed to queue updateGeometries/_q_showOrHideScrollBars MetaCalls");
			QCoreApplication::processEvents();

			// 3. Verify BOTH filters genuinely intercepted and swallowed those hidden MetaCalls,
			//    and both scrollbars remain stale (hidden, maximum == 0) while closed.
			require(Vpv::DeferredHiddenPopupEventCount() > deferredBeforeLayout &&
				naiveFilter.swallowedCount > naiveSwallowedBeforeLayout,
				"CT-M9 Part B: hidden queued updateGeometries/_q_showOrHideScrollBars MetaCalls must be swallowed by both production and naive filters");
			require(!prodBar->isVisible() && prodBar->maximum() == 0 &&
				!naiveBar->isVisible() && naiveBar->maximum() == 0,
				"CT-M9 Part B: both scrollbars must remain stale (hidden, maximum == 0) while closed after swallowing MetaCalls");

			// 4. Isolate HiddenComboPopupCoalescer's QEvent::Show handler (SyncPopupForShow) cleanly
			//    on both identically-primed views without container layout/resize machinery masking it.
			QEvent prodShowEv(QEvent::Show);
			QEvent naiveShowEv(QEvent::Show);
			QCoreApplication::sendEvent(prodView, &prodShowEv);
			QCoreApplication::sendEvent(naiveView, &naiveShowEv);

			// LOW-1: prove SyncPopupForShow restored scrollbar container visibility independently of container-show resize!
			require(prodBar->isVisibleTo(prodView) && !naiveBar->isVisibleTo(naiveView),
				(std::string("CT-M9 Part B (LOW-1): SyncPopupForShow must restore scrollbar container visibility on QEvent::Show before prodContainer->show() (prodVisibleToView=") +
					(prodBar->isVisibleTo(prodView) ? "true" : "false") +
					", naiveVisibleToView=" + (naiveBar->isVisibleTo(naiveView) ? "true" : "false") + ")").c_str());

			require(prodBar->maximum() > 0,
				(std::string("CT-M9 Part B: production HiddenComboPopupCoalescer::SyncPopupForShow failed to recover scrollbar range on QEvent::Show (prodBar max=") +
					std::to_string(prodBar->maximum()) +
					", naiveBar max=" + std::to_string(naiveBar->maximum()) + ")").c_str());
			require(naiveBar->maximum() == 0,
				(std::string("CT-M9 negative control failed: naive SwallowHiddenMetaCallOnlyFilter unexpectedly recovered scrollbar range without SyncPopupForShow (prodBar max=") +
					std::to_string(prodBar->maximum()) +
					", naiveBar max=" + std::to_string(naiveBar->maximum()) + ")").c_str());

			// 5. Show the production popup container and verify the synced scrollbar is immediately visible.
			QWidget* prodContainer = prodView->parentWidget();
			require(prodContainer != nullptr,
				"CT-M9 Part B: primed production popup has no container widget");
			prodContainer->show();
			require(prodBar->isVisible() && prodBar->maximum() > 0,
				(std::string("CT-M9 Part B: production verticalScrollBar must be visible with maximum > 0 when container is shown (prodBar visible=") +
					(prodBar->isVisible() ? "true" : "false") +
					", max=" + std::to_string(prodBar->maximum()) + ")").c_str());

			prodContainer->hide();
			QCoreApplication::processEvents();
		}
		dlg.hide();
		QCoreApplication::processEvents();
	}

	// S4-M1: adaptive_motion continuum control (off / on / 0..1 strength) and greying of the 4 motion tuning rows.
	void testAdaptiveMotionContinuumAndGreying()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir,
			"[vprenderer]\nsdr_target_nits: 100\nadaptive_motion: 0.5\n"
			"[vprenderer.Cinema]\nquality: high\nadaptive_motion: off\n"
			"[queue]\ntarget_latency_ms: 250\n");

		static const char* kMotionRows[] = {
			"config.vprenderer.adaptive_motion_speed_lo",
			"config.vprenderer.adaptive_motion_speed_hi",
			"config.vprenderer.adaptive_motion_floor",
			"config.vprenderer.adaptive_motion_smooth_ms",
		};
		auto requireRowsEnabled = [](QDialog& dlg, bool expected, const char* context)
		{
			for (const char* name : kMotionRows)
			{
				auto* w = control<QWidget>(dlg, QString::fromLatin1(name));
				require(w->isEnabled() == expected,
					(std::string("S4-M1 (") + context + "): " + name +
						(expected ? " must be enabled" : " must be disabled")).c_str());
			}
		};
		auto selectMode = [](QComboBox* mode, const QString& token)
		{
			int idx = mode->findData(token);
			if (idx < 0)
			{
				for (int i = 0; i < mode->count(); ++i)
				{
					if (mode->itemData(i).toString().compare(token, Qt::CaseInsensitive) == 0 ||
						mode->itemText(i).compare(token, Qt::CaseInsensitive) == 0)
					{
						idx = i;
						break;
					}
				}
			}
			require(idx >= 0, ("S4-M1: adaptive_motion.mode missing option '" + token.toStdString() + "'").c_str());
			mode->setCurrentIndex(idx);
			QCoreApplication::processEvents();
		};
		auto readBacking = [](QWidget* backing) -> QString
		{
			if (auto* le = qobject_cast<QLineEdit*>(backing)) return le->text().trimmed();
			if (auto* cb = qobject_cast<QComboBox*>(backing))
			{
				const QString data = cb->currentData().toString().trimmed();
				return data.isEmpty() ? cb->currentText().trimmed() : data;
			}
			return backing->property("effectiveValue").toString().trimmed();
		};

		const QString vpv = VpvPath(path);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		QCoreApplication::processEvents();

		// Initial load with adaptive_motion: 0.5 -> all 4 motion tuning rows enabled.
		requireRowsEnabled(dlg, true, "loaded adaptive_motion: 0.5");

		// HIGH-1: adaptive_motion controls and all 4 tuning rows must live on Scaling > Advanced (vpv.scaling.card.adaptive_motion.body),
		// NOT hidden away inside vpv.developer.
		auto* scalingAdv = control<QWidget>(dlg, Vpv::ObjectName("scaling.advanced"));
		auto* adaptiveMotionBody = control<QWidget>(dlg, Vpv::ObjectName("scaling.card.adaptive_motion.body"));
		auto* devTab = control<QWidget>(dlg, Vpv::ObjectName("developer"));
		auto* controls = control<QWidget>(dlg, QStringLiteral("config.vprenderer.adaptive_motion.controls"));
		auto* mode = dlg.findChild<QComboBox*>(QStringLiteral("config.vprenderer.adaptive_motion.mode"));
		auto* strength = dlg.findChild<QDoubleSpinBox*>(QStringLiteral("config.vprenderer.adaptive_motion.strength"));
		require(mode != nullptr, "S4-M1: missing config.vprenderer.adaptive_motion.mode QComboBox");
		require(strength != nullptr, "S4-M1: missing config.vprenderer.adaptive_motion.strength QDoubleSpinBox");
		require(scalingAdv->isAncestorOf(adaptiveMotionBody) && !devTab->isAncestorOf(adaptiveMotionBody),
			"HIGH-1: vpv.scaling.card.adaptive_motion.body must live under vpv.scaling.advanced, not vpv.developer");
		for (QWidget* w : { static_cast<QWidget*>(controls), static_cast<QWidget*>(mode), static_cast<QWidget*>(strength) })
			require(scalingAdv->isAncestorOf(w) && adaptiveMotionBody->isAncestorOf(w) && !devTab->isAncestorOf(w),
				("HIGH-1: " + S(w->objectName()) + " must live under vpv.scaling.advanced / vpv.scaling.card.adaptive_motion.body, not vpv.developer").c_str());
		for (const char* name : kMotionRows)
		{
			auto* w = control<QWidget>(dlg, QString::fromLatin1(name));
			require(scalingAdv->isAncestorOf(w) && adaptiveMotionBody->isAncestorOf(w) && !devTab->isAncestorOf(w),
				(std::string("HIGH-1: ") + name + " must live under vpv.scaling.advanced / vpv.scaling.card.adaptive_motion.body, not vpv.developer").c_str());
		}

		// MED-2: unconditional range check (never guarded by conditional skip).
		require(std::abs(strength->minimum() - 0.0) < 1e-6 && std::abs(strength->maximum() - 1.0) < 1e-6,
			("MED-2: adaptive_motion.strength must have range 0.0..1.0, got " +
				std::to_string(strength->minimum()) + ".." + std::to_string(strength->maximum())).c_str());
		require(!strength->isHidden() && strength->isEnabled(),
			"S4-M1: adaptive_motion.strength must be visible and enabled for adaptive_motion: 0.5");
		require(std::abs(strength->value() - 0.5) < 1e-4,
			("S4-M1: expected adaptive_motion.strength == 0.5, got " + std::to_string(strength->value())).c_str());

		// Change strength to 0.25 -> backing control updates, save & reload persists 0.25.
		strength->setValue(0.25);
		QCoreApplication::processEvents();
		auto* backing = control<QWidget>(dlg, QStringLiteral("config.vprenderer.adaptive_motion"));
		const QString backingStr = readBacking(backing);
		bool okBacking = false;
		const double backingVal = backingStr.toDouble(&okBacking);
		require(okBacking && std::abs(backingVal - 0.25) < 1e-4,
			("S4-M1: backing config.vprenderer.adaptive_motion did not reflect 0.25, got '" + backingStr.toStdString() + "'").c_str());
		requireRowsEnabled(dlg, true, "strength 0.25");

		saveVpv(dlg);
		requireVpReads(path);
		{
			ConfigFile reloaded;
			std::string stored;
			require(reloaded.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh) &&
				reloaded.TryGetString(DefaultProfile(path), "adaptive_motion", stored),
				"S4-M1: adaptive_motion missing after save");
			bool okStored = false;
			const double storedVal = QString::fromStdString(stored).trimmed().toDouble(&okStored);
			require(okStored && std::abs(storedVal - 0.25) < 1e-4,
				("S4-M1: saved adaptive_motion expected 0.25, got '" + stored + "'").c_str());
			const std::string fileText = FileText(vpv);
			require(fileText.find("adaptive_motion: 0.25") != std::string::npos,
				("S4-M1: saved vpv.cfg does not contain 'adaptive_motion: 0.25':\n" + fileText).c_str());
		}

		// Negative control (unconditional, no silent skip): strength 0.0 disables all 4 motion tuning rows.
		strength->setValue(0.0);
		QCoreApplication::processEvents();
		requireRowsEnabled(dlg, false, "negative control strength 0.0");

		// MED-2: mode "off" hides/disables strength spinbox and updates backing control to "off".
		selectMode(mode, QStringLiteral("off"));
		require(strength->isHidden() && !strength->isEnabled(),
			"MED-2: adaptive_motion.strength must be hidden and disabled when mode is 'off'");
		require(readBacking(backing).compare(QStringLiteral("off"), Qt::CaseInsensitive) == 0,
			("MED-2: backing config.vprenderer.adaptive_motion must update to 'off', got '" +
				S(readBacking(backing)) + "'").c_str());
		requireRowsEnabled(dlg, false, "negative control mode off");

		// MED-2: re-enabling via mode "on" hides/disables strength spinbox, updates backing control to "on", and restores all 4 rows.
		selectMode(mode, QStringLiteral("on"));
		require(strength->isHidden() && !strength->isEnabled(),
			"MED-2: adaptive_motion.strength must be hidden and disabled when mode is 'on'");
		require(readBacking(backing).compare(QStringLiteral("on"), Qt::CaseInsensitive) == 0,
			("MED-2: backing config.vprenderer.adaptive_motion must update to 'on', got '" +
				S(readBacking(backing)) + "'").c_str());
		requireRowsEnabled(dlg, true, "re-enabled mode on");

		// Switching profiles updates enabled state cleanly: Cinema (off) -> disabled; selecting "Default (off)" (data "") clears override back to inherited.
		auto* profiles = control<QListWidget>(dlg, QStringLiteral("config.vprenderer.profiles"));
		require(profiles->count() >= 2, "S4-M1: expected at least 2 rendering profiles");
		profiles->setCurrentRow(1);
		QCoreApplication::processEvents();
		requireRowsEnabled(dlg, false, "profile switched to Cinema (adaptive_motion: off)");

		int defaultIdx = -1;
		for (int i = 0; i < mode->count(); ++i)
		{
			if (mode->itemData(i).isValid() && mode->itemData(i).toString().isEmpty())
			{
				defaultIdx = i;
				break;
			}
		}
		require(defaultIdx >= 0,
			"MED-2: adaptive_motion.mode must offer 'Default (off)' option with empty data \"\" to clear named-profile overrides");
		mode->setCurrentIndex(defaultIdx);
		QCoreApplication::processEvents();
		require(strength->isHidden() && !strength->isEnabled(),
			"MED-2: adaptive_motion.strength must be hidden and disabled for Default (off)");
		require(readBacking(backing).isEmpty(),
			("MED-2: selecting 'Default (off)' (data \"\") on named profile Cinema must clear backing adaptive_motion override to empty, got '" +
				S(readBacking(backing)) + "'").c_str());
		saveVpv(dlg);
		requireVpReads(path);
		{
			ConfigFile cleared;
			std::string stored;
			require(cleared.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh),
				"MED-2: reload vpv.cfg after clearing Cinema adaptive_motion override");
			require(!cleared.TryGetString("vprenderer.cinema", "adaptive_motion", stored),
				("MED-2: selecting 'Default (off)' on Cinema must remove [vprenderer.Cinema] adaptive_motion override, got '" +
					stored + "'\n" + FileText(vpv)).c_str());
		}

		profiles->setCurrentRow(0);
		QCoreApplication::processEvents();
		requireRowsEnabled(dlg, true, "profile switched back to Default");
	}

	// S4-L1: pipeline_slots_off / pipeline_order case-insensitive parsing, lowercase canonical storage,
	// and exact-token matching (no substring false positives).
	void testPipelineSlotsOffCaseInsensitiveAndExactTokens()
	{
		// 1. CalibrationLutHost::DisplayMappingStepsRun: mixed-case disable & substring negative controls.
		require(!CalibrationLutHost::DisplayMappingStepsRun(false, "vp", false, true, "Colour.Appearance"),
			"S4-L1: mixed-case 'Colour.Appearance' must disable appearance step");
		require(CalibrationLutHost::DisplayMappingStepsRun(false, "vp", true, true, "Colour.Appearance"),
			"S4-L1: disabling 'Colour.Appearance' must keep dv_trims step active");

		require(!CalibrationLutHost::DisplayMappingStepsRun(false, "vp", true, false, "Colour.DM_Trims"),
			"S4-L1: mixed-case 'Colour.DM_Trims' must disable dm_trims step");
		require(CalibrationLutHost::DisplayMappingStepsRun(false, "vp", true, true, "Colour.DM_Trims"),
			"S4-L1: disabling 'Colour.DM_Trims' must keep appearance step active");

		require(!CalibrationLutHost::DisplayMappingStepsRun(false, "vp", true, true, "Colour.Appearance, Colour.DM_Trims"),
			"S4-L1: mixed-case disabling both colour steps must return false");

		// Negative control (substring trap): prefix/suffix lookalikes must NOT disable real slots.
		require(CalibrationLutHost::DisplayMappingStepsRun(false, "vp", false, true, "colour.appearance_v2, my_colour.dm_trims_extra"),
			"S4-L1 negative control: 'colour.appearance_v2' must NOT match 'colour.appearance'");
		require(CalibrationLutHost::DisplayMappingStepsRun(false, "vp", true, false, "colour.appearance_v2, my_colour.dm_trims_extra"),
			"S4-L1 negative control: 'my_colour.dm_trims_extra' must NOT match 'colour.dm_trims'");
		require(CalibrationLutHost::DisplayMappingStepsRun(false, "vp", true, true, "colour.appearance_v2, my_colour.dm_trims_extra"),
			"S4-L1 negative control: substring lookalikes must leave both colour steps active");

		// 2. VpvSection expert pipeline_slots_off & pipeline_order inputs accept mixed case and store lowercase.
		QTemporaryDir dir;
		const QString path = WriteFixture(dir);
		const QString vpv = VpvPath(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			auto* slotsOff = control<QLineEdit>(dlg, Vpv::ObjectName("expert.pipeline_slots_off"));
			auto* slotsStatus = control<QLabel>(dlg, Vpv::ObjectName("expert.pipeline_slots_off.status"));
			auto* order = control<QLineEdit>(dlg, Vpv::ObjectName("expert.pipeline_order"));
			auto* orderStatus = control<QLabel>(dlg, Vpv::ObjectName("expert.pipeline_order.status"));

			// Negative control: unknown lookalike must still be rejected.
			slotsOff->setText(QStringLiteral("Colour.Appearance_v2"));
			QMetaObject::invokeMethod(slotsOff, "editingFinished", Qt::DirectConnection);
			require(slotsStatus->text().startsWith(QStringLiteral("Not saved:")),
				("S4-L1 negative control: unknown 'Colour.Appearance_v2' must be rejected, got: " +
					slotsStatus->text().toStdString()).c_str());

			// Valid mixed-case entries must be accepted without error/unknown.
			slotsOff->setText(QStringLiteral("Colour.Appearance"));
			QMetaObject::invokeMethod(slotsOff, "editingFinished", Qt::DirectConnection);
			require(!slotsStatus->text().contains(QStringLiteral("unknown"), Qt::CaseInsensitive) &&
				!slotsStatus->text().startsWith(QStringLiteral("Not saved:")),
				("S4-L1: mixed-case 'Colour.Appearance' rejected: " + slotsStatus->text().toStdString()).c_str());

			order->setText(QStringLiteral("Repair.Encoding"));
			QMetaObject::invokeMethod(order, "editingFinished", Qt::DirectConnection);
			require(!orderStatus->text().contains(QStringLiteral("unknown"), Qt::CaseInsensitive) &&
				!orderStatus->text().startsWith(QStringLiteral("Not saved:")),
				("S4-L1: mixed-case 'Repair.Encoding' rejected: " + orderStatus->text().toStdString()).c_str());

			saveVpv(dlg);
		}
		ConfigFile saved;
		std::string v;
		require(saved.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "S4-L1: reload saved vpv.cfg");
		require(saved.TryGetString("vpv", "pipeline_slots_off", v) && v == "colour.appearance",
			("S4-L1: expected saved pipeline_slots_off == 'colour.appearance', got '" + v + "'").c_str());
		require(saved.TryGetString("vpv", "pipeline_order", v) && v == "repair.encoding",
			("S4-L1: expected saved pipeline_order == 'repair.encoding', got '" + v + "'").c_str());
		requireVpReads(path);
	}

	// S4-L2: appearance status label evaluates appearance / appearance_screen_white_measured case-insensitively (e.g. ON / On).
	// CF-C AMBIENT: ambient_adapt is retired (ConfigLine has no ambient_adapt argument any more); it left the fixtures.
	void testAppearanceStatusCaseInsensitive()
	{
		// Mixed-case ON / On must report the active appearance status line (NOT the off line).
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[vprenderer]\nappearance: ON\nappearance_screen_white_measured: On\n"
				"[queue]\ntarget_latency_ms: 250\n");
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			auto* body = control<QWidget>(dlg, Vpv::ObjectName("colour.card.appearance.body"));
			auto* status = body->findChild<QLabel*>(Vpv::ObjectName("colour.appearance.status"));
			require(status != nullptr, "S4-L2: missing appearance status QLabel inside vpv.colour.card.appearance.body");
			const QString expected = QString::fromStdString(AppearanceStatus::ConfigLine(true, true));
			const QString offLine = QString::fromStdString(AppearanceStatus::ConfigLine(false, false));
			require(status->text() != offLine && status->text() == expected,
				("S4-L2: expected '" + expected.toStdString() + "', got '" + status->text().toStdString() + "'").c_str());
		}

		// Negative control: appearance: off must report ConfigLine(false, ...).
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[vprenderer]\nappearance: off\nappearance_screen_white_measured: On\n"
				"[queue]\ntarget_latency_ms: 250\n");
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			auto* body = control<QWidget>(dlg, Vpv::ObjectName("colour.card.appearance.body"));
			auto* status = body->findChild<QLabel*>(Vpv::ObjectName("colour.appearance.status"));
			require(status != nullptr, "S4-L2 negative control: missing appearance status QLabel");
			const QString expectedOff = QString::fromStdString(AppearanceStatus::ConfigLine(false, true));
			require(status->text() == expectedOff,
				("S4-L2 negative control: expected '" + expectedOff.toStdString() + "', got '" +
					status->text().toStdString() + "'").c_str());
		}
	}

	// Migrations & UTF-8 hygiene: migrateLegacyQueueOwnership preserves surrounding UTF-8 bytes and folds
	// legacy keys cleanly, and migrateRefreshKeys triggers a migration backup (.bak) of the original file.
	void testLegacyQueueMigrationPreservesUtf8()
	{
		// 1. Legacy queue ownership migration alongside non-ASCII UTF-8 config content (both VideoProcessor.cfg and vpv.cfg).
		{
			QTemporaryDir dir;
			const QByteArray utf8Note = QByteArray("Caf\xC3\xA9_\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E");
			const QByteArray hostFixture =
				QByteArray("# UTF-8 note: ") + utf8Note + QByteArray("\n"
				"[general]\nrenderer: VP Renderer\n"
				"[queue_recovery]\nreset_after_render_restart_seconds: 9\nreset_queue_too_large_percent: 120\n"
				"[queue.Normal]\nqueue_size: 32\nsteady_reserve_frames: 4\n"
				"[vprenderer.color.Default]\ncalibration_lut_bt709: C:/luts/") + utf8Note + QByteArray(".cube\n");
			const QByteArray vpvFixture =
				QByteArray("# UTF-8 vpv note: ") + utf8Note + QByteArray("\n"
				"[vprenderer]\ndv_compare_capture_folder: C:/captures/") + utf8Note + QByteArray("\n");
			const QString path = dir.filePath(QStringLiteral("VideoProcessor.cfg"));
			const QString vpv = VpvPath(path);
			{
				QFile f(path);
				require(f.open(QIODevice::WriteOnly | QIODevice::Truncate), "UTF-8 queue migration: cannot write host fixture");
				require(f.write(hostFixture) == hostFixture.size(), "UTF-8 queue migration: short host fixture write");
				QFile vf(vpv);
				require(vf.open(QIODevice::WriteOnly | QIODevice::Truncate), "UTF-8 queue migration: cannot write vpv.cfg fixture");
				require(vf.write(vpvFixture) == vpvFixture.size(), "UTF-8 queue migration: short vpv.cfg fixture write");
			}
			{
				ConfigEditorWindow window(path, 0, true);
				VpvConfigEditorAccess::MigrateLegacyQueueOwnership(window);
				g_save(window);
				QDialog& dlg = openVpv(window);
				saveVpv(dlg);
			}
			QFile savedFile(path);
			require(savedFile.open(QIODevice::ReadOnly), "UTF-8 queue migration: cannot read saved host file");
			const QByteArray savedBytes = savedFile.readAll().replace("\r\n", "\n");
			require(savedBytes.contains(QByteArray("# UTF-8 note: ") + utf8Note),
				"UTF-8 queue migration: UTF-8 comment bytes were corrupted");
			require(savedBytes.contains(QByteArray("calibration_lut_bt709: C:/luts/") + utf8Note + QByteArray(".cube")),
				"UTF-8 queue migration: UTF-8 Bill path value bytes were corrupted");
			require(savedBytes.contains("reset_after_render_restart_seconds: 9") &&
				savedBytes.contains("reset_queue_too_large_percent: 120") &&
				savedBytes.contains("target_frames: 4") &&
				!savedBytes.contains("steady_reserve_frames"),
				"UTF-8 queue migration: legacy queue keys did not migrate into [queue.Normal]");
			QFile savedVpvFile(vpv);
			require(savedVpvFile.open(QIODevice::ReadOnly), "UTF-8 queue migration: cannot read saved vpv.cfg");
			const QByteArray savedVpvBytes = savedVpvFile.readAll().replace("\r\n", "\n");
			require(savedVpvBytes.contains(QByteArray("dv_compare_capture_folder: C:/captures/") + utf8Note),
				"UTF-8 queue migration: UTF-8 VP-V path value bytes in vpv.cfg were corrupted");
		}

		// 2. migrateRefreshKeys must produce a migration backup (.before-config-migration.*.bak)
		//    holding the original un-migrated bytes when the config existed at load.
		{
			QTemporaryDir dir;
			const char* original = "[general]\nrenderer: VP Renderer\n[ppm_correction]\n59: 12\n60: 3\n";
			const QString path = WriteRawFixture(dir, original);
			{
				ConfigEditorWindow window(path, 0, true);
				VpvConfigEditorAccess::MigrateRefreshKeys(window);
				g_save(window);
			}
			const QStringList backups = QDir(dir.path()).entryList(
				{ QStringLiteral("VideoProcessor.cfg.before-unified-color-output.*.bak"),
				  QStringLiteral("VideoProcessor.cfg.before-config-migration.*.bak") }, QDir::Files);
			require(!backups.isEmpty(),
				"migrateRefreshKeys: saving a refresh-key migration did not create a migration .bak backup");
			QFile backupFile(dir.filePath(backups.front()));
			require(backupFile.open(QIODevice::ReadOnly), "migrateRefreshKeys: cannot read migration backup");
			const QByteArray backupBytes = backupFile.readAll().replace("\r\n", "\n");
			require(backupBytes.contains("59: 12") && !backupBytes.contains("59.94: 12"),
				"migrateRefreshKeys: migration backup does not contain the original pre-migration bytes");
		}
	}

	// GEM-040 Option A regression: managed upstream controls stay disabled across Rendering profile switches
	// (via ManagedBillGrey::OnBillField without setting derivedSetting, preserving save-time freeze) and
	// reversibly switch to vpvOrigDisabled on the Original pathway while Bill's own upstream controls stay enabled.
	void testManagedWidgetsStayDisabledAcrossProfileSwitch()
	{
		Vpv::RegisterConfigProviders();
		QTemporaryDir dir;
		const QString path = WriteFixture(dir,
			"[vprenderer]\nsdr_target_nits: 100\nadaptive_upscale: on\ndeband_vp: on\n"
			"[vprenderer.Cinema]\nquality: high\nadaptive_upscale: on\ndeband_vp: on\n"
			"[queue]\ntarget_latency_ms: 250\n");

		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		QCoreApplication::processEvents();

		// P-CONFIG H3 (end state): each of these VP-V keys has exactly ONE value control in the dialog (its VP-V card
		// control, or the one widget carrying config.vprenderer.<key>); no hidden staged duplicate row is required.
		static const char* kOneControlKeys[] = {
			"adaptive_upscale",
			"upscale_sharp_antiring",
			"low_bitrate_handling",
			"capture_path",
			"dv_trims",
		};
		auto oneControl = [&dlg](const char* key) -> QWidget*
		{
			const QString name = QStringLiteral("config.vprenderer.") + QString::fromLatin1(key);
			const QRegularExpression card(QStringLiteral("^vpv\\.[^.]+\\.%1$").arg(QString::fromLatin1(key)));
			QSet<QWidget*> controls;
			for (QWidget* w : dlg.findChildren<QWidget*>(name))
				if (!qobject_cast<QLabel*>(w)) controls.insert(w);
			for (QWidget* w : dlg.findChildren<QWidget*>(card))
				if (!qobject_cast<QLabel*>(w)) controls.insert(w);
			for (QObject* alias : dlg.findChildren<QObject*>(name))
				if (!alias->isWidgetType() && alias->parent() && alias->parent()->isWidgetType())
					controls.insert(static_cast<QWidget*>(alias->parent()));
			require(controls.size() == 1, (std::string("H3: the VP-V dialog must hold exactly one control for ") + key +
				" (got " + std::to_string(controls.size()) + ")").c_str());
			return *controls.begin();
		};
		// P-CONFIG H3: duplicate config.vprenderer.adaptive_upscale is detached; vpv.developer disables on Original.
		auto* devTab = control<QWidget>(dlg, Vpv::ObjectName("developer"));
		require(dlg.findChild<QWidget*>(QStringLiteral("config.vprenderer.adaptive_upscale")) == nullptr,
			"H3: no duplicate config.vprenderer.adaptive_upscale widget remains in vpv.developer");

		auto checkManagedState = [&](bool expectManaged, const char* phase)
		{
			for (const char* key : kOneControlKeys)
			{
				QWidget* w = oneControl(key);
				require(!w->property("derivedSetting").toBool(),
					(std::string("GEM-040 (") + phase + "): the one control of " + key +
						" must keep derivedSetting == false (preserves save-time freeze)").c_str());
				if (expectManaged)
					require(w->isEnabled(), (std::string("H3 (") + phase + "): the one control of " + key +
						" must be enabled on the VP-V pathway").c_str());
				else
					require(!w->isEnabled() && w->toolTip().startsWith(QStringLiteral("Disabled on the Original pathway")),
						(std::string("H3 (") + phase + "): the one control of " + key +
							" must be disabled with the 'Disabled on the Original pathway' tooltip on Original").c_str());
			}
			// Negative control on Bill's window: Bill's own upstream control stays live & enabled on Original!
			auto* billDeband = control<QWidget>(window, QStringLiteral("config.vprenderer.scaling.deband_strength"));
			require(billDeband->isEnabled() && !billDeband->property("vpvOrigDisabled").toBool(),
				(std::string("GEM-040 negative control (") + phase + "): Bill's scaling.deband_strength must remain enabled").c_str());

			if (expectManaged)
				require(devTab->isEnabled(), (std::string("GEM-040 (") + phase + "): vpv.developer must be enabled on VP-V").c_str());
			else
				require(!devTab->isEnabled(), (std::string("GEM-040 (") + phase + "): vpv.developer must be disabled on Original").c_str());
		};

		// Initial VP-V pathway load (Default profile).
		checkManagedState(true, "initial VP-V Default");

		// Switch Rendering profile list to row 1 (Cinema): managed widgets must stay disabled.
		auto* profiles = control<QListWidget>(dlg, QStringLiteral("config.vprenderer.profiles"));
		require(profiles->count() >= 2, "GEM-040: expected at least 2 rendering profiles");
		profiles->setCurrentRow(1);
		QCoreApplication::processEvents();
		checkManagedState(true, "VP-V Cinema profile");

		// Switch pathway to Original (index 1): managed widgets must clear vpvManaged and engage vpvOrigDisabled.
		auto* pathway = control<QComboBox>(dlg, Vpv::ObjectName("pathway"));
		pathway->setCurrentIndex(1);
		QCoreApplication::processEvents();
		checkManagedState(false, "Original pathway on Cinema");

		// Round-trip back to VP-V (index 0) and Default profile (row 0): managed greying re-engages without derivedSetting.
		pathway->setCurrentIndex(0);
		QCoreApplication::processEvents();
		profiles->setCurrentRow(0);
		QCoreApplication::processEvents();
		checkManagedState(true, "back to VP-V Default");
	}

	// Unit 2 (Phase 1) Red-Team adversarial test 1: CAM16 appearance validated widgets (combo + spinboxes,
	// never free-text QLineEdits) and their enable/disable with the appearance switch.
	// CF-C AMBIENT re-alignment: the mutual exclusion against legacy room-light adaptation (ambient_adapt and
	// ambient_adapt_strength disabled, the room_tuning inputs disabled, vpv.colour.room.replaced_note shown while appearance
	// is on) was the retired key's behaviour; those asserts and the ambient_adapt fixture line are removed.
	void testCam16AppearanceWidgetsAndMutualExclusion()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir,
			"[vprenderer]\nappearance: off\n"
			"[queue]\ntarget_latency_ms: 250\n");
		const QString vpv = VpvPath(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QCoreApplication::processEvents();

			// Validated widgets only: appearance_room is a QComboBox, strength & screen_white_nits are QDoubleSpinBoxes.
			require(dlg.findChild<QLineEdit*>(Vpv::ObjectName("colour.appearance_room")) == nullptr,
				"Unit 2: vpv.colour.appearance_room must be a QComboBox, not a QLineEdit");
			require(dlg.findChild<QLineEdit*>(Vpv::ObjectName("colour.appearance_strength")) == nullptr,
				"Unit 2: vpv.colour.appearance_strength must be a QDoubleSpinBox, not a QLineEdit");
			require(dlg.findChild<QLineEdit*>(Vpv::ObjectName("colour.appearance_screen_white_nits")) == nullptr,
				"Unit 2: vpv.colour.appearance_screen_white_nits must be a QDoubleSpinBox, not a QLineEdit");

			auto* appearance = control<QComboBox>(dlg, Vpv::ObjectName("colour.appearance"));
			auto* room = control<QComboBox>(dlg, Vpv::ObjectName("colour.appearance_room"));
			for (const char* val : { "cinema", "living_low", "living_lit", "auto" })
				require(room->findData(QString::fromLatin1(val)) >= 0,
					(std::string("Unit 2: appearance_room QComboBox missing option: ") + val).c_str());

			auto* strength = control<QDoubleSpinBox>(dlg, Vpv::ObjectName("colour.appearance_strength"));
			require(std::abs(strength->minimum() - 0.0) < 1e-6 && std::abs(strength->maximum() - 1.0) < 1e-6,
				"Unit 2: appearance_strength QDoubleSpinBox must have range 0.0..1.0");
			auto* whiteNits = control<QDoubleSpinBox>(dlg, Vpv::ObjectName("colour.appearance_screen_white_nits"));
			require(std::abs(whiteNits->minimum() - 1.0) < 1e-6 && std::abs(whiteNits->maximum() - 1000.0) < 1e-6,
				"Unit 2: appearance_screen_white_nits QDoubleSpinBox must have range 1.0..1000.0");
			// HIGH #2 regression: keyboardTracking must be disabled on CAM16 spinboxes so mid-typing cannot be clobbered.
			require(!strength->keyboardTracking() && !whiteNits->keyboardTracking(),
				"HIGH #2: appearance_strength and appearance_screen_white_nits must set keyboardTracking(false) so mid-typing is not clobbered");

			auto* appearanceTuningBody = control<QWidget>(dlg, Vpv::ObjectName("colour.card.appearance_tuning.body"));
			auto* appearanceMeasured = control<QComboBox>(dlg, Vpv::ObjectName("colour.appearance_screen_white_measured"));
			auto* appearanceHonourL11 = control<QComboBox>(dlg, Vpv::ObjectName("colour.appearance_honour_l11"));
			require(appearanceTuningBody->isAncestorOf(appearanceMeasured) &&
				appearanceTuningBody->isAncestorOf(appearanceHonourL11),
				"Unit 2: appearance_screen_white_measured and appearance_honour_l11 must live inside colour.card.appearance_tuning.body");

			// Negative control (appearance=off): CAM16 controls disabled, the appearance switch itself enabled.
			require(!room->isEnabled() && !strength->isEnabled() && !whiteNits->isEnabled() &&
				!appearanceMeasured->isEnabled() && !appearanceHonourL11->isEnabled(),
				"Unit 2 negative control (appearance=off): CAM16 room/strength/white_nits/tuning controls must be disabled");
			require(appearance->isEnabled(), "Unit 2 negative control (appearance=off): the appearance switch must be enabled");

			// Switch CAM16 appearance ON: CAM16 controls enable.
			const int onIdx = appearance->findData(QStringLiteral("on"));
			const int offIdx = appearance->findData(QStringLiteral("off"));
			require(onIdx >= 0 && offIdx >= 0, "Unit 2: appearance combo must offer on and off");
			appearance->setCurrentIndex(onIdx);
			QCoreApplication::processEvents();
			require(room->isEnabled() && strength->isEnabled() && whiteNits->isEnabled() &&
				appearanceMeasured->isEnabled() && appearanceHonourL11->isEnabled(),
				"Unit 2 (appearance=on): CAM16 room/strength/white_nits/tuning controls must become enabled");

			// Toggle back OFF to prove mutual exclusion reverses cleanly (not sticky).
			appearance->setCurrentIndex(offIdx);
			QCoreApplication::processEvents();
			require(!room->isEnabled() && !strength->isEnabled() && !whiteNits->isEnabled() &&
				!appearanceMeasured->isEnabled() && !appearanceHonourL11->isEnabled(),
				"Unit 2 (back to off): CAM16 controls must disable again");

			// Switch back ON, set validated CAM16 values, and save.
			appearance->setCurrentIndex(onIdx);
			QCoreApplication::processEvents();
			room->setCurrentIndex(room->findData(QStringLiteral("living_lit")));
			strength->setValue(0.75);
			QMetaObject::invokeMethod(strength, "editingFinished", Qt::DirectConnection);
			whiteNits->setValue(100.0);
			QMetaObject::invokeMethod(whiteNits, "editingFinished", Qt::DirectConnection);
			QCoreApplication::processEvents();
			saveVpv(dlg);
		}

		ConfigFile config;
		require(config.Load(vpv.toStdString()), "Unit 2: saved CAM16 vpv.cfg reloads");
		const std::string prof = DefaultProfile(path);
		std::string v;
		require(config.TryGetString(prof, "appearance", v) && Vpv::SameValue(v, "on"),
			"Unit 2: appearance=on saved");
		require(config.TryGetString(prof, "appearance_room", v) && Vpv::SameValue(v, "living_lit"),
			("Unit 2: appearance_room=living_lit saved, got: " + v).c_str());
		require(config.TryGetString(prof, "appearance_strength", v) && Vpv::SameValue(v, "0.75"),
			("Unit 2: appearance_strength=0.75 saved, got: " + v).c_str());
		require(config.TryGetString(prof, "appearance_screen_white_nits", v) && Vpv::SameValue(v, "100"),
			("Unit 2: appearance_screen_white_nits=100 saved, got: " + v).c_str());
		requireVpReads(path);

		// Reopen: exact round-trip AND mutual exclusion active on initial load.
		{
			ConfigEditorWindow reopened(path, 0, true);
			QDialog& reopenedDlg = openVpv(reopened);
			QCoreApplication::processEvents();
			auto* room = control<QComboBox>(reopenedDlg, Vpv::ObjectName("colour.appearance_room"));
			auto* strength = control<QDoubleSpinBox>(reopenedDlg, Vpv::ObjectName("colour.appearance_strength"));
			auto* whiteNits = control<QDoubleSpinBox>(reopenedDlg, Vpv::ObjectName("colour.appearance_screen_white_nits"));
			require(room->currentData().toString() == QStringLiteral("living_lit"),
				"Unit 2 reload: appearance_room round-tripped");
			require(std::abs(strength->value() - 0.75) < 1e-4,
				"Unit 2 reload: appearance_strength round-tripped");
			require(std::abs(whiteNits->value() - 100.0) < 1e-4,
				"Unit 2 reload: appearance_screen_white_nits round-tripped");
			auto* reloadedAppearanceTuningBody = control<QWidget>(reopenedDlg, Vpv::ObjectName("colour.card.appearance_tuning.body"));
			auto* reloadedAppearanceMeasured = control<QComboBox>(reopenedDlg, Vpv::ObjectName("colour.appearance_screen_white_measured"));
			auto* reloadedAppearanceHonourL11 = control<QComboBox>(reopenedDlg, Vpv::ObjectName("colour.appearance_honour_l11"));
			require(reloadedAppearanceTuningBody->isAncestorOf(reloadedAppearanceMeasured) &&
				reloadedAppearanceTuningBody->isAncestorOf(reloadedAppearanceHonourL11),
				"Unit 2 reload: appearance tuning controls must live inside their card body");
			require(reloadedAppearanceMeasured->isEnabled() && reloadedAppearanceHonourL11->isEnabled(),
				"Unit 2 reload: CAM16 appearance tuning controls must be enabled on initial open when appearance=on");
			require(!strength->keyboardTracking() && !whiteNits->keyboardTracking(),
				"HIGH #2 reload: CAM16 spinboxes must keep keyboardTracking(false)");
		}
	}

	// Wave B (T-B1) comprehensive UI cards, choices, defaults, feature locks, round-trip persistence,
	// and Bill's config.vprenderer.scaling.display_bit_depth greying on VP-V + live restoration on Original.
	void testWaveBTB1ControlsLocksDefaultsAndBillsDisplayBitDepth()
	{
		Vpv::RegisterConfigProviders();
		QTemporaryDir dir;
		const QString path = WriteFixture(dir,
			"[general]\nrenderer: VP Renderer\n"
			"[vprenderer]\nsdr_target_nits: 100\n"
			"[vprenderer.scaling.Default]\nupscaler: ewa_lanczossharp\ndownscaler: hermite\nsigmoid: on\n"
			"deband_strength: default\ndithering: blue_noise\ndisplay_bit_depth: output\n"
			"[queue]\ntarget_latency_ms: 250\n");
		const QString vpv = VpvPath(path);
		const std::string hostBefore = FileText(path);

		auto requireChoices = [](QComboBox* combo, const char* name, std::initializer_list<const char*> want)
		{
			for (const char* tok : want)
				require(combo->findData(QString::fromLatin1(tok)) >= 0,
					(std::string("T-B1 combo missing choice ") + tok + " on " + name).c_str());
		};
		auto pickData = [](QComboBox* combo, const char* tok)
		{
			const int idx = combo->findData(QString::fromLatin1(tok));
			require(idx >= 0, (std::string("T-B1 missing token: ") + tok).c_str());
			combo->setCurrentIndex(idx);
			QCoreApplication::processEvents();
		};
		auto effCombo = [](QComboBox* combo) -> QString
		{
			const QString d = combo->currentData().toString().trimmed();
			return d.isEmpty() ? combo->property("effectiveValue").toString().trimmed() : d;
		};

		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QCoreApplication::processEvents();

			// 1. Input > Latency mode: latency_mode (standard|avr_safe|games|competitive) + td_games_mode (locked unless games).
			auto* latencyCard = control<QWidget>(dlg, Vpv::ObjectName("input.card.latency.body"));
			auto* latencyMode = control<QComboBox>(dlg, Vpv::ObjectName("input.latency_mode"));
			auto* tdGames = control<QComboBox>(dlg, Vpv::ObjectName("input.td_games_mode"));
			require(latencyCard->isAncestorOf(latencyMode) && latencyCard->isAncestorOf(tdGames),
				"T-B1: latency_mode and td_games_mode must live inside input.card.latency.body");
			requireChoices(latencyMode, "latency_mode", { "standard", "avr_safe", "games", "competitive" });
			requireChoices(tdGames, "td_games_mode", { "off", "on" });
			require(Vpv::SameValue(effCombo(latencyMode).toStdString(), "standard") &&
				Vpv::SameValue(effCombo(tdGames).toStdString(), "off"),
				"T-B1: latency_mode defaults to standard and td_games_mode defaults to off");
			require(!tdGames->isEnabled(), "T-B1: td_games_mode must be locked when latency_mode is standard");
			pickData(latencyMode, "avr_safe");
			require(!tdGames->isEnabled(), "T-B1: td_games_mode must stay locked when latency_mode is avr_safe");
			pickData(latencyMode, "competitive");
			require(!tdGames->isEnabled(), "T-B1: td_games_mode must stay locked when latency_mode is competitive");
			pickData(latencyMode, "games");
			require(tdGames->isEnabled(), "T-B1: td_games_mode must unlock when latency_mode is games");
			pickData(latencyMode, "standard");
			require(!tdGames->isEnabled(), "T-B1: td_games_mode must re-lock when leaving games");
			pickData(latencyMode, "games");
			pickData(tdGames, "on");

			// 2. Repair > Grain separation + Advanced tuning lock (grain_separation_stepdown_share + grain_sep_repeat_gate).
			auto* grainCard = control<QWidget>(dlg, Vpv::ObjectName("repair.card.grain_separation.body"));
			auto* grainTuningCard = control<QWidget>(dlg, Vpv::ObjectName("repair.card.grain_separation_tuning.body"));
			auto* grainSep = control<QComboBox>(dlg, Vpv::ObjectName("repair.grain_separation"));
			auto* stepdown = control<QDoubleSpinBox>(dlg, Vpv::ObjectName("repair.grain_separation_stepdown_share"));
			auto* repeatGate = control<QComboBox>(dlg, Vpv::ObjectName("repair.grain_sep_repeat_gate"));
			require(grainCard->isAncestorOf(grainSep) &&
				grainTuningCard->isAncestorOf(stepdown) && grainTuningCard->isAncestorOf(repeatGate),
				"T-B1: grain_separation and its tuning controls must sit on their Repair cards");
			requireChoices(grainSep, "grain_separation", { "off", "auto", "full", "lean", "minimal" });
			requireChoices(repeatGate, "grain_sep_repeat_gate", { "auto", "off" });
			require(Vpv::SameValue(effCombo(grainSep).toStdString(), "off") &&
				std::abs(stepdown->value() - 12.0) < 1e-6 &&
				Vpv::SameValue(effCombo(repeatGate).toStdString(), "auto"),
				"T-B1: grain_separation defaults to off, stepdown_share to 12, repeat_gate to auto");
			require(!stepdown->isEnabled() && !repeatGate->isEnabled(),
				"T-B1: grain_separation tuning must be locked while grain_separation is off");
			for (const char* activeMode : { "auto", "full", "lean", "minimal" })
			{
				pickData(grainSep, activeMode);
				require(stepdown->isEnabled() && repeatGate->isEnabled(),
					(std::string("T-B1: grain_separation tuning must unlock for mode ") + activeMode).c_str());
			}
			pickData(grainSep, "off");
			require(!stepdown->isEnabled() && !repeatGate->isEnabled(),
				"T-B1: grain_separation tuning must re-lock when turned off");
			pickData(grainSep, "auto");
			stepdown->setValue(18.0);
			QCoreApplication::processEvents();
			pickData(repeatGate, "off");

			// 3. Output > Output depth (auto|8|10|12) + Bill's config.vprenderer.scaling.display_bit_depth greyed on VP-V
			//    and restored LIVE on Original pathway (and re-greyed LIVE on flipping back to VP-V).
			auto* outDepthCard = control<QWidget>(dlg, Vpv::ObjectName("output.card.output_depth.body"));
			auto* outDepth = control<QComboBox>(dlg, Vpv::ObjectName("output.output_depth"));
			require(outDepthCard->isAncestorOf(outDepth), "T-B1: output_depth must live in output.card.output_depth.body");
			requireChoices(outDepth, "output_depth", { "auto", "8", "10", "12" });
			require(Vpv::SameValue(effCombo(outDepth).toStdString(), "auto"), "T-B1: output_depth defaults to auto");
			auto* billDepth = control<QWidget>(window, QStringLiteral("config.vprenderer.scaling.display_bit_depth"));
			require(!billDepth->isEnabled() &&
				billDepth->toolTip().startsWith(QStringLiteral("Managed by VP-V: use Output depth")),
				("T-B1: Bill's display_bit_depth must be greyed on VP-V with Output depth tooltip, got: " + S(billDepth->toolTip())).c_str());
			auto* pathway = control<QComboBox>(dlg, Vpv::ObjectName("pathway"));
			pathway->setCurrentIndex(1);   // live flip -> Original
			QCoreApplication::processEvents();
			require(billDepth->isEnabled() && !billDepth->toolTip().startsWith(QStringLiteral("Managed by VP-V")),
				("T-B1: live flip to Original must restore Bill's display_bit_depth enabled & tooltip, got: " + S(billDepth->toolTip())).c_str());
			pathway->setCurrentIndex(0);   // live flip -> VP-V
			QCoreApplication::processEvents();
			require(!billDepth->isEnabled() &&
				billDepth->toolTip().startsWith(QStringLiteral("Managed by VP-V: use Output depth")),
				"T-B1: live flip back to VP-V must re-grey Bill's display_bit_depth");
			pickData(outDepth, "10");

			// 4. Colour > Display mapping: hdr10_plus (off|auto).
			auto* dvCard = control<QWidget>(dlg, Vpv::ObjectName("colour.card.dv.body"));
			auto* hdr10Plus = control<QComboBox>(dlg, Vpv::ObjectName("colour.hdr10_plus"));
			require(dvCard->isAncestorOf(hdr10Plus), "T-B1: hdr10_plus must live in colour.card.dv.body");
			requireChoices(hdr10Plus, "hdr10_plus", { "off", "auto" });
			require(Vpv::SameValue(effCombo(hdr10Plus).toStdString(), "off"), "T-B1: hdr10_plus defaults to off");
			pickData(hdr10Plus, "auto");

			// 5. Repair > Temporal detail: td_lookahead_frames (4|6), locked when temporal_detail == off.
			auto* tdCard = control<QWidget>(dlg, Vpv::ObjectName("repair.card.temporal_detail.body"));
			auto* tdToggle = control<QComboBox>(dlg, Vpv::ObjectName("repair.temporal_detail"));
			auto* tdLookahead = control<QComboBox>(dlg, Vpv::ObjectName("repair.td_lookahead_frames"));
			require(tdCard->isAncestorOf(tdToggle) && tdCard->isAncestorOf(tdLookahead),
				"T-B1: td_lookahead_frames must live beside temporal_detail in repair.card.temporal_detail.body");
			requireChoices(tdLookahead, "td_lookahead_frames", { "4", "6" });
			require(Vpv::SameValue(effCombo(tdLookahead).toStdString(), "4"), "T-B1: td_lookahead_frames defaults to 4");
			require(!tdLookahead->isEnabled(), "T-B1: td_lookahead_frames must be locked while temporal_detail is off");
			pickData(tdToggle, "shadow");
			require(tdLookahead->isEnabled(), "T-B1: td_lookahead_frames must unlock when temporal_detail is shadow");
			pickData(tdToggle, "on");
			require(tdLookahead->isEnabled(), "T-B1: td_lookahead_frames must stay unlocked when temporal_detail is on");
			pickData(tdToggle, "off");
			require(!tdLookahead->isEnabled(), "T-B1: td_lookahead_frames must re-lock when temporal_detail is off");
			pickData(tdToggle, "shadow");
			pickData(tdLookahead, "6");

			// 6. Motion > Fast objects: fast_objects (off|on) + locked fast_object_storm_ceiling.
			auto* foCard = control<QWidget>(dlg, Vpv::ObjectName("motion.card.fast_objects.body"));
			auto* fastObjects = control<QComboBox>(dlg, Vpv::ObjectName("motion.fast_objects"));
			auto* stormCeiling = control<QDoubleSpinBox>(dlg, Vpv::ObjectName("motion.fast_object_storm_ceiling"));
			require(foCard->isAncestorOf(fastObjects) && foCard->isAncestorOf(stormCeiling),
				"T-B1: fast_objects and fast_object_storm_ceiling must live in motion.card.fast_objects.body");
			requireChoices(fastObjects, "fast_objects", { "off", "on" });
			require(Vpv::SameValue(effCombo(fastObjects).toStdString(), "off") &&
				std::abs(stormCeiling->value() - 4.0) < 1e-6,
				"T-B1: fast_objects defaults to off and fast_object_storm_ceiling defaults to 4");
			auto* camModel = control<QCheckBox>(dlg, Vpv::ObjectName("camera.camera_model"));
			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): camera_model defaults ON, and Fast objects
			// stays unconditionally locked because the old P7/P8 camera record is no longer produced.
			require(camModel->isChecked() && !fastObjects->isEnabled(),
				"T-B1 (owner 28 Dec 2026): fast_objects must stay locked even while camera_model defaults ON");
			require(!stormCeiling->isEnabled(), "T-B1: fast_object_storm_ceiling must stay locked while fast_objects is locked");
			camModel->setChecked(false);
			QCoreApplication::processEvents();
			require(!fastObjects->isEnabled() && !stormCeiling->isEnabled(),
				"T-B1: fast_objects stays locked when camera_model is unticked");
			camModel->setChecked(true);
			QCoreApplication::processEvents();
			require(!fastObjects->isEnabled() && !stormCeiling->isEnabled(),
				"T-B1: fast_objects stays locked when camera_model is ticked back on");

			saveVpv(dlg);
		}

		// 7. Verify Bill untouched, vpv.cfg stores every T-B1 key cleanly, schema validates, and reopen restores all controls & unlocks.
		require(FileText(path) == hostBefore, "T-B1: Bill's VideoProcessor.cfg must remain byte-identical after VP-V save");
		requireVpReads(path);
		ConfigFile saved;
		require(saved.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "T-B1: reload saved vpv.cfg");
		const std::string main = DefaultProfile(path);
		for (const auto& kv : std::initializer_list<std::pair<const char*, const char*>>{
			{ "latency_mode", "games" },
			{ "td_games_mode", "on" },
			{ "grain_separation", "auto" },
			{ "grain_separation_stepdown_share", "18" },
			{ "grain_sep_repeat_gate", "off" },
			{ "output_depth", "10" },
			{ "hdr10_plus", "auto" },
			{ "temporal_detail", "shadow" },
			{ "td_lookahead_frames", "6" },
		})
		{
			std::string got;
			require(saved.TryGetString(main, kv.first, got) && Vpv::SameValue(got, kv.second),
				(std::string("T-B1 saved value mismatch for ") + kv.first + ": got '" + got + "', expected '" + kv.second + "'").c_str());
		}

		{
			ConfigEditorWindow reopened(path, 0, true);
			QDialog& reopenedDlg = openVpv(reopened);
			QCoreApplication::processEvents();
			require(effCombo(control<QComboBox>(reopenedDlg, Vpv::ObjectName("input.latency_mode"))) == QStringLiteral("games") &&
				control<QComboBox>(reopenedDlg, Vpv::ObjectName("input.td_games_mode"))->isEnabled() &&
				effCombo(control<QComboBox>(reopenedDlg, Vpv::ObjectName("input.td_games_mode"))) == QStringLiteral("on"),
				"T-B1 reload: latency_mode=games + td_games_mode=on unlocked and restored");
			require(effCombo(control<QComboBox>(reopenedDlg, Vpv::ObjectName("repair.grain_separation"))) == QStringLiteral("auto") &&
				control<QDoubleSpinBox>(reopenedDlg, Vpv::ObjectName("repair.grain_separation_stepdown_share"))->isEnabled() &&
				std::abs(control<QDoubleSpinBox>(reopenedDlg, Vpv::ObjectName("repair.grain_separation_stepdown_share"))->value() - 18.0) < 1e-6 &&
				control<QComboBox>(reopenedDlg, Vpv::ObjectName("repair.grain_sep_repeat_gate"))->isEnabled() &&
				effCombo(control<QComboBox>(reopenedDlg, Vpv::ObjectName("repair.grain_sep_repeat_gate"))) == QStringLiteral("off"),
				"T-B1 reload: grain_separation + tuning unlocked and restored");
			require(effCombo(control<QComboBox>(reopenedDlg, Vpv::ObjectName("output.output_depth"))) == QStringLiteral("10") &&
				effCombo(control<QComboBox>(reopenedDlg, Vpv::ObjectName("colour.hdr10_plus"))) == QStringLiteral("auto"),
				"T-B1 reload: output_depth=10 and hdr10_plus=auto restored");
			require(control<QComboBox>(reopenedDlg, Vpv::ObjectName("repair.td_lookahead_frames"))->isEnabled() &&
				effCombo(control<QComboBox>(reopenedDlg, Vpv::ObjectName("repair.td_lookahead_frames"))) == QStringLiteral("6"),
				"T-B1 reload: td_lookahead_frames=6 unlocked and restored");
			require(!control<QComboBox>(reopenedDlg, Vpv::ObjectName("motion.fast_objects"))->isEnabled() &&
				!control<QDoubleSpinBox>(reopenedDlg, Vpv::ObjectName("motion.fast_object_storm_ceiling"))->isEnabled(),
				"T-B1 reload (owner 28 Dec 2026): fast_objects and storm_ceiling remain locked");
		}
	}

	// Unit 2 (Phase 1) Red-Team adversarial test 3: all 5 stranded Fixes-under-test keys placed (allRaw hidden),
	// Scaling/Motion Advanced demotions, Motion engine lock on render_ahead + intent_motion, Output moves for
	// dither_need + calibration_lut_stage, Dynamic Drive stub tab removal + black_protection on LedDrivePage > Advanced,
	// and input.delay wording pointing to Input > Main instead of Queue page.
	void testPhase1PlacementsAndAllRawHidden()
	{
		Vpv::RegisterConfigProviders();
		QTemporaryDir dir;
		const QString path = WriteFixture(dir,
			"[general]\nrenderer: VP Renderer\n"
			"[vprenderer]\nsdr_target_nits: 100\n"
			"[queue]\ntarget_latency_ms: 250\n"
			"[led_drive.Default]\nenabled: true\ncommand_source: compensate\n"
			"[projector.Default]\nprotocol: barco_ascii\nport: COM1\n");
		const QString vpv = VpvPath(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QCoreApplication::processEvents();

			// 1. rendererSection.allRawGroup is hidden and ZERO of the 5 stranded keys remain in allRawGroup.
			auto* allRawGroup = control<QWidget>(dlg, QStringLiteral("rendererSection.allRawGroup"));
			require(allRawGroup->isHidden(),
				"Unit 2: rendererSection.allRawGroup must be hidden once all stranded keys are placed");
			auto* motionAdv = control<QWidget>(dlg, Vpv::ObjectName("motion.advanced"));
			auto* motionMain = control<QWidget>(dlg, Vpv::ObjectName("motion.main"));
			auto* motionShapingBody = control<QWidget>(dlg, Vpv::ObjectName("motion.card.shaping.body"));
			for (const char* key : { "optical_flow_global", "optical_flow_global_fallback", "optical_flow_fb_check", "source_class" })
			{
				auto* w = control<QWidget>(dlg, QStringLiteral("config.vprenderer.") + QString::fromLatin1(key));
				require(!allRawGroup->isAncestorOf(w),
					(std::string("Unit 2: stranded key still in allRawGroup: ") + key).c_str());
				require(motionAdv->isAncestorOf(w) && motionShapingBody->isAncestorOf(w),
					(std::string("Unit 2: key must live inside motion.advanced / motion.card.shaping.body: ") + key).c_str());
			}
			auto* scalingAdv = control<QWidget>(dlg, Vpv::ObjectName("scaling.advanced"));
			auto* scalingMain = control<QWidget>(dlg, Vpv::ObjectName("scaling.main"));
			auto* scalingSteadinessBody = control<QWidget>(dlg, Vpv::ObjectName("scaling.card.steadiness.body"));
			auto* ssimFloor = control<QWidget>(dlg, QStringLiteral("config.vprenderer.ssim_bitrate_floor"));
			require(!allRawGroup->isAncestorOf(ssimFloor) && scalingAdv->isAncestorOf(ssimFloor) && scalingSteadinessBody->isAncestorOf(ssimFloor),
				"Unit 2: ssim_bitrate_floor must live inside scaling.advanced / scaling.card.steadiness.body, not allRawGroup");

			// 2. source_geometry_detect (mode combo + conditional custom QLineEdit) and rebase_kernel_match live on Scaling > Advanced.
			auto* sgdMode = control<QComboBox>(dlg, Vpv::ObjectName("scaling.source_geometry_detect.mode"));
			auto* sgdEdit = control<QLineEdit>(dlg, Vpv::ObjectName("scaling.source_geometry_detect"));
			auto* kernelMatch = control<QWidget>(dlg, Vpv::ObjectName("scaling.rebase_kernel_match"));
			require(scalingAdv->isAncestorOf(sgdMode) && scalingAdv->isAncestorOf(sgdEdit) && scalingAdv->isAncestorOf(kernelMatch),
				"Unit 2: source_geometry_detect and rebase_kernel_match must live inside vpv.scaling.advanced");
			require(!scalingMain->isAncestorOf(sgdMode) && !scalingMain->isAncestorOf(sgdEdit) && !scalingMain->isAncestorOf(kernelMatch),
				"Unit 2: source_geometry_detect and rebase_kernel_match must NOT live inside vpv.scaling.main");

			const int allIdx = sgdMode->findData(QStringLiteral("all"));
			const int unsetIdx = sgdMode->findData(QString());
			const int convIdx = sgdMode->findData(QStringLiteral("conventional"));
			const int customIdx = sgdMode->findData(QStringLiteral("custom"));
			require((allIdx >= 0 || unsetIdx >= 0) && convIdx >= 0 && customIdx >= 0,
				"Unit 2: source_geometry_detect.mode must offer all/default, conventional, and custom");
			if (allIdx >= 0)
			{
				sgdMode->setCurrentIndex(allIdx);
				QCoreApplication::processEvents();
				require(sgdEdit->isHidden(), "Unit 2: source_geometry_detect mode 'all' must hide custom QLineEdit");
			}
			if (unsetIdx >= 0)
			{
				sgdMode->setCurrentIndex(unsetIdx);
				QCoreApplication::processEvents();
				require(sgdEdit->isHidden(), "Unit 2: source_geometry_detect default mode must hide custom QLineEdit");
			}
			sgdMode->setCurrentIndex(convIdx);
			QCoreApplication::processEvents();
			require(sgdEdit->isHidden(), "Unit 2: source_geometry_detect mode 'conventional' must hide custom QLineEdit");
			sgdMode->setCurrentIndex(customIdx);
			QCoreApplication::processEvents();
			require(!sgdEdit->isHidden() && sgdEdit->isEnabled(),
				"Unit 2: source_geometry_detect mode 'custom' must show and enable custom QLineEdit");
			sgdEdit->setText(QStringLiteral("1920x1080, 1280x720"));
			emit sgdEdit->editingFinished();
			QCoreApplication::processEvents();

			// 3. dejudder_estimate_ahead lives on Motion > Advanced (NOT Motion > Main).
			auto* estAhead = control<QWidget>(dlg, Vpv::ObjectName("motion.dejudder_estimate_ahead"));
			require(motionAdv->isAncestorOf(estAhead) && !motionMain->isAncestorOf(estAhead),
				"Unit 2: dejudder_estimate_ahead must live inside vpv.motion.advanced, not vpv.motion.main");

			// 4. render_ahead, intent_motion, and camera_model (MED #6) lock to vector_demand
			//    (negative control: enabled when on, disabled when off, re-enabled when on).
			auto* vectorDemand = control<QComboBox>(dlg, Vpv::ObjectName("motion.vector_demand"));
			auto* renderAhead = control<QWidget>(dlg, Vpv::ObjectName("motion.render_ahead"));
			auto* intentMotion = control<QWidget>(dlg, Vpv::ObjectName("motion.intent_motion"));
			auto* cameraModel = control<QCheckBox>(dlg, Vpv::ObjectName("camera.camera_model"));
			require(renderAhead->isEnabled() && intentMotion->isEnabled() && cameraModel->isEnabled(),
				"Unit 2 + MED #6 negative control (vector_demand=on): render_ahead, intent_motion, and camera_model must start enabled");
			vectorDemand->setCurrentIndex(vectorDemand->findData(QStringLiteral("off")));
			QCoreApplication::processEvents();
			require(!renderAhead->isEnabled() && !intentMotion->isEnabled() && !cameraModel->isEnabled(),
				"Unit 2 + MED #6 (vector_demand=off): render_ahead, intent_motion, and camera_model must disable when motion engine is off");
			vectorDemand->setCurrentIndex(vectorDemand->findData(QStringLiteral("on")));
			QCoreApplication::processEvents();
			require(renderAhead->isEnabled() && intentMotion->isEnabled() && cameraModel->isEnabled(),
				"Unit 2 + MED #6 (vector_demand=on again): render_ahead, intent_motion, and camera_model must re-enable");

			// 5. dither_need lives inside Output > Main (output.card.dither_need) and calibration_lut_stage inside Output > Advanced (output.card.calibration_lut_stage), NOT vpv.expert.
			auto* outputMain = control<QWidget>(dlg, Vpv::ObjectName("output.main"));
			auto* outputAdv = control<QWidget>(dlg, Vpv::ObjectName("output.advanced"));
			auto* expertTab = control<QWidget>(dlg, Vpv::ObjectName("expert"));
			auto* ditherNeedCard = control<QWidget>(dlg, Vpv::ObjectName("output.card.dither_need"));
			auto* ditherNeed = control<QComboBox>(dlg, Vpv::ObjectName("expert.dither_need"));
			auto* lutStageCard = control<QWidget>(dlg, Vpv::ObjectName("output.card.calibration_lut_stage"));
			auto* lutStage = control<QComboBox>(dlg, Vpv::ObjectName("expert.calibration_lut_stage"));
			require(outputMain->isAncestorOf(ditherNeedCard) && ditherNeedCard->isAncestorOf(ditherNeed) && !expertTab->isAncestorOf(ditherNeed),
				"Unit 2: vpv.expert.dither_need must live inside vpv.output.main (vpv.output.card.dither_need), not vpv.expert");
			require(outputAdv->isAncestorOf(lutStageCard) && lutStageCard->isAncestorOf(lutStage) && !expertTab->isAncestorOf(lutStage),
				"Unit 2: vpv.expert.calibration_lut_stage must live inside vpv.output.advanced (vpv.output.card.calibration_lut_stage), not vpv.expert");

			// 6. black_protection (holding intent_black) lives inside vpv.drivepage.advanced, and redundant Dynamic Drive stub tab is removed from vpv.units.
			auto* drivePageAdv = control<QWidget>(dlg, Vpv::ObjectName("drivepage.advanced"));
			auto* blackProtBody = control<QWidget>(dlg, Vpv::ObjectName("drive.card.black_protection.body"));
			auto* intentBlack = control<QWidget>(dlg, QStringLiteral("config.vprenderer.intent_black"));
			require(drivePageAdv->isAncestorOf(blackProtBody) && blackProtBody->isAncestorOf(intentBlack),
				"Unit 2: vpv.drive.card.black_protection.body (with intent_black) must live inside vpv.drivepage.advanced");
			require(dlg.findChild<QWidget*>(Vpv::ObjectName("drive")) == nullptr,
				"Unit 2: redundant vpv.drive stub tab must not exist");
			auto* units = control<QTabWidget>(dlg, Vpv::ObjectName("units"));
			for (int i = 0; i < units->count(); ++i)
				require(units->tabText(i) != QStringLiteral("Dynamic Drive"),
					"Unit 2: vpv.units must not contain a redundant 'Dynamic Drive' stub tab");

			// 7. vpv.input.delay wording points to Input > Main (not stale Queue page wording).
			const QString delayWithTarget = control<QLabel>(dlg, Vpv::ObjectName("input.delay"))->text();
			require(!delayWithTarget.contains(QStringLiteral("Not set on the Queue page")) &&
				!delayWithTarget.contains(QStringLiteral("Queue page Target delay")),
				("Unit 2: vpv.input.delay retains stale Queue page wording: " + S(delayWithTarget)).c_str());
			require(delayWithTarget.contains(QStringLiteral("Input")) && delayWithTarget.contains(QStringLiteral("250 ms")),
				("Unit 2: vpv.input.delay must point to Input > Main and show 250 ms: " + S(delayWithTarget)).c_str());

			saveVpv(dlg);
		}

		// Verify custom source_geometry_detect saved cleanly and reloads from vpv.cfg.
		ConfigFile config;
		std::string v;
		require(config.Load(vpv.toStdString()) && config.TryGetString(DefaultProfile(path), "source_geometry_detect", v) &&
			v == "1920x1080, 1280x720",
			("Unit 2: custom source_geometry_detect IDs did not save cleanly, got: " + v).c_str());
		requireVpReads(path);

		// Secondary fixture (no target_latency_ms): verify unset delay wording also avoids "Not set on the Queue page".
		{
			QTemporaryDir dir2;
			const QString noTargetPath = WriteFixture(dir2,
				"[general]\nrenderer: VP Renderer\n"
				"[vprenderer]\nsdr_target_nits: 100\n"
				"[queue]\ntarget_frames: 4\n");
			ConfigEditorWindow window(noTargetPath, 0, true);
			QDialog& dlg2 = openVpv(window);
			QCoreApplication::processEvents();
			const QString delayUnset = control<QLabel>(dlg2, Vpv::ObjectName("input.delay"))->text();
			require(!delayUnset.contains(QStringLiteral("Not set on the Queue page")) &&
				!delayUnset.contains(QStringLiteral("Queue page Target delay")),
				("Unit 2: unset vpv.input.delay retains stale Queue page wording: " + S(delayUnset)).c_str());
			require(delayUnset.contains(QStringLiteral("Input")),
				("Unit 2: unset vpv.input.delay must point to Input > Main: " + S(delayUnset)).c_str());
		}
	}

	// Unit 3 (Phase 2) Red-Team adversarial test 1: Developer tab is hidden by default behind vpv.developer.toggle,
	// holds expert/retirement/camera_debug(18)/internals/diagnostics/draft/capture_fixes/planned/stages, keeps everyday
	// tabs clean (negative controls), falls back to Overview when hidden while active, and camera_model still enables/disables
	// all 18 camera debug controls across the Motion -> Developer boundary.
	void testDeveloperTabHiddenByDefaultAndToggleable()
	{
		Vpv::RegisterConfigProviders();
		static const char* const kCameraBoolDebugKeys[] = {
			"camera_labels_gpu", "camera_meas_model_global", "camera_meas_guided_candidate",
			"camera_meas_narrow_window", "camera_meas_e1_skip", "camera_meas_static_gate", "camera_meas_cut_skip",
			"camera_meas_fade_normalised", "camera_meas_flash_bridge", "camera_meas_temporal_seed", "camera_meas_tiny_mover_roi",
			"camera_use_grain", "camera_use_detail", "camera_use_dither", "camera_use_deband", "camera_use_filler", "camera_use_dejudder", "camera_use_drive",
			"camera_fit_water_exclude", "camera_fit_dyn_texture", "camera_fit_static_camera"   // P-MOTION port of r2 1de0715c2
		};
		QTemporaryDir dir;
		const QString path = WriteFixture(dir,
			"[general]\nrenderer: VP Renderer\n"
			"[vprenderer]\nsdr_target_nits: 100\n"
			"[queue]\ntarget_latency_ms: 250\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		QCoreApplication::processEvents();

		auto* units = control<QTabWidget>(dlg, Vpv::ObjectName("units"));
		auto* devToggle = control<QCheckBox>(dlg, Vpv::ObjectName("developer.toggle"));
		require(!devToggle->isChecked(), "Unit 3: vpv.developer.toggle must start unchecked by default");

		auto* devTab = control<QWidget>(dlg, Vpv::ObjectName("developer"));
		int devIdx = -1;
		for (int i = 0; i < units->count(); ++i)
			if (units->widget(i) == devTab) { devIdx = i; break; }
		require(devIdx >= 0, "Unit 3: vpv.developer must exist as a tab on vpv.units");
		require(!units->isTabVisible(devIdx), "Unit 3: vpv.developer tab must be hidden by default");

		// Positive placement assertions: all developer/diagnostic/internal/planned/stages cards live under vpv.developer.
		auto* expert = control<QWidget>(dlg, Vpv::ObjectName("expert"));
		auto* retirement = control<QWidget>(dlg, Vpv::ObjectName("retirement"));
		auto* cameraDebugCard = control<QWidget>(dlg, Vpv::ObjectName("developer.card.camera_debug"));
		auto* motionInternalsCard = control<QWidget>(dlg, Vpv::ObjectName("developer.card.motion_internals"));
		auto* scalingInternalsCard = control<QWidget>(dlg, Vpv::ObjectName("developer.card.scaling_internals"));
		auto* inputDiagCard = control<QWidget>(dlg, Vpv::ObjectName("developer.card.input_diagnostics"));
		auto* outputReuseCard = control<QWidget>(dlg, Vpv::ObjectName("developer.card.output_reuse"));
		auto* outputReuseBody = control<QWidget>(dlg, Vpv::ObjectName("developer.card.output_reuse.body"));
		auto* captureFixesCard = control<QWidget>(dlg, Vpv::ObjectName("input.card.capture_fixes"));
		auto* repairPlannedCard = control<QWidget>(dlg, Vpv::ObjectName("repair.card.planned"));
		auto* repairStagesCard = control<QWidget>(dlg, Vpv::ObjectName("repair.card.stages"));

		require(devTab->isAncestorOf(expert) && devTab->isAncestorOf(retirement),
			"Unit 3: vpv.developer must be an ancestor of vpv.expert and vpv.retirement");
		require(devTab->isAncestorOf(cameraDebugCard),
			"Unit 3: vpv.developer must be an ancestor of vpv.developer.card.camera_debug");
		require(devTab->isAncestorOf(motionInternalsCard) &&
			motionInternalsCard->isAncestorOf(control<QWidget>(dlg, QStringLiteral("rendererSection.dejudderEstimation"))),
			"Unit 3: vpv.developer.card.motion_internals must hold rendererSection.dejudderEstimation");
		require(devTab->isAncestorOf(scalingInternalsCard) &&
			scalingInternalsCard->isAncestorOf(control<QWidget>(dlg, QStringLiteral("rendererSection.adaptiveDownscale"))) &&
			scalingInternalsCard->isAncestorOf(control<QWidget>(dlg, QStringLiteral("rendererSection.adaptiveUpscale"))),
			"Unit 3: vpv.developer.card.scaling_internals must hold adaptiveDownscale and adaptiveUpscale");
		require(devTab->isAncestorOf(inputDiagCard) &&
			inputDiagCard->isAncestorOf(control<QWidget>(dlg, QStringLiteral("config.vprenderer.intent_display"))),
			"Unit 3: vpv.developer.card.input_diagnostics must hold config.vprenderer.intent_display");
		auto* repeatReuse = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.repeat_render_reuse"));
		require(devTab->isAncestorOf(outputReuseCard) && outputReuseBody->isAncestorOf(repeatReuse) &&
			outputReuseBody->isEnabled() && repeatReuse->isEnabled(),
			"SLICE7-M-01: vpv.developer.card.output_reuse must hold live-wired repeat_render_reuse enabled");
		require(devTab->isAncestorOf(captureFixesCard) &&
			captureFixesCard->isAncestorOf(control<QWidget>(dlg, QStringLiteral("config.general.capture_display_fixes"))),
			"Unit 3: vpv.input.card.capture_fixes (capture_display_fixes) must live inside vpv.developer");
		require(devTab->isAncestorOf(repairPlannedCard) && devTab->isAncestorOf(repairStagesCard),
			"Unit 3: per-unit planned and stages cards (vpv.repair.card.planned/stages) must live inside vpv.developer");

		// All 18 [vpv.camera] debug controls live inside vpv.developer.card.camera_debug (and NOT under vpv.motion).
		auto* motionTab = control<QWidget>(dlg, Vpv::ObjectName("motion"));
		auto* motionMain = control<QWidget>(dlg, Vpv::ObjectName("motion.main"));
		auto* motionCameraCard = control<QWidget>(dlg, Vpv::ObjectName("motion.card.camera"));
		auto* cameraModel = control<QCheckBox>(dlg, Vpv::ObjectName("camera.camera_model"));
		auto* cameraOverlay = control<QComboBox>(dlg, Vpv::ObjectName("camera.camera_model_overlay"));
		require(cameraDebugCard->isAncestorOf(cameraOverlay) && !motionTab->isAncestorOf(cameraOverlay),
			"Unit 3: vpv.camera.camera_model_overlay must live inside vpv.developer.card.camera_debug, not vpv.motion");
		for (const char* key : kCameraBoolDebugKeys)
		{
			auto* box = control<QCheckBox>(dlg, Vpv::ObjectName(QStringLiteral("camera.") + QString::fromLatin1(key)));
			require(cameraDebugCard->isAncestorOf(box),
				(std::string("Unit 3: camera debug switch must live inside vpv.developer.card.camera_debug: ") + key).c_str());
			require(!motionTab->isAncestorOf(box),
				(std::string("Unit 3 negative control: camera debug switch must NOT live inside vpv.motion: ") + key).c_str());
		}

		// Negative controls (everyday cleanliness): everyday tabs stay uncluttered.
		auto* overview = control<QWidget>(dlg, Vpv::ObjectName("overview"));
		auto* inputTab = control<QWidget>(dlg, Vpv::ObjectName("input"));
		auto* inputMain = control<QWidget>(dlg, Vpv::ObjectName("input.main"));
		auto* repairTab = control<QWidget>(dlg, Vpv::ObjectName("repair"));
		require(!overview->isAncestorOf(retirement) && !overview->isAncestorOf(expert),
			"Unit 3 negative control: vpv.overview must NOT be an ancestor of vpv.retirement or vpv.expert");
		require(!inputMain->isAncestorOf(captureFixesCard) && !inputTab->isAncestorOf(captureFixesCard),
			"Unit 3 negative control: vpv.input.main / vpv.input must NOT be an ancestor of vpv.input.card.capture_fixes");
		require(motionMain->isAncestorOf(motionCameraCard) && motionCameraCard->isAncestorOf(cameraModel),
			"Unit 3: vpv.motion.main must be an ancestor of vpv.motion.card.camera holding vpv.camera.camera_model");
		require(!repairTab->isAncestorOf(repairPlannedCard) && !repairTab->isAncestorOf(repairStagesCard),
			"Unit 3 negative control: vpv.repair must NOT be an ancestor of vpv.repair.card.planned or vpv.repair.card.stages");

		// Toggling vpv.developer.toggle shows/hides Developer tab and falls back cleanly to Overview (index 0).
		devToggle->setChecked(true);
		QCoreApplication::processEvents();
		require(units->isTabVisible(devIdx), "Unit 3: checking vpv.developer.toggle must show the Developer tab");
		units->setCurrentIndex(devIdx);
		QCoreApplication::processEvents();
		require(units->currentIndex() == devIdx, "Unit 3: Developer tab must be selectable when visible");
		devToggle->setChecked(false);
		QCoreApplication::processEvents();
		require(!units->isTabVisible(devIdx), "Unit 3: unchecking vpv.developer.toggle must hide the Developer tab");
		require(units->currentIndex() == 0, "Unit 3: hiding active Developer tab must fall back cleanly to Overview (index 0)");

		// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): camera_model starts ON, while all 21 retired legacy
		// switches + camera_model_overlay in Developer stay unconditionally disabled ("No longer used") on both ON and OFF.
		require(cameraModel->isChecked() && !cameraOverlay->isEnabled(),
			"Unit 3 (owner 28 Dec 2026): camera_model starts ON while retired camera_model_overlay stays disabled");
		for (const char* key : kCameraBoolDebugKeys)
		{
			auto* box = control<QCheckBox>(dlg, Vpv::ObjectName(QStringLiteral("camera.") + QString::fromLatin1(key)));
			require(!box->isEnabled() && box->toolTip().contains(QStringLiteral("No longer used"), Qt::CaseInsensitive),
				(std::string("Unit 3: retired camera switch must stay disabled with 'No longer used': ") + key).c_str());
		}

		cameraModel->setChecked(false);
		QCoreApplication::processEvents();
		require(!cameraOverlay->isEnabled(), "Unit 3: turning camera_model OFF keeps retired camera_model_overlay disabled");
		for (const char* key : kCameraBoolDebugKeys)
			require(!control<QCheckBox>(dlg, Vpv::ObjectName(QStringLiteral("camera.") + QString::fromLatin1(key)))->isEnabled(),
				(std::string("Unit 3: turning camera_model OFF keeps retired camera switch disabled: ") + key).c_str());
		cameraModel->setChecked(true);
		QCoreApplication::processEvents();
		require(!cameraOverlay->isEnabled(), "Unit 3: turning camera_model back ON keeps retired camera_model_overlay disabled");
	}

	// Unit 3 (Phase 2) Red-Team adversarial test 2: Clean Overview dashboard — vpv.overview.more removed, status card
	// Unit 3 + Blueprint 5 (T-A2): clean Overview dashboard with live Status card (pathway + fallbacks + 1000 ms QTimer),
	// Estimated GPU Budget card (bar + summary + breakdown + legend + migration note; zero global_tier.* controls),
	// Precision card (fbo_float32 + note updating budget live), and Launch card (Dynamic Drive + Calibration).
	void testCleanOverviewDashboardAndGpuBudgetCard()
	{
		Vpv::RegisterConfigProviders();
		QTemporaryDir dir;
		const QString path = WriteFixture(dir,
			"[general]\nrenderer: VP Renderer\n"
			"[vprenderer]\nsdr_target_nits: 100\n"
			"[queue]\ntarget_latency_ms: 250\n"
			"[led_drive.Default]\nenabled: true\ncommand_source: compensate\n"
			"[projector.Default]\nprotocol: barco_ascii\nport: COM1\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		QCoreApplication::processEvents();

		auto* overview = control<QWidget>(dlg, Vpv::ObjectName("overview"));
		// 1. Nested vpv.overview.more sub-tabs are completely gone.
		require(dlg.findChild<QWidget*>(Vpv::ObjectName("overview.more")) == nullptr,
			"Unit 3: nested vpv.overview.more sub-tabs must no longer exist");

		// 2. Status card holds pathway status and fallbacks (with its 1000 ms QTimer direct child); global_tier.chips removed.
		auto* statusCard = control<QWidget>(dlg, Vpv::ObjectName("overview.card.status"));
		auto* pathwayStatus = control<QLabel>(dlg, Vpv::ObjectName("overview.status.pathway"));
		auto* fallbacks = control<QLabel>(dlg, Vpv::ObjectName("fallbacks"));
		require(dlg.findChild<QWidget*>(Vpv::ObjectName("global_tier.chips")) == nullptr,
			"Blueprint 5: vpv.global_tier.chips must be removed");
		require(overview->isAncestorOf(statusCard) &&
			statusCard->isAncestorOf(pathwayStatus) && !pathwayStatus->text().trimmed().isEmpty() &&
			statusCard->isAncestorOf(fallbacks),
			"Unit 3: vpv.overview.card.status must live in Overview and hold pathway and fallbacks");
		bool has1000MsTimer = false;
		for (QTimer* t : fallbacks->findChildren<QTimer*>(QString(), Qt::FindDirectChildrenOnly))
			if (t->interval() == 1000) has1000MsTimer = true;
		require(has1000MsTimer, "Unit 3: vpv.fallbacks must keep its 1000 ms QTimer as a direct child");

		// 3. Zero global_tier.* controls remain; overview.card.budget holds bar, summary, breakdown, legend, migration_note.
		for (const char* removed : { "overview.card.presets", "global_tier.btn.classic", "global_tier.btn.low",
			"global_tier.btn.mid", "global_tier.btn.upper", "global_tier.reset", "global_tier.name", "global_tier.summary" })
			require(dlg.findChild<QWidget*>(Vpv::ObjectName(QString::fromLatin1(removed))) == nullptr,
				(std::string("Blueprint 5: removed global tier widget still present: ") + removed).c_str());

		auto* budgetCard = control<QWidget>(dlg, Vpv::ObjectName("overview.card.budget"));
		auto* budgetBar = control<QProgressBar>(dlg, Vpv::ObjectName("overview.budget.bar"));
		auto* budgetSummary = control<QLabel>(dlg, Vpv::ObjectName("overview.budget.summary"));
		auto* budgetBreakdown = control<QLabel>(dlg, Vpv::ObjectName("overview.budget.breakdown"));
		auto* migrationNote = control<QLabel>(dlg, Vpv::ObjectName("overview.migration_note"));
		require(overview->isAncestorOf(budgetCard) && budgetCard->isAncestorOf(budgetBar) &&
			budgetCard->isAncestorOf(budgetSummary) && budgetCard->isAncestorOf(budgetBreakdown) &&
			budgetCard->isAncestorOf(migrationNote) &&
			!budgetSummary->isHidden() && !budgetSummary->text().trimmed().isEmpty(),
			"Blueprint 5: vpv.overview.card.budget must live on Overview with visible bar, summary, breakdown, and migration_note");

		// Live update via Precision card fbo_float32 toggle (-2.80 ms when off, +2.80 ms back when on).
		const double msInitial = budgetBar->property("measuredMs").toDouble();
		auto* fboFloat = control<QComboBox>(dlg, Vpv::ObjectName("colour.fbo_float32"));
		fboFloat->setCurrentIndex(fboFloat->findData(QStringLiteral("off")));
		QCoreApplication::processEvents();
		require(std::abs(budgetBar->property("measuredMs").toDouble() - (msInitial - 2.80)) < 1e-6,
			"Blueprint 5: turning fbo_float32 off must reduce Overview GPU budget bar by 2.80 ms live");
		fboFloat->setCurrentIndex(fboFloat->findData(QStringLiteral("auto")));
		QCoreApplication::processEvents();
		require(std::abs(budgetBar->property("measuredMs").toDouble() - msInitial) < 1e-6,
			"Blueprint 5: restoring fbo_float32=auto must restore Overview GPU budget bar live");

		// 4. Precision card and Launch card.
		auto* precisionCard = control<QWidget>(dlg, Vpv::ObjectName("overview.card.precision"));
		require(overview->isAncestorOf(precisionCard) &&
			precisionCard->isAncestorOf(fboFloat) &&
			precisionCard->isAncestorOf(control<QLabel>(dlg, Vpv::ObjectName("full_precision.note"))),
			"Unit 3: vpv.overview.card.precision must hold vpv.colour.fbo_float32 and vpv.full_precision.note");

		auto* launchCard = control<QWidget>(dlg, Vpv::ObjectName("overview.card.launch"));
		auto* openDrive = control<QPushButton>(dlg, Vpv::ObjectName("drive.subpage.Dynamic Drive"));
		auto* openCal = control<QPushButton>(dlg, Vpv::ObjectName("output.subpage.Calibration"));
		require(overview->isAncestorOf(launchCard) && launchCard->isAncestorOf(openDrive) && launchCard->isAncestorOf(openCal),
			"Unit 3: vpv.overview.card.launch must hold BOTH vpv.drive.subpage.Dynamic Drive and vpv.output.subpage.Calibration");
	}

	// Unit 3 (Phase 2) Red-Team adversarial test 3: System tab (vpv.both) renamed "System", holds the exact 5
	// consolidated cards, stays unlocked & editable on Original pathway while VP-V unit tabs lock, and every page
	// (Overview, unit tabs, System, Developer when shown, Dynamic Drive, Calibration) fits 1040x700 with 0 px horizontal scroll.
	void testSystemTabFiveCardsAndOriginalUnlocked()
	{
		Vpv::RegisterConfigProviders();
		const bool emptyBefore = QFontDatabase::families().isEmpty();
		{
			VpvTest::ScopedVpvOffscreenFont scopedFont;
#if defined(_WIN32)
			require(!QFontDatabase::families().isEmpty(),
				"ScopedVpvOffscreenFont must load a Windows system font so viewport-fit checks never skip-pass");
#endif
			QTemporaryDir dir;
		const QString path = WriteFixture(dir,
			"[general]\nrenderer: VP Renderer\n"
			"[vprenderer]\nsdr_target_nits: 100\n"
			"[vprenderer.Cinema]\nquality: high\n"
			"[queue]\ntarget_latency_ms: 250\n"
			"[led_drive.Default]\nenabled: true\ncommand_source: compensate\n"
			"[projector.Default]\nprotocol: barco_ascii\nport: COM1\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		QCoreApplication::processEvents();

		auto* units = control<QTabWidget>(dlg, Vpv::ObjectName("units"));
		auto* systemTab = control<QWidget>(dlg, Vpv::ObjectName("both"));
		int bothIdx = -1;
		for (int i = 0; i < units->count(); ++i)
			if (units->widget(i) == systemTab) { bothIdx = i; break; }
		require(bothIdx >= 0 && units->tabText(bothIdx) == QStringLiteral("System"),
			("Unit 3: vpv.both tab must be titled 'System', got: " + (bothIdx >= 0 ? S(units->tabText(bothIdx)) : std::string("<missing>"))).c_str());

		struct SystemCardSpec { const char* id; std::vector<const char*> controls; std::vector<const char*> notes; };
		const std::vector<SystemCardSpec> expectedCards = {
			{ "room_lights",
				{ "config.ambient.mode", "config.ambient.room", "config.ambient.lux_lit", "config.ambient.lux_dark",
				  "config.ambient.hold_s", "config.ambient.port", "config.ambient.baud" },
				{ "vpv.both.room_lights.note" } },
			{ "capture_bridges",
				{ "config.decklink.ycbcr_12bit_capture", "config.general.dv_tunnel_handoff",
				  "config.general.newlldv_sdr_veto", "config.general.bounded_invalid_capture_recovery",
				  "config.general.magewell_recover_faults" },
				{ "vpv.both.magewell_recovery.note" } },
			{ "file_playback",
				{ "config.general.file_av_offset_ms", "config.general.file_led_holdover_ms" },
				{} },
			{ "shortcuts_reports",
				{ "config.shortcuts.global_hotkeys", "config.shortcuts.global_actions",
				  "config.logging.auto_report", "config.logging.report_thumbnail", "config.logging.open_reports" },
				{} },
			{ "profile_rules",
				{ "vpv.both.queue.profile", "vpv.both.vprenderer.profile" },
				{} },
		};

		for (const SystemCardSpec& spec : expectedCards)
		{
			const QString cardName = QStringLiteral("vpv.system.card.") + QString::fromLatin1(spec.id);
			const QList<QWidget*> found = dlg.findChildren<QWidget*>(cardName);
			require(found.size() == 1 && systemTab->isAncestorOf(found.front()),
				(std::string("Unit 3: System card missing or outside vpv.both: ") + spec.id).c_str());
			QWidget* card = found.front();
			for (const char* u : { "overview", "input", "motion", "repair", "scaling", "colour", "output" })
				require(!control<QWidget>(dlg, Vpv::ObjectName(QString::fromLatin1(u)))->isAncestorOf(card),
					(std::string("Unit 3 negative control: System card leaked under ") + u + ": " + spec.id).c_str());
			for (const char* ctrl : spec.controls)
				require(card->isAncestorOf(control<QWidget>(dlg, QString::fromLatin1(ctrl))),
					(std::string("Unit 3: control not inside vpv.system.card.") + spec.id + ": " + ctrl).c_str());
			for (const char* note : spec.notes)
				require(card->isAncestorOf(control<QLabel>(dlg, QString::fromLatin1(note))),
					(std::string("Unit 3: note not inside vpv.system.card.") + spec.id + ": " + note).c_str());
		}

		// Negative control: old fragmented vpv.both.card.* wrappers must be consolidated away.
		for (const char* oldId : { "input", "reports", "keyboard", "bill", "room_lights", "file_playback",
			"magewell_recovery", "profile_use_queue", "profile_use_vprenderer" })
		{
			require(dlg.findChild<QWidget*>(QStringLiteral("vpv.both.card.") + QString::fromLatin1(oldId)) == nullptr,
				(std::string("Unit 3 negative control: stale fragmented card still exists: vpv.both.card.") + oldId).c_str());
		}

		// Switch to Original pathway (index 1): VP-V unit tabs disable, System stays enabled & clickable, and all controls in all 5 cards stay enabled.
		auto* pathway = control<QComboBox>(dlg, Vpv::ObjectName("pathway"));
		pathway->setCurrentIndex(1);
		QCoreApplication::processEvents();
		require(!control<QWidget>(dlg, Vpv::ObjectName("input"))->isEnabled() &&
			!control<QWidget>(dlg, Vpv::ObjectName("motion"))->isEnabled(),
			"Unit 3 negative control: Original pathway must disable VP-V unit tabs");
		require(systemTab->isEnabled() && units->isTabEnabled(bothIdx),
			"Unit 3: System tab must stay enabled on the Original pathway");
		units->setCurrentIndex(bothIdx);
		QCoreApplication::processEvents();
		require(units->currentIndex() == bothIdx, "Unit 3: System tab must stay clickable on the Original pathway");
		for (const SystemCardSpec& spec : expectedCards)
			for (const char* ctrl : spec.controls)
			{
				QWidget* w = control<QWidget>(dlg, QString::fromLatin1(ctrl));
				if (std::string(ctrl) == "config.general.magewell_recover_faults")
					require(!w->isEnabled(), "P-LOST A14: retired magewell_recover_faults stays disabled on Original pathway");
				else
					require(w->isEnabled(),
						(std::string("Unit 3: System card control disabled on Original pathway: ") + ctrl).c_str());
			}

		pathway->setCurrentIndex(0);
		QCoreApplication::processEvents();

		// Width/scroll fit at 1040x700 across Overview, every unit tab, System, Developer (when shown), Dynamic Drive, and Calibration.
		if (QFontDatabase::families().isEmpty())
			return;

		control<QCheckBox>(dlg, Vpv::ObjectName("developer.toggle"))->setChecked(true);
		QCoreApplication::processEvents();

		struct WindowHideGuard { QWidget& w; ~WindowHideGuard() { w.hide(); } } hideGuard{ dlg };
		dlg.resize(1040, 700);
		dlg.show();
		QCoreApplication::processEvents();

		auto* pages = control<QStackedWidget>(dlg, QStringLiteral("vpv.settingsPages"));
		auto findScrollFor = [](QWidget* w) -> QScrollArea*
		{
			for (QWidget* p = w; p; p = p->parentWidget())
				if (auto* sa = qobject_cast<QScrollArea*>(p)) return sa;
			return nullptr;
		};

		// 1. All tabs on vpv.units (Overview, Input..Output, System, Developer).
		auto* section = control<QWidget>(dlg, Vpv::ObjectName("section"));
		for (int i = 0; i < pages->count(); ++i)
			if (pages->widget(i)->isAncestorOf(section)) pages->setCurrentIndex(i);
		QScrollArea* vpvScroll = findScrollFor(section);
		for (int u = 0; u < units->count(); ++u)
		{
			units->setCurrentIndex(u);
			QTabWidget* sub = units->widget(u)->findChild<QTabWidget*>();
			for (int s2 = 0; s2 < (sub ? sub->count() : 1); ++s2)
			{
				if (sub) sub->setCurrentIndex(s2);
				QCoreApplication::processEvents();
				require(vpvScroll && vpvScroll->horizontalScrollBar()->maximum() == 0,
					(QStringLiteral("Unit 3 fit (1040x700): VP-V scrolls sideways on %1 / %2 (%3 px)")
						.arg(units->tabText(u), sub ? sub->tabText(s2) : QString())
						.arg(vpvScroll ? vpvScroll->horizontalScrollBar()->maximum() : -1)).toStdString().c_str());
			}
		}

		// 2. Dynamic Drive (Main & Advanced).
		auto* drivePages = control<QTabWidget>(dlg, Vpv::ObjectName("drivepage.pages"));
		for (int i = 0; i < pages->count(); ++i)
			if (pages->widget(i)->isAncestorOf(drivePages)) pages->setCurrentIndex(i);
		QScrollArea* driveScroll = findScrollFor(drivePages);
		for (int t = 0; t < drivePages->count(); ++t)
		{
			drivePages->setCurrentIndex(t);
			QCoreApplication::processEvents();
			require(driveScroll && driveScroll->horizontalScrollBar()->maximum() == 0,
				(QStringLiteral("Unit 3 fit (1040x700): Dynamic Drive scrolls sideways on %1 (%2 px)")
					.arg(drivePages->tabText(t)).arg(driveScroll ? driveScroll->horizontalScrollBar()->maximum() : -1)).toStdString().c_str());
		}

		// 3. Calibration (Setup & Wizard, Advanced).
		auto* calPages = control<QTabWidget>(dlg, QStringLiteral("calibration.pages"));
		for (int i = 0; i < pages->count(); ++i)
			if (pages->widget(i)->isAncestorOf(calPages)) pages->setCurrentIndex(i);
		QScrollArea* calScroll = findScrollFor(calPages);
		for (int t = 0; t < calPages->count(); ++t)
		{
			calPages->setCurrentIndex(t);
			QCoreApplication::processEvents();
			require(calScroll && calScroll->horizontalScrollBar()->maximum() == 0,
				(QStringLiteral("Unit 3 fit (1040x700): Calibration scrolls sideways on %1 (%2 px)")
					.arg(calPages->tabText(t)).arg(calScroll ? calScroll->horizontalScrollBar()->maximum() : -1)).toStdString().c_str());
		}

		dlg.hide();
		}
		require(!emptyBefore || QFontDatabase::families().isEmpty(),
			"ScopedVpvOffscreenFont must restore empty QFontDatabase for subsequent Pass-1 Bill tests");
	}

	// CUI viewport fit: at the supported minimum window size (760x540), every visible top-level tab and nested
	// sub-tab of the VP-V page fits horizontally without overflow or clipped controls, verified against an
	// in-test oversized-widget negative control.
	void testVpvMinimumViewport760x540FitAllTabs()
	{
		Vpv::RegisterConfigProviders();
		const bool emptyBefore = QFontDatabase::families().isEmpty();
		{
			VpvTest::ScopedVpvOffscreenFont scopedFont;
#if defined(_WIN32)
			require(!QFontDatabase::families().isEmpty(),
				"ScopedVpvOffscreenFont must load a Windows system font so viewport-fit checks never skip-pass");
#endif
			if (QFontDatabase::families().isEmpty())
				return;

		QTemporaryDir dir;
		const QString path = WriteFixture(dir, "[vprenderer]\nsdr_target_nits: 100\n[queue]\ntarget_latency_ms: 250\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		struct WindowHideGuard { QWidget& w; ~WindowHideGuard() { w.hide(); } } hideGuard{ dlg };

		dlg.resize(760, 540);
		dlg.show();
		for (int n = 0; n < 4; ++n) QCoreApplication::processEvents();
		require(dlg.width() == 760 && dlg.height() == 540,
			("CUI fit (760x540): dialog did not resize to 760x540, got " +
				std::to_string(dlg.width()) + "x" + std::to_string(dlg.height())).c_str());

		auto* pages = control<QStackedWidget>(dlg, QStringLiteral("vpv.settingsPages"));
		auto* section = control<QWidget>(dlg, Vpv::ObjectName("section"));
		auto* units = control<QTabWidget>(dlg, Vpv::ObjectName("units"));
		for (int i = 0; i < pages->count(); ++i)
			if (pages->widget(i)->isAncestorOf(section)) pages->setCurrentIndex(i);
		for (int n = 0; n < 4; ++n) QCoreApplication::processEvents();

		QScrollArea* vpvScroll = nullptr;
		for (QWidget* p = section; p && !vpvScroll; p = p->parentWidget())
			vpvScroll = qobject_cast<QScrollArea*>(p);
		require(vpvScroll != nullptr && vpvScroll->widget() != nullptr && vpvScroll->viewport() != nullptr,
			"CUI fit (760x540): VP-V page QScrollArea/viewport missing");

		auto isInsideTabBar = [](const QWidget* w) -> bool
		{
			for (const QWidget* p = w; p; p = p->parentWidget())
				if (qobject_cast<const QTabBar*>(p)) return true;
			return false;
		};

		// S5-M3: shared symmetric layout-settle helper used identically by positive tab checks and negative control.
		auto settleViewportLayout = [&](QWidget* scope)
		{
			if (scope && scope->layout())
				scope->layout()->activate();
			if (vpvScroll->widget() && vpvScroll->widget()->layout())
				vpvScroll->widget()->layout()->activate();
			QEvent req(QEvent::LayoutRequest);
			if (scope)
				QCoreApplication::sendEvent(scope, &req);
			if (vpvScroll->widget())
				QCoreApplication::sendEvent(vpvScroll->widget(), &req);
			QCoreApplication::sendEvent(vpvScroll, &req);
			for (int n = 0; n < 8; ++n)
				QCoreApplication::processEvents();
		};

		auto verifyCurrentTabFits = [&](const QString& label, QWidget* scope)
		{
			settleViewportLayout(scope);
			const int hMax = vpvScroll->horizontalScrollBar()->maximum();
			const int contentW = vpvScroll->widget()->width();
			const int viewW = vpvScroll->viewport()->width();
			require(hMax == 0 && contentW <= viewW,
				(QStringLiteral("CUI fit (760x540): VP-V overflows horizontally on %1 (hMax=%2, content=%3, viewport=%4)")
					.arg(label).arg(hMax).arg(contentW).arg(viewW)).toStdString().c_str());
			for (QWidget* child : scope->findChildren<QWidget*>())
			{
				if (!child->isVisible() || isInsideTabBar(child)) continue;
				const bool isControl =
					qobject_cast<QAbstractButton*>(child) != nullptr ||
					qobject_cast<QComboBox*>(child) != nullptr ||
					qobject_cast<QLineEdit*>(child) != nullptr ||
					qobject_cast<QAbstractSpinBox*>(child) != nullptr ||
					qobject_cast<QSlider*>(child) != nullptr;
				if (!isControl) continue;
				const int rightEdge = child->mapTo(vpvScroll->viewport(), QPoint(child->width(), 0)).x();
				require(child->width() > 0 && rightEdge <= viewW + 2,
					(QStringLiteral("CUI fit (760x540): control '%1' [%2] clipped on %3 (right=%4 > viewport=%5)")
						.arg(child->objectName(), QString::fromLatin1(child->metaObject()->className()), label)
						.arg(rightEdge).arg(viewW)).toStdString().c_str());
			}
		};

		// 1. Default visible tabs (Developer hidden by default).
		int visitedDefault = 0;
		for (int u = 0; u < units->count(); ++u)
		{
			if (!units->isTabVisible(u)) continue;
			units->setCurrentIndex(u);
			QTabWidget* sub = units->widget(u)->findChild<QTabWidget*>();
			if (sub)
			{
				for (int s2 = 0; s2 < sub->count(); ++s2)
				{
					if (!sub->isTabVisible(s2)) continue;
					sub->setCurrentIndex(s2);
					verifyCurrentTabFits(units->tabText(u) + QStringLiteral(" / ") + sub->tabText(s2), sub->widget(s2));
					++visitedDefault;
				}
			}
			else
			{
				verifyCurrentTabFits(units->tabText(u), units->widget(u));
				++visitedDefault;
			}
		}
		require(visitedDefault >= 10,
			("CUI fit (760x540): expected >= 10 default visible VP-V tabs/sub-tabs, checked " +
				std::to_string(visitedDefault)).c_str());

		// 2. Reveal Developer tab and check every Developer sub-tab at 760x540.
		auto* devToggle = control<QCheckBox>(dlg, Vpv::ObjectName("developer.toggle"));
		devToggle->setChecked(true);
		settleViewportLayout(units);
		auto* devTab = control<QWidget>(dlg, Vpv::ObjectName("developer"));
		const int devIdx = units->indexOf(devTab);
		require(devIdx >= 0 && units->isTabVisible(devIdx),
			"CUI fit (760x540): Developer tab must become visible when toggled on");
		units->setCurrentIndex(devIdx);
		auto* devPages = control<QTabWidget>(dlg, Vpv::ObjectName("developer.pages"));
		require(devPages->count() >= 4, "CUI fit (760x540): expected >= 4 Developer sub-tabs");
		for (int s2 = 0; s2 < devPages->count(); ++s2)
		{
			if (!devPages->isTabVisible(s2)) continue;
			devPages->setCurrentIndex(s2);
			verifyCurrentTabFits(QStringLiteral("Developer / ") + devPages->tabText(s2), devPages->widget(s2));
		}

		// 3. In-test negative control: injecting an oversized child widget MUST trigger horizontal overflow on 760x540,
		// proving the scroll/viewport check is non-vacuous; RAII removal restores zero overflow cleanly.
		units->setCurrentIndex(0);
		settleViewportLayout(units->widget(0));
		QLayout* overviewLayout = units->widget(0)->layout();
		require(overviewLayout != nullptr, "CUI fit negative control: Overview tab has no layout");
		{
			std::unique_ptr<QWidget> oversized(new QWidget);
			oversized->setMinimumSize(vpvScroll->viewport()->width() + 200, 8);
			overviewLayout->addWidget(oversized.get());
			oversized->show();
			settleViewportLayout(units->widget(0));
			require(vpvScroll->horizontalScrollBar()->maximum() > 0 &&
				vpvScroll->widget()->width() > vpvScroll->viewport()->width(),
				"CUI fit negative control failed: oversized child widget did not trigger horizontal overflow at 760x540");
			overviewLayout->removeWidget(oversized.get());
		}
		settleViewportLayout(units->widget(0));
		require(vpvScroll->horizontalScrollBar()->maximum() == 0,
			"CUI fit negative control cleanup: horizontal overflow remained after removing oversized probe");
		}
		require(!emptyBefore || QFontDatabase::families().isEmpty(),
			"ScopedVpvOffscreenFont must restore empty QFontDatabase for subsequent Pass-1 Bill tests");
	}

	// CUI-M2: named-profile overrides on AddNumberRow (appearance_strength, appearance_screen_white_nits) and
	// source_geometry_detect can be cleared back to inherited/default; Reset buttons stay disabled when no own
	// override exists (negative control), enable on own override, and remove the section key on click.
	void testNumberRowAndSourceGeometryOverrideReset()
	{
		Vpv::RegisterConfigProviders();
		auto findRowResetButton = [](QWidget* fieldWidget) -> QAbstractButton*
		{
			for (QWidget* container = fieldWidget ? fieldWidget->parentWidget() : nullptr;
				container; container = container->parentWidget())
			{
				if (qobject_cast<QFormLayout*>(container->layout()) != nullptr ||
					container->objectName().endsWith(QStringLiteral(".body")))
					break;
				for (QAbstractButton* btn : container->findChildren<QAbstractButton*>())
				{
					if (btn != fieldWidget && !fieldWidget->isAncestorOf(btn) && !btn->isAncestorOf(fieldWidget))
						return btn;
				}
			}
			return nullptr;
		};

		auto findInheritModeIndex = [](QComboBox* mode) -> int
		{
			for (int i = 0; i < mode->count(); ++i)
			{
				const QVariant d = mode->itemData(i);
				if (d.isValid() && (d.toString().isEmpty() ||
					d.toString().compare(QStringLiteral("inherit"), Qt::CaseInsensitive) == 0))
					return i;
			}
			return -1;
		};

		QTemporaryDir dir;
		const QString path = WriteFixture(dir,
			"[vprenderer]\n"
			"sdr_target_nits: 100\n"
			"appearance: on\n"
			"appearance_strength: 0.6\n"
			"appearance_screen_white_nits: 80\n"
			"source_geometry_detect: conventional\n"
			"[vprenderer.Cinema]\n"
			"quality: high\n");

		const QString vpv = VpvPath(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QCoreApplication::processEvents();

			auto* profile = control<QComboBox>(dlg, Vpv::ObjectName("profile"));
			const int cinemaIdx = profile->findData(QStringLiteral("vprenderer.Cinema"));
			require(cinemaIdx >= 0, "CUI-M2: Cinema profile missing from profile picker");
			profile->setCurrentIndex(cinemaIdx);
			QCoreApplication::processEvents();

			auto* strength = control<QDoubleSpinBox>(dlg, Vpv::ObjectName("colour.appearance_strength"));
			auto* whiteNits = control<QDoubleSpinBox>(dlg, Vpv::ObjectName("colour.appearance_screen_white_nits"));
			auto* sgdMode = control<QComboBox>(dlg, Vpv::ObjectName("scaling.source_geometry_detect.mode"));
			auto* sgdEdit = control<QLineEdit>(dlg, Vpv::ObjectName("scaling.source_geometry_detect"));

			QAbstractButton* strengthReset = findRowResetButton(strength);
			QAbstractButton* whiteReset = findRowResetButton(whiteNits);
			QAbstractButton* sgdReset = findRowResetButton(sgdMode);
			const int sgdInheritIdx = findInheritModeIndex(sgdMode);

			require(strengthReset != nullptr,
				"CUI-M2: appearance_strength AddNumberRow must provide a Reset override button");
			require(whiteReset != nullptr,
				"CUI-M2: appearance_screen_white_nits AddNumberRow must provide a Reset override button");
			require(sgdReset != nullptr || sgdInheritIdx >= 0,
				"CUI-M2: source_geometry_detect must provide a Reset button or Inherited/Default mode option");

			// Negative control: Cinema has NO own overrides yet -> values match inherited [vprenderer] and Reset buttons are disabled.
			require(std::abs(strength->value() - 0.6) < 1e-4 && std::abs(whiteNits->value() - 80.0) < 1e-4,
				"CUI-M2 negative control: Cinema must initially display inherited appearance_strength (0.6) and white_nits (80)");
			require(!strengthReset->isEnabled() && !whiteReset->isEnabled(),
				"CUI-M2 negative control: AddNumberRow Reset buttons must be disabled when named profile has no own override");
			require(sgdMode->currentData().toString() == QStringLiteral("conventional") && sgdEdit->isHidden(),
				"CUI-M2 negative control: Cinema must initially inherit source_geometry_detect=conventional");
			if (sgdReset != nullptr)
				require(!sgdReset->isEnabled(),
					"CUI-M2 negative control: source_geometry_detect Reset button must be disabled when Cinema has no own override");

			// 1. Set own overrides on appearance_strength and appearance_screen_white_nits -> Reset buttons enable -> click Reset -> revert to inherited.
			strength->setValue(0.35);
			QMetaObject::invokeMethod(strength, "editingFinished", Qt::DirectConnection);
			whiteNits->setValue(120.0);
			QMetaObject::invokeMethod(whiteNits, "editingFinished", Qt::DirectConnection);
			QCoreApplication::processEvents();
			require(strengthReset->isEnabled() && whiteReset->isEnabled(),
				"CUI-M2: AddNumberRow Reset buttons must enable once Cinema writes own overrides");

			strengthReset->click();
			whiteReset->click();
			QCoreApplication::processEvents();
			require(std::abs(strength->value() - 0.6) < 1e-4 && std::abs(whiteNits->value() - 80.0) < 1e-4,
				("CUI-M2: clicking Reset on Cinema must revert to inherited values (0.6, 80), got (" +
					std::to_string(strength->value()) + ", " + std::to_string(whiteNits->value()) + ")").c_str());
			require(!strengthReset->isEnabled() && !whiteReset->isEnabled(),
				"CUI-M2: AddNumberRow Reset buttons must disable again after clearing Cinema overrides");

			// 2. Set own override on source_geometry_detect ("all") -> clear back to inherited "conventional".
			const int allIdx = sgdMode->findData(QStringLiteral("all"));
			const int customIdx = sgdMode->findData(QStringLiteral("custom"));
			require(allIdx >= 0 && customIdx >= 0, "CUI-M2: source_geometry_detect.mode missing all/custom options");
			sgdMode->setCurrentIndex(allIdx);
			QCoreApplication::processEvents();
			require(sgdMode->currentData().toString() == QStringLiteral("all"),
				"CUI-M2: Cinema override to 'all' did not apply");
			if (sgdReset != nullptr)
			{
				require(sgdReset->isEnabled(),
					"CUI-M2: source_geometry_detect Reset button must enable when Cinema sets an explicit override");
				sgdReset->click();
			}
			else
			{
				sgdMode->setCurrentIndex(sgdInheritIdx);
			}
			QCoreApplication::processEvents();
			require(sgdMode->currentData().toString() == QStringLiteral("conventional") && sgdEdit->isHidden(),
				("CUI-M2: clearing Cinema source_geometry_detect 'all' override must revert to inherited 'conventional', got '" +
					S(sgdMode->currentData().toString()) + "'").c_str());
			if (sgdReset != nullptr)
				require(!sgdReset->isEnabled(),
					"CUI-M2: source_geometry_detect Reset button must disable again after clearing override");

			// 3. Also verify clearing a custom IDs override on source_geometry_detect reverts to inherited 'conventional' and hides custom edit.
			sgdMode->setCurrentIndex(customIdx);
			QCoreApplication::processEvents();
			sgdEdit->setText(QStringLiteral("hdv_1440x1080"));
			emit sgdEdit->editingFinished();
			QCoreApplication::processEvents();
			require(!sgdEdit->isHidden(), "CUI-M2: custom source_geometry_detect edit must be visible");
			if (sgdInheritIdx >= 0)
				sgdMode->setCurrentIndex(sgdInheritIdx);
			else
				sgdReset->click();
			QCoreApplication::processEvents();
			require(sgdMode->currentData().toString() == QStringLiteral("conventional") && sgdEdit->isHidden(),
				"CUI-M2: clearing Cinema custom source_geometry_detect override must revert to inherited 'conventional' and hide edit");

			saveVpv(dlg);
		}

		// Verify saved vpv.cfg removed all 3 own keys from [vprenderer.Cinema] while keeping [vprenderer] intact.
		ConfigFile reloaded;
		std::string v;
		require(reloaded.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "CUI-M2: reload saved vpv.cfg");
		require(!reloaded.TryGetString("vprenderer.cinema", "appearance_strength", v),
			("CUI-M2: Cinema appearance_strength override was not cleared, got '" + v + "'").c_str());
		require(!reloaded.TryGetString("vprenderer.cinema", "appearance_screen_white_nits", v),
			("CUI-M2: Cinema appearance_screen_white_nits override was not cleared, got '" + v + "'").c_str());
		require(!reloaded.TryGetString("vprenderer.cinema", "source_geometry_detect", v),
			("CUI-M2: Cinema source_geometry_detect override was not cleared, got '" + v + "'").c_str());
		const std::string baseProf = DefaultProfile(path);
		require(reloaded.TryGetString(baseProf, "appearance_strength", v) && Vpv::SameValue(v, "0.6") &&
			reloaded.TryGetString(baseProf, "appearance_screen_white_nits", v) && Vpv::SameValue(v, "80") &&
			reloaded.TryGetString(baseProf, "source_geometry_detect", v) && Vpv::SameValue(v, "conventional"),
			"CUI-M2: base [vprenderer] values must remain untouched when Cinema overrides are cleared");

		// 4. Verify Reset on the default profile itself clears its own key and reverts to built-in default (1.0).
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QCoreApplication::processEvents();
			auto* strength = control<QDoubleSpinBox>(dlg, Vpv::ObjectName("colour.appearance_strength"));
			QAbstractButton* strengthReset = findRowResetButton(strength);
			require(strengthReset != nullptr && strengthReset->isEnabled(),
				"CUI-M2: default profile with explicit appearance_strength=0.6 must have Reset enabled");
			strengthReset->click();
			QCoreApplication::processEvents();
			require(std::abs(strength->value() - 1.0) < 1e-4 && !strengthReset->isEnabled(),
				("CUI-M2: clicking Reset on default profile must revert appearance_strength to built-in 1.0 and disable Reset, got " +
					std::to_string(strength->value())).c_str());
			saveVpv(dlg);
		}
		ConfigFile afterDefaultReset;
		require(afterDefaultReset.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh) &&
			!afterDefaultReset.TryGetString(DefaultProfile(path), "appearance_strength", v),
			"CUI-M2: clicking Reset on default profile must remove appearance_strength from [vprenderer]");
	}

	// CUI-M3: @appearance_status must require
	// appearance == "on" && appearance_strength > 0.0 && !ContainsSlotToken(pipeline_slots_off, "colour.appearance").
	// CF-C AMBIENT re-alignment: the ReplacedBy lock on the ambient_adapt controls and vpv.colour.room.replaced_note were the
	// retired key's (their asserts and the fixtures' ambient_adapt line are removed); the status gating is unchanged.
	void testAppearanceReplacementGatedOnStrengthAndSlotOff()
	{
		Vpv::RegisterConfigProviders();
		auto requireReplacementState = [](QDialog& dlg, bool expectReplaced, const char* context)
		{
			auto* status = control<QLabel>(dlg, Vpv::ObjectName("colour.appearance.status"));
			const QString st = status->text();
			require(!st.trimmed().isEmpty(),
				(std::string("CUI-M3 (") + context + "): @appearance_status must never be blank").c_str());
			const bool hasReplaceClause =
				st.contains(QStringLiteral("replaces the gamma boost"), Qt::CaseInsensitive) ||
				st.contains(QStringLiteral("replaced by appearance"), Qt::CaseInsensitive);
			require(hasReplaceClause == expectReplaced,
				(std::string("CUI-M3 (") + context + "): @appearance_status replacement clause mismatch (expected=" +
					(expectReplaced ? "true" : "false") + "), got '" + S(st) + "'").c_str());
		};

		// 1. Negative control (replacement active): appearance=on, appearance_strength=1.0, slot NOT disabled -> locked/replaced.
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[vprenderer]\n"
				"sdr_target_nits: 100\n"
				"appearance: on\n"
				"appearance_strength: 1.0\n");
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QCoreApplication::processEvents();
			requireReplacementState(dlg, true, "negative control: appearance=on, strength=1.0, slot enabled");

			// Live toggle of appearance_strength -> 0.0 must immediately lift replacement; raising back to 0.25 re-engages it.
			auto* strength = control<QDoubleSpinBox>(dlg, Vpv::ObjectName("colour.appearance_strength"));
			strength->setValue(0.0);
			QMetaObject::invokeMethod(strength, "editingFinished", Qt::DirectConnection);
			QCoreApplication::processEvents();
			requireReplacementState(dlg, false, "live appearance_strength=0.0");

			strength->setValue(0.25);
			QMetaObject::invokeMethod(strength, "editingFinished", Qt::DirectConnection);
			QCoreApplication::processEvents();
			requireReplacementState(dlg, true, "live appearance_strength=0.25 re-engages replacement");
		}

		// 2. Fix proof (a) on cold load: appearance=on with appearance_strength=0 -> NOT locked/replaced.
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[vprenderer]\n"
				"sdr_target_nits: 100\n"
				"appearance: on\n"
				"appearance_strength: 0\n");
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QCoreApplication::processEvents();
			requireReplacementState(dlg, false, "cold load: appearance=on, strength=0");
		}

		// 3. Fix proof (b): appearance=on, strength=1.0, pipeline_slots_off=Colour.Appearance (case-insensitive exact token) -> NOT locked/replaced.
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[vpv]\n"
				"pipeline_slots_off: repair.texture_restore, Colour.Appearance\n"
				"[vprenderer]\n"
				"sdr_target_nits: 100\n"
				"appearance: on\n"
				"appearance_strength: 1.0\n");
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QCoreApplication::processEvents();
			requireReplacementState(dlg, false, "pipeline_slots_off contains Colour.Appearance");
		}

		// 4. Exact-token negative control for (b): non-matching prefix token "colour.appearance_extra" MUST NOT suppress replacement.
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[vpv]\n"
				"pipeline_slots_off: colour.appearance_extra\n"
				"[vprenderer]\n"
				"sdr_target_nits: 100\n"
				"appearance: on\n"
				"appearance_strength: 1.0\n");
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QCoreApplication::processEvents();
			requireReplacementState(dlg, true, "negative control: non-matching token colour.appearance_extra");
		}
	}

	// CUI-L1: PageOf must include all nested sub-tab levels (e.g. "VP-V > Developer > Proposed retirement > ...")
	// without dropping the outer tab or duplicating identical ancestor tab titles.
	void testPageOfNestedSubTabPath()
	{
		Vpv::RegisterConfigProviders();
		QTemporaryDir dir;
		const QString path = WriteFixture(dir, "[vprenderer]\nsdr_target_nits: 100\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		QCoreApplication::processEvents();

		const QString groupA = control<QLabel>(dlg, Vpv::ObjectName("retirement.group.A.list"))->text();
		const QString groupB = control<QLabel>(dlg, Vpv::ObjectName("retirement.group.B.list"))->text();
		const QString groupD = control<QLabel>(dlg, Vpv::ObjectName("retirement.group.D.list"))->text();

		require(groupA.contains(QStringLiteral("VP-V &gt; Developer &gt; Proposed retirement &gt; Proven fixes (all on by default)")),
			("CUI-L1: Group A retirement path must include nested 'VP-V > Developer > Proposed retirement > Proven fixes (all on by default)', got: " +
				S(groupA)).c_str());
		require(groupB.contains(QStringLiteral("VP-V &gt; Developer &gt; Proposed retirement &gt; Experiments that lost, and superseded switches")),
			("CUI-L1: Group B retirement path must include nested 'VP-V > Developer > Proposed retirement > Experiments that lost, and superseded switches', got: " +
				S(groupB)).c_str());
		// Negative control against pre-fix truncation: no entry may omit "Developer >" before "Proposed retirement".
		require(!groupA.contains(QStringLiteral("VP-V &gt; Proposed retirement")) &&
			!groupB.contains(QStringLiteral("VP-V &gt; Proposed retirement")),
			("CUI-L1 negative control: truncated 'VP-V > Proposed retirement' path (missing Developer) still present in A/B:\n" +
				S(groupA) + "\n" + S(groupB)).c_str());
		// Negative control against over-concatenation: non-nested System tab stays single-level, and Developer never duplicates itself.
		require(groupA.contains(QStringLiteral("VP-V &gt; System &gt; Capture &amp; Signal Bridges")) &&
			!groupA.contains(QStringLiteral("System &gt; System")),
			("CUI-L1 negative control: non-nested System path corrupted: " + S(groupA)).c_str());
		require(groupD.contains(QStringLiteral("VP-V &gt; Developer &gt;")) &&
			!groupD.contains(QStringLiteral("Developer &gt; Developer")),
			("CUI-L1 negative control: Developer sub-tab path duplicated 'Developer > Developer': " + S(groupD)).c_str());
	}

	// CUI-L2: syncAdaptiveMotion must update adaptive_motion.strength on profile switch even while the spinbox holds
	// keyboard focus (forceSpinSync=true), while preserving focused editing against non-refresh textChanged (forceSpinSync=false).
	void testAdaptiveMotionProfileSwitchUpdatesFocusedSpinbox()
	{
		Vpv::RegisterConfigProviders();
		QTemporaryDir dir;
		const QString path = WriteFixture(dir,
			"[vprenderer]\n"
			"sdr_target_nits: 100\n"
			"adaptive_motion: 0.25\n"
			"[vprenderer.Cinema]\n"
			"quality: high\n"
			"adaptive_motion: 0.85\n");

		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		struct WindowHideGuard { QWidget& w; ~WindowHideGuard() { w.hide(); } } hideGuard{ dlg };

		dlg.resize(1040, 700);
		dlg.show();
		dlg.activateWindow();

		// Navigate to VP-V > Scaling > Advanced so config.vprenderer.adaptive_motion.strength is visible and focusable.
		auto* pages = control<QStackedWidget>(dlg, QStringLiteral("vpv.settingsPages"));
		auto* section = control<QWidget>(dlg, Vpv::ObjectName("section"));
		for (int i = 0; i < pages->count(); ++i)
			if (pages->widget(i)->isAncestorOf(section)) pages->setCurrentIndex(i);
		auto* units = control<QTabWidget>(dlg, Vpv::ObjectName("units"));
		auto* scalingAdv = control<QWidget>(dlg, Vpv::ObjectName("scaling.advanced"));
		for (int u = 0; u < units->count(); ++u)
		{
			if (!units->widget(u)->isAncestorOf(scalingAdv)) continue;
			units->setCurrentIndex(u);
			if (auto* sub = units->widget(u)->findChild<QTabWidget*>())
			{
				const int advIdx = sub->indexOf(scalingAdv);
				if (advIdx >= 0) sub->setCurrentIndex(advIdx);
			}
			break;
		}
		for (int n = 0; n < 3; ++n) QCoreApplication::processEvents();

		auto* backing = control<QLineEdit>(dlg, QStringLiteral("config.vprenderer.adaptive_motion"));
		auto* strength = control<QDoubleSpinBox>(dlg, QStringLiteral("config.vprenderer.adaptive_motion.strength"));
		auto* profiles = control<QListWidget>(dlg, QStringLiteral("config.vprenderer.profiles"));
		require(profiles->count() >= 2, "CUI-L2: expected Default and Cinema rendering profiles");
		require(strength->isVisible() && std::abs(strength->value() - 0.25) < 1e-4,
			("CUI-L2 precondition: adaptive_motion.strength must be visible at 0.25, got " +
				std::to_string(strength->value())).c_str());

		// Focus the spinbox before switching profiles.
		strength->setFocus();
		QCoreApplication::processEvents();
		require(strength->hasFocus(),
			"CUI-L2 precondition: adaptive_motion.strength must hold keyboard focus before profile switch");

		// 1. Profile switch to Cinema (0.85) while spinbox has focus -> must force-sync to 0.85.
		profiles->setCurrentRow(1);
		QCoreApplication::processEvents();
		require(std::abs(strength->value() - 0.85) < 1e-4,
			("CUI-L2: switching to Cinema (adaptive_motion=0.85) while spinbox focused left stale value " +
				std::to_string(strength->value())).c_str());

		// 2. Profile switch back to Default (0.25) while spinbox has focus -> must force-sync back to 0.25.
		strength->setFocus();
		QCoreApplication::processEvents();
		require(strength->hasFocus(),
			"CUI-L2 precondition: adaptive_motion.strength must hold focus before switching back to Default");
		profiles->setCurrentRow(0);
		QCoreApplication::processEvents();
		require(std::abs(strength->value() - 0.25) < 1e-4,
			("CUI-L2: switching back to Default (adaptive_motion=0.25) while spinbox focused left stale value " +
				std::to_string(strength->value())).c_str());

		// 3. In-test negative control (forceSpinSync=false): non-refresh backing textChanged while spinbox has focus
		// must NOT clobber the focused spinbox value, whereas clearing focus allows textChanged to sync.
		strength->setFocus();
		QCoreApplication::processEvents();
		require(strength->hasFocus(),
			"CUI-L2 negative control precondition: adaptive_motion.strength must hold focus");
		backing->setText(QStringLiteral("0.60"));
		QCoreApplication::processEvents();
		require(std::abs(strength->value() - 0.25) < 1e-4,
			("CUI-L2 negative control: non-refresh textChanged clobbered focused spinbox from 0.25 to " +
				std::to_string(strength->value())).c_str());

		strength->clearFocus();
		QCoreApplication::processEvents();
		require(!strength->hasFocus(), "CUI-L2 negative control: clearFocus failed");
		backing->setText(QStringLiteral("0.65"));
		QCoreApplication::processEvents();
		require(std::abs(strength->value() - 0.65) < 1e-4,
			("CUI-L2 negative control: unfocused textChanged failed to sync spinbox to 0.65, got " +
				std::to_string(strength->value())).c_str());
	}

	// Q2-B3 (Migrations.cpp): end-to-end load-time migration of cnn_residual_stabilise -> sharp_residual_stabilise
	// through ConfigEditorWindow (Vpv::MigrateSharpResidualStabilise) on already-v1.4.02-migrated symmetric fixtures
	// (so QualityProfileMigration / renderingFreezePlan / createProfilePage are all strict no-ops, isolating
	// Vpv::MigrateSharpResidualStabilise exclusively):
	//   - Part 1: [vprenderer.Default] cnn_residual_stabilise: off -> sharp_residual_stabilise: off, [vprenderer.Cinema]
	//     explicit sharp_residual_stabilise: on wins over stale cnn_residual_stabilise: off, [general] and
	//     [vprenderer.scaling.Default] untouched, pending migration enabled, and backup created on save;
	//   - Part 2 (exact same-layout negative control): identical already-v1.4.02-migrated sections with no
	//     cnn_residual_stabilise -> zero pending migrations (Apply disabled) and zero migration backups;
	//   - Part 3: bare [vprenderer] section (normSection == "vprenderer" branch of Migrations.cpp) also migrates
	//     cnn_residual_stabilise: off -> sharp_residual_stabilise: off cleanly.
	void testSharpResidualStabiliseLoadMigration()
	{
		const char* const kScalingDefault =
			"[vprenderer.scaling.Default]\n"
			"upscaler: ewa_lanczossharp\n"
			"downscaler: hermite\n"
			"sigmoid: on\n"
			"deband_strength: default\n"
			"dithering: blue_noise\n"
			"display_bit_depth: output\n";
		const char* const kMigratedTone =
			"sdr_target_nits: 100\n"
			"sdr_black_nits: 0\n"
			"peak_detection: high_quality\n"
			"contrast_recovery: 0.3\n";

		// 1. Symmetric v1.4.02-migrated fixture with legacy cnn_residual_stabilise in both profiles.
		{
			QTemporaryDir dir;
			const std::string text = std::string(
				"[general]\nrenderer: VP Renderer\nfullscreen: false\n"
				"[vprenderer.Default]\n") + kMigratedTone +
				"cnn_residual_stabilise: off\n"
				"[vprenderer.Cinema]\n" + kMigratedTone +
				"sharp_residual_stabilise: on\n"
				"cnn_residual_stabilise: off\n" +
				kScalingDefault;
			const QString path = WriteFixture(dir, text.c_str());
			const QString vpv = VpvPath(path);
			{
				ConfigEditorWindow window(path, 0, true);
				QDialog& dlg = openVpv(window);
				QCoreApplication::processEvents();
				require(control<QPushButton>(dlg, QStringLiteral("vpv.applyConfiguration"))->isEnabled(),
					"Q2-B3 migration: legacy cnn_residual_stabilise must mark pending migration (enable Apply)");
				saveVpv(dlg);
			}
			const QStringList backups = QDir(dir.path()).entryList(
				{ QStringLiteral("vpv.cfg.before-config-migration.*.bak") }, QDir::Files);
			require(!backups.isEmpty(),
				"Q2-B3 migration: saving migrated cnn_residual_stabilise did not create a vpv.cfg migration .bak backup");
			{
				QFile backupFile(dir.filePath(backups.front()));
				require(backupFile.open(QIODevice::ReadOnly), "Q2-B3 migration: cannot read backup file");
				const QByteArray backupBytes = backupFile.readAll().replace("\r\n", "\n");
				require(backupBytes.contains("cnn_residual_stabilise: off"),
					"Q2-B3 migration: backup file did not preserve pre-migration cnn_residual_stabilise");
			}

			ConfigFile hostCfg;
			require(hostCfg.Load(path.toStdString(), ConfigFile::ReadPolicy::Fresh),
				"Q2-B3 migration: cannot reload host config");
			std::string val;
			require(hostCfg.TryGetString("general", "renderer", val) && val == "VP Renderer",
				("Q2-B3 migration: [general] renderer was altered\n" + FileText(path)).c_str());
			require(hostCfg.TryGetString("general", "fullscreen", val) && ConfigFile::NormalizeName(val) == "false",
				("Q2-B3 migration: [general] fullscreen was altered\n" + FileText(path)).c_str());
			require(!hostCfg.TryGetString("general", "sharp_residual_stabilise", val) &&
				!hostCfg.TryGetString("general", "cnn_residual_stabilise", val),
				("Q2-B3 migration: [general] must not receive residual_stabilise keys\n" + FileText(path)).c_str());
			require(hostCfg.TryGetString("vprenderer.scaling.Default", "upscaler", val) &&
				ConfigFile::NormalizeName(val) == "ewa_lanczossharp",
				("Q2-B3 migration: [vprenderer.scaling.Default] was altered\n" + FileText(path)).c_str());

			ConfigFile cfg;
			require(cfg.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh),
				"Q2-B3 migration: cannot reload saved vpv.cfg");
			for (const std::string& section : cfg.GetSectionNames())
			{
				std::string legacy;
				require(!cfg.TryGetString(section, "cnn_residual_stabilise", legacy),
					("Q2-B3 migration: legacy cnn_residual_stabilise remained in [" + section + "]\n" + FileText(vpv)).c_str());
			}
			std::string defSharp;
			require(cfg.TryGetString("vprenderer.Default", "sharp_residual_stabilise", defSharp) &&
				ConfigFile::NormalizeName(defSharp) == "off",
				("Q2-B3 migration: [vprenderer.Default] cnn_residual_stabilise: off did not migrate to sharp_residual_stabilise: off\n" +
					FileText(vpv)).c_str());
			std::string cinemaSharp;
			require(cfg.TryGetString("vprenderer.Cinema", "sharp_residual_stabilise", cinemaSharp) &&
				ConfigFile::NormalizeName(cinemaSharp) == "on",
				("Q2-B3 migration: [vprenderer.Cinema] explicit sharp_residual_stabilise: on was not preserved\n" +
					FileText(vpv)).c_str());
			requireVpReads(path);
		}

		// 2. Exact same-layout negative control: identical v1.4.02-migrated sections with NO cnn_residual_stabilise
		//    must trigger ZERO load migrations (Apply stays disabled) and create ZERO migration backups!
		{
			QTemporaryDir dir;
			const std::string cleanText = std::string(
				"[general]\nrenderer: VP Renderer\nfullscreen: false\n"
				"[vprenderer.Default]\n") + kMigratedTone +
				"sharp_residual_stabilise: off\n"
				"[vprenderer.Cinema]\n" + kMigratedTone +
				"sharp_residual_stabilise: on\n" +
				kScalingDefault;
			const QString path = WriteFixture(dir, cleanText.c_str());
			const QString vpv = VpvPath(path);
			{
				ConfigEditorWindow window(path, 0, true);
				QDialog& dlg = openVpv(window);
				QCoreApplication::processEvents();
				require(!control<QPushButton>(dlg, QStringLiteral("vpv.applyConfiguration"))->isEnabled(),
					"Q2-B3 migration negative control: already-migrated clean fixture must open with zero pending migrations");
				saveVpv(dlg);
			}
			const QStringList backups = QDir(dir.path()).entryList(
				{ QStringLiteral("vpv.cfg.before-config-migration.*.bak"),
				  QStringLiteral("VideoProcessor.cfg.before-config-migration.*.bak") }, QDir::Files);
			require(backups.isEmpty(),
				"Q2-B3 migration negative control: clean config without cnn_residual_stabilise must not trigger migration backup");
			ConfigFile cfg;
			require(cfg.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh),
				"Q2-B3 migration negative control: cannot reload clean vpv.cfg");
			std::string defSharp, cinemaSharp;
			require(cfg.TryGetString("vprenderer.Default", "sharp_residual_stabilise", defSharp) &&
				ConfigFile::NormalizeName(defSharp) == "off",
				"Q2-B3 migration negative control: clean [vprenderer.Default] sharp_residual_stabilise: off was altered");
			require(cfg.TryGetString("vprenderer.Cinema", "sharp_residual_stabilise", cinemaSharp) &&
				ConfigFile::NormalizeName(cinemaSharp) == "on",
				"Q2-B3 migration negative control: clean [vprenderer.Cinema] sharp_residual_stabilise: on was altered");
		}

		// 3. Bare [vprenderer] branch (Migrations.cpp normSection == "vprenderer"): migrates cnn_residual_stabilise -> sharp_residual_stabilise.
		{
			QTemporaryDir dir;
			const std::string bareText = std::string(
				"[general]\nrenderer: VP Renderer\nfullscreen: false\n"
				"[vprenderer]\n") + kMigratedTone +
				"cnn_residual_stabilise: off\n" +
				kScalingDefault;
			const QString path = WriteFixture(dir, bareText.c_str());
			const QString vpv = VpvPath(path);
			{
				ConfigEditorWindow window(path, 0, true);
				QDialog& dlg = openVpv(window);
				saveVpv(dlg);
			}
			ConfigFile cfg;
			require(cfg.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh),
				"Q2-B3 bare [vprenderer] migration: cannot reload saved vpv.cfg");
			bool migratedBase = false;
			for (const std::string& section : cfg.GetSectionNames())
			{
				std::string legacy;
				require(!cfg.TryGetString(section, "cnn_residual_stabilise", legacy),
					("Q2-B3 bare [vprenderer]: cnn_residual_stabilise remained in [" + section + "]\n" + FileText(vpv)).c_str());
				const std::string norm = ConfigFile::NormalizeName(section);
				if (norm == "vprenderer" || (norm.compare(0, 11, "vprenderer.") == 0 && norm != "vprenderer.scaling.default"))
				{
					std::string val;
					if (cfg.TryGetString(section, "sharp_residual_stabilise", val) && ConfigFile::NormalizeName(val) == "off")
						migratedBase = true;
				}
			}
			require(migratedBase,
				("Q2-B3 bare [vprenderer]: cnn_residual_stabilise: off did not migrate to sharp_residual_stabilise: off\n" +
					FileText(vpv)).c_str());
			requireVpReads(path);
		}
	}
	// S5-H2 (W23-CFG-H3, W23-CFG-L2, W23-CFG-M1): Developer controls expert.analysis_lane, expert.camera_link,
	// expert.camera_ahead_fit (default OFF, write nothing when untouched, round-trip save/reload), live
	// camera.camera_link_warning visibility rule, legacy [vprenderer] pipeline_original_pathway greying, and
	// inherited dejudder_warp greying on config.vprenderer.dejudder_occlusion_fill across named profiles.
	void testW23CfgDeveloperCameraSkeletonAndInheritedWarp()
	{
		Vpv::RegisterConfigProviders();

		// 1. Default ON for camera_model (owner 28 Dec 2026 camera spec s2/s9) + untouched save writes nothing +
		//    retired camera_link / camera_ahead_fit stay disabled "No longer used" + camera_link_warning stays hidden
		//    for valid camera_model (even when camera_link is off) and reveals for invalid/empty stored values.
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir, "[general]\nfullscreen: false\n[vprenderer]\nvector_demand: on\n");
			const QString vpv = VpvPath(path);
			{
				ConfigEditorWindow window(path, 0, true);
				QDialog& dlg = openVpv(window);
				QCoreApplication::processEvents();

				auto* analysisLane = control<QComboBox>(dlg, Vpv::ObjectName("expert.analysis_lane"));
				auto* cameraLink = control<QComboBox>(dlg, Vpv::ObjectName("expert.camera_link"));
				auto* cameraAheadFit = control<QCheckBox>(dlg, Vpv::ObjectName("expert.camera_ahead_fit"));
				auto* camModel = control<QCheckBox>(dlg, Vpv::ObjectName("camera.camera_model"));
				auto* linkWarn = control<QWidget>(dlg, Vpv::ObjectName("camera.camera_link_warning"));

				require(analysisLane->currentIndex() == 0 && analysisLane->currentData().toString().isEmpty(),
					"W23-CFG-H3: expert.analysis_lane must start at unset default index 0");
				require(camModel->isChecked() && camModel->isEnabled(),
					"W23-CFG-H3 (owner 28 Dec 2026): camera.camera_model defaults ON and enabled");
				require(cameraLink->currentIndex() == 0 && !cameraLink->isEnabled() &&
					cameraLink->toolTip().contains(QStringLiteral("No longer used"), Qt::CaseInsensitive),
					"W23-CFG-H3 (owner 28 Dec 2026): expert.camera_link is disabled as no longer used");
				require(!cameraAheadFit->isChecked() && !cameraAheadFit->isEnabled() &&
					cameraAheadFit->toolTip().contains(QStringLiteral("No longer used"), Qt::CaseInsensitive),
					"W23-CFG-H3 (owner 28 Dec 2026): expert.camera_ahead_fit is disabled as no longer used");
				require(linkWarn->isHidden(),
					"W23-CFG-H3 (owner 28 Dec 2026): camera_link_warning stays hidden when camera_model is valid even without camera_link");

				// Untouched save writes none of the four keys.
				saveVpv(dlg);
				if (QFile::exists(vpv))
				{
					ConfigFile untouched;
					std::string v;
					require(untouched.Load(vpv.toStdString()), "reload untouched vpv.cfg");
					require(!untouched.TryGetString("vpv.skeleton", "analysis_lane", v), "untouched analysis_lane writes nothing");
					require(!untouched.TryGetString("vpv.skeleton", "camera_link", v), "untouched camera_link writes nothing");
					require(!untouched.TryGetString("vpv.camera", "camera_ahead_fit", v), "untouched camera_ahead_fit writes nothing");
					require(!untouched.TryGetString("vpv.camera", "camera_model", v), "untouched camera_model writes nothing");
				}

				const int shadowIdx = analysisLane->findData(QStringLiteral("shadow"));
				require(shadowIdx > 0, "W23-CFG-H3: shadow choice must exist");
				analysisLane->setCurrentIndex(shadowIdx);
				camModel->setChecked(false);
				QCoreApplication::processEvents();
				require(linkWarn->isHidden(), "camera_link_warning stays hidden when camera_model is unticked");
				saveVpv(dlg);
			}

			ConfigFile saved;
			std::string v;
			require(saved.Load(vpv.toStdString()), "reload saved camera/skeleton vpv.cfg");
			require(saved.TryGetString("vpv.skeleton", "analysis_lane", v) && v == "shadow",
				"W23-CFG-H3: expert.analysis_lane saves to [vpv.skeleton] analysis_lane");
			require(saved.TryGetString("vpv.camera", "camera_model", v) && v == "off",
				"W23-CFG-H3 (owner 28 Dec 2026): unticked camera_model writes explicit 'off'");
			requireVpReads(path);

			ConfigEditorWindow reopened(path, 0, true);
			QDialog& reopenedDlg = openVpv(reopened);
			QCoreApplication::processEvents();
			require(control<QComboBox>(reopenedDlg, Vpv::ObjectName("expert.analysis_lane"))->currentData().toString() == QStringLiteral("shadow"),
				"W23-CFG-H3: expert.analysis_lane reads back on reopen");
			require(!control<QCheckBox>(reopenedDlg, Vpv::ObjectName("camera.camera_model"))->isChecked(),
				"W23-CFG-H3: camera_model=off reads back unchecked on reopen");
			require(control<QWidget>(reopenedDlg, Vpv::ObjectName("camera.camera_link_warning"))->isHidden(),
				"W23-CFG-H3: camera_link_warning stays hidden on reopen for valid camera_model=off");
		}

		// 2. W23-CFG-L2: legacy [vprenderer] pipeline_original_pathway: on greys expert & camera controls and suppresses warning.
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[general]\nfullscreen: false\n"
				"[vprenderer]\npipeline_original_pathway: on\nvector_demand: on\n"
				"[vpv.camera]\ncamera_model: maybe\n");
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QCoreApplication::processEvents();

			for (QWidget* w : {
				static_cast<QWidget*>(control<QComboBox>(dlg, Vpv::ObjectName("expert.analysis_lane"))),
				static_cast<QWidget*>(control<QCheckBox>(dlg, Vpv::ObjectName("camera.camera_model"))) })
			{
				require(!w->isEnabled() && w->toolTip().startsWith(QStringLiteral("Greyed: the Original pathway is on")),
					(std::string("W23-CFG-L2: legacy [vprenderer] pipeline_original_pathway=on must grey ") +
						w->objectName().toStdString()).c_str());
			}
			for (QWidget* w : {
				static_cast<QWidget*>(control<QComboBox>(dlg, Vpv::ObjectName("expert.camera_link"))),
				static_cast<QWidget*>(control<QCheckBox>(dlg, Vpv::ObjectName("expert.camera_ahead_fit"))) })
			{
				require(!w->isEnabled() && w->toolTip().contains(QStringLiteral("No longer used"), Qt::CaseInsensitive),
					(std::string("W23-CFG-L2 (owner 28 Dec 2026): retired control stays disabled as no longer used: ") +
						w->objectName().toStdString()).c_str());
			}
			require(!control<QCheckBox>(dlg, Vpv::ObjectName("camera.camera_model"))->isChecked(),
				"W23-CFG-L2: Original pathway forces camera_model unchecked even if stored invalid/on");
			require(control<QWidget>(dlg, Vpv::ObjectName("camera.camera_link_warning"))->isHidden(),
				"W23-CFG-L2: camera_link_warning must remain hidden on legacy Original pathway");
		}

		// 3. W23-CFG-M1: named profile [vprenderer.Cinema] honours inherited dejudder_warp_stage from base [vprenderer]
		//    when enabling/greying config.vprenderer.dejudder_occlusion_fill (source -> enabled; rendered -> greyed).
		{
			QTemporaryDir dirRendered;
			const QString pathRendered = WriteFixture(dirRendered,
				"[vprenderer]\ndejudder_strength: 0.5\ndejudder_warp_stage: rendered\n"
				"[vprenderer.Cinema]\nquality: high\n");
			ConfigEditorWindow winRendered(pathRendered, 0, true);
			QDialog& dlgRendered = openVpv(winRendered);
			QCoreApplication::processEvents();
			auto* profilesR = control<QListWidget>(dlgRendered, QStringLiteral("config.vprenderer.profiles"));
			require(profilesR->count() >= 2, "W23-CFG-M1: expected Cinema profile row");
			profilesR->setCurrentRow(1);
			QCoreApplication::processEvents();
			auto* occFillR = control<QWidget>(dlgRendered, QStringLiteral("config.vprenderer.dejudder_occlusion_fill"));
			require(!occFillR->isEnabled() && occFillR->property("greyedOff").toBool(),
				"W23-CFG-M1: Cinema inheriting dejudder_warp_stage=rendered must grey dejudder_occlusion_fill");

			// Opposing same-structure control: base [vprenderer] sets dejudder_warp_stage: source -> Cinema inherits source -> enabled!
			QTemporaryDir dirSource;
			const QString pathSource = WriteFixture(dirSource,
				"[vprenderer]\ndejudder_strength: 0.5\ndejudder_warp_stage: source\n"
				"[vprenderer.Cinema]\nquality: high\n");
			ConfigEditorWindow winSource(pathSource, 0, true);
			QDialog& dlgSource = openVpv(winSource);
			QCoreApplication::processEvents();
			auto* profilesS = control<QListWidget>(dlgSource, QStringLiteral("config.vprenderer.profiles"));
			profilesS->setCurrentRow(1);
			QCoreApplication::processEvents();
			auto* occFillS = control<QWidget>(dlgSource, QStringLiteral("config.vprenderer.dejudder_occlusion_fill"));
			require(occFillS->isEnabled() && !occFillS->property("greyedOff").toBool(),
				"W23-CFG-M1 control: Cinema inheriting dejudder_warp_stage=source must enable dejudder_occlusion_fill");
		}
	}

	void testW5Aa3ConfigFormApiDocumentNullBeforeLoadLiveAfterAndSafeOnClose()
	{
		// 1. Minimal ConfigFormApi fake without overriding document(): defaults to nullptr (mutable + const).
		struct MinimalFakeApi final : ConfigPageHost::ConfigFormApi
		{
			QString value(const QString&, const QString&) const override { return QString(); }
			void setValue(const QString&, const QString&, const QString&) override {}
			void markDirty() override {}
			QStringList profileSections(const QString&) const override { return {}; }
		} fakeApi;
		const ConfigPageHost::ConfigFormApi& constFakeApi = fakeApi;
		require(fakeApi.document() == nullptr && constFakeApi.document() == nullptr,
			"W5-1a AA#3: base ConfigFormApi::document() must default to nullptr on fakes");

		struct DocumentProbeProvider final : ConfigPageHost::IConfigPageProvider
		{
			ConfigPageHost::ConfigFormApi* appendApi = nullptr;
			ConfigEditorCore::ConfigDocument* appendDoc = nullptr;
			ConfigEditorCore::ConfigDocument* migrateDoc = nullptr;
			std::function<ConfigEditorCore::ConfigDocument*()> capturedDocFn;
			bool migrateCalled = false;
			bool closingCalled = false;

			void Reset()
			{
				appendApi = nullptr;
				appendDoc = nullptr;
				migrateDoc = nullptr;
				capturedDocFn = nullptr;
				migrateCalled = false;
				closingCalled = false;
			}
			void AppendPages(ConfigPageHost::ConfigFormApi& api, std::vector<ConfigPageHost::ConfigPage>&) override
			{
				appendApi = &api;
				appendDoc = api.document();
				if (auto* fnApi = dynamic_cast<Vpv::FunctionFormApi*>(&api))
					capturedDocFn = fnApi->documentFn;
			}
			bool MigrateOnLoad(ConfigPageHost::ConfigFormApi& api) override
			{
				migrateCalled = true;
				migrateDoc = api.document();
				return false;
			}
			void OnEditorClosing(ConfigPageHost::ConfigFormApi&) override
			{
				closingCalled = true;
			}
		} probe;

		struct ScopedProbeRegistration
		{
			ConfigPageHost::IConfigPageProvider* p;
			explicit ScopedProbeRegistration(ConfigPageHost::IConfigPageProvider* prov) : p(prov)
			{
				ConfigPageHost::Detail::Registry().push_back(p);
			}
			~ScopedProbeRegistration()
			{
				auto& reg = ConfigPageHost::Detail::Registry();
				reg.erase(std::remove(reg.begin(), reg.end(), p), reg.end());
			}
		} scopedReg(&probe);

		// 2. Negative control: unloaded ConfigEditorWindow (noTarget = true, configurationLoaded_ == false) -> document() is nullptr.
		probe.Reset();
		{
			ConfigEditorWindow unloaded(QString(), 0, true, {}, {}, {}, 41686, {}, true, false);
			(void)openVpv(unloaded);
			QCoreApplication::processEvents();
			require(unloaded.awaitingTarget(), "W5-1a AA#3: noTarget window must await target");
			require(probe.appendApi != nullptr, "W5-1a AA#3: AppendPages must still bind ConfigFormApi on noTarget shell");
			require(probe.migrateCalled && probe.migrateDoc == nullptr && probe.appendDoc == nullptr && probe.appendApi->document() == nullptr,
				"W5-1a AA#3 negative control: unloaded ConfigEditorWindow must return nullptr from document()");
		}
		require(probe.closingCalled, "W5-1a S-05: OnEditorClosing must run on unloaded VpvConfigDialog teardown");
		require(probe.capturedDocFn && probe.capturedDocFn() == nullptr,
			"W5-1a S-05: QPointer-guarded documentFn must return nullptr after unloaded window destruction");

		// 3. Loaded ConfigEditorWindow: document() returns live ConfigDocument* during MigrateOnLoad & shell,
		//    reflects live mutations in value(), and returns nullptr via QPointer after destruction.
		probe.Reset();
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[general]\nfullscreen: false\n"
				"[vpv]\nquality: high\n");
			ConfigEditorWindow loaded(path, 0, true);
			(void)openVpv(loaded);
			QCoreApplication::processEvents();

			require(probe.migrateCalled && probe.migrateDoc != nullptr,
				"W5-1a AA#3: MigrateOnLoad must receive non-null live ConfigDocument*");
			require(probe.appendApi != nullptr && probe.appendDoc == probe.migrateDoc,
				"W5-1a AA#3: AppendPages must see the same live ConfigDocument*");

			ConfigEditorCore::ConfigDocument* doc = probe.appendApi->document();
			const ConfigPageHost::ConfigFormApi* constApi = probe.appendApi;
			require(doc != nullptr && constApi->document() == doc,
				"W5-1a AA#3: mutable and const document() must return live ConfigDocument*");
			require(doc->Get("vpv", "quality") == "high" &&
				probe.appendApi->value(QStringLiteral("vpv"), QStringLiteral("quality")) == QStringLiteral("high"),
				"W5-1a AA#3: live ConfigDocument::Get must match ConfigFormApi::value");

			require(doc->SetKnown("vpv", "quality", "low"),
				"W5-1a AA#3: mutating live ConfigDocument via document()->SetKnown must succeed");
			require(probe.appendApi->value(QStringLiteral("vpv"), QStringLiteral("quality")) == QStringLiteral("low"),
				"W5-1a AA#3: ConfigFormApi::value must immediately observe live document() mutation");
		}
		require(probe.closingCalled, "W5-1a S-05: OnEditorClosing(formApi_) must run cleanly in ~VpvConfigDialog()");
		require(probe.capturedDocFn && probe.capturedDocFn() == nullptr,
			"W5-1a S-05: QPointer<VpvConfigDialog> must null documentFn() after ~ConfigEditorWindow() completes");
	}

	// W6-4a + TD v2 merge: Core Settings UI polish, accurate W4-6 defaults/statuses, and Rule Q-1
	// (zero dead unmerged TD or Source-ID S1-S5 controls exposed; the 18 merged TD v2 keys are
	// explicitly allow-listed and verified present while gemini/source-id remains unmerged).
	void testW64aCoreSettingsUiPolishAndRuleQ1ZeroDeadControls()
	{
		Vpv::RegisterConfigProviders();

		// 1. Rule Q-1 scanner + mandatory in-test negative control proving the scanner catches
		//    unmerged TD tokens and Source-ID S1-S5 keys while allowing the 18 merged TD v2 keys.
		static const QSet<QString> kMergedTdV2Tokens = {
			QStringLiteral("temporal_detail"),
			QStringLiteral("temporal_detail_tuning"),
			QStringLiteral("td_lookahead_frames"),
			QStringLiteral("td_games_mode"),
			QStringLiteral("td_limit_kappa"),
			QStringLiteral("td_mode"),
			QStringLiteral("td_overlay"),
			QStringLiteral("td_solver"),
			QStringLiteral("td_quality_signal"),
			QStringLiteral("td_stats_pooling"),
			QStringLiteral("td_anchored_carry"),
			QStringLiteral("td_smooth_warp"),
			QStringLiteral("td_hard_fb_gate"),
			QStringLiteral("td_chroma_weights"),
			QStringLiteral("td_smooth_grain_guard"),
			QStringLiteral("td_subpixel_debias"),
			QStringLiteral("td_edge_upsample"),
			QStringLiteral("td_neighborhood_clamp"),
			QStringLiteral("td_region_tailoring"),
			QStringLiteral("td_bokeh_match_delta"),
			QStringLiteral("td_region_deband"),
			QStringLiteral("td_h_band_top_sigma"),
		};
		auto isUnmergedTdOrSidKey = [](const QString& rawKey) -> bool
		{
			const QString k = rawKey.trimmed().toLower();
			// AUDIT-3-8-R3-B §3 granted: source_id_save_suspicious_clips is a live Developer key
			// with a player reader (EntrancePlanner.inl:115), not a dead/unmerged SID key.
			if (k == QStringLiteral("source_id_save_suspicious_clips"))
				return false;
			if (k.startsWith(QStringLiteral("sid_")) || k.startsWith(QStringLiteral("source_id")))
				return true;
			if (k.startsWith(QStringLiteral("td_")) || k.startsWith(QStringLiteral("temporal_detail")))
				return !kMergedTdV2Tokens.contains(k);
			return false;
		};
		require(isUnmergedTdOrSidKey(QStringLiteral("td_strength")) &&
			isUnmergedTdOrSidKey(QStringLiteral("temporal_detail_v2")) &&
			isUnmergedTdOrSidKey(QStringLiteral("sid_s1_mode")) &&
			isUnmergedTdOrSidKey(QStringLiteral("source_id_consensus")),
			"W6-4a Q-1 negative control: scanner must catch unmerged TD and Source-ID S1-S5 keys");
		require(!isUnmergedTdOrSidKey(QStringLiteral("source_geometry_detect")) &&
			!isUnmergedTdOrSidKey(QStringLiteral("texture_restore")) &&
			!isUnmergedTdOrSidKey(QStringLiteral("cut_soft_reset")) &&
			!isUnmergedTdOrSidKey(QStringLiteral("temporal_detail")) &&
			!isUnmergedTdOrSidKey(QStringLiteral("td_solver")),
			"W6-4a Q-1 negative control: scanner must allow core keys and merged TD v2 keys");

		const Vpv::Table& table = Vpv::TierTable();
		for (const Vpv::Unit& u : table.units)
		{
			for (const Vpv::Toggle& t : u.toggles)
				require(!isUnmergedTdOrSidKey(QString::fromLatin1(t.key)),
					(std::string("W6-4a Q-1: dead TD/SID toggle in TierTable: ") + t.key).c_str());
		}
		for (const Vpv::FeatureCost& fc : table.featureCosts)
			if (fc.key && *fc.key)
				require(!isUnmergedTdOrSidKey(QString::fromLatin1(fc.key)),
					(std::string("W6-4a Q-1: dead TD/SID featureCost key in TierTable: ") + fc.key).c_str());
		for (const Vpv::Card& card : Vpv::Organisation())
			for (const Vpv::CardItem& item : card.items)
				if (item.kind != Vpv::ItemKind::Note && item.id)
					require(!isUnmergedTdOrSidKey(QString::fromLatin1(item.id)),
						(std::string("W6-4a Q-1: dead TD/SID item in Organisation(): ") + item.id).c_str());

		require(Vpv::SameValue(table.Default("render_ahead"), "off") && Vpv::SameValue(table.Default("interpolation"), "off"),
			"W6-4a: render_ahead and interpolation must stay default off in TierTable");

		QTemporaryDir dir;
		const QString path = WriteFixture(dir, "[general]\nfullscreen: false\n[vprenderer]\nvector_demand: on\n");
		const QString vpv = VpvPath(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QCoreApplication::processEvents();

			// 2. Rule Q-1 live widget scan: zero TD v2 / Source-ID S1-S5 widgets (enabled or disabled) under vpv.section,
			//    checking every '.'-delimited segment of objectName().
			auto hasUnmergedTdOrSidSegment = [&](const QString& objName) -> bool
			{
				for (const QString& seg : objName.split(QLatin1Char('.'), Qt::SkipEmptyParts))
					if (isUnmergedTdOrSidKey(seg)) return true;
				return false;
			};
			require(hasUnmergedTdOrSidSegment(QStringLiteral("vpv.repair.card.td_v2.title")) &&
				hasUnmergedTdOrSidSegment(QStringLiteral("config.vprenderer.source_id_consensus.buttons")) &&
				!hasUnmergedTdOrSidSegment(QStringLiteral("vpv.repair.cut_soft_reset")),
				"W6-4a Q-1 negative control: multi-segment widget scanner must catch nested TD/SID tokens");
			auto* vpvRoot = control<QWidget>(dlg, Vpv::ObjectName("section"));
			(void)vpvRoot;
			for (QWidget* w : window.findChildren<QWidget*>())
			{
				const QString name = w->objectName();
				if (name.isEmpty()) continue;
				require(!hasUnmergedTdOrSidSegment(name),
					("W6-4a Q-1: dead TD/SID widget exposed in VP-V UI: " + S(name)).c_str());
			}
			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): all retired camera_use_* switches stay disabled
			// with "No longer used" tooltip even when camera_model is ON.
			{
				auto* camModel = control<QCheckBox>(dlg, Vpv::ObjectName("camera.camera_model"));
				require(camModel->isChecked(), "camera_model defaults ON (owner 28 Dec 2026)");
				for (const char* retiredKey : { "camera_use_grain", "camera_use_detail", "camera_use_dither",
					"camera_use_deband", "camera_use_filler", "camera_use_dejudder", "camera_use_drive" })
				{
					auto* cb = control<QCheckBox>(dlg, Vpv::ObjectName(QStringLiteral("camera.") + QString::fromLatin1(retiredKey)));
					require(!cb->isEnabled() && cb->toolTip().contains(QStringLiteral("No longer used"), Qt::CaseInsensitive),
						(std::string("owner 28 Dec 2026: retired camera_use_* must stay disabled as no longer used: ") + retiredKey).c_str());
				}
			}

			// 3. analysis_lane default OFF (OD 11-29 (1)) + explicit 'on' (unified OverloadArbiter) round-trip.
			auto* analysisLane = control<QComboBox>(dlg, Vpv::ObjectName("expert.analysis_lane"));
			require(analysisLane->currentIndex() == 0 && analysisLane->currentData().toString().isEmpty(),
				"W6-4a: expert.analysis_lane starts on default unset index 0");
			require(analysisLane->itemText(0).contains(QStringLiteral("Off (default"), Qt::CaseInsensitive),
				("OD 11-29 (1): expert.analysis_lane default item must read Off (default), got: " + S(analysisLane->itemText(0))).c_str());
			require(analysisLane->toolTip().contains(QStringLiteral("OverloadArbiter")) &&
				analysisLane->toolTip().contains(QStringLiteral("Original pathway")),
				"W6-4a: expert.analysis_lane tooltip must document OverloadArbiter and Original pathway");
			const int laneOnIdx = analysisLane->findData(QStringLiteral("on"));
			require(laneOnIdx > 0 && analysisLane->itemText(laneOnIdx).contains(QStringLiteral("OverloadArbiter")),
				"OD 11-29 (1): expert.analysis_lane must offer an explicit 'on' choice (OverloadArbiter)");

			// 4. Overview Live Pipeline Status reflects live analysis_lane (Off by default) & 12-bit scene detection.
			auto* pathwayStatus = control<QLabel>(dlg, Vpv::ObjectName("overview.status.pathway"));
			require(pathwayStatus->text().contains(QStringLiteral("Analysis lane <b>Off</b>")) &&
				!pathwayStatus->text().contains(QStringLiteral("OverloadArbiter")) &&
				pathwayStatus->text().contains(QStringLiteral("12-bit active")),
				("OD 11-29 (1): Overview status must show the lane Off by default and 12-bit scene detection on VP-V, got: " + S(pathwayStatus->text())).c_str());

			// Positive control: switching analysis_lane -> on updates Overview status to OverloadArbiter.
			analysisLane->setCurrentIndex(laneOnIdx);
			QCoreApplication::processEvents();
			require(pathwayStatus->text().contains(QStringLiteral("OverloadArbiter")),
				("W6-4a positive control: setting analysis_lane=on must reflect On (OverloadArbiter) on Overview status, got: " + S(pathwayStatus->text())).c_str());

			// Negative control: switching to Original pathway shows Off (Original pathway) for both.
			auto* pathway = control<QComboBox>(dlg, Vpv::ObjectName("pathway"));
			pathway->setCurrentIndex(1);   // Original
			QCoreApplication::processEvents();
			require(pathwayStatus->text().contains(QStringLiteral("Off (Original pathway)")) &&
				!pathwayStatus->text().contains(QStringLiteral("12-bit active")),
				("W6-4a negative control: Original pathway must show Off (Original pathway) on Overview status, got: " + S(pathwayStatus->text())).c_str());
			pathway->setCurrentIndex(0);   // back to VP-V
			QCoreApplication::processEvents();

			// 5. 12-bit scene detection (S3F-D1) active on VP-V (stale provisional D8 wording removed).
			auto* cutSoftReset = control<QComboBox>(dlg, Vpv::ObjectName("repair.cut_soft_reset"));
			require(cutSoftReset->toolTip().contains(QStringLiteral("12-bit scene detection")) &&
				!cutSoftReset->toolTip().contains(QStringLiteral("provisional until the D8 truth run")),
				("W6-4a: cut_soft_reset tooltip must reflect 12-bit scene detection, got: " + S(cutSoftReset->toolTip())).c_str());

			// 6. Scene Camera Model default ON (owner 28 Dec 2026 camera spec s2: no "Experimental — Default Off");
			//    retired legacy developer controls explicitly labelled "no longer used".
			auto* camTitle = control<QLabel>(dlg, Vpv::ObjectName("motion.card.camera.title"));
			auto* camModel = control<QCheckBox>(dlg, Vpv::ObjectName("camera.camera_model"));
			auto* camDebugToggle = control<QToolButton>(dlg, Vpv::ObjectName("developer.card.camera_debug.toggle"));
			auto* camLink = control<QComboBox>(dlg, Vpv::ObjectName("expert.camera_link"));
			auto* camAhead = control<QCheckBox>(dlg, Vpv::ObjectName("expert.camera_ahead_fit"));
			require(camTitle->text() == QStringLiteral("Scene Camera Model") &&
				!camTitle->text().contains(QStringLiteral("Experimental"), Qt::CaseInsensitive) &&
				!camTitle->text().contains(QStringLiteral("Default Off"), Qt::CaseInsensitive),
				("W6-4a (owner 28 Dec 2026): camera card title must be 'Scene Camera Model' without Experimental/Default Off, got: " + S(camTitle->text())).c_str());
			require(camModel->toolTip().contains(QStringLiteral("default on"), Qt::CaseInsensitive) &&
				!camModel->toolTip().contains(QStringLiteral("Experimental"), Qt::CaseInsensitive) &&
				!camModel->toolTip().contains(QStringLiteral("cfg only"), Qt::CaseInsensitive),
				("W6-4a (owner 28 Dec 2026): camera_model tooltip must state default on without Experimental/cfg-only, got: " + S(camModel->toolTip())).c_str());
			require(camDebugToggle->text().contains(QStringLiteral("no longer used"), Qt::CaseInsensitive),
				("W6-4a (owner 28 Dec 2026): camera debug card must label no longer used, got: " + S(camDebugToggle->text())).c_str());
			require(camLink->itemText(0).contains(QStringLiteral("no longer used"), Qt::CaseInsensitive) &&
				camLink->toolTip().contains(QStringLiteral("No longer used"), Qt::CaseInsensitive),
				"W6-4a (owner 28 Dec 2026): camera_link must label no longer used");
			require(camAhead->text().contains(QStringLiteral("no longer used"), Qt::CaseInsensitive) &&
				camAhead->toolTip().contains(QStringLiteral("No longer used"), Qt::CaseInsensitive),
				"W6-4a (owner 28 Dec 2026): camera_ahead_fit must label no longer used");

			// 7. render_ahead clearly labelled default OFF.
			auto* renderAhead = control<QComboBox>(dlg, Vpv::ObjectName("motion.render_ahead"));
			require(renderAhead->accessibleName().contains(QStringLiteral("default off"), Qt::CaseInsensitive) &&
				renderAhead->toolTip().contains(QStringLiteral("Default off"), Qt::CaseInsensitive),
				("W6-4a: render_ahead must clearly label default off, got: " + S(renderAhead->accessibleName())).c_str());

			// 8. Q-9 interpolation: always copy accurate for 24/25/29.97/30p -> 60/120 Hz (H3: single control vpv.motion.interpolation).
			auto* vpvInterp = control<QComboBox>(dlg, Vpv::ObjectName("motion.interpolation"));
			require(dlg.findChild<QComboBox*>(QStringLiteral("config.vprenderer.interpolation")) == nullptr,
				"H3: duplicate config.vprenderer.interpolation combo must be detached");
			require(vpvInterp->toolTip().contains(QStringLiteral("24/25/29.97/30p")), // GENERAL-REF: UI help/label string only (no hard-coded rate/size logic)
				("W6-4a: vpv.motion.interpolation tooltip must document Q-9 24/25/29.97/30p Always interpolation, got: " + S(vpvInterp->toolTip())).c_str());

			// Persist explicit analysis_lane = on and verify clean reload.
			saveVpv(dlg);
		}
		{
			ConfigFile saved;
			std::string v;
			require(saved.Load(vpv.toStdString()), "W6-4a: reload saved explicit analysis_lane=on from vpv.cfg");
			require(saved.TryGetString("vpv.skeleton", "analysis_lane", v) && v == "on",
				"W6-4a: explicit analysis_lane=on must save to [vpv.skeleton]");
			requireVpReads(path);

			ConfigEditorWindow reopened(path, 0, true);
			QDialog& reopenedDlg = openVpv(reopened);
			QCoreApplication::processEvents();
			auto* reopenedLane = control<QComboBox>(reopenedDlg, Vpv::ObjectName("expert.analysis_lane"));
			require(reopenedLane->currentData().toString() == QStringLiteral("on"),
				"W6-4a: explicit analysis_lane=on must reload cleanly into expert.analysis_lane");
		}
	}

	// C2 H-3 (HIGH-3): upscale_sharp, upscale_safe, and upscale_sharp_antiring on VP-V > Scaling > Advanced
	// are shared by scaling.output (adaptive_upscale) and scaling.route_4k (upscale_route), so the card uses
	// multi-master lock "adaptive_upscale|upscale_route": enabled when EITHER is on, disabled when BOTH are off.
	void testHybridUpscalerBranchControlsFollowAdaptiveUpscaleOrRoute()
	{
		QTemporaryDir dir;
		const QString path = WriteFixture(dir,
			"[vprenderer]\nadaptive_upscale: off\nupscale_route: off\n"
			"[queue]\ntarget_latency_ms: 250\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		QCoreApplication::processEvents();

		auto* adaptiveUpscale = control<QComboBox>(dlg, Vpv::ObjectName("scaling.adaptive_upscale"));
		auto* upscaleRoute = control<QComboBox>(dlg, Vpv::ObjectName("scaling.upscale_route"));
		auto* upscaleSharp = control<QComboBox>(dlg, Vpv::ObjectName("scaling.upscale_sharp"));
		auto* upscaleSafe = control<QComboBox>(dlg, Vpv::ObjectName("scaling.upscale_safe"));
		auto* upscaleSharpAr = control<QDoubleSpinBox>(dlg, Vpv::ObjectName("scaling.upscale_sharp_antiring"));

		// Verify stale 4K-route-only copy is gone from the antiring tooltip.
		require(!upscaleSharpAr->toolTip().contains(QStringLiteral("active when 4K route pre-render upscale is on")),
			"C2 H-3: upscale_sharp_antiring tooltip must no longer claim 4K-route-only activation");
		require(upscaleSharpAr->toolTip().contains(QStringLiteral("grain-aware upscale or 4K route pre-render upscale")),
			"C2 H-3: upscale_sharp_antiring tooltip must name both adaptive_upscale and upscale_route");

		// Negative control 1: both off -> all three branch controls disabled.
		require(!upscaleSharp->isEnabled() && !upscaleSafe->isEnabled() && !upscaleSharpAr->isEnabled(),
			"C2 H-3 negative control: all three branch controls must be disabled when both adaptive_upscale and upscale_route are off");

		// Positive control 1: adaptive_upscale = on, upscale_route = off -> all three branch controls enabled!
		adaptiveUpscale->setCurrentIndex(adaptiveUpscale->findData(QStringLiteral("on")));
		QCoreApplication::processEvents();
		require(upscaleSharp->isEnabled() && upscaleSafe->isEnabled() && upscaleSharpAr->isEnabled(),
			"C2 H-3: all three branch controls must be enabled when adaptive_upscale=on and upscale_route=off");

		// Negative control 2: turning adaptive_upscale back off re-disables all three controls.
		adaptiveUpscale->setCurrentIndex(adaptiveUpscale->findData(QStringLiteral("off")));
		QCoreApplication::processEvents();
		require(!upscaleSharp->isEnabled() && !upscaleSafe->isEnabled() && !upscaleSharpAr->isEnabled(),
			"C2 H-3: all three branch controls must re-disable when both adaptive_upscale and upscale_route return to off");

		// Positive control 2: upscale_route = rebased_only, adaptive_upscale = off -> all three branch controls enabled!
		upscaleRoute->setCurrentIndex(upscaleRoute->findData(QStringLiteral("rebased_only")));
		QCoreApplication::processEvents();
		require(upscaleSharp->isEnabled() && upscaleSafe->isEnabled() && upscaleSharpAr->isEnabled(),
			"C2 H-3: all three branch controls must be enabled when upscale_route=rebased_only and adaptive_upscale=off");

		// Turning upscale_route back off re-disables all three controls.
		upscaleRoute->setCurrentIndex(upscaleRoute->findData(QStringLiteral("off")));
		QCoreApplication::processEvents();
		require(!upscaleSharp->isEnabled() && !upscaleSafe->isEnabled() && !upscaleSharpAr->isEnabled(),
			"C2 H-3: all three branch controls must disable again when upscale_route returns to off");
	}

	// Stage C contract + negative control:
	// - Bill's ConfigEditorWindow keeps exact 23 pages and 11 nav=true buttons, adds only the config.openVpvSettings launcher;
	// - Opening VpvConfigDialog non-destructively migrates legacy VP-V keys from a raw single-file VideoProcessor.cfg,
	//   saves ONLY sibling vpv.cfg, and leaves VideoProcessor.cfg 100% byte-identical;
	// - Negative control: with no providers registered, Bill's ConfigEditorWindow mounts NO launcher and OpenVpvDialog returns nullptr.
	void testStageCDetachedDialogLeavesBillsWindowAndCfgUntouched()
	{
		Vpv::RegisterConfigProviders();
		QTemporaryDir dir;
		const QString path = WriteRawFixture(dir,
			"[general]\nrenderer: VP Renderer\nfullscreen: false\n"
			"[vprenderer.Default]\nsdr_target_nits: 100\ndeband_vp: on\n"
			"[queue]\ntarget_latency_ms: 250\n"
			"[vpv]\nhdr_inference: original\n");
		const QString vpv = VpvPath(path);
		require(!QFile::exists(vpv), "Stage C precondition: vpv.cfg does not exist before first dialog save");

		QByteArray hostBefore;
		{
			QFile f(path);
			require(f.open(QIODevice::ReadOnly), "Stage C: read initial VideoProcessor.cfg");
			hostBefore = f.readAll();
		}

		{
			ConfigEditorWindow window(path, 0, true);
			QCoreApplication::processEvents();

			auto* billPages = control<QStackedWidget>(window, QStringLiteral("settingsPages"));
			require(billPages->count() == 23,
				("Stage C: Bill's settingsPages must remain exact 23 pages, got " + std::to_string(billPages->count())).c_str());
			auto* sidebar = control<QWidget>(window, QStringLiteral("sidebar"));
			int billNavCount = 0;
			for (QPushButton* b : sidebar->findChildren<QPushButton*>())
				if (b->property("nav").toBool()) ++billNavCount;
			require(billNavCount == 11,
				("Stage C: Bill's sidebar must remain exact 11 nav=true buttons, got " + std::to_string(billNavCount)).c_str());

			auto* launcher = window.findChild<QPushButton*>(QStringLiteral("config.openVpvSettings"));
			require(launcher != nullptr && !launcher->property("nav").toBool(),
				"Stage C: config.openVpvSettings launcher must exist as a non-nav button on Bill's sidebar");

			QDialog& dlg = openVpv(window);
			QCoreApplication::processEvents();
			auto* vpvPages = control<QStackedWidget>(dlg, QStringLiteral("vpv.settingsPages"));
			require(vpvPages->count() == 3,
				("Stage C: VpvConfigDialog must host exact 3 VP-V pages (Dynamic Drive, Calibration, VP-V), got " +
					std::to_string(vpvPages->count())).c_str());
			require(control<QPushButton>(dlg, QStringLiteral("vpv.applyConfiguration"))->isEnabled(),
				"Stage C: non-destructive legacy migration into new vpv.cfg must enable Apply");
			saveVpv(dlg);
		}

		require(QFile::exists(vpv), "Stage C: saving VpvConfigDialog must create sibling vpv.cfg");
		{
			QFile f(path);
			require(f.open(QIODevice::ReadOnly), "Stage C: re-read VideoProcessor.cfg after vpv.cfg save");
			require(f.readAll() == hostBefore,
				"Stage C: saving VpvConfigDialog must leave VideoProcessor.cfg 100% byte-identical");
		}
		{
			ConfigFile savedVpv;
			require(savedVpv.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "Stage C: reload created vpv.cfg");
			std::string val;
			require(savedVpv.TryGetString("vprenderer.default", "deband_vp", val) && Vpv::SameValue(val, "on"),
				"Stage C: migrated deband_vp=on saved to vpv.cfg");
			require(savedVpv.TryGetString("queue", "target_latency_ms", val) && val == "250",
				"Stage C: migrated queue target_latency_ms=250 saved to vpv.cfg");
			require(savedVpv.TryGetString("vpv", "hdr_inference", val) && Vpv::SameValue(val, "original"),
				"Stage C: migrated [vpv] hdr_inference=original saved to vpv.cfg");
			require(!savedVpv.TryGetString("vprenderer.default", "sdr_target_nits", val) &&
				!savedVpv.TryGetString("general", "fullscreen", val),
				"Stage C: pure Bill keys must NOT leak into vpv.cfg");
			std::string sidecarErr;
			require(Vpv::SidecarConfig::ValidateVpvConfig(savedVpv, sidecarErr),
				("Stage C: migrated vpv.cfg failed ValidateVpvConfig: " + sidecarErr).c_str());
		}

		// Negative control: with no providers registered, Bill's window mounts NO launcher and OpenVpvDialog returns nullptr.
		struct ScopedClearProviders
		{
			std::vector<ConfigPageHost::IConfigPageProvider*> saved;
			ScopedClearProviders()
			{
				auto& reg = ConfigPageHost::Detail::Registry();
				saved = reg;
				reg.clear();
			}
			~ScopedClearProviders()
			{
				ConfigPageHost::Detail::Registry() = saved;
			}
		} clearProviders;

		ConfigEditorWindow bareWindow(path, 0, true);
		QCoreApplication::processEvents();
		require(bareWindow.findChild<QPushButton*>(QStringLiteral("config.openVpvSettings")) == nullptr,
			"Stage C negative control: Bill's window without providers must NOT mount config.openVpvSettings");
		require(VpvConfigEditorAccess::OpenVpvDialog(bareWindow) == nullptr,
			"Stage C negative control: OpenVpvDialog must return nullptr when no providers are registered");
		require(control<QStackedWidget>(bareWindow, QStringLiteral("settingsPages"))->count() == 23,
			"Stage C negative control: Bill's window without providers still has exact 23 pages");
	}

	// Carbon High #874 H3 regression + negative control:
	// Editing VP-V profile-use, scaling (chroma/dither), and queue controls inside detached VpvConfigDialog
	// — both Cancel (reject) and Apply (save) — MUST NEVER mutate hostWin's VideoProcessor.cfg on disk,
	// hostWin's applyButton (dirty state), Bill's live rule/useRule widgets, Bill's live lookahead spinbox,
	// or inject any kVpvAddedRole (Qt::UserRole + 41) items into Bill's live chroma_upscaler combo.
	void testStageCDetachedDialogNeverMutatesHostWindowOrBillDocument()
	{
		Vpv::RegisterConfigProviders();
		QTemporaryDir dir;
		// Seed pure Bill VideoProcessor.cfg through Bill's own one-time load-migration save first (handles any
		// machine-discovered defaults or rendering freeze keys) so hostWin is guaranteed to open clean with
		// applyConfiguration disabled before sibling vpv.cfg is created.
		const QString path = WriteRawFixture(dir,
			"[general]\nrenderer: VP Renderer\n"
			"[queue.Normal]\nqueue_size: 32\ntarget_frames: 4\nactive_picture_lookahead_frames: 4\n"
			"[queue.Game]\nqueue_size: 2\ntarget_frames: 1\n"
			"[vprenderer.Default]\npeak_detection: high_quality\ncontrast_recovery: 0.3\n"
			"[vprenderer.scaling.Default]\nupscaler: ewa_lanczossharp\ndownscaler: hermite\nsigmoid: on\n"
			"deband_strength: default\ndithering: white_noise\ndisplay_bit_depth: output\nchroma_upscaler: lanczos\n");
		{
			ConfigEditorWindow seedWin(path, 0, true);
			QCoreApplication::processEvents();
			saveBill(seedWin);
		}
		const QString vpvPath = VpvPath(path);
		{
			QFile vf(vpvPath);
			require(vf.open(QIODevice::WriteOnly | QIODevice::Truncate), "H3: write initial sibling vpv.cfg");
			vf.write(
				"[vpv]\npipeline_original_pathway: off\n"
				"[queue.Normal]\ntarget_latency_ms: 120\n"
				"[vprenderer.scaling.Default]\nchroma_upscaler: bicubic\n");
		}
		const std::string hostBefore = FileText(path);
		const std::string vpvBefore = FileText(vpvPath);

		ConfigEditorWindow hostWin(path, 0, true);
		QCoreApplication::processEvents();
		auto* hostApply = control<QPushButton>(hostWin, QStringLiteral("applyConfiguration"));
		require(!hostApply->isEnabled(),
			"H3 precondition: clean pure Bill v2.0.11 VideoProcessor.cfg must open hostWin with applyConfiguration disabled");

		VpvConfigEditorAccess::SelectPage(hostWin, QStringLiteral("Scaling"));
		QCoreApplication::processEvents();
		auto* billsChroma = control<QComboBox>(hostWin, QStringLiteral("config.vprenderer.scaling.chroma_upscaler"));
		auto* billsDither = control<QComboBox>(hostWin, QStringLiteral("config.vprenderer.scaling.dithering"));
		auto* billsLookahead = control<QSpinBox>(hostWin, QStringLiteral("config.queue.active_picture_lookahead_frames"));
		auto* billQueueList = control<QListWidget>(hostWin, QStringLiteral("config.queue.profiles"));
		auto* billQueueRule = control<QPlainTextEdit>(hostWin, QStringLiteral("config.queue.when"));
		auto* billQueueUseRule = control<QCheckBox>(hostWin, QStringLiteral("config.queue.use_rule"));
		const QString initialBillRuleText = billQueueRule->toPlainText();
		const bool initialBillUseRule = billQueueUseRule->isChecked();
		const int initialBillQueueRow = billQueueList->currentRow();

		auto assertHostCompletelyUntouched = [&](const char* stage)
		{
			const std::string prefix = std::string("H3 isolation (") + stage + "): ";
			require(FileText(path) == hostBefore, (prefix + "VideoProcessor.cfg on disk was mutated").c_str());
			require(!hostApply->isEnabled(), (prefix + "hostWin applyConfiguration became dirty").c_str());
			require(billsChroma->currentData().toString() == QStringLiteral("lanczos"),
				(prefix + "Bill's chroma_upscaler selection was mutated").c_str());
			QStringList billChromaItems;
			for (int i = 0; i < billsChroma->count(); ++i)
			{
				require(!billsChroma->itemData(i, Qt::UserRole + 41).toBool(),
					(prefix + "kVpvAddedRole item was injected into Bill's chroma_upscaler combo").c_str());
				if (!billsChroma->itemData(i).toString().isEmpty())
					billChromaItems << billsChroma->itemData(i).toString();
			}
			require(billChromaItems == QStringList({ "ewa_lanczossharp", "ewa_lanczos", "lanczos", "bicubic", "bilinear" }),
				(prefix + "Bill's chroma_upscaler item list was altered").c_str());
			require(billsDither->currentData().toString() == QStringLiteral("white_noise"),
				(prefix + "Bill's dithering combo was mutated").c_str());
			require(billsLookahead->value() == 4,
				(prefix + "Bill's lookahead spinbox was mutated").c_str());
			require(billQueueList->currentRow() == initialBillQueueRow,
				(prefix + "Bill's queue profile selection was mutated").c_str());
			require(billQueueRule->toPlainText() == initialBillRuleText &&
				billQueueUseRule->isChecked() == initialBillUseRule,
				(prefix + "Bill's queue rule/use_rule widgets were mutated").c_str());
		};

		// Phase 1: Open detached VpvConfigDialog, edit profile-use, scaling, and queue controls, then Cancel (reject).
		{
			QDialog& dlg = openVpv(hostWin);
			QCoreApplication::processEvents();
			assertHostCompletelyUntouched("after open");

			auto* queuePicker = control<QComboBox>(dlg, Vpv::ObjectName(QStringLiteral("both.queue.profile")));
			require(queuePicker->count() == 2, "H3: queue profile-use picker must list both profiles read-only");
			queuePicker->setCurrentIndex(1);
			emit queuePicker->activated(1);
			QCoreApplication::processEvents();
			control<QRadioButton>(dlg, QStringLiteral("config.queue.use_mode.rate5060"))->setChecked(true);

			auto* vpvChroma = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.scaling.chroma_upscaler.vpv"));
			const int catmullIdx = vpvChroma->findData(QStringLiteral("catmull_rom"));
			require(catmullIdx >= 0, "H3: VP-V chroma combo lacks catmull_rom");
			vpvChroma->setCurrentIndex(catmullIdx);
			emit vpvChroma->activated(catmullIdx);

			auto* vpvDither = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.scaling.dithering.vpv"));
			const int fsIdx = vpvDither->findData(QStringLiteral("error_diffusion_floyd_steinberg"));
			require(fsIdx >= 0, "H3: VP-V dithering combo lacks error_diffusion_floyd_steinberg");
			vpvDither->setCurrentIndex(fsIdx);
			emit vpvDither->activated(fsIdx);

			auto* vpvLookahead = control<QSpinBox>(dlg, QStringLiteral("config.queue.active_picture_lookahead_frames.vpv"));
			vpvLookahead->setValue(2);
			QCoreApplication::processEvents();

			require(control<QPushButton>(dlg, QStringLiteral("vpv.applyConfiguration"))->isEnabled(),
				"H3: editing VP-V controls must enable VpvConfigDialog's Apply button");
			assertHostCompletelyUntouched("during unsaved VP-V edits");

			dlg.reject();
			QCoreApplication::processEvents();
			require(FileText(vpvPath) == vpvBefore,
				"H3: Cancel/reject in VpvConfigDialog must roll back without modifying vpv.cfg on disk");
			assertHostCompletelyUntouched("after Cancel/reject");
		}

		// Phase 2: Re-open VpvConfigDialog (verify Cancel rolled back), apply new VP-V edits, click Apply.
		{
			QDialog& dlg = openVpv(hostWin);
			QCoreApplication::processEvents();
			auto* vpvChroma = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.scaling.chroma_upscaler.vpv"));
			require(vpvChroma->currentData().toString() == QStringLiteral("bicubic"),
				"H3: Cancel/reject must roll back in-memory VP-V chroma edit to saved bicubic");
			require(!control<QPushButton>(dlg, QStringLiteral("vpv.applyConfiguration"))->isEnabled(),
				"H3: reopened VpvConfigDialog after Cancel must start clean");

			auto* queuePicker = control<QComboBox>(dlg, Vpv::ObjectName(QStringLiteral("both.queue.profile")));
			queuePicker->setCurrentIndex(1);
			emit queuePicker->activated(1);
			QCoreApplication::processEvents();
			control<QRadioButton>(dlg, QStringLiteral("config.queue.use_mode.rate5060"))->setChecked(true);

			const int catmullIdx = vpvChroma->findData(QStringLiteral("catmull_rom"));
			vpvChroma->setCurrentIndex(catmullIdx);
			emit vpvChroma->activated(catmullIdx);

			auto* vpvDither = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.scaling.dithering.vpv"));
			const int fsIdx = vpvDither->findData(QStringLiteral("error_diffusion_floyd_steinberg"));
			vpvDither->setCurrentIndex(fsIdx);
			emit vpvDither->activated(fsIdx);

			auto* vpvLookahead = control<QSpinBox>(dlg, QStringLiteral("config.queue.active_picture_lookahead_frames.vpv"));
			vpvLookahead->setValue(3);
			QCoreApplication::processEvents();

			saveVpv(dlg);
			QCoreApplication::processEvents();
			const std::string savedVpv = FileText(vpvPath);
			require(savedVpv.find("chroma_upscaler: catmull_rom") != std::string::npos,
				"H3: Apply must save chroma_upscaler: catmull_rom into vpv.cfg");
			require(savedVpv.find("dithering: error_diffusion_floyd_steinberg") != std::string::npos,
				"H3: Apply must save dithering: error_diffusion_floyd_steinberg into vpv.cfg");
			require(savedVpv.find("active_picture_lookahead_frames: 3") != std::string::npos,
				"H3: Apply must save active_picture_lookahead_frames: 3 into vpv.cfg");
			require(savedVpv.find("${cadence} >= 49") != std::string::npos,
				"H3: Apply must save profile-use rule into vpv.cfg");
			assertHostCompletelyUntouched("after VP-V Apply");
		}

		// Non-vacuity negative control: directly editing a Bill control on hostWin MUST dirty hostApply,
		// proving our !hostApply->isEnabled() check genuinely detects host document mutation.
		VpvConfigEditorAccess::SelectPage(hostWin, QStringLiteral("Queue"));
		QCoreApplication::processEvents();
		auto* billQueueSize = control<QSpinBox>(hostWin, QStringLiteral("config.queue.queue_size"));
		billQueueSize->setValue(16);
		QCoreApplication::processEvents();
		require(hostApply->isEnabled(),
			"H3 negative control: editing Bill's own queue_size on hostWin must enable hostWin applyConfiguration");
	}

	// Carbon High #950 HIGH-1 + LOW-1 regression:
	// Bill's QualityProfileMigration::Apply mutates m_sections in place when [vprenderer] carries a valid
	// moved key (dithering, chroma_upscaler) alongside an invalid value in [vprenderer.scaling.Default].
	// ValidateVpvConfig and SaveDocument MUST validate raw on-disk (key, value) pairs unconditionally
	// (never skipping keys present in migrated *values), fail closed on ConfigFile parser warnings
	// (duplicate keys, malformed lines), and reject Bill-only legacy keys (quality, deband).
	void testCarbonHigh1QualityMigrationCannotMaskInvalidScalingKey()
	{
		auto checkRejected = [](const char* label, const char* content, const char* expectedNeedle,
			bool expectMigrationOverwrite, const char* migratedKey, const char* migratedVal)
		{
			QTemporaryDir dir;
			const QString rawPath = dir.filePath(QStringLiteral("raw-vpv.cfg"));
			{
				QFile f(rawPath);
				require(f.open(QIODevice::WriteOnly | QIODevice::Truncate), "Carbon HIGH-1: write raw test vpv.cfg");
				f.write(content);
			}
			ConfigFile cfg;
			require(cfg.Load(rawPath.toStdString(), ConfigFile::ReadPolicy::Fresh),
				(std::string("Carbon HIGH-1 (") + label + "): ConfigFile::Load must succeed on test fixture").c_str());
			if (expectMigrationOverwrite)
			{
				std::string actual;
				require(cfg.TryGetString("vprenderer.scaling.default", migratedKey, actual) && actual == migratedVal,
					(std::string("Carbon HIGH-1 (") + label + "): precondition failed - QualityProfileMigration did not overwrite [vprenderer.scaling.default]." + migratedKey + " with " + migratedVal).c_str());
			}
			std::string valErr;
			require(!Vpv::SidecarConfig::ValidateVpvConfig(cfg, valErr) && !valErr.empty(),
				(std::string("Carbon HIGH-1 (") + label + "): ValidateVpvConfig must reject invalid vpv.cfg").c_str());
			if (expectedNeedle && expectedNeedle[0])
			{
				require(valErr.find(expectedNeedle) != std::string::npos,
					(std::string("Carbon HIGH-1 (") + label + "): expected '" + expectedNeedle + "' in error, got '" + valErr + "'").c_str());
			}

			const QString saveDest = dir.filePath(QStringLiteral("saved-vpv.cfg"));
			ConfigEditorCore::ConfigDocument doc;
			doc.path = saveDest.toStdWString();
			doc.ReplaceContents(content);
			std::string saveErr;
			require(!Vpv::SidecarConfig::SaveDocument(doc, saveErr) && !saveErr.empty(),
				(std::string("Carbon HIGH-1 (") + label + "): SaveDocument must reject invalid vpv.cfg").c_str());
			require(!QFile::exists(saveDest),
				(std::string("Carbon HIGH-1 (") + label + "): rejected SaveDocument must not create destination vpv.cfg").c_str());
		};

		// (a) Invalid [vprenderer.scaling.Default] values masked by QualityProfileMigration overwrite from [vprenderer].
		checkRejected("dithering overwrite",
			"[vprenderer]\ndithering: blue_noise\n[vprenderer.scaling.Default]\ndithering: INVALID_GARBAGE\n",
			"dithering", true, "dithering", "blue_noise");
		checkRejected("chroma_upscaler overwrite",
			"[vprenderer]\nchroma_upscaler: catmull_rom\n[vprenderer.scaling.Default]\nchroma_upscaler: INVALID_GARBAGE\n",
			"chroma_upscaler", true, "chroma_upscaler", "catmull_rom");
		checkRejected("invalid when on scaling",
			"[vprenderer]\ndithering: blue_noise\nwhen: $hdr_inferred == true\n[vprenderer.scaling.Default]\nwhen: $bad_expr(\n",
			"when", false, nullptr, nullptr);
		// Carbon LOW-1: legacy Bill-only keys quality & deband must be rejected before serialization too.
		checkRejected("bill-only legacy quality",
			"[vprenderer]\nquality: high\n",
			"quality", false, nullptr, nullptr);
		checkRejected("bill-only legacy deband",
			"[vprenderer]\ndeband: on\n",
			"deband", false, nullptr, nullptr);

		// (b) Duplicate key & parser-warning rejection on direct ValidateVpvConfig.
		checkRejected("duplicate key with invalid first value",
			"[vprenderer.scaling.Default]\ndithering: INVALID_GARBAGE\ndithering: ordered_lut\n",
			"duplicate", false, nullptr, nullptr);
		checkRejected("malformed keyless line warning",
			"[vpv]\npipeline_original_pathway: off\nstray_broken_line_without_separator\n",
			"expected key: value", false, nullptr, nullptr);

		// (c) Positive control: valid [vprenderer] + valid [vprenderer.scaling.Default] passes both ValidateVpvConfig and SaveDocument.
		{
			QTemporaryDir dir;
			const char* validContent =
				"[vprenderer]\ndithering: blue_noise\n[vprenderer.scaling.Default]\ndithering: ordered_lut\n";
			const QString rawPath = dir.filePath(QStringLiteral("valid-vpv.cfg"));
			{
				QFile f(rawPath);
				require(f.open(QIODevice::WriteOnly | QIODevice::Truncate), "Carbon HIGH-1 positive: write valid vpv.cfg");
				f.write(validContent);
			}
			ConfigFile cfg;
			require(cfg.Load(rawPath.toStdString(), ConfigFile::ReadPolicy::Fresh) && cfg.GetWarnings().empty(),
				"Carbon HIGH-1 positive: valid vpv.cfg must load without warnings");
			std::string valErr;
			require(Vpv::SidecarConfig::ValidateVpvConfig(cfg, valErr),
				("Carbon HIGH-1 positive: ValidateVpvConfig rejected valid vpv.cfg: " + valErr).c_str());

			const QString saveDest = dir.filePath(QStringLiteral("valid-saved-vpv.cfg"));
			ConfigEditorCore::ConfigDocument doc;
			doc.path = saveDest.toStdWString();
			doc.ReplaceContents(validContent);
			std::string saveErr;
			require(Vpv::SidecarConfig::SaveDocument(doc, saveErr),
				("Carbon HIGH-1 positive: SaveDocument rejected valid vpv.cfg: " + saveErr).c_str());
			require(QFile::exists(saveDest),
				"Carbon HIGH-1 positive: SaveDocument did not write valid destination vpv.cfg");
		}
	}

	void testFaceDetectDeveloperControl()
	{
		Vpv::RegisterConfigProviders();

		// 1. Default OFF, untouched save writes nothing, checked writes [vpv.skeleton] face_detect: on, unchecked removes key.
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir, "[general]\nfullscreen: false\n[vprenderer]\nvector_demand: on\n");
			const QString vpv = VpvPath(path);
			{
				ConfigEditorWindow window(path, 0, true);
				QDialog& dlg = openVpv(window);
				QCoreApplication::processEvents();

				auto* faceDetect = control<QCheckBox>(dlg, Vpv::ObjectName("expert.face_detect"));
				require(!faceDetect->isChecked() && faceDetect->isEnabled(),
					"FACE-C: expert.face_detect must default to unchecked and enabled on VP-V pathway");

				saveVpv(dlg);
				if (QFile::exists(vpv))
				{
					ConfigFile untouched;
					std::string v;
					require(untouched.Load(vpv.toStdString()), "FACE-C: reload untouched vpv.cfg");
					require(!untouched.TryGetString("vpv.skeleton", "face_detect", v),
						"FACE-C: untouched expert.face_detect writes nothing");
				}

				faceDetect->setChecked(true);
				QCoreApplication::processEvents();
				saveVpv(dlg);
			}

			ConfigFile saved;
			std::string v;
			require(saved.Load(vpv.toStdString()), "FACE-C: reload saved vpv.cfg");
			require(saved.TryGetString("vpv.skeleton", "face_detect", v) && v == "on",
				"FACE-C: expert.face_detect saves [vpv.skeleton] face_detect = on");
			requireVpReads(path);

			{
				ConfigEditorWindow reopened(path, 0, true);
				QDialog& reopenedDlg = openVpv(reopened);
				QCoreApplication::processEvents();
				auto* faceDetect = control<QCheckBox>(reopenedDlg, Vpv::ObjectName("expert.face_detect"));
				require(faceDetect->isChecked(), "FACE-C: expert.face_detect reads back on reopen");

				faceDetect->setChecked(false);
				QCoreApplication::processEvents();
				saveVpv(reopenedDlg);
			}

			ConfigFile cleared;
			require(cleared.Load(vpv.toStdString()), "FACE-C: reload cleared vpv.cfg");
			require(!cleared.TryGetString("vpv.skeleton", "face_detect", v),
				"FACE-C: unchecking expert.face_detect removes [vpv.skeleton] face_detect");
		}

		// 2. Original pathway greys expert.face_detect with explicit grey reason.
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[general]\nfullscreen: false\n"
				"[vprenderer]\npipeline_original_pathway: on\nvector_demand: on\n");
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QCoreApplication::processEvents();

			auto* faceDetect = control<QCheckBox>(dlg, Vpv::ObjectName("expert.face_detect"));
			require(!faceDetect->isEnabled() && faceDetect->toolTip().startsWith(QStringLiteral("Greyed: the Original pathway is on")),
				"FACE-C: Original pathway must grey expert.face_detect");
		}
	}
}

// A2 (owner 11-29 ~11:00): testDejudderBoxPresetsAndMask moved here from Bill's ConfigEditorWindowTests.cpp; the three
// suite helpers it uses, copied verbatim from that file (which keeps its own for its other tests).
#include <QAction>
namespace
{
QByteArray readBytes(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        throw std::runtime_error("Cannot read test file");
    return file.readAll();
}

template <typename T>
T* requireControl(QObject& root, const QString& name)
{
    T* control = root.findChild<T*>(name);
    if (!control)
        throw std::runtime_error(QStringLiteral("Missing control: %1").arg(name).toStdString());
    return control;
}

void selectData(QComboBox* combo, const QString& value)
{
    int index = combo->findData(value, Qt::UserRole, Qt::MatchFixedString);
    if (index < 0)
    {
        combo->addItem(value, value);
        index = combo->count() - 1;
    }
    combo->setCurrentIndex(index);
    if (combo->isEditable()) combo->setEditText(value);
    QMetaObject::invokeMethod(combo, "activated", Qt::DirectConnection,
        Q_ARG(int, index));
    QCoreApplication::processEvents();
}
}

void testDejudderBoxPresetsAndMask()
{
    // Owner 2026-10-16 (docs/VP-motion-slider.md): the Motion slider. Each position writes exactly the
    // table's values; an edit shows Custom; Reset to preset restores; unset = Not set; a saved value
    // that is no position = Custom.
    QTemporaryDir dir;
    const QString path = WriteFixture(dir, "[vprenderer.Cinema]\nquality: high\n[vprenderer.Other]\ndejudder_strength: 0.3\n");
    const QString vpv = VpvPath(path);
    const QByteArray hostBefore = readBytes(path);
    ConfigEditorWindow window(path, 0, true);
    QDialog& dlg = openVpv(window);
    auto* profiles = requireControl<QListWidget>(dlg, "config.vprenderer.profiles");
    auto* slider = requireControl<QSlider>(dlg, "config.vprenderer.motion_preset");
    auto* name = requireControl<QLabel>(dlg, "config.vprenderer.motion_preset_name");
    auto* reset = requireControl<QPushButton>(dlg, "config.vprenderer.motion_preset_reset");
    auto* strength = requireControl<QLineEdit>(dlg, "config.vprenderer.dejudder_strength");
    auto* even = requireControl<QLineEdit>(dlg, "config.vprenderer.dejudder_strength_even");
    auto* object = requireControl<QLineEdit>(dlg, "config.vprenderer.dejudder_object_strength");
    auto* floor = requireControl<QLineEdit>(dlg, "config.vprenderer.dejudder_roll_floor");
    auto* rollLo = requireControl<QLineEdit>(dlg, "config.vprenderer.dejudder_roll_lo");
    auto* rollHi = requireControl<QLineEdit>(dlg, "config.vprenderer.dejudder_roll_hi");
    auto* evenRates = requireControl<QComboBox>(dlg, "config.vprenderer.dejudder_even_rates");
    auto* rolloff = requireControl<QComboBox>(dlg, "config.vprenderer.dejudder_motion_rolloff");
    profiles->setCurrentRow(1);
    QCoreApplication::processEvents();
    require(name->text() == "Custom", (QByteArray("A saved 0.3 is not shown as Custom: ") + name->text().toUtf8()).constData());
    profiles->setCurrentRow(0);
    QCoreApplication::processEvents();
    require(name->text().startsWith("Not set"), (QByteArray("No motion keys is not shown as Not set: ") + name->text().toUtf8()).constData());
    struct Row { int position; const char* strength; const char* even; const char* rates; const char* object; const char* rolloff;
        const char* floor; const char* lo; const char* hi; const char* label; };
    const Row rows[] = {
        { 1, "0.15", "0", "whole", "0.4", "on", "0.15", "6", "18", "Film" },
        { 2, "0.25", "0", "whole", "0.5", "on", "0.25", "8", "24", "Cinema" },
        { 3, "0.4", "0.5", "whole_and_1001", "0.7", "on", "0.5", "12", "36", "Natural" },
        { 4, "0.65", "0.8", "whole_and_1001", "0.85", "on", "0.75", "16", "48", "Smooth" },
        { 5, "1", "1", "whole_and_1001", "1", "off", "1", "16", "48", "Max" },
        { 0, "0", "0", "whole", "1", "off", "0.25", "8", "24", "As shot" } };
    for (const Row& r : rows)
    {
        slider->setValue(r.position);
        QCoreApplication::processEvents();
        const QByteArray at = QByteArray("position ") + r.label + ": ";
        require(strength->text() == r.strength, (at + "strength " + strength->text().toUtf8()).constData());
        require(even->text() == r.even, (at + "even strength " + even->text().toUtf8()).constData());
        require(evenRates->currentData().toString() == r.rates, (at + "even rates").constData());
        require(object->text() == r.object, (at + "object strength " + object->text().toUtf8()).constData());
        require(rolloff->currentData().toString() == r.rolloff, (at + "roll-off").constData());
        require(floor->text() == r.floor && rollLo->text() == r.lo && rollHi->text() == r.hi, (at + "roll-off band").constData());
        require(name->text().startsWith(r.label), (at + "label " + name->text().toUtf8()).constData());
    }
    // Max, then an edit: Custom without moving the slider; F111 Reset clears all 8 fields to show inherited level.
    slider->setValue(5);
    strength->setText("0.9");
    QCoreApplication::processEvents();
    require(name->text() == "Custom" && slider->value() == 5, "Editing a moved key did not show Custom (slider kept)");
    reset->click();
    QCoreApplication::processEvents();
    require(strength->text().isEmpty() && even->text().isEmpty() && object->text().isEmpty() &&
        floor->text().isEmpty() && rollLo->text().isEmpty() && rollHi->text().isEmpty() &&
        evenRates->currentData().toString().isEmpty() && rolloff->currentData().toString().isEmpty() &&
        name->text().startsWith("Not set"),
        "F111: Reset did not clear all 8 motion fields and show the inherited level");
    // Freehand boxes: out-of-range or over-precise values are clamped and rounded when the field is left;
    // each field's own reset puts it back to the slider position's value.
    slider->setValue(5);
    object->setText("0.777");
    QMetaObject::invokeMethod(object, "editingFinished");
    QCoreApplication::processEvents();
    require(object->text() == "0.78", (QByteArray("0.777 was not rounded to the field's 2 decimals: ") + object->text().toUtf8()).constData());
    rollHi->setText("999");
    QMetaObject::invokeMethod(rollHi, "editingFinished");
    QCoreApplication::processEvents();
    require(rollHi->text() == "400", (QByteArray("999 px was not clamped to 400: ") + rollHi->text().toUtf8()).constData());
    QAction* objectReset = nullptr;
    for (QAction* action : object->actions())
        if (action->objectName().endsWith(".reset")) objectReset = action;
    require(objectReset != nullptr, "The field has no reset");
    objectReset->trigger();
    QCoreApplication::processEvents();
    require(object->text() == "1", (QByteArray("The field reset did not restore Max's 1: ") + object->text().toUtf8()).constData());
    reset->click();
    QCoreApplication::processEvents();
    require(strength->text().isEmpty() && even->text().isEmpty() && object->text().isEmpty() &&
        floor->text().isEmpty() && rollLo->text().isEmpty() && rollHi->text().isEmpty() &&
        evenRates->currentData().toString().isEmpty() && rolloff->currentData().toString().isEmpty() &&
        name->text().startsWith("Not set"),
        "F111: Reset after edits did not clear all 8 motion fields and show the inherited level");
    require(object->accessibleDescription().contains("0-1"), "No allowed range noted for the field");
    // Default: one click back to Cinema and its values, from anywhere (here an edited Max).
    strength->setText("0.9");
    requireControl<QPushButton>(dlg, "config.vprenderer.motion_preset_default")->click();
    QCoreApplication::processEvents();
    require(slider->value() == 2 && strength->text() == "0.25" && object->text() == "0.5" && name->text().startsWith("Cinema"),
        "Default did not restore Cinema");
    // Natural saved, with the mask. A2 (OD 11-15 12:20): the BTB/WTW switch is retired - no control, so nothing saves it.
    slider->setValue(3);
    selectData(requireControl<QComboBox>(dlg, Vpv::ObjectName("output.occlusion_mask")), "on");
    require(dlg.findChild<QComboBox*>("config.vprenderer.preserve_extended_range") == nullptr &&
        window.findChild<QComboBox*>("config.vprenderer.preserve_extended_range") == nullptr,
        "The retired BTB/WTW switch still has a control");
    QCoreApplication::processEvents();
    auto* apply = requireControl<QPushButton>(dlg, "vpv.applyConfiguration");
    require(apply->isEnabled(), "Motion edits did not enable Apply");
    apply->click();
    QCoreApplication::processEvents();
    require(readBytes(path) == hostBefore, "Saving motion presets in VpvConfigDialog must not alter VideoProcessor.cfg");
    const QByteArray saved = readBytes(vpv);
    for (const char* expected : { "dejudder_strength: 0.4", "dejudder_strength_even: 0.5", "dejudder_even_rates: whole_and_1001",
        "dejudder_object_strength: 0.7", "dejudder_motion_rolloff: on", "dejudder_roll_floor: 0.5", "occlusion_mask: on",
        "dejudder_strength: 0.3" })
        require(saved.contains(expected), (QByteArray("Motion setting not saved to vpv.cfg: ") + expected).constData());
    require(!saved.contains("preserve_extended_range"), "The retired preserve_extended_range key was written");
    // Reopened: the slider reads the saved fields back as Natural.
    ConfigEditorWindow reopened(path, 0, true);
    QDialog& reopenedDlg = openVpv(reopened);
    auto* profiles2 = requireControl<QListWidget>(reopenedDlg, "config.vprenderer.profiles");
    profiles2->setCurrentRow(0);
    QCoreApplication::processEvents();
    require(requireControl<QSlider>(reopenedDlg, "config.vprenderer.motion_preset")->value() == 3 &&
        requireControl<QLabel>(reopenedDlg, "config.vprenderer.motion_preset_name")->text().startsWith("Natural"),
        "A reopened Config does not show the saved Natural");
}

// F53, F67, F34 (incl. saved "8+4" compatibility per Claude Q6), F171 retired key & F108 reload safety, F4 SHM mirror.
void testP1VisibilityTextsRetiredKeyAndSaved8Plus4()
{
	const auto& cards = Vpv::Organisation();
	auto findCard = [&](const char* unit, const char* id) -> const Vpv::Card*
	{
		for (const auto& c : cards)
			if (std::string(c.unit) == unit && std::string(c.id) == id)
				return &c;
		return nullptr;
	};

	// F53: colour.range note must NOT claim HDR/DV BTB/WTW is "always kept".
	const auto* rangeCard = findCard("colour", "range");
	require(rangeCard != nullptr, "F53: colour.range card must exist");
	std::string rangeNotes;
	for (const auto& item : rangeCard->items)
		if (item.kind == Vpv::ItemKind::Note && item.id)
			rangeNotes += item.id;
	require(rangeNotes.find("always kept") == std::string::npos,
		"F53: colour.range note must not claim BTB/WTW is always kept on HDR/DV");
	require(rangeNotes.find("HDR and Dolby Vision to SDR") != std::string::npos,
		"F53: colour.range note must honestly state HDR and Dolby Vision to SDR are currently clipped");

	// F67: temporal_detail card help & tier table toggle label must reflect connected picture pass.
	const auto* tdCard = findCard("repair", "temporal_detail");
	require(tdCard != nullptr && tdCard->help != nullptr, "F67: repair.temporal_detail card must exist");
	const std::string tdHelp(tdCard->help);
	require(tdHelp.find("not connected") == std::string::npos,
		"F67: repair.temporal_detail help must not say picture pass not connected");
	require(tdHelp.find("picture pass connected") != std::string::npos,
		"F67: repair.temporal_detail help must state read path and picture pass connected");

	// F34: grain_separation card help & tier table labels must not advertise unimplemented 8+4
	// and must state the true multi-frame implementation (AUDIT-3-8-R3-B §3 granted).
	const auto* grainCard = findCard("repair", "grain_separation");
	require(grainCard != nullptr && grainCard->help != nullptr, "F34: repair.grain_separation card must exist");
	const std::string grainHelp(grainCard->help);
	require(grainHelp.find("8+4") == std::string::npos && grainHelp.find("8 back") == std::string::npos,
		"F34: repair.grain_separation help must not advertise unimplemented 8+4 tiers");
	require(grainHelp.find("Multi-frame grain") != std::string::npos &&
		grainHelp.find("D planes") != std::string::npos &&
		grainHelp.find("composed vectors") != std::string::npos &&
		grainHelp.find("Off by default") != std::string::npos,
		"F34: repair.grain_separation help must describe multi-frame D-plane/composed-vector separation, off by default");

	const auto& table = Vpv::TierTable();
	bool foundTdToggle = false;
	bool foundGrainToggle = false;
	for (const auto& u : table.units)
		for (const auto& t : u.toggles)
		{
			if (std::string(t.key) == "temporal_detail")
			{
				foundTdToggle = true;
				require(std::string(t.label).find("not connected") == std::string::npos &&
					std::string(t.label).find("picture pass connected") != std::string::npos,
					"F67: TierTable temporal_detail toggle label must state picture pass connected");
			}
			if (std::string(t.key) == "grain_separation")
			{
				foundGrainToggle = true;
				require(std::string(t.label).find("8+4") == std::string::npos &&
					std::string(t.label).find("single-frame law") != std::string::npos,
					"F34: TierTable grain_separation toggle label must state single-frame law");
			}
		}
	require(foundTdToggle && foundGrainToggle, "F67/F34: TierTable must contain temporal_detail and grain_separation toggles");
	for (const auto& fc : table.featureCosts)
		if (fc.key && std::string(fc.key) == "grain_separation")
			require(fc.label && std::string(fc.label).find("8+4") == std::string::npos &&
				std::string(fc.label).find("single-frame law") != std::string::npos,
				"F34: TierTable grain_separation featureCost label must state single-frame law");

	// F34 / Claude Q6: saved config containing "8+4" MUST still validate as Valid (with negative control).
	using Verdict = RendererProfileConfig::ProfileSchemaHooks::Verdict;
	require(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "grain_separation", "8+4") == Verdict::Valid,
		"F34 Q6: saved grain_separation=8+4 must remain valid");
	require(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "grain_separation", "invalid_tier_xyz") == Verdict::Invalid,
		"F34 Q6 negative control: invalid grain_separation value must still be rejected");

	// F171 / F108: frame_analysis_store is a retired key that accepts any value without blocking reload.
	require(RetiredSettings::FindVpvKey("frame_analysis_store") != nullptr,
		"F171: frame_analysis_store must be registered in RetiredSettings::FindVpvKey");
	require(RetiredSettings::FindVpvKey("definitely_not_a_retired_key_xyz") == nullptr,
		"F171 negative control: unknown key must not match RetiredSettings::FindVpvKey");
	for (const char* val : { "on", "off", "legacy_anything" })
	{
		require(RendererProfileConfig::ProfileSchemaHooks::Validate("base", "frame_analysis_store", val) == Verdict::Valid,
			"F171/F108: retired frame_analysis_store must validate cleanly for any stored value");
	}

	// UI check: combo labels for grain_separation must not advertise legacy "8+4" and must show the
	// true multi-frame tier descriptions (AUDIT-3-8-R3-B §3 granted), retired checkbox must be absent,
	// and saved vpv.cfg with frame_analysis_store=on loads cleanly.
	QTemporaryDir dir;
	const QString path = WriteFixture(dir, "[general]\nfullscreen: false\n[vprenderer]\ngrain_separation: 8+4\n");
	const QString vpv = VpvPath(path);
	QFile vf(vpv);
	require(vf.open(QIODevice::WriteOnly | QIODevice::Truncate), "F171: create vpv.cfg");
	vf.write("[vpv]\nframe_analysis_store: on\n");
	vf.close();
	ConfigEditorWindow window(path, 0, true);
	QDialog& dlg = openVpv(window);
	QCoreApplication::processEvents();
	auto* grainCombo = control<QComboBox>(dlg, Vpv::ObjectName("repair.grain_separation"));
	const std::vector<QString> expectedGrainLabels = {
		QStringLiteral("Default: Off"),
		QStringLiteral("Off (single-frame)"),
		QStringLiteral("Auto (multi-frame neighbours when retained)"),
		QStringLiteral("Full (multi-frame, 8 back + 4 ahead)"),
		QStringLiteral("Lean (multi-frame, 8 back)"),
		QStringLiteral("Minimal (multi-frame, 6 back)")
	};
	require(static_cast<size_t>(grainCombo->count()) == expectedGrainLabels.size(),
		("F34: grain_separation combo must have Default + 5 modes, got: " + std::to_string(grainCombo->count())).c_str());
	for (int i = 0; i < grainCombo->count(); ++i)
	{
		const QString itemText = grainCombo->itemText(i);
		require(!itemText.contains(QStringLiteral("8+4")),
			("F34: grain_separation item must not advertise 8+4, got: " + S(itemText)).c_str());
		require(itemText == expectedGrainLabels[static_cast<size_t>(i)],
			("F34: grain_separation item " + std::to_string(i) + " expected '" + S(expectedGrainLabels[static_cast<size_t>(i)]) +
				"', got: '" + S(itemText) + "'").c_str());
	}
	require(dlg.findChild<QCheckBox*>(Vpv::ObjectName("expert.frame_analysis_store")) == nullptr,
		"F171: expert.frame_analysis_store checkbox must be removed");
	require(dlg.findChild<QComboBox*>(Vpv::ObjectName("expert.resync_event")) != nullptr,
		"F171 negative control: sibling control expert.resync_event must remain present");

	// F4 direct LiveFallbacksShm round-trip with empty reset.
	struct ScopedShmReset
	{
		~ScopedShmReset() { Vpv::LiveFallbacksShm::Write(std::string()); }
	} shmReset;
	const std::string heading = "Fallbacks engaged: F4 unit round-trip";
	require(Vpv::LiveFallbacksShm::Write(heading), "F4: Write must succeed");
	std::string got;
	require(Vpv::LiveFallbacksShm::Read(got) && got == heading, "F4: Read must return written heading");
}

namespace Vpv
{
	bool FoldLegacyInputPolicy(ConfigEditorCore::ConfigDocument& document);
}

namespace
{
	void testBatch2aUiControls()
	{
		// RAII guard so the injectable F48 prompt never leaks into later tests.
		struct OverwritePromptGuard
		{
			~OverwritePromptGuard() { VpvConfigEditorAccess::SetHostOverwritePromptForTesting(nullptr); }
		} promptGuard;

		// --- F46: rename host profile -> vpv.cfg NOT written immediately; undone on Discard; written on Save. ---
		{
			QTemporaryDir dir;
			const QString path = WriteRawFixture(dir,
				"[general]\nfullscreen: false\n"
				"[vprenderer]\nsdr_target_nits: 100\n"
				"[vprenderer.Cinema]\nquality: high\n");
			const QString vpv = VpvPath(path);
			{
				QFile vf(vpv);
				require(vf.open(QIODevice::WriteOnly | QIODevice::Truncate), "F46: create vpv.cfg");
				vf.write("[vprenderer.Cinema]\ndeband_vp: on\n");
			}
			const std::string vpvBefore = FileText(vpv);

			// Discard path
			{
				ConfigEditorWindow window(path, 0, true);
				QDialog& dlg = openVpv(window);
				QCoreApplication::processEvents();
				VpvConfigEditorAccess::OnHostProfileRenamed(
					window, QStringLiteral("vprenderer.Cinema"), QStringLiteral("vprenderer.RenamedCinema"));
				QCoreApplication::processEvents();
				require(FileText(vpv) == vpvBefore,
					"F46: host profile rename must NOT write vpv.cfg immediately");
				// F46 audit fix: saving the VP-V dialog must NOT commit pending host renames before host Save.
				saveVpv(dlg);
				QCoreApplication::processEvents();
				require(FileText(vpv) == vpvBefore,
					"F46: SaveVpvDialog must NOT commit pending host profile rename prematurely");
				VpvConfigEditorAccess::DiscardEdits(window);
				QCoreApplication::processEvents();
				require(FileText(vpv) == vpvBefore,
					"F46: DiscardEdits must leave vpv.cfg untouched with original section name");
				auto* picker = control<QComboBox>(dlg, Vpv::ObjectName("profile"));
				bool sawOriginal = false;
				bool sawRenamed = false;
				for (int i = 0; i < picker->count(); ++i)
				{
					const QString d = picker->itemData(i).toString();
					if (d.compare(QStringLiteral("vprenderer.Cinema"), Qt::CaseInsensitive) == 0) sawOriginal = true;
					if (d.compare(QStringLiteral("vprenderer.RenamedCinema"), Qt::CaseInsensitive) == 0) sawRenamed = true;
				}
				require(sawOriginal && !sawRenamed,
					"F46: DiscardEdits must undo staged host profile rename inside VP-V dialog");
			}

			// Save path
			{
				ConfigEditorWindow window(path, 0, true);
				(void)openVpv(window);
				QCoreApplication::processEvents();
				auto* hostProfiles = control<QListWidget>(window, QStringLiteral("config.vprenderer.profiles"));
				int cinemaRow = -1;
				for (int i = 0; i < hostProfiles->count(); ++i)
				{
					if (hostProfiles->item(i)->data(Qt::UserRole).toString()
						.compare(QStringLiteral("vprenderer.Cinema"), Qt::CaseInsensitive) == 0)
					{
						cinemaRow = i;
						break;
					}
				}
				require(cinemaRow >= 0, "F46: host profile list must contain vprenderer.Cinema");
				hostProfiles->setCurrentRow(cinemaRow);
				QCoreApplication::processEvents();
				auto* nameEdit = control<QLineEdit>(window, QStringLiteral("config.vprenderer.name"));
				nameEdit->setText(QStringLiteral("SavedCinema"));
				emit nameEdit->editingFinished();
				QCoreApplication::processEvents();
				require(FileText(vpv) == vpvBefore,
					"F46: host profile rename via UI must NOT write vpv.cfg before Save/Apply");
				saveBill(window);
				QCoreApplication::processEvents();
				ConfigFile reloadedVpv;
				require(reloadedVpv.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "F46: reload vpv.cfg");
				std::string val;
				require(reloadedVpv.TryGetString("vprenderer.savedcinema", "deband_vp", val) && val == "on",
					"F46: Save/Apply must commit renamed profile section into vpv.cfg");
				require(!reloadedVpv.TryGetString("vprenderer.cinema", "deband_vp", val),
					"F46: old profile section must be gone from vpv.cfg after Save/Apply");

				// F46 L1 negative control: non-vprenderer. renames must be ignored (GRANT-F46-RENAME).
				const std::string vpvAfterRename = FileText(vpv);
				VpvConfigEditorAccess::OnHostProfileRenamed(
					window, QStringLiteral("queue.Normal"), QStringLiteral("queue.Fast"));
				auto* debandCtrl = control<QComboBox>(window, QStringLiteral("config.vprenderer.scaling.deband_strength"));
				const int lightIdx = debandCtrl->findData(QStringLiteral("light"));
				if (lightIdx >= 0) debandCtrl->setCurrentIndex(lightIdx);
				QCoreApplication::processEvents();
				saveBill(window);
				QCoreApplication::processEvents();
				require(FileText(vpv) == vpvAfterRename,
					"F46 negative control: non-vprenderer. rename must NOT modify vpv.cfg");
			}

			// F46 reopen + A<->B swap path: reopening VP-V dialog must not double-apply or corrupt swap.
			{
				QTemporaryDir swapDir;
				const QString swapPath = WriteRawFixture(swapDir,
					"[general]\nfullscreen: false\n"
					"[vprenderer]\nsdr_target_nits: 100\n"
					"[vprenderer.Alpha]\nquality: high\n"
					"[vprenderer.Beta]\nsdr_target_nits: 120\n");
				const QString swapVpv = VpvPath(swapPath);
				{
					QFile vf(swapVpv);
					require(vf.open(QIODevice::WriteOnly | QIODevice::Truncate), "F46 swap: create vpv.cfg");
					vf.write("[vprenderer.Alpha]\ndeband_vp: on\n[vprenderer.Beta]\ndeband_vp: off\n");
				}
				const std::string swapVpvBefore = FileText(swapVpv);
				ConfigEditorWindow window(swapPath, 0, true);
				(void)openVpv(window);
				QCoreApplication::processEvents();
				VpvConfigEditorAccess::OnHostProfileRenamed(
					window, QStringLiteral("vprenderer.Alpha"), QStringLiteral("vprenderer.SwapTmp"));
				VpvConfigEditorAccess::OnHostProfileRenamed(
					window, QStringLiteral("vprenderer.Beta"), QStringLiteral("vprenderer.Alpha"));
				VpvConfigEditorAccess::OnHostProfileRenamed(
					window, QStringLiteral("vprenderer.SwapTmp"), QStringLiteral("vprenderer.Beta"));
				QCoreApplication::processEvents();
				require(FileText(swapVpv) == swapVpvBefore,
					"F46 swap: pending swap must NOT write vpv.cfg before host Save");
				// Reopen VP-V dialog twice: must stay idempotent without double-applying swap.
				(void)openVpv(window);
				QCoreApplication::processEvents();
				(void)openVpv(window);
				QCoreApplication::processEvents();
				auto* debandCtrl = control<QComboBox>(window, QStringLiteral("config.vprenderer.scaling.deband_strength"));
				const int lightIdx = debandCtrl->findData(QStringLiteral("light"));
				require(lightIdx >= 0, "F46 swap: deband_strength offers light");
				debandCtrl->setCurrentIndex(lightIdx);
				QCoreApplication::processEvents();
				saveBill(window);
				QCoreApplication::processEvents();
				ConfigFile reloadedSwap;
				require(reloadedSwap.Load(swapVpv.toStdString(), ConfigFile::ReadPolicy::Fresh),
					"F46 swap: reload vpv.cfg");
				std::string val;
				require(reloadedSwap.TryGetString("vprenderer.alpha", "deband_vp", val) && val == "off",
					"F46 swap: Alpha must hold Beta's original value after reopen + Save");
				require(reloadedSwap.TryGetString("vprenderer.beta", "deband_vp", val) && val == "on",
					"F46 swap: Beta must hold Alpha's original value after reopen + Save");
				require(!reloadedSwap.TryGetString("vprenderer.swaptmp", "deband_vp", val),
					"F46 swap: temporary swap section must not remain in vpv.cfg");
			}
		}

		// --- F47: external creation of vpv.cfg after load when absent at load is detected and backed up. ---
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[general]\nfullscreen: false\n[vprenderer]\nsdr_target_nits: 100\n");
			const QString vpv = VpvPath(path);
			QFile::remove(vpv);
			require(!QFile::exists(vpv), "F47 fixture: vpv.cfg starts absent");
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			auto* deband = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.deband_vp"));
			const int onIdx = deband->findData(QStringLiteral("on"));
			require(onIdx >= 0, "F47: deband_vp offers on");
			deband->setCurrentIndex(onIdx);
			QCoreApplication::processEvents();
			{
				QFile ext(vpv);
				require(ext.open(QIODevice::WriteOnly | QIODevice::Truncate), "F47: externally create vpv.cfg");
				ext.write("[vpv]\n# external creation\n");
			}
			saveVpv(dlg);
			const QStringList backups = QDir(dir.path()).entryList(
				QStringList() << QStringLiteral("vpv.cfg.before-overwrite.*.bak"), QDir::Files);
			require(!backups.isEmpty(),
				"F47: externally created vpv.cfg after load must trigger pre-overwrite backup");
		}

		// --- F48: external host config change + injectable prompt (Cancel / Overwrite / Reload), NO testMode_ bypass. ---
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[general]\nfullscreen: false\n[vprenderer]\nsdr_target_nits: 100\n");
			ConfigEditorWindow window(path, 0, true);
			QCoreApplication::processEvents();
			auto* statusLabel = control<QLabel>(window, QStringLiteral("configurationStatus"));
			auto* applyBtn = control<QPushButton>(window, QStringLiteral("applyConfiguration"));
			auto* debandStrength = control<QComboBox>(window, QStringLiteral("config.vprenderer.scaling.deband_strength"));
			const int lightIdx = debandStrength->findData(QStringLiteral("light"));
			require(lightIdx >= 0, "F48: deband_strength offers light");
			debandStrength->setCurrentIndex(lightIdx);
			QCoreApplication::processEvents();
			require(applyBtn->isEnabled(), "F48: host edit enables Apply");

			// Externally modify VideoProcessor.cfg after load.
			const std::string extText = FileText(path) + "\n# external edit f48\n";
			{
				QFile f(path);
				require(f.open(QIODevice::WriteOnly | QIODevice::Truncate), "F48: write external edit");
				f.write(extText.c_str(), static_cast<qint64>(extText.size()));
			}

			int promptCalls = 0;
			// 1. Cancel -> keeps edits & sets status, disk file untouched.
			VpvConfigEditorAccess::SetHostOverwritePromptForTesting(
				[&promptCalls](ConfigEditorWindow&, const QString&, bool exists) {
					++promptCalls;
					require(exists, "F48 Cancel: fileExists must be true");
					return VpvConfigEditorAccess::HostOverwriteChoice::Cancel;
				});
			applyBtn->click();
			QCoreApplication::processEvents();
			require(promptCalls == 1, "F48: testMode_ must NOT bypass overwrite prompt on Cancel");
			require(statusLabel->text().contains(QStringLiteral("Save cancelled")),
				("F48 Cancel: unexpected status: " + S(statusLabel->text())).c_str());
			require(FileText(path) == extText, "F48 Cancel: disk file must stay untouched");
			require(debandStrength->currentData().toString() == QStringLiteral("light"),
				"F48 Cancel: unsaved edit must be kept");

			// 2. Overwrite -> backs up external file & saves edits.
			VpvConfigEditorAccess::SetHostOverwritePromptForTesting(
				[&promptCalls](ConfigEditorWindow&, const QString&, bool) {
					++promptCalls;
					return VpvConfigEditorAccess::HostOverwriteChoice::Overwrite;
				});
			applyBtn->click();
			QCoreApplication::processEvents();
			require(promptCalls == 2, "F48: overwrite prompt must be called for Overwrite");
			const QStringList hostBackups = QDir(dir.path()).entryList(
				QStringList() << QStringLiteral("VideoProcessor.cfg.before-overwrite.*.bak"), QDir::Files);
			require(!hostBackups.isEmpty(), "F48 Overwrite: must create VideoProcessor.cfg.before-overwrite backup");
			ConfigFile savedHost;
			require(savedHost.Load(path.toStdString(), ConfigFile::ReadPolicy::Fresh), "F48 Overwrite: reload saved host cfg");
			std::string savedVal;
			require((savedHost.TryGetString("vprenderer.scaling", "deband_strength", savedVal) && savedVal == "light") ||
				(savedHost.TryGetString("vprenderer.scaling.default", "deband_strength", savedVal) && savedVal == "light") ||
				FileText(path).find("deband_strength: light") != std::string::npos,
				"F48 Overwrite: user's edit must be written after backup");

			// 3. Reload -> reloads external change & reports reloaded in status.
			debandStrength = control<QComboBox>(window, QStringLiteral("config.vprenderer.scaling.deband_strength"));
			const int defaultIdx = debandStrength->findData(QStringLiteral("default"));
			require(defaultIdx >= 0, "F48: deband_strength offers default");
			debandStrength->setCurrentIndex(defaultIdx);
			QCoreApplication::processEvents();
			const std::string extReloadText = FileText(path) + "\n# external reload f48\n";
			{
				QFile f(path);
				require(f.open(QIODevice::WriteOnly | QIODevice::Truncate), "F48 Reload: write external edit");
				f.write(extReloadText.c_str(), static_cast<qint64>(extReloadText.size()));
			}
			VpvConfigEditorAccess::SetHostOverwritePromptForTesting(
				[&promptCalls](ConfigEditorWindow&, const QString&, bool) {
					++promptCalls;
					return VpvConfigEditorAccess::HostOverwriteChoice::Reload;
				});
			applyBtn->click();
			QCoreApplication::processEvents();
			require(promptCalls == 3, "F48: overwrite prompt must be called for Reload");
			require(FileText(path) == extReloadText, "F48 Reload: disk file must stay at external version");
			auto* reloadedDeband = control<QComboBox>(window, QStringLiteral("config.vprenderer.scaling.deband_strength"));
			require(reloadedDeband->currentData().toString() == QStringLiteral("light"),
				"F48 Reload: reloaded UI control must reflect external disk value (light) rather than discarded edit");
		}

		// --- F50, F111, F112, F143/F176, CT-09, CT-17, CT-30 ---
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[general]\nfullscreen: false\n"
				"[vprenderer]\nsdr_target_nits: 100\n"
				"[vprenderer.Cinema]\nquality: high\n");
			const QString vpv = VpvPath(path);
			{
				ConfigEditorWindow window(path, 0, true);
				QDialog& dlg = openVpv(window);
				QCoreApplication::processEvents();

				// F50: fillPicker fallback uses item text when Qt::UserRole+1 is empty.
				auto* picker = control<QComboBox>(dlg, Vpv::ObjectName("profile"));
				require(picker->count() >= 1, "F50: profile picker must be populated");
				for (int i = 0; i < picker->count(); ++i)
					require(!picker->itemText(i).trimmed().isEmpty(),
						"F50: profile picker item label must never be blank");

				// F111: motionReset clears all 8 motion fields in a named profile.
				auto* profiles = control<QListWidget>(dlg, QStringLiteral("config.vprenderer.profiles"));
				int cinemaRow = -1;
				for (int i = 0; i < profiles->count(); ++i)
				{
					if (profiles->item(i)->data(Qt::UserRole).toString()
						.compare(QStringLiteral("vprenderer.Cinema"), Qt::CaseInsensitive) == 0)
					{
						cinemaRow = i;
						break;
					}
				}
				require(cinemaRow >= 0, "F111: Cinema profile row present");
				profiles->setCurrentRow(cinemaRow);
				QCoreApplication::processEvents();
				auto* motionSlider = control<QSlider>(dlg, QStringLiteral("config.vprenderer.motion_preset"));
				auto* motionReset = control<QPushButton>(dlg, QStringLiteral("config.vprenderer.motion_preset_reset"));
				motionSlider->setValue(3); // Natural (populates all 8 fields)
				QCoreApplication::processEvents();
				motionReset->click();
				QCoreApplication::processEvents();
				for (const char* key : { "dejudder_strength", "dejudder_strength_even", "dejudder_object_strength",
					"dejudder_roll_floor", "dejudder_roll_lo", "dejudder_roll_hi" })
				{
					auto* edit = control<QLineEdit>(dlg, QStringLiteral("config.vprenderer.") + QString::fromLatin1(key));
					require(edit->text().isEmpty(),
						(std::string("F111: motionReset must clear ") + key).c_str());
				}
				for (const char* key : { "dejudder_even_rates", "dejudder_motion_rolloff" })
				{
					auto* combo = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.") + QString::fromLatin1(key));
					require(combo->currentIndex() == 0,
						(std::string("F111: motionReset must reset combo to index 0: ") + key).c_str());
				}

				// F112: sdr_white_headroom stays editable when sdr_tone_shape is off.
				auto* sdrShape = control<QComboBox>(dlg, Vpv::ObjectName("colour.sdr_tone_shape"));
				sdrShape->setCurrentIndex(sdrShape->findData(QStringLiteral("off")));
				QCoreApplication::processEvents();
				auto* sdrHeadroom = control<QLineEdit>(dlg, QStringLiteral("config.vprenderer.sdr_white_headroom"));
				require(sdrHeadroom->isEnabled(),
					"F112: sdr_white_headroom must stay editable when sdr_tone_shape is off");

				// CT-09: single vpv.expert.camera_ahead_fit, no duplicate vpv.camera.camera_ahead_fit.
				require(dlg.findChild<QCheckBox*>(Vpv::ObjectName("expert.camera_ahead_fit")) != nullptr,
					"CT-09: vpv.expert.camera_ahead_fit must exist");
				require(dlg.findChild<QWidget*>(Vpv::ObjectName("camera.camera_ahead_fit")) == nullptr,
					"CT-09: duplicate vpv.camera.camera_ahead_fit must be removed");

				// CT-17: motion_engine uses mutually exclusive QRadioButtons synced with hidden combo.
				auto* engineGroup = control<QWidget>(dlg, QStringLiteral("config.vprenderer.motion.motion_engine.buttons"));
				auto* engineCombo = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.motion.motion_engine"));
				auto* rDefault = control<QRadioButton>(*engineGroup, QStringLiteral("config.vprenderer.motion.motion_engine.default"));
				auto* rAuto = control<QRadioButton>(*engineGroup, QStringLiteral("config.vprenderer.motion.motion_engine.auto"));
				auto* rVp = control<QRadioButton>(*engineGroup, QStringLiteral("config.vprenderer.motion.motion_engine.vp"));
				auto* rSmooth = control<QRadioButton>(*engineGroup, QStringLiteral("config.vprenderer.motion.motion_engine.smooth_motion"));
				require(rDefault && rAuto && rVp && rSmooth, "CT-17: all 4 motion_engine radio buttons must exist");
				rVp->click();
				QCoreApplication::processEvents();
				require(rVp->isChecked() && !rDefault->isChecked() && !rAuto->isChecked() && !rSmooth->isChecked(),
					"CT-17: motion_engine radio buttons must be mutually exclusive");
				require(engineCombo->currentData().toString() == QStringLiteral("vp"),
					"CT-17: clicking vp radio must update hidden combo to vp");
				rSmooth->click();
				QCoreApplication::processEvents();
				require(rSmooth->isChecked() && !rVp->isChecked() &&
					engineCombo->currentData().toString() == QStringLiteral("smooth_motion"),
					"CT-17: clicking smooth_motion radio must uncheck vp and update combo");

				// CT-30: hidden bound QLineEdit vpv.expert.pipeline_order synced bidirectionally with
				// visible QListWidget vpv.expert.pipeline_order.list + Move up / Move down / Reset buttons.
				auto* orderEdit = control<QLineEdit>(dlg, Vpv::ObjectName("expert.pipeline_order"));
				require(orderEdit->isHidden(),
					"CT-30: vpv.expert.pipeline_order QLineEdit must be hidden");
				auto* orderList = control<QListWidget>(dlg, Vpv::ObjectName("expert.pipeline_order.list"));
				require(!orderList->isHidden() && orderList->count() > 0,
					"CT-30: pipeline_order.list QListWidget must be visible and populated with non-host slots");
				auto* orderUp = control<QPushButton>(dlg, Vpv::ObjectName("expert.pipeline_order.up"));
				auto* orderDown = control<QPushButton>(dlg, Vpv::ObjectName("expert.pipeline_order.down"));
				auto* orderReset = control<QPushButton>(dlg, Vpv::ObjectName("expert.pipeline_order.reset"));
				require(orderUp && orderDown && orderReset,
					"CT-30: pipeline_order Move up, Move down, and Reset buttons must exist");
				// Verify hidden QLineEdit -> QListWidget -> Reset sync.
				orderEdit->setText(QStringLiteral("repair.encoding, scaling.rebase"));
				emit orderEdit->editingFinished();
				QCoreApplication::processEvents();
				require(orderReset->isEnabled(),
					"CT-30: non-default order synced from hidden QLineEdit must enable Reset");
				orderReset->click();
				QCoreApplication::processEvents();
				require(orderEdit->text().isEmpty(),
					"CT-30: Reset button must clear hidden vpv.expert.pipeline_order QLineEdit");
				// Verify Move up/down syncs back to hidden QLineEdit and is non-vacuous (L1).
				bool moved = false;
				for (int row = 0; row + 1 < orderList->count(); ++row)
				{
					orderList->setCurrentRow(row);
					QCoreApplication::processEvents();
					if (orderDown->isEnabled())
					{
						orderDown->click();
						QCoreApplication::processEvents();
						if (orderEdit->text().isEmpty())
							continue; // precedence-locked pair; try next movable slot
						moved = true;
						require(orderUp->isEnabled(),
							"CT-30: Move up must be enabled after Move down");
						orderUp->click();
						QCoreApplication::processEvents();
						require(orderEdit->text().isEmpty(),
							"CT-30: Move up must restore original order and clear hidden QLineEdit");
						orderDown->click();
						QCoreApplication::processEvents();
						require(!orderEdit->text().isEmpty(),
							"CT-30: second Move down must re-populate hidden QLineEdit");
						orderReset->click();
						QCoreApplication::processEvents();
						require(orderEdit->text().isEmpty(),
							"CT-30: Reset after Move down must clear hidden QLineEdit");
						break;
					}
				}
				require(moved, "CT-30: at least one movable slot must exist and move down");

				// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): retired camera_fit_water_exclude &
				// camera_fit_dyn_texture stay disabled ("No longer used") and unchecked when absent, while
				// unticking camera_model writes explicit "off" to [vpv.camera].
				auto* camModel = control<QCheckBox>(dlg, Vpv::ObjectName("camera.camera_model"));
				auto* waterBox = control<QCheckBox>(dlg, Vpv::ObjectName("camera.camera_fit_water_exclude"));
				auto* dynTexBox = control<QCheckBox>(dlg, Vpv::ObjectName("camera.camera_fit_dyn_texture"));
				require(camModel->isChecked() && !waterBox->isEnabled() && !dynTexBox->isEnabled() &&
					!waterBox->isChecked() && !dynTexBox->isChecked(),
					"F143/F176 (owner 28 Dec 2026): camera_model defaults on while retired camera_fit_* stay disabled/unchecked");
				camModel->setChecked(false);
				QCoreApplication::processEvents();
				saveVpv(dlg);
			}
			ConfigFile savedVpv;
			require(savedVpv.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "F143/F176: reload vpv.cfg");
			std::string val;
			require(savedVpv.TryGetString("vpv.camera", "camera_model", val) && val == "off",
				"F143/F176 (owner 28 Dec 2026): unticking camera_model must write explicit 'off'");
			require(!savedVpv.TryGetString("vpv.camera", "camera_fit_water_exclude", val) &&
				!savedVpv.TryGetString("vpv.camera", "camera_fit_dyn_texture", val),
				"F143/F176 (owner 28 Dec 2026): untouched retired camera_fit_* keys must not be written");
		}

		// --- F111 audit fix: named profile with empty/inherited de-judder strength keeps dependent controls visible. ---
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[general]\nfullscreen: false\n"
				"[vprenderer]\nsdr_target_nits: 100\ndejudder_strength: 0.4\n"
				"[vprenderer.Cinema]\nquality: high\n");
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QCoreApplication::processEvents();
			auto* profiles = control<QListWidget>(dlg, QStringLiteral("config.vprenderer.profiles"));
			int cinemaRow = -1;
			for (int i = 0; i < profiles->count(); ++i)
			{
				if (profiles->item(i)->data(Qt::UserRole).toString()
					.compare(QStringLiteral("vprenderer.Cinema"), Qt::CaseInsensitive) == 0)
				{
					cinemaRow = i;
					break;
				}
			}
			require(cinemaRow >= 0, "F111 inherited: Cinema profile row present");
			profiles->setCurrentRow(cinemaRow);
			QCoreApplication::processEvents();
			auto* strength = control<QLineEdit>(dlg, QStringLiteral("config.vprenderer.dejudder_strength"));
			require(strength->text().trimmed().isEmpty(),
				"F111 inherited: Cinema dejudder_strength must be empty (inherited from Default)");
			for (const char* depKey : { "dejudder_object_strength", "dejudder_motion_rolloff", "dejudder_fade_match" })
			{
				auto* dep = control<QWidget>(dlg, QStringLiteral("config.vprenderer.") + QString::fromLatin1(depKey));
				require(!dep->isHidden(),
					(std::string("F111 inherited: dependent control must stay visible when strength is inherited: ") + depKey).c_str());
			}
		}

		// --- F106 audit fix: f106_notice reflects override when Bill sets lanczos/white_noise without explicit vpv.cfg choice, hides when explicit. ---
		{
			QTemporaryDir dir;
			const QString path = WriteRawFixture(dir,
				"[general]\nrenderer: VP Renderer\n"
				"[vprenderer]\nsdr_target_nits: 100\n"
				"[vprenderer.scaling.Default]\nchroma_upscaler: lanczos\ndithering: white_noise\n");
			{
				QFile vf(VpvPath(path));
				require(vf.open(QIODevice::WriteOnly | QIODevice::Truncate), "F106 fixture: write minimal vpv.cfg");
				vf.write("[vpv]\npipeline_original_pathway: off\n");
			}
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QCoreApplication::processEvents();
			VpvConfigEditorAccess::RefreshPathway(window);
			QCoreApplication::processEvents();

			auto* billsChroma = control<QComboBox>(window, QStringLiteral("config.vprenderer.scaling.chroma_upscaler"));
			auto* billsDither = control<QComboBox>(window, QStringLiteral("config.vprenderer.scaling.dithering"));
			auto* vpvChroma = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.scaling.chroma_upscaler.vpv"));
			auto* vpvDither = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.scaling.dithering.vpv"));
			require(billsChroma->currentData().toString() == QStringLiteral("lanczos"),
				"F106 fixture: Bill chroma_upscaler must be lanczos");
			require(billsDither->currentData().toString() == QStringLiteral("white_noise"),
				"F106 fixture: Bill dithering must be white_noise");
			// Minimal vpv.cfg has no explicit chroma_upscaler/dithering -> F106 notices activate.
			VpvConfigEditorAccess::RefreshPathway(window);
			QCoreApplication::processEvents();

			auto* chromaNotice = control<QLabel>(dlg, QStringLiteral("vpv.scaling.chroma.f106_notice"));
			auto* ditherNotice = control<QLabel>(dlg, QStringLiteral("vpv.output.dither.f106_notice"));
			require(!chromaNotice->isHidden() && chromaNotice->text().contains(QStringLiteral("lanczos")),
				"F106: chroma notice must show when Bill sets lanczos and vpv.cfg has no explicit choice");
			require(!ditherNotice->isHidden() && ditherNotice->text().contains(QStringLiteral("white_noise")),
				"F106: dither notice must show when Bill sets white_noise and vpv.cfg has no explicit choice");

			// Explicit vpv.cfg choice hides each notice.
			const int chromaExplicit = vpvChroma->findData(QStringLiteral("ewa_lanczos"));
			require(chromaExplicit >= 0, "F106: chroma vpv combo offers ewa_lanczos");
			vpvChroma->setCurrentIndex(chromaExplicit);
			const int ditherExplicit = vpvDither->findData(QStringLiteral("ordered_fixed"));
			require(ditherExplicit >= 0, "F106: dither vpv combo offers ordered_fixed");
			vpvDither->setCurrentIndex(ditherExplicit);
			VpvConfigEditorAccess::RefreshPathway(window);
			QCoreApplication::processEvents();
			require(chromaNotice->isHidden(),
				"F106: chroma notice must hide once vpv.cfg explicitly chooses a filter");
			require(ditherNotice->isHidden(),
				"F106: dither notice must hide once vpv.cfg explicitly chooses a dither method");

			// Explicit VP-V choices must persist to vpv.cfg on save without modifying Bill's VideoProcessor.cfg.
			const std::string hostBeforeExplicit = FileText(path);
			saveVpv(dlg);
			require(FileText(path) == hostBeforeExplicit,
				"F106: saving explicit VP-V chroma/dither choices must leave VideoProcessor.cfg untouched");
			ConfigFile savedExplicit;
			require(savedExplicit.Load(VpvPath(path).toStdString(), ConfigFile::ReadPolicy::Fresh),
				"F106: reload vpv.cfg after explicit save");
			std::string savedChroma;
			std::string savedDither;
			require(savedExplicit.TryGetString("vprenderer.scaling.default", "chroma_upscaler", savedChroma) &&
				savedChroma == "ewa_lanczos",
				"F106: saving vpv.cfg must preserve explicit VP-V chroma_upscaler choice");
			require(savedExplicit.TryGetString("vprenderer.scaling.default", "dithering", savedDither) &&
				savedDither == "ordered_fixed",
				"F106: saving vpv.cfg must preserve explicit VP-V dithering choice");
			requireVpReads(path);
		}

		// --- F106 first-save check from plain Bill VideoProcessor.cfg (no pre-existing vpv.cfg):
		// saving vpv.cfg must NOT copy Bill's lanczos or white_noise into vpv.cfg, while copying
		// active_picture_lookahead_frames and preserving explicit VP-V edits. ---
		{
			QTemporaryDir dir;
			const QString path = WriteRawFixture(dir,
				"[general]\nrenderer: VP Renderer\n"
				"[vprenderer]\nsdr_target_nits: 100\n"
				"[vprenderer.scaling.Default]\nchroma_upscaler: lanczos\ndithering: white_noise\n"
				"[queue.Normal]\nqueue_size: 16\ntarget_frames: 2\nactive_picture_lookahead_frames: 3\n");
			const QString vpv = VpvPath(path);
			QFile::remove(vpv);
			require(!QFile::exists(vpv), "F106 first-save fixture: vpv.cfg starts absent");
			const std::string hostBefore = FileText(path);
			{
				ConfigEditorWindow window(path, 0, true);
				QDialog& dlg = openVpv(window);
				QCoreApplication::processEvents();
				auto* deband = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.deband_vp"));
				const int onIdx = deband->findData(QStringLiteral("on"));
				require(onIdx >= 0, "F106 first-save: deband_vp offers on");
				deband->setCurrentIndex(onIdx);
				QCoreApplication::processEvents();
				saveVpv(dlg);
			}
			require(FileText(path) == hostBefore,
				"F106 first-save: VideoProcessor.cfg must remain untouched");
			const std::string vpvBytes = FileText(vpv);
			ConfigEditorCore::ConfigDocument savedVpvDoc;
			savedVpvDoc.LoadBytes(vpv.toStdWString(), vpvBytes);
			require(savedVpvDoc.Get("vprenderer.scaling.Default", "chroma_upscaler").empty(),
				"F106 first-save: must NOT copy Bill's lanczos chroma_upscaler into vpv.cfg");
			require(savedVpvDoc.Get("vprenderer.scaling.Default", "dithering").empty(),
				"F106 first-save: must NOT copy Bill's white_noise dithering into vpv.cfg");
			require(vpvBytes.find("lanczos") == std::string::npos &&
				vpvBytes.find("white_noise") == std::string::npos,
				"F106 first-save: raw vpv.cfg must not contain Bill's overridden lanczos or white_noise");
			require(savedVpvDoc.Get("queue.Normal", "active_picture_lookahead_frames") == "3",
				"F106 first-save: must copy active_picture_lookahead_frames into vpv.cfg");
			require(savedVpvDoc.Get(DefaultProfile(path).c_str(), "deband_vp") == "on",
				"F106 first-save: explicit VP-V edit must be saved in vpv.cfg");
			requireVpReads(path);
		}

		// --- H5 / F14 real runtime test: Vpv::FoldLegacyInputPolicy on empty, '=' separator, comment, and UTF-8 BOM. ---
		{
			auto hasSection = [](const ConfigEditorCore::ConfigDocument& doc, const char* target) {
				const std::string want = ConfigFile::NormalizeName(target);
				for (const std::string& sec : doc.SectionNames())
					if (ConfigFile::NormalizeName(sec) == want) return true;
				return false;
			};

			// 1. Truly empty [vprenderer.input] -> removed cleanly.
			{
				ConfigEditorCore::ConfigDocument doc;
				doc.LoadBytes(L"vpv.cfg", "[general]\nfullscreen: false\n[vprenderer.input]\n");
				require(Vpv::FoldLegacyInputPolicy(doc),
					"F14: empty [vprenderer.input] must report migration");
				require(!hasSection(doc, "vprenderer.input"),
					"F14: truly empty [vprenderer.input] must be deleted");
			}

			// 2. '=' separator setting inside [vprenderer.input] -> PRESERVED.
			{
				ConfigEditorCore::ConfigDocument doc;
				doc.LoadBytes(L"vpv.cfg", "[general]\nfullscreen: false\n[vprenderer.input]\ncustom_key = value\n");
				(void)Vpv::FoldLegacyInputPolicy(doc);
				require(hasSection(doc, "vprenderer.input") &&
					doc.Serialize().find("custom_key") != std::string::npos,
					"F14: [vprenderer.input] with '=' separator must be preserved");
			}

			// 3. Comment inside [vprenderer.input] -> PRESERVED.
			{
				ConfigEditorCore::ConfigDocument doc;
				doc.LoadBytes(L"vpv.cfg", "[general]\nfullscreen: false\n[vprenderer.input]\n# user note\n");
				(void)Vpv::FoldLegacyInputPolicy(doc);
				require(hasSection(doc, "vprenderer.input") &&
					doc.Serialize().find("# user note") != std::string::npos,
					"F14: [vprenderer.input] with comment must be preserved");
			}

			// 4. UTF-8 BOM at start of file -> handled cleanly (empty removed, '=' preserved).
			{
				ConfigEditorCore::ConfigDocument bomEmpty;
				bomEmpty.LoadBytes(L"vpv.cfg", "\xEF\xBB\xBF[vprenderer.input]\n");
				require(Vpv::FoldLegacyInputPolicy(bomEmpty),
					"F14: BOM + empty [vprenderer.input] must report migration");
				require(!hasSection(bomEmpty, "vprenderer.input"),
					"F14: BOM + empty [vprenderer.input] must be deleted cleanly");

				ConfigEditorCore::ConfigDocument bomEquals;
				bomEquals.LoadBytes(L"vpv.cfg", "\xEF\xBB\xBF[vprenderer.input]\ncustom_key = value\n");
				(void)Vpv::FoldLegacyInputPolicy(bomEquals);
				const std::string bomEqualsOut = bomEquals.Serialize();
				require(bomEqualsOut.find("[vprenderer.input]") != std::string::npos &&
					bomEqualsOut.find("custom_key") != std::string::npos,
					"F14: BOM + [vprenderer.input] with '=' separator must be preserved");
			}
		}
	}

	// F72 / F173 cross-queue buffering preset isolation + S1 Target delay "Off" strictly for low-latency queues.
	void testBatch2aAuditQueuePresetAndS1()
	{
		// S1 unit contract: QueueDelayShowsOff returns true ONLY for low-latency queues on the VP-V pathway.
		require(!Vpv::QueueDelayShowsOff(false, QStringLiteral("queue"), QString(), QStringLiteral("target_latency_ms"), false),
			"S1 unit: non-low-latency queue with unset target_latency_ms must NOT show Target delay Off");
		require(Vpv::QueueDelayShowsOff(false, QStringLiteral("queue"), QString(), QStringLiteral("target_latency_ms"), true),
			"S1 unit: low-latency queue with unset target_latency_ms must show Target delay Off");
		require(!Vpv::QueueDelayShowsOff(false, QStringLiteral("queue"), QStringLiteral("200"), QStringLiteral("target_latency_ms"), true),
			"S1 unit negative control: explicit target_latency_ms must NOT show Target delay Off");
		require(!Vpv::QueueDelayShowsOff(true, QStringLiteral("queue"), QString(), QStringLiteral("target_latency_ms"), true),
			"S1 unit negative control: Original pathway must NOT engage VP-V QueueDelayShowsOff");

		QTemporaryDir dir;
		const QString path = WriteRawFixture(dir,
			"[general]\nrenderer: VP Renderer\n"
			"[queue.Normal]\nqueue_size: 32\ntarget_frames: 4\n"
			"[queue.Gaming]\nqueue_size: 16\ntarget_frames: 2\n"
			"[queue.CustomFrames]\nqueue_size: 32\ntarget_frames: 6\n"
			"[queue.Low_Latency]\nqueue_size: 2\ntarget_frames: 1\n");
		const QString vpv = VpvPath(path);
		QFile::remove(vpv);

		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		QCoreApplication::processEvents();

		auto* billQueues = control<QListWidget>(window, QStringLiteral("config.queue.profiles"));
		auto* vpvQueuePicker = control<QComboBox>(dlg, QStringLiteral("vpv.both.queue_target.profile"));
		auto* policyPreset = control<QComboBox>(window, QStringLiteral("config.queue.policy_preset"));
		auto* latencySpin = control<QSpinBox>(dlg, QStringLiteral("config.queue.target_latency_ms"));
		auto* lowLatencyCombo = control<QComboBox>(dlg, QStringLiteral("config.queue.low_latency_path"));
		auto* billTargetFrames = control<QSpinBox>(window, QStringLiteral("config.queue.target_frames"));

		auto findQueueRow = [](QListWidget* list, const QString& sec) -> int
		{
			for (int i = 0; i < list->count(); ++i)
			{
				if (list->item(i)->data(Qt::UserRole).toString().compare(sec, Qt::CaseInsensitive) == 0)
					return i;
			}
			return -1;
		};
		auto findPickerIdx = [](QComboBox* combo, const QString& sec) -> int
		{
			for (int i = 0; i < combo->count(); ++i)
			{
				if (combo->itemData(i).toString().compare(sec, Qt::CaseInsensitive) == 0)
					return i;
			}
			return -1;
		};

		const int normalRow = findQueueRow(billQueues, QStringLiteral("queue.Normal"));
		const int gamingRow = findQueueRow(billQueues, QStringLiteral("queue.Gaming"));
		const int customRow = findQueueRow(billQueues, QStringLiteral("queue.CustomFrames"));
		const int lowLatRow = findQueueRow(billQueues, QStringLiteral("queue.Low_Latency"));
		require(normalRow >= 0 && gamingRow >= 0 && customRow >= 0 && lowLatRow >= 0,
			"F72/F173/S1 fixture: all 4 queue profiles must be listed in Bill's queue list");

		const int normalPickerIdx = findPickerIdx(vpvQueuePicker, QStringLiteral("queue.Normal"));
		const int gamingPickerIdx = findPickerIdx(vpvQueuePicker, QStringLiteral("queue.Gaming"));
		const int customPickerIdx = findPickerIdx(vpvQueuePicker, QStringLiteral("queue.CustomFrames"));
		const int lowLatPickerIdx = findPickerIdx(vpvQueuePicker, QStringLiteral("queue.Low_Latency"));
		require(normalPickerIdx >= 0 && gamingPickerIdx >= 0 && customPickerIdx >= 0 && lowLatPickerIdx >= 0,
			"F72/F173/S1 fixture: all 4 queue profiles must be listed in VP-V's queue picker");

		// S1 UI check: queue.CustomFrames has its own target_frames=6 (NOT low latency) -> Target delay stays
		// at standard delay (NOT "Off"), and Bill's Target frames is greyed; queue.Low_Latency shows "Off" and
		// leaves Bill's Target frames enabled.
		billQueues->setCurrentRow(customRow);
		QCoreApplication::processEvents();
		require(vpvQueuePicker->currentIndex() == customPickerIdx,
			"S1: VP-V queue picker must follow Bill's selection to queue.CustomFrames");
		require(latencySpin->value() == Vpv::QueueDefaults::kStandardDelayMs &&
			latencySpin->text() != QStringLiteral("Off"),
			"S1: queue.CustomFrames (own target_frames=6, non-low-latency) must NOT show Target delay Off");
		require(!billTargetFrames->isEnabled(),
			"S1: queue.CustomFrames must grey Bill's Target frames while timed delay is active");

		billQueues->setCurrentRow(lowLatRow);
		QCoreApplication::processEvents();
		require(vpvQueuePicker->currentIndex() == lowLatPickerIdx,
			"S1: VP-V queue picker must follow Bill's selection to queue.Low_Latency");
		require(latencySpin->value() == 0 && latencySpin->text() == QStringLiteral("Off"),
			"S1: queue.Low_Latency must show Target delay Off (value 0)");
		require(billTargetFrames->isEnabled(),
			"S1: queue.Low_Latency must keep Bill's Target frames enabled");

		// F72 / F173 cross-queue preset: select queue.Gaming in Bill's list while selecting queue.Normal in VP-V!
		billQueues->setCurrentRow(gamingRow);
		QCoreApplication::processEvents();
		vpvQueuePicker->setCurrentIndex(normalPickerIdx);
		QCoreApplication::processEvents();

		require(billQueues->currentItem() &&
			billQueues->currentItem()->data(Qt::UserRole).toString().compare(QStringLiteral("queue.Gaming"), Qt::CaseInsensitive) == 0,
			"F173 precondition: Bill's queue list must remain on queue.Gaming");
		require(vpvQueuePicker->currentData().toString().compare(QStringLiteral("queue.Normal"), Qt::CaseInsensitive) == 0,
			"F173 precondition: VP-V's queue picker must be on queue.Normal");
		require(latencySpin->value() == Vpv::QueueDefaults::kStandardDelayMs,
			"F173 precondition: queue.Normal starts at standard delay");

		const int lowLatPresetIdx = policyPreset->findData(QStringLiteral("low_latency"));
		const int balancedPresetIdx = policyPreset->findData(QStringLiteral("balanced"));
		require(lowLatPresetIdx >= 0 && balancedPresetIdx >= 0,
			"F72/F173: Bill's policy_preset combo must offer low_latency and balanced presets");

		// Apply Bill's Low latency preset while Bill=queue.Gaming and VP-V=queue.Normal.
		policyPreset->setCurrentIndex(lowLatPresetIdx);
		QCoreApplication::processEvents();

		require(latencySpin->value() == Vpv::QueueDefaults::kStandardDelayMs &&
			latencySpin->text() != QStringLiteral("Off"),
			"F173: applying Low latency to Bill's queue.Gaming must NOT zero VP-V's Target delay while viewing queue.Normal");
		require(lowLatencyCombo->currentData().toString().isEmpty(),
			"F173: applying Low latency to Bill's queue.Gaming must NOT flip queue.Normal's low_latency_path combo");

		saveVpv(dlg);
		{
			ConfigFile reloaded;
			require(reloaded.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh),
				"F173: reload vpv.cfg after Low latency preset");
			std::string val;
			require(reloaded.TryGetString("queue.gaming", "low_latency_path", val) && val == "on",
				"F173: Low latency preset must write low_latency_path: on to [queue.Gaming]");
			require(!reloaded.TryGetString("queue.normal", "low_latency_path", val),
				"F173: Low latency preset must NOT write low_latency_path to [queue.Normal]");
			require(!reloaded.TryGetString("queue.normal", "target_latency_ms", val) || val != "0",
				"F72/F173: [queue.Normal] must keep its standard delay (not zeroed)");
		}

		// Switching VP-V picker to queue.Gaming now shows low_latency_path=on and Target delay "Off" (S1).
		vpvQueuePicker->setCurrentIndex(gamingPickerIdx);
		QCoreApplication::processEvents();
		require(lowLatencyCombo->currentData().toString() == QStringLiteral("on"),
			"F173: queue.Gaming must display low_latency_path=on in VP-V UI");
		require(latencySpin->value() == 0 && latencySpin->text() == QStringLiteral("Off"),
			"S1: queue.Gaming with low_latency_path=on must show Target delay Off");

		// Standard (Balanced) preset on a non-low-latency queue (queue.Normal) must NOT write target_latency_ms: 0.
		billQueues->setCurrentRow(normalRow);
		QCoreApplication::processEvents();
		require(vpvQueuePicker->currentIndex() == normalPickerIdx,
			"F72: VP-V queue picker follows Bill to queue.Normal");
		policyPreset->setCurrentIndex(balancedPresetIdx);
		QCoreApplication::processEvents();
		require(latencySpin->value() == Vpv::QueueDefaults::kStandardDelayMs &&
			latencySpin->text() != QStringLiteral("Off"),
			"F72: Balanced preset on non-low-latency queue.Normal must keep standard delay in UI");
		// Touch an unrelated VP-V setting so vpv.cfg definitely writes if not already dirty, then verify target_latency_ms != 0.
		auto* deband = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.deband_vp"));
		const int debandOn = deband->findData(QStringLiteral("on"));
		require(debandOn >= 0, "F72: deband_vp offers on");
		deband->setCurrentIndex(debandOn);
		QCoreApplication::processEvents();
		saveVpv(dlg);
		{
			ConfigFile reloaded;
			require(reloaded.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh),
				"F72: reload vpv.cfg after Balanced preset");
			std::string val;
			require(!reloaded.TryGetString("queue.normal", "target_latency_ms", val) || val != "0",
				"F72: Balanced/Standard preset on non-low-latency queue must NOT write target_latency_ms: 0");
			require(!reloaded.TryGetString("queue.normal", "low_latency_path", val) || val != "on",
				"F72: Balanced/Standard preset must NOT mark queue.Normal as low_latency_path=on");
		}
		requireVpReads(path);
	}

	// B10 (HideDitherAutoFromPlan / RestoreDitherAuto) + 2A.1 (collectContentGateWarnings / AppendContentGateWarnings).
	void testBatch2aAuditB10DitherAutoAndContentGateWarnings()
	{
		// --- B10 Part 1: Direct HideDitherAutoFromPlan / RestoreDitherAuto with QualityProfileMigration::Build ---
		{
			QualityProfileMigration::Sections baseSections;
			baseSections["vprenderer"]["sdr_target_nits"] = "100";
			baseSections["vprenderer.cinema"]["quality"] = "high";
			baseSections["vprenderer.cinema"]["upscaler"] = "bicubic";
			baseSections["vprenderer.cinema"]["dithering"] = "auto";
			baseSections["vprenderer.scaling.default"]["dithering"] = "auto";
			baseSections["vprenderer.scaling.default"]["upscaler"] = "ewa_lanczos";
			baseSections["vprenderer.scaling.concrete"]["dithering"] = "blue_noise";
			const std::vector<std::string> order = {
				"vprenderer", "vprenderer.cinema", "vprenderer.scaling.default", "vprenderer.scaling.concrete"
			};

			// Negative control (Original pathway): HideDitherAutoFromPlan is a no-op, so Bill's migration rewrites auto -> blue_noise.
			QualityProfileMigration::Sections origSections = baseSections;
			Vpv::HideDitherAutoFromPlan(origSections, /*original=*/true);
			require(origSections["vprenderer.scaling.default"]["dithering"] == "auto" &&
				origSections["vprenderer.cinema"]["dithering"] == "auto",
				"B10 negative control: Original pathway must NOT hide dithering=auto");
			const QualityProfileMigration::Plan origPlan = QualityProfileMigration::Build(origSections, order);
			bool origRewroteDirectToBlueNoise = false;
			for (size_t i = 0; i < origPlan.sets.size(); ++i)
			{
				if (std::get<0>(origPlan.sets[i]) == "vprenderer.scaling.default" &&
					std::get<1>(origPlan.sets[i]) == "dithering" &&
					std::get<2>(origPlan.sets[i]) == "blue_noise")
				{
					origRewroteDirectToBlueNoise = true;
				}
			}
			require(origRewroteDirectToBlueNoise,
				"B10 negative control: without hiding, Bill's QualityProfileMigration rewrites direct [vprenderer.scaling.default] dithering=auto to blue_noise");

			// VP-V pathway: HideDitherAutoFromPlan masks dithering=auto in BOTH direct [vprenderer.scaling.*] and [vprenderer.*]
			// without disturbing concrete values, and RestoreDitherAuto restores AUTO verbatim.
			QualityProfileMigration::Sections vpvSections = baseSections;
			Vpv::HideDitherAutoFromPlan(vpvSections, /*original=*/false);
			require(vpvSections["vprenderer.scaling.default"]["dithering"] == Vpv::DitherAutoMarker(),
				"B10: HideDitherAutoFromPlan must mask dithering=auto in direct [vprenderer.scaling.*]");
			require(vpvSections["vprenderer.cinema"]["dithering"] == Vpv::DitherAutoMarker(),
				"B10: HideDitherAutoFromPlan must mask dithering=auto in [vprenderer.cinema]");
			require(vpvSections["vprenderer.scaling.concrete"]["dithering"] == "blue_noise",
				"B10: HideDitherAutoFromPlan must leave concrete dithering=blue_noise untouched");

			const QualityProfileMigration::Plan vpvPlan = QualityProfileMigration::Build(vpvSections, order);
			bool directRewrittenToBlueNoise = false;
			bool movedPreservedMarker = false;
			for (size_t i = 0; i < vpvPlan.sets.size(); ++i)
			{
				const std::string& sec = std::get<0>(vpvPlan.sets[i]);
				const std::string& key = std::get<1>(vpvPlan.sets[i]);
				const std::string& val = std::get<2>(vpvPlan.sets[i]);
				if (sec == "vprenderer.scaling.default" && key == "dithering" && val == "blue_noise")
					directRewrittenToBlueNoise = true;
				if (key == "dithering" && val == Vpv::DitherAutoMarker())
					movedPreservedMarker = true;
			}
			require(!directRewrittenToBlueNoise,
				"B10: hidden dithering=auto in direct [vprenderer.scaling.default] must NOT be rewritten to blue_noise");
			require(movedPreservedMarker,
				"B10: moved dithering=auto must carry DitherAutoMarker through QualityProfileMigration::Build");
			require(Vpv::RestoreDitherAuto(Vpv::DitherAutoMarker()) == "AUTO",
				"B10: RestoreDitherAuto must restore marker to AUTO");
			require(Vpv::RestoreDitherAuto("blue_noise") == "blue_noise",
				"B10: RestoreDitherAuto must pass concrete values through unchanged");
		}

		// --- B10 Part 2: Live ConfigEditorWindow load preserves direct [vprenderer.scaling.Default] dithering: auto on VP-V pathway ---
		{
			const char* rawCfg =
				"[general]\nrenderer: VP Renderer\n"
				"[vprenderer]\nsdr_target_nits: 100\n"
				"[vprenderer.scaling.Default]\ndithering: auto\n"
				"[vprenderer.scaling.Concrete]\ndithering: blue_noise\n";

			// VP-V pathway: dithering: auto is restored as AUTO (not rewritten to blue_noise); Concrete stays blue_noise.
			{
				QTemporaryDir dir;
				const QString path = WriteRawFixture(dir, rawCfg);
				{
					QFile vf(VpvPath(path));
					require(vf.open(QIODevice::WriteOnly | QIODevice::Truncate), "B10 VP-V fixture: write vpv.cfg");
					vf.write("[vpv]\npipeline_original_pathway: off\n");
				}
				ConfigEditorWindow window(path, 0, true);
				VpvConfigEditorAccess::SelectPage(window, QStringLiteral("Scaling"));
				QCoreApplication::processEvents();
				auto* applyBtn = control<QPushButton>(window, QStringLiteral("applyConfiguration"));
				auto* billsDither = control<QComboBox>(window, QStringLiteral("config.vprenderer.scaling.dithering"));
				auto* scalingProfiles = control<QListWidget>(window, QStringLiteral("config.vprenderer.scaling.profiles"));
				int concreteRow = -1;
				for (int i = 0; i < scalingProfiles->count(); ++i)
				{
					if (scalingProfiles->item(i)->data(Qt::UserRole).toString()
						.compare(QStringLiteral("vprenderer.scaling.Concrete"), Qt::CaseInsensitive) == 0)
					{
						concreteRow = i;
						break;
					}
				}
				require(concreteRow >= 0, "B10 VP-V load: Concrete scaling profile must remain intact");
				scalingProfiles->setCurrentRow(concreteRow);
				QCoreApplication::processEvents();
				require(billsDither->currentData().toString() == QStringLiteral("blue_noise"),
					"B10 VP-V load: sibling [vprenderer.scaling.Concrete] dithering=blue_noise must remain uncorrupted");
				applyBtn->click();
				QCoreApplication::processEvents();
				ConfigEditorCore::ConfigDocument savedVpvHostDoc;
				savedVpvHostDoc.LoadBytes(path.toStdWString(), FileText(path));
				const std::string savedDefDither = savedVpvHostDoc.Get("vprenderer.scaling.Default", "dithering");
				const std::string savedConDither = savedVpvHostDoc.Get("vprenderer.scaling.Concrete", "dithering");
				require(QString::fromStdString(savedDefDither).trimmed().compare(QStringLiteral("AUTO"), Qt::CaseInsensitive) == 0,
					("B10 VP-V load: direct [vprenderer.scaling.Default] dithering=auto must be preserved as AUTO on disk (not rewritten to blue_noise), got: " + savedDefDither).c_str());
				require(savedConDither == "blue_noise",
					"B10 VP-V load: sibling [vprenderer.scaling.Concrete] dithering must stay blue_noise on disk");
			}

			// Original pathway negative control: Bill's migration rewrites dithering: auto -> blue_noise.
			{
				QTemporaryDir dir;
				const QString path = WriteRawFixture(dir, rawCfg);
				{
					QFile vf(VpvPath(path));
					require(vf.open(QIODevice::WriteOnly | QIODevice::Truncate), "B10 Original fixture: write vpv.cfg");
					vf.write("[vpv]\npipeline_original_pathway: on\n");
				}
				ConfigEditorWindow window(path, 0, true);
				VpvConfigEditorAccess::SelectPage(window, QStringLiteral("Scaling"));
				QCoreApplication::processEvents();
				auto* applyBtn = control<QPushButton>(window, QStringLiteral("applyConfiguration"));
				auto* billsDither = control<QComboBox>(window, QStringLiteral("config.vprenderer.scaling.dithering"));
				require(billsDither->currentData().toString() == QStringLiteral("blue_noise"),
					"B10 Original negative control: Original pathway must allow Bill's QualityProfileMigration to rewrite auto -> blue_noise");
				applyBtn->click();
				QCoreApplication::processEvents();
				ConfigEditorCore::ConfigDocument savedOrigHostDoc;
				savedOrigHostDoc.LoadBytes(path.toStdWString(), FileText(path));
				const std::string savedOrigDither = savedOrigHostDoc.Get("vprenderer.scaling.Default", "dithering");
				require(savedOrigDither == "blue_noise",
					("B10 Original negative control: saved [vprenderer.scaling.Default] dithering must be rewritten to blue_noise on Original, got: " + savedOrigDither).c_str());
			}
		}

		// --- 2A.1: collectContentGateWarnings (Config UI load + save) & AppendContentGateWarnings / ReadDisplayProfiles ---
		{
			require(RendererProfileConfig::IsContentClassifierInput("intent_content") &&
				RendererProfileConfig::IsContentClassifierInput("source_class") &&
				RendererProfileConfig::IsContentClassifierInput("dejudder_pulldown") &&
				RendererProfileConfig::IsContentClassifierInput("cadence_class_fixes") &&
				!RendererProfileConfig::IsContentClassifierInput("deband_vp"),
				"2A.1: IsContentClassifierInput must classify exact content classifier inputs");

			// Misconfigured content-gated profile in vpv.cfg -> visible warning on load AND on save.
			{
				QTemporaryDir dir;
				const QString path = WriteRawFixture(dir,
					"[general]\nrenderer: VP Renderer\n"
					"[vprenderer]\nsdr_target_nits: 100\n"
					"[vprenderer.Everyday]\nsdr_target_nits: 110\n"
					"[vprenderer.Films]\nsdr_target_nits: 120\n");
				const QString vpv = VpvPath(path);
				{
					QFile vf(vpv);
					require(vf.open(QIODevice::WriteOnly | QIODevice::Truncate), "2A.1 misconfigured fixture: write vpv.cfg");
					vf.write(
						"[vprenderer.Everyday]\nintent_content: on\n"
						"[vprenderer.Films]\nwhen: $content==\"film\"\nintent_content: off\nsource_class: measured\n");
				}

				// Sidecar profile-rules model check (VP-V content-gated rules live in vpv.cfg; Bill's untouched
				// RendererProfileConfig::Read rejects $content / intent_content, so VP-V checks vpv.cfg via
				// ReadDisplayProfiles and collectContentGateWarnings).
				ConfigFile vpvCfg;
				require(vpvCfg.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "2A.1: load misconfigured vpv.cfg");
				{
					RendererProfileConfig::Model billRejectedModel;
					std::string billRejectedErr;
					require(!RendererProfileConfig::Read(vpvCfg, billRejectedModel, billRejectedErr),
						"2A.1 Bill-purity check: untouched Bill RendererProfileConfig::Read must reject $content / intent_content");
				}
				Vpv::ProfileRules::Model rulesModel;
				std::string rulesErr;
				require(Vpv::ProfileRules::ReadDisplayProfiles(vpvCfg, rulesModel, rulesErr),
					("2A.1: ReadDisplayProfiles failed: " + rulesErr).c_str());
				bool sawIntentWarning = false;
				bool sawSourceClassWarning = false;
				for (size_t i = 0; i < rulesModel.warnings.size(); ++i)
				{
					if (rulesModel.warnings[i].find("intent_content is ignored") != std::string::npos)
						sawIntentWarning = true;
					if (rulesModel.warnings[i].find("source_class is ignored") != std::string::npos)
						sawSourceClassWarning = true;
				}
				require(sawIntentWarning && sawSourceClassWarning && rulesModel.warnings.size() == 2,
					"2A.1: ReadDisplayProfiles must emit exactly 2 warnings for content-gated [vprenderer.Films] only");

				// Config UI check: collectContentGateWarnings surfaces warning on load and save.
				ConfigEditorWindow window(path, 0, true);
				QDialog& dlg = openVpv(window);
				QCoreApplication::processEvents();
				auto* vpvStatus = control<QLabel>(dlg, QStringLiteral("vpv.configurationStatus"));
				require(vpvStatus->text().contains(QStringLiteral("Content-gate warning:")) &&
					vpvStatus->text().contains(QStringLiteral("vprenderer.Films")) &&
					vpvStatus->text().contains(QStringLiteral("intent_content is ignored")) &&
					vpvStatus->text().contains(QStringLiteral("source_class is ignored")) &&
					!vpvStatus->text().contains(QStringLiteral("Everyday")),
					("2A.1: load must surface content-gate warnings for Films only, got: " + S(vpvStatus->text())).c_str());

				auto* deband = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.deband_vp"));
				const int onIdx = deband->findData(QStringLiteral("on"));
				require(onIdx >= 0, "2A.1: deband_vp offers on");
				deband->setCurrentIndex(onIdx);
				QCoreApplication::processEvents();
				QString saveStatus;
				require(VpvConfigEditorAccess::SaveVpvDialog(dlg, &saveStatus),
					("2A.1: SaveVpvDialog failed: " + S(saveStatus)).c_str());
				require(saveStatus.contains(QStringLiteral("Warning:")) &&
					saveStatus.contains(QStringLiteral("intent_content is ignored")) &&
					saveStatus.contains(QStringLiteral("source_class is ignored")) &&
					vpvStatus->text().contains(QStringLiteral("intent_content is ignored")) &&
					vpvStatus->property("statusError").toBool(),
					("2A.1: save must visibly report content-gate warning, got: " + S(saveStatus)).c_str());
			}

			// Clean config negative control: stays silent on load, save, ReadDisplayProfiles, and AppendContentGateWarnings.
			{
				QTemporaryDir dir;
				const QString path = WriteRawFixture(dir,
					"[general]\nrenderer: VP Renderer\n"
					"[vprenderer]\nsdr_target_nits: 100\n"
					"[vprenderer.Everyday]\nsdr_target_nits: 110\n"
					"[vprenderer.Films]\nsdr_target_nits: 120\n");
				const QString vpv = VpvPath(path);
				{
					QFile vf(vpv);
					require(vf.open(QIODevice::WriteOnly | QIODevice::Truncate), "2A.1 clean fixture: write vpv.cfg");
					vf.write(
						"[vprenderer.Everyday]\nintent_content: on\n"
						"[vprenderer.Films]\nwhen: $content==\"film\"\ndeband_vp: off\n");
				}
				ConfigFile vpvCfg;
				require(vpvCfg.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "2A.1 clean: load vpv.cfg");
				Vpv::ProfileRules::Model rulesModel;
				std::string rulesErr;
				require(Vpv::ProfileRules::ReadDisplayProfiles(vpvCfg, rulesModel, rulesErr) && rulesModel.warnings.empty(),
					"2A.1 clean: ReadDisplayProfiles must stay silent for clean config");

				ConfigFile hostCfg;
				require(hostCfg.Load(path.toStdString(), ConfigFile::ReadPolicy::Fresh), "2A.1 clean: load host cfg");
				RendererProfileConfig::Model billModel;
				std::string billErr;
				require(RendererProfileConfig::Read(hostCfg, billModel, billErr),
					("2A.1 clean: RendererProfileConfig::Read failed: " + billErr).c_str());
				const size_t beforeWarnings = billModel.warnings.size();
				RendererProfileConfig::AppendContentGateWarnings(billModel);
				require(billModel.warnings.size() == beforeWarnings,
					"2A.1 clean: AppendContentGateWarnings must stay silent for clean config");

				ConfigEditorWindow window(path, 0, true);
				QDialog& dlg = openVpv(window);
				QCoreApplication::processEvents();
				auto* vpvStatus = control<QLabel>(dlg, QStringLiteral("vpv.configurationStatus"));
				require(!vpvStatus->text().contains(QStringLiteral("Content-gate warning")) &&
					!vpvStatus->text().contains(QStringLiteral("is ignored")),
					("2A.1 clean: load must stay silent, got: " + S(vpvStatus->text())).c_str());

				auto* deband = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.deband_vp"));
				const int onIdx = deband->findData(QStringLiteral("on"));
				require(onIdx >= 0, "2A.1 clean: deband_vp offers on");
				deband->setCurrentIndex(onIdx);
				QCoreApplication::processEvents();
				QString saveStatus;
				require(VpvConfigEditorAccess::SaveVpvDialog(dlg, &saveStatus),
					("2A.1 clean: SaveVpvDialog failed: " + S(saveStatus)).c_str());
				require(!saveStatus.contains(QStringLiteral("Warning:")) &&
					!saveStatus.contains(QStringLiteral("is ignored")) &&
					!vpvStatus->property("statusError").toBool(),
					("2A.1 clean: save must stay silent, got: " + S(saveStatus)).c_str());
			}
		}
	}

	// 2A.10: CT-02 greyed Bill controls with VP-V Settings pointer (re-enabled on Original) + CT-26 5 VP-V-only shortcuts card.
	void testBatch2aAuditGreyedBillPointerAndVpvShortcuts()
	{
		QTemporaryDir dir;
		const QString path = WriteRawFixture(dir,
			"[general]\nrenderer: VP Renderer\n"
			"[vprenderer]\nsdr_target_nits: 100\n"
			"[vprenderer.scaling.Default]\nchroma_upscaler: lanczos\ndithering: white_noise\n");
		const QString vpv = VpvPath(path);
		{
			QFile vf(vpv);
			require(vf.open(QIODevice::WriteOnly | QIODevice::Truncate), "2A.10 fixture: write vpv.cfg");
			vf.write("[vpv]\npipeline_original_pathway: off\n");
		}
		const std::string hostBefore = FileText(path);

		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		QCoreApplication::processEvents();
		VpvConfigEditorAccess::RefreshPathway(window);
		QCoreApplication::processEvents();

		// --- CT-02: Bill's lanczos chroma_upscaler and white_noise dithering are visibly disabled/styled
		// with a clear pointer to VP-V Settings on the VP-V pathway, and re-enabled on Original pathway. ---
		auto* billsChroma = control<QComboBox>(window, QStringLiteral("config.vprenderer.scaling.chroma_upscaler"));
		auto* billsDither = control<QComboBox>(window, QStringLiteral("config.vprenderer.scaling.dithering"));
		require(billsChroma->currentData().toString() == QStringLiteral("lanczos"),
			"CT-02: Bill chroma_upscaler value must stay lanczos (unmutated)");
		require(billsDither->currentData().toString() == QStringLiteral("white_noise"),
			"CT-02: Bill dithering value must stay white_noise (unmutated)");
		require(!billsChroma->isEnabled() &&
			billsChroma->property("vpvF106Grey").toBool() &&
			billsChroma->property("derivedSetting").toBool(),
			"CT-02: Bill's overridden chroma_upscaler must be visibly disabled/styled on VP-V pathway");
		require(billsChroma->toolTip().contains(QStringLiteral("VP-V Settings")) &&
			billsChroma->toolTip().contains(QStringLiteral("Scaling")),
			("CT-02: Bill's overridden chroma_upscaler tooltip must point to VP-V Settings > Scaling, got: " +
				S(billsChroma->toolTip())).c_str());
		require(!billsDither->isEnabled() &&
			billsDither->property("vpvF106Grey").toBool() &&
			billsDither->property("derivedSetting").toBool(),
			"CT-02: Bill's overridden dithering must be visibly disabled/styled on VP-V pathway");
		require(billsDither->toolTip().contains(QStringLiteral("VP-V Settings")) &&
			billsDither->toolTip().contains(QStringLiteral("Output")),
			("CT-02: Bill's overridden dithering tooltip must point to VP-V Settings > Output, got: " +
				S(billsDither->toolTip())).c_str());

		// Switching to Original pathway re-enables Bill's controls and removes the override pointer.
		auto* pathway = control<QComboBox>(dlg, Vpv::ObjectName("pathway"));
		pathway->setCurrentIndex(1);
		QCoreApplication::processEvents();
		require(billsChroma->isEnabled() &&
			!billsChroma->property("vpvF106Grey").toBool() &&
			!billsChroma->property("derivedSetting").toBool() &&
			!billsChroma->toolTip().contains(QStringLiteral("VP-V override (F106)")),
			"CT-02: switching to Original pathway must re-enable Bill's chroma_upscaler and clear F106 pointer");
		require(billsDither->isEnabled() &&
			!billsDither->property("vpvF106Grey").toBool() &&
			!billsDither->property("derivedSetting").toBool() &&
			!billsDither->toolTip().contains(QStringLiteral("VP-V override (F106)")),
			"CT-02: switching to Original pathway must re-enable Bill's dithering and clear F106 pointer");

		// Switching back to VP-V pathway re-applies greying + pointer.
		pathway->setCurrentIndex(0);
		QCoreApplication::processEvents();
		require(!billsChroma->isEnabled() && billsChroma->property("vpvF106Grey").toBool() &&
			!billsDither->isEnabled() && billsDither->property("vpvF106Grey").toBool(),
			"CT-02: switching back to VP-V pathway must re-disable Bill's overridden chroma/dither controls");

		// --- CT-26: 5 VP-V-only shortcuts card surfaced in System tab and round-tripping strictly to vpv.cfg. ---
		auto* section = control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("section")));
		auto* shortcutsCard = control<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("system.card.vpv_shortcuts")));
		require(section->isAncestorOf(shortcutsCard),
			"CT-26: VP-V Keyboard Shortcuts card must live inside the VP-V section");
		bool foundCardHeading = false;
		const QList<QLabel*> cardLabels = shortcutsCard->findChildren<QLabel*>();
		for (int i = 0; i < cardLabels.size(); ++i)
		{
			if (cardLabels[i]->text().contains(QStringLiteral("VP-V Keyboard Shortcuts")))
			{
				foundCardHeading = true;
				break;
			}
		}
		require(foundCardHeading, "CT-26: VP-V Keyboard Shortcuts card must display its heading");

		const char* const kVpvShortcutKeys[5] = {
			"room_lights",
			"state_report",
			"raw_capture",
			"dv_compare_capture",
			"toggle_activity_toast"
		};
		for (int i = 0; i < 5; ++i)
		{
			const QString key = QString::fromLatin1(kVpvShortcutKeys[i]);
			auto* edit = control<QLineEdit>(dlg, QStringLiteral("config.shortcuts.") + key);
			auto* reset = control<QToolButton>(dlg, QStringLiteral("config.shortcuts.") + key + QStringLiteral(".reset"));
			require(shortcutsCard->isAncestorOf(edit) && shortcutsCard->isAncestorOf(reset),
				("CT-26: shortcut control and reset button must sit inside vpv.system.card.vpv_shortcuts: " + S(key)).c_str());
			require(edit->toolTip().contains(QStringLiteral("vpv.cfg [shortcuts] ") + key),
				("CT-26: shortcut tooltip must name vpv.cfg [shortcuts] key: " + S(key)).c_str());
		}

		// Round-trip edit + save + reset all 5 VP-V shortcuts strictly in vpv.cfg (Bill's VideoProcessor.cfg untouched).
		const char* const kTestChords[5] = {
			"Ctrl+Alt+L",
			"Ctrl+Alt+J",
			"Ctrl+Alt+K",
			"Ctrl+Alt+M",
			"Ctrl+Alt+N"
		};
		for (int i = 0; i < 5; ++i)
		{
			const std::string keyStd(kVpvShortcutKeys[i]);
			const QString key = QString::fromLatin1(kVpvShortcutKeys[i]);
			const std::string chordStd(kTestChords[i]);
			const QString chord = QString::fromLatin1(kTestChords[i]);
			auto* edit = control<QLineEdit>(dlg, QStringLiteral("config.shortcuts.") + key);
			auto* reset = control<QToolButton>(dlg, QStringLiteral("config.shortcuts.") + key + QStringLiteral(".reset"));
			require(!reset->isEnabled(),
				("CT-26: unset shortcut reset button must start disabled: " + keyStd).c_str());
			edit->setText(chord);
			QCoreApplication::processEvents();
			require(reset->isEnabled(),
				("CT-26: editing shortcut must enable its reset button: " + keyStd).c_str());
			saveVpv(dlg);
			require(FileText(path) == hostBefore,
				("CT-26: saving VP-V shortcut must leave Bill's VideoProcessor.cfg untouched: " + keyStd).c_str());
			{
				ConfigFile reloaded;
				std::string val;
				require(reloaded.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh) &&
					reloaded.TryGetString("shortcuts", keyStd, val) && val == chordStd,
					("CT-26: shortcut must persist in vpv.cfg [shortcuts]: " + keyStd).c_str());
			}
			reset->click();
			QCoreApplication::processEvents();
			require(!reset->isEnabled() && edit->text().isEmpty(),
				("CT-26: clicking reset must clear shortcut override: " + keyStd).c_str());
			saveVpv(dlg);
			require(FileText(path) == hostBefore,
				("CT-26: resetting VP-V shortcut must leave Bill's VideoProcessor.cfg untouched: " + keyStd).c_str());
			{
				ConfigFile reloaded;
				std::string val;
				require(reloaded.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh) &&
					!reloaded.TryGetString("shortcuts", keyStd, val),
					("CT-26: resetting shortcut must remove it from vpv.cfg [shortcuts]: " + keyStd).c_str());
			}
		}
		requireVpReads(path);
	}

	// F47 failed pre-overwrite backup aborts save without overwriting disk + S9 (F46 vpv.cfg rename save error surfaced visibly).
	void testBatch2aAuditFailedBackupAndRenameError()
	{
		struct ScopedWin32Handle
		{
			HANDLE h;
			ScopedWin32Handle() : h(INVALID_HANDLE_VALUE) {}
			~ScopedWin32Handle() { reset(); }
			void reset()
			{
				if (h != INVALID_HANDLE_VALUE)
				{
					CloseHandle(h);
					h = INVALID_HANDLE_VALUE;
				}
			}
			bool valid() const { return h != INVALID_HANDLE_VALUE; }
		};
		struct OverwritePromptGuard
		{
			~OverwritePromptGuard() { VpvConfigEditorAccess::SetHostOverwritePromptForTesting(nullptr); }
		} promptGuard;

		// --- F47: failed pre-overwrite backup on vpv.cfg aborts save cleanly without overwriting disk. ---
		{
			QTemporaryDir dir;
			const QString path = WriteRawFixture(dir,
				"[general]\nrenderer: VP Renderer\n"
				"[vprenderer]\nsdr_target_nits: 100\n");
			const QString vpv = VpvPath(path);
			{
				QFile vf(vpv);
				require(vf.open(QIODevice::WriteOnly | QIODevice::Truncate), "F47 abort fixture: create vpv.cfg");
				vf.write("[vpv]\npipeline_original_pathway: off\n");
			}

			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QCoreApplication::processEvents();

			auto* deband = control<QComboBox>(dlg, QStringLiteral("config.vprenderer.deband_vp"));
			const int onIdx = deband->findData(QStringLiteral("on"));
			require(onIdx >= 0, "F47 abort: deband_vp offers on");
			deband->setCurrentIndex(onIdx);
			QCoreApplication::processEvents();

			// Externally modify vpv.cfg after load so saveChanges requires a pre-overwrite backup.
			const std::string extVpv = "[vpv]\npipeline_original_pathway: off\n# external f47 keep intact\n";
			{
				QFile ext(vpv);
				require(ext.open(QIODevice::WriteOnly | QIODevice::Truncate), "F47 abort: write external vpv.cfg");
				ext.write(extVpv.c_str(), static_cast<qint64>(extVpv.size()));
			}

			struct PromptsPropGuard
			{
				QPointer<QDialog> dlgPtr;
				~PromptsPropGuard()
				{
					if (dlgPtr) dlgPtr->setProperty("vpvPromptsForTesting", false);
				}
			} promptsGuard{ QPointer<QDialog>(&dlg) };
			dlg.setProperty("vpvPromptsForTesting", true);

			// Once sidecarChangedOnDisk() returns true and the overwrite prompt opens, lock vpv.cfg exclusively
			// (dwShareMode=0) so QFile::copy(backupPath) fails deterministically, then click Overwrite.
			ScopedWin32Handle lockHandle;
			bool promptAnswered = false;
			QTimer modalTimer;
			modalTimer.setInterval(1);
			QObject::connect(&modalTimer, &QTimer::timeout, &dlg, [&]()
			{
				const QWidgetList tops = QApplication::topLevelWidgets();
				for (int i = 0; i < tops.size(); ++i)
				{
					QMessageBox* box = qobject_cast<QMessageBox*>(tops[i]);
					if (!box || !box->isVisible() || box->parentWidget() != &dlg) continue;
					if (box->windowTitle() != QStringLiteral("vpv.cfg changed on disk") ||
						!box->text().contains(QStringLiteral("vpv.cfg changed outside Config")))
					{
						continue;
					}
					lockHandle.h = CreateFileW(
						vpv.toStdWString().c_str(),
						GENERIC_READ,
						0,
						nullptr,
						OPEN_EXISTING,
						FILE_ATTRIBUTE_NORMAL,
						nullptr);
					promptAnswered = true;
					QAbstractButton* overwriteBtn = box->button(QMessageBox::Save);
					if (overwriteBtn)
						overwriteBtn->click();
					else
						box->done(QMessageBox::Save);
					modalTimer.stop();
					return;
				}
			});
			modalTimer.start();

			QString status;
			const bool saved = VpvConfigEditorAccess::SaveVpvDialog(dlg, &status);
			modalTimer.stop();
			const bool lockWasAcquired = lockHandle.valid();
			lockHandle.reset();
			dlg.setProperty("vpvPromptsForTesting", false);

			require(promptAnswered && lockWasAcquired,
				"F47 abort: overwrite prompt must have opened and exclusive file lock acquired");
			require(!saved,
				"F47 abort: SaveVpvDialog must return false when pre-overwrite backup fails");
			require(status.contains(QStringLiteral("Save aborted: pre-overwrite backup failed")),
				("F47 abort: status must report backup failure, got: " + S(status)).c_str());
			auto* vpvStatus = control<QLabel>(dlg, QStringLiteral("vpv.configurationStatus"));
			require(vpvStatus->text().contains(QStringLiteral("Save aborted: pre-overwrite backup failed")) &&
				vpvStatus->property("statusError").toBool(),
				("F47 abort: dialog status label must visibly report backup failure, got: " + S(vpvStatus->text())).c_str());
			require(FileText(vpv) == extVpv,
				"F47 abort: on-disk vpv.cfg must NOT be overwritten when backup creation fails");

			// Positive control: once the lock is released, saving succeeds and creates the backup.
			QString okStatus;
			require(VpvConfigEditorAccess::SaveVpvDialog(dlg, &okStatus),
				("F47 abort positive control: SaveVpvDialog must succeed once backup path is unlocked: " + S(okStatus)).c_str());
			const QStringList backups = QDir(dir.path()).entryList(
				QStringList() << QStringLiteral("vpv.cfg.before-overwrite.*.bak"), QDir::Files);
			require(!backups.isEmpty(),
				"F47 abort positive control: successful save after unlock must create pre-overwrite backup");
			ConfigFile reloaded;
			std::string val;
			require(reloaded.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh) &&
				reloaded.TryGetString(DefaultProfile(path), "deband_vp", val) && val == "on",
				"F47 abort positive control: saved vpv.cfg must contain deband_vp=on");
		}

		// --- F48 host failed pre-overwrite backup aborts VideoProcessor.cfg save without overwriting disk. ---
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir,
				"[general]\nfullscreen: false\n"
				"[vprenderer]\nsdr_target_nits: 100\n");
			ConfigEditorWindow window(path, 0, true);
			QCoreApplication::processEvents();
			auto* statusLabel = control<QLabel>(window, QStringLiteral("configurationStatus"));
			auto* applyBtn = control<QPushButton>(window, QStringLiteral("applyConfiguration"));
			auto* debandStrength = control<QComboBox>(window, QStringLiteral("config.vprenderer.scaling.deband_strength"));
			const int lightIdx = debandStrength->findData(QStringLiteral("light"));
			require(lightIdx >= 0, "F48 abort: deband_strength offers light");
			debandStrength->setCurrentIndex(lightIdx);
			QCoreApplication::processEvents();

			const std::string extHost = FileText(path) + "\n# external f48 keep intact\n";
			{
				QFile f(path);
				require(f.open(QIODevice::WriteOnly | QIODevice::Truncate), "F48 abort: write external host cfg");
				f.write(extHost.c_str(), static_cast<qint64>(extHost.size()));
			}

			ScopedWin32Handle hostLock;
			VpvConfigEditorAccess::SetHostOverwritePromptForTesting(
				[&hostLock, &path](ConfigEditorWindow&, const QString&, bool exists) {
					require(exists, "F48 abort: host fileExists must be true");
					hostLock.h = CreateFileW(
						path.toStdWString().c_str(),
						GENERIC_READ,
						0,
						nullptr,
						OPEN_EXISTING,
						FILE_ATTRIBUTE_NORMAL,
						nullptr);
					return VpvConfigEditorAccess::HostOverwriteChoice::Overwrite;
				});
			applyBtn->click();
			QCoreApplication::processEvents();
			const bool hostLockAcquired = hostLock.valid();
			hostLock.reset();
			VpvConfigEditorAccess::SetHostOverwritePromptForTesting(nullptr);

			require(hostLockAcquired, "F48 abort: exclusive lock on VideoProcessor.cfg must be acquired");
			require(statusLabel->text().contains(QStringLiteral("Save aborted: pre-overwrite backup failed")),
				("F48 abort: host status must report backup failure, got: " + S(statusLabel->text())).c_str());
			require(FileText(path) == extHost,
				"F48 abort: on-disk VideoProcessor.cfg must NOT be overwritten when backup fails");
		}

		// --- S9 (F46): unreadable / unwritable vpv.cfg during host Save surfaces error visibly in Config status & VP-V dialog. ---
		const DWORD shareModes[2] = { 0u, FILE_SHARE_READ };
		const char* const expectedFragments[2] = {
			"vpv.cfg could not be read to apply the profile rename",
			"vpv.cfg failed to save the profile rename"
		};
		const char* const newNames[2] = { "LockedReadCinema", "LockedWriteCinema" };
		for (int modeIdx = 0; modeIdx < 2; ++modeIdx)
		{
			QTemporaryDir dir;
			const QString path = WriteRawFixture(dir,
				"[general]\nfullscreen: false\n"
				"[vprenderer]\nsdr_target_nits: 100\n"
				"[vprenderer.Cinema]\nsdr_target_nits: 120\n");
			const QString vpv = VpvPath(path);
			{
				QFile vf(vpv);
				require(vf.open(QIODevice::WriteOnly | QIODevice::Truncate), "S9 fixture: create vpv.cfg");
				vf.write("[vprenderer.Cinema]\ndeband_vp: on\n");
			}
			const std::string vpvBefore = FileText(vpv);

			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QCoreApplication::processEvents();

			auto* hostProfiles = control<QListWidget>(window, QStringLiteral("config.vprenderer.profiles"));
			int cinemaRow = -1;
			for (int i = 0; i < hostProfiles->count(); ++i)
			{
				if (hostProfiles->item(i)->data(Qt::UserRole).toString()
					.compare(QStringLiteral("vprenderer.Cinema"), Qt::CaseInsensitive) == 0)
				{
					cinemaRow = i;
					break;
				}
			}
			require(cinemaRow >= 0, "S9: host profile list must contain vprenderer.Cinema");
			hostProfiles->setCurrentRow(cinemaRow);
			QCoreApplication::processEvents();

			auto* nameEdit = control<QLineEdit>(window, QStringLiteral("config.vprenderer.name"));
			nameEdit->setText(QString::fromLatin1(newNames[modeIdx]));
			emit nameEdit->editingFinished();
			QCoreApplication::processEvents();

			auto* applyBtn = control<QPushButton>(window, QStringLiteral("applyConfiguration"));
			require(applyBtn->isEnabled(), "S9: renaming Bill profile must enable Apply");

			ScopedWin32Handle vpvLock;
			vpvLock.h = CreateFileW(
				vpv.toStdWString().c_str(),
				GENERIC_READ,
				shareModes[modeIdx],
				nullptr,
				OPEN_EXISTING,
				FILE_ATTRIBUTE_NORMAL,
				nullptr);
			require(vpvLock.valid(), "S9: failed to lock vpv.cfg for error injection");

			applyBtn->click();
			QCoreApplication::processEvents();
			vpvLock.reset();

			const QString expected = QString::fromLatin1(expectedFragments[modeIdx]);
			auto* hostStatus = control<QLabel>(window, QStringLiteral("configurationStatus"));
			auto* vpvStatus = control<QLabel>(dlg, QStringLiteral("vpv.configurationStatus"));
			require(hostStatus->text().contains(expected),
				("S9: host Config status line must visibly report vpv.cfg rename failure, got: " + S(hostStatus->text())).c_str());
			require(hostStatus->styleSheet().contains(QStringLiteral("#ff8d86")),
				"S9: host Config status line must be styled as an error");
			require(vpvStatus->text().contains(expected) && vpvStatus->property("statusError").toBool(),
				("S9: VP-V dialog status line must visibly report vpv.cfg rename failure, got: " + S(vpvStatus->text())).c_str());
			require(FileText(vpv) == vpvBefore,
				"S9: locked vpv.cfg must remain intact when rename commit fails");
		}
	}

	// HIGH #4: Real Qt Config Save test on a mixed unsplit VideoProcessor.cfg.
	// Opens ConfigEditorWindow, changes one Bill value, saves (exercising real .vpconfig-validate.tmp validation),
	// verifies VP-V keys stay intact on disk, and verifies a bad VP-V value is refused by name.
	void testMixedUnsplitHostConfigSavePreservesVpvKeysAndRefusesBadValue()
	{
		Vpv::RegisterConfigProviders();
		VpvTest::ScopedVpvOffscreenFont fontGuard;

		// 1. Valid mixed unsplit VideoProcessor.cfg: edit one Bill key and Save succeeds while keeping VP-V keys intact.
		{
			QTemporaryDir dir;
			const QString path = WriteRawFixture(dir,
				"[general]\n"
				"renderer: VP Renderer\n"
				"[queue.Normal]\n"
				"target_frames: 4\n"
				"[vpv]\n"
				"pipeline_original_pathway: off\n"
				"[vprenderer.Main]\n"
				"quality: high\n"
				"dejudder_strength: 0.35\n");

			ConfigEditorWindow window(path, 0, true);
			QCoreApplication::processEvents();
			VpvConfigEditorAccess::SelectPage(window, QStringLiteral("Queue"));
			QCoreApplication::processEvents();

			auto* billQueueSize = control<QSpinBox>(window, QStringLiteral("config.queue.queue_size"));
			billQueueSize->setValue(16);
			QCoreApplication::processEvents();

			auto* applyBtn = control<QPushButton>(window, QStringLiteral("applyConfiguration"));
			require(applyBtn->isEnabled(), "Mixed unsplit Save: editing Bill queue_size must enable Apply");
			applyBtn->click();
			QCoreApplication::processEvents();

			auto* statusLabel = control<QLabel>(window, QStringLiteral("configurationStatus"));
			require(!statusLabel->styleSheet().contains(QStringLiteral("#ff8d86")),
				("Mixed unsplit Save: valid mixed Save must succeed without error status, got: " + S(statusLabel->text())).c_str());

			const std::string savedText = FileText(path);
			require(savedText.find("queue_size: 16") != std::string::npos || savedText.find("queue_size:16") != std::string::npos,
				("Mixed unsplit Save: changed Bill key queue_size=16 missing on disk:\n" + savedText).c_str());
			require(savedText.find("dejudder_strength") != std::string::npos && savedText.find("0.35") != std::string::npos,
				("Mixed unsplit Save: VP-V key dejudder_strength=0.35 must remain intact on disk:\n" + savedText).c_str());
			require(savedText.find("pipeline_original_pathway") != std::string::npos,
				("Mixed unsplit Save: [vpv] key pipeline_original_pathway must remain intact on disk:\n" + savedText).c_str());
		}

		// 2. Negative control: bad VP-V value in mixed unsplit VideoProcessor.cfg is refused by name during Save.
		{
			QTemporaryDir dir;
			const QString path = WriteRawFixture(dir,
				"[general]\n"
				"renderer: VP Renderer\n"
				"[queue.Normal]\n"
				"target_frames: 4\n"
				"[vprenderer.Main]\n"
				"quality: high\n"
				"dejudder_strength: not_a_number\n");
			const std::string before = FileText(path);

			ConfigEditorWindow window(path, 0, true);
			QCoreApplication::processEvents();
			VpvConfigEditorAccess::SelectPage(window, QStringLiteral("Queue"));
			QCoreApplication::processEvents();

			auto* billQueueSize = control<QSpinBox>(window, QStringLiteral("config.queue.queue_size"));
			billQueueSize->setValue(16);
			QCoreApplication::processEvents();

			auto* applyBtn = control<QPushButton>(window, QStringLiteral("applyConfiguration"));
			require(applyBtn->isEnabled(), "Mixed unsplit bad Save: editing Bill queue_size must enable Apply");
			applyBtn->click();
			QCoreApplication::processEvents();

			auto* statusLabel = control<QLabel>(window, QStringLiteral("configurationStatus"));
			require(statusLabel->styleSheet().contains(QStringLiteral("#ff8d86")),
				("Mixed unsplit bad Save: invalid VP-V value must fail Save visibly, got: " + S(statusLabel->text())).c_str());
			require(statusLabel->text().contains(QStringLiteral("dejudder_strength")),
				("Mixed unsplit bad Save: error status must name dejudder_strength, got: " + S(statusLabel->text())).c_str());
			require(FileText(path) == before,
				"Mixed unsplit bad Save: rejected Save must leave on-disk VideoProcessor.cfg untouched");
		}
	}

	// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2/s9) Step 5 UI verification:
	//   - missing camera_model -> checked (default ON), warning hidden
	//   - present-but-empty `camera_model =` -> checked (default ON), warning VISIBLE mentioning "(empty)"
	//   - invalid `camera_model = sideways` -> checked (default ON), warning VISIBLE mentioning "sideways"
	//   - explicit `camera_model = off` -> unchecked, warning hidden
	//   - Original pathway -> unchecked & greyed, warning hidden even when stored value is empty/invalid
	void testSceneCameraModelPresentEmptyAndInvalidWarning()
	{
		Vpv::RegisterConfigProviders();
		struct Case { const char* name; const char* vpvText; bool expectChecked; bool expectWarn; const char* warnNeedle; };
		const Case cases[] = {
			{ "missing", "[vpv]\npipeline_original_pathway: off\n", true, false, "" },
			{ "present-empty", "[vpv]\npipeline_original_pathway: off\n[vpv.camera]\ncamera_model =\n", true, true, "(empty)" },
			{ "invalid-token", "[vpv]\npipeline_original_pathway: off\n[vpv.camera]\ncamera_model = sideways\n", true, true, "sideways" },
			{ "explicit-off", "[vpv]\npipeline_original_pathway: off\n[vpv.camera]\ncamera_model = off\n", false, false, "" },
			{ "explicit-on", "[vpv]\npipeline_original_pathway: off\n[vpv.camera]\ncamera_model = on\n", true, false, "" },
			{ "original-empty", "[vpv]\npipeline_original_pathway: on\n[vpv.camera]\ncamera_model =\n", false, false, "" },
		};
		for (const Case& c : cases)
		{
			QTemporaryDir dir;
			const QString path = WriteFixture(dir, "[general]\nfullscreen: false\n[vprenderer]\nvector_demand: on\n");
			{
				QFile vf(VpvPath(path));
				require(vf.open(QIODevice::WriteOnly | QIODevice::Truncate), "write camera_model case vpv.cfg");
				vf.write(c.vpvText);
			}
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QCoreApplication::processEvents();
			auto* model = control<QCheckBox>(dlg, Vpv::ObjectName("camera.camera_model"));
			auto* warn = control<QLabel>(dlg, Vpv::ObjectName("camera.camera_link_warning"));
			require(model->isChecked() == c.expectChecked,
				(std::string("camera_model checked mismatch for case: ") + c.name).c_str());
			require(!warn->isHidden() == c.expectWarn,
				(std::string("camera_link_warning visibility mismatch for case: ") + c.name).c_str());
			if (c.expectWarn)
			{
				require(warn->text().contains(QString::fromLatin1(c.warnNeedle)) &&
					warn->text().contains(QStringLiteral("default on"), Qt::CaseInsensitive),
					(std::string("camera_link_warning text mismatch for case ") + c.name + ": " + S(warn->text())).c_str());
			}
		}
	}
}

int RunVpvConfigTests(const std::function<int(const char*, const std::function<void()>&)>& run,
	const std::function<void(bool, const char*)>& requireHelper, const std::function<void(ConfigEditorWindow&)>& saveHelper)
{
	g_require = requireHelper;
	g_save = saveHelper;
	int failures = 0;
	failures += run("VP-V: tier table covers every slot", testTableCoversEverySlot);
    failures += run("de-judder box presets and mask", testDejudderBoxPresetsAndMask);
	failures += run("VP-V: Admission CostMark and static GPU budget model (T-A2)", testCostMarksAndGpuBudgetModel);
	failures += run("VP-V: delay budget recommended and constant", testDelayBudget);
	failures += run("VP-V: promoted Main controls save keys and read back (T-A2)", testPromotedMainControlsSaveAndReadBack);
	failures += run("VP-V: managed controls and Original pathway", testManagedControlsAndOriginalPathway);
	failures += run("VP-V: unbuilt slots and toggles", testUnbuiltSlotsAndToggles);
	failures += run("VP-V: expert pipeline keys validated and stored", testExpertPipelineKeys);
	failures += run("VP-V: coverage audit toggles, pointers and retirement marks", testCoverageAuditAdditions);
	failures += run("VP-V: organisation cards, raw group, picker and reload", testOrganisation);
	failures += run("VP-V: placement table is one table (Motion keys on Motion cards)", testPlacementTable);
	failures += run("VP-V: masters, derived settings, one control per key, fits the window", testMastersAndFit);
	failures += run("VP-V: logic audit fixes", testLogicAuditFixes);
	failures += run("VP-V: Set by wording and order", testSetByWording);
	failures += run("VP-V: every setting says where its value comes from (Set by)", testSetByOnThePage);
	failures += run("VP-V: source_geometry_detect shows Set by the Original pathway", testSourceGeometryDetectRowShowsSetByOriginal);
	failures += run("VP-V: Dynamic Drive main page contents and greyed reasons", testDynamicDriveMainPage);
	failures += run("VP-V: zero tier sliders and Original pathway greyed reasons (T-A2)", testZeroTierSlidersAndOriginalGreyedReasons);
	failures += run("VP-V: Overview GPU budget bar live updates, migration note, and CostMarks (T-A2)", testOverviewGpuBudgetBarLiveUpdatesAndCostMarks);
	failures += run("VP-V: retirement Approve and Keep are recorded without hiding", testRetirementDecisions);
	failures += run("VP-V: Camera model group writes the keys VP reads", testCameraModelControlsReachVp);
	failures += run("VP-V: both-pathway cards leave Bill's pages", testBothPathwayCardsLeaveBillsPages);
	failures += run("VP-V: global_actions default follows the pathway", testGlobalActionsDefaultFollowsThePathway);
	failures += run("VP-V: General page VP rows on the VP-V page (GEM-060/222)", testGeneralPageRowsOnTheVpvPage);
	failures += run("VP-V: P-LOST A14 Magewell recovery card inactive, key kept, status line", testA14MagewellRecoveryInactiveCardAndStatus);
	failures += run("VP-V: Bill's Chroma upscaler and VP-V's list", testChromaBillsControlAndVpvList);
	failures += run("VP-V: Bill's Dithering stays his, VP-V's list shows the value", testBillsDitheringStaysHis);
	failures += run("VP-V: temporal dither auto states the VP-V default (CF-C DITHER)", testTemporalDitherAutoStatesTheVpvDefault);
	failures += run("VP-V: Profile use card and the sync directions", testProfileUseAndSyncDirections);
	failures += run("VP-V: source_geometry_detect row on the Re-base card", testSourceGeometryDetectRowOnRebaseCard);
	failures += run("VP-V: queue rows on the VP-V card, look-ahead Auto kept", testQueueRowsOnTheVpvCard);
	failures += run("VP-V: By frames / By time is off on the Original pathway (GEM-032/049)", testQueueTargetModeOffInOriginal);
	failures += run("VP-V: Set by for chroma_upscaler on the Original pathway (GEM-031)", testSetByChromaOnOriginal);
	failures += run("VP-V: the moved load-time migrations still apply", testLoadMigrationsMoved);
	failures += run("VP-V: the moved refresh-key migration rewrites the NTSC band keys", testRefreshKeyMigrationMoved);
	failures += run("VP-V: motion engine off greys the de-judder amount and hiccup repair (batch B)", testMotionEngineOffGreysDejudderAndHiccup);
	failures += run("VP-V: profile defaults parity across Fields, SchemaKeys, RenderingDefaults and TierTable", testProfileDefaultsParity);
	failures += run("VP-V: config placement, links, planned tiers and feature locks (CB W4-2)", testConfigPlacementFixes);
	failures += run("VP-V: editor state fixes (queue grey, global_actions placeholder, managed grey, calibration note)", testEditorStateFixes);
	failures += run("VP-V: Both pathways tab unlocked and queue_target under Input (CB W4-5)", testBothPathwaysTabAndQueueTargetInInput);
	failures += run("VP-V: rule-32 profile controls round trip without Bill duplicates", testRule32ProfileControlsRoundTripWithoutBillDuplicates);
	failures += run("VP-V: legacy vprenderer pathway migrates to vpv and survives save", testLegacyVprendererPathwayMigratesToVpvAndSurvivesSave);
	failures += run("VP-V: hoisted styles stay single-sheet and isolated from Bill pages", testHoistedStylesStaySingleSheetAndIsolatedFromBillPages);
	failures += run("VP-V: section state frees on close and shell rebuild without dangling timers", testSectionStateFreesOnCloseAndShellRebuildWithoutDanglingTimers);
	failures += run("VP-V: D2 empty [vpv] key is not overwritten by legacy [vprenderer] value", testD2EmptyVpvKeyNotOverwrittenByLegacyVprenderer);
	failures += run("VP-V: D3 refresh timers survive transient detach and re-attach without firing while hidden", testD3RefreshTimersSurviveTransientDetachWithoutFiringWhileHidden);
	failures += run("VP-V: D4-D5 stylesheet cascade priority and zero per-widget VP-V styles", testD4D5StylesheetCascadePriorityAndZeroPerWidgetVpvStyles);
	failures += run("VP-V: Item 5 hidden VP-V combo popups coalesce events and sync on show", testItem5HiddenVpvComboPopupsCoalesceEventsAndSyncOnShow);
	failures += run("VP-V: S4-M1 adaptive_motion continuum control and motion row greying", testAdaptiveMotionContinuumAndGreying);
	failures += run("VP-V: S4-L1 pipeline_slots_off and pipeline_order case-insensitive exact tokens", testPipelineSlotsOffCaseInsensitiveAndExactTokens);
	failures += run("VP-V: S4-L2 appearance status case-insensitive evaluation", testAppearanceStatusCaseInsensitive);
	failures += run("VP-V: legacy queue and refresh-key migrations preserve UTF-8 and backup", testLegacyQueueMigrationPreservesUtf8);
	failures += run("VP-V: managed upstream controls stay disabled across profile switch without derivedSetting (GEM-040)", testManagedWidgetsStayDisabledAcrossProfileSwitch);
	failures += run("VP-V: Unit 2 CAM16 appearance validated widgets and their enable/disable", testCam16AppearanceWidgetsAndMutualExclusion);
	failures += run("VP-V: Wave B T-B1 controls, locks, defaults, round-trip, and Bill display_bit_depth greying", testWaveBTB1ControlsLocksDefaultsAndBillsDisplayBitDepth);
	failures += run("VP-V: Unit 2 Phase 1 placements, allRaw hidden, and Dynamic Drive stub removal", testPhase1PlacementsAndAllRawHidden);
	failures += run("VP-V: Unit 3 Developer tab hidden by default, toggleable, and camera debug separation", testDeveloperTabHiddenByDefaultAndToggleable);
	failures += run("VP-V: Unit 3 + T-A2 clean Overview dashboard, GPU budget card, precision and launch cards", testCleanOverviewDashboardAndGpuBudgetCard);
	failures += run("VP-V: Unit 3 System tab 5 consolidated cards, Original unlocked, and 1040x700 fit", testSystemTabFiveCardsAndOriginalUnlocked);
	failures += run("VP-V: CUI minimum viewport 760x540 fit across all visible tabs and sub-tabs", testVpvMinimumViewport760x540FitAllTabs);
	failures += run("VP-V: CUI-M2 AddNumberRow and source_geometry_detect override reset to inherited/default", testNumberRowAndSourceGeometryOverrideReset);
	failures += run("VP-V: CUI-M3 CAM16 appearance replacement gated on strength and pipeline_slots_off", testAppearanceReplacementGatedOnStrengthAndSlotOff);
	failures += run("VP-V: CUI-L1 PageOf nested sub-tab path for Developer > Proposed retirement", testPageOfNestedSubTabPath);
	failures += run("VP-V: CUI-L2 adaptive_motion profile switch updates focused spinbox without clobbering typing", testAdaptiveMotionProfileSwitchUpdatesFocusedSpinbox);
	failures += run("VP-V: Q2-B3 sharp_residual_stabilise load-time migration, precedence, and backup", testSharpResidualStabiliseLoadMigration);
	failures += run("VP-V: W23-CFG developer camera/skeleton controls, link warning, legacy Original greying, and inherited warp", testW23CfgDeveloperCameraSkeletonAndInheritedWarp);
	failures += run("VP-V: W5-1a AA#3 ConfigFormApi::document() null before load, live after load, and safe after close", testW5Aa3ConfigFormApiDocumentNullBeforeLoadLiveAfterAndSafeOnClose);
	failures += run("VP-V: W6-4a Core Settings UI polish, W4-6 defaults/statuses, and Rule Q-1 zero dead TD/SID controls", testW64aCoreSettingsUiPolishAndRuleQ1ZeroDeadControls);
	failures += run("VP-V: C2 H-3 hybrid upscaler branch controls follow adaptive_upscale or upscale_route", testHybridUpscalerBranchControlsFollowAdaptiveUpscaleOrRoute);
	failures += run("VP-V: Stage C detached dialog leaves Bill's window and VideoProcessor.cfg untouched", testStageCDetachedDialogLeavesBillsWindowAndCfgUntouched);
	failures += run("VP-V: Stage C H3 detached dialog never mutates host window or Bill document", testStageCDetachedDialogNeverMutatesHostWindowOrBillDocument);
	failures += run("VP-V: Carbon HIGH-1 QualityProfileMigration cannot mask invalid scaling keys", testCarbonHigh1QualityMigrationCannotMaskInvalidScalingKey);
	failures += run("VP-V: FACE-C expert.face_detect developer control round-trip and Original greying", testFaceDetectDeveloperControl);
	failures += run("VP-V: P1 visibility texts (F53/F67/F34), saved 8+4, retired frame_analysis_store (F171), and F4 SHM", testP1VisibilityTextsRetiredKeyAndSaved8Plus4);
	failures += run("VP-V: Batch 2A UI controls (F46/F47/F48/F50/F111/F112/F143/F176/CT-09/CT-17/CT-30)", testBatch2aUiControls);
	failures += run("VP-V: Batch 2A audit queue preset and S1", testBatch2aAuditQueuePresetAndS1);
	failures += run("VP-V: Batch 2A audit B10 dither auto and 2A.1 content-gate warnings", testBatch2aAuditB10DitherAutoAndContentGateWarnings);
	failures += run("VP-V: Batch 2A audit 2A.10 greyed Bill pointer and 5 VP-V shortcuts (CT-02/CT-26)", testBatch2aAuditGreyedBillPointerAndVpvShortcuts);
	failures += run("VP-V: Batch 2A audit F47 failed backup abort and S9 F46 rename error", testBatch2aAuditFailedBackupAndRenameError);
	failures += run("VP-V: mixed unsplit VideoProcessor.cfg Save keeps VP-V keys and refuses bad value", testMixedUnsplitHostConfigSavePreservesVpvKeysAndRefusesBadValue);
	failures += run("VP-V: Scene Camera Model present-but-empty vs missing vs invalid warning (Step 5)", testSceneCameraModelPresentEmptyAndInvalidWarning);
	return failures;
}
