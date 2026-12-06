// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <ConfigFile.h>

#include <functional>
#include <map>
#include <string>
#include <vector>

struct ConfiguredShaderRule;

bool TargetShaderWhenDeclaresKeyPolicy(
	const std::string& rawWhen,
	const std::string& key,
	bool& declares,
	std::string& reason);

bool ReadTargetShaderCinemaOnlyPolicy(
	const ConfigFile& config,
	const std::string& section,
	bool& cinemaOnly);

namespace Vpv
{
	namespace TargetShaderPolicy
	{
		using CustomShaderParamTable = std::map<std::string, std::map<std::string, std::string>>;

		bool ParseCustomShaderParameters(
			const ConfigFile& config,
			const std::string& section,
			std::map<std::string, std::string>& parameters,
			bool& cinemaOnly,
			std::string& error);

		void CollectCustomShaderParameters(
			const ConfigFile& config,
			CustomShaderParamTable& table);

		// Collects param_* from hostConfig and overlays sidecar vpv.cfg param_* overrides
		// against each merged effective [shader.standard.*] section (even when vpvConfig
		// holds only param_* overrides and shader_type=custom lives in hostConfig).
		void CollectCustomShaderParametersWithSidecar(
			const ConfigFile& hostConfig,
			const ConfigFile& vpvConfig,
			CustomShaderParamTable& table);

		void ApplyCustomShaderParameters(
			const CustomShaderParamTable& table,
			std::vector<ConfiguredShaderRule>& rules);

		void PopulateCustomShaderParameters(
			const ConfigFile& config,
			std::vector<ConfiguredShaderRule>& rules);

		bool ResolveTargetShaderKeyWithSource(
			const ConfigFile& config,
			const std::string& key,
			const std::function<bool(const std::string&, std::string&)>& source,
			std::vector<std::string>& names,
			std::string& reason);

		void ResetTargetShaderSelections();
	}
}
