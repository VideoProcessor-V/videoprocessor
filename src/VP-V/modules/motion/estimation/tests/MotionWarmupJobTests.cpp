// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// soak-shader (soak-shader-spec.md, section 5 items 4-6; entry points from
// the integrator, blue 0a0bb061e): the motion warm-up worker really takes the compile off the render thread.
// Judged by the render-thread compile counter (VP-V/core/ShaderCompileCounter.h), never by log text.
//
// Spec 5d S2b (adopt flow): Job::Compile(blob) compiles on the worker's PRIVATE device into the job's own
// PRIVATE pl_cache and publishes its saved blob, which is adopted into the render device's shared cache by ShaderCompileCounter::AdoptWorkerCache between
// windows (counted as worker, never render, no ambiguity). Spec 5d S2: Contract::hooks comes from
// VpMotionWarmup::EngagedHooks with a pre-engagement fact set (the hooks de-judder WILL submit).
//
//  4. Worker warm-up then adoption, then the real estimate (Dejudder::MotionWarp::Estimate) on the render
//     device: renderCompiles delta == 0 AND ambiguousCompiles delta == 0, workerCompiles == adopted objects.
//     A cold cache on the same device: delta > 0. YUV and RGB-luma paths.
//  5. Twin render (Contract::hooks from EngagedHooks), adoption, then the real pl_render_image with the real
//     hooks in that order: delta == 0; cold: delta > 0. A hook with no twin gives the "Motion warm-up: not
//     warmed" line and its compile is still counted.
//  6. An engaged de-judder frame (A with the cache armed, estimate, 6d warp, output render) is bit-identical
//     with and without the warm-up.
//
// GpuWarp: WARP unless VP_TEST_GPU=hardware (ExtendedRangeGpuProbe::TestDeviceParams). Job::CreateDevice keeps
// pl_d3d11_default_params' allow_software and takes the fixture's adapter LUID, so the worker opens the same
// adapter (WARP's LUID when the fixture is on WARP).
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/modules/motion/estimation/MotionWarmupJob.h>
#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/core/GpuAttribution.h>
#include <VP-V/core/ShaderCompileCounter.h>
#include <DebugLog.h>

#include <libplacebo/cache.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <algorithm>
#include <exception>
#include <cstdint>
#include <libplacebo/shaders/custom.h>
#include <libplacebo/shaders/sampling.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace VideoProcessorTest
{
	namespace MotionWarmupJobTestDetail
	{
		std::mutex g_logMutex;
		std::string g_log;

		void __cdecl CollectLog(const char* message)
		{
			std::lock_guard<std::mutex> lock(g_logMutex);
			g_log += message ? message : "";
			g_log += "\n";
		}

		struct DebugLogCapture
		{
			DebugLogCapture()
			{
				{
					std::lock_guard<std::mutex> lock(g_logMutex);
					g_log.clear();
				}
				DebugLog::SetExternalSink(CollectLog);
			}
			~DebugLogCapture() { DebugLog::SetExternalSink(nullptr); }
			std::string Text() const
			{
				std::lock_guard<std::mutex> lock(g_logMutex);
				return g_log;
			}
		};

		struct OwnedCache
		{
			pl_cache cache = nullptr;
			OwnedCache()
			{
				pl_cache_params params{};
				cache = pl_cache_create(&params);
			}
			~OwnedCache() { pl_cache_destroy(&cache); }
		};

		// Attaches `cache` to the render device for one scope; detaches it after.
		struct AttachCache
		{
			pl_gpu gpu;
			AttachCache(pl_gpu g, pl_cache cache) : gpu(g) { pl_gpu_set_cache(gpu, cache); }
			~AttachCache() { pl_gpu_set_cache(gpu, nullptr); }
		};

		inline unsigned long long RenderCompiles(const ShaderCompileCounter& counter)
		{
			return static_cast<unsigned long long>(counter.Snapshot().renderCompiles);
		}

		inline unsigned long long WorkerCompiles(const ShaderCompileCounter& counter)
		{
			return static_cast<unsigned long long>(counter.Snapshot().workerCompiles);
		}

		inline unsigned long long AmbiguousCompiles(const ShaderCompileCounter& counter)
		{
			return static_cast<unsigned long long>(counter.Snapshot().ambiguousCompiles);
		}

		// The hooks de-judder will submit once engaged, from the facts known before engagement (spec 5d S2). The
		// repair decision is the production rule, OutputEncodingRepair::Needed, for the chain the cache joins.
		inline std::vector<std::string> PreEngagementHooks(const pl_frame& target)
		{
			DejudderRendered::Cache probe;
			VpMotionWarmup::EngagedFacts facts;
			facts.extrasConfigured = true;
			facts.warpRendered = true;
			facts.interpolationOff = true;
			facts.nlsMapped = true;
			facts.repairNeeded = OutputEncodingRepair::Needed({ probe.Hook() }, nullptr,
				target.lut ? target.lut_type : PL_LUT_UNKNOWN);
			return VpMotionWarmup::EngagedHooks({}, facts);
		}

		// The real hooks for the twin names, in the given (live) order. Fails on a name the test cannot supply.
		inline std::vector<const pl_hook*> RealHooks(const std::vector<std::string>& names, OutputEncodingRepair::Hook& repair,
			DejudderRendered::Cache& cache)
		{
			std::vector<const pl_hook*> hooks;
			for (const std::string& name : names)
			{
				if (name == VpMotionWarmup::Job::kRepairName)
					hooks.push_back(repair.Get());
				else if (name == VpMotionWarmup::Job::kCacheName)
					hooks.push_back(cache.Hook());
				else
					Assert::Fail(ExtendedRangeGpuProbe::ToWide("unexpected engaged hook for this chain: " + name).c_str());
			}
			return hooks;
		}

		// The path's matcher input and its contract / plan. YUV: r16 luma + rg16 4:2:2 chroma. RGB-luma (the R12L
		// case of the failing RUN 2): the luma the RGB unpack produces, no chroma plane.
		struct PathSetup
		{
			VpMotionWarmup::LumaPath path = VpMotionWarmup::LumaPath::Yuv;
			VpMotionWarmup::Contract contract;
			VpMotionWarmup::Plan plan;
		};

		inline PathSetup MakePath(VpMotionWarmup::LumaPath path, int width, int height, const std::string& targetFormat)
		{
			PathSetup s;
			s.path = path;
			const bool yuv = path == VpMotionWarmup::LumaPath::Yuv;
			s.contract.path = path;
			s.contract.planeFormats = yuv ? std::vector<std::string>{ "r16", "rg16" } : std::vector<std::string>{ "r16" };
			s.contract.chromaShiftX = yuv ? -0.5 : 0.0;
			s.contract.chromaShiftY = 0.0;
			s.contract.matchWidth = width;
			s.contract.matchHeight = height;
			s.contract.warp = true;
			s.contract.targetFormat = targetFormat;
			s.contract.revision = 1;
			s.plan.luma.format = "r16";
			s.plan.luma.w = width;
			s.plan.luma.h = height;
			s.plan.chroma.format = yuv ? "rg16" : "";
			s.plan.chroma.w = yuv ? width / 2 : 0;
			s.plan.chroma.h = yuv ? height : 0;
			s.plan.fullRange = false;
			s.plan.matcher = DejudderTestSettings();
			return s;
		}

		inline pl_frame SourceFrame(const Dejudder::Planes& planes)
		{
			pl_frame image{};
			image.num_planes = planes.chroma ? 2 : 1;
			image.planes[0].texture = planes.luma;
			image.planes[0].components = 1;
			image.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			if (planes.chroma)
			{
				image.planes[1].texture = planes.chroma;
				image.planes[1].components = 2;
				image.planes[1].component_mapping[0] = PL_CHANNEL_CB;
				image.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			}
			image.repr.sys = planes.chroma ? PL_COLOR_SYSTEM_BT_709 : PL_COLOR_SYSTEM_RGB;
			image.repr.levels = PL_COLOR_LEVELS_LIMITED;
			image.color.primaries = PL_COLOR_PRIM_BT_709;
			image.color.transfer = PL_COLOR_TRC_BT_1886;
			if (planes.chroma)
				pl_frame_set_chroma_location(&image, PL_CHROMA_LEFT);
			return image;
		}

		inline pl_frame TargetFrame(pl_tex texture)
		{
			pl_frame t = TargetLutGpuFixture::MakeRgbFrame(texture);
			t.repr.levels = PL_COLOR_LEVELS_LIMITED;   // VP's output: the repair has work to do on 7.360.1
			t.color.transfer = PL_COLOR_TRC_BT_1886;
			return t;
		}

		inline pl_render_params RenderParams()
		{
			pl_render_params params = pl_render_fast_params;
			params.dither_params = nullptr;
			params.error_diffusion = nullptr;
			return params;
		}

		// The worker side of the adopt flow: Job::Compile on its private device into the job's own PRIVATE cache, on
		// another thread, publishing the blob; then the render side adopts it between windows. Asserts the adoption is counted as
		// worker compiles (exactly the objects it added) and never as render or ambiguous.
		inline void WarmPrivatelyAndAdopt(TargetLutGpuFixture& fixture, pl_cache shared, ShaderCompileCounter& counter,
			const pl_frame& source, const pl_frame& target, const pl_render_params& params, const PathSetup& setup)
		{
			Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
			Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
			DXGI_ADAPTER_DESC description{};
			Assert::IsTrue(SUCCEEDED(fixture.Device()->QueryInterface(IID_PPV_ARGS(dxgiDevice.GetAddressOf()))));
			Assert::IsTrue(SUCCEEDED(dxgiDevice->GetAdapter(adapter.GetAddressOf())));
			Assert::IsTrue(SUCCEEDED(adapter->GetDesc(&description)));
			VpMotionWarmup::Job job(source, target, params, setup.contract, setup.plan);
			job.adapter = description.AdapterLuid;
			job.featureLevel = fixture.Device()->GetFeatureLevel();
			job.noCompute = false;

			std::vector<uint8_t> blob;
			bool compiled = false;
			std::string error;
			std::thread worker([&]() {
				try
				{
					compiled = job.Compile(blob);
				}
				catch (const std::exception& e)
				{
					error = e.what();
				}
			});
			worker.join();
			Assert::IsTrue(compiled, ExtendedRangeGpuProbe::ToWide("the motion warm-up job failed on its private device: " + error).c_str());
			Assert::IsFalse(blob.empty(), L"the job published the warmed shaders");

			const size_t objectsBefore = VpWarmCacheMarker::CountShaderObjects(shared);
			const unsigned long long workerBefore = WorkerCompiles(counter);
			const unsigned long long renderBefore = RenderCompiles(counter);
			const unsigned long long ambiguousBefore = AmbiguousCompiles(counter);
			counter.AdoptWorkerCache(shared, blob.data(), blob.size());
			const size_t objectsAfter = VpWarmCacheMarker::CountShaderObjects(shared);
			const int added = static_cast<int>(objectsAfter > objectsBefore ? (objectsAfter - objectsBefore) : 0u);
			Assert::IsTrue(added > 0, L"adoption brought the worker's shaders into the shared cache");
			Assert::AreEqual(static_cast<unsigned long long>(added), WorkerCompiles(counter) - workerBefore,
				L"adopted shader objects (excluding VPVWARM1 metadata markers) are counted as worker compiles, exactly");
			Assert::AreEqual(renderBefore, RenderCompiles(counter), L"adoption is never a render compile");
			Assert::AreEqual(ambiguousBefore, AmbiguousCompiles(counter), L"adoption is never ambiguous");
		}

		// The real render-thread estimate: a fresh MotionWarp (its own dispatch, so only pl_cache can help), the
		// worker's own sequence (A,A then A,B), inside one counted frame window.
		inline unsigned long long EstimateDelta(TargetLutGpuFixture& fixture, pl_cache cache, ShaderCompileCounter& counter,
			const Dejudder::Settings& settings, const Dejudder::Planes& a, const Dejudder::Planes& b, uint64_t seq)
		{
			const unsigned long long before = RenderCompiles(counter);
			Dejudder::MotionWarp warp(fixture.Log(), fixture.Gpu(), settings);
			counter.FrameBegin(cache);
			const bool first = warp.Estimate(a, a);
			const bool second = warp.Estimate(a, b);
			pl_gpu_finish(fixture.Gpu());
			counter.FrameEnd(cache, seq);
			Assert::IsTrue(first && second, ExtendedRangeGpuProbe::ToWide("render-side estimate failed: " + warp.LastError()).c_str());
			return RenderCompiles(counter) - before;
		}
	}

	namespace MotionWarmupJobTestDetail
	{
		struct TexGuard
		{
			pl_gpu g;
			pl_tex t;
			~TexGuard() { pl_tex_destroy(g, &t); }
		};
		struct RendererGuard
		{
			pl_renderer r;
			~RendererGuard() { pl_renderer_destroy(&r); }
		};
		struct PlLogGuard
		{
			TargetLutGpuFixture& f;
			PlLogGuard(TargetLutGpuFixture& fx, std::string* s) : f(fx) { f.CaptureLog(s); }
			~PlLogGuard() { f.CaptureLog(nullptr); }
		};
	}

	TEST_CLASS(MotionWarmupJobWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(WorkerWarmupLeavesNoRenderThreadCompileForTheEstimate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(WorkerWarmupLeavesNoRenderThreadCompileForTheEstimate)
		{
			using namespace MotionWarmupJobTestDetail;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			PlLogGuard logGuard(fixture, &log);
			pl_gpu gpu = fixture.Gpu();
			const int width = 256, height = 128;
			static constexpr int dx = 12, dy = 6;
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame fa = MakeDejudderFrame(width, height, [](int x, int y) { return DejudderTexture(x, y); }, chroma);
			const DejudderFrame fb = MakeDejudderFrame(width, height, [](int x, int y) { return DejudderTexture(x - dx, y - dy); },
				[](int x, int y, int c) { return DejudderTexture((x - dx / 2) * 2, y - dy, 7 + c); });
			DejudderGpuPlanes pa, pb;
			UploadDejudderFrame(gpu, fa, pa);
			UploadDejudderFrame(gpu, fb, pb);
			pl_tex_params tp{};
			tp.w = width;
			tp.h = height;
			tp.format = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			tp.renderable = true;
			tp.host_readable = true;
			TexGuard targetGuard{ gpu, pl_tex_create(gpu, &tp) };
			pl_tex targetTexture = targetGuard.t;
			Assert::IsNotNull(targetTexture);
			const pl_render_params params = RenderParams();

			for (const VpMotionWarmup::LumaPath path : { VpMotionWarmup::LumaPath::Yuv, VpMotionWarmup::LumaPath::RgbLuma })
			{
				const bool yuv = path == VpMotionWarmup::LumaPath::Yuv;
				const std::wstring label = yuv ? L"YUV" : L"RGB-luma";
				const PathSetup setup = MakePath(path, width, height, tp.format->name);
				Dejudder::Planes a = pa.planes;
				Dejudder::Planes b = pb.planes;
				if (!yuv)
				{
					a.chroma = nullptr;   // the RGB unpack's luma only
					b.chroma = nullptr;
				}
				const pl_frame source = SourceFrame(a);
				const pl_frame target = TargetFrame(targetTexture);

				// Negative control first (same device, same estimate): a cold cache, no warm-up -> compiles counted.
				// One counter per cache: the counter compares a cache with itself between windows.
				{
					ShaderCompileCounter coldCounter;
					OwnedCache cold;
					AttachCache attach(gpu, cold.cache);
					const unsigned long long delta = EstimateDelta(fixture, cold.cache, coldCounter, setup.plan.matcher, a, b, 1);
					Assert::IsTrue(pl_cache_objects(cold.cache) > 0, (label + L": precondition: the cold estimate compiled").c_str());
					Assert::IsTrue(delta > 0, (label + L": without the warm-up the estimate compiles on the render thread").c_str());
				}

				// The warm-up on the worker's private device, adoption, then the same estimate on the render device.
				ShaderCompileCounter counter;
				OwnedCache warm;
				WarmPrivatelyAndAdopt(fixture, warm.cache, counter, source, target, params, setup);
				const int warmObjects = pl_cache_objects(warm.cache);
				const unsigned long long ambiguousBefore = AmbiguousCompiles(counter);
				AttachCache attach(gpu, warm.cache);
				const unsigned long long delta = EstimateDelta(fixture, warm.cache, counter, setup.plan.matcher, a, b, 2);
				Assert::AreEqual(0ull, delta, (label + L": after the worker warm-up the estimate costs the render thread no compile").c_str());
				Assert::AreEqual(ambiguousBefore, AmbiguousCompiles(counter), (label + L": and nothing is ambiguous").c_str());
				Assert::AreEqual(warmObjects, pl_cache_objects(warm.cache), (label + L": nothing new was translated").c_str());
			}
			AssertCleanLibplaceboLog(log, "WorkerWarmupLeavesNoRenderThreadCompileForTheEstimate");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(WorkerTwinRenderLeavesNoRenderThreadCompileForTheSixDChain)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(WorkerTwinRenderLeavesNoRenderThreadCompileForTheSixDChain)
		{
			using namespace MotionWarmupJobTestDetail;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			PlLogGuard logGuard(fixture, &log);
			pl_gpu gpu = fixture.Gpu();
			const int width = 256, height = 128;
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame fa = MakeDejudderFrame(width, height, [](int x, int y) { return DejudderTexture(x, y); }, chroma);
			DejudderGpuPlanes pa;
			UploadDejudderFrame(gpu, fa, pa);
			pl_tex_params tp{};
			tp.w = width;
			tp.h = height;
			tp.format = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			tp.renderable = true;
			tp.host_readable = true;
			TexGuard targetGuard{ gpu, pl_tex_create(gpu, &tp) };
			pl_tex targetTexture = targetGuard.t;
			Assert::IsNotNull(targetTexture);
			const pl_render_params params = RenderParams();
			const pl_frame source = SourceFrame(pa.planes);
			const pl_frame target = TargetFrame(targetTexture);

			PathSetup setup = MakePath(VpMotionWarmup::LumaPath::Yuv, width, height, tp.format->name);
			// The hooks de-judder WILL submit once engaged, as production keys them (spec 5d S2): not hand-written.
			setup.contract.hooks = PreEngagementHooks(target);
			Assert::IsTrue(std::find(setup.contract.hooks.begin(), setup.contract.hooks.end(),
				std::string(VpMotionWarmup::Job::kCacheName)) != setup.contract.hooks.end(),
				L"the pre-engagement key must already contain the de-judder cache hook");

			// The real render-thread render with the REAL hooks in that order, in one counted frame window, on a
			// fresh renderer (its own pass objects: only pl_cache can help).
			auto realRender = [&](pl_cache cache, ShaderCompileCounter& counter, uint64_t seq, const pl_hook* extra) {
				DejudderRendered::Cache cacheHook;
				OutputEncodingRepair::Hook repair;
				std::vector<const pl_hook*> hooks = RealHooks(setup.contract.hooks, repair, cacheHook);
				if (extra)
					hooks.push_back(extra);
				repair.SetTarget(target.repr);
				pl_render_params p = params;
				p.hooks = hooks.data();
				p.num_hooks = static_cast<int>(hooks.size());
				RendererGuard rendererGuard{ pl_renderer_create(fixture.Log(), gpu) };
				Assert::IsNotNull(rendererGuard.r);
				cacheHook.Arm(seq);
				pl_frame t = target;
				const unsigned long long before = RenderCompiles(counter);
				counter.FrameBegin(cache);
				const bool ok = pl_render_image(rendererGuard.r, &source, &t, &p);
				pl_gpu_finish(gpu);
				counter.FrameEnd(cache, seq);
				cacheHook.Release();
				Assert::IsTrue(ok, L"the real 6d render failed");
				return RenderCompiles(counter) - before;
			};

			// Negative control (same device, same chain): cold cache, no twins -> compiles counted. One counter per cache.
			{
				ShaderCompileCounter counter;
				OwnedCache cold;
				AttachCache attach(gpu, cold.cache);
				Assert::IsTrue(realRender(cold.cache, counter, 1, nullptr) > 0, L"without the twin render the 6d chain compiles on the render thread");
			}
			// The twin render on the worker, adoption, then the real render: no render-thread compile.
			{
				ShaderCompileCounter counter;
				OwnedCache warm;
				WarmPrivatelyAndAdopt(fixture, warm.cache, counter, source, target, params, setup);
				AttachCache attach(gpu, warm.cache);
				const int warmObjects = pl_cache_objects(warm.cache);
				Assert::AreEqual(0ull, realRender(warm.cache, counter, 2, nullptr),
					L"the worker's twins (repair, cache) in the live order must leave the real 6d render nothing to compile");
				Assert::AreEqual(warmObjects, pl_cache_objects(warm.cache), L"nothing new was translated");
			}
			// A hook in the live chain with no twin: one "not warmed" line, and its compile is still counted.
			{
				DebugLogCapture capture;
				ShaderCompileCounter counter;
				OwnedCache warm;
				PathSetup partial = setup;
				partial.contract.hooks.push_back("soak_shader_test_hook_without_twin");
				WarmPrivatelyAndAdopt(fixture, warm.cache, counter, source, target, params, partial);
				const std::string log = capture.Text();
				Assert::IsTrue(log.find("Motion warm-up: not warmed: ") != std::string::npos,
					ExtendedRangeGpuProbe::ToWide("a hook without a twin must be reported once as not warmed; log: " + log).c_str());

				// A PRE_OUTPUT texture hook the worker could not warm (unique GLSL, so it is never in the cache).
				struct Untwinned
				{
					pl_hook hook{};
					Untwinned()
					{
						hook.stages = PL_HOOK_PRE_OUTPUT;
						hook.input = PL_HOOK_SIG_TEX;
						hook.signature = 0x53534841444552ull;   // "SSHADER"
						hook.hook = [](void*, const pl_hook_params* hp) -> pl_hook_res {
							pl_hook_res none{};
							pl_shader sh = pl_dispatch_begin(hp->dispatch);
							pl_sample_src src{};
							src.tex = hp->tex;
							src.components = hp->components;
							if (!pl_shader_sample_nearest(sh, &src))
							{
								pl_dispatch_abort(hp->dispatch, &sh);
								return none;
							}
							pl_custom_shader scale{};
							scale.description = "soak-shader untwinned probe";
							scale.body = "color.rgb = color.rgb * 0.999755859375;";
							scale.input = PL_SHADER_SIG_COLOR;
							scale.output = PL_SHADER_SIG_COLOR;
							if (!pl_shader_custom(sh, &scale))
							{
								pl_dispatch_abort(hp->dispatch, &sh);
								return none;
							}
							pl_tex out = hp->get_tex(hp->priv, hp->tex->params.w, hp->tex->params.h);
							pl_dispatch_params dp{};
							dp.shader = &sh;
							dp.target = out;
							if (!out || !pl_dispatch_finish(hp->dispatch, &dp))
								return none;
							pl_hook_res res{};
							res.output = PL_HOOK_SIG_TEX;
							res.tex = out;
							res.repr = hp->repr;
							res.color = hp->color;
							res.components = hp->components;
							res.rect = hp->rect;
							return res;
						};
					}
				} untwinned;
				AttachCache attach(gpu, warm.cache);
				Assert::IsTrue(realRender(warm.cache, counter, 3, &untwinned.hook) > 0,
					L"the compile of a hook the worker did not warm is counted on the render thread (the counter stays the judge)");
			}
			AssertCleanLibplaceboLog(log, "WorkerTwinRenderLeavesNoRenderThreadCompileForTheSixDChain");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(EngagedDejudderFrameIsBitIdenticalWithAndWithoutTheWarmup)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EngagedDejudderFrameIsBitIdenticalWithAndWithoutTheWarmup)
		{
			using namespace MotionWarmupJobTestDetail;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			PlLogGuard logGuard(fixture, &log);
			pl_gpu gpu = fixture.Gpu();
			const int width = 256, height = 128;
			static constexpr int dx = 12, dy = 6;
			auto chroma = [](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); };
			const DejudderFrame fa = MakeDejudderFrame(width, height, [](int x, int y) { return DejudderTexture(x, y); }, chroma);
			const DejudderFrame fb = MakeDejudderFrame(width, height, [](int x, int y) { return DejudderTexture(x - dx, y - dy); },
				[](int x, int y, int c) { return DejudderTexture((x - dx / 2) * 2, y - dy, 7 + c); });
			DejudderGpuPlanes pa, pb;
			UploadDejudderFrame(gpu, fa, pa);
			UploadDejudderFrame(gpu, fb, pb);
			pl_tex_params tp{};
			tp.w = width;
			tp.h = height;
			tp.format = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			tp.renderable = true;
			tp.host_readable = true;
			TexGuard targetGuard{ gpu, pl_tex_create(gpu, &tp) };
			pl_tex targetTexture = targetGuard.t;
			Assert::IsNotNull(targetTexture);
			const pl_render_params params = RenderParams();
			const pl_frame source = SourceFrame(pa.planes);
			const pl_frame target = TargetFrame(targetTexture);
			PathSetup setup = MakePath(VpMotionWarmup::LumaPath::Yuv, width, height, tp.format->name);
			setup.contract.hooks = PreEngagementHooks(target);

			// One engaged de-judder frame, exactly as DejudderHookTests drives it: A rendered with the cache armed
			// (and the repair), the estimate (twice, for the hysteresis), the 6d warp, the output-only render.
			auto engagedFrame = [&](pl_cache cache) {
				AttachCache attach(gpu, cache);
				RendererGuard rendererGuard{ pl_renderer_create(fixture.Log(), gpu) };
				pl_renderer renderer = rendererGuard.r;
				Assert::IsNotNull(renderer);
				Dejudder::MotionWarp warp(fixture.Log(), gpu, setup.plan.matcher);
				DejudderRendered::Cache cacheHook;
				DejudderRendered::Warp rendered(fixture.Log(), gpu);
				OutputEncodingRepair::Hook repair;
				std::vector<const pl_hook*> hooks = RealHooks(setup.contract.hooks, repair, cacheHook);
				repair.SetTarget(target.repr);
				pl_render_params p = params;
				p.hooks = hooks.data();
				p.num_hooks = static_cast<int>(hooks.size());
				cacheHook.Arm(7);
				pl_frame t = target;
				Assert::IsTrue(pl_render_image(renderer, &source, &t, &p), L"A with the cache armed");
				Assert::IsNotNull(cacheHook.Texture(7), L"precondition: the cache kept A's picture");
				Assert::IsTrue(warp.Estimate(pa.planes, pb.planes) && warp.Estimate(pa.planes, pb.planes), L"the estimate");
				DejudderRendered::Geometry g;
				g.sourceCrop = { 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height) };
				g.targetCrop = { 0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height) };
				pl_tex out = nullptr;
				Assert::IsTrue(rendered.Run(cacheHook.Texture(7), warp.Field(), warp.FrameTrust(),
					warp.GetSettings().minTrustedShare, 0.5f, g, out), ExtendedRangeGpuProbe::ToWide(rendered.Error()).c_str());
				pl_frame image = DejudderRendered::Frame(out, cacheHook.Repr(), cacheHook.Color());
				std::vector<const pl_hook*> kept;
				const pl_render_params outputOnly = DejudderRendered::OutputOnly(params, {}, kept);
				pl_frame t2 = target;
				Assert::IsTrue(pl_render_image(renderer, &image, &t2, &outputOnly), L"the engaged extra frame");
				pl_gpu_finish(gpu);
				std::vector<RgbaPixel> pixels(static_cast<size_t>(width) * height);
				pl_tex_transfer_params d{};
				d.tex = targetTexture;
				d.ptr = pixels.data();
				Assert::IsTrue(pl_tex_download(gpu, &d));
				cacheHook.Release();
				return pixels;
			};

			OwnedCache cold;
			const std::vector<RgbaPixel> without = engagedFrame(cold.cache);
			ShaderCompileCounter counter;
			OwnedCache warm;
			WarmPrivatelyAndAdopt(fixture, warm.cache, counter, source, target, params, setup);
			const std::vector<RgbaPixel> with = engagedFrame(warm.cache);
			Assert::AreEqual(without.size(), with.size());
			size_t differing = 0;
			for (size_t i = 0; i < with.size(); ++i)
			{
				const bool same = with[i].r == without[i].r && with[i].g == without[i].g && with[i].b == without[i].b &&
					with[i].a == without[i].a;
				differing += same ? 0 : 1;
			}
			Assert::AreEqual(size_t{ 0 }, differing, L"an engaged de-judder frame must be bit-identical with and without the warm-up");

			// Not vacuous: the engaged frame is not A unchanged (the warp really moved the picture).
			RendererGuard plainRenderer{ pl_renderer_create(fixture.Log(), gpu) };
			Assert::IsNotNull(plainRenderer.r);
			pl_frame t = target;
			Assert::IsTrue(pl_render_image(plainRenderer.r, &source, &t, &params));
			pl_gpu_finish(gpu);
			std::vector<RgbaPixel> plainA(with.size());
			pl_tex_transfer_params d{};
			d.tex = targetTexture;
			d.ptr = plainA.data();
			Assert::IsTrue(pl_tex_download(gpu, &d));
			size_t moved = 0;
			for (size_t i = 0; i < with.size(); ++i)
				moved += (with[i].g != plainA[i].g) ? 1 : 0;
			Assert::IsTrue(moved > with.size() / 20, L"precondition: the compared frame is an engaged (warped) frame, not A");
			AssertCleanLibplaceboLog(log, "EngagedDejudderFrameIsBitIdenticalWithAndWithoutTheWarmup");
		}
	};

	// X4 A-3 (preflight-fix-spec section X4): a live VP-V -> Original switch must not leave a QUEUED motion warm-up job to start
	// on the Original pathway. Controller::EnterOriginalPathway cancels the worker's pending job (NlsPipelinePreparation::Submit /
	// Get / Invalidate, Bill's worker) without joining: a job already running finishes (a driver call cannot be interrupted).
	// The Controller owns its worker privately and has no test seam; the test reaches that member through the standard
	// explicit-instantiation access idiom below (no production change, no macro tricks). The jobs are plain callables, so the
	// test needs no GPU. Every wait is bounded (kBound); a job never blocks longer than kBound.
	namespace MotionWarmupControllerTestDetail
	{
		template <class Tag, typename Tag::type Member>
		struct ExposeMember
		{
			friend typename Tag::type MemberOf(Tag) { return Member; }
		};

		struct ControllerWorker
		{
			using type = NlsPipelinePreparation VpMotionWarmup::Controller::*;
			friend type MemberOf(ControllerWorker);
		};

		template struct ExposeMember<ControllerWorker, &VpMotionWarmup::Controller::worker>;

		inline NlsPipelinePreparation& WorkerOf(VpMotionWarmup::Controller& controller)
		{
			return controller.*MemberOf(ControllerWorker{});
		}

		struct ControllerActiveWorker
		{
			using type = std::shared_ptr<NlsPipelinePreparation> VpMotionWarmup::Controller::*;
			friend type MemberOf(ControllerActiveWorker);
		};
		template struct ExposeMember<ControllerActiveWorker, &VpMotionWarmup::Controller::activeWorker>;

		struct ControllerLookup
		{
			using type = VpMotionWarmup::Status (VpMotionWarmup::Controller::*)(const std::string&) const;
			friend type MemberOf(ControllerLookup);
		};
		template struct ExposeMember<ControllerLookup, &VpMotionWarmup::Controller::Lookup>;

		struct ControllerRememberAdopted
		{
			using type = void (VpMotionWarmup::Controller::*)(const std::string&);
			friend type MemberOf(ControllerRememberAdopted);
		};
		template struct ExposeMember<ControllerRememberAdopted, &VpMotionWarmup::Controller::RememberAdopted>;

		struct ControllerAdopted
		{
			using type = std::set<std::string> VpMotionWarmup::Controller::*;
			friend type MemberOf(ControllerAdopted);
		};
		template struct ExposeMember<ControllerAdopted, &VpMotionWarmup::Controller::adopted>;

		// Generous against scheduling noise; the jobs themselves take microseconds once released.
		constexpr std::chrono::milliseconds kBound{ 5000 };
		// How long a wrongly kept queued job gets to start after the running one returns. The worker re-takes its mutex and starts
		// the next pending job at once (NlsPipelinePreparation::Run); ~13 Windows scheduler quanta (15.6 ms) cover a
		// below-normal-priority thread on a loaded machine. The run counter is the secondary check: the primary one, the key's
		// status, is deterministic (a kept job's key reads Pending, then Ready; only a cancel makes it Missing).
		constexpr std::chrono::milliseconds kPickUpWindow{ 200 };

		struct Jobs
		{
			std::mutex lock;
			std::condition_variable changed;
			bool released = false;
			std::atomic<bool> firstStarted{ false };
			std::atomic<bool> firstFinished{ false };
			std::atomic<int> secondRuns{ 0 };

			void Unblock()
			{
				{
					std::lock_guard<std::mutex> guard(lock);
					released = true;
				}
				changed.notify_all();
			}
		};

		// Releases the blocking job on every exit path, so the worker's join in ~Controller never waits on the test.
		struct ReleaseOnExit
		{
			Jobs& jobs;
			~ReleaseOnExit() { jobs.Unblock(); }
		};

		template <class Predicate>
		bool WaitFor(Predicate done, std::chrono::milliseconds bound)
		{
			const auto deadline = std::chrono::steady_clock::now() + bound;
			while (!done() && std::chrono::steady_clock::now() < deadline)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			return done();
		}

		// Bill's Submit uses try_to_lock: it may refuse while the worker holds its mutex for a moment. Retry, bounded.
		inline bool SubmitBounded(NlsPipelinePreparation& worker, const std::string& key, std::function<bool()> job)
		{
			return WaitFor([&] { return worker.Submit(key, job); }, kBound);
		}

		const std::string kFirstKey = "a3-first";
		const std::string kSecondKey = "a3-second";

		// First job running and blocked, second job queued behind it (pending). Returns the shared job state.
		inline std::shared_ptr<Jobs> QueueBlockedAndPending(NlsPipelinePreparation& worker)
		{
			auto jobs = std::make_shared<Jobs>();
			Assert::IsTrue(SubmitBounded(worker, kFirstKey, [jobs] {
				jobs->firstStarted = true;
				std::unique_lock<std::mutex> guard(jobs->lock);
				jobs->changed.wait_for(guard, kBound, [&] { return jobs->released; });
				jobs->firstFinished = true;
				return true;
			}), L"precondition: the worker took the first job");
			Assert::IsTrue(WaitFor([&] { return jobs->firstStarted.load(); }, kBound), L"precondition: the first job started");
			Assert::IsTrue(SubmitBounded(worker, kSecondKey, [jobs] {
				++jobs->secondRuns;
				return true;
			}), L"precondition: the worker took the second job");
			Assert::IsTrue(worker.Get(kSecondKey) == NlsPipelinePreparation::Status::Pending,
				L"precondition: the second key is queued (Pending) behind the running first job");
			Assert::AreEqual(0, jobs->secondRuns.load(), L"precondition: the second job has not run");
			return jobs;
		}
	}

	TEST_CLASS(MotionWarmupControllerTests)
	{
	public:
		// RED at 7f7640ac0: EnterOriginalPathway leaves the pending job queued, so it runs once the first job returns.
		BEGIN_TEST_METHOD_ATTRIBUTE(EnterOriginalPathwayCancelsTheQueuedWarmupJob)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EnterOriginalPathwayCancelsTheQueuedWarmupJob)
		{
			using namespace MotionWarmupControllerTestDetail;
			VpMotionWarmup::Controller controller;
			NlsPipelinePreparation& worker = WorkerOf(controller);
			const std::shared_ptr<Jobs> jobs = QueueBlockedAndPending(worker);
			ReleaseOnExit release{ *jobs };

			controller.EnterOriginalPathway();
			Assert::IsFalse(jobs->firstFinished.load(),
				L"EnterOriginalPathway returned while the running job is still blocked: it never joins the worker (render thread)");
			Assert::IsTrue(worker.Get(kSecondKey) == NlsPipelinePreparation::Status::Missing,
				L"EnterOriginalPathway cancels the queued warm-up key (still Pending = left to start on the Original pathway)");

			jobs->Unblock();
			Assert::IsTrue(WaitFor([&] { return jobs->firstFinished.load(); }, kBound), L"the running job finishes once released");
			std::this_thread::sleep_for(kPickUpWindow);
			Assert::AreEqual(0, jobs->secondRuns.load(), L"the queued warm-up job never runs after EnterOriginalPathway");
			Assert::IsTrue(worker.Get(kSecondKey) == NlsPipelinePreparation::Status::Missing,
				L"the cancelled key stays Missing (never Ready / Failed)");
		}

		// Negative control (green at 7f7640ac0 and after): the same setup without EnterOriginalPathway runs the queued job, so
		// the harness can see a queued job run and the assertion above is not vacuous.
		BEGIN_TEST_METHOD_ATTRIBUTE(WithoutEnterOriginalPathwayTheQueuedWarmupJobRuns)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(WithoutEnterOriginalPathwayTheQueuedWarmupJobRuns)
		{
			using namespace MotionWarmupControllerTestDetail;
			VpMotionWarmup::Controller controller;
			NlsPipelinePreparation& worker = WorkerOf(controller);
			const std::shared_ptr<Jobs> jobs = QueueBlockedAndPending(worker);
			ReleaseOnExit release{ *jobs };

			jobs->Unblock();
			Assert::IsTrue(WaitFor([&] { return jobs->firstFinished.load(); }, kBound), L"the running job finishes once released");
			Assert::IsTrue(WaitFor([&] { return worker.Get(kSecondKey) == NlsPipelinePreparation::Status::Ready; }, kBound),
				L"control: the queued job runs and its key becomes Ready");
			std::this_thread::sleep_for(kPickUpWindow);
			Assert::AreEqual(1, jobs->secondRuns.load(), L"control: the queued job runs exactly once when nothing cancels it");
		}

		// GAP-02 (Batch 3 CPU): EnterOriginalPathway must call Invalidate(true) so a completed-but-unadopted key
		// (activeWorker->Get == Ready, Lookup == Pending) is purged to Missing rather than stranded, and adopted
		// key tracking must evict FIFO at kMaxAdoptedKeys (64).
		BEGIN_TEST_METHOD_ATTRIBUTE(EnterOriginalPathwayPurgesCompletedUnadoptedKeyAndAdoptedMapEvictsFifoAt64)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EnterOriginalPathwayPurgesCompletedUnadoptedKeyAndAdoptedMapEvictsFifoAt64)
		{
			using namespace MotionWarmupControllerTestDetail;
			VpMotionWarmup::Controller controller;
			std::shared_ptr<NlsPipelinePreparation>& active = controller.*MemberOf(ControllerActiveWorker{});
			Assert::IsTrue(active == nullptr, L"controller activeWorker must stay lazily null until Prepare()");
			active = std::make_shared<NlsPipelinePreparation>();

			Assert::IsTrue(SubmitBounded(*active, kFirstKey, []() { return true; }),
				L"precondition: activeWorker accepted kFirstKey");
			Assert::IsTrue(WaitFor([&] { return active->Get(kFirstKey) == NlsPipelinePreparation::Status::Ready; }, kBound),
				L"precondition: kFirstKey completed on activeWorker");
			auto lookup = [&](const std::string& k) { return (controller.*MemberOf(ControllerLookup{}))(k); };
			Assert::IsTrue(lookup(kFirstKey) == VpMotionWarmup::Status::Pending,
				L"completed-but-unadopted key must report Pending before adoption");

			controller.EnterOriginalPathway();
			Assert::IsTrue(active->Get(kFirstKey) == NlsPipelinePreparation::Status::Missing,
				L"EnterOriginalPathway must purge completed keys from activeWorker via Invalidate(true)");
			Assert::IsTrue(lookup(kFirstKey) == VpMotionWarmup::Status::Missing,
				L"EnterOriginalPathway must not strand completed-but-unadopted key in Pending");

			auto remember = [&](const std::string& k) { (controller.*MemberOf(ControllerRememberAdopted{}))(k); };
			const std::set<std::string>& adopted = controller.*MemberOf(ControllerAdopted{});
			for (int i = 0; i < 65; ++i)
				remember("k-" + std::to_string(i));
			Assert::AreEqual<size_t>(64, adopted.size(), L"adopted set must stay bounded at kMaxAdoptedKeys == 64");
			Assert::IsTrue(lookup("k-0") == VpMotionWarmup::Status::Missing, L"oldest adopted key must be evicted FIFO at 65th insert");
			Assert::IsTrue(lookup("k-1") == VpMotionWarmup::Status::Ready, L"second-oldest adopted key must remain Ready");
			Assert::IsTrue(lookup("k-64") == VpMotionWarmup::Status::Ready, L"newest adopted key must be Ready");
		}

		// #1131 #4: deterministic race proof for VpMotionWarmup::PublishBlobIfNotCancelled (repeated 10x).
		// Simulates Controller::Reset / Cancel winning published.mutex after the worker passed its outer !Cancelled()
		// check: the test thread holds published.mutex while spawning the worker, sets cancel=true and clears
		// published.blobs / published.any=false, then unlocks. The worker MUST re-check cancel inside published.mutex,
		// return false, and leave published.blobs empty with published.any == false.
		// Negative control: with cancel == false (and cancel == nullptr), PublishBlobIfNotCancelled returns true,
		// inserts key, and sets published.any == true.
		BEGIN_TEST_METHOD_ATTRIBUTE(PublishBlobIfNotCancelledRejectsCancelledWorkerInsidePublishedMutex)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PublishBlobIfNotCancelledRejectsCancelledWorkerInsidePublishedMutex)
		{
			const std::vector<uint8_t> payload = { 0x10u, 0x20u, 0x30u, 0x40u };

			for (int iter = 0; iter < 10; ++iter)
			{
				VpMotionWarmup::Published published;
				std::atomic<bool> cancel{ false };
				std::atomic<bool> workerEntered{ false };
				std::atomic<bool> workerResult{ true };
				const std::string key = "race-key-" + std::to_string(iter);

				std::unique_lock<std::mutex> hold(published.mutex);
				published.blobs["pre-reset-stale"] = { 0xFFu };
				published.any.store(true, std::memory_order_release);

				std::thread worker([&]() {
					std::vector<uint8_t> blob = payload;
					workerEntered.store(true, std::memory_order_release);
					const bool ok = VpMotionWarmup::PublishBlobIfNotCancelled(
						published, key, std::move(blob), &cancel);
					workerResult.store(ok, std::memory_order_release);
				});

				while (!workerEntered.load(std::memory_order_acquire))
					std::this_thread::yield();
				// Give the worker thread a scheduling turn to block on published.mutex.
				std::this_thread::yield();

				// Concurrent Reset / Cancel wins published.mutex before the worker enters it.
				cancel.store(true, std::memory_order_release);
				published.blobs.clear();
				published.any.store(false, std::memory_order_release);
				hold.unlock();

				worker.join();

				Assert::IsFalse(workerResult.load(std::memory_order_acquire),
					L"#1131 #4: cancelled worker must return false from PublishBlobIfNotCancelled");
				Assert::IsTrue(published.blobs.empty(),
					L"#1131 #4: cancelled worker must NOT insert a blob after Reset cleared published.blobs");
				Assert::IsFalse(published.any.load(std::memory_order_acquire),
					L"#1131 #4: published.any must remain false after cancelled worker exits");
			}

			// Mandatory in-test negative control (Rule 3): with cancel == false under the exact same mutex handoff,
			// PublishBlobIfNotCancelled returns true, inserts key with the exact payload, and sets published.any == true.
			{
				VpMotionWarmup::Published published;
				std::atomic<bool> cancel{ false };
				std::atomic<bool> workerEntered{ false };
				std::atomic<bool> workerResult{ false };
				const std::string key = "control-not-cancelled";

				std::unique_lock<std::mutex> hold(published.mutex);
				std::thread worker([&]() {
					std::vector<uint8_t> blob = payload;
					workerEntered.store(true, std::memory_order_release);
					const bool ok = VpMotionWarmup::PublishBlobIfNotCancelled(
						published, key, std::move(blob), &cancel);
					workerResult.store(ok, std::memory_order_release);
				});

				while (!workerEntered.load(std::memory_order_acquire))
					std::this_thread::yield();
				std::this_thread::yield();
				hold.unlock();

				worker.join();

				Assert::IsTrue(workerResult.load(std::memory_order_acquire),
					L"negative control: uncancelled worker must return true");
				Assert::AreEqual<size_t>(1u, published.blobs.size(),
					L"negative control: uncancelled worker must insert key");
				Assert::AreEqual<size_t>(1u, published.blobs.count(key),
					L"negative control: inserted key must match");
				Assert::IsTrue(published.blobs[key] == payload,
					L"negative control: published blob payload must match");
				Assert::IsTrue(published.any.load(std::memory_order_acquire),
					L"negative control: published.any must become true");

				// Null cancel pointer also publishes cleanly.
				std::vector<uint8_t> second = payload;
				Assert::IsTrue(VpMotionWarmup::PublishBlobIfNotCancelled(
					published, "control-null-cancel", std::move(second), nullptr),
					L"negative control: null cancel pointer must publish and return true");
				Assert::AreEqual<size_t>(2u, published.blobs.size());
			}
		}
	};

	TEST_CLASS(WarmCacheMarkerContractTests)
	{
		struct LocalCache
		{
			pl_cache cache = nullptr;
			LocalCache()
			{
				pl_cache_params cp{};
				cache = pl_cache_create(&cp);
			}
			~LocalCache() { pl_cache_destroy(&cache); }
		};

		static void PutDummyObject(pl_cache cache, uint64_t key, uint32_t seed)
		{
			uint8_t payload[40] = {};
			std::memcpy(payload, &key, sizeof(key));
			std::memcpy(payload + 8, &seed, sizeof(seed));
			pl_cache_obj obj{};
			obj.key = key;
			obj.data = payload;
			obj.size = sizeof(payload);
			pl_cache_set(cache, &obj);
		}

		static void EvictObject(pl_cache cache, uint64_t key)
		{
			pl_cache_obj obj{};
			obj.key = key;
			obj.data = nullptr;
			obj.size = 0;
			pl_cache_set(cache, &obj);
		}

		static std::vector<uint8_t> SaveAll(pl_cache cache)
		{
			const size_t need = pl_cache_save(cache, nullptr, 0);
			std::vector<uint8_t> out(need);
			if (need > 0)
			{
				const size_t wrote = pl_cache_save(cache, out.data(), out.size());
				out.resize(wrote);
			}
			return out;
		}

	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(IsMarkerPayloadAndCountShaderObjectsExcludeMetadataMarkers)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(IsMarkerPayloadAndCountShaderObjectsExcludeMetadataMarkers)
		{
			Assert::IsFalse(VpWarmCacheMarker::IsMarkerPayload(nullptr, 64));
			const uint64_t magicOnly = VpWarmCacheMarker::kMagic;
			Assert::IsFalse(VpWarmCacheMarker::IsMarkerPayload(&magicOnly, sizeof(magicOnly)),
				L"buffers shorter than 32-byte header must not match VPVWARM1 marker");

			const uint8_t fakeShader[48] = { 1, 2, 3, 4, 5, 6, 7, 8 };
			Assert::IsFalse(VpWarmCacheMarker::IsMarkerPayload(fakeShader, sizeof(fakeShader)));

			LocalCache c;
			PutDummyObject(c.cache, 0x101ULL, 1u);
			PutDummyObject(c.cache, 0x102ULL, 2u);
			PutDummyObject(c.cache, 0x103ULL, 3u);
			Assert::AreEqual(3, pl_cache_objects(c.cache));
			Assert::AreEqual<size_t>(3u, VpWarmCacheMarker::CountShaderObjects(c.cache));

			const uint64_t mkey = VpWarmCacheMarker::MarkerKey("motion", "contract-A", "build-1");
			Assert::AreEqual<uint64_t>(mkey, VpWarmCacheMarker::WriteMarker(c.cache, "motion", "contract-A", "build-1"));
			Assert::AreEqual(4, pl_cache_objects(c.cache), L"raw pl_cache holds 3 shaders + 1 marker");
			Assert::AreEqual<size_t>(3u, static_cast<size_t>(VpWarmCacheMarker::CountShaderObjects(c.cache)),
				L"CountShaderObjects must exclude VPVWARM1 metadata markers");

			pl_cache_obj markerObj{};
			markerObj.key = mkey;
			Assert::IsTrue(pl_cache_get(c.cache, &markerObj));
			const bool isMarker = VpWarmCacheMarker::IsMarkerPayload(markerObj.data, markerObj.size);
			const bool exactSize = markerObj.size == (VpWarmCacheMarker::kHeaderBytes + 3u * sizeof(uint64_t));
			const uint32_t keyCount = (markerObj.data && markerObj.size >= VpWarmCacheMarker::kHeaderBytes)
				? VpWarmCacheMarker::detail::ReadU32(static_cast<const uint8_t*>(markerObj.data) + 12)
				: 0u;
			pl_cache_set(c.cache, &markerObj);
			Assert::IsTrue(isMarker);
			Assert::IsTrue(exactSize, L"marker payload must hold 32-byte header + 3 x uint64_t shader keys");
			Assert::AreEqual<uint32_t>(3u, keyCount, L"decoded VPVWARM1 header keyCount must equal 3");
			Assert::IsTrue(VpWarmCacheMarker::IsSatisfied(c.cache, "motion", "contract-A", "build-1"));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(LargeShaderKeyCountAboveFourThousandRoundTripsWithoutSilentDrop)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LargeShaderKeyCountAboveFourThousandRoundTripsWithoutSilentDrop)
		{
			LocalCache c;
			constexpr uint64_t kBaseKey = 0x500000ULL;
			constexpr size_t kShaderCount = 5000u;   // > 4096 old kMaxKeys silent-drop threshold
			for (size_t i = 0; i < kShaderCount; ++i)
				PutDummyObject(c.cache, kBaseKey + static_cast<uint64_t>(i), static_cast<uint32_t>(i));

			const uint64_t markerKey = VpWarmCacheMarker::WriteMarker(c.cache, "motion", "large-5000", "build-1");
			Assert::AreEqual(VpWarmCacheMarker::MarkerKey("motion", "large-5000", "build-1"), markerKey,
				L"WriteMarker must record > 4096 keys without silent drop");
			Assert::IsTrue(VpWarmCacheMarker::IsSatisfied(c.cache, "motion", "large-5000", "build-1"));
			Assert::AreEqual(static_cast<int>(kShaderCount), VpWarmCacheMarker::CountShaderObjects(c.cache));

			// Negative control: evicting key #4999 (above 4096) must invalidate IsSatisfied.
			EvictObject(c.cache, kBaseKey + 4999ULL);
			Assert::IsFalse(VpWarmCacheMarker::IsSatisfied(c.cache, "motion", "large-5000", "build-1"));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CollectShaderKeysFromBlobIsolatesDomainAndPreservesMarkerOnZeroNewShaders)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CollectShaderKeysFromBlobIsolatesDomainAndPreservesMarkerOnZeroNewShaders)
		{
			// Seed cache has two unrelated domain shaders + one shared shader + an existing rebase marker.
			LocalCache seed;
			PutDummyObject(seed.cache, 0xAA01ULL, 10u);
			PutDummyObject(seed.cache, 0xAA02ULL, 11u);
			PutDummyObject(seed.cache, 0xBB01ULL, 20u);
			Assert::AreEqual(VpWarmCacheMarker::MarkerKey("rebase", "rk", "build-1"),
				VpWarmCacheMarker::WriteMarker(seed.cache, "rebase", "rk", "build-1"));
			const std::vector<uint8_t> seedBlob = SaveAll(seed.cache);

			const std::vector<uint64_t> extracted = VpWarmCacheMarker::CollectShaderKeysFromBlob(seedBlob);
			Assert::AreEqual<size_t>(3u, extracted.size(), L"CollectShaderKeysFromBlob extracts only non-marker shader keys");

			// Clean private worker cache compiles ONLY motion's shader (0xBB01, already present in seedBlob).
			LocalCache priv;
			PutDummyObject(priv.cache, 0xBB01ULL, 20u);
			const uint64_t mkey = VpWarmCacheMarker::MarkerKey("motion", "mk", "build-1");
			const uint64_t motionMarker = VpWarmCacheMarker::WriteMarker(priv.cache, "motion", "mk", "build-1");
			Assert::AreEqual(mkey, motionMarker, L"motion marker records only motion's own 1 shader key");

			// Pass deliberately unsorted seedKeys to verify defensive sort AND non-empty marker-only delta blob.
			const std::vector<uint64_t> unsortedSeedKeys = { 0xBB01ULL, 0xAA02ULL, 0xAA01ULL };
			std::vector<uint8_t> deltaBlob;
			VpWarmCacheMarker::SaveDeltaBlob(priv.cache, unsortedSeedKeys, mkey, deltaBlob);
			Assert::IsFalse(deltaBlob.empty(), L"deltaBlob must never be 0 bytes when markerKey is written");
			Assert::AreEqual<size_t>(0u, VpWarmCacheMarker::CollectShaderKeysFromBlob(deltaBlob).size(),
				L"SaveDeltaBlob skips already-seeded 0xBB01 while preserving markerKey");

			// Adopt deltaBlob onto render cache loaded from seedBlob: evicting unrelated 0xAA01 leaves motion satisfied!
			LocalCache render;
			Assert::IsTrue(pl_cache_load(render.cache, seedBlob.data(), seedBlob.size()) > 0);
			Assert::IsTrue(pl_cache_load(render.cache, deltaBlob.data(), deltaBlob.size()) > 0);
			Assert::IsTrue(VpWarmCacheMarker::IsSatisfied(render.cache, "motion", "mk", "build-1"));

			EvictObject(render.cache, 0xAA01ULL);
			Assert::IsTrue(VpWarmCacheMarker::IsSatisfied(render.cache, "motion", "mk", "build-1"),
				L"evicting an unrelated domain shader from seedBlob must not invalidate motion's isolated marker");

			// Mandatory negative control: evicting motion's own 0xBB01 DOES invalidate motion's marker.
			EvictObject(render.cache, 0xBB01ULL);
			Assert::IsFalse(VpWarmCacheMarker::IsSatisfied(render.cache, "motion", "mk", "build-1"));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(PersistentKeyIncludesAdapterEnvTagAndPreservesNullDeviceCompatibility)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PersistentKeyIncludesAdapterEnvTagAndPreservesNullDeviceCompatibility)
		{
			VpMotionWarmup::Contract c;
			c.path = VpMotionWarmup::LumaPath::Yuv;
			c.planeFormats = { "r16", "rg16" };
			c.matchWidth = 1920;
			c.matchHeight = 1080;
			c.warp = true;
			c.targetFormat = "rgb10a2";
			c.revision = 1;

			// Backward compatibility: 1-arg and (nullptr, false) produce MakeKey(c) verbatim.
			const std::string baseKey = VpMotionWarmup::MakeKey(c);
			Assert::AreEqual(baseKey, VpMotionWarmup::PersistentKey(c));
			Assert::AreEqual(baseKey, VpMotionWarmup::PersistentKey(c, nullptr, false));

			// Toggling noCompute appends the environment tag and produces a distinct persistent key.
			const std::string noComputeKey = VpMotionWarmup::PersistentKey(c, nullptr, true);
			Assert::AreNotEqual(baseKey, noComputeKey);
			Assert::AreEqual(baseKey + VpWarmCacheMarker::FormatAdapterEnvTag(0, 0, 0, true), noComputeKey);

			// Adapter LUID (high & low), feature level, and noCompute all disambiguate markers.
			const std::string tagA = VpWarmCacheMarker::FormatAdapterEnvTag(0, 0x12345678u, 0xb100, false);
			const std::string tagB = VpWarmCacheMarker::FormatAdapterEnvTag(0, 0x87654321u, 0xb100, false);
			const std::string tagHigh = VpWarmCacheMarker::FormatAdapterEnvTag(1, 0x12345678u, 0xb100, false);
			const std::string tagFl = VpWarmCacheMarker::FormatAdapterEnvTag(0, 0x12345678u, 0xb000, false);
			const std::string tagNc = VpWarmCacheMarker::FormatAdapterEnvTag(0, 0x12345678u, 0xb100, true);
			Assert::AreNotEqual(tagA, tagB);
			Assert::AreNotEqual(tagA, tagHigh);
			Assert::AreNotEqual(tagA, tagFl);
			Assert::AreNotEqual(tagA, tagNc);

			LocalCache cache;
			PutDummyObject(cache.cache, 0x777ULL, 7u);
			Assert::AreEqual(VpWarmCacheMarker::MarkerKey("motion", baseKey + tagA, "b1"),
				VpWarmCacheMarker::WriteMarker(cache.cache, "motion", baseKey + tagA, "b1"));
			Assert::IsTrue(VpWarmCacheMarker::IsSatisfied(cache.cache, "motion", baseKey + tagA, "b1"));
			Assert::IsFalse(VpWarmCacheMarker::IsSatisfied(cache.cache, "motion", baseKey + tagB, "b1"));
			Assert::IsFalse(VpWarmCacheMarker::IsSatisfied(cache.cache, "motion", baseKey + tagFl, "b1"));
			Assert::IsFalse(VpWarmCacheMarker::IsSatisfied(cache.cache, "motion", baseKey + tagNc, "b1"));
		}
	};

	TEST_CLASS(MotionWarmupSnapshotAndIsolationWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(WorkerWarmupCoversSnapshotForWarpAndIsolatesSeedBlobKeys)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(WorkerWarmupCoversSnapshotForWarpAndIsolatesSeedBlobKeys)
		{
			using namespace MotionWarmupJobTestDetail;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			PlLogGuard logGuard(fixture, &log);
			pl_gpu gpu = fixture.Gpu();
			const int width = 256, height = 128;
			const DejudderFrame fa = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x, y); },
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame fb = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x - 12, y - 6); },
				[](int x, int y, int c) { return DejudderTexture((x - 6) * 2, y - 6, 7 + c); });
			DejudderGpuPlanes pa, pb;
			UploadDejudderFrame(gpu, fa, pa);
			UploadDejudderFrame(gpu, fb, pb);

			pl_tex_params tp{};
			tp.w = width;
			tp.h = height;
			tp.format = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			tp.renderable = true;
			tp.host_readable = true;
			TexGuard targetGuard{ gpu, pl_tex_create(gpu, &tp) };
			pl_tex targetTexture = targetGuard.t;
			Assert::IsNotNull(targetTexture);

			PathSetup setup = MakePath(VpMotionWarmup::LumaPath::Yuv, width, height, tp.format->name);
			setup.plan.matcher.globalPrior = true;
			setup.plan.matcher.objectStrength = 0.5f;   // exercises Camera() + SnapCamera() copy path too
			const pl_frame source = SourceFrame(pa.planes);
			const pl_frame target = TargetFrame(targetTexture);
			const pl_render_params params = RenderParams();

			// Negative control 1 (cold cache): SnapshotForWarp() after Estimate() compiles additional CopyPair/Copy shaders.
			{
				OwnedCache cold;
				AttachCache attach(gpu, cold.cache);
				Dejudder::MotionWarp coldWarp(fixture.Log(), gpu, setup.plan.matcher);
				Assert::IsTrue(coldWarp.Estimate(pa.planes, pa.planes));
				Assert::IsTrue(coldWarp.Estimate(pa.planes, pb.planes));
				pl_gpu_finish(gpu);
				const size_t afterEstimate = VpWarmCacheMarker::CountShaderObjects(cold.cache);
				Assert::IsTrue(coldWarp.SnapshotForWarp());
				(void)coldWarp.LookAheadTrust();
				pl_gpu_finish(gpu);
				const size_t afterSnapshot = VpWarmCacheMarker::CountShaderObjects(cold.cache);
				Assert::IsTrue(afterSnapshot > afterEstimate,
					L"negative control: SnapshotForWarp compiles CopyPair/Copy shaders when not pre-warmed");
			}

			// Seed shared cache with an unrelated foreign shader object before background Job::Compile.
			ShaderCompileCounter counter;
			OwnedCache shared;
			constexpr uint64_t kForeignShaderKey = 0xDEADBEEFCAFE0001ULL;
			const uint8_t foreignBytes[48] = { 9, 8, 7, 6, 5, 4, 3, 2 };
			{
				pl_cache_obj obj{};
				obj.key = kForeignShaderKey;
				obj.data = const_cast<uint8_t*>(foreignBytes);
				obj.size = sizeof(foreignBytes);
				pl_cache_set(shared.cache, &obj);
			}
			const size_t seedSize = pl_cache_save(shared.cache, nullptr, 0);
			std::vector<uint8_t> seedBlob(seedSize);
			seedBlob.resize(pl_cache_save(shared.cache, seedBlob.data(), seedBlob.size()));

			Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
			Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
			DXGI_ADAPTER_DESC desc{};
			Assert::IsTrue(SUCCEEDED(fixture.Device()->QueryInterface(IID_PPV_ARGS(dxgiDevice.GetAddressOf()))));
			Assert::IsTrue(SUCCEEDED(dxgiDevice->GetAdapter(adapter.GetAddressOf())));
			Assert::IsTrue(SUCCEEDED(adapter->GetDesc(&desc)));

			VpMotionWarmup::Job job(source, target, params, setup.contract, setup.plan);
			job.adapter = desc.AdapterLuid;
			job.featureLevel = fixture.Device()->GetFeatureLevel();
			job.noCompute = false;
			job.seedBlob = seedBlob;

			std::vector<uint8_t> deltaBlob;
			bool compiled = false;
			std::thread worker([&]() { compiled = job.Compile(deltaBlob); });
			worker.join();
			Assert::IsTrue(compiled, L"background Job::Compile with seedBlob must succeed");
			Assert::IsFalse(deltaBlob.empty());

			counter.AdoptWorkerCache(shared.cache, deltaBlob.data(), deltaBlob.size());
			const std::string pkeyComputeOn = VpMotionWarmup::PersistentKey(setup.contract, fixture.Device(), false);
			const std::string pkeyNoCompute = VpMotionWarmup::PersistentKey(setup.contract, fixture.Device(), true);
			Assert::IsTrue(VpWarmCacheMarker::IsSatisfied(shared.cache, "motion", pkeyComputeOn),
				L"adopted motion marker must satisfy matching adapter/FL/noCompute persistent key");
			Assert::IsFalse(VpWarmCacheMarker::IsSatisfied(shared.cache, "motion", pkeyNoCompute),
				L"negative control: noCompute mismatch must not satisfy persistent marker");

			// Evict the foreign seed key: motion marker MUST remain satisfied (P1-4 domain isolation).
			{
				pl_cache_obj del{};
				del.key = kForeignShaderKey;
				pl_cache_set(shared.cache, &del);
			}
			Assert::IsTrue(VpWarmCacheMarker::IsSatisfied(shared.cache, "motion", pkeyComputeOn),
				L"evicting an unrelated seedBlob shader must not invalidate the motion warm-cache marker");

			// Render-side Estimate + SnapshotForWarp + LookAheadTrust must incur ZERO render-thread shader compiles (P1-1).
			{
				AttachCache attach(gpu, shared.cache);
				const unsigned long long renderBefore = RenderCompiles(counter);
				const unsigned long long ambiguousBefore = AmbiguousCompiles(counter);
				Dejudder::MotionWarp warp(fixture.Log(), gpu, setup.plan.matcher);
				counter.FrameBegin(shared.cache);
				Assert::IsTrue(warp.Estimate(pa.planes, pa.planes));
				Assert::IsTrue(warp.Estimate(pa.planes, pb.planes));
				Assert::IsTrue(warp.SnapshotForWarp());
				(void)warp.LookAheadTrust();
				pl_gpu_finish(gpu);
				counter.FrameEnd(shared.cache, 20);
				Assert::AreEqual(renderBefore, RenderCompiles(counter),
					L"pre-warmed Estimate + SnapshotForWarp + LookAheadTrust must produce 0 render-thread compiles");
				Assert::AreEqual(ambiguousBefore, AmbiguousCompiles(counter));
			}

			AssertCleanLibplaceboLog(log, "WorkerWarmupCoversSnapshotForWarpAndIsolatesSeedBlobKeys");
		}

		// GAP-02 (Batch 3 GPU): Job::Compile on a background std::thread must suppress VramUsers and GpuAttribution
		// via SuppressThreadScope while ComputeOnce is enabled, leaving both unchanged vs unsuppressed Estimate control.
		BEGIN_TEST_METHOD_ATTRIBUTE(WorkerWarmupSuppressesVramUsersAndGpuAttributionOnBackgroundThread)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(WorkerWarmupSuppressesVramUsersAndGpuAttributionOnBackgroundThread)
		{
			using namespace MotionWarmupJobTestDetail;
			struct VramUsersResetGuard
			{
				VramUsersResetGuard() { VpSkeleton::VramUsers::Instance().ResetForTesting(); }
				~VramUsersResetGuard() { VpSkeleton::VramUsers::Instance().ResetForTesting(); }
			} vramResetGuard;
			struct ScopedComputeOnceEnable
			{
				int prev;
				ScopedComputeOnceEnable() : prev(ComputeOnce::detail::Flag<void>::value.load(std::memory_order_relaxed))
				{
					ComputeOnce::SetEnabled(true);
				}
				~ScopedComputeOnceEnable()
				{
					ComputeOnce::detail::Flag<void>::value.store(prev, std::memory_order_relaxed);
				}
			} computeOnceGuard;

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string log;
			PlLogGuard logGuard(fixture, &log);
			pl_gpu gpu = fixture.Gpu();
			const int width = 256, height = 128;
			const DejudderFrame fa = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x, y); },
				[](int x, int y, int c) { return DejudderTexture(x * 2, y, 7 + c); });
			const DejudderFrame fb = MakeDejudderFrame(width, height,
				[](int x, int y) { return DejudderTexture(x - 12, y - 6); },
				[](int x, int y, int c) { return DejudderTexture((x - 6) * 2, y - 6, 7 + c); });
			DejudderGpuPlanes pa, pb;
			UploadDejudderFrame(gpu, fa, pa);
			UploadDejudderFrame(gpu, fb, pb);

			pl_tex_params tp{};
			tp.w = width;
			tp.h = height;
			tp.format = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			tp.renderable = true;
			tp.host_readable = true;
			TexGuard targetGuard{ gpu, pl_tex_create(gpu, &tp) };
			Assert::IsNotNull(targetGuard.t);

			PathSetup setup = MakePath(VpMotionWarmup::LumaPath::Yuv, width, height, tp.format->name);
			setup.contract.interpolator = true;
			const pl_frame source = SourceFrame(pa.planes);
			const pl_frame target = TargetFrame(targetGuard.t);
			const pl_render_params params = RenderParams();

			Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
			Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
			DXGI_ADAPTER_DESC desc{};
			Assert::IsTrue(SUCCEEDED(fixture.Device()->QueryInterface(IID_PPV_ARGS(dxgiDevice.GetAddressOf()))));
			Assert::IsTrue(SUCCEEDED(dxgiDevice->GetAdapter(adapter.GetAddressOf())));
			Assert::IsTrue(SUCCEEDED(adapter->GetDesc(&desc)));

			VpMotionWarmup::Job job(source, target, params, setup.contract, setup.plan);
			job.adapter = desc.AdapterLuid;
			job.featureLevel = fixture.Device()->GetFeatureLevel();
			job.noCompute = false;

			const VpSkeleton::VramUsers::Snapshot vramBefore = VpSkeleton::VramUsers::Instance().Take();
			const uint64_t attrBefore = GpuAttribution::Global().Passes();
			std::vector<uint8_t> deltaBlob;
			bool compiled = false;
			{
				std::thread worker;
				struct JoinGuard { std::thread& t; ~JoinGuard() { if (t.joinable()) t.join(); } } joinGuard{ worker };
				worker = std::thread([&]() { compiled = job.Compile(deltaBlob); });
			}
			Assert::IsTrue(compiled && !deltaBlob.empty(), L"background Job::Compile must succeed");

			const VpSkeleton::VramUsers::Snapshot vramAfter = VpSkeleton::VramUsers::Instance().Take();
			const uint64_t attrAfter = GpuAttribution::Global().Passes();
			Assert::AreEqual(vramBefore.heldBytes, vramAfter.heldBytes,
				L"background Job::Compile must not perturb process-wide VramUsers heldBytes");
			Assert::AreEqual(vramBefore.users.size(), vramAfter.users.size(),
				L"background Job::Compile must not add VramUsers declarations");
			Assert::AreEqual(attrBefore, attrAfter,
				L"background Job::Compile must not charge passes to GpuAttribution::Global()");

			// Negative control: an unsuppressed MotionWarp::Estimate + FrameInterpolator::Run on the render thread increments BOTH VramUsers and GpuAttribution.
			{
				Dejudder::MotionWarp warp(fixture.Log(), gpu, setup.plan.matcher);
				Assert::IsTrue(warp.Estimate(pa.planes, pb.planes, 0, false));
				Interpolator::FrameInterpolator interp(fixture.Log(), gpu);
				interp.SetGrain(static_cast<InterpolationPolicy::Grain>(setup.contract.grain));
				Interpolator::Motion motion;
				motion.field = warp.Field();
				motion.frameTrust = warp.FrameTrust();
				motion.subField = warp.SubField();
				motion.occlusionB = warp.Occlusion(0);
				motion.softOcclusion = true;
				motion.minTrustedShare = warp.GetSettings().minTrustedShare;
				Dejudder::Planes out;
				Assert::IsTrue(interp.Run(pa.planes, pb.planes, motion, 0.5f, InterpolationPolicy::Fallback::Hold, out));
				const VpSkeleton::VramUsers::Snapshot vramLive = VpSkeleton::VramUsers::Instance().Take();
				const uint64_t attrLive = GpuAttribution::Global().Passes();
				Assert::IsTrue(vramLive.heldBytes > vramBefore.heldBytes,
					L"negative control: unsuppressed FrameInterpolator::Run declares interpolator VRAM in VramUsers");
				Assert::IsTrue(attrLive > attrBefore,
					L"negative control: unsuppressed MotionWarp::Estimate + FrameInterpolator::Run records passes in GpuAttribution::Global()");
			}
			AssertCleanLibplaceboLog(log, "WorkerWarmupSuppressesVramUsersAndGpuAttributionOnBackgroundThread");
		}
	};
}
