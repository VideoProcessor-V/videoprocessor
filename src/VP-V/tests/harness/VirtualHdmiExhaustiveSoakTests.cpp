// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Exhaustive Silent-Degradation & Endurance Virtual HDMI Soak Suite (Phases 7-13).
// Implements the Carbon-reviewed Blueprint (v2 + Phase 13 Addendum):
//   - Phases 7-11 + Phase 12a: Category=Footage (gates strictly on Kind::Gpu & Kind::Footage,
//     ZERO VP_SOAK_EXHAUSTIVE opt-in skip, ZERO SKIP-* strings emitted on pass), except Phase 9:
//     synthetic inputs only, Category=GpuHardware, Kind::Gpu only (P6 S6).
//   - Phase 12b + Phase 13: Category=Bench (non-colliding Kind::Bench + SKIP-SOAK-OPT-IN until
//     VP_SOAK_ENDURANCE=1 / VP_SOAK_CHAOS=1 + explicit duration/run bound is provided).
//   - Leaves VirtualHdmiSoakTests.cpp (Phases 1-6) and all Bill-owned files 100% untouched.

#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/OverloadOrder.h>
#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/PostPresentSpare.h>
#include <VP-V/core/StatusText.h>
#include <VP-V/modules/colour/appearance/AppearanceStage.h>
#include <VP-V/modules/colour/display_mapping/DvMath.h>
#include <VP-V/modules/input/signal/HdrInference.h>
#include <VP-V/modules/input/signal/HdrInferenceChoice.h>
#include <VP-V/modules/output/dither/CustomHookChain.h>
#include <VP-V/modules/output/dither/DitherNeedSeam.h>
#include <VP-V/modules/scaling/route_4k/Route4k.h>
#include <VP-V/segments/EntranceSegment.h>
#include <VP-V/tests/harness/VirtualHdmiSoakCommon.h>
#include <VP-V/tests/harness/VirtualHdmiSoakInvariants.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/custom.h>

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
#include <sstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace SoakCommon;
using namespace SoakInvariants;

namespace
{
	// Shared prerequisite gate for Category=Footage soak phases (MUST-6: Kind::Gpu + Kind::Footage ONLY,
	// never emits any SKIP-* text when passing!).
	struct FootageSessionEnv
	{
		bool ready = false;
		RealClip::Manifest manifest;
		NvidiaAdapterMonitor nvMon;
		NvmlTelemetryMonitor nvml; // H4: GPU clock/pstate/temp/throttle telemetry
		ScopedKeepAwake keepAwake; // H4: prevent laptop sleep/display-off during soak
		std::string nvName;
		std::unique_ptr<ScopedEnvVar> envAdapter;
		std::unique_ptr<ScopedEnvVar> envComputeOnce;
		std::unique_ptr<ScopedEnvVar> envShaderDir;
		std::unique_ptr<TempFolderScope> shotsFolder;
		std::unique_ptr<ScopedEnvVar> envCache;
		std::string cfgPath;
		std::string cacheDir;

		bool Initialize(const char* testName, const char* shotsPrefix)
		{
			if (!RequireHardwareGpu(testName))
				return false;

			manifest = RealClip::Manifest::Load();
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage, testName, manifest.Loaded(),
				manifest.error.empty() ? "real clip library manifest unavailable" : manifest.error))
				return false;
			return OpenSession(testName, shotsPrefix);
		}

		// S6 (P6-HARNESS-TESTS): phases whose inputs are all synthetic (built in the test) need the hardware GPU only.
		// They are Category=GpuHardware and never gate on the clip manifest, so a missing library cannot skip them.
		bool InitializeSynthetic(const char* testName, const char* shotsPrefix)
		{
			if (!RequireHardwareGpu(testName))
				return false;
			return OpenSession(testName, shotsPrefix);
		}

		bool RequireHardwareGpu(const char* testName)
		{
			const bool gpuHw = (SoakEnv("VP_TEST_GPU") == "hardware");
			return HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, testName, gpuHw,
				"set VP_TEST_GPU=hardware and VP_TEST_ADAPTER=NVIDIA");
		}

		bool OpenSession(const char* testName, const char* shotsPrefix)
		{
			std::string nvErr;
			const bool nvOk = nvMon.Initialize(nvName, nvErr);
			Assert::IsTrue(nvOk,
				WideOf(std::string(testName) + ": NVIDIA adapter lock failed: " + nvErr).c_str());
			Assert::IsTrue(UpperOf(nvName).find("NVIDIA") != std::string::npos,
				WideOf(std::string(testName) + ": expected NVIDIA adapter, got " + nvName).c_str());

			if (SoakEnv("VP_TEST_ADAPTER").empty())
				envAdapter.reset(new ScopedEnvVar("VP_TEST_ADAPTER", "NVIDIA"));
			envComputeOnce.reset(new ScopedEnvVar("VP_DEBUG_COMPUTE_ONCE", "1"));

			// Only set VP_TEST_SHADER_DIR when VP_SOAK_CUSTOM_DLL is not active (MUST-8 handles custom DLL).
			if (SoakEnv("VP_SOAK_CUSTOM_DLL").empty())
			{
				const std::string shaderRoot = StripTrailingSlash(BinaryFolder());
				envShaderDir.reset(new ScopedEnvVar("VP_TEST_SHADER_DIR", shaderRoot));
			}

			// P-BILL A4: captures go to <test host dir>\screenshots (Bill's folder); shotsFolder holds the configs only.
			RequireWritableTesthostScreenshots(testName);
			shotsFolder.reset(new TempFolderScope(shotsPrefix));

			if (SoakEnv("VP_SOAK_CUSTOM_DLL").empty())
			{
				cacheDir = BinaryFolder() + "vp-harness-shader-cache";
				CreateDirectoryA(cacheDir.c_str(), nullptr);
				CreateDirectoryA((cacheDir + "\\vprenderer").c_str(), nullptr);
				envCache.reset(new ScopedEnvVar("VP_TEST_SHADER_CACHE_DIR", cacheDir));
			}
			cfgPath = shotsFolder->Path() + "\\soak.cfg";

			// H4: Always log adapter, mains/battery state, sleep guard, and GPU clock/temp telemetry at session start.
			const PowerStatusSnapshot pwr = QueryPowerStatus();
			const GpuTelemetrySnapshot gpu = nvml.Query();
			Logger::WriteMessage((std::string(testName) + " env: adapter=" + nvName +
				" keepAwake=" + (keepAwake.Active() ? "on" : "off") + " " + pwr.Format() + " " + gpu.Format() + "\n").c_str());

			ready = true;
			return true;
		}
	};

	const RealClip::Clip* FindManifestClipOrSkip(const RealClip::Manifest& manifest, const char* testName,
		const std::vector<const char*>& preferredIds, int minFrames = 60)
	{
		// S7 (P6-HARNESS-TESTS): only the NAMED clips, in order, are eligible; the chosen id is logged (and any named
		// alternate is logged as a substitution). No other manifest clip is ever substituted: when none of the named
		// clips is present with minFrames, the test skips as Kind::Footage (fails under VP_TEST_REQUIRE_FOOTAGE=1).
		std::string named;
		for (const char* id : preferredIds)
		{
			named += (named.empty() ? "" : ", ") + std::string(id);
			const RealClip::Clip* c = manifest.Find(id);
			if (c && c->frames >= minFrames)
			{
				std::string line = std::string(testName) + " clip: " + c->id + " (" + std::to_string(c->frames) + " frames)";
				if (c->id != preferredIds.front())
				{
					line += " substituted for " + std::string(preferredIds.front());
					line += " (absent or under " + std::to_string(minFrames) + " frames)";
				}
				Logger::WriteMessage((line + "\n").c_str());
				return c;
			}
		}
		HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage, testName, false,
			"none of the named clips [" + named + "] is in the manifest with >= " + std::to_string(minFrames) + " frames");
		return nullptr;
	}

	void AssertLegHealthy(const std::string& label, const SoakLegResult& leg,
		size_t expectedCaptures, bool checkAttribution = true)
	{
		Assert::IsTrue(leg.created, WideOf(label + ": renderer failed to open: " + leg.errorDetail).c_str());
		Assert::IsTrue(leg.presented, WideOf(label + ": renderer never presented\n" + LogTail(leg.log)).c_str());
		Assert::IsTrue(UpperOf(leg.adapterName).find("NVIDIA") != std::string::npos,
			WideOf(label + ": bound non-NVIDIA adapter: " + leg.adapterName).c_str());
		Assert::AreEqual(0, leg.logErrorsOrNans,
			WideOf(label + ": fatal GPU/NaN log error: " + leg.errorDetail).c_str());
		Assert::AreEqual(0, leg.exactTokens.configIgnoredOrWarned,
			WideOf(label + ": schema/config warning or ignored profile: " + leg.configWarningDetail).c_str());
		Assert::AreEqual(0, leg.exactTokens.computeOnceDuplicate,
			WideOf(label + ": Compute-once DUPLICATE detected:\n" + leg.computeOnceDuplicateDetail + LogTail(leg.log)).c_str());
		Assert::AreEqual(0, leg.exactTokens.computeOnceGpuUnattributed,
			WideOf(label + ": Compute-once gpu UNATTRIBUTED: " + leg.gpuUnattributedDetail).c_str());
		// A2 (soak-detectors spec section A): VP_DEBUG_COMPUTE_ONCE is on for every Footage phase (FootageSessionEnv), so a
		// VP-V leg checked for attribution must log its compute-once summary: a missing summary fails closed instead of
		// silently skipping the attribution bars below.
		if (checkAttribution)
		{
			Assert::IsTrue(leg.gpuPasses >= 0,
				WideOf(label + ": compute-once summary missing (no \"Compute-once summary\" line in the leg log)\n" + LogTail(leg.log)).c_str());
			Assert::IsTrue(leg.gpuPasses > 0, WideOf(label + ": GpuAttribution recorded 0 passes").c_str());
			Assert::AreEqual(0LL, leg.gpuUnattributed,
				WideOf(label + ": gpuUnattributed=" + std::to_string(leg.gpuUnattributed) +
					" (" + leg.gpuUnattributedDetail + ")").c_str());
		}
		Assert::AreEqual(expectedCaptures, leg.captureJsons.size(),
			WideOf(label + ": unexpected capture count").c_str());
		Assert::IsTrue(leg.stopAndDestroyMs < 3000.0,
			WideOf(label + ": Stop()+Destroy() exceeded 3000 ms (" + std::to_string(leg.stopAndDestroyMs) + " ms)").c_str());
	}

	// A1 (soak-detectors spec section A): the Original pathway never engages compute-once (no GpuCreated notification reaches
	// ComputeOnceModule on Original), so its leg log has no compute-once report or summary and the parser keeps gpuPasses at -1.
	// Asserted unconditionally (the old guarded "gpuPasses >= 0 -> 0" form could never run). The parser's non-vacuity is the
	// VP-V twin of the same run, held to a summary with gpuPasses > 0 by AssertLegHealthy (A2).
	void AssertOriginalLegHasNoComputeOnce(const std::string& label, const SoakLegResult& leg)
	{
		Assert::IsFalse(leg.log.empty(), WideOf(label + ": the leg log was not read").c_str());
		Assert::AreEqual(-1LL, leg.gpuPasses,
			WideOf(label + ": Original pathway must not engage compute-once (gpu-passes " + std::to_string(leg.gpuPasses) + ")").c_str());
		for (const std::string& line : leg.log)
			Assert::IsTrue(line.find("Compute-once report") == std::string::npos && line.find("Compute-once summary") == std::string::npos,
				WideOf(label + ": Original pathway must not engage compute-once: " + line).c_str());
	}

	// H4: Enforces GPU percentile budgets strictly on AC + steady P0 clocks; visibly labels report-only
	// when running on battery or when NVML reports clock shift / thermal throttling (never silently skips).
	void VerifyGpuTimingBudgetWithThermalGate(const std::string& label, const TimingStats& gpuTs,
		size_t minCount, double maxP50, double maxP95, double maxP99,
		const PowerStatusSnapshot& pwr, const GpuTelemetrySnapshot& gpuStart, const GpuTelemetrySnapshot& gpuEnd)
	{
		Assert::IsTrue(gpuTs.count >= minCount,
			WideOf(label + ": insufficient GPU timing samples (" + std::to_string(gpuTs.count) +
				" < " + std::to_string(minCount) + ")").c_str());
		std::string unsteadyWhy;
		const bool onAc = (!pwr.known || pwr.acOnline);
		const bool steadyClocks = !gpuStart.available || NvmlTelemetryMonitor::IsSteadyP0(gpuStart, gpuEnd, unsteadyWhy);
		std::ostringstream logLine;
		logLine << label << " GPU timings: n=" << gpuTs.count
		        << " p50=" << std::fixed << std::setprecision(2) << gpuTs.p50
		        << " p95=" << gpuTs.p95 << " p99=" << gpuTs.p99 << " ms | "
		        << pwr.Format() << " | start[" << gpuStart.Format() << "] end[" << gpuEnd.Format() << "]\n";
		Logger::WriteMessage(logLine.str().c_str());

		if (!onAc || !steadyClocks)
		{
			const std::string why = !onAc ? "battery power" : unsteadyWhy;
			Logger::WriteMessage(("GPU-TIMING-REPORT-ONLY (" + label + "): " + why +
				" — frame-period ms budget held in report-only mode\n").c_str());
			return;
		}
		Assert::IsTrue(gpuTs.p50 <= maxP50 && gpuTs.p95 <= maxP95 && gpuTs.p99 <= maxP99,
			WideOf(label + " GPU budget exceeded on AC steady P0 (p50=" + std::to_string(gpuTs.p50) +
				", p95=" + std::to_string(gpuTs.p95) + ", p99=" + std::to_string(gpuTs.p99) + " ms)").c_str());
	}

	// M4: Overload-specific evidence check — never passes on unrelated fallback text (e.g. dither_need or screen white).
	bool CheckOverloadEngaged(const SoakLegResult& leg, std::string& outSignal)
	{
		if (leg.droppedFrames > 0)
		{
			outSignal = "droppedFrames=" + std::to_string(leg.droppedFrames);
			return true;
		}
		if (leg.fallbacksStatus.find("skeleton_overload") != std::string::npos ||
			leg.fallbacksStatus.find("overload:") != std::string::npos)
		{
			outSignal = "fallbacksStatus=" + leg.fallbacksStatus;
			return true;
		}
		if (LogContains(leg.log, "Alpha backlog recovery:"))
		{
			outSignal = "log=Alpha backlog recovery";
			return true;
		}
		if (LogContains(leg.log, "Alpha queue hard overflow"))
		{
			outSignal = "log=Alpha queue hard overflow";
			return true;
		}
		outSignal = "none (dropped=0, fallbacks='" + leg.fallbacksStatus + "')";
		return false;
	}

	// H5: Non-colliding Bench + Soak opt-in gate.
	// - Routine Bench runs (VP_TEST_BENCH=1, VP_TEST_REQUIRE_BENCH=1) satisfy Kind::Bench without failing,
	//   then cleanly emit SKIP-SOAK-OPT-IN unless the explicit multi-hour soak opt-in env var is set.
	// - Under VP_TEST_REQUIRE_SOAK=1 or VP_TEST_REQUIRE_ALL=1, missing opt-in fails closed.
	// - When opted in, refuses unattended battery runs unless VP_SOAK_ALLOW_BATTERY=1 (H4).
	bool CheckSoakOptInOrSkip(const char* testName, const char* optInEnvName, const char* durationHint)
	{
		const bool soakOptIn = (SoakEnv(optInEnvName) == "1");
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
				"=1 (" + durationHint + ") to run multi-hour soak\n").c_str());
			return false;
		}

		const PowerStatusSnapshot pwr = QueryPowerStatus();
		if (pwr.known && !pwr.acOnline && SoakEnv("VP_SOAK_ALLOW_BATTERY") != "1")
		{
			Assert::Fail(WideOf(std::string(testName) + " (H4): refusing unattended endurance/chaos soak on battery (" +
				pwr.Format() + ") — plug in AC mains or set VP_SOAK_ALLOW_BATTERY=1").c_str());
		}
		return true;
	}

	// -------------------------------------------------------------------------
	// Isolated Direct RTX 3050 Ti GPU Probe #1: Route4k::Module::Apply (MUST-1)
	// Executes directly on hardware pl_gpu so Phases 7.3 & 9.1 provide real
	// Red-Green proof of Pod 2 HIGH-3 regardless of EntranceSegment wiring.
	// -------------------------------------------------------------------------
	struct DirectPlDevice
	{
		pl_log log = nullptr;
		pl_d3d11 d3d11 = nullptr;
		pl_dispatch dispatch = nullptr;
		pl_renderer renderer = nullptr;

		~DirectPlDevice()
		{
			if (renderer) pl_renderer_destroy(&renderer);
			if (dispatch) pl_dispatch_destroy(&dispatch);
			if (d3d11) pl_d3d11_destroy(&d3d11);
			if (log) pl_log_destroy(&log);
		}

		bool Open()
		{
			pl_log_params lp{};
			lp.log_level = PL_LOG_WARN;
			log = pl_log_create(PL_API_VER, &lp);
			std::string adapterName;
			const pl_d3d11_params params = ExtendedRangeGpuProbe::TestDeviceParams(&adapterName);
			d3d11 = pl_d3d11_create(log, &params);
			if (!d3d11 || !d3d11->gpu)
				return false;
			dispatch = pl_dispatch_create(log, d3d11->gpu);
			renderer = pl_renderer_create(log, d3d11->gpu);
			return dispatch != nullptr && renderer != nullptr;
		}
		pl_gpu PlGpu() const { return d3d11 ? d3d11->gpu : nullptr; }
	};

	// L7: Exception-safe RAII guards for direct libplacebo GPU textures, hooks, and Route4k module.
	struct ScopedPlTex
	{
		pl_gpu gpu = nullptr;
		pl_tex tex = nullptr;
		ScopedPlTex(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
		~ScopedPlTex() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
		ScopedPlTex(const ScopedPlTex&) = delete;
		ScopedPlTex& operator=(const ScopedPlTex&) = delete;
	};

	struct ScopedPlHook
	{
		const pl_hook* hook = nullptr;
		explicit ScopedPlHook(const pl_hook* h) : hook(h) {}
		~ScopedPlHook() { if (hook) pl_mpv_user_shader_destroy(&hook); }
		ScopedPlHook(const ScopedPlHook&) = delete;
		ScopedPlHook& operator=(const ScopedPlHook&) = delete;
	};

	struct ScopedRoute4kModule
	{
		pl_gpu gpu = nullptr;
		Route4k::Module mod;
		explicit ScopedRoute4kModule(pl_gpu g) : gpu(g) {}
		~ScopedRoute4kModule() { if (gpu) mod.Release(gpu); }
		ScopedRoute4kModule(const ScopedRoute4kModule&) = delete;
		ScopedRoute4kModule& operator=(const ScopedRoute4kModule&) = delete;
	};

	bool DownloadTexAsFloat(pl_gpu gpu, pl_tex tex, int components, std::vector<float>& out)
	{
		if (!gpu || !tex)
			return false;
		const pl_fmt f32 = pl_find_fmt(gpu, PL_FMT_FLOAT, components, 32, 32,
			static_cast<enum pl_fmt_caps>(PL_FMT_CAP_BLITTABLE | PL_FMT_CAP_HOST_READABLE));
		if (!f32)
			return false;
		pl_tex_params rp{};
		rp.w = tex->params.w;
		rp.h = tex->params.h;
		rp.format = f32;
		rp.blit_dst = true;
		rp.host_readable = true;
		ScopedPlTex readable(gpu, pl_tex_create(gpu, &rp));
		if (!readable.tex)
			return false;
		pl_tex_blit_params bp{};
		bp.src = tex;
		bp.dst = readable.tex;
		pl_tex_blit(gpu, &bp);
		pl_gpu_finish(gpu);
		out.assign(static_cast<size_t>(rp.w) * static_cast<size_t>(rp.h) * static_cast<size_t>(components), 0.0f);
		pl_tex_transfer_params tp{};
		tp.tex = readable.tex;
		tp.ptr = out.data();
		return pl_tex_download(gpu, &tp);
	}

	CapturedImage10 RunDirectRoute4kGpuProbe(const std::vector<uint8_t>& p010, int srcW, int srcH,
		int dstW, int dstH, const pl_rect2df& activeCrop, bool bt2020)
	{
		DirectPlDevice dev;
		Assert::IsTrue(dev.Open(), L"RunDirectRoute4kGpuProbe: failed to create hardware pl_d3d11 device");
		pl_gpu gpu = dev.PlGpu();

		const int cw = srcW / 2;
		const int ch = srcH / 2;
		const uint16_t* srcY = reinterpret_cast<const uint16_t*>(p010.data());
		const uint16_t* srcUv = reinterpret_cast<const uint16_t*>(p010.data() + static_cast<size_t>(srcW) * static_cast<size_t>(srcH) * 2u);

		pl_tex_params lp{};
		lp.w = srcW; lp.h = srcH;
		lp.format = pl_find_named_fmt(gpu, "r16");
		lp.sampleable = true;
		lp.initial_data = srcY;
		ScopedPlTex lumaTex(gpu, pl_tex_create(gpu, &lp));
		Assert::IsNotNull(lumaTex.tex, L"RunDirectRoute4kGpuProbe: r16 upload failed");

		pl_tex_params cp{};
		cp.w = cw; cp.h = ch;
		cp.format = pl_find_named_fmt(gpu, "rg16");
		cp.sampleable = true;
		cp.initial_data = srcUv;
		ScopedPlTex chromaTex(gpu, pl_tex_create(gpu, &cp));
		Assert::IsNotNull(chromaTex.tex, L"RunDirectRoute4kGpuProbe: rg16 upload failed");

		pl_frame src{};
		src.num_planes = 2;
		src.planes[0].texture = lumaTex.tex;
		src.planes[0].components = 1;
		src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
		src.planes[1].texture = chromaTex.tex;
		src.planes[1].components = 2;
		src.planes[1].component_mapping[0] = PL_CHANNEL_CB;
		src.planes[1].component_mapping[1] = PL_CHANNEL_CR;
		src.planes[1].shift_x = -0.5f;
		src.planes[1].shift_y = bt2020 ? -0.5f : 0.0f;
		src.crop = activeCrop;

		Route4k::Config cfg;
		cfg.mode = Route4k::Mode::Always4k;
		Assert::IsTrue(Route4k::ParseKernel("lanczos3", cfg.sharpFilter));
		Assert::IsTrue(Route4k::ParseKernel("hermite", cfg.safeFilter));
		cfg.sharpAntiring = 0.5f;
		cfg.safeAntiring = 0.5f;
		cfg.wBase = 0.5f;
		cfg.preferFloat32 = true;

		const Route4k::PlanResult plan = Route4k::Plan(srcW, srcH, dstW, dstH, dstW, dstH, false, true, false, cfg);
		Assert::IsTrue(plan.shouldRun, L"RunDirectRoute4kGpuProbe: Route4k::Plan must schedule upscale");

		ScopedRoute4kModule scopedMod(gpu);
		pl_frame out{};
		const bool applied = scopedMod.mod.Apply(gpu, dev.dispatch, src, plan, cfg, out, 0);
		Assert::IsTrue(applied, WideOf("RunDirectRoute4kGpuProbe: Route4k::Apply failed: " + scopedMod.mod.LastError()).c_str());

		std::vector<float> yOut, uvOut;
		Assert::IsTrue(DownloadTexAsFloat(gpu, out.planes[0].texture, 1, yOut),
			L"RunDirectRoute4kGpuProbe: luma download failed");
		Assert::IsTrue(DownloadTexAsFloat(gpu, out.planes[1].texture, 2, uvOut),
			L"RunDirectRoute4kGpuProbe: chroma download failed");

		const int outW = out.planes[0].texture->params.w;
		const int outH = out.planes[0].texture->params.h;
		const int outCw = out.planes[1].texture->params.w;
		const int outCh = out.planes[1].texture->params.h;
		const double shiftX = static_cast<double>(out.planes[1].shift_x);
		const double shiftY = static_cast<double>(out.planes[1].shift_y);

		// Reconstruct 10-bit RGB CapturedImage10 using libplacebo's exact integer chroma-to-luma
		// scaling ratios (renderer.c pass_read_image: rrx = 1/round(1/rx), rry = 1/round(1/ry) for rx,ry <= 1)
		// so fractional subsampling ratios on odd output dimensions are not masked.
		const double rrx = 1.0 / (std::max)(1.0, std::round(static_cast<double>(outW) / static_cast<double>(outCw)));
		const double rry = 1.0 / (std::max)(1.0, std::round(static_cast<double>(outH) / static_cast<double>(outCh)));
		CapturedImage10 img;
		img.width = outW;
		img.height = outH;
		img.rgb.resize(static_cast<size_t>(outW) * static_cast<size_t>(outH) * 3u, 0);
		for (int y = 0; y < outH; ++y)
		{
			const double cy = ClampDouble(((static_cast<double>(y) + 0.5 - shiftY) * rry) - 0.5,
				0.0, static_cast<double>(outCh - 1));
			const int cy0 = static_cast<int>(std::floor(cy));
			const int cy1 = (std::min)(outCh - 1, cy0 + 1);
			const double fy = cy - static_cast<double>(cy0);
			for (int x = 0; x < outW; ++x)
			{
				const double cx = ClampDouble(((static_cast<double>(x) + 0.5 - shiftX) * rrx) - 0.5,
					0.0, static_cast<double>(outCw - 1));
				const int cx0 = static_cast<int>(std::floor(cx));
				const int cx1 = (std::min)(outCw - 1, cx0 + 1);
				const double fx = cx - static_cast<double>(cx0);

				auto fetchC = [&](int xx, int yy, int comp) -> double {
					const size_t idx = (static_cast<size_t>(yy) * static_cast<size_t>(outCw) + static_cast<size_t>(xx)) * 2u + static_cast<size_t>(comp);
					return static_cast<double>(uvOut[idx]) * (65535.0 / 64.0);
				};
				const double cb = (fetchC(cx0, cy0, 0) * (1.0 - fx) + fetchC(cx1, cy0, 0) * fx) * (1.0 - fy) +
					(fetchC(cx0, cy1, 0) * (1.0 - fx) + fetchC(cx1, cy1, 0) * fx) * fy;
				const double cr = (fetchC(cx0, cy0, 1) * (1.0 - fx) + fetchC(cx1, cy0, 1) * fx) * (1.0 - fy) +
					(fetchC(cx0, cy1, 1) * (1.0 - fx) + fetchC(cx1, cy1, 1) * fx) * fy;
				const double y10 = static_cast<double>(yOut[static_cast<size_t>(y) * static_cast<size_t>(outW) + static_cast<size_t>(x)]) * (65535.0 / 64.0);
				double r = 0.0, g = 0.0, b = 0.0;
				YCbCr10ToRgb10(y10, cb, cr, bt2020, true, r, g, b);
				img.Set(x, y, ClampCode10(r), ClampCode10(g), ClampCode10(b));
			}
		}
		return img;
	}

	// -------------------------------------------------------------------------
	// Isolated Direct RTX 3050 Ti GPU Probe #2: Direct PL_COLOR_TRC_PQ Target (MUST-2)
	// Unconditionally exercises apx_pq == 1 on hardware D3D11 even on SDR Windows desktops!
	// -------------------------------------------------------------------------
	std::string LoadShaderFromActiveDir(const char* filename)
	{
		std::vector<std::string> candidates;
		const std::string envDir = StripTrailingSlash(SoakEnv("VP_TEST_SHADER_DIR"));
		if (!envDir.empty())
		{
			candidates.push_back(envDir + "\\shaders\\" + filename);
			candidates.push_back(envDir + "\\" + filename);
		}
		const std::string binDir = StripTrailingSlash(BinaryFolder());
		candidates.push_back(binDir + "\\shaders\\" + filename);
		candidates.push_back(binDir + "\\vprenderer\\shaders\\" + filename);
		candidates.push_back(binDir + "\\..\\vprenderer\\shaders\\" + filename);
		for (const std::string& p : candidates)
		{
			const std::string text = ReadFileText(p);
			if (!text.empty())
				return text;
		}
		return std::string();
	}

	std::vector<double> RunDirectPqAppearanceGpuProbe(double screenWhiteNits, RoomLight::Room room,
		double strength, const std::vector<double>& pqCodesIn)
	{
		DirectPlDevice dev;
		Assert::IsTrue(dev.Open(), L"RunDirectPqAppearanceGpuProbe: failed to open hardware pl_d3d11 device");
		pl_gpu gpu = dev.PlGpu();

		const std::string shaderSrc = LoadShaderFromActiveDir("vp_cam16_appearance.glsl");
		Assert::IsFalse(shaderSrc.empty(), L"RunDirectPqAppearanceGpuProbe: vp_cam16_appearance.glsl not found");
		ScopedPlHook scopedHook(pl_mpv_user_shader_parse(gpu, shaderSrc.data(), shaderSrc.size()));
		Assert::IsNotNull(scopedHook.hook, L"RunDirectPqAppearanceGpuProbe: pl_mpv_user_shader_parse rejected vp_cam16_appearance.glsl");

		// ITU-R BT.2020-2 primaries
		static const double kBt2020R[2] = { 0.708, 0.292 };
		static const double kBt2020G[2] = { 0.170, 0.797 };
		static const double kBt2020B[2] = { 0.131, 0.046 };

		AppearanceStage::Inputs in;
		in.on = true;
		in.strength = strength;
		in.sourceSdr = false;
		in.signalPq = true;
		in.trimApplied = true;
		in.trimTargetNits = 1000.0;
		in.sdrTargetNits = 203.0;
		in.screenWhiteNits = screenWhiteNits;
		in.room.room = room;
		in.recordAvailable = true;
		in.record.smoothedLux = (room == RoomLight::Room::LivingLit) ? 85.0 : 0.0;
		in.record.valid = true;
		Assert::IsTrue(DvMath::RgbToXyz(kBt2020R, kBt2020G, kBt2020B, DvMath::kD65, in.rgbToXyz));

		RoomLight::Smoother smoother;
		const AppearanceStage::Decision dec = AppearanceStage::Decide(in, smoother);
		for (const auto& kv : dec.parameters)
			Assert::IsTrue(CustomHookChain::SetHookParameter(scopedHook.hook, kv.first, kv.second),
				WideOf(std::string("RunDirectPqAppearanceGpuProbe: SetHookParameter failed for ") + kv.first).c_str());

		const int width = static_cast<int>(pqCodesIn.size());
		const int height = 2;
		std::vector<float> rgba(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u, 1.0f);
		for (int y = 0; y < height; ++y)
		{
			for (int x = 0; x < width; ++x)
			{
				const float v = static_cast<float>(pqCodesIn[static_cast<size_t>(x)] / 1023.0);
				const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4u;
				rgba[idx + 0] = v;
				rgba[idx + 1] = v;
				rgba[idx + 2] = v;
				rgba[idx + 3] = 1.0f;
			}
		}

		const pl_fmt f32 = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
			static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
		Assert::IsNotNull(f32, L"RunDirectPqAppearanceGpuProbe: no RGBA32F format");

		pl_tex_params sp{};
		sp.w = width; sp.h = height; sp.format = f32; sp.sampleable = true; sp.initial_data = rgba.data();
		ScopedPlTex srcTex(gpu, pl_tex_create(gpu, &sp));
		Assert::IsNotNull(srcTex.tex);

		// Render onto explicit PL_COLOR_TRC_PQ rgb10a2 target (falls back to RGBA32F if rgb10a2 lacks host_readable).
		const pl_fmt pqFmt = pl_find_named_fmt(gpu, "rgb10a2");
		const bool useRgb10A2 = pqFmt && (pqFmt->caps & PL_FMT_CAP_RENDERABLE) && (pqFmt->caps & PL_FMT_CAP_BLITTABLE);
		pl_tex_params tp{};
		tp.w = width; tp.h = height;
		tp.format = useRgb10A2 ? pqFmt : f32;
		tp.renderable = true;
		tp.blit_src = true;
		tp.host_readable = !useRgb10A2;
		ScopedPlTex dstTex(gpu, pl_tex_create(gpu, &tp));
		Assert::IsNotNull(dstTex.tex);

		auto makeFrame = [](pl_tex t) {
			pl_frame f{};
			f.num_planes = 1;
			f.planes[0].texture = t;
			f.planes[0].components = 4;
			for (int c = 0; c < 4; ++c) f.planes[0].component_mapping[c] = c;
			f.repr.sys = PL_COLOR_SYSTEM_RGB;
			f.repr.levels = PL_COLOR_LEVELS_FULL;
			f.color.primaries = PL_COLOR_PRIM_BT_2020;
			f.color.transfer = PL_COLOR_TRC_PQ;
			return f;
		};
		pl_frame image = makeFrame(srcTex.tex);
		pl_frame target = makeFrame(dstTex.tex);

		pl_render_params rparams = pl_render_fast_params;
		rparams.dither_params = nullptr;
		rparams.error_diffusion = nullptr;
		rparams.hooks = &scopedHook.hook;
		rparams.num_hooks = 1;
		Assert::IsTrue(pl_render_image(dev.renderer, &image, &target, &rparams),
			L"RunDirectPqAppearanceGpuProbe: pl_render_image failed");
		pl_gpu_finish(gpu);

		std::vector<float> dl;
		Assert::IsTrue(DownloadTexAsFloat(gpu, dstTex.tex, 4, dl), L"RunDirectPqAppearanceGpuProbe: download failed");

		std::vector<double> outCodes(static_cast<size_t>(width), 0.0);
		for (int x = 0; x < width; ++x)
		{
			const float r = dl[static_cast<size_t>(x) * 4u + 0u];
			const float g = dl[static_cast<size_t>(x) * 4u + 1u];
			const float b = dl[static_cast<size_t>(x) * 4u + 2u];
			Assert::IsTrue(std::isfinite(r) && std::isfinite(g) && std::isfinite(b),
				L"RunDirectPqAppearanceGpuProbe: non-finite PQ pixel output");
			outCodes[static_cast<size_t>(x)] = static_cast<double>(r + g + b) * (1023.0 / 3.0);
		}
		return outCodes;
	}
}

namespace VideoProcessorTest
{
	TEST_CLASS(VirtualHdmiExhaustiveSoakTests)
	{
	public:
		// =========================================================================
		// PHASE 7 — Aspect Ratio, Letterbox/Pillarbox, Asymmetric Crop, Anamorphic & First-Event Hitch
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Phase07_AspectLetterboxPillarboxAndAsymmetricCropInvariance)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Phase07_AspectLetterboxPillarboxAndAsymmetricCropInvariance)
		{
			const char* const kTestName = "Phase07_AspectLetterboxPillarboxAndAsymmetricCropInvariance";
			FootageSessionEnv env;
			if (!env.Initialize(kTestName, "vp-soak-p7"))
				return;

			// MUST-7: True bar-free 16:9 reference from r3_dinner.mkv (zero pad) + center-cropped tos_dark_2stops.
			RealClip::Clip dinnerClip;
			if (!MakeDirectClip(env.manifest.root, "round3\\masters\\r3_dinner.mkv", 3840, 2160, 24000, 1001, kTestName, dinnerClip))
				return;
			const RealClip::Clip* darkClip = FindManifestClipOrSkip(env.manifest, kTestName,
				{ "tos_dark_2stops_23976p_3min", "tos_24p_3min" }, 30);
			if (!darkClip)
				return;

			std::string decErr;
			std::vector<std::vector<BYTE>> dinnerBarFree, darkCenterCropped;
			Assert::IsTrue(DecodeClipFramesEx(env.manifest, dinnerClip, 1920, 1080, VideoFrameEncoding::P010, 6, true, dinnerBarFree, decErr),
				WideOf("Phase 7: r3_dinner bar-free decode failed: " + decErr).c_str());
			Assert::IsTrue(DecodeClipFramesEx(env.manifest, *darkClip, 1920, 1080, VideoFrameEncoding::P010, 6, true, darkCenterCropped, decErr),
				WideOf("Phase 7: tos_dark center-crop decode failed: " + decErr).c_str());

			// 1. Calibrated synthetic grain + dark-edge probe: bit-identical interior across 7a-Ref, 7b-Scope, 7c-Pillar.
			const std::vector<BYTE> synthRef = BuildGrainAndEdgeFrameP010(1920, 1080, 0x707AULL, 3.0, 2.5, 380, 76);
			std::vector<BYTE> synthScope = synthRef;
			ApplyLetterboxP010(synthScope, 1920, 1080, 140, 140);
			std::vector<BYTE> synthPillar = synthRef;
			ApplyPillarboxP010(synthPillar, 1920, 1080, 240, 240);

			const SoakProfileSections kDebandGuardedSec = MakeProbeSec(
				"deband_vp: on\ndeband_vp_grain_guard: on\n", "", "automatic_crop: true\n");
			const SoakProfileSections kDebandUnguardedNegSec = MakeProbeSec(
				"deband_vp: on\ndeband_vp_grain_guard: off\n", "", "automatic_crop: false\n");

			auto runOneFrame = [&](const std::string& tag, const std::vector<BYTE>& frame,
				const SoakProfileSections& sec, int w, int h, int winW, int winH, CapturedImage10& outImg) -> SoakLegResult {
				SoakLegOptions opt;
				opt.name = tag;
				opt.useSections = true;
				opt.sections = sec;
				opt.width = w; opt.height = h;
				opt.windowWidth = winW; opt.windowHeight = winH;
				opt.encoding = VideoFrameEncoding::P010;
				opt.totalFrames = 20;
				opt.warmupFrames = 6;
				opt.captureAtFrames = { 16 };
				const SoakLegResult leg = RunSoakLeg(opt, { frame }, env.nvMon, env.cfgPath);
				AssertLegHealthy(tag, leg, 1u);
				const CaptureVerification cv = VerifyCaptureJson(leg.captureJsons[0], winW, winH, &outImg);
				Assert::IsTrue(cv.valid, WideOf(tag + ": invalid capture").c_str());
				return leg;
			};

			CapturedImage10 imgRef, imgScope, imgPillar, imgNegNoGuard;
			runOneFrame("Phase7a-Ref", synthRef, kDebandGuardedSec, 1920, 1080, 1920, 1080, imgRef);
			runOneFrame("Phase7b-Scope", synthScope, kDebandGuardedSec, 1920, 1080, 1920, 1080, imgScope);
			runOneFrame("Phase7c-Pillar", synthPillar, kDebandGuardedSec, 1920, 1080, 1920, 1080, imgPillar);
			runOneFrame("Phase7a-NegNoGuard", synthRef, kDebandUnguardedNegSec, 1920, 1080, 1920, 1080, imgNegNoGuard);

			// Assertion 1: Interior grain floor invariance (<= 15%) + border strip >= 0.80 * interior + negative control!
			const RectInt interiorRoi{ 336, 236, 1584, 844 };
			const GrainMetrics gRef = MeasureHighPassGrainStd(imgRef, interiorRoi, false);
			const GrainMetrics gScope = MeasureHighPassGrainStd(imgScope, interiorRoi, false);
			const GrainMetrics gPillar = MeasureHighPassGrainStd(imgPillar, interiorRoi, false);
			const GrainMetrics gNeg = MeasureHighPassGrainStd(imgNegNoGuard, interiorRoi, false);

			Assert::IsTrue(gRef.sigmaY > 1.0 && gRef.sigmaCb > 0.5, L"Phase 7a-Ref must contain measurable interior grain");
			Assert::IsTrue(gNeg.sigmaY < 0.65 * gRef.sigmaY || gNeg.sigmaCb < 0.65 * gRef.sigmaCb,
				L"Phase 7 negative control: deband_vp_grain_guard: off must strip interior grain substantially");
			Assert::IsTrue(std::fabs(gScope.sigmaY - gRef.sigmaY) <= 0.15 * gRef.sigmaY,
				L"Phase 7b-Scope: letterbox bars degraded interior luma grain > 15%");
			Assert::IsTrue(std::fabs(gScope.sigmaCb - gRef.sigmaCb) <= 0.15 * gRef.sigmaCb + 0.15,
				L"Phase 7b-Scope: letterbox bars poisoned P10c interior chroma grain > 15%");
			Assert::IsTrue(std::fabs(gPillar.sigmaCb - gRef.sigmaCb) <= 0.15 * gRef.sigmaCb + 0.15,
				L"Phase 7c-Pillar: pillarbox bars poisoned P10c interior chroma grain > 15%");
			const GrainMetrics gBorderStrip = MeasureHighPassGrainStd(imgScope, { 336, 224, 1584, 256 }, false);
			Assert::IsTrue(gBorderStrip.sigmaY >= 0.80 * gRef.sigmaY,
				L"Phase 7b-Scope: NMIN_BODY border strip grain collapsed < 80% of interior");

			// MEDIUM-5 (Rule 3 Audit Addition #9): Real bar-free 16:9 encoded footage (r3_dinner.mkv)
			// vs letterboxed scope container grain invariance check.
			{
				std::vector<BYTE> realScope = dinnerBarFree[0];
				ApplyLetterboxP010(realScope, 1920, 1080, 140, 140);
				CapturedImage10 realRefImg, realScopeImg;
				runOneFrame("Phase7a-RealDinnerRef", dinnerBarFree[0], kDebandGuardedSec, 1920, 1080, 1920, 1080, realRefImg);
				runOneFrame("Phase7b-RealDinnerScope", realScope, kDebandGuardedSec, 1920, 1080, 1920, 1080, realScopeImg);
				const GrainMetrics grRef = MeasureHighPassGrainStd(realRefImg, interiorRoi, false);
				const GrainMetrics grScope = MeasureHighPassGrainStd(realScopeImg, interiorRoi, false);
				// M7: Never silently skip when real footage grain drops below floor — fail visibly!
				Assert::IsTrue(grRef.sigmaY > 0.5 && grRef.sigmaCb > 0.25,
					WideOf("Phase 7b-RealDinnerScope: r3_dinner reference frame lacked measurable grain (sigmaY=" +
						std::to_string(grRef.sigmaY) + ", sigmaCb=" + std::to_string(grRef.sigmaCb) + ")").c_str());
				Assert::IsTrue(std::fabs(grScope.sigmaY - grRef.sigmaY) <= 0.15 * grRef.sigmaY + 0.15,
					L"Phase 7b-RealDinnerScope: letterbox bars degraded real-footage interior luma grain > 15%");
				Assert::IsTrue(std::fabs(grScope.sigmaCb - grRef.sigmaCb) <= 0.15 * grRef.sigmaCb + 0.15,
					L"Phase 7b-RealDinnerScope: letterbox bars poisoned real-footage interior chroma grain > 15%");
			}

			// Assertion 2 (HIGH-3 & MEDIUM-5): Dedicated uniform dark active probe (Y=76 across y in [140, 940))
			// comparing outer 64-px strip [140, 204) against NON-OVERLAPPING true interior [300, 780),
			// plus automatic_crop: false negative control and real darkCenterCropped footage check!
			{
				std::vector<BYTE> darkBleedScope = BuildDarkBorderBleedProbeP010(1920, 1080, 76);
				ApplyLetterboxP010(darkBleedScope, 1920, 1080, 140, 140);
				CapturedImage10 imgDarkGuarded, imgDarkUnmaskedNeg;
				runOneFrame("Phase7.2-DarkBleedGuarded", darkBleedScope, kDebandGuardedSec, 1920, 1080, 1920, 1080, imgDarkGuarded);
				runOneFrame("Phase7.2-DarkBleedUnmaskedNeg", darkBleedScope,
					MakeProbeSec("deband_vp: on\n", "", "automatic_crop: false\n"),
					1920, 1080, 1920, 1080, imgDarkUnmaskedNeg);

				double scopeBleed = 0.0;
				int scopeBarMax = 0;
				MeasureBorderBleed(imgDarkGuarded, { 300, 140, 1620, 204 }, { 300, 300, 1620, 780 }, { 300, 10, 1620, 130 },
					false, scopeBleed, scopeBarMax);
				Assert::IsTrue(scopeBleed <= 1.0,
					WideOf("Phase 7.2: VpDebander dark border bleed=" + std::to_string(scopeBleed) + " > 1.0 code").c_str());
				Assert::IsTrue(scopeBarMax <= 1,
					WideOf("Phase 7.2: letterbox bar leaked non-black code=" + std::to_string(scopeBarMax)).c_str());

				// In-test negative control (Rule 3): automatic_crop: false leaves bars unmasked -> measurable bleed!
				double negBleed = 0.0;
				int negBarMax = 0;
				MeasureBorderBleed(imgDarkUnmaskedNeg, { 300, 140, 1620, 204 }, { 300, 300, 1620, 780 }, { 300, 10, 1620, 130 },
					false, negBleed, negBarMax);
				Assert::IsTrue(negBleed > scopeBleed + 0.5 || negBleed > 1.0,
					WideOf("Phase 7.2 negative control: automatic_crop=false did not increase dark-border bleed (" +
						std::to_string(negBleed) + " vs guarded " + std::to_string(scopeBleed) + ")").c_str());

				// Real dark-footage verification (tos_dark_2stops center-cropped bar-free vs letterboxed).
				std::vector<BYTE> darkRealScope = darkCenterCropped[0];
				ApplyLetterboxP010(darkRealScope, 1920, 1080, 140, 140);
				CapturedImage10 imgDarkRealRef, imgDarkRealScope;
				runOneFrame("Phase7.2-RealDarkRef", darkCenterCropped[0], kDebandGuardedSec, 1920, 1080, 1920, 1080, imgDarkRealRef);
				runOneFrame("Phase7.2-RealDarkScope", darkRealScope, kDebandGuardedSec, 1920, 1080, 1920, 1080, imgDarkRealScope);
				const double realEdgeDiff = std::fabs(
					MeasureMeanLuma10(imgDarkRealScope, { 300, 140, 1620, 204 }, false) -
					MeasureMeanLuma10(imgDarkRealRef, { 300, 140, 1620, 204 }, false));
				Assert::IsTrue(realEdgeDiff <= 2.0,
					WideOf("Phase 7.2 real dark footage border edge drifted by " + std::to_string(realEdgeDiff) + " codes").c_str());
			}

			// Assertion 3 (MUST-1): Direct RTX 3050 Ti pl_gpu Route4k bar-ringing probe (1920x1080 -> 3840x2160).
			std::vector<BYTE> brightScope = BuildUniformLumaFrameP010(1920, 1080, 850);
			ApplyLetterboxP010(brightScope, 1920, 1080, 140, 140);
			const CapturedImage10 r4kMasked = RunDirectRoute4kGpuProbe(brightScope, 1920, 1080, 3840, 2160,
				{ 0.0f, 140.0f, 1920.0f, 940.0f }, false);
			double barOv = 0.0, actUn = 0.0;
			MeasureBarOvershoot(r4kMasked, { 400, 274, 3440, 280 }, { 400, 280, 3440, 286 }, { 400, 400, 3440, 1760 },
				false, barOv, actUn);
			Assert::IsTrue(barOv <= 2.0,
				WideOf("Phase 7.3 Route4k masked bar overshoot=" + std::to_string(barOv) + " > 2.0 codes").c_str());
			Assert::IsTrue(actUn <= 3.0,
				WideOf("Phase 7.3 Route4k active edge undershoot=" + std::to_string(actUn) + " > 3.0 codes").c_str());

			// Negative control: unmasked crop={0,0,1920,1080} lets Lanczos-3 ring > 2 codes into bar!
			const CapturedImage10 r4kUnmasked = RunDirectRoute4kGpuProbe(brightScope, 1920, 1080, 3840, 2160,
				{ 0.0f, 0.0f, 1920.0f, 1080.0f }, false);
			double negOv = 0.0, negUn = 0.0;
			MeasureBarOvershoot(r4kUnmasked, { 400, 274, 3440, 280 }, { 400, 280, 3440, 286 }, { 400, 400, 3440, 1760 },
				false, negOv, negUn);
			Assert::IsTrue(negOv > 2.0 || negUn > 3.0,
				L"Phase 7.3 negative control: unmasked Lanczos-3 bar border must produce ringing > 2 codes");

			// Auto-promoted end-to-end IVideoRenderer Route4k bar-ringing assertion once EntranceSegment wires Route4k!
			if (EntranceSegment::Wired(EntranceSegment::Stage::Route4k))
			{
				CapturedImage10 e2eR4k;
				runOneFrame("Phase7.3-EndToEndRoute4k", brightScope,
					MakeProbeSec("upscale_route: always_4k\nupscale_sharp: lanczos3\nupscale_sharp_antiring: 0.5\n",
						"", "automatic_crop: true\n"),
					1920, 1080, 3840, 2160, e2eR4k);
				double e2eOv = 0.0, e2eUn = 0.0;
				MeasureBarOvershoot(e2eR4k, { 400, 274, 3440, 280 }, { 400, 280, 3440, 286 }, { 400, 400, 3440, 1760 },
					false, e2eOv, e2eUn);
				Assert::IsTrue(e2eOv <= 2.0 && e2eUn <= 3.0,
					WideOf("Phase 7.3 end-to-end Route4k ringing failed (ov=" + std::to_string(e2eOv) +
						", un=" + std::to_string(e2eUn) + ")").c_str());
			}

			// Assertion 4 (MUST-4 & DELTA-BLOCKER-2): LedMeasurementHook asymmetric highlight grain suppression (7d-Quad4K)
			// driven over real loopback barco_ascii transport so driving == true && applyGain == true!
			{
				LoopbackBarcoProjector barco;
				const std::string kBarcoExtra0 = LoopbackBarcoProjectorSection(0, 0, 0);
				const std::string kLedCompExtra = kBarcoExtra0 +
					"[led_drive.default]\nenabled: true\nmode: compensate\nled_highlight_grain_suppress: true\nled_floor: 100\n"
					"rate_min_down: 2000\nrate_max_down: 5000\nrate_min_up: 2000\nrate_max_up: 5000\nhighlight_release_ms: 0\n";
				const std::string kLedNoSuppressExtra = kBarcoExtra0 +
					"[led_drive.default]\nenabled: true\nmode: compensate\nled_highlight_grain_suppress: false\nled_floor: 100\n"
					"rate_min_down: 2000\nrate_max_down: 5000\nrate_min_up: 2000\nrate_max_up: 5000\nhighlight_release_ms: 0\n";
				const SoakProfileSections kLedCompSec = MakeProbeSec(
					"adaptive_downscale: on\nadaptive_grain_map: on\n", "", "automatic_crop: true\n",
					"", "", "", "", "", kLedCompExtra.c_str());
				const SoakProfileSections kLedNoSuppressNegSec = MakeProbeSec(
					"adaptive_downscale: on\nadaptive_grain_map: on\n", "", "automatic_crop: true\n",
					"", "", "", "", "", kLedNoSuppressExtra.c_str());

				const std::vector<BYTE> fullRefLed = BuildAsymmetricHighlightGrainP010(1920, 1080, 0x7D01ULL, 0, 0, 1920, 1080);
				const std::vector<BYTE> quadTlLed = BuildAsymmetricHighlightGrainP010(3840, 2160, 0x7D01ULL, 0, 0, 1920, 1080);
				const std::vector<BYTE> quadBrLed = BuildAsymmetricHighlightGrainP010(3840, 2160, 0x7D01ULL, 1920, 1080, 1920, 1080);
				// HIGH-4: 7e-AsymTrim (1920x1080 P210, asymmetric 80-px bottom bar -> active crop [0, 0, 1920, 1000])
				const std::vector<BYTE> asymTrimP210 = BuildAsymmetricHighlightGrainP210(1920, 1080, 0x7E01ULL, 0, 0, 1920, 1000);

				CapturedImage10 tmpImg;
				barco.ClearRecordedCommands();
				const SoakLegResult ledSym = runOneFrame("Phase7d-SymLed", fullRefLed, kLedCompSec, 1920, 1080, 1280, 720, tmpImg);
				Assert::IsTrue(barco.LpwCommandCount() > 0, L"Phase 7d-SymLed: loopback Barco received 0 LPW1 commands");
				const SoakLegResult ledTl = runOneFrame("Phase7d-QuadTL", quadTlLed, kLedCompSec, 3840, 2160, 1280, 720, tmpImg);
				const SoakLegResult ledBr = runOneFrame("Phase7d-QuadBR", quadBrLed, kLedCompSec, 3840, 2160, 1280, 720, tmpImg);
				const SoakLegResult ledNeg = runOneFrame("Phase7d-NegNoSuppress", fullRefLed, kLedNoSuppressNegSec, 1920, 1080, 1280, 720, tmpImg);
				SoakLegResult ledAsym;
				{
					SoakLegOptions optAsym;
					optAsym.name = "Phase7e-AsymTrimP210Led";
					optAsym.useSections = true;
					optAsym.sections = kLedCompSec;
					optAsym.width = 1920; optAsym.height = 1080;
					optAsym.windowWidth = 1280; optAsym.windowHeight = 720;
					optAsym.encoding = VideoFrameEncoding::P210;
					optAsym.totalFrames = 20; optAsym.warmupFrames = 6;
					optAsym.captureAtFrames = { 16 };
					ledAsym = RunSoakLeg(optAsym, { asymTrimP210 }, env.nvMon, env.cfgPath);
					AssertLegHealthy(optAsym.name, ledAsym, 1u);
					Assert::IsTrue(VerifyCaptureJson(ledAsym.captureJsons[0], 1280, 720).valid);
				}

				double gSym = 1.0, gTl = 1.0, gBr = 1.0, gAsym = 1.0, gNegLed = 1.0;
				bool onSym = false, onTl = false, onBr = false, onAsym = false, onNeg = false;
				Assert::IsTrue(ParseLedDrivePictureGain(ledSym.ledStatus, gSym, onSym) && onSym,
					WideOf("Phase 7d: LED picture gain not active: " + ledSym.ledStatus).c_str());
				Assert::IsTrue(ParseLedDrivePictureGain(ledTl.ledStatus, gTl, onTl) && onTl);
				Assert::IsTrue(ParseLedDrivePictureGain(ledBr.ledStatus, gBr, onBr) && onBr);
				Assert::IsTrue(ParseLedDrivePictureGain(ledAsym.ledStatus, gAsym, onAsym) && onAsym,
					WideOf("Phase 7e-AsymTrim: LED picture gain not active: " + ledAsym.ledStatus).c_str());
				Assert::IsTrue(ParseLedDrivePictureGain(ledNeg.ledStatus, gNegLed, onNeg));
				Assert::IsTrue(gSym > 1.30, WideOf("Phase 7d: expected LED gain > 1.30, got " + std::to_string(gSym)).c_str());
				Assert::IsTrue(std::fabs(gTl - gSym) <= 0.02 * gSym && std::fabs(gBr - gSym) <= 0.02 * gSym,
					WideOf("Phase 7d: asymmetric 4K quad gain drifted > 2% (sym=" + std::to_string(gSym) +
						", tl=" + std::to_string(gTl) + ", br=" + std::to_string(gBr) + ")").c_str());
				Assert::IsTrue(std::fabs(gAsym - gSym) <= 0.02 * gSym,
					WideOf("Phase 7e-AsymTrim: vertical 80-px trim gain drifted > 2% (sym=" + std::to_string(gSym) +
						", asym=" + std::to_string(gAsym) + ")").c_str());
				// HIGH-4 tightened negative control: disabling highlight grain suppress yields G <= 1.15 and >= 0.20 lower!
				Assert::IsTrue(gNegLed <= 1.15 && (gSym - gNegLed) >= 0.20,
					WideOf("Phase 7d negative control: led_highlight_grain_suppress=false gain=" + std::to_string(gNegLed) +
						" vs sym=" + std::to_string(gSym)).c_str());
			}

			// Assertion 5: Base [vprenderer] blank_left: 48, blank_bottom: 24 (Host HIGH-2, valid in base per schema).
			SoakProfileSections kBaseBlankSec = MakeProbeSec("");
			kBaseBlankSec.base += "blank_left: 48\nblank_bottom: 24\n";
			CapturedImage10 imgBlank;
			runOneFrame("Phase7e-BaseBlank", dinnerBarFree[0], kBaseBlankSec, 1920, 1080, 1920, 1080, imgBlank);
			Assert::AreEqual(0, MeasureMaxRgbCode10(imgBlank, { 0, 0, 48, 1080 }),
				L"Phase 7e: base [vprenderer] blank_left=48 was not applied");
			Assert::AreEqual(0, MeasureMaxRgbCode10(imgBlank, { 0, 1056, 1920, 1080 }),
				L"Phase 7e: base [vprenderer] blank_bottom=24 was not applied");

			// Assertion 6 (BLIND-SPOT-5): Anamorphic 1.3333x box FWHM aspect accuracy <= 2% + NLS DitherNeed decline.
			const std::vector<BYTE> boxFrame = BuildAnamorphicBoxP010(1920, 1080, 120, 120, 140, 140);
			CapturedImage10 imgAna, imgAnaNeg;
			runOneFrame("Phase7.6-Anamorphic", boxFrame,
				MakeProbeSec("", "", "anamorphic_scale: 1.3333\n"),
				1920, 1080, 1920, 1080, imgAna);
			runOneFrame("Phase7.6-AnamorphicNeg1x", boxFrame,
				MakeProbeSec("", "", "anamorphic_scale: 1.0\n"),
				1920, 1080, 1920, 1080, imgAnaNeg);
			const BoxFwhmResult fwhmAna = MeasureBoxFwhmAspect(imgAna, { 640, 240, 1280, 840 }, false);
			const BoxFwhmResult fwhmNeg = MeasureBoxFwhmAspect(imgAnaNeg, { 640, 240, 1280, 840 }, false);
			Assert::IsTrue(fwhmAna.valid && fwhmNeg.valid, L"Phase 7.6: anamorphic FWHM measurement invalid");
			Assert::IsTrue(std::fabs((fwhmAna.heightOverWidth / 1.3333333) - 1.0) <= 0.02,
				WideOf("Phase 7.6: anamorphic 1.3333x FWHM aspect error > 2% (got " + std::to_string(fwhmAna.heightOverWidth) + ")").c_str());
			Assert::IsTrue(std::fabs(fwhmNeg.heightOverWidth - 1.0) <= 0.02,
				L"Phase 7.6 negative control: anamorphic_scale=1.0 must preserve 1.00 aspect ratio");
			{
				// MEDIUM-4 (GEM-224): Exercise NLS.glsl + dither_need: auto end-to-end through IVideoRenderer
				// AND verify DitherNeedSeam::Stage framesNlsDeclined counter visibly reports the decline!
				CapturedImage10 imgNls;
				const SoakProfileSections kNlsDitherSec = MakeProbeSec(
					"temporal_dither: sigma_delta\n", "", "automatic_crop: true\n", "", "", "",
					"dither_need: auto\n", "",
					"[shader.nls.standard]\nwhen: $source_rate > 0\nshader_type: nls\nglsl_file: NLS.glsl\n");
				const SoakLegResult legNls = runOneFrame("Phase7.6-NlsDitherNeedDecline", boxFrame, kNlsDitherSec,
					1920, 1080, 1920, 1080, imgNls);
				// M6: Require BOTH exact FallbackCatalog dither_need decline text AND log line (not a generic substring).
				const bool nlsFallbackExact =
					legNls.fallbacksStatus.find("dither need") != std::string::npos &&
					legNls.fallbacksStatus.find("non-linear stretch active") != std::string::npos;
				const bool nlsLogExact =
					LogContains(legNls.log, "dither need: unavailable (") &&
					LogContains(legNls.log, "non-linear stretch active");
				Assert::IsTrue(nlsFallbackExact && nlsLogExact,
					WideOf("Phase 7.6 (M6): NLS + dither_need: auto did not emit exact dither_need non-linear stretch decline "
						"(fallbacks=" + legNls.fallbacksStatus + ", logMatch=" + std::to_string(nlsLogExact) + ")").c_str());

				DitherNeedSeam::Stage dnStage;
				DitherNeedSeam::Feed feed;
				feed.nlsActive = true;
				feed.domainSupported = true;
				feed.gpuGrainValid = true;
				feed.gpuEvidenceValid = true;
				const RegionEvidence::Grid grid = RegionEvidence::MakeGrid(1920, 1080, 16);
				const DitherNeedSeam::Outcome outNls = dnStage.Evaluate(true, false, feed, grid);
				Assert::IsFalse(outNls.extraAllowed, L"Phase 7.6: NLS active must decline unwarped dither_need block map");
				Assert::IsTrue(dnStage.Count().framesNlsDeclined > 0,
					L"Phase 7.6: GEM-224 framesNlsDeclined counter must increment visibly under NLS");
			}

			// Assertion 7 (BLIND-SPOT-8): Mid-movie warm IMAX crop shift (2.39:1 -> 1.78:1) + first burned subtitle hitch check.
			{
				std::vector<BYTE> imaxScope = darkCenterCropped[0];
				ApplyLetterboxP010(imaxScope, 1920, 1080, 140, 140);
				std::vector<BYTE> imaxFullWithSub = darkCenterCropped[1 % darkCenterCropped.size()];
				BurnSubtitleBoxP010(imaxFullWithSub, 1920, 1080, 950, 90, 560, 800);

				SoakLegOptions opt7;
				opt7.name = "Phase7.7-WarmImaxAndSubtitleHitch";
				opt7.useSections = true;
				opt7.sections = MakeProbeSec("deband_vp: on\n", "", "automatic_crop: true\n");
				opt7.width = 1920; opt7.height = 1080;
				opt7.windowWidth = 1920; opt7.windowHeight = 1080;
				opt7.encoding = VideoFrameEncoding::P010;
				opt7.rateNum = 60000; opt7.rateDen = 1001;
				opt7.framePeriodMs = 17;
				opt7.warmupFrames = 15;
				opt7.totalFrames = 35;
				opt7.subtitleRelocation = true;
				opt7.captureAtFrames = { 30 };
				opt7.onFrame = [&](int f, SoakRendererHandle&, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
					const std::vector<BYTE>& src = (f < 18) ? imaxScope : imaxFullWithSub;
					std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
					return FrameAction{};
				};
				const SoakLegResult leg7 = RunSoakLeg(opt7, {}, env.nvMon, env.cfgPath);
				AssertLegHealthy(opt7.name, leg7, 1u);
				Assert::AreEqual(0, leg7.postWarmupShaderCompiles,
					L"Phase 7.7: mid-movie IMAX crop shift / first subtitle triggered post-warmup shader compile");
				const TimingStats cpuTs = ComputeTimingStats(leg7.cpuRenderMs);
				Assert::IsTrue(cpuTs.maxMs <= 33.4,
					WideOf("Phase 7.7: first-event transition hitched (max cpuRenderMs=" + std::to_string(cpuTs.maxMs) + " ms > 33.4 ms)").c_str());
				Assert::AreEqual(uint64_t{ 0 }, leg7.droppedFrames, L"Phase 7.7: first-event transition dropped frames");
			}
		}

		// =========================================================================
		// PHASE 8 — HDR / PQ / HLG / DV / SDR / Extended-Range Luminance, C0 Continuity & LED Cut
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Phase08_HdrPqHlgDvSdrExtendedRangeLuminanceAndC0Continuity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Phase08_HdrPqHlgDvSdrExtendedRangeLuminanceAndC0Continuity)
		{
			const char* const kTestName = "Phase08_HdrPqHlgDvSdrExtendedRangeLuminanceAndC0Continuity";
			FootageSessionEnv env;
			if (!env.Initialize(kTestName, "vp-soak-p8"))
				return;

			RealClip::Clip cosmosHdr;
			if (!MakeDirectClip(env.manifest.root, "cosmos_laundromat_src\\CosmosLaundromat_2k24p_HDR_P3PQ.mp4",
				2048, 858, 24000, 1001, kTestName, cosmosHdr))
				return;
			std::string decErr;
			std::vector<std::vector<BYTE>> cosmosPqFrames;
			Assert::IsTrue(DecodeClipFramesEx(env.manifest, cosmosHdr, 1920, 1080, VideoFrameEncoding::P010, 4, false, cosmosPqFrames, decErr),
				WideOf("Phase 8: CosmosLaundromat PQ decode failed: " + decErr).c_str());

			// 8a-RealCosmosPq (MEDIUM-5): Exercise decoded CosmosLaundromat real HDR10 PQ footage
			// across CAM16 appearance strength {0.0, 0.9} and screen_white_nits {48, 203}.
			{
				auto runCosmosPq = [&](const std::string& tag, double swNits, double strength, CapturedImage10& outImg) -> SoakLegResult {
					std::ostringstream in;
					in << "appearance: " << (strength > 0.0 ? "on" : "off") << "\n"
					   << "appearance_room: living_lit\n"
					   << "appearance_strength: " << std::fixed << std::setprecision(2) << strength << "\n"
					   << "appearance_screen_white_nits: " << static_cast<int>(swNits) << "\n";
					SoakLegOptions opt;
					opt.name = tag;
					opt.useSections = true;
					opt.sections = MakeProbeSec(in.str().c_str());
					opt.width = 1920; opt.height = 1080;
					opt.windowWidth = 1920; opt.windowHeight = 1080;
					opt.encoding = VideoFrameEncoding::P010;
					opt.eotf = EOTF::PQ;
					opt.colorspace = ColorSpace::BT_2020;
					opt.totalFrames = 14; opt.warmupFrames = 4;
					opt.captureAtFrames = { 10 };
					opt.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
						const std::vector<BYTE>& src = cosmosPqFrames[0];
						std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
						VpvCalls::SetAmbientLux(h.extension, 85.0, true, static_cast<double>(f) * 0.04);
						return FrameAction{};
					};
					const SoakLegResult leg = RunSoakLeg(opt, { cosmosPqFrames[0] }, env.nvMon, env.cfgPath);
					AssertLegHealthy(tag, leg, 1u);
					Assert::IsTrue(VerifyCaptureJson(leg.captureJsons[0], 1920, 1080, &outImg).valid,
						WideOf(tag + ": invalid Cosmos PQ capture").c_str());
					return leg;
				};
				CapturedImage10 cosOff, cos48, cos203;
				runCosmosPq("Phase8a-CosmosPqOff", 48.0, 0.0, cosOff);
				runCosmosPq("Phase8a-CosmosPq48", 48.0, 0.9, cos48);
				runCosmosPq("Phase8a-CosmosPq203", 203.0, 0.9, cos203);
				const RectInt activeRoi{ 120, 180, 1800, 900 };
				const DiffMetrics cosShift = MeasureMaxAbsAndMeanDiff(cos48, cosOff, activeRoi);
				Assert::IsTrue(cosShift.meanAbsDelta >= 2.0,
					WideOf("Phase 8a-CosmosPq negative control: appearance=0.9 shifted real PQ clip by only " +
						std::to_string(cosShift.meanAbsDelta) + " codes").c_str());
				const double cosMean48 = MeasureMeanLuma10(cos48, activeRoi, true);
				const double cosMean203 = MeasureMeanLuma10(cos203, activeRoi, true);
				Assert::IsTrue(cosMean48 > 10.0 && cosMean203 > 10.0,
					L"Phase 8a-CosmosPq: real HDR10 PQ luminance collapsed under CAM16");
			}

			// 8a-DirectPqTarget (MUST-2): Unconditionally test apx_pq == 1 on RTX 3050 Ti across screenWhiteNits {48, 100, 203}.
			{
				const std::vector<double> nitTargets = { 10.0, 50.0, 100.0, 203.0, 400.0, 700.0, 1000.0 };
				std::vector<double> pqIn;
				for (double n : nitTargets) pqIn.push_back(NitsToPq10Bit(n));

				for (double sw : { 48.0, 100.0, 203.0 })
				{
					const std::vector<double> pqOut = RunDirectPqAppearanceGpuProbe(sw, RoomLight::Room::LivingLit, 1.0, pqIn);
					const double nits203 = Pq10BitToNits(pqOut[3]);
					const double nits1000 = Pq10BitToNits(pqOut[6]);
					Assert::IsTrue(nits1000 >= 800.0 && nits1000 <= 1050.0,
						WideOf("Phase 8a-DirectPqTarget: 1000-nit patch collapsed to " + std::to_string(nits1000) +
							" nits at screen_white=" + std::to_string(sw)).c_str());
					Assert::IsTrue(nits203 >= 160.0 && nits203 <= 250.0,
						WideOf("Phase 8a-DirectPqTarget: 203-nit diffuse white drifted to " + std::to_string(nits203) +
							" nits at screen_white=" + std::to_string(sw)).c_str());
				}

				// Full 1024-code PQ C0 secant continuity directly on PL_COLOR_TRC_PQ target!
				std::vector<double> fullPqRamp(1024);
				for (int c = 0; c < 1024; ++c) fullPqRamp[static_cast<size_t>(c)] = static_cast<double>(c);
				const std::vector<double> pqRampOut = RunDirectPqAppearanceGpuProbe(48.0, RoomLight::Room::LivingLit, 1.0, fullPqRamp);
				std::array<double, 1024> arr{};
				for (int c = 0; c < 1024; ++c) arr[static_cast<size_t>(c)] = pqRampOut[static_cast<size_t>(c)];
				const C0ContinuityResult c0Pq = CheckC0TileGridSecantContinuity(arr, 1, 1021);
				Assert::IsTrue(c0Pq.passed,
					WideOf("Phase 8a-DirectPqTarget: PQ C0 cliff at c=" + std::to_string(c0Pq.worstCode) +
						" jump=" + std::to_string(c0Pq.worstJump) + " > " + std::to_string(c0Pq.worstSecantLimit)).c_str());
			}

			// 8a-LiveSwapchain + DV R210 (MUST-2 & MUST-7) + calibration_lut_stage live fingerprint (HIGH-1) + MapSwitch (Host LOW-1)
			{
				DvTunnelSpec dvSpec;
				dvSpec.encoding = VideoFrameEncoding::R210;
				dvSpec.pqGreyscalePatches = true;
				dvSpec.includeL5 = true;
				dvSpec.includeL8 = true;
				const std::vector<BYTE> dvFrame = BuildDvTunnelFrame(dvSpec);

				auto runDvLive = [&](const std::string& tag, double swNits, double strength, CapturedImage10& outImg, std::string& outTransfer) {
					std::ostringstream in;
					in << "dv_tone_mapping: dolby_style\ndv_trims: on\n"
					   << "appearance: " << (strength > 0.0 ? "on" : "off") << "\n"
					   << "appearance_room: living_lit\n"
					   << "appearance_strength: " << std::fixed << std::setprecision(2) << strength << "\n"
					   << "appearance_screen_white_nits: " << static_cast<int>(swNits) << "\n";
					SoakLegOptions opt;
					opt.name = tag;
					opt.useSections = true;
					opt.sections = MakeProbeSec(in.str().c_str());
					opt.capturePath = "standard";
					opt.width = 1920; opt.height = 1080;
					opt.windowWidth = 1920; opt.windowHeight = 1080;
					opt.encoding = VideoFrameEncoding::R210;
					opt.dolbyVisionTunnel = true;
					opt.totalFrames = 18; opt.warmupFrames = 5;
					opt.captureAtFrames = { 14 };
					opt.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
						std::memcpy(slotBuf.data(), dvFrame.data(), (std::min)(dvFrame.size(), slotBuf.size()));
						VpvCalls::SetAmbientLux(h.extension, 85.0, true, static_cast<double>(f) * 0.04);
						return FrameAction{};
					};
					const SoakLegResult leg = RunSoakLeg(opt, { dvFrame }, env.nvMon, env.cfgPath);
					AssertLegHealthy(tag, leg, 1u);
					const CaptureVerification cv = VerifyCaptureJson(leg.captureJsons[0], 1920, 1080, &outImg);
					Assert::IsTrue(cv.valid, WideOf(tag + ": invalid capture").c_str());
					outTransfer = cv.actualPixelTransfer;
				};

				CapturedImage10 dvOff, dv48, dv203;
				std::string trOff, tr48, tr203;
				runDvLive("Phase8a-DvOff", 48.0, 0.0, dvOff, trOff);
				runDvLive("Phase8a-Dv48", 48.0, 0.9, dv48, tr48);
				runDvLive("Phase8a-Dv203", 203.0, 0.9, dv203, tr203);

				const RectInt midPatch{ 840, 200, 1080, 880 }; // 203-nit column
				const RectInt peakPatch{ 1660, 200, 1860, 880 }; // 1000-nit column
				const double midOff = MeasureMeanLuma10(dvOff, midPatch, true);
				const double mid48 = MeasureMeanLuma10(dv48, midPatch, true);
				const double peak48 = MeasureMeanLuma10(dv48, peakPatch, true);
				const double mid203 = MeasureMeanLuma10(dv203, midPatch, true);
				const double peak203 = MeasureMeanLuma10(dv203, peakPatch, true);
				// In-test negative control: appearance strength=0.9 in living_lit must shift midtones >= 4 codes vs off!
				Assert::IsTrue(std::fabs(mid48 - midOff) >= 4.0,
					WideOf("Phase 8a negative control: appearance=0.9 shifted midtone by only " +
						std::to_string(std::fabs(mid48 - midOff)) + " codes (< 4)").c_str());
				// Diffuse-to-highlight ratio invariant within <= 20% across screen_white 48 vs 203 nits.
				const bool isPq = (UpperOf(tr48).find("PQ") != std::string::npos);
				auto toLin = [&](double c) { return isPq ? Pq10BitToNits(c) : Gamma10BitToLinear(c, 2.4); };
				const double ratio48 = toLin(mid48) / (std::max)(1e-6, toLin(peak48));
				const double ratio203 = toLin(mid203) / (std::max)(1e-6, toLin(peak203));
				Assert::IsTrue(std::fabs(ratio48 - ratio203) <= 0.20 * (std::max)(ratio48, ratio203),
					L"Phase 8a-LiveSwapchain: diffuse-to-highlight ratio collapsed > 20% across screen_white_nits");

				// HIGH-1, DELTA-BLOCKER-1 & H3: Real synthetic non-identity .cube 3D LUT in [vprenderer.color.soak]
				// (ownsCalibration == true!) + ISOLATED live calibration_lut_stage auto -> libplacebo toggle via
				// ApplyApplicationState (contrast_recovery: 0.0 IDENTICAL in both configs — zero confound!) +
				// DV -> HDR10 MapSwitch asserting contrast_recovery=0.0 survives cleanly!
				const std::string cubeLutPath = env.shotsFolder->Path() + "\\p8a-soak-cal.cube";
				{
					std::ofstream fc(cubeLutPath, std::ios::trunc);
					fc << BuildSyntheticNonIdentityCubeLutText(17);
				}
				const std::string calColorBlock =
					"calibration_lut_enabled: true\n"
					"calibration_lut_bt709: " + cubeLutPath + "\n"
					"calibration_lut_p3_d65: " + cubeLutPath + "\n"
					"calibration_lut_bt2020: " + cubeLutPath + "\n";
				const SoakProfileSections lutAutoSec = MakeProbeSec(
					"dv_tone_mapping: dolby_style\ndv_trims: on\nappearance: off\ncontrast_recovery: 0.0\n",
					"", "", calColorBlock.c_str(), "", "", "calibration_lut_stage: auto\n");
				const SoakProfileSections lutLpSec = MakeProbeSec(
					"dv_tone_mapping: dolby_style\ndv_trims: on\nappearance: off\ncontrast_recovery: 0.0\n",
					"", "", calColorBlock.c_str(), "", "", "calibration_lut_stage: libplacebo\n");
				const std::string lutAutoCfg = env.shotsFolder->Path() + "\\p8a-lut-auto.cfg";
				const std::string lutLpCfg = env.shotsFolder->Path() + "\\p8a-lut-lp.cfg";
				{
					std::ofstream fA(lutAutoCfg, std::ios::trunc);
					fA << lutAutoSec.Build("standard", true);
					std::ofstream fL(lutLpCfg, std::ios::trunc);
					fL << lutLpSec.Build("standard", true);
				}
				const std::vector<BYTE> hdr10PqRef = BuildPqGreyscalePatchFrameP010(1920, 1080, { 10, 50, 100, 203, 400, 700, 1000 });
				bool lutToggleRestart = true;
				bool lutToggleLive = false;
				SoakLegOptions optLut;
				optLut.name = "Phase8a-LiveCalLutStageAndMapSwitch";
				optLut.plainConfig = true;
				optLut.configText = ReadFileText(lutAutoCfg);
				optLut.width = 1920; optLut.height = 1080;
				optLut.windowWidth = 1920; optLut.windowHeight = 1080;
				optLut.encoding = VideoFrameEncoding::R210;
				optLut.dolbyVisionTunnel = true;
				optLut.totalFrames = 32; optLut.warmupFrames = 4;
				optLut.captureAtFrames = { 8, 18, 28 };
				optLut.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr& st, std::vector<BYTE>& slotBuf) -> FrameAction {
					if (f == 12)
					{
						ApplyConfigLiveOrAssert(*h.renderer, lutLpCfg, lutToggleRestart, lutToggleLive,
							"Phase8a calibration_lut_stage auto->libplacebo");
					}
					if (f == 22)
					{
						// Host LOW-1: MapSwitch DV tunnel -> HDR10 PQ P010 with contrast_recovery=0.0!
						st = MakeVideoState(1920, 1080, VideoFrameEncoding::P010, 24000, 1001,
							EOTF::PQ, ColorSpace::BT_2020, 1000.0, 250.0, false);
						Assert::IsTrue(h.renderer->OnVideoState(st),
							L"Phase8a MapSwitch DV->HDR10 OnVideoState failed");
					}
					const std::vector<BYTE>& src = (f < 22) ? dvFrame : hdr10PqRef;
					if (slotBuf.size() < src.size())
						slotBuf.resize(src.size(), 0);
					std::memcpy(slotBuf.data(), src.data(), src.size());
					return FrameAction{};
				};
				const SoakLegResult legLut = RunSoakLeg(optLut, {}, env.nvMon, env.cfgPath);
				AssertLegHealthy(optLut.name, legLut, 3u);
				Assert::IsFalse(lutToggleRestart,
					L"Phase8a HIGH-1: live calibration_lut_stage auto->libplacebo unexpectedly requested restart");
				Assert::IsTrue(lutToggleLive || legLut.exactTokens.compatibleLiveUpdates > 0,
					L"Phase8a HIGH-1: live calibration_lut_stage update did not queue a compatible live update");
				// H3: Assert BOTH stage-relocation log fingerprints AND chromatic non-identity .cube signature!
				Assert::IsTrue(LogContains(legLut.log, "calibration_lut_stage vp"),
					L"Phase8a H3: auto stage with dv_trims=on did not log VP calibration LUT stage");
				Assert::IsTrue(LogContains(legLut.log, "calibration_lut_stage libplacebo"),
					L"Phase8a H3: live toggle to libplacebo stage did not log libplacebo calibration LUT stage");
				CapturedImage10 imgLutBefore, imgLutAfter, imgPostSwitchHdr10;
				const CaptureVerification cvLutBefore = VerifyCaptureJson(legLut.captureJsons[0], 1920, 1080, &imgLutBefore);
				const CaptureVerification cvLutAfter = VerifyCaptureJson(legLut.captureJsons[1], 1920, 1080, &imgLutAfter);
				const CaptureVerification cvPostSwitch = VerifyCaptureJson(legLut.captureJsons[2], 1920, 1080, &imgPostSwitchHdr10);
				Assert::IsTrue(cvLutBefore.valid && cvLutAfter.valid && cvPostSwitch.valid);
				Assert::AreNotEqual(cvLutBefore.sha256, cvLutAfter.sha256,
					L"Phase8a H3: isolated calibration_lut_stage auto->libplacebo toggle produced identical pixels (silent bypass!)");
				auto meanChannel10 = [](const CapturedImage10& im, const RectInt& r, int ch) -> double {
					double sum = 0.0;
					int n = 0;
					for (int y = r.y0; y < r.y1; ++y)
						for (int x = r.x0; x < r.x1; ++x)
						{
							sum += static_cast<double>(im.At(x, y, ch));
							++n;
						}
					return n > 0 ? sum / static_cast<double>(n) : 0.0;
				};
				// Non-identity .cube applies R^0.86 vs B^1.12 -> warm chromatic shift (meanR > meanB + 10) vs neutral dvOff!
				const double offRB = std::fabs(meanChannel10(dvOff, midPatch, 0) - meanChannel10(dvOff, midPatch, 2));
				const double vpRB = meanChannel10(imgLutBefore, midPatch, 0) - meanChannel10(imgLutBefore, midPatch, 2);
				const double lpRB = meanChannel10(imgLutAfter, midPatch, 0) - meanChannel10(imgLutAfter, midPatch, 2);
				Assert::IsTrue(offRB <= 3.0,
					WideOf("Phase8a H3 negative control: neutral dvOff patch had |R-B|=" + std::to_string(offRB) + " > 3.0").c_str());
				Assert::IsTrue(vpRB > 10.0 && lpRB > 10.0,
					WideOf("Phase8a H3: non-identity .cube chromatic shift missing (vp R-B=" + std::to_string(vpRB) +
						", libplacebo R-B=" + std::to_string(lpRB) + ")").c_str());

				// Verify post-MapSwitch HDR10 matches clean contrast_recovery=0.0 ref (Host LOW-1)!
				SoakLegOptions optHdrRef;
				optHdrRef.name = "Phase8a-CleanHdr10Cr0Ref";
				optHdrRef.plainConfig = true;
				optHdrRef.configText = ReadFileText(lutLpCfg);
				optHdrRef.width = 1920; optHdrRef.height = 1080;
				optHdrRef.windowWidth = 1920; optHdrRef.windowHeight = 1080;
				optHdrRef.encoding = VideoFrameEncoding::P010;
				optHdrRef.eotf = EOTF::PQ;
				optHdrRef.colorspace = ColorSpace::BT_2020;
				optHdrRef.totalFrames = 14; optHdrRef.warmupFrames = 4;
				optHdrRef.captureAtFrames = { 10 };
				const SoakLegResult legHdrRef = RunSoakLeg(optHdrRef, { hdr10PqRef }, env.nvMon, env.cfgPath);
				AssertLegHealthy(optHdrRef.name, legHdrRef, 1u);
				CapturedImage10 imgCleanHdr0;
				Assert::IsTrue(VerifyCaptureJson(legHdrRef.captureJsons[0], 1920, 1080, &imgCleanHdr0).valid);
				const DiffMetrics switchDiff = MeasureMaxAbsAndMeanDiff(imgPostSwitchHdr10, imgCleanHdr0, { 120, 120, 1800, 960 });
				Assert::IsTrue(switchDiff.maxAbsCode <= 1.0,
					WideOf("Phase8a MapSwitch DV->HDR10 drifted from clean contrast_recovery=0.0 ref by " +
						std::to_string(switchDiff.maxAbsCode) + " codes").c_str());
			}

			// 8b (SHOULD-1, MUST-4, DELTA-BLOCKER-2, DELTA-HIGH-3): 2D 256x256 8x8 tile-grid C0 continuity sweep
			// across neutral + saturated R/G/B + loopback Barco LED G>1 and G<1 + Config #4 DV trims.glsl +
			// sdr_knee_start=0.99 schema upper bound + isolated 1x1 magenta R12L BTB clamp guard!
			{
				const std::vector<BYTE> tileP010 = BuildExtendedRangeTileGrid256x256(1920, 1080, 0, false, 64, 64);

				auto runTileCheck = [&](const std::string& tag, const SoakProfileSections& sec, int winW, int winH, CapturedImage10& outImg,
					EOTF eotf = EOTF::SDR, ColorSpace cs = ColorSpace::REC_709,
					const std::vector<BYTE>* customFrame = nullptr, int channelCheck = 0,
					SoakLegResult* outLeg = nullptr) {
					SoakLegOptions opt;
					opt.name = tag;
					opt.useSections = true;
					opt.sections = sec;
					opt.width = 1920; opt.height = 1080;
					opt.windowWidth = winW; opt.windowHeight = winH;
					opt.encoding = VideoFrameEncoding::P010;
					opt.eotf = eotf;
					opt.colorspace = cs;
					opt.totalFrames = 20; opt.warmupFrames = 6;
					opt.captureAtFrames = { 16 };
					const std::vector<BYTE>& src = customFrame ? *customFrame : tileP010;
					const SoakLegResult leg = RunSoakLeg(opt, { src }, env.nvMon, env.cfgPath);
					AssertLegHealthy(tag, leg, 1u);
					if (outLeg)
						*outLeg = leg;
					const CaptureVerification cv = VerifyCaptureJson(leg.captureJsons[0], winW, winH, &outImg);
					Assert::IsTrue(cv.valid, WideOf(tag + ": invalid tile capture").c_str());
					const TileGridSamples s = SampleTileGrid256x256(outImg, 64, 64, cs == ColorSpace::BT_2020);
					const std::array<double, 1024>& series =
						(channelCheck == 1) ? s.meanR :
						(channelCheck == 2) ? s.meanG :
						(channelCheck == 3) ? s.meanB : s.meanY;
					const C0ContinuityResult c0 = CheckC0TileGridSecantContinuity(series, 64, 1021);
					Assert::IsTrue(c0.passed,
						WideOf(tag + ": C0 discontinuity at c=" + std::to_string(c0.worstCode) +
							" jump=" + std::to_string(c0.worstJump) + " > " + std::to_string(c0.worstSecantLimit)).c_str());
					return s;
				};

				CapturedImage10 imgCam, imgLedHi, imgLedLo, imgSdrKnee, imgSdrKnee099, imgDmPre, imgExtOff;
				runTileCheck("Phase8b-Cam16Sdr",
					MakeProbeSec("preserve_extended_range: on\nextended_range_more_cases: on\nfbo_float32: on\n"
						"appearance: on\nappearance_room: living_lit\nappearance_strength: 1.0\n"),
					1920, 1080, imgCam);

				// DELTA-BLOCKER-2: Drive real loopback barco_ascii transport so driving == true && applyGain == true
				// for BOTH G > 1.25 (dimmed LED) AND G < 1.0 (CNTR-first > LED gain during bright transition)!
				{
					LoopbackBarcoProjector barco;
					const std::string ledHiExtra = LoopbackBarcoProjectorSection(0, 0, 0) +
						"[led_drive.default]\nenabled: true\nmode: compensate\nled_floor: 150\nhighlight_percentile: 90.0\n"
						"rate_min_down: 2000\nrate_max_down: 5000\nrate_min_up: 2000\nrate_max_up: 5000\nhighlight_release_ms: 0\n";
					SoakLegResult legHi;
					runTileCheck("Phase8b-LedGainGt1",
						MakeProbeSec("preserve_extended_range: on\nextended_range_more_cases: on\nfbo_float32: on\n",
							"", "", "", "", "", "", "", ledHiExtra.c_str()),
						1920, 1080, imgLedHi, EOTF::SDR, ColorSpace::REC_709, nullptr, 0, &legHi);
					double gHi = 1.0;
					bool onHi = false;
					Assert::IsTrue(ParseLedDrivePictureGain(legHi.ledStatus, gHi, onHi) && onHi && gHi > 1.25,
						WideOf("Phase8b-LedGainGt1: expected active LED gain > 1.25, got " + legHi.ledStatus).c_str());
					Assert::IsTrue(barco.LpwCommandCount() > 0, L"Phase8b-LedGainGt1: loopback Barco received 0 LPW1 commands");

					// SEAL2-BLOCKER-2 (G < 1.0 leg): prime dark for 24 frames @ 25 ms (600 ms >> cntr_latency_ms=200)
					// with cntr_assist=true, software_first=false, dmd_clip_cntr=74, cntr_pair_predict=false,
					// shaped_recovery=false so LED dims to 150 (ledGain=1.70) AND CNTR=64 lands (cntrLight=1.722).
					// At f=24, cut to brightSurroundTile with led_latency_ms=0 & cntr_latency_ms=200 (1-frame queue):
					// LED jumps immediately to 255 (ledGain=1.0) while CNTR holds 64 for 200 ms -> gain = 1.0/1.722 = 0.581 < 1.0!
					barco.ClearRecordedCommands();
					const std::vector<BYTE> darkPrime = BuildUniformLumaFrameP010(1920, 1080, 96);
					std::vector<BYTE> brightSurroundTile = tileP010;
					for (int y = 0; y < 1080; ++y)
					{
						for (int x = 0; x < 1920; ++x)
						{
							const bool inTileGrid = (x >= 56 && x < 328 && y >= 56 && y < 328);
							if (!inTileGrid)
								SetP010Y(brightSurroundTile, 1920, x, y, 850);
						}
					}
					const std::string ledLoExtra = LoopbackBarcoProjectorSection(0, 0, 200) +
						"dmd_clip_cntr: 74\n"
						"[led_drive.default]\nenabled: true\nmode: compensate\nsoftware_first: false\n"
						"cntr_assist: true\ncntr_assist_max: 74\ncntr_pair_predict: false\nshaped_recovery: false\n"
						"led_floor: 150\nhighlight_percentile: 90.0\n"
						"rate_min_down: 2000\nrate_max_down: 5000\nrate_min_up: 2000\nrate_max_up: 5000\nhighlight_release_ms: 0\n";
					SoakLegOptions optLo;
					optLo.name = "Phase8b-LedGainLt1";
					optLo.useSections = true;
					optLo.sections = MakeProbeSec("preserve_extended_range: on\nextended_range_more_cases: on\nfbo_float32: on\n",
						"", "", "", "", "", "", "", ledLoExtra.c_str());
					optLo.width = 1920; optLo.height = 1080;
					optLo.windowWidth = 1920; optLo.windowHeight = 1080;
					optLo.encoding = VideoFrameEncoding::P010;
					optLo.framePeriodMs = 25;
					optLo.queueStartupPolicy = 1u;
					optLo.queueSteadyPolicy = 1u;
					optLo.queueDelayBudgetMs = 0;
					optLo.totalFrames = 32; optLo.warmupFrames = 6;
					optLo.captureAtFrames = { 25, 26, 27, 28 };
					double minObservedGainLt1 = 10.0;
					bool sawActiveGainLt1 = false;
					optLo.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
						const std::vector<BYTE>& src = (f < 24) ? darkPrime : brightSurroundTile;
						std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
						if (f >= 24)
						{
							CString ls;
							double g = 1.0;
							bool on = false;
							if (VpvCalls::GetLedDriveStatus(h.extension, ls) &&
								ParseLedDrivePictureGain(CStringA(ls).GetString(), g, on) && on)
							{
								sawActiveGainLt1 = true;
								if (g < minObservedGainLt1)
									minObservedGainLt1 = g;
							}
						}
						return FrameAction{};
					};
					const SoakLegResult legLo = RunSoakLeg(optLo, {}, env.nvMon, env.cfgPath);
					AssertLegHealthy(optLo.name, legLo, 4u);
					double endGain = 1.0;
					bool endOn = false;
					if (ParseLedDrivePictureGain(legLo.ledStatus, endGain, endOn) && endOn)
					{
						sawActiveGainLt1 = true;
						if (endGain < minObservedGainLt1)
							minObservedGainLt1 = endGain;
					}
					Assert::IsTrue(sawActiveGainLt1 && minObservedGainLt1 < 0.995,
						WideOf("Phase8b-LedGainLt1: expected active LED gain < 0.995, min=" +
							std::to_string(minObservedGainLt1) + " status=" + legLo.ledStatus).c_str());
					Assert::IsTrue(barco.CntrCommandCount() > 0, L"Phase8b-LedGainLt1: loopback Barco received 0 CNTR commands");

					// Match exact dequeued post-step brightSurroundTile frame via sourceFrameCounter >= firstMainLoopSeq + 24!
					bool matchedPostStepTile = false;
					for (size_t ci = 0; ci < legLo.captureJsons.size(); ++ci)
					{
						CapturedImage10 candImg;
						const CaptureVerification cvLo = VerifyCaptureJson(legLo.captureJsons[ci], 1920, 1080, &candImg);
						Assert::IsTrue(cvLo.valid, L"Phase8b-LedGainLt1: invalid capture in dequeue window");
						if (cvLo.sourceFrameCounter >= legLo.firstMainLoopSeq + 24u)
						{
							imgLedLo = std::move(candImg);
							matchedPostStepTile = true;
							break;
						}
					}
					Assert::IsTrue(matchedPostStepTile,
						L"Phase8b-LedGainLt1 (SEAL2-BLOCKER-2): no captured frame matched post-step brightSurroundTile sourceFrameCounter >= firstMainLoopSeq + 24");
					const double surroundMeanY = MeasureMeanLuma10(imgLedLo, { 600, 400, 1400, 800 }, false);
					Assert::IsTrue(surroundMeanY > 250.0,
						WideOf("Phase8b-LedGainLt1: matched post-step frame still showed dark surround (meanY=" +
							std::to_string(surroundMeanY) + ")").c_str());
					const TileGridSamples sLo = SampleTileGrid256x256(imgLedLo, 64, 64, false);
					const C0ContinuityResult c0Lo = CheckC0TileGridSecantContinuity(sLo.meanY, 64, 1021);
					Assert::IsTrue(c0Lo.passed,
						WideOf("Phase8b-LedGainLt1: C0 discontinuity at c=" + std::to_string(c0Lo.worstCode) +
							" jump=" + std::to_string(c0Lo.worstJump) + " > " + std::to_string(c0Lo.worstSecantLimit)).c_str());
				}

				runTileCheck("Phase8b-DmPreDebandPq",
					MakeProbeSec("preserve_extended_range: on\nextended_range_more_cases: on\nfbo_float32: on\n"
						"dv_post_decode_deband: auto\n"),
					1920, 1080, imgDmPre, EOTF::PQ, ColorSpace::BT_2020);
				runTileCheck("Phase8b-SdrToneShape",
					MakeProbeSec("preserve_extended_range: on\nextended_range_more_cases: on\nfbo_float32: on\n"
						"sdr_tone_shape: knee\nsdr_knee_start: 0.75\nsdr_knee_strength: 1.0\nsdr_contrast_recovery: 2.0\n"),
					1920, 1080, imgSdrKnee);
				// DELTA-BLOCKER-1: Schema upper bound of sdr_knee_start is 0.99 (1.0 is rejected by schema).
				runTileCheck("Phase8b-SdrKneeStart099UpperBound",
					MakeProbeSec("preserve_extended_range: on\nextended_range_more_cases: on\nfbo_float32: on\n"
						"sdr_tone_shape: knee\nsdr_knee_start: 0.99\nsdr_knee_strength: 1.0\nsdr_contrast_recovery: 1.0\n"),
					1920, 1080, imgSdrKnee099);

				// MEDIUM-1: Saturated R, G, B 2D tile-grid C0 sweeps under extended-range CAM16.
				for (int ch = 1; ch <= 3; ++ch)
				{
					const std::vector<BYTE> satTile = BuildExtendedRangeTileGrid256x256(1920, 1080, ch, false, 64, 64);
					CapturedImage10 imgSat;
					runTileCheck("Phase8b-SatChannel-" + std::to_string(ch),
						MakeProbeSec("preserve_extended_range: on\nextended_range_more_cases: on\nfbo_float32: on\n"
							"appearance: on\nappearance_room: living_lit\nappearance_strength: 0.9\n"),
						1920, 1080, imgSat, EOTF::SDR, ColorSpace::REC_709, &satTile, ch);
				}

				// MEDIUM-1: Config #4 — DV trims.glsl on R210 dolbyVisionTunnel=true with boundary L2/L8 trims!
				{
					DvTunnelSpec dvTileSpec;
					dvTileSpec.encoding = VideoFrameEncoding::R210;
					dvTileSpec.tileGrid256x256 = true;
					dvTileSpec.includeL8 = true;
					dvTileSpec.l2Slope = 2304;
					dvTileSpec.l2Offset = 2000;
					dvTileSpec.l2SatGain = 2240;
					const std::vector<BYTE> dvTileFrame = BuildDvTunnelFrame(dvTileSpec);
					SoakLegOptions optDvTile;
					optDvTile.name = "Phase8b-Config4-DvTrimsR210C0";
					optDvTile.useSections = true;
					optDvTile.sections = MakeProbeSec(
						"preserve_extended_range: on\nextended_range_more_cases: on\nfbo_float32: on\n"
						"dv_tone_mapping: dolby_style\ndv_trims: on\n");
					optDvTile.capturePath = "standard";
					optDvTile.width = 1920; optDvTile.height = 1080;
					optDvTile.windowWidth = 1920; optDvTile.windowHeight = 1080;
					optDvTile.encoding = VideoFrameEncoding::R210;
					optDvTile.dolbyVisionTunnel = true;
					optDvTile.totalFrames = 18; optDvTile.warmupFrames = 5;
					optDvTile.captureAtFrames = { 14 };
					const SoakLegResult legDvTile = RunSoakLeg(optDvTile, { dvTileFrame }, env.nvMon, env.cfgPath);
					AssertLegHealthy(optDvTile.name, legDvTile, 1u);
					CapturedImage10 imgDvTile;
					Assert::IsTrue(VerifyCaptureJson(legDvTile.captureJsons[0], 1920, 1080, &imgDvTile).valid);
					const TileGridSamples sDv = SampleTileGrid256x256(imgDvTile, 64, 64, true);
					const C0ContinuityResult c0Dv = CheckC0TileGridSecantContinuity(sDv.meanY, 16, 1007);
					Assert::IsTrue(c0Dv.passed,
						WideOf("Phase8b-Config4-DvTrimsR210C0: C0 cliff at c=" + std::to_string(c0Dv.worstCode) +
							" jump=" + std::to_string(c0Dv.worstJump) + " > " + std::to_string(c0Dv.worstSecantLimit)).c_str());
				}

				// DELTA-HIGH-3 & SEAL2-BLOCKER-3: True GPU exercise of SDR tone shape.glsl:162 max(0.0, ...) clamp guard!
				// Isolated 1x1 magenta (1.0, 0.0, 1.0) pixels surrounded by WTW white (1.0956) in 4:4:4 R12L
				// at knee_start=0.50, strength=1.0, recovery=2.0, output_gamma=2.4 drive the exact unclamped
				// shader numerator negative (-0.02685 < 0). Disable P10g skeleton binding (includeDefaultSkeleton=false,
				// frame_analysis_store=off, analysis_lane=off) so eff_grain_gate == 1.0 and max(0.0, ...) genuinely runs!
				{
					const double surroundLin = std::pow(1.095605, 2.4);
					const double unclampedNum = AnalyticalUnclampedSdrRecoveryNumerator(
						1.0, 0.0, 1.0, surroundLin, 0.50, 1.0, 0.0, 2.0);
					Assert::IsTrue(unclampedNum < -0.01,
						WideOf("Phase 8b DELTA-HIGH-3 analytical negative control: unclamped shader numerator=" +
							std::to_string(unclampedNum) + " (expected < -0.01)").c_str());

					const std::vector<BYTE> btbProbeR12L = BuildSdrRecoveryBtbProbeR12L(1920, 1080, 320, 240, 256, 256);
					SoakLegOptions optBtb;
					optBtb.name = "Phase8b-SdrRecoveryBtbClampGuard";
					optBtb.useSections = true;
					optBtb.includeDefaultSkeleton = false;
					optBtb.sections = MakeProbeSec(
						"preserve_extended_range: on\nextended_range_more_cases: on\nfbo_float32: on\n"
						"sdr_tone_shape: knee\nsdr_knee_start: 0.50\nsdr_knee_strength: 1.0\nsdr_contrast_recovery: 2.0\n",
						"", "", "output_gamma: 2.4\n", "", "",
						"frame_analysis_store: off\n", "analysis_lane: off\n");
					optBtb.width = 1920; optBtb.height = 1080;
					optBtb.windowWidth = 1920; optBtb.windowHeight = 1080;
					optBtb.encoding = VideoFrameEncoding::R12L;
					optBtb.totalFrames = 14; optBtb.warmupFrames = 4;
					optBtb.captureAtFrames = { 10 };
					const SoakLegResult legBtb = RunSoakLeg(optBtb, { btbProbeR12L }, env.nvMon, env.cfgPath);
					AssertLegHealthy(optBtb.name, legBtb, 1u);
					CapturedImage10 imgBtb;
					Assert::IsTrue(VerifyCaptureJson(legBtb.captureJsons[0], 1920, 1080, &imgBtb).valid);
					const RectInt patchRoi{ 320, 240, 576, 496 };
					const int minRgb = MeasureMinRgbCode10(imgBtb, patchRoi);
					const double minY = MeasureMinLumaCode10(imgBtb, patchRoi, false);
					Assert::IsTrue(minRgb >= 0 && minY >= 0.0,
						WideOf("Phase 8b SEAL2-BLOCKER-3: SDR tone shape recovery=2.0 inverted isolated magenta pixel below black (minRgb=" +
							std::to_string(minRgb) + ", minY=" + std::to_string(minY) + ")").c_str());

					// Verify the isolated magenta pixels themselves were genuinely clamped to black (gain == 0.0 -> (0,0,0),
					// NOT bypassed by P10g grain gating which would leave R/B ~ 940!), while WTW white neighbors stay >= 940!
					int maxClampedR = 0, maxClampedG = 0, maxClampedB = 0;
					int minNeighborRgb = 1023;
					for (int my = 240 + 18; my < 496 - 16; my += 4)
					{
						for (int mx = 320 + 18; mx < 576 - 16; mx += 4)
						{
							maxClampedR = (std::max)(maxClampedR, static_cast<int>(imgBtb.At(mx, my, 0)));
							maxClampedG = (std::max)(maxClampedG, static_cast<int>(imgBtb.At(mx, my, 1)));
							maxClampedB = (std::max)(maxClampedB, static_cast<int>(imgBtb.At(mx, my, 2)));
							for (int c = 0; c < 3; ++c)
								minNeighborRgb = (std::min)(minNeighborRgb, static_cast<int>(imgBtb.At(mx + 1, my, c)));
						}
					}
					Assert::IsTrue(maxClampedR <= 4 && maxClampedG <= 3 && maxClampedB <= 4,
						WideOf("Phase 8b SEAL2-BLOCKER-3: magenta dots were NOT clamped to black (maxR=" +
							std::to_string(maxClampedR) + ", maxG=" + std::to_string(maxClampedG) +
							", maxB=" + std::to_string(maxClampedB) + " — P10g grain gate bypassed max(0.0,...)?)").c_str());
					Assert::IsTrue(minNeighborRgb >= 940,
						WideOf("Phase 8b SEAL2-BLOCKER-3: WTW white neighbor collapsed (minNeighborRgb=" +
							std::to_string(minNeighborRgb) + " < 940)").c_str());
				}

				// Negative control: preserve_extended_range: off clips WTW (> 940) flat to white!
				const TileGridSamples sOff = runTileCheck("Phase8b-NegExtRangeOff",
					MakeProbeSec("preserve_extended_range: off\n"),
					1920, 1080, imgExtOff);
				Assert::IsTrue(std::fabs(sOff.meanY[1010] - sOff.meanY[940]) <= 2.0,
					L"Phase 8b negative control: preserve_extended_range: off must clip WTW tiles");
			}

			// 8c (BLIND-SPOT-3 & MEDIUM-4): HLG ramp monotonicity + visible appearance status + DV L11 Reference Mode lock.
			{
				const std::vector<BYTE> hlgRamp = BuildHlgRampFrameP010(1920, 1080);
				SoakLegOptions optHlg;
				optHlg.name = "Phase8c-HlgRamp";
				optHlg.useSections = true;
				optHlg.sections = MakeProbeSec("appearance: on\nappearance_room: living_lit\nappearance_strength: 0.80\n");
				optHlg.width = 1920; optHlg.height = 1080;
				optHlg.windowWidth = 1920; optHlg.windowHeight = 1080;
				optHlg.encoding = VideoFrameEncoding::P010;
				optHlg.eotf = EOTF::HLG;
				optHlg.colorspace = ColorSpace::BT_2020;
				optHlg.totalFrames = 16; optHlg.warmupFrames = 4;
				optHlg.captureAtFrames = { 12 };
				const SoakLegResult legHlg = RunSoakLeg(optHlg, { hlgRamp }, env.nvMon, env.cfgPath);
				AssertLegHealthy(optHlg.name, legHlg, 1u);
				// M6: Parse structured VpStatusText appearance line — never pass on plain "appearance: off"!
				const auto hlgVp = VpStatusText::ReadRendererModule<char>(legHlg.vpModuleStatus);
				const bool hlgApxExplicit = hlgVp.appearance.Shown() &&
					(hlgVp.appearance.text.rfind("appearance on:", 0) == 0 ||
					 hlgVp.appearance.text.find("off for this output transfer") != std::string::npos);
				Assert::IsTrue(hlgApxExplicit && hlgVp.appearance.text != "appearance: off",
					WideOf("Phase 8c-HLG (M6): unexpected appearance status (expected active or explicit transfer decline, got '" +
						hlgVp.appearance.text + "')").c_str());
				CapturedImage10 imgHlg;
				Assert::IsTrue(VerifyCaptureJson(legHlg.captureJsons[0], 1920, 1080, &imgHlg).valid);
				double firstBand = -1.0, lastBand = -1.0, prevBand = -1.0;
				for (int b = 0; b < 64; ++b)
				{
					const int x0 = b * 30 + 6;
					const double m = MeasureMeanLuma10(imgHlg, { x0, 200, x0 + 18, 880 }, true);
					if (firstBand < 0.0) firstBand = m;
					lastBand = m;
					if (prevBand >= 0.0)
						Assert::IsTrue(m >= prevBand - 2.0, L"Phase 8c-HLG: non-monotonic inversion in HLG ramp");
					prevBand = m;
				}
				Assert::IsTrue((lastBand - firstBand) >= 400.0,
					WideOf("Phase 8c-HLG: ramp collapsed (span=" + std::to_string(lastBand - firstBand) + " < 400 codes)").c_str());

				// DV L11 Reference Mode lock: honour_l11=on in living_lit matches cinema within <= 1 code; off shifts >= 4 codes!
				DvTunnelSpec l11Spec;
				l11Spec.encoding = VideoFrameEncoding::R210;
				l11Spec.pqGreyscalePatches = true;
				l11Spec.includeL11 = true;
				l11Spec.l11ReferenceMode = true;
				const std::vector<BYTE> l11Frame = BuildDvTunnelFrame(l11Spec);

				auto runL11 = [&](const std::string& tag, const char* room, bool honourL11, CapturedImage10& outImg) -> SoakLegResult {
					SoakLegOptions opt;
					opt.name = tag;
					opt.useSections = true;
					const std::string inCfg = std::string("appearance: on\nappearance_room: ") + room +
						"\nappearance_strength: 0.90\nappearance_honour_l11: " + (honourL11 ? "on\n" : "off\n");
					opt.sections = MakeProbeSec(inCfg.c_str());
					opt.capturePath = "standard";
					opt.width = 1920; opt.height = 1080;
					opt.windowWidth = 1920; opt.windowHeight = 1080;
					opt.encoding = VideoFrameEncoding::R210;
					opt.dolbyVisionTunnel = true;
					opt.totalFrames = 16; opt.warmupFrames = 4;
					opt.captureAtFrames = { 12 };
					opt.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
						std::memcpy(slotBuf.data(), l11Frame.data(), (std::min)(l11Frame.size(), slotBuf.size()));
						VpvCalls::SetAmbientLux(h.extension, 85.0, true, static_cast<double>(f) * 0.04);
						return FrameAction{};
					};
					const SoakLegResult leg = RunSoakLeg(opt, { l11Frame }, env.nvMon, env.cfgPath);
					AssertLegHealthy(tag, leg, 1u);
					Assert::IsTrue(VerifyCaptureJson(leg.captureJsons[0], 1920, 1080, &outImg).valid);
					return leg;
				};

				CapturedImage10 l11Cinema, l11HonourOn, l11HonourOff;
				runL11("Phase8c-L11Cinema", "cinema", true, l11Cinema);
				const SoakLegResult legL11On = runL11("Phase8c-L11HonourOn", "living_lit", true, l11HonourOn);
				const SoakLegResult legL11Off = runL11("Phase8c-L11HonourOffNeg", "living_lit", false, l11HonourOff);

				// MEDIUM-4: Verify non-silent L11 reference mode status visibility on honour_l11=on (and absent on off).
				Assert::IsTrue(legL11On.vpModuleStatus.find("L11 reference mode") != std::string::npos ||
					LogContains(legL11On.log, "L11 reference mode"),
					WideOf("Phase 8c-DV-L11: missing visible 'L11 reference mode' status on honour_l11=on: " + legL11On.vpModuleStatus).c_str());
				Assert::IsTrue(legL11Off.vpModuleStatus.find("L11 reference mode") == std::string::npos,
					L"Phase 8c-DV-L11 negative control: honour_l11=off should not report L11 reference mode");

				const RectInt midRoi{ 600, 200, 1200, 880 };
				const DiffMetrics lockDiff = MeasureMaxAbsAndMeanDiff(l11HonourOn, l11Cinema, midRoi);
				Assert::IsTrue(lockDiff.maxAbsCode <= 1.0,
					WideOf("Phase 8c-DV-L11: appearance_honour_l11=on diverged from cinema by " + std::to_string(lockDiff.maxAbsCode) + " codes").c_str());
				const double negShift = std::fabs(MeasureMeanLuma10(l11HonourOff, midRoi, true) - MeasureMeanLuma10(l11Cinema, midRoi, true));
				Assert::IsTrue(negShift >= 4.0,
					WideOf("Phase 8c-DV-L11 negative control: honour_l11=off shifted by only " + std::to_string(negShift) + " codes").c_str());
			}

			// 8d (BLIND-SPOT-4): Limited-range P010 crush guard + R12L 4-code step quantization staircase guard.
			{
				const std::vector<BYTE> crushProbe = BuildLimitedRangeCrushProbeP010(1920, 1080);
				SoakLegOptions optCrush;
				optCrush.name = "Phase8d-LimitedCrushProbe";
				optCrush.useSections = true;
				optCrush.sections = MakeProbeSec("deband_vp: off\n");
				optCrush.width = 1920; optCrush.height = 1080;
				optCrush.windowWidth = 1920; optCrush.windowHeight = 1080;
				optCrush.encoding = VideoFrameEncoding::P010;
				optCrush.totalFrames = 14; optCrush.warmupFrames = 4;
				optCrush.captureAtFrames = { 10 };
				const SoakLegResult legCrush = RunSoakLeg(optCrush, { crushProbe }, env.nvMon, env.cfgPath);
				AssertLegHealthy(optCrush.name, legCrush, 1u);
				CapturedImage10 imgCrush;
				Assert::IsTrue(VerifyCaptureJson(legCrush.captureJsons[0], 1920, 1080, &imgCrush).valid);

				const int colW = 1920 / 16;
				const double c64 = MeasureMeanLuma10(imgCrush, { 0 * colW + 16, 200, 1 * colW - 16, 880 }, false);
				const double c68 = MeasureMeanLuma10(imgCrush, { 1 * colW + 16, 200, 2 * colW - 16, 880 }, false);
				const double c936 = MeasureMeanLuma10(imgCrush, { 14 * colW + 16, 200, 15 * colW - 16, 880 }, false);
				const double c940 = MeasureMeanLuma10(imgCrush, { 15 * colW + 16, 200, 16 * colW - 16, 880 }, false);
				Assert::IsTrue(c64 <= 1.0 && c68 >= 3.0 && c936 <= 1020.0 && c940 >= 1022.0,
					WideOf("Phase 8d: limited-range crush/clip detected (c64=" + std::to_string(c64) +
						", c68=" + std::to_string(c68) + ", c936=" + std::to_string(c936) + ", c940=" + std::to_string(c940) + ")").c_str());

				// R12L 4-code step ramp: 1 +- 1 output LSB, zero >= 3-code 8-bit truncation jumps.
				const std::vector<BYTE> r12lRamp = BuildFineRampR12L(1920, 1080, 64, 64);
				SoakLegOptions optR12;
				optR12.name = "Phase8d-R12LFineRamp";
				optR12.useSections = true;
				optR12.sections = MakeProbeSec("deband_vp: off\n");
				optR12.width = 1920; optR12.height = 1080;
				optR12.windowWidth = 1920; optR12.windowHeight = 1080;
				optR12.encoding = VideoFrameEncoding::R12L;
				optR12.totalFrames = 14; optR12.warmupFrames = 4;
				optR12.captureAtFrames = { 10 };
				const SoakLegResult legR12 = RunSoakLeg(optR12, { r12lRamp }, env.nvMon, env.cfgPath);
				AssertLegHealthy(optR12.name, legR12, 1u);
				CapturedImage10 imgR12;
				Assert::IsTrue(VerifyCaptureJson(legR12.captureJsons[0], 1920, 1080, &imgR12).valid);
				double firstStep = -1.0, lastStep = -1.0, prevStep = -1.0;
				for (int step = 0; step < 128; ++step)
				{
					const int x0 = 64 + (step % 16) * 8 + 2;
					const int y0 = 64 + (step / 16) * 8 + 2;
					const double cur = MeasureMeanLuma10(imgR12, { x0, y0, x0 + 4, y0 + 4 }, false);
					if (firstStep < 0.0) firstStep = cur;
					lastStep = cur;
					if (prevStep >= 0.0)
					{
						const double d = cur - prevStep;
						Assert::IsTrue(d >= 0.0 && d < 3.0,
							WideOf("Phase 8d-R12L: quantization staircase jump=" + std::to_string(d) + " at step " + std::to_string(step)).c_str());
					}
					prevStep = cur;
				}
				Assert::IsTrue((lastStep - firstStep) >= 100.0,
					WideOf("Phase 8d-R12L: ramp collapsed (total rise=" + std::to_string(lastStep - firstStep) + " < 100 codes)").c_str());
			}

			// 8e (DELTA-BLOCKER-2, DELTA-BLOCKER-3 & SEAL2-BLOCKER-1): Dynamic Drive temporal gain-vs-backlight cut-flash guard
			// (led_latency_ms: 84). Uses feasible 23.976p delay budget (270 ms, startup=3, steady=4 -> 4 queued frames without
			// "too short for 2 queued frames" fallback), captures across the full dequeue window {29..37, 45}, and matches
			// exact rendered post-cut frames via cv.sourceFrameCounter == firstMainLoopSeq + 30 / 31 (plus steady >= 39) in BOTH
			// legs so neither leg ever scores a pre-cut dark frame!
			{
				const std::vector<BYTE> darkFrame = BuildUniformLumaFrameP010(1920, 1080, 96);
				const std::vector<BYTE> brightFrame = BuildUniformLumaFrameP010(1920, 1080, 820);
				struct CutEvalResult
				{
					double effCut0 = 0.0;
					double effCut1 = 0.0;
					double effSteady = 0.0;
				};
				auto runLedCut = [&](const std::string& tag, int targetLatencyMs, CutEvalResult& outEval) {
					LoopbackBarcoProjector barco;
					const bool synced = (targetLatencyMs >= 200);
					const std::string queueCfg = "target_latency_ms: " + std::to_string(targetLatencyMs) + "\n"
						"low_latency_path: " + (synced ? "off" : "on") + "\n";
					const std::string ledExtra = LoopbackBarcoProjectorSection(84, 0, 0) +
						"[led_drive.default]\nenabled: true\nmode: compensate\nled_floor: 100\n"
						"rate_min_down: 2000\nrate_max_down: 5000\nrate_min_up: 2000\nrate_max_up: 5000\nhighlight_release_ms: 0\n";
					SoakLegOptions opt;
					opt.name = tag;
					opt.useSections = true;
					opt.sections = MakeProbeSec("", "", "", "", "", queueCfg.c_str(), "", "", ledExtra.c_str());
					opt.width = 1920; opt.height = 1080;
					opt.windowWidth = 1280; opt.windowHeight = 720;
					opt.encoding = VideoFrameEncoding::P010;
					opt.rateNum = 24000; opt.rateDen = 1001;
					opt.framePeriodMs = 42;
					opt.totalFrames = 48; opt.warmupFrames = 6;
					opt.queueCapacity = 10;
					opt.queueStartupPolicy = synced ? 3u : 1u;
					opt.queueSteadyPolicy = synced ? 4u : 1u;
					opt.queueDelayBudgetMs = targetLatencyMs;
					opt.captureAtFrames = { 29, 30, 31, 32, 33, 34, 35, 36, 37, 45 };
					opt.onFrame = [&](int f, SoakRendererHandle&, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
						const std::vector<BYTE>& src = (f < 30) ? darkFrame : brightFrame;
						std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
						return FrameAction{};
					};
					const SoakLegResult leg = RunSoakLeg(opt, {}, env.nvMon, env.cfgPath);
					AssertLegHealthy(tag, leg, opt.captureAtFrames.size());
					Assert::AreEqual(opt.captureAtFrames.size(), leg.captureRenderTimesMs.size(),
						WideOf(tag + ": missing capture render timestamps").c_str());

					const std::vector<WireLpwEvent> wireEvents = barco.WireLpwEventsSince(leg.legOriginTime);
					Assert::IsFalse(wireEvents.empty(),
						WideOf(tag + ": loopback Barco recorded 0 wire :LPW1 commands").c_str());
					int minLpw = 255, maxLpw = 0;
					for (const WireLpwEvent& ev : wireEvents)
					{
						if (ev.level < minLpw) minLpw = ev.level;
						if (ev.level > maxLpw) maxLpw = ev.level;
					}
					Assert::IsTrue(minLpw <= 140 && maxLpw >= 240,
						WideOf(tag + ": wire :LPW1 never exercised dark->bright swing (min=" +
							std::to_string(minLpw) + ", max=" + std::to_string(maxLpw) + ")").c_str());

					bool foundCut0 = false, foundCut1 = false, foundSteady = false;
					int steadyFrameIdx = -1;
					for (size_t i = 0; i < leg.captureJsons.size(); ++i)
					{
						CapturedImage10 ci;
						const CaptureVerification cv = VerifyCaptureJson(leg.captureJsons[i], 1280, 720, &ci, true);
						Assert::IsTrue(cv.valid, WideOf(tag + ": invalid LED cut capture").c_str());
						if (cv.sourceFrameCounter < leg.firstMainLoopSeq)
							continue;
						const int mainIdx = static_cast<int>(cv.sourceFrameCounter - leg.firstMainLoopSeq);
						const double lumaLin = Gamma10BitToLinear(MeasureMeanLuma10(ci, { 200, 150, 1080, 570 }, false), 2.4);
						const double landedLedFrac = EvaluatePhysicalBacklightFraction(
							wireEvents, 255, 255, leg.captureRenderTimesMs[i], 84.0, 0.0);
						const double eff = lumaLin * landedLedFrac;
						Assert::IsTrue(std::isfinite(eff) && eff > 0.0,
							WideOf(tag + ": non-finite or zero effective luminance").c_str());
						if (mainIdx == 30 && !foundCut0)
						{
							Assert::IsTrue(lumaLin > 0.15, WideOf(tag + ": matched cut frame 30 was dark (lumaLin=" + std::to_string(lumaLin) + ")").c_str());
							outEval.effCut0 = eff;
							foundCut0 = true;
						}
						else if (mainIdx == 31 && !foundCut1)
						{
							Assert::IsTrue(lumaLin > 0.15, WideOf(tag + ": matched cut frame 31 was dark (lumaLin=" + std::to_string(lumaLin) + ")").c_str());
							outEval.effCut1 = eff;
							foundCut1 = true;
						}
						else if (mainIdx >= 39 && mainIdx > steadyFrameIdx)
						{
							Assert::IsTrue(lumaLin > 0.15, WideOf(tag + ": steady bright frame was dark (lumaLin=" + std::to_string(lumaLin) + ")").c_str());
							outEval.effSteady = eff;
							steadyFrameIdx = mainIdx;
							foundSteady = true;
						}
					}
					Assert::IsTrue(foundCut0 && foundCut1 && foundSteady,
						WideOf(tag + " (SEAL2-BLOCKER-1): missing exact rendered cut captures (cut30=" +
							std::to_string(foundCut0) + ", cut31=" + std::to_string(foundCut1) +
							", steady>=39=" + std::to_string(foundSteady) + ")").c_str());
				};
				CutEvalResult evalSynced, evalZeroLat;
				runLedCut("Phase8e-LedCutLookahead270", 270, evalSynced);
				runLedCut("Phase8e-LedCutNegZeroLat", 0, evalZeroLat);

				// Synced lookahead (target_latency_ms=270 >= led_latency_ms=84 + fixed costs): exact cut frames 30 & 31 stay within +-8%!
				const double targetBright = (std::max)(1e-6, evalSynced.effSteady);
				const double errSync0 = std::fabs(evalSynced.effCut0 - targetBright) / targetBright;
				const double errSync1 = std::fabs(evalSynced.effCut1 - targetBright) / targetBright;
				Assert::IsTrue(errSync0 <= 0.08 && errSync1 <= 0.08,
					WideOf("Phase 8e: synced LED cut-flash error > 8% (cut30=" + std::to_string(errSync0 * 100.0) +
						"%, cut31=" + std::to_string(errSync1 * 100.0) + "%)").c_str());

				// DELTA-BLOCKER-3 & SEAL2-BLOCKER-1 negative control: zero lookahead on exact cut frames 30 & 31 MUST violate > 15%!
				const double negTarget = (std::max)(1e-6, evalZeroLat.effSteady);
				const double errNeg0 = std::fabs(evalZeroLat.effCut0 - negTarget) / negTarget;
				const double errNeg1 = std::fabs(evalZeroLat.effCut1 - negTarget) / negTarget;
				const double maxNegErr = (std::max)(errNeg0, errNeg1);
				Assert::IsTrue(maxNegErr > 0.15,
					WideOf("Phase 8e SEAL2-BLOCKER-1 negative control: zero-lookahead cut error was only " +
						std::to_string(maxNegErr * 100.0) + "% (expected > 15% flash/dimming mismatch)").c_str());
			}
		}

		// =========================================================================
		// PHASE 9 — Chroma Alignment, Siting (LEFT vs TOP_LEFT), Matrix Parity & Odd-Target Geometry
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Phase09_ChromaAlignmentSitingMatrixParityAndOddTargetGeometry)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Phase09_ChromaAlignmentSitingMatrixParityAndOddTargetGeometry)
		{
			const char* const kTestName = "Phase09_ChromaAlignmentSitingMatrixParityAndOddTargetGeometry";
			// S6: every input below is synthetic (BuildChromaEdgeProbeP010, built stairs), so Kind::Gpu only.
			FootageSessionEnv env;
			if (!env.InitializeSynthetic(kTestName, "vp-soak-p9"))
				return;

			// Analytical negative control (Rule 3): naive rounded chroma pitch on 1920 -> 2561 shifts >= 0.80 px!
			Assert::IsTrue(NaiveRoundedChromaEdgeDriftPx(1920, 2561, 0.90) >= 0.80,
				L"Phase 9 analytical negative control: naive rounding drift must exceed 0.80 px");

			// 1. Direct RTX 3050 Ti pl_gpu Route4k probe on odd 1920x1080 -> 2561x1441 (MUST-1, Pod 2 HIGH-3).
			const std::vector<BYTE> edgeP010 = BuildChromaEdgeProbeP010(1920, 1080, ChromaSitingKind::Left, false);
			{
				const CapturedImage10 r4kOdd = RunDirectRoute4kGpuProbe(edgeP010, 1920, 1080, 2561, 1441,
					{ 0.0f, 0.0f, 1920.0f, 1080.0f }, false);
				Assert::AreEqual(2561, r4kOdd.width);
				Assert::AreEqual(1441, r4kOdd.height);
				const int rx = static_cast<int>(2561 * 0.90);
				const CentroidResult cRight = MeasureEdgeCentroidOffsetPx(r4kOdd, { rx - 24, 120, rx + 24, 360 }, false, false);
				Assert::IsTrue(cRight.valid && cRight.cbOffsetPx <= 0.15 && cRight.crOffsetPx <= 0.15,
					WideOf("Phase 9.1 Route4k 2561x1441 right-edge chroma drift (Cb=" + std::to_string(cRight.cbOffsetPx) +
						", Cr=" + std::to_string(cRight.crOffsetPx) + " px > 0.15 px)").c_str());
			}

			// 2. End-to-end IVideoRenderer odd-target physical geometry check (2561x1441 & 3839x2159 — MUST-3).
			auto runOddTarget = [&](const std::string& tag, const std::vector<BYTE>& frame,
				VideoFrameEncoding enc, int srcW, int srcH, int winW, int winH,
				ColorSpace cs, EOTF eotf, const std::string& extraInputCfg, CapturedImage10& outImg) -> SoakLegResult {
				SoakLegOptions opt;
				opt.name = tag;
				opt.useSections = true;
				opt.sections = MakeProbeSec(extraInputCfg.c_str());
				opt.width = srcW; opt.height = srcH;
				opt.windowWidth = winW; opt.windowHeight = winH;
				opt.encoding = enc;
				opt.colorspace = cs;
				opt.eotf = eotf;
				opt.totalFrames = 14; opt.warmupFrames = 4;
				opt.captureAtFrames = { 10 };
				const SoakLegResult leg = RunSoakLeg(opt, { frame }, env.nvMon, env.cfgPath);
				AssertLegHealthy(tag, leg, 1u);
				const CaptureVerification cv = VerifyCaptureJson(leg.captureJsons[0], winW, winH, &outImg);
				Assert::IsTrue(cv.valid, WideOf(tag + ": invalid capture").c_str());
				return leg;
			};

			CapturedImage10 imgOddP010, imgOddP210, imgDownOdd;
			runOddTarget("Phase9-P010-2561x1441", edgeP010, VideoFrameEncoding::P010, 1920, 1080, 2561, 1441,
				ColorSpace::REC_709, EOTF::SDR, "upscale_route: always_4k\n", imgOddP010);
			const int rx2561 = static_cast<int>(2561 * 0.90);
			const CentroidResult cOdd = MeasureEdgeCentroidOffsetPx(imgOddP010, { rx2561 - 24, 100, rx2561 + 24, 420 }, false, false);
			Assert::IsTrue(cOdd.valid && cOdd.cbOffsetPx <= 0.15 && cOdd.crOffsetPx <= 0.15,
				WideOf("Phase 9 P010 2561x1441 right-edge chroma offset > 0.15 px").c_str());

			const std::vector<BYTE> edgeP210 = BuildChromaEdgeProbeP210(1920, 1080, false);
			runOddTarget("Phase9-P210-3839x2159", edgeP210, VideoFrameEncoding::P210, 1920, 1080, 3839, 2159,
				ColorSpace::REC_709, EOTF::SDR, "", imgOddP210);
			const int rx3839 = static_cast<int>(3839 * 0.90);
			const CentroidResult c3839 = MeasureEdgeCentroidOffsetPx(imgOddP210, { rx3839 - 32, 160, rx3839 + 32, 640 }, false, false);
			Assert::IsTrue(c3839.valid && c3839.cbOffsetPx <= 0.15 && c3839.crOffsetPx <= 0.15,
				L"Phase 9 P210 3839x2159 right-edge chroma offset > 0.15 px");

			const std::vector<BYTE> edge4k = BuildChromaEdgeProbeP010(3840, 2160, ChromaSitingKind::TopLeft, true);
			runOddTarget("Phase9-4KDown-2561x1441", edge4k, VideoFrameEncoding::P010, 3840, 2160, 2561, 1441,
				ColorSpace::BT_2020, EOTF::SDR, "adaptive_downscale: on\n", imgDownOdd);
			const CentroidResult cDown = MeasureEdgeCentroidOffsetPx(imgDownOdd, { rx2561 - 24, 100, rx2561 + 24, 420 }, false, true);
			Assert::IsTrue(cDown.valid && cDown.cbOffsetPx <= 0.15 && cDown.crOffsetPx <= 0.15,
				L"Phase 9 4K->2561x1441 adaptive_downscale chroma offset > 0.15 px");

			// 3. Assertion 4 & 5 (BLIND-SPOT-2): 1:1 center siting (LEFT vs TOP_LEFT) + BT.709 vs BT.2020 matrix parity.
			CapturedImage10 imgLeft1x, imgTopLeft1x, imgMismatchedSitingNeg;
			runOddTarget("Phase9-SitingLeft709", edgeP010, VideoFrameEncoding::P010, 1920, 1080, 1920, 1080,
				ColorSpace::REC_709, EOTF::SDR, "", imgLeft1x);
			const std::vector<BYTE> topLeft1080 = BuildChromaEdgeProbeP010(1920, 1080, ChromaSitingKind::TopLeft, true);
			runOddTarget("Phase9-SitingTopLeft2020", topLeft1080, VideoFrameEncoding::P010, 1920, 1080, 1920, 1080,
				ColorSpace::BT_2020, EOTF::SDR, "", imgTopLeft1x);
			// Negative control: TOP_LEFT probe tagged as REC_709 (LEFT siting + wrong matrix)!
			runOddTarget("Phase9-NegMismatchedSitingAndMatrix", topLeft1080, VideoFrameEncoding::P010, 1920, 1080, 1920, 1080,
				ColorSpace::REC_709, EOTF::SDR, "", imgMismatchedSitingNeg);

			const RectInt centerH{ 700, 516, 1220, 564 };
			const CentroidResult sLeft = MeasureEdgeCentroidOffsetPx(imgLeft1x, centerH, true, false);
			const CentroidResult sTopLeft = MeasureEdgeCentroidOffsetPx(imgTopLeft1x, centerH, true, true);
			const CentroidResult sNeg = MeasureEdgeCentroidOffsetPx(imgMismatchedSitingNeg, centerH, true, false);
			Assert::IsTrue(sLeft.valid && sLeft.cbOffsetPx <= 0.15 && sLeft.crOffsetPx <= 0.15,
				L"Phase 9.4: LEFT siting center vertical centroid offset > 0.15 px");
			Assert::IsTrue(sTopLeft.valid && sTopLeft.cbOffsetPx <= 0.15 && sTopLeft.crOffsetPx <= 0.15,
				L"Phase 9.4: TOP_LEFT siting center vertical centroid offset > 0.15 px");
			Assert::IsTrue(sNeg.valid && (sNeg.cbOffsetPx > 0.25 || sNeg.crOffsetPx > 0.25),
				L"Phase 9.4 negative control: mismatched TOP_LEFT-as-LEFT siting must shift centroid > 0.25 px");

			// Matrix parity on saturated Red patch (x=320, y=820): <= 2 codes matched vs > 35 codes mismatched!
			const double expG = 0.05 * 1023.0;
			Assert::IsTrue(std::fabs(static_cast<double>(imgLeft1x.At(320, 820, 1)) - expG) <= 3.0,
				L"Phase 9.5: BT.709 red patch matrix mismatch");
			Assert::IsTrue(std::fabs(static_cast<double>(imgMismatchedSitingNeg.At(320, 820, 1)) - expG) > 35.0,
				L"Phase 9.5 negative control: swapped BT.2020/BT.709 matrix must shift green > 35 codes");

			// 4. Assertion 2 & 3: Cross-plane VpDebander staircase step reduction + 0 post-warmup compiles on 40f P010!
			const std::vector<BYTE> stairP010 = BuildStaircaseDebandProbeP010(1920, 1080, 24);
			CapturedImage10 imgStairOff, imgStairOn;
			runOddTarget("Phase9-DebandOffNeg", stairP010, VideoFrameEncoding::P010, 1920, 1080, 1920, 1080,
				ColorSpace::REC_709, EOTF::SDR, "deband_vp: off\n", imgStairOff);
			{
				SoakLegOptions opt40;
				opt40.name = "Phase9-DebandOn40fNoThrash";
				opt40.useSections = true;
				opt40.includeDefaultSkeleton = false;
				opt40.sections = MakeProbeSec("deband_vp: on\ninterpolation_fill_gaps: off\n", "", "", "", "", "", "", "analysis_lane: off\n");
				opt40.width = 1920; opt40.height = 1080;
				opt40.windowWidth = 1920; opt40.windowHeight = 1080;
				opt40.encoding = VideoFrameEncoding::P010;
				opt40.framePeriodMs = 42;
				opt40.warmupFrames = 10;
				opt40.totalFrames = 58;
				opt40.captureAtFrames = { 48 };
				const SoakLegResult leg40 = RunSoakLeg(opt40, { stairP010 }, env.nvMon, env.cfgPath);
				AssertLegHealthy(opt40.name, leg40, 1u);
				// CF-D A: with analysis_lane off the debander's split runs on the shared products the host's owners make (P10 / P10c and
				// the P11 / P12 full-plane sized keys); the private SplitLowBand this check was written for is deleted.
				Assert::AreEqual(0, leg40.postWarmupShaderCompiles,
					WideOf("Phase 9.3: VpDebander GLSL recompile thrash detected on 40 steady-state P010 frames: " +
						leg40.shaderCompileDetail + "\n" + LogTail(leg40.log)).c_str());
				if (leg40.shaderCacheLoadedObjects > 0)
				{
					Assert::AreEqual(leg40.shaderCacheLoadedObjects, leg40.shaderCacheSavedObjects,
						L"Phase 9.3: shader cache grew during steady-state P010 VpDebander");
				}
				else
				{
					// M7: Visible log when shader cache starts cold (never silently skip cache-growth check).
					Logger::WriteMessage(("Phase 9.3 NOTE: cold shader cache on first run (loaded=" +
						std::to_string(leg40.shaderCacheLoadedObjects) + ", saved=" +
						std::to_string(leg40.shaderCacheSavedObjects) + "; zero post-warmup compiles verified)\n").c_str());
				}
				Assert::IsTrue(VerifyCaptureJson(leg40.captureJsons[0], 1920, 1080, &imgStairOn).valid);
			}
			const RectInt bandRoi{ 120, 120, 1800, 640 };
			const RectInt sharpRoi{ 900, 780, 1020, 980 };
			const DebandStepResult mOff = MeasureDebandStepMetrics(imgStairOff, bandRoi, 24, sharpRoi, false);
			const DebandStepResult mOn = MeasureDebandStepMetrics(imgStairOn, bandRoi, 24, sharpRoi, false);
			Assert::IsTrue(mOff.stepY >= 1.8, L"Phase 9.2 negative control: deband_vp=off must retain >= 1.8-code steps");
			const double rY = MeasureDebandStepReduction(mOff.stepY, mOn.stepY);
			const double rCb = MeasureDebandStepReduction(mOff.stepCb, mOn.stepCb);
			const double rCr = MeasureDebandStepReduction(mOff.stepCr, mOn.stepCr);
			Assert::IsTrue(rY >= 0.45 && rCb >= 0.45 && rCr >= 0.45,
				WideOf("Phase 9.2: VpDebander cross-plane reduction < 0.45 (Y=" + std::to_string(rY) +
					", Cb=" + std::to_string(rCb) + ", Cr=" + std::to_string(rCr) + ")").c_str());
			Assert::IsTrue(std::fabs(rCb - rY) <= 0.25 && std::fabs(rCr - rY) <= 0.25,
				L"Phase 9.2: VpDebander chroma plane reduction diverged > 0.25 from luma");
			Assert::IsTrue(mOn.sharpEdgeSlope >= 0.85 * mOff.sharpEdgeSlope,
				L"Phase 9.2: VpDebander blurred 40-code sharp edge > 15%");
		}

		// =========================================================================
		// PHASE 10 — Live Pathway Switch, 20x VRAM Cycle, Multi-Draw/Cadence, Async, 4K Pan & Cross-Cut
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Phase10_LivePathwaySwitchMultiDrawCadenceAsyncAndCutHygiene)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Phase10_LivePathwaySwitchMultiDrawCadenceAsyncAndCutHygiene)
		{
			const char* const kTestName = "Phase10_LivePathwaySwitchMultiDrawCadenceAsyncAndCutHygiene";
			FootageSessionEnv env;
			if (!env.Initialize(kTestName, "vp-soak-p10"))
				return;

			const RealClip::Clip* clip24 = FindManifestClipOrSkip(env.manifest, kTestName, { "tos_24p_3min" }, 60);
			// S7: no 24p stand-in for the 59.94 clip; a cadence comparison needs two different clips at two different rates.
			const RealClip::Clip* clip32 = FindManifestClipOrSkip(env.manifest, kTestName, { "tos_32_5994p_3min" }, 60);
			if (!clip24 || !clip32)
				return;
			Assert::IsTrue(clip24->id != clip32->id,
				WideOf("Phase 10: the 24p and the 59.94 cadence legs resolved to the same clip " + clip24->id).c_str());
			const long long rate24 = static_cast<long long>(clip24->rateNum) * clip32->rateDen;
			const long long rate32 = static_cast<long long>(clip32->rateNum) * clip24->rateDen;
			Assert::IsTrue(rate24 != rate32,
				WideOf("Phase 10: " + clip24->id + " and " + clip32->id + " have the same frame rate (no cadence difference)").c_str());
			std::string decErr;
			std::vector<std::vector<BYTE>> pool24, pool32;
			Assert::IsTrue(DecodeClipFramesEx(env.manifest, *clip24, 1920, 1080, VideoFrameEncoding::P010, 32, false, pool24, decErr),
				WideOf("Phase 10: clip24 decode failed: " + decErr).c_str());
			Assert::IsTrue(DecodeClipFramesEx(env.manifest, *clip32, 1920, 1080, VideoFrameEncoding::P010, 32, false, pool32, decErr),
				WideOf("Phase 10: clip32 decode failed: " + decErr).c_str());

			// 10a (MUST-5, DELTA-BLOCKER-1 & DELTA-HIGH-4): 20x live dither_need: auto <-> off VRAM release +
			// single-process VP-V <-> Original flip with schema-valid VP-V sections ignored on Original,
			// plus inline schema negative control rejecting unknown_test_key!
			{
				const std::string cfgDnOn = env.shotsFolder->Path() + "\\p10a-dn-on.cfg";
				const std::string cfgDnOff = env.shotsFolder->Path() + "\\p10a-dn-off.cfg";
				const std::string cfgCleanOrig = env.shotsFolder->Path() + "\\p10a-clean-orig.cfg";
				const std::string cfgOrigWithVpvKeys = env.shotsFolder->Path() + "\\p10a-orig-with-vpv-keys.cfg";
				const std::string ledExtraValid =
					"[projector.default]\nprotocol: none\nled_latency_ms: 0\nled_settle_ms: 0\n"
					"[led_drive.default]\nenabled: true\nmode: compensate\ngamma_boost: 2.4\nled_floor: 120\n";
				const SoakProfileSections secDnOn = MakeProbeSec(
					"deband_vp: on\ntemporal_dither: sigma_delta\n"
					"appearance: on\nappearance_room: living_lit\nappearance_strength: 0.70\n",
					"", "blank_left: 32\n", "", "",
					"target_latency_ms: 80\nlow_latency_path: off\n",
					"dither_need: auto\npipeline_original_pathway: off\n", "", ledExtraValid.c_str());
				const SoakProfileSections secDnOff = MakeProbeSec(
					"deband_vp: on\ntemporal_dither: off\n"
					"appearance: on\nappearance_room: living_lit\nappearance_strength: 0.70\n",
					"", "blank_left: 32\n", "", "",
					"target_latency_ms: 80\nlow_latency_path: off\n",
					"dither_need: off\npipeline_original_pathway: off\n", "", ledExtraValid.c_str());
				const SoakProfileSections secCleanOrig = MakeProbeSec(
					"temporal_dither: off\n", "", "", "", "", "", "pipeline_original_pathway: on\n");
				const std::string origVpvExtra = ledExtraValid + "[vpv.camera]\ncamera_model: on\n";
				const SoakProfileSections secOrigWithVpvKeys = MakeProbeSec(
					"temporal_dither: off\ndeband_vp: on\nappearance: on\nappearance_room: living_lit\nappearance_strength: 0.70\n",
					"", "", "", "", "", "pipeline_original_pathway: on\n", "", origVpvExtra.c_str());
				{
					std::ofstream f1(cfgDnOn, std::ios::trunc);
					f1 << secDnOn.Build("gpu", true);
					std::ofstream f2(cfgDnOff, std::ios::trunc);
					f2 << secDnOff.Build("gpu", true);
					std::ofstream f3(cfgCleanOrig, std::ios::trunc);
					f3 << secCleanOrig.Build("gpu", false);
					std::ofstream f4(cfgOrigWithVpvKeys, std::ios::trunc);
					f4 << secOrigWithVpvKeys.Build("gpu", false);
				}

				// DELTA-HIGH-4 explicit negative control: unknown_test_key in [led_drive.default] MUST fail schema validation!
				{
					const std::string badLedPath = env.shotsFolder->Path() + "\\p10a-bad-led-key.cfg";
					{
						std::ofstream fb(badLedPath, std::ios::trunc);
						fb << "[led_drive.default]\nenabled: true\nmode: compensate\nunknown_test_key: invalid\n";
					}
					ConfigFile badCfg;
					Assert::IsTrue(badCfg.Load(badLedPath, ConfigFile::ReadPolicy::Fresh), L"Phase 10a schema negative control: failed to parse fixture");
					std::string badErr;
					Assert::IsFalse(Vpv::SidecarConfig::ValidateVpvConfig(badCfg, badErr),
						L"Phase 10a DELTA-HIGH-4 negative control: unknown_test_key in [led_drive.default] must fail Vpv::SidecarConfig::ValidateVpvConfig");
					Assert::IsFalse(MainConfigSchema::OwnsSection("led_drive.default"),
						L"Bill purity negative control: Bill's startup schema must not own [led_drive.default]");
				}

				// Clean Original reference hash
				SoakLegOptions optRefOrig;
				optRefOrig.name = "Phase10a-CleanOrigRef";
				optRefOrig.expectShaderCounter = false;   // soak-shader: Original pathway, counter expected inactive
				optRefOrig.plainConfig = true;
				optRefOrig.configText = ReadFileText(cfgCleanOrig);
				optRefOrig.width = 1920; optRefOrig.height = 1080;
				optRefOrig.windowWidth = 1920; optRefOrig.windowHeight = 1080;
				optRefOrig.encoding = VideoFrameEncoding::P010;
				optRefOrig.totalFrames = 16; optRefOrig.warmupFrames = 4;
				optRefOrig.applySnapshotBeforeBuild = true;
				optRefOrig.latencySampleStride = 4;
				optRefOrig.captureAtFrames = { 12 };
				const SoakLegResult refOrig = RunSoakLeg(optRefOrig, { pool24[0] }, env.nvMon, env.cfgPath);
				AssertLegHealthy(optRefOrig.name, refOrig, 1u, /*checkAttribution=*/false);
				AssertOriginalLegHasNoComputeOnce(optRefOrig.name, refOrig);
				const std::string cleanOrigSha = VerifyCaptureJson(refOrig.captureJsons[0], 1920, 1080).sha256;

				// 20x live dither_need: auto <-> off toggles inside ONE renderer (MUST-5)
				std::vector<double> cycleIdx, offVramMiB;
				double baselineOffVram = 0.0;
				bool restartToOrig = false;
				double vpvMedianExitMs = 0.0;
				{
					SoakLegOptions optCycle;
					optCycle.name = "Phase10a-20xDitherNeedVramCycle";
					optCycle.plainConfig = true;
					optCycle.configText = ReadFileText(cfgDnOff);
					optCycle.width = 1920; optCycle.height = 1080;
					optCycle.windowWidth = 1920; optCycle.windowHeight = 1080;
					optCycle.encoding = VideoFrameEncoding::P010;
					optCycle.applySnapshotBeforeBuild = true;
					optCycle.overrideResetLatchAfter = true;
					optCycle.resetLatchAfterRun = false; // preserve real latch into PostFlipOriginal!
					optCycle.warmupFrames = 8;
					optCycle.totalFrames = 92; // 8 warmup + 20 * 4 frames (ON 2f, OFF 2f)
					optCycle.latencySampleStride = 10;
					optCycle.queueDelayBudgetMs = 80;
					optCycle.queueStartupPolicy = 4;
					optCycle.queueSteadyPolicy = 4;
					optCycle.captureAtFrames = { 6 };
					optCycle.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
						std::memcpy(slotBuf.data(), pool24[0].data(), (std::min)(pool24[0].size(), slotBuf.size()));
						if (f == 7)
						{
							baselineOffVram = env.nvMon.QueryLocalVramMiB();
						}
						else if (f >= 8 && f < 88)
						{
							const int rel = f - 8;
							const int cyc = rel / 4;
							const int phase = rel % 4;
							bool r = false, l = false;
							if (phase == 0)
								ApplyConfigLiveOrAssert(*h.renderer, cfgDnOn, r, l, "Phase10a dither_need ON");
							else if (phase == 2)
								ApplyConfigLiveOrAssert(*h.renderer, cfgDnOff, r, l, "Phase10a dither_need OFF");
							else if (phase == 3)
							{
								cycleIdx.push_back(static_cast<double>(cyc));
								offVramMiB.push_back(env.nvMon.QueryLocalVramMiB());
							}
						}
						return FrameAction{};
					};
					optCycle.afterLastFrame = [&](SoakRendererHandle& h, VideoStateComPtr&) {
						bool live = false;
						ApplyConfigLiveOrAssert(*h.renderer, cfgOrigWithVpvKeys, restartToOrig, live, "Phase10a VP-V -> Original");
					};
					const SoakLegResult legCycle = RunSoakLeg(optCycle, { pool24[0] }, env.nvMon, env.cfgPath);
					AssertLegHealthy(optCycle.name, legCycle, 1u);
					CapturedImage10 vpvImg;
					const std::string vpvSha = VerifyCaptureJson(legCycle.captureJsons[0], 1920, 1080, &vpvImg).sha256;
					Assert::AreNotEqual(cleanOrigSha, vpvSha, L"Phase 10a negative control: VP-V must differ from Original");
					Assert::AreEqual(0, MeasureMaxRgbCode10(vpvImg, { 0, 0, 32, 1080 }),
						L"Phase 10a negative control: VP-V blank_left=32 must be active before Original flip");
					Assert::IsTrue(restartToOrig, L"Phase 10a: live VP-V -> Original toggle must request renderer restart");
					Assert::AreEqual(size_t{ 20 }, offVramMiB.size());
					Assert::IsTrue(offVramMiB.back() <= baselineOffVram + 4.0,
						WideOf("Phase 10a: 20x dither_need toggle leaked VRAM > 4 MiB (" +
							std::to_string(baselineOffVram) + " -> " + std::to_string(offVramMiB.back()) + " MiB)").c_str());
					const double slopePer100 = ComputeOlsSlopePer100Frames(cycleIdx, offVramMiB);
					// MEDIUM-2: blueprint strict <= 0.05 MiB / 100 cycles (<= 0.0005 MiB/cycle)
					Assert::IsTrue(slopePer100 <= 0.05,
						WideOf("Phase 10a: positive VRAM leak slope across 20x dither_need cycles: " +
							std::to_string(slopePer100) + " MiB/100 cycles > 0.05").c_str());
					// P-LATENCY L1: median over fresh gauge samples only (a stale sample re-reports an older submit).
					// R1-B1: a stale sample in the window fails the leg as a render stall; the window is never filtered.
					std::vector<double> latVals;
					for (const LatencySample& ls : RequireStallFreeLatencyWindow(legCycle.latencySamples, kLatencyWindowPhase10aCycle, optCycle.name))
						latVals.push_back(ls.exitLatencyMs);
					vpvMedianExitMs = ComputeTimingStats(latVals).p50;
				}

				// Reopen on Original in SAME process with NO SetForTesting reset (Host BLOCKER-2 & MEDIUM-2!)
				SoakLegOptions optLiveOrig = optRefOrig;
				optLiveOrig.name = "Phase10a-PostFlipOriginal";
				optLiveOrig.configText = ReadFileText(cfgOrigWithVpvKeys);
				optLiveOrig.resetLatchAroundRun = false;
				optLiveOrig.queueDelayBudgetMs = 0;
				optLiveOrig.queueStartupPolicy = 1;
				optLiveOrig.queueSteadyPolicy = 1;
				const SoakLegResult postOrig = RunSoakLeg(optLiveOrig, { pool24[0] }, env.nvMon, env.cfgPath);
				AssertLegHealthy(optLiveOrig.name, postOrig, 1u, /*checkAttribution=*/false);
				AssertOriginalLegHasNoComputeOnce(optLiveOrig.name, postOrig);
				const std::string postOrigSha = VerifyCaptureJson(postOrig.captureJsons[0], 1920, 1080).sha256;
				Assert::AreEqual(cleanOrigSha, postOrigSha,
					L"Phase 10a: Original pathway after VP-V -> Original flip was not bit-exact to clean Original (blank_left/appearance/led_drive leaked?)");
				Assert::IsTrue(postOrig.vpModuleStatus.find("appearance:") == std::string::npos &&
					postOrig.vpModuleStatus.find("Dynamic Drive:") == std::string::npos,
					WideOf("Phase 10a: VP-V status leaked on Original pathway: " + postOrig.vpModuleStatus).c_str());
				Assert::IsTrue(postOrig.fallbacksStatus.find("Dynamic Drive: configuration rejected") == std::string::npos,
					WideOf("Phase 10a: Dynamic Drive fallback leaked on Original: " + postOrig.fallbacksStatus).c_str());
				// M7: Hard-assert latency telemetry is populated (never silently skip latency drop proof!).
				Assert::IsTrue(!postOrig.latencySamples.empty() && vpvMedianExitMs > 25.0,
					WideOf("Phase 10a (M7): missing latency telemetry or VP-V 80 ms queue budget inactive "
						"(samples=" + std::to_string(postOrig.latencySamples.size()) +
						", vpvMedianExitMs=" + std::to_string(vpvMedianExitMs) + ")").c_str());
				{
					std::vector<double> origLat;
					// R1-B1: stall-free window (a stale sample fails as a render stall), never filtered.
					const std::vector<LatencySample>& origWindow =
						RequireStallFreeLatencyWindow(postOrig.latencySamples, kLatencyWindowPhase10aPostFlipOriginal, optLiveOrig.name);
					for (const LatencySample& ls : origWindow)
						origLat.push_back(ls.exitLatencyMs);
					const double origMedianExitMs = ComputeTimingStats(origLat).p50;
					Assert::IsTrue(origMedianExitMs < vpvMedianExitMs,
						WideOf("Phase 10a MEDIUM-2: ExitLatencyMs did not drop on Original flip (" +
							std::to_string(origMedianExitMs) + " ms vs VP-V " + std::to_string(vpvMedianExitMs) + " ms)").c_str());
				}

				// Step 4: Live return Original -> VP-V in same process and confirm VP-V genuinely re-engages!
				SoakLegOptions optReturnVpv = optRefOrig;
				optReturnVpv.name = "Phase10a-ReturnToVpv";
				optReturnVpv.expectShaderCounter = true;   // soak-shader: back on VP-V (copied from an Original leg)
				optReturnVpv.configText = ReadFileText(cfgDnOn);
				optReturnVpv.resetLatchAroundRun = false;
				optReturnVpv.overrideResetLatchAfter = true;
				optReturnVpv.resetLatchAfterRun = true;
				const SoakLegResult returnVpv = RunSoakLeg(optReturnVpv, { pool24[0] }, env.nvMon, env.cfgPath);
				AssertLegHealthy(optReturnVpv.name, returnVpv, 1u);
				const std::string returnVpvSha = VerifyCaptureJson(returnVpv.captureJsons[0], 1920, 1080).sha256;
				Assert::AreNotEqual(cleanOrigSha, returnVpvSha,
					L"Phase 10a Step 4: returning Original -> VP-V did not re-engage VP-V processing");
			}

			// 10b (SHOULD-2, SHOULD-4, BLIND-SPOT-6): Multi-draw + 24.000p@59.94Hz + 50Hz + 2 ms sub-vsync capture + ExitLatencyMs.
			{
				struct CadenceSpec { const char* tag; int rateNum; int rateDen; int periodMs; const std::vector<std::vector<BYTE>>* pool; };
				const CadenceSpec cadences[] = {
					{ "Phase10b-24pAt60",       24,    1,    42, &pool24 },
					{ "Phase10b-32Pulldown",    60000, 1001, 17, &pool32 },
					{ "Phase10b-50pPAL",        50,    1,    20, &pool24 }
				};
				for (const CadenceSpec& cs : cadences)
				{
					SoakLegOptions opt;
					opt.name = cs.tag;
					opt.useSections = true;
					opt.sections = MakeProbeSec(
						"dejudder_strength: 0.50\noptical_flow: on\noptical_flow_global: on\ntemporal_dither: sigma_delta\n",
						"", "", "", "", "", "dither_need: auto\n");
					opt.width = 1920; opt.height = 1080;
					opt.windowWidth = 1920; opt.windowHeight = 1080;
					opt.encoding = VideoFrameEncoding::P010;
					opt.rateNum = cs.rateNum; opt.rateDen = cs.rateDen;
					opt.framePeriodMs = cs.periodMs;
					opt.warmupFrames = 10;
					opt.totalFrames = 90;
					opt.latencySampleStride = 20;
					if (cs.rateNum == 24)
						opt.subVsyncCapturePairAtFrames = { 45 };
					else
						opt.captureAtFrames = { 45 };

					const SoakLegResult leg = RunSoakLeg(opt, *cs.pool, env.nvMon, env.cfgPath);
					AssertLegHealthy(cs.tag, leg, cs.rateNum == 24 ? 2u : 1u);
					Assert::AreEqual(0, leg.exactTokens.ditherNeedFallbackTransitions,
						WideOf(std::string(cs.tag) + ": dither_need fallback flapped during multi-draw").c_str());
					Assert::AreEqual(0, leg.exactTokens.slotReleaseExactOrderErrors,
						WideOf(std::string(cs.tag) + ": slot-release exact-order errors > 0").c_str());
					Assert::AreEqual(0, leg.exactTokens.orderError,
						WideOf(std::string(cs.tag) + ": order_error > 0").c_str());
					Assert::AreEqual(0, leg.exactTokens.fillDeclined,
						WideOf(std::string(cs.tag) + ": fill_declined > 0").c_str());

					if (cs.rateNum == 24)
					{
						CapturedImage10 sub0, sub1;
						const CaptureVerification cv0 = VerifyCaptureJson(leg.captureJsons[0], 1920, 1080, &sub0);
						const CaptureVerification cv1 = VerifyCaptureJson(leg.captureJsons[1], 1920, 1080, &sub1);
						Assert::IsTrue(cv0.valid && cv1.valid);
						Assert::AreEqual(cv0.sourceSequence, cv1.sourceSequence,
							L"Phase 10b (SHOULD-2): sub-vsync consecutive-subframe captures did not share source_sequence");
						const double stdRatio = cv1.stdDevCode / (std::max)(1e-6, cv0.stdDevCode);
						Assert::IsTrue(stdRatio >= 0.85 && stdRatio <= 1.15,
							WideOf("Phase 10b: subframe dither variance destabilized (ratio=" + std::to_string(stdRatio) + ")").c_str());
					}
					// P-LATENCY L1: the drift slope is fitted on fresh gauge samples only; fewer than 3 fresh samples fails
					// closed (the old size guard skipped silently; 80 measured frames at stride 20 always yield 4 samples).
					// R1-B1: any stale sample in the window fails as a render stall (no filtering, no allowance).
					{
						std::vector<double> xs, ys;
						for (const LatencySample& ls : RequireStallFreeLatencyWindow(leg.latencySamples, kLatencyWindowPhase10bDrift, cs.tag))
						{
							xs.push_back(static_cast<double>(ls.frameIndex));
							ys.push_back(ls.exitLatencyMs);
						}
						const double latSlope = ComputeOlsSlopePer100Frames(xs, ys);
						Assert::IsTrue(std::fabs(latSlope) <= 0.5, // bounded over 80f short leg (strict 0.05 ms/100f on Phase 12b 4000f)
							WideOf(std::string(cs.tag) + ": ExitLatencyMs drifted sharply (" + std::to_string(latSlope) + " ms/100f)").c_str());
					}
				}
			}

			// 10c: Async motion extras & 12 rapid generation tears repeated 3x back-to-back.
			for (int rep = 0; rep < 3; ++rep)
			{
				SoakLegOptions optTear;
				optTear.name = "Phase10c-RapidTears-" + std::to_string(rep);
				optTear.useSections = true;
				optTear.sections = MakeProbeSec(
					"optical_flow: on\nmotion_ahead_frames: 4\noptical_flow_on_demand: on\ndejudder_strength: 0.40\n");
				optTear.width = 1920; optTear.height = 1080;
				optTear.windowWidth = 1280; optTear.windowHeight = 720;
				optTear.encoding = VideoFrameEncoding::P010;
				optTear.totalFrames = 120; optTear.warmupFrames = 6;
				optTear.onFrame = [&](int f, SoakRendererHandle&, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
					const std::vector<BYTE>& src = pool24[static_cast<size_t>(f) % pool24.size()];
					std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
					FrameAction act;
					if (f >= 10 && (f % 10 == 0))
					{
						act.resetBefore = true;
						act.overrideSeq = static_cast<uint64_t>(f * 100 + 1);
					}
					return act;
				};
				const auto t0 = std::chrono::steady_clock::now();
				const SoakLegResult legTear = RunSoakLeg(optTear, {}, env.nvMon, env.cfgPath);
				const double elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
				AssertLegHealthy(optTear.name, legTear, 0u, false);
				Assert::AreEqual(0, legTear.exactTokens.orderError, L"Phase 10c: OrderedPublishGate order_error > 0");
				Assert::IsTrue(elapsedMs < 18000.0, L"Phase 10c: rapid generation tears stalled/hung");
			}

			// 10d (DELTA-BLOCKER-4): 4K non-zero-jerk sinusoidal pan with independent subframe displacement proof!
			// Sinusoidal pan x(t) = 320 + 24*t + 46*sin(2*pi*t/16) has peak LOO innovation 1.366 px — strictly
			// inside Pod 1 HIGH-2's 4K-vs-1080p noise floor window (0.75, 1.84) px! Captures consecutive subframes
			// of the SAME source frame via subVsyncCapturePairAtFrames and verifies the independent refresh-derived
			// displacement law |(m1 - m0) - alphaStep * d_k| <= 0.35 px vs an in-test unwarped negative control!
			{
				// M5: Generator invariant check (verifies synthetic sinusoidal stimulus places peak LOO innovation
				// inside Pod 1 HIGH-2's (0.75, 1.84) px window; the live in-test negative control is legNeg below).
				const double looPeak = SinusoidalPanLooInnovationPx(16);
				Assert::IsTrue(looPeak > 0.75 && looPeak < 1.84,
					WideOf("Phase 10d DELTA-BLOCKER-4: sinusoidal LOO innovation=" + std::to_string(looPeak) +
						" px outside Pod 1 HIGH-2 (0.75, 1.84) px window").c_str());

				auto runSinusoidalPanLeg = [&](const std::string& tag, const SoakProfileSections& sec) -> SoakLegResult {
					SoakLegOptions opt;
					opt.name = tag;
					opt.useSections = true;
					opt.sections = sec;
					opt.width = 3840; opt.height = 2160;
					opt.windowWidth = 3840; opt.windowHeight = 2160;
					opt.encoding = VideoFrameEncoding::P010;
					opt.rateNum = 24; opt.rateDen = 1;
					opt.framePeriodMs = 42;
					opt.totalFrames = 26; opt.warmupFrames = 6;
					opt.subVsyncCapturePairAtFrames = { 16, 20 };
					opt.onFrame = [&](int f, SoakRendererHandle&, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
						const std::vector<BYTE> frame = Build4kSinusoidalPanP010(3840, 2160, f);
						std::memcpy(slotBuf.data(), frame.data(), (std::min)(frame.size(), slotBuf.size()));
						return FrameAction{};
					};
					const SoakLegResult leg = RunSoakLeg(opt, {}, env.nvMon, env.cfgPath);
					AssertLegHealthy(tag, leg, 4u);
					return leg;
				};

				const SoakLegResult legPan = runSinusoidalPanLeg("Phase10d-4kSinusoidalPan",
					MakeProbeSec("interpolation: always\ndejudder_strength: 1.0\noptical_flow: on\noptical_flow_global: on\n"));
				const SoakLegResult legNeg = runSinusoidalPanLeg("Phase10d-4kSinusoidalPanNegOff",
					MakeProbeSec("interpolation: off\ndejudder_strength: 0\noptical_flow: off\n"));

				const double displayHz = ExactMonitorHz();
				const double deltaAlphaPerRefresh = 24.0 / displayHz;
				int pairsVerified = 0;
				for (size_t pairIdx = 0; pairIdx < 2u; ++pairIdx)
				{
					const size_t i0 = pairIdx * 2u;
					const size_t i1 = i0 + 1u;
					CapturedImage10 img0, img1;
					const CaptureVerification cv0 = VerifyCaptureJson(legPan.captureJsons[i0], 3840, 2160, &img0);
					const CaptureVerification cv1 = VerifyCaptureJson(legPan.captureJsons[i1], 3840, 2160, &img1);
					Assert::IsTrue(cv0.valid && cv1.valid, L"Phase 10d: invalid 4K sinusoidal pan subframe capture");
					Assert::AreEqual(cv0.sourceFrameCounter, cv1.sourceFrameCounter,
						L"Phase 10d DELTA-BLOCKER-4: consecutive subframe pair did not share source_frame_counter");
					Assert::IsTrue(cv0.sourceFrameCounter >= legPan.firstMainLoopSeq,
						L"Phase 10d: subframe source_frame_counter preceded main loop");

					const int k = static_cast<int>(cv0.sourceFrameCounter - legPan.firstMainLoopSeq);
					const double xK = SinusoidalPanEdgeX(static_cast<double>(k));
					const double xNext = SinusoidalPanEdgeX(static_cast<double>(k + 1));
					const double dK = SinusoidalPanDisplacementPx(k + 1);
					const RectInt strip{
						(std::max)(0, static_cast<int>(std::floor((std::min)(xK, xNext))) - 24),
						900,
						(std::min)(3840, static_cast<int>(std::ceil((std::max)(xK, xNext))) + 24),
						1260
					};
					const LumaCentroidResult e0 = MeasureLumaEdgeCentroidPx(img0, strip, false, false);
					const LumaCentroidResult e1 = MeasureLumaEdgeCentroidPx(img1, strip, false, false);
					Assert::IsTrue(e0.valid && e1.valid, L"Phase 10d: failed to measure clean-band 4K pan centroid");

					const double dtMs = (i1 < legPan.captureRenderTimesMs.size())
						? (legPan.captureRenderTimesMs[i1] - legPan.captureRenderTimesMs[i0])
						: (1000.0 / displayHz);
					const long long mRefreshes = (std::max)(1LL, std::llround(dtMs * displayHz / 1000.0));
					const double alphaStep = static_cast<double>(mRefreshes) * deltaAlphaPerRefresh;
					Assert::IsTrue(alphaStep >= 0.15 && alphaStep <= 0.85,
						WideOf("Phase 10d: unexpected subframe refresh step alphaStep=" + std::to_string(alphaStep)).c_str());

					const double measuredStep = e1.centroidPx - e0.centroidPx;
					const double expectedStep = alphaStep * dK;
					const double stepErr = std::fabs(measuredStep - expectedStep);
					Assert::IsTrue(stepErr <= 0.35,
						WideOf("Phase 10d DELTA-BLOCKER-4: subframe displacement error=" + std::to_string(stepErr) +
							" px > 0.35 px (measured=" + std::to_string(measuredStep) +
							", expected=" + std::to_string(expectedStep) + ", k=" + std::to_string(k) + ")").c_str());

					const double alpha1 = (e1.centroidPx - xK) / dK;
					Assert::IsTrue(alpha1 >= 0.15 && alpha1 <= 0.85,
						WideOf("Phase 10d DELTA-BLOCKER-4: second subframe not strictly fractional (alpha1=" +
							std::to_string(alpha1) + ")").c_str());
					++pairsVerified;
				}
				Assert::AreEqual(2, pairsVerified, L"Phase 10d: expected both subframe pairs verified");

				// In-test negative control (Rule 3): disabled interpolation holds source frame -> fails displacement law > 1.0 px!
				{
					CapturedImage10 neg0, neg1;
					const CaptureVerification cvN0 = VerifyCaptureJson(legNeg.captureJsons[0], 3840, 2160, &neg0);
					const CaptureVerification cvN1 = VerifyCaptureJson(legNeg.captureJsons[1], 3840, 2160, &neg1);
					Assert::IsTrue(cvN0.valid && cvN1.valid);
					Assert::AreEqual(cvN0.sourceFrameCounter, cvN1.sourceFrameCounter,
						L"Phase 10d negative control: consecutive captures must share source_frame_counter");
					const int kNeg = static_cast<int>(cvN0.sourceFrameCounter - legNeg.firstMainLoopSeq);
					const double xK = SinusoidalPanEdgeX(static_cast<double>(kNeg));
					const double xNext = SinusoidalPanEdgeX(static_cast<double>(kNeg + 1));
					const double dK = SinusoidalPanDisplacementPx(kNeg + 1);
					const RectInt strip{
						(std::max)(0, static_cast<int>(std::floor((std::min)(xK, xNext))) - 24),
						900,
						(std::min)(3840, static_cast<int>(std::ceil((std::max)(xK, xNext))) + 24),
						1260
					};
					const LumaCentroidResult n0 = MeasureLumaEdgeCentroidPx(neg0, strip, false, false);
					const LumaCentroidResult n1 = MeasureLumaEdgeCentroidPx(neg1, strip, false, false);
					Assert::IsTrue(n0.valid && n1.valid);
					const double negErr = std::fabs((n1.centroidPx - n0.centroidPx) - deltaAlphaPerRefresh * dK);
					Assert::IsTrue(negErr > 1.0,
						WideOf("Phase 10d DELTA-BLOCKER-4 negative control: disabled interpolation had displacement error=" +
							std::to_string(negErr) + " px (expected > 1.0 px)").c_str());
				}
			}

			// 10e (BLIND-SPOT-1): Cross-cut & post-seek Shot A (Y=900, sigma=8) -> Shot B (Y=80) <= 1 code ghost hygiene!
			{
				const SoakProfileSections kCutSec = MakeProbeSec(
					"deband_vp: on\ndetail_pulse_stabilise: on\nadaptive_downscale: on\n"
					"appearance: on\nappearance_room: cinema\n");
				const std::vector<BYTE> shotB = BuildCutPairShotAShotB(1920, 1080, 0, false, 0x10EULL);

				// Cold-start Shot B reference
				CapturedImage10 coldB;
				{
					SoakLegOptions optCold;
					optCold.name = "Phase10e-ColdShotB";
					optCold.useSections = true;
					optCold.sections = kCutSec;
					optCold.width = 1920; optCold.height = 1080;
					optCold.windowWidth = 1280; optCold.windowHeight = 720;
					optCold.encoding = VideoFrameEncoding::P010;
					optCold.totalFrames = 14; optCold.warmupFrames = 4;
					optCold.captureAtFrames = { 10 };
					const SoakLegResult legCold = RunSoakLeg(optCold, { shotB }, env.nvMon, env.cfgPath);
					AssertLegHealthy(optCold.name, legCold, 1u);
					Assert::IsTrue(VerifyCaptureJson(legCold.captureJsons[0], 1280, 720, &coldB, true).valid);
				}

				for (bool withReset : { false, true })
				{
					SoakLegOptions optCut;
					optCut.name = withReset ? "Phase10e-PostSeekResetCut" : "Phase10e-NaturalHardCut";
					optCut.useSections = true;
					optCut.sections = kCutSec;
					optCut.width = 1920; optCut.height = 1080;
					optCut.windowWidth = 1280; optCut.windowHeight = 720;
					optCut.encoding = VideoFrameEncoding::P010;
					optCut.totalFrames = 32; optCut.warmupFrames = 5;
					// SEAL2-HIGH-1: Capture pre-cut Shot A at f=16, then scan dequeue window {21..27} to match the
					// exact first dequeued post-cut Shot B frame (sourceFrameCounter >= firstMainLoopSeq + 20)!
					optCut.captureAtFrames = { 16, 21, 22, 23, 24, 25, 26, 27 };
					optCut.onFrame = [&](int f, SoakRendererHandle&, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
						const std::vector<BYTE> frame = BuildCutPairShotAShotB(1920, 1080, f, f < 20, 0x10EULL);
						std::memcpy(slotBuf.data(), frame.data(), (std::min)(frame.size(), slotBuf.size()));
						FrameAction act;
						if (withReset && f == 20)
							act.resetBefore = true;
						return act;
					};
					const SoakLegResult legCut = RunSoakLeg(optCut, {}, env.nvMon, env.cfgPath);
					AssertLegHealthy(optCut.name, legCut, optCut.captureAtFrames.size());
					CapturedImage10 shotAImg, postCutBImg;
					const CaptureVerification cvA = VerifyCaptureJson(legCut.captureJsons[0], 1280, 720, &shotAImg, true);
					Assert::IsTrue(cvA.valid && cvA.sourceFrameCounter < legCut.firstMainLoopSeq + 20u,
						WideOf(optCut.name + ": capture[0] did not match pre-cut Shot A").c_str());

					bool foundPostCutB = false;
					uint64_t matchedPostSeq = 0;
					for (size_t ci = 1u; ci < legCut.captureJsons.size(); ++ci)
					{
						CapturedImage10 candImg;
						const CaptureVerification cvB = VerifyCaptureJson(legCut.captureJsons[ci], 1280, 720, &candImg, true);
						Assert::IsTrue(cvB.valid, WideOf(optCut.name + ": invalid post-cut capture #" + std::to_string(ci)).c_str());
						if (cvB.sourceFrameCounter >= legCut.firstMainLoopSeq + 20u)
						{
							postCutBImg = std::move(candImg);
							matchedPostSeq = cvB.sourceFrameCounter;
							foundPostCutB = true;
							break;
						}
					}
					Assert::IsTrue(foundPostCutB && matchedPostSeq >= legCut.firstMainLoopSeq + 20u,
						WideOf(optCut.name + " (SEAL2-HIGH-1): no capture matched post-cut Shot B sourceFrameCounter >= firstMainLoopSeq + 20").c_str());

					const RectInt roi{ 64, 64, 1216, 656 };
					// Negative control: Shot A differs massively (> 600 codes) from Shot B!
					const DiffMetrics negADiff = MeasureMaxAbsAndMeanDiff(shotAImg, coldB, roi);
					Assert::IsTrue(negADiff.meanAbsDelta > 600.0,
						L"Phase 10e negative control: Shot A must differ from Shot B by > 600 codes");
					// Post-cut Shot B matches cold-start Shot B within <= 1 code max & <= 0.15 mean!
					const DiffMetrics ghostDiff = MeasureMaxAbsAndMeanDiff(postCutBImg, coldB, roi);
					Assert::IsTrue(ghostDiff.maxAbsCode <= 1.0 && std::fabs(ghostDiff.meanSignedDelta) <= 0.15,
						WideOf(optCut.name + ": post-cut state ghost detected (maxAbs=" + std::to_string(ghostDiff.maxAbsCode) +
							", mean=" + std::to_string(ghostDiff.meanSignedDelta) + ")").c_str());
				}
			}
		}

		// =========================================================================
		// PHASE 11 — Complete Per-Module Silent-Bypass & Bit-Exact Revert Matrix
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Phase11_PerModuleSilentBypassAndBitExactRevertMatrix)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Phase11_PerModuleSilentBypassAndBitExactRevertMatrix)
		{
			const char* const kTestName = "Phase11_PerModuleSilentBypassAndBitExactRevertMatrix";
			FootageSessionEnv env;
			if (!env.Initialize(kTestName, "vp-soak-p11"))
				return;

			const RealClip::Clip* clip24 = FindManifestClipOrSkip(env.manifest, kTestName, { "tos_24p_3min" }, 32);
			if (!clip24)
				return;
			std::string decErr;
			std::vector<std::vector<BYTE>> cinemaPool;
			Assert::IsTrue(DecodeClipFramesEx(env.manifest, *clip24, 1920, 1080, VideoFrameEncoding::P010, 12, false, cinemaPool, decErr),
				WideOf("Phase 11: cinema clip decode failed: " + decErr).c_str());

			const std::vector<BYTE> bandedGrain = BuildStaircaseDebandProbeP010(1920, 1080, 24);
			const std::vector<BYTE> texturedGrain = BuildGrainAndEdgeFrameP010(1920, 1080, 0x1109ULL, 3.5, 2.5, 420, 76);
			const std::vector<BYTE> limitedCrush = BuildLimitedRangeCrushProbeP010(1920, 1080);
			const std::vector<BYTE> chromaEdge = BuildChromaEdgeProbeP010(1920, 1080, ChromaSitingKind::Left, false);
			const std::vector<BYTE> pqFrame = BuildPqGreyscalePatchFrameP010(1920, 1080, { 10, 50, 100, 203, 400, 700, 1000 });
			const std::vector<BYTE> anaBox = BuildAnamorphicBoxP010(1920, 1080, 120, 120, 140, 140);
			const std::vector<BYTE> extTile = BuildExtendedRangeTileGrid256x256(1920, 1080, 0, false, 64, 64);
			const std::vector<BYTE> ledHighlightFrame = BuildAsymmetricHighlightGrainP010(1920, 1080, 0x1120ULL, 0, 0, 1920, 1080);
			DvTunnelSpec dvSpec;
			dvSpec.encoding = VideoFrameEncoding::R210;
			dvSpec.pqGreyscalePatches = true;
			dvSpec.includeL5 = true;
			dvSpec.includeL8 = true;
			const std::vector<BYTE> dvR210 = BuildDvTunnelFrame(dvSpec);
			DvTunnelSpec dvBandSpec;
			dvBandSpec.encoding = VideoFrameEncoding::R210;
			dvBandSpec.bandedIptStaircase = true;
			dvBandSpec.includeL5 = true;
			dvBandSpec.l5TopBottom = 140;
			const std::vector<BYTE> dvBandedR210 = BuildDvTunnelFrame(dvBandSpec);

			// BLOCKER-2: Real synthetic non-identity .cube 3D LUT for OutputCalibrationLut (Row 21).
			const std::string p11CubePath = env.shotsFolder->Path() + "\\p11-soak-cal.cube";
			{
				std::ofstream fc(p11CubePath, std::ios::trunc);
				fc << BuildSyntheticNonIdentityCubeLutText(17);
			}

			// H2 / DELTA-HIGH-1: Verify InputSignal (Row 2) GUI-side HdrInferenceTracker state machine
			// (per input.signal/README.md, HdrInferenceTracker runs on the GUI thread, not inside IVideoRenderer;
			// the live renderer DLL's hdr_inference parsing/fingerprinting AND live source_range/resync_event
			// execution are verified directly in the InputSignal probe row below!).
			{
				HdrInferenceSignal sig;
				sig.enabled = true;
				sig.valid = true;
				sig.colorspace = ColorSpace::BT_2020;
				sig.eotf = EOTF::UNKNOWN;
				sig.hdrInfoFrame = false;
				sig.bitDepth = 10;
				sig.signalKey = 1;
				const HdrInferenceEligibility vpElig = EvaluateHdrInferenceEligibility(sig);
				const HdrInferenceEligibility origElig = EvaluateOriginalNewLldvEligibility(sig);
				Assert::IsTrue(vpElig.eligible, L"Phase 11 InputSignal: VP HDR inference must qualify 10-bit BT.2020 EOTF::UNKNOWN");
				Assert::IsFalse(origElig.eligible, L"Phase 11 InputSignal negative control: Bill original heuristic must not qualify EOTF::UNKNOWN");

				HdrInferenceTracker vpTracker, origTracker;
				HdrInferenceOptions vpOpts, origOpts;
				vpOpts.originalHeuristic = false;
				origOpts.originalHeuristic = true;
				vpTracker.SetOptions(vpOpts);
				origTracker.SetOptions(origOpts);
				vpTracker.OnSignal(sig, 0);
				origTracker.OnSignal(sig, 0);
				Assert::IsTrue(vpTracker.State() == HdrInferenceState::Waiting,
					L"Phase 11 InputSignal: VP tracker must enter Waiting on ambiguous BT.2020 EOTF::UNKNOWN");
				Assert::IsTrue(origTracker.State() == HdrInferenceState::NotEligible,
					L"Phase 11 InputSignal negative control: original tracker must reject EOTF::UNKNOWN");
				const HdrInferenceUpdate vpConfirm = vpTracker.OnTick(vpOpts.confirmMs + 50);
				const HdrInferenceUpdate origConfirm = origTracker.OnTick(origOpts.confirmMs + 50);
				Assert::IsTrue(vpConfirm.event == HdrInferenceEvent::Inferred && vpTracker.IsInferredPq(),
					L"Phase 11 InputSignal: VP tracker must confirm InferredPq after confirmMs");
				Assert::IsFalse(origConfirm.effectiveChanged || origTracker.IsInferredPq(),
					L"Phase 11 InputSignal negative control: original tracker must never infer PQ on EOTF::UNKNOWN");

				const std::string cfgVpPath = env.shotsFolder->Path() + "\\p11-hdr-vp.cfg";
				const std::string cfgOrigPath = env.shotsFolder->Path() + "\\p11-hdr-orig.cfg";
				{
					std::ofstream f1(cfgVpPath, std::ios::trunc);
					f1 << "[general]\nnewlldv: true\n[vpv]\nhdr_inference: vp\n";
					std::ofstream f2(cfgOrigPath, std::ios::trunc);
					f2 << "[general]\nnewlldv: true\n[vpv]\nhdr_inference: original\n";
				}
				ConfigFile cVp, cOrig;
				Assert::IsTrue(cVp.Load(cfgVpPath) && cOrig.Load(cfgOrigPath));
				Assert::IsTrue(HdrInferenceChoice::FromConfig(cVp).effective == HdrInferenceChoice::Mode::Vp);
				Assert::IsTrue(HdrInferenceChoice::FromConfig(cOrig).effective == HdrInferenceChoice::Mode::Original);
			}

			auto meanCh10 = [](const CapturedImage10& im, const RectInt& r, int ch) -> double {
				double sum = 0.0;
				int n = 0;
				for (int y = r.y0; y < r.y1; ++y)
					for (int x = r.x0; x < r.x1; ++x)
					{
						sum += static_cast<double>(im.At(x, y, ch));
						++n;
					}
				return n > 0 ? sum / static_cast<double>(n) : 0.0;
			};

			const auto& probes = DefaultModuleProbes();
			int wiredVerified = 0;
			int placeholderVerified = 0;

			for (const SoakModuleProbe& probe : probes)
			{
				const PipelineSlots::Info& info = PipelineSlots::Get(probe.slotId);
				const bool slotBuilt = (info.status != PipelineSlots::Status::Placeholder);
				const bool entranceWired = !probe.isEntranceStage ||
					EntranceSegment::Wired(EntranceSegment::StageFor(probe.slotId));
				const bool activeWired = slotBuilt && entranceWired;

				const bool isDv = (probe.signal == ProbeSignalKind::DvTunnelR210);
				const bool isPq = (probe.signal == ProbeSignalKind::HdrPq);
				const bool isPan = (probe.signal == ProbeSignalKind::PanMotion);
				const bool isInputSignal = (probe.slotId == PipelineSlots::Id::InputSignal);
				const bool isQueueTiming = (probe.slotId == PipelineSlots::Id::InputQueueTiming);
				const bool isSourceAnalysis = (probe.slotId == PipelineSlots::Id::InputSourceAnalysis);
				const bool isDmPre = (probe.slotId == PipelineSlots::Id::ColourDmPre);
				const bool isAppearance = (probe.slotId == PipelineSlots::Id::ColourAppearance);
				const bool isRoute4k = (probe.slotId == PipelineSlots::Id::ScalingRoute4k);
				const bool isCalLut = (probe.slotId == PipelineSlots::Id::OutputCalibrationLut);
				const bool isLedMeasure = (probe.slotId == PipelineSlots::Id::DriveLedMeasure);
				const bool isLedComp = (probe.slotId == PipelineSlots::Id::DriveLedCompensation);

				// H1 & BLOCKER-2: Every non-pan probe runs on a single static deterministic frame so VSync timing
				// cannot create +-1 frame index drift; PanMotion probes run deterministic generated sinusoidal pan!
				std::vector<std::vector<BYTE>> singlePool;
				if (isLedMeasure) singlePool = { ledHighlightFrame };
				else if (isDmPre) singlePool = { dvBandedR210 };
				else if (probe.signal == ProbeSignalKind::BandedGrain) singlePool = { bandedGrain };
				else if (probe.signal == ProbeSignalKind::TexturedGrain) singlePool = { texturedGrain };
				else if (probe.signal == ProbeSignalKind::LimitedRangeCrush) singlePool = { limitedCrush };
				else if (probe.signal == ProbeSignalKind::SharpChromaEdge) singlePool = { chromaEdge };
				else if (probe.signal == ProbeSignalKind::HdrPq) singlePool = { pqFrame };
				else if (probe.signal == ProbeSignalKind::DvTunnelR210) singlePool = { dvR210 };
				else if (probe.signal == ProbeSignalKind::AnamorphicBox) singlePool = { anaBox };
				else if (probe.signal == ProbeSignalKind::ExtendedRangeTile) singlePool = { extTile };
				else if (!isPan) singlePool = { cinemaPool[0] };

				// H2: For InputSignal, prove the live renderer DLL itself parses, dumps, and fingerprints
				// [vpv] hdr_inference on the exact Phase 11 ON/OFF probe configurations AND with hdr_inference isolated!
				if (isInputSignal)
				{
					const std::string sigOnCfg = env.shotsFolder->Path() + "\\p11-input-signal-on.cfg";
					const std::string sigOffCfg = env.shotsFolder->Path() + "\\p11-input-signal-off.cfg";
					const std::string sigVpIsoCfg = env.shotsFolder->Path() + "\\p11-input-signal-vp-iso.cfg";
					SoakProfileSections vpIsolatedSec = probe.sectionsOff;
					vpIsolatedSec.vpv = "hdr_inference: vp\nresync_event: off\n";
					{
						std::ofstream fOn(sigOnCfg, std::ios::trunc);
						fOn << probe.sectionsOn.Build("gpu", false);
						std::ofstream fOff(sigOffCfg, std::ios::trunc);
						fOff << probe.sectionsOff.Build("gpu", false);
						std::ofstream fIso(sigVpIsoCfg, std::ios::trunc);
						fIso << vpIsolatedSec.Build("gpu", false);
					}
					std::string dumpOn, fpOn, dumpOff, fpOff, dumpVpIso, fpVpIso;
					DescribeRendererSettingsViaDll("", sigOnCfg, dumpOn, fpOn);
					DescribeRendererSettingsViaDll("", sigOffCfg, dumpOff, fpOff);
					DescribeRendererSettingsViaDll("", sigVpIsoCfg, dumpVpIso, fpVpIso);
					auto extractSettingLine = [](const std::string& dump, const char* key) -> std::string {
						const std::string needle = std::string("\n") + key + "=";
						const size_t at = dump.find(needle);
						if (at == std::string::npos) return "(missing)";
						const size_t start = at + needle.size();
						const size_t end = dump.find_first_of("\r\n", start);
						return dump.substr(start, end == std::string::npos ? std::string::npos : end - start);
					};
					Assert::AreEqual(std::string("vp"), extractSettingLine(dumpOn, "hdr_inference"),
						L"Phase 11 InputSignal (H2): renderer DLL did not dump hdr_inference=vp on ON config");
					Assert::AreEqual(std::string("original"), extractSettingLine(dumpOff, "hdr_inference"),
						L"Phase 11 InputSignal (H2): renderer DLL did not dump hdr_inference=original on OFF config");
					Assert::AreEqual(std::string("vp"), extractSettingLine(dumpVpIso, "hdr_inference"),
						L"Phase 11 InputSignal (H2): renderer DLL did not dump hdr_inference=vp on isolated config");
					// MEDIUM-1: Compare fingerprint with ONLY hdr_inference changed (identical source_range & resync_event)!
					Assert::AreNotEqual(fpVpIso, fpOff,
						L"Phase 11 InputSignal (H2): isolated hdr_inference=vp vs original produced identical settings fingerprint");
				}

				// BLOCKER-2: ScalingRoute4k MUST run at 3840x2160 window target so Route4k::Plan activates (1920 -> 3840)!
				const int winW = isRoute4k ? 3840
					: ((probe.slotId == PipelineSlots::Id::ScalingOutput || isLedMeasure) ? 1280 : 1920);
				const int winH = isRoute4k ? 2160
					: ((probe.slotId == PipelineSlots::Id::ScalingOutput || isLedMeasure) ? 720 : 1080);

				std::unique_ptr<LoopbackBarcoProjector> barco;
				if (probe.needsLoopbackProjector)
					barco.reset(new LoopbackBarcoProjector());

				auto runProbeState = [&](const char* phaseTag, const SoakProfileSections& baseSec, bool isOnLeg) -> SoakLegResult {
					SoakProfileSections sec = baseSec;
					if (isCalLut)
					{
						sec.color +=
							"calibration_lut_enabled: true\n"
							"calibration_lut_bt709: " + p11CubePath + "\n"
							"calibration_lut_p3_d65: " + p11CubePath + "\n"
							"calibration_lut_bt2020: " + p11CubePath + "\n";
					}

					SoakLegOptions opt;
					opt.name = std::string("Phase11-") + probe.slotName + "-" + phaseTag;
					opt.useSections = true;
					opt.sections = sec;
					opt.includeDefaultSkeleton = !(isInputSignal || isSourceAnalysis);
					opt.capturePath = (isDv && probe.slotId != PipelineSlots::Id::InputCapture) ? "standard" : "gpu";
					if (probe.slotId == PipelineSlots::Id::InputCapture)
						opt.capturePath = isOnLeg ? "gpu" : "standard";
					opt.width = 1920; opt.height = 1080;
					opt.windowWidth = winW; opt.windowHeight = winH;
					opt.encoding = isDv ? VideoFrameEncoding::R210 : VideoFrameEncoding::P010;
					opt.eotf = isPq ? EOTF::PQ : EOTF::SDR;
					opt.colorspace = isPq ? ColorSpace::BT_2020 : ColorSpace::REC_709;
					opt.dolbyVisionTunnel = isDv;

					if (isPan)
					{
						opt.rateNum = 24; opt.rateDen = 1;
						opt.framePeriodMs = 42;
						opt.totalFrames = 22; opt.warmupFrames = 6;
						opt.subVsyncCapturePairAtFrames = { 16 };
						opt.onFrame = [](int f, SoakRendererHandle&, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
							const std::vector<BYTE> frame = Build4kSinusoidalPanP010(1920, 1080, f, 160.0, 18.0, 24.0, 16.0);
							std::memcpy(slotBuf.data(), frame.data(), (std::min)(frame.size(), slotBuf.size()));
							return FrameAction{};
						};
					}
					else if (isQueueTiming)
					{
						opt.rateNum = 24000; opt.rateDen = 1001;
						opt.framePeriodMs = 42;
						opt.totalFrames = 24; opt.warmupFrames = 6;
						opt.latencySampleStride = 2;
						opt.queueCapacity = 10;
						opt.queueStartupPolicy = isOnLeg ? 4u : 1u;
						opt.queueSteadyPolicy = isOnLeg ? 4u : 1u;
						opt.queueDelayBudgetMs = isOnLeg ? 80 : 0;
						opt.captureAtFrames = { 18 };
					}
					else if (isAppearance)
					{
						opt.totalFrames = 16; opt.warmupFrames = 4;
						opt.captureAtFrames = { 12 };
						opt.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
							std::memcpy(slotBuf.data(), pqFrame.data(), (std::min)(pqFrame.size(), slotBuf.size()));
							VpvCalls::SetAmbientLux(h.extension, 85.0, true, static_cast<double>(f) * 0.04);
							return FrameAction{};
						};
					}
					else if (probe.slotId == PipelineSlots::Id::OutputPresentation)
					{
						// TD-42: Drive 23.976p fractional cadence (~42 ms source period on a 60 Hz+ display)
						// so cadenceRepeat arms RepeatRenderReuse and produces reused > 0.
						opt.rateNum = 24000; opt.rateDen = 1001;
						opt.framePeriodMs = 42;
						opt.totalFrames = 24; opt.warmupFrames = 6;
						opt.captureAtFrames = { 18 };
					}
					else
					{
						const bool longerWarmup = probe.needsLoopbackProjector || isDmPre;
						opt.totalFrames = longerWarmup ? 24 : 14;
						opt.warmupFrames = longerWarmup ? 8 : 4;
						opt.captureAtFrames = { longerWarmup ? 20 : 11 };
					}

					const size_t expectedCaps = isPan ? 2u : 1u;
					const SoakLegResult leg = RunSoakLeg(opt, isPan ? std::vector<std::vector<BYTE>>{} : singlePool, env.nvMon, env.cfgPath);
					AssertLegHealthy(opt.name, leg, expectedCaps);
					return leg;
				};

				const SoakLegResult legOff = runProbeState("OFF", probe.sectionsOff, false);
				if (barco) barco->ClearRecordedCommands();
				const SoakLegResult legOn = runProbeState("ON", probe.sectionsOn, true);
				const size_t lpwOnCount = barco ? barco->LpwCommandCount() : 0u;
				const SoakLegResult legRev = runProbeState("REVERT", probe.sectionsOff, false);

				// LOW-1 & MUST-3: Always verify explicit (winW, winH) capture geometry on every probe leg!
				CapturedImage10 imgOff, imgOn;
				const CaptureVerification cvOff = VerifyCaptureJson(legOff.captureJsons[0], winW, winH, &imgOff);
				const CaptureVerification cvOn = VerifyCaptureJson(legOn.captureJsons[0], winW, winH, &imgOn);
				const CaptureVerification cvRev = VerifyCaptureJson(legRev.captureJsons[0], winW, winH);
				Assert::IsTrue(cvOff.valid && cvOn.valid && cvRev.valid,
					WideOf(std::string("Phase 11 ") + probe.slotName + ": invalid capture output").c_str());
				const std::string& shaOff = cvOff.sha256;
				const std::string& shaOn = cvOn.sha256;
				const std::string& shaRev = cvRev.sha256;

				if (!activeWired)
				{
					// MUST-1: Unwired placeholder MUST be byte-identical zero-cost pass-through!
					Assert::AreEqual(shaOff, shaOn,
						WideOf(std::string("Phase 11 unwired placeholder ") + probe.slotName + " altered pixels").c_str());
					++placeholderVerified;
				}
				else
				{
					// H1 & H2: Explicit directional per-module verification for EVERY SINGLE ONE of the 24 slots
					// (ZERO vacuous generic statusChanged fall-through!).
					if (probe.slotId == PipelineSlots::Id::InputCapture)
					{
						Assert::IsTrue(LogContains(legOn.log, "Dolby Vision RGB tunnel: picture unpacked on the GPU"),
							L"Phase 11 InputCapture: dv_tunnel_gpu_unpack=on did not log GPU unpack");
						Assert::IsFalse(LogContains(legOff.log, "Dolby Vision RGB tunnel: picture unpacked on the GPU"),
							L"Phase 11 InputCapture negative control: dv_tunnel_gpu_unpack=off unexpectedly logged GPU unpack");
						Assert::AreEqual(shaOff, shaOn,
							L"Phase 11 InputCapture: GPU DV unpack diverged from CPU unpack");
					}
					else if (isInputSignal)
					{
						// H2: Verify live renderer-executed input.signal controls:
						// (1) resync_event=on emits structured resync status vs absent on resync_event=off;
						// (2) source_range=full vs limited shifts black (Y=64) up > 40 codes & white (Y=940) down > 40 codes!
						const auto vpOn = VpStatusText::ReadRendererModule<char>(legOn.vpModuleStatus);
						const auto vpOff = VpStatusText::ReadRendererModule<char>(legOff.vpModuleStatus);
						Assert::IsTrue(vpOn.resync.Shown() && !vpOff.resync.Shown(),
							WideOf("Phase 11 InputSignal (H2): resync status mismatch (on='" + vpOn.resync.text +
								"', off='" + vpOff.resync.text + "')").c_str());
						const int colW = 1920 / 16;
						const double c64Off = MeasureMeanLuma10(imgOff, { 16, 200, colW - 16, 880 }, false);
						const double c64On = MeasureMeanLuma10(imgOn, { 16, 200, colW - 16, 880 }, false);
						const double c940Off = MeasureMeanLuma10(imgOff, { 15 * colW + 16, 200, 16 * colW - 16, 880 }, false);
						const double c940On = MeasureMeanLuma10(imgOn, { 15 * colW + 16, 200, 16 * colW - 16, 880 }, false);
						Assert::IsTrue(c64On > c64Off + 40.0 && c940On < c940Off - 40.0,
							WideOf("Phase 11 InputSignal (H2): source_range full vs limited did not shift black/white endpoints "
								"(c64 " + std::to_string(c64Off) + "->" + std::to_string(c64On) +
								", c940 " + std::to_string(c940Off) + "->" + std::to_string(c940On) + ")").c_str());
					}
					else if (isQueueTiming)
					{
						Assert::IsTrue(!legOn.latencySamples.empty() && !legOff.latencySamples.empty(),
							L"Phase 11 InputQueueTiming (H1): missing latency/queue telemetry");
						// P-LATENCY L1: latency and queue depth are taken from the same fresh gauge samples only.
						// R1-B1: both windows must be stall-free (a stale sample fails as a render stall), never filtered.
						std::vector<double> latOn, latOff, qOn, qOff;
						for (const LatencySample& s : RequireStallFreeLatencyWindow(legOn.latencySamples, kLatencyWindowPhase11QueueTimingOn, probe.slotName))
						{
							latOn.push_back(s.exitLatencyMs);
							qOn.push_back(static_cast<double>(s.queueDepth));
						}
						for (const LatencySample& s : RequireStallFreeLatencyWindow(legOff.latencySamples, kLatencyWindowPhase11QueueTimingOff, probe.slotName))
						{
							latOff.push_back(s.exitLatencyMs);
							qOff.push_back(static_cast<double>(s.queueDepth));
						}
						const double medLatOn = ComputeTimingStats(latOn).p50;
						const double medLatOff = ComputeTimingStats(latOff).p50;
						const double medQOn = ComputeTimingStats(qOn).p50;
						const double medQOff = ComputeTimingStats(qOff).p50;
						Assert::IsTrue(medQOn > medQOff && medLatOn > medLatOff + 20.0,
							WideOf("Phase 11 InputQueueTiming (H1): target_latency_ms=80 did not raise queue depth/latency "
								"(q " + std::to_string(medQOff) + "->" + std::to_string(medQOn) +
								", lat " + std::to_string(medLatOff) + "->" + std::to_string(medLatOn) + " ms)").c_str());
					}
					else if (isSourceAnalysis)
					{
						Assert::IsTrue(legOn.sourceStatus.find("source_resolution auto") != std::string::npos,
							WideOf("Phase 11 InputSourceAnalysis (H1): ON missing 'source_resolution auto': " + legOn.sourceStatus).c_str());
						Assert::IsTrue(legOff.sourceStatus.find("source_resolution native") != std::string::npos &&
							legRev.sourceStatus.find("source_resolution native") != std::string::npos,
							WideOf("Phase 11 InputSourceAnalysis (H1): OFF/REVERT missing 'source_resolution native': " + legOff.sourceStatus).c_str());
					}
					else if (probe.slotId == PipelineSlots::Id::MotionEstimation ||
						probe.slotId == PipelineSlots::Id::MotionConsumers)
					{
						auto measurePairShiftPx = [&](const SoakLegResult& leg, const char* tag) -> double {
							CapturedImage10 p0, p1;
							const CaptureVerification c0 = VerifyCaptureJson(leg.captureJsons[0], winW, winH, &p0);
							const CaptureVerification c1 = VerifyCaptureJson(leg.captureJsons[1], winW, winH, &p1);
							Assert::IsTrue(c0.valid && c1.valid, WideOf(std::string("Phase 11 ") + tag + ": invalid pan subframe capture").c_str());
							Assert::AreEqual(c0.sourceFrameCounter, c1.sourceFrameCounter,
								WideOf(std::string("Phase 11 ") + tag + ": subframe pair did not share source_frame_counter").c_str());
							const int k = static_cast<int>(c0.sourceFrameCounter - leg.firstMainLoopSeq);
							const double xK = SinusoidalPanEdgeX(static_cast<double>(k), 160.0, 18.0, 24.0, 16.0);
							const double xN = SinusoidalPanEdgeX(static_cast<double>(k + 1), 160.0, 18.0, 24.0, 16.0);
							const RectInt strip{
								(std::max)(0, static_cast<int>(std::floor((std::min)(xK, xN))) - 24),
								450,
								(std::min)(1920, static_cast<int>(std::ceil((std::max)(xK, xN))) + 24),
								630
							};
							const LumaCentroidResult e0 = MeasureLumaEdgeCentroidPx(p0, strip, false, false);
							const LumaCentroidResult e1 = MeasureLumaEdgeCentroidPx(p1, strip, false, false);
							Assert::IsTrue(e0.valid && e1.valid, WideOf(std::string("Phase 11 ") + tag + ": centroid measurement failed").c_str());
							return std::fabs(e1.centroidPx - e0.centroidPx);
						};
						if (probe.slotId == PipelineSlots::Id::MotionEstimation)
						{
							Assert::IsTrue(legOn.dejudderStatus.find(", motion: ") != std::string::npos,
								WideOf("Phase 11 MotionEstimation (H1): ON dejudderStatus missing ', motion: ': " + legOn.dejudderStatus).c_str());
							Assert::IsTrue(legOff.dejudderStatus.find(", motion: ") == std::string::npos &&
								legRev.dejudderStatus.find(", motion: ") == std::string::npos,
								WideOf("Phase 11 MotionEstimation (H1): OFF/REVERT unexpectedly reported ', motion: '").c_str());
						}
						const double shiftOn = measurePairShiftPx(legOn, probe.slotName);
						const double shiftOff = measurePairShiftPx(legOff, probe.slotName);
						const double shiftRev = measurePairShiftPx(legRev, probe.slotName);
						Assert::IsTrue(shiftOn > 1.0 && shiftOff <= 0.25 && shiftRev <= 0.25,
							WideOf(std::string("Phase 11 ") + probe.slotName + " (H1): subframe pan shift violated law "
								"(on=" + std::to_string(shiftOn) + ", off=" + std::to_string(shiftOff) +
								", rev=" + std::to_string(shiftRev) + " px)").c_str());
					}
					else if (probe.slotId == PipelineSlots::Id::ScalingRebase)
					{
						Assert::IsTrue(legOn.sourceStatus.find("source_resolution 720") != std::string::npos,
							WideOf("Phase 11 ScalingRebase (H1): ON missing 'source_resolution 720': " + legOn.sourceStatus).c_str());
						Assert::AreNotEqual(shaOff, shaOn, L"Phase 11 ScalingRebase (H1): 720p rebase did not alter pixels");
						const DiffMetrics d = MeasureMaxAbsAndMeanDiff(imgOn, imgOff, { 120, 120, 1800, 960 });
						Assert::IsTrue(d.maxAbsCode >= 2.0,
							WideOf("Phase 11 ScalingRebase (H1): pixel delta too small (" + std::to_string(d.maxAbsCode) + ")").c_str());
					}
					else if (probe.slotId == PipelineSlots::Id::RepairDeband)
					{
						const DebandStepResult dOff = MeasureDebandStepMetrics(imgOff, { 120, 120, 1800, 640 }, 24, { 900, 780, 1020, 980 }, false);
						const DebandStepResult dOn = MeasureDebandStepMetrics(imgOn, { 120, 120, 1800, 640 }, 24, { 900, 780, 1020, 980 }, false);
						const double redY = MeasureDebandStepReduction(dOff.stepY, dOn.stepY);
						Assert::IsTrue(redY >= 0.45,
							WideOf("Phase 11 RepairDeband: directional step reduction=" + std::to_string(redY) + " < 0.45").c_str());
					}
					else if (isDmPre)
					{
						// H1: Verify exact DmPreDeband::Decide log lines and active debanding on 8-bit-quantized IPT staircase!
						Assert::IsTrue(LogContains(legOff.log, "DV deband: off (setting off)"),
							L"Phase 11 ColourDmPre (H1): OFF leg did not log 'DV deband: off (setting off)'");
						const bool dmPreActive = LogContains(legOn.log, "DV deband: active (");
						Assert::IsTrue(dmPreActive,
							WideOf("Phase 11 ColourDmPre (H1): ON leg did not engage active DV deband on 8-bit IPT staircase\n" + LogTail(legOn.log)).c_str());
						Assert::AreNotEqual(shaOff, shaOn,
							L"Phase 11 ColourDmPre (H1): active DV deband produced identical pixels to OFF");
					}
					else if (probe.slotId == PipelineSlots::Id::RepairTextureRestore)
					{
						Assert::AreNotEqual(shaOff, shaOn,
							L"Phase 11 RepairTextureRestore (H1): texture_restore=statistical produced identical pixels to OFF");
						const GrainMetrics gOff = MeasureHighPassGrainStd(imgOff, { 200, 160, 1720, 920 }, false);
						const GrainMetrics gOn = MeasureHighPassGrainStd(imgOn, { 200, 160, 1720, 920 }, false);
						Assert::IsTrue(gOff.sigmaY > 0.5 && gOn.sigmaY >= 0.85 * gOff.sigmaY,
							L"Phase 11 RepairTextureRestore (H1): texture/grain collapsed under texture_restore");
					}
					else if (isRoute4k)
					{
						Assert::AreNotEqual(shaOff, shaOn,
							L"Phase 11 ScalingRoute4k (H1): upscale_route=always_4k produced identical pixels to OFF");
						const int rx = static_cast<int>(winW * 0.90);
						const CentroidResult cOn = MeasureEdgeCentroidOffsetPx(imgOn, { rx - 32, 160, rx + 32, 640 }, false, false);
						Assert::IsTrue(cOn.valid && cOn.cbOffsetPx <= 0.15 && cOn.crOffsetPx <= 0.15,
							L"Phase 11 ScalingRoute4k (H1): chroma alignment drifted > 0.15 px");
					}
					else if (probe.slotId == PipelineSlots::Id::ScalingChromaUpscale)
					{
						Assert::AreNotEqual(shaOff, shaOn,
							L"Phase 11 ScalingChromaUpscale (H1): chroma_upscale_vp=cfl produced identical pixels to OFF");
						const DiffMetrics d = MeasureMaxAbsAndMeanDiff(imgOn, imgOff, { 880, 160, 1040, 640 });
						Assert::IsTrue(d.maxAbsCode >= 1.0,
							L"Phase 11 ScalingChromaUpscale (H1): CfL chroma edge showed zero pixel change");
					}
					else if (probe.slotId == PipelineSlots::Id::ScalingGeometry)
					{
						Assert::AreEqual(0, MeasureMaxRgbCode10(imgOn, { 0, 0, 48, 1080 }),
							L"Phase 11 ScalingGeometry: blank_left=48 not applied");
						const BoxFwhmResult fwhm = MeasureBoxFwhmAspect(imgOn, { 640, 240, 1280, 840 }, false);
						Assert::IsTrue(fwhm.valid && std::fabs((fwhm.heightOverWidth / 1.3333333) - 1.0) <= 0.02,
							L"Phase 11 ScalingGeometry: anamorphic 1.3333x aspect error > 2%");
					}
					else if (probe.slotId == PipelineSlots::Id::ScalingOutput)
					{
						Assert::AreNotEqual(shaOff, shaOn,
							L"Phase 11 ScalingOutput (H1): adaptive_downscale=on produced identical pixels to OFF");
						const DiffMetrics d = MeasureMaxAbsAndMeanDiff(imgOn, imgOff, { 100, 100, 1180, 620 });
						Assert::IsTrue(d.maxAbsCode >= 1.0,
							L"Phase 11 ScalingOutput (H1): adaptive downscale had zero pixel difference");
					}
					else if (probe.slotId == PipelineSlots::Id::ColourDmCurve)
					{
						Assert::AreNotEqual(shaOff, shaOn,
							L"Phase 11 ColourDmCurve (H1): dv_tone_mapping dolby_style vs libplacebo produced identical pixels");
						const DiffMetrics d = MeasureMaxAbsAndMeanDiff(imgOn, imgOff, { 120, 180, 1800, 900 });
						Assert::IsTrue(d.meanAbsDelta >= 1.0,
							WideOf("Phase 11 ColourDmCurve (H1): mean curve delta too small (" + std::to_string(d.meanAbsDelta) + ")").c_str());
						const int colW = 1920 / 7;
						double prevCol = -1.0;
						for (int c = 0; c < 7; ++c)
						{
							const double m = MeasureMeanLuma10(imgOn, { c * colW + 24, 220, (c + 1) * colW - 24, 860 }, true);
							if (prevCol >= 0.0)
								Assert::IsTrue(m >= prevCol - 2.0, L"Phase 11 ColourDmCurve (H1): non-monotonic DV tone curve");
							prevCol = m;
						}
					}
					else if (probe.slotId == PipelineSlots::Id::ColourExtendedRange)
					{
						Assert::IsTrue(UpperOf(cvOn.actualDxgiEncoding).find("STUDIO_") != std::string::npos &&
							UpperOf(cvOff.actualDxgiEncoding).find("STUDIO_") != std::string::npos,
							WideOf("Phase 11 ColourExtendedRange: output_range=limited did not resolve to STUDIO_* encoding (on=" +
								cvOn.actualDxgiEncoding + ", off=" + cvOff.actualDxgiEncoding + ")").c_str());
						const TileGridSamples sOn = SampleTileGrid256x256(imgOn, 64, 64, false);
						const TileGridSamples sOff = SampleTileGrid256x256(imgOff, 64, 64, false);
						Assert::IsTrue(sOn.meanY[1010] > sOn.meanY[940] + 5.0 &&
							std::fabs(sOff.meanY[1010] - sOff.meanY[940]) <= 2.0,
							L"Phase 11 ColourExtendedRange: WTW excursion not preserved on ON vs clipped on OFF");
					}
					else if (probe.slotId == PipelineSlots::Id::ColourSdrToneShape)
					{
						Assert::AreNotEqual(shaOff, shaOn,
							L"Phase 11 ColourSdrToneShape (H1): sdr_tone_shape=knee produced identical pixels to OFF");
						const TileGridSamples sOn = SampleTileGrid256x256(imgOn, 64, 64, false);
						const TileGridSamples sOff = SampleTileGrid256x256(imgOff, 64, 64, false);
						const C0ContinuityResult c0 = CheckC0TileGridSecantContinuity(sOn.meanY, 64, 1021);
						Assert::IsTrue(c0.passed,
							WideOf("Phase 11 ColourSdrToneShape (H1): C0 cliff at c=" + std::to_string(c0.worstCode)).c_str());
						Assert::IsTrue(std::fabs(sOn.meanY[900] - sOff.meanY[900]) >= 2.0 && sOn.meanY[64] >= 0.0,
							L"Phase 11 ColourSdrToneShape (H1): highlight shoulder above 0.85 did not shape smoothly");
					}
					else if (probe.slotId == PipelineSlots::Id::ColourDmTrims)
					{
						Assert::AreNotEqual(shaOff, shaOn,
							L"Phase 11 ColourDmTrims (H1): dv_trims=on produced identical pixels to OFF");
						const RectInt midPatch{ 840, 200, 1080, 880 };
						const double midOff = MeasureMeanLuma10(imgOff, midPatch, true);
						const double midOn = MeasureMeanLuma10(imgOn, midPatch, true);
						Assert::IsTrue(std::fabs(midOn - midOff) >= 2.0,
							WideOf("Phase 11 ColourDmTrims (H1): L2/L8 trims shifted midtone by only " +
								std::to_string(std::fabs(midOn - midOff)) + " codes").c_str());
					}
					else if (isAppearance)
					{
						const auto vpOn = VpStatusText::ReadRendererModule<char>(legOn.vpModuleStatus);
						const auto vpOff = VpStatusText::ReadRendererModule<char>(legOff.vpModuleStatus);
						Assert::IsTrue(vpOn.appearance.Shown() && vpOn.appearance.text.rfind("appearance on:", 0) == 0,
							WideOf("Phase 11 ColourAppearance (H1): ON appearance status not active: '" + vpOn.appearance.text + "'").c_str());
						Assert::IsTrue(vpOff.appearance.Shown() && vpOff.appearance.text == "appearance: off",
							WideOf("Phase 11 ColourAppearance (H1): OFF appearance status not off: '" + vpOff.appearance.text + "'").c_str());
						Assert::AreNotEqual(shaOff, shaOn, L"Phase 11 ColourAppearance (H1): appearance=on produced identical pixels to OFF");
						const RectInt midPatch{ 840, 200, 1080, 880 };
						const double midOff = MeasureMeanLuma10(imgOff, midPatch, true);
						const double midOn = MeasureMeanLuma10(imgOn, midPatch, true);
						Assert::IsTrue(std::fabs(midOn - midOff) >= 3.0 && midOn > 10.0,
							WideOf("Phase 11 ColourAppearance (H1): CAM16 shift=" + std::to_string(std::fabs(midOn - midOff)) + " codes").c_str());
					}
					else if (isLedMeasure)
					{
						double g = 1.0;
						bool on = false;
						Assert::IsTrue(lpwOnCount > 0, L"Phase 11 DriveLedMeasure: loopback Barco received 0 LPW1 commands");
						Assert::IsTrue(ParseLedDrivePictureGain(legOn.ledStatus, g, on) && on && g > 1.30,
							WideOf("Phase 11 DriveLedMeasure: expected active LED gain > 1.30, got " + legOn.ledStatus).c_str());
					}
					else if (isLedComp)
					{
						double g = 1.0;
						bool on = false;
						Assert::IsTrue(lpwOnCount > 0, L"Phase 11 DriveLedCompensation: loopback Barco received 0 LPW1 commands");
						Assert::IsTrue(ParseLedDrivePictureGain(legOn.ledStatus, g, on) && on && g > 1.25,
							WideOf("Phase 11 DriveLedCompensation: expected active LED gain > 1.25, got " + legOn.ledStatus).c_str());
						const TileGridSamples sLedOn = SampleTileGrid256x256(imgOn, 64, 64, false);
						const C0ContinuityResult c0Led = CheckC0TileGridSecantContinuity(sLedOn.meanY, 64, 1021);
						Assert::IsTrue(c0Led.passed,
							WideOf("Phase 11 DriveLedCompensation: C0 cliff at c=" + std::to_string(c0Led.worstCode)).c_str());
						Assert::AreNotEqual(shaOff, shaOn,
							L"Phase 11 DriveLedCompensation: active LED compensation did not alter tile pixels");
					}
					else if (isCalLut)
					{
						// BLOCKER-2: Fresh legOn started in libplacebo stage does not emit "calibration_lut_stage libplacebo"
						// (CalibrationLutHost logs that line only on a live vp->libplacebo transition, tested in Phase 8a);
						// verify VP stage logged on auto/OFF, NOT on libplacebo/ON, pixel relocation delta, and .cube chroma shift!
						Assert::IsTrue(LogContains(legOff.log, "calibration_lut_stage vp"),
							L"Phase 11 OutputCalibrationLut (H1/H3): auto stage did not log VP calibration LUT stage");
						Assert::IsFalse(LogContains(legOn.log, "calibration_lut_stage vp"),
							L"Phase 11 OutputCalibrationLut (H1/H3): libplacebo stage unexpectedly entered VP calibration LUT stage");
						Assert::AreNotEqual(shaOff, shaOn,
							L"Phase 11 OutputCalibrationLut (H1/H3): stage relocation produced identical pixels");
						const RectInt midPatch{ 840, 200, 1080, 880 };
						const double vpRB = meanCh10(imgOff, midPatch, 0) - meanCh10(imgOff, midPatch, 2);
						const double lpRB = meanCh10(imgOn, midPatch, 0) - meanCh10(imgOn, midPatch, 2);
						Assert::IsTrue(vpRB > 10.0 && lpRB > 10.0,
							WideOf("Phase 11 OutputCalibrationLut (H1/H3): non-identity .cube chromatic shift missing (vp=" +
								std::to_string(vpRB) + ", lp=" + std::to_string(lpRB) + ")").c_str());
					}
					else if (probe.slotId == PipelineSlots::Id::OutputDither)
					{
						Assert::AreNotEqual(shaOff, shaOn,
							L"Phase 11 OutputDither (H1): temporal_dither=sigma_delta + dither_need=auto produced identical pixels to OFF");
						const DiffMetrics d = MeasureMaxAbsAndMeanDiff(imgOn, imgOff, { 120, 120, 1800, 960 });
						Assert::IsTrue(d.maxAbsCode >= 1.0,
							L"Phase 11 OutputDither (H1): zero pixel difference between sigma_delta and OFF");
					}
					else if (probe.slotId == PipelineSlots::Id::OutputPresentation)
					{
						Assert::IsTrue(LogContains(legOn.log, "VP-owned DXGI swapchain: created"),
							L"Phase 11 OutputPresentation: VP-owned direct DXGI swapchain was not created");
						Assert::IsTrue(LogContains(legOn.log, "Render-ahead swapchain: render_ahead=1"),
							L"Phase 11 OutputPresentation: render_ahead=on did not log render-ahead swapchain");
						Assert::IsFalse(LogContains(legOff.log, "Render-ahead swapchain: render_ahead=1"),
							L"Phase 11 OutputPresentation negative control: render_ahead=off logged render_ahead=1");
						// TD-42: Assert repeat_render_reuse actually armed and reused cadence repeats on ON
						// and is absent on the repeat_render_reuse=off negative control.
						const size_t reuseAt = legOn.dejudderStatus.find("Repeats reused: ");
						Assert::IsTrue(reuseAt != std::string::npos,
							WideOf("Phase 11 OutputPresentation (TD-42): repeat_render_reuse=on missing 'Repeats reused:' in dejudderStatus: " +
								legOn.dejudderStatus).c_str());
						const long long reusedCount = std::atoll(legOn.dejudderStatus.c_str() + reuseAt + 16);
						Assert::IsTrue(reusedCount > 0,
							WideOf("Phase 11 OutputPresentation (TD-42): expected Repeats reused > 0 under 24000/1001 cadence, got: " +
								legOn.dejudderStatus).c_str());
						Assert::IsTrue(legOff.dejudderStatus.find("Repeats reused:") == std::string::npos,
							WideOf("Phase 11 OutputPresentation (TD-42) negative control: repeat_render_reuse=off reported Repeats reused: " +
								legOff.dejudderStatus).c_str());
						Assert::AreEqual(shaOff, shaOn,
							L"Phase 11 OutputPresentation: render_ahead=on + repeat_render_reuse=on altered static duplicate frame pixels");
					}
					else
					{
						Assert::Fail(WideOf(std::string("Phase 11 (H1): unhandled module slot without directional verifier: ") +
							probe.slotName).c_str());
					}

					if (probe.deterministicRevert)
					{
						Assert::AreEqual(shaOff, shaRev,
							WideOf(std::string("Phase 11 revert failed bit-exactness on ") + probe.slotName).c_str());
					}
					++wiredVerified;
				}
			}

			Assert::IsTrue(wiredVerified >= 20, L"Phase 11: expected >= 20 built & wired modules verified");
			Logger::WriteMessage(("Phase 11 Matrix complete: wired=" + std::to_string(wiredVerified) +
				", unwired_placeholders=" + std::to_string(placeholderVerified) + "\n").c_str());

			// Wave 4-6 Plug-In A & B invariants (SHOULD-5): OverloadArbiter order, PostPresentSpare <= 1/source frame, render_ahead=on!
			{
				// 1. OverloadArbiter (OverloadOrder.h): sheds FillOff FIRST before TdStepDown / ExtrasStepDown / CoreDeferred!
				VpSkeleton::OverloadArbiter arbiter;
				const char* fills[] = { "grain split", "region block stats" };
				arbiter.SetOptionalFills(fills, 2);
				VpSkeleton::SlotBudget over{};
				over.measured = true; over.periodMs = 16.67; over.renderMs = 15.0; over.usedMs = 3.0;
				const auto s0 = arbiter.Step(0.0, over, true, 2);
				Assert::IsTrue(s0.step == VpSkeleton::OverloadStep::None);
				const auto s1 = arbiter.Step(2100.0, over, true, 2);
				Assert::IsTrue(s1.step == VpSkeleton::OverloadStep::FillOff,
					L"Phase 11 Plug-In A: OverloadArbiter must shed Optional Fill (FillOff) first");
				Assert::IsFalse(arbiter.FillLine().empty(), L"Phase 11 Plug-In A: FillOff must name shed fills visibly");
				const auto s2 = arbiter.Step(4200.0, over, true, 2);
				Assert::IsTrue(s2.step == VpSkeleton::OverloadStep::TdStepDown,
					L"Phase 11 Plug-In A: TD step-down must follow FillOff and precede ExtrasStepDown");

				// 2. PostPresentSpare (PostPresentSpare.h): executes <= 1 time per source frame during 24p@60Hz repeats!
				VpSkeleton::SpareHost spare;
				VpSkeleton::FunctionSpareWork work(1, VpSkeleton::SpareClass::Fill, 10);
				int runCount = 0;
				work.hasWork = []() { return true; };
				work.run = [&](uint32_t) -> double { ++runCount; return 0.5; };
				spare.Slot().Register(&work);
				spare.SetBudget(5.0, 2.0);
				spare.NotePresented(100, false);
				const auto r1 = spare.Fire(VpSkeleton::SpareTrigger::PostPresentNoExtras);
				spare.NotePresented(101, true); // cadence repeat of source frame 100
				const auto r2 = spare.Fire(VpSkeleton::SpareTrigger::PostPresentNoExtras);
				Assert::IsTrue(r1.outcome == VpSkeleton::SpareOutcome::Ran && runCount == 1,
					L"Phase 11 Plug-In A: PostPresentSpare must run once on first source frame");
				Assert::IsTrue(r2.outcome == VpSkeleton::SpareOutcome::AlreadyRan && runCount == 1,
					L"Phase 11 Plug-In A: PostPresentSpare must execute <= 1 time per source frame on cadence repeats");

				// 3. render_ahead: on live RTX 3050 Ti sanity leg (Plug-In B)
				SoakLegOptions optRa;
				optRa.name = "Phase11-PluginB-RenderAheadOn";
				optRa.useSections = true;
				optRa.sections = MakeProbeSec("render_ahead: on\ndeband_vp: on\n", "", "",
					"output_presentation: direct\ndiagnostic_vp_owned_dxgi_presenter: true\n");
				optRa.width = 1920; optRa.height = 1080;
				optRa.windowWidth = 1920; optRa.windowHeight = 1080;
				optRa.encoding = VideoFrameEncoding::P010;
				optRa.totalFrames = 30; optRa.warmupFrames = 6;
				optRa.captureAtFrames = { 24 };
				const SoakLegResult legRa = RunSoakLeg(optRa, cinemaPool, env.nvMon, env.cfgPath);
				AssertLegHealthy(optRa.name, legRa, 1u);
				Assert::AreEqual(0, legRa.exactTokens.orderError, L"Phase 11 Plug-In B: render_ahead order_error > 0");
			}
		}

		// =========================================================================
		// PHASE 12a — Tier A Fast Wave-Seal Endurance, Overload & Chaos Soak (Category=Footage)
		// MUST-6: ZERO SKIP-* tokens printed on pass! SHOULD-3: <= 16 capture checkpoints!
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Phase12a_FastWaveSealEnduranceOverloadAndChaosSoak)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Phase12a_FastWaveSealEnduranceOverloadAndChaosSoak)
		{
			const char* const kTestName = "Phase12a_FastWaveSealEnduranceOverloadAndChaosSoak";
			FootageSessionEnv env;
			if (!env.Initialize(kTestName, "vp-soak-p12a"))
				return;

			const RealClip::Clip* longClip = FindManifestClipOrSkip(env.manifest, kTestName,
				{ "drift_10min_23976p_lowbitrate", "tos_24p_3min" }, 560);
			if (!longClip)
				return;
			RealClip::Clip meridian4k;
			if (!MakeDirectClip(env.manifest.root, "meridian_src\\Meridian_UHD4k5994_HDR_P3PQ.mp4",
				3840, 2160, 60000, 1001, kTestName, meridian4k))
				return;

			std::string decErr;
			// Leg A1: 240f (~4s) GPU clock warmup + 300f steady-state 1080p60 kitchen-sink (H4 + SHOULD-3).
			{
				RealClip::Decoder dec;
				const std::string vf = "scale=1920:1080:force_original_aspect_ratio=decrease,pad=1920:1080:(ow-iw)/2:(oh-ih)/2:black,format=p010le";
				Assert::IsTrue(dec.OpenRaw(env.manifest, *longClip, vf, "p010le", decErr),
					WideOf("Phase 12a Leg A1 decoder failed: " + decErr).c_str());
				P010FrameLayout layout{};
				GetP010FrameLayout(1920, 1080, layout);
				std::vector<uint8_t> scratch(layout.frameBytes, 0);

				GpuTelemetrySnapshot gpuWarmup{}, gpuEnd{};
				const PowerStatusSnapshot pwrSnap = QueryPowerStatus();
				SoakLegOptions optA1;
				optA1.name = "Phase12a-LegA1-Steady300f";
				optA1.useSections = true;
				optA1.sections = MakeProbeSec("deband_vp: on\ndetail_pulse_stabilise: on\n");
				optA1.width = 1920; optA1.height = 1080;
				optA1.windowWidth = 1920; optA1.windowHeight = 1080;
				optA1.encoding = VideoFrameEncoding::P010;
				optA1.rateNum = 60000; optA1.rateDen = 1001;
				optA1.framePeriodMs = 17;
				optA1.warmupFrames = 240; // H4: ~4 s steady GPU clock ramp before measuring timings
				optA1.totalFrames = 540;
				optA1.memorySampleStride = 20;
				optA1.latencySampleStride = 20;
				optA1.captureAtFrames = { 300, 380, 460, 530 }; // <= 16 checkpoints (SHOULD-3)
				optA1.onWarmupComplete = [&]() { gpuWarmup = env.nvml.Query(); };
				// HIGH-2: Sample gpuEnd while GPU is still actively rendering (before capture drain/Stop/Destroy idle drop).
				optA1.afterLastFrame = [&](SoakRendererHandle&, VideoStateComPtr&) { gpuEnd = env.nvml.Query(); };
				optA1.onFrame = [&](int, SoakRendererHandle&, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
					if (dec.NextRaw(scratch, layout.frameBytes))
						std::memcpy(slotBuf.data(), scratch.data(), layout.frameBytes);
					return FrameAction{};
				};
				const SoakLegResult legA1 = RunSoakLeg(optA1, {}, env.nvMon, env.cfgPath);
				dec.Close();
				AssertLegHealthy(optA1.name, legA1, 4u);
				Assert::AreEqual(0, legA1.postWarmupShaderCompiles, L"Phase 12a A1: post-warmup compiles > 0");
				Assert::AreEqual(0, legA1.exactTokens.slotReleaseExactOrderErrors);
				Assert::AreEqual(0, legA1.exactTokens.orderError);
				Assert::AreEqual(0, legA1.exactTokens.fillDeclined);

				Assert::IsTrue(legA1.memorySamples.size() >= 10u);
				std::vector<double> vramSeries, privSeries;
				for (const MemorySample& ms : legA1.memorySamples)
				{
					vramSeries.push_back(ms.vramMiB);
					privSeries.push_back(ms.privateBytesMiB);
				}
				const double vramNet = vramSeries.back() - vramSeries.front();
				const double privNet = privSeries.back() - privSeries.front();
				const int risingVram = CountRisingSteps(vramSeries, 0.5);
				const int totalSteps = static_cast<int>(vramSeries.size() - 1u);
				const int handleDelta = static_cast<int>(legA1.memorySamples.back().handleCount) -
					static_cast<int>(legA1.memorySamples.front().handleCount);

				Assert::IsTrue(vramNet <= 8.0,
					WideOf("Phase 12a A1: VRAM net delta=" + std::to_string(vramNet) + " MiB > 8.0 MiB").c_str());
				Assert::IsTrue(risingVram * 4 < totalSteps * 3,
					L"Phase 12a A1: monotonic VRAM growth detected");
				Assert::IsTrue(privNet <= 24.0,
					WideOf("Phase 12a A1: Private Bytes delta=" + std::to_string(privNet) + " MiB > 24 MiB").c_str());
				Assert::IsTrue(handleDelta <= 32,
					WideOf("Phase 12a A1: Win32 handle delta=" + std::to_string(handleDelta) + " > 32").c_str());

				// H4 & MEDIUM-3: Thermal/AC-gated GPU percentile budgets + CPU budgets + ExitLatencyMs accuracy!
				const TimingStats gpuTs = ComputeTimingStats(legA1.gpuMs);
				const TimingStats cpuTs = ComputeTimingStats(legA1.cpuRenderMs);
				// SW-HARNESS item 2 (audit S07 S9): budgets derived from this leg's source frame period
				// (SoakInvariants::DeriveFramePeriodTimingBudget; were fixed "RTX 3050 Ti" 8.0/13.5/16.0 and 2.5/6.0/10.0 ms).
				const FramePeriodTimingBudget budget = DeriveFramePeriodTimingBudget(optA1.rateNum, optA1.rateDen);
				VerifyGpuTimingBudgetWithThermalGate("Phase 12a A1", gpuTs, 20u, budget.gpuP50, budget.gpuP95, budget.gpuP99,
					pwrSnap, gpuWarmup, gpuEnd);
				Assert::IsTrue(cpuTs.count >= 20u && cpuTs.p50 <= budget.cpuP50 && cpuTs.p95 <= budget.cpuP95 &&
					cpuTs.p99 <= budget.cpuP99,
					WideOf("Phase 12a A1 CPU budget exceeded (p50=" + std::to_string(cpuTs.p50) +
						", p95=" + std::to_string(cpuTs.p95) + ", p99=" + std::to_string(cpuTs.p99) + " ms)").c_str());
				Assert::IsTrue(legA1.latencySamples.size() >= 3u, L"Phase 12a A1: missing latency samples");
				{
					// P-LATENCY L1: gauge accuracy vs queue depth is judged on fresh samples only (>= 3, as before).
					// R1-B1: the whole window must be fresh; a stale sample fails as a render stall, never filtered.
					std::vector<double> latMs, qDepth;
					for (const LatencySample& ls : RequireStallFreeLatencyWindow(legA1.latencySamples, kLatencyWindowPhase12aA1, optA1.name))
					{
						latMs.push_back(ls.exitLatencyMs);
						qDepth.push_back(static_cast<double>(ls.queueDepth));
					}
					const double tFrameMs = 1000.0 * 1001.0 / 60000.0;
					const double medLat = ComputeTimingStats(latMs).p50;
					const double expectedQueueMs = ComputeTimingStats(qDepth).p50 * tFrameMs;
					Assert::IsTrue(std::fabs(medLat - expectedQueueMs) <= SteadyQueueLatencyToleranceMs(tFrameMs),
						WideOf("Phase 12a A1 ExitLatencyMs mismatch (median=" + std::to_string(medLat) +
							" ms vs expectedQueue=" + std::to_string(expectedQueueMs) + " ms)").c_str());
				}
				for (const std::string& cap : legA1.captureJsons)
					Assert::IsTrue(VerifyCaptureJson(cap, 1920, 1080).valid, L"Phase 12a A1: invalid capture");
			}

			// Leg A2 (M3 & M4): 40f pre-overload @ 17 ms -> 240f sustained 2.5x overload @ 7 ms (true cadence switch +
			// clock re-anchor) -> 80f recovery @ 17 ms, verifying overload-specific evidence + VRAM & latency recovery!
			{
				std::vector<std::vector<BYTE>> pool4k;
				Assert::IsTrue(DecodeClipFramesEx(env.manifest, meridian4k, 3840, 2160, VideoFrameEncoding::P010, 8, false, pool4k, decErr),
					WideOf("Phase 12a Leg A2 4K decode failed: " + decErr).c_str());

				SoakLegOptions optA2;
				optA2.name = "Phase12a-LegA2-Overload360f";
				optA2.useSections = true;
				optA2.sections = MakeProbeSec("deband_vp: on\ndetail_pulse_stabilise: on\nadaptive_downscale: on\n",
					"", "", "", "", "", "", "analysis_lane: on\nskeleton_gpu_gap: after_render\nanalysis_lane_chunk_us: 250\n");
				optA2.width = 3840; optA2.height = 2160;
				optA2.windowWidth = 1920; optA2.windowHeight = 1080;
				optA2.encoding = VideoFrameEncoding::P010;
				optA2.eotf = EOTF::PQ;
				optA2.colorspace = ColorSpace::BT_2020;
				optA2.rateNum = 60000; optA2.rateDen = 1001;
				optA2.framePeriodMs = 17; // Pre-overload baseline cadence for f < 40
				optA2.warmupFrames = 15;
				optA2.totalFrames = 360;
				optA2.memorySampleStride = 10;
				optA2.latencySampleStride = 10;
				optA2.captureAtFrames = { 30, 180, 350 };
				optA2.onFrame = [&](int f, SoakRendererHandle&, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
					const std::vector<BYTE>& src = pool4k[static_cast<size_t>(f) % pool4k.size()];
					std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
					FrameAction act;
					if (f == 40)
					{
						act.newFramePeriodMs = 7;
						act.reanchorClock = true;
					}
					else if (f == 280)
					{
						act.newFramePeriodMs = 17;
						act.reanchorClock = true;
					}
					return act;
				};
				const SoakLegResult legA2 = RunSoakLeg(optA2, {}, env.nvMon, env.cfgPath);
				AssertLegHealthy(optA2.name, legA2, 3u, false);
				Assert::AreEqual(0, legA2.postWarmupShaderCompiles, L"Phase 12a A2: shader compiles during overload");
				std::string overloadSignal;
				Assert::IsTrue(CheckOverloadEngaged(legA2, overloadSignal),
					WideOf("Phase 12a A2 (M4): 4K60 2.5x overload leg did not emit overload-specific shed/drop signal (" +
						overloadSignal + ")").c_str());
				Logger::WriteMessage(("Phase 12a A2 overload confirmed via: " + overloadSignal + "\n").c_str());

				// M3: Compare pre-overload baseline (f in [15,40) -> frameIndex < 25) vs post-recovery tail (f >= 315 -> frameIndex >= 300).
				std::vector<double> preVram, postVram, preLat, postLat;
				for (const MemorySample& ms : legA2.memorySamples)
				{
					if (ms.frameIndex < 25) preVram.push_back(ms.vramMiB);
					else if (ms.frameIndex >= 300) postVram.push_back(ms.vramMiB);
				}
				// P-LATENCY L1: fresh gauge samples only; an empty pre/post subset still fails below (fail closed).
				// R1-B1: a stale sample anywhere in the leg (pre, overload or recovery) fails as a render stall, never filtered.
				for (const LatencySample& ls : RequireStallFreeLatencyWindow(legA2.latencySamples, kLatencyWindowPhase12aA2, optA2.name))
				{
					if (ls.frameIndex < 25) preLat.push_back(ls.exitLatencyMs);
					else if (ls.frameIndex >= 300) postLat.push_back(ls.exitLatencyMs);
				}
				Assert::IsTrue(!preVram.empty() && !postVram.empty() && !preLat.empty() && !postLat.empty(),
					L"Phase 12a A2 (M3): missing pre-overload or post-recovery memory/latency telemetry");
				const double preVramMed = ComputeTimingStats(preVram).p50;
				const double postVramMed = ComputeTimingStats(postVram).p50;
				Assert::IsTrue((postVramMed - preVramMed) <= 8.0,
					WideOf("Phase 12a A2 (M3): post-recovery VRAM exceeded pre-overload baseline by " +
						std::to_string(postVramMed - preVramMed) + " MiB > 8.0 MiB").c_str());
				const double tFrameMs = 1000.0 * 1001.0 / 60000.0;
				const double preLatMed = ComputeTimingStats(preLat).p50;
				const double postLatMed = ComputeTimingStats(postLat).p50;
				Assert::IsTrue(postLatMed <= preLatMed + SteadyQueueLatencyToleranceMs(tFrameMs),
					WideOf("Phase 12a A2 (M3): post-recovery latency did not recover to pre-overload baseline (" +
						std::to_string(postLatMed) + " ms vs pre " + std::to_string(preLatMed) + " ms)").c_str());
				for (const std::string& cap : legA2.captureJsons)
					Assert::IsTrue(VerifyCaptureJson(cap, 1920, 1080).valid, L"Phase 12a A2: invalid capture");
			}

			// Leg A3: 300f recovery & 25-transition seeded chaos (seed = 0x20261126) + warm IMAX/subtitle hitch check.
			{
				const uint64_t seed = 0x20261126ULL;
				Logger::WriteMessage(("Phase 12a Leg A3 Chaos Seed: 0x20261126\n"));
				std::vector<std::vector<BYTE>> pool1080;
				Assert::IsTrue(DecodeClipFramesEx(env.manifest, *longClip, 1920, 1080, VideoFrameEncoding::P010, 16, true, pool1080, decErr));
				std::vector<BYTE> scopeFrame = pool1080[0];
				ApplyLetterboxP010(scopeFrame, 1920, 1080, 140, 140);
				std::vector<BYTE> subFrame = pool1080[1 % pool1080.size()];
				BurnSubtitleBoxP010(subFrame, 1920, 1080, 950, 90, 560, 800);

				std::mt19937_64 rng(seed);
				int transitionsFired = 0;
				SoakLegOptions optA3;
				optA3.name = "Phase12a-LegA3-Chaos300f";
				optA3.useSections = true;
				optA3.sections = MakeProbeSec("deband_vp: on\n", "", "automatic_crop: true\n");
				optA3.width = 1920; optA3.height = 1080;
				optA3.windowWidth = 1920; optA3.windowHeight = 1080;
				optA3.encoding = VideoFrameEncoding::P010;
				optA3.rateNum = 60000; optA3.rateDen = 1001;
				optA3.framePeriodMs = 17;
				optA3.warmupFrames = 15;
				optA3.totalFrames = 315;
				optA3.subtitleRelocation = true;
				optA3.captureAtFrames = { 60, 150, 240, 305 };
				optA3.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
					FrameAction act;
					const std::vector<BYTE>* src = &pool1080[static_cast<size_t>(f) % pool1080.size()];
					if (f < 25)
						src = &scopeFrame;
					else if (f == 25)
						src = &subFrame; // Warm IMAX crop + first subtitle event (BLIND-SPOT-8)
					else if (f > 25 && (f % 11 == 0) && transitionsFired < 25)
					{
						++transitionsFired;
						const uint64_t kind = rng() % 4u;
						if (kind == 0) src = &scopeFrame;
						else if (kind == 1) src = &subFrame;
						else if (kind == 2) act.stallAfterMs = 120;
						else if (kind == 3) VpvCalls::SetAmbientLux(h.extension, static_cast<double>(5 + (rng() % 95)), true, static_cast<double>(f) * 0.017);
					}
					std::memcpy(slotBuf.data(), src->data(), (std::min)(src->size(), slotBuf.size()));
					return act;
				};
				const SoakLegResult legA3 = RunSoakLeg(optA3, {}, env.nvMon, env.cfgPath);
				AssertLegHealthy(optA3.name, legA3, 4u);
				// M5: Stimulus sanity check + renderer output-change verification across chaos checkpoints!
				Assert::IsTrue(transitionsFired >= 25, L"Phase 12a A3 stimulus sanity check: fewer than 25 chaos transitions fired");
				std::vector<std::string> a3Shas;
				for (const std::string& cap : legA3.captureJsons)
				{
					const CaptureVerification cv = VerifyCaptureJson(cap, 1920, 1080);
					Assert::IsTrue(cv.valid, L"Phase 12a A3: invalid chaos capture");
					if (std::find(a3Shas.begin(), a3Shas.end(), cv.sha256) == a3Shas.end())
						a3Shas.push_back(cv.sha256);
				}
				Assert::IsTrue(a3Shas.size() >= 2u,
					L"Phase 12a A3 (M5): chaos checkpoints produced identical frame hashes (renderer stuck/frozen?)");
				Assert::AreEqual(0, legA3.postWarmupShaderCompiles, L"Phase 12a A3: warm chaos triggered shader recompiles");
			}
		}

		// =========================================================================
		// PHASE 12b — Tier B Extended Pre-Deploy Endurance & Chaos Soak (Category=Bench)
		// Opt-in via VP_TEST_BENCH=1 + VP_SOAK_ENDURANCE=1 + explicit VP_SOAK_MINUTES=<int> (H5).
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Phase12b_ExtendedPreDeployEnduranceAndChaosSoak)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Phase12b_ExtendedPreDeployEnduranceAndChaosSoak)
		{
			const char* const kTestName = "Phase12b_ExtendedPreDeployEnduranceAndChaosSoak";
			if (!CheckSoakOptInOrSkip(kTestName, "VP_SOAK_ENDURANCE", "requires explicit VP_SOAK_MINUTES=<int>"))
				return;

			// H5: Require an explicit duration bound when opted in (zero silent 30-minute default!).
			const std::string minStr = SoakEnv("VP_SOAK_MINUTES");
			Assert::IsFalse(minStr.empty(),
				L"Phase 12b (H5): VP_SOAK_MINUTES=<int> is required when VP_SOAK_ENDURANCE=1 (no implicit default duration)");
			const int targetMinutes = (std::max)(1, std::atoi(minStr.c_str()));

			// TD-36: Keep Bench-only category (no dual Footage shadow); fail closed on manifest/clips when opted in.
			FootageSessionEnv env;
			if (!env.InitializeSynthetic(kTestName, "vp-soak-p12b"))
				return;
			env.manifest = RealClip::Manifest::Load();
			Assert::IsTrue(env.manifest.Loaded(),
				WideOf(std::string(kTestName) + ": real clip library manifest unavailable: " + env.manifest.error).c_str());

			const std::string seedStr = SoakEnv("VP_SOAK_SEED");
			const uint64_t seed = seedStr.empty() ? 0x20261126ULL : std::strtoull(seedStr.c_str(), nullptr, 0);
			const auto p12bDeadline = std::chrono::steady_clock::now() + std::chrono::minutes(targetMinutes);
			Logger::WriteMessage(("Phase 12b Endurance Start: seed=" + std::to_string(seed) +
				", targetMinutes=" + std::to_string(targetMinutes) + "\n").c_str());

			const RealClip::Clip* longClip = nullptr;
			for (const char* id : { "drift_10min_23976p_lowbitrate", "tos_24p_3min" })
			{
				const RealClip::Clip* c = env.manifest.Find(id);
				if (c && c->frames >= 4260)
				{
					longClip = c;
					break;
				}
			}
			Assert::IsNotNull(longClip,
				L"Phase 12b (TD-36): required endurance clip (drift_10min_23976p_lowbitrate or tos_24p_3min >= 4260f) missing from manifest");

			RealClip::Clip meridian4k{};
			const std::string meridianRel = "meridian_src\\Meridian_UHD4k5994_HDR_P3PQ.mp4";
			const std::string meridianFull = StripTrailingSlash(env.manifest.root) + "\\" + meridianRel;
			Assert::IsTrue(RealClip::FileExists(meridianFull),
				WideOf(std::string("Phase 12b (TD-36): required direct footage asset missing: ") + meridianFull).c_str());
			meridian4k.id = meridianRel;
			meridian4k.path = meridianRel;
			meridian4k.width = 3840;
			meridian4k.height = 2160;
			meridian4k.rateNum = 60000;
			meridian4k.rateDen = 1001;

			std::string decErr;
			// Leg B1: 240f GPU warmup + 4,000f continuous steady-state endurance (H4 + OLS <= 0.005 MiB/100f).
			{
				RealClip::Decoder dec;
				const std::string vf = "scale=1920:1080:force_original_aspect_ratio=decrease,pad=1920:1080:(ow-iw)/2:(oh-ih)/2:black,format=p010le";
				Assert::IsTrue(dec.OpenRaw(env.manifest, *longClip, vf, "p010le", decErr));
				P010FrameLayout layout{};
				GetP010FrameLayout(1920, 1080, layout);
				std::vector<uint8_t> scratch(layout.frameBytes, 0);

				GpuTelemetrySnapshot gpuWarmup{}, gpuEnd{};
				const PowerStatusSnapshot pwrSnap = QueryPowerStatus();
				SoakLegOptions optB1;
				optB1.name = "Phase12b-LegB1-Steady4000f";
				optB1.useSections = true;
				optB1.sections = MakeProbeSec("deband_vp: on\ndetail_pulse_stabilise: on\nappearance: on\nappearance_room: auto\n");
				optB1.width = 1920; optB1.height = 1080;
				optB1.windowWidth = 1920; optB1.windowHeight = 1080;
				optB1.encoding = VideoFrameEncoding::P010;
				optB1.rateNum = 60000; optB1.rateDen = 1001;
				optB1.framePeriodMs = 17;
				optB1.warmupFrames = 240; // H4: ~4 s steady GPU clock ramp before measuring timings
				optB1.totalFrames = 4240;
				optB1.memorySampleStride = 20;
				optB1.latencySampleStride = 20;
				optB1.captureAtFrames = { 700, 1700, 2700, 3700, 4200 }; // <= 16 checkpoints (SHOULD-3)
				optB1.onWarmupComplete = [&]() { gpuWarmup = env.nvml.Query(); };
				// HIGH-2: Sample gpuEnd while GPU is still actively rendering (before capture drain/Stop/Destroy idle drop).
				optB1.afterLastFrame = [&](SoakRendererHandle&, VideoStateComPtr&) { gpuEnd = env.nvml.Query(); };
				optB1.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
					if (dec.NextRaw(scratch, layout.frameBytes))
						std::memcpy(slotBuf.data(), scratch.data(), layout.frameBytes);
					if (f % 40 == 0)
						VpvCalls::SetAmbientLux(h.extension, 10.0 + static_cast<double>((f / 40) % 80), true, static_cast<double>(f) * 0.017);
					return FrameAction{};
				};
				const SoakLegResult legB1 = RunSoakLeg(optB1, {}, env.nvMon, env.cfgPath);
				dec.Close();
				AssertLegHealthy(optB1.name, legB1, 5u);
				Assert::AreEqual(0, legB1.postWarmupShaderCompiles, L"Phase 12b B1: post-warmup compiles > 0");
				Assert::AreEqual(0, legB1.exactTokens.slotReleaseExactOrderErrors);
				Assert::AreEqual(0, legB1.exactTokens.orderError);
				Assert::AreEqual(0, legB1.exactTokens.fillDeclined);

				std::vector<double> mX, mVram, mPriv;
				for (const MemorySample& ms : legB1.memorySamples)
				{
					mX.push_back(static_cast<double>(ms.frameIndex));
					mVram.push_back(ms.vramMiB);
					mPriv.push_back(ms.privateBytesMiB);
				}
				const double vramOls = ComputeOlsSlopePer100Frames(mX, mVram);
				const double privOls = ComputeOlsSlopePer100Frames(mX, mPriv);
				Assert::IsTrue(vramOls <= 0.005 && (mVram.back() - mVram.front()) <= 24.0,
					WideOf("Phase 12b B1: VRAM OLS=" + std::to_string(vramOls) + " MiB/100f > 0.005").c_str());
				Assert::IsTrue(privOls <= 0.01 && (mPriv.back() - mPriv.front()) <= 32.0,
					WideOf("Phase 12b B1: Private Bytes OLS=" + std::to_string(privOls) + " MiB/100f > 0.01").c_str());

				// H4 & MEDIUM-3: Thermal/AC-gated GPU percentile budgets + CPU budgets + ExitLatencyMs accuracy!
				const TimingStats gpuTs = ComputeTimingStats(legB1.gpuMs);
				const TimingStats cpuTs = ComputeTimingStats(legB1.cpuRenderMs);
				// SW-HARNESS item 2 (audit S07 S9): budgets derived from this leg's source frame period
				// (SoakInvariants::DeriveFramePeriodTimingBudget; were fixed "RTX 3050 Ti" 8.0/13.5/16.0 and 2.5/6.0/10.0 ms).
				const FramePeriodTimingBudget budget = DeriveFramePeriodTimingBudget(optB1.rateNum, optB1.rateDen);
				VerifyGpuTimingBudgetWithThermalGate("Phase 12b B1", gpuTs, 100u, budget.gpuP50, budget.gpuP95, budget.gpuP99,
					pwrSnap, gpuWarmup, gpuEnd);
				Assert::IsTrue(cpuTs.count >= 100u && cpuTs.p50 <= budget.cpuP50 && cpuTs.p95 <= budget.cpuP95 &&
					cpuTs.p99 <= budget.cpuP99,
					WideOf("Phase 12b B1 CPU budget exceeded (p50=" + std::to_string(cpuTs.p50) +
						", p95=" + std::to_string(cpuTs.p95) + ", p99=" + std::to_string(cpuTs.p99) + " ms)").c_str());

				// P-LATENCY L1: OLS drift and gauge accuracy use fresh gauge samples only (>= 10, as before).
				// R1-B1: the whole window must be fresh; a stale sample fails as a render stall, never filtered.
				std::vector<double> lX, lMs, qDepth;
				for (const LatencySample& ls : RequireStallFreeLatencyWindow(legB1.latencySamples, kLatencyWindowPhase12bB1, optB1.name))
				{
					lX.push_back(static_cast<double>(ls.frameIndex));
					lMs.push_back(ls.exitLatencyMs);
					qDepth.push_back(static_cast<double>(ls.queueDepth));
				}
				Assert::IsTrue(lMs.size() >= 10u, L"Phase 12b B1: missing latency samples");
				const double latOls = ComputeOlsSlopePer100Frames(lX, lMs);
				Assert::IsTrue(std::fabs(latOls) <= 0.05,
					WideOf("Phase 12b B1: ExitLatencyMs OLS=" + std::to_string(latOls) + " ms/100f > 0.05").c_str());
				{
					const double tFrameMs = 1000.0 * 1001.0 / 60000.0;
					const double medLat = ComputeTimingStats(lMs).p50;
					const double expectedQueueMs = ComputeTimingStats(qDepth).p50 * tFrameMs;
					Assert::IsTrue(std::fabs(medLat - expectedQueueMs) <= SteadyQueueLatencyToleranceMs(tFrameMs),
						WideOf("Phase 12b B1 ExitLatencyMs mismatch (median=" + std::to_string(medLat) +
							" ms vs expectedQueue=" + std::to_string(expectedQueueMs) + " ms)").c_str());
				}
				for (const std::string& cap : legB1.captureJsons)
					Assert::IsTrue(VerifyCaptureJson(cap, 1920, 1080).valid, L"Phase 12b B1: invalid capture");
			}

			// Leg B2 (M3 & M4): 100f pre-overload @ 17 ms -> 2,000f sustained 2.5x overload @ 7 ms (true cadence switch +
			// clock re-anchor) -> 500f normal-cadence recovery @ 17 ms!
			{
				std::vector<std::vector<BYTE>> pool4k;
				Assert::IsTrue(DecodeClipFramesEx(env.manifest, meridian4k, 3840, 2160, VideoFrameEncoding::P010, 8, false, pool4k, decErr));
				SoakLegOptions optB2;
				optB2.name = "Phase12b-LegB2-Overload2600f";
				optB2.useSections = true;
				optB2.sections = MakeProbeSec("deband_vp: on\ndetail_pulse_stabilise: on\nadaptive_downscale: on\n",
					"", "", "", "", "", "", "analysis_lane: on\nskeleton_gpu_gap: after_render\nanalysis_lane_chunk_us: 200\n");
				optB2.width = 3840; optB2.height = 2160;
				optB2.windowWidth = 1920; optB2.windowHeight = 1080;
				optB2.encoding = VideoFrameEncoding::P010;
				optB2.eotf = EOTF::PQ;
				optB2.colorspace = ColorSpace::BT_2020;
				optB2.rateNum = 60000; optB2.rateDen = 1001;
				optB2.framePeriodMs = 17; // Pre-overload baseline cadence for f < 100
				optB2.warmupFrames = 30;
				optB2.totalFrames = 2600;
				optB2.memorySampleStride = 20;
				optB2.latencySampleStride = 20;
				optB2.captureAtFrames = { 80, 1200, 2550 };
				optB2.onFrame = [&](int f, SoakRendererHandle&, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
					const std::vector<BYTE>& src = pool4k[static_cast<size_t>(f) % pool4k.size()];
					std::memcpy(slotBuf.data(), src.data(), (std::min)(src.size(), slotBuf.size()));
					FrameAction act;
					if (f == 100)
					{
						act.newFramePeriodMs = 7;
						act.reanchorClock = true;
					}
					else if (f == 2100)
					{
						act.newFramePeriodMs = 17;
						act.reanchorClock = true;
					}
					return act;
				};
				const SoakLegResult legB2 = RunSoakLeg(optB2, {}, env.nvMon, env.cfgPath);
				AssertLegHealthy(optB2.name, legB2, 3u, false);
				Assert::AreEqual(0, legB2.postWarmupShaderCompiles);
				std::string overloadSignal;
				Assert::IsTrue(CheckOverloadEngaged(legB2, overloadSignal),
					WideOf("Phase 12b B2 (M4): 4K60 2.5x overload leg did not emit overload-specific shed/drop signal (" +
						overloadSignal + ")").c_str());
				Logger::WriteMessage(("Phase 12b B2 overload confirmed via: " + overloadSignal + "\n").c_str());

				// M3: Compare pre-overload baseline (f in [30,100) -> frameIndex < 70) vs post-recovery tail (f >= 2300 -> frameIndex >= 2270).
				std::vector<double> preVram, postVram, preLat, postLat;
				for (const MemorySample& ms : legB2.memorySamples)
				{
					if (ms.frameIndex < 70) preVram.push_back(ms.vramMiB);
					else if (ms.frameIndex >= 2270) postVram.push_back(ms.vramMiB);
				}
				// P-LATENCY L1: fresh gauge samples only; an empty pre/post subset still fails below (fail closed).
				// R1-B1: a stale sample anywhere in the leg (pre, overload or recovery) fails as a render stall, never filtered.
				for (const LatencySample& ls : RequireStallFreeLatencyWindow(legB2.latencySamples, kLatencyWindowPhase12bB2, optB2.name))
				{
					if (ls.frameIndex < 70) preLat.push_back(ls.exitLatencyMs);
					else if (ls.frameIndex >= 2270) postLat.push_back(ls.exitLatencyMs);
				}
				Assert::IsTrue(!preVram.empty() && !postVram.empty() && !preLat.empty() && !postLat.empty(),
					L"Phase 12b B2 (M3): missing pre-overload or post-recovery memory/latency telemetry");
				const double preVramMed = ComputeTimingStats(preVram).p50;
				const double postVramMed = ComputeTimingStats(postVram).p50;
				Assert::IsTrue((postVramMed - preVramMed) <= 8.0,
					WideOf("Phase 12b B2 (M3): post-recovery VRAM exceeded pre-overload baseline by " +
						std::to_string(postVramMed - preVramMed) + " MiB > 8.0 MiB").c_str());
				const double tFrameMs = 1000.0 * 1001.0 / 60000.0;
				const double preLatMed = ComputeTimingStats(preLat).p50;
				const double postLatMed = ComputeTimingStats(postLat).p50;
				Assert::IsTrue(postLatMed <= preLatMed + SteadyQueueLatencyToleranceMs(tFrameMs),
					WideOf("Phase 12b B2 (M3): post-recovery latency did not recover to pre-overload baseline (" +
						std::to_string(postLatMed) + " ms vs pre " + std::to_string(preLatMed) + " ms)").c_str());
				for (const std::string& cap : legB2.captureJsons)
					Assert::IsTrue(VerifyCaptureJson(cap, 1920, 1080).valid, L"Phase 12b B2: invalid capture");
			}

			// Leg B3: 4,000+ frames, 100+ seeded chaos transitions across resizes, mid-stream P010/P210/R12L encoding
			// switches (H6), stalls, aspects, and resets, looping until >= 1 full 4,000f pass AND VP_SOAK_MINUTES reached!
			{
				std::vector<std::vector<BYTE>> pool1080;
				Assert::IsTrue(DecodeClipFramesEx(env.manifest, *longClip, 1920, 1080, VideoFrameEncoding::P010, 16, true, pool1080, decErr));
				std::vector<BYTE> scopeFrame = pool1080[0];
				ApplyLetterboxP010(scopeFrame, 1920, 1080, 140, 140);
				std::vector<BYTE> pillarFrame = pool1080[1 % pool1080.size()];
				ApplyPillarboxP010(pillarFrame, 1920, 1080, 240, 240);
				const std::vector<BYTE> p210AltFrame = BuildGrainAndEdgeFrameP210(1920, 1080, seed ^ 0x210ULL, 3.0, 2.5);
				const std::vector<BYTE> r12lAltFrame = BuildFineRampR12L(1920, 1080, 64, 64);

				std::mt19937_64 rng(seed ^ 0xB300B300ULL);
				static const std::array<std::pair<int, int>, 4> kWinSizes = { {
					{ 1920, 1080 }, { 2561, 1441 }, { 1280, 720 }, { 3839, 2159 }
				} };
				int passIdx = 0;
				do
				{
					int transitions = 0;
					int resizeSuccesses = 0;
					int encodingSwitches = 0;
					int curWinW = 1920;
					int curWinH = 1080;
					VideoFrameEncoding curEnc = VideoFrameEncoding::P010;
					std::vector<std::pair<int, int>> capWinSizes;
					SoakLegOptions optB3;
					optB3.name = "Phase12b-LegB3-Chaos4000f-Pass" + std::to_string(passIdx);
					optB3.useSections = true;
					optB3.sections = MakeProbeSec("deband_vp: on\n", "", "automatic_crop: true\n");
					optB3.width = 1920; optB3.height = 1080;
					optB3.windowWidth = 1920; optB3.windowHeight = 1080;
					optB3.encoding = VideoFrameEncoding::P010;
					optB3.rateNum = 60000; optB3.rateDen = 1001;
					optB3.framePeriodMs = 17;
					optB3.warmupFrames = 30;
					optB3.totalFrames = 4030;
					optB3.memorySampleStride = 50;
					optB3.captureAtFrames = { 1000, 2000, 3000, 3990 };
					optB3.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr& st, std::vector<BYTE>& slotBuf) -> FrameAction {
						FrameAction act;
						const std::vector<BYTE>* src = (curEnc == VideoFrameEncoding::P210) ? &p210AltFrame
							: (curEnc == VideoFrameEncoding::R12L ? &r12lAltFrame
								: &pool1080[static_cast<size_t>(f) % pool1080.size()]);
						if (f >= 30 && (f % 35 == 0))
						{
							++transitions;
							const uint64_t ev = rng() % 6u;
							if (ev == 0 && curEnc == VideoFrameEncoding::P010) src = &scopeFrame;
							else if (ev == 1 && curEnc == VideoFrameEncoding::P010) src = &pillarFrame;
							else if (ev == 2)
							{
								const auto& ws = kWinSizes[static_cast<size_t>(rng() % kWinSizes.size())];
								if (h.ResizeWindow(ws.first, ws.second))
								{
									curWinW = ws.first;
									curWinH = ws.second;
									++resizeSuccesses;
								}
							}
							else if (ev == 3) act.stallAfterMs = 150 + static_cast<int>(rng() % 3u) * 200;
							else if (ev == 4) act.resetBefore = true;
							else if (ev == 5)
							{
								// H6: Real mid-stream encoding transitions (P010 -> P210 -> R12L -> P010).
								curEnc = (curEnc == VideoFrameEncoding::P010) ? VideoFrameEncoding::P210
									: (curEnc == VideoFrameEncoding::P210 ? VideoFrameEncoding::R12L : VideoFrameEncoding::P010);
								st = MakeVideoState(1920, 1080, curEnc, 60000, 1001, EOTF::SDR, ColorSpace::REC_709);
								Assert::IsTrue(h.renderer->OnVideoState(st),
									WideOf(optB3.name + ": mid-stream encoding switch OnVideoState failed").c_str());
								++encodingSwitches;
								src = (curEnc == VideoFrameEncoding::P210) ? &p210AltFrame
									: (curEnc == VideoFrameEncoding::R12L ? &r12lAltFrame : &pool1080[0]);
							}
						}
						if (f == 1000 || f == 2000 || f == 3000 || f == 3990)
							capWinSizes.push_back({ curWinW, curWinH });
						if (slotBuf.size() < src->size())
							slotBuf.resize(src->size(), 0);
						std::memcpy(slotBuf.data(), src->data(), src->size());
						return act;
					};
					const SoakLegResult legB3 = RunSoakLeg(optB3, {}, env.nvMon, env.cfgPath);
					AssertLegHealthy(optB3.name, legB3, 4u);
					// M5: Stimulus sanity checks + renderer state-change verification!
					Assert::IsTrue(transitions >= 100, L"Phase 12b B3 stimulus sanity check: fewer than 100 chaos transitions fired");
					Assert::IsTrue(resizeSuccesses >= 1 && encodingSwitches >= 1,
						WideOf(optB3.name + " (M5/H6): expected >= 1 resize and >= 1 encoding switch").c_str());
					Assert::AreEqual(capWinSizes.size(), legB3.captureJsons.size());
					std::vector<std::string> b3Shas;
					for (size_t ci = 0; ci < legB3.captureJsons.size(); ++ci)
					{
						const CaptureVerification cv = VerifyCaptureJson(legB3.captureJsons[ci], capWinSizes[ci].first, capWinSizes[ci].second);
						Assert::IsTrue(cv.valid,
							WideOf(optB3.name + ": invalid/clamped capture #" + std::to_string(ci)).c_str());
						if (std::find(b3Shas.begin(), b3Shas.end(), cv.sha256) == b3Shas.end())
							b3Shas.push_back(cv.sha256);
						DeleteCaptureFiles(legB3.captureJsons[ci]);
					}
					Assert::IsTrue(b3Shas.size() >= 2u,
						L"Phase 12b B3 (M5): chaos checkpoints produced identical frame hashes");
					++passIdx;
				} while (std::chrono::steady_clock::now() < p12bDeadline);
			}
		}

		// =========================================================================
		// PHASE 13 — Seeded Randomized Multi-Hour Back-to-Back Chaos Soak (Category=Bench)
		//
		// HONEST SCOPE (H6):
		//   Phase 13 is a stability, resource-leak, cadence/latency, crash/NaN/compile-thrash,
		//   and format/resolution/encoding-transition chaos soak across randomized valid VP-V
		//   feature vectors. For non-DV P010/P210 runs it also embeds a deterministic 18-patch
		//   verification strip (monotonicity, non-collapse, coarse secant continuity, BTB/WTW order)
		//   and runs periodic all-features-off static twin sanity checks. Dedicated fine perceptual
		//   correctness (subpixel chroma alignment, C0 1024-code continuity, deband/grain preservation,
		//   LED temporal cut-flash, CAM16 PQ nit accuracy) is verified in Phases 7-11.
		//
		// INVOCATION (H5 / M8):
		//   Opt-in via VP_TEST_BENCH=1 + VP_SOAK_CHAOS=1 + at least one EXPLICIT bound:
		//     VP_SOAK_HOURS=<float>  |  VP_SOAK_RUNS=<int>  |  VP_SOAK_RUN_INDEX=<uint64>
		//   Optional: VP_SOAK_SEED=<uint64>, VP_SOAK_RUN_FROM=<uint64> (window replay for cumulative
		//   state/leak bugs), VP_SOAK_MANIFEST_DIR=<path>, VP_SOAK_KEEP_MANIFESTS=1, VP_SOAK_ALLOW_BATTERY=1.
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Phase13_SeededRandomizedMultiHourChaosSoak)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Phase13_SeededRandomizedMultiHourChaosSoak)
		{
			const char* const kTestName = "Phase13_SeededRandomizedMultiHourChaosSoak";
			if (!CheckSoakOptInOrSkip(kTestName, "VP_SOAK_CHAOS",
				"requires explicit VP_SOAK_HOURS, VP_SOAK_RUNS, or VP_SOAK_RUN_INDEX"))
				return;

			const std::string seedEnv = SoakEnv("VP_SOAK_SEED");
			const uint64_t seed = seedEnv.empty()
				? static_cast<uint64_t>(std::chrono::high_resolution_clock::now().time_since_epoch().count())
				: std::strtoull(seedEnv.c_str(), nullptr, 0);

			const std::string replayEnv = SoakEnv("VP_SOAK_RUN_INDEX");
			const bool singleReplay = !replayEnv.empty();
			const uint64_t replayRunIndex = singleReplay ? std::strtoull(replayEnv.c_str(), nullptr, 10) : 0ULL;

			const std::string runFromEnv = SoakEnv("VP_SOAK_RUN_FROM");
			const uint64_t startRunIndex = singleReplay ? replayRunIndex
				: (runFromEnv.empty() ? 0ULL : std::strtoull(runFromEnv.c_str(), nullptr, 10));

			const std::string runsEnv = SoakEnv("VP_SOAK_RUNS");
			const int maxRuns = runsEnv.empty() ? 0 : (std::max)(1, std::atoi(runsEnv.c_str()));

			const std::string hoursEnv = SoakEnv("VP_SOAK_HOURS");
			// H5: Zero implicit 4-hour default — require explicit bound when VP_SOAK_CHAOS=1!
			Assert::IsTrue(singleReplay || !runsEnv.empty() || !hoursEnv.empty(),
				L"Phase 13 (H5): explicit bound required when VP_SOAK_CHAOS=1 "
				"(set VP_SOAK_HOURS=<float>, VP_SOAK_RUNS=<int>, or VP_SOAK_RUN_INDEX=<uint64>)");

			const double targetHours = hoursEnv.empty() ? 0.0 : (std::max)(0.01, std::strtod(hoursEnv.c_str(), nullptr));
			const auto deadline = std::chrono::steady_clock::now() +
				std::chrono::milliseconds(static_cast<long long>(targetHours * 3600.0 * 1000.0));

			// TD-36: Phase 13 is 100% synthetic — use InitializeSynthetic so it never gates on Footage.
			FootageSessionEnv env;
			if (!env.InitializeSynthetic(kTestName, "vp-soak-p13"))
				return;

			// B2: Failure- and crash-preserving manifest scope decoupled from TempFolderScope (env.shotsFolder).
			// Writes & flushes session_seed.txt BEFORE Run 0; preserves %TEMP% manifest folder on Assert failure!
			Phase13ManifestScope manifestScope(seed);
			Logger::WriteMessage(("Phase 13 Scope: stability/leak/latency/chaos + embedded 18-patch strip & static-twin sanity "
				"(seed=" + std::to_string(seed) + ", startRun=" + std::to_string(startRunIndex) +
				", singleReplay=" + std::string(singleReplay ? "1 [reproduces single-run faults; use VP_SOAK_RUN_FROM=0 + VP_SOAK_RUNS=k+1 for cumulative state]" : "0") + ")\n").c_str());

			const std::string origCfgPath = env.shotsFolder->Path() + "\\phase13-orig-spotcheck.cfg";
			const std::string twinOffCfgPath = env.shotsFolder->Path() + "\\phase13-twin-off.cfg";
			{
				const SoakProfileSections origSec = MakeProbeSec(
					"temporal_dither: off\n", "", "", "", "", "", "pipeline_original_pathway: on\n");
				std::ofstream fo(origCfgPath, std::ios::trunc);
				fo << origSec.Build("standard", false);

				const SoakProfileSections twinSec = MakeProbeSec(
					"deband_vp: off\nadaptive_downscale: off\nupscale_route: off\n"
					"optical_flow: off\ndejudder_strength: 0\ntemporal_dither: off\n"
					"appearance: off\nsdr_tone_shape: off\npreserve_extended_range: on\n"
					"latency_mode: standard\ntd_games_mode: off\ngrain_separation: off\n"
					"output_depth: auto\nhdr10_plus: off\nfast_objects: off\n");
				std::ofstream ft(twinOffCfgPath, std::ios::trunc);
				ft << twinSec.Build("gpu", false);
			}

			// B1: Fixed canonical 1080p60 P010 reference probe leg for unconfounded active-state OLS leak &
			// latency-drift regression (eliminates resolution/format/rate/stall confounding across random legs!).
			const std::vector<BYTE> canonicalRefFrame = BuildGrainAndEdgeFrameP010(1920, 1080, seed ^ 0xCA001CA1ULL, 3.0, 2.5);
			const SoakProfileSections canonicalSec = MakeProbeSec(
				"deband_vp: on\ndetail_pulse_stabilise: on\nappearance: off\n");
			struct CanonicalCheckpoint
			{
				double vramMiB = 0.0;
				double privMiB = 0.0;
				double medianLatMs = 0.0;
				uint32_t maxHandles = 0;
			};
			auto runCanonicalCheckpoint = [&](const std::string& tag) -> CanonicalCheckpoint {
				SoakLegOptions optCan;
				optCan.name = "Phase13-CanonicalRef-" + tag;
				optCan.useSections = true;
				optCan.sections = canonicalSec;
				optCan.width = 1920; optCan.height = 1080;
				optCan.windowWidth = 1920; optCan.windowHeight = 1080;
				optCan.encoding = VideoFrameEncoding::P010;
				optCan.rateNum = 60000; optCan.rateDen = 1001;
				optCan.framePeriodMs = 17;
				optCan.warmupFrames = 8;
				optCan.totalFrames = 28;
				optCan.memorySampleStride = 4;
				optCan.latencySampleStride = 4;
				const SoakLegResult legCan = RunSoakLeg(optCan, { canonicalRefFrame }, env.nvMon, env.cfgPath);
				AssertLegHealthy(optCan.name, legCan, 0u);
				Assert::IsTrue(!legCan.memorySamples.empty() && !legCan.latencySamples.empty(),
					WideOf(optCan.name + ": missing canonical memory/latency samples").c_str());
				std::vector<double> vr, pr, lt;
				uint32_t maxH = 0;
				for (const MemorySample& ms : legCan.memorySamples)
				{
					vr.push_back(ms.vramMiB);
					pr.push_back(ms.privateBytesMiB);
					if (ms.handleCount > maxH) maxH = ms.handleCount;
				}
				// P-LATENCY L1: the drift OLS must track real capture-to-submit latency, so only fresh gauge samples count.
				// R1-B1: a stale sample in the canonical window fails as a render stall, never filtered.
				for (const LatencySample& ls : RequireStallFreeLatencyWindow(legCan.latencySamples, kLatencyWindowPhase13Canonical, optCan.name))
					lt.push_back(ls.exitLatencyMs);
				CanonicalCheckpoint ck;
				ck.vramMiB = ComputeTimingStats(vr).p50;
				ck.privMiB = ComputeTimingStats(pr).p50;
				ck.medianLatMs = ComputeTimingStats(lt).p50;
				ck.maxHandles = maxH;
				return ck;
			};

			// B1, M9 & HIGH-3: Anchor canonical active & post-close quiescent OLS/handle baselines AFTER an initial
			// 10-run warmup block so one-time lazy init (NVOF/CUDA, 4K rings, WIC, Barco) never biases the OLS slope!
			static constexpr int kBaselineWarmupRuns = 10;
			std::vector<double> canonTicks, canonVramMiB, canonPrivMiB, canonLatMs;
			std::vector<double> quietTicks, quietVramMiB, quietPrivMiB;
			uint32_t baselineActiveHandles = 0;
			uint32_t baselineQuietHandles = 0;
			bool baselinesAnchored = false;
			uint64_t baselineAnchorFrames = 0;
			uint64_t cumulativeFrames = 0;
			int runsCompleted = 0;

			auto checkCanonicalAndQuiescentEnvelopes = [&](uint64_t atRunIdx, bool forceCanonical) {
				if (!baselinesAnchored)
					return;
				const uint64_t postWarmupFrames = (cumulativeFrames > baselineAnchorFrames)
					? (cumulativeFrames - baselineAnchorFrames) : 0ULL;
				if (forceCanonical)
				{
					const CanonicalCheckpoint ck = runCanonicalCheckpoint("run-" + std::to_string(atRunIdx));
					canonTicks.push_back(static_cast<double>(postWarmupFrames));
					canonVramMiB.push_back(ck.vramMiB);
					canonPrivMiB.push_back(ck.privMiB);
					canonLatMs.push_back(ck.medianLatMs);
					if (baselineActiveHandles > 0)
					{
						Assert::IsTrue(ck.maxHandles <= baselineActiveHandles + 64u,
							WideOf("Phase 13 (B1/M9) canonical active handle leak at run " + std::to_string(atRunIdx) +
								": handles=" + std::to_string(ck.maxHandles) + " vs baseline=" +
								std::to_string(baselineActiveHandles)).c_str());
					}
					if (postWarmupFrames >= 3000u && canonTicks.size() >= 3u)
					{
						const double vramSlope = ComputeOlsSlopePer100Frames(canonTicks, canonVramMiB);
						const double privSlope = ComputeOlsSlopePer100Frames(canonTicks, canonPrivMiB);
						const double latSlope = ComputeOlsSlopePer100Frames(canonTicks, canonLatMs);
						Assert::IsTrue(vramSlope <= 0.005,
							WideOf("Phase 13 (B1) canonical active VRAM leak at run " + std::to_string(atRunIdx) +
								": OLS=" + std::to_string(vramSlope) + " MiB/100f > 0.005").c_str());
						Assert::IsTrue(privSlope <= 0.01,
							WideOf("Phase 13 (B1) canonical active RAM leak at run " + std::to_string(atRunIdx) +
								": OLS=" + std::to_string(privSlope) + " MiB/100f > 0.01").c_str());
						Assert::IsTrue(std::fabs(latSlope) <= 0.05,
							WideOf("Phase 13 (B1) canonical active ExitLatencyMs drift at run " + std::to_string(atRunIdx) +
								": OLS=" + std::to_string(latSlope) + " ms/100f > 0.05").c_str());
					}
				}
				if (postWarmupFrames >= 3000u && quietTicks.size() >= 10u)
				{
					const double qVramSlope = ComputeOlsSlopePer100Frames(quietTicks, quietVramMiB);
					const double qPrivSlope = ComputeOlsSlopePer100Frames(quietTicks, quietPrivMiB);
					Assert::IsTrue(qVramSlope <= 0.005,
						WideOf("Phase 13 (B1) post-close quiescent VRAM leak at run " + std::to_string(atRunIdx) +
							": OLS=" + std::to_string(qVramSlope) + " MiB/100f > 0.005").c_str());
					Assert::IsTrue(qPrivSlope <= 0.01,
						WideOf("Phase 13 (B1) post-close quiescent RAM leak at run " + std::to_string(atRunIdx) +
							": OLS=" + std::to_string(qPrivSlope) + " MiB/100f > 0.01").c_str());
				}
			};

			uint64_t lastRunIdx = startRunIndex;
			for (uint64_t runIdx = startRunIndex; ; ++runIdx)
			{
				if (!singleReplay)
				{
					if (maxRuns > 0 && runsCompleted >= maxRuns)
						break;
					if (maxRuns == 0 && std::chrono::steady_clock::now() >= deadline)
						break;
				}
				lastRunIdx = runIdx;

				const ChaosRunPlan plan = GenerateChaosRunPlan(seed, runIdx);
				const PowerStatusSnapshot runPwr = QueryPowerStatus();
				const GpuTelemetrySnapshot runGpu = env.nvml.Query();
				const std::string envSummary = runPwr.Format() + "; " + runGpu.Format();
				// B2: Flush per-run manifest + STARTED jsonl record BEFORE run execution!
				manifestScope.BeginRun(plan, envSummary);
				Phase13RunResultGuard runGuard(manifestScope, runIdx);

				double runMedianLatMs = 0.0;
				{
					// Build format-matched deterministic signal frames for this randomized plan.
					VideoFrameEncoding enc = VideoFrameEncoding::P010;
					EOTF eotf = EOTF::SDR;
					ColorSpace cs = ColorSpace::REC_709;
					bool isDv = false;
					std::vector<BYTE> baseFrame, altFrame;

					if (plan.format == ChaosFormat::R210DvTunnel || plan.format == ChaosFormat::BgraDvTunnel)
					{
						enc = (plan.format == ChaosFormat::R210DvTunnel) ? VideoFrameEncoding::R210 : VideoFrameEncoding::BGRA_8BIT;
						isDv = true;
						DvTunnelSpec ds;
						ds.width = plan.width; ds.height = plan.height;
						ds.encoding = enc;
						ds.includeL5 = (plan.aspect == ChaosAspect::Scope239);
						ds.l5TopBottom = (plan.aspect == ChaosAspect::Scope239) ? 140u : 0u;
						ds.includeL8 = true;
						ds.frameIndex = static_cast<int>(runIdx);
						baseFrame = BuildDvTunnelFrame(ds);
						ds.sceneRefresh = 1;
						ds.frameIndex = static_cast<int>(runIdx + 17);
						altFrame = BuildDvTunnelFrame(ds);
					}
					else if (plan.format == ChaosFormat::R12L)
					{
						enc = VideoFrameEncoding::R12L;
						baseFrame = BuildFineRampR12L(plan.width, plan.height, 64, 64);
						altFrame = BuildFineRampR12L(plan.width, plan.height, 96, 96);
					}
					else if (plan.format == ChaosFormat::P210)
					{
						enc = VideoFrameEncoding::P210;
						if (plan.transfer == ChaosTransfer::Hdr10Pq) { eotf = EOTF::PQ; cs = ColorSpace::BT_2020; }
						else if (plan.transfer == ChaosTransfer::Hlg2020) { eotf = EOTF::HLG; cs = ColorSpace::BT_2020; }
						baseFrame = BuildGrainAndEdgeFrameP210(plan.width, plan.height, MixSeed64(seed, runIdx), 3.0, 2.5);
						altFrame = BuildGrainAndEdgeFrameP210(plan.width, plan.height, MixSeed64(seed, runIdx + 999), 5.0, 3.0, 620, 0);
						if (plan.aspect == ChaosAspect::Scope239)
							ApplyLetterboxP210(baseFrame, plan.width, plan.height, plan.height / 8, plan.height / 8);
						// H6: Embed 18-patch verification strip in non-DV P210 baseFrame.
						EmbedSoakVerificationStripP210(baseFrame, plan.width, plan.height);
					}
					else
					{
						enc = VideoFrameEncoding::P010;
						if (plan.transfer == ChaosTransfer::Hdr10Pq)
						{
							eotf = EOTF::PQ; cs = ColorSpace::BT_2020;
							baseFrame = BuildPqGreyscalePatchFrameP010(plan.width, plan.height, { 10, 50, 100, 203, 400, 700, 1000 });
							altFrame = BuildPqGreyscalePatchFrameP010(plan.width, plan.height, { 20, 80, 180, 350, 600, 850, 1000 });
						}
						else if (plan.transfer == ChaosTransfer::Hlg2020)
						{
							eotf = EOTF::HLG; cs = ColorSpace::BT_2020;
							baseFrame = BuildHlgRampFrameP010(plan.width, plan.height);
							altFrame = BuildGrainAndEdgeFrameP010(plan.width, plan.height, MixSeed64(seed, runIdx), 3.0, 2.5, 500, 0);
						}
						else
						{
							baseFrame = BuildGrainAndEdgeFrameP010(plan.width, plan.height, MixSeed64(seed, runIdx), 3.0, 2.5);
							altFrame = BuildCutPairShotAShotB(plan.width, plan.height, static_cast<int>(runIdx), true, seed);
						}
						if (plan.aspect == ChaosAspect::Scope239)
							ApplyLetterboxP010(baseFrame, plan.width, plan.height, plan.height / 8, plan.height / 8);
						else if (plan.aspect == ChaosAspect::Pillar43)
							ApplyPillarboxP010(baseFrame, plan.width, plan.height, plan.width / 8, plan.width / 8);
						// H6: Embed 18-patch verification strip in non-DV P010 baseFrame (inside active [25%, 53%] x [25%, 28%]).
						EmbedSoakVerificationStripP010(baseFrame, plan.width, plan.height);
					}

					// H6: Prebuild real alternate resolution AND alternate encoding (P010 <-> P210 <-> R12L) buffers
					// for live mid-stream ResolutionFormatSwitch events on non-DV runs!
					const int altSrcW = (plan.width == 1920) ? 1280 : 1920;
					const int altSrcH = (plan.height == 1080) ? 720 : 1080;
					std::vector<BYTE> altResP010, altEncP210, altEncR12L;
					if (!isDv)
					{
						altResP010 = BuildGrainAndEdgeFrameP010(altSrcW, altSrcH, MixSeed64(seed, runIdx + 5555), 3.0, 2.5);
						altEncP210 = BuildGrainAndEdgeFrameP210(1920, 1080, MixSeed64(seed, runIdx + 6666), 3.0, 2.5);
						altEncR12L = BuildFineRampR12L(1920, 1080, 64, 64);
					}

					// HIGH-2 & DELTA-BLOCKER-1: Write schema-valid toggled live config file for LiveSettingsToggle events!
					const std::string capPath = isDv ? "standard" : "gpu";
					const std::string liveToggleCfgPath = env.shotsFolder->Path() + "\\phase13-live-toggle.cfg";
					{
						ChaosRunPlan toggledPlan = plan;
						toggledPlan.features.debandVp = !plan.features.debandVp;
						toggledPlan.features.appearanceLivingLit = !plan.features.appearanceLivingLit;
						// Wave A + Wave B live settings toggle coverage
						toggledPlan.features.latencyMode =
							(plan.features.latencyMode == "standard") ? "games" :
							(plan.features.latencyMode == "games") ? "competitive" :
							(plan.features.latencyMode == "competitive") ? "avr_safe" : "standard";
						toggledPlan.features.tdGamesMode = !plan.features.tdGamesMode;
						toggledPlan.features.grainSeparation =
							(plan.features.grainSeparation == "off") ? "auto" :
							(plan.features.grainSeparation == "auto") ? "lean" :
							(plan.features.grainSeparation == "lean") ? "minimal" : "off";
						toggledPlan.features.grainSepRepeatGateAuto = !plan.features.grainSepRepeatGateAuto;
						toggledPlan.features.outputDepth =
							(plan.features.outputDepth == "auto") ? "10" :
							(plan.features.outputDepth == "10") ? "8" :
							(plan.features.outputDepth == "8") ? "12" : "auto";
						toggledPlan.features.hdr10PlusAuto = !plan.features.hdr10PlusAuto;
						toggledPlan.features.tdLookaheadFrames = (plan.features.tdLookaheadFrames == 6) ? 4 : 6;
						toggledPlan.features.fastObjects = !plan.features.fastObjects;
						toggledPlan.features.conditionalSidecarWhen = !plan.features.conditionalSidecarWhen;
						std::ofstream ft(liveToggleCfgPath, std::ios::trunc);
						ft << toggledPlan.BuildConfigText(capPath);
					}

					bool planHasFlip = plan.features.liveOriginalToggle;
					for (const ChaosEvent& ev : plan.events)
					{
						if (ev.kind == ChaosEventKind::PathwayOriginalFlip)
							planHasFlip = true;
					}

					// DELTA-MEDIUM-2: Capture clean fresh-latch Original baseline BEFORE the latch-preserving
					// VP-V -> Original -> VP-V round-trip so RunningPathway is never disrupted mid-transition!
					std::string cleanOrigSha;
					if (planHasFlip)
					{
						SoakLegOptions optCleanOrig;
						optCleanOrig.name = "Phase13-Run-" + std::to_string(runIdx) + "-CleanOrigBaseline";
						optCleanOrig.expectShaderCounter = false;   // soak-shader: Original pathway, counter expected inactive
						optCleanOrig.plainConfig = true;
						optCleanOrig.configText = ReadFileText(origCfgPath);
						optCleanOrig.width = plan.width; optCleanOrig.height = plan.height;
						optCleanOrig.windowWidth = plan.windowWidth; optCleanOrig.windowHeight = plan.windowHeight;
						optCleanOrig.encoding = enc; optCleanOrig.eotf = eotf; optCleanOrig.colorspace = cs; optCleanOrig.dolbyVisionTunnel = isDv;
						optCleanOrig.applySnapshotBeforeBuild = true;
						optCleanOrig.resetLatchAroundRun = true;
						optCleanOrig.totalFrames = 14; optCleanOrig.warmupFrames = 4;
						optCleanOrig.captureAtFrames = { 10 };
						const SoakLegResult legCleanOrig = RunSoakLeg(optCleanOrig, { baseFrame }, env.nvMon, env.cfgPath);
						AssertLegHealthy(optCleanOrig.name, legCleanOrig, 1u, /*checkAttribution=*/false);
						AssertOriginalLegHasNoComputeOnce(optCleanOrig.name, legCleanOrig);
						const CaptureVerification cvCleanOrig = VerifyCaptureJson(legCleanOrig.captureJsons[0], plan.windowWidth, plan.windowHeight);
						Assert::IsTrue(cvCleanOrig.valid);
						cleanOrigSha = cvCleanOrig.sha256;
						DeleteCaptureFiles(legCleanOrig.captureJsons[0]);
					}

					// DELTA-BLOCKER-2: Provide loopback Barco transport whenever LED drive is enabled in the chaos plan!
					std::unique_ptr<LoopbackBarcoProjector> barco;
					if (plan.features.ledDrive)
						barco.reset(new LoopbackBarcoProjector());

					// H6: Capture clean post-warmup frame (f=12, leaving >= 8 frames before earliest chaos event at f>=20)
					// AND final post-chaos frame (f=totalFrames-4)!
					const int cleanCapFrame = 12;
					const int finalCapFrame = plan.totalFrames - 4;

					SoakLegOptions opt;
					opt.name = "Phase13-Run-" + std::to_string(runIdx);
					opt.plainConfig = true;
					opt.configText = plan.BuildConfigText(capPath);
					opt.capturePath = capPath;
					opt.width = plan.width;
					opt.height = plan.height;
					opt.windowWidth = plan.windowWidth;
					opt.windowHeight = plan.windowHeight;
					opt.encoding = enc;
					opt.eotf = eotf;
					opt.colorspace = cs;
					opt.dolbyVisionTunnel = isDv;
					opt.rateNum = plan.rateNum;
					opt.rateDen = plan.rateDen;
					opt.framePeriodMs = (std::max)(14, static_cast<int>(std::llround(1000.0 * plan.rateDen / (std::max)(1, plan.rateNum))));
					opt.warmupFrames = 10;
					opt.totalFrames = plan.totalFrames;
					opt.applySnapshotBeforeBuild = true;
					if (planHasFlip)
					{
						opt.overrideResetLatchAfter = true;
						opt.resetLatchAfterRun = false; // preserve real latch into PostFlipOriginal!
					}
					opt.memorySampleStride = 20;
					opt.latencySampleStride = 20;
					opt.captureAtFrames = { cleanCapFrame, finalCapFrame };

					bool useAlt = false;
					bool barsActive = false;
					int formatMode = 0; // 0 = base plan, 1 = altResP010, 2 = P210 1080p, 3 = R12L 1080p
					VideoFrameEncoding curEnc = enc;
					int curSrcW = plan.width;
					int curSrcH = plan.height;
					int curWinW = plan.windowWidth;
					int curWinH = plan.windowHeight;
					int capExpectedW = plan.windowWidth;
					int capExpectedH = plan.windowHeight;
					int fadeCountdown = 0;
					bool hadLiveSettingsOrFormatChange = false;
					bool flipScheduled = plan.features.liveOriginalToggle;
					bool flipRestartRequested = false;
					// SW-HARNESS item 10 (audit L-8): OnVideoState(false) is answered with a renderer rebuild, so the rebuild
					// count is the assertion. Derivation of the expected count from the scripted switches: Bill's IRenderer
					// contract (LibplaceboVideoRenderer::OnVideoState) returns false, "requesting fresh construction", for a
					// change of display mode (size or rate) or frame encoding against the state the renderer holds, and
					// accepts a state equal in both. A frame whose scripted ResolutionFormatSwitch(es) present a (width, height,
					// encoding) other than the held one therefore needs exactly one rebuild (two switches clamped onto one frame
					// still rebuild once, with the last state); a switch back to the held source needs none. The rate never
					// changes inside a run. heldW/H/Enc follow what the renderer holds: an accepted state, or the rebuild's.
					int expectedFormatRebuilds = 0;
					int formatRebuildsRequested = 0;
					VideoFrameEncoding heldEnc = enc;
					int heldSrcW = plan.width;
					int heldSrcH = plan.height;
					// L2: the span "after the first frame" is judged up to the first contract change (cut below) or the leg's end.
					FirstFrameCompileCut firstFrameCut;
					size_t evCursor = 0;
					static const std::array<std::pair<int, int>, 4> kResizeCycle = { {
						{ 1920, 1080 }, { 1280, 720 }, { 2561, 1441 }, { 1920, 1080 }
					} };
					std::vector<BYTE> scratchTransformed;

					opt.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr& st, std::vector<BYTE>& slotBuf) -> FrameAction {
						FrameAction act;
						bool expectRebuildThisFrame = false;
						while (evCursor < plan.events.size() && plan.events[evCursor].atFrame <= f)
						{
							const ChaosEvent& ev = plan.events[evCursor++];
							switch (ev.kind)
							{
							case ChaosEventKind::HardCut:
								useAlt = !useAlt;
								break;
							case ChaosEventKind::Fade:
								fadeCountdown = 6;
								break;
							case ChaosEventKind::AspectBarToggle:
								barsActive = !barsActive;
								break;
							case ChaosEventKind::ResolutionFormatSwitch:
							{
								firstFrameCut.Take(h.renderer, h.extension, "a window/format switch at frame " + std::to_string(f));   // L2: contract change
								const auto& ws = kResizeCycle[static_cast<size_t>(ev.param) % kResizeCycle.size()];
								if (h.ResizeWindow(ws.first, ws.second))
								{
									curWinW = ws.first;
									curWinH = ws.second;
								}
								if (!isDv)
								{
									// H6: Cycle real mid-stream resolution AND encoding switches (P010 <-> P210 <-> R12L)!
									formatMode = (formatMode + 1) % 4;
									if (formatMode == 0)
									{
										curEnc = enc; curSrcW = plan.width; curSrcH = plan.height;
									}
									else if (formatMode == 1)
									{
										curEnc = VideoFrameEncoding::P010; curSrcW = altSrcW; curSrcH = altSrcH;
									}
									else if (formatMode == 2)
									{
										curEnc = VideoFrameEncoding::P210; curSrcW = 1920; curSrcH = 1080;
									}
									else
									{
										curEnc = VideoFrameEncoding::R12L; curSrcW = 1920; curSrcH = 1080;
									}
									if (curEnc != heldEnc || curSrcW != heldSrcW || curSrcH != heldSrcH)
										expectRebuildThisFrame = true;
									st = MakeVideoState(curSrcW, curSrcH, curEnc, plan.rateNum, plan.rateDen,
										eotf, cs, 1000.0, 250.0, false);
									if (!h.renderer->OnVideoState(st))
									{
										act.rebuildRendererForState = true;
									}
									else
									{
										heldEnc = curEnc;
										heldSrcW = curSrcW;
										heldSrcH = curSrcH;
									}
									hadLiveSettingsOrFormatChange = true;
								}
								break;
							}
							case ChaosEventKind::SeekFlush:
								act.resetBefore = true;
								break;
							case ChaosEventKind::BriefStall:
								act.stallAfterMs = ev.param;
								break;
							case ChaosEventKind::LateFrameBurst:
								act.stallAfterMs = 45;
								break;
							case ChaosEventKind::LiveSettingsToggle:
							{
								firstFrameCut.Take(h.renderer, h.extension, "a live settings toggle at frame " + std::to_string(f));   // L2: contract change
								bool lr = false, ll = false;
								ApplyConfigLiveOrAssert(*h.renderer, liveToggleCfgPath, lr, ll, opt.name + " live settings toggle");
								VpvCalls::SetAmbientLux(h.extension, 10.0 + static_cast<double>(ev.param * 25), true, static_cast<double>(f) * 0.03);
								hadLiveSettingsOrFormatChange = true;
								break;
							}
							case ChaosEventKind::PathwayOriginalFlip:
								flipScheduled = true;
								break;
							default:
								break;
							}
						}
						if (expectRebuildThisFrame)
							++expectedFormatRebuilds;
						if (act.rebuildRendererForState)
						{
							// The runner rebuilds once, with the frame's last state (st).
							++formatRebuildsRequested;
							heldEnc = curEnc;
							heldSrcW = curSrcW;
							heldSrcH = curSrcH;
						}
						if (f == finalCapFrame)
						{
							capExpectedW = curWinW;
							capExpectedH = curWinH;
						}
						const std::vector<BYTE>& baseSrc =
							(formatMode == 1) ? altResP010 :
							(formatMode == 2) ? altEncP210 :
							(formatMode == 3) ? altEncR12L :
							(useAlt ? altFrame : baseFrame);
						if ((curEnc == VideoFrameEncoding::P010 || curEnc == VideoFrameEncoding::P210) &&
							(fadeCountdown > 0 || barsActive))
						{
							scratchTransformed = baseSrc;
							if (fadeCountdown > 0)
							{
								const double gain = static_cast<double>(fadeCountdown) / 6.0;
								if (curEnc == VideoFrameEncoding::P010)
									ApplyFadeScaleP010(scratchTransformed, curSrcW, curSrcH, gain);
								else
									ApplyFadeScaleP210(scratchTransformed, curSrcW, curSrcH, gain);
								--fadeCountdown;
							}
							if (barsActive)
							{
								if (curEnc == VideoFrameEncoding::P010)
									ApplyLetterboxP010(scratchTransformed, curSrcW, curSrcH, curSrcH / 8, curSrcH / 8);
								else
									ApplyLetterboxP210(scratchTransformed, curSrcW, curSrcH, curSrcH / 8, curSrcH / 8);
							}
							if (slotBuf.size() < scratchTransformed.size())
								slotBuf.resize(scratchTransformed.size(), 0);
							std::memcpy(slotBuf.data(), scratchTransformed.data(), scratchTransformed.size());
						}
						else
						{
							if (slotBuf.size() < baseSrc.size())
								slotBuf.resize(baseSrc.size(), 0);
							std::memcpy(slotBuf.data(), baseSrc.data(), baseSrc.size());
						}
						return act;
					};
					opt.afterLastFrame = [&](SoakRendererHandle& h, VideoStateComPtr&) {
						// L2: the leg's end (after RunSoakLeg's capture wait, so the last captured frame has rendered); before the flip.
						firstFrameCut.Take(h.renderer, h.extension, "the leg's end");
						if (flipScheduled)
						{
							bool live = false;
							ApplyConfigLiveOrAssert(*h.renderer, origCfgPath, flipRestartRequested, live,
								opt.name + " live VP-V -> Original flip");
						}
					};

					const SoakLegResult leg = RunSoakLeg(opt, {}, env.nvMon, env.cfgPath);
					// L2 GPU acceptance (l2-warm-spec.md): no render-thread shader compile on any frame after the first frame window,
					// the post-reset frames included, up to the first contract change. Judged before the leg's other checks so a
					// frame-2 compile is reported as itself; the B1 verdict is attached because such a compile is also a render stall.
					{
						std::string compileWhy;
						const bool compileClean = JudgeCompilesAfterFirstFrame(firstFrameCut, compileWhy);
						std::string b1;
						if (!compileClean)
						{
							const double b1MaxMs = RateAwareMaxMedianLatencyMs(plan.rateNum, plan.rateDen);
							const LatencyGaugeVerdict b1V = EvaluateLegLatency(leg.latencySamples, b1MaxMs, opt.name + " (B1)");
							b1 = b1V.Passed() ? "\nB1: passed" : "\nB1: " + b1V.message;
						}
						Assert::IsTrue(compileClean, WideOf(opt.name + " (L2): " + compileWhy + CompileOwnerLines(leg.log, 24) + b1).c_str());
						Logger::WriteMessage((opt.name + " (L2): " + compileWhy + "\n").c_str());
					}
					AssertLegHealthy(opt.name, leg, 2u);
					// SW-HARNESS item 10 (audit L-8): every material format switch was answered by exactly one rebuild, and the
					// runner performed each one the switches requested (a renderer that accepted a size/encoding change live,
					// or rejected an identical source, or a runner that dropped the rebuild, fails here).
					Assert::AreEqual(expectedFormatRebuilds, formatRebuildsRequested,
						WideOf(opt.name + " (L-8): OnVideoState(false) count differs from the scripted material format switches").c_str());
					Assert::AreEqual(expectedFormatRebuilds, leg.stateRebuilds,
						WideOf(opt.name + " (L-8): renderer rebuilds performed differ from the scripted material format switches").c_str());
					Assert::AreEqual(0, leg.exactTokens.slotReleaseExactOrderErrors);
					Assert::AreEqual(0, leg.exactTokens.orderError);
					Assert::AreEqual(0, leg.exactTokens.fillDeclined);
					if (!hadLiveSettingsOrFormatChange)
					{
						Assert::AreEqual(0, leg.postWarmupShaderCompiles,
							WideOf(opt.name + ": unexpected post-warmup shader compiles during steady run").c_str());
					}

					// H6: Verify clean post-warmup capture (f=12) with 18-patch strip + end-of-run post-chaos capture!
					CapturedImage10 cleanImg;
					const CaptureVerification cvClean = VerifyCaptureJson(leg.captureJsons[0], plan.windowWidth, plan.windowHeight, &cleanImg);
					Assert::IsTrue(cvClean.valid, WideOf(opt.name + ": invalid/corrupt clean pre-chaos capture").c_str());
					DeleteCaptureFiles(leg.captureJsons[0]);

					if (!isDv && (enc == VideoFrameEncoding::P010 || enc == VideoFrameEncoding::P210) &&
						(plan.aspect == ChaosAspect::Full16x9 || plan.aspect == ChaosAspect::Uhd4k))
					{
						// HIGH-4 / DELTA-BLOCKER-1: Gate uniform-step secant bound to SDR/HLG without LED gain boost;
						// only require strict patchY[17] > patchY[16] + 1.0 when actual_dxgi_encoding is studio/limited
						// (on FULL_G22_P709 R10G10B10A2_UNORM, Y=940 already maps to 1023 so WTW clamps to 1023).
						const bool isStudioOutput = (UpperOf(cvClean.actualDxgiEncoding).find("STUDIO_") != std::string::npos);
						const bool checkUniformSecant = (plan.transfer != ChaosTransfer::Hdr10Pq) && !plan.features.ledDrive;
						const bool checkWtwAboveWhite = isStudioOutput && (plan.transfer == ChaosTransfer::Sdr709 &&
							!plan.features.sdrToneShape && !plan.features.ledDrive && !plan.features.appearanceOn);
						const SoakStripResult strip = EvaluateSoakVerificationStrip(
							cleanImg, plan.width, plan.height, cs == ColorSpace::BT_2020,
							checkWtwAboveWhite, checkUniformSecant);
						Assert::IsTrue(strip.Passed(),
							WideOf(opt.name + " (H6) embedded 18-patch strip failed: mono=" +
								std::to_string(strip.monotonicPassed) + " secant=" + std::to_string(strip.secantPassed) +
								" btbWtw=" + std::to_string(strip.btbWtwOrderPassed) +
								" span=" + std::to_string(strip.rampSpan) +
								" worstPatch=" + std::to_string(strip.worstPatchIdx)).c_str());
					}

					// H6: Periodic all-features-off static twin check (every 5 non-DV runs) guarding against silent
					// luminance collapse or blow-up under randomized feature combinations!
					if (!isDv && (enc == VideoFrameEncoding::P010 || enc == VideoFrameEncoding::P210) &&
						(runsCompleted % 5 == 0))
					{
						SoakLegOptions optTwin;
						optTwin.name = opt.name + "-AllOffTwin";
						optTwin.plainConfig = true;
						optTwin.configText = ReadFileText(twinOffCfgPath);
						optTwin.width = plan.width; optTwin.height = plan.height;
						optTwin.windowWidth = plan.windowWidth; optTwin.windowHeight = plan.windowHeight;
						optTwin.encoding = enc; optTwin.eotf = eotf; optTwin.colorspace = cs;
						optTwin.totalFrames = 14; optTwin.warmupFrames = 4;
						optTwin.captureAtFrames = { 10 };
						const SoakLegResult legTwin = RunSoakLeg(optTwin, { baseFrame }, env.nvMon, env.cfgPath);
						AssertLegHealthy(optTwin.name, legTwin, 1u);
						CapturedImage10 twinImg;
						const CaptureVerification cvTwin = VerifyCaptureJson(legTwin.captureJsons[0], plan.windowWidth, plan.windowHeight, &twinImg);
						Assert::IsTrue(cvTwin.valid, WideOf(optTwin.name + ": invalid static twin capture").c_str());
						DeleteCaptureFiles(legTwin.captureJsons[0]);
						const RectInt midRoi{ plan.windowWidth / 4, plan.windowHeight / 4,
							(plan.windowWidth * 3) / 4, (plan.windowHeight * 3) / 4 };
						const double meanActive = MeasureMeanLuma10(cleanImg, midRoi, cs == ColorSpace::BT_2020);
						const double meanTwin = MeasureMeanLuma10(twinImg, midRoi, cs == ColorSpace::BT_2020);
						// SW-HARNESS item 1 (audit S07 S8): the bar is derived from the features this run enabled
						// (SoakInvariants::DeriveStaticTwinLumaBar; was a fixed 0.30x..2.50x + 20 codes). The output's code
						// range comes from the capture's own DXGI encoding: studio (64..940) or full (0..1023) 10-bit.
						const bool studioOut = (UpperOf(cvClean.actualDxgiEncoding).find("STUDIO_") != std::string::npos);
						const double blackCode = studioOut ? 64.0 : 0.0;
						const double whiteCode = studioOut ? 940.0 : 1023.0;
						double reportedLedGain = 1.0;
						bool ledGainOn = false;
						if (plan.features.ledDrive && !ParseLedDrivePictureGain(leg.ledStatus, reportedLedGain, ledGainOn))
							reportedLedGain = 1.0;
						const StaticTwinLumaBar twinBar = DeriveStaticTwinLumaBar(meanTwin, blackCode, whiteCode, plan.features,
							ledGainOn ? reportedLedGain : 1.0);
						Assert::IsTrue(twinBar.valid,
							WideOf(optTwin.name + " (H6) all-off twin is not a picture: " + twinBar.derivation).c_str());
						Assert::IsTrue(twinBar.Contains(meanActive),
							WideOf(opt.name + " (H6) static-twin luminance outside the derived bar (active=" +
								std::to_string(meanActive) + " vs twin=" + std::to_string(meanTwin) + "; " + twinBar.derivation + ")").c_str());
					}

					const CaptureVerification cvFinal = VerifyCaptureJson(leg.captureJsons[1], capExpectedW, capExpectedH);
					Assert::IsTrue(cvFinal.valid, WideOf(opt.name + ": invalid/corrupt/black post-chaos capture").c_str());
					DeleteCaptureFiles(leg.captureJsons[1]);

					// B1: Per-run stall-free median latency bounded by rate-aware physics ceiling (never hardcoded 250 ms!).
					// P-LATENCY L1: ExitLatencyMs is a last-submit gauge, so "stall-free" is now proven per sample from the
					// renderer's submission counter: the median covers fresh samples only, and any stale sample (render stall
					// in the measured window) fails explicitly with the per-sample list instead of posing as a latency value.
					// No samples or no counter also fail closed (latency unproven).
					{
						const double maxAllowedMs = RateAwareMaxMedianLatencyMs(plan.rateNum, plan.rateDen);
						const LatencyGaugeVerdict latV = EvaluateLegLatency(leg.latencySamples, maxAllowedMs, opt.name + " (B1)");
						runMedianLatMs = latV.freshMedianMs;
						Assert::IsTrue(latV.Passed(), WideOf(latV.message).c_str());
					}

					// HIGH-2 & DELTA-MEDIUM-2: Real single-process VP-V -> Original -> VP-V pathway round-trip
					// (resetLatchAroundRun = false throughout!) proving bit-exact Original output vs clean baseline,
					// zero VP-V status leaks, AND clean return to VP-V in the same process!
					if (flipScheduled)
					{
						Assert::IsTrue(flipRestartRequested,
							WideOf(opt.name + ": live VP-V -> Original toggle must request renderer restart").c_str());

						SoakLegOptions optOrig;
						optOrig.name = opt.name + "-PostFlipOriginal";
						optOrig.expectShaderCounter = false;   // soak-shader: Original pathway, counter expected inactive
						optOrig.plainConfig = true;
						optOrig.configText = ReadFileText(origCfgPath);
						optOrig.width = plan.width; optOrig.height = plan.height;
						optOrig.windowWidth = plan.windowWidth; optOrig.windowHeight = plan.windowHeight;
						optOrig.encoding = enc; optOrig.eotf = eotf; optOrig.colorspace = cs; optOrig.dolbyVisionTunnel = isDv;
						optOrig.applySnapshotBeforeBuild = true;
						optOrig.resetLatchAroundRun = false; // Real same-process latch transition VP-V -> Original!
						optOrig.totalFrames = 14; optOrig.warmupFrames = 4;
						optOrig.captureAtFrames = { 10 };
						const SoakLegResult legOrig = RunSoakLeg(optOrig, { baseFrame }, env.nvMon, env.cfgPath);
						AssertLegHealthy(optOrig.name, legOrig, 1u, /*checkAttribution=*/false);
						AssertOriginalLegHasNoComputeOnce(optOrig.name, legOrig);
						const CaptureVerification cvFlippedOrig = VerifyCaptureJson(legOrig.captureJsons[0], plan.windowWidth, plan.windowHeight);
						Assert::IsTrue(cvFlippedOrig.valid);
						DeleteCaptureFiles(legOrig.captureJsons[0]);
						Assert::IsTrue(legOrig.vpModuleStatus.find("appearance:") == std::string::npos &&
							legOrig.vpModuleStatus.find("Dynamic Drive:") == std::string::npos &&
							legOrig.vpModuleStatus.find("fast_objects:") == std::string::npos &&
							legOrig.vpModuleStatus.find("HDR10+:") == std::string::npos,
							WideOf(optOrig.name + ": VP-V status leaked on Original pathway: " + legOrig.vpModuleStatus).c_str());
						Assert::AreEqual(cleanOrigSha, cvFlippedOrig.sha256,
							WideOf(opt.name + ": post-flip Original output diverged from clean Original baseline").c_str());

						// Real same-process return Original -> VP-V (reset latch only AFTER return completes!)
						SoakLegOptions optReturnVpv = optOrig;
						optReturnVpv.name = opt.name + "-ReturnToVpv";
						optReturnVpv.expectShaderCounter = true;   // soak-shader: back on VP-V (copied from an Original leg)
						optReturnVpv.configText = plan.BuildConfigText(capPath);
						optReturnVpv.resetLatchAroundRun = false;
						optReturnVpv.overrideResetLatchAfter = true;
						optReturnVpv.resetLatchAfterRun = true;
						const SoakLegResult legReturnVpv = RunSoakLeg(optReturnVpv, { baseFrame }, env.nvMon, env.cfgPath);
						AssertLegHealthy(optReturnVpv.name, legReturnVpv, 1u);
						const CaptureVerification cvRet = VerifyCaptureJson(legReturnVpv.captureJsons[0], plan.windowWidth, plan.windowHeight);
						Assert::IsTrue(cvRet.valid, WideOf(optReturnVpv.name + ": invalid capture after Original -> VP-V return").c_str());
						DeleteCaptureFiles(legReturnVpv.captureJsons[0]);
					}

					cumulativeFrames += static_cast<uint64_t>(leg.framesSent);
				} // barco, baseFrame, altFrame, altRes*, scratchTransformed all destroyed here BEFORE quiescent sample (M9)!

				// B1, M9 & HIGH-3: Sample post-close quiescent memory & handles cleanly (allowZero=true on post-close VRAM).
				double qWsMiB = 0.0, qPrivMiB = 0.0;
				NvidiaAdapterMonitor::QueryProcessRamMiB(qWsMiB, qPrivMiB);
				const double qVramMiB = env.nvMon.QueryLocalVramMiB(true);
				const uint32_t qHandles = GetCurrentProcessHandleCount();
				++runsCompleted;

				if (!singleReplay && !baselinesAnchored && runsCompleted >= kBaselineWarmupRuns)
				{
					// Anchor canonical active & post-close quiescent baselines AFTER initial 10-run warmup block.
					const CanonicalCheckpoint baseCan = runCanonicalCheckpoint("post-warmup-baseline");
					double postWs = 0.0, postPriv = 0.0;
					NvidiaAdapterMonitor::QueryProcessRamMiB(postWs, postPriv);
					const double postVram = env.nvMon.QueryLocalVramMiB(true);
					const uint32_t postHandles = GetCurrentProcessHandleCount();

					baselineAnchorFrames = cumulativeFrames;
					baselineActiveHandles = baseCan.maxHandles;
					baselineQuietHandles = postHandles;
					canonTicks.push_back(0.0);
					canonVramMiB.push_back(baseCan.vramMiB);
					canonPrivMiB.push_back(baseCan.privMiB);
					canonLatMs.push_back(baseCan.medianLatMs);
					quietTicks.push_back(0.0);
					quietVramMiB.push_back(postVram);
					quietPrivMiB.push_back(postPriv);
					baselinesAnchored = true;
				}
				else if (baselinesAnchored)
				{
					const uint64_t postWarmupFrames = (cumulativeFrames > baselineAnchorFrames)
						? (cumulativeFrames - baselineAnchorFrames) : 0ULL;
					quietTicks.push_back(static_cast<double>(postWarmupFrames));
					quietVramMiB.push_back(qVramMiB);
					quietPrivMiB.push_back(qPrivMiB);
					if (baselineQuietHandles > 0)
					{
						Assert::IsTrue(qHandles <= baselineQuietHandles + 64u,
							WideOf("Phase 13 (M9) post-close handle leak at run " + std::to_string(runIdx) +
								": handles=" + std::to_string(qHandles) + " vs baseline=" +
								std::to_string(baselineQuietHandles)).c_str());
					}
					const int postWarmupRuns = runsCompleted - kBaselineWarmupRuns;
					checkCanonicalAndQuiescentEnvelopes(runIdx, (!singleReplay && postWarmupRuns > 0 && (postWarmupRuns % 10 == 0)));
				}

				std::ostringstream passFields;
				passFields << "\"cumulative_frames\":" << cumulativeFrames
				           << ",\"median_lat_ms\":" << std::fixed << std::setprecision(2) << runMedianLatMs
				           << ",\"quiet_vram_mib\":" << qVramMiB
				           << ",\"quiet_priv_mib\":" << qPrivMiB
				           << ",\"quiet_handles\":" << qHandles;
				runGuard.MarkPassed(passFields.str());

				if (singleReplay)
					break;
			}

			// B1: Always capture a final canonical checkpoint if multi-run session anchored baselines and didn't just run one.
			if (!singleReplay && baselinesAnchored && ((runsCompleted - kBaselineWarmupRuns) % 10 != 0))
				checkCanonicalAndQuiescentEnvelopes(lastRunIdx, true);

			// B2: Session succeeded cleanly — allow %TEMP% manifest cleanup unless keep/custom dir requested!
			manifestScope.MarkSessionPassed();
		}

		// X4 A-6 follow-up (train reviewer): the deband-yield ORDER through the REAL host. ApplyVpvSettingsToImpl
		// (LvrHostAccess.inl) must run RefreshDebandYield BEFORE its `if (renderParams.deband_params)` grain block, so that a
		// live un-yield (deband_vp on -> off) restores Bill's snapshot first and the block then grades its grain
		// (deband_grain off -> grain 0). Observable: libplacebo's deband grain on a flat grey picture (dithering, temporal
		// dither and VP's debander off after the toggle): grain 0 renders flat, Bill's grain (pl_deband_default_params.grain,
		// Bill's AUTO deband from the high-quality preset) renders uniform noise.
		//
		// Mutation A (RefreshDebandYield moved after the block): at the live un-yield deband_params is still null (yielded),
		// so the block is skipped; the refresh then restores Bill's snapshot WITH Bill's grain and nothing grades it, so the
		// post-toggle capture carries Bill's grain: it matches the positive control leg G, not the trigger-off leg N -> FAIL.
		// Ordering guarantee: Bill's own live profile intent (which would re-project and re-grade after a VP-V apply) is
		// only queued when Bill's settings change; the legs differ only in vpv.cfg keys, and the test asserts that no Bill
		// live update was queued, so ApplyVpvSettingsToImpl is the last writer of the deband params after the toggle.
		//
		// Mutation B (the LvrHostThunk.inl template capturing Bill's deband AFTER its Original return) has NO observable
		// through the real host, so this test cannot catch it: within one ImplState the pathway never changes (a VP-V <->
		// Original switch is ApplyPolicy::RestartRenderer, and Build makes a new Impl, so a new ImplState), and
		// PrepareGpuDevice applies the settings BEFORE the initialization projection. On VP-V the capture runs either way;
		// on Original the snapshot's only reader is RefreshDebandYield(original=true), which restores values equal to Bill's
		// current projection (correct) or does nothing (mutated): bit-identical pixels. Reported to the integrator.
		//
		// Legs (one flat P010 grey frame, 1920x1080, no Bill config change between them):
		//   G  positive control: deband_vp off, deband_grain on   -> Bill's grain visible (the observable works).
		//   N  negative control (the yield's trigger off): deband_vp off, deband_grain off -> no yield, flat.
		//   S  subject: deband_vp on (yield; "yields" log line), live -> the N config (un-yield; "restored" line) -> flat.
		// Bar (derived from the two controls, not fitted): S must lie nearer N than G, and G - N must be at least half the
		// predicted grain sigma (uniform noise of grain/1000 of the 10-bit code range: sigma = range / sqrt(12)).
		BEGIN_TEST_METHOD_ATTRIBUTE(DebandLiveUnyieldRunsTheYieldRefreshBeforeTheGrainBlock)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DebandLiveUnyieldRunsTheYieldRefreshBeforeTheGrainBlock)
		{
			const char* const kTestName = "DebandLiveUnyieldRunsTheYieldRefreshBeforeTheGrainBlock";
			FootageSessionEnv env;
			if (!env.InitializeSynthetic(kTestName, "vp-soak-a6"))
				return;
			const char* const kYields = "libplacebo deband: yields to VP's debander (deband_vp_exclusive)";
			const char* const kRestored = "libplacebo deband: restored (VP's debander no longer replaces it)";
			const char* const kBillLiveQueued = "libplacebo live profile update queued for render thread";
			const std::vector<std::vector<BYTE>> pool = { BuildUniformLumaFrameP010(1920, 1080, 512) };

			auto writeCfg = [&](const std::string& name, const char* input, const char* scaling) {
				SoakProfileSections sec = MakeProbeSec(input, scaling);
				sec.base.clear();   // Bill's defaults: deband_strength auto + deband AUTO (the yield's eligibility)
				const std::string path = env.shotsFolder->Path() + "\\" + name;
				std::ofstream out(path, std::ios::trunc);
				out << sec.Build("gpu", true);
				return path;
			};
			const std::string cfgGrainOn = writeCfg("a6-grain-on.cfg", "deband_vp: off\ndeband_vp_exclusive: on\n", "deband_grain: on\n");
			const std::string cfgOff = writeCfg("a6-trigger-off.cfg", "deband_vp: off\ndeband_vp_exclusive: on\n", "deband_grain: off\n");
			const std::string cfgYield = writeCfg("a6-yield.cfg", "deband_vp: on\ndeband_vp_exclusive: on\n", "deband_grain: off\n");

			const int kToggleFrame = 14;
			auto options = [&](const std::string& name, const std::string& cfg) {
				SoakLegOptions opt;
				opt.name = name;
				opt.plainConfig = true;
				opt.configText = ReadFileText(cfg);
				opt.encoding = VideoFrameEncoding::P010;
				opt.applySnapshotBeforeBuild = true;
				opt.totalFrames = 30;
				opt.warmupFrames = 6;
				opt.captureAtFrames = { 24 };
				return opt;
			};
			auto findLine = [](const SoakLegResult& leg, const char* text) {
				for (size_t i = 0; i < leg.log.size(); ++i)
					if (leg.log[i].find(text) != std::string::npos)
						return static_cast<long long>(i);
				return -1LL;
			};
			const RectInt roi{ 480, 270, 1440, 810 };   // the picture's centre, away from every edge
			auto sigmaOf = [&](const std::string& label, const SoakLegResult& leg) {
				CapturedImage10 img;
				const CaptureVerification cv = VerifyCaptureJson(leg.captureJsons[0], 1920, 1080, &img, true);
				Assert::IsTrue(cv.valid && img.Valid(), WideOf(label + ": invalid capture").c_str());
				const double sigma = MeasureHighPassGrainStd(img, roi).sigmaY;
				Logger::WriteMessage((label + " sigmaY=" + std::to_string(sigma) + "\n").c_str());
				return sigma;
			};

			const SoakLegResult legG = RunSoakLeg(options("A6-G-GrainOn", cfgGrainOn), pool, env.nvMon, env.cfgPath);
			AssertLegHealthy("A6-G-GrainOn", legG, 1u);
			const SoakLegResult legN = RunSoakLeg(options("A6-N-TriggerOff", cfgOff), pool, env.nvMon, env.cfgPath);
			AssertLegHealthy("A6-N-TriggerOff", legN, 1u);
			Assert::AreEqual(-1LL, findLine(legN, kYields), WideOf("negative control: no yield with deband_vp off\n" + LogTail(legN.log)).c_str());

			bool toggled = false, toggleRestart = true, toggleLive = false;
			SoakLegOptions optS = options("A6-S-LiveUnyield", cfgYield);
			optS.onFrame = [&](int f, SoakRendererHandle& h, VideoStateComPtr&, std::vector<BYTE>& slotBuf) -> FrameAction {
				std::memcpy(slotBuf.data(), pool[0].data(), (std::min)(pool[0].size(), slotBuf.size()));
				if (f == kToggleFrame)
				{
					ApplyConfigLiveOrAssert(*h.renderer, cfgOff, toggleRestart, toggleLive, "A6 live un-yield (deband_vp on -> off)");
					toggled = true;
				}
				return FrameAction{};
			};
			const SoakLegResult legS = RunSoakLeg(optS, pool, env.nvMon, env.cfgPath);
			AssertLegHealthy("A6-S-LiveUnyield", legS, 1u);
			Assert::IsTrue(toggled && !toggleRestart, L"the un-yield must be a live settings apply (no renderer restart)");
			const long long yieldAt = findLine(legS, kYields);
			const long long restoredAt = findLine(legS, kRestored);
			Assert::IsTrue(yieldAt >= 0, WideOf("subject: the yield engaged (\"" + std::string(kYields) + "\")\n" + LogTail(legS.log)).c_str());
			Assert::IsTrue(restoredAt > yieldAt,
				WideOf("subject: the live un-yield restored libplacebo's deband (\"" + std::string(kRestored) + "\")\n" + LogTail(legS.log)).c_str());
			Assert::AreEqual(-1LL, findLine(legS, kBillLiveQueued),
				WideOf("precondition: no Bill live profile update may follow the VP-V apply (it would re-grade the grain and hide the "
					"order)\n" + LogTail(legS.log)).c_str());

			const double sigmaG = sigmaOf("A6-G", legG);
			const double sigmaN = sigmaOf("A6-N", legN);
			const double sigmaS = sigmaOf("A6-S", legS);
			const double predicted = pl_deband_default_params.grain / 1000.0 * 1023.0 / std::sqrt(12.0);
			Assert::IsTrue(sigmaG - sigmaN >= predicted / 2.0,
				WideOf("positive control: Bill's grain must be visible on the flat picture (G=" + std::to_string(sigmaG) + " N=" +
					std::to_string(sigmaN) + " predicted=" + std::to_string(predicted) + ")").c_str());
			Assert::IsTrue(sigmaS <= sigmaN + (sigmaG - sigmaN) / 2.0,
				WideOf("after the live un-yield with deband_grain off libplacebo's deband must run grain 0 (S=" + std::to_string(sigmaS) +
					" N=" + std::to_string(sigmaN) + " G=" + std::to_string(sigmaG) +
					"): the yield refresh ran after the deband-params grain block").c_str());
		}
	};
}

// soak-shader (spec D:\codex\vp-handover\p3-audit\soak-shader-spec.md 4b harness side): CPU tests of the
// detector's counter windows. The soak legs charge postWarmupShaderCompiles with the renderer's own compile
// counter (any duration, any log level) on top of the log scan; these prove the accumulation is exact across
// mid-leg rebuilds and that every unmeasurable window fails closed instead of reading as zero.
namespace SoakShaderCompileWindowTest
{
	inline bool FakeStatsAnswer(IVideoRenderer*, unsigned int& render, unsigned long long& ambiguous, int& objects)
	{
		render = 7u;
		ambiguous = 2ull;
		objects = 41;
		return true;
	}

	inline bool FakeStatsRefuse(IVideoRenderer*, unsigned int& render, unsigned long long& ambiguous, int& objects)
	{
		render = 99u;
		ambiguous = 99ull;
		objects = 99;
		return false;
	}

	inline ShaderCompileSample Sample(long long render, long long ambiguous)
	{
		ShaderCompileSample sample;
		sample.valid = true;
		sample.render = render;
		sample.ambiguous = ambiguous;
		sample.objects = 100 + render + ambiguous;
		return sample;
	}
}

namespace VideoProcessorTest
{
	TEST_CLASS(SoakShaderCompileWindowTests)
	{
	public:
		TEST_METHOD(DeltaFromTheMarkToTheEndIsCharged)
		{
			using namespace SoakShaderCompileWindowTest;
			ShaderCompileWindow window;
			window.Open(Sample(12, 3), "mark");
			window.Close(Sample(15, 4), "end");
			Assert::IsFalse(window.broken);
			Assert::AreEqual(3LL, window.render, L"only compiles after the mark are charged");
			Assert::AreEqual(1LL, window.ambiguous);
			Assert::IsFalse(window.detail.empty(), L"a charged window explains itself");
		}

		TEST_METHOD(QuietWindowChargesNothing)
		{
			using namespace SoakShaderCompileWindowTest;
			ShaderCompileWindow window;
			window.Open(Sample(40, 0), "mark");
			window.Close(Sample(40, 0), "end");
			Assert::IsFalse(window.broken);
			Assert::AreEqual(0LL, window.render);
			Assert::AreEqual(0LL, window.ambiguous);
		}

		TEST_METHOD(RebuildSplitsTheWindowAndBothHalvesAreCharged)
		{
			using namespace SoakShaderCompileWindowTest;
			ShaderCompileWindow window;
			window.Open(Sample(5, 0), "mark");
			window.Close(Sample(7, 0), "rebuild");
			window.Open(Sample(0, 0), "first frame after rebuild");   // a new instance counts from zero
			window.Close(Sample(1, 2), "end");
			Assert::IsFalse(window.broken, L"a rebuild with a re-opened window is measurable");
			Assert::AreEqual(3LL, window.render, L"2 before the rebuild + 1 after it");
			Assert::AreEqual(2LL, window.ambiguous);
		}

		TEST_METHOD(UnreadableOrBackwardCounterFailsClosed)
		{
			using namespace SoakShaderCompileWindowTest;
			{
				ShaderCompileWindow window;
				window.Open(ShaderCompileSample{}, "mark");
				window.Close(Sample(0, 0), "end");
				Assert::IsTrue(window.broken, L"no counter at the mark: fail closed");
				Assert::IsFalse(window.detail.empty());
			}
			{
				ShaderCompileWindow window;
				window.Open(Sample(3, 0), "mark");
				window.Close(ShaderCompileSample{}, "end");
				Assert::IsTrue(window.broken, L"no counter at the end: fail closed");
			}
			{
				ShaderCompileWindow window;
				window.Open(Sample(9, 1), "mark");
				window.Close(Sample(2, 1), "end");
				Assert::IsTrue(window.broken, L"a counter that went backwards (an unnoticed reset) is not a zero");
			}
			{
				ShaderCompileWindow window;
				window.Open(Sample(9, 4), "mark");
				window.Close(Sample(9, 0), "end");
				Assert::IsTrue(window.broken, L"an ambiguous counter that went backwards fails closed too");
			}
		}

		TEST_METHOD(ReadShaderCompileStatsMapsAnswerAndRefusal)
		{
			using namespace SoakShaderCompileWindowTest;
			int anchor = 0;
			IVideoRenderer* fake = reinterpret_cast<IVideoRenderer*>(&anchor);   // never dereferenced by the fakes
			const ShaderCompileSample answered = ReadShaderCompileStats(&FakeStatsAnswer, fake);
			Assert::IsTrue(answered.valid);
			Assert::AreEqual(7LL, answered.render);
			Assert::AreEqual(2LL, answered.ambiguous);
			Assert::AreEqual(41LL, answered.objects);
			Assert::IsFalse(ReadShaderCompileStats(&FakeStatsRefuse, fake).valid, L"a refusing renderer is not a zero");
			Assert::IsFalse(ReadShaderCompileStats(&FakeStatsAnswer, nullptr).valid, L"no renderer is not a zero");
			Assert::IsFalse(SampleShaderCompiles(nullptr).valid, L"the real export path: no renderer, no sample");
		}
	};
}

// L2 (l2-warm-spec.md, GPU acceptance): CPU tests of the Phase13 "no compile after the first frame" judge. The
// renderer's counter splits the first frame off itself; these prove the harness charges every later compile, keeps
// ambiguous growth a failure, and fails closed on every span it cannot judge (never a silent zero).
namespace SoakFirstFrameCompileJudgeTest
{
	inline FirstFrameCompileSample Exported(long long renderAfter, long long ambiguousAfter)
	{
		FirstFrameCompileSample sample;
		sample.valid = true;
		sample.exported = true;
		sample.renderAfter = renderAfter;
		sample.ambiguousAfter = ambiguousAfter;
		sample.render = renderAfter + 9;   // the first frame's cold compiles are in the totals, never in the verdict
		return sample;
	}

	inline bool FakeInvokeAnswer(IVideoRenderer*, const char* module, const char* command, CString& reply)
	{
		if (std::string(module) != "shader_compile" || std::string(command) != "stats")
			return false;
		reply = L"render_compiles=21\nambiguous_compiles=0\nobjects=40\nrender_compiles_after_first_frame=4\n"
			L"ambiguous_compiles_after_first_frame=1\n";
		return true;
	}

	inline bool FakeInvokeRefuse(IVideoRenderer*, const char*, const char*, CString& reply)
	{
		reply = L"render_compiles_after_first_frame=0\nambiguous_compiles_after_first_frame=0\n";
		return false;
	}
}

namespace VideoProcessorTest
{
	TEST_CLASS(SoakFirstFrameCompileJudgeTests)
	{
	public:
		TEST_METHOD(CompileAfterTheFirstFrameFailsAndACleanSpanPasses)
		{
			using namespace SoakFirstFrameCompileJudgeTest;
			std::string why;
			FirstFrameCompileCut dirty;
			dirty.Record(Exported(15, 0), 93, "the leg's end");
			Assert::IsFalse(JudgeCompilesAfterFirstFrame(dirty, why), L"a frame-2 compile fails the leg");
			Assert::IsTrue(why.find("+15 render") != std::string::npos, WideOf(why).c_str());
			Assert::IsTrue(why.find("the leg's end") != std::string::npos, L"the message says where the span ended");

			// Negative control: the same span with no compile after the first frame passes (first-frame totals ignored).
			FirstFrameCompileCut clean;
			clean.Record(Exported(0, 0), 93, "the leg's end");
			Assert::IsTrue(JudgeCompilesAfterFirstFrame(clean, why), WideOf(why).c_str());
		}

		TEST_METHOD(AmbiguousGrowthAfterTheFirstFrameFails)
		{
			using namespace SoakFirstFrameCompileJudgeTest;
			std::string why;
			FirstFrameCompileCut cut;
			cut.Record(Exported(0, 2), 50, "a live settings toggle at frame 33");
			Assert::IsFalse(JudgeCompilesAfterFirstFrame(cut, why), L"ambiguous growth is a failure (expectWorkerWarmups stays false)");
			Assert::IsTrue(why.find("+2 ambiguous") != std::string::npos, WideOf(why).c_str());
		}

		TEST_METHOD(UnjudgeableSpansFailClosed)
		{
			using namespace SoakFirstFrameCompileJudgeTest;
			std::string why;
			const FirstFrameCompileCut never{};
			Assert::IsFalse(JudgeCompilesAfterFirstFrame(never, why), L"no cut: never measured");

			FirstFrameCompileCut unreadable;
			unreadable.Record(FirstFrameCompileSample{}, 93, "the leg's end");
			Assert::IsFalse(JudgeCompilesAfterFirstFrame(unreadable, why), L"an unreadable counter is not a zero");

			FirstFrameCompileSample old = Exported(0, 0);
			old.exported = false;
			FirstFrameCompileCut notExported;
			notExported.Record(old, 93, "the leg's end");
			Assert::IsFalse(JudgeCompilesAfterFirstFrame(notExported, why), L"a renderer without the split is not a zero");

			FirstFrameCompileCut early;
			early.Record(Exported(0, 0), 1, "a window/format switch at frame 20");
			Assert::IsFalse(JudgeCompilesAfterFirstFrame(early, why), L"a span with one submission judged nothing after frame 1");
			FirstFrameCompileCut unknown;
			unknown.Record(Exported(0, 0), -1, "the leg's end");
			Assert::IsFalse(JudgeCompilesAfterFirstFrame(unknown, why), L"unknown submissions: fail closed");

			// Positive control: the smallest judgeable span (a second submission) with no growth passes.
			FirstFrameCompileCut minimal;
			minimal.Record(Exported(0, 0), 2, "the leg's end");
			Assert::IsTrue(JudgeCompilesAfterFirstFrame(minimal, why), WideOf(why).c_str());
		}

		TEST_METHOD(TheFirstContractChangeEndsTheSpan)
		{
			using namespace SoakFirstFrameCompileJudgeTest;
			FirstFrameCompileCut cut;
			cut.Record(Exported(0, 0), 40, "a live settings toggle at frame 30");
			cut.Record(Exported(6, 0), 90, "the leg's end");   // compiles after a contract change are outside the span
			Assert::AreEqual(std::string("a live settings toggle at frame 30"), cut.where);
			Assert::AreEqual(40LL, cut.submissions);
			Assert::AreEqual(0LL, cut.sample.renderAfter);
			std::string why;
			Assert::IsTrue(JudgeCompilesAfterFirstFrame(cut, why), WideOf(why).c_str());

			// Negative control: the same compile before the contract change is inside the span and fails.
			FirstFrameCompileCut before;
			before.Record(Exported(6, 0), 40, "a live settings toggle at frame 30");
			Assert::IsFalse(JudgeCompilesAfterFirstFrame(before, why));
		}

		TEST_METHOD(StatsTextMapsToTheSplitAndAnOldRendererIsNotExported)
		{
			const FirstFrameCompileSample old = ParseFirstFrameCompiles("render_compiles=3\nambiguous_compiles=0\nobjects=9\n");
			Assert::IsTrue(old.valid, L"precondition: the 91a0aed22 stats text parses");
			Assert::IsFalse(old.exported, L"without the new keys the split is unknown, not zero");

			VpShaderCompile::Stats stats;
			stats.renderCompiles = 12;
			stats.renderCompilesAfterFirstFrame = 3;
			stats.ambiguousCompilesAfterFirstFrame = 1;
			const FirstFrameCompileSample current = ParseFirstFrameCompiles(VpShaderCompile::FormatStats(stats));
			Assert::IsTrue(current.valid && current.exported, L"the renderer's own FormatStats exports the split");
			Assert::AreEqual(3LL, current.renderAfter);
			Assert::AreEqual(1LL, current.ambiguousAfter);
			Assert::AreEqual(12LL, current.render);
			Assert::IsFalse(StatsTextHasKey("xrender_compiles_after_first_frame=1\n", "render_compiles_after_first_frame="),
				L"a key must start a line");
		}

		TEST_METHOD(ReadFirstFrameCompilesMapsAnswerAndRefusal)
		{
			using namespace SoakFirstFrameCompileJudgeTest;
			int anchor = 0;
			IVideoRenderer* fake = reinterpret_cast<IVideoRenderer*>(&anchor);   // never dereferenced by the fakes
			const FirstFrameCompileSample answered = ReadFirstFrameCompiles(&FakeInvokeAnswer, fake);
			Assert::IsTrue(answered.valid && answered.exported);
			Assert::AreEqual(4LL, answered.renderAfter);
			Assert::AreEqual(1LL, answered.ambiguousAfter);
			Assert::AreEqual(21LL, answered.render);
			Assert::IsFalse(ReadFirstFrameCompiles(&FakeInvokeRefuse, fake).valid, L"a refusing renderer is not a zero");
			Assert::IsFalse(ReadFirstFrameCompiles(&FakeInvokeAnswer, nullptr).valid, L"no renderer is not a zero");
			FirstFrameCompileCut real;
			real.Take(nullptr, nullptr, "the leg's end");
			std::string why;
			Assert::IsFalse(JudgeCompilesAfterFirstFrame(real, why), L"the real export path without a renderer fails closed");
		}
	};
}

// soak-shader B1 (spec 5c "B1 outcome"): the soak's error scanner fails on every libplacebo error, with ONE
// documented exception (libplacebo 7.360.1's PRE_OUTPUT-bug line, exactly, after the repair is active).
namespace SoakLibplaceboErrorScanTest
{
	const char* const kRepairLine = "P 4502 | libplacebo output encoding repair active (PRE_OUTPUT hook in the chain; target levels=2)";
	const char* const kKnownBugLine = "P 4621 | libplacebo [error]: Attempted to modify an immutable shader!";

	inline SoakLegResult Scan(const std::vector<std::string>& log)
	{
		SoakLegResult res;
		const std::vector<std::chrono::steady_clock::time_point> noTimes;
		ParseLogDiagnostics(log, noTimes, 0, res);
		return res;
	}
}

namespace VideoProcessorTest
{
	TEST_CLASS(SoakLibplaceboErrorScanTests)
	{
	public:
		TEST_METHOD(KnownPreOutputBugLineIsAcceptedOnlyWithTheRepairActive)
		{
			using namespace SoakLibplaceboErrorScanTest;
			const SoakLegResult withRepair = Scan({ kRepairLine, kKnownBugLine, kKnownBugLine });
			Assert::AreEqual(0, withRepair.logErrorsOrNans, L"the documented 7.360.1 symptom is accepted with the repair active");
			Assert::AreEqual(2, withRepair.allowedKnownPreOutputErrors, L"and counted, not ignored");

			// Negative control: the same message in a leg where the repair never became active fails.
			const SoakLegResult withoutRepair = Scan({ kKnownBugLine });
			Assert::AreEqual(1, withoutRepair.logErrorsOrNans, L"without an active repair the message is a real error");
			Assert::AreEqual(0, withoutRepair.allowedKnownPreOutputErrors);
			Assert::IsFalse(withoutRepair.errorDetail.empty(), L"the failing line is reported");
		}

		TEST_METHOD(KnownBugLineBeforeTheRepairBecomesActiveFails)
		{
			using namespace SoakLibplaceboErrorScanTest;
			const SoakLegResult res = Scan({ kKnownBugLine, kRepairLine, kKnownBugLine });
			Assert::AreEqual(1, res.logErrorsOrNans, L"only lines after the repair-active line are accepted");
			Assert::AreEqual(1, res.allowedKnownPreOutputErrors);
		}

		TEST_METHOD(AnyOtherLibplaceboErrorFailsEvenWithTheRepairActive)
		{
			using namespace SoakLibplaceboErrorScanTest;
			const std::vector<std::string> others = {
				"P 5000 | libplacebo [error]: Failed creating render pass for dispatch",
				"P 5001 | libplacebo [error]: Attempted to modify an immutable shader! (and something else)",
				"P 5002 | libplacebo [error]: attempted to modify an immutable shader!",
				"P 5003 | libplacebo [fatal]: Attempted to modify an immutable shader!",
			};
			for (const std::string& other : others)
			{
				const SoakLegResult res = Scan({ kRepairLine, other });
				Assert::AreEqual(1, res.logErrorsOrNans, WideOf("must fail: " + other).c_str());
				Assert::AreEqual(0, res.allowedKnownPreOutputErrors, WideOf("not the documented entry: " + other).c_str());
			}
		}

		TEST_METHOD(TrailingCarriageReturnStillMatchesTheExactEntry)
		{
			using namespace SoakLibplaceboErrorScanTest;
			const SoakLegResult res = Scan({ kRepairLine, std::string(kKnownBugLine) + "\r" });
			Assert::AreEqual(0, res.logErrorsOrNans);
			Assert::AreEqual(1, res.allowedKnownPreOutputErrors);
		}

		TEST_METHOD(LegWithoutLibplaceboErrorsIsClean)
		{
			using namespace SoakLibplaceboErrorScanTest;
			const SoakLegResult res = Scan({ kRepairLine, "P 4700 | libplacebo [warn]: something harmless" });
			Assert::AreEqual(0, res.logErrorsOrNans, L"warnings are not errors for this scanner");
			Assert::AreEqual(0, res.allowedKnownPreOutputErrors);
		}
	};
}

// soak-shader: SoakLegOptions::expectShaderCounter (integrator ruling). VP-V legs fail closed on an unmeasurable
// counter; Original-pathway legs expect it inactive and check that as a positive control.
namespace VideoProcessorTest
{
	TEST_CLASS(SoakShaderCounterExpectationTests)
	{
	public:
		TEST_METHOD(VpvLegChargesGrowthAndFailsClosedWhenUnmeasurable)
		{
			using namespace SoakShaderCompileWindowTest;
			std::string why;
			ShaderCompileWindow quiet;
			quiet.Open(Sample(4, 0), "mark");
			quiet.Close(Sample(4, 0), "end");
			Assert::AreEqual(0LL, ChargeShaderCompileWindow(quiet, true, false, why));
			Assert::IsTrue(why.empty());

			ShaderCompileWindow grew;
			grew.Open(Sample(4, 1), "mark");
			grew.Close(Sample(6, 3), "end");
			Assert::AreEqual(4LL, ChargeShaderCompileWindow(grew, true, false, why), L"render + ambiguous are charged");
			Assert::AreEqual(2LL, ChargeShaderCompileWindow(grew, true, true, why), L"a worker-warm-up leg is charged render only");

			ShaderCompileWindow unreadable;
			unreadable.Open(ShaderCompileSample{}, "mark");
			Assert::AreEqual(1LL, ChargeShaderCompileWindow(unreadable, true, false, why), L"VP-V leg: unreadable fails closed");
			Assert::IsFalse(why.empty());
		}

		TEST_METHOD(OriginalLegAcceptsAnInactiveCounterAndRejectsGrowth)
		{
			using namespace SoakShaderCompileWindowTest;
			std::string why;
			ShaderCompileWindow unreadable;
			unreadable.Open(ShaderCompileSample{}, "mark");
			Assert::AreEqual(0LL, ChargeShaderCompileWindow(unreadable, false, false, why), L"Original: an unreadable counter is inactive");
			Assert::IsTrue(why.empty());

			ShaderCompileWindow zero;
			zero.Open(Sample(0, 0), "mark");
			zero.Close(Sample(0, 0), "end");
			Assert::AreEqual(0LL, ChargeShaderCompileWindow(zero, false, false, why), L"Original: a readable counter without growth passes");

			// Positive control: a counter that DOES count on an Original leg is not "inactive".
			ShaderCompileWindow active;
			active.Open(Sample(2, 0), "mark");
			active.Close(Sample(3, 1), "end");
			Assert::AreEqual(2LL, ChargeShaderCompileWindow(active, false, false, why), L"Original: growth is charged");
			Assert::IsFalse(why.empty());

			ShaderCompileWindow backwards;
			backwards.Open(Sample(5, 0), "mark");
			backwards.Close(Sample(1, 0), "end");
			Assert::IsTrue(backwards.wentBackwards);
			Assert::AreEqual(1LL, ChargeShaderCompileWindow(backwards, false, false, why), L"a backward counter always fails");
		}
	};
}

// SW-HARNESS item 4 (audit S07 S11): both soak suites parse a leg's log through SoakCommon::ScanLegLog
// (VirtualHdmiSoakDetectors.h); VirtualHdmiSoakTests.cpp fails a leg on LegLogTokenFailures. These tests fail on
// that suite's former private parser, which never counted a compute-once DUPLICATE or an ignored configuration
// (a leg logging either passed), and on a LegLogTokenFailures that drops any of the three tokens.
namespace VideoProcessorTest
{
	TEST_CLASS(SoakSharedLegLogScanTests)
	{
	public:
		TEST_METHOD(DuplicateUnattributedAndIgnoredConfigurationFailTheLeg)
		{
			const std::vector<std::string> log = {
				"P 100 | libplacebo DXGI adapter: name=NVIDIA GeForce RTX 3050 Ti Laptop GPU luid=0x1",
				"P 200 | Compute-once DUPLICATE U3 seq 41 callers a,b",
				"P 210 | Compute-once gpu UNATTRIBUTED pass 'x' 3 times",
				"P 220 | unified renderer configuration ignored: unknown key 'foo'",
				"P 300 | Compute-once summary rows 9 gpu-passes 120 gpu-unattributed 3",
			};
			const SoakCommon::LegLogScan scan = SoakCommon::ScanLegLog(log, 0);
			Assert::AreEqual(std::string("NVIDIA GeForce RTX 3050 Ti Laptop GPU"), scan.adapterName);
			Assert::AreEqual(1, scan.exactTokens.computeOnceDuplicate);
			Assert::AreEqual(1, scan.exactTokens.computeOnceGpuUnattributed);
			Assert::AreEqual(1, scan.exactTokens.configIgnoredOrWarned);
			Assert::AreEqual(120LL, scan.gpuPasses);
			Assert::AreEqual(3LL, scan.gpuUnattributed);
			const std::string why = SoakCommon::LegLogTokenFailures(scan);
			Assert::IsTrue(why.find("Compute-once DUPLICATE x1") != std::string::npos, WideOf(why).c_str());
			Assert::IsTrue(why.find("Compute-once gpu UNATTRIBUTED x1") != std::string::npos, WideOf(why).c_str());
			Assert::IsTrue(why.find("configuration ignored/warned/rejected x1") != std::string::npos, WideOf(why).c_str());

			// Each token alone fails the leg.
			for (size_t only = 1; only <= 3; ++only)
			{
				const SoakCommon::LegLogScan one = SoakCommon::ScanLegLog({ log[0], log[only] }, 0);
				Assert::IsFalse(SoakCommon::LegLogTokenFailures(one).empty(), WideOf("alone: " + log[only]).c_str());
			}

			// Negative control: a clean leg log has no token failures and keeps the fail-closed defaults where unseen.
			const SoakCommon::LegLogScan clean = SoakCommon::ScanLegLog({ log[0], log[4] }, 0);
			Assert::IsTrue(SoakCommon::LegLogTokenFailures(clean).empty());
			const SoakCommon::LegLogScan empty = SoakCommon::ScanLegLog({}, 0);
			Assert::AreEqual(-1LL, empty.gpuPasses, L"no summary stays -1 (fail closed in the callers)");
			Assert::AreEqual(-1, empty.shaderCacheLoadedObjects);
		}

		TEST_METHOD(BothRunnersReadTheSameScan)
		{
			// The exhaustive runner's ParseLogDiagnostics is a copy of the shared scan plus capture timing: the fields
			// both suites read agree with ScanLegLog for the same log.
			const std::vector<std::string> log = {
				"P 100 | libplacebo persistent shader cache loaded: 37 objects",
				"P 110 | Spent 12.0 ms compiling shader",
				"P 120 | Rendered-output capture complete: source=9 metadata=C:/t/cap.json raw_bytes=10 elapsed_ms=1.0",
				"P 130 | Compute-once DUPLICATE U8 seq 3",
				"P 140 | libplacebo [error]: something else",
			};
			const SoakCommon::LegLogScan scan = SoakCommon::ScanLegLog(log, 1);
			SoakLegResult res;
			const std::vector<std::chrono::steady_clock::time_point> noTimes;
			ParseLogDiagnostics(log, noTimes, 1, res);
			Assert::AreEqual(37, scan.shaderCacheLoadedObjects);
			Assert::AreEqual(scan.shaderCacheLoadedObjects, res.shaderCacheLoadedObjects);
			Assert::AreEqual(1, scan.postWarmupLogCompiles);
			Assert::AreEqual(scan.postWarmupLogCompiles, res.postWarmupShaderCompiles);
			Assert::AreEqual(size_t{ 1 }, scan.captureJsons.size());
			Assert::AreEqual(std::string("C:/t/cap.json"), scan.captureJsons[0]);
			Assert::AreEqual(size_t{ 2 }, scan.captureLineIndex[0]);
			Assert::AreEqual(scan.captureJsons.size(), res.captureJsons.size());
			Assert::AreEqual(scan.captureJsons.size(), res.captureRenderTimesMs.size());
			Assert::AreEqual(scan.exactTokens.computeOnceDuplicate, res.exactTokens.computeOnceDuplicate);
			Assert::AreEqual(1, scan.logErrorsOrNans);
			Assert::AreEqual(scan.logErrorsOrNans, res.logErrorsOrNans);
		}
	};
}

// soak-shader train-2 review S1 (spec 5d): the known-bug allowance is per renderer and per active repair. A new
// renderer (its creation line) or a disabled repair ends it; a disabled repair fails the leg itself; accepted
// lines are bounded by the leg's render attempts. Same scanner, negative controls next to the positive one.
namespace SoakLibplaceboErrorScanS1Test
{
	const char* const kCreated = "W 57 | VP build identity: module=renderer commit=x branch=y dirty=0 build=z vpv_commit=a vpv_build_id=b";
	const char* const kDisabled =
		"P 5100 | libplacebo output encoding repair was disabled by libplacebo (the hook failed); the output encoding is not applied";

	inline SoakLegResult ScanWith(const std::vector<std::string>& log, long long renderAttempts)
	{
		SoakLegResult res;
		res.renderAttempts = renderAttempts;
		const std::vector<std::chrono::steady_clock::time_point> noTimes;
		ParseLogDiagnostics(log, noTimes, 0, res);
		return res;
	}
}

namespace VideoProcessorTest
{
	TEST_CLASS(SoakLibplaceboErrorScanS1Tests)
	{
	public:
		TEST_METHOD(RendererCreationEndsTheAllowance)
		{
			using namespace SoakLibplaceboErrorScanTest;
			using namespace SoakLibplaceboErrorScanS1Test;
			const SoakLegResult res = ScanWith({ kRepairLine, kCreated, kKnownBugLine }, -1);
			Assert::AreEqual(1, res.logErrorsOrNans, L"a new renderer has not activated the repair: the known line fails");
			Assert::AreEqual(0, res.allowedKnownPreOutputErrors);
		}

		TEST_METHOD(NewRendererThatActivatesTheRepairIsAcceptedAgain)
		{
			using namespace SoakLibplaceboErrorScanTest;
			using namespace SoakLibplaceboErrorScanS1Test;
			const SoakLegResult res = ScanWith({ kRepairLine, kCreated, kRepairLine, kKnownBugLine }, -1);
			Assert::AreEqual(0, res.logErrorsOrNans, L"positive control: the new renderer's own active repair re-allows it");
			Assert::AreEqual(1, res.allowedKnownPreOutputErrors);
		}

		TEST_METHOD(DisabledRepairFailsAndEndsTheAllowance)
		{
			using namespace SoakLibplaceboErrorScanTest;
			using namespace SoakLibplaceboErrorScanS1Test;
			const SoakLegResult disabledOnly = ScanWith({ kRepairLine, kDisabled }, -1);
			Assert::AreEqual(1, disabledOnly.logErrorsOrNans, L"the disabled-repair line itself fails the leg");
			const SoakLegResult res = ScanWith({ kRepairLine, kKnownBugLine, kDisabled, kKnownBugLine }, -1);
			Assert::AreEqual(2, res.logErrorsOrNans, L"the disabled line fails, and so does the known line after it");
			Assert::AreEqual(1, res.allowedKnownPreOutputErrors, L"only the line before the disable was accepted");
		}

		TEST_METHOD(AcceptedLinesAreBoundedByRenderAttempts)
		{
			using namespace SoakLibplaceboErrorScanTest;
			using namespace SoakLibplaceboErrorScanS1Test;
			const long long attempts = 10;
			const long long limit = LibplaceboErrorScan::kKnownBugPerFrame * (attempts + LibplaceboErrorScan::kRenderAttemptSlack);
			std::vector<std::string> atLimit = { kRepairLine };
			for (long long i = 0; i < limit; ++i)
				atLimit.push_back(kKnownBugLine);
			const SoakLegResult within = ScanWith(atLimit, attempts);
			Assert::AreEqual(0, within.logErrorsOrNans, L"up to the per-frame bound the known lines are accepted");
			Assert::AreEqual(static_cast<int>(limit), within.allowedKnownPreOutputErrors);

			std::vector<std::string> over = atLimit;
			over.push_back(kKnownBugLine);
			const SoakLegResult beyond = ScanWith(over, attempts);
			Assert::AreEqual(1, beyond.logErrorsOrNans, L"more than the renders can produce is not the known bug");
			Assert::IsFalse(beyond.errorDetail.empty());

			const SoakLegResult unknown = ScanWith(over, -1);
			Assert::AreEqual(0, unknown.logErrorsOrNans, L"no render count: no bound (the other rules still apply)");
		}
	};
}
