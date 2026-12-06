// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CF-C SHADERSEL: the user's resolved shader selection as VP's custom-hook chain sees it.
// Bill's SetConfiguredShaderSelection resolves the profile's shader rules and handles only the NLS / off rules itself;
// it notifies VP-V (one VPV-HOOK) so the same list reaches VP's chain (sigma-delta and other user rules).
// Pure: no renderer state. The Original pathway never records and never asks for a chain reconfigure.
#pragma once

#include <microsoft_directshow/MadVRShaderLoader.h>

#include <cstdint>
#include <string>
#include <vector>

namespace Vpv
{
namespace RendererHost
{
	struct ShaderSelectionRecord
	{
		std::vector<ConfiguredShaderRule> requested;
		std::string selectorRaw;
		bool set = false;
		uint64_t generation = 0;
	};

	// VP-V: stores the selection, marks it set and bumps the generation (a new selection with the same list is still
	// a new generation). Original: returns false and leaves the record untouched.
	inline bool RecordShaderSelection(ShaderSelectionRecord& r, const std::string& selector,
		const std::vector<ConfiguredShaderRule>& requested, bool originalPathway)
	{
		if (originalPathway)
			return false;
		r.requested = requested;
		r.selectorRaw = selector;
		r.set = true;
		++r.generation;
		return true;
	}

	// The chain is (re)configured when the dither mode changed, a new selection was recorded,
	// or custom shader param_* overrides changed since the last configure. Never on the Original pathway.
	inline bool ChainNeedsConfigure(const std::string& mode, const std::string& appliedMode,
		uint64_t generation, uint64_t appliedGeneration, bool originalPathway,
		bool customParamsChanged = false)
	{
		if (originalPathway)
			return false;
		return mode != appliedMode || generation != appliedGeneration || customParamsChanged;
	}
}
}
