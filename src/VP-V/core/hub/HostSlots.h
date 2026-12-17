// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// A fixed host-keyed table for hub modules (the pattern of ResyncExtension's slot table, for state a
// module creates and destroys itself instead of owning it through the renderer). Every lookup is
// lock-free on our side: a key compare and one shared_ptr load. Writers are the lifecycle callbacks
// (GpuCreated / SettingsApplied / GpuReleased / Shutdown) of ONE renderer each; a retiring renderer's
// release can run on another thread while a replacement renderer registers, so slots are claimed with a
// compare-exchange on the key and the state is handed over as a shared_ptr: a status reader on the GUI
// thread that already holds the pointer keeps the state alive while the lifecycle thread removes it.
//
// `aux` is a raw per-host pointer the module may keep without owning anything (the renderer's D3D11
// device between GpuCreated and GpuReleased: not reference counted, cleared by the module at release).

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>

namespace Vpv
{
	namespace Hub
	{
		template<class T, size_t kSlots = 16>
		class HostSlots
		{
		public:
			// The state of `host`, or null. Safe from any thread.
			std::shared_ptr<T> Find(const void* host) const
			{
				if (!host)
					return nullptr;
				for (const Slot& s : slots_)
					if (s.key.load(std::memory_order_acquire) == host)
					{
						std::shared_ptr<T> st = std::atomic_load(&s.state);
						return st && st->host == host ? st : nullptr;   // a slot re-claimed between the loads is not ours
					}
				return nullptr;
			}

			// T needs a `host` member (the key the state was created for).
			// Claims (or finds) the slot of `host` without a state: for `aux`. False when the table is full.
			bool Claim(const void* host)
			{
				if (!host)
					return false;
				std::lock_guard<std::mutex> lock(writeMutex_);
				return ClaimSlotLocked(host) != nullptr;
			}

			// Stores the state of `host` (replacing none: an existing state is kept and false returned).
			bool Put(const void* host, std::shared_ptr<T> state)
			{
				if (!host)
					return false;
				std::lock_guard<std::mutex> lock(writeMutex_);
				Slot* s = ClaimSlotLocked(host);
				if (!s || std::atomic_load(&s->state))
					return false;
				std::atomic_store(&s->state, std::move(state));
				return true;
			}

			// Drops the state of `host` (returned so the caller destroys it outside any lock) and, when
			// `release` is set, the slot itself (aux cleared).
			std::shared_ptr<T> Remove(const void* host, bool release)
			{
				std::shared_ptr<T> old;
				if (!host)
					return old;
				std::lock_guard<std::mutex> lock(writeMutex_);
				for (Slot& s : slots_)
					if (s.key.load(std::memory_order_relaxed) == host)
					{
						old = std::atomic_exchange(&s.state, std::shared_ptr<T>());
						if (release)
						{
							s.tenancy.fetch_add(1, std::memory_order_acq_rel);   // odd while releasing
							s.aux.store(nullptr, std::memory_order_release);
							s.key.store(nullptr, std::memory_order_release);
							s.tenancy.fetch_add(1, std::memory_order_acq_rel);   // C5-SKREDS: even once released (Aux's ABA check)
						}
						break;
					}
				return old;
			}

			void SetAux(const void* host, void* aux)
			{
				if (!host)
					return;
				std::lock_guard<std::mutex> lock(writeMutex_);
				if (Slot* s = ClaimSlotLocked(host))
					s->aux.store(aux, std::memory_order_release);
			}
			void* Aux(const void* host) const
			{
				if (!host)
					return nullptr;
				for (const Slot& s : slots_)
				{
					// C5-SKREDS (ABA): the tenancy count moves (odd -> even) at every claim and release of the slot.
					const uint64_t tenancy = s.tenancy.load(std::memory_order_acquire);
					if ((tenancy & 1u) != 0u)
						continue;
					if (s.key.load(std::memory_order_acquire) == host)
					{
						void* aux = s.aux.load(std::memory_order_acquire);
						// GEM SK-LIFECYCLE: a release and another host's claim may land between the key load and the aux load; the key
						// is read again and a changed slot (key or tenancy) returns null (never another host's aux).
						if (s.key.load(std::memory_order_acquire) != host || s.tenancy.load(std::memory_order_acquire) != tenancy)
							return nullptr;
						return aux;
					}
				}
				return nullptr;
			}

			// Calls f(host, state) for every slot holding a state (module destruction / diagnostics).
			template<class F>
			void ForEach(F&& f) const
			{
				for (const Slot& s : slots_)
				{
					const void* key = s.key.load(std::memory_order_acquire);
					if (!key)
						continue;
					std::shared_ptr<T> st = std::atomic_load(&s.state);
					if (st)
						f(key, st);
				}
			}

			// Slots with a key (tests / diagnostics).
			size_t Used() const
			{
				size_t n = 0;
				for (const Slot& s : slots_)
					if (s.key.load(std::memory_order_acquire) != nullptr)
						++n;
				return n;
			}
			size_t States() const
			{
				size_t n = 0;
				for (const Slot& s : slots_)
					if (s.key.load(std::memory_order_acquire) != nullptr && std::atomic_load(&s.state))
						++n;
				return n;
			}

		private:
			struct Slot
			{
				std::atomic<const void*> key{ nullptr };
				std::atomic<void*> aux{ nullptr };
				std::atomic<uint64_t> tenancy{ 0 };   // C5-SKREDS: claims + releases of this slot (Aux's ABA check)
				mutable std::shared_ptr<T> state;   // accessed with std::atomic_load / atomic_store only
			};

			Slot* ClaimSlotLocked(const void* host)
			{
				for (Slot& s : slots_)
					if (s.key.load(std::memory_order_relaxed) == host)
						return &s;
				for (Slot& s : slots_)
				{
					if (s.key.load(std::memory_order_relaxed) == nullptr)
					{
						s.tenancy.fetch_add(1, std::memory_order_acq_rel);   // odd while claiming
						s.aux.store(nullptr, std::memory_order_release);
						s.key.store(host, std::memory_order_release);
						s.tenancy.fetch_add(1, std::memory_order_acq_rel);   // even before the claimer's SetAux (Aux's ABA check)
						return &s;
					}
				}
				return nullptr;
			}

			mutable std::mutex writeMutex_;
			std::array<Slot, kSlots> slots_;
		};

		// COR-10: fixed host-keyed atomic 64-bit word table with zero shared_ptr / zero global spinlock on reads.
		// Writers (Upsert, UpsertTransform, Remove, Clear) serialize via writeMutex_ (rare lifecycle/settings paths).
		// Readers (Read) are 100% lock-free: odd/even seqlock protects key claim/release transitions and retries on
		// transient contention so an active host never falsely reads absent; in-place word updates on an already-claimed
		// slot are a single 64-bit atomic release store (zero tearing, zero reader retry).
		template<size_t kSlots = 16>
		class HostAtomicWordSlots
		{
			static_assert(kSlots > 0, "HostAtomicWordSlots requires at least one slot");

		public:
			HostAtomicWordSlots() = default;
			HostAtomicWordSlots(const HostAtomicWordSlots&) = delete;
			HostAtomicWordSlots& operator=(const HostAtomicWordSlots&) = delete;

			static constexpr size_t Capacity() { return kSlots; }

			// 100% lock-free read of `host`'s packed 64-bit word. Returns true and writes `outWord` when present;
			// returns false (leaving `outWord` untouched) when absent. Retries on transient key transitions and
			// never returns false due to contention alone.
			bool Read(const void* host, uint64_t& outWord) const
			{
				if (!host)
					return false;
				for (;;)
				{
					bool sawTransient = false;
					for (const Slot& s : slots_)
					{
						const uint64_t s0 = s.seq.load(std::memory_order_acquire);
						if ((s0 & 1u) != 0u)
						{
							sawTransient = true;
							continue;
						}
						const void* const k = s.key.load(std::memory_order_relaxed);
						if (k != host)
						{
							std::atomic_thread_fence(std::memory_order_acquire);
							if (s.seq.load(std::memory_order_relaxed) != s0)
								sawTransient = true;
							continue;
						}
						const uint64_t w = s.word.load(std::memory_order_acquire);
						std::atomic_thread_fence(std::memory_order_acquire);
						if (s.seq.load(std::memory_order_relaxed) == s0)
						{
							outWord = w;
							return true;
						}
						sawTransient = true;
					}
					if (!sawTransient)
						return false;
					std::this_thread::yield();
				}
			}

			// Inserts `host` with `newWord` or updates its existing word in place.
			// Returns false when `host` is null or all `kSlots` are occupied by other hosts.
			bool Upsert(const void* host, uint64_t newWord)
			{
				return UpsertTransform(host, [newWord](uint64_t, bool) { return newWord; });
			}

			// Atomically inserts or transforms `host`'s word under writeMutex_.
			// `fn(oldWord, existed)` computes the new 64-bit word (oldWord = 0, existed = false for a fresh claim).
			// Returns false when `host` is null or all `kSlots` are occupied by other hosts.
			template<class Fn>
			bool UpsertTransform(const void* host, Fn&& fn)
			{
				if (!host)
					return false;
				std::lock_guard<std::mutex> lock(writeMutex_);
				for (Slot& s : slots_)
				{
					if (s.key.load(std::memory_order_relaxed) == host)
					{
						const uint64_t cur = s.word.load(std::memory_order_relaxed);
						const uint64_t next = fn(cur, true);
						s.word.store(next, std::memory_order_release);
						return true;
					}
				}
				for (Slot& s : slots_)
				{
					if (s.key.load(std::memory_order_relaxed) == nullptr)
					{
						const uint64_t next = fn(0u, false);
						s.seq.fetch_add(1u, std::memory_order_acq_rel);
						std::atomic_thread_fence(std::memory_order_release);
						s.word.store(next, std::memory_order_relaxed);
						s.key.store(host, std::memory_order_relaxed);
						s.seq.fetch_add(1u, std::memory_order_release);
						return true;
					}
				}
				return false;
			}

			// Atomically transforms `host`'s word under writeMutex_ ONLY if `host` already holds a slot
			// (never inserts a new slot). Returns true if `host` was found and updated, false otherwise.
			template<class Fn>
			bool TransformIfPresent(const void* host, Fn&& fn)
			{
				if (!host)
					return false;
				std::lock_guard<std::mutex> lock(writeMutex_);
				for (Slot& s : slots_)
				{
					if (s.key.load(std::memory_order_relaxed) == host)
					{
						const uint64_t cur = s.word.load(std::memory_order_relaxed);
						const uint64_t next = fn(cur);
						s.word.store(next, std::memory_order_release);
						return true;
					}
				}
				return false;
			}

			// Releases `host`'s slot if present. Returns true if a slot was released.
			bool Remove(const void* host)
			{
				if (!host)
					return false;
				std::lock_guard<std::mutex> lock(writeMutex_);
				for (Slot& s : slots_)
				{
					if (s.key.load(std::memory_order_relaxed) == host)
					{
						s.seq.fetch_add(1u, std::memory_order_acq_rel);
						std::atomic_thread_fence(std::memory_order_release);
						s.key.store(nullptr, std::memory_order_relaxed);
						s.word.store(0u, std::memory_order_relaxed);
						s.seq.fetch_add(1u, std::memory_order_release);
						return true;
					}
				}
				return false;
			}

			// Releases every occupied slot cleanly.
			void Clear()
			{
				std::lock_guard<std::mutex> lock(writeMutex_);
				for (Slot& s : slots_)
				{
					if (s.key.load(std::memory_order_relaxed) != nullptr)
					{
						s.seq.fetch_add(1u, std::memory_order_acq_rel);
						std::atomic_thread_fence(std::memory_order_release);
						s.key.store(nullptr, std::memory_order_relaxed);
						s.word.store(0u, std::memory_order_relaxed);
						s.seq.fetch_add(1u, std::memory_order_release);
					}
				}
			}

			// Occupied slot count (diagnostics / tests).
			size_t Used() const
			{
				std::lock_guard<std::mutex> lock(writeMutex_);
				size_t n = 0;
				for (const Slot& s : slots_)
					if (s.key.load(std::memory_order_relaxed) != nullptr)
						++n;
				return n;
			}

		private:
			struct Slot
			{
				std::atomic<uint64_t> seq{ 0 };            // even = quiescent, odd = key transition
				std::atomic<const void*> key{ nullptr };
				std::atomic<uint64_t> word{ 0 };
			};

			mutable std::mutex writeMutex_;
			std::array<Slot, kSlots> slots_;
		};
	}
}
