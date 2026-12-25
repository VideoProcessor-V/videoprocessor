// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <VideoProcessor-Config/ConfigEditorWindow.h>
#include <VP-V/modules/control/config/editor/VpvConfigEditorAccess.h>
#include <QualityProfileMigration.h>

#include <AspectRatio.h>
#include <ConfigEditorCore.h>
#include <ConfigFile.h>
#include <VP-V/core/lib/RefreshKey.h>
#include <VP-V/core/lib/RetiredChoiceNotice.h>
#include <VP-V/modules/control/config/editor/RetiredChoiceMigration.h>
#include <VP-V/modules/control/config/editor/SharpResidualMigration.h>
#include <VP-V/modules/control/config/VpvSchemaKeys.h>

#include <QDir>
#include <QString>
#include <QStringList>

#include <map>
#include <set>
#include <string>
#include <vector>

namespace
{
	// Known global keys owned by the [vpv] section (delegates directly to VpvSchemaKeys.h).
	bool isKnownGlobalVpvKey(const std::string& normalizedKey)
	{
		return RendererProfileConfig::ProfileSchemaHooks::IsKnownGlobalKey("vpv", normalizedKey);
	}

	// Only pipeline_order and pipeline_slots_off permit an empty string in [vpv]; all choice keys reject empty.
	bool vpvGlobalKeyAllowsEmpty(const std::string& normalizedKey)
	{
		return normalizedKey == "pipeline_order" || normalizedKey == "pipeline_slots_off";
	}
}

namespace Vpv
{
	bool FoldLegacyInputPolicy(ConfigEditorCore::ConfigDocument& document)
	{
		// The input policy keys move from [vprenderer.input] / [vprenderer] to
		// [vprenderer.input_processing], and the emptied headers are removed. Run
		// by every load path (hunt 3, CFG7: a remote Discard skipped it).
		bool migratedLegacyInputPolicy = false;
		for (const char* inputKey : { "video_conversion", "container_colorspace",
			"hdr_colorspace", "hdr_luminance" })
		{
			const std::string vpRendererInput =
				document.Get("vprenderer.input_processing", inputKey);
			const std::string interimVpRendererInput =
				document.Get("vprenderer.input", inputKey);
			const std::string legacyVpRenderer =
				document.Get("vprenderer", inputKey);
			if (!interimVpRendererInput.empty())
			{
				if (vpRendererInput.empty())
				{
					document.AddSection("vprenderer.input_processing");
					document.SetKnown("vprenderer.input_processing", inputKey,
						interimVpRendererInput);
				}
				document.RemoveKnown("vprenderer.input", inputKey);
				migratedLegacyInputPolicy = true;
			}
			if (!legacyVpRenderer.empty())
			{
				if (vpRendererInput.empty() && interimVpRendererInput.empty())
				{
					document.AddSection("vprenderer.input_processing");
					document.SetKnown("vprenderer.input_processing", inputKey,
						legacyVpRenderer);
				}
				document.RemoveKnown("vprenderer", inputKey);
				migratedLegacyInputPolicy = true;
			}
		}
		// ADR-0023 global [vpv] keys stored in legacy [vprenderer] must migrate to [vpv]
		// BEFORE createProfilePage("vprenderer") renames [vprenderer] -> [vprenderer.profile_1].
		// Preserve [vpv]-over-[vprenderer] precedence and leave non-global keys untouched.
		std::map<std::string, std::string> initialVpvKeys;
		for (const auto& entry : document.SectionSettings("vpv"))
			initialVpvKeys[ConfigFile::NormalizeName(entry.first)] = entry.second;
		std::set<std::string> handledKeys;
		for (const auto& setting : document.SectionSettings("vprenderer"))
		{
			const std::string normalizedKey = ConfigFile::NormalizeName(setting.first);
			if (!isKnownGlobalVpvKey(normalizedKey))
				continue;
			if (!handledKeys.insert(normalizedKey).second)
				continue;
			const auto existingIt = initialVpvKeys.find(normalizedKey);
			const bool hasExplicitVpvKey = (existingIt != initialVpvKeys.end());
			if (!hasExplicitVpvKey)
			{
				// Last-wins across duplicate legacy [vprenderer] entries, matching ConfigFile::Load.
				std::string legacyValue;
				for (const auto& candidate : document.SectionSettings("vprenderer"))
					if (ConfigFile::NormalizeName(candidate.first) == normalizedKey)
						legacyValue = candidate.second;
				if (!legacyValue.empty())
				{
					document.AddSection("vpv");
					document.SetKnown("vpv", normalizedKey.c_str(), legacyValue);
				}
			}
			else if (existingIt->second.empty() && !vpvGlobalKeyAllowsEmpty(normalizedKey))
			{
				// An explicit empty [vpv] choice key already overrode the legacy [vprenderer]
				// value above; clear all empty invalid entries so Apply saves a schema-valid file.
				while (document.RemoveKnown("vpv", normalizedKey.c_str())) {}
			}
			while (document.RemoveKnown("vprenderer", normalizedKey.c_str())) {}
			migratedLegacyInputPolicy = true;
		}
		// Removing an empty header is a visible migration (hunt 2, L9): the
		// presence of [vprenderer] alone selects the [general] validation.
		// F14: parse '=' as well as ':' and preserve sections that still contain comments.
		auto sectionHasComments = [](const ConfigEditorCore::ConfigDocument& doc, const std::string& wantedSection) -> bool
		{
			const std::string normalizedWanted = ConfigFile::NormalizeName(wantedSection);
			bool inside = false;
			for (size_t i = 0; i < doc.lines.size(); ++i)
			{
				std::string raw = doc.lines[i];
				if (i == 0 && raw.size() >= 3 &&
					static_cast<unsigned char>(raw[0]) == 0xEF &&
					static_cast<unsigned char>(raw[1]) == 0xBB &&
					static_cast<unsigned char>(raw[2]) == 0xBF)
				{
					raw.erase(0, 3);
				}
				const std::string stripped = ConfigFile::Trim(ConfigEditorCore::ConfigDocument::StripComment(raw));
				if (stripped.size() >= 2 && stripped.front() == '[' && stripped.back() == ']')
				{
					inside = ConfigFile::NormalizeName(stripped.substr(1, stripped.size() - 2)) == normalizedWanted;
					continue;
				}
				if (!inside)
					continue;
				const std::string trimmedRaw = ConfigFile::Trim(raw);
				if (!trimmedRaw.empty() && (trimmedRaw.front() == '#' || trimmedRaw.front() == ';'))
					return true;
				if (trimmedRaw.size() > stripped.size() && !stripped.empty())
					return true;
			}
			return false;
		};
		auto sectionHasSettings = [](const ConfigEditorCore::ConfigDocument& doc, const std::string& wantedSection) -> bool
		{
			const std::string normalizedWanted = ConfigFile::NormalizeName(wantedSection);
			bool inside = false;
			for (size_t i = 0; i < doc.lines.size(); ++i)
			{
				std::string raw = doc.lines[i];
				if (i == 0 && raw.size() >= 3 &&
					static_cast<unsigned char>(raw[0]) == 0xEF &&
					static_cast<unsigned char>(raw[1]) == 0xBB &&
					static_cast<unsigned char>(raw[2]) == 0xBF)
				{
					raw.erase(0, 3);
				}
				const std::string text = ConfigFile::Trim(ConfigEditorCore::ConfigDocument::StripComment(raw));
				if (text.size() >= 2 && text.front() == '[' && text.back() == ']')
				{
					inside = ConfigFile::NormalizeName(text.substr(1, text.size() - 2)) == normalizedWanted;
					continue;
				}
				if (!inside || text.empty())
					continue;
				const size_t colon = text.find(':');
				const size_t equal = text.find('=');
				const size_t sep = colon == std::string::npos ? equal :
					(equal == std::string::npos ? colon : (colon < equal ? colon : equal));
				if (sep != std::string::npos && !ConfigFile::Trim(text.substr(0, sep)).empty())
					return true;
			}
			return false;
		};
		for (const char* emptied : { "vprenderer.input", "vprenderer" })
		{
			if (sectionHasSettings(document, emptied) || sectionHasComments(document, emptied))
				continue;
			bool strippedLeadingBom = false;
			if (!document.lines.empty() && document.lines[0].size() >= 3 &&
				static_cast<unsigned char>(document.lines[0][0]) == 0xEF &&
				static_cast<unsigned char>(document.lines[0][1]) == 0xBB &&
				static_cast<unsigned char>(document.lines[0][2]) == 0xBF)
			{
				const std::string header = ConfigFile::Trim(
					ConfigEditorCore::ConfigDocument::StripComment(document.lines[0].substr(3)));
				if (header.size() >= 2 && header.front() == '[' && header.back() == ']' &&
					ConfigFile::NormalizeName(header.substr(1, header.size() - 2)) ==
					ConfigFile::NormalizeName(emptied))
				{
					document.lines[0].erase(0, 3);
					strippedLeadingBom = true;
				}
			}
			if (document.RemoveSection(emptied))
			{
				if (strippedLeadingBom && !document.lines.empty())
					document.lines[0].insert(0, "\xEF\xBB\xBF");
				migratedLegacyInputPolicy = true;
			}
			else if (strippedLeadingBom && !document.lines.empty())
			{
				document.lines[0].insert(0, "\xEF\xBB\xBF");
			}
		}
		return migratedLegacyInputPolicy;
	}

	bool MigrateSharpResidualStabilise(ConfigEditorCore::ConfigDocument& document)
	{
		bool migrated = false;
		for (const auto& section : document.SectionNames())
		{
			const std::string normSection = ConfigFile::NormalizeName(section);
			if (normSection != "vprenderer" && normSection.compare(0, 11, "vprenderer.") != 0)
				continue;
			const auto settings = document.SectionSettings(section);
			bool hasLegacy = false;
			std::string legacyValue;
			bool hasExplicitSharp = false;
			for (const auto& setting : settings)
			{
				const std::string nk = ConfigFile::NormalizeName(setting.first);
				if (nk == "cnn_residual_stabilise")
				{
					hasLegacy = true;
					legacyValue = setting.second;   // last-wins across duplicates, matching ConfigFile::Load
				}
				else if (nk == "sharp_residual_stabilise" && !setting.second.empty())
				{
					hasExplicitSharp = true;
				}
			}
			if (!hasLegacy)
				continue;
			if (!hasExplicitSharp && !legacyValue.empty())
				document.SetKnown(section, "sharp_residual_stabilise", legacyValue);
			while (document.RemoveKnown(section, "cnn_residual_stabilise")) {}
			migrated = true;
		}
		return migrated;
	}

	bool MigrateRetiredChoices(ConfigEditorCore::ConfigDocument& document, std::vector<std::string>& notes)
	{
		bool migrated = false;
		for (const auto& section : document.SectionNames())
		{
			const std::string normSection = ConfigFile::NormalizeName(section);
			if (normSection != "vprenderer" && normSection.compare(0, 11, "vprenderer.") != 0)
				continue;
			for (const auto& setting : document.SectionSettings(section))
			{
				const std::string key = ConfigFile::NormalizeName(setting.first);
				const RetiredChoice::Migration* retired = RetiredChoice::Find(key, setting.second);
				if (retired == nullptr)
					continue;
				document.SetKnown(section, key.c_str(), retired->newValue);
				notes.push_back(RetiredChoice::Note(section, *retired));
				migrated = true;
			}
		}
		return migrated;
	}

	std::string RetiredChoiceStatusText(const std::vector<std::string>& notes)
	{
		std::string text = "Retired choices were replaced by their defaults (saving Config rewrites the file, with a backup): ";
		for (size_t i = 0; i < notes.size(); ++i)
			text += (i ? "; " : "") + notes[i];
		return text;
	}
}

void VpvConfigEditorAccess::MigrateRefreshKeys(ConfigEditorWindow& win)
{
	if (!win.configurationLoaded_ || !win.document_) return;
	bool migrated = false;
	for (const auto& section : win.document_->SectionNames())
	{
		if (!RefreshKey::IsKeyedSection(ConfigFile::NormalizeName(section))) continue;
		const auto settings = win.document_->SectionSettings(section);
		std::vector<std::string> keys;
		for (const auto& setting : settings) keys.push_back(ConfigFile::NormalizeName(setting.first));
		for (const auto& rename : RefreshKey::PlanSection(keys))
		{
			std::string value;
			for (const auto& setting : settings)
				if (ConfigFile::NormalizeName(setting.first) == rename.from) value = setting.second;
			if (!rename.drop)
				win.document_->SetKnown(section, rename.to.c_str(), value);
			win.document_->RemoveKnown(section, rename.from.c_str());
			migrated = true;
		}
	}
	if (migrated)
	{
		win.dirty_ = true;
		win.hasPendingMigrations_ = true;
		win.document_->requiresMigrationBackup = win.document_->existedAtLoad;
	}
}

void VpvConfigEditorAccess::MigrateLegacyQueueOwnership(ConfigEditorWindow& win)
{
	// Fold legacy queue ownership into the first ordered queue profile in the
	// pending document. Compatibility readers remain in place for old files,
	// but every save from this editor uses [queue.*] exclusively.
	if (!win.configurationLoaded_ || !win.document_) return;
	const QStringList queues = win.profileSections(QStringLiteral("queue"));
	if (queues.isEmpty()) return;
	QString baseline = queues.front();
	for (const QString& queueSection : queues)
		if (queueSection.compare(QStringLiteral("queue"), Qt::CaseInsensitive) == 0)
		{
			baseline = queueSection;
			break;
		}
	bool migrated = false;
	auto migrate = [&win, &baseline, &migrated](const QString& oldSection,
		const QString& oldKey, const QString& newKey)
	{
		const QString legacy = win.value(oldSection, oldKey);
		if (legacy.isEmpty()) return;
		if (win.value(baseline, newKey).isEmpty())
			win.document_->SetKnown(baseline.toStdString(),
				newKey.toStdString().c_str(), legacy.toUtf8().constData());
		win.document_->RemoveKnown(oldSection.toStdString(),
			oldKey.toStdString().c_str());
		migrated = true;
	};
	migrate(QStringLiteral("queue_recovery"),
		QStringLiteral("reset_after_render_restart_seconds"),
		QStringLiteral("reset_after_render_restart_seconds"));
	migrate(QStringLiteral("queue_recovery"),
		QStringLiteral("reset_queue_too_large_percent"),
		QStringLiteral("reset_queue_too_large_percent"));
	migrate(QStringLiteral("directshow"),
		QStringLiteral("presentation_lead_frames"),
		QStringLiteral("lead_frames"));
	migrate(QStringLiteral("command_line"),
		QStringLiteral("queue_size"), QStringLiteral("queue_size"));
	migrate(QStringLiteral("general"),
		QStringLiteral("queue_size"), QStringLiteral("queue_size"));
	for (const QString& queueSection : queues)
	{
		const QString legacy = win.value(queueSection,
			QStringLiteral("steady_reserve_frames"));
		if (legacy.isEmpty()) continue;
		if (win.value(queueSection, QStringLiteral("target_frames")).isEmpty())
			win.document_->SetKnown(queueSection.toStdString(), "target_frames",
				legacy.toUtf8().constData());
		win.document_->RemoveKnown(queueSection.toStdString(),
			"steady_reserve_frames");
		migrated = true;
	}
	if (!migrated) return;
	win.dirty_ = true;
	win.hasPendingMigrations_ = true;
	win.document_->requiresMigrationBackup = win.document_->existedAtLoad;
}

void VpvConfigEditorAccess::MigrateLegacyRendererName(ConfigEditorWindow& win)
{
	// Keep old configurations loadable, but migrate the former public display
	// name in the pending document so the next editor save uses the final name.
	const QString configuredRenderer = win.value(QStringLiteral("general"), QStringLiteral("renderer")).trimmed();
	if (!win.configurationLoaded_ || !win.document_ ||
		(configuredRenderer.compare(QStringLiteral("VideoProcessor Renderer (Alpha)"), Qt::CaseInsensitive) != 0 &&
		 configuredRenderer.compare(QStringLiteral("VP Renderer (Beta)"), Qt::CaseInsensitive) != 0 &&
		 configuredRenderer.compare(QStringLiteral("libplacebo"), Qt::CaseInsensitive) != 0))
		return;
	win.document_->SetKnown("general", "renderer", "VP Renderer");
	win.dirty_ = true;
	win.hasPendingMigrations_ = true;
	win.document_->requiresMigrationBackup = win.document_->existedAtLoad;
}

void VpvConfigEditorAccess::MigrateProfileValueNormalisations(ConfigEditorWindow& win)
{
	// Rewrites that loadDetails used to make each time a profile was shown
	// (hunt 2, M2). They run once at load as real migrations so displaying a
	// profile never mutates the document.
	if (!win.configurationLoaded_ || !win.document_) return;
	bool migrated = false;
	for (const QString& section : win.profileSections(QStringLiteral("vprenderer.color")))
		for (const char* key : { "calibration_lut_bt709", "calibration_lut_p3_d65",
			"calibration_lut_bt2020" })
		{
			const QString raw = win.value(section, QString::fromLatin1(key));
			if (raw.isEmpty()) continue;
			const QString normalized = QDir::fromNativeSeparators(raw);
			if (normalized == raw) continue;
			win.document_->SetKnown(section.toStdString(), key, normalized.toStdString());
			migrated = true;
		}
	for (const QString& section : win.profileSections(QStringLiteral("vprenderer.scaling")))
	{
		const QString raw = win.value(section, QStringLiteral("downscaler")).trimmed().toLower();
		if (raw != QStringLiteral("none") && raw != QStringLiteral("ewa_lanczos")) continue;
		win.document_->SetKnown(section.toStdString(), "downscaler",
			QualityProfileMigration::PresetValue("high", "downscaler"));
		migrated = true;
	}
	for (const QString& section : win.profileSections(QStringLiteral("vprenderer.zoom")))
		for (const char* key : { "crop_narrower_content_aspect_limit",
			"crop_wider_content_aspect_limit" })
		{
			const QString raw = win.value(section, QString::fromLatin1(key));
			if (raw.isEmpty()) continue;
			AspectRatio ignored;
			std::string parseError;
			if (AspectRatioParser::Parse(raw.toStdString(), 1.0, 4.0, ignored, parseError))
				continue;
			win.document_->RemoveKnown(section.toStdString(), key);
			migrated = true;
		}
	std::vector<std::string> retiredNotes;
	if (Vpv::MigrateRetiredChoices(*win.document_, retiredNotes))
	{
		migrated = true;
		win.setStatus(QString::fromStdString(Vpv::RetiredChoiceStatusText(retiredNotes)));
	}
	if (!Vpv::MigrateSharpResidualStabilise(*win.document_) && !migrated) return;
	win.dirty_ = true;
	win.hasPendingMigrations_ = true;
	win.document_->requiresMigrationBackup = win.document_->existedAtLoad;
}

bool VpvConfigEditorAccess::FoldLegacyInputPolicy(ConfigEditorWindow& win)
{
	return win.document_ ? Vpv::FoldLegacyInputPolicy(*win.document_) : false;
}
