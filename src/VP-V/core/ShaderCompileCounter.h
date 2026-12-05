// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <libplacebo/cache.h>

#include <VP-V/modules/motion/estimation/ShaderCompileStats.h>

#include <algorithm>
#include <atomic>
#include <cstdint>

// Render-thread shader-compile counter (fix soak-shader, spec 4b / 5b). libplacebo only logs a compile slower than one
// second at the renderer's log level, so a log scan is blind to shorter ones and its verdict depends on CPU speed. The
// renderer's pl_cache is content addressed and every compiled shader (SPIR-V / HLSL / DXBC) is inserted into it once, so a
// growth of its object count or a change of its signature between FrameBegin and FrameEnd IS a compile on that thread,
// whatever its duration.
//
// ONE counter per renderer. The render thread brackets each frame (FrameBegin at the dequeue, FrameEnd after the render
// call); the preparation worker brackets each job on the SAME instance (WorkerJobBegin / WorkerJobEnd, or WorkerJobScope).
// A frame whose window overlaps a worker job is ambiguous: its growth goes to ambiguousCompiles, never renderCompiles.
// Growth BETWEEN frames is counted nowhere. A negative delta (eviction) is never growth; the same count with a moved
// signature is (an insertion that evicted one). A null pl_cache is a no-op everywhere. One writer for the frame calls (the
// render thread); the worker calls come from one thread at a time; Snapshot() may be read from any thread.
class ShaderCompileCounter
{
public:
	using Stats = VpShaderCompile::Stats;
	static constexpr int kMaxLogged = 20;

	struct FrameResult
	{
		bool grew = false;       // the cache grew (or changed) inside this frame window
		bool ambiguous = false;  // ... and a worker job overlapped the window
		int added = 0;           // objects added (at least 1 when `grew`)
		bool logLine = false;    // a log line is due for this event (the first kMaxLogged)
		bool summaryLine = false;   // the one summary line after them
	};

	// Render thread, at the dequeue. A window still open (a frame dequeued without AfterRender) is closed first; growth since the
	// previous frame end (render-thread work between windows: the idle keeper, a frame without AfterRender) is counted as render,
	// or as ambiguous when a worker job overlapped the gap; then the window's baseline is taken.
	void FrameBegin(pl_cache cache)
	{
		if (!cache)
			return;
		if (open_)
			FrameEnd(cache, lastGrowthSeq_.load(std::memory_order_relaxed));
		CountGap(cache);
		begin_ = Read(cache);
		beginActive_ = active_.load(std::memory_order_acquire);
		beginGeneration_ = generation_.load(std::memory_order_acquire);
		open_ = true;
	}

	FrameResult FrameEnd(pl_cache cache, unsigned long long sourceSeq)
	{
		FrameResult result;
		if (!cache)
			return result;
		const Reading now = Read(cache);
		objects_.store(now.objects, std::memory_order_relaxed);
		if (open_)
		{
			open_ = false;
			result = Judge(begin_, now, beginActive_, beginGeneration_, sourceSeq);
		}
		lastEnd_ = now;
		lastEndActive_ = active_.load(std::memory_order_acquire);
		lastEndGeneration_ = generation_.load(std::memory_order_acquire);
		hasLast_ = true;
		return result;
	}

	// Render thread, BEFORE FrameBegin: a worker's private cache, serialized (pl_cache_save), is loaded into the shared cache. The
	// objects it adds are the worker's (workerCompiles), never render and never ambiguous: loading serialized objects is a copy,
	// not a compile. Growth that happened before the load is counted first, so nothing is hidden. Returns the objects added.
	int AdoptWorkerCache(pl_cache shared, const uint8_t* data, size_t size)
	{
		if (!shared || !data || size == 0)
			return 0;
		CountGap(shared);
		const int before = pl_cache_objects(shared);
		pl_cache_load(shared, data, size);
		const Reading after = Read(shared);
		const int added = after.objects - before;
		if (added > 0)
			workerCompiles_.fetch_add(static_cast<uint64_t>(added), std::memory_order_relaxed);
		objects_.store(after.objects, std::memory_order_relaxed);
		lastEnd_ = after;   // the adoption is not growth of the next gap
		lastEndActive_ = active_.load(std::memory_order_acquire);
		lastEndGeneration_ = generation_.load(std::memory_order_acquire);
		hasLast_ = true;
		return added > 0 ? added : 0;
	}

	void WorkerJobBegin(pl_cache cache)
	{
		if (!cache)
			return;
		jobBefore_.store(pl_cache_objects(cache), std::memory_order_relaxed);
		active_.fetch_add(1, std::memory_order_acq_rel);
		generation_.fetch_add(1, std::memory_order_acq_rel);
	}

	void WorkerJobEnd(pl_cache cache)
	{
		if (!cache)
			return;
		const int inserted = pl_cache_objects(cache) - jobBefore_.load(std::memory_order_relaxed);
		if (inserted > 0)
			workerCompiles_.fetch_add(static_cast<uint64_t>(inserted), std::memory_order_relaxed);
		generation_.fetch_add(1, std::memory_order_acq_rel);
		active_.fetch_sub(1, std::memory_order_acq_rel);
	}

	// RAII over WorkerJobBegin / WorkerJobEnd.
	class WorkerJobScope
	{
	public:
		WorkerJobScope(ShaderCompileCounter& counter, pl_cache cache) : counter_(counter), cache_(cache) { counter_.WorkerJobBegin(cache_); }
		~WorkerJobScope() { counter_.WorkerJobEnd(cache_); }
		WorkerJobScope(const WorkerJobScope&) = delete;
		WorkerJobScope& operator=(const WorkerJobScope&) = delete;

	private:
		ShaderCompileCounter& counter_;
		pl_cache cache_;
	};

	Stats Snapshot() const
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
	struct Reading
	{
		int objects = 0;
		uint64_t signature = 0;
	};
	static bool Grew(const Reading& from, const Reading& to, int& added)
	{
		const int delta = to.objects - from.objects;
		if (delta < 0 || (delta == 0 && to.signature == from.signature))
			return false;
		added = delta > 0 ? delta : 1;
		return true;
	}

	FrameResult Judge(const Reading& from, const Reading& to, int activeAtStart, uint64_t generationAtStart, unsigned long long seq)
	{
		FrameResult result;
		if (!Grew(from, to, result.added))
			return result;
		result.grew = true;
		result.ambiguous = activeAtStart > 0 || active_.load(std::memory_order_acquire) > 0 ||
			generationAtStart != generation_.load(std::memory_order_acquire);
		if (result.ambiguous)
		{
			ambiguous_.fetch_add(static_cast<uint64_t>(result.added), std::memory_order_relaxed);
			return result;
		}
		renderCompiles_.fetch_add(static_cast<uint64_t>(result.added), std::memory_order_relaxed);
		const uint64_t frames = frames_.fetch_add(1, std::memory_order_relaxed) + 1;
		lastGrowthSeq_.store(seq, std::memory_order_relaxed);
		result.logLine = frames <= static_cast<uint64_t>(kMaxLogged);
		result.summaryLine = frames == static_cast<uint64_t>(kMaxLogged) + 1;
		return result;
	}

	// Growth since the previous frame end, outside any window.
	void CountGap(pl_cache cache)
	{
		if (!hasLast_)
			return;
		Judge(lastEnd_, Read(cache), lastEndActive_, lastEndGeneration_, lastGrowthSeq_.load(std::memory_order_relaxed));
	}

	static Reading Read(pl_cache cache)
	{
		Reading r;
		r.objects = pl_cache_objects(cache);
		r.signature = pl_cache_signature(cache);
		return r;
	}

	std::atomic<uint64_t> renderCompiles_{ 0 }, frames_{ 0 }, ambiguous_{ 0 }, workerCompiles_{ 0 }, lastGrowthSeq_{ 0 };
	std::atomic<uint64_t> generation_{ 0 };
	std::atomic<int> active_{ 0 }, objects_{ 0 }, jobBefore_{ 0 };
	Reading begin_, lastEnd_;
	uint64_t lastEndGeneration_ = 0;
	int lastEndActive_ = 0;
	bool hasLast_ = false;
	uint64_t beginGeneration_ = 0;
	int beginActive_ = 0;
	bool open_ = false;
};
