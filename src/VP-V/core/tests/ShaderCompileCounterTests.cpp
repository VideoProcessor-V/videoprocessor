// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// soak-shader (spec D:\codex\vp-handover\p3-audit\soak-shader-spec.md, section 4b product side and
// section 5 item 3): the render-thread shader-compile counter that replaces the soak's duration- and
// log-level-dependent text scan. Contract under test (VP-V/core/ShaderCompileCounter.h, header-only):
//
//   class ShaderCompileCounter
//     void FrameBegin(pl_cache cache);                                  // render thread, frame start
//     void FrameEnd(pl_cache cache, unsigned long long sourceSeq);      // render thread, frame end
//     void WorkerJobBegin(pl_cache cache);                              // preparation worker, any thread
//     void WorkerJobEnd(pl_cache cache);                                // preparation worker, any thread
//     Stats Snapshot() const;   // renderCompiles, ambiguousCompiles, objects, lastGrowthSeq, workerCompiles
//     void AdoptWorkerCache(pl_cache shared, const uint8_t* data, size_t size);   // spec 5d S2b, between windows
//
// Growth inside a frame window (new objects, or a changed signature without a negative object delta)
// is a render-thread compile. Growth in a window that overlaps a worker job goes to ambiguousCompiles.
// A negative object delta (pruning / removal) is never growth. Every positive case below also proves
// that the cache really grew (the test is not vacuous); every negative case proves the mechanism ran.
//
//  - ShaderCompileCounterCpuTests: synthetic pl_cache objects (pl_cache is CPU-only; the counter only
//    reads pl_cache_objects / pl_cache_signature), so eviction and removal are exact and deterministic.
//  - ShaderCompileCounterWarpTests (GpuWarp): real libplacebo compiles on a D3D11 device sharing the
//    cache, including a worker compile on a PRIVATE device on another thread.
//
// L2 Stage A (spec D:\codex\vp-handover\p3-audit\l2-warm-spec.md, "Stage A" and "Red" item 1-2): the counter
// names the pass that compiled. ASSUMED blue signatures (red proposal; the integrator reconciles names):
//
//   ShaderCompileCounter (VP-V/core/ShaderCompileCounter.h)
//     struct StageGrowth { std::string stage; bool renderPass = false; int objects = 0; int events = 0; };
//         renderPass: stage = the pass's pl_shader_info description; else a Mark() stage or kUnmarkedStage
//         objects: cache objects charged to it in the frame; events: reads (passes / marks) that saw growth
//     static constexpr const char* kUnmarkedStage = "unmarked";   // window growth after the last read (FrameEnd)
//     FrameResult::stages (std::vector<StageGrowth>), in the order of each stage's first growth
//     bool WindowOpen() const;                                     // between FrameBegin and FrameEnd
//     void NotePass(pl_cache cache, const struct pl_render_info* info);   // the chained info_callback; open window only
//     void Mark(pl_cache cache, const char* stage);               // VP-V pl_dispatch work outside pl_render_image
//     static std::string FormatCompileLine(int added, unsigned long long sourceSeq, const std::vector<StageGrowth>& stages);
//         "Shader compile while playing: +N objects at source seq S (stage: render_image pass '<d>' x k; <mark> +m; ...)"
//   VpShaderCompile::Stats: uint64_t renderCompilesAfterFirstFrame, ambiguousCompilesAfterFirstFrame
//     (growth judged after the counter's first closed frame window, gaps included); FormatStats / ParseStats
//     keys render_compiles_after_first_frame= and ambiguous_compiles_after_first_frame=
//   PassTimerHook::Hook (VP-V/core/vprenderer/PassTimerHook.h)
//     void AttachCompileCounter(ShaderCompileCounter* counter, pl_cache cache);
//     Install(params) chains on a sampled frame OR while the attached counter's window is open; Callback times
//     only sampled frames, calls counter->NotePass(cache, info) while the window is open, then the chained
//     callback with the same (priv, info).
//  - ShaderCompileAttributionCpuTests: synthetic pl_cache objects and synthetic pl_render_info passes.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/ShaderCompileCounter.h>
#include <VP-V/core/vprenderer/PassTimerHook.h>
#include <VP-V/tests/harness/VirtualHdmiSoakDetectors.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <libplacebo/cache.h>
#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders.h>
#include <libplacebo/shaders/custom.h>

#include <cstdint>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace ShaderCompileCounterTestDetail
	{
		// One synthetic cache object of `size` bytes (the cache copies it: free == nullptr).
		inline void Insert(pl_cache cache, uint64_t key, size_t size)
		{
			std::vector<unsigned char> bytes(size, static_cast<unsigned char>(key & 0xFF));
			pl_cache_obj obj{};
			obj.key = key;
			obj.data = bytes.data();
			obj.size = size;
			pl_cache_set(cache, &obj);
		}

		// Explicit removal: a zero-length object with the same key (pl_cache.h).
		inline void Remove(pl_cache cache, uint64_t key)
		{
			pl_cache_obj obj{};
			obj.key = key;
			pl_cache_set(cache, &obj);
		}

		// What a cache hit does inside libplacebo: take the object out, then put it back.
		inline bool Hit(pl_cache cache, uint64_t key)
		{
			pl_cache_obj obj{};
			obj.key = key;
			if (!pl_cache_get(cache, &obj))
				return false;
			pl_cache_set(cache, &obj);
			return true;
		}

		// pl_cache_save of a whole cache (the worker's published blob).
		inline std::vector<uint8_t> Save(pl_cache cache)
		{
			std::vector<uint8_t> blob(pl_cache_save(cache, nullptr, 0));
			const size_t written = pl_cache_save(cache, blob.data(), blob.size());
			blob.resize(written);
			return blob;
		}

		struct CacheOwner
		{
			pl_cache cache = nullptr;
			explicit CacheOwner(size_t maxTotal = 0)
			{
				pl_cache_params params{};
				params.max_total_size = maxTotal;
				cache = pl_cache_create(&params);
			}
			~CacheOwner() { pl_cache_destroy(&cache); }
		};
	}

	TEST_CLASS(ShaderCompileCounterCpuTests)
	{
	public:
		TEST_METHOD(FrameWithoutCompileChangesNothing)
		{
			using namespace ShaderCompileCounterTestDetail;
			CacheOwner owner;
			Insert(owner.cache, 0x1111, 32);
			ShaderCompileCounter counter;
			for (unsigned long long seq = 1; seq <= 5; ++seq)
			{
				counter.FrameBegin(owner.cache);
				counter.FrameEnd(owner.cache, seq);
			}
			const ShaderCompileCounter::Stats stats = counter.Snapshot();
			Assert::AreEqual(0ull, static_cast<unsigned long long>(stats.renderCompiles), L"no compile: renderCompiles stays 0");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(stats.ambiguousCompiles), L"no compile: ambiguous stays 0");
			Assert::AreEqual(1, static_cast<int>(stats.objects), L"objects mirrors pl_cache_objects");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(stats.lastGrowthSeq), L"no growth: no growth seq");
		}

		TEST_METHOD(NewObjectInsideFrameCountsAsRenderCompileAtThatSeq)
		{
			using namespace ShaderCompileCounterTestDetail;
			CacheOwner owner;
			ShaderCompileCounter counter;
			counter.FrameBegin(owner.cache);
			counter.FrameEnd(owner.cache, 7);
			const int before = pl_cache_objects(owner.cache);

			counter.FrameBegin(owner.cache);
			Insert(owner.cache, 0x2222, 48);
			counter.FrameEnd(owner.cache, 8);
			Assert::AreEqual(before + 1, pl_cache_objects(owner.cache), L"precondition: the cache really grew");

			const ShaderCompileCounter::Stats stats = counter.Snapshot();
			Assert::IsTrue(stats.renderCompiles >= 1, L"a new object inside a frame window is a render-thread compile");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(stats.ambiguousCompiles), L"no worker job: not ambiguous");
			Assert::AreEqual(8ull, static_cast<unsigned long long>(stats.lastGrowthSeq), L"growth seq is the frame's seq");
		}

		TEST_METHOD(CompilesInTwoFramesCountTwiceAndAreMonotonic)
		{
			using namespace ShaderCompileCounterTestDetail;
			CacheOwner owner;
			ShaderCompileCounter counter;
			counter.FrameBegin(owner.cache);
			Insert(owner.cache, 0x3001, 16);
			counter.FrameEnd(owner.cache, 1);
			const auto first = counter.Snapshot().renderCompiles;
			counter.FrameBegin(owner.cache);
			counter.FrameEnd(owner.cache, 2);
			Assert::IsTrue(counter.Snapshot().renderCompiles == first, L"a quiet frame adds nothing");
			counter.FrameBegin(owner.cache);
			Insert(owner.cache, 0x3002, 16);
			counter.FrameEnd(owner.cache, 3);
			const ShaderCompileCounter::Stats stats = counter.Snapshot();
			Assert::IsTrue(first >= 1, L"first compile frame counted");
			Assert::IsTrue(stats.renderCompiles > first, L"second compile frame counted on top (monotonic)");
			Assert::AreEqual(3ull, static_cast<unsigned long long>(stats.lastGrowthSeq), L"growth seq follows the latest growth");
		}

		TEST_METHOD(CacheHitTakeAndReinsertIsNotACompile)
		{
			using namespace ShaderCompileCounterTestDetail;
			CacheOwner owner;
			Insert(owner.cache, 0x4444, 64);
			Insert(owner.cache, 0x5555, 64);
			const uint64_t signature = pl_cache_signature(owner.cache);
			ShaderCompileCounter counter;
			counter.FrameBegin(owner.cache);
			const bool hit = Hit(owner.cache, 0x4444);
			counter.FrameEnd(owner.cache, 1);
			Assert::IsTrue(hit, L"precondition: the lookup really hit the cache");
			Assert::AreEqual(signature, pl_cache_signature(owner.cache), L"precondition: a hit restores the signature");
			const ShaderCompileCounter::Stats stats = counter.Snapshot();
			Assert::AreEqual(0ull, static_cast<unsigned long long>(stats.renderCompiles), L"a cache hit is not a compile");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(stats.ambiguousCompiles));
		}

		TEST_METHOD(RemovalOrPruningIsNeverGrowthAndDoesNotMaskALaterCompile)
		{
			using namespace ShaderCompileCounterTestDetail;
			CacheOwner owner;
			Insert(owner.cache, 0x6001, 32);
			Insert(owner.cache, 0x6002, 32);
			ShaderCompileCounter counter;

			// A frame that only loses an object (negative delta, changed signature): not growth.
			const uint64_t before = pl_cache_signature(owner.cache);
			counter.FrameBegin(owner.cache);
			Remove(owner.cache, 0x6001);
			counter.FrameEnd(owner.cache, 1);
			Assert::AreEqual(1, pl_cache_objects(owner.cache), L"precondition: the object was removed");
			Assert::AreNotEqual(before, pl_cache_signature(owner.cache), L"precondition: the signature changed");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(counter.Snapshot().renderCompiles),
				L"a negative object delta is never counted as a compile");

			// The next compile brings the count back to its old high-water mark: still a compile.
			counter.FrameBegin(owner.cache);
			Insert(owner.cache, 0x6003, 32);
			counter.FrameEnd(owner.cache, 2);
			Assert::AreEqual(2, pl_cache_objects(owner.cache), L"precondition: back to the earlier object count");
			Assert::IsTrue(counter.Snapshot().renderCompiles >= 1,
				L"growth is measured from the frame's start, not from an earlier high-water mark");
			Assert::AreEqual(2ull, static_cast<unsigned long long>(counter.Snapshot().lastGrowthSeq));
		}

		TEST_METHOD(CompileThatEvictsUnderTinyMaxTotalSizeStillCounts)
		{
			using namespace ShaderCompileCounterTestDetail;
			const size_t objectSize = 64;
			CacheOwner owner(objectSize);   // room for exactly one object
			Insert(owner.cache, 0x7001, objectSize);
			ShaderCompileCounter counter;
			counter.FrameBegin(owner.cache);
			Insert(owner.cache, 0x7002, objectSize);
			counter.FrameEnd(owner.cache, 4);
			Assert::AreEqual(1, pl_cache_objects(owner.cache), L"precondition: the insert evicted the older object");
			Assert::AreEqual(static_cast<uint64_t>(0x7002), pl_cache_signature(owner.cache), L"precondition: only the new key remains");
			const ShaderCompileCounter::Stats stats = counter.Snapshot();
			Assert::IsTrue(stats.renderCompiles >= 1, L"zero object delta with a new signature is a compile (eviction must not hide it)");
			Assert::AreEqual(4ull, static_cast<unsigned long long>(stats.lastGrowthSeq));

			// Pruning alone afterwards (count drops to zero): nothing more.
			const auto counted = stats.renderCompiles;
			counter.FrameBegin(owner.cache);
			Remove(owner.cache, 0x7002);
			counter.FrameEnd(owner.cache, 5);
			Assert::AreEqual(0, pl_cache_objects(owner.cache), L"precondition: the cache is empty");
			Assert::IsTrue(counter.Snapshot().renderCompiles == counted, L"pruning does not add compiles");
		}

		TEST_METHOD(WorkerJobInsideFrameWindowIsAmbiguousNotRender)
		{
			using namespace ShaderCompileCounterTestDetail;
			CacheOwner owner;
			ShaderCompileCounter counter;
			counter.FrameBegin(owner.cache);
			counter.WorkerJobBegin(owner.cache);
			Insert(owner.cache, 0x8001, 32);
			counter.WorkerJobEnd(owner.cache);
			counter.FrameEnd(owner.cache, 1);
			Assert::AreEqual(1, pl_cache_objects(owner.cache), L"precondition: the worker's compile landed");
			const ShaderCompileCounter::Stats stats = counter.Snapshot();
			Assert::AreEqual(0ull, static_cast<unsigned long long>(stats.renderCompiles),
				L"growth in a window that overlaps a worker job is not charged to the render thread");
			Assert::IsTrue(stats.ambiguousCompiles >= 1, L"it is recorded as ambiguous (fail-closed signal for the soak)");
		}

		TEST_METHOD(WorkerJobSpanningTheFrameIsAmbiguous)
		{
			using namespace ShaderCompileCounterTestDetail;
			CacheOwner owner;
			ShaderCompileCounter counter;
			counter.WorkerJobBegin(owner.cache);   // started before the frame
			counter.FrameBegin(owner.cache);
			Insert(owner.cache, 0x8101, 32);
			counter.FrameEnd(owner.cache, 1);
			counter.WorkerJobEnd(owner.cache);     // ended after it
			const ShaderCompileCounter::Stats stats = counter.Snapshot();
			Assert::AreEqual(0ull, static_cast<unsigned long long>(stats.renderCompiles));
			Assert::IsTrue(stats.ambiguousCompiles >= 1, L"a job open across the whole window overlaps it");

			// The job ended: the next compile on the render thread is charged to it again (no latch).
			counter.FrameBegin(owner.cache);
			Insert(owner.cache, 0x8102, 32);
			counter.FrameEnd(owner.cache, 2);
			Assert::IsTrue(counter.Snapshot().renderCompiles >= 1, L"after the worker job, render compiles count again");
		}

		// Spec 5d SHOULD (a tightening of the original "neither"): growth between windows while a shared-cache
		// worker job ran cannot be attributed, so it is ambiguous, never silently dropped.
		TEST_METHOD(WorkerJobBetweenFramesIsAmbiguousNotRender)
		{
			using namespace ShaderCompileCounterTestDetail;
			CacheOwner owner;
			ShaderCompileCounter counter;
			counter.FrameBegin(owner.cache);
			counter.FrameEnd(owner.cache, 1);
			counter.WorkerJobBegin(owner.cache);
			Insert(owner.cache, 0x8201, 32);
			Insert(owner.cache, 0x8202, 32);
			counter.WorkerJobEnd(owner.cache);
			counter.FrameBegin(owner.cache);
			counter.FrameEnd(owner.cache, 2);
			Assert::AreEqual(2, pl_cache_objects(owner.cache), L"precondition: the worker compiled between frames");
			const ShaderCompileCounter::Stats stats = counter.Snapshot();
			Assert::AreEqual(0ull, static_cast<unsigned long long>(stats.renderCompiles),
				L"a worker job overlapped the gap: its growth is not charged to the render thread");
			Assert::IsTrue(stats.ambiguousCompiles >= 1, L"growth between windows with a worker job in the gap is ambiguous");
			Assert::AreEqual(2, static_cast<int>(stats.objects));
		}

		// Spec 5d SHOULD: render-thread work between windows (idle keeper, a dequeued frame without AfterRender) is a
		// render compile when no worker job touched the gap.
		TEST_METHOD(GrowthBetweenFramesWithoutWorkerIsRender)
		{
			using namespace ShaderCompileCounterTestDetail;
			CacheOwner owner;
			ShaderCompileCounter counter;
			counter.FrameBegin(owner.cache);
			counter.FrameEnd(owner.cache, 1);
			Insert(owner.cache, 0x8301, 32);
			counter.FrameBegin(owner.cache);
			counter.FrameEnd(owner.cache, 2);
			Assert::AreEqual(1, pl_cache_objects(owner.cache), L"precondition: something compiled between the windows");
			const ShaderCompileCounter::Stats stats = counter.Snapshot();
			Assert::IsTrue(stats.renderCompiles >= 1, L"growth between windows without a worker is render-thread work");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(stats.ambiguousCompiles));

			// Negative control on the same counter: a quiet gap adds nothing.
			const auto counted = stats.renderCompiles;
			counter.FrameBegin(owner.cache);
			counter.FrameEnd(owner.cache, 3);
			Assert::IsTrue(counter.Snapshot().renderCompiles == counted, L"a quiet gap is not growth");
		}

		// Spec 5d SHOULD: a FrameBegin while a window is still open closes the old window first, so its growth is
		// counted, not lost to the new baseline.
		TEST_METHOD(FrameBeginOnAnOpenWindowClosesItFirst)
		{
			using namespace ShaderCompileCounterTestDetail;
			CacheOwner owner;
			ShaderCompileCounter counter;
			counter.FrameBegin(owner.cache);
			Insert(owner.cache, 0x8401, 32);
			counter.FrameBegin(owner.cache);   // the previous frame never reached FrameEnd
			counter.FrameEnd(owner.cache, 2);
			Assert::IsTrue(counter.Snapshot().renderCompiles >= 1, L"the unclosed window's compile is not lost");
		}

		// Spec 5d S2b: the worker compiles into a PRIVATE cache; the render thread adopts its saved blob between
		// windows. Adopted objects are worker compiles, never render or ambiguous.
		TEST_METHOD(AdoptedWorkerCacheCountsAsWorkerNeverRender)
		{
			using namespace ShaderCompileCounterTestDetail;
			CacheOwner shared;
			CacheOwner privateCache;
			Insert(privateCache.cache, 0x9001, 48);
			Insert(privateCache.cache, 0x9002, 48);
			const std::vector<uint8_t> blob = Save(privateCache.cache);
			ShaderCompileCounter counter;
			counter.FrameBegin(shared.cache);
			counter.FrameEnd(shared.cache, 1);

			counter.AdoptWorkerCache(shared.cache, blob.data(), blob.size());
			counter.FrameBegin(shared.cache);
			counter.FrameEnd(shared.cache, 2);
			Assert::AreEqual(2, pl_cache_objects(shared.cache), L"precondition: the blob's objects were loaded");
			const ShaderCompileCounter::Stats stats = counter.Snapshot();
			Assert::AreEqual(2ull, static_cast<unsigned long long>(stats.workerCompiles), L"adopted objects are worker compiles");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(stats.renderCompiles), L"adoption is never render");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(stats.ambiguousCompiles), L"adoption is never ambiguous");
		}

		TEST_METHOD(CompileAfterAdoptionInTheSameWindowIsStillRender)
		{
			using namespace ShaderCompileCounterTestDetail;
			CacheOwner shared;
			CacheOwner privateCache;
			Insert(privateCache.cache, 0x9101, 48);
			const std::vector<uint8_t> blob = Save(privateCache.cache);
			ShaderCompileCounter counter;
			counter.AdoptWorkerCache(shared.cache, blob.data(), blob.size());
			counter.FrameBegin(shared.cache);
			Insert(shared.cache, 0x9102, 48);   // a shader the worker did not warm
			counter.FrameEnd(shared.cache, 1);
			const ShaderCompileCounter::Stats stats = counter.Snapshot();
			Assert::AreEqual(1ull, static_cast<unsigned long long>(stats.workerCompiles));
			Assert::IsTrue(stats.renderCompiles >= 1, L"a compile after adoption is still a render compile (the counter stays the judge)");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(stats.ambiguousCompiles));
		}

		TEST_METHOD(ReadoptingPresentObjectsAddsNothing)
		{
			using namespace ShaderCompileCounterTestDetail;
			CacheOwner shared;
			CacheOwner privateCache;
			Insert(privateCache.cache, 0x9201, 48);
			Insert(privateCache.cache, 0x9202, 48);
			const std::vector<uint8_t> blob = Save(privateCache.cache);
			ShaderCompileCounter counter;
			counter.AdoptWorkerCache(shared.cache, blob.data(), blob.size());
			const ShaderCompileCounter::Stats first = counter.Snapshot();
			Assert::AreEqual(2ull, static_cast<unsigned long long>(first.workerCompiles));
			counter.AdoptWorkerCache(shared.cache, blob.data(), blob.size());
			counter.FrameBegin(shared.cache);
			counter.FrameEnd(shared.cache, 1);
			const ShaderCompileCounter::Stats again = counter.Snapshot();
			Assert::AreEqual(2, pl_cache_objects(shared.cache), L"precondition: nothing new to load");
			Assert::AreEqual(2ull, static_cast<unsigned long long>(again.workerCompiles), L"re-adopting present objects adds 0");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(again.renderCompiles));
			Assert::AreEqual(0ull, static_cast<unsigned long long>(again.ambiguousCompiles));
		}

		TEST_METHOD(NullCacheIsSafeAndCountsNothing)
		{
			ShaderCompileCounter counter;
			counter.FrameBegin(nullptr);
			counter.WorkerJobBegin(nullptr);
			counter.WorkerJobEnd(nullptr);
			counter.FrameEnd(nullptr, 1);
			const ShaderCompileCounter::Stats stats = counter.Snapshot();
			Assert::AreEqual(0ull, static_cast<unsigned long long>(stats.renderCompiles));
			Assert::AreEqual(0ull, static_cast<unsigned long long>(stats.ambiguousCompiles));
			Assert::AreEqual(0, static_cast<int>(stats.objects));
		}
	};

	namespace ShaderCompileCounterTestDetail
	{
		// A D3D11 libplacebo device (WARP unless a hardware GPU is selected) attached to `cache`.
		struct Device
		{
			pl_log log = nullptr;
			pl_d3d11 d3d11 = nullptr;
			pl_dispatch dispatch = nullptr;
			pl_tex target = nullptr;

			explicit Device(pl_cache cache)
			{
				pl_log_params lp{};
				lp.log_level = PL_LOG_WARN;
				log = pl_log_create(PL_API_VER, &lp);
				const pl_d3d11_params params = ExtendedRangeGpuProbe::TestDeviceParams(nullptr);
				d3d11 = pl_d3d11_create(log, &params);
				if (!d3d11)
					return;
				pl_gpu_set_cache(d3d11->gpu, cache);
				dispatch = pl_dispatch_create(log, d3d11->gpu);
				pl_tex_params tp{};
				tp.w = 16;
				tp.h = 16;
				tp.format = pl_find_named_fmt(d3d11->gpu, "rgba8");
				tp.renderable = true;
				tp.host_readable = true;
				target = pl_tex_create(d3d11->gpu, &tp);
			}
			~Device()
			{
				if (d3d11)
				{
					pl_tex_destroy(d3d11->gpu, &target);
					pl_dispatch_destroy(&dispatch);
					pl_gpu_set_cache(d3d11->gpu, nullptr);
					pl_d3d11_destroy(&d3d11);
				}
				pl_log_destroy(&log);
			}
			bool Ok() const { return d3d11 && dispatch && target; }

			// One fragment pass whose GLSL text carries `value`: a different value is a different shader.
			bool Run(float value)
			{
				const std::string body = "color = vec4(" + std::to_string(value) + ", 0.25, 0.5, 1.0);";
				pl_custom_shader custom{};
				custom.description = "soak-shader compile counter probe";
				custom.body = body.c_str();
				custom.output = PL_SHADER_SIG_COLOR;
				pl_shader sh = pl_dispatch_begin(dispatch);
				if (!pl_shader_custom(sh, &custom))
				{
					pl_dispatch_abort(dispatch, &sh);
					return false;
				}
				pl_dispatch_params dp{};
				dp.shader = &sh;
				dp.target = target;
				const bool ok = pl_dispatch_finish(dispatch, &dp);
				pl_gpu_finish(d3d11->gpu);
				return ok;
			}

			// The same shader through a NEW pl_dispatch (its pass cache is empty): reaches pl_cache.
			bool RunFresh(float value)
			{
				pl_dispatch previous = dispatch;
				dispatch = pl_dispatch_create(log, d3d11->gpu);
				const bool ok = dispatch && Run(value);
				pl_dispatch_destroy(&dispatch);
				dispatch = previous;
				return ok;
			}
		};
	}

	TEST_CLASS(ShaderCompileCounterWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(RealCompileCountsCacheHitDoesNotAndWorkerCompileIsAmbiguous)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RealCompileCountsCacheHitDoesNotAndWorkerCompileIsAmbiguous)
		{
			using namespace ShaderCompileCounterTestDetail;
			CacheOwner owner;
			Device render(owner.cache);
			Assert::IsTrue(render.Ok(), L"could not create the render-side D3D11 device");
			ShaderCompileCounter counter;

			// 1. A new shader compiled inside a render frame window.
			const int empty = pl_cache_objects(owner.cache);
			counter.FrameBegin(owner.cache);
			Assert::IsTrue(render.Run(0.125f));
			counter.FrameEnd(owner.cache, 1);
			Assert::IsTrue(pl_cache_objects(owner.cache) > empty, L"precondition: the compile reached the shared pl_cache");
			const ShaderCompileCounter::Stats first = counter.Snapshot();
			Assert::IsTrue(first.renderCompiles >= 1, L"a real compile on the render thread is counted whatever its duration");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(first.ambiguousCompiles));

			// 2. The same shader again: on the same dispatch and through a fresh dispatch (pl_cache hit).
			const int warm = pl_cache_objects(owner.cache);
			counter.FrameBegin(owner.cache);
			Assert::IsTrue(render.Run(0.125f));
			Assert::IsTrue(render.RunFresh(0.125f));
			counter.FrameEnd(owner.cache, 2);
			Assert::AreEqual(warm, pl_cache_objects(owner.cache), L"precondition: nothing new was translated");
			Assert::IsTrue(counter.Snapshot().renderCompiles == first.renderCompiles, L"cache hits add no compiles");

			// 3. A worker compile on a PRIVATE device on another thread, bracketed, overlapping the window.
			const int beforeWorker = pl_cache_objects(owner.cache);
			counter.FrameBegin(owner.cache);
			bool workerOk = false;
			std::thread worker([&]() {
				counter.WorkerJobBegin(owner.cache);   // the whole job, device creation included
				{
					Device privateDevice(owner.cache);
					workerOk = privateDevice.Ok() && privateDevice.Run(0.375f);
				}
				counter.WorkerJobEnd(owner.cache);
			});
			worker.join();
			counter.FrameEnd(owner.cache, 3);
			Assert::IsTrue(workerOk, L"the worker's private device compiled");
			Assert::IsTrue(pl_cache_objects(owner.cache) > beforeWorker, L"precondition: the worker's compile reached the cache");
			const ShaderCompileCounter::Stats overlapped = counter.Snapshot();
			Assert::IsTrue(overlapped.renderCompiles == first.renderCompiles, L"the worker's compile is not a render compile");
			Assert::IsTrue(overlapped.ambiguousCompiles >= 1, L"it overlapped the frame window: ambiguous");

			// 4. The render device then uses the worker-compiled shader: a cache hit, no render compile.
			const int afterWorker = pl_cache_objects(owner.cache);
			counter.FrameBegin(owner.cache);
			Assert::IsTrue(render.Run(0.375f));
			counter.FrameEnd(owner.cache, 4);
			Assert::AreEqual(afterWorker, pl_cache_objects(owner.cache), L"precondition: the render device hit the worker's entry");
			Assert::IsTrue(counter.Snapshot().renderCompiles == first.renderCompiles,
				L"a shader warmed by the worker costs the render thread no compile");

			// 5. Negative control on the same counter and device: an un-warmed shader still counts.
			counter.FrameBegin(owner.cache);
			Assert::IsTrue(render.Run(0.625f));
			counter.FrameEnd(owner.cache, 5);
			Assert::IsTrue(pl_cache_objects(owner.cache) > afterWorker, L"precondition: a new shader was translated");
			Assert::IsTrue(counter.Snapshot().renderCompiles > first.renderCompiles, L"without a warm-up the compile is counted");
			Assert::AreEqual(5ull, static_cast<unsigned long long>(counter.Snapshot().lastGrowthSeq));
		}
	};
}

// L2 Stage A: attribution of render-thread compiles to the pass (inside pl_render_image) or the marked VP-V stage
// (outside it) that grew the shared cache, and the counter's "after the first frame" figures for the Phase13 acceptance.
namespace VideoProcessorTest
{
	namespace ShaderCompileAttributionTestDetail
	{
		// One synthetic pl_render_image pass, as libplacebo hands it to the info_callback (self-referencing: no copies).
		struct FakePass
		{
			const char* steps[1];
			struct pl_shader_info_t shader;
			struct pl_dispatch_info dispatch;
			struct pl_render_info render;

			explicit FakePass(const char* description) : steps{ description }, shader{}, dispatch{}, render{}
			{
				shader.steps = steps;
				shader.num_steps = 1;
				shader.description = description;
				dispatch.shader = &shader;
				dispatch.last = 250000;   // ns: a completed measurement, so a timed frame has something to add
				render.pass = &dispatch;
				render.stage = PL_RENDER_STAGE_FRAME;
			}
			FakePass(const FakePass&) = delete;
			FakePass& operator=(const FakePass&) = delete;
		};

		// The callback the host had installed before VP-V's hook chained in front of it.
		struct Recorder
		{
			int calls = 0;
			void* priv = nullptr;
			const struct pl_render_info* info = nullptr;
			static void Record(void* priv, const struct pl_render_info* info)
			{
				Recorder* self = static_cast<Recorder*>(priv);
				++self->calls;
				self->priv = priv;
				self->info = info;
			}
		};

		// ComputeOnce times every refresh while it is on; these tests need the default sampling (1 in N).
		struct ComputeOnceOff
		{
			bool was = ComputeOnce::Enabled();
			ComputeOnceOff() { ComputeOnce::SetEnabled(false); }
			~ComputeOnceOff() { ComputeOnce::SetEnabled(was); }
		};

		inline const ShaderCompileCounter::StageGrowth* Find(const std::vector<ShaderCompileCounter::StageGrowth>& stages,
			const std::string& stage)
		{
			for (const ShaderCompileCounter::StageGrowth& s : stages)
				if (s.stage == stage)
					return &s;
			return nullptr;
		}

		inline int Sum(const std::vector<ShaderCompileCounter::StageGrowth>& stages)
		{
			int total = 0;
			for (const ShaderCompileCounter::StageGrowth& s : stages)
				total += s.objects;
			return total;
		}

		inline std::wstring Describe(const std::vector<ShaderCompileCounter::StageGrowth>& stages)
		{
			std::string text;
			for (const ShaderCompileCounter::StageGrowth& s : stages)
				text += s.stage + (s.renderPass ? "(pass)" : "(mark)") + " +" + std::to_string(s.objects) + " x" + std::to_string(s.events) + "; ";
			return std::wstring(text.begin(), text.end());
		}
	}

	TEST_CLASS(ShaderCompileAttributionCpuTests)
	{
	public:
		// Spec Stage A.1: the hook installs on EVERY frame while the counter's window is open (not only on timed frames),
		// and the callback it replaced still runs with its own priv and the same info, once per pass.
		TEST_METHOD(PassTimerHookChainsTheExistingCallbackOnEveryWindowFrame)
		{
			using namespace ShaderCompileCounterTestDetail;
			using namespace ShaderCompileAttributionTestDetail;
			ComputeOnceOff computeOnceOff;
			CacheOwner owner;
			ShaderCompileCounter counter;
			PassTimerHook::Hook hook;
			hook.AttachCompileCounter(&counter, owner.cache);
			Assert::IsTrue(hook.BeginFrame(), L"precondition: the first refresh is timed (1 in N)");
			Assert::IsFalse(hook.BeginFrame(), L"precondition: the second refresh is NOT timed");

			counter.FrameBegin(owner.cache);
			Assert::IsTrue(counter.WindowOpen(), L"precondition: the frame window is open");
			Recorder recorder;
			pl_render_params params{};
			params.info_callback = &Recorder::Record;
			params.info_priv = &recorder;
			hook.Install(params);
			Assert::IsTrue(params.info_callback == &PassTimerHook::Hook::Callback, L"an untimed frame with an open window chains the hook");
			Assert::IsTrue(params.info_priv == &hook);

			FakePass pass("VP-V test pass");
			Insert(owner.cache, 0xA001, 32);
			params.info_callback(params.info_priv, &pass.render);
			Assert::AreEqual(1, recorder.calls, L"the replaced callback ran exactly once for the pass");
			Assert::IsTrue(recorder.priv == &recorder, L"the replaced callback got its own priv back");
			Assert::IsTrue(recorder.info == &pass.render, L"the replaced callback got the same pl_render_info");
			Assert::IsTrue(hook.acc.Empty(), L"an untimed frame adds no pass timing (the sampling is unchanged)");

			const ShaderCompileCounter::FrameResult result = counter.FrameEnd(owner.cache, 2);
			Assert::AreEqual(1, result.added, L"precondition: one object was added inside the window");
			const ShaderCompileCounter::StageGrowth* owned = Find(result.stages, "VP-V test pass");
			Assert::IsTrue(owned != nullptr, (L"the growth is charged to the pass: " + Describe(result.stages)).c_str());
			Assert::IsTrue(owned->renderPass);
			Assert::AreEqual(1, owned->objects);

			// Negative control on the same hook: untimed refresh, window closed -> nothing is installed (no per-pass read).
			Assert::IsFalse(hook.BeginFrame(), L"precondition: the third refresh is not timed either");
			Assert::IsFalse(counter.WindowOpen(), L"precondition: the window is closed");
			Recorder untouched;
			pl_render_params closed{};
			closed.info_callback = &Recorder::Record;
			closed.info_priv = &untouched;
			hook.Install(closed);
			Assert::IsTrue(closed.info_callback == &Recorder::Record, L"no window, no timing: the params are left as they were");
			Assert::IsTrue(closed.info_priv == &untouched);
		}

		// The chain on a TIMED refresh with an open window: timing, attribution and the replaced callback all run.
		TEST_METHOD(TimedFrameStillTimesChargesAndChains)
		{
			using namespace ShaderCompileCounterTestDetail;
			using namespace ShaderCompileAttributionTestDetail;
			ComputeOnceOff computeOnceOff;
			CacheOwner owner;
			ShaderCompileCounter counter;
			PassTimerHook::Hook hook;
			hook.AttachCompileCounter(&counter, owner.cache);
			Assert::IsTrue(hook.BeginFrame(), L"precondition: a timed refresh");
			counter.FrameBegin(owner.cache);
			Recorder recorder;
			pl_render_params params{};
			params.info_callback = &Recorder::Record;
			params.info_priv = &recorder;
			hook.Install(params);
			FakePass pass("VP-V timed pass");
			Insert(owner.cache, 0xA101, 32);
			params.info_callback(params.info_priv, &pass.render);
			const ShaderCompileCounter::FrameResult result = counter.FrameEnd(owner.cache, 3);
			Assert::IsFalse(hook.acc.Empty(), L"a timed frame still records the pass time");
			Assert::AreEqual(1, recorder.calls, L"the replaced callback ran once");
			Assert::IsTrue(recorder.priv == &recorder && recorder.info == &pass.render, L"same priv, same info");
			Assert::IsTrue(Find(result.stages, "VP-V timed pass") != nullptr, (L"charged to the pass: " + Describe(result.stages)).c_str());
		}

		// Spec Red 1: growth between two passes belongs to the second; no growth, no owner.
		TEST_METHOD(GrowthBetweenPassesIsChargedToTheLaterPass)
		{
			using namespace ShaderCompileCounterTestDetail;
			using namespace ShaderCompileAttributionTestDetail;
			CacheOwner owner;
			ShaderCompileCounter counter;
			FakePass first("pass A: color decoding");
			FakePass second("pass B: frame mix");
			FakePass third("pass C: output");
			counter.FrameBegin(owner.cache);
			counter.NotePass(owner.cache, &first.render);
			Insert(owner.cache, 0xA201, 32);
			counter.NotePass(owner.cache, &second.render);
			counter.NotePass(owner.cache, &third.render);
			const ShaderCompileCounter::FrameResult grown = counter.FrameEnd(owner.cache, 10);
			Assert::IsTrue(grown.grew, L"precondition: the frame grew");
			Assert::AreEqual(static_cast<size_t>(1), grown.stages.size(), (L"exactly one owner: " + Describe(grown.stages)).c_str());
			Assert::AreEqual(std::string("pass B: frame mix"), grown.stages[0].stage, L"the pass after the growth owns it");
			Assert::IsTrue(grown.stages[0].renderPass);
			Assert::AreEqual(1, grown.stages[0].objects);
			Assert::AreEqual(1, grown.stages[0].events);

			// Negative control, same counter and passes: no growth -> no owner at all.
			counter.FrameBegin(owner.cache);
			counter.NotePass(owner.cache, &first.render);
			counter.NotePass(owner.cache, &second.render);
			counter.NotePass(owner.cache, &third.render);
			const ShaderCompileCounter::FrameResult quiet = counter.FrameEnd(owner.cache, 11);
			Assert::IsFalse(quiet.grew);
			Assert::IsTrue(quiet.stages.empty(), (L"a quiet frame names no owner: " + Describe(quiet.stages)).c_str());
		}

		// Spec Red 1: eviction (a negative delta) is never growth; the next growth is measured from after the eviction.
		TEST_METHOD(EvictionBetweenPassesIsNeverGrowth)
		{
			using namespace ShaderCompileCounterTestDetail;
			using namespace ShaderCompileAttributionTestDetail;
			CacheOwner owner;
			Insert(owner.cache, 0xA301, 32);
			Insert(owner.cache, 0xA302, 32);
			ShaderCompileCounter counter;
			FakePass evicting("pass E: after a removal");
			FakePass growing("pass G: after an insert");
			counter.FrameBegin(owner.cache);
			Remove(owner.cache, 0xA301);
			counter.NotePass(owner.cache, &evicting.render);
			Assert::AreEqual(1, pl_cache_objects(owner.cache), L"precondition: an object was removed");
			Insert(owner.cache, 0xA303, 32);
			counter.NotePass(owner.cache, &growing.render);
			const ShaderCompileCounter::FrameResult result = counter.FrameEnd(owner.cache, 20);
			Assert::IsTrue(Find(result.stages, "pass E: after a removal") == nullptr,
				(L"a removal is never charged as growth: " + Describe(result.stages)).c_str());
			const ShaderCompileCounter::StageGrowth* g = Find(result.stages, "pass G: after an insert");
			Assert::IsTrue(g != nullptr, (L"the insert after the removal is still growth: " + Describe(result.stages)).c_str());
			Assert::AreEqual(1, g->objects, L"measured from the read after the removal, not from the frame's high-water mark");
		}

		// The counter's own rule: an insert that evicts (same count, new signature) is growth; so it is for the pass.
		TEST_METHOD(InsertThatEvictsUnderATinyCacheIsGrowthForThePass)
		{
			using namespace ShaderCompileCounterTestDetail;
			using namespace ShaderCompileAttributionTestDetail;
			const size_t objectSize = 64;
			CacheOwner owner(objectSize);   // room for exactly one object
			Insert(owner.cache, 0xA401, objectSize);
			ShaderCompileCounter counter;
			FakePass pass("pass T: tiny cache");
			counter.FrameBegin(owner.cache);
			Insert(owner.cache, 0xA402, objectSize);
			counter.NotePass(owner.cache, &pass.render);
			const ShaderCompileCounter::FrameResult result = counter.FrameEnd(owner.cache, 30);
			Assert::AreEqual(1, pl_cache_objects(owner.cache), L"precondition: the insert evicted the older object");
			const ShaderCompileCounter::StageGrowth* owned = Find(result.stages, "pass T: tiny cache");
			Assert::IsTrue(owned != nullptr, (L"eviction must not hide the pass's compile: " + Describe(result.stages)).c_str());
			Assert::AreEqual(1, owned->objects);
		}

		// Spec Stage A.2 / Red 1: marks outside pl_render_image split their growth; a mark with no growth names nothing.
		TEST_METHOD(MarksSplitTheGrowthOutsideTheRender)
		{
			using namespace ShaderCompileCounterTestDetail;
			using namespace ShaderCompileAttributionTestDetail;
			CacheOwner owner;
			ShaderCompileCounter counter;
			FakePass pass("pass R: render");
			counter.FrameBegin(owner.cache);
			Insert(owner.cache, 0xA501, 32);
			counter.Mark(owner.cache, "entrance");
			Insert(owner.cache, 0xA502, 32);
			Insert(owner.cache, 0xA503, 32);
			counter.Mark(owner.cache, "analysis_lane");
			counter.Mark(owner.cache, "pre_render");
			Insert(owner.cache, 0xA504, 32);
			counter.NotePass(owner.cache, &pass.render);
			Insert(owner.cache, 0xA505, 32);
			counter.Mark(owner.cache, "post_render");
			const ShaderCompileCounter::FrameResult result = counter.FrameEnd(owner.cache, 40);
			const std::wstring seen = Describe(result.stages);
			Assert::AreEqual(5, result.added, L"precondition: five objects inside the window");
			Assert::AreEqual(static_cast<size_t>(4), result.stages.size(), (L"four owners: " + seen).c_str());
			Assert::AreEqual(std::string("entrance"), result.stages[0].stage, (L"first growth first: " + seen).c_str());
			Assert::AreEqual(1, result.stages[0].objects);
			Assert::IsFalse(result.stages[0].renderPass);
			Assert::AreEqual(std::string("analysis_lane"), result.stages[1].stage, seen.c_str());
			Assert::AreEqual(2, result.stages[1].objects);
			Assert::AreEqual(std::string("pass R: render"), result.stages[2].stage, seen.c_str());
			Assert::IsTrue(result.stages[2].renderPass);
			Assert::AreEqual(1, result.stages[2].objects);
			Assert::AreEqual(std::string("post_render"), result.stages[3].stage, seen.c_str());
			Assert::AreEqual(1, result.stages[3].objects);
			Assert::IsTrue(Find(result.stages, "pre_render") == nullptr, (L"a mark with no growth names nothing: " + seen).c_str());
			Assert::AreEqual(result.added, Sum(result.stages), (L"insert-only frame: every object has exactly one owner: " + seen).c_str());
		}

		// Nothing is hidden: growth after the last pass or mark of the window is reported as unmarked, not dropped.
		TEST_METHOD(GrowthAfterTheLastReadIsUnmarkedNotLost)
		{
			using namespace ShaderCompileCounterTestDetail;
			using namespace ShaderCompileAttributionTestDetail;
			CacheOwner owner;
			ShaderCompileCounter counter;
			FakePass pass("pass U: last pass");
			counter.FrameBegin(owner.cache);
			Insert(owner.cache, 0xA601, 32);
			counter.NotePass(owner.cache, &pass.render);
			Insert(owner.cache, 0xA602, 32);
			Insert(owner.cache, 0xA603, 32);
			const ShaderCompileCounter::FrameResult result = counter.FrameEnd(owner.cache, 50);
			const ShaderCompileCounter::StageGrowth* rest = Find(result.stages, ShaderCompileCounter::kUnmarkedStage);
			Assert::IsTrue(rest != nullptr, (L"growth after the last read is reported: " + Describe(result.stages)).c_str());
			Assert::AreEqual(2, rest->objects);
			Assert::IsFalse(rest->renderPass);
			Assert::AreEqual(result.added, Sum(result.stages), L"every object of the window is owned");

			// Negative control: the last read closes the growth -> no unmarked entry.
			counter.FrameBegin(owner.cache);
			Insert(owner.cache, 0xA604, 32);
			counter.NotePass(owner.cache, &pass.render);
			const ShaderCompileCounter::FrameResult closed = counter.FrameEnd(owner.cache, 51);
			Assert::IsTrue(Find(closed.stages, ShaderCompileCounter::kUnmarkedStage) == nullptr,
				(L"no residual, no unmarked owner: " + Describe(closed.stages)).c_str());
		}

		// A pass reported while no window is open charges nothing and does not take growth from a later window.
		TEST_METHOD(PassOutsideTheWindowChargesNothing)
		{
			using namespace ShaderCompileCounterTestDetail;
			using namespace ShaderCompileAttributionTestDetail;
			CacheOwner owner;
			ShaderCompileCounter counter;
			FakePass outside("pass O: outside");
			FakePass inside("pass I: inside");
			Insert(owner.cache, 0xA701, 32);
			counter.NotePass(owner.cache, &outside.render);   // before the first window
			counter.FrameBegin(owner.cache);
			Insert(owner.cache, 0xA702, 32);
			counter.NotePass(owner.cache, &inside.render);
			const ShaderCompileCounter::FrameResult first = counter.FrameEnd(owner.cache, 60);
			Assert::IsTrue(Find(first.stages, "pass O: outside") == nullptr, (L"no window, no owner: " + Describe(first.stages)).c_str());
			const ShaderCompileCounter::StageGrowth* in = Find(first.stages, "pass I: inside");
			Assert::IsTrue(in != nullptr, (L"the window's own growth is charged: " + Describe(first.stages)).c_str());
			Assert::AreEqual(1, in->objects, L"the growth before the window is not charged to the pass inside it");

			// After the window closed: a pass between windows names nothing; the gap is still counted (render, no worker).
			const uint64_t before = counter.Snapshot().renderCompiles;
			Insert(owner.cache, 0xA703, 32);
			counter.NotePass(owner.cache, &outside.render);
			counter.FrameBegin(owner.cache);
			const ShaderCompileCounter::FrameResult next = counter.FrameEnd(owner.cache, 61);
			Assert::IsTrue(Find(next.stages, "pass O: outside") == nullptr, (L"between windows, no owner: " + Describe(next.stages)).c_str());
			Assert::IsTrue(counter.Snapshot().renderCompiles > before, L"the gap growth is still a render compile (nothing hidden)");
		}

		// The same description compiling twice in one frame is tallied (x k), in the order of first growth.
		TEST_METHOD(SamePassDescriptionIsTalliedInOrderOfFirstGrowth)
		{
			using namespace ShaderCompileCounterTestDetail;
			using namespace ShaderCompileAttributionTestDetail;
			CacheOwner owner;
			ShaderCompileCounter counter;
			FakePass mixFirst("frame mix");
			FakePass output("output");
			FakePass mixAgain("frame mix");   // a second pass object with the same description (another variant)
			counter.FrameBegin(owner.cache);
			Insert(owner.cache, 0xA801, 32);
			counter.NotePass(owner.cache, &mixFirst.render);
			Insert(owner.cache, 0xA802, 32);
			counter.NotePass(owner.cache, &output.render);
			Insert(owner.cache, 0xA803, 32);
			Insert(owner.cache, 0xA804, 32);
			counter.NotePass(owner.cache, &mixAgain.render);
			const ShaderCompileCounter::FrameResult result = counter.FrameEnd(owner.cache, 70);
			const std::wstring seen = Describe(result.stages);
			Assert::AreEqual(static_cast<size_t>(2), result.stages.size(), (L"one entry per description: " + seen).c_str());
			Assert::AreEqual(std::string("frame mix"), result.stages[0].stage, seen.c_str());
			Assert::AreEqual(3, result.stages[0].objects, seen.c_str());
			Assert::AreEqual(2, result.stages[0].events, L"two passes of that description grew the cache");
			Assert::AreEqual(std::string("output"), result.stages[1].stage, seen.c_str());
			Assert::AreEqual(1, result.stages[1].events);
		}

		// Spec Red 2: the AfterRender line format, names included (pure function).
		TEST_METHOD(CompileLineNamesEveryOwner)
		{
			std::vector<ShaderCompileCounter::StageGrowth> stages(3);
			stages[0].stage = "color decoding, frame mix x2";
			stages[0].renderPass = true;
			stages[0].objects = 3;
			stages[0].events = 2;
			stages[1].stage = "entrance";
			stages[1].objects = 1;
			stages[1].events = 1;
			stages[2].stage = ShaderCompileCounter::kUnmarkedStage;
			stages[2].objects = 1;
			stages[2].events = 1;
			const std::string line = ShaderCompileCounter::FormatCompileLine(5, 463, stages);
			Assert::AreEqual(std::string("Shader compile while playing: +5 objects at source seq 463 "
				"(stage: render_image pass 'color decoding, frame mix x2' x 2; entrance +1; unmarked +1)"), line);
			Assert::IsTrue(line.find("unknown") == std::string::npos, L"named owners replace the old (stage: unknown)");

			// Negative control: a different owner list gives a different line (the names are not decorative).
			stages[1].stage = "analysis_lane";
			const std::string other = ShaderCompileCounter::FormatCompileLine(5, 463, stages);
			Assert::IsTrue(other != line);
			Assert::IsTrue(other.find("analysis_lane +1") != std::string::npos);
			Assert::IsTrue(other.find("entrance") == std::string::npos);
		}

		// The line from a real frame result: what AfterRender logs is built from the counter's own attribution.
		TEST_METHOD(CompileLineFromACountedFrame)
		{
			using namespace ShaderCompileCounterTestDetail;
			using namespace ShaderCompileAttributionTestDetail;
			CacheOwner owner;
			ShaderCompileCounter counter;
			FakePass pass("dv trims");
			counter.FrameBegin(owner.cache);
			Insert(owner.cache, 0xA901, 32);
			Insert(owner.cache, 0xA902, 32);
			counter.Mark(owner.cache, "entrance");
			Insert(owner.cache, 0xA903, 32);
			counter.NotePass(owner.cache, &pass.render);
			const ShaderCompileCounter::FrameResult result = counter.FrameEnd(owner.cache, 547);
			const std::string line = ShaderCompileCounter::FormatCompileLine(result.added, 547, result.stages);
			const std::wstring wide(line.begin(), line.end());
			Assert::IsTrue(line.find("+3 objects at source seq 547") != std::string::npos, wide.c_str());
			Assert::IsTrue(line.find("entrance +2") != std::string::npos, wide.c_str());
			Assert::IsTrue(line.find("render_image pass 'dv trims' x 1") != std::string::npos, wide.c_str());
			Assert::IsTrue(line.find(ShaderCompileCounter::kUnmarkedStage) == std::string::npos, (L"nothing unmarked: " + wide).c_str());
		}

		// Phase13 acceptance support: render compiles after the counter's first frame window (first frame excluded).
		TEST_METHOD(FirstFrameIsExcludedFromCompilesAfterFirstFrame)
		{
			using namespace ShaderCompileCounterTestDetail;
			CacheOwner owner;
			ShaderCompileCounter counter;
			counter.FrameBegin(owner.cache);
			Insert(owner.cache, 0xAA01, 32);   // the first frame's cold compile (Bill's main pipeline)
			counter.FrameEnd(owner.cache, 1);
			ShaderCompileCounter::Stats stats = counter.Snapshot();
			Assert::AreEqual(1ull, static_cast<unsigned long long>(stats.renderCompiles), L"precondition: the first frame compiled");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(stats.renderCompilesAfterFirstFrame), L"the first frame is excluded");

			counter.FrameBegin(owner.cache);
			counter.FrameEnd(owner.cache, 2);
			Assert::AreEqual(0ull, static_cast<unsigned long long>(counter.Snapshot().renderCompilesAfterFirstFrame),
				L"negative control: a quiet second frame adds nothing");

			counter.FrameBegin(owner.cache);
			Insert(owner.cache, 0xAA02, 32);   // a later frame's compile (the frame-2 VP-V variant)
			counter.FrameEnd(owner.cache, 463);
			Assert::AreEqual(1ull, static_cast<unsigned long long>(counter.Snapshot().renderCompilesAfterFirstFrame),
				L"a compile in a later frame window is counted");

			Insert(owner.cache, 0xAA03, 32);   // render-thread work between windows (no worker): also after the first frame
			counter.FrameBegin(owner.cache);
			counter.FrameEnd(owner.cache, 547);
			stats = counter.Snapshot();
			Assert::AreEqual(2ull, static_cast<unsigned long long>(stats.renderCompilesAfterFirstFrame), L"gap growth counts too");
			Assert::AreEqual(3ull, static_cast<unsigned long long>(stats.renderCompiles), L"the total still includes the first frame");
		}

		// The false pass the figure must not allow: a warm first frame (cache hit) followed by a frame-2 compile.
		TEST_METHOD(WarmFirstFrameThenLaterCompileIsCountedAfterFirstFrame)
		{
			using namespace ShaderCompileCounterTestDetail;
			CacheOwner owner;
			Insert(owner.cache, 0xAB01, 32);   // persistent cache already holds the first frame's shaders
			ShaderCompileCounter counter;
			counter.FrameBegin(owner.cache);
			counter.FrameEnd(owner.cache, 1);
			counter.FrameBegin(owner.cache);
			Insert(owner.cache, 0xAB02, 32);
			counter.FrameEnd(owner.cache, 2);
			const ShaderCompileCounter::Stats stats = counter.Snapshot();
			Assert::AreEqual(1ull, static_cast<unsigned long long>(stats.renderCompiles), L"precondition: one compile, in frame 2");
			Assert::AreEqual(1ull, static_cast<unsigned long long>(stats.renderCompilesAfterFirstFrame),
				L"'after the first frame' is the first WINDOW, not the first growth");
		}

		TEST_METHOD(AmbiguousAndAdoptedGrowthAfterFirstFrameAreKeptApart)
		{
			using namespace ShaderCompileCounterTestDetail;
			CacheOwner shared;
			CacheOwner privateCache;
			Insert(privateCache.cache, 0xAC01, 48);
			const std::vector<uint8_t> blob = Save(privateCache.cache);
			ShaderCompileCounter counter;
			counter.FrameBegin(shared.cache);
			counter.FrameEnd(shared.cache, 1);

			counter.AdoptWorkerCache(shared.cache, blob.data(), blob.size());
			counter.FrameBegin(shared.cache);
			counter.FrameEnd(shared.cache, 2);
			ShaderCompileCounter::Stats stats = counter.Snapshot();
			Assert::AreEqual(1ull, static_cast<unsigned long long>(stats.workerCompiles), L"precondition: the blob was adopted");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(stats.renderCompilesAfterFirstFrame), L"adoption is never render");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(stats.ambiguousCompilesAfterFirstFrame), L"nor ambiguous");

			counter.FrameBegin(shared.cache);
			counter.WorkerJobBegin(shared.cache);
			Insert(shared.cache, 0xAC02, 48);
			counter.WorkerJobEnd(shared.cache);
			counter.FrameEnd(shared.cache, 3);
			stats = counter.Snapshot();
			Assert::AreEqual(1ull, static_cast<unsigned long long>(stats.ambiguousCompilesAfterFirstFrame),
				L"a shared-cache worker overlap after the first frame is ambiguous, and reported");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(stats.renderCompilesAfterFirstFrame));
		}

		TEST_METHOD(StatsTextCarriesCompilesAfterFirstFrame)
		{
			VpShaderCompile::Stats s;
			s.renderCompiles = 17;
			s.renderCompilesAfterFirstFrame = 15;
			s.ambiguousCompilesAfterFirstFrame = 2;
			const std::string text = VpShaderCompile::FormatStats(s);
			const std::wstring wide(text.begin(), text.end());
			Assert::IsTrue(text.find("render_compiles_after_first_frame=15\n") != std::string::npos, wide.c_str());
			Assert::IsTrue(text.find("ambiguous_compiles_after_first_frame=2\n") != std::string::npos, wide.c_str());
			VpShaderCompile::Stats parsed;
			Assert::IsTrue(VpShaderCompile::ParseStats(text, parsed));
			Assert::AreEqual(15ull, static_cast<unsigned long long>(parsed.renderCompilesAfterFirstFrame));
			Assert::AreEqual(2ull, static_cast<unsigned long long>(parsed.ambiguousCompilesAfterFirstFrame));
			Assert::AreEqual(17ull, static_cast<unsigned long long>(parsed.renderCompiles), L"the existing keys are unchanged");
		}

		TEST_METHOD(GapLineNamesEveryOwnerAndHandlesEmptyStages)
		{
			std::vector<ShaderCompileCounter::StageGrowth> stages(2);
			stages[0].stage = "dejudder_extra";
			stages[0].renderPass = false;
			stages[0].objects = 2;
			stages[0].events = 1;
			stages[1].stage = "idle_keeper";
			stages[1].renderPass = true;
			stages[1].objects = 1;
			stages[1].events = 3;
			const std::string line = ShaderCompileCounter::FormatGapLine(3, 88, stages);
			Assert::AreEqual(
				std::string("Shader compile between frames: +3 objects before source seq 88 "
					"(stage: dejudder_extra +2; render_image pass 'idle_keeper' x 3)"),
				line);

			const std::vector<ShaderCompileCounter::StageGrowth> empty;
			const std::string emptyLine = ShaderCompileCounter::FormatGapLine(1, 90, empty);
			Assert::AreEqual(
				std::string("Shader compile between frames: +1 objects before source seq 90 (stage: unknown)"),
				emptyLine);

			// Negative control: changing stage names produces a distinct gap line.
			stages[0].stage = "other_gap_owner";
			const std::string other = ShaderCompileCounter::FormatGapLine(3, 88, stages);
			Assert::IsTrue(other != line, L"negative control: FormatGapLine reflects changed stage names");
			Assert::IsTrue(other.find("other_gap_owner +2") != std::string::npos);
			Assert::IsTrue(other.find("dejudder_extra") == std::string::npos);
		}

		TEST_METHOD(CompileOwnerLinesFiltersBothPrefixesAndEnforcesMaxLines)
		{
			std::vector<ShaderCompileCounter::StageGrowth> s1(1);
			s1[0].stage = "entrance";
			s1[0].objects = 1;
			s1[0].events = 1;
			const std::string playing1 = ShaderCompileCounter::FormatCompileLine(1, 10, s1);
			const std::string gap1 = ShaderCompileCounter::FormatGapLine(2, 11, s1);
			const std::string playing2 = ShaderCompileCounter::FormatCompileLine(3, 12, s1);
			const std::string gap2 = ShaderCompileCounter::FormatGapLine(4, 13, s1);

			const std::vector<std::string> log = {
				"ordinary info line",
				playing1,
				"Shader compile after frame 1: unrelated prefix must not match",
				gap1,
				"another unrelated diagnostic",
				playing2,
				gap2
			};

			const std::string all = SoakCommon::CompileOwnerLines(log, 10);
			Assert::AreEqual("\n  " + playing1 + "\n  " + gap1 + "\n  " + playing2 + "\n  " + gap2, all);
			Assert::IsTrue(all.find("ordinary info line") == std::string::npos);
			Assert::IsTrue(all.find("Shader compile after frame 1:") == std::string::npos);

			const std::string capped = SoakCommon::CompileOwnerLines(log, 2);
			Assert::AreEqual("\n  " + playing1 + "\n  " + gap1, capped, L"maxLines=2 keeps only the first two matching lines");
			Assert::IsTrue(capped.find(playing2) == std::string::npos);
			Assert::IsTrue(capped.find(gap2) == std::string::npos);

			Assert::AreEqual(std::string(), SoakCommon::CompileOwnerLines(log, 0), L"maxLines=0 returns empty");

			// Negative control: a log containing no matching compile-owner prefixes returns empty.
			const std::vector<std::string> noMatches = {
				"startup ok",
				"Shader compile after frame 1: not a real prefix",
				""
			};
			Assert::AreEqual(std::string(), SoakCommon::CompileOwnerLines(noMatches, 10),
				L"negative control: non-matching log lines yield empty output");
		}
	};

	TEST_CLASS(ShaderCompileCounterWarmMarkerExcludeTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(AdoptWorkerCacheExcludesWarmMarkerObjectsFromWorkerCompiles)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AdoptWorkerCacheExcludesWarmMarkerObjectsFromWorkerCompiles)
		{
			using namespace ShaderCompileCounterTestDetail;
			CacheOwner worker;
			Insert(worker.cache, 0x9101ULL, 64);
			Insert(worker.cache, 0x9102ULL, 96);
			{
				// Synthetic VPVWARM1 marker object (>= 32 bytes, leading uint64_t == 0x5650565741524D31ULL).
				std::vector<uint8_t> marker(40, 0);
				const uint64_t magic = 0x5650565741524D31ULL;
				std::memcpy(marker.data(), &magic, sizeof(magic));
				pl_cache_obj obj{};
				obj.key = 0x91FFULL;
				obj.data = marker.data();
				obj.size = marker.size();
				pl_cache_set(worker.cache, &obj);
			}
			const std::vector<uint8_t> blob = Save(worker.cache);

			CacheOwner shared;
			ShaderCompileCounter counter;
			const int added = counter.AdoptWorkerCache(shared.cache, blob.data(), blob.size());
			Assert::AreEqual(2, added, L"VPVWARM1 metadata marker must not count as a compiled shader");
			const ShaderCompileCounter::Stats snap = counter.Snapshot();
			Assert::AreEqual(2ull, static_cast<unsigned long long>(snap.workerCompiles),
				L"workerCompiles must exclude VPVWARM1 marker object");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(snap.renderCompiles));
			Assert::AreEqual(3, static_cast<int>(snap.objects), L"shared pl_cache still holds all 3 objects");

			// Subsequent frame window must record 0 render or gap compiles.
			counter.FrameBegin(shared.cache);
			counter.FrameEnd(shared.cache, 1);
			Assert::AreEqual(0ull, static_cast<unsigned long long>(counter.Snapshot().renderCompiles));

			// Negative control: 3 regular non-marker objects >= 32 bytes all count as workerCompiles.
			CacheOwner plainWorker;
			Insert(plainWorker.cache, 0xA201ULL, 40);
			Insert(plainWorker.cache, 0xA202ULL, 40);
			Insert(plainWorker.cache, 0xA203ULL, 40);
			const std::vector<uint8_t> plainBlob = Save(plainWorker.cache);
			CacheOwner plainShared;
			ShaderCompileCounter plainCounter;
			Assert::AreEqual(3, plainCounter.AdoptWorkerCache(plainShared.cache, plainBlob.data(), plainBlob.size()));
			Assert::AreEqual(3ull, static_cast<unsigned long long>(plainCounter.Snapshot().workerCompiles));
		}
	};
}
