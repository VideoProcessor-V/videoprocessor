// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Stage B1: lightweight plugin factory declaration for LibplaceboPluginExports.cpp (0 TU).
// Keeps LibplaceboPluginExports.cpp decoupled from LibplaceboVideoRenderer.h's VP-V includes.

#include <cstddef>
#include <cstdint>
#include <Windows.h>

struct IRendererCallback;
class ITimingClock;
class IVideoRenderer;
enum class VideoConversionOverride;

namespace Vpv
{
	// Collapses AttachedForCreate() + build-identity log + config-path setup + null-callback
	// guard + new Vpv::Renderer(...) into one call in LibplaceboPluginExports.cpp.
	IVideoRenderer* CreateRenderer(
		IRendererCallback* callback,
		uint32_t rendererGeneration,
		HWND videoHwnd,
		ITimingClock* timingClock,
		bool useFrameQueue,
		size_t frameQueueMaxSize,
		VideoConversionOverride videoConversionOverride,
		const char* rendererConfigPath,
		const wchar_t* versionUrl,
		const wchar_t* versionBranch,
		int versionDirty,
		const wchar_t* versionDescribe,
		const char* buildId);
}
