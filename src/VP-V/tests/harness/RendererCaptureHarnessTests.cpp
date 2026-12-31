#include "pch.h"
#include <VP-V/core/DelayBudgetLadder.h>   // VP-V delay budget (the ladder test)
#include <VP-V/core/OriginalPathway.h>   // the Original pathway override table (slot-off test)
#include <VP-V/core/SlotRegistry.h>   // the slot table and which switches are honoured
#include <VP-V/tests/SlotOverrideLayout.h>   // where the slot-off test writes each override (CPU-checked)
#include <VP-V/core/lib/FileFrameTiming.h>
#include <VP-V/abi/VpvHostCalls.h>   // the 22 former IVideoRenderer virtuals, through the extension interfaces (M2 P2)
#include <VP-V/abi/VpvPluginApi.h>
#include <VP-V/abi/VpvPluginGuard.h>
#include "VirtualHdmiSoakPreflight.h"
#include <wincodec.h>
#include <atlbase.h>
#include <d3d11.h>
#include <dxgi.h>
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "dwmapi.lib")
#include <dwmapi.h>
#include "CppUnitTest.h"

#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/FallbackStatus.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/abi/VpvActivityToastInterface.h>
#include <VP-V/modules/motion/estimation/MotionAhead.h>
#include <VP-V/modules/motion/estimation/NvOpticalFlow.h>
#include <VP-V/tests/SettingsTestSupport.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/tests/support/BaselineRenderer.h>
#include <VP-V/modules/input/signal/VpvDolbyVisionTunnelFormatter.h>   // PKG-INA1: the DM-loss fixture precondition
#include <VP-V/modules/input/capture/GpuRgbUnpack.h>   // X1: the kernel texture's repr (the expected value of the repeat test)

#include <DisplayMode.h>
#include <DisplayWindowGeometry.h>
#include <IRenderer.h>
#include <ITimingClock.h>
#include <VideoFrame.h>
#include <VideoState.h>
#include <vprenderer/LibplaceboRendererPluginApi.h>
#include <ConfigFile.h>
#include <UnifiedProfileRuntime.h>
#include <VP-V/core/RateBounds.h>
#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/modules/input/queue_timing/QueueLookahead.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <functional>
#include <cstring>
#include <set>
#include <sstream>
#include <map>
#include <random>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <VP-V/tests/support/DolbyVisionTunnelSender.h>
#include <VP-V/tests/support/CpuSampleProfiler.h>
#include <VP-V/modules/input/signal/dv_loopback/DvLoopbackPattern.h>
#include <VP-V/modules/input/signal/dv_loopback/DvCaptureContainer.h>
#include <VP-V/modules/control/diagnostics/RawCaptureCorpus.h>
#include <VP-V/core/lib/DolbyVisionTunnelSourceState.h>
#include <HDRData.h>
#include <VP-V/modules/output/calibration_lut/calibration/CalibrationController.h>
#include <VP-V/modules/output/calibration_lut/calibration/CalibrationSimulation.h>
#include <VP-V/modules/output/calibration_lut/pattern_lib/PatternCodes.h>
#include <VP-V/tests/support/RealClipLibrary.h>   // B3 real-clip acceptance (decoded clip frames into the harness)
using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// capture_path (owner 2026-10-13): the shipped VP renderer DLL driven like the
// player drives it, with fake DeckLink frames (moving synthetic V210 / UYVY at
// 59.94 Hz through OnVideoFrame), a rule selecting the low-latency input
// profile, and its log read back to see which capture path ran. Hardware
// only (VP_TEST_GPU=hardware): the renderer opens the real GPU, a swapchain on
// a small off-screen window.
namespace
{
	// The primary display's exact refresh (e.g. 59.940 or 119.88), not the rounded integer
	// EnumDisplaySettings reports: the display configuration's rational rate for the active
	// path whose source is the primary monitor (source mode at 0,0), else the DWM composition
	// rate, else the rounded mode frequency, else 60.
	double ExactMonitorHz()
	{
		UINT32 pathCount = 0, modeCount = 0;
		if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) == ERROR_SUCCESS && pathCount > 0)
		{
			std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
			std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
			if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) == ERROR_SUCCESS)
			{
				for (UINT32 i = 0; i < pathCount; ++i)
				{
					const UINT32 sourceIndex = paths[i].sourceInfo.modeInfoIdx;
					if (sourceIndex >= modeCount || modes[sourceIndex].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
						continue;
					const POINTL position = modes[sourceIndex].sourceMode.position;
					if (position.x != 0 || position.y != 0)
						continue;
					const DISPLAYCONFIG_RATIONAL rate = paths[i].targetInfo.refreshRate;
					if (rate.Numerator > 0 && rate.Denominator > 0)
						return static_cast<double>(rate.Numerator) / static_cast<double>(rate.Denominator);
				}
			}
		}
		DWM_TIMING_INFO timing{};
		timing.cbSize = sizeof(timing);
		if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &timing)) && timing.rateRefresh.uiDenominator > 0 &&
			timing.rateRefresh.uiNumerator > 0)
			return static_cast<double>(timing.rateRefresh.uiNumerator) / static_cast<double>(timing.rateRefresh.uiDenominator);
		DEVMODEW mode{};
		mode.dmSize = sizeof(mode);
		if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1)
			return static_cast<double>(mode.dmDisplayFrequency);
		return 60.0;
	}
}

namespace
{
	std::mutex g_logMutex;
	std::vector<std::string> g_log;

	void __cdecl CaptureLog(const char* message)
	{
		std::lock_guard<std::mutex> guard(g_logMutex);
		g_log.emplace_back(message ? message : "");
		// Diagnostics: VP_TEST_LOG_FILE also appends every line to a file, flushed
		// per line, so the last lines survive a crash of the test host.
		static FILE* file = [] {
			char* v = nullptr;
			size_t n = 0;
			FILE* f = nullptr;
			if (_dupenv_s(&v, &n, "VP_TEST_LOG_FILE") == 0 && v && v[0]) fopen_s(&f, v, "a");
			std::free(v);
			return f;
		}();
		if (file)
		{
			fprintf(file, "%s\n", message ? message : "");
			fflush(file);
		}
	}

	struct Callback : IRendererCallback
	{
		std::atomic<int> state{ -1 };
		void OnRendererState(RendererState s, uint32_t) override { state = static_cast<int>(s); }
		void OnRendererDetailString(const CString&, uint32_t) override {}
	};

	// The frames' source buffer (DeckLink's frame object stands here): VP
	// takes references while it holds a frame; the ring keeps the bytes.
	struct SourceBuffer : IUnknown
	{
		static constexpr uint32_t kAliveMagic = 0x56505642u;
		static std::atomic<int>& UafCounter()
		{
			static std::atomic<int> counter{ 0 };
			return counter;
		}
		std::atomic<uint32_t> aliveMagic{ kAliveMagic };
		std::atomic<long> references{ 1 };
		~SourceBuffer()
		{
			aliveMagic.store(0u, std::memory_order_release);
		}
		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
		{
			if (riid == __uuidof(IUnknown)) { *out = this; AddRef(); return S_OK; }
			*out = nullptr;
			return E_NOINTERFACE;
		}
		ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++references); }
		ULONG STDMETHODCALLTYPE Release() override
		{
			if (aliveMagic.load(std::memory_order_acquire) != kAliveMagic)
				++UafCounter();
			return static_cast<ULONG>(--references);
		}
	};

	struct Clock : ITimingClock
	{
		timingclocktime_t TimingClockNow() override
		{
			LARGE_INTEGER now{};
			QueryPerformanceCounter(&now);
			return now.QuadPart;
		}
		timingclocktime_t TimingClockTicksPerSecond() const override
		{
			LARGE_INTEGER frequency{};
			QueryPerformanceFrequency(&frequency);
			return frequency.QuadPart;
		}
		const TCHAR* TimingClockDescription() override { return TEXT("test QPC"); }
	};

	bool OnHardware()
	{
		char* v = nullptr;
		size_t n = 0;
		const bool on = _dupenv_s(&v, &n, "VP_TEST_GPU") == 0 && v && std::string(v) == "hardware";
		std::free(v);
		return on;
	}

	bool EnvIs(const char* name, const char* want)
	{
		char* v = nullptr;
		size_t n = 0;
		const bool is = _dupenv_s(&v, &n, name) == 0 && v && std::string(v) == want;
		std::free(v);
		return is;
	}

	// VP_TEST_REQUIRE_GPU=1: a gate run that must exercise the GPU; a hardware test that would
	// skip fails instead.
	bool RequireGpu()
	{
		return EnvIs("VP_TEST_REQUIRE_GPU", "1") || EnvIs("VP_TEST_REQUIRE_ALL", "1");
	}

	// The hardware tests' guard: true when the test can run (VP_TEST_GPU=hardware). Otherwise,
	// under VP_TEST_REQUIRE_GPU=1 or VP_TEST_REQUIRE_ALL=1 the test fails; without it the test
	// logs the fixed marker "SKIP-NO-GPU <name>: ..." (searchable in the TRX) and returns false.
	bool RequireHardwareOrSkip(const char* name)
	{
		return HardwarePrerequisites::RequireOrSkip(
			HardwarePrerequisites::Kind::Gpu, name, OnHardware(), "VP_TEST_GPU is not hardware");
	}

	std::wstring HarnessWide(const std::string& text)
	{
		return std::wstring(text.begin(), text.end());
	}

	std::string Here()
	{
		char here[MAX_PATH] = {};
		HMODULE self = nullptr;
		GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCSTR>(&CaptureLog), &self);
		GetModuleFileNameA(self, here, MAX_PATH);
		const std::string binary(here);
		return binary.substr(0, binary.find_last_of("\\/") + 1);
	}

	// Deletes a folder and everything under it (the cold-cache measurement's private shader cache).
	void RemoveFolderTree(const std::string& folder)
	{
		WIN32_FIND_DATAA found;
		const HANDLE search = FindFirstFileA((folder + "\\*").c_str(), &found);
		if (search != INVALID_HANDLE_VALUE)
		{
			do
			{
				const std::string name = found.cFileName;
				if (name == "." || name == "..") continue;
				const std::string path = folder + "\\" + name;
				if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveFolderTree(path);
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

	// Letterbox bars (black rows at the top and bottom) in the V210 frames; 0 = none.
	int g_harnessBarRows = 0;
	// A picture for the V210 frames (10-bit luma codes, width x height; chroma neutral), the same
	// every frame; empty = the moving test pattern (2026-10-16: the chain test).
	std::vector<uint16_t> g_harnessLumaPicture;
	// The picture moving (2026-10-17, the mixed-screen rule test): shifted left by this many
	// pixels per content step (0 = still), except the top g_harnessLumaStaticRows rows (a static
	// overlay); g_harnessShotFrames > 0 adds a cut (the picture moved a third of the width on and a
	// brightness jump) every that many content steps.
	int g_harnessLumaShift = 0;
	int g_harnessLumaStaticRows = 0;
	int g_harnessShotFrames = 0;

	// One moving frame: vertical bars in luma, a chroma ramp, shifted by n.
	void FillV210(std::vector<BYTE>& frame, int width, int height, size_t rowBytes, int n)
	{
		for (int y = 0; y < height; ++y)
		{
			uint32_t* row = reinterpret_cast<uint32_t*>(frame.data() + rowBytes * y);
			const bool bar = y < g_harnessBarRows || y >= height - g_harnessBarRows;
			for (int pack = 0; pack < (width + 5) / 6; ++pack)
			{
				const bool picture = g_harnessLumaPicture.size() == static_cast<size_t>(width) * height;
				auto luma = [&](int x) {
					if (picture)
					{
						const bool moving = y >= g_harnessLumaStaticRows;
						long long sx = (std::min)(x, width - 1);
						// A cut moves the picture too (gate fix 2026-10-17): the latch fixes judge a
						// cut by the tile pattern's decorrelation, so a brightness jump alone is an
						// in-shot flash. Each shot starts a third of the width further on (an even
						// offset: a 2x upscale keeps its phase).
						const long long shotOffset = moving && g_harnessShotFrames > 0 ?
							static_cast<long long>((n / g_harnessShotFrames) % 3) * ((width / 3) & ~1) : 0;
						if (moving && (g_harnessLumaShift != 0 || shotOffset != 0))
						{
							sx = (sx + static_cast<long long>(g_harnessLumaShift) * n + shotOffset) % width;
							if (sx < 0) sx += width;
						}
						int value = g_harnessLumaPicture[static_cast<size_t>(y) * width + static_cast<size_t>(sx)];
						if (moving && g_harnessShotFrames > 0)
						{
							static const int cut[3] = { 0, 100, -100 };
							value = (std::min)(1000, (std::max)(16, value + cut[(n / g_harnessShotFrames) % 3]));
						}
						return static_cast<uint32_t>(value);
					}
					return bar ? 64u : static_cast<uint32_t>(64 + ((x + 4 * n) / 32 % 2) * 700 + (y % 64)); };
				auto chroma = [&](int x) { return bar || picture ? 512u : static_cast<uint32_t>(512 + ((x + y) % 128) - 64); };
				const int x = pack * 6;
				row[pack * 4 + 0] = chroma(x) | (luma(x) << 10) | (chroma(x + 1) << 20);
				row[pack * 4 + 1] = luma(x + 1) | (chroma(x + 2) << 10) | (luma(x + 2) << 20);
				row[pack * 4 + 2] = chroma(x + 3) | (luma(x + 3) << 10) | (chroma(x + 4) << 20);
				row[pack * 4 + 3] = luma(x + 4) | (chroma(x + 5) << 10) | (luma(x + 5) << 20);
			}
		}
	}

	// Packed RGB (R12B / R12L / r210): a moving byte pattern (any bytes are
	// legal codes; the content only has to change from frame to frame).
	void FillPackedRgb(std::vector<BYTE>& frame, int height, size_t rowBytes, int n)
	{
		for (int y = 0; y < height; ++y)
			for (size_t x = 0; x < rowBytes; ++x)
				frame[static_cast<size_t>(y) * rowBytes + x] = static_cast<BYTE>(x * 7 + y * 3 + n * 5);
	}

	void FillUyvy(std::vector<BYTE>& frame, int width, int height, size_t rowBytes, int n)
	{
		for (int y = 0; y < height; ++y)
		{
			BYTE* row = frame.data() + rowBytes * y;
			for (int x = 0; x < width; x += 2)
			{
				const BYTE luma = static_cast<BYTE>(16 + ((x + 4 * n) / 32 % 2) * 180 + (y % 16));
				row[x * 2 + 0] = static_cast<BYTE>(128 + ((x + y) % 64) - 32);
				row[x * 2 + 1] = luma;
				row[x * 2 + 2] = static_cast<BYTE>(128 - ((x + y) % 64) + 32);
				row[x * 2 + 3] = luma;
			}
		}
	}

	struct DllVramUsersCounts
	{
		bool ok = false;
		size_t users = 0;
		size_t unpopulated = 0;
	};

	inline DllVramUsersCounts QueryDllVramUsersCounts(HMODULE dll)
	{
		DllVramUsersCounts out;
		if (!dll)
			return out;
		using CountsFn = int(__cdecl*)(size_t*, size_t*);
		const auto fn = reinterpret_cast<CountsFn>(
			GetProcAddress(dll, "VideoProcessorLibplaceboVramUsersCountsForTest"));
		if (!fn)
			return out;
		out.ok = fn(&out.users, &out.unpopulated) != 0;
		return out;
	}

	struct RunResult
	{
		bool created = false, presented = false;
		DllVramUsersCounts vramUsersAfterTeardown;
		// Run(..., stopWhenLogged): the seconds since the frame loop started when that text was first
		// logged (-1: it never was, the run lasted its full `seconds`).
		double stopSeenSeconds = -1.0;
		// Part B0: source pacing diagnostics (max lateness > 0.5 * period = test INVALID / RED).
		double sourcePeriodMs = 0.0;
		double maxSourceLatenessMs = 0.0;
		double p95SourceLatenessMs = 0.0;
		size_t framesSent = 0;
		size_t framesLateHalfPeriod = 0;
		std::vector<std::string> log;
		std::string dejudderStatus, presentationStatus;   // the stats lines at the end
		std::string ledStatus;   // the crash state's LED drive line (GetLedDriveStatus)
		std::string fallbacksStatus;   // r6 fix 7: "Fallbacks engaged: ..." (GetFallbacksStatus)
		std::string sourceStatus;   // the crash state's source resolution line (Stage 12)
		std::string skeletonStatus;   // VpvCalls::GetModuleStatus(extension, "vp", ...) skeleton=... line
		std::string cameraStatus;     // VpvCalls::GetModuleStatus(extension, "vp", ...) camera=... value (empty when absent)
		std::string captureMetadata;   // the rendered-output capture's JSON sidecar (plan->captureAtSeconds)
		// test/dv-synthetic 2026-10-24: every capture's sidecar, in completion order (plan->captureTimes).
		std::vector<std::string> captureMetadataList;
		// Sampled once per sent frame through the second half of the run: the renderer's queue depth
		// (GetFrameQueueSize) and its capture-to-output delay (ExitLatencyMs).
		std::vector<size_t> queueDepths;
		std::vector<double> exitLatencyMs;
		// Sampled once per sent frame through the whole run (render-ahead latency trend):
		// seconds since the start, ExitLatencyMs, the queue depth and the dropped-frame count.
		struct TrendSample { double seconds; double exitLatencyMs; size_t queueDepth; uint64_t dropped; };
		std::vector<TrendSample> trend;
		bool Logged(const std::string& text) const
		{
			for (const std::string& line : log)
				if (line.find(text) != std::string::npos) return true;
			return false;
		}
		// PKG-INA1: both texts on ONE log line (a "Fallbacks engaged: " heading names its rows on its own line).
		bool LoggedOnOneLine(const std::string& a, const std::string& b) const
		{
			for (const std::string& line : log)
				if (line.find(a) != std::string::npos && line.find(b) != std::string::npos) return true;
			return false;
		}
		// PKG-INA1 T3: the last DV black episode ("presenting black" followed by "trusted DV picture restored") and
		// whether a "Fallbacks engaged: " heading naming "Dolby Vision metadata (" was logged inside it. PlanOutputs runs
		// before RenderLocked, so the engaging heading of the first black frame comes just BEFORE that frame's "presenting
		// black" line, and the releasing heading just before "restored": the episode is counted from the previous trusted
		// picture (or the DV lock, whichever is later) to the restore line.
		struct DvBlackEpisode { bool found = false, listed = false; size_t begin = 0, black = 0, restore = 0; };
		DvBlackEpisode LastDvBlackEpisode() const
		{
			DvBlackEpisode e;
			const size_t none = static_cast<size_t>(-1);
			size_t black = none;
			for (size_t i = 0; i < log.size(); ++i)
			{
				if (log[i].find("Dolby Vision transition: presenting black") != std::string::npos)
					black = i;
				else if (black != none && log[i].find("Dolby Vision transition: trusted DV picture restored") != std::string::npos)
				{
					e.found = true;
					e.black = black;
					e.restore = i;
					black = none;
				}
			}
			if (!e.found)
				return e;
			for (size_t i = 0; i < e.black; ++i)
				if (log[i].find("Dolby Vision transition: trusted") != std::string::npos ||
					log[i].find("Dolby Vision RGB tunnel: CRC-validated") != std::string::npos)
					e.begin = i + 1;
			for (size_t i = e.begin; i < e.restore && !e.listed; ++i)
				e.listed = log[i].find("Fallbacks engaged: ") != std::string::npos &&
					log[i].find("Dolby Vision metadata (") != std::string::npos;
			return e;
		}
		std::wstring Tail() const
		{
			std::string text;
			for (size_t i = log.size() > 25 ? log.size() - 25 : 0; i < log.size(); ++i) text += log[i] + "\n";
			return std::wstring(text.begin(), text.end());
		}
		// vector_demand (on by default): the vector engine runs whenever any consumer wants vectors (source
		// monitor, entrance segment, output dither, grain map, ...), also under libplacebo smooth motion for
		// the analysis consumers (owner-agreed exception). "De-judder: motion estimated" therefore no longer
		// means that VP's de-judder or interpolation ran. Where VP must not synthesise motion, check that
		// instead: no de-judder active, no interpolation, and any estimate is the vector engine's forward
		// analysis estimate (its status line names it). Empty = no violation.
		std::string VpMotionSynthesisViolations() const
		{
			std::string v;
			if (Logged("De-judder: active")) v += "the de-judder was active; ";
			if (Logged("Interpolation: interpolating")) v += "VP interpolated; ";
			if (Logged("Interpolation timeline: engaged")) v += "the interpolation timeline engaged; ";
			if (Logged("De-judder: motion estimated") && !Logged("Vector engine: on (forward)"))
				v += "motion estimated without the vector engine's analysis serving a consumer; ";
			return v;
		}
	};

	// dv_tunnel_gpu_unpack (2026-10-16): a Dolby Vision tunnel signal. The frames
	// are the given r210 pictures (FrameStep::content picks one, modulo the count),
	// each exactly BytesPerFrame long.
	bool g_harnessDolbyVision = false;
	std::vector<std::vector<BYTE>> g_harnessDvFrames;
	// test/dv-synthetic 2026-10-24: a PQ BT.2020 source that is not a tunnel (an LLDV-like
	// V210 signal as VP sees it after newlldv's inference): mastering / MaxCLL nits, 0 = off
	// (the harness's SDR / Rec.709 state).
	double g_harnessPqSourceNits = 0.0;

	// The harness's frame size (1080p unless a test sets it; the 4K stress run).
	int g_harnessWidth = 1920, g_harnessHeight = 1080;
	// The window (the output) off the screen: 640 x 360 unless a test sets it.
	int g_harnessWindowWidth = 640, g_harnessWindowHeight = 360;
	// The queue target (0: 4 for film, 3 otherwise) and, as the app does, the profile snapshot
	// applied before Build (the queue profile reaches the renderer that way).
	size_t g_harnessQueueTarget = 0;
	// VP-V delay budget (ADR-0020): the total delay the app sends (SetQueueDelayBudget); 0 = none.
	int g_harnessDelayBudgetMs = 0;
	// The renderer's FIFO capacity (queue_size); 8 unless a test sets it (the delay ladder: 60p holds ~12).
	size_t g_harnessQueueCapacity = 8;
	// Another renderer DLL to run instead of this build's (the byte-identity test against the r6
	// baseline build); empty = this build's.
	std::string g_harnessRendererDll;
	// Plain configuration: Run writes only [general] and `extra` (no input-profile section, no capture_path
	// line, no $source_rate rule), for a renderer whose config schema predates them (Original = Bill test).
	bool g_harnessPlainConfig = false;
	// Bug hunt 3 F7: the active-picture look-ahead given to the renderer after Build, as the
	// app does (-1: not called; the renderer's own 0). g_harnessLookaheadAutomatic: told as automatic.
	int g_harnessActivePictureLookahead = -1;
	bool g_harnessLookaheadAutomatic = false;
	bool g_harnessApplySnapshot = false;
	// Shader profile sections the run selects after Build (e.g. "standard.sigma_delta";
	// their [shader.*] sections go in the configuration's extra text).
	std::vector<std::string> g_harnessShaderProfiles;
	bool g_harnessShadersSelected = false;
	// On-screen window mode for Run(): -1 = VP_TEST_HARNESS_FULLSCREEN (1 = fullscreen), 0 =
	// windowed, 1 = fullscreen. A test that runs both modes (OnScreenModes) sets it per pass.
	int g_harnessFullscreen = -1;
	// The folder (beside the test DLL) of the persistent shader cache Run() uses; empty = the shared
	// "vp-harness-shader-cache". A test that measures a COLD cache points it at a fresh folder.
	std::string g_harnessShaderCacheName;

	// Stream faults (owner 2026-10-14): what each captured frame does. The
	// default plan is the plain stream at the run's rate.
	struct FrameStep
	{
		bool send = true;                // false = the capture missed this frame
		int content = 0;                 // the picture: equal content = a bit-exact repeat
		int64_t timestampOffsetUs = 0;   // <= 0: the hardware timestamp earlier (jitter)
	};
	struct FramePlan
	{
		int rateNumerator = 0;           // the signal's rate (0 = the run's own)
		int rateDenominator = 1001;
		double paceScale = 1.0;          // < 1: the source clock runs fast (drift)
		// r6 fix 5: > 0 sends timed file frames (OnTimedVideoFrame, as a file player or an offline
		// render tool does) at this film rate (numerator / fileRateDenominator), the signal's mode
		// unchanged; pace them with paceScale.
		unsigned fileRateNumerator = 0;
		unsigned fileRateDenominator = 1;
		double resetAtSeconds = -1.0;    // an HDMI resync (renderer Reset) at this time
		double captureAtSeconds = -1.0;  // a rendered-output capture (VP-0133) at this time
		// T4 (2026-10-31): a captureAtSeconds request the renderer refuses ("requires an active VP
		// Renderer": start-up not finished) is asked again every 0.25 s until accepted or the run ends.
		bool retryRefusedCapture = false;
		// test/dv-synthetic 2026-10-24: more captures, one at each of these times (seconds); the
		// sidecars come back in RunResult::captureMetadataList.
		std::vector<double> captureTimes;
		std::function<FrameStep(int)> step;
		// Called once per loop iteration with the seconds since the start (automatic
		// calibration: patterns shown through the running renderer).
		std::function<void(IVideoRenderer&, double)> tick;
		// TD-11: Invoked as the first action of RunResources teardown, strictly BEFORE
		// renderer->Stop(), destroy(renderer), DestroyWindow(hwnd), and FreeLibrary(dll).
		std::function<void()> beforeTeardown;
		// Part B0: pre-render >= 8 frames BEFORE start = steady_clock::now() so the feed thread only sends.
		size_t preRenderCount = 0;
		// Part B0: when true, maxSourceLatenessMs > 0.5 * sourcePeriodMs fails the test as INVALID (RED).
		bool enforceSourceOnTime = false;
		// Wait for RENDERSTATE_RENDERING before sending n=0 so frame n=0 is deterministically sourceSequence=1
		// (no startup frames discarded before the render thread finishes initializing).
		bool waitForRendering = false;
		// Optional custom pre-render filler(buffer, width, height, rowBytes, contentIndex).
		std::function<void(std::vector<BYTE>&, int, int, size_t, int)> customFill;
	};

	// Every harness global and the environment variables the tests set, saved and restored
	// (HarnessScope, RAII), and reset to the defaults after every test (TEST_METHOD_CLEANUP), so a
	// test that fails half-way never leaves a 4K frame size, a DV stream, a forced unpack failure
	// or a screenshot folder to the next test.
	struct HarnessGlobals
	{
		int barRows = 0;
		std::vector<uint16_t> lumaPicture;
		int lumaShift = 0;
		int lumaStaticRows = 0;
		int shotFrames = 0;
		bool dolbyVision = false;
		std::vector<std::vector<BYTE>> dvFrames;
		double pqSourceNits = 0.0;
		int width = 1920, height = 1080;
		int windowWidth = 640, windowHeight = 360;
		size_t queueTarget = 0;
		int delayBudgetMs = 0;
		size_t queueCapacity = 8;
		std::string rendererDll;
		bool plainConfig = false;
		int activePictureLookahead = -1;
		bool lookaheadAutomatic = false;
		bool applySnapshot = false;
		std::vector<std::string> shaderProfiles;
		bool shadersSelected = false;
		int fullscreen = -1;
		std::string shaderCacheName;
	};

	HarnessGlobals CaptureHarnessGlobals()
	{
		HarnessGlobals g;
		g.barRows = g_harnessBarRows;
		g.lumaPicture = g_harnessLumaPicture;
		g.lumaShift = g_harnessLumaShift;
		g.lumaStaticRows = g_harnessLumaStaticRows;
		g.shotFrames = g_harnessShotFrames;
		g.dolbyVision = g_harnessDolbyVision;
		g.dvFrames = g_harnessDvFrames;
		g.pqSourceNits = g_harnessPqSourceNits;
		g.width = g_harnessWidth;
		g.height = g_harnessHeight;
		g.windowWidth = g_harnessWindowWidth;
		g.windowHeight = g_harnessWindowHeight;
		g.queueTarget = g_harnessQueueTarget;
		g.delayBudgetMs = g_harnessDelayBudgetMs;
		g.queueCapacity = g_harnessQueueCapacity;
		g.rendererDll = g_harnessRendererDll;
		g.plainConfig = g_harnessPlainConfig;
		g.activePictureLookahead = g_harnessActivePictureLookahead;
		g.lookaheadAutomatic = g_harnessLookaheadAutomatic;
		g.applySnapshot = g_harnessApplySnapshot;
		g.shaderProfiles = g_harnessShaderProfiles;
		g.shadersSelected = g_harnessShadersSelected;
		g.fullscreen = g_harnessFullscreen;
		g.shaderCacheName = g_harnessShaderCacheName;
		return g;
	}

	void RestoreHarnessGlobals(const HarnessGlobals& g)
	{
		g_harnessBarRows = g.barRows;
		g_harnessLumaPicture = g.lumaPicture;
		g_harnessLumaShift = g.lumaShift;
		g_harnessLumaStaticRows = g.lumaStaticRows;
		g_harnessShotFrames = g.shotFrames;
		g_harnessDolbyVision = g.dolbyVision;
		g_harnessDvFrames = g.dvFrames;
		g_harnessPqSourceNits = g.pqSourceNits;
		g_harnessWidth = g.width;
		g_harnessHeight = g.height;
		g_harnessWindowWidth = g.windowWidth;
		g_harnessWindowHeight = g.windowHeight;
		g_harnessQueueTarget = g.queueTarget;
		g_harnessDelayBudgetMs = g.delayBudgetMs;
		g_harnessQueueCapacity = g.queueCapacity;
		g_harnessRendererDll = g.rendererDll;
		g_harnessPlainConfig = g.plainConfig;
		g_harnessActivePictureLookahead = g.activePictureLookahead;
		g_harnessLookaheadAutomatic = g.lookaheadAutomatic;
		g_harnessApplySnapshot = g.applySnapshot;
		g_harnessShaderProfiles = g.shaderProfiles;
		g_harnessShadersSelected = g.shadersSelected;
		g_harnessFullscreen = g.fullscreen;
		g_harnessShaderCacheName = g.shaderCacheName;
	}

	// The window modes an on-screen test runs (render-ahead follow-up 2026-10-17):
	// VP_TEST_HARNESS_FULLSCREEN=1 fullscreen only, =both windowed then fullscreen, otherwise
	// windowed only. Each pass sets g_harnessFullscreen; the report names the mode.
	std::vector<int> OnScreenModes()
	{
		char* v = nullptr;
		size_t n = 0;
		const std::string value = _dupenv_s(&v, &n, "VP_TEST_HARNESS_FULLSCREEN") == 0 && v ? v : "";
		std::free(v);
		if (value == "both") return { 0, 1 };
		if (value == "1") return { 1 };
		return { 0 };
	}

	const char* OnScreenModeName(int fullscreen) { return fullscreen == 1 ? "fullscreen" : "windowed"; }

	// "De-judder: hold (<reason>; <n> holds since the last line, ...)" -> per reason, the holds
	// (the line is rate-limited, so the count, not the lines).
	std::map<std::string, long long> HoldCounts(const std::vector<std::string>& log)
	{
		std::map<std::string, long long> holds;
		for (const std::string& line : log)
		{
			const size_t at = line.find("De-judder: hold (");
			if (at == std::string::npos)
				continue;
			const size_t semi = line.find(';', at);
			if (semi == std::string::npos)
				continue;
			const long long count = std::atoll(line.c_str() + semi + 1);
			holds[line.substr(at + 17, semi - at - 17)] += count > 0 ? count : 1;
		}
		return holds;
	}

	const wchar_t* const kHarnessEnvironment[] = { L"VP_TEST_CAPTURE_UNPACK_FAIL", L"VP_TEST_HARNESS_BETA",
		L"VP_TEST_DV_UNPACK_FAIL", L"VP_TEST_SHADER_DIR", L"VP_HOOK_LIST_TRACE",
		L"VP_DEBUG_COMPUTE_ONCE", L"VP_TEST_ENTRANCE_ONCE_FALLBACK_EVERY",
		L"VP_TEST_SOURCE_MONITOR_DIGEST", L"VP_TEST_SHADER_CACHE_DIR",
		L"VP_TEST_RGB_UNPACK_FAIL",   // PKG-INA2: the forced native RGB GPU unpack failure
		L"VP_TEST_RGB_CPU_FAIL",      // X5 (B-FC2): the forced native RGB CPU conversion failure (throw:N / false:N)
		L"VP_TEST_ADAPTER" };

	bool HasHardwareNvidiaAdapter()
	{
		CComPtr<IDXGIFactory1> factory;
		if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) || !factory)
			return false;
		for (UINT i = 0;; ++i)
		{
			CComPtr<IDXGIAdapter1> adapter;
			if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND)
				break;
			DXGI_ADAPTER_DESC1 desc{};
			if (adapter && SUCCEEDED(adapter->GetDesc1(&desc)) &&
				desc.VendorId == 0x10DE && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
				return true;
		}
		return false;
	}

	// Both copies of the environment: the tests set these through the Win32 block
	// (SetEnvironmentVariable) and through the CRT (_putenv_s).
	void SetHarnessEnvironment(const wchar_t* name, const std::wstring* value)
	{
		if (value)
		{
			_wputenv_s(name, value->c_str());
			SetEnvironmentVariableW(name, value->c_str());
		}
		else
		{
			_wputenv_s(name, L"");
			SetEnvironmentVariableW(name, nullptr);
		}
	}

	class HarnessScope
	{
	public:
		HarnessScope() : globals(CaptureHarnessGlobals())
		{
			for (const wchar_t* name : kHarnessEnvironment)
			{
				const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
				if (size == 0)
				{
					environment.push_back(std::make_pair(false, std::wstring()));
					continue;
				}
				std::wstring value(size, L'\0');
				const DWORD got = GetEnvironmentVariableW(name, &value[0], size);
				value.resize(got < size ? got : size - 1);
				environment.push_back(std::make_pair(true, value));
			}
			// On hybrid-GPU machines running hardware tests with VP_TEST_ADAPTER unset, bind the discrete
			// NVIDIA adapter (0x10DE) so DXGI adapter 0 does not route onto an iGPU; ~HarnessScope restores it.
			if (OnHardware())
			{
				wchar_t buf[64] = {};
				const DWORD got = GetEnvironmentVariableW(L"VP_TEST_ADAPTER", buf, ARRAYSIZE(buf));
				if ((got == 0 || buf[0] == L'\0') && HasHardwareNvidiaAdapter())
				{
					const std::wstring nvidia = L"NVIDIA";
					SetHarnessEnvironment(L"VP_TEST_ADAPTER", &nvidia);
				}
			}
		}
		HarnessScope(const HarnessScope&) = delete;
		HarnessScope& operator=(const HarnessScope&) = delete;
		~HarnessScope()
		{
			RestoreHarnessGlobals(globals);
			for (size_t i = 0; i < environment.size(); ++i)
				SetHarnessEnvironment(kHarnessEnvironment[i], environment[i].first ? &environment[i].second : nullptr);
			ComputeOnce::RefreshFromEnvironment();
		}

	private:
		HarnessGlobals globals;
		std::vector<std::pair<bool, std::wstring>> environment;
	};

	void ResetHarnessDefaults()
	{
		RestoreHarnessGlobals(HarnessGlobals());
		for (const wchar_t* name : kHarnessEnvironment)
			SetHarnessEnvironment(name, nullptr);
		ComputeOnce::RefreshFromEnvironment();
	}

	// Releases what Run() created even when an Assert fails part-way (Asserts throw): the
	// renderer stopped and destroyed, then its window, so the next run starts clean.
	class RunResources
	{
	public:
		using Destroy = void(__cdecl*)(IVideoRenderer*);
		RunResources() = default;
		RunResources(const RunResources&) = delete;
		RunResources& operator=(const RunResources&) = delete;
		~RunResources()
		{
			try { Release(); }
			catch (...) {}
		}
		void SetModule(HMODULE module) { dll = module; }
		void SetWindow(HWND window) { hwnd = window; }
		void SetRenderer(IVideoRenderer* created, Destroy destroyFunction) { renderer = created; destroy = destroyFunction; }
		void SetBeforeTeardown(std::function<void()> hook) { beforeTeardown = std::move(hook); }
		void Started() { started = true; }
		void RunBeforeTeardownOnce()
		{
			if (beforeTeardown)
			{
				std::function<void()> hook = std::move(beforeTeardown);
				beforeTeardown = nullptr;
				hook();
			}
		}
		void ReleaseRenderer()
		{
			RunBeforeTeardownOnce();
			if (renderer)
			{
				if (started)
					renderer->Stop();
				if (destroy)
					destroy(renderer);
			}
			renderer = nullptr;
			started = false;
		}
		void Release()
		{
			RunBeforeTeardownOnce();
			ReleaseRenderer();
			if (hwnd)
				DestroyWindow(hwnd);
			hwnd = nullptr;
			if (dll)
			{
				const auto shutdownFn = reinterpret_cast<VideoProcessorLibplaceboShutdownFn>(
					GetProcAddress(dll, VP_LIBPLACEBO_SHUTDOWN_EXPORT));
				if (shutdownFn)
					shutdownFn();
				FreeLibrary(dll);
			}
			dll = nullptr;
		}

	private:
		HMODULE dll = nullptr;
		IVideoRenderer* renderer = nullptr;
		Destroy destroy = nullptr;
		bool started = false;
		HWND hwnd = nullptr;
		std::function<void()> beforeTeardown;
	};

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

	// TD-12 / TD-37: RAII environment variable guard.
	struct ScopedEnvVar
	{
		std::string name;
		bool hadPrevious = false;
		std::string previous;

		ScopedEnvVar(const char* envName, const std::string& value) : name(envName)
		{
			char* old = nullptr;
			size_t len = 0;
			if (_dupenv_s(&old, &len, name.c_str()) == 0 && old != nullptr)
			{
				hadPrevious = true;
				previous = old;
			}
			std::free(old);
			SetEnvironmentVariableA(name.c_str(), value.c_str());
		}
		~ScopedEnvVar()
		{
			SetEnvironmentVariableA(name.c_str(), hadPrevious ? previous.c_str() : nullptr);
		}
		ScopedEnvVar(const ScopedEnvVar&) = delete;
		ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;
	};

	// TD-11 / TD-12 / TD-37: RAII unique temp directory deleted recursively on scope exit.
	struct ScopedTempDir
	{
		std::string path;

		explicit ScopedTempDir(const char* prefix)
		{
			static std::atomic<uint64_t> s_seq{ 0 };
			char base[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, base);
			path = std::string(base) + prefix + "-" + std::to_string(GetCurrentProcessId()) +
				"-" + std::to_string(GetTickCount64()) + "-" + std::to_string(++s_seq);
			CreateDirectoryA(path.c_str(), nullptr);
		}

		static void DeleteTree(const std::string& dir)
		{
			WIN32_FIND_DATAA fd{};
			HANDLE h = FindFirstFileA((dir + "\\*").c_str(), &fd);
			if (h != INVALID_HANDLE_VALUE)
			{
				do
				{
					if (std::strcmp(fd.cFileName, ".") == 0 || std::strcmp(fd.cFileName, "..") == 0)
						continue;
					const std::string child = dir + "\\" + fd.cFileName;
					if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
						DeleteTree(child);
					else
						DeleteFileA(child.c_str());
				} while (FindNextFileA(h, &fd));
				FindClose(h);
			}
			RemoveDirectoryA(dir.c_str());
		}

		~ScopedTempDir()
		{
			if (!path.empty())
				DeleteTree(path);
		}
		ScopedTempDir(const ScopedTempDir&) = delete;
		ScopedTempDir& operator=(const ScopedTempDir&) = delete;
	};

	// TD-12 / TD-37: RAII isolated per-test shader cache folder via g_harnessShaderCacheName (since Run()
	// computes Here() + g_harnessShaderCacheName and writes VP_TEST_SHADER_CACHE_DIR on every call).
	struct ScopedHarnessShaderCache
	{
		std::string savedCacheName;
		std::string folderPath;
		bool hadPrevEnv = false;
		std::string prevEnv;

		explicit ScopedHarnessShaderCache(const char* prefix)
			: savedCacheName(g_harnessShaderCacheName)
		{
			static std::atomic<uint64_t> s_seq{ 0 };
			const std::string cacheName = std::string(prefix) + "-" + std::to_string(GetCurrentProcessId()) +
				"-" + std::to_string(GetTickCount64()) + "-" + std::to_string(++s_seq);
			folderPath = Here() + cacheName;
			RemoveFolderTree(folderPath);
			char* old = nullptr;
			size_t len = 0;
			if (_dupenv_s(&old, &len, "VP_TEST_SHADER_CACHE_DIR") == 0 && old != nullptr)
			{
				hadPrevEnv = true;
				prevEnv = old;
			}
			std::free(old);
			g_harnessShaderCacheName = cacheName;
		}
		~ScopedHarnessShaderCache()
		{
			g_harnessShaderCacheName = savedCacheName;
			SetEnvironmentVariableA("VP_TEST_SHADER_CACHE_DIR", hadPrevEnv ? prevEnv.c_str() : nullptr);
			if (!folderPath.empty())
				RemoveFolderTree(folderPath);
		}
		ScopedHarnessShaderCache(const ScopedHarnessShaderCache&) = delete;
		ScopedHarnessShaderCache& operator=(const ScopedHarnessShaderCache&) = delete;
	};

	// TD-41 sibling: Canonical lowercased path comparison for baseline vs current DLL inequality.
	std::wstring HarnessCanonicalPathLowerW(const std::string& path)
	{
		const std::wstring wide(path.begin(), path.end());
		if (wide.empty())
			return std::wstring();
		std::wstring resolved;
		HANDLE h = CreateFileW(wide.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
		if (h != INVALID_HANDLE_VALUE)
		{
			wchar_t buf[1024] = {};
			const DWORD len = GetFinalPathNameByHandleW(h, buf, 1024, FILE_NAME_NORMALIZED);
			CloseHandle(h);
			if (len > 0 && len < 1024)
				resolved.assign(buf, len);
		}
		if (resolved.empty())
		{
			wchar_t buf[1024] = {};
			const DWORD len = GetFullPathNameW(wide.c_str(), 1024, buf, nullptr);
			resolved = (len > 0 && len < 1024) ? std::wstring(buf, len) : wide;
		}
		for (wchar_t& ch : resolved)
			ch = static_cast<wchar_t>(towlower(ch));
		return resolved;
	}

	// TD-53: Safe 16-bit PNG green-channel R10 loader with balanced COM init and full HRESULT/null checks.
	std::vector<int> LoadCaptureGreenR10(const std::string& jsonOrPng, int& w, int& h)
	{
		std::vector<int> codes;
		w = 0;
		h = 0;
		if (jsonOrPng.size() < 5)
			return codes;
		const std::string png = (jsonOrPng.size() >= 5 && jsonOrPng.compare(jsonOrPng.size() - 5, 5, ".json") == 0)
			? jsonOrPng.substr(0, jsonOrPng.size() - 5) + ".png"
			: jsonOrPng;
		ScopedComInit comInit(COINIT_MULTITHREADED);
		CComPtr<IWICImagingFactory> factory;
		if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) || !factory)
			return codes;
		CComPtr<IWICBitmapDecoder> decoder;
		const std::wstring wpng(png.begin(), png.end());
		if (FAILED(factory->CreateDecoderFromFilename(wpng.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder)) || !decoder)
			return codes;
		CComPtr<IWICBitmapFrameDecode> frame;
		if (FAILED(decoder->GetFrame(0, &frame)) || !frame)
			return codes;
		CComPtr<IWICFormatConverter> converter;
		if (FAILED(factory->CreateFormatConverter(&converter)) || !converter)
			return codes;
		if (FAILED(converter->Initialize(frame, GUID_WICPixelFormat64bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
			return codes;
		UINT uw = 0, uh = 0;
		if (FAILED(converter->GetSize(&uw, &uh)) || uw == 0 || uh == 0)
			return codes;
		std::vector<uint16_t> rgba(static_cast<size_t>(uw) * uh * 4u);
		if (FAILED(converter->CopyPixels(nullptr, static_cast<UINT>(uw * 8u), static_cast<UINT>(rgba.size() * 2u), reinterpret_cast<BYTE*>(rgba.data()))))
			return codes;
		w = static_cast<int>(uw);
		h = static_cast<int>(uh);
		codes.resize(static_cast<size_t>(w) * h);
		for (size_t i = 0; i < codes.size(); ++i)
			codes[i] = rgba[i * 4u + 1u] >> 6;
		return codes;
	}

	// The capture's raw_r10_sha256 (VP-0133 sidecar); empty when missing.
	std::string CaptureHash(const RunResult& r)
	{
		if (r.captureMetadata.empty())
			return std::string();
		std::ifstream in(std::wstring(r.captureMetadata.begin(), r.captureMetadata.end()));
		std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		const size_t k = text.find("\"raw_r10_sha256\": \"");
		return k == std::string::npos ? std::string() : text.substr(k + 19, 64);
	}

	// The capture's PNG (16-bit, R10 code c stored as (c << 6) | (c >> 4)) as R10 codes, three per
	// pixel (R, G, B); empty when it cannot be read.
	std::vector<int> LoadCaptureRgb(const std::string& json, int& w, int& h)
	{
		std::vector<int> codes;
		w = h = 0;
		if (json.size() < 5)
			return codes;
		const std::string png = json.substr(0, json.size() - 5) + ".png";
		const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		struct ComGuard { bool uninit; ~ComGuard() { if (uninit) CoUninitialize(); } } comGuard{ SUCCEEDED(comHr) };
		CComPtr<IWICImagingFactory> factory;
		if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) return codes;
		CComPtr<IWICBitmapDecoder> decoder;
		const std::wstring wpng(png.begin(), png.end());
		if (FAILED(factory->CreateDecoderFromFilename(wpng.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder))) return codes;
		CComPtr<IWICBitmapFrameDecode> frame;
		if (FAILED(decoder->GetFrame(0, &frame))) return codes;
		CComPtr<IWICFormatConverter> converter;
		if (FAILED(factory->CreateFormatConverter(&converter))) return codes;
		if (FAILED(converter->Initialize(frame, GUID_WICPixelFormat64bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0,
			WICBitmapPaletteTypeCustom))) return codes;
		UINT uw = 0, uh = 0;
		converter->GetSize(&uw, &uh);
		std::vector<uint16_t> rgba(static_cast<size_t>(uw) * uh * 4);
		if (FAILED(converter->CopyPixels(nullptr, uw * 8, static_cast<UINT>(rgba.size() * 2), reinterpret_cast<BYTE*>(rgba.data()))))
			return codes;
		w = static_cast<int>(uw);
		h = static_cast<int>(uh);
		codes.resize(static_cast<size_t>(w) * h * 3);
		for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i)
			for (size_t c = 0; c < 3; ++c)
				codes[i * 3 + c] = rgba[i * 4 + c] >> 6;
		return codes;
	}

	// The capture's PNG codes WITHOUT a WIC colour conversion (48bppRGB, the file's own samples):
	// exact pixel comparisons (the 64bppRGBA converter of LoadCaptureRgb applies a gamma change).
	std::vector<int> LoadCaptureCodesExact(const std::string& json, int& w, int& h)
	{
		std::vector<int> codes;
		w = h = 0;
		if (json.size() < 5)
			return codes;
		const std::string png = json.substr(0, json.size() - 5) + ".png";
		const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		struct ComGuard { bool uninit; ~ComGuard() { if (uninit) CoUninitialize(); } } comGuard{ SUCCEEDED(comHr) };
		CComPtr<IWICImagingFactory> factory;
		if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) return codes;
		CComPtr<IWICBitmapDecoder> decoder;
		const std::wstring wpng(png.begin(), png.end());
		if (FAILED(factory->CreateDecoderFromFilename(wpng.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder))) return codes;
		CComPtr<IWICBitmapFrameDecode> frame;
		if (FAILED(decoder->GetFrame(0, &frame))) return codes;
		WICPixelFormatGUID format{};
		frame->GetPixelFormat(&format);
		// The capture's own 16-bit samples, RGB or RGBA (no conversion).
		const bool rgba = format == GUID_WICPixelFormat64bppRGBA;
		if (!rgba && format != GUID_WICPixelFormat48bppRGB) return codes;
		const size_t channels = rgba ? 4 : 3;
		UINT uw = 0, uh = 0;
		frame->GetSize(&uw, &uh);
		std::vector<uint16_t> samples(static_cast<size_t>(uw) * uh * channels);
		if (FAILED(frame->CopyPixels(nullptr, static_cast<UINT>(uw * channels * 2), static_cast<UINT>(samples.size() * 2),
			reinterpret_cast<BYTE*>(samples.data()))))
			return codes;
		w = static_cast<int>(uw);
		h = static_cast<int>(uh);
		codes.resize(static_cast<size_t>(uw) * uh * 3);
		for (size_t i = 0; i < static_cast<size_t>(uw) * uh; ++i)
			for (size_t c = 0; c < 3; ++c)
				codes[i * 3 + c] = samples[i * channels + c] >> 6;
		return codes;
	}

	template <typename T>
	double Median(std::vector<T> values)
	{
		if (values.empty())
			return -1.0;
		std::sort(values.begin(), values.end());
		return static_cast<double>(values[values.size() / 2]);
	}

	// The renderer from its DLL, a profile with capture_path, frames for
	// `seconds`, then stopped and destroyed (also when an Assert fails part-way: RunResources).
	RunResult Run(VideoFrameEncoding encoding, const std::string& capturePath, double seconds,
		bool film = false, const std::string& extra = std::string(), bool onScreen = false,
		const FramePlan* plan = nullptr, const std::string& stopWhenLogged = std::string(), double stopGraceSeconds = 0.0)
	{
		RunResult result;
		{
			std::lock_guard<std::mutex> guard(g_logMutex);
			g_log.clear();
		}
		if (plan && (!plan->captureTimes.empty() || plan->captureAtSeconds >= 0.0))
			SoakPreflight::RequireWritableTesthostScreenshots("RendererCaptureHarness::Run");
		const std::string folder = Here();
		// stopWhenLogged (optional, default off): `seconds` becomes the longest the run may last; it ends
		// stopGraceSeconds after the first log line containing that text (result.stopSeenSeconds says when).
		// The shader pre-warm passes and the cold-cache measurement use it; no other caller sets it.
		// A persistent shader cache beside the test DLL (gate fix 2026-10-17), as a deployed VP
		// keeps one beside its exe: only the first renderer of a build compiles its shaders, so a
		// cold compile (up to ~3 s of render stall under load) no longer lands inside a test's
		// timed window. The renderer reads VP_TEST_SHADER_CACHE_DIR in place of the exe folder.
		{
			const std::string cache = folder + (g_harnessShaderCacheName.empty() ? std::string("vp-harness-shader-cache") : g_harnessShaderCacheName);
			CreateDirectoryA(cache.c_str(), nullptr);
			CreateDirectoryA((cache + "\\vprenderer").c_str(), nullptr);
			CreateDirectoryA((cache + "\\vprenderer-beta").c_str(), nullptr);
			SetEnvironmentVariableA("VP_TEST_SHADER_CACHE_DIR", cache.c_str());
		}
		// r6 fix 5: VP_TEST_HARNESS_BETA=1 runs the Beta flavour (libplacebo Beta) instead.
		const bool betaFlavour = [] { char* v = nullptr; size_t n = 0; const bool on = _dupenv_s(&v, &n,
			"VP_TEST_HARNESS_BETA") == 0 && v && v[0] == '1'; std::free(v); return on; }();
		const std::string dllPath = !g_harnessRendererDll.empty() ? g_harnessRendererDll :
			SettingsTestSupport::ResolveBesideOrParent(folder, betaFlavour ? "vprenderer-beta\\VideoProcessorVPRendererBeta.dll" : "vprenderer\\VideoProcessorVPRenderer.dll");
		// Stage C: split mixed config text into pure-Bill VideoProcessor.cfg + sibling vpv.cfg
		// in an isolated temp folder destroyed AFTER RunResources tears down the renderer.
		auto startsWithSectionHeader = [](const std::string& text) {
			for (char ch : text)
			{
				if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n')
					continue;
				return ch == '[';
			}
			return true;   // empty
		};
		std::ostringstream rawConfig;
		if (g_harnessPlainConfig)
			rawConfig << "[general]\npersist_profile_selection: false\n" << extra;
		else
		{
			rawConfig << "[general]\npersist_profile_selection: false\n"
				"[vprenderer.input.low_latency]\nwhen: $source_rate > " << (film || plan ? 0 : 59) << "\ncapture_path: " << capturePath << "\n";
			if (!startsWithSectionHeader(extra))
				rawConfig << "\n[vprenderer]\n";
			rawConfig << extra;
			if (!extra.empty() && extra.back() != '\n')
				rawConfig << "\n";
		}
		// Ensure [shader.*] sections resolve their bundled glsl_file cleanly during SelectShaderProfiles when
		// a test requests shader profiles without explicitly pre-setting VP_TEST_SHADER_DIR.
		struct ScopedShaderDirFallback
		{
			bool set = false;
			ScopedShaderDirFallback(bool need, const std::string& baseFolder)
			{
				if (!need)
					return;
				char buf[MAX_PATH] = {};
				const DWORD got = GetEnvironmentVariableA("VP_TEST_SHADER_DIR", buf, sizeof(buf));
				if (got == 0 || buf[0] == '\0')
				{
					const std::string shadersDir = SettingsTestSupport::ResolveBesideOrParent(baseFolder, "shaders");
					const size_t slash = shadersDir.find_last_of("\\/");
					const std::string dir = (slash != std::string::npos) ? shadersDir.substr(0, slash)
						: ((!baseFolder.empty() && (baseFolder.back() == '\\' || baseFolder.back() == '/'))
							? baseFolder.substr(0, baseFolder.size() - 1) : baseFolder);
					SetEnvironmentVariableA("VP_TEST_SHADER_DIR", dir.c_str());
					set = true;
				}
			}
			~ScopedShaderDirFallback()
			{
				if (set)
					SetEnvironmentVariableA("VP_TEST_SHADER_DIR", nullptr);
			}
		} shaderDirFallback(!g_harnessShaderProfiles.empty() || extra.find("[shader.") != std::string::npos, folder);
		// Bill's MadVRShaderLoader loads NLS.glsl strictly from <CurrentExeDir>\shaders\NLS.glsl;
		// stage the bundled shaders\NLS.glsl beside the test host whenever a run requests NLS.glsl and restore on exit.
		struct ScopedExeNlsShader
		{
			std::wstring dir, dst;
			std::string backup;
			bool hadBackup = false, createdDir = false, staged = false;
			ScopedExeNlsShader(bool need, const std::string& baseFolder)
			{
				if (!need) return;
				const std::string src = SettingsTestSupport::ResolveBesideOrParent(baseFolder, "shaders\\NLS.glsl");
				std::ifstream in(src, std::ios::binary | std::ios::ate);
				if (!in.is_open()) return;
				const std::streamoff len = in.tellg();
				if (len <= 0) return;
				std::string bytes(static_cast<size_t>(len), '\0');
				in.seekg(0, std::ios::beg);
				if (!in.read(&bytes[0], len)) return;
				wchar_t exeBuf[MAX_PATH] = {};
				const DWORD exeLen = GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
				if (exeLen == 0 || exeLen >= MAX_PATH) return;
				const std::wstring exe(exeBuf, exeLen);
				const size_t sl = exe.find_last_of(L"\\/");
				if (sl == std::wstring::npos) return;
				dir = exe.substr(0, sl) + L"\\shaders";
				dst = dir + L"\\NLS.glsl";
				if (GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES)
				{
					createdDir = CreateDirectoryW(dir.c_str(), nullptr) != FALSE;
					if (!createdDir)
						Logger::WriteMessage(("ScopedExeNlsShader: CreateDirectoryW failed err=" + std::to_string(GetLastError()) + "\n").c_str());
				}
				if (GetFileAttributesW(dst.c_str()) != INVALID_FILE_ATTRIBUTES)
				{
					std::ifstream ex(dst, std::ios::binary | std::ios::ate);
					if (!ex.is_open()) { Logger::WriteMessage("ScopedExeNlsShader: existing NLS.glsl unreadable; refusing to overwrite\n"); return; }
					const std::streamoff el = ex.tellg();
					if (el < 0) { Logger::WriteMessage("ScopedExeNlsShader: existing NLS.glsl size unreadable; refusing to overwrite\n"); return; }
					backup.resize(static_cast<size_t>(el));
					ex.seekg(0, std::ios::beg);
					if (el > 0 && !ex.read(&backup[0], el)) { Logger::WriteMessage("ScopedExeNlsShader: existing NLS.glsl short read; refusing to overwrite\n"); return; }
					hadBackup = true;
					if (backup == bytes) return;
				}
				std::ofstream out(dst, std::ios::binary | std::ios::trunc);
				if (out.is_open() && out.write(bytes.data(), bytes.size()).good()) staged = true;
				else Logger::WriteMessage(("ScopedExeNlsShader: failed to stage NLS.glsl beside test host err=" + std::to_string(GetLastError()) + "\n").c_str());
			}
			~ScopedExeNlsShader() noexcept
			{
				if (!staged) return;
				if (hadBackup) { std::ofstream out(dst, std::ios::binary | std::ios::trunc); if (out.is_open() && !backup.empty()) out.write(backup.data(), backup.size()); }
				else { DeleteFileW(dst.c_str()); if (createdDir) RemoveDirectoryW(dir.c_str()); }
			}
		} stagedNls(extra.find("NLS.glsl") != std::string::npos, folder);
		// B3 acceptance (ADR-0024): VP_TEST_ENTRANCE_ONCE=1 runs any harness test with the
		// motion pictures from the processed frames (criteria 4, 8, 9 with the existing tests).
		{
			char* once = nullptr;
			size_t onceLength = 0;
			if (_dupenv_s(&once, &onceLength, "VP_TEST_ENTRANCE_ONCE") == 0 && once && std::string(once) == "1" &&
				extra.find("pipeline_entrance_once") == std::string::npos)
				rawConfig << "\n[vpv]\npipeline_entrance_once: on\n";
			std::free(once);
		}
		SettingsTestSupport::ScopedSplitConfigDir splitCfg("vp-capture-harness", rawConfig.str());
		const std::string& configPath = splitCfg.hostPath;
		struct ScopedHostConfigPath
		{
			std::string previous;
			explicit ScopedHostConfigPath(const std::string& next)
				: previous(ConfigFile::GetRendererConfigurationPath())
			{
				ConfigFile::SetRendererConfigurationPath(next);
			}
			~ScopedHostConfigPath()
			{
				ConfigFile::SetRendererConfigurationPath(previous);
			}
		} hostCfgPath(configPath);

		// TD-10: Declare frame pixel ring and SourceBuffer array ABOVE RunResources so C++ LIFO unwinding
		// ALWAYS stops & destroys the renderer BEFORE freeing frame memory and IUnknown buffers on any throw.
		std::vector<std::vector<BYTE>> ring;
		std::deque<SourceBuffer> buffers;
		std::vector<std::vector<BYTE>> prePool;
		std::deque<SourceBuffer> prePoolBuffers;

		Callback callback;
		Clock clock;
		RunResources resources;
		if (plan && plan->beforeTeardown)
			resources.SetBeforeTeardown(plan->beforeTeardown);
		HMODULE dll = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
		resources.SetModule(dll);
		Assert::IsNotNull(dll, (L"cannot load " + std::wstring(dllPath.begin(), dllPath.end())).c_str());
		using Create = IVideoRenderer* (__cdecl*)(IRendererCallback*, uint32_t, HWND, ITimingClock*, bool, size_t,
			VideoConversionOverride, const char*, VideoProcessorLibplaceboLogSink);
		using Destroy = void(__cdecl*)(IVideoRenderer*);
		const auto create = reinterpret_cast<Create>(GetProcAddress(dll, "VideoProcessorLibplaceboCreateRenderer"));
		const auto destroy = reinterpret_cast<Destroy>(GetProcAddress(dll, "VideoProcessorLibplaceboDestroyRenderer"));
		Assert::IsTrue(create && destroy, L"the renderer DLL's factory");
		// The factory builds nothing for a host that has not attached (F1); a Bill baseline DLL has no attach export and
		// needs none, so a failed attach only means the extension interfaces stay off for it.
		std::string attachReason;
		const bool attached = Vpv::PluginGuard::Check(dll, attachReason) && Vpv::PluginGuard::Attach(dll, attachReason);
		if (g_harnessRendererDll.empty())
		{
			Assert::IsTrue(attached,
				(L"TD-39: PluginGuard::Check/Attach failed on current VP-V DLL: " +
					std::wstring(attachReason.begin(), attachReason.end())).c_str());
		}
		// TD-40: Allow 3840x2160+ client sizes on 1080p / DPI-scaled desktops via WM_GETMINMAXINFO + PhysicalCoordinates(true).
		auto harnessWndProc = [](HWND h, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT {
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
		DisplayWindowGeometry::PhysicalCoordinates physicalCoords(true);
		WNDCLASSA wc{};
		wc.lpfnWndProc = harnessWndProc;
		wc.hInstance = GetModuleHandleA(nullptr);
		wc.lpszClassName = "VpCaptureHarnessPhysical";
		RegisterClassA(&wc);
		// Off the screen, or (onScreen) in the primary screen's bottom-right
		// corner so the swapchain gets real refresh statistics.
		const int screenW = GetSystemMetrics(SM_CXSCREEN), screenH = GetSystemMetrics(SM_CYSCREEN);
		// VP_TEST_HARNESS_FULLSCREEN=1 (owner allows overnight): the whole
		// primary screen, so the swapchain gets display statistics and the
		// live extras planner runs.
		char* fs = nullptr;
		size_t fsn = 0;
		const bool fullscreenEnv = _dupenv_s(&fs, &fsn, "VP_TEST_HARNESS_FULLSCREEN") == 0 && fs && std::string(fs) == "1";
		std::free(fs);
		const bool fullscreen = onScreen && (g_harnessFullscreen >= 0 ? g_harnessFullscreen == 1 : fullscreenEnv);
		// Fullscreen: an ordinary activated window (foreground, covering the
		// screen) so presentation can bypass composition and report statistics.
		// Non-fullscreen: place inside the primary desktop's visible bounds with
		// WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST (plus WS_EX_TRANSPARENT
		// when !onScreen) so it stays non-activating with zero focus theft instead of
		// (-4000, -4000), which causes Windows DWM to return DXGI_STATUS_OCCLUDED on
		// every Flip-Model frame under Bill's 038bddc60 occlusion-pause contract.
		const int winW = fullscreen ? screenW : g_harnessWindowWidth;
		const int winH = fullscreen ? screenH : g_harnessWindowHeight;
		const int winX = fullscreen ? 0 : (onScreen ? (std::max)(0, screenW - 660) : (std::max)(0, screenW - winW));
		const int winY = fullscreen ? 0 : (onScreen ? (std::max)(0, screenH - 420) : (std::max)(0, screenH - winH));
		const DWORD exStyle = fullscreen
			? WS_EX_TOPMOST
			: (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST | (onScreen ? 0u : WS_EX_TRANSPARENT));
		HWND hwnd = CreateWindowExA(exStyle, wc.lpszClassName,
			"VP capture harness", WS_POPUP, winX, winY,
			winW, winH, nullptr, nullptr, wc.hInstance, nullptr);
		resources.SetWindow(hwnd);
		Assert::IsNotNull(hwnd);
		SetWindowPos(hwnd, nullptr, winX, winY, winW, winH, SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
		ShowWindow(hwnd, fullscreen ? SW_SHOW : SW_SHOWNOACTIVATE);
		{
			RECT rc{};
			Assert::IsTrue(GetClientRect(hwnd, &rc) != FALSE, L"TD-40: GetClientRect failed on harness window");
			Assert::AreEqual(winW, static_cast<int>(rc.right - rc.left),
				(L"TD-40: harness window client width clamped (expected " + std::to_wstring(winW) +
					L", got " + std::to_wstring(rc.right - rc.left) + L")").c_str());
			Assert::AreEqual(winH, static_cast<int>(rc.bottom - rc.top),
				(L"TD-40: harness window client height clamped (expected " + std::to_wstring(winH) +
					L", got " + std::to_wstring(rc.bottom - rc.top) + L")").c_str());
		}
		if (fullscreen)
			SetForegroundWindow(hwnd);
		IVideoRenderer* renderer = create(&callback, 1, hwnd, &clock, true, g_harnessQueueCapacity,
			VideoConversionOverride::VIDEOCONVERSION_NONE, configPath.c_str(), &CaptureLog);
		result.created = renderer != nullptr;
		resources.SetRenderer(renderer, destroy);
		// The VP-V interfaces exist only on a DLL of this extension ABI: a Bill baseline DLL (g_harnessRendererDll) has no
		// QueryExtension slot in its vtable, so it is never asked.
		IVideoRenderer* const extension = renderer && attached ? renderer : nullptr;
		if (g_harnessRendererDll.empty() && renderer)
		{
			Assert::IsNotNull(extension, L"TD-39: current VP-V DLL extension must be non-null when attached");
		}
		if (renderer)
		{
			const int width = g_harnessWidth, height = g_harnessHeight;
			VideoStateComPtr state = new VideoState();
			state->valid = true;
			const int rateNumerator = plan && plan->rateNumerator > 0 ? plan->rateNumerator : film ? 24000 : 60000;
			const int rateDenominator = plan && plan->rateNumerator > 0 ? plan->rateDenominator : 1001;
			state->displayMode = std::make_shared<DisplayMode>(width, height, false, rateNumerator, rateDenominator);
			state->videoFrameEncoding = encoding;
			state->colorspace = ColorSpace::REC_709;
			state->eotf = EOTF::SDR;
			state->dolbyVisionTunnel = g_harnessDolbyVision;
			// test/dv-synthetic 2026-10-24: the tunnel's source state exactly as the app builds it
			// (PQ / BT.2020 with static defaults; DolbyVisionTunnelSourceState.h). Before this the
			// harness rendered the decoded tunnel as SDR / Rec.709 (gamma), unlike VP.
			if (g_harnessDolbyVision)
				ApplyDolbyVisionTunnelSourceState(*state);
			else if (g_harnessPqSourceNits > 0.0)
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
				state->hdrData->masteringDisplayMaxLuminance = g_harnessPqSourceNits;
				state->hdrData->maxCll = g_harnessPqSourceNits;
				state->hdrData->maxFall = g_harnessPqSourceNits / 4.0;
			}
			renderer->OnVideoState(state);
			if (g_harnessApplySnapshot)
			{
				ConfigFile profileConfig;
				std::string error;
				UnifiedProfileRuntime::Runtime runtime;
				// CC W4 B2: each run is a fresh "process": its own configuration latches the running pathway for its
				// snapshot, and the latch is cleared again after it (the test DLL is one process for every run).
				struct LatchReset
				{
					LatchReset() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
					~LatchReset() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
				} unlatched;
				if (profileConfig.Load(configPath, ConfigFile::ReadPolicy::Fresh) && runtime.Initialize(profileConfig, {}, error))
				{
					const auto snapshot = runtime.GetSnapshot();
					CString activeState;
					bool restart = false, live = false;
					if (snapshot) renderer->ApplyApplicationState(*snapshot, activeState, restart, live);
				}
				else
					CaptureLog(("harness: the profile snapshot failed: " + error).c_str());
			}
			renderer->Build();
			// As the app does: the monitor's refresh rate (smooth motion needs it;
			// it does not come from the window's frame statistics).
			{
				renderer->SetRenderLoadDisplayRefreshRate(ExactMonitorHz());
			}
			g_harnessShadersSelected = false;
			if (!g_harnessShaderProfiles.empty())
			{
				CString activeShaders;
				bool restart = false;
				g_harnessShadersSelected = renderer->SelectShaderProfiles(g_harnessShaderProfiles, activeShaders, restart);
				if (restart)
					renderer->Build();
			}
			renderer->SetQueueFramePolicy(2, g_harnessQueueTarget ? g_harnessQueueTarget : (film ? 4 : 3), true);
			if (g_harnessDelayBudgetMs > 0)   // VP-V delay budget (plugin API 42; never called on an older DLL)
				VpvCalls::SetQueueDelayBudget(extension, g_harnessDelayBudgetMs);
			if (g_harnessActivePictureLookahead >= 0)
			{
				VpvCalls::SetActivePictureLookaheadAutomatic(extension, g_harnessLookaheadAutomatic);
				renderer->SetActivePictureLookaheadFrames(static_cast<size_t>(g_harnessActivePictureLookahead));
			}
			// TD-10: Size hoisted ring & buffers BEFORE renderer->Start() so RunResources always stops
			// and destroys the renderer before ring/buffers unwind.
			const size_t rowBytes = static_cast<size_t>(state->BytesPerRow());
			const size_t ringCount = (std::max)(size_t(24), (std::max)(g_harnessQueueCapacity + 4,
				(plan && plan->preRenderCount >= 8) ? plan->preRenderCount : size_t(0)));
			ring.assign(ringCount, std::vector<BYTE>(static_cast<size_t>(state->BytesPerFrame())));
			buffers.resize(ring.size());
			const bool usePreRenderPool = (plan && plan->preRenderCount >= 8);
			if (usePreRenderPool)
			{
				prePool.assign(plan->preRenderCount, std::vector<BYTE>(static_cast<size_t>(state->BytesPerFrame())));
				prePoolBuffers.resize(prePool.size());
				for (size_t k = 0; k < prePool.size(); ++k)
				{
					if (plan->customFill)
						plan->customFill(prePool[k], width, height, rowBytes, static_cast<int>(k));
					else if (!g_harnessDvFrames.empty())
					{
						const std::vector<BYTE>& picture = g_harnessDvFrames[k % g_harnessDvFrames.size()];
						std::copy(picture.begin(), picture.begin() + (std::min)(picture.size(), prePool[k].size()), prePool[k].begin());
					}
					else if (encoding == VideoFrameEncoding::V210)
						FillV210(prePool[k], width, height, rowBytes, static_cast<int>(k));
					else if (encoding == VideoFrameEncoding::R12B || encoding == VideoFrameEncoding::R12L ||
						encoding == VideoFrameEncoding::R210 || encoding == VideoFrameEncoding::R10b ||
						encoding == VideoFrameEncoding::R10l || encoding == VideoFrameEncoding::ARGB_8BIT ||
						encoding == VideoFrameEncoding::BGRA_8BIT)
						FillPackedRgb(prePool[k], height, rowBytes, static_cast<int>(k));
					else
						FillUyvy(prePool[k], width, height, rowBytes, static_cast<int>(k));
				}
			}
			renderer->Start();
			resources.Started();
			if (plan && plan->waitForRendering)
			{
				const auto waitDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
				while (callback.state.load() != static_cast<int>(RendererState::RENDERSTATE_RENDERING) &&
					callback.state.load() != static_cast<int>(RendererState::RENDERSTATE_FAILED) &&
					std::chrono::steady_clock::now() < waitDeadline)
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				Assert::AreEqual(static_cast<int>(RendererState::RENDERSTATE_RENDERING), callback.state.load(),
					L"waitForRendering timed out or renderer failed before RENDERSTATE_RENDERING");
			}
			struct HighResPacer
			{
				HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
				~HighResPacer() { if (timer) CloseHandle(timer); }
				void SleepUntil(std::chrono::steady_clock::time_point target) const
				{
					const auto now = std::chrono::steady_clock::now();
					if (now >= target) return;
					if (timer)
					{
						const auto remUs = std::chrono::duration_cast<std::chrono::microseconds>(target - now).count();
						if (remUs > 500)
						{
							LARGE_INTEGER due{};
							due.QuadPart = -(remUs * 10LL); // relative 100 ns ticks
							if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
							{
								WaitForSingleObject(timer, INFINITE);
								return;
							}
						}
					}
					std::this_thread::sleep_until(target);
				}
			} pacer;
			const auto start = std::chrono::steady_clock::now();
			const auto period = std::chrono::microseconds(static_cast<int64_t>(
				1e6 * rateDenominator / rateNumerator * (plan ? plan->paceScale : 1.0)));
			const double periodMs = static_cast<double>(period.count()) / 1000.0;
			result.sourcePeriodMs = periodMs;
			std::vector<double> sourceLatenessSamples;
			sourceLatenessSamples.reserve(static_cast<size_t>(seconds * 60.0) + 64u);
			const double ticksPerUs = static_cast<double>(clock.TimingClockTicksPerSecond()) / 1e6;
			bool resetDone = false, captureRequested = false;
			double captureRetryAt = -1.0;   // retryRefusedCapture: the next attempt (seconds); < 0 = none
			double captureTimesRetryAt = -1.0;   // retry refused captureTimes entries (seconds); < 0 = none
			size_t capturesRequested = 0, nextCaptureTime = 0;
			const timingclocktime_t startTicks = clock.TimingClockNow();
			// test/dv-synthetic 2026-10-24: a capture is taken at the next MAIN render; a still picture
			// (bit-exact repeats) may not render again before the run ends, so the stream continues
			// (up to 6 s more) until every requested capture has completed.
			auto capturesPending = [&]() {
				const size_t wanted = capturesRequested + (captureRequested ? 1 : 0);
				if (wanted == 0) return false;
				size_t done = 0;
				std::lock_guard<std::mutex> guard(g_logMutex);
				for (const std::string& line : g_log)
					done += line.find("Rendered-output capture complete") != std::string::npos ? 1 : 0;
				return done < wanted; };
			// stopWhenLogged: the log is scanned (new lines only) every 100 ms.
			bool stopSeen = false;
			std::chrono::steady_clock::time_point stopSeenAt, nextStopScan = start;
			size_t stopScanned = 0;
			auto stopRequested = [&]() {
				if (stopWhenLogged.empty()) return false;
				const auto now = std::chrono::steady_clock::now();
				if (!stopSeen && now >= nextStopScan)
				{
					nextStopScan = now + std::chrono::milliseconds(100);
					std::lock_guard<std::mutex> guard(g_logMutex);
					for (; stopScanned < g_log.size() && !stopSeen; ++stopScanned)
						if (g_log[stopScanned].find(stopWhenLogged) != std::string::npos)
						{
							stopSeen = true;
							stopSeenAt = now;
							result.stopSeenSeconds = std::chrono::duration<double>(now - start).count();
						}
				}
				return stopSeen && now - stopSeenAt >= std::chrono::duration<double>(stopGraceSeconds); };
			auto keepRunning = [&]() {
				const auto elapsed = std::chrono::steady_clock::now() - start;
				if (elapsed < std::chrono::duration<double>(seconds)) return !stopRequested();
				return elapsed < std::chrono::duration<double>(seconds + 6.0) && capturesPending(); };
			for (int n = 0; keepRunning(); ++n)
			{
				const FrameStep step = plan && plan->step ? plan->step(n) : FrameStep{ true, n, 0 };
				if (plan && !resetDone && plan->resetAtSeconds >= 0.0 &&
					std::chrono::steady_clock::now() - start >= std::chrono::duration<double>(plan->resetAtSeconds))
				{
					// The player's HDMI re-sync: Reset, then the (same) signal again.
					renderer->Reset();
					renderer->OnVideoState(state);
					resetDone = true;
				}
				if (plan && !captureRequested && plan->captureAtSeconds >= 0.0 &&
					std::chrono::steady_clock::now() - start >= std::chrono::duration<double>(
						captureRetryAt >= 0.0 ? captureRetryAt : plan->captureAtSeconds))
				{
					CString captureStatus;
					const bool accepted = renderer->RequestRenderedOutputCapture(captureStatus);
					Logger::WriteMessage(("capture request: " + std::string(accepted ? "accepted - " : "refused - ") +
						CStringA(captureStatus).GetString() + "\n").c_str());
					const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
					if (!accepted && plan->retryRefusedCapture && now + 0.25 < seconds)
						captureRetryAt = now + 0.25;   // asked again (logged each time), until accepted or the run ends
					else
						captureRequested = true;
				}
				while (plan && nextCaptureTime < plan->captureTimes.size())
				{
					const double nowSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
					const double dueSec = (captureTimesRetryAt >= 0.0)
						? (std::max)(plan->captureTimes[nextCaptureTime], captureTimesRetryAt)
						: plan->captureTimes[nextCaptureTime];
					if (nowSec < dueSec)
						break;
					CString captureStatus;
					if (renderer->RequestRenderedOutputCapture(captureStatus))
					{
						++capturesRequested;
						++nextCaptureTime;
						captureTimesRetryAt = -1.0;
					}
					else
					{
						Logger::WriteMessage(("capture request refused at " + std::to_string(nowSec) + " s (scheduled " +
							std::to_string(plan->captureTimes[nextCaptureTime]) + " s): " +
							CStringA(captureStatus).GetString() + "\n").c_str());
						captureTimesRetryAt = nowSec + 0.10;
						break;
					}
				}
				if (plan && plan->tick)
					plan->tick(*renderer, std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
				if (step.send)
				{
					const auto scheduledSend = start + period * n;
					const auto actualSend = std::chrono::steady_clock::now();
					const double latenessMs = actualSend > scheduledSend
						? std::chrono::duration<double, std::milli>(actualSend - scheduledSend).count()
						: 0.0;
					sourceLatenessSamples.push_back(latenessMs);
					++result.framesSent;
					if (latenessMs > 0.5 * periodMs)
						++result.framesLateHalfPeriod;
					BYTE* frameData = nullptr;
					SourceBuffer* frameBuf = nullptr;
					if (usePreRenderPool)
					{
						const size_t slot = static_cast<size_t>(step.content >= 0 ? step.content : 0) % prePool.size();
						frameData = prePool[slot].data();
						frameBuf = &prePoolBuffers[slot];
					}
					else
					{
						std::vector<BYTE>& buffer = ring[n % ring.size()];
						if (!g_harnessDvFrames.empty())
						{
							const std::vector<BYTE>& picture = g_harnessDvFrames[static_cast<size_t>(step.content) % g_harnessDvFrames.size()];
							std::copy(picture.begin(), picture.begin() + (std::min)(picture.size(), buffer.size()), buffer.begin());
						}
						else if (encoding == VideoFrameEncoding::V210) FillV210(buffer, width, height, rowBytes, step.content);
						else if (encoding == VideoFrameEncoding::R12B || encoding == VideoFrameEncoding::R12L ||
							encoding == VideoFrameEncoding::R210 || encoding == VideoFrameEncoding::R10b ||
							encoding == VideoFrameEncoding::R10l || encoding == VideoFrameEncoding::ARGB_8BIT ||
							encoding == VideoFrameEncoding::BGRA_8BIT)
							FillPackedRgb(buffer, height, rowBytes, step.content);
						else FillUyvy(buffer, width, height, rowBytes, step.content);
						frameData = buffer.data();
						frameBuf = &buffers[n % ring.size()];
					}
					// The hardware timestamp: the frame's scheduled time, as a
					// capture card stamps it, not when this (busy) loop sent it.
					const timingclocktime_t stamp = startTicks +
						static_cast<timingclocktime_t>(static_cast<double>(std::chrono::duration_cast<std::chrono::microseconds>(
							period * n).count() + step.timestampOffsetUs) * ticksPerUs);
					VideoFrame frame(frameData, static_cast<uint64_t>(n + 1), stamp, frameBuf, stamp);
					if (plan && plan->fileRateNumerator > 0)
					{
						FileFrameTiming timing;
						timing.sourceRateNumerator = plan->fileRateNumerator;
						timing.sourceRateDenominator = plan->fileRateDenominator;
						timing.sourceRateHz = static_cast<double>(plan->fileRateNumerator) / plan->fileRateDenominator;
						timing.sampleStart100ns = static_cast<int64_t>(n) * 10000000LL * plan->fileRateDenominator / plan->fileRateNumerator;
						timing.sampleStop100ns = static_cast<int64_t>(n + 1) * 10000000LL * plan->fileRateDenominator / plan->fileRateNumerator;
						timing.discontinuity = n == 0;
						Assert::IsNotNull(extension, L"file frames need a renderer DLL with the VP-V extension interfaces");
						VpvCalls::OnTimedVideoFrame(extension, frame, timing);
					}
					else
						renderer->OnVideoFrame(frame);
				}
				MSG msg;
				while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageA(&msg); }
				result.trend.push_back({ std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(),
					renderer->ExitLatencyMs(), renderer->GetFrameQueueSize(), renderer->DroppedFrameCount() });
				if (std::chrono::steady_clock::now() - start >= std::chrono::duration<double>(seconds * 0.5))
				{
					result.queueDepths.push_back(renderer->GetFrameQueueSize());
					result.exitLatencyMs.push_back(renderer->ExitLatencyMs());
				}
				pacer.SleepUntil(start + period * (n + 1));
			}
			if (!sourceLatenessSamples.empty())
			{
				std::sort(sourceLatenessSamples.begin(), sourceLatenessSamples.end());
				result.maxSourceLatenessMs = sourceLatenessSamples.back();
				result.p95SourceLatenessMs = sourceLatenessSamples[static_cast<size_t>(sourceLatenessSamples.size() * 95 / 100)];
			}
			if (captureRequested)
			{
				// The capture's file is written asynchronously: wait for its log line.
				const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
				while (std::chrono::steady_clock::now() < until && result.captureMetadata.empty())
				{
					MSG msg;
					while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageA(&msg); }
					std::vector<std::string> found;
					{
						std::lock_guard<std::mutex> guard(g_logMutex);
						for (const std::string& line : g_log)
						{
							const size_t at = line.find("Rendered-output capture complete");
							const size_t m = line.find("metadata=");
							if (at != std::string::npos && m != std::string::npos)
							{
								const size_t end = line.find(" raw_bytes=", m);
								found.push_back(line.substr(m + 9, end == std::string::npos ? std::string::npos : end - m - 9));
							}
						}
					}
					if (!found.empty())
					{
						result.captureMetadata = found.back();
						if (capturesRequested == 0)
							result.captureMetadataList = found;
						break;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(20));
				}
			}
			if (capturesRequested > 0)
			{
				const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(15);
				for (;;)
				{
					MSG msg;
					while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageA(&msg); }
					std::vector<std::string> found;
					{
						std::lock_guard<std::mutex> guard(g_logMutex);
						for (const std::string& line : g_log)
						{
							const size_t at = line.find("Rendered-output capture complete");
							const size_t m = line.find("metadata=");
							if (at != std::string::npos && m != std::string::npos)
							{
								const size_t end = line.find(" raw_bytes=", m);
								found.push_back(line.substr(m + 9, end == std::string::npos ? std::string::npos : end - m - 9));
							}
						}
					}
					if (found.size() >= capturesRequested + (captureRequested ? 1 : 0) || std::chrono::steady_clock::now() >= until)
					{
						result.captureMetadataList = found;
						break;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(20));
				}
			}
			result.presented = renderer->HasPresentedLiveFrame();
			CString status;
			if (VpvCalls::GetDejudderStatus(extension, status)) result.dejudderStatus = CStringA(status).GetString();
			if (VpvCalls::GetLedDriveStatus(extension, status)) result.ledStatus = CStringA(status).GetString();
			if (VpvCalls::GetFallbacksStatus(extension, status)) result.fallbacksStatus = CStringA(status).GetString();
			if (VpvCalls::GetSourceResolutionStatus(extension, status)) result.sourceStatus = CStringA(status).GetString();
			if (VpvCalls::GetModuleStatus(extension, "vp", status))
			{
				const std::string vpStatus = CStringA(status).GetString();
				size_t skAt = std::string::npos;
				if (vpStatus.compare(0, 9, "skeleton=") == 0)
					skAt = 0;
				else
				{
					const size_t nlSk = vpStatus.find("\nskeleton=");
					if (nlSk != std::string::npos)
						skAt = nlSk + 1;
				}
				if (skAt != std::string::npos)
				{
					const size_t skEnd = vpStatus.find('\n', skAt);
					result.skeletonStatus = skEnd == std::string::npos
						? vpStatus.substr(skAt)
						: vpStatus.substr(skAt, skEnd - skAt);
				}
				size_t camAt = std::string::npos;
				if (vpStatus.compare(0, 7, "camera=") == 0)
					camAt = 7;
				else
				{
					const size_t nlCam = vpStatus.find("\ncamera=");
					if (nlCam != std::string::npos)
						camAt = nlCam + 8;
				}
				if (camAt != std::string::npos)
				{
					const size_t camEnd = vpStatus.find('\n', camAt);
					result.cameraStatus = camEnd == std::string::npos
						? vpStatus.substr(camAt)
						: vpStatus.substr(camAt, camEnd - camAt);
				}
			}
			status.Empty();
			if (renderer->GetPresentationTimingStatus(status)) result.presentationStatus = CStringA(status).GetString();
			resources.ReleaseRenderer();
		}
		result.vramUsersAfterTeardown = QueryDllVramUsersCounts(dll);
		resources.Release();
		{
			std::lock_guard<std::mutex> guard(g_logMutex);
			result.log = g_log;
		}
		return result;
	}

	// ---- Pipeline-slot determinism / Original-pathway tests: helpers (2026-10-31) ----
	std::string HarnessEnvText(const char* name)
	{
		char* v = nullptr;
		size_t n = 0;
		const std::string text = _dupenv_s(&v, &n, name) == 0 && v ? v : "";
		std::free(v);
		return text;
	}

	// The slot ids pipeline_slots_off accepts: every registry slot whose switch is honoured
	// (the renderer refuses the others, "has no slot switch yet"). From the registry at runtime.
	std::vector<std::string> SwitchableSlotNames()
	{
		std::vector<std::string> names;
		for (const PipelineSlots::Info& info : PipelineSlots::Slots())
			if (PipelineSlots::SwitchHonoured(info.id))
				names.push_back(info.name);
		return names;
	}

	// The keys the [vpv] section owns: one list, SlotOverrideLayout::IsVpvSectionKey (src/VP-V/tests/
	// SlotOverrideLayout.h; SettingsFingerprintStructureTests checks it against RendererProfileConfig.h).
	bool IsVpvSectionKey(const std::string& key)
	{
		return SlotOverrideLayout::IsVpvSectionKey(key);
	}

	// The configuration text without VP-only content, for Bill's renderer DLL: the [vpv] / [vpv.*]
	// sections are removed, and so is any stray line that sets a [vpv] key.
	std::string StripVpOnlyConfig(const std::string& text)
	{
		std::istringstream in(text);
		std::string line, out;
		bool inVpv = false;
		while (std::getline(in, line))
		{
			const size_t first = line.find_first_not_of(" \t\r");
			if (first != std::string::npos && line[first] == '[')
			{
				const size_t close = line.find(']', first);
				const std::string section = close == std::string::npos ? std::string() : line.substr(first + 1, close - first - 1);
				inVpv = section == "vpv" || section.rfind("vpv.", 0) == 0;
			}
			if (inVpv) continue;
			const size_t colon = line.find(':');
			if (colon != std::string::npos && first != std::string::npos && line[first] != '#' && line[first] != ';')
			{
				std::string key = line.substr(first, colon - first);
				while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
				if (IsVpvSectionKey(key)) continue;
			}
			out += line + "\n";
		}
		return out;
	}

	// One still-picture run (5 s, capture from 2.5 s) and the capture's raw R10 hash ("" = no capture).
	// RTX run 2026-10-31: a start-up slower than 2.5 s refused the request ("requires an active VP
	// Renderer"); the request is now asked again every 0.25 s (retryRefusedCapture), and a run that still
	// has no capture is repeated once (logged RETRY), so only a persistent failure reports "missing".
	std::string StillPictureHash(VideoFrameEncoding encoding, const std::string& capturePath, bool film,
		const std::string& extra)
	{
		FramePlan plan;
		plan.captureAtSeconds = 2.5;
		plan.retryRefusedCapture = true;
		plan.step = [](int) { return FrameStep{ true, 0, 0 }; };
		std::string hash = CaptureHash(Run(encoding, capturePath, 5.0, film, extra, false, &plan));
		if (hash.empty())
		{
			Logger::WriteMessage("RETRY still picture: no capture in the first run, running once more\n");
			hash = CaptureHash(Run(encoding, capturePath, 5.0, film, extra, false, &plan));
		}
		return hash;
	}

	// Dithering and deband off: VP's dither is temporal, so only then are two captures comparable.
	const char* const kStillPictureSettings = "[vprenderer.Default]\ndithering: off\ndeband: off\n";

	std::wstring WideOf(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	// The adapter the last render used, from g_log: "libplacebo DXGI adapter: name=<gpu> luid=..."
	// (Bill's build logs only this one), else VP-V's "libplacebo initialized: D3D11 on <gpu>, ..." line.
	// Returns false (name empty) when neither line is present: a parse failure is never a match.
	bool LastRunAdapterName(std::string& name)
	{
		const std::string dxgiKey = "libplacebo DXGI adapter: name=";
		const std::string initKey = "libplacebo initialized: D3D11 on ";
		name.clear();
		std::lock_guard<std::mutex> guard(g_logMutex);
		for (const std::string& line : g_log)
		{
			const size_t at = line.find(dxgiKey);
			if (at == std::string::npos) continue;
			const size_t from = at + dxgiKey.size();
			const size_t end = line.find(" luid=", from);
			name = line.substr(from, end == std::string::npos ? std::string::npos : end - from);
			return !name.empty();
		}
		for (const std::string& line : g_log)
		{
			const size_t at = line.find(initKey);
			if (at == std::string::npos) continue;
			const size_t from = at + initKey.size();
			const size_t comma = line.find(',', from);
			name = line.substr(from, comma == std::string::npos ? std::string::npos : comma - from);
			return !name.empty();
		}
		return false;
	}

	// Logs both renders' DXGI/D3D11 adapters (matching a1-gpu-identity.ps1's regex) and appends
	// any parse failure, cross-adapter mismatch, or VP_TEST_ADAPTER mismatch to `failures`.
	void VerifyAdapterPair(const std::string& label, const std::string& tagA, const std::string& adapterA, bool parsedA,
		const std::string& tagB, const std::string& adapterB, bool parsedB,
		const std::string& wantAdapter, std::string& failures)
	{
		if (parsedA)
			Logger::WriteMessage(("   D3D11 on " + adapterA + "\n").c_str());
		if (parsedB)
			Logger::WriteMessage(("   D3D11 on " + adapterB + "\n").c_str());
		Logger::WriteMessage(("   adapter: " + tagA + " " + (parsedA ? adapterA : std::string("(not logged)")) +
			", " + tagB + " " + (parsedB ? adapterB : std::string("(not logged)")) + "\n").c_str());
		if (!parsedA)
		{
			Logger::WriteMessage(("   ADAPTER-NOT-PARSED " + tagA + ": " + label + "\n").c_str());
			failures += label + ": " + tagA + " adapter was not logged (unverified); ";
		}
		if (!parsedB)
		{
			Logger::WriteMessage(("   ADAPTER-NOT-PARSED " + tagB + ": " + label + "\n").c_str());
			failures += label + ": " + tagB + " adapter was not logged (unverified); ";
		}
		if (parsedA && parsedB && adapterA != adapterB)
			failures += label + ": the two renders used different adapters (" + tagA + " " + adapterA +
				", " + tagB + " " + adapterB + "); ";
		if (!wantAdapter.empty())
		{
			if (parsedA && adapterA.find(wantAdapter) == std::string::npos)
				failures += label + ": " + tagA + " adapter '" + adapterA + "' does not match VP_TEST_ADAPTER='" + wantAdapter + "'; ";
			if (parsedB && adapterB.find(wantAdapter) == std::string::npos)
				failures += label + ": " + tagB + " adapter '" + adapterB + "' does not match VP_TEST_ADAPTER='" + wantAdapter + "'; ";
		}
	}

	// Returns true when `unit` (e.g. "U6") has a counted row in the final Compute-once report of `log`.
	bool ComputeOnceUnitSeenInLastReport(const std::vector<std::string>& log, const std::string& unit)
	{
		size_t from = log.size();
		for (size_t i = 0; i < log.size(); ++i)
			if (log[i].find("Compute-once report (") != std::string::npos)
				from = i;
		const std::string needle = "Compute-once unit " + unit + " variant ";
		for (size_t i = from; i < log.size(); ++i)
			if (log[i].find(needle) != std::string::npos)
				return true;
		return false;
	}

	struct ComputeOnceEnvGuard
	{
		bool active = true;
		ComputeOnceEnvGuard()
		{
			const std::wstring one = L"1";
			SetHarnessEnvironment(L"VP_DEBUG_COMPUTE_ONCE", &one);
			ComputeOnce::RefreshFromEnvironment();
		}
		void Clear()
		{
			if (active)
			{
				SetHarnessEnvironment(L"VP_DEBUG_COMPUTE_ONCE", nullptr);
				ComputeOnce::RefreshFromEnvironment();
				active = false;
			}
		}
		~ComputeOnceEnvGuard() { Clear(); }
	};

	void ParseAndAssertComputeOnceLeg(const RunResult& r, const char* legTag, const std::string& expect,
		const std::string& expectLogLine, bool isBaseline)
	{
		// The last report in the log (an earlier periodic one is superseded).
		size_t from = r.log.size();
		for (size_t i = 0; i < r.log.size(); ++i)
			if (r.log[i].find("Compute-once report (") != std::string::npos)
				from = i;
		std::string summary;
		int printed = 0;
		for (size_t i = from; i < r.log.size(); ++i)
		{
			const std::string& l = r.log[i];
			if (l.find("Compute-once summary ") != std::string::npos)
				summary = l;
			if (l.find("Compute-once DUPLICATE ") != std::string::npos || l.find("Compute-once HIDDEN-COPY ") != std::string::npos
				|| l.find("Compute-once gap ") != std::string::npos || l.find("Compute-once gpu UNATTRIBUTED ") != std::string::npos
				|| l.find("Compute-once gpu HIDDEN-COPY ") != std::string::npos || l.find("Compute-once gpu owner ") != std::string::npos
				|| l.find("Compute-once unit ") != std::string::npos || l.find("Compute-once not-instrumented ") != std::string::npos
				|| l.find("Compute-once gpu rule-unmatched ") != std::string::npos)
			{
				Logger::WriteMessage(("   " + l + (l.empty() || l.back() != '\n' ? "\n" : "")).c_str());
				++printed;
			}
		}
		const std::string tagPrefix = (legTag && *legTag) ? (std::string("[") + legTag + "] ") : std::string();
		const std::wstring wTagPrefix(tagPrefix.begin(), tagPrefix.end());
		Logger::WriteMessage(("== compute-once " + tagPrefix + "real clip: presented " + std::string(r.presented ? "yes" : "NO") + ", " + std::to_string(printed)
			+ " report rows; " + (summary.empty() ? std::string("NO SUMMARY\n") : summary + (summary.back() != '\n' ? "\n" : ""))).c_str());
		Logger::WriteMessage(("   " + r.fallbacksStatus + "\n").c_str());
		Assert::IsTrue(r.presented, (wTagPrefix + L"the clip was presented").c_str());
		Assert::IsFalse(summary.empty(), (wTagPrefix + L"no compute-once report in the log (was VP_DEBUG_COMPUTE_ONCE read before this test?)").c_str());
		auto field = [&summary](const char* name) {
			const std::string key = std::string(" ") + name + " ";
			const size_t at = summary.find(key);
			return at == std::string::npos ? -1LL : std::atoll(summary.c_str() + at + key.size());
		};
		const long long duplicates = field("duplicates"), unattributed = field("gpu-unattributed"), passes = field("gpu-passes");
		const long long gaps = field("gaps"), hidden = field("hidden-copies"), gpuHidden = field("gpu-hidden-copies");
		const long long rulesMatched = field("gpu-rules-matched"), privateRulesMatched = field("gpu-private-rules-matched");
		Logger::WriteMessage(expectLogLine.c_str());
		std::string missing;
		for (size_t at = 0; at <= expect.size();)
		{
			size_t end = expect.find(',', at);
			if (end == std::string::npos)
				end = expect.size();
			const std::string unit = expect.substr(at, end - at);
			at = end + 1;
			if (unit.empty())
				continue;
			bool seen = false;
			for (size_t i = from; i < r.log.size() && !seen; ++i)
				seen = r.log[i].find("Compute-once unit " + unit + " variant ") != std::string::npos;
			if (!seen)
				missing += (missing.empty() ? "" : " ") + unit;
		}
		Logger::WriteMessage(("== compute-once " + tagPrefix + std::string(isBaseline ? "BEFORE (baseline)" : "AFTER") + ": hidden-copies cpu "
			+ std::to_string(hidden) + " gpu " + std::to_string(gpuHidden) + ", gaps " + std::to_string(gaps) + ", gpu rules matched "
			+ std::to_string(rulesMatched) + " (private " + std::to_string(privateRulesMatched) + "), expected units missing: "
			+ (missing.empty() ? std::string("none") : missing) + "\n").c_str());
		Assert::IsTrue(passes > 0, (wTagPrefix + L"the GPU attribution saw no pass").c_str());
		Assert::IsTrue(rulesMatched > 0, (wTagPrefix + L"no seeded GPU rule matched a pass (the attribution rules see nothing)").c_str());
		Assert::IsTrue(missing.empty(), (wTagPrefix + L"expected units never counted (mis-keyed or not run): "
			+ std::wstring(missing.begin(), missing.end())).c_str());
		Assert::AreEqual(0LL, gaps, (wTagPrefix + L"units noted without a source frame (seq < 0): see the gap lines").c_str());
		if (isBaseline)
		{
			// BEFORE: the known private copies must be SEEN, so the AFTER zero is not vacuous. Reported, not hidden.
			Assert::IsTrue(hidden + gpuHidden > 0, L"BEFORE run: no hidden copy detected (the private-copy rows see nothing)");
			return;
		}
		Assert::AreEqual(0LL, duplicates, (wTagPrefix + L"shared units computed more than once per (frame, variant): see the DUPLICATE lines").c_str());
		Assert::AreEqual(0LL, unattributed, (wTagPrefix + L"GPU passes without an owner: see the gpu UNATTRIBUTED lines").c_str());
		Assert::AreEqual(0LL, hidden, (wTagPrefix + L"CPU hidden copies of shared units: see the HIDDEN-COPY lines").c_str());
		Assert::AreEqual(0LL, gpuHidden, (wTagPrefix + L"GPU hidden copies of shared units: see the gpu HIDDEN-COPY lines").c_str());
	}
}

namespace Tests
{
	TEST_CLASS(RendererCaptureHarnessTests)
	{
	public:
		// Whatever a test left (a failed test skips its own restores): the harness defaults and no
		// test environment variables for the next test.
		TEST_METHOD_CLEANUP(ResetHarness)
		{
			ResetHarnessDefaults();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(OnScreenLiveExtrasAndEstimateAhead)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuOnScreen")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OnScreenLiveExtrasAndEstimateAhead)
		{
			const HarnessScope harnessScope;
			// Overnight only (owner 2026-10-13): VP_TEST_HARNESS_ONSCREEN=1 with
			// VP_TEST_GPU=hardware. A small window on the screen gets real
			// refresh statistics, so VP's live extras planner and estimate ahead
			// run: 23.976p with the de-judder (standard and gpu, ahead on and
			// off) and 59.94p (standard and gpu). A report: the de-judder and
			// presentation lines and the log's de-judder summary per run.
			char* v = nullptr;
			size_t n = 0;
			const bool on = _dupenv_s(&v, &n, "VP_TEST_HARNESS_ONSCREEN") == 0 && v && std::string(v) == "1";
			std::free(v);
			if (!on)
			{
				Logger::WriteMessage("SKIP-OPT-IN OnScreenLiveExtrasAndEstimateAhead: VP_TEST_HARNESS_ONSCREEN=1 only; not run\n");
				return;
			}
			if (!RequireHardwareOrSkip("OnScreenLiveExtrasAndEstimateAhead")) return;
			char* sv = nullptr;
			const double seconds = _dupenv_s(&sv, &n, "VP_TEST_HARNESS_SECONDS") == 0 && sv ? std::atof(sv) : 60.0;
			std::free(sv);
			struct Case { const char* name; const char* path; bool film; const char* extra; };
			const Case cases[] = {
				{ "23.976p standard, ahead on", "standard", true, "dejudder_strength: 0.25@occlusion_mask: on@" },
				{ "23.976p gpu, ahead on", "gpu", true, "dejudder_strength: 0.25@occlusion_mask: on@" },
				{ "23.976p standard, ahead off", "standard", true, "dejudder_strength: 0.25@occlusion_mask: on@dejudder_estimate_ahead: off@" },
				{ "23.976p gpu, ahead off", "gpu", true, "dejudder_strength: 0.25@occlusion_mask: on@dejudder_estimate_ahead: off@" },
				{ "59.94p standard", "standard", false, "" },
				{ "59.94p gpu", "gpu", false, "" } };
			// Render-ahead follow-up 2026-10-17: this test runs the per-refresh planner (render_ahead
			// off), which needs DXGI frame statistics. On a display without them (the laptop's
			// internal panel) every film case held with "timing not known: display rate" and the
			// test passed vacuously. Such a run is now reported INCONCLUSIVE with the marker
			// SKIP-NO-DISPLAY-TIMING (run_chain_gate.ps1 fails on it when on-screen is requested).
			// VP_TEST_HARNESS_FULLSCREEN=1|both: the fullscreen pass (reported separately).
			int failures = 0;
			for (const int mode : OnScreenModes())
			{
			g_harnessFullscreen = mode;
			const std::string modeName = OnScreenModeName(mode);
			int noTiming = 0, filmCases = 0, filmWithExtras = 0;
			for (const Case& c : cases)
			{
				std::string extra = c.extra;
				for (char& ch : extra) if (ch == '@') ch = '\n';
				const RunResult r = Run(VideoFrameEncoding::V210, c.path, seconds > 5.0 ? seconds : 60.0, c.film, extra, true);
				Logger::WriteMessage((std::string("== [") + modeName + "] " + c.name + ": presented " + (r.presented ? "yes" : "NO")).c_str());
				Logger::WriteMessage(("   de-judder: " + r.dejudderStatus).c_str());
				Logger::WriteMessage(("   presentation: " + r.presentationStatus).c_str());
				std::string lastAhead, lastHold, phase;
				int extrasLines = 0;
				for (const std::string& line : r.log)
				{
					if (line.find("De-judder estimate ahead:") != std::string::npos) lastAhead = line;
					if (line.find("De-judder: hold") != std::string::npos) lastHold = line;
					if (line.find("De-judder phase:") != std::string::npos) phase = line;
					if (line.find("De-judder extra:") != std::string::npos) ++extrasLines;
				}
				Logger::WriteMessage(("   " + phase).c_str());
				Logger::WriteMessage(("   " + lastAhead).c_str());
				Logger::WriteMessage(("   " + lastHold).c_str());
				Logger::WriteMessage(("   extras logged: " + std::to_string(extrasLines)).c_str());
				// The GPU used, the dither's vector source and every hold reason.
				std::map<std::string, int> holds;
				for (const std::string& line : r.log)
				{
					if (line.find("VP_TEST_ADAPTER") != std::string::npos || line.find("Sigma-delta vectors") != std::string::npos)
						Logger::WriteMessage(("   " + line).c_str());
					const size_t at = line.find("De-judder: hold (");
					if (at != std::string::npos)
						++holds[line.substr(at + 17, line.find(';', at) - at - 17)];
				}
				for (const auto& hold : holds)
					Logger::WriteMessage(("   hold: " + hold.first + " x" + std::to_string(hold.second)).c_str());
				if (c.film)
				{
					++filmCases;
					filmWithExtras += extrasLines > 0 ? 1 : 0;
					// No statistics: the display rate never became known, so nothing was tested.
					if (extrasLines == 0 && holds.count("timing not known: display rate") > 0)
					{
						++noTiming;
						Logger::WriteMessage("   INCONCLUSIVE: the display gave no frame statistics (timing not known: display rate)");
					}
				}
				failures += r.presented ? 0 : 1;
			}
			Logger::WriteMessage(("-- [" + modeName + "] film cases with extras " + std::to_string(filmWithExtras) + " of " +
				std::to_string(filmCases) + ", without display timing " + std::to_string(noTiming)).c_str());
			if (noTiming > 0)
				Logger::WriteMessage(("SKIP-NO-DISPLAY-TIMING OnScreenLiveExtrasAndEstimateAhead: [" + modeName + "] " +
					std::to_string(noTiming) + " film case(s) held for want of DXGI frame statistics; outcome INCONCLUSIVE "
					"(the per-refresh planner needs statistics; render_ahead runs open loop: see OnScreenRenderAheadExtras)\n").c_str());
			}
			Assert::AreEqual(0, failures, L"every on-screen run presented frames");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RecordedStreamReplaysThroughTheRenderer)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RecordedStreamReplaysThroughTheRenderer)
		{
			const HarnessScope harnessScope;
			// Owner 2026-10-15: a recording from VideoProcessorStreamRecorder
			// (frames.csv: hardware times, periods since the previous frame,
			// bit-exact repeats) replayed through the real renderer with
			// pulldown on - its timing, gaps, jitter and repeat cadence as
			// captured. VP_TEST_STREAM_DIR=<recording folder>; without it a
			// synthetic recording (24p in 29.97 Hz with a 2-frame gap) checks
			// the replay itself. Hardware only.
			if (!RequireHardwareOrSkip("RecordedStreamReplaysThroughTheRenderer")) return;
			char* dirValue = nullptr;
			size_t dn = 0;
			std::string dir = _dupenv_s(&dirValue, &dn, "VP_TEST_STREAM_DIR") == 0 && dirValue ? dirValue : "";
			std::free(dirValue);
			const bool synthetic = dir.empty();
			if (synthetic)
			{
				// 29.97 Hz, 24p carried with one repeat in five, frames 90-91 missed.
				dir = Here() + "stream-replay-synthetic";
				CreateDirectoryA(dir.c_str(), nullptr);
				std::ofstream csv(dir + "\\frames.csv", std::ios::trunc);
				csv << "index,hw_time_100ns,hw_duration_100ns,stream_time,stream_duration,callback_qpc,periods_since_previous,buffered,flags,no_input,hash,exact_repeat,callback_us\n";
				const long long duration = 333667;   // 100 ns units at 29.97 Hz
				int index = 0;
				long long lastSlot = -1;
				for (long long slot = 0; slot < 300; ++slot)
				{
					if (slot == 90 || slot == 91)
						continue;
					const bool repeat = slot % 5 == 4;
					csv << index++ << "," << slot * duration + (slot * 7919 % 2000) << "," << duration << ",0,0,0,"
						<< (lastSlot < 0 ? 0 : slot - lastSlot) << ",0,0x0,0,0," << (repeat ? 1 : 0) << ",0\n";
					lastSlot = slot;
				}
			}
			// The recording: per frame its hardware time, periods and repeat.
			struct Row { long long time = 0, duration = 0; int periods = 0; bool repeat = false; };
			std::vector<Row> rows;
			{
				std::ifstream csv(dir + "\\frames.csv");
				Assert::IsTrue(csv.good(), L"stream replay: no frames.csv");
				std::string line;
				std::getline(csv, line);   // header
				while (std::getline(csv, line))
				{
					std::vector<std::string> f;
					std::stringstream ss(line);
					std::string cell;
					while (std::getline(ss, cell, ',')) f.push_back(cell);
					if (f.size() < 12) continue;
					Row r;
					r.time = std::atoll(f[1].c_str());
					r.duration = std::atoll(f[2].c_str());
					r.periods = std::atoi(f[6].c_str());
					r.repeat = f[11] == "1";
					if (f.size() > 9 && f[9] == "1") continue;   // no input
					rows.push_back(r);
				}
			}
			Assert::IsTrue(rows.size() > 30, L"stream replay: too few frames");
			std::vector<long long> durations;
			for (const Row& r : rows) if (r.duration > 0) durations.push_back(r.duration);
			std::sort(durations.begin(), durations.end());
			const long long duration = durations[durations.size() / 2];
			const double signalHz = 1.0e7 / static_cast<double>(duration);
			// Signal slots: a frame's slot from the periods; missed slots are
			// not sent; the jitter is the hardware time against the slot.
			struct Slot { bool send = false; int content = 0; long long offset100ns = 0; };
			std::vector<Slot> slots;
			int content = 0;
			for (size_t i = 0; i < rows.size(); ++i)
			{
				const int step = i == 0 ? 1 : std::max(1, rows[i].periods);
				for (int k = 1; k < step; ++k) slots.push_back(Slot{});   // missed
				if (!rows[i].repeat) ++content;
				Slot s;
				s.send = true;
				s.content = content;
				const long long ideal = rows[0].time + static_cast<long long>(slots.size()) * duration;
				s.offset100ns = rows[i].time - ideal;
				slots.push_back(s);
			}
			long long maxOffset = 0;
			for (const Slot& s : slots) if (s.send) maxOffset = std::max(maxOffset, s.offset100ns);
			FramePlan plan;
			plan.rateNumerator = static_cast<int>(std::lround(signalHz * 1000.0));
			plan.rateDenominator = 1000;
			plan.step = [slots, maxOffset](int n)
			{
				FrameStep f;
				if (n >= static_cast<int>(slots.size())) { f.send = false; return f; }
				f.send = slots[n].send;
				f.content = slots[n].content;
				f.timestampOffsetUs = (slots[n].offset100ns - maxOffset) / 10;   // never ahead of its slot
				return f;
			};
			const double seconds = std::min(60.0, slots.size() / signalHz);
			const RunResult r = Run(VideoFrameEncoding::V210, "standard", seconds, false,
				"dejudder_strength: 0.25\ndejudder_pulldown: on\n", false, &plan);
			char head[160];
			std::snprintf(head, sizeof(head), "== stream replay (%s): %zu frames at %.3f Hz, %.1f s",
				synthetic ? "synthetic" : dir.c_str(), rows.size(), signalHz, seconds);
			Logger::WriteMessage(head);
			Logger::WriteMessage(("   de-judder: " + r.dejudderStatus).c_str());
			int locks = 0, missed = 0, invalidations = 0;
			for (const std::string& line : r.log)
			{
				if (line.find("Pulldown:") != std::string::npos) { ++locks; Logger::WriteMessage(("   " + line).c_str()); }
				if (line.find("capture missed") != std::string::npos) { ++missed; Logger::WriteMessage(("   " + line).c_str()); }
				if (line.find("motion invalidated") != std::string::npos) ++invalidations;
			}
			Logger::WriteMessage(("   pulldown lines " + std::to_string(locks) + ", missed lines " + std::to_string(missed) +
				", invalidations " + std::to_string(invalidations)).c_str());
			Assert::IsTrue(r.presented, (L"stream replay: frames presented\n" + r.Tail()).c_str());
			if (synthetic)
			{
				Assert::IsTrue(r.Logged("(4 new of 5)"), (L"synthetic replay: pulldown locks\n" + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("capture missed"), (L"synthetic replay: the gap is counted\n" + r.Tail()).c_str());
			}
		}

		// Part B0/B1 helper: parse NVIDIA ahead pairs taken/missed & WaitingSlot counts from a RunResult log.
		struct AheadPairMetrics
		{
			unsigned long long taken = 0;
			unsigned long long missed = 0;
			unsigned long long totalTaken = 0;
			unsigned long long totalMissed = 0;
			unsigned long long warmupTaken = 0;
			unsigned long long warmupMissed = 0;
			unsigned long long p1Deferred = 0;
			unsigned long long waitTooEarly = 0;
			unsigned long long waitReleasePending = 0;
			unsigned long long waitPinned = 0;
			unsigned long long waitOwnerForm = 0;
			bool sawAnalysisSummary = false;
			unsigned long long analysisProcessed = 0;
			unsigned long long analysisDropped = 0;
			unsigned long long renderThreadUnpacks = 0;
			double shareUsedPct() const
			{
				const unsigned long long tot = taken + missed;
				return tot > 0 ? (100.0 * static_cast<double>(taken) / static_cast<double>(tot)) : 0.0;
			}
			double totalShareUsedPct() const
			{
				const unsigned long long tot = totalTaken + totalMissed;
				return tot > 0 ? (100.0 * static_cast<double>(totalTaken) / static_cast<double>(tot)) : 0.0;
			}
		};

		static AheadPairMetrics ParseAheadPairMetrics(const RunResult& r)
		{
			AheadPairMetrics m;
			unsigned long long logTaken = 0, logMissed = 0;
			struct VecSample { unsigned long long hits = 0, misses = 0, p1Def = 0; };
			std::vector<VecSample> vecSamples;
			for (const std::string& line : r.log)
			{
				const size_t ma = line.find("Motion ahead: ");
				if (ma != std::string::npos)
				{
					const size_t pt = line.find("pairs taken ", ma);
					if (pt != std::string::npos)
						logTaken = std::strtoull(line.c_str() + pt + 12, nullptr, 10);
					const size_t ms = line.find("missed ", pt != std::string::npos ? pt : ma);
					if (ms != std::string::npos)
						logMissed = std::strtoull(line.c_str() + ms + 7, nullptr, 10);
					const size_t pd = line.find("P1 deferred ", ma);
					if (pd != std::string::npos)
						m.p1Deferred = (std::max)(m.p1Deferred, std::strtoull(line.c_str() + pd + 12, nullptr, 10));
				}
				const size_t ah = line.find("(ahead hits ");
				if (ah != std::string::npos)
				{
					VecSample s;
					s.hits = std::strtoull(line.c_str() + ah + 12, nullptr, 10);
					const size_t ms = line.find(", misses ", ah);
					if (ms != std::string::npos)
						s.misses = std::strtoull(line.c_str() + ms + 9, nullptr, 10);
					const size_t pd = line.find(", P1 deferred ", ah);
					if (pd != std::string::npos)
						s.p1Def = std::strtoull(line.c_str() + pd + 14, nullptr, 10);
					vecSamples.push_back(s);
				}
				if (line.find("Skeleton: P1 WaitingSlot") != std::string::npos)
				{
					if (line.find("reason=too_early") != std::string::npos) ++m.waitTooEarly;
					else if (line.find("reason=release_pending") != std::string::npos) ++m.waitReleasePending;
					else if (line.find("reason=pinned") != std::string::npos) ++m.waitPinned;
					else if (line.find("reason=owner_form") != std::string::npos) ++m.waitOwnerForm;
				}
				if (line.find("SourceFrameTap: synchronous dequeue PrepareFrameAnalysis fallback fired") != std::string::npos ||
					line.find("AnalyzeScene: late") != std::string::npos)
					++m.renderThreadUnpacks;
				const size_t fd = line.find("Frame analysis: ");
				if (fd != std::string::npos)
				{
					// Parse exact VpFrameAnalysis::Host teardown summary formats:
					//   "[producer processed X, dropped Z]" (LvrHostTeardown.cpp)
					//   ", producer X frames (last Y ms, Z dropped)" (VpFrameAnalysisHost.h::Summary)
					const size_t pp = line.find("[producer processed ", fd);
					if (pp != std::string::npos)
					{
						unsigned long long proc = 0, drop = 0;
						if (sscanf_s(line.c_str() + pp, "[producer processed %llu, dropped %llu]", &proc, &drop) == 2)
						{
							m.sawAnalysisSummary = true;
							m.analysisProcessed = (std::max)(m.analysisProcessed, proc);
							m.analysisDropped = (std::max)(m.analysisDropped, drop);
						}
					}
					else
					{
						const size_t pr = line.find(", producer ", fd);
						if (pr != std::string::npos)
						{
							unsigned long long proc = 0, drop = 0;
							double lastMs = 0.0;
							if (sscanf_s(line.c_str() + pr, ", producer %llu frames (last %lf ms, %llu dropped)", &proc, &lastMs, &drop) == 3)
							{
								m.sawAnalysisSummary = true;
								m.analysisProcessed = (std::max)(m.analysisProcessed, proc);
								m.analysisDropped = (std::max)(m.analysisDropped, drop);
							}
						}
					}
				}
			}
			// Prefer the 5-second periodic "Vector engine: N pairs (ahead hits H, misses M)" samples over the
			// one-shot frame-24 "Motion ahead:" log line: subtract the first post-warmup sample (t ~ 5 s) from
			// the final sample (t ~ 25 s) so we measure the real 20 s steady-state window.
			if (!vecSamples.empty())
			{
				const VecSample& last = vecSamples.back();
				m.totalTaken = last.hits;
				m.totalMissed = last.misses;
				m.p1Deferred = (std::max)(m.p1Deferred, last.p1Def);
				// Find first sample after warm-up (index 1 if >= 3 samples, i.e. t=5s when t=0s was index 0).
				size_t baseIdx = 0;
				if (vecSamples.size() >= 3)
					baseIdx = 1;
				else if (vecSamples.size() == 2 && (vecSamples[0].hits + vecSamples[0].misses) > 0)
					baseIdx = 0;
				else
					baseIdx = vecSamples.size(); // single sample: use cumulative
				if (baseIdx < vecSamples.size() &&
					last.hits >= vecSamples[baseIdx].hits &&
					last.misses >= vecSamples[baseIdx].misses)
				{
					m.warmupTaken = vecSamples[baseIdx].hits;
					m.warmupMissed = vecSamples[baseIdx].misses;
					m.taken = last.hits - m.warmupTaken;
					m.missed = last.misses - m.warmupMissed;
				}
				else
				{
					m.taken = last.hits;
					m.missed = last.misses;
				}
			}
			else
			{
				m.taken = m.totalTaken = logTaken;
				m.missed = m.totalMissed = logMissed;
			}
			return m;
		}

		static std::vector<std::vector<BYTE>> BuildPreRenderedDvTunnelFrames(int w, int h, size_t count, bool fullRange, int shiftPerFrame = 8)
		{
			std::vector<std::vector<BYTE>> frames;
			frames.reserve(count);
			const auto dmPackets = Tests::DvSender::Packetize(Tests::DvSender::DmBody());
			for (size_t f = 0; f < count; ++f)
			{
				Tests::DvSender::SenderPicture pic(fullRange, static_cast<uint32_t>(w), static_cast<uint32_t>(h));
				const int shift = static_cast<int>(f) * shiftPerFrame;
				for (int y = 0; y < h; ++y)
				{
					for (int x = 0; x < w; ++x)
					{
						const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x);
						const uint16_t bar = static_cast<uint16_t>((((x + shift) / 32) & 1) ? 3100u : 400u);
						pic.intensity[idx] = static_cast<uint16_t>(bar + ((y & 63) * 4));
						pic.chroma[idx] = static_cast<uint16_t>(2048 + (((x + y) & 127) - 64));
						pic.Pack(idx);
					}
				}
				pic.Embed(dmPackets);
				frames.push_back(std::move(pic.input));
			}
			return frames;
		}

		static void AssertSourceKeptTime(const RunResult& r, const wchar_t* label)
		{
			const double halfFrame = 0.5 * r.sourcePeriodMs;
			char buf[256];
			std::snprintf(buf, sizeof(buf), "Source timing: frames=%zu period=%.2f ms maxLate=%.2f ms p95Late=%.2f ms overHalf=%zu (limit %.2f ms)\n",
				r.framesSent, r.sourcePeriodMs, r.maxSourceLatenessMs, r.p95SourceLatenessMs, r.framesLateHalfPeriod, halfFrame);
			Logger::WriteMessage(buf);
			Assert::IsTrue(r.framesSent > 0 && r.maxSourceLatenessMs <= halfFrame,
				(std::wstring(label) + L": INVALID TEST (Part B0) - test source fell more than half a frame behind: " + HarnessWide(buf)).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(OpticalFlowIsTheDefaultMotionSource)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OpticalFlowIsTheDefaultMotionSource)
		{
			const HarnessScope harnessScope;
			// Part B1 (T2): hardened — pre-rendered timed source (B0), warm shaders first, >= 20 s after warm-up,
			// at 1080p and 4K, v210 AND Dolby Vision tunnel; requires >= 80% NVIDIA pairs used (RED otherwise).
			if (!RequireHardwareOrSkip("OpticalFlowIsTheDefaultMotionSource")) return;
			auto source = [](const RunResult& r) {
				std::string last;
				for (const std::string& line : r.log)
					if (line.find("De-judder motion:") != std::string::npos) last = line;
				return last;
			};
			// Verify optical_flow: off runs the block searches (short 1080p check).
			{
				FramePlan offPlan = RatePlan(HarnessMonitorHz() * 0.4);
				offPlan.preRenderCount = 12;
				offPlan.enforceSourceOnTime = true;
				const RunResult off = Run(VideoFrameEncoding::V210, "gpu", 5.0, false,
					"dejudder_strength: 0.25\noptical_flow: off\n", false, &offPlan);
				AssertSourceKeptTime(off, L"T2 optical_flow off");
				Assert::IsTrue(off.presented, L"off run presented");
				Assert::IsTrue(source(off).find("block searches (optical_flow off)") != std::string::npos,
					(L"optical_flow: off runs the searches\n" + off.Tail()).c_str());
			}
			// Warm shaders once before the 20s legs.
			{
				FramePlan warm; warm.rateNumerator = 24000; warm.preRenderCount = 8;
				(void)Run(VideoFrameEncoding::V210, "gpu", 3.0, true, "dejudder_strength: 0.25\n", false, &warm);
			}
			struct Leg { const char* name; int w; int h; bool dv; };
			const Leg legs[] = {
				{ "1080p v210", 1920, 1080, false },
				{ "4K v210", 3840, 2160, false },
				{ "1080p DV tunnel", 1920, 1080, true },
				{ "4K DV tunnel", 3840, 2160, true },
			};
			for (const Leg& leg : legs)
			{
				g_harnessWidth = leg.w;
				g_harnessHeight = leg.h;
				g_harnessDolbyVision = leg.dv;
				g_harnessDvFrames.clear();
				if (leg.dv)
					g_harnessDvFrames = BuildPreRenderedDvTunnelFrames(leg.w, leg.h, 12, false, 8);
				FramePlan plan;
				plan.rateNumerator = 24000;
				plan.rateDenominator = 1001;
				plan.preRenderCount = 12;
				plan.enforceSourceOnTime = true;
				g_harnessDelayBudgetMs = 250;
				g_harnessQueueCapacity = 16;
				const RunResult on = Run(leg.dv ? VideoFrameEncoding::R210 : VideoFrameEncoding::V210,
					"gpu", 28.0, true, "dejudder_strength: 0.25\ncapture_upload: early\n", false, &plan);
				g_harnessDelayBudgetMs = 0;
				g_harnessDolbyVision = false;
				g_harnessDvFrames.clear();
				const AheadPairMetrics m = ParseAheadPairMetrics(on);
				char summary[384];
				std::snprintf(summary, sizeof(summary),
					"T2 [%s]: used=%llu missed=%llu share=%.1f%% p1Def=%llu waitSlot(early=%llu rel=%llu pin=%llu own=%llu) src=%s\n",
					leg.name, m.taken, m.missed, m.shareUsedPct(), m.p1Deferred,
					m.waitTooEarly, m.waitReleasePending, m.waitPinned, m.waitOwnerForm, source(on).c_str());
				Logger::WriteMessage(summary);
				const std::wstring wName = HarnessWide(leg.name);
				AssertSourceKeptTime(on, wName.c_str());
				Assert::IsTrue(on.presented, (wName + L": presented\n" + on.Tail()).c_str());
				Assert::IsTrue(source(on).find("optical-flow engine") != std::string::npos,
					(wName + L": NVIDIA optical-flow engine must be active\n" + on.Tail()).c_str());
				Assert::IsTrue(m.taken + m.missed > 0 && m.shareUsedPct() >= 80.0,
					(wName + L": T2 requires >= 80% NVIDIA pairs used: " + HarnessWide(summary)).c_str());
				// Planner Q1: restored unconditional assertion — with >= 80% pairs computed ahead, camera motion comes from the engine.
				bool aheadLogged = false, cameraFromEngine = false;
				for (const std::string& line : on.log)
				{
					aheadLogged = aheadLogged || line.find("optical-flow engine (computed ahead") != std::string::npos;
					cameraFromEngine = cameraFromEngine || line.find("camera from the engine") != std::string::npos;
				}
				Assert::IsTrue(aheadLogged, (wName + L": optical-flow engine (computed ahead) must be logged\n" + on.Tail()).c_str());
				Assert::IsTrue(cameraFromEngine, (wName + L": pairs computed ahead must report camera from the engine\n" + on.Tail()).c_str());
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(FallbacksEngagedIsPopulatedByTheCaptureUnpackFallback)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FallbacksEngagedIsPopulatedByTheCaptureUnpackFallback)
		{
			const HarnessScope harnessScope;
			// r6 fix 7 (vp-no-silent-fallbacks): the capture GPU unpack's automatic CPU fallback is
			// listed under "Fallbacks engaged"; a clean run says "none".
			if (!RequireHardwareOrSkip("FallbacksEngagedIsPopulatedByTheCaptureUnpackFallback")) return;
			// WAIVER-C5-FBCLEAN (lead 18): "none" is only true where every OTHER entry is legitimately released, so both legs run:
			//  - the Beta lane (fbo_float32 at its default auto = float32 intermediates): "picture precision" is released there
			//    (PicturePrecision::Classify); the Stable 7.360 lane has no float32 switch and lists it by design (S-12BIT);
			//  - B1 (plan d7, gate-union-b1 condition 3): the `vector_demand: off` override is deleted. With the engine ON at its
			//    defaults the W2-C1 (B9) NoStarter entries "vector_engine" and "motion engine" (a 59.94p video source starts no
			//    de-judder) are released by B1's engine switch (DecideForHost), so the clean leg must still read "none".
			// The same configuration on the forced-fallback leg, so the capture GPU unpack is the first (only) entry listed.
			const std::string released;   // no override: the engine ON at its defaults
			_putenv_s("VP_TEST_HARNESS_BETA", "1");
			// Pre-warm the Beta shader cache so cold compile does not occupy the 2 s measurement window.
			(void)Run(VideoFrameEncoding::V210, "gpu", 1.0, false, released);
			{
				const RunResult clean = Run(VideoFrameEncoding::V210, "gpu", 3.0, false, released);
				Assert::AreEqual(std::string("Fallbacks engaged: none"), clean.fallbacksStatus, (L"clean\n" + clean.Tail()).c_str());
			}
			_putenv_s("VP_TEST_CAPTURE_UNPACK_FAIL", "1");
			const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 3.0, false, released);
			_putenv_s("VP_TEST_CAPTURE_UNPACK_FAIL", "");
			_putenv_s("VP_TEST_HARNESS_BETA", "");
			Logger::WriteMessage(("fallbacks: " + r.fallbacksStatus + "\n").c_str());
			Assert::IsTrue(r.fallbacksStatus.find("Fallbacks engaged: capture GPU unpack (CPU formatters") == 0,
				(L"the fallback listed\n" + r.Tail()).c_str());
			Assert::IsTrue(r.Logged("Fallbacks engaged: capture GPU unpack"), (L"logged once\n" + r.Tail()).c_str());
			Assert::IsTrue(r.presented, (L"frames presented on the CPU path\n" + r.Tail()).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(LowFrameRateSourcesDoNotCrash)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LowFrameRateSourcesDoNotCrash)
		{
			const HarnessScope harnessScope;
			// r6 fix 5 (queue item 25): a 6 fps source crashed the Beta renderer. Low rates (below
			// CaptureRateBounds' 10 Hz floor too) run through the real renderer with the de-judder,
			// interpolation and render-ahead on, on both capture paths, without a crash.
			if (!RequireHardwareOrSkip("LowFrameRateSourcesDoNotCrash")) return;
			// numerator/denominator: the frames' rate. The signal's mode stays at 24p (a DisplayMode
			// below 10 Hz is refused upstream); file: timed file frames carrying the low film rate,
			// else captured frames delivered at the low rate under the 24p mode.
			struct Case { int numerator; int denominator; bool file; const char* path; const char* extra; };
			const Case cases[] = {
				{ 6000, 1000, true, "gpu", "dejudder_strength: 0.25\n" },
				{ 6000, 1000, true, "standard", "dejudder_strength: 0.25\ninterpolation: auto\n" },
				{ 6000, 1001, true, "gpu", "dejudder_strength: 0.25\nrender_ahead: on\nrender_ahead_queue_credit: on\n" },
				{ 6000, 1000, false, "gpu", "dejudder_strength: 0.25\ninterpolation: auto\n" },
				{ 8000, 1000, true, "gpu", "interpolation: always\n" },
				{ 12000, 1000, false, "gpu", "dejudder_strength: 0.25\n" },
				{ 3000, 1000, true, "gpu", "dejudder_strength: 0.25\n" } };
			for (const bool beta : { false, true })
			for (const Case& c : cases)
			{
				_putenv_s("VP_TEST_HARNESS_BETA", beta ? "1" : "");
				FramePlan plan;
				plan.rateNumerator = 24000;
				plan.rateDenominator = 1001;
				plan.paceScale = (24000.0 / 1001.0) / (static_cast<double>(c.numerator) / c.denominator);
				if (c.file)
				{
					plan.fileRateNumerator = static_cast<unsigned>(c.numerator);
					plan.fileRateDenominator = static_cast<unsigned>(c.denominator);
				}
				plan.step = [](int n) { FrameStep f; f.content = n; return f; };
				const RunResult r = Run(VideoFrameEncoding::V210, c.path, 4.0, true, c.extra, false, &plan);
				char name[160];
				snprintf(name, sizeof(name), "%s %.3f fps %s %s [%s]", beta ? "Beta" : "Default",
					static_cast<double>(c.numerator) / c.denominator, c.file ? "file" : "captured", c.path, c.extra);
				Logger::WriteMessage((std::string("== ") + name + ": presented " + (r.presented ? "yes" : "NO") +
					"; " + r.dejudderStatus + "; " + r.fallbacksStatus + "\n").c_str());
				const std::wstring wname(name, name + strlen(name));
				Assert::IsTrue(r.created, (wname + L": renderer created\n" + r.Tail()).c_str());
				Assert::IsTrue(r.presented, (wname + L": frames presented\n" + r.Tail()).c_str());
			}
			_putenv_s("VP_TEST_HARNESS_BETA", "");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ByteIdenticalToTheR6BaselineWithThePlaceholdersOff)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ByteIdenticalToTheR6BaselineWithThePlaceholdersOff)
		{
			const HarnessScope harnessScope;
			// The skeleton's promise (ADR-0015): with every placeholder slot off (the default) the
			// rendered output is byte-identical to the build before the skeleton (fix/r6-baseline).
			// VP_TEST_BASELINE_RENDERER_DLL names that build's VideoProcessorVPRenderer.dll; the same
			// still picture is rendered by both DLLs and the rendered-output captures' raw R10 hashes
			// compared (dither and deband off, so the picture is deterministic).
			// W6 fix A1: a missing or incompatible baseline logs SKIP-NO-BASELINE / SKIP-INCOMPATIBLE-BASELINE (the chain gate
			// fails on both) and fails under VP_TEST_REQUIRE_HARDWARE=1, as at W1.
			// VP_TEST_BASELINE_CONFIGS=extraction (W6 extraction identity, bill-extraction H2; refs/108 s5.2) adds the VP-V
			// pathway configurations below to each case; without it the test is unchanged.
			if (!RequireHardwareOrSkip("ByteIdenticalToTheR6BaselineWithThePlaceholdersOff")) return;
			std::string baseline;
			if (!HardwarePrerequisites::BaselineRendererOrSkip("ByteIdenticalToTheR6BaselineWithThePlaceholdersOff",
				"VP_TEST_BASELINE_RENDERER_DLL", VP_LIBPLACEBO_PLUGIN_API_VERSION, baseline))
				return;
			// TD-41 sibling: Verify baseline DLL is canonically distinct from the current VP-V DLL.
			const std::string currentDll = SettingsTestSupport::ResolveBesideOrParent(Here(), "vprenderer\\VideoProcessorVPRenderer.dll");
			Assert::AreNotEqual(HarnessCanonicalPathLowerW(baseline), HarnessCanonicalPathLowerW(currentDll),
				L"TD-41: VP_TEST_BASELINE_RENDERER_DLL resolves to the same canonical file as the current VP-V DLL");
			const std::string wantAdapter = HarnessEnvText("VP_TEST_ADAPTER");
			FramePlan plan;
			plan.captureAtSeconds = 2.5;
			plan.retryRefusedCapture = true;
			plan.step = [](int) { return FrameStep{ true, 0, 0 }; };
			// The default (B3 on since 2026-10-24) and the explicit pre-B3 path (the r6 reference).
			const std::string extra = "[vprenderer.Default]\ndithering: off\ndeband: off\n";
			const std::string preB3 = extra + "[vpv]\npipeline_entrance_once: off\n";
			struct Case { const char* name; VideoFrameEncoding encoding; const char* path; bool film; };
			const Case cases[] = { { "v210 gpu 23.976", VideoFrameEncoding::V210, "gpu", true },
				{ "v210 standard 59.94", VideoFrameEncoding::V210, "standard", false } };
			std::string failures;
			for (const Case& c : cases)
			{
				g_harnessRendererDll.clear();
				const RunResult ours = Run(c.encoding, c.path, 3.5, c.film, extra, false, &plan);
				std::string adapterOurs;
				const bool oursParsed = LastRunAdapterName(adapterOurs);
				const RunResult oursPreB3 = Run(c.encoding, c.path, 3.5, c.film, preB3, false, &plan);
				std::string adapterPreB3;
				const bool preB3Parsed = LastRunAdapterName(adapterPreB3);
				g_harnessRendererDll = baseline;
				const RunResult theirs = Run(c.encoding, c.path, 3.5, c.film, extra, false, &plan);
				std::string adapterTheirs;
				const bool theirsParsed = LastRunAdapterName(adapterTheirs);
				g_harnessRendererDll.clear();
				const std::string a = CaptureHash(ours), a0 = CaptureHash(oursPreB3), b = CaptureHash(theirs);
				Logger::WriteMessage((std::string("== ") + c.name + ": skeleton (B3 default) " + a + ", skeleton (B3 off) " + a0 +
					", r6 " + b + "\n").c_str());
				VerifyAdapterPair(c.name, "after", adapterOurs, oursParsed, "before", adapterTheirs, theirsParsed, wantAdapter, failures);
				VerifyAdapterPair(std::string(c.name) + " (B3 off)", "after", adapterPreB3, preB3Parsed, "before", adapterTheirs, theirsParsed, wantAdapter, failures);
				if (a.empty() || a0.empty() || b.empty())
					failures += std::string(c.name) + ": a capture is missing; ";
				else
				{
					if (a != b)
						failures += std::string(c.name) + ": the output (B3 default) differs from the r6 baseline; ";
					if (a0 != b)
						failures += std::string(c.name) + ": the output (B3 off) differs from the r6 baseline; ";
				}
				// The extraction configurations, each written explicitly for both DLLs (the before DLL's own defaults differ:
				// analysis_lane was off at W5). (a) the 57f9a545a shipping defaults (lane on, as sealed); (a0) lane off (the W5
				// default and A2's restored one); (b) render_ahead with the queue credit and the de-judder (the refs/108 s5.2
				// profile); (c) lane + resync_event on; (d) the Original pathway. A mismatch re-runs ours once and reports
				// whether ours is self-consistent, so a nondeterministic configuration is told apart from a changed one.
				if (HarnessEnvText("VP_TEST_BASELINE_CONFIGS") != "extraction")
					continue;
				struct Config { const char* name; const char* text; };
				static const Config kExtraction[] = {
					{ "(a) shipping defaults, analysis_lane on", "[vpv.skeleton]\nanalysis_lane: on\n" },
					{ "(a0) analysis_lane off", "[vpv.skeleton]\nanalysis_lane: off\n" },
					{ "(b) render_ahead on", "render_ahead: on\nrender_ahead_queue_credit: on\ndejudder_strength: 0.25\n[vpv.skeleton]\nanalysis_lane: on\n" },
					{ "(c) analysis_lane + resync_event on", "[vpv]\nresync_event: on\n[vpv.skeleton]\nanalysis_lane: on\n" },
					{ "(d) original pathway", "[vpv]\npipeline_original_pathway: on\n" } };
				for (const Config& k : kExtraction)
				{
					const std::string text = extra + k.text;
					g_harnessRendererDll.clear();
					const std::string after = CaptureHash(Run(c.encoding, c.path, 3.5, c.film, text, false, &plan));
					std::string adapterAfter;
					const bool afterParsed = LastRunAdapterName(adapterAfter);
					g_harnessRendererDll = baseline;
					const std::string before = CaptureHash(Run(c.encoding, c.path, 3.5, c.film, text, false, &plan));
					std::string adapterBefore;
					const bool beforeParsed = LastRunAdapterName(adapterBefore);
					g_harnessRendererDll.clear();
					const std::string label = std::string(c.name) + " " + k.name;
					Logger::WriteMessage(("== extraction " + label + ": after " + after + ", before " + before + "\n").c_str());
					VerifyAdapterPair("extraction " + label, "after", adapterAfter, afterParsed, "before", adapterBefore, beforeParsed, wantAdapter, failures);
					if (after.empty() || before.empty())
						failures += label + ": a capture is missing; ";
					else if (after != before)
					{
						const std::string again = CaptureHash(Run(c.encoding, c.path, 3.5, c.film, text, false, &plan));
						Logger::WriteMessage(("   mismatch: ours again " + again +
							(again == after ? " (ours self-consistent)" : " (ours NOT self-consistent)") + "\n").c_str());
						failures += label + ": the output differs from the baseline" +
							(again == after ? std::string() : std::string(" (ours not self-consistent)")) + "; ";
					}
				}
			}
			Assert::IsTrue(failures.empty(), std::wstring(failures.begin(), failures.end()).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DeterminismRunTwiceEverySlotConfigurationWithTheDrain)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DeterminismRunTwiceEverySlotConfigurationWithTheDrain)
		{
			const HarnessScope harnessScope;
			// A still picture rendered twice under the same configuration gives the same output codes
			// (raw_r10_sha256) with entrance_gpu_drain: finish, for the default, the Original pathway
			// and each slot pipeline_slots_off accepts (from the registry's table). All failures are
			// collected and asserted once. A second pass with the drain off only REPORTS differences.
			// VP_TEST_DETERMINISM_SUBSET=1: the default, the Original pathway and the first 2 slots.
			if (!RequireHardwareOrSkip("DeterminismRunTwiceEverySlotConfigurationWithTheDrain")) return;
			const std::string wantAdapter = HarnessEnvText("VP_TEST_ADAPTER");
			struct Config { std::string name, vpv; };
			std::vector<Config> configs = { { "default", "" }, { "original pathway", "pipeline_original_pathway: on\n" } };
			std::vector<std::string> slots = SwitchableSlotNames();
			if (HarnessEnvText("VP_TEST_DETERMINISM_SUBSET") == "1" && slots.size() > 2)
				slots.resize(2);
			for (const std::string& slot : slots)
				configs.push_back({ "slot off " + slot, "pipeline_slots_off: " + slot + "\n" });
			auto extraFor = [](const Config& c, const char* drain) {
				return std::string(kStillPictureSettings) + "[vpv]\nentrance_gpu_drain: " + drain + "\n" + c.vpv;
			};
			std::string failures;
			for (const Config& c : configs)
			{
				const std::string a = StillPictureHash(VideoFrameEncoding::V210, "gpu", true, extraFor(c, "finish"));
				std::string adapterA;
				const bool parsedA = LastRunAdapterName(adapterA);
				const std::string b = StillPictureHash(VideoFrameEncoding::V210, "gpu", true, extraFor(c, "finish"));
				std::string adapterB;
				const bool parsedB = LastRunAdapterName(adapterB);
				Logger::WriteMessage(("== drain finish " + c.name + ": " + a + " vs " + b + "\n").c_str());
				VerifyAdapterPair("drain finish " + c.name, "run1", adapterA, parsedA, "run2", adapterB, parsedB, wantAdapter, failures);
				if (a.empty() || b.empty())
					failures += c.name + ": a capture is missing; ";
				else if (a != b)
					failures += c.name + ": two runs differ with the drain (" + a + " vs " + b + "); ";
			}
			for (const Config& c : configs)
			{
				const std::string a = StillPictureHash(VideoFrameEncoding::V210, "gpu", true, extraFor(c, "off"));
				const std::string b = StillPictureHash(VideoFrameEncoding::V210, "gpu", true, extraFor(c, "off"));
				if (a != b)
					Logger::WriteMessage(("REPORT drain off " + c.name + ": " + a + " vs " + b + "\n").c_str());
			}
			Assert::IsTrue(failures.empty(), WideOf(failures).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(OriginalPathwayByteIdenticalToBill)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OriginalPathwayByteIdenticalToBill)
		{
			const HarnessScope harnessScope;
			// ADR-0019: with pipeline_original_pathway on, the output equals Bill's v2.0.11 @246353416 build's.
			// VP_TEST_BILL_RENDERER_DLL names that build's renderer DLL; the same still picture is
			// rendered by both with a PLAIN configuration (no input-profile section, no capture_path;
			// Bill's schema predates them), Bill's minus the [vpv] section and VP-only keys.
			// The harness drives the renderer through this build's plugin ABI, so only a Bill build
			// with the SAME API version can be driven (the forks number their versions independently).
			if (!RequireHardwareOrSkip("OriginalPathwayByteIdenticalToBill")) return;
			// W6 fix A1: a missing or incompatible Bill DLL logs SKIP-NO-BASELINE / SKIP-INCOMPATIBLE-BASELINE (the chain gate
			// fails on both) and fails under VP_TEST_REQUIRE_HARDWARE=1, as at W1.
			std::string bill;
			if (!HardwarePrerequisites::BaselineRendererOrSkip("OriginalPathwayByteIdenticalToBill",
				"VP_TEST_BILL_RENDERER_DLL", VP_LIBPLACEBO_PLUGIN_API_VERSION, bill))
				return;
			// A mismatch is allowed ONLY for a registered fix. Every entry needs a divergence-register id
			// registered by the owner (testCase is "<case name> vs bill"); the list is empty on purpose.
			// Never add an entry without that id.
			struct AllowedMismatch { const char* testCase; const char* divergenceId; const char* reason; };
			static const std::array<AllowedMismatch, 0> kRegisteredFixes = {};
			auto allowed = [&](const std::string& testCase) {
				for (const AllowedMismatch& f : kRegisteredFixes)
					if (testCase == f.testCase) return true;
				return false;
			};
			const std::string ours = std::string(kStillPictureSettings) + "[vpv]\npipeline_original_pathway: on\n";
			const std::string theirs = StripVpOnlyConfig(ours);
			struct Case
			{
				const char* name;
				VideoFrameEncoding encoding;
				bool film;
				bool moving;
				double pqNits;
				bool applySnapshot;
			};
			// CC-02: preserve original static V210 SDR cases and expand with moving cadence (24 moving frames
			// settling to deterministic content=24 across the capture window), P010 HDR10 PQ, and applySnapshot=true.
			const Case cases[] = {
				{ "v210 59.94", VideoFrameEncoding::V210, false, false, 0.0, false },
				{ "v210 23.976", VideoFrameEncoding::V210, true, false, 0.0, false },
				{ "v210 23.976 moving", VideoFrameEncoding::V210, true, true, 0.0, false },
				{ "p010 hdr10 pq 59.94", VideoFrameEncoding::P010, false, false, 1000.0, false },
				{ "v210 59.94 snapshot", VideoFrameEncoding::V210, false, false, 0.0, true }
			};
			// Non-triviality helper: computes R10 normalized pixel standard deviation from the exact captured PNG
			// (derived bound: > 1.0 / 1023.0 = at least 1 ten-bit code of spatial contrast).
			auto captureHashAndStdDev = [&](const Case& c, const std::string& extra, double& outStdDev) -> std::string {
				outStdDev = 0.0;
				FramePlan plan;
				plan.captureAtSeconds = 2.5;
				plan.retryRefusedCapture = true;
				if (c.moving)
					plan.step = [](int n) { return FrameStep{ true, n < 24 ? n : 24, 0 }; };
				else
					plan.step = [](int) { return FrameStep{ true, 0, 0 }; };
				g_harnessPqSourceNits = c.pqNits;
				g_harnessApplySnapshot = c.applySnapshot;
				RunResult r = Run(c.encoding, "standard", 5.0, c.film, extra, false, &plan);
				std::string hash = CaptureHash(r);
				if (hash.empty())
				{
					Logger::WriteMessage("RETRY original-vs-bill: no capture in the first run, running once more\n");
					r = Run(c.encoding, "standard", 5.0, c.film, extra, false, &plan);
					hash = CaptureHash(r);
				}
				if (!hash.empty() && !r.captureMetadata.empty())
				{
					int cw = 0, ch = 0;
					const std::vector<int> codes = LoadCaptureCodesExact(r.captureMetadata, cw, ch);
					if (cw > 0 && ch > 0 && !codes.empty())
					{
						double sum = 0.0, sumSq = 0.0;
						for (int v : codes)
						{
							const double x = static_cast<double>(v) / 1023.0;
							sum += x;
							sumSq += x * x;
						}
						const double mean = sum / static_cast<double>(codes.size());
						const double var = (std::max)(0.0, sumSq / static_cast<double>(codes.size()) - mean * mean);
						outStdDev = std::sqrt(var);
					}
				}
				return hash;
			};
			constexpr double kMinTenBitContrastStdDev = 1.0 / 1023.0;
			g_harnessPlainConfig = true;   // restored by HarnessScope
			// DIV-ORIG-01 (CLOSED 2026-11-11), owner decision R14-49: a SAME-ADAPTER comparison on the Windows
			// default adapter. VP_TEST_ADAPTER is honoured only by VP-V's renderer and Bill's build has no adapter
			// selection, so the variable is cleared for BOTH renders (it never steers ours here). Each render's
			// adapter is parsed from its own log and the test requires both parsed and equal.
			// VP_TEST_ADAPTER and VP_TEST_ENTRANCE_ONCE are restored even when an assert throws.
			struct EnvRestore
			{
				std::string adapter, once;
				EnvRestore() : adapter(HarnessEnvText("VP_TEST_ADAPTER")), once(HarnessEnvText("VP_TEST_ENTRANCE_ONCE")) {}
				~EnvRestore()
				{
					_putenv_s("VP_TEST_ADAPTER", adapter.c_str());
					_putenv_s("VP_TEST_ENTRANCE_ONCE", once.c_str());
				}
			} envRestore;
			_putenv_s("VP_TEST_ADAPTER", "");
			std::string failures;
			std::string v210BillHash;
			for (const Case& c : cases)
			{
				// Bill first, then ours, both with the variable cleared (default adapter).
				// The harness adds a [vpv] section itself when VP_TEST_ENTRANCE_ONCE=1: not for Bill's build.
				_putenv_s("VP_TEST_ENTRANCE_ONCE", "");
				_putenv_s("VP_TEST_ADAPTER", "");
				g_harnessRendererDll = bill;
				double billStdDev = 0.0;
				const std::string b = captureHashAndStdDev(c, theirs, billStdDev);
				std::string adapterBill;
				const bool billParsed = LastRunAdapterName(adapterBill);
				g_harnessRendererDll.clear();
				_putenv_s("VP_TEST_ENTRANCE_ONCE", envRestore.once.c_str());
				_putenv_s("VP_TEST_ADAPTER", "");
				double oursStdDev = 0.0;
				const std::string a = captureHashAndStdDev(c, ours, oursStdDev);
				std::string adapterOurs;
				const bool oursParsed = LastRunAdapterName(adapterOurs);
				if (std::string(c.name) == "v210 59.94")
					v210BillHash = b;
				Logger::WriteMessage((std::string("== ") + c.name + ": ours (original) " + a + " (std=" + std::to_string(oursStdDev) +
					"), bill " + b + " (std=" + std::to_string(billStdDev) + ")\n").c_str());
				Logger::WriteMessage((std::string("   adapter: ours ") + (oursParsed ? adapterOurs : std::string("(not logged)")) +
					", bill " + (billParsed ? adapterBill : std::string("(not logged)")) + "\n").c_str());
				if (!envRestore.adapter.empty())
					Logger::WriteMessage((std::string("   VP_TEST_ADAPTER=") + envRestore.adapter +
						" ignored by this test: both renders ran on the Windows default adapter\n").c_str());
				if (!billParsed)
				{
					Logger::WriteMessage((std::string("   ADAPTER-NOT-PARSED bill: ") + c.name + "\n").c_str());
					failures += std::string(c.name) + ": Bill's adapter was not logged (unverified); ";
				}
				if (!oursParsed)
				{
					Logger::WriteMessage((std::string("   ADAPTER-NOT-PARSED ours: ") + c.name + "\n").c_str());
					failures += std::string(c.name) + ": our adapter was not logged (unverified); ";
				}
				if (billParsed && oursParsed && adapterBill != adapterOurs)
					failures += std::string(c.name) + ": the two renders used different adapters (ours " + adapterOurs +
						", bill " + adapterBill + "); ";
				const std::string vsBill = std::string(c.name) + " vs bill";
				if (a.empty() || b.empty())
					failures += std::string(c.name) + ": a capture is missing; ";
				else
				{
					if (oursStdDev <= kMinTenBitContrastStdDev || billStdDev <= kMinTenBitContrastStdDev)
						failures += std::string(c.name) + ": degenerate uniform capture (std ours=" +
							std::to_string(oursStdDev) + ", bill=" + std::to_string(billStdDev) + "); ";
					if (a != b && !allowed(vsBill))
						failures += vsBill + ": the Original pathway output differs (" + a + " vs " + b + "); ";
				}
			}
			// CC-02 mandatory in-test negative control: on the exact same V210 59.94 stimulus, running VP-V
			// with pipeline_original_pathway off and a deterministic active VP-V stage (sdr_tone_shape knee
			// + white headroom) MUST produce a different capture hash than Bill (vpvHash != billHash).
			{
				g_harnessRendererDll.clear();
				_putenv_s("VP_TEST_ENTRANCE_ONCE", "");
				_putenv_s("VP_TEST_ADAPTER", "");
				const std::string vpvActive = std::string(kStillPictureSettings) +
					"sdr_tone_shape: knee\nsdr_knee_start: 0.5\nsdr_knee_strength: 1.0\nsdr_white_headroom: 0.2\n"
					"[vpv]\npipeline_original_pathway: off\n";
				double vpvStdDev = 0.0;
				const std::string vpvHash = captureHashAndStdDev(cases[0], vpvActive, vpvStdDev);
				Logger::WriteMessage((std::string("== negative control (VP-V active vs Bill): vpv ") + vpvHash +
					" (std=" + std::to_string(vpvStdDev) + "), bill " + v210BillHash + "\n").c_str());
				if (vpvHash.empty())
					failures += "negative control (VP-V active): capture missing; ";
				else if (vpvStdDev <= kMinTenBitContrastStdDev)
					failures += "negative control (VP-V active): degenerate uniform capture; ";
				else if (!v210BillHash.empty() && vpvHash == v210BillHash)
					failures += "negative control (VP-V active): vpvHash unexpectedly equals billHash; ";
			}
			Assert::IsTrue(failures.empty(), WideOf(failures).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(EverySlotOffEqualsItsOriginalOverrides)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EverySlotOffEqualsItsOriginalOverrides)
		{
			const HarnessScope harnessScope;
			// The slot switch's promise (ADR-0019): switching a slot off equals writing that slot's
			// Original-pathway overrides (OriginalPathway::Overrides()) explicitly, and all slots off
			// equals pipeline_original_pathway on. Where each override is written is
			// SlotOverrideLayout::ForSlot (input-profile keys first, rendering-profile keys such as
			// downscale_light in [vprenderer.Default], [vpv] keys in [vpv]); SlotOverrideLayoutTests (CPU)
			// proves every slot's layout loads with the overrides applied. The slot-off side has
			// "finish" in [vpv] and the slot switch then applies the slot's overrides, including
			// entrance_gpu_drain: off for scaling.rebase; the explicit side writes the drain line once,
			// with the slot's own override value when it has one, else "finish". Failures are collected
			// and asserted once.
			if (!RequireHardwareOrSkip("EverySlotOffEqualsItsOriginalOverrides")) return;
			const std::vector<std::string> slots = SwitchableSlotNames();
			const std::string drain = "[vpv]\nentrance_gpu_drain: finish\n";
			std::string failures;
			for (const std::string& slot : slots)
			{
				// OD 11-15 12:20 (A2): preserve_extended_range is retired, so colour.extended_range has no
				// user-writable off key; skip the retired-key written-override comparison here (allOff == original below still covers it).
				if (slot == "colour.extended_range")
					continue;
				const std::string name = "slot " + slot;
				const SlotOverrideLayout::Layout layout = SlotOverrideLayout::ForSlot(slot, "gpu", "finish");
				const std::string slotOff = StillPictureHash(VideoFrameEncoding::V210, "gpu", true,
					std::string(kStillPictureSettings) + drain + "pipeline_slots_off: " + slot + "\n");
				const std::string written = StillPictureHash(VideoFrameEncoding::V210, layout.capturePath, true,
					SlotOverrideLayout::Extra(layout, kStillPictureSettings));
				Logger::WriteMessage(("== " + name + ": off " + slotOff + ", overrides " + written + "\n").c_str());
				if (slotOff.empty() || written.empty())
					failures += name + ": a capture is missing; ";
				else if (slotOff != written)
					failures += name + ": the switched-off output differs from the written overrides; ";
			}
			std::string all;
			for (const std::string& slot : slots) all += (all.empty() ? "" : ", ") + slot;
			// Rows on slots without an honoured switch (Bill merge 2026-10-31: Bill's chroma default on the
			// placeholder scaling.chroma_upscale) are out of pipeline_slots_off's reach: written explicitly.
			const SlotOverrideLayout::Layout unswitchable = SlotOverrideLayout::ForUnswitchableSlots("gpu", "finish");
			const std::string allOff = StillPictureHash(VideoFrameEncoding::V210, unswitchable.capturePath, true,
				SlotOverrideLayout::Extra(unswitchable, kStillPictureSettings) + "pipeline_slots_off: " + all + "\n");
			const std::string original = StillPictureHash(VideoFrameEncoding::V210, "gpu", true,
				std::string(kStillPictureSettings) + drain + "pipeline_original_pathway: on\n");
			Logger::WriteMessage(("== all slots off " + allOff + ", original pathway " + original + "\n").c_str());
			if (allOff.empty() || original.empty())
				failures += "all slots off: a capture is missing; ";
			else if (allOff != original)
				failures += "all slots off differs from pipeline_original_pathway on; ";
			Assert::IsTrue(failures.empty(), WideOf(failures).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DelayBudgetFrameLadderHoldsTheTotalAtEveryRate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DelayBudgetFrameLadderHoldsTheTotalAtEveryRate)
		{
			const HarnessScope harnessScope;
			// The frame fallback ladder through the real renderer (owner 2026-10-20 item 41, 2026-10-24:
			// ADR-0020). For the 4-, 3- and 2-frame budgets at 23.976/25/30/50/60p, with the motion
			// engine, the de-judder, hiccup repair and the active-picture look-ahead on:
			//   - the renderer plans the expected look-ahead frames, and below 4 says so under
			//     "Fallbacks engaged: look-ahead (...)" (visible, not silent);
			//   - frames are presented with no stall and no renderer failure;
			//   - the capture-to-output delay (ExitLatencyMs, the queue hold plus the render) is the
			//     SAME at every rate for one budget, within a refresh plus measurement jitter;
			//   - recovery: after a one-second capture gap the delay returns to its level.
			if (!RequireHardwareOrSkip("DelayBudgetFrameLadderHoldsTheTotalAtEveryRate")) return;
			const double refreshHz = ExactMonitorHz();
			DelayBudget::Model model;
			model.refreshHz = refreshHz;
			struct Rate { int numerator, denominator; };
			const Rate rates[] = { { 24000, 1001 }, { 25000, 1000 }, { 30000, 1000 }, { 50000, 1000 }, { 60000, 1000 } };
			std::vector<double> rateList;
			for (const Rate& r : rates) rateList.push_back(static_cast<double>(r.numerator) / r.denominator);
			const double refreshMs = 1000.0 / refreshHz;
			std::string failures;
			// The deployed queue_size (32) holds a 267 ms total at 60p (~12 frames); 20 stays inside the
			// harness's 24-buffer source ring.
			g_harnessQueueCapacity = 20;
			for (int frames : { 4, 3, 2 })
			{
				const int budget = static_cast<int>(DelayBudget::BudgetForFrames(frames, rateList, model));
				g_harnessDelayBudgetMs = budget;
				double low = 1e9, high = -1e9;
				for (const Rate& rate : rates)
				{
					const double fps = static_cast<double>(rate.numerator) / rate.denominator;
					const DelayBudget::Plan plan = DelayBudget::Compute(DelayBudget::InputsFor(budget, fps, model));
					FramePlan framePlan;
					framePlan.rateNumerator = rate.numerator;
					framePlan.rateDenominator = rate.denominator;
					framePlan.step = [](int n) { FrameStep f; f.content = n; return f; };
					const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 6.0, true, "dejudder_strength: 0.25\n", false, &framePlan);
					char name[96];
					snprintf(name, sizeof(name), "%d-frame %d ms @%.3f", frames, budget, fps);
					const double median = Median(r.exitLatencyMs);
					char expected[64];
					snprintf(expected, sizeof(expected), "%d look-ahead frames", plan.queueFrames);
					Logger::WriteMessage((std::string("== ") + name + ": presented " + (r.presented ? "yes" : "NO") +
						", delay " + std::to_string(median) + " ms, planned hold " + std::to_string(plan.holdMs) + " ms; " +
						r.fallbacksStatus + "\n").c_str());
					if (!r.presented) failures += std::string(name) + ": not presented; ";
					if (!r.Logged(expected)) failures += std::string(name) + ": no '" + expected + "' plan; ";
					const std::vector<std::string> fbIds = FallbackStatus::Ids(r.fallbacksStatus);
					const bool ladderNote = std::find(fbIds.begin(), fbIds.end(), std::string("look-ahead")) != fbIds.end();
					if (ladderNote != (plan.queueFrames < DelayBudget::kDesignDepth))
						failures += std::string(name) + ": look-ahead fallback note " + (ladderNote ? "shown" : "missing") + "; ";
					if (r.Logged("marking renderer failed") || r.Logged("Render stall"))
						failures += std::string(name) + ": stall/failure; ";
					if (median > 0.0)
					{
						// The TOTAL input-to-light delay (owner 2026-10-24: the same at every rate, equal to the
						// budget). The measured delay runs from the frame's START (the capture timestamp, audit
						// MED 7) to the present: the capture transfer (one SIGNAL frame - the age gate waits it
						// before the hold, as a real card delivers a frame only once it is received), the hold
						// and the render. Outside it, MODELLED constants: the swapchain's 2 refreshes and the
						// display phase (no input-to-light bench yet). So
						//   total = measured + (fixed - processing allowance - transfer)
						// = "hold + transfer + render measured, swapchain + display phase modelled".
						const double renderAllowanceMs = DelayBudget::kProcessingAllowanceMs;
						const double transferMs = 1000.0 / fps;   // the signal is the content rate here
						const double total = median + plan.fixedMs - renderAllowanceMs - transferMs;
						low = (std::min)(low, total);
						high = (std::max)(high, total);
						char line[200];
						snprintf(line, sizeof(line), "   %s: TOTAL %.1f ms (budget %d; measured %.1f + modelled swapchain/phase %.1f)\n",
							name, total, budget, median, plan.fixedMs - renderAllowanceMs - transferMs);
						Logger::WriteMessage(line);
						// ABSOLUTE: the total within half a refresh below the budget and one refresh plus the
						// render allowance above it (vblank phase and render-time jitter).
						if (total < budget - 0.5 * refreshMs || total > budget + refreshMs + renderAllowanceMs)
							failures += std::string(name) + ": total " + std::to_string(total) + " ms vs budget " +
								std::to_string(budget) + " ms; ";
					}
				}
				// The same TOTAL at every rate: it varies by at most a refresh plus 50% of one
				// (render-time and vblank jitter on a desktop GPU).
				char spread[160];
				snprintf(spread, sizeof(spread), "%d-frame %d ms: TOTAL %.1f .. %.1f ms across rates", frames, budget, low, high);
				Logger::WriteMessage((std::string(spread) + "\n").c_str());
				if (high - low > 1.5 * refreshMs)
					failures += std::string(spread) + " (spread above 1.5 refreshes); ";
			}
			// Recovery: a one-second capture gap at 23.976 with the 3-frame budget; the delay of the
			// last second is back at the level before the gap (within a refresh).
			{
				g_harnessDelayBudgetMs = static_cast<int>(DelayBudget::BudgetForFrames(3, rateList, model));
				FramePlan framePlan;
				framePlan.rateNumerator = 24000;
				framePlan.rateDenominator = 1001;
				const int gapStart = 72, gapEnd = 96;   // frames 3 s .. 4 s
				framePlan.step = [gapStart, gapEnd](int n) { FrameStep f; f.content = n; f.send = n < gapStart || n >= gapEnd; return f; };
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 9.0, true, "dejudder_strength: 0.25\n", false, &framePlan);
				std::vector<double> before, after;
				for (const auto& t : r.trend)
				{
					if (t.seconds > 1.5 && t.seconds < 2.9) before.push_back(t.exitLatencyMs);
					if (t.seconds > 7.5) after.push_back(t.exitLatencyMs);
				}
				const double b = Median(before), a = Median(after);
				Logger::WriteMessage(("== recovery: delay before the gap " + std::to_string(b) + " ms, after " +
					std::to_string(a) + " ms; " + r.fallbacksStatus + "\n").c_str());
				if (!r.presented) failures += "recovery: not presented; ";
				if (b > 0.0 && a > 0.0 && std::fabs(a - b) > refreshMs)
					failures += "recovery: the delay did not return (" + std::to_string(b) + " -> " + std::to_string(a) + " ms); ";
			}
			// render_ahead on: its constant total across rates is not verified yet (PENDING-RA), so the
			// renderer says so under "Fallbacks engaged: delay budget (render-ahead ...)" - never silent.
			{
				g_harnessDelayBudgetMs = static_cast<int>(DelayBudget::BudgetForFrames(4, rateList, model));
				FramePlan framePlan;
				framePlan.rateNumerator = 24000;
				framePlan.rateDenominator = 1001;
				framePlan.step = [](int n) { FrameStep f; f.content = n; return f; };
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 6.0, true,
					"dejudder_strength: 0.25\nrender_ahead: on\nrender_ahead_queue_credit: on\n", false, &framePlan);
				Logger::WriteMessage(("== render_ahead on: " + r.fallbacksStatus + "\n").c_str());
				const bool renderAheadRan = r.Logged("Render-ahead") || r.Logged("render-ahead");
				if (renderAheadRan && r.fallbacksStatus.find("delay budget") == std::string::npos &&
					r.fallbacksStatus.find("render-ahead") == std::string::npos)
					failures += "render_ahead on: no visible delay-budget note; ";
			}
			// A queue_size too small for the hold (8 slots, the 4-frame total at 60p needs ~13): the hold
			// is cut to what the queue holds - a steady, shorter delay, never the overflow's drop cycle -
			// and "Fallbacks engaged: delay budget (queue_size ...)" says so.
			{
				g_harnessQueueCapacity = 8;
				g_harnessDelayBudgetMs = static_cast<int>(DelayBudget::BudgetForFrames(4, rateList, model));
				FramePlan framePlan;
				framePlan.rateNumerator = 60000;
				framePlan.rateDenominator = 1000;
				framePlan.step = [](int n) { FrameStep f; f.content = n; return f; };
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 6.0, true, "dejudder_strength: 0.25\n", false, &framePlan);
				// The measured delay counts from the frame's start: the transfer (one frame) + the hold.
				const double reachable = DelayBudget::HoldForCapacity(8, 1000.0 / 60.0) + 1000.0 / 60.0;
				const double median = Median(r.exitLatencyMs);
				Logger::WriteMessage(("== queue_size 8 @60: delay " + std::to_string(median) + " ms (reachable hold " +
					std::to_string(reachable) + " ms); " + r.fallbacksStatus + "\n").c_str());
				if (r.fallbacksStatus.find("queue_size") == std::string::npos)
					failures += "queue_size 8 @60: no visible queue_size note; ";
				if (median > 0.0 && (median < reachable - 2.0 * refreshMs || median > reachable + 2.0 * refreshMs + DelayBudget::kProcessingAllowanceMs))
					failures += "queue_size 8 @60: delay " + std::to_string(median) + " ms vs the reachable hold " + std::to_string(reachable) + " ms; ";
				// After the cut hold engaged (the start-up prefill before the display rate is known is
				// the frame-count queue): no overflow.
				bool cut = false, overflowAfter = false;
				for (const std::string& line : r.log)
				{
					if (line.find("raise queue_size") != std::string::npos) cut = true;
					else if (cut && line.find("Alpha queue hard overflow") != std::string::npos) overflowAfter = true;
				}
				// Reported, not failed: a 60.00x source on a 60 Hz display drifts, and with a queue this
				// tight the overflow drops the drift's frame before the cadence correction does.
				if (overflowAfter)
					Logger::WriteMessage("   queue_size 8 @60: an overflow after the hold was cut (drift at a tight queue_size)\n");
			}
			g_harnessQueueCapacity = 8;
			g_harnessDelayBudgetMs = 0;
			Assert::IsTrue(failures.empty(), std::wstring(failures.begin(), failures.end()).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(StreamFaultsKeepTheDejudderSafeAndRecovering)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(StreamFaultsKeepTheDejudderSafeAndRecovering)
		{
			const HarnessScope harnessScope;
			// Stream robustness and pulldown (owner 2026-10-14): each fault
			// class injected into a 23.976p de-judder run, plus the pulldown
			// cadences, through the real renderer. Hardware only.
			if (!RequireHardwareOrSkip("StreamFaultsKeepTheDejudderSafeAndRecovering")) return;
			const std::string dejudder = "dejudder_strength: 0.25\n";
			auto after = [](const RunResult& r, const std::string& marker, const std::string& text)
			{
				bool seen = false;
				for (const std::string& line : r.log)
				{
					if (line.find(marker) != std::string::npos) seen = true;
					else if (seen && line.find(text) != std::string::npos) return true;
				}
				return false;
			};
			auto report = [](const char* name, const RunResult& r)
			{
				Logger::WriteMessage((std::string("== ") + name + ": " + r.dejudderStatus).c_str());
				for (const std::string& line : r.log)
					if (line.find("missed") != std::string::npos || line.find("discontinuity") != std::string::npos ||
						line.find("motion invalidated") != std::string::npos || line.find("Pulldown") != std::string::npos ||
						line.find("De-judder") != std::string::npos || line.find("Interpolation") != std::string::npos)
						Logger::WriteMessage(("   " + line).c_str());
			};
			// Missed frames: two, then three, lost mid-stream. Counted (no rate
			// reset), the motion history forgotten, and the de-judder estimates again.
			{
				FramePlan plan;
				plan.step = [](int n) { FrameStep f; f.content = n; f.send = !(n == 60 || n == 61 || (n >= 90 && n <= 92)); return f; };
				const RunResult r = Run(VideoFrameEncoding::V210, "standard", 5.0, true, dejudder, false, &plan);
				report("missed frames", r);
				Assert::IsTrue(r.Logged("capture missed"), (L"missed: counted\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("capture timestamp discontinuity"), (L"missed: no rate reset\n" + r.Tail()).c_str());
				// The history is forgotten after the gap (the cause may read
				// "backlog flush" when an off-screen stall flushes the queue then).
				Assert::IsTrue(after(r, "capture missed", "motion invalidated"),(L"missed: history forgotten\n" + r.Tail()).c_str());
				Assert::IsTrue(after(r, "motion invalidated", "De-judder: estimating again"), (L"missed: recovers\n" + r.Tail()).c_str());
				Assert::IsTrue(r.presented);
			}
			// A duplicated picture (same content, on time): not a gap.
			{
				FramePlan plan;
				plan.step = [](int n) { FrameStep f; f.content = n == 50 ? 49 : n; return f; };
				const RunResult r = Run(VideoFrameEncoding::V210, "standard", 4.0, true, dejudder, false, &plan);
				report("duplicate", r);
				Assert::IsFalse(r.Logged("capture missed"), (L"duplicate: not a gap\n" + r.Tail()).c_str());
				// (An off-screen run may flush a backlog while shaders compile;
				// only a duplicate-caused invalidation would be wrong.)
				Assert::IsFalse(r.Logged("motion invalidated (missed frames") || r.Logged("motion invalidated (frame gap"),
					(L"duplicate: no invalidation from it\n" + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("De-judder: motion estimated"));
				Assert::IsTrue(r.presented);
			}
			// Timestamp jitter up to 3 ms: no gap, no rate reset.
			{
				FramePlan plan;
				plan.step = [](int n) { FrameStep f; f.content = n; f.timestampOffsetUs = -static_cast<int64_t>((n * 7919) % 3000); return f; };
				const RunResult r = Run(VideoFrameEncoding::V210, "standard", 4.0, true, dejudder, false, &plan);
				report("jitter", r);
				Assert::IsFalse(r.Logged("capture missed"), (L"jitter: not a gap\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("capture timestamp discontinuity"), (L"jitter: no rate reset\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("motion invalidated (missed frames") || r.Logged("motion invalidated (frame gap"),
					(L"jitter: no invalidation from it\n" + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("De-judder: motion estimated"));
			}
			// Clock drift: the source 0.1% fast (far beyond real ppm).
			{
				FramePlan plan;
				plan.paceScale = 0.999;
				plan.step = [](int n) { FrameStep f; f.content = n; return f; };
				const RunResult r = Run(VideoFrameEncoding::V210, "standard", 4.0, true, dejudder, false, &plan);
				report("drift", r);
				Assert::IsFalse(r.Logged("capture missed"), (L"drift: not a gap\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("motion invalidated (missed frames") || r.Logged("motion invalidated (frame gap"),
					(L"drift: no invalidation from it\n" + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("De-judder: motion estimated"));
			}
			// A mid-stream HDMI re-sync: the de-judder released, then back.
			{
				FramePlan plan;
				plan.resetAtSeconds = 2.0;
				plan.step = [](int n) { FrameStep f; f.content = n; return f; };
				const RunResult r = Run(VideoFrameEncoding::V210, "standard", 5.0, true, dejudder, false, &plan);
				report("resync", r);
				Assert::IsTrue(r.Logged("motion invalidated (resync"), (L"resync: released\n" + r.Tail()).c_str());
				Assert::IsTrue(after(r, "motion invalidated (resync", "De-judder: estimating again"), (L"resync: recovers\n" + r.Tail()).c_str());
				Assert::IsTrue(r.presented);
			}
			// Pulldown: 24p carried in 29.97 (one repeat in five), in 59.94 (2:3)
			// and 30p in 59.94 (2:2): locked, the repeats skipped, the de-judder
			// on the film frames.
			struct Cadence { const char* name; int rate; const char* pattern; const char* lockText; const char* cycleText; const char* extra; };
			const Cadence cadences[] = {
				{ "24p in 29.97", 30000, "NNNNR", "p film in 29.9", "(4 new of 5)", "dejudder_strength: 0.25\n" },
				{ "24p in 59.94", 60000, "NRNRR", "p film in 59.9", "(2 new of 5)", "dejudder_strength: 0.25\n" },
				{ "30p in 59.94", 60000, "NR", "p film in 59.9", "(1 new of 2)", "dejudder_strength: 0.25\ndejudder_strength_even: 0.5\ndejudder_even_rates: 30_and_29.97\n" } };
			for (const Cadence& c : cadences)
			{
				FramePlan plan;
				plan.rateNumerator = c.rate;
				const std::string pattern = c.pattern;
				plan.step = [pattern](int n)
				{
					// The film frame index: advances on each 'N' slot.
					FrameStep f;
					int film = 0;
					for (int i = 1; i <= n; ++i) film += pattern[i % pattern.size()] == 'N' ? 1 : 0;
					f.content = film;
					return f;
				};
				const RunResult on = Run(VideoFrameEncoding::V210, "standard", 5.0, false,
					std::string(c.extra) + "dejudder_pulldown: on\n", false, &plan);
				report(c.name, on);
				Assert::IsTrue(on.Logged(c.lockText) && on.Logged(c.cycleText), (std::wstring(L"pulldown locks: ") +
					std::wstring(c.name, c.name + std::strlen(c.name)) + L"\n" + on.Tail()).c_str());
				Assert::IsTrue(on.dejudderStatus.find("repeats skipped") != std::string::npos,
					(L"pulldown on the stats line\n" + on.Tail()).c_str());
				// vector_demand: the analysis estimates start before the lock, so the one-time "motion
				// estimated" line can precede it. After the lock (which invalidates the vectors) the
				// estimate restarts on the film frames, and the de-judder is active.
				Assert::IsTrue((after(on, "Pulldown: ", "De-judder: motion estimated") || after(on, "Pulldown: ", "De-judder: estimating again")) &&
					after(on, "Pulldown: ", "De-judder: active"),
					(L"the de-judder runs on the film frames\n" + on.Tail()).c_str());
				Assert::IsTrue(on.presented);
				// Off (the default): nothing is detected or skipped.
				const RunResult off = Run(VideoFrameEncoding::V210, "standard", 3.0, false, c.extra, false, &plan);
				Assert::IsFalse(off.Logged("Pulldown:"), (L"pulldown off by default\n" + off.Tail()).c_str());
			}
			// Film then video: the lock is lost and no new picture is skipped.
			{
				FramePlan plan;
				plan.rateNumerator = 30000;
				plan.step = [](int n)
				{
					FrameStep f;
					const int switchAt = 90;   // 3 s of 24-in-30, then 30p video
					int film = 0;
					for (int i = 1; i <= (n < switchAt ? n : switchAt); ++i) film += i % 5 != 4 ? 1 : 0;
					f.content = n < switchAt ? film : film + (n - switchAt) + 1;
					return f;
				};
				const RunResult r = Run(VideoFrameEncoding::V210, "standard", 5.0, false,
					dejudder + "dejudder_pulldown: on\n", false, &plan);
				report("film then video", r);
				Assert::IsTrue(r.Logged("(4 new of 5)"), (L"locks on the film\n" + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("Pulldown: lost"), (L"loses the lock on video\n" + r.Tail()).c_str());
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Stress4K60Rgb12EarlyUpload)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Stress4K60Rgb12EarlyUpload)
		{
			const HarnessScope harnessScope;
			// The maximum stress case (owner 2026-10-15): 3840x2160 12-bit RGB (R12B,
			// the largest capture frame, 37 MB) at 59.94 Hz through the renderer, with
			// early upload on and off. Checked: frames presented, no unpack failures;
			// reported: frames read early, no-free-slot counts, the most frames held
			// at once and the presentation stats (drops) of both runs. Whether the
			// whole chain holds 4K60 in real time is the RTX 3090's to show; the
			// laptop shows the upload pipeline under the heaviest load.
			if (!RequireHardwareOrSkip("Stress4K60Rgb12EarlyUpload")) return;
			g_harnessWidth = 3840;
			g_harnessHeight = 2160;
			for (const bool early : { true, false })
			{
				const RunResult r = Run(VideoFrameEncoding::R12B, "gpu", 6.0, false, early ? "capture_upload: early\n" : "");
				const std::wstring name = early ? L"4K60 R12B early" : L"4K60 R12B render upload";
				Logger::WriteMessage((std::string(early ? "[early] " : "[render] ") + "presentation: " + r.presentationStatus + "\n").c_str());
				for (const std::string& line : r.log)
					if (line.find("Early upload:") != std::string::npos || line.find("Capture raw route") != std::string::npos ||
						line.find("Native RGB ingest") != std::string::npos || line.find("VP_TEST_ADAPTER selects") != std::string::npos ||
						line.find("libplacebo initialized") != std::string::npos)
						Logger::WriteMessage(line.c_str());
				Assert::IsTrue(r.created, (name + L": renderer not created\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("GPU unpack failed"), (name + L": no unpack failure\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("Early upload: not available"), (name + L": the pool opened\n" + r.Tail()).c_str());
				Assert::IsTrue(r.presented, (name + L": frames presented\n" + r.Tail()).c_str());
			}
			g_harnessWidth = 1920;
			g_harnessHeight = 1080;
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SourceResolutionRebasesThroughTheRenderer)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SourceResolutionRebasesThroughTheRenderer)
		{
			const HarnessScope harnessScope;
			// Stage 12 step A (owner 2026-10-15): a 4K source set to 1080 is
			// re-based for libplacebo (the log names the sizes) and presents; any
			// height works (900); native (the default) never re-bases.
			if (!RequireHardwareOrSkip("SourceResolutionRebasesThroughTheRenderer")) return;
			const int savedW = g_harnessWidth, savedH = g_harnessHeight;
			g_harnessWidth = 3840;
			g_harnessHeight = 2160;
			struct Case { const char* extra; const char* expected; const wchar_t* name; };
			const Case cases[] = { Case{ "source_resolution: 1080\n", "Re-base: 3840x2160 -> 1920x1080", L"1080" },
				Case{ "source_resolution: 900\n", "Re-base: 3840x2160 -> 1600x900", L"900" },
				Case{ "source_resolution: 1080\ndejudder_strength: 0.25\n", "Re-base: 3840x2160 -> 1920x1080", L"1080 with the de-judder" },
				Case{ "source_resolution: 1080\ncapture_upload: early\n", "Re-base: 3840x2160 -> 1920x1080", L"1080 with the early upload" } };
			// Shader pre-warm (FX-RBT, coordinator 2026-11-08). The timed windows below are 2-4 s, shorter than a
			// COLD first frame (~4.8 s of shader compile) plus the re-base's own warm-up hold (~2.6 s cold), so the
			// test used to pass only on a warm harness shader cache. Before any timed window, each configuration
			// the test checks runs once, untimed and unasserted, through the same renderer set-up (same 4K source,
			// same extra text, film flag and target size, so the same re-base variant): each ends 3 s after its
			// re-base starts (so the first frames at the new size compiled too) or after 30 s, and the renderer's
			// release saves the harness shader cache the timed runs then load. Nothing in the timed part compiles.
			// The cold cost is not hidden: SourceResolutionRebaseColdCacheCost measures it.
			for (const Case& c : cases)
			{
				const bool film = std::string(c.extra).find("dejudder") != std::string::npos;
				const RunResult warm = Run(VideoFrameEncoding::V210, "gpu", 30.0, film, c.extra, false, nullptr,
					"Re-base: 3840x2160 ->", 3.0);
				Logger::WriteMessage((std::wstring(L"pre-warm ") + c.name + L": re-base seen after " +
					(warm.stopSeenSeconds >= 0.0 ? std::to_wstring(warm.stopSeenSeconds) + L" s" : std::wstring(L"never (30 s)")) + L"\n").c_str());
			}
			// The native (default, auto) and auto runs: the 4K path and the source monitor's shaders.
			Run(VideoFrameEncoding::V210, "gpu", 30.0, false, "source_resolution: auto\n", false, nullptr,
				"Source resolution look-ahead: watching", 3.0);
			for (const Case& c : cases)
			{
				const bool film = std::string(c.extra).find("dejudder") != std::string::npos;
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 4.0, film, c.extra);
				Assert::IsTrue(r.Logged(c.expected), (std::wstring(c.name) + L": re-based\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("Re-base failed"), (std::wstring(c.name) + L": no failure\n" + r.Tail()).c_str());
				Assert::IsTrue(r.presented, (std::wstring(c.name) + L": frames presented\n" + r.Tail()).c_str());
			}
			{
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 2.0);
				Assert::IsFalse(r.Logged("Re-base: 3840x2160"), (L"native: never re-based\n" + r.Tail()).c_str());
				Assert::IsTrue(r.presented, (L"native: frames presented\n" + r.Tail()).c_str());
				// Step B reads every source (the crash-state line).
				Logger::WriteMessage(("native: " + r.sourceStatus + "\n").c_str());
				Assert::IsTrue(r.sourceStatus.find("Source resolution:") == 0, (L"native: status line\n" + r.Tail()).c_str());
				// The default is auto (owner 2026-10-16: the Picture slider's Standard); the 4K
				// harness picture stays native under it.
				Assert::IsTrue(r.sourceStatus.find("source_resolution auto") != std::string::npos, (L"default: auto\n" + r.Tail()).c_str());
			}
			{
				// Auto through the renderer (owner 2026-10-15): the harness picture
				// is generated at 4K, so auto reads it and stays native within a
				// short run (it needs several shots and a minute before acting).
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 4.0, false, "source_resolution: auto\n");
				Logger::WriteMessage(("auto: " + r.sourceStatus + "\n").c_str());
				Assert::IsTrue(r.presented, (L"auto: frames presented\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("Source resolution: the tile") || r.Logged("Source resolution: cannot") ||
					r.Logged("Source resolution: the readback"), (L"auto: no GPU failure\n" + r.Tail()).c_str());
				Assert::IsTrue(r.sourceStatus.find("source_resolution auto") != std::string::npos, (L"auto: status line\n" + r.Tail()).c_str());
				Assert::IsTrue(r.sourceStatus.find("not read") == std::string::npos, (L"auto: the source is read\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("Re-base: 3840x2160"), (L"auto: not re-based within a short run\n" + r.Tail()).c_str());
				// Look-ahead verification (owner 2026-10-16): the queued frames reach the monitor.
				Assert::IsTrue(r.Logged("Source resolution look-ahead: watching"), (L"auto: the frames ahead are watched\n" + r.Tail()).c_str());
			}
			g_harnessWidth = savedW;
			g_harnessHeight = savedH;
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SourceResolutionRebaseColdCacheCost)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SourceResolutionRebaseColdCacheCost)
		{
			const HarnessScope harnessScope;
			// FX-RBT measurement row (coordinator 2026-11-08): the COLD-cache cost of a source_resolution re-base,
			// kept visible now that SourceResolutionRebasesThroughTheRenderer pre-warms. A private, empty harness
			// shader cache (deleted afterwards; the shared cache is untouched) runs one 4K -> 1080 re-base and
			// reports the first frame's render time (the cold shader compile), the re-base's own warm-up hold, the
			// time until "Re-base: 3840x2160 -> 1920x1080" was logged and the wall time of the whole run. Expected
			// on the laptop (RTX 3050 Ti): ~4.8 s + ~2.6 s, about 7.4 s until re-based. It reports; it does not
			// gate on those numbers. Asserted: sanity only. The re-base happens, does not fail and frames present,
			// within kColdRebaseBoundSeconds (30 s, about four times the expected total; beyond it the background
			// shader warm-up is stuck, not slow).
			if (!RequireHardwareOrSkip("SourceResolutionRebaseColdCacheCost")) return;
			const double kColdRebaseBoundSeconds = 30.0;
			g_harnessWidth = 3840;
			g_harnessHeight = 2160;
			const std::string coldName = "vp-harness-shader-cache-cold-" + std::to_string(GetCurrentProcessId());
			const std::string coldFolder = Here() + coldName;
			struct ColdFolder
			{
				std::string path;
				explicit ColdFolder(const std::string& p) : path(p) { RemoveFolderTree(path); }
				~ColdFolder() { RemoveFolderTree(path); }
			} cold(coldFolder);
			g_harnessShaderCacheName = coldName;
			const auto wallStart = std::chrono::steady_clock::now();
			const RunResult r = Run(VideoFrameEncoding::V210, "gpu", kColdRebaseBoundSeconds, false, "source_resolution: 1080\n", false, nullptr,
				"Re-base: 3840x2160 -> 1920x1080", 1.0);
			const double wallSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - wallStart).count();
			// The number after `key` in the first log line containing `anchor` and `key`; -1 when absent.
			auto numberAfter = [&](const char* anchor, const char* key) {
				for (const std::string& line : r.log)
				{
					const size_t at = line.find(key);
					if (line.find(anchor) != std::string::npos && at != std::string::npos)
						return std::atof(line.c_str() + at + std::strlen(key));
				}
				return -1.0;
			};
			const double firstFrameMs = numberAfter("Alpha presentation telemetry:", " render_ms=");
			const double holdMs = numberAfter("VP re-base background warm-up:", "elapsed_ms=");
			Logger::WriteMessage(("COLD-CACHE RE-BASE COST (4K -> 1080, empty shader cache): first frame render " +
				std::to_string(firstFrameMs) + " ms (cold shader compile), re-base warm-up hold " + std::to_string(holdMs) +
				" ms, re-based " + std::to_string(r.stopSeenSeconds) + " s after the first frame was sent, run wall time " +
				std::to_string(wallSeconds) + " s (expected ~4.8 s + ~2.6 s; sanity bound " + std::to_string(kColdRebaseBoundSeconds) +
				" s; -1 = not logged)\n").c_str());
			for (const std::string& line : r.log)
				if (line.find("Re-base shader warm-up ready") != std::string::npos || line.find("persistent shader cache") != std::string::npos)
					Logger::WriteMessage((line + "\n").c_str());
			Assert::IsTrue(r.created, L"cold: renderer created");
			Assert::IsFalse(r.Logged("Re-base failed"), (L"cold: no re-base failure\n" + r.Tail()).c_str());
			Assert::IsTrue(r.stopSeenSeconds >= 0.0 && r.stopSeenSeconds < kColdRebaseBoundSeconds,
				(L"cold: re-based within the sanity bound\n" + r.Tail()).c_str());
			Assert::IsTrue(r.presented, (L"cold: frames presented\n" + r.Tail()).c_str());
		}

		// CC-10: the 6 pure-CPU DLL-export settings tests moved to src/VP-V/tests/RendererHarnessSettingsCpuTests.cpp
		// so they run in the default Cpu lane without Cpu exemptions.

		// For the lead's lead (never run by the plumbing agent): the source-resolution monitor reads the
		// original frame, so its reading is the same with both stages on and off. The same still 4K
		// picture, source_resolution auto (the monitor reads it every run), once with both stages off and
		// once with both on: the status line (effective size, bitrate quality, bits) is identical, the
		// stages ran in the second (logged) and not in the first, and neither failed.
		BEGIN_TEST_METHOD_ATTRIBUTE(DetailRestoreGpuSourceMonitorUnchanged)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DetailRestoreGpuSourceMonitorUnchanged)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("DetailRestoreGpuSourceMonitorUnchanged")) return;
			const int savedW = g_harnessWidth, savedH = g_harnessHeight;
			g_harnessWidth = 3840;
			g_harnessHeight = 2160;
			FramePlan plan;
			plan.step = [](int) { return FrameStep{ true, 0, 0 }; };   // one still picture
			const std::string common = "source_resolution: auto\n[vprenderer.Default]\ndithering: off\ndeband: off\n";
			const std::string stagesOn = "detail_pulse_stabilise: on\ntexture_restore: statistical\n" + common;
			// Gate r3 (2026-10-18): the first renderer with the stages on compiles their 4K
			// shaders (measured: with a cold cache nothing is presented in the 4 s window); one
			// warm-up run fills the harness shader cache, so the two runs compared see warm shaders.
			Run(VideoFrameEncoding::V210, "gpu", 4.0, false, stagesOn, false, &plan);
			// The tiles the monitor read, as a digest per readback (VP_TEST_SOURCE_MONITOR_DIGEST):
			// the still picture gives the same tiles in every readback of both runs.
			SetEnvironmentVariableW(L"VP_TEST_SOURCE_MONITOR_DIGEST", L"1");
			const RunResult off = Run(VideoFrameEncoding::V210, "gpu", 4.0, false,
				"detail_pulse_stabilise: off\ntexture_restore: off\n" + common, false, &plan);
			const RunResult on = Run(VideoFrameEncoding::V210, "gpu", 4.0, false, stagesOn, false, &plan);
			SetEnvironmentVariableW(L"VP_TEST_SOURCE_MONITOR_DIGEST", nullptr);
			Logger::WriteMessage(("off: " + off.sourceStatus + "\non:  " + on.sourceStatus + "\n").c_str());
			Assert::IsTrue(off.presented, (L"frames presented (off)\n" + off.Tail()).c_str());
			Assert::IsTrue(on.presented, (L"frames presented (on)\n" + on.Tail()).c_str());
			auto digests = [](const RunResult& r)
			{
				std::set<std::string> found;
				for (const std::string& line : r.log)
				{
					const size_t at = line.find("Source resolution input digest: ");
					if (at != std::string::npos) found.insert(line.substr(at));
				}
				return found;
			};
			const std::set<std::string> offDigests = digests(off), onDigests = digests(on);
			for (const std::string& d : offDigests) Logger::WriteMessage(("off " + d + "\n").c_str());
			for (const std::string& d : onDigests) Logger::WriteMessage(("on  " + d + "\n").c_str());
			Assert::IsTrue(offDigests.size() == 1 && onDigests == offDigests,
				L"the source-resolution monitor's input is bit-identical with the stages on (one digest in both runs)");
			Assert::IsFalse(off.Logged("Detail pulse stabilise: on") || off.Logged("Texture restore: statistical"), (L"off: the stages are not called\n" + off.Tail()).c_str());
			Assert::IsTrue(on.Logged("Detail pulse stabilise: on") && on.Logged("Texture restore: statistical"), (L"on: the stages are set up\n" + on.Tail()).c_str());
			Assert::IsFalse(on.Logged("Detail pulse stabilise failed") || on.Logged("Texture restore failed"), (L"on: no failure\n" + on.Tail()).c_str());
			Assert::IsTrue(off.sourceStatus.find("Source resolution:") == 0, L"the monitor read the source (off)");
			// WAIVER-DRSM-01 (fix-B, lead 19): the READING is compared (effective size, bitrate quality, bits, the auto state, the
			// notes, the frame-bound mode and its D), exactly as before. Since FX-DV (bd3508448, 2026-11-14, after this test) the
			// status line also carries the frame-bound lane's timing-loss counters ("held, dropped, stale, jobs dropped, copies
			// skipped, waits missed, clock steps back" and "analyses were lost to timing"), which count how late the worker's
			// results arrived (source_analysis/README.md "Frame-bound mode": GPU and thread timing, shown, never hidden); they are
			// not the monitor's reading, and the stages' extra GPU work legitimately moves them (C4 rch06 and rchB04: waits missed
			// 1 off, 2 on, identical readings and identical input digests). Only that counter span is left out of the comparison;
			// both full lines stay in the log above.
			auto readingOf = [](std::string s) {
				auto stripClause = [&](const char* prefix) {
					size_t p = s.find(prefix);
					while (p != std::string::npos)
					{
						const size_t next = s.find(';', p + 1);
						s.erase(p, next == std::string::npos ? s.size() - p : next - p);
						p = s.find(prefix);
					}
				};
				stripClause("; U7 scene fallback");
				stripClause("; P4 stats fallback");
				stripClause("; last wait miss:");
				const std::string head = "; frame-bound D=", tail = "clock steps back ";
				const size_t at = s.find(head);
				if (at == std::string::npos) return s;
				const size_t colon = s.find(':', at + head.size());
				const size_t clock = s.find(tail, at);
				if (colon == std::string::npos || clock == std::string::npos) return s;
				size_t end = clock + tail.size();
				while (end < s.size() && std::isdigit(static_cast<unsigned char>(s[end]))) ++end;
				s.erase(colon, end - colon);   // keeps "; frame-bound D=<n>"
				const std::string lost = " (analyses were lost to timing: this run is not reproducible)";
				const size_t l = s.find(lost);
				if (l != std::string::npos) s.erase(l, lost.size());
				return s;
			};
			Assert::AreEqual(readingOf(off.sourceStatus), readingOf(on.sourceStatus), L"the source-resolution monitor's reading is identical with the stages on");
			g_harnessWidth = savedW;
			g_harnessHeight = savedH;
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(NativeAndNewSettingsOffArePixelIdentical)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NativeAndNewSettingsOffArePixelIdentical)
		{
			const HarnessScope harnessScope;
			// Stage 12 (owner 2026-10-16): the exact output codes (VP-0133's
			// raw_r10_sha256 of the presented frame) of a still picture with no
			// Stage 12 keys, with source_resolution native, with auto (a short
			// run stays native) and with every new setting off are identical; a
			// 1080 re-base differs (the check can see a change).
			if (!RequireHardwareOrSkip("NativeAndNewSettingsOffArePixelIdentical")) return;
			// TD-37: Isolated shader cache + pre-warm for 1080 rebase + retryRefusedCapture to eliminate cold-cache flakes.
			ScopedTempDir cacheDir("vp-native-identical-cache");
			CreateDirectoryA((cacheDir.path + "\\vprenderer").c_str(), nullptr);
			ScopedEnvVar cacheEnv("VP_TEST_SHADER_CACHE_DIR", cacheDir.path);
			const int savedW = g_harnessWidth, savedH = g_harnessHeight;
			g_harnessWidth = 3840;
			g_harnessHeight = 2160;
			FramePlan plan;
			plan.captureAtSeconds = 2.5;
			plan.retryRefusedCapture = true;
			plan.step = [](int) { return FrameStep{ true, 0, 0 }; };   // one still picture
			RunResult lastRun;
			auto hashOf = [&](const char* extra, const wchar_t* name) {
				// Dithering off in the rendering profile: VP's dither is temporal (its noise changes every
				// frame, so captures of different frames differ by design). A [vprenderer] / [display]
				// section would switch the file to the display-level layout and the input profile with the
				// settings under test would not apply (measured).
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 3.5, false, std::string(extra) + "[vprenderer.Default]\ndithering: off\ndeband: off\n", false, &plan);
				lastRun = r;
				if (r.captureMetadata.empty())
					for (const std::string& line : r.log)
						if (line.find("apture") != std::string::npos && line.find("capture_") == std::string::npos)
							Logger::WriteMessage(("  " + line + "\n").c_str());
				Assert::IsFalse(r.captureMetadata.empty(), (std::wstring(name) + L": capture written\n" + r.Tail()).c_str());
				std::ifstream in(std::wstring(r.captureMetadata.begin(), r.captureMetadata.end()));
				std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
				const size_t k = text.find("\"raw_r10_sha256\": \"");
				Assert::IsTrue(k != std::string::npos, (std::wstring(name) + L": hash in the sidecar").c_str());
				const std::string hash = text.substr(k + 19, 64);
				Logger::WriteMessage((std::string(name, name + wcslen(name)) + ": " + hash + "\n").c_str());
				return hash;
			};
			{
				FramePlan warmPlan = plan;
				warmPlan.captureAtSeconds = -1.0;
				(void)Run(VideoFrameEncoding::V210, "gpu", 30.0, false,
					"source_resolution: 1080\n[vprenderer.Default]\ndithering: off\ndeband: off\n",
					false, &warmPlan, "Re-base: factor", 3.0);
			}
			const std::string base = hashOf("", L"default");
			const std::string again = hashOf("", L"default again");
			Assert::AreEqual(base, hashOf("", L"default third"), L"and a third time");
			Assert::AreEqual(base, again, L"the capture is deterministic (same settings, same codes)");
			Assert::AreEqual(base, hashOf("source_resolution: native\n", L"native"), L"native: identical");
			Assert::AreEqual(base, hashOf("source_resolution: auto\n", L"auto (short run)"), L"auto before it acts: identical");
			Assert::AreEqual(base, hashOf("deband_vp: off\nlow_bitrate_handling: off\ncnn_residual_stabilise: off\n"
				"ssim_residual_stabilise: off\nssim_bitrate_aware: off\n", L"new settings off"), L"every new setting off: identical");
			const std::string rebased1080 = hashOf("source_resolution: 1080\n", L"re-based 1080");
			Assert::IsTrue(lastRun.Logged("Re-base: factor"), (L"TD-37: 1080 rebase did not engage before capture\n" + lastRun.Tail()).c_str());
			Assert::AreNotEqual(base, rebased1080, L"a re-base changes the codes (the check sees changes)");
			g_harnessWidth = savedW;
			g_harnessHeight = savedH;
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ResyncShadowIsPixelIdentical)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ResyncShadowIsPixelIdentical)
		{
			const HarnessScope harnessScope;
			// R1 (resync_event): the shadow only observes. The exact output codes (raw_r10_sha256) of a
			// still picture are identical with no key, resync_event off and resync_event shadow; the
			// shadow run logs the start FULL event ("Resync (shadow): FULL at seq"), the others do not.
			if (!RequireHardwareOrSkip("ResyncShadowIsPixelIdentical")) return;
			const int savedW = g_harnessWidth, savedH = g_harnessHeight;
			g_harnessWidth = 3840;
			g_harnessHeight = 2160;
			FramePlan plan;
			plan.captureAtSeconds = 2.5;
			plan.step = [](int) { return FrameStep{ true, 0, 0 }; };   // one still picture
			bool fullLogged = false;
			auto hashOf = [&](const char* extra, const wchar_t* name) {
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 3.5, false, std::string(extra) + "[vprenderer.Default]\ndithering: off\ndeband: off\n", false, &plan);
				fullLogged = r.Logged("Resync (shadow): FULL at seq");
				Assert::IsFalse(r.captureMetadata.empty(), (std::wstring(name) + L": capture written\n" + r.Tail()).c_str());
				std::ifstream in(std::wstring(r.captureMetadata.begin(), r.captureMetadata.end()));
				std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
				const size_t k = text.find("\"raw_r10_sha256\": \"");
				Assert::IsTrue(k != std::string::npos, (std::wstring(name) + L": hash in the sidecar").c_str());
				const std::string hash = text.substr(k + 19, 64);
				Logger::WriteMessage((std::string(name, name + wcslen(name)) + ": " + hash + "\n").c_str());
				return hash;
			};
			const std::string base = hashOf("", L"no key");
			Assert::IsFalse(fullLogged, L"no key: no shadow event is logged");
			Assert::AreEqual(base, hashOf("[vpv]\nresync_event: off\n", L"resync_event off"), L"off: identical");
			Assert::IsFalse(fullLogged, L"off: no shadow event is logged");
			Assert::AreEqual(base, hashOf("[vpv]\nresync_event: shadow\n", L"resync_event shadow"), L"shadow: identical pixels");
			Assert::IsTrue(fullLogged, L"shadow: the start FULL event is logged");
			g_harnessWidth = savedW;
			g_harnessHeight = savedH;
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ResyncOnStillAndRebaseAxes)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ResyncOnStillAndRebaseAxes)
		{
			const HarnessScope harnessScope;
			// R3 / L1 / R4a (resync_event on). On a still picture the readers act only at the start FULL
			// (nothing to reset yet, libplacebo's flush has no history), so the exact output codes equal
			// off; the on run logs "Resync (on): FULL at seq". The Original pathway ignores on. With a
			// fixed per-axis re-base (no fade), on equals off for H-only, V-only, both and anamorphic, and
			// logs exactly the axes whose stamp moved at the first frame.
			if (!RequireHardwareOrSkip("ResyncOnStillAndRebaseAxes")) return;
			const int savedW = g_harnessWidth, savedH = g_harnessHeight;
			g_harnessWidth = 3840;
			g_harnessHeight = 2160;
			FramePlan plan;
			plan.captureAtSeconds = 2.5;
			plan.step = [](int) { return FrameStep{ true, 0, 0 }; };   // one still picture
			RunResult last;
			auto hashOf = [&](const std::string& extra, const wchar_t* name, const std::string& defaults = std::string()) {
				last = Run(VideoFrameEncoding::V210, "gpu", 3.5, false, extra + "[vprenderer.Default]\ndithering: off\ndeband: off\n" + defaults, false, &plan);
				Assert::IsFalse(last.captureMetadata.empty(), (std::wstring(name) + L": capture written\n" + last.Tail()).c_str());
				std::ifstream in(std::wstring(last.captureMetadata.begin(), last.captureMetadata.end()));
				std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
				const size_t k = text.find("\"raw_r10_sha256\": \"");
				Assert::IsTrue(k != std::string::npos, (std::wstring(name) + L": hash in the sidecar").c_str());
				const std::string hash = text.substr(k + 19, 64);
				Logger::WriteMessage((std::string(name, name + wcslen(name)) + ": " + hash + "\n").c_str());
				return hash;
			};
			const std::string off = hashOf("[vpv]\nresync_event: off\n", L"off");
			Assert::IsFalse(last.Logged("Resync (on)"), L"off: nothing from the readers");
			Assert::AreEqual(off, hashOf("[vpv]\nresync_event: on\n", L"on"), L"on: a still picture is identical");
			Assert::IsTrue(last.Logged("Resync (on): FULL at seq"), L"on: the start FULL is logged");
			const std::string original = hashOf("[vpv]\npipeline_original_pathway: on\n", L"original");
			Assert::AreEqual(original, hashOf("[vpv]\npipeline_original_pathway: on\nresync_event: on\n", L"original + on"),
				L"the Original pathway ignores resync_event");
			Assert::IsFalse(last.Logged("Resync (on)"), L"Original: no reader acts");
			struct Axis { const char* setting; const char* logged; const wchar_t* name; };
			const Axis axes[] = {
				{ "1920x2160", "Resync (on): re-base H stamp", L"H only" },
				{ "3840x1080", "Resync (on): re-base V stamp", L"V only" },
				{ "1920x1080", "Resync (on): re-base H+V stamp", L"both" },
				{ "1440x1080", "Resync (on): re-base H+V stamp", L"anamorphic" },
			};
			// WAIVER-RSAX-01 (fix-B, lead 19): the re-base warm-up (FX-RB, scaling/rebase/RebaseWarmup.h) holds a re-base to a NEW
			// plane size on the native path until its shaders are compiled, visibly ("Re-base pending shader warm-up"). The capture
			// is at a fixed 2.5 s, so a cold variant made the first (off) run capture the HELD native frame (its hash = the native
			// still's) and the second (on) run, on the cache the first filled, the re-based one: two different pictures compared.
			// As SourceResolutionRebasesThroughTheRenderer's FX-RBT pre-warm: each axis variant runs once first, untimed and
			// unasserted, until 3 s after its re-base starts (the harness shader cache is then warm); and every compared capture
			// must now follow the re-base's start in its run's log, so a capture of a held (native) frame fails instead of
			// passing or failing by timing. The off == on comparison is unchanged.
			FramePlan warmPlan = plan;
			warmPlan.captureAtSeconds = -1.0;   // the pre-warm takes no capture
			auto rebasedBeforeCapture = [](const RunResult& r, const std::string& rebased) {
				size_t rebaseAt = std::string::npos, captureAt = std::string::npos;
				for (size_t i = 0; i < r.log.size(); ++i)
				{
					if (rebaseAt == std::string::npos && r.log[i].find(rebased) != std::string::npos) rebaseAt = i;
					if (captureAt == std::string::npos && r.log[i].find("Rendered-output capture complete") != std::string::npos) captureAt = i;
				}
				return rebaseAt != std::string::npos && captureAt != std::string::npos && rebaseAt < captureAt;
			};
			for (const Axis& a : axes)
			{
				const std::string key = std::string("source_resolution: ") + a.setting + "\n";
				const std::string rebased = std::string("Re-base: 3840x2160 -> ") + a.setting + " ";
				const RunResult warm = Run(VideoFrameEncoding::V210, "gpu", 30.0, false,
					"[vpv]\nresync_event: off\n[vprenderer.Default]\ndithering: off\ndeband: off\n" + key, false, &warmPlan, rebased, 3.0);
				Logger::WriteMessage((std::wstring(L"pre-warm ") + a.name + L": re-base seen after " +
					(warm.stopSeenSeconds >= 0.0 ? std::to_wstring(warm.stopSeenSeconds) + L" s" : std::wstring(L"never (30 s)")) + L"\n").c_str());
				const std::string baseHash = hashOf("[vpv]\nresync_event: off\n", a.name, key);
				Assert::IsTrue(rebasedBeforeCapture(last, rebased),
					(std::wstring(a.name) + L": off: the capture follows the re-base's start (not a held native frame)\n" + last.Tail()).c_str());
				Assert::AreEqual(baseHash, hashOf("[vpv]\nresync_event: on\n", a.name, key),
					(std::wstring(a.name) + L": a fixed re-base is identical with on").c_str());
				Assert::IsTrue(rebasedBeforeCapture(last, rebased),
					(std::wstring(a.name) + L": on: the capture follows the re-base's start (not a held native frame)\n" + last.Tail()).c_str());
				Assert::IsTrue(last.Logged(a.logged), (std::wstring(a.name) + L": the moved axes are stamped\n" + last.Tail()).c_str());
			}
			g_harnessWidth = savedW;
			g_harnessHeight = savedH;
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(EfficiencyFixesArePixelIdentical)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EfficiencyFixesArePixelIdentical)
		{
			const HarnessScope harnessScope;
			// Efficiency round 2026-10-18 (efficiency_fixes): with the de-judder estimating (24p film),
			// the frame shown takes the planes uploaded for it as the next frame (UploadReuse.h). The
			// presented codes (VP-0133's raw_r10_sha256) are identical with the fix on and off, on the
			// default route (capture_path gpu: raw V210 + GPU unpack) and the CPU route (standard: P210),
			// and the reuse really engages (logged) only with the fix on. The picture changes every 2 s
			// (48 frames) and the capture is taken mid-segment (3 s), so every frame around it is the
			// same picture (dithering off): a reuse showing stale or wrong planes would differ from off.
			if (!RequireHardwareOrSkip("EfficiencyFixesArePixelIdentical")) return;
			FramePlan plan;
			plan.captureAtSeconds = 3.0;
			plan.step = [](int n) { return FrameStep{ true, n / 48, 0 }; };
			struct Outcome { std::string hash; bool reused = false; bool estimated = false; std::string missed; };
			auto run = [&](const char* capturePath, bool fixes, const wchar_t* name) {
				// Gate r3 (2026-10-18, on the GeForce): with dejudder_strength 1.0 the capture landed on a
				// main present or on a de-judder extra (the warped rendered picture) depending on timing,
				// so the same still picture gave one of two codes in either mode (off and on swapped them
				// run to run). The occlusion mask alone keeps the estimate on film (B uploaded, the reuse
				// path exercised) without extras: every present is a main one.
				// W2-C1 C1-4 (3472fd439, VectorDemand.h: "the occlusion mask alone, with no starter running, is a refused start";
				// DejudderPolicy::Decide reads occlusionMaskServed): the mask alone no longer runs the estimate, so the estimate
				// gets the de-judder's standing demand (dejudder_strength 0.25, as T-TH-SM-01 9056bddea did). Gate r3's concern:
				// the run is off screen (onScreen false: never fullscreen), where the extras hold for want of display timing
				// ("timing not known: display rate"), and render_ahead is pinned off (no open-loop extras), so every present is
				// a main one. If a machine does present extras off screen (r3 saw it at strength 1.0), the identity assertion below shows it.
				const std::string extra = std::string("dejudder_strength: 0.25\nocclusion_mask: on\nrender_ahead: off\nefficiency_fixes: ") + (fixes ? "on" : "off") +
					"\n[vprenderer.Default]\ndithering: off\ndeband: off\n";
				const RunResult r = Run(VideoFrameEncoding::V210, capturePath, 4.5, true, extra, false, &plan);
				Assert::IsFalse(r.captureMetadata.empty(), (std::wstring(name) + L": capture written\n" + r.Tail()).c_str());
				std::ifstream in(std::wstring(r.captureMetadata.begin(), r.captureMetadata.end()));
				std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
				const size_t k = text.find("\"raw_r10_sha256\": \"");
				Assert::IsTrue(k != std::string::npos, (std::wstring(name) + L": hash in the sidecar").c_str());
				Outcome o;
				o.hash = text.substr(k + 19, 64);
				o.reused = r.Logged("Efficiency: the frame shown took the planes uploaded for the motion estimate");
				o.estimated = r.Logged("De-judder: motion estimated");
				for (const std::string& line : r.log)
					if (line.find("Efficiency: the next frame's planes not reused") != std::string::npos)
						o.missed += line + "\n";
				Logger::WriteMessage((std::string(name, name + wcslen(name)) + ": " + o.hash + (o.reused ? " (reused)" : "") +
					(o.estimated ? " (estimated)" : "") + "\n" + o.missed).c_str());
				return o;
			};
			for (const char* capturePath : { "gpu", "standard" })
			{
				const std::wstring route = capturePath[0] == 'g' ? L"gpu route" : L"CPU route";
				const Outcome off = run(capturePath, false, (route + L", efficiency_fixes off").c_str());
				const Outcome on = run(capturePath, true, (route + L", efficiency_fixes on").c_str());
				Assert::IsTrue(off.estimated && on.estimated, (route + L": the de-judder estimated (the next frame was uploaded)").c_str());
				Assert::IsFalse(off.reused, (route + L": off never reuses").c_str());
				Assert::IsTrue(on.reused, (route + L": on reuses the next frame's planes").c_str());
				Assert::AreEqual(off.hash, on.hash, (route + L": identical presented codes").c_str());
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(OneAxisRebaseKeepsTheAspectRatio)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OneAxisRebaseKeepsTheAspectRatio)
		{
			const HarnessScope harnessScope;
			// Owner 2026-10-16 ("and that the aspect ratio doesn't change"): a re-base of the
			// height alone (3840x1080: a source upscaled vertically) and a uniform one leave
			// the picture's geometry where it is - the strong edges across and down land
			// at the same output positions as without a re-base.
			if (!RequireHardwareOrSkip("OneAxisRebaseKeepsTheAspectRatio")) return;
			// TD-37: Isolated per-test shader cache via g_harnessShaderCacheName + pre-warm + retryRefusedCapture.
			ScopedHarnessShaderCache shaderCache("vp-one-axis-cache");
			const int savedW = g_harnessWidth, savedH = g_harnessHeight;
			g_harnessWidth = 3840;
			g_harnessHeight = 2160;
			FramePlan plan;
			plan.captureAtSeconds = 2.5;
			plan.retryRefusedCapture = true;
			plan.step = [](int) { return FrameStep{ true, 0, 0 }; };
			// The capture's PNG (16-bit, R10 code << 6): the green channel as codes.
			auto load = [](const std::string& json, int& w, int& h) {
				return LoadCaptureGreenR10(json, w, h);
			};
			auto rebasedBeforeCapture = [](const RunResult& r) {
				size_t rebaseAt = std::string::npos, captureAt = std::string::npos;
				for (size_t i = 0; i < r.log.size(); ++i)
				{
					if (rebaseAt == std::string::npos && r.log[i].find("Re-base: factor") != std::string::npos) rebaseAt = i;
					if (captureAt == std::string::npos && r.log[i].find("Rendered-output capture complete") != std::string::npos) captureAt = i;
				}
				return rebaseAt != std::string::npos && captureAt != std::string::npos && rebaseAt < captureAt;
			};
			auto capture = [&](const char* extra, bool expectRebase, int& w, int& h) {
				if (expectRebase)
				{
					FramePlan warmPlan = plan;
					warmPlan.captureAtSeconds = -1.0;
					(void)Run(VideoFrameEncoding::V210, "gpu", 30.0, false,
						std::string(extra) + "[vprenderer.Default]\ndithering: off\ndeband: off\n",
						false, &warmPlan, "Re-base: factor", 3.0);
				}
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 3.5, false, std::string(extra) + "[vprenderer.Default]\ndithering: off\ndeband: off\n", false, &plan);
				Assert::IsFalse(r.captureMetadata.empty(), (L"capture written\n" + r.Tail()).c_str());
				for (const std::string& line : r.log)
					if (line.find("Re-base:") != std::string::npos) Logger::WriteMessage(("  " + line + "\n").c_str());
				if (expectRebase)
					Assert::IsTrue(rebasedBeforeCapture(r), (L"TD-37: Re-base: factor must be logged before capture (no held native frame)\n" + r.Tail()).c_str());
				return load(r.captureMetadata, w, h);
			};
			// The harness pattern is periodic (bars every 32 source pixels, a 64-row ramp), so its
			// edges all have the same height: ranking "the strongest edges" picks an arbitrary
			// subset decided by sub-code differences, and a different subset in each capture reads
			// as a move of a whole bar (the false "26 px" of 2026-10-17, with the pictures
			// identical to 0.00 px). Instead: (1) the local shift, per quarter of the profile, by
			// normalised correlation at sub-pixel steps within +-3 px (under half the output period,
			// so never a whole-period alias) - a moved or stretched picture moves the quarters;
			// (2) the profile's period (first autocorrelation peak, sub-pixel) - the scale on that
			// axis, so a changed aspect ratio changes it directly.
			auto correlation = [](const std::vector<double>& p0, const std::vector<double>& p1, int lo, int hi, double s) {
				double sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0;
				int n = 0;
				for (int i = lo; i < hi; ++i)
				{
					const double x = i + s;
					const int i0 = static_cast<int>(std::floor(x));
					if (i0 < 0 || i0 + 1 >= static_cast<int>(p1.size())) continue;
					const double f = x - i0, a = p0[static_cast<size_t>(i)], b = p1[static_cast<size_t>(i0)] * (1.0 - f) + p1[static_cast<size_t>(i0) + 1] * f;
					sa += a; sb += b; saa += a * a; sbb += b * b; sab += a * b; ++n;
				}
				if (n < 2) return -1.0;
				const double va = saa - sa * sa / n, vb = sbb - sb * sb / n;
				return (va > 1e-12 && vb > 1e-12) ? (sab - sa * sb / n) / std::sqrt(va * vb) : -1.0;
			};
			// The worst local shift (px) and the lowest best correlation over four windows.
			auto localShifts = [&](const std::vector<double>& ref, const std::vector<double>& got, double& worstShift, double& lowestCorr) {
				worstShift = 0.0;
				lowestCorr = 1.0;
				const int n = static_cast<int>(ref.size()), lo = 16, hi = n - 16, span = (hi - lo) / 4;
				for (int k = 0; k < 4; ++k)
				{
					double bestC = -2.0, bestS = 0.0;
					for (int t = -60; t <= 60; ++t)
					{
						const double c = correlation(ref, got, lo + k * span, lo + (k + 1) * span, t * 0.05);
						if (c > bestC) { bestC = c; bestS = t * 0.05; }
					}
					worstShift = (std::max)(worstShift, std::fabs(bestS));
					lowestCorr = (std::min)(lowestCorr, bestC);
				}
			};
			// The period (px): the first autocorrelation peak above 0.5 after it has gone negative,
			// refined by a parabola; 0 when the profile is not periodic.
			auto period = [&](const std::vector<double>& p) {
				const int n = static_cast<int>(p.size());
				std::vector<double> ac(static_cast<size_t>(n / 3) + 2, 0.0);
				for (int lag = 1; lag < static_cast<int>(ac.size()); ++lag) ac[static_cast<size_t>(lag)] = correlation(p, p, 0, n - lag, lag);
				bool wentNegative = false;
				for (int lag = 2; lag + 1 < static_cast<int>(ac.size()); ++lag)
				{
					const double a = ac[static_cast<size_t>(lag) - 1], b = ac[static_cast<size_t>(lag)], c = ac[static_cast<size_t>(lag) + 1];
					wentNegative = wentNegative || b < 0.0;
					if (wentNegative && b > 0.5 && b >= a && b >= c)
					{
						const double d = a - 2.0 * b + c;
						return lag + (std::fabs(d) > 1e-12 ? 0.5 * (a - c) / d : 0.0);
					}
				}
				return 0.0;
			};
			auto profiles = [](const std::vector<int>& c, int w, int h, std::vector<double>& across, std::vector<double>& down) {
				across.assign(w, 0.0); down.assign(h, 0.0);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x) { across[x] += c[static_cast<size_t>(y) * w + x]; down[y] += c[static_cast<size_t>(y) * w + x]; }
				for (double& v : across) v /= h;
				for (double& v : down) v /= w;
			};
			int w0 = 0, h0 = 0, w1 = 0, h1 = 0, w2 = 0, h2 = 0;
			const std::vector<int> native = capture("source_resolution: native\n", false, w0, h0);
			const std::vector<int> oneAxis = capture("source_resolution: 3840x1080\n", true, w1, h1);
			const std::vector<int> uniform = capture("source_resolution: 1080\n", true, w2, h2);
			g_harnessWidth = savedW;
			g_harnessHeight = savedH;
			Assert::IsTrue(!native.empty() && !oneAxis.empty() && !uniform.empty(), L"captures read");
			Assert::IsTrue(w0 == w1 && h0 == h1 && w0 == w2 && h0 == h2, L"the same output size");
			Assert::IsTrue(oneAxis != native, L"TD-37: one-axis re-based capture must differ from native (no native-vs-native false green)");
			std::vector<double> a0, d0, a1, d1, a2, d2;
			profiles(native, w0, h0, a0, d0);
			profiles(oneAxis, w1, h1, a1, d1);
			profiles(uniform, w2, h2, a2, d2);
			const double pa0 = period(a0), pd0 = period(d0);
			// One re-based capture against native: true when its geometry is kept on both axes.
			auto kept = [&](const char* name, const std::vector<double>& a, const std::vector<double>& d) {
				double shiftA = 0, corrA = 0, shiftD = 0, corrD = 0;
				localShifts(a0, a, shiftA, corrA);
				localShifts(d0, d, shiftD, corrD);
				const double pa = period(a), pd = period(d);
				const double scaleA = pa0 > 0 && pa > 0 ? pa / pa0 : 0.0, scaleD = pd0 > 0 && pd > 0 ? pd / pd0 : 0.0;
				char line[320];
				snprintf(line, sizeof(line), "%s: moved across %.2f px (corr %.4f), down %.2f px (corr %.4f); period across %.3f/%.3f (x%.4f), down %.3f/%.3f (x%.4f) (output %dx%d)\n",
					name, shiftA, corrA, shiftD, corrD, pa, pa0, scaleA, pd, pd0, scaleD, w0, h0);
				Logger::WriteMessage(line);
				const bool periodsKept = (pa0 <= 0 || std::fabs(scaleA - 1.0) <= 0.01) && (pd0 <= 0 || std::fabs(scaleD - 1.0) <= 0.01);
				return shiftA <= 1.0 && shiftD <= 1.0 && corrA >= 0.97 && corrD >= 0.97 && periodsKept;
			};
			Assert::IsTrue(pa0 > 0 && pd0 > 0, L"the native capture's period found on both axes (the scale check runs)");
			const bool oneKept = kept("one-axis", a1, d1);
			const bool uniKept = kept("uniform", a2, d2);
			Assert::IsTrue(oneKept, L"a one-axis re-base keeps the geometry (aspect ratio)");
			Assert::IsTrue(uniKept, L"a uniform re-base keeps the geometry");
			// TD-37 same-input negative control: a synthetic 2:1 vertically squashed buffer must fail the aspect-ratio check (> 0.03 scale error).
			{
				std::vector<double> squashedD(d0.size(), 0.0);
				for (size_t i = 0; i < d0.size(); ++i)
					squashedD[i] = d0[(i * 2u) % d0.size()];
				const double pdSquashed = period(squashedD);
				const double scaleSquashed = pd0 > 0 && pdSquashed > 0 ? pdSquashed / pd0 : 0.0;
				Assert::IsTrue(std::fabs(scaleSquashed - 1.0) > 0.03,
					L"TD-37 negative control: 2:1 squashed profile must register > 0.03 period scale error");
				Assert::IsFalse(kept("negative-control-2to1-squash", a0, squashedD),
					L"TD-37 negative control: 2:1 squashed profile must fail kept()");
			}
		}

		// M2 P4 f (refs/110 s1.3, Q3): the frame's hook list - frameParams.hooks, tagged by slot / nls / quantiser / prescaler and in
		// order - recorded by CollectFrameHooks' test recorder (VP_HOOK_LIST_TRACE) for the default rule set and for NLS on a scope
		// screen. The lists are pinned: the move is byte-identical (dedent only), so the order the collection produced before the move is
		// the order it produces now; a change to the collection must show up here.
		BEGIN_TEST_METHOD_ATTRIBUTE(P4fFrameHookListIsPinned)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P4fFrameHookListIsPinned)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("P4fFrameHookListIsPinned")) return;
			const std::vector<std::string> savedShaders = g_harnessShaderProfiles;
			const std::string here = Here();
			SetEnvironmentVariableA("VP_TEST_SHADER_DIR", here.substr(0, here.size() - 1).c_str());
			SetEnvironmentVariableW(L"VP_HOOK_LIST_TRACE", L"1");
			auto lists = [](const RunResult& r)
			{
				std::vector<std::string> found;
				for (const std::string& line : r.log)
				{
					const size_t at = line.find("VP hook list: ");
					if (at != std::string::npos) found.push_back(line.substr(at + 14));
				}
				return found;
			};
			const std::string nlsShader =
				"[shader.nls.standard]\nshader_type: nls\nlabel: Nonlinear Stretch\nstage: pre_resize\norder: 10\nglsl_file: NLS.glsl\nquality: high\n"
				"geometry: classic\nstrength: 1.0\ncurve: 2.0\ntolerance_percent: 5\nmax_stretch_ratio: 1.4\naspect_direction: narrower_only\n"
				"vprenderer_max_crop_percent: 0\nvprenderer_crop_preference: preserve_image\n";
			g_harnessShaderProfiles.clear();
			const RunResult plain = Run(VideoFrameEncoding::V210, "gpu", 4.0);
			g_harnessShaderProfiles = { "nls.standard" };
			const RunResult nls = Run(VideoFrameEncoding::V210, "gpu", 4.0, false, "[vprenderer.viewport]\nscreen_aspect: 2.35:1\n" + nlsShader);
			SetEnvironmentVariableW(L"VP_HOOK_LIST_TRACE", nullptr);
			SetEnvironmentVariableA("VP_TEST_SHADER_DIR", nullptr);
			g_harnessShaderProfiles = savedShaders;
			const std::vector<std::string> plainLists = lists(plain), nlsLists = lists(nls);
			std::string report = "default rules:\n";
			for (const std::string& l : plainLists) report += "  " + l + "\n";
			report += "NLS on a scope screen:\n";
			for (const std::string& l : nlsLists) report += "  " + l + "\n";
			Logger::WriteMessage(report.c_str());
			Assert::IsTrue(plain.presented && nls.presented, (L"frames presented\n" + plain.Tail() + nls.Tail()).c_str());
			// Default temporal_dither: auto appends the sigma-delta quantiser hook alongside the base pair.
			const std::vector<std::string> plainPinned = { "n=3 [other, quantiser, other]" };
			const std::vector<std::string> nlsPinned = { "n=3 [other, quantiser, other]", "n=4 [other, nls, quantiser, other]" };
			Assert::IsTrue(plainLists == plainPinned, WideOf("default rules: the hook list differs from the pinned list\n" + report).c_str());
			Assert::IsTrue(nlsLists == nlsPinned, WideOf("NLS: the hook list differs from the pinned list\n" + report).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RebaseKeepsTheLayoutWithCropZoomNlsAndBlanking)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RebaseKeepsTheLayoutWithCropZoomNlsAndBlanking)
		{
			const HarnessScope harnessScope;
			// Owner 2026-10-16 ("black bar detection and the resizing ... touch inside ... edge
			// blanking"): the re-base must not move the picture. Per setup, the output with
			// source_resolution native and 1080: the picture's edges and the strong edges in it
			// at the same output pixels. NLS: the stretched sides' sharpness against the centre's
			// (NLS stretches the source before the upscale, so on the re-based grid).
			if (!RequireHardwareOrSkip("RebaseKeepsTheLayoutWithCropZoomNlsAndBlanking")) return;
			const int savedW = g_harnessWidth, savedH = g_harnessHeight, savedWW = g_harnessWindowWidth, savedWH = g_harnessWindowHeight, savedBars = g_harnessBarRows;
			const std::vector<std::string> savedShaders = g_harnessShaderProfiles;
			g_harnessWidth = 3840;
			g_harnessHeight = 2160;
			g_harnessWindowWidth = 3840;
			g_harnessWindowHeight = 2160;
			// NLS.glsl from the build's shaders folder (the runner's executable lives elsewhere).
			const std::string here = Here();
			SetEnvironmentVariableA("VP_TEST_SHADER_DIR", here.substr(0, here.size() - 1).c_str());
			FramePlan plan;
			// Gate fix 2026-10-17: capture at 5 s, not 3 s. Each Run starts a renderer with an empty
			// shader cache (the test host keeps no cache file), so the first frames stall 1.9-2.1 s on
			// shader compilation and a backlog flush; the automatic crop then engages at source frame
			// 95-103, and a 3-s capture sometimes took frame 93 - the letterboxed frame before the
			// crop, pillarboxed at 16:9 (x 508-3363), which read as a moved layout. The crop decision
			// itself was identical in the passing and failing runs.
			plan.captureAtSeconds = 5.0;
			plan.step = [](int) { return FrameStep{ true, 0, 0 }; };
			// The source frame of the capture and of the automatic crop's first application: a
			// capture before the crop engaged is reported as such, not as a layout move.
			auto capturedFrame = [](const RunResult& r) -> long long {
				const std::string marker = "Rendered-output capture complete: source=";
				for (const std::string& line : r.log)
				{
					const size_t at = line.find(marker);
					if (at != std::string::npos)
						return std::atoll(line.c_str() + at + marker.size());
				}
				return -1;
			};
			auto cropFrame = [](const RunResult& r) -> long long {
				for (const std::string& line : r.log)
				{
					if (line.find("Alpha source crop:") == std::string::npos || line.find(" applied=1 ") == std::string::npos)
						continue;
					const size_t at = line.find(" sequence=");
					if (at != std::string::npos)
						return std::atoll(line.c_str() + at + 10);
				}
				return -1;
			};
			auto load = [](const std::string& json, int& w, int& h) {
				return LoadCaptureGreenR10(json, w, h);
			};
			auto profiles = [](const std::vector<int>& c, int w, int h, std::vector<double>& across, std::vector<double>& down) {
				across.assign(w, 0.0); down.assign(h, 0.0);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x) { across[x] += c[static_cast<size_t>(y) * w + x]; down[y] += c[static_cast<size_t>(y) * w + x]; }
				for (double& v : across) v /= h;
				for (double& v : down) v /= w;
			};
			// The picture's extent: the first and last line whose mean stands clear of the black matte.
			auto extent = [](const std::vector<double>& profile, int& first, int& last) {
				const double black = (std::min)(profile.front(), profile.back());
				first = -1; last = -1;
				for (int i = 0; i < static_cast<int>(profile.size()); ++i)
					if (profile[static_cast<size_t>(i)] > black + 20.0) { if (first < 0) first = i; last = i; }
			};
			// Sharpness across: the mean absolute step between neighbouring columns, rows in the picture.
			auto sharpness = [](const std::vector<int>& c, int w, int x0, int x1, int y0, int y1) {
				double sum = 0.0;
				long count = 0;
				for (int y = y0; y < y1; y += 4)
					for (int x = x0 + 1; x < x1; ++x) { sum += std::abs(c[static_cast<size_t>(y) * w + x] - c[static_cast<size_t>(y) * w + x - 1]); ++count; }
				return count ? sum / count : 0.0;
			};
			const std::string nlsShader =
				"[shader.nls.standard]\nshader_type: nls\nlabel: Nonlinear Stretch\nstage: pre_resize\norder: 10\nglsl_file: NLS.glsl\nquality: high\n"
				"geometry: classic\nstrength: 1.0\ncurve: 2.0\ntolerance_percent: 5\nmax_stretch_ratio: 1.4\naspect_direction: narrower_only\n"
				"vprenderer_max_crop_percent: 0\nvprenderer_crop_preference: preserve_image\n";
			const std::string blanking = "blank_left: 48\nblank_top: 24\nblank_right: 16\n";
			struct Case { const char* name; std::string viewport; int bars; bool nls; };
			const Case cases[] = {
				{ "scope screen, 16:9 picture, touch inside", "[vprenderer.viewport]\nscreen_aspect: 2.35:1\ncrop_narrower_content_to_fill_screen: true\n" + blanking, 0, false },
				{ "scope screen, 16:9 picture, NLS", "[vprenderer.viewport]\nscreen_aspect: 2.35:1\n" + blanking, 0, true },
				{ "scope screen, letterboxed 2.39 source, auto crop", "[vprenderer.viewport]\nscreen_aspect: 2.35:1\nautomatic_crop: true\n" + blanking, 276, false } };
			int failures = 0;
			for (const Case& c : cases)
			{
				g_harnessBarRows = c.bars;
				g_harnessShaderProfiles.clear();
				if (c.nls) g_harnessShaderProfiles.push_back("nls.standard");
				int w[2] = {}, h[2] = {};
				std::vector<int> shot[2];
				const char* resolutions[2] = { "source_resolution: native\n", "source_resolution: 1080\n" };
				for (int i = 0; i < 2; ++i)
				{
					const std::string extra = std::string(resolutions[i]) + "[vprenderer.Default]\ndithering: off\ndeband: off\n" + c.viewport + (c.nls ? nlsShader : std::string());
					const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 6.0, false, extra, false, &plan);
					if (c.bars > 0)
					{
						const long long captured = capturedFrame(r);
						const long long cropped = cropFrame(r);
						char text[200];
						snprintf(text, sizeof(text), "  source_resolution %s: crop first applied at source frame %lld, captured frame %lld\n",
							i == 0 ? "native" : "1080", cropped, captured);
						Logger::WriteMessage(text);
						Assert::IsTrue(cropped >= 0 && captured >= cropped,
							(HarnessWide(std::string("the capture follows the automatic crop\n") + text) + r.Tail()).c_str());
					}
					Assert::IsFalse(r.captureMetadata.empty(), (L"capture written\n" + r.Tail()).c_str());
					int shown = 0;
					for (const std::string& line : r.log)
						if ((line.find("Re-base:") != std::string::npos || line.find("NLS") != std::string::npos || line.find("blank") != std::string::npos) && shown < 8)
						{
							Logger::WriteMessage(("  " + line + "\n").c_str());
							++shown;
						}
					if (c.nls)
						Logger::WriteMessage((std::string("  NLS selected: ") + (g_harnessShadersSelected ? "yes" : "no") + "\n").c_str());
					shot[i] = load(r.captureMetadata, w[i], h[i]);
				}
				Assert::IsTrue(!shot[0].empty() && !shot[1].empty() && w[0] == w[1] && h[0] == h[1], L"two captures of one size");
				std::vector<double> a[2], d[2];
				int x0[2], x1[2], y0[2], y1[2];
				for (int i = 0; i < 2; ++i)
				{
					profiles(shot[i], w[i], h[i], a[i], d[i]);
					extent(a[i], x0[i], x1[i]);
					extent(d[i], y0[i], y1[i]);
				}
				const int boundMove = (std::max)((std::max)(std::abs(x0[0] - x0[1]), std::abs(x1[0] - x1[1])), (std::max)(std::abs(y0[0] - y0[1]), std::abs(y1[0] - y1[1])));
				// The shift that best matches the two profiles inside the picture (the stripes are
				// periodic, so strongest-edge matching is ambiguous); 0 = not moved.
				auto bestShift = [](const std::vector<double>& p0, const std::vector<double>& p1, int lo, int hi) {
					int best = 0;
					double bestError = 1e300;
					for (int sft = -12; sft <= 12; ++sft)
					{
						double e = 0.0;
						for (int i = lo + 16; i < hi - 16; ++i) e += std::fabs(p0[static_cast<size_t>(i)] - p1[static_cast<size_t>(i + sft)]);
						if (e < bestError) { bestError = e; best = sft; }
					}
					return best;
				};
				const int edgeAcross = x0[0] >= 0 ? std::abs(bestShift(a[0], a[1], x0[0], x1[0])) : 99;
				const int edgeDown = y0[0] >= 0 ? std::abs(bestShift(d[0], d[1], y0[0], y1[0])) : 99;
				char line[320];
				snprintf(line, sizeof(line), "%s (output %dx%d): picture x %d-%d y %d-%d native, x %d-%d y %d-%d re-based; bounds moved %d px, edges moved across %d down %d\n",
					c.name, w[0], h[0], x0[0], x1[0], y0[0], y1[0], x0[1], x1[1], y0[1], y1[1], boundMove, edgeAcross, edgeDown);
				Logger::WriteMessage(line);
				if (x0[0] < 0 || boundMove > 1 || edgeAcross > 2 || edgeDown > 2) ++failures;
				// NLS really ran: the 16:9 picture stretched across most of the scope screen
				// (the linear fallback pillarboxes it at 16:9).
				if (c.nls && (x0[0] < 0 || (x1[0] - x0[0]) < (y1[0] - y0[0]) * 2.0))
				{
					Logger::WriteMessage("  NLS did not stretch the picture (the fallback ran)\n");
					++failures;
				}
				if (c.nls && x0[0] >= 0)
				{
					const int pw = x1[0] - x0[0], my0 = y0[0] + (y1[0] - y0[0]) / 4, my1 = y1[0] - (y1[0] - y0[0]) / 4;
					const int side = pw / 8, centre0 = x0[0] + pw * 2 / 5, centre1 = x0[0] + pw * 3 / 5;
					double ratioSide = 0.0, ratioCentre = 0.0;
					const double sideN = sharpness(shot[0], w[0], x0[0] + 4, x0[0] + side, my0, my1) + sharpness(shot[0], w[0], x1[0] - side, x1[0] - 4, my0, my1);
					const double sideR = sharpness(shot[1], w[1], x0[0] + 4, x0[0] + side, my0, my1) + sharpness(shot[1], w[1], x1[0] - side, x1[0] - 4, my0, my1);
					const double centreN = sharpness(shot[0], w[0], centre0, centre1, my0, my1), centreR = sharpness(shot[1], w[1], centre0, centre1, my0, my1);
					ratioSide = sideN > 0 ? sideR / sideN : 0.0;
					ratioCentre = centreN > 0 ? centreR / centreN : 0.0;
					snprintf(line, sizeof(line), "  NLS sharpness re-based / native: sides %.3f, centre %.3f (sides %.1f%% of the centre's)\n",
						ratioSide, ratioCentre, ratioCentre > 0 ? 100.0 * ratioSide / ratioCentre : 0.0);
					Logger::WriteMessage(line);
				}
			}
			g_harnessWidth = savedW;
			g_harnessHeight = savedH;
			g_harnessWindowWidth = savedWW;
			g_harnessWindowHeight = savedWH;
			g_harnessBarRows = savedBars;
			g_harnessShaderProfiles = savedShaders;
			SetEnvironmentVariableA("VP_TEST_SHADER_DIR", nullptr);
			Assert::AreEqual(0, failures, L"the re-base keeps the layout in every setup");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(TemporalDitherChoiceControlsTheSigmaDelta)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TemporalDitherChoiceControlsTheSigmaDelta)
		{
			const HarnessScope harnessScope;
			// Owner 2026-10-16: temporal_dither sigma_delta loads VP's sigma-delta whatever the shader list
			// says; libplacebo (or off) leaves it out even when the list selects it.
			if (!RequireHardwareOrSkip("TemporalDitherChoiceControlsTheSigmaDelta")) return;
			const std::string here = Here();
			SetEnvironmentVariableA("VP_TEST_SHADER_DIR", here.substr(0, here.size() - 1).c_str());
			const std::vector<std::string> saved = g_harnessShaderProfiles;
			auto customCount = [](const RunResult& r) {
				for (auto it = r.log.rbegin(); it != r.log.rend(); ++it)
				{
					const size_t at = it->find("custom hook(s)");
					if (at != std::string::npos)
					{
						const size_t open = it->rfind(", ", at);
						return std::atoi(it->c_str() + (open == std::string::npos ? 0 : open + 2));
					}
				}
				return -1;
			};
			auto logged = [](const RunResult& r, const char* text) { return r.Logged(text); };
			// No shader list selection, temporal_dither: sigma_delta.
			g_harnessShaderProfiles.clear();
			const RunResult added = Run(VideoFrameEncoding::V210, "gpu", 3.0, true, "temporal_dither: sigma_delta\n");
			// The list selects the sigma-delta, temporal_dither: libplacebo.
			const std::string shaders =
				"[shader.standard]\ntype: multi\nlabel: Off\n"
				"[shader.standard.sigma_delta]\nshader_type: custom\nlabel: Temporal sigma-delta\nstage: post_resize\norder: 90\nglsl_file: Temporal sigma-delta.glsl\n";
			g_harnessShaderProfiles = { "standard.sigma_delta" };
			const RunResult listed = Run(VideoFrameEncoding::V210, "gpu", 3.0, true, std::string("temporal_dither: auto\n") + shaders);
			const RunResult removed = Run(VideoFrameEncoding::V210, "gpu", 3.0, true, std::string("temporal_dither: libplacebo\n") + shaders);
			g_harnessShaderProfiles = saved;
			SetEnvironmentVariableA("VP_TEST_SHADER_DIR", nullptr);
			char line[200];
			snprintf(line, sizeof(line), "custom hooks: sigma_delta with no list %d; list + auto %d; list + libplacebo %d\n",
				customCount(added), customCount(listed), customCount(removed));
			Logger::WriteMessage(line);
			Assert::IsTrue(logged(added, "Temporal dither: sigma_delta"), (L"sigma_delta logged\n" + added.Tail()).c_str());
			Assert::IsTrue(logged(added, "custom hook"), (L"sigma_delta: the sigma-delta loaded with no shader list\n" + added.Tail()).c_str());
			Assert::IsTrue(logged(removed, "Temporal dither: libplacebo"), (L"libplacebo logged\n" + removed.Tail()).c_str());
			Assert::IsFalse(logged(removed, "custom hook"), (L"libplacebo: the listed sigma-delta left out\n" + removed.Tail()).c_str());
			Assert::IsTrue(logged(listed, "custom hook"), (L"auto: the listed sigma-delta loads as before\n" + listed.Tail()).c_str());
		}

		// W2-C8 (sigma-delta with motion compensation through the real renderer): the shader list rule of the C8 runs.
		// P-CONFIG D11 (owner 12-05): dither_vectors=own is removed; the sigma-delta's own output-domain search is the visible
		// vector_source=0 fallback it runs when no motion starter serves it vectors (MOB-5), so the rule names no dither_vectors.
		static std::string C8SigmaRule()
		{
			return std::string("temporal_dither: auto\n")
				+ "[shader.standard]\ntype: multi\nlabel: Off\n"
				"[shader.standard.sigma_delta]\nshader_type: custom\nlabel: Temporal sigma-delta\nstage: post_resize\norder: 90\n"
				"glsl_file: Temporal sigma-delta.glsl\nparam_motion_compensation: 1\n";
		}

		// SW-OUTPUT SCO-O-9 (Gemini G7b; integrator ruling 2026-12-05, option 2): what backs the sigma-delta's codes
		// independently. This capture test and the expanded-shader byte golden (OutputDomainSearchTests.cpp, re-pinned four times
		// under waivers) are both A/B or text forms: neither derives a code from first principles, and the capture hashes cannot
		// be re-derived from a CPU model here (the capture is post-quantiser; the model needs the pre-quantiser float input, the
		// per-refresh noise phase and the carried residual, and the harness has no tap for them). The independent derivation is
		// DitherNeedWarpTests::DitherNeedWarpConstantExtraFollowsTheCpuQuantiserModel (SigmaDeltaHookTests.cpp, WARP): the CPU
		// model SigmaDeltaDomain::QuantiseStep + Ign (P6-DITHERMODEL: mirrors the shader's code_min black clamp and exact-code
		// zeroing) fitted once per grey (phase, arrival x), then equal code-for-code on the plain and three raised-amplitude runs.
		// Its shader-mutant control, DitherNeedWarpShaderMutantBreaksTheCpuQuantiserModel, shows the equality can fail (the noise
		// scaled by 1.5 in a loaded copy leaves the model). A shader change that moves this capture must keep both passing.
		BEGIN_TEST_METHOD_ATTRIBUTE(C8OwnSearchSplitShaderMatchesTheOriginalFile)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Corpus")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(C8OwnSearchSplitShaderMatchesTheOriginalFile)
		{
			const HarnessScope harnessScope;
			// W2-C8 step 1, GPU form: the sigma-delta's own search (the moved output-domain search; with no motion starter the
			// sigma-delta is not served and searches itself, the D11 end state of the removed dither_vectors=own) renders the same codes from the split
			// shader (this build's shaders folder: `// VP_INCLUDE motion.output_domain_search`) and from the b5ae6eda5 file + the
			// GEM-W1B MUST-1 quantiser hunk (a folder VP_C8_ORIG_SHADER_DIR holding shaders\ with that unsplit file). With the sigma-delta on the capture is
			// temporal, so the two folders are compared at the same captured source frame (see the loop: FAIL, never REPORT,
			// when no shared frame is reached or one folder is not repeatable at a fixed frame).
			if (!RequireHardwareOrSkip("C8OwnSearchSplitShaderMatchesTheOriginalFile")) return;
			const std::string original = HarnessEnvText("VP_C8_ORIG_SHADER_DIR");
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Corpus,
				"C8OwnSearchSplitShaderMatchesTheOriginalFile", !original.empty(), "set VP_C8_ORIG_SHADER_DIR"))
				return;
			const std::string here = Here();
			const std::vector<std::string> saved = g_harnessShaderProfiles;
			g_harnessShaderProfiles = { "standard.sigma_delta" };
			// Lead 19 fix-D: the comparison is void unless both folders really load their sigma-delta. The renderer reads
			// <VP_TEST_SHADER_DIR>\shaders\<glsl_file> (MadVRShaderLoader::ResolveShaderFilename), so VP_C8_ORIG_SHADER_DIR must
			// name a folder HOLDING shaders\Temporal sigma-delta.glsl, the b5ae6eda5 file with the GEM-W1B V1 sigma-delta MUST-1
			// quantiser hunk applied (9db725b55; LF text 46429 bytes, FNV-1a 64 0d641f7c4ab28cb3, the OutputDomainSearchTests pin;
			// re-pinned under the A20-GEM rule-28 WAIVER, the plain b5ae6eda5 file was 46000 / d631910eb881f914). Build it with
			// `git show b5ae6eda5:"shaders/Temporal sigma-delta.glsl"` + `git diff dbbef8c07 9db725b55 -- "shaders/Temporal
			// sigma-delta.glsl"`. A copy beside shaders\ is never read: the original run then
			// renders with no sigma-delta ("Custom hooks: ... not loaded: cannot open shader file") and differs from the split.
			{
				std::ifstream originalFile(original + "\\shaders\\Temporal sigma-delta.glsl", std::ios::binary);
				Assert::IsTrue(originalFile.is_open(), WideOf("VP_C8_ORIG_SHADER_DIR=" + original +
					" holds no shaders\\Temporal sigma-delta.glsl (the renderer reads <dir>\\shaders\\<file>)").c_str());
				const std::string originalText((std::istreambuf_iterator<char>(originalFile)), std::istreambuf_iterator<char>());
				std::string originalLf;
				for (size_t i = 0; i < originalText.size(); ++i)
					if (!(originalText[i] == '\r' && i + 1 < originalText.size() && originalText[i + 1] == '\n'))
						originalLf += originalText[i];
				uint64_t originalFnv = 0xcbf29ce484222325ull;
				for (const unsigned char ch : originalLf)
				{
					originalFnv ^= ch;
					originalFnv *= 0x100000001b3ull;
				}
				Assert::IsTrue(originalLf.size() == 46429 && originalFnv == 0x0d641f7c4ab28cb3ull,
					WideOf("VP_C8_ORIG_SHADER_DIR=" + original + ": shaders\\Temporal sigma-delta.glsl is not the b5ae6eda5 + MUST-1 file").c_str());
				const std::string splitFolder = here.substr(0, here.size() - 1);
				for (const std::string& folder : { splitFolder, original })
				{
					SetEnvironmentVariableA("VP_TEST_SHADER_DIR", folder.c_str());
					const RunResult probe = Run(VideoFrameEncoding::V210, "standard", 3.0, false, C8SigmaRule());
					bool loaded = false, refused = false;
					for (const std::string& line : probe.log)
					{
						if (line.find("Custom hooks:") == std::string::npos || line.find("Temporal sigma-delta.glsl") == std::string::npos)
							continue;
						if (line.find("Custom hooks: loaded") != std::string::npos) loaded = true;
						if (line.find("not loaded") != std::string::npos || line.find("disabled by libplacebo") != std::string::npos) refused = true;
					}
					Assert::IsTrue(loaded && !refused, (WideOf(folder + ": the sigma-delta did not load from this folder\n") + probe.Tail()).c_str());
				}
			}
			struct Case { const char* name; VideoFrameEncoding encoding; const char* path; bool film; bool moving; };
			const Case cases[] = { { "v210 gpu 23.976 still", VideoFrameEncoding::V210, "gpu", true, false },
				{ "v210 standard 59.94 still", VideoFrameEncoding::V210, "standard", false, false },
				{ "v210 gpu 23.976 moving", VideoFrameEncoding::V210, "gpu", true, true } };
			// Capacity 32 (533 ms at 59.94 fps; restored by HarnessScope) prevents startup shader-compile stalls on
			// standard 59.94 from overflowing the default 8-frame queue and offsetting sigma-delta's rendered-frame IGN phase
			// (frame / 5) relative to enqueue source=.
			g_harnessQueueCapacity = 32;
			std::string failures, report;
			for (const Case& c : cases)
			{
				FramePlan plan;
				// On still cases (including 59.94 still), a 15-capture burst across 2.0..3.4 s guarantees shared frames without
				// perturbing content; on moving cases, a single capture at 2.5 s avoids mid-run readback stalls disturbing temporal carry.
				if (!c.moving)
				{
					for (int ci = 0; ci < 15; ++ci)
						plan.captureTimes.push_back(2.0 + 0.10 * ci);
				}
				else
				{
					plan.captureAtSeconds = 2.5;
					plan.retryRefusedCapture = true;
				}
				const bool moving = c.moving;
				plan.step = [moving](int n) { FrameStep f; f.content = moving ? n : 0; return f; };
				// Lead 19 fix-D (rule 28: no pass without repeatability). Captures are compared at the SAME captured source frame:
				// up to kTries runs per folder, alternating, until both folders share at least one frame, and EVERY shared frame
				// must match bit-for-bit; two hashes from one folder at one frame = FAIL; no shared frame = FAIL.
				struct Sample { int source; std::string hash; };
				std::string droppedFailures;
				auto sampleWith = [&](const std::string& dir, const char* role, int tryIndex) {
					SetEnvironmentVariableA("VP_TEST_SHADER_DIR", dir.c_str());
					const RunResult r = Run(c.encoding, c.path, 4.0, c.film, C8SigmaRule(), false, &plan);
					static const std::string kDonePrefix = "Rendered-output capture complete";
					std::vector<std::string> completionLines;
					for (const std::string& logLine : r.log)
					{
						if (logLine.find(kDonePrefix) != std::string::npos)
							completionLines.push_back(logLine);
					}
					std::vector<Sample> out;
					const std::string runTag = std::string(c.name) + " " + role + " try " + std::to_string(tryIndex);
					if (r.Logged("Alpha queue hard overflow:") || r.Logged("Alpha backlog recovery:"))
						droppedFailures += runTag + ": queue drop occurred (breaks 1:1 source= to sigma-delta frame/5 phase lock); ";
					if (completionLines.empty() || completionLines.size() != r.captureMetadataList.size())
					{
						droppedFailures += runTag + ": capture count mismatch (completionLines=" +
							std::to_string(completionLines.size()) + ", captureMetadataList=" +
							std::to_string(r.captureMetadataList.size()) + "); ";
						if (!c.moving && completionLines.size() != plan.captureTimes.size())
						{
							droppedFailures += runTag + ": still burst expected " +
								std::to_string(plan.captureTimes.size()) + " captures, got completionLines=" +
								std::to_string(completionLines.size()) + "; ";
						}
						return out;
					}
					if (!c.moving && completionLines.size() != plan.captureTimes.size())
					{
						droppedFailures += runTag + ": still burst expected " +
							std::to_string(plan.captureTimes.size()) + " captures, got completionLines=" +
							std::to_string(completionLines.size()) + " (captureMetadataList=" +
							std::to_string(r.captureMetadataList.size()) + "); ";
					}
					for (size_t i = 0; i < completionLines.size(); ++i)
					{
						int src = -1;
						bool validSource = false;
						const size_t srcAt = completionLines[i].find("source=");
						if (srcAt != std::string::npos)
						{
							const char* start = completionLines[i].c_str() + srcAt + 7;
							if (*start != '\0' && std::isdigit(static_cast<unsigned char>(*start)))
							{
								char* end = nullptr;
								const long parsed = std::strtol(start, &end, 10);
								if (end != start && parsed >= 0 && parsed <= 0x7fffffffL)
								{
									src = static_cast<int>(parsed);
									validSource = true;
								}
							}
						}
						RunResult one;
						one.captureMetadata = r.captureMetadataList[i];
						const std::string h = CaptureHash(one);
						if (!validSource)
							droppedFailures += runTag + " cap[" + std::to_string(i) + "]: missing or invalid source= in completion log; ";
						if (h.empty())
							droppedFailures += runTag + " cap[" + std::to_string(i) + "]: empty capture hash for metadata=" +
								r.captureMetadataList[i] + "; ";
						if (validSource && !h.empty())
							out.push_back(Sample{ src, h });
					}
					return out;
				};
				const std::string split = here.substr(0, here.size() - 1);
				const int kTries = c.moving ? 8 : 4;
				std::vector<Sample> splitRuns, originalRuns;
				std::set<int> sharedSources;
				for (int t = 0; t < kTries && sharedSources.empty(); ++t)
				{
					const auto sr = sampleWith(split, "split", t);
					const auto orun = sampleWith(original, "original", t);
					splitRuns.insert(splitRuns.end(), sr.begin(), sr.end());
					originalRuns.insert(originalRuns.end(), orun.begin(), orun.end());
					for (const Sample& s : splitRuns)
						for (const Sample& o : originalRuns)
							if (s.source >= 0 && s.source == o.source && !s.hash.empty() && !o.hash.empty())
								sharedSources.insert(s.source);
				}
				std::string line = std::string("== ") + c.name + ":";
				const bool missing = splitRuns.empty() || originalRuns.empty();
				bool unrepeatable = false;
				std::map<int, std::string> splitBySource, origBySource;
				auto scan = [&](const std::vector<Sample>& runs, std::map<int, std::string>& bySource, const char* role) {
					line += std::string(" ") + role + "(" + std::to_string(runs.size()) + " caps):";
					for (const Sample& s : runs)
					{
						line += " " + std::to_string(s.source) + "@" + s.hash;
						auto it = bySource.find(s.source);
						if (it == bySource.end())
							bySource[s.source] = s.hash;
						else if (it->second != s.hash)
							unrepeatable = true;
					}
					line += ";";
				};
				scan(splitRuns, splitBySource, "split");
				scan(originalRuns, origBySource, "original");
				std::string mismatch;
				for (int src : sharedSources)
				{
					if (splitBySource[src] != origBySource[src])
						mismatch += "source@" + std::to_string(src) + " ";
				}
				report += line + (!sharedSources.empty()
					? " compared " + std::to_string(sharedSources.size()) + " shared frame(s) (first source " + std::to_string(*sharedSources.begin()) + ")"
					: std::string(" no shared frame")) + "\n";
				if (!droppedFailures.empty())
					failures += droppedFailures;
				if (missing)
					failures += std::string(c.name) + ": a capture (or its source frame) is missing; ";
				if (unrepeatable)
					failures += std::string(c.name) + ": one folder gave two hashes at the same captured frame (not repeatable at a fixed phase); ";
				if (sharedSources.empty())
					failures += std::string(c.name) + ": no captured frame shared by split and original in " + std::to_string(kTries) +
						" runs each (phase not pinned: no comparison is not a pass); ";
				else if (!mismatch.empty())
					failures += std::string(c.name) + ": the split shader's output differs from the original file's at the same frame (" + mismatch + "); ";
			}
			SetEnvironmentVariableA("VP_TEST_SHADER_DIR", nullptr);
			g_harnessShaderProfiles = saved;
			Logger::WriteMessage(report.c_str());
			Assert::IsTrue(failures.empty(), WideOf(failures + "\n" + report).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(C8MotionCompensationDefaultBeforeAfter)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(C8MotionCompensationDefaultBeforeAfter)
		{
			const HarnessScope harnessScope;
			// Owner 2026-11-11 22:39 (doc 91:108): the sigma-delta's motion compensation defaults ON. BEFORE = the rule set to 0 (the
			// shader default, the behaviour before the decision), AFTER = the rule without the parameter (the new default). REPORT:
			// each case's capture hash before / after (+ a repeat of AFTER for determinism) and the compensation status segment.
			// Asserted: both captures exist, AFTER shows "dither motion compensation:", BEFORE says "rule".
			if (!RequireHardwareOrSkip("C8MotionCompensationDefaultBeforeAfter")) return;
			const std::string here = Here();
			SetEnvironmentVariableA("VP_TEST_SHADER_DIR", here.substr(0, here.size() - 1).c_str());
			const std::vector<std::string> saved = g_harnessShaderProfiles;
			g_harnessShaderProfiles = { "standard.sigma_delta" };
			auto rule = [](bool before) {
				return std::string("temporal_dither: auto\n"
					"[shader.standard]\ntype: multi\nlabel: Off\n"
					"[shader.standard.sigma_delta]\nshader_type: custom\nlabel: Temporal sigma-delta\nstage: post_resize\norder: 90\n"
					"glsl_file: Temporal sigma-delta.glsl\n") + (before ? "param_motion_compensation: 0\n" : "");
			};
			struct Case { const char* name; const char* path; bool film; bool moving; };
			const Case cases[] = { { "v210 gpu 23.976 still", "gpu", true, false }, { "v210 standard 59.94 still", "standard", false, false },
				{ "v210 gpu 23.976 moving", "gpu", true, true } };
			std::string failures, report;
			for (const Case& c : cases)
			{
				FramePlan plan;
				plan.captureAtSeconds = 2.5;
				plan.retryRefusedCapture = true;
				const bool moving = c.moving;
				plan.step = [moving](int n) { FrameStep f; f.content = moving ? n : 0; return f; };
				const RunResult before = Run(VideoFrameEncoding::V210, c.path, 4.0, c.film, rule(true), false, &plan);
				const RunResult after = Run(VideoFrameEncoding::V210, c.path, 4.0, c.film, rule(false), false, &plan);
				const RunResult after2 = Run(VideoFrameEncoding::V210, c.path, 4.0, c.film, rule(false), false, &plan);
				const std::string b = CaptureHash(before), a = CaptureHash(after), a2 = CaptureHash(after2);
				auto segmentOf = [](const RunResult& r) {
					const size_t at = r.dejudderStatus.find("dither motion compensation:");
					return at == std::string::npos ? std::string() : r.dejudderStatus.substr(at);
				};
				report += std::string("== ") + c.name + ": before (rule 0) " + b + ", after (default) " + a + ", after again " + a2 +
					(a == b ? " (UNCHANGED)" : " (CHANGED)") + (a == a2 ? "" : " (after not deterministic)") +
					"\n  before: " + segmentOf(before) + "\n  after: " + segmentOf(after) + "\n  fallbacks after: " + after.fallbacksStatus + "\n";
				if (b.empty() || a.empty())
					failures += std::string(c.name) + ": a capture is missing; ";
				if (segmentOf(after).empty())
					failures += std::string(c.name) + ": no motion compensation status after; ";
				if (segmentOf(before).find("rule") == std::string::npos)
					failures += std::string(c.name) + ": before does not say the rule set 0; ";
			}
			SetEnvironmentVariableA("VP_TEST_SHADER_DIR", nullptr);
			g_harnessShaderProfiles = saved;
			Logger::WriteMessage(report.c_str());
			Assert::IsTrue(failures.empty(), WideOf(failures + "\n" + report).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(C8DitherVectorsAutoVersusOwn)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(C8DitherVectorsAutoVersusOwn)
		{
			const HarnessScope harnessScope;
			// W2-C8 step 7 (the owner's default decision, doc 93 :280): the sigma-delta with motion compensation, the moving
			// pattern, shared vectors (auto) vs the sigma-delta's own search (D11: unserved, no starter),
			// at VP_C8_W x VP_C8_H and VP_C8_FPS (1080p60 / 4K30 by the run script). REPORT
			// only: the chain's step shares (status segment), the sigma-delta pass GPU times (the pass-timer readout lines) and
			// the "Fallbacks engaged" line. Assertions: both runs present, own never reuses, the status line exists.
			if (!RequireHardwareOrSkip("C8DitherVectorsAutoVersusOwn")) return;
			const int w = std::atoi(HarnessEnvText("VP_C8_W").c_str()), h = std::atoi(HarnessEnvText("VP_C8_H").c_str());
			const int fps = std::atoi(HarnessEnvText("VP_C8_FPS").c_str());
			const double seconds = std::max(8.0, std::atof(HarnessEnvText("VP_C8_SECONDS").c_str()));
			const int savedW = g_harnessWidth, savedH = g_harnessHeight;
			if (w > 0 && h > 0) { g_harnessWidth = w; g_harnessHeight = h; }
			const std::string here = Here();
			SetEnvironmentVariableA("VP_TEST_SHADER_DIR", here.substr(0, here.size() - 1).c_str());
			const std::vector<std::string> saved = g_harnessShaderProfiles;
			g_harnessShaderProfiles = { "standard.sigma_delta" };
			FramePlan plan;
			plan.rateNumerator = (fps > 0 ? fps : 60) * 1000;
			plan.rateDenominator = 1001;
			plan.step = [](int n) { FrameStep f; f.content = n; return f; };
			std::string report = "C8 A/B " + std::to_string(g_harnessWidth) + "x" + std::to_string(g_harnessHeight) + " @" +
				std::to_string(fps > 0 ? fps : 60) + "000/1001, " + std::to_string(seconds) + " s\n";
			std::string failures;
			for (const char* mode : { "auto", "own" })
			{
				// A starter (the de-judder's standing demand) runs the engine: the sigma-delta is a reuse-only consumer (doc 91 D
				// 2026-11-11 06:30), so without one the chain is never asked (it searches itself, "not served").
				// P-CONFIG D11 (owner 12-05): dither_vectors=own is removed, so "own" is now the unserved run (no starter): the
				// sigma-delta's own search, the visible vector_source=0 fallback. "auto" keeps the starter unless VP_C8_NO_STARTER.
				const bool ownSearch = std::string(mode) == "own";
				const bool noStarter = ownSearch || HarnessEnvText("VP_C8_NO_STARTER") == "1";
				const std::string starter = noStarter ? std::string() : std::string("dejudder_strength: 0.25\n");
				// VPVEC can be bound only on the Beta flavour (libplacebo with the fork's set-texture call; the default flavour
				// searches itself: "no fork patch 0004"), as VectorEngineSmoothMotionKeepsAnalysis. A 24p source on the ~60 Hz
				// harness display is cadence-eligible, so the de-judder's standing demand starts the engine.
				const bool beta = HarnessEnvText("VP_C8_BETA") == "1";
				if (beta)
					_putenv_s("VP_TEST_HARNESS_BETA", "1");
				const bool film = fps > 0 && fps < 30;
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", seconds, film, starter + C8SigmaRule(), false, &plan);
				if (beta)
					_putenv_s("VP_TEST_HARNESS_BETA", "");
				if (!r.presented)
					failures += std::string(mode) + ": nothing presented; ";
				std::string chain, passes;
				for (const std::string& line : r.log)
				{
					if (line.find("Sigma-delta vectors") != std::string::npos)
						chain = line;
					if (line.find("sigma-delta") != std::string::npos && line.find(" ms") != std::string::npos &&
						line.find("Sigma-delta vectors") == std::string::npos)
						passes += "    " + line + "\n";
				}
				const size_t at = r.dejudderStatus.find("dither vectors:");
				const std::string segment = at == std::string::npos ? std::string() : r.dejudderStatus.substr(at);
				report += std::string("-- ") + mode + "\n  status: " + segment + "\n  last chain log: " + chain +
					"\n  fallbacks: " + r.fallbacksStatus + "\n  sigma-delta pass lines:\n" + passes;
				if (segment.empty())
					failures += std::string(mode) + ": no \"dither vectors:\" status segment; ";
				else if (std::string(mode) == "own" && (segment.find("shared 0,") == std::string::npos ||
					segment.find("matcher 0,") == std::string::npos || segment.find("on-demand 0,") == std::string::npos))
					failures += "own: the chain reused vectors; ";
			}
			g_harnessShaderProfiles = saved;
			SetEnvironmentVariableA("VP_TEST_SHADER_DIR", nullptr);
			g_harnessWidth = savedW;
			g_harnessHeight = savedH;
			Logger::WriteMessage(report.c_str());
			Assert::IsTrue(failures.empty(), WideOf(failures + "\n" + report).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(MotionAheadEngagesAtFourQueuedAheadAndFollowsTheQueue)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MotionAheadEngagesAtFourQueuedAheadAndFollowsTheQueue)
		{
			const HarnessScope harnessScope;
			// Owner 2026-10-16 + r6 time-based depth: the look-ahead engages once MotionAhead::DepthAt(4, srcHz)
			// frames are queued ahead; a non-integer 2.5:1 display/source ratio (HarnessMonitorHz() * 0.4)
			// guarantees active de-judder estimation on 60/120/240 Hz displays without skipping on integer multiples.
			if (!RequireHardwareOrSkip("MotionAheadEngagesAtFourQueuedAheadAndFollowsTheQueue")) return;
			if (VectorTestSkip("MotionAheadEngagesAtFourQueuedAheadAndFollowsTheQueue")) return;
			auto lines = [](const RunResult& r, const char* text) {
				std::string out;
				for (const std::string& line : r.log)
					if (line.find(text) != std::string::npos) out += "  " + line + "\n";
				return out;
			};
			const double srcHz = HarnessMonitorHz() * 0.4;
			const int expectedDepth = MotionAhead::DepthAt(MotionAhead::kDefaultDepth, srcHz);
			const FramePlan basePlan = RatePlan(srcHz);
			for (const size_t target : { static_cast<size_t>(expectedDepth + 3), static_cast<size_t>(expectedDepth + 4) })
			{
				g_harnessQueueTarget = target;
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 8.0, false, "dejudder_strength: 0.25\n", false, &basePlan);
				g_harnessQueueTarget = 0;
				const std::string source = lines(r, "De-judder motion:");
				Assert::IsTrue(source.find("optical-flow engine") != std::string::npos,
					(L"target " + std::to_wstring(target) + L": expected optical-flow engine active at non-integer ratio\n" + r.Tail()).c_str());
				Logger::WriteMessage(("queue target " + std::to_string(target) + ":\n" + lines(r, "Motion ahead:")).c_str());
				Assert::IsTrue(r.Logged("Motion ahead: engaged"), (L"target " + std::to_wstring(target) + L": the look-ahead engaged\n" + r.Tail()).c_str());
			}
			// A reset (resync) mid-run: disengaged, then engaged again at expectedDepth.
			FramePlan plan = RatePlan(srcHz);
			plan.resetAtSeconds = 3.0;
			g_harnessQueueTarget = static_cast<size_t>(expectedDepth + 3);
			const RunResult reset = Run(VideoFrameEncoding::V210, "gpu", 7.0, false, "dejudder_strength: 0.25\n", false, &plan);
			g_harnessQueueTarget = 0;
			Logger::WriteMessage(("reset at 3 s:\n" + lines(reset, "Motion ahead: engaged") + lines(reset, "Motion ahead: waiting for")).c_str());
			int engaged = 0;
			for (const std::string& line : reset.log) engaged += line.find("Motion ahead: engaged") != std::string::npos ? 1 : 0;
			const std::string waitingToken = "Motion ahead: waiting for " + std::to_string(expectedDepth);
			Assert::IsTrue(engaged >= 2 && reset.Logged(waitingToken),
				(L"a reset disengages and it re-engages at the time-based depth\n" + reset.Tail()).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(LowLatencyQueueFromTheFirstFrame)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LowLatencyQueueFromTheFirstFrame)
		{
			const HarnessScope harnessScope;
			// The bug found 2026-10-16: the low-latency flag was lost on a Build. With the queue profile
			// applied before Build (as the app does), the renderer starts in the low-latency path: the
			// de-judder off and the producer never started.
			if (!RequireHardwareOrSkip("LowLatencyQueueFromTheFirstFrame")) return;
			g_harnessApplySnapshot = true;
			// The harness sets the queue target itself after the snapshot (SetQueueFramePolicy; 4 for film by
			// default): match the profile's target_frames 1 (competitive, no frame queued ahead). With the
			// default 4 the queue held 3 frames ahead, which the vector engine may use (owner 2026-11-01).
			g_harnessQueueTarget = 1;
			const RunResult low = Run(VideoFrameEncoding::V210, "gpu", 4.0, true,
				"dejudder_strength: 0.25\n[queue.Low_Latency]\nqueue_size: 4\ntarget_frames: 1\n");
			g_harnessQueueTarget = 0;
			const RunResult normal = Run(VideoFrameEncoding::V210, "gpu", 4.0, true,
				"dejudder_strength: 0.25\n[queue.Normal]\nqueue_size: 32\ntarget_frames: 5\n");
			g_harnessApplySnapshot = false;
			for (const std::string& line : low.log)
				if (line.find("De-judder:") != std::string::npos || line.find("Motion ahead") != std::string::npos)
					Logger::WriteMessage(("  low: " + line + "\n").c_str());
			Assert::IsTrue(low.presented && normal.presented, L"both runs presented");
			Assert::IsTrue(low.Logged("low-latency queue"), (L"the de-judder off for the low-latency queue\n" + low.Tail()).c_str());
			Assert::IsFalse(low.Logged("Motion ahead: engaged"), (L"no look-ahead in low latency\n" + low.Tail()).c_str());
			// Anchor: the Normal run's log is there and its de-judder ran (so "not low latency" is seen, not missed).
			Assert::IsTrue(normal.Logged("De-judder: motion estimated"), (L"the Normal queue runs the de-judder\n" + normal.Tail()).c_str());
			Assert::IsFalse(normal.Logged("low-latency queue"), (L"the Normal queue is not low latency\n" + normal.Tail()).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(LowLatencyPathPropertyAndAutoEarlyUpload)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LowLatencyPathPropertyAndAutoEarlyUpload)
		{
			const HarnessScope harnessScope;
			// Owner 2026-10-16: low_latency_path on any queue profile takes the low-latency path. With
			// capture_upload auto (the default) and efficiency_fixes on (the default, EarlyUploadPolicy::Requested)
			// early upload opens in EVERY mode (VRAM-guarded); with efficiency_fixes off the old rule holds:
			// early upload only in the low-latency path, not on the regular one.
			if (!RequireHardwareOrSkip("LowLatencyPathPropertyAndAutoEarlyUpload")) return;
			g_harnessApplySnapshot = true;
			const RunResult game = Run(VideoFrameEncoding::V210, "gpu", 4.0, true,
				"dejudder_strength: 0.25\n[queue.Game]\nqueue_size: 4\ntarget_frames: 1\nlow_latency_path: on\n");
			const RunResult normal = Run(VideoFrameEncoding::V210, "gpu", 4.0, true,
				"dejudder_strength: 0.25\n[queue.Normal]\nqueue_size: 32\ntarget_frames: 5\n");
			const RunResult normalOff = Run(VideoFrameEncoding::V210, "gpu", 4.0, true,
				"dejudder_strength: 0.25\nefficiency_fixes: off\n[queue.Normal]\nqueue_size: 32\ntarget_frames: 5\n");
			g_harnessApplySnapshot = false;
			Assert::IsTrue(game.Logged("low-latency queue"), (L"low_latency_path on: the low-latency path\n" + game.Tail()).c_str());
			Assert::IsTrue(game.Logged("Early upload: on"), (L"capture_upload auto: early upload in low latency\n" + game.Tail()).c_str());
			// Anchor: the regular run presented and its de-judder ran.
			Assert::IsTrue(normal.presented, (L"the Normal run presented\n" + normal.Tail()).c_str());
			Assert::IsTrue(normal.Logged("De-judder: motion estimated"), (L"the Normal queue runs the de-judder\n" + normal.Tail()).c_str());
			Assert::IsTrue(normal.Logged("Early upload: on"), (L"auto + efficiency_fixes on: early upload on the regular path too\n" + normal.Tail()).c_str());
			Assert::IsFalse(normal.Logged("low-latency queue"), (L"the Normal queue is regular\n" + normal.Tail()).c_str());
			// efficiency_fixes off: the old rule (auto = early only in the low-latency path).
			Assert::IsTrue(normalOff.presented, (L"the Normal run (efficiency_fixes off) presented\n" + normalOff.Tail()).c_str());
			Assert::IsFalse(normalOff.Logged("Early upload: on"), (L"efficiency_fixes off: no early upload on the regular path\n" + normalOff.Tail()).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RebaseDebandAndCnnBlendKeepTheRecoveredDetail)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RebaseDebandAndCnnBlendKeepTheRecoveredDetail)
		{
			const HarnessScope harnessScope;
			// Owner 2026-10-16: the adaptive scaling must not destroy the detail recovery (the re-base)
			// or the debanding. A 1080p master with fine texture and a sky banded in 8-bit steps; the
			// reference is the master fed at 1080 through the chain; the test feeds the master upscaled
			// 2x by a player (Lanczos-3) at 4K with source_resolution 1080. Per variant (plain, + VP
			// deband, + CNN upscaler with its blend) the 4K outputs are compared (picture and sky), and
			// the sky's band edges counted.
			if (!RequireHardwareOrSkip("RebaseDebandAndCnnBlendKeepTheRecoveredDetail")) return;
			const int w = 1920, h = 1080, sky = h / 4;
			std::vector<double> master(static_cast<size_t>(w) * h);
			{
				std::mt19937 rng(5);
				std::uniform_real_distribution<double> u(0.0, 1.0);
				struct Wave { double fx, fy, phase, amp; };
				std::vector<Wave> waves;
				for (int i = 0; i < 60; ++i)
				{
					const double f = 0.01 * std::pow(0.45 / 0.01, u(rng)), a = u(rng) * 3.14159265;
					waves.push_back({ f * std::cos(a), f * std::sin(a), u(rng) * 6.2831853, 0.02 / std::sqrt(f) });
				}
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
					{
						double v;
						if (y < sky)
							v = std::round((0.35 + 0.25 * y / static_cast<double>(sky)) * 255.0) / 255.0;   // 8-bit steps
						else
						{
							v = 0.45;
							for (const Wave& wv : waves) v += wv.amp * std::cos(6.2831853 * (wv.fx * x + wv.fy * y) + wv.phase);
						}
						master[static_cast<size_t>(y) * w + x] = (std::min)(0.95, (std::max)(0.05, v));
					}
			}
			auto toCodes = [](const std::vector<double>& v) {
				std::vector<uint16_t> c(v.size());
				for (size_t i = 0; i < v.size(); ++i) c[i] = static_cast<uint16_t>(std::lround(64.0 + v[i] * 876.0));   // limited range
				return c;
			};
			// The player's 2x Lanczos-3 (separable).
			std::vector<double> up(static_cast<size_t>(w) * 2 * h * 2);
			{
				auto lanczos = [](double x) { x = std::fabs(x); if (x < 1e-9) return 1.0; if (x >= 3.0) return 0.0;
					const double px = 3.14159265358979 * x; return 3.0 * std::sin(px) * std::sin(px / 3.0) / (px * px); };
				std::vector<double> rows(static_cast<size_t>(w) * 2 * h);
				auto line = [&](const double* src, int n, int stride, double* dst, int dstStride) {
					for (int o = 0; o < 2 * n; ++o)
					{
						const double centre = (o + 0.5) / 2.0 - 0.5;
						double sum = 0.0, wsum = 0.0;
						for (int k = static_cast<int>(std::floor(centre)) - 2; k <= static_cast<int>(std::floor(centre)) + 3; ++k)
						{
							const int kk = (std::min)(n - 1, (std::max)(0, k));
							const double wt = lanczos(centre - k);
							sum += wt * src[static_cast<size_t>(kk) * stride];
							wsum += wt;
						}
						dst[static_cast<size_t>(o) * dstStride] = sum / wsum;
					}
				};
				for (int y = 0; y < h; ++y) line(&master[static_cast<size_t>(y) * w], w, 1, &rows[static_cast<size_t>(y) * 2 * w], 1);
				for (int x = 0; x < 2 * w; ++x) line(&rows[x], h, 2 * w, &up[x], 2 * w);
			}
			for (double& v : up) v = (std::min)(1.0, (std::max)(0.0, v));
			const std::vector<uint16_t> masterCodes = toCodes(master), upCodes = toCodes(up);
			const int savedW = g_harnessWidth, savedH = g_harnessHeight, savedWW = g_harnessWindowWidth, savedWH = g_harnessWindowHeight;
			const std::vector<std::string> savedShaders = g_harnessShaderProfiles;
			g_harnessWindowWidth = 3840;
			g_harnessWindowHeight = 2160;
			// TD-12: RAII guards for shader dir and isolated shader cache (via g_harnessShaderCacheName),
			// pre-warm 1080 rebase + FSRCNNX, retryRefusedCapture = true, directional physics, and negative control.
			const std::string here = Here();
			ScopedEnvVar shaderDirEnv("VP_TEST_SHADER_DIR", here.substr(0, here.size() - 1));
			ScopedHarnessShaderCache shaderCache("vp-rebase-deband-cnn-cache");
			FramePlan plan;
			plan.captureAtSeconds = 3.0;
			plan.retryRefusedCapture = true;
			plan.step = [](int) { return FrameStep{ true, 0, 0 }; };
			auto load = [](const std::string& json, int& lw, int& lh) {
				return LoadCaptureGreenR10(json, lw, lh);
			};
			const std::string cnnShader =
				"[shader.standard]\ntype: multi\nlabel: Off\n"
				"[shader.standard.cnn]\nshader_type: custom\nlabel: FSRCNNX\nstage: pre_resize\norder: 10\nglsl_file: FSRCNNX_x2_16-0-4-1.glsl\n";
			struct Variant { const char* name; std::string extra; bool cnn; };
			const Variant variants[] = {
				{ "plain", "deband_vp: off\nadaptive_upscale: off\n", false },
				{ "VP deband", "deband_vp: on\nadaptive_upscale: off\n", false },
				{ "VP deband + CNN + blend", "deband_vp: on\nadaptive_upscale: on\n", true } };
			// Pre-warm the 1080 rebase + standard.cnn shader cache before timed variant captures.
			{
				g_harnessWidth = 2 * w;
				g_harnessHeight = 2 * h;
				g_harnessLumaPicture = upCodes;
				g_harnessShaderProfiles = { "standard.cnn" };
				FramePlan warmPlan = plan;
				warmPlan.captureAtSeconds = -1.0;
				const std::string warmExtra = "source_resolution: 1080\n[vprenderer.Default]\ndithering: off\ndeband: off\n"
					"deband_vp: on\nadaptive_upscale: on\n" + cnnShader;
				(void)Run(VideoFrameEncoding::V210, "gpu", 30.0, false, warmExtra, false, &warmPlan, "Re-base: factor", 3.0);
			}
			auto capture = [&](bool source4k, bool forceNative, const Variant& v, int& cw, int& ch, RunResult& outRun) {
				g_harnessWidth = source4k ? 2 * w : w;
				g_harnessHeight = source4k ? 2 * h : h;
				g_harnessLumaPicture = source4k ? upCodes : masterCodes;
				g_harnessShaderProfiles.clear();
				if (v.cnn) g_harnessShaderProfiles.push_back("standard.cnn");
				const std::string srcRes = (source4k && !forceNative) ? "source_resolution: 1080\n" : "source_resolution: native\n";
				const std::string extra = srcRes +
					"[vprenderer.Default]\ndithering: off\ndeband: off\n" + v.extra + (v.cnn ? cnnShader : std::string());
				outRun = Run(VideoFrameEncoding::V210, "gpu", 4.5, false, extra, false, &plan);
				for (const std::string& line : outRun.log)
					if (line.find("Re-base:") != std::string::npos || line.find("Re-base kernel") != std::string::npos ||
						line.find("VP deband") != std::string::npos || line.find("Adaptive upscale") != std::string::npos ||
						line.find("rejected") != std::string::npos)
						Logger::WriteMessage(("    " + line + "\n").c_str());
				Assert::IsTrue(outRun.presented, (L"TD-12: variant must present\n" + outRun.Tail()).c_str());
				Assert::AreEqual(std::string("Fallbacks engaged: none"), outRun.fallbacksStatus,
					(L"TD-12: unexpected fallback on variant: " + std::wstring(outRun.fallbacksStatus.begin(), outRun.fallbacksStatus.end())).c_str());
				if (source4k && !forceNative)
					Assert::IsTrue(outRun.Logged("Re-base: factor"), (L"TD-12: 4K re-based variant did not log Re-base: factor\n" + outRun.Tail()).c_str());
				if (v.cnn)
					Assert::IsTrue(g_harnessShadersSelected, L"TD-12: FSRCNNX standard.cnn shader profile was not selected");
				Assert::IsFalse(outRun.captureMetadata.empty(), (L"capture written\n" + outRun.Tail()).c_str());
				const std::vector<int> img = load(outRun.captureMetadata, cw, ch);
				Assert::IsTrue(cw == 3840 && ch == 2160,
					(L"TD-12: expected 3840x2160 capture, got " + std::to_wstring(cw) + L"x" + std::to_wstring(ch)).c_str());
				return img;
			};
			std::vector<int> refPlain, gotPlain, gotDeband, gotCnnBlend;
			double ePicPlain = 0.0, ePicCnnBlend = 0.0;
			double bandPlain = 0.0, bandDeband = 0.0;
			auto computeMetrics = [](const std::vector<int>& ref, const std::vector<int>& got, int aw, int ah,
				double& outEPic, double& outESky, double& outBandRef, double& outBandGot) {
				const int skyOut = ah / 4;
				double ePic = 0.0, eSky = 0.0;
				long nPic = 0, nSky = 0;
				auto bandEdges = [&](const std::vector<int>& c) {
					long edges = 0, count = 0;
					for (int y = 8; y < skyOut - 8; ++y)
						for (int x = 16; x < aw - 16; x += 4)
						{
							edges += std::abs(c[static_cast<size_t>(y) * aw + x] - c[static_cast<size_t>(y - 1) * aw + x]) >= 3 ? 1 : 0;
							++count;
						}
					return count ? 100.0 * edges / count : 0.0;
				};
				for (int y = 8; y < ah - 8; ++y)
					for (int x = 16; x < aw - 16; x += 2)
					{
						const double e = static_cast<double>(got[static_cast<size_t>(y) * aw + x] - ref[static_cast<size_t>(y) * aw + x]);
						if (y < skyOut - 8) { eSky += e * e; ++nSky; }
						else if (y > skyOut + 24) { ePic += e * e; ++nPic; }
					}
				outEPic = std::sqrt(ePic / (std::max)(1L, nPic));
				outESky = std::sqrt(eSky / (std::max)(1L, nSky));
				outBandRef = bandEdges(ref);
				outBandGot = bandEdges(got);
			};
			for (size_t vi = 0; vi < 3; ++vi)
			{
				const Variant& v = variants[vi];
				int aw = 0, ah = 0, bw = 0, bh = 0;
				RunResult refRun, gotRun;
				const std::vector<int> ref = capture(false, false, v, aw, ah, refRun);
				const std::vector<int> got = capture(true, false, v, bw, bh, gotRun);
				Assert::IsTrue(!ref.empty() && aw == bw && ah == bh, L"two captures of one size");
				double ePic = 0.0, eSky = 0.0, bRef = 0.0, bGot = 0.0;
				computeMetrics(ref, got, aw, ah, ePic, eSky, bRef, bGot);
				char line[300];
				snprintf(line, sizeof(line), "%-26s re-based vs the 1080 master through the same chain: picture %.2f codes RMS, sky %.2f; sky band edges: reference %.2f%%, re-based %.2f%%\n",
					v.name, ePic, eSky, bRef, bGot);
				Logger::WriteMessage(line);
				if (vi == 0) { refPlain = ref; gotPlain = got; ePicPlain = ePic; bandPlain = bGot; }
				else if (vi == 1) { gotDeband = got; bandDeband = bGot; }
				else if (vi == 2) { gotCnnBlend = got; ePicCnnBlend = ePic; }
			}
			// TD-12 directional physics assertions:
			Assert::IsTrue(bandDeband < bandPlain,
				(L"TD-12: VP deband must measurably reduce quantized sky band edges (deband=" +
					std::to_wstring(bandDeband) + L"% vs plain=" + std::to_wstring(bandPlain) + L"%)").c_str());
			Assert::IsTrue(gotCnnBlend != gotDeband,
				L"TD-12: FSRCNNX CNN blend output must differ from VP deband alone");
			Assert::IsTrue(ePicCnnBlend <= ePicPlain + 4.0,
				(L"TD-12: CNN blend must preserve fine picture texture (ePicCnnBlend=" +
					std::to_wstring(ePicCnnBlend) + L" vs ePicPlain=" + std::to_wstring(ePicPlain) + L")").c_str());
			// TD-12 same-input negative control: identical quantized 4K plate with source_resolution: native + deband_vp: off.
			{
				int nw = 0, nh = 0;
				RunResult negRun;
				const std::vector<int> noRebaseNoDeband = capture(true, true, variants[0], nw, nh, negRun);
				double ePicNeg = 0.0, eSkyNeg = 0.0, bRefNeg = 0.0, bGotNeg = 0.0;
				computeMetrics(refPlain, noRebaseNoDeband, nw, nh, ePicNeg, eSkyNeg, bRefNeg, bGotNeg);
				Assert::IsTrue(bGotNeg >= bandPlain || bGotNeg > bandDeband,
					L"TD-12 negative control: native un-debanded 4K plate must retain sky band edges");
				Assert::IsTrue(ePicNeg > ePicCnnBlend,
					(L"TD-12 negative control: un-rebased 4K plate picture RMS (" + std::to_wstring(ePicNeg) +
						L") must exceed re-based CNN-blend RMS (" + std::to_wstring(ePicCnnBlend) + L")").c_str());
			}
			g_harnessLumaPicture.clear();
			g_harnessWidth = savedW; g_harnessHeight = savedH;
			g_harnessWindowWidth = savedWW; g_harnessWindowHeight = savedWH;
			g_harnessShaderProfiles = savedShaders;
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(VpDebanderRunsThroughTheRenderer)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VpDebanderRunsThroughTheRenderer)
		{
			const HarnessScope harnessScope;
			// Stage 12 §2b/§2d (owner 2026-10-15): VP's debander through the
			// renderer - on its own, with the de-judder (vectors held), and on a
			// re-based source; never a failure; off is the default.
			if (!RequireHardwareOrSkip("VpDebanderRunsThroughTheRenderer")) return;
			const int savedW = g_harnessWidth, savedH = g_harnessHeight;
			g_harnessWidth = 3840;
			g_harnessHeight = 2160;
			struct Case { const char* extra; bool film; const wchar_t* name; };
			for (const Case& c : { Case{ "deband_vp: on\n", false, L"on" },
				Case{ "deband_vp: on\ndejudder_strength: 0.25\n", true, L"on with the de-judder" },
				Case{ "deband_vp: on\nsource_resolution: 1080\n", false, L"on, re-based" },
				Case{ "deband_vp: auto\nlow_bitrate_handling: on\n", false, L"auto, low-bitrate on" } })
			{
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 3.0, c.film, c.extra);
				Assert::IsTrue(r.presented, (std::wstring(c.name) + L": frames presented\n" + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("VP deband: threshold"), (std::wstring(c.name) + L": the debander ran\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("VP deband failed"), (std::wstring(c.name) + L": no failure\n" + r.Tail()).c_str());
			}
			{
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 2.0);
				Assert::IsFalse(r.Logged("VP deband: threshold"), (L"default: off\n" + r.Tail()).c_str());
			}
			g_harnessWidth = savedW;
			g_harnessHeight = savedH;
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(MotionEnginesCoexistWithVpShaders)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MotionEnginesCoexistWithVpShaders)
		{
			const HarnessScope harnessScope;
			// v1.4.02 merge (owner 2026-10-15): libplacebo's smooth motion (Bill's)
			// and VP's motion handling are one or the other (motion_engine), and
			// VP's shaders keep working with either: the sigma-delta dither, the
			// SSIM downscaler with the adaptive blend, the de-judder settings. Off
			// the screen: the harness gives the renderer the monitor's refresh rate
			// as the app does.
			if (!RequireHardwareOrSkip("MotionEnginesCoexistWithVpShaders")) return;
			const std::string shaders =
				"[shader.standard]\ntype: multi\nlabel: Off\n"
				"[shader.standard.ssim_downscaler]\nshader_type: custom\nlabel: SSimDownscaler\nstage: post_resize\norder: 20\nglsl_file: SSimDownscaler.glsl\n"
				"[shader.standard.sigma_delta]\nshader_type: custom\nlabel: Temporal sigma-delta\nstage: post_resize\norder: 90\nglsl_file: Temporal sigma-delta.glsl\n";
			g_harnessShaderProfiles = { "standard.ssim_downscaler", "standard.sigma_delta" };
			struct Case { const char* name; bool film; const char* profile; const char* motion; bool smooth; };
			const Case cases[] = {
				{ "23.976p, smooth motion selected", true, "dejudder_strength: 0.25\nadaptive_downscale: on\n",
					"motion_engine: smooth_motion\nsmooth_motion: always\n", true },
				{ "23.976p, VP selected", true, "dejudder_strength: 0.25\nadaptive_downscale: on\n",
					"motion_engine: vp\nsmooth_motion: always\n", false },
				{ "23.976p, auto with only smooth motion set", true, "adaptive_downscale: on\n",
					"smooth_motion: always\n", true },
				{ "59.94p, smooth motion selected", false, "adaptive_downscale: on\n",
					"motion_engine: smooth_motion\nsmooth_motion: always\n", true } };
			int failures = 0;
			for (const Case& c : cases)
			{
				const std::string extra = std::string(c.profile) + "[vprenderer.motion]\n" + c.motion + shaders;
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 5.0, c.film, extra);
				const std::wstring name(c.name, c.name + strlen(c.name));
				Logger::WriteMessage((std::string(c.name) + ": shaders selected " + (g_harnessShadersSelected ? "yes" : "no")).c_str());
				for (const std::string& line : r.log)
					if (line.find("Motion engine:") != std::string::npos || line.find("Motion: smooth motion mixing") != std::string::npos ||
						line.find("De-judder: smooth motion") != std::string::npos || line.find("Sigma-delta vectors") != std::string::npos)
						Logger::WriteMessage(("   " + line).c_str());
				Assert::IsTrue(g_harnessShadersSelected, (name + L": the shaders were selected\n" + r.Tail()).c_str());
				Assert::IsTrue(r.presented, (name + L": frames presented\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("extra render failed") || r.Logged("extra present failed"),
					(name + L": no render failure\n" + r.Tail()).c_str());
				if (c.smooth)
				{
					Assert::IsTrue(r.Logged("Motion engine: libplacebo smooth motion"), (name + L": smooth motion is the engine\n" + r.Tail()).c_str());
					Assert::IsTrue(r.Logged("Motion: smooth motion mixing on"), (name + L": frames were mixed\n" + r.Tail()).c_str());
					Assert::IsFalse(r.Logged("De-judder: active"), (name + L": the de-judder never active\n" + r.Tail()).c_str());
					// vector_demand: analysis vectors may run under smooth motion (owner-agreed); no VP synthesis.
					const std::string synthesis = r.VpMotionSynthesisViolations();
					Assert::IsTrue(synthesis.empty(), (name + L": no VP motion synthesis: " + std::wstring(synthesis.begin(), synthesis.end()) + L"\n" + r.Tail()).c_str());
				}
				else
				{
					Assert::IsTrue(r.Logged("Motion engine: VP"), (name + L": VP is the engine\n" + r.Tail()).c_str());
					Assert::IsFalse(r.Logged("Motion: smooth motion mixing on"), (name + L": no mixing\n" + r.Tail()).c_str());
					Assert::IsTrue(r.Logged("De-judder: motion estimated"), (name + L": the de-judder ran\n" + r.Tail()).c_str());
				}
				// The crash state's LED line (no LED drive configured here).
				Assert::AreEqual(std::string("off"), r.ledStatus, (name + L": the LED drive status line").c_str());
				failures += r.presented ? 0 : 1;
			}
			g_harnessShaderProfiles.clear();
			Assert::AreEqual(0, failures);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(EarlyUploadRunsThroughTheRenderer)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EarlyUploadRunsThroughTheRenderer)
		{
			const HarnessScope harnessScope;
			// capture_upload: early (owner 2026-10-15, experimental): frames uploaded
			// on the conversion thread are read by the render (V210 and 12-bit RGB,
			// both capture paths' raw route), and the 24p de-judder's next frames
			// come from the same early textures. Each run logs how many frames were
			// read early at teardown.
			if (!RequireHardwareOrSkip("EarlyUploadRunsThroughTheRenderer")) return;
			struct Case { VideoFrameEncoding encoding; bool film; const char* extra; const wchar_t* name; };
			for (const Case& c : { Case{ VideoFrameEncoding::V210, false, "capture_upload: early\n", L"V210 early" },
				Case{ VideoFrameEncoding::R12B, false, "capture_upload: early\n", L"R12B early" },
				Case{ VideoFrameEncoding::V210, true, "capture_upload: early\ndejudder_strength: 0.25\n", L"film V210 early" },
				Case{ VideoFrameEncoding::R12B, true, "capture_upload: early\ndejudder_strength: 0.25\n", L"film R12B early" } })
			{
				const RunResult r = Run(c.encoding, "gpu", c.film ? 5.0 : 3.0, c.film, c.extra);
				Assert::IsTrue(r.Logged("Early upload: on"), (std::wstring(c.name) + L": the pool opened\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("Early upload: not available"), (std::wstring(c.name) + L": available\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("GPU unpack failed"), (std::wstring(c.name) + L": no unpack failure\n" + r.Tail()).c_str());
				Assert::IsTrue(r.presented, (std::wstring(c.name) + L": frames presented\n" + r.Tail()).c_str());
				if (c.film)
					Assert::IsTrue(r.Logged("De-judder: motion estimated"), (std::wstring(c.name) + L": the de-judder estimated\n" + r.Tail()).c_str());
				// The CPU analysis keeps reading the captured frame (the early upload
				// copies it to the GPU; the original stays the CPU's).
				Assert::IsFalse(r.Logged("Alpha analysis unavailable"), (std::wstring(c.name) + L": the CPU analysis ran\n" + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("Alpha raw-frame analysis: the CPU reads the captured frame"),
					(std::wstring(c.name) + L": the CPU analysis read the captured frame\n" + r.Tail()).c_str());
				bool readEarly = false;
				for (const std::string& line : r.log)
					if (line.find("Capture raw route") != std::string::npos)
						Logger::WriteMessage(line.c_str());
					else if (line.find("Early upload: closed") != std::string::npos)
					{
						Logger::WriteMessage(line.c_str());
						readEarly = line.find("(0 frames read early") == std::string::npos;
					}
				Assert::IsTrue(readEarly, (std::wstring(c.name) + L": frames were read early\n" + r.Tail()).c_str());
			}
			// Default (capture_upload auto): the pool opens (early upload in every mode, VRAM-guarded).
			{
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 2.0);
				Assert::IsTrue(r.Logged("Early upload: on"), (L"default: the pool opened\n" + r.Tail()).c_str());
			}
			// capture_upload: render - the pool never opens; the render uploads.
			{
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 2.0, false, "capture_upload: render\n");
				Assert::IsFalse(r.Logged("Early upload: on"), (L"render: no early upload\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("Alpha analysis unavailable"), (L"render: the CPU analysis ran\n" + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("Alpha raw-frame analysis: the CPU reads the captured frame"),
					(L"render: the CPU analysis read the captured frame\n" + r.Tail()).c_str());
				Assert::IsTrue(r.presented, (L"render: frames presented\n" + r.Tail()).c_str());
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(EarlyUploadAndTheOpticalFlowProducerTogether)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EarlyUploadAndTheOpticalFlowProducerTogether)
		{
			const HarnessScope harnessScope;
			// Part B1 (T1): hardened — pre-rendered timed source (B0), warm shaders first, >= 20 s after warm-up
			// at 1080p and 4K, v210 AND DV tunnel, early upload on and off; requires >= 80% NVIDIA pairs used when ahead=on.
			if (!RequireHardwareOrSkip("EarlyUploadAndTheOpticalFlowProducerTogether")) return;
			const int savedW = g_harnessWidth, savedH = g_harnessHeight;
			// Warm shaders once before measurement legs.
			{
				g_harnessWidth = 3840; g_harnessHeight = 2160;
				FramePlan warm; warm.rateNumerator = 24000; warm.preRenderCount = 8;
				(void)Run(VideoFrameEncoding::V210, "gpu", 3.0, true, "dejudder_strength: 0.25\ncapture_upload: early\n", false, &warm);
			}
			int failures = 0;
			struct MatrixLeg { const char* label; int w; int h; bool dv; bool early; bool ahead; };
			const MatrixLeg legs[] = {
				{ "4K v210 early=off ahead=off", 3840, 2160, false, false, false },
				{ "4K v210 early=off ahead=on",  3840, 2160, false, false, true },
				{ "4K v210 early=on  ahead=on",  3840, 2160, false, true,  true },
				{ "4K v210 early=on  ahead=off", 3840, 2160, false, true,  false },
				{ "1080p v210 early=on ahead=on", 1920, 1080, false, true, true },
				{ "4K DV early=on ahead=on",     3840, 2160, true,  true,  true },
				{ "1080p DV early=on ahead=on",  1920, 1080, true,  true,  true },
			};
			for (const MatrixLeg& leg : legs)
			{
				g_harnessWidth = leg.w;
				g_harnessHeight = leg.h;
				g_harnessDolbyVision = leg.dv;
				g_harnessDvFrames.clear();
				if (leg.dv)
					g_harnessDvFrames = BuildPreRenderedDvTunnelFrames(leg.w, leg.h, 12, false, 8);
				std::string extra = "dejudder_strength: 0.25\n";
				extra += leg.early ? "capture_upload: early\n" : "capture_upload: render\n";
				extra += leg.ahead ? "motion_ahead_frames: 4\n" : "motion_ahead_frames: 0\n";
				if (leg.dv)
					extra += "dv_tunnel_gpu_unpack: on\n";
				FramePlan plan;
				plan.rateNumerator = 24000;
				plan.rateDenominator = 1001;
				plan.preRenderCount = 12;
				plan.enforceSourceOnTime = true;
				g_harnessDelayBudgetMs = 250;
				g_harnessQueueCapacity = 16;
				const RunResult r = Run(leg.dv ? VideoFrameEncoding::R210 : VideoFrameEncoding::V210,
					"gpu", leg.ahead ? 28.0 : 8.0, true, extra, false, &plan);
				g_harnessDelayBudgetMs = 0;
				g_harnessDolbyVision = false;
				g_harnessDvFrames.clear();
				const AheadPairMetrics m = ParseAheadPairMetrics(r);
				char msg[384];
				std::snprintf(msg, sizeof(msg),
					"T1 [%s]: used=%llu missed=%llu share=%.1f%% p1Def=%llu maxLate=%.2f/%.2f ms waitSlot(early=%llu rel=%llu pin=%llu own=%llu)\n  presentation: %s\n",
					leg.label, m.taken, m.missed, m.shareUsedPct(), m.p1Deferred,
					r.maxSourceLatenessMs, 0.5 * r.sourcePeriodMs,
					m.waitTooEarly, m.waitReleasePending, m.waitPinned, m.waitOwnerForm,
					r.presentationStatus.c_str());
				Logger::WriteMessage(msg);
				AssertSourceKeptTime(r, HarnessWide(leg.label).c_str());
				bool readEarly = !leg.early;
				for (const std::string& line : r.log)
					if (line.find("Early upload: closed") != std::string::npos)
						readEarly = line.find("(0 frames read early") == std::string::npos;
				const bool pairsOk = !leg.ahead || (m.taken + m.missed > 0 && m.shareUsedPct() >= 80.0);
				const bool ok = r.presented && !r.Logged("GPU unpack failed") && !r.Logged("Early upload: not available") &&
					readEarly && !r.Logged("producer stopped") && r.Logged("De-judder: motion estimated") &&
					(!leg.ahead || r.Logged("Motion ahead: engaged")) && pairsOk;
				if (!ok) { ++failures; Logger::WriteMessage((std::string("  FAILED: ") + leg.label + "\n").c_str()); }
			}
			// The low-latency path at 60 Hz (competitive: no frame queued ahead).
			g_harnessWidth = 3840; g_harnessHeight = 2160;
			FramePlan plan60;
			plan60.rateNumerator = 60000;
			plan60.preRenderCount = 12;
			plan60.enforceSourceOnTime = true;
			plan60.step = [](int) { return FrameStep{ true, 0, 0 }; };
			g_harnessApplySnapshot = true;
			for (const bool early : { false, true })
			{
				const std::string extra = std::string(early ? "capture_upload: early\n" : "capture_upload: render\n") +
					"[queue.Low_Latency]\nqueue_size: 4\ntarget_frames: 1\n";
				g_harnessQueueTarget = 1;
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 6.0, false, extra, false, &plan60);
				g_harnessQueueTarget = 0;
				AssertSourceKeptTime(r, early ? L"low latency 60Hz early=on" : L"low latency 60Hz early=off");
				bool readEarly = !early;
				for (const std::string& line : r.log)
					if (line.find("Early upload: closed") != std::string::npos)
						readEarly = line.find("(0 frames read early") == std::string::npos;
				if (!r.presented || r.Logged("GPU unpack failed") || !readEarly || r.Logged("Motion ahead: engaged"))
				{
					++failures;
					Logger::WriteMessage((std::string("  FAILED: low latency 60 Hz early=") + (early ? "on" : "off") + "\n").c_str());
				}
			}
			g_harnessApplySnapshot = false;
			g_harnessWidth = savedW;
			g_harnessHeight = savedH;
			Assert::AreEqual(0, failures, L"T1: early upload + optical-flow producer must achieve >= 80% NVIDIA pairs across 1080p/4K v210/DV");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(NativeRgbIngestRunsThroughTheRenderer)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NativeRgbIngestRunsThroughTheRenderer)
		{
			const HarnessScope harnessScope;
			// Roadmap item 2 (owner 2026-10-15): DeckLink 12-bit RGB (both byte
			// orders) and r210 reach the renderer as native RGB, unpacked on the
			// GPU, on the standard capture path as well as the gpu one; with
			// native_rgb_ingest: off the CPU conversion as before.
			if (!RequireHardwareOrSkip("NativeRgbIngestRunsThroughTheRenderer")) return;
			const std::string failed = "Native RGB ingest: the GPU unpack failed";
			struct Case { VideoFrameEncoding encoding; const char* path; const char* line; };
			for (const Case& c : { Case{ VideoFrameEncoding::R12B, "standard", "Native RGB ingest: R12B unpacked on the GPU" },
				Case{ VideoFrameEncoding::R12L, "gpu", "Native RGB ingest: R12L unpacked on the GPU" },
				Case{ VideoFrameEncoding::R210, "standard", "Native RGB ingest: r210 unpacked on the GPU" },
				Case{ VideoFrameEncoding::R10b, "standard", "Native RGB ingest: R10b unpacked on the GPU" },
				Case{ VideoFrameEncoding::R10l, "gpu", "Native RGB ingest: R10l unpacked on the GPU" },
				Case{ VideoFrameEncoding::ARGB_8BIT, "standard", "Native RGB ingest: ARGB unpacked on the GPU" },
				Case{ VideoFrameEncoding::BGRA_8BIT, "standard", "Native RGB ingest: BGRA unpacked on the GPU" } })
			{
				const RunResult r = Run(c.encoding, c.path, 2.0);
				const std::wstring name = std::wstring(c.line, c.line + strlen(c.line));
				Assert::IsTrue(r.created, (name + L": renderer not created\n" + r.Tail()).c_str());
				Assert::IsTrue(r.Logged(c.line), (name + L": the native path ran\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged(failed), (name + L": no fallback\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("Alpha conversion failed"), (name + L": no conversion failure\n" + r.Tail()).c_str());
				Assert::IsTrue(r.presented, (name + L": frames presented\n" + r.Tail()).c_str());
			}
			// native_rgb_ingest: off: 8-bit ARGB (e.g. a receiver's 8-bit RGB
			// 4:4:4) and BGRA on libplacebo's native upload (Bill's path, unchanged).
			struct Existing { VideoFrameEncoding encoding; const char* label; };
			std::string existingFailures;
			for (const Existing& c : { Existing{ VideoFrameEncoding::ARGB_8BIT, "ingress=Native ARGB -> RGB" },
				Existing{ VideoFrameEncoding::BGRA_8BIT, "ingress=Native BGRA -> RGB" } })
			{
				// Every format tried; the failures listed together.
				const RunResult r = Run(c.encoding, "standard", 2.0, false, "native_rgb_ingest: off\n");
				const bool ok = r.presented && r.Logged(c.label) && !r.Logged("Native RGB ingest:") && !r.Logged("Alpha conversion failed") &&
					!r.Logged("Failed picking any compatible texture format");
				Logger::WriteMessage((std::string("existing native RGB ") + c.label + ": " + (ok ? "presented" : "NOT presented") +
					" (presented " + std::to_string(r.presented) + ", native label " + std::to_string(r.Logged(c.label)) +
					", new unpack " + std::to_string(r.Logged("Native RGB ingest:")) + ")\n").c_str());
				if (!ok)
					for (const std::string& line : r.log)
						if (line.find("RGB") != std::string::npos || line.find("onversion") != std::string::npos ||
							line.find("profile") != std::string::npos)
							Logger::WriteMessage(("    " + line).c_str());
				if (!ok)
					existingFailures += std::string(c.label) + "; ";
			}
			Assert::IsTrue(existingFailures.empty(), (L"existing native RGB formats not presented: " +
				std::wstring(existingFailures.begin(), existingFailures.end())).c_str());
			// Off: the CPU conversion, the native path never runs (R10b/R10l too:
			// the P010 formatter, now that libplacebo's upload cannot take them).
			for (const VideoFrameEncoding e : { VideoFrameEncoding::R10b, VideoFrameEncoding::R10l })
			{
				const RunResult r = Run(e, "standard", 2.0, false, "native_rgb_ingest: off\n");
				Assert::IsFalse(r.Logged("Native RGB ingest:"), (L"R10 off: no native path\n" + r.Tail()).c_str());
				Assert::IsTrue(r.presented, (L"R10 off: frames presented (CPU conversion)\n" + r.Tail()).c_str());
			}
			{
				const RunResult r = Run(VideoFrameEncoding::R12B, "standard", 2.0, false, "native_rgb_ingest: off\n");
				Assert::IsFalse(r.Logged("Native RGB ingest:"), (L"off: no native path\n" + r.Tail()).c_str());
				Assert::IsTrue(r.presented, (L"off: frames presented\n" + r.Tail()).c_str());
			}
			// 23.976p with the de-judder on (roadmap item 2): on RGB the matcher runs
			// on the unpack's luma, its next and ahead frames unpacked luma-only,
			// with the rendered warp (the default) - 12-bit RGB and 8-bit ARGB (a
			// receiver's RGB 4:4:4). With the source warp it holds (RGB capture).
			for (const VideoFrameEncoding e : { VideoFrameEncoding::R12B, VideoFrameEncoding::ARGB_8BIT })
			{
				const std::wstring name = e == VideoFrameEncoding::R12B ? L"film R12B" : L"film ARGB";
				const RunResult r = Run(e, "standard", 5.0, true, "dejudder_strength: 0.25\n");
				Assert::IsTrue(r.Logged("Native RGB ingest:"), (name + L": the native path ran\n" + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("De-judder: motion estimated"), (name + L": the de-judder estimated on RGB\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("uploading the next frame failed"), (name + L": the next frames unpacked\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("de-judder frame's GPU unpack failed"), (name + L": no next-frame unpack failure\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("Capture path gpu: the GPU unpack failed"), (name + L": the V210/UYVY unpack untouched\n" + r.Tail()).c_str());
				Assert::IsTrue(r.presented, (name + L": frames presented\n" + r.Tail()).c_str());
				for (const std::string& line : r.log)
					if (line.find("De-judder") != std::string::npos)
						Logger::WriteMessage(line.c_str());
			}
			{
				const RunResult r = Run(VideoFrameEncoding::R12B, "standard", 3.0, true,
					"dejudder_strength: 0.25\ndejudder_warp_stage: source\n");
				Assert::IsTrue(r.Logged("De-judder: RGB capture"), (L"film R12B, source warp: holds (RGB capture)\n" + r.Tail()).c_str());
				// vector_demand: the analysis consumers may estimate on the unpack's luma; the de-judder holds.
				const std::string synthesis = r.VpMotionSynthesisViolations();
				Assert::IsTrue(synthesis.empty(), (L"film R12B, source warp: no de-judder synthesis: " + std::wstring(synthesis.begin(), synthesis.end()) + L"\n" + r.Tail()).c_str());
				Assert::IsTrue(r.presented, (L"film R12B, source warp: frames presented\n" + r.Tail()).c_str());
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DolbyVisionGpuUnpackMatchesTheCpuUnpackThroughTheRenderer)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DolbyVisionGpuUnpackMatchesTheCpuUnpackThroughTheRenderer)
		{
			const HarnessScope harnessScope;
			// dv_tunnel_gpu_unpack (owner 2026-10-16): a synthetic 1080p23.976 DV
			// tunnel (sender picture + CRC-valid DM) through the renderer. The
			// presented codes (VP-0133 raw_r10_sha256 of a still picture, dither and
			// deband off) are identical with the GPU unpack off, on, and on with the
			// GPU unpack forced to fail (VP_TEST_DV_UNPACK_FAIL=1: the CPU fallback).
			// Then a stream that loses its DM packets (CRC damaged) goes black in
			// every mode and comes back. Hardware only.
			if (!RequireHardwareOrSkip("DolbyVisionGpuUnpackMatchesTheCpuUnpackThroughTheRenderer")) return;
			const int savedW = g_harnessWidth, savedH = g_harnessHeight;
			g_harnessWidth = 1920;
			g_harnessHeight = 1080;
			// The pictures: 0 = a tunnel picture with CRC-valid DM, 1 = the same
			// with every copy of the first packet damaged (no trusted header).
			Tests::DvSender::SenderPicture picture(false, 1920, 1080);
			for (size_t i = 0; i < picture.intensity.size(); ++i)
			{
				// A smooth picture (intensity ramp, near-neutral chroma) so the
				// render is meaningful; the sender embeds the DM's parity bits.
				const size_t x = i % 1920, y = i / 1920;
				picture.intensity[i] = static_cast<uint16_t>(256 + (x * 3000) / 1920 + (y & 63));
				picture.chroma[i] = static_cast<uint16_t>(2048 + ((x / 8 + y / 8) & 255) - 128);
				picture.Pack(i);
			}
			picture.Embed(Tests::DvSender::Packetize(Tests::DvSender::DmBody()));
			Tests::DvSender::SenderPicture damaged = picture;
			damaged.CorruptAllCopies(0);
			{
				// PKG-INA1 fixture precondition (CPU): after the lock, the production formatter finds no CRC-valid header in
				// the damaged picture (bit 17 of all three copies flipped: every copy and the 2-of-3 vote fail the CRC), so
				// requiresBlackFrame is set and RenderLocked must present it black. If this holds and "presenting black" is
				// missing below, the damaged frames did not reach the formatter after its lock: not a fixture fault.
				VpvDolbyVisionTunnelFormatter formatter;
				formatter.OnVideoState(picture.state);
				formatter.AnalyzeFrame(VideoFrame(picture.input.data(), 1, 0, nullptr));
				const VpvDolbyVisionMetadata locked = formatter.GetVpvDolbyVisionMetadata();
				Assert::IsTrue(locked.valid && !locked.requiresBlackFrame, L"precondition: the sender picture locks");
				formatter.AnalyzeFrame(VideoFrame(damaged.input.data(), 2, 0, nullptr));
				Assert::IsTrue(formatter.GetVpvDolbyVisionMetadata().requiresBlackFrame,
					L"precondition: the damaged picture has no CRC-valid header (black after the lock)");
			}
			g_harnessDolbyVision = true;
			g_harnessDvFrames = { picture.input, damaged.input };
			const std::string settings = "[vprenderer.Default]\ndithering: off\ndeband: off\n";
			const std::string gpuLine = "Dolby Vision RGB tunnel: picture unpacked on the GPU";
			const std::string failLine = "Dolby Vision RGB tunnel: the GPU unpack failed";
			FramePlan still;
			still.rateNumerator = 24000;
			still.captureAtSeconds = 2.5;
			still.step = [](int) { return FrameStep{ true, 0, 0 }; };
			// The first render can stall for seconds while shaders compile (another process on
			// the GPU, a cold cache): the capture is asked again until the renderer accepts it.
			still.retryRefusedCapture = true;
			auto hashOf = [&](const std::string& extra, const wchar_t* name, RunResult& r) {
				r = Run(VideoFrameEncoding::R210, "standard", 3.5, true, extra + settings, false, &still);
				Assert::IsTrue(r.presented, (std::wstring(name) + L": frames presented\n" + r.Tail()).c_str());
				Assert::IsFalse(r.captureMetadata.empty(), (std::wstring(name) + L": capture written\n" + r.Tail()).c_str());
				std::ifstream in(std::wstring(r.captureMetadata.begin(), r.captureMetadata.end()));
				std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
				const size_t k = text.find("\"raw_r10_sha256\": \"");
				Assert::IsTrue(k != std::string::npos, (std::wstring(name) + L": hash in the sidecar").c_str());
				const std::string hash = text.substr(k + 19, 64);
				Logger::WriteMessage((std::string(name, name + wcslen(name)) + ": " + hash + "\n").c_str());
				return hash;
			};
			RunResult off, on, fallback;
			const std::string cpuHash = hashOf("dv_tunnel_gpu_unpack: off\n", L"CPU unpack", off);
			Assert::IsFalse(off.Logged(gpuLine), (L"off: no GPU unpack\n" + off.Tail()).c_str());
			const std::string gpuHash = hashOf("dv_tunnel_gpu_unpack: on\n", L"GPU unpack", on);
			Assert::IsTrue(on.Logged(gpuLine), (L"on: the GPU unpack ran\n" + on.Tail()).c_str());
			Assert::IsFalse(on.Logged(failLine), (L"on: no fallback\n" + on.Tail()).c_str());
			Assert::AreEqual(cpuHash, gpuHash, L"the GPU unpack presents the CPU unpack's codes");
			// dv_trims on: this DM carries no L2 trim, so the stage reports neutral and
			// the picture is unchanged (the wiring, not the maths: DolbyVisionTrimsTests).
			{
				RunResult trims;
				const std::string trimHash = hashOf("dv_tunnel_gpu_unpack: on\ndv_trims: on\n", L"GPU unpack + dv_trims", trims);
				Assert::IsTrue(trims.Logged("Dolby Vision trims (non-certified): neutral: no L2/L8 trim"),
					(L"dv_trims: neutral without L2\n" + trims.Tail()).c_str());
				Assert::AreEqual(cpuHash, trimHash, L"dv_trims without L2: unchanged");
			}
			SetEnvironmentVariableW(L"VP_TEST_DV_UNPACK_FAIL", L"1");
			const std::string fallbackHash = hashOf("dv_tunnel_gpu_unpack: on\n", L"GPU unpack forced to fail", fallback);
			Assert::IsTrue(fallback.Logged(failLine), (L"fail: the fallback ran\n" + fallback.Tail()).c_str());
			Assert::IsFalse(fallback.Logged(gpuLine), (L"fail: no GPU picture\n" + fallback.Tail()).c_str());
			Assert::AreEqual(cpuHash, fallbackHash, L"the CPU fallback presents the same codes");
			// DM loss in every mode: black while the header is untrusted, the
			// picture back after it (never the packed pixels or a stale picture).
			// The damaged window is counted from the first picture the renderer analysed with a
			// CRC-valid header (the DV lock), not from the first frame sent: while the first render
			// stalls (shader compile, a busy GPU) the renderer's queue drops the early frames, and
			// a window counted from the start fell before any lock (no DV lock: SDR passthrough, no
			// black; or the whole run before the first presented frame). The run is long enough
			// for a 5 s start-up stall plus the window and the restore.
			FramePlan loss;
			loss.rateNumerator = 24000;
			loss.step = [lockN = -1](int n) mutable {
				if (n == 0)
					lockN = -1;   // one plan serves the three modes: each run counts from its own lock
				if (lockN < 0)
				{
					std::lock_guard<std::mutex> guard(g_logMutex);
					for (const std::string& line : g_log)
						if (line.find("Dolby Vision RGB tunnel: CRC-validated") != std::string::npos) { lockN = n; break; }
				}
				const int m = lockN < 0 ? 0 : n - lockN;
				return FrameStep{ true, lockN >= 0 && m >= 36 && m < 60 ? 1 : 0, 0 }; };
			for (int mode = 0; mode < 3; ++mode)
			{
				SetEnvironmentVariableW(L"VP_TEST_DV_UNPACK_FAIL", mode == 2 ? L"1" : nullptr);
				const wchar_t* name = mode == 0 ? L"loss, CPU" : mode == 1 ? L"loss, GPU" : L"loss, GPU failing";
				const RunResult r = Run(VideoFrameEncoding::R210, "standard", 12.0, true,
					std::string(mode == 0 ? "dv_tunnel_gpu_unpack: off\n" : "dv_tunnel_gpu_unpack: on\n") + settings, false, &loss);
				{
					// PKG-INA1 diagnosis (written before the checks, so a failing run says where the loss went): how often the
					// formatter (re)locked, reached its loss limit, left for SDR, and the renderer went black / restored.
					const char* keys[] = { "Dolby Vision RGB tunnel: CRC-validated", "pictures without usable metadata",
						"treating source as SDR", "EOS boundary", "Dolby Vision transition: presenting black",
						"Dolby Vision transition: trusted" };
					std::string counts = std::string(name, name + wcslen(name)) + ": log counts";
					for (const char* key : keys)
					{
						const auto hits = std::count_if(r.log.begin(), r.log.end(),
							[key](const std::string& line) { return line.find(key) != std::string::npos; });
						counts += std::string(" | ") + key + " = " + std::to_string(hits);
					}
					Logger::WriteMessage((counts + "\n").c_str());
				}
				Assert::IsTrue(r.presented, (std::wstring(name) + L": frames presented\n" + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("Dolby Vision RGB tunnel: CRC-validated"), (std::wstring(name) + L": the DV lock before the loss window\n" + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("Dolby Vision transition: presenting black"), (std::wstring(name) + L": black on DM loss\n" + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("Dolby Vision transition: trusted DV picture restored"), (std::wstring(name) + L": picture restored\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("Alpha conversion failed"), (std::wstring(name) + L": no conversion failure\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("could not be unpacked on the GPU or the CPU"), (std::wstring(name) + L": no unrecoverable picture\n" + r.Tail()).c_str());
				// PKG-INA1 T3 (no silent fallbacks): while the picture is black for the lost header / DM, the row is
				// listed by the renderer's per-frame call site (PlanOutputs), on one heading line, inside the episode;
				// it is released by the end of the run. This is the only check that PlanOutputs runs on black frames.
				const RunResult::DvBlackEpisode episode = r.LastDvBlackEpisode();
				Logger::WriteMessage((std::string(name, name + wcslen(name)) + ": black episode lines " + std::to_string(episode.begin) +
					".." + std::to_string(episode.black) + ".." + std::to_string(episode.restore) + ", final '" + r.fallbacksStatus + "'\n").c_str());
				Assert::IsTrue(episode.found, (std::wstring(name) + L": a black episode with its restore\n" + r.Tail()).c_str());
				Assert::IsTrue(episode.listed,
					(std::wstring(name) + L": \"Dolby Vision metadata\" listed under Fallbacks engaged while black\n" + r.Tail()).c_str());
				Assert::IsTrue(r.fallbacksStatus.find("Fallbacks engaged") != std::string::npos,
					(std::wstring(name) + L": the final status was read\n" + r.Tail()).c_str());
				const std::wstring finalStatus(r.fallbacksStatus.begin(), r.fallbacksStatus.end());
				Assert::IsTrue(r.fallbacksStatus.find("Dolby Vision metadata") == std::string::npos,
					(std::wstring(name) + L": released after the restore: " + finalStatus).c_str());
			}
			// PKG-INA1 T3 negative control: the clean still-picture runs end with nothing listed for the DM.
			for (const RunResult* clean : { &off, &on })
			{
				const std::wstring cleanStatus(clean->fallbacksStatus.begin(), clean->fallbacksStatus.end());
				Assert::IsTrue(clean->fallbacksStatus.find("Dolby Vision metadata") == std::string::npos,
					(L"clean run: no DM row at the end: " + cleanStatus).c_str());
			}
			SetEnvironmentVariableW(L"VP_TEST_DV_UNPACK_FAIL", nullptr);
			g_harnessDolbyVision = false;
			g_harnessDvFrames.clear();
			g_harnessWidth = savedW;
			g_harnessHeight = savedH;
		}

		// DV loopback (2026-10-17), GPU: the loop pattern (scenes with advance
		// metadata and no_md, an EOS -> SDR -> DV segment, the every-code and
		// ramp pictures; VPV packer -> r210 low8 container) through the
		// renderer with the CPU and the GPU unpack. Both run the whole stream
		// without conversion failures, lock DV, take the EOS SDR passthrough,
		// and present identical codes for a still ramp picture.
		BEGIN_TEST_METHOD_ATTRIBUTE(DvAutotestGpuLoopPatternRendersThroughTheRenderer)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DvAutotestGpuLoopPatternRendersThroughTheRenderer)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("DvAutotestGpuLoopPatternRendersThroughTheRenderer")) return;
			g_harnessWidth = 1920;
			g_harnessHeight = 1080;
			DvLoopback::SequenceConfig config;
			config.width = 1920;
			config.height = 1080;
			config.sceneFrames = 12;
			config.sdrStart = 48;
			config.sdrLength = 24;
			config.period = 96;
			const DvLoopback::PatternSequence sequence(config);
			DvLoopback::ContainerOptions container;
			container.rowBytes = ((1920 + 63) / 64) * 256;
			g_harnessDvFrames.clear();
			for (uint32_t k = 0; k < config.period; ++k)
			{
				std::vector<BYTE> bytes;
				DvLoopback::WrapRgb8(sequence.Make(k).rgb8, 1920, 1080, container, bytes);
				g_harnessDvFrames.push_back(bytes);
			}
			g_harnessDolbyVision = true;
			const std::string settings = "[vprenderer.Default]\ndithering: off\ndeband: off\n";
			FramePlan stream;
			stream.rateNumerator = 24000;
			stream.step = [](int n) { return FrameStep{ true, n % 96, 0 }; };
			for (const bool gpu : { false, true })
			{
				const std::string name = gpu ? "GPU unpack" : "CPU unpack";
				const RunResult r = Run(VideoFrameEncoding::R210, "standard", 9.0, true,
					std::string(gpu ? "dv_tunnel_gpu_unpack: on\n" : "dv_tunnel_gpu_unpack: off\n") + settings, false, &stream);
				Assert::IsTrue(r.presented, HarnessWide(name + ": frames presented\n").c_str());
				Assert::IsTrue(r.Logged("CRC-validated r210 RGB8 alignment"), HarnessWide(name + ": DV lock").c_str());
				Assert::IsTrue(r.Logged("EOS boundary; allowing SDR RGB passthrough"), HarnessWide(name + ": EOS -> SDR").c_str());
				Assert::IsFalse(r.Logged("Alpha conversion failed"), (HarnessWide(name) + L": conversion\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("could not be unpacked on the GPU or the CPU"), HarnessWide(name).c_str());
				if (gpu)
					Assert::IsTrue(r.Logged("Dolby Vision RGB tunnel: picture unpacked on the GPU"), L"the GPU unpack ran");
			}
			// A still ramp picture (scene 1): CPU and GPU unpack present the same codes.
			FramePlan still;
			still.rateNumerator = 24000;
			still.captureAtSeconds = 2.5;
			still.step = [](int) { return FrameStep{ true, 14, 0 }; };
			std::string hashes[2];
			for (int gpu = 0; gpu < 2; ++gpu)
			{
				const RunResult r = Run(VideoFrameEncoding::R210, "standard", 3.5, true,
					std::string(gpu ? "dv_tunnel_gpu_unpack: on\n" : "dv_tunnel_gpu_unpack: off\n") + settings, false, &still);
				hashes[gpu] = CaptureHash(r);
				Assert::IsFalse(hashes[gpu].empty(), (L"capture written\n" + r.Tail()).c_str());
			}
			Assert::AreEqual(hashes[0], hashes[1], L"CPU and GPU unpack present the same codes for the loop pattern");
		}

		// DV loopback (2026-10-17), GPU: a neutral IPT ramp (Ct = Cp = 2048,
		// 16 I levels, profile-5 IPTPQc2 matrices) renders as neutral grey bars
		// (R = G = B within a few codes) that brighten monotonically with I:
		// the decode -> reshaping -> LMS -> RGB chain keeps neutrals neutral
		// and order. A reference-free render check of the whole DV path.
		BEGIN_TEST_METHOD_ATTRIBUTE(DvAutotestGpuNeutralIptRampRendersNeutralAndMonotonic)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DvAutotestGpuNeutralIptRampRendersNeutralAndMonotonic)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("DvAutotestGpuNeutralIptRampRendersNeutralAndMonotonic")) return;
			const uint32_t w = 1920, h = 1080;
			g_harnessWidth = static_cast<int>(w);
			g_harnessHeight = static_cast<int>(h);
			DvLoopback::IptPicture picture;
			picture.Resize(w, h);
			for (uint32_t y = 0; y < h; ++y)
				for (uint32_t x = 0; x < w; ++x)
					picture.i[static_cast<size_t>(y) * w + x] = static_cast<uint16_t>(400 + (x * 16 / w) * 200);
			DvLoopback::DmFields dm = DvLoopback::DmFields::Ipt();
			dm.ext.push_back(DvLoopback::Ext::L1(0, 3500, 1500));
			DvLoopback::PacketHeader header;
			header.currentId = header.affectedId = 1;
			std::vector<uint8_t> rgb;
			Assert::IsTrue(DvLoopback::BuildTunnelRgb8(picture, dm, header, rgb));
			DvLoopback::ContainerOptions container;
			container.rowBytes = ((w + 63) / 64) * 256;
			std::vector<BYTE> bytes;
			DvLoopback::WrapRgb8(rgb, w, h, container, bytes);
			g_harnessDvFrames = { bytes };
			g_harnessDolbyVision = true;
			FramePlan still;
			still.rateNumerator = 24000;
			still.captureAtSeconds = 2.5;
			still.step = [](int) { return FrameStep{ true, 0, 0 }; };
			const RunResult r = Run(VideoFrameEncoding::R210, "standard", 3.5, true,
				"[vprenderer.Default]\ndithering: off\ndeband: off\n", false, &still);
			Assert::IsFalse(r.captureMetadata.empty(), (L"capture written\n" + r.Tail()).c_str());
			int cw = 0, ch = 0;
			const std::vector<int> codes = LoadCaptureRgb(r.captureMetadata, cw, ch);
			Assert::IsFalse(codes.empty(), L"capture PNG readable");
			int previous = -1;
			for (int bar = 0; bar < 16; ++bar)
			{
				const int x = (2 * bar + 1) * cw / 32, y = ch / 2;
				const size_t at = (static_cast<size_t>(y) * cw + x) * 3;
				const int R = codes[at], G = codes[at + 1], B = codes[at + 2];
				Logger::WriteMessage(("bar " + std::to_string(bar) + ": " + std::to_string(R) + " " + std::to_string(G) + " " + std::to_string(B) + "\n").c_str());
				Assert::IsTrue(std::abs(R - G) <= 8 && std::abs(B - G) <= 8, (L"bar " + std::to_wstring(bar) + L" is not neutral").c_str());
				if (G > 70)   // above output black: strictly brighter with I
					Assert::IsTrue(G > previous, (L"bar " + std::to_wstring(bar) + L" not brighter than the previous").c_str());
				previous = (std::max)(previous, G);
			}
		}

		// R2-FIX-DVFID H1 / H4 (audit 2026-11-28): with the DEFAULT settings the DV-tunnel picture is the base's. Real path:
		// the shipped renderer DLL, a real ETSI tunnel stream (the independent dv_loopback packer) carrying L1 (under-
		// reported max, so peak detection matters), L3, L5 (letterbox), L9 (index 0 = P3-D65, the commonest value in the
		// public dovi_tool CM v4.0 fixtures), L254 and scene_refresh_flag = 1, saturated chroma bands, peak detection on.
		// The stream has no L2/L8 trims, so in the base the default (dv_display_mapping vp) and dv_display_mapping
		// original render the same codes; every DV-FID behaviour of 9062e1560 (peak detection removed, CIE_Y forced,
		// L9 hdr.prim, L1 scene stats, L5 crop, cache flush) acted on the default only and broke that equality (RED on
		// 9062e1560). Positive control: with every DV metadata switch on, the picture changes (the stimulus reaches
		// the behaviours; the test is not vacuous).
		BEGIN_TEST_METHOD_ATTRIBUTE(DvFidelityDefaultsRenderTheBaseTunnelPicture)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DvFidelityDefaultsRenderTheBaseTunnelPicture)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("DvFidelityDefaultsRenderTheBaseTunnelPicture")) return;
			std::string baseline;
			if (!HardwarePrerequisites::BaselineRendererOrSkip("DvFidelityDefaultsRenderTheBaseTunnelPicture",
				"VP_TEST_BASELINE_RENDERER_DLL", VP_LIBPLACEBO_PLUGIN_API_VERSION, baseline))
				return;
			const uint32_t w = 1920, h = 1080;
			g_harnessWidth = static_cast<int>(w);
			g_harnessHeight = static_cast<int>(h);
			DvLoopback::IptPicture picture;
			picture.Resize(w, h);
			for (uint32_t y = 0; y < h; ++y)
				for (uint32_t x = 0; x < w; ++x)
				{
					const size_t p = static_cast<size_t>(y) * w + x;
					picture.i[p] = static_cast<uint16_t>(300 + (x * 2900) / w);   // up to ~1500+ nits: above the L1 max
					const int band = static_cast<int>(y * 7 / h);                // band 0 neutral, 1-6 six hues
					if (band > 0)
					{
						const double a = (band - 1) * 1.0471975511965976;
						picture.Chroma(p) = static_cast<uint16_t>(2048 + std::lround(((x & 1) ? std::sin(a) : std::cos(a)) * 700.0));
					}
				}
			auto pq12 = [](double nits) { return static_cast<uint16_t>(std::lround(std::pow((0.8359375 + 18.8515625 * std::pow(nits / 10000.0, 0.1593017578125)) /
				(1.0 + 18.6875 * std::pow(nits / 10000.0, 0.1593017578125)), 78.84375) * 4095.0)); };
			DvLoopback::DmFields dm = DvLoopback::DmFields::Ipt();
			dm.sceneRefresh = 1;
			dm.ext.push_back(DvLoopback::Ext::L1(62, pq12(600.0), pq12(80.0)));
			dm.ext.push_back(DvLoopback::Ext::Raw(3, { 0x08, 0x00, 0x08, 0x60, 0x08, 0x10 }));   // L3 offsets 0 / +96 / +16
			dm.ext.push_back(DvLoopback::Ext::L5(0, 0, 132, 132));
			dm.ext.push_back(DvLoopback::Ext::Raw(9, { 0 }));            // L9 source primaries index 0 (P3-D65)
			dm.ext.push_back(DvLoopback::Ext::Raw(254, { 0, 2 }));       // L254 dm_mode 0, dm_version_index 2
			DvLoopback::PacketHeader header;
			header.currentId = header.affectedId = 1;
			std::vector<uint8_t> rgb;
			Assert::IsTrue(DvLoopback::BuildTunnelRgb8(picture, dm, header, rgb));
			DvLoopback::ContainerOptions container;
			container.rowBytes = ((w + 63) / 64) * 256;
			std::vector<BYTE> bytes;
			DvLoopback::WrapRgb8(rgb, w, h, container, bytes);
			g_harnessDvFrames = { bytes };
			g_harnessDolbyVision = true;
			const std::string wantAdapter = HarnessEnvText("VP_TEST_ADAPTER");
			auto shaderDirForDll = [](const std::string& dllPath) -> std::string
			{
				auto hasTrimsShader = [](const std::string& dir) {
					return !dir.empty() && GetFileAttributesA((dir + "\\shaders\\DV trims.glsl").c_str()) != INVALID_FILE_ATTRIBUTES;
				};
				if (!dllPath.empty())
				{
					const size_t slash1 = dllPath.find_last_of("\\/");
					if (slash1 != std::string::npos)
					{
						const std::string dllDir = dllPath.substr(0, slash1);
						if (hasTrimsShader(dllDir))
							return dllDir;
						const size_t slash2 = dllDir.find_last_of("\\/");
						if (slash2 != std::string::npos)
						{
							const std::string buildDir = dllDir.substr(0, slash2);
							if (hasTrimsShader(buildDir))
								return buildDir;
						}
					}
					Assert::Fail(HarnessWide("baseline renderer DLL has no sibling shaders\\DV trims.glsl (refusing to silently use current build shaders): " + dllPath).c_str());
					return std::string();
				}
				std::string here = Here();
				while (!here.empty() && (here.back() == '\\' || here.back() == '/'))
					here.pop_back();
				return hasTrimsShader(here) ? here : std::string();
			};
			FramePlan still;
			still.rateNumerator = 24000;
			still.captureAtSeconds = 2.5;
			still.step = [](int) { return FrameStep{ true, 0, 0 }; };
			const std::string base = "[vprenderer.Default]\ndithering: off\ndeband: off\npeak_detection: on\n";
			const std::string allOn = "dv_l1_authority: on\ndv_l1_cie_y: on\ndv_l3_scene_min: on\ndv_l9_primaries: on\n"
				"dv_scene_refresh_reset: on\ndv_l5_bounds: on\ndv_ms_weight: on\ndv_l8_targets: on\ndv_l8_gamut_match: on\n"
				"dv_l254_trim_level: on\ndv_trims_ictcp_hue: on\ndv_trims_tone_chroma: on\ndv_l11_whitepoint: on\ndv_resync_relatch: on\n";
			struct RenderCapture
			{
				std::string hash;
				std::string adapter;
				bool adapterParsed = false;
			};
			auto render = [&](const std::string& name, const std::string& extra, const std::string& dllPath = std::string())
			{
				const std::string shaderDir = shaderDirForDll(dllPath);
				SetEnvironmentVariableA("VP_TEST_SHADER_DIR", shaderDir.empty() ? nullptr : shaderDir.c_str());
				g_harnessRendererDll = dllPath;
				const RunResult r = Run(VideoFrameEncoding::R210, "standard", 3.5, true, base + extra, false, &still);
				g_harnessRendererDll.clear();
				Assert::IsTrue(r.presented, (HarnessWide(name + ": frames presented\n") + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("CRC-validated r210 RGB8 alignment"), HarnessWide(name + ": DV lock").c_str());
				RenderCapture cap;
				cap.hash = CaptureHash(r);
				cap.adapterParsed = LastRunAdapterName(cap.adapter);
				Assert::IsFalse(cap.hash.empty(), (HarnessWide(name + ": capture written\n") + r.Tail()).c_str());
				Logger::WriteMessage((name + ": " + cap.hash + "\n").c_str());
				return cap;
			};
			const RenderCapture defaults = render("defaults", "");
			const RenderCapture original = render("dv_display_mapping original", "dv_display_mapping: original\n");
			const RenderCapture switchesOn = render("every DV metadata switch on", allOn);
			// Review M-1: dv_display_mapping original keeps every switch off even when they are set (the dvVpMapping gate).
			const RenderCapture originalAllOn = render("dv_display_mapping original + every switch on", "dv_display_mapping: original\n" + allOn);
			// Review M-2 / 10-NEW-02: a trims-bearing stream (L2 and L8 index 1 at 100 nits, the L8 with saturation and hue
			// vectors) so the changed DV trims.glsl runs on the default path. Compare both standard and dolby_style default
			// renders directly against the live baseline renderer DLL (VP_TEST_BASELINE_RENDERER_DLL) on the same GPU adapter.
			DvLoopback::DmFields dmTrims = dm;
			const uint8_t sat[6] = { 150, 110, 128, 140, 100, 128 }, hue[6] = { 140, 128, 118, 128, 135, 128 };
			dmTrims.ext.push_back(DvLoopback::Ext::L2(pq12(100.0), 2300, 1800, 2200, 2048, 2400, 2048));
			dmTrims.ext.push_back(DvLoopback::Ext::L8(1, 2300, 1900, 2150, 2200, 2350, 2048, 3, 2200, 2100, sat, hue));
			std::vector<uint8_t> rgbTrims;
			Assert::IsTrue(DvLoopback::BuildTunnelRgb8(picture, dmTrims, header, rgbTrims));
			std::vector<BYTE> bytesTrims;
			DvLoopback::WrapRgb8(rgbTrims, w, h, container, bytesTrims);
			g_harnessDvFrames = { bytesTrims };
			const RenderCapture trimsDefaults = render("trims stream, defaults", "");
			const RenderCapture trimsOff = render("trims stream, dv_trims off", "dv_trims: off\n");
			const RenderCapture trimsBase = render("trims stream, baseline defaults", "", baseline);
			// BLOCKER-4: dv_trims_ictcp_hue and dv_trims_tone_chroma act inside dv_hook_ictcp (dv_space=1),
			// which requires dv_tone_mapping: dolby_style; exercise dolby_style explicitly so the modified
			// dv_hook_ictcp path and both positive controls are genuinely verified end-to-end on GPU.
			const RenderCapture trimsDolbyDefaults = render("trims stream, dolby_style defaults", "dv_tone_mapping: dolby_style\n");
			const RenderCapture trimsDolbyOff = render("trims stream, dolby_style dv_trims off", "dv_tone_mapping: dolby_style\ndv_trims: off\n");
			const RenderCapture trimsDolbyHue = render("trims stream, dolby_style dv_trims_ictcp_hue on", "dv_tone_mapping: dolby_style\ndv_trims_ictcp_hue: on\n");
			const RenderCapture trimsDolbyChroma = render("trims stream, dolby_style dv_trims_tone_chroma on", "dv_tone_mapping: dolby_style\ndv_trims_tone_chroma: on\n");
			const RenderCapture trimsDolbyBase = render("trims stream, baseline dolby_style defaults", "dv_tone_mapping: dolby_style\n", baseline);
			std::string adapterFailures;
			VerifyAdapterPair("trims stream, defaults", "after", trimsDefaults.adapter, trimsDefaults.adapterParsed,
				"before", trimsBase.adapter, trimsBase.adapterParsed, wantAdapter, adapterFailures);
			VerifyAdapterPair("trims stream, dolby_style defaults", "after", trimsDolbyDefaults.adapter, trimsDolbyDefaults.adapterParsed,
				"before", trimsDolbyBase.adapter, trimsDolbyBase.adapterParsed, wantAdapter, adapterFailures);
			Assert::IsTrue(adapterFailures.empty(), HarnessWide(adapterFailures).c_str());
			Assert::AreEqual(original.hash, defaults.hash,
				L"defaults must render the base's DV-tunnel picture (the same codes as dv_display_mapping original for a stream without trims)");
			Assert::AreNotEqual(defaults.hash, switchesOn.hash, L"positive control: the DV metadata switches reach the picture");
			Assert::AreEqual(original.hash, originalAllOn.hash, L"dv_display_mapping original: the switches do nothing (M-1)");
			Assert::AreNotEqual(trimsDefaults.hash, trimsOff.hash, L"the trims shader runs on the trims stream (M-2)");
			Assert::AreNotEqual(trimsDolbyDefaults.hash, trimsDolbyOff.hash, L"the trims shader (dv_hook_ictcp) runs under dolby_style (BLOCKER-4)");
			Assert::AreNotEqual(trimsDolbyDefaults.hash, trimsDolbyHue.hash, L"positive control: dv_trims_ictcp_hue reaches dv_hook_ictcp under dolby_style");
			Assert::AreNotEqual(trimsDolbyDefaults.hash, trimsDolbyChroma.hash, L"positive control: dv_trims_tone_chroma reaches dv_hook_ictcp under dolby_style");
			Assert::AreEqual(trimsBase.hash, trimsDefaults.hash,
				L"trims stream, defaults: must match the live baseline renderer DLL on the same GPU adapter (M-2)");
			Assert::AreEqual(trimsDolbyBase.hash, trimsDolbyDefaults.hash,
				L"trims stream, dolby_style defaults: must match the live baseline renderer DLL on the same GPU adapter");
		}

		// LLDV-vs-tunnel check (2026-10-17), GPU, opt-in: renders frames of a
		// recorded DV tunnel corpus through VP to the LLDV EDID's target, one
		// still capture per frame, for tools/dv_compare/dv_lldv_vs_tunnel.py
		// (--tunnel-render). VP_TEST_DV_RENDER_CORPUS = the tunnel recording
		// segment, VP_TEST_DV_RENDER_OUT = the output folder,
		// VP_TEST_DV_RENDER_EVERY = every k-th frame (default 6),
		// VP_TEST_DV_RENDER_EXTRA = renderer profile lines, "\n" for new lines
		// (e.g. "[vprenderer.Default]\nsdr_target_nits: 1000\nsdr_black_nits: 0.005\ntarget_primaries: bt2020").
		BEGIN_TEST_METHOD_ATTRIBUTE(DvAutotestGpuRendersTunnelCorpusForLldvCompare)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Corpus")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DvAutotestGpuRendersTunnelCorpusForLldvCompare)
		{
			const HarnessScope harnessScope;
			auto env = [](const char* name) {
				char* v = nullptr;
				size_t n = 0;
				std::string out;
				if (_dupenv_s(&v, &n, name) == 0 && v) out = v;
				std::free(v);
				return out; };
			const std::string corpus = env("VP_TEST_DV_RENDER_CORPUS"), out = env("VP_TEST_DV_RENDER_OUT");
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Corpus,
				"DvAutotestGpuRendersTunnelCorpusForLldvCompare", !corpus.empty() && !out.empty(),
				"set VP_TEST_DV_RENDER_CORPUS and VP_TEST_DV_RENDER_OUT"))
				return;
			if (!RequireHardwareOrSkip("DvAutotestGpuRendersTunnelCorpusForLldvCompare")) return;
			std::string extra = env("VP_TEST_DV_RENDER_EXTRA");
			for (size_t at = extra.find("\\n"); at != std::string::npos; at = extra.find("\\n", at))
				extra.replace(at, 2, "\n");
			const std::string everyText = env("VP_TEST_DV_RENDER_EVERY");
			const int every = (std::max)(1, everyText.empty() ? 6 : std::atoi(everyText.c_str()));
			RawCorpusSegment seg;
			std::string error;
			Assert::IsTrue(LoadRawCorpusSegment(corpus, seg, error), HarnessWide(error).c_str());
			g_harnessWidth = static_cast<int>(seg.width);
			g_harnessHeight = static_cast<int>(seg.height);
			// test/dv-synthetic 2026-10-24: rendered at the source raster (no output scaling in
			// the comparison) and in the recording's own container (r210, R10b or R10l).
			g_harnessWindowWidth = static_cast<int>(seg.width);
			g_harnessWindowHeight = static_cast<int>(seg.height);
			const VideoFrameEncoding replayEncoding = seg.ReplayEncoding(true);
			g_harnessDolbyVision = true;
			CreateDirectoryA(out.c_str(), nullptr);
			size_t rendered = 0;
			for (size_t j = 0; j < seg.frames.size(); j += static_cast<size_t>(every))
			{
				std::vector<uint8_t> bytes;
				if (!seg.LoadFrame(j, bytes)) continue;
				g_harnessDvFrames = { std::vector<BYTE>(bytes.begin(), bytes.end()) };
				FramePlan still;
				still.rateNumerator = static_cast<int>(seg.rateNumerator);
				still.rateDenominator = static_cast<int>(seg.rateDenominator);
				still.captureAtSeconds = 2.0;
				still.step = [](int) { return FrameStep{ true, 0, 0 }; };
				const RunResult r = Run(replayEncoding, "standard", 3.0, true, extra, false, &still);
				if (r.captureMetadata.size() < 5) continue;
				const std::string png = r.captureMetadata.substr(0, r.captureMetadata.size() - 5) + ".png";
				char name[64];
				snprintf(name, sizeof(name), "\\frame_%06zu.png", j + 1);
				if (CopyFileA(png.c_str(), (out + name).c_str(), FALSE))
					++rendered;
			}
			Logger::WriteMessage(("rendered " + std::to_string(rendered) + " tunnel frames to " + out + "\n").c_str());
			Assert::IsTrue(rendered > 0, L"no frame rendered");
		}

		// ---- Synthetic DV tunnel validation (test/dv-synthetic, 2026-10-24) ----
		// The corpus: tools/dv_synth/make_corpus.py (an independent Python implementation of the
		// tunnel; VP_TEST_DV_SYNTH_CORPUS = its root). tools/dv_synth/run_dv_synth.ps1 runs it all.
		static std::string DvSynthEnv(const char* name)
		{
			char* v = nullptr;
			size_t n = 0;
			std::string out;
			if (_dupenv_s(&v, &n, name) == 0 && v) out = v;
			std::free(v);
			return out;
		}

		// A corpus segment's frames into the harness (each frame file once; content index = frame).
		static bool DvSynthLoadSegment(const std::string& folder, RawCorpusSegment& seg, std::vector<size_t>& contentOfFrame,
			size_t maxFrames = 100000)
		{
			std::string error;
			if (!LoadRawCorpusSegment(folder, seg, error))
				return false;
			g_harnessDvFrames.clear();
			contentOfFrame.clear();
			std::map<std::string, size_t> byFile;
			std::vector<uint8_t> bytes;
			for (size_t i = 0; i < seg.frames.size() && i < maxFrames; ++i)
			{
				const auto it = byFile.find(seg.frames[i].file);
				if (it != byFile.end())
				{
					contentOfFrame.push_back(it->second);
					continue;
				}
				if (!seg.LoadFrame(i, bytes))
					return false;
				byFile[seg.frames[i].file] = g_harnessDvFrames.size();
				contentOfFrame.push_back(g_harnessDvFrames.size());
				g_harnessDvFrames.push_back(std::vector<BYTE>(bytes.begin(), bytes.end()));
			}
			g_harnessWidth = g_harnessWindowWidth = static_cast<int>(seg.width);
			g_harnessHeight = g_harnessWindowHeight = static_cast<int>(seg.height);
			return true;
		}

		// The generator's stamp read back from a rendered capture (R10 codes, the source raster):
		// 32 cells across the stamp band; a cell is a one when brighter than the midpoint of the
		// darkest and brightest cells. False unless the magic byte 0xA5 is there.
		static bool DvSynthReadStamp(const std::vector<int>& codes, int w, int h, uint32_t& word)
		{
			const int y = static_cast<int>(72.0 * h / 1080.0);
			int cell[32], lo = 4096, hi = -1;
			for (int bit = 0; bit < 32; ++bit)
			{
				const int x = (bit * w / 32 + (bit + 1) * w / 32) / 2;
				cell[bit] = codes[(static_cast<size_t>(y) * w + x) * 3 + 1];
				lo = (std::min)(lo, cell[bit]);
				hi = (std::max)(hi, cell[bit]);
			}
			word = 0;
			for (int bit = 0; bit < 32; ++bit)
				word = (word << 1) | (cell[bit] * 2 > lo + hi ? 1u : 0u);
			return hi - lo > 40 && (word >> 24) == 0xA5;
		}

		// Owner direction 2026-10-24: the faithful DV path. Every VP stage off, so only the capture unpack,
		// the DM extraction and libplacebo's Dolby Vision decode / tone mapping run (identical to FAITHFUL
		// in tools/dv_synth/run_dv_synth.py).
		static const char* DvSynthFaithfulSettings()
		{
			return			"source_resolution: native\nsource_resolution_crossfade_s: 0\ndeband: off\ndeband_vp: off\n"
			"detail_pulse_stabilise: off\ntexture_restore: off\ndejudder_strength: 0\ninterpolation: off\n"
			"interpolation_fill_gaps: off\nintent_motion: off\nintent_content: off\n"
			"intent_black: off\nintent_display: off\ndithering: off\ntemporal_dither: off\n"
			"adaptive_upscale: off\nadaptive_downscale: off\nadaptive_grain_map: off\nadaptive_chroma_ssim: off\n";
		}

		// The VP stages a faithful run must not show active, from the renderer's own log and status
		// (empty when clean): motion engine / de-judder / interpolation / hiccup repair, re-base and its
		// crossfade, VP deband, detail pulse, texture restore, sigma-delta / dither, adaptive scaling,
		// the profile's libplacebo deband and dithering.
		static std::string DvSynthFaithfulViolations(const RunResult& r)
		{
			std::string bad;
			const char* const activeMarkers[] = { "Motion engine: loaded", "Motion engine: created", "De-judder: motion estimated",
				"Interpolation: interpolating", "Interpolation: filling", "Detail pulse stabilise: on", "Texture restore: on",
				"Texture restore: statistical", "Re-base: active", "Re-base: on", "Source resolution: re-base", "Source resolution: crossfade",
				"VP deband: on", "VP deband: active", "Sigma-delta vectors", "Adaptive upscale: on", "Adaptive downscale: on" };
			for (const char* m : activeMarkers)
				if (r.Logged(m))
					bad += std::string("[") + m + "] ";
			bool settingsSeen = false;
			for (const std::string& l : r.log)
				if (l.find("libplacebo settings:") != std::string::npos)
				{
					settingsSeen = true;
					if (l.find(" dithering=off") == std::string::npos) bad += "[libplacebo dithering not off] ";
					if (l.find(" deband=off") == std::string::npos && l.find("deband=auto/off") == std::string::npos &&
						l.find("deband=off/off") == std::string::npos) bad += "[libplacebo deband not off] ";
				}
			if (!settingsSeen) bad += "[no libplacebo settings line] ";
			if (r.dejudderStatus.find("Motion: Off") == std::string::npos && !r.dejudderStatus.empty())
				bad += "[motion status: " + r.dejudderStatus + "] ";
			return bad;
		}

		// fix/dv-dolby-style-dark audit MEDIUM-1: the job's requested settings against what the capture
		// reports it rendered with (empty when they agree). A dropped or misspelled setting (the
		// 2026-10-24 Dolby-style jobs rendered bt2390 at the 203-nit sRGB default) fails the job.
		// Checked only for the keys the job sets: dv_tone_mapping (the ingress "DV tone mapping:"),
		// sdr_target_nits (target_nits), target_primaries, output_gamma (actual_pixel_transfer).
		static std::string DvSynthSettingsMismatch(const std::string& settings, const std::string& capture)
		{
			auto requested = [&](const char* key) -> std::string {
				const std::string k = std::string(key) + ":";
				size_t at = 0;
				std::string value;   // the last occurrence wins, as in a profile
				while ((at = settings.find(k, at)) != std::string::npos)
				{
					if (at == 0 || settings[at - 1] == '\n')
					{
						const size_t end = settings.find('\n', at);
						value = settings.substr(at + k.size(), end == std::string::npos ? std::string::npos : end - at - k.size());
						value.erase(0, value.find_first_not_of(" \t"));
						value.erase(value.find_last_not_of(" \t\r") + 1);
					}
					at += k.size();
				}
				return value;
			};
			auto reported = [&](const char* field) -> std::string {
				const std::string k = std::string("\"") + field + "\":";
				size_t at = capture.find(k);
				if (at == std::string::npos)
					return std::string();
				at = capture.find_first_not_of(" \t", at + k.size());
				if (at == std::string::npos)
					return std::string();
				if (capture[at] == '"')
				{
					const size_t end = capture.find('"', at + 1);
					return end == std::string::npos ? std::string() : capture.substr(at + 1, end - at - 1);
				}
				const size_t end = capture.find_first_of(",}\r\n", at);
				return capture.substr(at, end == std::string::npos ? std::string::npos : end - at);
			};
			auto squash = [](const std::string& s) {
				std::string out;
				for (char c : s)
					if (std::isalnum(static_cast<unsigned char>(c)))
						out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
				return out;
			};
			std::string bad;
			const std::string tone = requested("dv_tone_mapping");
			if (!tone.empty())
			{
				const std::string ingress = reported("ingress");
				const std::string want = tone == "dolby_style" ? "DV tone mapping: Dolby-style" : "DV tone mapping: libplacebo";
				if (ingress.find(want) == std::string::npos)
					bad += "[dv_tone_mapping " + tone + " requested, ingress: " + ingress + "] ";
			}
			const std::string nits = requested("sdr_target_nits");
			if (!nits.empty())
			{
				const std::string got = reported("target_nits");
				if (got.empty() || std::fabs(std::atof(got.c_str()) - std::atof(nits.c_str())) > 0.5)
					bad += "[sdr_target_nits " + nits + " requested, target_nits " + got + "] ";
			}
			const std::string primaries = requested("target_primaries");
			if (!primaries.empty() && squash(reported("target_primaries")) != squash(primaries))
				bad += "[target_primaries " + primaries + " requested, reported " + reported("target_primaries") + "] ";
			const std::string gamma = requested("output_gamma");
			if (!gamma.empty())
			{
				const std::string transfer = reported("actual_pixel_transfer");
				if (transfer.find("Gamma " + gamma) == std::string::npos)
					bad += "[output_gamma " + gamma + " requested, actual_pixel_transfer " + transfer + "] ";
			}
			return bad;
		}

		// CPU only: the settings check against the 2026-10-24 captures (abridged). The split Dolby-style
		// job rendered bt2390 at the 203-nit sRGB default: all four requested settings are flagged.
		TEST_METHOD(DvSynthSettingsCheckFlagsDroppedSettings)
		{
			const std::string job = "dv_tunnel_gpu_unpack: on\ndv_trims: off\n[vprenderer.Default]\ntone_mapping: bt2390\n"
				"dv_tone_mapping: dolby_style\npeak_detection: off\nsdr_target_nits: 100\noutput_gamma: 2.2\ntarget_primaries: p3_d65\n";
			const std::string dropped = "{\n  \"ingress\": \"Dolby Vision RGB tunnel (12-bit 4:2:2, GPU unpack); DV trims: off; DV tone mapping: libplacebo (bt2390)\",\n"
				"  \"actual_pixel_transfer\": \"sRGB\",\n  \"target_primaries\": \"Rec.709\",\n  \"target_nits\": 203,\n  \"black_nits\": 0\n}";
			const std::string bad = DvSynthSettingsMismatch(job, dropped);
			for (const char* key : { "[dv_tone_mapping", "[sdr_target_nits", "[target_primaries", "[output_gamma" })
				Assert::IsTrue(bad.find(key) != std::string::npos, (L"flagged: " + std::wstring(key, key + std::strlen(key))).c_str());
			const std::string applied = "{\n  \"ingress\": \"Dolby Vision RGB tunnel (12-bit 4:2:2, GPU unpack); DV trims: off; DV tone mapping: Dolby-style (approx.)\",\n"
				"  \"actual_pixel_transfer\": \"Pure Gamma 2.2\",\n  \"target_primaries\": \"P3-D65\",\n  \"target_nits\": 100,\n  \"black_nits\": 0\n}";
			Assert::AreEqual(std::string(), DvSynthSettingsMismatch(job, applied), L"applied settings: no mismatch");
			// A Dolby-style request that fell back to bt2390 is flagged; keys a job does not set are not checked.
			const std::string fellBack = "{\"ingress\": \"...; DV tone mapping: bt2390 + trims (Dolby-style could not run: a calibration LUT is active)\"}";
			Assert::IsFalse(DvSynthSettingsMismatch("dv_tone_mapping: dolby_style\n", fellBack).empty());
			Assert::AreEqual(std::string(), DvSynthSettingsMismatch("[vprenderer.Default]\ndithering: off\n", dropped));
			// BT2020 requested, "BT.2020" reported; target 1000 with a 2.2 output.
			Assert::AreEqual(std::string(), DvSynthSettingsMismatch("sdr_target_nits: 1000\noutput_gamma: 2.2\ntarget_primaries: BT2020\n",
				"{\"actual_pixel_transfer\": \"Pure Gamma 2.2\", \"target_primaries\": \"BT.2020\", \"target_nits\": 1000}"));
		}

		// Mean green code over a rectangle of a capture.
		static double DvSynthMean(const std::vector<int>& codes, int w, int x0, int y0, int x1, int y1, int channel = 1)
		{
			double sum = 0.0;
			size_t n = 0;
			for (int y = y0; y < y1; ++y)
				for (int x = x0; x < x1; ++x)
				{
					sum += codes[(static_cast<size_t>(y) * w + x) * 3 + channel];
					++n;
				}
			return n ? sum / n : -1.0;
		}

		// Renders the jobs a jobs file lists (written by tools/dv_synth/run_dv_synth.py) and copies
		// each capture to VP_TEST_DV_SYNTH_OUT for the Python analysis (decode accuracy against
		// the reference render, BTB/WTW, policy, LLDV vs tunnel). One line per job:
		//   job id=<name> segment=<folder> frame=<k> seconds=<s> capture=<s> [pq=<nits>] [frames=a-b]
		//       [captures=t1,t2,...] settings=<profile lines, "\n" for new lines>   (settings last)
		BEGIN_TEST_METHOD_ATTRIBUTE(DvSynthGpuRendersJobs)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Corpus")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DvSynthGpuRendersJobs)
		{
			const HarnessScope harnessScope;
			const std::string jobsPath = DvSynthEnv("VP_TEST_DV_SYNTH_JOBS"), out = DvSynthEnv("VP_TEST_DV_SYNTH_OUT");
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Corpus, "DvSynthGpuRendersJobs",
				!jobsPath.empty() && !out.empty(),
				"VP_TEST_DV_SYNTH_JOBS / VP_TEST_DV_SYNTH_OUT not set"))
				return;
			if (!RequireHardwareOrSkip("DvSynthGpuRendersJobs")) return;
			CreateDirectoryA(out.c_str(), nullptr);
			// The shaders beside the test DLL (dv_trims' DV trims.glsl), as beside VP's exe.
			{
				const std::string here = Here();
				SetEnvironmentVariableA("VP_TEST_SHADER_DIR", here.substr(0, here.size() - 1).c_str());
			}
			std::ifstream jobs(jobsPath);
			Assert::IsTrue(static_cast<bool>(jobs), HarnessWide("cannot read " + jobsPath).c_str());
			std::string line;
			// fix/dv-dolby-style-dark: a real new line inside a job's settings split the job, which then
			// ran silently without everything after it (the 2026-10-24 Dolby-style jobs rendered bt2390
			// at the 203-nit default). Before any render: job lines, blank lines and # comments only.
			while (std::getline(jobs, line))
			{
				const size_t first = line.find_first_not_of(" \t\r");   // indentation allowed (audit LOW-2)
				Assert::IsTrue(first == std::string::npos || line[first] == '#' || line.compare(first, 4, "job ") == 0,
					HarnessWide("jobs file: a line that is not a job (a real new line inside settings? write \\n): " + line.substr(0, 80)).c_str());
			}
			jobs.clear();
			jobs.seekg(0);
			size_t done = 0, failed = 0, faithfulFailures = 0, settingsFailures = 0;
			std::string loadedSegment;
			RawCorpusSegment seg;
			std::vector<size_t> contentOfFrame;
			while (std::getline(jobs, line))
			{
				line.erase(0, line.find_first_not_of(" \t"));
				if (line.compare(0, 4, "job ") != 0)
					continue;
				std::map<std::string, std::string> key;
				const size_t settingsAt = line.find(" settings=");
				std::string settings = settingsAt == std::string::npos ? std::string() : line.substr(settingsAt + 10);
				for (size_t at = settings.find("\\n"); at != std::string::npos; at = settings.find("\\n", at))
					settings.replace(at, 2, "\n");
				std::stringstream ss(line.substr(0, settingsAt));
				std::string word;
				while (ss >> word)
				{
					const size_t eq = word.find('=');
					if (eq != std::string::npos)
						key[word.substr(0, eq)] = word.substr(eq + 1);
				}
				const std::string id = key["id"];
				if (key["segment"] != loadedSegment)
				{
					Assert::IsTrue(DvSynthLoadSegment(key["segment"], seg, contentOfFrame), HarnessWide("segment " + key["segment"]).c_str());
					loadedSegment = key["segment"];
				}
				const bool lldv = key.count("pq") > 0;
				g_harnessDolbyVision = !lldv;
				g_harnessPqSourceNits = lldv ? std::atof(key["pq"].c_str()) : 0.0;
				const double seconds = key.count("seconds") ? std::atof(key["seconds"].c_str()) : 3.0;
				FramePlan plan;
				plan.rateNumerator = static_cast<int>(seg.rateNumerator);
				plan.rateDenominator = static_cast<int>(seg.rateDenominator);
				const std::vector<size_t> content = contentOfFrame;
				if (key.count("frames"))
				{
					// A stream: frames a..b in order, looping.
					const size_t dash = key["frames"].find('-');
					const int a = std::atoi(key["frames"].substr(0, dash).c_str());
					const int b = std::atoi(key["frames"].substr(dash + 1).c_str());
					plan.step = [content, a, b](int n) { return FrameStep{ true, static_cast<int>(content[static_cast<size_t>(a + n % (b - a + 1))]), 0 }; };
					std::stringstream ts(key["captures"]);
					std::string t;
					while (std::getline(ts, t, ','))
						plan.captureTimes.push_back(std::atof(t.c_str()));
				}
				else
				{
					const int frame = std::atoi(key["frame"].c_str());
					plan.step = [content, frame](int) { return FrameStep{ true, static_cast<int>(content[static_cast<size_t>(frame)]), 0 }; };
					plan.captureAtSeconds = key.count("capture") ? std::atof(key["capture"].c_str()) : seconds - 1.0;
				}
				RunResult r = Run(seg.ReplayEncoding(true), "standard", seconds, true, settings, false, &plan);
				if (r.captureMetadataList.empty() && r.captureMetadata.empty())
					r = Run(seg.ReplayEncoding(true), "standard", seconds + 1.0, true, settings, false, &plan);   // one retry
				std::vector<std::string> captures = r.captureMetadataList;
				if (captures.empty() && !r.captureMetadata.empty())
					captures.push_back(r.captureMetadata);
				for (size_t k = 0; k < captures.size(); ++k)
				{
					const std::string json = captures[k];
					if (json.size() < 5) continue;
					const std::string png = json.substr(0, json.size() - 5) + ".png";
					const std::string stem = out + "\\" + id + (captures.size() > 1 || key.count("frames") ? "_" + std::to_string(k) : std::string());
					CopyFileA(png.c_str(), (stem + ".png").c_str(), FALSE);
					CopyFileA(json.c_str(), (stem + ".json").c_str(), FALSE);
					{
						std::ifstream in(json, std::ios::binary);
						const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
						const std::string mismatch = DvSynthSettingsMismatch(settings, text);
						if (!mismatch.empty())
						{
							++settingsFailures;
							Logger::WriteMessage(("SETTINGS NOT APPLIED " + id + ": " + mismatch + "\n").c_str());
						}
					}
					// The R10 codes as raw little-endian uint16 (R, G, B per pixel) for the analysis.
					int cw = 0, ch = 0;
					const std::vector<int> codes = LoadCaptureRgb(json, cw, ch);
					std::vector<uint16_t> packed(codes.begin(), codes.end());
					std::ofstream raw(stem + ".r10", std::ios::binary | std::ios::trunc);
					raw.write(reinterpret_cast<const char*>(packed.data()), static_cast<std::streamsize>(packed.size() * 2));
				}
				const bool faithful = key["faithful"] == "1";
				const std::string violations = faithful ? DvSynthFaithfulViolations(r) : std::string();
				if (!violations.empty())
				{
					++faithfulFailures;
					Logger::WriteMessage(("FAITHFUL VIOLATION " + id + ": " + violations + "\n").c_str());
				}
				{
					std::ofstream log(out + "\\" + id + ".log", std::ios::trunc);
					log << "presented=" << (r.presented ? 1 : 0) << "\ncaptures=" << captures.size() << "\nfallbacks=" << r.fallbacksStatus << "\n";
					log << "faithful=" << (faithful ? 1 : 0) << "\nfaithful_violations=" << violations << "\ndejudder_status=" << r.dejudderStatus <<
						"\nsource_status=" << r.sourceStatus << "\npresentation_status=" << r.presentationStatus << "\n";
					for (const std::string& l : r.log)
						if (l.find("Dolby Vision") != std::string::npos || l.find("Fallbacks engaged") != std::string::npos ||
							l.find("tone") != std::string::npos || l.find("SDR_GAMMA") != std::string::npos ||
							l.find("failed") != std::string::npos || l.find("Rendered-output capture") != std::string::npos ||
							l.find("output diagnostic") != std::string::npos || l.find("newlldv") != std::string::npos)
							log << l << "\n";
				}
				++done;
				failed += (r.presented && !captures.empty()) ? 0 : 1;
				Logger::WriteMessage(("job " + id + ": presented " + (r.presented ? "yes" : "NO") + ", " + std::to_string(captures.size()) +
					" capture(s); " + r.fallbacksStatus + "\n").c_str());
			}
			Logger::WriteMessage(("DvSynthGpuRendersJobs: " + std::to_string(done) + " jobs, " + std::to_string(failed) + " without a capture\n").c_str());
			Assert::IsTrue(done > 0, L"no jobs");
			Assert::AreEqual<size_t>(0, failed, L"every job presents and captures");
			Assert::AreEqual<size_t>(0, faithfulFailures, L"a faithful job showed a VP stage active (FAITHFUL VIOLATION lines)");
			Assert::AreEqual<size_t>(0, settingsFailures, L"a capture did not render with the job's settings (SETTINGS NOT APPLIED lines)");
		}

		// (c) RPU <-> frame alignment through the whole renderer: the cut segments streamed at their
		// rate with captures through the run. Each capture's stamp names the frame (and scene) the
		// output came from; its brightness must be its own scene's (from a still render of each
		// scene), never the neighbouring scene's (a one-frame metadata misalignment = a flash at
		// the cut). Cinema-like tone mapping (spline, peak_detection off: L1 drives the curve).
		// Faithful (owner direction 2026-10-24): every VP stage off (kDvSynthFaithful), asserted inactive
		// on every run. The full pipeline (VP's stages at their defaults) is the separate, labelled
		// DvSynthGpuAlignmentAtCutsFullPipeline.
		BEGIN_TEST_METHOD_ATTRIBUTE(DvSynthGpuAlignmentAtCuts)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Corpus")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DvSynthGpuAlignmentAtCuts)
		{
			DvSynthAlignment(true, "DvSynthGpuAlignmentAtCuts");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DvSynthGpuAlignmentAtCutsFullPipeline)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Corpus")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DvSynthGpuAlignmentAtCutsFullPipeline)
		{
			DvSynthAlignment(false, "DvSynthGpuAlignmentAtCutsFullPipeline");
		}

		static void DvSynthAlignment(bool faithful, const char* testName)
		{
			const HarnessScope harnessScope;
			const std::string root = DvSynthEnv("VP_TEST_DV_SYNTH_CORPUS");
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Corpus, testName,
				!root.empty(), "VP_TEST_DV_SYNTH_CORPUS not set"))
				return;
			if (!RequireHardwareOrSkip(testName)) return;
			const std::string settings = std::string("[vprenderer.Default]\n") + (faithful ? DvSynthFaithfulSettings() : "dithering: off\n") +
				"tone_mapping: spline\npeak_detection: off\nsdr_target_nits: 100\ncontrast_recovery: 0\n" + DvSynthEnv("VP_TEST_DV_SYNTH_EXTRA");
			auto checkFaithful = [faithful](const RunResult& r, const std::string& what)
			{
				if (!faithful) return;
				const std::string bad = DvSynthFaithfulViolations(r);
				Assert::IsTrue(bad.empty(), HarnessWide("faithful run with a VP stage active (" + what + "): " + bad).c_str());
			};
			Logger::WriteMessage(faithful ? "ALIGNMENT mode: FAITHFUL (every VP stage off, asserted)\n" :
				"ALIGNMENT mode: FULL PIPELINE (VP's stages at their defaults)\n");
			size_t totalMisaligned = 0, totalReadable = 0, totalCaptures = 0;
			for (const std::string& folder : FindRawCorpusSegments(root))
			{
				if (folder.find("cuts-") == std::string::npos)
					continue;
				RawCorpusSegment seg;
				std::vector<size_t> contentOfFrame;
				Assert::IsTrue(DvSynthLoadSegment(folder, seg, contentOfFrame), HarnessWide(folder).c_str());
				g_harnessDolbyVision = true;
				// Scenes from truth.txt: frame -> scene.
				std::vector<int> sceneOf;
				{
					std::ifstream truth(folder + "\\truth.txt");
					std::string l;
					while (std::getline(truth, l))
					{
						const size_t at = l.find(" scene=");
						if (l.compare(0, 6, "frame ") == 0 && at != std::string::npos)
							sceneOf.push_back(std::atoi(l.c_str() + at + 7));
					}
				}
				Assert::AreEqual(seg.frames.size(), sceneOf.size(), L"truth frames");
				const int w = static_cast<int>(seg.width), h = static_cast<int>(seg.height);
				// The measurement area: below the stamp band, a centre rectangle.
				const int x0 = w / 4, x1 = 3 * w / 4, y0 = static_cast<int>(0.40 * h), y1 = static_cast<int>(0.55 * h);
				// 1. Each scene still (its first frame repeated): the scene's brightness. Advance-metadata
				// frames are not self-contained (a cut frame says no_md; the frame before announces the
				// next DM), so their stills come from the same-frame twin segment (identical pictures and
				// per-scene DM); the stream below is the advance segment itself.
				std::map<int, double> sceneMean;
				const size_t advanceAt = folder.find("-advance");
				if (advanceAt != std::string::npos)
				{
					RawCorpusSegment twin;
					std::vector<size_t> twinContent;
					Assert::IsTrue(DvSynthLoadSegment(folder.substr(0, advanceAt) + "-same", twin, twinContent), L"same-frame twin");
					contentOfFrame = twinContent;
				}
				for (size_t f = 0; f < sceneOf.size(); ++f)
				{
					if (sceneMean.count(sceneOf[f]))
						continue;
					FramePlan still;
					still.rateNumerator = static_cast<int>(seg.rateNumerator);
					still.rateDenominator = static_cast<int>(seg.rateDenominator);
					still.captureAtSeconds = 2.2;
					const int content = static_cast<int>(contentOfFrame[f]);
					still.step = [content](int) { return FrameStep{ true, content, 0 }; };
					RunResult r = Run(seg.ReplayEncoding(true), "standard", 3.2, true, settings, false, &still);
					if (r.captureMetadata.empty())   // one retry (a capture request can be refused while the queue warms up)
						r = Run(seg.ReplayEncoding(true), "standard", 4.0, true, settings, false, &still);
					int cw = 0, ch = 0;
					const std::vector<int> codes = LoadCaptureRgb(r.captureMetadata, cw, ch);
					if (codes.empty())
					{
						const std::string temp = DvSynthEnv("TEMP");
						std::ofstream full((temp.empty() ? std::string(".") : temp) + "\\vp-dv-synth-cuts-still.log", std::ios::trunc);
						for (const std::string& l : r.log)
							full << l << "\n";
					}
					Assert::IsTrue(!codes.empty() && cw == w && ch == h, (HarnessWide("scene still capture: metadata '" + r.captureMetadata +
						"' size " + std::to_string(cw) + "x" + std::to_string(ch) + " presented " + (r.presented ? "yes" : "no") + "\n") + r.Tail()).c_str());
					checkFaithful(r, "scene still");
					sceneMean[sceneOf[f]] = DvSynthMean(codes, w, x0, y0, x1, y1);
				}
				// 2. The stream with captures every ~0.07 s after a warm-up.
				if (advanceAt != std::string::npos)
					Assert::IsTrue(DvSynthLoadSegment(folder, seg, contentOfFrame), HarnessWide(folder).c_str());
				FramePlan stream;
				stream.rateNumerator = static_cast<int>(seg.rateNumerator);
				stream.rateDenominator = static_cast<int>(seg.rateDenominator);
				const std::vector<size_t> content = contentOfFrame;
				stream.step = [content](int n) { return FrameStep{ true, static_cast<int>(content[static_cast<size_t>(n) % content.size()]), 0 }; };
				const double loop = static_cast<double>(seg.frames.size()) * seg.rateDenominator / seg.rateNumerator;
				const double seconds = 1.5 + 2.0 * loop;
				for (double t = 1.5; t < seconds - 0.3; t += 0.07)
					stream.captureTimes.push_back(t);
				const RunResult r = Run(seg.ReplayEncoding(true), "standard", seconds, true, settings, false, &stream);
				Assert::IsTrue(r.presented, (L"stream presented\n" + r.Tail()).c_str());
				checkFaithful(r, "stream");
				size_t readable = 0, misaligned = 0, nearCut = 0;
				std::string first;
				for (const std::string& json : r.captureMetadataList)
				{
					int cw = 0, ch = 0;
					const std::vector<int> codes = LoadCaptureRgb(json, cw, ch);
					uint32_t word = 0;
					if (codes.empty() || cw != w || ch != h || !DvSynthReadStamp(codes, w, h, word))
						continue;
					const size_t frame = (word >> 8) & 0xFFFF;
					const int scene = static_cast<int>(word & 0xFF);
					if (frame >= sceneOf.size() || sceneOf[frame] != scene)
						continue;
					++readable;
					const double m = DvSynthMean(codes, w, x0, y0, x1, y1);
					const double own = sceneMean[scene];
					double nearestOther = 1e9;
					for (const auto& kv : sceneMean)
						if (kv.first != scene && std::fabs(kv.second - own) > 2.0)
							nearestOther = (std::min)(nearestOther, std::fabs(m - kv.second));
					const bool atCut = (frame > 0 && sceneOf[frame - 1] != scene) || (frame + 1 < sceneOf.size() && sceneOf[frame + 1] != scene);
					nearCut += atCut ? 1 : 0;
					if (std::fabs(m - own) > 1.5 && std::fabs(m - own) > nearestOther * 0.5)
					{
						++misaligned;
						if (first.empty())
							first = "frame " + std::to_string(frame) + " scene " + std::to_string(scene) + (atCut ? " (at a cut)" : "") +
							": mean " + std::to_string(m) + ", own scene " + std::to_string(own);
					}
				}
				const std::string name = folder.substr(folder.find_last_of("\\/") + 1);
				std::string means;
				for (const auto& kv : sceneMean) means += std::to_string(kv.first) + ":" + std::to_string(static_cast<int>(kv.second + 0.5)) + " ";
				Logger::WriteMessage(("GPU ALIGNMENT " + name + ": scene means " + means + "| captures " + std::to_string(r.captureMetadataList.size()) +
					", stamped " + std::to_string(readable) + " (" + std::to_string(nearCut) + " next to a cut), misaligned " +
					std::to_string(misaligned) + (first.empty() ? "" : "; first " + first) + "\n").c_str());
				totalMisaligned += misaligned;
				totalReadable += readable;
				totalCaptures += r.captureMetadataList.size();
			}
			Assert::IsTrue(totalReadable > totalCaptures / 2, L"most captures carry a readable stamp");
			Assert::AreEqual<size_t>(0, totalMisaligned, L"a capture showed another scene's tone mapping (metadata misaligned)");
		}

		// (b) Robustness through the whole renderer: the robustness segment (missing, damaged,
		// truncated, malformed, extreme metadata; EOS -> SDR -> DV) streamed with the CPU unpack,
		// the GPU unpack, and the GPU unpack forced to fail. Never a crash or a conversion failure;
		// black on DM loss and the picture restored; every fallback under "Fallbacks engaged".
		BEGIN_TEST_METHOD_ATTRIBUTE(DvSynthGpuRobustnessThroughTheRenderer)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Corpus")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DvSynthGpuRobustnessThroughTheRenderer)
		{
			const HarnessScope harnessScope;
			const std::string root = DvSynthEnv("VP_TEST_DV_SYNTH_CORPUS");
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Corpus, "DvSynthGpuRobustnessThroughTheRenderer",
				!root.empty(), "VP_TEST_DV_SYNTH_CORPUS not set"))
				return;
			if (!RequireHardwareOrSkip("DvSynthGpuRobustnessThroughTheRenderer")) return;
			RawCorpusSegment seg;
			std::vector<size_t> contentOfFrame;
			Assert::IsTrue(DvSynthLoadSegment(root + "\\robust-1080p24", seg, contentOfFrame), L"robust-1080p24");
			g_harnessDolbyVision = true;
			g_harnessWindowWidth = 640;
			g_harnessWindowHeight = 360;
			const std::string settings = "[vprenderer.Default]\ndithering: off\ndeband: off\n";
			FramePlan stream;
			stream.rateNumerator = static_cast<int>(seg.rateNumerator);
			stream.rateDenominator = static_cast<int>(seg.rateDenominator);
			const std::vector<size_t> content = contentOfFrame;
			stream.step = [content](int n) { return FrameStep{ true, static_cast<int>(content[(std::min)(static_cast<size_t>(n), content.size() - 1)]), 0 }; };
			const double seconds = 1.0 + static_cast<double>(seg.frames.size()) * seg.rateDenominator / seg.rateNumerator;
			for (int mode = 0; mode < 3; ++mode)
			{
				SetEnvironmentVariableW(L"VP_TEST_DV_UNPACK_FAIL", mode == 2 ? L"1" : nullptr);
				const char* name = mode == 0 ? "CPU unpack" : mode == 1 ? "GPU unpack" : "GPU unpack failing";
				const RunResult r = Run(seg.ReplayEncoding(true), "standard", seconds, true,
					std::string(mode == 0 ? "dv_tunnel_gpu_unpack: off\n" : "dv_tunnel_gpu_unpack: on\n") + settings, false, &stream);
				size_t blacks = 0, restores = 0, fallbackLines = 0;
				std::string headings;
				{
					// The whole log, for the report (%TEMP%\vp-dv-synth-robust-<mode>.log).
					const std::string temp = DvSynthEnv("TEMP");
					std::ofstream full((temp.empty() ? std::string(".") : temp) + "\\vp-dv-synth-robust-" +
						std::to_string(mode) + ".log", std::ios::trunc);
					for (const std::string& l : r.log)
						full << l << "\n";
				}
				for (const std::string& l : r.log)
				{
					blacks += l.find("Dolby Vision transition: presenting black") != std::string::npos ? 1 : 0;
					restores += l.find("Dolby Vision transition: trusted") != std::string::npos ? 1 : 0;
					if (l.find("Fallbacks engaged:") != std::string::npos)
					{
						++fallbackLines;
						if (headings.size() < 600) headings += "\n   " + l;
					}
				}
				Logger::WriteMessage((std::string("GPU ROBUST ") + name + ": presented " + (r.presented ? "yes" : "NO") + ", black episodes " +
					std::to_string(blacks) + ", restores " + std::to_string(restores) + ", final status '" + r.fallbacksStatus + "'" + headings + "\n").c_str());
				Assert::IsTrue(r.presented, HarnessWide(std::string(name) + ": presented\n").c_str());
				Assert::IsTrue(blacks >= 3, (HarnessWide(std::string(name) + ": black on DM loss\n") + r.Tail()).c_str());
				Assert::IsTrue(restores >= 3, (HarnessWide(std::string(name) + ": the picture restored\n") + r.Tail()).c_str());
				// A truncated transfer is rejected by the formatter (the previous picture stays): that is
				// the only conversion failure allowed. No libplacebo error anywhere (the SDR passthrough
				// after EOS used to fail every picture: "Failed swapping endianness").
				size_t conversionFailures = 0, truncated = 0, libplaceboErrors = 0;
				for (const std::string& l : r.log)
				{
					conversionFailures += l.find("Alpha conversion failed") != std::string::npos ? 1 : 0;
					truncated += l.find("incomplete frame (last row blank") != std::string::npos ? 1 : 0;
					libplaceboErrors += l.find("libplacebo [error]") != std::string::npos ? 1 : 0;
				}
				Logger::WriteMessage(("   conversion failures " + std::to_string(conversionFailures) + " (truncated transfers rejected " +
					std::to_string(truncated) + "), libplacebo errors " + std::to_string(libplaceboErrors) + "\n").c_str());
				Assert::IsTrue(conversionFailures <= truncated, (HarnessWide(name) + L": conversion\n" + r.Tail()).c_str());
				Assert::AreEqual<size_t>(0, libplaceboErrors, (HarnessWide(name) + L": libplacebo errors\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("could not be unpacked on the GPU or the CPU"), HarnessWide(name).c_str());
				Assert::IsTrue(r.Logged("EOS boundary; allowing SDR RGB passthrough"), (HarnessWide(name) + L": EOS -> SDR\n" + r.Tail()).c_str());
				// Owner rule (no silent fallbacks): the DM loss is listed while it lasts and released after.
				// PKG-INA1: the same heading line names the row (two separate lines proved nothing).
				Assert::IsTrue(r.LoggedOnOneLine("Fallbacks engaged: ", "Dolby Vision metadata ("),
					(HarnessWide(name) + L": the DM loss under Fallbacks engaged\n" + r.Tail()).c_str());
				Assert::IsTrue(r.fallbacksStatus.find("Dolby Vision metadata") == std::string::npos,
					HarnessWide(std::string(name) + ": released after recovery: " + r.fallbacksStatus).c_str());
				if (mode == 2)
					Assert::IsTrue(r.Logged("Dolby Vision GPU unpack"), (HarnessWide(name) + L": the unpack fallback listed\n" + r.Tail()).c_str());
			}
			SetEnvironmentVariableW(L"VP_TEST_DV_UNPACK_FAIL", nullptr);
		}

		// GPU vs CPU tunnel unpack at 4K: the 2160p corpus streamed at its rate (60p and 24p) with
		// each route; frames dropped, queue and exit latency, and the presentation timing line.
		BEGIN_TEST_METHOD_ATTRIBUTE(DvSynthGpuUnpackPerformance4K)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Corpus")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DvSynthGpuUnpackPerformance4K)
		{
			const HarnessScope harnessScope;
			const std::string root = DvSynthEnv("VP_TEST_DV_SYNTH_CORPUS");
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Corpus, "DvSynthGpuUnpackPerformance4K",
				!root.empty(), "VP_TEST_DV_SYNTH_CORPUS not set"))
				return;
			if (!RequireHardwareOrSkip("DvSynthGpuUnpackPerformance4K")) return;
			const std::string extra = DvSynthEnv("VP_TEST_DV_SYNTH_EXTRA");
			for (const char* name : { "acc-2160p60-p5-r210-high8", "acc-2160p24-p5-r210-low8" })
			{
				RawCorpusSegment seg;
				std::vector<size_t> contentOfFrame;
				Assert::IsTrue(DvSynthLoadSegment(root + "\\" + name, seg, contentOfFrame), HarnessWide(name).c_str());
				g_harnessDolbyVision = true;
				g_harnessWindowWidth = 1920;   // a 1080p window: the 4K picture scaled, as a projector chain might
				g_harnessWindowHeight = 1080;
				FramePlan stream;
				stream.rateNumerator = static_cast<int>(seg.rateNumerator);
				stream.rateDenominator = static_cast<int>(seg.rateDenominator);
				const std::vector<size_t> content = contentOfFrame;
				stream.step = [content](int n) { return FrameStep{ true, static_cast<int>(content[static_cast<size_t>(n) % content.size()]), 0 }; };
				for (const bool gpu : { false, true })
				{
					const RunResult r = Run(seg.ReplayEncoding(true), "standard", 8.0, true,
						std::string(gpu ? "dv_tunnel_gpu_unpack: on\n" : "dv_tunnel_gpu_unpack: off\n") +
						"[vprenderer.Default]\ndithering: off\n" + extra, false, &stream);
					const uint64_t dropped = r.trend.empty() ? 0 : r.trend.back().dropped;
					const uint64_t droppedHalf = r.trend.empty() ? 0 : r.trend[r.trend.size() / 2].dropped;
					char line[1024];
					snprintf(line, sizeof(line), "GPU PERF %s %s unpack: presented %s, frames sent %zu, dropped %llu (second half %llu), median queue %.1f, median exit latency %.1f ms; %s\n",
						name, gpu ? "GPU" : "CPU", r.presented ? "yes" : "NO", r.trend.size(), (unsigned long long)dropped,
						(unsigned long long)(dropped - droppedHalf), Median(r.queueDepths), Median(r.exitLatencyMs), r.presentationStatus.c_str());
					Logger::WriteMessage(line);
					for (const std::string& l : r.log)
						if (l.find("unpacked on the GPU") != std::string::npos || l.find("render time") != std::string::npos ||
							l.find("Frame timing") != std::string::npos)
							Logger::WriteMessage(("   " + l).c_str());
					Assert::IsTrue(r.presented, HarnessWide(std::string(name) + ": presented").c_str());
					if (gpu)
						Assert::IsTrue(r.Logged("Dolby Vision RGB tunnel: picture unpacked on the GPU"), L"the GPU unpack ran");
				}
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CapturePathRunsThroughTheRendererWithFakeDeckLinkFrames)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CapturePathRunsThroughTheRendererWithFakeDeckLinkFrames)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("CapturePathRunsThroughTheRendererWithFakeDeckLinkFrames")) return;
			const std::string gpuLine = "Capture path gpu: ", failed = "Capture path gpu: the GPU unpack failed";
			// gpu, V210: unpacked on the GPU, never failed, frames presented.
			{
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 3.0);
				Assert::IsTrue(r.created, (L"V210 gpu: renderer not created\n" + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("Capture path gpu: V210 unpacked on the GPU"), (L"V210 gpu: the GPU path ran\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged(failed), (L"V210 gpu: no fallback\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("Alpha conversion failed"), (L"V210 gpu: no conversion failure\n" + r.Tail()).c_str());
				Assert::IsTrue(r.presented, (L"V210 gpu: frames presented\n" + r.Tail()).c_str());
			}
			// gpu, UYVY.
			{
				const RunResult r = Run(VideoFrameEncoding::UYVY, "gpu", 2.0);
				Assert::IsTrue(r.Logged("Capture path gpu: UYVY/HDYC unpacked on the GPU"), (L"UYVY gpu: the GPU path ran\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged(failed), (L"UYVY gpu: no fallback\n" + r.Tail()).c_str());
				Assert::IsTrue(r.presented, (L"UYVY gpu: frames presented\n" + r.Tail()).c_str());
			}
			// standard: the CPU formatters, the GPU path never runs (set capture_path: standard in [vprenderer]
			// too so the first frames before $source_rate > 59 locks do not run the default gpu unpack path).
			{
				const RunResult r = Run(VideoFrameEncoding::V210, "standard", 2.0, false, "capture_path: standard\n");
				Assert::IsFalse(r.Logged(gpuLine), (L"standard: no GPU path\n" + r.Tail()).c_str());
				Assert::IsTrue(r.presented, (L"standard: frames presented\n" + r.Tail()).c_str());
			}
			// 23.976p with the de-judder (and estimate ahead, a queue of 4):
			// its next and ahead frames come from raw payloads, unpacked on the
			// GPU too.
			{
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 5.0, true,
					"dejudder_strength: 0.25\nocclusion_mask: on\n");
				Assert::IsTrue(r.Logged("Capture path gpu: V210 unpacked on the GPU"), (L"film gpu: the GPU path ran\n" + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("De-judder: motion estimated"), (L"film gpu: the de-judder estimated from GPU planes\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("uploading the next frame failed"), (L"film gpu: the next frames unpacked\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged(failed), (L"film gpu: no fallback\n" + r.Tail()).c_str());
				Assert::IsTrue(r.presented, (L"film gpu: frames presented\n" + r.Tail()).c_str());
				for (const std::string& line : r.log)
					if (line.find("De-judder") != std::string::npos || line.find("Capture path") != std::string::npos)
						Logger::WriteMessage(line.c_str());
			}
			// gpu with the unpack forced to fail: the fallback, logged once, and
			// the CPU formatters keep the picture going.
			{
				_putenv_s("VP_TEST_CAPTURE_UNPACK_FAIL", "1");
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 3.0);
				_putenv_s("VP_TEST_CAPTURE_UNPACK_FAIL", "");
				Assert::IsTrue(r.Logged(failed), (L"forced failure: the fallback is logged\n" + r.Tail()).c_str());
				int failures = 0;
				for (const std::string& line : r.log) failures += line.find(failed) != std::string::npos ? 1 : 0;
				Assert::AreEqual(1, failures, L"logged once");
				Assert::IsTrue(r.presented, (L"forced failure: frames still presented (CPU path)\n" + r.Tail()).c_str());
			}
		}

		// --- VP's 50/60p interpolation through the renderer (docs/VP-interpolator-50-60-plan.md) ---
		// The source rate is derived from the monitor's refresh (5/6 of it: 50p on a 60 Hz
		// display, whatever the display), never a fixed rate (owner [[vp-general-not-fixed]]).
		static double HarnessMonitorHz()
		{
			return ExactMonitorHz();
		}

		static FramePlan RatePlan(double sourceHz)
		{
			FramePlan plan;
			plan.rateNumerator = static_cast<int>(std::lround(sourceHz * 1000.0));
			plan.rateDenominator = 1000;
			plan.step = [](int n) { FrameStep f; f.content = n; return f; };
			return plan;
		}

		static void ReportInterpolation(const char* name, const RunResult& r)
		{
			Logger::WriteMessage((std::string("== ") + name + ": " + r.dejudderStatus).c_str());
			for (const std::string& line : r.log)
				if (line.find("Interpolation") != std::string::npos || line.find("motion invalidated") != std::string::npos ||
					line.find("interpolated=1") != std::string::npos || line.find("Motion engine") != std::string::npos)
					Logger::WriteMessage(("   " + line).c_str());
		}

		// B3 (ADR-0024): the counters the renderer logs with pipeline_entrance_once on (the last line).
		struct EntranceOnceCounters
		{
			bool found = false;
			unsigned long long a = 0, b = 0, reused = 0, pictures = 0, fallbacks = 0, breaks = 0;
			unsigned long long fallbackFrames = 0;   // source frames that fell back (once per frame)
		};
		static EntranceOnceCounters ReadEntranceOnce(const RunResult& r)
		{
			EntranceOnceCounters c;
			for (const std::string& line : r.log)
			{
				const size_t at = line.find("entrance once (B3): A ");
				if (at == std::string::npos)
					continue;
				unsigned long long a = 0, b = 0, reused = 0, pictures = 0, fallbacks = 0, breaks = 0, fallbackFrames = 0;
				const int n = sscanf_s(line.c_str() + at, "entrance once (B3): A %llu, B ahead %llu, ring reuses %llu, pictures from processed planes %llu, fallbacks %llu, history breaks %llu, fallback frames %llu",
					&a, &b, &reused, &pictures, &fallbacks, &breaks, &fallbackFrames);
				if (n >= 6)
				{
					c.found = true;
					c.a = a; c.b = b; c.reused = reused; c.pictures = pictures; c.fallbacks = fallbacks; c.breaks = breaks;
					c.fallbackFrames = n == 7 ? fallbackFrames : fallbacks;   // an older line: the per-picture count
				}
			}
			return c;
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(EntranceOnceMotionPicturesFromTheProcessedFrames)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EntranceOnceMotionPicturesFromTheProcessedFrames)
		{
			const HarnessScope harnessScope;
			// B3 (pipeline_entrance_once, ADR-0024) through the real renderer, with entrance stages that
			// change the picture (a 1080 source re-based to 720, VP's debander forced on):
			//   - interpolated pictures between frames come from the processed A and B (counted), no
			//     fallback note, no failure; with a stateful stage (the debander's hold) B is processed
			//     ahead once per source frame (A + B per frame at most), re-base alone promotes B ahead
			//     to B's own A (the input side once per source frame);
			//   - a hiccup gap pair (interpolation_fill_gaps) comes from the processed planes too;
			//   - source-warp de-judder extras warp the processed A;
			//   - off (the default): none of it runs (no B3 counters).
			if (!RequireHardwareOrSkip("EntranceOnceMotionPicturesFromTheProcessedFrames")) return;
			const double display = HarnessMonitorHz();
			const std::string on = "[vpv]\npipeline_entrance_once: on\n";
			std::string failures;
			// expectFallback: the run must SHOW the fallback (audit HIGH 2); forceEvery: every Nth picture
			// between frames takes a late fallback (VP_TEST_ENTRANCE_ONCE_FALLBACK_EVERY, audit HIGH 1).
			struct Case { const char* name; double rate; bool film; std::string extra; bool interpolation; bool stateless; bool gap; bool b3;
				bool expectFallback; unsigned forceEvery; };
			const std::string stages = "source_resolution: 720\ndeband_vp: on\n";
			const Case cases[] = {
				{ "interpolation, stateful stages", display * 5.0 / 6.0, false, "interpolation: auto\n" + stages + on, true, false, false, true },
				{ "interpolation, re-base only", display * 5.0 / 6.0, false, "interpolation: auto\nsource_resolution: 720\ndeband_vp: off\ndetail_pulse_stabilise: off\n" + on, true, true, false, true },
				{ "hiccup gap pair", display * 5.0 / 6.0, false, "interpolation: auto\ninterpolation_fill_gaps: on\n" + stages + on, true, false, true, true },
				{ "source-warp extras", 24000.0 / 1001.0, true, "dejudder_strength: 0.25\ndejudder_warp_stage: source\n" + stages + on, false, false, false, true },
				// Render-ahead plans the extras from the monitor's rate (open loop) when a window gets no
				// DXGI statistics: the source-path extras run off screen too.
				{ "source-warp extras, render-ahead", 24000.0 / 1001.0, true,
					"dejudder_strength: 0.25\ndejudder_warp_stage: source\nrender_ahead: on\nrender_ahead_queue_credit: on\n" + stages + on, false, false, false, true },
				{ "off (explicit diagnostic)", display * 5.0 / 6.0, false, "interpolation: auto\n" + stages + "[vpv]\npipeline_entrance_once: off\n", true, false, false, false },
				// The true default (no key): B3 on since 2026-10-24 (ADR-0024).
				{ "default (no key): on", display * 5.0 / 6.0, false, "interpolation: auto\n" + stages, true, false, false, true },
				// HIGH 2: without the estimate ahead every B is processed per picture - shown, not silent.
				{ "estimate ahead off: B per picture, shown", display * 5.0 / 6.0, false,
					"interpolation: auto\ndejudder_estimate_ahead: off\n" + stages + on, true, false, false, true, true, 0u },
				// HIGH 1: late fallbacks of A after B was processed as B's A never restart the history.
				{ "forced late fallbacks: no history restart", display * 5.0 / 6.0, false, "interpolation: auto\n" + stages + on,
					true, false, false, true, true, 3u },
			};
			// B3's stateful path needs C (the frame after B) queued to estimate B's field ahead: the
			// look-ahead queue the delay budget keeps (4 frames); the harness default (3) is too short.
			g_harnessQueueTarget = 5;
			for (const Case& c : cases)
			{
				FramePlan plan = RatePlan(c.rate);
				if (c.film)
				{
					plan.rateNumerator = 24000;
					plan.rateDenominator = 1001;
				}
				const int gap = static_cast<int>(c.rate * 5.0);
				if (c.gap)
					plan.step = [gap](int n) { FrameStep f; f.content = n; f.send = n != gap; return f; };
				if (c.forceEvery)
					SetEnvironmentVariableA("VP_TEST_ENTRANCE_ONCE_FALLBACK_EVERY", std::to_string(c.forceEvery).c_str());
				// Diagnostic A/B (2026-10-26): VP_TEST_EO_UPLOAD = render | early pins capture_upload for every
				// case (prepended, so it stays in the renderer section before the [vpv] lines).
				const std::string upload = RealClip::Env("VP_TEST_EO_UPLOAD");
				const std::string extra = upload.empty() ? c.extra : "capture_upload: " + upload + "\n" + c.extra;
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", c.gap ? 8.5 : 7.0, c.film, extra, false, &plan);
				if (c.forceEvery)
					SetEnvironmentVariableA("VP_TEST_ENTRANCE_ONCE_FALLBACK_EVERY", nullptr);
				const EntranceOnceCounters k = ReadEntranceOnce(r);
				char line[320];
				snprintf(line, sizeof(line), "== %s: presented %s; B3 counters %s: A %llu, B ahead %llu, ring reuses %llu, pictures %llu, fallbacks %llu, fallback frames %llu, history breaks %llu; %s\n",
					c.name, r.presented ? "yes" : "NO", k.found ? "found" : "none", k.a, k.b, k.reused, k.pictures, k.fallbacks, k.fallbackFrames, k.breaks,
					r.fallbacksStatus.c_str());
				Logger::WriteMessage(line);
				const std::string name = c.name;
				const size_t failuresBefore = failures.size();
				{
					// The fallback reasons this run showed (evidence; each distinct heading once).
					std::set<std::string> reasons;
					for (const std::string& logLine : r.log)
						if ((logLine.find("entrance once (") != std::string::npos && logLine.find("Fallbacks engaged") != std::string::npos) ||
							logLine.find("out of sequence") != std::string::npos)
							reasons.insert(logLine);
					for (const std::string& reason : reasons)
						Logger::WriteMessage(("   " + reason).c_str());
				}
				if (!r.presented) failures += name + ": not presented; ";
				if (r.Logged("Interpolation: failed") || r.Logged("warp failed") || r.Logged("marking renderer failed"))
					failures += name + ": a failure was logged; ";
				if (!c.b3)
				{
					if (k.found || r.Logged("entrance once (B3) on"))
						failures += name + ": B3 ran while off; ";
					continue;
				}
				if (!r.Logged("entrance once (B3) on"))
					failures += name + ": the pipeline state does not say B3 is on; ";
				const bool shown = r.fallbacksStatus.find("entrance once") != std::string::npos;
				if (c.expectFallback)
				{
					if (c.forceEvery == 0 && !shown)
						failures += name + ": the fallback is not shown at the end (" + r.fallbacksStatus + "); ";
					if (k.fallbacks == 0)
						failures += name + ": no fallback counted; ";
				}
				else
				{
					if (shown)
						failures += name + ": B3 fell back (" + r.fallbacksStatus + "); ";
					// Start-up only (C not yet queued): a fixed allowance of 3 source frames, plus one per
					// gap in the case (a gap leaves no frame after next); judged per source frame, not per
					// picture (the per-picture count stays logged), and never scaled with the run length.
					const unsigned long long gapsInCase = c.gap ? 1ull : 0ull;
					const unsigned long long allowed = 3ull + gapsInCase;
					if (k.found && k.fallbackFrames > allowed)
					{
						failures += name + ": " + std::to_string(k.fallbackFrames) + " fallback frames (allows " +
							std::to_string(allowed) + "; " + std::to_string(k.fallbacks) + " per-picture fallbacks); ";
						std::vector<size_t> depths;
						for (const RunResult::TrendSample& t : r.trend)
							if (t.seconds >= 2.0) depths.push_back(t.queueDepth);
						if (!depths.empty())
						{
							std::sort(depths.begin(), depths.end());
							Logger::WriteMessage(("   queue depth after 2 s: min " + std::to_string(depths.front()) + ", 5th percentile " +
								std::to_string(depths[depths.size() * 5 / 100]) + " (" + std::to_string(depths.size()) + " samples)\n").c_str());
						}
						for (const std::string& logLine : r.log)
							if (logLine.find("De-judder estimate ahead") != std::string::npos && logLine.find("no frame after next") != std::string::npos)
								Logger::WriteMessage(("   " + logLine + "\n").c_str());
					}
				}
				// HIGH 1: the stateful stages never ran out of sequence (gaps excepted: they skip sequences).
				if (!c.gap && k.found && k.breaks > 0)
					failures += name + ": " + std::to_string(k.breaks) + " stateful history breaks; ";
				if (c.interpolation)
				{
					if (!k.found || k.pictures == 0)
						failures += name + ": no picture from the processed planes; ";
					// The input side per source frame: A + B ahead (stateful), A alone (stateless: B ahead
					// becomes B's A, so A is almost never computed in the draw).
					if (k.found && k.b > 0)
					{
						if (c.stateless && k.a * 5 > k.b)
							failures += name + ": B ahead was not reused as B's A (A " + std::to_string(k.a) + ", B " + std::to_string(k.b) + "); ";
						if (!c.stateless && (k.a + k.b) > 2 * (k.b + 2))
							failures += name + ": more than A + B per source frame; ";
					}
				}
				if (c.gap && !r.Logged("Interpolation: gap pair across"))
					failures += name + ": no gap pair; ";
				// On a failure, the renderer's own lines about the pipeline and the timeline (evidence).
				if (failures.size() != failuresBefore)
					for (const std::string& logLine : r.log)
						if (logLine.find("Entrance") != std::string::npos || logLine.find("Pipeline:") != std::string::npos ||
							logLine.find("Interpolation") != std::string::npos || logLine.find("entrance once") != std::string::npos ||
							logLine.find("Fallbacks engaged") != std::string::npos)
							Logger::WriteMessage(("   " + logLine + "\n").c_str());
				if (!c.interpolation)
					Logger::WriteMessage(("   " + name + ": " + r.dejudderStatus + "\n").c_str());
				if (!c.interpolation && (!k.found || k.pictures == 0))
				{
					// Extras need the display's measured rate, which an off-screen window does not get
					// (DXGI statistics): strict on screen (VP_TEST_HARNESS_ONSCREEN=1), else reported.
					char* onScreen = nullptr;
					size_t length = 0;
					const bool strictExtras = _dupenv_s(&onScreen, &length, "VP_TEST_HARNESS_ONSCREEN") == 0 && onScreen &&
						std::string(onScreen) == "1";
					std::free(onScreen);
					// The run itself shows the renderer knew the display's rate: the de-judder logs its
					// "De-judder phase: cadence ... display X Hz" line only after the timing checks passed
					// (source rate, display rate from the statistics or the open loop, arrival), with X > 0.
					// A known rate means extras must be rendered: strict. Unknown (the line absent, as on
					// an off-screen window without DXGI statistics): reported as PENDING-ONSCREEN below.
					bool displayRateKnown = false;
					for (const std::string& line : r.log)
					{
						const size_t at = line.find("De-judder phase: cadence");
						const size_t hz = at == std::string::npos ? std::string::npos : line.find(", display ", at);
						if (hz != std::string::npos && std::atof(line.c_str() + hz + 10) > 0.0)
							displayRateKnown = true;
					}
					// Render-ahead plans its extras open loop from the monitor's rate: strict everywhere. The
					// closed-loop extras need DXGI statistics, which this laptop's panel never gives (an
					// iGPU-driven panel: windowed or fullscreen) - strict only where they exist.
					if (strictExtras || displayRateKnown || name.find("render-ahead") != std::string::npos)
						failures += name + ": no extra from the processed A; ";
					else
						Logger::WriteMessage(("   PENDING-ONSCREEN " + name + ": no extra rendered off screen (" + r.dejudderStatus + ")\n").c_str());
				}
			}
			Assert::IsTrue(failures.empty(), std::wstring(failures.begin(), failures.end()).c_str());
		}

		// CC-16: dedicated on-screen leg for closed-loop source-warp extras (runs under run_chain_gate.ps1 -OnScreen).
		// Fails closed when display timing is absent (SKIP-NO-DISPLAY-TIMING fails -OnScreen) and asserts real
		// processed-A extras with zero history breaks plus a same-input pipeline_entrance_once: off negative control.
		BEGIN_TEST_METHOD_ATTRIBUTE(EntranceOnceClosedLoopSourceWarpExtrasOnScreen)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuOnScreen")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EntranceOnceClosedLoopSourceWarpExtrasOnScreen)
		{
			const HarnessScope harnessScope;
			if (!OnScreenOptIn("EntranceOnceClosedLoopSourceWarpExtrasOnScreen")) return;
			if (!RequireHardwareOrSkip("EntranceOnceClosedLoopSourceWarpExtrasOnScreen")) return;
			g_harnessQueueTarget = 5;
			const std::string stages = "source_resolution: 720\ndeband_vp: on\n";
			const std::string baseExtra = "dejudder_strength: 0.25\ndejudder_warp_stage: source\n" + stages;
			FramePlan plan = RatePlan(24000.0 / 1001.0);
			plan.rateNumerator = 24000;
			plan.rateDenominator = 1001;
			const RunResult onRun = Run(VideoFrameEncoding::V210, "gpu", 7.0, true,
				baseExtra + "[vpv]\npipeline_entrance_once: on\n", true, &plan);
			bool displayRateKnown = false;
			for (const std::string& line : onRun.log)
			{
				const size_t at = line.find("De-judder phase: cadence");
				const size_t hz = at == std::string::npos ? std::string::npos : line.find(", display ", at);
				if (hz != std::string::npos && std::atof(line.c_str() + hz + 10) > 0.0)
					displayRateKnown = true;
			}
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::DisplayTiming,
				"EntranceOnceClosedLoopSourceWarpExtrasOnScreen", displayRateKnown, onRun.dejudderStatus))
				return;
			const EntranceOnceCounters kOn = ReadEntranceOnce(onRun);
			Assert::IsTrue(onRun.presented, (L"on-screen closed-loop run presented\n" + onRun.Tail()).c_str());
			Assert::IsTrue(kOn.found && kOn.pictures > 0, (L"closed-loop source-warp extras rendered from processed A\n" + onRun.Tail()).c_str());
			Assert::AreEqual(0ull, kOn.breaks, (L"zero stateful history breaks\n" + onRun.Tail()).c_str());
			// Same-input negative control: pipeline_entrance_once: off must not emit B3 counters.
			const RunResult offRun = Run(VideoFrameEncoding::V210, "gpu", 7.0, true,
				baseExtra + "[vpv]\npipeline_entrance_once: off\n", true, &plan);
			const EntranceOnceCounters kOff = ReadEntranceOnce(offRun);
			Assert::IsTrue(offRun.presented, (L"negative control run presented\n" + offRun.Tail()).c_str());
			Assert::IsFalse(kOff.found, (L"negative control: B3 counters absent when pipeline_entrance_once is off\n" + offRun.Tail()).c_str());
		}

		// ---- B3 real-clip acceptance (ADR-0024) ------------------------------------------------
		// A real clip's frames (yuv422p10le from ffmpeg, letterboxed into 1920x1080) as v210 buffers
		// for the harness's picture list (g_harnessDvFrames: one raw frame per content index).
		static bool LoadClipV210(const std::string& id, int frames, std::vector<std::vector<BYTE>>& out, std::string& error)
		{
			const RealClip::Manifest manifest = RealClip::Manifest::Load();
			const RealClip::Clip* clip = manifest.Loaded() ? manifest.Find(id) : nullptr;
			if (!clip)
			{
				error = manifest.Loaded() ? "clip " + id + " not in the manifest" : "no clip manifest (" + manifest.error + ")";
				return false;
			}
			const int w = 1920, h = 1080;
			RealClip::Decoder decoder;
			const std::string filter = "scale=1920:-2,pad=1920:1080:(ow-iw)/2:(oh-ih)/2:black,format=yuv422p10le";
			if (!decoder.OpenRaw(manifest, *clip, filter, "yuv422p10le", error))
				return false;
			const size_t lumaBytes = static_cast<size_t>(w) * h * 2, chromaBytes = static_cast<size_t>(w / 2) * h * 2;
			const size_t rowBytes = static_cast<size_t>((w + 47) / 48) * 128;
			std::vector<uint8_t> raw;
			out.clear();
			for (int i = 0; i < frames && decoder.NextRaw(raw, lumaBytes + 2 * chromaBytes); ++i)
			{
				const uint16_t* Y = reinterpret_cast<const uint16_t*>(raw.data());
				const uint16_t* U = reinterpret_cast<const uint16_t*>(raw.data() + lumaBytes);
				const uint16_t* V = reinterpret_cast<const uint16_t*>(raw.data() + lumaBytes + chromaBytes);
				std::vector<BYTE> frame(rowBytes * h, 0);
				for (int y = 0; y < h; ++y)
				{
					uint32_t* row = reinterpret_cast<uint32_t*>(frame.data() + rowBytes * y);
					const uint16_t* yl = Y + static_cast<size_t>(y) * w;
					const uint16_t* ul = U + static_cast<size_t>(y) * (w / 2);
					const uint16_t* vl = V + static_cast<size_t>(y) * (w / 2);
					auto L = [&](int x) { return static_cast<uint32_t>(yl[(std::min)(x, w - 1)] & 0x3FF); };
					auto Cb = [&](int x) { return static_cast<uint32_t>(ul[(std::min)(x, w / 2 - 1)] & 0x3FF); };
					auto Cr = [&](int x) { return static_cast<uint32_t>(vl[(std::min)(x, w / 2 - 1)] & 0x3FF); };
					for (int pack = 0; pack < (w + 5) / 6; ++pack)
					{
						const int x = pack * 6, c = pack * 3;
						row[pack * 4 + 0] = Cb(c) | (L(x) << 10) | (Cr(c) << 20);
						row[pack * 4 + 1] = L(x + 1) | (Cb(c + 1) << 10) | (L(x + 2) << 20);
						row[pack * 4 + 2] = Cr(c + 1) | (L(x + 3) << 10) | (Cb(c + 2) << 20);
						row[pack * 4 + 3] = L(x + 4) | (Cr(c + 2) << 10) | (L(x + 5) << 20);
					}
				}
				out.push_back(std::move(frame));
			}
			decoder.Close();
			if (out.empty())
				error = "no frame decoded from " + id;
			return !out.empty();
		}

		// The mean high-band energy (|4c - the 4 neighbours|) of a capture's green channel inside the
		// picture rows: the grain/texture measure of the B3 grain criterion.
		static double CaptureHighBand(const std::string& json)
		{
			int w = 0, h = 0;
			const std::vector<int> rgb = LoadCaptureRgb(json, w, h);
			if (w < 8 || h < 8 || rgb.size() < static_cast<size_t>(w) * h * 3)
				return 0.0;
			double sum = 0.0;
			long count = 0;
			const int top = h * 15 / 100, bottom = h * 85 / 100;   // inside the letterbox
			for (int y = (std::max)(1, top); y < (std::min)(h - 1, bottom); ++y)
				for (int x = 1; x < w - 1; ++x)
				{
					auto g = [&](int xx, int yy) { return rgb[(static_cast<size_t>(yy) * w + xx) * 3 + 1]; };
					sum += std::abs(4 * g(x, y) - g(x - 1, y) - g(x + 1, y) - g(x, y - 1) - g(x, y + 1));
					++count;
				}
			return count ? sum / count : 0.0;
		}

		struct EntranceCost { bool found = false; unsigned long long runs = 0, frames = 0; };
		static EntranceCost ReadEntranceCost(const RunResult& r)
		{
			EntranceCost c;
			for (const std::string& line : r.log)
			{
				const size_t at = line.find("Entrance cost: ");
				unsigned long long runs = 0, frames = 0;
				if (at != std::string::npos &&
					sscanf_s(line.c_str() + at, "Entrance cost: %llu input-side runs for %llu source frames", &runs, &frames) == 2)
				{
					c.found = true; c.runs = runs; c.frames = frames;
				}
			}
			return c;
		}

		// Near-black investigation (2026-10-24): a still real frame, the plain draws (interpolation off)
		// against the timeline's pictures (interpolation auto), B3 off, with VP_TEST_NEAR_BLACK_PROFILE
		// (input-profile keys) and VP_TEST_NEAR_BLACK_DEFAULT ([vprenderer.Default] keys) appended, so
		// candidate stages can be switched off without a rebuild. Reports the hashes and whether the
		// timeline pictures equal the plain frame; fails only on a missing capture.
		BEGIN_TEST_METHOD_ATTRIBUTE(NearBlackTimelineVsPlainProbe)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NearBlackTimelineVsPlainProbe)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("NearBlackTimelineVsPlainProbe")) return;
			std::vector<std::vector<BYTE>> clip;
			std::string error;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage,
				"NearBlackTimelineVsPlainProbe", LoadClipV210("tos_1920x800_24p", 48, clip, error), error))
				return;
			g_harnessWindowWidth = 1920;
			g_harnessWindowHeight = 1080;
			g_harnessDvFrames = { clip[clip.size() / 2] };
			const std::string profile = RealClip::Env("VP_TEST_NEAR_BLACK_PROFILE");
			const std::string defaults = RealClip::Env("VP_TEST_NEAR_BLACK_DEFAULT");
			auto unescape = [](std::string t) { size_t k; while ((k = t.find("\\n")) != std::string::npos) t.replace(k, 2, "\n"); return t; };
			const std::string sourceResolution = RealClip::Env("VP_TEST_NEAR_BLACK_SRCRES");   // default 720 (the re-base)
			const std::string stages = "source_resolution: " + (sourceResolution.empty() ? std::string("720") : sourceResolution) +
				"\ndeband_vp: off\ndetail_pulse_stabilise: off\n" + unescape(profile) +
				"[vprenderer.Default]\ndithering: off\ndeband: off\ntemporal_dither: off\n" + unescape(defaults) +
				"[vpv]\npipeline_entrance_once: " + (RealClip::Env("VP_TEST_NEAR_BLACK_B3") == "on" ? "on" : "off") + "\n";
			std::string configErrors;
			auto capturesOf = [&](const std::string& extra) {
				FramePlan plan;
				plan.rateNumerator = 24000;
				plan.rateDenominator = 1001;
				plan.step = [](int) { FrameStep f; f.content = 0; return f; };
				plan.captureTimes = { 3.6, 4.2, 4.8, 5.4 };   // after the start-up settling (~3 s)
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 6.5, false, extra, false, &plan);
				for (const std::string& line : r.log)
				{
					// A rejected configuration silently runs the defaults: the probe's result would be
					// meaningless (2026-10-24: an invalid key dropped the whole profile).
					if (line.find("configuration ignored") != std::string::npos ||
						(line.find("profile '") != std::string::npos && line.find("': invalid ") != std::string::npos))
						configErrors += line;
					if (line.find("DEBUG phase A/B") != std::string::npos || line.find("DEBUG draw trace") != std::string::npos)
						Logger::WriteMessage(("   " + line).c_str());
				}
				return r.captureMetadataList; };
			// VP_TEST_NEAR_BLACK_SECOND overrides the second run's interpolation line (e.g. "off": plain
			// against plain, the run-to-run baseline).
			const std::string second = RealClip::Env("VP_TEST_NEAR_BLACK_SECOND");
			const std::vector<std::string> plain = capturesOf("interpolation: off\n" + stages);
			const std::vector<std::string> timeline = capturesOf("interpolation: " + (second.empty() ? std::string("auto") : second) + "\n" + stages);
			Assert::IsTrue(configErrors.empty(), (L"the probe's configuration was rejected: " + std::wstring(configErrors.begin(), configErrors.end())).c_str());
			// Re-audit MED 2: a regression threshold - the timeline's pictures of a still frame differ
			// from the plain draw in at most 64 pixels (the known residual is ~15 at codes 0-3; it was
			// ~2500 before the interpolator's still rule).
			// The capture sidecar's draw description (picture type, phase, crop/target rectangles).
			auto drawDebugOf = [](const std::string& path) {
				std::ifstream in(path);
				const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
				const size_t at = text.find("\"draw_debug\": \"");
				if (at == std::string::npos) return std::string("(no draw_debug)");
				const size_t from = at + 15, to = text.find('"', from);
				return text.substr(from, to == std::string::npos ? std::string::npos : to - from); };
			int pw = 0, ph = 0;
			const std::vector<int> reference = plain.empty() ? std::vector<int>() : LoadCaptureCodesExact(plain.back(), pw, ph);
			auto countDiffering = [](const std::vector<int>& a, const std::vector<int>& b) -> size_t {
				if (a.size() != b.size() || a.empty()) return static_cast<size_t>(-1);
				size_t differing = 0;
				for (size_t i = 0; i + 2 < a.size(); i += 3)
					differing += (a[i] != b[i] || a[i + 1] != b[i + 1] || a[i + 2] != b[i + 2]) ? 1 : 0;
				return differing;
			};
			size_t worst = 0;
			std::string counts;
			for (const std::string& json : timeline)
			{
				int w = 0, h = 0;
				const std::vector<int> rgb = LoadCaptureCodesExact(json, w, h);
				const size_t differing = (w > 0 && w == pw && h == ph) ? countDiffering(rgb, reference) : static_cast<size_t>(-1);
				worst = (std::max)(worst, differing);
				counts += std::to_string(differing) + " ";
				Logger::WriteMessage(("   capture " + std::to_string(differing) + " px: " + drawDebugOf(json) + "\n").c_str());
			}
			for (const std::string& json : plain)
				Logger::WriteMessage(("   plain: " + drawDebugOf(json) + "\n").c_str());
			Logger::WriteMessage(("== near-black probe [" + profile + " | " + defaults + "]: timeline pictures differing from the plain draw (pixels): " +
				counts + "\n").c_str());
			Assert::IsFalse(plain.empty() || timeline.empty(), L"captures");
			Assert::IsTrue(pw == 1920 && ph == 1080, L"reference capture must be 1920x1080");
			Assert::IsTrue(worst != static_cast<size_t>(-1), L"every timeline capture must match reference dimensions");
			// CC-07 in-test negative control: perturbing 65 pixels by >1 code must trip the >64 threshold.
			{
				std::vector<int> perturbed = reference;
				for (size_t px = 0; px < 65 && px * 3 < perturbed.size(); ++px)
					perturbed[px * 3] = (perturbed[px * 3] + 2) & 1023;
				Assert::AreEqual<size_t>(65, countDiffering(perturbed, reference),
					L"negative control: 65 perturbed pixels must exceed the 64-pixel bar");
			}
			// CC-07: unconditionally enforce worst <= 64 (removed VP_TEST_NEAR_BLACK_STRICT opt-in gate).
			Assert::IsTrue(worst <= 64, (L"timeline pictures differ from the plain draw in " + std::to_wstring(worst) + L" pixels (at most 64)").c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ComputeOnceRealClipAcceptance)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ComputeOnceRealClipAcceptance)
		{
			const HarnessScope harnessScope;
			// COMPUTE-ONCE acceptance (refs/129 addendum 2026-11-13, iface-L-DET section 3): a real film clip in isolated
			// legs (ComputeOnceModule::OnLifecycle(GpuCreated) resets ComputeOnce::Global() and
			// GpuAttribution::Global() at the start of each Run()) with the detectors on (VP_DEBUG_COMPUTE_ONCE=1, read
			// by the renderer DLL's own copy of ComputeOnce.h when it first checks the flag: run this test in its own
			// vstest process):
			//   Leg 0 (shipping-default, skipped in baseline mode): zero overrides (analysis_lane=off per OD 11-29 (1));
			//     verifies U3,U8,U10 counted, lane-only units U6/U7 absent, and zero duplicates/gaps/unattributed/hidden-copies.
			//   Leg 2 (lane-on): enables analysis_lane/frame_analysis_store/resync_event/skeleton_gpu_gap to exercise the
			//     full shared lane (U3,U4,U6,U7,U8,U9,U10) with zero duplicates, zero gpu-unattributed, zero gaps, and zero
			//     CPU/GPU hidden copies.
			// (Leg 1 default-chain with analysis_lane=on lives in ComputeOnceRealClipAcceptance_LaneOnDefaultChain so
			// tracking its pre-existing B4 hidden-U3 defect never masks Leg 0 shipping-default or Leg 2.)
			// VP_COMPUTE_ONCE_BASELINE=1 is the BEFORE run (Leg 2 only): the hidden copies must be non-zero (reported).
			// Every DUPLICATE / HIDDEN-COPY / gap / UNATTRIBUTED line is printed with its callers.
			if (!RequireHardwareOrSkip("ComputeOnceRealClipAcceptance")) return;
			std::vector<std::vector<BYTE>> clip;
			std::string error;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage,
				"ComputeOnceRealClipAcceptance", LoadClipV210("tos_1920x800_24p", 72, clip, error), error))
				return;
			ComputeOnceEnvGuard computeOnceEnv;
			g_harnessWindowWidth = 1920;
			g_harnessWindowHeight = 1080;
			g_harnessDvFrames = clip;
			const int frames = static_cast<int>(clip.size());
			FramePlan plan;
			plan.rateNumerator = 24000;
			plan.rateDenominator = 1001;
			plan.step = [frames](int n) { FrameStep f; f.content = n % frames; return f; };
			plan.captureTimes = { 4.0 };
			const bool baseline = RealClip::Env("VP_COMPUTE_ONCE_BASELINE") == "1";

			// Leg 0 - the SHIPPING configuration, zero overrides (skipped in baseline mode; A2 grant audit condition 1).
			// OD 11-29 (1): analysis_lane, frame_analysis_store, resync_event and skeleton_gpu_gap are all off. Required units
			// (each must be counted; ParseAndAssertComputeOnceLeg checks presence, plus zero duplicates / gaps / unattributed / hidden
			// copies over EVERY unit counted), derived from the slots that run at the shipping defaults (not from a run):
			//   U10 global_motion - motion.estimation: optical_flow on (VpvRendererFields.h:173), motion look-ahead at
			//       MotionAhead::kDefaultDepth (:171) -> MotionAheadProducer notes U10 per pair (MotionAheadProducer.cpp:412/452);
			//   U8 active_picture_rect - motion.consumers: the de-judder matcher runs (warmed at source start) and notes the one
			//       picture rect per frame (DejudderWarp.cpp:4098), independent of the lane;
			//   U3 half_luma_downsample - the motion producer acquires kP1HalfLuma; with no lane it is served by the zero-wait
			//       no-lane P1CpuFill owner fill (HubBootstrap.cpp:69 RegisterP1CpuModule; counted at LaneCpuProducts.h:100).
			// The same set the zero-override leg asserted before W6-1 made the lane default on (e7d39d29e).
			// Profile/tier: the VP-V pathway with NO tier selected - the harness file holds only persist_profile_selection and the
			// [vprenderer.input.low_latency] rule profile (capture_path), so every other key is the renderer's built-in default
			// (cpu-defaults.golden case "empty": optical_flow=on), which is what a fresh install ships; the optical_flow=off rows
			// of that golden are the Original pathway and the Classic / Low tiers, which a user must choose.
			if (!baseline)
			{
				const RunResult rShipping = Run(VideoFrameEncoding::V210, "gpu", 8.0, false, "", false, &plan);
				ParseAndAssertComputeOnceLeg(rShipping, "shipping-default", "U3,U8,U10",
					"== compute-once [shipping-default] expected units: U3,U8,U10 (zero overrides; lane off per OD 11-29 (1); U3 via the no-lane P1CpuFill owner fill)\n",
					false);
				// SHOULD-10: verify analysis_lane genuinely stayed OFF in Leg 0 (U6/U7 have zero callers outside SkeletonModule).
				Assert::IsFalse(ComputeOnceUnitSeenInLastReport(rShipping.log, "U6"),
					L"[shipping-default] analysis_lane defaults OFF: lane-only unit U6 must not run");
				Assert::IsFalse(ComputeOnceUnitSeenInLastReport(rShipping.log, "U7"),
					L"[shipping-default] analysis_lane defaults OFF: lane-only unit U7 must not run");
			}

			// Leg 2 - Lane-On Chain.
			// SkeletonSettings.h:8,13 (analysis_lane: off, skeleton_gpu_gap: off) and VpFrameAnalysisHost.h:88
			// (frame_analysis_store: off) are default-off; enabling them exercises the full shared lane
			// (U3,U4,U6,U7,U8,U9,U10) and publishes P1 ahead for MotionAhead::Producer.
			// The CPU side (tools/compute_once/run_cpu_sample.ps1 sets VP_TEST_CPU_SAMPLE=1): reported, not asserted.
			const bool cpuSample = RealClip::Env("VP_TEST_CPU_SAMPLE") == "1";
			VpTest::CpuSampleProfiler cpu("VideoProcessorVPRenderer.dll");
			if (cpuSample)
				cpu.Start();
			const RunResult rLaneOn = Run(VideoFrameEncoding::V210, "gpu", 8.0, false,
				"[vpv]\nresync_event: on\nframe_analysis_store: on\n[vpv.skeleton]\nanalysis_lane: on\nskeleton_gpu_gap: after_render\nanalysis_lane_chunk_us: 4000\n", false, &plan);
			cpu.Stop();
			computeOnceEnv.Clear();
			if (cpuSample)
				for (const std::string& l : cpu.Report())
					Logger::WriteMessage(("   " + l + "\n").c_str());

			// Non-vacuity (audit L-DET MUST 2): the units the lane-on chain runs on this clip each have a counted row. The set
			// is VP_COMPUTE_ONCE_EXPECT (comma-separated ids) when given, else the full lane-on set below.
			std::string expect = RealClip::Env("VP_COMPUTE_ONCE_EXPECT");
			const bool expectFromEnv = !expect.empty();
			if (expect.empty())
				expect = "U3,U4,U6,U7,U8,U9,U10";
			// WAIVER-LDET-1 condition: the run reports the expected-unit set it used (a narrowed set needs its own waiver).
			const std::string expectLogLine = "== compute-once expected units: " + expect
				+ (expectFromEnv ? " (from VP_COMPUTE_ONCE_EXPECT, NOT the default set)\n" : " (default set, VP_COMPUTE_ONCE_EXPECT unset)\n");
			ParseAndAssertComputeOnceLeg(rLaneOn, "", expect, expectLogLine, baseline);
		}

		// B4 split (audit T1 Condition #1): Leg 1 (S-3a default-chain with explicit analysis_lane: on) separated from
		// ComputeOnceRealClipAcceptance so allow-listing the pre-existing B4 hidden-U3 defect never masks Leg 0 (shipping-default) or Leg 2.
		BEGIN_TEST_METHOD_ATTRIBUTE(ComputeOnceRealClipAcceptance_LaneOnDefaultChain)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ComputeOnceRealClipAcceptance_LaneOnDefaultChain)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("ComputeOnceRealClipAcceptance_LaneOnDefaultChain")) return;
			std::vector<std::vector<BYTE>> clip;
			std::string error;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage,
				"ComputeOnceRealClipAcceptance_LaneOnDefaultChain", LoadClipV210("tos_1920x800_24p", 72, clip, error), error))
				return;
			// SW-HARNESS item 7 (audit S10 N5): VP_COMPUTE_ONCE_BASELINE=1 is ComputeOnceRealClipAcceptance's BEFORE run
			// (Leg 2 only); this leg is not part of it. It reports the classified not-run marker (check_trx_coverage and the
			// chain gate count SKIP-OPT-IN as not executed) instead of returning silently as a pass.
			if (RealClip::Env("VP_COMPUTE_ONCE_BASELINE") == "1")
			{
				Logger::WriteMessage("SKIP-OPT-IN ComputeOnceRealClipAcceptance_LaneOnDefaultChain: VP_COMPUTE_ONCE_BASELINE=1 "
					"selects ComputeOnceRealClipAcceptance's BEFORE run; this leg is not part of it; not run\n");
				return;
			}
			ComputeOnceEnvGuard computeOnceEnv;
			g_harnessWindowWidth = 1920;
			g_harnessWindowHeight = 1080;
			g_harnessDvFrames = clip;
			const int frames = static_cast<int>(clip.size());
			FramePlan plan;
			plan.rateNumerator = 24000;
			plan.rateDenominator = 1001;
			plan.step = [frames](int n) { FrameStep f; f.content = n % frames; return f; };
			plan.captureTimes = { 4.0 };

			// Leg 1 - S-3a lane chain over the defaults. OD 11-29 (1): analysis_lane is OFF by default until camera
			// acceptance, so this leg states analysis_lane=on (its only override); P-11 then demand-raises
			// frame_analysis_store + ResyncExtension FrameSeal while skeleton_gpu_gap stays OFF.
			const RunResult rDefault = Run(VideoFrameEncoding::V210, "gpu", 8.0, false, "[vpv.skeleton]\nanalysis_lane: on\n", false, &plan);
			computeOnceEnv.Clear();
			// SHOULD-10: verify analysis_lane genuinely started under analysis_lane: on (U6/U7 counted).
			Assert::IsTrue(rDefault.presented, L"[default-chain] the clip was presented");
			Assert::IsTrue(ComputeOnceUnitSeenInLastReport(rDefault.log, "U6"),
				L"[default-chain] analysis_lane: on must start the lane and count lane-only unit U6");
			Assert::IsTrue(ComputeOnceUnitSeenInLastReport(rDefault.log, "U7"),
				L"[default-chain] analysis_lane: on must start the lane and count lane-only unit U7");
			ParseAndAssertComputeOnceLeg(rDefault, "default-chain", "U3,U8,U10",
				"== compute-once [default-chain] expected units: U3,U8,U10 (defaults + analysis_lane=on (OD 11-29 (1)) via S-3a + P-11 demand-raising; skeleton_gpu_gap=off)\n",
				false);
		}

		// W6-2 (L-DET multi-clip real-clip replay suite): exercises real encoded clips from the
		// configured real-clip manifest (RealClip::Manifest) across 24p film, dark animation, 59.94p
		// native video, 3:2 pulldown, and 4K HDR10 PQ under explicit analysis_lane: on (OD 11-29 (1):
		// lane is off by default until camera acceptance), asserting computed <= 1 per (frame, variant)
		// (duplicates == 0) AND gpu-unattributed == 0, plus zero gaps / hidden copies.
		// Emits `== ldet-replay ...` rows for tools/check_ldet_replay.py.
		BEGIN_TEST_METHOD_ATTRIBUTE(LDETRealClipReplaySuite)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LDETRealClipReplaySuite)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("LDETRealClipReplaySuite")) return;

			const RealClip::Manifest manifest = RealClip::Manifest::Load();
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage,
				"LDETRealClipReplaySuite", manifest.Loaded(),
				manifest.Loaded() ? std::string() : ("no clip manifest (" + manifest.error + ")")))
				return;

			struct ReplayClipCase
			{
				const char* name;
				const char* clipId;
				int width;
				int height;
				int rateNum;
				int rateDen;
				int decodeFrames;
				double seconds;
				double pqNits;
				const char* expectUnits;
			};
			const ReplayClipCase cases[] = {
				{ "tos_24p_1080p_sdr",       "tos_1920x800_24p",     1920, 1080, 24000, 1001, 64, 6.0,    0.0, "U3,U6,U7,U8,U10" },
				{ "cosmos_24p_1080p_sdr",    "cosmos_1920x800_24p",  1920, 1080, 24000, 1001, 64, 6.0,    0.0, "U3,U6,U7,U8,U10" },
				{ "meridian_60p_1080p_sdr",  "meridian_1920x800_60p",1920, 1080, 60000, 1001, 72, 5.0,    0.0, "U3,U6,U7,U8,U10" },
				{ "tos_32pulldown_5994p_sdr","tos_32_5994p_3min",    1920, 1080, 60000, 1001, 72, 5.0,    0.0, "U3,U6,U7,U8,U10" },
				{ "tos_4k_24p_hdr10",        "tos_1920x800_24p",     3840, 2160, 24000, 1001, 24, 5.0, 1000.0, "U3,U6,U7,U8,U10" },
			};

			const std::string clipFilter = RealClip::Env("VP_LDET_CLIPS");
			// SLICE7-M-02: reject unknown/misspelled clip tokens in VP_LDET_CLIPS instead of silently ignoring them.
			if (!clipFilter.empty())
			{
				for (size_t at = 0; at <= clipFilter.size();)
				{
					size_t end = clipFilter.find(',', at);
					if (end == std::string::npos)
						end = clipFilter.size();
					const std::string token = clipFilter.substr(at, end - at);
					if (!token.empty())
					{
						bool known = false;
						for (const ReplayClipCase& c : cases)
							if (token == c.name) { known = true; break; }
						if (!known)
							Assert::Fail((L"VP_LDET_CLIPS contains unknown clip token: " +
								std::wstring(token.begin(), token.end())).c_str());
					}
					at = end + 1;
				}
			}
			auto clipSelected = [&clipFilter](const char* name) {
				if (clipFilter.empty())
					return true;
				for (size_t at = 0; at <= clipFilter.size();)
				{
					size_t end = clipFilter.find(',', at);
					if (end == std::string::npos)
						end = clipFilter.size();
					if (clipFilter.substr(at, end - at) == name)
						return true;
					at = end + 1;
				}
				return false;
			};

			auto loadV210Scaled = [&manifest](const std::string& id, int w, int h, int maxFrames,
				std::vector<std::vector<BYTE>>& out, std::string& error) -> bool {
				const RealClip::Clip* clip = manifest.Find(id);
				if (!clip)
				{
					error = "clip " + id + " not in manifest";
					return false;
				}
				RealClip::Decoder decoder;
				const std::string filter = "scale=" + std::to_string(w) + ":-2,pad=" + std::to_string(w) + ":" + std::to_string(h)
					+ ":(ow-iw)/2:(oh-ih)/2:black,format=yuv422p10le";
				if (!decoder.OpenRaw(manifest, *clip, filter, "yuv422p10le", error))
					return false;
				const size_t lumaBytes = static_cast<size_t>(w) * h * 2;
				const size_t chromaBytes = static_cast<size_t>(w / 2) * h * 2;
				const size_t rowBytes = static_cast<size_t>((w + 47) / 48) * 128;
				std::vector<uint8_t> raw;
				out.clear();
				for (int i = 0; i < maxFrames && decoder.NextRaw(raw, lumaBytes + 2 * chromaBytes); ++i)
				{
					const uint16_t* Y = reinterpret_cast<const uint16_t*>(raw.data());
					const uint16_t* U = reinterpret_cast<const uint16_t*>(raw.data() + lumaBytes);
					const uint16_t* V = reinterpret_cast<const uint16_t*>(raw.data() + lumaBytes + chromaBytes);
					std::vector<BYTE> frame(rowBytes * h, 0);
					for (int y = 0; y < h; ++y)
					{
						uint32_t* row = reinterpret_cast<uint32_t*>(frame.data() + rowBytes * y);
						const uint16_t* yl = Y + static_cast<size_t>(y) * w;
						const uint16_t* ul = U + static_cast<size_t>(y) * (w / 2);
						const uint16_t* vl = V + static_cast<size_t>(y) * (w / 2);
						auto L = [&](int x) { return static_cast<uint32_t>(yl[(std::min)(x, w - 1)] & 0x3FF); };
						auto Cb = [&](int x) { return static_cast<uint32_t>(ul[(std::min)(x, w / 2 - 1)] & 0x3FF); };
						auto Cr = [&](int x) { return static_cast<uint32_t>(vl[(std::min)(x, w / 2 - 1)] & 0x3FF); };
						for (int pack = 0; pack < (w + 5) / 6; ++pack)
						{
							const int x = pack * 6, c = pack * 3;
							row[pack * 4 + 0] = Cb(c) | (L(x) << 10) | (Cr(c) << 20);
							row[pack * 4 + 1] = L(x + 1) | (Cb(c + 1) << 10) | (L(x + 2) << 20);
							row[pack * 4 + 2] = Cr(c + 1) | (L(x + 3) << 10) | (Cb(c + 2) << 20);
							row[pack * 4 + 3] = L(x + 4) | (Cr(c + 2) << 10) | (L(x + 5) << 20);
						}
					}
					out.push_back(std::move(frame));
				}
				decoder.Close();
				if (out.empty())
					error = "no frame decoded from " + id;
				return !out.empty();
			};

			struct LdetEnvGuard
			{
				bool active = true;
				LdetEnvGuard()
				{
					const std::wstring one = L"1";
					SetHarnessEnvironment(L"VP_DEBUG_COMPUTE_ONCE", &one);
					ComputeOnce::RefreshFromEnvironment();
				}
				void Clear()
				{
					if (active)
					{
						SetHarnessEnvironment(L"VP_DEBUG_COMPUTE_ONCE", nullptr);
						ComputeOnce::RefreshFromEnvironment();
						active = false;
					}
				}
				~LdetEnvGuard() { Clear(); }
			} computeOnceEnv;

			int executed = 0;
			int skipped = 0;
			for (const ReplayClipCase& c : cases)
			{
				if (!clipSelected(c.name))
					continue;
				std::vector<std::vector<BYTE>> clip;
				std::string error;
				if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage,
					(std::string("LDETRealClipReplaySuite:") + c.name).c_str(),
					loadV210Scaled(c.clipId, c.width, c.height, c.decodeFrames, clip, error), error))
				{
					++skipped;
					continue;
				}

				g_harnessDolbyVision = false;
				g_harnessPqSourceNits = c.pqNits;
				g_harnessWidth = c.width;
				g_harnessHeight = c.height;
				g_harnessWindowWidth = c.width;
				g_harnessWindowHeight = c.height;
				g_harnessDvFrames = std::move(clip);

				const int frames = static_cast<int>(g_harnessDvFrames.size());
				FramePlan plan;
				plan.rateNumerator = c.rateNum;
				plan.rateDenominator = c.rateDen;
				plan.step = [frames](int n) { FrameStep f; f.content = n % frames; return f; };
				plan.captureTimes = { c.seconds * 0.5 };

				// Full lane-on config matching ComputeOnceRealClipAcceptance Leg 2 (OD 11-29 (1): lane defaults OFF until
				// camera acceptance; enabling the full lane with skeleton_gpu_gap avoids the ungranted-lane B4 seam while
				// exercising U3,U6,U7,U8,U10 across all 5 clips).
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", c.seconds, false,
					"[vpv]\nresync_event: on\nframe_analysis_store: on\n[vpv.skeleton]\nanalysis_lane: on\nskeleton_gpu_gap: after_render\nanalysis_lane_chunk_us: 4000\n", false, &plan);
				g_harnessDvFrames.clear();
				++executed;

				size_t from = r.log.size();
				for (size_t i = 0; i < r.log.size(); ++i)
					if (r.log[i].find("Compute-once report (") != std::string::npos)
						from = i;
				std::string summary;
				for (size_t i = from; i < r.log.size(); ++i)
				{
					const std::string& l = r.log[i];
					if (l.find("Compute-once summary ") != std::string::npos)
						summary = l;
					if (l.find("Compute-once DUPLICATE ") != std::string::npos || l.find("Compute-once HIDDEN-COPY ") != std::string::npos
						|| l.find("Compute-once gap ") != std::string::npos || l.find("Compute-once gpu UNATTRIBUTED ") != std::string::npos
						|| l.find("Compute-once gpu HIDDEN-COPY ") != std::string::npos || l.find("Compute-once unit ") != std::string::npos)
					{
						Logger::WriteMessage(("   [" + std::string(c.name) + "] " + l + (l.empty() || l.back() != '\n' ? "\n" : "")).c_str());
					}
				}

				auto field = [&summary](const char* name) {
					const std::string key = std::string(" ") + name + " ";
					const size_t at = summary.find(key);
					return at == std::string::npos ? -1LL : std::atoll(summary.c_str() + at + key.size());
				};
				const long long duplicates = field("duplicates");
				const long long unattributed = field("gpu-unattributed");
				const long long passes = field("gpu-passes");
				const long long gaps = field("gaps");
				const long long hidden = field("hidden-copies");
				const long long gpuHidden = field("gpu-hidden-copies");
				const long long rulesMatched = field("gpu-rules-matched");
				// P-TOOLS Item 3: the replay row carries the summary's private-rule and not-instrumented counts and the
				// logged not-instrumented unit names, so tools/check_ldet_replay.py judges them on replay rows too.
				const long long privateRulesMatched = field("gpu-private-rules-matched");
				const long long notInstrumented = field("not-instrumented");
				std::string notInstrumentedUnits;
				long long notInstrumentedLines = 0;
				const std::string notInstrumentedKey = "Compute-once not-instrumented ";
				for (size_t i = from; i < r.log.size(); ++i)
				{
					const size_t at = r.log[i].find(notInstrumentedKey);
					if (at == std::string::npos)
						continue;
					const size_t unitAt = at + notInstrumentedKey.size();
					const size_t unitEnd = r.log[i].find_first_of(" :", unitAt);
					const std::string unit = r.log[i].substr(unitAt, unitEnd == std::string::npos ? std::string::npos : unitEnd - unitAt);
					notInstrumentedUnits += (notInstrumentedUnits.empty() ? "" : ",") + unit;
					++notInstrumentedLines;
				}

				const std::string expect = RealClip::Env("VP_COMPUTE_ONCE_EXPECT").empty()
					? std::string(c.expectUnits) : RealClip::Env("VP_COMPUTE_ONCE_EXPECT");
				std::string missing;
				std::string checkedList;
				size_t checkedUnits = 0;
				for (size_t at = 0; at <= expect.size();)
				{
					size_t end = expect.find(',', at);
					if (end == std::string::npos)
						end = expect.size();
					std::string unit = expect.substr(at, end - at);
					at = end + 1;
					const size_t first = unit.find_first_not_of(" \t\r\n");
					if (first == std::string::npos)
						continue;
					unit = unit.substr(first, unit.find_last_not_of(" \t\r\n") - first + 1);
					++checkedUnits;
					checkedList += (checkedList.empty() ? "" : ",") + unit;
					bool seen = false;
					for (size_t i = from; i < r.log.size() && !seen; ++i)
						seen = r.log[i].find("Compute-once unit " + unit + " variant ") != std::string::npos;
					if (!seen)
						missing += (missing.empty() ? "" : ",") + unit;
				}

				const std::string hdrTag = c.pqNits > 0.0 ? ("pq" + std::to_string(static_cast<int>(c.pqNits))) : std::string("sdr");
				Logger::WriteMessage(("== ldet-replay clip=" + std::string(c.name)
					+ " source=" + std::string(c.clipId)
					+ " dims=" + std::to_string(c.width) + "x" + std::to_string(c.height)
					+ " rate=" + std::to_string(c.rateNum) + "/" + std::to_string(c.rateDen)
					+ " hdr=" + hdrTag
					+ " presented=" + std::string(r.presented ? "yes" : "NO")
					+ " duplicates=" + std::to_string(duplicates)
					+ " gpu-unattributed=" + std::to_string(unattributed)
					+ " gpu-passes=" + std::to_string(passes)
					+ " gaps=" + std::to_string(gaps)
					+ " hidden-copies=" + std::to_string(hidden)
					+ " gpu-hidden-copies=" + std::to_string(gpuHidden)
					+ " gpu-rules-matched=" + std::to_string(rulesMatched)
					+ " gpu-private-rules-matched=" + std::to_string(privateRulesMatched)
					+ " not-instrumented=" + std::to_string(notInstrumented)
					+ " not-instrumented-units=" + (notInstrumentedUnits.empty() ? std::string("none") : notInstrumentedUnits)
					+ " expected=" + (checkedList.empty() ? std::string("none") : checkedList)
					+ " missing=" + (missing.empty() ? std::string("none") : missing) + "\n").c_str());

				const std::string tagStr = std::string("[") + c.name + "] ";
				const std::wstring wTag(tagStr.begin(), tagStr.end());
				Assert::IsTrue(checkedUnits > 0u, (wTag + L"VP_COMPUTE_ONCE_EXPECT produced 0 valid expected units").c_str());
				Assert::IsTrue(r.presented, (wTag + L"clip must present frames").c_str());
				Assert::IsFalse(summary.empty(), (wTag + L"missing Compute-once summary in log").c_str());
				Assert::IsTrue(passes > 0, (wTag + L"GPU attribution must see >0 passes").c_str());
				Assert::IsTrue(rulesMatched > 0, (wTag + L"GPU attribution rules must match >0 passes").c_str());
				Assert::IsTrue(missing.empty(), (wTag + L"expected units missing: " + std::wstring(missing.begin(), missing.end())).c_str());
				Assert::AreEqual(0LL, duplicates, (wTag + L"computed <= 1 per (frame, variant) violated (duplicates > 0)").c_str());
				Assert::AreEqual(0LL, unattributed, (wTag + L"gpuUnattributed must be 0").c_str());
				Assert::AreEqual(0LL, gaps, (wTag + L"Compute-once gaps must be 0").c_str());
				Assert::AreEqual(0LL, hidden, (wTag + L"CPU hidden-copies must be 0").c_str());
				Assert::AreEqual(0LL, gpuHidden, (wTag + L"GPU hidden-copies must be 0").c_str());
				Assert::AreEqual(0LL, privateRulesMatched, (wTag + L"GPU private-copy rules matched must be 0").c_str());
				Assert::AreEqual(notInstrumentedLines, notInstrumented,
					(wTag + L"summary not-instrumented count must equal the logged not-instrumented lines").c_str());
			}
			computeOnceEnv.Clear();
			if (executed == 0)
			{
				Assert::IsTrue(skipped > 0, L"VP_LDET_CLIPS matched no clips and no SKIP-NO-FOOTAGE occurred");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(EntranceOnceRealClipAcceptance)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EntranceOnceRealClipAcceptance)
		{
			const HarnessScope harnessScope;
			// B3 acceptance on a real film clip (ADR-0024), 24p in the display's rate with interpolation
			// (the timeline: B3's main case), entrance stages that change the picture (re-base to 720,
			// VP deband on, detail pulse on by default), the output captured at 1920x1080:
			//   1 identity: a still real frame - every capture (pictures between frames included) is
			//     byte-identical to the plain processed frame (interpolation off), B3 on;
			//   2 continuity: B processed ahead IS B drawn as A (B's own field ahead; the draw never
			//     recomputes A), no fallback;
			//   5 grain: the captures' high-band energy with B3 on is at least 90% of B3 off;
			//   6 cost: input-side runs per source frame drop (reported; target 2-3x);
			//   8 signal: interpolation off, B3 on is byte-identical to B3 off (the ring's copy exact).
			if (!RequireHardwareOrSkip("EntranceOnceRealClipAcceptance")) return;
			std::vector<std::vector<BYTE>> clip;
			std::string error;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage,
				"EntranceOnceRealClipAcceptance", LoadClipV210("tos_1920x800_24p", 72, clip, error), error))
				return;
			wchar_t tempPath[MAX_PATH] = {};
			GetTempPathW(MAX_PATH, tempPath);
			const std::wstring shots = std::wstring(tempPath) + L"vp-b3-acceptance";
			CreateDirectoryW(shots.c_str(), nullptr);
			g_harnessWindowWidth = 1920;
			g_harnessWindowHeight = 1080;
			const std::string stages = "source_resolution: 720\ndeband_vp: on\n[vprenderer.Default]\ndithering: off\ndeband: off\n";
			const std::string on = "[vpv]\npipeline_entrance_once: on\n";
			const std::string off = "[vpv]\npipeline_entrance_once: off\n";   // explicit: never overridden by VP_TEST_ENTRANCE_ONCE
			std::string failures;
			const int frames = static_cast<int>(clip.size());
			g_harnessQueueTarget = 5;   // C queued for B's field ahead (the delay budget's look-ahead)
			auto motionPlan = [frames]() {
				FramePlan p;
				p.rateNumerator = 24000;
				p.rateDenominator = 1001;
				p.step = [frames](int n) { FrameStep f; f.content = n % frames; return f; };
				p.captureTimes = { 3.0, 4.0, 5.0, 6.0, 7.0 };
				return p; };
			// 5 + 6 (+2): motion, B3 off then on.
			double band[2] = { 0.0, 0.0 };
			EntranceCost cost[2];
			for (int b3 = 0; b3 < 2; ++b3)
			{
				g_harnessDvFrames = clip;
				FramePlan plan = motionPlan();
				// film = false: interpolation's timeline at 23.976 (the de-judder profile would take the
				// rendered warp instead: B3 has nothing to do there).
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 8.0, false, "interpolation: auto\ndejudder_strength: 0\n" + stages + (b3 ? on : off), false, &plan);
				double sum = 0.0;
				int n = 0;
				for (const std::string& json : r.captureMetadataList)
				{
					const double e = CaptureHighBand(json);
					if (e > 0.0) { sum += e; ++n; }
				}
				band[b3] = n ? sum / n : 0.0;
				cost[b3] = ReadEntranceCost(r);
				{
					std::ofstream dump(std::wstring(shots) + (b3 ? L"\\b3-motion-on.log" : L"\\b3-motion-off.log"), std::ios::trunc);
					for (const std::string& logLine : r.log) dump << logLine;
				}
				for (const std::string& logLine : r.log)
					if (logLine.find("nterpolat") != std::string::npos || logLine.find("De-judder:") != std::string::npos ||
						logLine.find("Motion engine") != std::string::npos || logLine.find("Pipeline:") != std::string::npos)
						Logger::WriteMessage(("   " + logLine).c_str());
				const EntranceOnceCounters k = ReadEntranceOnce(r);
				char line[400];
				snprintf(line, sizeof(line), "== real clip motion, B3 %s: presented %s, captures %d, high band %.3f, input-side runs %llu for %llu source frames; "
					"B3 A %llu, B ahead %llu, pictures %llu, fallbacks %llu; %s\n", b3 ? "on" : "off", r.presented ? "yes" : "NO", n, band[b3],
					cost[b3].runs, cost[b3].frames, k.a, k.b, k.pictures, k.fallbacks, r.fallbacksStatus.c_str());
				Logger::WriteMessage(line);
				if (!r.presented) failures += std::string("motion B3 ") + (b3 ? "on" : "off") + ": not presented; ";
				if (n == 0) failures += std::string("motion B3 ") + (b3 ? "on" : "off") + ": no capture; ";
				if (b3)
				{
					if (!k.found || k.pictures == 0) failures += "motion B3 on: no picture from the processed planes; ";
					if (r.fallbacksStatus.find("entrance once") != std::string::npos)
						failures += "motion B3 on: fell back (" + r.fallbacksStatus + "); ";
					// 2: the draw found B's A made ahead (the input side once per source frame).
					// Audit HIGH 1/2: start-up fallbacks only, and the stateful history never restarted.
					if (k.found && k.fallbackFrames > 3)
						failures += "motion B3 on: " + std::to_string(k.fallbackFrames) + " fallback frames (start-up allows 3; " +
							std::to_string(k.fallbacks) + " per-picture); ";
					if (k.found && k.breaks > 0)
						failures += "motion B3 on: " + std::to_string(k.breaks) + " stateful history breaks; ";
					if (k.found && k.b > 10 && k.a * 10 > k.b)
						failures += "motion B3 on: B ahead was not B's A (A " + std::to_string(k.a) + ", B " + std::to_string(k.b) + "); ";
				}
			}
			if (band[0] > 0.0 && band[1] < 0.9 * band[0])
				failures += "grain: high band " + std::to_string(band[1]) + " with B3 vs " + std::to_string(band[0]) + " without (below 90%); ";
			if (cost[0].found && cost[1].found && cost[0].frames > 0 && cost[1].frames > 0)
			{
				const double off = static_cast<double>(cost[0].runs) / cost[0].frames, onRuns = static_cast<double>(cost[1].runs) / cost[1].frames;
				char line[200];
				snprintf(line, sizeof(line), "== input-side runs per source frame: B3 off %.2f, on %.2f (%.2fx lower)\n", off, onRuns, onRuns > 0.0 ? off / onRuns : 0.0);
				Logger::WriteMessage(line);
				if (!(onRuns < off))
					failures += "cost: input-side runs per source frame did not drop; ";
			}
			else
				failures += "cost: the counters were not logged; ";
			// 1 + 8: a still real frame, captured four times in each of three runs - B3 off and on
			// without motion pictures (the plain processed frame), and B3 on with interpolation. The
			// stages that change the picture without temporal state (re-base, VP deband) - the plain
			// frame must be deterministic for an identity criterion; the runs check that first.
			{
				g_harnessDvFrames = { clip[clip.size() / 2] };
				// The VP debander's threshold follows the source readings (bitrate quality), which move
				// over a run: re-base alone gives a deterministic plain frame.
				const std::string stillStages = "source_resolution: 720\ndeband_vp: off\ndetail_pulse_stabilise: off\n"
					"[vprenderer.Default]\ndithering: off\ndeband: off\ntemporal_dither: off\ncnn_residual_stabilise: off\nssim_residual_stabilise: off\nadaptive_upscale: off\nadaptive_downscale: off\n";
				auto hashesOf = [&](const std::string& extra) {
					FramePlan plan;
					plan.rateNumerator = 24000;
					plan.rateDenominator = 1001;
					plan.step = [](int) { FrameStep f; f.content = 0; return f; };
					plan.captureTimes = { 3.6, 4.2, 4.8, 5.4 };   // after the start-up settling (~3 s)
					const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 6.5, false, extra, false, &plan);
					{
						static int runIndex = 0;
						std::ofstream dump(std::wstring(shots) + L"\\b3-still-" + std::to_wstring(runIndex++ % 4) + L".log", std::ios::trunc);
						for (const std::string& logLine : r.log) dump << logLine;
						for (const std::string& json : r.captureMetadataList) dump << "CAPTURE " << json << "\n";
					}
					std::set<std::string> hashes;
					for (const std::string& json : r.captureMetadataList)
					{
						RunResult one;
						one.captureMetadata = json;
						const std::string hsh = CaptureHash(one);
						if (!hsh.empty()) hashes.insert(hsh);
					}
					return hashes; };
				auto list = [](const std::set<std::string>& hashes) {
					std::string out;
					for (const std::string& hsh : hashes) out += hsh.substr(0, 12) + " ";
					return out.empty() ? std::string("none ") : out; };
				const std::set<std::string> plainOff = hashesOf("interpolation: off\n" + stillStages + off);
				const std::set<std::string> plainOn = hashesOf("interpolation: off\n" + stillStages + on);
				const std::set<std::string> motionOn = hashesOf("interpolation: auto\n" + stillStages + on);
				// Reference (reported): today's motion path (B3 off) on the same still.
				const std::set<std::string> motionOff = hashesOf("interpolation: auto\n" + stillStages + off);
				Logger::WriteMessage(("== still real frame: interpolation B3 off " + list(motionOff) + "\n").c_str());
				Logger::WriteMessage(("== still real frame: plain B3 off " + list(plainOff) + "| plain B3 on " + list(plainOn) +
					"| interpolation B3 on " + list(motionOn) + "\n").c_str());
				if (plainOff.empty() || plainOn.empty() || motionOn.empty())
					failures += "still: a capture is missing; ";
				else if (plainOff.size() != 1)
					failures += "still: the plain processed frame is not deterministic with B3 off (" + list(plainOff) + "); ";
				else
				{
					if (plainOn != plainOff)
						failures += "still: B3 on differs from B3 off without motion pictures (criterion 8); ";
					// Criterion 1 at the output: the timeline's pictures between frames differ from the
					// plain draws by 1 code in ~0.01% of pixels WITH B3 OFF TOO (downstream of the entrance;
					// docs/design 3.8c), so the output comparison is reported, and criterion 1 is asserted
					// at B3's own boundary (EntranceOnceInterpolatorIsExactOnStillOrInvalidVectors).
					if (motionOn != plainOff)
						Logger::WriteMessage(("   still: timeline pictures differ from the plain frame at the output (B3 on "
							+ std::to_string(motionOn.size()) + " hashes; B3 off " + std::to_string(motionOff.size()) + " hashes, same behaviour)\n").c_str());
				}
			}
			g_harnessDvFrames.clear();
			Assert::IsTrue(failures.empty(), std::wstring(failures.begin(), failures.end()).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(InterpolationRunsAtAMeasuredRateMismatch)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(InterpolationRunsAtAMeasuredRateMismatch)
		{
			const HarnessScope harnessScope;
			// auto at a non-integer ratio interpolates (the estimate runs for a video-rate
			// source); at the display's own rate it passes through; off logs nothing.
			if (!RequireHardwareOrSkip("InterpolationRunsAtAMeasuredRateMismatch")) return;
			const double display = HarnessMonitorHz();
			{
				const FramePlan plan = RatePlan(display * 5.0 / 6.0);
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 4.0, false, "interpolation: auto\n", false, &plan);
				ReportInterpolation("mismatch, auto", r);
				Assert::IsTrue(r.presented, (L"mismatch: frames presented\n" + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("Interpolation: interpolating"), (L"mismatch: interpolating\n" + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("De-judder: motion estimated"), (L"mismatch: the motion estimated for the video source\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("Interpolation: failed"), (L"mismatch: no interpolation failure\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("extra render failed") || r.Logged("extra present failed"), (L"mismatch: no render failure\n" + r.Tail()).c_str());
			}
			{
				const FramePlan plan = RatePlan(display);
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 3.0, false, "interpolation: auto\n", false, &plan);
				ReportInterpolation("display rate, auto", r);
				Assert::IsTrue(r.Logged("Interpolation: whole ratio: passes through"), (L"1:1: untouched\n" + r.Tail()).c_str());
				// vector_demand: the analysis consumers may estimate; VP synthesises nothing at 1:1.
				const std::string synthesis = r.VpMotionSynthesisViolations();
				Assert::IsTrue(synthesis.empty(), (L"1:1: no VP motion synthesis: " + std::wstring(synthesis.begin(), synthesis.end()) + L"\n" + r.Tail()).c_str());
			}
			{
				const FramePlan plan = RatePlan(display * 5.0 / 6.0);
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 3.0, false, "", false, &plan);
				// Anchor: the run presented and its log was captured (the GPU capture path ran).
				Assert::IsTrue(r.presented, (L"off: frames presented\n" + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("Capture path gpu: V210 unpacked on the GPU"), (L"off: the run's log is there\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("Interpolation:"), (L"off by default\n" + r.Tail()).c_str());
				const std::string synthesis = r.VpMotionSynthesisViolations();
				Assert::IsTrue(synthesis.empty(), (L"off: no VP motion synthesis: " + std::wstring(synthesis.begin(), synthesis.end()) + L"\n" + r.Tail()).c_str());
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(InterpolationLowLatencyFromTheFirstFrame)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(InterpolationLowLatencyFromTheFirstFrame)
		{
			const HarnessScope harnessScope;
			// Zero queue / low latency: never interpolate, never wait for B (today's output),
			// from the first frame (the queue profile applied before Build, as the app does).
			if (!RequireHardwareOrSkip("InterpolationLowLatencyFromTheFirstFrame")) return;
			const FramePlan plan = RatePlan(HarnessMonitorHz() * 5.0 / 6.0);
			g_harnessApplySnapshot = true;
			g_harnessQueueTarget = 1;   // as the profile's target_frames 1 (the harness overrides the snapshot's target)
			const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 4.0, false,
				"interpolation: auto\n[queue.Low_Latency]\nqueue_size: 4\ntarget_frames: 1\n", false, &plan);
			g_harnessQueueTarget = 0;
			g_harnessApplySnapshot = false;
			ReportInterpolation("low latency", r);
			Assert::IsTrue(r.presented, (L"frames presented\n" + r.Tail()).c_str());
			Assert::IsTrue(r.Logged("Interpolation: low-latency queue"), (L"off in low latency\n" + r.Tail()).c_str());
			Assert::IsFalse(r.Logged("Interpolation: interpolating"), (L"never interpolating\n" + r.Tail()).c_str());
			Assert::IsFalse(r.Logged("Motion ahead: engaged"), (L"no look-ahead\n" + r.Tail()).c_str());
			// interpolated=1 lines come from the live extras planner (on screen only); off screen the
			// anchor is the capture path's line, so the negative checks read a real log.
			Assert::IsTrue(r.Logged("Capture path gpu: V210 unpacked on the GPU"), (L"the run's log is there\n" + r.Tail()).c_str());
			Assert::IsFalse(r.Logged("interpolated=1"), (L"no interpolated picture\n" + r.Tail()).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(InterpolationStreamFaultsFallBackAndRecover)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(InterpolationStreamFaultsFallBackAndRecover)
		{
			const HarnessScope harnessScope;
			// Missed frames and a resync during interpolation: the vectors are invalidated
			// (MotionValidity), the interpolator holds, and it estimates again on a fresh pair.
			if (!RequireHardwareOrSkip("InterpolationStreamFaultsFallBackAndRecover")) return;
			const double source = HarnessMonitorHz() * 5.0 / 6.0;
			auto after = [](const RunResult& r, const std::string& marker, const std::string& text)
			{
				bool seen = false;
				for (const std::string& line : r.log)
				{
					if (line.find(marker) != std::string::npos) seen = true;
					else if (seen && line.find(text) != std::string::npos) return true;
				}
				return false;
			};
			{
				FramePlan plan = RatePlan(source);
				plan.step = [](int n) { FrameStep f; f.content = n; f.send = !(n == 80 || n == 81 || (n >= 120 && n <= 122)); return f; };
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 5.0, false, "interpolation: auto\n", false, &plan);
				ReportInterpolation("missed frames", r);
				Assert::IsTrue(r.Logged("capture missed"), (L"missed: counted\n" + r.Tail()).c_str());
				Assert::IsTrue(after(r, "capture missed", "motion invalidated"), (L"missed: vectors invalidated\n" + r.Tail()).c_str());
				Assert::IsTrue(after(r, "motion invalidated", "De-judder: estimating again"), (L"missed: recovers\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("Interpolation: failed"), (L"missed: no failure\n" + r.Tail()).c_str());
				Assert::IsTrue(r.presented);
			}
			{
				FramePlan plan = RatePlan(source);
				plan.resetAtSeconds = 2.0;
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 5.0, false, "interpolation: auto\n", false, &plan);
				ReportInterpolation("resync", r);
				Assert::IsTrue(r.Logged("motion invalidated (resync"), (L"resync: released\n" + r.Tail()).c_str());
				Assert::IsTrue(after(r, "motion invalidated (resync", "De-judder: estimating again"), (L"resync: recovers\n" + r.Tail()).c_str());
				Assert::IsTrue(r.presented);
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(InterpolationIsExclusiveWithSmoothMotion)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(InterpolationIsExclusiveWithSmoothMotion)
		{
			const HarnessScope harnessScope;
			// One motion engine (owner 2026-10-15): with libplacebo's smooth motion selected,
			// VP's interpolation and de-judder stay off. Analysis vectors may still run for the
			// source analysis consumers (vector_demand, owner-agreed exception); the output dither
			// falls back while smooth motion owns the output.
			if (!RequireHardwareOrSkip("InterpolationIsExclusiveWithSmoothMotion")) return;
			const FramePlan plan = RatePlan(HarnessMonitorHz() * 5.0 / 6.0);
			const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 4.0, false,
				"interpolation: auto\n[vprenderer.motion]\nmotion_engine: smooth_motion\nsmooth_motion: always\n", false, &plan);
			ReportInterpolation("smooth motion selected", r);
			Assert::IsTrue(r.presented, (L"frames presented\n" + r.Tail()).c_str());
			Assert::IsTrue(r.Logged("Motion engine: libplacebo smooth motion"), (L"smooth motion is the engine\n" + r.Tail()).c_str());
			Assert::IsFalse(r.Logged("Interpolation: interpolating"), (L"VP's interpolation off\n" + r.Tail()).c_str());
			const std::string synthesis = r.VpMotionSynthesisViolations();
			Assert::IsTrue(synthesis.empty(), (L"no VP motion synthesis under smooth motion: " + std::wstring(synthesis.begin(), synthesis.end()) + L"\n" + r.Tail()).c_str());
			// The output dither is never among the served consumers while smooth motion runs (it may only
			// appear in the "... without vectors (...)" part of the status line).
			bool ditherServed = false;
			for (const std::string& line : r.log)
			{
				const size_t at = line.find("Vector engine: on (forward) for ");
				if (at == std::string::npos) continue;
				const size_t servedEnd = line.find(';', at);
				const std::string served = line.substr(at, servedEnd == std::string::npos ? std::string::npos : servedEnd - at);
				ditherServed |= served.find("output dither") != std::string::npos;
			}
			Assert::IsFalse(ditherServed, (L"the output dither is not served under smooth motion\n" + r.Tail()).c_str());
			Assert::IsTrue(r.presented);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(InterpolationTimelineAtEveryRatio)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(InterpolationTimelineAtEveryRatio)
		{
			const HarnessScope harnessScope;
			// Stage B: the per-refresh timeline engages above and below 1 (5/6 and 6/5 of the
			// display rate: 50p on 60 Hz, 60p on 50 Hz, whatever the display); below 1 it skips
			// source frames instead of letting drift correction drop them; no failures.
			if (!RequireHardwareOrSkip("InterpolationTimelineAtEveryRatio")) return;
			const double display = HarnessMonitorHz();
			struct Case { double factor; const char* name; bool skips; };
			for (const Case& c : { Case{ 5.0 / 6.0, "slower than the display", false }, Case{ 6.0 / 5.0, "faster than the display", true },
				Case{ 0.4, "film-like rate without the de-judder", false } })
			{
				const FramePlan plan = RatePlan(display * c.factor);
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 5.0, false, "interpolation: auto\n", false, &plan);
				ReportInterpolation(c.name, r);
				const std::wstring name(c.name, c.name + strlen(c.name));
				Assert::IsTrue(r.presented, (name + L": frames presented\n" + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("Interpolation: interpolating"), (name + L": interpolating\n" + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("Interpolation timeline: engaged"), (name + L": the timeline engaged\n" + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("Interpolation timeline: pictures"), (name + L": pictures between frames\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("Interpolation: failed"), (name + L": no failure\n" + r.Tail()).c_str());
				Assert::AreEqual(c.skips, r.Logged("first source frame skipped"),
					(name + (c.skips ? L": source frames skipped\n" : L": no source frame skipped\n") + r.Tail()).c_str());
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(InterpolationGapFillPairsAcrossMissedFrames)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(InterpolationGapFillPairsAcrossMissedFrames)
		{
			const HarnessScope harnessScope;
			// interpolation_fill_gaps: on - a pair across one or two missed capture frames
			// (the timeline spans them); off (default) - no pair across the gap.
			if (!RequireHardwareOrSkip("InterpolationGapFillPairsAcrossMissedFrames")) return;
			const double source = HarnessMonitorHz() * 5.0 / 6.0;
			// Gate fix 2026-10-17: the gaps sit after the warm-up. Every Run builds a new renderer
			// whose shader cache starts empty (the test host has no persistent cache file), so the
			// first interpolated pictures compile their shaders: 0.2-0.6 s per HLSL shader here, up
			// to 2.9 s of render stall with a CPU build running beside it, ending in a backlog flush
			// that invalidates the vectors. The old gaps (frames 90 and 150-151, 1.8 s and 3.1 s)
			// fell inside that window, so the pair was never made - on the base build too (3 of 3
			// runs failed under load, integration 2 of 3). At 5.0 s and 6.5 s they test the pairing.
			const int gapA = static_cast<int>(source * 5.0), gapB = static_cast<int>(source * 6.5);
			for (const bool fill : { true, false })
			{
				FramePlan plan = RatePlan(source);
				plan.step = [gapA, gapB](int n) { FrameStep f; f.content = n; f.send = !(n == gapA || (n >= gapB && n <= gapB + 1)); return f; };
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 8.5, false,
					std::string("interpolation: auto\ninterpolation_fill_gaps: ") + (fill ? "on" : "off") + "\n", false, &plan);
				ReportInterpolation(fill ? "gap fill on" : "gap fill off", r);
				Assert::IsTrue(r.Logged("capture missed"), (L"the gaps were counted\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("Interpolation: failed"), (L"no failure\n" + r.Tail()).c_str());
				Assert::AreEqual(fill, r.Logged("Interpolation: gap pair across"),
					(std::wstring(fill ? L"on: gap pairs made\n" : L"off: no gap pair\n") + r.Tail()).c_str());
				Assert::IsTrue(r.presented);
			}
		}

		// Bug hunt 3 F4 (owner 2026-10-18): hiccup repair on a video-rate source with a de-judder
		// profile (strength 0.5: the de-judder idles there, IneligibleCadence) keeps the motion
		// engine loaded and idle: the second gap pair does not create it again. Reports the
		// creation count and the render_ms of the frames around each gap (frame pacing trace).
		BEGIN_TEST_METHOD_ATTRIBUTE(H3IdleMotionEngineKeptAcrossHiccups)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(H3IdleMotionEngineKeptAcrossHiccups)
		{
			RunH3IdleMotionEngineKeptAcrossHiccups("H3IdleMotionEngineKeptAcrossHiccups", "");
		}

		// W2-C1 (C1-4): the same with detail pulse off (a reuse-only consumer gone): the warm-up and the kept engine come from hiccup
		// repair, a starter, not from a reuse-only want. Same assertions.
		BEGIN_TEST_METHOD_ATTRIBUTE(H3IdleMotionEngineKeptAcrossHiccupsDetailPulseOff)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(H3IdleMotionEngineKeptAcrossHiccupsDetailPulseOff)
		{
			RunH3IdleMotionEngineKeptAcrossHiccups("H3IdleMotionEngineKeptAcrossHiccupsDetailPulseOff", "detail_pulse_stabilise: off\n");
		}

		static void RunH3IdleMotionEngineKeptAcrossHiccups(const char* name, const char* extraSettings)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip(name)) return;
			const double source = HarnessMonitorHz();
			const int gapA = static_cast<int>(source * 5.0), gapB = static_cast<int>(source * 6.5);
			FramePlan plan = RatePlan(source);
			plan.step = [gapA, gapB](int n) { FrameStep f; f.content = n; f.send = !(n == gapA || n == gapB); return f; };
			const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 8.5, false,
				std::string("dejudder_strength: 0.5\ninterpolation: off\ninterpolation_fill_gaps: on\n") + extraSettings, false, &plan);
			int creates = 0, pairs = 0, idleReleases = 0, stallsAfterGap = 0;
			bool loadedBeforeGap = false;
			for (const std::string& line : r.log)
			{
				if (line.find("Motion engine: loaded idle") != std::string::npos && pairs == 0)
				{
					loadedBeforeGap = true;
					Logger::WriteMessage(("  " + line + "\n").c_str());
				}
				if (pairs > 0 && line.find("Alpha backlog recovery") != std::string::npos && line.find("render_stall") != std::string::npos)
					++stallsAfterGap;
				if (line.find("Motion engine: created") != std::string::npos) { ++creates; Logger::WriteMessage(("  " + line + "\n").c_str()); }
				if (line.find("gap pair across") != std::string::npos) { ++pairs; Logger::WriteMessage(("  " + line + "\n").c_str()); }
				if (line.find("Motion engine: released while idle") != std::string::npos) ++idleReleases;
				if (line.find("De-judder:") != std::string::npos && line.find("strength") != std::string::npos)
					Logger::WriteMessage(("  " + line + "\n").c_str());
			}
			char text[200];
			snprintf(text, sizeof(text), "H3-F4 source %.3f Hz: gap pairs %d, motion engine created %d time(s), idle releases %d, "
				"loaded before the first gap %d, render-stall flushes after it %d\n",
				source, pairs, creates, idleReleases, loadedBeforeGap ? 1 : 0, stallsAfterGap);
			Logger::WriteMessage(text);
			if (pairs < 2 || creates != 1)   // the evidence when a gap was not paired or the idle engine was recreated
			for (const std::string& line : r.log)
				if (line.find("missed") != std::string::npos || line.find("gap") != std::string::npos ||
					line.find("flush") != std::string::npos || line.find("Interpolation") != std::string::npos ||
					line.find("De-judder:") != std::string::npos || line.find("backlog") != std::string::npos ||
					line.find("discontinu") != std::string::npos || line.find("not paired") != std::string::npos ||
					line.find("Motion engine:") != std::string::npos || line.find("Video memory:") != std::string::npos)
					Logger::WriteMessage(("  | " + line + "\n").c_str());
			Assert::IsTrue(r.presented, (L"presented\n" + r.Tail()).c_str());
			Assert::IsTrue(pairs >= 2, HarnessWide(std::string("both gaps paired\n") + text).c_str());
			Assert::AreEqual(1, creates, HarnessWide(std::string("created once, kept idle between the gaps\n") + text).c_str());
			Assert::AreEqual(0, idleReleases, HarnessWide(std::string("no low-memory release\n") + text).c_str());
			Assert::IsTrue(loadedBeforeGap, HarnessWide(std::string("loaded idle at the source's start, before any gap\n") + text).c_str());
		}

		// Bug hunt 3 F7 (opt-in, VP_TEST_H3_LOOKAHEAD=1, hardware): the automatic active-picture
		// look-ahead's cost, measured. 4K 59.94 P010 (the CPU formatter), letterboxed 2.39 with the
		// automatic crop on the scope screen and the classic subtitles, queue target 5: the key
		// absent (automatic: 4 frames) against an explicit 0. Reports lookahead_avg_ms /
		// lookahead_max_ms from the renderer's pre-render timing lines; asserts both ran (> 0 windows each), the depth the
		// renderer configured, the automatic pass's average within its per-slot grant, and zero cost at depth 0.
		BEGIN_TEST_METHOD_ATTRIBUTE(H3LookaheadCostCropSubtitle4K)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(H3LookaheadCostCropSubtitle4K)
		{
			const HarnessScope harnessScope;
			char* opt = nullptr;
			size_t optLength = 0;
			const bool legacyOpt = _dupenv_s(&opt, &optLength, "VP_TEST_H3_LOOKAHEAD") == 0 && opt && std::string(opt) == "1";
			std::free(opt);
			const bool optIn = HardwarePrerequisites::BenchOptedIn() || legacyOpt;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench,
				"H3LookaheadCostCropSubtitle4K", optIn, "set VP_TEST_BENCH=1 (or VP_TEST_H3_LOOKAHEAD=1)")) return;
			if (!RequireHardwareOrSkip("H3LookaheadCostCropSubtitle4K")) return;
			g_harnessWidth = 3840;
			g_harnessHeight = 2160;
			g_harnessBarRows = 276;
			g_harnessQueueTarget = 5;
			const std::string extra = "[vprenderer.viewport]\nscreen_aspect: 2.35:1\nautomatic_crop: true\n"
				"[vprenderer.subtitles.Classic]\ntype: classic\n";
			auto number = [](const std::string& line, const std::string& key) -> double {
				const size_t at = line.find(key + "=");
				return at == std::string::npos ? -1.0 : std::atof(line.c_str() + at + key.size() + 1);
			};
			struct PassStats
			{
				bool presented = false;
				int lookaheadDepth = 0;
				int windows = 0;
				double avgMs = 0.0;
				double maxMs = 0.0;
				long long configuredFrames = -1;   // the renderer's own "look-ahead configured: ... configured=N" (last)
				int budgetLines = 0;               // "Alpha look-ahead budget:" lines (the per-slot grant)
				double maxAllowanceMs = -1.0;      // the largest allowance_ms the renderer granted one slot
			};
			PassStats stats[2];
			std::string summary = "H3-F7 active-picture look-ahead cost (4K 59.94 P010, crop + subtitles, target 5):\n";
			for (int pass = 0; pass < 2; ++pass)
			{
				const bool automatic = pass == 0;
				g_harnessActivePictureLookahead = automatic ?
					static_cast<int>(QueueLookahead::ResolveActivePictureLookahead(false, 0, false, 5, 32)) : 0;
				g_harnessLookaheadAutomatic = automatic;
				const RunResult r = Run(VideoFrameEncoding::V210, "standard", 12.0, false, extra);
				double avgSum = 0.0, maxMs = 0.0;
				int windows = 0;
				for (const std::string& line : r.log)
				{
					if (line.find("Alpha pre-render timing:") != std::string::npos)
					{
						const double avg = number(line, "lookahead_avg_ms"), peak = number(line, "lookahead_max_ms");
						if (avg >= 0.0) { avgSum += avg; ++windows; }
						if (peak > maxMs) maxMs = peak;
					}
					if (line.find("Alpha active-picture look-ahead configured:") != std::string::npos)
					{
						const size_t at = line.find(" configured=");
						if (at != std::string::npos)
							stats[pass].configuredFrames = std::atoll(line.c_str() + at + 12);
					}
					if (line.find("Alpha look-ahead budget:") != std::string::npos)
					{
						++stats[pass].budgetLines;
						const double allowance = number(line, "allowance_ms");
						if (allowance > stats[pass].maxAllowanceMs) stats[pass].maxAllowanceMs = allowance;
					}
				}
				stats[pass].presented = r.presented;
				stats[pass].lookaheadDepth = g_harnessActivePictureLookahead;
				stats[pass].windows = windows;
				stats[pass].avgMs = windows ? avgSum / windows : 0.0;
				stats[pass].maxMs = maxMs;
				char line[260];
				snprintf(line, sizeof(line), "  key %s (look-ahead %d, renderer configured %lld): lookaheadMs avg %.3f (over %d windows), "
					"max %.3f, slot allowance max %.3f (%d budget lines), presented %d\n",
					automatic ? "absent" : "0", stats[pass].lookaheadDepth, stats[pass].configuredFrames, stats[pass].avgMs, windows,
					maxMs, stats[pass].maxAllowanceMs, stats[pass].budgetLines, r.presented ? 1 : 0);
				summary += line;
				Logger::WriteMessage(line);
			}
			Logger::WriteMessage(summary.c_str());
			// CC-03: derived 59.94 Hz source frame period ceiling (1001 / 60 ms = 16.6833 ms).
			constexpr double kSourceFramePeriodMs = 1001.0 / 60.0;
			Assert::IsTrue(stats[0].presented && stats[1].presented, HarnessWide("both runs presented\n" + summary).c_str());
			Assert::IsTrue(stats[0].lookaheadDepth > 0, HarnessWide("automatic pass resolved lookaheadDepth > 0\n" + summary).c_str());
			// SW-HARNESS item 5 (audit S07 S12): the renderer itself reports the depth each pass configured (its
			// SetActivePictureLookaheadFrames log line), not only the harness variable it was given.
			Assert::AreEqual(static_cast<long long>(stats[0].lookaheadDepth), stats[0].configuredFrames,
				HarnessWide("automatic pass: the renderer configured the resolved look-ahead depth\n" + summary).c_str());
			Assert::IsTrue(stats[0].windows > 0, HarnessWide("automatic pass must log > 0 pre-render timing windows\n" + summary).c_str());
			// Slot-derived budget (was: within one whole frame period). The look-ahead runs inside one presentation slot's
			// grant: PresentationAnalysisBudget::Begin gives each slot an allowance (at most 2 ms, the time left before the
			// target vblank minus the measured reserve) and the look-ahead walk stops at that deadline. The renderer logs
			// the grant ("Alpha look-ahead budget: ... allowance_ms="), so the average cost per slot must be within the
			// largest grant it logged; a cost above it means the walk ran past its slot's deadline.
			Assert::IsTrue(stats[0].budgetLines > 0 && stats[0].maxAllowanceMs >= 0.0,
				HarnessWide("automatic pass must log the per-slot look-ahead budget (allowance_ms)\n" + summary).c_str());
			Assert::IsTrue(std::isfinite(stats[0].avgMs) && stats[0].avgMs >= 0.0 && stats[0].avgMs <= stats[0].maxAllowanceMs,
				HarnessWide("automatic pass avgMs must be within the per-slot look-ahead allowance\n" + summary).c_str());
			// One slot overrunning its grant must still not cost a whole source frame (that frame would be late).
			Assert::IsTrue(std::isfinite(stats[0].maxMs) && stats[0].maxMs >= stats[0].avgMs && stats[0].maxMs < kSourceFramePeriodMs,
				HarnessWide("automatic pass maxMs must be finite, >= avgMs and within one 59.94 Hz frame period\n" + summary).c_str());
			// Negative control (look-ahead = 0): the renderer configured no look-ahead, so it never runs (lookaheadMs is
			// timed only inside the m_activePictureLookaheadFrames > 0 branch): zero cost, measured over > 0 windows.
			Assert::AreEqual(0, stats[1].lookaheadDepth, HarnessWide("explicit 0 pass lookaheadDepth == 0\n" + summary).c_str());
			Assert::AreEqual(0LL, stats[1].configuredFrames,
				HarnessWide("explicit 0 pass: the renderer configured look-ahead 0\n" + summary).c_str());
			Assert::IsTrue(stats[1].windows > 0, HarnessWide("explicit 0 pass must log > 0 pre-render timing windows\n" + summary).c_str());
			Assert::IsTrue(stats[1].avgMs == 0.0 && stats[1].maxMs == 0.0,
				HarnessWide("explicit 0 pass: no look-ahead work (avg and max 0 ms)\n" + summary).c_str());
		}

		// Gate verify 2026-10-17 (opt-in, VP_TEST_BENCH=1 or VP_TEST_GATE_VERIFY=1): hiccup repair early and in steady
		// state, with the persistent harness shader cache warm. Interpolation auto and standalone
		// (interpolation off, the owner's set-up), gaps early (frames 90 and 150-151 at 5/6 of the
		// display rate: the gate's old positions, 1.8 s and 3.1 s) and late (5.0 s and 6.5 s), each
		// twice. Reports the gap pairs made of the two gaps; asserts that the late gaps are repaired.
		BEGIN_TEST_METHOD_ATTRIBUTE(GateVerifyGapFillEarlyAndSteady)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GateVerifyGapFillEarlyAndSteady)
		{
			const HarnessScope harnessScope;
			char* opt = nullptr;
			size_t optLength = 0;
			const bool legacyOpt = _dupenv_s(&opt, &optLength, "VP_TEST_GATE_VERIFY") == 0 && opt && std::string(opt) == "1";
			std::free(opt);
			const bool optIn = HardwarePrerequisites::BenchOptedIn() || legacyOpt;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench,
				"GateVerifyGapFillEarlyAndSteady", optIn, "set VP_TEST_BENCH=1 (or VP_TEST_GATE_VERIFY=1)")) return;
			if (!RequireHardwareOrSkip("GateVerifyGapFillEarlyAndSteady")) return;
			const double source = HarnessMonitorHz() * 5.0 / 6.0;
			struct Case { const char* name; const char* extra; bool early; };
			const Case cases[] = {
				{ "auto, early gaps", "interpolation: auto\ninterpolation_fill_gaps: on\n", true },
				{ "auto, late gaps", "interpolation: auto\ninterpolation_fill_gaps: on\n", false },
				{ "standalone (interpolation off), early gaps", "interpolation: off\ninterpolation_fill_gaps: on\n", true },
				{ "standalone (interpolation off), late gaps", "interpolation: off\ninterpolation_fill_gaps: on\n", false } };
			int lateMissing = 0;
			int notPresented = 0;
			std::string summary = "GATE-VERIFY gap fill (source " + std::to_string(source) + " Hz):\n";
			for (int repeat = 0; repeat < 2; ++repeat)
				for (const Case& c : cases)
				{
					const int gapA = c.early ? 90 : static_cast<int>(source * 5.0), gapB = c.early ? 150 : static_cast<int>(source * 6.5);
					FramePlan plan = RatePlan(source);
					plan.step = [gapA, gapB](int n) { FrameStep f; f.content = n; f.send = !(n == gapA || (n >= gapB && n <= gapB + 1)); return f; };
					const RunResult r = Run(VideoFrameEncoding::V210, "gpu", c.early ? 5.0 : 8.5, false, c.extra, false, &plan);
					ReportInterpolation(c.name, r);
					int pairs = 0, missed = 0, flushes = 0, compiles = 0;
					for (const std::string& line : r.log)
					{
						if (line.find("gap pair across") != std::string::npos) ++pairs;
						if (line.find("capture missed") != std::string::npos) ++missed;
						if (line.find("flush") != std::string::npos || line.find("backlog") != std::string::npos) ++flushes;
						if (line.find("HLSL") != std::string::npos || line.find("compil") != std::string::npos) ++compiles;
					}
					char line[300];
					snprintf(line, sizeof(line), "  run %d %-45s gaps at frames %d and %d-%d: gap pairs %d of 2, capture-missed lines %d, flush/backlog lines %d, compile lines %d, presented %d\n",
						repeat + 1, c.name, gapA, gapB, gapB + 1, pairs, missed, flushes, compiles, r.presented ? 1 : 0);
					summary += line;
					Logger::WriteMessage(line);
					if (!r.presented) ++notPresented;
					if (!c.early && pairs < 2) ++lateMissing;
				}
			Logger::WriteMessage(summary.c_str());
			Assert::AreEqual(0, notPresented, HarnessWide("every gap-fill case presented\n" + summary).c_str());
			Assert::AreEqual(0, lateMissing, HarnessWide("steady-state gaps repaired\n" + summary).c_str());
		}

		// Gate verify 2026-10-17 (opt-in, VP_TEST_GATE_VERIFY=1): the letterboxed 2.39 source with the
		// automatic crop on the scope screen, source_resolution native and 1080, captured at several
		// times after start: the picture's extent on the screen, the source frame captured and the
		// crop's first application. A layout other than the settled one before the crop arrives is
		// what a viewer sees at start-up: it must be the uncropped picture or the settled one, never a third.
		BEGIN_TEST_METHOD_ATTRIBUTE(GateVerifyCropLayoutAtStartUp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GateVerifyCropLayoutAtStartUp)
		{
			const HarnessScope harnessScope;
			char* opt = nullptr;
			size_t optLength = 0;
			const bool legacyOpt = _dupenv_s(&opt, &optLength, "VP_TEST_GATE_VERIFY") == 0 && opt && std::string(opt) == "1";
			std::free(opt);
			const bool optIn = HardwarePrerequisites::BenchOptedIn() || legacyOpt;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench,
				"GateVerifyCropLayoutAtStartUp", optIn, "set VP_TEST_BENCH=1 (or VP_TEST_GATE_VERIFY=1)")) return;
			if (!RequireHardwareOrSkip("GateVerifyCropLayoutAtStartUp")) return;
			g_harnessWidth = 3840;
			g_harnessHeight = 2160;
			g_harnessWindowWidth = 3840;
			g_harnessWindowHeight = 2160;
			g_harnessBarRows = 276;
			const std::string here = Here();
			SetEnvironmentVariableA("VP_TEST_SHADER_DIR", here.substr(0, here.size() - 1).c_str());
			auto firstNumber = [](const RunResult& r, const std::string& prefix, const std::string& key, const char* need) -> long long {
				for (const std::string& line : r.log)
				{
					if (!prefix.empty() && line.find(prefix) == std::string::npos)
						continue;
					if (need && line.find(need) == std::string::npos)
						continue;
					const size_t at = line.find(key);
					if (at != std::string::npos)
						return std::atoll(line.c_str() + at + key.size());
				}
				return -1;
			};
			auto load = [](const std::string& json, int& w, int& h) {
				return LoadCaptureGreenR10(json, w, h);
			};
			auto extent = [](const std::vector<int>& c, int w, int h, int& x0, int& x1, int& y0, int& y1) {
				std::vector<double> across(w, 0.0), down(h, 0.0);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x) { across[x] += c[static_cast<size_t>(y) * w + x]; down[y] += c[static_cast<size_t>(y) * w + x]; }
				for (double& v : across) v /= h;
				for (double& v : down) v /= w;
				auto span = [](const std::vector<double>& p, int& first, int& last) {
					const double black = (std::min)(p.front(), p.back());
					first = last = -1;
					for (int i = 0; i < static_cast<int>(p.size()); ++i)
						if (p[static_cast<size_t>(i)] > black + 20.0) { if (first < 0) first = i; last = i; }
				};
				span(across, x0, x1);
				span(down, y0, y1);
			};
			std::string summary = "GATE-VERIFY crop layout at start-up (letterboxed 2.39 in 16:9, scope screen 2.35, automatic crop, 59.94 Hz source):\n";
			const char* resolutions[2] = { "source_resolution: native\n", "source_resolution: 1080\n" };
			struct ExtentRec { double at; long long captured, cropped; int w, h, x0, x1, y0, y1; bool presented; };
			std::vector<ExtentRec> recs[2];
			std::string failures;
			// Derived geometry: 3840x2160 with 276-row letterbox bars -> 3840x1608 (2.388:1) on a 2.35:1 scope window.
			// Once cropped, active picture fills horizontal width (x0 <= 4, x1 >= w - 5) and >= 2.35/2.388 (~98.4%) of height
			// (using >= 95% to allow 2-px rounding + scaler edge). Uncropped 16:9 pillarboxes to x ~ 508..3363 (~74% width).
			for (int i = 0; i < 2; ++i)
			{
				for (const double at : { 0.5, 1.0, 1.5, 2.0, 2.5, 3.0, 5.0 })
				{
					FramePlan plan;
					plan.captureAtSeconds = at;
					plan.retryRefusedCapture = (at >= 2.0);
					plan.step = [](int) { return FrameStep{ true, 0, 0 }; };
					const std::string extra = std::string(resolutions[i]) + "[vprenderer.Default]\ndithering: off\ndeband: off\n"
						"[vprenderer.viewport]\nscreen_aspect: 2.35:1\nautomatic_crop: true\n";
					const RunResult r = Run(VideoFrameEncoding::V210, "gpu", at + 1.0, false, extra, false, &plan);
					int w = 0, h = 0, x0 = -1, x1 = -1, y0 = -1, y1 = -1;
					if (!r.captureMetadata.empty())
					{
						const std::vector<int> shot = load(r.captureMetadata, w, h);
						if (!shot.empty()) extent(shot, w, h, x0, x1, y0, y1);
					}
					const long long captured = firstNumber(r, "", "Rendered-output capture complete: source=", nullptr);
					const long long cropped = firstNumber(r, "Alpha source crop:", " sequence=", " applied=1 ");
					const long long firstLine = firstNumber(r, "Alpha source crop:", " sequence=", nullptr);
					const std::string tag = std::string(i == 0 ? "native" : "1080") + " @" + std::to_string(at) + "s";
					if (!r.presented)
						failures += tag + ": presented=false; ";
					if (r.Logged("Re-base failed"))
						failures += tag + ": Re-base failed; ";
					recs[i].push_back({ at, captured, cropped, w, h, x0, x1, y0, y1, r.presented });
					char line[300];
					snprintf(line, sizeof(line), "  %-6s capture at %.1f s: source frame %lld; crop first applied at frame %lld (first crop line at %lld); picture x %d-%d y %d-%d of %dx%d\n",
						i == 0 ? "native" : "1080", at, captured, cropped, firstLine, x0, x1, y0, y1, w, h);
					summary += line;
					Logger::WriteMessage(line);
					int shown = 0;
					for (const std::string& l : r.log)
						if ((l.find("Re-base:") != std::string::npos || l.find("stall") != std::string::npos || l.find("flush") != std::string::npos) && shown < 6)
						{
							Logger::WriteMessage(("     " + l + "\n").c_str());
							++shown;
						}
				}
				// Verify settled (at == 5.0 s) state: crop applied, capture written at 3840x2160, full-width cropped extent.
				const ExtentRec& settled = recs[i].back();
				const std::string mode = (i == 0) ? "native" : "1080";
				if (settled.cropped < 0 || settled.captured < settled.cropped)
					failures += mode + ": automatic crop did not apply before settled 5.0 s capture; ";
				if (settled.w != 3840 || settled.h != 2160 || settled.x0 < 0 || settled.x1 <= settled.x0)
					failures += mode + ": settled 5.0 s capture missing or wrong size; ";
				else
				{
					if (settled.x0 > 4 || settled.x1 < settled.w - 5)
						failures += mode + ": settled capture is pillarboxed/uncropped (x=" +
							std::to_string(settled.x0) + ".." + std::to_string(settled.x1) + "); ";
					if ((settled.y1 - settled.y0) < (settled.h * 95) / 100)
						failures += mode + ": settled capture vertical extent too short; ";
					// Every post-crop capture (captured >= cropped) must write a valid 4K capture and match
					// the settled layout within <= 2 px (fail closed on missing/malformed post-crop PNGs).
					for (const ExtentRec& rec : recs[i])
					{
						if (rec.cropped >= 0 && rec.captured >= rec.cropped)
						{
							if (rec.w != settled.w || rec.h != settled.h || rec.x0 < 0 || rec.x1 <= rec.x0 || rec.y0 < 0 || rec.y1 <= rec.y0)
							{
								failures += mode + " @" + std::to_string(rec.at) + "s: post-crop capture missing or wrong size (" +
									std::to_string(rec.w) + "x" + std::to_string(rec.h) + "); ";
							}
							else
							{
								const int dMax = (std::max)((std::max)(std::abs(rec.x0 - settled.x0), std::abs(rec.x1 - settled.x1)),
															(std::max)(std::abs(rec.y0 - settled.y0), std::abs(rec.y1 - settled.y1)));
								if (dMax > 2)
									failures += mode + " @" + std::to_string(rec.at) + "s: post-crop layout moved " +
										std::to_string(dMax) + " px vs settled; ";
							}
						}
					}
				}
			}
			// Cross-resolution parity at settled 5.0 s: 1080 re-base must match native extent within <= 2 px.
			if (recs[0].back().x0 >= 0 && recs[1].back().x0 >= 0)
			{
				const ExtentRec &n = recs[0].back(), &r1080 = recs[1].back();
				const int crossMove = (std::max)((std::max)(std::abs(n.x0 - r1080.x0), std::abs(n.x1 - r1080.x1)),
												 (std::max)(std::abs(n.y0 - r1080.y0), std::abs(n.y1 - r1080.y1)));
				if (crossMove > 2)
					failures += "native vs 1080 settled layout diverged by " + std::to_string(crossMove) + " px; ";
			}
			// Same-input negative control (Rule 3): with automatic_crop disabled on the exact same 276-row letterboxed
			// native source at 5.0 s, the letterbox bars MUST remain intact ((y1 - y0) < 85% of height, not zoomed >= 95%).
			// Its extent is also the uncropped layout the pre-crop start-up captures are held to (SW-HARNESS item 6 below).
			bool uncroppedValid = false;
			int ux0 = -1, ux1 = -1, uy0 = -1, uy1 = -1;
			{
				FramePlan negPlan;
				negPlan.captureAtSeconds = 5.0;
				negPlan.retryRefusedCapture = true;
				negPlan.step = [](int) { return FrameStep{ true, 0, 0 }; };
				const std::string negExtra = std::string(resolutions[0]) + "[vprenderer.Default]\ndithering: off\ndeband: off\n"
					"[vprenderer.viewport]\nscreen_aspect: 2.35:1\nautomatic_crop: false\n";
				const RunResult nr = Run(VideoFrameEncoding::V210, "gpu", 6.0, false, negExtra, false, &negPlan);
				int nw = 0, nh = 0, nx0 = -1, nx1 = -1, ny0 = -1, ny1 = -1;
				if (!nr.captureMetadata.empty())
				{
					const std::vector<int> shot = load(nr.captureMetadata, nw, nh);
					if (!shot.empty()) extent(shot, nw, nh, nx0, nx1, ny0, ny1);
				}
				char nline[240];
				snprintf(nline, sizeof(nline), "  neg-control (automatic_crop=false) @5.0s: presented=%d picture x %d-%d y %d-%d of %dx%d\n",
					nr.presented ? 1 : 0, nx0, nx1, ny0, ny1, nw, nh);
				summary += nline;
				Logger::WriteMessage(nline);
				if (!nr.presented || nw != 3840 || nh != 2160 || ny0 < 0 || ny1 <= ny0)
					failures += "neg-control (automatic_crop=false): capture missing or wrong size; ";
				else if ((ny1 - ny0) >= (nh * 85) / 100)
					failures += "neg-control (automatic_crop=false): letterbox bars unexpectedly zoomed out (y=" +
						std::to_string(ny0) + ".." + std::to_string(ny1) + "); ";
				else if (nx0 >= 0 && nx1 > nx0)
				{
					uncroppedValid = true;
					ux0 = nx0; ux1 = nx1; uy0 = ny0; uy1 = ny1;
				}
			}
			// SW-HARNESS item 6 (audit S07 S13): the pre-crop start-up captures, the test's subject. Before the automatic
			// crop applies, a viewer may see the uncropped first frame held through the start-up (docs/agent-reports/
			// gate-verify.md section 3) or, once the crop lands, the settled layout; any THIRD layout (a partly zoomed,
			// shifted or wrongly scaled picture, or a missing/wrong-size capture) is the start-up flash this test exists
			// for. Each pre-crop capture must be a valid 4K capture matching, within the same 2 px as the post-crop check,
			// either this run's settled layout or the uncropped layout measured by the automatic_crop=false control on the
			// same source (1080 re-base is held to the same native extents, as the settled cross-resolution parity is).
			int preCropCaptures = 0;
			for (int i = 0; i < 2; ++i)
			{
				const std::string mode = (i == 0) ? "native" : "1080";
				const ExtentRec& settled = recs[i].back();
				for (const ExtentRec& rec : recs[i])
				{
					if (rec.cropped >= 0 && rec.captured >= rec.cropped)
						continue;   // post-crop: checked above
					++preCropCaptures;
					const std::string tag = mode + " @" + std::to_string(rec.at) + "s pre-crop";
					if (rec.w != 3840 || rec.h != 2160 || rec.x0 < 0 || rec.x1 <= rec.x0 || rec.y0 < 0 || rec.y1 <= rec.y0)
					{
						failures += tag + ": capture missing or wrong size (" + std::to_string(rec.w) + "x" + std::to_string(rec.h) + "); ";
						continue;
					}
					auto moved = [&rec](int x0, int x1, int y0, int y1) {
						return (std::max)((std::max)(std::abs(rec.x0 - x0), std::abs(rec.x1 - x1)),
							(std::max)(std::abs(rec.y0 - y0), std::abs(rec.y1 - y1)));
					};
					const int vsSettled = (settled.x0 >= 0) ? moved(settled.x0, settled.x1, settled.y0, settled.y1) : 1 << 20;
					const int vsUncropped = uncroppedValid ? moved(ux0, ux1, uy0, uy1) : 1 << 20;
					char line[240];
					snprintf(line, sizeof(line), "  %s: picture x %d-%d y %d-%d, %d px from settled, %d px from uncropped\n",
						tag.c_str(), rec.x0, rec.x1, rec.y0, rec.y1, vsSettled, vsUncropped);
					summary += line;
					if (vsSettled > 2 && vsUncropped > 2)
						failures += tag + ": a third layout at start-up (" + std::to_string(vsSettled) + " px from settled, " +
							std::to_string(vsUncropped) + " px from uncropped); ";
				}
			}
			summary += "  pre-crop start-up captures checked: " + std::to_string(preCropCaptures) + "\n";
			Logger::WriteMessage(summary.c_str());
			Assert::IsTrue(failures.empty(), HarnessWide(failures + "\n" + summary).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(InterpolationOnScreenFillsTheRepeatRefreshes)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuOnScreen")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(InterpolationOnScreenFillsTheRepeatRefreshes)
		{
			const HarnessScope harnessScope;
			// On the screen only (VP_TEST_HARNESS_ONSCREEN=1, real refresh statistics): at
			// 5/6 of the display rate one refresh in six would repeat a frame; Stage A shows
			// an interpolated picture there (the extras planner's interpolated=1 lines).
			char* v = nullptr;
			size_t n = 0;
			const bool on = _dupenv_s(&v, &n, "VP_TEST_HARNESS_ONSCREEN") == 0 && v && std::string(v) == "1";
			std::free(v);
			if (!on)
			{
				Logger::WriteMessage("SKIP-OPT-IN InterpolationOnScreenFillsTheRepeatRefreshes: VP_TEST_HARNESS_ONSCREEN=1 only; not run\n");
				return;
			}
			if (!RequireHardwareOrSkip("InterpolationOnScreenFillsTheRepeatRefreshes")) return;
			const FramePlan plan = RatePlan(HarnessMonitorHz() * 5.0 / 6.0);
			for (const char* fallback : { "hold", "blend" })
			{
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 8.0, false,
					std::string("interpolation: auto\ninterpolation_fallback: ") + fallback + "\n", true, &plan);
				ReportInterpolation(fallback, r);
				const std::wstring name(fallback, fallback + strlen(fallback));
				Assert::IsTrue(r.Logged("Interpolation timeline: pictures"), (name + L": interpolated pictures presented\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("Interpolation: failed"), (name + L": no failure\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("extra render failed") || r.Logged("extra present failed"), (name + L": no render failure\n" + r.Tail()).c_str());
			}
		}

		// The opt-in for the on-screen runs (VP_TEST_HARNESS_ONSCREEN=1).
		static bool OnScreenOptIn(const char* name)
		{
			char* v = nullptr;
			size_t n = 0;
			const bool on = _dupenv_s(&v, &n, "VP_TEST_HARNESS_ONSCREEN") == 0 && v && std::string(v) == "1";
			std::free(v);
			if (!on)
				Logger::WriteMessage((std::string("SKIP-OPT-IN ") + name + ": VP_TEST_HARNESS_ONSCREEN=1 only; not run\n").c_str());
			return on;
		}

		// The count before a word in a log line ("..., 3 late, ..." -> 3); -1 when absent.
		static long long CountBefore(const std::string& line, const std::string& word)
		{
			const size_t at = line.find(" " + word);
			if (at == std::string::npos || at == 0)
				return -1;
			size_t begin = at;
			while (begin > 0 && std::isdigit(static_cast<unsigned char>(line[begin - 1])))
				--begin;
			return begin == at ? -1 : std::atoll(line.substr(begin, at - begin).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(OnScreenRenderAheadExtras)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuOnScreen")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OnScreenRenderAheadExtras)
		{
			const HarnessScope harnessScope;
			// docs/VP-render-ahead-design.md (on-screen, Claude on the GPU, overnight): 23.976p with
			// the de-judder and render_ahead: on - the gate per source period and the old per-refresh
			// rule, standard and gpu paths, plus the VP-owned DXGI presenter (the deeper swapchain
			// applies only there), and render ahead off as the reference. A report per run: the
			// "Render-ahead:" and "Render-ahead gate:" lines, the swapchain line, late frames and the
			// presentation status. VP_TEST_HARNESS_ONSCREEN=1 with VP_TEST_GPU=hardware only.
			if (!OnScreenOptIn("OnScreenRenderAheadExtras")) return;
			if (!RequireHardwareOrSkip("OnScreenRenderAheadExtras")) return;
			char* sv = nullptr;
			size_t n = 0;
			const double seconds = _dupenv_s(&sv, &n, "VP_TEST_HARNESS_SECONDS") == 0 && sv ? std::atof(sv) : 30.0;
			std::free(sv);
			const std::string dejudder = "dejudder_strength: 0.25\n";
			// The unified section: a legacy [vpvr.display] next to [vprenderer.input.*] made the
			// renderer ignore the whole unified configuration (VP-0079), so that case ran without
			// the de-judder or render_ahead at all (render-ahead follow-up 2026-10-17).
			const std::string vpOwned = "[vprenderer]\ndiagnostic_vp_owned_dxgi_presenter: true\n";
			struct Case { const char* name; const char* path; std::string extra; bool renderAhead; };
			const Case cases[] = {
				{ "23.976p standard, render ahead, gate period", "standard", dejudder + "render_ahead: on\nrender_ahead_queue_credit: on\ndejudder_gate: period\n", true },
				{ "23.976p gpu, render ahead, gate period", "gpu", dejudder + "render_ahead: on\nrender_ahead_queue_credit: on\ndejudder_gate: period\n", true },
				{ "23.976p standard, render ahead, gate refresh", "standard", dejudder + "render_ahead: on\nrender_ahead_queue_credit: on\ndejudder_gate: refresh\n", true },
				{ "23.976p gpu, render ahead, gate refresh", "gpu", dejudder + "render_ahead: on\nrender_ahead_queue_credit: on\ndejudder_gate: refresh\n", true },
				{ "23.976p gpu, render ahead, gate auto, VP-owned presenter", "gpu",
					dejudder + "render_ahead: on\nrender_ahead_queue_credit: on\ndejudder_gate: auto\n" + vpOwned, true },
				{ "23.976p gpu, render ahead off (reference)", "gpu", dejudder + "render_ahead: off\n", false } };
			// Strict (render-ahead follow-up 2026-10-17; the laptop's internal panel passed vacuously
			// with every frame held "timing not known: display rate"). A render_ahead case FAILS unless:
			// "Render-ahead:" lines > 0 with the gate level in them; queued extras > 0, or the gate
			// dropped/held them (reported with its reason); no "timing not known: display rate" hold
			// at all (render-ahead takes an open-loop rate without statistics), and other
			// "timing not known" holds at most max(24, 10% of the frames) (start-up only). The
			// render_ahead off reference keeps today's checks. VP_TEST_HARNESS_FULLSCREEN=1|both:
			// the fullscreen pass, reported separately.
			int failures = 0;
			const double runSeconds = seconds > 5.0 ? seconds : 30.0;
			// VP_TEST_RENDER_AHEAD_CASE: only the cases whose name contains it (diagnostics; a
			// filtered run is not the gate and says so).
			std::string caseFilter;
			{
				char* cf = nullptr;
				size_t cfn = 0;
				if (_dupenv_s(&cf, &cfn, "VP_TEST_RENDER_AHEAD_CASE") == 0 && cf) caseFilter = cf;
				std::free(cf);
			}
			if (!caseFilter.empty())
				Logger::WriteMessage(("FILTERED RUN (not the gate): cases containing \"" + caseFilter + "\"").c_str());
			for (const int mode : OnScreenModes())
			{
			g_harnessFullscreen = mode;
			const std::string modeName = OnScreenModeName(mode);
			int modeFailures = 0;
			for (const Case& c : cases)
			{
				if (!caseFilter.empty() && std::string(c.name).find(caseFilter) == std::string::npos)
					continue;
				const RunResult r = Run(VideoFrameEncoding::V210, c.path, runSeconds, true, c.extra, true);
				std::string trendReport;
				// Latency trend (report): the capture-to-present delay's median per fifth of the run
				// after the first, the queue depth and the frames dropped in the second half.
				{
					std::string trendLine = "   exit latency ms by fifth:";
					uint64_t droppedMid = 0, droppedEnd = 0;
					for (int fifth = 1; fifth < 5; ++fifth)
					{
						std::vector<double> latency;
						std::vector<size_t> depth;
						for (const RunResult::TrendSample& t : r.trend)
							if (t.seconds >= runSeconds * fifth / 5.0 && t.seconds < runSeconds * (fifth + 1) / 5.0)
							{
								latency.push_back(t.exitLatencyMs);
								depth.push_back(t.queueDepth);
							}
						char text[96];
						sprintf_s(text, " %.1f (queue %.1f)", Median(latency), Median(depth));
						trendLine += text;
					}
					for (const RunResult::TrendSample& t : r.trend)
					{
						if (t.seconds < runSeconds * 0.5) droppedMid = t.dropped;
						droppedEnd = t.dropped;
					}
					trendReport = trendLine + "; dropped frames, second half " + std::to_string(droppedEnd - droppedMid) +
						" (total " + std::to_string(droppedEnd) + ")";
				}
				Logger::WriteMessage((std::string("== [") + modeName + "] " + c.name + ": presented " + (r.presented ? "yes" : "NO")).c_str());
				Logger::WriteMessage(("   de-judder: " + r.dejudderStatus).c_str());
				Logger::WriteMessage(("   presentation: " + r.presentationStatus).c_str());
				Logger::WriteMessage(trendReport.c_str());
				std::string lastRenderAhead;
				int gateChanges = 0, renderAheadLines = 0, renderFailures = 0;
				for (const std::string& line : r.log)
				{
					if (line.find("Render-ahead gate:") != std::string::npos)
					{
						++gateChanges;
						Logger::WriteMessage(("   " + line).c_str());
					}
					else if (line.find("Render-ahead swapchain:") != std::string::npos || line.find("VP_TEST_ADAPTER") != std::string::npos ||
						line.find("VP-owned DXGI presenter") != std::string::npos)
						Logger::WriteMessage(("   " + line).c_str());
					else if (line.find("Render-ahead:") != std::string::npos)
					{
						++renderAheadLines;
						lastRenderAhead = line;
					}
					if (line.find("extra render failed") != std::string::npos || line.find("extra present failed") != std::string::npos)
						++renderFailures;
				}
				Logger::WriteMessage(("   last " + (lastRenderAhead.empty() ? std::string("Render-ahead: (none)") : lastRenderAhead)).c_str());
				Logger::WriteMessage(("   render-ahead lines " + std::to_string(renderAheadLines) + ", gate changes " +
					std::to_string(gateChanges) + ", late " + std::to_string(CountBefore(lastRenderAhead, "late,")) +
					", extras dropped " + std::to_string(CountBefore(lastRenderAhead, "extras dropped")) +
					", render/present failures " + std::to_string(renderFailures)).c_str());
				if (!c.renderAhead && renderAheadLines > 0)
					Logger::WriteMessage("   UNEXPECTED: render-ahead lines with render_ahead off");
				int caseFailures = (r.presented ? 0 : 1) + (renderFailures > 0 ? 1 : 0) + (!c.renderAhead && renderAheadLines > 0 ? 1 : 0);
				if (c.renderAhead)
				{
					int queuedExtras = 0;
					std::string rateLine, lastGateLine;
					for (const std::string& line : r.log)
					{
						if (line.find("De-judder extra:") != std::string::npos && line.find("queued=1") != std::string::npos)
							++queuedExtras;
						if (line.find("Render-ahead: open loop") != std::string::npos ||
							line.find("Render-ahead: closed loop") != std::string::npos ||
							line.find("Render-ahead: no display rate") != std::string::npos)
							rateLine = line;
						if (line.find("Render-ahead gate:") != std::string::npos)
							lastGateLine = line;
					}
					const std::map<std::string, long long> holds = HoldCounts(r.log);
					long long displayRateHolds = 0, otherTimingHolds = 0;
					for (const auto& hold : holds)
					{
						Logger::WriteMessage(("   hold: " + hold.first + " x" + std::to_string(hold.second)).c_str());
						if (hold.first == "timing not known: display rate")
							displayRateHolds += hold.second;
						else if (hold.first.find("timing not known") == 0)
							otherTimingHolds += hold.second;
					}
					const auto refreshGateHolds = holds.find("frame work too long for extras (the next frame could be late)");
					const long long timingHoldLimit = std::max(24LL, static_cast<long long>(0.1 * runSeconds * 24000.0 / 1001.0));
					const bool engaged = renderAheadLines > 0;
					const bool gateLogged = engaged && lastRenderAhead.find(", gate ") != std::string::npos;
					const long long dropped = CountBefore(lastRenderAhead, "extras dropped");
					const bool gateHold = lastRenderAhead.find(", gate hold") != std::string::npos ||
						lastGateLine.find("-> hold") != std::string::npos;
					const bool refreshRuleHeld = std::string(c.extra).find("dejudder_gate: refresh") != std::string::npos &&
						refreshGateHolds != holds.end() && refreshGateHolds->second > 0;
					const bool gateExplains = dropped > 0 || gateHold || refreshRuleHeld;
					Logger::WriteMessage(("   rate: " + (rateLine.empty() ? std::string("(no display-rate line)") : rateLine)).c_str());
					Logger::WriteMessage(("   queued extras logged " + std::to_string(queuedExtras) + ", display-rate holds " +
						std::to_string(displayRateHolds) + ", other timing holds " + std::to_string(otherTimingHolds) +
						" (limit " + std::to_string(timingHoldLimit) + ")").c_str());
					std::vector<std::string> why;
					if (displayRateHolds > 0)
						why.push_back("held for want of a display rate (" + std::to_string(displayRateHolds) + " holds)");
					if (otherTimingHolds > timingHoldLimit)
						why.push_back("timing-not-known hold storm (" + std::to_string(otherTimingHolds) + " holds)");
					if (!engaged && !refreshRuleHeld)
						why.push_back("no Render-ahead: line (render-ahead never engaged)");
					if (c.extra.find(vpOwned) != std::string::npos && !r.Logged("VP-owned DXGI swapchain: created"))
						why.push_back("the VP-owned presenter was not created");
					if (engaged && !gateLogged)
						why.push_back("the gate level is not in the Render-ahead: line");
					if (queuedExtras == 0 && !gateExplains)
						why.push_back("no queued extras and the gate did not drop or hold them");
					if (queuedExtras == 0 && gateExplains)
						Logger::WriteMessage(("   GATE-DROPPED: no queued extras; reason: " + (refreshRuleHeld ?
							std::string("dejudder_gate refresh held (frame work too long for extras), ") +
								std::to_string(refreshGateHolds->second) + " holds" :
							!lastGateLine.empty() ? lastGateLine : "extras dropped " + std::to_string(dropped))).c_str());
					for (const std::string& w : why)
						Logger::WriteMessage(("   FAIL: " + w).c_str());
					caseFailures += why.empty() ? 0 : 1;
				}
				Logger::WriteMessage(("   [" + modeName + "] " + (caseFailures == 0 ? "PASS" : "FAIL")).c_str());
				modeFailures += caseFailures;
			}
			Logger::WriteMessage(("-- [" + modeName + "] OnScreenRenderAheadExtras: " + std::to_string(modeFailures) +
				" failure(s)").c_str());
			failures += modeFailures;
			}
			Assert::AreEqual(0, failures, L"render_ahead engaged with extras (or a gate reason) in every mode, no timing-hold storm, "
				L"no extra failed, off logs no render-ahead");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(OnScreenHiccupRepairWithoutInterpolation)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuOnScreen")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OnScreenHiccupRepairWithoutInterpolation)
		{
			const HarnessScope harnessScope;
			// Standalone hiccup repair (render-ahead 2026-10-17): interpolation off and
			// interpolation_fill_gaps on, a stream that misses one and then two frames - at 5/6 of
			// the display rate and at 23.976p with the de-judder - and the fill off as the
			// reference. A report: the "gap pair across" lines, the timeline lines and the
			// presentation status. VP_TEST_HARNESS_ONSCREEN=1 with VP_TEST_GPU=hardware only.
			if (!OnScreenOptIn("OnScreenHiccupRepairWithoutInterpolation")) return;
			if (!RequireHardwareOrSkip("OnScreenHiccupRepairWithoutInterpolation")) return;
			const auto missed = [](int n) { FrameStep f; f.content = n; f.send = !(n == 90 || (n >= 150 && n <= 151)); return f; };
			FramePlan video = RatePlan(HarnessMonitorHz() * 5.0 / 6.0);
			video.step = missed;
			FramePlan film;
			film.rateNumerator = 24000;
			film.rateDenominator = 1001;
			film.step = missed;
			struct Case { const char* name; const FramePlan* plan; bool film; std::string extra; bool fill; };
			const Case cases[] = {
				{ "5/6 display rate, fill on", &video, false, "interpolation: off\ninterpolation_fill_gaps: on\n", true },
				{ "5/6 display rate, fill off", &video, false, "interpolation: off\ninterpolation_fill_gaps: off\n", false },
				{ "23.976p de-judder, fill on", &film, true, "interpolation: off\ninterpolation_fill_gaps: on\ndejudder_strength: 0.25\n", true },
				{ "23.976p de-judder, fill off", &film, true, "interpolation: off\ninterpolation_fill_gaps: off\ndejudder_strength: 0.25\n", false } };
			int failures = 0;
			for (const Case& c : cases)
			{
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 10.0, c.film, c.extra, true, c.plan);
				ReportInterpolation(c.name, r);
				Logger::WriteMessage(("   presented " + std::string(r.presented ? "yes" : "NO") + "; presentation: " +
					r.presentationStatus).c_str());
				int gapPairs = 0, missedLines = 0;
				for (const std::string& line : r.log)
				{
					if (line.find("gap pair across") != std::string::npos) ++gapPairs;
					if (line.find("capture missed") != std::string::npos)
					{
						++missedLines;
						Logger::WriteMessage(("   " + line).c_str());
					}
				}
				Logger::WriteMessage(("   gap pair lines " + std::to_string(gapPairs) + ", capture missed lines " +
					std::to_string(missedLines)).c_str());
				if (!c.fill && gapPairs > 0)
					Logger::WriteMessage("   UNEXPECTED: gap pairs with interpolation_fill_gaps off");
				if (c.fill && gapPairs == 0)
					Logger::WriteMessage("   NOTE: no gap pair with the fill on (report for the owner's judgement)");
				failures += (r.presented ? 0 : 1) + (missedLines > 0 ? 0 : 1) + (!c.fill && gapPairs > 0 ? 1 : 0) +
					(r.Logged("Interpolation: failed") ? 1 : 0);
			}
			Assert::AreEqual(0, failures, L"every run presented, the gaps were counted, off made no pair, no failure");
		}

		// --- Rule tests (test hardening 2026-10-17) ---

		BEGIN_TEST_METHOD_ATTRIBUTE(InterpolationOffIsPixelIdenticalAtAWholeRatio)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(InterpolationOffIsPixelIdenticalAtAWholeRatio)
		{
			// Rule: interpolation off changes nothing. A still picture at the display's own rate (a
			// whole ratio, where auto passes through): the presented codes (VP-0133 raw_r10_sha256,
			// dither and deband off) with no interpolation key, with interpolation: off and with
			// interpolation: auto are identical.
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("InterpolationOffIsPixelIdenticalAtAWholeRatio")) return;
			FramePlan plan = RatePlan(HarnessMonitorHz());
			plan.captureAtSeconds = 2.5;
			plan.step = [](int) { return FrameStep{ true, 0, 0 }; };   // one still picture
			auto hashOf = [&](const char* extra, const wchar_t* name, RunResult& r) {
				r = Run(VideoFrameEncoding::V210, "gpu", 3.5, false,
					std::string(extra) + "[vprenderer.Default]\ndithering: off\ndeband: off\n", false, &plan);
				Assert::IsTrue(r.presented, (std::wstring(name) + L": frames presented\n" + r.Tail()).c_str());
				const std::string hash = CaptureHash(r);
				Assert::IsFalse(hash.empty(), (std::wstring(name) + L": capture written with its hash\n" + r.Tail()).c_str());
				Logger::WriteMessage((std::string(name, name + wcslen(name)) + ": " + hash + "\n").c_str());
				return hash;
			};
			RunResult none, again, off, autoRun;
			const std::string base = hashOf("", L"no key", none);
			Assert::AreEqual(base, hashOf("", L"no key again", again), L"the capture is deterministic");
			Assert::AreEqual(base, hashOf("interpolation: off\n", L"interpolation: off", off), L"off: identical codes");
			Assert::AreEqual(base, hashOf("interpolation: auto\n", L"interpolation: auto (whole ratio)", autoRun),
				L"auto at a whole ratio: identical codes");
			Assert::IsTrue(autoRun.Logged("Interpolation: whole ratio: passes through"),
				(L"auto: the whole ratio was recognised (anchor)\n" + autoRun.Tail()).c_str());
			Assert::IsFalse(off.Logged("Interpolation: interpolating") || autoRun.Logged("Interpolation: interpolating"),
				L"nothing interpolated");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(BtbAndWtwSurviveTheRendererEndToEnd)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BtbAndWtwSurviveTheRendererEndToEnd)
		{
			// Owner rule: below black and above white are kept in all cases. A V210 picture of four
			// flat bars - codes 4 and 40 (below black), 980 and 1019 (above white), chroma neutral -
			// through the whole renderer (Run) to a limited-range output: the captured R10 codes of
			// every channel inside each bar are within 2 codes of the input.
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("BtbAndWtwSurviveTheRendererEndToEnd")) return;
			const int w = g_harnessWidth, h = g_harnessHeight;
			const int codes[4] = { 4, 40, 980, 1019 };
			g_harnessLumaPicture.assign(static_cast<size_t>(w) * h, 0);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
					g_harnessLumaPicture[static_cast<size_t>(y) * w + x] = static_cast<uint16_t>(codes[(std::min)(3, x * 4 / w)]);
			FramePlan plan;
			plan.captureAtSeconds = 2.5;
			plan.step = [](int) { return FrameStep{ true, 0, 0 }; };
			const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 3.5, false,
				"[vprenderer.Default]\ndithering: off\ndeband: off\noutput_range: limited\n", false, &plan);
			Assert::IsTrue(r.presented, (L"frames presented\n" + r.Tail()).c_str());
			Assert::IsFalse(r.captureMetadata.empty(), (L"capture written\n" + r.Tail()).c_str());
			int cw = 0, ch = 0;
			const std::vector<int> rgb = LoadCaptureRgb(r.captureMetadata, cw, ch);
			Assert::IsFalse(rgb.empty(), L"capture PNG read");
			std::string report;
			int worst = 0;
			for (int bar = 0; bar < 4; ++bar)
			{
				// The bar's inside (away from the scaler's edges), the middle half of the rows.
				const int x0 = cw * bar / 4 + cw / 16, x1 = cw * (bar + 1) / 4 - cw / 16;
				int lo[3] = { 1 << 20, 1 << 20, 1 << 20 }, hi[3] = { -1, -1, -1 };
				for (int y = ch / 4; y < ch * 3 / 4; ++y)
					for (int x = x0; x < x1; ++x)
						for (int c = 0; c < 3; ++c)
						{
							const int v = rgb[(static_cast<size_t>(y) * cw + x) * 3 + c];
							lo[c] = (std::min)(lo[c], v);
							hi[c] = (std::max)(hi[c], v);
							worst = (std::max)(worst, std::abs(v - codes[bar]));
						}
				char line[200];
				snprintf(line, sizeof(line), "bar %d (in %d): R %d..%d G %d..%d B %d..%d\n", bar, codes[bar], lo[0], hi[0], lo[1], hi[1], lo[2], hi[2]);
				report += line;
			}
			Logger::WriteMessage(report.c_str());
			Assert::IsTrue(worst <= 2, HarnessWide("BTB/WTW not kept end to end (worst " + std::to_string(worst) + " codes)\n" + report).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(LowLatencyQueueDepthAndDelayAreMeasured)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LowLatencyQueueDepthAndDelayAreMeasured)
		{
			// Low latency, measured (not only log lines): with the low-latency queue profile (target 1
			// frame, as the app hands target_frames to the renderer) the renderer's queue depth and its
			// capture-to-output delay (ExitLatencyMs), sampled through the second half of the run, are
			// lower than with the Normal profile (target 5): at most 2 frames queued, and at least one
			// source frame period less delay.
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("LowLatencyQueueDepthAndDelayAreMeasured")) return;
			g_harnessApplySnapshot = true;
			g_harnessQueueTarget = 1;
			const RunResult low = Run(VideoFrameEncoding::V210, "gpu", 6.0, true,
				"dejudder_strength: 0.25\n[queue.Low_Latency]\nqueue_size: 4\ntarget_frames: 1\n");
			g_harnessQueueTarget = 5;
			const RunResult normal = Run(VideoFrameEncoding::V210, "gpu", 6.0, true,
				"dejudder_strength: 0.25\n[queue.Normal]\nqueue_size: 32\ntarget_frames: 5\n");
			const double period = 1001.0 / 24.0;   // the run's source frame period (23.976p), ms
			const double lowQueue = Median(low.queueDepths), normalQueue = Median(normal.queueDepths);
			const double lowDelay = Median(low.exitLatencyMs), normalDelay = Median(normal.exitLatencyMs);
			char line[300];
			snprintf(line, sizeof(line), "queue depth median: low %.1f, normal %.1f (%zu / %zu samples); exit latency median: low %.1f ms, normal %.1f ms\n",
				lowQueue, normalQueue, low.queueDepths.size(), normal.queueDepths.size(), lowDelay, normalDelay);
			Logger::WriteMessage(line);
			Assert::IsTrue(low.presented && normal.presented, L"both runs presented");
			Assert::IsTrue(low.Logged("low-latency queue"), (L"the low-latency path ran (anchor)\n" + low.Tail()).c_str());
			Assert::IsFalse(normal.Logged("low-latency queue"), (L"the Normal queue is regular\n" + normal.Tail()).c_str());
			Assert::IsTrue(low.queueDepths.size() > 10 && normal.queueDepths.size() > 10, L"samples taken");
			Assert::IsTrue(lowQueue <= 2.0, HarnessWide(std::string("low latency: queue depth too deep\n") + line).c_str());
			Assert::IsTrue(normalQueue > lowQueue, HarnessWide(std::string("the measure sees the deeper Normal queue\n") + line).c_str());
			Assert::IsTrue(lowDelay > 0.0 && normalDelay > 0.0, HarnessWide(std::string("exit latency measured\n") + line).c_str());
			Assert::IsTrue(lowDelay + period <= normalDelay,
				HarnessWide(std::string("low latency: at least one frame period less delay\n") + line).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(MixedScreenNativeUiOverAnUpscaleIsNotRebased)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MixedScreenNativeUiOverAnUpscaleIsNotRebased)
		{
			// Mixed screen through the renderer (source_resolution auto, evidence shortened to 1
			// shot / 2 s): a moving 1080p picture upscaled 2x to 4K with cuts is re-based (the
			// positive control: the check can see a re-base); the same picture with a static native
			// 4K UI over its top half (a menu over the video) is never re-based.
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("MixedScreenNativeUiOverAnUpscaleIsNotRebased")) return;
			const int mw = 1920, mh = 1080, w = 3840, h = 2160;
			std::vector<double> master(static_cast<size_t>(mw) * mh);
			{
				std::mt19937 rng(11);
				std::uniform_real_distribution<double> u(0.0, 1.0);
				struct Wave { double fx, fy, phase, amp; };
				std::vector<Wave> waves;
				for (int i = 0; i < 40; ++i)
				{
					const double f = 0.01 * std::pow(0.45 / 0.01, u(rng)), a = u(rng) * 3.14159265;
					waves.push_back({ f * std::cos(a), f * std::sin(a), u(rng) * 6.2831853, 0.02 / std::sqrt(f) });
				}
				for (int y = 0; y < mh; ++y)
					for (int x = 0; x < mw; ++x)
					{
						double v = 0.45;
						for (const Wave& wv : waves) v += wv.amp * std::cos(6.2831853 * (wv.fx * x + wv.fy * y) + wv.phase);
						master[static_cast<size_t>(y) * mw + x] = (std::min)(0.95, (std::max)(0.05, v));
					}
			}
			// The player's 2x Lanczos-3 (separable), as limited-range 10-bit codes.
			std::vector<uint16_t> upscaled(static_cast<size_t>(w) * h);
			{
				auto lanczos = [](double x) { x = std::fabs(x); if (x < 1e-9) return 1.0; if (x >= 3.0) return 0.0;
					const double px = 3.14159265358979 * x; return 3.0 * std::sin(px) * std::sin(px / 3.0) / (px * px); };
				auto line = [&](const double* src, int n, int stride, double* dst, int dstStride) {
					for (int o = 0; o < 2 * n; ++o)
					{
						const double centre = (o + 0.5) / 2.0 - 0.5;
						double sum = 0.0, wsum = 0.0;
						for (int k = static_cast<int>(std::floor(centre)) - 2; k <= static_cast<int>(std::floor(centre)) + 3; ++k)
						{
							const int kk = (std::min)(n - 1, (std::max)(0, k));
							const double wt = lanczos(centre - k);
							sum += wt * src[static_cast<size_t>(kk) * stride];
							wsum += wt;
						}
						dst[static_cast<size_t>(o) * dstStride] = sum / wsum;
					}
				};
				std::vector<double> rows(static_cast<size_t>(w) * mh), up(static_cast<size_t>(w) * h);
				for (int y = 0; y < mh; ++y) line(&master[static_cast<size_t>(y) * mw], mw, 1, &rows[static_cast<size_t>(y) * w], 1);
				for (int x = 0; x < w; ++x) line(&rows[x], mh, w, &up[x], w);
				for (size_t i = 0; i < up.size(); ++i)
					upscaled[i] = static_cast<uint16_t>(std::lround(64.0 + (std::min)(1.0, (std::max)(0.0, up[i])) * 876.0));
			}
			// The native UI: a panel with rows of 1-2 pixel glyph strokes (4K detail), top half.
			std::vector<uint16_t> mixed = upscaled;
			{
				std::mt19937 rng(23);
				for (int y = 0; y < h / 2; ++y)
					for (int x = 0; x < w; ++x)
						mixed[static_cast<size_t>(y) * w + x] = 180;
				for (int row = 0; row * 48 + 60 < h / 2; ++row)
					for (int glyph = 0; glyph * 18 + 80 < w - 80; ++glyph)
					{
						const unsigned long long bits = (static_cast<unsigned long long>(rng()) << 32) | rng();
						for (int gy = 0; gy < 7; ++gy)
							for (int gx = 0; gx < 5; ++gx)
							{
								if (!((bits >> (gy * 5 + gx)) & 1ull)) continue;
								for (int py = 0; py < 3; ++py)
									for (int px = 0; px < 2; ++px)
									{
										const int x = 80 + glyph * 18 + gx * 2 + px, y = 60 + row * 48 + gy * 3 + py;
										mixed[static_cast<size_t>(y) * w + x] = 900;
									}
							}
					}
			}
			g_harnessWidth = w;
			g_harnessHeight = h;
			g_harnessLumaShift = 2;     // 1 master pixel per frame: still an exact 2x upscale
			g_harnessShotFrames = 36;   // a cut (new framing and a brightness jump) every 1.5 s at 24p
			const FramePlan plan = RatePlan(24.0);
			const std::string settings = "source_resolution: auto\nsource_resolution_evidence_shots: 1\nsource_resolution_evidence_seconds: 2\n";
			auto report = [](const char* name, const RunResult& r) {
				Logger::WriteMessage((std::string(name) + ": " + r.sourceStatus + "\n").c_str());
				for (const std::string& line : r.log)
					if (line.find("Re-base") != std::string::npos || line.find("Source resolution") != std::string::npos)
						Logger::WriteMessage(("   " + line + "\n").c_str());
			};
			g_harnessLumaPicture = upscaled;
			g_harnessLumaStaticRows = 0;
			const RunResult plain = Run(VideoFrameEncoding::V210, "gpu", 14.0, false, settings, false, &plan);
			report("upscale", plain);
			g_harnessLumaPicture = mixed;
			g_harnessLumaStaticRows = h / 2;
			const RunResult menu = Run(VideoFrameEncoding::V210, "gpu", 14.0, false, settings, false, &plan);
			report("native UI over the upscale", menu);
			Assert::IsTrue(plain.presented && menu.presented, L"both runs presented");
			Assert::IsTrue(plain.Logged("Re-base: 3840x2160 ->"),
				(L"positive control: the plain 2x upscale is re-based under auto\n" + plain.Tail()).c_str());
			Assert::IsTrue(menu.sourceStatus.find("source_resolution auto") != std::string::npos &&
				menu.sourceStatus.find("not read") == std::string::npos, (L"the mixed screen was read (anchor)\n" + menu.Tail()).c_str());
			Assert::IsFalse(menu.Logged("Re-base:"), (L"native UI over half the screen: never re-based\n" + menu.Tail()).c_str());
		}

		// Automatic calibration (docs/calibration/AUTO-CALIBRATION.md), GPU only
		// (VP_TEST_GPU=hardware): patches through the running renderer. The
		// backbuffer is read back (PatternReadback, 10-bit swapchains) to prove the
		// codes are exact - no sigma-delta, dither, LUT or tone mapping on the patch -
		// for full field, a 10% window with its surround, and a BTB code; then video
		// resumes.
		BEGIN_TEST_METHOD_ATTRIBUTE(CalibrationPatternsAreExactCodesInTheBackbuffer)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CalibrationPatternsAreExactCodesInTheBackbuffer)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("CalibrationPatternsAreExactCodesInTheBackbuffer")) return;
			struct Shot
			{
				Calibration::PatternRequest request;
				Calibration::PatternOutputInfo after;
				bool shown = false, checked = false;
				double shownAt = 0.0, checkedAt = 0.0;
				std::string error;
			};
			Calibration::PatternOutputInfo format;
			bool formatRead = false;
			Shot shots[3];
			bool ended = false;
			FramePlan plan;
			plan.tick = [&](IVideoRenderer& renderer, double t)
			{
				if (!formatRead && t >= 1.0)
				{
					formatRead = VpvCalls::GetCalibrationOutput(&renderer, format);
					if (!formatRead) return;
					std::string reason;
					if (!Calibration::PatternFormatSupported(format, reason)) return;
					const double grey = 0.5, btb = Calibration::LimitedCodeToSignal(4);
					const Calibration::PatchCodes white = Calibration::CodesForSignal(format, { 1.0, 1.0, 1.0 });
					const Calibration::PatchCodes mid = Calibration::CodesForSignal(format, { grey, grey * 0.5, grey * 0.25 });
					const Calibration::PatchCodes black = Calibration::CodesForSignal(format, { 0.0, 0.0, 0.0 });
					const Calibration::PatchCodes below = Calibration::CodesForSignal(format, { btb, btb, btb });
					for (int c = 0; c < 3; ++c)
					{
						shots[0].request.patch[c] = white.container[c];
						shots[1].request.patch[c] = mid.container[c];
						shots[1].request.background[c] = black.container[c];
						shots[2].request.patch[c] = format.limitedRange ? below.container[c] : black.container[c];
					}
					shots[1].request.windowAreaPercent = 10.0f;
				}
				// Each shot follows the previous one's check. A shot is checked once its generation was
				// presented twice and read back, or 3 s after it was requested (an off-screen render loop can
				// stall for shader compiles at the start; a fixed 0.6 s window then read generation 0).
				for (int i = 0; i < 3; ++i)
				{
					const double at = i == 0 ? 1.2 : (shots[i - 1].checked ? shots[i - 1].checkedAt + 0.2 : 1e9);
					if (formatRead && !shots[i].shown && t >= at)
					{
						shots[i].request.active = true;
						shots[i].request.generation = static_cast<uint64_t>(i + 1);
						shots[i].request.flags = Calibration::PatternReadback;
						CString reason;
						shots[i].shown = VpvCalls::SetCalibrationPattern(&renderer, shots[i].request, reason);
						shots[i].error = CStringA(reason).GetString();
						shots[i].shownAt = t;
						if (!shots[i].shown) { shots[i].checked = true; shots[i].checkedAt = t; }
					}
					if (shots[i].shown && !shots[i].checked && t >= shots[i].shownAt + 0.6)
					{
						VpvCalls::GetCalibrationOutput(&renderer, shots[i].after);
						const uint64_t generation = static_cast<uint64_t>(i + 1);
						const bool done = shots[i].after.presentedGeneration == generation && shots[i].after.presentsOfGeneration >= 2 &&
							(shots[i].after.containerBits != 10 || shots[i].after.readbackGeneration == generation);
						if (done || t >= shots[i].shownAt + 3.0)
						{
							shots[i].checked = true;
							shots[i].checkedAt = t;
						}
					}
				}
				if (!ended && shots[2].checked && t >= shots[2].checkedAt + 0.2)
				{
					Calibration::PatternRequest off;
					CString reason;
					ended = VpvCalls::SetCalibrationPattern(&renderer, off, reason);
				}
			};
			const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 12.0, false, std::string(), false, &plan);
			for (const std::string& line : r.log)
				if (line.find("Calibration patterns:") != std::string::npos || line.find("blit") != std::string::npos)
					Logger::WriteMessage(("   " + line).c_str());
			Logger::WriteMessage(("format: container " + std::to_string(format.containerBits) + " code " +
				std::to_string(format.codeBits) + (format.limitedRange ? " limited" : " full") + " " +
				std::to_string(format.width) + "x" + std::to_string(format.height) + " " +
				std::to_string(format.refreshHz) + " Hz\n").c_str());
			Assert::IsTrue(r.presented, (L"video presented before the patterns\n" + r.Tail()).c_str());
			Assert::IsTrue(formatRead && format.available, L"GetCalibrationOutput reports the output");
			std::string reason;
			Assert::IsTrue(Calibration::PatternFormatSupported(format, reason), std::wstring(reason.begin(), reason.end()).c_str());
			for (int i = 0; i < 3; ++i)
			{
				const Shot& s = shots[i];
				const std::wstring shot = L"shot " + std::to_wstring(i) + L": ";
				Assert::IsTrue(s.shown, (shot + std::wstring(s.error.begin(), s.error.end())).c_str());
				Assert::AreEqual(static_cast<uint64_t>(i + 1), s.after.presentedGeneration, (shot + L"the patch was presented\n" + r.Tail()).c_str());
				Assert::IsTrue(s.after.presentsOfGeneration >= 2, (shot + L"presented every refresh").c_str());
			}
			Assert::IsTrue(ended, L"patterns ended");
			Assert::IsTrue(r.Logged("Calibration patterns: started"), r.Tail().c_str());
			Assert::IsTrue(r.Logged("Calibration patterns: ended"), r.Tail().c_str());
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Hardware,
				"CalibrationPatternsShowAndReadBackThroughTheRenderer", format.containerBits == 10,
				"8-bit swapchain: 10-bit swapchain required for exact patch code readback"))
				return;
			for (int i = 0; i < 3; ++i)
			{
				const Shot& s = shots[i];
				const std::wstring shot = L"shot " + std::to_wstring(i) + L": ";
				Assert::AreEqual(static_cast<uint64_t>(i + 1), s.after.readbackGeneration, (shot + L"read back").c_str());
				for (int c = 0; c < 3; ++c)
				{
					Assert::AreEqual(static_cast<int>(s.request.patch[c]), static_cast<int>(s.after.readbackCenter[c]),
						(shot + L"the centre pixel holds the exact patch code").c_str());
					const int cornerWant = i == 1 ? s.request.background[c] : s.request.patch[c];
					Assert::AreEqual(cornerWant, static_cast<int>(s.after.readbackCorner[c]),
						(shot + (i == 1 ? L"the corner holds the surround" : L"full field reaches the corner")).c_str());
				}
			}
		}

		// The whole session (Quick plan) through the running renderer with a
		// simulated meter reading the codes the renderer was asked to show: the
		// wizard's patch timing (present twice, then settle) and its end state
		// (patterns off, video back) on the real GPU. GPU only.
		BEGIN_TEST_METHOD_ATTRIBUTE(CalibrationDryRunThroughTheRenderer)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CalibrationDryRunThroughTheRenderer)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("CalibrationDryRunThroughTheRenderer")) return;
			// TD-11: ScopedTempDir first, then session/worker, then outer ScopedWorkerJoin safety net;
			// plan.beforeTeardown cancels & joins worker strictly BEFORE RunResources destroys renderer / FreeLibrary(dll).
			ScopedTempDir outDirGuard("vp-calibration-gpu");
			const std::string& folder = outDirGuard.path;
			const std::string config = folder + "\\VideoProcessor.cfg";
			{
				std::ofstream file(config, std::ios::binary);
				file << "[vprenderer.color.Rec709]\ncalibration_lut_enabled: false\ncalibration_lut_bt709: none\n";
			}
			std::shared_ptr<Calibration::RendererPatternSink> sink;
			std::shared_ptr<Calibration::CalibrationSession> session;
			std::unique_ptr<Calibration::ISessionClock> clock = Calibration::CreateSystemClock();
			std::thread worker;
			struct ScopedWorkerJoin
			{
				std::shared_ptr<Calibration::CalibrationSession>& sess;
				std::thread& th;
				~ScopedWorkerJoin()
				{
					if (sess)
						sess->Cancel();
					if (th.joinable())
						th.join();
				}
			} outerJoin{ session, worker };
			bool started = false;
			double startT = 0.0;
			bool timedOut = false;
			std::string lastReason;
			Calibration::SessionStatus final;
			// Diagnostics: the patch index against time (one sample per tick), so a slow run shows
			// where the seconds went, and the renderer's own pattern timing from its log.
			struct PatchSample { double seconds; int patchIndex; };
			std::vector<PatchSample> timeline;
			FramePlan plan;
			plan.tick = [&](IVideoRenderer& renderer, double t)
			{
				if (started && session && !final.measured)
				{
					const int index = session->Status().patchIndex;
					if (timeline.empty() || timeline.back().patchIndex != index) timeline.push_back({ t, index });
				}
				// Start only once the renderer reports a usable output: at a fixed 1 s the render thread can still be
				// initialising (cold shader cache), and the session would fail with "the renderer is not running".
				Calibration::PatternOutputInfo ready;
				if (!started && t >= 1.0)
				{
					const bool got = VpvCalls::GetCalibrationOutput(&renderer, ready);
					lastReason = got ? std::string(ready.reason) : std::string("GetCalibrationOutput returned false");
				}
				if (!started && t >= 1.0 && ready.available)
				{
					started = true;
					startT = t;
					IVideoRenderer* raw = &renderer;
					sink = std::make_shared<Calibration::RendererPatternSink>(
						[raw]() { return std::shared_ptr<IVideoRenderer>(raw, [](IVideoRenderer*) {}); });
					Calibration::CalibrationSettings settings;
					settings.plan = Calibration::PlanChoice::Quick;
					settings.warmupMinutes = 0;
					settings.settleMs = 40;
					settings.verifyAfter = false;
					settings.lutSize = 17;
					Calibration::SessionEnvironment env;
					env.vpRoot = folder;
					env.configPath = config;
					env.displayName = "gpu-dry-run";
					Calibration::RendererPatternSink* s = sink.get();
					std::unique_ptr<Calibration::IMeter> meter(new Calibration::SimulatedScreenMeter(
						[s](Calibration::Vec3& device) { return s->Showing(device); },
						Calibration::SimulatedDisplayParams(), Calibration::SimulatedMeterParams(), nullptr));
					session = std::make_shared<Calibration::CalibrationSession>(settings, env, std::move(meter), 0.002,
						*sink, *clock);
					session->Start();
					worker = std::thread([session]()
					{
						while (session->Step())
							if (session->Status().step == Calibration::SessionStep::Placement && session->Status().haveReading)
								session->Continue();
					});
				}
				if (started && worker.joinable() && (session->Finished() ||
					session->Status().step == Calibration::SessionStep::Review ||
					t >= (std::min)(startT + 27.0, 29.5)))
				{
					timedOut = !session->Finished() && session->Status().step != Calibration::SessionStep::Review;
					if (session->Status().step != Calibration::SessionStep::Review) session->Cancel();
					else session->Discard();
					worker.join();
					final = session->Status();
				}
			};
			plan.beforeTeardown = [&]()
			{
				if (session)
					session->Cancel();
				if (worker.joinable())
					worker.join();
			};
			const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 30.0, false, std::string(), false, &plan);
			Assert::IsFalse(worker.joinable(), L"TD-11: worker must already be joined before Run() tears down renderer and unloads DLL");
			if (!started)
				Assert::Fail((L"renderer never reported a usable calibration output within the run: " +
					std::wstring(lastReason.begin(), lastReason.end())).c_str());
			Logger::WriteMessage(("dry run: " + std::string(Calibration::ToString(final.step)) + " measured " +
				std::to_string(final.measured) + " skipped " + std::to_string(final.skipped) + " format " + final.format +
				"\n" + final.message + "\n" + final.review + "\n").c_str());
			{
				std::string trace;
				for (const PatchSample& sample : timeline)
					trace += "  t=" + std::to_string(sample.seconds) + " s: patch " + std::to_string(sample.patchIndex) + "\n";
				Logger::WriteMessage(("patch timeline (a new line per patch):\n" + trace).c_str());
				std::string lines;
				for (const std::string& line : r.log)
					if (line.find("Calibration") != std::string::npos || line.find("calibration patch") != std::string::npos)
						lines += "  " + line + "\n";
				Logger::WriteMessage(("renderer calibration log lines:\n" + lines).c_str());
			}
			Assert::IsTrue(r.presented, r.Tail().c_str());
			Assert::IsFalse(timedOut, L"the session did not finish within its own budget after it started");
			Assert::IsTrue(final.step == Calibration::SessionStep::Discarded,
				(L"the dry run reached the review\n" + std::wstring(final.message.begin(), final.message.end())).c_str());
			Assert::IsTrue(final.measured > 50);
			Assert::IsTrue(r.Logged("Calibration patterns: ended"), r.Tail().c_str());

			// TD-11 same-input negative control: short-budget Run(3.2 s) where dry-run patches are mid-flight at 3.2 s;
			// assert beforeTeardown cancels and joins cancelWorker cleanly BEFORE FreeLibrary(dll).
			{
				ScopedTempDir cancelDirGuard("vp-calibration-gpu-cancel");
				const std::string cancelConfig = cancelDirGuard.path + "\\VideoProcessor.cfg";
				{
					std::ofstream file(cancelConfig, std::ios::binary);
					file << "[vprenderer.color.Rec709]\ncalibration_lut_enabled: false\ncalibration_lut_bt709: none\n";
				}
				std::shared_ptr<Calibration::RendererPatternSink> cancelSink;
				std::shared_ptr<Calibration::CalibrationSession> cancelSession;
				std::thread cancelWorker;
				ScopedWorkerJoin cancelOuterJoin{ cancelSession, cancelWorker };
				bool cancelStarted = false;
				bool cancelBeforeTeardownRan = false;
				Calibration::SessionStatus cancelFinal;
				FramePlan cancelPlan;
				cancelPlan.tick = [&](IVideoRenderer& renderer, double t)
				{
					Calibration::PatternOutputInfo ready;
					if (!cancelStarted && t >= 1.5 && VpvCalls::GetCalibrationOutput(&renderer, ready) && ready.available)
					{
						cancelStarted = true;
						IVideoRenderer* raw = &renderer;
						cancelSink = std::make_shared<Calibration::RendererPatternSink>(
							[raw]() { return std::shared_ptr<IVideoRenderer>(raw, [](IVideoRenderer*) {}); });
						Calibration::CalibrationSettings settings;
						settings.plan = Calibration::PlanChoice::Quick;
						settings.warmupMinutes = 0;
						settings.settleMs = 80;
						settings.verifyAfter = false;
						settings.lutSize = 17;
						Calibration::SessionEnvironment env;
						env.vpRoot = cancelDirGuard.path;
						env.configPath = cancelConfig;
						env.displayName = "gpu-dry-run-cancel";
						Calibration::RendererPatternSink* sPtr = cancelSink.get();
						std::unique_ptr<Calibration::IMeter> meter(new Calibration::SimulatedScreenMeter(
							[sPtr](Calibration::Vec3& device) { return sPtr->Showing(device); },
							Calibration::SimulatedDisplayParams(), Calibration::SimulatedMeterParams(), nullptr));
						cancelSession = std::make_shared<Calibration::CalibrationSession>(settings, env, std::move(meter), 0.002,
							*cancelSink, *clock);
						cancelSession->Start();
						cancelWorker = std::thread([cancelSession]()
						{
							while (cancelSession->Step())
								if (cancelSession->Status().step == Calibration::SessionStep::Placement && cancelSession->Status().haveReading)
									cancelSession->Continue();
						});
					}
				};
				cancelPlan.beforeTeardown = [&]()
				{
					cancelBeforeTeardownRan = true;
					if (cancelSession)
						cancelSession->Cancel();
					if (cancelWorker.joinable())
						cancelWorker.join();
					if (cancelSession)
						cancelFinal = cancelSession->Status();
				};
				(void)Run(VideoFrameEncoding::V210, "gpu", 3.2, false, std::string(), false, &cancelPlan);
				Assert::IsTrue(cancelBeforeTeardownRan, L"TD-11 negative control: beforeTeardown hook did not run");
				Assert::IsFalse(cancelWorker.joinable(), L"TD-11 negative control: worker must be joined before FreeLibrary(dll)");
				if (cancelStarted)
				{
					Assert::IsTrue(cancelFinal.step == Calibration::SessionStep::Cancelled ||
						cancelFinal.step == Calibration::SessionStep::Review ||
						cancelFinal.step == Calibration::SessionStep::Discarded,
						(L"TD-11 negative control: expected Cancelled (or completed) step on short-budget cancel, got " +
							std::wstring(Calibration::ToString(cancelFinal.step), Calibration::ToString(cancelFinal.step) + std::strlen(Calibration::ToString(cancelFinal.step)))).c_str());
				}
			}
		}

		// Calibration phase 2 (HDR verify), GPU only: the renderer reports VP's own
		// tone curve (libplacebo's, for the frame's colour mapping) and the HDR
		// metadata it sends with the output format - on a PQ output only. On an SDR
		// output the fields stay empty (the verify run refuses SDR).
		BEGIN_TEST_METHOD_ATTRIBUTE(CalibrationToneCurveReportedWithTheOutput)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CalibrationToneCurveReportedWithTheOutput)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("CalibrationToneCurveReportedWithTheOutput")) return;
			Calibration::PatternOutputInfo info;
			bool read = false;
			FramePlan plan;
			plan.tick = [&](IVideoRenderer& renderer, double t)
			{
				if (!read && t >= 1.5) read = VpvCalls::GetCalibrationOutput(&renderer, info);
			};
			const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 3.0, false, std::string(), false, &plan);
			Assert::IsTrue(r.presented, r.Tail().c_str());
			Assert::IsTrue(read, L"GetCalibrationOutput reports the output");
			Logger::WriteMessage(("transfer " + std::to_string(static_cast<int>(info.transfer)) + " tone points " +
				std::to_string(info.toneCurveCount) + " function " + info.toneFunction + " source peak " +
				std::to_string(info.sourcePeakNits) + " target peak " + std::to_string(info.targetPeakNits) + "\n").c_str());
			if (info.transfer != Calibration::SignalTransfer::Pq)
			{
				Assert::AreEqual(0u, info.toneCurveCount, L"no tone curve on an SDR output");
				// PQ tone-curve assertions live in CalibrationToneCurveReportedWithTheOutput_HdrLeg (Kind::PqOutput).
				return;
			}
			Assert::IsTrue(info.toneCurveCount >= 2);
			Assert::IsTrue(info.targetPeakNits > 0.0f && info.sourcePeakNits > 0.0f);
			for (uint32_t i = 1; i < info.toneCurveCount; ++i)
			{
				Assert::IsTrue(info.toneCurveSourceNits[i] > info.toneCurveSourceNits[i - 1]);
				Assert::IsTrue(info.toneCurveOutputNits[i] >= info.toneCurveOutputNits[i - 1]);
				Assert::IsTrue(info.toneCurveOutputNits[i] <= info.targetPeakNits * 1.01f + 0.01f);
			}
		}

		// CALIB-TONECURVE-HDR-LEG (W6-3b): dedicated PQ/HDR10 tone-curve reporting leg.
		// Emits exact SKIP-NO-HARDWARE when no physical HDR PQ display/output is active
		// (and fails hard under VP_TEST_REQUIRE_HARDWARE=1); hardware-free PQ curve math
		// is verified in CalibrationLutHostTests::SyntheticPqToneCurveReportingMatchesHdrVerifyContract.
		BEGIN_TEST_METHOD_ATTRIBUTE(CalibrationToneCurveReportedWithTheOutput_HdrLeg)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CalibrationToneCurveReportedWithTheOutput_HdrLeg)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("CalibrationToneCurveReportedWithTheOutput_HdrLeg")) return;
			// Request a 1000-nit PQ HDR10 source on an on-screen window so an HDR-enabled display
			// produces a genuine PL_COLOR_TRC_PQ target and exercises Adapter::NoteToneCurve/FillOutputInfo.
			g_harnessPqSourceNits = 1000.0;
			Calibration::PatternOutputInfo info;
			bool read = false;
			FramePlan plan;
			plan.tick = [&](IVideoRenderer& renderer, double t)
			{
				if (!read && t >= 1.5) read = VpvCalls::GetCalibrationOutput(&renderer, info);
			};
			const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 3.0, false, std::string(), true, &plan);
			Assert::IsTrue(r.presented, r.Tail().c_str());
			Assert::IsTrue(read, L"GetCalibrationOutput reports the output");
			if (info.transfer != Calibration::SignalTransfer::Pq)
				Assert::AreEqual(0u, info.toneCurveCount, L"SDR output must not report a PQ tone curve");
			// W6 fix B2 (S2, tests-tools M4): the PQ leg is a real prerequisite (Kind::PqOutput), not a bare log line. Under
			// VP_TEST_REQUIRE_HARDWARE=1 (the chain gate) an SDR output FAILS this test, and the gate lists it as the known failure
			// S5-HIGH-01 (run_chain_gate.ps1 $knownFailures) until the output policy can produce a PQ target.
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::PqOutput, "CalibrationToneCurveReportedWithTheOutput_HdrLeg",
				info.transfer == Calibration::SignalTransfer::Pq,
				"the output is not PQ: LibplaceboOutputPolicy implements SDR-only DXGI swapchain encodings (S5-HIGH-01, deferred; SDR "
				"toneCurveCount=0 verified; the reporting contract is CalibrationLutHostTests::SyntheticPqToneCurveReportingMatchesHdrVerifyContract)"))
				return;
			Assert::IsTrue(info.toneCurveCount >= 2 && info.toneCurveCount <= Calibration::PatternOutputInfo::ToneCurveMax,
				L"PQ output must report a valid tone curve sample count");
			Assert::IsTrue(info.targetPeakNits > 0.0f && info.sourcePeakNits > 0.0f && info.targetBlackNits >= 0.0f,
				L"PQ output must report positive source/target peak luminance");
			Assert::IsTrue(info.toneFunction[0] != '\0', L"PQ output must name the active tone-mapping function");
			Assert::IsTrue(info.sentMaxLuma >= 0.0f && info.sentMinLuma >= 0.0f,
				L"PQ output must report non-negative HDR metadata");
			for (uint32_t i = 1; i < info.toneCurveCount; ++i)
			{
				Assert::IsTrue(info.toneCurveSourceNits[i] > info.toneCurveSourceNits[i - 1],
					L"PQ tone curve source nits must strictly increase");
				Assert::IsTrue(info.toneCurveOutputNits[i] >= info.toneCurveOutputNits[i - 1],
					L"PQ tone curve output nits must be monotonic");
				Assert::IsTrue(info.toneCurveOutputNits[i] <= info.targetPeakNits * 1.01f + 0.01f,
					L"PQ tone curve output must stay bounded by target peak");
			}
		}

		// ---- Vector engine on demand (vector_demand). The renderer logs "Vector engine: <status>"
		// on change, "Vector engine: vectors delivered (...)" once per mode and a 5 s statistics line.

		// Probe NVIDIA Optical Flow hardware capability directly via DXGI + NvOpticalFlow::Engine (as in
		// ProducerThroughputBench / NvOpticalFlowTests) rather than self-probing the renderer at 23.976p
		// (which masked broken NVOF as SKIP-NO-ENGINE and failed on 120 Hz / integer-multiple displays).
		static bool VectorTestEngineHere(std::string& outReason)
		{
			static int engineHere = -1;
			static std::string cachedReason;
			const std::string adapterFilter = HarnessEnvText("VP_TEST_ADAPTER");
			if (adapterFilter.empty() && engineHere >= 0)
			{
				outReason = cachedReason;
				return engineHere != 0;
			}

			CComPtr<IDXGIFactory1> factory;
			if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
			{
				outReason = "CreateDXGIFactory1 failed";
				return false;
			}

			std::string filterUpper = adapterFilter;
			for (size_t i = 0; i < filterUpper.size(); ++i)
				filterUpper[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(filterUpper[i])));

			CComPtr<IDXGIAdapter1> chosen;
			DXGI_ADAPTER_DESC1 chosenDesc{};
			for (UINT i = 0; !chosen; ++i)
			{
				CComPtr<IDXGIAdapter1> adapter;
				if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND)
					break;
				DXGI_ADAPTER_DESC1 desc{};
				if (FAILED(adapter->GetDesc1(&desc)))
					continue;
				if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
					continue;
				char nameBuf[256] = {};
				WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, nameBuf, sizeof(nameBuf) - 1, nullptr, nullptr);
				std::string nameUpper(nameBuf);
				for (size_t k = 0; k < nameUpper.size(); ++k)
					nameUpper[k] = static_cast<char>(std::toupper(static_cast<unsigned char>(nameUpper[k])));
				if (!filterUpper.empty() && nameUpper.find(filterUpper) == std::string::npos)
					continue;
				if (desc.VendorId == 0x10DE || !filterUpper.empty())
				{
					chosen = adapter;
					chosenDesc = desc;
				}
			}

			if (!chosen || chosenDesc.VendorId != 0x10DE)
			{
				outReason = filterUpper.empty()
					? "no hardware NVIDIA DXGI adapter found for NvOpticalFlow"
					: ("selected VP_TEST_ADAPTER='" + adapterFilter + "' is not a hardware NVIDIA adapter");
				if (adapterFilter.empty())
				{
					engineHere = 0;
					cachedReason = outReason;
				}
				return false;
			}

			const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
			CComPtr<ID3D11Device> device;
			CComPtr<ID3D11DeviceContext> context;
			if (FAILED(D3D11CreateDevice(chosen, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, 2,
				D3D11_SDK_VERSION, &device, nullptr, &context)))
			{
				outReason = "D3D11CreateDevice failed on NVIDIA adapter";
				return false;
			}

			NvOpticalFlow::Engine engine;
			const bool opened = engine.Open(device, context, 960, 540, NvOpticalFlow::Preset::Fast);
			outReason = opened ? std::string() : ("NvOpticalFlow::Engine::Open failed on NVIDIA adapter: " + engine.LastError());
			if (adapterFilter.empty())
			{
				engineHere = opened ? 1 : 0;
				cachedReason = outReason;
			}
			return opened;
		}

		// Vectors were delivered: the on-demand engine says so, or the look-ahead worker reports pair hits (periodic line, H > 0) or,
		// at the end of the run, "pairs taken N" with N > 0 (the periodic line can be missed by a short run).
		static bool VectorsDelivered(const RunResult& r)
		{
			// Part B1 (T3): accept ONLY "engine ahead" (never "source matcher"), or positive ahead hits / pairs taken.
			if (r.Logged("Vector engine: vectors delivered (forward, source engine ahead)"))
				return true;
			for (const std::string& line : r.log)
			{
				if (line.find("Vector engine: ") != std::string::npos && line.find("(ahead hits ") != std::string::npos &&
					line.find("(ahead hits 0,") == std::string::npos)
					return true;
				const size_t at = line.find("Motion ahead: ");
				const size_t taken = at == std::string::npos ? std::string::npos : line.find("pairs taken ", at);
				if (taken != std::string::npos && std::atoll(line.c_str() + taken + 12) > 0)
					return true;
			}
			return false;
		}

		static std::string VectorTestLines(const RunResult& r)
		{
			std::string out;
			for (const std::string& line : r.log)
				if (line.find("Vector engine:") != std::string::npos || line.find("Motion ahead") != std::string::npos)
					out += "  " + line + "\n";
			return out;
		}

		static bool VectorTestSkip(const char* name)
		{
			std::string reason;
			const bool ok = VectorTestEngineHere(reason);
			return !HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Gpu, name, ok,
				reason.empty() ? "no NVIDIA optical-flow engine available" : reason);
		}

		// WAIVER-B1-ENGINE-04 (lead18 plan-motion-engine-switch.md (b)): the W2-C1 starter rule (WAIVER-C1-10) is retired: the motion
		// engine is ONE switch and any registered want runs it. The "no starter" status wording ("idle (no starter)", "loaded idle for
		// hiccup repair (no starter runs it)", "loaded, not running (no starter runs it)") never appears any more.
		static bool StarterWordingLogged(const RunResult& r)
		{
			for (const std::string& line : r.log)
				if (line.find("Vector engine: ") != std::string::npos && line.find("no starter") != std::string::npos)
					return true;
			return false;
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(VectorEngineDeliversAtEveryRate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VectorEngineDeliversAtEveryRate)
		{
			const HarnessScope harnessScope;
			// WAIVER-B1-ENGINE-04 (lead18 plan-motion-engine-switch.md (d6); supersedes WAIVER-C1-10's leg A): the motion engine is ONE
			// switch, default on, with no starter gate, so the original premise is back: VP's debander on as the vector consumer, the engine
			// runs on demand at every source rate and delivers vectors.
			// Leg A, shipped defaults (no de-judder), VP's debander on: the engine is on and delivers vectors at every rate; no starter
			// wording; no extras, no de-judder, no interpolation (the deband hold is not a synthesis consumer).
			// Leg B, the de-judder's standing demand (dejudder_strength): unchanged (the positive de-judder case).
			// Leg C (new): vector_demand off with the debander on: no motion work, no "Vector engine:" line, the OFF status line names
			// the deband hold (Ctrl+I), and it is not a Fallbacks entry (Q2).
			// The signal rate is the source rate; the display is the machine's own (the engine keys on
			// the source, never on the display: 30p on 60 Hz and 24p on 24 Hz are source-rate cases).
			if (!RequireHardwareOrSkip("VectorEngineDeliversAtEveryRate")) return;
			if (VectorTestSkip("VectorEngineDeliversAtEveryRate")) return;
			struct Rate { const char* name; int numerator; int denominator; bool film; };
			const Rate rates[] = { { "24p", 24000, 1001, true }, { "30p", 30000, 1001, false }, { "50p", 50000, 1000, false },
				{ "60p", 60000, 1000, false }, { "59.94p", 60000, 1001, false } };
			int positiveLegs = 0;
			for (const Rate& rate : rates)
			{
				FramePlan plan;
				plan.rateNumerator = rate.numerator;
				plan.rateDenominator = rate.denominator;
				plan.preRenderCount = 12;
				plan.step = [](int n) { FrameStep f; f.content = n; return f; };
				const std::wstring name = HarnessWide(rate.name);
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 8.0, rate.film, "deband_vp: on\n", false, &plan);
				Logger::WriteMessage((std::string(rate.name) + " (deband_vp only):\n" + VectorTestLines(r)).c_str());
				Assert::IsTrue(r.presented, (name + L": frames presented\n" + r.Tail()).c_str());
				Assert::IsFalse(StarterWordingLogged(r), (name + L": the starter wording is retired\n" + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("Vector engine: on"), (name + L": the vector engine is on for the deband hold\n" + r.Tail()).c_str());
				Assert::IsTrue(VectorsDelivered(r), (name + L": vectors delivered to the deband hold\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("De-judder extras:"), (name + L": no extras ran\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("De-judder: active"), (name + L": the de-judder never active\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("Interpolation: interpolating"), (name + L": no interpolation ran\n" + r.Tail()).c_str());
				const RunResult o = Run(VideoFrameEncoding::V210, "gpu", 6.0, rate.film, "vector_demand: off\ndeband_vp: on\n", false, &plan);
				Logger::WriteMessage((std::string(rate.name) + " (vector_demand off):\n" + VectorTestLines(o) + "  status: " + o.dejudderStatus +
					"\n  " + o.fallbacksStatus + "\n").c_str());
				Assert::IsTrue(o.presented, (name + L": engine off: frames presented\n" + o.Tail()).c_str());
				Assert::IsFalse(o.Logged("Vector engine:"), (name + L": engine off: no Vector engine line\n" + o.Tail()).c_str());
				Assert::IsFalse(VectorsDelivered(o), (name + L": engine off: no vectors delivered\n" + o.Tail()).c_str());
				Assert::IsTrue(o.dejudderStatus.find("motion engine off (setting): ") != std::string::npos &&
					o.dejudderStatus.find("deband hold") != std::string::npos &&
					o.dejudderStatus.find("use their non-motion path") != std::string::npos,
					(name + L": engine off: the status line names the deband hold\n" + HarnessWide(o.dejudderStatus) + o.Tail()).c_str());
				Assert::IsTrue(o.fallbacksStatus.find("motion engine") == std::string::npos &&
					o.fallbacksStatus.find("without vectors") == std::string::npos,
					(name + L": engine off is a setting, not a Fallbacks entry (Q2)\n" + HarnessWide(o.fallbacksStatus)).c_str());
				const RunResult s = Run(VideoFrameEncoding::V210, "gpu", 8.0, rate.film, "deband_vp: on\ndejudder_strength: 0.25\n", false, &plan);
				Logger::WriteMessage((std::string(rate.name) + " (de-judder standing demand = starter):\n" + VectorTestLines(s)).c_str());
				Assert::IsTrue(s.presented, (name + L": starter run: frames presented\n" + s.Tail()).c_str());
				// A source the de-judder serves by repeats alone (display rate an integer multiple of the source rate, e.g. 30p on ~60 Hz) or
				// that is as fast as the display needs no motion estimate; derived from the measured display rate (never from a log string).
				const double ratio = HarnessMonitorHz() / (double(rate.numerator) / double(rate.denominator));
				// Video (50 Hz and up, 49 Hz with the 2% tolerance: DejudderPolicy kVideoRateFloorHz) is never de-juddered on any display; a film-like
				// source on a display that is an integer multiple of it is served by repeats. Both follow from the measured rates, at any display rate.
				const double sourceHz = double(rate.numerator) / double(rate.denominator);
				const bool videoClass = sourceHz >= 49.0;
				const bool repeatServed = videoClass || std::fabs(ratio - std::floor(ratio + 0.5)) < 0.02 * ratio || ratio < 1.25;
				if (repeatServed)
				{
					// B1 (OD:813-814): starter gate retired; deband_vp: on delivers vectors at every rate while de-judder stays inactive on repeat-served sources.
					Assert::IsTrue(s.Logged("Vector engine: on"), (name + L": repeat-served source with deband_vp still runs vector engine\n" + s.Tail()).c_str());
					Assert::IsTrue(VectorsDelivered(s), (name + L": repeat-served source with deband_vp still delivers vectors\n" + s.Tail()).c_str());
					Assert::IsFalse(s.Logged("De-judder extras:"), (name + L": repeat-served source runs no de-judder extras\n" + s.Tail()).c_str());
					Assert::IsFalse(s.Logged("De-judder: active"), (name + L": repeat-served source keeps de-judder inactive\n" + s.Tail()).c_str());
					continue;
				}
				++positiveLegs;
				Assert::IsTrue(s.Logged("Vector engine: on"), (name + L": with a starter the vector engine is on\n" + s.Tail()).c_str());
				Assert::IsTrue(VectorsDelivered(s), (name + L": with a starter vectors are delivered\n" + s.Tail()).c_str());
			}
			// Every film-like rate that is not repeat-served on this display must reach the positive leg (24p on a ~60 Hz display does);
			// on a display that is an integer multiple of every film rate (e.g. 120 Hz) the product serves all of them by repeats and none is due.
			int expectedPositive = 0;
			for (const Rate& rate : rates)
			{
				const double hz = double(rate.numerator) / double(rate.denominator);
				const double r = HarnessMonitorHz() / hz;
				if (!(hz >= 49.0 || std::fabs(r - std::floor(r + 0.5)) < 0.02 * r || r < 1.25))
					++expectedPositive;
			}
			Assert::AreEqual(expectedPositive, positiveLegs, L"every non-repeat-served film-like rate reached the positive starter leg");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ThirtyPDejudderStarterPresentsFrames)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ThirtyPDejudderStarterPresentsFrames)
		{
			const HarnessScope harnessScope;
			// D-30P-DEJUDDER-STALL (102b; HF 2026-11-14 07:31): a 30p source with the de-judder starter (dejudder_strength) on a
			// display (the ratio is logged; an integer multiple is the suspect case) must still present frames. The rate is the source's own and the
			// display is the machine's (never a fixed 60 Hz: HarnessMonitorHz). New test only; the existing legs are unchanged.
			// Overlap: VectorEngineDeliversAtEveryRate leg B (30p) makes the same Run and asserts presented; this is the focused
			// regression + diagnostic leg for D-30P (adds the render_failed assert, the filtered lines and the full log).
			// Batch B (WAIVER-B1-ENGINE-04, name only): "starter" here means the de-judder's standing demand (dejudder_strength); the
			// starter gate is retired (the engine is one switch), the test name and its log tags stay for the D-30P records.
			if (!RequireHardwareOrSkip("ThirtyPDejudderStarterPresentsFrames")) return;
			if (VectorTestSkip("ThirtyPDejudderStarterPresentsFrames")) return;
			// D-30P-COLD-START-STALL (102b): VP_TEST_D30P_COLD_CACHE=1 runs this test on a fresh, empty shader cache (removed
			// before and after), so each rerun is a real cold start. Unset: the shared warm cache, as every other test.
			struct ColdFolder
			{
				std::string path;
				explicit ColdFolder(const std::string& p) : path(p) { if (!path.empty()) RemoveFolderTree(path); }
				~ColdFolder() { if (!path.empty()) RemoveFolderTree(path); }
			};
			const bool coldCache = HarnessEnvText("VP_TEST_D30P_COLD_CACHE") == "1";
			const std::string runTag = std::to_string(GetCurrentProcessId()) + "-" +
				std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
			const std::string coldName = coldCache ? "vp-harness-shader-cache-d30p-cold-" + runTag : std::string();
			const ColdFolder cold(coldCache ? Here() + coldName : std::string());
			if (coldCache) g_harnessShaderCacheName = coldName;
			Logger::WriteMessage(coldCache ? ("30p starter: cold shader cache " + coldName + "\n").c_str() : "30p starter: warm shader cache\n");
			FramePlan plan;
			plan.rateNumerator = 30000;
			plan.rateDenominator = 1001;
			plan.step = [](int n) { FrameStep f; f.content = n; return f; };
			const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 6.0, false, "deband_vp: on\ndejudder_strength: 0.25\n", false, &plan);
			// The whole run's presentation-relevant lines (the 25-line Tail is too short to show why nothing presented).
			std::string why;
			int kept = 0;
			for (const std::string& line : r.log)
			{
				if (kept >= 400) break;
				if (line.find("render_failed") != std::string::npos || line.find("Present failed") != std::string::npos ||
					line.find("Render-ahead") != std::string::npos || line.find("De-judder") != std::string::npos ||
					line.find("Motion ahead") != std::string::npos || line.find("consecutive") != std::string::npos ||
					line.find("paused") != std::string::npos || line.find("stale") != std::string::npos || line.find("Alpha dropped") != std::string::npos)
				{
					why += line.substr(0, 300) + "\n";
					++kept;
				}
			}
			{   // the whole run log, start to end, beside the TRX (the assert message carries only the filtered lines)
				char* temp = nullptr; size_t n = 0;
				if (_dupenv_s(&temp, &n, "TEMP") == 0 && temp)
				{
					// One file per run (PID + time), so reruns keep every log; the path is reported only when the write succeeded.
					const std::string path = std::string(temp) + "\\d30p-starter-full-" + runTag + ".log";
					free(temp);
					std::ofstream out(path, std::ios::trunc);
					for (const std::string& line : r.log) out << line << "\n";
					out.flush();
					Logger::WriteMessage(out.good() ? ("30p starter: full log " + path + "\n").c_str() : ("30p starter: full log NOT written (" + path + ")\n").c_str());
				}
			}
			const double ratio = HarnessMonitorHz() / (30000.0 / 1001.0);
			Logger::WriteMessage(("30p starter: display/source ratio " + std::to_string(ratio) + "\n" + why).c_str());
			Assert::IsTrue(r.presented, (L"30p + de-judder starter: frames presented\n" + HarnessWide(why.c_str()) + r.Tail()).c_str());
			Assert::IsFalse(r.Logged("Alpha dropped frame: reason=render_failed"), (L"30p + de-judder starter: no render_failed drops\n" + r.Tail()).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(VectorEngineGamesDepthOneEngagesAtOneAhead)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VectorEngineGamesDepthOneEngagesAtOneAhead)
		{
			const HarnessScope harnessScope;
			// B1 + ForwardShallow (owner 2026-11-01, 4ff748899, VectorDemand.h:211-228; B1 retired the starter gate,
			// superseding WAIVER-C1-10): vectors never ADD queue depth, and a games queue (queue_size 4, target_frames 2,
			// queueAheadCapacity == 1) runs forward look-ahead on its already-queued frames (ForwardShallow).
			// Legs A (deband_vp alone) and B (deband_vp + dejudder_strength 0.25 at 24p) must:
			//   1. engage forward shallow look-ahead and deliver real NVOF vectors (VectorsDelivered);
			//   2. never add queue depth (policy target=2, prefill target=2, queue depth summary desired=2 healthy=1..2,
			//      and runtime median queue depth <= 2.0).
			// Leg C (Normal queue at 24p) remains the positive control on a full Normal queue.
			if (!RequireHardwareOrSkip("VectorEngineGamesDepthOneEngagesAtOneAhead")) return;
			if (VectorTestSkip("VectorEngineGamesDepthOneEngagesAtOneAhead")) return;
			g_harnessApplySnapshot = true;
			g_harnessQueueTarget = 2;   // the harness sets the target itself after the snapshot (SetQueueFramePolicy)
			// CFA-2 starter rule:
			//  A) Reuse-only consumer (deband_vp: on, temporal_dither: libplacebo) on games shallow queue abstains (ReuseOnly:
			//     no engine started, no look-ahead depth, deband hold named without vectors, target_frames=2 preserved).
			//  B) CFA-2 starter (temporal_dither: auto -> SigmaDelta with VP_TEST_SHADER_DIR) + deband_vp on games shallow
			//     queue engages ForwardShallow look-ahead at depth 1 (ServeStatistics substitution, count > 0, target_frames=2).
			//  C) Normal queue with de-judder synthesis engages Normal look-ahead (ForwardShallow count == 0).
			const std::string here = Here();
			const RunResult none = Run(VideoFrameEncoding::V210, "gpu", 9.0, false,
				"temporal_dither: libplacebo\ndeband_vp: on\n[queue.Low_Latency]\nqueue_size: 4\ntarget_frames: 2\n");
			SetEnvironmentVariableA("VP_TEST_SHADER_DIR", here.substr(0, here.size() - 1).c_str());
			g_harnessQueueTarget = 2;
			const FramePlan starterPlan = RatePlan(HarnessMonitorHz() * 0.4);
			const RunResult lowStarter = Run(VideoFrameEncoding::V210, "gpu", 9.0, false,
				"temporal_dither: auto\ndeband_vp: on\ndejudder_strength: 0.25\n[queue.Low_Latency]\nqueue_size: 4\ntarget_frames: 2\n", false, &starterPlan);
			SetEnvironmentVariableA("VP_TEST_SHADER_DIR", nullptr);
			g_harnessQueueTarget = 0;
			const RunResult normal = Run(VideoFrameEncoding::V210, "gpu", 9.0, false,
				"deband_vp: on\ndejudder_strength: 0.25\n[queue.Normal]\nqueue_size: 32\ntarget_frames: 5\n", false, &starterPlan);
			g_harnessApplySnapshot = false;
			Logger::WriteMessage(("A deband_vp only (CFA-2 ReuseOnly abstention on games shallow queue):\n" + VectorTestLines(none)).c_str());
			Logger::WriteMessage(("B CFA-2 starter on games shallow queue:\n" + VectorTestLines(lowStarter)).c_str());
			Logger::WriteMessage(("C Normal queue:\n" + VectorTestLines(normal)).c_str());
			struct ShallowTelemetry { long long statusCount = 0; long long logCount = 0; };
			auto parseAfter = [](const std::string& text, const char* marker) -> long long {
				const size_t pos = text.find(marker);
				if (pos == std::string::npos)
					return 0LL;
				return std::atoll(text.c_str() + pos + std::strlen(marker));
			};
			auto logShallowTelemetry = [&parseAfter](const char* leg, const RunResult& r) -> ShallowTelemetry {
				ShallowTelemetry tel;
				std::string out = std::string(leg) + " shallow-queue stats:\n";
				bool anyStats = false;
				for (const std::string& line : r.log)
				{
					if (line.find("Vector engine: ") != std::string::npos && line.find(" pairs (ahead hits ") != std::string::npos)
					{
						out += "  [stats] " + line + "\n";
						anyStats = true;
						tel.logCount = (std::max)(tel.logCount, parseAfter(line, ", shallow backward "));
					}
					else if (line.find("ForwardShallow backward pairs served ") != std::string::npos)
					{
						out += "  [log-status] " + line + "\n";
						tel.statusCount = (std::max)(tel.statusCount, parseAfter(line, "ForwardShallow backward pairs served "));
					}
				}
				if (!anyStats)
					out += "  [stats] (no periodic Vector engine pairs line logged)\n";
				if (r.dejudderStatus.find("ForwardShallow backward pairs served ") != std::string::npos)
				{
					out += "  [status] " + r.dejudderStatus + "\n";
					tel.statusCount = (std::max)(tel.statusCount, parseAfter(r.dejudderStatus, "ForwardShallow backward pairs served "));
				}
				else
					out += "  [status] (no ForwardShallow backward pairs served in dejudderStatus)\n";
				Logger::WriteMessage(out.c_str());
				return tel;
			};
			const ShallowTelemetry telA = logShallowTelemetry("A", none);
			const ShallowTelemetry telB = logShallowTelemetry("B", lowStarter);
			const ShallowTelemetry telC = logShallowTelemetry("C", normal);
			auto assertNoAddedQueueDepth = [](const RunResult& r, const wchar_t* leg) {
				Assert::IsTrue(r.Logged("Alpha queue policy: target_frames=2 target=2"),
					(std::wstring(leg) + L": queue policy keeps target_frames=2 target=2\n" + r.Tail()).c_str());
				bool prefillTarget2 = false;
				int summaryCount = 0;
				bool allSummaryDesired2 = true;
				for (const std::string& line : r.log)
				{
					if (line.find("Alpha queue startup prefill released:") != std::string::npos &&
						line.find("target=2") != std::string::npos)
						prefillTarget2 = true;
					if (line.find("Alpha queue depth summary:") != std::string::npos)
					{
						++summaryCount;
						if (line.find("desired=2 healthy=1..2") == std::string::npos)
							allSummaryDesired2 = false;
					}
				}
				Assert::IsTrue(prefillTarget2, (std::wstring(leg) + L": startup prefill stayed at target=2\n" + r.Tail()).c_str());
				Assert::IsTrue(summaryCount > 0, (std::wstring(leg) + L": queue depth summary was logged\n" + r.Tail()).c_str());
				Assert::IsTrue(allSummaryDesired2, (std::wstring(leg) + L": queue depth summary kept desired=2 healthy=1..2 (no added queue depth)\n" + r.Tail()).c_str());
				Assert::IsTrue(r.queueDepths.size() > 10 && Median(r.queueDepths) <= 2.0,
					(std::wstring(leg) + L": runtime median queue depth stayed <= 2.0 (median=" + std::to_wstring(Median(r.queueDepths)) + L")\n" + r.Tail()).c_str());
			};
			Assert::IsTrue(none.presented, (L"A: frames presented\n" + none.Tail()).c_str());
			bool debandWithoutVectors = false;
			for (const std::string& line : none.log)
				debandWithoutVectors = debandWithoutVectors || (line.find("Vector engine: ") != std::string::npos &&
					line.find("deband hold") != std::string::npos && line.find("without vectors") != std::string::npos);
			Assert::IsTrue(debandWithoutVectors, (L"A (CFA-2 ReuseOnly): reuse-only deband hold is named without vectors\n" + none.Tail()).c_str());
			Assert::AreEqual(0, CountLogged(none, "Motion engine: created"), (L"A (CFA-2 ReuseOnly): no engine created without a starter\n" + none.Tail()).c_str());
			Assert::AreEqual(0, MotionAheadDepthLines(none), (L"A (CFA-2 ReuseOnly): no look-ahead depth without a starter\n" + none.Tail()).c_str());
			Assert::IsFalse(none.Logged("Motion ahead: engaged"), (L"A (CFA-2 ReuseOnly): look-ahead does not engage without a starter\n" + none.Tail()).c_str());
			assertNoAddedQueueDepth(none, L"A");
			Assert::IsTrue(lowStarter.presented, (L"B: frames presented\n" + lowStarter.Tail()).c_str());
			Assert::IsTrue(MotionAheadDepthLines(lowStarter) > 0, (L"B (CFA-2 starter): games shallow queue with starter gets look-ahead depth\n" + lowStarter.Tail()).c_str());
			Assert::IsTrue(lowStarter.Logged("Motion ahead: engaged") && lowStarter.Logged("vector engine: shallow queue"),
				(L"B (CFA-2 starter): games queue with starter engages shallow look-ahead\n" + lowStarter.Tail()).c_str());
			Assert::IsTrue(VectorsDelivered(lowStarter), (L"B (CFA-2 starter): games shallow queue with starter delivers real vectors\n" + lowStarter.Tail()).c_str());
			const long long shallowB = (std::max)(telB.statusCount, telB.logCount);
			Assert::IsTrue(shallowB > 0,
				(L"B (CFA-2 starter): low-latency queue with starter runs ForwardShallow ServeStatistics substitution (count > 0)\n" + lowStarter.Tail()).c_str());
			assertNoAddedQueueDepth(lowStarter, L"B");
			Assert::IsTrue(normal.presented, (L"C: frames presented\n" + normal.Tail()).c_str());
			Assert::IsTrue(normal.Logged("Motion ahead: engaged"), (L"C: a Normal queue engages the look-ahead\n" + normal.Tail()).c_str());
			Assert::IsTrue(VectorsDelivered(normal), (L"C: Normal queue delivers vectors\n" + normal.Tail()).c_str());
			Assert::AreEqual(0LL, (std::max)(telC.statusCount, telC.logCount),
				(L"C: Normal queue must keep ForwardShallow backward pair counter at 0\n" + normal.Tail()).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(VectorEngineCompetitiveDepthZeroStaysMotionFree)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VectorEngineCompetitiveDepthZeroStaysMotionFree)
		{
			const HarnessScope harnessScope;
			// A competitive queue (target_frames 1) has no frame ahead and is motion-free (doc 91 C): the reuse-only debander hold
			// may not start the engine (owner 2026-11-10 (2)), so no engine is created, no look-ahead gets a depth, and the hold is
			// named as without vectors. WAIVER-C1-08 (coordinator 2026-11-11 15:36): the former expectations (backward pairs
			// delivered; "needs a frame ahead") are obsolete under those rules; the no-look-ahead check is kept.
			if (!RequireHardwareOrSkip("VectorEngineCompetitiveDepthZeroStaysMotionFree")) return;
			if (VectorTestSkip("VectorEngineCompetitiveDepthZeroStaysMotionFree")) return;
			g_harnessApplySnapshot = true;
			g_harnessQueueTarget = 1;   // the harness overrides the snapshot's target_frames after it applies
			const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 6.0, false,
				"deband_vp: on\nsource_resolution: auto\n[queue.Low_Latency]\nqueue_size: 4\ntarget_frames: 1\n");
			g_harnessApplySnapshot = false;
			g_harnessQueueTarget = 0;
			Logger::WriteMessage(VectorTestLines(r).c_str());
			Assert::IsTrue(r.presented, (L"frames presented\n" + r.Tail()).c_str());
			// The status lists the unserved consumers together: "Vector engine: ...; deband hold, ... without vectors (...)".
			bool named = false;
			for (const std::string& line : r.log)
				if (line.find("Vector engine: ") != std::string::npos && line.find("deband hold") != std::string::npos &&
					line.find("without vectors") != std::string::npos)
					named = true;
			Assert::IsTrue(named, (L"the status names the deband hold as without vectors\n" + r.Tail()).c_str());
			Assert::AreEqual(0, CountLogged(r, "Motion engine: created"), (L"competitive is motion-free: no engine\n" + r.Tail()).c_str());
			Assert::AreEqual(0, MotionAheadDepthLines(r), (L"no look-ahead depth at depth zero\n" + r.Tail()).c_str());
			Assert::IsFalse(r.Logged("Motion ahead: engaged"), (L"no look-ahead at depth zero\n" + r.Tail()).c_str());
		}

		// W2-C1 (C1-4, B9), batch B form (WAIVER-B1-ENGINE-04): reuse-only consumers on (deband hold, source monitor, detail pulse):
		// (1) optical_flow off, de-judder off: the ON engine runs the named matcher fallback (Degraded), no look-ahead depth;
		// (4) competitive low latency (target_frames 1, defaults otherwise): no matcher and no look-ahead depth (motion-free).
		// The CPU twin (every scenario, 600 frames, the counters): EngineAbsentPipelineTests.
		static int MotionAheadDepthLines(const RunResult& r)
		{
			int deep = 0;
			for (const std::string& line : r.log)
			{
				const size_t at = line.find("Motion ahead: configured");
				if (at == std::string::npos)
					continue;
				const size_t d = line.find(", depth ", at);
				if (d != std::string::npos && std::atoi(line.c_str() + d + 8) > 0)
					++deep;
			}
			return deep;
		}
		static int CountLogged(const RunResult& r, const char* text)
		{
			int n = 0;
			for (const std::string& line : r.log)
				if (line.find(text) != std::string::npos)
					++n;
			return n;
		}
		BEGIN_TEST_METHOD_ATTRIBUTE(EngineAbsentWithoutAStarterOnTheRenderer)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EngineAbsentWithoutAStarterOnTheRenderer)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("EngineAbsentWithoutAStarterOnTheRenderer")) return;
			// CFA-2 starter rule:
			//  0) Reuse-only consumers (deband_vp, source_resolution: auto, detail_pulse_stabilise) with temporal_dither: libplacebo
			//     and optical_flow: off abstain completely (ReuseOnly: no matcher created, no look-ahead depth).
			//  1) Same optical_flow: off WITH a CFA-2 starter (temporal_dither: auto -> SigmaDelta via VP_TEST_SHADER_DIR) runs the
			//     named matcher fallback (Degraded, matcher created, source monitor named without optical-flow pairs).
			//  2) Competitive low latency (target_frames: 1) stays motion-free (no matcher, no look-ahead depth).
			const std::string here = Here();
			const char* reuse = "deband_vp: on\nsource_resolution: auto\ndetail_pulse_stabilise: on\n";
			const RunResult flowOffReuseOnly = Run(VideoFrameEncoding::V210, "gpu", 5.0, false, std::string(reuse) +
				"temporal_dither: libplacebo\noptical_flow: off\ndejudder_strength: 0\ninterpolation: off\ninterpolation_fill_gaps: off\n");
			SetEnvironmentVariableA("VP_TEST_SHADER_DIR", here.substr(0, here.size() - 1).c_str());
			const RunResult flowOffStarter = Run(VideoFrameEncoding::V210, "gpu", 5.0, false, std::string(reuse) +
				"temporal_dither: auto\noptical_flow: off\ndejudder_strength: 0\ninterpolation: off\ninterpolation_fill_gaps: off\n");
			SetEnvironmentVariableA("VP_TEST_SHADER_DIR", nullptr);
			g_harnessApplySnapshot = true;
			g_harnessQueueTarget = 1;   // competitive: no frame ahead
			const RunResult competitive = Run(VideoFrameEncoding::V210, "gpu", 5.0, false, std::string(reuse) +
				"[queue.Low_Latency]\nqueue_size: 4\ntarget_frames: 1\n");
			g_harnessApplySnapshot = false;
			g_harnessQueueTarget = 0;
			const RunResult* runs[] = { &flowOffReuseOnly, &flowOffStarter, &competitive };
			const char* names[] = { "optical_flow off, reuse-only (CFA-2)", "optical_flow off, CFA-2 starter (SigmaDelta)", "competitive low latency" };
			for (int i = 0; i < 3; ++i)
			{
				const RunResult& r = *runs[i];
				Logger::WriteMessage(VectorTestLines(r).c_str());
				const int creates = CountLogged(r, "Motion engine: created");
				const int deep = MotionAheadDepthLines(r);
				char text[220];
				snprintf(text, sizeof(text), "C1-4 / CFA-2 (%s): Motion engine created %d, Motion ahead lines with depth > 0: %d\n",
					names[i], creates, deep);
				Logger::WriteMessage(text);
				Assert::IsTrue(r.presented, (L"presented\n" + r.Tail()).c_str());
				Assert::AreEqual(0, deep, HarnessWide(std::string("no look-ahead depth\n") + text).c_str());
				if (i == 0)
				{
					Assert::AreEqual(0, creates, HarnessWide(std::string("CFA-2 ReuseOnly: no matcher created without a starter\n") + text).c_str());
				}
				else if (i == 1)
				{
					Assert::IsTrue(r.Logged("Vector engine: on (forward; matcher fallback, no optical-flow pairs)"),
						(L"optical flow off with CFA-2 starter: the matcher fallback is named\n" + r.Tail()).c_str());
					bool monitorNamed = false;
					for (const std::string& line : r.log)
						monitorNamed = monitorNamed || (line.find("Vector engine: ") != std::string::npos &&
							line.find("source monitor") != std::string::npos &&
							line.find("without vectors (no optical-flow pairs") != std::string::npos);
					Assert::IsTrue(monitorNamed, (L"optical flow off with CFA-2 starter: the source monitor is named without pairs\n" + r.Tail()).c_str());
					Assert::IsTrue(creates >= 1, HarnessWide(std::string("optical flow off with CFA-2 starter: the matcher fallback creates the matcher\n") + text).c_str());
				}
				else
					Assert::AreEqual(0, creates, HarnessWide(std::string("competitive is motion-free: no matcher\n") + text).c_str());
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(VectorEngineOffIsTodaysPath)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VectorEngineOffIsTodaysPath)
		{
			const HarnessScope harnessScope;
			// vector_demand: off logs no "Vector engine:" line even with a consumer on, and its picture is
			// identical to a default run with no vector consumer active (the capture's raw hash).
			if (!RequireHardwareOrSkip("VectorEngineOffIsTodaysPath")) return;
			if (VectorTestSkip("VectorEngineOffIsTodaysPath")) return;
			const RunResult off = Run(VideoFrameEncoding::V210, "gpu", 4.0, false, "vector_demand: off\ndeband_vp: on\n");
			Logger::WriteMessage(VectorTestLines(off).c_str());
			Assert::IsTrue(off.presented, (L"frames presented\n" + off.Tail()).c_str());
			Assert::IsFalse(off.Logged("Vector engine:"), (L"vector_demand off: no Vector engine line\n" + off.Tail()).c_str());
			const int savedW = g_harnessWidth, savedH = g_harnessHeight;
			g_harnessWidth = 3840;
			g_harnessHeight = 2160;
			FramePlan plan;
			plan.captureAtSeconds = 2.5;
			plan.step = [](int) { return FrameStep{ true, 0, 0 }; };   // one still picture
			auto hashOf = [&](const char* extra, const wchar_t* name) {
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 3.5, false, std::string(extra) + "[vprenderer.Default]\ndithering: off\ndeband: off\n", false, &plan);
				Assert::IsFalse(r.captureMetadata.empty(), (std::wstring(name) + L": capture written\n" + r.Tail()).c_str());
				std::ifstream in(std::wstring(r.captureMetadata.begin(), r.captureMetadata.end()));
				std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
				const size_t k = text.find("\"raw_r10_sha256\": \"");
				Assert::IsTrue(k != std::string::npos, (std::wstring(name) + L": hash in the sidecar").c_str());
				return text.substr(k + 19, 64);
			};
			// No vector consumer in either run (the debander off): demand off and on are the same picture.
			const std::string demandOff = hashOf("vector_demand: off\ndeband_vp: off\ndetail_pulse_stabilise: off\nlow_bitrate_handling: off\n", L"vector_demand off");
			const std::string demandOn = hashOf("vector_demand: on\ndeband_vp: off\ndetail_pulse_stabilise: off\nlow_bitrate_handling: off\n", L"vector_demand on, no consumer");
			g_harnessWidth = savedW;
			g_harnessHeight = savedH;
			Assert::AreEqual(demandOff, demandOn, L"vector_demand off is pixel-identical to a default run with no vector consumer");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(VectorEngineSmoothMotionKeepsAnalysis)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VectorEngineSmoothMotionKeepsAnalysis)
		{
			const HarnessScope harnessScope;
			// With libplacebo's smooth motion as the motion engine VP's engine is off by exclusivity (batch B: VectorDemand::DecideForHost,
			// SmoothMotionExclusive): the source consumers and the output dither are named as without vectors (WAIVER-THSM-02; the
			// control, without smooth motion, serves the sigma-delta).
			if (!RequireHardwareOrSkip("VectorEngineSmoothMotionKeepsAnalysis")) return;
			if (VectorTestSkip("VectorEngineSmoothMotionKeepsAnalysis")) return;
			const FramePlan plan = RatePlan(HarnessMonitorHz() * 0.4);
			// The sigma-delta shader is found through VP_TEST_SHADER_DIR (as TemporalDitherChoiceControlsTheSigmaDelta does).
			const std::string here = Here();
			SetEnvironmentVariableA("VP_TEST_SHADER_DIR", here.substr(0, here.size() - 1).c_str());
			auto ditherLines = [](const RunResult& run) {
				std::string out;
				for (const std::string& line : run.log)
					if (line.find("ither") != std::string::npos || line.find("igma-delta") != std::string::npos ||
						line.find("custom hook") != std::string::npos || line.find("Vector engine:") != std::string::npos ||
						line.find("Vector engine: off") != std::string::npos)
						out += "  " + line.substr(0, 300) + "\n";
				return out;
			};
			// The sigma-delta takes the engine's vectors only where libplacebo has the set-texture call (the Beta
			// flavour, libplacebo 377); the default flavour (360) searches itself, so no vectors are asked of the
			// engine there and this test must run on the Beta renderer.
			_putenv_s("VP_TEST_HARNESS_BETA", "1");
			// Control: the same run without smooth motion. The sigma-delta must run in this harness and be
			// served (so the smooth-motion run's output-dither fallback means something).
			// T-TH-SM-01 (approved 2026-11-12 09:17): since W2-C1 the engine runs only for a STARTER (de-judder standing demand,
			// hiccup repair, camera fit); the sigma-delta is a reuse-only consumer, so without one the control's premise ("the
			// sigma-delta is served") cannot hold ("Vector engine: idle (no starter)"). The control gets the de-judder's standing
			// demand (dejudder_strength; this plan's source rate is cadence-eligible), which restores the premise. Rule 28: the
			// assertions are unchanged; the smooth-motion run below is unchanged (smooth motion is the engine there).
			const RunResult control = Run(VideoFrameEncoding::V210, "gpu", 6.0, false,
				"deband_vp: on\ntemporal_dither: sigma_delta\ndejudder_strength: 0.25\n", false, &plan);
			Logger::WriteMessage(("control (no smooth motion):\n" + ditherLines(control)).c_str());
			const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 6.0, false,
				"deband_vp: on\ntemporal_dither: sigma_delta\n[vprenderer.motion]\nmotion_engine: smooth_motion\nsmooth_motion: always\n", false, &plan);
			SetEnvironmentVariableA("VP_TEST_SHADER_DIR", nullptr);
			_putenv_s("VP_TEST_HARNESS_BETA", "");
			Logger::WriteMessage(("smooth motion:\n" + ditherLines(r) + VectorTestLines(r)).c_str());
			bool controlServed = false;
			for (const std::string& line : control.log)
				if (line.find("Vector engine: on") != std::string::npos && line.find("output dither") != std::string::npos &&
					line.find("output dither without vectors") == std::string::npos)
					controlServed = true;
			Assert::IsTrue(controlServed, (L"control: the sigma-delta ran and is served (check the Sigma-delta lines above)\n" + control.Tail()).c_str());
			Assert::IsTrue(r.presented, (L"frames presented\n" + r.Tail()).c_str());
			Assert::IsTrue(r.Logged("Motion engine: libplacebo smooth motion"), (L"smooth motion is the engine\n" + r.Tail()).c_str());
			// WAIVER-THSM-02 (coordinator 2026-11-12 18:42; owner 2026-11-12 18:47): under owner decision D (2026-11-11) and the
			// motion-engine exclusivity, libplacebo's smooth motion owns the output and VP's engine is off by that exclusivity (batch B), so the reuse-only
			// source consumers are NAMED as without vectors (a visible fallback), not served. The former assertion ("Vector engine: on
			// (forward)" - a source consumer is served) is replaced by that naming; the control and the dither assertion stay.
			bool sourceNamedWithout = false;
			for (const std::string& line : r.log)
				if (line.find("Vector engine: ") != std::string::npos && line.find("without vectors") != std::string::npos &&
					(line.find("source monitor") != std::string::npos || line.find("entrance segment") != std::string::npos) &&
					line.find("Vector engine: on (forward)") == std::string::npos)
					sourceNamedWithout = true;
			Assert::IsTrue(sourceNamedWithout, (L"the source consumers are named as without vectors under smooth motion (no starter)\n" + r.Tail()).c_str());
			Assert::IsTrue(r.Logged("output dither without vectors") || r.fallbacksStatus.find("output dither") != std::string::npos,
				(L"output dither is named as without vectors\n" + r.Tail() + HarnessWide(r.fallbacksStatus)).c_str());
		}

		// ---- PKG-INA2 (D:\codex\vp-handover\p3-audit\ina2-spec.md s6, red team): r210 full range, the source range
		// override row, in-flight raw RGB after a GPU-unpack failure. GPU (hardware, under the opt-p3 lock); all VP stages
		// that read the matcher luma or add temporal noise are off (Ina2Quiet), so two runs differ only by their upload.

		BEGIN_TEST_METHOD_ATTRIBUTE(Ina2R210FullRangeMatchesR10bThroughTheRenderer)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Ina2R210FullRangeMatchesR10bThroughTheRenderer)
		{
			// A3 (IN-A-02): the same RGB codes as r210 and as R10b, native_rgb_ingest on, source_range full. A full-range
			// 10-bit code means the same level in both formats, so the presented codes must match within 1 code.
			// RED on c9a7edae8: r210 is remapped to 16-bit limited and only relabelled full (black lifted, white ~2.2 % low).
			// Control 1: under auto the two differ (nominal 64-960 against 64-940), so the comparison sees a difference.
			// Control 2: r210 limited presents exactly r210 auto (no change).
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("Ina2R210FullRangeMatchesR10bThroughTheRenderer")) return;
			auto present = [&](VideoFrameEncoding e, const char* range) -> std::vector<int>
			{
				const std::string name = Ina2EncodingName(e) + " " + range;
				g_harnessDvFrames = { Ina2CodePicture(e) };
				const RunResult r = Ina2StillRun(e, std::string("native_rgb_ingest: on\nsource_range: ") + range + "\n" + Ina2Quiet());
				Assert::IsTrue(r.presented, HarnessWide(name + ": frames presented\n").c_str());
				Assert::IsTrue(r.Logged("Native RGB ingest: " + Ina2EncodingName(e) + " unpacked on the GPU"),
					(HarnessWide(name + ": the GPU unpack ran\n") + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("Native RGB ingest: the GPU unpack failed"), (HarnessWide(name + ": no fallback\n") + r.Tail()).c_str());
				int w = 0, h = 0;
				const std::vector<int> codes = LoadCaptureCodesExact(r.captureMetadata, w, h);
				Assert::IsFalse(codes.empty(), (HarnessWide(name + ": capture read\n") + r.Tail()).c_str());
				return codes;
			};
			const std::vector<int> r210Full = present(VideoFrameEncoding::R210, "full");
			const std::vector<int> r10bFull = present(VideoFrameEncoding::R10b, "full");
			const std::vector<int> r210Auto = present(VideoFrameEncoding::R210, "auto");
			const std::vector<int> r10bAuto = present(VideoFrameEncoding::R10b, "auto");
			const std::vector<int> r210Limited = present(VideoFrameEncoding::R210, "limited");
			// Non-trivial picture: the bands span black to white, so the output spans at least half a limited range.
			const auto span = std::minmax_element(r10bFull.begin(), r10bFull.end());
			Assert::IsTrue(*span.second - *span.first >= 438, L"the code picture reached the output (span < 438 codes)");
			const int autoDiff = Ina2MaxCodeDiff(r210Auto, r10bAuto);
			Logger::WriteMessage(("INA2 A3: auto r210 vs R10b max diff " + std::to_string(autoDiff) + "\n").c_str());
			Assert::IsTrue(autoDiff > 1, L"control 1: under auto r210 and R10b differ by more than the tolerance");
			Assert::AreEqual(0, Ina2MaxCodeDiff(r210Auto, r210Limited), L"control 2: r210 limited presents exactly r210 auto");
			const int fullDiff = Ina2MaxCodeDiff(r210Full, r10bFull);
			Logger::WriteMessage(("INA2 A3: full r210 vs R10b max diff " + std::to_string(fullDiff) + "\n").c_str());
			Assert::IsTrue(fullDiff >= 0 && fullDiff <= 1, HarnessWide("r210 full must present the R10b full codes within 1 code; max diff " +
				std::to_string(fullDiff)).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Ina2SourceRangeOverrideIsListedOnTheCpuRgbPath)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Ina2SourceRangeOverrideIsListedOnTheCpuRgbPath)
		{
			// B2 (IN-A-03): r210 with native_rgb_ingest off and source_range full / limited, and R12B with full: the
			// override is not applied on the CPU conversion, so "source range override" is listed (RED on c9a7edae8:
			// log-only). The picture is unchanged: full and limited present exactly the auto codes. Then the Original
			// pathway with the same settings lists nothing of it (no leak from the VP-V runs before it).
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("Ina2SourceRangeOverrideIsListedOnTheCpuRgbPath")) return;
			const std::string id = "source range override";
			auto run = [&](VideoFrameEncoding e, const std::string& settings, const std::string& name) -> RunResult
			{
				g_harnessDvFrames.clear();
				if (e == VideoFrameEncoding::R210) g_harnessDvFrames = { Ina2CodePicture(e) };
				RunResult r = Ina2StillRun(e, settings);
				Logger::WriteMessage(("INA2 B2 " + name + ": " + r.fallbacksStatus + "\n").c_str());
				Assert::IsTrue(r.presented, (HarnessWide(name + ": frames presented\n") + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("Native RGB ingest:"), (HarnessWide(name + ": the CPU conversion ran\n") + r.Tail()).c_str());
				Assert::IsFalse(CaptureHash(r).empty(), (HarnessWide(name + ": capture hash written\n") + r.Tail()).c_str());
				return r;
			};
			const std::string off = "native_rgb_ingest: off\n";
			const RunResult autoRun = run(VideoFrameEncoding::R210, off + "source_range: auto\n" + Ina2Quiet(), "r210 auto");
			Assert::IsTrue(autoRun.fallbacksStatus.find(id) == std::string::npos,
				HarnessWide("control: auto lists no override: " + autoRun.fallbacksStatus).c_str());
			for (const char* range : { "full", "limited" })
			{
				const std::string name = std::string("r210 ") + range;
				const RunResult r = run(VideoFrameEncoding::R210, off + "source_range: " + range + "\n" + Ina2Quiet(), name);
				Assert::IsTrue(r.fallbacksStatus.find(id) != std::string::npos, HarnessWide(name + ": listed: " + r.fallbacksStatus).c_str());
				Assert::IsTrue(r.fallbacksStatus.find(std::string("source_range ") + range + " is not applied") != std::string::npos,
					HarnessWide(name + ": the reason names the setting: " + r.fallbacksStatus).c_str());
				Assert::IsTrue(r.fallbacksStatus.find("turn native_rgb_ingest on") != std::string::npos,
					HarnessWide(name + ": the remedy: " + r.fallbacksStatus).c_str());
				Assert::AreEqual(CaptureHash(autoRun), CaptureHash(r), HarnessWide(name + ": no picture change against auto").c_str());
			}
			{
				const RunResult r = run(VideoFrameEncoding::R12B, off + "source_range: full\n" + Ina2Quiet(), "R12B full");
				Assert::IsTrue(r.fallbacksStatus.find(id) != std::string::npos && r.fallbacksStatus.find("R12B") != std::string::npos,
					HarnessWide("R12B full: listed with its format: " + r.fallbacksStatus).c_str());
			}
			{
				const RunResult r = run(VideoFrameEncoding::R210, off + "source_range: full\n" + Ina2Quiet() +
					"[vpv]\npipeline_original_pathway: on\n", "Original r210 full");
				Assert::IsTrue(r.fallbacksStatus.find(id) == std::string::npos,
					HarnessWide("Original pathway: no override row (and none leaked): " + r.fallbacksStatus).c_str());
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Ina2SourceRangeOverrideIsNotListedElsewhere)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Ina2SourceRangeOverrideIsNotListedElsewhere)
		{
			// B3 (IN-A-03 negative controls): no "source range override" for source_range auto, the GPU unpack with full
			// (honoured there), V210 and P010 with full, Bill's native BGRA upload with full, the Dolby Vision tunnel with
			// full, and the Original pathway. Each leg proves its route ran. Last, the positive on the same detector
			// (r210, ingest off, full) so this test can see the row at all (RED on c9a7edae8 at that last leg only).
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("Ina2SourceRangeOverrideIsNotListedElsewhere")) return;
			const std::string id = "source range override";
			std::string failures;
			auto leg = [&](VideoFrameEncoding e, const std::string& settings, const std::string& name, const std::string& mustLog)
			{
				const RunResult r = Run(e, "standard", 2.5, true, settings);
				Logger::WriteMessage(("INA2 B3 " + name + ": " + r.fallbacksStatus + "\n").c_str());
				if (!r.presented) failures += name + ": not presented; ";
				if (!mustLog.empty() && !r.Logged(mustLog)) failures += name + ": its route did not run (" + mustLog + "); ";
				if (r.fallbacksStatus.find(id) != std::string::npos) failures += name + ": listed: " + r.fallbacksStatus + "; ";
				return r;
			};
			g_harnessDvFrames = { Ina2CodePicture(VideoFrameEncoding::R210) };
			leg(VideoFrameEncoding::R210, "native_rgb_ingest: off\nsource_range: auto\n" + Ina2Quiet(), "r210 off auto", "");
			leg(VideoFrameEncoding::R210, "native_rgb_ingest: on\nsource_range: full\n" + Ina2Quiet(), "r210 on full",
				"Native RGB ingest: r210 unpacked on the GPU");
			leg(VideoFrameEncoding::R210, "native_rgb_ingest: off\nsource_range: full\n" + Ina2Quiet() + "[vpv]\npipeline_original_pathway: on\n",
				"Original r210 full", "");
			g_harnessDvFrames.clear();
			leg(VideoFrameEncoding::V210, "source_range: full\n" + Ina2Quiet(), "V210 full", "");
			leg(VideoFrameEncoding::P010, "source_range: full\n" + Ina2Quiet(), "P010 full", "");
			leg(VideoFrameEncoding::BGRA_8BIT, "native_rgb_ingest: off\nsource_range: full\n" + Ina2Quiet(), "BGRA off full (Bill's native)",
				"ingress=Native BGRA -> RGB");
			{
				// The Dolby Vision tunnel (the CPU unpack): r210 words that carry the tunnel, source_range full.
				Tests::DvSender::SenderPicture picture(false, g_harnessWidth, g_harnessHeight);
				for (size_t i = 0; i < picture.intensity.size(); ++i)
				{
					const size_t x = i % static_cast<size_t>(g_harnessWidth), y = i / static_cast<size_t>(g_harnessWidth);
					picture.intensity[i] = static_cast<uint16_t>(256 + (x * 3000) / static_cast<size_t>(g_harnessWidth) + (y & 63));
					picture.chroma[i] = static_cast<uint16_t>(2048 + ((x / 8 + y / 8) & 255) - 128);
					picture.Pack(i);
				}
				picture.Embed(Tests::DvSender::Packetize(Tests::DvSender::DmBody()));
				g_harnessDolbyVision = true;
				g_harnessDvFrames = { picture.input };
				leg(VideoFrameEncoding::R210, "dv_tunnel_gpu_unpack: off\nnative_rgb_ingest: off\nsource_range: full\n" + Ina2Quiet(),
					"DV tunnel full", "Dolby Vision RGB tunnel: CRC-validated");
				g_harnessDolbyVision = false;
				g_harnessDvFrames.clear();
			}
			Assert::IsTrue(failures.empty(), HarnessWide("negative controls: " + failures).c_str());
			// The detector itself: the same id is found where the row belongs.
			g_harnessDvFrames = { Ina2CodePicture(VideoFrameEncoding::R210) };
			const RunResult positive = Run(VideoFrameEncoding::R210, "standard", 2.5, true,
				"native_rgb_ingest: off\nsource_range: full\n" + Ina2Quiet());
			Assert::IsTrue(positive.presented && positive.fallbacksStatus.find(id) != std::string::npos,
				HarnessWide("positive on the same detector (r210, ingest off, full): " + positive.fallbacksStatus).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Ina2SourceRangeOverrideIsListedAfterTheGpuUnpackSessionFallback)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Ina2SourceRangeOverrideIsListedAfterTheGpuUnpackSessionFallback)
		{
			// B4 (IN-A-03 after a session fallback): VP_TEST_RGB_UNPACK_FAIL=1, r210, native_rgb_ingest on, full. Both
			// "native RGB GPU unpack" and "source range override" are listed, the latter with the GPU-failure suffix.
			// Control first, the same configuration without the hook: neither row (the override is honoured on the GPU).
			// RED on c9a7edae8 (no hook: no fallback) and on c9a7 + C0 (no row); GREEN with B and C.
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("Ina2SourceRangeOverrideIsListedAfterTheGpuUnpackSessionFallback")) return;
			const std::string settings = "native_rgb_ingest: on\nsource_range: full\n" + Ina2Quiet();
			g_harnessDvFrames = { Ina2CodePicture(VideoFrameEncoding::R210) };
			{
				const RunResult control = Run(VideoFrameEncoding::R210, "standard", 2.5, true, settings);
				Assert::IsTrue(control.presented && control.Logged("Native RGB ingest: r210 unpacked on the GPU"),
					(L"control: the GPU unpack ran\n" + control.Tail()).c_str());
				Assert::IsTrue(control.fallbacksStatus.find("source range override") == std::string::npos &&
					control.fallbacksStatus.find("native RGB GPU unpack") == std::string::npos,
					HarnessWide("control: nothing listed: " + control.fallbacksStatus).c_str());
			}
			const std::wstring one = L"1";
			SetHarnessEnvironment(L"VP_TEST_RGB_UNPACK_FAIL", &one);
			const RunResult r = Run(VideoFrameEncoding::R210, "standard", 2.5, true, settings);
			SetHarnessEnvironment(L"VP_TEST_RGB_UNPACK_FAIL", nullptr);
			Logger::WriteMessage(("INA2 B4: " + r.fallbacksStatus + "\n").c_str());
			Assert::IsTrue(r.presented, (L"frames presented\n" + r.Tail()).c_str());
			Assert::IsTrue(r.Logged("Native RGB ingest: the GPU unpack failed"), (L"the forced failure ran\n" + r.Tail()).c_str());
			Assert::IsTrue(r.fallbacksStatus.find("native RGB GPU unpack") != std::string::npos,
				HarnessWide("the session fallback is listed: " + r.fallbacksStatus).c_str());
			Assert::IsTrue(r.fallbacksStatus.find("source range override") != std::string::npos,
				HarnessWide("the override row is listed: " + r.fallbacksStatus).c_str());
			Assert::IsTrue(r.fallbacksStatus.find("the GPU unpack failed this session") != std::string::npos,
				HarnessWide("the row says why: " + r.fallbacksStatus).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Ina2InFlightRgbFramesAreConvertedAfterAForcedUnpackFailure)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Ina2InFlightRgbFramesAreConvertedAfterAForcedUnpackFailure)
		{
			// C1 / C2 / C3 (IN-A-04): VP_TEST_RGB_UNPACK_FAIL=1 with native_rgb_ingest on. The frames already queued as
			// raw RGB when the GPU unpack fails are converted (r210: the CPU formatter; BGRA: Bill's native upload), not
			// dropped: zero "aborting frame upload" lines, the session row engaged, and the presented picture equals the
			// native_rgb_ingest off run exactly. C3: without the variable the GPU route runs (a different ingress than
			// the CPU route, no failure). RED on c9a7edae8 (no hook) and on c9a7 + C0 (aborts); GREEN with C.
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("Ina2InFlightRgbFramesAreConvertedAfterAForcedUnpackFailure")) return;
			const std::string abortLine = "VP-V native RGB raw GPU unpack failed; aborting frame upload";
			const std::wstring one = L"1";
			for (const VideoFrameEncoding e : { VideoFrameEncoding::R210, VideoFrameEncoding::BGRA_8BIT })
			{
				const std::string name = Ina2EncodingName(e);
				g_harnessDvFrames = { Ina2CodePicture(e) };
				SetHarnessEnvironment(L"VP_TEST_RGB_UNPACK_FAIL", nullptr);
				const RunResult control = Ina2StillRun(e, "native_rgb_ingest: off\n" + Ina2Quiet());
				const RunResult gpu = Ina2StillRun(e, "native_rgb_ingest: on\n" + Ina2Quiet());
				SetHarnessEnvironment(L"VP_TEST_RGB_UNPACK_FAIL", &one);
				const RunResult forced = Ina2StillRun(e, "native_rgb_ingest: on\n" + Ina2Quiet());
				SetHarnessEnvironment(L"VP_TEST_RGB_UNPACK_FAIL", nullptr);
				const std::string controlIngress = Ina2SidecarField(control, "ingress");
				const std::string gpuIngress = Ina2SidecarField(gpu, "ingress"), forcedIngress = Ina2SidecarField(forced, "ingress");
				Logger::WriteMessage(("INA2 C " + name + ": aborts " + std::to_string(Ina2CountLogged(forced, abortLine)) + ", ingress off '" +
					controlIngress + "' gpu '" + gpuIngress + "' forced '" + forcedIngress + "'; " + forced.fallbacksStatus + "\n").c_str());
				// The control (CPU / Bill's route) and C3 (the GPU route, no variable).
				Assert::IsTrue(control.presented && !control.Logged("Native RGB ingest:"), HarnessWide(name + " off: the CPU / native route").c_str());
				Assert::IsTrue(gpu.presented && gpu.Logged("Native RGB ingest: " + name + " unpacked on the GPU"),
					(HarnessWide(name + " C3: the GPU route ran\n") + gpu.Tail()).c_str());
				Assert::IsFalse(gpu.Logged("Native RGB ingest: the GPU unpack failed"), HarnessWide(name + " C3: no failure").c_str());
				Assert::IsTrue(!gpuIngress.empty() && !controlIngress.empty() && gpuIngress != controlIngress,
					HarnessWide(name + " C3: the GPU route's ingress is not the CPU route's").c_str());
				// The forced failure.
				Assert::IsTrue(forced.presented, (HarnessWide(name + " forced: frames presented\n") + forced.Tail()).c_str());
				Assert::IsTrue(forced.Logged("Native RGB ingest: the GPU unpack failed"),
					(HarnessWide(name + " forced: the hook made the unpack fail\n") + forced.Tail()).c_str());
				Assert::IsTrue(forced.fallbacksStatus.find("native RGB GPU unpack") != std::string::npos,
					HarnessWide(name + " forced: the session row: " + forced.fallbacksStatus).c_str());
				Assert::AreEqual(0, Ina2CountLogged(forced, abortLine),
					(HarnessWide(name + " forced: in-flight raw frames converted, none aborted\n") + forced.Tail()).c_str());
				Assert::AreEqual(0, Ina2CountLogged(control, abortLine), HarnessWide(name + " off: no aborts").c_str());
				Assert::AreEqual(controlIngress, forcedIngress, HarnessWide(name + " forced: the session route is the off route").c_str());
				int cw = 0, ch = 0, fw = 0, fh = 0;
				const std::vector<int> want = LoadCaptureCodesExact(control.captureMetadata, cw, ch);
				const std::vector<int> got = LoadCaptureCodesExact(forced.captureMetadata, fw, fh);
				Assert::IsFalse(want.empty() || got.empty(), HarnessWide(name + ": both captures read").c_str());
				Assert::AreEqual(0, Ina2MaxCodeDiff(want, got), HarnessWide(name + " forced: the picture equals the off run's").c_str());
			}
		}

		// ---- X5 = B-FC2 reopened (red team): a failed CPU conversion of an in-flight native RGB frame after the GPU unpack
		// session fallback is listed under its own id "native RGB CPU conversion", released by the next good conversion, and
		// never overwrites the GPU session row "native RGB GPU unpack".

		BEGIN_TEST_METHOD_ATTRIBUTE(X5RgbCpuConversionFailureIsListedThenReleasedAndKeepsTheGpuRow)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(X5RgbCpuConversionFailureIsListedThenReleasedAndKeepsTheGpuRow)
		{
			// The INA2 C1-C3 setup: r210 still picture, native_rgb_ingest on, VP_TEST_RGB_UNPACK_FAIL=1. The first draw's GPU
			// unpack fails (FinishSession engages the session row), new frames take Bill's CPU route (ChooseRoute sees
			// rgbGpuFailed), and every frame already converted as raw RGB, the failing one included, reaches
			// ImplState::UnpackRgbOnCpu through RgbCpuFallbackUpload. Those frames were all converted before the first draw,
			// so their count K is the largest "Capture raw route: up to K capture buffers held" logged before the GPU failure
			// line (nothing is released before the first draw). The seam fails the first N calls that reach the formatter;
			// N = 1 (the smallest the contract allows) leaves K - 1 later calls to succeed, so K >= 2 is a precondition.
			// For VP_TEST_RGB_CPU_FAIL=throw:1 and =false:1: a "Fallbacks engaged: " line names "native RGB CPU conversion (";
			// a later heading of the same registry (it still names the GPU row) no longer does, nor does the final status;
			// every heading naming the GPU row carries the control's session reason; exactly N frames are aborted.
			// Negative control (run first): the same run without VP_TEST_RGB_CPU_FAIL never names the CPU-conversion row.
			// RED at e439a276e: the seam is absent, so the variable is inert and no "native RGB CPU conversion" row is ever
			// engaged (the throw exit only logs, the false exit is silent). The c5c045cf0 variant (no seam either) engaged the
			// GPU id from the catch, which the session-reason check below rejects.
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("X5RgbCpuConversionFailureIsListedThenReleasedAndKeepsTheGpuRow")) return;
			const std::string cpuId = "native RGB CPU conversion", gpuId = "native RGB GPU unpack";
			const std::string heading = "Fallbacks engaged: ", gpuFailed = "Native RGB ingest: the GPU unpack failed";
			const std::string abortLine = "VP-V native RGB raw GPU unpack failed; aborting frame upload";
			const std::string settings = "native_rgb_ingest: on\n" + Ina2Quiet();
			const std::wstring one = L"1";
			const int failures = 1;
			g_harnessDvFrames = { Ina2CodePicture(VideoFrameEncoding::R210) };

			SetHarnessEnvironment(L"VP_TEST_RGB_CPU_FAIL", nullptr);
			SetHarnessEnvironment(L"VP_TEST_RGB_UNPACK_FAIL", &one);
			const RunResult control = Ina2StillRun(VideoFrameEncoding::R210, settings);
			SetHarnessEnvironment(L"VP_TEST_RGB_UNPACK_FAIL", nullptr);
			const int inFlight = X5RawFramesHeldBefore(control, gpuFailed);
			const std::string sessionReason = X5ReasonOf(control.fallbacksStatus, gpuId);
			Logger::WriteMessage(("X5 control: K " + std::to_string(inFlight) + "; " + control.fallbacksStatus + "\n").c_str());
			Assert::IsTrue(control.presented && control.Logged(gpuFailed), (L"control: the forced GPU failure ran\n" + control.Tail()).c_str());
			Assert::IsFalse(control.Logged(cpuId), (L"control: the CPU-conversion row never appears\n" + control.Tail()).c_str());
			Assert::IsTrue(control.fallbacksStatus.find(cpuId) == std::string::npos,
				HarnessWide("control: not in the final status: " + control.fallbacksStatus).c_str());
			Assert::AreEqual(0, Ina2CountLogged(control, abortLine), (L"control: no frame aborted\n" + control.Tail()).c_str());
			Assert::IsFalse(sessionReason.empty(), HarnessWide("control: the GPU session row: " + control.fallbacksStatus).c_str());
			Assert::IsTrue(inFlight >= failures + 1, HarnessWide("precondition: K = " + std::to_string(inFlight) +
				" raw frames reach the CPU conversion; N + 1 = " + std::to_string(failures + 1) + " are needed").c_str());

			for (const std::string mode : { "throw", "false" })
			{
				const std::string spec = mode + ":" + std::to_string(failures);
				const std::wstring value(spec.begin(), spec.end());
				SetHarnessEnvironment(L"VP_TEST_RGB_UNPACK_FAIL", &one);
				SetHarnessEnvironment(L"VP_TEST_RGB_CPU_FAIL", &value);
				const RunResult r = Ina2StillRun(VideoFrameEncoding::R210, settings);
				SetHarnessEnvironment(L"VP_TEST_RGB_CPU_FAIL", nullptr);
				SetHarnessEnvironment(L"VP_TEST_RGB_UNPACK_FAIL", nullptr);
				const std::string name = "X5 " + spec;
				Logger::WriteMessage((name + ": aborts " + std::to_string(Ina2CountLogged(r, abortLine)) + "; " + r.fallbacksStatus + "\n").c_str());
				Assert::IsTrue(r.presented && r.Logged(gpuFailed), (HarnessWide(name + ": the forced GPU failure ran\n") + r.Tail()).c_str());
				size_t engaged = r.log.size();
				for (size_t i = 0; i < r.log.size(); ++i)
				{
					if (r.log[i].find(heading) == std::string::npos || r.log[i].find(cpuId + " (") == std::string::npos)
						continue;
					engaged = i;
					break;
				}
				Assert::IsTrue(engaged < r.log.size(), (HarnessWide(name + ": a heading names " + cpuId + " (\n") + r.Tail()).c_str());
				bool released = false;
				for (size_t i = engaged + 1; i < r.log.size(); ++i)
				{
					const std::string& line = r.log[i];
					const bool sameRegistry = line.find(heading) != std::string::npos && line.find(gpuId + " (") != std::string::npos;
					released = released || (sameRegistry && line.find(cpuId) == std::string::npos);
				}
				Assert::IsTrue(released, (HarnessWide(name + ": a later heading no longer names the row\n") + r.Tail()).c_str());
				Assert::IsTrue(r.fallbacksStatus.find(cpuId) == std::string::npos,
					HarnessWide(name + ": released in the final status: " + r.fallbacksStatus).c_str());
				for (const std::string& line : r.log)
				{
					if (line.find(heading) == std::string::npos || line.find(gpuId + " (") == std::string::npos)
						continue;
					Assert::AreEqual(sessionReason, X5ReasonOf(line, gpuId), HarnessWide(name + ": the GPU row keeps its reason: " + line).c_str());
				}
				Assert::AreEqual(sessionReason, X5ReasonOf(r.fallbacksStatus, gpuId),
					HarnessWide(name + ": the final GPU row: " + r.fallbacksStatus).c_str());
				Assert::AreEqual(failures, Ina2CountLogged(r, abortLine), (HarnessWide(name + ": only the forced frames dropped\n") + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("could not be unpacked on the GPU or the CPU"), HarnessWide(name + ": no unrecoverable picture").c_str());
			}
		}

		// ---- X1 / A-1 (red team): Bill's SourceUploadBatch::Restore hands VP-V's GPU-unpacked RGB texture to a repeated
		// temporal output; that output must still be described by the kernel's repr (GpuRgbUnpack::Repr), not Bill's.

		BEGIN_TEST_METHOD_ATTRIBUTE(A1RepeatedTemporalOutputKeepsTheKernelRgbRepr)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(A1RepeatedTemporalOutputKeepsTheKernelRgbRepr)
		{
			// libplacebo smooth motion with the source at 0.4 x the display rate (2.5 outputs per source frame; 24p into 60 Hz
			// on a 60 Hz panel): Bill's output loop draws each source frame more than once, and every draw after the first is a
			// repeatedTemporalOutput whose planes SourceUploadBatch::Restore brings back (TryUploadRawOrDv is not called).
			// A capture is asked for at every draw of a 1 s window, so draws of both kinds are captured; each sidecar records the
			// repr of that draw's own source image (CaptureRenderedOutput's sourceImage = RenderLocked's image).
			// RED at 7f7640ac0: FinishUploadedImageRepr re-applies the kernel repr only when this draw uploaded
			// (drawUploadAttempted && drawUploadedRgbRaw, both reset for every draw in AnalyzeScene), so a restored draw keeps
			// Bill's lines for nativeRgbUpload (sample and colour depth 10, shift 0, levels from the default AlphaNativeRgbLayout =
			// FULL). r210: the kernel wrote 16-bit limited (depth 16/16, shift 0, LIMITED); R12B: 12 bits in 16 (shift 4).
			// Negative control: native_rgb_ingest off (Bill's CPU formatter, two planes, repr rebuilt every draw from the
			// formatter contract): the restored draws report the same repr as the uploaded ones, at the tip too.
			// The presented codes of all captures of the still picture agree within 1 code (frame mixing of identical frames
			// differs only by float rounding). Bill's temporal history keeps the first draw's frame, so this part holds at the
			// tip as well: it guards the fix (the repeat must not present differently), the repr check is what is red.
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("A1RepeatedTemporalOutputKeepsTheKernelRgbRepr")) return;
			for (const VideoFrameEncoding e : { VideoFrameEncoding::R210, VideoFrameEncoding::R12B })
			{
				const std::string name = e == VideoFrameEncoding::R210 ? "r210" : "R12B";
				// r210: the INA2 code picture (limited-range codes, below black and above white too); R12B: the harness picture.
				g_harnessDvFrames.clear();
				if (e == VideoFrameEncoding::R210)
					g_harnessDvFrames = { Ina2CodePicture(e) };
				const A1RepeatRun control = A1RunRepeats(e, "native_rgb_ingest: off\n", name + " ingest off (control)");
				A1AssertRepeatsSampled(control);
				Assert::IsFalse(control.r.Logged("Native RGB ingest: " + name + " unpacked on the GPU"),
					HarnessWide(control.name + ": the CPU route ran").c_str());
				for (const A1Capture& c : control.captures)
				{
					Assert::IsTrue(A1SameRepr(c, control.captures.front()), HarnessWide(control.name + ": every output reports one repr; " +
						A1Describe(c) + " vs " + A1Describe(control.captures.front())).c_str());
				}
				const A1RepeatRun gpu = A1RunRepeats(e, "native_rgb_ingest: on\n", name + " ingest on");
				A1AssertRepeatsSampled(gpu);
				Assert::IsTrue(gpu.r.Logged("Native RGB ingest: " + name + " unpacked on the GPU"),
					(HarnessWide(gpu.name + ": the GPU unpack ran\n") + gpu.r.Tail()).c_str());
				Assert::IsFalse(gpu.r.Logged("Native RGB ingest: the GPU unpack failed"), HarnessWide(gpu.name + ": no fallback").c_str());
				// The expected repr: what SetKernelRgbRepr writes for the kernel's rgba16 texture under source_range auto.
				const GpuRgbUnpack::TextureRepr kernel = GpuRgbUnpack::Repr(e, GpuRgbUnpack::RangeOverride::Auto);
				A1Capture want;
				want.sampleDepth = 16;
				want.colorDepth = kernel.colorDepth;
				want.bitShift = kernel.bitShift;
				want.levels = kernel.full ? "full" : "limited";
				size_t wrong = 0;
				std::string firstWrong;
				for (const A1Capture& c : gpu.captures)
				{
					if (A1SameRepr(c, want))
						continue;
					if (wrong++ == 0)
						firstWrong = A1Describe(c);
				}
				Logger::WriteMessage(("X1 " + gpu.name + ": " + std::to_string(wrong) + " of " + std::to_string(gpu.captures.size()) +
					" captures without the kernel repr (" + A1Describe(want) + ")" + (wrong ? "; first: " + firstWrong : "") + "\n").c_str());
				Assert::IsTrue(wrong == 0, HarnessWide(gpu.name + ": every output, restored repeats included, carries the kernel repr " +
					A1Describe(want) + "; first wrong: " + firstWrong).c_str());
				int w0 = 0, h0 = 0;
				const std::vector<int> first = LoadCaptureCodesExact(gpu.captures.front().json, w0, h0);
				Assert::IsFalse(first.empty(), HarnessWide(gpu.name + ": first capture read").c_str());
				for (const A1Capture& c : gpu.captures)
				{
					int w = 0, h = 0;
					const int diff = Ina2MaxCodeDiff(first, LoadCaptureCodesExact(c.json, w, h));
					Assert::IsTrue(diff >= 0 && diff <= 1, HarnessWide(gpu.name + ": a repeated output presents the first output's codes within 1; " +
						A1Describe(c) + " max diff " + std::to_string(diff)).c_str());
				}
			}
		}

		// ---- Patch 2 Shard B coverage-gap GPU harness gates (GAP-04, GAP-07, GAP-20, GAP-21, GAP-22, GAP-23) ----

		BEGIN_TEST_METHOD_ATTRIBUTE(InInstancePathwayRoundTripRestoresBillStateOnOriginalAndReengagesVpv)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(InInstancePathwayRoundTripRestoresBillStateOnOriginalAndReengagesVpv)
		{
			// GAP-04: live in-instance VP-V -> Original -> VP-V round-trip on a SINGLE IVideoRenderer*
			// without destroying or recreating the renderer between pathway switches.
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("InInstancePathwayRoundTripRestoresBillStateOnOriginalAndReengagesVpv")) return;

			const std::string folder = Here();
			const std::string originalBaselineExtra =
				std::string(kStillPictureSettings) +
				"temporal_dither: off\n"
				"[vpv]\npipeline_original_pathway: on\n";
			FramePlan baselinePlan;
			baselinePlan.captureAtSeconds = 2.0;
			baselinePlan.retryRefusedCapture = true;
			baselinePlan.step = [](int) { return FrameStep{ true, 0, 0 }; };
			const RunResult originalRef = Run(VideoFrameEncoding::V210, "gpu", 3.5, false, originalBaselineExtra, false, &baselinePlan);
			Assert::IsTrue(originalRef.created && originalRef.presented,
				(L"GAP-04 baseline: standalone Original run must present\n" + originalRef.Tail()).c_str());
			Assert::IsFalse(originalRef.captureMetadata.empty(),
				(L"GAP-04 baseline: standalone Original capture missing\n" + originalRef.Tail()).c_str());
			int refW = 0, refH = 0;
			const std::vector<int> refCodes = LoadCaptureCodesExact(originalRef.captureMetadata, refW, refH);
			Assert::IsFalse(refCodes.empty(), L"GAP-04 baseline: failed to load Original reference capture codes");

			// Stage NLS.glsl beside the test host if present so VP-V phases exercise NLS + deband_vp + saturation + chroma override.
			struct LocalExeNlsGuard
			{
				std::wstring dir, dst;
				std::string backup;
				bool hadBackup = false, createdDir = false, staged = false;
				explicit LocalExeNlsGuard(const std::string& baseFolder)
				{
					const std::string src = SettingsTestSupport::ResolveBesideOrParent(baseFolder, "shaders\\NLS.glsl");
					std::ifstream in(src, std::ios::binary | std::ios::ate);
					if (!in.is_open()) return;
					const std::streamoff len = in.tellg();
					if (len <= 0) return;
					std::string bytes(static_cast<size_t>(len), '\0');
					in.seekg(0, std::ios::beg);
					if (!in.read(&bytes[0], len)) return;
					wchar_t exeBuf[MAX_PATH] = {};
					const DWORD exeLen = GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
					if (exeLen == 0 || exeLen >= MAX_PATH) return;
					const std::wstring exe(exeBuf, exeLen);
					const size_t sl = exe.find_last_of(L"\\/");
					if (sl == std::wstring::npos) return;
					dir = exe.substr(0, sl) + L"\\shaders";
					dst = dir + L"\\NLS.glsl";
					if (GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES)
					{
						createdDir = CreateDirectoryW(dir.c_str(), nullptr) != FALSE;
						if (!createdDir)
							Logger::WriteMessage(("LocalExeNlsGuard: CreateDirectoryW failed err=" + std::to_string(GetLastError()) + "\n").c_str());
					}
					if (GetFileAttributesW(dst.c_str()) != INVALID_FILE_ATTRIBUTES)
					{
						std::ifstream ex(dst, std::ios::binary | std::ios::ate);
						if (!ex.is_open()) return;
						const std::streamoff el = ex.tellg();
						if (el < 0) return;
						backup.resize(static_cast<size_t>(el));
						ex.seekg(0, std::ios::beg);
						if (el > 0 && !ex.read(&backup[0], el)) return;
						hadBackup = true;
						if (backup == bytes) return;
					}
					std::ofstream out(dst, std::ios::binary | std::ios::trunc);
					if (out.is_open() && out.write(bytes.data(), bytes.size()).good()) staged = true;
				}
				~LocalExeNlsGuard() noexcept
				{
					if (!staged) return;
					if (hadBackup)
					{
						std::ofstream out(dst, std::ios::binary | std::ios::trunc);
						if (out.is_open() && !backup.empty()) out.write(backup.data(), backup.size());
					}
					else
					{
						DeleteFileW(dst.c_str());
						if (createdDir) RemoveDirectoryW(dir.c_str());
					}
				}
			} stagedNls(folder);

			{
				const std::string cache = folder + "vp-harness-shader-cache";
				CreateDirectoryA(cache.c_str(), nullptr);
				CreateDirectoryA((cache + "\\vprenderer").c_str(), nullptr);
				CreateDirectoryA((cache + "\\vprenderer-beta").c_str(), nullptr);
				const std::wstring wCache(cache.begin(), cache.end());
				SetHarnessEnvironment(L"VP_TEST_SHADER_CACHE_DIR", &wCache);
			}
			{
				const std::string shadersDir = SettingsTestSupport::ResolveBesideOrParent(folder, "shaders");
				const size_t slash = shadersDir.find_last_of("\\/");
				const std::string dir = (slash != std::string::npos) ? shadersDir.substr(0, slash) : folder;
				const std::wstring wDir(dir.begin(), dir.end());
				SetHarnessEnvironment(L"VP_TEST_SHADER_DIR", &wDir);
			}

			const std::string vpvCfgText =
				"[general]\npersist_profile_selection: false\n"
				"[vprenderer.input.low_latency]\nwhen: $source_rate > 0\ncapture_path: gpu\n"
				"[vprenderer.Default]\ndithering: off\ndeband: off\ntemporal_dither: off\nchroma_upscaler: ewa_lanczos\ndeband_vp: on\nsaturation: -60\n"
				"[vprenderer.viewport]\nscreen_aspect: 2.35:1\n"
				"[shader.nls]\nlabel: Off\n"
				"[shader.nls.standard]\nshader_type: nls\nlabel: Nonlinear Stretch\nstage: pre_resize\norder: 10\nglsl_file: NLS.glsl\nquality: high\n"
				"geometry: classic\nstrength: 1.0\ncurve: 2.0\ntolerance_percent: 5\nmax_stretch_ratio: 1.4\naspect_direction: narrower_only\n"
				"vprenderer_max_crop_percent: 0\nvprenderer_crop_preference: preserve_image\n"
				"[vpv]\npipeline_original_pathway: off\n";
			const std::string origCfgText =
				"[general]\npersist_profile_selection: false\n"
				"[vprenderer.input.low_latency]\nwhen: $source_rate > 0\ncapture_path: gpu\n"
				"[vprenderer.Default]\ndithering: off\ndeband: off\ntemporal_dither: off\ndeband_vp: on\nsaturation: -60\n"
				"[vpv]\npipeline_original_pathway: on\n";
			const std::string reengageVpvCfgText = vpvCfgText;

			{
				std::lock_guard<std::mutex> guard(g_logMutex);
				g_log.clear();
			}

			const bool betaFlavour = EnvIs("VP_TEST_HARNESS_BETA", "1");
			const std::string dllPath = SettingsTestSupport::ResolveBesideOrParent(
				folder, betaFlavour ? "vprenderer-beta\\VideoProcessorVPRendererBeta.dll" : "vprenderer\\VideoProcessorVPRenderer.dll");

			// Declare state, ring, and buffers STRICTLY ABOVE RunResources so LIFO stack unwinding on any
			// throwing assertion always stops and destroys the renderer inside ~RunResources() BEFORE freeing ring/buffers.
			VideoStateComPtr state = new VideoState();
			state->valid = true;
			state->displayMode = std::make_shared<DisplayMode>(g_harnessWidth, g_harnessHeight, false, 60000, 1001);
			state->videoFrameEncoding = VideoFrameEncoding::V210;
			state->colorspace = ColorSpace::REC_709;
			state->eotf = EOTF::SDR;

			const size_t rowBytes = static_cast<size_t>(state->BytesPerRow());
			const size_t ringCount = 24;
			std::vector<std::vector<BYTE>> ring(ringCount, std::vector<BYTE>(static_cast<size_t>(state->BytesPerFrame())));
			std::vector<SourceBuffer> buffers(ringCount);
			for (size_t i = 0; i < ringCount; ++i)
				FillV210(ring[i], g_harnessWidth, g_harnessHeight, rowBytes, 0);

			SettingsTestSupport::ScopedSplitConfigDir initialCfg("vp-gap04-init", vpvCfgText);
			Callback callback;
			Clock clock;
			RunResources resources;

			HMODULE dll = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			resources.SetModule(dll);
			Assert::IsNotNull(dll, L"GAP-04: failed to load renderer DLL");
			using Create = IVideoRenderer* (__cdecl*)(IRendererCallback*, uint32_t, HWND, ITimingClock*, bool, size_t,
				VideoConversionOverride, const char*, VideoProcessorLibplaceboLogSink);
			using Destroy = void(__cdecl*)(IVideoRenderer*);
			const auto create = reinterpret_cast<Create>(GetProcAddress(dll, "VideoProcessorLibplaceboCreateRenderer"));
			const auto destroy = reinterpret_cast<Destroy>(GetProcAddress(dll, "VideoProcessorLibplaceboDestroyRenderer"));
			Assert::IsTrue(create && destroy, L"GAP-04: renderer factory exports missing");
			std::string attachReason;
			const bool attached = Vpv::PluginGuard::Check(dll, attachReason) && Vpv::PluginGuard::Attach(dll, attachReason);
			Assert::IsTrue(attached, HarnessWide("GAP-04: PluginGuard attach failed: " + attachReason).c_str());

			WNDCLASSA wc{};
			wc.lpfnWndProc = DefWindowProcA;
			wc.hInstance = GetModuleHandleA(nullptr);
			wc.lpszClassName = "VpCaptureHarness";
			RegisterClassA(&wc);
			const int screenW = GetSystemMetrics(SM_CXSCREEN), screenH = GetSystemMetrics(SM_CYSCREEN);
			const int winW = g_harnessWindowWidth, winH = g_harnessWindowHeight;
			HWND hwnd = CreateWindowExA(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TRANSPARENT,
				wc.lpszClassName, "VP GAP-04 round-trip", WS_POPUP,
				(std::max)(0, screenW - winW), (std::max)(0, screenH - winH),
				winW, winH, nullptr, nullptr, wc.hInstance, nullptr);
			resources.SetWindow(hwnd);
			Assert::IsNotNull(hwnd, L"GAP-04: CreateWindowExA failed");
			ShowWindow(hwnd, SW_SHOWNOACTIVATE);

			IVideoRenderer* renderer = create(&callback, 1, hwnd, &clock, true, g_harnessQueueCapacity,
				VideoConversionOverride::VIDEOCONVERSION_NONE, initialCfg.hostPath.c_str(), &CaptureLog);
			resources.SetRenderer(renderer, destroy);
			Assert::IsNotNull(renderer, L"GAP-04: renderer creation failed");

			renderer->OnVideoState(state);

			auto applyLiveConfig = [&](const std::string& tag, const std::string& cfgText, bool expectRestart)
			{
				SettingsTestSupport::WriteSplitConfigFiles(initialCfg.hostPath, cfgText);
				struct LatchReset
				{
					LatchReset() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
					~LatchReset() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
				} unlatched;
				ConfigFile profileConfig;
				UnifiedProfileRuntime::Runtime runtime;
				std::string err;
				Assert::IsTrue(profileConfig.Load(initialCfg.hostPath, ConfigFile::ReadPolicy::Fresh),
					HarnessWide("GAP-04 " + tag + ": ConfigFile::Load failed").c_str());
				Assert::IsTrue(runtime.Initialize(profileConfig, {}, err),
					HarnessWide("GAP-04 " + tag + ": runtime.Initialize failed: " + err).c_str());
				const auto snapshot = runtime.GetSnapshot();
				Assert::IsTrue(snapshot != nullptr, HarnessWide("GAP-04 " + tag + ": snapshot null").c_str());
				CString activeState;
				bool restart = false, live = false;
				renderer->ApplyApplicationState(*snapshot, activeState, restart, live);
				if (expectRestart)
				{
					Assert::IsTrue(restart,
						HarnessWide("GAP-04 " + tag + ": pathway flip must request restart").c_str());
					// Honor restart strictly in-instance on the exact same IVideoRenderer* (zero destroy/recreate).
					renderer->Stop();
					renderer->Build();
					renderer->SetRenderLoadDisplayRefreshRate(ExactMonitorHz());
					renderer->SetQueueFramePolicy(2, 3, true);
					renderer->Start();
				}
			};

			applyLiveConfig("vp-gap04-p1", vpvCfgText, false);
			renderer->Build();
			renderer->SetRenderLoadDisplayRefreshRate(ExactMonitorHz());
			{
				CString activeShaders;
				bool shaderRestart = false;
				renderer->SelectShaderProfiles({ "nls.standard" }, activeShaders, shaderRestart);
				if (shaderRestart)
					renderer->Build();
			}
			renderer->SetQueueFramePolicy(2, 3, true);
			renderer->Start();
			resources.Started();

			uint64_t frameSeq = 1;
			const auto period = std::chrono::microseconds(16683);
			const double ticksPerUs = static_cast<double>(clock.TimingClockTicksPerSecond()) / 1e6;
			const timingclocktime_t startTicks = clock.TimingClockNow();
			const auto runOrigin = std::chrono::steady_clock::now();

			auto countCompletedCaptures = []() -> size_t
			{
				std::lock_guard<std::mutex> guard(g_logMutex);
				size_t done = 0;
				for (const std::string& line : g_log)
					if (line.find("Rendered-output capture complete") != std::string::npos) ++done;
				return done;
			};

			auto lastCaptureMetadata = []() -> std::string
			{
				std::lock_guard<std::mutex> guard(g_logMutex);
				std::string found;
				for (const std::string& line : g_log)
				{
					const size_t at = line.find("Rendered-output capture complete");
					const size_t m = line.find("metadata=");
					if (at != std::string::npos && m != std::string::npos)
					{
						const size_t end = line.find(" raw_bytes=", m);
						found = line.substr(m + 9, end == std::string::npos ? std::string::npos : end - m - 9);
					}
				}
				return found;
			};

			auto drivePhase = [&](double durationSeconds, double captureAt, bool requireNlsActive, std::string& outMeta, bool& outNlsActiveReached)
			{
				outMeta.clear();
				outNlsActiveReached = false;
				const size_t priorDone = countCompletedCaptures();
				bool requested = false;
				double readyAt = -1.0;
				double nextTry = captureAt;
				const double phaseCeiling = (std::max)(durationSeconds, 4.5);
				const auto phaseStart = std::chrono::steady_clock::now();
				for (;;)
				{
					const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - phaseStart).count();
					const bool captureDone = countCompletedCaptures() > priorDone;
					const double requestDeadline = readyAt >= 0.0
						? (std::max)(phaseCeiling, readyAt + 1.3)
						: phaseCeiling;
					if (elapsed >= durationSeconds)
					{
						if (captureDone && (!requireNlsActive || outNlsActiveReached))
							break;
						if (!requested && elapsed >= requestDeadline)
							break;
						if (requested && elapsed >= requestDeadline + 5.0)
							break;
					}
					if (readyAt < 0.0 && renderer->HasPresentedLiveFrame())
					{
						if (!requireNlsActive)
						{
							readyAt = elapsed;
						}
						else
						{
							CString shaderRule;
							bool shaderRestart = false;
							renderer->RefreshShaderRule(shaderRule, shaderRestart);
							const std::string ruleStr(CStringA(shaderRule).GetString());
							if (ruleStr.find("NLS: Active") != std::string::npos)
							{
								outNlsActiveReached = true;
								readyAt = elapsed;
							}
						}
					}
					if (!requested && captureAt >= 0.0 && readyAt >= 0.0 &&
						elapsed >= readyAt + 0.3 && elapsed >= nextTry)
					{
						CString capStatus;
						if (renderer->RequestRenderedOutputCapture(capStatus))
							requested = true;
						else
							nextTry = elapsed + 0.25;
					}
					const size_t slot = static_cast<size_t>(frameSeq % ringCount);
					const auto sinceStart = std::chrono::duration_cast<std::chrono::microseconds>(
						std::chrono::steady_clock::now() - runOrigin).count();
					const timingclocktime_t stamp = startTicks + static_cast<timingclocktime_t>(static_cast<double>(sinceStart) * ticksPerUs);
					VideoFrame vf(ring[slot].data(), frameSeq, stamp, &buffers[slot], stamp);
					++frameSeq;
					renderer->OnVideoFrame(vf);
					MSG msg;
					while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageA(&msg); }
					std::this_thread::sleep_for(period);
				}
				if (countCompletedCaptures() > priorDone)
					outMeta = lastCaptureMetadata();
			};

			// Phase 1: VP-V active (deband_vp + saturation -60 + chroma override + NLS) on this single instance.
			std::string phase1Meta;
			bool p1NlsActiveReached = false;
			drivePhase(2.2, 1.5, true, phase1Meta, p1NlsActiveReached);
			Assert::IsTrue(renderer->HasPresentedLiveFrame(), L"GAP-04 Phase 1 (VP-V): must present frames");
			Assert::IsTrue(p1NlsActiveReached, L"GAP-04 Phase 1 (VP-V): NLS must reach 'NLS: Active' before capture");
			Assert::IsFalse(phase1Meta.empty(), L"GAP-04 Phase 1 (VP-V): capture must complete");
			int p1W = 0, p1H = 0;
			const std::vector<int> p1Codes = LoadCaptureCodesExact(phase1Meta, p1W, p1H);
			Assert::AreEqual(refW, p1W, L"GAP-04 Phase 1 (VP-V): capture width");
			Assert::AreEqual(refH, p1H, L"GAP-04 Phase 1 (VP-V): capture height");
			const int p1VsOrigDiff = Ina2MaxCodeDiff(refCodes, p1Codes);
			Assert::IsTrue(p1VsOrigDiff > 20,
				HarnessWide("GAP-04 Phase 1 (VP-V): active VP-V output must diverge from Original, diff=" + std::to_string(p1VsOrigDiff)).c_str());
			const DllVramUsersCounts p1Vram = QueryDllVramUsersCounts(dll);
			Assert::IsTrue(p1Vram.ok, L"GAP-04 Phase 1 (VP-V): VideoProcessorLibplaceboVramUsersCountsForTest export missing");
			CString p1SrcStatus;
			const bool p1HasSrcStatus = VpvCalls::GetSourceResolutionStatus(renderer, p1SrcStatus);
			Assert::IsTrue(p1Vram.users > 0 || (p1HasSrcStatus && !p1SrcStatus.IsEmpty()),
				L"GAP-04 Phase 1 (VP-V): active VP-V stage / VRAM users must be engaged");

			// Phase 2: In-instance switch VP-V -> Original on the SAME IVideoRenderer* (zero destroy/recreate).
			{
				CString activeShaders;
				bool shaderRestart = false;
				renderer->SelectShaderProfiles({}, activeShaders, shaderRestart);
			}
			applyLiveConfig("vp-gap04-p2-orig", origCfgText, true);
			std::string phase2Meta;
			bool p2NlsActiveReached = false;
			drivePhase(2.5, 1.6, false, phase2Meta, p2NlsActiveReached);
			Assert::IsTrue(renderer->HasPresentedLiveFrame(), L"GAP-04 Phase 2 (Original): must keep presenting on same instance");
			CString origFallbacks, origLed;
			const bool hasFb = VpvCalls::GetFallbacksStatus(renderer, origFallbacks);
			const bool hasLed = VpvCalls::GetLedDriveStatus(renderer, origLed);
			const std::string fbStr = hasFb ? std::string(CStringA(origFallbacks).GetString()) : std::string();
			const std::string ledStr = hasLed ? std::string(CStringA(origLed).GetString()) : std::string();
			Logger::WriteMessage(("GAP-04 Phase 2 Original: fb='" + fbStr + "' led='" + ledStr + "'\n").c_str());
			Assert::IsTrue(fbStr.find("Fallbacks engaged: none") != std::string::npos,
				HarnessWide("GAP-04 Phase 2 Original: expected 'Fallbacks engaged: none', got: " + fbStr).c_str());
			Assert::IsTrue(ledStr.find("off") != std::string::npos || ledStr.find("Off") != std::string::npos,
				HarnessWide("GAP-04 Phase 2 Original: expected LED status off, got: " + ledStr).c_str());
			const DllVramUsersCounts p2Vram = QueryDllVramUsersCounts(dll);
			Assert::IsTrue(p2Vram.ok, L"GAP-04 Phase 2 Original: VideoProcessorLibplaceboVramUsersCountsForTest export missing");
			Assert::AreEqual<size_t>(0, p2Vram.users,
				L"GAP-04 Phase 2 Original: VP-V VRAM users must withdraw on Original pathway");
			Assert::IsFalse(phase2Meta.empty(), L"GAP-04 Phase 2 (Original): capture must complete");
			int p2W = 0, p2H = 0;
			const std::vector<int> p2Codes = LoadCaptureCodesExact(phase2Meta, p2W, p2H);
			Assert::AreEqual(refW, p2W, L"GAP-04 Phase 2 (Original): width parity vs standalone Original");
			Assert::AreEqual(refH, p2H, L"GAP-04 Phase 2 (Original): height parity vs standalone Original");
			const int origDiff = Ina2MaxCodeDiff(refCodes, p2Codes);
			Assert::IsTrue(origDiff >= 0 && origDiff <= 1,
				HarnessWide("GAP-04 Phase 2 (Original): pixel parity vs standalone Original failed, max code diff=" + std::to_string(origDiff)).c_str());

			// Phase 3: In-instance switch Original -> VP-V on the SAME IVideoRenderer* and verify full VP-V re-engagement.
			applyLiveConfig("vp-gap04-p3-vpv", reengageVpvCfgText, true);
			{
				CString activeShaders;
				bool shaderRestart = false;
				renderer->SelectShaderProfiles({ "nls.standard" }, activeShaders, shaderRestart);
			}
			std::string phase3Meta;
			bool p3NlsActiveReached = false;
			drivePhase(2.5, 1.6, true, phase3Meta, p3NlsActiveReached);
			Assert::IsTrue(renderer->HasPresentedLiveFrame(), L"GAP-04 Phase 3 (VP-V re-engage): must present frames cleanly");
			Assert::IsTrue(p3NlsActiveReached, L"GAP-04 Phase 3 (VP-V re-engage): NLS must reach 'NLS: Active' before capture");
			Assert::IsFalse(phase3Meta.empty(), L"GAP-04 Phase 3 (VP-V re-engage): capture must complete");
			int p3W = 0, p3H = 0;
			const std::vector<int> p3Codes = LoadCaptureCodesExact(phase3Meta, p3W, p3H);
			Assert::IsFalse(p3Codes.empty(), L"GAP-04 Phase 3 (VP-V re-engage): capture codes readable");
			Assert::AreEqual(p1W, p3W, L"GAP-04 Phase 3 (VP-V re-engage): width parity vs Phase 1 VP-V");
			Assert::AreEqual(p1H, p3H, L"GAP-04 Phase 3 (VP-V re-engage): height parity vs Phase 1 VP-V");
			const int p3VsP1Diff = Ina2MaxCodeDiff(p1Codes, p3Codes);
			const int p3VsP2Diff = Ina2MaxCodeDiff(p2Codes, p3Codes);
			Logger::WriteMessage(("GAP-04 Phase 3 diffs: vsPhase1Vpv=" + std::to_string(p3VsP1Diff) +
				" vsPhase2Orig=" + std::to_string(p3VsP2Diff) + "\n").c_str());
			Assert::IsTrue(p3VsP1Diff >= 0 && p3VsP1Diff <= 1,
				HarnessWide("GAP-04 Phase 3 (VP-V re-engage): pixels must match Phase 1 VP-V within <= 1 code, diff=" +
					std::to_string(p3VsP1Diff)).c_str());
			Assert::IsTrue(p3VsP2Diff > 20,
				HarnessWide("GAP-04 Phase 3 (VP-V re-engage): pixels must diverge from Phase 2 Original, diff=" +
					std::to_string(p3VsP2Diff)).c_str());
			const DllVramUsersCounts p3Vram = QueryDllVramUsersCounts(dll);
			Assert::IsTrue(p3Vram.ok, L"GAP-04 Phase 3 (VP-V re-engage): VideoProcessorLibplaceboVramUsersCountsForTest export missing");
			CString p3SrcStatus;
			const bool p3HasSrcStatus = VpvCalls::GetSourceResolutionStatus(renderer, p3SrcStatus);
			Assert::IsTrue(p3HasSrcStatus && !p3SrcStatus.IsEmpty(),
				L"GAP-04 Phase 3 (VP-V re-engage): VP-V source resolution stage status must re-engage");
			Assert::IsTrue(p3Vram.users > 0 || p3Vram.unpopulated > 0,
				L"GAP-04 Phase 3 (VP-V re-engage): VP-V VRAM ledger must re-engage on live pathway return");

			resources.ReleaseRenderer();
			const DllVramUsersCounts postTeardownVram = QueryDllVramUsersCounts(dll);
			Assert::IsTrue(postTeardownVram.ok, L"GAP-04 teardown: VideoProcessorLibplaceboVramUsersCountsForTest export missing");
			Assert::AreEqual<size_t>(0, postTeardownVram.users,
				L"GAP-04 teardown: VramUsers ledger must be empty after final release");
			resources.Release();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RepeatRenderReuseReusesBitExactCadenceRepeatsAndInvalidatesOnCropAndHdrChange)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RepeatRenderReuseReusesBitExactCadenceRepeatsAndInvalidatesOnCropAndHdrChange)
		{
			// GAP-07: end-to-end RepeatRenderReuse cadence-repeat reuse (reused > 0), bit-exact parity vs
			// repeat_render_reuse: off, and GeometryChanged / ColorChanged invalidation on live crop & SDR->HDR10 changes.
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("RepeatRenderReuseReusesBitExactCadenceRepeatsAndInvalidatesOnCropAndHdrChange")) return;

			auto sidecarHash = [](const std::string& metaPath) -> std::string
			{
				if (metaPath.empty()) return std::string();
				std::ifstream in(std::wstring(metaPath.begin(), metaPath.end()));
				const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
				const size_t k = text.find("\"raw_r10_sha256\": \"");
				return k == std::string::npos ? std::string() : text.substr(k + 19, 64);
			};

			auto parseRepeatsReused = [](const std::string& status, long long& outReused, long long& outTotal) -> bool
			{
				const std::string key = "Repeats reused: ";
				const size_t at = status.find(key);
				if (at == std::string::npos) return false;
				const char* p = status.c_str() + at + key.size();
				char* end1 = nullptr;
				outReused = std::strtoll(p, &end1, 10);
				if (!end1 || end1 == p) return false;
				const std::string tail(end1);
				const size_t ofPos = tail.find(" of ");
				if (ofPos == std::string::npos) return false;
				outTotal = std::strtoll(tail.c_str() + ofPos + 4, nullptr, 10);
				return true;
			};

			auto runLeg = [&](bool reuseOn) -> RunResult
			{
				const std::string extra =
					std::string("[vprenderer.Default]\n") +
					"repeat_render_reuse: " + (reuseOn ? "on\n" : "off\n") +
					"dejudder_strength: 0\ninterpolation: off\n"
					"peak_detection: off\ndeband: off\ndithering: off\ntemporal_dither: off\n"
					"source_resolution_crossfade_s: 0\n";
				bool steadyInjected = false;
				bool cropMutated = false;
				bool cropInjected = false;
				bool hdrMutated = false;
				bool hdrInjected = false;
				FramePlan plan;
				plan.rateNumerator = 24000;
				plan.rateDenominator = 1001;
				plan.step = [](int) { return FrameStep{ true, 0, 0 }; };
				plan.captureTimes = { 2.0, 3.2, 4.4 };
				plan.tick = [&, reuseOn](IVideoRenderer& renderer, double t)
				{
					if (!steadyInjected && t >= 0.8)
					{
						steadyInjected = true;
						CString reply;
						Assert::IsTrue(
							VpvCalls::InvokeModuleCommand(&renderer, "repeat_reuse_test", "inject_cadence_repeats 4", reply),
							L"GAP-07: steady cadence repeat injection must succeed");
					}
					if (!cropMutated && t >= 2.6)
					{
						cropMutated = true;
						const std::string cropCfg =
							"[general]\npersist_profile_selection: false\n"
							"[vprenderer.input.low_latency]\nwhen: $source_rate > 0\ncapture_path: gpu\n"
							"[vprenderer.viewport]\nscreen_aspect: 2.35:1\ncrop_narrower_content_to_fill_screen: true\n" +
							extra;
						const std::string activeCfgPath = ConfigFile::GetRendererConfigurationPath();
						Assert::IsFalse(activeCfgPath.empty(), L"GAP-07: active renderer config path must be set");
						SettingsTestSupport::WriteSplitConfigFiles(activeCfgPath, cropCfg);
						struct LatchReset
						{
							LatchReset() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
							~LatchReset() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
						} unlatched;
						ConfigFile profileConfig;
						UnifiedProfileRuntime::Runtime runtime;
						std::string err;
						Assert::IsTrue(profileConfig.Load(activeCfgPath, ConfigFile::ReadPolicy::Fresh),
							L"GAP-07: post-crop ConfigFile::Load must succeed");
						Assert::IsTrue(runtime.Initialize(profileConfig, {}, err),
							HarnessWide("GAP-07: post-crop runtime.Initialize failed: " + err).c_str());
						const auto snap = runtime.GetSnapshot();
						Assert::IsTrue(snap != nullptr, L"GAP-07: post-crop runtime snapshot must be non-null");
						CString activeState;
						bool restart = false, live = false;
						Assert::IsTrue(renderer.ApplyApplicationState(*snap, activeState, restart, live),
							L"GAP-07: post-crop ApplyApplicationState must succeed");
					}
					if (cropMutated && !cropInjected && t >= 2.8)
					{
						cropInjected = true;
						CString reply;
						Assert::IsTrue(
							VpvCalls::InvokeModuleCommand(&renderer, "repeat_reuse_test", "inject_cadence_repeats 4", reply),
							L"GAP-07: post-crop cadence repeat injection must succeed");
					}
					if (!hdrMutated && t >= 3.8)
					{
						hdrMutated = true;
						VideoStateComPtr hdrState = new VideoState();
						hdrState->valid = true;
						hdrState->displayMode = std::make_shared<DisplayMode>(g_harnessWidth, g_harnessHeight, false, 24000, 1001);
						hdrState->videoFrameEncoding = VideoFrameEncoding::V210;
						hdrState->colorspace = ColorSpace::BT_2020;
						hdrState->eotf = EOTF::PQ;
						hdrState->hdrData = std::make_shared<HDRData>();
						hdrState->hdrData->displayPrimaryRedX = ColorSpaceToCie1931RedX(ColorSpace::BT_2020);
						hdrState->hdrData->displayPrimaryRedY = ColorSpaceToCie1931RedY(ColorSpace::BT_2020);
						hdrState->hdrData->displayPrimaryGreenX = ColorSpaceToCie1931GreenX(ColorSpace::BT_2020);
						hdrState->hdrData->displayPrimaryGreenY = ColorSpaceToCie1931GreenY(ColorSpace::BT_2020);
						hdrState->hdrData->displayPrimaryBlueX = ColorSpaceToCie1931BlueX(ColorSpace::BT_2020);
						hdrState->hdrData->displayPrimaryBlueY = ColorSpaceToCie1931BlueY(ColorSpace::BT_2020);
						hdrState->hdrData->whitePointX = ColorSpaceToCie1931WpX(ColorSpace::BT_2020);
						hdrState->hdrData->whitePointY = ColorSpaceToCie1931WpY(ColorSpace::BT_2020);
						hdrState->hdrData->masteringDisplayMinLuminance = 0.0001;
						hdrState->hdrData->masteringDisplayMaxLuminance = 1000.0;
						hdrState->hdrData->maxCll = 1000.0;
						hdrState->hdrData->maxFall = 250.0;
						renderer.OnVideoState(hdrState);
					}
					if (hdrMutated && !hdrInjected && t >= 4.0)
					{
						hdrInjected = true;
						CString reply;
						Assert::IsTrue(
							VpvCalls::InvokeModuleCommand(&renderer, "repeat_reuse_test", "inject_cadence_repeats 4", reply),
							L"GAP-07: post-HDR cadence repeat injection must succeed");
					}
				};
				return Run(VideoFrameEncoding::V210, "gpu", 5.2, true, extra, false, &plan);
			};

			// Negative control: repeat_render_reuse: off must report no active repeat reuse.
			const RunResult legOff = runLeg(false);
			Assert::IsTrue(legOff.created && legOff.presented,
				(L"GAP-07 legOff: renderer must present\n" + legOff.Tail()).c_str());
			Assert::IsTrue(legOff.dejudderStatus.find("Repeats reused:") == std::string::npos,
				HarnessWide("GAP-07 legOff: negative control must not report active Repeats reused: " + legOff.dejudderStatus).c_str());
			Assert::IsTrue(legOff.captureMetadataList.size() >= 3u,
				(L"GAP-07 legOff: expected 3 captures (steady, post-crop, post-HDR)\n" + legOff.Tail()).c_str());

			// Subject: repeat_render_reuse: on must reuse cadence repeats (reused > 0) and match legOff bit-for-bit across all 3 phases.
			const RunResult legOn = runLeg(true);
			Assert::IsTrue(legOn.created && legOn.presented,
				(L"GAP-07 legOn: renderer must present\n" + legOn.Tail()).c_str());
			long long reused = 0, totalRepeats = 0;
			const bool parsed = parseRepeatsReused(legOn.dejudderStatus, reused, totalRepeats);
			Logger::WriteMessage(("GAP-07 legOn dejudderStatus: " + legOn.dejudderStatus + "\n").c_str());
			Assert::IsTrue(parsed && reused > 0,
				HarnessWide("GAP-07 legOn: expected 'Repeats reused: N of M' with N > 0, got: " + legOn.dejudderStatus).c_str());
			Assert::IsTrue(legOn.captureMetadataList.size() >= 3u,
				(L"GAP-07 legOn: expected 3 captures (steady, post-crop, post-HDR)\n" + legOn.Tail()).c_str());

			const char* const phaseNames[3] = { "steady-SDR", "post-crop", "post-HDR10-PQ" };
			std::string hashesOff[3];
			std::string hashesOn[3];
			for (size_t i = 0; i < 3; ++i)
			{
				hashesOff[i] = sidecarHash(legOff.captureMetadataList[i]);
				hashesOn[i] = sidecarHash(legOn.captureMetadataList[i]);
				Assert::IsFalse(hashesOff[i].empty() || hashesOn[i].empty(),
					HarnessWide(std::string("GAP-07 ") + phaseNames[i] + ": missing capture SHA-256").c_str());
				Assert::AreEqual(hashesOff[i], hashesOn[i],
					HarnessWide(std::string("GAP-07 ") + phaseNames[i] + ": repeat_render_reuse on vs off SHA-256 mismatch").c_str());
			}
			Assert::AreNotEqual(hashesOff[0], hashesOff[1],
				L"GAP-07 legOff: post-crop capture SHA-256 must differ from steady-SDR");
			Assert::AreNotEqual(hashesOff[1], hashesOff[2],
				L"GAP-07 legOff: post-HDR10-PQ capture SHA-256 must differ from post-crop");
			Assert::AreNotEqual(hashesOn[0], hashesOn[1],
				L"GAP-07 legOn: post-crop capture SHA-256 must differ from steady-SDR");
			Assert::AreNotEqual(hashesOn[1], hashesOn[2],
				L"GAP-07 legOn: post-HDR10-PQ capture SHA-256 must differ from post-crop");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Bt2020PqLetterboxAutoCropAndRebase1080IsolatesBarsAndPreservesLuma)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Bt2020PqLetterboxAutoCropAndRebase1080IsolatesBarsAndPreservesLuma)
		{
			// GAP-20: end-to-end 3840x2160 BT.2020 PQ letterbox (276-row bars) with equal-Y2020 saturated primary
			// patches and 1-px active-border fiducials under automatic_crop: true + source_resolution: 1080 + deband_vp: on.
			// Uses a 1280x544 client output window (matching screen_aspect: 2.35:1 with lens=1.0) so DefWindowProcA never clamps.
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("Bt2020PqLetterboxAutoCropAndRebase1080IsolatesBarsAndPreservesLuma")) return;

			const int W = 3840, H = 2160, kBarRows = 276;
			const int kOutW = 1280, kOutH = 544;
			g_harnessWidth = W;
			g_harnessHeight = H;
			g_harnessWindowWidth = kOutW;
			g_harnessWindowHeight = kOutH;

			// Build a 3840x2160 V210 frame with 276-row black bars, 1-px bright active-border fiducials,
			// and 3 horizontal equal-Y2020 (Y'=0.50) saturated primary patches (R, G, B).
			VideoStateComPtr v210State = new VideoState();
			v210State->valid = true;
			v210State->displayMode = std::make_shared<DisplayMode>(W, H, false, 60000, 1001);
			v210State->videoFrameEncoding = VideoFrameEncoding::V210;
			const size_t rowBytes = static_cast<size_t>(v210State->BytesPerRow());
			std::vector<BYTE> frame(static_cast<size_t>(v210State->BytesPerFrame()), 0);

			auto encodeBt2020YCbCr10 = [](double r, double g, double b, uint32_t& Y, uint32_t& Cb, uint32_t& Cr)
			{
				const double yp = 0.2627 * r + 0.6780 * g + 0.0593 * b;
				const double cb = (b - yp) / 1.8814;
				const double cr = (r - yp) / 1.4746;
				auto clamp10 = [](double v) -> uint32_t {
					const long long iv = std::llround(v);
					return static_cast<uint32_t>(iv < 4 ? 4 : (iv > 1019 ? 1019 : iv));
				};
				Y = clamp10(64.0 + 876.0 * yp);
				Cb = clamp10(512.0 + 896.0 * cb);
				Cr = clamp10(512.0 + 896.0 * cr);
			};

			// Three calibrated equal-Y2020 (Y' = 0.5000) saturated patches:
			//   R-patch: (0.95, 0.3606, 0.10), G-patch: (0.10, 0.6900, 0.10), B-patch: (0.10, 0.6156, 0.95).
			uint32_t patchY[3] = {}, patchCb[3] = {}, patchCr[3] = {};
			encodeBt2020YCbCr10(0.95, 0.3606, 0.10, patchY[0], patchCb[0], patchCr[0]);
			encodeBt2020YCbCr10(0.10, 0.6900, 0.10, patchY[1], patchCb[1], patchCr[1]);
			encodeBt2020YCbCr10(0.10, 0.6156, 0.95, patchY[2], patchCb[2], patchCr[2]);

			for (int y = 0; y < H; ++y)
			{
				uint32_t* row = reinterpret_cast<uint32_t*>(frame.data() + rowBytes * static_cast<size_t>(y));
				const bool isBar = (y < kBarRows) || (y >= H - kBarRows);
				const bool isFiducial = (y == kBarRows) || (y == H - kBarRows - 1);
				for (int pack = 0; pack < (W + 5) / 6; ++pack)
				{
					const int x0 = pack * 6;
					uint32_t Y[6], Cb[3], Cr[3];
					for (int k = 0; k < 6; ++k)
					{
						const int x = (std::min)(x0 + k, W - 1);
						if (isBar)
							Y[k] = 64u;
						else if (isFiducial)
							Y[k] = 900u;
						else
							Y[k] = patchY[(x * 3) / W];
					}
					for (int c = 0; c < 3; ++c)
					{
						const int x = (std::min)(x0 + c * 2, W - 1);
						if (isBar || isFiducial)
						{
							Cb[c] = 512u;
							Cr[c] = 512u;
						}
						else
						{
							const int p = (x * 3) / W;
							Cb[c] = patchCb[p];
							Cr[c] = patchCr[p];
						}
					}
					row[pack * 4 + 0] = Cb[0] | (Y[0] << 10) | (Cr[0] << 20);
					row[pack * 4 + 1] = Y[1] | (Cb[1] << 10) | (Y[2] << 20);
					row[pack * 4 + 2] = Cr[1] | (Y[3] << 10) | (Cb[2] << 20);
					row[pack * 4 + 3] = Y[4] | (Cr[2] << 10) | (Y[5] << 20);
				}
			}
			g_harnessDvFrames = { frame };

			auto measureExtent = [](const std::vector<int>& rgb, int w, int h, int& x0, int& x1, int& y0, int& y1)
			{
				x0 = w; x1 = -1; y0 = h; y1 = -1;
				for (int y = 0; y < h; ++y)
				{
					for (int x = 0; x < w; ++x)
					{
						const size_t idx = (static_cast<size_t>(y) * w + x) * 3;
						const int lum = (rgb[idx] + rgb[idx + 1] + rgb[idx + 2]) / 3;
						if (lum > 40)
						{
							if (x < x0) x0 = x;
							if (x > x1) x1 = x;
							if (y < y0) y0 = y;
							if (y > y1) y1 = y;
						}
					}
				}
			};

			auto patchMeanY2020 = [](const std::vector<int>& rgb, int w, int h, int patchIdx) -> double
			{
				const int px0 = (w * patchIdx) / 3 + w / 12;
				const int px1 = (w * (patchIdx + 1)) / 3 - w / 12;
				const int py0 = h * 3 / 8;
				const int py1 = h * 5 / 8;
				double sum = 0.0;
				long long cnt = 0;
				for (int y = py0; y < py1; y += 4)
				{
					for (int x = px0; x < px1; x += 4)
					{
						const size_t idx = (static_cast<size_t>(y) * w + x) * 3;
						sum += 0.2627 * rgb[idx] + 0.6780 * rgb[idx + 1] + 0.0593 * rgb[idx + 2];
						++cnt;
					}
				}
				return cnt > 0 ? (sum / static_cast<double>(cnt)) : 0.0;
			};

			const std::string commonSettings =
				"source_resolution: 1080\ndeband_vp: on\n"
				"[vprenderer.Default]\ndithering: off\ndeband: off\ntemporal_dither: off\n";

			// Pre-warm shaders for 4K -> 1080 PQ path so the timed captures land cleanly after warm-up.
			g_harnessPqSourceNits = 1000.0;
			{
				FramePlan warmPlan;
				warmPlan.step = [](int) { return FrameStep{ true, 0, 0 }; };
				Run(VideoFrameEncoding::V210, "gpu", 12.0, false,
					commonSettings + "[vprenderer.viewport]\nscreen_aspect: 2.35:1\nautomatic_crop: true\n",
					false, &warmPlan, "Re-base: 3840x2160 -> 1920x1080", 0.5);
			}

			// Subject leg: BT_2020 PQ + automatic_crop: true + source_resolution: 1080 + deband_vp: on.
			FramePlan plan;
			plan.captureAtSeconds = 4.0;
			plan.retryRefusedCapture = true;
			plan.step = [](int) { return FrameStep{ true, 0, 0 }; };
			const RunResult pqCrop = Run(VideoFrameEncoding::V210, "gpu", 5.5, false,
				commonSettings + "[vprenderer.viewport]\nscreen_aspect: 2.35:1\nautomatic_crop: true\n",
				false, &plan);
			Assert::IsTrue(pqCrop.created && pqCrop.presented,
				(L"GAP-20 PQ auto-crop: must present\n" + pqCrop.Tail()).c_str());
			Assert::IsFalse(pqCrop.Logged("Re-base failed"),
				(L"GAP-20 PQ auto-crop: Re-base must not fail\n" + pqCrop.Tail()).c_str());
			Assert::IsFalse(pqCrop.captureMetadata.empty(),
				(L"GAP-20 PQ auto-crop: capture missing\n" + pqCrop.Tail()).c_str());
			int cw = 0, ch = 0;
			const std::vector<int> pqCodes = LoadCaptureCodesExact(pqCrop.captureMetadata, cw, ch);
			Assert::AreEqual(kOutW, cw, L"GAP-20 PQ auto-crop: capture width (1280)");
			Assert::AreEqual(kOutH, ch, L"GAP-20 PQ auto-crop: capture height (544)");
			int x0 = 0, x1 = 0, y0 = 0, y1 = 0;
			measureExtent(pqCodes, cw, ch, x0, x1, y0, y1);
			Assert::IsTrue(x0 <= 4 && x1 >= cw - 5,
				HarnessWide("GAP-20 PQ auto-crop: scope active framing must fill width, got x=" +
					std::to_string(x0) + ".." + std::to_string(x1)).c_str());
			Assert::IsTrue((y1 - y0) >= (ch * 95) / 100,
				HarnessWide("GAP-20 PQ auto-crop: zero black-bar bleed expected, got y=" +
					std::to_string(y0) + ".." + std::to_string(y1)).c_str());

			// Fiducial survival & zero interior black-bar bleed: active-border rows near y0 and y1 must retain
			// bright fiducial luma above matte, and interior active rows must contain zero black-bar rows.
			auto rowMeanLum = [&](const std::vector<int>& rgb, int rowY) -> double
			{
				const int ry = (std::max)(0, (std::min)(ch - 1, rowY));
				double sum = 0.0;
				long long n = 0;
				for (int x = cw / 4; x < (cw * 3) / 4; x += 4)
				{
					const size_t idx = (static_cast<size_t>(ry) * cw + x) * 3;
					sum += (rgb[idx] + rgb[idx + 1] + rgb[idx + 2]) / 3.0;
					++n;
				}
				return n > 0 ? sum / static_cast<double>(n) : 0.0;
			};
			double topEdgePeak = 0.0, botEdgePeak = 0.0;
			for (int dy = 0; dy <= 4; ++dy)
			{
				topEdgePeak = (std::max)(topEdgePeak, rowMeanLum(pqCodes, y0 + dy));
				botEdgePeak = (std::max)(botEdgePeak, rowMeanLum(pqCodes, y1 - dy));
			}
			Assert::IsTrue(topEdgePeak > 80.0 && botEdgePeak > 80.0,
				HarnessWide("GAP-20 PQ auto-crop: 1-px active-border fiducials lost (top=" +
					std::to_string(topEdgePeak) + ", bot=" + std::to_string(botEdgePeak) + ")").c_str());
			double minInteriorRowLum = 1e9;
			for (int ry = y0 + 4; ry <= y1 - 4; ++ry)
				minInteriorRowLum = (std::min)(minInteriorRowLum, rowMeanLum(pqCodes, ry));
			Assert::IsTrue(minInteriorRowLum > 50.0,
				HarnessWide("GAP-20 PQ auto-crop: black-bar bleed inside active picture, minRowLum=" +
					std::to_string(minInteriorRowLum)).c_str());

			// BT.2020 luminance ratio preservation across the 3 equal-Y2020 primary patches.
			const double yR = patchMeanY2020(pqCodes, cw, ch, 0);
			const double yG = patchMeanY2020(pqCodes, cw, ch, 1);
			const double yB = patchMeanY2020(pqCodes, cw, ch, 2);
			const double yMin = (std::min)(yR, (std::min)(yG, yB));
			const double yMax = (std::max)(yR, (std::max)(yG, yB));
			Logger::WriteMessage(("GAP-20 PQ Y2020 patches: R=" + std::to_string(yR) +
				" G=" + std::to_string(yG) + " B=" + std::to_string(yB) + "\n").c_str());
			Assert::IsTrue(yMin > 30.0 && (yMax / yMin) < 1.35,
				HarnessWide("GAP-20 PQ auto-crop: BT.2020 luminance ratio diverged across equal-Y2020 patches (R=" +
					std::to_string(yR) + ", G=" + std::to_string(yG) + ", B=" + std::to_string(yB) + ")").c_str());

			// Negative Control 1: automatic_crop: false must leave the 276-row letterbox bars intact.
			const RunResult pqNoCrop = Run(VideoFrameEncoding::V210, "gpu", 5.5, false,
				commonSettings + "[vprenderer.viewport]\nscreen_aspect: 2.35:1\nautomatic_crop: false\n",
				false, &plan);
			Assert::IsTrue(pqNoCrop.created && pqNoCrop.presented && !pqNoCrop.captureMetadata.empty(),
				(L"GAP-20 neg-control (automatic_crop=false): must present and capture\n" + pqNoCrop.Tail()).c_str());
			int nw = 0, nh = 0, nx0 = 0, nx1 = 0, ny0 = 0, ny1 = 0;
			const std::vector<int> noCropCodes = LoadCaptureCodesExact(pqNoCrop.captureMetadata, nw, nh);
			Assert::AreEqual(kOutW, nw, L"GAP-20 neg-control (automatic_crop=false): width (1280)");
			Assert::AreEqual(kOutH, nh, L"GAP-20 neg-control (automatic_crop=false): height (544)");
			measureExtent(noCropCodes, nw, nh, nx0, nx1, ny0, ny1);
			Assert::IsTrue((ny1 - ny0) < (nh * 85) / 100,
				HarnessWide("GAP-20 neg-control (automatic_crop=false): bars unexpectedly cropped (y=" +
					std::to_string(ny0) + ".." + std::to_string(ny1) + ")").c_str());

			// Negative Control 2: REC_709 SDR on the same frame must still auto-crop cleanly and diverge in color/luma routing from BT_2020 PQ.
			g_harnessPqSourceNits = 0.0;
			const RunResult sdrCrop = Run(VideoFrameEncoding::V210, "gpu", 5.5, false,
				commonSettings + "[vprenderer.viewport]\nscreen_aspect: 2.35:1\nautomatic_crop: true\n",
				false, &plan);
			Assert::IsTrue(sdrCrop.created && sdrCrop.presented && !sdrCrop.captureMetadata.empty(),
				(L"GAP-20 neg-control (REC_709): must present and capture\n" + sdrCrop.Tail()).c_str());
			int sw = 0, sh = 0, sx0 = 0, sx1 = 0, sy0 = 0, sy1 = 0;
			const std::vector<int> sdrCodes = LoadCaptureCodesExact(sdrCrop.captureMetadata, sw, sh);
			Assert::AreEqual(kOutW, sw, L"GAP-20 neg-control (REC_709): width (1280)");
			Assert::AreEqual(kOutH, sh, L"GAP-20 neg-control (REC_709): height (544)");
			measureExtent(sdrCodes, sw, sh, sx0, sx1, sy0, sy1);
			Assert::IsTrue(sx0 <= 4 && sx1 >= sw - 5 && (sy1 - sy0) >= (sh * 95) / 100,
				L"GAP-20 neg-control (REC_709): auto-crop must fill scope framing");
			const int pqVsSdrDiff = Ina2MaxCodeDiff(pqCodes, sdrCodes);
			Assert::IsTrue(pqVsSdrDiff > 20,
				HarnessWide("GAP-20 neg-control (REC_709 vs BT_2020 PQ): expected distinct PQ vs SDR output, diff=" +
					std::to_string(pqVsSdrDiff)).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(AbruptStopAndDestroyMidConcurrentTripleShaderWarmupCompletesCleanly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AbruptStopAndDestroyMidConcurrentTripleShaderWarmupCompletesCleanly)
		{
			// GAP-21: abrupt IVideoRenderer Stop()/destroy across 3 rapid cold-cache cycles while ALL THREE
			// warm-up workers (RebaseWarmupJob, MotionWarmupJob, ContrastRecoveryWarmupJob) are concurrently
			// mid-compile, verified via dynamic 0 -> 0.30 effective contrast_recovery crossing and pre-adoption teardown.
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("AbruptStopAndDestroyMidConcurrentTripleShaderWarmupCompletesCleanly")) return;

			struct ScopedApplySnapshotGuard
			{
				bool saved;
				ScopedApplySnapshotGuard() : saved(g_harnessApplySnapshot) { g_harnessApplySnapshot = true; }
				~ScopedApplySnapshotGuard() noexcept { g_harnessApplySnapshot = saved; }
			} applySnapshotGuard;

			struct ScopedColdCacheDir
			{
				std::string path;
				explicit ScopedColdCacheDir(const std::string& p) : path(p) { RemoveFolderTree(path); }
				~ScopedColdCacheDir() noexcept { RemoveFolderTree(path); }
			};

			{
				const std::string shadersDir = SettingsTestSupport::ResolveBesideOrParent(Here(), "shaders");
				const size_t slash = shadersDir.find_last_of("\\/");
				const std::string dir = (slash != std::string::npos) ? shadersDir.substr(0, slash) : Here();
				const std::wstring wDir(dir.begin(), dir.end());
				SetHarnessEnvironment(L"VP_TEST_SHADER_DIR", &wDir);
			}

			// Synthesize two 3840x2160 Dolby Vision tunnel frames:
			//   Frame 0 (L2 ms_weight = 0): under dv_ms_weight: on, effective contrast_recovery starts at 0.0 on Frame 1.
			//   Frame 1 (L2 ms_weight = 2048) + live snapshot transition (dv_ms_weight: on -> off): crosses 0.0 -> 0.30
			//   without bumping nlsPreparationRevision, launching ContrastRecoveryWarmupJob concurrently with Rebase + Motion.
			auto buildDvDmWithMsWeight = [](uint16_t msWeight) -> std::vector<uint8_t>
			{
				std::vector<uint8_t> dm = Tests::DvSender::DmBody();
				std::vector<uint8_t> l2;
				for (const uint16_t v : { uint16_t(2081), uint16_t(2048), uint16_t(2048), uint16_t(2048),
					uint16_t(2048), uint16_t(2048), msWeight })
					Tests::DvSender::Append16(l2, v);
				Tests::DvSender::AppendExtension(dm, 2, l2);
				return dm;
			};

			Tests::DvSender::SenderPicture picMs0(false, 3840, 2160);
			// Populate a genuinely banded 12-bit step pattern ((x & 7) < 4 vs >= 4 by 16 codes)
			// so CodingEvidence keeps ContrastRecoveryActive == true even after SourceResolutionMonitor publishes Frame 0.
			for (size_t i = 0; i < picMs0.intensity.size(); ++i)
			{
				const uint32_t x = static_cast<uint32_t>(i % 3840u);
				const uint32_t y = static_cast<uint32_t>(i / 3840u);
				const uint16_t base = static_cast<uint16_t>(1024u + ((y / 8u) % 64u) * 32u);
				picMs0.intensity[i] = static_cast<uint16_t>(base + (((x & 7u) < 4u) ? 0u : 16u));
				picMs0.Pack(i);
			}
			picMs0.Embed(Tests::DvSender::Packetize(buildDvDmWithMsWeight(0)));
			Tests::DvSender::SenderPicture picMs2048 = picMs0;
			picMs2048.Embed(Tests::DvSender::Packetize(buildDvDmWithMsWeight(2048)));
			{
				VpvDolbyVisionTunnelFormatter fmt;
				fmt.OnVideoState(picMs0.state);
				fmt.AnalyzeFrame(VideoFrame(picMs0.input.data(), 1, 0, nullptr));
				const VpvDolbyVisionMetadata md0 = fmt.GetVpvDolbyVisionMetadata();
				Assert::IsTrue(md0.valid && !md0.requiresBlackFrame && md0.trimCount >= 1 && md0.trims[0].msWeight == 0,
					L"GAP-21 precondition: frame 0 DV L2 ms_weight == 0 must lock cleanly");
				fmt.AnalyzeFrame(VideoFrame(picMs2048.input.data(), 2, 0, nullptr));
				const VpvDolbyVisionMetadata md1 = fmt.GetVpvDolbyVisionMetadata();
				Assert::IsTrue(md1.valid && !md1.requiresBlackFrame && md1.trimCount >= 1 && md1.trims[0].msWeight == 2048,
					L"GAP-21 precondition: frame 1 DV L2 ms_weight == 2048 must decode cleanly");
			}

			g_harnessWidth = 3840;
			g_harnessHeight = 2160;
			g_harnessDolbyVision = true;
			g_harnessDvFrames = { picMs0.input, picMs2048.input };

			const std::string startupExtra =
				"source_resolution: 1080\n"
				"interpolation: auto\n"
				"dejudder_strength: 0.5\n"
				"dv_tone_mapping: dolby_style\n"
				"dv_ms_weight: on\n"
				"[vprenderer.Default]\n"
				"contrast_recovery: 0.30\n"
				"tone_mapping: spline\n"
				"peak_detection: off\n";

			const std::string crossedSnapshotCfgText =
				"[general]\npersist_profile_selection: false\n"
				"[vprenderer.input.low_latency]\nwhen: $source_rate > 0\ncapture_path: standard\n"
				"[vprenderer]\n"
				"source_resolution: 1080\n"
				"interpolation: auto\n"
				"dejudder_strength: 0.5\n"
				"dv_tone_mapping: dolby_style\n"
				"dv_ms_weight: off\n"
				"[vprenderer.Default]\n"
				"contrast_recovery: 0.30\n"
				"tone_mapping: spline\n"
				"peak_detection: off\n";

			SettingsTestSupport::ScopedSplitConfigDir crossedCfg("vp-gap21-cr-cross", crossedSnapshotCfgText);
			ConfigFile crossedProfileCfg;
			UnifiedProfileRuntime::Runtime crossedRuntime;
			std::string crossedErr;
			{
				struct LatchReset
				{
					LatchReset() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
					~LatchReset() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
				} unlatched;
				Assert::IsTrue(crossedProfileCfg.Load(crossedCfg.hostPath, ConfigFile::ReadPolicy::Fresh),
					L"GAP-21: failed to load crossed snapshot config");
				Assert::IsTrue(crossedRuntime.Initialize(crossedProfileCfg, {}, crossedErr),
					HarnessWide("GAP-21: failed to initialize crossed snapshot runtime: " + crossedErr).c_str());
			}
			const auto crossedSnapshot = crossedRuntime.GetSnapshot();
			Assert::IsTrue(crossedSnapshot != nullptr, L"GAP-21: crossed snapshot must not be null");

			const double cycleGraces[3] = { 0.00, 0.04, 0.08 };
			for (int cycle = 0; cycle < 3; ++cycle)
			{
				const std::string cacheName = "vp-gap21-cold-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(cycle);
				const ScopedColdCacheDir cacheGuard(Here() + cacheName);
				g_harnessShaderCacheName = cacheName;

				std::atomic<bool> crossed{ false };
				FramePlan plan;
				plan.rateNumerator = 24000;
				plan.rateDenominator = 1001;
				plan.step = [&crossed](int)
				{
					return FrameStep{ true, crossed.load(std::memory_order_acquire) ? 1 : 0, 0 };
				};
				plan.tick = [&](IVideoRenderer& renderer, double)
				{
					if (!crossed.load(std::memory_order_acquire) && renderer.HasPresentedLiveFrame())
					{
						crossed.store(true, std::memory_order_release);
						CString activeState;
						bool restart = false, live = false;
						renderer.ApplyApplicationState(*crossedSnapshot, activeState, restart, live);
					}
				};

				const auto wallStart = std::chrono::steady_clock::now();
				const RunResult r = Run(VideoFrameEncoding::R210, "standard", 4.5, true, startupExtra, false,
					&plan, "Contrast-recovery warm-up: compiling ", cycleGraces[cycle]);
				const double wallSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - wallStart).count();
				Logger::WriteMessage(("GAP-21 abrupt cycle " + std::to_string(cycle) +
					": created=" + std::string(r.created ? "1" : "0") +
					" stopSeen=" + std::to_string(r.stopSeenSeconds) +
					" wall=" + std::to_string(wallSec) + "s\n").c_str());

				Assert::IsTrue(r.created,
					HarnessWide("GAP-21 cycle " + std::to_string(cycle) + ": renderer must be created").c_str());
				Assert::IsTrue(r.Logged("Re-base pending shader warm-up for "),
					(HarnessWide("GAP-21 cycle " + std::to_string(cycle) + ": RebaseWarmupJob must launch\n") + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("Motion warm-up: compiling "),
					(HarnessWide("GAP-21 cycle " + std::to_string(cycle) + ": MotionWarmupJob must launch\n") + r.Tail()).c_str());
				Assert::IsTrue(r.Logged("Contrast-recovery warm-up: compiling "),
					(HarnessWide("GAP-21 cycle " + std::to_string(cycle) + ": ContrastRecoveryWarmupJob must launch\n") + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("Contrast-recovery warm-up: adopted"),
					(HarnessWide("GAP-21 cycle " + std::to_string(cycle) + ": teardown must occur mid-warmup before adoption\n") + r.Tail()).c_str());
				Assert::IsTrue(wallSec < 15.0,
					HarnessWide("GAP-21 cycle " + std::to_string(cycle) + ": teardown stalled (" + std::to_string(wallSec) + "s)").c_str());
				Assert::IsTrue(r.vramUsersAfterTeardown.ok,
					HarnessWide("GAP-21 cycle " + std::to_string(cycle) + ": VideoProcessorLibplaceboVramUsersCountsForTest export missing").c_str());
				Assert::AreEqual<size_t>(0, r.vramUsersAfterTeardown.users,
					HarnessWide("GAP-21 cycle " + std::to_string(cycle) + ": VramUsers ledger must be empty after teardown").c_str());
			}

			// Settled 4th cycle: must start cleanly, launch all 3 warm-ups, and present frames with zero residual state.
			const std::string settledCacheName = "vp-gap21-settled-" + std::to_string(GetCurrentProcessId());
			const ScopedColdCacheDir settledCacheGuard(Here() + settledCacheName);
			g_harnessShaderCacheName = settledCacheName;
			std::atomic<bool> settledCrossed{ false };
			FramePlan settledPlan;
			settledPlan.rateNumerator = 24000;
			settledPlan.rateDenominator = 1001;
			settledPlan.step = [&settledCrossed](int)
			{
				return FrameStep{ true, settledCrossed.load(std::memory_order_acquire) ? 1 : 0, 0 };
			};
			settledPlan.tick = [&](IVideoRenderer& renderer, double)
			{
				if (!settledCrossed.load(std::memory_order_acquire) && renderer.HasPresentedLiveFrame())
				{
					settledCrossed.store(true, std::memory_order_release);
					CString activeState;
					bool restart = false, live = false;
					renderer.ApplyApplicationState(*crossedSnapshot, activeState, restart, live);
				}
			};
			const RunResult settled = Run(VideoFrameEncoding::R210, "standard", 5.5, true, startupExtra, false, &settledPlan);
			Assert::IsTrue(settled.created && settled.presented,
				(L"GAP-21 settled 4th cycle: renderer must present cleanly\n" + settled.Tail()).c_str());
			Assert::IsTrue(settled.Logged("Re-base pending shader warm-up for "),
				(L"GAP-21 settled 4th cycle: RebaseWarmupJob must launch\n" + settled.Tail()).c_str());
			Assert::IsTrue(settled.Logged("Motion warm-up: compiling "),
				(L"GAP-21 settled 4th cycle: MotionWarmupJob must launch\n" + settled.Tail()).c_str());
			Assert::IsTrue(settled.Logged("Contrast-recovery warm-up: compiling "),
				(L"GAP-21 settled 4th cycle: ContrastRecoveryWarmupJob must launch\n" + settled.Tail()).c_str());
			Assert::IsTrue(settled.vramUsersAfterTeardown.ok,
				L"GAP-21 settled 4th cycle: VideoProcessorLibplaceboVramUsersCountsForTest export missing");
			Assert::AreEqual<size_t>(0, settled.vramUsersAfterTeardown.users,
				L"GAP-21 settled 4th cycle: VramUsers ledger must be empty after teardown");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(OnTimedVideoFrameQueueCapacityOverflowMergesDroppedGapsAndRecovers)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OnTimedVideoFrameQueueCapacityOverflowMergesDroppedGapsAndRecovers)
		{
			// GAP-22: live untimed OnVideoFrame queue capacity overflow (g_harnessQueueCapacity = 4, 5x burst
			// exercising LvrHostIngressAndQueue.cpp:541-626 VpQueueRules::MergeDroppedGap and "queue overflow drop",
			// followed by steady 1x recovery and rendered-output sample-range verification vs steady control).
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("OnTimedVideoFrameQueueCapacityOverflowMergesDroppedGapsAndRecovers")) return;

			g_harnessQueueCapacity = 4;

			struct LegOutcome
			{
				bool created = false;
				bool presented = false;
				std::vector<RunResult::TrendSample> trend;
				std::vector<std::string> log;
				std::string captureMeta;
				bool Logged(const std::string& needle) const
				{
					for (const std::string& line : log)
						if (line.find(needle) != std::string::npos) return true;
					return false;
				}
				std::wstring Tail() const
				{
					std::string text;
					for (size_t i = log.size() > 25 ? log.size() - 25 : 0; i < log.size(); ++i) text += log[i] + "\n";
					return std::wstring(text.begin(), text.end());
				}
			};

			auto runUntimedOverflowLeg = [&](bool injectBurst, bool warmupOnly = false) -> LegOutcome
			{
				LegOutcome out;
				{
					std::lock_guard<std::mutex> guard(g_logMutex);
					g_log.clear();
				}

				const std::string folder = Here();
				{
					const std::string cache = folder + "vp-harness-shader-cache";
					CreateDirectoryA(cache.c_str(), nullptr);
					CreateDirectoryA((cache + "\\vprenderer").c_str(), nullptr);
					CreateDirectoryA((cache + "\\vprenderer-beta").c_str(), nullptr);
					const std::wstring wCache(cache.begin(), cache.end());
					SetHarnessEnvironment(L"VP_TEST_SHADER_CACHE_DIR", &wCache);
				}

				const std::string cfgText =
					"[general]\npersist_profile_selection: false\n"
					"[vprenderer.input.low_latency]\nwhen: $source_rate > 0\ncapture_path: gpu\n"
					"[vprenderer]\n"
					"queue_timing_fixes: on\n"
					"interpolation_fill_gaps: on\n"
					"interpolation: auto\n"
					"dejudder_strength: 0.5\n"
					"[vprenderer.Default]\ndithering: off\ndeband: off\ntemporal_dither: off\n"
					"[vpv]\npipeline_original_pathway: off\n";

				// Strict LIFO order: declare state, ring, and buffers ABOVE RunResources so ~RunResources()
				// stops and destroys the renderer workers before freeing buffers/ring on any exit or throw.
				VideoStateComPtr state = new VideoState();
				state->valid = true;
				state->displayMode = std::make_shared<DisplayMode>(g_harnessWidth, g_harnessHeight, false, 24000, 1001);
				state->videoFrameEncoding = VideoFrameEncoding::V210;
				state->colorspace = ColorSpace::REC_709;
				state->eotf = EOTF::SDR;

				const size_t rowBytes = static_cast<size_t>(state->BytesPerRow());
				const size_t ringCount = 32;
				std::vector<std::vector<BYTE>> ring(ringCount, std::vector<BYTE>(static_cast<size_t>(state->BytesPerFrame())));
				std::vector<SourceBuffer> buffers(ringCount);
				for (size_t i = 0; i < ringCount; ++i)
					FillV210(ring[i], g_harnessWidth, g_harnessHeight, rowBytes, static_cast<int>(i));

				SettingsTestSupport::ScopedSplitConfigDir splitCfg(injectBurst ? "vp-gap22-burst" : "vp-gap22-ctrl", cfgText);
				Callback callback;
				Clock clock;
				RunResources resources;

				const bool betaFlavour = EnvIs("VP_TEST_HARNESS_BETA", "1");
				const std::string dllPath = SettingsTestSupport::ResolveBesideOrParent(
					folder, betaFlavour ? "vprenderer-beta\\VideoProcessorVPRendererBeta.dll" : "vprenderer\\VideoProcessorVPRenderer.dll");
				HMODULE dll = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
				resources.SetModule(dll);
				Assert::IsNotNull(dll, L"GAP-22: failed to load renderer DLL");
				using Create = IVideoRenderer* (__cdecl*)(IRendererCallback*, uint32_t, HWND, ITimingClock*, bool, size_t,
					VideoConversionOverride, const char*, VideoProcessorLibplaceboLogSink);
				using Destroy = void(__cdecl*)(IVideoRenderer*);
				const auto create = reinterpret_cast<Create>(GetProcAddress(dll, "VideoProcessorLibplaceboCreateRenderer"));
				const auto destroy = reinterpret_cast<Destroy>(GetProcAddress(dll, "VideoProcessorLibplaceboDestroyRenderer"));
				Assert::IsTrue(create && destroy, L"GAP-22: renderer factory exports missing");
				std::string attachReason;
				const bool attached = Vpv::PluginGuard::Check(dll, attachReason) && Vpv::PluginGuard::Attach(dll, attachReason);
				Assert::IsTrue(attached, HarnessWide("GAP-22: PluginGuard attach failed: " + attachReason).c_str());

				WNDCLASSA wc{};
				wc.lpfnWndProc = DefWindowProcA;
				wc.hInstance = GetModuleHandleA(nullptr);
				wc.lpszClassName = "VpCaptureHarness";
				RegisterClassA(&wc);
				const int screenW = GetSystemMetrics(SM_CXSCREEN), screenH = GetSystemMetrics(SM_CYSCREEN);
				const int winW = g_harnessWindowWidth, winH = g_harnessWindowHeight;
				HWND hwnd = CreateWindowExA(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TRANSPARENT,
					wc.lpszClassName, "VP GAP-22 untimed overflow", WS_POPUP,
					(std::max)(0, screenW - winW), (std::max)(0, screenH - winH),
					winW, winH, nullptr, nullptr, wc.hInstance, nullptr);
				resources.SetWindow(hwnd);
				Assert::IsNotNull(hwnd, L"GAP-22: CreateWindowExA failed");
				ShowWindow(hwnd, SW_SHOWNOACTIVATE);

				IVideoRenderer* renderer = create(&callback, 1, hwnd, &clock, true, g_harnessQueueCapacity,
					VideoConversionOverride::VIDEOCONVERSION_NONE, splitCfg.hostPath.c_str(), &CaptureLog);
				out.created = renderer != nullptr;
				resources.SetRenderer(renderer, destroy);
				Assert::IsNotNull(renderer, L"GAP-22: renderer creation failed");

				renderer->OnVideoState(state);
				{
					struct LatchReset
					{
						LatchReset() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
						~LatchReset() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
					} unlatched;
					ConfigFile profileConfig;
					UnifiedProfileRuntime::Runtime runtime;
					std::string err;
					Assert::IsTrue(profileConfig.Load(splitCfg.hostPath, ConfigFile::ReadPolicy::Fresh),
						L"GAP-22: failed to load profileConfig");
					Assert::IsTrue(runtime.Initialize(profileConfig, {}, err),
						HarnessWide("GAP-22: UnifiedProfileRuntime::Initialize failed: " + err).c_str());
					const auto snap = runtime.GetSnapshot();
					Assert::IsTrue(static_cast<bool>(snap), L"GAP-22: runtime snapshot missing");
					{
						CString activeState;
						bool restart = false, live = false;
						renderer->ApplyApplicationState(*snap, activeState, restart, live);
					}
				}
				renderer->Build();
				const double monitorHz = ExactMonitorHz();
				renderer->SetRenderLoadDisplayRefreshRate(monitorHz);
				renderer->SetQueueFramePolicy(2, 2, true);
				renderer->Start();
				resources.Started();

				const auto steadyPeriod = std::chrono::microseconds(41708);
				const double ticksPerUs = static_cast<double>(clock.TimingClockTicksPerSecond()) / 1e6;
				const timingclocktime_t startTicks = clock.TimingClockNow();
				const auto runStart = std::chrono::steady_clock::now();

				bool stallInjected = false;
				bool captureAccepted = false;
				double nextCaptureTry = 2.6;
				auto findCaptureMeta = []() -> std::string
				{
					std::lock_guard<std::mutex> guard(g_logMutex);
					std::string found;
					for (const std::string& line : g_log)
					{
						const size_t at = line.find("Rendered-output capture complete");
						const size_t m = line.find("metadata=");
						if (at != std::string::npos && m != std::string::npos)
						{
							const size_t end = line.find(" raw_bytes=", m);
							found = line.substr(m + 9, end == std::string::npos ? std::string::npos : end - m - 9);
						}
					}
					return found;
				};

				for (int n = 0;; ++n)
				{
					const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - runStart).count();
					if (warmupOnly)
					{
						if ((renderer->HasPresentedLiveFrame() && elapsed >= 1.2) || elapsed >= 6.0)
							break;
					}
					else if (elapsed >= 3.8 && (!captureAccepted || !findCaptureMeta().empty() || elapsed >= 8.0))
					{
						break;
					}

					// At t >= 1.0 s on the overflow leg, simulate a 375 ms (< 0.5 s fresh-arrival window) host DMA stall
					// followed by a back-to-back burst flush of the accumulated hardware-timestamped frames into the 4-slot queue.
					if (!warmupOnly && injectBurst && !stallInjected && elapsed >= 1.0)
					{
						stallInjected = true;
						std::this_thread::sleep_for(std::chrono::milliseconds(375));
					}

					const double nowElapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - runStart).count();
					if (!warmupOnly && !captureAccepted && nowElapsed >= nextCaptureTry)
					{
						CString capStatus;
						if (renderer->RequestRenderedOutputCapture(capStatus))
							captureAccepted = true;
						else
							nextCaptureTry = nowElapsed + 0.25;
					}

					const size_t slot = static_cast<size_t>(n % ringCount);
					const int64_t scheduledUs = std::chrono::duration_cast<std::chrono::microseconds>(steadyPeriod * n).count();
					const timingclocktime_t stamp = startTicks + static_cast<timingclocktime_t>(static_cast<double>(scheduledUs) * ticksPerUs);
					VideoFrame vf(ring[slot].data(), static_cast<uint64_t>(n + 1), stamp, &buffers[slot], stamp);
					renderer->OnVideoFrame(vf);

					MSG msg;
					while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageA(&msg); }

					const double sampleElapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - runStart).count();
					out.trend.push_back({ sampleElapsed, renderer->ExitLatencyMs(),
						renderer->GetFrameQueueSize(), renderer->DroppedFrameCount() });

					const auto nextScheduled = runStart + steadyPeriod * (n + 1);
					const auto nowTp = std::chrono::steady_clock::now();
					if (injectBurst && stallInjected && nowTp > nextScheduled)
						;   // Flush accumulated post-stall burst frames back-to-back so Windows 15.6 ms timer quantization cannot drain the 4-slot queue before overflow.
					else
						std::this_thread::sleep_until(nextScheduled);
				}

				if (captureAccepted)
				{
					const auto waitUntil = std::chrono::steady_clock::now() + std::chrono::seconds(8);
					while (std::chrono::steady_clock::now() < waitUntil)
					{
						out.captureMeta = findCaptureMeta();
						if (!out.captureMeta.empty()) break;
						MSG msg;
						while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageA(&msg); }
						std::this_thread::sleep_for(std::chrono::milliseconds(20));
					}
				}

				out.presented = renderer->HasPresentedLiveFrame();
				resources.ReleaseRenderer();
				resources.Release();
				{
					std::lock_guard<std::mutex> guard(g_logMutex);
					out.log = g_log;
				}
				return out;
			};

			// Pre-warm vp-harness-shader-cache once so the steady control leg runs without cold-compile drops.
			(void)runUntimedOverflowLeg(false, /*warmupOnly=*/true);

			// Control leg: steady 1x untimed OnVideoFrame pacing.
			const LegOutcome ctrl = runUntimedOverflowLeg(false);
			Assert::IsTrue(ctrl.created && ctrl.presented,
				(L"GAP-22 control: steady untimed leg must present\n" + ctrl.Tail()).c_str());
			const uint64_t ctrlDrops = ctrl.trend.empty() ? 0ULL : ctrl.trend.back().dropped;

			// Overflow leg: 5x untimed OnVideoFrame burst into capacity-4 queue followed by steady 1x recovery.
			const LegOutcome burst = runUntimedOverflowLeg(true);
			Assert::IsTrue(burst.created && burst.presented,
				(L"GAP-22 overflow: burst leg must recover and present\n" + burst.Tail()).c_str());
			Assert::IsFalse(burst.trend.empty(), L"GAP-22 overflow: trend samples must be recorded");

			uint64_t burstDrops = 0;
			uint64_t steadyFirstDrops = 0, steadyLastDrops = 0;
			bool haveSteadyFirst = false;
			size_t steadySamples = 0;
			size_t maxSteadyQueueDepth = 0;
			double maxSteadyLatencyMs = 0.0;
			for (const RunResult::TrendSample& s : burst.trend)
			{
				if (s.dropped > burstDrops) burstDrops = s.dropped;
				if (s.seconds >= 2.2)
				{
					if (!haveSteadyFirst) { steadyFirstDrops = s.dropped; haveSteadyFirst = true; }
					steadyLastDrops = s.dropped;
					++steadySamples;
					if (s.queueDepth > maxSteadyQueueDepth) maxSteadyQueueDepth = s.queueDepth;
					if (s.exitLatencyMs > maxSteadyLatencyMs) maxSteadyLatencyMs = s.exitLatencyMs;
				}
			}
			Logger::WriteMessage(("GAP-22 untimed drops: ctrl=" + std::to_string(ctrlDrops) +
				" burst=" + std::to_string(burstDrops) +
				" steadyDelta=" + std::to_string(steadyLastDrops - steadyFirstDrops) +
				" steadySamples=" + std::to_string(steadySamples) +
				" maxSteadyQ=" + std::to_string(maxSteadyQueueDepth) +
				" maxSteadyLatMs=" + std::to_string(maxSteadyLatencyMs) + "\n").c_str());

			Assert::IsTrue(burstDrops > 0,
				(L"GAP-22 overflow: 5x untimed burst into capacity-4 queue must trigger DroppedFrameCount() > 0\n" + burst.Tail()).c_str());
			Assert::IsTrue(burstDrops > ctrlDrops,
				HarnessWide("GAP-22 overflow: burst drops (" + std::to_string(burstDrops) +
					") must exceed steady control drops (" + std::to_string(ctrlDrops) + ")").c_str());
			Assert::IsTrue(burst.Logged("Alpha queue hard overflow:"),
				(L"GAP-22 overflow: OnVideoFrame capacity overflow must log 'Alpha queue hard overflow:'\n" + burst.Tail()).c_str());
			Assert::IsTrue(burst.Logged("queue overflow drop"),
				(L"GAP-22 overflow: OnFrameEnqueued MergeDroppedGap must propagate 'queue overflow drop'\n" + burst.Tail()).c_str());
			Assert::IsTrue(steadySamples > 0, L"GAP-22 overflow: steady recovery phase must record samples");
			Assert::IsTrue(steadyLastDrops >= steadyFirstDrops && (steadyLastDrops - steadyFirstDrops) <= 1ULL,
				HarnessWide("GAP-22 overflow: monotonic recovery expected drop plateau in steady phase, delta=" +
					std::to_string(steadyLastDrops - steadyFirstDrops)).c_str());
			Assert::IsTrue(maxSteadyQueueDepth <= g_harnessQueueCapacity + 1,
				HarnessWide("GAP-22 overflow: steady queue depth exceeded capacity bound: " +
					std::to_string(maxSteadyQueueDepth)).c_str());
			Assert::IsTrue(std::isfinite(maxSteadyLatencyMs) && maxSteadyLatencyMs >= 0.0 && maxSteadyLatencyMs < 2000.0,
				HarnessWide("GAP-22 overflow: steady exit latency out of nominal range: " +
					std::to_string(maxSteadyLatencyMs)).c_str());

			// Verify rendered pixel sample-range preservation in steady recovery vs steady control.
			Assert::IsFalse(ctrl.captureMeta.empty() || burst.captureMeta.empty(),
				(L"GAP-22: steady recovery rendered-output capture must complete\n" + burst.Tail()).c_str());
			int cw = 0, ch = 0, bw = 0, bh = 0;
			const std::vector<int> ctrlCodes = LoadCaptureCodesExact(ctrl.captureMeta, cw, ch);
			const std::vector<int> burstCodes = LoadCaptureCodesExact(burst.captureMeta, bw, bh);
			Assert::IsTrue(!ctrlCodes.empty() && !burstCodes.empty() && cw == bw && ch == bh,
				L"GAP-22: control and recovered burst captures must be readable and match dimensions");
			auto computeRangeAndMean = [](const std::vector<int>& codes, int& outMin, int& outMax, double& outMean)
			{
				outMin = 10000;
				outMax = -10000;
				double sum = 0.0;
				for (int v : codes)
				{
					if (v < outMin) outMin = v;
					if (v > outMax) outMax = v;
					sum += v;
				}
				outMean = codes.empty() ? 0.0 : (sum / static_cast<double>(codes.size()));
			};
			int ctrlMin = 0, ctrlMax = 0, burstMin = 0, burstMax = 0;
			double ctrlMean = 0.0, burstMean = 0.0;
			computeRangeAndMean(ctrlCodes, ctrlMin, ctrlMax, ctrlMean);
			computeRangeAndMean(burstCodes, burstMin, burstMax, burstMean);
			Logger::WriteMessage(("GAP-22 sample range: ctrl=[" + std::to_string(ctrlMin) + ".." + std::to_string(ctrlMax) +
				" mean=" + std::to_string(ctrlMean) + "] burst=[" + std::to_string(burstMin) + ".." + std::to_string(burstMax) +
				" mean=" + std::to_string(burstMean) + "]\n").c_str());
			Assert::IsTrue(burstMin >= 0 && burstMax <= 1023 && (burstMax - burstMin) > 200,
				HarnessWide("GAP-22: recovered burst output lost nominal 10-bit contrast range: [" +
					std::to_string(burstMin) + ".." + std::to_string(burstMax) + "]").c_str());
			Assert::IsTrue(std::abs(burstMin - ctrlMin) <= 4 && std::abs(burstMax - ctrlMax) <= 4 &&
				std::abs(burstMean - ctrlMean) <= 2.0,
				HarnessWide("GAP-22: recovered burst sample range diverged from steady control (ctrl mean=" +
					std::to_string(ctrlMean) + ", burst mean=" + std::to_string(burstMean) + ")").c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(NlsHookRetryWithdrawOnlyPreservesSiblingHooksAndClearsGeometryFallbackOnOff)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NlsHookRetryWithdrawOnlyPreservesSiblingHooksAndClearsGeometryFallbackOnOff)
		{
			// GAP-23: end-to-end NLS safe-fit retry under vp_nls + chromatic R<->B swap .cube 3D LUT +
			// temporal_dither: sigma_delta ("Temporal sigma-delta.glsl") + live GPU Activity Toast overlay.
			// Verifies WithdrawOnly preserves the R<->B 3D LUT, ActivityToastGpu::ReattachOnRetry preserves
			// the live toast overlay across NLS retry, exact fallback ID "geometry" engages (zero "dither" fallback),
			// and switching to nls.off clears "geometry" to "Fallbacks engaged: none".
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("NlsHookRetryWithdrawOnlyPreservesSiblingHooksAndClearsGeometryFallbackOnOff")) return;

			char tmpBase[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, tmpBase);
			const std::string workDir = std::string(tmpBase) + "vp-gap23-nls-retry-" +
				std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64());
			struct ScopedTempWorkDir
			{
				std::string path;
				explicit ScopedTempWorkDir(const std::string& p) : path(p)
				{
					RemoveFolderTree(path);
					CreateDirectoryA(path.c_str(), nullptr);
					CreateDirectoryA((path + "\\shaders").c_str(), nullptr);
				}
				~ScopedTempWorkDir() noexcept { RemoveFolderTree(path); }
			} tempWorkDir(workDir);

			// 1. Write a 17x17x17 chromatic R <-> B swap .cube 3D LUT.
			const std::string cubePath = workDir + "\\rb_swap.cube";
			{
				std::ofstream lut(cubePath, std::ios::binary | std::ios::trunc);
				Assert::IsTrue(lut.is_open(), L"GAP-23: failed to create R<->B .cube LUT");
				lut << "TITLE \"GAP-23 R-B Swap\"\nLUT_3D_SIZE 17\n";
				for (int b = 0; b < 17; ++b)
				{
					for (int g = 0; g < 17; ++g)
					{
						for (int r = 0; r < 17; ++r)
						{
							const double rf = static_cast<double>(r) / 16.0;
							const double gf = static_cast<double>(g) / 16.0;
							const double bf = static_cast<double>(b) / 16.0;
							char line[96];
							snprintf(line, sizeof(line), "%.6f %.6f %.6f\n", bf, gf, rf);
							lut << line;
						}
					}
				}
			}

			// 2. Stage all bundled production .glsl shaders with verbatim filenames (including "Temporal sigma-delta.glsl",
			// "SDR tone shape.glsl", "DV trims.glsl", etc.) into tempWorkDir so zero sibling shader fallback ever latches.
			const char* const bundledGlslFiles[] = {
				"Temporal sigma-delta.glsl",
				"SDR tone shape.glsl",
				"DV trims.glsl",
				"LED compensation.glsl",
				"SSimDownscaler.glsl",
				"SSimSuperRes.glsl",
				"CfL_Prediction.glsl",
				"NLS.glsl",
				"NLSPlus.glsl",
				"vp_NLSPlus.glsl",
				"vp_cam16_appearance.glsl",
				"vp_dm_pre_deband.glsl"
			};
			for (const char* glslName : bundledGlslFiles)
			{
				const std::string srcPath = SettingsTestSupport::ResolveBesideOrParent(Here(), std::string("shaders\\") + glslName);
				std::ifstream in(srcPath, std::ios::binary);
				const bool isRequiredCore = (std::strcmp(glslName, "Temporal sigma-delta.glsl") == 0) ||
					(std::strcmp(glslName, "SDR tone shape.glsl") == 0) ||
					(std::strcmp(glslName, "DV trims.glsl") == 0);
				if (isRequiredCore)
					Assert::IsTrue(in.is_open(), HarnessWide(std::string("GAP-23: missing bundled shader ") + glslName).c_str());
				if (in.is_open())
				{
					const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
					if (isRequiredCore)
						Assert::IsFalse(bytes.empty(), HarnessWide(std::string("GAP-23: empty bundled shader ") + glslName).c_str());
					for (const std::string& rel : { std::string("\\") + glslName, std::string("\\shaders\\") + glslName })
					{
						std::ofstream out(workDir + rel, std::ios::binary | std::ios::trunc);
						Assert::IsTrue(out.is_open(), HarnessWide("GAP-23: failed to stage " + rel).c_str());
						out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
					}
				}
			}

			// 3. Overwrite vp_NLS.glsl in tempWorkDir with a syntactically valid mpv header whose hook() body triggers
			// a GLSL compile error so pl_mpv_user_shader_parse succeeds and pl_render_image triggers NLS safe-fit retry.
			const std::string brokenNlsGlsl =
				"//!PARAM stretch_ratio\n//!TYPE DYNAMIC float\n//!MINIMUM 1.0\n//!MAXIMUM 1.5\n1.0\n\n"
				"//!PARAM warp_axis\n//!TYPE DYNAMIC float\n//!MINIMUM 0.0\n//!MAXIMUM 1.0\n0.0\n\n"
				"//!PARAM sampling\n//!TYPE DYNAMIC float\n//!MINIMUM 0.0\n//!MAXIMUM 1.0\n1.0\n\n"
				"//!PARAM active_lo\n//!TYPE DYNAMIC float\n//!MINIMUM 0.0\n//!MAXIMUM 1.0\n0.0\n\n"
				"//!PARAM active_hi\n//!TYPE DYNAMIC float\n//!MINIMUM 0.0\n//!MAXIMUM 1.0\n1.0\n\n"
				"//!HOOK MAIN\n//!BIND HOOKED\n//!DESC GAP-23 Forced NLS Retry Probe\n"
				"vec4 hook() { return gap23_undefined_nls_symbol_forces_retry(); }\n";
			for (const std::string& rel : { std::string("\\vp_NLS.glsl"), std::string("\\shaders\\vp_NLS.glsl") })
			{
				std::ofstream out(workDir + rel, std::ios::binary | std::ios::trunc);
				Assert::IsTrue(out.is_open(), L"GAP-23: failed to write probe vp_NLS.glsl");
				out << brokenNlsGlsl;
			}

			// 4. Build a strong-Red Rec.709 V210 still frame (R=0.85, G=0.15, B=0.15 -> Y=326, Cb=440, Cr=826).
			// With R<->B 3D LUT preserved across NLS retry, rendered center pixels flip to strong Blue (meanB > meanR + 100).
			VideoStateComPtr st = new VideoState();
			st->valid = true;
			st->displayMode = std::make_shared<DisplayMode>(g_harnessWidth, g_harnessHeight, false, 60000, 1001);
			st->videoFrameEncoding = VideoFrameEncoding::V210;
			const size_t rowBytes = static_cast<size_t>(st->BytesPerRow());
			std::vector<BYTE> redFrame(static_cast<size_t>(st->BytesPerFrame()), 0);
			const uint32_t Y = 326u, Cb = 440u, Cr = 826u;
			for (int y = 0; y < g_harnessHeight; ++y)
			{
				uint32_t* row = reinterpret_cast<uint32_t*>(redFrame.data() + rowBytes * static_cast<size_t>(y));
				for (int pack = 0; pack < (g_harnessWidth + 5) / 6; ++pack)
				{
					row[pack * 4 + 0] = Cb | (Y << 10) | (Cr << 20);
					row[pack * 4 + 1] = Y | (Cb << 10) | (Y << 20);
					row[pack * 4 + 2] = Cr | (Y << 10) | (Cb << 20);
					row[pack * 4 + 3] = Y | (Cr << 10) | (Y << 20);
				}
			}
			g_harnessDvFrames = { redFrame };
			g_harnessApplySnapshot = true;
			// Start with NLS unselected so we first upload and attach a live Activity Toast GPU overlay,
			// then select nls.standard so the NLS compile-retry frame genuinely exercises ActivityToastGpu::ReattachOnRetry.
			g_harnessShaderProfiles.clear();
			const std::wstring wWorkDir(workDir.begin(), workDir.end());
			SetHarnessEnvironment(L"VP_TEST_SHADER_DIR", &wWorkDir);

			const int kToastW = 64, kToastH = 32;
			const std::vector<uint32_t> toastBgra(static_cast<size_t>(kToastW * kToastH), 0xFF00FF00u); // Opaque pure Green (BGRA)

			const std::string extra =
				"[vprenderer.viewport]\nscreen_aspect: 2.35:1\n"
				"[vprenderer.color.Rec709]\n"
				"calibration_lut_enabled: true\n"
				"calibration_lut_bt709: " + cubePath + "\n"
				"calibration_lut_p3_d65: " + cubePath + "\n"
				"calibration_lut_bt2020: " + cubePath + "\n"
				"[vprenderer.Default]\n"
				"dithering: off\ndeband: off\ntemporal_dither: sigma_delta\n"
				"[vpv]\n"
				"calibration_lut_stage: auto\n"
				"activity_toast: brief\nactivity_toast_corner: bottom-left\nactivity_toast_seconds: 5\n"
				"[shader.nls]\nlabel: Off\n"
				"[shader.nls.standard]\nshader_type: nls\nlabel: Nonlinear Stretch\nstage: pre_resize\norder: 10\nglsl_file: NLS.glsl\nquality: high\n"
				"geometry: classic\nstrength: 1.0\ncurve: 2.0\ntolerance_percent: 5\nmax_stretch_ratio: 1.4\naspect_direction: narrower_only\n"
				"vprenderer_max_crop_percent: 0\nvprenderer_crop_preference: preserve_image\n";

			bool toastPushed = false;
			bool toastArmedBeforeNls = false;
			bool nlsSelectedLive = false;
			double nlsSelectedAt = -1.0;
			bool switchedToNlsOff = false;
			std::string fallbacksDuringNls;

			FramePlan plan;
			plan.captureAtSeconds = 4.2;   // updated relative to nlsSelectedAt once toast arms (strictly > 3.0s fallback)
			plan.retryRefusedCapture = true;
			plan.step = [](int) { return FrameStep{ true, 0, 0 }; };
			plan.tick = [&](IVideoRenderer& renderer, double t)
			{
				if (!toastPushed)
				{
					toastPushed = VpvCalls::SetActivityToastOverlay(&renderer, toastBgra.data(),
						kToastW, kToastH, kToastW * 4, static_cast<int>(VpvActivityToast::Corner::BottomLeft));
				}
				if (toastPushed && !nlsSelectedLive && t >= 0.7)
				{
					VpvActivityToast::LiveActivitySnapshot toastSnap;
					if (VpvCalls::GetActivityToastSnapshot(&renderer, toastSnap) && toastSnap.active)
						toastArmedBeforeNls = true;
					if (toastArmedBeforeNls || t >= 3.0)
					{
						nlsSelectedLive = true;
						nlsSelectedAt = t;
						plan.captureAtSeconds = t + 1.2;
						VpvCalls::SetActivityToastOverlay(&renderer, toastBgra.data(),
							kToastW, kToastH, kToastW * 4, static_cast<int>(VpvActivityToast::Corner::BottomLeft));
						CString activeShaders;
						bool restart = false;
						renderer.SelectShaderProfiles({ "nls.standard" }, activeShaders, restart);
					}
				}
				if (nlsSelectedLive && !switchedToNlsOff && nlsSelectedAt >= 0.0 && t >= nlsSelectedAt + 2.1)
				{
					switchedToNlsOff = true;
					CString fb;
					if (VpvCalls::GetFallbacksStatus(&renderer, fb))
						fallbacksDuringNls = CStringA(fb).GetString();
					CString activeShaders;
					bool restart = false;
					renderer.SelectShaderProfiles({}, activeShaders, restart);
				}
			};

			const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 7.2, false, extra, false, &plan);
			Logger::WriteMessage(("GAP-23 toastPushed=" + std::string(toastPushed ? "1" : "0") +
				" toastArmed=" + std::string(toastArmedBeforeNls ? "1" : "0") +
				" fallbacksDuringNls='" + fallbacksDuringNls +
				"' final='" + r.fallbacksStatus + "'\n").c_str());

			Assert::IsTrue(r.created && r.presented,
				(L"GAP-23: renderer must survive NLS retry and present\n" + r.Tail()).c_str());
			Assert::IsTrue(toastPushed && toastArmedBeforeNls,
				(L"GAP-23: IVpvActivityToast overlay must be pushed and armed on live frames before NLS retry\n" + r.Tail()).c_str());
			Assert::IsFalse(r.Logged("Activity toast: GPU overlay texture upload failed"),
				(L"GAP-23: ActivityToastGpu texture upload must succeed\n" + r.Tail()).c_str());

			Assert::IsTrue(fallbacksDuringNls.find("Fallbacks engaged: ") != std::string::npos,
				(HarnessWide("GAP-23: expected valid 'Fallbacks engaged: ' heading during NLS retry, got '" +
					fallbacksDuringNls + "'\n") + r.Tail()).c_str());
			const std::vector<std::string> duringIds = FallbackStatus::Ids(fallbacksDuringNls);
			const auto hasId = [](const std::vector<std::string>& ids, const char* want) {
				return std::find(ids.begin(), ids.end(), std::string(want)) != ids.end();
			};
			const bool engagedExactGeometry =
				hasId(duringIds, "geometry") ||
				r.LoggedOnOneLine("Fallbacks engaged: ", "geometry (");
			Assert::IsTrue(engagedExactGeometry,
				(HarnessWide("GAP-23: expected exact fallback ID 'geometry' during NLS retry, got '" +
					fallbacksDuringNls + "'\n") + r.Tail()).c_str());
			Assert::IsFalse(hasId(duringIds, "geometry safe-fit") || fallbacksDuringNls.find("geometry safe-fit") != std::string::npos,
				HarnessWide("GAP-23: fallback ID must be 'geometry', not 'geometry safe-fit': " + fallbacksDuringNls).c_str());
			Assert::IsFalse(hasId(duringIds, "dither") || fallbacksDuringNls.find("dither (") != std::string::npos,
				HarnessWide("GAP-23: 'Temporal sigma-delta.glsl' must load without 'dither' fallback, got: " + fallbacksDuringNls).c_str());

			// Verify captured center pixels retain the R <-> B 3D LUT swap (WithdrawOnly preserved sibling hooks)
			// and bottom-left quadrant renders the reattached pure-Green Activity Toast overlay.
			Assert::IsFalse(r.captureMetadata.empty(),
				(L"GAP-23: capture during NLS retry missing\n" + r.Tail()).c_str());
			int w = 0, h = 0;
			const std::vector<int> codes = LoadCaptureCodesExact(r.captureMetadata, w, h);
			Assert::IsFalse(codes.empty(), L"GAP-23: capture codes unreadable");
			double sumR = 0.0, sumB = 0.0;
			long long count = 0;
			for (int y = h / 3; y < (h * 2) / 3; y += 2)
			{
				for (int x = w / 3; x < (w * 2) / 3; x += 2)
				{
					const size_t idx = (static_cast<size_t>(y) * w + x) * 3;
					sumR += codes[idx];
					sumB += codes[idx + 2];
					++count;
				}
			}
			const double meanR = count > 0 ? sumR / static_cast<double>(count) : 0.0;
			const double meanB = count > 0 ? sumB / static_cast<double>(count) : 0.0;
			long long toastGreenPixels = 0;
			for (int y = h / 2; y < h; ++y)
			{
				for (int x = 0; x < w / 2; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * w + x) * 3;
					if (codes[idx + 1] > 600 && codes[idx + 1] > codes[idx + 2] + 200)
						++toastGreenPixels;
				}
			}
			Logger::WriteMessage(("GAP-23 center RGB after NLS retry: meanR=" + std::to_string(meanR) +
				" meanB=" + std::to_string(meanB) + " toastGreenPixels=" + std::to_string(toastGreenPixels) + "\n").c_str());
			Assert::IsTrue(meanB > meanR + 100.0,
				HarnessWide("GAP-23: R<->B 3D LUT swap lost during NLS retry WithdrawOnly (meanR=" +
					std::to_string(meanR) + ", meanB=" + std::to_string(meanB) + ")").c_str());
			Assert::IsTrue(toastGreenPixels >= 100,
				HarnessWide("GAP-23: bottom-left pure-Green Activity Toast overlay missing after NLS retry, greenPixels=" +
					std::to_string(toastGreenPixels)).c_str());

			// Verify switching to nls.off returned a valid fallbacks heading and cleared all NLS / geometry / dither-shader
			// fallback entries cleanly (other structural VP-V status items such as Stable-7.360 float16 or non-NVIDIA HDMI depth remain visible on VP-V).
			Assert::IsTrue(r.fallbacksStatus.find("Fallbacks engaged: ") != std::string::npos,
				HarnessWide("GAP-23: expected valid 'Fallbacks engaged: ' heading after nls.off, got: " + r.fallbacksStatus).c_str());
			const std::vector<std::string> finalIds = FallbackStatus::Ids(r.fallbacksStatus);
			Assert::IsFalse(hasId(finalIds, "geometry") || hasId(finalIds, "geometry safe-fit") ||
				hasId(finalIds, "vp_nls_shader") || hasId(finalIds, "dither") ||
				r.fallbacksStatus.find("geometry (") != std::string::npos ||
				r.fallbacksStatus.find("geometry safe-fit") != std::string::npos ||
				r.fallbacksStatus.find("NLS safe fit") != std::string::npos ||
				r.fallbacksStatus.find("vp_nls_shader") != std::string::npos ||
				r.fallbacksStatus.find("dither (") != std::string::npos,
				HarnessWide("GAP-23: switching to nls.off must clear all NLS/geometry/dither-shader fallback entries, got: " + r.fallbacksStatus).c_str());
		}

	private:
		// X1 helpers: one capture's sidecar facts, and one smooth-motion run with a capture asked for at every draw.
		struct A1Capture
		{
			std::string json;
			unsigned long long sequence = 0;
			long long sampleDepth = -1, colorDepth = -1, bitShift = -1;
			std::string levels;
		};
		struct A1RepeatRun
		{
			std::string name;
			RunResult r;
			std::vector<A1Capture> captures;
			unsigned long long reusedOutputs = 0;   // Bill's "reused_outputs" (restored uploads), summed over the run's log
			size_t repeatedCaptures = 0;            // captures of a source frame that an earlier capture already showed
		};

		static bool A1SameRepr(const A1Capture& a, const A1Capture& b)
		{
			return a.sampleDepth == b.sampleDepth && a.colorDepth == b.colorDepth && a.bitShift == b.bitShift && a.levels == b.levels;
		}

		static std::string A1Describe(const A1Capture& c)
		{
			return "source " + std::to_string(c.sequence) + " depth " + std::to_string(c.sampleDepth) + "/" + std::to_string(c.colorDepth) +
				" shift " + std::to_string(c.bitShift) + " levels " + c.levels;
		}

		// A number field of a sidecar's text (-1 when missing).
		static long long A1JsonNumber(const std::string& text, const std::string& field)
		{
			const std::string key = "\"" + field + "\": ";
			const size_t k = text.find(key);
			return k == std::string::npos ? -1 : std::atoll(text.c_str() + k + key.size());
		}

		static std::string A1JsonText(const std::string& text, const std::string& field)
		{
			const std::string key = "\"" + field + "\": \"";
			const size_t k = text.find(key);
			if (k == std::string::npos)
				return std::string();
			const size_t end = text.find('"', k + key.size());
			return end == std::string::npos ? std::string() : text.substr(k + key.size(), end - k - key.size());
		}

		static A1Capture A1ReadCapture(const std::string& json)
		{
			A1Capture c;
			c.json = json;
			std::ifstream in(std::wstring(json.begin(), json.end()));
			const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
			const long long sequence = A1JsonNumber(text, "source_sequence");
			c.sequence = sequence < 0 ? 0 : static_cast<unsigned long long>(sequence);
			c.sampleDepth = A1JsonNumber(text, "source_sample_depth");
			c.colorDepth = A1JsonNumber(text, "source_color_depth");
			c.bitShift = A1JsonNumber(text, "source_bit_shift");
			c.levels = A1JsonText(text, "source_levels");
			return c;
		}

		// Bill's per-interval "reused_outputs" line is an enhanced-log line: switched on in the loaded renderer DLL for the run.
		static void A1SetRendererEnhancedLogging(bool on)
		{
			HMODULE dll = GetModuleHandleA("VideoProcessorVPRendererBeta.dll");
			if (!dll)
				dll = GetModuleHandleA("VideoProcessorVPRenderer.dll");
			const FARPROC proc = dll ? GetProcAddress(dll, VP_LIBPLACEBO_ENHANCED_LOG_EXPORT) : nullptr;
			if (proc)
				reinterpret_cast<VideoProcessorLibplaceboSetEnhancedLoggingFn>(proc)(on);
		}

		static A1RepeatRun A1RunRepeats(VideoFrameEncoding e, const std::string& ingest, const std::string& name)
		{
			// 0.4 x the display rate: 2.5 outputs per source frame, so most draws are repeats (no fixed rate).
			const double sourceHz = HarnessMonitorHz() * 0.4;
			FramePlan plan = RatePlan(sourceHz);
			plan.step = [](int) { return FrameStep{ true, 0, 0 }; };   // a still picture: every output shows the same codes
			// The window starts where the INA2 still runs capture (start-up and shader compiles done) and lasts 1 s.
			const double windowStart = 2.5, windowEnd = 3.5;
			// One tick per source frame; each asks again for 0.6 of a source period, so any draw in the window may take one.
			const auto pollFor = std::chrono::microseconds(static_cast<int64_t>(0.6e6 / sourceHz));
			struct ScopedA1EnhancedLoggingReset
			{
				~ScopedA1EnhancedLoggingReset() { A1SetRendererEnhancedLogging(false); }
			} enhancedLoggingResetGuard;
			bool enhancedSet = false;
			plan.tick = [&](IVideoRenderer& renderer, double t)
			{
				if (!enhancedSet)
				{
					A1SetRendererEnhancedLogging(true);
					enhancedSet = true;
				}
				if (t < windowStart || t >= windowEnd)
					return;
				const auto until = std::chrono::steady_clock::now() + pollFor;
				do
				{
					CString status;
					renderer.RequestRenderedOutputCapture(status);   // refused while one is queued: one capture per draw at most
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				} while (std::chrono::steady_clock::now() < until);
			};
			const std::string extra = ingest + Ina2Quiet() + "[vprenderer.motion]\nmotion_engine: smooth_motion\nsmooth_motion: always\n";
			A1RepeatRun run;
			run.name = name;
			// Run at least 8.0 s so Bill's 5.0 s Monitoring telemetry interval flushes Alpha source upload
			// diagnostic even after ~1.1 s cold GPU unpack shader compilation on r210 ingest on.
			run.r = Run(e, "standard", (std::max)(windowEnd + 1.0, 8.0), true, extra, false, &plan);
			std::set<unsigned long long> seen;
			const std::string reusedKey = "reused_outputs=";
			for (const std::string& line : run.r.log)
			{
				const size_t reused = line.find("Alpha source upload diagnostic:") == std::string::npos ? std::string::npos : line.find(reusedKey);
				if (reused != std::string::npos)
					run.reusedOutputs += std::strtoull(line.c_str() + reused + reusedKey.size(), nullptr, 10);
				const size_t done = line.find("Rendered-output capture complete");
				const size_t m = done == std::string::npos ? std::string::npos : line.find("metadata=", done);
				if (m == std::string::npos)
					continue;
				const size_t end = line.find(" raw_bytes=", m);
				const A1Capture c = A1ReadCapture(line.substr(m + 9, end == std::string::npos ? std::string::npos : end - m - 9));
				if (!seen.insert(c.sequence).second)
					++run.repeatedCaptures;
				run.captures.push_back(c);
			}
			Logger::WriteMessage(("X1 " + name + ": captures " + std::to_string(run.captures.size()) + ", of a source frame already captured " +
				std::to_string(run.repeatedCaptures) + ", Bill's restored uploads " + std::to_string(run.reusedOutputs) + "\n").c_str());
			return run;
		}

		// The premise of every X1 run: smooth motion drew repeats, Bill restored uploads, and repeats were captured.
		static void A1AssertRepeatsSampled(const A1RepeatRun& run)
		{
			Assert::IsTrue(run.r.presented, (HarnessWide(run.name + ": frames presented\n") + run.r.Tail()).c_str());
			Assert::IsTrue(run.r.Logged("Motion engine: libplacebo smooth motion"),
				(HarnessWide(run.name + ": smooth motion is the engine\n") + run.r.Tail()).c_str());
			Assert::IsTrue(run.reusedOutputs > 0, (HarnessWide(run.name + ": Bill's SourceUploadBatch restored uploads (reused_outputs > 0)\n") +
				run.r.Tail()).c_str());
			Assert::IsTrue(run.captures.size() >= 2 && run.repeatedCaptures > 0,
				HarnessWide(run.name + ": a repeated output of a source frame was captured").c_str());
			for (const A1Capture& c : run.captures)
			{
				Assert::IsTrue(c.sampleDepth > 0 && c.colorDepth > 0 && c.bitShift >= 0 && !c.levels.empty(),
					HarnessWide(run.name + ": sidecar read: " + c.json).c_str());
			}
		}

		// PKG-INA2 helpers.
		static std::string Ina2EncodingName(VideoFrameEncoding e)
		{
			return e == VideoFrameEncoding::R210 ? "r210" : e == VideoFrameEncoding::R10b ? "R10b" : e == VideoFrameEncoding::R10l ? "R10l"
				: e == VideoFrameEncoding::BGRA_8BIT ? "BGRA" : e == VideoFrameEncoding::ARGB_8BIT ? "ARGB" : "other";
		}

		// Every VP stage that reads the matcher luma or varies over time off, so two runs differ only by their upload.
		static std::string Ina2Quiet()
		{
			return std::string("[vprenderer.Default]\n") + DvSynthFaithfulSettings() +
				"vector_demand: off\noptical_flow: off\nmotion_ahead_frames: 0\n";
		}

		// A still picture (one frame repeated at 23.976), captured from 2.5 s (asked again until accepted).
		static RunResult Ina2StillRun(VideoFrameEncoding e, const std::string& extra)
		{
			FramePlan still;
			still.rateNumerator = 24000;
			still.captureAtSeconds = 2.5;
			still.retryRefusedCapture = true;
			still.step = [](int) { return FrameStep{ true, 0, 0 }; };
			return Run(e, "standard", 3.5, true, extra, false, &still);
		}

		// The spec's codes as an r210 / R10b / R10l / BGRA picture at the harness size, by the format definitions.
		// Top half: neutral bands (all channels the band's code); bottom half: the codes rotated across the channels.
		static std::vector<BYTE> Ina2CodePicture(VideoFrameEncoding e)
		{
			static const int codes[9] = { 0, 1, 63, 64, 512, 940, 960, 961, 1023 };
			const int width = g_harnessWidth, height = g_harnessHeight;
			VideoStateComPtr state = new VideoState();
			state->valid = true;
			state->displayMode = std::make_shared<DisplayMode>(width, height, false, 24000, 1001);
			state->videoFrameEncoding = e;
			const size_t rowBytes = static_cast<size_t>(state->BytesPerRow());
			std::vector<BYTE> frame(static_cast<size_t>(state->BytesPerFrame()), 0);
			for (int y = 0; y < height; ++y)
				for (int x = 0; x < width; ++x)
				{
					const int band = x * 9 / width;
					const bool top = y < height / 2;
					const uint32_t r = codes[band];
					const uint32_t g = top ? r : codes[(band + 3) % 9], b = top ? r : codes[(band + 6) % 9];
					BYTE* p = frame.data() + static_cast<size_t>(y) * rowBytes + 4 * static_cast<size_t>(x);
					if (e == VideoFrameEncoding::BGRA_8BIT)
					{
						p[0] = static_cast<BYTE>(b >> 2);
						p[1] = static_cast<BYTE>(g >> 2);
						p[2] = static_cast<BYTE>(r >> 2);
						p[3] = 255;
						continue;
					}
					const uint32_t w = e == VideoFrameEncoding::R210 ? (r << 20) | (g << 10) | b : (r << 22) | (g << 12) | (b << 2);
					const bool big = e != VideoFrameEncoding::R10l;
					for (int k = 0; k < 4; ++k)
						p[k] = static_cast<BYTE>(w >> (big ? 24 - 8 * k : 8 * k));
				}
			return frame;
		}

		// The largest absolute code difference of two captures; -1 when they are empty or differ in size.
		static int Ina2MaxCodeDiff(const std::vector<int>& a, const std::vector<int>& b)
		{
			if (a.empty() || a.size() != b.size())
				return -1;
			int most = 0;
			for (size_t i = 0; i < a.size(); ++i)
				most = (std::max)(most, std::abs(a[i] - b[i]));
			return most;
		}

		// X5: the largest "Capture raw route: up to <n> capture buffers held at once" logged before the first line holding
		// `marker` (0: none). Before the first draw no raw frame has been drawn, so it counts the raw frames in flight.
		static int X5RawFramesHeldBefore(const RunResult& r, const std::string& marker)
		{
			const std::string key = "Capture raw route: up to ";
			int most = 0;
			for (const std::string& line : r.log)
			{
				if (line.find(marker) != std::string::npos)
					break;
				const size_t at = line.find(key);
				if (at != std::string::npos)
					most = (std::max)(most, std::atoi(line.c_str() + at + key.size()));
			}
			return most;
		}

		// TD-10 same-input negative control + TD-53 0-byte PNG negative control:
		// Throws a caught sentinel exception from plan.tick at tick 6 with 8 frames queued and asserts
		// RunResources stops & destroys the renderer BEFORE SourceBuffer/ring unwind (uafCount == 0).
		BEGIN_TEST_METHOD_ATTRIBUTE(MidStreamTickExceptionStopsRendererBeforeFreeingFrameRing)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MidStreamTickExceptionStopsRendererBeforeFreeingFrameRing)
		{
			const HarnessScope harnessScope;
			// TD-53 0-byte PNG negative control: LoadCaptureGreenR10 must return {} cleanly without null-deref.
			{
				ScopedTempDir emptyPngDir("vp-td53-empty-png");
				const std::string emptyPngPath = emptyPngDir.path + "\\empty.png";
				{ std::ofstream f(emptyPngPath, std::ios::binary | std::ios::trunc); }
				int w = -1, h = -1;
				const std::vector<int> codes = LoadCaptureGreenR10(emptyPngPath, w, h);
				Assert::IsTrue(codes.empty() && w == 0 && h == 0,
					L"TD-53 negative control: 0-byte PNG must return empty buffer cleanly");
			}
			if (!RequireHardwareOrSkip("MidStreamTickExceptionStopsRendererBeforeFreeingFrameRing")) return;
			struct MidStreamSentinel {};
			SourceBuffer::UafCounter().store(0, std::memory_order_release);
			g_harnessQueueCapacity = 8;
			int ticks = 0;
			FramePlan plan;
			plan.tick = [&](IVideoRenderer&, double) {
				if (++ticks == 6)
					throw MidStreamSentinel{};
			};
			bool caught = false;
			try
			{
				(void)Run(VideoFrameEncoding::V210, "gpu", 3.0, false, std::string(), false, &plan);
			}
			catch (const MidStreamSentinel&)
			{
				caught = true;
			}
			Assert::IsTrue(caught, L"TD-10: expected MidStreamSentinel to be thrown from plan.tick at frame 6");
			Assert::AreEqual(0, SourceBuffer::UafCounter().load(std::memory_order_acquire),
				L"TD-10: SourceBuffer::Release observed freed/destroyed buffer (LIFO teardown UAF)");
		}

		// X5: the parenthesised reason of `id` in a "Fallbacks engaged: " heading, nested parentheses kept ("": not named).
		static std::string X5ReasonOf(const std::string& heading, const std::string& id)
		{
			const size_t at = heading.find(id + " (");
			if (at == std::string::npos)
				return std::string();
			const size_t start = at + id.size() + 2;
			int depth = 1;
			for (size_t i = start; i < heading.size(); ++i)
			{
				depth += heading[i] == '(' ? 1 : heading[i] == ')' ? -1 : 0;
				if (depth == 0)
					return heading.substr(start, i - start);
			}
			return std::string();
		}

		static int Ina2CountLogged(const RunResult& r, const std::string& text)
		{
			int n = 0;
			for (const std::string& line : r.log)
				n += line.find(text) != std::string::npos ? 1 : 0;
			return n;
		}

		// A string field of the capture's JSON sidecar ("" when missing).
		static std::string Ina2SidecarField(const RunResult& r, const std::string& field)
		{
			if (r.captureMetadata.empty())
				return std::string();
			std::ifstream in(std::wstring(r.captureMetadata.begin(), r.captureMetadata.end()));
			const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
			const std::string key = "\"" + field + "\": \"";
			const size_t k = text.find(key);
			if (k == std::string::npos)
				return std::string();
			const size_t end = text.find('"', k + key.size());
			return end == std::string::npos ? std::string() : text.substr(k + key.size(), end - k - key.size());
		}

		// Part B0 (self-gate before Part D): pre-rendered timed 4K 24p v210 source at 250 ms and 200 ms,
		// early upload on and off; prints source lateness, time given, Motion ahead timings, P1 WaitingSlot reasons, and % used.
		BEGIN_TEST_METHOD_ATTRIBUTE(PartB0_4K24p_TimedSource_250msAnd200ms_EarlyOnAndOff)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PartB0_4K24p_TimedSource_250msAnd200ms_EarlyOnAndOff)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("PartB0_4K24p_TimedSource_250msAnd200ms_EarlyOnAndOff")) return;
			g_harnessWidth = 3840;
			g_harnessHeight = 2160;
			g_harnessQueueCapacity = 16;
			// Shader warm-up before timed measurements.
			{
				FramePlan warm; warm.rateNumerator = 24000; warm.preRenderCount = 8;
				(void)Run(VideoFrameEncoding::V210, "gpu", 3.0, true, "dejudder_strength: 0.25\ncapture_upload: early\n", false, &warm);
			}
			struct Case { int budgetMs; bool early; bool gateMustPass; };
			const Case cases[] = {
				{ 250, true,  true  },
				{ 250, false, true  },
				{ 200, true,  false },
				{ 200, false, false },
			};
			for (const Case& c : cases)
			{
				FramePlan plan;
				plan.rateNumerator = 24000;
				plan.rateDenominator = 1001;
				plan.preRenderCount = 16;
				plan.enforceSourceOnTime = true;
				g_harnessDelayBudgetMs = c.budgetMs;
				const std::string extra = std::string("dejudder_strength: 0.25\n") +
					(c.early ? "capture_upload: early\n" : "capture_upload: render\n");
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 26.0, true, extra, false, &plan);
				const AheadPairMetrics m = ParseAheadPairMetrics(r);
				double medExitMs = 0.0;
				if (!r.exitLatencyMs.empty())
				{
					std::vector<double> tmp = r.exitLatencyMs;
					std::sort(tmp.begin(), tmp.end());
					medExitMs = tmp[tmp.size() / 2];
				}
				char head[512];
				std::snprintf(head, sizeof(head),
					"Part B0 [4K 24p v210 %dms early=%s]: sourceMaxLate=%.2f ms (p95=%.2f ms, limit=%.2f ms) | medExit=%.1f ms | steady used=%llu missed=%llu share=%.1f%% (total %llu/%llu=%.1f%%) p1Def=%llu | WaitingSlot(too_early=%llu rel=%llu pin=%llu own=%llu)\n",
					c.budgetMs, c.early ? "on" : "off",
					r.maxSourceLatenessMs, r.p95SourceLatenessMs, 0.5 * r.sourcePeriodMs, medExitMs,
					m.taken, m.missed, m.shareUsedPct(), m.totalTaken, m.totalTaken + m.totalMissed, m.totalShareUsedPct(), m.p1Deferred,
					m.waitTooEarly, m.waitReleasePending, m.waitPinned, m.waitOwnerForm);
				Logger::WriteMessage(head);
				for (const std::string& line : r.log)
				{
					if (line.find("Motion ahead:") != std::string::npos ||
						line.find("Vector engine:") != std::string::npos ||
						line.find("motion feed:") != std::string::npos ||
						line.find("Skeleton: P1 WaitingSlot") != std::string::npos ||
						line.find("De-judder motion:") != std::string::npos)
						Logger::WriteMessage(("  " + line + "\n").c_str());
				}
				const std::wstring wTag = HarnessWide(std::to_string(c.budgetMs) + "ms early=" + (c.early ? "on" : "off"));
				AssertSourceKeptTime(r, wTag.c_str());
				Assert::IsTrue(r.presented, (wTag + L": presented").c_str());
				if (c.gateMustPass)
				{
					Assert::IsTrue(m.taken + m.missed > 0 && m.shareUsedPct() >= 80.0,
						(wTag + L": Part B0 250ms self-gate requires >= 80% NVIDIA pairs used: " + HarnessWide(head)).c_str());
				}
			}
		}

		// Part B1b: 4K 24p early analysis on Dolby Vision tunnel (limited & full range) and v210,
		// 20 s after warm-up: P4 ready >= 95%, planted cut & fade detected, 0 analysis jobs dropped,
		// reports render-thread unpack count and longest render step.
		BEGIN_TEST_METHOD_ATTRIBUTE(PartB1b_4K24p_EarlyAnalysis_DvTunnelAndV210)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PartB1b_4K24p_EarlyAnalysis_DvTunnelAndV210)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("PartB1b_4K24p_EarlyAnalysis_DvTunnelAndV210")) return;
			g_harnessWidth = 3840;
			g_harnessHeight = 2160;
			g_harnessQueueCapacity = 16;
			// Warm shaders once.
			{
				FramePlan warm; warm.rateNumerator = 24000; warm.preRenderCount = 8;
				(void)Run(VideoFrameEncoding::V210, "gpu", 3.0, true, "dejudder_strength: 0.25\n", false, &warm);
			}
			struct Leg { const char* name; bool dv; bool full; };
			const Leg legs[] = {
				{ "4K 24p DV tunnel limited", true,  false },
				{ "4K 24p DV tunnel full",    true,  true  },
				{ "4K 24p v210",              false, false },
			};
			// Build 24 pre-rendered frames: frames 0..7 = shot A (top bright / bottom dark + seamless moving stripes),
			// frames 8..11 = planted cut (shot B: inverted top dark / bottom bright),
			// frames 12..23 = smooth 12-frame linear fade (6% per frame, ~5.5 8-bit codes/frame inside CutFadeJudge's fade law).
			for (const Leg& leg : legs)
			{
				g_harnessDolbyVision = leg.dv;
				g_harnessDvFrames.clear();
				if (leg.dv)
				{
					const auto dmPackets = Tests::DvSender::Packetize(Tests::DvSender::DmBody());
					for (int f = 0; f < 24; ++f)
					{
						Tests::DvSender::SenderPicture pic(leg.full, 3840, 2160);
						const bool shotB = (f >= 8 && f < 12);
						const int fadeStep = (f >= 12) ? (f - 11) : 0;
						const uint32_t black12 = leg.full ? 0u : 256u;
						const double fadeGain = fadeStep > 0 ? (1.0 - 0.06 * static_cast<double>(fadeStep)) : 1.0;
						const int stripePhase = (f < 8) ? (f * 8) : 0;
						for (int y = 0; y < 2160; ++y)
						{
							const bool topHalf = (y < 1080);
							for (int x = 0; x < 3840; ++x)
							{
								const size_t idx = static_cast<size_t>(y) * 3840u + static_cast<size_t>(x);
								const bool stripe = (((x + stripePhase) / 32) & 1) != 0;
								uint32_t v = 0u;
								if (shotB)
								{
									const uint32_t base = topHalf
										? (2500u + static_cast<uint32_t>((y * 600) / 1080))
										: (3100u + static_cast<uint32_t>(((y - 1080) * 600) / 1080));
									v = stripe ? (base + 40u) : base;
								}
								else
								{
									const uint32_t base = topHalf
										? (1200u + static_cast<uint32_t>((y * 600) / 1080))
										: (400u + static_cast<uint32_t>(((y - 1080) * 600) / 1080));
									v = stripe ? (base + 40u) : base;
								}
								if (fadeStep > 0 && v > black12)
									v = black12 + static_cast<uint32_t>(static_cast<double>(v - black12) * fadeGain);
								pic.intensity[idx] = static_cast<uint16_t>((std::min<uint32_t>)(3800u, (std::max<uint32_t>)(black12, v)));
								pic.chroma[idx] = 2048u;
								pic.Pack(idx);
							}
						}
						pic.Embed(dmPackets);
						g_harnessDvFrames.push_back(std::move(pic.input));
					}
				}
				FramePlan plan;
				plan.rateNumerator = 24000;
				plan.rateDenominator = 1001;
				plan.preRenderCount = 24;
				plan.enforceSourceOnTime = true;
				plan.waitForRendering = true;
				if (!leg.dv)
				{
					plan.customFill = [](std::vector<BYTE>& frame, int w, int h, size_t rb, int k) {
						const bool shotB = (k >= 8 && k < 12);
						const int fadeStep = (k >= 12) ? (k - 11) : 0;
						const double fadeGain = fadeStep > 0 ? (1.0 - 0.06 * static_cast<double>(fadeStep)) : 1.0;
						const int stripePhase = (k < 8) ? (k * 8) : 0;
						for (int y = 0; y < h; ++y)
						{
							const bool topHalf = (y < h / 2);
							uint32_t* row = reinterpret_cast<uint32_t*>(frame.data() + rb * y);
							for (int pack = 0; pack < (w + 5) / 6; ++pack)
							{
								auto luma = [&](int x) -> uint32_t {
									const bool stripe = (((x + stripePhase) / 32) & 1) != 0;
									uint32_t v = 0u;
									if (shotB)
									{
										const uint32_t base = topHalf
											? (620u + static_cast<uint32_t>((y * 150) / (h / 2)))
											: (770u + static_cast<uint32_t>(((y - h / 2) * 150) / (h / 2)));
										v = stripe ? (base + 10u) : base;
									}
									else
									{
										const uint32_t base = topHalf
											? (300u + static_cast<uint32_t>((y * 150) / (h / 2)))
											: (100u + static_cast<uint32_t>(((y - h / 2) * 150) / (h / 2)));
										v = stripe ? (base + 10u) : base;
									}
									if (fadeStep > 0 && v > 64u)
										v = 64u + static_cast<uint32_t>(static_cast<double>(v - 64u) * fadeGain);
									return (std::min)(940u, (std::max)(64u, v));
								};
								const int x = pack * 6;
								row[pack * 4 + 0] = 512u | (luma(x) << 10) | (512u << 20);
								row[pack * 4 + 1] = luma(x + 1) | (512u << 10) | (luma(x + 2) << 20);
								row[pack * 4 + 2] = 512u | (luma(x + 3) << 10) | (512u << 20);
								row[pack * 4 + 3] = luma(x + 4) | (512u << 10) | (luma(x + 5) << 20);
							}
						}
					};
				}
				// Steady shot A (0..7), planted cut at n=240 (index 8..11), planted smooth 12-frame fade at n=320..331 (12..23), then shot A.
				plan.step = [](int n) {
					FrameStep s; s.send = true;
					if (n >= 240 && n < 260) s.content = 8 + (n % 4);
					else if (n >= 320 && n < 332) s.content = 12 + (n - 320);
					else if (n >= 332 && n < 344) s.content = 23;
					else s.content = n % 8;
					return s;
				};
				g_harnessDelayBudgetMs = 250;
				const std::string extra = std::string("dejudder_strength: 0.25\n") +
					(leg.dv && leg.full ? "source_range: full\n" : "source_range: limited\n") +
					"[vpv.skeleton]\nanalysis_lane: on\n";
				struct ScopedSceneLogEnv
				{
					ScopedSceneLogEnv() { SetEnvironmentVariableA("VP_TEST_LOG_SCENE_EVENTS", "1"); }
					~ScopedSceneLogEnv() { SetEnvironmentVariableA("VP_TEST_LOG_SCENE_EVENTS", nullptr); }
				} sceneLogGuard;
				const RunResult r = Run(leg.dv ? VideoFrameEncoding::R210 : VideoFrameEncoding::V210,
					"gpu", 28.0, true, extra, false, &plan);
				g_harnessDelayBudgetMs = 0;
				g_harnessDolbyVision = false;
				g_harnessDvFrames.clear();
				const AheadPairMetrics m = ParseAheadPairMetrics(r);
				// Parse REAL cumulative 20s AnalysisLane counters (SkeletonModuleStatus.cpp:259-272):
				//   "analysis lane on WxH, N frames, ahead X in-render Y declined Z (P1 ahead A late B, P4 ahead C late D, max late-fill M ms)"
				unsigned long long laneAhead = 0, laneInRender = 0, laneDeclined = 0;
				unsigned long long p1Ahead = 0, p1Late = 0, p4Ahead = 0, p4Late = 0;
				double maxLateFillMs = 0.0;
				const size_t posAhead = r.skeletonStatus.find("frames, ahead ");
				if (posAhead != std::string::npos)
				{
					laneAhead = std::strtoull(r.skeletonStatus.c_str() + posAhead + 14, nullptr, 10);
					const size_t posInR = r.skeletonStatus.find(" in-render ", posAhead);
					if (posInR != std::string::npos)
						laneInRender = std::strtoull(r.skeletonStatus.c_str() + posInR + 11, nullptr, 10);
					const size_t posDec = r.skeletonStatus.find(" declined ", posAhead);
					if (posDec != std::string::npos)
						laneDeclined = std::strtoull(r.skeletonStatus.c_str() + posDec + 10, nullptr, 10);
					const size_t posP1P4 = r.skeletonStatus.find("(P1 ahead ", posAhead);
					if (posP1P4 != std::string::npos)
					{
						(void)sscanf_s(r.skeletonStatus.c_str() + posP1P4,
							"(P1 ahead %llu late %llu, P4 ahead %llu late %llu, max late-fill %lf ms)",
							&p1Ahead, &p1Late, &p4Ahead, &p4Late, &maxLateFillMs);
					}
				}
				const unsigned long long laneTotal = laneAhead + laneInRender + laneDeclined;
				const unsigned long long p1Total = p1Ahead + p1Late;
				const unsigned long long p4Total = p4Ahead + p4Late;
				const double p1AheadPct = p1Total > 0 ? (100.0 * static_cast<double>(p1Ahead) / static_cast<double>(p1Total)) : 0.0;
				const double p4AheadPct = p4Total > 0 ? (100.0 * static_cast<double>(p4Ahead) / static_cast<double>(p4Total)) : 0.0;
				// Verify planted cut (n=240 -> exact 1-based seq=241), 0 false cuts in steady
				// shot A prefix [40, 240], and planted fade (n=320..343 -> seq 321..344).
				int cutDetectedCount = 0;
				int falseCutInShotA = 0;
				int fadeDetectedCount = 0;
				bool cutOnRightFrame = false;
				bool fadeOnRightFrame = false;
				std::string cutSeqs;
				for (const std::string& line : r.log)
				{
					const size_t at = line.find("VP_TEST_SCENE seq=");
					if (at == std::string::npos)
						continue;
					unsigned long long sSeq = 0;
					int sCut = 0, sCutHere = 0, sFade = 0, sConf = 0;
					if (sscanf_s(line.c_str() + at, "VP_TEST_SCENE seq=%llu cut=%d cutHere=%d fade=%d confirmed=%d",
						&sSeq, &sCut, &sCutHere, &sFade, &sConf) == 5)
					{
						if (sCut || sCutHere)
						{
							++cutDetectedCount;
							if (cutSeqs.size() < 96u)
							{
								if (!cutSeqs.empty()) cutSeqs += ",";
								cutSeqs += std::to_string(sSeq);
							}
							if (sSeq == 241 && sCutHere)
								cutOnRightFrame = true;
							else if (sSeq >= 40 && sSeq <= 240)
								++falseCutInShotA;
						}
						if (sFade)
						{
							++fadeDetectedCount;
							if (sSeq >= 319 && sSeq <= 346)
								fadeOnRightFrame = true;
						}
					}
				}
				double maxExitMs = 0.0;
				for (double ms : r.exitLatencyMs)
					if (ms > maxExitMs) maxExitMs = ms;
				char summary[1024];
				std::snprintf(summary, sizeof(summary),
					"B1b [%s]: presented=%d maxLate=%.2f ms analysisSummary=%d(proc=%llu,drop=%llu) renderThreadUnpacks=%llu maxExitMs=%.1f | cuts=%d(planted=%d,falseA=%d,seqs=[%s]) fades=%d(planted=%d) | pairs=%.1f%% (%llu/%llu) | P1=%.1f%% (%llu/%llu) P4=%.1f%% (%llu/%llu) maxLateFill=%.2f ms | total=(%llu ahead, %llu in-render, %llu declined)\n  presentation: %s\n  skeleton: %s\n",
					leg.name, r.presented ? 1 : 0, r.maxSourceLatenessMs, m.sawAnalysisSummary ? 1 : 0, m.analysisProcessed, m.analysisDropped, m.renderThreadUnpacks, maxExitMs,
					cutDetectedCount, cutOnRightFrame ? 1 : 0, falseCutInShotA, cutSeqs.c_str(), fadeDetectedCount, fadeOnRightFrame ? 1 : 0,
					m.shareUsedPct(), m.taken, m.taken + m.missed,
					p1AheadPct, p1Ahead, p1Total, p4AheadPct, p4Ahead, p4Total, maxLateFillMs,
					laneAhead, laneInRender, laneDeclined,
					r.presentationStatus.c_str(), r.skeletonStatus.c_str());
				Logger::WriteMessage(summary);
				const std::wstring wName = HarnessWide(leg.name);
				AssertSourceKeptTime(r, wName.c_str());
				Assert::IsTrue(r.presented, (wName + L": presented").c_str());
				Assert::IsTrue(m.sawAnalysisSummary && m.analysisProcessed >= 200ull,
					(wName + L": FrameAnalysis teardown summary must be observed with >= 200 processed frames (non-vacuous): " + HarnessWide(summary)).c_str());
				Assert::AreEqual<unsigned long long>(0ull, m.analysisDropped, (wName + L": 0 analysis jobs dropped").c_str());
				Assert::IsFalse(r.Logged("scene unknown"), (wName + L": P4 scene must be ready before render").c_str());
				Assert::IsFalse(r.Logged("scene cuts: U7 has no answer"), (wName + L": U7 scene-cut fallback must never engage").c_str());
				Assert::IsTrue(laneTotal >= 200ull && p1Total >= 200ull && p4Total >= 200ull,
					(wName + L": cumulative AnalysisLane P1/P4 counters must cover >= 200 frames (no single-frame snapshot): " + HarnessWide(summary)).c_str());
				Assert::AreEqual<unsigned long long>(0ull, laneDeclined, (wName + L": 0 analysis lane products declined").c_str());
				Assert::IsTrue(p1AheadPct >= 95.0 && p4AheadPct >= 95.0,
					(wName + L": P1 and P4 ahead readiness must both be >= 95% over 20s: " + HarnessWide(summary)).c_str());
				Assert::IsTrue(cutOnRightFrame, (wName + L": planted cut must be detected on exact right frame (seq == 241, cutHere == 1): " + HarnessWide(summary)).c_str());
				Assert::AreEqual(0, falseCutInShotA, (wName + L": 0 false-positive cuts in steady shot A [40..240]: " + HarnessWide(summary)).c_str());
				Assert::IsTrue(fadeOnRightFrame, (wName + L": planted fade must be detected on frames 319..346: " + HarnessWide(summary)).c_str());
			}
		}

		// Part B2: known different pan per frame through the real player path — a pair of the wrong frame turns RED.
		BEGIN_TEST_METHOD_ATTRIBUTE(PartB2_KnownDifferentPanPerFrame_WrongPairTurnsRed)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PartB2_KnownDifferentPanPerFrame_WrongPairTurnsRed)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("PartB2_KnownDifferentPanPerFrame_WrongPairTurnsRed")) return;
			g_harnessWidth = 1920;
			g_harnessHeight = 1080;
			// Cumulative pan offsets with distinct per-frame velocities across EVERY adjacent pair (incl. wrap-around):
			// deltas: (-16), +8, +16, -12, +20, -16, +12, -20, +12, -16, +20, -8 (every adjacent pair differs by >= 8 px).
			static constexpr int kPanDx[12] = { 0, 8, 24, 12, 32, 16, 28, 8, 20, 4, 24, 16 };
			// Build one aperiodic multi-scale 2D texture (zero spatial periodicity, unlike a repeating checkerboard
			// which aliases by exact (48*a, 48*b) symmetries in optical flow).
			const auto texBase = std::make_shared<std::vector<uint16_t>>(static_cast<size_t>(1920) * 1080u);
			{
				auto hash2d = [](uint32_t x, uint32_t y, uint32_t seed) -> uint32_t {
					uint32_t h = (x * 374761393u) ^ (y * 668265263u) ^ (seed * 2246822519u);
					h = (h ^ (h >> 13)) * 1274126177u;
					return (h ^ (h >> 16)) & 255u;
				};
				auto smoothCell = [&](int x, int y, int step, uint32_t seed) -> uint32_t {
					const int gx = x / step;
					const int gy = y / step;
					const int fx = x - gx * step;
					const int fy = y - gy * step;
					const uint32_t v00 = hash2d(static_cast<uint32_t>(gx), static_cast<uint32_t>(gy), seed);
					const uint32_t v10 = hash2d(static_cast<uint32_t>(gx + 1), static_cast<uint32_t>(gy), seed);
					const uint32_t v01 = hash2d(static_cast<uint32_t>(gx), static_cast<uint32_t>(gy + 1), seed);
					const uint32_t v11 = hash2d(static_cast<uint32_t>(gx + 1), static_cast<uint32_t>(gy + 1), seed);
					const uint32_t top = (v00 * static_cast<uint32_t>(step - fx) + v10 * static_cast<uint32_t>(fx)) / static_cast<uint32_t>(step);
					const uint32_t bot = (v01 * static_cast<uint32_t>(step - fx) + v11 * static_cast<uint32_t>(fx)) / static_cast<uint32_t>(step);
					return (top * static_cast<uint32_t>(step - fy) + bot * static_cast<uint32_t>(fy)) / static_cast<uint32_t>(step);
				};
				for (int y = 0; y < 1080; ++y)
				{
					for (int x = 0; x < 1920; ++x)
					{
						const uint32_t coarse = smoothCell(x, y, 64, 1u);
						const uint32_t mid = smoothCell(x, y, 16, 2u);
						const uint32_t fine = smoothCell(x, y, 6, 3u);
						const uint32_t v = 120u + (coarse * 3u + mid * 2u + fine) / 2u;
						(*texBase)[static_cast<size_t>(y) * 1920u + static_cast<size_t>(x)] =
							static_cast<uint16_t>((std::min)(900u, (std::max)(100u, v)));
					}
				}
			}
			FramePlan plan;
			plan.rateNumerator = 24000;
			plan.rateDenominator = 1001;
			plan.preRenderCount = 12;
			plan.enforceSourceOnTime = true;
			plan.waitForRendering = true;
			plan.customFill = [texBase](std::vector<BYTE>& frame, int w, int h, size_t rb, int k) {
				const int ox = kPanDx[k % 12];
				for (int y = 0; y < h; ++y)
				{
					const uint16_t* baseRow = texBase->data() + static_cast<size_t>(y) * static_cast<size_t>(w);
					uint32_t* row = reinterpret_cast<uint32_t*>(frame.data() + rb * y);
					for (int pack = 0; pack < (w + 5) / 6; ++pack)
					{
						auto luma = [&](int x) -> uint32_t {
							int sx = (x - ox) % w;
							if (sx < 0) sx += w;
							return static_cast<uint32_t>(baseRow[sx]);
						};
						const int x = pack * 6;
						row[pack * 4 + 0] = 512u | (luma(x) << 10) | (512u << 20);
						row[pack * 4 + 1] = luma(x + 1) | (512u << 10) | (luma(x + 2) << 20);
						row[pack * 4 + 2] = 512u | (luma(x + 3) << 10) | (512u << 20);
						row[pack * 4 + 3] = luma(x + 4) | (512u << 10) | (luma(x + 5) << 20);
					}
				}
			};
			g_harnessDelayBudgetMs = 250;
			g_harnessQueueCapacity = 16;
			struct ScopedPairLogEnv
			{
				ScopedPairLogEnv() { SetEnvironmentVariableA("VP_TEST_LOG_PAIR_MOTION", "1"); }
				~ScopedPairLogEnv() { SetEnvironmentVariableA("VP_TEST_LOG_PAIR_MOTION", nullptr); }
			} pairLogGuard;
			const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 14.0, true,
				"dejudder_strength: 0.25\ncapture_upload: early\n", false, &plan);
			g_harnessDelayBudgetMs = 0;
			const AheadPairMetrics m = ParseAheadPairMetrics(r);
			// Parse actual delivered per-pair global vectors (VP_TEST_PAIR) and verify every pair matches the
			// exact planted pan delta kPanDx[to] - kPanDx[from] (swapping any adjacent pair fails by >= 8 px).
			struct ObsPair { unsigned long long from = 0, to = 0; double gx = 0.0, gy = 0.0; };
			std::vector<ObsPair> obs;
			for (const std::string& line : r.log)
			{
				const size_t at = line.find("VP_TEST_PAIR seq=");
				if (at == std::string::npos)
					continue;
				ObsPair p;
				if (sscanf_s(line.c_str() + at, "VP_TEST_PAIR seq=%llu->%llu gx=%lf gy=%lf",
					&p.from, &p.to, &p.gx, &p.gy) == 4 && p.from >= 1ull && p.to == p.from + 1ull)
				{
					obs.push_back(p);
				}
			}
			// Pin exact 1-based sequence mapping (n=0 -> seq=1 -> kPanDx[0], so idx = (seq - 1) % 12) and fixed forward
			// motion sign (+1: sx = x - ox shifts content RIGHT by +ox, so forward displacement from->to is +(ox_to - ox_from)).
			// Tolerance 3.5 px is strictly less than half the 8 px minimum delta separation between adjacent pairs (8/2 = 4 px).
			// No phase or sign search: a constant 1-frame shift or sign flip deterministically turns this test RED!
			auto countMatches = [&](int phaseShift) -> size_t {
				size_t hits = 0;
				for (const ObsPair& p : obs)
				{
					const int idxFrom = static_cast<int>((p.from - 1ull + static_cast<unsigned long long>(phaseShift)) % 12ull);
					const int idxTo = static_cast<int>((p.to - 1ull + static_cast<unsigned long long>(phaseShift)) % 12ull);
					const double expectedDx = static_cast<double>(kPanDx[idxTo] - kPanDx[idxFrom]);
					if (std::fabs(p.gx - expectedDx) <= 3.5 && std::fabs(p.gy) <= 3.5)
						++hits;
				}
				return hits;
			};
			const size_t exactMatches = countMatches(0);
			const size_t wrongPhaseMatches = countMatches(1);
			const double matchPct = obs.empty() ? 0.0 : (100.0 * static_cast<double>(exactMatches) / static_cast<double>(obs.size()));
			const double wrongPct = obs.empty() ? 0.0 : (100.0 * static_cast<double>(wrongPhaseMatches) / static_cast<double>(obs.size()));
			std::string samplePairs;
			for (size_t i = 0u; i < obs.size() && i < 6u; ++i)
			{
				const int idxFrom = static_cast<int>((obs[i].from - 1ull) % 12ull);
				const int idxTo = static_cast<int>((obs[i].to - 1ull) % 12ull);
				char pb[64];
				std::snprintf(pb, sizeof(pb), "%s%llu->%llu:(%.1f,%.1f exp=%d)",
					i ? " " : "", obs[i].from, obs[i].to, obs[i].gx, obs[i].gy, kPanDx[idxTo] - kPanDx[idxFrom]);
				samplePairs += pb;
			}
			char msg[768];
			std::snprintf(msg, sizeof(msg),
				"Part B2 [known varying pan]: used=%llu missed=%llu share=%.1f%% maxLate=%.2f ms | pairsVerified=%zu exactMatch=%.1f%% wrongPhaseNegCtrl=%.1f%% | sample=[%s]\n",
				m.taken, m.missed, m.shareUsedPct(), r.maxSourceLatenessMs, obs.size(), matchPct, wrongPct, samplePairs.c_str());
			Logger::WriteMessage(msg);
			AssertSourceKeptTime(r, L"Part B2");
			Assert::IsTrue(r.presented, L"B2: frames presented");
			Assert::IsFalse(r.Logged("Motion segment (shadow): mismatch"), L"B2: zero shadow segment mismatches");
			Assert::IsTrue(m.taken + m.missed > 0 && m.shareUsedPct() >= 80.0,
				(L"B2: >= 80% NVIDIA pairs must be used on varying-pan stream: " + HarnessWide(msg)).c_str());
			Assert::IsTrue(obs.size() >= 100u, (L"B2: must observe >= 100 delivered pairs with global vectors: " + HarnessWide(msg)).c_str());
			Assert::IsTrue(matchPct >= 95.0, (L"B2: >= 95% of delivered pairs must match exact pinned pan delta (phase=0, sign=+1): " + HarnessWide(msg)).c_str());
			Assert::IsTrue(wrongPct < 25.0, (L"B2 negative control: shifting pairs by +1 frame must fail (< 25% match): " + HarnessWide(msg)).c_str());
		}

		// Part D1 T1: real player 4K v210 & DV tunnel with render thread held 30 ms per frame via VP_TEST_RENDER_HOLD_MS;
		// verifies P1-done hand-over submits off-thread with handedOver >= 100, P1-to-Submit p95 < 3.0 ms,
		// 0 MotionFeed dups, and 0 Producer::Submit dups.
		BEGIN_TEST_METHOD_ATTRIBUTE(PartD1_T1_RenderStall30ms_P1ToSubmitUnder3ms)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PartD1_T1_RenderStall30ms_P1ToSubmitUnder3ms)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("PartD1_T1_RenderStall30ms_P1ToSubmitUnder3ms")) return;
			g_harnessWidth = 3840;
			g_harnessHeight = 2160;
			g_harnessQueueCapacity = 16;
			{
				FramePlan warm; warm.rateNumerator = 24000; warm.preRenderCount = 8;
				(void)Run(VideoFrameEncoding::V210, "gpu", 3.0, true, "dejudder_strength: 0.25\ncapture_upload: early\n", false, &warm);
			}
			struct ScopedHoldEnv
			{
				ScopedHoldEnv() { SetEnvironmentVariableA("VP_TEST_RENDER_HOLD_MS", "30"); }
				~ScopedHoldEnv() { SetEnvironmentVariableA("VP_TEST_RENDER_HOLD_MS", nullptr); }
			} holdGuard;
			struct Leg { const char* name; bool dv; };
			const Leg legs[] = {
				{ "4K 24p v210 (30ms render hold)",      false },
				{ "4K 24p DV tunnel (30ms render hold)", true  },
			};
			for (const Leg& leg : legs)
			{
				g_harnessDolbyVision = leg.dv;
				g_harnessDvFrames.clear();
				if (leg.dv)
					g_harnessDvFrames = BuildPreRenderedDvTunnelFrames(3840, 2160, 12, false, 12);
				FramePlan plan;
				plan.rateNumerator = 24000;
				plan.rateDenominator = 1001;
				plan.preRenderCount = 12;
				plan.enforceSourceOnTime = true;
				g_harnessDelayBudgetMs = 250;
				const RunResult r = Run(leg.dv ? VideoFrameEncoding::R210 : VideoFrameEncoding::V210,
					"gpu", 14.0, true, "dejudder_strength: 0.25\ncapture_upload: early\n", false, &plan);
				g_harnessDelayBudgetMs = 0;
				g_harnessDolbyVision = false;
				g_harnessDvFrames.clear();
				const AheadPairMetrics m = ParseAheadPairMetrics(r);
				double lastFeedP95Ms = -1.0;
				unsigned long long lastHandedOver = 0ull, lastFeedDups = 999ull, prodSubmits = 0ull, prodDups = 999ull;
				std::string lastFeedLine;
				for (const std::string& line : r.log)
				{
					const size_t at = line.find("motion feed:");
					if (at != std::string::npos)
					{
						lastFeedLine = line.substr(at);
						const size_t hAt = line.find("handed over ", at);
						if (hAt != std::string::npos)
							lastHandedOver = std::strtoull(line.c_str() + hAt + 12, nullptr, 10);
						const size_t dAt = line.find("dups ", at);
						if (dAt != std::string::npos)
							lastFeedDups = std::strtoull(line.c_str() + dAt + 5, nullptr, 10);
						const size_t p95At = line.find("(p95 ", at);
						if (p95At != std::string::npos)
							lastFeedP95Ms = std::strtod(line.c_str() + p95At + 5, nullptr);
						const size_t psAt = line.find("producer submits ", at);
						if (psAt != std::string::npos)
							prodSubmits = std::strtoull(line.c_str() + psAt + 17, nullptr, 10);
						const size_t pdAt = line.find("producer dups ", at);
						if (pdAt != std::string::npos)
							prodDups = std::strtoull(line.c_str() + pdAt + 14, nullptr, 10);
					}
				}
				char msg[512];
				std::snprintf(msg, sizeof(msg), "Part D1 T1 [%s]: maxLate=%.2f ms | pairs=%.1f%% (%llu/%llu) | %s\n",
					leg.name, r.maxSourceLatenessMs, m.shareUsedPct(), m.taken, m.taken + m.missed,
					lastFeedLine.empty() ? "(no motion feed line)" : lastFeedLine.c_str());
				Logger::WriteMessage(msg);
				const std::wstring wName = HarnessWide(leg.name);
				AssertSourceKeptTime(r, wName.c_str());
				Assert::IsTrue(r.presented, (wName + L": presented").c_str());
				Assert::IsFalse(lastFeedLine.empty(), (wName + L": motion feed status line must appear").c_str());
				Assert::IsTrue(lastHandedOver >= 100ull && prodSubmits >= 100ull,
					(wName + L": T1 must actually hand over >= 100 frames (non-vacuous): " + HarnessWide(msg)).c_str());
				Assert::AreEqual<unsigned long long>(0ull, lastFeedDups, (wName + L": T3 zero MotionFeed duplicate submits").c_str());
				Assert::AreEqual<unsigned long long>(0ull, prodDups, (wName + L": T3 zero Producer::Submit duplicates").c_str());
				Assert::IsTrue(m.taken + m.missed > 0 && m.shareUsedPct() >= 80.0,
					(wName + L": T1 pairs must stay >= 80% under 30 ms render hold: " + HarnessWide(msg)).c_str());
				Assert::IsTrue(lastFeedP95Ms >= 0.0 && lastFeedP95Ms < 3.0,
					(wName + L": T1 P1-to-Submit p95 must stay < 3.0 ms despite 30 ms render-thread hold: " + HarnessWide(msg)).c_str());
			}
		}

		// Part D1 T12 + T1/T3 telemetry: 4K 24p at 200 ms delay budget for both v210 and Dolby Vision tunnel
		// over >= 20 s steady state after warm-up; requires >= 80% NVIDIA pairs used, source on time, 0 P1 deferrals,
		// >= 200 frames handed over, 0 Producer::Submit duplicates, and "motion feed:" P1-to-Submit p95 < 3.0 ms.
		BEGIN_TEST_METHOD_ATTRIBUTE(PartD1_T12_4K24p_200ms_V210AndDvTunnel)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PartD1_T12_4K24p_200ms_V210AndDvTunnel)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("PartD1_T12_4K24p_200ms_V210AndDvTunnel")) return;
			g_harnessWidth = 3840;
			g_harnessHeight = 2160;
			g_harnessQueueCapacity = 16;
			// Warm shaders once.
			{
				FramePlan warm; warm.rateNumerator = 24000; warm.preRenderCount = 8;
				(void)Run(VideoFrameEncoding::V210, "gpu", 3.0, true, "dejudder_strength: 0.25\ncapture_upload: early\n", false, &warm);
			}
			struct Leg { const char* name; bool dv; };
			const Leg legs[] = {
				{ "4K 24p v210 200ms",      false },
				{ "4K 24p DV tunnel 200ms", true  },
			};
			for (const Leg& leg : legs)
			{
				g_harnessDolbyVision = leg.dv;
				g_harnessDvFrames.clear();
				if (leg.dv)
					g_harnessDvFrames = BuildPreRenderedDvTunnelFrames(3840, 2160, 12, false, 12);
				FramePlan plan;
				plan.rateNumerator = 24000;
				plan.rateDenominator = 1001;
				plan.preRenderCount = 12;
				plan.enforceSourceOnTime = true;
				g_harnessDelayBudgetMs = 200;
				const RunResult r = Run(leg.dv ? VideoFrameEncoding::R210 : VideoFrameEncoding::V210,
					"gpu", 28.0, true, "dejudder_strength: 0.25\ncapture_upload: early\n", false, &plan);
				g_harnessDelayBudgetMs = 0;
				g_harnessDolbyVision = false;
				g_harnessDvFrames.clear();
				const AheadPairMetrics m = ParseAheadPairMetrics(r);
				double lastFeedP95Ms = -1.0;
				unsigned long long lastHandedOver = 0ull, lastFeedDups = 999ull, prodSubmits = 0ull, prodDups = 999ull;
				std::string lastFeedLine;
				for (const std::string& line : r.log)
				{
					const size_t at = line.find("motion feed:");
					if (at != std::string::npos)
					{
						lastFeedLine = line.substr(at);
						const size_t hAt = line.find("handed over ", at);
						if (hAt != std::string::npos)
							lastHandedOver = std::strtoull(line.c_str() + hAt + 12, nullptr, 10);
						const size_t dAt = line.find("dups ", at);
						if (dAt != std::string::npos)
							lastFeedDups = std::strtoull(line.c_str() + dAt + 5, nullptr, 10);
						const size_t p95At = line.find("(p95 ", at);
						if (p95At != std::string::npos)
							lastFeedP95Ms = std::strtod(line.c_str() + p95At + 5, nullptr);
						const size_t psAt = line.find("producer submits ", at);
						if (psAt != std::string::npos)
							prodSubmits = std::strtoull(line.c_str() + psAt + 17, nullptr, 10);
						const size_t pdAt = line.find("producer dups ", at);
						if (pdAt != std::string::npos)
							prodDups = std::strtoull(line.c_str() + pdAt + 14, nullptr, 10);
					}
				}
				char msg[512];
				std::snprintf(msg, sizeof(msg),
					"Part D1 T12 [%s]: maxLate=%.2f ms | steady used=%llu missed=%llu share=%.1f%% | p1Def=%llu | %s\n",
					leg.name, r.maxSourceLatenessMs, m.taken, m.missed, m.shareUsedPct(), m.p1Deferred,
					lastFeedLine.empty() ? "(no motion feed line)" : lastFeedLine.c_str());
				Logger::WriteMessage(msg);
				const std::wstring wName = HarnessWide(leg.name);
				AssertSourceKeptTime(r, wName.c_str());
				Assert::IsTrue(r.presented, (wName + L": presented").c_str());
				Assert::IsTrue(m.taken + m.missed >= 200ull && m.shareUsedPct() >= 80.0,
					(wName + L": Part D1 T12 requires >= 200 steady pairs and >= 80% used at 200 ms: " + HarnessWide(msg)).c_str());
				Assert::IsTrue(lastHandedOver >= 200ull && prodSubmits >= 200ull,
					(wName + L": Part D1 T12 must hand over >= 200 frames: " + HarnessWide(msg)).c_str());
				Assert::AreEqual<unsigned long long>(0ull, m.p1Deferred, (wName + L": 0 P1 deferrals").c_str());
				Assert::IsFalse(lastFeedLine.empty(), (wName + L": motion feed status line must appear").c_str());
				Assert::AreEqual<unsigned long long>(0ull, lastFeedDups, (wName + L": T3 zero MotionFeed duplicate submits over 20s").c_str());
				Assert::AreEqual<unsigned long long>(0ull, prodDups, (wName + L": T3 zero Producer::Submit duplicates over 20s").c_str());
				Assert::IsTrue(lastFeedP95Ms >= 0.0 && lastFeedP95Ms < 3.0,
					(wName + L": P1 to Submit p95 must be < 3.0 ms: " + HarnessWide(msg)).c_str());
			}
		}

		// Part D1 T13: Original mode never constructs MotionFeed and emits no motion-feed status lines.
		BEGIN_TEST_METHOD_ATTRIBUTE(PartD1_T13_OriginalMode_MotionFeedNeverCreated)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PartD1_T13_OriginalMode_MotionFeedNeverCreated)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("PartD1_T13_OriginalMode_MotionFeedNeverCreated")) return;
			g_harnessWidth = 1920;
			g_harnessHeight = 1080;
			FramePlan plan;
			plan.rateNumerator = 24000;
			plan.rateDenominator = 1001;
			plan.preRenderCount = 8;
			const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 5.0, true,
				"dejudder_strength: 0.25\n[vpv]\npipeline_original_pathway: on\n", false, &plan);
			Assert::IsTrue(r.presented, L"T13: Original mode presents frames cleanly");
			Assert::AreEqual(0, CountLogged(r, "Motion feed: created"), L"T13: Original mode must NEVER construct MotionFeed");
			Assert::IsFalse(r.Logged("motion feed:"), L"T13: Original mode must emit no motion feed status");
			Assert::IsFalse(r.Logged("Motion ahead: engaged"), L"T13: Original mode must not engage VP-V motion ahead");
		}

		// P0-2 (CAMERA-BUILD-SPEC-2 Step 2 & Step 5): 4K v210 (3840x2160) and 4K Dolby Vision tunnel (3840x2160 R210)
		// at 24000/1001 fps with dejudder_strength: 0.25 and capture_upload: early comparing camera_model: off vs camera_model: on.
		// Proves zero second NVOF camera session, >= 80% NVIDIA ahead pairs used on all 4 legs, non-degraded pairs-in-time
		// share with camera_model: on, and Camera: status line active when ON and absent when OFF.
		BEGIN_TEST_METHOD_ATTRIBUTE(SceneCameraOnVsOff4kV210AndDvTunnelPairsInTimeParity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SceneCameraOnVsOff4kV210AndDvTunnelPairsInTimeParity)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("SceneCameraOnVsOff4kV210AndDvTunnelPairsInTimeParity")) return;

			g_harnessWidth = 3840;
			g_harnessHeight = 2160;
			g_harnessQueueCapacity = 16;

			auto extractCameraStatus = [](const std::string& vpStatus) -> std::string {
				size_t at = std::string::npos;
				if (vpStatus.compare(0, 7, "camera=") == 0)
					at = 7;
				else
				{
					const size_t nl = vpStatus.find("\ncamera=");
					if (nl != std::string::npos)
						at = nl + 8;
				}
				if (at == std::string::npos)
					return std::string();
				const size_t end = vpStatus.find('\n', at);
				return end == std::string::npos ? vpStatus.substr(at) : vpStatus.substr(at, end - at);
			};

			struct LegOutcome
			{
				AheadPairMetrics metrics;
				int renderTimeNvofFallbacks = 0;
				uint64_t droppedFrames = 0;
				bool sawCameraStatus = false;
				bool sawCameraActiveOn = false;
				std::string lastCameraStatus;
				std::string sceneCameraSummary;
				std::wstring tail;
			};

			auto findSceneCameraSummary = [](const RunResult& r) -> std::string {
				for (auto it = r.log.rbegin(); it != r.log.rend(); ++it)
				{
					const size_t pos = it->find("SceneCamera: summary");
					if (pos != std::string::npos)
						return it->substr(pos);
				}
				return std::string();
			};

			// Build one deterministic 2D aperiodic-in-Y, 128 px-periodic-in-X multi-scale texture (exact
			// wrap across the 16-frame pool at 8 px/frame shift == 128 px at 4K, 4 px/frame at 1080p,
			// 2 px/frame at 960x540 half-res). Avoids the default 1D vertical bars in FillV210 /
			// BuildPreRenderedDvTunnelFrames which trigger spec s9's known straight-edge aperture limit.
			constexpr int kPoolFrames = 16;
			constexpr int kShiftPx = 8;
			constexpr int kPeriodX = kPoolFrames * kShiftPx; // 128 px (exact wrap, divisible by 16/32/64)
			auto hash01 = [](uint32_t x, uint32_t y, uint32_t seed) -> float {
				uint32_t h = x * 0x27d4eb2du ^ y * 0x165667b1u ^ seed * 0x9e3779b9u;
				h ^= h >> 15;
				h *= 0x85ebca6bu;
				h ^= h >> 13;
				h *= 0xc2b2ae35u;
				h ^= h >> 16;
				return static_cast<float>(h & 0x00ffffffu) / static_cast<float>(0x01000000u);
			};
			auto smoothNoiseOctave = [&](int x, int y, int cellX, int cellY, uint32_t seed) -> float {
				const int nx = kPeriodX / cellX;
				const int gx0 = (x / cellX) % nx;
				const int gx1 = (gx0 + 1) % nx;
				const int gy0 = y / cellY;
				const int gy1 = gy0 + 1;
				const float tx = static_cast<float>(x % cellX) / static_cast<float>(cellX);
				const float ty = static_cast<float>(y % cellY) / static_cast<float>(cellY);
				const float sx = tx * tx * (3.0f - 2.0f * tx);
				const float sy = ty * ty * (3.0f - 2.0f * ty);
				const float c00 = hash01(static_cast<uint32_t>(gx0), static_cast<uint32_t>(gy0), seed);
				const float c10 = hash01(static_cast<uint32_t>(gx1), static_cast<uint32_t>(gy0), seed);
				const float c01 = hash01(static_cast<uint32_t>(gx0), static_cast<uint32_t>(gy1), seed);
				const float c11 = hash01(static_cast<uint32_t>(gx1), static_cast<uint32_t>(gy1), seed);
				const float top = c00 + (c10 - c00) * sx;
				const float bot = c01 + (c11 - c01) * sx;
				return top + (bot - top) * sy;
			};
			std::vector<float> baseTile(static_cast<size_t>(kPeriodX) * 2160u);
			for (int y = 0; y < 2160; ++y)
			{
				for (int x = 0; x < kPeriodX; ++x)
				{
					const float o1 = smoothNoiseOctave(x, y, 16, 16, 1u);
					const float o2 = smoothNoiseOctave(x, y, 32, 32, 2u);
					const float o3 = smoothNoiseOctave(x, y, 64, 64, 3u);
					const float t = 0.55f * o1 + 0.30f * o2 + 0.15f * o3;
					baseTile[static_cast<size_t>(y) * kPeriodX + static_cast<size_t>(x)] = t;
				}
			}
			std::vector<uint16_t> v210LumaPicture(static_cast<size_t>(3840) * 2160u);
			for (int y = 0; y < 2160; ++y)
			{
				const size_t rowBase = static_cast<size_t>(y) * 3840u;
				const size_t tileRow = static_cast<size_t>(y) * kPeriodX;
				for (int x = 0; x < 3840; ++x)
				{
					const float t = baseTile[tileRow + static_cast<size_t>(x & (kPeriodX - 1))];
					v210LumaPicture[rowBase + static_cast<size_t>(x)] = static_cast<uint16_t>(100.0f + t * 800.0f);
				}
			}
			auto buildTexturedDvPool = [&]() -> std::vector<std::vector<BYTE>> {
				std::vector<std::vector<BYTE>> frames;
				frames.reserve(kPoolFrames);
				const auto dmPackets = Tests::DvSender::Packetize(Tests::DvSender::DmBody());
				for (size_t f = 0; f < static_cast<size_t>(kPoolFrames); ++f)
				{
					Tests::DvSender::SenderPicture pic(false, 3840u, 2160u);
					const int shift = static_cast<int>(f) * kShiftPx;
					for (int y = 0; y < 2160; ++y)
					{
						const size_t rowBase = static_cast<size_t>(y) * 3840u;
						const size_t tileRow = static_cast<size_t>(y) * kPeriodX;
						for (int x = 0; x < 3840; ++x)
						{
							const float t = baseTile[tileRow + static_cast<size_t>((x + shift) & (kPeriodX - 1))];
							const size_t idx = rowBase + static_cast<size_t>(x);
							pic.intensity[idx] = static_cast<uint16_t>(400.0f + t * 3200.0f);
							pic.chroma[idx] = 2048u;
							pic.Pack(idx);
						}
					}
					pic.Embed(dmPackets);
					frames.push_back(std::move(pic.input));
				}
				return frames;
			};

			auto runLeg = [&](const char* label, bool dv, bool cameraOn, bool skipPreWarm = false) -> LegOutcome {
				LegOutcome out;
				const std::wstring wLabel = HarnessWide(label);
				const VideoFrameEncoding enc = dv ? VideoFrameEncoding::R210 : VideoFrameEncoding::V210;
				const std::string extra = std::string("dejudder_strength: 0.25\ncapture_upload: early\n[vpv.camera]\ncamera_model: ")
					+ (cameraOn ? "on\n" : "off\n");

				const std::vector<std::vector<BYTE>> dvPool = dv
					? buildTexturedDvPool()
					: std::vector<std::vector<BYTE>>();

				// Pre-warm this exact (format, camera_model) MotionWarmup::Contract key until the first real
				// motion estimate runs ("De-judder: motion estimated") and persists its VpWarmCacheMarker to
				// vp-harness-shader-cache (~0.3 s on a warm cache hit; up to 30 s on a cold shader cache),
				// so background shader compilation never holds MotionEstimateHeld() during the timed 28 s leg.
				if (!skipPreWarm)
				{
					g_harnessWidth = 3840;
					g_harnessHeight = 2160;
					g_harnessQueueCapacity = 16;
					g_harnessDelayBudgetMs = 200;
					g_harnessDolbyVision = dv;
					g_harnessDvFrames = dvPool;
					if (dv)
					{
						g_harnessLumaPicture.clear();
						g_harnessLumaShift = 0;
					}
					else
					{
						g_harnessLumaPicture = v210LumaPicture;
						g_harnessLumaShift = kShiftPx;
					}
					FramePlan warm;
					warm.rateNumerator = 24000;
					warm.rateDenominator = 1001;
					warm.preRenderCount = kPoolFrames;
					const RunResult warmRes = Run(enc, "gpu", 30.0, true, extra, false, &warm,
						"De-judder: motion estimated", 0.25);
					g_harnessDelayBudgetMs = 0;
					g_harnessDolbyVision = false;
					g_harnessDvFrames.clear();
					g_harnessLumaPicture.clear();
					g_harnessLumaShift = 0;
					char warmMsg[256];
					std::snprintf(warmMsg, sizeof(warmMsg), "P0-2 pre-warm [%s]: stopSeen=%.2f s\n",
						label, warmRes.stopSeenSeconds);
					Logger::WriteMessage(warmMsg);
					Assert::IsTrue(warmRes.stopSeenSeconds >= 0.0,
						(wLabel + L": pre-warm did not reach 'De-judder: motion estimated' within 30 s\n" + warmRes.Tail()).c_str());
				}

				g_harnessWidth = 3840;
				g_harnessHeight = 2160;
				g_harnessQueueCapacity = 16;
				g_harnessDelayBudgetMs = 200;
				g_harnessDolbyVision = dv;
				g_harnessDvFrames = dvPool;
				if (dv)
				{
					g_harnessLumaPicture.clear();
					g_harnessLumaShift = 0;
				}
				else
				{
					g_harnessLumaPicture = v210LumaPicture;
					g_harnessLumaShift = kShiftPx;
				}

				auto noteCameraLine = [&](const std::string& cam) {
					if (cam.empty())
						return;
					out.sawCameraStatus = true;
					out.lastCameraStatus = cam;
					if (cam.compare(0, 3, "on,") == 0)
						out.sawCameraActiveOn = true;
				};

				double lastPollSec = 11.0;
				FramePlan plan;
				plan.rateNumerator = 24000;
				plan.rateDenominator = 1001;
				plan.preRenderCount = kPoolFrames;
				plan.enforceSourceOnTime = true;
				// Leave 0..14 s completely untouched during startup/queue-fill, then sample sparingly every 3 s.
				plan.tick = [&](IVideoRenderer& rend, double elapsedSec) {
					if (elapsedSec < 14.0 || elapsedSec - lastPollSec < 3.0)
						return;
					lastPollSec = elapsedSec;
					CString modSt;
					if (VpvCalls::GetModuleStatus(&rend, "vp", modSt))
						noteCameraLine(extractCameraStatus(CStringA(modSt).GetString()));
				};

				const RunResult r = Run(enc, "gpu", 28.0, true, extra, false, &plan);

				g_harnessDelayBudgetMs = 0;
				g_harnessDolbyVision = false;
				g_harnessDvFrames.clear();
				g_harnessLumaPicture.clear();
				g_harnessLumaShift = 0;

				noteCameraLine(r.cameraStatus);
				out.tail = r.Tail();
				out.metrics = ParseAheadPairMetrics(r);
				out.renderTimeNvofFallbacks =
					CountLogged(r, "De-judder motion: optical-flow engine (computed on demand") +
					CountLogged(r, "De-judder motion: block searches (no optical-flow pair computed ahead)");
				out.droppedFrames = r.trend.empty() ? 0ull : r.trend.back().dropped;
				out.sceneCameraSummary = findSceneCameraSummary(r);

				char summary[960];
				std::snprintf(summary, sizeof(summary),
					"P0-2 [%s]: used=%llu missed=%llu share=%.1f%% (total %llu/%llu) renderTimeFallbacks=%d dropped=%llu camera=\"%s\" fallbacks=\"%s\" scSummary=\"%s\"\n",
					label,
					out.metrics.taken,
					out.metrics.missed,
					out.metrics.shareUsedPct(),
					out.metrics.totalTaken,
					out.metrics.totalTaken + out.metrics.totalMissed,
					out.renderTimeNvofFallbacks,
					static_cast<unsigned long long>(out.droppedFrames),
					out.lastCameraStatus.empty() ? "(absent)" : out.lastCameraStatus.c_str(),
					r.fallbacksStatus.c_str(),
					out.sceneCameraSummary.empty() ? "(none)" : out.sceneCameraSummary.c_str());
				Logger::WriteMessage(summary);

				AssertSourceKeptTime(r, wLabel.c_str());
				Assert::IsTrue(r.presented, (wLabel + L": must present live frames\n" + r.Tail()).c_str());
				Assert::AreEqual(0, CountLogged(r, "the camera fit's own optical-flow session"),
					(wLabel + L": Step 2 must NEVER open a second NVOF camera session\n" + r.Tail()).c_str());
				Assert::IsTrue(r.fallbacksStatus.find("nvof camera session") == std::string::npos,
					(wLabel + L": 'nvof camera session' fallback must never engage\n" + r.Tail()).c_str());
				Assert::IsTrue(r.fallbacksStatus.find("camera_model") == std::string::npos,
					(wLabel + L": camera_model session-disabled fallback must not engage\n" + r.Tail()).c_str());
				Assert::IsTrue(out.metrics.taken + out.metrics.missed > 0 && out.metrics.shareUsedPct() >= 80.0,
					(wLabel + L": requires >= 80% NVIDIA ahead pairs used in time: " + HarnessWide(summary) + L"\n" + r.Tail()).c_str());

				if (cameraOn)
				{
					Assert::IsTrue(out.sawCameraStatus,
						(wLabel + L": Camera: status line must be present when camera_model: on: " + HarnessWide(summary) + L"\n" + r.Tail()).c_str());
					Assert::IsTrue(out.sawCameraActiveOn,
						(wLabel + L": Camera: status line must reach active 'on, solid ...' state when camera_model: on: " + HarnessWide(summary) + L"\n" + r.Tail()).c_str());
					if (!out.sceneCameraSummary.empty())
					{
						unsigned long long scTotal = 0, scAct = 0;
						Assert::AreEqual(2, sscanf_s(out.sceneCameraSummary.c_str(), "SceneCamera: summary total=%llu active=%llu", &scTotal, &scAct),
							(wLabel + L": malformed SceneCamera summary line").c_str());
						Assert::IsTrue(scAct > 0,
							(wLabel + L": SceneCamera summary must record active pairs > 0 when camera_model: on: " + HarnessWide(summary) + L"\n" + r.Tail()).c_str());
					}
				}
				else
				{
					Assert::IsFalse(out.sawCameraStatus,
						(wLabel + L": Camera: status line must be absent when camera_model: off: " + HarnessWide(summary) + L"\n" + r.Tail()).c_str());
				}
				return out;
			};

			// M-27 (Claude Entry #40 Test a: repeat DV 3 times for transparent variance measurement while keeping
			// exact zero-slack median parity). Configurable via VP_TEST_CAMERA_DV_REPEATS (default 3 for DV, clamped 1..5).
			int dvRepeats = 3;
			{
				char* repEnv = nullptr;
				size_t repLen = 0;
				if (_dupenv_s(&repEnv, &repLen, "VP_TEST_CAMERA_DV_REPEATS") == 0 && repEnv && repEnv[0] != '\0')
				{
					const int parsed = std::atoi(repEnv);
					if (parsed >= 1 && parsed <= 5)
						dvRepeats = parsed;
				}
				std::free(repEnv);
			}
			auto medianDouble = [](std::vector<double> v) -> double {
				if (v.empty()) return 0.0;
				std::sort(v.begin(), v.end());
				const size_t mid = v.size() / 2u;
				return (v.size() % 2u == 1u) ? v[mid] : 0.5 * (v[mid - 1u] + v[mid]);
			};
			auto medianU64 = [](std::vector<unsigned long long> v) -> unsigned long long {
				if (v.empty()) return 0ull;
				std::sort(v.begin(), v.end());
				const size_t mid = v.size() / 2u;
				return (v.size() % 2u == 1u) ? v[mid] : (v[mid - 1u] + (v[mid] - v[mid - 1u]) / 2ull);
			};
			auto medianInt = [](std::vector<int> v) -> int {
				if (v.empty()) return 0;
				std::sort(v.begin(), v.end());
				const size_t mid = v.size() / 2u;
				return (v.size() % 2u == 1u) ? v[mid] : static_cast<int>(static_cast<int64_t>(v[mid - 1u]) + (static_cast<int64_t>(v[mid]) - static_cast<int64_t>(v[mid - 1u])) / 2);
			};

			struct FormatCase { const char* formatName; bool dv; };
			const FormatCase formats[] = {
				{ "4K v210",      false },
				{ "4K DV tunnel", true  },
			};
			for (const FormatCase& fc : formats)
			{
				const int repeats = dvRepeats;
				std::vector<double> offShares, onShares;
				std::vector<unsigned long long> offMissed, onMissed, offDrops, onDrops;
				std::vector<int> offRtFb, onRtFb;
				std::wstring lastOffTail, lastOnTail;

				for (int trial = 0; trial < repeats; ++trial)
				{
					const std::string suffix = repeats > 1
						? (" [trial " + std::to_string(trial + 1) + "/" + std::to_string(repeats) + "]")
						: std::string();
					const std::string offLabel = std::string(fc.formatName) + " camera_model=off" + suffix;
					const std::string onLabel = std::string(fc.formatName) + " camera_model=on" + suffix;
					const LegOutcome off = runLeg(offLabel.c_str(), fc.dv, false, trial > 0);
					const LegOutcome on = runLeg(onLabel.c_str(), fc.dv, true, trial > 0);

					offShares.push_back(off.metrics.shareUsedPct());
					onShares.push_back(on.metrics.shareUsedPct());
					offMissed.push_back(off.metrics.missed);
					onMissed.push_back(on.metrics.missed);
					offDrops.push_back(static_cast<unsigned long long>(off.droppedFrames));
					onDrops.push_back(static_cast<unsigned long long>(on.droppedFrames));
					offRtFb.push_back(off.renderTimeNvofFallbacks);
					onRtFb.push_back(on.renderTimeNvofFallbacks);
					lastOffTail = off.tail;
					lastOnTail = on.tail;

					char cmp[640];
					std::snprintf(cmp, sizeof(cmp),
						"P0-2 Parity [%s%s]: OFF=%.1f%% (%llu/%llu, missed=%llu, drops=%llu, rtFallbacks=%d) vs ON=%.1f%% (%llu/%llu, missed=%llu, drops=%llu, rtFallbacks=%d) camera=\"%s\"\n",
						fc.formatName, suffix.c_str(),
						off.metrics.shareUsedPct(), off.metrics.taken, off.metrics.taken + off.metrics.missed, off.metrics.missed,
						static_cast<unsigned long long>(off.droppedFrames), off.renderTimeNvofFallbacks,
						on.metrics.shareUsedPct(), on.metrics.taken, on.metrics.taken + on.metrics.missed, on.metrics.missed,
						static_cast<unsigned long long>(on.droppedFrames), on.renderTimeNvofFallbacks,
						on.lastCameraStatus.c_str());
					Logger::WriteMessage(cmp);
					if (!on.sceneCameraSummary.empty())
						Logger::WriteMessage(("P0-2 SceneCamera summary [" + std::string(fc.formatName) + suffix + "]: " + on.sceneCameraSummary + "\n").c_str());
				}

				const double medOffShare = medianDouble(offShares);
				const double medOnShare = medianDouble(onShares);
				const unsigned long long medOffMissed = medianU64(offMissed);
				const unsigned long long medOnMissed = medianU64(onMissed);
				const unsigned long long medOffDrops = medianU64(offDrops);
				const unsigned long long medOnDrops = medianU64(onDrops);
				const int medOffRtFb = medianInt(offRtFb);
				const int medOnRtFb = medianInt(onRtFb);

				char medMsg[640];
				std::snprintf(medMsg, sizeof(medMsg),
					"P0-2 Median [%s, %d trial(s)]: OFF=%.1f%% (missed=%llu, drops=%llu, rtFallbacks=%d) vs ON=%.1f%% (missed=%llu, drops=%llu, rtFallbacks=%d)\n",
					fc.formatName, repeats,
					medOffShare, medOffMissed, medOffDrops, medOffRtFb,
					medOnShare, medOnMissed, medOnDrops, medOnRtFb);
				Logger::WriteMessage(medMsg);

				// Entry #40 Test (a) + M-27: exact zero slack on the (1-trial v210 / 3-trial median DV) parity comparison.
				Assert::IsTrue(medOnShare >= medOffShare,
					(HarnessWide(fc.formatName) + L": camera_model=on median pairs-in-time share must be >= camera_model=off (no slack): " +
						HarnessWide(medMsg) + L"\nOFF tail:\n" + lastOffTail + L"\nON tail:\n" + lastOnTail).c_str());
				Assert::IsTrue(medOnMissed <= medOffMissed,
					(HarnessWide(fc.formatName) + L": camera_model=on median missed pairs must be <= camera_model=off: " +
						HarnessWide(medMsg) + L"\nOFF tail:\n" + lastOffTail + L"\nON tail:\n" + lastOnTail).c_str());
				Assert::IsTrue(medOnDrops <= medOffDrops,
					(HarnessWide(fc.formatName) + L": camera_model=on median dropped frames must be <= camera_model=off: " +
						HarnessWide(medMsg) + L"\nOFF tail:\n" + lastOffTail + L"\nON tail:\n" + lastOnTail).c_str());
				Assert::IsTrue(medOnRtFb <= medOffRtFb,
					(HarnessWide(fc.formatName) + L": camera_model=on median render-time NVOF fallbacks must be <= camera_model=off: " +
						HarnessWide(medMsg) + L"\nOFF tail:\n" + lastOffTail + L"\nON tail:\n" + lastOnTail).c_str());
			}
		}

		// Entry #40 Test (b) + M-03: real Original mode and VP-V camera_model=off bit-for-bit picture parity
		// on BOTH static AND panning dejudder_strength=0.25 streams through the real VideoProcessorVPRenderer.dll
		// player path, followed by mandatory pre-camera (985feb71c) cross-build parity gated via
		// HardwarePrerequisites::BaselineRendererOrSkip (never silently passing when VP_TEST_PRE_CAMERA_DLL is unset).
		BEGIN_TEST_METHOD_ATTRIBUTE(SceneCameraOriginalAndOffBitExactPictureParity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SceneCameraOriginalAndOffBitExactPictureParity)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("SceneCameraOriginalAndOffBitExactPictureParity")) return;

			constexpr int kW = 1920;
			constexpr int kH = 1080;
			constexpr int kPoolFrames = 16;
			constexpr int kShiftPx = 4;
			constexpr int kPeriodX = 64;
			auto hash01 = [](uint32_t x, uint32_t y, uint32_t seed) -> float {
				uint32_t h = x * 0x27d4eb2du ^ y * 0x165667b1u ^ seed * 0x9e3779b9u;
				h ^= h >> 15;
				h *= 0x85ebca6bu;
				h ^= h >> 13;
				h *= 0xc2b2ae35u;
				h ^= h >> 16;
				return static_cast<float>(h & 0x00ffffffu) / static_cast<float>(0x01000000u);
			};
			auto smoothNoiseOctave = [&](int x, int y, int cellX, int cellY, uint32_t seed) -> float {
				const int nx = kPeriodX / cellX;
				const int gx0 = (x / cellX) % nx;
				const int gx1 = (gx0 + 1) % nx;
				const int gy0 = y / cellY;
				const int gy1 = gy0 + 1;
				const float tx = static_cast<float>(x % cellX) / static_cast<float>(cellX);
				const float ty = static_cast<float>(y % cellY) / static_cast<float>(cellY);
				const float sx = tx * tx * (3.0f - 2.0f * tx);
				const float sy = ty * ty * (3.0f - 2.0f * ty);
				const float c00 = hash01(static_cast<uint32_t>(gx0), static_cast<uint32_t>(gy0), seed);
				const float c10 = hash01(static_cast<uint32_t>(gx1), static_cast<uint32_t>(gy0), seed);
				const float c01 = hash01(static_cast<uint32_t>(gx0), static_cast<uint32_t>(gy1), seed);
				const float c11 = hash01(static_cast<uint32_t>(gx1), static_cast<uint32_t>(gy1), seed);
				const float top = c00 + (c10 - c00) * sx;
				const float bot = c01 + (c11 - c01) * sx;
				return top + (bot - top) * sy;
			};
			std::vector<uint16_t> picture(static_cast<size_t>(kW) * kH);
			for (int y = 0; y < kH; ++y)
			{
				for (int x = 0; x < kW; ++x)
				{
					const float t = 0.55f * smoothNoiseOctave(x, y, 8, 8, 1u)
						+ 0.30f * smoothNoiseOctave(x, y, 16, 16, 2u)
						+ 0.15f * smoothNoiseOctave(x, y, 32, 32, 3u);
					picture[static_cast<size_t>(y) * kW + static_cast<size_t>(x)] = static_cast<uint16_t>(100.0f + t * 800.0f);
				}
			}
			// Negative-control panning picture: identical 2D texture plus a 64x64 zero-gradient flat gray patch at center
			// where block-matcher gradient vanishes while the scene camera plane fills the block from surrounding structure.
			std::vector<uint16_t> negPicture = picture;
			for (int y = kH / 2 - 32; y < kH / 2 + 32; ++y)
				for (int x = kW / 2 - 32; x < kW / 2 + 32; ++x)
					negPicture[static_cast<size_t>(y) * kW + static_cast<size_t>(x)] = 512u;

			auto warmPanningDejudder = [&](const char* label, const std::string& extra, const std::string& dllOverride) {
				struct DllRestoreGuard
				{
					std::string prev;
					explicit DllRestoreGuard(const std::string& next) : prev(g_harnessRendererDll) { g_harnessRendererDll = next; }
					~DllRestoreGuard() { g_harnessRendererDll = prev; }
				} dllGuard(dllOverride);

				g_harnessWidth = kW;
				g_harnessHeight = kH;
				g_harnessLumaPicture = picture;
				g_harnessLumaShift = kShiftPx;
				FramePlan warm;
				warm.rateNumerator = 24000;
				warm.rateDenominator = 1001;
				warm.step = [](int n) { return FrameStep{ true, n, 0 }; };
				const RunResult warmRes = Run(VideoFrameEncoding::V210, "gpu", 25.0, true, extra, false, &warm,
					"De-judder: motion estimated", 0.25);
				g_harnessLumaPicture.clear();
				g_harnessLumaShift = 0;
				Assert::IsTrue(warmRes.stopSeenSeconds >= 0.0,
					(HarnessWide(label) + L": panning pre-warm did not reach 'De-judder: motion estimated'\n" + warmRes.Tail()).c_str());
			};

			auto captureCodes = [&](const char* label, const std::string& extra, const std::string& dllOverride,
				bool panning, int& outW, int& outH, bool* outSawEstimated = nullptr) -> std::vector<int> {
				struct DllRestoreGuard
				{
					std::string prev;
					explicit DllRestoreGuard(const std::string& next) : prev(g_harnessRendererDll) { g_harnessRendererDll = next; }
					~DllRestoreGuard() { g_harnessRendererDll = prev; }
				} dllGuard(dllOverride);

				g_harnessWidth = kW;
				g_harnessHeight = kH;
				g_harnessLumaPicture = picture;
				g_harnessLumaShift = kShiftPx;
				FramePlan plan;
				plan.rateNumerator = 24000;
				plan.rateDenominator = 1001;
				plan.waitForRendering = true;
				plan.captureAtSeconds = panning ? 2.5 : 2.0;
				plan.retryRefusedCapture = true;
				if (panning)
					plan.step = [](int n) { return FrameStep{ true, n < 24 ? n : 24, 0 }; };
				else
					plan.step = [](int) { return FrameStep{ true, 0, 0 }; };
				const RunResult r = Run(VideoFrameEncoding::V210, "gpu", panning ? 5.0 : 4.0, true, extra, false, &plan);
				g_harnessLumaPicture.clear();
				g_harnessLumaShift = 0;

				const std::wstring wLabel = HarnessWide(label);
				Assert::IsTrue(r.created && r.presented, (wLabel + L": must create and present\n" + r.Tail()).c_str());
				Assert::IsFalse(r.Logged("vpv.cfg: parse warning") || r.Logged("vpv.cfg rejected"),
					(wLabel + L": test config must parse cleanly without fail-closed vpv.cfg rejection\n" + r.Tail()).c_str());
				if (outSawEstimated)
					*outSawEstimated = r.Logged("De-judder: motion estimated");
				Assert::IsFalse(r.captureMetadata.empty(), (wLabel + L": capture metadata missing\n" + r.Tail()).c_str());
				const std::vector<int> codes = LoadCaptureCodesExact(r.captureMetadata, outW, outH);
				Assert::IsFalse(codes.empty(), (wLabel + L": failed to load capture codes").c_str());
				int minCode = codes[0], maxCode = codes[0];
				for (int v : codes)
				{
					if (v < minCode) minCode = v;
					if (v > maxCode) maxCode = v;
				}
				Assert::IsTrue(maxCode > minCode, (wLabel + L": degenerate uniform capture").c_str());
				return codes;
			};

			auto assertBitExact = [](const char* label, const std::vector<int>& a, int aw, int ah, const std::vector<int>& b, int bw, int bh) {
				const std::wstring wLabel = HarnessWide(label);
				Assert::AreEqual(aw, bw, (wLabel + L": capture width mismatch").c_str());
				Assert::AreEqual(ah, bh, (wLabel + L": capture height mismatch").c_str());
				Assert::AreEqual(a.size(), b.size(), (wLabel + L": capture code count mismatch").c_str());
				int maxDiff = 0;
				size_t diffCount = 0;
				for (size_t i = 0; i < a.size(); ++i)
				{
					const int d = std::abs(a[i] - b[i]);
					if (d > maxDiff) maxDiff = d;
					if (d != 0) ++diffCount;
				}
				char msg[256];
				std::snprintf(msg, sizeof(msg), "Test(b) [%s]: %dx%d diffCount=%zu maxDiff=%d\n", label, aw, ah, diffCount, maxDiff);
				Logger::WriteMessage(msg);
				Assert::AreEqual<size_t>(0u, diffCount, (wLabel + L": expected 0-code bit-exact equality; " + HarnessWide(msg)).c_str());
			};

			// 1. Static bit-exact self-DLL checks.
			const std::string baseExact = std::string(kStillPictureSettings) + "temporal_dither: off\n";
			const std::string origCamOn = baseExact + "[vpv]\npipeline_original_pathway: on\n[vpv.camera]\ncamera_model: on\n";
			const std::string origCamOff = baseExact + "[vpv]\npipeline_original_pathway: on\n[vpv.camera]\ncamera_model: off\n";
			const std::string vpvCamOff = baseExact + "[vpv]\npipeline_original_pathway: off\n[vpv.camera]\ncamera_model: off\n";
			const std::string vpvCamOffLegacy = baseExact +
				"fast_objects: on\n"
				"[vpv]\npipeline_original_pathway: off\n"
				"[vpv.camera]\ncamera_model: off\ncamera_use_dejudder: on\ncamera_use_drive: on\ncamera_model_overlay: labels\n";

			int wOrigOn = 0, hOrigOn = 0, wOrigOff = 0, hOrigOff = 0;
			const std::vector<int> codesOrigOn = captureCodes("Original static camera_model=on", origCamOn, "", false, wOrigOn, hOrigOn);
			const std::vector<int> codesOrigOff = captureCodes("Original static camera_model=off", origCamOff, "", false, wOrigOff, hOrigOff);
			assertBitExact("Static Original camera_model=on vs camera_model=off", codesOrigOn, wOrigOn, hOrigOn, codesOrigOff, wOrigOff, hOrigOff);

			int wVpvOff = 0, hVpvOff = 0, wVpvOffLeg = 0, hVpvOffLeg = 0;
			const std::vector<int> codesVpvOff = captureCodes("VP-V static camera_model=off", vpvCamOff, "", false, wVpvOff, hVpvOff);
			const std::vector<int> codesVpvOffLeg = captureCodes("VP-V static camera_model=off + legacy switches", vpvCamOffLegacy, "", false, wVpvOffLeg, hVpvOffLeg);
			assertBitExact("Static VP-V camera_model=off vs camera_model=off + retired switches + fast_objects",
				codesVpvOff, wVpvOff, hVpvOff, codesVpvOffLeg, wVpvOffLeg, hVpvOffLeg);

			// 2. M-03: Panning dejudder_strength=0.25 bit-exact self-DLL checks (optical_flow=off for cross-build determinism).
			//    F3-04 scope note: this cross-build leg intentionally disables optical flow (optical_flow: off) to verify
			//    bit-exact non-OF panning determinism; live optical_flow: on camera status and negative-control behavior
			//    are verified separately in section 3 below.
			const std::string panBaseExact = std::string(kStillPictureSettings) +
				"temporal_dither: off\ndejudder_strength: 0.25\noptical_flow: off\n";
			const std::string panOrigCamOn = panBaseExact + "[vpv]\npipeline_original_pathway: on\n[vpv.camera]\ncamera_model: on\n";
			const std::string panOrigCamOff = panBaseExact + "[vpv]\npipeline_original_pathway: on\n[vpv.camera]\ncamera_model: off\n";
			const std::string panVpvCamOff = panBaseExact + "[vpv]\npipeline_original_pathway: off\n[vpv.camera]\ncamera_model: off\n";
			const std::string panVpvCamOffLegacy = panBaseExact +
				"fast_objects: on\n"
				"[vpv]\npipeline_original_pathway: off\n"
				"[vpv.camera]\ncamera_model: off\ncamera_use_dejudder: on\ncamera_use_drive: on\ncamera_model_overlay: labels\n";

			int wPanOrigOn = 0, hPanOrigOn = 0, wPanOrigOff = 0, hPanOrigOff = 0;
			const std::vector<int> codesPanOrigOn = captureCodes("Original panning dj=0.25 camera_model=on", panOrigCamOn, "", true, wPanOrigOn, hPanOrigOn);
			const std::vector<int> codesPanOrigOff = captureCodes("Original panning dj=0.25 camera_model=off", panOrigCamOff, "", true, wPanOrigOff, hPanOrigOff);
			assertBitExact("Panning dj=0.25 Original camera_model=on vs camera_model=off",
				codesPanOrigOn, wPanOrigOn, hPanOrigOn, codesPanOrigOff, wPanOrigOff, hPanOrigOff);

			warmPanningDejudder("VP-V panning dj=0.25 pre-warm", panVpvCamOff, "");
			bool sawEstOff = false, sawEstLeg = false;
			int wPanVpvOff = 0, hPanVpvOff = 0, wPanVpvOffLeg = 0, hPanVpvOffLeg = 0;
			const std::vector<int> codesPanVpvOff = captureCodes("VP-V panning dj=0.25 camera_model=off", panVpvCamOff, "", true, wPanVpvOff, hPanVpvOff, &sawEstOff);
			const std::vector<int> codesPanVpvOffLeg = captureCodes("VP-V panning dj=0.25 camera_model=off + legacy switches", panVpvCamOffLegacy, "", true, wPanVpvOffLeg, hPanVpvOffLeg, &sawEstLeg);
			Assert::IsTrue(sawEstOff && sawEstLeg,
				L"M-03: panning dejudder_strength=0.25 VP-V camera_model=off must actively run 'De-judder: motion estimated'");
			assertBitExact("Panning dj=0.25 VP-V camera_model=off vs camera_model=off + retired switches + fast_objects",
				codesPanVpvOff, wPanVpvOff, hPanVpvOff, codesPanVpvOffLeg, wPanVpvOffLeg, hPanVpvOffLeg);

			// 3. M-03 Same-config panning negative control (dejudder_strength=0.25, optical_flow=on, capture_upload=early):
			//    Verify camera_model=off leaves camera status ABSENT while camera_model=on reaches 'on, solid ...'
			//    with replaced > 0% and active > 0 in teardown summary on the exact same panning stream.
			auto runPanningNegLeg = [&](bool camOn, bool& outSawStatus, bool& outSawActive, std::string& outLastCam, int& outReplacedPct, unsigned long long& outScActive) {
				outSawStatus = false;
				outSawActive = false;
				outLastCam.clear();
				outReplacedPct = 0;
				outScActive = 0;

				auto noteCam = [&](const std::string& line) {
					if (line.empty()) return;
					outSawStatus = true;
					outLastCam = line;
					if (line.compare(0, 3, "on,") == 0)
					{
						outSawActive = true;
						int solid = 0, plane = 0, replaced = 0;
						if (sscanf_s(line.c_str(), "on, solid %d %%, on the plane %d %%, replaced %d %%",
							&solid, &plane, &replaced) == 3 && replaced > outReplacedPct)
						{
							outReplacedPct = replaced;
						}
					}
				};

				g_harnessWidth = kW;
				g_harnessHeight = kH;
				g_harnessQueueCapacity = 16;
				g_harnessDelayBudgetMs = 200;
				g_harnessLumaPicture = negPicture;
				g_harnessLumaShift = kShiftPx;
				double lastPoll = 4.0;
				FramePlan negPlan;
				negPlan.rateNumerator = 24000;
				negPlan.rateDenominator = 1001;
				negPlan.preRenderCount = kPoolFrames;
				negPlan.tick = [&](IVideoRenderer& rend, double elapsedSec) {
					if (elapsedSec < 5.0 || elapsedSec - lastPoll < 1.5)
						return;
					lastPoll = elapsedSec;
					CString modSt;
					if (VpvCalls::GetModuleStatus(&rend, "vp", modSt))
					{
						const std::string text = CStringA(modSt).GetString();
						size_t at = text.compare(0, 7, "camera=") == 0 ? 7 : text.find("\ncamera=");
						if (at != std::string::npos)
						{
							if (at != 7) at += 8;
							const size_t end = text.find('\n', at);
							noteCam(end == std::string::npos ? text.substr(at) : text.substr(at, end - at));
						}
					}
				};
				const std::string cfg = std::string("dejudder_strength: 0.25\ncapture_upload: early\n[vpv.camera]\ncamera_model: ")
					+ (camOn ? "on\n" : "off\n");
				const RunResult res = Run(VideoFrameEncoding::V210, "gpu", 12.0, true, cfg, false, &negPlan);
				g_harnessDelayBudgetMs = 0;
				g_harnessLumaPicture.clear();
				g_harnessLumaShift = 0;
				noteCam(res.cameraStatus);
				for (auto it = res.log.rbegin(); it != res.log.rend(); ++it)
				{
					const size_t pos = it->find("SceneCamera: summary");
					if (pos != std::string::npos)
					{
						unsigned long long scTotal = 0, scAct = 0;
						Assert::AreEqual(2, sscanf_s(it->substr(pos).c_str(), "SceneCamera: summary total=%llu active=%llu", &scTotal, &scAct),
							L"M-03 negative control: malformed SceneCamera summary line");
						outScActive = scAct;
						break;
					}
				}
				Assert::IsTrue(res.presented, (L"M-03 negative control must present frames\n" + res.Tail()).c_str());
				Assert::IsTrue(res.Logged("De-judder: motion estimated"),
					(L"M-03 negative control must run de-judder estimation\n" + res.Tail()).c_str());
			};
			{
				bool offSawStatus = false, offSawActive = false;
				std::string offLastCam;
				int offReplacedPct = 0;
				unsigned long long offScActive = 0;
				runPanningNegLeg(false, offSawStatus, offSawActive, offLastCam, offReplacedPct, offScActive);
				Assert::IsFalse(offSawStatus,
					(L"M-03 negative control: same-config panning camera_model=off must have absent camera status (got=\"" +
						HarnessWide(offLastCam) + L"\")").c_str());
				Assert::AreEqual<unsigned long long>(0ull, offScActive,
					L"M-03 negative control: same-config panning camera_model=off must log 0 SceneCamera active pairs");

				bool onSawStatus = false, onSawActive = false;
				std::string onLastCam;
				int onReplacedPct = 0;
				unsigned long long onScActive = 0;
				runPanningNegLeg(true, onSawStatus, onSawActive, onLastCam, onReplacedPct, onScActive);
				char negMsg[256];
				std::snprintf(negMsg, sizeof(negMsg),
					"Test(b) negative control: OFF(status=%d active=%llu) vs ON(active=%d replaced=%d%% scActive=%llu cam=\"%s\")\n",
					offSawStatus ? 1 : 0, offScActive, onSawActive ? 1 : 0, onReplacedPct, onScActive, onLastCam.c_str());
				Logger::WriteMessage(negMsg);
				Assert::IsTrue(onSawActive && onReplacedPct > 0 && onScActive > 0ull,
					(L"M-03 negative control: same-config panning camera_model=on must reach 'on, solid ...' with replaced > 0% and scActive > 0: " +
						HarnessWide(negMsg)).c_str());
			}

			// 4. M-03: Mandatory cross-build pre-camera (985feb71c) parity via house BaselineRendererOrSkip gate!
			//    Never silently passes as a self-DLL run when VP_TEST_PRE_CAMERA_DLL is unset or ABI-incompatible:
			//    emits SKIP-NO-BASELINE / SKIP-INCOMPATIBLE-BASELINE (and fails under VP_TEST_REQUIRE_HARDWARE=1).
			std::string preCameraDll;
			if (!HardwarePrerequisites::BaselineRendererOrSkip(
					"SceneCameraOriginalAndOffBitExactPictureParity",
					"VP_TEST_PRE_CAMERA_DLL",
					VP_LIBPLACEBO_PLUGIN_API_VERSION,
					preCameraDll))
				return;

			int wPreOrig = 0, hPreOrig = 0, wPreOff = 0, hPreOff = 0;
			const std::vector<int> codesPreOrig = captureCodes("Pre-camera 985feb71c static Original", origCamOff, preCameraDll, false, wPreOrig, hPreOrig);
			const std::vector<int> codesPreOff = captureCodes("Pre-camera 985feb71c static VP-V off", vpvCamOff, preCameraDll, false, wPreOff, hPreOff);
			assertBitExact("Static Current vs 985feb71c Original mode", codesOrigOff, wOrigOff, hOrigOff, codesPreOrig, wPreOrig, hPreOrig);
			assertBitExact("Static Current vs 985feb71c VP-V camera_model=off", codesVpvOff, wVpvOff, hVpvOff, codesPreOff, wPreOff, hPreOff);

			warmPanningDejudder("Pre-camera 985feb71c panning dj=0.25 pre-warm", panVpvCamOff, preCameraDll);
			bool sawEstPrePanOff = false;
			int wPrePanOrig = 0, hPrePanOrig = 0, wPrePanOff = 0, hPrePanOff = 0;
			const std::vector<int> codesPrePanOrig = captureCodes("Pre-camera 985feb71c panning dj=0.25 Original", panOrigCamOff, preCameraDll, true, wPrePanOrig, hPrePanOrig);
			const std::vector<int> codesPrePanOff = captureCodes("Pre-camera 985feb71c panning dj=0.25 VP-V off", panVpvCamOff, preCameraDll, true, wPrePanOff, hPrePanOff, &sawEstPrePanOff);
			Assert::IsTrue(sawEstPrePanOff, L"M-03: pre-camera 985feb71c panning dj=0.25 VP-V off must run 'De-judder: motion estimated'");
			assertBitExact("Panning dj=0.25 Current vs 985feb71c Original mode", codesPanOrigOff, wPanOrigOff, hPanOrigOff, codesPrePanOrig, wPrePanOrig, hPrePanOrig);
			assertBitExact("Panning dj=0.25 Current vs 985feb71c VP-V camera_model=off", codesPanVpvOff, wPanVpvOff, hPanVpvOff, codesPrePanOff, wPrePanOff, hPrePanOff);
		}

		// Entry #40 Test (c) + M-04: real 3:2 pulldown (23.976p in 59.94p, dejudder_pulldown: on) through the real
		// player path + real NVIDIA NVOF unit. Proves zero second NVOF camera session, proportional 1:1 NVOF pair
		// cadence (both ahead pairs and direct producer pairs/s + submits), 3:2 pulldown repeat-skip ratio,
		// scene camera reaching 'on, solid ...', and proportional teardown SceneCamera summary counts.
		BEGIN_TEST_METHOD_ATTRIBUTE(SceneCameraPulldownAndSingleNvofPairLivePlayerProof)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SceneCameraPulldownAndSingleNvofPairLivePlayerProof)
		{
			const HarnessScope harnessScope;
			if (!RequireHardwareOrSkip("SceneCameraPulldownAndSingleNvofPairLivePlayerProof")) return;

			constexpr int kW = 1920;
			constexpr int kH = 1080;
			constexpr int kPoolFrames = 16;
			constexpr int kShiftPx = 4;
			constexpr int kPeriodX = 64;
			auto hash01 = [](uint32_t x, uint32_t y, uint32_t seed) -> float {
				uint32_t h = x * 0x27d4eb2du ^ y * 0x165667b1u ^ seed * 0x9e3779b9u;
				h ^= h >> 15;
				h *= 0x85ebca6bu;
				h ^= h >> 13;
				h *= 0xc2b2ae35u;
				h ^= h >> 16;
				return static_cast<float>(h & 0x00ffffffu) / static_cast<float>(0x01000000u);
			};
			auto smoothNoiseOctave = [&](int x, int y, int cellX, int cellY, uint32_t seed) -> float {
				const int nx = kPeriodX / cellX;
				const int gx0 = (x / cellX) % nx;
				const int gx1 = (gx0 + 1) % nx;
				const int gy0 = y / cellY;
				const int gy1 = gy0 + 1;
				const float tx = static_cast<float>(x % cellX) / static_cast<float>(cellX);
				const float ty = static_cast<float>(y % cellY) / static_cast<float>(cellY);
				const float sx = tx * tx * (3.0f - 2.0f * tx);
				const float sy = ty * ty * (3.0f - 2.0f * ty);
				const float c00 = hash01(static_cast<uint32_t>(gx0), static_cast<uint32_t>(gy0), seed);
				const float c10 = hash01(static_cast<uint32_t>(gx1), static_cast<uint32_t>(gy0), seed);
				const float c01 = hash01(static_cast<uint32_t>(gx0), static_cast<uint32_t>(gy1), seed);
				const float c11 = hash01(static_cast<uint32_t>(gx1), static_cast<uint32_t>(gy1), seed);
				const float top = c00 + (c10 - c00) * sx;
				const float bot = c01 + (c11 - c01) * sx;
				return top + (bot - top) * sy;
			};
			std::vector<uint16_t> picture(static_cast<size_t>(kW) * kH);
			for (int y = 0; y < kH; ++y)
			{
				for (int x = 0; x < kW; ++x)
				{
					const float t = 0.55f * smoothNoiseOctave(x, y, 8, 8, 1u)
						+ 0.30f * smoothNoiseOctave(x, y, 16, 16, 2u)
						+ 0.15f * smoothNoiseOctave(x, y, 32, 32, 3u);
					picture[static_cast<size_t>(y) * kW + static_cast<size_t>(x)] = static_cast<uint16_t>(100.0f + t * 800.0f);
				}
			}

			// dejudder_pulldown defaults to off (VpvRendererFields.h:125); explicitly enable it so the real player
			// locks onto the 23.976p-in-59.94p (2 new of 5) 3:2 pulldown cadence.
			const std::string extra = "dejudder_strength: 0.25\ndejudder_pulldown: on\ncapture_upload: early\n[vpv.camera]\ncamera_model: on\n";
			// Warm shader cache first so the timed pulldown leg measures steady-state NVOF + camera behavior.
			{
				g_harnessWidth = kW;
				g_harnessHeight = kH;
				g_harnessQueueCapacity = 16;
				g_harnessDelayBudgetMs = 200;
				g_harnessLumaPicture = picture;
				g_harnessLumaShift = kShiftPx;
				FramePlan warm;
				warm.rateNumerator = 60000;
				warm.rateDenominator = 1001;
				warm.preRenderCount = kPoolFrames;
				warm.step = [](int n) { return FrameStep{ true, (n / 5) * 2 + ((n % 5) >= 2 ? 1 : 0), 0 }; };
				const RunResult warmRes = Run(VideoFrameEncoding::V210, "gpu", 25.0, true, extra, false, &warm,
					"De-judder: motion estimated", 0.25);
				g_harnessDelayBudgetMs = 0;
				g_harnessLumaPicture.clear();
				g_harnessLumaShift = 0;
				Assert::IsTrue(warmRes.stopSeenSeconds >= 0.0,
					(L"Test(c) pre-warm did not reach 'De-judder: motion estimated'\n" + warmRes.Tail()).c_str());
			}

			g_harnessWidth = kW;
			g_harnessHeight = kH;
			g_harnessQueueCapacity = 16;
			g_harnessDelayBudgetMs = 200;
			g_harnessLumaPicture = picture;
			g_harnessLumaShift = kShiftPx;

			bool sawActiveOn = false;
			std::string lastCam;
			double lastPoll = 8.0;
			FramePlan plan;
			plan.rateNumerator = 60000;
			plan.rateDenominator = 1001;
			plan.preRenderCount = kPoolFrames;
			plan.step = [](int n) { return FrameStep{ true, (n / 5) * 2 + ((n % 5) >= 2 ? 1 : 0), 0 }; };
			plan.tick = [&](IVideoRenderer& rend, double elapsedSec) {
				if (elapsedSec < 9.0 || elapsedSec - lastPoll < 2.0)
					return;
				lastPoll = elapsedSec;
				CString modSt;
				if (VpvCalls::GetModuleStatus(&rend, "vp", modSt))
				{
					const std::string text = CStringA(modSt).GetString();
					size_t at = text.compare(0, 7, "camera=") == 0 ? 7 : text.find("\ncamera=");
					if (at != std::string::npos)
					{
						if (at != 7) at += 8;
						const size_t end = text.find('\n', at);
						const std::string line = end == std::string::npos ? text.substr(at) : text.substr(at, end - at);
						lastCam = line;
						if (line.compare(0, 3, "on,") == 0)
							sawActiveOn = true;
					}
				}
			};
			const RunResult r = Run(VideoFrameEncoding::V210, "gpu", 20.0, true, extra, false, &plan);
			g_harnessDelayBudgetMs = 0;
			g_harnessLumaPicture.clear();
			g_harnessLumaShift = 0;
			if (!r.cameraStatus.empty())
			{
				lastCam = r.cameraStatus;
				if (lastCam.compare(0, 3, "on,") == 0)
					sawActiveOn = true;
			}

			const AheadPairMetrics m = ParseAheadPairMetrics(r);
			const unsigned long long totalPairs = m.totalTaken + m.totalMissed;
			const unsigned long long uniqueFilmFrames = (static_cast<unsigned long long>(r.framesSent) * 2ull + 4ull) / 5ull;

			unsigned long long scTotal = 0, scActive = 0, scWarm = 0, scRepeat = 0;
			std::string scSummaryLine;
			for (auto it = r.log.rbegin(); it != r.log.rend(); ++it)
			{
				const size_t pos = it->find("SceneCamera: summary");
				if (pos != std::string::npos)
				{
					scSummaryLine = it->substr(pos);
					(void)sscanf_s(scSummaryLine.c_str(),
						"SceneCamera: summary total=%llu active=%llu silent(warm=%llu repeat=%llu",
						&scTotal, &scActive, &scWarm, &scRepeat);
					break;
				}
			}

			// M-04: Parse ingress pulldown skipped repeat count from dejudderStatus (", pulldown ..., %llu repeats skipped";
			// MotionHostHelpers.cpp:626). On real live 3:2 pulldown, IngressPolicy.inl strips the 3 repeated frames per
			// 5-frame cycle before MotionWarp::Estimate so pulldownSkipped carries the ~60% repeat cadence while
			// SceneCameraStep5GpuTests::P1_1 directly proves SceneCameraEngine's internal in.isRepeat path.
			unsigned long long pulldownSkipped = 0;
			{
				const size_t repPos = r.dejudderStatus.find(" repeats skipped");
				if (repPos != std::string::npos)
				{
					size_t numStart = repPos;
					while (numStart > 0 && r.dejudderStatus[numStart - 1] >= '0' && r.dejudderStatus[numStart - 1] <= '9')
						--numStart;
					if (numStart < repPos)
						pulldownSkipped = std::strtoull(r.dejudderStatus.substr(numStart, repPos - numStart).c_str(), nullptr, 10);
				}
			}
			const unsigned long long totalRepeatsSkipped = pulldownSkipped + scRepeat;

			// M-04: Parse direct NVOF producer invocation rate ("motion engine standing for de-judder: %.1f pairs/s",
			// VectorEngine.cpp:459) and producer submit count ("producer submits %llu, producer dups %llu", VectorEngine.cpp:817).
			int standingRateCount = 0;
			double lastStandingPairsPerSec = 0.0;
			bool sawProducerSubmits = false;
			unsigned long long producerSubmits = 0, producerDups = 0;
			for (const std::string& line : r.log)
			{
				const size_t stPos = line.find("motion engine standing for de-judder:");
				if (stPos != std::string::npos)
				{
					double rate = 0.0;
					if (sscanf_s(line.c_str() + stPos, "motion engine standing for de-judder: %lf pairs/s", &rate) == 1)
					{
						++standingRateCount;
						lastStandingPairsPerSec = rate;
					}
				}
				const size_t psPos = line.find("producer submits ");
				if (psPos != std::string::npos)
				{
					unsigned long long subs = 0, dups = 0;
					if (sscanf_s(line.c_str() + psPos, "producer submits %llu, producer dups %llu", &subs, &dups) == 2)
					{
						sawProducerSubmits = true;
						producerSubmits = subs;
						producerDups = dups;
					}
				}
			}

			char msg[960];
			std::snprintf(msg, sizeof(msg),
				"Test(c) pulldown: framesSent=%zu uniqueFilm~%llu nvofTotalPairs=%llu used=%llu missed=%llu share=%.1f%% "
				"nvofStandingLines=%d lastStanding=%.1f/s prodSubmits=%llu(seen=%d,dups=%llu) "
				"pulldownSkipped=%llu scTotal=%llu scActive=%llu scRepeat=%llu camera=\"%s\" summary=\"%s\"\n",
				r.framesSent, uniqueFilmFrames, totalPairs, m.taken, m.missed, m.shareUsedPct(),
				standingRateCount, lastStandingPairsPerSec, producerSubmits, sawProducerSubmits ? 1 : 0, producerDups,
				pulldownSkipped, scTotal, scActive, scRepeat, lastCam.c_str(), scSummaryLine.c_str());
			Logger::WriteMessage(msg);

			Assert::IsTrue(r.presented, (L"Test(c): must present 3:2 pulldown frames\n" + r.Tail()).c_str());
			Assert::IsTrue(r.Logged("Pulldown:") && r.Logged("(2 new of 5)"),
				(L"Test(c): live player must lock 3:2 pulldown '(2 new of 5)'\n" + r.Tail()).c_str());
			Assert::AreEqual(0, CountLogged(r, "the camera fit's own optical-flow session"),
				(L"Test(c): must NEVER open a second NVOF camera session\n" + r.Tail()).c_str());
			Assert::AreEqual(0, CountLogged(r, "NVOF guard: a second NvOpticalFlow::Engine session"),
				(L"Test(c): runtime NVOF one-engine guard must log 0 violations\n" + r.Tail()).c_str());
			Assert::IsTrue(r.fallbacksStatus.find("nvof camera session") == std::string::npos,
				(L"Test(c): 'nvof camera session' fallback must never engage\n" + r.Tail()).c_str());
			Assert::IsTrue(uniqueFilmFrames > 100ull, (L"Test(c): insufficient pulldown frames sent: " + HarnessWide(msg)).c_str());
			Assert::IsTrue(m.taken + m.missed > 0 && m.shareUsedPct() >= 80.0,
				(L"Test(c): requires >= 80% NVIDIA ahead pairs used in time: " + HarnessWide(msg) + L"\n" + r.Tail()).c_str());
			// M-04/F3-02 proportional lower + upper bounds on ahead pairs (rejects both degenerate tiny totalPairs and doubled/60p!).
			Assert::IsTrue(totalPairs * 4ull >= uniqueFilmFrames * 3ull,
				(L"Test(c) F3-02: ahead pairs must cover >= 75% of unique film frames (rejects degenerate low totalPairs): " +
					HarnessWide(msg) + L"\n" + r.Tail()).c_str());
			Assert::IsTrue(totalPairs <= uniqueFilmFrames + 16ull,
				(L"Test(c): NVOF pairs must run ~1:1 with unique 23.976p film cadence (not doubled/60p): " + HarnessWide(msg) + L"\n" + r.Tail()).c_str());
			// M-04/F3-02 direct NVOF invocation rate & submit count checks (not only ahead-schedule taken+missed!).
			Assert::IsTrue(standingRateCount > 0 && lastStandingPairsPerSec >= 20.0 && lastStandingPairsPerSec <= 27.5,
				(L"Test(c) F3-02: direct NVOF 'motion engine standing for de-judder' rate must be in [20.0, 27.5] pairs/s (23.976p film cadence): " +
					HarnessWide(msg) + L"\n" + r.Tail()).c_str());
			// F3-01/P3-F3-01: unconditionally require direct NVOF producer submits logging; >= 60% lower bound accounts
			// for the 5.0 s vectorStatsTick interval (VectorEngine.cpp:799) on a 20.0 s run.
			Assert::IsTrue(sawProducerSubmits,
				(L"Test(c) F3-01: must log direct NVOF 'producer submits ..., producer dups ...': " +
					HarnessWide(msg) + L"\n" + r.Tail()).c_str());
			Assert::IsTrue(producerSubmits * 10ull >= uniqueFilmFrames * 6ull && producerSubmits <= uniqueFilmFrames + 32ull,
				(L"Test(c) P3-F3-01: direct NVOF producer submits must match 1:1 unique film cadence (>= 60% accounting for 5 s stats-tick window, <= uniqueFilm + 32): " +
					HarnessWide(msg) + L"\n" + r.Tail()).c_str());
			Assert::IsTrue(sawActiveOn,
				(L"Test(c): scene camera must reach active 'on, solid ...' state on 3:2 pulldown: " + HarnessWide(msg) + L"\n" + r.Tail()).c_str());
			Assert::IsFalse(scSummaryLine.empty(),
				(L"Test(c): teardown must log 'SceneCamera: summary'\n" + r.Tail()).c_str());
			// M-04/F3-02 proportional 3:2 pulldown cadence bounds on SceneCamera summary & player repeat skipping (rejects degenerate 1/1).
			Assert::IsTrue(scTotal * 4ull >= uniqueFilmFrames * 3ull,
				(L"Test(c) F3-02: SceneCamera: summary scTotal must be >= 0.75 * uniqueFilmFrames: " + HarnessWide(msg)).c_str());
			Assert::IsTrue(scActive * 2ull >= uniqueFilmFrames,
				(L"Test(c) F3-02: SceneCamera: summary scActive must be >= 0.50 * uniqueFilmFrames (rejects degenerate active=1): " + HarnessWide(msg)).c_str());
			Assert::IsTrue(pulldownSkipped >= uniqueFilmFrames,
				(L"Test(c) F3-02: live player 3:2 pulldown repeats skipped must be >= uniqueFilmFrames directly (not conflated with scRepeat): " + HarnessWide(msg)).c_str());
			Assert::IsTrue(totalRepeatsSkipped >= scActive,
				(L"Test(c) M-04: on 3:2 pulldown (~60% repeats vs ~40% film advances), repeats skipped must be >= scActive: " + HarnessWide(msg)).c_str());
		}
	};
}
