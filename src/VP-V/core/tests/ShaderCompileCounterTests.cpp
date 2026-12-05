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
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/ShaderCompileCounter.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <libplacebo/cache.h>
#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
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
