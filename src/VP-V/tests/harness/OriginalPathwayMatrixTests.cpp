// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Step 0 Multi-Domain, Multi-Format Original-Pathway Identity Proof (Blueprint Section 12.1).
//
// Proves byte-identical R10 output (raw_r10_sha256) between VP-V's Original pathway
// (`pipeline_original_pathway: on`) and Bill's unmodified renderer DLL (`VP_TEST_BILL_RENDERER_DLL`)
// across all 3 signal domains (SDR BT.709, HDR10 BT.2020/PQ10, Dolby Vision RGB tunnel with
// L1/L2/L5/L8 metadata) and all 5 native pixel encodings (`V210`, `P010`, `P210`, `R210`,
// `BGRA_8BIT`), plus dual in-test negative controls:
//   (A) Cross-domain VP-V active control across SDR, HDR10, and Dolby Vision (vpvHash != billHash).
//   (B) Test-only deliberate Original-pathway perturbation leak probe (`TestPerturbationGuard`
//       injecting an exact 1-LSB = 1/1023 R-channel perturbation via a scoped temporary user
//       shader while `pipeline_original_pathway: on` is active), asserting both that the leak
//       is caught (`perturbedOriginalHash != billHash`) and that exiting the RAII guard scope
//       immediately restores `cleanOriginalHash == billHash` (Rule 2 zero-leakage proof).
//
// Companion method `BaselineMatrixIdentityVsPreRegraft` mirrors the multi-domain, multi-format
// matrix against a pre-regraft VP-V baseline DLL (`VP_TEST_BASELINE_RENDERER_DLL`) with optional
// `VP_TEST_BASELINE_CONFIGS=extraction` coverage.

#include "pch.h"
#include "CppUnitTest.h"

#include <atlbase.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi.h>
#include <wincodec.h>
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "windowscodecs.lib")

#include <ColorSpace.h>
#include <ConfigFile.h>
#include <DisplayMode.h>
#include <DolbyVisionTunnelSourceState.h>
#include <EOTF.h>
#include <HDRData.h>
#include <IRenderer.h>
#include <ITimingClock.h>
#include <P210FrameLayout.h>
#include <UnifiedProfileRuntime.h>
#include <VideoFrame.h>
#include <VideoFrameEncoding.h>
#include <VideoState.h>
#include <dv_loopback/DvCaptureContainer.h>
#include <dv_loopback/DvTunnelPacker.h>
#include <vprenderer/LibplaceboRendererPluginApi.h>

#include <VP-V/abi/VpvHostCalls.h>
#include <VP-V/abi/VpvPluginGuard.h>
#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/tests/SlotOverrideLayout.h>
#include <VP-V/tests/support/BaselineRenderer.h>
#include <VP-V/tests/support/DolbyVisionTunnelSender.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace
{
	// Derived 10-bit quantization unit (1 LSB of 10-bit output = 1 / (2^10 - 1)).
	constexpr double kMinTenBitContrastStdDev = 1.0 / 1023.0;
	constexpr int kMatrixWidth = 1920;
	constexpr int kMatrixHeight = 1080;
	constexpr int kMatrixWindowWidth = 640;
	constexpr int kMatrixWindowHeight = 360;
	constexpr size_t kMatrixQueueCapacity = 8;

	// Dithering and deband off: temporal dither is frame-varying, so deterministic R10 SHA-256
	// comparison requires both off on both renderer DLLs.
	const char* const kDeterministicProfileBase = "[vprenderer.Default]\ndithering: off\ndeband: off\n";

	std::mutex g_matrixLogMutex;
	std::vector<std::string> g_matrixLog;

	void __cdecl MatrixCaptureLog(const char* message)
	{
		std::lock_guard<std::mutex> guard(g_matrixLogMutex);
		g_matrixLog.emplace_back(message ? message : "");
	}

	struct MatrixCallback : IRendererCallback
	{
		std::atomic<int> state{ -1 };
		void OnRendererState(RendererState s, uint32_t) override { state = static_cast<int>(s); }
		void OnRendererDetailString(const CString&, uint32_t) override {}
	};

	struct MatrixSourceBuffer : IUnknown
	{
		std::atomic<long> references{ 1 };
		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
		{
			if (riid == __uuidof(IUnknown))
			{
				*out = this;
				AddRef();
				return S_OK;
			}
			*out = nullptr;
			return E_NOINTERFACE;
		}
		ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++references); }
		ULONG STDMETHODCALLTYPE Release() override { return static_cast<ULONG>(--references); }
	};

	struct MatrixClock : ITimingClock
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
		const TCHAR* TimingClockDescription() override { return TEXT("matrix QPC"); }
	};

	std::string MatrixEnvText(const char* name)
	{
		char* v = nullptr;
		size_t n = 0;
		const std::string text = _dupenv_s(&v, &n, name) == 0 && v ? v : "";
		std::free(v);
		return text;
	}

	void SetBothEnvA(const char* name, const std::string* value)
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

	void SetBothEnvW(const wchar_t* name, const std::wstring* value)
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

	bool OnHardwareGpu()
	{
		return MatrixEnvText("VP_TEST_GPU") == "hardware";
	}

	bool RequireHardwareOrSkip(const char* testName)
	{
		return HardwarePrerequisites::RequireOrSkip(
			HardwarePrerequisites::Kind::Gpu, testName, OnHardwareGpu(), "VP_TEST_GPU is not hardware");
	}

	std::wstring WideOf(const std::string& s)
	{
		return std::wstring(s.begin(), s.end());
	}

	std::string MatrixHere()
	{
		char here[MAX_PATH] = {};
		HMODULE self = nullptr;
		GetModuleHandleExA(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCSTR>(&MatrixCaptureLog), &self);
		GetModuleFileNameA(self, here, MAX_PATH);
		const std::string binary(here);
		const size_t slash = binary.find_last_of("\\/");
		return slash == std::string::npos ? std::string() : binary.substr(0, slash + 1);
	}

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
		if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &timing)) &&
			timing.rateRefresh.uiDenominator > 0 && timing.rateRefresh.uiNumerator > 0)
			return static_cast<double>(timing.rateRefresh.uiNumerator) / static_cast<double>(timing.rateRefresh.uiDenominator);
		DEVMODEW mode{};
		mode.dmSize = sizeof(mode);
		if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1)
			return static_cast<double>(mode.dmDisplayFrequency);
		return 60.0;
	}

	// All harness env vars saved and restored by MatrixEnvScope (includes caller-owned
	// VP_TEST_ADAPTER / VP_TEST_ENTRANCE_ONCE so every test method restores caller state).
	const wchar_t* const kMatrixSavedEnvVars[] = {
		L"VP_TEST_SCREENSHOT_DIR",
		L"VP_TEST_ADAPTER",
		L"VP_TEST_ENTRANCE_ONCE",
		L"VP_TEST_SHADER_DIR",
		L"VP_TEST_SHADER_CACHE_DIR",
		L"VP_TEST_HARNESS_BETA"
	};

	// Strictly test-owned env vars cleared by TEST_METHOD_CLEANUP (never wipes caller-owned
	// VP_TEST_ADAPTER or VP_TEST_ENTRANCE_ONCE between test methods).
	const wchar_t* const kMatrixTestOwnedEnvVars[] = {
		L"VP_TEST_SCREENSHOT_DIR",
		L"VP_TEST_SHADER_DIR",
		L"VP_TEST_SHADER_CACHE_DIR",
		L"VP_TEST_HARNESS_BETA"
	};

	// Saves and unconditionally restores all harness environment variables (Rule 2).
	class MatrixEnvScope
	{
	public:
		MatrixEnvScope()
		{
			for (const wchar_t* name : kMatrixSavedEnvVars)
			{
				const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
				if (size == 0)
				{
					saved_.push_back({ false, std::wstring() });
					continue;
				}
				std::wstring val(size, L'\0');
				const DWORD got = GetEnvironmentVariableW(name, &val[0], size);
				val.resize(got < size ? got : size - 1);
				saved_.push_back({ true, val });
			}
		}
		MatrixEnvScope(const MatrixEnvScope&) = delete;
		MatrixEnvScope& operator=(const MatrixEnvScope&) = delete;
		~MatrixEnvScope()
		{
			for (size_t i = 0; i < saved_.size(); ++i)
				SetBothEnvW(kMatrixSavedEnvVars[i], saved_[i].first ? &saved_[i].second : nullptr);
			Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown);
		}

	private:
		std::vector<std::pair<bool, std::wstring>> saved_;
	};

	void ResetMatrixEnvDefaults()
	{
		for (const wchar_t* name : kMatrixTestOwnedEnvVars)
			SetBothEnvW(name, nullptr);
		Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown);
	}

	void RemoveFolderTreeW(const std::wstring& folder)
	{
		WIN32_FIND_DATAW data{};
		const HANDLE find = FindFirstFileW((folder + L"\\*").c_str(), &data);
		if (find != INVALID_HANDLE_VALUE)
		{
			do
			{
				const std::wstring name = data.cFileName;
				if (name == L"." || name == L"..")
					continue;
				const std::wstring path = folder + L"\\" + name;
				if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
					RemoveFolderTreeW(path);
				else
				{
					SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
					DeleteFileW(path.c_str());
				}
			} while (FindNextFileW(find, &data));
			FindClose(find);
		}
		RemoveDirectoryW(folder.c_str());
	}

	struct ScratchCaptureFolder
	{
		explicit ScratchCaptureFolder(const wchar_t* name)
		{
			wchar_t tempPath[MAX_PATH] = {};
			GetTempPathW(MAX_PATH, tempPath);
			path = std::wstring(tempPath) + name;
			CreateDirectoryW(path.c_str(), nullptr);
			Clear();
			SetBothEnvW(L"VP_TEST_SCREENSHOT_DIR", &path);
		}
		ScratchCaptureFolder(const ScratchCaptureFolder&) = delete;
		ScratchCaptureFolder& operator=(const ScratchCaptureFolder&) = delete;
		~ScratchCaptureFolder()
		{
			SetBothEnvW(L"VP_TEST_SCREENSHOT_DIR", nullptr);
			Clear();
			RemoveDirectoryW(path.c_str());
		}
		void Clear() const
		{
			WIN32_FIND_DATAW data{};
			const HANDLE find = FindFirstFileW((path + L"\\*").c_str(), &data);
			if (find == INVALID_HANDLE_VALUE)
				return;
			do
			{
				if (!(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
					DeleteFileW((path + L"\\" + data.cFileName).c_str());
			} while (FindNextFileW(find, &data));
			FindClose(find);
		}
		std::wstring path;
	};

	// Negative Control B (Blueprint Section 12.1): Test-only RAII perturbation guard (zero Bill-file edits).
	// Stages an exact 1-LSB (1.0 / 1023.0) ten-bit R-channel perturbation mpv user shader inside a
	// temporary shader directory pointed to by VP_TEST_SHADER_DIR and exposes the [shader.standard.*]
	// stanza + profile name so the harness injects a deterministic 1-code leak WHILE
	// `pipeline_original_pathway: on` is active. Exiting scope deletes the temp shader folder and
	// restores VP_TEST_SHADER_DIR unconditionally so clean Original runs restore cleanOriginalHash == billHash.
	// Wave 4 durability note: because Bill's renderer honors explicit user shaders via SelectShaderProfiles,
	// this probe remains valid on Original pathway; if a future change ever alters user-shader gating on
	// Original pathway, the test fails closed on `shadersSelected` / hash equality (never silently vacuous).
	class TestPerturbationGuard
	{
	public:
		TestPerturbationGuard()
		{
			const DWORD sz = GetEnvironmentVariableW(L"VP_TEST_SHADER_DIR", nullptr, 0);
			if (sz > 0)
			{
				prevShaderDir_.resize(sz, L'\0');
				const DWORD got = GetEnvironmentVariableW(L"VP_TEST_SHADER_DIR", &prevShaderDir_[0], sz);
				prevShaderDir_.resize(got < sz ? got : sz - 1);
				hadPrevShaderDir_ = true;
			}
			wchar_t tempPath[MAX_PATH] = {};
			GetTempPathW(MAX_PATH, tempPath);
			rootDir_ = std::wstring(tempPath) + L"vp-orig-leak-probe-" + std::to_wstring(GetCurrentProcessId());
			const std::wstring shadersDir = rootDir_ + L"\\shaders";
			CreateDirectoryW(rootDir_.c_str(), nullptr);
			CreateDirectoryW(shadersDir.c_str(), nullptr);
			const std::wstring glslPath = shadersDir + L"\\VpvTest1LsbProbe.glsl";
			{
				std::ofstream out(glslPath, std::ios::trunc | std::ios::binary);
				Assert::IsTrue(out.is_open(), L"TestPerturbationGuard failed to open temp shader file");
				out << "//!HOOK OUTPUT\n"
					<< "//!BIND HOOKED\n"
					<< "//!DESC VP-V Test-Only 1-LSB Original Pathway Leak Probe\n"
					<< "vec4 hook()\n"
					<< "{\n"
					<< "    vec4 c = HOOKED_tex(HOOKED_pos);\n"
					<< "    // Exact 1-code perturbation (1 / 1023) without clipping at 0 or 1.\n"
					<< "    c.r = c.r < 0.5 ? (c.r + (1.0 / 1023.0)) : (c.r - (1.0 / 1023.0));\n"
					<< "    return c;\n"
					<< "}\n";
				out.flush();
				Assert::IsTrue(out.good(), L"TestPerturbationGuard failed to write temp shader file");
			}
			SetBothEnvW(L"VP_TEST_SHADER_DIR", &rootDir_);
		}
		TestPerturbationGuard(const TestPerturbationGuard&) = delete;
		TestPerturbationGuard& operator=(const TestPerturbationGuard&) = delete;
		~TestPerturbationGuard()
		{
			SetBothEnvW(L"VP_TEST_SHADER_DIR", hadPrevShaderDir_ ? &prevShaderDir_ : nullptr);
			RemoveFolderTreeW(rootDir_);
		}

		std::string ShaderConfigStanza() const
		{
			return
				"[shader.standard]\n"
				"type: multi\n"
				"label: Off\n"
				"[shader.standard.vpv_test_1lsb_probe]\n"
				"shader_type: custom\n"
				"label: Test 1-LSB Leak Probe\n"
				"stage: post_resize\n"
				"order: 99\n"
				"glsl_file: VpvTest1LsbProbe.glsl\n";
		}

		std::vector<std::string> ShaderProfiles() const
		{
			return { "standard.vpv_test_1lsb_probe" };
		}

	private:
		bool hadPrevShaderDir_ = false;
		std::wstring prevShaderDir_;
		std::wstring rootDir_;
	};

	class MatrixRunResources
	{
	public:
		using Destroy = void(__cdecl*)(IVideoRenderer*);
		MatrixRunResources() = default;
		MatrixRunResources(const MatrixRunResources&) = delete;
		MatrixRunResources& operator=(const MatrixRunResources&) = delete;
		~MatrixRunResources()
		{
			try { Release(); }
			catch (...) {}
		}
		void SetModule(HMODULE module) { dll_ = module; }
		void SetWindow(HWND window) { hwnd_ = window; }
		void SetRenderer(IVideoRenderer* created, Destroy destroyFn) { renderer_ = created; destroy_ = destroyFn; }
		void Started() { started_ = true; }
		void ReleaseRenderer()
		{
			if (renderer_)
			{
				if (started_)
					renderer_->Stop();
				if (destroy_)
					destroy_(renderer_);
			}
			renderer_ = nullptr;
			started_ = false;
		}
		void Release()
		{
			ReleaseRenderer();
			if (hwnd_)
				DestroyWindow(hwnd_);
			hwnd_ = nullptr;
			if (dll_)
				FreeLibrary(dll_);
			dll_ = nullptr;
		}

	private:
		HMODULE dll_ = nullptr;
		IVideoRenderer* renderer_ = nullptr;
		Destroy destroy_ = nullptr;
		bool started_ = false;
		HWND hwnd_ = nullptr;
	};

	// Strips [vpv] / [vpv.*] sections and VP-only keys so Bill's DLL receives a pure Bill config.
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
				const std::string section = close == std::string::npos ?
					std::string() : line.substr(first + 1, close - first - 1);
				inVpv = section == "vpv" || section.rfind("vpv.", 0) == 0;
			}
			if (inVpv)
				continue;
			const size_t colon = line.find(':');
			if (colon != std::string::npos && first != std::string::npos && line[first] != '#' && line[first] != ';')
			{
				std::string key = line.substr(first, colon - first);
				while (!key.empty() && (key.back() == ' ' || key.back() == '\t'))
					key.pop_back();
				if (SlotOverrideLayout::IsVpvSectionKey(key))
					continue;
			}
			out += line + "\n";
		}
		return out;
	}

	std::string ResolveShaderDirForDll(const std::string& dllPath)
	{
		auto hasShaders = [](const std::string& dir) {
			return !dir.empty() &&
				GetFileAttributesA((dir + "\\shaders\\SDR tone shape.glsl").c_str()) != INVALID_FILE_ATTRIBUTES;
		};
		if (!dllPath.empty())
		{
			const size_t slash1 = dllPath.find_last_of("\\/");
			if (slash1 != std::string::npos)
			{
				const std::string dllDir = dllPath.substr(0, slash1);
				if (hasShaders(dllDir))
					return dllDir;
				const size_t slash2 = dllDir.find_last_of("\\/");
				if (slash2 != std::string::npos)
				{
					const std::string parentDir = dllDir.substr(0, slash2);
					if (hasShaders(parentDir))
						return parentDir;
				}
			}
		}
		std::string here = MatrixHere();
		while (!here.empty() && (here.back() == '\\' || here.back() == '/'))
			here.pop_back();
		if (hasShaders(here))
			return here;
		const size_t slash = here.find_last_of("\\/");
		if (slash != std::string::npos)
		{
			const std::string parent = here.substr(0, slash);
			if (hasShaders(parent))
				return parent;
		}
		return std::string();
	}

	bool LastRunAdapterName(std::string& name)
	{
		const std::string dxgiKey = "libplacebo DXGI adapter: name=";
		const std::string initKey = "libplacebo initialized: D3D11 on ";
		name.clear();
		std::lock_guard<std::mutex> guard(g_matrixLogMutex);
		for (const std::string& line : g_matrixLog)
		{
			const size_t at = line.find(dxgiKey);
			if (at == std::string::npos)
				continue;
			const size_t from = at + dxgiKey.size();
			const size_t end = line.find(" luid=", from);
			name = line.substr(from, end == std::string::npos ? std::string::npos : end - from);
			return !name.empty();
		}
		for (const std::string& line : g_matrixLog)
		{
			const size_t at = line.find(initKey);
			if (at == std::string::npos)
				continue;
			const size_t from = at + initKey.size();
			const size_t comma = line.find(',', from);
			name = line.substr(from, comma == std::string::npos ? std::string::npos : comma - from);
			return !name.empty();
		}
		return false;
	}

	// Same fail-closed adapter-pair verification pattern as RendererCaptureHarnessTests::VerifyAdapterPair.
	void VerifyAdapterPair(
		const std::string& label,
		const std::string& tagA, const std::string& adapterA, bool parsedA,
		const std::string& tagB, const std::string& adapterB, bool parsedB,
		const std::string& wantAdapter,
		std::string& failures)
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

	std::string ParseCaptureHash(const std::string& metadataPath)
	{
		if (metadataPath.empty())
			return std::string();
		std::ifstream in(WideOf(metadataPath));
		std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		const size_t k = text.find("\"raw_r10_sha256\": \"");
		return k == std::string::npos ? std::string() : text.substr(k + 19, 64);
	}

	std::vector<int> LoadCaptureCodesExact(const std::string& jsonPath, int& w, int& h)
	{
		std::vector<int> codes;
		w = h = 0;
		if (jsonPath.size() < 5)
			return codes;
		const std::string png = jsonPath.substr(0, jsonPath.size() - 5) + ".png";
		const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		struct ComGuard { bool uninit; ~ComGuard() { if (uninit) CoUninitialize(); } } comGuard{ SUCCEEDED(comHr) };
		CComPtr<IWICImagingFactory> factory;
		if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))))
			return codes;
		CComPtr<IWICBitmapDecoder> decoder;
		const std::wstring wpng = WideOf(png);
		if (FAILED(factory->CreateDecoderFromFilename(wpng.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder)))
			return codes;
		CComPtr<IWICBitmapFrameDecode> frame;
		if (FAILED(decoder->GetFrame(0, &frame)))
			return codes;
		WICPixelFormatGUID format{};
		frame->GetPixelFormat(&format);
		const bool rgba = format == GUID_WICPixelFormat64bppRGBA;
		if (!rgba && format != GUID_WICPixelFormat48bppRGB)
			return codes;
		const size_t channels = rgba ? 4 : 3;
		UINT uw = 0, uh = 0;
		frame->GetSize(&uw, &uh);
		std::vector<uint16_t> samples(static_cast<size_t>(uw) * uh * channels);
		if (FAILED(frame->CopyPixels(nullptr, static_cast<UINT>(uw * channels * 2),
			static_cast<UINT>(samples.size() * 2), reinterpret_cast<BYTE*>(samples.data()))))
			return codes;
		w = static_cast<int>(uw);
		h = static_cast<int>(uh);
		codes.resize(static_cast<size_t>(uw) * uh * 3);
		for (size_t i = 0; i < static_cast<size_t>(uw) * uh; ++i)
			for (size_t c = 0; c < 3; ++c)
				codes[i * 3 + c] = samples[i * channels + c] >> 6;
		return codes;
	}

	double ComputeR10StdDev(const std::string& metadataPath)
	{
		if (metadataPath.empty())
			return 0.0;
		int cw = 0, ch = 0;
		const std::vector<int> codes = LoadCaptureCodesExact(metadataPath, cw, ch);
		if (cw <= 0 || ch <= 0 || codes.empty())
			return 0.0;
		double sum = 0.0, sumSq = 0.0;
		for (int v : codes)
		{
			const double x = static_cast<double>(v) / 1023.0;
			sum += x;
			sumSq += x * x;
		}
		const double mean = sum / static_cast<double>(codes.size());
		const double var = (std::max)(0.0, sumSq / static_cast<double>(codes.size()) - mean * mean);
		return std::sqrt(var);
	}

	// ---- Deterministic Multi-Format Frame Packers (V210, P010, P210, R210, BGRA_8BIT, DV Tunnel) ----

	uint16_t Pq12FromNits(double nits)
	{
		// SMPTE ST 2084 inverse EOTF (exact PQ constants, 12-bit code in [0..4095]).
		const double y = (std::max)(0.0, nits) / 10000.0;
		const double m1 = 0.1593017578125;
		const double m2 = 78.84375;
		const double c1 = 0.8359375;
		const double c2 = 18.8515625;
		const double c3 = 18.6875;
		const double ym = std::pow(y, m1);
		const double pq = std::pow((c1 + c2 * ym) / (1.0 + c3 * ym), m2);
		return static_cast<uint16_t>(std::lround((std::min)(1.0, (std::max)(0.0, pq)) * 4095.0));
	}

	// 10-bit 4:2:2 packed V210 (limited-range luma bars + chroma ramp, deterministic shift by content step).
	void FillV210Frame(std::vector<BYTE>& frame, int width, int height, size_t rowBytes, int contentStep)
	{
		for (int y = 0; y < height; ++y)
		{
			uint32_t* row = reinterpret_cast<uint32_t*>(frame.data() + rowBytes * static_cast<size_t>(y));
			for (int pack = 0; pack < (width + 5) / 6; ++pack)
			{
				auto luma = [&](int x) -> uint32_t {
					return static_cast<uint32_t>(64 + ((x + 4 * contentStep) / 32 % 2) * 700 + (y % 64));
				};
				auto chroma = [&](int x) -> uint32_t {
					return static_cast<uint32_t>(512 + ((x + y) % 128) - 64);
				};
				const int x = pack * 6;
				row[pack * 4 + 0] = chroma(x) | (luma(x) << 10) | (chroma(x + 1) << 20);
				row[pack * 4 + 1] = luma(x + 1) | (chroma(x + 2) << 10) | (luma(x + 2) << 20);
				row[pack * 4 + 2] = chroma(x + 3) | (luma(x + 3) << 10) | (chroma(x + 4) << 20);
				row[pack * 4 + 3] = luma(x + 4) | (chroma(x + 5) << 10) | (luma(x + 5) << 20);
			}
		}
	}

	// Native 10-bit 4:2:0 semi-planar P010 packed strictly via GetP010FrameLayout (P210FrameLayout.h).
	// High-aligned 10-bit samples occupy bits 15..6 (`code10 << 6`).
	void FillP010Frame(std::vector<BYTE>& frame, int width, int height, bool hdrPq, int contentStep)
	{
		P010FrameLayout layout{};
		Assert::IsTrue(GetP010FrameLayout(static_cast<uint32_t>(width), static_cast<uint32_t>(height), layout),
			L"GetP010FrameLayout must succeed for matrix geometry");
		Assert::IsTrue(frame.size() >= layout.frameBytes, L"P010 frame buffer sized for P010FrameLayout");
		uint16_t* yPlane = reinterpret_cast<uint16_t*>(frame.data());
		uint16_t* uvPlane = reinterpret_cast<uint16_t*>(frame.data() + layout.planeBytes);
		const size_t strideSamples = layout.rowBytes / sizeof(uint16_t);
		for (int y = 0; y < height; ++y)
		{
			uint16_t* yRow = yPlane + static_cast<size_t>(y) * strideSamples;
			for (int x = 0; x < width; ++x)
			{
				const int sx = (x + 4 * contentStep) % width;
				// Limited-range 10-bit codes [64..940]: HDR PQ spans dark-to-1000-nit ramp + bars; SDR spans BT.709 bars + ramp.
				const uint32_t code10 = hdrPq ?
					static_cast<uint32_t>(64 + (sx * 820) / (std::max)(1, width - 1) + ((y / 64) % 2) * 48) :
					static_cast<uint32_t>(64 + ((sx / 32) % 2) * 680 + (y % 96));
				yRow[x] = static_cast<uint16_t>((std::min)(code10, 940u) << 6);
			}
		}
		for (int cy = 0; cy < height / 2; ++cy)
		{
			uint16_t* uvRow = uvPlane + static_cast<size_t>(cy) * strideSamples;
			for (int cx = 0; cx < width / 2; ++cx)
			{
				const uint32_t cb10 = static_cast<uint32_t>(512 + ((cx * 2 + cy * 3) % 192) - 96);
				const uint32_t cr10 = static_cast<uint32_t>(512 + ((cx * 3 + cy * 2) % 192) - 96);
				uvRow[cx * 2 + 0] = static_cast<uint16_t>(cb10 << 6);
				uvRow[cx * 2 + 1] = static_cast<uint16_t>(cr10 << 6);
			}
		}
	}

	// Native 10-bit 4:2:2 semi-planar P210 packed strictly via GetP210FrameLayout (P210FrameLayout.h).
	void FillP210Frame(std::vector<BYTE>& frame, int width, int height, bool hdrPq, int contentStep)
	{
		P210FrameLayout layout{};
		Assert::IsTrue(GetP210FrameLayout(static_cast<uint32_t>(width), static_cast<uint32_t>(height), layout),
			L"GetP210FrameLayout must succeed for matrix geometry");
		Assert::IsTrue(frame.size() >= layout.frameBytes, L"P210 frame buffer sized for P210FrameLayout");
		uint16_t* yPlane = reinterpret_cast<uint16_t*>(frame.data());
		uint16_t* uvPlane = reinterpret_cast<uint16_t*>(frame.data() + layout.planeBytes);
		const size_t strideSamples = layout.rowBytes / sizeof(uint16_t);
		for (int y = 0; y < height; ++y)
		{
			uint16_t* yRow = yPlane + static_cast<size_t>(y) * strideSamples;
			uint16_t* uvRow = uvPlane + static_cast<size_t>(y) * strideSamples;
			for (int x = 0; x < width; ++x)
			{
				const int sx = (x + 4 * contentStep) % width;
				const uint32_t code10 = hdrPq ?
					static_cast<uint32_t>(64 + (sx * 820) / (std::max)(1, width - 1) + ((y / 48) % 2) * 52) :
					static_cast<uint32_t>(64 + ((sx / 40) % 2) * 660 + (y % 80));
				yRow[x] = static_cast<uint16_t>((std::min)(code10, 940u) << 6);
			}
			for (int cx = 0; cx < width / 2; ++cx)
			{
				const uint32_t cb10 = static_cast<uint32_t>(512 + ((cx * 2 + y) % 192) - 96);
				const uint32_t cr10 = static_cast<uint32_t>(512 + ((cx * 3 + y * 2) % 192) - 96);
				uvRow[cx * 2 + 0] = static_cast<uint16_t>(cb10 << 6);
				uvRow[cx * 2 + 1] = static_cast<uint16_t>(cr10 << 6);
			}
		}
	}

	// 10-bit 4:4:4 big-endian packed RGB (r210: [2 pad | R10 | G10 | B10]).
	void FillR210Frame(std::vector<BYTE>& frame, int width, int height, size_t rowBytes, bool hdrPq, int contentStep)
	{
		for (int y = 0; y < height; ++y)
		{
			BYTE* row = frame.data() + static_cast<size_t>(y) * rowBytes;
			for (int x = 0; x < width; ++x)
			{
				const int sx = (x + 4 * contentStep) % width;
				const uint32_t base = hdrPq ?
					static_cast<uint32_t>(64 + (sx * 840) / (std::max)(1, width - 1)) :
					static_cast<uint32_t>(64 + ((sx / 32) % 2) * 640 + (y % 128));
				const uint32_t r10 = (std::min)(940u, base + static_cast<uint32_t>((y / 120) % 3) * 32u);
				const uint32_t g10 = (std::min)(940u, base);
				const uint32_t b10 = (std::min)(940u, (base > 48u ? base - 48u : base) + static_cast<uint32_t>((sx / 96) % 4) * 32u);
				const uint32_t word = ((r10 & 0x3FFu) << 20) | ((g10 & 0x3FFu) << 10) | (b10 & 0x3FFu);
				BYTE* px = row + static_cast<size_t>(x) * 4;
				px[0] = static_cast<BYTE>(word >> 24);
				px[1] = static_cast<BYTE>(word >> 16);
				px[2] = static_cast<BYTE>(word >> 8);
				px[3] = static_cast<BYTE>(word);
			}
		}
	}

	// 8-bit 4:4:4:x BGRA native RGB (bytes B, G, R, A).
	void FillBgra8Frame(std::vector<BYTE>& frame, int width, int height, size_t rowBytes, int contentStep)
	{
		for (int y = 0; y < height; ++y)
		{
			BYTE* row = frame.data() + static_cast<size_t>(y) * rowBytes;
			for (int x = 0; x < width; ++x)
			{
				const int sx = (x + 4 * contentStep) % width;
				const uint8_t luma = static_cast<uint8_t>(20 + ((sx / 32) % 2) * 165 + (y % 48));
				const uint8_t r = static_cast<uint8_t>((std::min)(240, static_cast<int>(luma) + ((y / 180) % 3) * 8));
				const uint8_t g = luma;
				const uint8_t b = static_cast<uint8_t>((std::min)(240, static_cast<int>(luma) + ((sx / 128) % 3) * 8));
				BYTE* px = row + static_cast<size_t>(x) * 4;
				px[0] = b;
				px[1] = g;
				px[2] = r;
				px[3] = 0xFF;
			}
		}
	}

	// Deterministic Dolby Vision RGB tunnel frame with valid CRC-protected DM metadata carrying
	// non-zero L1, L2, L5, and L8 extension blocks, wrapped in either R210 (10-bit DeckLink) or
	// BGRA_8BIT (8-bit Magewell) container layout.
	std::vector<BYTE> BuildDvTunnelFrame(VideoFrameEncoding containerEncoding, int width, int height)
	{
		const uint32_t w = static_cast<uint32_t>(width);
		const uint32_t h = static_cast<uint32_t>(height);
		DvLoopback::IptPicture picture;
		picture.Resize(w, h);
		for (uint32_t y = 0; y < h; ++y)
		{
			for (uint32_t x = 0; x < w; ++x)
			{
				const size_t p = static_cast<size_t>(y) * w + x;
				picture.i[p] = static_cast<uint16_t>(300 + (x * 2900) / (std::max)(1u, w));
				const int band = static_cast<int>((y * 7) / (std::max)(1u, h));
				if (band > 0)
				{
					const double angle = (band - 1) * 1.0471975511965976;
					picture.Chroma(p) = static_cast<uint16_t>(
						2048 + std::lround(((x & 1u) ? std::sin(angle) : std::cos(angle)) * 640.0));
				}
			}
		}

		DvLoopback::DmFields dm = DvLoopback::DmFields::Ipt();
		dm.sceneRefresh = 1;
		// Non-zero L1, L2, L5, and L8 metadata (Section 12.1 Row #10).
		dm.ext.push_back(DvLoopback::Ext::L1(62, Pq12FromNits(1000.0), Pq12FromNits(120.0)));
		dm.ext.push_back(DvLoopback::Ext::L2(Pq12FromNits(100.0), 2300, 1850, 2200, 2048, 2350, 2048));
		dm.ext.push_back(DvLoopback::Ext::L5(0, 0, 132, 132));
		const uint8_t sat[6] = { 148, 112, 128, 140, 104, 128 };
		const uint8_t hue[6] = { 138, 128, 118, 128, 134, 128 };
		dm.ext.push_back(DvLoopback::Ext::L8(1, 2300, 1900, 2150, 2200, 2350, 2048, 3, 2200, 2100, sat, hue));

		// Also verify packetization compatibility with DolbyVisionTunnelSender's CRC/packet structure.
		std::vector<uint8_t> senderDm = Tests::DvSender::DmBody(Pq12FromNits(1000.0), true);
		Tests::DvSender::AppendExtension(senderDm, 5, Tests::DvSender::L5Payload(0, 0, 132, 132));
		Assert::IsFalse(Tests::DvSender::Packetize(senderDm).empty(), L"DolbyVisionTunnelSender packetize sanity check");

		DvLoopback::PacketHeader header;
		header.currentId = header.affectedId = 1;
		std::vector<uint8_t> rgb;
		Assert::IsTrue(DvLoopback::BuildTunnelRgb8(picture, dm, header, rgb), L"BuildTunnelRgb8 must succeed");

		DvLoopback::ContainerOptions container;
		container.encoding = containerEncoding;
		container.high8 = false;
		container.rowBytes = containerEncoding == VideoFrameEncoding::R210 ?
			((w + 63u) / 64u) * 256u : w * 4u;
		std::vector<BYTE> wrapped;
		DvLoopback::WrapRgb8(rgb, w, h, container, wrapped);
		return wrapped;
	}

	struct MatrixRunOptions
	{
		VideoFrameEncoding encoding = VideoFrameEncoding::V210;
		bool film = false;
		bool moving = false;
		double pqSourceNits = 0.0;
		bool dolbyVision = false;
		bool applySnapshot = false;
		bool plainConfig = true;
		std::string capturePath = "standard";
		std::string rendererDll;
		std::string extraConfig;
		std::vector<std::string> shaderProfiles;
		double seconds = 5.0;
		double captureAtSeconds = 2.5;
	};

	struct MatrixRunResult
	{
		bool created = false;
		bool presented = false;
		bool shadersSelected = false;
		std::string captureMetadata;
		std::string captureHash;
		double stdDev = 0.0;
		std::string adapterName;
		bool adapterParsed = false;
		std::vector<std::string> log;

		bool Logged(const std::string& needle) const
		{
			for (const std::string& line : log)
				if (line.find(needle) != std::string::npos)
					return true;
			return false;
		}
	};

	MatrixRunResult ExecuteMatrixRun(const MatrixRunOptions& opt, const std::vector<BYTE>* prebuiltDvFrame = nullptr)
	{
		MatrixRunResult result;
		{
			std::lock_guard<std::mutex> guard(g_matrixLogMutex);
			g_matrixLog.clear();
		}
		const std::string folder = MatrixHere();
		{
			const std::string cache = folder + "vp-harness-shader-cache";
			CreateDirectoryA(cache.c_str(), nullptr);
			CreateDirectoryA((cache + "\\vprenderer").c_str(), nullptr);
			CreateDirectoryA((cache + "\\vprenderer-beta").c_str(), nullptr);
			SetEnvironmentVariableA("VP_TEST_SHADER_CACHE_DIR", cache.c_str());
		}
		const std::string dllPath = !opt.rendererDll.empty() ?
			opt.rendererDll : (folder + "vprenderer\\VideoProcessorVPRenderer.dll");

		MatrixCallback callback;
		MatrixClock clock;
		MatrixRunResources resources;
		HMODULE dll = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
		resources.SetModule(dll);
		Assert::IsNotNull(dll, (L"cannot load renderer DLL: " + WideOf(dllPath)).c_str());

		using CreateFn = IVideoRenderer* (__cdecl*)(
			IRendererCallback*, uint32_t, HWND, ITimingClock*, bool, size_t,
			VideoConversionOverride, const char*, VideoProcessorLibplaceboLogSink);
		using DestroyFn = void(__cdecl*)(IVideoRenderer*);
		const auto create = reinterpret_cast<CreateFn>(GetProcAddress(dll, "VideoProcessorLibplaceboCreateRenderer"));
		const auto destroy = reinterpret_cast<DestroyFn>(GetProcAddress(dll, "VideoProcessorLibplaceboDestroyRenderer"));
		Assert::IsTrue(create && destroy, L"renderer DLL must export Create/Destroy factory");

		std::string attachReason;
		(void)(Vpv::PluginGuard::Check(dll, attachReason) && Vpv::PluginGuard::Attach(dll, attachReason));

		const std::string configPath = folder + "vp-original-matrix-harness.cfg";
		{
			std::ofstream config(configPath, std::ios::trunc);
			if (opt.plainConfig)
			{
				config << "[general]\npersist_profile_selection: false\n" << opt.extraConfig;
			}
			else
			{
				config << "[general]\npersist_profile_selection: false\n"
					<< "[vprenderer.input.low_latency]\nwhen: $source_rate > 0\ncapture_path: "
					<< opt.capturePath << "\n" << opt.extraConfig;
			}
		}

		WNDCLASSA wc{};
		wc.lpfnWndProc = DefWindowProcA;
		wc.hInstance = GetModuleHandleA(nullptr);
		wc.lpszClassName = "VpOriginalMatrixHarness";
		RegisterClassA(&wc);
		HWND hwnd = CreateWindowExA(
			WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
			wc.lpszClassName,
			"VP Original Matrix Harness",
			WS_POPUP,
			-4000, -4000, kMatrixWindowWidth, kMatrixWindowHeight,
			nullptr, nullptr, wc.hInstance, nullptr);
		resources.SetWindow(hwnd);
		Assert::IsNotNull(hwnd, L"off-screen harness window created");
		ShowWindow(hwnd, SW_SHOWNOACTIVATE);

		IVideoRenderer* renderer = create(
			&callback, 1, hwnd, &clock, true, kMatrixQueueCapacity,
			VideoConversionOverride::VIDEOCONVERSION_NONE, configPath.c_str(), &MatrixCaptureLog);
		result.created = renderer != nullptr;
		resources.SetRenderer(renderer, destroy);
		Assert::IsNotNull(renderer, (L"renderer creation failed for " + WideOf(dllPath)).c_str());

		VideoStateComPtr state = new VideoState();
		state->valid = true;
		const int rateNum = opt.film ? 24000 : 60000;
		const int rateDen = 1001;
		state->displayMode = std::make_shared<DisplayMode>(kMatrixWidth, kMatrixHeight, false, rateNum, rateDen);
		state->videoFrameEncoding = opt.encoding;
		state->colorspace = ColorSpace::REC_709;
		state->eotf = EOTF::SDR;
		state->rgbTunnelBytesPreserved = true;
		state->dolbyVisionTunnel = opt.dolbyVision;
		if (opt.dolbyVision)
		{
			ApplyDolbyVisionTunnelSourceState(*state);
		}
		else if (opt.pqSourceNits > 0.0)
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
			state->hdrData->masteringDisplayMaxLuminance = opt.pqSourceNits;
			state->hdrData->maxCll = opt.pqSourceNits;
			state->hdrData->maxFall = opt.pqSourceNits / 4.0;
		}
		renderer->OnVideoState(state);

		if (opt.applySnapshot)
		{
			ConfigFile profileConfig;
			std::string error;
			UnifiedProfileRuntime::Runtime runtime;
			struct LatchReset
			{
				LatchReset() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
				~LatchReset() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
			} unlatched;
			const bool loaded = profileConfig.Load(configPath);
			Assert::IsTrue(loaded, (L"matrix harness: profileConfig.Load failed for " + WideOf(configPath)).c_str());
			const bool initialized = runtime.Initialize(profileConfig, {}, error);
			if (!initialized)
				MatrixCaptureLog(("matrix harness: profile snapshot failed: " + error).c_str());
			Assert::IsTrue(initialized, (L"matrix harness: runtime.Initialize failed: " + WideOf(error)).c_str());
			const auto snapshot = runtime.GetSnapshot();
			Assert::IsTrue(snapshot != nullptr, L"matrix harness: runtime.GetSnapshot returned null");
			CString activeState;
			bool restart = false, live = false;
			renderer->ApplyApplicationState(*snapshot, activeState, restart, live);
		}

		renderer->Build();
		renderer->SetRenderLoadDisplayRefreshRate(ExactMonitorHz());
		if (!opt.shaderProfiles.empty())
		{
			CString activeShaders;
			bool restart = false;
			result.shadersSelected = renderer->SelectShaderProfiles(opt.shaderProfiles, activeShaders, restart);
			if (restart)
				renderer->Build();
		}
		renderer->SetQueueFramePolicy(2, opt.film ? 4 : 3, true);

		// Pre-validate frame geometry and allocate ring/buffers BEFORE Start(), guarded by an
		// inner RAII RendererStopGuard so any assert/exception during the frame loop stops and
		// destroys the renderer threads BEFORE `buffers` and `ring` are freed (Rule 2).
		const size_t rowBytes = static_cast<size_t>(state->BytesPerRow());
		const size_t frameBytes = static_cast<size_t>(state->BytesPerFrame());
		Assert::IsTrue(frameBytes > 0, L"state->BytesPerFrame() must be non-zero");
		if (opt.encoding == VideoFrameEncoding::P010)
		{
			P010FrameLayout layout{};
			Assert::IsTrue(GetP010FrameLayout(static_cast<uint32_t>(kMatrixWidth), static_cast<uint32_t>(kMatrixHeight), layout),
				L"GetP010FrameLayout must succeed before Start()");
			Assert::IsTrue(frameBytes >= layout.frameBytes, L"P010 frameBytes must cover P010FrameLayout before Start()");
		}
		else if (opt.encoding == VideoFrameEncoding::P210)
		{
			P210FrameLayout layout{};
			Assert::IsTrue(GetP210FrameLayout(static_cast<uint32_t>(kMatrixWidth), static_cast<uint32_t>(kMatrixHeight), layout),
				L"GetP210FrameLayout must succeed before Start()");
			Assert::IsTrue(frameBytes >= layout.frameBytes, L"P210 frameBytes must cover P210FrameLayout before Start()");
		}
		const size_t ringCount = 24;
		std::vector<std::vector<BYTE>> ring(ringCount, std::vector<BYTE>(frameBytes, 0));
		std::vector<MatrixSourceBuffer> buffers(ringCount);
		struct RendererStopGuard
		{
			MatrixRunResources& res;
			~RendererStopGuard()
			{
				try { res.ReleaseRenderer(); }
				catch (...) {}
			}
		} stopRendererBeforeBuffers{ resources };

		renderer->Start();
		resources.Started();

		const auto start = std::chrono::steady_clock::now();
		const auto period = std::chrono::microseconds(static_cast<int64_t>(1e6 * rateDen / rateNum));
		const double ticksPerUs = static_cast<double>(clock.TimingClockTicksPerSecond()) / 1e6;
		const timingclocktime_t startTicks = clock.TimingClockNow();
		bool captureRequested = false;
		double captureRetryAt = -1.0;

		auto capturePending = [&]() -> bool {
			if (!captureRequested)
				return false;
			std::lock_guard<std::mutex> guard(g_matrixLogMutex);
			for (const std::string& line : g_matrixLog)
				if (line.find("Rendered-output capture complete") != std::string::npos)
					return false;
			return true;
		};
		auto keepRunning = [&]() -> bool {
			const auto elapsed = std::chrono::steady_clock::now() - start;
			if (elapsed < std::chrono::duration<double>(opt.seconds))
				return true;
			return elapsed < std::chrono::duration<double>(opt.seconds + 6.0) && capturePending();
		};

		for (int n = 0; keepRunning(); ++n)
		{
			const double elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
			if (!captureRequested && opt.captureAtSeconds >= 0.0 &&
				elapsedSec >= (captureRetryAt >= 0.0 ? captureRetryAt : opt.captureAtSeconds))
			{
				CString captureStatus;
				const bool accepted = renderer->RequestRenderedOutputCapture(captureStatus);
				if (!accepted && elapsedSec + 0.25 < opt.seconds)
					captureRetryAt = elapsedSec + 0.25;
				else
					captureRequested = true;
			}

			const int contentStep = opt.moving ? (n < 24 ? n : 24) : 0;
			std::vector<BYTE>& buffer = ring[static_cast<size_t>(n) % ring.size()];
			if (opt.dolbyVision && prebuiltDvFrame != nullptr)
			{
				const size_t copyLen = (std::min)(prebuiltDvFrame->size(), buffer.size());
				std::copy(prebuiltDvFrame->begin(), prebuiltDvFrame->begin() + copyLen, buffer.begin());
			}
			else if (opt.encoding == VideoFrameEncoding::V210)
			{
				FillV210Frame(buffer, kMatrixWidth, kMatrixHeight, rowBytes, contentStep);
			}
			else if (opt.encoding == VideoFrameEncoding::P010)
			{
				FillP010Frame(buffer, kMatrixWidth, kMatrixHeight, opt.pqSourceNits > 0.0, contentStep);
			}
			else if (opt.encoding == VideoFrameEncoding::P210)
			{
				FillP210Frame(buffer, kMatrixWidth, kMatrixHeight, opt.pqSourceNits > 0.0, contentStep);
			}
			else if (opt.encoding == VideoFrameEncoding::R210)
			{
				FillR210Frame(buffer, kMatrixWidth, kMatrixHeight, rowBytes, opt.pqSourceNits > 0.0, contentStep);
			}
			else if (opt.encoding == VideoFrameEncoding::BGRA_8BIT)
			{
				FillBgra8Frame(buffer, kMatrixWidth, kMatrixHeight, rowBytes, contentStep);
			}

			const timingclocktime_t stamp = startTicks +
				static_cast<timingclocktime_t>(
					static_cast<double>(std::chrono::duration_cast<std::chrono::microseconds>(period * n).count()) * ticksPerUs);
			VideoFrame frame(buffer.data(), static_cast<uint64_t>(n + 1), stamp, &buffers[static_cast<size_t>(n) % ring.size()], stamp);
			renderer->OnVideoFrame(frame);

			MSG msg;
			while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE))
			{
				TranslateMessage(&msg);
				DispatchMessageA(&msg);
			}
			std::this_thread::sleep_until(start + period * (n + 1));
		}

		if (captureRequested)
		{
			const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			while (std::chrono::steady_clock::now() < until && result.captureMetadata.empty())
			{
				MSG msg;
				while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE))
				{
					TranslateMessage(&msg);
					DispatchMessageA(&msg);
				}
				{
					std::lock_guard<std::mutex> guard(g_matrixLogMutex);
					for (const std::string& line : g_matrixLog)
					{
						const size_t at = line.find("Rendered-output capture complete");
						const size_t m = line.find("metadata=");
						if (at != std::string::npos && m != std::string::npos)
						{
							const size_t end = line.find(" raw_bytes=", m);
							result.captureMetadata = line.substr(m + 9, end == std::string::npos ? std::string::npos : end - m - 9);
						}
					}
				}
				if (!result.captureMetadata.empty())
					break;
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
			}
		}

		result.presented = renderer->HasPresentedLiveFrame();
		resources.ReleaseRenderer();
		resources.Release();
		result.adapterParsed = LastRunAdapterName(result.adapterName);
		{
			std::lock_guard<std::mutex> guard(g_matrixLogMutex);
			result.log = g_matrixLog;
		}
		result.captureHash = ParseCaptureHash(result.captureMetadata);
		result.stdDev = ComputeR10StdDev(result.captureMetadata);
		return result;
	}

	MatrixRunResult ExecuteWithSingleRetry(const MatrixRunOptions& opt, const std::vector<BYTE>* prebuiltDvFrame = nullptr)
	{
		MatrixRunResult r = ExecuteMatrixRun(opt, prebuiltDvFrame);
		if (r.captureHash.empty())
		{
			Logger::WriteMessage("RETRY matrix capture: no capture on first run, repeating once\n");
			r = ExecuteMatrixRun(opt, prebuiltDvFrame);
		}
		return r;
	}

	struct MatrixCase
	{
		const char* name;
		const char* domain;
		VideoFrameEncoding encoding;
		bool film;
		bool moving;
		double pqSourceNits;
		bool dolbyVision;
		bool applySnapshot;
	};

	// Exact 10-row stimulus matrix from Blueprint Section 12.1 (Row #10 exercises BOTH R210 and BGRA_8BIT).
	const std::array<MatrixCase, 11>& Step0MatrixCases()
	{
		static const std::array<MatrixCase, 11> kCases = {{
			{ "01 SDR V210 59.94 static+snapshot", "SDR",   VideoFrameEncoding::V210,      false, false, 0.0,    false, true  },
			{ "02 SDR V210 23.976 moving",         "SDR",   VideoFrameEncoding::V210,      true,  true,  0.0,    false, false },
			{ "03 SDR P010 59.94",                 "SDR",   VideoFrameEncoding::P010,      false, false, 0.0,    false, false },
			{ "04 SDR P210 59.94",                 "SDR",   VideoFrameEncoding::P210,      false, false, 0.0,    false, false },
			{ "05 SDR R210 59.94",                 "SDR",   VideoFrameEncoding::R210,      false, false, 0.0,    false, false },
			{ "06 SDR BGRA_8BIT 59.94",            "SDR",   VideoFrameEncoding::BGRA_8BIT, false, false, 0.0,    false, false },
			{ "07 HDR10 P010 59.94 1000nit",       "HDR10", VideoFrameEncoding::P010,      false, false, 1000.0, false, false },
			{ "08 HDR10 P210 59.94 1000nit",       "HDR10", VideoFrameEncoding::P210,      false, false, 1000.0, false, false },
			{ "09 HDR10 R210 59.94 1000nit",       "HDR10", VideoFrameEncoding::R210,      false, false, 1000.0, false, false },
			{ "10a DV R210 23.976 tunnel",         "DV",    VideoFrameEncoding::R210,      true,  false, 0.0,    true,  false },
			{ "10b DV BGRA_8BIT 23.976 tunnel",    "DV",    VideoFrameEncoding::BGRA_8BIT, true,  false, 0.0,    true,  false }
		}};
		return kCases;
	}
}

namespace Tests
{
	TEST_CLASS(OriginalPathwayMatrixTests)
	{
	public:
		TEST_METHOD_CLEANUP(ResetMatrixHarness)
		{
			ResetMatrixEnvDefaults();
		}

		// Step 0 Mandate (Blueprint Section 12.1):
		// 10-row (11 sub-case) SDR + HDR10 (PQ10) + Dolby Vision identity proof across
		// V210, P010, P210, R210, and BGRA_8BIT against Bill's unmodified renderer DLL,
		// paired with dual in-test negative controls:
		//   (A) 3-domain VP-V active control (SDR BGRA_8BIT, HDR10 P010, DV R210)
		//   (B) Test-only deliberate 1-LSB Original-pathway perturbation leak probe +
		//       immediate post-scope clean restoration proof.
		BEGIN_TEST_METHOD_ATTRIBUTE(OriginalPathwayFullMatrixIdentityVsBill)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OriginalPathwayFullMatrixIdentityVsBill)
		{
			const MatrixEnvScope envScope;
			if (!RequireHardwareOrSkip("OriginalPathwayFullMatrixIdentityVsBill"))
				return;

			std::string billDll;
			if (!HardwarePrerequisites::BaselineRendererOrSkip(
				"OriginalPathwayFullMatrixIdentityVsBill",
				"VP_TEST_BILL_RENDERER_DLL",
				VP_LIBPLACEBO_PLUGIN_API_VERSION,
				billDll))
				return;

			// Fail-closed policy: zero allowed mismatches (never add an entry without an Owner divergence ID).
			struct AllowedMismatch { const char* testCase; const char* divergenceId; const char* reason; };
			static const std::array<AllowedMismatch, 0> kRegisteredFixes = {};
			auto isAllowedMismatch = [&](const std::string& label) {
				for (const AllowedMismatch& entry : kRegisteredFixes)
					if (label == entry.testCase)
						return true;
				return false;
			};

			const ScratchCaptureFolder shots(L"vp-original-matrix-vs-bill");
			const std::string origAdapterEnv = MatrixEnvText("VP_TEST_ADAPTER");
			const std::string origOnceEnv = MatrixEnvText("VP_TEST_ENTRANCE_ONCE");
			// DIV-ORIG-01: Bill's renderer has no VP_TEST_ADAPTER selector, so clear VP_TEST_ADAPTER
			// for BOTH DLLs and enforce parsed same-adapter equality via VerifyAdapterPair.
			SetBothEnvA("VP_TEST_ADAPTER", nullptr);

			const std::string oursConfig = std::string(kDeterministicProfileBase) + "[vpv]\npipeline_original_pathway: on\n";
			const std::string billConfig = StripVpOnlyConfig(oursConfig);

			const std::vector<BYTE> dvR210Frame = BuildDvTunnelFrame(VideoFrameEncoding::R210, kMatrixWidth, kMatrixHeight);
			const std::vector<BYTE> dvBgra8Frame = BuildDvTunnelFrame(VideoFrameEncoding::BGRA_8BIT, kMatrixWidth, kMatrixHeight);

			auto dvFrameFor = [&](const MatrixCase& c) -> const std::vector<BYTE>* {
				if (!c.dolbyVision)
					return nullptr;
				return c.encoding == VideoFrameEncoding::BGRA_8BIT ? &dvBgra8Frame : &dvR210Frame;
			};

			std::string failures;
			std::string sdrBgraBillHash;
			std::string hdrP010BillHash;
			std::string dvR210BillHash;
			MatrixCase sdrBgraCase{};
			MatrixCase hdrP010Case{};
			MatrixCase dvR210Case{};

			for (const MatrixCase& c : Step0MatrixCases())
			{
				const std::vector<BYTE>* dvFrame = dvFrameFor(c);

				// 1) Bill's unmodified renderer DLL
				SetBothEnvA("VP_TEST_ENTRANCE_ONCE", nullptr);
				SetBothEnvA("VP_TEST_ADAPTER", nullptr);
				MatrixRunOptions billOpt;
				billOpt.encoding = c.encoding;
				billOpt.film = c.film;
				billOpt.moving = c.moving;
				billOpt.pqSourceNits = c.pqSourceNits;
				billOpt.dolbyVision = c.dolbyVision;
				billOpt.applySnapshot = c.applySnapshot;
				billOpt.plainConfig = true;
				billOpt.rendererDll = billDll;
				billOpt.extraConfig = billConfig;
				const MatrixRunResult billRes = ExecuteWithSingleRetry(billOpt, dvFrame);

				// 2) Our renderer DLL on Original pathway (`pipeline_original_pathway: on`)
				SetBothEnvA("VP_TEST_ENTRANCE_ONCE", origOnceEnv.empty() ? nullptr : &origOnceEnv);
				SetBothEnvA("VP_TEST_ADAPTER", nullptr);
				MatrixRunOptions oursOpt = billOpt;
				oursOpt.rendererDll.clear();
				oursOpt.extraConfig = oursConfig;
				const MatrixRunResult oursRes = ExecuteWithSingleRetry(oursOpt, dvFrame);

				if (std::string(c.name) == "06 SDR BGRA_8BIT 59.94")
				{
					sdrBgraBillHash = billRes.captureHash;
					sdrBgraCase = c;
				}
				else if (std::string(c.name) == "07 HDR10 P010 59.94 1000nit")
				{
					hdrP010BillHash = billRes.captureHash;
					hdrP010Case = c;
				}
				else if (std::string(c.name) == "10a DV R210 23.976 tunnel")
				{
					dvR210BillHash = billRes.captureHash;
					dvR210Case = c;
				}

				Logger::WriteMessage((std::string("== [") + c.domain + "] " + c.name +
					": ours(original)=" + oursRes.captureHash + " (std=" + std::to_string(oursRes.stdDev) + "), " +
					"bill=" + billRes.captureHash + " (std=" + std::to_string(billRes.stdDev) + ")\n").c_str());
				if (!origAdapterEnv.empty())
					Logger::WriteMessage(("   VP_TEST_ADAPTER=" + origAdapterEnv +
						" cleared for Original-vs-Bill same-default-adapter comparison\n").c_str());

				VerifyAdapterPair(
					c.name,
					"ours", oursRes.adapterName, oursRes.adapterParsed,
					"bill", billRes.adapterName, billRes.adapterParsed,
					std::string(),
					failures);

				if (!oursRes.presented || !billRes.presented)
					failures += std::string(c.name) + ": renderer failed to present frames; ";
				if (c.dolbyVision)
				{
					if (!oursRes.Logged("Dolby Vision RGB tunnel: CRC-validated"))
						failures += std::string(c.name) + ": ours did not lock Dolby Vision tunnel (CRC-validated missing); ";
					if (!billRes.Logged("Dolby Vision RGB tunnel: CRC-validated"))
						failures += std::string(c.name) + ": bill did not lock Dolby Vision tunnel (CRC-validated missing); ";
				}
				if (oursRes.captureHash.empty() || billRes.captureHash.empty())
				{
					failures += std::string(c.name) + ": capture hash missing; ";
				}
				else
				{
					if (oursRes.stdDev <= kMinTenBitContrastStdDev || billRes.stdDev <= kMinTenBitContrastStdDev)
						failures += std::string(c.name) + ": degenerate uniform capture (std ours=" +
							std::to_string(oursRes.stdDev) + ", bill=" + std::to_string(billRes.stdDev) + "); ";
					const std::string vsBill = std::string(c.name) + " vs bill";
					if (oursRes.captureHash != billRes.captureHash && !isAllowedMismatch(vsBill))
						failures += vsBill + ": Original pathway output differs (" +
							oursRes.captureHash + " vs " + billRes.captureHash + "); ";
				}
			}

			// ---- Mandatory Negative Control A: Cross-Domain VP-V Active Control (SDR, HDR10, DV) ----
			// Proves on the exact same 3-domain stimuli that active VP-V processing visibly diverges
			// from Bill's baseline (so the identity comparison is non-vacuous in every signal domain).
			{
				const std::string shaderRoot = ResolveShaderDirForDll(std::string());
				SetBothEnvA("VP_TEST_SHADER_DIR", shaderRoot.empty() ? nullptr : &shaderRoot);
				SetBothEnvA("VP_TEST_ENTRANCE_ONCE", nullptr);
				SetBothEnvA("VP_TEST_ADAPTER", nullptr);

				struct ActiveControl
				{
					const char* label;
					const MatrixCase* stimulus;
					const std::string* billHash;
					std::string vpvConfig;
				};
				const ActiveControl controls[] = {
					{
						"NegControlA SDR BGRA_8BIT (sdr_tone_shape knee)",
						&sdrBgraCase,
						&sdrBgraBillHash,
						std::string(kDeterministicProfileBase) +
							"sdr_tone_shape: knee\nsdr_knee_start: 0.5\nsdr_knee_strength: 1.0\nsdr_white_headroom: 0.2\n"
							"[vpv]\npipeline_original_pathway: off\n"
					},
					{
						"NegControlA HDR10 P010 (appearance living_lit + downscale_light gamma)",
						&hdrP010Case,
						&hdrP010BillHash,
						std::string(kDeterministicProfileBase) +
							"downscale_light: gamma\nappearance: on\nappearance_room: living_lit\nappearance_strength: 1.0\n"
							"[vpv]\npipeline_original_pathway: off\n"
					},
					{
						"NegControlA DV R210 (dv_display_mapping vp + dolby_style + trims)",
						&dvR210Case,
						&dvR210BillHash,
						std::string(kDeterministicProfileBase) +
							"dv_display_mapping: vp\ndv_tone_mapping: dolby_style\ndv_trims: on\n"
							"dv_l1_authority: on\ndv_l8_targets: on\n"
							"[vpv]\npipeline_original_pathway: off\n"
					}
				};

				for (const ActiveControl& nc : controls)
				{
					MatrixRunOptions opt;
					opt.encoding = nc.stimulus->encoding;
					opt.film = nc.stimulus->film;
					opt.moving = nc.stimulus->moving;
					opt.pqSourceNits = nc.stimulus->pqSourceNits;
					opt.dolbyVision = nc.stimulus->dolbyVision;
					opt.plainConfig = true;
					opt.extraConfig = nc.vpvConfig;
					const MatrixRunResult activeRes = ExecuteWithSingleRetry(opt, dvFrameFor(*nc.stimulus));
					Logger::WriteMessage((std::string("== ") + nc.label + ": vpv=" + activeRes.captureHash +
						" (std=" + std::to_string(activeRes.stdDev) + "), bill=" + *nc.billHash + "\n").c_str());
					if (activeRes.captureHash.empty())
						failures += std::string(nc.label) + ": capture missing; ";
					else if (activeRes.stdDev <= kMinTenBitContrastStdDev)
						failures += std::string(nc.label) + ": degenerate uniform capture; ";
					else if (!nc.billHash->empty() && activeRes.captureHash == *nc.billHash)
						failures += std::string(nc.label) + ": VP-V active hash unexpectedly equals Bill hash; ";
				}
				SetBothEnvA("VP_TEST_SHADER_DIR", nullptr);
			}

			// ---- Mandatory Negative Control B: Deliberate Original-Pathway 1-LSB Leak Probe ----
			// Proves directly that EVEN A 1-CODE (1/1023) perturbation injected WHILE
			// `pipeline_original_pathway: on` is deterministically caught across SDR, HDR10, and DV,
			// and that exiting the RAII TestPerturbationGuard scope cleanly restores hash == billHash.
			{
				struct LeakTarget
				{
					const char* label;
					const MatrixCase* stimulus;
					const std::string* billHash;
				};
				const LeakTarget targets[] = {
					{ "NegControlB 1-LSB leak probe (SDR BGRA_8BIT)", &sdrBgraCase, &sdrBgraBillHash },
					{ "NegControlB 1-LSB leak probe (HDR10 P010)",    &hdrP010Case, &hdrP010BillHash },
					{ "NegControlB 1-LSB leak probe (DV R210)",       &dvR210Case,  &dvR210BillHash  }
				};

				for (const LeakTarget& target : targets)
				{
					{
						const TestPerturbationGuard leakGuard;
						SetBothEnvA("VP_TEST_ENTRANCE_ONCE", nullptr);
						SetBothEnvA("VP_TEST_ADAPTER", nullptr);
						MatrixRunOptions leakOpt;
						leakOpt.encoding = target.stimulus->encoding;
						leakOpt.film = target.stimulus->film;
						leakOpt.moving = target.stimulus->moving;
						leakOpt.pqSourceNits = target.stimulus->pqSourceNits;
						leakOpt.dolbyVision = target.stimulus->dolbyVision;
						leakOpt.plainConfig = true;
						leakOpt.extraConfig = oursConfig + leakGuard.ShaderConfigStanza();
						leakOpt.shaderProfiles = leakGuard.ShaderProfiles();
						const MatrixRunResult leakRes = ExecuteWithSingleRetry(leakOpt, dvFrameFor(*target.stimulus));
						Logger::WriteMessage((std::string("== ") + target.label + " [ACTIVE]: perturbedOriginal=" +
							leakRes.captureHash + " (std=" + std::to_string(leakRes.stdDev) +
							", selected=" + (leakRes.shadersSelected ? "yes" : "NO") +
							"), bill=" + *target.billHash + "\n").c_str());
						if (!leakRes.shadersSelected)
							failures += std::string(target.label) + ": 1-LSB perturbation shader was not selected; ";
						if (leakRes.captureHash.empty())
							failures += std::string(target.label) + ": perturbed capture missing; ";
						else if (leakRes.stdDev <= kMinTenBitContrastStdDev)
							failures += std::string(target.label) + ": perturbed capture degenerate; ";
						else if (!target.billHash->empty() && leakRes.captureHash == *target.billHash)
							failures += std::string(target.label) + ": 1-LSB Original-pathway perturbation was NOT detected (hash matched Bill); ";
					}

					// Immediately after RAII TestPerturbationGuard exits: clean Original MUST match Bill again (Rule 2).
					SetBothEnvA("VP_TEST_ENTRANCE_ONCE", origOnceEnv.empty() ? nullptr : &origOnceEnv);
					SetBothEnvA("VP_TEST_ADAPTER", nullptr);
					MatrixRunOptions cleanOpt;
					cleanOpt.encoding = target.stimulus->encoding;
					cleanOpt.film = target.stimulus->film;
					cleanOpt.moving = target.stimulus->moving;
					cleanOpt.pqSourceNits = target.stimulus->pqSourceNits;
					cleanOpt.dolbyVision = target.stimulus->dolbyVision;
					cleanOpt.plainConfig = true;
					cleanOpt.extraConfig = oursConfig;
					const MatrixRunResult cleanRes = ExecuteWithSingleRetry(cleanOpt, dvFrameFor(*target.stimulus));
					Logger::WriteMessage((std::string("== ") + target.label + " [POST-SCOPE CLEAN]: cleanOriginal=" +
						cleanRes.captureHash + ", bill=" + *target.billHash + "\n").c_str());
					if (cleanRes.captureHash.empty())
						failures += std::string(target.label) + " post-scope clean: capture missing; ";
					else if (!target.billHash->empty() && cleanRes.captureHash != *target.billHash)
						failures += std::string(target.label) + " post-scope clean: state leaked after TestPerturbationGuard exit (" +
							cleanRes.captureHash + " vs " + *target.billHash + "); ";
				}
			}

			Assert::IsTrue(failures.empty(), WideOf(failures).c_str());
		}

		// Companion Step 0 Pre-Regraft Baseline Matrix (Blueprint Section 12.1):
		// Compares current VP-V renderer DLL against the pre-regraft VP-V baseline DLL
		// (`VP_TEST_BASELINE_RENDERER_DLL`) across SDR (`V210`/`P010`/`P210`/`R210`/`BGRA_8BIT`),
		// HDR10 (`P010`/`P210`/`R210`), and Dolby Vision (`R210`/`BGRA_8BIT`) using `VerifyAdapterPair`.
		BEGIN_TEST_METHOD_ATTRIBUTE(BaselineMatrixIdentityVsPreRegraft)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BaselineMatrixIdentityVsPreRegraft)
		{
			const MatrixEnvScope envScope;
			if (!RequireHardwareOrSkip("BaselineMatrixIdentityVsPreRegraft"))
				return;

			std::string baselineDll;
			if (!HardwarePrerequisites::BaselineRendererOrSkip(
				"BaselineMatrixIdentityVsPreRegraft",
				"VP_TEST_BASELINE_RENDERER_DLL",
				VP_LIBPLACEBO_PLUGIN_API_VERSION,
				baselineDll))
				return;

			const ScratchCaptureFolder shots(L"vp-baseline-matrix");
			const std::string wantAdapter = MatrixEnvText("VP_TEST_ADAPTER");
			const bool extractionMode = MatrixEnvText("VP_TEST_BASELINE_CONFIGS") == "extraction";

			const std::vector<BYTE> dvR210Frame = BuildDvTunnelFrame(VideoFrameEncoding::R210, kMatrixWidth, kMatrixHeight);
			const std::vector<BYTE> dvBgra8Frame = BuildDvTunnelFrame(VideoFrameEncoding::BGRA_8BIT, kMatrixWidth, kMatrixHeight);

			auto dvFrameFor = [&](const MatrixCase& c) -> const std::vector<BYTE>* {
				if (!c.dolbyVision)
					return nullptr;
				return c.encoding == VideoFrameEncoding::BGRA_8BIT ? &dvBgra8Frame : &dvR210Frame;
			};

			struct ConfigProfile
			{
				const char* tag;
				const char* suffix;
			};
			std::vector<ConfigProfile> profiles = {
				{ "default", "" }
			};
			if (extractionMode)
			{
				profiles.push_back({ "extraction-lane-on",  "[vpv.skeleton]\nanalysis_lane: on\n" });
				profiles.push_back({ "extraction-lane-off", "[vpv.skeleton]\nanalysis_lane: off\n" });
				profiles.push_back({ "extraction-original", "[vpv]\npipeline_original_pathway: on\n" });
			}

			std::string failures;
			for (const MatrixCase& c : Step0MatrixCases())
			{
				const std::vector<BYTE>* dvFrame = dvFrameFor(c);
				for (const ConfigProfile& p : profiles)
				{
					const std::string cfg = std::string(kDeterministicProfileBase) + p.suffix;
					const std::string label = std::string(c.name) + " [" + p.tag + "]";

					MatrixRunOptions opt;
					opt.encoding = c.encoding;
					opt.film = c.film;
					opt.moving = c.moving;
					opt.pqSourceNits = c.pqSourceNits;
					opt.dolbyVision = c.dolbyVision;
					opt.applySnapshot = c.applySnapshot;
					opt.plainConfig = false;
					opt.capturePath = "standard";
					opt.extraConfig = cfg;

					const std::string oursShaderRoot = ResolveShaderDirForDll(std::string());
					SetBothEnvA("VP_TEST_SHADER_DIR", oursShaderRoot.empty() ? nullptr : &oursShaderRoot);
					opt.rendererDll.clear();
					const MatrixRunResult afterRes = ExecuteWithSingleRetry(opt, dvFrame);

					const std::string baseShaderRoot = ResolveShaderDirForDll(baselineDll);
					SetBothEnvA("VP_TEST_SHADER_DIR", baseShaderRoot.empty() ? nullptr : &baseShaderRoot);
					opt.rendererDll = baselineDll;
					const MatrixRunResult beforeRes = ExecuteWithSingleRetry(opt, dvFrame);
					SetBothEnvA("VP_TEST_SHADER_DIR", nullptr);

					Logger::WriteMessage(("== baseline " + label + ": after=" + afterRes.captureHash +
						" (std=" + std::to_string(afterRes.stdDev) + "), before=" + beforeRes.captureHash +
						" (std=" + std::to_string(beforeRes.stdDev) + ")\n").c_str());

					VerifyAdapterPair(
						"baseline " + label,
						"after", afterRes.adapterName, afterRes.adapterParsed,
						"before", beforeRes.adapterName, beforeRes.adapterParsed,
						wantAdapter,
						failures);

					if (!afterRes.presented || !beforeRes.presented)
						failures += label + ": renderer failed to present frames; ";
					if (c.dolbyVision)
					{
						if (!afterRes.Logged("Dolby Vision RGB tunnel: CRC-validated"))
							failures += label + ": after did not lock Dolby Vision tunnel (CRC-validated missing); ";
						if (!beforeRes.Logged("Dolby Vision RGB tunnel: CRC-validated"))
							failures += label + ": before did not lock Dolby Vision tunnel (CRC-validated missing); ";
					}

					if (afterRes.captureHash.empty() || beforeRes.captureHash.empty())
					{
						failures += label + ": capture hash missing; ";
					}
					else
					{
						if (afterRes.stdDev <= kMinTenBitContrastStdDev || beforeRes.stdDev <= kMinTenBitContrastStdDev)
							failures += label + ": degenerate uniform capture; ";
						if (afterRes.captureHash != beforeRes.captureHash)
							failures += label + ": output differs from pre-regraft baseline (" +
								afterRes.captureHash + " vs " + beforeRes.captureHash + "); ";
					}
				}
			}

			Assert::IsTrue(failures.empty(), WideOf(failures).c_str());
		}
	};
}
