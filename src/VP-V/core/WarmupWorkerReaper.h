// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <vprenderer/NlsPipelinePreparation.h>
#include <VP-V/core/FallbackCatalog.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

// Non-blocking retirement reaper for private-device shader warm-up workers (VpMotionWarmup,
// VpContrastRecoveryWarmup). Modeled directly on FaceMask::Reaper (FaceMaskFill.h):
//
// A warm-up job owns its private D3D11 device, private pl_cache, renderer, and textures, and
// publishes only into a shared_ptr<Published> (zero raw pointers back into ImplState). On renderer
// Stop()/Destroy() or GpuReleased, joining the worker synchronously on the caller/render thread
// stalls teardown for 3-6 seconds while D3DCompile finishes. Instead:
//   1. Retire() immediately sets the job's cooperative cancel token and invalidates queued work,
//      then hands the shared_ptr<NlsPipelinePreparation> to one bounded module-level reaper thread
//      so Stop()/Destroy() returns in < 1 ms.
//   2. ShutdownReaper(bound) waits (bounded) for the reaper to drain on Lifecycle::Shutdown (never
//      from DllMain); any overrun is counted in RetireStatus().overdue and detached cleanly.
//   3. ~ReaperState() NEVER calls thread.join() (which would deadlock under the Windows DllMain
//      loader lock if ShutdownReaper was skipped during DLL unload); it detaches if still joinable.
namespace VpWarmupReaper
{
	inline void PinEnclosingModuleForDetach() noexcept
	{
#if defined(_WIN32)
		HMODULE pinned = nullptr;
		(void)GetModuleHandleExW(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
			reinterpret_cast<LPCWSTR>(&PinEnclosingModuleForDetach),
			&pinned);
#endif
	}

	struct ReaperState
	{
		std::mutex mu;
		std::condition_variable idle;
		std::deque<std::shared_ptr<NlsPipelinePreparation>> queue;
		std::thread thread;
		bool running = false;                 // guarded by mu
		std::atomic<size_t> pending{ 0 };     // workers retired and not yet joined
		std::atomic<uint64_t> overdue{ 0 };   // shutdown waits that exceeded their bound
		std::atomic<int> liveThreads{ 0 };

		~ReaperState()
		{
			// Never join inside a static destructor (DllMain DLL_PROCESS_DETACH holds the OS loader lock).
			// Normal shutdown drains and joins via ShutdownReaper() prior to DLL unload.
			if (thread.joinable())
			{
				PinEnclosingModuleForDetach();
				thread.detach();
			}
		}
	};

	inline const std::shared_ptr<ReaperState>& Reaper()
	{
		static const std::shared_ptr<ReaperState> state = std::make_shared<ReaperState>();
		return state;
	}

	inline void ReaperLoop(std::shared_ptr<ReaperState> rs)
	{
		std::unique_lock<std::mutex> lk(rs->mu);
		for (;;)
		{
			if (rs->queue.empty())
			{
				rs->running = false;
				rs->liveThreads.fetch_sub(1, std::memory_order_acq_rel);
				rs->idle.notify_all();
				return;
			}
			std::shared_ptr<NlsPipelinePreparation> worker = std::move(rs->queue.front());
			rs->queue.pop_front();
			lk.unlock();
			if (worker)
			{
				try
				{
					worker->Stop();
				}
				catch (...)
				{
				}
				worker.reset();
			}
			lk.lock();
			rs->pending.fetch_sub(1, std::memory_order_acq_rel);
		}
	}

	// Non-blocking retire: signals cooperative cancel, clears queued work without joining, and hands
	// the worker to the module-level reaper thread so caller/render teardown never stalls on D3DCompile.
	inline void Retire(std::shared_ptr<NlsPipelinePreparation> worker,
		const std::shared_ptr<std::atomic<bool>>& cancel = nullptr)
	{
		if (cancel)
			cancel->store(true, std::memory_order_release);
		if (!worker)
			return;
		worker->Invalidate(true);
		const std::shared_ptr<ReaperState> rs = Reaper();
		{
			std::lock_guard<std::mutex> lk(rs->mu);
			rs->queue.push_back(worker);
			rs->pending.fetch_add(1, std::memory_order_acq_rel);
			if (rs->running)
				return;
			if (rs->thread.joinable())
				rs->thread.join();   // previous reaper thread already exited its loop
			rs->running = true;
			rs->liveThreads.fetch_add(1, std::memory_order_acq_rel);
			try
			{
				rs->thread = std::thread([rs]() { ReaperLoop(rs); });
				return;
			}
			catch (...)
			{
				rs->running = false;
				rs->liveThreads.fetch_sub(1, std::memory_order_acq_rel);
				rs->queue.pop_back();
				rs->pending.fetch_sub(1, std::memory_order_acq_rel);
			}
		}
		// Resource exhaustion prevented spawning the reaper thread: join here rather than leak a worker.
		try
		{
			worker->Stop();
		}
		catch (...)
		{
		}
	}

	// Bounded drain for Lifecycle::Shutdown (never DllMain). False = exceeded bound (counted in overdue).
	inline bool ShutdownReaper(std::chrono::milliseconds bound)
	{
		const std::shared_ptr<ReaperState> rs = Reaper();
		std::unique_lock<std::mutex> lk(rs->mu);
		if (!rs->idle.wait_for(lk, bound, [&rs]() { return !rs->running; }))
		{
			rs->overdue.fetch_add(1, std::memory_order_acq_rel);
			if (rs->thread.joinable())
			{
				PinEnclosingModuleForDetach();
				rs->thread.detach();
			}
			return false;
		}
		if (rs->thread.joinable())
			rs->thread.join();
		return true;
	}

	struct RetireState
	{
		size_t pending = 0;     // workers retired and not yet joined
		uint64_t overdue = 0;   // shutdown waits that exceeded their bound
		int threads = 0;        // reaper threads alive (0 once drained)
	};

	inline RetireState RetireStatus()
	{
		const std::shared_ptr<ReaperState>& rs = Reaper();
		RetireState s;
		s.pending = rs->pending.load(std::memory_order_acquire);
		s.overdue = rs->overdue.load(std::memory_order_acquire);
		s.threads = rs->liveThreads.load(std::memory_order_acquire);
		return s;
	}

	// Visible status text while retired warm-up workers are pending or a shutdown wait overran; empty when clean.
	inline std::string RetireNote()
	{
		const RetireState s = RetireStatus();
		if (s.pending != 0)
		{
			return "Shader warm-up: stopping (" + std::to_string(s.pending) + " retired worker(s) busy)" +
				(s.overdue != 0 ? "; " + std::to_string(s.overdue) + " shutdown wait(s) exceeded the bound" : std::string());
		}
		if (s.overdue != 0)
			return "Shader warm-up: " + std::to_string(s.overdue) + " shutdown wait(s) exceeded the bound";
		return std::string();
	}

	inline FallbackCatalog::Decision RetireFallbackDecision()
	{
		const std::string note = RetireNote();
		return note.empty()
			? FallbackCatalog::Released("shader warm-up teardown")
			: FallbackCatalog::Engaged("shader warm-up teardown", note);
	}
}
