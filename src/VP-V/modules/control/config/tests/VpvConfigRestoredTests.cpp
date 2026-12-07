// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-CONFIG H1 (S06 N1, Gemini batch-2 H1): the 58 VP-V Config tests that the Stage C re-graft dropped from
// src/VideoProcessor-ConfigTests/ConfigEditorWindowTests.cpp (last present at 57f9a545a; Bill's file is back to
// his own at 246353416 and stays byte-identical). Each test keeps its ORIGINAL name and is ported at its intent to
// the c9a7 architecture: every VP-V control lives in the detached VP-V dialog (VpvConfigEditorAccess::OpenVpvDialog,
// backed by vpv.cfg); Bill's window carries only the three VPV-HOOK lines (MountVpvEntry, OnBillField).
// Written to the END state of P-CONFIG H3 (one control per VP-V key: no test needs the staged duplicate row of a
// VP-V toggle, e.g. config.vprenderer.upscale_sharp_antiring) and D11 (dither_vectors=own and
// interpolation_grain=blend removed; no grain choice offered).
//
// Target per test (DIALOG = VP-V dialog + vpv.cfg, VideoProcessor.cfg untouched; BILL-WINDOW = VP-V's effect on
// Bill's window through OnBillField / MountVpvEntry; BOTH FILES = whole-config invariant on both windows/files):
//
//  #  name (old line in 57f9a545a)                                         target       file
//  1  Bill queue controls greyed where VP-V owns them (3038)                BILL-WINDOW  Restored2
//  2  Cancel runs every load migration (10926)                              BOTH FILES   Restored2
//  3  Dynamic Drive alias section kept (11717)                              DIALOG       Restored2
//  4  Dynamic Drive page and live switches (2552)                           DIALOG       Restored2
//  5  Original queue page and presets are Bill's (2991)                     BILL-WINDOW  Restored2
//  6  UTF-8 BOM and equals separator (10993)                                BOTH FILES   Restored2
//  7  active-picture lookahead automatic when absent (2925)                 DIALOG       Restored2
//  8  advanced LED settings match the parser (11637)                        DIALOG       Restored2
//  9  cleared choice shows the inherited value (10943)                      DIALOG       here
// 10  config keys activate the renderer and matcher settings (778)          DIALOG(DLL)  here
// 11  content-adaptive group (2099)                                         DIALOG       here
// 12  decklink 12-bit YCbCr control (2479)                                  DIALOG       Restored2
// 13  detail restore controls (2142)                                        DIALOG       here
// 14  dithering keeps both choice sets (10853)                              BILL-WINDOW  Restored2
// 15  every new LED control reaches VP (597)                                DIALOG       Restored2
// 16  every new renderer control reaches VP (691)                           DIALOG       here
// 17  every schema key has a Config control (11288)                         BOTH FILES   Restored2
// 18  exclusive buttons: LED source and motion source (1976)                DIALOG       here
// 19  explicit auto dither shows Auto (11828)                               DIALOG       here
// 20  failed save rolls back action draft (7128)                            BILL-WINDOW  Restored2
// 21  file playback controls validate, reset and save (12069)               DIALOG       Restored2
// 22  hiccup repair is separate from motion smoothing (11845)               DIALOG       here
// 23  hunt 3: content-gated profile greys classifier inputs (12164)         DIALOG       here
// 24  hunt 3: interpolation grain follows hiccup repair (12149)             DIALOG (D11) here
// 25  hunt 3: latch timing fields show defaults and grey (12099)            DIALOG       here
// 26  hunt 3: legacy queue fold targets [queue] (12194)                     BOTH FILES   Restored2
// 27  hunt 3: remote discard folds like a load (12227)                      DIALOG       Restored2
// 28  hunt 3: retired even rates say what they map to (12129)               DIALOG       here
// 29  hunt2 startup controls write parser spellings (11542)                 DIALOG       Restored2
// 30  hunt2 subtitle detection fields (11604)                               BILL-WINDOW  Restored2
// 31  inherited Picture fields and greyed render ahead (11973)              DIALOG       here
// 32  inherited buttons and reorganised sections (2343)                     DIALOG       here
// 33  intent remainder group (2224)                                         DIALOG       here
// 34  interpolation buttons (2050)                                          DIALOG       here
// 35  load writes nothing unrequested (11018)                               BOTH FILES   Restored2
// 36  motion slider per rule profile (2504)                                 DIALOG       here
// 37  named profile falls back to built-in default (10724)                  BOTH FILES   here
// 38  pages are addressed by name (10814)                                   BOTH FILES   Restored2
// 39  pathway flip refreshes the queue page (3104)                          BILL-WINDOW  Restored2
// 40  picture slider presets (1856)                                         DIALOG       here
// 41  profile boolean can be unset (11766)                                  DIALOG       here
// 42  profile rewrites are backed-up load migrations (12009)                BOTH FILES   Restored2
// 43  queue frame-rate rule is a plain control (2806)                       DIALOG       Restored2
// 44  queue target by frames or time (2400)                                 DIALOG       Restored2
// 45  queue target delay is on the queue page (2868)                        DIALOG       Restored2
// 46  queue use mode and low-latency path (2430)                            DIALOG       Restored2
// 47  render-ahead controls show defaults and save (11890)                  DIALOG       here
// 48  renderer cards show defaults and round-trip (489)                     DIALOG       here
// 49  retired renderer settings survive config save and reopen (920)        BOTH FILES   here
// 50  reveal reloads an out-of-band edit (10747)                            DIALOG       Restored2
// 51  save asks when the file changed on disk (10765)                       BOTH FILES   Restored2
// 52  separated profiles keep a Tone Mapping profile under quality
//     retirement (lambda, 6071)                                             BILL-WINDOW  Restored2
// 53  shader add-ons list (1949)                                            DIALOG       Restored2
// 54  shader settings come from the shader file (3134)                      DIALOG       Restored2
// 55  shortcut conflicts block Apply (7180)                                 DIALOG       Restored2
// 56  temporal dither buttons (2013)                                        DIALOG       here
// 57  unfocused number boxes ignore the wheel (11937)                       DIALOG       here
// 58  unsaved edits ask on close and exit (11793)                           BOTH FILES   Restored2
//
// Port notes (where the c9a7 / end-state architecture changes HOW, not WHAT, a test checks):
// - Round 3 (rule 32, no per-feature hooks in Bill's files): #4's live switch, #53 / #54's shader panel and #55's
//   shortcut check live in the VP-V dialog (vpv.profile.live_toggle, vpv.shader.*, the dialog's Save); each test also
//   asserts Bill's window gained none of them.
// - VP-V toggles (vpv-tiers.json "toggles", K::Toggle rows) are reached through their ONE control: the VP-V card
//   control "vpv.<unit>.<key>" (or, once H3 lands, whichever single widget carries the key). Their checkbox-over-a-
//   hidden-combo rows (intent_content.check, intent_motion.check, ambient_adapt.check) and the interpolation radio
//   buttons belonged to the staged duplicate row; the tests assert the same choices on the one control.
// - #10 / #16: the D11-removed fixture `dither_vectors: own` is replaced by the live VP-V choice `dejudder_gate:
//   period` (same kind: a renderer-profile choice the describe export reports).
// - #24: D11 end state: no grain choice is offered; Fill dropped frames still greys / ungreys its live dependants.

#include "VpvRestoredTestSupport.h"

#include <VP-V/modules/control/config/config_pages/VpvOrganisation.h>
#include <VP-V/modules/control/config/config_pages/VpvSection.h>
#include <VP-V/modules/control/config/config_pages/VpvTierTable.generated.h>
#include <RendererProfileConfig.h>

#include <QAction>
#include <QCheckBox>
#include <QDoubleSpinBox>
#include <QRadioButton>
#include <QRegularExpression>
#include <QSlider>
#include <QSpinBox>
#include <QToolButton>
#include <QValidator>
#include <QWheelEvent>

#include <windows.h>

#include <cmath>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace
{
	using namespace VpvRestored;

	QListWidget* rendererProfiles(QDialog& dlg)
	{
		return requireControl<QListWidget>(dlg, QStringLiteral("config.vprenderer.profiles"));
	}

	void selectProfileRow(QDialog& dlg, int row)
	{
		QListWidget* profiles = rendererProfiles(dlg);
		require(row < profiles->count(), "the renderer profile list is shorter than the fixture");
		profiles->setCurrentRow(row);
		QCoreApplication::processEvents();
	}

	bool isToggleKey(const QString& key)
	{
		for (const Vpv::Unit& unit : Vpv::TierTable().units)
			for (const Vpv::Toggle& toggle : unit.toggles)
				if (key == QString::fromLatin1(toggle.key))
					return true;
		return false;
	}

	// The ONE control of a renderer-profile key in the dialog: a VP-V toggle's card control "vpv.<unit>.<key>"
	// (the live control while a staged duplicate still exists), otherwise the profile row "config.vprenderer.<key>".
	template <typename T>
	T* keyControl(QDialog& dlg, const QString& key)
	{
		const QRegularExpression card(QStringLiteral("^vpv\\.[^.]+\\.%1$").arg(QRegularExpression::escape(key)));
		const QList<T*> cards = dlg.findChildren<T*>(card);
		require(cards.size() <= 1, ("more than one VP-V card control for " + S(key)).c_str());
		if (!cards.isEmpty())
			return cards.front();
		return requireControl<T>(dlg, QStringLiteral("config.vprenderer.") + key);
	}

	QByteArray sectionBlock(const QByteArray& text, const QByteArray& header)
	{
		const int at = text.toLower().indexOf(header.toLower());
		if (at < 0)
			return QByteArray();
		const int next = text.indexOf("\n[", at + 1);
		return next < 0 ? text.mid(at) : text.mid(at, next - at + 1);
	}

	bool inCardBody(QDialog& dlg, QWidget* widget, const char* body)
	{
		auto* card = dlg.findChild<QWidget*>(QString::fromLatin1(body));
		return widget && card && card->isAncestorOf(widget);
	}

	// ---------------------------------------------------------------------------------------------------------------

	void testRendererCardsShowDefaultsAndRoundTrip()
	{
		// Audit 2026-10-14c: unset settings show the renderer's real defaults, only what applies is shown, and
		// Apply / reopen keeps every edit while the rest of the configuration stays as it was.
		QTemporaryDir dir;
		const QByteArray original = "# a comment that stays\n[vprenderer.Cinema]\nsdr_target_nits: 100 # kept\nsdr_black_nits: 0\n"
			"peak_detection: high_quality\ncontrast_recovery: 0.3\n[vprenderer.scaling.Default]\nupscaler: ewa_lanczossharp\n"
			"downscaler: hermite\nsigmoid: on\ndeband_strength: default\ndithering: blue_noise\ndisplay_bit_depth: output\n";
		const QString path = writeSplit(dir, original);
		const QString vpv = vpvPathFor(path);
		const QByteArray hostBefore = readBytes(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			selectProfileRow(dlg, 0);
			auto* tolerance = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.dejudder_match_tolerance"));
			require(tolerance->text().isEmpty() && tolerance->placeholderText() == QStringLiteral("4.5"),
				("An unset match tolerance does not show its default 4.5: '" + S(tolerance->text()) + "'").c_str());
			auto* fade = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.dejudder_fade_match"));
			require(fade->currentIndex() == 0 && fade->itemText(0).contains(QStringLiteral("On"), Qt::CaseInsensitive),
				("An unset fade match does not say its default (on): " + S(fade->itemText(0))).c_str());
			auto* capture = keyControl<QComboBox>(dlg, QStringLiteral("capture_path"));
			require(capture->itemText(0).contains(QStringLiteral("gpu"), Qt::CaseInsensitive),
				("An unset capture path does not say its default (gpu): " + S(capture->itemText(0))).c_str());
			auto* strength = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.dejudder_strength"));
			auto* rolloff = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.dejudder_motion_rolloff"));
			auto* rollLo = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.dejudder_roll_lo"));
			require(!rowShown(rolloff), "Strength shaping shows with the de-judder off");
			strength->setText(QStringLiteral("0.25"));
			require(rowShown(rolloff) && !rowShown(rollLo), "With a strength: the strobing switch, not its values (it is off)");
			selectComboData(rolloff, QStringLiteral("on"));
			require(rowShown(rollLo), "The strobing values do not show with the switch on");
			require(!rowShown(requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.dejudder_est_split_sad"))),
				"The split threshold shows with splitting off (the default)");
			auto* motionLo = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.dejudder_motion_scale_lo"));
			auto* motionHi = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.dejudder_motion_scale_hi"));
			motionLo->setText(QStringLiteral("2"));
			motionHi->setText(QStringLiteral("1"));
			require(motionHi->property("pairWarning").toBool(), "A motion scale 'to' below its 'from' is not flagged");
			motionHi->setText(QString());
			motionLo->setText(QString());
			require(!motionHi->property("pairWarning").toBool(), "Negative control: cleared motion scales are still flagged");
			auto* shape = keyControl<QComboBox>(dlg, QStringLiteral("sdr_tone_shape"));
			auto* kneeStart = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.sdr_knee_start"));
			require(!kneeStart->isEnabled(), "The knee start is offered with the SDR shape off");
			selectComboData(shape, QStringLiteral("knee"));
			require(kneeStart->isEnabled(), "The knee start is not offered with the knee");
			selectComboData(capture, QStringLiteral("gpu"));
			selectComboData(fade, QStringLiteral("off"));
			saveVpv(dlg);
		}
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			selectProfileRow(dlg, 0);
			require(requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.dejudder_strength"))->text() == QStringLiteral("0.25"),
				"The strength did not survive Apply and reopen");
			require(keyControl<QComboBox>(dlg, QStringLiteral("capture_path"))->currentData().toString() == QStringLiteral("gpu"),
				"The capture path did not survive Apply and reopen");
			require(keyControl<QComboBox>(dlg, QStringLiteral("sdr_tone_shape"))->currentData().toString() == QStringLiteral("knee"),
				"The SDR shape did not survive Apply and reopen");
			require(requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.dejudder_fade_match"))->currentData().toString() ==
				QStringLiteral("off"), "The fade match did not survive Apply and reopen");
			require(requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.dejudder_motion_rolloff"))->currentData().toString() ==
				QStringLiteral("on"), "The strobing switch did not survive Apply and reopen");
		}
		require(readBytes(path) == hostBefore, "A VP-V save changed VideoProcessor.cfg (the comment and the kept line live there)");
		const QByteArray saved = readText(vpv);
		for (const char* edited : { "dejudder_strength: 0.25", "dejudder_motion_rolloff: on", "sdr_tone_shape: knee",
				"capture_path: gpu", "dejudder_fade_match: off" })
			require(saved.contains(edited), (QByteArray("An edit was not saved to vpv.cfg: ") + edited).constData());
		int rendererKeys = 0;
		for (const QByteArray& line : saved.split('\n'))
		{
			const bool counted = line.startsWith("dejudder_") || line.startsWith("sdr_") || line.startsWith("capture_") ||
				line.startsWith("adaptive_") || line.startsWith("dither_") || line.startsWith("occlusion_");
			if (counted)
				++rendererKeys;
		}
		require(rendererKeys == 5, ("Renderer keys other than the five edits were written:\n" + saved).constData());
	}

	void testEveryNewRendererControlReachesVp()
	{
		// Owner 2026-10-14: every new or moved renderer control writes the key and value VP reads.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer.Cinema]\nquality: high\n");
		const QString vpv = vpvPathFor(path);
		const QByteArray hostBefore = readBytes(path);
		struct Edit { const char* key; const char* value; bool choice; };
		const Edit edits[] = {
			{ "capture_path", "gpu", true }, { "dejudder_strength", "0.25", false }, { "dejudder_strength_even", "0.5", false },
			{ "dejudder_even_rates", "whole_and_1001", true }, { "dejudder_motion_rolloff", "on", true },
			{ "dejudder_roll_lo", "6", false }, { "dejudder_roll_hi", "20", false }, { "dejudder_roll_floor", "0.3", false },
			{ "dejudder_object_strength", "0.5", false }, { "dejudder_fade_floor", "0.2", false },
			{ "dejudder_fade_match", "off", true }, { "dejudder_match_tolerance", "5", false },
			{ "dejudder_frame_trust", "0.3", false }, { "dejudder_est_gate", "off", true },
			{ "dejudder_global_prior", "off", true }, { "dejudder_vector_smooth", "off", true },
			{ "dejudder_motion_scale_lo", "0.5", false }, { "dejudder_motion_scale_hi", "2", false },
			{ "dejudder_trust_scale", "0.5", false }, { "dejudder_est_lambda", "1", false },
			{ "dejudder_est_candidates", "off", true }, { "dejudder_est_qpel", "off", true },
			{ "dejudder_est_still_zero", "off", true },
			{ "dejudder_est_split_sad", "6", false }, { "dejudder_est_split", "on", true },
			{ "dejudder_search_range", "6", false }, { "dejudder_global_two", "off", true },
			{ "dejudder_texture_tolerance", "0.5", false }, { "dejudder_consistency_px", "3", false },
			{ "dejudder_cut_histogram", "0.4", false }, { "dejudder_regional_hold", "off", true },
			{ "dejudder_pixel_trust_lo", "2", false }, { "dejudder_pixel_trust_hi", "7", false },
			{ "dejudder_landing_check", "off", true }, { "dejudder_pixel_trust", "off", true },
			{ "dejudder_pulldown", "on", true },
			{ "dv_tunnel_gpu_unpack", "off", true }, { "dv_trims", "off", true }, { "dv_tone_mapping", "dolby_style", true },
			{ "dejudder_verify_share", "0.3", false },
			{ "dejudder_verify", "on", true }, { "dejudder_low_res", "search", true },
			{ "dejudder_estimate_ahead", "off", true }, { "dejudder_hold_feather_px", "3", false },
			{ "dejudder_hold_hysteresis", "3", false }, { "dejudder_taper_sad", "9", false },
			{ "dejudder_block_taper", "on", true }, { "dejudder_warp_stage", "source", true },
			{ "dejudder_occlusion_fill", "on", true }, { "occlusion_mask", "on", true },
			{ "repeat_render_reuse", "on", true },
			{ "dither_grain_tolerance_scale", "2", false }, { "dejudder_gate", "period", true },
			{ "sdr_tone_shape", "knee", true }, { "sdr_white_headroom", "0.1", false }, { "sdr_knee_start", "0.7", false },
			{ "sdr_knee_strength", "0.6", false }, { "sdr_contrast_recovery", "1.2", false },
			{ "adaptive_downscale", "on", true }, { "adaptive_upscale", "on", true }, { "upscale_light", "gamma", true },
			{ "fbo_float32", "on", true }, { "queue_timing_fixes", "off", true }, { "efficiency_fixes", "off", true } };
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			selectProfileRow(dlg, 0);
			for (const char* section : { "rendererSection.dejudder", "rendererSection.dejudderEstimation" })
				if (auto* toggle = dlg.findChild<QToolButton*>(QString::fromLatin1(section)))
					toggle->setChecked(true);
			for (const Edit& edit : edits)
			{
				const QString key = QString::fromLatin1(edit.key);
				if (edit.choice)
					selectComboData(keyControl<QComboBox>(dlg, key), QString::fromLatin1(edit.value));
				else
					keyControl<QLineEdit>(dlg, key)->setText(QString::fromLatin1(edit.value));
			}
			// The frame-rate rule on a rendering profile (VP-V > System > Profile use card).
			auto* useProfiles = requireControl<QListWidget>(dlg, QStringLiteral("vpv.profileUse.vprenderer.profiles"));
			require(selectSection(useProfiles, rendererProfiles(dlg)->item(0)->data(Qt::UserRole).toString()),
				"the Profile use card does not list the Cinema profile");
			requireControl<QDoubleSpinBox>(dlg, QStringLiteral("config.vprenderer.rate_rule_fps"))->setValue(59.0);
			requireControl<QCheckBox>(dlg, QStringLiteral("config.vprenderer.rate_rule"))->setChecked(true);
			QCoreApplication::processEvents();
			saveVpv(dlg);
		}
		require(readBytes(path) == hostBefore, "the VP-V save changed VideoProcessor.cfg");
		ConfigFile config;
		require(config.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "The saved vpv.cfg did not load");
		std::string error;
		require(Vpv::SidecarConfig::ValidateVpvConfig(config, error), ("VP rejects the saved renderer settings: " + error).c_str());
		std::string cinema;
		for (const std::string& section : config.GetSectionNames())
			if (ConfigFile::NormalizeName(section) == "vprenderer.cinema")
				cinema = section;
		require(!cinema.empty(), ("The Cinema profile is missing from vpv.cfg:\n" + readText(vpv)).constData());
		for (const Edit& edit : edits)
		{
			std::string value;
			const bool found = config.TryGetString(cinema, edit.key, value);
			require(found && value == edit.value, (std::string("VP does not read ") + edit.key + " = " + edit.value +
				" (got '" + (found ? value : std::string("unset")) + "')").c_str());
		}
		std::string rule;
		require(config.TryGetString(cinema, "when", rule) && rule == "${cadence} > 59",
			("The frame-rate rule is not the profile's: " + rule).c_str());
	}

	// The renderer DLL's settings description for one configuration (fresh folder per call: ConfigFile caches a
	// load by file identity).
	std::map<std::string, std::string> describeSettings(const QByteArray& vpvProfileBody)
	{
		const QString folder = QCoreApplication::applicationDirPath();
		const std::string dllPath = QDir::toNativeSeparators(folder).toStdString() + "\\vprenderer\\VideoProcessorVPRenderer.dll";
		HMODULE dll = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
		require(dll != nullptr, ("cannot load " + dllPath).c_str());
		using Describe = int(__cdecl*)(const char*, char*, int);
		const auto describe = reinterpret_cast<Describe>(GetProcAddress(dll, "VideoProcessorLibplaceboDescribeSettingsForTest"));
		require(describe != nullptr, "the renderer DLL has no settings description");
		QTemporaryDir run;
		const QString host = writePair(run, "[vprenderer]\nquality: high\n",
			vpvProfileBody.isEmpty() ? QByteArray() : QByteArray("[vprenderer]\n") + vpvProfileBody);
		std::vector<char> text(1 << 20);
		const int described = describe(QDir::toNativeSeparators(host).toStdString().c_str(), text.data(), static_cast<int>(text.size()));
		require(described > 0, "the renderer could not describe the settings");
		std::map<std::string, std::string> values;
		std::istringstream in(text.data());
		for (std::string line; std::getline(in, line);)
		{
			if (!line.empty() && line.back() == '\r')
				line.pop_back();
			const size_t equals = line.find('=');
			if (equals != std::string::npos)
				values[line.substr(0, equals)] = line.substr(equals + 1);
		}
		return values;
	}

	void testConfigKeysActivateTheRendererAndMatcherSettings()
	{
		// Owner 2026-10-14: every Config key reaches the setting the renderer and the de-judder matcher actually use -
		// through the renderer DLL's own loader (vpv.cfg beside VideoProcessor.cfg) and the matcher mapping.
		const std::map<std::string, std::string> set = describeSettings(
			"capture_path: gpu\nsource_range: limited\nsource_resolution: 900\ndejudder_strength: 0.25\ndejudder_strength_even: 0.5\n"
			"dejudder_even_rates: whole_and_1001\n"
			"dejudder_motion_rolloff: on\ndejudder_roll_lo: 6\ndejudder_roll_hi: 20\ndejudder_roll_floor: 0.3\n"
			"dejudder_object_strength: 0.5\ndejudder_fade_floor: 0.2\ndejudder_fade_match: off\n"
			"dejudder_match_tolerance: 5\ndejudder_frame_trust: 0.3\ndejudder_est_gate: off\ndejudder_global_prior: off\n"
			"dejudder_vector_smooth: off\ndejudder_motion_scale_lo: 0.5\ndejudder_motion_scale_hi: 2\n"
			"dejudder_trust_scale: 0.5\ndejudder_est_lambda: 1\ndejudder_est_candidates: off\ndejudder_est_qpel: off\n"
			"dejudder_est_still_zero: off\n"
			"dejudder_est_split_sad: 6\ndejudder_est_split: on\ndejudder_search_range: 6\ndejudder_global_two: off\n"
			"dejudder_texture_tolerance: 0.5\ndejudder_consistency_px: 3\ndejudder_cut_histogram: 0.4\n"
			"dejudder_regional_hold: off\ndejudder_pixel_trust_lo: 2\ndejudder_pixel_trust_hi: 7\ndejudder_pixel_trust: off\n"
			"dejudder_landing_check: off\ndejudder_pulldown: on\n"
			"dejudder_verify_share: 0.3\ndejudder_verify: on\ndejudder_low_res: search\ndejudder_estimate_ahead: off\n"
			"dejudder_hold_feather_px: 3\ndejudder_hold_hysteresis: 3\ndejudder_taper_sad: 9\ndejudder_block_taper: on\n"
			"dejudder_warp_stage: source\ndejudder_occlusion_fill: on\nocclusion_mask: on\n"
			"dither_grain_tolerance_scale: 2\ndejudder_gate: period\nsdr_tone_shape: knee\nsdr_white_headroom: 0.1\n"
			"sdr_knee_start: 0.7\nsdr_knee_strength: 0.6\nsdr_contrast_recovery: 1.2\nadaptive_downscale: on\n"
			"adaptive_upscale: on\nupscale_light: gamma\nfbo_float32: on\n");
		const std::pair<const char*, const char*> expected[] = {
			{ "capture_path", "gpu" }, { "source_range", "limited" }, { "source_resolution", "900" }, { "dejudder_strength", "0.25" },
			{ "dejudder_strength_even", "0.5" },
			{ "dejudder_even_includes_1001", "1" }, { "dejudder_warp_rendered", "0" }, { "dejudder_estimate_ahead", "0" },
			{ "occlusion_mask", "1" }, { "dejudder_gate", "period" }, { "dither_grain_tolerance_scale", "2" },
			{ "sdr_knee", "1" }, { "sdr_headroom", "0.1" }, { "sdr_knee_start", "0.7" }, { "sdr_knee_strength", "0.6" },
			{ "sdr_recovery", "1.2" }, { "adaptive_downscale", "1" }, { "adaptive_upscale", "1" },
			{ "upscale_light", "gamma" }, { "fbo_float32", "1" },
			{ "matcher.matchTolerance", "5" }, { "matcher.minTrustedShare", "0.3" }, { "matcher.globalPrior", "0" },
			{ "matcher.vectorSmooth", "0" }, { "matcher.motionScaleLo", "0.5" }, { "matcher.motionScaleHi", "2" },
			{ "matcher.trustScaleFull", "0.5" }, { "matcher.occlusionFill", "1" }, { "matcher.estCandidates", "0" },
			{ "matcher.estLambda", "1" }, { "matcher.estQpel", "0" }, { "dejudder_est_still_zero", "0" }, { "matcher.estGate", "0" },
			{ "matcher.estSplit", "1" },
			{ "matcher.estSplitSad", "6" }, { "matcher.motionRolloff", "1" }, { "matcher.rollLo", "6" },
			{ "matcher.rollHi", "20" }, { "matcher.rollFloor", "0.3" }, { "matcher.objectStrength", "0.5" },
			{ "matcher.textureTolerance", "0.5" }, { "matcher.globalTwo", "0" }, { "matcher.regionalHold", "0" },
			{ "matcher.cutHistogram", "0.4" }, { "matcher.coarseRange", "6" }, { "matcher.consistencyPixels", "3" },
			{ "matcher.fadeMatch", "0" }, { "matcher.fadeFloor", "0.2" }, { "matcher.verifyPixels", "1" },
			{ "matcher.verifyShare", "0.3" }, { "matcher.pixelTrust", "0" }, { "matcher.pixelTrustLo", "2" },
			{ "matcher.pixelTrustHi", "7" }, { "matcher.landingCheck", "0" }, { "dejudder_pulldown", "1" }, { "matcher.lowRes", "1" },
			{ "matcher.lowResAll", "0" },
			{ "matcher.holdFeatherPx", "3" }, { "matcher.holdHysteresis", "3" }, { "matcher.blockTaper", "1" },
			{ "matcher.taperSad", "9" } };
		for (const auto& entry : expected)
		{
			const auto found = set.find(entry.first);
			const std::string got = found == set.end() ? std::string("(missing)") : found->second;
			require(got == entry.second, (std::string("configured ") + entry.first + " not active: got " + got + ", want " +
				entry.second).c_str());
		}
		// Unset: the defaults Config shows (rendered path, fade match and pixel trust on, split off, standard).
		const std::map<std::string, std::string> unset = describeSettings(QByteArray());
		const std::pair<const char*, const char*> defaults[] = {
			{ "capture_path", "gpu" }, { "source_range", "auto" }, { "source_resolution", "auto" }, { "dejudder_warp_rendered", "1" },
			{ "matcher.fadeMatch", "1" }, { "matcher.pixelTrust", "1" }, { "matcher.landingCheck", "1.5" }, { "matcher.pictureArea", "1" },
			{ "dejudder_pulldown", "0" }, { "matcher.estSplit", "0" }, { "matcher.lowResAll", "1" },
			{ "matcher.matchTolerance", "4.5" }, { "matcher.textureTolerance", "0.25" }, { "matcher.globalTwo", "1" },
			{ "matcher.regionalHold", "1" }, { "matcher.verifyPixels", "0" }, { "matcher.motionRolloff", "0" },
			{ "sdr_knee", "0" }, { "adaptive_downscale", "0" }, { "occlusion_mask", "0" }, { "dejudder_gate", "auto" } };
		for (const auto& entry : defaults)
		{
			const auto found = unset.find(entry.first);
			const std::string got = found == unset.end() ? std::string("(missing)") : found->second;
			require(got == entry.second, (std::string("the default of ") + entry.first + " differs from what Config shows: " + got).c_str());
		}
		// Occlusion fill is ignored with the rendered warp (as Config greys it).
		require(describeSettings("dejudder_occlusion_fill: on\n").at("matcher.occlusionFill") == "0",
			"occlusion fill reaches the matcher with the rendered warp");
	}

	// Pruning 2026-10-17 (RetiredSettings.h): a configuration holding retired keys and values opens, saves and still
	// loads in VP; Config keeps them as written (configuration is user data) - in whichever file holds them.
	void testRetiredRendererSettingsSurviveConfigSaveAndReopen()
	{
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer]\nsdr_target_nits: 100\nfix_scene_cooldown: off\n"
			"[vprenderer.Cinema]\nquality: high\ndejudder_picture_area: off\ndither_vectors_new_frame: off\n"
			"adaptive_faithful: polar\ndejudder_even_rates: 30_and_29.97\n");
		const QString vpv = vpvPathFor(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			selectProfileRow(dlg, 0);
			requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.dejudder_strength"))->setText(QStringLiteral("0.3"));
			saveVpv(dlg);
			requireControl<QLineEdit>(window, QStringLiteral("config.vprenderer.sdr_target_nits"))->setText(QStringLiteral("120"));
			saveBill(window);
		}
		ConfigFile host;
		require(host.Load(path.toStdString(), ConfigFile::ReadPolicy::Fresh), "Saved VideoProcessor.cfg failed to reload");
		RendererProfileConfig::Model model;
		std::string error;
		require(RendererProfileConfig::Read(host, model, error), ("VP rejects VideoProcessor.cfg after the saves: " + error).c_str());
		ConfigFile side;
		require(side.Load(vpv.toStdString(), ConfigFile::ReadPolicy::Fresh), "Saved vpv.cfg failed to reload");
		require(Vpv::SidecarConfig::ValidateVpvConfig(side, error), ("VP rejects vpv.cfg after the saves: " + error).c_str());
		const QByteArray both = readText(path) + "\n" + readText(vpv);
		for (const char* kept : { "fix_scene_cooldown: off", "dejudder_picture_area: off", "dither_vectors_new_frame: off",
				"adaptive_faithful: polar", "dejudder_even_rates: 30_and_29.97" })
			require(both.count(kept) == 1, (std::string("Config dropped, changed or duplicated ") + kept).c_str());
		require(readText(vpv).contains("dejudder_strength: 0.3"), "Negative control: the VP-V edit was not saved");
	}

	void testPictureSliderPresets()
	{
		// Owner 2026-10-16: the Picture slider moves auto's evidence; an edit shows Custom; Reset / Default / the field
		// resets restore; the freehand boxes clamp; saved and read back.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer.Cinema]\nquality: high\n[vprenderer.Other]\nsource_resolution: 1080\n");
		const QString vpv = vpvPathFor(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			auto* slider = requireControl<QSlider>(dlg, QStringLiteral("config.vprenderer.picture_preset"));
			auto* name = requireControl<QLabel>(dlg, QStringLiteral("config.vprenderer.picture_preset_name"));
			auto* reset = requireControl<QPushButton>(dlg, QStringLiteral("config.vprenderer.picture_preset_reset"));
			auto* mode = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.source_resolution"));
			auto* clarity = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.source_resolution_auto_min_confidence"));
			auto* seconds = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.source_resolution_evidence_seconds"));
			auto* shots = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.source_resolution_evidence_shots"));
			require(slider->minimum() == 1, "the picture slider offers its own Off (the Scaling tier owns it)");
			selectProfileRow(dlg, 1);
			require(name->text() == QStringLiteral("Custom"), ("A fixed 1080 is not shown as Custom: " + S(name->text())).c_str());
			selectProfileRow(dlg, 0);
			require(name->text().startsWith(QStringLiteral("Standard (default)")) && slider->value() == 2,
				("The default profile with no keys is not shown as the default Standard: " + S(name->text())).c_str());
			struct Row { int position; const char* mode; const char* clarity; const char* seconds; const char* shots; const char* label; };
			const Row rows[] = {
				{ 1, "auto", "0.9", "20", "4", "Cautious" },
				{ 2, "auto", "0.8", "10", "3", "Standard" },
				{ 3, "auto", "0.7", "5", "2", "Fast" } };
			for (const Row& r : rows)
			{
				slider->setValue(r.position);
				QCoreApplication::processEvents();
				const std::string at = std::string("position ") + r.label + ": ";
				require(mode->currentData().toString() == QLatin1String(r.mode), (at + "source_resolution " + S(mode->currentData().toString())).c_str());
				require(clarity->text() == QLatin1String(r.clarity) && seconds->text() == QLatin1String(r.seconds) &&
					shots->text() == QLatin1String(r.shots), (at + "evidence " + S(clarity->text()) + " " + S(seconds->text()) + " " +
					S(shots->text())).c_str());
				require(name->text().startsWith(QLatin1String(r.label)), (at + "label " + S(name->text())).c_str());
			}
			slider->setValue(2);
			shots->setText(QStringLiteral("5"));
			QCoreApplication::processEvents();
			require(name->text() == QStringLiteral("Custom") && slider->value() == 2, "Editing a key did not show Custom (slider kept)");
			reset->click();
			QCoreApplication::processEvents();
			require(shots->text() == QStringLiteral("3") && name->text().startsWith(QStringLiteral("Standard")),
				"Reset to preset did not restore Standard");
			seconds->setText(QStringLiteral("500"));
			QMetaObject::invokeMethod(seconds, "editingFinished");
			shots->setText(QStringLiteral("2.6"));
			QMetaObject::invokeMethod(shots, "editingFinished");
			QCoreApplication::processEvents();
			require(seconds->text() == QStringLiteral("120"), ("500 s was not clamped to 120: " + S(seconds->text())).c_str());
			require(shots->text() == QStringLiteral("3"), ("2.6 shots was not rounded to a whole 3: " + S(shots->text())).c_str());
			QAction* secondsReset = nullptr;
			for (QAction* action : seconds->actions())
				if (action->objectName().endsWith(QStringLiteral(".reset")))
					secondsReset = action;
			require(secondsReset != nullptr, "The field has no reset");
			secondsReset->trigger();
			QCoreApplication::processEvents();
			require(seconds->text() == QStringLiteral("10"), ("The field reset did not restore Standard's 10: " + S(seconds->text())).c_str());
			require(seconds->accessibleDescription().contains(QStringLiteral("2-120")), "No allowed range noted for the field");
			slider->setValue(3);
			requireControl<QPushButton>(dlg, QStringLiteral("config.vprenderer.picture_preset_default"))->click();
			QCoreApplication::processEvents();
			require(slider->value() == 2 && mode->currentData().toString() == QStringLiteral("auto") &&
				shots->text() == QStringLiteral("3") && name->text().startsWith(QStringLiteral("Standard")), "Default did not restore Standard");
			slider->setValue(3);
			QCoreApplication::processEvents();
			require(vpvApply(dlg)->isEnabled(), "Picture edits did not enable Apply");
			saveVpv(dlg);
		}
		const QByteArray saved = readText(vpv);
		for (const char* expected : { "source_resolution_auto_min_confidence: 0.7", "source_resolution_evidence_seconds: 5",
				"source_resolution_evidence_shots: 2", "source_resolution: 1080" })
			require(saved.contains(expected), (QByteArray("Picture setting not saved to vpv.cfg: ") + expected).constData());
		ConfigEditorWindow reopened(path, 0, true);
		QDialog& again = openVpv(reopened);
		selectProfileRow(again, 0);
		require(requireControl<QSlider>(again, QStringLiteral("config.vprenderer.picture_preset"))->value() == 3 &&
			requireControl<QLabel>(again, QStringLiteral("config.vprenderer.picture_preset_name"))->text().startsWith(QStringLiteral("Fast")),
			"A reopened Config does not show the saved Fast");
	}

	void testMotionSliderPerRuleProfile()
	{
		// Owner 2026-10-16: each rule-chosen profile keeps its own slider position (24p at Cinema, 30p at Natural).
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer.Cinema]\nquality: high\n[vprenderer.Doc30]\nwhen: $source_rate > 29\nquality: high\n"
			"[vprenderer.Film24]\nwhen: $source_rate < 25\nquality: high\n");
		const QString vpv = vpvPathFor(path);
		const QByteArray hostBefore = readBytes(path);
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			QListWidget* profiles = rendererProfiles(dlg);
			auto* slider = requireControl<QSlider>(dlg, QStringLiteral("config.vprenderer.motion_preset"));
			const int doc = rowOfText(profiles, QStringLiteral("Doc30"));
			const int film = rowOfText(profiles, QStringLiteral("Film24"));
			require(doc >= 0 && film >= 0, "the rule profiles are not listed in the VP-V dialog");
			selectProfileRow(dlg, doc);
			slider->setValue(3);
			selectProfileRow(dlg, film);
			require(requireControl<QLabel>(dlg, QStringLiteral("config.vprenderer.motion_preset_name"))->text().startsWith(QStringLiteral("Not set")),
				"The other profile is not independent");
			slider->setValue(2);
			QCoreApplication::processEvents();
			selectProfileRow(dlg, doc);
			require(slider->value() == 3, "Switching back lost the 30p profile's Natural");
			saveVpv(dlg);
		}
		require(readBytes(path) == hostBefore, "the VP-V save changed VideoProcessor.cfg (the profile rules live there)");
		const QByteArray saved = readText(vpv);
		const QByteArray docBlock = sectionBlock(saved, "[vprenderer.Doc30]");
		const QByteArray filmBlock = sectionBlock(saved, "[vprenderer.Film24]");
		require(!docBlock.isEmpty() && !filmBlock.isEmpty(), ("the rule profiles were not saved to vpv.cfg:\n" + saved).constData());
		require(docBlock.contains("dejudder_strength_even: 0.5") && docBlock.contains("dejudder_strength: 0.4"),
			"The 30p profile did not save Natural");
		require(filmBlock.contains("dejudder_strength: 0.25") && !filmBlock.contains("dejudder_strength_even: 0.5"),
			"The 24p profile did not save Cinema");
		const QByteArray host = readText(path);
		require(host.contains("when: $source_rate > 29") && host.contains("when: $source_rate < 25"), "a profile rule was lost");
	}

	void testTemporalDitherButtons()
	{
		// Owner 2026-10-16: the dither as one exclusive choice (Off / libplacebo / VP temporal), saved as temporal_dither.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer.Cinema]\nquality: high\n[vprenderer.Other]\ntemporal_dither: libplacebo\n");
		const QString vpv = vpvPathFor(path);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		auto* off = requireControl<QRadioButton>(dlg, QStringLiteral("config.vprenderer.temporal_dither.off"));
		auto* libplacebo = requireControl<QRadioButton>(dlg, QStringLiteral("config.vprenderer.temporal_dither.libplacebo"));
		auto* sigma = requireControl<QRadioButton>(dlg, QStringLiteral("config.vprenderer.temporal_dither.sigma_delta"));
		auto* value = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.temporal_dither"));
		selectProfileRow(dlg, 1);
		require(libplacebo->isChecked() && !off->isChecked() && !sigma->isChecked(), "the saved libplacebo is not shown");
		selectProfileRow(dlg, 0);
		require(!off->isChecked() && !libplacebo->isChecked() && !sigma->isChecked() &&
			requireControl<QRadioButton>(dlg, QStringLiteral("config.vprenderer.temporal_dither.auto"))->isChecked(),
			"an unset profile does not show Auto");
		require(dlg.findChild<QWidget*>(QStringLiteral("vpv.output.card.tier_keys.custom")) == nullptr,
			"Blueprint 5: output tier_keys card must no longer exist");
		require(inCardBody(dlg, sigma, "vpv.output.card.dither.body") && sigma->isEnabled() && off->isEnabled(),
			"temporal_dither is promoted onto Output > Main > Temporal dither and directly editable");
		sigma->click();
		QCoreApplication::processEvents();
		require(value->currentData().toString() == QStringLiteral("sigma_delta") && !libplacebo->isChecked(),
			"VP temporal did not set sigma_delta");
		off->click();
		QCoreApplication::processEvents();
		require(value->currentData().toString() == QStringLiteral("off") && !sigma->isChecked(), "the buttons are not exclusive");
		saveVpv(dlg);
		require(sectionBlock(readText(vpv), "[vprenderer.Cinema]").contains("temporal_dither: off"), "temporal_dither not saved to vpv.cfg");
	}

	void testInterpolationButtons()
	{
		// docs/VP-interpolator-50-60-plan.md: the 50/60p interpolation as one exclusive choice beside the motion source
		// (Off / Auto / Always; Hold / Blend), off and hold by default, the fallback and the classification greyed while it
		// is off; saved as interpolation / interpolation_fallback. (H3 end state: the choice is the key's ONE control.)
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer.Cinema]\nquality: high\n[vprenderer.Sports]\ninterpolation: auto\n"
			"interpolation_fallback: blend\n");
		const QString vpv = vpvPathFor(path);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		auto* mode = keyControl<QComboBox>(dlg, QStringLiteral("interpolation"));
		auto* fallback = keyControl<QComboBox>(dlg, QStringLiteral("interpolation_fallback"));
		auto* sourceClass = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.source_class"));
		auto* fillGaps = keyControl<QComboBox>(dlg, QStringLiteral("interpolation_fill_gaps"));
		for (const char* offered : { "off", "auto", "always" })
			require(mode->findData(QString::fromLatin1(offered)) >= 0, (std::string("interpolation does not offer ") + offered).c_str());
		for (const char* offered : { "hold", "blend" })
			require(fallback->findData(QString::fromLatin1(offered)) >= 0,
				(std::string("interpolation_fallback does not offer ") + offered).c_str());
		selectProfileRow(dlg, 0);
		require(mode->currentData().toString().isEmpty() || mode->currentData().toString() == QStringLiteral("off"),
			"off (the default) is not shown");
		require(mode->currentText().contains(QStringLiteral("off"), Qt::CaseInsensitive), "the default profile does not say Off");
		require(fallback->currentText().contains(QStringLiteral("hold"), Qt::CaseInsensitive), "hold (the default) is not shown");
		require(!sourceClass->isEnabled(), "the classification is not greyed with interpolation off");
		require(fillGaps->isEnabled() && !fillGaps->property("greyedOff").toBool(), "hiccup repair is greyed with interpolation off");
		selectProfileRow(dlg, 1);
		require(mode->currentData().toString() == QStringLiteral("auto") && fallback->currentData().toString() == QStringLiteral("blend"),
			"the saved auto / blend are not shown");
		require(sourceClass->isEnabled() && fillGaps->isEnabled(), "the options are greyed with interpolation on");
		pickOffered(mode, QStringLiteral("always"));
		pickOffered(fallback, QStringLiteral("hold"));
		saveVpv(dlg);
		const QByteArray sports = sectionBlock(readText(vpv), "[vprenderer.Sports]");
		require(sports.contains("interpolation: always") && sports.contains("interpolation_fallback: hold"),
			("interpolation not saved: " + sports).constData());
		pickOffered(mode, QStringLiteral("off"));
		require(mode->currentData().toString() == QStringLiteral("off") && !sourceClass->isEnabled(), "Off did not set interpolation off");
	}

	void testContentAdaptiveGroup()
	{
		// Intent interpreter item 1 (owner 2026-10-17): content recognition is off by default; its hold time is greyed
		// while it is off and a named profile inherits the switch. (H3 end state: intent_content's ONE control.)
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer]\nquality: high\n[vprenderer.Sports]\nintent_content_hold_seconds: 8\n");
		const QString vpv = vpvPathFor(path);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		auto* section = requireControl<QToolButton>(dlg, QStringLiteral("rendererSection.contentAdaptive"));
		require(section->text() == QStringLiteral("Experimental content-adaptive settings"), "the group heading is wrong");
		auto* mode = keyControl<QComboBox>(dlg, QStringLiteral("intent_content"));
		auto* hold = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.intent_content_hold_seconds"));
		require(!mode->toolTip().isEmpty() && mode->toolTip().contains(QStringLiteral("intent_content")),
			"the content recognition control does not name its key");
		selectProfileRow(dlg, 0);
		require(mode->currentData().toString().isEmpty() || mode->currentData().toString() == QStringLiteral("off"),
			"content recognition is not off by default");
		require(!hold->isEnabled(), "the hold time is not greyed with content recognition off");
		pickOffered(mode, QStringLiteral("on"));
		require(hold->isEnabled(), "turning content recognition on did not offer its hold time");
		hold->setText(QStringLiteral("6"));
		QCoreApplication::processEvents();
		saveVpv(dlg);
		const QByteArray saved = readText(vpv);
		require(saved.contains("intent_content: on") && saved.contains("intent_content_hold_seconds: 6"),
			("content recognition not saved: " + saved.left(400)).constData());
		selectProfileRow(dlg, 1);
		require(hold->text() == QStringLiteral("8"), "the named profile's hold time is not shown");
		require(hold->isEnabled(), "the named profile does not inherit the default profile's content recognition");
		selectProfileRow(dlg, 0);
		pickOffered(mode, QStringLiteral("off"));
		require(mode->currentData().toString() == QStringLiteral("off") && !hold->isEnabled(), "turning it off did not grey the hold time");
	}

	void testDetailRestoreControls()
	{
		// docs/VP-detail-restore.md: detail_pulse_stabilise, detail_pulse_cap, texture_restore and texture_restore_cap each
		// with a tooltip; the caps are greyed while their stage is off and snap to 0.05 within their range; round trip.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer]\nquality: high\n[vprenderer.Film]\ntexture_restore: statistical\n"
			"texture_restore_cap: 1.75\n");
		const QString vpv = vpvPathFor(path);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		auto* pulse = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.detail_pulse_stabilise"));
		auto* pulseCap = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.detail_pulse_cap"));
		auto* restore = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.texture_restore"));
		auto* restoreCap = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.texture_restore_cap"));
		auto* pulseFast = keyControl<QComboBox>(dlg, QStringLiteral("detail_pulse_fast"));
		for (QWidget* capField : std::initializer_list<QWidget*>{ pulseCap, restoreCap })
			require(inCardBody(dlg, capField, "vpv.repair.card.limits.body"), "a detail cap is outside Repair > Advanced > Limits");
		require(dlg.findChild<QWidget*>(QStringLiteral("vpv.repair.card.tier_keys.body")) == nullptr,
			"Blueprint 5: repair tier_keys card must no longer exist");
		for (QWidget* stage : std::initializer_list<QWidget*>{ pulse, restore })
			require(inCardBody(dlg, stage, "vpv.repair.card.restore.body") && stage->isEnabled(),
				"a detail stage is outside Repair > Main > Detail pulse and texture restore or not directly editable");
		for (QWidget* control : std::initializer_list<QWidget*>{ pulse, pulseCap, pulseFast, restore, restoreCap })
			require(!control->toolTip().trimmed().isEmpty(), "a detail control has no tooltip");
		require(pulse->toolTip().contains(QStringLiteral("never averaged")) ||
			pulse->toolTip().contains(QStringLiteral("nothing is copied"), Qt::CaseInsensitive),
			"the detail pulse tooltip does not say grain is kept per frame");
		require(restore->toolTip().contains(QStringLiteral("out-of-focus")) && restore->toolTip().contains(QStringLiteral("nothing is synthesised")),
			"the texture restore tooltip does not say it never adds detail out of focus or synthesises");
		require(pulse->toolTip().contains(QStringLiteral("source-resolution")) && restore->toolTip().contains(QStringLiteral("source-resolution")),
			"the tooltips do not say source-resolution detection is unchanged");
		require(pulse->toolTip().contains(QStringLiteral("GPU cost")) && restore->toolTip().contains(QStringLiteral("GPU cost")),
			"the tooltips have no cost class");
		selectProfileRow(dlg, 0);
		require(effectiveChoice(pulse) == QStringLiteral("off"), "detail pulse is not off by default");
		require(effectiveChoice(restore) == QStringLiteral("off"), "texture restore is not off by default");
		require(pulseFast->currentText().contains(QStringLiteral("on"), Qt::CaseInsensitive), "the detail pulse fast path is not on by default");
		require(!pulseCap->isEnabled() && !restoreCap->isEnabled(), "the caps are not greyed from the effective stage values");
		require(pulseCap->placeholderText() == QStringLiteral("1.35") && restoreCap->placeholderText() == QStringLiteral("1.50"),
			"the cap placeholders are not the defaults");
		selectProfileRow(dlg, 1);
		require(restore->currentData().toString() == QStringLiteral("statistical"), "the profile's texture restore is not shown");
		require(restoreCap->text() == QStringLiteral("1.75") && restoreCap->isEnabled(), "the profile's cap is not shown or is greyed");
		selectProfileRow(dlg, 0);
		pulse->setCurrentIndex(pulse->findData(QStringLiteral("off")));
		restore->setCurrentIndex(restore->findData(QStringLiteral("statistical")));
		QCoreApplication::processEvents();
		require(!pulseCap->isEnabled() && restoreCap->isEnabled(), "the caps did not follow the stage choices");
		pulse->setCurrentIndex(pulse->findData(QStringLiteral("on")));
		QCoreApplication::processEvents();
		pickOffered(pulseFast, QStringLiteral("off"));
		pulseCap->setText(QStringLiteral("1.9"));
		emit pulseCap->editingFinished();
		require(pulseCap->text() == QStringLiteral("1.5"), ("the detail pulse cap was not clamped: " + S(pulseCap->text())).c_str());
		pulseCap->setText(QStringLiteral("1.22"));
		emit pulseCap->editingFinished();
		require(pulseCap->text() == QStringLiteral("1.2"), ("the detail pulse cap did not snap to 0.05: " + S(pulseCap->text())).c_str());
		restoreCap->setText(QStringLiteral("1.6"));
		emit restoreCap->editingFinished();
		saveVpv(dlg);
		const QByteArray saved = readText(vpv);
		require(saved.contains("detail_pulse_cap: 1.2") && saved.contains("texture_restore: statistical") &&
			saved.contains("texture_restore_cap: 1.6") && saved.contains("detail_pulse_fast: off"),
			("detail restore settings not saved: " + saved.left(500)).constData());
	}

	void testIntentRemainderGroup()
	{
		// Intent remainder (2026-10-17): motion intent (five exclusive policies), black protection and the display mapping
		// readout; sub-settings greyed while off; tooltips name their key; untouched keys not written.
		// CF-C AMBIENT re-alignment: ambient_adapt is retired (owner 2026-11-12, 2026-12-05 10:18). Its control, its "off by
		// default" / "on" checks, its saved line, and the greying of the [ambient] values by the ambient_adapt switch (and the
		// ambient_adapt_strength row) were the retired key's and are removed. The kept [ambient] values (reflect, max black,
		// taus) still carry tooltips naming their keys, save when edited, stay unwritten when untouched, and show per profile.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer]\nquality: high\n# preserve me\n[vprenderer.Sports]\n"
			"intent_motion_policy: ease_slow\nambient_tau_up_s: 20\n");
		const QString vpv = vpvPathFor(path);
		const QByteArray hostBefore = readBytes(path);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		auto tip = [](const QWidget* w, const char* key)
		{
			require(!w->toolTip().isEmpty() && w->toolTip().contains(QString::fromLatin1(key)),
				(std::string("tooltip missing or without its key: ") + key).c_str());
		};
		auto* motion = keyControl<QComboBox>(dlg, QStringLiteral("intent_motion"));
		auto* black = requireControl<QCheckBox>(dlg, QStringLiteral("config.vprenderer.intent_black.check"));
		auto* display = requireControl<QCheckBox>(dlg, QStringLiteral("config.vprenderer.intent_display.check"));
		tip(motion, "intent_motion");
		tip(black, "intent_black");
		tip(display, "intent_display");
		require(black->toolTip().contains(QStringLiteral("code 0")) && black->toolTip().contains(QStringLiteral("BTB")),
			"black tooltip lacks the code 0 / BTB rule");
		const char* policies[] = { "display", "ease_fast", "ease_slow", "visibility", "metadata" };
		QList<QRadioButton*> radios;
		for (const char* p : policies)
		{
			auto* r = requireControl<QRadioButton>(dlg, QStringLiteral("config.vprenderer.intent_motion_policy.") + QString::fromLatin1(p));
			tip(r, "intent_motion_policy");
			radios.push_back(r);
		}
		require(radios[0]->text().startsWith(QStringLiteral("Display only")) && radios[1]->text().startsWith(QStringLiteral("Ease on fast pans")) &&
			radios[2]->text().startsWith(QStringLiteral("Keep fast pans, ease on slow deliberate shots")) &&
			radios[3]->text().startsWith(QStringLiteral("Visibility-weighted")) && radios[4]->text().startsWith(QStringLiteral("Metadata only")),
			"policy button labels are wrong");
		const char* numbers[] = { "intent_motion_min", "intent_motion_min_shot_s" };
		const char* ambientValues[] = { "ambient_screen_reflect", "ambient_max_black_nits", "ambient_tau_up_s", "ambient_tau_down_s" };
		auto* radioBox = requireControl<QWidget>(dlg, QStringLiteral("config.vprenderer.intent_motion_policy.buttons"));
		auto* blackBox = requireControl<QWidget>(dlg, QStringLiteral("config.vprenderer.intent_black.buttons"));
		auto* reportRadio = requireControl<QRadioButton>(dlg, QStringLiteral("config.vprenderer.intent_black.report"));
		auto* protectRadio = requireControl<QRadioButton>(dlg, QStringLiteral("config.vprenderer.intent_black.led_protect"));
		tip(reportRadio, "intent_black");
		tip(protectRadio, "intent_black");
		auto* blackCombo = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.intent_black"));
		selectProfileRow(dlg, 0);
		require(!black->isChecked() && !display->isChecked(), "black protection or the display readout is not off by default");
		require(motion->currentText().contains(QStringLiteral("off"), Qt::CaseInsensitive), "motion intent is not off by default");
		for (const char* key : numbers)
		{
			auto* edit = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.") + QString::fromLatin1(key));
			tip(edit, key);
			require(!edit->isEnabled(), (std::string("not greyed while off: ") + key).c_str());
		}
		for (const char* key : ambientValues)
			tip(requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.") + QString::fromLatin1(key)), key);
		require(!radioBox->isEnabled() && !blackBox->isEnabled(), "the policy / black choice is not greyed while off");
		pickOffered(motion, QStringLiteral("on"));
		black->click();
		display->click();
		QCoreApplication::processEvents();
		for (const char* key : numbers)
			require(requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.") + QString::fromLatin1(key))->isEnabled(),
				(std::string("not enabled when on: ") + key).c_str());
		require(radioBox->isEnabled() && blackBox->isEnabled(), "the policy / black choice stays greyed when on");
		auto* ease = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.intent_ease_s"));
		tip(ease, "intent_ease_s");
		require(ease->isEnabled() && ease->placeholderText() == QStringLiteral("1.5"), "intent_ease_s is not editable / wrong default");
		require(blackCombo->currentData().toString() == QStringLiteral("report") && reportRadio->isChecked(),
			"ticking black protection did not select report");
		require(radios[0]->isChecked(), "the default policy is not Display only");
		radios[3]->click();
		QCoreApplication::processEvents();
		for (int i = 0; i < 5; ++i)
			require(radios[i]->isChecked() == (i == 3), "policy buttons are not exclusive");
		protectRadio->click();
		requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.intent_motion_min"))->setText(QStringLiteral("0.4"));
		requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.ambient_tau_down_s"))->setText(QStringLiteral("120"));
		QCoreApplication::processEvents();
		saveVpv(dlg);
		QByteArray saved = readText(vpv);
		for (const char* line : { "intent_motion: on", "intent_motion_policy: visibility", "intent_motion_min: 0.4",
				"ambient_tau_down_s: 120", "intent_black: led_protect", "intent_display: report" })
			require(saved.contains(line), (QByteArray("not saved: ") + line + " | " + QByteArray(saved.left(600)).replace('\n', ' ')).constData());
		require(readBytes(path) == hostBefore, "the VP-V save changed VideoProcessor.cfg (the preserved comment lives there)");
		require(readText(path).contains("# preserve me"), "the comment was not preserved");
		for (const char* absent : { "intent_motion_min_shot_s", "ambient_adapt_strength", "ambient_screen_reflect", "ambient_max_black_nits" })
			require(!saved.contains(absent), (std::string("unedited key written: ") + absent).c_str());
		black->click();
		QCoreApplication::processEvents();
		require(blackCombo->currentData().toString() == QStringLiteral("off") && !blackBox->isEnabled(),
			"unticking black protection did not turn it off");
		black->click();
		reportRadio->click();
		QCoreApplication::processEvents();
		require(blackCombo->currentData().toString() == QStringLiteral("report"), "report not selected");
		selectProfileRow(dlg, 1);
		require(radios[2]->isChecked(), "the named profile policy is not shown");
		require(requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.ambient_tau_up_s"))->text() == QStringLiteral("20"),
			"the profile tau is not shown");
		require(radioBox->isEnabled(), "the named profile does not inherit the default profile's motion intent");
		radios[4]->click();
		QCoreApplication::processEvents();
		selectProfileRow(dlg, 0);
		saveVpv(dlg);
		saved = readText(vpv);
		require(saved.contains("intent_motion_policy: metadata") && saved.contains("ambient_tau_up_s: 20"),
			("profile round trip failed: " + saved.left(800)).constData());
	}

	void testInheritedButtonsAndReorganisedSections()
	{
		// Audit 2026-10-16: an unset profile's exclusive buttons show the default profile's choice, marked inherited;
		// clicking it writes it; "Not set" removes it again. VP's settings sit on their VP-V cards / sections.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer.Cinema]\noptical_flow: off\n[vprenderer.Other]\nquality: high\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		require(inCardBody(dlg, dlg.findChild<QWidget*>(QStringLiteral("config.vprenderer.picture_preset_box")),
			"vpv.scaling.card.rebase.body"), "Picture not the Scaling master");
		require(dlg.findChild<QWidget*>(QStringLiteral("vpv.repair.card.tier_keys.body")) == nullptr,
			"Blueprint 5: repair tier_keys card must no longer exist");
		require(inCardBody(dlg, dlg.findChild<QWidget*>(QStringLiteral("config.vprenderer.deband_vp")), "vpv.repair.card.deband.body"),
			"VP deband not promoted onto Repair > Main > Deband");
		auto* vpvSection = requireControl<QWidget>(dlg, Vpv::ObjectName(QStringLiteral("section")));
		require(vpvSection->isAncestorOf(keyControl<QComboBox>(dlg, QStringLiteral("ssim_residual_stabilise"))),
			"SSIM steadiness is not on the VP-V page");
		for (const char* retired : { "config.vprenderer.dither_vectors_new_frame", "config.vprenderer.fix_scene_cooldown",
				"config.vprenderer.dejudder_picture_area" })
			require(!dlg.findChild<QWidget*>(QString::fromLatin1(retired)) && !window.findChild<QWidget*>(QString::fromLatin1(retired)),
				"a retired switch still has a control");
		// The capture switches are on VP-V > Input cards (Organisation()), each its ONE control.
		for (const Vpv::Card& card : Vpv::Organisation())
		{
			if (std::string(card.unit) != "input")
				continue;
			for (const Vpv::CardItem& item : card.items)
			{
				if (item.kind != Vpv::ItemKind::Toggle)
					continue;
				const QString body = QStringLiteral("vpv.input.card.%1.body").arg(QString::fromLatin1(card.id));
				QWidget* one = keyControl<QComboBox>(dlg, QString::fromLatin1(item.id));
				require(inCardBody(dlg, one, body.toLatin1().constData()),
					(std::string("an Input switch is not on its VP-V card: ") + item.id).c_str());
			}
		}
		require(inCardBody(dlg, dlg.findChild<QWidget*>(QStringLiteral("config.vprenderer.dv_tone_mapping")), "vpv.colour.card.dv.body"),
			"DV tone mapping not on the Colour Dolby Vision card");
		require(inCardBody(dlg, dlg.findChild<QWidget*>(QStringLiteral("config.vprenderer.dv_compare_capture_folder")),
			"vpv.input.card.diagnostics.body"), "DV comparison capture folder not under Input readouts");
		selectProfileRow(dlg, 1);
		auto* matcher = requireControl<QRadioButton>(dlg, QStringLiteral("config.vprenderer.optical_flow.matcher"));
		auto* value = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.optical_flow"));
		auto* unset = requireControl<QToolButton>(dlg, QStringLiteral("config.vprenderer.optical_flow.unset"));
		require(dlg.findChild<QWidget*>(QStringLiteral("vpv.motion.card.tier_keys.custom")) == nullptr,
			"Blueprint 5: motion tier_keys card must no longer exist");
		require(inCardBody(dlg, matcher, "vpv.motion.card.estimation.body"),
			"optical_flow not promoted onto Motion > Main > Motion estimation");
		require(matcher->isChecked(), "the inherited matcher-only is not shown");
		require(matcher->text().contains(QStringLiteral("(inherited)")), ("not marked inherited: " + S(matcher->text())).c_str());
		require(value->currentData().toString().isEmpty(), "the profile should be unset");
		require(matcher->isEnabled(), "the motion source buttons are disabled");
		matcher->click();
		QCoreApplication::processEvents();
		require(value->currentData().toString() == QStringLiteral("off"), "a click on the shown inherited button did not write it");
		require(!matcher->text().contains(QStringLiteral("(inherited)")), "still marked inherited after the click");
		unset->click();
		QCoreApplication::processEvents();
		require(value->currentData().toString().isEmpty() && matcher->isChecked(), "Not set did not return to inherited");
	}

	void testExclusiveButtonsForLedSourceAndMotionSource()
	{
		// Owner 2026-10-16: the LED command source and the motion source as mutually exclusive buttons bound to their keys.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer.Cinema]\nquality: high\n[led_drive.Default]\nenabled: true\n"
			"command_source: internal_script\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		auto* script = dlg.findChild<QRadioButton*>(QStringLiteral("config.led_drive.default.command_source.internal_script"));
		auto* compensate = dlg.findChild<QRadioButton*>(QStringLiteral("config.led_drive.default.command_source.compensate"));
		require(script && compensate, "the LED source buttons exist in the VP-V dialog");
		require(script->isChecked() && !compensate->isChecked(), "the LED source buttons do not show the saved source");
		compensate->click();
		QCoreApplication::processEvents();
		require(!script->isChecked() &&
			requireControl<QComboBox>(dlg, QStringLiteral("config.led_drive.default.command_source"))->currentData().toString() ==
				QStringLiteral("compensate"), "the LED source buttons are not exclusive or not bound");
		selectProfileRow(dlg, 0);
		auto* engine = requireControl<QRadioButton>(dlg, QStringLiteral("config.vprenderer.optical_flow.engine"));
		auto* matcher = requireControl<QRadioButton>(dlg, QStringLiteral("config.vprenderer.optical_flow.matcher"));
		auto* flow = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.optical_flow"));
		require(engine->isChecked() && !matcher->isChecked(), "the engine (default) is not shown selected");
		require(dlg.findChild<QWidget*>(QStringLiteral("vpv.motion.card.tier_keys.custom")) == nullptr,
			"Blueprint 5: motion tier_keys card must no longer exist");
		require(inCardBody(dlg, matcher, "vpv.motion.card.estimation.body") && matcher->isEnabled() && engine->isEnabled(),
			"the motion source is promoted onto Motion > Main > Motion estimation and directly editable");
		matcher->click();
		QCoreApplication::processEvents();
		require(flow->currentData().toString() == QStringLiteral("off") && !engine->isChecked(), "VP's matcher only did not set optical_flow off");
		require(!requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.optical_flow_global"))->isEnabled(),
			"the engine's options are not greyed with the matcher only");
		engine->click();
		QCoreApplication::processEvents();
		require(flow->currentData().toString() == QStringLiteral("on"), "the engine button did not set optical_flow on");
	}

	void testClearedChoiceShowsTheInheritedValue()
	{
		// Bug 4 and suffix (e): "Not set" shows what then applies - the default profile's value "(inherited)", or VP's
		// own "(built-in default)".
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer.Cinema]\noptical_flow: off\n[vprenderer.Other]\noptical_flow: on\n"
			"[vprenderer.Third]\ndejudder_fade_match: off\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		auto* engine = requireControl<QRadioButton>(dlg, QStringLiteral("config.vprenderer.optical_flow.engine"));
		auto* matcher = requireControl<QRadioButton>(dlg, QStringLiteral("config.vprenderer.optical_flow.matcher"));
		auto* unset = requireControl<QToolButton>(dlg, QStringLiteral("config.vprenderer.optical_flow.unset"));
		selectProfileRow(dlg, 1);
		require(engine->isChecked(), "fixture: the profile's own engine choice");
		require(dlg.findChild<QWidget*>(QStringLiteral("vpv.motion.card.tier_keys.custom")) == nullptr,
			"Blueprint 5: motion tier_keys card must no longer exist");
		require(inCardBody(dlg, engine, "vpv.motion.card.estimation.body") && unset->isEnabled(),
			"optical_flow is promoted onto Motion > Main > Motion estimation and directly editable");
		unset->click();
		QCoreApplication::processEvents();
		require(matcher->isChecked() && !engine->isChecked(), "Not set still shows the profile's old value");
		require(matcher->text().contains(QStringLiteral("(inherited)")), ("not marked inherited: " + S(matcher->text())).c_str());
		auto* fade = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.dejudder_fade_match"));
		selectProfileRow(dlg, 2);
		selectComboData(fade, QString());
		require(fade->property("inheritedValue").toString().compare(QStringLiteral("on"), Qt::CaseInsensitive) == 0,
			"The cleared fade match does not hold VP's default (on)");
		selectProfileRow(dlg, 1);
		require(!engine->isChecked() && matcher->isChecked(), "fixture: inherited matcher");
		selectProfileRow(dlg, 2);
		require(matcher->text().contains(QStringLiteral("(inherited)")), "an inherited choice is not marked inherited");
		QTemporaryDir dir2;
		const QString path2 = writeSplit(dir2, "[vprenderer.Cinema]\nquality: high\n[vprenderer.Other]\noptical_flow: off\n");
		ConfigEditorWindow second(path2, 0, true);
		QDialog& dlg2 = openVpv(second);
		selectProfileRow(dlg2, 1);
		require(dlg2.findChild<QWidget*>(QStringLiteral("vpv.motion.card.tier_keys.custom")) == nullptr,
			"Blueprint 5: motion tier_keys card must no longer exist on reopened dialog");
		require(inCardBody(dlg2, requireControl<QToolButton>(dlg2, QStringLiteral("config.vprenderer.optical_flow.unset")),
			"vpv.motion.card.estimation.body"), "optical_flow unset button promoted onto Motion > Main > Motion estimation");
		requireControl<QToolButton>(dlg2, QStringLiteral("config.vprenderer.optical_flow.unset"))->click();
		QCoreApplication::processEvents();
		auto* secondEngine = requireControl<QRadioButton>(dlg2, QStringLiteral("config.vprenderer.optical_flow.engine"));
		require(secondEngine->isChecked() && secondEngine->text().contains(QStringLiteral("(built-in default)")),
			("VP's default is not marked built-in: " + S(secondEngine->text())).c_str());
	}

	void testExplicitAutoDitherShowsAuto()
	{
		// Usability (b): one "Not set"; an explicit temporal_dither: auto is Auto.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer.Cinema]\nquality: high\n[vprenderer.Other]\ntemporal_dither: auto\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		selectProfileRow(dlg, 1);
		auto* autoButton = requireControl<QRadioButton>(dlg, QStringLiteral("config.vprenderer.temporal_dither.auto"));
		auto* value = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.temporal_dither"));
		require(autoButton->isChecked() && value->currentData().toString() == QStringLiteral("auto"), "An explicit auto does not show Auto");
		int notSet = 0;
		for (int i = 0; i < value->count(); ++i)
			if (value->itemText(i).contains(QStringLiteral("Not set"), Qt::CaseInsensitive))
				++notSet;
		require(notSet == 0 && value->itemData(0).toString().isEmpty(), "The dither still has two Not set items");
	}

	void testHiccupRepairIsSeparateFromMotionSmoothing()
	{
		// Owner 2026-10-17: "Repair dropped frames / hiccups" is its own group; motion smoothing off never disables it;
		// hiccup repair is on by default (2026-10-18). Key names are unchanged.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer.Cinema]\ninterpolation: off\n");
		const QString vpv = vpvPathFor(path);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		selectProfileRow(dlg, 0);
		auto* smoothing = requireControl<QLabel>(dlg, QStringLiteral("config.vprenderer.interpolation_heading"));
		auto* repair = requireControl<QLabel>(dlg, QStringLiteral("config.vprenderer.hiccup_repair_heading"));
		require(smoothing->text().contains(QStringLiteral("Motion smoothing (interpolation)")) &&
			repair->text().contains(QStringLiteral("Repair dropped frames / hiccups")), "the two groups are not labelled");
		require(requireControl<QLabel>(dlg, QStringLiteral("config.vprenderer.interpolation_note"))->text().contains(QStringLiteral("Off for film")),
			"the motion smoothing note is missing");
		auto* fillGaps = keyControl<QComboBox>(dlg, QStringLiteral("interpolation_fill_gaps"));
		auto* mode = keyControl<QComboBox>(dlg, QStringLiteral("interpolation"));
		require(fillGaps->isEnabled(), "hiccup repair is disabled with interpolation off");
		require(fillGaps->currentText().contains(QStringLiteral("on"), Qt::CaseInsensitive),
			("hiccup repair is not on by default: " + S(fillGaps->currentText())).c_str());
		require(mode->currentData().toString() == QStringLiteral("off"), "motion smoothing is not off");
		pickOffered(mode, QStringLiteral("always"));
		pickOffered(mode, QStringLiteral("off"));
		require(fillGaps->isEnabled(), "switching motion smoothing off disabled hiccup repair");
		pickOffered(fillGaps, QStringLiteral("on"));
		saveVpv(dlg);
		const QByteArray saved = readText(vpv);
		require(saved.contains("interpolation_fill_gaps: on") && saved.contains("interpolation: off"),
			("the keys changed: " + saved).constData());
		require(!fillGaps->toolTip().contains(QStringLiteral("Currently works only while motion smoothing")),
			("the fill-gaps tooltip still says it needs motion smoothing: " + S(fillGaps->toolTip())).c_str());
	}

	void testRenderAheadControlsShowDefaultsAndSave()
	{
		// docs/VP-render-ahead-design.md: the render-ahead keys have controls, unset shows the renderer's defaults and each
		// edit saves under its key.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer.Cinema]\nquality: high\n");
		const QString vpv = vpvPathFor(path);
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		selectProfileRow(dlg, 0);
		auto* renderAhead = keyControl<QComboBox>(dlg, QStringLiteral("render_ahead"));
		auto* gate = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.dejudder_gate"));
		auto* utilisation = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.render_ahead_utilisation"));
		auto* credit = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.render_ahead_queue_credit"));
		require(renderAhead->currentIndex() == 0 && renderAhead->itemText(0).contains(QStringLiteral("off"), Qt::CaseInsensitive),
			("An unset render ahead does not say its default (off): " + S(renderAhead->itemText(0))).c_str());
		require(gate->currentText().contains(QStringLiteral("auto"), Qt::CaseInsensitive) &&
			(gate->currentIndex() == 0 || gate->currentData().toString() == QStringLiteral("auto")),
			("An unset de-judder gate does not say its default (auto): " + S(gate->currentText())).c_str());
		require(credit->currentIndex() == 0 && credit->itemText(0).contains(QStringLiteral("off"), Qt::CaseInsensitive),
			("An unset queue credit does not say its default (off): " + S(credit->itemText(0))).c_str());
		require(utilisation->text().isEmpty() && utilisation->placeholderText() == QStringLiteral("0.85"),
			("An unset utilisation does not show its default 0.85: '" + S(utilisation->placeholderText()) + "'").c_str());
		require(utilisation->validator() != nullptr, "the utilisation field has no validator");
		QString tooHigh = QStringLiteral("1.5");
		int pos = 0;
		require(utilisation->validator()->validate(tooHigh, pos) != QValidator::Acceptable, "the utilisation field accepts 1.5");
		QString inRange = QStringLiteral("0.9");
		pos = 0;
		require(utilisation->validator()->validate(inRange, pos) == QValidator::Acceptable, "the utilisation field rejects 0.9");
		require(!renderAhead->toolTip().isEmpty() && !gate->toolTip().isEmpty() && !utilisation->toolTip().isEmpty() &&
			!credit->toolTip().isEmpty(), "a render-ahead control has no tooltip");
		pickOffered(renderAhead, QStringLiteral("on"));
		selectComboData(gate, QStringLiteral("period"));
		utilisation->setText(QStringLiteral("0.9"));
		selectComboData(credit, QStringLiteral("on"));
		saveVpv(dlg);
		const QByteArray saved = readText(vpv);
		require(saved.contains("render_ahead: on") && saved.contains("dejudder_gate: period") &&
			saved.contains("render_ahead_utilisation: 0.9") && saved.contains("render_ahead_queue_credit: on"),
			("the render-ahead keys did not save: " + saved).constData());
	}

	void testHunt3LatchTimingFieldsShowDefaultsAndGrey()
	{
		// CFG2: the latch timing fields show 20 / 1.5 / 0.25 (not "Auto") and are greyed unless Source resolution is Auto
		// with the latch fixes on.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer.Cinema]\nquality: high\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		selectProfileRow(dlg, 0);
		const std::pair<const char*, const char*> fields[] = { { "source_resolution_engage_max_wait_s", "20" },
			{ "source_resolution_crossfade_s", "1.5" }, { "source_resolution_release_fade_s", "0.25" } };
		for (const auto& field : fields)
		{
			auto* edit = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.") + QString::fromLatin1(field.first));
			require(edit->text().isEmpty() && edit->placeholderText() == QLatin1String(field.second),
				(std::string(field.first) + " shows '" + S(edit->text()) + "' / placeholder '" + S(edit->placeholderText()) +
					"', not its default " + field.second).c_str());
			require(edit->isEnabled(), (std::string(field.first) + " is greyed with Auto and the latch fixes on").c_str());
		}
		selectComboData(requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.source_resolution_latch_fixes")), QStringLiteral("off"));
		for (const auto& field : fields)
			require(!requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.") + QString::fromLatin1(field.first))->isEnabled(),
				(std::string(field.first) + " is not greyed with the latch fixes off").c_str());
		selectComboData(requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.source_resolution_latch_fixes")), QStringLiteral("on"));
		selectComboData(requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.source_resolution")), QStringLiteral("native"));
		for (const auto& field : fields)
			require(!requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.") + QString::fromLatin1(field.first))->isEnabled(),
				(std::string(field.first) + " is not greyed with Source resolution: Native").c_str());
	}

	void testHunt3RetiredEvenRatesSayWhatTheyMapTo()
	{
		// CFG3: a retired dejudder_even_rates value says what it maps to, and the Motion slider reads it as that value.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer.Cinema]\nquality: high\ndejudder_strength: 0.25\ndejudder_strength_even: 0\n"
			"dejudder_even_rates: 30\ndejudder_object_strength: 0.5\ndejudder_motion_rolloff: on\n"
			"dejudder_roll_floor: 0.25\ndejudder_roll_lo: 8\ndejudder_roll_hi: 24\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		selectProfileRow(dlg, 0);
		auto* evenRates = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.dejudder_even_rates"));
		require(evenRates->currentData().toString() == QStringLiteral("30") && evenRates->currentText().contains(QStringLiteral("retired")) &&
			evenRates->currentText().contains(QStringLiteral("Whole-number")),
			("the retired value does not say what it maps to: " + S(evenRates->currentText())).c_str());
		auto* name = requireControl<QLabel>(dlg, QStringLiteral("config.vprenderer.motion_preset_name"));
		require(name->text().startsWith(QStringLiteral("Cinema")),
			("the Motion slider does not read the retired value as whole: " + S(name->text())).c_str());
	}

	void testHunt3InterpolationGrainFollowsHiccupRepair()
	{
		// CFG4, D11 end state (owner 12-05: interpolation_grain=blend removed): no grain choice is offered anywhere in the
		// VP-V dialog; Fill dropped frames stays a live control with motion smoothing off and saves its key.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer.Cinema]\nquality: high\ninterpolation: off\ninterpolation_fill_gaps: on\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		selectProfileRow(dlg, 0);
		const QRegularExpression grainName(QStringLiteral("(^|\\.)interpolation_grain$"));
		for (QWidget* widget : dlg.findChildren<QWidget*>(grainName))
			require(!isValueControl(widget), ("a grain choice is still offered: " + S(widget->objectName())).c_str());
		for (QComboBox* combo : dlg.findChildren<QComboBox*>())
		{
			const bool grainChoice = combo->findData(QStringLiteral("preserve")) >= 0 && combo->findData(QStringLiteral("blend")) >= 0;
			require(!grainChoice, ("a control still offers preserve / blend grain: " + S(combo->objectName())).c_str());
		}
		auto* fillGaps = keyControl<QComboBox>(dlg, QStringLiteral("interpolation_fill_gaps"));
		require(fillGaps->isEnabled() && !fillGaps->property("greyedOff").toBool(),
			"Fill dropped frames is greyed with motion smoothing off");
		pickOffered(fillGaps, QStringLiteral("off"));
		require(fillGaps->isEnabled(), "Fill dropped frames greyed itself when switched off");
		saveVpv(dlg);
		require(sectionBlock(readText(vpvPathFor(path)), "[vprenderer.Cinema]").contains("interpolation_fill_gaps: off"),
			"Negative control: switching Fill dropped frames off was not saved");
	}

	void testHunt3ContentGatedProfileGreysClassifierInputs()
	{
		// CFG5: in a profile whose when: reads $content, the renderer ignores the classifier's own inputs (with
		// cadence_class_fixes on): greyed, with the reason; other profiles are not.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer.Cinema]\nquality: high\n"
			"[vprenderer.Sports]\nwhen: $content == \"sports\"\nsource_class: video\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		selectProfileRow(dlg, 1);
		std::vector<QWidget*> gated = { keyControl<QComboBox>(dlg, QStringLiteral("intent_content")) };
		for (const char* key : { "source_class", "dejudder_pulldown", "cadence_class_fixes" })
			gated.push_back(requireControl<QWidget>(dlg, QStringLiteral("config.vprenderer.") + QString::fromLatin1(key)));
		for (QWidget* widget : gated)
			require(!widget->isEnabled() && widget->toolTip().contains(QStringLiteral("Ignored in this profile")),
				(S(widget->objectName()) + " is not greyed with the reason in a content-gated profile").c_str());
		selectProfileRow(dlg, 0);
		requireControl<QCheckBox>(dlg, QStringLiteral("vpv.retirement.card.fixes.custom"))->setChecked(true);
		QCoreApplication::processEvents();
		for (QWidget* widget : gated)
		{
			if (widget->objectName().endsWith(QStringLiteral("source_class")))
				continue;
			require(widget->isEnabled() && !widget->toolTip().contains(QStringLiteral("Ignored in this profile")),
				(S(widget->objectName()) + " stayed greyed in a profile without a content rule").c_str());
		}
	}

	void testInheritedPictureFieldsAndGreyedRenderAhead()
	{
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[general]\nprofile_change_display_seconds: 5\n"
			"[vprenderer.Cinema]\nsdr_target_nits: 100\nsdr_black_nits: 0\npeak_detection: high_quality\ncontrast_recovery: 0.3\n"
			"source_resolution_auto_min_confidence: 0.70\nsource_resolution_evidence_seconds: 5\nsource_resolution_evidence_shots: 2\n"
			"[vprenderer.Night]\nsdr_target_nits: 100\nsdr_black_nits: 0\npeak_detection: high_quality\ncontrast_recovery: 0.3\n"
			"[vprenderer.scaling.Default]\nupscaler: ewa_lanczossharp\ndownscaler: hermite\nsigmoid: on\n"
			"deband_strength: default\ndithering: blue_noise\ndisplay_bit_depth: output\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		auto* apply = vpvApply(dlg);
		const bool pendingAtOpen = apply->isEnabled();
		selectProfileRow(dlg, 1);
		require(requireControl<QLabel>(dlg, QStringLiteral("config.vprenderer.picture_preset_name"))->text().startsWith(QStringLiteral("Not set")),
			"An inherited Picture level showed as this profile's own");
		for (const char* name : { "config.vprenderer.source_resolution_auto_min_confidence",
				"config.vprenderer.source_resolution_evidence_seconds", "config.vprenderer.source_resolution_evidence_shots" })
			QMetaObject::invokeMethod(requireControl<QLineEdit>(dlg, QString::fromLatin1(name)), "editingFinished", Qt::DirectConnection);
		QCoreApplication::processEvents();
		require(apply->isEnabled() == pendingAtOpen, "Leaving an inherited Picture field wrote an override");
		selectProfileRow(dlg, 0);
		auto* share = requireControl<QLineEdit>(dlg, QStringLiteral("config.vprenderer.render_ahead_utilisation"));
		require(!share->isEnabled() && !requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.dejudder_gate"))->isEnabled() &&
			!requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.render_ahead_queue_credit"))->isEnabled(),
			"Render ahead's settings are not greyed while it is off");
		pickOffered(keyControl<QComboBox>(dlg, QStringLiteral("render_ahead")), QStringLiteral("on"));
		require(share->isEnabled(), "Render ahead on did not enable its share");
		share->setText(QStringLiteral("0.3"));
		QMetaObject::invokeMethod(share, "editingFinished", Qt::DirectConnection);
		require(share->text() == QStringLiteral("0.5"), ("An out-of-range share was not clamped: " + S(share->text())).c_str());
	}

	void testUnfocusedNumberBoxesIgnoreTheWheel()
	{
		// Usability (d): the wheel scrolls the page, not an unfocused setting; scrolling past the Motion or Picture
		// slider changes nothing (hunt 2, M3).
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[general]\nfile_av_offset_ms: -120\n[vprenderer.Cinema]\nsdr_target_nits: 100\n"
			"[vprenderer.scaling.Default]\nupscaler: ewa_lanczossharp\n");
		ConfigEditorWindow window(path, 0, true);
		QDialog& dlg = openVpv(window);
		const bool pendingAtOpen = vpvApply(dlg)->isEnabled();
		auto* offset = requireControl<QSpinBox>(dlg, QStringLiteral("config.general.file_av_offset_ms"));
		auto* fade = requireControl<QComboBox>(dlg, QStringLiteral("config.vprenderer.dejudder_fade_match"));
		const int offsetBefore = offset->value();
		const int fadeBefore = fade->currentIndex();
		for (QWidget* control : { static_cast<QWidget*>(offset), static_cast<QWidget*>(fade) })
		{
			QWheelEvent wheel(QPointF(5, 5), control->mapToGlobal(QPointF(5, 5)), QPoint(), QPoint(0, 120),
				Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
			QCoreApplication::sendEvent(control, &wheel);
		}
		require(offset->value() == offsetBefore && fade->currentIndex() == fadeBefore, "The wheel changed an unfocused setting");
		require(vpvApply(dlg)->isEnabled() == pendingAtOpen, "The wheel made an edit");
		for (const char* name : { "config.vprenderer.motion_preset", "config.vprenderer.picture_preset" })
		{
			auto* slider = requireControl<QSlider>(dlg, QString::fromLatin1(name));
			const int before = slider->value();
			for (const int delta : { 120, -120 })
			{
				QWheelEvent wheel(QPointF(5, 5), slider->mapToGlobal(QPointF(5, 5)), QPoint(), QPoint(0, delta),
					Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
				QCoreApplication::sendEvent(slider, &wheel);
				require(slider->value() == before, (std::string("The wheel moved the unfocused slider ") + name).c_str());
			}
		}
		require(vpvApply(dlg)->isEnabled() == pendingAtOpen, "The wheel over a slider made an edit");
		offset->setValue(offsetBefore + 10);
		QCoreApplication::processEvents();
		require(vpvApply(dlg)->isEnabled(), "Negative control: a real edit did not enable Apply");
	}

	void testNamedProfileFallsBackToBuiltInDefault()
	{
		// Bug 1: a named profile whose default profile leaves a setting unset shows VP's built-in default; showing the
		// defaults makes no edit on either window (the VP-V hooks run on Bill's lists too).
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer.Cinema]\nsdr_target_nits: 100\nsdr_black_nits: 0\n"
			"peak_detection: high_quality\ncontrast_recovery: 0.3\n[vprenderer.Other]\nsdr_target_nits: 100\nsdr_black_nits: 0\n"
			"peak_detection: high_quality\ncontrast_recovery: 0.3\n[vprenderer.scaling.Default]\nupscaler: ewa_lanczossharp\n"
			"downscaler: hermite\nsigmoid: on\ndeband_strength: default\ndithering: blue_noise\ndisplay_bit_depth: output\n"
			"[vprenderer.subtitles.Classic]\ntype: classic\n[vprenderer.subtitles.Black]\ntype: black\n");
		const QByteArray hostBefore = readBytes(path);
		ConfigEditorWindow window(path, 0, true);
		const bool billPendingAtOpen = requireControl<QPushButton>(window, QStringLiteral("applyConfiguration"))->isEnabled();
		QDialog& dlg = openVpv(window);
		const bool vpvPendingAtOpen = vpvApply(dlg)->isEnabled();
		for (int row : { 0, 1 })
		{
			requireControl<QListWidget>(window, QStringLiteral("config.vprenderer.subtitles.profiles"))->setCurrentRow(row);
			requireControl<QListWidget>(window, QStringLiteral("config.vprenderer.profiles"))->setCurrentRow(row);
			QCoreApplication::processEvents();
			for (const char* key : { "source_resolution_text_guard", "source_resolution_mixed_guard" })
			{
				auto* combo = keyControl<QComboBox>(dlg, QString::fromLatin1(key));
				require(combo->currentText().contains(QStringLiteral("on"), Qt::CaseInsensitive),
					(std::string(key) + " does not show its built-in default (on) in profile row " + std::to_string(row)).c_str());
			}
		}
		require(requireControl<QPushButton>(window, QStringLiteral("applyConfiguration"))->isEnabled() == billPendingAtOpen,
			"Showing defaults made an edit on Bill's window");
		require(vpvApply(dlg)->isEnabled() == vpvPendingAtOpen, "Showing defaults made an edit in the VP-V dialog");
		require(readBytes(path) == hostBefore && !QFile::exists(vpvPathFor(path)), "Showing defaults wrote a file");
	}

	void testProfileBooleanCanBeUnset()
	{
		// Bug 9: a named profile's own tick can be removed again ("Not set"). Retargeted (P-CONFIG round 2) to a VP-V profile
		// boolean in the VP-V dialog (the display mapping readout, intent_display): Bill's own booleans are his behaviour.
		QTemporaryDir dir;
		const QString path = writeSplit(dir, "[vprenderer.Cinema]\nquality: high\n[vprenderer.Other]\nintent_display: report\n");
		const QString vpv = vpvPathFor(path);
		const QByteArray hostBefore = readBytes(path);
		require(readText(vpv).contains("intent_display: report"), "fixture: the named profile's own tick is in vpv.cfg");
		{
			ConfigEditorWindow window(path, 0, true);
			QDialog& dlg = openVpv(window);
			auto* check = requireControl<QCheckBox>(dlg, QStringLiteral("config.vprenderer.intent_display.check"));
			auto* unset = requireControl<QToolButton>(dlg, QStringLiteral("config.vprenderer.intent_display.unset"));
			selectProfileRow(dlg, 0);
			require(unset->isHidden(), "The default profile offers Not set");
			selectProfileRow(dlg, 1);
			require(check->isChecked() && !unset->isHidden(), "A named profile's own tick offers no Not set");
			unset->click();
			QCoreApplication::processEvents();
			require(!check->isChecked() && unset->isHidden(), "Not set does not show the default profile's value (off)");
			saveVpv(dlg);
		}
		require(!readText(vpv).contains("intent_display"), ("Not set did not remove the named profile's key: " + readText(vpv)).constData());
		require(readBytes(path) == hostBefore, "the VP-V save changed VideoProcessor.cfg");
	}
}

int RunVpvRestoredConfigTestsA(
	const std::function<int(const char*, const std::function<void()>&)>& run,
	const std::function<void(bool, const char*)>& requireHelper,
	const std::function<void(ConfigEditorWindow&)>& saveHelper,
	int& registered)
{
	(void)requireHelper;
	VpvRestored::BillSaveHook() = saveHelper;
	int failures = 0;
	const auto add = [&](const char* name, void (*test)())
	{
		++registered;
		failures += run(name, test);
	};
	add("renderer cards show defaults and round-trip", testRendererCardsShowDefaultsAndRoundTrip);
	add("every new renderer control reaches VP", testEveryNewRendererControlReachesVp);
	add("config keys activate the renderer and matcher settings", testConfigKeysActivateTheRendererAndMatcherSettings);
	add("retired renderer settings survive config save and reopen", testRetiredRendererSettingsSurviveConfigSaveAndReopen);
	add("picture slider presets", testPictureSliderPresets);
	add("motion slider per rule profile", testMotionSliderPerRuleProfile);
	add("temporal dither buttons", testTemporalDitherButtons);
	add("interpolation buttons", testInterpolationButtons);
	add("content-adaptive group", testContentAdaptiveGroup);
	add("detail restore controls", testDetailRestoreControls);
	add("intent remainder group", testIntentRemainderGroup);
	add("inherited buttons and reorganised sections", testInheritedButtonsAndReorganisedSections);
	add("exclusive buttons: LED source and motion source", testExclusiveButtonsForLedSourceAndMotionSource);
	add("cleared choice shows the inherited value", testClearedChoiceShowsTheInheritedValue);
	add("explicit auto dither shows Auto", testExplicitAutoDitherShowsAuto);
	add("hiccup repair is separate from motion smoothing", testHiccupRepairIsSeparateFromMotionSmoothing);
	add("render-ahead controls show defaults and save", testRenderAheadControlsShowDefaultsAndSave);
	add("hunt 3: latch timing fields show defaults and grey", testHunt3LatchTimingFieldsShowDefaultsAndGrey);
	add("hunt 3: retired even rates say what they map to", testHunt3RetiredEvenRatesSayWhatTheyMapTo);
	add("hunt 3: interpolation grain follows hiccup repair", testHunt3InterpolationGrainFollowsHiccupRepair);
	add("hunt 3: content-gated profile greys classifier inputs", testHunt3ContentGatedProfileGreysClassifierInputs);
	add("inherited Picture fields and greyed render ahead", testInheritedPictureFieldsAndGreyedRenderAhead);
	add("unfocused number boxes ignore the wheel", testUnfocusedNumberBoxesIgnoreTheWheel);
	add("named profile falls back to built-in default", testNamedProfileFallsBackToBuiltInDefault);
	add("profile boolean can be unset", testProfileBooleanCanBeUnset);
	return failures;
}
