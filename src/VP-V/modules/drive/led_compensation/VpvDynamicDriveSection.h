// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// VP-V [dynamic_drive.*] <-> [led_drive.*] section-alias resolution outside Bill's
// untouched ConfigEditorCore.{h,cpp}. A config that spells the section [dynamic_drive.*]
// (without [led_drive.*] of the same name) keeps being read and edited in place; with
// both present, or neither, [led_drive.*] wins (VP's precedence). Any other section is
// returned unchanged.

#include <VideoProcessor-ConfigCore/ConfigEditorCore.h>
#include <ConfigFile.h>
#include <VP-V/modules/drive/led_compensation/LedDriveConfig.h>

#include <string>

namespace Vpv
{
	namespace ConfigAlias
	{
		inline std::string StoredSection(
			const ConfigEditorCore::ConfigDocument& document,
			const std::string& wantedSection)
		{
			const std::string normalized = ConfigFile::NormalizeName(wantedSection);
			if (normalized.rfind("led_drive", 0) != 0 || !LedDrive::IsLedDriveSection(normalized))
				return wantedSection;
			const std::string alias = LedDrive::LedDriveSectionAlias(normalized);
			bool hasLegacy = false;
			bool hasAlias = false;
			for (const std::string& raw : document.lines)
			{
				const std::string text = ConfigFile::Trim(
					ConfigEditorCore::ConfigDocument::StripComment(raw));
				if (text.size() < 2 || text.front() != '[' || text.back() != ']')
					continue;
				const std::string name = ConfigFile::NormalizeName(
					text.substr(1, text.size() - 2));
				hasLegacy = hasLegacy || name == normalized;
				hasAlias = hasAlias || name == alias;
			}
			return hasAlias && !hasLegacy ? alias : wantedSection;
		}
	}
}
