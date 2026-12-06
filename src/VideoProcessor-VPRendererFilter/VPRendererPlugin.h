// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// VP Renderer DirectShow filter: loads VideoProcessorVPRenderer.dll once per
// process (probe order in VPRendererFilterPluginCheck.h), checks it like the
// executable does (API version first, then flavor) and keeps it loaded.

#include <vprenderer/LibplaceboRendererPluginApi.h>

#include <string>
#include <vector>


namespace VPRendererFilter
{
	struct LoadedPlugin
	{
		HMODULE module = nullptr;
		VideoProcessorLibplaceboCreateRendererFn createRenderer = nullptr;
		VideoProcessorLibplaceboDestroyRendererFn destroyRenderer = nullptr;
		std::wstring path;
		// Why the plugin is unusable (logged once); empty when loaded.
		std::string failure;

		bool IsLoaded() const { return module != nullptr; }
	};

	// Default flavor matches VP-V's promoted "VP Renderer" (vprenderer-beta\VideoProcessorVPRendererBeta.dll).
	// Callers may override via FileHostSettings::useBetaLibplacebo ([general] use_beta_libplacebo / renderer).
	constexpr bool kUseBetaPlugin = true;

	const LoadedPlugin& GetVPRendererPlugin(bool useBetaPlugin = kUseBetaPlugin);

	// Returns the plugin module handles already loaded in this process (never triggers LoadLibrary).
	std::vector<HMODULE> GetLoadedVPRendererPluginModules();

	// Directory of the module containing the filter (VPRendererFilter.ax).
	std::wstring FilterModuleDirectory();
	std::wstring FilterModulePath();
	HMODULE FilterModuleHandle();
}
