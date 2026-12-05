// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// D11 (owner 2026-12-05): load-time migration of the removed choices interpolation_grain=blend and dither_vectors=own to
// their defaults (preserve / auto) in every [vprenderer] and [vprenderer.*] section of a document (vpv.cfg, and the
// legacy copy in VideoProcessor.cfg). Returns true iff any value was changed; `notes` receives one sentence per changed
// value naming the profile section, key, old and new value (RetiredChoice::Note). The caller shows the notes once in
// Config (status line) and marks the document for the backup-before-rewrite.
#include <string>
#include <vector>

namespace ConfigEditorCore { struct ConfigDocument; }

namespace Vpv
{
	bool MigrateRetiredChoices(ConfigEditorCore::ConfigDocument& document, std::vector<std::string>& notes);

	// The notes as the one visible Config line.
	std::string RetiredChoiceStatusText(const std::vector<std::string>& notes);
}
