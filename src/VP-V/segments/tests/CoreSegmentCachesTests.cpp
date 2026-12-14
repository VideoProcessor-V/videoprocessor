// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// K#10 (GEM-175/177): CoreSegmentCaches per-session trace flag cache and per-GPU-lifecycle
// rgba32f FBO support cache. Covers CPU caching/invalidation, same-address device reuse,
// ExtensionHub lifecycle wiring, and real D3D11 WARP pl_gpu probe parity across recreate.

#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/vprenderer/RepeatRenderReuse.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/output/presentation/RepeatReusePolicy.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/modules/repair/deband/VpDebander.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>
#include <VP-V/modules/repair/texture_restore/DetailPulse.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>
#include <VP-V/modules/scaling/rebase/SourceRebase.h>
#include <VP-V/segments/CoreSegmentCaches.h>
#include <VP-V/segments/EntranceSegment.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>
#include <libplacebo/log.h>
#include <libplacebo/renderer.h>

#include <vector>

#include <atomic>
#include <cstdint>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		namespace RE = RendererExtension;
		using Vpv::Segments::CoreSegmentCaches;

		// RAII save/restore guard for an environment variable so zero env state leaks across tests.
		struct EnvVarGuard
		{
			std::string name;
			bool hadValue = false;
			std::string savedValue;

			explicit EnvVarGuard(const char* varName) : name(varName ? varName : "")
			{
				char buf[256] = {};
				const DWORD n = GetEnvironmentVariableA(name.c_str(), buf, static_cast<DWORD>(sizeof(buf)));
				if (n > 0 && n < sizeof(buf))
				{
					hadValue = true;
					savedValue.assign(buf, n);
				}
				else if (GetLastError() != ERROR_ENVVAR_NOT_FOUND && n >= sizeof(buf))
				{
					std::string big(n + 1, '\0');
					const DWORD n2 = GetEnvironmentVariableA(name.c_str(), &big[0], n + 1);
					if (n2 > 0)
					{
						hadValue = true;
						savedValue.assign(big.data(), n2);
					}
				}
			}

			~EnvVarGuard()
			{
				if (hadValue)
					SetEnvironmentVariableA(name.c_str(), savedValue.c_str());
				else
					SetEnvironmentVariableA(name.c_str(), nullptr);
			}

			void Set(const char* value) const
			{
				SetEnvironmentVariableA(name.c_str(), value);
			}
		};

		// RAII reset scope for CoreSegmentCaches singleton state (entry + exit).
		struct CachesResetGuard
		{
			CachesResetGuard() { CoreSegmentCaches::Instance().ResetForTesting(); }
			~CachesResetGuard() { CoreSegmentCaches::Instance().ResetForTesting(); }
		};

		// RAII reset scope for ExtensionHub modules/hosts (entry + exit) so stack-allocated fake
		// GPU tags are never fanned out to leftover GPU-aware modules from earlier tests.
		struct HubModulesResetGuard
		{
			HubModulesResetGuard() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); }
			~HubModulesResetGuard() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); }
		};

		// RAII scope ensuring a host notified via ExtensionHub::OnLifecycle(GpuCreated) is cleanly released.
		struct HubHostReleaseGuard
		{
			const void* host = nullptr;
			explicit HubHostReleaseGuard(const void* h) : host(h) {}
			~HubHostReleaseGuard()
			{
				if (host)
				{
					RE::LifecycleFacts f;
					f.kind = RE::Lifecycle::GpuReleased;
					f.host = host;
					Vpv::Hub::ExtensionHub::Instance().OnLifecycle(f);
				}
			}
		};

		// RAII scope for a real libplacebo D3D11 WARP device.
		struct WarpPlGpuScope
		{
			pl_log log = nullptr;
			pl_d3d11 d3d11 = nullptr;

			bool Create()
			{
				Destroy();
				pl_log_params lp{};
				lp.log_level = PL_LOG_NONE;
				log = pl_log_create(PL_API_VER, &lp);
				if (!log)
					return false;
				const pl_d3d11_params params = ExtendedRangeGpuProbe::TestDeviceParams();
				d3d11 = pl_d3d11_create(log, &params);
				return d3d11 != nullptr && d3d11->gpu != nullptr;
			}

			void Destroy()
			{
				if (d3d11)
					pl_d3d11_destroy(&d3d11);
				if (log)
					pl_log_destroy(&log);
			}

			pl_gpu Gpu() const { return d3d11 ? d3d11->gpu : nullptr; }

			~WarpPlGpuScope() { Destroy(); }
		};

		struct ScopedPlDispatch
		{
			pl_dispatch& d;
			~ScopedPlDispatch() { if (d) pl_dispatch_destroy(&d); }
		};

		struct ScopedPlTex
		{
			pl_gpu gpu;
			pl_tex& tex;
			~ScopedPlTex() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
		};

		struct ScopedEntranceSegDevice
		{
			EntranceSegment::Segment& seg;
			pl_gpu gpu;
			bool active = true;
			~ScopedEntranceSegDevice() { if (active && gpu) seg.ReleaseDevice(gpu); }
		};

		struct ScopedTdHostTeardown
		{
			TdV2::TdHostConnection& td;
			WarpPlGpuScope& dev;
			const void* hostTag = nullptr;
			~ScopedTdHostTeardown()
			{
				if (hostTag != nullptr)
				{
					VpvRenderer::Fields offCfg{};
					TdV2::TdHostConnection::Frame offFrame{};
					offFrame.settings = &offCfg;
					offFrame.originalPathway = true;
					offFrame.host = hostTag;
					td.OnFrame(offFrame);
				}
				td.Release(dev.Gpu());
			}
		};

		std::atomic<int> g_traceProbeCalls{ 0 };
		std::atomic<int> g_f32ProbeCalls{ 0 };
		std::atomic<bool> g_f32ProbeResult{ false };
		std::atomic<const void*> g_lastProbedGpu{ nullptr };
		std::atomic<int> g_warpProbeCalls{ 0 };

		bool ReadTraceEnvRaw()
		{
			char f[4] = {};
			return GetEnvironmentVariableA("VP_HOOK_LIST_TRACE", f, static_cast<DWORD>(sizeof(f))) != 0 && f[0] == '1';
		}

		bool CountingTraceEnvProbe()
		{
			g_traceProbeCalls.fetch_add(1, std::memory_order_relaxed);
			return ReadTraceEnvRaw();
		}

		bool CountingMockFloat32Probe(const void* gpu)
		{
			g_f32ProbeCalls.fetch_add(1, std::memory_order_relaxed);
			g_lastProbedGpu.store(gpu, std::memory_order_relaxed);
			return g_f32ProbeResult.load(std::memory_order_relaxed);
		}

		bool DirectFloat32FboQuery(pl_gpu gpu)
		{
			if (!gpu)
				return false;
			const pl_fmt f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 0,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_SAMPLEABLE));
			return f != nullptr && f->component_depth[0] >= 32;
		}

		bool CountingWarpFloat32Probe(const void* g)
		{
			g_warpProbeCalls.fetch_add(1, std::memory_order_relaxed);
			return DirectFloat32FboQuery(static_cast<pl_gpu>(g));
		}
	}

	TEST_CLASS(CoreSegmentCachesTests)
	{
	public:
		TEST_METHOD(TraceFlagCachesAcrossFramesAndRefreshesOnSession)
		{
			EnvVarGuard envGuard("VP_HOOK_LIST_TRACE");
			CachesResetGuard cacheGuard;
			g_traceProbeCalls.store(0, std::memory_order_relaxed);

			CoreSegmentCaches& caches = CoreSegmentCaches::Instance();
			const int hostTag = 0;
			const void* const host = &hostTag;

			envGuard.Set("0");
			Assert::IsFalse(caches.RefreshTraceFlag(host, &CountingTraceEnvProbe), L"initial session refresh reads VP_HOOK_LIST_TRACE=0");
			Assert::AreEqual(1, g_traceProbeCalls.load(std::memory_order_relaxed));

			// Steady-state frame queries hit the per-host cache with zero additional env probes.
			for (int frame = 0; frame < 5; ++frame)
				Assert::IsFalse(caches.TraceHookListEnabled(host, &CountingTraceEnvProbe));
			Assert::AreEqual(1, g_traceProbeCalls.load(std::memory_order_relaxed), L"cached queries must not re-probe env");

			// Mutate process environment mid-session.
			envGuard.Set("1");

			// In-test negative control on the exact same process env: direct uncached env read sees "1" immediately.
			Assert::IsTrue(ReadTraceEnvRaw(), L"negative control: direct uncached env read observes mid-session mutation to 1");

			// Cached query still returns false with 0 additional env-probe invocations.
			for (int frame = 0; frame < 4; ++frame)
				Assert::IsFalse(caches.TraceHookListEnabled(host, &CountingTraceEnvProbe),
					L"mid-session env mutation must not bypass session cache");
			Assert::AreEqual(1, g_traceProbeCalls.load(std::memory_order_relaxed),
				L"cached steady-state path must incur 0 env probes after mutation");

			// Simulate new renderer session / UpdatePipelineSlots calling RefreshTraceFlag.
			Assert::IsTrue(caches.RefreshTraceFlag(host, &CountingTraceEnvProbe),
				L"RefreshTraceFlag re-probes env for the new session");
			Assert::AreEqual(2, g_traceProbeCalls.load(std::memory_order_relaxed));
			Assert::IsTrue(caches.TraceHookListEnabled(host, &CountingTraceEnvProbe));
			Assert::AreEqual(2, g_traceProbeCalls.load(std::memory_order_relaxed));

			// Clear env mid-session: direct uncached read sees false (negative control), cached query stays true.
			envGuard.Set(nullptr);
			Assert::IsFalse(ReadTraceEnvRaw(), L"negative control: uncached env read observes cleared variable");
			Assert::IsTrue(caches.TraceHookListEnabled(host, &CountingTraceEnvProbe),
				L"cached true stays pinned until next RefreshTraceFlag or OnGpuReleased");
			Assert::AreEqual(2, g_traceProbeCalls.load(std::memory_order_relaxed));

			// OnGpuReleased drops the host's cache entry so a subsequent query re-probes and observes cleared env.
			caches.OnGpuReleased(host);
			Assert::AreEqual(size_t(0), caches.HostCountForTesting());
			Assert::IsFalse(caches.TraceHookListEnabled(host, &CountingTraceEnvProbe));
			Assert::AreEqual(3, g_traceProbeCalls.load(std::memory_order_relaxed));

			// Null host bypasses cache directly without creating a table entry.
			caches.ResetForTesting();
			envGuard.Set("1");
			Assert::IsTrue(caches.TraceHookListEnabled(nullptr, &CountingTraceEnvProbe));
			Assert::AreEqual(4, g_traceProbeCalls.load(std::memory_order_relaxed));
			Assert::AreEqual(size_t(0), caches.HostCountForTesting());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuSupportsFloat32FboCachesPerLifecycleAndResetsOnRecreateAndSameAddressReuse)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuSupportsFloat32FboCachesPerLifecycleAndResetsOnRecreateAndSameAddressReuse)
		{
			CachesResetGuard cacheGuard;
			g_f32ProbeCalls.store(0, std::memory_order_relaxed);
			g_lastProbedGpu.store(nullptr, std::memory_order_relaxed);

			CoreSegmentCaches& caches = CoreSegmentCaches::Instance();
			const int hostTag = 0;
			const int gpuTagA = 1;
			const void* const host = &hostTag;
			const void* const gpuA = &gpuTagA;

			g_f32ProbeResult.store(true, std::memory_order_relaxed);
			caches.OnGpuCreated(host, gpuA);
			Assert::AreEqual(uint64_t(1), caches.GpuEpochForTesting(host));

			// 5 queries on the same (host, gpuA) lifecycle invoke the probe exactly once.
			for (int i = 0; i < 5; ++i)
				Assert::IsTrue(caches.GpuSupportsFloat32Fbo(host, gpuA, &CountingMockFloat32Probe));
			Assert::AreEqual(1, g_f32ProbeCalls.load(std::memory_order_relaxed),
				L"Float32 FBO probe must run exactly once per GPU lifecycle");
			Assert::IsTrue(g_lastProbedGpu.load(std::memory_order_relaxed) == gpuA);

			// In-test negative control: flip probe result mid-lifecycle and query uncached null-host path
			// across 5 frames on the exact same gpuA -> probe runs all 5 times and observes false, while
			// cached (host, gpuA) continues returning true with 0 extra probe calls.
			g_f32ProbeResult.store(false, std::memory_order_relaxed);
			for (int i = 0; i < 5; ++i)
				Assert::IsFalse(caches.GpuSupportsFloat32Fbo(nullptr, gpuA, &CountingMockFloat32Probe),
					L"negative control: uncached null-host path must re-probe and observe mid-lifecycle false");
			Assert::AreEqual(6, g_f32ProbeCalls.load(std::memory_order_relaxed),
				L"negative control: uncached null-host path must invoke probe on every frame (1 cached + 5 uncached = 6)");
			Assert::IsTrue(caches.GpuSupportsFloat32Fbo(host, gpuA, &CountingMockFloat32Probe),
				L"cached (host, gpuA) entry must still return true after mid-lifecycle probe flip");
			Assert::AreEqual(6, g_f32ProbeCalls.load(std::memory_order_relaxed),
				L"cached (host, gpuA) query must incur 0 additional probe calls");
			g_f32ProbeResult.store(true, std::memory_order_relaxed);

			// gpu == nullptr returns false without invoking probe and without poisoning cached gpuA state.
			Assert::IsFalse(caches.GpuSupportsFloat32Fbo(host, nullptr, &CountingMockFloat32Probe));
			Assert::AreEqual(6, g_f32ProbeCalls.load(std::memory_order_relaxed));
			Assert::IsTrue(caches.GpuSupportsFloat32Fbo(host, gpuA, &CountingMockFloat32Probe),
				L"nullptr query must not poison cached gpuA entry");
			Assert::AreEqual(6, g_f32ProbeCalls.load(std::memory_order_relaxed));

			// Destroy and recreate device at the EXACT SAME pointer address gpuA with flipped capability (true -> false).
			caches.OnGpuReleased(host);
			Assert::AreEqual(size_t(0), caches.HostCountForTesting());
			Assert::AreEqual(uint64_t(0), caches.GpuEpochForTesting(host));

			g_f32ProbeResult.store(false, std::memory_order_relaxed);
			caches.OnGpuCreated(host, gpuA);
			Assert::IsFalse(caches.GpuSupportsFloat32Fbo(host, gpuA, &CountingMockFloat32Probe),
				L"recreated device at same pointer address must re-probe and never leak stale true");
			Assert::AreEqual(7, g_f32ProbeCalls.load(std::memory_order_relaxed));

			// In-place OnGpuCreated without OnGpuReleased (same address) also bumps epoch and invalidates cache.
			g_f32ProbeResult.store(true, std::memory_order_relaxed);
			const uint64_t epochBefore = caches.GpuEpochForTesting(host);
			caches.OnGpuCreated(host, gpuA);
			Assert::IsTrue(caches.GpuEpochForTesting(host) > epochBefore);
			Assert::IsTrue(caches.GpuSupportsFloat32Fbo(host, gpuA, &CountingMockFloat32Probe),
				L"epoch bump on same-address OnGpuCreated must re-probe");
			Assert::AreEqual(8, g_f32ProbeCalls.load(std::memory_order_relaxed));

			// End-to-end ExtensionHub::OnLifecycle driving CoreSegmentCaches::Instance() (GpuCreated -> GpuReleased -> GpuCreated).
			// Reset ExtensionHub modules on entry and exit so &gpuTagB (stack tag) is never fanned out to leftover GPU-aware modules.
			{
				HubModulesResetGuard hubModulesGuard;
				const int hubHostTag = 2;
				const int gpuTagB = 3;
				const void* const hubHost = &hubHostTag;
				const void* const gpuB = &gpuTagB;
				HubHostReleaseGuard hubGuard(hubHost);

				g_f32ProbeResult.store(true, std::memory_order_relaxed);
				RE::LifecycleFacts created;
				created.kind = RE::Lifecycle::GpuCreated;
				created.host = hubHost;
				created.gpu = reinterpret_cast<pl_gpu>(const_cast<void*>(gpuB));
				Vpv::Hub::ExtensionHub::Instance().OnLifecycle(created);

				Assert::IsTrue(caches.GpuSupportsFloat32Fbo(hubHost, gpuB, &CountingMockFloat32Probe));
				Assert::AreEqual(9, g_f32ProbeCalls.load(std::memory_order_relaxed));
				g_f32ProbeResult.store(false, std::memory_order_relaxed);
				Assert::IsTrue(caches.GpuSupportsFloat32Fbo(hubHost, gpuB, &CountingMockFloat32Probe),
					L"cached true holds while ExtensionHub GPU lifecycle is active");
				Assert::AreEqual(9, g_f32ProbeCalls.load(std::memory_order_relaxed));

				RE::LifecycleFacts released;
				released.kind = RE::Lifecycle::GpuReleased;
				released.host = hubHost;
				Vpv::Hub::ExtensionHub::Instance().OnLifecycle(released);
				Assert::AreEqual(uint64_t(0), caches.GpuEpochForTesting(hubHost));

				Vpv::Hub::ExtensionHub::Instance().OnLifecycle(created);
				Assert::IsFalse(caches.GpuSupportsFloat32Fbo(hubHost, gpuB, &CountingMockFloat32Probe),
					L"ExtensionHub GpuReleased + GpuCreated must reset CoreSegmentCaches and re-probe");
				Assert::AreEqual(10, g_f32ProbeCalls.load(std::memory_order_relaxed));
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(WarpGpuFloat32FboMatchesDirectProbeAcrossDeviceRecreate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(WarpGpuFloat32FboMatchesDirectProbeAcrossDeviceRecreate)
		{
			CachesResetGuard cacheGuard;
			g_warpProbeCalls.store(0, std::memory_order_relaxed);

			CoreSegmentCaches& caches = CoreSegmentCaches::Instance();
			const int hostTag = 0;
			const void* const host = &hostTag;

			WarpPlGpuScope dev;
			Assert::IsTrue(dev.Create(), L"Could not create D3D11 WARP libplacebo GPU (first lifecycle)");
			pl_gpu const gpu1 = dev.Gpu();
			const bool expected1 = DirectFloat32FboQuery(gpu1);

			caches.OnGpuCreated(host, gpu1);
			for (int frame = 0; frame < 4; ++frame)
			{
				const bool got = caches.GpuSupportsFloat32Fbo(host, gpu1, &CountingWarpFloat32Probe);
				Assert::AreEqual(expected1, got, L"cached WARP float32 FBO capability must match direct pl_find_fmt");
			}
			Assert::AreEqual(1, g_warpProbeCalls.load(std::memory_order_relaxed),
				L"WARP float32 FBO probe must execute exactly once across 4 frames");

			// In-test negative control: uncached null-host bypass through CoreSegmentCaches across 4 frames on the exact same gpu1 runs 4 probes.
			for (int frame = 0; frame < 4; ++frame)
			{
				const bool got = caches.GpuSupportsFloat32Fbo(nullptr, gpu1, &CountingWarpFloat32Probe);
				Assert::AreEqual(expected1, got, L"negative control: uncached null-host bypass must match direct pl_find_fmt");
			}
			Assert::AreEqual(5, g_warpProbeCalls.load(std::memory_order_relaxed),
				L"negative control: uncached null-host bypass runs probe on every frame (1 cached + 4 uncached = 5)");

			// Destroy and cleanly recreate the WARP device with OnGpuReleased -> OnGpuCreated.
			caches.OnGpuReleased(host);
			dev.Destroy();

			Assert::IsTrue(dev.Create(), L"Could not recreate D3D11 WARP libplacebo GPU (second lifecycle)");
			pl_gpu const gpu2 = dev.Gpu();
			const bool expected2 = DirectFloat32FboQuery(gpu2);

			caches.OnGpuCreated(host, gpu2);
			for (int frame = 0; frame < 4; ++frame)
			{
				const bool got = caches.GpuSupportsFloat32Fbo(host, gpu2, &CountingWarpFloat32Probe);
				Assert::AreEqual(expected2, got, L"recreated WARP device must match fresh direct pl_find_fmt");
			}
			Assert::AreEqual(6, g_warpProbeCalls.load(std::memory_order_relaxed),
				L"recreated WARP device must re-probe exactly once (1 cached + 4 uncached + 1 recreated = 6)");

			caches.OnGpuReleased(host);
			dev.Destroy();
		}
	};

	TEST_CLASS(SegmentsSeamAuditTests)
	{
		class TestRoute4kHost final : public EntranceSegment::Host
		{
		public:
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;
			int stageRuns = 0;
			std::string lastFallbackId;
			std::string lastFallbackReason;

			pl_gpu Gpu() const override { return gpu; }
			pl_dispatch Dispatch() override { return dispatch; }
			void EngageFallback(const std::string& id, const std::string& text) override
			{
				lastFallbackId = id;
				lastFallbackReason = text;
			}
			void ReleaseFallback(const std::string& id) override
			{
				if (lastFallbackId == id)
				{
					lastFallbackId.clear();
					lastFallbackReason.clear();
				}
			}
			bool FieldAhead(uint64_t, uint64_t, std::string& why) override
			{
				why = "not estimated";
				return false;
			}
			Field FieldOf(uint64_t) const override { return Field{}; }
			NextUpload Next() const override { return NextUpload{}; }
			void OnStagesRun() override { ++stageRuns; }
		};

	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(RepeatReuseKeyFromHashesColorAdjustmentDebandAndScalingLightParams)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RepeatReuseKeyFromHashesColorAdjustmentDebandAndScalingLightParams)
		{
			pl_frame image{};
			pl_frame target{};
			image.crop = { 0.0f, 0.0f, 1920.0f, 1080.0f };
			target.crop = { 0.0f, 0.0f, 3840.0f, 2160.0f };

			pl_render_params baseParams = pl_render_default_params;
			baseParams.peak_detect_params = nullptr;
			baseParams.deband_params = nullptr;
			baseParams.frame_mixer = nullptr;
			baseParams.color_adjustment = nullptr;

			const RepeatRenderReuse::RepeatFrameKey kNullAdj =
				RepeatRenderReuse::KeyFrom(12u, false, true, 1u, 1u, image, target, baseParams, 5u);

			// Neutral equivalence control: explicit pl_color_adjustment_neutral matches nullptr color_adjustment.
			pl_color_adjustment adj = pl_color_adjustment_neutral;
			baseParams.color_adjustment = &adj;
			const RepeatRenderReuse::RepeatFrameKey kNeutralAdj =
				RepeatRenderReuse::KeyFrom(12u, true, false, 1u, 1u, image, target, baseParams, 5u);
			Assert::AreEqual(kNullAdj.colour, kNeutralAdj.colour,
				L"SEAM-24 control: explicit neutral pl_color_adjustment must match nullptr colour key");
			Assert::IsTrue(VpRepeatReuse::RepeatReuseRules::Compare(kNullAdj, true, kNeutralAdj).reuse,
				L"SEAM-24 control: unchanged neutral colour adjustment reuses cached frame");

			// SEAM-24: CoreSegments saturationGivenBack mutates frameParams.color_adjustment->saturation after renderParams copy.
			adj.saturation = 1.25f;
			const RepeatRenderReuse::RepeatFrameKey kSatChanged =
				RepeatRenderReuse::KeyFrom(12u, true, false, 1u, 1u, image, target, baseParams, 5u);
			Assert::AreNotEqual(kNullAdj.colour, kSatChanged.colour,
				L"SEAM-24: saturation change on frameParams.color_adjustment must alter KeyFrom colour hash");
			const RepeatRenderReuse::Decision satDec =
				VpRepeatReuse::RepeatReuseRules::Compare(kNullAdj, true, kSatChanged);
			Assert::IsFalse(satDec.reuse);
			Assert::IsTrue(satDec.refusal == RepeatRenderReuse::Refusal::ColourChanged,
				L"SEAM-24: saturation change must refuse stale cache reuse with ColourChanged");

			// SEAM-24: ApplyLight linear/gamma toggle and grain-0 plane deband toggle must also alter colour hash.
			adj = pl_color_adjustment_neutral;
			pl_render_params lightParams = baseParams;
			lightParams.disable_linear_scaling = !baseParams.disable_linear_scaling;
			const RepeatRenderReuse::RepeatFrameKey kLightChanged =
				RepeatRenderReuse::KeyFrom(12u, true, false, 1u, 1u, image, target, lightParams, 5u);
			Assert::AreNotEqual(kNullAdj.colour, kLightChanged.colour,
				L"SEAM-24: ApplyLight disable_linear_scaling change on frameParams must alter KeyFrom colour hash");

			pl_deband_params grainlessDeband = pl_deband_default_params;
			grainlessDeband.grain = 0.0f;
			grainlessDeband.threshold = 3.5f;
			pl_render_params debandParams = baseParams;
			debandParams.deband_params = &grainlessDeband;
			const RepeatRenderReuse::RepeatFrameKey kDebandChanged =
				RepeatRenderReuse::KeyFrom(12u, true, false, 1u, 1u, image, target, debandParams, 5u);
			Assert::AreNotEqual(kNullAdj.colour, kDebandChanged.colour,
				L"SEAM-24: grain=0 plane deband toggle on frameParams must alter KeyFrom colour hash");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(EntranceOfferBPlanesPreservesChromaShiftsAndTdEpochInvalidatesRingKey)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EntranceOfferBPlanesPreservesChromaShiftsAndTdEpochInvalidatesRingKey)
		{
			int hostTag = 0;
			// 1. SEAM-14: OfferBPlanes must preserve per-plane chroma siting shifts (shift_x / shift_y).
			// Declare stack pl_tex_t locals BEFORE forgetGuard so ~ForgetPlanes() purges SourcePlanes while they are live.
			pl_tex_t fakeY{}, fakeUv{};
			struct ForgetPlanes
			{
				const void* h;
				~ForgetPlanes() { Vpv::Capture::SourcePlanes::Forget(h); }
			} forgetGuard{ &hostTag };
			fakeY.params.w = 1920; fakeY.params.h = 1080;
			fakeUv.params.w = 960; fakeUv.params.h = 540;
			pl_frame rawB{};
			rawB.num_planes = 2;
			rawB.planes[0].texture = &fakeY;
			rawB.planes[0].components = 1;
			rawB.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			rawB.planes[0].shift_x = 0.0f;
			rawB.planes[0].shift_y = 0.0f;
			rawB.planes[1].texture = &fakeUv;
			rawB.planes[1].components = 2;
			rawB.planes[1].component_mapping[0] = PL_CHANNEL_CB;
			rawB.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			rawB.planes[1].shift_x = -0.5f;
			rawB.planes[1].shift_y = -0.25f;

			EntranceSegment::OfferBPlanes(&hostTag, 77u, 2, rawB);
			const auto offered = Vpv::Capture::SourcePlanes::Find(&hostTag, 77u);
			Assert::IsTrue(offered != nullptr);
			Assert::AreEqual(0.0f, offered->shiftX[0], 1e-6f, L"SEAM-14 control: plane 0 shiftX is 0");
			Assert::AreEqual(0.0f, offered->shiftY[0], 1e-6f, L"SEAM-14 control: plane 0 shiftY is 0");
			Assert::AreEqual(-0.5f, offered->shiftX[1], 1e-6f, L"SEAM-14: OfferBPlanes must copy plane 1 shift_x");
			Assert::AreEqual(-0.25f, offered->shiftY[1], 1e-6f, L"SEAM-14: OfferBPlanes must copy plane 1 shift_y");

			// 2. SEAM-11: Segment::RingKeyFor must mix tdHost->EpochSignature() so TD epoch transitions miss B3 ring cache.
			WarpPlGpuScope dev;
			Assert::IsTrue(dev.Create(), L"Could not create D3D11 WARP GPU");
			pl_gpu const gpu = dev.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(gpu->log, gpu);
			ScopedPlDispatch dispatchGuard{ dispatch };
			Assert::IsNotNull(dispatch);

			const pl_fmt fmtR = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 16, 16,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE));
			Assert::IsNotNull(fmtR);
			std::vector<uint16_t> px(32u * 18u, uint16_t(400u << 6));
			pl_tex_params tp{};
			tp.w = 32; tp.h = 18; tp.format = fmtR; tp.sampleable = true; tp.storable = true; tp.initial_data = px.data();
			pl_tex lumaTex = pl_tex_create(gpu, &tp);
			ScopedPlTex lumaGuard{ gpu, lumaTex };
			Assert::IsNotNull(lumaTex);

			TestRoute4kHost segHost;
			segHost.gpu = gpu;
			segHost.dispatch = dispatch;

			SourceRebase::Module rebaseMod;
			VpDebander::Module debandMod;
			DetailPulse::Module pulseMod;
			TextureRestore::Module restoreMod;
			TdV2::TdHostConnection tdHost;
			ScopedTdHostTeardown tdGuard{ tdHost, dev, &hostTag };
			PipelineSlots::Registry slots;
			const bool entranceOnceOn = true;
			const double factorOne = 1.0;
			const double debandOff = 0.0;
			const bool detailOff = false;
			VpDebander::Params debandP{};
			DetailPulse::Params pulseP{};
			TextureRestore::Params restoreP{};
			std::string pulseInactive, restoreInactive;
			uint64_t pulseAhead = 0;

			EntranceSegment::Bindings bind{};
			bind.sourceRebase = &rebaseMod;
			bind.debander = &debandMod;
			bind.detailPulse = &pulseMod;
			bind.textureRestore = &restoreMod;
			bind.slots = &slots;
			bind.entranceOnceSetting = &entranceOnceOn;
			bind.rebaseFactor = &factorOne;
			bind.rebaseFactorX = &factorOne;
			bind.rebaseFromFactor = &factorOne;
			bind.rebaseFromFactorX = &factorOne;
			bind.debandThreshold = &debandOff;
			bind.vpDebandParams = &debandP;
			bind.detailPulseParams = &pulseP;
			bind.textureRestoreParams = &restoreP;
			bind.detailPulseRuns = &detailOff;
			bind.textureRestoreRuns = &detailOff;
			bind.detailPulseInactive = &pulseInactive;
			bind.textureRestoreInactive = &restoreInactive;
			bind.detailPulseAheadSequence = &pulseAhead;
			bind.tdHost = &tdHost;

			EntranceSegment::Segment seg(segHost, bind);
			ScopedEntranceSegDevice segGuard{ seg, gpu };
			seg.PlanRoute4k("always_4k", "hermite", "hermite", 0.0, 1,
				32, 18, { 0.0f, 0.0f, 64.0f, 36.0f }, 64, 36, false, { 0.0f, 0.0f, 32.0f, 18.0f });

			pl_frame src{};
			src.num_planes = 1;
			src.planes[0].texture = lumaTex;
			src.planes[0].components = 1;
			src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			src.crop = { 0.0f, 0.0f, 32.0f, 18.0f };
			src.repr.sys = PL_COLOR_SYSTEM_BT_709;
			src.repr.levels = PL_COLOR_LEVELS_LIMITED;
			src.repr.bits.sample_depth = 16;
			src.repr.bits.color_depth = 10;
			src.repr.bits.bit_shift = 6;

			const uint64_t tdSigBefore = tdHost.EpochSignature();
			const EntranceSegment::OwnedEntrance* first = seg.ProcessedA(src, 50u, 51u, &src);
			Assert::IsNotNull(first);
			const int runsAfterFirst = segHost.stageRuns;
			Assert::AreEqual(1, runsAfterFirst);

			// Negative control: unchanged tdHost EpochSignature hits B3 ring cache (0 new stage runs).
			const EntranceSegment::OwnedEntrance* hit = seg.ProcessedA(src, 50u, 51u, &src);
			Assert::IsTrue(hit == first);
			Assert::AreEqual(1, segHost.stageRuns, L"SEAM-11 control: identical tdHost EpochSignature hits B3 ring");

			// Advance tdHost state (mode_ Off -> Shadow + seq 50) so tdHost.EpochSignature() changes without seg.Invalidate().
			VpvRenderer::Fields vpvCfg{};
			vpvCfg.temporalDetail = "shadow";
			TdV2::TdHostConnection::Frame tf{};
			tf.settings = &vpvCfg;
			tf.originalPathway = false;
			tf.host = &hostTag;
			tf.seq = 50u;
			tf.width = 32;
			tf.height = 18;
			tf.sourceWidth = 32;
			tf.sourceHeight = 18;
			tdHost.OnFrame(tf);
			Assert::AreNotEqual(tdSigBefore, tdHost.EpochSignature(),
				L"precondition: tdHost.OnFrame(shadow) changed EpochSignature()");

			const EntranceSegment::OwnedEntrance* recomputed = seg.ProcessedA(src, 50u, 51u, &src);
			Assert::IsNotNull(recomputed);
			Assert::AreEqual(2, segHost.stageRuns,
				L"SEAM-11: changed tdHost->EpochSignature() must invalidate RingKeyFor and recompute ProcessedA");

			// Strict LIFO RAII teardown: ~segGuard() -> ~seg() -> ~tdGuard() (withdraws demand & td.Release(dev.Gpu())
			// while dev.Gpu() is still live) -> ~tdHost() -> ~lumaGuard() -> ~dispatchGuard() -> ~dev().
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(PlanRoute4kPreflightsGpuAndSourcePlanesBeforeAdvertisingPostScalingFactor)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PlanRoute4kPreflightsGpuAndSourcePlanesBeforeAdvertisingPostScalingFactor)
		{
			WarpPlGpuScope dev;
			Assert::IsTrue(dev.Create(), L"Could not create D3D11 WARP GPU");
			pl_gpu const gpu = dev.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(gpu->log, gpu);
			ScopedPlDispatch dispatchGuard{ dispatch };
			Assert::IsNotNull(dispatch);

			const pl_fmt fmtY = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 16, 16, PL_FMT_CAP_SAMPLEABLE);
			const pl_fmt fmtUv = pl_find_fmt(gpu, PL_FMT_UNORM, 2, 16, 16, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsTrue(fmtY != nullptr && fmtUv != nullptr);
			pl_tex_params yTp{};
			yTp.w = 64; yTp.h = 36; yTp.format = fmtY; yTp.sampleable = true;
			pl_tex_params uvTp{};
			uvTp.w = 32; uvTp.h = 18; uvTp.format = fmtUv; uvTp.sampleable = true;
			pl_tex yTex = pl_tex_create(gpu, &yTp);
			ScopedPlTex yGuard{ gpu, yTex };
			pl_tex uvTex = pl_tex_create(gpu, &uvTp);
			ScopedPlTex uvGuard{ gpu, uvTex };
			Assert::IsTrue(yTex != nullptr && uvTex != nullptr);

			TestRoute4kHost segHost;
			SourceRebase::Module rebaseMod;
			PipelineSlots::Registry slots;
			const bool entranceOnceOff = false;
			const double factorOne = 1.0;
			const double debandOff = 0.0;
			const bool detailOff = false;

			EntranceSegment::Bindings bind{};
			bind.sourceRebase = &rebaseMod;
			bind.slots = &slots;
			bind.entranceOnceSetting = &entranceOnceOff;
			bind.rebaseFactor = &factorOne;
			bind.rebaseFactorX = &factorOne;
			bind.debandThreshold = &debandOff;
			bind.detailPulseRuns = &detailOff;
			bind.textureRestoreRuns = &detailOff;

			EntranceSegment::Segment seg(segHost, bind);
			ScopedEntranceSegDevice segGuard{ seg, gpu };
			const pl_rect2df srcCrop{ 0.0f, 0.0f, 64.0f, 36.0f };
			const pl_rect2df dstCrop{ 0.0f, 0.0f, 128.0f, 72.0f };

			// 1. Null GPU/dispatch pre-flight: must NOT advertise 2.0 to CoreSegments and must engage "4K route" fallback.
			segHost.gpu = nullptr;
			segHost.dispatch = nullptr;
			seg.PlanRoute4k("always_4k", "lanczos3", "hermite", 0.5, 1, 64, 36, dstCrop, 128, 72, false, srcCrop);
			Assert::AreEqual(1.0, seg.PostScalingFactorX(), 1e-6,
				L"SEAM-26: null GPU pre-flight must keep PostScalingFactorX at rebase factor 1.0");
			Assert::AreEqual(1.0, seg.PostScalingFactorY(), 1e-6,
				L"SEAM-26: null GPU pre-flight must keep PostScalingFactorY at rebase factor 1.0");
			Assert::AreEqual(std::string("4K route"), segHost.lastFallbackId,
				L"SEAM-26: failed GPU pre-flight must visibly engage '4K route' fallback");

			// 2. Unsampleable chroma plane pre-flight (matching EntrancePlanner.inl passing &renderImage).
			segHost.gpu = gpu;
			segHost.dispatch = dispatch;
			segHost.lastFallbackId.clear();
			pl_frame badFrame{};
			badFrame.num_planes = 2;
			badFrame.planes[0].texture = yTex;
			badFrame.planes[1].texture = nullptr;
			badFrame.crop = srcCrop;
			seg.PlanRoute4k("always_4k", "lanczos3", "hermite", 0.5, 1, 64, 36, dstCrop, 128, 72, false, srcCrop,
				nullptr, 1.0f / 24.0f, 0.5, &badFrame);
			Assert::AreEqual(1.0, seg.PostScalingFactorX(), 1e-6,
				L"SEAM-26: unsampleable plane 1 pre-flight must keep PostScalingFactorX at 1.0");
			Assert::AreEqual(1.0, seg.PostScalingFactorY(), 1e-6,
				L"SEAM-26: unsampleable plane 1 pre-flight must keep PostScalingFactorY at 1.0");
			Assert::AreEqual(std::string("4K route"), segHost.lastFallbackId);
			Assert::IsTrue(segHost.lastFallbackReason.find("plane 1 is not sampleable") != std::string::npos);

			// 3. Positive ground-truth control: valid 2-plane sampleable frame on live WARP GPU advertises 2.0x.
			pl_frame goodFrame = badFrame;
			goodFrame.planes[1].texture = uvTex;
			seg.PlanRoute4k("always_4k", "lanczos3", "hermite", 0.5, 1, 64, 36, dstCrop, 128, 72, false, srcCrop,
				nullptr, 1.0f / 24.0f, 0.5, &goodFrame);
			Assert::AreEqual(2.0, seg.PostScalingFactorX(), 1e-6,
				L"SEAM-26 positive control: ready GPU and sampleable planes must advertise 2.0x PostScalingFactorX");
			Assert::AreEqual(2.0, seg.PostScalingFactorY(), 1e-6,
				L"SEAM-26 positive control: ready GPU and sampleable planes must advertise 2.0x PostScalingFactorY");

			seg.ReleaseDevice(gpu);
			segGuard.active = false;
			pl_tex_destroy(gpu, &uvTex);
			pl_tex_destroy(gpu, &yTex);
			pl_dispatch_destroy(&dispatch);
			dev.Destroy();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ProcessedAB3RingMissesOnFlippedKernelAndActivePictureWhenRebasing)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ProcessedAB3RingMissesOnFlippedKernelAndActivePictureWhenRebasing)
		{
			WarpPlGpuScope dev;
			if (!dev.Create())
				Assert::Fail(L"WARP D3D11 device creation failed");
			pl_gpu const gpu = dev.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(gpu->log, gpu);
			ScopedPlDispatch dispatchGuard{ dispatch };
			Assert::IsNotNull(dispatch);

			const pl_fmt fmtY = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 16, 16, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(fmtY);
			pl_tex_params tp{};
			tp.w = 64; tp.h = 36; tp.format = fmtY; tp.sampleable = true;
			pl_tex lumaTex = pl_tex_create(gpu, &tp);
			ScopedPlTex lumaGuard{ gpu, lumaTex };
			Assert::IsNotNull(lumaTex);

			TestRoute4kHost segHost;
			segHost.gpu = gpu;
			segHost.dispatch = dispatch;

			SourceRebase::Module rebaseMod;
			VpDebander::Module debandMod;
			DetailPulse::Module pulseMod;
			TextureRestore::Module restoreMod;
			PipelineSlots::Registry slots;
			const bool entranceOnceOn = true;
			double factorY = 0.5;
			double factorX = 0.5;
			const double factorOne = 1.0;
			const double debandOff = 0.0;
			const bool detailOff = false;
			VpDebander::Params debandP{};
			DetailPulse::Params pulseP{};
			TextureRestore::Params restoreP{};
			std::string pulseInactive, restoreInactive;
			uint64_t pulseAhead = 0;

			EntranceSegment::Bindings bind{};
			bind.sourceRebase = &rebaseMod;
			bind.debander = &debandMod;
			bind.detailPulse = &pulseMod;
			bind.textureRestore = &restoreMod;
			bind.slots = &slots;
			bind.entranceOnceSetting = &entranceOnceOn;
			bind.rebaseFactor = &factorY;
			bind.rebaseFactorX = &factorX;
			bind.rebaseFromFactor = &factorOne;
			bind.rebaseFromFactorX = &factorOne;
			bind.debandThreshold = &debandOff;
			bind.vpDebandParams = &debandP;
			bind.detailPulseParams = &pulseP;
			bind.textureRestoreParams = &restoreP;
			bind.detailPulseRuns = &detailOff;
			bind.textureRestoreRuns = &detailOff;
			bind.detailPulseInactive = &pulseInactive;
			bind.textureRestoreInactive = &restoreInactive;
			bind.detailPulseAheadSequence = &pulseAhead;

			EntranceSegment::Segment seg(segHost, bind);
			ScopedEntranceSegDevice segGuard{ seg, gpu };

			pl_frame src{};
			src.num_planes = 1;
			src.planes[0].texture = lumaTex;
			src.planes[0].components = 1;
			src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			src.crop = { 0.0f, 0.0f, 64.0f, 36.0f };
			src.repr.sys = PL_COLOR_SYSTEM_BT_709;
			src.repr.levels = PL_COLOR_LEVELS_LIMITED;
			src.repr.bits.sample_depth = 16;
			src.repr.bits.color_depth = 10;
			src.repr.bits.bit_shift = 6;

			// Rebasing active (factor = 0.5): initial call populates B3 ring; identical call hits.
			seg.SetActivePicture({ 0.0f, 4.0f, 64.0f, 32.0f });
			const EntranceSegment::OwnedEntrance* first = seg.ProcessedA(src, 60u, 61u, &src);
			Assert::IsNotNull(first);
			Assert::AreEqual(1, segHost.stageRuns);

			const EntranceSegment::OwnedEntrance* hit = seg.ProcessedA(src, 60u, 61u, &src);
			Assert::IsTrue(hit == first);
			Assert::AreEqual(1, segHost.stageRuns, L"unchanged frame hits B3 ring");

			// Mutating planes[0].flipped misses B3 ring.
			pl_frame flippedSrc = src;
			flippedSrc.planes[0].flipped = true;
			Assert::IsNotNull(seg.ProcessedA(flippedSrc, 60u, 61u, &flippedSrc));
			Assert::AreEqual(2, segHost.stageRuns, L"GAP-11: planes[0].flipped change must miss B3 ring");

			// Mutating SourceRebase kernel misses B3 ring.
			rebaseMod.SetKernel(rebaseMod.Kernel() + 1);
			Assert::IsNotNull(seg.ProcessedA(src, 60u, 61u, &src));
			Assert::AreEqual(3, segHost.stageRuns, L"GAP-11: SetKernel change must miss B3 ring");

			// Mutating SetActivePicture while rebaseFactor == 0.5 MUST miss B3 ring (RingKeyFor rebaseActivePicturePx mix).
			seg.SetActivePicture({ 0.0f, 8.0f, 64.0f, 28.0f });
			Assert::IsNotNull(seg.ProcessedA(src, 60u, 61u, &src));
			Assert::AreEqual(4, segHost.stageRuns,
				L"GAP-11: SetActivePicture change while rebasing (factor=0.5) must miss B3 ring");

			// Negative control: when rebaseFactor == 1.0 (not rebasing), SetActivePicture keeps a B3 ring hit.
			factorY = 1.0;
			factorX = 1.0;
			seg.PlanRoute4k("always_4k", "hermite", "hermite", 0.0, 1,
				64, 36, { 0.0f, 0.0f, 128.0f, 72.0f }, 128, 72, false, { 0.0f, 0.0f, 64.0f, 36.0f });
			seg.SetActivePicture({ 0.0f, 4.0f, 64.0f, 32.0f });
			const EntranceSegment::OwnedEntrance* noRebase1 = seg.ProcessedA(src, 70u, 71u, &src);
			Assert::IsNotNull(noRebase1);
			const int runsAt70 = segHost.stageRuns;
			seg.SetActivePicture({ 0.0f, 8.0f, 64.0f, 28.0f });
			const EntranceSegment::OwnedEntrance* noRebase2 = seg.ProcessedA(src, 70u, 71u, &src);
			Assert::IsTrue(noRebase2 == noRebase1);
			Assert::AreEqual(runsAt70, segHost.stageRuns,
				L"GAP-11 negative control: SetActivePicture change when rebaseFactor==1.0 must keep B3 ring hit");

			seg.ReleaseDevice(gpu);
			segGuard.active = false;
			pl_tex_destroy(gpu, &lumaTex);
			pl_dispatch_destroy(&dispatch);
			dev.Destroy();
		}
	};
}
