// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// The generic hook layer (M2 P0), Config editor side (H3): the page provider registry in
// VideoProcessor-Config/ConfigPageHost.h and its call sites in ConfigEditorWindow. Empty = the
// editor as before; registered = providers called in registration order; a throwing provider
// never reaches the editor. Registered from ConfigEditorWindowTests.cpp's main with one line:
// RunHookLayerConfigTests(). (The Config tests are the suite's own runner, not MSTest, so the
// class name is the test-name prefix: run with --match HookLayerConfigTests.)

#include "ConfigEditorWindow.h"
#include <VP-V/host/ConfigPageHost.h>
#include <VP-V/modules/control/config/config_pages/VpvConfigProviders.h>
#include <VP-V/modules/control/config/editor/VpvConfigEditorAccess.h>

#include <QDialog>
#include <QFile>
#include <QLabel>
#include <QPushButton>
#include <QRegularExpression>
#include <QStackedWidget>
#include <QTemporaryDir>

#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
	namespace CPH = ConfigPageHost;

	std::function<void(bool, const char*)> g_require;
	std::function<void(ConfigEditorWindow&)> g_save;
	void require(bool condition, const char* message) { g_require(condition, message); }

	// Empties the registry whatever a test does.
	struct Scope
	{
		Scope() { CPH::ResetForTesting(); }
		// Later tests in the process need the VP-V providers back (Calibration page).
		~Scope() { CPH::ResetForTesting(); Vpv::RegisterConfigProviders(); }
	};

	class NullApi : public CPH::ConfigFormApi
	{
	public:
		QString value(const QString&, const QString&) const override { return QString(); }
		void setValue(const QString&, const QString&, const QString&) override {}
		void markDirty() override {}
		QStringList profileSections(const QString&) const override { return QStringList(); }
	};

	// Records every call, by name, in the shared log.
	class Recorder : public CPH::IConfigPageProvider
	{
	public:
		Recorder(std::vector<std::string>* log, std::string name, bool migrates = false)
			: log_(log), name_(std::move(name)), migrates_(migrates) {}
		bool addPage = false;
		bool setKeyOnMigrate = false;

		void AppendPages(CPH::ConfigFormApi&, std::vector<CPH::ConfigPage>& pages) override
		{
			log_->push_back(name_ + ":pages");
			if (!addPage) return;
			auto* page = new QLabel(QString::fromStdString(name_));
			page->setObjectName(QString::fromStdString("hooktest.page." + name_));
			CPH::ConfigPage entry;
			entry.name = QString::fromStdString("Hook " + name_);
			entry.leafAfter = QStringLiteral("Shortcuts");
			entry.widget = page;
			pages.push_back(entry);
		}
		void OnBillField(const QString& prefix, const QString& key, QWidget*, CPH::ConfigFormApi&) override
		{ log_->push_back(name_ + ":field:" + prefix.toStdString() + ":" + key.toStdString()); }
		bool MigrateOnLoad(CPH::ConfigFormApi& api) override
		{
			log_->push_back(name_ + ":migrate");
			if (!setKeyOnMigrate || !api.value(QStringLiteral("vprenderer.Cinema"), QStringLiteral("dejudder_strength")).isEmpty())
				return migrates_;
			api.setValue(QStringLiteral("vprenderer.Cinema"), QStringLiteral("dejudder_strength"), QStringLiteral("0.25"));
			return true;
		}
		void BeforeSave(CPH::ConfigFormApi&) override { log_->push_back(name_ + ":before"); }
		void AfterApply(CPH::ConfigFormApi&) override { log_->push_back(name_ + ":after"); }
	private:
		std::vector<std::string>* log_;
		std::string name_;
		bool migrates_;
	};

	class Thrower : public CPH::IConfigPageProvider
	{
	public:
		void AppendPages(CPH::ConfigFormApi&, std::vector<CPH::ConfigPage>&) override { throw std::runtime_error("x"); }
		void OnBillField(const QString&, const QString&, QWidget*, CPH::ConfigFormApi&) override { throw 1; }
		bool MigrateOnLoad(CPH::ConfigFormApi&) override { throw 1; }
		void BeforeSave(CPH::ConfigFormApi&) override { throw 1; }
		void AfterApply(CPH::ConfigFormApi&) override { throw 1; }
	};

	// SW-HOSTCORE item 4 (CORE-8): a provider failure is never swallowed. CONTRACT (swc-hostcore-spec.md item 4):
	//   virtual const char* IConfigPageProvider::ProviderName() const   (default "unnamed VP-V config provider")
	//   std::vector<std::string> ConfigPageHost::TakeProviderFailures()  (returns and clears)
	// Each fan-out catches per provider, records "<Step>: <ProviderName>: <what() or 'unknown exception'>" and, when
	// api.editorKit() is non-null, calls editorKit()->setWarningStatus(text). On e25669215 these tests do not compile
	// (no ProviderName, no TakeProviderFailures) and the fan-outs swallow the failure (catch (...) {}): that is the RED.

	// An editor kit that records the warnings shown on the Config status.
	class WarningKit : public CPH::EditorKit
	{
	public:
		std::vector<std::string> warnings;
		void setWarningStatus(const QString& text) override { warnings.push_back(text.toStdString()); }
	};

	class KitApi : public NullApi
	{
	public:
		explicit KitApi(CPH::EditorKit* kit) : kit_(kit) {}
		CPH::EditorKit* editorKit() override { return kit_; }
	private:
		CPH::EditorKit* kit_;
	};

	// The six fan-out steps, by the step name the failure text carries.
	enum class Step { AppendPages, OnBillField, MigrateOnLoad, BeforeSave, AfterApply, OnEditorClosing };
	const Step kSteps[] = { Step::AppendPages, Step::OnBillField, Step::MigrateOnLoad, Step::BeforeSave, Step::AfterApply,
		Step::OnEditorClosing };

	const char* StepName(Step step)
	{
		switch (step)
		{
		case Step::AppendPages: return "AppendPages";
		case Step::OnBillField: return "OnBillField";
		case Step::MigrateOnLoad: return "MigrateOnLoad";
		case Step::BeforeSave: return "BeforeSave";
		case Step::AfterApply: return "AfterApply";
		case Step::OnEditorClosing: return "OnEditorClosing";
		}
		return "?";
	}

	// Throws in exactly one step: std::runtime_error("boom"), or an int (no what()) when `plainThrow`.
	class NamedThrower : public CPH::IConfigPageProvider
	{
	public:
		NamedThrower(Step step, bool plainThrow) : step_(step), plainThrow_(plainThrow) {}
		const char* ProviderName() const override { return "hooktest.named_thrower"; }
		void AppendPages(CPH::ConfigFormApi&, std::vector<CPH::ConfigPage>&) override { Fail(Step::AppendPages); }
		void OnBillField(const QString&, const QString&, QWidget*, CPH::ConfigFormApi&) override { Fail(Step::OnBillField); }
		bool MigrateOnLoad(CPH::ConfigFormApi&) override
		{
			Fail(Step::MigrateOnLoad);
			return false;
		}
		void BeforeSave(CPH::ConfigFormApi&) override { Fail(Step::BeforeSave); }
		void AfterApply(CPH::ConfigFormApi&) override { Fail(Step::AfterApply); }
		void OnEditorClosing(CPH::ConfigFormApi&) override { Fail(Step::OnEditorClosing); }
	private:
		void Fail(Step step) const
		{
			if (step != step_)
				return;
			if (plainThrow_)
				throw 7;
			throw std::runtime_error("boom");
		}
		Step step_;
		bool plainThrow_;
	};

	// Runs one fan-out step of the registry.
	void RunStep(Step step, CPH::ConfigFormApi& api)
	{
		std::vector<CPH::ConfigPage> pages;
		switch (step)
		{
		case Step::AppendPages: CPH::AppendPages(api, pages); break;
		case Step::OnBillField: CPH::OnBillField(QStringLiteral("p"), QStringLiteral("k"), nullptr, api); break;
		case Step::MigrateOnLoad: CPH::MigrateOnLoad(api); break;
		case Step::BeforeSave: CPH::BeforeSave(api); break;
		case Step::AfterApply: CPH::AfterApply(api); break;
		case Step::OnEditorClosing: CPH::OnEditorClosing(api); break;
		}
	}

	bool Contains(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

	int Count(const std::vector<std::string>& log, const std::string& entry)
	{
		int n = 0;
		for (const std::string& line : log) if (line == entry) ++n;
		return n;
	}

	void testEmptyRegistryIsInert()
	{
		Scope scope;
		NullApi api;
		std::vector<CPH::ConfigPage> pages;
		CPH::AppendPages(api, pages);
		require(pages.empty(), "an empty registry added pages");
		require(!CPH::MigrateOnLoad(api), "an empty registry reported a migration");
		CPH::OnBillField(QStringLiteral("vprenderer"), QStringLiteral("k"), nullptr, api);
		CPH::BeforeSave(api);
		CPH::AfterApply(api);
	}

	void testRegistrationOrderIsCallOrder()
	{
		Scope scope;
		NullApi api;
		std::vector<std::string> log;
		Recorder a(&log, "a"), b(&log, "b", true);
		CPH::Register(&a);
		CPH::Register(nullptr);   // ignored
		CPH::Register(&b);
		std::vector<CPH::ConfigPage> pages;
		CPH::AppendPages(api, pages);
		CPH::OnBillField(QStringLiteral("p"), QStringLiteral("k"), nullptr, api);
		require(CPH::MigrateOnLoad(api), "a migrating provider was not reported");
		CPH::BeforeSave(api);
		CPH::AfterApply(api);
		const std::vector<std::string> want = { "a:pages", "b:pages", "a:field:p:k", "b:field:p:k", "a:migrate", "b:migrate",
			"a:before", "b:before", "a:after", "b:after" };
		require(log == want, "the providers were not called in registration order");
		CPH::ResetForTesting();
		log.clear();
		CPH::BeforeSave(api);
		require(log.empty(), "ResetForTesting did not empty the registry");
	}

	void testThrowingProviderIsSkipped()
	{
		Scope scope;
		NullApi api;
		std::vector<std::string> log;
		Thrower thrower;
		Recorder after(&log, "after", true);
		CPH::Register(&thrower);
		CPH::Register(&after);
		std::vector<CPH::ConfigPage> pages;
		CPH::AppendPages(api, pages);
		CPH::OnBillField(QStringLiteral("p"), QStringLiteral("k"), nullptr, api);
		require(CPH::MigrateOnLoad(api), "a provider after a throwing one was not reached");
		CPH::BeforeSave(api);
		CPH::AfterApply(api);
		require(Count(log, "after:pages") == 1 && Count(log, "after:field:p:k") == 1 &&
			Count(log, "after:before") == 1 && Count(log, "after:after") == 1,
			"a provider after a throwing one missed a call");
	}

	// RED on e25669215: BeforeSave's catch (...) {} shows nothing and keeps nothing.
	void testThrowingBeforeSaveProviderIsShownByName()
	{
		Scope scope;
		CPH::TakeProviderFailures();   // whatever an earlier test left
		WarningKit kit;
		KitApi api(&kit);
		std::vector<std::string> log;
		NamedThrower thrower(Step::BeforeSave, false);
		Recorder after(&log, "after");
		CPH::Register(&thrower);
		CPH::Register(&after);
		CPH::BeforeSave(api);
		require(Count(log, "after:before") == 1, "the provider after the throwing one did not run");
		require(kit.warnings.size() == 1, "the failing BeforeSave provider was not shown on the Config status");
		const std::string& shown = kit.warnings[0];
		require(Contains(shown, "BeforeSave") && Contains(shown, "hooktest.named_thrower") && Contains(shown, "boom"),
			"the warning does not name the step, the provider and its exception text");
		const std::vector<std::string> failures = CPH::TakeProviderFailures();
		require(failures.size() == 1 && failures[0] == shown, "TakeProviderFailures does not hold the one shown failure");
		require(CPH::TakeProviderFailures().empty(), "TakeProviderFailures did not clear the list");
	}

	// RED on e25669215: every fan-out step swallows; each must name its step and the provider, also for a non-std throw.
	void testEveryFanOutStepNamesTheFailingProvider()
	{
		Scope scope;
		CPH::TakeProviderFailures();
		for (const bool plainThrow : { false, true })
			for (const Step step : kSteps)
			{
				CPH::ResetForTesting();
				WarningKit kit;
				KitApi api(&kit);
				NamedThrower thrower(step, plainThrow);
				CPH::Register(&thrower);
				RunStep(step, api);
				const std::vector<std::string> failures = CPH::TakeProviderFailures();
				require(failures.size() == 1 && kit.warnings.size() == 1, "one failure, recorded and shown, per failing step");
				const char* what = plainThrow ? "unknown exception" : "boom";
				require(Contains(kit.warnings[0], StepName(step)) && Contains(kit.warnings[0], "hooktest.named_thrower")
					&& Contains(kit.warnings[0], what), "the warning misses the step, the provider or the exception text");
				for (const Step other : kSteps)
					if (other != step)
						RunStep(other, api);
				require(CPH::TakeProviderFailures().empty() && kit.warnings.size() == 1, "a step that did not throw reported a failure");
			}
	}

	// RED on e25669215 (no TakeProviderFailures): with no editor kit (a fake api) the failure is still recorded.
	void testFailureWithoutEditorKitIsStillRecorded()
	{
		Scope scope;
		CPH::TakeProviderFailures();
		NullApi api;
		NamedThrower thrower(Step::MigrateOnLoad, false);
		CPH::Register(&thrower);
		require(!CPH::MigrateOnLoad(api), "a throwing migration reported a change");
		const std::vector<std::string> failures = CPH::TakeProviderFailures();
		require(failures.size() == 1 && Contains(failures[0], "MigrateOnLoad") && Contains(failures[0], "hooktest.named_thrower"),
			"a failure without an editor kit was not recorded");
	}

	// Negative control: providers that do not throw leave no warning and no failure on any step.
	void testNonThrowingProvidersLeaveNoWarning()
	{
		Scope scope;
		CPH::TakeProviderFailures();
		WarningKit kit;
		KitApi api(&kit);
		std::vector<std::string> log;
		Recorder a(&log, "a", true);
		Recorder b(&log, "b");
		CPH::Register(&a);
		CPH::Register(&b);
		for (const Step step : kSteps)
			RunStep(step, api);
		require(kit.warnings.empty(), "a non-throwing provider produced a warning");
		require(CPH::TakeProviderFailures().empty(), "a non-throwing provider produced a failure entry");
		require(Count(log, "a:before") == 1 && Count(log, "b:after") == 1, "the providers were not called");
	}

	// RED on e25669215 (no ProviderName): every VP-V provider names itself, distinctly, so a failure says which one failed.
	void testEveryVpvProviderHasItsOwnName()
	{
		Scope scope;
		Vpv::RegisterConfigProviders();
		CPH::IConfigPageProvider unnamed;   // the interface's own default (every member has a default body)
		const std::string fallback = unnamed.ProviderName() ? unnamed.ProviderName() : "";
		require(!fallback.empty(), "the default provider name is empty");
		std::vector<std::string> names;
		for (const CPH::IConfigPageProvider* p : CPH::Detail::Registry())
		{
			const char* name = p->ProviderName();
			require(name != nullptr && name[0] != 0, "a VP-V provider has no name");
			require(fallback != name, "a VP-V provider keeps the default name");
			for (const std::string& seen : names)
				require(seen != name, "two VP-V providers share a name");
			names.push_back(name);
		}
		require(!names.empty(), "no VP-V provider is registered");
	}

	void writeCinemaFixture(const QString& path)
	{
		QFile file(path);
		require(file.open(QIODevice::WriteOnly | QIODevice::Truncate), "Cannot write fixture");
		const QByteArray text = "[vprenderer.Cinema]\nquality: high\n";
		require(file.write(text) == text.size(), "Cannot write fixture");
	}

	void testEditorWithoutProvidersHasNoExtraPages()
	{
		Scope scope;
		QTemporaryDir dir;
		const QString path = dir.filePath("VideoProcessor.cfg");
		writeCinemaFixture(path);
		ConfigEditorWindow window(path, 0, true);
		require(window.findChildren<QLabel*>(QRegularExpression(QStringLiteral("^hooktest\\.page\\."))).isEmpty(),
			"an editor with no providers has a provider page");
		require(window.findChild<QPushButton*>(QStringLiteral("config.openVpvSettings")) == nullptr,
			"an editor with no providers must not show the VP-V Settings launcher");
		require(VpvConfigEditorAccess::OpenVpvDialog(window) == nullptr,
			"OpenVpvDialog must return null when no providers are registered");
		auto* pages = window.findChild<QStackedWidget*>(QStringLiteral("settingsPages"));
		require(pages != nullptr && pages->count() == 23,
			"Bill's ConfigEditorWindow must keep exact 23 pages");
	}

	void testEditorCallsProviders()
	{
		Scope scope;
		std::vector<std::string> log;
		Recorder provider(&log, "p");
		provider.addPage = true;
		provider.setKeyOnMigrate = true;
		CPH::Register(&provider);
		QTemporaryDir dir;
		const QString path = dir.filePath("VideoProcessor.cfg");
		const QString vpvPath = dir.filePath("vpv.cfg");
		writeCinemaFixture(path);
		QByteArray hostBefore;
		{
			QFile orig(path);
			require(orig.open(QIODevice::ReadOnly), "Cannot read initial VideoProcessor.cfg");
			hostBefore = orig.readAll();
		}
		{
			ConfigEditorWindow window(path, 0, true);
			auto* billPages = window.findChild<QStackedWidget*>(QStringLiteral("settingsPages"));
			require(billPages != nullptr && billPages->count() == 23,
				"Bill's ConfigEditorWindow must stay exact 23 pages even with providers registered");
			require(window.findChild<QLabel*>(QStringLiteral("hooktest.page.p")) == nullptr,
				"provider page must not be injected into Bill's ConfigEditorWindow");
			require(window.findChild<QPushButton*>(QStringLiteral("config.openVpvSettings")) != nullptr,
				"the VP-V Settings launcher button is missing");
			bool sawField = false;
			for (const std::string& line : log) if (line.rfind("p:field:", 0) == 0) sawField = true;
			require(sawField, "OnBillField was not called for a bound field");

			QDialog* dlg = VpvConfigEditorAccess::OpenVpvDialog(window);
			require(dlg != nullptr, "OpenVpvDialog did not open the detached VP-V dialog");
			require(Count(log, "p:migrate") >= 1, "MigrateOnLoad was not called when opening VP-V dialog");
			require(Count(log, "p:pages") >= 1, "AppendPages was not called when building VP-V dialog");
			require(dlg->findChild<QLabel*>(QStringLiteral("hooktest.page.p")) != nullptr,
				"the provider page is not in the detached VP-V dialog");
			bool leaf = false;
			for (QPushButton* button : dlg->findChildren<QPushButton*>())
				if (button->text() == QStringLiteral("Hook p")) leaf = true;
			require(leaf, "the provider page has no navigation leaf in the VP-V dialog");
			require(VpvConfigEditorAccess::SaveVpvDialog(*dlg), "SaveVpvDialog did not save the migrated VP-V key");
			require(Count(log, "p:before") >= 1, "BeforeSave was not called by VP-V Apply");
			require(Count(log, "p:after") >= 1, "AfterApply was not called after a successful VP-V Apply");
		}
		QFile savedVpv(vpvPath);
		require(savedVpv.open(QIODevice::ReadOnly) && QString::fromUtf8(savedVpv.readAll()).contains(QStringLiteral("dejudder_strength")),
			"the provider's migrated key was not saved to sibling vpv.cfg");
		QFile savedHost(path);
		require(savedHost.open(QIODevice::ReadOnly) && savedHost.readAll() == hostBefore,
			"Bill's VideoProcessor.cfg must remain byte-identical after VP-V dialog save");
	}
}

int RunHookLayerConfigTests(const std::function<int(const char*, const std::function<void()>&)>& run,
	const std::function<void(bool, const char*)>& requireHelper, const std::function<void(ConfigEditorWindow&)>& saveHelper)
{
	g_require = requireHelper;
	g_save = saveHelper;
	int failures = 0;
	failures += run("HookLayerConfigTests: empty registry is inert", testEmptyRegistryIsInert);
	failures += run("HookLayerConfigTests: registration order is call order", testRegistrationOrderIsCallOrder);
	failures += run("HookLayerConfigTests: a throwing provider is skipped", testThrowingProviderIsSkipped);
	failures += run("HookLayerConfigTests: a throwing BeforeSave provider is shown by name", testThrowingBeforeSaveProviderIsShownByName);
	failures += run("HookLayerConfigTests: every fan-out step names the failing provider", testEveryFanOutStepNamesTheFailingProvider);
	failures += run("HookLayerConfigTests: a failure without an editor kit is still recorded", testFailureWithoutEditorKitIsStillRecorded);
	failures += run("HookLayerConfigTests: non-throwing providers leave no warning", testNonThrowingProvidersLeaveNoWarning);
	failures += run("HookLayerConfigTests: every VP-V provider has its own name", testEveryVpvProviderHasItsOwnName);
	failures += run("HookLayerConfigTests: editor without providers has no extra pages", testEditorWithoutProvidersHasNoExtraPages);
	failures += run("HookLayerConfigTests: editor calls providers", testEditorCallsProviders);
	return failures;
}
