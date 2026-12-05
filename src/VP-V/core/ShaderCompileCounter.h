// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <libplacebo/cache.h>

#include <VP-V/modules/motion/estimation/ShaderCompileStats.h>

#include <libplacebo/renderer.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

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
//
// Per-pass attribution (L2 stage A): the growth is also CHARGED to the work that caused it, so the log names the owner instead of
// "unknown". Two feeds, both render thread only, each charging "the growth since the previous read" to its own name:
//   NoteRenderPass(info)   the VP-owned chained info_callback inside pl_render_image (PassTimerHook::Hook::Callback), once per pass:
//                          owner "render_image pass '<pass->shader->description>'"
//   Mark(cache, name)      a coarse mark at an existing VP-V call site outside pl_render_image (the entrance stages, the host's
//                          entrance, the frame-hook collection): owner "<name>"
// What is left at the frame end is charged to "unmarked". Growth between two frames (the de-judder extras, the idle keeper) is
// charged the same way and reported by the FrameBegin result. Reading costs one pl_cache_objects + signature per pass and no GPU
// work; nothing here changes a pixel or touches a render parameter.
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
		std::string stage;       // the owners of the growth (FormatOwners); filled only when `grew`, "unknown" when none was charged
	};

	// One owner of cache growth: the same name aggregated over a window. `added` objects over `count` charges.
	struct Owner
	{
		std::string name;
		int added = 0;
		int count = 0;
	};
	static constexpr size_t kMaxOwners = 24;   // distinct names kept per window; the rest are summed into "(other owners)"

	// Render thread, at the dequeue. A window still open (a frame dequeued without AfterRender) is closed first; growth since the
	// previous frame end (render-thread work between windows: the idle keeper, a frame without AfterRender) is counted as render,
	// or as ambiguous when a worker job overlapped the gap; then the window's baseline is taken.
	// Returns the verdict on the gap growth since the previous frame end (owners included), so the host can log it; callers that
	// ignore it behave as before.
	FrameResult FrameBegin(pl_cache cache)
	{
		FrameResult gap;
		if (!cache)
			return gap;
		cache_ = cache;
		if (open_)
			FrameEnd(cache, lastGrowthSeq_.load(std::memory_order_relaxed));
		Attribute(Read(cache), kBetweenFrames, nullptr);
		gap = CountGap(cache);
		FinishOwners(gap);
		begin_ = Read(cache);
		mark_ = begin_;
		markValid_ = true;
		beginActive_ = active_.load(std::memory_order_acquire);
		beginGeneration_ = generation_.load(std::memory_order_acquire);
		open_ = true;
		return gap;
	}

	FrameResult FrameEnd(pl_cache cache, unsigned long long sourceSeq)
	{
		FrameResult result;
		if (!cache)
			return result;
		cache_ = cache;
		const Reading now = Read(cache);
		objects_.store(now.objects, std::memory_order_relaxed);
		Attribute(now, kUnmarked, nullptr);
		if (open_)
		{
			open_ = false;
			result = Judge(begin_, now, beginActive_, beginGeneration_, sourceSeq);
		}
		FinishOwners(result);
		mark_ = now;
		markValid_ = true;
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
		cache_ = shared;
		Attribute(Read(shared), kBetweenFrames, nullptr);
		const FrameResult gap = CountGap(shared);
		FrameResult unlogged = gap;
		FinishOwners(unlogged);   // the adoption window's own gap growth is counted, as before; its owners are dropped here
		const int before = pl_cache_objects(shared);
		pl_cache_load(shared, data, size);
		const Reading after = Read(shared);
		mark_ = after;   // the adopted objects are nobody's growth
		markValid_ = true;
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
		{
			std::lock_guard<std::mutex> lock(ownersMutex_);
			s.lastGrowthOwners = lastOwners_;
		}
		return s;
	}

	// ---- per-pass attribution (render thread) -------------------------------------------------------------------------------

	// True when the render thread has a cache to read: the chained info_callback is worth installing on every render call.
	bool Tracking() const { return cache_ != nullptr; }

	// One pass of pl_render_image was dispatched (its shader is compiled by now): the growth since the previous read is its.
	void NotePass(pl_cache cache, const char* description, const char* const* steps, int numSteps)
	{
		if (!cache)
			return;
		cache_ = cache;
		std::string label = description ? description : "";
		if (label.empty())
		{
			for (int i = 0; steps && i < numSteps; ++i)
				if (steps[i])
					label += (label.empty() ? "" : ", ") + std::string(steps[i]);
		}
		if (label.empty())
			label = "(no description)";
		const std::string quoted = "'" + label + "'";
		Attribute(Read(cache), "render_image pass", quoted.c_str());
	}

	// The callback form: PassTimerHook::Hook::Callback passes the libplacebo info; the cache is the one of the open window.
	void NoteRenderPass(const struct pl_render_info* info)
	{
		if (!info || !info->pass || !cache_)
			return;
		const pl_shader_info shader = info->pass->shader;
		NotePass(cache_, shader ? shader->description : nullptr, shader ? shader->steps : nullptr, shader ? shader->num_steps : 0);
	}

	// A coarse mark at the END of a VP-V stage: the growth since the previous read is charged to `name` (+ " " + `detail`).
	void Mark(pl_cache cache, const char* name, const char* detail = nullptr)
	{
		if (!cache || !name)
			return;
		cache_ = cache;
		Attribute(Read(cache), name, detail);
	}

	// "render_image pass 'X' +3 x2; entrance stage Y +1": each owner with the objects it added; "x k" when charged more than once.
	static std::string FormatOwners(const std::vector<Owner>& owners)
	{
		if (owners.empty())
			return "unknown";
		std::string text;
		for (const Owner& o : owners)
		{
			char tail[48];
			if (o.count > 1)
				std::snprintf(tail, sizeof(tail), " +%d x%d", o.added, o.count);
			else
				std::snprintf(tail, sizeof(tail), " +%d", o.added);
			text += (text.empty() ? "" : "; ") + o.name + tail;
		}
		return text;
	}

	// The log line of one counted event: the window's (between == false) or the gap before the frame (between == true).
	static std::string FormatEventLine(const FrameResult& r, unsigned long long sourceSeq, bool between)
	{
		const char* const format = between ? "Shader compile between frames: +%d objects before source seq %llu (stage: "
			: "Shader compile while playing: +%d objects at source seq %llu (stage: ";
		char head[160];
		std::snprintf(head, sizeof(head), format, r.added, sourceSeq);
		return std::string(head) + (r.stage.empty() ? "unknown" : r.stage) + ")";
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

	static constexpr const char* kUnmarked = "unmarked (after the last mark)";
	static constexpr const char* kBetweenFrames = "between frames (unmarked)";

	// Charges the growth since the previous read (mark_) to `a` [+ " " + `b`], then moves the read forward. A negative delta
	// (eviction) is never growth. The text is built only on growth.
	void Attribute(const Reading& now, const char* a, const char* b)
	{
		int added = 0;
		const bool grew = markValid_ && Grew(mark_, now, added);
		mark_ = now;
		markValid_ = true;
		if (!grew)
			return;
		const std::string name = b ? std::string(a) + " " + b : std::string(a);
		for (Owner& o : owners_)
			if (o.name == name)
			{
				o.added += added;
				++o.count;
				return;
			}
		if (owners_.size() >= kMaxOwners)
		{
			Owner& other = owners_.back();   // the last slot becomes the summary of everything further
			if (other.name != "(other owners)")
			{
				other.name = "(other owners)";
				other.count = 0;
			}
			other.added += added;
			++other.count;
			return;
		}
		Owner o;
		o.name = name;
		o.added = added;
		o.count = 1;
		owners_.push_back(o);
	}

	// Names the owners in a counted event and keeps the last counted event's list for the stats; clears the window's owners.
	void FinishOwners(FrameResult& result)
	{
		if (result.grew)
		{
			result.stage = FormatOwners(owners_);
			if (!result.ambiguous)
			{
				std::lock_guard<std::mutex> lock(ownersMutex_);
				lastOwners_ = result.stage;
			}
		}
		owners_.clear();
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
	FrameResult CountGap(pl_cache cache)
	{
		if (!hasLast_)
			return FrameResult();
		return Judge(lastEnd_, Read(cache), lastEndActive_, lastEndGeneration_, lastGrowthSeq_.load(std::memory_order_relaxed));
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
	Reading begin_, lastEnd_, mark_;
	pl_cache cache_ = nullptr;     // the render thread's cache (set by the frame calls and the marks)
	bool markValid_ = false;
	std::vector<Owner> owners_;    // the growth charged since the last FinishOwners, in first-charged order
	mutable std::mutex ownersMutex_;
	std::string lastOwners_;       // the owners of the last counted event (Snapshot)
	uint64_t lastEndGeneration_ = 0;
	int lastEndActive_ = 0;
	bool hasLast_ = false;
	uint64_t beginGeneration_ = 0;
	int beginActive_ = 0;
	bool open_ = false;
};
