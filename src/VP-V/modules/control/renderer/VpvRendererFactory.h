// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Minimal plugin factory declaration for LibplaceboPluginExports.cpp (0 heavy headers).

#include <cstddef>
#include <cstdint>
#include <Windows.h>

struct IRendererCallback;
class ITimingClock;
class IVideoRenderer;
enum class VideoConversionOverride;

namespace Vpv
{
	IVideoRenderer* CreateRenderer(
		IRendererCallback* callback,
		uint32_t rendererGeneration,
		HWND videoHwnd,
		ITimingClock* timingClock,
		bool useFrameQueue,
		size_t frameQueueMaxSize,
		VideoConversionOverride videoConversionOverride,
		const char* rendererConfigPath);
}
