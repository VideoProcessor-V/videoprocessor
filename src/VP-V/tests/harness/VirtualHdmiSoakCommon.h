// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Shared header-only RAII harness for the Exhaustive Virtual HDMI Soak Suite (Phases 7-13).
// Leaves VirtualHdmiSoakTests.cpp (Phases 1-6) 100% unmodified.
//
// Key design contracts enforced here:
//   - MUST-3: Physical window geometry guard (DisplayWindowGeometry::PhysicalCoordinates +
//     WM_GETMINMAXINFO {8192, 8192} + hard-assert cv.width == opt.windowWidth && cv.height == opt.windowHeight).
//   - MUST-5: Zero cross-DLL VramUsers reads; VRAM tracking uses IDXGIAdapter3::QueryVideoMemoryInfo.
//   - MUST-7: WIC 16-bit PNG -> CapturedImage10, MakeDirectClip via HardwarePrerequisites::RequireOrSkip,
//     bar-free center-crop decoder, MakeVideoState with explicit EOTF/ColorSpace/dolbyVisionTunnel.
//   - MUST-8: Hermetic VP_SOAK_CUSTOM_DLL loader syncing VP_TEST_SHADER_DIR + fresh VP_TEST_SHADER_CACHE_DIR.
//   - SHOULD-2: 2 ms sub-vsync consecutive-subframe capture polling verifying identical "source_sequence".
//   - SHOULD-4: Exact emitted log token scanners (zero casing typos).
//   - Phase 13: Crash-safe per-run manifest writer flushed to disk before run execution.

#include "CppUnitTest.h"

#include <atlbase.h>
#include <dwmapi.h>
#include <dxgi1_4.h>
#include <psapi.h>
#include <wincodec.h>
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "windowscodecs.lib")

#include <ConfigFile.h>
#include <VP-V/tests/SettingsTestSupport.h>
#include <DisplayMode.h>
#include <DisplayWindowGeometry.h>
#include <VP-V/core/lib/DolbyVisionTunnelSourceState.h>
#include <HDRData.h>
#include <IRenderer.h>
#include <ITimingClock.h>
#include <MainConfigSchema.h>
#include <P210FrameLayout.h>
#include <RendererProfileConfig.h>
#include <SubtitleRepositionMode.h>
#include <UnifiedProfileRuntime.h>
#include <VideoFrame.h>
#include <VideoState.h>
#include <VP-V/modules/input/signal/dv_loopback/DvCaptureContainer.h>
#include <VP-V/modules/input/signal/dv_loopback/DvTunnelPacker.h>
#include <vprenderer/LibplaceboRendererPluginApi.h>

#include <VP-V/abi/VpvHostCalls.h>
#include <VP-V/abi/VpvPluginGuard.h>
#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/tests/harness/VirtualHdmiSoakInvariants.h>
#include <VP-V/tests/harness/VirtualHdmiSoakDetectors.h>
#include <VP-V/tests/harness/VirtualHdmiSoakPreflight.h>
#include <VP-V/tests/support/DolbyVisionTunnelSender.h>
#include <VP-V/tests/support/NvmlTelemetry.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/tests/support/RealClipLibrary.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fstream>
#include <functional>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace SoakCommon
{
	using SoakPreflight::RequireWritableTesthostScreenshots;
	using namespace Microsoft::VisualStudio::CppUnitTestFramework;

	inline std::mutex& LogMutex()
	{
		static std::mutex m;
		return m;
	}

	inline std::vector<std::string>& LogLines()
	{
		static std::vector<std::string> lines;
		return lines;
	}

	inline std::vector<std::chrono::steady_clock::time_point>& LogTimes()
	{
		static std::vector<std::chrono::steady_clock::time_point> times;
		return times;
	}

	inline void __cdecl CaptureLogSink(const char* message)
	{
		const auto now = std::chrono::steady_clock::now();
		std::lock_guard<std::mutex> guard(LogMutex());
		LogLines().emplace_back(message ? message : "");
		LogTimes().push_back(now);
	}

	inline size_t CurrentLogCount()
	{
		std::lock_guard<std::mutex> guard(LogMutex());
		return LogLines().size();
	}

	inline size_t CountCompletedCapturesInLog()
	{
		std::lock_guard<std::mutex> guard(LogMutex());
		size_t n = 0;
		for (const std::string& line : LogLines())
			if (line.find("Rendered-output capture complete") != std::string::npos)
				++n;
		return n;
	}

	inline std::wstring WideOf(const std::string& s)
	{
		return std::wstring(s.begin(), s.end());
	}

	inline std::string UpperOf(std::string s)
	{
		for (size_t i = 0; i < s.size(); ++i)
			s[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[i])));
		return s;
	}

	inline std::string SoakEnv(const char* name)
	{
		char* v = nullptr;
		size_t n = 0;
		std::string value;
		if (_dupenv_s(&v, &n, name) == 0 && v)
			value = v;
		std::free(v);
		return value;
	}

	inline void SetBothEnv(const char* name, const std::string* value)
	{
		if (value)
		{
			_putenv_s(name, value->c_str());
			SetEnvironmentVariableA(name, value->c_str());
		}
		else
		{
			_putenv_s(name, "");
			SetEnvironmentVariableA(name, nullptr);
		}
	}

	class ScopedEnvVar
	{
	public:
		ScopedEnvVar(const char* name, const std::string& nextValue)
			: m_name(name)
		{
			char buf[4096] = {};
			const DWORD got = GetEnvironmentVariableA(name, buf, static_cast<DWORD>(sizeof(buf)));
			if (got > 0 && got < sizeof(buf))
			{
				m_hadPrev = true;
				m_prev.assign(buf, got);
			}
			else
			{
				const std::string crt = SoakEnv(name);
				if (!crt.empty())
				{
					m_hadPrev = true;
					m_prev = crt;
				}
			}
			SetBothEnv(m_name.c_str(), &nextValue);
			if (m_name == "VP_DEBUG_COMPUTE_ONCE")
				ComputeOnce::RefreshFromEnvironment();
		}
		~ScopedEnvVar()
		{
			SetBothEnv(m_name.c_str(), m_hadPrev ? &m_prev : nullptr);
			if (m_name == "VP_DEBUG_COMPUTE_ONCE")
				ComputeOnce::RefreshFromEnvironment();
		}
		ScopedEnvVar(const ScopedEnvVar&) = delete;
		ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;

	private:
		std::string m_name;
		std::string m_prev;
		bool m_hadPrev = false;
	};

	inline std::string BinaryFolder()
	{
		char here[MAX_PATH] = {};
		HMODULE self = nullptr;
		GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCSTR>(&CaptureLogSink), &self);
		GetModuleFileNameA(self, here, MAX_PATH);
		const std::string binary(here);
		return binary.substr(0, binary.find_last_of("\\/") + 1);
	}

	inline std::string StripTrailingSlash(std::string p)
	{
		while (!p.empty() && (p.back() == '\\' || p.back() == '/'))
			p.pop_back();
		return p;
	}

	inline std::string DirectoryOfPath(const std::string& path)
	{
		const size_t pos = path.find_last_of("\\/");
		return pos == std::string::npos ? std::string() : path.substr(0, pos);
	}

	// Derives the matching shader root for a custom DLL path (MUST-8):
	// if DLL sits inside "...\vprenderer\VideoProcessorVPRenderer.dll", returns "...";
	// otherwise returns the DLL's own directory.
	inline std::string CustomDllShaderRoot(const std::string& customDllPath)
	{
		const std::string overrideDir = StripTrailingSlash(SoakEnv("VP_SOAK_CUSTOM_SHADER_DIR"));
		if (!overrideDir.empty())
			return overrideDir;
		std::string dllDir = StripTrailingSlash(DirectoryOfPath(customDllPath));
		const size_t slash = dllDir.find_last_of("\\/");
		if (slash != std::string::npos)
		{
			const std::string leaf = UpperOf(dllDir.substr(slash + 1));
			if (leaf == "VPRENDERER")
				return dllDir.substr(0, slash);
		}
		return dllDir;
	}

	inline void RemoveFolderTree(const std::string& folder)
	{
		WIN32_FIND_DATAA found{};
		const HANDLE search = FindFirstFileA((folder + "\\*").c_str(), &found);
		if (search != INVALID_HANDLE_VALUE)
		{
			do
			{
				const std::string name = found.cFileName;
				if (name == "." || name == "..") continue;
				const std::string path = folder + "\\" + name;
				if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
					RemoveFolderTree(path);
				else
				{
					SetFileAttributesA(path.c_str(), FILE_ATTRIBUTE_NORMAL);
					DeleteFileA(path.c_str());
				}
			} while (FindNextFileA(search, &found));
			FindClose(search);
		}
		RemoveDirectoryA(folder.c_str());
	}

	class TempFolderScope
	{
	public:
		explicit TempFolderScope(const std::string& suffix)
		{
			static std::atomic<uint64_t> s_seq{ 0 };
			char tempPath[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, tempPath);
			m_path = std::string(tempPath) + suffix + "-" + std::to_string(GetCurrentProcessId()) +
				"-" + std::to_string(++s_seq);
			RemoveFolderTree(m_path);
			CreateDirectoryA(m_path.c_str(), nullptr);
		}
		~TempFolderScope()
		{
			RemoveFolderTree(m_path);
		}
		const std::string& Path() const { return m_path; }
		TempFolderScope(const TempFolderScope&) = delete;
		TempFolderScope& operator=(const TempFolderScope&) = delete;

	private:
		std::string m_path;
	};

	// -------------------------------------------------------------------------
	// H4: Laptop & Endurance Hygiene — Sleep Prevention, Mains Power, NVML Telemetry
	// -------------------------------------------------------------------------
	class ScopedKeepAwake
	{
	public:
		ScopedKeepAwake()
		{
			m_active = (SetThreadExecutionState(
				ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED) != 0);
		}
		~ScopedKeepAwake()
		{
			if (m_active)
				SetThreadExecutionState(ES_CONTINUOUS);
		}
		bool Active() const { return m_active; }
		ScopedKeepAwake(const ScopedKeepAwake&) = delete;
		ScopedKeepAwake& operator=(const ScopedKeepAwake&) = delete;

	private:
		bool m_active = false;
	};

	struct PowerStatusSnapshot
	{
		bool known = false;
		bool acOnline = false;
		int batteryPercent = -1;
		bool batterySaver = false;

		std::string Format() const
		{
			if (!known)
				return "AC=unknown";
			std::ostringstream os;
			os << "AC=" << (acOnline ? "online" : "BATTERY");
			if (batteryPercent >= 0)
				os << " batt=" << batteryPercent << "%";
			if (batterySaver)
				os << " saver=on";
			return os.str();
		}
	};

	inline PowerStatusSnapshot QueryPowerStatus()
	{
		PowerStatusSnapshot snap;
		SYSTEM_POWER_STATUS sps{};
		if (GetSystemPowerStatus(&sps) != FALSE)
		{
			snap.known = (sps.ACLineStatus == 0 || sps.ACLineStatus == 1);
			snap.acOnline = (sps.ACLineStatus == 1);
			snap.batteryPercent = (sps.BatteryLifePercent <= 100) ? static_cast<int>(sps.BatteryLifePercent) : -1;
			snap.batterySaver = (sps.SystemStatusFlag != 0);
		}
		return snap;
	}

	inline double ExactMonitorHz()
	{
		DEVMODEW mode{};
		mode.dmSize = sizeof(mode);
		if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1)
			return static_cast<double>(mode.dmDisplayFrequency);
		return 60.0;
	}

	// -------------------------------------------------------------------------
	// Process & DXGI Memory / Handle Telemetry (MUST-5: zero cross-DLL VramUsers)
	// -------------------------------------------------------------------------
	struct MemorySample
	{
		int frameIndex = 0;
		double vramMiB = 0.0;
		double workingSetMiB = 0.0;
		double privateBytesMiB = 0.0;
		uint32_t handleCount = 0;
	};

	inline double GetProcessPrivateBytesMiB()
	{
		PROCESS_MEMORY_COUNTERS_EX pmc{};
		pmc.cb = sizeof(pmc);
		const BOOL ok = GetProcessMemoryInfo(GetCurrentProcess(),
			reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
		Assert::IsTrue(ok != FALSE, L"GetProcessMemoryInfo failed");
		return static_cast<double>(pmc.PrivateUsage) / (1024.0 * 1024.0);
	}

	inline uint32_t GetCurrentProcessHandleCount()
	{
		DWORD count = 0;
		const BOOL ok = ::GetProcessHandleCount(GetCurrentProcess(), &count);
		Assert::IsTrue(ok != FALSE, L"GetProcessHandleCount failed");
		return static_cast<uint32_t>(count);
	}

	class NvidiaAdapterMonitor
	{
	public:
		bool Initialize(std::string& outName, std::string& error)
		{
			CComPtr<IDXGIFactory4> factory;
			if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
			{
				error = "CreateDXGIFactory1 failed";
				return false;
			}
			for (UINT i = 0;; ++i)
			{
				CComPtr<IDXGIAdapter1> adapter;
				if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND)
					break;
				DXGI_ADAPTER_DESC1 desc{};
				if (FAILED(adapter->GetDesc1(&desc)))
					continue;
				if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
					continue;
				std::string name;
				for (const wchar_t* p = desc.Description; *p; ++p)
					name.push_back(static_cast<char>(*p < 128 ? *p : '?'));
				if (UpperOf(name).find("NVIDIA") != std::string::npos)
				{
					CComPtr<IDXGIAdapter3> adapter3;
					if (SUCCEEDED(adapter->QueryInterface(IID_PPV_ARGS(&adapter3))))
					{
						m_adapter3 = adapter3;
						m_name = name;
						outName = name;
						return true;
					}
				}
			}
			error = "no hardware NVIDIA DXGI adapter found";
			return false;
		}

		double QueryLocalVramMiB(bool allowZero = false) const
		{
			Assert::IsNotNull(m_adapter3.p, L"NvidiaAdapterMonitor::QueryLocalVramMiB called before Initialize");
			DXGI_QUERY_VIDEO_MEMORY_INFO info{};
			const HRESULT hr = m_adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info);
			Assert::IsTrue(SUCCEEDED(hr), L"IDXGIAdapter3::QueryVideoMemoryInfo failed");
			const double mib = static_cast<double>(info.CurrentUsage) / (1024.0 * 1024.0);
			if (!allowZero)
				Assert::IsTrue(mib > 0.0, L"IDXGIAdapter3::QueryVideoMemoryInfo reported 0.0 MiB local VRAM usage");
			else
				Assert::IsTrue(mib >= 0.0, L"IDXGIAdapter3::QueryVideoMemoryInfo reported negative VRAM usage");
			return mib;
		}

		static void QueryProcessRamMiB(double& workingSetMiB, double& privateMiB)
		{
			PROCESS_MEMORY_COUNTERS_EX pmc{};
			pmc.cb = sizeof(pmc);
			const BOOL ok = GetProcessMemoryInfo(GetCurrentProcess(),
				reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
			Assert::IsTrue(ok != FALSE, L"GetProcessMemoryInfo failed");
			workingSetMiB = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
			privateMiB = static_cast<double>(pmc.PrivateUsage) / (1024.0 * 1024.0);
			Assert::IsTrue(workingSetMiB > 0.0 && privateMiB > 0.0,
				L"GetProcessMemoryInfo reported 0.0 MiB process memory");
		}

		const std::string& Name() const { return m_name; }

	private:
		CComPtr<IDXGIAdapter3> m_adapter3;
		std::string m_name;
	};

	// Default VP_TEST_ADAPTER=NVIDIA during hardware soak scopes when VP_TEST_GPU=hardware,
	// VP_TEST_ADAPTER is unset, and a hardware NVIDIA DXGI adapter is present; restores on scope exit.
	struct ScopedDefaultNvidiaAdapter
	{
		std::unique_ptr<ScopedEnvVar> guard;

		ScopedDefaultNvidiaAdapter()
		{
			if (SoakEnv("VP_TEST_GPU") == "hardware" && SoakEnv("VP_TEST_ADAPTER").empty())
			{
				NvidiaAdapterMonitor probe;
				std::string name, err;
				if (probe.Initialize(name, err) && UpperOf(name).find("NVIDIA") != std::string::npos)
					guard.reset(new ScopedEnvVar("VP_TEST_ADAPTER", "NVIDIA"));
			}
		}
	};

	// -------------------------------------------------------------------------
	// MUST-3: Physical Offscreen Window Geometry Guard (WM_GETMINMAXINFO 8192x8192)
	// -------------------------------------------------------------------------
	inline LRESULT CALLBACK SoakPhysicalWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
	{
		if (msg == WM_GETMINMAXINFO)
		{
			MINMAXINFO* mmi = reinterpret_cast<MINMAXINFO*>(lp);
			if (mmi)
			{
				mmi->ptMaxSize.x = 8192;
				mmi->ptMaxSize.y = 8192;
				mmi->ptMaxTrackSize.x = 8192;
				mmi->ptMaxTrackSize.y = 8192;
			}
			return 0;
		}
		return DefWindowProcA(hwnd, msg, wp, lp);
	}

	inline HWND CreatePhysicalOffscreenWindow(int width, int height)
	{
		const DisplayWindowGeometry::PhysicalCoordinates physical(true);
		WNDCLASSA wc{};
		wc.lpfnWndProc = &SoakPhysicalWndProc;
		wc.hInstance = GetModuleHandleA(nullptr);
		wc.lpszClassName = "VpVirtualHdmiSoakPhysicalWindow";
		RegisterClassA(&wc);
		const int screenW = GetSystemMetrics(SM_CXSCREEN);
		const int screenH = GetSystemMetrics(SM_CYSCREEN);
		const int winX = screenW > width ? screenW - width : 0;
		const int winY = screenH > height ? screenH - height : 0;
		HWND hwnd = CreateWindowExA(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TRANSPARENT,
			wc.lpszClassName, "VP Virtual HDMI Exhaustive Soak", WS_POPUP, winX, winY, width, height,
			nullptr, nullptr, wc.hInstance, nullptr);
		if (hwnd)
		{
			SetWindowPos(hwnd, HWND_TOPMOST, winX, winY, width, height, SWP_NOACTIVATE);
			ShowWindow(hwnd, SW_SHOWNOACTIVATE);
		}
		return hwnd;
	}

	inline bool ResizePhysicalOffscreenWindow(HWND hwnd, int width, int height)
	{
		if (!hwnd)
			return false;
		const DisplayWindowGeometry::PhysicalCoordinates physical(true);
		const int screenW = GetSystemMetrics(SM_CXSCREEN);
		const int screenH = GetSystemMetrics(SM_CYSCREEN);
		const int winX = screenW > width ? screenW - width : 0;
		const int winY = screenH > height ? screenH - height : 0;
		return SetWindowPos(hwnd, nullptr, winX, winY, width, height,
			SWP_NOACTIVATE | SWP_NOZORDER) != FALSE;
	}

	// -------------------------------------------------------------------------
	// Captured Sidecar JSON + WIC 16-bit PNG Loader (MUST-3 & MUST-7)
	// -------------------------------------------------------------------------
	struct CaptureVerification
	{
		bool valid = false;
		std::string sha256;
		std::string actualPixelTransfer;
		std::string actualDxgiEncoding;
		uint64_t sourceSequence = 0;
		uint64_t sourceFrameCounter = 0;
		int width = 0;
		int height = 0;
		int minCode = 1023;
		int maxCode = 0;
		double meanCode = 0.0;
		double stdDevCode = 0.0;
	};

	inline std::string ReadFileText(const std::string& path)
	{
		std::ifstream in(WideOf(path));
		if (!in)
			return std::string();
		return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	}

	inline std::string ParseJsonStringField(const std::string& json, const char* key)
	{
		const std::string needle = std::string("\"") + key + "\": \"";
		const size_t at = json.find(needle);
		if (at == std::string::npos)
			return std::string();
		const size_t start = at + needle.size();
		const size_t end = json.find('"', start);
		return end == std::string::npos ? std::string() : json.substr(start, end - start);
	}

	inline uint64_t ParseJsonUint64Field(const std::string& json, const char* key)
	{
		const std::string needle = std::string("\"") + key + "\": ";
		const size_t at = json.find(needle);
		if (at == std::string::npos)
			return 0;
		return std::strtoull(json.c_str() + at + needle.size(), nullptr, 10);
	}

	struct ScopedComInit
	{
		bool shouldUninit = false;
		explicit ScopedComInit(DWORD coInit = COINIT_MULTITHREADED)
		{
			const HRESULT hr = CoInitializeEx(nullptr, coInit);
			shouldUninit = (hr == S_OK || hr == S_FALSE);
		}
		~ScopedComInit()
		{
			if (shouldUninit)
				CoUninitialize();
		}
		ScopedComInit(const ScopedComInit&) = delete;
		ScopedComInit& operator=(const ScopedComInit&) = delete;
	};

	inline bool LoadWic16BitPngToImage10(const std::string& pngPath, SoakInvariants::CapturedImage10& outImg)
	{
		outImg = {};
		ScopedComInit comInit(COINIT_MULTITHREADED);
		CComPtr<IWICImagingFactory> factory;
		if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) || !factory)
			return false;
		CComPtr<IWICBitmapDecoder> decoder;
		if (FAILED(factory->CreateDecoderFromFilename(WideOf(pngPath).c_str(), nullptr, GENERIC_READ,
			WICDecodeMetadataCacheOnDemand, &decoder)) || !decoder)
			return false;
		CComPtr<IWICBitmapFrameDecode> frame;
		if (FAILED(decoder->GetFrame(0, &frame)) || !frame)
			return false;
		WICPixelFormatGUID format{};
		if (FAILED(frame->GetPixelFormat(&format)))
			return false;
		const bool rgba = (format == GUID_WICPixelFormat64bppRGBA);
		if (!rgba && format != GUID_WICPixelFormat48bppRGB)
			return false;
		const size_t channels = rgba ? 4u : 3u;
		UINT uw = 0, uh = 0;
		frame->GetSize(&uw, &uh);
		if (uw == 0 || uh == 0)
			return false;
		std::vector<uint16_t> samples(static_cast<size_t>(uw) * static_cast<size_t>(uh) * channels);
		if (FAILED(frame->CopyPixels(nullptr, static_cast<UINT>(uw * channels * 2u),
			static_cast<UINT>(samples.size() * 2u), reinterpret_cast<BYTE*>(samples.data()))))
			return false;

		outImg.width = static_cast<int>(uw);
		outImg.height = static_cast<int>(uh);
		const size_t pixelCount = static_cast<size_t>(uw) * static_cast<size_t>(uh);
		outImg.rgb.resize(pixelCount * 3u);
		for (size_t i = 0; i < pixelCount; ++i)
		{
			outImg.rgb[i * 3u + 0u] = static_cast<uint16_t>(samples[i * channels + 0u] >> 6);
			outImg.rgb[i * 3u + 1u] = static_cast<uint16_t>(samples[i * channels + 1u] >> 6);
			outImg.rgb[i * 3u + 2u] = static_cast<uint16_t>(samples[i * channels + 2u] >> 6);
		}
		return true;
	}

	// Verifies JSON sidecar + 16-bit PNG pixels.
	// MUST-3: When expectedWidth > 0 && expectedHeight > 0, hard-asserts exact pixel dimensions.
	// When allowFlatImage == true (e.g. uniform-luma Shot B or LED cut probe), omits the spatial stdDev > 1.0 gate.
	inline CaptureVerification VerifyCaptureJson(const std::string& jsonPath,
		int expectedWidth = 0, int expectedHeight = 0,
		SoakInvariants::CapturedImage10* outImage = nullptr,
		bool allowFlatImage = false)
	{
		CaptureVerification v;
		if (jsonPath.size() < 6)
			return v;
		const std::string jsonText = ReadFileText(jsonPath);
		v.sha256 = ParseJsonStringField(jsonText, "raw_r10_sha256");
		v.actualPixelTransfer = ParseJsonStringField(jsonText, "actual_pixel_transfer");
		v.actualDxgiEncoding = ParseJsonStringField(jsonText, "actual_dxgi_encoding");
		v.sourceSequence = ParseJsonUint64Field(jsonText, "source_sequence");
		v.sourceFrameCounter = ParseJsonUint64Field(jsonText, "source_frame_counter");

		const std::string pngPath = jsonPath.substr(0, jsonPath.size() - 5) + ".png";
		SoakInvariants::CapturedImage10 img;
		if (!LoadWic16BitPngToImage10(pngPath, img))
			return v;

		v.width = img.width;
		v.height = img.height;

		// MUST-3: Hard-assert physical window geometry matches captured pixel dimensions.
		if (expectedWidth > 0 && expectedHeight > 0)
		{
			Assert::AreEqual(expectedWidth, v.width,
				WideOf("MUST-3 capture width mismatch (OS/DPI clamped?): " + jsonPath).c_str());
			Assert::AreEqual(expectedHeight, v.height,
				WideOf("MUST-3 capture height mismatch (OS/DPI clamped?): " + jsonPath).c_str());
		}

		double sum = 0.0;
		double sumSq = 0.0;
		const size_t nSamples = img.rgb.size();
		for (size_t i = 0; i < nSamples; ++i)
		{
			const int code = static_cast<int>(img.rgb[i]);
			if (code < v.minCode) v.minCode = code;
			if (code > v.maxCode) v.maxCode = code;
			const double cd = static_cast<double>(code);
			sum += cd;
			sumSq += cd * cd;
		}
		const double dn = static_cast<double>(nSamples);
		v.meanCode = sum / dn;
		const double variance = (std::max)(0.0, (sumSq / dn) - (v.meanCode * v.meanCode));
		v.stdDevCode = std::sqrt(variance);
		if (allowFlatImage)
			v.valid = (v.sha256.size() == 64);
		else
			v.valid = (v.sha256.size() == 64) && (v.maxCode > v.minCode) &&
				((v.maxCode - v.minCode) >= 16) && (v.stdDevCode > 1.0);

		if (outImage)
			*outImage = std::move(img);
		return v;
	}

	// -------------------------------------------------------------------------
	// MUST-7: Asset Loaders, Bar-Free Center-Crop Decode & Explicit VideoState
	// -------------------------------------------------------------------------
	inline bool MakeDirectClip(const std::string& manifestRoot, const std::string& relPath,
		int width, int height, int rateNum, int rateDen, const char* testName, RealClip::Clip& outClip)
	{
		outClip = {};
		const std::string fullPath = StripTrailingSlash(manifestRoot) + "\\" + relPath;
		const bool exists = RealClip::FileExists(fullPath);
		if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage, testName, exists,
			"direct footage asset missing: " + fullPath))
			return false;
		outClip.id = relPath;
		outClip.path = relPath;
		outClip.width = width;
		outClip.height = height;
		outClip.rateNum = rateNum;
		outClip.rateDen = (std::max)(1, rateDen);
		return true;
	}

	inline void PackRgb48ToR210(const std::vector<uint8_t>& rgb48, int width, int height, size_t rowBytes, std::vector<BYTE>& out)
	{
		out.assign(rowBytes * static_cast<size_t>(height), 0);
		for (int y = 0; y < height; ++y)
		{
			uint32_t* dst = reinterpret_cast<uint32_t*>(out.data() + static_cast<size_t>(y) * rowBytes);
			const uint16_t* src = reinterpret_cast<const uint16_t*>(rgb48.data() + static_cast<size_t>(y) * static_cast<size_t>(width) * 6u);
			for (int x = 0; x < width; ++x)
			{
				const uint32_t r10 = static_cast<uint32_t>(src[x * 3 + 0] >> 6) & 0x3FFu;
				const uint32_t g10 = static_cast<uint32_t>(src[x * 3 + 1] >> 6) & 0x3FFu;
				const uint32_t b10 = static_cast<uint32_t>(src[x * 3 + 2] >> 6) & 0x3FFu;
				const uint32_t packed = (r10 << 20) | (g10 << 10) | b10;
				dst[x] = _byteswap_ulong(packed);
			}
		}
	}

	inline void PackRgb48ToR12L(const std::vector<uint8_t>& rgb48, int width, int height, size_t rowBytes, std::vector<BYTE>& out)
	{
		out.assign(rowBytes * static_cast<size_t>(height), 0);
		const int groups = width / 8;
		for (int y = 0; y < height; ++y)
		{
			uint8_t* dstRow = out.data() + static_cast<size_t>(y) * rowBytes;
			const uint16_t* srcRow = reinterpret_cast<const uint16_t*>(rgb48.data() + static_cast<size_t>(y) * static_cast<size_t>(width) * 6u);
			for (int g = 0; g < groups; ++g)
			{
				uint16_t c[24];
				for (int k = 0; k < 24; ++k)
					c[k] = static_cast<uint16_t>(srcRow[g * 24 + k] >> 4) & 0xFFFu;
				uint8_t* d = dstRow + static_cast<size_t>(g) * 36u;
				for (int pair = 0; pair < 12; ++pair)
				{
					const uint16_t a = c[pair * 2 + 0];
					const uint16_t b = c[pair * 2 + 1];
					d[pair * 3 + 0] = static_cast<uint8_t>(a & 0xFFu);
					d[pair * 3 + 1] = static_cast<uint8_t>(((a >> 8) & 0x0Fu) | ((b & 0x0Fu) << 4));
					d[pair * 3 + 2] = static_cast<uint8_t>((b >> 4) & 0xFFu);
				}
			}
		}
	}

	// Decodes frames with optional bar-free center crop (MUST-7: increase,crop=W:H instead of decrease,pad).
	inline bool DecodeClipFramesEx(const RealClip::Manifest& manifest, const RealClip::Clip& clip,
		int width, int height, VideoFrameEncoding encoding, int count, bool barFreeCenterCrop,
		std::vector<std::vector<BYTE>>& out, std::string& error)
	{
		out.clear();
		RealClip::Decoder decoder;
		std::ostringstream vf;
		if (barFreeCenterCrop)
		{
			vf << "scale=" << width << ":" << height << ":force_original_aspect_ratio=increase,"
			   << "crop=" << width << ":" << height;
		}
		else
		{
			vf << "scale=" << width << ":" << height << ":force_original_aspect_ratio=decrease,"
			   << "pad=" << width << ":" << height << ":(ow-iw)/2:(oh-ih)/2:black";
		}

		std::string pixFmt;
		size_t rawFrameBytes = 0;
		size_t packedRowBytes = 0;
		if (encoding == VideoFrameEncoding::P010)
		{
			pixFmt = "p010le";
			P010FrameLayout layout{};
			GetP010FrameLayout(static_cast<uint32_t>(width), static_cast<uint32_t>(height), layout);
			rawFrameBytes = layout.frameBytes;
		}
		else if (encoding == VideoFrameEncoding::P210)
		{
			pixFmt = "p210le";
			P210FrameLayout layout{};
			GetP210FrameLayout(static_cast<uint32_t>(width), static_cast<uint32_t>(height), layout);
			rawFrameBytes = layout.frameBytes;
		}
		else if (encoding == VideoFrameEncoding::BGRA_8BIT)
		{
			pixFmt = "bgra";
			rawFrameBytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
		}
		else if (encoding == VideoFrameEncoding::R210)
		{
			pixFmt = "rgb48le";
			rawFrameBytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 6u;
			packedRowBytes = static_cast<size_t>(((width + 63) / 64) * 256);
		}
		else if (encoding == VideoFrameEncoding::R12L)
		{
			pixFmt = "rgb48le";
			rawFrameBytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 6u;
			packedRowBytes = static_cast<size_t>((width * 36) / 8);
		}
		else
		{
			error = "unsupported soak encoding";
			return false;
		}
		vf << ",format=" << pixFmt;
		if (!decoder.OpenRaw(manifest, clip, vf.str(), pixFmt, error))
			return false;

		std::vector<uint8_t> raw;
		for (int i = 0; i < count && decoder.NextRaw(raw, rawFrameBytes); ++i)
		{
			if (encoding == VideoFrameEncoding::R210)
			{
				std::vector<BYTE> packed;
				PackRgb48ToR210(raw, width, height, packedRowBytes, packed);
				out.push_back(std::move(packed));
			}
			else if (encoding == VideoFrameEncoding::R12L)
			{
				std::vector<BYTE> packed;
				PackRgb48ToR12L(raw, width, height, packedRowBytes, packed);
				out.push_back(std::move(packed));
			}
			else
			{
				out.emplace_back(raw.begin(), raw.end());
			}
		}
		decoder.Close();
		if (out.empty())
		{
			error = "decoder returned 0 frames for " + clip.id;
			return false;
		}
		return true;
	}

	inline void BurnSubtitleBoxP010(std::vector<BYTE>& p010, int width, int height,
		int boxY, int boxHeight, int boxX, int boxWidth)
	{
		P010FrameLayout layout{};
		if (!GetP010FrameLayout(static_cast<uint32_t>(width), static_cast<uint32_t>(height), layout) ||
			p010.size() < layout.frameBytes)
			return;
		uint16_t* yPlane = reinterpret_cast<uint16_t*>(p010.data());
		uint16_t* uvPlane = reinterpret_cast<uint16_t*>(p010.data() + layout.planeBytes);
		const int y0 = (std::max)(0, boxY) & ~1;
		const int y1 = (std::min)(height, boxY + boxHeight) & ~1;
		const int x0 = (std::max)(0, boxX) & ~1;
		const int x1 = (std::min)(width, boxX + boxWidth) & ~1;
		for (int y = y0; y < y1; ++y)
		{
			uint16_t* yRow = yPlane + static_cast<size_t>(y) * static_cast<size_t>(width);
			for (int x = x0; x < x1; ++x)
			{
				const bool glyph = ((x / 6) % 2 == 0) && ((y - y0) > 6 && (y1 - y) > 6);
				const uint16_t luma10 = glyph ? 940u : 64u;
				yRow[x] = static_cast<uint16_t>(luma10 << 6);
			}
		}
		for (int cy = y0 / 2; cy < y1 / 2; ++cy)
		{
			uint16_t* uvRow = uvPlane + static_cast<size_t>(cy) * static_cast<size_t>(width);
			for (int x = x0; x < x1; ++x)
				uvRow[x] = static_cast<uint16_t>(512u << 6);
		}
	}

	// MUST-7: Explicit EOTF, ColorSpace, and dolbyVisionTunnel VideoState builder.
	inline VideoStateComPtr MakeVideoState(int width, int height, VideoFrameEncoding encoding,
		int rateNum, int rateDen, EOTF eotf = EOTF::SDR, ColorSpace colorspace = ColorSpace::REC_709,
		double maxCll = 1000.0, double maxFall = 250.0, bool dolbyVisionTunnel = false)
	{
		VideoStateComPtr state = new VideoState();
		state->valid = true;
		state->displayMode = std::make_shared<DisplayMode>(width, height, false, rateNum, rateDen);
		state->videoFrameEncoding = encoding;
		state->dolbyVisionTunnel = dolbyVisionTunnel;
		if (dolbyVisionTunnel)
		{
			ApplyDolbyVisionTunnelSourceState(*state);
		}
		else if (eotf == EOTF::PQ || eotf == EOTF::HLG)
		{
			state->eotf = eotf;
			state->colorspace = colorspace;
			state->hdrData = std::make_shared<HDRData>();
			state->hdrData->displayPrimaryRedX = ColorSpaceToCie1931RedX(colorspace);
			state->hdrData->displayPrimaryRedY = ColorSpaceToCie1931RedY(colorspace);
			state->hdrData->displayPrimaryGreenX = ColorSpaceToCie1931GreenX(colorspace);
			state->hdrData->displayPrimaryGreenY = ColorSpaceToCie1931GreenY(colorspace);
			state->hdrData->displayPrimaryBlueX = ColorSpaceToCie1931BlueX(colorspace);
			state->hdrData->displayPrimaryBlueY = ColorSpaceToCie1931BlueY(colorspace);
			state->hdrData->whitePointX = ColorSpaceToCie1931WpX(colorspace);
			state->hdrData->whitePointY = ColorSpaceToCie1931WpY(colorspace);
			state->hdrData->masteringDisplayMinLuminance = 0.0001;
			state->hdrData->masteringDisplayMaxLuminance = maxCll;
			state->hdrData->maxCll = maxCll;
			state->hdrData->maxFall = maxFall;
		}
		else
		{
			state->eotf = eotf;
			state->colorspace = colorspace;
		}
		return state;
	}

	// Builds a single Dolby Vision tunnel frame strictly in R210 or BGRA_8BIT (MUST-7 — never R12L!).
	// Supports L1, L2 (trim target PQ + slope/offset/satGain), L5, L6, L8, and L11 (referenceModeFlag).
	struct DvTunnelSpec
	{
		int width = 1920;
		int height = 1080;
		VideoFrameEncoding encoding = VideoFrameEncoding::R210; // R210 or BGRA_8BIT
		uint16_t trimTargetPq = 3079; // 1000 nits PQ (12-bit: round(0.7518 * 4095) = 3079)
		uint16_t l2Slope = 2176;
		uint16_t l2Offset = 2048;
		uint16_t l2SatGain = 2144;
		bool includeL5 = false;
		uint16_t l5TopBottom = 0;
		bool includeL8 = false;
		bool includeL11 = false;
		bool l11ReferenceMode = false;
		bool pqGreyscalePatches = false; // true -> 7 vertical nit columns (10, 50, 100, 203, 400, 700, 1000)
		bool tileGrid256x256 = false;    // MEDIUM-1: 32x32 grid of 8x8 flat IPT tiles at (64,64) covering c in [0..1023]
		bool bandedIptStaircase = false; // H1: shallow 2-code 12-bit IPT staircase inside active rect for colour.dm_pre
		uint8_t sceneRefresh = 1;
		int frameIndex = 0;
	};

	inline std::vector<BYTE> BuildDvTunnelFrame(const DvTunnelSpec& spec)
	{
		Assert::IsTrue(spec.encoding == VideoFrameEncoding::R210 || spec.encoding == VideoFrameEncoding::BGRA_8BIT,
			L"MUST-7: DV tunnel frames must use R210 or BGRA_8BIT (never R12L)");

		DvLoopback::IptPicture pic;
		pic.Resize(static_cast<uint32_t>(spec.width), static_cast<uint32_t>(spec.height));

		if (spec.bandedIptStaircase)
		{
			std::fill(pic.ct.begin(), pic.ct.end(), static_cast<uint16_t>(2048));
			std::fill(pic.cp.begin(), pic.cp.end(), static_cast<uint16_t>(2048));
			// Shallow 8-bit-quantized 12-bit PQ steps (16 codes/step = 1 8-bit LSB, width 20 px)
			// so P14 coding quality detects 8-bit effective depth and colour.dm_pre engages active debanding.
			for (int y = 0; y < spec.height; ++y)
			{
				for (int x = 0; x < spec.width; ++x)
				{
					const int step = (x / 20) % 64;
					pic.i[static_cast<size_t>(y) * static_cast<size_t>(spec.width) + static_cast<size_t>(x)] =
						static_cast<uint16_t>(1024 + step * 16);
				}
			}
		}
		else if (spec.tileGrid256x256)
		{
			std::fill(pic.i.begin(), pic.i.end(), static_cast<uint16_t>(256));
			std::fill(pic.ct.begin(), pic.ct.end(), static_cast<uint16_t>(2048));
			std::fill(pic.cp.begin(), pic.cp.end(), static_cast<uint16_t>(2048));
			for (int c = 0; c < 1024; ++c)
			{
				const int tx = c % 32;
				const int ty = c / 32;
				const int x0 = 64 + tx * 8;
				const int y0 = 64 + ty * 8;
				const uint16_t ipt12 = static_cast<uint16_t>((c * 4095) / 1023);
				for (int dy = 0; dy < 8 && (y0 + dy) < spec.height; ++dy)
					for (int dx = 0; dx < 8 && (x0 + dx) < spec.width; ++dx)
						pic.i[static_cast<size_t>(y0 + dy) * static_cast<size_t>(spec.width) + static_cast<size_t>(x0 + dx)] = ipt12;
			}
		}
		else if (spec.pqGreyscalePatches)
		{
			static const double kNits[7] = { 10.0, 50.0, 100.0, 203.0, 400.0, 700.0, 1000.0 };
			const int colW = (std::max)(16, spec.width / 7);
			for (int y = 0; y < spec.height; ++y)
			{
				for (int x = 0; x < spec.width; ++x)
				{
					const int idx = (std::min)(6, x / colW);
					const double pq12 = (SoakInvariants::NitsToPq10Bit(kNits[idx]) / 1023.0) * 4095.0;
					pic.i[static_cast<size_t>(y) * static_cast<size_t>(spec.width) + static_cast<size_t>(x)] =
						static_cast<uint16_t>(SoakInvariants::ClampDouble(pq12, 0.0, 4095.0));
				}
			}
		}
		else
		{
			const uint32_t shiftX = static_cast<uint32_t>(spec.frameIndex * 20);
			for (int y = 0; y < spec.height; ++y)
			{
				for (int x = 0; x < spec.width; ++x)
				{
					const size_t p = static_cast<size_t>(y) * static_cast<size_t>(spec.width) + static_cast<size_t>(x);
					const uint32_t sx = (static_cast<uint32_t>(x) + shiftX) % static_cast<uint32_t>(spec.width);
					pic.i[p] = static_cast<uint16_t>(256u + (sx * 2800u) / static_cast<uint32_t>(spec.width) +
						static_cast<uint32_t>((y * 3 + spec.frameIndex * 11) & 127));
				}
				for (int hx = 0; hx < spec.width / 2; ++hx)
				{
					const size_t cpIdx = static_cast<size_t>(y) * static_cast<size_t>(spec.width / 2) + static_cast<size_t>(hx);
					pic.ct[cpIdx] = static_cast<uint16_t>(2048 + (((hx + spec.frameIndex * 3) & 63) - 32) * 3);
					pic.cp[cpIdx] = static_cast<uint16_t>(2048 + (((y / 4 + spec.frameIndex * 5) & 63) - 32) * 3);
				}
			}
		}

		DvLoopback::DmFields dm = DvLoopback::DmFields::Ipt();
		dm.sceneRefresh = spec.sceneRefresh;
		dm.sourceMinPq = 62;
		dm.sourceMaxPq = 3696;
		dm.ext.push_back(DvLoopback::Ext::L1(62, 3079, 1400));
		dm.ext.push_back(DvLoopback::Ext::L2(spec.trimTargetPq, spec.l2Slope, spec.l2Offset, 2048, 2048, spec.l2SatGain, 0));
		if (spec.includeL5)
			dm.ext.push_back(DvLoopback::Ext::L5(0, 0, spec.l5TopBottom, spec.l5TopBottom));
		dm.ext.push_back(DvLoopback::Ext::L6(1000, 1, 1000, 250));
		if (spec.includeL8)
			dm.ext.push_back(DvLoopback::Ext::L8(1, spec.l2Slope, spec.l2Offset, 2048, 2048, spec.l2SatGain, 0));
		if (spec.includeL11)
			dm.ext.push_back(DvLoopback::Ext::L11(1, 0, spec.l11ReferenceMode));

		DvLoopback::PacketHeader header{};
		header.currentId = header.affectedId = static_cast<uint8_t>(1 + (spec.frameIndex % 4));
		std::vector<uint8_t> rgb8;
		Assert::IsTrue(DvLoopback::BuildTunnelRgb8(pic, dm, header, rgb8),
			L"BuildDvTunnelFrame: BuildTunnelRgb8 failed");

		DvLoopback::ContainerOptions container{};
		container.encoding = spec.encoding;
		if (spec.encoding == VideoFrameEncoding::R210)
			container.rowBytes = static_cast<uint32_t>(((spec.width + 63) / 64) * 256);
		else
			container.rowBytes = static_cast<uint32_t>(spec.width * 4);
		std::vector<BYTE> out;
		DvLoopback::WrapRgb8(rgb8, static_cast<uint32_t>(spec.width), static_cast<uint32_t>(spec.height), container, out);
		return out;
	}

	// -------------------------------------------------------------------------
	// Callback, Clock, SourceBuffer & Live Config Apply
	// -------------------------------------------------------------------------
	struct SoakCallback : IRendererCallback
	{
		std::atomic<int> state{ -1 };
		std::atomic<int> restarts{ 0 };
		void OnRendererState(RendererState s, uint32_t) override { state = static_cast<int>(s); }
		void OnRendererDetailString(const CString&, uint32_t) override {}
		void OnRendererRestartRequired(uint32_t) override { ++restarts; }
	};

	struct SoakSourceBuffer : IUnknown
	{
		std::atomic<long> references{ 1 };
		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
		{
			if (riid == __uuidof(IUnknown)) { *out = this; AddRef(); return S_OK; }
			*out = nullptr;
			return E_NOINTERFACE;
		}
		ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++references); }
		ULONG STDMETHODCALLTYPE Release() override { return static_cast<ULONG>(--references); }
	};

	struct SoakClock : ITimingClock
	{
		timingclocktime_t TimingClockNow() override
		{
			LARGE_INTEGER now{};
			QueryPerformanceCounter(&now);
			return now.QuadPart;
		}
		timingclocktime_t TimingClockTicksPerSecond() const override
		{
			LARGE_INTEGER freq{};
			QueryPerformanceFrequency(&freq);
			return freq.QuadPart;
		}
		const TCHAR* TimingClockDescription() override { return TEXT("soak QPC"); }
	};

	inline void PumpWindowMessages()
	{
		MSG msg{};
		while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE))
		{
			TranslateMessage(&msg);
			DispatchMessageA(&msg);
		}
	}

	// Stage C: Split a mixed soak config text into pure Bill VideoProcessor.cfg and sibling vpv.cfg
	// via the production splitter so shared keys and conditional profile `when:` rules stay synchronized.
	inline void SplitSoakConfigText(const std::string& mixedText, std::string& hostOut, std::string& vpvOut)
	{
		Vpv::SidecarConfig::SplitMixedConfigText(mixedText, hostOut, vpvOut);
	}

	inline std::string& ActiveSoakSplitDir()
	{
		static std::string s_dir;
		return s_dir;
	}

	inline void PrepareSplitSoakConfigFile(const std::string& rawCfgPath,
		std::string& outHostPath, std::string& outVpvPath,
		const std::string& targetSplitDir = std::string())
	{
		std::ifstream in(rawCfgPath, std::ios::binary);
		Assert::IsTrue(in.good(),
			WideOf("PrepareSplitSoakConfigFile: failed to read " + rawCfgPath).c_str());
		const std::string mixed((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		std::string hostText, vpvText;
		SplitSoakConfigText(mixed, hostText, vpvText);
		const std::string splitDir = targetSplitDir.empty() ? (rawCfgPath + ".split") : targetSplitDir;
		CreateDirectoryA(splitDir.c_str(), nullptr);
		outHostPath = splitDir + "\\VideoProcessor.cfg";
		outVpvPath = splitDir + "\\vpv.cfg";
		{
			std::ofstream hostFile(outHostPath, std::ios::binary | std::ios::trunc);
			hostFile << hostText;
		}
		if (!vpvText.empty())
		{
			std::ofstream vpvFile(outVpvPath, std::ios::binary | std::ios::trunc);
			vpvFile << vpvText;
		}
		else
		{
			DeleteFileA(outVpvPath.c_str());
			outVpvPath.clear();
		}
	}

	// DELTA-BLOCKER-1: Hard pre-flight Target-Model unified schema & MainConfigSchema + VP-V sidecar check.
	// Guarantees zero silently ignored profiles or schema warnings across Phases 7-13.
	inline void ValidateSoakConfigOrAssert(const std::string& cfgFilePath, const std::string& context)
	{
		std::string hostPath, vpvPath;
		PrepareSplitSoakConfigFile(cfgFilePath, hostPath, vpvPath);
		ConfigFile cfg;
		Assert::IsTrue(cfg.Load(hostPath, ConfigFile::ReadPolicy::Fresh),
			WideOf(context + ": ConfigFile::Load failed on " + hostPath).c_str());
		std::string err;
		const bool ownedOk = RendererProfileConfig::ValidateOwnedSections(cfg, err);
		Assert::IsTrue(ownedOk,
			WideOf(context + ": ValidateOwnedSections failed: " + err).c_str());
		const bool mainSchemaOk = MainConfigSchema::Validate(cfg, err);
		Assert::IsTrue(mainSchemaOk,
			WideOf(context + ": MainConfigSchema::Validate failed: " + err).c_str());
		RendererProfileConfig::Model model;
		const bool readOk = RendererProfileConfig::Read(cfg, model, err);
		Assert::IsTrue(readOk,
			WideOf(context + ": RendererProfileConfig::Read failed: " + err).c_str());
		Assert::IsTrue(model.warnings.empty(),
			WideOf(context + ": RendererProfileConfig::Read emitted warning: " +
				(model.warnings.empty() ? std::string() : model.warnings.front())).c_str());
		UnifiedProfileRuntime::Runtime rt;
		const bool rtInitOk = rt.Initialize(cfg, {}, err);
		Assert::IsTrue(rtInitOk,
			WideOf(context + ": UnifiedProfileRuntime::Initialize failed: " + err).c_str());
		if (!vpvPath.empty())
		{
			ConfigFile vpvCfg;
			Assert::IsTrue(vpvCfg.Load(vpvPath, ConfigFile::ReadPolicy::Fresh),
				WideOf(context + ": ConfigFile::Load failed on " + vpvPath).c_str());
			const bool vpvOk = Vpv::SidecarConfig::ValidateVpvConfig(vpvCfg, err);
			Assert::IsTrue(vpvOk,
				WideOf(context + ": Vpv::SidecarConfig::ValidateVpvConfig failed: " + err).c_str());
		}
	}

	inline void ApplyConfigLiveOrAssert(IVideoRenderer& renderer, const std::string& cfgFilePath,
		bool& outRestart, bool& outLive, const std::string& context)
	{
		ValidateSoakConfigOrAssert(cfgFilePath, context);
		std::string hostPath, vpvPath;
		PrepareSplitSoakConfigFile(cfgFilePath, hostPath, vpvPath, ActiveSoakSplitDir());
		ConfigFile nextCfg;
		Assert::IsTrue(nextCfg.Load(hostPath, ConfigFile::ReadPolicy::Fresh),
			WideOf(context + ": ConfigFile::Load failed on " + hostPath).c_str());
		std::string err;
		UnifiedProfileRuntime::Runtime rt;
		const bool rtInitOk = rt.Initialize(nextCfg, {}, err);
		Assert::IsTrue(rtInitOk,
			WideOf(context + ": UnifiedProfileRuntime::Initialize failed: " + err).c_str());
		const auto snap = rt.GetSnapshot();
		Assert::IsTrue(snap != nullptr, WideOf(context + ": GetSnapshot returned null").c_str());
		CString active;
		outRestart = false;
		outLive = false;
		const bool applyOk = renderer.ApplyApplicationState(*snap, active, outRestart, outLive);
		Assert::IsTrue(applyOk,
			WideOf(context + ": ApplyApplicationState returned false (" +
				std::string(CStringA(active).GetString()) + ")").c_str());
	}

	// -------------------------------------------------------------------------
	// DELTA-BLOCKER-2 & DELTA-BLOCKER-3: In-Process Named-Pipe Barco ASCII Loopback
	// Drives real BarcoAsciiDriver -> LedDriveModule -> LED compensation.glsl across
	// the DLL boundary with driving == true && applyGain == true, and timestamps every
	// wire :LPW1<nnn>\r and :CNTR<nnn>\r command independently of GPU shader gain.
	// -------------------------------------------------------------------------
	struct UniqueHandle
	{
		HANDLE h = nullptr;
		UniqueHandle() = default;
		explicit UniqueHandle(HANDLE handle) : h(handle) {}
		~UniqueHandle() { Reset(); }
		UniqueHandle(const UniqueHandle&) = delete;
		UniqueHandle& operator=(const UniqueHandle&) = delete;
		bool Valid() const noexcept { return h != nullptr && h != INVALID_HANDLE_VALUE; }
		HANDLE Get() const noexcept { return h; }
		void Reset(HANDLE next = nullptr) noexcept
		{
			if (Valid())
				CloseHandle(h);
			h = next;
		}
	};

	class LoopbackBarcoProjector
	{
	public:
		struct RecordedCommand
		{
			std::chrono::steady_clock::time_point sentAt;
			int value = 0;
		};

		LoopbackBarcoProjector()
		{
			static std::atomic<uint64_t> s_pipeSeq{ 0 };
			m_pipeName = "\\\\.\\pipe\\vp-test-barco-" + std::to_string(GetCurrentProcessId()) +
				"-" + std::to_string(++s_pipeSeq);
			m_stopEvent.Reset(CreateEventA(nullptr, TRUE, FALSE, nullptr));
			// L2: FILE_FLAG_FIRST_PIPE_INSTANCE prevents squatting an existing name;
			// PIPE_REJECT_REMOTE_CLIENTS restricts loopback strictly to local machine.
			m_pipe.Reset(CreateNamedPipeA(
				m_pipeName.c_str(),
				PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
				PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
				1, 4096, 4096, 50, nullptr));
			Assert::IsTrue(m_pipe.Valid() && m_stopEvent.Valid(),
				WideOf("LoopbackBarcoProjector: failed to create named pipe " + m_pipeName).c_str());
			m_envGuard.reset(new ScopedEnvVar("VP_TEST_LED_LOOPBACK_PIPE", m_pipeName));
			m_thread = std::thread(&LoopbackBarcoProjector::Run, this);
		}

		~LoopbackBarcoProjector()
		{
			Stop();
		}

		LoopbackBarcoProjector(const LoopbackBarcoProjector&) = delete;
		LoopbackBarcoProjector& operator=(const LoopbackBarcoProjector&) = delete;

		void Stop()
		{
			if (m_stopped.exchange(true))
				return;
			m_envGuard.reset();
			if (m_stopEvent.Valid())
				SetEvent(m_stopEvent.Get());
			if (m_pipe.Valid())
				CancelIoEx(m_pipe.Get(), nullptr);
			if (m_thread.joinable())
				m_thread.join();
			m_pipe.Reset();
			m_stopEvent.Reset();
		}

		void ClearRecordedCommands()
		{
			std::lock_guard<std::mutex> guard(m_mutex);
			m_lpwCommands.clear();
			m_cntrCommands.clear();
		}

		std::vector<SoakInvariants::WireLpwEvent> WireLpwEventsSince(
			std::chrono::steady_clock::time_point origin) const
		{
			std::lock_guard<std::mutex> guard(m_mutex);
			std::vector<SoakInvariants::WireLpwEvent> out;
			out.reserve(m_lpwCommands.size());
			for (const RecordedCommand& c : m_lpwCommands)
			{
				SoakInvariants::WireLpwEvent ev;
				ev.timeMs = std::chrono::duration<double, std::milli>(c.sentAt - origin).count();
				ev.level = c.value;
				out.push_back(ev);
			}
			return out;
		}

		size_t LpwCommandCount() const
		{
			std::lock_guard<std::mutex> guard(m_mutex);
			return m_lpwCommands.size();
		}

		size_t CntrCommandCount() const
		{
			std::lock_guard<std::mutex> guard(m_mutex);
			return m_cntrCommands.size();
		}

	private:
		static std::string FormatReply(const char* mnemonic, int value)
		{
			char buf[40] = {};
			std::snprintf(buf, sizeof(buf), "%%001 %s %06d\r", mnemonic, value);
			return std::string(buf);
		}

		bool WaitOverlapped(OVERLAPPED& ov, DWORD& bytesTransferred)
		{
			HANDLE waits[2] = { ov.hEvent, m_stopEvent.Get() };
			const DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
			if (w != WAIT_OBJECT_0)
			{
				// M1: Wait for kernel cancellation completion before returning so stack OVERLAPPED/buffer stay alive.
				CancelIoEx(m_pipe.Get(), &ov);
				GetOverlappedResult(m_pipe.Get(), &ov, &bytesTransferred, TRUE);
				return false;
			}
			return GetOverlappedResult(m_pipe.Get(), &ov, &bytesTransferred, FALSE) != FALSE;
		}

		void WriteReply(const std::string& reply, HANDLE ioEvent)
		{
			if (reply.empty())
				return;
			ResetEvent(ioEvent);
			OVERLAPPED ov{};
			ov.hEvent = ioEvent;
			DWORD written = 0;
			if (!WriteFile(m_pipe.Get(), reply.data(), static_cast<DWORD>(reply.size()), &written, &ov))
			{
				if (GetLastError() == ERROR_IO_PENDING)
					WaitOverlapped(ov, written);
			}
		}

		void HandleLine(const std::string& body, HANDLE writeEvent)
		{
			const auto now = std::chrono::steady_clock::now();
			std::string reply;
			if (body == ":ECHO1")
				reply = FormatReply("ECHO", 1);
			else if (body == ":LPW1?")
				reply = FormatReply("LPW1", m_light);
			else if (body == ":LPW1 ?N")
				reply = FormatReply("LPW1", 60);
			else if (body == ":LPW1 ?M")
				reply = FormatReply("LPW1", 255);
			else if (body == ":CNTR?")
				reply = FormatReply("CNTR", m_contrast);
			else if (body.rfind(":LPW1", 0) == 0 && body.size() > 5 &&
				std::isdigit(static_cast<unsigned char>(body[5])))
			{
				m_light = std::atoi(body.c_str() + 5);
				{
					std::lock_guard<std::mutex> guard(m_mutex);
					m_lpwCommands.push_back({ now, m_light });
				}
				reply = FormatReply("LPW1", m_light);
			}
			else if (body.rfind(":CNTR", 0) == 0 && body.size() > 5 &&
				std::isdigit(static_cast<unsigned char>(body[5])))
			{
				m_contrast = std::atoi(body.c_str() + 5);
				{
					std::lock_guard<std::mutex> guard(m_mutex);
					m_cntrCommands.push_back({ now, m_contrast });
				}
				reply = FormatReply("CNTR", m_contrast);
			}
			else if (body.size() > 5 && body[0] == ':' && body.find('?') == std::string::npos &&
				std::isdigit(static_cast<unsigned char>(body[5])))
			{
				const std::string mnem = body.substr(1, 4);
				reply = FormatReply(mnem.c_str(), std::atoi(body.c_str() + 5));
			}
			WriteReply(reply, writeEvent);
		}

		void Run()
		{
			HANDLE ioEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
			HANDLE writeEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
			while (WaitForSingleObject(m_stopEvent.Get(), 0) != WAIT_OBJECT_0)
			{
				ResetEvent(ioEvent);
				OVERLAPPED ovConnect{};
				ovConnect.hEvent = ioEvent;
				bool connected = ConnectNamedPipe(m_pipe.Get(), &ovConnect) != FALSE;
				if (!connected)
				{
					const DWORD err = GetLastError();
					if (err == ERROR_PIPE_CONNECTED)
						connected = true;
					else if (err == ERROR_IO_PENDING)
					{
						DWORD dummy = 0;
						connected = WaitOverlapped(ovConnect, dummy);
					}
				}
				if (!connected)
					break;

				std::string pending;
				char buf[256];
				while (WaitForSingleObject(m_stopEvent.Get(), 0) != WAIT_OBJECT_0)
				{
					ResetEvent(ioEvent);
					OVERLAPPED ovRead{};
					ovRead.hEvent = ioEvent;
					DWORD got = 0;
					BOOL ok = ReadFile(m_pipe.Get(), buf, sizeof(buf), &got, &ovRead);
					if (!ok)
					{
						if (GetLastError() == ERROR_IO_PENDING)
							ok = WaitOverlapped(ovRead, got) ? TRUE : FALSE;
					}
					if (!ok || got == 0)
						break;
					pending.append(buf, got);
					for (;;)
					{
						const size_t cr = pending.find('\r');
						if (cr == std::string::npos)
							break;
						std::string line;
						for (size_t i = 0; i < cr; ++i)
							if (pending[i] != '\n') line.push_back(pending[i]);
						pending.erase(0, cr + 1);
						if (!line.empty())
							HandleLine(line, writeEvent);
					}
				}
				DisconnectNamedPipe(m_pipe.Get());
			}
			if (ioEvent) CloseHandle(ioEvent);
			if (writeEvent) CloseHandle(writeEvent);
		}

		std::string m_pipeName;
		UniqueHandle m_stopEvent;
		UniqueHandle m_pipe;
		std::unique_ptr<ScopedEnvVar> m_envGuard;
		std::atomic_bool m_stopped{ false };
		std::thread m_thread;
		int m_light = 255;
		int m_contrast = 50;
		mutable std::mutex m_mutex;
		std::vector<RecordedCommand> m_lpwCommands;
		std::vector<RecordedCommand> m_cntrCommands;
	};

	// -------------------------------------------------------------------------
	// MUST-8: Hermetic Custom DLL + Shader Dir + Cache Isolation Scope
	// -------------------------------------------------------------------------
	struct HermeticCustomDllScope
	{
		std::string effectiveDllPath;
		std::unique_ptr<TempFolderScope> isolatedCacheFolder;
		std::unique_ptr<ScopedEnvVar> shaderDirGuard;
		std::unique_ptr<ScopedEnvVar> cacheDirGuard;

		explicit HermeticCustomDllScope(const std::string& explicitCustomDll = std::string())
		{
			effectiveDllPath = explicitCustomDll.empty() ? SoakEnv("VP_SOAK_CUSTOM_DLL") : explicitCustomDll;
			if (!effectiveDllPath.empty())
			{
				const std::string shaderRoot = CustomDllShaderRoot(effectiveDllPath);
				if (!shaderRoot.empty())
					shaderDirGuard.reset(new ScopedEnvVar("VP_TEST_SHADER_DIR", shaderRoot));
				isolatedCacheFolder.reset(new TempFolderScope("vp-soak-custom-dll-cache"));
				CreateDirectoryA((isolatedCacheFolder->Path() + "\\vprenderer").c_str(), nullptr);
				cacheDirGuard.reset(new ScopedEnvVar("VP_TEST_SHADER_CACHE_DIR", isolatedCacheFolder->Path()));
			}
		}
	};

	// HIGH-2: Cache one HMODULE per DLL path so multi-hour back-to-back Phase 13 runs never leak OS refcounts.
	inline HMODULE CachedLoadLibrary(const std::string& dllPath)
	{
		static std::mutex s_dllMutex;
		static std::map<std::string, HMODULE> s_dllCache;
		std::lock_guard<std::mutex> guard(s_dllMutex);
		auto it = s_dllCache.find(dllPath);
		if (it != s_dllCache.end() && it->second != nullptr)
			return it->second;
		HMODULE mod = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
		if (mod)
			s_dllCache[dllPath] = mod;
		return mod;
	}

	// H2: Invokes the live renderer DLL's test settings exports on an exact soak config file
	// (proves the DLL reads, dumps, and fingerprints [vpv] hdr_inference and other settings).
	inline void DescribeRendererSettingsViaDll(const std::string& customDllPath, const std::string& configPath,
		std::string& outDump, std::string& outFingerprint)
	{
		HermeticCustomDllScope scope(customDllPath);
		const std::string dllPath = scope.effectiveDllPath.empty()
			? SettingsTestSupport::ResolveBesideOrParent(BinaryFolder(), "vprenderer\\VideoProcessorVPRenderer.dll")
			: scope.effectiveDllPath;
		HMODULE dll = CachedLoadLibrary(dllPath);
		Assert::IsNotNull(dll, WideOf("DescribeRendererSettingsViaDll: failed to load " + dllPath).c_str());
		using ExportFn = int(__cdecl*)(const char*, char*, int);
		const auto describeFn = reinterpret_cast<ExportFn>(
			GetProcAddress(dll, "VideoProcessorLibplaceboDescribeSettingsForTest"));
		const auto fingerprintFn = reinterpret_cast<ExportFn>(
			GetProcAddress(dll, "VideoProcessorLibplaceboSettingsFingerprintForTest"));
		Assert::IsNotNull(reinterpret_cast<void*>(describeFn),
			L"DescribeRendererSettingsViaDll: VideoProcessorLibplaceboDescribeSettingsForTest missing");
		Assert::IsNotNull(reinterpret_cast<void*>(fingerprintFn),
			L"DescribeRendererSettingsViaDll: VideoProcessorLibplaceboSettingsFingerprintForTest missing");
		std::string splitHostPath, splitVpvPath;
		PrepareSplitSoakConfigFile(configPath, splitHostPath, splitVpvPath);
		std::vector<char> buf(1u << 20, '\0');
		const int descLen = describeFn(splitHostPath.c_str(), buf.data(), static_cast<int>(buf.size()));
		Assert::IsTrue(descLen > 0 && descLen < static_cast<int>(buf.size()),
			L"DescribeRendererSettingsViaDll: DescribeSettingsForTest failed or truncated");
		outDump.assign(buf.data(), static_cast<size_t>(descLen));
		std::fill(buf.begin(), buf.end(), '\0');
		const int fpLen = fingerprintFn(splitHostPath.c_str(), buf.data(), static_cast<int>(buf.size()));
		Assert::IsTrue(fpLen > 0 && fpLen < static_cast<int>(buf.size()),
			L"DescribeRendererSettingsViaDll: SettingsFingerprintForTest failed or truncated");
		outFingerprint.assign(buf.data(), static_cast<size_t>(fpLen));
	}

	// HIGH-2: Deletes verified capture sidecar (.json) and companion (.png) after VerifyCaptureJson
	// so multi-hour Phase 13 overnight runs never accumulate gigabytes of temporary captures.
	inline void DeleteCaptureFiles(const std::string& jsonPath)
	{
		if (jsonPath.size() < 6)
			return;
		DeleteFileA(jsonPath.c_str());
		const std::string pngPath = jsonPath.substr(0, jsonPath.size() - 5) + ".png";
		DeleteFileA(pngPath.c_str());
	}

	// -------------------------------------------------------------------------
	// SoakRendererHandle (RAII, MUST-3 Physical Geometry, MUST-8 Hermetic DLL)
	// -------------------------------------------------------------------------
	struct SoakRendererHandle
	{
		using CreateFn = IVideoRenderer* (__cdecl*)(IRendererCallback*, uint32_t, HWND, ITimingClock*, bool, size_t,
			VideoConversionOverride, const char*, VideoProcessorLibplaceboLogSink);
		using DestroyFn = void(__cdecl*)(IVideoRenderer*);

		HMODULE dll = nullptr;
		DestroyFn destroyFn = nullptr;
		IVideoRenderer* renderer = nullptr;
		IVideoRenderer* extension = nullptr;
		HWND hwnd = nullptr;
		bool ownsHwnd = true;
		bool started = false;
		SoakCallback callback;
		SoakClock clock;
		uint64_t lastFrameCounter = 0;
		timingclocktime_t lastSentStamp = 0;
		std::unique_ptr<ScopedDefaultNvidiaAdapter> defaultNvidiaAdapterScope;
		std::unique_ptr<HermeticCustomDllScope> customScope;

		~SoakRendererHandle() { Close(); }

		void Close()
		{
			lastFrameCounter = 0;
			lastSentStamp = 0;
			if (renderer)
			{
				if (started)
					renderer->Stop();
				if (destroyFn)
					destroyFn(renderer);
				renderer = nullptr;
				extension = nullptr;
				started = false;
			}
			callback.state.store(-1, std::memory_order_release);
			if (hwnd && ownsHwnd)
			{
				DestroyWindow(hwnd);
			}
			hwnd = nullptr;
			ownsHwnd = true;
			customScope.reset();
			defaultNvidiaAdapterScope.reset();
		}

		bool ResizeWindow(int newWidth, int newHeight)
		{
			if (!hwnd)
				return false;
			const bool ok = ResizePhysicalOffscreenWindow(hwnd, newWidth, newHeight);
			PumpWindowMessages();
			if (ok && renderer)
				renderer->OnSize();
			return ok;
		}

		bool Open(const std::string& configPath, int windowWidth, int windowHeight, size_t queueCapacity,
			const std::string& customDllPath = std::string(), HWND externalHwnd = nullptr, bool keepExternalHwnd = false,
			bool preserveLogs = false)
		{
			if (!preserveLogs)
			{
				std::lock_guard<std::mutex> guard(LogMutex());
				LogLines().clear();
				LogTimes().clear();
			}
			defaultNvidiaAdapterScope.reset(new ScopedDefaultNvidiaAdapter());
			customScope.reset(new HermeticCustomDllScope(customDllPath));
			const std::string folder = BinaryFolder();
			const std::string dllPath = customScope->effectiveDllPath.empty()
				? SettingsTestSupport::ResolveBesideOrParent(folder, "vprenderer\\VideoProcessorVPRenderer.dll")
				: customScope->effectiveDllPath;
			dll = CachedLoadLibrary(dllPath);
			if (!dll)
				return false;
			const CreateFn createFn = reinterpret_cast<CreateFn>(GetProcAddress(dll, "VideoProcessorLibplaceboCreateRenderer"));
			destroyFn = reinterpret_cast<DestroyFn>(GetProcAddress(dll, "VideoProcessorLibplaceboDestroyRenderer"));
			if (!createFn || !destroyFn)
				return false;
			std::string attachReason;
			const bool attached = Vpv::PluginGuard::Check(dll, attachReason) && Vpv::PluginGuard::Attach(dll, attachReason);

			if (externalHwnd != nullptr)
			{
				hwnd = externalHwnd;
				ownsHwnd = !keepExternalHwnd;
				if (windowWidth > 0 && windowHeight > 0)
					ResizePhysicalOffscreenWindow(hwnd, windowWidth, windowHeight);
			}
			else
			{
				hwnd = CreatePhysicalOffscreenWindow(windowWidth, windowHeight);
				if (!hwnd)
					return false;
				ownsHwnd = true;
			}

			renderer = createFn(&callback, 1, hwnd, &clock, true, queueCapacity,
				VideoConversionOverride::VIDEOCONVERSION_NONE, configPath.c_str(), &CaptureLogSink);
			if (!renderer)
				return false;
			{
				const size_t slash = configPath.find_last_of("\\/");
				ActiveSoakSplitDir() = (slash != std::string::npos) ? configPath.substr(0, slash) : std::string();
			}
			extension = attached ? renderer : nullptr;
			// MUST-8: Hard-assert extension attached cleanly when VP-V DLL is loaded.
			Assert::IsNotNull(extension,
				WideOf("MUST-8: Vpv::PluginGuard::Attach failed on " + dllPath + " (" + attachReason + ")").c_str());
			return true;
		}
	};

	// -------------------------------------------------------------------------
	// Log Diagnostic Parsing (SHOULD-4 exact tokens + MUST-4 LED gain parser)
	// -------------------------------------------------------------------------
	// P-LATENCY L1: each latency sample carries renderer-side freshness evidence (see SoakInvariants::LatencyGaugeSample).
	using LatencySample = SoakInvariants::LatencyGaugeSample;

	// Reads the renderer-side submission counter RendererRenderLoad::gpuQueriesIssued. It is monotonic for one
	// renderer instance, incremented only by the render thread, and not gated by the render-load warm-up guard or
	// reset by profile flips (unlike latestGpuSubmissionSerial / sessionFrames). Unavailable (fail closed) when
	// GetRenderLoad is unsupported or no timed render was ever issued (GPU frame timing disabled).
	inline uint64_t ReadRendererSubmissionCounter(const IVideoRenderer& renderer, bool& available)
	{
		RendererRenderLoad load{};
		const bool supported = renderer.GetRenderLoad(load) && load.supported;
		available = supported && load.gpuQueriesIssued > 0u;
		return available ? load.gpuQueriesIssued : 0u;
	}

	// Samples ExitLatencyMs and classifies its freshness against the previous sample / baseline.
	// The gauge is read BEFORE the counter: the render thread advances the counter before it rewrites the gauge,
	// so a rewritten gauge can never be paired with a counter read that predates that render.
	inline LatencySample TakeLatencySample(IVideoRenderer& renderer, int frameIndex, double elapsedMs,
		uint64_t& previousCounter, double& previousGaugeMs)
	{
		LatencySample ls;
		ls.frameIndex = frameIndex;
		ls.elapsedMs = elapsedMs;
		ls.exitLatencyMs = renderer.ExitLatencyMs();
		ls.queueDepth = renderer.GetFrameQueueSize();
		ls.submissionCounter = ReadRendererSubmissionCounter(renderer, ls.counterAvailable);
		SoakInvariants::ClassifyLatencyGaugeSample(ls, previousCounter, previousGaugeMs);
		previousCounter = ls.submissionCounter;
		previousGaugeMs = ls.exitLatencyMs;
		return ls;
	}

	// Evaluates one leg's latency samples (see SoakInvariants::EvaluateLatencyGaugeSamples) and writes any non-pass
	// verdict to the test log so stale samples are never excluded silently.
	inline SoakInvariants::LatencyGaugeVerdict EvaluateLegLatency(const std::vector<LatencySample>& samples,
		double maxMedianMs, const std::string& label)
	{
		SoakInvariants::LatencyGaugeVerdict v = SoakInvariants::EvaluateLatencyGaugeSamples(samples, maxMedianMs, label);
		if (!v.Passed())
			Logger::WriteMessage(("[latency-freshness] " + v.message + "\n").c_str());
		return v;
	}

	// P-LATENCY rework (R1-B1): the single entry point for every soak phase that consumes ExitLatencyMs samples (except
	// the Phase 13 per-run B1, which calls EvaluateLegLatency with its rate-aware ceiling). Fails the leg on ANY non-pass
	// verdict of SoakInvariants::EvaluateLatencyWindow: a stale sample in the window is a "render stall" failure with
	// the per-sample list; no samples, an unavailable counter or fewer than spec.minSamples samples fail closed. It never
	// filters: on return every sample of the window is fresh, and the caller's (unchanged) bar uses exactly those.
	inline const std::vector<LatencySample>& RequireStallFreeLatencyWindow(const std::vector<LatencySample>& samples,
		const SoakInvariants::LatencyWindowSpec& spec, const std::string& legName)
	{
		const SoakInvariants::LatencyGaugeVerdict v =
			SoakInvariants::EvaluateLatencyWindow(samples, spec, legName, std::numeric_limits<double>::infinity());
		if (!v.Passed())
			Logger::WriteMessage(("[latency-freshness] " + v.message + "\n").c_str());
		Assert::IsTrue(v.Passed(), WideOf(v.message).c_str());
		return samples;
	}

	// ExactLogTokenCounts: VirtualHdmiSoakDetectors.h (SW-HARNESS item 4, shared with VirtualHdmiSoakTests.cpp).

	struct SoakLegResult
	{
		bool created = false;
		bool presented = false;
		int framesSent = 0;
		int restarts = 0;
		// SW-HARNESS item 10 (audit L-8): mid-leg renderer rebuilds the runner performed because OnVideoState returned
		// false (FrameAction::rebuildRendererForState). Callers that script format switches assert the expected count.
		int stateRebuilds = 0;
		double stopAndDestroyMs = 0.0;
		std::chrono::steady_clock::time_point legOriginTime;
		std::string adapterName;
		std::vector<std::string> log;
		std::vector<std::string> captureJsons;
		std::vector<double> captureRenderTimesMs; // exact render timestamp per capture relative to legOriginTime
		std::vector<double> gpuMs;
		std::vector<double> cpuRenderMs;
		std::vector<MemorySample> memorySamples;
		std::vector<LatencySample> latencySamples;
		std::string dejudderStatus;
		std::string sourceStatus;
		std::string ledStatus;
		std::string fallbacksStatus;
		std::string vpModuleStatus;
		int shaderCacheLoadedObjects = -1;
		int shaderCacheSavedObjects = -1;
		long long gpuPasses = -1;
		long long gpuUnattributed = -1;
		std::string computeOnceDuplicateDetail;
		std::string gpuUnattributedDetail;
		int postWarmupShaderCompiles = 0;
		// soak-shader: postWarmupShaderCompiles is the SUM of two independent signals, so every existing
		// "== 0" assertion requires both to be 0: the log-text scan (kept below, duration/log-level bound)
		// and the renderer's own pl_cache compile counter (VpvCalls::GetShaderCompileStats), read at the
		// renderer-side warm-up mark and at the leg's end. A counter that cannot be read fails closed.
		int postWarmupLogCompiles = 0;
		long long postWarmupRenderCompiles = -1;
		long long postWarmupAmbiguousCompiles = -1;
		bool shaderCompileCounterBroken = false;
		std::string shaderCompileDetail;
		int logErrorsOrNans = 0;
		// soak-shader B1: libplacebo 7.360.1 PRE_OUTPUT-bug lines accepted because the repair was active.
		int allowedKnownPreOutputErrors = 0;
		// soak-shader S1: render attempts of the leg, summed over its renderer instances (-1 = unknown); bounds
		// the accepted known-bug lines (LibplaceboErrorScan::BudgetExceeded).
		long long renderAttempts = -1;
		uint64_t firstMainLoopSeq = 0;
		uint64_t finalGpuSourceSeq = 0;
		uint64_t droppedFrames = 0;
		ExactLogTokenCounts exactTokens;
		std::string configWarningDetail;
		std::string errorDetail;
	};

	// ParseAdapterNameFromLog: VirtualHdmiSoakDetectors.h (SW-HARNESS item 4).

	// MUST-4: Parses "picture gain on <G>" (DynamicDriveHost.cpp:896).
	inline bool ParseLedDrivePictureGain(const std::string& ledStatus, double& outGain, bool& outOn)
	{
		outGain = 1.0;
		outOn = false;
		const size_t at = ledStatus.find("picture gain ");
		if (at == std::string::npos)
			return false;
		const char* p = ledStatus.c_str() + at + 13;
		if (std::strncmp(p, "on ", 3) == 0)
		{
			outOn = true;
			outGain = std::strtod(p + 3, nullptr);
			return true;
		}
		if (std::strncmp(p, "off ", 4) == 0)
		{
			outOn = false;
			outGain = std::strtod(p + 4, nullptr);
			return true;
		}
		return false;
	}

	inline bool ParseLedDriveLastSentLight(const std::string& ledStatus, int& outLight)
	{
		outLight = 255;
		const size_t at = ledStatus.find("light last sent ");
		if (at == std::string::npos)
			return false;
		outLight = std::atoi(ledStatus.c_str() + at + 16);
		return true;
	}

	inline bool LogContains(const std::vector<std::string>& log, const char* needle)
	{
		for (const std::string& line : log)
			if (line.find(needle) != std::string::npos)
				return true;
		return false;
	}

	// SW-HARNESS item 4: the shared scanner (VirtualHdmiSoakDetectors.h ScanLegLog) reads the log; this runner adds
	// only what it alone has (the render time of each capture from the log's arrival times).
	inline void ParseLogDiagnostics(const std::vector<std::string>& log,
		const std::vector<std::chrono::steady_clock::time_point>& logTimes,
		size_t warmupLogMark, SoakLegResult& out)
	{
		const LegLogScan scan = ScanLegLog(log, warmupLogMark);
		out.adapterName = scan.adapterName;
		out.shaderCacheLoadedObjects = scan.shaderCacheLoadedObjects;
		out.shaderCacheSavedObjects = scan.shaderCacheSavedObjects;
		out.gpuPasses = scan.gpuPasses;
		out.gpuUnattributed = scan.gpuUnattributed;
		out.computeOnceDuplicateDetail += scan.computeOnceDuplicateDetail;
		out.gpuUnattributedDetail += scan.gpuUnattributedDetail;
		if (out.configWarningDetail.empty())
			out.configWarningDetail = scan.configWarningDetail;
		out.exactTokens = scan.exactTokens;
		out.postWarmupShaderCompiles += scan.postWarmupLogCompiles;
		out.logErrorsOrNans += scan.logErrorsOrNans;
		if (out.errorDetail.empty())
			out.errorDetail = scan.errorDetail;
		out.allowedKnownPreOutputErrors = scan.allowedKnownPreOutputErrors;
		struct OrderedCaptureEntry
		{
			std::string stemKey;
			std::string jsonPath;
			double renderMs = 0.0;
		};
		std::vector<OrderedCaptureEntry> orderedCaptures;
		orderedCaptures.reserve(scan.captureJsons.size());
		for (size_t c = 0; c < scan.captureJsons.size(); ++c)
		{
			const size_t i = scan.captureLineIndex[c];
			const std::string& line = log[i];
			double renderMs = 0.0;
			if (i < logTimes.size())
			{
				double elapsedMs = 0.0;
				const size_t el = line.find("elapsed_ms=", line.find("metadata="));
				if (el != std::string::npos)
					elapsedMs = std::strtod(line.c_str() + el + 11, nullptr);
				renderMs = std::chrono::duration<double, std::milli>(logTimes[i] - out.legOriginTime).count() - elapsedMs;
			}
			std::string stemKey;
			const size_t stemStart = scan.captureJsons[c].rfind("VP-rendered-");
			if (stemStart != std::string::npos)
			{
				const size_t framePos = scan.captureJsons[c].find("-frame-", stemStart);
				stemKey = (framePos != std::string::npos)
					? scan.captureJsons[c].substr(stemStart, framePos - stemStart)
					: scan.captureJsons[c].substr(stemStart);
			}
			OrderedCaptureEntry entry;
			entry.stemKey = std::move(stemKey);
			entry.jsonPath = scan.captureJsons[c];
			entry.renderMs = renderMs;
			orderedCaptures.push_back(std::move(entry));
		}
		std::stable_sort(orderedCaptures.begin(), orderedCaptures.end(),
			[](const OrderedCaptureEntry& a, const OrderedCaptureEntry& b) {
				if (!a.stemKey.empty() && !b.stemKey.empty())
					return a.stemKey < b.stemKey;
				return false;
			});
		for (size_t c = 0; c < orderedCaptures.size(); ++c)
		{
			out.captureJsons.push_back(std::move(orderedCaptures[c].jsonPath));
			out.captureRenderTimesMs.push_back(orderedCaptures[c].renderMs);
		}
		{
			// soak-shader S1 (tip): accepted known-bug lines are bounded by the leg's render attempts.
			SoakCommon::LibplaceboErrorScan knownBugBudget;
			knownBugBudget.allowedKnownBug = out.allowedKnownPreOutputErrors;
			if (knownBugBudget.BudgetExceeded(out.renderAttempts))
			{
				++out.logErrorsOrNans;
				if (out.errorDetail.empty())
					out.errorDetail = "accepted libplacebo PRE_OUTPUT-bug lines (" + std::to_string(out.allowedKnownPreOutputErrors) +
						") exceed what " + std::to_string(out.renderAttempts) + " render attempts can produce";
			}
		}
	}

	inline std::string LogTail(const std::vector<std::string>& log, size_t maxLines = 25)
	{
		std::string out;
		const size_t from = log.size() > maxLines ? log.size() - maxLines : 0;
		for (size_t i = from; i < log.size(); ++i)
			out += "  | " + log[i] + "\n";
		return out;
	}

	// -------------------------------------------------------------------------
	// RunSoakLeg: Unified Runner with Sub-Vsync Poll (SHOULD-2) & Telemetry
	// -------------------------------------------------------------------------
	struct FrameAction
	{
		bool send = true;
		bool advanceLogicalTick = true; // false on non-blocking drain skips so next sent timestamp stays continuous (no fake PPM break)
		bool resetBefore = false;
		bool rebuildRendererForState = false;
		uint64_t overrideSeq = 0;
		int stallAfterMs = 0;
		int newFramePeriodMs = 0;  // M3: > 0 switches cadence and re-anchors timestamps/sleep loop
		bool reanchorClock = false; // M3: re-anchors timestamps/sleep loop at current frame
		const std::vector<BYTE>* customBuffer = nullptr;
	};

	struct SoakLegOptions
	{
		std::string name;
		std::string configText;
		SoakInvariants::SoakProfileSections sections;
		bool useSections = false;
		bool includeDefaultSkeleton = true;
		std::string capturePath = "gpu";
		int width = 1920;
		int height = 1080;
		int windowWidth = 1920;
		int windowHeight = 1080;
		VideoFrameEncoding encoding = VideoFrameEncoding::P010;
		int rateNum = 24000;
		int rateDen = 1001;
		int framePeriodMs = 18;
		int totalFrames = 24;
		int warmupFrames = 6;
		EOTF eotf = EOTF::SDR;
		ColorSpace colorspace = ColorSpace::REC_709;
		double maxCll = 1000.0;
		double maxFall = 250.0;
		bool dolbyVisionTunnel = false;
		bool subtitleRelocation = false;
		bool applySnapshotBeforeBuild = false;
		bool plainConfig = false;
		bool resetLatchAroundRun = true;
		bool overrideResetLatchAfter = false;
		bool resetLatchAfterRun = true;
		bool allowOccludedOffscreen = false;
		// soak-shader: true only for a leg that EXPECTS preparation-worker warm-ups after the warm-up mark;
		// then compiles in frame windows that overlap a worker job are reported but not charged.
		bool expectWorkerWarmups = false;
		// soak-shader: the VP-V render-thread compile counter must be readable and is charged (true, the
		// default). False ONLY for Original-pathway legs: the counter is expected inactive there and is checked
		// as a positive control (no growth); the log scan still applies.
		bool expectShaderCounter = true;
		std::string customDllPath;
		HWND reuseHwnd = nullptr;
		bool keepHwndOnClose = false;
		// When true, arm one rendered-output capture on the live renderer immediately AFTER all totalFrames
		// live metrics/status/fallbacks are recorded (before handle.Close()), so Bill's synchronous ~250 ms
		// 16-bit PNG disk write never injects an end-of-leg stall/resync into FallbackCatalog while still
		// performing full Oracle 4 rendered-pixel verification on the exact live renderer instance.
		bool captureAfterLoop = false;
		bool captureAnchorOnly = false;
		std::vector<int> captureAtFrames;
		// SHOULD-2: frames where two consecutive subframes are captured via 2 ms sub-vsync polling
		std::vector<int> subVsyncCapturePairAtFrames;
		int subVsyncMinRefreshSpacing = 1;
		int memorySampleStride = 0;
		int latencySampleStride = 0;
		// BLOCKER-3: explicit queue policy & delay budget (default preserves legacy 2/3; >= 0 calls SetQueueDelayBudget).
		size_t queueCapacity = 8;
		size_t queueStartupPolicy = 2;
		size_t queueSteadyPolicy = 3;
		int queueDelayBudgetMs = -1;
		std::function<FrameAction(int frameIdx, SoakRendererHandle& handle, VideoStateComPtr& state, std::vector<BYTE>& slotBuf)> onFrame;
		std::function<void()> onWarmupComplete; // H4: fires at f == opt.warmupFrames for steady-state GPU clock capture
		std::function<void(SoakRendererHandle& handle, VideoStateComPtr& state)> afterLastFrame;
	};

	// TD-53: RAII guard for RunningPathway::SetForTesting; preserves normal-exit opt-out
	// (e.g. Phase 10a resetLatchAfterRun = false) while always resetting to kUnknown on throw.
	struct ScopedRunningPathwayLatch
	{
		bool resetOnNormalExit = true;
		int uncaughtOnEntry = 0;

		explicit ScopedRunningPathwayLatch(bool resetAfterNormal)
			: resetOnNormalExit(resetAfterNormal), uncaughtOnEntry(std::uncaught_exceptions())
		{
		}

		~ScopedRunningPathwayLatch()
		{
			if (resetOnNormalExit || std::uncaught_exceptions() > uncaughtOnEntry)
				Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown);
		}

		ScopedRunningPathwayLatch(const ScopedRunningPathwayLatch&) = delete;
		ScopedRunningPathwayLatch& operator=(const ScopedRunningPathwayLatch&) = delete;
	};

	inline SoakLegResult RunSoakLeg(const SoakLegOptions& opt, const std::vector<std::vector<BYTE>>& framePool,
		const NvidiaAdapterMonitor& nvMon, const std::string& configPath)
	{
		SoakLegResult res;
		std::string writtenConfig;
		{
			std::ostringstream cfgBuf;
			if (opt.useSections)
			{
				cfgBuf << opt.sections.Build(opt.capturePath, opt.includeDefaultSkeleton);
			}
			else if (opt.plainConfig)
			{
				if (opt.configText.find("[general]") == std::string::npos)
					cfgBuf << "[general]\npersist_profile_selection: false\n";
				cfgBuf << opt.configText;
			}
			else
			{
				cfgBuf << "[general]\npersist_profile_selection: false\n"
					<< "[vprenderer.input.soak]\nwhen: $source_rate > 0\ncapture_path: " << opt.capturePath << "\n"
					<< opt.configText;
			}
			writtenConfig = cfgBuf.str();
			std::ofstream cfg(configPath, std::ios::trunc);
			cfg << writtenConfig;
		}

		// L4: Never allow a soak config containing barco_ascii to run without an active loopback pipe redirect
		// (prevents ever touching a real physical COM port even on machines with serial projectors attached).
		if (writtenConfig.find("barco_ascii") != std::string::npos)
		{
			const std::string loopbackPipe = SoakEnv("VP_TEST_LED_LOOPBACK_PIPE");
			Assert::IsTrue(loopbackPipe.rfind("\\\\.\\pipe\\vp-test-", 0) == 0,
				WideOf(opt.name + ": L4 guard: barco_ascii config requires active LoopbackBarcoProjector "
					"(VP_TEST_LED_LOOPBACK_PIPE must start with \\\\.\\pipe\\vp-test-)").c_str());
		}

		// DELTA-BLOCKER-1: Hard pre-flight schema validation before opening the renderer!
		ValidateSoakConfigOrAssert(configPath, opt.name);
		std::string splitHostPath, splitVpvPath;
		PrepareSplitSoakConfigFile(configPath, splitHostPath, splitVpvPath);
		res.legOriginTime = std::chrono::steady_clock::now();

		// M2: Allocate VideoState and frame/buffer ring BEFORE SoakRendererHandle so C++ LIFO unwinding
		// destroys/stops the renderer BEFORE freeing ring/buffers on any mid-leg Assert exception.
		VideoStateComPtr state = MakeVideoState(opt.width, opt.height, opt.encoding, opt.rateNum, opt.rateDen,
			opt.eotf, opt.colorspace, opt.maxCll, opt.maxFall, opt.dolbyVisionTunnel);
		const size_t expectedBytes = static_cast<size_t>(state->BytesPerFrame());
		const size_t ringCount = 16;
		std::vector<std::vector<BYTE>> ring(ringCount, std::vector<BYTE>(expectedBytes, 0));
		std::vector<SoakSourceBuffer> buffers(ringCount);
		std::vector<BYTE> lastSentBuf(expectedBytes, 0);
		bool hasLastSentBuf = false;

		const bool doResetAfter = opt.overrideResetLatchAfter ? opt.resetLatchAfterRun : opt.resetLatchAroundRun;
		ScopedRunningPathwayLatch pathwayLatchGuard(doResetAfter);
		SoakRendererHandle handle;
		if (!handle.Open(splitHostPath, opt.windowWidth, opt.windowHeight, opt.queueCapacity, opt.customDllPath, opt.reuseHwnd, opt.keepHwndOnClose))
		{
			res.errorDetail = "failed to open renderer DLL/window for " + opt.name;
			return res;
		}
		res.created = true;

		Assert::IsTrue(handle.renderer->OnVideoState(state),
			WideOf(opt.name + ": initial OnVideoState rejected").c_str());

		if (opt.applySnapshotBeforeBuild)
		{
			if (opt.resetLatchAroundRun)
				Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown);
			bool restart = false, live = false;
			ApplyConfigLiveOrAssert(*handle.renderer, configPath, restart, live, opt.name + " pre-Build snapshot");
		}

		handle.renderer->Build();
		handle.renderer->SetRenderLoadDisplayRefreshRate(ExactMonitorHz());
		handle.renderer->SetQueueFramePolicy(opt.queueStartupPolicy, opt.queueSteadyPolicy, true);
		if (opt.queueDelayBudgetMs >= 0)
			VpvCalls::SetQueueDelayBudget(handle.extension, opt.queueDelayBudgetMs);
		if (opt.subtitleRelocation)
			handle.renderer->SetSubtitleRepositioningMode(SubtitleRepositionMode::ADVANCED);
		handle.renderer->Start();
		handle.started = true;
		auto waitUntilRendererActive = [&]() {
			const auto stateDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
			while (std::chrono::steady_clock::now() < stateDeadline)
			{
				const int curState = handle.callback.state.load(std::memory_order_acquire);
				if (curState == static_cast<int>(RendererState::RENDERSTATE_RENDERING) ||
					curState == static_cast<int>(RendererState::RENDERSTATE_FAILED))
					break;
				PumpWindowMessages();
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			}
		};
		waitUntilRendererActive();

		const double ticksPerUs = static_cast<double>(handle.clock.TimingClockTicksPerSecond()) / 1e6;
		timingclocktime_t startTicks = handle.clock.TimingClockNow();
		timingclocktime_t lastSentStamp = 0;
		int activePeriodMs = (std::max)(1, opt.framePeriodMs);
		auto exactPeriodUsFor = [&](int periodMs) -> int64_t {
			if (opt.rateNum > 0 && opt.rateDen > 0)
			{
				const double nomMs = 1000.0 * static_cast<double>(opt.rateDen) / static_cast<double>(opt.rateNum);
				if (static_cast<int>(std::llround(nomMs)) == periodMs)
					return (std::max<int64_t>)(1000LL, static_cast<int64_t>(std::llround(nomMs * 1000.0)));
			}
			return static_cast<int64_t>(periodMs) * 1000LL;
		};
		int64_t activePeriodUs = exactPeriodUsFor(activePeriodMs);
		auto period = std::chrono::microseconds(activePeriodUs);
		const bool allowOccluded = opt.allowOccludedOffscreen || (SoakEnv("VP_TEST_ALLOW_OCCLUDED_DESKTOP") == "1");

		uint64_t seq = 0;
		uint64_t slotCursor = 0;
		int64_t logicalTick = 0;
		{
			std::vector<BYTE> primeBuf(expectedBytes, 0);
			if (!framePool.empty())
				std::memcpy(primeBuf.data(), framePool[0].data(), (std::min)(framePool[0].size(), primeBuf.size()));
			else if (opt.onFrame)
				opt.onFrame(0, handle, state, primeBuf);

			const auto syncDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
			auto nextSync = std::chrono::steady_clock::now();
			auto isReady = [&]() -> bool {
				if (handle.renderer->HasPresentedLiveFrame())
					return true;
				if (allowOccluded)
				{
					RendererRenderLoad load{};
					if (handle.renderer->GetRenderLoad(load) && load.gpuValid && load.latestGpuSourceSequence >= 2)
						return true;
				}
				return false;
			};
			while (!isReady() && std::chrono::steady_clock::now() < syncDeadline)
			{
				const size_t slot = static_cast<size_t>(slotCursor++) % ringCount;
				std::memcpy(ring[slot].data(), primeBuf.data(), expectedBytes);
				++seq;
				const timingclocktime_t stamp = startTicks +
					static_cast<timingclocktime_t>(static_cast<double>(logicalTick * activePeriodUs) * ticksPerUs);
				lastSentStamp = stamp;
				handle.lastFrameCounter = seq;
				handle.lastSentStamp = stamp;
				VideoFrame vf(ring[slot].data(), seq, stamp, &buffers[slot], stamp);
				handle.renderer->OnVideoFrame(vf);
				++logicalTick;
				PumpWindowMessages();
				nextSync += period;
				std::this_thread::sleep_until(nextSync);
			}
		}

		auto loopStart = std::chrono::steady_clock::now();
		// P-LATENCY L1: freshness baseline for the first latency sample (main-loop start = end of the prime loop).
		const auto latencyBaselineTime = loopStart;
		double latencyPrevGaugeMs = handle.renderer->ExitLatencyMs();
		bool latencyBaselineCounterAvailable = false;
		uint64_t latencyPrevCounter = ReadRendererSubmissionCounter(*handle.renderer, latencyBaselineCounterAvailable);
		int loopFrameOrigin = 0;
		uint64_t lastGpuSeq = 0;
		size_t capturesRequested = 0;
		std::string lastCaptureFailStatus;
		const size_t completedCapturesBaseline = CountCompletedCapturesInLog();
		size_t warmupLogMark = 0;
		res.firstMainLoopSeq = seq + 1;
		// soak-shader 4b.5: the warm-up mark is taken on the RENDERER's clock (it has presented or GPU-completed
		// warmupFrames frames of this leg), not on the harness's sends; the budget stays warmupFrames frames.
		const bool measuresPostWarmup = opt.totalFrames > opt.warmupFrames;
		const uint64_t warmupTargetSeq = res.firstMainLoopSeq + static_cast<uint64_t>((std::max)(0, opt.warmupFrames));
		bool warmupMarked = false;
		ShaderCompileWindow compileWindow;
		bool compileRebaselinePending = false;
		uint64_t compileRebaselineAfterSeq = 0;
		auto takeWarmupMark = [&]() {
			if (warmupMarked || !RendererReachedSourceSeq(handle.renderer, warmupTargetSeq))
				return;
			warmupMarked = true;
			warmupLogMark = CurrentLogCount();
			compileWindow.Open(SampleShaderCompiles(handle.extension), "the warm-up mark");
		};

		for (int f = 0; f < opt.totalFrames; ++f)
		{
			if (f == opt.warmupFrames)
			{
				if (opt.onWarmupComplete)
					opt.onWarmupComplete();
			}
			if (measuresPostWarmup && f >= opt.warmupFrames)
				takeWarmupMark();
			if (compileRebaselinePending && RendererReachedSourceSeq(handle.renderer, compileRebaselineAfterSeq + 1))
			{
				// The rebuilt renderer has rendered its first frame of this leg: measure it from here on.
				compileRebaselinePending = false;
				compileWindow.Open(SampleShaderCompiles(handle.extension), "the first frame after a mid-leg rebuild");
			}

			const size_t slot = static_cast<size_t>(slotCursor++) % ringCount;
			std::vector<BYTE>& slotBuf = ring[slot];
			if (!framePool.empty())
			{
				const std::vector<BYTE>& src = framePool[static_cast<size_t>(f) % framePool.size()];
				std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
			}
			FrameAction action;
			if (opt.onFrame)
			{
				action = opt.onFrame(f, handle, state, slotBuf);
			}

			if (handle.lastSentStamp > lastSentStamp)
				lastSentStamp = handle.lastSentStamp;

			// M3: Mid-leg cadence switching & clock re-anchoring (guarantees monotonic timestamps + zero catch-up burst).
			if (action.newFramePeriodMs > 0 || action.reanchorClock)
			{
				if (action.newFramePeriodMs > 0)
				{
					activePeriodMs = (std::max)(1, action.newFramePeriodMs);
					activePeriodUs = exactPeriodUsFor(activePeriodMs);
					period = std::chrono::microseconds(activePeriodUs);
				}
				const timingclocktime_t minNext = lastSentStamp +
					static_cast<timingclocktime_t>(static_cast<double>(activePeriodUs) * ticksPerUs);
				const timingclocktime_t nowTicks = handle.clock.TimingClockNow();
				startTicks = (nowTicks > minNext) ? nowTicks : minNext;
				logicalTick = 0;
				loopStart = std::chrono::steady_clock::now();
				loopFrameOrigin = f;
			}

			if (action.rebuildRendererForState)
			{
				++res.stateRebuilds;
				// Mirror CVideoProcessorDlg's real HDMI resolution/encoding switch lifecycle:
				// when OnVideoState returns false, tear down and rebuild the renderer on the
				// existing HWND while preserving accumulated LogLines() across both instances.
				const HWND keptHwnd = handle.hwnd;
				const bool prevOwnsHwnd = handle.ownsHwnd;
				// soak-shader: close the old instance's counter window; the new instance is measured from its
				// first rendered frame of this leg (its counter starts at zero with its own pl_cache).
				{
					const long long attempts = RenderAttempts(handle.renderer);
					if (attempts >= 0)
						res.renderAttempts = (res.renderAttempts < 0 ? 0 : res.renderAttempts) + attempts;
				}
				if (compileWindow.open)
				{
					compileWindow.Close(SampleShaderCompiles(handle.extension), "a mid-leg rebuild");
					compileRebaselinePending = true;
					compileRebaselineAfterSeq = seq;
				}
				handle.ownsHwnd = false;
				const auto rebuildCloseStart = std::chrono::steady_clock::now();
				handle.Close();
				const double rebuildCloseMs = std::chrono::duration<double, std::milli>(
					std::chrono::steady_clock::now() - rebuildCloseStart).count();
				Assert::IsTrue(rebuildCloseMs < 3000.0,
					WideOf(opt.name + ": mid-leg rebuild Stop()+Destroy() exceeded 3000 ms (" +
						std::to_string(rebuildCloseMs) + " ms)").c_str());
				Assert::IsTrue(
					handle.Open(splitHostPath, 0, 0, opt.queueCapacity, opt.customDllPath,
						keptHwnd, !prevOwnsHwnd, /*preserveLogs=*/true),
					WideOf(opt.name + ": mid-leg renderer reopen failed").c_str());
				Assert::IsTrue(handle.renderer->OnVideoState(state),
					WideOf(opt.name + ": post-rebuild OnVideoState rejected").c_str());
				if (opt.applySnapshotBeforeBuild)
				{
					bool r = false, l = false;
					ApplyConfigLiveOrAssert(*handle.renderer, configPath, r, l, opt.name + " post-rebuild snapshot");
				}
				handle.renderer->Build();
				handle.renderer->SetRenderLoadDisplayRefreshRate(ExactMonitorHz());
				handle.renderer->SetQueueFramePolicy(opt.queueStartupPolicy, opt.queueSteadyPolicy, true);
				if (opt.queueDelayBudgetMs >= 0)
					VpvCalls::SetQueueDelayBudget(handle.extension, opt.queueDelayBudgetMs);
				if (opt.subtitleRelocation)
					handle.renderer->SetSubtitleRepositioningMode(SubtitleRepositionMode::ADVANCED);
				handle.renderer->Start();
				handle.started = true;
				waitUntilRendererActive();
				{
					const timingclocktime_t minPrimeTicks = lastSentStamp +
						static_cast<timingclocktime_t>(static_cast<double>(activePeriodUs) * ticksPerUs);
					const timingclocktime_t nowPrimeTicks = handle.clock.TimingClockNow();
					startTicks = (nowPrimeTicks > minPrimeTicks) ? nowPrimeTicks : minPrimeTicks;
					logicalTick = 0;

					const size_t rebuildExpectedBytes = state ? static_cast<size_t>(state->BytesPerFrame()) : slotBuf.size();
					const std::vector<BYTE>& primeSrc = action.customBuffer ? *action.customBuffer : slotBuf;
					std::vector<BYTE> rebuildPrimeBuf((std::max)(rebuildExpectedBytes, primeSrc.size()), 0);
					if (!primeSrc.empty())
						std::memcpy(rebuildPrimeBuf.data(), primeSrc.data(), primeSrc.size());

					const uint64_t postRebuildMinSeq = seq + 2u;
					const auto rebuildSyncDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
					auto nextRebuildSync = std::chrono::steady_clock::now();
					auto isRebuildReady = [&]() -> bool {
						if (handle.renderer->HasPresentedLiveFrame())
							return true;
						if (allowOccluded)
						{
							RendererRenderLoad load{};
							if (handle.renderer->GetRenderLoad(load) && load.gpuValid &&
								load.latestGpuSourceSequence >= postRebuildMinSeq)
								return true;
						}
						return false;
					};
					while (!isRebuildReady() && std::chrono::steady_clock::now() < rebuildSyncDeadline)
					{
						const size_t primeSlot = static_cast<size_t>(slotCursor++) % ringCount;
						if (ring[primeSlot].size() < rebuildPrimeBuf.size())
							ring[primeSlot].resize(rebuildPrimeBuf.size(), 0);
						std::memcpy(ring[primeSlot].data(), rebuildPrimeBuf.data(), rebuildPrimeBuf.size());
						++seq;
						const timingclocktime_t primeStamp = startTicks +
							static_cast<timingclocktime_t>(static_cast<double>(logicalTick * activePeriodUs) * ticksPerUs);
						lastSentStamp = primeStamp;
						handle.lastFrameCounter = seq;
						handle.lastSentStamp = primeStamp;
						VideoFrame primeVf(ring[primeSlot].data(), seq, primeStamp, &buffers[primeSlot], primeStamp);
						handle.renderer->OnVideoFrame(primeVf);
						++logicalTick;
						PumpWindowMessages();
						nextRebuildSync += period;
						std::this_thread::sleep_until(nextRebuildSync);
					}
					const timingclocktime_t minNextAfterPrime = lastSentStamp +
						static_cast<timingclocktime_t>(static_cast<double>(activePeriodUs) * ticksPerUs);
					const timingclocktime_t nowAfterPrime = handle.clock.TimingClockNow();
					startTicks = (nowAfterPrime > minNextAfterPrime) ? nowAfterPrime : minNextAfterPrime;
					logicalTick = 0;
				}
				loopStart = std::chrono::steady_clock::now();
				loopFrameOrigin = f;
			}

			if (action.resetBefore)
			{
				handle.renderer->Reset();
				Assert::IsTrue(handle.renderer->OnVideoState(state),
					WideOf(opt.name + ": OnVideoState after Reset failed").c_str());
			}

			if (action.send)
			{
				if (handle.lastFrameCounter > seq)
					seq = handle.lastFrameCounter;
				if (action.overrideSeq > 0)
					seq = action.overrideSeq;
				else
					++seq;

				const size_t activeBytes = state ? static_cast<size_t>(state->BytesPerFrame()) : slotBuf.size();
				if (!action.customBuffer && slotBuf.size() < activeBytes)
					slotBuf.resize(activeBytes, 0);
				const BYTE* payload = action.customBuffer ? action.customBuffer->data() : slotBuf.data();
				const size_t payloadBytes = action.customBuffer ? action.customBuffer->size() : slotBuf.size();
				if (lastSentBuf.size() != payloadBytes)
					lastSentBuf.resize(payloadBytes);
				if (payloadBytes > 0)
				{
					std::memcpy(lastSentBuf.data(), payload, payloadBytes);
					hasLastSentBuf = true;
				}
				const timingclocktime_t stamp = startTicks +
					static_cast<timingclocktime_t>(static_cast<double>(logicalTick * activePeriodUs) * ticksPerUs);
				lastSentStamp = stamp;
				handle.lastFrameCounter = seq;
				handle.lastSentStamp = stamp;
				VideoFrame vf(const_cast<BYTE*>(payload), seq, stamp, &buffers[slot], stamp);
				handle.renderer->OnVideoFrame(vf);
				++res.framesSent;
			}
			if (action.advanceLogicalTick)
				++logicalTick;

			// Normal single-shot captures
			for (size_t ci = 0; ci < opt.captureAtFrames.size(); ++ci)
			{
				if (opt.captureAtFrames[ci] == f)
				{
					if (opt.captureAnchorOnly)
					{
						CString scopeReply;
						if (!VpvCalls::InvokeModuleCommand(handle.renderer, "capture_scope_test", "anchor_only", scopeReply))
						{
							const std::string warnMsg = "[SoakCommon] capture_scope_test anchor_only failed on " + opt.name +
								" frame " + std::to_string(f) + ": " + std::string(CStringA(scopeReply).GetString());
							Logger::WriteMessage(warnMsg.c_str());
							if (res.errorDetail.empty())
								res.errorDetail = warnMsg;
						}
					}
					CString capStatus;
					const auto waitWallStart = std::chrono::steady_clock::now();
					if (handle.renderer->RequestRenderedOutputCapture(capStatus))
						++capturesRequested;
					else
					{
						bool accepted = false;
						for (int retry = 0; retry < 15; ++retry)
						{
							PumpWindowMessages();
							std::this_thread::sleep_for(std::chrono::milliseconds(40));
							if (handle.renderer->RequestRenderedOutputCapture(capStatus))
							{
								++capturesRequested;
								accepted = true;
								break;
							}
						}
						if (!accepted)
							lastCaptureFailStatus = CStringA(capStatus).GetString();
					}
					const auto capWaitWall = std::chrono::steady_clock::now() - waitWallStart;
					if (capWaitWall > std::chrono::milliseconds(4))
					{
						// Shift wall-clock pacer only (never startTicks), so a capture-retry pause does not
						// inject a synthetic > 1.5*T hardware timestamp jump (meta.gapBefore) into steady streams.
						loopStart += capWaitWall;
					}
				}
			}

			// SHOULD-2: Sub-vsync polling loop to capture two consecutive subframes of the SAME source frame.
			// Poll RequestRenderedOutputCapture directly so Capture #2 re-arms immediately upon render-thread
			// m_renderedOutputCaptureRequested.exchange(false) on subframe 0 instead of waiting on async WIC PNG I/O.
			for (size_t si = 0; si < opt.subVsyncCapturePairAtFrames.size(); ++si)
			{
				if (opt.subVsyncCapturePairAtFrames[si] == f)
				{
					CString capStatus;
					const auto waitWallStart = std::chrono::steady_clock::now();
					bool queuedFirst = handle.renderer->RequestRenderedOutputCapture(capStatus);
					for (int firstRetry = 0; !queuedFirst && firstRetry < 300; ++firstRetry)
					{
						PumpWindowMessages();
						std::this_thread::sleep_for(std::chrono::milliseconds(2));
						queuedFirst = handle.renderer->RequestRenderedOutputCapture(capStatus);
					}
					const auto firstWaitWall = std::chrono::steady_clock::now() - waitWallStart;
					if (firstWaitWall > std::chrono::milliseconds(4))
					{
						// Shift wall-clock pacer only (never startTicks), matching captureAtFrames above.
						loopStart += firstWaitWall;
					}
					if (queuedFirst)
					{
						++capturesRequested;
						const long long firstArmedSerial = (opt.subVsyncMinRefreshSpacing > 1)
							? RenderAttempts(handle.renderer)
							: -1LL;
						const auto subDeadline = std::chrono::steady_clock::now() +
							std::chrono::milliseconds((std::max)(42, opt.framePeriodMs));
						bool queuedSecond = false;
						unsigned spinCount = 0;
						while (std::chrono::steady_clock::now() < subDeadline)
						{
							if ((spinCount++ & 31u) == 0u)
								PumpWindowMessages();
							const bool spacingSatisfied = (opt.subVsyncMinRefreshSpacing <= 1) ||
								(firstArmedSerial < 0) ||
								(RenderAttempts(handle.renderer) >= firstArmedSerial + static_cast<long long>(opt.subVsyncMinRefreshSpacing));
							if (spacingSatisfied && handle.renderer->RequestRenderedOutputCapture(capStatus))
							{
								++capturesRequested;
								queuedSecond = true;
								break;
							}
							if ((spinCount & 63u) == 0u)
								std::this_thread::sleep_for(std::chrono::milliseconds(1));
							else
								std::this_thread::yield();
						}
						if (!queuedSecond)
						{
							// Fallback retry if first capture finishes just past single hold window
							for (int retry = 0; retry < 300; ++retry)
							{
								PumpWindowMessages();
								if (handle.renderer->RequestRenderedOutputCapture(capStatus))
								{
									++capturesRequested;
									break;
								}
								std::this_thread::sleep_for(std::chrono::milliseconds(2));
							}
						}
					}
				}
			}

			PumpWindowMessages();

			if (f >= opt.warmupFrames)
			{
				RendererRenderLoad load{};
				if (handle.renderer->GetRenderLoad(load))
				{
					if (load.gpuValid && load.latestGpuSourceSequence != lastGpuSeq && load.gpu.last > 0.0)
					{
						lastGpuSeq = load.latestGpuSourceSequence;
						res.finalGpuSourceSeq = lastGpuSeq;
						res.gpuMs.push_back(load.gpu.last);
					}
					if (load.valid && load.render.last > 0.0)
						res.cpuRenderMs.push_back(load.render.last);
				}
				if (opt.memorySampleStride > 0 && ((f - opt.warmupFrames) % opt.memorySampleStride == 0))
				{
					MemorySample ms;
					ms.frameIndex = f - opt.warmupFrames;
					ms.vramMiB = nvMon.QueryLocalVramMiB();
					NvidiaAdapterMonitor::QueryProcessRamMiB(ms.workingSetMiB, ms.privateBytesMiB);
					ms.handleCount = GetCurrentProcessHandleCount();
					res.memorySamples.push_back(ms);
				}
				if (opt.latencySampleStride > 0 && ((f - opt.warmupFrames) % opt.latencySampleStride == 0))
				{
					const double elapsedMs = std::chrono::duration<double, std::milli>(
						std::chrono::steady_clock::now() - latencyBaselineTime).count();
					res.latencySamples.push_back(TakeLatencySample(*handle.renderer, f - opt.warmupFrames, elapsedMs,
						latencyPrevCounter, latencyPrevGaugeMs));
				}
			}

			if (action.stallAfterMs > 0)
			{
				const timingclocktime_t stallTicksStart = handle.clock.TimingClockNow();
				const auto stallWallStart = std::chrono::steady_clock::now();
				const auto stallEnd = stallWallStart + std::chrono::milliseconds(action.stallAfterMs);
				while (std::chrono::steady_clock::now() < stallEnd)
				{
					PumpWindowMessages();
					std::this_thread::sleep_for(std::chrono::milliseconds(15));
				}
				// B1: Shift both QPC timestamp anchor and wall-clock pacing anchor by the actual stall duration
				// so post-stall frames carry live wall-clock timestamps instead of artificial stall-inflated latency.
				const timingclocktime_t stallTicksDelta = handle.clock.TimingClockNow() - stallTicksStart;
				const auto stallWallDelta = std::chrono::steady_clock::now() - stallWallStart;
				if (stallTicksDelta > 0)
					startTicks += stallTicksDelta;
				loopStart += stallWallDelta;
			}

			if (f + 1 < opt.totalFrames)
				std::this_thread::sleep_until(loopStart + period * (f - loopFrameOrigin + 1));
		}

		const size_t wantedCaptures = opt.captureAtFrames.size() + opt.subVsyncCapturePairAtFrames.size() * 2u;
		if (wantedCaptures > 0)
		{
			if (wantedCaptures != capturesRequested)
			{
				std::string tail;
				{
					std::lock_guard<std::mutex> lg(LogMutex());
					tail = LogTail(LogLines(), 20);
				}
				Assert::AreEqual(wantedCaptures, capturesRequested,
					WideOf(opt.name + ": failed to accept all requested rendered-output captures (lastStatus='" +
						lastCaptureFailStatus + "', state=" +
						std::to_string(handle.callback.state.load(std::memory_order_acquire)) +
						", dropped=" + std::to_string(handle.renderer ? handle.renderer->DroppedFrameCount() : 0ULL) +
						")\n" + tail).c_str());
			}
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			const size_t nudgeQueueTarget = (opt.queueSteadyPolicy > 0) ? opt.queueSteadyPolicy : size_t(3);
			int extraNudge = 0;
			while ((CountCompletedCapturesInLog() - completedCapturesBaseline) < wantedCaptures && std::chrono::steady_clock::now() < deadline)
			{
				PumpWindowMessages();
				const bool needsWakeFrame = handle.renderer->GetFrameQueueSize() < nudgeQueueTarget;
				if (needsWakeFrame && (!framePool.empty() || hasLastSentBuf) && extraNudge < 30)
				{
					if (handle.lastFrameCounter > seq)
						seq = handle.lastFrameCounter;
					if (handle.lastSentStamp > lastSentStamp)
						lastSentStamp = handle.lastSentStamp;
					++seq;
					const size_t slot = static_cast<size_t>(slotCursor++) % ringCount;
					const std::vector<BYTE>& src = !framePool.empty()
						? framePool[static_cast<size_t>(extraNudge) % framePool.size()]
						: lastSentBuf;
					if (ring[slot].size() < src.size())
						ring[slot].resize(src.size(), 0);
					std::memcpy(ring[slot].data(), src.data(), src.size());
					const timingclocktime_t nudgeStep = static_cast<timingclocktime_t>(
						static_cast<double>(static_cast<int64_t>((std::max)(1, activePeriodMs)) * 1000LL) * ticksPerUs);
					const timingclocktime_t stamp = (lastSentStamp > 0)
						? (lastSentStamp + nudgeStep)
						: handle.clock.TimingClockNow();
					lastSentStamp = stamp;
					handle.lastFrameCounter = seq;
					handle.lastSentStamp = stamp;
					VideoFrame vf(ring[slot].data(), seq, stamp, &buffers[slot], stamp);
					handle.renderer->OnVideoFrame(vf);
					++extraNudge;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds((std::max)(30, activePeriodMs)));
			}
		}

		for (int wait = 0; wait < 25 && !handle.renderer->HasPresentedLiveFrame() && !allowOccluded; ++wait)
		{
			PumpWindowMessages();
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}

		if (opt.afterLastFrame)
			opt.afterLastFrame(handle, state);

		{
			RendererRenderLoad finalLoad{};
			if (handle.renderer->GetRenderLoad(finalLoad) && finalLoad.gpuValid &&
				finalLoad.latestGpuSourceSequence > res.finalGpuSourceSeq)
			{
				res.finalGpuSourceSeq = finalLoad.latestGpuSourceSequence;
			}
		}
		res.presented = ComputeLegPresented(
			handle.renderer->HasPresentedLiveFrame(), allowOccluded, res.finalGpuSourceSeq, res.framesSent);
		res.restarts = handle.callback.restarts.load();
		res.droppedFrames = handle.renderer->DroppedFrameCount();

		CString status;
		if (VpvCalls::GetDejudderStatus(handle.extension, status))
			res.dejudderStatus = CStringA(status).GetString();
		status.Empty();
		if (VpvCalls::GetSourceResolutionStatus(handle.extension, status))
			res.sourceStatus = CStringA(status).GetString();
		status.Empty();
		if (VpvCalls::GetLedDriveStatus(handle.extension, status))
			res.ledStatus = CStringA(status).GetString();
		status.Empty();
		if (VpvCalls::GetFallbacksStatus(handle.extension, status))
			res.fallbacksStatus = CStringA(status).GetString();
		status.Empty();
		if (VpvCalls::GetModuleStatus(handle.extension, "vp", status))
			res.vpModuleStatus = CStringA(status).GetString();

		// soak-shader: a renderer that lags its sends reaches the mark late; give it a bounded chance,
		// then close the window after the last frame. A window that never opened fails closed.
		if (measuresPostWarmup)
		{
			const auto markDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
			while (!warmupMarked && std::chrono::steady_clock::now() < markDeadline)
			{
				takeWarmupMark();
				PumpWindowMessages();
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
			}
			if (compileRebaselinePending && RendererReachedSourceSeq(handle.renderer, compileRebaselineAfterSeq + 1))
			{
				compileRebaselinePending = false;
				compileWindow.Open(SampleShaderCompiles(handle.extension), "the first frame after a mid-leg rebuild");
			}
			compileWindow.Close(SampleShaderCompiles(handle.extension), "the leg's end");
			if (!warmupMarked)
				compileWindow.Fail("the renderer never reached the warm-up mark (source seq " + std::to_string(warmupTargetSeq) + ")");
			if (compileRebaselinePending)
				compileWindow.Fail("the rebuilt renderer never rendered a frame of this leg");
		}

		{
			const long long attempts = RenderAttempts(handle.renderer);
			if (attempts >= 0)
				res.renderAttempts = (res.renderAttempts < 0 ? 0 : res.renderAttempts) + attempts;
		}
		if (opt.captureAfterLoop)
		{
			const size_t beforePostCap = CountCompletedCapturesInLog();
			CString postCapStatus;
			bool postQueued = handle.renderer->RequestRenderedOutputCapture(postCapStatus);
			for (int retry = 0; !postQueued && retry < 300; ++retry)
			{
				PumpWindowMessages();
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
				postQueued = handle.renderer->RequestRenderedOutputCapture(postCapStatus);
			}
			Assert::IsTrue(postQueued,
				WideOf(opt.name + ": post-loop Oracle 4 rendered-output capture request was not accepted (status='" +
					CStringA(postCapStatus).GetString() + "')").c_str());
			const auto postDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			const size_t postNudgeTarget = (opt.queueSteadyPolicy > 0) ? opt.queueSteadyPolicy : size_t(3);
			const int maxPostNudges = static_cast<int>((std::max)(postNudgeTarget + 2u, size_t(6)));
			int postNudge = 0;
			while ((CountCompletedCapturesInLog() - beforePostCap) < 1u && std::chrono::steady_clock::now() < postDeadline)
			{
				PumpWindowMessages();
				if (handle.renderer->GetFrameQueueSize() < postNudgeTarget && (!framePool.empty() || hasLastSentBuf) && postNudge < maxPostNudges)
				{
					if (handle.lastFrameCounter > seq)
						seq = handle.lastFrameCounter;
					if (handle.lastSentStamp > lastSentStamp)
						lastSentStamp = handle.lastSentStamp;
					++seq;
					const size_t slot = static_cast<size_t>(slotCursor++) % ringCount;
					const std::vector<BYTE>& src = !framePool.empty()
						? framePool[static_cast<size_t>(postNudge) % framePool.size()]
						: lastSentBuf;
					if (ring[slot].size() < src.size())
						ring[slot].resize(src.size(), 0);
					std::memcpy(ring[slot].data(), src.data(), src.size());
					const timingclocktime_t nudgeStep = static_cast<timingclocktime_t>(
						static_cast<double>(static_cast<int64_t>((std::max)(1, activePeriodMs)) * 1000LL) * ticksPerUs);
					const timingclocktime_t stamp = (lastSentStamp > 0)
						? (lastSentStamp + nudgeStep)
						: handle.clock.TimingClockNow();
					lastSentStamp = stamp;
					handle.lastFrameCounter = seq;
					handle.lastSentStamp = stamp;
					VideoFrame vf(ring[slot].data(), seq, stamp, &buffers[slot], stamp);
					handle.renderer->OnVideoFrame(vf);
					++postNudge;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds((std::max)(30, activePeriodMs)));
			}
			const size_t postCapDelta = CountCompletedCapturesInLog() - beforePostCap;
			Logger::WriteMessage(WideOf(opt.name + ": captureAfterLoop completed=" + std::to_string(postCapDelta) +
				" postNudge=" + std::to_string(postNudge) + "/" + std::to_string(maxPostNudges) + "\n").c_str());
			Assert::IsTrue(postCapDelta >= 1u,
				WideOf(opt.name + ": captureAfterLoop timed out with 0 completed captures (postNudge=" +
					std::to_string(postNudge) + "/" + std::to_string(maxPostNudges) + ")").c_str());
		}
		const auto closeStart = std::chrono::steady_clock::now();
		handle.Close();
		res.stopAndDestroyMs = std::chrono::duration<double, std::milli>(
			std::chrono::steady_clock::now() - closeStart).count();

		if (doResetAfter)
			Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown);

		std::vector<std::chrono::steady_clock::time_point> logTimes;
		{
			std::lock_guard<std::mutex> guard(LogMutex());
			res.log = LogLines();
			logTimes = LogTimes();
		}
		ParseLogDiagnostics(res.log, logTimes, warmupLogMark, res);
		res.postWarmupLogCompiles = res.postWarmupShaderCompiles;
		if (measuresPostWarmup)
		{
			res.shaderCompileCounterBroken = compileWindow.broken;
			res.postWarmupRenderCompiles = compileWindow.broken ? -1 : compileWindow.render;
			res.postWarmupAmbiguousCompiles = compileWindow.broken ? -1 : compileWindow.ambiguous;
			res.shaderCompileDetail = compileWindow.detail;
			std::string why;
			const long long charged = ChargeShaderCompileWindow(compileWindow, opt.expectShaderCounter, opt.expectWorkerWarmups, why);
			if (!why.empty())
				res.shaderCompileDetail += (res.shaderCompileDetail.empty() ? "" : "; ") + why;
			res.postWarmupShaderCompiles += static_cast<int>((std::min)(charged, 1000000LL));
			if (!opt.expectShaderCounter && !compileWindow.broken)
			{
				// Positive control for a leg that expects the counter inactive (the Original pathway): a readable
				// counter must report no growth at all after the warm-up mark.
				Assert::AreEqual(0LL, compileWindow.render,
					WideOf(opt.name + ": shader-compile counter reported render compiles on a leg that expects it inactive").c_str());
				Assert::AreEqual(0LL, compileWindow.ambiguous,
					WideOf(opt.name + ": shader-compile counter reported ambiguous compiles on a leg that expects it inactive").c_str());
			}
		}
		return res;
	}

	// -------------------------------------------------------------------------
	// Phase 13 Crash-Safe Run Manifest Writer & Failure-Preserving Scope (B2)
	// -------------------------------------------------------------------------
	inline void WriteFileDurable(const std::string& path, const std::string& payload, bool append)
	{
		HANDLE fh = CreateFileA(path.c_str(),
			append ? FILE_APPEND_DATA : GENERIC_WRITE,
			FILE_SHARE_READ, nullptr,
			append ? OPEN_ALWAYS : CREATE_ALWAYS,
			FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
		if (fh != INVALID_HANDLE_VALUE)
		{
			DWORD written = 0;
			WriteFile(fh, payload.data(), static_cast<DWORD>(payload.size()), &written, nullptr);
			FlushFileBuffers(fh);
			CloseHandle(fh);
		}
		else
		{
			std::ofstream out(path, std::ios::binary | (append ? std::ios::app : std::ios::trunc));
			out << payload;
			out.flush();
		}
	}

	inline void EnsureDirectoryPath(const std::string& dir)
	{
		if (dir.empty())
			return;
		for (size_t i = 0; i < dir.size(); ++i)
		{
			if ((dir[i] == '\\' || dir[i] == '/') && i > 2)
				CreateDirectoryA(dir.substr(0, i).c_str(), nullptr);
		}
		CreateDirectoryA(dir.c_str(), nullptr);
	}

	inline std::string WritePhase13RunManifest(const std::string& manifestDir, const SoakInvariants::ChaosRunPlan& plan)
	{
		// Line 1 of stdout / TRX log carries exact seed & run index for instant single-run replay.
		std::ostringstream banner;
		banner << "VP_SOAK_SEED=" << plan.seed << " RUN=" << plan.runIndex << "\n";
		Logger::WriteMessage(banner.str().c_str());

		EnsureDirectoryPath(manifestDir);
		std::ostringstream name;
		name << manifestDir << "\\phase13_seed_" << plan.seed << "_run_" << plan.runIndex << ".json";
		const std::string path = name.str();
		WriteFileDurable(path, plan.ToManifestJson(), false);
		return path;
	}

	// B2: Decoupled from TempFolderScope so Assert failures and crashes PRESERVE manifests in %TEMP%
	// (or VP_SOAK_MANIFEST_DIR), while passing runs still clean up %TEMP% unless keep is requested.
	class Phase13ManifestScope
	{
	public:
		explicit Phase13ManifestScope(uint64_t seed)
			: m_seed(seed)
		{
			const std::string userDir = StripTrailingSlash(SoakEnv("VP_SOAK_MANIFEST_DIR"));
			const bool keepEnv = (SoakEnv("VP_SOAK_KEEP_MANIFESTS") == "1");
			if (!userDir.empty())
			{
				m_dir = userDir;
				m_keepOnPass = true;
			}
			else
			{
				char tempPath[MAX_PATH] = {};
				GetTempPathA(MAX_PATH, tempPath);
				std::ostringstream os;
				os << StripTrailingSlash(tempPath) << "\\vp-soak-manifests\\seed_" << seed
				   << "_pid_" << GetCurrentProcessId();
				m_dir = os.str();
				m_keepOnPass = keepEnv;
			}
			EnsureDirectoryPath(m_dir);
			m_resultsPath = m_dir + "\\results.jsonl";
			std::ostringstream seedInfo;
			seedInfo << "VP_SOAK_SEED=" << seed << "\n"
			         << "MANIFEST_DIR=" << m_dir << "\n";
			WriteFileDurable(m_dir + "\\session_seed.txt", seedInfo.str(), false);
			Logger::WriteMessage(("Phase13 manifest directory (preserved on failure/crash): " + m_dir + "\n").c_str());
		}

		~Phase13ManifestScope()
		{
			if (m_allPassed && !m_keepOnPass)
			{
				RemoveFolderTree(m_dir);
			}
			else if (!m_allPassed)
			{
				Logger::WriteMessage(("PHASE13 FAILURE MANIFEST PRESERVED AT: " + m_dir + "\n").c_str());
			}
		}

		const std::string& Dir() const { return m_dir; }
		void MarkSessionPassed() { m_allPassed = true; }

		std::string BeginRun(const SoakInvariants::ChaosRunPlan& plan, const std::string& envSummary)
		{
			const std::string path = WritePhase13RunManifest(m_dir, plan);
			std::ostringstream line;
			line << "{\"seed\":" << plan.seed
			     << ",\"run\":" << plan.runIndex
			     << ",\"status\":\"STARTED\""
			     << ",\"format\":\"" << SoakInvariants::ChaosFormatName(plan.format) << "\""
			     << ",\"transfer\":\"" << SoakInvariants::ChaosTransferName(plan.transfer) << "\""
			     << ",\"env\":\"" << envSummary << "\"}\n";
			WriteFileDurable(m_resultsPath, line.str(), true);
			return path;
		}

		void RecordRunOutcome(uint64_t runIndex, bool passed, const std::string& detailJsonFields = std::string())
		{
			std::ostringstream line;
			line << "{\"seed\":" << m_seed
			     << ",\"run\":" << runIndex
			     << ",\"status\":\"" << (passed ? "PASS" : "FAIL") << "\"";
			if (!detailJsonFields.empty())
				line << "," << detailJsonFields;
			line << "}\n";
			WriteFileDurable(m_resultsPath, line.str(), true);
		}

		Phase13ManifestScope(const Phase13ManifestScope&) = delete;
		Phase13ManifestScope& operator=(const Phase13ManifestScope&) = delete;

	private:
		uint64_t m_seed = 0;
		std::string m_dir;
		std::string m_resultsPath;
		bool m_keepOnPass = false;
		bool m_allPassed = false;
	};

	class Phase13RunResultGuard
	{
	public:
		Phase13RunResultGuard(Phase13ManifestScope& scope, uint64_t runIndex)
			: m_scope(scope), m_runIndex(runIndex)
		{
		}
		~Phase13RunResultGuard()
		{
			if (!m_committed)
			{
				m_scope.RecordRunOutcome(m_runIndex, false);
				std::ostringstream msg;
				msg << "PHASE13 RUN " << m_runIndex << " FAILED — replay manifest preserved at: " << m_scope.Dir() << "\n";
				Logger::WriteMessage(msg.str().c_str());
			}
		}
		void MarkPassed(const std::string& detailJsonFields = std::string())
		{
			m_committed = true;
			m_scope.RecordRunOutcome(m_runIndex, true, detailJsonFields);
		}
		Phase13RunResultGuard(const Phase13RunResultGuard&) = delete;
		Phase13RunResultGuard& operator=(const Phase13RunResultGuard&) = delete;

	private:
		Phase13ManifestScope& m_scope;
		uint64_t m_runIndex = 0;
		bool m_committed = false;
	};
}
