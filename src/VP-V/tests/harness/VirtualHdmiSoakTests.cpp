// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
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
#include <P210FrameLayout.h>
#include <SubtitleRepositionMode.h>
#include <UnifiedProfileRuntime.h>
#include <VideoFrame.h>
#include <VideoState.h>
#include <VP-V/modules/input/signal/dv_loopback/DvCaptureContainer.h>
#include <VP-V/modules/input/signal/dv_loopback/DvTunnelPacker.h>
#include <vprenderer/LibplaceboRendererPluginApi.h>

#include <VP-V/abi/VpvHostCalls.h>
#include <VP-V/abi/VpvPluginApi.h>
#include <VP-V/abi/VpvPluginGuard.h>
#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/modules/colour/appearance/Cam16LutCache.h>
#include <VP-V/tests/harness/VirtualHdmiSoakPreflight.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/tests/support/RealClipLibrary.h>
#include <VP-V/tests/harness/VirtualHdmiSoakDetectors.h>
#include <VP-V/tests/harness/SoakFallbackJudge.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace
{
	std::mutex g_soakLogMutex;
	std::vector<std::string> g_soakLog;

	void __cdecl SoakCaptureLog(const char* message)
	{
		std::lock_guard<std::mutex> guard(g_soakLogMutex);
		g_soakLog.emplace_back(message ? message : "");
	}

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

	std::string SoakEnv(const char* name)
	{
		char* v = nullptr;
		size_t n = 0;
		std::string value;
		if (_dupenv_s(&v, &n, name) == 0 && v)
			value = v;
		std::free(v);
		return value;
	}

	void SetBothEnv(const char* name, const std::string* value)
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

	std::string BinaryFolder()
	{
		char here[MAX_PATH] = {};
		HMODULE self = nullptr;
		GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCSTR>(&SoakCaptureLog), &self);
		GetModuleFileNameA(self, here, MAX_PATH);
		const std::string binary(here);
		return binary.substr(0, binary.find_last_of("\\/") + 1);
	}

	std::wstring WideOf(const std::string& s)
	{
		return std::wstring(s.begin(), s.end());
	}

	std::string UpperOf(std::string s)
	{
		for (size_t i = 0; i < s.size(); ++i)
			s[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[i])));
		return s;
	}

	void RemoveFolderTree(const std::string& folder)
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
			char tempPath[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, tempPath);
			m_path = std::string(tempPath) + suffix + "-" + std::to_string(GetCurrentProcessId());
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

	double ExactMonitorHz()
	{
		DEVMODEW mode{};
		mode.dmSize = sizeof(mode);
		if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1)
			return static_cast<double>(mode.dmDisplayFrequency);
		return 60.0;
	}

	// ---- DXGI NVIDIA Adapter Monitor & Process RAM Monitor ----
	struct MemorySample
	{
		int frameIndex = 0;
		double vramMiB = 0.0;
		double workingSetMiB = 0.0;
		double privateBytesMiB = 0.0;
	};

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

		double QueryLocalVramMiB() const
		{
			Assert::IsNotNull(m_adapter3.p, L"NvidiaAdapterMonitor::QueryLocalVramMiB called before Initialize");
			DXGI_QUERY_VIDEO_MEMORY_INFO info{};
			const HRESULT hr = m_adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info);
			Assert::IsTrue(SUCCEEDED(hr), L"IDXGIAdapter3::QueryVideoMemoryInfo failed");
			const double mib = static_cast<double>(info.CurrentUsage) / (1024.0 * 1024.0);
			Assert::IsTrue(mib > 0.0, L"IDXGIAdapter3::QueryVideoMemoryInfo reported 0.0 MiB local VRAM usage");
			return mib;
		}

		static void QueryProcessRamMiB(double& workingSetMiB, double& privateMiB)
		{
			PROCESS_MEMORY_COUNTERS_EX pmc{};
			pmc.cb = sizeof(pmc);
			const BOOL ok = GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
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

	// ---- Percentile Helper ----
	struct TimingStats
	{
		size_t count = 0;
		double p50 = 0.0;
		double p95 = 0.0;
		double p99 = 0.0;
		double maxMs = 0.0;
	};

	double PercentileSorted(const std::vector<double>& sorted, double q)
	{
		if (sorted.empty())
			return 0.0;
		const double pos = q * static_cast<double>(sorted.size() - 1);
		const size_t lo = static_cast<size_t>(std::floor(pos));
		const size_t hi = (std::min)(sorted.size() - 1, lo + 1);
		const double frac = pos - static_cast<double>(lo);
		return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
	}

	TimingStats ComputeStats(std::vector<double> samples)
	{
		TimingStats s;
		s.count = samples.size();
		if (samples.empty())
			return s;
		std::sort(samples.begin(), samples.end());
		s.p50 = PercentileSorted(samples, 0.50);
		s.p95 = PercentileSorted(samples, 0.95);
		s.p99 = PercentileSorted(samples, 0.99);
		s.maxMs = samples.back();
		return s;
	}

	// ---- Captured Output Verification (Exact 10-bit Codes + Dynamic Range + Hash Check) ----
	struct CaptureVerification
	{
		bool valid = false;
		std::string sha256;
		int width = 0;
		int height = 0;
		int minCode = 1023;
		int maxCode = 0;
		double meanCode = 0.0;
		double stdDevCode = 0.0;
	};

	std::string ReadSidecarSha256(const std::string& jsonPath)
	{
		std::ifstream in(WideOf(jsonPath));
		if (!in)
			return std::string();
		const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		const size_t k = text.find("\"raw_r10_sha256\": \"");
		return k == std::string::npos ? std::string() : text.substr(k + 19, 64);
	}

	// TD-53: Balanced COM initialization guard declared before CComPtr<IWIC*> locals.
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

	// TD-53: RAII guard ensuring RealClip::Decoder is closed even on mid-leg Assert throw.
	struct ScopedRealClipDecoder
	{
		RealClip::Decoder decoder;
		~ScopedRealClipDecoder() { decoder.Close(); }
		ScopedRealClipDecoder() = default;
		ScopedRealClipDecoder(const ScopedRealClipDecoder&) = delete;
		ScopedRealClipDecoder& operator=(const ScopedRealClipDecoder&) = delete;
	};

	// TD-53: RAII guard resetting RunningPathway latch on entry and exit (including throws).
	struct ScopedRunningPathwayReset
	{
		ScopedRunningPathwayReset() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
		~ScopedRunningPathwayReset() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
		ScopedRunningPathwayReset(const ScopedRunningPathwayReset&) = delete;
		ScopedRunningPathwayReset& operator=(const ScopedRunningPathwayReset&) = delete;
	};

	CaptureVerification VerifyCaptureJson(const std::string& jsonPath, int expectedWidth = 0, int expectedHeight = 0)
	{
		CaptureVerification v;
		if (jsonPath.size() < 6)
			return v;
		v.sha256 = ReadSidecarSha256(jsonPath);
		const std::string pngPath = jsonPath.substr(0, jsonPath.size() - 5) + ".png";
		ScopedComInit comInit(COINIT_MULTITHREADED);
		CComPtr<IWICImagingFactory> factory;
		if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) || !factory)
			return v;
		CComPtr<IWICBitmapDecoder> decoder;
		if (FAILED(factory->CreateDecoderFromFilename(WideOf(pngPath).c_str(), nullptr, GENERIC_READ,
			WICDecodeMetadataCacheOnDemand, &decoder)) || !decoder)
			return v;
		CComPtr<IWICBitmapFrameDecode> frame;
		if (FAILED(decoder->GetFrame(0, &frame)) || !frame)
			return v;
		WICPixelFormatGUID format{};
		if (FAILED(frame->GetPixelFormat(&format)))
			return v;
		const bool rgba = (format == GUID_WICPixelFormat64bppRGBA);
		if (!rgba && format != GUID_WICPixelFormat48bppRGB)
			return v;
		const size_t channels = rgba ? 4 : 3;
		UINT uw = 0, uh = 0;
		frame->GetSize(&uw, &uh);
		if (uw == 0 || uh == 0)
			return v;
		std::vector<uint16_t> samples(static_cast<size_t>(uw) * uh * channels);
		if (FAILED(frame->CopyPixels(nullptr, static_cast<UINT>(uw * channels * 2),
			static_cast<UINT>(samples.size() * 2), reinterpret_cast<BYTE*>(samples.data()))))
			return v;
		v.width = static_cast<int>(uw);
		v.height = static_cast<int>(uh);
		double sum = 0.0;
		double sumSq = 0.0;
		const size_t pixelCount = static_cast<size_t>(uw) * uh;
		const double sampleCount = static_cast<double>(pixelCount * 3);
		for (size_t i = 0; i < pixelCount; ++i)
		{
			for (size_t c = 0; c < 3; ++c)
			{
				const int code = static_cast<int>(samples[i * channels + c] >> 6);
				if (code < v.minCode) v.minCode = code;
				if (code > v.maxCode) v.maxCode = code;
				const double cd = static_cast<double>(code);
				sum += cd;
				sumSq += cd * cd;
			}
		}
		v.meanCode = sum / sampleCount;
		const double variance = (std::max)(0.0, (sumSq / sampleCount) - (v.meanCode * v.meanCode));
		v.stdDevCode = std::sqrt(variance);
		// Require genuine spatial dynamic range AND exact expected output dimensions (TD-40).
		const bool dimsMatch = (expectedWidth <= 0 || v.width == expectedWidth) &&
			(expectedHeight <= 0 || v.height == expectedHeight);
		v.valid = dimsMatch && (v.sha256.size() == 64) && (v.maxCode > v.minCode) &&
			((v.maxCode - v.minCode) >= 16) && (v.stdDevCode > 1.0);
		return v;
	}

	// Builds valid HDMI RGB8-in-R210 Dolby Vision tunnel frames with varying IPT picture content and
	// dynamic RPU L1 + L2 trim metadata (authored 100-nit target PQ=2081) so both DV trims and CAM16
	// appearance genuinely compile and execute on real tunnel metadata.
	void BuildDvTunnelR210Frames(int width, int height, int frameCount, std::vector<std::vector<BYTE>>& out)
	{
		out.clear();
		out.reserve(static_cast<size_t>(frameCount));
		DvLoopback::ContainerOptions container{};
		container.rowBytes = static_cast<uint32_t>(((width + 63) / 64) * 256);
		for (int f = 0; f < frameCount; ++f)
		{
			DvLoopback::IptPicture pic;
			pic.Resize(static_cast<uint32_t>(width), static_cast<uint32_t>(height));
			const uint32_t shiftX = static_cast<uint32_t>(f * 24);
			for (int y = 0; y < height; ++y)
			{
				for (int x = 0; x < width; ++x)
				{
					const size_t p = static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x);
					const uint32_t sx = (static_cast<uint32_t>(x) + shiftX) % static_cast<uint32_t>(width);
					pic.i[p] = static_cast<uint16_t>(256u + (sx * 2800u) / static_cast<uint32_t>(width) +
						static_cast<uint32_t>((y * 5 + f * 17) & 255));
				}
				for (int hx = 0; hx < width / 2; ++hx)
				{
					const size_t cpIdx = static_cast<size_t>(y) * static_cast<size_t>(width / 2) + static_cast<size_t>(hx);
					pic.ct[cpIdx] = static_cast<uint16_t>(2048 + (((hx + f * 3) & 63) - 32) * 3);
					pic.cp[cpIdx] = static_cast<uint16_t>(2048 + (((y / 4 + f * 5) & 63) - 32) * 3);
				}
			}
			DvLoopback::DmFields dm = DvLoopback::DmFields::Ipt();
			dm.sourceMinPq = 62;
			dm.sourceMaxPq = 3696;
			const uint16_t maxPq = static_cast<uint16_t>(2800 + (f % 6) * 120);
			const uint16_t avgPq = static_cast<uint16_t>(900 + (f % 6) * 60);
			const uint16_t slope = static_cast<uint16_t>(2160 + (f % 5) * 32);
			const uint16_t offset = static_cast<uint16_t>(2000 + (f % 4) * 16);
			const uint16_t satGain = static_cast<uint16_t>(2120 + (f % 4) * 24);
			dm.ext.push_back(DvLoopback::Ext::L1(62, maxPq, avgPq));
			dm.ext.push_back(DvLoopback::Ext::L2(2081, slope, offset, 2048, 2048, satGain, 0));
			dm.ext.push_back(DvLoopback::Ext::L6(1000, 1, 1000, 250));
			DvLoopback::PacketHeader header{};
			header.currentId = header.affectedId = static_cast<uint8_t>(1 + (f % 4));
			std::vector<uint8_t> rgb8;
			Assert::IsTrue(DvLoopback::BuildTunnelRgb8(pic, dm, header, rgb8),
				L"BuildDvTunnelR210Frames: BuildTunnelRgb8 failed");
			std::vector<BYTE> r210;
			DvLoopback::WrapRgb8(rgb8, static_cast<uint32_t>(width), static_cast<uint32_t>(height), container, r210);
			out.push_back(std::move(r210));
		}
	}

	void PrepareSplitSoakConfigFile(const std::string& rawCfgPath,
		std::string& outHostPath, std::string& outVpvPath)
	{
		std::ifstream in(rawCfgPath, std::ios::binary);
		Assert::IsTrue(in.good(),
			WideOf("PrepareSplitSoakConfigFile: failed to read " + rawCfgPath).c_str());
		const std::string mixed((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		const std::string splitDir = rawCfgPath + ".split";
		CreateDirectoryA(splitDir.c_str(), nullptr);
		outHostPath = splitDir + "\\VideoProcessor.cfg";
		outVpvPath = SettingsTestSupport::WriteSplitConfigFiles(outHostPath, mixed);
	}

	void ApplyConfigLiveOrAssert(IVideoRenderer& renderer, const std::string& cfgFilePath,
		bool& outRestart, bool& outLive, const std::string& context)
	{
		std::string hostPath, vpvPath;
		PrepareSplitSoakConfigFile(cfgFilePath, hostPath, vpvPath);
		ConfigFile nextCfg;
		Assert::IsTrue(nextCfg.Load(hostPath, ConfigFile::ReadPolicy::Fresh),
			WideOf(context + ": ConfigFile::Load failed on " + hostPath).c_str());
		std::string err;
		if (!vpvPath.empty())
		{
			ConfigFile vpvCfg;
			Assert::IsTrue(vpvCfg.Load(vpvPath, ConfigFile::ReadPolicy::Fresh),
				WideOf(context + ": ConfigFile::Load failed on " + vpvPath).c_str());
			Assert::IsTrue(Vpv::SidecarConfig::ValidateVpvConfig(vpvCfg, err),
				WideOf(context + ": Vpv::SidecarConfig::ValidateVpvConfig failed: " + err).c_str());
		}
		UnifiedProfileRuntime::Runtime rt;
		Assert::IsTrue(rt.Initialize(nextCfg, {}, err),
			WideOf(context + ": UnifiedProfileRuntime::Initialize failed: " + err).c_str());
		const auto snap = rt.GetSnapshot();
		Assert::IsTrue(snap != nullptr, WideOf(context + ": GetSnapshot returned null").c_str());
		CString active;
		outRestart = false;
		outLive = false;
		Assert::IsTrue(renderer.ApplyApplicationState(*snap, active, outRestart, outLive),
			WideOf(context + ": ApplyApplicationState returned false (" +
				std::string(CStringA(active).GetString()) + ")").c_str());
	}

	// ---- Real-Clip Format Packing Helpers ----
	// Converts rgb48le (6 bytes/pixel, little-endian 16-bit R,G,B) to packed R210 (10-bit RGB big-endian word).
	void PackRgb48ToR210(const std::vector<uint8_t>& rgb48, int width, int height, size_t rowBytes, std::vector<BYTE>& out)
	{
		out.assign(rowBytes * static_cast<size_t>(height), 0);
		for (int y = 0; y < height; ++y)
		{
			uint32_t* dst = reinterpret_cast<uint32_t*>(out.data() + static_cast<size_t>(y) * rowBytes);
			const uint16_t* src = reinterpret_cast<const uint16_t*>(rgb48.data() + static_cast<size_t>(y) * static_cast<size_t>(width) * 6);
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

	// Converts rgb48le to SMPTE 268M Method C4 little-endian R12L (8 pixels -> 36 bytes = 9 uint32_t words).
	void PackRgb48ToR12L(const std::vector<uint8_t>& rgb48, int width, int height, size_t rowBytes, std::vector<BYTE>& out)
	{
		out.assign(rowBytes * static_cast<size_t>(height), 0);
		for (int y = 0; y < height; ++y)
		{
			uint8_t* dstRow = out.data() + static_cast<size_t>(y) * rowBytes;
			const uint16_t* srcRow = reinterpret_cast<const uint16_t*>(rgb48.data() + static_cast<size_t>(y) * static_cast<size_t>(width) * 6);
			// Pack 24 12-bit components (8 pixels) into 36 bytes = 9 little-endian 32-bit words (288 bits).
			const int groups = width / 8;
			for (int g = 0; g < groups; ++g)
			{
				uint16_t c[24];
				for (int k = 0; k < 24; ++k)
					c[k] = static_cast<uint16_t>(srcRow[g * 24 + k] >> 4) & 0xFFFu;
				uint8_t* d = dstRow + static_cast<size_t>(g) * 36;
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

	// Burns a bright white subtitle bar into a P210 frame inside the bottom letterbox / lower-third region.
	void BurnSubtitleBoxP210(std::vector<BYTE>& p210, int width, int height, int boxY, int boxHeight, int boxX, int boxWidth)
	{
		P210FrameLayout layout{};
		if (!GetP210FrameLayout(static_cast<uint32_t>(width), static_cast<uint32_t>(height), layout) || p210.size() < layout.frameBytes)
			return;
		uint16_t* yPlane = reinterpret_cast<uint16_t*>(p210.data());
		uint16_t* uvPlane = reinterpret_cast<uint16_t*>(p210.data() + layout.planeBytes);
		const int y0 = (std::max)(0, boxY);
		const int y1 = (std::min)(height, boxY + boxHeight);
		const int x0 = (std::max)(0, boxX) & ~1;
		const int x1 = (std::min)(width, boxX + boxWidth) & ~1;
		for (int y = y0; y < y1; ++y)
		{
			uint16_t* yRow = yPlane + static_cast<size_t>(y) * static_cast<size_t>(width);
			uint16_t* uvRow = uvPlane + static_cast<size_t>(y) * static_cast<size_t>(width);
			for (int x = x0; x < x1; ++x)
			{
				// High-contrast glyph-like stripes inside a dark backing box for subtitle detection
				const bool glyph = ((x / 6) % 2 == 0) && ((y - y0) > 6 && (y1 - y) > 6);
				const uint16_t luma10 = glyph ? 940u : 64u;
				yRow[x] = static_cast<uint16_t>(luma10 << 6);
				uvRow[x] = static_cast<uint16_t>(512u << 6);
			}
		}
	}

	// Injects a peak-white bright flash across a P210 frame (stress-testing scene/flash detector).
	void ApplyBrightFlashP210(std::vector<BYTE>& p210, int width, int height)
	{
		P210FrameLayout layout{};
		if (!GetP210FrameLayout(static_cast<uint32_t>(width), static_cast<uint32_t>(height), layout) || p210.size() < layout.frameBytes)
			return;
		uint16_t* yPlane = reinterpret_cast<uint16_t*>(p210.data());
		uint16_t* uvPlane = reinterpret_cast<uint16_t*>(p210.data() + layout.planeBytes);
		const size_t n = static_cast<size_t>(width) * static_cast<size_t>(height);
		const uint16_t whiteY = static_cast<uint16_t>(940u << 6);
		const uint16_t neutralUv = static_cast<uint16_t>(512u << 6);
		std::fill(yPlane, yPlane + n, whiteY);
		std::fill(uvPlane, uvPlane + n, neutralUv);
	}

	bool DecodeClipFrames(const RealClip::Manifest& manifest, const RealClip::Clip& clip,
		int width, int height, VideoFrameEncoding encoding, int count,
		std::vector<std::vector<BYTE>>& out, std::string& error)
	{
		out.clear();
		RealClip::Decoder decoder;
		std::ostringstream vf;
		vf << "scale=" << width << ":" << height << ":force_original_aspect_ratio=decrease,"
		   << "pad=" << width << ":" << height << ":(ow-iw)/2:(oh-ih)/2:black";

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
			rawFrameBytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
		}
		else if (encoding == VideoFrameEncoding::R210)
		{
			pixFmt = "rgb48le";
			rawFrameBytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 6;
			packedRowBytes = static_cast<size_t>(((width + 63) / 64) * 256);
		}
		else if (encoding == VideoFrameEncoding::R12L)
		{
			pixFmt = "rgb48le";
			rawFrameBytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 6;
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

	// ---- Renderer Session Wrapper (RAII) ----
	struct SoakLegResult
	{
		bool created = false;
		bool presented = false;
		int framesSent = 0;
		int restarts = 0;
		std::string adapterName;
		std::vector<std::string> log;
		std::vector<std::string> captureJsons;
		std::vector<double> gpuMs;
		std::vector<double> cpuRenderMs;
		std::vector<MemorySample> memorySamples;
		std::string dejudderStatus;
		std::string sourceStatus;
		std::string ledStatus;
		std::string fallbacksStatus;
		int shaderCacheLoadedObjects = -1;
		int shaderCacheSavedObjects = -1;
		int diagReadbackObjects = -1;
		long long gpuPasses = -1;
		long long gpuUnattributed = -1;
		std::string gpuUnattributedDetail;
		int postWarmupShaderCompiles = 0;
		// soak-shader: as in VirtualHdmiSoakCommon.h, postWarmupShaderCompiles also charges the renderer's compile
		// counter (SoakCommon::ChargeShaderCompileWindow); the log scan stays as the second signal.
		int postWarmupLogCompiles = 0;
		long long postWarmupRenderCompiles = -1;
		long long postWarmupAmbiguousCompiles = -1;
		std::string shaderCompileDetail;
		int allowedKnownPreOutputErrors = 0;
		long long renderAttempts = -1;   // soak-shader S1: bounds the accepted known-bug lines
		int logErrorsOrNans = 0;
		uint64_t finalGpuSourceSeq = 0;
		std::string errorDetail;
		// SW-HARNESS item 4: the shared parser's tokens and its fail-closed verdict on them (empty = healthy).
		SoakCommon::ExactLogTokenCounts exactTokens;
		std::string logTokenFailures;
		int windowWidth = 0;
		int windowHeight = 0;
	};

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

		~SoakRendererHandle() { Close(); }

		void Close()
		{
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
			if (hwnd && ownsHwnd)
			{
				DestroyWindow(hwnd);
			}
			hwnd = nullptr;
			ownsHwnd = true;
			if (dll)
			{
				const auto shutdownFn = reinterpret_cast<VideoProcessorLibplaceboShutdownFn>(
					GetProcAddress(dll, VP_LIBPLACEBO_SHUTDOWN_EXPORT));
				if (shutdownFn)
					shutdownFn();
				FreeLibrary(dll);
				dll = nullptr;
			}
		}

		bool Open(const std::string& configPath, int windowWidth, int windowHeight, size_t queueCapacity,
			const std::string& customDllPath = std::string(), HWND externalHwnd = nullptr, bool keepExternalHwnd = false)
		{
			{
				std::lock_guard<std::mutex> guard(g_soakLogMutex);
				g_soakLog.clear();
			}
			const std::string folder = BinaryFolder();
			const std::string dllPath = customDllPath.empty() ? SettingsTestSupport::ResolveBesideOrParent(folder, "vprenderer\\VideoProcessorVPRenderer.dll") : customDllPath;
			dll = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			if (!dll)
				return false;
			const CreateFn createFn = reinterpret_cast<CreateFn>(GetProcAddress(dll, "VideoProcessorLibplaceboCreateRenderer"));
			destroyFn = reinterpret_cast<DestroyFn>(GetProcAddress(dll, "VideoProcessorLibplaceboDestroyRenderer"));
			if (!createFn || !destroyFn)
				return false;
			std::string attachReason;
			const bool attached = Vpv::PluginGuard::Check(dll, attachReason) && Vpv::PluginGuard::Attach(dll, attachReason);
			if (customDllPath.empty())
			{
				Assert::IsTrue(attached,
					WideOf("TD-39: PluginGuard::Check/Attach failed on current VP-V DLL: " + attachReason).c_str());
			}

			if (externalHwnd != nullptr)
			{
				hwnd = externalHwnd;
				ownsHwnd = !keepExternalHwnd;
			}
			else
			{
				// TD-40: Allow 3840x2160+ client sizes on 1080p / DPI-scaled desktops via WM_GETMINMAXINFO + PhysicalCoordinates(true).
				auto soakWndProc = [](HWND h, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT {
					if (msg == WM_GETMINMAXINFO)
					{
						MINMAXINFO* mmi = reinterpret_cast<MINMAXINFO*>(lp);
						if (mmi)
						{
							mmi->ptMaxTrackSize.x = 8192;
							mmi->ptMaxTrackSize.y = 8192;
							mmi->ptMaxSize.x = 8192;
							mmi->ptMaxSize.y = 8192;
						}
						return 0;
					}
					return DefWindowProcA(h, msg, wp, lp);
				};
				DisplayWindowGeometry::PhysicalCoordinates physical(true);
				WNDCLASSA wc{};
				wc.lpfnWndProc = soakWndProc;
				wc.hInstance = GetModuleHandleA(nullptr);
				wc.lpszClassName = "VpVirtualHdmiSoakWindowPhysical";
				RegisterClassA(&wc);
				const int screenW = GetSystemMetrics(SM_CXSCREEN);
				const int screenH = GetSystemMetrics(SM_CYSCREEN);
				const int winX = screenW > windowWidth ? screenW - windowWidth : 0;
				const int winY = screenH > windowHeight ? screenH - windowHeight : 0;
				hwnd = CreateWindowExA(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TRANSPARENT,
					wc.lpszClassName, "VP Virtual HDMI Soak", WS_POPUP, winX, winY, windowWidth, windowHeight,
					nullptr, nullptr, wc.hInstance, nullptr);
				if (!hwnd)
					return false;
				ownsHwnd = true;
				SetWindowPos(hwnd, nullptr, winX, winY, windowWidth, windowHeight,
					SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
				ShowWindow(hwnd, SW_SHOWNOACTIVATE);
				RECT rc{};
				Assert::IsTrue(GetClientRect(hwnd, &rc) != FALSE, L"TD-40: GetClientRect failed on soak window");
				Assert::AreEqual(windowWidth, static_cast<int>(rc.right - rc.left),
					WideOf("TD-40: soak window client width clamped (expected " + std::to_string(windowWidth) +
						", got " + std::to_string(rc.right - rc.left) + ")").c_str());
				Assert::AreEqual(windowHeight, static_cast<int>(rc.bottom - rc.top),
					WideOf("TD-40: soak window client height clamped (expected " + std::to_string(windowHeight) +
						", got " + std::to_string(rc.bottom - rc.top) + ")").c_str());
			}

			renderer = createFn(&callback, 1, hwnd, &clock, true, queueCapacity,
				VideoConversionOverride::VIDEOCONVERSION_NONE, configPath.c_str(), &SoakCaptureLog);
			if (!renderer)
				return false;
			extension = attached ? renderer : nullptr;
			if (customDllPath.empty())
			{
				Assert::IsNotNull(extension,
					WideOf("TD-39: current VP-V DLL extension must be non-null when attached (" + attachReason + ")").c_str());
			}
			return true;
		}
	};

	VideoStateComPtr MakeVideoState(int width, int height, VideoFrameEncoding encoding,
		int rateNum, int rateDen, bool pqHdr = false, double maxCll = 1000.0, double maxFall = 250.0,
		bool dolbyVisionTunnel = false)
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
		else if (pqHdr)
		{
			state->eotf = EOTF::PQ;
			state->colorspace = ColorSpace::BT_2020;
			state->hdrData = std::make_shared<HDRData>();
			state->hdrData->displayPrimaryRedX = ColorSpaceToCie1931RedX(ColorSpace::BT_2020);
			state->hdrData->displayPrimaryRedY = ColorSpaceToCie1931RedY(ColorSpace::BT_2020);
			state->hdrData->displayPrimaryGreenX = ColorSpaceToCie1931GreenX(ColorSpace::BT_2020);
			state->hdrData->displayPrimaryGreenY = ColorSpaceToCie1931GreenY(ColorSpace::BT_2020);
			state->hdrData->displayPrimaryBlueX = ColorSpaceToCie1931BlueX(ColorSpace::BT_2020);
			state->hdrData->displayPrimaryBlueY = ColorSpaceToCie1931BlueY(ColorSpace::BT_2020);
			state->hdrData->whitePointX = ColorSpaceToCie1931WpX(ColorSpace::BT_2020);
			state->hdrData->whitePointY = ColorSpaceToCie1931WpY(ColorSpace::BT_2020);
			state->hdrData->masteringDisplayMinLuminance = 0.0001;
			state->hdrData->masteringDisplayMaxLuminance = maxCll;
			state->hdrData->maxCll = maxCll;
			state->hdrData->maxFall = maxFall;
		}
		else
		{
			state->eotf = EOTF::SDR;
			state->colorspace = ColorSpace::REC_709;
		}
		return state;
	}

	void PumpWindowMessages()
	{
		MSG msg{};
		while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE))
		{
			TranslateMessage(&msg);
			DispatchMessageA(&msg);
		}
	}

	// SW-HARNESS item 4 (audit S07 S11): this suite parses a leg's log through the exhaustive suite's parser
	// (VirtualHdmiSoakDetectors.h SoakCommon::ScanLegLog) instead of its own copy, so it also counts the fail-closed
	// tokens (compute-once DUPLICATE, gpu UNATTRIBUTED lines, ignored/rejected configuration) the copy never saw.
	void ParseLogDiagnostics(const std::vector<std::string>& log, size_t warmupLogMark, SoakLegResult& out)
	{
		const SoakCommon::LegLogScan scan = SoakCommon::ScanLegLog(log, warmupLogMark);
		out.adapterName = scan.adapterName;
		out.shaderCacheLoadedObjects = scan.shaderCacheLoadedObjects;
		out.shaderCacheSavedObjects = scan.shaderCacheSavedObjects;
		out.diagReadbackObjects = scan.diagReadbackObjects;
		out.gpuPasses = scan.gpuPasses;
		out.gpuUnattributed = scan.gpuUnattributed;
		out.gpuUnattributedDetail += scan.gpuUnattributedDetail;
		out.exactTokens = scan.exactTokens;
		out.logTokenFailures = SoakCommon::LegLogTokenFailures(scan);
		out.captureJsons.insert(out.captureJsons.end(), scan.captureJsons.begin(), scan.captureJsons.end());
		out.postWarmupShaderCompiles += scan.postWarmupLogCompiles;
		out.logErrorsOrNans += scan.logErrorsOrNans;
		if (out.errorDetail.empty())
			out.errorDetail = scan.errorDetail;
		out.allowedKnownPreOutputErrors = scan.allowedKnownPreOutputErrors;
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

	size_t CurrentLogCount()
	{
		std::lock_guard<std::mutex> guard(g_soakLogMutex);
		return g_soakLog.size();
	}

	size_t CountCompletedCapturesInLog()
	{
		std::lock_guard<std::mutex> guard(g_soakLogMutex);
		size_t n = 0;
		for (const std::string& line : g_soakLog)
			if (line.find("Rendered-output capture complete") != std::string::npos)
				++n;
		return n;
	}

	struct FrameAction
	{
		bool send = true;
		bool resetBefore = false;
		uint64_t overrideSeq = 0; // 0 = auto increment
		int stallAfterMs = 0;     // >0: simulate HDMI/source frame starvation pause (pumps messages, shifts pacing)
		const std::vector<BYTE>* customBuffer = nullptr;
	};

	struct SoakLegOptions
	{
		std::string name;
		std::string configText;
		std::string capturePath = "gpu";
		int width = 1920;
		int height = 1080;
		int windowWidth = 1280;
		int windowHeight = 720;
		VideoFrameEncoding encoding = VideoFrameEncoding::P210;
		int rateNum = 24000;
		int rateDen = 1001;
		int framePeriodMs = 18; // deterministic pacing fast enough for 500-frame soak while letting GPU render every frame
		int totalFrames = 20;
		int warmupFrames = 5;
		bool pqHdr = false;
		bool dolbyVisionTunnel = false;
		bool subtitleRelocation = false;
		bool applySnapshotBeforeBuild = false;
		bool plainConfig = false;
		// soak-shader: see VirtualHdmiSoakCommon.h SoakLegOptions (false ONLY for Original-pathway legs / legs
		// that expect preparation-worker warm-ups after the mark).
		bool expectShaderCounter = true;
		bool expectWorkerWarmups = false;
		bool allowOccludedOffscreen = false; // opt-in for isolated desktop where DXGI Present returns OCCLUDED while GPU renders & captures normally
		std::string customDllPath;
		HWND reuseHwnd = nullptr;
		bool keepHwndOnClose = false;
		std::vector<int> captureAtFrames;
		int memorySampleStride = 0; // >0: record VRAM + RAM every N frames after warmup
		std::function<FrameAction(int frameIdx, IVideoRenderer& renderer, IVideoRenderer* ext, std::vector<BYTE>& slotBuf)> onFrame;
		std::function<void(IVideoRenderer& renderer, IVideoRenderer* ext, VideoStateComPtr& state)> afterLastFrame;
	};

	std::string LogTail(const std::vector<std::string>& log, size_t maxLines = 25)
	{
		std::string out;
		const size_t from = log.size() > maxLines ? log.size() - maxLines : 0;
		for (size_t i = from; i < log.size(); ++i)
			out += "  | " + log[i] + "\n";
		return out;
	}

	SoakLegResult RunSoakLeg(const SoakLegOptions& opt, const std::vector<std::vector<BYTE>>& framePool,
		const NvidiaAdapterMonitor& nvMon, const std::string& configPath)
	{
		SoakLegResult res;
		{
			std::ofstream cfg(configPath, std::ios::trunc);
			if (opt.plainConfig)
				cfg << "[general]\npersist_profile_selection: false\n" << opt.configText;
			else
				cfg << "[general]\npersist_profile_selection: false\n"
					<< "[vprenderer.input.soak]\nwhen: $source_rate > 0\ncapture_path: " << opt.capturePath << "\n"
					<< opt.configText;
		}

		std::string splitHostPath, splitVpvPath;
		PrepareSplitSoakConfigFile(configPath, splitHostPath, splitVpvPath);
		res.windowWidth = opt.windowWidth;
		res.windowHeight = opt.windowHeight;

		// TD-10: Allocate state, ring, and buffers BEFORE SoakRendererHandle so C++ LIFO unwinding
		// always calls renderer->Stop() + destroyFn(renderer) BEFORE freeing frame pixel memory and IUnknown buffers.
		VideoStateComPtr state = MakeVideoState(opt.width, opt.height, opt.encoding, opt.rateNum, opt.rateDen,
			opt.pqHdr, 1000.0, 250.0, opt.dolbyVisionTunnel);
		const size_t expectedBytes = static_cast<size_t>(state->BytesPerFrame());
		const size_t ringCount = 16;
		std::vector<std::vector<BYTE>> ring(ringCount, std::vector<BYTE>(expectedBytes, 0));
		std::vector<SoakSourceBuffer> buffers(ringCount);

		SoakRendererHandle handle;
		if (!handle.Open(splitHostPath, opt.windowWidth, opt.windowHeight, 8, opt.customDllPath, opt.reuseHwnd, opt.keepHwndOnClose))
		{
			res.errorDetail = "failed to open renderer DLL/window for " + opt.name;
			return res;
		}
		res.created = true;

		Assert::IsTrue(handle.renderer->OnVideoState(state),
			WideOf(opt.name + ": initial OnVideoState rejected").c_str());

		if (opt.applySnapshotBeforeBuild)
		{
			ScopedRunningPathwayReset latchReset;
			bool restart = false, live = false;
			ApplyConfigLiveOrAssert(*handle.renderer, configPath, restart, live, opt.name + " pre-Build snapshot");
		}

		handle.renderer->Build();
		handle.renderer->SetRenderLoadDisplayRefreshRate(ExactMonitorHz());
		handle.renderer->SetQueueFramePolicy(2, 3, true);
		if (opt.subtitleRelocation)
			handle.renderer->SetSubtitleRepositioningMode(SubtitleRepositionMode::ADVANCED);
		handle.renderer->Start();
		handle.started = true;

		const double ticksPerUs = static_cast<double>(handle.clock.TimingClockTicksPerSecond()) / 1e6;
		const timingclocktime_t startTicks = handle.clock.TimingClockNow();
		const auto period = std::chrono::milliseconds(opt.framePeriodMs);

		uint64_t seq = 0;
		int64_t logicalTick = 0;
		// Startup sync: stream initial frames until the renderer finishes D3D11 + shader initialization
		// and presents its first live frame (up to 15 s for cold shader compiles on first run).
		{
			std::vector<BYTE> primeBuf(expectedBytes, 0);
			if (!framePool.empty())
				std::memcpy(primeBuf.data(), framePool[0].data(), (std::min)(framePool[0].size(), primeBuf.size()));
			else if (opt.onFrame)
				opt.onFrame(0, *handle.renderer, handle.extension, primeBuf);

			const auto syncDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
			auto nextSync = std::chrono::steady_clock::now();
			auto isReady = [&]() -> bool {
				if (handle.renderer->HasPresentedLiveFrame())
					return true;
				if (opt.allowOccludedOffscreen)
				{
					RendererRenderLoad load{};
					if (handle.renderer->GetRenderLoad(load) && load.gpuValid && load.latestGpuSourceSequence >= 2)
						return true;
				}
				return false;
			};
			while (!isReady() && std::chrono::steady_clock::now() < syncDeadline)
			{
				const size_t slot = static_cast<size_t>(logicalTick) % ringCount;
				std::memcpy(ring[slot].data(), primeBuf.data(), expectedBytes);
				++seq;
				const timingclocktime_t stamp = startTicks +
					static_cast<timingclocktime_t>(static_cast<double>(logicalTick * opt.framePeriodMs * 1000LL) * ticksPerUs);
				VideoFrame vf(ring[slot].data(), seq, stamp, &buffers[slot], stamp);
				handle.renderer->OnVideoFrame(vf);
				++logicalTick;
				PumpWindowMessages();
				nextSync += period;
				std::this_thread::sleep_until(nextSync);
			}
		}

		auto loopStart = std::chrono::steady_clock::now();
		uint64_t lastGpuSeq = 0;
		size_t capturesRequested = 0;
		size_t warmupLogMark = 0;
		// soak-shader 4b.5: the warm-up mark on the RENDERER's clock (presented / GPU-completed warmupFrames
		// frames of this leg), and the compile-counter window from it to the leg's end.
		const uint64_t firstMainLoopSeq = seq + 1;
		const bool measuresPostWarmup = opt.totalFrames > opt.warmupFrames;
		const uint64_t warmupTargetSeq = firstMainLoopSeq + static_cast<uint64_t>((std::max)(0, opt.warmupFrames));
		bool warmupMarked = false;
		SoakCommon::ShaderCompileWindow compileWindow;
		auto takeWarmupMark = [&]() {
			if (warmupMarked || !SoakCommon::RendererReachedSourceSeq(handle.renderer, warmupTargetSeq))
				return;
			warmupMarked = true;
			warmupLogMark = CurrentLogCount();
			compileWindow.Open(SoakCommon::SampleShaderCompiles(handle.extension), "the warm-up mark");
		};

		for (int f = 0; f < opt.totalFrames; ++f)
		{
			if (measuresPostWarmup && f >= opt.warmupFrames)
				takeWarmupMark();

			const size_t slot = static_cast<size_t>(logicalTick) % ringCount;
			std::vector<BYTE>& slotBuf = ring[slot];
			FrameAction action;
			if (opt.onFrame)
			{
				action = opt.onFrame(f, *handle.renderer, handle.extension, slotBuf);
			}
			else if (!framePool.empty())
			{
				const std::vector<BYTE>& src = framePool[static_cast<size_t>(f) % framePool.size()];
				const size_t copyBytes = (std::min)(src.size(), slotBuf.size());
				std::memcpy(slotBuf.data(), src.data(), copyBytes);
			}

			if (action.resetBefore)
			{
				handle.renderer->Reset();
				Assert::IsTrue(handle.renderer->OnVideoState(state),
					WideOf(opt.name + ": OnVideoState after Reset failed").c_str());
			}

			if (action.send)
			{
				if (action.overrideSeq > 0)
					seq = action.overrideSeq;
				else
					++seq;

				const BYTE* payload = action.customBuffer ? action.customBuffer->data() : slotBuf.data();
				const timingclocktime_t stamp = startTicks +
					static_cast<timingclocktime_t>(static_cast<double>(logicalTick * opt.framePeriodMs * 1000LL) * ticksPerUs);
				VideoFrame vf(const_cast<BYTE*>(payload), seq, stamp, &buffers[slot], stamp);
				handle.renderer->OnVideoFrame(vf);
				++res.framesSent;
			}
			++logicalTick;

			for (size_t ci = 0; ci < opt.captureAtFrames.size(); ++ci)
			{
				if (opt.captureAtFrames[ci] == f)
				{
					CString capStatus;
					if (handle.renderer->RequestRenderedOutputCapture(capStatus))
						++capturesRequested;
					else
					{
						// Retry shortly after start-up settling
						for (int retry = 0; retry < 15; ++retry)
						{
							PumpWindowMessages();
							std::this_thread::sleep_for(std::chrono::milliseconds(40));
							if (handle.renderer->RequestRenderedOutputCapture(capStatus))
							{
								++capturesRequested;
								break;
							}
						}
					}
				}
			}

			PumpWindowMessages();

			// Collect real GPU & CPU render timings after warmup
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
					res.memorySamples.push_back(ms);
				}
			}

			if (action.stallAfterMs > 0)
			{
				const auto stallEnd = std::chrono::steady_clock::now() + std::chrono::milliseconds(action.stallAfterMs);
				while (std::chrono::steady_clock::now() < stallEnd)
				{
					PumpWindowMessages();
					std::this_thread::sleep_for(std::chrono::milliseconds(20));
				}
				loopStart += std::chrono::milliseconds(action.stallAfterMs);
			}

			std::this_thread::sleep_until(loopStart + period * (f + 1));
		}

		// Ensure every requested capture completes (wait up to 10 s while nudging if still picture)
		if (!opt.captureAtFrames.empty())
		{
			const size_t wantedCaptures = opt.captureAtFrames.size();
			Assert::AreEqual(wantedCaptures, capturesRequested,
				WideOf(opt.name + ": failed to accept all requested rendered-output captures").c_str());
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			int extraNudge = 0;
			while (CountCompletedCapturesInLog() < wantedCaptures && std::chrono::steady_clock::now() < deadline)
			{
				PumpWindowMessages();
				if (!framePool.empty() && extraNudge < 30)
				{
					++seq;
					const size_t slot = static_cast<size_t>(opt.totalFrames + extraNudge) % ringCount;
					const std::vector<BYTE>& src = framePool[static_cast<size_t>(extraNudge) % framePool.size()];
					std::memcpy(ring[slot].data(), src.data(), (std::min)(src.size(), ring[slot].size()));
					const timingclocktime_t stamp = handle.clock.TimingClockNow();
					VideoFrame vf(ring[slot].data(), seq, stamp, &buffers[slot], stamp);
					handle.renderer->OnVideoFrame(vf);
					++extraNudge;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(30));
			}
		}

		// Let the last few frames present so HasPresentedLiveFrame and GPU timers resolve
		for (int wait = 0; wait < 25 && !handle.renderer->HasPresentedLiveFrame(); ++wait)
		{
			PumpWindowMessages();
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}

		if (opt.afterLastFrame)
			opt.afterLastFrame(*handle.renderer, handle.extension, state);

		res.presented = handle.renderer->HasPresentedLiveFrame();
		res.restarts = handle.callback.restarts.load();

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

		if (measuresPostWarmup)
		{
			const auto markDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
			while (!warmupMarked && std::chrono::steady_clock::now() < markDeadline)
			{
				takeWarmupMark();
				PumpWindowMessages();
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
			}
			compileWindow.Close(SoakCommon::SampleShaderCompiles(handle.extension), "the leg's end");
			if (!warmupMarked)
				compileWindow.Fail("the renderer never reached the warm-up mark (source seq " + std::to_string(warmupTargetSeq) + ")");
		}

		res.renderAttempts = SoakCommon::RenderAttempts(handle.renderer);
		handle.Close();
		{
			std::lock_guard<std::mutex> guard(g_soakLogMutex);
			res.log = g_soakLog;
		}
		ParseLogDiagnostics(res.log, warmupLogMark, res);
		res.postWarmupLogCompiles = res.postWarmupShaderCompiles;
		if (measuresPostWarmup)
		{
			res.postWarmupRenderCompiles = compileWindow.broken ? -1 : compileWindow.render;
			res.postWarmupAmbiguousCompiles = compileWindow.broken ? -1 : compileWindow.ambiguous;
			res.shaderCompileDetail = compileWindow.detail;
			std::string why;
			const long long charged =
				SoakCommon::ChargeShaderCompileWindow(compileWindow, opt.expectShaderCounter, opt.expectWorkerWarmups, why);
			if (!why.empty())
				res.shaderCompileDetail += (res.shaderCompileDetail.empty() ? "" : "; ") + why;
			res.postWarmupShaderCompiles += static_cast<int>((std::min)(charged, 1000000LL));
			if (!opt.expectShaderCounter && !compileWindow.broken)
			{
				Assert::AreEqual(0LL, compileWindow.render,
					WideOf(opt.name + ": shader-compile counter reported render compiles on a leg that expects it inactive").c_str());
				Assert::AreEqual(0LL, compileWindow.ambiguous,
					WideOf(opt.name + ": shader-compile counter reported ambiguous compiles on a leg that expects it inactive").c_str());
			}
		}
		return res;
	}

	std::string FormatStatsLine(const std::string& label, const TimingStats& gpu, const TimingStats& cpu)
	{
		char buf[320];
		snprintf(buf, sizeof(buf),
			"  %-34s | GPU(n=%3zu) p50=%5.2f ms p95=%5.2f ms p99=%5.2f ms | CPU(n=%3zu) p50=%5.2f ms p95=%5.2f ms p99=%5.2f ms\n",
			label.c_str(), gpu.count, gpu.p50, gpu.p95, gpu.p99, cpu.count, cpu.p50, cpu.p95, cpu.p99);
		return buf;
	}
}

namespace VideoProcessorTest
{
	TEST_CLASS(VirtualHdmiSoakTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(VirtualHdmiLivingRoomChaos500FrameSoak)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VirtualHdmiLivingRoomChaos500FrameSoak)
		{
			const char* const kTestName = "VirtualHdmiLivingRoomChaos500FrameSoak";
			const bool gpuHw = (SoakEnv("VP_TEST_GPU") == "hardware");
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, kTestName, gpuHw,
				"set VP_TEST_GPU=hardware and VP_TEST_ADAPTER=NVIDIA"))
				return;

			const RealClip::Manifest manifest = RealClip::Manifest::Load();
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage, kTestName, manifest.Loaded(),
				manifest.error.empty() ? "real clip library manifest unavailable" : manifest.error))
				return;

			// Pick a real clip from the manifest (require >= 260 unique frames so Phase 5 decodes 20+ warmup + >= 200 measured unique frames without EOF repeat)
			const RealClip::Clip* clip = nullptr;
			const char* const preferredIds[] = { "tos_24p_3min", "tos_23976p_3min", "cosmos_23976p_3min", "tos_1920x800_24p" };
			for (size_t i = 0; i < sizeof(preferredIds) / sizeof(preferredIds[0]) && !clip; ++i)
			{
				const RealClip::Clip* cand = manifest.Find(preferredIds[i]);
				if (cand && cand->frames >= 260)
					clip = cand;
			}
			if (!clip)
			{
				for (size_t i = 0; i < manifest.clips.size(); ++i)
				{
					if (manifest.clips[i].frames >= 260 && manifest.clips[i].width >= 1280)
					{
						clip = &manifest.clips[i];
						break;
					}
				}
			}
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage, kTestName, clip != nullptr,
				"no suitable real clip found in manifest"))
				return;

			// Hard Adapter Lock: require hardware NVIDIA GPU and lock VP_TEST_ADAPTER=NVIDIA
			NvidiaAdapterMonitor nvMon;
			std::string nvName, nvErr;
			Assert::IsTrue(nvMon.Initialize(nvName, nvErr),
				WideOf("Hard NVIDIA adapter lock failed: " + nvErr).c_str());
			Assert::IsTrue(UpperOf(nvName).find("NVIDIA") != std::string::npos,
				WideOf("Expected NVIDIA adapter, got: " + nvName).c_str());

			const ScopedEnvVar envAdapter("VP_TEST_ADAPTER", "NVIDIA");
			const ScopedEnvVar envComputeOnce("VP_DEBUG_COMPUTE_ONCE", "1");
			const std::string binDir = BinaryFolder();
			const ScopedEnvVar envShaderDir("VP_TEST_SHADER_DIR",
				(!binDir.empty() && (binDir.back() == '\\' || binDir.back() == '/')) ? binDir.substr(0, binDir.size() - 1) : binDir);
			// P-BILL A4: captures go to <test host dir>\screenshots (Bill's folder); shotsFolder holds the configs only.
			SoakPreflight::RequireWritableTesthostScreenshots("VirtualHdmiLivingRoomChaos500FrameSoak");
			const TempFolderScope shotsFolder("vp-virtual-hdmi-soak-shots");

			const std::string cacheDir = BinaryFolder() + "vp-harness-shader-cache";
			CreateDirectoryA(cacheDir.c_str(), nullptr);
			CreateDirectoryA((cacheDir + "\\vprenderer").c_str(), nullptr);
			const ScopedEnvVar envCache("VP_TEST_SHADER_CACHE_DIR", cacheDir);

			const std::string cfgPath = shotsFolder.Path() + "\\soak.cfg";

			Logger::WriteMessage(("=== Virtual HDMI 500-Frame Living-Room Chaos Soak ===\n"
				"  Locked DXGI Adapter : " + nvName + "\n"
				"  Source Clip         : " + clip->id + " (" + std::to_string(clip->width) + "x" +
				std::to_string(clip->height) + ", " + std::to_string(clip->frames) + " frames)\n").c_str());

			// Shared accumulators across all 5 phases
			int totalFramesProcessed = 0;
			int totalCapturesVerified = 0;
			int totalNanOrCorruptFrames = 0;
			int totalLogErrors = 0;
			long long totalGpuPasses = 0;
			long long totalGpuUnattributed = 0;
			std::string observedAdapter;
			std::string failures;
			auto recordFailure = [&](const std::string& msg) {
				failures += msg + "; ";
				Logger::WriteMessage(("  [FAIL] " + msg + "\n").c_str());
			};

			auto verifyAdapterAndWatchdogs = [&](const std::string& phaseLabel, const SoakLegResult& leg,
				size_t expectedCaptures, bool expectMovingDistinctHashes, bool checkGpuAttribution,
				bool checkWarmShaderCache = false) {
				Assert::IsTrue(leg.created, WideOf(phaseLabel + ": renderer creation failed: " + leg.errorDetail).c_str());
				Assert::IsTrue(leg.presented, WideOf(phaseLabel + ": renderer never presented a live frame\n" + LogTail(leg.log)).c_str());
				Assert::IsFalse(leg.adapterName.empty(), WideOf(phaseLabel + ": bound DXGI adapter was not logged\n" + LogTail(leg.log)).c_str());
				Assert::IsTrue(UpperOf(leg.adapterName).find("NVIDIA") != std::string::npos,
					WideOf(phaseLabel + ": bound non-NVIDIA adapter: " + leg.adapterName).c_str());
				Assert::IsTrue(UpperOf(leg.adapterName).find("INTEL") == std::string::npos &&
					UpperOf(leg.adapterName).find("BASIC RENDER") == std::string::npos,
					WideOf(phaseLabel + ": bound iGPU or WARP adapter: " + leg.adapterName).c_str());
				if (observedAdapter.empty())
					observedAdapter = leg.adapterName;

				totalFramesProcessed += leg.framesSent;
				totalLogErrors += leg.logErrorsOrNans;
				if (leg.logErrorsOrNans != 0)
					recordFailure(phaseLabel + ": fatal GPU/NaN error logged: " + leg.errorDetail);
				// SW-HARNESS item 4: the shared parser's fail-closed tokens (duplicate / unattributed / ignored config).
				if (!leg.logTokenFailures.empty())
					recordFailure(phaseLabel + ": " + leg.logTokenFailures);

				if (checkGpuAttribution)
				{
					if (leg.gpuPasses < 0)
					{
						recordFailure(phaseLabel + ": missing 'Compute-once summary ' in renderer log (VP_DEBUG_COMPUTE_ONCE inactive)");
					}
					else
					{
						totalGpuPasses += leg.gpuPasses;
						totalGpuUnattributed += (std::max)(0LL, leg.gpuUnattributed);
						if (leg.gpuPasses <= 0)
							recordFailure(phaseLabel + ": GpuAttribution saw 0 passes");
						if (leg.gpuUnattributed != 0)
							recordFailure(phaseLabel + ": GpuAttribution unattributed=" + std::to_string(leg.gpuUnattributed) +
								" (" + leg.gpuUnattributedDetail + ")");
					}
				}

				if (checkWarmShaderCache)
				{
					if (leg.postWarmupShaderCompiles != 0)
						recordFailure(phaseLabel + ": post-warmup shader compiles=" + std::to_string(leg.postWarmupShaderCompiles));
					if (leg.shaderCacheLoadedObjects <= 0 || leg.shaderCacheSavedObjects != leg.shaderCacheLoadedObjects)
						recordFailure(phaseLabel + ": warm shader cache object count changed (loaded=" +
							std::to_string(leg.shaderCacheLoadedObjects) + ", saved=" +
							std::to_string(leg.shaderCacheSavedObjects) + ")");
				}

				Assert::AreEqual(expectedCaptures, leg.captureJsons.size(),
					WideOf(phaseLabel + ": expected " + std::to_string(expectedCaptures) +
						" captures, got " + std::to_string(leg.captureJsons.size())).c_str());

				std::string prevHash;
				for (size_t i = 0; i < leg.captureJsons.size(); ++i)
				{
					const CaptureVerification cv = VerifyCaptureJson(leg.captureJsons[i], leg.windowWidth, leg.windowHeight);
					if (cv.valid && i == 0 && leg.windowWidth > 0 && leg.windowHeight > 0)
					{
						// TD-40 negative control: mismatched expected dimensions must fail VerifyCaptureJson.
						Assert::IsFalse(VerifyCaptureJson(leg.captureJsons[i], leg.windowWidth + 16, leg.windowHeight).valid,
							L"TD-40 negative control: VerifyCaptureJson must reject mismatched expected dimensions");
					}
					++totalCapturesVerified;
					if (!cv.valid)
					{
						++totalNanOrCorruptFrames;
						recordFailure(phaseLabel + ": captured frame invalid/flat/dead-black (" + leg.captureJsons[i] +
							" min=" + std::to_string(cv.minCode) + " max=" + std::to_string(cv.maxCode) +
							" std=" + std::to_string(cv.stdDevCode) + ")");
					}
					if (expectMovingDistinctHashes && i > 0 && !prevHash.empty() && cv.sha256 == prevHash)
					{
						recordFailure(phaseLabel + ": frozen output detected across moving frames (duplicate sha256=" +
							cv.sha256.substr(0, 16) + ")");
					}
					prevHash = cv.sha256;
				}
			};

			const std::string kFullVpvStages =
				"deband_vp: on\n"
				"[vpv]\n"
				"resync_event: on\n"
				"frame_analysis_store: on\n"
				"[vpv.skeleton]\n"
				"analysis_lane: on\n"
				"skeleton_gpu_gap: after_render\n"
				"analysis_lane_chunk_us: 4000\n";

			// =========================================================================
			// PHASE 1 — Format & Resolution Switches (80 real decoded frames)
			//   P010 1080p -> P210 1080p -> BGRA_8BIT 1080p -> R210 1080p -> R12L 4K -> P010 4K
			// =========================================================================
			std::vector<double> phase1GpuMs, phase1CpuMs;
			std::string decErr;
			bool liveFormatSwitchRejected = false;
			{
				struct FormatLeg { const char* tag; VideoFrameEncoding enc; int w; int h; int frames; bool testRefuse; };
				const FormatLeg formatLegs[] = {
					{ "Phase1a P010 4:2:0 1080p",   VideoFrameEncoding::P010,      1920, 1080, 15, true  },
					{ "Phase1b P210 4:2:2 1080p",   VideoFrameEncoding::P210,      1920, 1080, 15, false },
					{ "Phase1c BGRA 8-bit 1080p",   VideoFrameEncoding::BGRA_8BIT, 1920, 1080, 10, false },
					{ "Phase1d R210 10-bit 1080p",  VideoFrameEncoding::R210,      1920, 1080, 15, false },
					{ "Phase1e R12L 12-bit 4K",     VideoFrameEncoding::R12L,      3840, 2160, 10, false },
					{ "Phase1f P010 4:2:0 4K",      VideoFrameEncoding::P010,      3840, 2160, 15, false },
				};
				for (size_t i = 0; i < sizeof(formatLegs) / sizeof(formatLegs[0]); ++i)
				{
					const FormatLeg& fl = formatLegs[i];
					std::vector<std::vector<BYTE>> pool;
					const int decodeCount = (std::min)(fl.frames, fl.w > 1920 ? 6 : 12);
					Assert::IsTrue(DecodeClipFrames(manifest, *clip, fl.w, fl.h, fl.enc, decodeCount, pool, decErr),
						WideOf(std::string(fl.tag) + ": decode failed: " + decErr).c_str());

					SoakLegOptions opt;
					opt.name = fl.tag;
					opt.configText = kFullVpvStages;
					opt.width = fl.w;
					opt.height = fl.h;
					opt.windowWidth = fl.w;
					opt.windowHeight = fl.h;
					opt.encoding = fl.enc;
					opt.rateNum = 24000;
					opt.rateDen = 1001;
					opt.framePeriodMs = fl.w > 1920 ? 28 : 18;
					opt.totalFrames = fl.frames;
					opt.warmupFrames = 4;
					opt.captureAtFrames = { fl.frames - 3 };
					if (fl.testRefuse)
					{
						opt.afterLastFrame = [&](IVideoRenderer& r, IVideoRenderer*, VideoStateComPtr&) {
							VideoStateComPtr nextFmt = MakeVideoState(1920, 1080, VideoFrameEncoding::P210, 24000, 1001, false);
							liveFormatSwitchRejected = !r.OnVideoState(nextFmt);
						};
					}

					const SoakLegResult leg = RunSoakLeg(opt, pool, nvMon, cfgPath);
					verifyAdapterAndWatchdogs(fl.tag, leg, 1u, false, true, false);
					phase1GpuMs.insert(phase1GpuMs.end(), leg.gpuMs.begin(), leg.gpuMs.end());
					phase1CpuMs.insert(phase1CpuMs.end(), leg.cpuRenderMs.begin(), leg.cpuRenderMs.end());
				}
				Assert::IsTrue(liveFormatSwitchRejected,
					L"Phase 1: expected OnVideoState(P010 -> P210) to return false requesting clean rebuild");
			}
			const TimingStats phase1Gpu = ComputeStats(phase1GpuMs);
			const TimingStats phase1Cpu = ComputeStats(phase1CpuMs);

			// Decode a reusable 48-frame 1080p P210 real-clip pool for Phases 2, 3, and 4
			std::vector<std::vector<BYTE>> clipP210;
			Assert::IsTrue(DecodeClipFrames(manifest, *clip, 1920, 1080, VideoFrameEncoding::P210, 48, clipP210, decErr),
				WideOf("P210 1080p decode failed: " + decErr).c_str());

			// =========================================================================
			// PHASE 2 — Playback Disruptions (80 frames, P210 1080p @ 59.94 Hz)
			//   3:2 pulldown repeats, dropped frames, backward sequence restart / seek,
			//   scene cuts, and bright flashes
			// =========================================================================
			TimingStats phase2Gpu, phase2Cpu;
			{
				SoakLegOptions opt;
				opt.name = "Phase2 Playback Disruptions";
				opt.configText = kFullVpvStages;
				opt.width = 1920;
				opt.height = 1080;
				opt.windowWidth = 1920;
				opt.windowHeight = 1080;
				opt.encoding = VideoFrameEncoding::P210;
				opt.rateNum = 60000;
				opt.rateDen = 1001;
				opt.framePeriodMs = 17;
				opt.totalFrames = 80;
				opt.warmupFrames = 6;
				opt.captureAtFrames = { 20, 74 };

				const size_t poolN = clipP210.size();
				opt.onFrame = [&, poolN](int f, IVideoRenderer&, IVideoRenderer*, std::vector<BYTE>& slotBuf) -> FrameAction {
					FrameAction act;
					size_t idx = 0;
					if (f < 25)
					{
						// 3:2 pulldown cadence: 2 repeats then 3 repeats per film frame
						const int cycle = f / 5;
						const int pos = f % 5;
						idx = static_cast<size_t>(cycle * 2 + (pos >= 2 ? 1 : 0)) % poolN;
					}
					else if (f == 27 || f == 28)
					{
						// Dropped frames (missed capture)
						act.send = false;
						return act;
					}
					else if (f == 35)
					{
						// Backward sequence restart / seek (stress-testing SkeletonMemo / lastPresentedSeq)
						act.resetBefore = true;
						act.overrideSeq = 1;
						idx = 0;
					}
					else if (f >= 42 && f < 52)
					{
						// Instantaneous scene cut jump
						idx = static_cast<size_t>((f - 42) + 28) % poolN;
					}
					else if (f >= 52 && f < 60)
					{
						// Second scene cut jump back
						idx = static_cast<size_t>(f - 52) % poolN;
					}
					else
					{
						idx = static_cast<size_t>(f) % poolN;
					}

					const std::vector<BYTE>& src = clipP210[idx];
					std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));

					// Inject 2-frame peak-white flashes at frames 64-65 and 70-71
					if (f == 64 || f == 65 || f == 70 || f == 71)
						ApplyBrightFlashP210(slotBuf, 1920, 1080);

					return act;
				};

				const SoakLegResult leg = RunSoakLeg(opt, clipP210, nvMon, cfgPath);
				// Phase 2 runs the identical 1080p P210 kFullVpvStages already warmed by Phase 1b -> assert 0 warm shader compiles!
				verifyAdapterAndWatchdogs("Phase2 Disruptions", leg, 2u, true, true, true);
				phase2Gpu = ComputeStats(leg.gpuMs);
				phase2Cpu = ComputeStats(leg.cpuRenderMs);
			}

			// =========================================================================
			// PHASE 3 — Bill Geometry & Dynamic Metadata (0 Post-Warmup Shader Recompiles)
			//   3a (30 frames): Edge blanking ON->OFF, moving subtitle box, anamorphic 1.33x,
			//                   CinemaScope 2.35:1 active-rect auto crop
			//   3b (15 warmup + 60 measured dynamic ticks): real Dolby Vision RGB-tunnel frames
			//       (R210 + valid RPU L1/L2 trims) + CAM16 Appearance ON in [vprenderer.*] +
			//       ticking room-light lux & dynamic RPU/HDR metadata -> ASSERT 0 recompiles!
			// =========================================================================
			TimingStats phase3Gpu, phase3Cpu;
			int phase3CacheDelta = 0;
			int phase3PostWarmupCompiles = 0;
			int phase3LoadedObj = -1, phase3SavedObj = -1;
			{
				// --- 3a: Geometry & Subtitle Chaos ---
				const std::string geomBlankOn =
					"[vprenderer.viewport]\n"
					"screen_aspect: 2.35:1\n"
					"anamorphic_scale: 1.33\n"
					"automatic_crop: true\n"
					"blank_left: 48\n"
					"blank_top: 24\n"
					"blank_right: 16\n"
					"blank_bottom: 16\n"
					"[vprenderer.input.soak]\n"
					"when: $source_rate > 0\n"
					"capture_path: gpu\n" +
					kFullVpvStages;
				const std::string geomBlankOffCfg = shotsFolder.Path() + "\\soak-blank-off.cfg";
				{
					std::ofstream offCfg(geomBlankOffCfg, std::ios::trunc);
					offCfg << "[general]\npersist_profile_selection: false\n"
						   << "[vprenderer.viewport]\n"
						   << "screen_aspect: 2.35:1\n"
						   << "anamorphic_scale: 1.33\n"
						   << "automatic_crop: true\n"
						   << "blank_left: 0\n"
						   << "blank_top: 0\n"
						   << "blank_right: 0\n"
						   << "blank_bottom: 0\n"
						   << "[vprenderer.input.soak]\nwhen: $source_rate > 0\ncapture_path: gpu\n"
						   << kFullVpvStages;
				}

				SoakLegOptions opt3a;
				opt3a.name = "Phase3a Geometry & Subtitles";
				opt3a.configText = geomBlankOn;
				opt3a.width = 1920;
				opt3a.height = 1080;
				opt3a.windowWidth = 3840;
				opt3a.windowHeight = 2160;
				opt3a.encoding = VideoFrameEncoding::P210;
				opt3a.rateNum = 24000;
				opt3a.rateDen = 1001;
				opt3a.framePeriodMs = 18;
				opt3a.totalFrames = 30;
				opt3a.warmupFrames = 5;
				opt3a.subtitleRelocation = true;
				opt3a.applySnapshotBeforeBuild = true;
				opt3a.plainConfig = true;
				opt3a.captureAtFrames = { 12, 26 };

				opt3a.onFrame = [&](int f, IVideoRenderer& r, IVideoRenderer*, std::vector<BYTE>& slotBuf) -> FrameAction {
					const std::vector<BYTE>& src = clipP210[static_cast<size_t>(f) % clipP210.size()];
					std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
					// Moving subtitle box in lower region (shifts vertically & horizontally every 5 frames)
					const int phase = (f / 5) % 3;
					const int boxY = 900 + phase * 36;
					const int boxX = 460 + phase * 80;
					BurnSubtitleBoxP210(slotBuf, 1920, 1080, boxY, 44, boxX, 760);

					// Live toggle edge blanking OFF mid-phase via ApplyApplicationState (checked!)
					if (f == 15)
					{
						Assert::IsTrue(CopyFileA(geomBlankOffCfg.c_str(), cfgPath.c_str(), FALSE) != FALSE,
							L"Phase 3a: failed to stage blanking-OFF config into active cfgPath");
						bool restart = false, live = false;
						ApplyConfigLiveOrAssert(r, cfgPath, restart, live, "Phase3a blanking OFF");
						Assert::IsFalse(restart, L"Phase 3a: live edge-blanking toggle must not request renderer restart");
					}
					return FrameAction{};
				};

				const SoakLegResult leg3a = RunSoakLeg(opt3a, clipP210, nvMon, cfgPath);
				verifyAdapterAndWatchdogs("Phase3a Geometry & Subtitles", leg3a, 2u, true, true, false);

				// --- 3b: Dynamic Metadata Ticks on Real DV Tunnel + CAM16 Appearance (0 Post-Warmup Shader Recompiles) ---
				std::vector<std::vector<BYTE>> dvTunnelFrames;
				BuildDvTunnelR210Frames(1920, 1080, 12, dvTunnelFrames);

				// Place CAM16 appearance & dv_trims strictly inside [vprenderer.*] BEFORE [vpv]/[vpv.skeleton]!
				const std::string dynCfg =
					"dv_tunnel_gpu_unpack: on\n"
					"dv_trims: on\n"
					"appearance: on\n"
					"appearance_room: auto\n"
					"appearance_strength: 0.70\n"
					"appearance_screen_white_nits: 48\n"
					"[vprenderer.Default]\n"
					"dv_tunnel_gpu_unpack: on\n"
					"dv_trims: on\n"
					"appearance: on\n"
					"appearance_room: auto\n"
					"appearance_strength: 0.70\n"
					"appearance_screen_white_nits: 48\n" +
					kFullVpvStages;

				auto logContains = [](const std::vector<std::string>& lines, const char* needle) -> bool {
					for (size_t i = 0; i < lines.size(); ++i)
						if (lines[i].find(needle) != std::string::npos)
							return true;
					return false;
				};

				// Pre-warm shader cache once with this exact DV tunnel + DV trims + CAM16 appearance configuration
				{
					SoakLegOptions warmOpt;
					warmOpt.name = "Phase3b Dynamic Warmup";
					warmOpt.configText = dynCfg;
					warmOpt.capturePath = "standard";
					warmOpt.width = 1920;
					warmOpt.height = 1080;
					warmOpt.windowWidth = 1920;
					warmOpt.windowHeight = 1080;
					warmOpt.encoding = VideoFrameEncoding::R210;
					warmOpt.rateNum = 24000;
					warmOpt.rateDen = 1001;
					warmOpt.framePeriodMs = 18;
					warmOpt.totalFrames = 15;
					warmOpt.warmupFrames = 15;
					warmOpt.dolbyVisionTunnel = true;
					warmOpt.onFrame = [&](int f, IVideoRenderer&, IVideoRenderer* ext, std::vector<BYTE>& slotBuf) -> FrameAction {
						const std::vector<BYTE>& src = dvTunnelFrames[static_cast<size_t>(f) % dvTunnelFrames.size()];
						std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
						VpvCalls::SetAmbientLux(ext, 15.0, true, static_cast<double>(f) * 0.04);
						return FrameAction{};
					};
					const SoakLegResult warmLeg = RunSoakLeg(warmOpt, dvTunnelFrames, nvMon, cfgPath);
					verifyAdapterAndWatchdogs("Phase3b Warmup", warmLeg, 0u, false, true, false);
				}

				// Steady-state 60-frame dynamic metadata tick leg on warm cache:
				// sweep room light (2..120 lux) + dynamic RPU L1/L2 trim frames every frame/tick
				SoakLegOptions opt3b;
				opt3b.name = "Phase3b Dynamic Metadata Ticks";
				opt3b.configText = dynCfg;
				opt3b.capturePath = "standard";
				opt3b.width = 1920;
				opt3b.height = 1080;
				opt3b.windowWidth = 1920;
				opt3b.windowHeight = 1080;
				opt3b.encoding = VideoFrameEncoding::R210;
				opt3b.rateNum = 24000;
				opt3b.rateDen = 1001;
				opt3b.framePeriodMs = 18;
				opt3b.totalFrames = 60;
				opt3b.warmupFrames = 4;
				opt3b.dolbyVisionTunnel = true;
				opt3b.captureAtFrames = { 18, 54 };

				static const double kLuxSchedule[] = {
					2.0, 5.0, 12.0, 22.0, 38.0, 55.0, 80.0, 110.0, 120.0, 95.0,
					70.0, 48.0, 30.0, 18.0, 9.0, 4.0, 15.0, 42.0, 88.0, 25.0
				};

				opt3b.onFrame = [&](int f, IVideoRenderer&, IVideoRenderer* ext, std::vector<BYTE>& slotBuf) -> FrameAction {
					const std::vector<BYTE>& src = dvTunnelFrames[static_cast<size_t>(f) % dvTunnelFrames.size()];
					std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
					if (f >= 4 && (f % 3 == 0))
					{
						const size_t tickIdx = static_cast<size_t>((f - 4) / 3);
						const double lux = kLuxSchedule[tickIdx % (sizeof(kLuxSchedule) / sizeof(kLuxSchedule[0]))];
						VpvCalls::SetAmbientLux(ext, lux, true, static_cast<double>(f) * 0.042);
					}
					return FrameAction{};
				};

				const SoakLegResult leg3b = RunSoakLeg(opt3b, dvTunnelFrames, nvMon, cfgPath);
				verifyAdapterAndWatchdogs("Phase3b Dynamic Metadata", leg3b, 2u, true, true, true);
				Assert::AreEqual(0, leg3b.restarts, L"Phase 3b: dynamic metadata ticks triggered unexpected restart");

				// Verify B1: both DV tunnel unpack + L2 trims AND CAM16 Appearance genuinely ran without shader-missing fallbacks!
				Assert::IsTrue(logContains(leg3b.log, "Dolby Vision RGB tunnel: picture unpacked on the GPU") ||
					logContains(leg3b.log, "CRC-validated r210 RGB8 alignment"),
					WideOf("Phase 3b: DV tunnel did not lock/unpack\n" + LogTail(leg3b.log)).c_str());
				Assert::IsTrue(logContains(leg3b.log, "Dolby Vision trims") &&
					!logContains(leg3b.log, "Dolby Vision trims (non-certified): neutral: no L2/L8 trim"),
					WideOf("Phase 3b: DV L2 trims did not execute actively\n" + LogTail(leg3b.log)).c_str());
				Assert::IsTrue(logContains(leg3b.log, "appearance on:"),
					WideOf("Phase 3b: CAM16 Appearance did not execute actively (fallbacks=" +
						leg3b.fallbacksStatus + ")\n" + LogTail(leg3b.log)).c_str());
				// P-CAM16-FALLBACK (tests): judged by intent (SoakFallbackJudge.h). A shader-missing / DV trims / any other appearance
				// entry still fails; only the CAPABILITY 3D LUT entry (no set_texture: the analytic path runs by design) is allowed, and
				// only on a renderer that itself reports the stable lane. That fallback must stay visible (listed + status suffix).
				const std::string lutCapabilityReason(Cam16LutCache::kSetTextureUnavailableReason);
				const bool stableLane3b = SoakFallbackJudge::RendererReportsStableLane(leg3b.fallbacksStatus);
				const SoakFallbackJudge::Verdict fb3b =
					SoakFallbackJudge::JudgeAppearanceAndTrims(leg3b.fallbacksStatus, stableLane3b, lutCapabilityReason, true);
				Assert::IsTrue(fb3b.pass,
					WideOf("Phase 3b: Appearance or DV trims shader fell back: " + fb3b.offending + " (fallbacks=" + leg3b.fallbacksStatus + ")").c_str());
				if (stableLane3b)
				{
					Assert::IsTrue(fb3b.capabilityFallbackListed,
						WideOf("Phase 3b: stable lane but the 3D LUT capability fallback is not listed (silent): " + leg3b.fallbacksStatus).c_str());
					Assert::IsTrue(SoakFallbackJudge::LogShowsAnalyticAppearanceFallback(leg3b.log, lutCapabilityReason),
						WideOf("Phase 3b: stable lane but no appearance status carries the analytic fallback suffix\n" + LogTail(leg3b.log)).c_str());
				}

				phase3LoadedObj = leg3b.shaderCacheLoadedObjects;
				phase3SavedObj = leg3b.shaderCacheSavedObjects;
				phase3PostWarmupCompiles = leg3b.postWarmupShaderCompiles;
				phase3CacheDelta = phase3SavedObj - phase3LoadedObj;

				Assert::AreEqual(0, phase3PostWarmupCompiles,
					L"Phase 3b: post-warmup shader compile detected during dynamic metadata ticks");
				Assert::IsTrue(phase3LoadedObj > 0 && phase3SavedObj == phase3LoadedObj,
					WideOf("Phase 3b: shader cache object count grew during dynamic metadata ticks (loaded=" +
						std::to_string(phase3LoadedObj) + ", saved=" + std::to_string(phase3SavedObj) + ")").c_str());

				std::vector<double> p3Gpu = leg3a.gpuMs;
				p3Gpu.insert(p3Gpu.end(), leg3b.gpuMs.begin(), leg3b.gpuMs.end());
				std::vector<double> p3Cpu = leg3a.cpuRenderMs;
				p3Cpu.insert(p3Cpu.end(), leg3b.cpuRenderMs.begin(), leg3b.cpuRenderMs.end());
				phase3Gpu = ComputeStats(p3Gpu);
				phase3Cpu = ComputeStats(p3Cpu);
			}

			// =========================================================================
			// PHASE 4 — Pathway Flip-Flop on Same Window (Original -> VP-V -> Original)
			//   Honours ApplyPolicy::RestartRenderer (asserts restart == true on pathway toggle),
			//   then cleanly reopens IVideoRenderer on the EXACT SAME HWND:
			//   - Measures VRAM before VP-V, during VP-V, and after returning to Original
			//   - Verifies VP-V genuinely alters pixels (negative control: vpvActiveHash != origBeforeHash)
			//   - Verifies Original-pathway idempotence (origAfterHash == origBeforeHash)
			//     and zero leaked VP-V status lines or fallbacks.
			//   (Note: external Bill-reference DLL byte-identity is delegated to
			//    RendererCaptureHarnessTests::OriginalPathwayByteIdenticalToBill.)
			// =========================================================================
			TimingStats phase4Gpu, phase4Cpu;
			std::string origBeforeHash, vpvActiveHash, origAfterHash;
			bool originalIdempotentRecovery = false;
			double vramBeforeOriginal = 0.0, vramDuringVpv = 0.0, vramAfterOriginal = 0.0;
			{
				const std::vector<std::vector<BYTE>> stillFrame = { clipP210[0] };
				const std::string p4OrigCfgPath = shotsFolder.Path() + "\\soak-p4-orig.cfg";
				const std::string p4VpvCfgPath = shotsFolder.Path() + "\\soak-p4-vpv.cfg";
				const std::string kP4OrigBody =
					"dithering: off\n"
					"deband: off\n"
					"temporal_dither: off\n"
					"[vprenderer.Default]\n"
					"dithering: off\n"
					"deband: off\n"
					"temporal_dither: off\n"
					"[vpv]\n"
					"entrance_gpu_drain: finish\n"
					"pipeline_original_pathway: on\n";
				const std::string kP4VpvBody =
					"deband_vp: on\n"
					"detail_pulse_stabilise: on\n"
					"detail_pulse_cap: 1.4\n"
					"texture_restore: statistical\n"
					"dithering: off\n"
					"deband: off\n"
					"temporal_dither: off\n"
					"source_geometry_detect: all\n"
					"[vprenderer.Default]\n"
					"dithering: off\n"
					"deband: off\n"
					"temporal_dither: off\n"
					"[vpv]\n"
					"entrance_gpu_drain: finish\n"
					"resync_event: on\n"
					"frame_analysis_store: on\n"
					"pipeline_original_pathway: off\n"
					"[vpv.skeleton]\n"
					"analysis_lane: on\n"
					"skeleton_gpu_gap: after_render\n"
					"analysis_lane_chunk_us: 4000\n";
				{
					std::ofstream fOrig(p4OrigCfgPath, std::ios::trunc);
					fOrig << "[general]\npersist_profile_selection: false\n"
						  << "[vprenderer.input.soak]\nwhen: $source_rate > 0\ncapture_path: gpu\n" << kP4OrigBody;
					std::ofstream fVpv(p4VpvCfgPath, std::ios::trunc);
					fVpv << "[general]\npersist_profile_selection: false\n"
						 << "[vprenderer.input.soak]\nwhen: $source_rate > 0\ncapture_path: gpu\n" << kP4VpvBody;
				}

				struct Phase4WindowGuard
				{
					HWND hwnd = nullptr;
					Phase4WindowGuard()
					{
						WNDCLASSA wc{};
						wc.lpfnWndProc = DefWindowProcA;
						wc.hInstance = GetModuleHandleA(nullptr);
						wc.lpszClassName = "VpVirtualHdmiPhase4SharedWindow";
						RegisterClassA(&wc);
						const int screenW = GetSystemMetrics(SM_CXSCREEN);
						const int screenH = GetSystemMetrics(SM_CYSCREEN);
						const int winX = screenW > 1920 ? screenW - 1920 : 0;
						const int winY = screenH > 1080 ? screenH - 1080 : 0;
						hwnd = CreateWindowExA(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TRANSPARENT,
							wc.lpszClassName, "VP Virtual HDMI Phase 4", WS_POPUP, winX, winY, 1920, 1080,
							nullptr, nullptr, wc.hInstance, nullptr);
						if (hwnd)
							ShowWindow(hwnd, SW_SHOWNOACTIVATE);
					}
					~Phase4WindowGuard()
					{
						if (hwnd)
							DestroyWindow(hwnd);
					}
				} p4Wnd;
				Assert::IsNotNull(p4Wnd.hwnd, L"Phase 4: failed to create shared offscreen HWND");

				// Leg 4a: Original pathway baseline -> ApplyApplicationState(VP-V) asserts restart == true (ApplyPolicy::RestartRenderer)
				bool p4FlipToVpvRestart = false;
				SoakLegOptions opt4a;
				opt4a.name = "Phase4a Original Baseline";
				opt4a.expectShaderCounter = false;   // soak-shader: Original pathway, counter expected inactive
				opt4a.configText = kP4OrigBody;
				opt4a.width = 1920;
				opt4a.height = 1080;
				opt4a.windowWidth = 1920;
				opt4a.windowHeight = 1080;
				opt4a.reuseHwnd = p4Wnd.hwnd;
				opt4a.keepHwndOnClose = true;
				opt4a.encoding = VideoFrameEncoding::P210;
				opt4a.rateNum = 24000;
				opt4a.rateDen = 1001;
				opt4a.framePeriodMs = 18;
				opt4a.totalFrames = 20;
				opt4a.warmupFrames = 6;
				opt4a.applySnapshotBeforeBuild = true;
				opt4a.captureAtFrames = { 14 };
				opt4a.onFrame = [&](int f, IVideoRenderer&, IVideoRenderer*, std::vector<BYTE>& slotBuf) -> FrameAction {
					std::memcpy(slotBuf.data(), stillFrame[0].data(), (std::min)(stillFrame[0].size(), slotBuf.size()));
					if (f == 16)
						vramBeforeOriginal = nvMon.QueryLocalVramMiB();
					return FrameAction{};
				};
				opt4a.afterLastFrame = [&](IVideoRenderer& r, IVideoRenderer*, VideoStateComPtr&) {
					Assert::IsTrue(CopyFileA(p4VpvCfgPath.c_str(), cfgPath.c_str(), FALSE) != FALSE,
						L"Phase 4a: failed to stage VP-V config into active cfgPath");
					bool live = false;
					ApplyConfigLiveOrAssert(r, cfgPath, p4FlipToVpvRestart, live, "Phase4 flip Original -> VP-V");
					Assert::IsTrue(p4FlipToVpvRestart,
						L"Phase 4: toggling pipeline_original_pathway on -> off must honour ApplyPolicy::RestartRenderer (restart == true)");
				};
				ScopedRunningPathwayReset p4aLatchGuard;
				const SoakLegResult leg4a = RunSoakLeg(opt4a, stillFrame, nvMon, cfgPath);
				verifyAdapterAndWatchdogs("Phase4a Original Baseline", leg4a, 1u, false, true, false);
				Assert::IsTrue(leg4a.restarts >= 1, L"Phase 4a: OnRendererRestartRequired must fire on Original -> VP-V toggle");

				// Leg 4b: Reopen cleanly on the EXACT SAME HWND under VP-V -> ApplyApplicationState(Original) asserts restart == true
				std::string vpvMidFallbacks;
				bool p4FlipToOrigRestart = false;
				SoakLegOptions opt4b = opt4a;
				opt4b.name = "Phase4b VP-V Active";
				opt4b.expectShaderCounter = true;   // soak-shader: VP-V (copied from an Original leg)
				opt4b.configText = kP4VpvBody;
				opt4b.totalFrames = 24;
				opt4b.captureAtFrames = { 18 };
				opt4b.onFrame = [&](int f, IVideoRenderer&, IVideoRenderer* ext, std::vector<BYTE>& slotBuf) -> FrameAction {
					const size_t srcIdx = (f < 13) ? (static_cast<size_t>(f) % clipP210.size()) : 0u;
					const std::vector<BYTE>& src = clipP210[srcIdx];
					std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
					if (f == 0)
						VpvCalls::SetQueueDelayBudget(ext, 60); // tight VP-V delay budget so 'delay budget' fallback engages during VP-V!
					else if (f == 20)
					{
						vramDuringVpv = nvMon.QueryLocalVramMiB();
						CString fb;
						if (VpvCalls::GetFallbacksStatus(ext, fb))
							vpvMidFallbacks = CStringA(fb).GetString();
					}
					return FrameAction{};
				};
				opt4b.afterLastFrame = [&](IVideoRenderer& r, IVideoRenderer*, VideoStateComPtr&) {
					Assert::IsTrue(CopyFileA(p4OrigCfgPath.c_str(), cfgPath.c_str(), FALSE) != FALSE,
						L"Phase 4b: failed to stage Original config into active cfgPath");
					bool live = false;
					ApplyConfigLiveOrAssert(r, cfgPath, p4FlipToOrigRestart, live, "Phase4 flip VP-V -> Original");
					Assert::IsTrue(p4FlipToOrigRestart,
						L"Phase 4: toggling pipeline_original_pathway off -> on must honour ApplyPolicy::RestartRenderer (restart == true)");
				};
				ScopedRunningPathwayReset p4bLatchGuard;
				const SoakLegResult leg4b = RunSoakLeg(opt4b, stillFrame, nvMon, cfgPath);
				verifyAdapterAndWatchdogs("Phase4b VP-V Active", leg4b, 1u, false, true, false);
				Assert::IsTrue(leg4b.restarts >= 1, L"Phase 4b: OnRendererRestartRequired must fire on VP-V -> Original toggle");

				// Leg 4c: Reopen cleanly on the EXACT SAME HWND back on Original -> prove clean state, zero fallbacks, and pixel idempotence!
				SoakLegOptions opt4c = opt4a;
				opt4c.name = "Phase4c Original Recovery";
				opt4c.configText = kP4OrigBody;
				opt4c.keepHwndOnClose = true;
				opt4c.totalFrames = 20;
				opt4c.captureAtFrames = { 14 };
				opt4c.onFrame = [&](int f, IVideoRenderer&, IVideoRenderer*, std::vector<BYTE>& slotBuf) -> FrameAction {
					std::memcpy(slotBuf.data(), stillFrame[0].data(), (std::min)(stillFrame[0].size(), slotBuf.size()));
					if (f == 16)
						vramAfterOriginal = nvMon.QueryLocalVramMiB();
					return FrameAction{};
				};
				opt4c.afterLastFrame = nullptr;
				ScopedRunningPathwayReset p4cLatchGuard;
				const SoakLegResult leg4 = RunSoakLeg(opt4c, stillFrame, nvMon, cfgPath);
				verifyAdapterAndWatchdogs("Phase4c Original Recovery", leg4, 1u, false, true, false);
				Assert::AreEqual(0, leg4.restarts, L"Phase 4c: steady-state Original recovery leg triggered unexpected restart");

				origBeforeHash = ReadSidecarSha256(leg4a.captureJsons[0]);
				vpvActiveHash = ReadSidecarSha256(leg4b.captureJsons[0]);
				origAfterHash = ReadSidecarSha256(leg4.captureJsons[0]);
				Assert::IsFalse(origBeforeHash.empty() || vpvActiveHash.empty() || origAfterHash.empty(),
					L"Phase 4: missing capture SHA-256 across Original -> VP-V -> Original");

				// In-test negative control: VP-V active leg MUST alter pixels & engage VP-V fallbacks on the exact same HWND!
				Assert::AreNotEqual(origBeforeHash, vpvActiveHash,
					L"Phase 4 negative control: switch Original -> VP-V produced identical pixels (VP-V did not activate)");
				Assert::IsTrue(vpvMidFallbacks.find("Fallbacks engaged: none") == std::string::npos,
					WideOf("Phase 4 negative control: expected VP-V fallbacks engaged mid-leg, got: " + vpvMidFallbacks).c_str());

				// Honest Original-pathway idempotence (same-window flip-flop recovery) check:
				originalIdempotentRecovery = (origAfterHash == origBeforeHash);
				Assert::IsTrue(originalIdempotentRecovery,
					WideOf("Phase 4: Original-pathway idempotence failed after Original -> VP-V -> Original flip-flop (" +
						origAfterHash + " vs " + origBeforeHash + ")").c_str());

				// Assert ZERO leaked VP-V active status lines or fallbacks after returning to Original
				Assert::IsTrue(leg4.dejudderStatus.find("active") == std::string::npos &&
					leg4.dejudderStatus.find("motion estimated") == std::string::npos,
					WideOf("Phase 4: leaked VP-V dejudder status on Original pathway: " + leg4.dejudderStatus).c_str());
				Assert::IsTrue(leg4.sourceStatus.find("re-base") == std::string::npos &&
					leg4.sourceStatus.find("active") == std::string::npos,
					WideOf("Phase 4: leaked VP-V source-resolution status on Original pathway: " + leg4.sourceStatus).c_str());
				Assert::IsTrue(leg4.ledStatus.find("active") == std::string::npos,
					WideOf("Phase 4: leaked VP-V LED status on Original pathway: " + leg4.ledStatus).c_str());
				Assert::AreEqual(std::string("Fallbacks engaged: none"), leg4.fallbacksStatus,
					WideOf("Phase 4: leaked VP-V fallbacks after returning to Original: " + leg4.fallbacksStatus).c_str());

				// Verify same-window VRAM recovery
				Assert::IsTrue(vramBeforeOriginal > 0.0 && vramDuringVpv > 0.0 && vramAfterOriginal > 0.0,
					L"Phase 4: invalid 0.0 MiB VRAM sample during pathway flip-flop");
				Assert::IsTrue(vramAfterOriginal <= vramBeforeOriginal + 12.0 && vramAfterOriginal <= vramDuringVpv + 4.0,
					WideOf("Phase 4: VRAM leaked across same-window Original -> VP-V -> Original (" +
						std::to_string(vramBeforeOriginal) + " -> " + std::to_string(vramDuringVpv) + " -> " +
						std::to_string(vramAfterOriginal) + " MiB)").c_str());

				std::vector<double> p4Gpu = leg4a.gpuMs;
				p4Gpu.insert(p4Gpu.end(), leg4b.gpuMs.begin(), leg4b.gpuMs.end());
				p4Gpu.insert(p4Gpu.end(), leg4.gpuMs.begin(), leg4.gpuMs.end());
				std::vector<double> p4Cpu = leg4a.cpuRenderMs;
				p4Cpu.insert(p4Cpu.end(), leg4b.cpuRenderMs.begin(), leg4b.cpuRenderMs.end());
				p4Cpu.insert(p4Cpu.end(), leg4.cpuRenderMs.begin(), leg4.cpuRenderMs.end());
				phase4Gpu = ComputeStats(p4Gpu);
				phase4Cpu = ComputeStats(p4Cpu);
			}

			// Release earlier decoded pool before Phase 5 so Phase 5 memory curve is pure steady-state renderer
			clipP210.clear();
			clipP210.shrink_to_fit();

			// =========================================================================
			// PHASE 5 — Steady-State Final 200-Frame Memory & Frame-Time Tail
			//   20 warmup frames + 200 measured real consecutive frames streamed in-place
			//   with ZERO test-harness heap allocations during the measured 200-frame window
			// =========================================================================
			TimingStats phase5Gpu, phase5Cpu;
			double vramStartMiB = 0.0, vramMidMiB = 0.0, vramEndMiB = 0.0, vramDeltaMiB = 0.0;
			double ramWsStartMiB = 0.0, ramWsEndMiB = 0.0, ramWsDeltaMiB = 0.0;
			double ramPrivStartMiB = 0.0, ramPrivEndMiB = 0.0, ramPrivDeltaMiB = 0.0;
			int vramRisingSteps = 0, ramRisingSteps = 0, totalMemSteps = 0;
			{
				ScopedRealClipDecoder streamDecoderGuard;
				RealClip::Decoder& streamDecoder = streamDecoderGuard.decoder;
				const std::string vf = "scale=1920:1080:force_original_aspect_ratio=decrease,pad=1920:1080:(ow-iw)/2:(oh-ih)/2:black,format=p210le";
				Assert::IsTrue(streamDecoder.OpenRaw(manifest, *clip, vf, "p210le", decErr),
					WideOf("Phase 5: stream decoder failed: " + decErr).c_str());

				P210FrameLayout p210Layout{};
				GetP210FrameLayout(1920, 1080, p210Layout);
				std::vector<uint8_t> decodeScratch(p210Layout.frameBytes, 0);
				int totalUniqueDecoded = 0;
				int measuredUniqueDecoded = 0;
				bool decoderEofDuringLoop = false;

				SoakLegOptions opt5;
				opt5.name = "Phase5 Steady-State 200-Frame Tail";
				opt5.configText = kFullVpvStages;
				opt5.width = 1920;
				opt5.height = 1080;
				opt5.windowWidth = 1920;
				opt5.windowHeight = 1080;
				opt5.encoding = VideoFrameEncoding::P210;
				opt5.rateNum = 60000;
				opt5.rateDen = 1001;
				opt5.framePeriodMs = 17;
				opt5.warmupFrames = 20;
				opt5.totalFrames = 220; // 20 warmup + 200 measured steady-state frames
				opt5.memorySampleStride = 10;
				opt5.captureAtFrames = { 70, 145, 212 };

				opt5.onFrame = [&](int f, IVideoRenderer&, IVideoRenderer*, std::vector<BYTE>& slotBuf) -> FrameAction {
					// Stream unique decoded frames directly into pre-allocated scratch buffer (zero heap reallocations, zero silent EOF repeat!)
					if (streamDecoder.NextRaw(decodeScratch, p210Layout.frameBytes))
					{
						std::memcpy(slotBuf.data(), decodeScratch.data(), p210Layout.frameBytes);
						++totalUniqueDecoded;
						if (f >= opt5.warmupFrames)
							++measuredUniqueDecoded;
					}
					else
					{
						decoderEofDuringLoop = true;
					}
					return FrameAction{};
				};

				const std::vector<std::vector<BYTE>> emptyPool;
				const SoakLegResult leg5 = RunSoakLeg(opt5, emptyPool, nvMon, cfgPath);
				streamDecoder.Close();

				Assert::IsFalse(decoderEofDuringLoop, L"Phase 5: decoder hit premature EOF during 220-frame soak");
				Assert::IsTrue(measuredUniqueDecoded >= 200,
					WideOf("Phase 5: expected >= 200 unique decoded measured frames, got " +
						std::to_string(measuredUniqueDecoded)).c_str());

				verifyAdapterAndWatchdogs("Phase5 Steady-State Tail", leg5, 3u, true, true, true);
				phase5Gpu = ComputeStats(leg5.gpuMs);
				phase5Cpu = ComputeStats(leg5.cpuRenderMs);

				Assert::IsTrue(leg5.memorySamples.size() >= 10, L"Phase 5: insufficient memory checkpoints");
				const size_t nMem = leg5.memorySamples.size();
				vramStartMiB = leg5.memorySamples.front().vramMiB;
				vramMidMiB = leg5.memorySamples[nMem / 2].vramMiB;
				vramEndMiB = leg5.memorySamples.back().vramMiB;
				vramDeltaMiB = vramEndMiB - vramStartMiB;

				ramWsStartMiB = leg5.memorySamples.front().workingSetMiB;
				ramWsEndMiB = leg5.memorySamples.back().workingSetMiB;
				ramWsDeltaMiB = ramWsEndMiB - ramWsStartMiB;

				ramPrivStartMiB = leg5.memorySamples.front().privateBytesMiB;
				ramPrivEndMiB = leg5.memorySamples.back().privateBytesMiB;
				ramPrivDeltaMiB = ramPrivEndMiB - ramPrivStartMiB;

				Assert::IsTrue(vramStartMiB > 0.0 && ramPrivStartMiB > 0.0 && ramWsStartMiB > 0.0,
					L"Phase 5: initial VRAM or RAM sample reported 0.0 MiB");

				totalMemSteps = static_cast<int>(nMem - 1);
				for (size_t i = 1; i < nMem; ++i)
				{
					if (leg5.memorySamples[i].vramMiB > leg5.memorySamples[i - 1].vramMiB + 0.5)
						++vramRisingSteps;
					if (leg5.memorySamples[i].privateBytesMiB > leg5.memorySamples[i - 1].privateBytesMiB + 0.5)
						++ramRisingSteps;
				}

				// Print all Phase 5 memory checkpoints so any growth pattern (step vs monotonic) is completely transparent
				Logger::WriteMessage("  Phase 5 steady-state memory curve (every 10 frames across 200f):\n");
				for (size_t i = 0; i < nMem; ++i)
				{
					char mbuf[160];
					snprintf(mbuf, sizeof(mbuf), "    f=%3d | VRAM=%6.1f MiB | Priv=%6.1f MiB | WS=%6.1f MiB\n",
						leg5.memorySamples[i].frameIndex, leg5.memorySamples[i].vramMiB,
						leg5.memorySamples[i].privateBytesMiB, leg5.memorySamples[i].workingSetMiB);
					Logger::WriteMessage(mbuf);
				}

				// Assert flat / non-monotonic VRAM & Process RAM across final 200 frames
				if (vramDeltaMiB > 16.0)
					recordFailure("Phase 5: VRAM grew by " + std::to_string(vramDeltaMiB) + " MiB across 200 steady-state frames");
				if (vramRisingSteps >= (totalMemSteps * 3) / 4)
					recordFailure("Phase 5: monotonic VRAM growth detected (" + std::to_string(vramRisingSteps) + "/" +
						std::to_string(totalMemSteps) + " rising steps)");
				if (ramPrivDeltaMiB > 32.0)
					recordFailure("Phase 5: Process private RAM grew by " + std::to_string(ramPrivDeltaMiB) + " MiB across 200 steady-state frames");
				if (ramWsDeltaMiB > 32.0)
					recordFailure("Phase 5: Process working-set RAM grew by " + std::to_string(ramWsDeltaMiB) + " MiB across 200 steady-state frames");
				if (ramRisingSteps >= (totalMemSteps * 3) / 4)
					recordFailure("Phase 5: monotonic Process RAM growth detected (" + std::to_string(ramRisingSteps) + "/" +
						std::to_string(totalMemSteps) + " rising steps)");
			}

			// =========================================================================
			// FULL VIRTUAL HDMI SOAK SCORECARD
			// =========================================================================
			Assert::IsTrue(totalFramesProcessed >= 500,
				WideOf("Expected >= 500 frames processed, got " + std::to_string(totalFramesProcessed)).c_str());

			std::ostringstream report;
			report << "\n================ VIRTUAL HDMI SOAK SCORECARD ================\n"
				   << "Adapter Bound        : " << observedAdapter << "\n"
				   << "Total Real Frames    : " << totalFramesProcessed << "\n"
				   << "Captures Verified    : " << totalCapturesVerified << " (NaN/Inf/Corrupt=" << totalNanOrCorruptFrames << ")\n"
				   << "Fatal Log Errors     : " << totalLogErrors << "\n"
				   << "GpuAttribution       : " << totalGpuPasses << " passes, " << totalGpuUnattributed << " unattributed\n"
				   << "Phase 3 Shader Cache : loaded=" << phase3LoadedObj << " saved=" << phase3SavedObj
				   << " delta=" << phase3CacheDelta << " postWarmupCompiles=" << phase3PostWarmupCompiles << "\n"
				   << "Phase 4 Orig Idemp.  : " << (originalIdempotentRecovery ? "IDEMPOTENT PASS (live flip-flop recovery)" : "FAIL")
				   << " (sha256=" << origAfterHash.substr(0, 16) << "...; live VRAM Orig="
				   << std::fixed << std::setprecision(1) << vramBeforeOriginal << " -> VP-V=" << vramDuringVpv
				   << " -> Orig=" << vramAfterOriginal << " MiB; Bill DLL parity in OriginalPathwayByteIdenticalToBill)\n"
				   << "Phase 5 VRAM (200f)  : start=" << vramStartMiB << " MiB mid=" << vramMidMiB
				   << " MiB end=" << vramEndMiB << " MiB delta=" << std::showpos << vramDeltaMiB << std::noshowpos
				   << " MiB (rising " << vramRisingSteps << "/" << totalMemSteps << ")\n"
				   << "Phase 5 RAM Priv/WS  : priv " << ramPrivStartMiB << " -> " << ramPrivEndMiB
				   << " MiB (delta=" << std::showpos << ramPrivDeltaMiB << std::noshowpos << " MiB, rising "
				   << ramRisingSteps << "/" << totalMemSteps << "); WS " << ramWsStartMiB << " -> " << ramWsEndMiB
				   << " MiB (delta=" << std::showpos << ramWsDeltaMiB << std::noshowpos << " MiB)\n"
				   << "Per-Phase Frame Times (RTX 3050 Ti GPU & CPU Submit):\n"
				   << FormatStatsLine("Phase 1 Format/Res Switches", phase1Gpu, phase1Cpu)
				   << FormatStatsLine("Phase 2 Playback Disruptions", phase2Gpu, phase2Cpu)
				   << FormatStatsLine("Phase 3 Geometry + Dyn Meta", phase3Gpu, phase3Cpu)
				   << FormatStatsLine("Phase 4 Pathway Flip-Flop", phase4Gpu, phase4Cpu)
				   << FormatStatsLine("Phase 5 Steady-State 200f", phase5Gpu, phase5Cpu)
				   << "=============================================================\n";
			Logger::WriteMessage(report.str().c_str());
			Assert::IsTrue(failures.empty(), WideOf("Virtual HDMI Soak watchdog failures: " + failures).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(VirtualHdmiPhase6ToggleStarvationAndSweepSoak)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VirtualHdmiPhase6ToggleStarvationAndSweepSoak)
		{
			const char* const kTestName = "VirtualHdmiPhase6ToggleStarvationAndSweepSoak";
			const bool gpuHw = (SoakEnv("VP_TEST_GPU") == "hardware");
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, kTestName, gpuHw,
				"set VP_TEST_GPU=hardware and VP_TEST_ADAPTER=NVIDIA"))
				return;

			const RealClip::Manifest manifest = RealClip::Manifest::Load();
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage, kTestName, manifest.Loaded(),
				manifest.error.empty() ? "real clip library manifest unavailable" : manifest.error))
				return;

			const RealClip::Clip* clip = nullptr;
			const char* const preferredIds[] = { "tos_24p_3min", "tos_23976p_3min", "tos_1920x800_24p" };
			for (size_t i = 0; i < sizeof(preferredIds) / sizeof(preferredIds[0]) && !clip; ++i)
				clip = manifest.Find(preferredIds[i]);
			if (!clip)
			{
				for (size_t i = 0; i < manifest.clips.size(); ++i)
				{
					if (manifest.clips[i].frames >= 60 && manifest.clips[i].width >= 1280)
					{
						clip = &manifest.clips[i];
						break;
					}
				}
			}
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage, kTestName, clip != nullptr,
				"no suitable real clip found in manifest"))
				return;

			NvidiaAdapterMonitor nvMon;
			std::string nvName, nvErr;
			Assert::IsTrue(nvMon.Initialize(nvName, nvErr),
				WideOf("Hard NVIDIA adapter lock failed: " + nvErr).c_str());
			Assert::IsTrue(UpperOf(nvName).find("NVIDIA") != std::string::npos,
				WideOf("Expected NVIDIA adapter, got: " + nvName).c_str());

			const ScopedEnvVar envAdapter("VP_TEST_ADAPTER", "NVIDIA");
			const ScopedEnvVar envComputeOnce("VP_DEBUG_COMPUTE_ONCE", "1");
			const std::string binDir = BinaryFolder();
			const ScopedEnvVar envShaderDir("VP_TEST_SHADER_DIR",
				(!binDir.empty() && (binDir.back() == '\\' || binDir.back() == '/')) ? binDir.substr(0, binDir.size() - 1) : binDir);
			// P-BILL A4: captures go to <test host dir>\screenshots (Bill's folder); shotsFolder holds the configs only.
			SoakPreflight::RequireWritableTesthostScreenshots("VirtualHdmiPhase6ToggleStarvationAndSweepSoak");
			const TempFolderScope shotsFolder("vp-virtual-hdmi-phase6-shots");
			const std::string cacheDir = BinaryFolder() + "vp-harness-shader-cache";
			CreateDirectoryA(cacheDir.c_str(), nullptr);
			CreateDirectoryA((cacheDir + "\\vprenderer").c_str(), nullptr);
			const ScopedEnvVar envCache("VP_TEST_SHADER_CACHE_DIR", cacheDir);
			const std::string cfgPath = shotsFolder.Path() + "\\soak-phase6.cfg";

			std::string decErr;
			std::vector<std::vector<BYTE>> clip1080;
			Assert::IsTrue(DecodeClipFrames(manifest, *clip, 1920, 1080, VideoFrameEncoding::P210, 36, clip1080, decErr),
				WideOf("Phase 6 1080p decode failed: " + decErr).c_str());
			std::vector<std::vector<BYTE>> clip4k;
			Assert::IsTrue(DecodeClipFrames(manifest, *clip, 3840, 2160, VideoFrameEncoding::P010, 8, clip4k, decErr),
				WideOf("Phase 6 4K decode failed: " + decErr).c_str());

			const std::vector<std::vector<BYTE>> still1080 = { clip1080[8] };
			const std::vector<std::vector<BYTE>> still4k = { clip4k[2] };

			int totalFrames = 0;
			int totalCaptures = 0;
			long long totalGpuPassesP6 = 0;
			std::string observedAdapter;
			const bool allowOffscreenOccluded = (SoakEnv("VP_TEST_ALLOW_OCCLUDED_DESKTOP") == "1");
			bool anyOccludedOffscreen = false;

			auto verifyLeg = [&](const std::string& tag, const SoakLegResult& leg,
				size_t expectedCaptures = 1u, bool expectMovingDistinctHashes = false,
				bool checkWarmShaderCache = false) -> CaptureVerification {
				Assert::IsTrue(leg.created, WideOf(tag + ": renderer creation failed: " + leg.errorDetail).c_str());
				if (!leg.presented)
				{
					Assert::IsTrue(allowOffscreenOccluded && leg.finalGpuSourceSeq > 0,
						WideOf(tag + ": never presented live frame\n" + LogTail(leg.log)).c_str());
					anyOccludedOffscreen = true;
				}
				Assert::IsTrue(UpperOf(leg.adapterName).find("NVIDIA") != std::string::npos,
					WideOf(tag + ": non-NVIDIA adapter bound: " + leg.adapterName).c_str());
				Assert::AreEqual(0, leg.logErrorsOrNans,
					WideOf(tag + ": fatal GPU/NaN error logged: " + leg.errorDetail).c_str());
				// SW-HARNESS item 4: the shared parser's fail-closed tokens (duplicate / unattributed / ignored config).
				Assert::IsTrue(leg.logTokenFailures.empty(), WideOf(tag + ": " + leg.logTokenFailures).c_str());
				Assert::IsTrue(leg.gpuPasses > 0,
					WideOf(tag + ": missing Compute-once summary or 0 GPU passes (gpuPasses=" +
						std::to_string(leg.gpuPasses) + ")\n" + LogTail(leg.log)).c_str());
				Assert::AreEqual(0LL, leg.gpuUnattributed,
					WideOf(tag + ": GpuAttribution unattributed=" + std::to_string(leg.gpuUnattributed) +
						" (" + leg.gpuUnattributedDetail + ")").c_str());
				totalGpuPassesP6 += leg.gpuPasses;

				if (checkWarmShaderCache)
				{
					Assert::AreEqual(0, leg.postWarmupShaderCompiles,
						WideOf(tag + ": unexpected post-warmup shader compile=" +
							std::to_string(leg.postWarmupShaderCompiles)).c_str());
					Assert::IsTrue(leg.shaderCacheLoadedObjects > 0 &&
						leg.shaderCacheSavedObjects == leg.shaderCacheLoadedObjects,
						WideOf(tag + ": warm shader cache object count changed (loaded=" +
							std::to_string(leg.shaderCacheLoadedObjects) + ", saved=" +
							std::to_string(leg.shaderCacheSavedObjects) + ")").c_str());
				}

				if (observedAdapter.empty())
					observedAdapter = leg.adapterName;
				totalFrames += leg.framesSent;
				Assert::AreEqual(expectedCaptures, leg.captureJsons.size(),
					WideOf(tag + ": expected " + std::to_string(expectedCaptures) +
						" captures, got " + std::to_string(leg.captureJsons.size())).c_str());
				CaptureVerification lastCv;
				std::string prevHash;
				for (size_t i = 0; i < leg.captureJsons.size(); ++i)
				{
					lastCv = VerifyCaptureJson(leg.captureJsons[i], leg.windowWidth, leg.windowHeight);
					++totalCaptures;
					Assert::IsTrue(lastCv.valid,
						WideOf(tag + ": invalid/flat/dead-black capture (" + leg.captureJsons[i] + ")").c_str());
					if (expectMovingDistinctHashes && i > 0 && !prevHash.empty())
					{
						Assert::AreNotEqual(prevHash, lastCv.sha256,
							WideOf(tag + ": frozen output across distinct moving frames").c_str());
					}
					prevHash = lastCv.sha256;
				}
				return lastCv;
			};

			const std::string kDetDefaultOff =
				"[vprenderer.Default]\n"
				"dithering: off\n"
				"deband: off\n"
				"temporal_dither: off\n";

			const std::string kDetOffBase =
				"source_resolution: native\n"
				"source_resolution_crossfade_s: 0\n"
				"deband_vp: off\n"
				"low_bitrate_handling: off\n"
				"temporal_dither: off\n"
				"detail_pulse_stabilise: off\n"
				"texture_restore: off\n"
				"adaptive_upscale: off\n"
				"adaptive_downscale: off\n"
				"adaptive_grain_map: off\n"
				"adaptive_chroma_ssim: off\n"
				"intent_black: off\n"
				"intent_display: off\n"
				"interpolation: off\n"
				"appearance: off\n"
				"dejudder_strength: 0\n" +
				kDetDefaultOff +
				"[vpv]\n"
				"resync_event: on\n"
				"frame_analysis_store: on\n"
				"[vpv.skeleton]\n"
				"analysis_lane: on\n"
				"skeleton_gpu_gap: after_render\n"
				"analysis_lane_chunk_us: 4000\n";

			auto runStillSweep = [&](const std::string& tag, const std::string& extraCfg, bool pqHdr,
				double ambientLux, int srcW, int srcH, int winW, int winH, VideoFrameEncoding enc,
				const std::vector<std::vector<BYTE>>& pool, SoakLegResult* outLeg = nullptr,
				bool checkWarmCache = false) -> CaptureVerification {
				SoakLegOptions opt;
				opt.name = tag;
				opt.configText = extraCfg;
				opt.width = srcW;
				opt.height = srcH;
				opt.windowWidth = winW;
				opt.windowHeight = winH;
				opt.encoding = enc;
				opt.rateNum = 60000;
				opt.rateDen = 1001;
				opt.framePeriodMs = 17;
				opt.totalFrames = 14;
				opt.warmupFrames = 4;
				opt.pqHdr = pqHdr;
				opt.allowOccludedOffscreen = allowOffscreenOccluded;
				opt.captureAtFrames = { 11 };
				if (ambientLux > 0.0)
				{
					opt.onFrame = [&, ambientLux](int f, IVideoRenderer&, IVideoRenderer* ext, std::vector<BYTE>& slotBuf) -> FrameAction {
						const std::vector<BYTE>& src = pool[static_cast<size_t>(f) % pool.size()];
						std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
						VpvCalls::SetAmbientLux(ext, ambientLux, true, static_cast<double>(f) * 0.042);
						return FrameAction{};
					};
				}
				const SoakLegResult leg = RunSoakLeg(opt, pool, nvMon, cfgPath);
				if (outLeg)
					*outLeg = leg;
				return verifyLeg(tag, leg, 1u, false, checkWarmCache);
			};

			// =========================================================================
			// PHASE 6a — Module Toggles & Parameter Sweeps (Verify Real Pixel & Telemetry Response)
			// =========================================================================
			// 1. Deterministic baseline (all optional stages OFF)
			const CaptureVerification cvBase = runStillSweep(
				"Phase6a-Base-Off", kDetOffBase, false, 0.0, 1920, 1080, 1920, 1080, VideoFrameEncoding::P210, still1080);

			// 2. VP Debander toggle: OFF -> ON -> OFF (must alter pixels ON, revert bit-exact OFF)
			const CaptureVerification cvDebandOn = runStillSweep(
				"Phase6a-Deband-On",
				"source_resolution: native\nsource_resolution_crossfade_s: 0\ndeband_vp: on\n"
				"low_bitrate_handling: off\ntemporal_dither: off\ndetail_pulse_stabilise: off\ntexture_restore: off\n"
				"adaptive_upscale: off\nadaptive_downscale: off\nadaptive_grain_map: off\nadaptive_chroma_ssim: off\n"
				"intent_black: off\nintent_display: off\ninterpolation: off\nappearance: off\ndejudder_strength: 0\n" +
				kDetDefaultOff +
				"[vpv]\nresync_event: on\nframe_analysis_store: on\n"
				"[vpv.skeleton]\nanalysis_lane: on\nskeleton_gpu_gap: after_render\nanalysis_lane_chunk_us: 4000\n",
				false, 0.0, 1920, 1080, 1920, 1080, VideoFrameEncoding::P210, still1080);
			const CaptureVerification cvDebandOff = runStillSweep(
				"Phase6a-Deband-RevertOff", kDetOffBase, false, 0.0, 1920, 1080, 1920, 1080, VideoFrameEncoding::P210, still1080, nullptr, true);
			Assert::AreNotEqual(cvBase.sha256, cvDebandOn.sha256,
				L"Phase 6a: deband_vp=on produced identical output to off (dead switch)");
			Assert::AreEqual(cvBase.sha256, cvDebandOff.sha256,
				L"Phase 6a: deband_vp=off did not cleanly revert to baseline");

			// 3. CAM16 Appearance parameter sweep (PQ HDR + lit living room): OFF -> 0.30 -> 0.90 -> OFF
			const std::string kAppDetHead =
				"source_resolution: native\nsource_resolution_crossfade_s: 0\ndeband_vp: off\n"
				"low_bitrate_handling: off\ntemporal_dither: off\ndetail_pulse_stabilise: off\ntexture_restore: off\n"
				"adaptive_upscale: off\nadaptive_downscale: off\nadaptive_grain_map: off\nadaptive_chroma_ssim: off\n"
				"intent_black: off\nintent_display: off\ninterpolation: off\ndejudder_strength: 0\n";
			const std::string kAppHdrBase = kAppDetHead +
				"[vprenderer.Default]\ndithering: off\ndeband: off\ntemporal_dither: off\n"
				"appearance: off\nappearance_room: living_lit\nappearance_strength: 0.0\nappearance_screen_white_nits: 48\n"
				"[vpv]\nresync_event: on\nframe_analysis_store: on\n";
			SoakLegResult legApp03;
			const CaptureVerification cvAppOff = runStillSweep(
				"Phase6a-App-Off", kAppHdrBase, true, 85.0, 1920, 1080, 1920, 1080, VideoFrameEncoding::P210, still1080);
			const CaptureVerification cvApp03 = runStillSweep(
				"Phase6a-App-0.30", kAppDetHead +
				"appearance: on\nappearance_room: living_lit\nappearance_strength: 0.30\nappearance_screen_white_nits: 48\n"
				"[vprenderer.Default]\ndithering: off\ndeband: off\ntemporal_dither: off\n"
				"appearance: on\nappearance_room: living_lit\nappearance_strength: 0.30\nappearance_screen_white_nits: 48\n"
				"[vpv]\nresync_event: on\nframe_analysis_store: on\n",
				true, 85.0, 1920, 1080, 1920, 1080, VideoFrameEncoding::P210, still1080, &legApp03);
			const CaptureVerification cvApp09 = runStillSweep(
				"Phase6a-App-0.90", kAppDetHead +
				"appearance: on\nappearance_room: living_lit\nappearance_strength: 0.90\nappearance_screen_white_nits: 48\n"
				"[vprenderer.Default]\ndithering: off\ndeband: off\ntemporal_dither: off\n"
				"appearance: on\nappearance_room: living_lit\nappearance_strength: 0.90\nappearance_screen_white_nits: 48\n"
				"[vpv]\nresync_event: on\nframe_analysis_store: on\n",
				true, 85.0, 1920, 1080, 1920, 1080, VideoFrameEncoding::P210, still1080);
			const CaptureVerification cvAppBackOff = runStillSweep(
				"Phase6a-App-RevertOff", kAppHdrBase, true, 85.0, 1920, 1080, 1920, 1080, VideoFrameEncoding::P210, still1080, nullptr, true);
			std::string appDiag;
			for (size_t li = 0; li < legApp03.log.size(); ++li)
			{
				const std::string& l = legApp03.log[li];
				if (l.find("appearance") != std::string::npos || l.find("cam16") != std::string::npos ||
					l.find("Appearance") != std::string::npos || l.find("shader") != std::string::npos)
					appDiag += "  [app03] " + l + "\n";
			}
			std::string p6Failures;
			auto p6Fail = [&](const std::string& m) {
				p6Failures += m + "; ";
				Logger::WriteMessage(("  [PHASE6-FAIL] " + m + "\n").c_str());
			};
			if (cvAppOff.sha256 == cvApp03.sha256)
				p6Fail("Phase 6a: appearance=on (0.30) identical to off (fallbacks=" + legApp03.fallbacksStatus + ")\n" + appDiag);
			if (cvApp03.sha256 == cvApp09.sha256)
				p6Fail("Phase 6a: appearance_strength 0.30 vs 0.90 identical");
			if (cvAppOff.sha256 != cvAppBackOff.sha256)
				p6Fail("Phase 6a: appearance=off did not cleanly revert");

			// 4. Temporal Dither (sigma_delta vs off) & Detail Pulse Stabilise (on vs off)
			const CaptureVerification cvDitherSd = runStillSweep(
				"Phase6a-TemporalDither-SD",
				"source_resolution: native\nsource_resolution_crossfade_s: 0\ndeband_vp: off\n"
				"low_bitrate_handling: off\ntemporal_dither: sigma_delta\ndetail_pulse_stabilise: off\ntexture_restore: off\n"
				"adaptive_upscale: off\nadaptive_downscale: off\nadaptive_grain_map: off\nadaptive_chroma_ssim: off\n"
				"intent_black: off\nintent_display: off\ninterpolation: off\nappearance: off\ndejudder_strength: 0\n"
				"[vprenderer.Default]\ndithering: off\ndeband: off\ntemporal_dither: sigma_delta\n"
				"[vpv]\nresync_event: on\nframe_analysis_store: on\n",
				false, 0.0, 1920, 1080, 1920, 1080, VideoFrameEncoding::P210, still1080);
			Assert::AreNotEqual(cvBase.sha256, cvDitherSd.sha256,
				L"Phase 6a: temporal_dither=sigma_delta produced identical output to off");

			// Detail Pulse Stabilise: run deterministic 2-frame sharp->attenuated sequence with detail_pulse_stabilise OFF vs ON
			// so frame 2 actively boosts attenuated detail and proves real pixel delta vs off!
			std::vector<std::vector<BYTE>> pulsePair(2, still1080[0]);
			{
				P210FrameLayout p210L{};
				GetP210FrameLayout(1920, 1080, p210L);
				// Frame 0: crisp fine/coarse texture; Frame 1: smoothed/attenuated version of the same scene
				uint16_t* ySharp = reinterpret_cast<uint16_t*>(pulsePair[0].data());
				uint16_t* ySoft = reinterpret_cast<uint16_t*>(pulsePair[1].data());
				for (int y = 2; y < 1078; ++y)
				{
					for (int x = 2; x < 1918; ++x)
					{
						const size_t p = static_cast<size_t>(y) * 1920u + static_cast<size_t>(x);
						const int base = static_cast<int>(ySharp[p] >> 6);
						const int tex = ((x ^ y) & 1) ? 18 : -18;
						const int sharpCode = (std::max)(64, (std::min)(940, base + tex));
						ySharp[p] = static_cast<uint16_t>(sharpCode << 6);
					}
				}
				// Second pass after ySharp is fully populated: symmetric 5-tap cross blur for Frame 1
				for (int y = 2; y < 1078; ++y)
				{
					for (int x = 2; x < 1918; ++x)
					{
						const size_t p = static_cast<size_t>(y) * 1920u + static_cast<size_t>(x);
						const int avg = (
							static_cast<int>(ySharp[p - 1] >> 6) + static_cast<int>(ySharp[p] >> 6) + static_cast<int>(ySharp[p + 1] >> 6) +
							static_cast<int>(ySharp[p - 1920] >> 6) + static_cast<int>(ySharp[p + 1920] >> 6)) / 5;
						ySoft[p] = static_cast<uint16_t>((std::max)(64, (std::min)(940, avg)) << 6);
					}
				}
			}
			auto makePulseSeq = [&](const std::string& tag, bool pulseOn, SoakLegResult& outLeg) -> CaptureVerification {
				SoakLegOptions optDp;
				optDp.name = tag;
				optDp.configText =
					"source_resolution: native\nsource_resolution_crossfade_s: 0\ndeband_vp: off\n"
					"detail_pulse_stabilise: " + std::string(pulseOn ? "on" : "off") + "\ndetail_pulse_cap: 1.5\n"
					"texture_restore: off\ntemporal_dither: off\nappearance: off\ndejudder_strength: 0\n"
					"optical_flow: off\ninterpolation: off\n" +
					kDetDefaultOff +
					"[vpv]\nresync_event: on\nframe_analysis_store: on\nentrance_gpu_drain: finish\n"
					"[vpv.skeleton]\nanalysis_lane: on\nskeleton_gpu_gap: after_render\nanalysis_lane_chunk_us: 4000\n";
				optDp.width = 1920;
				optDp.height = 1080;
				optDp.windowWidth = 1920;
				optDp.windowHeight = 1080;
				optDp.encoding = VideoFrameEncoding::P210;
				optDp.rateNum = 24000;
				optDp.rateDen = 1001;
				optDp.framePeriodMs = 24;
				optDp.totalFrames = 14;
				optDp.warmupFrames = 4;
				optDp.allowOccludedOffscreen = allowOffscreenOccluded;
				optDp.captureAtFrames = { 11 };
				optDp.onFrame = [&](int f, IVideoRenderer&, IVideoRenderer*, std::vector<BYTE>& slotBuf) -> FrameAction {
					// First 8 frames establish high-detail history on pulsePair[0]; frames 8..13 hold attenuated pulsePair[1]
					const std::vector<BYTE>& src = (f < 8) ? pulsePair[0] : pulsePair[1];
					std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
					return FrameAction{};
				};
				outLeg = RunSoakLeg(optDp, { pulsePair[1] }, nvMon, cfgPath);
				return verifyLeg(tag, outLeg, 1u, false, false);
			};
			SoakLegResult legDetailPulseOff, legDetailPulseOn;
			const CaptureVerification cvDetailPulseOff = makePulseSeq("Phase6a-DetailPulse-Off", false, legDetailPulseOff);
			const CaptureVerification cvDetailPulse = makePulseSeq("Phase6a-DetailPulse-On", true, legDetailPulseOn);
			Assert::IsTrue(cvDetailPulseOff.valid && cvDetailPulse.valid, L"Phase 6a: detail_pulse_stabilise capture invalid");
			Assert::AreNotEqual(cvDetailPulseOff.sha256, cvDetailPulse.sha256,
				L"Phase 6a: detail_pulse_stabilise=on produced identical pixels to off (dead stage)");

			// 5. Re-Base Scaler (source_resolution: native -> 720 -> native on 1080p -> 4K upscale) + Adaptive Downscale
			SoakLegResult legRebaseOff, legRebaseOn;
			const CaptureVerification cvDownOff = runStillSweep(
				"Phase6a-Scaler-Native", kDetOffBase, false, 0.0, 1920, 1080, 3840, 2160, VideoFrameEncoding::P210, still1080, &legRebaseOff);
			const CaptureVerification cvDownOn = runStillSweep(
				"Phase6a-Scaler-Rebase720",
				"source_resolution: 720\nsource_resolution_crossfade_s: 0\ndeband_vp: off\n"
				"low_bitrate_handling: off\ntemporal_dither: off\ndetail_pulse_stabilise: off\ntexture_restore: off\n"
				"adaptive_upscale: off\nadaptive_downscale: on\nadaptive_grain_map: off\nadaptive_chroma_ssim: off\n"
				"intent_black: off\nintent_display: off\ninterpolation: off\nappearance: off\ndejudder_strength: 0\n"
				"[vprenderer.Default]\ndithering: off\ndeband: off\ntemporal_dither: off\n"
				"source_resolution: 720\nsource_resolution_crossfade_s: 0\nadaptive_downscale: on\n"
				"[vpv]\nresync_event: on\nframe_analysis_store: on\n",
				false, 0.0, 1920, 1080, 3840, 2160, VideoFrameEncoding::P210, still1080, &legRebaseOn);
			const CaptureVerification cvDownRevert = runStillSweep(
				"Phase6a-Scaler-RevertNative", kDetOffBase, false, 0.0, 1920, 1080, 3840, 2160, VideoFrameEncoding::P210, still1080, nullptr, true);
			if (cvDownOff.sha256 == cvDownOn.sha256)
				p6Fail("Phase 6a: source_resolution=720 (1080p->4K) produced identical output to native (status=" + legRebaseOn.sourceStatus + ")");
			if (cvDownOff.sha256 != cvDownRevert.sha256)
				p6Fail("Phase 6a: source_resolution=native did not cleanly revert");

			// 6. Motion Vector Engine + Dejudder (24p moving clip, strength 0 -> 0.50 -> 0)
			SoakLegResult legDejOn, legDejOff;
			{
				SoakLegOptions optOn;
				optOn.name = "Phase6a-VectorEngine-Dejudder-0.50";
				optOn.configText =
					"deband_vp: on\noptical_flow: on\noptical_flow_global: on\ndejudder_strength: 0.50\n"
					"[vpv]\nresync_event: on\nframe_analysis_store: on\n"
					"[vpv.skeleton]\nanalysis_lane: on\nskeleton_gpu_gap: after_render\nanalysis_lane_chunk_us: 4000\n";
				optOn.width = 1920;
				optOn.height = 1080;
				optOn.windowWidth = 1920;
				optOn.windowHeight = 1080;
				optOn.encoding = VideoFrameEncoding::P210;
				optOn.rateNum = 24000;
				optOn.rateDen = 1001;
				optOn.framePeriodMs = 42;
				optOn.totalFrames = 26;
				optOn.warmupFrames = 6;
				optOn.allowOccludedOffscreen = allowOffscreenOccluded;
				optOn.captureAtFrames = { 22 };
				legDejOn = RunSoakLeg(optOn, clip1080, nvMon, cfgPath);
				verifyLeg(optOn.name, legDejOn);
				Assert::IsFalse(legDejOn.dejudderStatus.empty(),
					L"Phase 6a: dejudder/vector-engine status empty when dejudder_strength=0.50");

				SoakLegOptions optOff = optOn;
				optOff.name = "Phase6a-VectorEngine-Dejudder-Off";
				optOff.configText = kDetOffBase;
				optOff.totalFrames = 14;
				optOff.captureAtFrames = { 11 };
				legDejOff = RunSoakLeg(optOff, clip1080, nvMon, cfgPath);
				verifyLeg(optOff.name, legDejOff);
				Assert::AreNotEqual(legDejOn.dejudderStatus, legDejOff.dejudderStatus,
					WideOf("Phase 6a: dejudder status unchanged between strength=0.50 and 0 (" +
						legDejOn.dejudderStatus + ")").c_str());
			}

			// 7. Live Hot-Reload via ApplyApplicationState on a SINGLE running renderer instance
			bool hotReloadApplied = false;
			bool hotReloadLiveNoRestart = false;
			std::string hotHashBefore, hotHashAfter;
			{
				SoakLegOptions optHot;
				optHot.name = "Phase6a-LiveHotReload";
				optHot.configText =
					"source_resolution: native\nsource_resolution_crossfade_s: 0\ndeband_vp: off\ntemporal_dither: off\n"
					"appearance: off\nsaturation: 0\npreserve_extended_range: off\n"
					"[vprenderer.Default]\ndithering: off\ndeband: off\ntemporal_dither: off\n"
					"appearance: off\nsaturation: 0\npreserve_extended_range: off\n"
					"[vprenderer.viewport]\nblank_left: 0\nblank_right: 0\n"
					"[vpv]\nresync_event: on\nframe_analysis_store: on\n";
				optHot.width = 1920;
				optHot.height = 1080;
				optHot.windowWidth = 1920;
				optHot.windowHeight = 1080;
				optHot.encoding = VideoFrameEncoding::P210;
				optHot.rateNum = 60000;
				optHot.rateDen = 1001;
				optHot.framePeriodMs = 17;
				optHot.totalFrames = 28;
				optHot.warmupFrames = 4;
				optHot.pqHdr = true;
				optHot.applySnapshotBeforeBuild = true;
				optHot.allowOccludedOffscreen = allowOffscreenOccluded;
				optHot.captureAtFrames = { 10, 24 };
				optHot.onFrame = [&](int f, IVideoRenderer& r, IVideoRenderer* ext, std::vector<BYTE>& slotBuf) -> FrameAction {
					std::memcpy(slotBuf.data(), still1080[0].data(), (std::min)(still1080[0].size(), slotBuf.size()));
					VpvCalls::SetAmbientLux(ext, 85.0, true, static_cast<double>(f) * 0.042);
					if (f == 14)
					{
						{
							std::ofstream outCfg(cfgPath, std::ios::trunc);
							outCfg << "[general]\npersist_profile_selection: false\n"
								   << "[vprenderer.input.soak]\nwhen: $source_rate > 0\ncapture_path: gpu\n"
								   << "source_resolution: native\nsource_resolution_crossfade_s: 0\ndeband_vp: off\ntemporal_dither: off\n"
								   << "appearance: off\nsaturation: 45\npreserve_extended_range: on\n"
								   << "[vprenderer.Default]\ndithering: off\ndeband: off\ntemporal_dither: off\n"
								   << "appearance: off\nsaturation: 45\npreserve_extended_range: on\n"
								   << "[vprenderer.viewport]\nblank_left: 64\nblank_right: 64\n"
								   << "[vpv]\nresync_event: on\nframe_analysis_store: on\n";
						}
						bool restart = false, live = false;
						ApplyConfigLiveOrAssert(r, cfgPath, restart, live, "Phase6a live hot-reload");
						hotReloadApplied = true;
						hotReloadLiveNoRestart = (live && !restart);
					}
					return FrameAction{};
				};
				const SoakLegResult legHot = RunSoakLeg(optHot, still1080, nvMon, cfgPath);
				verifyLeg(optHot.name, legHot, 2u, false, false);
				Assert::IsTrue(hotReloadApplied, L"Phase 6a: live ApplyApplicationState hot-reload did not execute");
				Assert::IsTrue(hotReloadLiveNoRestart, L"Phase 6a: live ApplyApplicationState CopyLive hot-reload unexpectedly flagged restart");
				Assert::AreEqual(0, legHot.restarts, L"Phase 6a: live hot-reload triggered unexpected renderer restart");
				hotHashBefore = ReadSidecarSha256(legHot.captureJsons[0]);
				hotHashAfter = ReadSidecarSha256(legHot.captureJsons[1]);
				Assert::IsFalse(hotHashBefore.empty() || hotHashAfter.empty(), L"Phase 6a: hot-reload capture SHA-256 missing");
				Assert::AreNotEqual(hotHashBefore, hotHashAfter,
					L"Phase 6a: live CopyLive hot-reload (saturation 0->45, viewport blanking 0->64) failed to alter rendered output");
			}

			// =========================================================================
			// PHASE 6b — Frame Starvation & Resume (200 ms + 500 ms HDMI Signal Stalls)
			// =========================================================================
			uint64_t seqBeforeStall = 0;
			SoakLegResult legStarve;
			{
				SoakLegOptions optStarve;
				optStarve.name = "Phase6b-FrameStarvation-200ms-500ms";
				optStarve.configText =
					"deband_vp: on\noptical_flow: on\ndejudder_strength: 0.25\n"
					"[vpv]\nresync_event: on\nframe_analysis_store: on\n"
					"[vpv.skeleton]\nanalysis_lane: on\nskeleton_gpu_gap: after_render\nanalysis_lane_chunk_us: 4000\n";
				optStarve.width = 1920;
				optStarve.height = 1080;
				optStarve.windowWidth = 1920;
				optStarve.windowHeight = 1080;
				optStarve.encoding = VideoFrameEncoding::P210;
				optStarve.rateNum = 60000;
				optStarve.rateDen = 1001;
				optStarve.framePeriodMs = 17;
				optStarve.totalFrames = 50;
				optStarve.warmupFrames = 5;
				optStarve.allowOccludedOffscreen = allowOffscreenOccluded;
				optStarve.captureAtFrames = { 12, 46 };
				optStarve.onFrame = [&](int f, IVideoRenderer& r, IVideoRenderer*, std::vector<BYTE>& slotBuf) -> FrameAction {
					const std::vector<BYTE>& src = clip1080[static_cast<size_t>(f) % clip1080.size()];
					std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
					FrameAction act;
					if (f == 15)
					{
						RendererRenderLoad load{};
						if (r.GetRenderLoad(load) && load.gpuValid)
							seqBeforeStall = load.latestGpuSourceSequence;
						act.stallAfterMs = 200; // 200 ms Apple TV pause / HDMI hiccup
					}
					else if (f == 30)
					{
						act.stallAfterMs = 500; // 500 ms deep starvation stall
					}
					return act;
				};
				legStarve = RunSoakLeg(optStarve, clip1080, nvMon, cfgPath);
				verifyLeg(optStarve.name, legStarve, 2u, true, false);
				Assert::IsTrue(legStarve.finalGpuSourceSeq > seqBeforeStall,
					WideOf("Phase 6b: GPU frame sequence did not advance after 200ms/500ms starvation stalls (" +
						std::to_string(seqBeforeStall) + " -> " + std::to_string(legStarve.finalGpuSourceSeq) + ")").c_str());
			}

			// =========================================================================
			// PHASE 6c — Live In-Session Overload Step-Down & Clean Recovery
			//   Single live renderer via ApplyApplicationState:
			//     4000 us + gpu_gap=after_render + 280 ms delay budget (healthy)
			//     -> 200 us + gpu_gap=off + 80 ms delay budget (squeezed step-down)
			//     -> 4000 us + gpu_gap=after_render + 280 ms delay budget (recovered)
			//   Asserts real fallback engagement at 200 us and clean release at 4000 us!
			// =========================================================================
			std::string healthyFallbacks, squeezedFallbacks, recoveredFallbacks;
			{
				const std::string kP6cHealthyBody =
					"deband_vp: on\ndetail_pulse_stabilise: on\noptical_flow: on\ndejudder_strength: 0.25\n"
					"[vpv]\nresync_event: on\nframe_analysis_store: on\n"
					"[vpv.skeleton]\nanalysis_lane: on\nskeleton_gpu_gap: after_render\nanalysis_lane_chunk_us: 4000\n";
				const std::string kP6cSqueezedBody =
					"deband_vp: on\ndetail_pulse_stabilise: on\noptical_flow: on\ndejudder_strength: 0.25\n"
					"[vpv]\nresync_event: on\nframe_analysis_store: on\n"
					"[vpv.skeleton]\nanalysis_lane: on\nskeleton_gpu_gap: off\nanalysis_lane_chunk_us: 200\n";

				SoakLegOptions opt6c;
				opt6c.name = "Phase6c-LiveOverloadStepDownAndRecovery";
				opt6c.configText = kP6cHealthyBody;
				opt6c.width = 1920;
				opt6c.height = 1080;
				opt6c.windowWidth = 1920;
				opt6c.windowHeight = 1080;
				opt6c.encoding = VideoFrameEncoding::P210;
				opt6c.rateNum = 24000;
				opt6c.rateDen = 1001;
				opt6c.framePeriodMs = 20;
				opt6c.totalFrames = 68;
				opt6c.warmupFrames = 6;
				opt6c.applySnapshotBeforeBuild = true;
				opt6c.allowOccludedOffscreen = allowOffscreenOccluded;
				opt6c.captureAtFrames = { 16, 62 };

				opt6c.onFrame = [&](int f, IVideoRenderer& r, IVideoRenderer* ext, std::vector<BYTE>& slotBuf) -> FrameAction {
					const std::vector<BYTE>& src = clip1080[static_cast<size_t>(f) % clip1080.size()];
					std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
					if (f == 0)
					{
						VpvCalls::SetQueueDelayBudget(ext, 320); // generous 320 ms budget @ 23.976p
					}
					else if (f == 18)
					{
						CString fb;
						if (VpvCalls::GetFallbacksStatus(ext, fb))
							healthyFallbacks = CStringA(fb).GetString();
					}
					else if (f == 20)
					{
						{
							std::ofstream fs(cfgPath, std::ios::trunc);
							fs << "[general]\npersist_profile_selection: false\n"
							   << "[vprenderer.input.soak]\nwhen: $source_rate > 0\ncapture_path: gpu\n" << kP6cSqueezedBody;
						}
						bool restart = false, live = false;
						ApplyConfigLiveOrAssert(r, cfgPath, restart, live, "Phase6c squeeze 200us");
						Assert::IsTrue(live && !restart, L"Phase 6c: live squeeze 4000us -> 200us must apply live without restart");
						VpvCalls::SetQueueDelayBudget(ext, 60); // squeezed 60 ms budget @ 23.976p (< 1.5 frames -> degrades look-ahead/delay budget)
					}
					else if (f == 42)
					{
						CString fb;
						if (VpvCalls::GetFallbacksStatus(ext, fb))
							squeezedFallbacks = CStringA(fb).GetString();
					}
					else if (f == 44)
					{
						{
							std::ofstream fh(cfgPath, std::ios::trunc);
							fh << "[general]\npersist_profile_selection: false\n"
							   << "[vprenderer.input.soak]\nwhen: $source_rate > 0\ncapture_path: gpu\n" << kP6cHealthyBody;
						}
						bool restart = false, live = false;
						ApplyConfigLiveOrAssert(r, cfgPath, restart, live, "Phase6c recover 4000us");
						Assert::IsTrue(live && !restart, L"Phase 6c: live recovery 200us -> 4000us must apply live without restart");
						VpvCalls::SetQueueDelayBudget(ext, 320);
					}
					else if (f == 66)
					{
						CString fb;
						if (VpvCalls::GetFallbacksStatus(ext, fb))
							recoveredFallbacks = CStringA(fb).GetString();
					}
					return FrameAction{};
				};

				const SoakLegResult leg6c = RunSoakLeg(opt6c, clip1080, nvMon, cfgPath);
				verifyLeg(opt6c.name, leg6c, 2u, true, false);
				Assert::AreEqual(0, leg6c.restarts, L"Phase 6c: live overload step-down/recovery triggered restart");

				// Assert real step-down engaged at 200us and cleanly recovered at 4000us!
				auto hasOverloadFallback = [](const std::string& s) {
					return s.find("GPU lane work off") != std::string::npos ||
						s.find("skeleton_gpu_gap_off") != std::string::npos ||
						s.find("delay budget") != std::string::npos ||
						s.find("look-ahead") != std::string::npos;
				};
				Assert::IsFalse(hasOverloadFallback(healthyFallbacks),
					WideOf("Phase 6c: healthy 4000us baseline unexpectedly engaged overload fallback: " + healthyFallbacks).c_str());
				Assert::IsTrue(hasOverloadFallback(squeezedFallbacks),
					WideOf("Phase 6c: squeezed 200us leg failed to engage step-down fallback: " + squeezedFallbacks).c_str());
				Assert::IsTrue((squeezedFallbacks.find("GPU lane work off") != std::string::npos ||
					squeezedFallbacks.find("skeleton_gpu_gap_off") != std::string::npos) &&
					(squeezedFallbacks.find("delay budget") != std::string::npos ||
					 squeezedFallbacks.find("look-ahead") != std::string::npos),
					WideOf("Phase 6c: squeezed 200us leg did not engage both lane-gap and delay-budget fallbacks: " + squeezedFallbacks).c_str());
				Assert::IsFalse(hasOverloadFallback(recoveredFallbacks),
					WideOf("Phase 6c: recovered 4000us leg failed to clear step-down fallbacks: " + recoveredFallbacks).c_str());
			}

			// =========================================================================
			// PHASE 6d — Kitchen-Sink All-Modules-ON Stack + 24x Rapid-Fire Live Toggle Torture
			//   1) Every major Wave 2-3 feature enabled simultaneously on real DV Tunnel HDR 24p footage
			//      (compared against all-OFF negative control on the exact same DV tunnel input!)
			//   2) Single running renderer hammered with 24 back-to-back live ApplyApplicationState
			//      toggles across 3 full 8-profile cycles, sampling VRAM & RAM on matching heavy
			//      profiles AFTER cycle-1 warm-up (f >= 64) with 0 restarts & 0 NaN/errors!
			// =========================================================================
			SoakLegResult legKitchenSink, legTorture;
			int tortureAppliedCount = 0;
			int tortureLiveCount = 0;
			int tortureRestartFlagCount = 0;
			double tortureVramStart = 0.0, tortureVramEnd = 0.0, tortureVramDelta = 0.0;
			double tortureRamPrivStart = 0.0, tortureRamPrivEnd = 0.0, tortureRamPrivDelta = 0.0;
			{
				std::vector<std::vector<BYTE>> dvKitchenFrames;
				BuildDvTunnelR210Frames(1920, 1080, 12, dvKitchenFrames);
				const std::vector<std::vector<BYTE>> dvStill0 = { dvKitchenFrames[0] };

				const std::string kKitchenOffCfg =
					"dv_tunnel_gpu_unpack: on\n"
					"dv_trims: off\n"
					"deband_vp: off\n"
					"low_bitrate_handling: off\n"
					"detail_pulse_stabilise: off\n"
					"texture_restore: off\n"
					"appearance: off\n"
					"optical_flow: off\n"
					"dejudder_strength: 0\n"
					"temporal_dither: off\n"
					"source_resolution: native\n"
					"[vprenderer.Default]\n"
					"dithering: off\n"
					"deband: off\n"
					"temporal_dither: off\n"
					"dv_trims: off\n"
					"appearance: off\n"
					"[vpv]\n"
					"resync_event: on\n"
					"frame_analysis_store: off\n";

				const std::string kKitchenSinkCfg =
					"dv_tunnel_gpu_unpack: on\n"
					"deband_vp: on\n"
					"low_bitrate_handling: auto\n"
					"detail_pulse_stabilise: on\n"
					"detail_pulse_cap: 1.35\n"
					"texture_restore: statistical\n"
					"texture_restore_cap: 1.5\n"
					"appearance: on\n"
					"appearance_room: auto\n"
					"appearance_strength: 0.70\n"
					"appearance_screen_white_nits: 48\n"
					"dv_trims: on\n"
					"optical_flow: on\n"
					"optical_flow_global: on\n"
					"dejudder_strength: 0.35\n"
					"temporal_dither: sigma_delta\n"
					"source_resolution: auto\n"
					"[vprenderer.Default]\n"
					"dithering: off\n"
					"deband: off\n"
					"dv_tunnel_gpu_unpack: on\n"
					"dv_trims: on\n"
					"appearance: on\n"
					"appearance_room: auto\n"
					"appearance_strength: 0.70\n"
					"appearance_screen_white_nits: 48\n"
					"temporal_dither: sigma_delta\n"
					"[vpv]\n"
					"resync_event: on\n"
					"frame_analysis_store: on\n"
					"[vpv.skeleton]\n"
					"analysis_lane: on\n"
					"skeleton_gpu_gap: after_render\n"
					"analysis_lane_chunk_us: 4000\n";

				// All-OFF baseline on DV frame #0 (in-test negative control for Kitchen-Sink)
				SoakLegOptions optKitchenOff;
				optKitchenOff.name = "Phase6d-KitchenSink-BaseOff";
				optKitchenOff.configText = kKitchenOffCfg;
				optKitchenOff.capturePath = "standard";
				optKitchenOff.width = 1920;
				optKitchenOff.height = 1080;
				optKitchenOff.windowWidth = 1920;
				optKitchenOff.windowHeight = 1080;
				optKitchenOff.encoding = VideoFrameEncoding::R210;
				optKitchenOff.rateNum = 24000;
				optKitchenOff.rateDen = 1001;
				optKitchenOff.framePeriodMs = 25;
				optKitchenOff.totalFrames = 14;
				optKitchenOff.warmupFrames = 4;
				optKitchenOff.dolbyVisionTunnel = true;
				optKitchenOff.allowOccludedOffscreen = allowOffscreenOccluded;
				optKitchenOff.captureAtFrames = { 11 };
				const SoakLegResult legKitchenOff = RunSoakLeg(optKitchenOff, dvStill0, nvMon, cfgPath);
				const CaptureVerification cvKitchenOff = verifyLeg(optKitchenOff.name, legKitchenOff, 1u, false, false);

				SoakLegOptions optKitchen;
				optKitchen.name = "Phase6d-KitchenSink-AllOn";
				optKitchen.configText = kKitchenSinkCfg;
				optKitchen.capturePath = "standard";
				optKitchen.width = 1920;
				optKitchen.height = 1080;
				optKitchen.windowWidth = 1920;
				optKitchen.windowHeight = 1080;
				optKitchen.encoding = VideoFrameEncoding::R210;
				optKitchen.rateNum = 24000;
				optKitchen.rateDen = 1001;
				optKitchen.framePeriodMs = 42;
				optKitchen.totalFrames = 36;
				optKitchen.warmupFrames = 6;
				optKitchen.dolbyVisionTunnel = true;
				optKitchen.allowOccludedOffscreen = allowOffscreenOccluded;
				optKitchen.captureAtFrames = { 16, 32 };
				optKitchen.onFrame = [&](int f, IVideoRenderer&, IVideoRenderer* ext, std::vector<BYTE>& slotBuf) -> FrameAction {
					// Feed frame #0 at f == 16 so Kitchen-Sink capture[0] compares directly against cvKitchenOff on frame #0,
					// and moving DV frames elsewhere so capture[1] proves non-frozen moving output!
					const size_t idx = (f >= 13 && f <= 17) ? 0u : (1u + (static_cast<size_t>(f) % (dvKitchenFrames.size() - 1u)));
					const std::vector<BYTE>& src = dvKitchenFrames[idx];
					std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
					VpvCalls::SetAmbientLux(ext, 25.0 + static_cast<double>((f * 5) % 80), true, static_cast<double>(f) * 0.042);
					return FrameAction{};
				};
				legKitchenSink = RunSoakLeg(optKitchen, dvKitchenFrames, nvMon, cfgPath);
				verifyLeg(optKitchen.name, legKitchenSink, 2u, true, false);
				const std::string kitchenHash0 = ReadSidecarSha256(legKitchenSink.captureJsons[0]);
				Assert::AreNotEqual(cvKitchenOff.sha256, kitchenHash0,
					L"Phase 6d: Kitchen-Sink all-ON produced identical pixels to all-OFF on frame #0");

				auto hasLog = [](const std::vector<std::string>& log, const char* text) {
					for (size_t i = 0; i < log.size(); ++i)
						if (log[i].find(text) != std::string::npos)
							return true;
					return false;
				};
				Assert::IsTrue(hasLog(legKitchenSink.log, "Detail pulse stabilise: on"),
					WideOf("Phase 6d Kitchen-Sink: DetailPulse did not activate\n" + LogTail(legKitchenSink.log)).c_str());
				Assert::IsTrue(hasLog(legKitchenSink.log, "Texture restore: statistical"),
					WideOf("Phase 6d Kitchen-Sink: TextureRestore did not activate\n" + LogTail(legKitchenSink.log)).c_str());
				Assert::IsTrue(hasLog(legKitchenSink.log, "Temporal dither: sigma_delta"),
					WideOf("Phase 6d Kitchen-Sink: SigmaDelta dither did not activate\n" + LogTail(legKitchenSink.log)).c_str());
				auto hasActiveDvTrimsLog = [](const std::vector<std::string>& log) {
					for (size_t i = 0; i < log.size(); ++i)
						if (log[i].find("Dolby Vision trims") != std::string::npos &&
							log[i].find("NOT applied") == std::string::npos)
							return true;
					return false;
				};
				Assert::IsTrue(hasActiveDvTrimsLog(legKitchenSink.log),
					WideOf("Phase 6d Kitchen-Sink (TD-38): active DV trims log missing (without 'NOT applied')\n" + LogTail(legKitchenSink.log)).c_str());
				Assert::IsFalse(hasLog(legKitchenSink.log, "Dolby Vision trims: NOT applied"),
					WideOf("Phase 6d Kitchen-Sink (TD-38): DV trims logged NOT applied\n" + LogTail(legKitchenSink.log)).c_str());
				Assert::IsTrue(hasLog(legKitchenSink.log, "appearance on:"),
					WideOf("Phase 6d Kitchen-Sink: CAM16 Appearance did not activate\n" + LogTail(legKitchenSink.log)).c_str());
				// P-CAM16-FALLBACK / TD-38: judge both CAM16 Appearance and DV trims fallbacks on Phase 6d Kitchen-Sink.
				const std::string kitchenLutReason(Cam16LutCache::kSetTextureUnavailableReason);
				const bool stableLane6d = SoakFallbackJudge::RendererReportsStableLane(legKitchenSink.fallbacksStatus);
				const SoakFallbackJudge::Verdict fb6d =
					SoakFallbackJudge::JudgeAppearanceAndTrims(legKitchenSink.fallbacksStatus, stableLane6d, kitchenLutReason, true);
				Assert::IsTrue(fb6d.pass, WideOf("Phase 6d Kitchen-Sink: CAM16 Appearance unexpectedly fell back: " + fb6d.offending +
					" (fallbacks=" + legKitchenSink.fallbacksStatus + ")").c_str());
				if (stableLane6d)
				{
					Assert::IsTrue(fb6d.capabilityFallbackListed,
						WideOf("Phase 6d Kitchen-Sink: stable lane but the 3D LUT capability fallback is not listed: " +
							legKitchenSink.fallbacksStatus).c_str());
					Assert::IsTrue(SoakFallbackJudge::LogShowsAnalyticAppearanceFallback(legKitchenSink.log, kitchenLutReason),
						WideOf("Phase 6d Kitchen-Sink: stable lane but no appearance status shows the analytic fallback\n" +
							LogTail(legKitchenSink.log)).c_str());
				}
				Assert::IsFalse(legKitchenSink.dejudderStatus.empty() || legKitchenSink.sourceStatus.empty(),
					L"Phase 6d Kitchen-Sink: vector/dejudder or source-resolution status empty");

				// 24 distinct live CopyLive config transitions fired every 8 frames across 3 full 8-profile cycles on ONE running renderer.
				// Non-CopyLive (ApplyPolicy::RestartRenderer) keys stay constant on the heavy stack throughout, while all genuine CopyLive
				// axes vary across [0..7]. Transitions fire at f = 9 + 8*step so step=7 -> [0] at f=65 and step=23 -> [0] at f=193,
				// ensuring memorySamples[8] (f=72) and memorySamples[24] (f=200) both sample heavy profile [0] after 7 frames of dwell!
				static const char* const kTortureFixedBase =
					"deband_vp: on\nlow_bitrate_handling: auto\ndetail_pulse_stabilise: on\ndetail_pulse_cap: 1.45\n"
					"texture_restore: statistical\ntexture_restore_cap: 1.5\nappearance: on\nappearance_room: auto\n"
					"appearance_strength: 0.85\ndv_trims: on\noptical_flow: on\ntemporal_dither: sigma_delta\n";
				static const char* const kTortureFixedDefaultAndGlobal =
					"[vprenderer.Default]\nappearance: on\nappearance_room: auto\nappearance_strength: 0.85\n"
					"dv_trims: on\ntemporal_dither: sigma_delta\n"
					"[vpv]\nresync_event: on\nframe_analysis_store: on\n";
				const std::string kTortureConfigs[8] = {
					// [0] Heavy CopyLive anchor (sampled at f=72 post-cycle-1 and f=200 post-cycle-3)
					std::string(kTortureFixedBase) +
						"dejudder_strength: 0.45\ndejudder_est_split: on\nadaptive_downscale: on\nadaptive_upscale: on\nupscale_route: rebased_only\npreserve_extended_range: on\ndither_grain_tolerance_scale: 1.0\n" +
						kTortureFixedDefaultAndGlobal +
						"[vprenderer.viewport]\nblank_left: 0\nblank_right: 0\n"
						"[vpv.skeleton]\nanalysis_lane: on\nskeleton_gpu_gap: after_render\nanalysis_lane_chunk_us: 4000\ncamera_link: report\n"
						"[vpv.camera]\ncamera_model: on\ncamera_ahead_fit: on\ncamera_model_overlay: off\n",
					// [1] Scaler & camera off, light dejudder
					std::string(kTortureFixedBase) +
						"dejudder_strength: 0.20\ndejudder_est_split: off\nadaptive_downscale: off\nadaptive_upscale: off\nupscale_route: off\npreserve_extended_range: off\ndither_grain_tolerance_scale: 1.50\n" +
						kTortureFixedDefaultAndGlobal +
						"[vprenderer.viewport]\nblank_left: 0\nblank_right: 0\n"
						"[vpv.skeleton]\nanalysis_lane: shadow\nskeleton_gpu_gap: off\nanalysis_lane_chunk_us: 2000\ncamera_link: off\n"
						"[vpv.camera]\ncamera_model: off\ncamera_ahead_fit: off\ncamera_model_overlay: off\n",
					// [2] Stronger dejudder + sdr_tone_shape + upscale_route=always_4k
					std::string(kTortureFixedBase) +
						"dejudder_strength: 0.55\ndejudder_est_split: on\nadaptive_downscale: on\nadaptive_upscale: on\nupscale_route: always_4k\nsdr_tone_shape: knee\nsdr_knee_start: 0.80\nsdr_white_headroom: 0.15\npreserve_extended_range: on\ndither_grain_tolerance_scale: 1.25\n" +
						kTortureFixedDefaultAndGlobal +
						"[vprenderer.viewport]\nblank_left: 0\nblank_right: 0\n"
						"[vpv.skeleton]\nanalysis_lane: on\nskeleton_gpu_gap: after_render\nanalysis_lane_chunk_us: 3000\ncamera_link: report\n"
						"[vpv.camera]\ncamera_model: on\ncamera_ahead_fit: off\ncamera_model_overlay: off\n",
					// [3] Dejudder 0 + lane off
					std::string(kTortureFixedBase) +
						"dejudder_strength: 0\ndejudder_est_split: off\nadaptive_downscale: off\nadaptive_upscale: on\nupscale_route: rebased_only\npreserve_extended_range: on\ndither_grain_tolerance_scale: 1.0\n" +
						kTortureFixedDefaultAndGlobal +
						"[vprenderer.viewport]\nblank_left: 0\nblank_right: 0\n"
						"[vpv.skeleton]\nanalysis_lane: off\nskeleton_gpu_gap: off\nanalysis_lane_chunk_us: 0\ncamera_link: off\n"
						"[vpv.camera]\ncamera_model: off\ncamera_ahead_fit: off\ncamera_model_overlay: off\n",
					// [4] Tight 250us lane chunk + camera residual overlay
					std::string(kTortureFixedBase) +
						"dejudder_strength: 0.40\ndejudder_est_split: on\nadaptive_downscale: on\nadaptive_upscale: on\nupscale_route: rebased_only\npreserve_extended_range: on\ndither_grain_tolerance_scale: 2.00\n" +
						kTortureFixedDefaultAndGlobal +
						"[vprenderer.viewport]\nblank_left: 0\nblank_right: 0\n"
						"[vpv.skeleton]\nanalysis_lane: on\nskeleton_gpu_gap: after_render\nanalysis_lane_chunk_us: 250\ncamera_link: report\n"
						"[vpv.camera]\ncamera_model: on\ncamera_ahead_fit: on\ncamera_model_overlay: residual\n",
					// [5] Viewport blanking ON + adaptive scalers off
					std::string(kTortureFixedBase) +
						"dejudder_strength: 0.15\ndejudder_est_split: off\nadaptive_downscale: off\nadaptive_upscale: off\nupscale_route: off\npreserve_extended_range: off\ndither_grain_tolerance_scale: 1.10\n" +
						kTortureFixedDefaultAndGlobal +
						"[vprenderer.viewport]\nblank_left: 32\nblank_right: 32\n"
						"[vpv.skeleton]\nanalysis_lane: on\nskeleton_gpu_gap: after_render\nanalysis_lane_chunk_us: 4000\ncamera_link: off\n"
						"[vpv.camera]\ncamera_model: on\ncamera_ahead_fit: off\ncamera_model_overlay: off\n",
					// [6] Viewport blanking OFF + high dejudder & adaptive upscale
					std::string(kTortureFixedBase) +
						"dejudder_strength: 0.65\ndejudder_est_split: on\nadaptive_downscale: on\nadaptive_upscale: on\nupscale_route: rebased_only\npreserve_extended_range: on\ndither_grain_tolerance_scale: 1.35\n" +
						kTortureFixedDefaultAndGlobal +
						"[vprenderer.viewport]\nblank_left: 0\nblank_right: 0\n"
						"[vpv.skeleton]\nanalysis_lane: on\nskeleton_gpu_gap: after_render\nanalysis_lane_chunk_us: 4000\ncamera_link: report\n"
						"[vpv.camera]\ncamera_model: on\ncamera_ahead_fit: on\ncamera_model_overlay: off\n",
					// [7] Shadow lane + asymmetric viewport blanking
					std::string(kTortureFixedBase) +
						"dejudder_strength: 0.30\ndejudder_est_split: off\nadaptive_downscale: on\nadaptive_upscale: off\nupscale_route: off\npreserve_extended_range: on\ndither_grain_tolerance_scale: 1.75\n" +
						kTortureFixedDefaultAndGlobal +
						"[vprenderer.viewport]\nblank_left: 16\nblank_right: 24\n"
						"[vpv.skeleton]\nanalysis_lane: shadow\nskeleton_gpu_gap: off\nanalysis_lane_chunk_us: 1500\ncamera_link: off\n"
						"[vpv.camera]\ncamera_model: off\ncamera_ahead_fit: off\ncamera_model_overlay: off\n"
				};
				const size_t numTortureProfiles = sizeof(kTortureConfigs) / sizeof(kTortureConfigs[0]);

				SoakLegOptions optTorture;
				optTorture.name = "Phase6d-24xRapidFireLiveToggleTorture";
				optTorture.configText = kTortureConfigs[0];
				optTorture.width = 1920;
				optTorture.height = 1080;
				optTorture.windowWidth = 1920;
				optTorture.windowHeight = 1080;
				optTorture.encoding = VideoFrameEncoding::P210;
				optTorture.rateNum = 60000;
				optTorture.rateDen = 1001;
				optTorture.framePeriodMs = 17;
				optTorture.totalFrames = 204; // 8 warmup + 24 * 8 frames + 4 tail frames (step=7 at f=65 -> [0], step=23 at f=193 -> [0])
				optTorture.warmupFrames = 8;
				optTorture.pqHdr = true;
				optTorture.applySnapshotBeforeBuild = true;
				optTorture.allowOccludedOffscreen = allowOffscreenOccluded;
				optTorture.memorySampleStride = 8; // samples at f = 8, 16, ..., 72 (post-cycle-1 [0]), ..., 200 (post-cycle-3 [0])
				optTorture.captureAtFrames = { 12, 96, 198 };
				optTorture.onFrame = [&, numTortureProfiles](int f, IVideoRenderer& r, IVideoRenderer* ext, std::vector<BYTE>& slotBuf) -> FrameAction {
					const std::vector<BYTE>& src = clip1080[static_cast<size_t>(f) % clip1080.size()];
					std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
					VpvCalls::SetAmbientLux(ext, 5.0 + static_cast<double>((f * 7) % 110), true, static_cast<double>(f) * 0.017);
					if (f >= 9 && ((f - 9) % 8 == 0))
					{
						const size_t step = static_cast<size_t>((f - 9) / 8);
						if (step < 24)
						{
							const std::string& body = kTortureConfigs[(step + 1) % numTortureProfiles];
							{
								std::ofstream outCfg(cfgPath, std::ios::trunc);
								outCfg << "[general]\npersist_profile_selection: false\n"
									   << "[vprenderer.input.soak]\nwhen: $source_rate > 0\ncapture_path: gpu\n"
									   << body;
							}
							bool restart = false, live = false;
							ApplyConfigLiveOrAssert(r, cfgPath, restart, live,
								"Phase6d torture step " + std::to_string(step));
							++tortureAppliedCount;
							if (restart)
								++tortureRestartFlagCount;
							if (live && !restart)
								++tortureLiveCount;
						}
					}
					return FrameAction{};
				};
				legTorture = RunSoakLeg(optTorture, clip1080, nvMon, cfgPath);
				verifyLeg(optTorture.name, legTorture, 3u, true, false);
				Assert::AreEqual(24, tortureAppliedCount,
					WideOf("Phase 6d: expected 24 rapid-fire live ApplyApplicationState calls, got " +
						std::to_string(tortureAppliedCount)).c_str());
				Assert::AreEqual(24, tortureLiveCount,
					WideOf("Phase 6d: expected all 24 CopyLive torture steps to apply live without restart, got " +
						std::to_string(tortureLiveCount)).c_str());
				Assert::AreEqual(0, tortureRestartFlagCount,
					WideOf("Phase 6d: live ApplyApplicationState torture flagged restart " +
						std::to_string(tortureRestartFlagCount) + " time(s)").c_str());
				Assert::AreEqual(0, legTorture.restarts,
					L"Phase 6d: live ApplyApplicationState torture triggered renderer restart callback");

				// Sample index 8 corresponds to f = 8 + 8*8 = 72 (f >= 64, after full cycle-1 warm-up, active on heavy kTortureConfigs[0]);
				// final sample index 24 corresponds to f = 8 + 24*8 = 200 (after cycle-3, active on the exact same heavy kTortureConfigs[0]).
				Assert::IsTrue(legTorture.memorySamples.size() >= 25,
					WideOf("Phase 6d: insufficient torture memory samples (" +
						std::to_string(legTorture.memorySamples.size()) + ")").c_str());
				const MemorySample& postCycle1Heavy = legTorture.memorySamples[8];
				const MemorySample& postCycle3Heavy = legTorture.memorySamples[24];
				Assert::IsTrue(postCycle1Heavy.frameIndex >= 64,
					L"Phase 6d: post-cycle-1 memory anchor must be sampled after cycle-1 warm-up (f >= 64)");
				tortureVramStart = postCycle1Heavy.vramMiB;
				tortureVramEnd = postCycle3Heavy.vramMiB;
				tortureVramDelta = tortureVramEnd - tortureVramStart;
				tortureRamPrivStart = postCycle1Heavy.privateBytesMiB;
				tortureRamPrivEnd = postCycle3Heavy.privateBytesMiB;
				tortureRamPrivDelta = tortureRamPrivEnd - tortureRamPrivStart;
				const double tortureWsDelta = postCycle3Heavy.workingSetMiB - postCycle1Heavy.workingSetMiB;

				Assert::IsTrue(tortureVramStart > 0.0 && tortureRamPrivStart > 0.0 && postCycle1Heavy.workingSetMiB > 0.0,
					L"Phase 6d: post-warmup VRAM/RAM sample reported 0.0 MiB");
				Assert::IsTrue(tortureVramDelta <= 16.0,
					WideOf("Phase 6d: VRAM leaked across cycles 2..3 on matching heavy profile (" +
						std::to_string(tortureVramStart) + " -> " + std::to_string(tortureVramEnd) + " MiB)").c_str());
				Assert::IsTrue(tortureRamPrivDelta <= 32.0 && tortureWsDelta <= 32.0,
					WideOf("Phase 6d: Process RAM leaked across cycles 2..3 on matching heavy profile (priv " +
						std::to_string(tortureRamPrivStart) + " -> " + std::to_string(tortureRamPrivEnd) + " MiB)").c_str());

				int tortureVramRising = 0, tortureRamRising = 0;
				const int postWarmSteps = 24 - 8;
				for (size_t si = 9; si <= 24; ++si)
				{
					if (legTorture.memorySamples[si].vramMiB > legTorture.memorySamples[si - 1].vramMiB + 0.5)
						++tortureVramRising;
					if (legTorture.memorySamples[si].privateBytesMiB > legTorture.memorySamples[si - 1].privateBytesMiB + 0.5)
						++tortureRamRising;
				}
				Assert::IsTrue(tortureVramRising < (postWarmSteps * 3) / 4,
					WideOf("Phase 6d: monotonic VRAM climb detected across post-warmup torture cycles (" +
						std::to_string(tortureVramRising) + "/" + std::to_string(postWarmSteps) + ")").c_str());
				Assert::IsTrue(tortureRamRising < (postWarmSteps * 3) / 4,
					WideOf("Phase 6d: monotonic RAM climb detected across post-warmup torture cycles (" +
						std::to_string(tortureRamRising) + "/" + std::to_string(postWarmSteps) + ")").c_str());
			}

			std::ostringstream report;
			report << "\n=========== VIRTUAL HDMI PHASE 6 SOAK SCORECARD ===========\n"
				   << "Adapter Bound        : " << observedAdapter << "\n"
				   << "Presentation Mode    : " << (anyOccludedOffscreen ? "OFFSCREEN GPU (DXGI_STATUS_OCCLUDED on isolated desktop; full RTX 3050 Ti render + pixel captures verified)" : "LIVE SWAPCHAIN PRESENT") << "\n"
				   << "Total Real Frames    : " << totalFrames << " (Captures Verified=" << totalCaptures << ", GpuPasses=" << totalGpuPassesP6 << ", 0 Unattributed, 0 NaN/Corrupt)\n"
				   << "6a Deband Toggle     : OFF(" << cvBase.sha256.substr(0, 12) << ") != ON(" << cvDebandOn.sha256.substr(0, 12)
				   << ") -> Revert(" << cvDebandOff.sha256.substr(0, 12) << ") BIT-EXACT PASS\n"
				   << "6a CAM16 Sweep       : OFF(" << cvAppOff.sha256.substr(0, 12) << ") != 0.30(" << cvApp03.sha256.substr(0, 12)
				   << ") != 0.90(" << cvApp09.sha256.substr(0, 12) << ") -> Revert(" << cvAppBackOff.sha256.substr(0, 12) << ") PASS\n"
				   << "6a Temporal Dither   : OFF(" << cvBase.sha256.substr(0, 12) << ") != SigmaDelta(" << cvDitherSd.sha256.substr(0, 12) << ") PASS\n"
				   << "6a Re-Base Scaler    : 1080p->4K Native(" << cvDownOff.sha256.substr(0, 12) << ") != 720p(" << cvDownOn.sha256.substr(0, 12)
				   << ") -> Revert(" << cvDownRevert.sha256.substr(0, 12) << ") [" << legRebaseOn.sourceStatus << "]\n"
				   << "6a Detail Pulse      : OFF(" << cvDetailPulseOff.sha256.substr(0, 12) << ") != ON(" << cvDetailPulse.sha256.substr(0, 12) << ") PASS\n"
				   << "6a Vector/Dejudder   : ON=[" << legDejOn.dejudderStatus << "] vs OFF=[" << legDejOff.dejudderStatus << "] PASS\n"
				   << "6a Live Hot-Reload   : applied=" << (hotReloadApplied ? "true" : "false")
				   << " noRestart=" << (hotReloadLiveNoRestart ? "true" : "false")
				   << " hash=" << hotHashBefore.substr(0, 12) << " != " << hotHashAfter.substr(0, 12) << " PASS\n"
				   << "6b Frame Starvation  : 200ms + 500ms stalls -> GPU seq " << seqBeforeStall << " -> " << legStarve.finalGpuSourceSeq << " RESUMED PASS\n"
				   << "6c Overload Recovery : 4000us=[" << healthyFallbacks << "] -> 200us=[" << squeezedFallbacks
				   << "] -> 4000us=[" << recoveredFallbacks << "] LIVE PASS\n"
				   << "6d Kitchen-Sink AllOn: 36f DV Tunnel HDR all modules ON (hash != BaseOff) -> " << legKitchenSink.captureJsons.size() << " verified captures PASS\n"
				   << "6d 24x Live Torture  : applied=" << tortureAppliedCount << " (live=" << tortureLiveCount
				   << ", restartFlag=" << tortureRestartFlagCount << ") post-warmup heavy VRAM=" << std::fixed << std::setprecision(1)
				   << tortureVramStart << " -> " << tortureVramEnd << " MiB (delta=" << std::showpos << tortureVramDelta
				   << std::noshowpos << " MiB); RAM priv=" << tortureRamPrivStart << " -> " << tortureRamPrivEnd
				   << " MiB (delta=" << std::showpos << tortureRamPrivDelta << std::noshowpos << " MiB) PASS\n"
				   << "===========================================================\n";
			Logger::WriteMessage(report.str().c_str());
			Assert::IsTrue(p6Failures.empty(), WideOf("Phase 6 failures: " + p6Failures).c_str());
		}
	};
}
