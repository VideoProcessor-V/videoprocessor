// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <vprenderer/NlsPipelinePreparation.h>
#include <VP-V/core/FallbackCatalog.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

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
#include <unordered_map>
#include <utility>

// Non-blocking retirement reaper for private-device shader warm-up workers (VpMotionWarmup,
// VpRebaseWarmup, VpContrastRecoveryWarmup). Modeled directly on FaceMask::Reaper (FaceMaskFill.h):
//
// A warm-up job owns its private D3D11 device, private pl_cache, renderer, and textures, and
// publishes only into a shared_ptr<Published> (zero raw pointers back into ImplState). On renderer
// Stop()/Destroy() or GpuReleased, joining the worker synchronously on the caller/render thread
// stalls teardown for 3-6 seconds while D3DCompile finishes. Instead:
//   1. Retire() immediately sets the job's cooperative cancel token and invalidates queued work,
//      then hands the shared_ptr<NlsPipelinePreparation> (tagged with its monotonic ownerId) to one
//      bounded module-level reaper thread so Stop()/Destroy() returns in < 1 ms. On Windows, the
//      reaper thread holds an HMODULE refcount acquired via GetModuleHandleExW(FROM_ADDRESS) and
//      releases it via FreeLibraryAndExitThread(mod, 0) after destroying all C++ state, preventing
//      0xC0000005 AV even under abrupt FreeLibrary(dll).
//   2. Per-instance monotonic ownerId isolation prevents retired workers from a closed renderer
//      Instance A (including across ABA heap pointer reuse) from engaging "shader warm-up teardown"
//      on a newly opened Instance B, while keeping owning-instance and global (ownerId == 0)
//      diagnostics and ShutdownReaper() process-wide drain intact.
//   3. ShutdownReaper(bound) waits (bounded) for the reaper to drain on Lifecycle::Shutdown (never
//      from DllMain); any overrun is counted in RetireStatus().overdue and detached cleanly.
//   4. ~ReaperState() NEVER calls join/wait (which would deadlock under the Windows DllMain
//      loader lock if ShutdownReaper was skipped during DLL unload); it closes/detaches cleanly.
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

	struct QueuedWorker
	{
		std::shared_ptr<NlsPipelinePreparation> worker;
		uint64_t ownerId = 0;
	};

	struct ReaperState
	{
		std::mutex mu;
		std::condition_variable idle;
		std::deque<QueuedWorker> queue;
		std::unordered_map<uint64_t, size_t> ownerPending;       // guarded by mu; non-zero ownerId -> active retired count
		std::unordered_map<uint64_t, uint64_t> ownerOverdue;     // guarded by mu; non-zero ownerId -> shutdown overrun count
		std::unordered_map<const void*, uint64_t> hostOwners;    // guarded by mu; live host* -> monotonic ownerId
		std::thread thread;                   // fallback if Win32 module refcount is unavailable
#if defined(_WIN32)
		HANDLE winThread = nullptr;           // guarded by mu; Win32 reaper thread holding HMODULE refcount
#endif
		bool running = false;                 // guarded by mu
		std::atomic<size_t> pending{ 0 };     // workers retired and not yet joined (process-wide)
		std::atomic<uint64_t> overdue{ 0 };   // shutdown waits that exceeded their bound (process-wide)
		std::atomic<int> liveThreads{ 0 };
		std::atomic<uint64_t> nextOwnerId{ 1 }; // strictly non-zero monotonic owner token generator (0 = global/unowned)

		~ReaperState()
		{
			// Never join/wait inside a static destructor (DllMain DLL_PROCESS_DETACH holds the OS loader lock).
			// Normal shutdown drains and joins via ShutdownReaper() prior to DLL unload.
#if defined(_WIN32)
			if (winThread)
			{
				CloseHandle(winThread);
				winThread = nullptr;
			}
#endif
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

	// Allocates a strictly non-zero monotonic owner token immune to ABA heap address reuse.
	inline uint64_t NextOwnerId() noexcept
	{
		const std::shared_ptr<ReaperState>& rs = Reaper();
		uint64_t id = rs->nextOwnerId.fetch_add(1, std::memory_order_relaxed);
		if (id == 0)
			id = rs->nextOwnerId.fetch_add(1, std::memory_order_relaxed);
		return id;
	}

	// Binds a freshly constructed host instance (e.g. ImplState*) to a unique monotonic ownerId so
	// extensions keyed by `const void* host` (e.g. SkeletonModule) resolve the exact same owner token.
	inline uint64_t BindHostOwner(const void* host)
	{
		const uint64_t id = NextOwnerId();
		if (host != nullptr)
		{
			const std::shared_ptr<ReaperState>& rs = Reaper();
			std::lock_guard<std::mutex> lk(rs->mu);
			rs->hostOwners[host] = id;
		}
		return id;
	}

	// Unbinds `host` only if it still maps to `ownerId` (ABA-safe if a newer instance already rebound `host`).
	inline void UnbindHostOwner(const void* host, uint64_t ownerId) noexcept
	{
		if (host == nullptr || ownerId == 0)
			return;
		try
		{
			const std::shared_ptr<ReaperState>& rs = Reaper();
			std::lock_guard<std::mutex> lk(rs->mu);
			const std::unordered_map<const void*, uint64_t>::iterator it = rs->hostOwners.find(host);
			if (it != rs->hostOwners.end() && it->second == ownerId)
				rs->hostOwners.erase(it);
		}
		catch (...)
		{
		}
	}

	// Destructor cleanup: unbinds `host` (if still matching `ownerId`) and drops per-owner overdue history.
	inline void ForgetOwner(const void* host, uint64_t ownerId) noexcept
	{
		if (ownerId == 0 && host == nullptr)
			return;
		try
		{
			const std::shared_ptr<ReaperState>& rs = Reaper();
			std::lock_guard<std::mutex> lk(rs->mu);
			if (host != nullptr && ownerId != 0)
			{
				const std::unordered_map<const void*, uint64_t>::iterator it = rs->hostOwners.find(host);
				if (it != rs->hostOwners.end() && it->second == ownerId)
					rs->hostOwners.erase(it);
			}
			if (ownerId != 0)
				rs->ownerOverdue.erase(ownerId);
		}
		catch (...)
		{
		}
	}

	// Returns the bound ownerId for `host` when registered via BindHostOwner(host); otherwise allocates a
	// fresh isolated non-zero ownerId so standalone/test hosts never inherit unrelated retired workers.
	inline uint64_t ResolveHostOwnerId(const void* host)
	{
		if (host != nullptr)
		{
			const std::shared_ptr<ReaperState>& rs = Reaper();
			std::lock_guard<std::mutex> lk(rs->mu);
			const std::unordered_map<const void*, uint64_t>::const_iterator it = rs->hostOwners.find(host);
			if (it != rs->hostOwners.end() && it->second != 0)
				return it->second;
		}
		return NextOwnerId();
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
			QueuedWorker item = std::move(rs->queue.front());
			rs->queue.pop_front();
			lk.unlock();
			if (item.worker)
			{
				try
				{
					item.worker->Stop();
				}
				catch (...)
				{
				}
				item.worker.reset();
			}
			lk.lock();
			if (item.ownerId != 0)
			{
				const std::unordered_map<uint64_t, size_t>::iterator it = rs->ownerPending.find(item.ownerId);
				if (it != rs->ownerPending.end())
				{
					if (it->second <= 1u)
						rs->ownerPending.erase(it);
					else
						--it->second;
				}
			}
			rs->pending.fetch_sub(1, std::memory_order_acq_rel);
		}
	}

#if defined(_WIN32)
	struct ReaperThreadCtx
	{
		std::shared_ptr<ReaperState> rs;
		HMODULE mod = nullptr;
	};

	inline DWORD WINAPI ReaperThreadProc(LPVOID param) noexcept
	{
		ReaperThreadCtx* ctx = static_cast<ReaperThreadCtx*>(param);
		HMODULE mod = nullptr;
		if (ctx)
		{
			mod = ctx->mod;
			try
			{
				ReaperLoop(std::move(ctx->rs));
			}
			catch (...)
			{
			}
			// Destroy ctx before FreeLibraryAndExitThread so zero stack/heap DLL objects survive unload.
			delete ctx;
		}
		if (mod)
			FreeLibraryAndExitThread(mod, 0);
		return 0;
	}
#endif

	// Non-blocking retire: signals cooperative cancel, clears queued work without joining, and hands
	// the worker (tagged with `ownerId`) to the module-level reaper thread so caller/render teardown
	// never stalls on D3DCompile.
	inline void Retire(std::shared_ptr<NlsPipelinePreparation> worker,
		const std::shared_ptr<std::atomic<bool>>& cancel = nullptr,
		uint64_t ownerId = 0)
	{
		if (cancel)
			cancel->store(true, std::memory_order_release);
		if (!worker)
			return;
		worker->Invalidate(true);
		const std::shared_ptr<ReaperState> rs = Reaper();
#if defined(_WIN32)
		HANDLE prevWinThread = nullptr;
#endif
		std::thread prevStdThread;
		bool launched = false;
		{
			std::lock_guard<std::mutex> lk(rs->mu);
			rs->pending.fetch_add(1, std::memory_order_acq_rel);
			bool ownerRecorded = false;
			try
			{
				if (ownerId != 0)
				{
					++rs->ownerPending[ownerId];
					ownerRecorded = true;
				}
				QueuedWorker item;
				item.worker = worker;
				item.ownerId = ownerId;
				rs->queue.push_back(std::move(item));
			}
			catch (...)
			{
				if (ownerRecorded)
				{
					const std::unordered_map<uint64_t, size_t>::iterator it = rs->ownerPending.find(ownerId);
					if (it != rs->ownerPending.end())
					{
						if (it->second <= 1u)
							rs->ownerPending.erase(it);
						else
							--it->second;
					}
				}
				rs->pending.fetch_sub(1, std::memory_order_acq_rel);
				throw;
			}
			if (rs->running)
				return;
#if defined(_WIN32)
			prevWinThread = rs->winThread;
			rs->winThread = nullptr;
#endif
			if (rs->thread.joinable())
				prevStdThread = std::move(rs->thread);
			rs->running = true;
			rs->liveThreads.fetch_add(1, std::memory_order_acq_rel);
#if defined(_WIN32)
			HMODULE mod = nullptr;
			if (GetModuleHandleExW(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
				reinterpret_cast<LPCWSTR>(&ReaperThreadProc),
				&mod) && mod)
			{
				ReaperThreadCtx* ctx = nullptr;
				HANDLE hThread = nullptr;
				try
				{
					ctx = new ReaperThreadCtx{ rs, mod };
					hThread = CreateThread(nullptr, 0, &ReaperThreadProc, ctx, 0, nullptr);
				}
				catch (...)
				{
					hThread = nullptr;
				}
				if (hThread)
				{
					rs->winThread = hThread;
					launched = true;
				}
				else
				{
					delete ctx;
					FreeLibrary(mod);
				}
			}
			else
#endif
			{
				try
				{
					rs->thread = std::thread([rs]() { ReaperLoop(rs); });
					launched = true;
				}
				catch (...)
				{
				}
			}
			if (!launched)
			{
				rs->running = false;
				rs->liveThreads.fetch_sub(1, std::memory_order_acq_rel);
				rs->queue.pop_back();
				if (ownerId != 0)
				{
					const std::unordered_map<uint64_t, size_t>::iterator it = rs->ownerPending.find(ownerId);
					if (it != rs->ownerPending.end())
					{
						if (it->second <= 1u)
							rs->ownerPending.erase(it);
						else
							--it->second;
					}
				}
				rs->pending.fetch_sub(1, std::memory_order_acq_rel);
			}
		}
#if defined(_WIN32)
		if (prevWinThread)
		{
			WaitForSingleObject(prevWinThread, INFINITE);
			CloseHandle(prevWinThread);
		}
#endif
		if (prevStdThread.joinable())
			prevStdThread.join();
		if (launched)
			return;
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
#if defined(_WIN32)
		HANDLE joinWinThread = nullptr;
#endif
		std::thread joinStdThread;
		{
			std::unique_lock<std::mutex> lk(rs->mu);
			if (!rs->idle.wait_for(lk, bound, [&rs]() { return !rs->running; }))
			{
				rs->overdue.fetch_add(1, std::memory_order_acq_rel);
				for (std::unordered_map<uint64_t, size_t>::const_iterator it = rs->ownerPending.begin();
					it != rs->ownerPending.end(); ++it)
				{
					if (it->first != 0 && it->second != 0)
					{
						if (rs->ownerOverdue.find(it->first) == rs->ownerOverdue.end() && rs->ownerOverdue.size() >= 64u)
							rs->ownerOverdue.erase(rs->ownerOverdue.begin());
						++rs->ownerOverdue[it->first];
					}
				}
#if defined(_WIN32)
				if (rs->winThread)
				{
					// Thread holds its own HMODULE refcount released via FreeLibraryAndExitThread.
					CloseHandle(rs->winThread);
					rs->winThread = nullptr;
				}
#endif
				if (rs->thread.joinable())
				{
					PinEnclosingModuleForDetach();
					rs->thread.detach();
				}
				return false;
			}
#if defined(_WIN32)
			joinWinThread = rs->winThread;
			rs->winThread = nullptr;
#endif
			if (rs->thread.joinable())
				joinStdThread = std::move(rs->thread);
		}
#if defined(_WIN32)
		if (joinWinThread)
		{
			WaitForSingleObject(joinWinThread, INFINITE);
			CloseHandle(joinWinThread);
		}
#endif
		if (joinStdThread.joinable())
			joinStdThread.join();
		return true;
	}

	struct RetireState
	{
		size_t pending = 0;     // workers retired and not yet joined
		uint64_t overdue = 0;   // shutdown waits that exceeded their bound
		int threads = 0;        // reaper threads alive (0 once drained)
	};

	// ownerId == 0 returns process-wide aggregate counts; ownerId != 0 scopes pending/overdue strictly to that owner.
	inline RetireState RetireStatus(uint64_t ownerId = 0)
	{
		const std::shared_ptr<ReaperState>& rs = Reaper();
		RetireState s;
		const size_t globalPending = rs->pending.load(std::memory_order_acquire);
		const uint64_t globalOverdue = rs->overdue.load(std::memory_order_acquire);
		s.threads = rs->liveThreads.load(std::memory_order_acquire);
		if (ownerId == 0)
		{
			s.pending = globalPending;
			s.overdue = globalOverdue;
			return s;
		}
		if (globalPending == 0 && globalOverdue == 0)
			return s;
		std::lock_guard<std::mutex> lk(rs->mu);
		const std::unordered_map<uint64_t, size_t>::const_iterator pit = rs->ownerPending.find(ownerId);
		if (pit != rs->ownerPending.end())
			s.pending = pit->second;
		const std::unordered_map<uint64_t, uint64_t>::const_iterator oit = rs->ownerOverdue.find(ownerId);
		if (oit != rs->ownerOverdue.end())
			s.overdue = oit->second;
		return s;
	}

	// Resolves `host` to its current bound ownerId when registered (else `fallbackOwnerId`) and returns scoped RetireState.
	inline RetireState RetireStatusForHost(const void* host, uint64_t fallbackOwnerId)
	{
		const std::shared_ptr<ReaperState>& rs = Reaper();
		RetireState s;
		const size_t globalPending = rs->pending.load(std::memory_order_acquire);
		const uint64_t globalOverdue = rs->overdue.load(std::memory_order_acquire);
		s.threads = rs->liveThreads.load(std::memory_order_acquire);
		if (globalPending == 0 && globalOverdue == 0)
			return s;
		std::lock_guard<std::mutex> lk(rs->mu);
		uint64_t ownerId = fallbackOwnerId;
		if (host != nullptr)
		{
			const std::unordered_map<const void*, uint64_t>::const_iterator hit = rs->hostOwners.find(host);
			if (hit != rs->hostOwners.end() && hit->second != 0)
				ownerId = hit->second;
		}
		if (ownerId == 0)
		{
			s.pending = rs->pending.load(std::memory_order_acquire);
			s.overdue = rs->overdue.load(std::memory_order_acquire);
			return s;
		}
		const std::unordered_map<uint64_t, size_t>::const_iterator pit = rs->ownerPending.find(ownerId);
		if (pit != rs->ownerPending.end())
			s.pending = pit->second;
		const std::unordered_map<uint64_t, uint64_t>::const_iterator oit = rs->ownerOverdue.find(ownerId);
		if (oit != rs->ownerOverdue.end())
			s.overdue = oit->second;
		return s;
	}

	inline std::string FormatRetireNote(const RetireState& s)
	{
		if (s.pending != 0)
		{
			return "Shader warm-up: stopping (" + std::to_string(s.pending) + " retired worker(s) busy)" +
				(s.overdue != 0 ? "; " + std::to_string(s.overdue) + " shutdown wait(s) exceeded the bound" : std::string());
		}
		if (s.overdue != 0)
			return "Shader warm-up: " + std::to_string(s.overdue) + " shutdown wait(s) exceeded the bound";
		return std::string();
	}

	inline FallbackCatalog::Decision MakeRetireFallbackDecision(const RetireState& s)
	{
		const std::string note = FormatRetireNote(s);
		return note.empty()
			? FallbackCatalog::Released("shader warm-up teardown")
			: FallbackCatalog::Engaged("shader warm-up teardown", note);
	}

	// Visible status text while retired warm-up workers are pending or a shutdown wait overran; empty when clean.
	inline std::string RetireNote(uint64_t ownerId = 0)
	{
		return FormatRetireNote(RetireStatus(ownerId));
	}

	inline FallbackCatalog::Decision RetireFallbackDecision(uint64_t ownerId = 0)
	{
		return MakeRetireFallbackDecision(RetireStatus(ownerId));
	}
}
