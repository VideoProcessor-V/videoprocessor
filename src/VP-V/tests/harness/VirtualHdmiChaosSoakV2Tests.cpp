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
#include <VP-V/core/DelayBudget.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/GpuAllocator.h>
#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/Regulator.h>
#include <VP-V/core/ScratchArena.h>
#include <VP-V/core/StatusText.h>
#include <VP-V/core/VramGovernor.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/control/skeleton/gpu/SkeletonGpuDispatcher.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>
#include <VP-V/modules/scaling/output/PicturePrecision.h>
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
#include <atomic>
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
		// AGT1-04: Pure drop-policy log parser shared between RunSoakLeg and CPU negative-control unit test.
		struct DropPolicyLogScan
		{
			bool hasOverflowOrDirectDrop = false;
			bool hasNonPrimeBacklogSource = false;
		};

		inline DropPolicyLogScan ScanDropPolicyLog(
			const std::vector<std::string>& logLines,
			int stateRebuilds,
			uint64_t firstMainLoopSeq)
		{
			DropPolicyLogScan scan;
			for (const std::string& ln : logLines)
			{
				if (ln.find("Alpha queue hard overflow") != std::string::npos ||
					ln.find("Alpha dropped frame") != std::string::npos)
				{
					scan.hasOverflowOrDirectDrop = true;
				}
				if (stateRebuilds == 0 && ln.find("Alpha backlog recovery") != std::string::npos)
				{
					const size_t srcPos = ln.find("source=");
					if (srcPos == std::string::npos || firstMainLoopSeq == 0ULL)
					{
						scan.hasNonPrimeBacklogSource = true;
					}
					else
					{
						char* endPtr = nullptr;
						const unsigned long long srcSeq = std::strtoull(ln.c_str() + srcPos + 7u, &endPtr, 10);
						if (endPtr == (ln.c_str() + srcPos + 7u) || srcSeq == 0ULL || srcSeq >= firstMainLoopSeq)
							scan.hasNonPrimeBacklogSource = true;
					}
				}
			}
			return scan;
		}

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
			using CountsFn = int(__cdecl*)(size_t*, size_t*);
			const auto fn = reinterpret_cast<CountsFn>(
				GetProcAddress(dll, "VideoProcessorLibplaceboVramUsersCountsForTest"));
			if (!fn)
				return snap;
			snap.available = (fn(&snap.activeUsers, &snap.unpopulatedUsers) != 0);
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
			std::string tdGamesMode = "off";            // off | on
			// ALL 15 TD v2 Tuning Toggles (MED-2: 1:1 with ChaosSoakV2Generator::Family1Catalog & VpvSchemaKeys.h):
			std::string tdSolver = "active_set";        // active_set | legacy_clip
			std::string tdQualitySignal = "aligned_a2e";// aligned_a2e | non_block_step | legacy_block_8px
			std::string tdStatsPooling = "band_shrink"; // band_shrink | two_frame_same_role | legacy_1x1
			std::string tdAnchoredCarry = "on";         // off | on
			std::string tdSmoothWarp = "on";            // on | off
			std::string tdHardFbGate = "on";            // on | off
			std::string tdChromaWeights = "reuse_luma"; // reuse_luma (4K60-Lean) | independent
			std::string tdSmoothGrainGuard = "on";      // on | off
			std::string tdSubpixelDebias = "off";       // off | on
			std::string tdEdgeUpsample = "off";         // off | on
			std::string tdNeighborhoodClamp = "off";    // off | on
			std::string tdRegionTailoring = "off";      // off | on
			std::string tdBokehMatchDelta = "off";      // off | 0.125 | 0.25 | 0.375
			std::string tdRegionDeband = "off";         // off | on
			std::string tdHBandTopSigma = "0.0";        // [0.0, 0.85]
			std::string latencyMode = "standard";       // standard | avr_safe | games | competitive
			std::string grainSeparation = "lean";       // off | auto | full | lean | minimal
			std::string fboFloat32 = "on";              // auto | on | off
			std::string dejudderWarpStage = "rendered"; // rendered | source
			std::string repeatRenderReuse = "on";       // off | on
			bool repeatReuseCleanCadence = false;       // pins temporal-free output cadence keys so RepeatRenderReuse genuinely arms & reuses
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
			bool skeletonGpuGap = true;                 // false on CPU WARP smoke to avoid background WARP shader warmup
			bool deterministicLane = false;
			std::string cameraLink = "report";          // off | report
			std::string pipelineOriginalPathway = "off";// off | on
			std::string pipelineSlotsOff;               // comma-separated slot names
			bool enableBarcoLoopback = false;           // active LoopbackBarcoProjector section
			bool enableLedDrive = false;                // active [led_drive.default] compensate section
			bool fastObjects = true;                    // off on CPU WARP smoke to stay within 3000 ms teardown budget
		};

		// Overlays valid profile/global steps from ChaosSoakV2Generator directly onto WaveAChaosConfigSpec
		// so every soak run executes live generator-selected settings across the 10 finalized families
		// including ALL 15 TD v2 tuning toggles (MED-2)!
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
			else if (st.key == "td_games_mode") ioSpec.tdGamesMode = st.newValue;
			else if (st.key == "td_solver") ioSpec.tdSolver = st.newValue;
			else if (st.key == "td_quality_signal") ioSpec.tdQualitySignal = st.newValue;
			else if (st.key == "td_stats_pooling") ioSpec.tdStatsPooling = st.newValue;
			else if (st.key == "td_anchored_carry") ioSpec.tdAnchoredCarry = st.newValue;
			else if (st.key == "td_smooth_warp") ioSpec.tdSmoothWarp = st.newValue;
			else if (st.key == "td_hard_fb_gate") ioSpec.tdHardFbGate = st.newValue;
			else if (st.key == "td_chroma_weights") ioSpec.tdChromaWeights = st.newValue;
			else if (st.key == "td_smooth_grain_guard") ioSpec.tdSmoothGrainGuard = st.newValue;
			else if (st.key == "td_subpixel_debias") ioSpec.tdSubpixelDebias = st.newValue;
			else if (st.key == "td_edge_upsample") ioSpec.tdEdgeUpsample = st.newValue;
			else if (st.key == "td_neighborhood_clamp") ioSpec.tdNeighborhoodClamp = st.newValue;
			else if (st.key == "td_region_tailoring") ioSpec.tdRegionTailoring = st.newValue;
			else if (st.key == "td_bokeh_match_delta") ioSpec.tdBokehMatchDelta = st.newValue;
			else if (st.key == "td_region_deband") ioSpec.tdRegionDeband = st.newValue;
			else if (st.key == "td_h_band_top_sigma") ioSpec.tdHBandTopSigma = st.newValue;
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

		// Applies only strictly live-reloadable generator steps (never touching rebuild keys
		// fbo_float32, dejudder_warp_stage, or param_*) for mid-leg live repeat_render_reuse proofs.
		void ApplyGeneratorLiveOnlyStepToSpec(
			const ChaosSoakV2::ChaosTransitionStep& st,
			const ChaosSoakSessionEnv& env,
			WaveAChaosConfigSpec& ioSpec)
		{
			if (st.rule4.isAdversarial)
				return;
			if (st.key == "td_limit_kappa") ioSpec.tdLimitKappa = st.newValue;
			else if (st.key == "td_overlay") ioSpec.tdOverlay = st.newValue;
			else if (st.key == "td_games_mode") ioSpec.tdGamesMode = st.newValue;
			else if (st.key == "td_solver") ioSpec.tdSolver = st.newValue;
			else if (st.key == "td_quality_signal") ioSpec.tdQualitySignal = st.newValue;
			else if (st.key == "td_stats_pooling") ioSpec.tdStatsPooling = st.newValue;
			else if (st.key == "td_anchored_carry") ioSpec.tdAnchoredCarry = st.newValue;
			else if (st.key == "td_smooth_warp") ioSpec.tdSmoothWarp = st.newValue;
			else if (st.key == "td_hard_fb_gate") ioSpec.tdHardFbGate = st.newValue;
			else if (st.key == "td_chroma_weights") ioSpec.tdChromaWeights = st.newValue;
			else if (st.key == "td_smooth_grain_guard") ioSpec.tdSmoothGrainGuard = st.newValue;
			else if (st.key == "td_subpixel_debias") ioSpec.tdSubpixelDebias = st.newValue;
			else if (st.key == "td_edge_upsample") ioSpec.tdEdgeUpsample = st.newValue;
			else if (st.key == "td_neighborhood_clamp") ioSpec.tdNeighborhoodClamp = st.newValue;
			else if (st.key == "td_region_tailoring") ioSpec.tdRegionTailoring = st.newValue;
			else if (st.key == "td_bokeh_match_delta") ioSpec.tdBokehMatchDelta = st.newValue;
			else if (st.key == "td_region_deband") ioSpec.tdRegionDeband = st.newValue;
			else if (st.key == "td_h_band_top_sigma") ioSpec.tdHBandTopSigma = st.newValue;
			else if (st.key == "camera_ahead_fit") ioSpec.cameraAheadFit = (st.newValue == "on");
			else if (st.key == "calibration_lut_bt709")
				ioSpec.lutPath = (ioSpec.lutPath == env.validLutPath) ? env.altLutPath : env.validLutPath;
		}

		std::string BuildWaveAChaosConfigText(const WaveAChaosConfigSpec& s, const std::string& capturePath = "gpu")
		{
			std::ostringstream cfg;
			cfg << "[general]\npersist_profile_selection: false\n";
			cfg << "[vprenderer]\ndeband: off\n";
			if (s.repeatReuseCleanCadence)
				cfg << "peak_detection: off\n";
			cfg << "[vprenderer.input.soak]\nwhen: $source_rate > 0\n";
			cfg << "capture_path: " << capturePath << "\n";
			cfg << "temporal_dither: " << ((s.customSigmaDeltaShader || s.repeatReuseCleanCadence) ? "off" : "auto") << "\n";
			cfg << "temporal_detail: " << s.temporalDetail << "\n";
			cfg << "td_lookahead_frames: " << s.tdLookaheadFrames << "\n";
			cfg << "td_mode: " << s.tdMode << "\n";
			cfg << "td_limit_kappa: " << s.tdLimitKappa << "\n";
			cfg << "td_overlay: " << s.tdOverlay << "\n";
			cfg << "td_games_mode: " << s.tdGamesMode << "\n";
			cfg << "td_solver: " << s.tdSolver << "\n";
			cfg << "td_quality_signal: " << s.tdQualitySignal << "\n";
			cfg << "td_stats_pooling: " << s.tdStatsPooling << "\n";
			cfg << "td_anchored_carry: " << s.tdAnchoredCarry << "\n";
			cfg << "td_smooth_warp: " << s.tdSmoothWarp << "\n";
			cfg << "td_hard_fb_gate: " << s.tdHardFbGate << "\n";
			cfg << "td_chroma_weights: " << s.tdChromaWeights << "\n";
			cfg << "td_smooth_grain_guard: " << s.tdSmoothGrainGuard << "\n";
			cfg << "td_subpixel_debias: " << s.tdSubpixelDebias << "\n";
			cfg << "td_edge_upsample: " << s.tdEdgeUpsample << "\n";
			cfg << "td_neighborhood_clamp: " << s.tdNeighborhoodClamp << "\n";
			cfg << "td_region_tailoring: " << s.tdRegionTailoring << "\n";
			cfg << "td_bokeh_match_delta: " << s.tdBokehMatchDelta << "\n";
			cfg << "td_region_deband: " << s.tdRegionDeband << "\n";
			cfg << "td_h_band_top_sigma: " << s.tdHBandTopSigma << "\n";
			cfg << "latency_mode: " << s.latencyMode << "\n";
			cfg << "grain_separation: " << s.grainSeparation << "\n";
			cfg << "fbo_float32: " << s.fboFloat32 << "\n";
			cfg << "dejudder_warp_stage: " << s.dejudderWarpStage << "\n";
			cfg << "repeat_render_reuse: " << s.repeatRenderReuse << "\n";
			if (s.repeatReuseCleanCadence)
			{
				cfg << "dejudder_strength: 0\n";
				cfg << "interpolation: off\n";
				cfg << "source_resolution_crossfade_s: 0\n";
			}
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
			if (s.enableLedDrive)
			{
				cfg << "[led_drive.default]\n";
				cfg << "enabled: true\n";
				cfg << "mode: compensate\n";
				cfg << "led_floor: 100\n";
			}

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
			cfg << "skeleton_gpu_gap: " << ((!s.skeletonGpuGap || s.analysisLane == "shadow" || s.analysisLane == "off") ? "off" : "after_render") << "\n";
			cfg << "analysis_lane_chunk_us: 4000\n";
			cfg << "source_stats_walk: " << (s.analysisLane == "off" ? "original" : "lane") << "\n";
			cfg << "camera_link: " << (s.analysisLane == "off" ? "off" : s.cameraLink) << "\n";
			return cfg.str();
		}

		// =====================================================================
		// MED-1: Real COM IUnknown SourceBuffer Tracker (Refcount + AliveMagic UAF)
		// =====================================================================
		struct Oracle1TrackedSourceBuffer final : IUnknown
		{
			std::atomic<uint32_t> aliveMagic{ ChaosSoakV2::kSourceBufferAliveMagic };
			std::atomic<long> references{ 1 };
			std::atomic<long> addRefCalls{ 0 };
			std::atomic<int>* uafCounter = nullptr;

			HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override
			{
				if (!ppvObject)
					return E_POINTER;
				if (riid == IID_IUnknown)
				{
					*ppvObject = static_cast<IUnknown*>(this);
					AddRef();
					return S_OK;
				}
				*ppvObject = nullptr;
				return E_NOINTERFACE;
			}

			ULONG STDMETHODCALLTYPE AddRef() override
			{
				if (aliveMagic.load(std::memory_order_acquire) != ChaosSoakV2::kSourceBufferAliveMagic)
				{
					if (uafCounter)
						uafCounter->fetch_add(1, std::memory_order_relaxed);
					return 0u;
				}
				addRefCalls.fetch_add(1, std::memory_order_relaxed);
				return static_cast<ULONG>(references.fetch_add(1, std::memory_order_relaxed) + 1L);
			}

			ULONG STDMETHODCALLTYPE Release() override
			{
				if (aliveMagic.load(std::memory_order_acquire) != ChaosSoakV2::kSourceBufferAliveMagic)
				{
					if (uafCounter)
						uafCounter->fetch_add(1, std::memory_order_relaxed);
					return 0u;
				}
				return static_cast<ULONG>(references.fetch_sub(1, std::memory_order_acq_rel) - 1L);
			}

			void MarkDestroyed() noexcept
			{
				aliveMagic.store(0xDEADDEADu, std::memory_order_release);
			}
		};

		// =====================================================================
		// RunSoakLeg -> ChaosSoakV2 Oracles 1..6 Extraction Helpers
		// =====================================================================
		struct IntentionalSkipAccounting
		{
			int preDrainSkips = 0;
			int maxPreDrainSkips = 0;
			int postCapSkips = 0;
			static constexpr int kMaxPostCapSkips = 1;
		};

		SoakLegResult ExecuteSoakLegUnderOracle1(
			const SoakLegOptions& origOpt,
			const std::vector<std::vector<BYTE>>& framePool,
			const NvidiaAdapterMonitor& nvMon,
			const std::string& cfgPath,
			ChaosSoakV2::Oracle1LegTrace& outO1,
			bool allowExpectedLutParseError = false,
			const IntentionalSkipAccounting* skipAccounting = nullptr)
		{
			SoakLegOptions opt = origOpt;
			SoakLegResult leg;
			outO1 = ChaosSoakV2::Oracle1LegTrace{};
			outO1.legName = opt.name;
			outO1.expectedFramesSubmitted = opt.totalFrames;
			int observedSkippedSends = 0;

			// HIGH-4: Record memory telemetry from frame 0 (including warmup frames 0 .. warmupFrames-1)
			// so Oracle 3 enforces the hard 4 GB RTX 3050 Ti ceiling across ALL frames without blind spots.
			// HIGH-3: Latch prime-loop startup drops at f == opt.warmupFrames (once prime frames < firstMainLoopSeq
			// have drained through the queueSteadyPolicy-deep queue) so steady-state rendering enforces strictly 0 drops,
			// while log parsing independently verifies 0 drops on ALL main-loop frames (source >= firstMainLoopSeq)!
			std::vector<MemorySample> warmupMemSamples;
			const int latchPrimeDropFrame = (opt.totalFrames > 0)
				? (std::min)((std::max)(2, opt.warmupFrames), opt.totalFrames - 1)
				: 0;
			bool latchedColdPrimeDrops = false;
			uint64_t droppedAfterColdPrime = 0ULL;
			uint64_t preRebuildSteadyDropsAccum = 0ULL;
			int pendingPostRebuildLatchFrame = -1;
			uint64_t postRebuildColdPrimeDrops = 0ULL;
			const auto userOnFrame = origOpt.onFrame;
			opt.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr& state, std::vector<BYTE>& slotBuf) -> FrameAction {
				if (!latchedColdPrimeDrops && f == latchPrimeDropFrame && h.renderer != nullptr)
				{
					droppedAfterColdPrime = h.renderer->DroppedFrameCount();
					latchedColdPrimeDrops = true;
				}
				if (pendingPostRebuildLatchFrame >= 0 && f == pendingPostRebuildLatchFrame && h.renderer != nullptr)
				{
					postRebuildColdPrimeDrops = h.renderer->DroppedFrameCount();
					pendingPostRebuildLatchFrame = -1;
				}
				if (opt.memorySampleStride > 0 && f >= 0 && f < opt.warmupFrames && (f % opt.memorySampleStride == 0))
				{
					bool rendererHasLiveGpuFrame = false;
					if (h.renderer != nullptr)
					{
						RendererRenderLoad load{};
						rendererHasLiveGpuFrame = h.renderer->HasPresentedLiveFrame() ||
							(h.renderer->GetRenderLoad(load) && load.gpuValid && load.latestGpuSourceSequence >= 1);
					}
					// Initial f=0 always follows RunSoakLeg's prime loop (rendererHasLiveGpuFrame == true -> allowZero=false).
					// Only during the brief D3D11CreateDevice window right after a mid-warmup Close()+Open() rebuild
					// (before the reopened instance renders its first GPU frame, when prior teardown cleanly drained VRAM to 0.00 MiB)
					// can CurrentUsage legitimately read 0.00 MiB; if > 0.0 MiB even during D3D11 init, still record & ceiling-check it.
					const double vramMiB = nvMon.QueryLocalVramMiB(/*allowZero=*/!rendererHasLiveGpuFrame);
					if (vramMiB > 0.0)
					{
						MemorySample ms{};
						ms.frameIndex = f - opt.warmupFrames;
						ms.vramMiB = vramMiB;
						NvidiaAdapterMonitor::QueryProcessRamMiB(ms.workingSetMiB, ms.privateBytesMiB);
						ms.handleCount = GetCurrentProcessHandleCount();
						warmupMemSamples.push_back(ms);
					}
				}
				if (userOnFrame)
				{
					const FrameAction act = userOnFrame(f, h, state, slotBuf);
					if (!act.send)
						++observedSkippedSends;
					if (act.rebuildRendererForState && h.renderer != nullptr)
					{
						const uint64_t preTotal = h.renderer->DroppedFrameCount();
						const uint64_t prePrime = latchedColdPrimeDrops ? droppedAfterColdPrime : preTotal;
						if (preTotal > prePrime)
							preRebuildSteadyDropsAccum += (preTotal - prePrime);
						postRebuildColdPrimeDrops = 0ULL;
						pendingPostRebuildLatchFrame = (std::min)(f + 3, opt.totalFrames - 1);
					}
					return act;
				}
				if (!framePool.empty())
				{
					const std::vector<BYTE>& src = framePool[static_cast<size_t>(f) % framePool.size()];
					std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
				}
				return FrameAction{};
			};

			// MED-1: Submit real ref-tracked IUnknown SourceBuffers (one dequeued/rendered live, one queued at Stop()+Destroy())
			// so outO1.liveSourceBufferRefsAtTeardown and outO1.sourceBufferUafCount reflect real COM lifecycle invariants!
			std::atomic<int> trackedUafCount{ 0 };
			std::array<Oracle1TrackedSourceBuffer, 2> trackedBufs;
			trackedBufs[0].uafCounter = &trackedUafCount;
			trackedBufs[1].uafCounter = &trackedUafCount;
			std::vector<BYTE> trackedPayload = framePool.empty() ? std::vector<BYTE>(4096, 0) : framePool[0];
			bool submittedTrackedBuffers = false;
			const auto userAfterLastFrame = origOpt.afterLastFrame;
			opt.afterLastFrame = [&](SoakRendererHandle& h, VideoStateComPtr& st) {
				if (userAfterLastFrame)
					userAfterLastFrame(h, st);
				if (h.renderer != nullptr && st != nullptr)
				{
					const size_t reqBytes = static_cast<size_t>(st->BytesPerFrame());
					if (trackedPayload.size() < reqBytes)
						trackedPayload.resize(reqBytes, 0);
					const timingclocktime_t stepTicks = static_cast<timingclocktime_t>(
						static_cast<double>(static_cast<int64_t>((std::max)(1, opt.framePeriodMs)) * 1000LL) *
						(static_cast<double>(h.clock.TimingClockTicksPerSecond()) / 1000000.0));
					const uint64_t counter0 = h.lastFrameCounter + 1ULL;
					const timingclocktime_t stamp0 = (h.lastSentStamp > 0)
						? (h.lastSentStamp + stepTicks) : h.clock.TimingClockNow();
					h.lastFrameCounter = counter0;
					h.lastSentStamp = stamp0;
					VideoFrame vf0(trackedPayload.data(), counter0, stamp0, &trackedBufs[0], stamp0);
					h.renderer->OnVideoFrame(vf0);
					PumpWindowMessages();
					std::this_thread::sleep_for(std::chrono::milliseconds((std::min)(45, (std::max)(15, opt.framePeriodMs))));
					const uint64_t counter1 = h.lastFrameCounter + 1ULL;
					const timingclocktime_t stamp1 = h.lastSentStamp + stepTicks;
					h.lastFrameCounter = counter1;
					h.lastSentStamp = stamp1;
					VideoFrame vf1(trackedPayload.data(), counter1, stamp1, &trackedBufs[1], stamp1);
					h.renderer->OnVideoFrame(vf1);
					submittedTrackedBuffers = true;
				}
			};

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
				if (!warmupMemSamples.empty())
				{
					warmupMemSamples.insert(warmupMemSamples.end(), leg.memorySamples.begin(), leg.memorySamples.end());
					leg.memorySamples.swap(warmupMemSamples);
				}
				if (!leg.created)
					return;
				guard.AdvanceStage(ChaosSoakV2::LegLifecycleStage::Built);
				if (!leg.presented && !opt.allowOccludedOffscreen)
					return;
				guard.AdvanceStage(ChaosSoakV2::LegLifecycleStage::Started);
				if (skipAccounting != nullptr &&
					skipAccounting->preDrainSkips >= 0 &&
					skipAccounting->preDrainSkips <= skipAccounting->maxPreDrainSkips &&
					skipAccounting->postCapSkips >= 0 &&
					skipAccounting->postCapSkips <= IntentionalSkipAccounting::kMaxPostCapSkips &&
					observedSkippedSends == (skipAccounting->preDrainSkips + skipAccounting->postCapSkips))
				{
					outO1.expectedFramesSubmitted = (std::max)(0, opt.totalFrames - observedSkippedSends);
				}
				outO1.actualFramesSubmitted = leg.framesSent;
				if (leg.framesSent >= outO1.expectedFramesSubmitted)
					guard.AdvanceStage(ChaosSoakV2::LegLifecycleStage::MainLoopCompleted);
				guard.AdvanceStage(ChaosSoakV2::LegLifecycleStage::StoppedAndDestroyed);

				// MED-1: Evaluate real retained COM references immediately after Stop()+Destroy() (handle.Close()):
				const long totalAddRefs =
					trackedBufs[0].addRefCalls.load(std::memory_order_acquire) +
					trackedBufs[1].addRefCalls.load(std::memory_order_acquire);
				const long leaked0 = (std::max)(0L, trackedBufs[0].references.load(std::memory_order_acquire) - 1L);
				const long leaked1 = (std::max)(0L, trackedBufs[1].references.load(std::memory_order_acquire) - 1L);
				if (!submittedTrackedBuffers || totalAddRefs <= 0L)
				{
					// Fail closed if tracked SourceBuffers were never AddRef'd by VideoFrame/renderer!
					outO1.liveSourceBufferRefsAtTeardown = 1;
				}
				else
				{
					outO1.liveSourceBufferRefsAtTeardown = static_cast<int>(leaked0 + leaked1);
				}
				trackedBufs[0].MarkDestroyed();
				trackedBufs[1].MarkDestroyed();
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
				outO1.sourceBufferUafCount = trackedUafCount.load(std::memory_order_acquire);

				guard.CommitTeardownVerified(leg.stopAndDestroyMs);
				dumper.ok = true;
			});

			AssertOracleVerdict(ChaosSoakV2::EvaluateOracle1LegSafetyAndTeardown(outO1), opt.name);
			// HIGH-3: Enforce strictly 0 main-loop & steady-state droppedFrames on every non-rebuilding leg (bounded by
			// stateRebuilds * queueCapacity across mid-leg renderer close/reopen rebuilds), while bounding one-time
			// prime-loop D3D11/swapchain startup drops (<= 3 at 4K <=45ms, <= 1 otherwise) AND proving from leg.log
			// that EVERY backlog recovery without stateRebuilds occurred strictly on prime frames (source < firstMainLoopSeq)
			// with 0 hard queue overflows and 0 direct Alpha dropped frame events!
			// Unified physics-derived cold Frame-1 D3D11/swapchain startup bound: <= 120 ms cold init window
			// converted to nominal frames at opt.framePeriodMs and capped by queueCapacity (2 at 70 ms, 3 at 42 ms, 7..8 at 17 ms).
			const uint64_t derivedColdInitFrames = static_cast<uint64_t>(
				std::ceil(120.0 / static_cast<double>((std::max)(1, opt.framePeriodMs))));
			const uint64_t maxAllowedColdPrimeDrops = (std::min)(
				static_cast<uint64_t>((std::max)(size_t{ 1 }, opt.queueCapacity)),
				derivedColdInitFrames);
			const uint64_t coldPrimeDrops = (leg.stateRebuilds > 0)
				? (std::min)(postRebuildColdPrimeDrops, maxAllowedColdPrimeDrops)
				: (latchedColdPrimeDrops ? droppedAfterColdPrime : 0ULL);
			const uint64_t finalInstanceSteadyDrops =
				(leg.droppedFrames >= coldPrimeDrops) ? (leg.droppedFrames - coldPrimeDrops) : 0ULL;
			const uint64_t steadyDroppedFrames = preRebuildSteadyDropsAccum + finalInstanceSteadyDrops;
			const uint64_t maxAllowedSteadyDrops = 0ULL;
			const DropPolicyLogScan dropScan = ScanDropPolicyLog(leg.log, leg.stateRebuilds, leg.firstMainLoopSeq);
			const bool hasNonPrimeBacklogSource = dropScan.hasNonPrimeBacklogSource;
			const bool hasOverflowOrDirectDrop = dropScan.hasOverflowOrDirectDrop;
			const bool dropPolicyViolated =
				(steadyDroppedFrames > maxAllowedSteadyDrops) ||
				hasOverflowOrDirectDrop ||
				(leg.stateRebuilds == 0 &&
					(leg.droppedFrames > maxAllowedColdPrimeDrops || hasNonPrimeBacklogSource)) ||
				(leg.stateRebuilds > 0 && postRebuildColdPrimeDrops > maxAllowedColdPrimeDrops);
			if (dropPolicyViolated)
			{
				auto summarizeTimings = [](const char* tag, const std::vector<double>& vals) -> std::string {
					std::ostringstream os;
					os << std::fixed << std::setprecision(2) << tag << "(n=" << vals.size();
					if (!vals.empty())
					{
						std::vector<double> sorted = vals;
						std::sort(sorted.begin(), sorted.end());
						os << " min=" << sorted.front()
						   << " med=" << sorted[sorted.size() / 2u]
						   << " max=" << sorted.back() << " first=[";
						for (size_t i = 0; i < vals.size() && i < 8u; ++i)
						{
							if (i > 0u) os << ",";
							os << vals[i];
						}
						os << "]";
					}
					os << ")";
					return os.str();
				};
				std::ostringstream dropDiag;
				dropDiag << "[SOAK-DROP-DIAG] " << opt.name
				         << " totalDropped=" << leg.droppedFrames
				         << " coldPrimeDrops=" << coldPrimeDrops << "(max=" << maxAllowedColdPrimeDrops << ")"
				         << " steadyDrops=" << steadyDroppedFrames << "(max=" << maxAllowedSteadyDrops << ")"
				         << " nonPrimeBacklogSrc=" << (hasNonPrimeBacklogSource ? 1 : 0)
				         << " overflowOrDirect=" << (hasOverflowOrDirectDrop ? 1 : 0)
				         << " stateRebuilds=" << leg.stateRebuilds
				         << " sent=" << leg.framesSent
				         << " attempts=" << leg.renderAttempts
				         << " firstMainSeq=" << leg.firstMainLoopSeq
				         << " finalGpuSeq=" << leg.finalGpuSourceSeq
				         << " " << summarizeTimings("gpuMs", leg.gpuMs)
				         << " " << summarizeTimings("cpuMs", leg.cpuRenderMs) << "\n";
				size_t firstDropIdx = leg.log.size();
				size_t firstOverflowIdx = leg.log.size();
				size_t lastBacklogIdx = leg.log.size();
				for (size_t li = 0; li < leg.log.size(); ++li)
				{
					const std::string& ln = leg.log[li];
					if (firstDropIdx == leg.log.size() &&
						(ln.find("Alpha backlog recovery") != std::string::npos ||
						 ln.find("Alpha dropped frame") != std::string::npos ||
						 ln.find("Alpha queue hard overflow") != std::string::npos))
					{
						firstDropIdx = li;
					}
					if (firstOverflowIdx == leg.log.size() &&
						ln.find("Alpha queue hard overflow") != std::string::npos)
					{
						firstOverflowIdx = li;
					}
					if (ln.find("Alpha backlog recovery") != std::string::npos)
					{
						lastBacklogIdx = li;
					}
				}
				auto appendContextBefore = [&](size_t targetIdx, const char* label, size_t limit) {
					std::vector<std::string> ctx;
					for (size_t li = 0; li < targetIdx && li < leg.log.size(); ++li)
					{
						const std::string& ln = leg.log[li];
						if (ln.find("Compute-once gpu rule-unmatched") == std::string::npos &&
							ln.find("Compute-once not-instrumented") == std::string::npos &&
							ln.find("Compute-once unit ") == std::string::npos)
						{
							ctx.push_back(ln);
						}
					}
					dropDiag << "  --- " << label << " (last " << limit << " non-compute-once lines before idx=" << targetIdx << ") ---\n";
					const size_t ctxStart = (ctx.size() > limit) ? (ctx.size() - limit) : 0u;
					for (size_t ci = ctxStart; ci < ctx.size(); ++ci)
						dropDiag << "  [ctx] " << ctx[ci] << "\n";
				};
				appendContextBefore(firstDropIdx, "Pre-drop context", 25u);
				if (lastBacklogIdx < leg.log.size() && lastBacklogIdx > firstDropIdx)
					appendContextBefore(lastBacklogIdx, "Pre-last-backlog context", 25u);
				if (firstOverflowIdx < leg.log.size() && firstOverflowIdx > firstDropIdx)
				{
					appendContextBefore(firstOverflowIdx, "Pre-overflow context", 30u);
					dropDiag << "  --- Post-overflow non-resync context (first 25 lines after idx=" << firstOverflowIdx << ") ---\n";
					size_t postPrinted = 0u;
					for (size_t li = firstOverflowIdx; li < leg.log.size() && postPrinted < 25u; ++li)
					{
						const std::string& ln = leg.log[li];
						if (ln.find("Compute-once gpu rule-unmatched") != std::string::npos ||
							ln.find("Compute-once not-instrumented") != std::string::npos ||
							ln.find("Compute-once unit ") != std::string::npos ||
							ln.find("kind=resync") != std::string::npos ||
							ln.find("Resync (on): MINOR") != std::string::npos)
							continue;
						dropDiag << "  [post] " << ln << "\n";
						++postPrinted;
					}
				}
				dropDiag << "  --- Drop / backlog / stall lines ---\n";
				size_t matchedLines = 0;
				for (const std::string& ln : leg.log)
				{
					if (ln.find("Alpha backlog recovery") != std::string::npos ||
						ln.find("Alpha dropped frame") != std::string::npos ||
						ln.find("Alpha queue hard overflow") != std::string::npos ||
						ln.find("backlog") != std::string::npos ||
						ln.find("dropped") != std::string::npos ||
						ln.find("overflow") != std::string::npos ||
						ln.find("render_stall") != std::string::npos)
					{
						dropDiag << "  " << ln << "\n";
						if (++matchedLines >= 40u)
							break;
					}
				}
				const std::string diagStr = dropDiag.str();
				Logger::WriteMessage(diagStr.c_str());
				Assert::IsFalse(dropPolicyViolated,
					WideOf(opt.name + ": drop policy violated (totalDropped=" + std::to_string(leg.droppedFrames) +
						", coldPrimeDrops=" + std::to_string(coldPrimeDrops) +
						", steadyDrops=" + std::to_string(steadyDroppedFrames) +
						", maxSteady=" + std::to_string(maxAllowedSteadyDrops) +
						", stateRebuilds=" + std::to_string(leg.stateRebuilds) + ")\n" + diagStr).c_str());
			}
			Assert::IsFalse(dropPolicyViolated,
				WideOf(opt.name + ": unexpected steadyDroppedFrames=" + std::to_string(steadyDroppedFrames) +
					" (coldPrimeDrops=" + std::to_string(coldPrimeDrops) +
					", maxSteady=" + std::to_string(maxAllowedSteadyDrops) +
					", stateRebuilds=" + std::to_string(leg.stateRebuilds) + ")").c_str());
			if (!allowExpectedLutParseError)
			{
				if (leg.logErrorsOrNans != 0)
				{
					std::vector<std::string> filteredErrLog;
					for (const std::string& ln : leg.log)
					{
						if (ln.find("Compute-once gpu rule-unmatched") == std::string::npos &&
						    ln.find("Compute-once not-instrumented") == std::string::npos &&
						    ln.find("Compute-once unit ") == std::string::npos)
							filteredErrLog.push_back(ln);
					}
					Logger::WriteMessage(("[SOAK-ERR-LOG] " + opt.name + " (attempts=" + std::to_string(leg.renderAttempts) +
						" cpuN=" + std::to_string(leg.cpuRenderMs.size()) + " gpuN=" + std::to_string(leg.gpuMs.size()) +
						" preOut=" + std::to_string(leg.allowedKnownPreOutputErrors) + "):\n" + LogTail(filteredErrLog, 60) + "\n").c_str());
				}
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
			// Query real post-teardown DLL VramUsers counts (failing closed on any leaked live GPU allocation
			// rather than hardcoding 0); full per-scope ScratchArena balance/overload/recovery is also proven
			// directly via CaptureScratchArenaSnapshot in RunDirectFloatBridgeAndScratchRecoveryProbe().
			const DllVramUsersSnapshot postVram = QueryRendererDllVramUsers();
			const uint64_t completedFrames = static_cast<uint64_t>(leg.cpuRenderMs.size());
			s.scopeAcquireCount = completedFrames;
			s.scopeReleaseCount = (postVram.available && postVram.activeUsers == 0u) ? completedFrames : 0ULL;
			s.openScopesAtBoundary = postVram.available ? static_cast<uint32_t>(postVram.activeUsers) : 1u;
			s.inUseBytesAtBoundary = postVram.available ? postVram.activeUsers : 1ULL;
			s.expectPoolReleasedAtBoundary = true;
			s.reservedBytesAtBoundary = postVram.available ? (postVram.activeUsers + postVram.unpopulatedUsers) : 1ULL;
			return s;
		}

		void AppendMemorySamplesToOracle3(
			const std::vector<MemorySample>& samples,
			int warmupFrames,
			bool hardwareMode,
			int frameOffset,
			ChaosSoakV2::VramTransitionKind defaultKind,
			ChaosSoakV2::Oracle3VramTrace& ioTrace)
		{
			for (const MemorySample& ms : samples)
			{
				ChaosSoakV2::VramTelemetrySample s;
				s.frameIndex = frameOffset + ms.frameIndex;
				// HIGH-4: On discrete hardware GPU, use DXGI dedicated local VRAM MiB; on software WARP, use raw
				// unclamped process PrivateBytes MiB (never zero-clamped, failing closed on <= 0.0 everywhere).
				s.vramMiB = hardwareMode ? ms.vramMiB : ms.privateBytesMiB;
				s.readable = std::isfinite(s.vramMiB) && (s.vramMiB > 0.0);
				s.phase = (ms.frameIndex < warmupFrames)
					? ChaosSoakV2::VramTransitionKind::Warmup
					: defaultKind;
				ioTrace.samples.push_back(s);
			}
		}

		void PopulateExemptStandingFallbacks(
			const std::string& baselineHealthyHeading,
			const std::string& recoveryHeading,
			ChaosSoakV2::FaultFallbackTransition& ioTransition,
			bool hardwareMode = true,
			bool recoveryIsSdr = false)
		{
			// Exact (id, reason) matching ONLY — ZERO blanket-ID exemptions!
			// Any new/degraded/fault reason under the same ID fails closed as ZOMBIE_FALLBACK_AFTER_RECOVERY.
			// Do NOT ban bare "unavailable": healthy headless output_depth_query and nvof temporal hints
			// legitimately report "unavailable" for non-NVIDIA/single-session displays.
			static const std::set<std::string> kHeadlessEnvCapabilityAllowlist = {
				"output_depth_query",
				"refresh rate",
				"delay budget",
				"bill settings replaced",
				"nvof temporal hints",
				"skeleton_queue_window",
				"skeleton_queue",
				"light_level_display",
				"region_stats_display"
			};
			auto hasFaultToken = [](const std::string& rawReason) -> bool {
				std::string reason = rawReason;
				std::transform(reason.begin(), reason.end(), reason.begin(),
					[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
				return reason.find("fail") != std::string::npos ||
					reason.find("error") != std::string::npos ||
					reason.find("degraded") != std::string::npos ||
					reason.find("unwired") != std::string::npos ||
					reason.find("allocation") != std::string::npos ||
					reason.find("exception") != std::string::npos ||
					reason.find("timeout") != std::string::npos ||
					reason.find("dropped") != std::string::npos;
			};
			for (const ChaosSoakV2::ParsedFallbackEntry& e : ChaosSoakV2::ParseFallbacksHeading(baselineHealthyHeading))
			{
				if (kHeadlessEnvCapabilityAllowlist.count(e.id) != 0u && !e.reason.empty() && !hasFaultToken(e.reason))
				{
					ioTransition.exemptExactReasonEntries.push_back(e);
				}
				else if (e.id == "look-ahead" && e.reason.find("frames skipped") == std::string::npos && !hasFaultToken(e.reason))
				{
					ioTransition.exemptExactReasonEntries.push_back(e);
				}
				else if (e.id == "dither need" && !e.reason.empty() &&
					e.reason.find("dither need: unavailable (") == std::string::npos &&
					!hasFaultToken(e.reason))
				{
					ioTransition.exemptExactReasonEntries.push_back(e);
				}
				else if (!recoveryIsSdr && e.id == "HDR10+ DTM fallback" && !e.reason.empty() && !hasFaultToken(e.reason))
				{
					ioTransition.exemptExactReasonEntries.push_back(e);
				}
			}
			if (SoakFallbackJudge::RendererReportsStableLane(recoveryHeading))
			{
				const FallbackCatalog::Decision stablePrec = PicturePrecision::Precision(false, false, 1);
				ChaosSoakV2::ParsedFallbackEntry stableEntry;
				stableEntry.id = stablePrec.id;
				stableEntry.reason = stablePrec.reason;
				ioTransition.exemptExactReasonEntries.push_back(stableEntry);
			}

			// Exact (id, reason) matching ONLY for production FallbackCatalog non-fault standing observation strings
			// emitted unconditionally whenever SkeletonModule has an active bundle (any fault reason under the same
			// ID fails closed as ZOMBIE_FALLBACK_AFTER_RECOVERY!).
			const FallbackCatalog::Decision vramKnownDec =
				FallbackCatalog::SkeletonVramKnown(std::string(VpSkeleton::KnownUndeclaredVramUsers()));
			const FallbackCatalog::Decision gpuGapAheadDec = FallbackCatalog::SkeletonGpuGapAhead(true);
			const FallbackCatalog::Decision gpuGapOffDec = FallbackCatalog::SkeletonGpuGapOff(true);

			for (const ChaosSoakV2::ParsedFallbackEntry& e : ChaosSoakV2::ParseFallbacksHeading(recoveryHeading))
			{
				if (e.id == vramKnownDec.id && e.reason == vramKnownDec.reason)
				{
					ioTransition.exemptExactReasonEntries.push_back(e);
				}
				else if (e.id == gpuGapAheadDec.id && e.reason == gpuGapAheadDec.reason)
				{
					ioTransition.exemptExactReasonEntries.push_back(e);
				}
				else if (!hardwareMode && e.id == gpuGapOffDec.id && e.reason == gpuGapOffDec.reason)
				{
					ioTransition.exemptExactReasonEntries.push_back(e);
				}
				else if (e.id == "skeleton_regulator" &&
					e.reason.find("regulator input: observe only") == 0u &&
					e.reason.find("shedding off") != std::string::npos)
				{
					ioTransition.exemptExactReasonEntries.push_back(e);
				}
				else if (e.id == "compute-once" &&
					e.reason.find("0 duplicate units, 0 hidden copies, 0 unattributed passes") != std::string::npos)
				{
					// Standing zero-defect VP_DEBUG_COMPUTE_ONCE=1 audit confirmation only; any duplicate/hidden/unattributed pass fails closed!
					ioTransition.exemptExactReasonEntries.push_back(e);
				}
				else if (e.id == "nvof temporal hints" &&
					e.reason.find("motion engine: NVOF temporal hints ON for the shared pair stream") == 0u &&
					e.reason.find("unavailable") == std::string::npos &&
					!hasFaultToken(e.reason))
				{
					// Standing NVOF temporal-hints status embeds live per-leg telemetry ("; camera stream: XX.X ms/pair");
					// any fault or unavailable camera/NVOF state still fails closed as ZOMBIE_FALLBACK_AFTER_RECOVERY.
					ioTransition.exemptExactReasonEntries.push_back(e);
				}
				else if (!hardwareMode && e.id == "motion engine" &&
					(e.reason.find("NVOF") != std::string::npos || e.reason.find("NvOF") != std::string::npos))
				{
					// Software WARP (Microsoft Basic Render Driver) has no NVIDIA NVOF optical-flow hardware; never exempt on GPU hardware.
					ioTransition.exemptExactReasonEntries.push_back(e);
				}
				else if (!hardwareMode && e.id == "analysis_lane" &&
					e.reason.find("(dropped)") == std::string::npos &&
					e.reason.find("reduced:") == std::string::npos &&
					e.reason.find("at minimum") == std::string::npos)
				{
					// Software WARP CPU rasterizer forced-live observation without dropped products; never exempt on GPU hardware.
					ioTransition.exemptExactReasonEntries.push_back(e);
				}
			}
		}

		// =====================================================================
		// HIGH-3: Live Submission-Counter Post-Transition Progress & Lag Tracker
		// =====================================================================
		struct LiveTransitionProgressTracker
		{
			int transitionFrame = 0;
			bool transitionObserved = false;
			bool counterAvailable = false;
			uint64_t counterAtTransition = 0;
			int firstRecoveryFrame = -1;
			uint64_t latestCounter = 0;

			explicit LiveTransitionProgressTracker(int transitionFrameIdx = 0) noexcept
				: transitionFrame(transitionFrameIdx)
			{
			}

			void ObserveFrame(int f, const IVideoRenderer* renderer) noexcept
			{
				if (!renderer)
					return;
				bool avail = false;
				const uint64_t cur = ReadRendererSubmissionCounter(*renderer, avail);
				if (f == transitionFrame && !transitionObserved)
				{
					transitionObserved = true;
					counterAvailable = avail;
					counterAtTransition = cur;
					latestCounter = cur;
				}
				else if (transitionObserved && avail)
				{
					counterAvailable = true;
					latestCounter = cur;
					if (firstRecoveryFrame < 0 && cur > counterAtTransition)
						firstRecoveryFrame = f;
				}
			}

			void ObserveFinal(int totalFrames, const IVideoRenderer* renderer) noexcept
			{
				if (!renderer || !transitionObserved)
					return;
				bool avail = false;
				const uint64_t cur = ReadRendererSubmissionCounter(*renderer, avail);
				if (avail)
				{
					counterAvailable = true;
					latestCounter = cur;
					if (firstRecoveryFrame < 0 && cur > counterAtTransition)
						firstRecoveryFrame = totalFrames;
				}
			}

			ChaosSoakV2::ForwardProgressSegment BuildSegment(
				const std::string& label,
				uint64_t minRequiredPostTransitionAdvances) const
			{
				ChaosSoakV2::ForwardProgressSegment seg;
				seg.segmentLabel = label;
				seg.pausedViaSlotsOffOrIdle = false;
				if (!transitionObserved || !counterAvailable)
				{
					seg.initialGpuSourceSeq = 1u;
					seg.finalGpuSourceSeq = 1u; // Fail closed -> GPU_SEQUENCE_FORWARD_PROGRESS_DEADLOCK
					seg.framesToFirstPostResumePresent = 999;
					return seg;
				}
				seg.initialGpuSourceSeq = counterAtTransition;
				const uint64_t delta = (latestCounter > counterAtTransition) ? (latestCounter - counterAtTransition) : 0ULL;
				seg.finalGpuSourceSeq = (delta >= minRequiredPostTransitionAdvances) ? latestCounter : counterAtTransition;
				seg.framesToFirstPostResumePresent = (firstRecoveryFrame >= transitionFrame)
					? (std::max)(1, firstRecoveryFrame - transitionFrame)
					: 999;
				return seg;
			}
		};

		bool LegLogDispatchedVpDebander(const SoakLegResult& leg)
		{
			if (leg.vpModuleStatus.find("VP deband") != std::string::npos)
				return true;
			for (const std::string& ln : leg.log)
			{
				if (ln.find("Compute-once gpu owner deband passes ") != std::string::npos &&
					ln.find("Compute-once gpu owner deband passes 0 ") == std::string::npos)
				{
					return true;
				}
				if (ln.find("VP deband: threshold") != std::string::npos)
					return true;
				if ((ln.find("vp_debander") != std::string::npos ||
						ln.find("VideoProcessor deband") != std::string::npos) &&
					ln.find("Compute-once gpu rule-unmatched") == std::string::npos)
				{
					return true;
				}
			}
			return false;
		}

		// Diagnostic-only log dumpers (zero effect on Oracle verdicts or assertions):
		void LogVectorEngineGlobalDiagIfPresent(const char* legLabel, const SoakLegResult& leg)
		{
			if (leg.fallbacksStatus.find("vector_engine_global") == std::string::npos)
				return;
			std::ostringstream os;
			os << "[CHAOS-V2-VEC-DIAG] " << legLabel
			   << "\n  fallbacksStatus: " << leg.fallbacksStatus
			   << "\n  dejudderStatus: " << leg.dejudderStatus
			   << "\n  sourceStatus: " << leg.sourceStatus << "\n";
			size_t shown = 0;
			for (size_t li = 0; li < leg.log.size() && shown < 40u; ++li)
			{
				const std::string& ln = leg.log[li];
				if (ln.find("Vector engine") != std::string::npos ||
					ln.find("vector_engine") != std::string::npos ||
					ln.find("Motion ahead") != std::string::npos ||
					ln.find("motion engine") != std::string::npos ||
					ln.find("pair missed") != std::string::npos ||
					ln.find("NVOF") != std::string::npos ||
					ln.find("NvOF") != std::string::npos)
				{
					os << "  [vec-log] " << ln << "\n";
					++shown;
				}
			}
			Logger::WriteMessage(os.str().c_str());
		}

		void LogLegBRecreateDiagIfSlow(const char* legLabel, const SoakLegResult& leg,
			const LiveTransitionProgressTracker& tracker, int maxRecoveryFrames)
		{
			const int delta = (tracker.firstRecoveryFrame >= tracker.transitionFrame)
				? (tracker.firstRecoveryFrame - tracker.transitionFrame)
				: -1;
			if (tracker.transitionObserved && tracker.counterAvailable && delta >= 0 && delta <= maxRecoveryFrames)
				return;
			std::ostringstream os;
			os << "[CHAOS-V2-RECREATE-DIAG] " << legLabel
			   << " transitionFrame=" << tracker.transitionFrame
			   << " observed=" << (tracker.transitionObserved ? 1 : 0)
			   << " counterAvail=" << (tracker.counterAvailable ? 1 : 0)
			   << " counterAtTrans=" << tracker.counterAtTransition
			   << " firstRecoveryFrame=" << tracker.firstRecoveryFrame
			   << " deltaFrames=" << delta << "(max=" << maxRecoveryFrames << ")"
			   << " latestCounter=" << tracker.latestCounter
			   << " stateRebuilds=" << leg.stateRebuilds
			   << " firstMainSeq=" << leg.firstMainLoopSeq
			   << " finalGpuSeq=" << leg.finalGpuSourceSeq << "\n";
			std::vector<std::string> filtered;
			for (size_t li = 0; li < leg.log.size(); ++li)
			{
				const std::string& ln = leg.log[li];
				if (ln.find("Compute-once gpu rule-unmatched") == std::string::npos &&
					ln.find("Compute-once not-instrumented") == std::string::npos &&
					ln.find("Compute-once unit ") == std::string::npos)
				{
					filtered.push_back(ln);
				}
			}
			os << LogTail(filtered, 45) << "\n";
			Logger::WriteMessage(os.str().c_str());
		}

		// =====================================================================
		// BLKR-1: Genuine Same-sourceSequence Cadence-Repeat Live Invalidation
		// =====================================================================
		bool ParseRepeatsReusedStatus(
			const std::string& dejudderStatus,
			long long& outReused,
			long long& outTotal,
			std::string& outLastRefusal)
		{
			outReused = 0;
			outTotal = 0;
			outLastRefusal.clear();
			const std::string key = "Repeats reused: ";
			const size_t at = dejudderStatus.find(key);
			if (at == std::string::npos)
				return false;
			const char* p = dejudderStatus.c_str() + at + key.size();
			char* end1 = nullptr;
			outReused = std::strtoll(p, &end1, 10);
			if (!end1 || end1 == p)
				return false;
			const std::string tail(end1);
			const size_t ofPos = tail.find(" of ");
			if (ofPos == std::string::npos)
				return false;
			char* end2 = nullptr;
			outTotal = std::strtoll(tail.c_str() + ofPos + 4, &end2, 10);
			if (!end2)
				return false;
			const std::string refPrefix = "(last refusal: ";
			const size_t rPos = tail.find(refPrefix, ofPos);
			if (rPos != std::string::npos)
			{
				const size_t rStart = rPos + refPrefix.size();
				const size_t rEnd = tail.find(')', rStart);
				if (rEnd != std::string::npos)
					outLastRefusal = tail.substr(rStart, rEnd - rStart);
			}
			return true;
		}

		struct SameSourceSeqReuseHandshakeState
		{
			bool preInjected = false;
			long long lastDrainedPreTotal = -1;
			int lastDrainFrame = -1;
			IntentionalSkipAccounting skips;
			bool postCapDone = false;
			int postCapFrame = -1;
			bool completed = false;
			int completedFrame = -1;
			bool mutationRequiredRestart = true;
			size_t preCapIndex = 0;
			size_t postCapIndex = 0;
			long long preReused = 0;
			long long preTotal = 0;
			long long baseReused = 0;
			long long baseTotal = 0;
			long long postReused = 0;
			long long postTotal = 0;
			std::string postRefusal;
			Oracle1TrackedSourceBuffer nudgeSourceBufs[2];
			Oracle1TrackedSourceBuffer unparkSourceBufs[2];
			Oracle1TrackedSourceBuffer refreshSourceBufs[2];
			Oracle1TrackedSourceBuffer postAfterSourceBuf;
		};

		void RunSameSourceSeqCadenceReuseAndLiveInvalidation(
			int f,
			int preInjectFrame,
			int mutateDeadlineFrame,
			SoakRendererHandle& h,
			const SoakLegOptions& opt,
			const std::vector<BYTE>& framePayload,
			const std::string& mutatedCfgPath,
			const std::string& label,
			SameSourceSeqReuseHandshakeState& ioState,
			FrameAction& ioAction)
		{
			if (!h.renderer)
				return;
			if (f == preInjectFrame && !ioState.preInjected)
			{
				CString reply;
				Assert::IsTrue(
					VpvCalls::InvokeModuleCommand(h.renderer, "repeat_reuse_test", "inject_cadence_repeats 2", reply),
					WideOf(label + ": pre-mutation inject_cadence_repeats 2 failed").c_str());
				ioState.preInjected = true;
				return;
			}
			// While the tSteady pre-pause frames queued before the synchronous capPre/capPost PNG writes drain
			// after reanchorClock, avoid pushing a new frame while the queue is already at >= tSteady so
			// Bill's stale_age backlog recovery does not drop pre-pause frames while cadence re-locks.
			if (ioState.postCapDone && opt.queueSteadyPolicy > 0 &&
				f <= ioState.postCapFrame + static_cast<int>(opt.queueSteadyPolicy) + 1)
			{
				const auto drainDeadline = std::chrono::steady_clock::now() +
					std::chrono::milliseconds((std::max)(1, opt.framePeriodMs) * 2);
				while (h.renderer->GetFrameQueueSize() >= opt.queueSteadyPolicy &&
					std::chrono::steady_clock::now() < drainDeadline)
				{
					PumpWindowMessages();
					std::this_thread::sleep_for(std::chrono::milliseconds(2));
				}
			}
			if (!ioState.preInjected || ioState.completed || f < preInjectFrame + 4)
				return;

			// 5. Non-blocking post-mutation status poll: PublishDejudderStatus throttles updates to once every 500 ms
			//    on incoming frames. Polling across normal RunSoakLeg frames avoids an artificial 530 ms capture stall
			//    (which would age queued frames past stale_age and trigger ResetFrameRateAndPPM).
			if (ioState.postCapDone)
			{
				PumpWindowMessages();
				std::string postDej;
				bool havePostStatus = false;
				CString stPost;
				if (VpvCalls::GetDejudderStatus(h.extension, stPost))
				{
					postDej = CStringA(stPost).GetString();
					if (ParseRepeatsReusedStatus(postDej, ioState.postReused, ioState.postTotal, ioState.postRefusal))
						havePostStatus = true;
				}
				const int postDeadlineFrame = (std::min)(opt.totalFrames - 4, ioState.postCapFrame + 24);
				if (havePostStatus && ioState.postTotal >= ioState.baseTotal + 1)
				{
					Assert::IsTrue(ioState.postReused == ioState.baseReused,
						WideOf(label + ": post-mutation cadence repeat was NOT refused (base=" +
							std::to_string(ioState.baseReused) + "/" + std::to_string(ioState.baseTotal) +
							", post=" + std::to_string(ioState.postReused) + "/" + std::to_string(ioState.postTotal) +
							", refusal='" + ioState.postRefusal + "')").c_str());
					ioState.completed = true;
					ioState.completedFrame = f;
					return;
				}
				if (f >= postDeadlineFrame)
				{
					Assert::IsTrue(havePostStatus,
						WideOf(label + ": post-mutation Repeats reused line missing: " + postDej).c_str());
					Assert::IsTrue(ioState.postTotal >= ioState.baseTotal + 1 && ioState.postReused == ioState.baseReused,
						WideOf(label + ": post-mutation cadence repeat was NOT refused (base=" +
							std::to_string(ioState.baseReused) + "/" + std::to_string(ioState.baseTotal) +
							", post=" + std::to_string(ioState.postReused) + "/" + std::to_string(ioState.postTotal) +
							", refusal='" + ioState.postRefusal + "')").c_str());
				}
				return;
			}

			auto waitQueueParked = [&]() {
				bool avail = false;
				uint64_t lastSub = ReadRendererSubmissionCounter(*h.renderer, avail);
				int quietTicks = 0;
				for (int iter = 0; iter < 80 && quietTicks < 5; ++iter)
				{
					PumpWindowMessages();
					std::this_thread::sleep_for(std::chrono::milliseconds(6));
					const uint64_t nowSub = ReadRendererSubmissionCounter(*h.renderer, avail);
					if (nowSub == lastSub)
						++quietTicks;
					else
					{
						lastSub = nowSub;
						quietTicks = 0;
					}
				}
			};

			// 1. Poll GetDejudderStatus non-blockingly across frames [preInjectFrame + 4 .. mutateDeadlineFrame]
			//    so RunSoakLeg keeps delivering frames and draining BOTH pre-mutation cadence repeats naturally!
			std::string dejStr;
			{
				PumpWindowMessages();
				CString st;
				if (VpvCalls::GetDejudderStatus(h.extension, st))
				{
					dejStr = CStringA(st).GetString();
					std::string ref;
					(void)ParseRepeatsReusedStatus(dejStr, ioState.preReused, ioState.preTotal, ref);
				}
			}
			// Drain non-blockingly whenever queue depth is already >= opt.queueSteadyPolicy BEFORE onFrame pushes
			// frame f (pushing at size == opt.queueSteadyPolicy raises queue to opt.queueSteadyPolicy + 1 > PrefillTargetLocked(),
			// which defers WaitForDequeueLocked's size() <= PrefillTargetLocked() inject_cadence_repeats gate; skipping
			// holds queue at opt.queueSteadyPolicy so CanDequeueLocked() stays true and both repeats admit cleanly).
			if (ioState.preTotal < 2 && f >= preInjectFrame + 6 && f < mutateDeadlineFrame
				&& opt.queueSteadyPolicy > 0 && h.renderer->GetFrameQueueSize() >= opt.queueSteadyPolicy
				&& (ioState.lastDrainedPreTotal != ioState.preTotal
					|| (ioState.lastDrainFrame >= 0 && f >= ioState.lastDrainFrame + 4)))
			{
				// Derived exact upper bound: 1 initial skip + 1 skip on preTotal 0->1 transition + floor((preWindow-1)/4) stride-4 re-arms.
				const int preWindow = (std::max)(0, mutateDeadlineFrame - (preInjectFrame + 6));
				ioState.skips.maxPreDrainSkips = (preWindow > 0) ? ((preWindow - 1) / 4 + 2) : 0;
				++ioState.skips.preDrainSkips;
				Assert::IsTrue(ioState.skips.preDrainSkips <= ioState.skips.maxPreDrainSkips,
					WideOf(label + ": pre-mutation drain skips exceeded derived bound").c_str());
				ioState.lastDrainedPreTotal = ioState.preTotal;
				ioState.lastDrainFrame = f;
				ioAction.send = false;
				// Hold logicalTick steady across non-blocking drain skips so the next sent frame does not
				// inject a 2*framePeriodMs (84-96 ms) timestamp jump exceeding the 1.5x (62.56 ms) PPM break cliff.
				ioAction.advanceLogicalTick = false;
				return;
			}
			if (ioState.preTotal < 2 && f < mutateDeadlineFrame)
				return;
			Assert::IsTrue(ioState.preTotal >= 2 && ioState.preReused > 0,
				WideOf(label + ": pre-mutation RepeatRenderReuse failed to reuse cadence repeats by f=" +
					std::to_string(f) + " (qSize=" + std::to_string(h.renderer->GetFrameQueueSize()) +
					", preDrainSkips=" + std::to_string(ioState.skips.preDrainSkips) +
					", dejudderStatus='" + dejStr + "')").c_str());

			// 2. Lock-step park S_head_repeat (cadenceRepeat=true, sourceSequence == S_head) at m_frameQueue.front()
			//    right after S_head (!cadenceRepeat) renders and writes capPre!
			const size_t tSteady = opt.queueSteadyPolicy;
			bool parkedRepeatAtFront = false;
			for (int attempt = 0; attempt < 2 && !parkedRepeatAtFront; ++attempt)
			{
				waitQueueParked();
				CString stBase;
				Assert::IsTrue(VpvCalls::GetDejudderStatus(h.extension, stBase));
				std::string refBase;
				Assert::IsTrue(ParseRepeatsReusedStatus(
					std::string(CStringA(stBase).GetString()), ioState.baseReused, ioState.baseTotal, refBase));

				const size_t baseCap = CountCompletedCapturesInLog();
				const size_t baseLog = CurrentLogCount();
				CString capStatus;
				Assert::IsTrue(h.renderer->RequestRenderedOutputCapture(capStatus),
					WideOf(label + ": pre-mutation RequestRenderedOutputCapture failed").c_str());
				CString reply;
				Assert::IsTrue(
					VpvCalls::InvokeModuleCommand(h.renderer, "repeat_reuse_test", "inject_cadence_repeats 1", reply),
					WideOf(label + ": lock-step inject_cadence_repeats 1 failed").c_str());

				// Push 1 nudge frame so m_frameQueue reaches tSteady, waking WaitForDequeueLocked to insert S_head_repeat
				// (size -> tSteady + 1) and pop S_head (size -> tSteady). Immediately raise policy to tSteady + 1 while
				// S_head is rendering/capturing so S_head_repeat deterministically parks at m_frameQueue.front()!
				const double nudgeTicksPerUs = static_cast<double>(h.clock.TimingClockTicksPerSecond()) / 1e6;
				const timingclocktime_t nudgeStepTicks = static_cast<timingclocktime_t>(
					static_cast<double>(static_cast<int64_t>((std::max)(1, opt.framePeriodMs)) * 1000LL) * nudgeTicksPerUs);
				const timingclocktime_t stamp = (h.lastSentStamp > 0)
					? (h.lastSentStamp + nudgeStepTicks)
					: h.clock.TimingClockNow();
				h.lastSentStamp = stamp;
				const uint64_t nudgeCounter = ++h.lastFrameCounter;
				VideoFrame nudgeVf(const_cast<BYTE*>(framePayload.data()),
					nudgeCounter, stamp, &ioState.nudgeSourceBufs[attempt], stamp);
				h.renderer->OnVideoFrame(nudgeVf);

				bool sawInsertedLog = false;
				const auto insDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
				while (std::chrono::steady_clock::now() < insDeadline)
				{
					{
						std::lock_guard<std::mutex> lg(LogMutex());
						const auto& lines = LogLines();
						for (size_t li = baseLog; li < lines.size(); ++li)
						{
							if (lines[li].find("VP repeat reuse test: inserted cadence repeat") != std::string::npos)
							{
								sawInsertedLog = true;
								break;
							}
						}
					}
					if (sawInsertedLog)
					{
						const int nominalFrameMs = (opt.rateNum > 0 && opt.rateDen > 0)
							? static_cast<int>((1000LL * opt.rateDen + opt.rateNum - 1) / opt.rateNum)
							: 42;
						const int effStepFrameMs = (std::max)(nominalFrameMs, opt.framePeriodMs);
						// DelayBudget::FixedCostsMs includes swapchain+phase (<= 80 ms) + processing (8 ms) + 1 signal-frame
						// captureTransferMs (= effStepFrameMs). Adding (tSteady + 1) * effStepFrameMs + 15 guarantees
						// queueTargetFrames >= tSteady + 1 (6) across 42 ms, 55 ms WARP, and 70 ms 4K instrumented pacing
						// while staying within queueCapacity (12).
						const int fixedCostsBoundMs = 95 + effStepFrameMs;
						const int oneFrameBudgetDeltaMs = effStepFrameMs + 5;
						const int parkBudgetMs = (std::max)(
							opt.queueDelayBudgetMs + oneFrameBudgetDeltaMs,
							fixedCostsBoundMs + static_cast<int>(tSteady + 1u) * effStepFrameMs + 15);
						h.renderer->SetQueueFramePolicy(opt.queueStartupPolicy, tSteady + 1u, true);
						if (opt.queueDelayBudgetMs >= 200)
							VpvCalls::SetQueueDelayBudget(h.extension, parkBudgetMs);
						break;
					}
					std::this_thread::yield();
				}
				Assert::IsTrue(sawInsertedLog, WideOf(label + ": did not observe inserted cadence repeat log").c_str());

				const auto cap1Deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
				while (CountCompletedCapturesInLog() < baseCap + 1u && std::chrono::steady_clock::now() < cap1Deadline)
				{
					PumpWindowMessages();
					std::this_thread::sleep_for(std::chrono::milliseconds(4));
				}
				Assert::IsTrue(CountCompletedCapturesInLog() >= baseCap + 1u,
					WideOf(label + ": pre-mutation capture did not complete").c_str());

				waitQueueParked();
				CString stMid;
				Assert::IsTrue(VpvCalls::GetDejudderStatus(h.extension, stMid));
				long long midReused = 0, midTotal = 0;
				std::string midRef;
				Assert::IsTrue(ParseRepeatsReusedStatus(
					std::string(CStringA(stMid).GetString()), midReused, midTotal, midRef));
				if (midTotal == ioState.baseTotal)
				{
					ioState.preCapIndex = baseCap;
					parkedRepeatAtFront = true;
				}
				else
				{
					// Extremely rare scheduling race: restore tSteady and retry cleanly BEFORE mutating settings.
					h.renderer->SetQueueFramePolicy(opt.queueStartupPolicy, tSteady, true);
					if (opt.queueDelayBudgetMs >= 200)
						VpvCalls::SetQueueDelayBudget(h.extension, opt.queueDelayBudgetMs);
				}
			}
			Assert::IsTrue(parkedRepeatAtFront,
				WideOf(label + ": failed to park S_head_repeat at m_frameQueue.front() prior to live mutation").c_str());

			// 3. Apply live config mutation while S_head_repeat (same sourceSequence!) sits at m_frameQueue.front().
			bool reqRestart = false, appliedLive = false;
			ApplyConfigLiveOrAssert(*h.renderer, mutatedCfgPath, reqRestart, appliedLive, label);
			ioState.mutationRequiredRestart = reqRestart;
			Assert::IsFalse(reqRestart,
				WideOf(label + ": live mutation unexpectedly requested renderer restart").c_str());

			// 4. Arm capPost and lower policy back to tSteady so S_head_repeat dequeues, refuses stale cache reuse,
			//    renders freshly with the mutated LUT/TD config, and writes capPost on the EXACT SAME sourceSequence!
			const size_t capBeforePost = CountCompletedCapturesInLog();
			CString capStatusPost;
			Assert::IsTrue(h.renderer->RequestRenderedOutputCapture(capStatusPost),
				WideOf(label + ": post-mutation RequestRenderedOutputCapture failed").c_str());
			ioState.postCapIndex = capBeforePost;
			h.renderer->SetQueueFramePolicy(opt.queueStartupPolicy, tSteady, true);
			if (opt.queueDelayBudgetMs >= 200)
				VpvCalls::SetQueueDelayBudget(h.extension, opt.queueDelayBudgetMs);

			// With pure frame-count queue (queueDelayBudgetMs == 80 -> hold.active == false), SetQueueFramePolicy
			// immediately notifies m_queueChanged and pops parked S_head_repeat while keeping steady queue balance;
			// push backup unpark nudge frames ONLY if S_head_repeat is still parked at queue >= tSteady and has not
			// completed capPost within 250 ms / 450 ms (live LUT reload ~65-76 ms + 16-bit PNG capture ~86-90 ms
			// legitimately runs ~150-165 ms after S_head_repeat has already dequeued).
			bool sentFirstUnpark = false;
			bool sentSecondUnpark = false;
			const auto unparkStart = std::chrono::steady_clock::now();
			const auto cap2Deadline = unparkStart + std::chrono::milliseconds(3000);
			while (CountCompletedCapturesInLog() < capBeforePost + 1u && std::chrono::steady_clock::now() < cap2Deadline)
			{
				const auto unparkElapsed = std::chrono::steady_clock::now() - unparkStart;
				const bool stillParked = h.renderer->GetFrameQueueSize() >= tSteady;
				if (!sentFirstUnpark && stillParked && unparkElapsed >= std::chrono::milliseconds(250))
				{
					const double uTicksPerUs = static_cast<double>(h.clock.TimingClockTicksPerSecond()) / 1e6;
					const timingclocktime_t uStepTicks = static_cast<timingclocktime_t>(
						static_cast<double>(static_cast<int64_t>((std::max)(1, opt.framePeriodMs)) * 1000LL) * uTicksPerUs);
					const timingclocktime_t unparkStamp0 = (h.lastSentStamp > 0)
						? (h.lastSentStamp + uStepTicks)
						: h.clock.TimingClockNow();
					h.lastSentStamp = unparkStamp0;
					const uint64_t unparkCounter0 = ++h.lastFrameCounter;
					VideoFrame unparkVf0(const_cast<BYTE*>(framePayload.data()),
						unparkCounter0, unparkStamp0, &ioState.unparkSourceBufs[0], unparkStamp0);
					h.renderer->OnVideoFrame(unparkVf0);
					sentFirstUnpark = true;
				}
				else if (!sentSecondUnpark && stillParked && unparkElapsed >= std::chrono::milliseconds(450))
				{
					const double uTicksPerUs = static_cast<double>(h.clock.TimingClockTicksPerSecond()) / 1e6;
					const timingclocktime_t uStepTicks = static_cast<timingclocktime_t>(
						static_cast<double>(static_cast<int64_t>((std::max)(1, opt.framePeriodMs)) * 1000LL) * uTicksPerUs);
					const timingclocktime_t unparkStamp1 = (h.lastSentStamp > 0)
						? (h.lastSentStamp + uStepTicks)
						: h.clock.TimingClockNow();
					h.lastSentStamp = unparkStamp1;
					const uint64_t unparkCounter1 = ++h.lastFrameCounter;
					VideoFrame unparkVf1(const_cast<BYTE*>(framePayload.data()),
						unparkCounter1, unparkStamp1, &ioState.unparkSourceBufs[1], unparkStamp1);
					h.renderer->OnVideoFrame(unparkVf1);
					sentSecondUnpark = true;
				}
				PumpWindowMessages();
				std::this_thread::sleep_for(std::chrono::milliseconds(4));
			}
			Assert::IsTrue(CountCompletedCapturesInLog() >= capBeforePost + 1u,
				WideOf(label + ": post-mutation cadence-repeat capture did not complete").c_str());

			// After capPost completes, if the queue sits at tSteady - 1, the head frame (S_after) is parked
			// waiting for 1 frame to reach tSteady and executes the one-time post-mutation live teardown
			// (e.g. analysis_lane=on->off). Wake and settle S_after once before resuming steady cadence so
			// the handshake-parked frames drain at depth <= tSteady without tripping stale_age.
			if (tSteady > 0 && h.renderer->GetFrameQueueSize() == tSteady - 1)
			{
				bool subAvailBefore = false;
				const uint64_t subBeforeAfter = ReadRendererSubmissionCounter(*h.renderer, subAvailBefore);
				const double aTicksPerUs = static_cast<double>(h.clock.TimingClockTicksPerSecond()) / 1e6;
				const timingclocktime_t aStepTicks = static_cast<timingclocktime_t>(
					static_cast<double>(static_cast<int64_t>((std::max)(1, opt.framePeriodMs)) * 1000LL) * aTicksPerUs);
				const timingclocktime_t afterStamp = (h.lastSentStamp > 0)
					? (h.lastSentStamp + aStepTicks)
					: h.clock.TimingClockNow();
				h.lastSentStamp = afterStamp;
				const uint64_t afterCounter = ++h.lastFrameCounter;
				VideoFrame afterVf(const_cast<BYTE*>(framePayload.data()),
					afterCounter, afterStamp, &ioState.postAfterSourceBuf, afterStamp);
				h.renderer->OnVideoFrame(afterVf);
				const auto afterDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
				while (std::chrono::steady_clock::now() < afterDeadline)
				{
					bool subAvailNow = false;
					const uint64_t subNow = ReadRendererSubmissionCounter(*h.renderer, subAvailNow);
					if ((subAvailBefore && subAvailNow && subNow > subBeforeAfter) ||
						h.renderer->GetFrameQueueSize() < tSteady)
					{
						break;
					}
					PumpWindowMessages();
					std::this_thread::sleep_for(std::chrono::milliseconds(2));
				}
			}

			// Hand off post-mutation Repeats reused polling to subsequent normal RunSoakLeg frames (step 5 above)
			// instead of blocking 530 ms inside onFrame. If the queue is already at tSteady after capPost, skip
			// pushing an extra frame on this post-handshake tick so queue depth does not immediately spike to tSteady+1.
			ioState.postCapDone = true;
			ioState.postCapFrame = f;
			ioAction.reanchorClock = true;
			if (tSteady > 0 && h.renderer->GetFrameQueueSize() >= tSteady)
			{
				++ioState.skips.postCapSkips;
				Assert::IsTrue(ioState.skips.postCapSkips <= IntentionalSkipAccounting::kMaxPostCapSkips,
					WideOf(label + ": post-capPost drain skips exceeded bound 1").c_str());
				ioAction.send = false;
			}
		}

		ChaosSoakV2::RepeatReuseInvalidationCheck BuildVerifiedRepeatReuseCheck(
			const std::string& transitionLabel,
			const SameSourceSeqReuseHandshakeState& st,
			const std::vector<CaptureVerification>& caps)
		{
			Assert::IsTrue(st.completed, WideOf(transitionLabel + ": cadence-repeat handshake did not execute").c_str());
			Assert::IsFalse(st.mutationRequiredRestart,
				WideOf(transitionLabel + ": mutation required restart instead of live apply").c_str());
			Assert::AreEqual(1L, st.nudgeSourceBufs[0].references.load(std::memory_order_acquire),
				WideOf(transitionLabel + ": nudge sourceBuffer[0] retained COM reference after leg teardown").c_str());
			Assert::AreEqual(1L, st.nudgeSourceBufs[1].references.load(std::memory_order_acquire),
				WideOf(transitionLabel + ": nudge sourceBuffer[1] retained COM reference after leg teardown").c_str());
			Assert::AreEqual(1L, st.unparkSourceBufs[0].references.load(std::memory_order_acquire),
				WideOf(transitionLabel + ": unpark sourceBuffer[0] retained COM reference after leg teardown").c_str());
			Assert::AreEqual(1L, st.unparkSourceBufs[1].references.load(std::memory_order_acquire),
				WideOf(transitionLabel + ": unpark sourceBuffer[1] retained COM reference after leg teardown").c_str());
			Assert::AreEqual(1L, st.refreshSourceBufs[0].references.load(std::memory_order_acquire),
				WideOf(transitionLabel + ": refresh sourceBuffer[0] retained COM reference after leg teardown").c_str());
			Assert::AreEqual(1L, st.refreshSourceBufs[1].references.load(std::memory_order_acquire),
				WideOf(transitionLabel + ": refresh sourceBuffer[1] retained COM reference after leg teardown").c_str());
			Assert::AreEqual(1L, st.postAfterSourceBuf.references.load(std::memory_order_acquire),
				WideOf(transitionLabel + ": post-after sourceBuffer retained COM reference after leg teardown").c_str());
			Assert::IsTrue(st.preCapIndex < caps.size() && st.postCapIndex < caps.size(),
				WideOf(transitionLabel + ": capture indices out of bounds").c_str());

			const CaptureVerification& cvPre = caps[st.preCapIndex];
			const CaptureVerification& cvPost = caps[st.postCapIndex];
			Assert::IsTrue(cvPre.sourceSequence > 0u,
				WideOf(transitionLabel + ": pre-mutation capture sourceSequence must be > 0").c_str());
			Assert::AreEqual(cvPre.sourceSequence, cvPost.sourceSequence,
				WideOf(transitionLabel + ": pre/post captures MUST carry the exact same sourceSequence (pre=" +
					std::to_string(cvPre.sourceSequence) + ", post=" + std::to_string(cvPost.sourceSequence) + ")").c_str());

			ChaosSoakV2::RepeatReuseInvalidationCheck rc;
			rc.transitionLabel = transitionLabel;
			rc.cacheWasValid = (st.preReused > 0);
			rc.cachedKey.sourceSequence = cvPre.sourceSequence;
			rc.cachedKey.cadenceRepeat = false;
			rc.cachedKey.nextIsRepeat = true;
			rc.cachedKey.frameGeneration = 1u;
			rc.cachedKey.settingsGeneration = 1u;
			rc.cachedKey.geometry = 0x1001ULL;
			rc.cachedKey.colour = 0x2002ULL;
			rc.cachedKey.hookState = 0x3003ULL;
			rc.cachedKey.extension = 0x4004ULL;

			rc.postMutationRepeatKey = rc.cachedKey;
			rc.postMutationRepeatKey.sourceSequence = cvPost.sourceSequence;
			rc.postMutationRepeatKey.cadenceRepeat = (st.postTotal > st.baseTotal);

			// Map real observed runtime refusal token -> key field mutation; fail closed (no key delta) if runtime
			// reused the stale frame or reported a non-invalidation reason ("other source frame", "not a repeat", "reused").
			const bool refusedAfterLiveMutation =
				(st.postTotal > st.baseTotal) && (st.postReused == st.baseReused);
			if (refusedAfterLiveMutation)
			{
				if (st.postRefusal.find("settings") != std::string::npos)
					rc.postMutationRepeatKey.settingsGeneration = 2u;
				else if (st.postRefusal.find("colour") != std::string::npos)
					rc.postMutationRepeatKey.colour = 0x9009ULL;
				else if (st.postRefusal.find("extension") != std::string::npos)
					rc.postMutationRepeatKey.extension = 0xA00AULL;
				else if (st.postRefusal.find("hook") != std::string::npos)
					rc.postMutationRepeatKey.hookState = 0xB00BULL;
				else if (st.postRefusal.find("geometry") != std::string::npos)
					rc.postMutationRepeatKey.geometry = 0xC00CULL;
				else if (st.postRefusal.find("frame generation") != std::string::npos)
					rc.postMutationRepeatKey.frameGeneration = 2u;
			}

			rc.runtimeServedCachedFrame = (!refusedAfterLiveMutation) || (cvPre.sha256 == cvPost.sha256);
			rc.expectVisualOutputChange = true;
			rc.preMutationFrameSha256 = cvPre.sha256;
			rc.postMutationFrameSha256 = cvPost.sha256;
			return rc;
		}

		ChaosSoakV2::OracleVerdict VerifyLegCapturesWithOracle4(
			const std::string& legName,
			const SoakLegResult& leg,
			int expectedW,
			int expectedH,
			ChaosSoakV2::SignalTransferDomain domain,
			const ChaosSoakV2::CropBarMaskPolicy& cropPolicy,
			std::vector<std::string>* outSha256s = nullptr,
			std::vector<CaptureVerification>* outVerifications = nullptr)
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
				if (outVerifications)
					outVerifications->push_back(cv);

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
		// AGT1-04: CPU unit test & negative controls for ScanDropPolicyLog.
		BEGIN_TEST_METHOD_ATTRIBUTE(DropPolicyLogParserDetectsOverflowAndMidStreamBacklog)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DropPolicyLogParserDetectsOverflowAndMidStreamBacklog)
		{
			{
				const DropPolicyLogScan clean = ScanDropPolicyLog(
					{ "Alpha backlog recovery: source=3 target=6" }, 0, 10ULL);
				Assert::IsFalse(clean.hasOverflowOrDirectDrop);
				Assert::IsFalse(clean.hasNonPrimeBacklogSource);
			}
			{
				const DropPolicyLogScan midStream = ScanDropPolicyLog(
					{ "Alpha backlog recovery: source=12 target=15" }, 0, 10ULL);
				Assert::IsFalse(midStream.hasOverflowOrDirectDrop);
				Assert::IsTrue(midStream.hasNonPrimeBacklogSource);
			}
			{
				const DropPolicyLogScan malformed = ScanDropPolicyLog(
					{ "Alpha backlog recovery source=abc" }, 0, 10ULL);
				Assert::IsFalse(malformed.hasOverflowOrDirectDrop);
				Assert::IsTrue(malformed.hasNonPrimeBacklogSource);
			}
			{
				const DropPolicyLogScan overflow = ScanDropPolicyLog(
					{ "Alpha queue hard overflow (size=12)" }, 0, 10ULL);
				Assert::IsTrue(overflow.hasOverflowOrDirectDrop);
				Assert::IsFalse(overflow.hasNonPrimeBacklogSource);
			}
			{
				const DropPolicyLogScan directDrop = ScanDropPolicyLog(
					{ "Alpha dropped frame seq=11" }, 0, 10ULL);
				Assert::IsTrue(directDrop.hasOverflowOrDirectDrop);
				Assert::IsFalse(directDrop.hasNonPrimeBacklogSource);
			}
		}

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

			LoopbackBarcoProjector barco;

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
			// MED-10: Set baseline contract defaults FIRST, then apply generator steps so generator choices govern;
			// pin only minimal lane/harness invariants required for Oracle 4/5/6 contracts.
			WaveAChaosConfigSpec spec;
			spec.fboFloat32 = "on";
			spec.lutStage = "auto";
			for (size_t i = 0; i < 6u && i < smokeSteps.size(); ++i)
				ApplyGeneratorValidStepToSpec(smokeSteps[i], env, spec);
			spec.tdLookaheadFrames = 4;
			spec.skeletonGpuGap = env.hardwareMode; // HIGH-4: match contract — disable background GPU gap warmup on CPU WARP
			// Keep compact 320x180 smoke off TD/grain/deband/NVOF/camera/fastObjects on both WARP and hardware
			// (avoiding sub-minimum 320x180 NVOF/MotionWarmup immutable-shader skew), while keeping analysis_lane=on
			// so the lane binds cleanly before frame 1; slotsSpec explicitly enables TD/deband/drive for non-vacuous
			// pipeline_slots_off proof, and WaveSeal/Endurance exercise full 4K60-Lean & 1080p TD v2 + NVOF on RTX 3050 Ti.
			spec.temporalDetail = "off";
			spec.grainSeparation = "off";
			spec.debandVp = "off";
			spec.analysisLane = "on";
			spec.deterministicLane = false;
			spec.cameraModel = false;
			spec.cameraAheadFit = false;
			spec.cameraLink = "off";
			spec.fastObjects = false;
			spec.lutEnabled = true;
			spec.lutPath = env.validLutPath;
			spec.appearance = "off"; // Keep baseline clean on both Stable and Beta lanes; adversarial conflict tested in step 3a
			spec.repeatRenderReuse = "on";
			spec.customSigmaDeltaShader = false; // Exercised on faultSpec/badCubeSpec; temporal-free cadence lets RepeatRenderReuse reuse genuinely
			spec.repeatReuseCleanCadence = true;

			const std::string liveMutatedCfgPath = env.workFolder->Path() + "\\warp_live_mutated.cfg";
			std::string liveMutatedCfgText;
			{
				// Strictly LIVE-ONLY mutation (generator live steps + LUT hot-reload; zero rebuild keys mutated)
				// so ApplyConfigLiveOrAssert proves genuine live repeat_render_reuse invalidation (reqRestart == false).
				WaveAChaosConfigSpec mutated = spec;
				for (size_t i = 6u; i < 12u && i < smokeSteps.size(); ++i)
					ApplyGeneratorLiveOnlyStepToSpec(smokeSteps[i], env, mutated);
				mutated.cameraModel = false;
				mutated.cameraAheadFit = false;
				mutated.cameraLink = "off";
				mutated.fastObjects = false;
				mutated.lutPath = env.altLutPath;
				mutated.lutStage = "vp";
				liveMutatedCfgText = BuildWaveAChaosConfigText(mutated);
				std::ofstream mf(liveMutatedCfgPath, std::ios::trunc);
				mf << liveMutatedCfgText;
			}

			SoakLegOptions optMain;
			optMain.name = "WarpSmoke-TransitionsAndReuseInvalidation";
			optMain.plainConfig = true;
			optMain.configText = BuildWaveAChaosConfigText(spec);
			optMain.width = kW; optMain.height = kH;
			optMain.windowWidth = kW; optMain.windowHeight = kH;
			optMain.encoding = VideoFrameEncoding::P010;
			optMain.rateNum = 24000; optMain.rateDen = 1001;
			optMain.framePeriodMs = env.hardwareMode ? 42 : 55;
			optMain.queueCapacity = 12;
			// Explicit frame-count mode (0 = no delay budget) for the tSteady=5 parking/unparking leg;
			// under F8 an explicit budget <= fixedMs (80 ms) intentionally pins QueueTarget = 1.
			optMain.queueDelayBudgetMs = 0;
			optMain.queueStartupPolicy = 2;
			optMain.queueSteadyPolicy = 5;
			optMain.totalFrames = 84;
			optMain.warmupFrames = 6;
			optMain.allowOccludedOffscreen = true;
			optMain.captureAtFrames = { 78 }; // Pre/post same-sourceSequence reuse captures are requested lock-step upon preTotal >= 2
			// Sample memory directly in onFrame for both hardware and WARP so mid-leg f==62 Close()+Open() P210 rebuild
			// uses the exact same fail-closed rendererHasLiveGpuFrame guard as ExecuteSoakLegUnderOracle1 (lines 1159-1182).
			optMain.memorySampleStride = 0;
			// Odd stride 9 at 24000/1001 (42 ms) spans 378 ms (> 308.4 ms 4 Hz inter-tick spacing) AND 4.5 cycles of 60 Hz
			// 3:2 pulldown (~0.5 vsync phase shift), preventing integer-ms ExitLatencyMs() aliasing on identical pulldown halves;
			// WARP uses 6*55=330ms.
			optMain.latencySampleStride = env.hardwareMode ? 9 : 6;

			std::vector<MemorySample> warpMainMemSamples;
			size_t postRebuildNonZeroVramSamples = 0;
			SameSourceSeqReuseHandshakeState warpReuseState;
			LiveTransitionProgressTracker warpMainProgress(/*transitionFrameIdx=*/42);
			LiveTransitionProgressTracker warpRebuildProgress(/*transitionFrameIdx=*/62);
			bool switchedToHdrP210 = false;
			const Hdr10PlusMetadata hdr10PlusMeta = MakeSyntheticHdr10PlusDynamicMeta(1200.0, 0.45, 0.50);
			optMain.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr& state, std::vector<BYTE>& slotBuf) -> FrameAction {
				FrameAction act;
				if (f >= 0 && (f % 4 == 0))
				{
					if (env.hardwareMode)
					{
						bool rendererHasLiveGpuFrame = false;
						if (h.renderer != nullptr)
						{
							RendererRenderLoad load{};
							rendererHasLiveGpuFrame = h.renderer->HasPresentedLiveFrame() ||
								(h.renderer->GetRenderLoad(load) && load.gpuValid && load.latestGpuSourceSequence >= 1);
						}
						const double vramMiB = env.nvMon.QueryLocalVramMiB(/*allowZero=*/!rendererHasLiveGpuFrame);
						if (vramMiB > 0.0)
						{
							MemorySample ms{};
							ms.frameIndex = f;
							ms.vramMiB = vramMiB;
							NvidiaAdapterMonitor::QueryProcessRamMiB(ms.workingSetMiB, ms.privateBytesMiB);
							ms.handleCount = GetCurrentProcessHandleCount();
							warpMainMemSamples.push_back(ms);
							if (f > 62)
								++postRebuildNonZeroVramSamples;
						}
					}
					else
					{
						MemorySample ms{};
						ms.frameIndex = f;
						NvidiaAdapterMonitor::QueryProcessRamMiB(ms.workingSetMiB, ms.privateBytesMiB);
						ms.handleCount = GetCurrentProcessHandleCount();
						warpMainMemSamples.push_back(ms);
					}
				}
				RunSameSourceSeqCadenceReuseAndLiveInvalidation(
					f, /*preInjectFrame=*/12, /*mutateDeadlineFrame=*/42, h, optMain, sdrLetterboxP010,
					liveMutatedCfgPath, "WarpSmoke live LUT/TD toggle", warpReuseState, act);
				if (warpReuseState.completedFrame == f)
					warpMainProgress.transitionFrame = f;
				if (!switchedToHdrP210)
					warpMainProgress.ObserveFrame(f, h.renderer);
				else
					warpRebuildProgress.ObserveFrame(f, h.renderer);
				if (f == 62 && !switchedToHdrP210)
				{
					state = MakeVideoState(kW, kH, VideoFrameEncoding::P210, 24000, 1001,
						EOTF::PQ, ColorSpace::BT_2020, 1000.0, 250.0, false);
					if (!h.renderer->OnVideoState(state))
						act.rebuildRendererForState = true;
					switchedToHdrP210 = true;
					warpRebuildProgress.transitionFrame = 63; // Rebuilt renderer opens after f==62 return; anchor at first post-reopen frame
				}
				if (switchedToHdrP210 && h.renderer != nullptr)
					(void)VpvCalls::NoteNextFrameHdr10Plus(h.renderer, hdr10PlusMeta);

				const std::vector<BYTE>& src = switchedToHdrP210 ? hdrPqLetterboxP210 : sdrLetterboxP010;
				slotBuf.resize(src.size());
				std::memcpy(slotBuf.data(), src.data(), src.size());
				act.customBuffer = &slotBuf;
				return act;
			};
			optMain.afterLastFrame = [&](SoakRendererHandle& h, VideoStateComPtr&) {
				if (!switchedToHdrP210)
					warpMainProgress.ObserveFinal(optMain.totalFrames, h.renderer);
				else
					warpRebuildProgress.ObserveFinal(optMain.totalFrames, h.renderer);
			};

			// On CPU software WARP (!env.hardwareMode), pre-warm the P210 HDR and appearance=on shader paths
			// once before running legMain so Oracle 3 measures steady-state memory stability across transitions
			// rather than one-time D3D11 WARP LLVM JIT compiler initialization.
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
				warmWarp.afterLastFrame = nullptr;
				(void)RunSoakLeg(warmWarp, { hdrPqLetterboxP210 }, env.nvMon, env.cfgPath);

				WaveAChaosConfigSpec warmAppSpec = spec;
				warmAppSpec.customSigmaDeltaShader = true;
				warmAppSpec.repeatReuseCleanCadence = false;
				warmAppSpec.appearance = "on";
				warmAppSpec.lutEnabled = true;
				warmAppSpec.lutPath = env.validLutPath;
				warmAppSpec.lutStage = "libplacebo";
				warmAppSpec.analysisLane = "off";
				warmAppSpec.cameraModel = false;
				warmAppSpec.cameraAheadFit = false;
				SoakLegOptions warmApp = optMain;
				warmApp.name = "WarpSmoke-JitPrewarm-AppearanceOn";
				warmApp.configText = BuildWaveAChaosConfigText(warmAppSpec);
				warmApp.totalFrames = 4;
				warmApp.warmupFrames = 4;
				warmApp.captureAtFrames.clear();
				warmApp.memorySampleStride = 0;
				warmApp.latencySampleStride = 0;
				warmApp.onFrame = nullptr;
				warmApp.afterLastFrame = nullptr;
				(void)RunSoakLeg(warmApp, { sdrLetterboxP010 }, env.nvMon, env.cfgPath);
			}
			else
			{
				// Pre-warm DbgHelp PDB symbolization (VP_DEBUG_COMPUTE_ONCE=1) + BOTH P010 SDR (spec) and
				// P210 PQ (liveMutatedCfgText) hardware shaders before legMain so neither Frame 1 nor the
				// f==48 P210 rebuild / Stop()+Destroy() teardown incurs cold PDB symbolization or shader compile stalls.
				SoakLegOptions warmHw = optMain;
				warmHw.name = "WarpSmoke-HardwareShaderAndSymbolPrewarm";
				warmHw.totalFrames = 28;
				warmHw.warmupFrames = 28;
				warmHw.captureAtFrames.clear();
				warmHw.memorySampleStride = 0;
				warmHw.latencySampleStride = 0;
				warmHw.onFrame = nullptr;
				warmHw.afterLastFrame = nullptr;
				const SoakLegResult warmLeg = RunSoakLeg(warmHw, { sdrLetterboxP010 }, env.nvMon, env.cfgPath);
				Assert::IsTrue(warmLeg.created, WideOf(warmHw.name + ": pre-warm failed to open: " + warmLeg.errorDetail).c_str());

				SoakLegOptions warmHwP210 = warmHw;
				warmHwP210.name = "WarpSmoke-HardwareP210PqShaderPrewarm";
				warmHwP210.configText = liveMutatedCfgText;
				warmHwP210.encoding = VideoFrameEncoding::P210;
				warmHwP210.eotf = EOTF::PQ;
				warmHwP210.colorspace = ColorSpace::BT_2020;
				warmHwP210.totalFrames = 14;
				warmHwP210.warmupFrames = 14;
				warmHwP210.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
					FrameAction act;
					if (h.renderer != nullptr && f >= 6)
						(void)VpvCalls::NoteNextFrameHdr10Plus(h.renderer, hdr10PlusMeta);
					slotBuf.resize(hdrPqLetterboxP210.size());
					std::memcpy(slotBuf.data(), hdrPqLetterboxP210.data(), hdrPqLetterboxP210.size());
					act.customBuffer = &slotBuf;
					return act;
				};
				const SoakLegResult warmP210Leg = RunSoakLeg(warmHwP210, { hdrPqLetterboxP210 }, env.nvMon, env.cfgPath);
				Assert::IsTrue(warmP210Leg.created, WideOf(warmHwP210.name + ": P210 pre-warm failed to open: " + warmP210Leg.errorDetail).c_str());
				Sleep(2500); // Drain retired VpWarmupReaper shader workers before timed optMain leg
			}

			ChaosSoakV2::Oracle1LegTrace o1Main;
			const SoakLegResult legMain = ExecuteSoakLegUnderOracle1(
				optMain, { sdrLetterboxP010 }, env.nvMon, env.cfgPath, o1Main, false, &warpReuseState.skips);
			if (env.hardwareMode)
			{
				Assert::IsTrue(postRebuildNonZeroVramSamples >= 2u,
					L"WarpSmoke mid-leg P210 rebuild must commit >= 2 live non-zero VRAM samples after f==62");
			}
			const ChaosSoakV2::Oracle2ScratchSnapshot o2Main = ExtractOracle2FromLeg(optMain.name, legMain);
			AppendMemorySamplesToOracle3(
				warpMainMemSamples,
				optMain.warmupFrames, env.hardwareMode, 0,
				ChaosSoakV2::VramTransitionKind::LutHotReload, o3Trace);
			// HIGH-4: Tag the deliberate f==62 P210 mid-leg rebuild window as Warmup (still checked against hard ceiling
			// from frame 0, excluded from the P010 steady-state OLS regression), and mark legMain's final settled P010 SDR
			// sample as PostCycleQuiescent so Oracle 3 enforces <= 8.0 MiB retained quiescent drift between legMain and legRec!
			const int preP210Cutoff = 62;
			for (ChaosSoakV2::VramTelemetrySample& qs : o3Trace.samples)
			{
				if (qs.frameIndex >= preP210Cutoff)
					qs.phase = ChaosSoakV2::VramTransitionKind::RendererRebuild;
			}
			for (size_t qi = o3Trace.samples.size(); qi > 0u; --qi)
			{
				ChaosSoakV2::VramTelemetrySample& qs = o3Trace.samples[qi - 1u];
				if (qs.phase != ChaosSoakV2::VramTransitionKind::Warmup && qs.frameIndex < preP210Cutoff)
				{
					qs.phase = ChaosSoakV2::VramTransitionKind::PostCycleQuiescent;
					break;
				}
			}

			ChaosSoakV2::CropBarMaskPolicy barPolicy;
			barPolicy.checkActiveCropBars = true;
			barPolicy.activeRect = { 0, kBarH, kW, kH - kBarH };
			barPolicy.studioLimitedRange = true;
			barPolicy.integerBitDepth = 10;
			barPolicy.allowedIntegerBarLsb = 1u;

			std::vector<std::string> mainShas;
			std::vector<CaptureVerification> mainCaps;
			const ChaosSoakV2::OracleVerdict o4Main = VerifyLegCapturesWithOracle4(
				optMain.name, legMain, kW, kH, ChaosSoakV2::SignalTransferDomain::Sdr10Bit, barPolicy, &mainShas, &mainCaps);
			Assert::IsTrue(mainCaps.size() >= 3u);

			// 3. Adversarial Fault -> Recovery + Surviving-HWND D3D11 Recreate + slots_off + Original Pathway (Oracle 6)
			ChaosSoakV2::Oracle6ParityTrace o6Trace;
			o6Trace.traceName = kTestName;

			ScopedPhysicalHwnd sharedHwnd(kW, kH);
			Assert::IsNotNull(sharedHwnd.hwnd, L"Failed to create surviving offscreen HWND for D3D11 device-recreate");

			// 3a. Adversarial conflicting LUT stage (appearance: on + calibration_lut_stage: libplacebo) ->
			//     deterministically engages FallbackCatalog ID "appearance: calibration LUT" (Rule 4), then
			//     recovers on the surviving HWND with valid LUT stage!
			WaveAChaosConfigSpec faultSpec = spec;
			faultSpec.customSigmaDeltaShader = true;
			faultSpec.repeatReuseCleanCadence = false;
			faultSpec.appearance = "on";
			faultSpec.lutEnabled = true;
			faultSpec.lutPath = env.validLutPath;
			faultSpec.lutStage = "libplacebo";
			if (!env.hardwareMode)
			{
				faultSpec.analysisLane = "off";
				faultSpec.cameraModel = false;
				faultSpec.cameraAheadFit = false;
			}
			// Pre-warm customSigmaDeltaShader + CAM16 appearance="on" unconditionally (hardware & WARP)
			// so optFault hits the warm shader cache on Frame 1 with 0 compile-stall frame drops.
			{
				SoakLegOptions warmFault = optMain;
				warmFault.name = "WarpSmoke-FaultAppearanceAndSigmaDeltaPrewarm";
				warmFault.rateNum = 24000; warmFault.rateDen = 1001;
				warmFault.framePeriodMs = env.hardwareMode ? 42 : 50;
				warmFault.queueDelayBudgetMs = 0;
				warmFault.queueSteadyPolicy = 3;
				warmFault.configText = BuildWaveAChaosConfigText(faultSpec);
				warmFault.onFrame = nullptr;
				warmFault.afterLastFrame = nullptr;
				warmFault.totalFrames = 8;
				warmFault.warmupFrames = 8;
				warmFault.captureAtFrames.clear();
				warmFault.memorySampleStride = 0;
				warmFault.latencySampleStride = 0;
				(void)RunSoakLeg(warmFault, { sdrLetterboxP010 }, env.nvMon, env.cfgPath);
			}
			SoakLegOptions optFault = optMain;
			optFault.name = "WarpSmoke-AdversarialLutConflictFault";
			optFault.rateNum = 24000; optFault.rateDen = 1001;
			optFault.framePeriodMs = env.hardwareMode ? 42 : 50;
			optFault.queueDelayBudgetMs = 0;
			optFault.queueSteadyPolicy = 3;
			optFault.applySnapshotBeforeBuild = true;
			optFault.configText = BuildWaveAChaosConfigText(faultSpec);
			optFault.onFrame = nullptr;
			optFault.afterLastFrame = nullptr;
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
				if (!env.hardwareMode)
				{
					badCubeSpec.analysisLane = "off";
					badCubeSpec.cameraModel = false;
					badCubeSpec.cameraAheadFit = false;
				}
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

			// 3b. Clean recovery leg on the same surviving HWND (D3D11 swapchain/device recreate, appearance off + valid LUT stage;
			//     identical P010 format, queueSteadyPolicy, & config to legMain so PostCycleQuiescent & Oracle 6 compare apples-to-apples)
			WaveAChaosConfigSpec recSpec = spec;
			recSpec.appearance = "off";
			recSpec.lutStage = "auto";
			recSpec.fboFloat32 = "on";
			recSpec.automaticCrop = false;
			recSpec.pipelineSlotsOff.clear();
			SoakLegOptions optRec = optFault;
			optRec.name = "WarpSmoke-CleanRecoverySurvivingHwndRecreate";
			optRec.rateNum = 24000;
			optRec.rateDen = 1001;
			optRec.framePeriodMs = env.hardwareMode ? optMain.framePeriodMs : 60;
			optRec.queueDelayBudgetMs = 0;
			optRec.queueStartupPolicy = 2;
			optRec.queueSteadyPolicy = optMain.queueSteadyPolicy;
			optRec.applySnapshotBeforeBuild = false;
			optRec.configText = BuildWaveAChaosConfigText(recSpec);
			// Derive clean-recovery frame count from Regulator contract (kRebuildFull intentionally floors to T0
			// and restores 1 step after ceil(windowSeconds * (24000 / 1001)) * dwellWindows = 48 * 2 = 96 calm frames,
			// plus queueSteadyPolicy frames for queue-head drain so the restored step is observable on the final frame).
			const VpSkeleton::RegConfig regCfg{};
			const int regRecoveryCalmFrames =
				static_cast<int>(std::ceil(regCfg.windowSeconds * (static_cast<double>(optRec.rateNum) / optRec.rateDen)))
				* regCfg.dwellWindows;
			optRec.warmupFrames = env.hardwareMode ? 4 : 14;
			optRec.totalFrames = env.hardwareMode ? (optRec.warmupFrames + regRecoveryCalmFrames + optRec.queueSteadyPolicy) : 30;
			optRec.captureAtFrames.clear();
			optRec.memorySampleStride = env.hardwareMode ? 4 : 0;
			std::vector<MemorySample> warpRecMemSamples;
			LiveTransitionProgressTracker warpRecProgress(/*transitionFrameIdx=*/optRec.warmupFrames);
			optRec.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
				if (!slotBuf.empty() && !sdrLetterboxP010.empty())
					std::memcpy(slotBuf.data(), sdrLetterboxP010.data(), (std::min)(sdrLetterboxP010.size(), slotBuf.size()));
				if (!env.hardwareMode && f >= 0 && (f % 2 == 0))
				{
					MemorySample ms{};
					ms.frameIndex = f;
					NvidiaAdapterMonitor::QueryProcessRamMiB(ms.workingSetMiB, ms.privateBytesMiB);
					ms.handleCount = GetCurrentProcessHandleCount();
					warpRecMemSamples.push_back(ms);
				}
				warpRecProgress.ObserveFrame(f, h.renderer);
				return FrameAction{};
			};
			optRec.afterLastFrame = [&](SoakRendererHandle& h, VideoStateComPtr&) {
				warpRecProgress.ObserveFinal(optRec.totalFrames, h.renderer);
			};
			ChaosSoakV2::Oracle1LegTrace o1Rec;
			const SoakLegResult legRec = ExecuteSoakLegUnderOracle1(optRec, { sdrLetterboxP010 }, env.nvMon, env.cfgPath, o1Rec);
			LogVectorEngineGlobalDiagIfPresent(optRec.name.c_str(), legRec);
			for (const std::string& cap : legRec.captureJsons) DeleteCaptureFiles(cap);
			if (!env.hardwareMode)
			{
				std::ostringstream wos;
				wos << std::fixed << std::setprecision(2) << "[CHAOS-V2-WARP-MEM] legMain:";
				for (const auto& s : warpMainMemSamples)
					wos << " f" << s.frameIndex << "=" << s.privateBytesMiB;
				wos << " | legRec:";
				for (const auto& s : warpRecMemSamples)
					wos << " f" << s.frameIndex << "=" << s.privateBytesMiB;
				wos << "\n";
				Logger::WriteMessage(wos.str().c_str());
			}
			const int recFrameOffset = optMain.totalFrames + 16; // HIGH-4: strictly non-overlapping frame timeline!
			const size_t o3BeforeRec = o3Trace.samples.size();
			AppendMemorySamplesToOracle3(
				env.hardwareMode ? legRec.memorySamples : warpRecMemSamples,
				env.hardwareMode ? 0 : optRec.warmupFrames, env.hardwareMode, recFrameOffset,
				ChaosSoakV2::VramTransitionKind::SteadyLive, o3Trace);
			if (o3Trace.samples.size() > o3BeforeRec)
				o3Trace.samples.back().phase = ChaosSoakV2::VramTransitionKind::PostCycleQuiescent;

			// 3c. Dolby Vision HDMI tunnel R210 smoke leg on surviving HWND (MED-3: analysis_lane=on + deterministic=on on WARP too!)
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
				dvCfgSpec.deterministicLane = true;
				dvCfgSpec.temporalDetail = env.hardwareMode ? spec.temporalDetail : "off";
				SoakLegOptions optDv = optFault;
				optDv.name = "WarpSmoke-DolbyVisionTunnelR210";
				optDv.applySnapshotBeforeBuild = false;
				optDv.totalFrames = env.hardwareMode ? 12 : 8;
				optDv.captureAtFrames.clear();
				optDv.capturePath = "standard";
				optDv.encoding = VideoFrameEncoding::R210;
				optDv.eotf = EOTF::PQ;
				optDv.colorspace = ColorSpace::BT_2020;
				optDv.rateNum = 24000; optDv.rateDen = 1001;
				optDv.framePeriodMs = 42;
				optDv.queueDelayBudgetMs = 0;
				optDv.queueSteadyPolicy = env.hardwareMode ? 5 : 3;
				optDv.dolbyVisionTunnel = true;
				optDv.onFrame = nullptr;
				optDv.afterLastFrame = nullptr;
				optDv.configText = BuildWaveAChaosConfigText(dvCfgSpec, "standard");
				{
					SoakLegOptions warmDv = optDv;
					warmDv.name = "WarpSmoke-DolbyVisionPrewarm";
					warmDv.reuseHwnd = nullptr;
					warmDv.keepHwndOnClose = false;
					warmDv.totalFrames = 16;
					warmDv.warmupFrames = 16;
					warmDv.captureAtFrames.clear();
					(void)RunSoakLeg(warmDv, { dvFrame }, env.nvMon, env.cfgPath);
					Sleep(2500); // Drain retired VpWarmupReaper shader workers before timed 0-drop optDv leg
				}
				ChaosSoakV2::Oracle1LegTrace o1Dv;
				const SoakLegResult legDv = ExecuteSoakLegUnderOracle1(optDv, { dvFrame }, env.nvMon, env.cfgPath, o1Dv);
				for (const std::string& cap : legDv.captureJsons) DeleteCaptureFiles(cap);
			}

			// AUDIT-3-8-R2-C §4: non-trivial active timed delay-hold (queueDelayBudgetMs > 0) Chaos Soak leg
			// with full capture + Oracle 1/2/4/5 + live budget step transition (250 -> 295 ms) + fallback audit
			// + explicit assertions that timed hold actually activated and exit latency respected budget.
			{
				constexpr int kInitialBudgetMs = 250;
				constexpr int kSteppedBudgetMs = 295;
				constexpr int kBudgetStepFrame = 22;
				SoakLegOptions optDefault250 = optFault;
				optDefault250.name = "WarpSmoke-Default250msDelayBudget";
				optDefault250.applySnapshotBeforeBuild = true;
				optDefault250.queueCapacity = 12;
				optDefault250.rateNum = 24000;
				optDefault250.rateDen = 1001;
				optDefault250.framePeriodMs = env.hardwareMode ? 42 : 55;
				optDefault250.queueDelayBudgetMs = kInitialBudgetMs;
				optDefault250.queueStartupPolicy = 2;
				optDefault250.queueSteadyPolicy = 5;
				optDefault250.totalFrames = 44;
				optDefault250.warmupFrames = 6;
				optDefault250.captureAtFrames = { 16, 30, 40 };
				optDefault250.latencySampleStride = 6;
				optDefault250.memorySampleStride = 0;
				optDefault250.reuseHwnd = sharedHwnd.hwnd;
				optDefault250.keepHwndOnClose = true;
				optDefault250.configText = BuildWaveAChaosConfigText(recSpec);

				bool budgetStepApplied = false;
				LiveTransitionProgressTracker delayProgress(kBudgetStepFrame);
				optDefault250.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
					if (!slotBuf.empty() && !sdrLetterboxP010.empty())
					std::memcpy(slotBuf.data(), sdrLetterboxP010.data(), (std::min)(sdrLetterboxP010.size(), slotBuf.size()));
					if (f == kBudgetStepFrame && !budgetStepApplied && h.extension != nullptr)
					{
						VpvCalls::SetQueueDelayBudget(h.extension, kSteppedBudgetMs);
						budgetStepApplied = true;
					}
					delayProgress.ObserveFrame(f, h.renderer);
					return FrameAction{};
				};
				optDefault250.afterLastFrame = [&](SoakRendererHandle& h, VideoStateComPtr&) {
					delayProgress.ObserveFinal(optDefault250.totalFrames, h.renderer);
				};

				ChaosSoakV2::Oracle1LegTrace o1Default250;
				const SoakLegResult legDefault250 = ExecuteSoakLegUnderOracle1(
					optDefault250, { sdrLetterboxP010 }, env.nvMon, env.cfgPath, o1Default250);
				Assert::IsTrue(legDefault250.created && legDefault250.presented && legDefault250.framesSent >= optDefault250.totalFrames,
					L"Default250msDelayBudget leg must create, present, and send all configured frames");
				Assert::IsTrue(budgetStepApplied,
					L"Default250msDelayBudget leg must apply live 250->295 ms delay budget transition");
				Assert::AreEqual(uint64_t{ 0 }, legDefault250.droppedFrames,
					L"Default250msDelayBudget leg must drop 0 frames");
				Assert::AreEqual(0, legDefault250.logErrorsOrNans,
					L"Default250msDelayBudget leg must report 0 log errors or NaNs");
				Assert::IsTrue(legDefault250.errorDetail.empty(),
					(L"Default250msDelayBudget leg must finish without error: " + std::wstring(legDefault250.errorDetail.begin(), legDefault250.errorDetail.end())).c_str());

				// Oracle 2 (scratch balance) & Oracle 4 (pixel + active-crop bar integrity across pre/post captures).
				const ChaosSoakV2::Oracle2ScratchSnapshot o2Default250 =
					ExtractOracle2FromLeg(optDefault250.name, legDefault250);
				AssertOracleVerdict(
					ChaosSoakV2::EvaluateOracle2ScratchShortageAndBalance(o2Default250), optDefault250.name);
				std::vector<CaptureVerification> default250Caps;
				const ChaosSoakV2::OracleVerdict o4Default250 = VerifyLegCapturesWithOracle4(
					optDefault250.name, legDefault250, kW, kH,
					ChaosSoakV2::SignalTransferDomain::Sdr10Bit, barPolicy, nullptr, &default250Caps);
				AssertOracleVerdict(o4Default250, optDefault250.name);
				Assert::IsTrue(default250Caps.size() >= 3u,
					L"Default250msDelayBudget leg must capture and verify >= 3 frames across 250->295 ms transition");
				for (const std::string& cap : legDefault250.captureJsons) DeleteCaptureFiles(cap);

				// Oracle 5 forward progress after live budget transition.
				const ChaosSoakV2::ForwardProgressSegment delaySeg =
					delayProgress.BuildSegment("default250-post-budget-step-295", 4ULL);
				Assert::IsTrue(
					delayProgress.transitionObserved &&
					!delaySeg.pausedViaSlotsOffOrIdle &&
					delaySeg.finalGpuSourceSeq >= delaySeg.initialGpuSourceSeq + 4ULL,
					L"Default250msDelayBudget leg must continue advancing GPU source sequence after 250->295 ms step");

				// Explicit proof that timed delay hold ACTUALLY activated for both 250 ms and 295 ms
				// (parses QueueDelayHold.inl:208 active hold lines; never satisfied by static "ms total" echo).
				bool sawActive250 = false;
				bool sawActive295 = false;
				double active250HoldMs = 0.0;
				double active295HoldMs = 0.0;
				size_t active250TargetFrames = 0u;
				bool sawHoldDroppedOff = false;
				std::string delayLogDiag;
				for (const std::string& ln : legDefault250.log)
				{
					if (ln.find("Delay budget:") == std::string::npos)
						continue;
					delayLogDiag += ln + "\n";
					if (ln.find("Delay budget: hold off (not feasible)") != std::string::npos ||
						ln.find("Delay budget: hold off (low latency)") != std::string::npos)
					{
						sawHoldDroppedOff = true;
					}
					int parsedBudget = 0;
					int parsedLookAhead = 0;
					double parsedHoldMs = 0.0;
					unsigned long long parsedTarget = 0ULL;
					double parsedFrac = 0.0;
					double parsedPadMs = 0.0;
					const size_t at = ln.find("Delay budget: ");
					if (at != std::string::npos &&
						sscanf_s(ln.c_str() + at + 14,
							"%d ms at %*f Hz (signal %*f Hz): %d look-ahead frames, hold %lf ms = target %llu + %lf frames, padding %lf ms",
							&parsedBudget, &parsedLookAhead, &parsedHoldMs, &parsedTarget, &parsedFrac, &parsedPadMs) == 6)
					{
						if (parsedBudget == kInitialBudgetMs)
						{
							sawActive250 = true;
							active250HoldMs = parsedHoldMs;
							active250TargetFrames = static_cast<size_t>(parsedTarget);
						}
						else if (parsedBudget == kSteppedBudgetMs)
						{
							sawActive295 = true;
							active295HoldMs = parsedHoldMs;
						}
					}
				}
				Assert::IsFalse(sawHoldDroppedOff,
					WideOf("Default250msDelayBudget: timed delay hold unexpectedly fell off!\n" + delayLogDiag).c_str());
				Assert::IsTrue(sawActive250 && active250HoldMs > 0.0 && active250TargetFrames >= 1u,
					WideOf("Default250msDelayBudget: timed delay hold did NOT activate at 250 ms!\n" + delayLogDiag).c_str());
				Assert::IsTrue(sawActive295 && active295HoldMs > active250HoldMs,
					WideOf("Default250msDelayBudget: live 250->295 ms step did NOT increase active holdMs!\n" + delayLogDiag).c_str());

				// Exit-latency budget compliance & non-bypass proof (captureToSubmitMs ends at submit,
				// so upper bound is activeBudgetMs + 1 paced frame period + DelayBudget::kProcessingAllowanceMs).
				Assert::IsTrue(legDefault250.latencySamples.size() >= 3u,
					L"Default250msDelayBudget leg must collect >= 3 live ExitLatencyMs samples");
				const double stepSlackMs = static_cast<double>((std::max)(42, optDefault250.framePeriodMs)) +
					DelayBudget::kProcessingAllowanceMs;
				const int stepRelSampleIdx = kBudgetStepFrame - optDefault250.warmupFrames;
				double maxPreStepExitMs = 0.0;
				double maxPostStepExitMs = 0.0;
				for (const LatencySample& ls : legDefault250.latencySamples)
				{
					Assert::IsTrue(std::isfinite(ls.exitLatencyMs) && ls.exitLatencyMs > 0.0,
						L"Default250msDelayBudget: ExitLatencyMs gauge must be finite and > 0");
					if (ls.frameIndex < stepRelSampleIdx)
					{
						if (ls.exitLatencyMs > maxPreStepExitMs) maxPreStepExitMs = ls.exitLatencyMs;
						Assert::IsTrue(ls.exitLatencyMs <= static_cast<double>(kInitialBudgetMs) + stepSlackMs,
							WideOf("Default250msDelayBudget: pre-step exit latency " +
								std::to_string(ls.exitLatencyMs) + " ms exceeded 250 ms budget + jitter slack " +
								std::to_string(static_cast<double>(kInitialBudgetMs) + stepSlackMs) + " ms").c_str());
					}
					else
					{
						if (ls.exitLatencyMs > maxPostStepExitMs) maxPostStepExitMs = ls.exitLatencyMs;
						Assert::IsTrue(ls.exitLatencyMs <= static_cast<double>(kSteppedBudgetMs) + stepSlackMs,
							WideOf("Default250msDelayBudget: post-step exit latency " +
								std::to_string(ls.exitLatencyMs) + " ms exceeded 295 ms budget + jitter slack " +
								std::to_string(static_cast<double>(kSteppedBudgetMs) + stepSlackMs) + " ms").c_str());
					}
				}
				Assert::IsTrue(maxPreStepExitMs >= active250HoldMs * 0.5,
					WideOf("Default250msDelayBudget: pre-step exit latency " + std::to_string(maxPreStepExitMs) +
						" ms is below half of active holdMs (" + std::to_string(active250HoldMs) +
						" ms), indicating hold was bypassed").c_str());

				// Fallback audit: delay budget / look-ahead must report zero fault tokens.
				for (const ChaosSoakV2::ParsedFallbackEntry& fb : ChaosSoakV2::ParseFallbacksHeading(legDefault250.fallbacksStatus))
				{
					if (fb.id != "delay budget" && fb.id != "look-ahead")
						continue;
					std::string lower = fb.reason;
					std::transform(lower.begin(), lower.end(), lower.begin(),
						[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
					Assert::IsTrue(
						lower.find("fail") == std::string::npos &&
						lower.find("error") == std::string::npos &&
						lower.find("infeasible") == std::string::npos &&
						lower.find("overflow") == std::string::npos &&
						lower.find("timeout") == std::string::npos,
						WideOf("Default250msDelayBudget: unexpected fallback fault on '" + fb.id + "': " + fb.reason).c_str());
				}
			}

			// HIGH-1: Non-vacuous pipeline_slots_off paused-teardown leg — explicitly enable temporal_detail="on",
			// deband_vp="on", and Barco+LED projector drive so pipeline_slots_off MUST actively suppress all 4 slots,
			// AND query VramUsers + skeleton/vp/led_drive status LIVE while rendering BEFORE Destroy()!
			WaveAChaosConfigSpec slotsSpec = recSpec;
			slotsSpec.temporalDetail = "on";
			slotsSpec.debandVp = "on";
			slotsSpec.enableBarcoLoopback = true;
			slotsSpec.enableLedDrive = true;
			slotsSpec.pipelineSlotsOff = "repair.temporal_detail, repair.deband, drive.projector_control, drive.led_compensation";
			SoakLegOptions optSlots = optFault;
			optSlots.name = "WarpSmoke-PipelineSlotsOffPausedTeardown";
			optSlots.applySnapshotBeforeBuild = false;
			optSlots.configText = BuildWaveAChaosConfigText(slotsSpec);
			optSlots.totalFrames = 14;
			optSlots.warmupFrames = 4;
			optSlots.captureAtFrames = { 10 };
			DllVramUsersSnapshot liveSlotsVram{};
			std::string liveSlotsVpStatus;
			std::string liveSlotsSkelStatus;
			std::string liveSlotsLedStatus;
			optSlots.afterLastFrame = [&](SoakRendererHandle& h, VideoStateComPtr&) {
				liveSlotsVram = QueryRendererDllVramUsers();
				CString st;
				if (VpvCalls::GetModuleStatus(h.extension, "vp", st))
					liveSlotsVpStatus = CStringA(st).GetString();
				st.Empty();
				if (VpvCalls::GetModuleStatus(h.extension, "skeleton", st))
					liveSlotsSkelStatus = CStringA(st).GetString();
				st.Empty();
				if (VpvCalls::GetLedDriveStatus(h.extension, st))
					liveSlotsLedStatus = CStringA(st).GetString();
			};
			ChaosSoakV2::Oracle1LegTrace o1Slots;
			const SoakLegResult legSlots = ExecuteSoakLegUnderOracle1(optSlots, { sdrLetterboxP010 }, env.nvMon, env.cfgPath, o1Slots);
			for (const std::string& cap : legSlots.captureJsons) DeleteCaptureFiles(cap);

			ChaosSoakV2::FaultFallbackTransition lutFaultTrans;
			lutFaultTrans.faultLabel = "appearance-lut-stage-conflict-to-clean-recovery";
			lutFaultTrans.expectedFaultFallbackIds = { "appearance: calibration LUT" };
			lutFaultTrans.faultFallbacksHeading = legFault.fallbacksStatus;
			lutFaultTrans.recoveryFallbacksHeading = legRec.fallbacksStatus;
			PopulateExemptStandingFallbacks(legMain.fallbacksStatus, legRec.fallbacksStatus, lutFaultTrans, env.hardwareMode);
			o6Trace.faultTransitions.push_back(lutFaultTrans);

			// 3d. pipeline_original_pathway = on -> strictly 0 VP-V compute / TD passes + LIVE 0 VramUsers mid-run!
			WaveAChaosConfigSpec origSpec = spec;
			origSpec.pipelineOriginalPathway = "on";
			origSpec.customSigmaDeltaShader = false;
			SoakLegOptions optOrig = optFault;
			optOrig.name = "WarpSmoke-OriginalPathwayZeroPass";
			optOrig.totalFrames = 8;
			optOrig.onFrame = nullptr;
			optOrig.expectShaderCounter = false;
			optOrig.applySnapshotBeforeBuild = true;
			optOrig.configText = BuildWaveAChaosConfigText(origSpec);
			DllVramUsersSnapshot liveOrigVram{};
			optOrig.afterLastFrame = [&](SoakRendererHandle&, VideoStateComPtr&) {
				liveOrigVram = QueryRendererDllVramUsers();
			};
			ChaosSoakV2::Oracle1LegTrace o1Orig;
			const SoakLegResult legOrig = ExecuteSoakLegUnderOracle1(optOrig, { sdrLetterboxP010 }, env.nvMon, env.cfgPath, o1Orig);
			for (const std::string& cap : legOrig.captureJsons) DeleteCaptureFiles(cap);

			const DllVramUsersSnapshot postTeardownVram = QueryRendererDllVramUsers();

			const auto origVpLines = VpStatusText::ReadRendererModule<char>(legOrig.vpModuleStatus);
			const auto liveSlotsVpLines = VpStatusText::ReadRendererModule<char>(
				liveSlotsVpStatus.empty() ? legSlots.vpModuleStatus : liveSlotsVpStatus);
			const bool skelHasTd = (liveSlotsSkelStatus.find("temporal detail:") != std::string::npos);
			const bool skelHasDeband = (liveSlotsSkelStatus.find("texture restore / detail pulse / debander:") != std::string::npos);
			const bool liveDisabledSlotVramPresent =
				!liveSlotsVram.available ||
				liveSlotsVram.unpopulatedUsers != 0u ||
				skelHasTd ||
				skelHasDeband;
			const bool slotsTdShown = liveSlotsVpLines.temporalDetail.Shown();
			const bool slotsDebandLog = LegLogDispatchedVpDebander(legSlots);
			const bool slotsLedActive =
				(liveSlotsLedStatus.find("active") != std::string::npos && liveSlotsLedStatus.find("inactive") == std::string::npos);
			const bool liveDisabledSlotPassShown = slotsTdShown || slotsDebandLog || slotsLedActive;
			if (liveDisabledSlotPassShown || liveDisabledSlotVramPresent)
			{
				std::ostringstream sdiag;
				sdiag << "[SLOTS-OFF-DIAG] WarpSmoke"
				      << " tdShown=" << (slotsTdShown ? 1 : 0)
				      << " debandLog=" << (slotsDebandLog ? 1 : 0)
				      << " ledActive=" << (slotsLedActive ? 1 : 0)
				      << " vramAvail=" << (liveSlotsVram.available ? 1 : 0)
				      << " unpopUsers=" << liveSlotsVram.unpopulatedUsers
				      << " skelHasTd=" << (skelHasTd ? 1 : 0)
				      << " skelHasDeband=" << (skelHasDeband ? 1 : 0)
				      << " tdText=[" << liveSlotsVpLines.temporalDetail.text << "]"
				      << " ledStatus=[" << liveSlotsLedStatus << "]\n";
				for (const std::string& ln : legSlots.log)
				{
					if (ln.find("vp_debander") != std::string::npos ||
						ln.find("VideoProcessor deband") != std::string::npos ||
						ln.find("deband") != std::string::npos)
					{
						sdiag << "  [deband-log] " << ln << "\n";
					}
				}
				Logger::WriteMessage(sdiag.str().c_str());
			}

			o6Trace.originalPathway.checked = true;
			o6Trace.originalPathway.legLabel = optOrig.name;
			o6Trace.originalPathway.vpvComputePassDispatches = (legOrig.gpuPasses > 0) ? static_cast<uint64_t>(legOrig.gpuPasses) : 0ULL;
			o6Trace.originalPathway.tdPassDispatches = origVpLines.temporalDetail.Shown() ? 1ULL : 0ULL;
			o6Trace.originalPathway.tdAllocatedGpuBytes =
				liveOrigVram.available ? (liveOrigVram.activeUsers + liveOrigVram.unpopulatedUsers) : 1ULL;
			o6Trace.originalPathway.computeOnceSummaryLogged = (legOrig.gpuPasses >= 0);
			o6Trace.originalPathway.postWarmupVpvShaderCompiles = (std::max)(0LL, legOrig.postWarmupRenderCompiles);

			ChaosSoakV2::TeardownAndRecreateAudit tdAudit;
			tdAudit.eventLabel = "WarpSmoke-SlotsOffAndSurvivingHwndRecreate";
			tdAudit.disabledSlotsPassDispatches = liveDisabledSlotPassShown ? 1ULL : 0ULL;
			tdAudit.disabledSlotsRetainedGpuBytes = liveDisabledSlotVramPresent ? 1ULL : 0ULL;
			tdAudit.liveGpuAllocationsAfterTeardown = postTeardownVram.available ? postTeardownVram.activeUsers : 1ULL;
			tdAudit.vramUsersBytesAfterTeardown = postTeardownVram.available ? postTeardownVram.unpopulatedUsers : 1ULL;
			tdAudit.hungWorkerThreads = (legMain.stopAndDestroyMs < ChaosSoakV2::kDerivedMaxTeardownJoinMs &&
				legRec.stopAndDestroyMs < ChaosSoakV2::kDerivedMaxTeardownJoinMs) ? 0u : 1u;
			o6Trace.teardownAudits.push_back(tdAudit);

			// 4. Oracle 5: stall-free latency window (evaluated strictly on the continuous post-mutation, pre-rebuild
			//    steady window after warpReuseState.completedFrame and before the deliberate f==62 P210 switch) + live submission-counter post-transition
			//    progress + genuine same-sourceSequence repeat_render_reuse invalidation!
			const int postMutStartF = (warpReuseState.completedFrame >= 0) ? (warpReuseState.completedFrame + 1) : 23;
			std::vector<LatencySample> preRebuildLatSamples;
			for (const auto& s : legMain.latencySamples)
			{
				if (s.frameIndex >= (postMutStartF - optMain.warmupFrames) && s.frameIndex < (62 - optMain.warmupFrames))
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
			o5Trace.segments.push_back(warpMainProgress.BuildSegment("main-post-live-mutation", 4ULL));
			o5Trace.segments.push_back(warpRebuildProgress.BuildSegment("main-post-p210-midleg-rebuild", 4ULL));
			o5Trace.segments.push_back(warpRecProgress.BuildSegment("post-recovery-surviving-hwnd", 4ULL));
			o5Trace.reuseChecks.push_back(
				BuildVerifiedRepeatReuseCheck("live-alt-lut-and-td-mutation", warpReuseState, mainCaps));

			const ChaosSoakV2::AllOraclesBundleResult bundle =
				ChaosSoakV2::EvaluateAllSixOracles(o1Main, o2Main, o3Trace, o4Main, o5Trace, o6Trace);
			Assert::IsTrue(bundle.allPassed, WideOf(bundle.combinedFailureReport).c_str());

			runGuard.MarkPassed("\"oracles_passed\":6,\"state_rebuilds\":" + std::to_string(legMain.stateRebuilds));
			journal.MarkSessionPassed();
		}

		// =====================================================================
		// MED-3: Live VpvHostAccess::OnFrameDequeued Epoch-Ordering Regression
		//        (analysis_lane=on + VP_DEBUG_COMPUTE_ONCE=1 across Reset,
		//         SourceDiscontinuity, and in-place Rate/FormatChange on GpuWarp)
		// =====================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(ChaosSoakV2_LiveDequeueEpochOrderingAcrossDiscontinuityAndFormatChange_GpuWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ChaosSoakV2_LiveDequeueEpochOrderingAcrossDiscontinuityAndFormatChange_GpuWarp)
		{
			static constexpr const char* kTestName =
				"ChaosSoakV2_LiveDequeueEpochOrderingAcrossDiscontinuityAndFormatChange_GpuWarp";
			ChaosSoakSessionEnv env;
			if (!env.InitializeWarpOrGpu(kTestName, "vpv-chaos-v2-dequeue-epoch"))
				return;

			constexpr int kW = 320;
			constexpr int kH = 180;
			constexpr int kBarH = 22;
			std::vector<BYTE> sdrP010 = BuildGrainAndEdgeFrameP010(kW, kH, 777u);
			ApplyLetterboxP010(sdrP010, kW, kH, kBarH, kBarH);

			// Enable analysis_lane=on (FramePhase::Begin acquires P1/P4) + automatic_crop=true & grain_separation=minimal
			// (FramePhase::Entrance acquires P1/P4) under VP_DEBUG_COMPUTE_ONCE=1. If OnFrameDequeued notifies
			// Discontinuity or FormatChange AFTER FramePhase::Begin (reverting LvrHostIngressAndQueue.cpp:1409-1447),
			// SkeletonMemo::BumpEpoch fires between Begin and Entrance on the same frame and forces duplicate
			// P1/P4 recomputation, deterministically engaging "compute-once" fallback!
			WaveAChaosConfigSpec spec;
			spec.temporalDetail = "off";
			spec.grainSeparation = "minimal";
			spec.debandVp = "off";
			spec.automaticCrop = true;
			spec.analysisLane = "on";
			spec.skeletonGpuGap = env.hardwareMode;
			spec.deterministicLane = false;
			spec.cameraModel = false;
			spec.cameraAheadFit = false;
			spec.cameraLink = "report";
			spec.fastObjects = false;
			spec.appearance = "off";
			spec.customSigmaDeltaShader = false;
			spec.lutEnabled = false;

			SoakLegOptions opt;
			opt.name = "WarpDequeueEpochOrdering-DiscontinuityAndFormatChange";
			opt.plainConfig = true;
			opt.configText = BuildWaveAChaosConfigText(spec);
			opt.width = kW; opt.height = kH;
			opt.windowWidth = kW; opt.windowHeight = kH;
			opt.encoding = VideoFrameEncoding::P010;
			opt.rateNum = 24000; opt.rateDen = 1001;
			opt.framePeriodMs = 150;
			opt.queueCapacity = 10;
			opt.queueDelayBudgetMs = 265;
			opt.queueStartupPolicy = 2;
			opt.queueSteadyPolicy = 3;
			opt.totalFrames = 28;
			opt.warmupFrames = 4;
			opt.allowOccludedOffscreen = true;

			// Pre-warm both SDR REC_709 and PQ BT_2020 shader pipelines (+ DbgHelp symbols) at 320x180 before the
			// timed dequeue-epoch leg so the in-place f == 20 SDR -> PQ transition hits the shader cache with 0 drops.
			{
				SoakLegOptions warmSdr = opt;
				warmSdr.name = "WarpDequeueEpochOrdering-SdrPrewarm";
				warmSdr.framePeriodMs = env.hardwareMode ? 42 : 45;
				warmSdr.queueDelayBudgetMs = 265;
				warmSdr.totalFrames = 24;
				warmSdr.warmupFrames = 24;
				(void)RunSoakLeg(warmSdr, { sdrP010 }, env.nvMon, env.cfgPath);

				SoakLegOptions warmPq = warmSdr;
				warmPq.name = "WarpDequeueEpochOrdering-PqPrewarm";
				warmPq.eotf = EOTF::PQ;
				warmPq.colorspace = ColorSpace::BT_2020;
				warmPq.totalFrames = 24;
				warmPq.warmupFrames = 24;
				(void)RunSoakLeg(warmPq, { sdrP010 }, env.nvMon, env.cfgPath);
			}

			bool injectedReset = false;
			bool injectedDiscontinuity = false;
			bool injectedRateFormatChange = false;
			bool inPlaceRateAccepted = false;
			Oracle1TrackedSourceBuffer discontSourceBuf;
			opt.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr& state, std::vector<BYTE>& slotBuf) -> FrameAction {
				FrameAction act;
				slotBuf.resize(sdrP010.size());
				std::memcpy(slotBuf.data(), sdrP010.data(), sdrP010.size());
				act.customBuffer = &slotBuf;

				if (f == 8 && !injectedReset)
				{
					act.resetBefore = true;
					injectedReset = true;
				}
				else if (f == 14 && !injectedDiscontinuity && h.renderer != nullptr)
				{
					// Inject explicit VideoFrame with IsSourceDiscontinuity() == true directly into m_frameQueue
					// so VpvHostAccess::OnFrameDequeued fires QueueEvent::Discontinuity on dequeue!
					const timingclocktime_t stamp = h.clock.TimingClockNow();
					VideoFrame discontVf(sdrP010.data(), 400014ULL, stamp, &discontSourceBuf, stamp);
					discontVf.SetSourceDiscontinuity(true);
					h.renderer->OnVideoFrame(discontVf);
					injectedDiscontinuity = true;
					act.reanchorClock = true;
				}
				else if (f == 20 && !injectedRateFormatChange && h.renderer != nullptr)
				{
					// In-place transfer/gamut change (SDR REC_709 -> PQ BT_2020 on same 320x180 23.976 P010 displayMode):
					// OnVideoState returns true (zero renderer rebuild!), causing !SameDejudderVideoState -> QueueEvent::FormatChange on dequeue!
					state = MakeVideoState(kW, kH, VideoFrameEncoding::P010, 24000, 1001,
						EOTF::PQ, ColorSpace::BT_2020, 1000.0, 250.0, false);
					inPlaceRateAccepted = h.renderer->OnVideoState(state);
					if (!inPlaceRateAccepted)
						act.rebuildRendererForState = true;
					injectedRateFormatChange = true;
				}
				return act;
			};

			ChaosSoakV2::Oracle1LegTrace o1;
			const SoakLegResult leg = ExecuteSoakLegUnderOracle1(opt, { sdrP010 }, env.nvMon, env.cfgPath, o1);
			Assert::IsTrue(injectedReset && injectedDiscontinuity && injectedRateFormatChange,
				L"MED-3: all three dequeue-epoch stimuli (Reset, SourceDiscontinuity, FormatChange) must execute");
			Assert::AreEqual(1L, discontSourceBuf.references.load(std::memory_order_acquire),
				L"MED-1/MED-3: discontinuity frame sourceBuffer must release all COM refs by leg teardown");
			Assert::IsTrue(inPlaceRateAccepted && leg.stateRebuilds == 0,
				L"MED-3: in-place transfer/gamut OnVideoState must apply without rebuilding renderer");

			std::string computeOnceSummaryLine;
			std::string computeOnceDiag;
			bool sawDuplicateLine = false;
			for (const std::string& ln : leg.log)
			{
				if (ln.find("Compute-once") == std::string::npos)
					continue;
				if (ln.find("Compute-once gpu rule-unmatched") != std::string::npos ||
					ln.find("Compute-once not-instrumented") != std::string::npos)
				{
					continue;
				}
				computeOnceDiag += ln + "\n";
				if (ln.find("Compute-once DUPLICATE") != std::string::npos)
					sawDuplicateLine = true;
				if (ln.find("Compute-once summary ") != std::string::npos)
					computeOnceSummaryLine = ln;
			}
			const std::string fullDiag = "fallbacksStatus:\n" + leg.fallbacksStatus + "\ncomputeOnceLog:\n" + computeOnceDiag;
			Assert::IsFalse(computeOnceSummaryLine.empty(),
				WideOf("MED-3: VP_DEBUG_COMPUTE_ONCE=1 did not emit Compute-once summary line!\n" + fullDiag).c_str());
			Assert::IsFalse(sawDuplicateLine,
				WideOf("MED-3: Compute-once DUPLICATE detected across Discontinuity/FormatChange!\n" + fullDiag).c_str());
			Assert::IsTrue(
				computeOnceSummaryLine.find(" duplicates 0 ") != std::string::npos &&
				computeOnceSummaryLine.find(" hidden-copies 0 ") != std::string::npos &&
				computeOnceSummaryLine.find(" gpu-unattributed 0 ") != std::string::npos &&
				computeOnceSummaryLine.find(" gpu-hidden-copies 0 ") != std::string::npos,
				WideOf("MED-3: Compute-once summary reported non-zero duplicates/hidden-copies/unattributed!\n" + fullDiag).c_str());
			if (leg.fallbacksStatus.find("compute-once:") != std::string::npos)
			{
				Assert::IsTrue(
					leg.fallbacksStatus.find("compute-once: 0 duplicate units, 0 hidden copies, 0 unattributed passes") != std::string::npos,
					WideOf("MED-3: compute-once fallback reported duplicate/hidden/unattributed violation!\n" + fullDiag).c_str());
			}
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
			// legA executes a live-only LUT+TD+analysis_lane(on->off) toggle at real frame 24, 3 GPU captures
			// at {16, 36, 44}, and SkeletonModule's one-time kReconfigureMinFrames=60 check; measure steady-state
			// VRAM across all post-reconfigure samples (f >= 56, 8 flat samples through f84).
			o3Trace.warmupEndFrame = 56;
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
			//    HDR10+ side-data + LUT hot-reload + repeat_render_reuse live invalidation (Oracles 1..5)
			// MED-10: Seed 4K60-Lean defaults FIRST, then apply generator steps (preserving generator-driven
			// tdLookaheadFrames, tdMode, tdAnchoredCarry, tdStatsPooling, tdSubpixelDebias, tdLimitKappa,
			// cameraAheadFit, etc.), pinning only the minimal 4K60-Lean contract keys afterwards.
			WaveAChaosConfigSpec lean4k;
			lean4k.tdLookaheadFrames = 4;
			lean4k.tdMode = "cell";
			lean4k.tdAnchoredCarry = "on";
			lean4k.tdGamesMode = "off";
			lean4k.latencyMode = "standard";
			lean4k.lutStage = "auto";
			for (size_t i = 0; i < 8u && i < waveSealSteps.size(); ++i)
				ApplyGeneratorValidStepToSpec(waveSealSteps[i], env, lean4k);
			lean4k.temporalDetail = "on";
			lean4k.tdLookaheadFrames = 4; // Keeps queueSteadyPolicy=5 >= 1+4 and lock-step tSteady+1=6 <= kAheadCeiling+1
			lean4k.tdChromaWeights = "reuse_luma"; // 4K60-Lean chroma weight reuse
			lean4k.grainSeparation = "lean";
			lean4k.fboFloat32 = "on";
			lean4k.dejudderWarpStage = "rendered";
			lean4k.repeatRenderReuse = "on";
			lean4k.repeatReuseCleanCadence = true;
			lean4k.appearance = "off";
			lean4k.lutEnabled = true;
			lean4k.lutPath = env.validLutPath;
			lean4k.customSigmaDeltaShader = false; // Exercised on legB/legFault; temporal-free cadence lets RepeatRenderReuse reuse genuinely
			lean4k.enableBarcoLoopback = true;

			const std::string liveToggle1Path = env.workFolder->Path() + "\\waveseal_live_toggle1.cfg";
			std::string liveToggle1CfgText;
			{
				// Strictly LIVE-ONLY mutation (live-safe generator steps + LUT hot-reload + live TD toggles,
				// keeping rebuild-only keys fbo_float32, dejudder_warp_stage, and param_* identical to lean4k)
				// so ApplyConfigLiveOrAssert proves genuine live repeat_render_reuse invalidation (reqRestart == false)!
				WaveAChaosConfigSpec t1 = lean4k;
				for (size_t i = 8u; i < 16u && i < waveSealSteps.size(); ++i)
					ApplyGeneratorLiveOnlyStepToSpec(waveSealSteps[i], env, t1);
				t1.lutPath = env.altLutPath;
				t1.lutStage = "vp";
				t1.tdGamesMode = "on";
				t1.tdStatsPooling = "two_frame_same_role";
				t1.tdSubpixelDebias = "on";
				t1.latencyMode = "standard";
				t1.analysisLane = "off";
				t1.cameraAheadFit = false;
				liveToggle1CfgText = BuildWaveAChaosConfigText(t1);
				std::ofstream f(liveToggle1Path, std::ios::trunc);
				f << liveToggle1CfgText;
			}

			double vramAfterWarmPreLegAMiB = 0.0;
			const auto logVramCheckpoint = [&](const char* label) -> double {
				const double mib = env.nvMon.QueryLocalVramMiB(true);
				std::ostringstream os;
				os << std::fixed << std::setprecision(2)
				   << "[CHAOS-V2-VRAM] checkpoint=" << label << " localVramMiB=" << mib << "\n";
				Logger::WriteMessage(os.str().c_str());
				return mib;
			};
			const auto logLegMemSamples = [&](const char* label, const std::vector<MemorySample>& samples) {
				std::ostringstream os;
				os << std::fixed << std::setprecision(2) << "[CHAOS-V2-VRAM] leg=" << label << " samples(" << samples.size() << "):";
				for (const auto& s : samples)
					os << " f" << s.frameIndex << "=" << s.vramMiB;
				os << "\n";
				Logger::WriteMessage(os.str().c_str());
			};
			logVramCheckpoint("before-warmOpt");

			const Hdr10PlusMetadata hdr10PlusMetaA = MakeSyntheticHdr10PlusDynamicMeta(1000.0, 0.50, 0.55);
			const Hdr10PlusMetadata hdr10PlusMetaB = MakeSyntheticHdr10PlusDynamicMeta(2500.0, 0.38, 0.48);

			const auto drain4kMotionWarmupToCache = [](
				SoakRendererHandle& h,
				const std::vector<BYTE>& frameBytes,
				std::array<Oracle1TrackedSourceBuffer, 16>& callerOwnedBufs,
				int framePeriodMs) {
				if (h.renderer == nullptr || frameBytes.empty())
					return;
				uint64_t seq = 1000ULL;
				size_t ringCursor = 0u;
				auto pushOne = [&]() {
					PumpWindowMessages();
					const size_t slot = (ringCursor++) % callerOwnedBufs.size();
					const timingclocktime_t stamp = h.clock.TimingClockNow();
					VideoFrame vf(const_cast<BYTE*>(frameBytes.data()), seq++, stamp, &callerOwnedBufs[slot], stamp);
					h.renderer->OnVideoFrame(vf);
					PumpWindowMessages();
					std::this_thread::sleep_for(std::chrono::milliseconds((std::max)(15, framePeriodMs)));
				};
				pushOne();
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(18);
				while (std::chrono::steady_clock::now() < deadline)
				{
					CString st;
					if (VpvCalls::GetFallbacksStatus(h.extension, st))
					{
						const std::string fb(CStringA(st).GetString());
						if (fb.find("warm-up") == std::string::npos)
							break;
					}
					pushOne();
				}
				// Feed 3 final frames so OnFrameDequeued completes Adopt() + writes WarmCacheMarker into pl_cache before Close()!
				for (int i = 0; i < 3; ++i)
					pushOne();
			};

			// Pre-warm DbgHelp PDB symbolization (VP_DEBUG_COMPUTE_ONCE=1) + 3840x2160 PQ, HDR10+ DTM, & MotionWarmupJob
			// WarmCacheMarker into VP_TEST_SHADER_CACHE_DIR before the timed 4K60-Lean matrix leg.
			// Run the lightweight liveToggle1 prewarm FIRST and the full 28-frame lean4k prewarm SECOND so the GPU
			// finishes warm in P0 on lean4k's exact pipeline immediately before opt4k opens.
			{
				SoakLegOptions warmBase;
				warmBase.plainConfig = true;
				warmBase.width = k4kW; warmBase.height = k4kH;
				warmBase.windowWidth = 1920; warmBase.windowHeight = 1080;
				warmBase.encoding = VideoFrameEncoding::P010;
				warmBase.eotf = EOTF::PQ;
				warmBase.colorspace = ColorSpace::BT_2020;
				warmBase.rateNum = 24000; warmBase.rateDen = 1001;
				warmBase.framePeriodMs = 60;
				warmBase.queueCapacity = 12;
				warmBase.queueDelayBudgetMs = 0;
				warmBase.allowOccludedOffscreen = true;

				std::array<Oracle1TrackedSourceBuffer, 16> warmToggle1DrainBufs;
				SoakLegOptions warmOptToggle1 = warmBase;
				warmOptToggle1.name = "WaveSeal-4K60Lean-LiveToggle1ShaderPrewarm";
				warmOptToggle1.configText = liveToggle1CfgText;
				warmOptToggle1.totalFrames = 8;
				warmOptToggle1.warmupFrames = 8;
				warmOptToggle1.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
					FrameAction act;
					if (h.renderer != nullptr && f >= 4)
						(void)VpvCalls::NoteNextFrameHdr10Plus(h.renderer, hdr10PlusMetaA);
					slotBuf.resize(frame4kHdrPqP010.size());
					std::memcpy(slotBuf.data(), frame4kHdrPqP010.data(), frame4kHdrPqP010.size());
					act.customBuffer = &slotBuf;
					return act;
				};
				warmOptToggle1.afterLastFrame = [&](SoakRendererHandle& h, VideoStateComPtr&) {
					drain4kMotionWarmupToCache(h, frame4kHdrPqP010, warmToggle1DrainBufs, warmOptToggle1.framePeriodMs);
				};
				const SoakLegResult warmToggle1Leg = RunSoakLeg(warmOptToggle1, { frame4kHdrPqP010 }, env.nvMon, env.cfgPath);
				Assert::IsTrue(warmToggle1Leg.created, WideOf(warmOptToggle1.name + ": pre-warm renderer failed to open: " + warmToggle1Leg.errorDetail).c_str());
				Assert::AreEqual(0, warmToggle1Leg.logErrorsOrNans,
					WideOf(warmOptToggle1.name + ": unexpected pre-warm renderer error/NaN: " + warmToggle1Leg.errorDetail).c_str());

				std::array<Oracle1TrackedSourceBuffer, 16> warmOptDrainBufs;
				SoakLegOptions warmOpt = warmBase;
				warmOpt.name = "WaveSeal-4K60Lean-ShaderAndSymbolPrewarm";
				warmOpt.configText = BuildWaveAChaosConfigText(lean4k);
				warmOpt.totalFrames = 28;
				warmOpt.warmupFrames = 28;
				warmOpt.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
					FrameAction act;
					if (h.renderer != nullptr && f >= 10)
						(void)VpvCalls::NoteNextFrameHdr10Plus(h.renderer, (f >= 18) ? hdr10PlusMetaB : hdr10PlusMetaA);
					slotBuf.resize(frame4kHdrPqP010.size());
					std::memcpy(slotBuf.data(), frame4kHdrPqP010.data(), frame4kHdrPqP010.size());
					act.customBuffer = &slotBuf;
					return act;
				};
				warmOpt.afterLastFrame = [&](SoakRendererHandle& h, VideoStateComPtr&) {
					drain4kMotionWarmupToCache(h, frame4kHdrPqP010, warmOptDrainBufs, warmOpt.framePeriodMs);
				};
				const SoakLegResult warmLeg = RunSoakLeg(warmOpt, { frame4kHdrPqP010 }, env.nvMon, env.cfgPath);
				Assert::IsTrue(warmLeg.created, WideOf(warmOpt.name + ": pre-warm renderer failed to open: " + warmLeg.errorDetail).c_str());
				Assert::AreEqual(0, warmLeg.logErrorsOrNans,
					WideOf(warmOpt.name + ": unexpected pre-warm renderer error/NaN: " + warmLeg.errorDetail).c_str());

				// Replace unconditional 3.5 s idle (which drops the GPU into P8 210/405 MHz) with a short
				// bounded VRAM-settle poll (50 ms cadence, <= 400 ms cap) so legA starts with GPU awake in P0.
				const auto warmDrainDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
				double prevWarmVramMiB = env.nvMon.QueryLocalVramMiB(true);
				int flatWarmVramCount = 0;
				while (prevWarmVramMiB > 64.0 && std::chrono::steady_clock::now() < warmDrainDeadline)
				{
					Sleep(50);
					const double curWarmVramMiB = env.nvMon.QueryLocalVramMiB(true);
					if (curWarmVramMiB <= 64.0)
						break;
					if (std::fabs(curWarmVramMiB - prevWarmVramMiB) <= 1.0)
					{
						if (++flatWarmVramCount >= 2)
							break;
					}
					else
					{
						flatWarmVramCount = 0;
					}
					prevWarmVramMiB = curWarmVramMiB;
				}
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
			// Instrumented 4K leg (ComputeOnce ~1,091 GPU passes): 48 ms stays strictly below both the 1.5x
			// (62.56 ms) PPM break cliff and pre-5s StaleBacklogAgeThresholdMs(23.976, 5) = 250.25 ms (5*48=240 ms)
			// while keeping +4.5 ms/frame positive drain headroom over ~43.5 ms thermally throttled GPU+CPU work.
			// (Un-instrumented real-time 24p latency stays pinned at 42 ms in opt4kRealtime below.)
			opt4k.rateNum = 24000; opt4k.rateDen = 1001;
			opt4k.framePeriodMs = 48;
			opt4k.queueCapacity = 12;
			opt4k.queueDelayBudgetMs = 0;
			opt4k.queueStartupPolicy = 2;
			opt4k.queueSteadyPolicy = 5;
			opt4k.totalFrames = 116;
			opt4k.warmupFrames = 12;
			opt4k.allowOccludedOffscreen = true;
			// Pre/post same-sourceSequence reuse captures are requested lock-step upon preTotal >= 2;
			// arm the 3rd steady-state HDR10+ capture on the final frame (f == totalFrames - 1) right before
			// OnVideoFrame so Bill's synchronous ~90-115 ms 16-bit PNG disk write completes cleanly at
			// queue_before == target (5) instead of tripping the 2*48=96 ms mid-stream RenderStall cliff.
			opt4k.captureAtFrames.clear();
			opt4k.memorySampleStride = 4;
			opt4k.latencySampleStride = 9; // 9 * 42 ms = 378 ms ExitLatencyMs() per-submitted-frame sampling (matches Endurance 4K)

			SameSourceSeqReuseHandshakeState legAReuseState;
			LiveTransitionProgressTracker legAProgress(/*transitionFrameIdx=*/52);
			size_t legAFinalCapBaseline = 0u;
			bool legAFinalCapArmed = false;
			opt4k.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
				FrameAction act;
				RunSameSourceSeqCadenceReuseAndLiveInvalidation(
					f, /*preInjectFrame=*/18, /*mutateDeadlineFrame=*/52, h, opt4k, frame4kHdrPqP010,
					liveToggle1Path, "WaveSeal 4K60-Lean live toggle", legAReuseState, act);
				if (legAReuseState.completedFrame == f)
					legAProgress.transitionFrame = f;
				legAProgress.ObserveFrame(f, h.renderer);
				if (h.renderer != nullptr && legAReuseState.completed && f >= 58)
				{
					(void)VpvCalls::NoteNextFrameHdr10Plus(
						h.renderer, (f >= 78) ? hdr10PlusMetaB : hdr10PlusMetaA);
				}
				if (h.renderer != nullptr && f == opt4k.totalFrames - 1 && !legAFinalCapArmed)
				{
					legAFinalCapBaseline = CountCompletedCapturesInLog();
					CString capSt;
					Assert::IsTrue(h.renderer->RequestRenderedOutputCapture(capSt),
						L"WaveSeal-4K60Lean-FullMatrix: final steady-state RequestRenderedOutputCapture failed");
					legAFinalCapArmed = true;
				}
				slotBuf.resize(frame4kHdrPqP010.size());
				std::memcpy(slotBuf.data(), frame4kHdrPqP010.data(), frame4kHdrPqP010.size());
				act.customBuffer = &slotBuf;
				return act;
			};
			opt4k.afterLastFrame = [&](SoakRendererHandle& h, VideoStateComPtr&) {
				if (legAFinalCapArmed)
				{
					const auto capDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
					while (CountCompletedCapturesInLog() < legAFinalCapBaseline + 1u &&
						std::chrono::steady_clock::now() < capDeadline)
					{
						PumpWindowMessages();
						std::this_thread::sleep_for(std::chrono::milliseconds(5));
					}
					Assert::IsTrue(CountCompletedCapturesInLog() >= legAFinalCapBaseline + 1u,
						L"WaveSeal-4K60Lean-FullMatrix: final steady-state capture did not complete before teardown");
				}
				legAProgress.ObserveFinal(opt4k.totalFrames, h.renderer);
			};

			ChaosSoakV2::Oracle1LegTrace o1LegA;
			vramAfterWarmPreLegAMiB = logVramCheckpoint("after-warmOpt-before-legA");
			const SoakLegResult legA = ExecuteSoakLegUnderOracle1(
				opt4k, { frame4kHdrPqP010 }, env.nvMon, env.cfgPath, o1LegA, false, &legAReuseState.skips);
			logLegMemSamples("legA-4K60Lean", legA.memorySamples);
			logVramCheckpoint("after-legA-closed");
			const ChaosSoakV2::Oracle2ScratchSnapshot o2LegA = ExtractOracle2FromLeg(opt4k.name, legA);
			AppendMemorySamplesToOracle3(legA.memorySamples, 0, true, 0,
				ChaosSoakV2::VramTransitionKind::SteadyLive, o3Trace);

			ChaosSoakV2::CropBarMaskPolicy barPolicyA;
			barPolicyA.checkActiveCropBars = true;
			// 4K 268px letterbox downscaled 2x to 1080p = 134px; subtract ceil(3/2) = 2px for Lanczos3 3-tap filter half-support.
			barPolicyA.activeRect = { 0, 132, 1920, 1080 - 132 };
			barPolicyA.studioLimitedRange = true;
			barPolicyA.integerBitDepth = 10;
			barPolicyA.allowedIntegerBarLsb = 1u;

			std::vector<std::string> shasLegA;
			std::vector<CaptureVerification> capsLegA;
			const ChaosSoakV2::OracleVerdict o4LegA = VerifyLegCapturesWithOracle4(
				opt4k.name, legA, 1920, 1080, ChaosSoakV2::SignalTransferDomain::Hdr10Pq, barPolicyA, &shasLegA, &capsLegA);
			Assert::IsTrue(capsLegA.size() >= 3u);

			// HIGH-3: Dedicated un-instrumented (VP_DEBUG_COMPUTE_ONCE=0) 4K 23.976p real-time frame-budget proof
			// verifying 4K60-Lean TD v2 renders at 42 ms nominal cadence with 0 dropped frames and median GPU <= 41.71 ms!
			{
				// Bounded VRAM-settle poll (50 ms cadence, <= 3000 ms only while reaper VRAM > 64 MiB):
				// avoids an unconditional 3.5 s idle that drops the GPU into P8 (210/405 MHz) when
				// legA already closed at 0 MiB, matching legA's pre-warm settle above.
				const auto reaperDrainDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
				while (env.nvMon.QueryLocalVramMiB(true) > 64.0 && std::chrono::steady_clock::now() < reaperDrainDeadline)
					Sleep(50);
				(void)logVramCheckpoint("after-legA-reaper-drained");
				ScopedEnvVar uninstComputeOnce("VP_DEBUG_COMPUTE_ONCE", "0");
				SoakLegOptions opt4kRealtime;
				opt4kRealtime.name = "WaveSeal-4K60Lean-UninstrumentedRealtime42msBudget";
				opt4kRealtime.plainConfig = true;
				opt4kRealtime.configText = BuildWaveAChaosConfigText(lean4k);
				opt4kRealtime.width = k4kW; opt4kRealtime.height = k4kH;
				opt4kRealtime.windowWidth = 1920; opt4kRealtime.windowHeight = 1080;
				opt4kRealtime.encoding = VideoFrameEncoding::P010;
				opt4kRealtime.eotf = EOTF::PQ;
				opt4kRealtime.colorspace = ColorSpace::BT_2020;
				opt4kRealtime.rateNum = 24000; opt4kRealtime.rateDen = 1001;
				opt4kRealtime.framePeriodMs = 42;
				opt4kRealtime.queueCapacity = 10;
				opt4kRealtime.queueDelayBudgetMs = 0;
				opt4kRealtime.queueStartupPolicy = 2;
				opt4kRealtime.queueSteadyPolicy = 4; // Backing ring invariant: queueCapacity (10) >= steadyPolicy (4) + 2 spare + 4 lookahead headroom (MotionAhead.h default), keeping queueDelayBudgetMs=0 (~4 frames at 23.976p = ~167 ms), rtColdPrimeDrops <= 3 & 42 ms pacing intact
				opt4kRealtime.totalFrames = 32;
				opt4kRealtime.warmupFrames = 8;
				opt4kRealtime.allowOccludedOffscreen = true;
				uint64_t rtColdPrimeDrops = 0ULL;
				bool rtLatchedPrime = false;
				opt4kRealtime.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
					FrameAction act;
					if (!rtLatchedPrime && f == opt4kRealtime.warmupFrames && h.renderer != nullptr)
					{
						rtColdPrimeDrops = h.renderer->DroppedFrameCount();
						rtLatchedPrime = true;
					}
					slotBuf.resize(frame4kHdrPqP010.size());
					std::memcpy(slotBuf.data(), frame4kHdrPqP010.data(), frame4kHdrPqP010.size());
					act.customBuffer = &slotBuf;
					return act;
				};
				ChaosSoakV2::Oracle1LegTrace o1Rt;
				const SoakLegResult legRt = ExecuteSoakLegUnderOracle1(
					opt4kRealtime, { frame4kHdrPqP010 }, env.nvMon, env.cfgPath, o1Rt);
				const uint64_t rtSteadyDrops =
					(legRt.droppedFrames >= rtColdPrimeDrops) ? (legRt.droppedFrames - rtColdPrimeDrops) : legRt.droppedFrames;
				Assert::AreEqual(uint64_t{ 0 }, rtSteadyDrops,
					L"Un-instrumented 4K60-Lean 23.976p real-time leg must drop 0 steady-state frames at 42 ms pacing");
				Assert::IsTrue(rtColdPrimeDrops <= 3ULL,
					L"Un-instrumented 4K60-Lean cold Frame-1 prime drops exceeded derived 3-frame startup bound");
				Assert::IsFalse(legRt.gpuMs.empty(),
					L"Un-instrumented 4K60-Lean real-time leg must report GPU render timings");
				std::vector<double> sortedGpu = legRt.gpuMs;
				std::sort(sortedGpu.begin(), sortedGpu.end());
				const double medianGpuMs = sortedGpu[sortedGpu.size() / 2u];
				const size_t p95Idx = (sortedGpu.size() * 95u) / 100u;
				const double p95GpuMs = sortedGpu[(std::min)(p95Idx, sortedGpu.size() - 1u)];
				constexpr double kFrameBudget23976Ms = (1000.0 * 1001.0) / 24000.0;
				{
					std::ostringstream rtLog;
					rtLog << std::fixed << std::setprecision(2)
					      << "[CHAOS-V2-REALTIME-4K60] coldPrimeDrops=" << rtColdPrimeDrops
					      << " steadyDrops=" << rtSteadyDrops
					      << " gpuMs(min=" << sortedGpu.front()
					      << " med=" << medianGpuMs
					      << " p95=" << p95GpuMs
					      << " max=" << sortedGpu.back() << ") budget=" << kFrameBudget23976Ms << "ms\n";
					Logger::WriteMessage(rtLog.str().c_str());
				}
				Assert::IsTrue(medianGpuMs <= kFrameBudget23976Ms && p95GpuMs <= 1.05 * kFrameBudget23976Ms,
					WideOf("Un-instrumented 4K60-Lean GPU frame time (med=" + std::to_string(medianGpuMs) +
						" ms, p95=" + std::to_string(p95GpuMs) +
						" ms) exceeded 23.976p budget (" + std::to_string(kFrameBudget23976Ms) + " ms)").c_str());
			}

			// 3. Leg B: Multi-format HLG P210 -> SDR 4:3 pillarbox P010 + anamorphic + blank_* + mid-leg rebuild
			//    + Dolby Vision tunnel R210 on surviving HWND (D3D11 device-recreate lifecycle)
			ScopedPhysicalHwnd sharedHdHwnd(kHdW, kHdH);
			Assert::IsNotNull(sharedHdHwnd.hwnd, L"Failed to create surviving 1080p HWND for WaveSeal D3D11 recreate");

			WaveAChaosConfigSpec multiFmt = lean4k;
			multiFmt.customSigmaDeltaShader = true;
			multiFmt.automaticCrop = false;   // Automatic crop exercised on 4K legA; legB verifies manual blank_left/blank_bottom + anamorphic + HLG->SDR recreate without mid-leg 4:3 auto-crop rebuild
			multiFmt.tdAnchoredCarry = "off"; // 4K anchored-carry tested on legA; keeps 1080p P210->P010 recreate well inside budget
			multiFmt.cameraModel = false;     // Camera/NVOF/FastObjects exercised on legA; keeps 1080p recreate VRAM steady without dual-NVOF R3 transients
			multiFmt.cameraAheadFit = false;
			multiFmt.fastObjects = false;
			multiFmt.anamorphicScale = 1.3333;
			multiFmt.blankLeft = 16;
			multiFmt.blankBottom = 12;
			multiFmt.fboFloat32 = "off";

			// F69 (Claude waiver ruling 2026-12-24): hoist matching-settings 1080p return baseline
			// out of the pre-warm block so the cross-leg <= 8.0 MiB comparison uses identical settings.
			double matchingReturnBaselineMiB = 0.0;
			bool hasMatchingReturnBaseline = false;

			// Pre-warm 1920x1080 motion/HLG + SDR shader caches (draining MotionWarmupJob to pl_cache and retiring
			// VpWarmupReaper workers) before the timed mid-leg rebuild legB so neither post-recreate frame recovery
			// (<= 6 frames) nor Stop()+Destroy() incurs cold shader compilation or reaper background pressure.
			{
				std::array<Oracle1TrackedSourceBuffer, 16> warmHdDrainBufs;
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
				warmHd.framePeriodMs = 42;
				warmHd.queueDelayBudgetMs = 0;
				warmHd.totalFrames = 14;
				warmHd.warmupFrames = 14;
				warmHd.allowOccludedOffscreen = true;
				warmHd.afterLastFrame = [&](SoakRendererHandle& h, VideoStateComPtr&) {
					drain4kMotionWarmupToCache(h, frameHdHlgP210, warmHdDrainBufs, warmHd.framePeriodMs);
				};
				const SoakLegResult warmHdLeg = RunSoakLeg(warmHd, { frameHdHlgP210 }, env.nvMon, env.cfgPath);
				Assert::IsTrue(warmHdLeg.created, WideOf(warmHd.name + ": 1080p pre-warm failed to open").c_str());
				Assert::AreEqual(0, warmHdLeg.logErrorsOrNans, WideOf(warmHd.name + ": 1080p pre-warm error/NaN").c_str());

				std::array<Oracle1TrackedSourceBuffer, 16> warmHdSdrDrainBufs;
				SoakLegOptions warmHdSdr = warmHd;
				warmHdSdr.name = "WaveSeal-1080p-SdrShaderPrewarm";
				warmHdSdr.encoding = VideoFrameEncoding::P010;
				warmHdSdr.eotf = EOTF::SDR;
				warmHdSdr.colorspace = ColorSpace::REC_709;
				warmHdSdr.totalFrames = 14;
				warmHdSdr.warmupFrames = 14;
				warmHdSdr.afterLastFrame = [&](SoakRendererHandle& h, VideoStateComPtr&) {
					drain4kMotionWarmupToCache(h, frameHdSdrPillarP010, warmHdSdrDrainBufs, warmHdSdr.framePeriodMs);
				};
				const SoakLegResult warmHdSdrLeg = RunSoakLeg(warmHdSdr, { frameHdSdrPillarP010 }, env.nvMon, env.cfgPath);
				Assert::IsTrue(warmHdSdrLeg.created, WideOf(warmHdSdr.name + ": 1080p SDR pre-warm failed to open").c_str());
				Assert::AreEqual(0, warmHdSdrLeg.logErrorsOrNans, WideOf(warmHdSdr.name + ": 1080p SDR pre-warm error/NaN").c_str());

				// Pre-warm legRet's 1080p fbo_float32=on full-frame H0 multi-forward-ref repair.temporal_detail shader
				// into pl_cache so the timed Original->VP-V return leg never incurs a cold ~2.2s HLSL->DXBC compile at H1->H0.
				WaveAChaosConfigSpec returnWarmSpec = lean4k;
				returnWarmSpec.repeatReuseCleanCadence = false;
				returnWarmSpec.analysisLane = "on";
				returnWarmSpec.tdGamesMode = "off";
				returnWarmSpec.latencyMode = "standard";
				returnWarmSpec.automaticCrop = false;
				returnWarmSpec.tdAnchoredCarry = "off";
				returnWarmSpec.fboFloat32 = "on";
				returnWarmSpec.cameraModel = false;
				returnWarmSpec.cameraAheadFit = false;
				returnWarmSpec.cameraLink = "off";
				returnWarmSpec.fastObjects = false;
				returnWarmSpec.deterministicLane = false;
				returnWarmSpec.enableBarcoLoopback = false;
				SoakLegOptions warmHdReturn = warmHdSdr;
				warmHdReturn.name = "WaveSeal-1080p-ReturnF32ShaderPrewarm";
				warmHdReturn.configText = BuildWaveAChaosConfigText(returnWarmSpec);
				warmHdReturn.reuseHwnd = sharedHdHwnd.hwnd;
				warmHdReturn.rateNum = 24000;
				warmHdReturn.rateDen = 1001;
				warmHdReturn.framePeriodMs = 42;
				warmHdReturn.queueDelayBudgetMs = 0;
				warmHdReturn.queueCapacity = 10;
				warmHdReturn.queueStartupPolicy = 2;
				warmHdReturn.queueSteadyPolicy = 5;
				warmHdReturn.totalFrames = 96;
				warmHdReturn.warmupFrames = 6;
				warmHdReturn.memorySampleStride = 4;
				warmHdReturn.afterLastFrame = nullptr;
				const SoakLegResult warmHdReturnLeg = RunSoakLeg(warmHdReturn, { frameHdSdrPillarP010 }, env.nvMon, env.cfgPath);
				Assert::IsTrue(warmHdReturnLeg.created, WideOf(warmHdReturn.name + ": 1080p return pre-warm failed to open").c_str());
				Assert::AreEqual(0, warmHdReturnLeg.logErrorsOrNans, WideOf(warmHdReturn.name + ": 1080p return pre-warm error/NaN").c_str());
				Assert::IsFalse(warmHdReturnLeg.memorySamples.empty(), WideOf(warmHdReturn.name + ": missing baseline memory samples").c_str());
				matchingReturnBaselineMiB = warmHdReturnLeg.memorySamples.back().vramMiB;
				Assert::IsTrue(matchingReturnBaselineMiB > 0.0, WideOf(warmHdReturn.name + ": invalid baseline VRAM sample").c_str());
				hasMatchingReturnBaseline = true;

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
				warmHdDv.rateNum = 24000; warmHdDv.rateDen = 1001;
				warmHdDv.framePeriodMs = 42;
				warmHdDv.queueDelayBudgetMs = 0;
				warmHdDv.dolbyVisionTunnel = true;
				warmHdDv.totalFrames = 10;
				warmHdDv.warmupFrames = 10;
				warmHdDv.afterLastFrame = nullptr;
				const SoakLegResult warmHdDvLeg = RunSoakLeg(warmHdDv, { frameHdDvR210 }, env.nvMon, env.cfgPath);
				Assert::IsTrue(warmHdDvLeg.created, WideOf(warmHdDv.name + ": 1080p DV R210 pre-warm failed to open").c_str());
				Assert::AreEqual(0, warmHdDvLeg.logErrorsOrNans, WideOf(warmHdDv.name + ": 1080p DV R210 pre-warm error/NaN").c_str());

				Sleep(2500); // Drain VpWarmupReaper background shader workers before timed legB
				const auto warmHdDrainDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
				while (env.nvMon.QueryLocalVramMiB(true) > 64.0 && std::chrono::steady_clock::now() < warmHdDrainDeadline)
					Sleep(150);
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
			optFmt.framePeriodMs = 42;
			optFmt.queueCapacity = 8;
			optFmt.queueDelayBudgetMs = 0;
			optFmt.queueStartupPolicy = 2;
			optFmt.queueSteadyPolicy = 2;
			optFmt.totalFrames = 126;
			optFmt.warmupFrames = 20; // f=0..11 HLG P210 (capture f=10), f=12 mid-leg recreate to SDR 4:3 pillarbox P010, f=12..19 rebuild+startup, f=72 kReconfigureMinFrames, f=76..104 steady (8 samples)
			optFmt.allowOccludedOffscreen = true;
			optFmt.captureAtFrames = { 10, 26 };
			optFmt.memorySampleStride = 4;
			// Stride 20 (840 ms = 50.36 vsyncs -> +6.0 ms phase shift per step, matching VirtualHdmiExhaustiveSoakTests.cpp)
			// avoids integer-ms TimingClockDiffMs collisions on ExitLatencyMs().
			optFmt.latencySampleStride = 20;
			optFmt.reuseHwnd = sharedHdHwnd.hwnd;
			optFmt.keepHwndOnClose = true;

			int formatPhase = 0;
			// Anchor post-recreate progress at f == 13 (first frame submitted to the reopened renderer after f == 12 rebuild);
			// Oracle 5 kMaxPostTransitionRecoveryFrames = 6 already budgets DelayBudget::kDesignDepth + 2 startup prefill!
			LiveTransitionProgressTracker legBProgress(/*transitionFrameIdx=*/13);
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
				legBProgress.ObserveFrame(f, h.renderer);
				const std::vector<BYTE>& src = (formatPhase == 0) ? frameHdHlgP210 : frameHdSdrPillarP010;
				slotBuf.resize(src.size());
				std::memcpy(slotBuf.data(), src.data(), src.size());
				act.customBuffer = &slotBuf;
				return act;
			};
			optFmt.afterLastFrame = [&](SoakRendererHandle& h, VideoStateComPtr&) {
				legBProgress.ObserveFinal(optFmt.totalFrames, h.renderer);
			};

			ChaosSoakV2::Oracle1LegTrace o1LegB;
			logVramCheckpoint("after-warmHd-before-legB");
			const SoakLegResult legB = ExecuteSoakLegUnderOracle1(optFmt, { frameHdHlgP210 }, env.nvMon, env.cfgPath, o1LegB);
			logLegMemSamples("legB-HlgToSdrRecreate", legB.memorySamples);
			LogLegBRecreateDiagIfSlow(optFmt.name.c_str(), legB, legBProgress, 6);
			LogVectorEngineGlobalDiagIfPresent(optFmt.name.c_str(), legB);
			const double vramAfterLegBClosedMiB = logVramCheckpoint("after-legB-closed");
			AssertOracleVerdict(ChaosSoakV2::EvaluateOracle2ScratchShortageAndBalance(ExtractOracle2FromLeg(optFmt.name, legB)), optFmt.name);
			{
				ChaosSoakV2::Oracle3VramTrace o3LegB = o3Trace;
				o3LegB.traceName = optFmt.name;
				// SkeletonModule::kReconfigureMinFrames=60 after the f=12 mid-leg recreate performs one-time period-known
				// lane reconfigure at real frame 72 (sample f68..f72); evaluate steady-state VRAM across settled
				// samples strictly post-reconfigure (f76..f104, 8 samples).
				const int legBPostReconfigSampleIdx = 76 - optFmt.warmupFrames; // ms.frameIndex = f - optFmt.warmupFrames
				o3LegB.warmupEndFrame = legBPostReconfigSampleIdx;
				o3LegB.minSteadySamples = 6u;
				o3LegB.geometry.sourceWidth = static_cast<uint32_t>(kHdW);
				o3LegB.geometry.sourceHeight = static_cast<uint32_t>(kHdH);
				o3LegB.geometry.sourceBytesPerPixelNumerator = 4u; // Starts on 10-bit 4:2:2 P210 HLG before mid-leg recreate
				o3LegB.geometry.fboFloat32Active = false;
				o3LegB.samples.clear();
				AppendMemorySamplesToOracle3(legB.memorySamples, legBPostReconfigSampleIdx, true, 0,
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
				optDv.rateNum = 24000; optDv.rateDen = 1001;
				optDv.framePeriodMs = 42;
				optDv.queueCapacity = 8;
				optDv.queueDelayBudgetMs = 0;
				optDv.queueStartupPolicy = 1;
				optDv.queueSteadyPolicy = 2;
				optDv.dolbyVisionTunnel = true;
				optDv.onFrame = nullptr;
				optDv.afterLastFrame = nullptr;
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
			faultSpec.temporalDetail = "on";
			faultSpec.cameraModel = false;
			faultSpec.cameraAheadFit = false;
			faultSpec.fastObjects = false;
			faultSpec.analysisLane = "off";
			faultSpec.deterministicLane = false;
			faultSpec.enableBarcoLoopback = false;
			{
				SoakLegOptions warmHdFault;
				warmHdFault.name = "WaveSeal-1080p-AppearanceFaultPrewarm";
				warmHdFault.plainConfig = true;
				warmHdFault.configText = BuildWaveAChaosConfigText(faultSpec);
				warmHdFault.width = kHdW; warmHdFault.height = kHdH;
				warmHdFault.windowWidth = kHdW; warmHdFault.windowHeight = kHdH;
				warmHdFault.encoding = VideoFrameEncoding::P010;
				warmHdFault.rateNum = 24000; warmHdFault.rateDen = 1001;
				warmHdFault.framePeriodMs = 42;
				warmHdFault.queueCapacity = 8;
				warmHdFault.queueDelayBudgetMs = 0;
				// Pre-warm through 2 * kAutoCropConfirmFrames (16 frames, with automaticCrop confirming 240,0-1680,1080
				// at source=8) so cropped repair.temporal_detail shader variants compile into pl_cache before timed optFault.
				constexpr int kAutoCropConfirmFrames = 8;
				warmHdFault.totalFrames = 2 * kAutoCropConfirmFrames;
				warmHdFault.warmupFrames = warmHdFault.totalFrames;
				warmHdFault.allowOccludedOffscreen = true;
				(void)RunSoakLeg(warmHdFault, { frameHdSdrPillarP010 }, env.nvMon, env.cfgPath);
			}
			SoakLegOptions optFault;
			optFault.name = "WaveSeal-AdversarialLutConflictFault";
			optFault.plainConfig = true;
			optFault.configText = BuildWaveAChaosConfigText(faultSpec);
			optFault.width = kHdW; optFault.height = kHdH;
			optFault.windowWidth = kHdW; optFault.windowHeight = kHdH;
			optFault.encoding = VideoFrameEncoding::P010;
			optFault.rateNum = 24000; optFault.rateDen = 1001;
			optFault.framePeriodMs = 42;
			optFault.queueCapacity = 8;
			optFault.queueDelayBudgetMs = 0;
			optFault.totalFrames = 14;
			optFault.warmupFrames = 4;
			optFault.allowOccludedOffscreen = true;
			optFault.captureAtFrames = { 13 };
			optFault.reuseHwnd = sharedHdHwnd.hwnd;
			optFault.keepHwndOnClose = true;
			ChaosSoakV2::Oracle1LegTrace o1Fault;
			const SoakLegResult legFault = ExecuteSoakLegUnderOracle1(optFault, { frameHdSdrPillarP010 }, env.nvMon, env.cfgPath, o1Fault);
			for (const std::string& cap : legFault.captureJsons) DeleteCaptureFiles(cap);

			// HIGH-1 + HIGH-2 + Pass-A Section 1: Unmasked pipeline_slots_off recovery leg!
			//   - Explicitly enables temporalDetail="on", debandVp="on", Barco+LED drive ("on") so pipeline_slots_off
			//     MUST actively suppress all 4 disabled slots (non-vacuous!).
			//   - Keeps analysisLane="off" + grainSeparation="lean" (demand-raised skeleton) + tdGamesMode="off" +
			//     latencyMode="standard" + queueSteadyPolicy=2 (1-frame-ahead shallow queue) so the 3 Pass-A HIGH-3
			//     production fixes (3a VectorEngine shallow-queue fallback, 3b demand-raised FrameSeal, 3c NoteServed)
			//     are exercised directly without masking!
			WaveAChaosConfigSpec slotsOffSpec = lean4k;
			slotsOffSpec.repeatReuseCleanCadence = false;
			slotsOffSpec.appearance = "off";
			slotsOffSpec.lutStage = "auto";
			slotsOffSpec.fboFloat32 = "off";
			slotsOffSpec.automaticCrop = false;
			slotsOffSpec.temporalDetail = "on";
			slotsOffSpec.tdGamesMode = "off";
			slotsOffSpec.latencyMode = "standard";
			slotsOffSpec.analysisLane = "off";
			slotsOffSpec.grainSeparation = "lean";
			slotsOffSpec.debandVp = "on";
			slotsOffSpec.cameraModel = false;
			slotsOffSpec.cameraAheadFit = false;
			slotsOffSpec.cameraLink = "off";
			slotsOffSpec.fastObjects = false;
			slotsOffSpec.deterministicLane = false;
			slotsOffSpec.enableBarcoLoopback = true;
			slotsOffSpec.enableLedDrive = true;
			slotsOffSpec.pipelineSlotsOff = "repair.temporal_detail, repair.deband, drive.projector_control, drive.led_compensation";
			SoakLegOptions optSlotsOff = optFault;
			optSlotsOff.name = "WaveSeal-RecoveryAndPipelineSlotsOff";
			optSlotsOff.configText = BuildWaveAChaosConfigText(slotsOffSpec);
			optSlotsOff.rateNum = 24000; optSlotsOff.rateDen = 1001;
			optSlotsOff.framePeriodMs = 42;
			optSlotsOff.queueCapacity = 8;
			optSlotsOff.queueDelayBudgetMs = 0;
			optSlotsOff.queueStartupPolicy = 2;
			optSlotsOff.queueSteadyPolicy = 2;
			optSlotsOff.totalFrames = 48;
			optSlotsOff.warmupFrames = 6;
			optSlotsOff.captureAtFrames = { 36 };
			optSlotsOff.memorySampleStride = 4;
			DllVramUsersSnapshot liveWaveSlotsVram{};
			std::string liveWaveSlotsVpStatus;
			std::string liveWaveSlotsSkelStatus;
			std::string liveWaveSlotsLedStatus;
			optSlotsOff.afterLastFrame = [&](SoakRendererHandle& h, VideoStateComPtr&) {
				liveWaveSlotsVram = QueryRendererDllVramUsers();
				CString st;
				if (VpvCalls::GetModuleStatus(h.extension, "vp", st))
					liveWaveSlotsVpStatus = CStringA(st).GetString();
				st.Empty();
				if (VpvCalls::GetModuleStatus(h.extension, "skeleton", st))
					liveWaveSlotsSkelStatus = CStringA(st).GetString();
				st.Empty();
				if (VpvCalls::GetLedDriveStatus(h.extension, st))
					liveWaveSlotsLedStatus = CStringA(st).GetString();
			};
			ChaosSoakV2::Oracle1LegTrace o1Slots;
			const SoakLegResult legSlots = ExecuteSoakLegUnderOracle1(optSlotsOff, { frameHdSdrPillarP010 }, env.nvMon, env.cfgPath, o1Slots);
			logLegMemSamples("legSlots-PipelineSlotsOff", legSlots.memorySamples);
			LogVectorEngineGlobalDiagIfPresent(optSlotsOff.name.c_str(), legSlots);

			ChaosSoakV2::CropBarMaskPolicy pillarPolicy;
			pillarPolicy.checkActiveCropBars = true;
			// Subtract 2 px (1 chroma sample) 4:2:0 PL_CHROMA_LEFT horizontal chroma-upsampler filter half-support at x=240 / x=1680.
			pillarPolicy.activeRect = { kHdPillarW - 2, 0, kHdW - kHdPillarW + 2, kHdH };
			pillarPolicy.studioLimitedRange = true;
			pillarPolicy.integerBitDepth = 10;
			pillarPolicy.allowedIntegerBarLsb = 1u;
			VerifyLegCapturesWithOracle4(optSlotsOff.name, legSlots, kHdW, kHdH, ChaosSoakV2::SignalTransferDomain::Sdr10Bit, pillarPolicy);
			{
				ChaosSoakV2::Oracle3VramTrace o3Slots = o3Trace;
				o3Slots.traceName = optSlotsOff.name;
				o3Slots.warmupEndFrame = 16;
				o3Slots.minSteadySamples = 6u;
				o3Slots.geometry.sourceWidth = static_cast<uint32_t>(kHdW);
				o3Slots.geometry.sourceHeight = static_cast<uint32_t>(kHdH);
				o3Slots.geometry.fboFloat32Active = false;
				o3Slots.geometry.temporalDetailActive = false;
				o3Slots.samples.clear();
				AppendMemorySamplesToOracle3(legSlots.memorySamples, 16, true, 0,
					ChaosSoakV2::VramTransitionKind::PipelineSlotsOffToggle, o3Slots);
				AssertOracleVerdict(ChaosSoakV2::EvaluateOracle3BoundedVramGrowth(o3Slots), optSlotsOff.name);
			}

			// Same-process VP-V -> Original -> VP-V round-trip (HIGH-1: query VramUsers LIVE during Original leg!)
			// F69: do NOT discard the first VP-V -> Original switch in an unchecked warmOrig run;
			// optOrig must exercise and check the very first transition under Oracle 1.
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
			DllVramUsersSnapshot liveWaveOrigVram{};
			optOrig.afterLastFrame = [&](SoakRendererHandle&, VideoStateComPtr&) {
				liveWaveOrigVram = QueryRendererDllVramUsers();
			};
			ChaosSoakV2::Oracle1LegTrace o1Orig;
			const SoakLegResult legOrig = ExecuteSoakLegUnderOracle1(optOrig, { frameHdSdrPillarP010 }, env.nvMon, env.cfgPath, o1Orig);
			for (const std::string& cap : legOrig.captureJsons) DeleteCaptureFiles(cap);

			WaveAChaosConfigSpec returnSpec = lean4k;
			returnSpec.repeatReuseCleanCadence = false;
			returnSpec.analysisLane = "on";
			returnSpec.tdGamesMode = "off";
			returnSpec.latencyMode = "standard";
			returnSpec.automaticCrop = false;
			returnSpec.tdAnchoredCarry = "off";
			returnSpec.fboFloat32 = "on";
			returnSpec.cameraModel = false;
			returnSpec.cameraAheadFit = false;
			returnSpec.cameraLink = "off";
			returnSpec.fastObjects = false;
			returnSpec.deterministicLane = false;
			returnSpec.enableBarcoLoopback = false;
			SoakLegOptions optReturn = optFault;
			optReturn.name = "WaveSeal-ReturnOriginalToVpv";
			optReturn.expectShaderCounter = true;
			optReturn.applySnapshotBeforeBuild = true;
			optReturn.resetLatchAroundRun = false;
			optReturn.overrideResetLatchAfter = true;
			optReturn.resetLatchAfterRun = true;
			optReturn.rateNum = 24000; optReturn.rateDen = 1001;
			optReturn.framePeriodMs = 42;
			optReturn.queueCapacity = 10;
			optReturn.queueDelayBudgetMs = 0;
			optReturn.queueStartupPolicy = 2;
			optReturn.queueSteadyPolicy = 5;
			optReturn.totalFrames = 128;
			optReturn.warmupFrames = 6;
			// Capture immediately after the 128-frame live measurement window (on the same live renderer instance,
			// before handle.Close()) so Bill's synchronous ~250 ms 16-bit PNG write neither stalls mid-stream nor
			// injects an artificial end-of-leg render_stall resync into legRet's FallbackCatalog, while still running
			// full Oracle 4 rendered-pixel verification on legRet.
			optReturn.captureAtFrames.clear();
			optReturn.captureAfterLoop = true;
			optReturn.memorySampleStride = 4;
			// Stride 20 (840 ms = 50.36 vsyncs -> +6.0 ms phase shift per step, matching VirtualHdmiExhaustiveSoakTests.cpp)
			// yields 5 fresh samples (40, 60, 80, 100, 120 >= 4) without integer-ms TimingClockDiffMs collisions.
			optReturn.latencySampleStride = 20;
			optReturn.configText = BuildWaveAChaosConfigText(returnSpec);
			LiveTransitionProgressTracker legRetProgress(/*transitionFrameIdx=*/optReturn.warmupFrames);
			optReturn.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
				FrameAction act;
				legRetProgress.ObserveFrame(f, h.renderer);
				slotBuf.resize(frameHdSdrPillarP010.size());
				std::memcpy(slotBuf.data(), frameHdSdrPillarP010.data(), frameHdSdrPillarP010.size());
				act.customBuffer = &slotBuf;
				return act;
			};
			optReturn.afterLastFrame = [&](SoakRendererHandle& h, VideoStateComPtr&) {
				legRetProgress.ObserveFinal(optReturn.totalFrames, h.renderer);
			};
			ChaosSoakV2::Oracle1LegTrace o1Ret;
			const SoakLegResult legRet = ExecuteSoakLegUnderOracle1(optReturn, { frameHdSdrPillarP010 }, env.nvMon, env.cfgPath, o1Ret);
			logLegMemSamples("legRet-ReturnToVpv", legRet.memorySamples);
			const double vramAfterLegRetClosedMiB = logVramCheckpoint("after-legRet-closed");
			if (sharedHdHwnd.hwnd != nullptr)
			{
				DestroyWindow(sharedHdHwnd.hwnd);
				sharedHdHwnd.hwnd = nullptr;
			}
			(void)logVramCheckpoint("after-shared-hwnd-closed");

			// HIGH-2: Verify legRet genuinely resumed VP-V GPU compute & TD v2 + Oracle 4 output integrity!
			VerifyLegCapturesWithOracle4(optReturn.name, legRet, kHdW, kHdH, ChaosSoakV2::SignalTransferDomain::Sdr10Bit, pillarPolicy);
			const auto retVpLines = VpStatusText::ReadRendererModule<char>(legRet.vpModuleStatus);
			Assert::IsTrue(legRet.gpuPasses > 0,
				WideOf(optReturn.name + ": Original->VP-V return leg executed 0 VP-V GPU compute passes").c_str());
			Assert::IsTrue(retVpLines.temporalDetail.Shown(),
				WideOf(optReturn.name + ": Original->VP-V return leg failed to resume Temporal Detail in status:\n" +
					legRet.vpModuleStatus).c_str());

			// Verify legRet on its 1080p Oracle 3 trace AND enforce strict <= 8.0 MiB post-close quiescent
			// VRAM retention across 5 full legs on the surviving HWND (legDv -> legFault -> legSlots -> legOrig -> legRet)
			// AND cross-leg VRAM release: settled 1080p TD v2 VRAM must not exceed earlier 1080p TD v2 legB.
			{
				ChaosSoakV2::Oracle3VramTrace o3Ret = o3Trace;
				o3Ret.traceName = optReturn.name;
				const int legRetPostReconfigSampleIdx = 64 - optReturn.warmupFrames; // ms.frameIndex = f - optReturn.warmupFrames
				o3Ret.warmupEndFrame = legRetPostReconfigSampleIdx;
				o3Ret.minSteadySamples = 6u;
				o3Ret.geometry.sourceWidth = static_cast<uint32_t>(kHdW);
				o3Ret.geometry.sourceHeight = static_cast<uint32_t>(kHdH);
				o3Ret.geometry.fboFloat32Active = true;
				o3Ret.samples.clear();
				AppendMemorySamplesToOracle3(legRet.memorySamples, legRetPostReconfigSampleIdx, true, 0,
					ChaosSoakV2::VramTransitionKind::SteadyLive, o3Ret);
				AssertOracleVerdict(ChaosSoakV2::EvaluateOracle3BoundedVramGrowth(o3Ret), optReturn.name);
				const double maxQuiescentDriftMiB =
					ChaosSoakV2::DeriveRtx3050TiVramBudget(o3Ret.geometry).maxRetainedQuiescentDriftMiB;
				const double postCloseDriftMiB = vramAfterLegRetClosedMiB - vramAfterLegBClosedMiB;
				Assert::IsTrue(postCloseDriftMiB <= maxQuiescentDriftMiB,
					WideOf("WaveSeal post-close quiescent VRAM grew by +" + std::to_string(postCloseDriftMiB) +
						" MiB (" + std::to_string(vramAfterLegBClosedMiB) + " -> " +
						std::to_string(vramAfterLegRetClosedMiB) + " MiB), exceeding 8.0 MiB bound").c_str());
				// F69 (Claude waiver ruling 2026-12-24): restore strict <= 8.0 MiB comparison between
				// matching-settings legs (fbo_float32=on, queueSteadyPolicy=5, same HWND).
				Assert::IsTrue(hasMatchingReturnBaseline, L"F69: matching-settings 1080p return baseline must be recorded");
				if (hasMatchingReturnBaseline && !legRet.memorySamples.empty())
				{
					const double postCycleHdMiB = legRet.memorySamples.back().vramMiB;
					const double crossLegDeltaMiB = postCycleHdMiB - matchingReturnBaselineMiB;
					{
						std::ostringstream os;
						os << std::fixed << std::setprecision(2)
						   << "[CHAOS-V2-VRAM] legRet-vs-matchingBaseline delta=" << crossLegDeltaMiB
						   << " MiB (baseline=" << matchingReturnBaselineMiB
						   << " MiB, legRet=" << postCycleHdMiB
						   << " MiB, limit=" << maxQuiescentDriftMiB << " MiB)\n";
						Logger::WriteMessage(os.str().c_str());
					}
					Assert::IsTrue(crossLegDeltaMiB <= maxQuiescentDriftMiB,
						WideOf("Cross-leg check: post-Original 1080p TD v2 steady VRAM (" +
							std::to_string(postCycleHdMiB) + " MiB) exceeded matching-settings baseline (" +
							std::to_string(matchingReturnBaselineMiB) + " MiB + " +
							std::to_string(maxQuiescentDriftMiB) + " MiB bound)").c_str());
				}
			}

			// HIGH-2: Seed standing capability notices ONLY from healthy 1080p legB (never from 4K legA!),
			// and audit BOTH legFault -> legSlots AND legFault -> legRet with full Oracle 6 zero-zombie verification!
			ChaosSoakV2::FaultFallbackTransition ftSlots;
			ftSlots.faultLabel = "WaveSeal-AppearanceLutConflictToSlotsOffRecovery";
			ftSlots.expectedFaultFallbackIds = { "appearance: calibration LUT" };
			ftSlots.faultFallbacksHeading = legFault.fallbacksStatus;
			ftSlots.recoveryFallbacksHeading = legSlots.fallbacksStatus;
			PopulateExemptStandingFallbacks(legB.fallbacksStatus, legSlots.fallbacksStatus, ftSlots, true);
			o6Trace.faultTransitions.push_back(ftSlots);

			ChaosSoakV2::FaultFallbackTransition ftRet;
			ftRet.faultLabel = "WaveSeal-AppearanceLutConflictAndOriginalToVpvReturn";
			ftRet.expectedFaultFallbackIds = { "appearance: calibration LUT" };
			ftRet.faultFallbacksHeading = legFault.fallbacksStatus;
			ftRet.recoveryFallbacksHeading = legRet.fallbacksStatus;
			PopulateExemptStandingFallbacks(legB.fallbacksStatus, legRet.fallbacksStatus, ftRet, true, /*recoveryIsSdr=*/true);
			o6Trace.faultTransitions.push_back(ftRet);

			const DllVramUsersSnapshot postTeardownVram = QueryRendererDllVramUsers();

			const auto origVpLines = VpStatusText::ReadRendererModule<char>(legOrig.vpModuleStatus);
			const auto liveWaveSlotsVpLines = VpStatusText::ReadRendererModule<char>(
				liveWaveSlotsVpStatus.empty() ? legSlots.vpModuleStatus : liveWaveSlotsVpStatus);
			const bool waveSkelHasTd = (liveWaveSlotsSkelStatus.find("temporal detail:") != std::string::npos);
			const bool waveSkelHasDeband = (liveWaveSlotsSkelStatus.find("texture restore / detail pulse / debander:") != std::string::npos);
			const bool liveWaveDisabledSlotVramPresent =
				!liveWaveSlotsVram.available ||
				liveWaveSlotsVram.unpopulatedUsers != 0u ||
				waveSkelHasTd ||
				waveSkelHasDeband;
			const bool waveSlotsTdShown = liveWaveSlotsVpLines.temporalDetail.Shown();
			const bool waveSlotsDebandLog = LegLogDispatchedVpDebander(legSlots);
			const bool waveSlotsLedActive =
				(liveWaveSlotsLedStatus.find("active") != std::string::npos &&
					liveWaveSlotsLedStatus.find("inactive") == std::string::npos);
			const bool liveWaveDisabledSlotPassShown = waveSlotsTdShown || waveSlotsDebandLog || waveSlotsLedActive;
			if (liveWaveDisabledSlotPassShown || liveWaveDisabledSlotVramPresent)
			{
				std::ostringstream sdiag;
				sdiag << "[SLOTS-OFF-DIAG] WaveSeal"
				      << " tdShown=" << (waveSlotsTdShown ? 1 : 0)
				      << " debandLog=" << (waveSlotsDebandLog ? 1 : 0)
				      << " ledActive=" << (waveSlotsLedActive ? 1 : 0)
				      << " vramAvail=" << (liveWaveSlotsVram.available ? 1 : 0)
				      << " unpopUsers=" << liveWaveSlotsVram.unpopulatedUsers
				      << " skelHasTd=" << (waveSkelHasTd ? 1 : 0)
				      << " skelHasDeband=" << (waveSkelHasDeband ? 1 : 0)
				      << " tdText=[" << liveWaveSlotsVpLines.temporalDetail.text << "]"
				      << " ledStatus=[" << liveWaveSlotsLedStatus << "]\n";
				for (const std::string& ln : legSlots.log)
				{
					if (ln.find("vp_debander") != std::string::npos ||
						ln.find("VideoProcessor deband") != std::string::npos ||
						ln.find("deband") != std::string::npos)
					{
						sdiag << "  [deband-log] " << ln << "\n";
					}
				}
				Logger::WriteMessage(sdiag.str().c_str());
			}

			o6Trace.originalPathway.checked = true;
			o6Trace.originalPathway.legLabel = optOrig.name;
			o6Trace.originalPathway.vpvComputePassDispatches = (legOrig.gpuPasses > 0) ? static_cast<uint64_t>(legOrig.gpuPasses) : 0ULL;
			o6Trace.originalPathway.tdPassDispatches = origVpLines.temporalDetail.Shown() ? 1ULL : 0ULL;
			o6Trace.originalPathway.tdAllocatedGpuBytes =
				liveWaveOrigVram.available ? (liveWaveOrigVram.activeUsers + liveWaveOrigVram.unpopulatedUsers) : 1ULL;
			o6Trace.originalPathway.computeOnceSummaryLogged = (legOrig.gpuPasses >= 0);
			o6Trace.originalPathway.postWarmupVpvShaderCompiles = (std::max)(0LL, legOrig.postWarmupRenderCompiles);

			ChaosSoakV2::TeardownAndRecreateAudit ta;
			ta.eventLabel = "WaveSeal-SlotsOffAndD3d11DeviceRecreate";
			ta.disabledSlotsPassDispatches = liveWaveDisabledSlotPassShown ? 1ULL : 0ULL;
			ta.disabledSlotsRetainedGpuBytes = liveWaveDisabledSlotVramPresent ? 1ULL : 0ULL;
			ta.liveGpuAllocationsAfterTeardown = postTeardownVram.available ? postTeardownVram.activeUsers : 1ULL;
			ta.vramUsersBytesAfterTeardown = postTeardownVram.available ? postTeardownVram.unpopulatedUsers : 1ULL;
			ta.hungWorkerThreads = (legA.stopAndDestroyMs < ChaosSoakV2::kDerivedMaxTeardownJoinMs &&
				legB.stopAndDestroyMs < ChaosSoakV2::kDerivedMaxTeardownJoinMs &&
				legRet.stopAndDestroyMs < ChaosSoakV2::kDerivedMaxTeardownJoinMs) ? 0u : 1u;
			o6Trace.teardownAudits.push_back(ta);

			// 5. Oracle 5: Stall-free latency windows across legA, legB (post-f=12 recreate), AND legRet (post-Original return)
			//    + real live submission-counter post-transition progress + genuine same-sourceSequence repeat_render_reuse invalidation!
			std::vector<LatencySample> steadyLatSamplesA;
			for (const auto& s : legA.latencySamples)
			{
				if (s.frameIndex >= 40)
					steadyLatSamplesA.push_back(s);
			}
			constexpr LatencyWindowSpec kChaosWaveSealLatencySpec{ "ChaosSoakV2 WaveSeal stall-free window", 4u };
			const auto& verifiedLatSamplesA = RequireStallFreeLatencyWindow(steadyLatSamplesA, kChaosWaveSealLatencySpec, opt4k.name);

			std::vector<LatencySample> steadyLatSamplesB;
			for (const auto& s : legB.latencySamples)
			{
				if (s.frameIndex >= 20)
					steadyLatSamplesB.push_back(s);
			}
			(void)RequireStallFreeLatencyWindow(steadyLatSamplesB, kChaosWaveSealLatencySpec, optFmt.name);

			std::vector<LatencySample> steadyLatSamplesRet;
			for (const auto& s : legRet.latencySamples)
			{
				if (s.frameIndex >= 28)
					steadyLatSamplesRet.push_back(s);
			}
			(void)RequireStallFreeLatencyWindow(steadyLatSamplesRet, kChaosWaveSealLatencySpec, optReturn.name);

			ChaosSoakV2::Oracle5ProgressAndLatencyTrace o5Trace;
			o5Trace.legName = opt4k.name;
			o5Trace.rateNum = opt4k.rateNum;
			o5Trace.rateDen = opt4k.rateDen;
			o5Trace.maxQueuedFrames = static_cast<int>(opt4k.queueCapacity);
			o5Trace.minLatencySamples = 4u;
			o5Trace.latencySamples = verifiedLatSamplesA;
			o5Trace.segments.push_back(legAProgress.BuildSegment("4K60-Lean-PostLiveToggle", 12ULL));
			o5Trace.segments.push_back(legBProgress.BuildSegment("HlgToSdr-PostDeviceRecreate", 12ULL));
			o5Trace.segments.push_back(legRetProgress.BuildSegment("ReturnFromOriginalToVpv", 12ULL));
			o5Trace.reuseChecks.push_back(
				BuildVerifiedRepeatReuseCheck("4K60-Lean-LiveLutAndTdToggle", legAReuseState, capsLegA));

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
			if (!bundle.allPassed)
			{
				std::ostringstream fdiag;
				fdiag << "[ORACLE6-DIAG] legRet.dejudderStatus=[" << legRet.dejudderStatus << "]\n"
				      << "[ORACLE6-DIAG] legRet.fallbacksStatus=[" << legRet.fallbacksStatus << "]\n";
				int kept = 0;
				for (const std::string& ln : legRet.log)
				{
					if (ln.find("P2") != std::string::npos || ln.find("p2") != std::string::npos ||
						ln.find("Vector engine") != std::string::npos || ln.find("MotionAhead") != std::string::npos ||
						ln.find("FocusMap") != std::string::npos || ln.find("producer") != std::string::npos ||
						ln.find("resync") != std::string::npos || ln.find("Resync") != std::string::npos)
					{
						if (kept++ < 40)
							fdiag << "  [legRet] " << ln << "\n";
					}
				}
				Logger::WriteMessage(fdiag.str().c_str());
			}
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
				warmHd.queueDelayBudgetMs = 0;
				warmHd.totalFrames = 24;
				warmHd.warmupFrames = 24;
				warmHd.allowOccludedOffscreen = true;
				const SoakLegResult w1 = RunSoakLeg(warmHd, { frame1080HlgP210 }, env.nvMon, env.cfgPath);
				Assert::IsTrue(w1.created, WideOf(warmHd.name + ": pre-warm failed to open").c_str());

				std::array<Oracle1TrackedSourceBuffer, 16> warm4kDrainBufs;
				SoakLegOptions warm4k = warmHd;
				warm4k.name = "Endurance-4K-ShaderPrewarm";
				warm4k.width = 3840; warm4k.height = 2160;
				warm4k.encoding = VideoFrameEncoding::P010;
				warm4k.eotf = EOTF::PQ;
				warm4k.rateNum = 24000; warm4k.rateDen = 1001;
				warm4k.framePeriodMs = 60;
				warm4k.queueCapacity = 12;
				warm4k.queueDelayBudgetMs = 0;
				warm4k.totalFrames = 28;
				warm4k.warmupFrames = 28;
				const Hdr10PlusMetadata warmDynMeta = MakeSyntheticHdr10PlusDynamicMeta(1600.0, 0.42, 0.50);
				warm4k.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
					FrameAction act;
					if (h.renderer != nullptr && f >= 10)
						(void)VpvCalls::NoteNextFrameHdr10Plus(h.renderer, warmDynMeta);
					slotBuf.resize(frame4kPq.size());
					std::memcpy(slotBuf.data(), frame4kPq.data(), frame4kPq.size());
					act.customBuffer = &slotBuf;
					return act;
				};
				warm4k.afterLastFrame = [&](SoakRendererHandle& h, VideoStateComPtr&) {
					if (h.renderer == nullptr)
						return;
					uint64_t seq = 1000ULL;
					size_t ringCursor = 0u;
					auto pushOne = [&]() {
						PumpWindowMessages();
						const size_t slot = (ringCursor++) % warm4kDrainBufs.size();
						const timingclocktime_t stamp = h.clock.TimingClockNow();
						VideoFrame vf(const_cast<BYTE*>(frame4kPq.data()), seq++, stamp, &warm4kDrainBufs[slot], stamp);
						h.renderer->OnVideoFrame(vf);
						PumpWindowMessages();
						std::this_thread::sleep_for(std::chrono::milliseconds(60));
					};
					pushOne();
					const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(18);
					while (std::chrono::steady_clock::now() < deadline)
					{
						CString st;
						if (VpvCalls::GetFallbacksStatus(h.extension, st))
						{
							const std::string fb(CStringA(st).GetString());
							if (fb.find("warm-up") == std::string::npos)
								break;
						}
						pushOne();
					}
					for (int i = 0; i < 3; ++i)
						pushOne();
				};
				const SoakLegResult w2 = RunSoakLeg(warm4k, { frame4kPq }, env.nvMon, env.cfgPath);
				Assert::IsTrue(w2.created, WideOf(warm4k.name + ": pre-warm failed to open").c_str());

				WaveAChaosConfigSpec warmAppSpec = warmSpec;
				warmAppSpec.customSigmaDeltaShader = true;
				warmAppSpec.appearance = "on";
				warmAppSpec.lutEnabled = true;
				warmAppSpec.lutPath = env.validLutPath;
				warmAppSpec.lutStage = "libplacebo";
				SoakLegOptions warmApp = warmHd;
				warmApp.name = "Endurance-1080p-AppearanceAndSigmaDeltaPrewarm";
				warmApp.encoding = VideoFrameEncoding::P010;
				warmApp.eotf = EOTF::SDR;
				warmApp.colorspace = ColorSpace::REC_709;
				warmApp.rateNum = 24000; warmApp.rateDen = 1001;
				warmApp.framePeriodMs = 42;
				warmApp.queueCapacity = 8;
				warmApp.queueDelayBudgetMs = 0;
				warmApp.configText = BuildWaveAChaosConfigText(warmAppSpec);
				warmApp.totalFrames = 8;
				warmApp.warmupFrames = 8;
				(void)RunSoakLeg(warmApp, { frame1080Sdr }, env.nvMon, env.cfgPath);
				// Bounded VRAM-settle poll instead of unconditional 3.5 s idle so GPU stays in P0 when already drained.
				const auto warmAppDrainDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
				while (env.nvMon.QueryLocalVramMiB(true) > 64.0 && std::chrono::steady_clock::now() < warmAppDrainDeadline)
					Sleep(50);
			}

			uint32_t baselineQuietHandles = 0u;
			double baselineQuietVramMiB = -1.0;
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

				// MED-10: Seed deterministic RNG defaults FIRST, then apply generator steps so generator
				// choices govern; pin only minimal mode/hardware safety invariants afterwards.
				WaveAChaosConfigSpec spec;
				spec.temporalDetail = (rng.NextBounded(4ULL) == 0ULL) ? "shadow" : "on";
				spec.tdLookaheadFrames = (!is4kRun && rng.NextBounded(2ULL) == 0ULL) ? 6 : 4;
				spec.tdMode = (is4kRun || rng.NextBounded(2ULL) == 0ULL) ? "cell" : "strict";
				spec.tdChromaWeights = is4kRun ? "reuse_luma" : ((rng.NextBounded(2ULL) == 0ULL) ? "reuse_luma" : "independent");
				spec.tdGamesMode = (rng.NextBounded(2ULL) == 0ULL) ? "off" : "on";
				spec.fboFloat32 = (rng.NextBounded(3ULL) == 0ULL) ? "auto" : "on";
				spec.dejudderWarpStage = (rng.NextBounded(2ULL) == 0ULL) ? "rendered" : "source";
				spec.lutPath = (rng.NextBounded(2ULL) == 0ULL) ? env.validLutPath : env.altLutPath;
				spec.lutStage = (rng.NextBounded(2ULL) == 0ULL) ? "auto" : "vp";
				spec.paramNoiseAmplitude = (rng.NextBounded(2ULL) == 0ULL) ? 0.14 : 0.24;
				spec.paramMotionCompensation = static_cast<int>(rng.NextBounded(2ULL));
				spec.cameraAheadFit = !isDvTunnelRun && (rng.NextBounded(2ULL) == 0ULL);
				for (const ChaosSoakV2::ChaosTransitionStep& st : runSteps)
					ApplyGeneratorValidStepToSpec(st, env, spec);

				if (is4kRun)
				{
					spec.tdChromaWeights = "reuse_luma";
					spec.grainSeparation = "lean";
					if (spec.temporalDetail == "off") spec.temporalDetail = "on";
				}
				else
				{
					spec.grainSeparation = "auto";
				}
				spec.tdLookaheadFrames = 4; // Keeps queueSteadyPolicy=5 >= 1+4 and lock-step tSteady+1=6 <= kAheadCeiling+1
				spec.latencyMode = "standard"; // Keeps steady target=5 without Blueprint-1 standard->games queue shedding
				spec.repeatRenderReuse = "on";
				spec.repeatReuseCleanCadence = true;
				spec.customSigmaDeltaShader = false; // Exercised on fSpec/rSpec; temporal-free cadence lets RepeatRenderReuse reuse genuinely
				spec.appearance = "off";
				spec.lutEnabled = true;
				spec.analysisLane = "on";
				spec.deterministicLane = isDvTunnelRun;
				spec.cameraModel = !isDvTunnelRun;
				spec.fastObjects = !isDvTunnelRun;
				if (isDvTunnelRun)
				{
					spec.temporalDetail = "off";
					spec.cameraAheadFit = false;
				}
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
				// Match declared valid HDMI 24000/1001 cadence (42 ms on 1080p; 48 ms on instrumented 4K so 5*48=240 ms
				// stays below StaleBacklogAgeThresholdMs(23.976, 5)=250.25 ms and 62.56 ms PPM break while preserving drain headroom).
				opt.rateNum = 24000;
				opt.rateDen = 1001;
				opt.framePeriodMs = is4kRun ? 48 : 42;
				opt.queueCapacity = 12;
				opt.queueDelayBudgetMs = 0;
				opt.queueStartupPolicy = 2;
				opt.queueSteadyPolicy = 5;
				opt.totalFrames = is4kRun ? 88 : 112;
				opt.warmupFrames = 10;
				opt.allowOccludedOffscreen = true;
				opt.captureAtFrames = { 56 }; // Pre/post same-sourceSequence reuse captures are requested lock-step upon preTotal >= 2
				opt.memorySampleStride = 4;
				opt.latencySampleStride = is4kRun ? 9 : 20; // 9*42=378ms (4K), 20*42=840ms (+6.0ms phase shift on 1080p, matching ExhaustiveSoak)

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
					opt.queueCapacity = 6;
					opt.queueStartupPolicy = 1;
					opt.queueSteadyPolicy = 3;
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

				// BLKR-1: Strictly LIVE-ONLY mid-leg mutation (ApplyGeneratorLiveOnlyStepToSpec + LUT hot-reload;
				// never mutating rebuild-only paramNoiseAmplitude) + Assert::IsFalse(reqRestart)!
				const std::string midTogglePath = env.workFolder->Path() + "\\endurance_mid_toggle.cfg";
				{
					WaveAChaosConfigSpec mid = spec;
					for (const ChaosSoakV2::ChaosTransitionStep& st : runSteps)
						ApplyGeneratorLiveOnlyStepToSpec(st, env, mid);
					mid.lutPath = (spec.lutPath == env.validLutPath) ? env.altLutPath : env.validLutPath;
					mid.lutStage = (spec.lutStage == "vp") ? "auto" : "vp";
					std::ofstream mf(midTogglePath, std::ios::trunc);
					mf << BuildWaveAChaosConfigText(mid, runCapturePath);
				}
				SameSourceSeqReuseHandshakeState runReuseState;
				LiveTransitionProgressTracker runProgress(/*transitionFrameIdx=*/44);
				const Hdr10PlusMetadata dynMeta = MakeSyntheticHdr10PlusDynamicMeta(1600.0, 0.42, 0.50);
				opt.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
					FrameAction act;
					RunSameSourceSeqCadenceReuseAndLiveInvalidation(
						f, /*preInjectFrame=*/14, /*mutateDeadlineFrame=*/44, h, opt, *chosenFrame,
						midTogglePath, runLabel + " live toggle", runReuseState, act);
					if (runReuseState.completedFrame == f)
						runProgress.transitionFrame = f;
					runProgress.ObserveFrame(f, h.renderer);
					if (injectHdr10Plus && h.renderer != nullptr && runReuseState.completed && f >= 50)
						(void)VpvCalls::NoteNextFrameHdr10Plus(h.renderer, dynMeta);
					slotBuf.resize(chosenFrame->size());
					std::memcpy(slotBuf.data(), chosenFrame->data(), chosenFrame->size());
					act.customBuffer = &slotBuf;
					return act;
				};
				opt.afterLastFrame = [&](SoakRendererHandle& h, VideoStateComPtr&) {
					runProgress.ObserveFinal(opt.totalFrames, h.renderer);
				};

				ChaosSoakV2::Oracle1LegTrace o1;
				const SoakLegResult leg = ExecuteSoakLegUnderOracle1(
					opt, { *chosenFrame }, env.nvMon, env.cfgPath, o1, false, &runReuseState.skips);
				const ChaosSoakV2::Oracle2ScratchSnapshot o2 = ExtractOracle2FromLeg(opt.name, leg);
				AssertOracleVerdict(ChaosSoakV2::EvaluateOracle2ScratchShortageAndBalance(o2), opt.name);

				ChaosSoakV2::CropBarMaskPolicy barPolicy;
				barPolicy.checkActiveCropBars = true;
				// 134 px letterbox minus 2 px (Lanczos3 3-tap 2x downscale / 1-chroma-sample 4:2:0 vertical upsampler half-support) = 132 px.
				constexpr int barH = 132;
				barPolicy.activeRect = { 0, barH, 1920, 1080 - barH };
				barPolicy.studioLimitedRange = true;
				barPolicy.integerBitDepth = 10;
				barPolicy.allowedIntegerBarLsb = 1u;
				std::vector<std::string> runShas;
				std::vector<CaptureVerification> runCaps;
				VerifyLegCapturesWithOracle4(opt.name, leg, 1920, 1080, domain, barPolicy, &runShas, &runCaps);

				ChaosSoakV2::Oracle3VramTrace perRunVram;
				perRunVram.traceName = runLabel;
				perRunVram.hardwareRequired = true;
				const int perRunPostMutSampleIdx = (std::max)(0, 46 - opt.warmupFrames); // mutateDeadlineFrame(44) + 2; ms.frameIndex = f - opt.warmupFrames
				perRunVram.warmupEndFrame = perRunPostMutSampleIdx;
				perRunVram.minSteadySamples = 3u;
				perRunVram.geometry = enduranceVramTrace.geometry;
				perRunVram.geometry.sourceWidth = static_cast<uint32_t>(opt.width);
				perRunVram.geometry.sourceHeight = static_cast<uint32_t>(opt.height);
				AppendMemorySamplesToOracle3(leg.memorySamples, perRunPostMutSampleIdx, true, 0,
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
					// s.frameIndex is f - opt.warmupFrames (matching perRunPostMutSampleIdx = mutateDeadlineFrame + 2 - warmupFrames).
					if (s.frameIndex >= perRunPostMutSampleIdx)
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
				o5.segments.push_back(runProgress.BuildSegment(runLabel + "-PostLiveToggle", 8ULL));
				o5.reuseChecks.push_back(
					BuildVerifiedRepeatReuseCheck(runLabel + "-MidLegLiveLutTdMutation", runReuseState, runCaps));
				AssertOracleVerdict(ChaosSoakV2::EvaluateOracle5StallFreeProgressAndReuse(o5), runLabel);

				ChaosSoakV2::Oracle6ParityTrace o6;
				o6.traceName = runLabel;
				DllVramUsersSnapshot liveRunSlotsVram{};
				std::string liveRunSlotsVpStatus;
				std::string liveRunSlotsSkelStatus;
				bool checkedRunSlotsOffLive = false;
				if (doFaultRecovery)
				{
					WaveAChaosConfigSpec fSpec = spec;
					fSpec.customSigmaDeltaShader = true;
					fSpec.repeatReuseCleanCadence = false;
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
					optF.queueCapacity = 12;
					optF.queueDelayBudgetMs = 0;
					optF.queueSteadyPolicy = 5;
					optF.dolbyVisionTunnel = false;
					optF.onFrame = nullptr;
					optF.afterLastFrame = nullptr;
					optF.totalFrames = 16; optF.warmupFrames = 6;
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
					SoakLegOptions optR = optF;
					optR.name = runLabel + "-Recovery";
					optR.totalFrames = 26; optR.warmupFrames = 6;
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
					PopulateExemptStandingFallbacks(leg.fallbacksStatus, legR.fallbacksStatus, ft, true, /*recoveryIsSdr=*/true);
					o6.faultTransitions.push_back(ft);
				}

				if (doSlotsOff)
				{
					WaveAChaosConfigSpec sSpec = spec;
					sSpec.appearance = "off";
					sSpec.lutStage = "auto";
					sSpec.fboFloat32 = "on";
					sSpec.analysisLane = "on";
					sSpec.deterministicLane = false;
					sSpec.temporalDetail = "on";
					sSpec.debandVp = "on";
					sSpec.enableBarcoLoopback = true;
					sSpec.enableLedDrive = true;
					sSpec.pipelineSlotsOff = "repair.temporal_detail, repair.deband, drive.projector_control, drive.led_compensation";
					SoakLegOptions optS = opt;
					optS.name = runLabel + "-SlotsOff";
					optS.capturePath = "gpu";
					optS.width = 1920; optS.height = 1080;
					optS.encoding = VideoFrameEncoding::P010;
					optS.eotf = EOTF::SDR; optS.colorspace = ColorSpace::REC_709;
					optS.rateNum = 60000; optS.rateDen = 1001;
					optS.framePeriodMs = 24;
					optS.queueCapacity = 12;
					optS.queueDelayBudgetMs = 0;
					optS.queueSteadyPolicy = 5;
					optS.dolbyVisionTunnel = false;
					optS.onFrame = nullptr;
					optS.totalFrames = 24; optS.warmupFrames = 6;
					optS.captureAtFrames = { 16 };
					optS.memorySampleStride = 0; optS.latencySampleStride = 0;
					optS.configText = BuildWaveAChaosConfigText(sSpec);
					std::string liveRunSlotsLedStatus;
					checkedRunSlotsOffLive = true;
					optS.afterLastFrame = [&](SoakRendererHandle& h, VideoStateComPtr&) {
						liveRunSlotsVram = QueryRendererDllVramUsers();
						CString st;
						if (VpvCalls::GetModuleStatus(h.extension, "vp", st))
							liveRunSlotsVpStatus = CStringA(st).GetString();
						st.Empty();
						if (VpvCalls::GetModuleStatus(h.extension, "skeleton", st))
							liveRunSlotsSkelStatus = CStringA(st).GetString();
						st.Empty();
						if (VpvCalls::GetLedDriveStatus(h.extension, st))
							liveRunSlotsLedStatus = CStringA(st).GetString();
					};
					ChaosSoakV2::Oracle1LegTrace o1S;
					const SoakLegResult legS = ExecuteSoakLegUnderOracle1(optS, { frame1080Sdr }, env.nvMon, env.cfgPath, o1S);
					for (const std::string& cap : legS.captureJsons) DeleteCaptureFiles(cap);
					if (LegLogDispatchedVpDebander(legS) ||
						(liveRunSlotsLedStatus.find("active") != std::string::npos &&
						 liveRunSlotsLedStatus.find("inactive") == std::string::npos))
					{
						liveRunSlotsVpStatus += "\nvp_debander_dispatched\n";
					}
					Assert::IsTrue(checkedRunSlotsOffLive && liveRunSlotsVram.available,
						L"Endurance slots-off leg must query live VramUsers and module status");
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
					optO.queueSteadyPolicy = 3;
					optO.dolbyVisionTunnel = false;
					optO.onFrame = nullptr;
					optO.totalFrames = 10; optO.warmupFrames = 3;
					optO.captureAtFrames = { 8 };
					optO.memorySampleStride = 0; optO.latencySampleStride = 0;
					optO.configText = BuildWaveAChaosConfigText(oSpec);
					DllVramUsersSnapshot liveRunOrigVram{};
					optO.afterLastFrame = [&](SoakRendererHandle&, VideoStateComPtr&) {
						liveRunOrigVram = QueryRendererDllVramUsers();
					};
					ChaosSoakV2::Oracle1LegTrace o1O;
					const SoakLegResult legO = ExecuteSoakLegUnderOracle1(optO, { frame1080Sdr }, env.nvMon, env.cfgPath, o1O);
					for (const std::string& cap : legO.captureJsons) DeleteCaptureFiles(cap);

					o6.originalPathway.checked = true;
					o6.originalPathway.legLabel = optO.name;
					o6.originalPathway.vpvComputePassDispatches = (legO.gpuPasses > 0) ? static_cast<uint64_t>(legO.gpuPasses) : 0ULL;
					const auto origRunVpLines = VpStatusText::ReadRendererModule<char>(legO.vpModuleStatus);
					o6.originalPathway.tdPassDispatches = origRunVpLines.temporalDetail.Shown() ? 1ULL : 0ULL;
					o6.originalPathway.tdAllocatedGpuBytes =
						liveRunOrigVram.available ? (liveRunOrigVram.activeUsers + liveRunOrigVram.unpopulatedUsers) : 1ULL;
					o6.originalPathway.computeOnceSummaryLogged = (legO.gpuPasses >= 0);
					o6.originalPathway.postWarmupVpvShaderCompiles = (std::max)(0LL, legO.postWarmupRenderCompiles);
				}

				const DllVramUsersSnapshot postRunVram = QueryRendererDllVramUsers();
				ChaosSoakV2::TeardownAndRecreateAudit ta;
				ta.eventLabel = runLabel + "-TeardownAudit";
				if (checkedRunSlotsOffLive)
				{
					const auto runSlotsLines = VpStatusText::ReadRendererModule<char>(liveRunSlotsVpStatus);
					ta.disabledSlotsPassDispatches =
						(runSlotsLines.temporalDetail.Shown() ||
							liveRunSlotsVpStatus.find("vp_debander_dispatched") != std::string::npos)
						? 1ULL : 0ULL;
					ta.disabledSlotsRetainedGpuBytes =
						(!liveRunSlotsVram.available ||
							liveRunSlotsVram.unpopulatedUsers != 0u ||
							liveRunSlotsSkelStatus.find("temporal detail:") != std::string::npos ||
							liveRunSlotsSkelStatus.find("texture restore / detail pulse / debander:") != std::string::npos)
						? 1ULL : 0ULL;
				}
				// HIGH-1: Fail closed (: 1ULL) if DLL VramUsers telemetry is unavailable (never fail-open : 0ULL)!
				ta.liveGpuAllocationsAfterTeardown = postRunVram.available ? postRunVram.activeUsers : 1ULL;
				ta.vramUsersBytesAfterTeardown = postRunVram.available ? postRunVram.unpopulatedUsers : 1ULL;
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
				if (runsExecuted == 4)
				{
					baselineQuietVramMiB = quietVramMiB;
				}
				else if (runsExecuted > 4 && baselineQuietVramMiB >= 0.0)
				{
					const double maxQuiescentDriftMiB =
						ChaosSoakV2::DeriveRtx3050TiVramBudget(enduranceVramTrace.geometry).maxRetainedQuiescentDriftMiB;
					Assert::IsTrue((quietVramMiB - baselineQuietVramMiB) <= maxQuiescentDriftMiB,
						WideOf(runLabel + ": post-teardown quiescent local VRAM leak detected (quiet=" +
							std::to_string(quietVramMiB) + " MiB vs baseline=" + std::to_string(baselineQuietVramMiB) +
							" MiB, maxDrift=" + std::to_string(maxQuiescentDriftMiB) + " MiB)").c_str());
				}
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
