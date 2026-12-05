// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <libplacebo/cache.h>

#include <VP-V/modules/motion/estimation/ShaderCompileStats.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

// Render-thread shader-compile counter (fix soak-shader, spec 4b). libplacebo only logs a compile slower than
// one second at the renderer's log level, so a log scan is blind to shorter ones and its verdict depends on CPU
// speed. The renderer's pl_cache is content addressed and every compiled shader (SPIR-V / HLSL / DXBC) is
// inserted into it once, so a growth of its object count or a change of its signature between the start and the
// end of one rendered frame IS a compile on that thread, whatever its duration.
//
// Pure apart from Sample(): the counter takes plain readings, so it is unit-tested on a real pl_cache (WARP) or on
// numbers. Frame window = the render thread's Begin ... AfterRender seams. The preparation worker compiles into the
// same cache from another thread: it brackets each job with WorkerBracket, and a frame whose window overlaps a job
// is counted as ambiguous, never as a render-thread compile (the worker's own insertions are counted apart).
// Growth is read from positive deltas and the signature only; a negative delta (eviction) is never growth.
namespace VpShaderCompile
{
	struct Reading
	{
		int objects = 0;
		uint64_t signature = 0;
	};

	// The cache's current object count and signature; zero when there is no cache. Thread-safe (pl_cache is).
	inline Reading Sample(pl_cache cache)
	{
		Reading r;
		if (!cache)
			return r;
		r.objects = pl_cache_objects(cache);
		r.signature = pl_cache_signature(cache);
		return r;
	}

	// The worker's side: jobs are bracketed, the generation moves at every enter and leave.
	class WorkerBracket
	{
	public:
		struct State
		{
			uint64_t generation = 0;
			int active = 0;
		};
		State Now() const
		{
			State s;
			s.generation = generation_.load(std::memory_order_acquire);
			s.active = active_.load(std::memory_order_acquire);
			return s;
		}
		void Enter()
		{
			active_.fetch_add(1, std::memory_order_acq_rel);
			generation_.fetch_add(1, std::memory_order_acq_rel);
		}
		// `inserted`: objects the cache gained during the job (the worker samples before and after).
		void Leave(int inserted)
		{
			if (inserted > 0)
				workerObjects_.fetch_add(static_cast<uint64_t>(inserted), std::memory_order_relaxed);
			generation_.fetch_add(1, std::memory_order_acq_rel);
			active_.fetch_sub(1, std::memory_order_acq_rel);
		}
		uint64_t WorkerObjects() const { return workerObjects_.load(std::memory_order_relaxed); }

	private:
		std::atomic<uint64_t> generation_{ 0 };
		std::atomic<int> active_{ 0 };
		std::atomic<uint64_t> workerObjects_{ 0 };
	};

	// One RAII job bracket for the worker: counts its own insertions by sampling the cache before and after.
	class WorkerJobScope
	{
	public:
		WorkerJobScope(WorkerBracket& bracket, pl_cache cache) : bracket_(bracket), cache_(cache), before_(Sample(cache))
		{
			bracket_.Enter();
		}
		~WorkerJobScope() { bracket_.Leave((std::max)(0, Sample(cache_).objects - before_.objects)); }
		WorkerJobScope(const WorkerJobScope&) = delete;
		WorkerJobScope& operator=(const WorkerJobScope&) = delete;

	private:
		WorkerBracket& bracket_;
		pl_cache cache_;
		Reading before_;
	};

	// One writer (the render thread); the stats are read from any thread (relaxed atomics: a monotonic count needs no more).
	class RenderCounter
	{
	public:
		struct FrameResult
		{
			bool grew = false;       // the cache grew (or changed) inside this frame window
			bool ambiguous = false;  // ... and a worker job overlapped the window
			int added = 0;           // objects added (at least 1 when `grew`)
			bool logLine = false;    // a log line is due for this event (the first kMaxLogged, then a summary)
			bool summaryLine = false;
		};
		static constexpr int kMaxLogged = 20;

		// Frame start (render thread).
		void Begin(const Reading& cache, const WorkerBracket::State& worker)
		{
			begin_ = cache;
			beginWorker_ = worker;
			open_ = true;
		}

		// Frame end (render thread). `workerNow`: the bracket's state now; `workerObjects`: its running total.
		FrameResult End(const Reading& cache, const WorkerBracket::State& workerNow, uint64_t workerObjects, uint64_t sequence)
		{
			FrameResult result;
			objects_.store(cache.objects, std::memory_order_relaxed);
			workerCompiles_.store(workerObjects, std::memory_order_relaxed);
			if (!open_)
				return result;
			open_ = false;
			const int delta = cache.objects - begin_.objects;
			const bool signatureMoved = cache.signature != begin_.signature;
			// Growth: more objects, or the same count with another signature (an insertion that evicted one).
			// A lower count is an eviction only and never growth.
			if (delta < 0 || (delta == 0 && !signatureMoved))
				return result;
			result.grew = true;
			result.added = delta > 0 ? delta : 1;
			result.ambiguous = beginWorker_.active > 0 || workerNow.active > 0 || beginWorker_.generation != workerNow.generation;
			if (result.ambiguous)
			{
				ambiguous_.fetch_add(static_cast<uint64_t>(result.added), std::memory_order_relaxed);
				return result;
			}
			renderCompiles_.fetch_add(static_cast<uint64_t>(result.added), std::memory_order_relaxed);
			const uint64_t frames = frames_.fetch_add(1, std::memory_order_relaxed) + 1;
			lastGrowthSeq_.store(sequence, std::memory_order_relaxed);
			if (frames <= static_cast<uint64_t>(kMaxLogged))
				result.logLine = true;
			else if (frames == static_cast<uint64_t>(kMaxLogged) + 1)
				result.summaryLine = true;
			return result;
		}

		Stats Get() const
		{
			Stats s;
			s.renderCompiles = renderCompiles_.load(std::memory_order_relaxed);
			s.renderCompileFrames = frames_.load(std::memory_order_relaxed);
			s.ambiguousCompiles = ambiguous_.load(std::memory_order_relaxed);
			s.workerCompiles = workerCompiles_.load(std::memory_order_relaxed);
			s.objects = objects_.load(std::memory_order_relaxed);
			s.lastGrowthSeq = lastGrowthSeq_.load(std::memory_order_relaxed);
			return s;
		}

	private:
		std::atomic<uint64_t> renderCompiles_{ 0 }, frames_{ 0 }, ambiguous_{ 0 }, workerCompiles_{ 0 }, lastGrowthSeq_{ 0 };
		std::atomic<int> objects_{ 0 };
		Reading begin_;
		WorkerBracket::State beginWorker_;
		bool open_ = false;
	};
}
