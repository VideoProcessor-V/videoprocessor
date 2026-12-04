// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// COR-03 (#822 compliant): lock-free read-side generational slot table for pointer-keyed shared_ptr state.
//
// Design invariants:
// - `Find(key)` is 100% lock-free on inline hits: zero mutex, zero MSVC global `_Shared_ptr_spin_lock`.
//   Each inline slot carries a 64-bit `state` word:
//     * bits 24..63 (40 bits): generation counter, bumped on every publish and every retire
//     * bit  23     ( 1 bit ): kAliveBit (1 while slot holds a live shared_ptr, 0 when idle/retiring)
//     * bits  0..22 (23 bits): active reader pin count
//   Readers pin the slot via CAS while `kAliveBit` is set, re-verify `slot.key == key`, copy `slot.ptr`
//   with a normal shared_ptr refcount bump, and unpin via `fetch_sub(1, release)`.
// - Writers (`GetOrCreate`, `Remove`, `Clear`) serialize under `writeMutex_`. On retire, the writer
//   atomically clears `kAliveBit` and bumps the generation, drains active reader pins to 0, moves out
//   `slot.ptr`, clears `slot.key`, and destroys the removed `shared_ptr<T>` OUTSIDE `writeMutex_` so
//   `~T()` can safely re-enter the table without deadlocking.
// - Overflow beyond `kSlots` spills into a mutex-guarded `std::unordered_map` and increments the
//   visible `OverflowCount()` counter (Rule 4: never silently dropped). When `overflowActive_ == 0`,
//   inline misses return null without ever touching `writeMutex_`.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Vpv
{
	namespace Hub
	{
		template<typename T, size_t kSlots = 32>
		class GenerationalSlotTable
		{
			static_assert(kSlots > 0, "GenerationalSlotTable requires at least one inline slot");

		public:
			GenerationalSlotTable() = default;
			GenerationalSlotTable(const GenerationalSlotTable&) = delete;
			GenerationalSlotTable& operator=(const GenerationalSlotTable&) = delete;

			// Lock-free on inline hits (and on misses when overflow is empty). Returns null if absent or `!key`.
			std::shared_ptr<T> Find(const void* key) const
			{
				if (!key)
					return nullptr;
				for (const Slot& slot : slots_)
				{
					if (slot.key.load(std::memory_order_acquire) != key)
						continue;
					uint64_t st = slot.state.load(std::memory_order_acquire);
					bool pinned = false;
					while ((st & kAliveBit) != 0u)
					{
						if ((st & kReadersMask) == kReadersMask)
						{
							std::this_thread::yield();
							st = slot.state.load(std::memory_order_acquire);
							continue;
						}
						if (slot.state.compare_exchange_weak(st, st + 1u, std::memory_order_acq_rel, std::memory_order_acquire))
						{
							pinned = true;
							break;
						}
					}
					if (!pinned)
						continue;
					std::shared_ptr<T> res;
					if (slot.key.load(std::memory_order_acquire) == key)
						res = slot.ptr;
					slot.state.fetch_sub(1u, std::memory_order_release);
					if (res)
						return res;
				}
				if (overflowActive_.load(std::memory_order_acquire) != 0u)
				{
					std::lock_guard<std::mutex> lock(writeMutex_);
					const auto it = overflow_.find(key);
					if (it != overflow_.end())
						return it->second;
				}
				return nullptr;
			}

			// Returns existing state for `key` (lock-free fast path), or creates and inserts one via `factory()`.
			// Returns nullptr without inserting if `!key` or `factory()` returns nullptr.
			template<typename Factory>
			std::shared_ptr<T> GetOrCreate(const void* key, Factory&& factory)
			{
				if (!key)
					return nullptr;
				if (std::shared_ptr<T> existing = Find(key))
					return existing;
				std::lock_guard<std::mutex> lock(writeMutex_);
				for (const Slot& slot : slots_)
				{
					if ((slot.state.load(std::memory_order_relaxed) & kAliveBit) != 0u
						&& slot.key.load(std::memory_order_relaxed) == key)
						return slot.ptr;
				}
				if (!overflow_.empty())
				{
					const auto it = overflow_.find(key);
					if (it != overflow_.end())
						return it->second;
				}
				std::shared_ptr<T> made = factory();
				if (!made)
					return nullptr;
				for (Slot& slot : slots_)
				{
					const uint64_t st = slot.state.load(std::memory_order_acquire);
					if ((st & (kAliveBit | kReadersMask)) == 0u)
					{
						slot.ptr = made;
						slot.key.store(key, std::memory_order_release);
						slot.state.store((st + kGenInc) | kAliveBit, std::memory_order_release);
						return made;
					}
				}
				overflow_[key] = made;
				overflowActive_.store(overflow_.size(), std::memory_order_release);
				overflowCount_.fetch_add(1u, std::memory_order_release);
				return made;
			}

			// Removes `key` if present and returns its shared_ptr so ~T() always runs outside writeMutex_.
			std::shared_ptr<T> Remove(const void* key)
			{
				if (!key)
					return nullptr;
				std::shared_ptr<T> doomed;
				{
					std::lock_guard<std::mutex> lock(writeMutex_);
					bool foundInline = false;
					for (Slot& slot : slots_)
					{
						if ((slot.state.load(std::memory_order_relaxed) & kAliveBit) != 0u
							&& slot.key.load(std::memory_order_relaxed) == key)
						{
							RetireSlotLocked(slot, doomed);
							foundInline = true;
							break;
						}
					}
					if (!foundInline && !overflow_.empty())
					{
						const auto it = overflow_.find(key);
						if (it != overflow_.end())
						{
							doomed = std::move(it->second);
							overflow_.erase(it);
							overflowActive_.store(overflow_.size(), std::memory_order_release);
						}
					}
				}
				return doomed;
			}

			// Removes every entry and destroys all shared_ptr<T> objects outside writeMutex_.
			void Clear()
			{
				std::vector<std::shared_ptr<T>> doomed;
				{
					std::lock_guard<std::mutex> lock(writeMutex_);
					for (Slot& slot : slots_)
					{
						if ((slot.state.load(std::memory_order_relaxed) & kAliveBit) != 0u)
						{
							std::shared_ptr<T> old;
							RetireSlotLocked(slot, old);
							if (old)
								doomed.push_back(std::move(old));
						}
					}
					if (!overflow_.empty())
					{
						for (auto& kv : overflow_)
						{
							if (kv.second)
								doomed.push_back(std::move(kv.second));
						}
						overflow_.clear();
						overflowActive_.store(0u, std::memory_order_release);
					}
				}
			}

			// Current number of live entries (inline + overflow).
			size_t Size() const
			{
				std::lock_guard<std::mutex> lock(writeMutex_);
				size_t count = overflow_.size();
				for (const Slot& slot : slots_)
				{
					if ((slot.state.load(std::memory_order_relaxed) & kAliveBit) != 0u)
						++count;
				}
				return count;
			}

			size_t InlineCapacity() const { return kSlots; }

			// Cumulative count of entries spilled into the overflow map (Rule 4 visibility).
			uint64_t OverflowCount() const { return overflowCount_.load(std::memory_order_acquire); }

		private:
			static constexpr unsigned kReaderBits = 23u;
			static constexpr uint64_t kReadersMask = (uint64_t(1) << kReaderBits) - 1u;
			static constexpr uint64_t kAliveBit = uint64_t(1) << kReaderBits;
			static constexpr uint64_t kGenInc = uint64_t(1) << (kReaderBits + 1u);

			struct Slot
			{
				std::atomic<const void*> key{ nullptr };
				mutable std::atomic<uint64_t> state{ 0 };   // high 40 bits: gen; bit 23: alive; low 23 bits: reader pins
				std::shared_ptr<T> ptr;
			};

			// Caller holds writeMutex_ and verified (slot.state & kAliveBit) != 0.
			static void RetireSlotLocked(Slot& slot, std::shared_ptr<T>& out)
			{
				// Since bit 23 (kAliveBit) is 1, adding kAliveBit atomically clears bit 23 and carries +1 into
				// the 40-bit generation (bits 24..63) without disturbing active reader pins (bits 0..22).
				slot.state.fetch_add(kAliveBit, std::memory_order_acq_rel);
				while ((slot.state.load(std::memory_order_acquire) & kReadersMask) != 0u)
					std::this_thread::yield();
				out = std::move(slot.ptr);
				slot.key.store(nullptr, std::memory_order_release);
			}

			std::array<Slot, kSlots> slots_;
			mutable std::mutex writeMutex_;
			std::unordered_map<const void*, std::shared_ptr<T>> overflow_;
			std::atomic<size_t> overflowActive_{ 0 };
			std::atomic<uint64_t> overflowCount_{ 0 };
		};
	}
}
