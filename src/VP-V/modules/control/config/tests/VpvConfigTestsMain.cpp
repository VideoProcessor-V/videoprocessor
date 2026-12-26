// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// VP-V host runner for VideoProcessorConfigTests.exe (zero edits to Bill's
// ConfigEditorWindowTests.cpp or VideoProcessor-ConfigTests.vcxproj).
// ConfigEditorWindowTests.cpp is compiled with main=RunBillConfigEditorTestsMain
// via src/VP-V/build/VideoProcessor-ConfigTests.items.props; this TU supplies
// main(), supports tools/run_config_tests.ps1 (--shard, --match, --test,
// --list-font-tests, --identity, --zorder-helper, --bill-suite, --bill-test),
// runs all 4 VP-V Config test suites in-process, and dispatches Bill's untouched
// Config tests through RunBillConfigEditorTestsMain in isolated child processes
// so only one QApplication ever exists per process.

#include "ConfigEditorWindow.h"
#include "VpTheme.h"
#include <VP-V/modules/control/config/config_pages/VpvConfigProviders.h>
#include <VP-V/modules/control/config/editor/VpvConfigEditorAccess.h>

#include <QApplication>
#include <QCoreApplication>
#include <QFontDatabase>
#include <QLabel>
#include <QProcess>
#include <QPushButton>
#include <QString>
#include <QStringList>

#include <chrono>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

int RunBillConfigEditorTestsMain(int argc, char** argv);
int WriteConfigIdentity(const QString& outPath, const QStringList& extraFiles);
int RunVpvConfigTests(
	const std::function<int(const char*, const std::function<void()>&)>& run,
	const std::function<void(bool, const char*)>& requireHelper,
	const std::function<void(ConfigEditorWindow&)>& saveHelper);
int RunLedDrivePageTests(
	const std::function<int(const char*, const std::function<void()>&)>& run,
	const std::function<void(bool, const char*)>& requireHelper,
	const std::function<void(ConfigEditorWindow&)>& saveHelper);
int RunCalibrationPageTests(
	const std::function<int(const char*, const std::function<void()>&)>& run,
	const std::function<void(bool, const char*)>& requireHelper,
	const std::function<void(ConfigEditorWindow&)>& saveHelper);
int RunHookLayerConfigTests(
	const std::function<int(const char*, const std::function<void()>&)>& run,
	const std::function<void(bool, const char*)>& requireHelper,
	const std::function<void(ConfigEditorWindow&)>& saveHelper);
int RunVpvRestoredConfigTests(
	const std::function<int(const char*, const std::function<void()>&)>& run,
	const std::function<void(bool, const char*)>& requireHelper,
	const std::function<void(ConfigEditorWindow&)>& saveHelper);
std::vector<std::string> VpvBillConfigTestNames();

namespace
{
	struct FontGatedTest
	{
		const char* name;
		bool skipWithoutFonts;
	};

	const FontGatedTest kFontGatedTests[] = {
		{ "VP-V: masters, derived settings, one control per key, fits the window", false },
		{ "responsive workspaces preserve edits and fit", true },
		{ "left docks restore manual choices and drawer editing", true },
		{ "two-column cards share row height", true },
		{ "Tone slider wheel scrolls panel without editing", true },
		{ "queue units and LUT controls use consistent rows", true }
	};

	// Exact Bill v2.0.11-beta test names from src/VideoProcessor-ConfigTests/ConfigEditorWindowTests.cpp.
	const char* const kBillConfigTests[] = {
		"Tone charts real editor warms other profiles",
		"Tone charts background warm and latest request",
		"Tone charts close with work pending",
		"Tone charts stay interactive while updating",
		"concrete video choices and canonical Scaling",
		"responsive workspaces preserve edits and fit",
		"left docks restore manual choices and drawer editing",
		"advanced tone mapping maximizes and restores window",
		"migration notice only for pending migration",
		"Rendering menu duplicate export import preserves ownership",
		"Rendering processing ownership save reopen and rename",
		"Rendering profile file ownership round trip",
		"explicit preset defaults and output matching",
		"explicit Auto migration preserves profile choices",
		"preset resolution precedes editor section migration",
		"subtitle surrounding fill round trip",
		"subtitle retired temporal fill preserves saved profiles",
		"Motion and chroma controls persist and expose new tab",
		"integrated updates respect local package",
		"update shutdown discards edits without prompt",
		"Tone slider drag performance",
		"Tone mapping controls round trip",
		"Tone slider wheel scrolls panel without editing",
		"Wheel guards all Config value controls and allows popup lists",
		"renderer promotion migration and cache selection",
		"Beta tone mapping controls",
		"subtitle profile tab round trip",
		"Off zoom hold round trip",
		"subtitle background shape round trip and visibility",
		"subtitle text size reduction round trip and style visibility",
		"subtitle HDR legacy fallback and shared modes",
		"subtitle diagnostic survives Config save and reopen",
		"Subtitle cut paste survives config save and reopen",
		"audited Boolean aliases and inherited Auto status",
		"invalid audited values remain actionable",
		"diagnostic preset describes flags and retention default",
		"omitted and Auto frame offset display ninety",
		"unified Color Output migration and transfer round trip",
		"calibrated UI defaults and derived transport",
		"calibrated legacy and inherited output preserved",
		"shared profile list controller contract",
		"Limited transport gamma notice and correction",
		"black default and legacy Auto inheritance",
		"Inherited HDR target luminance validation",
		"HDR target luminance validation retains saved value",
		"every page round trips",
		"OSD screen geometry scaling round trips",
		"Stats OSD size defaults and opt-in state",
		"Stats OSD size precision comments disable and reload",
		"Stats OSD size legacy standard and whole-percent endpoints",
		"renderer section tabs stay synchronized during rapid clicks",
		"empty Standard shaders can create first shader",
		"shader profile lists can return to empty without synthetic roots",
		"two-column cards share row height",
		"inherited renderer Input selectors use effective labels",
		"inherited renderer Input selectors refresh with General",
		"empty shortcuts survive NLS backend edit",
		"SDR gamma adjustment labels and persistence",
		"calibration layout preserves independent slots",
		"calibration controls follow confirmed runtime LUT",
		"HDR target gamma loads prior input aliases",
		"independent SDR LUT gamma",
		"calibration profile owns LUT and HDR gamma",
		"legacy Rendering color settings migrate to Color Config",
		"separated profiles do not leave shortcut shells behind",
		"legacy VP input override migrates independently",
		"LLDV named metadata is preserved",
		"optional config sections are created when edited",
		"DV mode selector preserves LLDV settings",
		"LLDV standard profiles",
		"profile lifecycle through widgets",
		"unrelated content remains exact",
		"scene detection defaults off and hides manual overrides",
		"virtual shader Off option persists",
		"disabling shader rule preserves shortcut",
		"custom shader parameters expand into page scroll",
		"renderer profile sections collapse and persist",
		"output experiments persist and restore defaults",
		"output diagnostic preset can inherit",
		"AR oscillation protection round trip",
		"Auto picture alignment round trips",
		"Screen Config sections and inline units",
		"queue units and LUT controls use consistent rows",
		"all profile lists share active status",
		"Motion profile marker follows activation",
		"active profile markers cover relevant lists",
		"active profile opens selected after late status and preserves edits",
		"active shader markers use authoritative set",
		"unchanged active profile status avoids list invalidation",
		"active shader status rejects stale generation",
		"standalone Config reads live active profile status",
		"LUT selector discovers installation LUT files",
		"inherited calibration LUT uses effective control state",
		"choice labels and VP Renderer name",
		"legacy renderer visibility defaults hidden and preserves shortcuts",
		"legacy renderer visibility filters existing UI immediately",
		"General input Apply preserves backend overrides",
		"DirectShow-only input persists and General can be cleared",
		"display refresh presentation defaults and round trip",
		"new action starts unconfigured",
		"empty actions show an empty state",
		"missing configuration can be created from editor",
		"failed Apply retains pending settings",
		"Apply OK Cancel contract",
		"clean Apply is inactive without saving or notifying",
		"remote Apply tracks pending settings",
		"target dropdown refreshes inline",
		"remote target switch keeps window responsive",
		"remote-only client opens its sole discovered VP",
		"no-target startup is quiet",
		"offline file still offers targets",
		"unavailable RPC can return to local file",
		"remembered target does not fall back to local",
		"remote-only client has no local file target",
		"DirectShow-only effect does not restart Alpha",
		"invalid renderer is rejected continuously",
		"renderer discovery outage does not block profile edits",
		"shortcut effects are classified live",
		"display warning and error precedence",
		"Video Only startup default round trips",
		"remaining effect summary precedence",
		"DPI keyboard and accessibility behavior",
		"primary discovery selectors open on field click",
		"ordinary edits avoid disk validation",
		"warm reveal grants foreground permission",
		"shader profile intent survives renderer construction",
		"native owner preserves Qt input and popup association",
		"real configuration dropdown remains clickable",
		"cold hidden association delivers pending reveal",
		"stable reveal endpoint survives hidden Qt window",
		"cross-thread activation avoids reverse callback deadlock",
		"external foreground leaves Config topmost",
		"synthetic presentation target clamp",
		"visible presentation target update moves Config",
		"normal window architecture has no lease polling"
	};

	// Bill's tests the runner dispatches outside kBillConfigTests (special handling in main below).
	const char* const kBillSpecialTests[] = {
		"Tone charts real editor updates",
		"Tone charts real configured profiles",
		"persistent update panel bridge"
	};

	void requireImpl(bool condition, const char* message)
	{
		if (!condition)
			throw std::runtime_error(message ? message : "requirement failed");
	}

	void saveImpl(ConfigEditorWindow& window)
	{
		QCoreApplication::processEvents();
		auto* button = window.findChild<QPushButton*>(QStringLiteral("applyConfiguration"));
		auto* summary = window.findChild<QLabel*>(QStringLiteral("configurationEffectSummary"));
		auto* statusLabel = window.findChild<QLabel*>(QStringLiteral("configurationStatus"));
		requireImpl(button != nullptr, "Missing control: applyConfiguration");
		requireImpl(summary != nullptr, "Missing control: configurationEffectSummary");
		requireImpl(statusLabel != nullptr, "Missing control: configurationStatus");
		const bool hasPending = summary->text() != QStringLiteral("No pending changes");
		if (!hasPending)
		{
			requireImpl(!button->isEnabled(), "Clean Apply was enabled");
			return;
		}
		requireImpl(button->isEnabled(), "Apply button was not enabled after an edit");
		button->click();
		QCoreApplication::processEvents();
		const QString status = statusLabel->text();
		requireImpl(
			status.startsWith(QStringLiteral("Changes saved")) ||
			status.startsWith(QStringLiteral("Configuration created safely")),
			(std::string("Apply did not save: ") + status.toStdString()).c_str());
		requireImpl(!button->isEnabled() && summary->text() == QStringLiteral("No pending changes"),
			"Apply did not disable after saving all pending settings");
	}

	void runBillChildTest(const char* name)
	{
		QProcess child;
		child.setProgram(QCoreApplication::applicationFilePath());
		child.setArguments({ QStringLiteral("--bill-test"), QString::fromUtf8(name) });
		child.setProcessChannelMode(QProcess::MergedChannels);
		child.start();
		if (!child.waitForStarted(30000))
			throw std::runtime_error("Failed to start child process for Bill Config test");
		if (!child.waitForFinished(180000))
		{
			child.kill();
			child.waitForFinished(5000);
			throw std::runtime_error("Timed out running Bill Config test");
		}
		if (child.exitStatus() != QProcess::NormalExit || child.exitCode() != 0)
		{
			const QString output = QString::fromUtf8(child.readAll()).trimmed();
			const std::string detail = output.isEmpty()
				? ("child exited with code " + std::to_string(child.exitCode()))
				: output.toStdString();
			throw std::runtime_error(detail);
		}
	}
}

// S06 N10 guard input (VpvConfigRestoredTests2.cpp): every Bill test name this runner dispatches.
std::vector<std::string> VpvBillConfigTestNames()
{
	std::vector<std::string> names;
	for (const char* name : kBillConfigTests)
		names.push_back(name);
	for (const char* name : kBillSpecialTests)
		names.push_back(name);
	return names;
}

int main(int argc, char** argv)
{
	for (int i = 1; i < argc; ++i)
	{
		if (QString::fromLocal8Bit(argv[i]) == QStringLiteral("--list-font-tests"))
		{
			for (const FontGatedTest& gated : kFontGatedTests)
				std::cout << gated.name << std::endl;
			return 0;
		}
	}
	if (argc == 3 && QString::fromLocal8Bit(argv[1]) == QStringLiteral("--zorder-helper"))
		return RunBillConfigEditorTestsMain(argc, argv);
	if (argc >= 2 && QString::fromLocal8Bit(argv[1]) == QStringLiteral("--bill-suite"))
	{
		Vpv::RegisterConfigProviders();
		VpvConfigEditorAccess::SetHostOverwritePromptForTesting(
			[](ConfigEditorWindow&, const QString&, bool) {
				return VpvConfigEditorAccess::HostOverwriteChoice::Overwrite;
			});
		char* billArgv[2] = { argv[0], nullptr };
		return RunBillConfigEditorTestsMain(1, billArgv);
	}
	if (argc == 3 && QString::fromLocal8Bit(argv[1]) == QStringLiteral("--bill-test"))
	{
		Vpv::RegisterConfigProviders();
		VpvConfigEditorAccess::SetHostOverwritePromptForTesting(
			[](ConfigEditorWindow&, const QString&, bool) {
				return VpvConfigEditorAccess::HostOverwriteChoice::Overwrite;
			});
		std::string opt("--test");
		char* billArgv[4] = { argv[0], &opt[0], argv[2], nullptr };
		return RunBillConfigEditorTestsMain(3, billArgv);
	}

	QString testNameFilter;
	QStringList testNameMatches;
	int testShard = 0;
	int testShardCount = 1;
	QString identityOutPath;
	QStringList identityExtraFiles;
	bool wantIdentity = false;

	for (int i = 1; i < argc; ++i)
	{
		const QString option = QString::fromLocal8Bit(argv[i]);
		if (option == QStringLiteral("--test") && i + 1 < argc)
		{
			testNameFilter = QString::fromLocal8Bit(argv[++i]);
		}
		else if (option == QStringLiteral("--match") && i + 1 < argc)
		{
			testNameMatches = QString::fromLocal8Bit(argv[++i]).split(QLatin1Char('|'), Qt::SkipEmptyParts);
		}
		else if (option == QStringLiteral("--shard") && i + 1 < argc)
		{
			const QStringList parts = QString::fromLocal8Bit(argv[++i]).split(QLatin1Char('/'));
			if (parts.size() == 2 && parts[1].toInt() > 0)
			{
				testShard = parts[0].toInt();
				testShardCount = parts[1].toInt();
			}
		}
		else if (option == QStringLiteral("--identity") && i + 1 < argc)
		{
			wantIdentity = true;
			identityOutPath = QString::fromLocal8Bit(argv[++i]);
			for (int k = i + 1; k < argc; ++k)
				identityExtraFiles << QString::fromLocal8Bit(argv[k]);
			break;
		}
	}

	QApplication application(argc, argv);
	Vpv::RegisterConfigProviders();
	std::cerr << "FONTS " << QFontDatabase::families().size() << std::endl;
	if (!qEnvironmentVariable("VP_CONFIG_REVIEW_IMAGES").isEmpty())
		QFontDatabase::addApplicationFont(QStringLiteral("C:/Windows/Fonts/segoeui.ttf"));
	QApplication::setStyle(VpTheme::CreateStyle());
	application.setStyleSheet(VpTheme::StyleSheet());

	if (wantIdentity)
		return WriteConfigIdentity(identityOutPath, identityExtraFiles);

	int testSequence = 0;
	int selectedTestsRun = 0;
	const std::function<int(const char*, const std::function<void()>&)> run =
		[&](const char* name, const std::function<void()>& test) -> int
	{
		const QString testName = QString::fromUtf8(name);
		if (!testNameFilter.isEmpty() &&
			testNameFilter.compare(testName, Qt::CaseInsensitive) != 0)
			return 0;
		if (!testNameMatches.isEmpty())
		{
			bool matched = false;
			for (const QString& word : testNameMatches)
				matched = matched || testName.contains(word, Qt::CaseInsensitive);
			if (!matched)
				return 0;
		}
		if (qEnvironmentVariable("QT_QPA_PLATFORM").compare(QStringLiteral("offscreen"), Qt::CaseInsensitive) == 0)
		{
			static const char* const kNativeWindowTests[] = { "update shutdown discards edits without prompt" };
			for (const char* nativeName : kNativeWindowTests)
			{
				if (testName.compare(QString::fromLatin1(nativeName), Qt::CaseInsensitive) == 0)
				{
					if (testShardCount <= 1 || testShard == 0)
						std::cerr << "SKIP " << name << ": needs a real window (run on screen)" << std::endl;
					return 0;
				}
			}
		}
		if (qEnvironmentVariable("QT_QPA_PLATFORM").compare(QStringLiteral("offscreen"), Qt::CaseInsensitive) == 0 &&
			QFontDatabase::families().isEmpty())
		{
			for (const FontGatedTest& gated : kFontGatedTests)
			{
				if (gated.skipWithoutFonts &&
					testName.compare(QString::fromUtf8(gated.name), Qt::CaseInsensitive) == 0)
				{
					if (testShardCount <= 1 || testShard == 0)
						std::cerr << "SKIP " << name << ": needs real fonts (the runner reruns it with QT_QPA_FONTDIR)" << std::endl;
					return 0;
				}
			}
		}
		if (testShardCount > 1)
		{
			static const char* const kSerialWords[] = {
				"window", "focus", "z-order", "zorder", "foreground",
				"presentation target", "lease", "screen", "monitor", "move"
			};
			bool serial = false;
			for (const char* word : kSerialWords)
				serial = serial || testName.contains(QString::fromLatin1(word), Qt::CaseInsensitive);
			const int sequence = testSequence++;
			if (serial ? (testShard != 0) : (sequence % testShardCount != testShard))
				return 0;
		}
		++selectedTestsRun;
		std::cerr << "START " << name << std::endl;
		const auto started = std::chrono::steady_clock::now();
		const auto elapsedMs = [&started]()
		{
			return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - started).count());
		};
		try
		{
			test();
			std::cout << "PASS " << name << " [" << elapsedMs() << " ms]" << std::endl;
			return 0;
		}
		catch (const std::exception& error)
		{
			std::cerr << "FAIL " << name << ": " << error.what() << " [" << elapsedMs() << " ms]" << std::endl;
			return 1;
		}
	};

	int failures = 0;
	if (testNameFilter == QStringLiteral("Tone charts real editor updates"))
		failures += run("Tone charts real editor updates", []() { runBillChildTest("Tone charts real editor updates"); });
	if (testNameFilter == QStringLiteral("Tone charts real configured profiles"))
		failures += run("Tone charts real configured profiles", []() { runBillChildTest("Tone charts real configured profiles"); });
	for (const char* billTest : kBillConfigTests)
		failures += run(billTest, [billTest]() { runBillChildTest(billTest); });
	if (!qEnvironmentVariable("VP_UPDATE_HELPER_PATH").isEmpty())
		failures += run("persistent update panel bridge", []() { runBillChildTest("persistent update panel bridge"); });

	failures += RunVpvConfigTests(run, requireImpl, saveImpl);
	failures += RunLedDrivePageTests(run, requireImpl, saveImpl);
	failures += RunCalibrationPageTests(run, requireImpl, saveImpl);
	failures += RunHookLayerConfigTests(run, requireImpl, saveImpl);
	failures += RunVpvRestoredConfigTests(run, requireImpl, saveImpl);   // P-CONFIG H1: the 58 restored VP-V tests + guards

	if ((!testNameFilter.isEmpty() || !testNameMatches.isEmpty()) && selectedTestsRun == 0)
		return 2;
	return failures == 0 ? 0 : 1;
}
