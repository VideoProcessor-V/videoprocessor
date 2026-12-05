// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include <VP-V/modules/output/presentation/MonitorRefreshQuery.h>

#include <DisplayRefreshRatePolicy.h>
#include <VP-V/core/RateBounds.h>

#include <dwmapi.h>

#include <cmath>
#include <string>
#include <vector>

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

MonitorRefreshReading MonitorExactRefreshHz(HWND window)
{
	MonitorRefreshReading reading;
	if (!window)
		return reading;
	MONITORINFOEXW monitor{};
	monitor.cbSize = sizeof(monitor);
	if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor))
		return reading;
	const std::wstring device(monitor.szDevice);

	// 1. QueryDisplayConfig + ExtractDisplayConfigRefreshHz for exact rational refresh rate.
	// Retry cap (3) bounds ERROR_INSUFFICIENT_BUFFER retries during concurrent display topology churn.
	for (int attempt = 0; attempt < 3; ++attempt)
	{
		UINT32 pathCount = 0;
		UINT32 modeCount = 0;
		if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS ||
			pathCount == 0)
			break;
		std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
		std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount > 0 ? modeCount : 1);
		const LONG queryResult = QueryDisplayConfig(
			QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
		if (queryResult == ERROR_INSUFFICIENT_BUFFER)
			continue;
		if (queryResult != ERROR_SUCCESS)
			break;
		for (UINT32 i = 0; i < pathCount; ++i)
		{
			DISPLAYCONFIG_SOURCE_DEVICE_NAME sourceName{};
			sourceName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
			sourceName.header.size = sizeof(sourceName);
			sourceName.header.adapterId = paths[i].sourceInfo.adapterId;
			sourceName.header.id = paths[i].sourceInfo.id;
			if (DisplayConfigGetDeviceInfo(&sourceName.header) == ERROR_SUCCESS &&
				device == sourceName.viewGdiDeviceName)
			{
				const double hz = ExtractDisplayConfigRefreshHz(paths[i], modes.data(), modeCount);
				if (hz > 0.0)
				{
					reading.hz = hz;
					reading.exact = true;
					return reading;
				}
			}
		}
		break;
	}

	// 2. Fallback to EnumDisplaySettingsExW integer Hz (exact = false marks integer-only precision).
	DEVMODEW mode{};
	mode.dmSize = sizeof(mode);
	if (EnumDisplaySettingsExW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &mode, 0) &&
		mode.dmDisplayFrequency > 1)
	{
		const double hz = static_cast<double>(mode.dmDisplayFrequency);
		if (DisplayRefreshBounds::Accepts(hz))
		{
			reading.hz = hz;
			reading.exact = false;
		}
	}
	return reading;
}

bool RefreshRateMatches(double actualHz, double targetHz, bool exactSource)
{
	if (!(actualHz > 0.0) || !(targetHz > 0.0) || !std::isfinite(actualHz) || !std::isfinite(targetHz))
		return false;
	const double ratio = actualHz / targetHz;
	if (!std::isfinite(ratio))
		return false;
	const double nearest = std::floor(ratio + 0.5);
	if (!(nearest >= 1.0))
		return false;
	const double expectedHz = nearest * targetHz;
	if (!std::isfinite(expectedHz))
		return false;
	// Derived from the NTSC 1000/1001 fractional-rate separation (1 / 1001 ~= 999 ppm):
	// half that separation sits midway between an exact multiple and its 1000/1001 partner,
	// rejecting 23.976 on 24.000 (and 59.94 on 60.00) while admitting EDID/CVT clock rounding.
	constexpr double kExactRelativeTolerance = 0.5 / 1001.0;
	if (std::fabs(actualHz - expectedHz) <= kExactRelativeTolerance * expectedHz)
		return true;
	if (exactSource)
		return false;
	// Integer-Hz fallback (EnumDisplaySettingsExW dmDisplayFrequency): Windows truncates
	// fractional rates (floor: 23.976 -> 23, 59.94 -> 59) and some drivers round to nearest
	// integer (round: 23.976 -> 24, 59.94 -> 60). 1e-6 is a purely numerical equality guard.
	const double floored = std::floor(expectedHz);
	const double rounded = std::floor(expectedHz + 0.5);
	return std::fabs(actualHz - floored) <= 1e-6 || std::fabs(actualHz - rounded) <= 1e-6;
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
