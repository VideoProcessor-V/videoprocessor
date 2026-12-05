// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// GPU clock / P-state / temperature / throttle telemetry through NVML, loaded at run time (test support). Moved verbatim out of
// tests/harness/VirtualHdmiSoakCommon.h (H4 laptop & endurance hygiene; CFA-5) so a bench can read the clocks without the soak
// harness's renderer includes; the soak harness includes this header and uses it unchanged (namespace SoakCommon kept).

#include <windows.h>

#include <cmath>
#include <cstdlib>
#include <sstream>
#include <string>

namespace SoakCommon
{
	// The environment variable's value, empty when unset (the soak harness's SoakEnv, for the NVML path only).
	inline std::string NvmlEnv(const char* name)
	{
		char* v = nullptr;
		size_t n = 0;
		std::string value;
		if (_dupenv_s(&v, &n, name) == 0 && v)
			value = v;
		std::free(v);
		return value;
	}

	struct GpuTelemetrySnapshot
	{
		bool available = false;
		unsigned int graphicsMhz = 0;
		unsigned int memoryMhz = 0;
		int pstate = -1;
		unsigned int temperatureC = 0;
		unsigned long long throttleReasons = 0;
		std::string reasonDetail;

		std::string Format() const
		{
			if (!available)
				return "NVML unavailable" + (reasonDetail.empty() ? std::string() : (" (" + reasonDetail + ")"));
			std::ostringstream os;
			os << "NVML gfx=" << graphicsMhz << "MHz mem=" << memoryMhz << "MHz P" << pstate
			   << " temp=" << temperatureC << "C throttle=0x" << std::hex << throttleReasons << std::dec;
			return os.str();
		}
	};

	// Dynamic NVML reader (zero link dependency on nvml.lib; explicitly reports unavailability when absent).
	class NvmlTelemetryMonitor
	{
	public:
		NvmlTelemetryMonitor()
		{
			m_dll = LoadLibraryA("nvml.dll");
			if (!m_dll)
			{
				const std::string progFiles = NvmlEnv("ProgramFiles");
				if (!progFiles.empty())
					m_dll = LoadLibraryA((progFiles + "\\NVIDIA Corporation\\NVSMI\\nvml.dll").c_str());
			}
			if (!m_dll)
			{
				m_initError = "nvml.dll not found";
				return;
			}
			auto initFn = reinterpret_cast<InitFn>(GetProcAddress(m_dll, "nvmlInit_v2"));
			m_shutdownFn = reinterpret_cast<ShutdownFn>(GetProcAddress(m_dll, "nvmlShutdown"));
			auto getHandleFn = reinterpret_cast<GetHandleByIndexFn>(GetProcAddress(m_dll, "nvmlDeviceGetHandleByIndex_v2"));
			m_getClockFn = reinterpret_cast<GetClockInfoFn>(GetProcAddress(m_dll, "nvmlDeviceGetClockInfo"));
			m_getPstateFn = reinterpret_cast<GetPstateFn>(GetProcAddress(m_dll, "nvmlDeviceGetPerformanceState"));
			m_getTempFn = reinterpret_cast<GetTemperatureFn>(GetProcAddress(m_dll, "nvmlDeviceGetTemperature"));
			m_getThrottleFn = reinterpret_cast<GetThrottleReasonsFn>(GetProcAddress(m_dll, "nvmlDeviceGetCurrentClocksThrottleReasons"));
			if (!initFn || !m_shutdownFn || !getHandleFn || !m_getClockFn)
			{
				m_initError = "required NVML exports missing";
				return;
			}
			if (initFn() != 0)
			{
				m_initError = "nvmlInit_v2 failed";
				return;
			}
			m_initialized = true;
			if (getHandleFn(0, &m_device) != 0 || !m_device)
			{
				m_initError = "nvmlDeviceGetHandleByIndex_v2(0) failed";
				m_device = nullptr;
			}
		}

		~NvmlTelemetryMonitor()
		{
			if (m_initialized && m_shutdownFn)
				m_shutdownFn();
			if (m_dll)
				FreeLibrary(m_dll);
		}

		GpuTelemetrySnapshot Query() const
		{
			GpuTelemetrySnapshot snap;
			if (!m_initialized || !m_device)
			{
				snap.reasonDetail = m_initError;
				return snap;
			}
			// NVML ABI constants: NVML_CLOCK_GRAPHICS=0, NVML_CLOCK_MEM=2, NVML_TEMPERATURE_GPU=0.
			unsigned int gfx = 0, mem = 0, temp = 0;
			int pstate = -1;
			unsigned long long throttle = 0;
			const bool gotGfx = (m_getClockFn(m_device, 0, &gfx) == 0);
			if (m_getClockFn(m_device, 2, &mem) == 0)
				snap.memoryMhz = mem;
			if (m_getPstateFn && m_getPstateFn(m_device, &pstate) == 0)
				snap.pstate = pstate;
			if (m_getTempFn && m_getTempFn(m_device, 0, &temp) == 0)
				snap.temperatureC = temp;
			if (m_getThrottleFn && m_getThrottleFn(m_device, &throttle) == 0)
				snap.throttleReasons = throttle;
			snap.graphicsMhz = gfx;
			snap.available = gotGfx;
			if (!gotGfx)
				snap.reasonDetail = "nvmlDeviceGetClockInfo(GRAPHICS) failed";
			return snap;
		}

		// Derived steady-clock criterion (Rule 1): NVIDIA GPU Boost steps in 15 MHz bins; <= 3 bins (45 MHz)
		// drift in P0 with zero thermal/power-brake throttling indicates steady clock state.
		static bool IsSteadyP0(const GpuTelemetrySnapshot& start, const GpuTelemetrySnapshot& end,
			std::string& outWhyNot)
		{
			static constexpr double kThreeBoostBinsMhz = 45.0; // 3 x 15 MHz NVIDIA Boost bin
			// NVML throttle bitmask: SwThermalSlowdown (0x20) | HwThermalSlowdown (0x40) | HwPowerBrakeSlowdown (0x80).
			static constexpr unsigned long long kThermalOrPowerBrakeMask = 0x20ULL | 0x40ULL | 0x80ULL;
			if (!start.available || !end.available)
			{
				outWhyNot = "NVML unavailable";
				return false;
			}
			if (start.pstate != 0 || end.pstate != 0)
			{
				outWhyNot = "GPU not in P0 (start=P" + std::to_string(start.pstate) +
					", end=P" + std::to_string(end.pstate) + ")";
				return false;
			}
			const unsigned long long combinedThrottle = start.throttleReasons | end.throttleReasons;
			if ((combinedThrottle & kThermalOrPowerBrakeMask) != 0)
			{
				std::ostringstream os;
				os << "thermal/power-brake throttle active (start=0x" << std::hex << start.throttleReasons
				   << ", end=0x" << end.throttleReasons << ")";
				outWhyNot = os.str();
				return false;
			}
			const double delta = std::fabs(static_cast<double>(end.graphicsMhz) - static_cast<double>(start.graphicsMhz));
			if (delta > kThreeBoostBinsMhz)
			{
				std::ostringstream os;
				os << "graphics clock shifted " << start.graphicsMhz << "->" << end.graphicsMhz
				   << " MHz (>" << kThreeBoostBinsMhz << " MHz)";
				outWhyNot = os.str();
				return false;
			}
			outWhyNot.clear();
			return true;
		}

		NvmlTelemetryMonitor(const NvmlTelemetryMonitor&) = delete;
		NvmlTelemetryMonitor& operator=(const NvmlTelemetryMonitor&) = delete;

	private:
		using InitFn = int(__cdecl*)();
		using ShutdownFn = int(__cdecl*)();
		using GetHandleByIndexFn = int(__cdecl*)(unsigned int, void**);
		using GetClockInfoFn = int(__cdecl*)(void*, int, unsigned int*);
		using GetPstateFn = int(__cdecl*)(void*, int*);
		using GetTemperatureFn = int(__cdecl*)(void*, int, unsigned int*);
		using GetThrottleReasonsFn = int(__cdecl*)(void*, unsigned long long*);

		HMODULE m_dll = nullptr;
		bool m_initialized = false;
		void* m_device = nullptr;
		ShutdownFn m_shutdownFn = nullptr;
		GetClockInfoFn m_getClockFn = nullptr;
		GetPstateFn m_getPstateFn = nullptr;
		GetTemperatureFn m_getTempFn = nullptr;
		GetThrottleReasonsFn m_getThrottleFn = nullptr;
		std::string m_initError;
	};
}
