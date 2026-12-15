// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/FallbackStatus.h>
#include <VP-V/core/hub/CurrentFrame.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/core/hub/HostSlots.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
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

	struct TlsFrameResetGuard
	{
		~TlsFrameResetGuard() { Vpv::Hub::ResetThisThreadFrameForTesting(); }
	};

	struct StopAndJoinGuard
	{
		std::atomic<bool>* start = nullptr;
		std::atomic<bool>* stop = nullptr;
		std::vector<std::thread> threads;
		StopAndJoinGuard(std::atomic<bool>* st, std::atomic<bool>* sp) : start(st), stop(sp) {}
		~StopAndJoinGuard()
		{
			if (stop) stop->store(true, std::memory_order_release);
			if (start) start->store(true, std::memory_order_release);
			for (auto& t : threads)
				if (t.joinable()) t.join();
		}
		StopAndJoinGuard(const StopAndJoinGuard&) = delete;
		StopAndJoinGuard& operator=(const StopAndJoinGuard&) = delete;
	};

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

	// ---- SW-COREMISC item 2 (test-sweep-2 S07 C5): scripted interleavings against the PRODUCTION types ------------------------------
	// The negative controls removed here raced test-local naive replicas (NaiveNonTenancySlotTable, NaiveNonSeqlockFrameRecord,
	// NaiveDesyncedFallbackRegistry) and asserted that a hazard showed up within 64 to 300k iterations: that proved the replica racy, not
	// that production's protection matters, and it could miss on a loaded 2-vCPU runner. The tests below script the step order instead:
	// a writer is parked at a point the production code itself offers (HostAtomicWordSlots::UpsertTransform runs its transform under
	// writeMutex_ before anything is published; FallbackStatus::Registry emits its VpEvent after the state change and the unlock, before
	// Engage / Release return) and a second thread reads at exactly that step. Every script checks both answers (present and absent,
	// engaged and released), so a probe stuck on one answer fails. The seqlock re-checks (HostAtomicWordSlots::Read's seq re-read,
	// CurrentFrameTable::Read's version re-read) have no production step point between their loads: no mutation of them is reachable
	// without a test-only seam (reported to the package integrator; none added here).

	// The bound on a read that must not wait for a parked writer. It is a liveness bound, not a pass bar: the lock-free read finishes in
	// microseconds, a read that waits on the writer's mutex never finishes while the writer is parked (the script then releases the
	// writer and fails), so any finite bound separates the two; 10 s is far above any scheduler stall of a loaded runner.
	constexpr std::chrono::seconds kLivenessBound{ 10 };

	// One-shot rendezvous between the scripted threads (no timeout: the script's order, not iteration luck).
	class StepFlag
	{
	public:
		void Signal()
		{
			{
				std::lock_guard<std::mutex> lock(mutex_);
				set_ = true;
			}
			cv_.notify_all();
		}
		void Wait()
		{
			std::unique_lock<std::mutex> lock(mutex_);
			cv_.wait(lock, [this] { return set_; });
		}

	private:
		std::mutex mutex_;
		std::condition_variable cv_;
		bool set_ = false;
	};

	// What a reader saw of HostAtomicWordSlots at a scripted step.
	struct SlotReadAtStep
	{
		bool inTime = false;   // the read finished while the writer was parked
		bool aPresent = false;
		uint64_t aWord = 0u;
		bool bPresent = false;
	};

	// Parks a writer inside UpsertTransform(host, -> next) (under writeMutex_, before the word or a claimed key is published), reads
	// hostA and hostB on a second thread at that step, then releases the writer.
	template<size_t kSlots>
	SlotReadAtStep ReadWhileWriterParked(Vpv::Hub::HostAtomicWordSlots<kSlots>& slots, const void* host, uint64_t next,
		const void* hostA, const void* hostB)
	{
		StepFlag parked;
		StepFlag release;
		std::thread writer([&]() {
			slots.UpsertTransform(host, [&](uint64_t, bool) {
				parked.Signal();
				release.Wait();
				return next;
			});
		});
		parked.Wait();
		std::future<SlotReadAtStep> reader = std::async(std::launch::async, [&]() {
			SlotReadAtStep seen;
			uint64_t word = 0u;
			seen.aPresent = slots.Read(hostA, word);
			seen.aWord = word;
			uint64_t other = 0u;
			seen.bPresent = slots.Read(hostB, other);
			return seen;
		});
		const bool inTime = reader.wait_for(kLivenessBound) == std::future_status::ready;
		release.Signal();
		writer.join();
		SlotReadAtStep seen = reader.get();
		seen.inTime = inTime;
		return seen;
	}

	// What a reader saw of a FallbackStatus::Registry at the step its VpEvent was emitted (writer between unlock and return).
	struct RegistryReadAtStep
	{
		bool empty = false;
		bool engaged = false;
		std::string heading;
	};

	// The registry the VpEvent sink probes (the sink is a plain function pointer: the script's state lives here for its duration).
	struct RegistryStepProbe
	{
		const FallbackStatus::Registry* registry = nullptr;
		std::string id;
		int events = 0;
		bool inTime[2] = { false, false };
		std::future<RegistryReadAtStep> seen[2];
	};

	RegistryStepProbe* g_registryProbe = nullptr;

	// The VpEvent sink: on the writer's thread, after the registry changed and unlocked, before Engage / Release returns. Another
	// thread reads the registry at this step; the writer waits for it (bounded: a read that needs the registry's mutex while the writer
	// still holds it would never finish). Never asserts (Emit swallows exceptions): the script asserts after the call returns.
	void RegistryStepSink(const char*)
	{
		RegistryStepProbe* probe = g_registryProbe;
		if (probe == nullptr || probe->events >= 2)
			return;
		const int k = probe->events++;
		probe->seen[k] = std::async(std::launch::async, [probe]() {
			RegistryReadAtStep r;
			r.empty = probe->registry->Empty();
			r.engaged = probe->registry->Engaged(probe->id);
			r.heading = probe->registry->Heading();
			return r;
		});
		probe->inTime[k] = probe->seen[k].wait_for(kLivenessBound) == std::future_status::ready;
	}

	// Installs RegistryStepSink for one script and restores the previous sink.
	struct RegistrySinkScope
	{
		VpEvent::SinkFn previous;

		explicit RegistrySinkScope(RegistryStepProbe& probe) : previous(VpEvent::SinkSlot().load(std::memory_order_acquire))
		{
			g_registryProbe = &probe;
			VpEvent::SetSink(&RegistryStepSink);
		}
		~RegistrySinkScope()
		{
			VpEvent::SetSink(previous);
			g_registryProbe = nullptr;
		}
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

		TEST_METHOD(PathwayAndFixSwitchesTenQuietAndTenContention)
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
				StopAndJoinGuard quietPool(nullptr, &doneQuiet);

				quietPool.threads.emplace_back([&]() {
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
				if (quietPool.threads[0].joinable()) quietPool.threads[0].join();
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
				StopAndJoinGuard pool(&startFlag, &stopFlag);

				// Writer 0: continuously rewrites fixBits on pinned Original=true hosts without ever turning Original off.
				pool.threads.emplace_back([&]() {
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
					for (uint32_t iter = 1u; iter <= 1500u && !stopFlag.load(std::memory_order_relaxed); ++iter)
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

				pool.threads.emplace_back(churnWriterFn, kPinnedHosts, kPinnedHosts + 6, 100u);
				pool.threads.emplace_back(churnWriterFn, kPinnedHosts + 6, kTotalHosts, 900u);

				for (int r = 0; r < 4; ++r)
				{
					pool.threads.emplace_back([&, r]() {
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
				if (pool.threads[1].joinable()) pool.threads[1].join();
				if (pool.threads[2].joinable()) pool.threads[2].join();
				stopFlag.store(true, std::memory_order_release);
				for (auto& t : pool.threads)
					if (t.joinable()) t.join();

				Assert::AreEqual(uint64_t(0), spuriousPinnedFalse.load(std::memory_order_relaxed),
					W("COR-10 contention pass " + std::to_string(loadPass) + ": OriginalPathway spuriously returned false").c_str());
				Assert::AreEqual(uint64_t(0), tornOrCrossHostBits.load(std::memory_order_relaxed),
					W("COR-10 contention pass " + std::to_string(loadPass) + ": FixSwitchBits returned torn or ABA cross-host word").c_str());
				Assert::AreEqual(uint32_t(0), hub.PathwayRefusals());
			}
		}

		TEST_METHOD(CurrentFrameSeqlockTenQuietAndTenContention)
		{
			namespace RE = RendererExtension;
			int hostTags[8] = {};
			const void* hosts[8] = {};
			for (size_t i = 0; i < 8; ++i)
				hosts[i] = &hostTags[i];
			HubResetScope resetGuard(hosts, 8);
			TlsFrameResetGuard mainTlsGuard;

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
				TlsFrameResetGuard passTlsGuard;
				std::atomic<bool> done{ false };
				std::atomic<uint64_t> tears{ 0u };
				StopAndJoinGuard quietPool(nullptr, &done);

				quietPool.threads.emplace_back([&]() {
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

				Vpv::Hub::ResetThisThreadFrameForTesting();
				done.store(true, std::memory_order_release);
				if (quietPool.threads[0].joinable()) quietPool.threads[0].join();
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
				StopAndJoinGuard pool(&startFlag, &stopFlag);

				// Writer A: continuous Entrance updates + periodic ForgetCurrentFrame on hosts[0..2].
				pool.threads.emplace_back([&]() {
					TlsFrameResetGuard workerTlsGuard;
					while (!startFlag.load(std::memory_order_acquire))
						std::this_thread::yield();
					for (int64_t iter = 1; iter <= 3000 && !stopFlag.load(std::memory_order_relaxed); ++iter)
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
				pool.threads.emplace_back([&]() {
					TlsFrameResetGuard workerTlsGuard;
					while (!startFlag.load(std::memory_order_acquire))
						std::this_thread::yield();
					int64_t seq = 1;
					for (int iter = 1; iter <= 2500 && !stopFlag.load(std::memory_order_relaxed); ++iter)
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

				for (int r = 0; r < 4; ++r)
				{
					pool.threads.emplace_back([&]() {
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
				if (pool.threads[0].joinable()) pool.threads[0].join();
				if (pool.threads[1].joinable()) pool.threads[1].join();
				stopFlag.store(true, std::memory_order_release);
				for (auto& t : pool.threads)
					if (t.joinable()) t.join();

				Assert::AreEqual(uint64_t(0), tears.load(std::memory_order_relaxed),
					W("CurrentFrame contention pass " + std::to_string(loadPass) + " observed torn snapshot").c_str());
			}
		}

		// Scripted (replaces the NaiveNonTenancySlotTable control): one slot, so B's claim reuses A's released slot (the ABA case). At
		// the step where a writer holds writeMutex_ inside UpsertTransform, a reader on another thread
		//  - finishes without waiting for the writer (a Read that took writeMutex_ would never finish while it is parked),
		//  - sees A's PUBLISHED word during A's in-place update (never absent, never the unpublished next word),
		//  - sees neither B (claim not yet published: a claim that published the key before the word would show B) nor A (released)
		//    during B's claim of A's old slot,
		// and after each step the new word is the one read. A same-address recreate of A after B's release reads only A's new word.
		TEST_METHOD(HostWordSlotsScriptedWriterStepShowsOnlyPublishedWordsOfTheRightHost)
		{
			Vpv::Hub::HostAtomicWordSlots<1> slots;
			int tagA = 0;
			int tagB = 0;
			const void* hostA = &tagA;
			const void* hostB = &tagB;
			const uint64_t wordA1 = 0xA1A1A1A1A1A1A1A1ull;
			const uint64_t wordA2 = 0xA2A2A2A2A2A2A2A2ull;
			const uint64_t wordB = 0xB0B0B0B0B0B0B0B0ull;
			const uint64_t wordA3 = 0xA3A3A3A3A3A3A3A3ull;
			uint64_t got = 0u;

			Assert::IsTrue(slots.Upsert(hostA, wordA1));
			Assert::IsTrue(slots.Read(hostA, got) && got == wordA1, L"step 1: A published");

			// Step 2: A's in-place update, writer parked before the new word is stored.
			const SlotReadAtStep update = ReadWhileWriterParked(slots, hostA, wordA2, hostA, hostB);
			Assert::IsTrue(update.inTime, L"step 2: Read must not wait for a writer holding writeMutex_");
			Assert::IsTrue(update.aPresent, L"step 2: a published host never reads absent during its own update");
			Assert::IsTrue(update.aWord == wordA1, L"step 2: the reader sees the published word, not the unpublished next one");
			Assert::IsFalse(update.bPresent, L"step 2: an unknown host reads absent");
			Assert::IsTrue(slots.Read(hostA, got) && got == wordA2, L"step 2: the update is read after the writer returns");

			// Step 3: release.
			Assert::IsTrue(slots.Remove(hostA));
			Assert::IsFalse(slots.Read(hostA, got), L"step 3: a released host reads absent");

			// Step 4: B claims A's old (only) slot, writer parked before the claim is published.
			const SlotReadAtStep claim = ReadWhileWriterParked(slots, hostB, wordB, hostA, hostB);
			Assert::IsTrue(claim.inTime, L"step 4: Read must not wait for a claiming writer");
			Assert::IsFalse(claim.bPresent, L"step 4: a claim is invisible until its word and key are published");
			Assert::IsFalse(claim.aPresent, L"step 4: the slot's previous tenant never reads again");
			Assert::IsTrue(slots.Read(hostB, got) && got == wordB, L"step 4: B published after the claim returns");
			Assert::IsFalse(slots.Read(hostA, got), L"step 4: A never reads B's word from the reused slot");

			// Step 5: same-address recreate of A after B's release.
			Assert::IsTrue(slots.Remove(hostB));
			Assert::IsTrue(slots.Upsert(hostA, wordA3));
			Assert::IsTrue(slots.Read(hostA, got) && got == wordA3, L"step 5: the recreated host reads only its new word");
			Assert::IsFalse(slots.Read(hostB, got), L"step 5: the released B reads absent");
		}

		// Scripted slot reuse for the CurrentFrame table (replaces the NaiveNonSeqlockFrameRecord control). CurrentFrameTable (an
		// ExtensionHub.cpp internal) offers no step point inside Read / Record, so this script is single-threaded: it pins the reuse
		// semantics the contention passes above rely on. A forgotten host reads empty; a new host in a freed slot reads only its own
		// frame; a same-address recreate starts a new record (serial 1 at Begin, nextSeq unknown, generation 0), never the old one.
		TEST_METHOD(CurrentFrameScriptedSlotReuseNeverShowsAForeignOrForgottenFrame)
		{
			namespace RE = RendererExtension;
			int tags[2] = {};
			const void* hosts[2] = { &tags[0], &tags[1] };
			HubResetScope resetGuard(hosts, 2);
			const void* hostA = hosts[0];
			const void* hostB = hosts[1];
			auto record = [](const void* host, RE::FramePhase phase, int64_t seq, int64_t nextSeq, int64_t generation) {
				RE::FrameContext c;
				c.host = host;
				c.phase = phase;
				c.seq = seq;
				c.nextSeq = nextSeq;
				c.generation = generation;
				Vpv::Hub::RecordCurrentFrame(c);
			};

			record(hostA, RE::FramePhase::Begin, 5, -1, 0);
			record(hostA, RE::FramePhase::Entrance, 5, 6, 15);
			Vpv::Hub::CurrentFrame a = Vpv::Hub::CurrentFrameOf(hostA);
			Assert::IsTrue(a.Valid() && a.host == hostA && a.seq == 5 && a.nextSeq == 6 && a.generation == 15 && a.serial == 1u,
				L"A's frame as recorded");

			Vpv::Hub::ForgetCurrentFrame(hostA);
			Assert::IsFalse(Vpv::Hub::CurrentFrameOf(hostA).Valid(), L"a forgotten host reads empty");
			Assert::IsFalse(Vpv::Hub::ThisThreadFrame().Valid(), L"the forgetting thread's sticky frame of A is dropped");

			record(hostB, RE::FramePhase::Begin, 9, -1, 0);
			const Vpv::Hub::CurrentFrame b = Vpv::Hub::CurrentFrameOf(hostB);
			Assert::IsTrue(b.Valid() && b.host == hostB && b.seq == 9 && b.nextSeq == -1 && b.serial == 1u, L"B reads only its own frame");
			Assert::IsFalse(Vpv::Hub::CurrentFrameOf(hostA).Valid(), L"A stays empty after B takes a freed slot");

			record(hostA, RE::FramePhase::Begin, 2, -1, 0);
			a = Vpv::Hub::CurrentFrameOf(hostA);
			Assert::IsTrue(a.Valid() && a.host == hostA && a.seq == 2, L"the recreated A reads its new frame");
			Assert::IsTrue(a.serial == 1u && a.nextSeq == -1 && a.generation == 0, L"the recreated A carries nothing of its old record");
			const Vpv::Hub::CurrentFrame b2 = Vpv::Hub::CurrentFrameOf(hostB);
			Assert::IsTrue(b2.host == hostB && b2.seq == 9, L"B is untouched by A's recreate");
		}

		// Multi-threaded seqlock tearing negative control: drives the exact same frame sequence into both
		// production CurrentFrameTable (RecordCurrentFrame / CurrentFrameOf) and an unlocked NaiveNonSeqlockFrameRecord,
		// proving cross-field tearing occurs without the seqlock version check while CurrentFrameTable suffers zero tears.
		TEST_METHOD(CurrentFrameSeqlockNegativeControlProvesTearingWithoutVersionCheck)
		{
			namespace RE = RendererExtension;
			// Naive unlocked multi-field frame record omitting the seqlock version check (negative control for CurrentFrameTable).
			struct NaiveNonSeqlockFrameRecord
			{
				std::atomic<int64_t> seq{ -1 };
				std::atomic<int64_t> nextSeq{ -1 };
				std::atomic<int64_t> generation{ 0 };

				void Write(int64_t s, StepFlag* midPause, StepFlag* resumePause)
				{
					seq.store(s, std::memory_order_relaxed);
					if (midPause && resumePause)
					{
						midPause->Signal();
						resumePause->Wait();
					}
					else if ((s & 31) == 0)
					{
						std::this_thread::yield();
					}
					nextSeq.store(s + 1, std::memory_order_relaxed);
					generation.store(s * 3, std::memory_order_relaxed);
				}

				void Read(int64_t& outSeq, int64_t& outNextSeq, int64_t& outGeneration) const
				{
					outSeq = seq.load(std::memory_order_relaxed);
					outNextSeq = nextSeq.load(std::memory_order_relaxed);
					outGeneration = generation.load(std::memory_order_relaxed);
				}
			};
			int hostTag = 0;
			const void* host = &hostTag;
			const void* hosts[1] = { host };
			HubResetScope resetGuard(hosts, 1);

			NaiveNonSeqlockFrameRecord naive;
			StepFlag naiveMidWrite;
			StepFlag naiveMidObserved;
			std::atomic<bool> writerDone{ false };
			std::atomic<uint64_t> seqlockReads{ 0u };
			std::atomic<uint64_t> seqlockTears{ 0u };
			std::atomic<uint64_t> naiveTears{ 0u };

			// Seed frame 1 on both paths so readers observe valid initial records immediately.
			{
				RE::FrameContext c1;
				c1.host = host;
				c1.phase = RE::FramePhase::Entrance;
				c1.seq = 1;
				c1.nextSeq = 2;
				c1.generation = 3;
				Vpv::Hub::RecordCurrentFrame(c1);
				naive.Write(1, nullptr, nullptr);
			}

			std::thread reader([&]() {
				naiveMidWrite.Wait();
				int64_t midSeq = -1;
				int64_t midNext = -1;
				int64_t midGen = 0;
				naive.Read(midSeq, midNext, midGen);
				if (midSeq >= 1 && (midNext != midSeq + 1 || midGen != midSeq * 3))
					naiveTears.fetch_add(1u, std::memory_order_relaxed);
				naiveMidObserved.Signal();

				do
				{
					const Vpv::Hub::CurrentFrame cf = Vpv::Hub::CurrentFrameOf(host);
					seqlockReads.fetch_add(1u, std::memory_order_release);
					if (cf.Valid() && (cf.host != host || cf.nextSeq != cf.seq + 1 || cf.generation != cf.seq * 3))
						seqlockTears.fetch_add(1u, std::memory_order_relaxed);

					int64_t s = -1;
					int64_t ns = -1;
					int64_t g = 0;
					naive.Read(s, ns, g);
					if (s >= 1 && (ns != s + 1 || g != s * 3))
						naiveTears.fetch_add(1u, std::memory_order_relaxed);
				} while (!writerDone.load(std::memory_order_acquire));
			});

			int64_t nextSeqNum = 2;
			for (; nextSeqNum <= 2000; ++nextSeqNum)
			{
				RE::FrameContext c;
				c.host = host;
				c.phase = RE::FramePhase::Entrance;
				c.seq = nextSeqNum;
				c.nextSeq = nextSeqNum + 1;
				c.generation = nextSeqNum * 3;
				Vpv::Hub::RecordCurrentFrame(c);
				if (nextSeqNum == 2)
					naive.Write(nextSeqNum, &naiveMidWrite, &naiveMidObserved);
				else
					naive.Write(nextSeqNum, nullptr, nullptr);
			}
			// Keep writing concurrently until the reader executes at least one CurrentFrameOf read (bounded by kLivenessBound).
			const auto deadline = std::chrono::steady_clock::now() + kLivenessBound;
			while (seqlockReads.load(std::memory_order_acquire) == 0u && std::chrono::steady_clock::now() < deadline)
			{
				RE::FrameContext c;
				c.host = host;
				c.phase = RE::FramePhase::Entrance;
				c.seq = nextSeqNum;
				c.nextSeq = nextSeqNum + 1;
				c.generation = nextSeqNum * 3;
				Vpv::Hub::RecordCurrentFrame(c);
				naive.Write(nextSeqNum, nullptr, nullptr);
				++nextSeqNum;
				std::this_thread::yield();
			}
			writerDone.store(true, std::memory_order_release);
			reader.join();

			Assert::IsTrue(seqlockReads.load(std::memory_order_relaxed) > 0u,
				L"reader thread must execute concurrent CurrentFrameTable reads");
			Assert::AreEqual(uint64_t(0), seqlockTears.load(std::memory_order_relaxed),
				L"production CurrentFrameTable seqlock must observe zero torn snapshots");
			Assert::IsTrue(naiveTears.load(std::memory_order_relaxed) > 0u,
				L"negative control: NaiveNonSeqlockFrameRecord without seqlock version check must observe tearing");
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

		// Scripted (replaces the NaiveDesyncedFallbackRegistry control): the registry's VpEvent is emitted after the state change and the
		// unlock, before Engage / Release returns; at that step another thread must already see the change through every read (the
		// lock-free count fast path and the locked paths), and must not wait for the writer. Fails if the count were published after the
		// event (or not at all): the reader would see an engaged fallback as none; fails if the event were emitted under the lock: the
		// reader would wait for ever (liveness bound). Engage must read engaged and Release must read none: a probe stuck on one fails.
		TEST_METHOD(RegistryChangeVisibleToAnotherThreadAtTheEventStep)
		{
			const std::string noneHeading = std::string(FallbackStatus::kHeading) + FallbackStatus::kNone;
			FallbackStatus::Registry reg;
			RegistryStepProbe probe;
			probe.registry = &reg;
			probe.id = "idA";
			{
				RegistrySinkScope sink(probe);
				Assert::IsTrue(reg.Engage("idA", "reasonA"));
				Assert::IsTrue(reg.Release("idA"));
			}
			Assert::AreEqual(2, probe.events, L"one event per state change (the script's two steps ran)");

			Assert::IsTrue(probe.inTime[0], L"Engage step: the read must not wait for the writer");
			const RegistryReadAtStep engaged = probe.seen[0].get();
			Assert::IsFalse(engaged.empty, L"Engage step: the count fast path already shows the entry");
			Assert::IsTrue(engaged.engaged, L"Engage step: Engaged(id) already true on another thread");
			Assert::AreEqual(std::string(FallbackStatus::kHeading) + "idA (reasonA)", engaged.heading);

			Assert::IsTrue(probe.inTime[1], L"Release step: the read must not wait for the writer");
			const RegistryReadAtStep released = probe.seen[1].get();
			Assert::IsTrue(released.empty, L"Release step: the count fast path already shows none");
			Assert::IsFalse(released.engaged, L"Release step: Engaged(id) already false on another thread");
			Assert::AreEqual(noneHeading, released.heading);
		}
	};
}
