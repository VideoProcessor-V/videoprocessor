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
#include <cstring>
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
//   NotePass(cache, info)  the VP-owned chained info_callback inside pl_render_image (PassTimerHook::Hook::Callback), once per pass
//                          while the window is open: stage = the pass's pl_shader_info description (renderPass == true)
//   Mark(cache, stage)     a coarse mark at an existing VP-V call site outside pl_render_image (the entrance stages, the host's
//                          entrance, the frame-hook collection): stage = the mark's name
// What is left at the frame end is charged to kUnmarkedStage. Growth between two frames (the de-judder extras, the idle keeper) is
// charged the same way and reported by the FrameBegin result. Reading costs one pl_cache_objects + signature per pass and no GPU
// work; nothing here changes a pixel or touches a render parameter.
class ShaderCompileCounter
{
public:
	using Stats = VpShaderCompile::Stats;
	static constexpr int kMaxLogged = 20;

	// The growth charged to one stage of a window: a render pass (`stage` = its description) or a mark / the unmarked rest.
	// `events` = the number of reads (passes or marks) that saw growth.
	struct StageGrowth
	{
		std::string stage;
		bool renderPass = false;
		int objects = 0;
		int events = 0;
	};
	static constexpr const char* kUnmarkedStage = "unmarked";
	static constexpr const char* kOtherStages = "(other owners)";
	static constexpr size_t kMaxStages = 24;   // distinct stages kept per window; the rest are summed into kOtherStages

	struct FrameResult
	{
		bool grew = false;       // the cache grew (or changed) inside this frame window
		bool ambiguous = false;  // ... and a worker job overlapped the window
		int added = 0;           // objects added (at least 1 when `grew`)
		uint64_t sequence = 0;   // source sequence associated with this closed window / gap
		bool logLine = false;    // a log line is due for this event (the first kMaxLogged)
		bool summaryLine = false;   // the one summary line after them
		std::vector<StageGrowth> stages;   // who the growth is charged to, in order of each stage's first growth; only when `grew`
	};

	// Render thread: closes a leaked open window (a previous frame that never reached FrameEnd) without latching
	// firstClosed_, so adopted worker shaders or later work cannot be attributed to the leaked window.
	FrameResult CloseLeakedWindow(pl_cache cache)
	{
		if (!cache || !open_)
			return FrameResult();
		const unsigned long long leakedSeq = hasOpenSeq_
			? openSeq_
			: static_cast<unsigned long long>(lastGrowthSeq_.load(std::memory_order_relaxed));
		return FrameEnd(cache, leakedSeq, false);
	}

	// Render thread, at the dequeue. A window still open (a frame dequeued without FrameEnd) is closed first (without
	// latching firstClosed_ so an aborted Frame 1 cannot prematurely latch it) and its FrameResult is returned via
	// `leakedClosed` when non-null so the caller can log it; growth since the previous frame end (render-thread work
	// between windows: the idle keeper, a frame without FrameEnd) is counted as render, or as ambiguous when a worker
	// job overlapped the gap; then the window's baseline is taken.
	// Returns the verdict on the gap growth since the previous frame end (owners included), so the host can log it; callers that
	// ignore it behave as before.
	FrameResult FrameBegin(pl_cache cache, FrameResult* leakedClosed = nullptr, unsigned long long sourceSeq = 0)
	{
		FrameResult gap;
		if (leakedClosed)
			*leakedClosed = FrameResult();
		if (!cache)
			return gap;
		cache_ = cache;
		if (open_)
		{
			const FrameResult leaked = CloseLeakedWindow(cache);
			if (leakedClosed)
				*leakedClosed = leaked;
		}
		Attribute(Read(cache), kUnmarkedStage, false);
		gap = CountGap(cache);
		FinishStages(gap);
		begin_ = Read(cache);
		mark_ = begin_;
		markValid_ = true;
		beginActive_ = active_.load(std::memory_order_acquire);
		beginGeneration_ = generation_.load(std::memory_order_acquire);
		open_ = true;
		openSeq_ = sourceSeq;
		hasOpenSeq_ = (sourceSeq != 0);
		return gap;
	}

	FrameResult FrameEnd(pl_cache cache, unsigned long long sourceSeq, bool latchFirst = true)
	{
		FrameResult result;
		result.sequence = static_cast<uint64_t>(sourceSeq);
		if (!cache)
			return result;
		cache_ = cache;
		const Reading now = Read(cache);
		objects_.store(now.objects, std::memory_order_relaxed);
		Attribute(now, kUnmarkedStage, false);
		const bool wasOpen = open_;
		if (open_)
		{
			open_ = false;
			openSeq_ = 0;
			hasOpenSeq_ = false;
			result = Judge(begin_, now, beginActive_, beginGeneration_, sourceSeq);
		}
		else if (hasLast_)
		{
			// Follow-up draw of the same dequeued frame (e.g. motionDraw >= 1 after motionDraw == 0 closed the
			// window in AfterPresent): count growth since lastEnd_ instead of silently discarding it.
			result = Judge(lastEnd_, now, lastEndActive_, lastEndGeneration_, sourceSeq);
		}
		FinishStages(result);
		if (wasOpen && latchFirst)
			firstClosed_ = true;   // growth judged from here on (gaps included) counts as "after the first frame"
		mark_ = now;
		markValid_ = true;
		lastEnd_ = now;
		lastEndActive_ = active_.load(std::memory_order_acquire);
		lastEndGeneration_ = generation_.load(std::memory_order_acquire);
		hasLast_ = true;
		return result;
	}

	// Render thread: disarms any open window and gap baseline (e.g. live VP-V -> Original pathway switch) without
	// erasing monotonic totals, so shaders compiled outside VP-V are never falsely attributed on return.
	void Disarm()
	{
		open_ = false;
		openSeq_ = 0;
		hasOpenSeq_ = false;
		hasLast_ = false;
		markValid_ = false;
		stages_.clear();
	}

	// Render thread, BEFORE FrameBegin: a worker's private cache, serialized (pl_cache_save), is loaded into the shared cache. The
	// objects it adds are the worker's (workerCompiles), never render and never ambiguous: loading serialized objects is a copy,
	// not a compile. Growth that happened before the load is counted first, so nothing is hidden. Returns the objects added.
	int AdoptWorkerCache(pl_cache shared, const uint8_t* data, size_t size)
	{
		if (!shared || !data || size == 0)
			return 0;
		// Pre-validate worker blob in an isolated temporary CPU pl_cache BEFORE mutating counter
		// state (`cache_`, `CountGap`, `FinishStages`) or live `shared`, so truncated, zero-object,
		// or version-mismatched blobs fail closed cleanly without double-counting prior gap growth.
		{
			pl_cache_params validateParams{};
			pl_cache validator = pl_cache_create(&validateParams);
			if (!validator)
				return 0;
			const int validObjects = pl_cache_load(validator, data, size);
			pl_cache_destroy(&validator);
			if (validObjects <= 0)
				return 0;
		}
		cache_ = shared;
		if (open_)
			CloseLeakedWindow(shared);
		Attribute(Read(shared), kUnmarkedStage, false);
		const FrameResult gap = CountGap(shared);
		FrameResult unlogged = gap;
		FinishStages(unlogged);   // the adoption window's own gap growth is counted, as before; its owners are dropped here
		auto countMetadataMarkers = [](pl_cache c) -> int {
			if (!c)
				return 0;
			int markers = 0;
			pl_cache_iterate(c, [](void* priv, pl_cache_obj obj) {
				constexpr uint64_t kWarmMarkerMagic = 0x5650565741524D31ULL;   // "VPVWARM1"
				constexpr uint64_t kSceneCamMagic   = 0x5650565343414D31ULL;   // "VPVSCAM1"
				if (obj.data != nullptr && obj.size >= 32)
				{
					uint64_t magic = 0;
					std::memcpy(&magic, obj.data, sizeof(magic));
					if (magic == kWarmMarkerMagic || magic == kSceneCamMagic)
						++(*static_cast<int*>(priv));
				}
			}, &markers);
			return markers;
		};
		const int before = pl_cache_objects(shared);
		const int markersBefore = countMetadataMarkers(shared);
		if (pl_cache_load(shared, data, size) < 0)
			return 0;
		const Reading after = Read(shared);
		const int markersAfter = countMetadataMarkers(shared);
		const int markerDelta = markersAfter > markersBefore ? (markersAfter - markersBefore) : 0;
		mark_ = after;   // the adopted objects are nobody's growth
		markValid_ = true;
		const int added = (after.objects - before) - markerDelta;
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
		s.renderCompilesAfterFirstFrame = renderAfterFirst_.load(std::memory_order_relaxed);
		s.ambiguousCompilesAfterFirstFrame = ambiguousAfterFirst_.load(std::memory_order_relaxed);
		return s;
	}

	// ---- per-pass attribution (render thread) -------------------------------------------------------------------------------

	// True between FrameBegin and FrameEnd: the chained info_callback is worth its pl_cache read only then.
	bool WindowOpen() const { return open_; }

	// One pass of pl_render_image was dispatched (its shader is compiled by now): the growth since the previous read is its.
	// Acts only while the window is open (render thread).
	void NotePass(pl_cache cache, const struct pl_render_info* info)
	{
		if (!open_ || !cache || !info || !info->pass)
			return;
		const pl_shader_info shader = info->pass->shader;
		std::string label = shader && shader->description ? shader->description : "";
		for (int i = 0; label.empty() && shader && shader->steps && i < shader->num_steps; ++i)
			label = shader->steps[i] ? shader->steps[i] : "";
		if (label.empty())
			label = "(no description)";
		Attribute(Read(cache), label.c_str(), true);
	}

	// A coarse mark at the END of a VP-V stage: the growth since the previous read is charged to `stage`.
	void Mark(pl_cache cache, const char* stage)
	{
		if (!cache || !stage)
			return;
		cache_ = cache;
		Attribute(Read(cache), stage, false);
	}

	// "render_image pass 'X' x 2; entrance stage Y +1; unmarked +3". A render pass prints "x events" (always), a mark "+objects".
	static std::string FormatStages(const std::vector<StageGrowth>& stages)
	{
		if (stages.empty())
			return "unknown";
		std::string text;
		for (const StageGrowth& g : stages)
		{
			char tail[48];
			if (g.renderPass)
				std::snprintf(tail, sizeof(tail), " x %d", g.events);
			else
				std::snprintf(tail, sizeof(tail), " +%d", g.objects);
			text += (text.empty() ? "" : "; ") + (g.renderPass ? "render_image pass '" + g.stage + "'" : g.stage) + tail;
		}
		return text;
	}

	// The AfterRender log line of one counted event.
	static std::string FormatCompileLine(int added, unsigned long long seq, const std::vector<StageGrowth>& stages)
	{
		char head[96];
		std::snprintf(head, sizeof(head), "Shader compile while playing: +%d objects at source seq %llu (stage: ", added, seq);
		return std::string(head) + FormatStages(stages) + ")";
	}

	// The same for growth found between two frames (the extras, the idle keeper), logged at the next dequeue.
	static std::string FormatGapLine(int added, unsigned long long seq, const std::vector<StageGrowth>& stages)
	{
		char head[96];
		std::snprintf(head, sizeof(head), "Shader compile between frames: +%d objects before source seq %llu (stage: ", added, seq);
		return std::string(head) + FormatStages(stages) + ")";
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

	// Charges the growth since the previous read (mark_) to `stage`, then moves the read forward. A negative delta (eviction) is
	// never growth. The text is built only on growth.
	void Attribute(const Reading& now, const char* stage, bool renderPass)
	{
		int added = 0;
		const bool grew = markValid_ && Grew(mark_, now, added);
		mark_ = now;
		markValid_ = true;
		if (!grew)
			return;
		for (StageGrowth& g : stages_)
			if (g.renderPass == renderPass && g.stage == stage)
			{
				g.objects += added;
				++g.events;
				return;
			}
		StageGrowth fresh;
		fresh.stage = stage;
		fresh.renderPass = renderPass;
		fresh.objects = added;
		fresh.events = 1;
		if (stages_.size() < kMaxStages)
		{
			stages_.push_back(fresh);
			return;
		}
		fresh.stage = kOtherStages;
		fresh.renderPass = false;
		if (stages_.size() == kMaxStages)
			stages_.push_back(fresh);   // the one summary slot, past the cap
		else
		{
			stages_.back().objects += added;
			++stages_.back().events;
		}
	}

	// Hands the window's stages to a counted event and keeps the last counted event's text for the stats; clears the window.
	void FinishStages(FrameResult& result)
	{
		if (result.grew)
		{
			result.stages = stages_;
			if (!result.ambiguous)
			{
				std::lock_guard<std::mutex> lock(ownersMutex_);
				lastOwners_ = FormatStages(stages_);
			}
		}
		stages_.clear();
	}

	FrameResult Judge(const Reading& from, const Reading& to, int activeAtStart, uint64_t generationAtStart, unsigned long long seq)
	{
		FrameResult result;
		result.sequence = static_cast<uint64_t>(seq);
		if (!Grew(from, to, result.added))
			return result;
		result.grew = true;
		result.ambiguous = activeAtStart > 0 || active_.load(std::memory_order_acquire) > 0 ||
			generationAtStart != generation_.load(std::memory_order_acquire);
		if (result.ambiguous)
		{
			ambiguous_.fetch_add(static_cast<uint64_t>(result.added), std::memory_order_relaxed);
			if (firstClosed_)
				ambiguousAfterFirst_.fetch_add(static_cast<uint64_t>(result.added), std::memory_order_relaxed);
			return result;
		}
		renderCompiles_.fetch_add(static_cast<uint64_t>(result.added), std::memory_order_relaxed);
		if (firstClosed_)
			renderAfterFirst_.fetch_add(static_cast<uint64_t>(result.added), std::memory_order_relaxed);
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
	std::vector<StageGrowth> stages_;   // the growth charged since the last FinishStages, in first-charged order
	std::atomic<uint64_t> renderAfterFirst_{ 0 }, ambiguousAfterFirst_{ 0 };   // growth judged after the first closed window
	bool firstClosed_ = false;
	mutable std::mutex ownersMutex_;
	std::string lastOwners_;       // the owners of the last counted event (Snapshot)
	uint64_t lastEndGeneration_ = 0;
	int lastEndActive_ = 0;
	bool hasLast_ = false;
	uint64_t beginGeneration_ = 0;
	int beginActive_ = 0;
	bool open_ = false;
	unsigned long long openSeq_ = 0;
	bool hasOpenSeq_ = false;
};
