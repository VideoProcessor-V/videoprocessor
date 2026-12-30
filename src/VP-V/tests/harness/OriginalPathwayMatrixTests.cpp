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

#include <VP-V/tests/SettingsTestSupport.h>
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
#include <VP-V/core/lib/DolbyVisionTunnelSourceState.h>
#include <EOTF.h>
#include <HDRData.h>
#include <IRenderer.h>
#include <ITimingClock.h>
#include <P210FrameLayout.h>
#include <UnifiedProfileRuntime.h>
#include <VideoFrame.h>
#include <VideoFrameEncoding.h>
#include <VideoState.h>
#include <VP-V/modules/input/signal/dv_loopback/DvCaptureContainer.h>
#include <VP-V/modules/input/signal/dv_loopback/DvTunnelPacker.h>
#include <vprenderer/LibplaceboRendererPluginApi.h>

#include <VP-V/abi/VpvHostCalls.h>
#include <VP-V/abi/VpvPluginApi.h>
#include <VP-V/abi/VpvPluginGuard.h>
#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/modules/control/skeleton/RendererHostHelpers.h>
#include <VP-V/tests/SlotOverrideLayout.h>
#include <VP-V/tests/support/BaselineRenderer.h>
#include <VP-V/tests/support/DolbyVisionTunnelSender.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <regex>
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

	// SW-HARNESS item 9 (audit L-9): how this test's runs counted as presented. An off-screen run (the default window at
	// -4000,-4000) is accepted on Bill's DXGI_STATUS_OCCLUDED "rendered_but_occluded=1" signal; only an on-screen run
	// (VP_TEST_HARNESS_ONSCREEN=1) proves a live present. WriteMatrixResult reports the tally (MATRIX-PRESENTATION) and
	// tools/run_original_pathway_matrix.ps1 keeps one on-screen record per tip from it. Reset after every test.
	struct MatrixPresentationTally
	{
		size_t runs = 0;
		size_t onscreenRuns = 0;
		size_t live = 0;       // on screen and HasPresentedLiveFrame()
		size_t occluded = 0;   // presented only through the off-screen occluded signal
	};
	MatrixPresentationTally g_matrixPresentation;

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
		L"VP_TEST_ADAPTER",
		L"VP_TEST_ENTRANCE_ONCE",
		L"VP_TEST_SHADER_DIR",
		L"VP_TEST_SHADER_CACHE_DIR",
		L"VP_TEST_HARNESS_BETA"
	};

	// Strictly test-owned env vars cleared by TEST_METHOD_CLEANUP (never wipes caller-owned
	// VP_TEST_ADAPTER or VP_TEST_ENTRANCE_ONCE between test methods).
	const wchar_t* const kMatrixTestOwnedEnvVars[] = {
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
		g_matrixPresentation = MatrixPresentationTally{};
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

	// Negative Control B (Blueprint Section 12.1): Test-only RAII perturbation guard (zero Bill-file edits).
	// Stages an explicit 1-LSB (1/1023) R-channel perturbation mpv GLSL hook in
	// <CurrentExeDir>\shaders\VpvTest1LsbProbe.glsl (using the same backup/restore RAII cleanup as
	// StagedExeNlsShaderGuard, because Bill's unmodified ReadUserShader loads strictly from
	// <CurrentExeDir>\shaders\ and Bill only executes `shader_type: nls` hooks on Original pathway).
	// Pairing with `[vprenderer.viewport] anamorphic_scale: 1.25` (no `screen_aspect`) engages
	// `NlsMappingMode::ACTIVE` while keeping `source.crop` and `target.crop` bit-identical to clean
	// Bill (zero geometry distortion; pure 1-LSB perturbation in `//!HOOK OUTPUT`).
	// Exiting scope unconditionally restores/removes the staged file and directory so clean Original
	// runs restore cleanOriginalHash == billHash (Rule 2 zero-leakage proof).
	class TestPerturbationGuard
	{
	public:
		TestPerturbationGuard()
		{
			const std::string shaderText =
				"//!PARAM stretch_ratio\n"
				"//!DESC Active-picture stretch ratio supplied by VideoProcessor\n"
				"//!TYPE DYNAMIC float\n"
				"//!MINIMUM 1.0\n"
				"//!MAXIMUM 1.5\n"
				"1.0\n"
				"\n"
				"//!PARAM warp_axis\n"
				"//!DESC 0 for horizontal mapping, 1 for vertical mapping\n"
				"//!TYPE DYNAMIC float\n"
				"//!MINIMUM 0.0\n"
				"//!MAXIMUM 1.0\n"
				"0.0\n"
				"\n"
				"//!HOOK OUTPUT\n"
				"//!BIND HOOKED\n"
				"//!DESC VP-V Test-Only 1-LSB Original Pathway Leak Probe\n"
				"\n"
				"vec4 hook()\n"
				"{\n"
				"    vec4 c = HOOKED_tex(HOOKED_pos);\n"
				"    // Keep stretch_ratio/warp_axis live while applying an exact 1-code (1/1023) perturbation without clipping.\n"
				"    float active = step(0.0, stretch_ratio + warp_axis);\n"
				"    float delta = active * float({{strength}}) / 1023.0;\n"
				"    c.r = c.r < 0.5 ? (c.r + delta) : (c.r - delta);\n"
				"    return c;\n"
				"}\n";

			std::vector<wchar_t> exeBuf(32768, L'\0');
			const DWORD exeLen = GetModuleFileNameW(nullptr, exeBuf.data(), static_cast<DWORD>(exeBuf.size()));
			Assert::IsTrue(exeLen > 0 && exeLen < exeBuf.size(),
				L"TestPerturbationGuard: GetModuleFileNameW(nullptr) failed");
			const std::wstring exePath(exeBuf.data(), exeLen);
			const size_t slash = exePath.find_last_of(L"\\/");
			Assert::IsTrue(slash != std::wstring::npos,
				L"TestPerturbationGuard: current executable path has no directory separator");

			shadersDir_ = exePath.substr(0, slash) + L"\\shaders";
			targetPath_ = shadersDir_ + L"\\VpvTest1LsbProbe.glsl";

			const DWORD dirAttr = GetFileAttributesW(shadersDir_.c_str());
			if (dirAttr == INVALID_FILE_ATTRIBUTES)
			{
				const BOOL created = CreateDirectoryW(shadersDir_.c_str(), nullptr);
				const DWORD err = GetLastError();
				Assert::IsTrue(created != FALSE,
					(L"TestPerturbationGuard: failed to create <CurrentExeDir>\\shaders (" + shadersDir_ +
						L", win32=" + std::to_wstring(err) + L")").c_str());
				createdShadersDir_ = true;
			}
			else
			{
				Assert::IsTrue((dirAttr & FILE_ATTRIBUTE_DIRECTORY) != 0,
					(L"TestPerturbationGuard: <CurrentExeDir>\\shaders exists but is not a directory: " + shadersDir_).c_str());
			}

			const DWORD targetAttr = GetFileAttributesW(targetPath_.c_str());
			if (targetAttr != INVALID_FILE_ATTRIBUTES)
			{
				Assert::IsTrue((targetAttr & FILE_ATTRIBUTE_DIRECTORY) == 0,
					(L"TestPerturbationGuard: <CurrentExeDir>\\shaders\\VpvTest1LsbProbe.glsl is a directory: " + targetPath_).c_str());
				std::ifstream existing(targetPath_, std::ios::binary | std::ios::ate);
				Assert::IsTrue(existing.is_open(),
					(L"TestPerturbationGuard: failed to back up existing probe shader: " + targetPath_).c_str());
				const std::streamoff existingLen = existing.tellg();
				Assert::IsTrue(existingLen >= 0, L"TestPerturbationGuard: failed to measure existing probe shader");
				backupBytes_.resize(static_cast<size_t>(existingLen));
				if (existingLen > 0)
				{
					existing.seekg(0, std::ios::beg);
					Assert::IsTrue(static_cast<bool>(existing.read(&backupBytes_[0], static_cast<std::streamsize>(existingLen))),
						(L"TestPerturbationGuard: failed to read existing probe shader backup: " + targetPath_).c_str());
				}
				hadExistingTarget_ = true;
				if (backupBytes_ == shaderText)
					return;
			}

			bool wrote = false;
			DWORD writeErr = 0;
			{
				std::ofstream out(targetPath_, std::ios::binary | std::ios::trunc);
				if (out.is_open())
				{
					out.write(shaderText.data(), static_cast<std::streamsize>(shaderText.size()));
					out.flush();
					wrote = out.good();
				}
				if (!wrote)
					writeErr = GetLastError();
			}
			if (!wrote)
			{
				if (!hadExistingTarget_)
					DeleteFileW(targetPath_.c_str());
				if (createdShadersDir_)
					RemoveDirectoryW(shadersDir_.c_str());
				Assert::Fail((L"TestPerturbationGuard: failed to stage VpvTest1LsbProbe.glsl at " + targetPath_ +
					L" (win32=" + std::to_wstring(writeErr) + L")").c_str());
			}
			staged_ = true;
		}
		TestPerturbationGuard(const TestPerturbationGuard&) = delete;
		TestPerturbationGuard& operator=(const TestPerturbationGuard&) = delete;
		~TestPerturbationGuard() noexcept
		{
			try
			{
				if (staged_)
				{
					if (hadExistingTarget_)
					{
						std::ofstream out(targetPath_, std::ios::binary | std::ios::trunc);
						if (out.is_open())
						{
							if (!backupBytes_.empty())
								out.write(backupBytes_.data(), static_cast<std::streamsize>(backupBytes_.size()));
							out.flush();
						}
					}
					else
					{
						SetFileAttributesW(targetPath_.c_str(), FILE_ATTRIBUTE_NORMAL);
						DeleteFileW(targetPath_.c_str());
					}
				}
				if (createdShadersDir_)
					RemoveDirectoryW(shadersDir_.c_str());
			}
			catch (...)
			{
			}
		}

		std::string ShaderConfigStanza() const
		{
			return
				"[vprenderer.viewport]\n"
				"anamorphic_scale: 1.25\n"
				"[shader.nls]\n"
				"label: Off\n"
				"[shader.nls.vpv_test_1lsb_probe]\n"
				"shader_type: nls\n"
				"label: Test 1-LSB Leak Probe\n"
				"stage: pre_resize\n"
				"order: 10\n"
				"glsl_file: VpvTest1LsbProbe.glsl\n"
				"quality: high\n"
				"geometry: classic\n"
				"strength: 1.0\n"
				"curve: 2.0\n"
				"tolerance_percent: 5\n"
				"max_stretch_ratio: 1.4\n"
				"aspect_direction: narrower_only\n"
				"vprenderer_max_crop_percent: 0\n"
				"vprenderer_crop_preference: preserve_image\n";
		}

		std::vector<std::string> ShaderProfiles() const
		{
			return { "nls.vpv_test_1lsb_probe" };
		}

	private:
		std::wstring shadersDir_;
		std::wstring targetPath_;
		std::string backupBytes_;
		bool createdShadersDir_ = false;
		bool hadExistingTarget_ = false;
		bool staged_ = false;
	};

	std::string ResolveNlsSourceFile(const std::string& dllPath)
	{
		auto isRegularFile = [](const std::string& path) {
			const DWORD attr = GetFileAttributesA(path.c_str());
			return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
		};
		auto stripTrailingSep = [](std::string dir) {
			while (!dir.empty() && (dir.back() == '\\' || dir.back() == '/'))
				dir.pop_back();
			return dir;
		};
		auto parentOf = [](const std::string& dir) -> std::string {
			const size_t slash = dir.find_last_of("\\/");
			return slash == std::string::npos ? std::string() : dir.substr(0, slash);
		};

		std::vector<std::string> baseDirs;
		if (!dllPath.empty())
		{
			const std::string dllDir = parentOf(dllPath);
			if (!dllDir.empty())
			{
				baseDirs.push_back(dllDir);
				const std::string dllParent = parentOf(dllDir);
				if (!dllParent.empty())
					baseDirs.push_back(dllParent);
			}
		}
		std::string cur = stripTrailingSep(MatrixHere());
		for (int up = 0; up <= 3 && !cur.empty(); ++up)
		{
			baseDirs.push_back(cur);
			cur = parentOf(cur);
		}
		const std::string repoRoot = stripTrailingSep(SettingsTestSupport::RepoRoot());
		if (!repoRoot.empty())
			baseDirs.push_back(repoRoot);

		for (const std::string& dir : baseDirs)
		{
			const std::string candidate = dir + "\\shaders\\NLS.glsl";
			if (isRegularFile(candidate))
				return candidate;
		}
		return std::string();
	}

	// Bill's unmodified 246353416 DLL loads NLS.glsl strictly from <CurrentExeDir>\shaders\NLS.glsl
	// (MadVRShaderLoader::ResolveShaderFilename rejects absolute paths and Bill ignores VP_TEST_SHADER_DIR).
	// This RAII guard stages the real NLS.glsl beside GetModuleFileNameW(nullptr) for the duration of M-5(b),
	// preserving & restoring any pre-existing file and removing any file/directory it created on exit (Rule 2).
	class StagedExeNlsShaderGuard
	{
	public:
		explicit StagedExeNlsShaderGuard(const std::string& sourcePath)
		{
			Assert::IsFalse(sourcePath.empty(), L"M-5b: ResolveNlsSourceFile could not locate real NLS.glsl");
			std::string sourceBytes;
			{
				std::ifstream in(sourcePath, std::ios::binary | std::ios::ate);
				Assert::IsTrue(in.is_open(), (L"M-5b: failed to open source NLS.glsl: " + WideOf(sourcePath)).c_str());
				const std::streamoff len = in.tellg();
				Assert::IsTrue(len > 0, (L"M-5b: source NLS.glsl is empty: " + WideOf(sourcePath)).c_str());
				sourceBytes.resize(static_cast<size_t>(len));
				in.seekg(0, std::ios::beg);
				Assert::IsTrue(static_cast<bool>(in.read(&sourceBytes[0], static_cast<std::streamsize>(len))),
					(L"M-5b: failed to read source NLS.glsl: " + WideOf(sourcePath)).c_str());
			}

			std::vector<wchar_t> exeBuf(32768, L'\0');
			const DWORD exeLen = GetModuleFileNameW(nullptr, exeBuf.data(), static_cast<DWORD>(exeBuf.size()));
			Assert::IsTrue(exeLen > 0 && exeLen < exeBuf.size(), L"M-5b: GetModuleFileNameW(nullptr) failed");
			const std::wstring exePath(exeBuf.data(), exeLen);
			const size_t slash = exePath.find_last_of(L"\\/");
			Assert::IsTrue(slash != std::wstring::npos, L"M-5b: current executable path has no directory separator");

			shadersDir_ = exePath.substr(0, slash) + L"\\shaders";
			targetPath_ = shadersDir_ + L"\\NLS.glsl";

			const DWORD dirAttr = GetFileAttributesW(shadersDir_.c_str());
			if (dirAttr == INVALID_FILE_ATTRIBUTES)
			{
				const BOOL created = CreateDirectoryW(shadersDir_.c_str(), nullptr);
				const DWORD err = GetLastError();
				Assert::IsTrue(created != FALSE,
					(L"M-5b: failed to create <CurrentExeDir>\\shaders (" + shadersDir_ +
						L", win32=" + std::to_wstring(err) + L")").c_str());
				createdShadersDir_ = true;
			}
			else
			{
				Assert::IsTrue((dirAttr & FILE_ATTRIBUTE_DIRECTORY) != 0,
					(L"M-5b: <CurrentExeDir>\\shaders exists but is not a directory: " + shadersDir_).c_str());
			}

			const DWORD targetAttr = GetFileAttributesW(targetPath_.c_str());
			if (targetAttr != INVALID_FILE_ATTRIBUTES)
			{
				Assert::IsTrue((targetAttr & FILE_ATTRIBUTE_DIRECTORY) == 0,
					(L"M-5b: <CurrentExeDir>\\shaders\\NLS.glsl is a directory: " + targetPath_).c_str());
				std::ifstream existing(targetPath_, std::ios::binary | std::ios::ate);
				Assert::IsTrue(existing.is_open(),
					(L"M-5b: failed to back up existing NLS.glsl: " + targetPath_).c_str());
				const std::streamoff existingLen = existing.tellg();
				Assert::IsTrue(existingLen >= 0, L"M-5b: failed to measure existing NLS.glsl");
				backupBytes_.resize(static_cast<size_t>(existingLen));
				if (existingLen > 0)
				{
					existing.seekg(0, std::ios::beg);
					Assert::IsTrue(static_cast<bool>(existing.read(&backupBytes_[0], static_cast<std::streamsize>(existingLen))),
						(L"M-5b: failed to read existing NLS.glsl backup: " + targetPath_).c_str());
				}
				hadExistingTarget_ = true;
				if (backupBytes_ == sourceBytes)
					return;
			}

			bool wrote = false;
			DWORD writeErr = 0;
			{
				std::ofstream out(targetPath_, std::ios::binary | std::ios::trunc);
				if (out.is_open())
				{
					out.write(sourceBytes.data(), static_cast<std::streamsize>(sourceBytes.size()));
					out.flush();
					wrote = out.good();
				}
				if (!wrote)
					writeErr = GetLastError();
			}
			if (!wrote)
			{
				if (!hadExistingTarget_)
					DeleteFileW(targetPath_.c_str());
				if (createdShadersDir_)
					RemoveDirectoryW(shadersDir_.c_str());
				Assert::Fail((L"M-5b: failed to stage NLS.glsl at " + targetPath_ +
					L" (win32=" + std::to_wstring(writeErr) + L")").c_str());
			}
			staged_ = true;
		}

		StagedExeNlsShaderGuard(const StagedExeNlsShaderGuard&) = delete;
		StagedExeNlsShaderGuard& operator=(const StagedExeNlsShaderGuard&) = delete;

		~StagedExeNlsShaderGuard() noexcept
		{
			try
			{
				if (staged_)
				{
					if (hadExistingTarget_)
					{
						std::ofstream out(targetPath_, std::ios::binary | std::ios::trunc);
						if (out.is_open())
						{
							if (!backupBytes_.empty())
								out.write(backupBytes_.data(), static_cast<std::streamsize>(backupBytes_.size()));
							out.flush();
						}
					}
					else
					{
						SetFileAttributesW(targetPath_.c_str(), FILE_ATTRIBUTE_NORMAL);
						DeleteFileW(targetPath_.c_str());
					}
				}
				if (createdShadersDir_)
					RemoveDirectoryW(shadersDir_.c_str());
			}
			catch (...)
			{
			}
		}

	private:
		std::wstring shadersDir_;
		std::wstring targetPath_;
		std::string backupBytes_;
		bool createdShadersDir_ = false;
		bool hadExistingTarget_ = false;
		bool staged_ = false;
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
		void SetIsolatedProbe(DLL_DIRECTORY_COOKIE cookie, const std::wstring& tempDllPath)
		{
			dirCookie_ = cookie;
			tempDllPath_ = tempDllPath;
		}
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
			{
				const auto shutdownFn = reinterpret_cast<VideoProcessorLibplaceboShutdownFn>(
					GetProcAddress(dll_, VP_LIBPLACEBO_SHUTDOWN_EXPORT));
				if (shutdownFn)
					shutdownFn();
				FreeLibrary(dll_);
			}
			dll_ = nullptr;
			if (dirCookie_)
				RemoveDllDirectory(dirCookie_);
			dirCookie_ = nullptr;
			if (!tempDllPath_.empty())
				DeleteFileW(tempDllPath_.c_str());
			tempDllPath_.clear();
		}

	private:
		HMODULE dll_ = nullptr;
		DLL_DIRECTORY_COOKIE dirCookie_ = nullptr;
		std::wstring tempDllPath_;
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

	std::wstring CanonicalPathLowerW(const std::string& path)
	{
		const std::wstring wide = WideOf(path);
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

	std::string ResolveShaderDirForDll(const std::string& dllPath, bool allowCurrentTreeFallback = true)
	{
		auto hasShaders = [](const std::string& dir) {
			return !dir.empty() &&
				GetFileAttributesA((dir + "\\shaders\\SDR tone shape.glsl").c_str()) != INVALID_FILE_ATTRIBUTES &&
				GetFileAttributesA((dir + "\\shaders\\DV trims.glsl").c_str()) != INVALID_FILE_ATTRIBUTES;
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
		if (!allowCurrentTreeFallback)
			return std::string();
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

	// F77 limited-range BTB/WTW probe: 10-bit 4:2:0 P010 with explicit below-black code 40 (< 64)
	// and above-white code 980 (> 940), alongside legal limited-range reference bars (64, 502, 940).
	void FillP010BtbWtwFrame(std::vector<BYTE>& frame, int width, int height)
	{
		P010FrameLayout layout{};
		Assert::IsTrue(GetP010FrameLayout(static_cast<uint32_t>(width), static_cast<uint32_t>(height), layout),
			L"GetP010FrameLayout must succeed for F77 BTB/WTW geometry");
		Assert::IsTrue(frame.size() >= layout.frameBytes, L"P010 frame buffer sized for F77 BTB/WTW layout");
		uint16_t* yPlane = reinterpret_cast<uint16_t*>(frame.data());
		uint16_t* uvPlane = reinterpret_cast<uint16_t*>(frame.data() + layout.planeBytes);
		const size_t strideSamples = layout.rowBytes / sizeof(uint16_t);
		constexpr uint32_t kBars[5] = { 40u, 64u, 502u, 940u, 980u };
		for (int y = 0; y < height; ++y)
		{
			uint16_t* yRow = yPlane + static_cast<size_t>(y) * strideSamples;
			for (int x = 0; x < width; ++x)
			{
				const int band = (std::min)(4, (x * 5) / (std::max)(1, width));
				yRow[x] = static_cast<uint16_t>(kBars[band] << 6);
			}
		}
		for (int cy = 0; cy < height / 2; ++cy)
		{
			uint16_t* uvRow = uvPlane + static_cast<size_t>(cy) * strideSamples;
			for (int cx = 0; cx < width / 2; ++cx)
			{
				uvRow[cx * 2 + 0] = static_cast<uint16_t>(512u << 6);
				uvRow[cx * 2 + 1] = static_cast<uint16_t>(512u << 6);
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

	// Corrupted Dolby Vision RGB tunnel frame (Opus M-5e): starts from BuildDvTunnelFrame
	// (low8 R210 or BGRA_8BIT) and corrupts all 3 redundant CRC-protected copies of packet 0
	// (pixels copy * 1024 + bit for bit in 0..31) while keeping every RGB8 channel in [0..255]
	// so CRGBDolbyVisionTunnelFormatter rejects DV lock, detects low8 alignment, sets
	// allowSdrFallback = true, and routes both Bill and Original through SDR RGB8 passthrough.
	std::vector<BYTE> BuildCorruptedDvTunnelFrame(VideoFrameEncoding containerEncoding, int width, int height)
	{
		std::vector<BYTE> wrapped = BuildDvTunnelFrame(containerEncoding, width, height);
		const uint32_t w = static_cast<uint32_t>(width);
		const uint32_t rowBytes = containerEncoding == VideoFrameEncoding::R210 ?
			((w + 63u) / 64u) * 256u : w * 4u;
		constexpr size_t kPacketBits = 1024;
		constexpr size_t kRepeats = 3;
		for (size_t copy = 0; copy < kRepeats; ++copy)
		{
			for (size_t bit = 0; bit < 32; ++bit)
			{
				const size_t pixel = copy * kPacketBits + bit;
				const size_t y = pixel / w;
				const size_t x = pixel % w;
				const size_t offset = y * static_cast<size_t>(rowBytes) + x * 4u;
				Assert::IsTrue(offset + 4u <= wrapped.size(), L"corrupted DV packet pixel in bounds");
				if (containerEncoding == VideoFrameEncoding::R210)
				{
					uint32_t word = (static_cast<uint32_t>(wrapped[offset + 0]) << 24) |
						(static_cast<uint32_t>(wrapped[offset + 1]) << 16) |
						(static_cast<uint32_t>(wrapped[offset + 2]) << 8) |
						static_cast<uint32_t>(wrapped[offset + 3]);
					// Flip bit 0 on even bits (breaks low8 parity/CRC) and bit 2 on odd bits
					// (breaks both low8 and high8 parity/CRC) while keeping B10 strictly in [0..255].
					word ^= ((bit & 1u) == 0u) ? 1u : 4u;
					wrapped[offset + 0] = static_cast<BYTE>(word >> 24);
					wrapped[offset + 1] = static_cast<BYTE>(word >> 16);
					wrapped[offset + 2] = static_cast<BYTE>(word >> 8);
					wrapped[offset + 3] = static_cast<BYTE>(word);
				}
				else
				{
					wrapped[offset + 0] ^= 1u;
				}
			}
		}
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
		bool attachVpv = true;
		bool includeBtbWtw = false;
		int sourceWidth = kMatrixWidth;
		int sourceHeight = kMatrixHeight;
		int windowWidth = kMatrixWindowWidth;
		int windowHeight = kMatrixWindowHeight;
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
			opt.rendererDll : SettingsTestSupport::ResolveBesideOrParent(folder, "vprenderer\\VideoProcessorVPRenderer.dll");

		// Stage C: split mixed config text into pure-Bill VideoProcessor.cfg + sibling vpv.cfg
		// in an isolated temp folder destroyed AFTER MatrixRunResources tears down the renderer.
		std::ostringstream rawConfig;
		if (opt.plainConfig)
		{
			rawConfig << "[general]\npersist_profile_selection: false\n" << opt.extraConfig;
		}
		else
		{
			rawConfig << "[general]\npersist_profile_selection: false\n"
				<< "[vprenderer.input.low_latency]\nwhen: $source_rate > 0\ncapture_path: "
				<< opt.capturePath << "\n" << opt.extraConfig;
		}
		SettingsTestSupport::ScopedSplitConfigDir splitCfg("vp-original-matrix", rawConfig.str());
		const std::string& configPath = splitCfg.hostPath;

		const int srcWidth = opt.sourceWidth > 0 ? opt.sourceWidth : kMatrixWidth;
		const int srcHeight = opt.sourceHeight > 0 ? opt.sourceHeight : kMatrixHeight;
		const int winWidth = opt.windowWidth > 0 ? opt.windowWidth : kMatrixWindowWidth;
		const int winHeight = opt.windowHeight > 0 ? opt.windowHeight : kMatrixWindowHeight;

		MatrixCallback callback;
		MatrixClock clock;
		MatrixRunResources resources;
		const bool alreadyLoaded = (GetModuleHandleA(dllPath.c_str()) != nullptr);
		if (alreadyLoaded)
		{
			Logger::WriteMessage(("   matrix harness: renderer DLL already mapped in process before load: " +
				dllPath + "\n").c_str());
		}
		HMODULE dll = nullptr;
		if (!opt.attachVpv)
		{
			// Unconditionally isolate unattached direct-DLL runs via a uniquely named temp copy +
			// AddDllDirectory (eliminating any path-alias risk if another test mapped the DLL under
			// a different path string).
			static std::atomic<uint64_t> sUnattachedProbeSeq{ 0 };
			const std::wstring wideDll = WideOf(dllPath);
			wchar_t fullDllBuf[MAX_PATH] = {};
			const DWORD fullLen = GetFullPathNameW(wideDll.c_str(), MAX_PATH, fullDllBuf, nullptr);
			const std::wstring canonicalDll = (fullLen > 0 && fullLen < MAX_PATH) ?
				std::wstring(fullDllBuf, fullLen) : wideDll;
			const size_t slash = canonicalDll.find_last_of(L"\\/");
			const std::wstring pluginDir = slash == std::wstring::npos ? std::wstring() : canonicalDll.substr(0, slash);
			wchar_t tempDir[MAX_PATH] = {};
			Assert::IsTrue(GetTempPathW(MAX_PATH, tempDir) != 0, L"GetTempPathW failed for unattached probe");
			const std::wstring probePath = std::wstring(tempDir) + L"vp-matrix-unattached-" +
				std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(++sUnattachedProbeSeq) + L".dll";
			Assert::IsTrue(CopyFileW(canonicalDll.c_str(), probePath.c_str(), FALSE) != FALSE,
				L"CopyFileW failed for unattached probe DLL");
			const DLL_DIRECTORY_COOKIE dirCookie = AddDllDirectory(pluginDir.c_str());
			resources.SetIsolatedProbe(dirCookie, probePath);
			Assert::IsNotNull(dirCookie, L"AddDllDirectory failed for unattached probe plugin directory");
			Assert::IsNull(GetModuleHandleW(probePath.c_str()),
				L"fresh unattached probe DLL copy must not already be loaded");
			Logger::WriteMessage("   matrix harness: unattached probe isolated via unique temp DLL copy\n");
			dll = LoadLibraryExW(probePath.c_str(), nullptr,
				LOAD_LIBRARY_SEARCH_USER_DIRS | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
		}
		else
		{
			dll = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
		}
		resources.SetModule(dll);
		Assert::IsNotNull(dll, (L"cannot load renderer DLL: " + WideOf(dllPath)).c_str());

		using CreateFn = IVideoRenderer* (__cdecl*)(
			IRendererCallback*, uint32_t, HWND, ITimingClock*, bool, size_t,
			VideoConversionOverride, const char*, VideoProcessorLibplaceboLogSink);
		using DestroyFn = void(__cdecl*)(IVideoRenderer*);
		const auto create = reinterpret_cast<CreateFn>(GetProcAddress(dll, "VideoProcessorLibplaceboCreateRenderer"));
		const auto destroy = reinterpret_cast<DestroyFn>(GetProcAddress(dll, "VideoProcessorLibplaceboDestroyRenderer"));
		Assert::IsTrue(create && destroy, L"renderer DLL must export Create/Destroy factory");

		bool vpvAttached = false;
		std::string attachReason;
		if (opt.attachVpv)
		{
			vpvAttached = Vpv::PluginGuard::Check(dll, attachReason) && Vpv::PluginGuard::Attach(dll, attachReason);
			if (opt.rendererDll.empty())
			{
				Assert::IsTrue(vpvAttached,
					(L"TD-39: PluginGuard::Check/Attach failed on current VP-V DLL: " + WideOf(attachReason)).c_str());
			}
		}

		const std::string onscreenEnv = MatrixEnvText("VP_TEST_HARNESS_ONSCREEN");
		const bool onscreen = onscreenEnv == "1" || onscreenEnv == "true" || onscreenEnv == "on";
		const int winX = onscreen ? 40 : -4000;
		const int winY = onscreen ? 40 : -4000;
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
			winX, winY, winWidth, winHeight,
			nullptr, nullptr, wc.hInstance, nullptr);
		resources.SetWindow(hwnd);
		Assert::IsNotNull(hwnd, L"harness window created");
		ShowWindow(hwnd, SW_SHOWNOACTIVATE);

		IVideoRenderer* renderer = create(
			&callback, 1, hwnd, &clock, true, kMatrixQueueCapacity,
			VideoConversionOverride::VIDEOCONVERSION_NONE, configPath.c_str(), &MatrixCaptureLog);
		result.created = renderer != nullptr;
		resources.SetRenderer(renderer, destroy);
		Assert::IsNotNull(renderer, (L"renderer creation failed for " + WideOf(dllPath)).c_str());
		if (opt.attachVpv && opt.rendererDll.empty())
		{
			IVideoRenderer* extension = vpvAttached ? renderer : nullptr;
			Assert::IsNotNull(extension,
				(L"TD-39: current VP-V DLL extension must be non-null when attached: " + WideOf(attachReason)).c_str());
		}

		VideoStateComPtr state = new VideoState();
		state->valid = true;
		const int rateNum = opt.film ? 24000 : 60000;
		const int rateDen = 1001;
		state->displayMode = std::make_shared<DisplayMode>(srcWidth, srcHeight, false, rateNum, rateDen);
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
			const bool loaded = profileConfig.Load(configPath, ConfigFile::ReadPolicy::Fresh);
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
			Assert::IsTrue(GetP010FrameLayout(static_cast<uint32_t>(srcWidth), static_cast<uint32_t>(srcHeight), layout),
				L"GetP010FrameLayout must succeed before Start()");
			Assert::IsTrue(frameBytes >= layout.frameBytes, L"P010 frameBytes must cover P010FrameLayout before Start()");
		}
		else if (opt.encoding == VideoFrameEncoding::P210)
		{
			P210FrameLayout layout{};
			Assert::IsTrue(GetP210FrameLayout(static_cast<uint32_t>(srcWidth), static_cast<uint32_t>(srcHeight), layout),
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
				FillV210Frame(buffer, srcWidth, srcHeight, rowBytes, contentStep);
			}
			else if (opt.encoding == VideoFrameEncoding::P010)
			{
				if (opt.includeBtbWtw)
					FillP010BtbWtwFrame(buffer, srcWidth, srcHeight);
				else
					FillP010Frame(buffer, srcWidth, srcHeight, opt.pqSourceNits > 0.0, contentStep);
			}
			else if (opt.encoding == VideoFrameEncoding::P210)
			{
				FillP210Frame(buffer, srcWidth, srcHeight, opt.pqSourceNits > 0.0, contentStep);
			}
			else if (opt.encoding == VideoFrameEncoding::R210)
			{
				FillR210Frame(buffer, srcWidth, srcHeight, rowBytes, opt.pqSourceNits > 0.0, contentStep);
			}
			else if (opt.encoding == VideoFrameEncoding::BGRA_8BIT)
			{
				FillBgra8Frame(buffer, srcWidth, srcHeight, rowBytes, contentStep);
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

		const bool presentedLive = renderer->HasPresentedLiveFrame();
		resources.ReleaseRenderer();
		resources.Release();
		result.adapterParsed = LastRunAdapterName(result.adapterName);
		{
			std::lock_guard<std::mutex> guard(g_matrixLogMutex);
			result.log = g_matrixLog;
		}
		// Fail-closed: on-screen runs require real HasPresentedLiveFrame(); default off-screen (-4000, -4000)
		// runs accept Bill's DXGI_STATUS_OCCLUDED live-render signal only with a completed capture and zero
		// render_failed drops (pixel-hash and non-degenerate stdDev assertions remain strictly enforced).
		result.presented = presentedLive ||
			(!onscreen &&
				result.Logged("rendered_but_occluded=1") &&
				!result.captureMetadata.empty() &&
				!result.Logged("Alpha dropped frame: reason=render_failed"));
		++g_matrixPresentation.runs;
		if (onscreen)
			++g_matrixPresentation.onscreenRuns;
		if (onscreen && presentedLive)
			++g_matrixPresentation.live;
		else if (result.presented && !presentedLive)
			++g_matrixPresentation.occluded;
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

	// ---- P-BILL identity matrix: the "Bill" DLL must really be Bill's ---------------------------------------------
	// Every check here is a hard failure, never a skip: a VP-V DLL passed as VP_TEST_BILL_RENDERER_DLL would make the
	// whole identity proof compare VP-V with itself. Two independent proofs:
	//   (1) its PE export table has none of VP-V's extension exports (it does have Bill's factory, so the parse is real);
	//   (2) its factory's Bill identity line (A3 keeps Bill's exact string) names a commit whose hash starts with
	//       VP_TEST_BILL_RENDERER_COMMIT (set by tools/run_original_pathway_matrix.ps1) and dirty=0.
	const char* const kVpvOnlyExports[] = {
		"VideoProcessorLibplaceboVpvAbi",
		"VideoProcessorLibplaceboVpvAttach",
		"VideoProcessorLibplaceboGetBuildId",
		"VideoProcessorLibplaceboVpvQueryExtension",
	};

	// Export names from the DLL file itself (no load, no DllMain). False when the file is not a readable PE32+ image.
	bool ReadPeExportNames(const std::string& path, std::vector<std::string>& names, std::string& error)
	{
		std::ifstream in(path, std::ios::binary);
		const std::vector<unsigned char> image((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		auto read32 = [&](size_t at, uint32_t& v) {
			if (at + 4 > image.size())
				return false;
			std::memcpy(&v, image.data() + at, 4);
			return true;
		};
		auto read16 = [&](size_t at, uint16_t& v) {
			if (at + 2 > image.size())
				return false;
			std::memcpy(&v, image.data() + at, 2);
			return true;
		};
		uint16_t mz = 0;
		uint32_t peAt = 0;
		uint32_t signature = 0;
		if (!read16(0, mz) || mz != 0x5A4D || !read32(0x3C, peAt) || !read32(peAt, signature) || signature != 0x00004550)
		{
			error = "not a PE image: " + path;
			return false;
		}
		const size_t fileHeader = peAt + 4;
		uint16_t sectionCount = 0;
		uint16_t optionalSize = 0;
		uint16_t magic = 0;
		if (!read16(fileHeader + 2, sectionCount) || !read16(fileHeader + 16, optionalSize) || !read16(fileHeader + 20, magic) ||
			magic != 0x20B)
		{
			error = "not a PE32+ (x64) image: " + path;
			return false;
		}
		const size_t optional = fileHeader + 20;
		uint32_t exportRva = 0;
		if (!read32(optional + 112, exportRva) || exportRva == 0)
		{
			error = "no export directory: " + path;
			return false;
		}
		const size_t sections = optional + optionalSize;
		auto toOffset = [&](uint32_t rva, size_t& offset) {
			for (uint16_t s = 0; s < sectionCount; ++s)
			{
				const size_t header = sections + static_cast<size_t>(s) * 40;
				uint32_t virtualSize = 0;
				uint32_t virtualAddress = 0;
				uint32_t rawSize = 0;
				uint32_t rawAt = 0;
				if (!read32(header + 8, virtualSize) || !read32(header + 12, virtualAddress) ||
					!read32(header + 16, rawSize) || !read32(header + 20, rawAt))
					return false;
				const uint32_t span = virtualSize > rawSize ? virtualSize : rawSize;
				if (rva >= virtualAddress && rva < virtualAddress + span)
				{
					offset = static_cast<size_t>(rva - virtualAddress) + rawAt;
					return offset < image.size();
				}
			}
			return false;
		};
		size_t exportAt = 0;
		uint32_t nameCount = 0;
		uint32_t namesRva = 0;
		size_t namesAt = 0;
		if (!toOffset(exportRva, exportAt) || !read32(exportAt + 24, nameCount) || !read32(exportAt + 32, namesRva) ||
			!toOffset(namesRva, namesAt))
		{
			error = "unreadable export directory: " + path;
			return false;
		}
		for (uint32_t i = 0; i < nameCount; ++i)
		{
			uint32_t nameRva = 0;
			size_t nameAt = 0;
			if (!read32(namesAt + static_cast<size_t>(i) * 4, nameRva) || !toOffset(nameRva, nameAt))
			{
				error = "unreadable export name: " + path;
				return false;
			}
			std::string name;
			while (nameAt < image.size() && image[nameAt] != 0)
				name.push_back(static_cast<char>(image[nameAt++]));
			names.push_back(name);
		}
		return true;
	}

	bool IsHex(const std::string& text)
	{
		return !text.empty() && std::all_of(text.begin(), text.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; });
	}

	std::string LowerOf(std::string text)
	{
		std::transform(text.begin(), text.end(), text.begin(), [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
		return text;
	}

	struct BillIdentityLine
	{
		bool found = false;
		std::string hash;
		std::string dirty;
		std::string line;
	};

	// Bill's factory line: "VP build identity: module=renderer commit=<url ending in the hash> branch=.. dirty=N build=..".
	BillIdentityLine ParseBillIdentity(const std::vector<std::string>& log)
	{
		static const std::regex identity(R"(^VP build identity: module=renderer commit=(\S+) branch=\S+ dirty=([01]) build=\S+$)");
		BillIdentityLine result;
		for (const std::string& raw : log)
		{
			std::string line = raw;
			while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
				line.pop_back();
			std::smatch m;
			if (!std::regex_match(line, m, identity))
				continue;
			const std::string url = m[1].str();
			const size_t slash = url.find_last_of('/');
			result.found = true;
			result.hash = LowerOf(slash == std::string::npos ? url : url.substr(slash + 1));
			result.dirty = m[2].str();
			result.line = line;
			return result;
		}
		return result;
	}

	// The commit the runner pins (tools/run_original_pathway_matrix.ps1 -BillCommit, default base_ref). Hard failure
	// when unset or not a usable hash prefix (at least 7 hex digits).
	std::string RequiredBillCommit(const char* testName)
	{
		const std::string commit = LowerOf(MatrixEnvText("VP_TEST_BILL_RENDERER_COMMIT"));
		Assert::IsTrue(commit.size() >= 7 && IsHex(commit), WideOf(std::string(testName) +
			": VP_TEST_BILL_RENDERER_COMMIT must name Bill's commit (>= 7 hex digits); got '" + commit +
			"'. Run through tools/run_original_pathway_matrix.ps1.").c_str());
		return commit;
	}

	// Fails the test unless billDll is Bill's renderer at the pinned commit. Returns the identity hash for the per-run
	// checks. Runs before any GPU work.
	std::string RequireBillRendererIdentity(const char* testName, const std::string& billDll)
	{
		const std::string commit = RequiredBillCommit(testName);
		std::vector<std::string> exports;
		std::string error;
		Assert::IsTrue(ReadPeExportNames(billDll, exports, error), WideOf(std::string(testName) + ": " + error).c_str());
		Assert::IsTrue(std::find(exports.begin(), exports.end(), "VideoProcessorLibplaceboCreateRenderer") != exports.end(),
			WideOf(std::string(testName) + ": the Bill DLL exports no renderer factory: " + billDll).c_str());
		for (const char* vpvExport : kVpvOnlyExports)
			Assert::IsTrue(std::find(exports.begin(), exports.end(), vpvExport) == exports.end(), WideOf(std::string(testName) +
				": VP_TEST_BILL_RENDERER_DLL exports VP-V's " + vpvExport + ", so it is not Bill's renderer: " + billDll).c_str());

		// The factory's identity line, from an isolated temp copy (a null callback: Bill logs identity, then refuses).
		wchar_t tempDir[MAX_PATH] = {};
		Assert::IsTrue(GetTempPathW(MAX_PATH, tempDir) != 0, L"GetTempPathW failed for the Bill identity probe");
		const std::wstring wideDll = WideOf(billDll);
		const std::wstring pluginDir = wideDll.substr(0, wideDll.find_last_of(L"\\/"));
		const std::wstring probePath = std::wstring(tempDir) + L"vp-matrix-bill-identity-" +
			std::to_wstring(GetCurrentProcessId()) + L".dll";
		Assert::IsTrue(CopyFileW(wideDll.c_str(), probePath.c_str(), FALSE) != FALSE, L"CopyFileW failed for the Bill identity probe");
		struct ProbeGuard
		{
			HMODULE dll = nullptr;
			DLL_DIRECTORY_COOKIE cookie = nullptr;
			std::wstring path;
			~ProbeGuard()
			{
				if (dll)
				{
					const auto shutdownFn = reinterpret_cast<VideoProcessorLibplaceboShutdownFn>(
						GetProcAddress(dll, VP_LIBPLACEBO_SHUTDOWN_EXPORT));
					if (shutdownFn)
						shutdownFn();
					FreeLibrary(dll);
				}
				if (cookie) RemoveDllDirectory(cookie);
				DeleteFileW(path.c_str());
			}
		} guard;
		guard.path = probePath;
		guard.cookie = AddDllDirectory(pluginDir.c_str());
		guard.dll = LoadLibraryExW(probePath.c_str(), nullptr, LOAD_LIBRARY_SEARCH_USER_DIRS | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
		Assert::IsNotNull(guard.dll, WideOf(std::string(testName) + ": cannot load the Bill DLL copy for the identity probe").c_str());
		using CreateFn = IVideoRenderer* (__cdecl*)(
			IRendererCallback*, uint32_t, HWND, ITimingClock*, bool, size_t,
			VideoConversionOverride, const char*, VideoProcessorLibplaceboLogSink);
		const auto create = reinterpret_cast<CreateFn>(GetProcAddress(guard.dll, "VideoProcessorLibplaceboCreateRenderer"));
		Assert::IsTrue(create != nullptr, L"the Bill DLL copy exports the factory");
		{
			std::lock_guard<std::mutex> lock(g_matrixLogMutex);
			g_matrixLog.clear();
		}
		Assert::IsNull(create(nullptr, 0, nullptr, nullptr, false, 0, VideoConversionOverride::VIDEOCONVERSION_NONE, "", &MatrixCaptureLog),
			L"Bill's factory refuses a null callback");
		std::vector<std::string> log;
		{
			std::lock_guard<std::mutex> lock(g_matrixLogMutex);
			log = g_matrixLog;
			g_matrixLog.clear();
		}
		const BillIdentityLine identity = ParseBillIdentity(log);
		Assert::IsTrue(identity.found, WideOf(std::string(testName) +
			": the Bill DLL logged no 'VP build identity: module=renderer commit=...' line in Bill's format").c_str());
		Assert::IsTrue(identity.hash.size() >= commit.size() && IsHex(identity.hash) && identity.hash.compare(0, commit.size(), commit) == 0,
			WideOf(std::string(testName) + ": the Bill DLL was built from " + identity.hash + ", not VP_TEST_BILL_RENDERER_COMMIT " +
				commit + " (" + identity.line + ")").c_str());
		Assert::AreEqual(std::string("0"), identity.dirty, WideOf(std::string(testName) +
			": the Bill DLL was built from a dirty tree (" + identity.line + ")").c_str());
		Logger::WriteMessage(("   Bill renderer identity: " + identity.line + "\n").c_str());
		return identity.hash;
	}

	// Each Bill run must log the same identity (the DLL compared is the DLL proven above).
	void CheckBillRunIdentity(const MatrixRunResult& billRes, const std::string& hash, const std::string& label, std::string& failures)
	{
		const BillIdentityLine identity = ParseBillIdentity(billRes.log);
		if (!identity.found || identity.hash != hash || identity.dirty != "0")
			failures += label + ": the Bill run did not log Bill's identity " + hash + " dirty=0; ";
	}

	// The runner's per-test evidence line (tools/run_original_pathway_matrix.ps1 requires one per requested test, N > 0).
	void WriteMatrixResult(const char* testName, size_t identityCases, size_t identical)
	{
		Logger::WriteMessage((std::string("MATRIX-RESULT ") + testName + " identity_cases=" + std::to_string(identityCases) +
			" identical=" + std::to_string(identical) + "\n").c_str());
		// SW-HARNESS item 9: onscreen=1 only when every run of this test was on screen.
		const MatrixPresentationTally& t = g_matrixPresentation;
		const bool allOnScreen = t.runs > 0 && t.onscreenRuns == t.runs;
		Logger::WriteMessage((std::string("MATRIX-PRESENTATION ") + testName + " onscreen=" + (allOnScreen ? "1" : "0") +
			" live=" + std::to_string(t.live) + " occluded=" + std::to_string(t.occluded) + "\n").c_str());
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
			const std::string billHash = RequireBillRendererIdentity("OriginalPathwayFullMatrixIdentityVsBill", billDll);
			size_t identityCases = 0;
			size_t identical = 0;

			// Fail-closed policy: zero allowed mismatches (never add an entry without an Owner divergence ID).
			struct AllowedMismatch { const char* testCase; const char* divergenceId; const char* reason; };
			static const std::array<AllowedMismatch, 0> kRegisteredFixes = {};
			auto isAllowedMismatch = [&](const std::string& label) {
				for (const AllowedMismatch& entry : kRegisteredFixes)
					if (label == entry.testCase)
						return true;
				return false;
			};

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
				CheckBillRunIdentity(billRes, billHash, c.name, failures);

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

				if (oursRes.Logged("unified renderer configuration ignored:"))
					failures += std::string(c.name) + ": ours unified renderer configuration ignored; ";
				if (billRes.Logged("unified renderer configuration ignored:"))
					failures += std::string(c.name) + ": bill unified renderer configuration ignored; ";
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
					++identityCases;
					if (oursRes.captureHash == billRes.captureHash)
						++identical;
					if (oursRes.captureHash != billRes.captureHash && !isAllowedMismatch(vsBill))
						failures += vsBill + ": Original pathway output differs (" +
							oursRes.captureHash + " vs " + billRes.captureHash + "); ";
				}
			}
			WriteMatrixResult("OriginalPathwayFullMatrixIdentityVsBill", identityCases, identical);
			if (identityCases == 0)
				failures += "no Original-vs-Bill case was compared; ";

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
					if (activeRes.Logged("unified renderer configuration ignored:"))
						failures += std::string(nc.label) + ": unified renderer configuration ignored; ";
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
						SetBothEnvA("VP_TEST_SHADER_DIR", nullptr);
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
						const bool leakHookLoaded = leakRes.Logged("Alpha shaders: loaded mpv GLSL hook");
						Logger::WriteMessage((std::string("== ") + target.label + " [ACTIVE]: perturbedOriginal=" +
							leakRes.captureHash + " (std=" + std::to_string(leakRes.stdDev) +
							", selected=" + (leakRes.shadersSelected ? "yes" : "NO") +
							", nlsHook=" + (leakHookLoaded ? "yes" : "NO") +
							"), bill=" + *target.billHash + "\n").c_str());
						if (leakRes.Logged("unified renderer configuration ignored:"))
							failures += std::string(target.label) + ": unified renderer configuration ignored; ";
						if (!leakRes.shadersSelected)
							failures += std::string(target.label) + ": 1-LSB perturbation shader was not selected; ";
						if (!leakHookLoaded)
							failures += std::string(target.label) + ": 1-LSB perturbation mpv GLSL hook did not load; ";
						if (leakRes.captureHash.empty())
							failures += std::string(target.label) + ": perturbed capture missing; ";
						else if (leakRes.stdDev <= kMinTenBitContrastStdDev)
							failures += std::string(target.label) + ": perturbed capture degenerate; ";
						else if (!target.billHash->empty() && leakRes.captureHash == *target.billHash)
							failures += std::string(target.label) + ": 1-LSB Original-pathway perturbation was NOT detected (hash matched Bill); ";
					}

					// Immediately after RAII TestPerturbationGuard exits: clean Original MUST match Bill again (Rule 2).
					SetBothEnvA("VP_TEST_SHADER_DIR", nullptr);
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
					if (cleanRes.Logged("unified renderer configuration ignored:"))
						failures += std::string(target.label) + " post-scope clean: unified renderer configuration ignored; ";
					if (cleanRes.captureHash.empty())
						failures += std::string(target.label) + " post-scope clean: capture missing; ";
					else if (!target.billHash->empty() && cleanRes.captureHash != *target.billHash)
						failures += std::string(target.label) + " post-scope clean: state leaked after TestPerturbationGuard exit (" +
							cleanRes.captureHash + " vs " + *target.billHash + "); ";
				}
			}

			Assert::IsTrue(failures.empty(), WideOf(failures).c_str());
		}

		// Opus 5.5 seal-audit item M-5: Extended Bill v2.0.11-beta Original-pathway pixel identity
		// covering the 3 highest-value gaps outside the 11-row Step0MatrixCases() matrix:
		//   (a) Unattached direct-DLL pixel identity (attachVpv=false with active vpv.cfg) +
		//       paired attached negative control (attachVpv=true diverges on the same config).
		//   (b) Upscale + NLS (960x540 V210 -> 1920x1080 target, ewa_lanczossharp + NLS.glsl) +
		//       paired nearest-upscaler and NLS-off negative controls (proving both upscaler and NLS warp pixels).
		//   (e) Dolby Vision invalid-packet / SDR-fallback (corrupted BGRA_8BIT tunnel packet 0 across
		//       all 3 CRC copies -> both DLLs enter Bill's SDR RGB8 fallback with identical hashes) +
		//       paired valid-DV negative control (proving locked DV diverges from SDR fallback).
		BEGIN_TEST_METHOD_ATTRIBUTE(OriginalPathwayExtendedBillIdentity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OriginalPathwayExtendedBillIdentity)
		{
			const MatrixEnvScope envScope;
			if (!RequireHardwareOrSkip("OriginalPathwayExtendedBillIdentity"))
				return;

			std::string billDll;
			if (!HardwarePrerequisites::BaselineRendererOrSkip(
				"OriginalPathwayExtendedBillIdentity",
				"VP_TEST_BILL_RENDERER_DLL",
				VP_LIBPLACEBO_PLUGIN_API_VERSION,
				billDll))
				return;
			const std::string billHash = RequireBillRendererIdentity("OriginalPathwayExtendedBillIdentity", billDll);
			size_t identityCases = 0;
			size_t identical = 0;

			const std::string origOnceEnv = MatrixEnvText("VP_TEST_ENTRANCE_ONCE");
			SetBothEnvA("VP_TEST_ADAPTER", nullptr);

			const std::string oursOriginalConfig =
				std::string(kDeterministicProfileBase) + "[vpv]\npipeline_original_pathway: on\n";
			const std::string pureBillConfig = std::string(kDeterministicProfileBase);

			std::string failures;

			// ---- M-5(a): Unattached direct-DLL pixel identity + attached negative control ----
			{
				const std::string label = "M-5a unattached direct-DLL SDR V210";
				const std::string activeVpvConfig =
					std::string(kDeterministicProfileBase) +
					"saturation: -60\n"
					"downscale_light: gamma\n"
					"[vpv]\npipeline_original_pathway: off\n";

				SetBothEnvA("VP_TEST_ENTRANCE_ONCE", nullptr);
				SetBothEnvA("VP_TEST_ADAPTER", nullptr);
				MatrixRunOptions billOpt;
				billOpt.encoding = VideoFrameEncoding::V210;
				billOpt.film = false;
				billOpt.moving = false;
				billOpt.plainConfig = true;
				billOpt.rendererDll = billDll;
				billOpt.extraConfig = pureBillConfig;
				const MatrixRunResult billRes = ExecuteWithSingleRetry(billOpt);
				CheckBillRunIdentity(billRes, billHash, label, failures);

				SetBothEnvA("VP_TEST_ENTRANCE_ONCE", origOnceEnv.empty() ? nullptr : &origOnceEnv);
				SetBothEnvA("VP_TEST_ADAPTER", nullptr);
				MatrixRunOptions unattachedOpt = billOpt;
				unattachedOpt.rendererDll.clear();
				unattachedOpt.attachVpv = false;
				unattachedOpt.extraConfig = activeVpvConfig;
				const MatrixRunResult unattachedRes = ExecuteWithSingleRetry(unattachedOpt);

				Logger::WriteMessage(("== " + label + ": ours(unattached)=" + unattachedRes.captureHash +
					" (std=" + std::to_string(unattachedRes.stdDev) + "), bill=" + billRes.captureHash +
					" (std=" + std::to_string(billRes.stdDev) + ")\n").c_str());

				VerifyAdapterPair(
					label,
					"ours-unattached", unattachedRes.adapterName, unattachedRes.adapterParsed,
					"bill", billRes.adapterName, billRes.adapterParsed,
					std::string(),
					failures);

				if (unattachedRes.Logged("unified renderer configuration ignored:"))
					failures += label + ": ours(unattached) unified renderer configuration ignored; ";
				if (billRes.Logged("unified renderer configuration ignored:"))
					failures += label + ": bill unified renderer configuration ignored; ";
				if (!unattachedRes.presented || !billRes.presented)
					failures += label + ": renderer failed to present frames; ";
				if (!unattachedRes.Logged("without VP-V extension attach"))
					failures += label + ": unattached DLL did not log Original-pathway attach lock; ";
				if (unattachedRes.captureHash.empty() || billRes.captureHash.empty())
				{
					failures += label + ": capture hash missing; ";
				}
				else
				{
					if (unattachedRes.stdDev <= kMinTenBitContrastStdDev || billRes.stdDev <= kMinTenBitContrastStdDev)
						failures += label + ": degenerate uniform capture; ";
					++identityCases;
					if (unattachedRes.captureHash == billRes.captureHash)
						++identical;
					if (unattachedRes.captureHash != billRes.captureHash)
						failures += label + ": unattached direct-DLL output differs from Bill (" +
							unattachedRes.captureHash + " vs " + billRes.captureHash + "); ";
				}

				// Negative control: exact same active vpv.cfg with attachVpv=true must diverge from Bill/unattached.
				SetBothEnvA("VP_TEST_ENTRANCE_ONCE", nullptr);
				SetBothEnvA("VP_TEST_ADAPTER", nullptr);
				MatrixRunOptions attachedOpt = unattachedOpt;
				attachedOpt.attachVpv = true;
				const MatrixRunResult attachedRes = ExecuteWithSingleRetry(attachedOpt);
				Logger::WriteMessage(("== " + label + " [NegControl attached]: ours(attached)=" +
					attachedRes.captureHash + " (std=" + std::to_string(attachedRes.stdDev) +
					"), bill=" + billRes.captureHash + "\n").c_str());
				if (attachedRes.Logged("unified renderer configuration ignored:"))
					failures += label + " [NegControl attached]: unified renderer configuration ignored; ";
				if (!attachedRes.presented)
					failures += label + " [NegControl attached]: renderer failed to present frames; ";
				if (attachedRes.Logged("without VP-V extension attach"))
					failures += label + " [NegControl attached]: unexpectedly stayed in unattached lock; ";
				if (attachedRes.captureHash.empty())
					failures += label + " [NegControl attached]: capture hash missing; ";
				else if (attachedRes.stdDev <= kMinTenBitContrastStdDev)
					failures += label + " [NegControl attached]: degenerate uniform capture; ";
				else if (!billRes.captureHash.empty() && attachedRes.captureHash == billRes.captureHash)
					failures += label + " [NegControl attached]: attached VP-V active config unexpectedly matched Bill; ";
			}

			// ---- M-5(b): Upscale + NLS (960x540 -> 1920x1080) + upscaler & NLS-off negative controls ----
			{
				const std::string label = "M-5b upscale+NLS 960x540->1920x1080 SDR V210";
				const std::string nlsSourceFile = ResolveNlsSourceFile(billDll);
				const StagedExeNlsShaderGuard stagedNls(nlsSourceFile);

				const std::string nlsAndViewport =
					"[vprenderer.viewport]\n"
					"screen_aspect: 2.35:1\n"
					"[shader.nls]\n"
					"label: Off\n"
					"[shader.nls.standard]\n"
					"shader_type: nls\n"
					"label: Nonlinear Stretch\n"
					"stage: pre_resize\n"
					"order: 10\n"
					"glsl_file: NLS.glsl\n"
					"quality: high\n"
					"geometry: classic\n"
					"strength: 1.0\n"
					"curve: 2.0\n"
					"tolerance_percent: 5\n"
					"max_stretch_ratio: 1.4\n"
					"aspect_direction: narrower_only\n"
					"vprenderer_max_crop_percent: 0\n"
					"vprenderer_crop_preference: preserve_image\n";
				const std::string upscaleBillConfig =
					"[vprenderer.Default]\n"
					"quality: high\n"
					"dithering: off\n"
					"deband: off\n"
					"upscaler: ewa_lanczossharp\n"
					"chroma_upscaler: ewa_lanczos\n" +
					nlsAndViewport;
				const std::string upscaleOursConfig =
					upscaleBillConfig + "[vpv]\npipeline_original_pathway: on\n";

				SetBothEnvA("VP_TEST_SHADER_DIR", nullptr);
				SetBothEnvA("VP_TEST_ENTRANCE_ONCE", nullptr);
				SetBothEnvA("VP_TEST_ADAPTER", nullptr);
				MatrixRunOptions billOpt;
				billOpt.encoding = VideoFrameEncoding::V210;
				billOpt.film = false;
				billOpt.moving = false;
				billOpt.sourceWidth = 960;
				billOpt.sourceHeight = 540;
				billOpt.windowWidth = 1920;
				billOpt.windowHeight = 1080;
				billOpt.plainConfig = true;
				billOpt.rendererDll = billDll;
				billOpt.extraConfig = upscaleBillConfig;
				billOpt.shaderProfiles = { "nls.standard" };
				const MatrixRunResult billRes = ExecuteWithSingleRetry(billOpt);
				CheckBillRunIdentity(billRes, billHash, label, failures);

				SetBothEnvA("VP_TEST_SHADER_DIR", nullptr);
				SetBothEnvA("VP_TEST_ENTRANCE_ONCE", origOnceEnv.empty() ? nullptr : &origOnceEnv);
				SetBothEnvA("VP_TEST_ADAPTER", nullptr);
				MatrixRunOptions oursOpt = billOpt;
				oursOpt.rendererDll.clear();
				oursOpt.extraConfig = upscaleOursConfig;
				const MatrixRunResult oursRes = ExecuteWithSingleRetry(oursOpt);

				const bool oursNlsHookLoaded = oursRes.Logged("Alpha shaders: loaded mpv GLSL hook");
				const bool billNlsHookLoaded = billRes.Logged("Alpha shaders: loaded mpv GLSL hook");
				Logger::WriteMessage(("== " + label + ": ours(original)=" + oursRes.captureHash +
					" (std=" + std::to_string(oursRes.stdDev) + ", nlsHook=" + (oursNlsHookLoaded ? "yes" : "no") +
					"), bill=" + billRes.captureHash + " (std=" + std::to_string(billRes.stdDev) +
					", nlsHook=" + (billNlsHookLoaded ? "yes" : "no") + ")\n").c_str());

				VerifyAdapterPair(
					label,
					"ours", oursRes.adapterName, oursRes.adapterParsed,
					"bill", billRes.adapterName, billRes.adapterParsed,
					std::string(),
					failures);

				if (oursRes.Logged("unified renderer configuration ignored:"))
					failures += label + ": ours unified renderer configuration ignored; ";
				if (billRes.Logged("unified renderer configuration ignored:"))
					failures += label + ": bill unified renderer configuration ignored; ";
				if (!oursRes.presented || !billRes.presented)
					failures += label + ": renderer failed to present frames; ";
				if (!oursRes.shadersSelected || !billRes.shadersSelected)
					failures += label + ": NLS shader profile selection failed; ";
				if (!(oursNlsHookLoaded && billNlsHookLoaded))
					failures += label + ": fail-closed NLS hook load required on BOTH DLLs (ours=" +
						(oursNlsHookLoaded ? "yes" : "NO") + ", bill=" + (billNlsHookLoaded ? "yes" : "NO") + "); ";
				if (oursRes.captureHash.empty() || billRes.captureHash.empty())
				{
					failures += label + ": capture hash missing; ";
				}
				else
				{
					if (oursRes.stdDev <= kMinTenBitContrastStdDev || billRes.stdDev <= kMinTenBitContrastStdDev)
						failures += label + ": degenerate uniform capture; ";
					++identityCases;
					if (oursRes.captureHash == billRes.captureHash)
						++identical;
					if (oursRes.captureHash != billRes.captureHash)
						failures += label + ": upscale+NLS Original output differs from Bill (" +
							oursRes.captureHash + " vs " + billRes.captureHash + "); ";
				}

				// Negative control 1 (upscaler): switching upscaler to nearest + chroma_upscaler bilinear on
				// the exact same 960x540->1920x1080 stimulus must diverge, proving Bill's upscaler shaped pixels.
				const std::string nearestOursConfig =
					"[vprenderer.Default]\n"
					"quality: high\n"
					"dithering: off\n"
					"deband: off\n"
					"upscaler: nearest\n"
					"chroma_upscaler: bilinear\n" +
					nlsAndViewport +
					"[vpv]\npipeline_original_pathway: on\n";
				MatrixRunOptions nearestOpt = oursOpt;
				nearestOpt.extraConfig = nearestOursConfig;
				const MatrixRunResult nearestRes = ExecuteWithSingleRetry(nearestOpt);
				const bool nearestNlsHookLoaded = nearestRes.Logged("Alpha shaders: loaded mpv GLSL hook");
				Logger::WriteMessage(("== " + label + " [NegControl nearest]: nearest=" +
					nearestRes.captureHash + " (std=" + std::to_string(nearestRes.stdDev) +
					", nlsHook=" + (nearestNlsHookLoaded ? "yes" : "no") +
					"), bill(ewa_lanczossharp)=" + billRes.captureHash + "\n").c_str());
				if (nearestRes.Logged("unified renderer configuration ignored:"))
					failures += label + " [NegControl nearest]: unified renderer configuration ignored; ";
				if (!nearestRes.presented || nearestRes.captureHash.empty())
					failures += label + " [NegControl nearest]: capture missing; ";
				else if (nearestRes.stdDev <= kMinTenBitContrastStdDev)
					failures += label + " [NegControl nearest]: degenerate uniform capture; ";
				else if (!billRes.captureHash.empty() && nearestRes.captureHash == billRes.captureHash)
					failures += label + " [NegControl nearest]: nearest upscaler unexpectedly matched ewa_lanczossharp; ";
				if (!nearestNlsHookLoaded)
					failures += label + " [NegControl nearest]: failed to load NLS.glsl mpv GLSL hook; ";

				// Negative control 2 (NLS-off): exact same ewa_lanczossharp + ewa_lanczos + 960x540->1920x1080
				// config with shaderProfiles empty must NOT load the NLS hook and MUST diverge from billRes,
				// proving NLS actually warped pixels rather than falling back to SAFE_FIT.
				MatrixRunOptions nlsOffOpt = oursOpt;
				nlsOffOpt.shaderProfiles.clear();
				const MatrixRunResult nlsOffRes = ExecuteWithSingleRetry(nlsOffOpt);
				const bool nlsOffHookLoaded = nlsOffRes.Logged("Alpha shaders: loaded mpv GLSL hook");
				SetBothEnvA("VP_TEST_SHADER_DIR", nullptr);
				Logger::WriteMessage(("== " + label + " [NegControl NLS-off]: nlsOff=" +
					nlsOffRes.captureHash + " (std=" + std::to_string(nlsOffRes.stdDev) +
					", nlsHook=" + (nlsOffHookLoaded ? "yes" : "no") +
					"), bill(NLS-on)=" + billRes.captureHash + "\n").c_str());
				if (nlsOffRes.Logged("unified renderer configuration ignored:"))
					failures += label + " [NegControl NLS-off]: unified renderer configuration ignored; ";
				if (!nlsOffRes.presented || nlsOffRes.captureHash.empty())
					failures += label + " [NegControl NLS-off]: capture missing; ";
				else if (nlsOffRes.stdDev <= kMinTenBitContrastStdDev)
					failures += label + " [NegControl NLS-off]: degenerate uniform capture; ";
				if (nlsOffHookLoaded)
					failures += label + " [NegControl NLS-off]: unexpectedly loaded NLS mpv GLSL hook with shaderProfiles empty; ";
				if (!billRes.captureHash.empty() && !nlsOffRes.captureHash.empty() &&
					nlsOffRes.captureHash == billRes.captureHash)
					failures += label + " [NegControl NLS-off]: NLS-off output unexpectedly matched NLS-on (NLS did not warp pixels); ";
			}

			// ---- M-5(e): DV invalid-packet / SDR-fallback + valid-DV negative control ----
			{
				const std::string label = "M-5e DV BGRA_8BIT invalid-packet SDR-fallback";
				const std::vector<BYTE> corruptedDvBgra =
					BuildCorruptedDvTunnelFrame(VideoFrameEncoding::BGRA_8BIT, kMatrixWidth, kMatrixHeight);
				const std::vector<BYTE> validDvBgra =
					BuildDvTunnelFrame(VideoFrameEncoding::BGRA_8BIT, kMatrixWidth, kMatrixHeight);

				SetBothEnvA("VP_TEST_ENTRANCE_ONCE", nullptr);
				SetBothEnvA("VP_TEST_ADAPTER", nullptr);
				MatrixRunOptions billOpt;
				billOpt.encoding = VideoFrameEncoding::BGRA_8BIT;
				billOpt.film = true;
				billOpt.moving = false;
				billOpt.dolbyVision = true;
				billOpt.plainConfig = true;
				billOpt.rendererDll = billDll;
				billOpt.extraConfig = pureBillConfig;
				const MatrixRunResult billRes = ExecuteWithSingleRetry(billOpt, &corruptedDvBgra);
				CheckBillRunIdentity(billRes, billHash, label, failures);

				SetBothEnvA("VP_TEST_ENTRANCE_ONCE", origOnceEnv.empty() ? nullptr : &origOnceEnv);
				SetBothEnvA("VP_TEST_ADAPTER", nullptr);
				MatrixRunOptions oursOpt = billOpt;
				oursOpt.rendererDll.clear();
				oursOpt.extraConfig = oursOriginalConfig;
				const MatrixRunResult oursRes = ExecuteWithSingleRetry(oursOpt, &corruptedDvBgra);

				Logger::WriteMessage(("== " + label + ": ours(original)=" + oursRes.captureHash +
					" (std=" + std::to_string(oursRes.stdDev) + "), bill=" + billRes.captureHash +
					" (std=" + std::to_string(billRes.stdDev) + ")\n").c_str());

				VerifyAdapterPair(
					label,
					"ours", oursRes.adapterName, oursRes.adapterParsed,
					"bill", billRes.adapterName, billRes.adapterParsed,
					std::string(),
					failures);

				if (oursRes.Logged("unified renderer configuration ignored:"))
					failures += label + ": ours unified renderer configuration ignored; ";
				if (billRes.Logged("unified renderer configuration ignored:"))
					failures += label + ": bill unified renderer configuration ignored; ";
				if (!oursRes.presented || !billRes.presented)
					failures += label + ": renderer failed to present frames; ";
				if (oursRes.Logged("Dolby Vision RGB tunnel: CRC-validated"))
					failures += label + ": ours unexpectedly CRC-validated corrupted DV packet; ";
				if (billRes.Logged("Dolby Vision RGB tunnel: CRC-validated"))
					failures += label + ": bill unexpectedly CRC-validated corrupted DV packet; ";
				if (!oursRes.Logged("allowing SDR RGB8 when alignment is known"))
					failures += label + ": ours did not log Bill DV SDR-fallback transition; ";
				if (!billRes.Logged("allowing SDR RGB8 when alignment is known"))
					failures += label + ": bill did not log Bill DV SDR-fallback transition; ";
				if (oursRes.captureHash.empty() || billRes.captureHash.empty())
				{
					failures += label + ": capture hash missing; ";
				}
				else
				{
					if (oursRes.stdDev <= kMinTenBitContrastStdDev || billRes.stdDev <= kMinTenBitContrastStdDev)
						failures += label + ": degenerate uniform capture (fallback should render RGB8 pixels, not black); ";
					++identityCases;
					if (oursRes.captureHash == billRes.captureHash)
						++identical;
					if (oursRes.captureHash != billRes.captureHash)
						failures += label + ": DV SDR-fallback Original output differs from Bill (" +
							oursRes.captureHash + " vs " + billRes.captureHash + "); ";
				}

				// Negative control: uncorrupted DV tunnel frame on the exact same config must lock DV
				// (CRC-validated) and produce a distinct capture hash from the SDR-fallback output.
				const MatrixRunResult validDvRes = ExecuteWithSingleRetry(oursOpt, &validDvBgra);
				Logger::WriteMessage(("== " + label + " [NegControl valid DV]: validDv=" +
					validDvRes.captureHash + " (std=" + std::to_string(validDvRes.stdDev) +
					"), fallback=" + billRes.captureHash + "\n").c_str());
				if (validDvRes.Logged("unified renderer configuration ignored:"))
					failures += label + " [NegControl valid DV]: unified renderer configuration ignored; ";
				if (!validDvRes.presented)
					failures += label + " [NegControl valid DV]: renderer failed to present frames; ";
				if (!validDvRes.Logged("Dolby Vision RGB tunnel: CRC-validated"))
					failures += label + " [NegControl valid DV]: valid DV tunnel failed to lock (CRC-validated missing); ";
				if (validDvRes.captureHash.empty() || validDvRes.stdDev <= kMinTenBitContrastStdDev)
					failures += label + " [NegControl valid DV]: valid DV capture missing or degenerate; ";
				else if (!billRes.captureHash.empty() && validDvRes.captureHash == billRes.captureHash)
					failures += label + " [NegControl valid DV]: locked DV hash unexpectedly matched SDR-fallback hash; ";
			}

			// ---- SW-HARNESS item 8 (audit S10 N6): Bill's shipped shaders\ with a non-NLS shader profile ----
			// tools/run_original_pathway_matrix.ps1 used to delete the transient shaders\ beside the test host, so no case
			// ran with the shader folder Bill ships. It now stages Bill's shaders\ from <BillCommit> (blob-verified, fail
			// closed) and names it in VP_TEST_BILL_SHADERS_STAGED; every case of this run sees it. This case selects Bill's
			// own non-NLS profile (VideoProcessor.cfg @246353416 [shader.standard.adaptive_sharpen], hlsl_file "Adaptive
			// sharpen.hlsl", copied verbatim): ours (Original) must handle it exactly as Bill does: the same pixels and the
			// same "Alpha shaders:" outcome for the selector (both logs must show one, so the selection was processed, not
			// ignored). The runner requires "MATRIX-BILL-SHADERS ... staged=1 ... identical=1".
			{
				const std::string label = "M-5f Bill shaders\\ + non-NLS profile SDR V210";
				const std::string profile = "standard.adaptive_sharpen";
				const char* const profileFile = "Adaptive sharpen.hlsl";
				const std::string staged = MatrixEnvText("VP_TEST_BILL_SHADERS_STAGED");
				bool stagedOk = false;
				bool caseIdentical = false;
				if (staged.empty())
				{
					// Outside the runner: reported; under VP_TEST_REQUIRE_ALL=1 (the runner sets it) a failure.
					Logger::WriteMessage(("== " + label + ": VP_TEST_BILL_SHADERS_STAGED is not set; not compared\n").c_str());
					if (MatrixEnvText("VP_TEST_REQUIRE_ALL") == "1")
						failures += label + ": VP_TEST_BILL_SHADERS_STAGED is not set (the matrix runner stages Bill's shaders\\); ";
				}
				else
				{
					// The renderer DLLs read shaders\ beside the test host (GetModuleFileNameW(nullptr)): the staged
					// folder must be that one, and it must hold the file the profile names.
					std::vector<char> exeBuf(32768, '\0');
					const DWORD exeLen = GetModuleFileNameA(nullptr, exeBuf.data(), static_cast<DWORD>(exeBuf.size()));
					const std::string exePath(exeBuf.data(), exeLen < exeBuf.size() ? exeLen : 0);
					const size_t exeSlash = exePath.find_last_of("\\/");
					const std::string hostShaders = exeSlash == std::string::npos ? std::string() : exePath.substr(0, exeSlash) + "\\shaders";
					// Both sides as long full paths (the runner's %TEMP% may reach the host as an 8.3 short path).
					auto longPath = [](const std::string& path) {
						std::vector<char> full(32768, '\0');
						const DWORD n = GetFullPathNameA(path.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
						std::string out = (n > 0 && n < full.size()) ? std::string(full.data(), n) : path;
						std::vector<char> lng(32768, '\0');
						const DWORD m = GetLongPathNameA(out.c_str(), lng.data(), static_cast<DWORD>(lng.size()));
						if (m > 0 && m < lng.size())
							out.assign(lng.data(), m);
						while (!out.empty() && (out.back() == '\\' || out.back() == '/'))
							out.pop_back();
						return out;
					};
					stagedOk = !hostShaders.empty() && _stricmp(longPath(hostShaders).c_str(), longPath(staged).c_str()) == 0 &&
						GetFileAttributesA((hostShaders + "\\" + profileFile).c_str()) != INVALID_FILE_ATTRIBUTES;
					if (!stagedOk)
						failures += label + ": staged shaders\\ (" + staged + ") is not the test host's (" + hostShaders +
							") or lacks " + profileFile + "; ";
				}
				if (stagedOk)
				{
					const std::string standardProfile =
						"[shader.standard]\n"
						"type: multi\n"
						"label: Off\n"
						"[shader.standard.adaptive_sharpen]\n"
						"shader_type: custom\n"
						"label: Adaptive Sharpen\n"
						"stage: post_resize\n"
						"order: 10\n"
						"hlsl_file: Adaptive sharpen.hlsl\n";
					SetBothEnvA("VP_TEST_SHADER_DIR", nullptr);
					SetBothEnvA("VP_TEST_ENTRANCE_ONCE", nullptr);
					SetBothEnvA("VP_TEST_ADAPTER", nullptr);
					MatrixRunOptions billOpt;
					billOpt.encoding = VideoFrameEncoding::V210;
					billOpt.film = false;
					billOpt.moving = false;
					billOpt.plainConfig = true;
					billOpt.rendererDll = billDll;
					billOpt.extraConfig = pureBillConfig + standardProfile;
					billOpt.shaderProfiles = { profile };
					const MatrixRunResult billRes = ExecuteWithSingleRetry(billOpt);
					CheckBillRunIdentity(billRes, billHash, label, failures);

					SetBothEnvA("VP_TEST_ENTRANCE_ONCE", origOnceEnv.empty() ? nullptr : &origOnceEnv);
					SetBothEnvA("VP_TEST_ADAPTER", nullptr);
					MatrixRunOptions oursOpt = billOpt;
					oursOpt.rendererDll.clear();
					oursOpt.extraConfig = oursOriginalConfig + standardProfile;
					const MatrixRunResult oursRes = ExecuteWithSingleRetry(oursOpt);

					auto shaderOutcome = [](const MatrixRunResult& r) {
						std::vector<std::string> lines;
						for (const std::string& line : r.log)
						{
							const size_t at = line.find("Alpha shaders:");
							if (at != std::string::npos && line.find("adaptive_sharpen") != std::string::npos)
								lines.push_back(line.substr(at));
						}
						return lines;
					};
					const std::vector<std::string> oursOutcome = shaderOutcome(oursRes);
					const std::vector<std::string> billOutcome = shaderOutcome(billRes);
					Logger::WriteMessage(("== " + label + ": ours(original)=" + oursRes.captureHash + " (std=" +
						std::to_string(oursRes.stdDev) + ", selected=" + (oursRes.shadersSelected ? "1" : "0") + ", outcome lines=" +
						std::to_string(oursOutcome.size()) + "), bill=" + billRes.captureHash + " (std=" + std::to_string(billRes.stdDev) +
						", selected=" + (billRes.shadersSelected ? "1" : "0") + ", outcome lines=" + std::to_string(billOutcome.size()) +
						")\n").c_str());
					for (const std::string& line : billOutcome)
						Logger::WriteMessage(("   bill: " + line + "\n").c_str());

					VerifyAdapterPair(
						label,
						"ours", oursRes.adapterName, oursRes.adapterParsed,
						"bill", billRes.adapterName, billRes.adapterParsed,
						std::string(),
						failures);
					if (oursRes.Logged("unified renderer configuration ignored:") || billRes.Logged("unified renderer configuration ignored:"))
						failures += label + ": unified renderer configuration ignored; ";
					if (!oursRes.presented || !billRes.presented)
						failures += label + ": renderer failed to present frames; ";
					if (billOutcome.empty())
						failures += label + ": Bill logged no Alpha shaders outcome for " + profile + " (selection not processed); ";
					if (oursOutcome != billOutcome)
						failures += label + ": the Alpha shaders outcome for " + profile + " differs from Bill's; ";
					if (oursRes.shadersSelected != billRes.shadersSelected)
						failures += label + ": SelectShaderProfiles answered differently from Bill; ";
					if (oursRes.captureHash.empty() || billRes.captureHash.empty())
					{
						failures += label + ": capture hash missing; ";
					}
					else
					{
						if (oursRes.stdDev <= kMinTenBitContrastStdDev || billRes.stdDev <= kMinTenBitContrastStdDev)
							failures += label + ": degenerate uniform capture; ";
						++identityCases;
						caseIdentical = oursRes.captureHash == billRes.captureHash;
						if (caseIdentical)
							++identical;
						else
							failures += label + ": Original output with Bill's shaders\\ differs from Bill (" +
								oursRes.captureHash + " vs " + billRes.captureHash + "); ";
					}
					caseIdentical = caseIdentical && !billOutcome.empty() && oursOutcome == billOutcome;
				}
				Logger::WriteMessage((std::string("MATRIX-BILL-SHADERS OriginalPathwayExtendedBillIdentity staged=") +
					(stagedOk ? "1" : "0") + " profile=" + profile + " identical=" + (caseIdentical ? "1" : "0") + "\n").c_str());
			}

			WriteMatrixResult("OriginalPathwayExtendedBillIdentity", identityCases, identical);
			if (identityCases == 0)
				failures += "no Original-vs-Bill case was compared; ";
			Assert::IsTrue(failures.empty(), WideOf(failures).c_str());
		}

		// P-BILL-3 (red): Bill identity with smooth motion and display-repeat cadence engaged. kDeterministicProfileBase
		// leaves smooth_motion off and present_every_vsync false, so the matrix above never reaches the temporal
		// renderer's Begin with a mixing setting, its history-reuse cache, or the display-repeat cadence. Two profile
		// variants on two stimuli (23.976 moving, 59.94 static), Bill's DLL vs ours on the Original pathway:
		//   smooth: present_every_vsync true + smooth_motion always (mixing; repeat cadence suppressed by mixing);
		//   repeat: present_every_vsync true, smooth_motion off (display-repeat cadence owns the refreshes).
		// Non-vacuity: both DLLs must log the cadence owner the variant targets (Bill's own log line). Determinism:
		// Bill runs twice per case and must match itself, else the case fails as non-deterministic (never skipped).
		BEGIN_TEST_METHOD_ATTRIBUTE(OriginalPathwayMotionCadenceBillIdentity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OriginalPathwayMotionCadenceBillIdentity)
		{
			const MatrixEnvScope envScope;
			if (!RequireHardwareOrSkip("OriginalPathwayMotionCadenceBillIdentity"))
				return;

			std::string billDll;
			if (!HardwarePrerequisites::BaselineRendererOrSkip(
				"OriginalPathwayMotionCadenceBillIdentity",
				"VP_TEST_BILL_RENDERER_DLL",
				VP_LIBPLACEBO_PLUGIN_API_VERSION,
				billDll))
				return;
			const std::string billHash = RequireBillRendererIdentity("OriginalPathwayMotionCadenceBillIdentity", billDll);
			size_t identityCases = 0;
			size_t identical = 0;
			std::string failures;

			const std::string origOnceEnv = MatrixEnvText("VP_TEST_ENTRANCE_ONCE");
			SetBothEnvA("VP_TEST_ADAPTER", nullptr);

			struct Variant { const char* name; const char* generalKeys; const char* profileKeys; const char* owner; };
			const Variant variants[] = {
				{ "smooth", "present_every_vsync: true\n", "smooth_motion: always\n", "owner=smooth-motion" },
				{ "repeat", "present_every_vsync: true\n", "smooth_motion: off\n", "owner=display-repeat" },
			};
			struct Stimulus { const char* name; bool film; bool moving; };
			const Stimulus stimuli[] = {
				{ "SDR V210 23.976 moving", true, true },
				{ "SDR V210 59.94 static", false, false },
			};

			for (const Variant& v : variants)
			{
				// The general keys come first: plainConfig opens the text with [general].
				const std::string oursConfig = std::string(v.generalKeys) + kDeterministicProfileBase + v.profileKeys +
					"[vpv]\npipeline_original_pathway: on\n";
				const std::string billConfig = StripVpOnlyConfig(oursConfig);
				for (const Stimulus& st : stimuli)
				{
					const std::string label = std::string("motion-cadence ") + v.name + " " + st.name;
					MatrixRunOptions billOpt;
					billOpt.encoding = VideoFrameEncoding::V210;
					billOpt.film = st.film;
					billOpt.moving = st.moving;
					billOpt.plainConfig = true;
					billOpt.rendererDll = billDll;
					billOpt.extraConfig = billConfig;

					SetBothEnvA("VP_TEST_ENTRANCE_ONCE", nullptr);
					SetBothEnvA("VP_TEST_ADAPTER", nullptr);
					const MatrixRunResult billRes = ExecuteWithSingleRetry(billOpt);
					CheckBillRunIdentity(billRes, billHash, label, failures);
					const MatrixRunResult billAgain = ExecuteWithSingleRetry(billOpt);
					CheckBillRunIdentity(billAgain, billHash, label + " (repeat)", failures);

					SetBothEnvA("VP_TEST_ENTRANCE_ONCE", origOnceEnv.empty() ? nullptr : &origOnceEnv);
					SetBothEnvA("VP_TEST_ADAPTER", nullptr);
					MatrixRunOptions oursOpt = billOpt;
					oursOpt.rendererDll.clear();
					oursOpt.extraConfig = oursConfig;
					const MatrixRunResult oursRes = ExecuteWithSingleRetry(oursOpt);

					Logger::WriteMessage(("== " + label + ": ours(original)=" + oursRes.captureHash +
						" (std=" + std::to_string(oursRes.stdDev) + "), bill=" + billRes.captureHash +
						", billAgain=" + billAgain.captureHash + "\n").c_str());
					VerifyAdapterPair(
						label,
						"ours", oursRes.adapterName, oursRes.adapterParsed,
						"bill", billRes.adapterName, billRes.adapterParsed,
						std::string(),
						failures);
					for (const MatrixRunResult* run : { &oursRes, &billRes, &billAgain })
					{
						const std::string who = run == &oursRes ? "ours" : run == &billRes ? "bill" : "bill repeat";
						if (run->Logged("unified renderer configuration ignored:"))
							failures += label + ": " + who + " unified renderer configuration ignored; ";
						if (!run->presented)
							failures += label + ": " + who + " failed to present frames; ";
						if (!run->Logged(v.owner))
							failures += label + ": " + who + " never logged " + v.owner + " (variant not engaged); ";
					}
					if (oursRes.captureHash.empty() || billRes.captureHash.empty() || billAgain.captureHash.empty())
					{
						failures += label + ": capture hash missing; ";
						continue;
					}
					if (oursRes.stdDev <= kMinTenBitContrastStdDev || billRes.stdDev <= kMinTenBitContrastStdDev)
						failures += label + ": degenerate uniform capture; ";
					if (billRes.captureHash != billAgain.captureHash)
					{
						failures += label + ": Bill does not reproduce itself (" + billRes.captureHash + " vs " +
							billAgain.captureHash + "): stimulus not deterministic, identity not judged; ";
						continue;
					}
					++identityCases;
					if (oursRes.captureHash == billRes.captureHash)
						++identical;
					else
						failures += label + ": Original pathway output differs (" + oursRes.captureHash + " vs " +
							billRes.captureHash + "); ";
				}
			}

			WriteMatrixResult("OriginalPathwayMotionCadenceBillIdentity", identityCases, identical);
			if (identityCases == 0)
				failures += "no Original-vs-Bill case was compared; ";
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

			// TD-41: Verify baseline DLL is canonically distinct from the current VP-V DLL and carries its own shaders.
			const std::string currentDll = SettingsTestSupport::ResolveBesideOrParent(MatrixHere(), "vprenderer\\VideoProcessorVPRenderer.dll");
			Assert::AreNotEqual(CanonicalPathLowerW(baselineDll), CanonicalPathLowerW(currentDll),
				L"TD-41: VP_TEST_BASELINE_RENDERER_DLL resolves to the same canonical file as the current VP-V DLL");
			const std::string baseShaderRoot = ResolveShaderDirForDll(baselineDll, false);
			Assert::IsFalse(baseShaderRoot.empty(),
				(L"TD-41: baseline DLL lacks sibling shaders\\SDR tone shape.glsl and shaders\\DV trims.glsl: " + WideOf(baselineDll)).c_str());

			std::string failures;
			auto AssertNoConfigErrorLines = [&](const MatrixRunResult& res, const std::string& who) {
				for (const std::string& line : res.log)
				{
					if (line.find("unified renderer configuration ignored") != std::string::npos ||
						line.find("unified renderer profile selection failed") != std::string::npos ||
						line.find("configuration warning") != std::string::npos ||
						line.find("configuration rejected") != std::string::npos)
					{
						failures += who + ": config error line (" + line + "); ";
						break;
					}
				}
			};
			auto AssertNoUnexpectedShaderFallbacks = [&](const MatrixRunResult& res, const std::string& who) {
				for (const std::string& line : res.log)
				{
					if (line.find("did not load") != std::string::npos ||
						line.find("failed to compile") != std::string::npos ||
						line.find("Fallbacks engaged: Colour appearance") != std::string::npos ||
						line.find("Fallbacks engaged: Dolby Vision trims") != std::string::npos ||
						line.find("Fallbacks engaged: DV tone mapping") != std::string::npos)
					{
						failures += who + ": unexpected shader fallback (" + line + "); ";
						break;
					}
				}
			};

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

			size_t identityCases = 0;
			size_t identical = 0;
			std::string firstBaselineHash;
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

					const std::string oursShaderRoot = ResolveShaderDirForDll(std::string(), true);
					SetBothEnvA("VP_TEST_SHADER_DIR", oursShaderRoot.empty() ? nullptr : &oursShaderRoot);
					opt.rendererDll.clear();
					const MatrixRunResult afterRes = ExecuteWithSingleRetry(opt, dvFrame);

					SetBothEnvA("VP_TEST_SHADER_DIR", &baseShaderRoot);
					opt.rendererDll = baselineDll;
					const MatrixRunResult beforeRes = ExecuteWithSingleRetry(opt, dvFrame);
					SetBothEnvA("VP_TEST_SHADER_DIR", nullptr);

					AssertNoConfigErrorLines(afterRes, label + " [after]");
					AssertNoConfigErrorLines(beforeRes, label + " [before]");
					AssertNoUnexpectedShaderFallbacks(afterRes, label + " [after]");
					AssertNoUnexpectedShaderFallbacks(beforeRes, label + " [before]");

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
						if (firstBaselineHash.empty())
							firstBaselineHash = beforeRes.captureHash;
						++identityCases;
						if (afterRes.captureHash == beforeRes.captureHash)
							++identical;
						if (afterRes.captureHash != beforeRes.captureHash)
							failures += label + ": output differs from pre-regraft baseline (" +
								afterRes.captureHash + " vs " + beforeRes.captureHash + "); ";
					}
				}
			}

			// TD-41 same-input negative control: re-run case 0 on currentDll with VP-V active (deband_vp + contrast shift)
			// and assert pixel/SHA-256 divergence against the baseline DLL capture.
			if (!Step0MatrixCases().empty() && !firstBaselineHash.empty())
			{
				const MatrixCase& c0 = Step0MatrixCases().front();
				MatrixRunOptions negOpt;
				negOpt.encoding = c0.encoding;
				negOpt.film = c0.film;
				negOpt.moving = c0.moving;
				negOpt.pqSourceNits = c0.pqSourceNits;
				negOpt.dolbyVision = c0.dolbyVision;
				negOpt.applySnapshot = c0.applySnapshot;
				negOpt.plainConfig = false;
				negOpt.capturePath = "standard";
				negOpt.attachVpv = true;
				negOpt.extraConfig = std::string(kDeterministicProfileBase) +
					"[vprenderer.Default]\ndeband_vp: on\ncontrast: 1.35\n";
				const std::string oursShaderRoot = ResolveShaderDirForDll(std::string(), true);
				SetBothEnvA("VP_TEST_SHADER_DIR", oursShaderRoot.empty() ? nullptr : &oursShaderRoot);
				const MatrixRunResult negRes = ExecuteWithSingleRetry(negOpt, dvFrameFor(c0));
				SetBothEnvA("VP_TEST_SHADER_DIR", nullptr);
				if (!negRes.presented || negRes.captureHash.empty())
					failures += "TD-41 negative control: VP-V active run failed to capture; ";
				else if (negRes.captureHash == firstBaselineHash)
					failures += "TD-41 negative control: VP-V active (deband_vp=on, contrast=1.35) unexpectedly matched baseline hash " + firstBaselineHash + "; ";
			}

			WriteMatrixResult("BaselineMatrixIdentityVsPreRegraft", identityCases, identical);
			if (identityCases == 0)
				failures += "no after-vs-baseline case was compared; ";
			Assert::IsTrue(failures.empty(), WideOf(failures).c_str());
		}

		// F9 (Owner 2026-12-24): Prove VP-V pathway substitutes Bill's restored NLS.glsl / NLSPlus.glsl
		// with vp_NLS.glsl / vp_NLSPlus.glsl (carrying the radius_pow guard), while Original pathway
		// leaves Bill's unmodified shaders untouched (no radius_pow patch in Bill's files).
		// Note: inherits class-level GpuHardware category from tools/test-categories.json for OriginalPathwayMatrixTests.
		TEST_METHOD(F9_NlsShaderRoutingAndBillRestore)
		{
			Assert::IsTrue(Vpv::RendererHost::IsNlsHook("NLS.glsl"));
			Assert::IsTrue(Vpv::RendererHost::IsNlsHook("NLSPlus.glsl"));
			Assert::IsFalse(Vpv::RendererHost::IsNlsHook("Adaptive sharpen.hlsl"));
			Assert::AreEqual(std::string("vp_NLS.glsl"),
				Vpv::RendererHost::VpNlsSubstituteFilename("NLS.glsl"));
			Assert::AreEqual(std::string("vp_NLSPlus.glsl"),
				Vpv::RendererHost::VpNlsSubstituteFilename("NLSPlus.glsl"));
			Assert::AreEqual(std::string("vp_NLS.glsl"),
				Vpv::RendererHost::VpNlsSubstituteFilename("nls.glsl"));
			Assert::AreEqual(std::string("sub\\vp_NLS.glsl"),
				Vpv::RendererHost::VpNlsSubstituteFilename("sub\\NLS.glsl"));
			Assert::AreEqual(std::string("shaders/vp_NLSPlus.glsl"),
				Vpv::RendererHost::VpNlsSubstituteFilename("shaders/NLSPlus.glsl"));
			// Negative control: non-NLS shaders must never be substituted.
			Assert::AreEqual(std::string(""),
				Vpv::RendererHost::VpNlsSubstituteFilename("Adaptive sharpen.hlsl"));
			Assert::AreEqual(std::string(""),
				Vpv::RendererHost::VpNlsSubstituteFilename("vp_NLS.glsl"));

			const std::string repoRoot = SettingsTestSupport::RepoRoot();
			auto readText = [](const std::string& path) -> std::string {
				std::ifstream in(path, std::ios::binary);
				Assert::IsTrue(in.is_open(), (L"F9: could not open " + WideOf(path)).c_str());
				return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
			};

			const std::string billNls = readText(repoRoot + "shaders\\NLS.glsl");
			const std::string billNlsPlus = readText(repoRoot + "shaders\\NLSPlus.glsl");
			const std::string vpNls = readText(repoRoot + "shaders\\vp_NLS.glsl");
			const std::string vpNlsPlus = readText(repoRoot + "shaders\\vp_NLSPlus.glsl");

			const std::string kGuard = "radius_pow = radius > 0.0 ? pow(radius, curve) : 0.0;";
			Assert::IsTrue(vpNls.find(kGuard) != std::string::npos,
				L"F9: shaders/vp_NLS.glsl must carry the radius_pow zero-radius guard");
			Assert::IsTrue(vpNlsPlus.find(kGuard) != std::string::npos,
				L"F9: shaders/vp_NLSPlus.glsl must carry the radius_pow zero-radius guard");

			Assert::IsTrue(billNls.find("radius_pow") == std::string::npos &&
				billNls.find("pow(radius, curve)") != std::string::npos,
				L"F9: Bill's restored shaders/NLS.glsl must not carry VP-V's radius_pow edit");
			Assert::IsTrue(billNlsPlus.find("radius_pow") == std::string::npos &&
				billNlsPlus.find("pow(radius, curve)") != std::string::npos,
				L"F9: Bill's restored shaders/NLSPlus.glsl must not carry VP-V's radius_pow edit");

			// Exercise real VP-V NLS warmup staging and Original restore API on the real shader files.
			auto readRepoShader = [](const std::string& filename, std::string& outSrc,
				std::string& outPath, std::string& outReason) -> bool
			{
				const std::string path = SettingsTestSupport::RepoRoot() + "shaders\\" + filename;
				std::ifstream in(path, std::ios::binary);
				if (!in.is_open())
				{
					outReason = "could not open " + path;
					return false;
				}
				outSrc.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
				outPath = path;
				return true;
			};
			CustomHookChain::TemplateValues templates{};
			templates.outputWidth = 3840;
			templates.outputHeight = 2160;
			templates.sourceWidth = 1920;
			templates.sourceHeight = 1080;
			templates.refreshHz = 60.0;
			templates.sourceFps = 24.0;
			const std::map<std::string, std::string> nlsFixed = {
				{ "strength", "0.85" },
				{ "curve", "2.0" },
				{ "geometry", "0" },
				{ "center_protection", "0.1" },
				{ "axis_balance", "0.5" },
				{ "max_center_zoom", "1.1" },
				{ "horizontal_center_protection", "0.1" },
				{ "vertical_center_protection", "0.1" }
			};
			struct VpNlsStateGuard
			{
				const void* key;
				~VpNlsStateGuard() noexcept { Vpv::RendererHost::ForgetVpNlsHostState(key); }
			};
			for (const char* name : { "NLS.glsl", "NLSPlus.glsl" })
			{
				int hostTag = 0;
				VpNlsStateGuard stateGuard{ &hostTag };
				ConfiguredShaderRule rule{};
				rule.filename = name;
				const std::string origSrc = (std::string(name) == "NLS.glsl") ? billNls : billNlsPlus;
				std::string activeSrc = origSrc;
				Vpv::RendererHost::StageVpNlsShaderSourceForWarmup(
					&hostTag, activeSrc, rule, nlsFixed, templates, readRepoShader);
				Assert::AreNotEqual(origSrc, activeSrc,
					(L"F9: StageVpNlsShaderSourceForWarmup must substitute " + WideOf(name)).c_str());
				Assert::IsTrue(activeSrc.find(kGuard) != std::string::npos,
					(L"F9: staged VP-V shader must carry radius_pow guard for " + WideOf(name)).c_str());
				Assert::IsTrue(activeSrc.find("float strength = clamp(float(0.85), 0.0, 1.0);") != std::string::npos,
					(L"F9: staged VP-V shader must expand fixed strength parameter to 0.85 for " + WideOf(name)).c_str());
				Vpv::RendererHost::RestoreBillNlsShaderSource(&hostTag, activeSrc);
				Assert::AreEqual(origSrc, activeSrc,
					(L"F9: RestoreBillNlsShaderSource must restore Bill's exact source for " + WideOf(name)).c_str());
			}
			// Negative control: non-NLS shader rule leaves source untouched during staging.
			{
				int hostTag = 0;
				VpNlsStateGuard stateGuard{ &hostTag };
				ConfiguredShaderRule nonNlsRule{};
				nonNlsRule.filename = "Adaptive sharpen.hlsl";
				const std::string sentinel = "//!HOOK OUTPUT\n// untouched non-NLS source\n";
				std::string activeSrc = sentinel;
				Vpv::RendererHost::StageVpNlsShaderSourceForWarmup(
					&hostTag, activeSrc, nonNlsRule, nlsFixed, templates, readRepoShader);
				Assert::AreEqual(sentinel, activeSrc,
					L"F9 negative control: non-NLS rule must never modify staged shader source");
			}

			// M10 runtime seam: invoke Vpv::RendererHost::RouteNlsHookForPathway directly (no brace-counting text scan).
			{
				const auto* submittedHook = reinterpret_cast<const struct pl_hook*>(static_cast<uintptr_t>(0x1000u));
				const auto* vpSubstituteHook = reinterpret_cast<const struct pl_hook*>(static_cast<uintptr_t>(0x2000u));

				int origCalls = 0;
				const struct pl_hook* origOut = Vpv::RendererHost::RouteNlsHookForPathway(
					true, submittedHook, [&]() -> const struct pl_hook* {
						++origCalls;
						return vpSubstituteHook;
					});
				Assert::AreEqual(0, origCalls,
					L"M10: Original pathway must NEVER invoke resolveVpNls");
				Assert::IsTrue(origOut == submittedHook,
					L"M10: Original pathway must return submittedNls untouched");

				int vpCalls = 0;
				const struct pl_hook* vpOut = Vpv::RendererHost::RouteNlsHookForPathway(
					false, submittedHook, [&]() -> const struct pl_hook* {
						++vpCalls;
						return vpSubstituteHook;
					});
				Assert::AreEqual(1, vpCalls,
					L"M10: VP-V pathway must invoke resolveVpNls exactly once");
				Assert::IsTrue(vpOut == vpSubstituteHook,
					L"M10: VP-V pathway must return the resolved VP-V NLS substitute hook");

				int nullCalls = 0;
				const struct pl_hook* nullOut = Vpv::RendererHost::RouteNlsHookForPathway(
					false, nullptr, [&]() -> const struct pl_hook* {
						++nullCalls;
						return vpSubstituteHook;
					});
				Assert::AreEqual(0, nullCalls,
					L"M10 negative control: null submittedNls must not invoke resolveVpNls");
				Assert::IsNull(nullOut);
			}

			// F3-01: strip C/C++ comments while skipping string, char, and raw string literals.
			// Note: CoreSegments.inl / LvrHostRenderEntrance.cpp hook-dispatch wiring is not yet exported
			// as a standalone host-level seam, so these live-code checks complement the RouteNlsHookForPathway
			// and StageVpNlsShaderSourceForWarmup runtime assertions above.
			const std::string coreCode = readText(repoRoot + "src\\VP-V\\segments\\CoreSegments.inl");
			auto stripComments = [](const std::string& src) -> std::string {
				std::string out;
				out.reserve(src.size());
				for (size_t i = 0; i < src.size(); ++i)
				{
					const char c = src[i];
					if (c == '/' && i + 1 < src.size() && src[i + 1] == '/')
					{
						while (i < src.size() && src[i] != '\n') ++i;
						if (i < src.size()) out.push_back('\n');
					}
					else if (c == '/' && i + 1 < src.size() && src[i + 1] == '*')
					{
						i += 2;
						while (i + 1 < src.size() && !(src[i] == '*' && src[i + 1] == '/')) ++i;
						++i;
						out.push_back(' ');
					}
					else if (c == 'R' && i + 1 < src.size() && src[i + 1] == '"' &&
						(i == 0 || !((src[i - 1] >= 'a' && src[i - 1] <= 'z') ||
							(src[i - 1] >= 'A' && src[i - 1] <= 'Z') ||
							(src[i - 1] >= '0' && src[i - 1] <= '9') ||
							src[i - 1] == '_')))
					{
						const size_t openParen = src.find('(', i + 2);
						if (openParen != std::string::npos)
						{
							const std::string delim = src.substr(i + 2, openParen - (i + 2));
							const std::string closeSeq = ")" + delim + "\"";
							const size_t closePos = src.find(closeSeq, openParen + 1);
							const size_t endIdx = (closePos != std::string::npos) ? (closePos + closeSeq.size()) : src.size();
							out.append(src, i, endIdx - i);
							i = endIdx - 1;
						}
						else
						{
							out.push_back(c);
						}
					}
					else if (c == '"' || c == '\'')
					{
						auto isHexDigit = [](char ch) -> bool {
							return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
						};
						const bool isDigitSep = (c == '\'') && i > 0 && i + 1 < src.size() &&
							isHexDigit(src[i - 1]) && isHexDigit(src[i + 1]) &&
							!(i >= 2 && src[i - 2] == 'u' && src[i - 1] == '8');
						if (isDigitSep)
						{
							out.push_back(c);
						}
						else
						{
							const char quote = c;
							out.push_back(src[i++]);
							while (i < src.size())
							{
								out.push_back(src[i]);
								if (src[i] == '\\' && i + 1 < src.size())
								{
									out.push_back(src[++i]);
								}
								else if (src[i] == quote)
								{
									break;
								}
								++i;
							}
						}
					}
					else
						out.push_back(c);
				}
				return out;
			};
			const std::string liveCore = stripComments(coreCode);
			Assert::IsTrue(liveCore.find("RouteNlsHookForPathway(") != std::string::npos,
				L"M10/L2: CoreSegments.inl must route NLS hook selection through RouteNlsHookForPathway in live code");

			const std::string entranceCode = stripComments(readText(repoRoot + "src\\VP-V\\host\\LvrHostRenderEntrance.cpp"));
			Assert::IsTrue(entranceCode.find("Vpv::RendererHost::StageVpNlsShaderSourceForWarmup(") != std::string::npos,
				L"F9: LvrHostRenderEntrance.cpp must invoke StageVpNlsShaderSourceForWarmup in live code");
		}

		// F77 (Claude Fix Answers 1 §2 / ADR-0002): Limited-range matrix probe with 10-bit BTB/WTW codes
		// 40 (below limited black 64) and 980 (above limited white 940), alongside legal reference bars
		// (64, 502, 940). Proves:
		//  (1) Original pathway matches Bill byte-for-byte (raw_r10_sha256 + bar medians).
		//  (2) VP-V active pathway (preserve_extended_range on by default) preserves BOTH BTB (< 64)
		//      and WTW (> 940) strictly monotonically across all 5 bars and diverges from Bill's clip.
		//  (3) Negative controls: both a synthetic [64, 940]-clamped baseline and the real switch-OFF
		//      rendered baselines (Bill / Original) fail the BTB/WTW preservation invariant.
		BEGIN_TEST_METHOD_ATTRIBUTE(F77_LimitedRangeBtbWtw40And980Record)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(F77_LimitedRangeBtbWtw40And980Record)
		{
			const MatrixEnvScope envScope;
			if (!RequireHardwareOrSkip("F77_LimitedRangeBtbWtw40And980Record"))
				return;

			std::string billDll;
			if (!HardwarePrerequisites::BaselineRendererOrSkip(
				"F77_LimitedRangeBtbWtw40And980Record",
				"VP_TEST_BILL_RENDERER_DLL",
				VP_LIBPLACEBO_PLUGIN_API_VERSION,
				billDll))
				return;
			const std::string billHash = RequireBillRendererIdentity("F77_LimitedRangeBtbWtw40And980Record", billDll);

			const std::string origOnceEnv = MatrixEnvText("VP_TEST_ENTRANCE_ONCE");
			SetBothEnvA("VP_TEST_ADAPTER", nullptr);

			const std::string f77ProfileBase = std::string(kDeterministicProfileBase) + "output_range: limited\n";
			const std::string oursOrigConfig = f77ProfileBase + "[vpv]\npipeline_original_pathway: on\n";
			const std::string billConfig = StripVpOnlyConfig(oursOrigConfig);
			const std::string vpvActiveConfig = f77ProfileBase + "[vpv]\npipeline_original_pathway: off\n";

			MatrixRunOptions billOpt;
			billOpt.encoding = VideoFrameEncoding::P010;
			billOpt.includeBtbWtw = true;
			billOpt.plainConfig = true;
			billOpt.rendererDll = billDll;
			billOpt.extraConfig = billConfig;

			SetBothEnvA("VP_TEST_ENTRANCE_ONCE", nullptr);
			const MatrixRunResult billRes = ExecuteWithSingleRetry(billOpt);
			std::string failures;
			CheckBillRunIdentity(billRes, billHash, "F77 limited-range BTB/WTW 40/980", failures);

			SetBothEnvA("VP_TEST_ENTRANCE_ONCE", origOnceEnv.empty() ? nullptr : &origOnceEnv);
			MatrixRunOptions origOpt = billOpt;
			origOpt.rendererDll.clear();
			origOpt.extraConfig = oursOrigConfig;
			const MatrixRunResult origRes = ExecuteWithSingleRetry(origOpt);

			MatrixRunOptions vpvOpt = origOpt;
			vpvOpt.extraConfig = vpvActiveConfig;
			const MatrixRunResult vpvRes = ExecuteWithSingleRetry(vpvOpt);

			Assert::IsTrue(billRes.presented && origRes.presented && vpvRes.presented,
				L"F77: all three limited-range BTB/WTW (40/980) runs must present frames");
			Assert::IsFalse(billRes.captureHash.empty() || origRes.captureHash.empty() || vpvRes.captureHash.empty(),
				L"F77: all three limited-range BTB/WTW (40/980) runs must capture raw_r10_sha256");

			VerifyAdapterPair(
				"F77 limited-range BTB/WTW 40/980",
				"ours-original", origRes.adapterName, origRes.adapterParsed,
				"bill", billRes.adapterName, billRes.adapterParsed,
				std::string(),
				failures);
			Assert::IsTrue(failures.empty(), WideOf(failures).c_str());

			// 1. Strict Original vs Bill parity.
			Assert::AreEqual(billRes.captureHash, origRes.captureHash,
				L"F77: Original pathway must match Bill bit-for-bit on limited-range BTB/WTW (40/980)");

			// Sample interior median R, G, B 10-bit codes across each of the 5 vertical bars (central 50%
			// horizontally and vertically so downscale filter taps near bar boundaries do not contaminate).
			using BarMedians = std::array<std::array<int, 3>, 5>;
			auto sampleBarMedians = [](const std::string& metadataPath, const wchar_t* label) -> BarMedians {
				int cw = 0, ch = 0;
				const std::vector<int> codes = LoadCaptureCodesExact(metadataPath, cw, ch);
				Assert::IsTrue(cw >= 20 && ch >= 4 && codes.size() >= static_cast<size_t>(cw) * ch * 3u,
					(std::wstring(L"F77: failed to decode capture PNG for ") + label).c_str());
				BarMedians out{};
				const int y0 = ch / 4;
				const int y1 = (std::max)(y0 + 1, (ch * 3) / 4);
				for (int b = 0; b < 5; ++b)
				{
					const int bx0 = (b * cw) / 5;
					const int bx1 = ((b + 1) * cw) / 5;
					const int bw = bx1 - bx0;
					const int x0 = bx0 + bw / 4;
					const int x1 = (std::max)(x0 + 1, bx1 - bw / 4);
					std::array<std::vector<int>, 3> chVals;
					for (int y = y0; y < y1; ++y)
						for (int x = x0; x < x1; ++x)
						{
							const size_t base = (static_cast<size_t>(y) * cw + x) * 3u;
							for (int c = 0; c < 3; ++c)
								chVals[c].push_back(codes[base + c]);
						}
					for (int c = 0; c < 3; ++c)
					{
						Assert::IsFalse(chVals[c].empty(), L"F77: empty interior bar sample");
						std::sort(chVals[c].begin(), chVals[c].end());
						out[b][c] = chVals[c][chVals[c].size() / 2];
					}
				}
				return out;
			};

			auto preservesBtbAndWtw = [](const BarMedians& bars) -> bool {
				for (int c = 0; c < 3; ++c)
				{
					if (!(bars[0][c] < 64))
						return false;
					if (!(bars[4][c] > 940))
						return false;
					if (!(bars[0][c] < bars[1][c] &&
						bars[1][c] < bars[2][c] &&
						bars[2][c] < bars[3][c] &&
						bars[3][c] < bars[4][c]))
						return false;
				}
				return true;
			};

			auto formatBars = [](const BarMedians& bars) -> std::string {
				std::ostringstream b;
				b << "{";
				for (int i = 0; i < 5; ++i)
				{
					if (i > 0) b << ",";
					b << "(" << bars[i][0] << "," << bars[i][1] << "," << bars[i][2] << ")";
				}
				b << "}";
				return b.str();
			};

			const BarMedians billBars = sampleBarMedians(billRes.captureMetadata, L"bill");
			const BarMedians origBars = sampleBarMedians(origRes.captureMetadata, L"orig");
			const BarMedians vpvBars = sampleBarMedians(vpvRes.captureMetadata, L"vpv");

			std::ostringstream os;
			os << "[F77-LIMITED-BTB-WTW-40-980] codes={40,64,502,940,980}"
			   << " bill=" << billRes.captureHash << " bars=" << formatBars(billBars)
			   << " orig=" << origRes.captureHash << " bars=" << formatBars(origBars)
			   << " vpv=" << vpvRes.captureHash << " bars=" << formatBars(vpvBars) << "\n";
			Logger::WriteMessage(os.str().c_str());

			for (int b = 0; b < 5; ++b)
				for (int c = 0; c < 3; ++c)
					Assert::AreEqual(billBars[b][c], origBars[b][c],
						L"F77: Original bar median must match Bill bar median");

			// 2. VP-V active pathway must preserve both BTB (40 < 64) and WTW (980 > 940)
			//    strictly monotonically without clipping to [64, 940], and anchor legal 64 / 940.
			Assert::IsTrue(preservesBtbAndWtw(vpvBars),
				L"F77: VP-V active limited-range path must preserve BTB (< 64) and WTW (> 940) monotonically across all 5 bars");
			for (int c = 0; c < 3; ++c)
			{
				Assert::IsTrue(std::abs(vpvBars[1][c] - 64) <= 2,
					L"F77: VP-V legal limited black bar (64) must stay within +/-2 LSB");
				Assert::IsTrue(std::abs(vpvBars[3][c] - 940) <= 2,
					L"F77: VP-V legal limited white bar (940) must stay within +/-2 LSB");
			}
			Assert::AreNotEqual(billRes.captureHash, vpvRes.captureHash,
				L"F77: VP-V BTB/WTW-preserving output must differ from Bill's clipped baseline");

			// 3. Negative controls:
			//    (a) Exact same 5-bar input codes clamped to [64, 940] fail the invariant.
			constexpr int kInputBars[5] = { 40, 64, 502, 940, 980 };
			BarMedians clampedRefBars{};
			for (int b = 0; b < 5; ++b)
			{
				const int clipped = (std::max)(64, (std::min)(940, kInputBars[b]));
				clampedRefBars[b] = { clipped, clipped, clipped };
			}
			Assert::IsFalse(preservesBtbAndWtw(clampedRefBars),
				L"F77 negative control: [64, 940]-clamped baseline must fail BTB/WTW preservation invariant");
			//    (b) Real switch-OFF rendered baselines (Bill and Original) fail the invariant.
			Assert::IsFalse(preservesBtbAndWtw(billBars),
				L"F77 negative control: Bill's unpatched limited-range output must fail BTB/WTW preservation (clips 40/980)");
			Assert::IsFalse(preservesBtbAndWtw(origBars),
				L"F77 negative control: Original switch-OFF output must fail BTB/WTW preservation (matches Bill clip)");
		}
	};
}
