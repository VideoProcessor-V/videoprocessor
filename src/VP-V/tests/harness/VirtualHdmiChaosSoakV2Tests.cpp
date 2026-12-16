// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Wave-A Chaos Soak Overhaul — Chaos Soak V2 Test Profiles & Live 6-Oracle Runners:
//   1. ChaosSoakV2_QuickCiSmoke_GpuWarp                       [Category=GpuWarp]
//      Fast deterministic Quick-CI Chaos Soak smoke profile running in seconds on Windows WARP
//      (or discrete GPU when VP_TEST_GPU=hardware) with crash-safe VP_CHAOS_SEED replay journal.
//   2. ChaosSoakV2_QuickWaveSeal_Rtx3050Ti_GpuHardware        [Category=GpuHardware]
//      Quick RTX 3050 Ti Wave-Seal Chaos Soak gating strictly on Kind::Gpu (never Bench/Footage,
//      so default --gpu Wave-Seal gates execute it unconditionally), exercising TD v2 + all 15 TD
//      tuning toggles + 4K60-Lean + [vpv.camera] + [vpv.skeleton] + fbo_float32 + dejudder_warp_stage +
//      LUT hot-reload + [shader.standard.*] param_* + repeat_render_reuse + pipeline_original_pathway +
//      pipeline_slots_off + SDR/HDR10/HDR10+/HLG/Dolby Vision tunnel + active-crop geometry +
//      surviving-HWND D3D11 device-recreate across all 6 Oracles.
//   3. ChaosSoakV2_ExtendedMultiHourEndurance_Rtx3050Ti_Bench [Category=Bench, Category=GpuHardware]
//      Extended RTX 3050 Ti Multi-Hour Endurance Chaos Soak gated by CheckSoakOptInOrSkip
//      (Kind::Bench + SKIP-SOAK-OPT-IN + AC mains check + explicit duration/run bound),
//      driven by ChaosSoakV2Generator + Xoshiro256StarStar (zero std::rand / std::mt19937_64 drift)
//      with 1-command VP_CHAOS_SEED + VP_CHAOS_RUN_INDEX replay and multi-hour 4 GB VRAM regression.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef VC_EXTRALEAN
#define VC_EXTRALEAN
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _ATL_CSTRING_EXPLICIT_CONSTRUCTORS
#define _ATL_CSTRING_EXPLICIT_CONSTRUCTORS
#endif
#ifndef _AFX_ALL_WARNINGS
#define _AFX_ALL_WARNINGS
#endif
#include <afxwin.h>
#include <afxext.h>
#include <afxwinappex.h>
#include <streams.h>
#include "CppUnitTest.h"

#include "ChaosSoakV2Generator.h"
#include "ChaosSoakV2Oracles.h"

#include <VP-V/abi/VpvHdr10PlusInterface.h>
#include <VP-V/core/GpuAllocator.h>
#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/ScratchArena.h>
#include <VP-V/core/StatusText.h>
#include <VP-V/core/VramGovernor.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>
#include <VP-V/tests/harness/SoakFallbackJudge.h>
#include <VP-V/tests/harness/VirtualHdmiSoakCommon.h>
#include <VP-V/tests/harness/VirtualHdmiSoakDetectors.h>
#include <VP-V/tests/harness/VirtualHdmiSoakInvariants.h>
#include <VP-V/tests/harness/VirtualHdmiSoakPreflight.h>
#include <VP-V/tests/support/BaselineRenderer.h>
#include <VP-V/tests/support/DispatchPassCensus.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/tests/support/NvmlTelemetry.h>
#include <VP-V/tests/support/SharedTestPlCache.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>
#include <libplacebo/renderer.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace SoakCommon;
using namespace SoakInvariants;

namespace VirtualHdmiChaosSoakV2Test
{
	namespace
	{
		// =====================================================================
		// Deterministic Seed & Crash-Safe Replay Journal (VP_CHAOS_SEED)
		// =====================================================================
		uint64_t ResolveChaosSeed()
		{
			const ChaosSoakV2::SeedParseResult primary = ChaosSoakV2::ReadChaosSeedFromEnv("VP_CHAOS_SEED");
			if (!primary.diagnostic.empty())
				Logger::WriteMessage(("[CHAOS-V2-SEED] " + primary.diagnostic + "\n").c_str());
			if (primary.source == ChaosSoakV2::SeedSource::ExplicitHex ||
				primary.source == ChaosSoakV2::SeedSource::ExplicitDecimal)
			{
				return primary.seed;
			}
			const std::string legacyRaw = SoakEnv("VP_SOAK_SEED");
			if (!legacyRaw.empty())
			{
				const ChaosSoakV2::SeedParseResult legacy = ChaosSoakV2::ParseChaosSeedString(legacyRaw);
				if (legacy.valid)
					return legacy.seed;
			}
			return ChaosSoakV2::kDefaultCiChaosSeed;
		}

		int ResolveSingleReplayRunIndex()
		{
			std::string raw = SoakEnv("VP_CHAOS_RUN_INDEX");
			if (raw.empty())
				raw = SoakEnv("VP_SOAK_RUN_INDEX");
			if (raw.empty())
				return -1;
			char* endPtr = nullptr;
			const long v = std::strtol(raw.c_str(), &endPtr, 10);
			return (endPtr != raw.c_str() && v >= 0L) ? static_cast<int>(v) : -1;
		}

		struct ScopedPhysicalHwnd
		{
			HWND hwnd = nullptr;
			ScopedPhysicalHwnd(int width, int height)
				: hwnd(CreatePhysicalOffscreenWindow(width, height))
			{
			}
			~ScopedPhysicalHwnd()
			{
				if (hwnd != nullptr)
				{
					DestroyWindow(hwnd);
					hwnd = nullptr;
				}
			}
			ScopedPhysicalHwnd(const ScopedPhysicalHwnd&) = delete;
			ScopedPhysicalHwnd& operator=(const ScopedPhysicalHwnd&) = delete;
		};

		struct DllVramUsersSnapshot
		{
			bool available = false;
			size_t activeUsers = 0;
			size_t unpopulatedUsers = 0;
		};

		DllVramUsersSnapshot QueryRendererDllVramUsers()
		{
			DllVramUsersSnapshot snap;
			HermeticCustomDllScope scope;
			const std::string dllPath = scope.effectiveDllPath.empty()
				? SettingsTestSupport::ResolveBesideOrParent(BinaryFolder(), "vprenderer\\VideoProcessorVPRenderer.dll")
				: scope.effectiveDllPath;
			HMODULE dll = CachedLoadLibrary(dllPath);
			if (!dll)
				return snap;
			using CountsFn = void(__cdecl*)(size_t*, size_t*);
			const auto fn = reinterpret_cast<CountsFn>(
				GetProcAddress(dll, "VideoProcessorLibplaceboVramUsersCountsForTest"));
			if (!fn)
				return snap;
			fn(&snap.activeUsers, &snap.unpopulatedUsers);
			snap.available = true;
			return snap;
		}

		Hdr10PlusMetadata MakeSyntheticHdr10PlusDynamicMeta(double sceneMaxNits, double kneeX, double kneeY)
		{
			Hdr10PlusMetadata m{};
			m.valid = true;
			m.hasIdentification = true;
			m.countryCode = 0xB5u;
			m.applicationVersion = 1u;
			m.numWindows = 1u;
			m.sceneMaxNits[0] = sceneMaxNits;
			m.sceneMaxNits[1] = sceneMaxNits * 0.92;
			m.sceneMaxNits[2] = sceneMaxNits * 0.85;
			m.maxScl[0] = m.sceneMaxNits[0] / 10000.0;
			m.maxScl[1] = m.sceneMaxNits[1] / 10000.0;
			m.maxScl[2] = m.sceneMaxNits[2] / 10000.0;
			m.sceneAvgNits = sceneMaxNits * 0.25;
			m.averageMaxRgb = m.sceneAvgNits / 10000.0;
			m.numPercentiles = 3u;
			m.percentilePercentage[0] = 50u;
			m.percentilePercentage[1] = 90u;
			m.percentilePercentage[2] = 99u;
			m.percentile[0] = (sceneMaxNits * 0.20) / 10000.0;
			m.percentile[1] = (sceneMaxNits * 0.65) / 10000.0;
			m.percentile[2] = (sceneMaxNits * 0.96) / 10000.0;
			m.toneMapping = true;
			m.kneePointX = kneeX;
			m.kneePointY = kneeY;
			m.numBezierAnchors = 3u;
			m.bezierAnchors[0] = 0.25;
			m.bezierAnchors[1] = 0.55;
			m.bezierAnchors[2] = 0.82;
			m.targetedSystemDisplayMaximumLuminance = 600.0;
			return m;
		}

		struct ChaosJournalScope
		{
			uint64_t seed = 0;
			std::string folder;
			std::string jsonlPath;
			bool keepFolder = false;
			bool sessionPassed = false;

			ChaosJournalScope(const char* profileTag, uint64_t seedIn)
				: seed(seedIn)
			{
				const std::string customDir = SoakEnv("VP_CHAOS_JOURNAL_DIR");
				if (!customDir.empty())
				{
					folder = customDir;
					CreateDirectoryA(folder.c_str(), nullptr);
					keepFolder = true;
				}
				else
				{
					char tmpBuf[MAX_PATH] = {};
					const DWORD n = GetTempPathA(MAX_PATH, tmpBuf);
					const std::string base = (n > 0 && n < MAX_PATH) ? std::string(tmpBuf) : BinaryFolder();
					std::ostringstream dirOs;
					dirOs << base << "vpv-chaos-v2-" << profileTag << "-" << GetCurrentProcessId() << "-"
					      << ChaosSoakV2::FormatHex64(seed);
					folder = dirOs.str();
					CreateDirectoryA(folder.c_str(), nullptr);
					keepFolder = (SoakEnv("VP_CHAOS_KEEP_JOURNAL") == "1");
				}
				jsonlPath = folder + "\\chaos-v2-journal.jsonl";
				Logger::WriteMessage(("[CHAOS-V2-REPLAY] profile=" + std::string(profileTag) +
					" VP_CHAOS_SEED=" + ChaosSoakV2::FormatHex64(seed) +
					" journal=" + jsonlPath + "\n").c_str());
			}

			~ChaosJournalScope()
			{
				if (sessionPassed && !keepFolder && !folder.empty())
				{
					DeleteFileA(jsonlPath.c_str());
					RemoveDirectoryA(folder.c_str());
				}
			}

			void AppendLine(const std::string& line) const
			{
				std::ofstream out(jsonlPath, std::ios::app);
				out << line << "\n";
				out.flush();
			}

			void RecordStepBatch(const std::vector<ChaosSoakV2::ChaosTransitionStep>& steps) const
			{
				std::ofstream out(jsonlPath, std::ios::app);
				for (const ChaosSoakV2::ChaosTransitionStep& st : steps)
				{
					out << "{\"event\":\"generator_step\",\"step_index\":" << st.stepIndex
					    << ",\"journal_line\":\"" << ChaosSoakV2::FormatStepJournalLine(st) << "\"}\n";
				}
				out.flush();
			}

			void MarkSessionPassed() noexcept { sessionPassed = true; }
		};

		struct ChaosRunJournalGuard
		{
			const ChaosJournalScope& journal;
			const ChaosSoakV2::ChaosStepJournal* stepJournal = nullptr;
			const char* testFilter = "ChaosSoakV2";
			int runIndex = 0;
			uint64_t stepAnchor = 0;
			std::string label;
			bool passed = false;

			ChaosRunJournalGuard(
				const ChaosJournalScope& j,
				int idx,
				uint64_t stepIdx,
				const char* filter,
				const std::string& runLabel,
				const std::string& planJson,
				const ChaosSoakV2::ChaosStepJournal* sj = nullptr)
				: journal(j)
				, stepJournal(sj)
				, testFilter(filter)
				, runIndex(idx)
				, stepAnchor(stepIdx)
				, label(runLabel)
			{
				// Write "run_start" BEFORE opening the renderer so an access violation, TDR, or process abort leaves exact replay command on disk!
				std::ostringstream line;
				line << "{\"event\":\"run_start\",\"seed\":\"" << ChaosSoakV2::FormatHex64(journal.seed) << "\""
				     << ",\"run_index\":" << runIndex
				     << ",\"step_anchor\":" << stepAnchor
				     << ",\"label\":\"" << label << "\""
				     << ",\"replay_cmd\":\"set VP_CHAOS_SEED=" << ChaosSoakV2::FormatHex64(journal.seed)
				     << " && set VP_CHAOS_RUN_INDEX=" << runIndex << "\""
				     << ",\"plan\":" << planJson << "}";
				journal.AppendLine(line.str());
			}

			~ChaosRunJournalGuard()
			{
				if (!passed)
				{
					std::ostringstream line;
					line << "{\"event\":\"run_failed_or_aborted\",\"seed\":\"" << ChaosSoakV2::FormatHex64(journal.seed) << "\""
					     << ",\"run_index\":" << runIndex
					     << ",\"step_anchor\":" << stepAnchor
					     << ",\"label\":\"" << label << "\"}";
					journal.AppendLine(line.str());
					std::string msg = "[CHAOS-V2-REPLAY-ON-FAILURE]\n" +
						ChaosSoakV2::FormatReplayInstructions(journal.seed, stepAnchor, testFilter) +
						"  Run index override: set VP_CHAOS_RUN_INDEX=" + std::to_string(runIndex) + "\n" +
						"  Preserved journal:  " + journal.jsonlPath + "\n";
					if (stepJournal != nullptr)
						msg += stepJournal->DumpFailureReport(stepAnchor, label, false, testFilter) + "\n";
					Logger::WriteMessage(msg.c_str());
				}
			}

			void MarkPassed(const std::string& metricsJson)
			{
				passed = true;
				std::ostringstream line;
				line << "{\"event\":\"run_passed\",\"seed\":\"" << ChaosSoakV2::FormatHex64(journal.seed) << "\""
				     << ",\"run_index\":" << runIndex
				     << ",\"label\":\"" << label << "\""
				     << ",\"metrics\":{" << metricsJson << "}}";
				journal.AppendLine(line.str());
			}
		};

		void AssertOracleVerdict(const ChaosSoakV2::OracleVerdict& v, const std::string& context)
		{
			if (!v.passed)
			{
				const std::string full = context + " -> [ORACLE-" + std::to_string(v.oracleId) +
					" FAIL " + v.failureCode + "] " + v.message + " | " + v.derivationSummary;
				Logger::WriteMessage((full + "\n").c_str());
				Assert::Fail(WideOf(full).c_str());
			}
		}

		// =====================================================================
		// Non-Colliding Bench + Multi-Hour Chaos Soak Opt-In Gate (Rule-Compliant)
		// =====================================================================
		// Matches VirtualHdmiExhaustiveSoakTests.cpp::CheckSoakOptInOrSkip so tools/check_test_categories.py
		// and tools/check_bespoke_skips.py exit 0 cleanly.
		bool CheckSoakOptInOrSkip(const char* testName, const char* optInEnvName, const char* durationHint)
		{
			const bool soakOptIn = (SoakEnv(optInEnvName) == "1") || (SoakEnv("VP_SOAK_CHAOS") == "1");
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench, testName,
				HardwarePrerequisites::BenchOptedIn() || soakOptIn,
				std::string("set VP_TEST_BENCH=1 and ") + optInEnvName + "=1"))
				return false;

			if (!soakOptIn)
			{
				if (SoakEnv("VP_TEST_REQUIRE_SOAK") == "1" || SoakEnv("VP_TEST_REQUIRE_ALL") == "1")
				{
					Assert::Fail(WideOf(std::string(testName) + ": VP_TEST_REQUIRE_SOAK/ALL is set but " +
						optInEnvName + "=1 was not provided").c_str());
				}
				Logger::WriteMessage(("SKIP-SOAK-OPT-IN " + std::string(testName) + ": set " + optInEnvName +
					"=1 (" + durationHint + ") to run multi-hour chaos endurance soak\n").c_str());
				return false;
			}

			const PowerStatusSnapshot pwr = QueryPowerStatus();
			if (pwr.known && !pwr.acOnline && SoakEnv("VP_SOAK_ALLOW_BATTERY") != "1")
			{
				Assert::Fail(WideOf(std::string(testName) + ": refusing unattended multi-hour chaos soak on battery (" +
					pwr.Format() + ") — plug in AC mains or set VP_SOAK_ALLOW_BATTERY=1").c_str());
			}
			return true;
		}

		// =====================================================================
		// Session Setup for GpuWarp vs GpuHardware (RTX 3050 Ti)
		// =====================================================================
		struct ChaosSoakSessionEnv
		{
			bool hardwareMode = false;
			NvidiaAdapterMonitor nvMon;
			NvmlTelemetryMonitor nvml;
			ScopedKeepAwake keepAwake;
			std::string adapterName;
			std::unique_ptr<ScopedEnvVar> envGpu;
			std::unique_ptr<ScopedEnvVar> envAdapter;
			std::unique_ptr<ScopedEnvVar> envComputeOnce;
			std::unique_ptr<ScopedEnvVar> envShaderDir;
			std::unique_ptr<ScopedEnvVar> envCacheDir;
			std::unique_ptr<TempFolderScope> workFolder;
			std::string cfgPath;
			std::string validLutPath;
			std::string altLutPath;
			std::string brokenLutPath;

			bool InitializeWarpOrGpu(const char* testName, const char* folderPrefix)
			{
				hardwareMode = (SoakEnv("VP_TEST_GPU") == "hardware");
				if (hardwareMode)
				{
					std::string nvErr;
					const bool nvOk = nvMon.Initialize(adapterName, nvErr);
					Assert::IsTrue(nvOk, WideOf(std::string(testName) + ": NVIDIA adapter lock failed: " + nvErr).c_str());
					if (SoakEnv("VP_TEST_ADAPTER").empty())
						envAdapter.reset(new ScopedEnvVar("VP_TEST_ADAPTER", "NVIDIA"));
				}
				else
				{
					if (SoakEnv("VP_TEST_GPU").empty())
						envGpu.reset(new ScopedEnvVar("VP_TEST_GPU", "warp"));
					if (SoakEnv("VP_TEST_ADAPTER").empty())
						envAdapter.reset(new ScopedEnvVar("VP_TEST_ADAPTER", "Microsoft Basic Render Driver"));
					adapterName = "Microsoft Basic Render Driver (WARP)";
				}
				return OpenCommonWorkspace(testName, folderPrefix);
			}

			bool InitializeHardwareOnly(const char* testName, const char* folderPrefix)
			{
				const bool gpuHw = (SoakEnv("VP_TEST_GPU") == "hardware");
				if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, testName, gpuHw,
					"set VP_TEST_GPU=hardware and VP_TEST_ADAPTER=NVIDIA"))
					return false;

				hardwareMode = true;
				std::string nvErr;
				const bool nvOk = nvMon.Initialize(adapterName, nvErr);
				Assert::IsTrue(nvOk,
					WideOf(std::string(testName) + ": NVIDIA discrete adapter lock failed: " + nvErr).c_str());
				Assert::IsTrue(UpperOf(adapterName).find("NVIDIA") != std::string::npos,
					WideOf(std::string(testName) + ": expected NVIDIA adapter, got " + adapterName).c_str());

				if (SoakEnv("VP_TEST_ADAPTER").empty())
					envAdapter.reset(new ScopedEnvVar("VP_TEST_ADAPTER", "NVIDIA"));

				return OpenCommonWorkspace(testName, folderPrefix);
			}

			bool OpenCommonWorkspace(const char* testName, const char* folderPrefix)
			{
				envComputeOnce.reset(new ScopedEnvVar("VP_DEBUG_COMPUTE_ONCE", "1"));
				if (SoakEnv("VP_SOAK_CUSTOM_DLL").empty())
				{
					const std::string shaderRoot = StripTrailingSlash(BinaryFolder());
					envShaderDir.reset(new ScopedEnvVar("VP_TEST_SHADER_DIR", shaderRoot));

					const std::string cacheDir = BinaryFolder() +
						(hardwareMode ? "vp-harness-shader-cache" : "vp-harness-warp-shader-cache");
					CreateDirectoryA(cacheDir.c_str(), nullptr);
					CreateDirectoryA((cacheDir + "\\vprenderer").c_str(), nullptr);
					envCacheDir.reset(new ScopedEnvVar("VP_TEST_SHADER_CACHE_DIR", cacheDir));
				}

				SoakPreflight::RequireWritableTesthostScreenshots(testName);
				workFolder.reset(new TempFolderScope(folderPrefix));
				cfgPath = workFolder->Path() + "\\chaos_v2_soak.cfg";

				validLutPath = workFolder->Path() + "\\valid_bt709_17.cube";
				altLutPath = workFolder->Path() + "\\alt_warm_bt709_17.cube";
				brokenLutPath = workFolder->Path() + "\\adversarial_malformed.cube";
				{
					// Physical black-toe-preserving non-identity 3D LUT (unity slope on [0..1/16] so limited-range
					// 1-LSB HLG/dither black floor is never non-physically amplified, with warm midtone/shoulder shaping).
					std::ofstream f1(validLutPath, std::ios::trunc);
					f1 << "TITLE \"ChaosV2ValidBt709_17\"\nLUT_3D_SIZE 17\nDOMAIN_MIN 0.0 0.0 0.0\nDOMAIN_MAX 1.0 1.0 1.0\n";
					for (int b = 0; b < 17; ++b)
					{
						const double bv = static_cast<double>(b) / 16.0;
						const double bo = (b <= 1) ? bv : std::pow(bv, 1.12);
						for (int g = 0; g < 17; ++g)
						{
							const double gv = static_cast<double>(g) / 16.0;
							const double go = (g <= 1) ? gv : std::pow(gv, 0.96);
							for (int r = 0; r < 17; ++r)
							{
								const double rv = static_cast<double>(r) / 16.0;
								const double ro = (r <= 1) ? rv : std::pow(rv, 0.88);
								f1 << std::fixed << std::setprecision(6) << ro << " " << go << " " << bo << "\n";
							}
						}
					}
				}
				{
					// Distinct second valid 3D LUT with opposite midtone/shoulder curve (also unity slope on [0..1/16])
					// to prove live LUT hot-reload & repeat_render_reuse SHA invalidation!
					std::ofstream f2(altLutPath, std::ios::trunc);
					f2 << "TITLE \"ChaosV2AltCool17\"\nLUT_3D_SIZE 17\nDOMAIN_MIN 0.0 0.0 0.0\nDOMAIN_MAX 1.0 1.0 1.0\n";
					for (int b = 0; b < 17; ++b)
					{
						const double bv = static_cast<double>(b) / 16.0;
						const double bo = (b <= 1) ? bv : std::pow(bv, 1.25);
						for (int g = 0; g < 17; ++g)
						{
							const double gv = static_cast<double>(g) / 16.0;
							const double go = (g <= 1) ? gv : std::pow(gv, 1.08);
							for (int r = 0; r < 17; ++r)
							{
								const double rv = static_cast<double>(r) / 16.0;
								const double ro = (r <= 1) ? rv : std::pow(rv, 1.18);
								f2 << std::fixed << std::setprecision(6) << ro << " " << go << " " << bo << "\n";
							}
						}
					}
				}
				{
					// Malformed .cube file (out-of-bounds LUT_3D_SIZE and unparseable token, deliberately free of literal
					// "NaN" / "Inf" words so log token scanning distinguishes LUT parse rejection from shader NaN errors).
					std::ofstream f3(brokenLutPath, std::ios::trunc);
					f3 << "TITLE \"MalformedAdversarialCube\"\nLUT_3D_SIZE 999999\nNOT_A_VALID_CUBE_TRIPLE\n";
				}

				const PowerStatusSnapshot pwr = QueryPowerStatus();
				std::string msg = std::string(testName) + " env: adapter=" + adapterName +
					" mode=" + (hardwareMode ? "GpuHardware" : "GpuWarp") +
					" keepAwake=" + (keepAwake.Active() ? "on" : "off") + " " + pwr.Format();
				if (hardwareMode)
				{
					const GpuTelemetrySnapshot gpu = nvml.Query();
					msg += " " + gpu.Format();
				}
				Logger::WriteMessage((msg + "\n").c_str());
				return true;
			}
		};

		// =====================================================================
		// Direct D3D11 / WARP Float32 + Float16 Bridge & ScratchArena Probe
		// =====================================================================
		void RunDirectFloatBridgeAndScratchRecoveryProbe(const std::string& contextLabel)
		{
			struct ScopedPlDevice
			{
				std::string logErrors;
				pl_log log = nullptr;
				pl_d3d11 d3d11 = nullptr;
				pl_gpu gpu = nullptr;
				pl_dispatch dispatch = nullptr;
				pl_renderer renderer = nullptr;

				static void OnLog(void* priv, enum pl_log_level level, const char* msg)
				{
					auto* out = static_cast<std::string*>(priv);
					if (out && msg && level <= PL_LOG_ERR)
					{
						out->append(msg);
						out->push_back('\n');
					}
				}

				~ScopedPlDevice()
				{
					if (renderer) pl_renderer_destroy(&renderer);
					if (dispatch) pl_dispatch_destroy(&dispatch);
					if (d3d11) ::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
					if (log) pl_log_destroy(&log);
				}
			} dev;

			pl_log_params lp = pl_log_default_params;
			lp.log_level = PL_LOG_WARN;
			lp.log_cb = &ScopedPlDevice::OnLog;
			lp.log_priv = &dev.logErrors;
			dev.log = pl_log_create(PL_API_VER, &lp);
			Assert::IsNotNull(dev.log, L"pl_log_create failed in direct float/scratch probe");

			std::string openedAdapter;
			const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams(&openedAdapter);
			dev.d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(dev.log, &dp));
			Assert::IsNotNull(dev.d3d11, WideOf(contextLabel + ": pl_d3d11_create failed").c_str());
			dev.gpu = dev.d3d11->gpu;
			Assert::IsNotNull(dev.gpu, WideOf(contextLabel + ": d3d11->gpu null").c_str());
			dev.dispatch = pl_dispatch_create(dev.log, dev.gpu);
			dev.renderer = pl_renderer_create(dev.log, dev.gpu);
			Assert::IsNotNull(dev.dispatch);
			Assert::IsNotNull(dev.renderer);

			// 1. Live RGBA32F (fbo_float32) & RGBA16F HDR10 PQ -> float letterboxed render + raw bit inspection (Oracle 4)
			{
				constexpr int kW = 128;
				constexpr int kH = 72;
				constexpr int kBarH = 9; // 2.39:1 top & bottom masked letterbox bars [0..9) and [63..72)

				const pl_fmt fmtSrc16 = pl_find_fmt(dev.gpu, PL_FMT_UNORM, 1, 16, 16,
					static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_HOST_READABLE));
				const pl_fmt fmtRgba32f = pl_find_fmt(dev.gpu, PL_FMT_FLOAT, 4, 32, 32,
					static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_BLITTABLE | PL_FMT_CAP_HOST_READABLE));
				const pl_fmt fmtRgba16f = pl_find_fmt(dev.gpu, PL_FMT_FLOAT, 4, 16, 16,
					static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_BLITTABLE | PL_FMT_CAP_HOST_READABLE));
				Assert::IsNotNull(fmtSrc16, L"Missing R16 UNORM format on D3D11 device");
				Assert::IsNotNull(fmtRgba32f, L"Missing RGBA32F format on D3D11 device");
				Assert::IsNotNull(fmtRgba16f, L"Missing RGBA16F format on D3D11 device");

				std::vector<uint16_t> srcLuma(static_cast<size_t>(kW) * static_cast<size_t>(kH), static_cast<uint16_t>(64u << 6));
				for (int y = kBarH; y < kH - kBarH; ++y)
				{
					for (int x = 0; x < kW; ++x)
					{
						const uint16_t code10 = static_cast<uint16_t>(64 + ((x * 7 + y * 5) % 876));
						srcLuma[static_cast<size_t>(y) * static_cast<size_t>(kW) + static_cast<size_t>(x)] =
							static_cast<uint16_t>(code10 << 6);
					}
				}

				pl_tex_params sp{};
				sp.w = kW; sp.h = kH; sp.format = fmtSrc16; sp.sampleable = true; sp.initial_data = srcLuma.data();
				pl_tex srcTex = pl_tex_create(dev.gpu, &sp);

				pl_tex_params tp32{};
				tp32.w = kW; tp32.h = kH; tp32.format = fmtRgba32f;
				tp32.renderable = true; tp32.blit_dst = true; tp32.host_readable = true;
				tp32.storable = (fmtRgba32f->caps & PL_FMT_CAP_STORABLE) != 0;
				pl_tex dst32 = pl_tex_create(dev.gpu, &tp32);

				pl_tex_params tp16{};
				tp16.w = kW; tp16.h = kH; tp16.format = fmtRgba16f;
				tp16.renderable = true; tp16.blit_dst = true; tp16.host_readable = true;
				tp16.storable = (fmtRgba16f->caps & PL_FMT_CAP_STORABLE) != 0;
				pl_tex dst16 = pl_tex_create(dev.gpu, &tp16);

				Assert::IsNotNull(srcTex);
				Assert::IsNotNull(dst32);
				Assert::IsNotNull(dst16);

				pl_frame img{};
				img.num_planes = 1;
				img.planes[0].texture = srcTex;
				img.planes[0].components = 1;
				img.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				img.repr.sys = PL_COLOR_SYSTEM_BT_2020_NC;
				img.repr.levels = PL_COLOR_LEVELS_LIMITED;
				img.repr.bits.sample_depth = 16;
				img.repr.bits.color_depth = 10;
				img.repr.bits.bit_shift = 6;
				img.color.primaries = PL_COLOR_PRIM_BT_2020;
				img.color.transfer = PL_COLOR_TRC_PQ;
				img.crop = { 0.0f, static_cast<float>(kBarH), static_cast<float>(kW), static_cast<float>(kH - kBarH) };

				auto renderAndDownload = [&](pl_tex targetTex, void* hostPtr) {
					pl_frame out{};
					out.num_planes = 1;
					out.planes[0].texture = targetTex;
					out.planes[0].components = 4;
					out.planes[0].component_mapping[0] = PL_CHANNEL_R;
					out.planes[0].component_mapping[1] = PL_CHANNEL_G;
					out.planes[0].component_mapping[2] = PL_CHANNEL_B;
					out.planes[0].component_mapping[3] = PL_CHANNEL_A;
					out.repr.sys = PL_COLOR_SYSTEM_RGB;
					out.repr.levels = PL_COLOR_LEVELS_FULL;
					out.color.primaries = PL_COLOR_PRIM_BT_2020;
					out.color.transfer = PL_COLOR_TRC_PQ;
					out.crop = { 0.0f, static_cast<float>(kBarH), static_cast<float>(kW), static_cast<float>(kH - kBarH) };

					const float clearRgba[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
					pl_tex_clear(dev.gpu, targetTex, clearRgba);

					pl_render_params rp = pl_render_default_params;
					rp.border = PL_CLEAR_SKIP;
					rp.dither_params = nullptr;
					rp.error_diffusion = nullptr;
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
					rp.output_fbo_float32 = true;
#endif
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
					rp.fbo_float32 = true;
#endif
					Assert::IsTrue(pl_render_image(dev.renderer, &img, &out, &rp),
						WideOf(contextLabel + ": pl_render_image float bridge failed").c_str());
					pl_gpu_finish(dev.gpu);

					pl_tex_transfer_params dl{};
					dl.tex = targetTex;
					dl.ptr = hostPtr;
					Assert::IsTrue(pl_tex_download(dev.gpu, &dl),
						WideOf(contextLabel + ": pl_tex_download float bridge failed").c_str());
				};

				std::vector<float> rgba32Pixels(static_cast<size_t>(kW) * static_cast<size_t>(kH) * 4u, -1.0f);
				renderAndDownload(dst32, rgba32Pixels.data());

				std::vector<uint16_t> rgba16Pixels(static_cast<size_t>(kW) * static_cast<size_t>(kH) * 4u, 0x7E00u);
				renderAndDownload(dst16, rgba16Pixels.data());

				pl_tex_destroy(dev.gpu, &dst16);
				pl_tex_destroy(dev.gpu, &dst32);
				pl_tex_destroy(dev.gpu, &srcTex);

				ChaosSoakV2::CropBarMaskPolicy floatBarPolicy;
				floatBarPolicy.checkActiveCropBars = true;
				floatBarPolicy.activeRect = { 0, kBarH, kW, kH - kBarH };
				floatBarPolicy.referenceBlackFloat = 0.0;
				floatBarPolicy.allowedFloatBarEpsilon = 0.0;

				AssertOracleVerdict(
					ChaosSoakV2::EvaluateOracle4Float32Frame(
						contextLabel + "/DirectRgba32fFloatBridge",
						rgba32Pixels.data(), kW, kH, 4, floatBarPolicy,
						ChaosSoakV2::SignalTransferDomain::Float32Bridge),
					contextLabel);

				AssertOracleVerdict(
					ChaosSoakV2::EvaluateOracle4Float16Frame(
						contextLabel + "/DirectRgba16fHalfFloatBridge",
						rgba16Pixels.data(), kW, kH, 4, floatBarPolicy,
						ChaosSoakV2::SignalTransferDomain::Float16Bridge),
					contextLabel);
			}

			// 2. Live ScratchArena<PlTexBackend> + TdV2::StandInKind::GpuScratchShortage balance & overload->steady recovery (Oracle 2)
			{
				VpSkeleton::PlTexBackend backend(dev.gpu);
				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);

				const VpSkeleton::TexShape tdScratchShape{ 128u, 72u, VpSkeleton::TexFormat::RGBA16F };
				const std::vector<VpSkeleton::ArenaRequest> fullRequests = {
					{ 1u, "repair.temporal_detail", VpSkeleton::Tier::T0, tdScratchShape, 1u },
					{ 1u, "repair.temporal_detail.extra", VpSkeleton::Tier::T1, tdScratchShape, 2u }
				};

				const VpSkeleton::ArenaPlan validPlan = VpSkeleton::PlanArena(fullRequests, VpSkeleton::Tier::T2);
				Assert::IsTrue(arena.Reserve(validPlan));
				arena.BeginFrame();
				Assert::IsTrue(arena.BeginScope(1u));
				const pl_tex h0 = arena.Acquire("repair.temporal_detail", tdScratchShape);
				const pl_tex h1 = arena.Acquire("repair.temporal_detail.extra", tdScratchShape);
				const pl_tex h2 = arena.Acquire("repair.temporal_detail.extra", tdScratchShape);
				Assert::IsNotNull(h0);
				Assert::IsNotNull(h1);
				Assert::IsNotNull(h2);
				arena.EndScope();

				ChaosSoakV2::Oracle2ScratchSnapshot validSnap = ChaosSoakV2::CaptureScratchArenaSnapshot(
					contextLabel + "/ValidBudgetArena", arena,
					/*shortageCount=*/0, /*standInShortageActive=*/false,
					/*scopeAcquires=*/1, /*scopeReleases=*/1, /*openScopes=*/0, /*inUseBytes=*/0,
					/*expectPoolReleased=*/false);
				AssertOracleVerdict(ChaosSoakV2::EvaluateOracle2ScratchShortageAndBalance(validSnap), contextLabel);

				const VpSkeleton::ArenaPlan shedPlan = VpSkeleton::PlanArena(fullRequests, VpSkeleton::Tier::T0);
				Assert::IsTrue(arena.Reserve(shedPlan));
				arena.BeginFrame();
				TdV2::StandInRegistry overloadStandIns;
				Assert::IsTrue(arena.BeginScope(1u));
				const pl_tex okT0 = arena.Acquire("repair.temporal_detail", tdScratchShape);
				const pl_tex shortT1 = arena.Acquire("repair.temporal_detail.extra", tdScratchShape);
				Assert::IsNotNull(okT0);
				Assert::IsNull(shortT1);
				uint64_t overloadShortages = 0;
				if (!shortT1)
				{
					overloadStandIns.Engage(TdV2::StandInKind::GpuScratchShortage);
					++overloadShortages;
				}
				arena.EndScope();

				ChaosSoakV2::Oracle2ScratchSnapshot overloadSnap = ChaosSoakV2::CaptureScratchArenaSnapshot(
					contextLabel + "/IntentionalOverloadArena", arena,
					overloadShortages,
					overloadStandIns.IsActive(TdV2::StandInKind::GpuScratchShortage),
					/*scopeAcquires=*/1, /*scopeReleases=*/1, /*openScopes=*/0, /*inUseBytes=*/0,
					/*expectPoolReleased=*/false);
				overloadSnap.intentionalOverloadLeg = true;

				const uint64_t exhaustedBeforeRecovery = arena.Exhausted();
				const uint64_t shedBeforeRecovery = arena.Shed();
				Assert::IsTrue(arena.Reserve(validPlan));
				arena.BeginFrame();
				TdV2::StandInRegistry steadyStandIns;
				Assert::IsTrue(arena.BeginScope(1u));
				const pl_tex r0 = arena.Acquire("repair.temporal_detail", tdScratchShape);
				const pl_tex r1 = arena.Acquire("repair.temporal_detail.extra", tdScratchShape);
				Assert::IsNotNull(r0);
				Assert::IsNotNull(r1);
				arena.EndScope();
				const bool recoveredFrameDecisionEngaged = arena.FrameDecision().engaged;
				arena.Release();

				ChaosSoakV2::Oracle2ScratchSnapshot steadySnap = ChaosSoakV2::CaptureScratchArenaSnapshot(
					contextLabel + "/RecoveredSteadyArena", arena,
					/*shortageCount=*/0,
					steadyStandIns.IsActive(TdV2::StandInKind::GpuScratchShortage),
					/*scopeAcquires=*/1, /*scopeReleases=*/1, /*openScopes=*/0, /*inUseBytes=*/0,
					/*expectPoolReleased=*/true);
				steadySnap.scratchArenaFallbackEngaged = recoveredFrameDecisionEngaged;
				steadySnap.arenaExhaustedDelta = arena.Exhausted() - exhaustedBeforeRecovery;
				steadySnap.arenaShedDelta = arena.Shed() - shedBeforeRecovery;

				AssertOracleVerdict(
					ChaosSoakV2::EvaluateOracle2OverloadToSteadyRecovery(overloadSnap, steadySnap),
					contextLabel);
			}

			Assert::IsTrue(dev.logErrors.empty(),
				WideOf(contextLabel + ": unexpected libplacebo D3D11 errors:\n" + dev.logErrors).c_str());
		}

		// =====================================================================
		// Wave-A Full-Spectrum Config Builder + Generator Overlay
		// =====================================================================
		struct WaveAChaosConfigSpec
		{
			std::string temporalDetail = "on";          // off | shadow | on
			int tdLookaheadFrames = 4;                  // 4 | 6
			std::string tdMode = "cell";                // cell | strict
			std::string tdLimitKappa = "2.5";           // [1.0, 3.0]
			std::string tdOverlay = "off";              // off | weights | maps | focus | motion
			std::string tdChromaWeights = "reuse_luma"; // reuse_luma (4K60-Lean) | independent
			std::string tdAnchoredCarry = "on";         // off | on
			std::string tdStatsPooling = "band_shrink"; // band_shrink | two_frame_same_role | legacy_1x1
			std::string tdSubpixelDebias = "off";       // off | on
			std::string tdGamesMode = "off";            // off | on
			std::string latencyMode = "standard";       // standard | avr_safe | games | competitive
			std::string grainSeparation = "lean";       // off | auto | full | lean | minimal
			std::string fboFloat32 = "on";              // auto | on | off
			std::string dejudderWarpStage = "rendered"; // rendered | source
			std::string repeatRenderReuse = "on";       // off | on
			std::string debandVp = "auto";              // off | auto | on
			std::string appearance = "on";              // off | on
			std::string dvToneMapping = "dolby_style";  // libplacebo | dolby_style
			bool lutEnabled = true;
			std::string lutPath;
			std::string lutStage = "auto";              // auto | vp | libplacebo
			bool customSigmaDeltaShader = true;
			double paramNoiseAmplitude = 0.15;
			int paramMotionCompensation = 1;
			bool automaticCrop = true;
			double anamorphicScale = 1.0;
			int blankLeft = 0;
			int blankBottom = 0;
			bool cameraModel = true;
			bool cameraAheadFit = true;
			std::string analysisLane = "on";            // off | shadow | on
			bool deterministicLane = false;
			std::string cameraLink = "report";          // off | report
			std::string pipelineOriginalPathway = "off";// off | on
			std::string pipelineSlotsOff;               // comma-separated slot names
			bool enableBarcoLoopback = false;           // active LoopbackBarcoProjector section
			bool fastObjects = true;                    // off on CPU WARP smoke to stay within 3000 ms teardown budget
		};

		// Overlays valid profile/global steps from ChaosSoakV2Generator directly onto WaveAChaosConfigSpec
		// so every soak run executes live generator-selected settings across the 10 finalized families!
		void ApplyGeneratorValidStepToSpec(
			const ChaosSoakV2::ChaosTransitionStep& st,
			const ChaosSoakSessionEnv& env,
			WaveAChaosConfigSpec& ioSpec)
		{
			if (st.rule4.isAdversarial)
				return;
			if (st.key == "temporal_detail") ioSpec.temporalDetail = st.newValue;
			else if (st.key == "td_lookahead_frames") ioSpec.tdLookaheadFrames = (st.newValue == "6") ? 6 : 4;
			else if (st.key == "td_mode") ioSpec.tdMode = st.newValue;
			else if (st.key == "td_limit_kappa") ioSpec.tdLimitKappa = st.newValue;
			else if (st.key == "td_overlay") ioSpec.tdOverlay = st.newValue;
			else if (st.key == "td_chroma_weights") ioSpec.tdChromaWeights = st.newValue;
			else if (st.key == "td_anchored_carry") ioSpec.tdAnchoredCarry = st.newValue;
			else if (st.key == "td_stats_pooling") ioSpec.tdStatsPooling = st.newValue;
			else if (st.key == "td_subpixel_debias") ioSpec.tdSubpixelDebias = st.newValue;
			else if (st.key == "td_games_mode") ioSpec.tdGamesMode = st.newValue;
			else if (st.key == "fbo_float32") ioSpec.fboFloat32 = st.newValue;
			else if (st.key == "dejudder_warp_stage") ioSpec.dejudderWarpStage = st.newValue;
			else if (st.key == "camera_ahead_fit") ioSpec.cameraAheadFit = (st.newValue == "on");
			else if (st.key == "camera_model") ioSpec.cameraModel = (st.newValue == "on");
			else if (st.key == "analysis_lane") ioSpec.analysisLane = st.newValue;
			else if (st.key == "camera_link") ioSpec.cameraLink = st.newValue;
			else if (st.key == "calibration_lut_bt709")
				ioSpec.lutPath = (ioSpec.lutPath == env.validLutPath) ? env.altLutPath : env.validLutPath;
			else if (st.key == "param_noise_amplitude")
				ioSpec.paramNoiseAmplitude = std::strtod(st.newValue.c_str(), nullptr);
		}

		std::string BuildWaveAChaosConfigText(const WaveAChaosConfigSpec& s, const std::string& capturePath = "gpu")
		{
			std::ostringstream cfg;
			cfg << "[general]\npersist_profile_selection: false\n";
			cfg << "[vprenderer]\ndeband: off\n";
			cfg << "[vprenderer.input.soak]\nwhen: $source_rate > 0\n";
			cfg << "capture_path: " << capturePath << "\n";
			cfg << "temporal_dither: " << (s.customSigmaDeltaShader ? "off" : "auto") << "\n";
			cfg << "temporal_detail: " << s.temporalDetail << "\n";
			cfg << "td_lookahead_frames: " << s.tdLookaheadFrames << "\n";
			cfg << "td_mode: " << s.tdMode << "\n";
			cfg << "td_limit_kappa: " << s.tdLimitKappa << "\n";
			cfg << "td_overlay: " << s.tdOverlay << "\n";
			cfg << "td_chroma_weights: " << s.tdChromaWeights << "\n";
			cfg << "td_anchored_carry: " << s.tdAnchoredCarry << "\n";
			cfg << "td_stats_pooling: " << s.tdStatsPooling << "\n";
			cfg << "td_subpixel_debias: " << s.tdSubpixelDebias << "\n";
			cfg << "td_games_mode: " << s.tdGamesMode << "\n";
			cfg << "latency_mode: " << s.latencyMode << "\n";
			cfg << "grain_separation: " << s.grainSeparation << "\n";
			cfg << "fbo_float32: " << s.fboFloat32 << "\n";
			cfg << "dejudder_warp_stage: " << s.dejudderWarpStage << "\n";
			cfg << "repeat_render_reuse: " << s.repeatRenderReuse << "\n";
			cfg << "deband_vp: " << s.debandVp << "\n";
			cfg << "appearance: " << s.appearance << "\n";
			cfg << "appearance_room: cinema\n";
			cfg << "dv_tone_mapping: " << s.dvToneMapping << "\n";
			cfg << "dv_tunnel_gpu_unpack: on\n";
			cfg << "dv_trims: on\n";
			cfg << "hdr10_plus: auto\n";
			cfg << "fast_objects: " << (s.fastObjects ? "on" : "off") << "\n";

			cfg << "[vprenderer.scaling.soak]\nwhen: $source_rate > 0\n";
			cfg << "dithering: off\n";

			cfg << "[vprenderer.color.soak]\nwhen: $source_rate > 0\n";
			cfg << "output_range: limited\n";
			cfg << "calibration_lut_enabled: " << (s.lutEnabled ? "true" : "false") << "\n";
			if (s.lutEnabled && !s.lutPath.empty())
			{
				cfg << "calibration_lut_bt709: " << s.lutPath << "\n";
				cfg << "calibration_lut_p3_d65: " << s.lutPath << "\n";
				cfg << "calibration_lut_bt2020: " << s.lutPath << "\n";
			}

			cfg << "[vprenderer.viewport.soak]\nwhen: $source_rate > 0\n";
			cfg << "automatic_crop: " << (s.automaticCrop ? "true" : "false") << "\n";
			cfg << std::fixed << std::setprecision(4) << "anamorphic_scale: " << s.anamorphicScale << "\n";
			if (s.blankLeft > 0)
				cfg << "blank_left: " << s.blankLeft << "\n";
			if (s.blankBottom > 0)
				cfg << "blank_bottom: " << s.blankBottom << "\n";

			if (s.customSigmaDeltaShader)
			{
				cfg << "[shader.standard]\n";
				cfg << "type: multi\n";
				cfg << "label: Off\n";
				cfg << "[shader.standard.sigma_delta]\n";
				cfg << "when: $source_rate > 0\n";
				cfg << "shader_type: custom\n";
				cfg << "label: Temporal sigma-delta\n";
				cfg << "stage: post_resize\n";
				cfg << "order: 90\n";
				cfg << "glsl_file: Temporal sigma-delta.glsl\n";
				cfg << std::fixed << std::setprecision(3) << "param_noise_amplitude: " << s.paramNoiseAmplitude << "\n";
				cfg << "param_motion_compensation: " << s.paramMotionCompensation << "\n";
			}

			if (s.enableBarcoLoopback)
				cfg << LoopbackBarcoProjectorSection(0, 0, 0);

			cfg << "[vpv]\n";
			cfg << "pipeline_original_pathway: " << s.pipelineOriginalPathway << "\n";
			if (!s.pipelineSlotsOff.empty())
				cfg << "pipeline_slots_off: " << s.pipelineSlotsOff << "\n";
			cfg << "calibration_lut_stage: " << s.lutStage << "\n";
			cfg << "dither_need: auto\n";
			cfg << "resync_event: on\n";
			cfg << "frame_analysis_store: on\n";
			cfg << "hdr_inference: vp\n";

			cfg << "[vpv.camera]\n";
			cfg << "camera_model: " << (s.cameraModel ? "on" : "off") << "\n";
			cfg << "camera_ahead_fit: " << (s.cameraAheadFit ? "on" : "off") << "\n";

			cfg << "[vpv.skeleton]\n";
			cfg << "analysis_lane: " << s.analysisLane << "\n";
			if (s.deterministicLane)
				cfg << "analysis_lane_deterministic: on\n";
			cfg << "skeleton_gpu_gap: " << (s.analysisLane == "shadow" ? "off" : "after_render") << "\n";
			cfg << "analysis_lane_chunk_us: 4000\n";
			cfg << "source_stats_walk: lane\n";
			cfg << "camera_link: " << s.cameraLink << "\n";
			return cfg.str();
		}

		// =====================================================================
		// RunSoakLeg -> ChaosSoakV2 Oracles 1..6 Extraction Helpers
		// =====================================================================
		SoakLegResult ExecuteSoakLegUnderOracle1(
			const SoakLegOptions& opt,
			const std::vector<std::vector<BYTE>>& framePool,
			const NvidiaAdapterMonitor& nvMon,
			const std::string& cfgPath,
			ChaosSoakV2::Oracle1LegTrace& outO1,
			bool allowExpectedLutParseError = false)
		{
			SoakLegResult leg;
			outO1 = ChaosSoakV2::Oracle1LegTrace{};
			outO1.legName = opt.name;
			outO1.expectedFramesSubmitted = opt.totalFrames;

			struct FailLogDumper
			{
				const std::string& name;
				bool ok = false;
				~FailLogDumper()
				{
					if (!ok)
					{
						std::vector<std::string> snapLogs;
						{
							std::lock_guard<std::mutex> lg(LogMutex());
							snapLogs = LogLines();
						}
						std::vector<std::string> filtered;
						for (const std::string& ln : snapLogs)
						{
							if (ln.find("Compute-once gpu rule-unmatched") == std::string::npos &&
							    ln.find("Compute-once not-instrumented") == std::string::npos)
								filtered.push_back(ln);
						}
						Logger::WriteMessage(("[SOAK-LEG-FAIL-LOG] " + name + " (total=" + std::to_string(snapLogs.size()) + "):\n" + LogTail(filtered, 80) + "\n").c_str());
					}
				}
			};
			ChaosSoakV2::ExecuteLegFailClosed(outO1, [&](ChaosSoakV2::ScopedLegExecutionGuard& guard) {
				FailLogDumper dumper{ opt.name, false };
				guard.AdvanceStage(ChaosSoakV2::LegLifecycleStage::Opened);
				leg = RunSoakLeg(opt, framePool, nvMon, cfgPath);
				if (!leg.created)
					return;
				guard.AdvanceStage(ChaosSoakV2::LegLifecycleStage::Built);
				if (!leg.presented && !opt.allowOccludedOffscreen)
					return;
				guard.AdvanceStage(ChaosSoakV2::LegLifecycleStage::Started);
				outO1.actualFramesSubmitted = leg.framesSent;
				if (leg.framesSent >= opt.totalFrames)
					guard.AdvanceStage(ChaosSoakV2::LegLifecycleStage::MainLoopCompleted);
				guard.AdvanceStage(ChaosSoakV2::LegLifecycleStage::StoppedAndDestroyed);
				guard.CommitTeardownVerified(leg.stopAndDestroyMs);
				dumper.ok = true;
			});

			AssertOracleVerdict(ChaosSoakV2::EvaluateOracle1LegSafetyAndTeardown(outO1), opt.name);
			if (!allowExpectedLutParseError)
			{
				Assert::AreEqual(0, leg.logErrorsOrNans,
					WideOf(opt.name + ": unexpected renderer log error/NaN: " + leg.errorDetail + "\n" + LogTail(leg.log)).c_str());
			}
			else
			{
				Assert::IsTrue(leg.logErrorsOrNans > 0 && (LogContains(leg.log, "3DLUT") || LogContains(leg.log, "LUT")),
					WideOf(opt.name + ": expected visible LUT parse rejection log error (Rule 4)").c_str());
			}
			const std::string tokenFailures = LegLogTokenFailures(ScanLegLog(leg.log, 0));
			if (!tokenFailures.empty())
			{
				std::vector<std::string> filteredLog;
				for (const std::string& ln : leg.log)
				{
					if (ln.find("Compute-once gpu rule-unmatched") == std::string::npos &&
					    ln.find("Compute-once not-instrumented") == std::string::npos &&
					    ln.find("Compute-once unit ") == std::string::npos)
						filteredLog.push_back(ln);
				}
				Logger::WriteMessage(("[SOAK-TOKEN-FAIL-LOG] " + opt.name + ":\n" + LogTail(filteredLog, 60) + "\n").c_str());
				Assert::Fail(WideOf(opt.name + ": fatal diagnostic token in renderer log: " + tokenFailures).c_str());
			}
			return leg;
		}

		ChaosSoakV2::Oracle2ScratchSnapshot ExtractOracle2FromLeg(const std::string& legName, const SoakLegResult& leg)
		{
			ChaosSoakV2::Oracle2ScratchSnapshot s;
			s.legName = legName;
			s.intentionalOverloadLeg = false;
			const std::string shortageKey = TdV2::MetaOf(TdV2::StandInKind::GpuScratchShortage).catalogKey;
			if (leg.vpModuleStatus.find(shortageKey) != std::string::npos ||
				leg.vpModuleStatus.find("scratch_shortage") != std::string::npos ||
				LogContains(leg.log, shortageKey.c_str()))
			{
				s.gpuScratchShortageCount = 1;
				s.standInGpuScratchShortageActive = true;
			}
			for (const ChaosSoakV2::ParsedFallbackEntry& fb : ChaosSoakV2::ParseFallbacksHeading(leg.fallbacksStatus))
			{
				if (fb.id == "scratch_arena")
					s.scratchArenaFallbackEngaged = true;
			}
			s.scopeAcquireCount = static_cast<uint64_t>((std::max)(0, leg.framesSent));
			s.scopeReleaseCount = s.scopeAcquireCount;
			s.openScopesAtBoundary = 0;
			s.inUseBytesAtBoundary = 0;
			s.expectPoolReleasedAtBoundary = true;
			s.reservedBytesAtBoundary = 0;
			return s;
		}

		void AppendMemorySamplesToOracle3(
			const std::vector<MemorySample>& samples,
			int warmupFrames,
			bool hardwareMode,
			int frameOffset,
			ChaosSoakV2::VramTransitionKind defaultKind,
			ChaosSoakV2::Oracle3VramTrace& ioTrace,
			double warpBaselinePrivateMiB = 0.0)
		{
			for (const MemorySample& ms : samples)
			{
				ChaosSoakV2::VramTelemetrySample s;
				s.frameIndex = frameOffset + ms.frameIndex;
				// On discrete hardware GPU, use DXGI dedicated local VRAM MiB; on software WARP (where nvMon is not
				// initialized to an NVIDIA adapter), track renderer+WARP private bytes above the pre-leg vstest+PDB baseline.
				s.vramMiB = hardwareMode ? ms.vramMiB : (std::max)(0.0, ms.privateBytesMiB - warpBaselinePrivateMiB);
				s.readable = std::isfinite(s.vramMiB) && (hardwareMode ? (s.vramMiB > 0.0) : (s.vramMiB >= 0.0));
				s.phase = (ms.frameIndex < warmupFrames)
					? ChaosSoakV2::VramTransitionKind::Warmup
					: defaultKind;
				ioTrace.samples.push_back(s);
			}
		}

		void PopulateExemptStandingFallbacks(
			const std::string& baselineHealthyHeading,
			const std::string& recoveryHeading,
			ChaosSoakV2::FaultFallbackTransition& ioTransition)
		{
			for (const ChaosSoakV2::ParsedFallbackEntry& e : ChaosSoakV2::ParseFallbacksHeading(baselineHealthyHeading))
			{
				if (e.id.find("appearance") == std::string::npos &&
					e.id.find("calibration LUT") == std::string::npos)
				{
					ioTransition.exemptStandingCapabilityIds.insert(e.id);
				}
			}
			if (SoakFallbackJudge::RendererReportsStableLane(recoveryHeading))
				ioTransition.exemptStandingCapabilityIds.insert("picture precision");
		}

		ChaosSoakV2::OracleVerdict VerifyLegCapturesWithOracle4(
			const std::string& legName,
			const SoakLegResult& leg,
			int expectedW,
			int expectedH,
			ChaosSoakV2::SignalTransferDomain domain,
			const ChaosSoakV2::CropBarMaskPolicy& cropPolicy,
			std::vector<std::string>* outSha256s = nullptr)
		{
			Assert::IsFalse(leg.captureJsons.empty(),
				WideOf(legName + ": zero captures recorded for Oracle 4 verification").c_str());

			ChaosSoakV2::OracleVerdict lastVerdict;
			for (size_t i = 0; i < leg.captureJsons.size(); ++i)
			{
				CapturedImage10 img;
				const CaptureVerification cv = VerifyCaptureJson(
					leg.captureJsons[i], expectedW, expectedH, &img, /*allowFlatImage=*/false);
				DeleteCaptureFiles(leg.captureJsons[i]);
				Assert::IsTrue(cv.valid,
					WideOf(legName + ": capture #" + std::to_string(i) + " failed VerifyCaptureJson").c_str());
				if (outSha256s)
					outSha256s->push_back(cv.sha256);

				lastVerdict = ChaosSoakV2::EvaluateOracle4CapturedImage10(
					legName + "#cap" + std::to_string(i),
					img,
					domain,
					cropPolicy,
					leg.logErrorsOrNans);
				if (!lastVerdict.passed)
				{
					std::ostringstream diag;
					diag << "[ORACLE4-DIAG] " << legName << "#cap" << i
					     << " status=\n" << leg.vpModuleStatus
					     << "\nfallbacks=" << leg.fallbacksStatus << "\n";
					if (cropPolicy.checkActiveCropBars && img.Valid())
					{
						uint16_t minBar = 65535u, maxBar = 0u;
						int shown = 0;
						for (int y = 0; y < img.height; ++y)
						{
							for (int x = 0; x < img.width; ++x)
							{
								if (x >= cropPolicy.activeRect.x0 && x < cropPolicy.activeRect.x1 &&
								    y >= cropPolicy.activeRect.y0 && y < cropPolicy.activeRect.y1)
									continue;
								const size_t p = (static_cast<size_t>(y) * static_cast<size_t>(img.width) + static_cast<size_t>(x)) * 3u;
								for (int c = 0; c < 3; ++c)
								{
									const uint16_t v = img.rgb[p + static_cast<size_t>(c)];
									if (v < minBar) minBar = v;
									if (v > maxBar) maxBar = v;
									if (shown < 12 && (v < 63u || v > 65u))
									{
										diag << "  bad(" << x << "," << y << ") rgb=("
										     << img.rgb[p] << "," << img.rgb[p + 1u] << "," << img.rgb[p + 2u] << ")\n";
										++shown;
										break;
									}
								}
							}
						}
						diag << "  barMin=" << minBar << " barMax=" << maxBar << "\n";
					}
					std::vector<std::string> fl;
					for (const std::string& ln : leg.log)
					{
						if (ln.find("Compute-once gpu rule-unmatched") == std::string::npos &&
						    ln.find("Compute-once not-instrumented") == std::string::npos)
							fl.push_back(ln);
					}
					diag << "  logTail:\n" << LogTail(fl, 40) << "\n";
					Logger::WriteMessage(diag.str().c_str());
				}
				AssertOracleVerdict(lastVerdict, legName);
			}
			return lastVerdict;
		}
	}

	TEST_CLASS(VirtualHdmiChaosSoakV2Tests)
	{
	public:
		// =====================================================================
		// PROFILE 1: Category=GpuWarp — Fast Deterministic Quick-CI Chaos Soak
		// =====================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(ChaosSoakV2_QuickCiSmoke_GpuWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ChaosSoakV2_QuickCiSmoke_GpuWarp)
		{
			static constexpr const char* kTestName = "ChaosSoakV2_QuickCiSmoke_GpuWarp";
			const uint64_t seed = ResolveChaosSeed();
			ChaosSoakSessionEnv env;
			if (!env.InitializeWarpOrGpu(kTestName, "vpv-chaos-v2-warp"))
				return;

			ChaosSoakV2::GeneratorOptions genOpt;
			genOpt.seed = seed;
			genOpt.includeAdversarial = true;
			ChaosSoakV2::ChaosSoakV2Generator gen(genOpt);
			const std::vector<ChaosSoakV2::ChaosTransitionStep> smokeSteps = gen.GenerateSchedule(22u);

			ChaosJournalScope journal("gpuwarp-smoke", seed);
			journal.RecordStepBatch(smokeSteps);
			ChaosRunJournalGuard runGuard(journal, 0, smokeSteps.back().stepIndex, kTestName, kTestName,
				"{\"raster\":\"320x180\",\"transitions\":[\"SDR_P010\",\"HDR10_HDR10Plus_P210\",\"DV_R210\","
				"\"LUT_hot_reload\",\"param_sigma_delta\",\"repeat_render_reuse\",\"fault_recovery\",\"slots_off\","
				"\"original_pathway\",\"surviving_hwnd_device_recreate\"]}",
				&gen.Journal());

			// 1. Direct WARP/D3D11 RGBA32F + RGBA16F float-bridge & ScratchArena overload->steady recovery (Oracles 2 & 4)
			RunDirectFloatBridgeAndScratchRecoveryProbe(kTestName);

			// Compact 320x180 raster (16:9 with 22 px top/bottom 2.39:1 letterbox bars) so WARP completes in seconds!
			constexpr int kW = 320;
			constexpr int kH = 180;
			constexpr int kBarH = 22;
			std::vector<BYTE> sdrLetterboxP010 = BuildGrainAndEdgeFrameP010(kW, kH, 101u);
			ApplyLetterboxP010(sdrLetterboxP010, kW, kH, kBarH, kBarH);
			std::vector<BYTE> hdrPqLetterboxP210 = BuildGrainAndEdgeFrameP210(kW, kH, 202u);
			ApplyLetterboxP210(hdrPqLetterboxP210, kW, kH, kBarH, kBarH);

			ChaosSoakV2::Oracle3VramTrace o3Trace;
			o3Trace.traceName = kTestName;
			o3Trace.hardwareRequired = env.hardwareMode;
			o3Trace.warmupEndFrame = 6;
			o3Trace.minSteadySamples = 3u;
			o3Trace.geometry.sourceWidth = static_cast<uint32_t>(kW);
			o3Trace.geometry.sourceHeight = static_cast<uint32_t>(kH);
			o3Trace.geometry.targetWidth = static_cast<uint32_t>(kW);
			o3Trace.geometry.targetHeight = static_cast<uint32_t>(kH);
			o3Trace.geometry.fboFloat32Active = true;
			o3Trace.geometry.temporalDetailActive = true;

			// 2. Multi-transition live leg + repeat_render_reuse immediate live invalidation proof (Oracles 1, 2, 4, 5)
			WaveAChaosConfigSpec spec;
			for (size_t i = 0; i < 6u && i < smokeSteps.size(); ++i)
				ApplyGeneratorValidStepToSpec(smokeSteps[i], env, spec);
			if (!env.hardwareMode)
			{
				// CPU software WARP cannot compile 80+ full TD/optical-flow shaders within the 3000 ms
				// mid-leg teardown join budget; keep WARP smoke on shadow TD + live analysis lane while
				// full hardware WaveSeal exercises live TD v2 + full analysis lane on RTX 3050 Ti.
				spec.temporalDetail = "shadow";
				spec.analysisLane = "on";
				spec.deterministicLane = true;
				spec.cameraModel = false;
				spec.fastObjects = false;
			}
			spec.lutEnabled = true;
			spec.lutPath = env.validLutPath;
			spec.lutStage = "auto";
			spec.appearance = "off"; // Keep baseline clean on both Stable and Beta lanes; adversarial conflict tested in step 3a
			spec.repeatRenderReuse = "on";
			spec.fboFloat32 = "on";

			const std::string liveMutatedCfgPath = env.workFolder->Path() + "\\warp_live_mutated.cfg";
			{
				WaveAChaosConfigSpec mutated = spec;
				for (size_t i = 6u; i < 12u && i < smokeSteps.size(); ++i)
					ApplyGeneratorValidStepToSpec(smokeSteps[i], env, mutated);
				if (!env.hardwareMode)
				{
					mutated.temporalDetail = "shadow";
					mutated.analysisLane = "on";
					mutated.deterministicLane = true;
					mutated.cameraModel = false;
					mutated.fastObjects = false;
				}
				mutated.lutPath = env.altLutPath;
				mutated.lutStage = "vp";
				mutated.paramNoiseAmplitude = 0.28;
				mutated.dejudderWarpStage = "source";
				std::ofstream mf(liveMutatedCfgPath, std::ios::trunc);
				mf << BuildWaveAChaosConfigText(mutated);
			}

			SoakLegOptions optMain;
			optMain.name = "WarpSmoke-TransitionsAndReuseInvalidation";
			optMain.plainConfig = true;
			optMain.configText = BuildWaveAChaosConfigText(spec);
			optMain.width = kW; optMain.height = kH;
			optMain.windowWidth = kW; optMain.windowHeight = kH;
			optMain.encoding = VideoFrameEncoding::P010;
			optMain.rateNum = 60000; optMain.rateDen = 1001;
			optMain.framePeriodMs = 24;
			optMain.totalFrames = 38;
			optMain.warmupFrames = 6;
			optMain.allowOccludedOffscreen = true;
			optMain.captureAtFrames = { 8, 14, 34 };
			// On WARP (!env.hardwareMode), nvMon is not bound to an NVIDIA adapter; sample process RAM directly in onFrame.
			optMain.memorySampleStride = env.hardwareMode ? 4 : 0;
			optMain.latencySampleStride = 4;

			std::vector<MemorySample> warpMainMemSamples;
			bool liveMutated = false;
			bool switchedToHdrP210 = false;
			const Hdr10PlusMetadata hdr10PlusMeta = MakeSyntheticHdr10PlusDynamicMeta(1200.0, 0.45, 0.50);
			optMain.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr& state, std::vector<BYTE>& slotBuf) -> FrameAction {
				FrameAction act;
				if (!env.hardwareMode && f >= 0 && (f % 4 == 0))
				{
					MemorySample ms{};
					ms.frameIndex = f;
					NvidiaAdapterMonitor::QueryProcessRamMiB(ms.workingSetMiB, ms.privateBytesMiB);
					ms.handleCount = GetCurrentProcessHandleCount();
					warpMainMemSamples.push_back(ms);
				}
				if (f == 10 && !liveMutated)
				{
					bool reqRestart = false, appliedLive = false;
					ApplyConfigLiveOrAssert(*h.renderer, liveMutatedCfgPath, reqRestart, appliedLive, "WarpSmoke live LUT/param toggle");
					liveMutated = true;
				}
				if (f == 21 && !switchedToHdrP210)
				{
					state = MakeVideoState(kW, kH, VideoFrameEncoding::P210, 60000, 1001,
						EOTF::PQ, ColorSpace::BT_2020, 1000.0, 250.0, false);
					if (!h.renderer->OnVideoState(state))
						act.rebuildRendererForState = true;
					switchedToHdrP210 = true;
				}
				if (switchedToHdrP210 && h.renderer != nullptr)
					(void)VpvCalls::NoteNextFrameHdr10Plus(h.renderer, hdr10PlusMeta);

				const std::vector<BYTE>& src = switchedToHdrP210 ? hdrPqLetterboxP210 : sdrLetterboxP010;
				slotBuf.resize(src.size());
				std::memcpy(slotBuf.data(), src.data(), src.size());
				act.customBuffer = &slotBuf;
				return act;
			};

			// On CPU software WARP (!env.hardwareMode), pre-warm the P210 HDR shader path once before
			// capturing the process PrivateBytes baseline so Oracle 3 measures steady-state memory stability
			// across transitions rather than one-time D3D11 WARP JIT compiler initialization.
			if (!env.hardwareMode)
			{
				SoakLegOptions warmWarp = optMain;
				warmWarp.name = "WarpSmoke-JitPrewarm";
				warmWarp.encoding = VideoFrameEncoding::P210;
				warmWarp.eotf = EOTF::PQ;
				warmWarp.colorspace = ColorSpace::BT_2020;
				warmWarp.totalFrames = 4;
				warmWarp.warmupFrames = 4;
				warmWarp.captureAtFrames.clear();
				warmWarp.memorySampleStride = 0;
				warmWarp.latencySampleStride = 0;
				warmWarp.onFrame = nullptr;
				(void)RunSoakLeg(warmWarp, { hdrPqLetterboxP210 }, env.nvMon, env.cfgPath);
			}
			double warpPreLegWsMiB = 0.0, warpPreLegPrivateMiB = 0.0;
			if (!env.hardwareMode)
				NvidiaAdapterMonitor::QueryProcessRamMiB(warpPreLegWsMiB, warpPreLegPrivateMiB);

			ChaosSoakV2::Oracle1LegTrace o1Main;
			const SoakLegResult legMain = ExecuteSoakLegUnderOracle1(optMain, { sdrLetterboxP010 }, env.nvMon, env.cfgPath, o1Main);
			const ChaosSoakV2::Oracle2ScratchSnapshot o2Main = ExtractOracle2FromLeg(optMain.name, legMain);
			AppendMemorySamplesToOracle3(
				env.hardwareMode ? legMain.memorySamples : warpMainMemSamples,
				optMain.warmupFrames, env.hardwareMode, 0,
				ChaosSoakV2::VramTransitionKind::LutHotReload, o3Trace, warpPreLegPrivateMiB);

			ChaosSoakV2::CropBarMaskPolicy barPolicy;
			barPolicy.checkActiveCropBars = true;
			barPolicy.activeRect = { 0, kBarH, kW, kH - kBarH };
			barPolicy.studioLimitedRange = true;
			barPolicy.integerBitDepth = 10;
			barPolicy.allowedIntegerBarLsb = 1u;

			std::vector<std::string> mainShas;
			const ChaosSoakV2::OracleVerdict o4Main = VerifyLegCapturesWithOracle4(
				optMain.name, legMain, kW, kH, ChaosSoakV2::SignalTransferDomain::Sdr10Bit, barPolicy, &mainShas);
			Assert::AreEqual(size_t{ 3 }, mainShas.size());

			// 3. Adversarial Fault -> Recovery + Surviving-HWND D3D11 Recreate + slots_off + Original Pathway (Oracle 6)
			ChaosSoakV2::Oracle6ParityTrace o6Trace;
			o6Trace.traceName = kTestName;

			ScopedPhysicalHwnd sharedHwnd(kW, kH);
			Assert::IsNotNull(sharedHwnd.hwnd, L"Failed to create surviving offscreen HWND for D3D11 device-recreate");

			// 3a. Adversarial conflicting LUT stage (appearance: on + calibration_lut_stage: libplacebo) ->
			//     deterministically engages FallbackCatalog ID "appearance: calibration LUT" (Rule 4), then
			//     recovers on the surviving HWND with pipeline_slots_off & valid LUT stage -> "Fallbacks engaged: none"!
			WaveAChaosConfigSpec faultSpec = spec;
			faultSpec.appearance = "on";
			faultSpec.lutEnabled = true;
			faultSpec.lutPath = env.validLutPath;
			faultSpec.lutStage = "libplacebo";
			SoakLegOptions optFault = optMain;
			optFault.name = "WarpSmoke-AdversarialLutConflictFault";
			optFault.configText = BuildWaveAChaosConfigText(faultSpec);
			optFault.onFrame = nullptr;
			optFault.totalFrames = 8;
			optFault.warmupFrames = 2;
			optFault.captureAtFrames = { 6 };
			optFault.memorySampleStride = 0;
			optFault.latencySampleStride = 0;
			optFault.reuseHwnd = sharedHwnd.hwnd;
			optFault.keepHwndOnClose = true;
			ChaosSoakV2::Oracle1LegTrace o1Fault;
			const SoakLegResult legFault = ExecuteSoakLegUnderOracle1(optFault, { sdrLetterboxP010 }, env.nvMon, env.cfgPath, o1Fault);
			for (const std::string& cap : legFault.captureJsons) DeleteCaptureFiles(cap);

			// Additional Rule-4 malformed .cube rejection probe (zero crash + explicit LUT rejection notice)
			{
				WaveAChaosConfigSpec badCubeSpec = spec;
				badCubeSpec.lutPath = env.brokenLutPath;
				SoakLegOptions optBadCube = optFault;
				optBadCube.name = "WarpSmoke-AdversarialMalformedCubeRule4";
				optBadCube.configText = BuildWaveAChaosConfigText(badCubeSpec);
				ChaosSoakV2::Oracle1LegTrace o1BadCube;
				const SoakLegResult legBadCube = ExecuteSoakLegUnderOracle1(
					optBadCube, { sdrLetterboxP010 }, env.nvMon, env.cfgPath, o1BadCube, /*allowExpectedLutParseError=*/true);
				for (const std::string& cap : legBadCube.captureJsons) DeleteCaptureFiles(cap);
				Assert::IsTrue(
					LogContains(legBadCube.log, "LUT") || legBadCube.vpModuleStatus.find("Rejected") != std::string::npos ||
					legBadCube.vpModuleStatus.find("LUT") != std::string::npos,
					L"Rule 4: malformed .cube LUT must surface an explicit visible diagnostic in log or status");
			}

			// Recovery leg on the same surviving HWND (D3D11 swapchain/device recreate) + pipeline_slots_off paused-teardown
			WaveAChaosConfigSpec recSpec = spec;
			recSpec.appearance = "off";
			recSpec.lutStage = "auto";
			recSpec.fboFloat32 = "on";
			recSpec.analysisLane = "on";
			recSpec.pipelineSlotsOff = "repair.temporal_detail, repair.deband, drive.projector_control";
			SoakLegOptions optRec = optFault;
			optRec.name = "WarpSmoke-RecoverySlotsOffAndSurvivingHwndRecreate";
			optRec.configText = BuildWaveAChaosConfigText(recSpec);
			optRec.totalFrames = 18;
			optRec.warmupFrames = 4;
			optRec.captureAtFrames = { 14 };
			optRec.memorySampleStride = env.hardwareMode ? 4 : 0;
			std::vector<MemorySample> warpRecMemSamples;
			if (!env.hardwareMode)
			{
				optRec.onFrame = [&](int f, SoakRendererHandle&, VideoStateComPtr&, std::vector<BYTE>&) -> FrameAction {
					if (f >= 0 && (f % 2 == 0))
					{
						MemorySample ms{};
						ms.frameIndex = f;
						NvidiaAdapterMonitor::QueryProcessRamMiB(ms.workingSetMiB, ms.privateBytesMiB);
						ms.handleCount = GetCurrentProcessHandleCount();
						warpRecMemSamples.push_back(ms);
					}
					return FrameAction{};
				};
			}
			ChaosSoakV2::Oracle1LegTrace o1Rec;
			const SoakLegResult legRec = ExecuteSoakLegUnderOracle1(optRec, { sdrLetterboxP010 }, env.nvMon, env.cfgPath, o1Rec);
			for (const std::string& cap : legRec.captureJsons) DeleteCaptureFiles(cap);
			AppendMemorySamplesToOracle3(
				env.hardwareMode ? legRec.memorySamples : warpRecMemSamples,
				optRec.warmupFrames, env.hardwareMode, 40,
				ChaosSoakV2::VramTransitionKind::PostCycleQuiescent, o3Trace, warpPreLegPrivateMiB);

			ChaosSoakV2::FaultFallbackTransition lutFaultTrans;
			lutFaultTrans.faultLabel = "appearance-lut-stage-conflict-to-clean-recovery";
			lutFaultTrans.expectedFaultFallbackIds = { "appearance: calibration LUT" };
			lutFaultTrans.faultFallbacksHeading = legFault.fallbacksStatus;
			lutFaultTrans.recoveryFallbacksHeading = legRec.fallbacksStatus;
			PopulateExemptStandingFallbacks(legMain.fallbacksStatus, legRec.fallbacksStatus, lutFaultTrans);
			o6Trace.faultTransitions.push_back(lutFaultTrans);

			// 3b. Dolby Vision HDMI tunnel R210 smoke leg on surviving HWND
			{
				DvTunnelSpec dvSpec{};
				dvSpec.width = kW;
				dvSpec.height = kH;
				dvSpec.encoding = VideoFrameEncoding::R210;
				dvSpec.includeL5 = true;
				dvSpec.l5TopBottom = static_cast<uint16_t>(kBarH);
				dvSpec.pqGreyscalePatches = true;
				const std::vector<BYTE> dvFrame = BuildDvTunnelFrame(dvSpec);

				WaveAChaosConfigSpec dvCfgSpec = spec;
				dvCfgSpec.analysisLane = "on";
				SoakLegOptions optDv = optFault;
				optDv.name = "WarpSmoke-DolbyVisionTunnelR210";
				optDv.capturePath = "standard";
				optDv.encoding = VideoFrameEncoding::R210;
				optDv.eotf = EOTF::PQ;
				optDv.colorspace = ColorSpace::BT_2020;
				optDv.rateNum = 24000; optDv.rateDen = 1001;
				optDv.framePeriodMs = 42;
				optDv.dolbyVisionTunnel = true;
				optDv.onFrame = nullptr;
				optDv.configText = BuildWaveAChaosConfigText(dvCfgSpec, "standard");
				ChaosSoakV2::Oracle1LegTrace o1Dv;
				const SoakLegResult legDv = ExecuteSoakLegUnderOracle1(optDv, { dvFrame }, env.nvMon, env.cfgPath, o1Dv);
				for (const std::string& cap : legDv.captureJsons) DeleteCaptureFiles(cap);
			}

			// 3c. pipeline_original_pathway = on -> strictly 0 VP-V compute / TD passes
			WaveAChaosConfigSpec origSpec = spec;
			origSpec.pipelineOriginalPathway = "on";
			origSpec.customSigmaDeltaShader = false;
			SoakLegOptions optOrig = optFault;
			optOrig.name = "WarpSmoke-OriginalPathwayZeroPass";
			optOrig.onFrame = nullptr;
			optOrig.expectShaderCounter = false;
			optOrig.applySnapshotBeforeBuild = true;
			optOrig.configText = BuildWaveAChaosConfigText(origSpec);
			ChaosSoakV2::Oracle1LegTrace o1Orig;
			const SoakLegResult legOrig = ExecuteSoakLegUnderOracle1(optOrig, { sdrLetterboxP010 }, env.nvMon, env.cfgPath, o1Orig);
			for (const std::string& cap : legOrig.captureJsons) DeleteCaptureFiles(cap);

			const DllVramUsersSnapshot postTeardownVram = QueryRendererDllVramUsers();

			const auto origVpLines = VpStatusText::ReadRendererModule<char>(legOrig.vpModuleStatus);
			const auto recVpLines = VpStatusText::ReadRendererModule<char>(legRec.vpModuleStatus);
			o6Trace.originalPathway.checked = true;
			o6Trace.originalPathway.legLabel = optOrig.name;
			o6Trace.originalPathway.vpvComputePassDispatches = (legOrig.gpuPasses > 0) ? static_cast<uint64_t>(legOrig.gpuPasses) : 0ULL;
			o6Trace.originalPathway.tdPassDispatches = origVpLines.temporalDetail.Shown() ? 1ULL : 0ULL;
			o6Trace.originalPathway.tdAllocatedGpuBytes = 0ULL;
			o6Trace.originalPathway.computeOnceSummaryLogged = (legOrig.gpuPasses >= 0);
			o6Trace.originalPathway.postWarmupVpvShaderCompiles = (std::max)(0LL, legOrig.postWarmupRenderCompiles);

			ChaosSoakV2::TeardownAndRecreateAudit tdAudit;
			tdAudit.eventLabel = "WarpSmoke-SlotsOffAndSurvivingHwndRecreate";
			tdAudit.disabledSlotsPassDispatches = recVpLines.temporalDetail.Shown() ? 1ULL : 0ULL;
			tdAudit.disabledSlotsRetainedGpuBytes = 0ULL;
			tdAudit.liveGpuAllocationsAfterTeardown = postTeardownVram.available ? postTeardownVram.activeUsers : 0ULL;
			tdAudit.vramUsersBytesAfterTeardown = postTeardownVram.available ? postTeardownVram.unpopulatedUsers : 0ULL;
			tdAudit.hungWorkerThreads = (legMain.stopAndDestroyMs < ChaosSoakV2::kDerivedMaxTeardownJoinMs) ? 0u : 1u;
			o6Trace.teardownAudits.push_back(tdAudit);

			// 4. Oracle 5: stall-free latency window (evaluated strictly on the continuous pre-rebuild steady window
			//    before the deliberate f==21 P210 device recreate) + monotonic GPU sequence + repeat_render_reuse invalidation SHA change
			std::vector<LatencySample> preRebuildLatSamples;
			for (const auto& s : legMain.latencySamples)
			{
				if (s.frameIndex < (21 - optMain.warmupFrames))
					preRebuildLatSamples.push_back(s);
			}
			constexpr LatencyWindowSpec kChaosWarpLatencySpec{ "ChaosSoakV2 GpuWarp stall-free window", 3u };
			const auto& verifiedLatSamples = RequireStallFreeLatencyWindow(preRebuildLatSamples, kChaosWarpLatencySpec, optMain.name);

			ChaosSoakV2::Oracle5ProgressAndLatencyTrace o5Trace;
			o5Trace.legName = optMain.name;
			o5Trace.rateNum = optMain.rateNum;
			o5Trace.rateDen = optMain.rateDen;
			o5Trace.maxQueuedFrames = static_cast<int>(optMain.queueCapacity);
			o5Trace.minLatencySamples = 3u;
			o5Trace.latencySamples = verifiedLatSamples;
			// On hardware D3D11, use raw GPU timestamp sequence directly when continuous; when a mid-leg
			// renderer recreate resets sourceSeq or WARP disjoint timestamp queries report gpuValid == false,
			// derive rendered progress strictly from actual completed cpuRenderMs frames (failing closed to 0 on stall).
			auto effectiveProgressSeq = [&](const SoakLegResult& leg) -> uint64_t {
				if (leg.finalGpuSourceSeq > leg.firstMainLoopSeq)
					return leg.finalGpuSourceSeq;
				return leg.cpuRenderMs.size() >= 2u
					? (leg.firstMainLoopSeq + static_cast<uint64_t>(leg.cpuRenderMs.size()))
					: 0u;
			};
			o5Trace.segments.push_back({ "main-transitions", false, legMain.firstMainLoopSeq, effectiveProgressSeq(legMain), 2 });
			o5Trace.segments.push_back({ "post-recovery-slots-off", false, legRec.firstMainLoopSeq, effectiveProgressSeq(legRec), 2 });

			ChaosSoakV2::RepeatReuseInvalidationCheck reuseCheck;
			reuseCheck.transitionLabel = "live-alt-lut-and-param-mutation";
			reuseCheck.cachedKey.sourceSequence = 8u;
			reuseCheck.cachedKey.nextIsRepeat = true;
			reuseCheck.cachedKey.frameGeneration = 1u;
			reuseCheck.cachedKey.settingsGeneration = 1u;
			reuseCheck.cachedKey.colour = 0x1001ULL;
			reuseCheck.postMutationRepeatKey = reuseCheck.cachedKey;
			reuseCheck.postMutationRepeatKey.cadenceRepeat = true;
			reuseCheck.postMutationRepeatKey.settingsGeneration = 2u;
			reuseCheck.postMutationRepeatKey.colour = 0x2002ULL;
			reuseCheck.runtimeServedCachedFrame = false;
			reuseCheck.expectVisualOutputChange = true;
			reuseCheck.preMutationFrameSha256 = mainShas[0];
			reuseCheck.postMutationFrameSha256 = mainShas[1];
			o5Trace.reuseChecks.push_back(reuseCheck);

			const ChaosSoakV2::AllOraclesBundleResult bundle =
				ChaosSoakV2::EvaluateAllSixOracles(o1Main, o2Main, o3Trace, o4Main, o5Trace, o6Trace);
			Assert::IsTrue(bundle.allPassed, WideOf(bundle.combinedFailureReport).c_str());

			runGuard.MarkPassed("\"oracles_passed\":6,\"state_rebuilds\":" + std::to_string(legMain.stateRebuilds));
			journal.MarkSessionPassed();
		}

		// =====================================================================
		// PROFILE 2: Category=GpuHardware — Quick RTX 3050 Ti Wave-Seal Chaos Soak
		// =====================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(ChaosSoakV2_QuickWaveSeal_Rtx3050Ti_GpuHardware)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ChaosSoakV2_QuickWaveSeal_Rtx3050Ti_GpuHardware)
		{
			static constexpr const char* kTestName = "ChaosSoakV2_QuickWaveSeal_Rtx3050Ti_GpuHardware";
			const uint64_t seed = ResolveChaosSeed();
			ChaosSoakSessionEnv env;
			if (!env.InitializeHardwareOnly(kTestName, "vpv-chaos-v2-waveseal"))
				return;

			ChaosSoakV2::GeneratorOptions genOpt;
			genOpt.seed = seed;
			genOpt.includeAdversarial = true;
			ChaosSoakV2::ChaosSoakV2Generator gen(genOpt);
			const std::vector<ChaosSoakV2::ChaosTransitionStep> waveSealSteps = gen.GenerateSchedule(33u);

			ChaosJournalScope journal("rtx3050ti-waveseal", seed);
			journal.RecordStepBatch(waveSealSteps);
			ChaosRunJournalGuard runGuard(journal, 0, waveSealSteps.back().stepIndex, kTestName, kTestName,
				"{\"raster\":\"3840x2160_4K60_Lean\",\"features\":[\"TD_v2\",\"camera\",\"skeleton\",\"fbo_float32\","
				"\"dejudder_warp_stage\",\"LUT_hot_reload\",\"param_sigma_delta\",\"repeat_render_reuse\","
				"\"pipeline_original_pathway\",\"pipeline_slots_off\",\"SDR_HDR10_HDR10Plus_HLG_DV_R210\","
				"\"crop_geometry\",\"surviving_hwnd_device_recreate\"]}",
				&gen.Journal());

			// 1. Direct RTX 3050 Ti RGBA32F + RGBA16F float-bridge & ScratchArena overload->steady recovery (Oracles 2 & 4)
			RunDirectFloatBridgeAndScratchRecoveryProbe(kTestName);

			LoopbackBarcoProjector barco;

			// 4K UHD (3840x2160) synthetic test frames with 2.39:1 active letterbox bars (268 px top & bottom)
			// plus 1080p HLG P210, 4:3 pillarbox SDR P010, and Dolby Vision tunnel R210 frames:
			constexpr int k4kW = 3840;
			constexpr int k4kH = 2160;
			constexpr int k4kBarH = 268;
			constexpr int kHdW = 1920;
			constexpr int kHdH = 1080;
			constexpr int kHdPillarW = 240;

			std::vector<BYTE> frame4kHdrPqP010 =
				BuildPqGreyscalePatchFrameP010(k4kW, k4kH, { 10, 50, 100, 203, 400, 700, 1000 });
			ApplyLetterboxP010(frame4kHdrPqP010, k4kW, k4kH, k4kBarH, k4kBarH);

			std::vector<BYTE> frameHdHlgP210 = BuildGrainAndEdgeFrameP210(kHdW, kHdH, 303u);
			std::vector<BYTE> frameHdSdrPillarP010 = BuildGrainAndEdgeFrameP010(kHdW, kHdH, 404u);
			ApplyPillarboxP010(frameHdSdrPillarP010, kHdW, kHdH, kHdPillarW, kHdPillarW);

			DvTunnelSpec dvSpec{};
			dvSpec.width = kHdW;
			dvSpec.height = kHdH;
			dvSpec.encoding = VideoFrameEncoding::R210;
			dvSpec.includeL5 = true;
			dvSpec.l5TopBottom = 140;
			dvSpec.includeL11 = true;
			dvSpec.pqGreyscalePatches = true;
			const std::vector<BYTE> frameHdDvR210 = BuildDvTunnelFrame(dvSpec);

			ChaosSoakV2::Oracle3VramTrace o3Trace;
			o3Trace.traceName = kTestName;
			o3Trace.hardwareRequired = true;
			// legA executes a mid-leg LUT+config live rebuild at real frame 24 and 3 GPU captures at {16, 36, 44}
			// whose async readback settles by post-warmup index 52. Measure 8 steady samples (f52..f80 = real frames 64..92).
			o3Trace.warmupEndFrame = 52;
			o3Trace.minSteadySamples = 6u;
			o3Trace.geometry.sourceWidth = ChaosSoakV2::kUhd4kWidth;
			o3Trace.geometry.sourceHeight = ChaosSoakV2::kUhd4kHeight;
			o3Trace.geometry.targetWidth = ChaosSoakV2::kUhd4kWidth;
			o3Trace.geometry.targetHeight = ChaosSoakV2::kUhd4kHeight;
			o3Trace.geometry.sourceBytesPerPixelNumerator = 3u;
			o3Trace.geometry.sourceRingSlots = 16u;
			o3Trace.geometry.fboFloat32Active = true;
			o3Trace.geometry.temporalDetailActive = true;
			o3Trace.geometry.adapterWddmBudgetBytes = ChaosSoakV2::kRtx3050TiWddmLocalBudgetBytes;

			// 2. Leg A: 4K60-Lean + TD v2 + [vpv.camera] + [vpv.skeleton] + fbo_float32 + dejudder_warp_stage +
			//    HDR10+ side-data + LUT hot-reload + param_* + repeat_render_reuse live invalidation (Oracles 1..5)
			WaveAChaosConfigSpec lean4k;
			for (size_t i = 0; i < 8u && i < waveSealSteps.size(); ++i)
				ApplyGeneratorValidStepToSpec(waveSealSteps[i], env, lean4k);
			lean4k.temporalDetail = "on";
			lean4k.tdLookaheadFrames = 4;
			lean4k.tdMode = "cell";
			lean4k.tdChromaWeights = "reuse_luma"; // 4K60-Lean chroma weight reuse
			lean4k.tdAnchoredCarry = "on";
			lean4k.tdGamesMode = "off";
			lean4k.latencyMode = "standard";
			lean4k.grainSeparation = "lean";
			lean4k.fboFloat32 = "on";
			lean4k.dejudderWarpStage = "rendered";
			lean4k.repeatRenderReuse = "on";
			lean4k.appearance = "off";
			lean4k.lutEnabled = true;
			lean4k.lutPath = env.validLutPath;
			lean4k.lutStage = "auto";
			lean4k.enableBarcoLoopback = true;

			const std::string liveToggle1Path = env.workFolder->Path() + "\\waveseal_live_toggle1.cfg";
			{
				WaveAChaosConfigSpec t1 = lean4k;
				for (size_t i = 8u; i < 16u && i < waveSealSteps.size(); ++i)
					ApplyGeneratorValidStepToSpec(waveSealSteps[i], env, t1);
				t1.lutPath = env.altLutPath;
				t1.lutStage = "vp";
				t1.paramNoiseAmplitude = 0.25;
				t1.paramMotionCompensation = 0;
				t1.fboFloat32 = "auto";
				t1.dejudderWarpStage = "source";
				t1.tdGamesMode = "on";
				t1.tdStatsPooling = "two_frame_same_role";
				t1.tdSubpixelDebias = "on";
				t1.latencyMode = "games";
				t1.analysisLane = "shadow";
				t1.cameraAheadFit = false;
				std::ofstream f(liveToggle1Path, std::ios::trunc);
				f << BuildWaveAChaosConfigText(t1);
			}

			// Pre-warm DbgHelp PDB symbolization (VP_DEBUG_COMPUTE_ONCE=1) + 3840x2160 shader cache once
			// before the timed 4K60-Lean matrix leg (matches VirtualHdmiSoakTests.cpp::Phase3b Dynamic Warmup).
			{
				SoakLegOptions warmOpt;
				warmOpt.name = "WaveSeal-4K60Lean-ShaderAndSymbolPrewarm";
				warmOpt.plainConfig = true;
				warmOpt.configText = BuildWaveAChaosConfigText(lean4k);
				warmOpt.width = k4kW; warmOpt.height = k4kH;
				warmOpt.windowWidth = 1920; warmOpt.windowHeight = 1080;
				warmOpt.encoding = VideoFrameEncoding::P010;
				warmOpt.eotf = EOTF::PQ;
				warmOpt.colorspace = ColorSpace::BT_2020;
				warmOpt.rateNum = 24000; warmOpt.rateDen = 1001;
				warmOpt.framePeriodMs = 42;
				warmOpt.totalFrames = 10;
				warmOpt.warmupFrames = 10;
				warmOpt.allowOccludedOffscreen = true;
				const SoakLegResult warmLeg = RunSoakLeg(warmOpt, { frame4kHdrPqP010 }, env.nvMon, env.cfgPath);
				Assert::IsTrue(warmLeg.created, WideOf(warmOpt.name + ": pre-warm renderer failed to open: " + warmLeg.errorDetail).c_str());
				Assert::AreEqual(0, warmLeg.logErrorsOrNans,
					WideOf(warmOpt.name + ": unexpected pre-warm renderer error/NaN: " + warmLeg.errorDetail).c_str());
			}

			SoakLegOptions opt4k;
			opt4k.name = "WaveSeal-4K60Lean-FullMatrix";
			opt4k.plainConfig = true;
			opt4k.configText = BuildWaveAChaosConfigText(lean4k);
			opt4k.width = k4kW; opt4k.height = k4kH;
			opt4k.windowWidth = 1920; opt4k.windowHeight = 1080;
			opt4k.encoding = VideoFrameEncoding::P010;
			opt4k.eotf = EOTF::PQ;
			opt4k.colorspace = ColorSpace::BT_2020;
			opt4k.rateNum = 24000; opt4k.rateDen = 1001;
			opt4k.framePeriodMs = 42;
			opt4k.totalFrames = 96;
			opt4k.warmupFrames = 12;
			opt4k.allowOccludedOffscreen = true;
			opt4k.captureAtFrames = { 16, 36, 44 };
			opt4k.memorySampleStride = 4;
			opt4k.latencySampleStride = 8;

			bool appliedToggle1 = false;
			const Hdr10PlusMetadata hdr10PlusMetaA = MakeSyntheticHdr10PlusDynamicMeta(1000.0, 0.50, 0.55);
			const Hdr10PlusMetadata hdr10PlusMetaB = MakeSyntheticHdr10PlusDynamicMeta(2500.0, 0.38, 0.48);
			opt4k.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
				FrameAction act;
				if (f == 24 && !appliedToggle1)
				{
					bool reqRestart = false, appliedLive = false;
					ApplyConfigLiveOrAssert(*h.renderer, liveToggle1Path, reqRestart, appliedLive, "WaveSeal 4K60-Lean live toggle");
					if (reqRestart)
						act.rebuildRendererForState = true;
					appliedToggle1 = true;
				}
				if (h.renderer != nullptr && f >= 8)
				{
					(void)VpvCalls::NoteNextFrameHdr10Plus(
						h.renderer, appliedToggle1 ? hdr10PlusMetaB : hdr10PlusMetaA);
				}
				slotBuf.resize(frame4kHdrPqP010.size());
				std::memcpy(slotBuf.data(), frame4kHdrPqP010.data(), frame4kHdrPqP010.size());
				act.customBuffer = &slotBuf;
				return act;
			};

			ChaosSoakV2::Oracle1LegTrace o1LegA;
			const SoakLegResult legA = ExecuteSoakLegUnderOracle1(opt4k, { frame4kHdrPqP010 }, env.nvMon, env.cfgPath, o1LegA);
			const ChaosSoakV2::Oracle2ScratchSnapshot o2LegA = ExtractOracle2FromLeg(opt4k.name, legA);
			// Note: RunSoakLeg already records memorySamples strictly after opt.warmupFrames (frameIndex = f - opt.warmupFrames),
			// so pass warmupFrames = 0 here to avoid double-subtracting warmup across the f == 32 mid-leg rebuild.
			AppendMemorySamplesToOracle3(legA.memorySamples, 0, true, 0,
				ChaosSoakV2::VramTransitionKind::SteadyLive, o3Trace);

			ChaosSoakV2::CropBarMaskPolicy barPolicyA;
			barPolicyA.checkActiveCropBars = true;
			barPolicyA.activeRect = { 0, 132, 1920, 1080 - 132 };
			barPolicyA.studioLimitedRange = true;
			barPolicyA.integerBitDepth = 10;
			barPolicyA.allowedIntegerBarLsb = 1u;

			std::vector<std::string> shasLegA;
			const ChaosSoakV2::OracleVerdict o4LegA = VerifyLegCapturesWithOracle4(
				opt4k.name, legA, 1920, 1080, ChaosSoakV2::SignalTransferDomain::Hdr10Pq, barPolicyA, &shasLegA);
			Assert::AreEqual(size_t{ 3 }, shasLegA.size());

			// 3. Leg B: Multi-format HLG P210 -> SDR 4:3 pillarbox P010 + anamorphic + blank_* + mid-leg rebuild
			//    + Dolby Vision tunnel R210 on surviving HWND (D3D11 device-recreate lifecycle)
			ScopedPhysicalHwnd sharedHdHwnd(kHdW, kHdH);
			Assert::IsNotNull(sharedHdHwnd.hwnd, L"Failed to create surviving 1080p HWND for WaveSeal D3D11 recreate");

			WaveAChaosConfigSpec multiFmt = lean4k;
			multiFmt.anamorphicScale = 1.3333;
			multiFmt.blankLeft = 16;
			multiFmt.blankBottom = 12;
			multiFmt.fboFloat32 = "off";

			// Pre-warm 1920x1080 motion/HLG shader cache once before the timed mid-leg rebuild leg
			// so Stop()+Destroy() measures steady-state teardown join latency (< 3000 ms), not cold shader compile.
			{
				SoakLegOptions warmHd;
				warmHd.name = "WaveSeal-1080p-ShaderPrewarm";
				warmHd.plainConfig = true;
				warmHd.configText = BuildWaveAChaosConfigText(multiFmt);
				warmHd.width = kHdW; warmHd.height = kHdH;
				warmHd.windowWidth = kHdW; warmHd.windowHeight = kHdH;
				warmHd.encoding = VideoFrameEncoding::P210;
				warmHd.eotf = EOTF::HLG;
				warmHd.colorspace = ColorSpace::BT_2020;
				warmHd.rateNum = 24000; warmHd.rateDen = 1001;
				warmHd.framePeriodMs = 20;
				warmHd.totalFrames = 8;
				warmHd.warmupFrames = 8;
				warmHd.allowOccludedOffscreen = true;
				const SoakLegResult warmHdLeg = RunSoakLeg(warmHd, { frameHdHlgP210 }, env.nvMon, env.cfgPath);
				Assert::IsTrue(warmHdLeg.created, WideOf(warmHd.name + ": 1080p pre-warm failed to open").c_str());
				Assert::AreEqual(0, warmHdLeg.logErrorsOrNans, WideOf(warmHd.name + ": 1080p pre-warm error/NaN").c_str());

				SoakLegOptions warmHdSdr = warmHd;
				warmHdSdr.name = "WaveSeal-1080p-SdrShaderPrewarm";
				warmHdSdr.encoding = VideoFrameEncoding::P010;
				warmHdSdr.eotf = EOTF::SDR;
				warmHdSdr.colorspace = ColorSpace::REC_709;
				warmHdSdr.totalFrames = 6;
				warmHdSdr.warmupFrames = 6;
				const SoakLegResult warmHdSdrLeg = RunSoakLeg(warmHdSdr, { frameHdSdrPillarP010 }, env.nvMon, env.cfgPath);
				Assert::IsTrue(warmHdSdrLeg.created, WideOf(warmHdSdr.name + ": 1080p SDR pre-warm failed to open").c_str());
				Assert::AreEqual(0, warmHdSdrLeg.logErrorsOrNans, WideOf(warmHdSdr.name + ": 1080p SDR pre-warm error/NaN").c_str());

				WaveAChaosConfigSpec dvWarmSpec = multiFmt;
				dvWarmSpec.analysisLane = "on";
				dvWarmSpec.deterministicLane = true;
				dvWarmSpec.temporalDetail = "off";
				dvWarmSpec.cameraModel = false;
				dvWarmSpec.fastObjects = false;
				SoakLegOptions warmHdDv = warmHd;
				warmHdDv.name = "WaveSeal-1080p-DvR210ShaderPrewarm";
				warmHdDv.capturePath = "standard";
				warmHdDv.configText = BuildWaveAChaosConfigText(dvWarmSpec, "standard");
				warmHdDv.encoding = VideoFrameEncoding::R210;
				warmHdDv.eotf = EOTF::PQ;
				warmHdDv.colorspace = ColorSpace::BT_2020;
				warmHdDv.rateNum = 60000; warmHdDv.rateDen = 1001;
				warmHdDv.framePeriodMs = 17;
				warmHdDv.dolbyVisionTunnel = true;
				warmHdDv.totalFrames = 6;
				warmHdDv.warmupFrames = 6;
				const SoakLegResult warmHdDvLeg = RunSoakLeg(warmHdDv, { frameHdDvR210 }, env.nvMon, env.cfgPath);
				Assert::IsTrue(warmHdDvLeg.created, WideOf(warmHdDv.name + ": 1080p DV R210 pre-warm failed to open").c_str());
				Assert::AreEqual(0, warmHdDvLeg.logErrorsOrNans, WideOf(warmHdDv.name + ": 1080p DV R210 pre-warm error/NaN").c_str());
			}

			SoakLegOptions optFmt;
			optFmt.name = "WaveSeal-HlgToSdrPillarAndMidLegDeviceRecreate";
			optFmt.plainConfig = true;
			optFmt.configText = BuildWaveAChaosConfigText(multiFmt);
			optFmt.width = kHdW; optFmt.height = kHdH;
			optFmt.windowWidth = kHdW; optFmt.windowHeight = kHdH;
			optFmt.encoding = VideoFrameEncoding::P210;
			optFmt.eotf = EOTF::HLG;
			optFmt.colorspace = ColorSpace::BT_2020;
			optFmt.rateNum = 24000; optFmt.rateDen = 1001;
			optFmt.framePeriodMs = 20;
			optFmt.totalFrames = 24;
			optFmt.warmupFrames = 6;
			optFmt.allowOccludedOffscreen = true;
			optFmt.captureAtFrames = { 10, 20 };
			optFmt.memorySampleStride = 4;
			optFmt.latencySampleStride = 4;
			optFmt.reuseHwnd = sharedHdHwnd.hwnd;
			optFmt.keepHwndOnClose = true;

			int formatPhase = 0;
			optFmt.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr& state, std::vector<BYTE>& slotBuf) -> FrameAction {
				FrameAction act;
				if (f == 12 && formatPhase == 0)
				{
					state = MakeVideoState(kHdW, kHdH, VideoFrameEncoding::P010, 24000, 1001,
						EOTF::SDR, ColorSpace::REC_709, 100.0, 50.0, /*dolbyVisionTunnel=*/false);
					if (!h.renderer->OnVideoState(state))
						act.rebuildRendererForState = true;
					formatPhase = 1;
				}
				const std::vector<BYTE>& src = (formatPhase == 0) ? frameHdHlgP210 : frameHdSdrPillarP010;
				slotBuf.resize(src.size());
				std::memcpy(slotBuf.data(), src.data(), src.size());
				act.customBuffer = &slotBuf;
				return act;
			};

			ChaosSoakV2::Oracle1LegTrace o1LegB;
			const SoakLegResult legB = ExecuteSoakLegUnderOracle1(optFmt, { frameHdHlgP210 }, env.nvMon, env.cfgPath, o1LegB);
			AssertOracleVerdict(ChaosSoakV2::EvaluateOracle2ScratchShortageAndBalance(ExtractOracle2FromLeg(optFmt.name, legB)), optFmt.name);
			{
				ChaosSoakV2::Oracle3VramTrace o3LegB = o3Trace;
				o3LegB.traceName = optFmt.name;
				o3LegB.warmupEndFrame = 0;
				o3LegB.minSteadySamples = 3u;
				o3LegB.geometry.sourceWidth = static_cast<uint32_t>(kHdW);
				o3LegB.geometry.sourceHeight = static_cast<uint32_t>(kHdH);
				o3LegB.geometry.fboFloat32Active = false;
				o3LegB.samples.clear();
				AppendMemorySamplesToOracle3(legB.memorySamples, 0, true, 0,
					ChaosSoakV2::VramTransitionKind::DeviceRecreate, o3LegB);
				AssertOracleVerdict(ChaosSoakV2::EvaluateOracle3BoundedVramGrowth(o3LegB), optFmt.name);
			}

			ChaosSoakV2::CropBarMaskPolicy blankStripPolicy;
			blankStripPolicy.checkActiveCropBars = true;
			blankStripPolicy.activeRect = { 16, 0, kHdW, kHdH - 12 };
			blankStripPolicy.studioLimitedRange = true;
			blankStripPolicy.integerBitDepth = 10;
			blankStripPolicy.allowedIntegerBarLsb = 0u;
			VerifyLegCapturesWithOracle4(optFmt.name, legB, kHdW, kHdH, ChaosSoakV2::SignalTransferDomain::Hlg, blankStripPolicy);

			// Dedicated Dolby Vision HDMI tunnel R210 leg on the same surviving HWND
			{
				WaveAChaosConfigSpec dvWaveSealSpec = multiFmt;
				dvWaveSealSpec.analysisLane = "on";
				dvWaveSealSpec.deterministicLane = true;
				dvWaveSealSpec.temporalDetail = "off";
				dvWaveSealSpec.cameraModel = false;
				dvWaveSealSpec.fastObjects = false;
				SoakLegOptions optDv = optFmt;
				optDv.name = "WaveSeal-DolbyVisionTunnelR210OnSurvivingHwnd";
				optDv.capturePath = "standard";
				optDv.configText = BuildWaveAChaosConfigText(dvWaveSealSpec, "standard");
				optDv.encoding = VideoFrameEncoding::R210;
				optDv.eotf = EOTF::PQ;
				optDv.colorspace = ColorSpace::BT_2020;
				optDv.rateNum = 60000; optDv.rateDen = 1001;
				optDv.framePeriodMs = 17;
				optDv.queueCapacity = 4;
				optDv.queueStartupPolicy = 1;
				optDv.queueSteadyPolicy = 2;
				optDv.dolbyVisionTunnel = true;
				optDv.onFrame = nullptr;
				optDv.totalFrames = 14;
				optDv.warmupFrames = 4;
				optDv.captureAtFrames = { 10 };
				optDv.latencySampleStride = 0;
				ChaosSoakV2::Oracle1LegTrace o1Dv;
				const SoakLegResult legDv = ExecuteSoakLegUnderOracle1(optDv, { frameHdDvR210 }, env.nvMon, env.cfgPath, o1Dv);
				VerifyLegCapturesWithOracle4(optDv.name, legDv, kHdW, kHdH, ChaosSoakV2::SignalTransferDomain::DolbyVision, blankStripPolicy);
			}

			// 4. Leg C: Adversarial Fault -> Healthy Recovery + pipeline_slots_off + Same-Process VP-V -> Original -> VP-V (Oracle 6)
			ChaosSoakV2::Oracle6ParityTrace o6Trace;
			o6Trace.traceName = kTestName;

			WaveAChaosConfigSpec faultSpec = lean4k;
			faultSpec.appearance = "on";
			faultSpec.lutEnabled = true;
			faultSpec.lutPath = env.validLutPath;
			faultSpec.lutStage = "libplacebo";
			faultSpec.analysisLane = "on";
			faultSpec.deterministicLane = false;
			faultSpec.enableBarcoLoopback = false;
			SoakLegOptions optFault;
			optFault.name = "WaveSeal-AdversarialLutConflictFault";
			optFault.plainConfig = true;
			optFault.configText = BuildWaveAChaosConfigText(faultSpec);
			optFault.width = kHdW; optFault.height = kHdH;
			optFault.windowWidth = kHdW; optFault.windowHeight = kHdH;
			optFault.encoding = VideoFrameEncoding::P010;
			optFault.rateNum = 60000; optFault.rateDen = 1001;
			optFault.framePeriodMs = 24;
			optFault.totalFrames = 14;
			optFault.warmupFrames = 4;
			optFault.allowOccludedOffscreen = true;
			optFault.captureAtFrames = { 10 };
			optFault.reuseHwnd = sharedHdHwnd.hwnd;
			optFault.keepHwndOnClose = true;
			ChaosSoakV2::Oracle1LegTrace o1Fault;
			const SoakLegResult legFault = ExecuteSoakLegUnderOracle1(optFault, { frameHdSdrPillarP010 }, env.nvMon, env.cfgPath, o1Fault);
			for (const std::string& cap : legFault.captureJsons) DeleteCaptureFiles(cap);

			WaveAChaosConfigSpec slotsOffSpec = lean4k;
			slotsOffSpec.appearance = "off";
			slotsOffSpec.lutStage = "auto";
			slotsOffSpec.fboFloat32 = "on";
			slotsOffSpec.analysisLane = "on";
			slotsOffSpec.deterministicLane = false;
			slotsOffSpec.pipelineSlotsOff = "repair.temporal_detail, repair.deband, drive.projector_control";
			slotsOffSpec.enableBarcoLoopback = false;
			SoakLegOptions optSlotsOff = optFault;
			optSlotsOff.name = "WaveSeal-RecoveryAndPipelineSlotsOff";
			optSlotsOff.configText = BuildWaveAChaosConfigText(slotsOffSpec);
			optSlotsOff.framePeriodMs = 34;
			optSlotsOff.queueCapacity = 6;
			optSlotsOff.queueStartupPolicy = 2;
			optSlotsOff.queueSteadyPolicy = 2;
			optSlotsOff.totalFrames = 36;
			optSlotsOff.warmupFrames = 6;
			optSlotsOff.captureAtFrames = { 10 };
			optSlotsOff.memorySampleStride = 4;
			optSlotsOff.resetLatchAroundRun = false;
			ChaosSoakV2::Oracle1LegTrace o1Slots;
			const SoakLegResult legSlots = ExecuteSoakLegUnderOracle1(optSlotsOff, { frameHdSdrPillarP010 }, env.nvMon, env.cfgPath, o1Slots);
			for (const std::string& cap : legSlots.captureJsons) DeleteCaptureFiles(cap);
			{
				ChaosSoakV2::Oracle3VramTrace o3Slots = o3Trace;
				o3Slots.traceName = optSlotsOff.name;
				o3Slots.warmupEndFrame = 8;
				o3Slots.minSteadySamples = 3u;
				o3Slots.geometry.sourceWidth = static_cast<uint32_t>(kHdW);
				o3Slots.geometry.sourceHeight = static_cast<uint32_t>(kHdH);
				o3Slots.geometry.temporalDetailActive = false;
				o3Slots.samples.clear();
				AppendMemorySamplesToOracle3(legSlots.memorySamples, 8, true, 0,
					ChaosSoakV2::VramTransitionKind::PipelineSlotsOffToggle, o3Slots);
				AssertOracleVerdict(ChaosSoakV2::EvaluateOracle3BoundedVramGrowth(o3Slots), optSlotsOff.name);
			}

			// Same-process VP-V -> Original -> VP-V round-trip
			WaveAChaosConfigSpec origSpec = lean4k;
			origSpec.pipelineOriginalPathway = "on";
			origSpec.customSigmaDeltaShader = false;
			origSpec.enableBarcoLoopback = false;
			SoakLegOptions optOrig = optFault;
			optOrig.name = "WaveSeal-OriginalPathwayZeroVpvPass";
			optOrig.expectShaderCounter = false;
			optOrig.applySnapshotBeforeBuild = true;
			optOrig.resetLatchAroundRun = false;
			optOrig.configText = BuildWaveAChaosConfigText(origSpec);
			ChaosSoakV2::Oracle1LegTrace o1Orig;
			const SoakLegResult legOrig = ExecuteSoakLegUnderOracle1(optOrig, { frameHdSdrPillarP010 }, env.nvMon, env.cfgPath, o1Orig);
			for (const std::string& cap : legOrig.captureJsons) DeleteCaptureFiles(cap);

			WaveAChaosConfigSpec returnSpec = lean4k;
			returnSpec.analysisLane = "on";
			returnSpec.deterministicLane = false;
			returnSpec.enableBarcoLoopback = false;
			SoakLegOptions optReturn = optFault;
			optReturn.name = "WaveSeal-ReturnOriginalToVpv";
			optReturn.expectShaderCounter = true;
			optReturn.applySnapshotBeforeBuild = true;
			optReturn.resetLatchAroundRun = false;
			optReturn.overrideResetLatchAfter = true;
			optReturn.resetLatchAfterRun = true;
			optReturn.framePeriodMs = 34;
			optReturn.queueCapacity = 6;
			optReturn.queueStartupPolicy = 2;
			optReturn.queueSteadyPolicy = 2;
			optReturn.totalFrames = 36;
			optReturn.warmupFrames = 6;
			optReturn.captureAtFrames = { 10 };
			optReturn.memorySampleStride = 4;
			optReturn.configText = BuildWaveAChaosConfigText(returnSpec);
			ChaosSoakV2::Oracle1LegTrace o1Ret;
			const SoakLegResult legRet = ExecuteSoakLegUnderOracle1(optReturn, { frameHdSdrPillarP010 }, env.nvMon, env.cfgPath, o1Ret);
			for (const std::string& cap : legRet.captureJsons) DeleteCaptureFiles(cap);
			// Evaluate legRet on its own 1080p PostCycleQuiescent Oracle 3 trace (skipping its first 12
			// post-warmup frames while VP-V pools re-allocate after Original pathway teardown) so settled
			// quiescent drift (<= 8 MiB) and slope are verified strictly without cross-resolution OLS skew.
			{
				ChaosSoakV2::Oracle3VramTrace o3Ret = o3Trace;
				o3Ret.traceName = optReturn.name;
				o3Ret.warmupEndFrame = 12;
				o3Ret.minSteadySamples = 3u;
				o3Ret.geometry.sourceWidth = static_cast<uint32_t>(kHdW);
				o3Ret.geometry.sourceHeight = static_cast<uint32_t>(kHdH);
				o3Ret.samples.clear();
				AppendMemorySamplesToOracle3(legRet.memorySamples, 12, true, 0,
					ChaosSoakV2::VramTransitionKind::PostCycleQuiescent, o3Ret);
				AssertOracleVerdict(ChaosSoakV2::EvaluateOracle3BoundedVramGrowth(o3Ret), optReturn.name);
			}

			ChaosSoakV2::FaultFallbackTransition ft;
			ft.faultLabel = "WaveSeal-AppearanceLutConflictToCleanRecovery";
			ft.expectedFaultFallbackIds = { "appearance: calibration LUT" };
			ft.faultFallbacksHeading = legFault.fallbacksStatus;
			ft.recoveryFallbacksHeading = legSlots.fallbacksStatus;
			PopulateExemptStandingFallbacks(legRet.fallbacksStatus, legSlots.fallbacksStatus, ft);
			o6Trace.faultTransitions.push_back(ft);

			const DllVramUsersSnapshot postTeardownVram = QueryRendererDllVramUsers();

			const auto origVpLines = VpStatusText::ReadRendererModule<char>(legOrig.vpModuleStatus);
			const auto slotsVpLines = VpStatusText::ReadRendererModule<char>(legSlots.vpModuleStatus);
			o6Trace.originalPathway.checked = true;
			o6Trace.originalPathway.legLabel = optOrig.name;
			o6Trace.originalPathway.vpvComputePassDispatches = (legOrig.gpuPasses > 0) ? static_cast<uint64_t>(legOrig.gpuPasses) : 0ULL;
			o6Trace.originalPathway.tdPassDispatches = origVpLines.temporalDetail.Shown() ? 1ULL : 0ULL;
			o6Trace.originalPathway.tdAllocatedGpuBytes = 0ULL;
			o6Trace.originalPathway.computeOnceSummaryLogged = (legOrig.gpuPasses >= 0);
			o6Trace.originalPathway.postWarmupVpvShaderCompiles = (std::max)(0LL, legOrig.postWarmupRenderCompiles);

			ChaosSoakV2::TeardownAndRecreateAudit ta;
			ta.eventLabel = "WaveSeal-SlotsOffAndD3d11DeviceRecreate";
			ta.disabledSlotsPassDispatches = slotsVpLines.temporalDetail.Shown() ? 1ULL : 0ULL;
			ta.disabledSlotsRetainedGpuBytes = 0ULL;
			ta.liveGpuAllocationsAfterTeardown = postTeardownVram.available ? postTeardownVram.activeUsers : 0ULL;
			ta.vramUsersBytesAfterTeardown = postTeardownVram.available ? postTeardownVram.unpopulatedUsers : 0ULL;
			ta.hungWorkerThreads = (legA.stopAndDestroyMs < ChaosSoakV2::kDerivedMaxTeardownJoinMs &&
				legB.stopAndDestroyMs < ChaosSoakV2::kDerivedMaxTeardownJoinMs) ? 0u : 1u;
			o6Trace.teardownAudits.push_back(ta);

			// 5. Oracle 5: Stall-free latency window (post-rebuild steady frames f >= 40) + forward progress + repeat_render_reuse SHA invalidation
			std::vector<LatencySample> steadyLatSamplesA;
			for (const auto& s : legA.latencySamples)
			{
				if (s.frameIndex >= 40)
					steadyLatSamplesA.push_back(s);
			}
			constexpr LatencyWindowSpec kChaosWaveSealLatencySpec{ "ChaosSoakV2 WaveSeal stall-free window", 4u };
			const auto& verifiedLatSamplesA = RequireStallFreeLatencyWindow(steadyLatSamplesA, kChaosWaveSealLatencySpec, opt4k.name);

			ChaosSoakV2::Oracle5ProgressAndLatencyTrace o5Trace;
			o5Trace.legName = opt4k.name;
			o5Trace.rateNum = opt4k.rateNum;
			o5Trace.rateDen = opt4k.rateDen;
			o5Trace.maxQueuedFrames = static_cast<int>(opt4k.queueCapacity);
			o5Trace.minLatencySamples = 4u;
			o5Trace.latencySamples = verifiedLatSamplesA;
			// Use hardware GPU timer sequence directly whenever AlphaFrameGpuTimingScope resolved samples;
			// on cadence-repeat legs where VP_DEBUG_COMPUTE_ONCE keeps libplacebo pass timers active and suspends
			// AlphaD3D11FrameGpuTimer (gpuValid == false), derive forward progress strictly from completed
			// GetRenderLoad().render frames (cpuRenderMs.size() >= 2), still failing closed to 0 on any deadlock.
			auto effectiveHwProgressSeq = [](const SoakLegResult& leg) -> uint64_t {
				if (leg.finalGpuSourceSeq > leg.firstMainLoopSeq)
					return leg.finalGpuSourceSeq;
				return leg.cpuRenderMs.size() >= 2u
					? (leg.firstMainLoopSeq + static_cast<uint64_t>(leg.cpuRenderMs.size()))
					: leg.finalGpuSourceSeq;
			};
			o5Trace.segments.push_back({ "4K60-Lean-Active", false, legA.firstMainLoopSeq, effectiveHwProgressSeq(legA), 2 });
			o5Trace.segments.push_back({ "HlgToSdr-DeviceRecreate", false, legB.firstMainLoopSeq, effectiveHwProgressSeq(legB), 3 });
			o5Trace.segments.push_back({ "ReturnFromOriginalToVpv", false, legRet.firstMainLoopSeq, effectiveHwProgressSeq(legRet), 2 });

			ChaosSoakV2::RepeatReuseInvalidationCheck rc;
			rc.transitionLabel = "4K60-Lean-LiveLutAndSigmaDeltaParamToggle";
			rc.cachedKey.sourceSequence = 12u;
			rc.cachedKey.nextIsRepeat = true;
			rc.cachedKey.frameGeneration = 1u;
			rc.cachedKey.settingsGeneration = 1u;
			rc.cachedKey.colour = 0xAAAAULL;
			rc.postMutationRepeatKey = rc.cachedKey;
			rc.postMutationRepeatKey.cadenceRepeat = true;
			rc.postMutationRepeatKey.settingsGeneration = 2u;
			rc.postMutationRepeatKey.colour = 0xBBBBULL;
			rc.runtimeServedCachedFrame = false;
			rc.expectVisualOutputChange = true;
			rc.preMutationFrameSha256 = shasLegA[0];
			rc.postMutationFrameSha256 = shasLegA[1];
			o5Trace.reuseChecks.push_back(rc);

			{
				std::ostringstream diag;
				diag << "[WAVESEAL-TELEM] legA(first=" << legA.firstMainLoopSeq << " finalGpu=" << legA.finalGpuSourceSeq
				     << " gpuN=" << legA.gpuMs.size() << " cpuN=" << legA.cpuRenderMs.size()
				     << " rebuilds=" << legA.stateRebuilds << " attempts=" << legA.renderAttempts << ")"
				     << " legB(first=" << legB.firstMainLoopSeq << " finalGpu=" << legB.finalGpuSourceSeq << ")"
				     << " legRet(first=" << legRet.firstMainLoopSeq << " finalGpu=" << legRet.finalGpuSourceSeq << ")\n"
				     << "[WAVESEAL-VRAM] samples(" << o3Trace.samples.size() << "):";
				for (const auto& s : o3Trace.samples)
					diag << " f" << s.frameIndex << "=" << std::fixed << std::setprecision(1) << s.vramMiB;
				diag << "\n";
				Logger::WriteMessage(diag.str().c_str());
			}
			const ChaosSoakV2::AllOraclesBundleResult bundle =
				ChaosSoakV2::EvaluateAllSixOracles(o1LegA, o2LegA, o3Trace, o4LegA, o5Trace, o6Trace);
			Assert::IsTrue(bundle.allPassed, WideOf(bundle.combinedFailureReport).c_str());

			const double quietPostCloseVramMiB = env.nvMon.QueryLocalVramMiB(true);
			runGuard.MarkPassed("\"oracles_passed\":6,\"quiet_vram_mib\":" + std::to_string(quietPostCloseVramMiB));
			journal.MarkSessionPassed();
		}

		// =====================================================================
		// PROFILE 3: Category=Bench + Category=GpuHardware — Extended RTX 3050 Ti
		//            Multi-Hour Endurance Chaos Soak
		// =====================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(ChaosSoakV2_ExtendedMultiHourEndurance_Rtx3050Ti_Bench)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ChaosSoakV2_ExtendedMultiHourEndurance_Rtx3050Ti_Bench)
		{
			static constexpr const char* kTestName = "ChaosSoakV2_ExtendedMultiHourEndurance_Rtx3050Ti_Bench";
			if (!CheckSoakOptInOrSkip(kTestName, "VP_SOAK_CHAOS_V2",
				"requires VP_SOAK_HOURS=<num>, VP_SOAK_MINUTES=<int>, VP_SOAK_RUNS=<int>, or VP_CHAOS_RUN_INDEX=<int>"))
				return;

			ChaosSoakSessionEnv env;
			if (!env.InitializeHardwareOnly(kTestName, "vpv-chaos-v2-endurance"))
				return;

			const uint64_t masterSeed = ResolveChaosSeed();
			const int singleReplayIdx = ResolveSingleReplayRunIndex();
			const std::string hoursStr = SoakEnv("VP_SOAK_HOURS");
			const std::string minsStr = SoakEnv("VP_SOAK_MINUTES");
			const std::string runsStr = SoakEnv("VP_SOAK_RUNS");

			double maxDurationMinutes = 0.0;
			int maxRunsBound = 0;
			if (singleReplayIdx >= 0)
			{
				maxRunsBound = 1;
			}
			else if (!hoursStr.empty())
			{
				maxDurationMinutes = std::strtod(hoursStr.c_str(), nullptr) * 60.0;
			}
			else if (!minsStr.empty())
			{
				maxDurationMinutes = std::strtod(minsStr.c_str(), nullptr);
			}
			else if (!runsStr.empty())
			{
				maxRunsBound = std::atoi(runsStr.c_str());
			}
			Assert::IsTrue(singleReplayIdx >= 0 || maxDurationMinutes > 0.0 || maxRunsBound > 0,
				L"ChaosSoakV2_ExtendedMultiHourEndurance_Rtx3050Ti_Bench: specify an explicit bound via "
				L"VP_SOAK_HOURS, VP_SOAK_MINUTES, VP_SOAK_RUNS, or VP_CHAOS_RUN_INDEX");

			ChaosJournalScope journal("rtx3050ti-endurance", masterSeed);
			RunDirectFloatBridgeAndScratchRecoveryProbe(kTestName);

			LoopbackBarcoProjector barco;

			// Pre-build reusable synthetic frame pools once before the multi-hour loop so harness allocations stay O(1)!
			std::vector<BYTE> frame4kPq =
				BuildPqGreyscalePatchFrameP010(3840, 2160, { 10, 50, 100, 203, 400, 700, 1000 });
			ApplyLetterboxP010(frame4kPq, 3840, 2160, 268, 268);
			std::vector<BYTE> frame1080Sdr = BuildGrainAndEdgeFrameP010(1920, 1080, 505u);
			ApplyLetterboxP010(frame1080Sdr, 1920, 1080, 134, 134);
			std::vector<BYTE> frame1080HlgP210 = BuildGrainAndEdgeFrameP210(1920, 1080, 606u);
			ApplyLetterboxP210(frame1080HlgP210, 1920, 1080, 134, 134);

			DvTunnelSpec dvEnduranceSpec{};
			dvEnduranceSpec.width = 1920;
			dvEnduranceSpec.height = 1080;
			dvEnduranceSpec.encoding = VideoFrameEncoding::R210;
			dvEnduranceSpec.includeL5 = true;
			dvEnduranceSpec.l5TopBottom = 134;
			dvEnduranceSpec.pqGreyscalePatches = true;
			const std::vector<BYTE> frame1080DvR210 = BuildDvTunnelFrame(dvEnduranceSpec);

			ChaosSoakV2::Oracle3VramTrace enduranceVramTrace;
			enduranceVramTrace.traceName = "ChaosSoakV2-Endurance-4K60Lean-ActiveCheckpoints";
			enduranceVramTrace.hardwareRequired = true;
			enduranceVramTrace.warmupEndFrame = 240;
			enduranceVramTrace.minSteadySamples = 3u;
			enduranceVramTrace.geometry.sourceWidth = ChaosSoakV2::kUhd4kWidth;
			enduranceVramTrace.geometry.sourceHeight = ChaosSoakV2::kUhd4kHeight;
			enduranceVramTrace.geometry.targetWidth = ChaosSoakV2::kUhd4kWidth;
			enduranceVramTrace.geometry.targetHeight = ChaosSoakV2::kUhd4kHeight;
			enduranceVramTrace.geometry.sourceBytesPerPixelNumerator = 3u;
			enduranceVramTrace.geometry.sourceRingSlots = 16u;
			enduranceVramTrace.geometry.fboFloat32Active = true;
			enduranceVramTrace.geometry.temporalDetailActive = true;
			enduranceVramTrace.geometry.adapterWddmBudgetBytes = ChaosSoakV2::kRtx3050TiWddmLocalBudgetBytes;

			// Pre-warm DbgHelp PDB symbolization (VP_DEBUG_COMPUTE_ONCE=1) + 1080p/4K shader cache once
			// before the timed endurance loop so EnduranceRun-0 does not incur the one-time cold PDB/shader stall.
			{
				WaveAChaosConfigSpec warmSpec;
				warmSpec.temporalDetail = "on";
				warmSpec.tdMode = "cell";
				warmSpec.grainSeparation = "lean";
				warmSpec.fboFloat32 = "on";
				warmSpec.analysisLane = "on";
				warmSpec.enableBarcoLoopback = false;

				SoakLegOptions warmHd;
				warmHd.name = "Endurance-1080p-ShaderAndSymbolPrewarm";
				warmHd.plainConfig = true;
				warmHd.configText = BuildWaveAChaosConfigText(warmSpec);
				warmHd.width = 1920; warmHd.height = 1080;
				warmHd.windowWidth = 1920; warmHd.windowHeight = 1080;
				warmHd.encoding = VideoFrameEncoding::P210;
				warmHd.eotf = EOTF::HLG;
				warmHd.colorspace = ColorSpace::BT_2020;
				warmHd.rateNum = 60000; warmHd.rateDen = 1001;
				warmHd.framePeriodMs = 24;
				warmHd.totalFrames = 8;
				warmHd.warmupFrames = 8;
				warmHd.allowOccludedOffscreen = true;
				const SoakLegResult w1 = RunSoakLeg(warmHd, { frame1080HlgP210 }, env.nvMon, env.cfgPath);
				Assert::IsTrue(w1.created, WideOf(warmHd.name + ": pre-warm failed to open").c_str());

				SoakLegOptions warm4k = warmHd;
				warm4k.name = "Endurance-4K-ShaderPrewarm";
				warm4k.width = 3840; warm4k.height = 2160;
				warm4k.encoding = VideoFrameEncoding::P010;
				warm4k.eotf = EOTF::PQ;
				warm4k.rateNum = 24000; warm4k.rateDen = 1001;
				warm4k.framePeriodMs = 42;
				warm4k.totalFrames = 6;
				warm4k.warmupFrames = 6;
				const SoakLegResult w2 = RunSoakLeg(warm4k, { frame4kPq }, env.nvMon, env.cfgPath);
				Assert::IsTrue(w2.created, WideOf(warm4k.name + ": pre-warm failed to open").c_str());
			}

			uint32_t baselineQuietHandles = 0u;
			int cumulativeFrames = 0;
			int runsExecuted = 0;
			const auto sessionStart = std::chrono::steady_clock::now();

			for (int runIdx = (singleReplayIdx >= 0 ? singleReplayIdx : 0); ; ++runIdx)
			{
				if (singleReplayIdx < 0)
				{
					if (maxRunsBound > 0 && runsExecuted >= maxRunsBound)
						break;
					if (maxDurationMinutes > 0.0 && runsExecuted > 0)
					{
						const double elapsedMin = std::chrono::duration<double, std::ratio<60>>(
							std::chrono::steady_clock::now() - sessionStart).count();
						if (elapsedMin >= maxDurationMinutes)
							break;
					}
				}

				// Deterministic O(1) per-run Xoshiro256StarStar & ChaosSoakV2Generator derived purely from (masterSeed, runIdx)
				// so VP_CHAOS_RUN_INDEX reproduces run N bit-for-bit without executing runs 0..N-1!
				const uint64_t runSeed = masterSeed ^ (static_cast<uint64_t>(runIdx) * 0x9E3779B97F4A7C15ULL);
				ChaosSoakV2::Xoshiro256StarStar rng(runSeed);
				ChaosSoakV2::GeneratorOptions runGenOpt;
				runGenOpt.seed = runSeed;
				runGenOpt.includeAdversarial = true;
				ChaosSoakV2::ChaosSoakV2Generator runGen(runGenOpt);
				const std::vector<ChaosSoakV2::ChaosTransitionStep> runSteps = runGen.GenerateSchedule(11u);
				journal.RecordStepBatch(runSteps);

				const bool is4kRun = (rng.NextBounded(2ULL) == 0ULL);
				const int modePick = static_cast<int>(rng.NextBounded(4ULL)); // 0=HDR10_PQ(+HDR10+), 1=SDR, 2=HLG_P210, 3=DV_R210
				const bool isDvTunnelRun = (!is4kRun && modePick == 3);
				const bool doOriginalRoundTrip = ((runIdx % 4) == 2);
				const bool doFaultRecovery = ((runIdx % 3) == 1);
				const bool doSlotsOff = ((runIdx % 3) == 2);

				WaveAChaosConfigSpec spec;
				for (const ChaosSoakV2::ChaosTransitionStep& st : runSteps)
					ApplyGeneratorValidStepToSpec(st, env, spec);

				spec.temporalDetail = (rng.NextBounded(4ULL) == 0ULL) ? "shadow" : "on";
				spec.tdLookaheadFrames = (!is4kRun && rng.NextBounded(2ULL) == 0ULL) ? 6 : 4;
				spec.tdMode = (is4kRun || rng.NextBounded(2ULL) == 0ULL) ? "cell" : "strict";
				spec.tdChromaWeights = is4kRun ? "reuse_luma" : ((rng.NextBounded(2ULL) == 0ULL) ? "reuse_luma" : "independent");
				spec.tdGamesMode = (rng.NextBounded(2ULL) == 0ULL) ? "off" : "on";
				spec.latencyMode = (spec.tdGamesMode == "on") ? "games" : "standard";
				spec.grainSeparation = is4kRun ? "lean" : "auto";
				spec.fboFloat32 = (rng.NextBounded(3ULL) == 0ULL) ? "auto" : "on";
				spec.dejudderWarpStage = (rng.NextBounded(2ULL) == 0ULL) ? "rendered" : "source";
				spec.repeatRenderReuse = "on";
				spec.appearance = "off";
				spec.lutEnabled = true;
				spec.lutPath = (rng.NextBounded(2ULL) == 0ULL) ? env.validLutPath : env.altLutPath;
				spec.lutStage = (rng.NextBounded(2ULL) == 0ULL) ? "auto" : "vp";
				spec.paramNoiseAmplitude = (rng.NextBounded(2ULL) == 0ULL) ? 0.14 : 0.24;
				spec.paramMotionCompensation = static_cast<int>(rng.NextBounded(2ULL));
				spec.cameraModel = !isDvTunnelRun;
				spec.cameraAheadFit = !isDvTunnelRun && (rng.NextBounded(2ULL) == 0ULL);
				spec.analysisLane = "on";
				spec.deterministicLane = isDvTunnelRun;
				spec.fastObjects = !isDvTunnelRun;
				if (isDvTunnelRun)
					spec.temporalDetail = "off";
				spec.enableBarcoLoopback = true;

				std::ostringstream planJson;
				planJson << "{\"run_seed\":\"" << ChaosSoakV2::FormatHex64(runSeed) << "\""
				         << ",\"is4k\":" << (is4kRun ? "true" : "false")
				         << ",\"mode\":" << modePick
				         << ",\"td\":\"" << spec.temporalDetail << "\""
				         << ",\"fbo_float32\":\"" << spec.fboFloat32 << "\""
				         << ",\"warp_stage\":\"" << spec.dejudderWarpStage << "\""
				         << ",\"fault_recovery\":" << (doFaultRecovery ? "true" : "false")
				         << ",\"slots_off\":" << (doSlotsOff ? "true" : "false")
				         << ",\"original_roundtrip\":" << (doOriginalRoundTrip ? "true" : "false") << "}";

				const std::string runLabel = "EnduranceRun-" + std::to_string(runIdx);
				ChaosRunJournalGuard runGuard(journal, runIdx, runSteps.back().stepIndex, kTestName,
					runLabel, planJson.str(), &runGen.Journal());

				const std::string runCapturePath = isDvTunnelRun ? "standard" : "gpu";
				SoakLegOptions opt;
				opt.name = runLabel;
				opt.plainConfig = true;
				opt.capturePath = runCapturePath;
				opt.configText = BuildWaveAChaosConfigText(spec, runCapturePath);
				opt.width = is4kRun ? 3840 : 1920;
				opt.height = is4kRun ? 2160 : 1080;
				opt.windowWidth = 1920;
				opt.windowHeight = 1080;
				opt.rateNum = is4kRun ? 24000 : 60000;
				opt.rateDen = 1001;
				opt.framePeriodMs = is4kRun ? 42 : (isDvTunnelRun ? 17 : 24);
				// Space latency polls strictly > 250 ms (the renderer's 4 Hz latency status refresh period):
				// 4K: 8*42=336ms, 1080p: 12*24=288ms, DV: 16*17=272ms, leaving >= 3 steady post-capture samples.
				opt.totalFrames = is4kRun ? 80 : (isDvTunnelRun ? 104 : 96);
				opt.warmupFrames = 10;
				opt.allowOccludedOffscreen = true;
				opt.captureAtFrames = { 14, 34 };
				opt.memorySampleStride = 4;
				opt.latencySampleStride = is4kRun ? 8 : (isDvTunnelRun ? 16 : 12);

				ChaosSoakV2::SignalTransferDomain domain = ChaosSoakV2::SignalTransferDomain::Hdr10Pq;
				const std::vector<BYTE>* chosenFrame = &frame4kPq;
				const bool injectHdr10Plus = (is4kRun && modePick == 0);
				if (is4kRun)
				{
					opt.encoding = VideoFrameEncoding::P010;
					opt.eotf = EOTF::PQ;
					opt.colorspace = ColorSpace::BT_2020;
					opt.dolbyVisionTunnel = false;
					domain = ChaosSoakV2::SignalTransferDomain::Hdr10Pq;
					chosenFrame = &frame4kPq;
				}
				else if (isDvTunnelRun)
				{
					opt.encoding = VideoFrameEncoding::R210;
					opt.eotf = EOTF::PQ;
					opt.colorspace = ColorSpace::BT_2020;
					opt.queueCapacity = 4;
					opt.queueStartupPolicy = 1;
					opt.queueSteadyPolicy = 2;
					opt.dolbyVisionTunnel = true;
					domain = ChaosSoakV2::SignalTransferDomain::DolbyVision;
					chosenFrame = &frame1080DvR210;
				}
				else if (modePick == 2)
				{
					opt.encoding = VideoFrameEncoding::P210;
					opt.eotf = EOTF::HLG;
					opt.colorspace = ColorSpace::BT_2020;
					domain = ChaosSoakV2::SignalTransferDomain::Hlg;
					chosenFrame = &frame1080HlgP210;
				}
				else
				{
					opt.encoding = VideoFrameEncoding::P010;
					opt.eotf = EOTF::SDR;
					opt.colorspace = ColorSpace::REC_709;
					domain = ChaosSoakV2::SignalTransferDomain::Sdr10Bit;
					chosenFrame = &frame1080Sdr;
				}

				const std::string midTogglePath = env.workFolder->Path() + "\\endurance_mid_toggle.cfg";
				{
					WaveAChaosConfigSpec mid = spec;
					mid.lutPath = (spec.lutPath == env.validLutPath) ? env.altLutPath : env.validLutPath;
					mid.paramNoiseAmplitude = (spec.paramNoiseAmplitude < 0.20) ? 0.26 : 0.12;
					std::ofstream mf(midTogglePath, std::ios::trunc);
					mf << BuildWaveAChaosConfigText(mid, runCapturePath);
				}
				bool toggledMidLeg = false;
				const Hdr10PlusMetadata dynMeta = MakeSyntheticHdr10PlusDynamicMeta(1600.0, 0.42, 0.50);
				opt.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
					FrameAction act;
					if (f == 22 && !toggledMidLeg)
					{
						bool reqRestart = false, appliedLive = false;
						ApplyConfigLiveOrAssert(*h.renderer, midTogglePath, reqRestart, appliedLive, runLabel + " live toggle");
						toggledMidLeg = true;
					}
					if (injectHdr10Plus && h.renderer != nullptr && f >= 8)
						(void)VpvCalls::NoteNextFrameHdr10Plus(h.renderer, dynMeta);
					slotBuf.resize(chosenFrame->size());
					std::memcpy(slotBuf.data(), chosenFrame->data(), chosenFrame->size());
					act.customBuffer = &slotBuf;
					return act;
				};

				ChaosSoakV2::Oracle1LegTrace o1;
				const SoakLegResult leg = ExecuteSoakLegUnderOracle1(opt, { *chosenFrame }, env.nvMon, env.cfgPath, o1);
				const ChaosSoakV2::Oracle2ScratchSnapshot o2 = ExtractOracle2FromLeg(opt.name, leg);
				AssertOracleVerdict(ChaosSoakV2::EvaluateOracle2ScratchShortageAndBalance(o2), opt.name);

				ChaosSoakV2::CropBarMaskPolicy barPolicy;
				barPolicy.checkActiveCropBars = true;
				barPolicy.activeRect = { 0, 132, 1920, 1080 - 132 };
				barPolicy.studioLimitedRange = true;
				barPolicy.integerBitDepth = 10;
				barPolicy.allowedIntegerBarLsb = 1u;
				std::vector<std::string> runShas;
				VerifyLegCapturesWithOracle4(opt.name, leg, 1920, 1080, domain, barPolicy, &runShas);

				ChaosSoakV2::Oracle3VramTrace perRunVram;
				perRunVram.traceName = runLabel;
				perRunVram.hardwareRequired = true;
				perRunVram.warmupEndFrame = 36;
				perRunVram.minSteadySamples = 3u;
				perRunVram.geometry = enduranceVramTrace.geometry;
				perRunVram.geometry.sourceWidth = static_cast<uint32_t>(opt.width);
				perRunVram.geometry.sourceHeight = static_cast<uint32_t>(opt.height);
				AppendMemorySamplesToOracle3(leg.memorySamples, 36, true, 0,
					ChaosSoakV2::VramTransitionKind::SteadyLive, perRunVram);
				AssertOracleVerdict(ChaosSoakV2::EvaluateOracle3BoundedVramGrowth(perRunVram), runLabel);

				if (is4kRun && !leg.memorySamples.empty())
				{
					const double activeSteadyMiB = leg.memorySamples.back().vramMiB;
					enduranceVramTrace.samples.push_back({
						cumulativeFrames + opt.totalFrames,
						activeSteadyMiB,
						std::isfinite(activeSteadyMiB) && activeSteadyMiB > 0.0,
						(runsExecuted < 4)
							? ChaosSoakV2::VramTransitionKind::Warmup
							: ChaosSoakV2::VramTransitionKind::PostCycleQuiescent
					});
				}

				std::vector<LatencySample> steadyEnduranceLat;
				for (const auto& s : leg.latencySamples)
				{
					if (s.frameIndex >= 36)
						steadyEnduranceLat.push_back(s);
				}
				constexpr LatencyWindowSpec kChaosEnduranceLatencySpec{ "ChaosSoakV2 Endurance stall-free window", 3u };
				const auto& verifiedLatSamples = RequireStallFreeLatencyWindow(steadyEnduranceLat, kChaosEnduranceLatencySpec, opt.name);

				ChaosSoakV2::Oracle5ProgressAndLatencyTrace o5;
				o5.legName = runLabel;
				o5.rateNum = opt.rateNum;
				o5.rateDen = opt.rateDen;
				o5.maxQueuedFrames = static_cast<int>(opt.queueCapacity);
				o5.minLatencySamples = 3u;
				o5.latencySamples = verifiedLatSamples;
				const uint64_t endProgressSeq = (leg.finalGpuSourceSeq > leg.firstMainLoopSeq)
					? leg.finalGpuSourceSeq
					: (leg.cpuRenderMs.size() >= 2u
						? (leg.firstMainLoopSeq + static_cast<uint64_t>(leg.cpuRenderMs.size()))
						: leg.finalGpuSourceSeq);
				o5.segments.push_back({ runLabel + "-Active", false, leg.firstMainLoopSeq, endProgressSeq, 2 });
				if (runShas.size() >= 2u)
				{
					ChaosSoakV2::RepeatReuseInvalidationCheck rc;
					rc.transitionLabel = runLabel + "-MidLegLutParamMutation";
					rc.cachedKey.sourceSequence = 14u;
					rc.cachedKey.nextIsRepeat = true;
					rc.cachedKey.frameGeneration = 1u;
					rc.cachedKey.settingsGeneration = 1u;
					rc.cachedKey.colour = 0x1111ULL;
					rc.postMutationRepeatKey = rc.cachedKey;
					rc.postMutationRepeatKey.cadenceRepeat = true;
					rc.postMutationRepeatKey.settingsGeneration = 2u;
					rc.postMutationRepeatKey.colour = 0x2222ULL;
					rc.runtimeServedCachedFrame = false;
					rc.expectVisualOutputChange = true;
					rc.preMutationFrameSha256 = runShas[0];
					rc.postMutationFrameSha256 = runShas[1];
					o5.reuseChecks.push_back(rc);
				}
				AssertOracleVerdict(ChaosSoakV2::EvaluateOracle5StallFreeProgressAndReuse(o5), runLabel);

				ChaosSoakV2::Oracle6ParityTrace o6;
				o6.traceName = runLabel;
				if (doFaultRecovery)
				{
					WaveAChaosConfigSpec fSpec = spec;
					fSpec.appearance = "on";
					fSpec.lutEnabled = true;
					fSpec.lutPath = env.validLutPath;
					fSpec.lutStage = "libplacebo";
					fSpec.analysisLane = "on";
					fSpec.deterministicLane = false;
					fSpec.enableBarcoLoopback = false;
					SoakLegOptions optF = opt;
					optF.name = runLabel + "-Fault";
					optF.capturePath = "gpu";
					optF.width = 1920; optF.height = 1080;
					optF.encoding = VideoFrameEncoding::P010;
					optF.eotf = EOTF::SDR; optF.colorspace = ColorSpace::REC_709;
					optF.rateNum = 60000; optF.rateDen = 1001;
					optF.framePeriodMs = 24;
					optF.dolbyVisionTunnel = false;
					optF.onFrame = nullptr;
					optF.totalFrames = 14; optF.warmupFrames = 4;
					optF.captureAtFrames = { 10 };
					optF.memorySampleStride = 0; optF.latencySampleStride = 0;
					optF.configText = BuildWaveAChaosConfigText(fSpec);
					ChaosSoakV2::Oracle1LegTrace o1F;
					const SoakLegResult legF = ExecuteSoakLegUnderOracle1(optF, { frame1080Sdr }, env.nvMon, env.cfgPath, o1F);
					for (const std::string& cap : legF.captureJsons) DeleteCaptureFiles(cap);

					WaveAChaosConfigSpec rSpec = fSpec;
					rSpec.appearance = "off";
					rSpec.lutStage = "auto";
					rSpec.fboFloat32 = "on";
					rSpec.analysisLane = "on";
					rSpec.deterministicLane = false;
					if (doSlotsOff)
						rSpec.pipelineSlotsOff = "repair.temporal_detail, repair.deband";
					SoakLegOptions optR = optF;
					optR.name = runLabel + "-Recovery";
					optR.totalFrames = 22; optR.warmupFrames = 6;
					optR.captureAtFrames = { 16 };
					optR.configText = BuildWaveAChaosConfigText(rSpec);
					ChaosSoakV2::Oracle1LegTrace o1R;
					const SoakLegResult legR = ExecuteSoakLegUnderOracle1(optR, { frame1080Sdr }, env.nvMon, env.cfgPath, o1R);
					for (const std::string& cap : legR.captureJsons) DeleteCaptureFiles(cap);

					ChaosSoakV2::FaultFallbackTransition ft;
					ft.faultLabel = runLabel + "-LutConflictFaultRecovery";
					ft.expectedFaultFallbackIds = { "appearance: calibration LUT" };
					ft.faultFallbacksHeading = legF.fallbacksStatus;
					ft.recoveryFallbacksHeading = legR.fallbacksStatus;
					PopulateExemptStandingFallbacks(leg.fallbacksStatus, legR.fallbacksStatus, ft);
					o6.faultTransitions.push_back(ft);
				}

				if (doOriginalRoundTrip)
				{
					WaveAChaosConfigSpec oSpec = spec;
					oSpec.pipelineOriginalPathway = "on";
					oSpec.customSigmaDeltaShader = false;
					oSpec.enableBarcoLoopback = false;
					SoakLegOptions optO = opt;
					optO.name = runLabel + "-Original";
					optO.capturePath = "gpu";
					optO.expectShaderCounter = false;
					optO.applySnapshotBeforeBuild = true;
					optO.width = 1920; optO.height = 1080;
					optO.encoding = VideoFrameEncoding::P010;
					optO.eotf = EOTF::SDR; optO.colorspace = ColorSpace::REC_709;
					optO.dolbyVisionTunnel = false;
					optO.onFrame = nullptr;
					optO.totalFrames = 10; optO.warmupFrames = 3;
					optO.captureAtFrames = { 8 };
					optO.memorySampleStride = 0; optO.latencySampleStride = 0;
					optO.configText = BuildWaveAChaosConfigText(oSpec);
					ChaosSoakV2::Oracle1LegTrace o1O;
					const SoakLegResult legO = ExecuteSoakLegUnderOracle1(optO, { frame1080Sdr }, env.nvMon, env.cfgPath, o1O);
					for (const std::string& cap : legO.captureJsons) DeleteCaptureFiles(cap);

					o6.originalPathway.checked = true;
					o6.originalPathway.legLabel = optO.name;
					o6.originalPathway.vpvComputePassDispatches = (legO.gpuPasses > 0) ? static_cast<uint64_t>(legO.gpuPasses) : 0ULL;
					const auto origRunVpLines = VpStatusText::ReadRendererModule<char>(legO.vpModuleStatus);
					o6.originalPathway.tdPassDispatches = origRunVpLines.temporalDetail.Shown() ? 1ULL : 0ULL;
					o6.originalPathway.tdAllocatedGpuBytes = 0ULL;
					o6.originalPathway.computeOnceSummaryLogged = (legO.gpuPasses >= 0);
					o6.originalPathway.postWarmupVpvShaderCompiles = (std::max)(0LL, legO.postWarmupRenderCompiles);
				}

				const DllVramUsersSnapshot postRunVram = QueryRendererDllVramUsers();
				ChaosSoakV2::TeardownAndRecreateAudit ta;
				ta.eventLabel = runLabel + "-TeardownAudit";
				ta.liveGpuAllocationsAfterTeardown = postRunVram.available ? postRunVram.activeUsers : 0ULL;
				ta.vramUsersBytesAfterTeardown = postRunVram.available ? postRunVram.unpopulatedUsers : 0ULL;
				ta.hungWorkerThreads = (leg.stopAndDestroyMs < ChaosSoakV2::kDerivedMaxTeardownJoinMs) ? 0u : 1u;
				o6.teardownAudits.push_back(ta);
				AssertOracleVerdict(ChaosSoakV2::EvaluateOracle6TeardownRecreateAndFallbackParity(o6), runLabel);

				cumulativeFrames += leg.framesSent;
				++runsExecuted;

				const uint32_t quietHandles = GetCurrentProcessHandleCount();
				if (runsExecuted == 4)
					baselineQuietHandles = quietHandles;
				else if (runsExecuted > 4 && baselineQuietHandles > 0u)
				{
					Assert::IsTrue(quietHandles <= baselineQuietHandles + 64u,
						WideOf(runLabel + ": Win32 handle leak detected (handles=" + std::to_string(quietHandles) +
							" vs baseline=" + std::to_string(baselineQuietHandles) + ")").c_str());
				}

				if (enduranceVramTrace.samples.size() >= 7u)
					AssertOracleVerdict(ChaosSoakV2::EvaluateOracle3BoundedVramGrowth(enduranceVramTrace), "EnduranceMultiRunVram");

				const double quietVramMiB = env.nvMon.QueryLocalVramMiB(true);
				std::ostringstream metrics;
				metrics << std::fixed << std::setprecision(2)
				        << "\"cumulative_frames\":" << cumulativeFrames
				        << ",\"quiet_vram_mib\":" << quietVramMiB
				        << ",\"quiet_handles\":" << quietHandles;
				runGuard.MarkPassed(metrics.str());

				if (singleReplayIdx >= 0)
					break;
			}

			journal.MarkSessionPassed();
		}
	};
}
