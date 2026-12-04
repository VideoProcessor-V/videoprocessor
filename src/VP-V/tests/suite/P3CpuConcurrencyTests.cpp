// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/FallbackStatus.h>
#include <VP-V/core/hub/CurrentFrame.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/core/hub/GenerationalSlotTable.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace P3CpuConcurrencyTestsNs
{
	inline std::wstring W(const std::string& s)
	{
		return std::wstring(s.begin(), s.end());
	}

	// Encodes (hostIndex, updateSeq) into a non-zero 32-bit switch word with a 12-bit complement
	// checksum so any torn read, zero/unpublished read, or cross-host ABA bleed is caught immediately.
	inline uint32_t PackHostSwitchWord(size_t hostIndex, uint32_t seq)
	{
		const uint32_t tag = static_cast<uint32_t>((hostIndex + 1u) & 0xFFu);
		const uint32_t pay = seq & 0xFFFu;
		const uint32_t chk = (pay ^ (tag * 0x9Du) ^ 0xA5Au) & 0xFFFu;
		return (tag << 24) | (pay << 12) | chk;
	}

	inline bool VerifyHostSwitchWord(uint32_t word, size_t expectedHostIndex)
	{
		const uint32_t expectedTag = static_cast<uint32_t>((expectedHostIndex + 1u) & 0xFFu);
		const uint32_t tag = (word >> 24) & 0xFFu;
		const uint32_t pay = (word >> 12) & 0xFFFu;
		const uint32_t chk = word & 0xFFFu;
		const uint32_t wantChk = (pay ^ (expectedTag * 0x9Du) ^ 0xA5Au) & 0xFFFu;
		return word != 0u && tag == expectedTag && chk == wantChk;
	}

	// RAII cleanup guard (Rule 2): ensures process-wide ExtensionHub and CurrentFrame slots never leak across tests.
	struct HubResetScope
	{
		const void* const* hosts = nullptr;
		size_t hostCount = 0;

		HubResetScope(const void* const* h, size_t n) : hosts(h), hostCount(n)
		{
			Clean();
		}
		~HubResetScope()
		{
			Clean();
		}
		void Clean() const
		{
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			for (size_t i = 0; i < hostCount; ++i)
			{
				if (hosts && hosts[i])
					Vpv::Hub::ForgetCurrentFrame(hosts[i]);
			}
			Vpv::Hub::ResetThisThreadFrameForTesting();
		}
	};

	// ---- Rule 3 Negative Control Baselines (pure std::atomic, zero C++ data-race UB) ----------------

	// Naive slot table that omits tenancy / seqlock re-validation after reading the payload and omits
	// transient-contention retry on key transitions — the exact concurrency hazard COR-10 prevents.
	template <size_t kSlots = 8>
	class NaiveNonTenancySlotTable
	{
	public:
		bool Upsert(const void* host, bool orig, uint32_t bits)
		{
			if (!host)
				return false;
			std::lock_guard<std::mutex> lock(writeMutex_);
			for (size_t i = 0; i < kSlots; ++i)
			{
				if (slots_[i].key.load(std::memory_order_relaxed) == host)
				{
					slots_[i].original.store(orig, std::memory_order_relaxed);
					slots_[i].fixBits.store(bits, std::memory_order_relaxed);
					slots_[i].published.store(true, std::memory_order_relaxed);
					return true;
				}
			}
			for (size_t i = 0; i < kSlots; ++i)
			{
				if (slots_[i].key.load(std::memory_order_relaxed) == nullptr)
				{
					// Buggy order + no seqlock: key becomes visible before payload, and Remove+Reclaim has no tenancy check.
					slots_[i].key.store(host, std::memory_order_relaxed);
					slots_[i].original.store(orig, std::memory_order_relaxed);
					slots_[i].fixBits.store(bits, std::memory_order_relaxed);
					slots_[i].published.store(true, std::memory_order_relaxed);
					return true;
				}
			}
			return false;
		}

		void Remove(const void* host)
		{
			std::lock_guard<std::mutex> lock(writeMutex_);
			for (size_t i = 0; i < kSlots; ++i)
			{
				if (slots_[i].key.load(std::memory_order_relaxed) == host)
				{
					slots_[i].key.store(nullptr, std::memory_order_relaxed);
					slots_[i].published.store(false, std::memory_order_relaxed);
					slots_[i].original.store(false, std::memory_order_relaxed);
					slots_[i].fixBits.store(0u, std::memory_order_relaxed);
					break;
				}
			}
		}

		bool FixSwitchBits(const void* host, uint32_t& outBits) const
		{
			for (size_t i = 0; i < kSlots; ++i)
			{
				if (slots_[i].key.load(std::memory_order_relaxed) == host &&
					slots_[i].published.load(std::memory_order_relaxed))
				{
					std::this_thread::yield();
					outBits = slots_[i].fixBits.load(std::memory_order_relaxed);
					return true;
				}
			}
			return false;
		}

	private:
		struct Slot
		{
			std::atomic<const void*> key{ nullptr };
			std::atomic<bool> original{ false };
			std::atomic<bool> published{ false };
			std::atomic<uint32_t> fixBits{ 0u };
		};
		mutable std::mutex writeMutex_;
		std::array<Slot, kSlots> slots_;
	};

	// Naive multi-field frame record without seqlock version protection.
	struct NaiveNonSeqlockFrameRecord
	{
		std::atomic<int64_t> seq{ -1 };
		std::atomic<int64_t> nextSeq{ -1 };
		std::atomic<int64_t> generation{ 0 };
		std::atomic<uint64_t> serial{ 0 };

		void Write(int64_t s, uint64_t ser)
		{
			seq.store(s, std::memory_order_relaxed);
			if ((s & 31) == 0)
				std::this_thread::yield();
			nextSeq.store(s + 1, std::memory_order_relaxed);
			generation.store(s * 3, std::memory_order_relaxed);
			serial.store(ser, std::memory_order_relaxed);
		}
	};

	// Naive empty-count registry that updates count_ outside mutex_ after publishing,
	// demonstrating the lost-fallback race when entryCount_ is not release-stored under mutex before unlock.
	class NaiveDesyncedFallbackRegistry
	{
	public:
		void EngageWithoutInLockCountSync(const std::string& id, const std::string& reason)
		{
			std::lock_guard<std::mutex> lock(mutex_);
			entries_.push_back({ id, reason });
			// Bug: omits count_.store(entries_.size(), std::memory_order_release) before unlocking mutex_!
		}

		void SyncCountAndReset()
		{
			count_.store(1u, std::memory_order_relaxed);
			{
				std::lock_guard<std::mutex> lock(mutex_);
				entries_.clear();
			}
			count_.store(0u, std::memory_order_relaxed);
		}

		bool EngagedFast(const char* id) const
		{
			if (count_.load(std::memory_order_relaxed) == 0u)
				return false;
			std::lock_guard<std::mutex> lock(mutex_);
			for (const auto& e : entries_)
				if (e.id == id)
					return true;
			return false;
		}

	private:
		mutable std::mutex mutex_;
		std::vector<FallbackStatus::Entry> entries_;
		std::atomic<size_t> count_{ 0u };
	};

	// Alive/poisoned probe object for COR-03 GenerationalSlotTable UAF & ABA tests.
	struct PinProbeObj
	{
		static constexpr uint32_t kAliveMagic = 0xA5A55A5Au;
		static constexpr uint32_t kDeadMagic = 0xDEADDEADu;

		std::atomic<uint32_t> magic{ kAliveMagic };
		const void* hostKey = nullptr;
		uint64_t generationTag = 0;
		std::atomic<uint64_t>* dtorCount = nullptr;
		std::function<void()> onDestroy;

		PinProbeObj(const void* key, uint64_t gen, std::atomic<uint64_t>* dtors, std::function<void()> cb = std::function<void()>())
			: hostKey(key), generationTag(gen), dtorCount(dtors), onDestroy(std::move(cb))
		{
		}

		~PinProbeObj()
		{
			magic.store(kDeadMagic, std::memory_order_release);
			if (dtorCount)
				dtorCount->fetch_add(1u, std::memory_order_acq_rel);
			if (onDestroy)
				onDestroy();
		}
	};

	constexpr uint32_t PinProbeObj::kAliveMagic;
	constexpr uint32_t PinProbeObj::kDeadMagic;

	// Safe pool-backed unpinned baseline (models the #822-rejected raw/unpinned pointer cache without heap UB):
	// retiring an entry poisons its magic to 0xDEADDEADu immediately without draining active readers.
	class NaiveUnpinnedPoolTable
	{
	public:
		struct Node
		{
			std::atomic<uint32_t> magic{ PinProbeObj::kDeadMagic };
			std::atomic<const void*> hostKey{ nullptr };
		};

		Node* GetOrCreate(const void* key)
		{
			std::lock_guard<std::mutex> lock(mutex_);
			for (size_t i = 0; i < slots_.size(); ++i)
			{
				if (slotKeys_[i].load(std::memory_order_relaxed) == key)
					return &pool_[slotIdx_[i].load(std::memory_order_relaxed)];
			}
			for (size_t i = 0; i < slots_.size(); ++i)
			{
				if (slotKeys_[i].load(std::memory_order_relaxed) == nullptr)
				{
					const size_t idx = cursor_++ % pool_.size();
					pool_[idx].hostKey.store(key, std::memory_order_relaxed);
					pool_[idx].magic.store(PinProbeObj::kAliveMagic, std::memory_order_release);
					slotIdx_[i].store(idx, std::memory_order_relaxed);
					slotKeys_[i].store(key, std::memory_order_release);
					return &pool_[idx];
				}
			}
			return nullptr;
		}

		void Remove(const void* key)
		{
			std::lock_guard<std::mutex> lock(mutex_);
			for (size_t i = 0; i < slots_.size(); ++i)
			{
				if (slotKeys_[i].load(std::memory_order_relaxed) == key)
				{
					const size_t idx = slotIdx_[i].load(std::memory_order_relaxed);
					slotKeys_[i].store(nullptr, std::memory_order_relaxed);
					// Retires backing object immediately while unpinned reader still holds Node*!
					pool_[idx].magic.store(PinProbeObj::kDeadMagic, std::memory_order_relaxed);
					break;
				}
			}
		}

		const Node* FindUnpinned(const void* key) const
		{
			for (size_t i = 0; i < slots_.size(); ++i)
			{
				if (slotKeys_[i].load(std::memory_order_acquire) == key)
				{
					const Node* n = &pool_[slotIdx_[i].load(std::memory_order_relaxed)];
					std::this_thread::yield();
					return n;
				}
			}
			return nullptr;
		}

	private:
		mutable std::mutex mutex_;
		std::array<Node, 64> pool_;
		std::array<std::atomic<const void*>, 16> slotKeys_{};
		std::array<std::atomic<size_t>, 16> slotIdx_{};
		size_t cursor_ = 0;
		std::array<int, 16> slots_{};
	};

	// =================================================================================================
	// Suite 1: COR-10 — ExtensionHub / HostAtomicWordSlots & CurrentFrame lock-free reads
	// =================================================================================================
	TEST_CLASS(P3ExtensionHubConcurrencyTests)
	{
	public:
		TEST_METHOD(PathwayTableBoundedSixteenSlotRefusalAndCleanReset)
		{
			namespace RE = RendererExtension;
			int hostTags[20] = {};
			const void* hostPtrs[20] = {};
			for (size_t i = 0; i < 20; ++i)
				hostPtrs[i] = &hostTags[i];
			HubResetScope resetGuard(hostPtrs, 20);

			Vpv::Hub::ExtensionHub& hub = Vpv::Hub::ExtensionHub::Instance();
			Assert::AreEqual(uint32_t(0), hub.PathwayRefusals());
			Assert::IsFalse(hub.OriginalPathway(nullptr));
			Assert::IsFalse(hub.NoteOriginalPathway(nullptr, true));
			Assert::IsFalse(hub.NoteFixSwitches(nullptr, 0x1234u));
			uint32_t dummyBits = 0xDEADBEEFu;
			Assert::IsFalse(hub.FixSwitchBits(nullptr, dummyBits));

			// Fill all 16 inline pathway slots.
			for (size_t i = 0; i < 16; ++i)
			{
				const bool wantOrig = (i % 2u) == 0u;
				const uint32_t wantBits = PackHostSwitchWord(i, static_cast<uint32_t>(i + 10u));
				Assert::IsTrue(hub.NoteOriginalPathway(hostPtrs[i], wantOrig));
				Assert::IsTrue(hub.NoteFixSwitches(hostPtrs[i], wantBits));
			}
			Assert::AreEqual(uint32_t(0), hub.PathwayRefusals(), L"16 distinct hosts must fit with zero refusals");

			// Updating existing hosts in-place must never allocate a new slot or increment PathwayRefusals.
			for (size_t i = 0; i < 16; ++i)
			{
				const bool wantOrig = (i % 3u) == 0u;
				const uint32_t wantBits = PackHostSwitchWord(i, static_cast<uint32_t>(i + 99u));
				Assert::IsTrue(hub.NoteOriginalPathway(hostPtrs[i], wantOrig));
				Assert::IsTrue(hub.NoteFixSwitches(hostPtrs[i], wantBits));
				Assert::AreEqual(wantOrig, hub.OriginalPathway(hostPtrs[i]));
				uint32_t gotBits = 0u;
				Assert::IsTrue(hub.FixSwitchBits(hostPtrs[i], gotBits));
				Assert::AreEqual(wantBits, gotBits);
			}
			Assert::AreEqual(uint32_t(0), hub.PathwayRefusals());

			// 17th host: NoteOriginalPathway returns false; NoteFixSwitches returns false AND visibly increments PathwayRefusals (Rule 4).
			Assert::IsFalse(hub.NoteOriginalPathway(hostPtrs[16], true));
			Assert::IsFalse(hub.NoteFixSwitches(hostPtrs[16], PackHostSwitchWord(16, 1u)));
			Assert::AreEqual(uint32_t(1), hub.PathwayRefusals(), L"17th host NoteFixSwitches refusal must be visibly counted");

			// SettingsApplied lifecycle on 17th host must also visibly increment PathwayRefusals.
			RE::LifecycleFacts settingsFacts;
			settingsFacts.host = hostPtrs[17];
			settingsFacts.kind = RE::Lifecycle::SettingsApplied;
			settingsFacts.code = 1;
			hub.OnLifecycle(settingsFacts);
			Assert::AreEqual(uint32_t(2), hub.PathwayRefusals(), L"17th host SettingsApplied refusal must be visibly counted");
			Assert::IsFalse(hub.OriginalPathway(hostPtrs[16]));
			Assert::IsFalse(hub.FixSwitchBits(hostPtrs[16], dummyBits));

			// Releasing one live host frees its slot so the 17th host can now claim it cleanly.
			RE::LifecycleFacts relFacts;
			relFacts.host = hostPtrs[5];
			relFacts.kind = RE::Lifecycle::Shutdown;
			hub.OnLifecycle(relFacts);
			Assert::IsFalse(hub.OriginalPathway(hostPtrs[5]));
			Assert::IsFalse(hub.FixSwitchBits(hostPtrs[5], dummyBits));

			const uint32_t host16Bits = PackHostSwitchWord(16, 77u);
			Assert::IsTrue(hub.NoteOriginalPathway(hostPtrs[16], true));
			Assert::IsTrue(hub.NoteFixSwitches(hostPtrs[16], host16Bits));
			Assert::IsTrue(hub.OriginalPathway(hostPtrs[16]));
			uint32_t read16 = 0u;
			Assert::IsTrue(hub.FixSwitchBits(hostPtrs[16], read16));
			Assert::AreEqual(host16Bits, read16);

			// ResetModulesForTesting clears every slot and resets PathwayRefusals to 0.
			hub.ResetModulesForTesting();
			Assert::AreEqual(uint32_t(0), hub.PathwayRefusals());
			for (size_t i = 0; i < 18; ++i)
			{
				Assert::IsFalse(hub.OriginalPathway(hostPtrs[i]));
				Assert::IsFalse(hub.FixSwitchBits(hostPtrs[i], read16));
			}
		}

		TEST_METHOD(PathwayAndFixSwitchesTenQuietAndTenContentionWithNegativeControl)
		{
			namespace RE = RendererExtension;
			// 2 continuously-pinned Original=true hosts + 12 ABA-churning hosts = 14 <= 16 inline slots.
			static constexpr size_t kPinnedHosts = 2;
			static constexpr size_t kChurnHosts = 12;
			static constexpr size_t kTotalHosts = kPinnedHosts + kChurnHosts;

			int hostStorage[kTotalHosts] = {};
			const void* hosts[kTotalHosts] = {};
			for (size_t i = 0; i < kTotalHosts; ++i)
				hosts[i] = &hostStorage[i];
			HubResetScope resetGuard(hosts, kTotalHosts);
			Vpv::Hub::ExtensionHub& hub = Vpv::Hub::ExtensionHub::Instance();

			// ---- Mandatory In-Test Negative Control (Rule 3): prove the ABA / torn-slot hazard is real ----
			{
				NaiveNonTenancySlotTable<4> naive;
				std::atomic<bool> stopNaive{ false };
				std::atomic<bool> naiveHazardCaught{ false };

				std::thread naiveWriterA([&]() {
					uint32_t seq = 1u;
					while (!stopNaive.load(std::memory_order_relaxed) && !naiveHazardCaught.load(std::memory_order_relaxed))
					{
						naive.Upsert(hosts[2], true, PackHostSwitchWord(2, seq));
						naive.Remove(hosts[2]);
						naive.Upsert(hosts[3], false, PackHostSwitchWord(3, seq));
						naive.Remove(hosts[3]);
						++seq;
					}
				});
				std::thread naiveWriterB([&]() {
					uint32_t seq = 100u;
					while (!stopNaive.load(std::memory_order_relaxed) && !naiveHazardCaught.load(std::memory_order_relaxed))
					{
						naive.Upsert(hosts[4], true, PackHostSwitchWord(4, seq));
						naive.Remove(hosts[4]);
						naive.Upsert(hosts[2], false, PackHostSwitchWord(2, seq));
						naive.Remove(hosts[2]);
						++seq;
					}
				});
				std::thread naiveReader([&]() {
					for (int iter = 0; iter < 200000 && !naiveHazardCaught.load(std::memory_order_relaxed); ++iter)
					{
						uint32_t bits = 0u;
						if (naive.FixSwitchBits(hosts[2], bits) && !VerifyHostSwitchWord(bits, 2))
							naiveHazardCaught.store(true, std::memory_order_release);
						if (naive.FixSwitchBits(hosts[3], bits) && !VerifyHostSwitchWord(bits, 3))
							naiveHazardCaught.store(true, std::memory_order_release);
					}
					stopNaive.store(true, std::memory_order_release);
				});

				naiveReader.join();
				stopNaive.store(true, std::memory_order_release);
				naiveWriterA.join();
				naiveWriterB.join();
				Assert::IsTrue(naiveHazardCaught.load(std::memory_order_acquire),
					L"Negative control failed: naive non-tenancy slot table must exhibit cross-host ABA / zero-payload reads");
			}

			// ---- 10x Quiet Runs (single-writer/single-reader + deterministic same-address recreate) ----
			for (int quietPass = 0; quietPass < 10; ++quietPass)
			{
				hub.ResetModulesForTesting();
				for (size_t p = 0; p < kPinnedHosts; ++p)
				{
					Assert::IsTrue(hub.NoteOriginalPathway(hosts[p], true));
					Assert::IsTrue(hub.NoteFixSwitches(hosts[p], PackHostSwitchWord(p, 1u)));
				}

				std::atomic<bool> doneQuiet{ false };
				std::atomic<uint64_t> quietViolations{ 0u };

				std::thread reader([&]() {
					while (!doneQuiet.load(std::memory_order_acquire))
					{
						for (size_t p = 0; p < kPinnedHosts; ++p)
						{
							if (!hub.OriginalPathway(hosts[p]))
								quietViolations.fetch_add(1u, std::memory_order_relaxed);
							uint32_t bits = 0u;
							if (!hub.FixSwitchBits(hosts[p], bits) || !VerifyHostSwitchWord(bits, p))
								quietViolations.fetch_add(1u, std::memory_order_relaxed);
						}
						for (size_t c = kPinnedHosts; c < kTotalHosts; ++c)
						{
							uint32_t bits = 0u;
							if (hub.FixSwitchBits(hosts[c], bits) && !VerifyHostSwitchWord(bits, c))
								quietViolations.fetch_add(1u, std::memory_order_relaxed);
						}
					}
				});

				for (uint32_t iter = 1u; iter <= 400u; ++iter)
				{
					for (size_t p = 0; p < kPinnedHosts; ++p)
						Assert::IsTrue(hub.NoteFixSwitches(hosts[p], PackHostSwitchWord(p, iter)));

					const size_t c = kPinnedHosts + (iter % kChurnHosts);
					Assert::IsTrue(hub.NoteOriginalPathway(hosts[c], (iter & 1u) != 0u));
					Assert::IsTrue(hub.NoteFixSwitches(hosts[c], PackHostSwitchWord(c, iter)));

					RE::LifecycleFacts rel;
					rel.host = hosts[c];
					rel.kind = (iter & 1u) ? RE::Lifecycle::Shutdown : RE::Lifecycle::GpuReleased;
					hub.OnLifecycle(rel);

					// Same-address recreate immediately after release must start clean before re-note.
					Assert::IsFalse(hub.OriginalPathway(hosts[c]));
					uint32_t afterRel = 0u;
					Assert::IsFalse(hub.FixSwitchBits(hosts[c], afterRel));

					Assert::IsTrue(hub.NoteOriginalPathway(hosts[c], true));
					Assert::IsTrue(hub.NoteFixSwitches(hosts[c], PackHostSwitchWord(c, iter + 1000u)));
				}

				doneQuiet.store(true, std::memory_order_release);
				reader.join();
				Assert::AreEqual(uint64_t(0), quietViolations.load(std::memory_order_relaxed),
					W("COR-10 quiet pass " + std::to_string(quietPass) + " observed torn or spurious pathway read").c_str());
				Assert::AreEqual(uint32_t(0), hub.PathwayRefusals());
			}

			// ---- 10x Heavy Multi-Thread Contention Runs (3 writers + 4 readers hammering ABA & pinned slots) ----
			for (int loadPass = 0; loadPass < 10; ++loadPass)
			{
				hub.ResetModulesForTesting();
				for (size_t p = 0; p < kPinnedHosts; ++p)
				{
					Assert::IsTrue(hub.NoteOriginalPathway(hosts[p], true));
					Assert::IsTrue(hub.NoteFixSwitches(hosts[p], PackHostSwitchWord(p, 1u)));
				}

				std::atomic<bool> startFlag{ false };
				std::atomic<bool> stopFlag{ false };
				std::atomic<uint64_t> spuriousPinnedFalse{ 0u };
				std::atomic<uint64_t> tornOrCrossHostBits{ 0u };

				// Writer 0: continuously rewrites fixBits on pinned Original=true hosts without ever turning Original off.
				std::thread pinnedWriter([&]() {
					while (!startFlag.load(std::memory_order_acquire))
						std::this_thread::yield();
					uint32_t seq = 2u;
					while (!stopFlag.load(std::memory_order_relaxed))
					{
						for (size_t p = 0; p < kPinnedHosts; ++p)
						{
							hub.NoteFixSwitches(hosts[p], PackHostSwitchWord(p, seq));
							hub.NoteOriginalPathway(hosts[p], true);
						}
						++seq;
					}
				});

				// Writers 1 & 2: rapidly add, update, lifecycle-release, and ABA-reclaim sibling slots across 12 hosts.
				auto churnWriterFn = [&](size_t firstIdx, size_t endIdx, uint32_t seed) {
					while (!startFlag.load(std::memory_order_acquire))
						std::this_thread::yield();
					for (uint32_t iter = 1u; iter <= 1500u; ++iter)
					{
						for (size_t h = firstIdx; h < endIdx; ++h)
						{
							const uint32_t word = PackHostSwitchWord(h, seed + iter);
							hub.NoteOriginalPathway(hosts[h], ((iter + h) & 1u) != 0u);
							hub.NoteFixSwitches(hosts[h], word);
							if (((iter + h) & 3u) == 0u)
							{
								RE::LifecycleFacts rel;
								rel.host = hosts[h];
								rel.kind = (iter & 1u) ? RE::Lifecycle::GpuReleased : RE::Lifecycle::Shutdown;
								hub.OnLifecycle(rel);
								// Immediate same-address recreate on half the releases.
								if ((iter & 4u) != 0u)
								{
									hub.NoteFixSwitches(hosts[h], PackHostSwitchWord(h, seed + iter + 500u));
									hub.NoteOriginalPathway(hosts[h], true);
								}
							}
						}
					}
				};

				std::thread churnWriterA(churnWriterFn, kPinnedHosts, kPinnedHosts + 6, 100u);
				std::thread churnWriterB(churnWriterFn, kPinnedHosts + 6, kTotalHosts, 900u);

				std::vector<std::thread> readers;
				for (int r = 0; r < 4; ++r)
				{
					readers.emplace_back([&, r]() {
						while (!startFlag.load(std::memory_order_acquire))
							std::this_thread::yield();
						uint64_t loop = 0u;
						while (!stopFlag.load(std::memory_order_acquire))
						{
							// Pinned hosts MUST NEVER spuriously return OriginalPathway == false (#822 precondition).
							for (size_t p = 0; p < kPinnedHosts; ++p)
							{
								if (!hub.OriginalPathway(hosts[p]))
									spuriousPinnedFalse.fetch_add(1u, std::memory_order_relaxed);
								uint32_t bits = 0u;
								if (!hub.FixSwitchBits(hosts[p], bits) || !VerifyHostSwitchWord(bits, p))
									tornOrCrossHostBits.fetch_add(1u, std::memory_order_relaxed);
							}
							// Churning hosts MUST NEVER return another host's bits or torn/unpublished bits.
							const size_t c = kPinnedHosts + ((loop + static_cast<uint64_t>(r) * 3u) % kChurnHosts);
							uint32_t cBits = 0u;
							if (hub.FixSwitchBits(hosts[c], cBits) && !VerifyHostSwitchWord(cBits, c))
								tornOrCrossHostBits.fetch_add(1u, std::memory_order_relaxed);
							++loop;
						}
					});
				}

				startFlag.store(true, std::memory_order_release);
				churnWriterA.join();
				churnWriterB.join();
				stopFlag.store(true, std::memory_order_release);
				pinnedWriter.join();
				for (auto& t : readers)
					t.join();

				Assert::AreEqual(uint64_t(0), spuriousPinnedFalse.load(std::memory_order_relaxed),
					W("COR-10 contention pass " + std::to_string(loadPass) + ": OriginalPathway spuriously returned false").c_str());
				Assert::AreEqual(uint64_t(0), tornOrCrossHostBits.load(std::memory_order_relaxed),
					W("COR-10 contention pass " + std::to_string(loadPass) + ": FixSwitchBits returned torn or ABA cross-host word").c_str());
				Assert::AreEqual(uint32_t(0), hub.PathwayRefusals());
			}
		}

		TEST_METHOD(CurrentFrameSeqlockTenQuietAndTenContentionWithNegativeControl)
		{
			namespace RE = RendererExtension;
			int hostTags[8] = {};
			const void* hosts[8] = {};
			for (size_t i = 0; i < 8; ++i)
				hosts[i] = &hostTags[i];
			HubResetScope resetGuard(hosts, 8);

			// ---- Mandatory In-Test Negative Control (Rule 3): non-seqlock frame fields tear under contention ----
			{
				NaiveNonSeqlockFrameRecord naiveRec;
				std::atomic<bool> stopNaive{ false };
				std::atomic<bool> tearObserved{ false };

				std::thread writer([&]() {
					for (int64_t s = 1; s <= 300000 && !tearObserved.load(std::memory_order_relaxed); ++s)
						naiveRec.Write(s, static_cast<uint64_t>(s));
					stopNaive.store(true, std::memory_order_release);
				});
				std::thread reader([&]() {
					while (!stopNaive.load(std::memory_order_acquire) && !tearObserved.load(std::memory_order_relaxed))
					{
						const int64_t seq = naiveRec.seq.load(std::memory_order_relaxed);
						const int64_t nextSeq = naiveRec.nextSeq.load(std::memory_order_relaxed);
						const int64_t gen = naiveRec.generation.load(std::memory_order_relaxed);
						const uint64_t ser = naiveRec.serial.load(std::memory_order_relaxed);
						if (seq > 0 && ser > 0 && (nextSeq != seq + 1 || gen != seq * 3 || ser != static_cast<uint64_t>(seq)))
							tearObserved.store(true, std::memory_order_release);
					}
				});

				writer.join();
				reader.join();
				Assert::IsTrue(tearObserved.load(std::memory_order_acquire),
					L"Negative control failed: non-seqlock multi-field CurrentFrame baseline must observe torn fields");
			}

			auto verifyEntranceSnapshot = [](const Vpv::Hub::CurrentFrame& cf, const void* expectedHost, size_t expectedHostIdx) -> bool {
				if (!cf.Valid())
					return cf.host == nullptr && cf.seq == -1;
				return cf.host == expectedHost &&
					cf.seq >= 1 &&
					(cf.seq % 10) == static_cast<int64_t>(expectedHostIdx) &&
					cf.nextSeq == cf.seq + 1 &&
					cf.generation == cf.seq * 3 &&
					cf.phase == RE::FramePhase::Entrance;
			};

			auto verifyLifecycleSnapshot = [](const Vpv::Hub::CurrentFrame& cf, const void* expectedHost) -> bool {
				if (!cf.Valid())
					return cf.host == nullptr && cf.seq == -1;
				if (cf.host != expectedHost || cf.seq < 1 || cf.serial != static_cast<uint64_t>(cf.seq))
					return false;
				if (cf.phase == RE::FramePhase::Begin)
					return cf.nextSeq == -1 && cf.generation == (cf.seq - 1) * 3;
				if (cf.phase == RE::FramePhase::Entrance)
					return cf.nextSeq == cf.seq + 1 && cf.generation == cf.seq * 3;
				return false;
			};

			// ---- 10x Quiet Runs ----
			for (int quietPass = 0; quietPass < 10; ++quietPass)
			{
				resetGuard.Clean();
				std::atomic<bool> done{ false };
				std::atomic<uint64_t> tears{ 0u };

				std::thread reader([&]() {
					while (!done.load(std::memory_order_acquire))
					{
						if (!verifyEntranceSnapshot(Vpv::Hub::CurrentFrameOf(hosts[0]), hosts[0], 0u))
							tears.fetch_add(1u, std::memory_order_relaxed);
						if (!verifyEntranceSnapshot(Vpv::Hub::CurrentFrameOf(hosts[2]), hosts[2], 2u))
							tears.fetch_add(1u, std::memory_order_relaxed);
						if (!verifyLifecycleSnapshot(Vpv::Hub::CurrentFrameOf(hosts[1]), hosts[1]))
							tears.fetch_add(1u, std::memory_order_relaxed);
					}
				});

				for (int64_t s = 1; s <= 600; ++s)
				{
					const size_t hIdx = (s & 1) ? 0u : 2u;
					const int64_t encodedSeq = s * 10 + static_cast<int64_t>(hIdx);
					RE::FrameContext c0;
					c0.host = hosts[hIdx];
					c0.phase = RE::FramePhase::Entrance;
					c0.seq = encodedSeq;
					c0.nextSeq = encodedSeq + 1;
					c0.generation = encodedSeq * 3;
					Vpv::Hub::RecordCurrentFrame(c0);
					if ((s % 75) == 0)
						Vpv::Hub::ForgetCurrentFrame(hosts[hIdx]);
				}
				Vpv::Hub::ResetThisThreadFrameForTesting();

				int64_t localSeq = 1;
				for (int step = 1; step <= 600; ++step)
				{
					RE::FrameContext cb;
					cb.host = hosts[1];
					cb.phase = RE::FramePhase::Begin;
					cb.seq = localSeq;
					Vpv::Hub::RecordCurrentFrame(cb);

					RE::FrameContext ce;
					ce.host = hosts[1];
					ce.phase = RE::FramePhase::Entrance;
					ce.seq = localSeq;
					ce.nextSeq = localSeq + 1;
					ce.generation = localSeq * 3;
					Vpv::Hub::RecordCurrentFrame(ce);

					++localSeq;
					if ((step % 64) == 0)
					{
						Vpv::Hub::ForgetCurrentFrame(hosts[1]);
						Assert::IsFalse(Vpv::Hub::CurrentFrameOf(hosts[1]).Valid());
						Assert::IsFalse(Vpv::Hub::ThisThreadFrame().Valid());
						localSeq = 1;
					}
				}

				done.store(true, std::memory_order_release);
				reader.join();
				Assert::AreEqual(uint64_t(0), tears.load(std::memory_order_relaxed),
					W("CurrentFrame quiet pass " + std::to_string(quietPass) + " observed torn snapshot").c_str());
			}

			// ---- 10x Heavy Multi-Thread Contention Runs ----
			for (int loadPass = 0; loadPass < 10; ++loadPass)
			{
				resetGuard.Clean();
				std::atomic<bool> startFlag{ false };
				std::atomic<bool> stopFlag{ false };
				std::atomic<uint64_t> tears{ 0u };

				// Writer A: continuous Entrance updates + periodic ForgetCurrentFrame on hosts[0..2].
				std::thread entranceWriter([&]() {
					while (!startFlag.load(std::memory_order_acquire))
						std::this_thread::yield();
					for (int64_t iter = 1; iter <= 3000; ++iter)
					{
						const size_t hIdx = static_cast<size_t>(iter % 3);
						const int64_t seq = iter * 10 + static_cast<int64_t>(hIdx);
						RE::FrameContext c;
						c.host = hosts[hIdx];
						c.phase = RE::FramePhase::Entrance;
						c.seq = seq;
						c.nextSeq = seq + 1;
						c.generation = seq * 3;
						Vpv::Hub::RecordCurrentFrame(c);
						if ((iter % 37) == 0)
							Vpv::Hub::ForgetCurrentFrame(hosts[hIdx]);
					}
					Vpv::Hub::ResetThisThreadFrameForTesting();
				});

				// Writer B: dedicated render thread for hosts[3] exercising Begin(serial++) + Entrance + ForgetCurrentFrame.
				std::thread lifecycleWriter([&]() {
					while (!startFlag.load(std::memory_order_acquire))
						std::this_thread::yield();
					int64_t seq = 1;
					for (int iter = 1; iter <= 2500; ++iter)
					{
						RE::FrameContext cb;
						cb.host = hosts[3];
						cb.phase = RE::FramePhase::Begin;
						cb.seq = seq;
						Vpv::Hub::RecordCurrentFrame(cb);

						RE::FrameContext ce;
						ce.host = hosts[3];
						ce.phase = RE::FramePhase::Entrance;
						ce.seq = seq;
						ce.nextSeq = seq + 1;
						ce.generation = seq * 3;
						Vpv::Hub::RecordCurrentFrame(ce);

						++seq;
						if ((iter % 50) == 0)
						{
							Vpv::Hub::ForgetCurrentFrame(hosts[3]);
							seq = 1;
						}
					}
					Vpv::Hub::ResetThisThreadFrameForTesting();
				});

				std::vector<std::thread> readers;
				for (int r = 0; r < 4; ++r)
				{
					readers.emplace_back([&]() {
						while (!startFlag.load(std::memory_order_acquire))
							std::this_thread::yield();
						while (!stopFlag.load(std::memory_order_acquire))
						{
							for (size_t hIdx = 0; hIdx < 3; ++hIdx)
							{
								if (!verifyEntranceSnapshot(Vpv::Hub::CurrentFrameOf(hosts[hIdx]), hosts[hIdx], hIdx))
									tears.fetch_add(1u, std::memory_order_relaxed);
							}
							if (!verifyLifecycleSnapshot(Vpv::Hub::CurrentFrameOf(hosts[3]), hosts[3]))
								tears.fetch_add(1u, std::memory_order_relaxed);
						}
					});
				}

				startFlag.store(true, std::memory_order_release);
				entranceWriter.join();
				lifecycleWriter.join();
				stopFlag.store(true, std::memory_order_release);
				for (auto& t : readers)
					t.join();

				Assert::AreEqual(uint64_t(0), tears.load(std::memory_order_relaxed),
					W("CurrentFrame contention pass " + std::to_string(loadPass) + " observed torn snapshot").c_str());
			}
		}
	};

	// =================================================================================================
	// Suite 2: COR-09 — FallbackStatus::Registry acquire/release lock-free empty fast path
	// =================================================================================================
	TEST_CLASS(P3FallbackRegistryConcurrencyTests)
	{
	public:
		TEST_METHOD(EmptyFastPathOverloadsPreserveCapacityAndVisibility)
		{
			FallbackStatus::Registry reg;
			const char* const rawLongId = "early upload render-thread frames";
			const std::string strLongId(rawLongId);
			const std::string noneHeading = std::string(FallbackStatus::kHeading) + FallbackStatus::kNone;

			Assert::IsTrue(reg.Empty());
			Assert::IsFalse(reg.Engaged(rawLongId));
			Assert::IsFalse(reg.Engaged(strLongId));
			Assert::IsFalse(reg.Release(rawLongId));
			Assert::IsFalse(reg.Release(strLongId));
			Assert::IsFalse(reg.Engaged(static_cast<const char*>(nullptr)));
			Assert::IsFalse(reg.Release(static_cast<const char*>(nullptr)));
			Assert::IsTrue(reg.Entries().empty());
			Assert::AreEqual(noneHeading, reg.Heading());

			// EntriesInto on empty registry MUST clear stale items while preserving pre-reserved capacity.
			std::vector<FallbackStatus::Entry> out;
			out.reserve(24);
			out.push_back({ "stale-entry", "stale-reason" });
			const size_t capBefore = out.capacity();
			Assert::IsTrue(capBefore >= 24);
			reg.EntriesInto(out);
			Assert::IsTrue(out.empty(), L"EntriesInto on empty fast path must clear stale elements");
			Assert::AreEqual(capBefore, out.capacity(), L"EntriesInto on empty fast path must preserve out.capacity()");

			// Engage -> update reason -> second entry -> partial release -> full release -> Clear().
			Assert::IsTrue(reg.Engage(strLongId, "session fallback v1"));
			Assert::IsFalse(reg.Empty());
			Assert::IsTrue(reg.Engaged(rawLongId));
			Assert::IsTrue(reg.Engaged(strLongId));
			Assert::IsFalse(reg.Engage(strLongId, "session fallback v1"), L"identical re-engage must return false");
			Assert::IsTrue(reg.Engage(strLongId, "session fallback v2"), L"updated reason must return true");

			Assert::IsTrue(reg.Engage("deband", "not applied; native frame kept"));
			reg.EntriesInto(out);
			Assert::AreEqual(size_t(2), out.size());
			Assert::AreEqual(capBefore, out.capacity());
			Assert::AreEqual(strLongId, out[0].id);
			Assert::AreEqual(std::string("session fallback v2"), out[0].reason);
			Assert::AreEqual(std::string("deband"), out[1].id);

			Assert::IsTrue(reg.Release(rawLongId));
			Assert::IsFalse(reg.Release(rawLongId));
			Assert::IsFalse(reg.Engaged(rawLongId));
			Assert::IsFalse(reg.Empty(), L"registry still holds second entry");
			Assert::IsTrue(reg.Engaged("deband"));

			Assert::IsTrue(reg.Release(std::string("deband")));
			Assert::IsTrue(reg.Empty());
			Assert::AreEqual(noneHeading, reg.Heading());
			reg.EntriesInto(out);
			Assert::IsTrue(out.empty());
			Assert::AreEqual(capBefore, out.capacity());

			// Clear() must also atomically publish empty state and preserve capacity on subsequent EntriesInto.
			Assert::IsTrue(reg.Engage("id1", "r1"));
			Assert::IsTrue(reg.Engage("id2", "r2"));
			Assert::IsFalse(reg.Empty());
			reg.Clear();
			Assert::IsTrue(reg.Empty());
			Assert::IsFalse(reg.Engaged("id1"));
			Assert::IsFalse(reg.Engaged(std::string("id2")));
			Assert::AreEqual(noneHeading, reg.Heading());
			reg.EntriesInto(out);
			Assert::IsTrue(out.empty());
			Assert::AreEqual(capBefore, out.capacity());
		}

		TEST_METHOD(AcquireReleaseVisibilityAndChaosTenQuietAndTenContention)
		{
			const std::string noneHeading = std::string(FallbackStatus::kHeading) + FallbackStatus::kNone;

			// ---- Mandatory In-Test Negative Control (Rule 3): desynchronized count loses active fallbacks ----
			{
				NaiveDesyncedFallbackRegistry broken;
				std::atomic<uint64_t> pubStep{ 0u };
				std::atomic<uint64_t> ackStep{ 0u };
				std::atomic<bool> lostFallbackObserved{ false };

				std::thread prod([&]() {
					for (uint64_t c = 1u; c <= 64u && !lostFallbackObserved.load(std::memory_order_acquire); ++c)
					{
						broken.EngageWithoutInLockCountSync("idA", "reasonA");
						pubStep.store(c, std::memory_order_release);
						while (ackStep.load(std::memory_order_acquire) != c)
							std::this_thread::yield();
						broken.SyncCountAndReset();
					}
					pubStep.store(UINT64_MAX, std::memory_order_release);
				});

				std::thread cons([&]() {
					uint64_t next = 1u;
					while (true)
					{
						const uint64_t s = pubStep.load(std::memory_order_acquire);
						if (s == UINT64_MAX)
							break;
						if (s == next)
						{
							if (!broken.EngagedFast("idA"))
								lostFallbackObserved.store(true, std::memory_order_release);
							ackStep.store(next, std::memory_order_release);
							++next;
						}
					}
				});

				prod.join();
				cons.join();
				Assert::IsTrue(lostFallbackObserved.load(std::memory_order_acquire),
					L"Negative control failed: desynchronized count fast path must lose fallback visibility");
			}

			auto runHandshakePass = [&](bool withContention, int passIndex) {
				FallbackStatus::Registry handshakeReg;
				FallbackStatus::Registry chaosReg;

				std::atomic<uint64_t> phase{ 0u };
				std::atomic<uint64_t> ack{ 0u };
				std::atomic<bool> stopBg{ false };
				std::atomic<uint64_t> violations{ 0u };

				const uint64_t cycles = withContention ? 350u : 250u;

				std::vector<std::thread> bgThreads;
				if (withContention)
				{
					// 2 threads hammering read/no-op Release on handshakeReg while Producer/Consumer verify strict visibility.
					for (int b = 0; b < 2; ++b)
					{
						bgThreads.emplace_back([&]() {
							std::vector<FallbackStatus::Entry> localBuf;
							localBuf.reserve(8);
							const size_t initCap = localBuf.capacity();
							while (!stopBg.load(std::memory_order_acquire))
							{
								// Releasing a never-engaged SSO-overflow ID must never disturb "idA".
								if (handshakeReg.Release("never_engaged_long_fallback_identifier_probe"))
									violations.fetch_add(1u, std::memory_order_relaxed);
								handshakeReg.EntriesInto(localBuf);
								if (localBuf.capacity() < initCap)
									violations.fetch_add(1u, std::memory_order_relaxed);
								const std::string h = handshakeReg.Heading();
								if (h.find(FallbackStatus::kHeading) != 0u)
									violations.fetch_add(1u, std::memory_order_relaxed);
							}
						});
					}

					// 2 chaos writers + 2 chaos readers hammering concurrent Engage/Release/Clear across 6 IDs on chaosReg.
					for (int w = 0; w < 2; ++w)
					{
						bgThreads.emplace_back([&, w]() {
							static const char* const kIds[6] = {
								"alpha_fallback_long_name_0", "alpha_fallback_long_name_1", "alpha_fallback_long_name_2",
								"alpha_fallback_long_name_3", "alpha_fallback_long_name_4", "alpha_fallback_long_name_5"
							};
							uint32_t step = 1u;
							while (!stopBg.load(std::memory_order_relaxed))
							{
								const size_t idx = (step + static_cast<uint32_t>(w) * 3u) % 6u;
								const std::string reason = "active degrade path #" + std::to_string((step % 17u) + 100u);
								chaosReg.Engage(kIds[idx], reason);
								if ((step % 3u) == 0u)
									chaosReg.Release(kIds[(idx + 1u) % 6u]);
								if ((step % 5u) == 0u)
									chaosReg.Release(std::string(kIds[(idx + 2u) % 6u]));
								if ((step % 29u) == 0u)
									chaosReg.Clear();
								++step;
							}
						});
					}
					for (int r = 0; r < 2; ++r)
					{
						bgThreads.emplace_back([&]() {
							std::vector<FallbackStatus::Entry> snap;
							snap.reserve(12);
							const size_t minCap = snap.capacity();
							while (!stopBg.load(std::memory_order_acquire))
							{
								chaosReg.EntriesInto(snap);
								if (snap.capacity() < minCap)
									violations.fetch_add(1u, std::memory_order_relaxed);
								for (const auto& e : snap)
								{
									if (e.id.find("alpha_fallback_long_name_") != 0u ||
										e.reason.find("active degrade path #") != 0u)
									{
										violations.fetch_add(1u, std::memory_order_relaxed);
									}
								}
								const std::vector<FallbackStatus::Entry> direct = chaosReg.Entries();
								for (const auto& e : direct)
								{
									if (e.id.find("alpha_fallback_long_name_") != 0u ||
										e.reason.find("active degrade path #") != 0u)
									{
										violations.fetch_add(1u, std::memory_order_relaxed);
									}
								}
								const std::string heading = chaosReg.Heading();
								if (heading.find(FallbackStatus::kHeading) != 0u)
									violations.fetch_add(1u, std::memory_order_relaxed);
							}
						});
					}
				}

				std::thread producer([&]() {
					for (uint64_t c = 1u; c <= cycles; ++c)
					{
						const std::string reason = "reasonA_" + std::to_string(c);
						if (!handshakeReg.Engage("idA", reason))
							violations.fetch_add(1u, std::memory_order_relaxed);
						phase.store(c * 2u - 1u, std::memory_order_release);
						while (ack.load(std::memory_order_acquire) != c * 2u - 1u)
							std::this_thread::yield();

						if (!handshakeReg.Release("idA"))
							violations.fetch_add(1u, std::memory_order_relaxed);
						phase.store(c * 2u, std::memory_order_release);
						while (ack.load(std::memory_order_acquire) != c * 2u)
							std::this_thread::yield();
					}
				});

				std::thread consumer([&]() {
					std::vector<FallbackStatus::Entry> intoBuf;
					intoBuf.reserve(16);
					const size_t expectedCap = intoBuf.capacity();
					for (uint64_t c = 1u; c <= cycles; ++c)
					{
						const std::string wantReason = "reasonA_" + std::to_string(c);
						const std::string wantHeading = std::string(FallbackStatus::kHeading) + "idA (" + wantReason + ")";

						while (phase.load(std::memory_order_acquire) != c * 2u - 1u)
							std::this_thread::yield();

						// Immediate acquire check after Engage: ZERO lost fallbacks permitted (Rule 4).
						if (handshakeReg.Empty() ||
							!handshakeReg.Engaged("idA") ||
							!handshakeReg.Engaged(std::string("idA")) ||
							handshakeReg.Heading() != wantHeading)
						{
							violations.fetch_add(1u, std::memory_order_relaxed);
						}
						const std::vector<FallbackStatus::Entry> vec = handshakeReg.Entries();
						handshakeReg.EntriesInto(intoBuf);
						if (vec.size() != 1u || vec[0].id != "idA" || vec[0].reason != wantReason ||
							intoBuf.size() != 1u || intoBuf[0].id != "idA" || intoBuf[0].reason != wantReason ||
							intoBuf.capacity() < expectedCap)
						{
							violations.fetch_add(1u, std::memory_order_relaxed);
						}
						ack.store(c * 2u - 1u, std::memory_order_release);

						while (phase.load(std::memory_order_acquire) != c * 2u)
							std::this_thread::yield();

						// Immediate acquire check after Release: exact empty fast path + capacity preserved.
						if (!handshakeReg.Empty() ||
							handshakeReg.Engaged("idA") ||
							handshakeReg.Engaged(std::string("idA")) ||
							handshakeReg.Heading() != noneHeading ||
							!handshakeReg.Entries().empty())
						{
							violations.fetch_add(1u, std::memory_order_relaxed);
						}
						handshakeReg.EntriesInto(intoBuf);
						if (!intoBuf.empty() || intoBuf.capacity() < expectedCap)
							violations.fetch_add(1u, std::memory_order_relaxed);

						ack.store(c * 2u, std::memory_order_release);
					}
				});

				producer.join();
				consumer.join();
				stopBg.store(true, std::memory_order_release);
				for (auto& t : bgThreads)
					t.join();

				Assert::AreEqual(uint64_t(0), violations.load(std::memory_order_relaxed),
					W(std::string("COR-09 ") + (withContention ? "contention" : "quiet") +
						" pass " + std::to_string(passIndex) + " failed").c_str());
			};

			for (int quietPass = 0; quietPass < 10; ++quietPass)
				runHandshakePass(false, quietPass);
			for (int loadPass = 0; loadPass < 10; ++loadPass)
				runHandshakePass(true, loadPass);
		}
	};

	// =================================================================================================
	// Suite 3: COR-03 — Vpv::Hub::GenerationalSlotTable<T, 32> lock-free reader pin table
	// =================================================================================================
	TEST_CLASS(P3GenerationalSlotTableConcurrencyTests)
	{
	public:
		TEST_METHOD(BoundedCapacityAndVisibleOverflowCleanlyTrackedAndCleared)
		{
			Vpv::Hub::GenerationalSlotTable<PinProbeObj, 8> table;
			Assert::AreEqual(size_t(8), table.InlineCapacity());
			Assert::AreEqual(size_t(0), table.Size());
			Assert::AreEqual(uint64_t(0), table.OverflowCount());
			Assert::IsTrue(table.Find(nullptr) == nullptr);
			Assert::IsTrue(table.Remove(nullptr) == nullptr);

			int hostTags[40] = {};
			std::atomic<uint64_t> destroyed{ 0u };

			// Null key or null-returning factory must never insert an entry.
			Assert::IsTrue(table.GetOrCreate(nullptr, [&]() {
				return std::make_shared<PinProbeObj>(nullptr, 1u, &destroyed);
			}) == nullptr);
			Assert::IsTrue(table.GetOrCreate(&hostTags[0], []() {
				return std::shared_ptr<PinProbeObj>();
			}) == nullptr);
			Assert::AreEqual(size_t(0), table.Size());
			Assert::AreEqual(uint64_t(0), table.OverflowCount());

			// Insert 40 distinct hosts into an 8-slot inline table -> 8 inline + 32 visible overflow entries (Rule 4).
			for (size_t i = 0; i < 40; ++i)
			{
				const void* key = &hostTags[i];
				std::shared_ptr<PinProbeObj> created = table.GetOrCreate(key, [&, key, i]() {
					return std::make_shared<PinProbeObj>(key, static_cast<uint64_t>(i + 100u), &destroyed);
				});
				Assert::IsTrue(created != nullptr);
				Assert::AreEqual(uint32_t(PinProbeObj::kAliveMagic), created->magic.load(std::memory_order_acquire));
				Assert::IsTrue(created->hostKey == key);
				if (i < 8)
					Assert::AreEqual(uint64_t(0), table.OverflowCount(), L"first 8 hosts must use inline slots");
			}

			Assert::AreEqual(size_t(40), table.Size());
			Assert::IsTrue(table.OverflowCount() >= 32u, L"32 overflow insertions must be visibly counted (Rule 4)");

			// All 40 hosts (inline + overflow) must resolve accurately via Find and GetOrCreate idempotence.
			for (size_t i = 0; i < 40; ++i)
			{
				const void* key = &hostTags[i];
				std::shared_ptr<PinProbeObj> found = table.Find(key);
				Assert::IsTrue(found != nullptr);
				Assert::AreEqual(uint32_t(PinProbeObj::kAliveMagic), found->magic.load(std::memory_order_acquire));
				Assert::IsTrue(found->hostKey == key);
				Assert::AreEqual(uint64_t(i + 100u), found->generationTag);

				bool factoryRanAgain = false;
				std::shared_ptr<PinProbeObj> existing = table.GetOrCreate(key, [&]() {
					factoryRanAgain = true;
					return std::make_shared<PinProbeObj>(key, 9999u, &destroyed);
				});
				Assert::IsFalse(factoryRanAgain, L"GetOrCreate on existing key must not invoke factory");
				Assert::IsTrue(existing == found);
			}

			// Remove cleans both an inline entry (index 3) and an overflow entry (index 27) and destroys them on release.
			{
				std::shared_ptr<PinProbeObj> remInline = table.Remove(&hostTags[3]);
				Assert::IsTrue(remInline != nullptr && remInline->hostKey == &hostTags[3]);
				Assert::IsTrue(table.Find(&hostTags[3]) == nullptr);

				std::shared_ptr<PinProbeObj> remOverflow = table.Remove(&hostTags[27]);
				Assert::IsTrue(remOverflow != nullptr && remOverflow->hostKey == &hostTags[27]);
				Assert::IsTrue(table.Find(&hostTags[27]) == nullptr);
			}
			Assert::AreEqual(size_t(38), table.Size());
			Assert::AreEqual(uint64_t(2), destroyed.load(std::memory_order_acquire));

			int unknownHost = 0;
			Assert::IsTrue(table.Remove(&unknownHost) == nullptr);
			Assert::AreEqual(size_t(38), table.Size());

			// Remaining 38 entries remain intact, then Clear() brings Size() == 0 and runs all destructors.
			for (size_t i = 0; i < 40; ++i)
			{
				if (i == 3 || i == 27)
					continue;
				Assert::IsTrue(table.Find(&hostTags[i]) != nullptr);
			}

			table.Clear();
			Assert::AreEqual(size_t(0), table.Size());
			for (size_t i = 0; i < 40; ++i)
				Assert::IsTrue(table.Find(&hostTags[i]) == nullptr);
			Assert::AreEqual(uint64_t(40), destroyed.load(std::memory_order_acquire),
				L"Clear() must destroy all remaining inline and overflow entries");
		}

		TEST_METHOD(ReentrantDestructorRunsStrictlyOutsideTableMutexOnRemoveAndClear)
		{
			Vpv::Hub::GenerationalSlotTable<PinProbeObj, 8> table;
			int hostTags[14] = {};
			std::atomic<uint64_t> destroyed{ 0u };
			std::atomic<uint64_t> reentrantChecks{ 0u };

			// Populate 12 entries (8 inline + 4 overflow) whose ~T() re-enters table.Find(...) and table.Size().
			// If Remove() or Clear() destroyed T while holding writeMutex_, std::mutex re-acquisition would deadlock immediately!
			for (size_t i = 0; i < 12; ++i)
			{
				const void* selfKey = &hostTags[i];
				const void* probeOverflowKey = &hostTags[11];
				const void* absentKey = &hostTags[13];
				table.GetOrCreate(selfKey, [&, selfKey, probeOverflowKey, absentKey, i]() {
					return std::make_shared<PinProbeObj>(selfKey, static_cast<uint64_t>(i + 1u), &destroyed,
						[&, selfKey, probeOverflowKey, absentKey]() {
							// Re-enter Find (both inline scan and overflow fallback) and Size() from inside ~PinProbeObj().
							const std::shared_ptr<PinProbeObj> selfAfter = table.Find(selfKey);
							Assert::IsTrue(selfAfter == nullptr, L"removed/cleared entry must already be unlinked when ~T() runs");
							(void)table.Find(probeOverflowKey);
							(void)table.Find(absentKey);
							(void)table.Size();
							reentrantChecks.fetch_add(1u, std::memory_order_acq_rel);
						});
				});
			}
			Assert::AreEqual(size_t(12), table.Size());
			Assert::IsTrue(table.OverflowCount() >= 4u);

			// Drop returned temporary immediately at semicolon: ~PinProbeObj() runs on this thread outside writeMutex_.
			table.Remove(&hostTags[0]);
			table.Remove(&hostTags[9]);
			Assert::AreEqual(uint64_t(2), destroyed.load(std::memory_order_acquire));
			Assert::AreEqual(uint64_t(2), reentrantChecks.load(std::memory_order_acquire));
			Assert::AreEqual(size_t(10), table.Size());

			// Clear() must likewise drain and release writeMutex_ before destroying the doomed vector.
			table.Clear();
			Assert::AreEqual(size_t(0), table.Size());
			Assert::AreEqual(uint64_t(12), destroyed.load(std::memory_order_acquire));
			Assert::AreEqual(uint64_t(12), reentrantChecks.load(std::memory_order_acquire));
		}

		TEST_METHOD(ReaderPinZeroUafAndZeroAbaTenQuietAndTenContentionWithNegativeControl)
		{
			int hostPool[40] = {};

			// ---- Mandatory In-Test Negative Control (Rule 3): unpinned table exposes 0xDEADDEADu / cross-host ABA ----
			{
				NaiveUnpinnedPoolTable unpinned;
				std::atomic<bool> stopNaive{ false };
				std::atomic<bool> uafOrAbaCaught{ false };

				std::thread writer([&]() {
					for (int iter = 0; iter < 150000 && !uafOrAbaCaught.load(std::memory_order_relaxed); ++iter)
					{
						const void* key = &hostPool[iter & 7];
						unpinned.GetOrCreate(key);
						unpinned.Remove(key);
					}
					stopNaive.store(true, std::memory_order_release);
				});

				std::thread reader([&]() {
					uint64_t step = 0u;
					while (!stopNaive.load(std::memory_order_acquire) && !uafOrAbaCaught.load(std::memory_order_relaxed))
					{
						const void* key = &hostPool[step & 7u];
						if (const NaiveUnpinnedPoolTable::Node* n = unpinned.FindUnpinned(key))
						{
							if (n->magic.load(std::memory_order_acquire) != PinProbeObj::kAliveMagic ||
								n->hostKey.load(std::memory_order_acquire) != key)
							{
								uafOrAbaCaught.store(true, std::memory_order_release);
							}
						}
						++step;
					}
				});

				writer.join();
				reader.join();
				Assert::IsTrue(uafOrAbaCaught.load(std::memory_order_acquire),
					L"Negative control failed: unpinned slot table must expose dead-magic UAF or cross-host ABA race");
			}

			// ---- 10x Quiet Runs (held-pin lifetime proof + same-address ABA recreate across 36 hosts) ----
			for (int quietPass = 0; quietPass < 10; ++quietPass)
			{
				Vpv::Hub::GenerationalSlotTable<PinProbeObj, 32> table;
				std::atomic<uint64_t> created{ 0u };
				std::atomic<uint64_t> destroyed{ 0u };
				std::atomic<bool> done{ false };
				std::atomic<uint64_t> violations{ 0u };

				// Explicit reader-pin survival check: holding shared_ptr across Remove + same-address recreate keeps old alive.
				{
					const void* k0 = &hostPool[0];
					table.GetOrCreate(k0, [&]() {
						created.fetch_add(1u, std::memory_order_relaxed);
						return std::make_shared<PinProbeObj>(k0, 1u, &destroyed);
					});
					std::shared_ptr<PinProbeObj> heldGen1 = table.Find(k0);
					Assert::IsTrue(heldGen1 != nullptr && heldGen1->generationTag == 1u);

					table.Remove(k0);
					Assert::IsTrue(table.Find(k0) == nullptr);
					Assert::AreEqual(uint32_t(PinProbeObj::kAliveMagic), heldGen1->magic.load(std::memory_order_acquire),
						L"held shared_ptr must stay alive after table.Remove");

					table.GetOrCreate(k0, [&]() {
						created.fetch_add(1u, std::memory_order_relaxed);
						return std::make_shared<PinProbeObj>(k0, 2u, &destroyed);
					});
					std::shared_ptr<PinProbeObj> heldGen2 = table.Find(k0);
					Assert::IsTrue(heldGen2 != nullptr && heldGen2->generationTag == 2u);
					Assert::AreEqual(uint32_t(PinProbeObj::kAliveMagic), heldGen1->magic.load(std::memory_order_acquire));

					heldGen1.reset();
					Assert::AreEqual(uint64_t(1), destroyed.load(std::memory_order_acquire));
					Assert::AreEqual(uint32_t(PinProbeObj::kAliveMagic), heldGen2->magic.load(std::memory_order_acquire));
					heldGen2.reset();
					table.Remove(k0);
				}

				std::thread reader([&]() {
					uint64_t idx = 0u;
					while (!done.load(std::memory_order_acquire))
					{
						const void* key = &hostPool[idx % 36u];
						if (std::shared_ptr<PinProbeObj> ptr = table.Find(key))
						{
							if (ptr->magic.load(std::memory_order_acquire) != PinProbeObj::kAliveMagic ||
								ptr->hostKey != key ||
								ptr->generationTag == 0u)
							{
								violations.fetch_add(1u, std::memory_order_relaxed);
							}
						}
						++idx;
					}
				});

				for (uint64_t iter = 1u; iter <= 800u; ++iter)
				{
					const void* key = &hostPool[iter % 36u];
					table.GetOrCreate(key, [&, key, iter]() {
						created.fetch_add(1u, std::memory_order_relaxed);
						return std::make_shared<PinProbeObj>(key, iter, &destroyed);
					});
					if ((iter % 3u) == 0u)
					{
						table.Remove(key);
						table.GetOrCreate(key, [&, key, iter]() {
							created.fetch_add(1u, std::memory_order_relaxed);
							return std::make_shared<PinProbeObj>(key, iter + 10000u, &destroyed);
						});
					}
				}

				done.store(true, std::memory_order_release);
				reader.join();
				table.Clear();

				Assert::AreEqual(uint64_t(0), violations.load(std::memory_order_relaxed),
					W("COR-03 quiet pass " + std::to_string(quietPass) + " observed UAF or ABA mismatch").c_str());
				Assert::AreEqual(size_t(0), table.Size());
				Assert::AreEqual(created.load(std::memory_order_acquire), destroyed.load(std::memory_order_acquire));
			}

			// ---- 10x Heavy Multi-Thread Contention Runs (3 writers across 36 hosts + 4 lock-free readers) ----
			for (int loadPass = 0; loadPass < 10; ++loadPass)
			{
				Vpv::Hub::GenerationalSlotTable<PinProbeObj, 32> table;
				std::atomic<uint64_t> created{ 0u };
				std::atomic<uint64_t> destroyed{ 0u };
				std::atomic<bool> startFlag{ false };
				std::atomic<bool> stopFlag{ false };
				std::atomic<uint64_t> uafViolations{ 0u };
				std::atomic<uint64_t> abaViolations{ 0u };

				std::vector<std::thread> writers;
				for (int w = 0; w < 3; ++w)
				{
					writers.emplace_back([&, w]() {
						while (!startFlag.load(std::memory_order_acquire))
							std::this_thread::yield();
						for (uint64_t iter = 1u; iter <= 1600u; ++iter)
						{
							// Deliberately overlap host indices across all 3 writers across 36 hosts (32 inline + 4 overflow)
							// to force same-address recreate ABA AND cross-host inline slot reuse!
							const size_t h = (iter * 5u + static_cast<size_t>(w) * 11u) % 36u;
							const void* key = &hostPool[h];
							const uint64_t gen = (static_cast<uint64_t>(w + 1) << 32) | iter;

							std::shared_ptr<PinProbeObj> p = table.GetOrCreate(key, [&, key, gen]() {
								created.fetch_add(1u, std::memory_order_relaxed);
								return std::make_shared<PinProbeObj>(key, gen, &destroyed);
							});
							if (p)
							{
								if (p->magic.load(std::memory_order_acquire) != PinProbeObj::kAliveMagic)
									uafViolations.fetch_add(1u, std::memory_order_relaxed);
								if (p->hostKey != key)
									abaViolations.fetch_add(1u, std::memory_order_relaxed);
							}

							if (((iter + static_cast<uint64_t>(w)) & 1u) == 0u)
							{
								table.Remove(key);
								// Immediate same-address recreate!
								const uint64_t gen2 = gen | 0x80000000ull;
								std::shared_ptr<PinProbeObj> p2 = table.GetOrCreate(key, [&, key, gen2]() {
									created.fetch_add(1u, std::memory_order_relaxed);
									return std::make_shared<PinProbeObj>(key, gen2, &destroyed);
								});
								if (p2)
								{
									if (p2->magic.load(std::memory_order_acquire) != PinProbeObj::kAliveMagic)
										uafViolations.fetch_add(1u, std::memory_order_relaxed);
									if (p2->hostKey != key)
										abaViolations.fetch_add(1u, std::memory_order_relaxed);
								}
							}
						}
					});
				}

				std::vector<std::thread> readers;
				for (int r = 0; r < 4; ++r)
				{
					readers.emplace_back([&, r]() {
						while (!startFlag.load(std::memory_order_acquire))
							std::this_thread::yield();
						uint64_t step = static_cast<uint64_t>(r) * 7u;
						while (!stopFlag.load(std::memory_order_acquire))
						{
							const void* key = &hostPool[step % 36u];
							if (std::shared_ptr<PinProbeObj> ptr = table.Find(key))
							{
								if (ptr->magic.load(std::memory_order_acquire) != PinProbeObj::kAliveMagic)
									uafViolations.fetch_add(1u, std::memory_order_relaxed);
								if (ptr->hostKey != key)
									abaViolations.fetch_add(1u, std::memory_order_relaxed);
								// Occasionally yield while holding the shared_ptr so Remove+recreate races while reader still holds ptr!
								if ((step & 127u) == 0u)
									std::this_thread::yield();
								if (ptr->magic.load(std::memory_order_acquire) != PinProbeObj::kAliveMagic)
									uafViolations.fetch_add(1u, std::memory_order_relaxed);
								if (ptr->hostKey != key)
									abaViolations.fetch_add(1u, std::memory_order_relaxed);
							}
							++step;
						}
					});
				}

				startFlag.store(true, std::memory_order_release);
				for (auto& w : writers)
					w.join();
				stopFlag.store(true, std::memory_order_release);
				for (auto& r : readers)
					r.join();

				table.Clear();
				Assert::AreEqual(uint64_t(0), uafViolations.load(std::memory_order_relaxed),
					W("COR-03 contention pass " + std::to_string(loadPass) + ": UAF poisoned magic observed!").c_str());
				Assert::AreEqual(uint64_t(0), abaViolations.load(std::memory_order_relaxed),
					W("COR-03 contention pass " + std::to_string(loadPass) + ": ABA cross-host key observed!").c_str());
				Assert::AreEqual(size_t(0), table.Size());
				Assert::AreEqual(created.load(std::memory_order_acquire), destroyed.load(std::memory_order_acquire),
					L"Every constructed object must be destroyed exactly once after Clear()");
			}
		}
	};
}
