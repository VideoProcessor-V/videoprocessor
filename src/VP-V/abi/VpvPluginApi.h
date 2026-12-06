// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// VP-V renderer-DLL C export names and typedefs (carried cleanly outside Bill's
// untouched vprenderer/LibplaceboRendererPluginApi.h).

#define VP_LIBPLACEBO_BUILD_ID_EXPORT "VideoProcessorLibplaceboGetBuildId"
#define VP_LIBPLACEBO_END_HELD_LED_DRIVE_EXPORT "VideoProcessorLibplaceboEndHeldLedDrive"
#define VP_LIBPLACEBO_SHUTDOWN_EXPORT "VideoProcessorLibplaceboShutdown"

extern "C"
{
	typedef const char* (__cdecl* VideoProcessorLibplaceboGetBuildIdFn)();
	typedef int (__cdecl* VideoProcessorLibplaceboEndHeldLedDriveFn)();
	typedef void (__cdecl* VideoProcessorLibplaceboShutdownFn)();
}
