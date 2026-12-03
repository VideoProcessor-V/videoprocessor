// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include <DisplayRefreshRatePolicy.h>
#include <VP-V/core/RateBounds.h>

#include <dwmapi.h>

// Integer refresh of the monitor showing the output window, for the
// {{refresh_hz}} custom-hook template. 0 when unknown.
double MonitorRefreshHz(HWND window)
{
	if (!window) return 0.0;
	MONITORINFOEXW monitor{};
	monitor.cbSize = sizeof(monitor);
	if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor))
		return 0.0;
	DEVMODEW mode{};
	mode.dmSize = sizeof(mode);
	if (!EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &mode) ||
		mode.dmDisplayFrequency <= 1)
		return 0.0;
	return static_cast<double>(mode.dmDisplayFrequency);
}

// Render-ahead open loop (2026-10-17): extract the exact rational refresh rate
// from an active DisplayConfig target path. 0 when unknown.
double ExtractDisplayConfigRefreshHz(const DISPLAYCONFIG_PATH_INFO& path,
	const DISPLAYCONFIG_MODE_INFO* modes, UINT32 modeCount)
{
	const auto hzOf = [](const DISPLAYCONFIG_RATIONAL& r)
	{
		const double hz = r.Denominator ? static_cast<double>(r.Numerator) / static_cast<double>(r.Denominator) : 0.0;
		return DisplayRefreshBounds::Accepts(hz) ? hz : 0.0;
	};
	const UINT32 index = path.targetInfo.modeInfoIdx;
	if (modes && index != DISPLAYCONFIG_PATH_MODE_IDX_INVALID && index < modeCount &&
		modes[index].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET)
	{
		const double hz = hzOf(modes[index].targetMode.targetVideoSignalInfo.vSyncFreq);
		if (hz > 0.0)
			return hz;
	}
	return path.targetInfo.targetAvailable ? hzOf(path.targetInfo.refreshRate) : 0.0;
}

// DWM's composition timing (non-blocking; hwnd must be null since Windows 8.1):
// its refresh period as a rate and its last vblank (QPC). dwmapi is loaded once
// and kept, as the renderer does not link it.
bool DwmCompositionTiming(double& hz, int64_t& vblankQpc)
{
	hz = 0.0;
	vblankQpc = 0;
	using Fn = HRESULT(WINAPI*)(HWND, DWM_TIMING_INFO*);
	static const Fn getTiming = []() -> Fn
	{
		const HMODULE module = LoadLibraryW(L"dwmapi.dll");
		return module ? reinterpret_cast<Fn>(GetProcAddress(module, "DwmGetCompositionTimingInfo")) : nullptr;
	}();
	LARGE_INTEGER frequency{};
	if (!getTiming || !QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0)
		return false;
	DWM_TIMING_INFO timing{};
	timing.cbSize = sizeof(timing);
	if (FAILED(getTiming(nullptr, &timing)) || timing.qpcRefreshPeriod == 0)
		return false;
	const double rate = static_cast<double>(frequency.QuadPart) / static_cast<double>(timing.qpcRefreshPeriod);
	if (!DisplayRefreshBounds::Accepts(rate))
		return false;
	hz = rate;
	vblankQpc = static_cast<int64_t>(timing.qpcVBlank);
	return true;
}
