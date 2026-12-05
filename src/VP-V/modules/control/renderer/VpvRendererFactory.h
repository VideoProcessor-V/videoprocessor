// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Minimal plugin factory declaration for LibplaceboPluginExports.cpp (0 heavy headers).
//
// Defining VPV_RENDERER_FACTORY here (not in a props file, which would rebuild every renderer TU) switches
// Bill's exports file to the factory below. Bill's own identity log, configuration path and null-callback
// lines run first and stay verbatim; Bill's `return new LibplaceboVideoRenderer(...)` stays beside the call
// in the #else branch.
#define VPV_RENDERER_FACTORY 1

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
		IRendererCallback& callback,
		uint32_t rendererGeneration,
		HWND videoHwnd,
		ITimingClock* timingClock,
		bool useFrameQueue,
		size_t frameQueueMaxSize,
		VideoConversionOverride videoConversionOverride);
}
