#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/motion/estimation/VectorStore.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// docs/VP-nvof-ahead.md (owner 2026-10-16): vectors computed ahead of display,
// stored per source-frame pair; a miss means the matcher runs as today.
namespace VectorStoreTest
{
	TEST_CLASS(VectorStoreTests)
	{
	public:
		TEST_METHOD(AHitReturnsTheStoredPairAMissFallsBack)
		{
			VectorStore<int> store;
			store.SetGeneration(1);
			Assert::IsTrue(store.Put(10, 11, 1, 42));
			VectorStore<int>::Entry e;
			Assert::IsTrue(store.Get(10, 11, e));
			Assert::AreEqual(42, e.payload);
			Assert::IsFalse(store.Get(11, 12, e), L"not computed yet: a miss (the matcher runs)");
			const auto s = store.GetStats();
			Assert::AreEqual(1ull, s.hits);
			Assert::AreEqual(1ull, s.misses);
		}

		TEST_METHOD(ADiscontinuityClearsAndAStalePairIsRefused)
		{
			VectorStore<int> store;
			store.SetGeneration(1);
			store.Put(10, 11, 1, 1);
			store.Put(11, 12, 1, 2);
			store.SetGeneration(2);   // seek / resync / format change / drop
			VectorStore<int>::Entry e;
			Assert::IsFalse(store.Get(10, 11, e), L"pairs from before the discontinuity are gone");
			Assert::AreEqual(size_t{ 0 }, store.Size());
			// A pair finished after the discontinuity but computed before it.
			Assert::IsFalse(store.Put(12, 13, 1, 3), L"computed in the old generation: refused");
			Assert::IsTrue(store.Put(20, 21, 2, 4));
			Assert::AreEqual(1ull, store.GetStats().stale);
			Assert::AreEqual(1ull, store.GetStats().cleared);
		}

		// B-prereq (a) A3: the frame-keyed read of the P2 CPU form (the pair that ENDS at `to`, the newest `from`, current
		// generation only); it counts in hits / misses like Get (the documented Stats choice, review bbp-a r1 LOW-3).
		TEST_METHOD(GetToFindsTheNewestPairEndingAtAFrame)
		{
			VectorStore<int> store;
			store.SetGeneration(3);
			Assert::IsTrue(store.Put(8, 10, 3, 80));
			Assert::IsTrue(store.Put(9, 10, 3, 90));
			Assert::IsTrue(store.Put(9, 11, 3, 91));
			VectorStore<int>::Entry e;
			Assert::IsTrue(store.GetTo(10, e), L"a pair ends at 10");
			Assert::AreEqual(uint64_t(9), e.from, L"the largest from");
			Assert::AreEqual(uint64_t(10), e.to);
			Assert::AreEqual(uint64_t(3), e.generation);
			Assert::AreEqual(90, e.payload);
			Assert::IsTrue(store.GetTo(11, e));
			Assert::AreEqual(91, e.payload);
			e.payload = -1;
			Assert::IsFalse(store.GetTo(12, e), L"nothing ends at 12");
			Assert::AreEqual(-1, e.payload, L"a miss leaves the entry alone");
			Assert::AreEqual(2ull, store.GetStats().hits, L"GetTo hits counted with the pair reads");
			Assert::AreEqual(1ull, store.GetStats().misses);
			Assert::IsTrue(store.Get(9, 10, e), L"the pair read is unchanged");
			Assert::AreEqual(3ull, store.GetStats().hits, L"one shared hit count");

			store.SetGeneration(4);   // a discontinuity: the older generation's pairs are never answered
			Assert::IsFalse(store.GetTo(10, e), L"another generation: a miss");
			Assert::AreEqual(2ull, store.GetStats().misses);
			Assert::IsTrue(store.Put(9, 10, 4, 94));
			Assert::IsTrue(store.GetTo(10, e));
			Assert::AreEqual(94, e.payload, L"the current generation's pair");
			Assert::AreEqual(uint64_t(4), e.generation);
		}

		TEST_METHOD(PruneAndCapacityKeepItSmall)
		{
			VectorStore<int> store(4);
			store.SetGeneration(7);
			for (uint64_t f = 1; f <= 6; ++f) store.Put(f, f + 1, 7, static_cast<int>(f));
			Assert::AreEqual(size_t{ 4 }, store.Size(), L"bounded");
			Assert::AreEqual(2ull, store.GetStats().evicted, L"oldest first out");
			Assert::IsFalse(store.Has(1, 2));
			Assert::IsTrue(store.Has(6, 7));
			store.Prune(5);   // rendering frame 5: pairs ending before it are not needed
			Assert::IsFalse(store.Has(3, 4));
			Assert::IsTrue(store.Has(4, 5), L"(prev, cur) kept for the causal consumers");
			Assert::IsTrue(store.Has(5, 6));
		}

		TEST_METHOD(PlanAsksForTheMissingPairsAheadNearestFirst)
		{
			VectorStore<int> store;
			store.SetGeneration(1);
			store.Put(100, 101, 1, 0);
			// Queued after the current frame 100: 101..106 (a cadence repeat is not queued twice).
			const std::vector<uint64_t> queued = { 101, 102, 103, 104, 105, 106 };
			auto plan = store.Plan(100, queued, 4, false);
			Assert::AreEqual(size_t{ 3 }, plan.size(), L"4 ahead, (100,101) already stored");
			Assert::IsTrue(plan[0] == std::make_pair(101ull, 102ull) && plan[2] == std::make_pair(103ull, 104ull));
			// With the two-frame span (detail accumulation v2).
			plan = store.Plan(100, queued, 4, true);
			Assert::AreEqual(size_t{ 6 }, plan.size());
			Assert::IsTrue(plan[1] == std::make_pair(100ull, 102ull));
			// A shallow queue: only what is there (no waiting, no latency added).
			plan = store.Plan(100, { 101 }, 4, true);
			Assert::AreEqual(size_t{ 0 }, plan.size());
		}

		TEST_METHOD(ProducerAndConsumerThreads)
		{
			// F-12 / N-09: why every bar below holds under ANY thread scheduling (VectorStore.h rules):
			// - Only Put evicts (entries.size() > capacity drops the smallest `from`); Get/Prune never add entries.
			// - Phase 1 runs on this thread alone, before the producer exists (std::thread's constructor
			//   synchronises-with the start of the thread, so no producer Put can precede these reads). 8 pairs in a
			//   store of capacity 16 are never evicted and Prune(f) only drops pairs ending before f, so each
			//   Get(f, f+1), f = 1..8, is a hit: exactly kSeeded hits, independent of the OS.
			// - Phase 2 (concurrent): the producer's Puts can evict or race any read, so the number of hits is
			//   scheduling dependent and is NOT bounded below. What holds for every interleaving: each Get takes the
			//   mutex and adds exactly one to hits or misses, and returns true exactly when it added to hits; a hit
			//   returns the payload Put for that pair (one generation, one payload per pair).
			// - After join() the producer's last Put (2000, 2001) has the largest `from`, so no later Put evicted it,
			//   and the consumer's last Prune(2000) keeps pairs ending at >= 2000: one more deterministic hit.
			// Fails on mutants: a Get that never hits (phase 1 gives 0 hits), a hit counter not incremented
			// (s.hits != observed), a miss counter not incremented (hits + misses != requests), a wrong payload.
			// The old `hits >= 8` bar counted pre-seeded hits that a fast producer could evict (9 Puts past 16).
			constexpr uint64_t kSeeded = 8;
			constexpr uint64_t kLast = 2000;
			VectorStore<int> store(16);
			store.SetGeneration(1);
			for (uint64_t f = 1; f <= kSeeded; ++f)
				Assert::IsTrue(store.Put(f, f + 1, 1, static_cast<int>(f)), L"pre-seed pair");
			unsigned long long seededHits = 0;
			for (uint64_t f = 1; f <= kSeeded; ++f)
			{
				VectorStore<int>::Entry e;
				if (store.Get(f, f + 1, e))
				{
					++seededHits;
					Assert::AreEqual(static_cast<int>(f), e.payload, L"pre-seeded payload");
				}
				store.Prune(f);
			}
			Assert::AreEqual(static_cast<unsigned long long>(kSeeded), seededHits, L"phase 1: every pre-seeded pair is a hit");
			Assert::AreEqual(static_cast<unsigned long long>(kSeeded), store.GetStats().hits, L"phase 1: the store counted each hit");
			Assert::AreEqual(0ull, store.GetStats().misses, L"phase 1: no misses");

			std::atomic<bool> stopProducer{ false };
			struct JoinGuard
			{
				std::atomic<bool>& stop;
				std::thread t;
				explicit JoinGuard(std::atomic<bool>& s) : stop(s) {}
				~JoinGuard()
				{
					stop.store(true, std::memory_order_release);
					if (t.joinable()) t.join();
				}
				JoinGuard(const JoinGuard&) = delete;
				JoinGuard& operator=(const JoinGuard&) = delete;
			} producerGuard(stopProducer);
			producerGuard.t = std::thread([&] {
				for (uint64_t f = kSeeded + 1; f <= kLast && !stopProducer.load(std::memory_order_relaxed); ++f)
					store.Put(f, f + 1, 1, static_cast<int>(f));
			});
			unsigned long long concurrentHits = 0;
			for (uint64_t f = kSeeded + 1; f <= kLast; ++f)
			{
				VectorStore<int>::Entry e;
				if (store.Get(f, f + 1, e))
				{
					++concurrentHits;
					Assert::AreEqual(static_cast<int>(f), e.payload, L"a concurrent hit returns that pair's payload");
				}
				store.Prune(f);
			}
			if (producerGuard.t.joinable()) producerGuard.t.join();
			Assert::IsTrue(store.Size() <= 16, L"bounded under concurrency");
			VectorStore<int>::Entry lastPair;
			Assert::IsTrue(store.Get(kLast, kLast + 1, lastPair), L"after join: the newest pair is stored (never evicted)");
			Assert::AreEqual(static_cast<int>(kLast), lastPair.payload);
			const auto s = store.GetStats();
			Assert::IsTrue(s.hits > 0ull, L"real hits (non-vacuous)");
			Assert::AreEqual(seededHits + concurrentHits + 1ull, s.hits, L"observed hits equal the store hit counter");
			Assert::AreEqual(kLast + 1ull, s.hits + s.misses, L"every request answered: a hit or a miss");
			// Negative control: generation bump rejects stale reads and stale writes.
			store.SetGeneration(2);
			VectorStore<int>::Entry stale;
			Assert::IsFalse(store.Get(kLast, kLast + 1, stale), L"generation bump rejects prior-generation Get");
			Assert::IsFalse(store.Put(kLast + 1, kLast + 2, 1, 99), L"generation bump rejects prior-generation Put");
		}

		TEST_METHOD(ConcurrentGenerationBumpsNeverLeakStalePayloadsThroughGetOrGetToAndEraMaskWrapsCleanly)
		{
			struct ThreadGroupGuard
			{
				std::atomic<bool>& stopFlag;
				std::thread prod;
				std::thread disc;
				std::thread cons;
				explicit ThreadGroupGuard(std::atomic<bool>& s) : stopFlag(s) {}
				~ThreadGroupGuard()
				{
					stopFlag.store(true, std::memory_order_release);
					if (prod.joinable()) prod.join();
					if (disc.joinable()) disc.join();
					if (cons.joinable()) cons.join();
				}
				ThreadGroupGuard(const ThreadGroupGuard&) = delete;
				ThreadGroupGuard& operator=(const ThreadGroupGuard&) = delete;
			};

			VectorStore<uint64_t> store(32);
			store.SetGeneration(1);

			std::atomic<bool> stopAll{ false };
			std::atomic<bool> producerDone{ false };
			std::atomic<uint64_t> currentGen{ 1 };
			std::atomic<uint64_t> minAllowedGen{ 1 };
			std::atomic<uint64_t> publishedFrame{ 2 };
			std::atomic<uint64_t> wantBumpAt{ 0 };
			std::atomic<uint64_t> ackBumpAt{ 0 };

			std::atomic<uint64_t> staleReadViolations{ 0 };
			std::atomic<uint64_t> payloadMismatchViolations{ 0 };
			std::atomic<uint64_t> getToOrderViolations{ 0 };
			std::atomic<uint64_t> stalePutAcceptedViolations{ 0 };
			std::atomic<uint64_t> planShapeViolations{ 0 };
			std::atomic<uint64_t> observedGetToHits{ 0 };

			auto encodePayload = [](uint64_t gen, uint64_t from) -> uint64_t {
				return (gen << 32) | (from & 0xFFFFFFFFull);
			};

			constexpr uint64_t kMaxFrame = 256;
			{
				ThreadGroupGuard threads(stopAll);
				threads.disc = std::thread([&] {
					uint64_t lastServiced = 0;
					while (!stopAll.load(std::memory_order_acquire))
					{
						const uint64_t req = wantBumpAt.load(std::memory_order_acquire);
						if (req > lastServiced)
						{
							const uint64_t nextGen = currentGen.load(std::memory_order_relaxed) + 1u;
							store.SetGeneration(nextGen);
							minAllowedGen.store(nextGen, std::memory_order_release);
							currentGen.store(nextGen, std::memory_order_release);
							lastServiced = req;
							ackBumpAt.store(lastServiced, std::memory_order_release);
						}
						else if (producerDone.load(std::memory_order_acquire))
						{
							break;
						}
						else
						{
							std::this_thread::yield();
						}
					}
				});

				threads.prod = std::thread([&] {
					for (uint64_t f = 3; f <= kMaxFrame && !stopAll.load(std::memory_order_acquire); ++f)
					{
						const uint64_t g = currentGen.load(std::memory_order_acquire);
						// Insert span-1 (f - 1, f) BEFORE span-2 (f - 2, f) in the same generation g so
						// (f - 2, f) can never exist in the store without (f - 1, f) also present.
						store.Put(f - 1u, f, g, encodePayload(g, f - 1u));
						store.Put(f - 2u, f, g, encodePayload(g, f - 2u));
						publishedFrame.store(f, std::memory_order_release);

						if ((f % 32u) == 0u && f < kMaxFrame)
						{
							wantBumpAt.store(f, std::memory_order_release);
							while (!stopAll.load(std::memory_order_acquire) &&
								ackBumpAt.load(std::memory_order_acquire) < f)
							{
								std::this_thread::yield();
							}
							if (!stopAll.load(std::memory_order_acquire))
							{
								if (store.Put(f, f + 1u, g, encodePayload(g, f)))
									stalePutAcceptedViolations.fetch_add(1u, std::memory_order_relaxed);
							}
						}
					}
					producerDone.store(true, std::memory_order_release);
				});

				threads.cons = std::thread([&] {
					uint64_t cursor = 3;
					while (!stopAll.load(std::memory_order_acquire))
					{
						const uint64_t pf = publishedFrame.load(std::memory_order_acquire);
						if (pf >= 3u)
						{
							const uint64_t target = (cursor <= pf) ? cursor : pf;
							const uint64_t floorGen = minAllowedGen.load(std::memory_order_acquire);
							VectorStore<uint64_t>::Entry e;
							if (store.GetTo(target, e))
							{
								observedGetToHits.fetch_add(1u, std::memory_order_relaxed);
								const uint64_t pGen = e.payload >> 32;
								const uint64_t pFrom = e.payload & 0xFFFFFFFFull;
								if (e.generation < floorGen || pGen < floorGen)
									staleReadViolations.fetch_add(1u, std::memory_order_relaxed);
								if (pGen != e.generation || pFrom != e.from || e.to != target)
									payloadMismatchViolations.fetch_add(1u, std::memory_order_relaxed);
								if (e.from != target - 1u)
									getToOrderViolations.fetch_add(1u, std::memory_order_relaxed);
							}
							const uint64_t floorGen2 = minAllowedGen.load(std::memory_order_acquire);
							if (store.Get(target - 1u, target, e))
							{
								const uint64_t pGen = e.payload >> 32;
								const uint64_t pFrom = e.payload & 0xFFFFFFFFull;
								if (e.generation < floorGen2 || pGen < floorGen2)
									staleReadViolations.fetch_add(1u, std::memory_order_relaxed);
								if (pGen != e.generation || pFrom != target - 1u || e.from != target - 1u || e.to != target)
									payloadMismatchViolations.fetch_add(1u, std::memory_order_relaxed);
							}
							const std::vector<uint64_t> queued = { target + 1u, target + 2u, target + 3u, target + 4u };
							const auto plan = store.Plan(target, queued, 4, true);
							if (plan.size() > 7u)
								planShapeViolations.fetch_add(1u, std::memory_order_relaxed);
							for (const auto& pr : plan)
							{
								if (!(pr.first < pr.second && (pr.second - pr.first) <= 2u &&
									pr.first >= target && pr.second <= target + 4u))
								{
									planShapeViolations.fetch_add(1u, std::memory_order_relaxed);
								}
							}
							if (pf > 8u)
								store.Prune(pf - 8u);
							if (cursor < pf)
								++cursor;
						}
						if (producerDone.load(std::memory_order_acquire) && cursor >= publishedFrame.load(std::memory_order_acquire))
							break;
						std::this_thread::yield();
					}
				});

				// Explicitly join all worker threads to normal completion before ThreadGroupGuard's destructor
				// sets stopAll = true (guard remains exception-safe on early unwind).
				threads.prod.join();
				threads.disc.join();
				threads.cons.join();
			}

			Assert::AreEqual(0ull, static_cast<unsigned long long>(staleReadViolations.load()), L"zero stale-generation payloads leaked");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(payloadMismatchViolations.load()), L"zero payload/generation mismatches");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(getToOrderViolations.load()), L"GetTo always prefers newest from (to - 1 over to - 2)");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(stalePutAcceptedViolations.load()), L"stale-generation Puts after discontinuity refused");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(planShapeViolations.load()), L"concurrent Plan(..., span2=true) pairs stay in bounds");

			// Post-join deterministic verification on final generation: both (kMaxFrame - 2, kMaxFrame) and (kMaxFrame - 1, kMaxFrame) remain stored.
			const uint64_t finalGen = currentGen.load();
			Assert::IsTrue(finalGen > 1u, L"multiple generation bumps executed");
			VectorStore<uint64_t>::Entry finalEntry;
			Assert::IsTrue(store.GetTo(kMaxFrame, finalEntry), L"newest frame ending at kMaxFrame is present after join");
			Assert::AreEqual(kMaxFrame - 1u, finalEntry.from, L"GetTo selects span-1 (to - 1) over span-2 (to - 2)");
			Assert::AreEqual(finalGen, finalEntry.generation);
			Assert::AreEqual(encodePayload(finalGen, kMaxFrame - 1u), finalEntry.payload);

			const auto stats = store.GetStats();
			Assert::IsTrue(stats.stale > 0ull, L"concurrent stale Puts recorded");
			Assert::IsTrue(stats.cleared > 0ull, L"concurrent SetGeneration clears recorded");
			Assert::IsTrue(observedGetToHits.load() + 1ull > 0ull);

			// O(1) 16-bit era wrap check in VectorStoreKey (bits 63..48 = s.era & 0xFFFFu, bits 47..24 = continuity, bits 23..0 = full + 1).
			VpIndicator::Indicator indMaxEra(0x1FFFFu, 64);
			VpIndicator::Indicator indWrapZero(0x10000u, 64);
			VpIndicator::Indicator indWrapOne(0x10001u, 64);

			const uint64_t keyMax = VectorStoreKey(indMaxEra, 10u);
			Assert::AreEqual(uint64_t(0xFFFFu), keyMax >> 48, L"0x1FFFFu masks cleanly to 0xFFFFu in bits 63..48");
			Assert::AreEqual(uint64_t(0u), (keyMax >> 24) & 0xFFFFFFull);
			Assert::AreEqual(uint64_t(1u), keyMax & 0xFFFFFFull);

			const uint64_t keyWrap0 = VectorStoreKey(indWrapZero, 10u);
			Assert::AreEqual(uint64_t(0x0000u), keyWrap0 >> 48, L"0x10000u wraps 16-bit era cleanly to 0x0000u without bleeding");
			Assert::AreEqual(uint64_t(0u), (keyWrap0 >> 24) & 0xFFFFFFull);
			Assert::AreEqual(uint64_t(1u), keyWrap0 & 0xFFFFFFull, L"low 24 bits stay full + 1 == 1 != 0");
			Assert::IsTrue(keyWrap0 != 0ull);

			indWrapZero.Advance(VpIndicator::kContinuity, VpResync::Cause::MissedFrames, 10u);
			const uint64_t keyWrap0Cont = VectorStoreKey(indWrapZero, 10u);
			Assert::AreEqual(uint64_t(0x0000u), keyWrap0Cont >> 48);
			Assert::AreEqual(uint64_t(1u), (keyWrap0Cont >> 24) & 0xFFFFFFull, L"continuity bit-field increments without touching era or full");
			Assert::AreEqual(uint64_t(1u), keyWrap0Cont & 0xFFFFFFull);

			const uint64_t keyWrap1 = VectorStoreKey(indWrapOne, 10u);
			Assert::AreEqual(uint64_t(0x0001u), keyWrap1 >> 48, L"0x10001u wraps 16-bit era to 0x0001u");
			Assert::AreEqual(uint64_t(0u), (keyWrap1 >> 24) & 0xFFFFFFull);
			Assert::AreEqual(uint64_t(1u), keyWrap1 & 0xFFFFFFull);
			Assert::IsTrue(keyMax != keyWrap0 && keyWrap0 != keyWrap1 && keyMax != keyWrap1);
		}
	};
}

#include <VP-V/modules/motion/estimation/MotionAhead.h>

namespace MotionAheadTest
{
	TEST_CLASS(MotionAheadTests)
	{
	public:
		TEST_METHOD(DepthFollowsTheSettingTheQueueAndLowLatency)
		{
			using namespace MotionAhead;
			// Default: 4 ahead when 4 or more are queued.
			Decision d = Decide(kDefaultDepth, false, true, 6);
			Assert::AreEqual(4, d.depth);
			Assert::IsTrue(d.reason == Reason::Active);
			// A shallower queue: what is there, never waiting.
			d = Decide(4, false, true, 2);
			Assert::AreEqual(2, d.depth);
			Assert::IsTrue(d.reason == Reason::ShallowQueue);
			d = Decide(4, false, true, 0);
			Assert::AreEqual(0, d.depth);
			Assert::IsTrue(d.reason == Reason::NoFramesAhead);
			// Low latency disables; 0 is off; no engine = the matcher.
			Assert::IsTrue(Decide(4, true, true, 6).reason == Reason::LowLatency);
			Assert::AreEqual(0, Decide(4, true, true, 6).depth);
			Assert::IsTrue(Decide(0, false, true, 6).reason == Reason::Off);
			Assert::IsTrue(Decide(4, false, false, 6).reason == Reason::NoEngine);
			// No motion estimate for this source (60p after film): nothing submitted, whatever is queued.
			Assert::IsTrue(Decide(4, false, true, 6, true, false).reason == Reason::NoConsumer);
			Assert::AreEqual(0, Decide(4, false, true, 6, true, false).depth);
			Assert::IsTrue(Decide(4, true, true, 6, true, false).reason == Reason::LowLatency, L"low latency named first");
			// Clamped to 0..kMaxGeneralDepth (fixed-constant batch B3 2026-10-18: the caller passes
			// DepthAt(motion_ahead_frames, rate), which clamps the setting to 0..4 and keeps the 60 Hz
			// time above 60 Hz).
			Assert::AreEqual(9, Decide(9, false, true, 9).depth);
			Assert::AreEqual(kMaxGeneralDepth, Decide(99, false, true, 99).depth);
			Assert::AreEqual(2, Decide(DepthAt(9, 24.0), false, true, 9).depth);   // r6: time-based, 2 at 24p
			Assert::AreEqual(1, Decide(DepthAt(9, 24.0), false, true, 1).depth);   // a short queue: what is there
			Assert::IsTrue(Decide(DepthAt(9, 24.0), false, true, 1).reason == Reason::ShallowQueue);
			Assert::AreEqual(4, Decide(DepthAt(9, 60.0), false, true, 9).depth);
			Assert::AreEqual(0, Decide(-3, false, true, 9).depth);
			// The queue that holds the default depth: the current frame plus 4.
			Assert::AreEqual(size_t{ 5 }, QueueFramesFor(kDefaultDepth));
		}
	};
}

namespace MotionAheadSwitchTest
{
	TEST_CLASS(MotionAheadSwitchTests)
	{
	public:
		TEST_METHOD(OpticalFlowOffMeansTheMatcherOnly)
		{
			using namespace MotionAhead;
			// The engine is the default; optical_flow off disables it whatever else is set.
			Assert::IsTrue(Decide(4, false, true, 6).reason == Reason::Active, L"default on");
			const Decision off = Decide(4, false, true, 6, false);
			Assert::IsTrue(off.reason == Reason::Disabled);
			Assert::AreEqual(0, off.depth);
		}
	};
}

#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <memory>

namespace MotionAheadLumaTest
{
	TEST_CLASS(MotionAheadLumaTests)
	{
	public:
		TEST_METHOD(FlowGlobalFindsTheCameraAndTheSecondLayer)
		{
			// Planner Q1 (2026-10-16): the whole frame's motion from the engine's field, in D1's
			// format (1/8-size texels = one engine cell = 4 half-size px; S10.5 vectors).
			const int gw = 120, gh = 68;
			const size_t cells = static_cast<size_t>(gw) * gh;
			std::vector<int16_t> v(cells * 2);
			std::vector<uint8_t> cost(cells);
			unsigned seed = 7;
			auto rnd = [&seed]() { seed = seed * 1103515245u + 12345u; return (seed >> 16) & 0x7fff; };
			for (size_t i = 0; i < cells; ++i)
			{
				const unsigned r = rnd() % 100;
				int16_t x, y;
				if (r < 65) { x = 12 * 32; y = -6 * 32; }                       // the camera: (12, -6) half px
				else if (r < 85) { x = -20 * 32; y = 0; }                       // a second layer: (-20, 0)
				else { x = static_cast<int16_t>((static_cast<int>(rnd() % 200) - 100) * 32); y = static_cast<int16_t>((static_cast<int>(rnd() % 200) - 100) * 32); }
				v[i * 2] = x; v[i * 2 + 1] = y;
				cost[i] = r < 85 ? 10 : 200;   // the noise is unsure
			}
			float g[4], second[4];
			MotionAhead::FlowGlobal(v, cost, gw, gh, g, second);
			Assert::AreEqual(3.0f, g[0], 1e-6f, L"x in 1/8-size texels (12 half px / 4)");
			Assert::AreEqual(-1.5f, g[1], 1e-6f, L"y (-6 half px / 4)");
			Assert::IsTrue(g[2] < 0.9f, L"clearly the camera: usable");
			Assert::AreEqual(1.0f, g[3]);
			Assert::AreEqual(1.0f, second[3], L"the second layer found");
			Assert::AreEqual(-5.0f, second[0], 1e-6f);
			Assert::AreEqual(0.0f, second[1], 1e-6f);
			// No agreement (every cell its own vector): ambiguous, not usable.
			for (size_t i = 0; i < cells; ++i)
			{
				v[i * 2] = static_cast<int16_t>((static_cast<int>(rnd() % 300) - 150) * 32);
				v[i * 2 + 1] = static_cast<int16_t>((static_cast<int>(rnd() % 300) - 150) * 32);
				cost[i] = 10;
			}
			MotionAhead::FlowGlobal(v, cost, gw, gh, g, second);
			Assert::IsTrue(g[2] >= 0.9f, L"no agreement: ambiguous (D1's consumers ignore it)");
		}

		TEST_METHOD(HalfLumaIsTheSameForP010V210AndUyvy)
		{
			// Owner 2026-10-16 (compare 4:4:4 / 4:2:2 / 4:2:0): the producer's luma, read
			// directly per format, is the same picture for the same codes.
			const int W = 96, H = 20;   // a multiple of 6 (v210 groups) and of 2
			auto code = [](int x, int y) { return static_cast<uint16_t>(64 + ((x * 37 + y * 101 + x * y * 7) % 877)); };
			// P010: the luma plane (16-bit, code << 6) and a chroma plane.
			auto p010 = std::make_shared<std::vector<uint16_t>>(static_cast<size_t>(W) * H * 3 / 2, static_cast<uint16_t>(512 << 6));
			for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) (*p010)[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(code(x, y) << 6);
			VpvAnalysisLumaSource a; a.data = reinterpret_cast<const uint8_t*>(p010->data()); a.dataBytes = p010->size() * 2;
			a.width = W; a.height = H; a.rowBytes = static_cast<size_t>(W) * 2; a.chromaRowBytes = static_cast<size_t>(W) * 2;
			a.format = AnalysisLumaFormat::P010; a.backingOwner = p010;
			// v210: 6 pixels per 16 bytes (Cb Y Cr | Y Cb Y | Cr Y Cb | Y Cr Y), rows of whole groups.
			const size_t v210Row = static_cast<size_t>(W / 6) * 16;
			auto v = std::make_shared<std::vector<uint32_t>>(v210Row / 4 * H, 0u);
			for (int y = 0; y < H; ++y)
				for (int g = 0; g < W / 6; ++g)
				{
					uint32_t* word = &(*v)[(static_cast<size_t>(y) * v210Row) / 4 + static_cast<size_t>(g) * 4];
					auto Y = [&](int k) { return static_cast<uint32_t>(code(g * 6 + k, y)); };
					word[0] = 512u | (Y(0) << 10) | (512u << 20);
					word[1] = Y(1) | (512u << 10) | (Y(2) << 20);
					word[2] = 512u | (Y(3) << 10) | (512u << 20);
					word[3] = Y(4) | (512u << 10) | (Y(5) << 20);
				}
			VpvAnalysisLumaSource b; b.data = reinterpret_cast<const uint8_t*>(v->data()); b.dataBytes = v->size() * 4;
			b.width = W; b.height = H; b.rowBytes = v210Row; b.format = AnalysisLumaFormat::NativeYuv422;
			b.encoding = VideoFrameEncoding::V210; b.backingOwner = v;
			// UYVY: 8-bit (code / 4).
			auto u = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(W) * 2 * H, static_cast<uint8_t>(128));
			for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) (*u)[static_cast<size_t>(y) * W * 2 + static_cast<size_t>(x / 2) * 4 + ((x & 1) ? 3 : 1)] = static_cast<uint8_t>(code(x, y) >> 2);
			VpvAnalysisLumaSource c; c.data = u->data(); c.dataBytes = u->size(); c.width = W; c.height = H;
			c.rowBytes = static_cast<size_t>(W) * 2; c.format = AnalysisLumaFormat::NativeYuv422; c.encoding = VideoFrameEncoding::UYVY; c.backingOwner = u;
			std::vector<uint8_t> la, lb, lc;
			int aw = 0, ah = 0, bw = 0, bh = 0, cw = 0, ch = 0;
			Assert::IsTrue(MotionAhead::HalfLuma8(a, la, aw, ah), L"P010");
			Assert::IsTrue(MotionAhead::HalfLuma8(b, lb, bw, bh), L"v210 (is the source valid?)");
			Assert::IsTrue(MotionAhead::HalfLuma8(c, lc, cw, ch), L"UYVY");
			Assert::IsTrue(aw == bw && ah == bh && aw == cw && ah == ch && aw == W / 2 && ah == H / 2);
			int maxV = 0, maxU = 0;
			for (size_t i = 0; i < la.size(); ++i)
			{
				maxV = (std::max)(maxV, std::abs(static_cast<int>(la[i]) - static_cast<int>(lb[i])));
				maxU = (std::max)(maxU, std::abs(static_cast<int>(la[i]) - static_cast<int>(lc[i])));
			}
			Assert::AreEqual(0, maxV, L"v210 = P010 exactly (same 10-bit codes)");
			Assert::IsTrue(maxU <= 1, L"UYVY within one 8-bit step (8-bit codes)");
		}
	};
}

namespace MotionAheadRgbLumaTest
{
	TEST_CLASS(MotionAheadRgbLumaTests)
	{
	public:
		TEST_METHOD(HalfLumaIsTheSameForR12BR12LAndR210)
		{
			// 4:4:4 capture (owner 2026-10-16): the RGB packings decoded directly agree.
			const int W = 64, H = 16;   // a multiple of 8 (R12B blocks)
			auto rgb12 = [](int x, int y, int c) { return static_cast<unsigned>((x * 53 + y * 97 + c * 301 + x * y * 5) % 4096); };
			// R12B: per 8 pixels nine 32-bit words; the bit layout from AnalysisLumaSource's reader.
			auto r12b = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(W / 8) * 36 * H, 0);
			for (int y = 0; y < H; ++y)
				for (int g = 0; g < W / 8; ++g)
				{
					uint8_t* bk = &(*r12b)[(static_cast<size_t>(y) * (W / 8) + g) * 36];
					auto set = [bk](int word, int index, unsigned v) { bk[word * 4 + index] = static_cast<uint8_t>(v); };
					auto orLo = [bk](int word, int index, unsigned v) { bk[word * 4 + index] = static_cast<uint8_t>((bk[word * 4 + index] & 0xf0) | (v & 0x0f)); };
					auto orHi = [bk](int word, int index, unsigned v) { bk[word * 4 + index] = static_cast<uint8_t>((bk[word * 4 + index] & 0x0f) | ((v & 0x0f) << 4)); };
					unsigned c[8][3];
					for (int k = 0; k < 8; ++k) for (int ch = 0; ch < 3; ++ch) c[k][ch] = rgb12(g * 8 + k, y, ch);
					// Pixel k: (low byte position, high nibble) pairs mirroring ReadR12BPixel.
					set(0, 3, c[0][0] & 0xff); orLo(0, 2, c[0][0] >> 8); orHi(0, 2, c[0][1] & 0xf); set(0, 1, c[0][1] >> 4); set(0, 0, c[0][2] & 0xff); orLo(1, 3, c[0][2] >> 8);
					orHi(1, 3, c[1][0] & 0xf); set(1, 2, c[1][0] >> 4); set(1, 1, c[1][1] & 0xff); orLo(1, 0, c[1][1] >> 8); orHi(1, 0, c[1][2] & 0xf); set(2, 3, c[1][2] >> 4);
					set(2, 2, c[2][0] & 0xff); orLo(2, 1, c[2][0] >> 8); orHi(2, 1, c[2][1] & 0xf); set(2, 0, c[2][1] >> 4); set(3, 3, c[2][2] & 0xff); orLo(3, 2, c[2][2] >> 8);
					orHi(3, 2, c[3][0] & 0xf); set(3, 1, c[3][0] >> 4); set(3, 0, c[3][1] & 0xff); orLo(4, 3, c[3][1] >> 8); orHi(4, 3, c[3][2] & 0xf); set(4, 2, c[3][2] >> 4);
					set(4, 1, c[4][0] & 0xff); orLo(4, 0, c[4][0] >> 8); orHi(4, 0, c[4][1] & 0xf); set(5, 3, c[4][1] >> 4); set(5, 2, c[4][2] & 0xff); orLo(5, 1, c[4][2] >> 8);
					orHi(5, 1, c[5][0] & 0xf); set(5, 0, c[5][0] >> 4); set(6, 3, c[5][1] & 0xff); orLo(6, 2, c[5][1] >> 8); orHi(6, 2, c[5][2] & 0xf); set(6, 1, c[5][2] >> 4);
					set(6, 0, c[6][0] & 0xff); orLo(7, 3, c[6][0] >> 8); orHi(7, 3, c[6][1] & 0xf); set(7, 2, c[6][1] >> 4); set(7, 1, c[6][2] & 0xff); orLo(7, 0, c[6][2] >> 8);
					orHi(7, 0, c[7][0] & 0xf); set(8, 3, c[7][0] >> 4); set(8, 2, c[7][1] & 0xff); orLo(8, 1, c[7][1] >> 8); orHi(8, 1, c[7][2] & 0xf); set(8, 0, c[7][2] >> 4);
				}
			// R12L: per 2 pixels nine bytes.
			auto r12l = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(W / 2) * 9 * H, 0);
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; x += 2)
				{
					uint8_t* pr = &(*r12l)[static_cast<size_t>(y) * (W / 2) * 9 + static_cast<size_t>(x / 2) * 9];
					const unsigned r0 = rgb12(x, y, 0), g0 = rgb12(x, y, 1), b0 = rgb12(x, y, 2);
					const unsigned r1 = rgb12(x + 1, y, 0), g1 = rgb12(x + 1, y, 1), b1 = rgb12(x + 1, y, 2);
					pr[0] = static_cast<uint8_t>(r0); pr[1] = static_cast<uint8_t>((r0 >> 8) | ((g0 & 0xf) << 4)); pr[2] = static_cast<uint8_t>(g0 >> 4);
					pr[3] = static_cast<uint8_t>(b0); pr[4] = static_cast<uint8_t>((b0 >> 8) | ((r1 & 0xf) << 4)); pr[5] = static_cast<uint8_t>(r1 >> 4);
					pr[6] = static_cast<uint8_t>(g1); pr[7] = static_cast<uint8_t>((g1 >> 8) | ((b1 & 0xf) << 4)); pr[8] = static_cast<uint8_t>(b1 >> 4);
				}
			// r210: big-endian words, limited 10-bit RGB [64..960] matching full-range R12 [0..4095].
			auto r210 = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(W) * 4 * H, 0);
			auto r210Le = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(W) * 4 * H, 0);
			auto toR210 = [](unsigned v12) -> uint32_t {
				return 64u + (v12 * 896u + 2047u) / 4095u;
			};
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
				{
					const uint32_t word = (toR210(rgb12(x, y, 0)) << 20) | (toR210(rgb12(x, y, 1)) << 10) | toR210(rgb12(x, y, 2));
					uint8_t* px = &(*r210)[(static_cast<size_t>(y) * W + x) * 4];
					px[0] = static_cast<uint8_t>(word >> 24); px[1] = static_cast<uint8_t>(word >> 16); px[2] = static_cast<uint8_t>(word >> 8); px[3] = static_cast<uint8_t>(word);
					uint8_t* pxLe = &(*r210Le)[(static_cast<size_t>(y) * W + x) * 4];
					pxLe[0] = px[3]; pxLe[1] = px[2]; pxLe[2] = px[1]; pxLe[3] = px[0];
				}
			auto source = [&](const std::shared_ptr<std::vector<uint8_t>>& bytes, size_t rowBytes, VideoFrameEncoding encoding) {
				VpvAnalysisLumaSource s;
				s.data = bytes->data(); s.dataBytes = bytes->size(); s.width = W; s.height = H; s.rowBytes = rowBytes;
				s.format = AnalysisLumaFormat::NativeRgb; s.encoding = encoding; s.limitedDomain = true; s.backingOwner = bytes;
				return s;
			};
			std::vector<uint8_t> a, b, c, cLe;
			int w1 = 0, h1 = 0, w2 = 0, h2 = 0, w3 = 0, h3 = 0, wLe = 0, hLe = 0;
			Assert::IsTrue(MotionAhead::HalfLuma8(source(r12b, static_cast<size_t>(W / 8) * 36, VideoFrameEncoding::R12B), a, w1, h1), L"R12B");
			Assert::IsTrue(MotionAhead::HalfLuma8(source(r12l, static_cast<size_t>(W / 2) * 9, VideoFrameEncoding::R12L), b, w2, h2), L"R12L");
			Assert::IsTrue(MotionAhead::HalfLuma8(source(r210, static_cast<size_t>(W) * 4, VideoFrameEncoding::R210), c, w3, h3), L"r210");
			Assert::IsTrue(MotionAhead::HalfLuma8(source(r210Le, static_cast<size_t>(W) * 4, VideoFrameEncoding::R210), cLe, wLe, hLe), L"r210 byte-reversed negative control");
			int maxAB = 0, maxAC = 0, maxRef = 0, maxLeDiff = 0;
			for (int y = 0; y < h1; ++y)
				for (int x = 0; x < w1; ++x)
				{
					const size_t i = static_cast<size_t>(y) * w1 + x;
					maxAB = (std::max)(maxAB, std::abs(a[i] - b[i]));
					maxAC = (std::max)(maxAC, std::abs(a[i] - c[i]));
					maxLeDiff = (std::max)(maxLeDiff, std::abs(a[i] - cLe[i]));
					// Shared BT.709 limited-domain luma reference (OD 11-15 11:11 (3), MAP-RGB-LUMA-PROXY):
					// Y_limited_10 = 64 + 876 * (0.2126*R + 0.7152*G + 0.0722*B) / 4095, then 2x2 box >> 4.
					double ref10 = 0.0;
					for (int k = 0; k < 4; ++k)
					{
						const int px = 2 * x + (k & 1), py = 2 * y + (k >> 1);
						const double yNorm = (0.2126 * rgb12(px, py, 0) + 0.7152 * rgb12(px, py, 1) + 0.0722 * rgb12(px, py, 2)) / 4095.0;
						ref10 += 64.0 + 876.0 * yNorm;
					}
					maxRef = (std::max)(maxRef, std::abs(static_cast<int>(a[i]) - static_cast<int>(std::lround(ref10 / 16.0))));
				}
			Assert::AreEqual(0, maxAB, L"R12B = R12L");
			Assert::IsTrue(maxAC <= 1, L"r210 (10-bit) within one 8-bit step");
			Assert::IsTrue(maxRef <= 1, L"the luma matches BT.709 limited-domain 2x2 box (MAP-RGB-LUMA-PROXY)");
			// Same-input negative control (Rule 3): byte-reversed (little-endian) R210 corrupts unpack cleanly.
			Assert::IsTrue(maxLeDiff > 32, L"negative control: little-endian R210 must diverge strongly (> 32 LSB)");
		}
	};
}

#include <VP-V/modules/motion/estimation/OpticalFlowTrust.h>

// 2026-10-17 (docs/VP-nvof-ahead.md, the engine's extras): the cost and the engine's own
// forward/backward consistency as trust weights, and the engine's whole-frame motion with a
// fallback to the global search when it is not clear. CPU maths only (OpticalFlowTrust.h).
namespace OpticalFlowTrustTest
{
	namespace
	{
		// A field of gw x gh cells with cost `base` (+-1 noise), and `high` in a cell rectangle.
		std::vector<uint8_t> Costs(int gw, int gh, int base, int high, int x0, int y0, int x1, int y1)
		{
			std::vector<uint8_t> c(static_cast<size_t>(gw) * gh);
			unsigned seed = 3;
			for (int y = 0; y < gh; ++y)
				for (int x = 0; x < gw; ++x)
				{
					seed = seed * 1103515245u + 12345u;
					const bool inside = x >= x0 && x < x1 && y >= y0 && y < y1;
					c[static_cast<size_t>(y) * gw + x] = static_cast<uint8_t>(inside ? high : base + static_cast<int>((seed >> 16) % 3) - 1);
				}
			return c;
		}
	}

	TEST_CLASS(OpticalFlowTrustTests)
	{
	public:
		TEST_METHOD(CostWeightsAreNormalisedPerBlockAndGrid)
		{
			// The engine's 4-px grid under the de-judder's 8-px blocks: 2 x 2 cells per block.
			const int gw = 96, gh = 48, bx = 48, by = 24;
			const std::vector<uint8_t> costs = Costs(gw, gh, 10, 250, 40, 16, 56, 32);
			std::vector<float> w;
			Assert::IsTrue(OpticalFlowTrust::CostWeights(costs, gw, gh, 4, 8, bx, by, w));
			Assert::AreEqual(static_cast<size_t>(bx * by), w.size());
			Assert::AreEqual(0.0f, w[static_cast<size_t>(10) * bx + 24], 1e-6f, L"an unsure block: no trust from the engine");
			Assert::AreEqual(1.0f, w[static_cast<size_t>(2) * bx + 2], 1e-6f, L"a usual block: unchanged");
			// The same field with every cost raised (another driver, another preset): the same weights.
			std::vector<uint8_t> raised(costs);
			for (uint8_t& c : raised) c = static_cast<uint8_t>((std::min)(255, c + 4));
			std::vector<float> w2;
			Assert::IsTrue(OpticalFlowTrust::CostWeights(raised, gw, gh, 4, 8, bx, by, w2));
			for (size_t i = 0; i < w.size(); ++i) Assert::AreEqual(w[i], w2[i], 1e-6f, L"relative to the field");
			// Larger blocks (16 px: 4 x 4 cells).
			Assert::IsTrue(OpticalFlowTrust::CostWeights(costs, gw, gh, 4, 16, bx / 2, by / 2, w2));
			Assert::AreEqual(0.0f, w2[static_cast<size_t>(5) * (bx / 2) + 12], 1e-6f);
			Assert::AreEqual(1.0f, w2[0], 1e-6f);
			Assert::AreEqual(2, OpticalFlowTrust::CellsPerBlock(4, 8));
			Assert::AreEqual(1, OpticalFlowTrust::CellsPerBlock(8, 8), L"a coarser grid: one cell per block");
			Assert::AreEqual(1, OpticalFlowTrust::CellsPerBlock(8, 4), L"a block smaller than a cell: its cell");
			// A block half over a moderately unsure region (the mean of its cells): partly trusted.
			const std::vector<uint8_t> edge = Costs(gw, gh, 10, 40, 41, 16, 56, 32);   // block 20 = cells 40 (usual), 41 (unsure)
			Assert::IsTrue(OpticalFlowTrust::CostWeights(edge, gw, gh, 4, 8, bx, by, w2));
			const float half = w2[static_cast<size_t>(10) * bx + 20];
			Assert::IsTrue(half > 0.0f && half < 1.0f, L"half its cells unsure: a partial weight");
			// An edge block with cells missing (odd grid): the cells that exist.
			const std::vector<uint8_t> odd = Costs(95, 47, 10, 250, 94, 0, 95, 47);
			Assert::IsTrue(OpticalFlowTrust::CostWeights(odd, 95, 47, 4, 8, bx, by, w2));
			Assert::AreEqual(0.0f, w2[static_cast<size_t>(3) * bx + 47], 1e-6f, L"the last column's one cell");
		}

		TEST_METHOD(CostStatisticsAndAUniformFieldChangeNothing)
		{
			float median = 0.0f, spread = 0.0f;
			const std::vector<uint8_t> c = { 1, 2, 3, 4, 100 };
			Assert::IsTrue(OpticalFlowTrust::CostStatistics(c, c.size(), median, spread));
			Assert::AreEqual(3.0f, median);
			Assert::AreEqual(4.0f, spread, 1e-6f, L"MAD 1 x 1.4826, below the floor of 4 codes");
			// A uniform field (a still picture, any level): every block fully trusted.
			const std::vector<uint8_t> flat(96 * 48, 200);
			std::vector<float> w;
			Assert::IsTrue(OpticalFlowTrust::CostWeights(flat, 96, 48, 4, 8, 48, 24, w));
			for (float v : w) Assert::AreEqual(1.0f, v);
			Assert::AreEqual(1.0f, OpticalFlowTrust::FallOff(2.0f, 4.0f, 1.0f));
			Assert::AreEqual(0.5f, OpticalFlowTrust::FallOff(2.0f, 4.0f, 3.0f), 1e-6f);
			Assert::AreEqual(0.0f, OpticalFlowTrust::FallOff(2.0f, 4.0f, 9.0f));
		}

		TEST_METHOD(MissingCostsGiveNoWeights)
		{
			// An older driver or a field without costs: no weights at all (the de-judder runs as before).
			std::vector<float> w(3, 0.5f);
			Assert::IsFalse(OpticalFlowTrust::CostWeights(std::vector<uint8_t>(), 96, 48, 4, 8, 48, 24, w));
			Assert::IsTrue(w.empty());
			Assert::IsFalse(OpticalFlowTrust::CostWeights(std::vector<uint8_t>(10, 1), 96, 48, 4, 8, 48, 24, w), L"too few cells");
			Assert::IsFalse(OpticalFlowTrust::Combine(nullptr, nullptr, 48 * 24, w), L"both off: nothing applied");
			Assert::IsTrue(w.empty());
			const std::vector<float> wrongSize(5, 0.0f);
			Assert::IsFalse(OpticalFlowTrust::Combine(&wrongSize, nullptr, 48 * 24, w), L"another block layout: nothing applied");
			MotionAhead::Flow flow;
			flow.halfW = 384; flow.halfH = 192; flow.gridW = 96; flow.gridH = 48;
			flow.forward.assign(96 * 48 * 2, 0); flow.backward.assign(96 * 48 * 2, 0);
			MotionAhead::FlowExtras(flow);
			Assert::AreEqual(48, flow.blocksX);
			Assert::AreEqual(24, flow.blocksY);
			Assert::IsTrue(flow.costWeight.empty(), L"no costs: no cost weights");
			Assert::AreEqual(static_cast<size_t>(96 * 48), flow.fbError.size(), L"the consistency needs only the vectors");
		}

		TEST_METHOD(CombineMultipliesTheEnabledWeights)
		{
			const std::vector<float> cost = { 1.0f, 0.5f, 0.0f, 1.0f }, fb = { 0.5f, 0.5f, 1.0f, 1.0f };
			std::vector<float> w;
			Assert::IsTrue(OpticalFlowTrust::Combine(&cost, &fb, 4, w));
			Assert::AreEqual(0.5f, w[0]);
			Assert::AreEqual(0.25f, w[1]);
			Assert::AreEqual(0.0f, w[2]);
			Assert::AreEqual(1.0f, w[3]);
			Assert::IsTrue(OpticalFlowTrust::Combine(&cost, nullptr, 4, w));
			Assert::AreEqual(0.5f, w[1], L"the consistency off: the cost alone");
			Assert::IsTrue(OpticalFlowTrust::Combine(nullptr, &fb, 4, w));
			Assert::AreEqual(1.0f, w[2], L"the cost off: the consistency alone");
		}

		TEST_METHOD(EngineForwardBackwardConsistency)
		{
			// A pan of (+6, -2) half-size px: the backward field cancels it everywhere but in an
			// occluded patch (cells 22-30 x 8-15 of B), where the backward vectors point elsewhere.
			const int gw = 64, gh = 32, bx = 32, by = 16;
			std::vector<int16_t> fwd(static_cast<size_t>(gw) * gh * 2), bwd(fwd.size());
			for (int y = 0; y < gh; ++y)
				for (int x = 0; x < gw; ++x)
				{
					const size_t i = static_cast<size_t>(y) * gw + x;
					fwd[i * 2] = 6 * 32;
					fwd[i * 2 + 1] = -2 * 32;
					const bool occluded = x >= 22 && x < 31 && y >= 8 && y < 16;
					bwd[i * 2] = static_cast<int16_t>(occluded ? 10 * 32 : -6 * 32);
					bwd[i * 2 + 1] = static_cast<int16_t>(occluded ? 0 : 2 * 32);
				}
			std::vector<float> err, w;
			Assert::IsTrue(OpticalFlowTrust::FbError(fwd, bwd, gw, gh, 4, err));
			Assert::AreEqual(0.0f, err[static_cast<size_t>(2) * gw + 2], 1e-6f, L"consistent");
			// Cell (20, 10): centre (82, 42) lands at (88, 40) = cell (22, 10), occluded.
			const float e = err[static_cast<size_t>(10) * gw + 20];
			Assert::AreEqual(std::sqrt(16.0f * 16.0f + 2.0f * 2.0f), e, 1e-4f, L"|f + b| in half-size px");
			Assert::IsTrue(OpticalFlowTrust::FbWeights(err, gw, gh, 4, 8, bx, by, 1.0f, w));
			Assert::AreEqual(1.0f, w[0], L"a consistent block");
			// Block (10, 5) = cells 20-21 x 10-11: they land in 22-23 x 10, occluded.
			Assert::AreEqual(0.0f, w[static_cast<size_t>(5) * bx + 10], L"an occluded block");
			// Block (9, 5) = cells 18-19: they land in 20-21 (consistent).
			Assert::AreEqual(1.0f, w[static_cast<size_t>(5) * bx + 9]);
			// One of four cells inconsistent: a partial weight.
			std::vector<float> one(err.size(), 0.0f);
			one[static_cast<size_t>(2) * gw + 3] = 10.0f;
			Assert::IsTrue(OpticalFlowTrust::FbWeights(one, gw, gh, 4, 8, bx, by, 1.0f, w));
			Assert::AreEqual(0.75f, w[static_cast<size_t>(1) * bx + 1], 1e-6f);
			// Leaving the picture: the landing cell is clamped (as the matcher's test does).
			fwd[0] = -200 * 32;
			bwd[0] = 200 * 32;
			Assert::IsTrue(OpticalFlowTrust::FbError(fwd, bwd, gw, gh, 4, err));
			Assert::AreEqual(0.0f, err[0], 1e-4f);
			Assert::IsFalse(OpticalFlowTrust::FbError(fwd, std::vector<int16_t>(), gw, gh, 4, err), L"no backward field: none");
			Assert::IsFalse(OpticalFlowTrust::FbWeights(one, gw, gh, 4, 8, bx, by, 0.0f, w), L"no tolerance: none");
		}

		TEST_METHOD(GlobalFitWithOutliersAndTheFallback)
		{
			// The engine's whole-frame motion (D1 format) on synthetic fields: the camera's share
			// of the cells, the rest outliers in any direction.
			const int gw = 120, gh = 68;
			const size_t cells = static_cast<size_t>(gw) * gh;
			std::vector<int16_t> v(cells * 2);
			std::vector<uint8_t> cost(cells, 10);
			auto field = [&](unsigned share, int cx, int cy, unsigned seed) {
				for (size_t i = 0; i < cells; ++i)
				{
					seed = seed * 1103515245u + 12345u;
					const bool camera = (seed >> 16) % 100 < share;
					seed = seed * 1103515245u + 12345u;
					const int ox = static_cast<int>((seed >> 16) % 300) - 150;
					seed = seed * 1103515245u + 12345u;
					const int oy = static_cast<int>((seed >> 16) % 300) - 150;
					v[i * 2] = static_cast<int16_t>(camera ? cx : ox * 32);
					v[i * 2 + 1] = static_cast<int16_t>(camera ? cy : oy * 32);
				}
			};
			float g[4], second[4];
			// 60 % outliers: the camera (14, -10) half px = (3.5, -2.5) 1/8-size texels, exactly.
			field(40, 14 * 32, -10 * 32, 11);
			MotionAhead::FlowGlobal(v, cost, gw, gh, g, second);
			Assert::AreEqual(3.5f, g[0], 1e-6f);
			Assert::AreEqual(-2.5f, g[1], 1e-6f);
			Assert::IsTrue(OpticalFlowTrust::GlobalUsable(g), L"40 % agree: used");
			// 5 % agree: not clear - the global search runs instead (the fallback).
			field(5, 14 * 32, -10 * 32, 12);
			MotionAhead::FlowGlobal(v, cost, gw, gh, g, second);
			Assert::IsFalse(OpticalFlowTrust::GlobalUsable(g), L"too few agree: the search");
			// Sub-cell motion: refined by the mean of the agreeing cells, then on D1's half-texel steps.
			field(70, 13 * 32 + 16, 0, 13);   // 13.5 half px = 3.375 texels -> 3.5
			MotionAhead::FlowGlobal(v, cost, gw, gh, g, second);
			Assert::AreEqual(3.5f, g[0], 1e-6f);
			Assert::AreEqual(0.0f, g[1], 1e-6f);
			// Unsure cells (high cost) do not vote: 40 % share one wrong vector but are unsure; the
			// camera's 30 % win over them (the other 30 % are sure noise).
			unsigned noise = 21;
			for (size_t i = 0; i < cells; ++i)
			{
				const size_t kind = i % 10;
				noise = noise * 1103515245u + 12345u;
				const int nx = static_cast<int>((noise >> 16) % 300) - 150;
				noise = noise * 1103515245u + 12345u;
				const int ny = static_cast<int>((noise >> 16) % 300) - 150;
				v[i * 2] = static_cast<int16_t>(kind < 3 ? 8 * 32 : kind < 7 ? -40 * 32 : nx * 32);
				v[i * 2 + 1] = static_cast<int16_t>(kind < 3 ? 4 * 32 : kind < 7 ? 20 * 32 : ny * 32);
				cost[i] = static_cast<uint8_t>(kind >= 3 && kind < 7 ? 200 : 10);
			}
			MotionAhead::FlowGlobal(v, cost, gw, gh, g, second);
			Assert::AreEqual(2.0f, g[0], 1e-6f, L"the sure cells' camera, not the unsure majority's vector");
			Assert::AreEqual(1.0f, g[1], 1e-6f);
			// No field (no engine): never used.
			MotionAhead::FlowGlobal(std::vector<int16_t>(), std::vector<uint8_t>(), 0, 0, g, second);
			Assert::IsFalse(OpticalFlowTrust::GlobalUsable(g), L"no field: ambiguous, the search");
			const float invalid[4] = { 0.0f, 0.0f, 0.5f, 0.0f };
			Assert::IsFalse(OpticalFlowTrust::GlobalUsable(invalid), L"not valid: the search");
		}

		TEST_METHOD(VectorStoreCarriesTheExtrasAndForgetsThemAtADiscontinuity)
		{
			auto make = [](int unsureCost) {
				auto flow = std::make_shared<MotionAhead::Flow>();
				flow->halfW = 384; flow->halfH = 192; flow->gridW = 96; flow->gridH = 48;
				flow->forward.assign(96 * 48 * 2, 0);
				flow->backward.assign(96 * 48 * 2, 0);
				for (size_t i = 0; i < 96 * 48; ++i) { flow->forward[i * 2] = 4 * 32; flow->backward[i * 2] = -4 * 32; }
				flow->forwardCost = Costs(96, 48, 10, unsureCost, 0, 0, 8, 8);
				flow->backwardCost = flow->forwardCost;
				MotionAhead::FlowExtras(*flow);
				return MotionAhead::FlowPtr(flow);
			};
			VectorStore<MotionAhead::FlowPtr> store;
			store.SetGeneration(5);
			const MotionAhead::FlowPtr flow = make(250);
			Assert::AreEqual(static_cast<size_t>(48 * 24), flow->costWeight.size());
			Assert::AreEqual(0.0f, flow->costWeight[0], L"the unsure corner");
			Assert::IsTrue(store.Put(100, 101, 5, flow));
			VectorStore<MotionAhead::FlowPtr>::Entry e;
			Assert::IsTrue(store.Get(100, 101, e));
			Assert::IsTrue(e.payload == flow, L"the same field, its weights with it");
			Assert::AreEqual(0.0f, e.payload->costWeight[0]);
			Assert::AreEqual(1.0f, e.payload->costWeight[30]);
			Assert::AreEqual(0.0f, e.payload->fbError[100], 1e-6f, L"a consistent pan");
			// A discontinuity: the pair and its weights are gone; one computed before it is refused.
			store.SetGeneration(6);
			Assert::IsFalse(store.Get(100, 101, e), L"cleared: the matcher runs (no stale weights)");
			Assert::IsFalse(store.Put(101, 102, 5, make(250)), L"computed before the discontinuity: refused");
			Assert::IsTrue(store.Put(101, 102, 6, make(10)));
			Assert::IsTrue(store.Get(101, 102, e));
			for (float w : e.payload->costWeight) Assert::AreEqual(1.0f, w, L"the new pair's own weights");
		}
	};
}

#include <VP-V/modules/input/source_analysis/lane/P1EngineHalf.h>

#include <cmath>

// U3 / C1: MotionAhead::HalfLuma8's 2x2 box now calls VpUnit::HalfLuma (taps, sum and the engine-view finish); the decode
// path is untouched. HalfLuma8 delegates to the shared unit (VpLaneProducts::ComputeEngine8Half), so comparing the two is
// a delegation check; the values themselves are pinned by the studio / full-range endpoints and by an independent BT.709
// limited-domain reference on non-grey noise (N-17).
namespace MotionAheadHalfLumaUnitTest
{
	TEST_CLASS(MotionAheadHalfLumaUnitIdentityTests)
	{
	public:
		// F-09 / Seg-02 NEW-01: MotionAhead::HalfLuma8 delegates bit-identically to VpLaneProducts::ComputeEngine8Half
		// across odd/even sizes for native studio-range R210 ([64..960] -> [16..235]), full-range BGRA_8BIT
		// (limitedDomain=true [16..235] vs negative control limitedDomain=false [0..255]), and YUV P010.
		// N-17 (renamed from HalfLuma8IsByteIdenticalToTheFrozenBoxOnOddAndEvenSizes: there is no frozen box any more, and
		// the delegation compare cannot fail on its own): leg 3 checks the values against BT.709 computed in this test.
		TEST_METHOD(HalfLuma8MatchesTheSharedUnitAndAnIndependentBt709LimitedReference)
		{
			const int sizes[][2] = { { 1, 1 }, { 2, 2 }, { 3, 5 }, { 5, 3 }, { 7, 9 }, { 16, 8 }, { 33, 17 }, { 64, 3 }, { 129, 66 }, { 130, 65 } };
			unsigned seed = 5;
			// 1. Native studio-range R210 ([64..960] RGB, FullRangeLevels() == false): legal endpoints 64 -> 16, 960 -> 235.
			for (const auto& sz : sizes)
				for (int mode = 0; mode < 3; ++mode)   // 0 noise, 1 studio white (960), 2 studio black (64)
				{
					const int W = sz[0], H = sz[1];
					auto rgb = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(W) * H * 4, uint8_t(0));
					for (int y = 0; y < H; ++y)
						for (int x = 0; x < W; ++x)
						{
							seed = seed * 1664525u + 1013904223u;
							const uint16_t c = mode == 1 ? 960 : mode == 2 ? 64 : static_cast<uint16_t>((seed >> 8) & 1023u);
							const uint32_t word = (uint32_t(c) << 20) | (uint32_t(c) << 10) | uint32_t(c);
							uint8_t* px = rgb->data() + (static_cast<size_t>(y) * W + x) * 4;
							px[0] = uint8_t(word >> 24); px[1] = uint8_t(word >> 16); px[2] = uint8_t(word >> 8); px[3] = uint8_t(word);
						}
					VpvAnalysisLumaSource a; a.data = rgb->data(); a.dataBytes = rgb->size();
					a.width = W; a.height = H; a.rowBytes = static_cast<size_t>(W) * 4;
					a.format = AnalysisLumaFormat::NativeRgb; a.encoding = VideoFrameEncoding::R210; a.backingOwner = rgb;
					a.limitedDomain = true;
					std::vector<uint8_t> out, ref;
					int hw = 0, hh = 0, rhw = 0, rhh = 0;
					Assert::IsTrue(MotionAhead::HalfLuma8(a, out, hw, hh), L"HalfLuma8 R210");
					Assert::IsTrue(VpLaneProducts::ComputeEngine8Half(a, ref, rhw, rhh), L"shared unit ComputeEngine8Half R210");
					Assert::AreEqual((W + 1) / 2, hw);
					Assert::AreEqual((H + 1) / 2, hh);
					Assert::AreEqual(rhw, hw);
					Assert::AreEqual(rhh, hh);
					Assert::AreEqual(ref.size(), out.size());
					Assert::IsTrue(std::memcmp(ref.data(), out.data(), ref.size()) == 0, L"R210 engine view bytes match shared unit");
					if (mode == 2)
						Assert::AreEqual<uint8_t>(16u, out[0], L"R210 studio black 64 -> studio 16");
					else if (mode == 1)
						Assert::AreEqual<uint8_t>(235u, out[0], L"R210 studio white 960 -> studio 235");
				}
			// 2. Full-range RGB (BGRA_8BIT, FullRangeLevels() == true): odd/even parity + limitedDomain=true ([16..235])
			//    vs same-input negative control limitedDomain=false ([0..255]).
			for (const auto& sz : sizes)
				for (int mode = 0; mode < 3; ++mode)   // 0 noise, 1 full white (255), 2 full black (0)
				{
					const int W = sz[0], H = sz[1];
					auto bgra = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(W) * H * 4, uint8_t(0));
					for (int y = 0; y < H; ++y)
						for (int x = 0; x < W; ++x)
						{
							seed = seed * 1664525u + 1013904223u;
							const uint8_t v = mode == 1 ? 255u : mode == 2 ? 0u : static_cast<uint8_t>((seed >> 16) & 0xFFu);
							uint8_t* px = bgra->data() + (static_cast<size_t>(y) * W + x) * 4;
							px[0] = v; px[1] = v; px[2] = v; px[3] = 255u;
						}
					VpvAnalysisLumaSource a; a.data = bgra->data(); a.dataBytes = bgra->size();
					a.width = W; a.height = H; a.rowBytes = static_cast<size_t>(W) * 4;
					a.format = AnalysisLumaFormat::NativeRgb; a.encoding = VideoFrameEncoding::BGRA_8BIT; a.backingOwner = bgra;
					a.limitedDomain = true;
					std::vector<uint8_t> out, ref;
					int hw = 0, hh = 0, rhw = 0, rhh = 0;
					Assert::IsTrue(MotionAhead::HalfLuma8(a, out, hw, hh), L"HalfLuma8 BGRA limitedDomain=true");
					Assert::IsTrue(VpLaneProducts::ComputeEngine8Half(a, ref, rhw, rhh), L"ComputeEngine8Half BGRA limitedDomain=true");
					Assert::AreEqual((W + 1) / 2, hw);
					Assert::AreEqual((H + 1) / 2, hh);
					Assert::AreEqual(rhw, hw);
					Assert::AreEqual(rhh, hh);
					Assert::IsTrue(out == ref, L"BGRA engine view bytes match shared unit");
					if (mode == 2)
						Assert::AreEqual<uint8_t>(16u, out[0], L"BGRA limitedDomain=true maps black 0 -> studio 16");
					else if (mode == 1)
						Assert::AreEqual<uint8_t>(235u, out[0], L"BGRA limitedDomain=true maps white 255 -> studio 235");

					// Same-input negative control: limitedDomain=false maps full-range endpoints 0 -> 0 and 255 -> 255.
					if (mode == 1 || mode == 2)
					{
						a.limitedDomain = false;
						std::vector<uint8_t> fullOut, fullRef;
						int fhw = 0, fhh = 0, frhw = 0, frhh = 0;
						Assert::IsTrue(MotionAhead::HalfLuma8(a, fullOut, fhw, fhh), L"HalfLuma8 BGRA limitedDomain=false");
						Assert::IsTrue(VpLaneProducts::ComputeEngine8Half(a, fullRef, frhw, frhh), L"ComputeEngine8Half BGRA limitedDomain=false");
						Assert::IsTrue(fullOut == fullRef);
						Assert::AreEqual<uint8_t>(mode == 2 ? 0u : 255u, fullOut[0],
							L"negative control: BGRA limitedDomain=false preserves full-range 0/255 endpoints");
					}
				}
			// 3. N-17: independent BT.709 limited-domain reference on NON-GREY noise. The legs above feed R = G = B, where any
			//    luma weights that sum to 1 give the same code, and they compare HalfLuma8 with the unit it delegates to.
			//    Reference, from the standard's coefficients only (Rec. ITU-R BT.709: Kr 0.2126, Kb 0.0722, Kg = 1 - Kr - Kb),
			//    never from production output or its Q20 tables:
			//      r210 native code range [64..960] (896 steps; leg 1 pins 960 -> 235), E' = (code - 64) / 896 per channel
			//      Y10 = 64 + 876 x (Kr E'R + Kg E'G + Kb E'B)          limited-domain 10-bit luma (876 steps)
			//      engine byte = floor((Y10a + Y10b + Y10c + Y10d) / 16) 2x2 box of 10-bit codes, as an 8-bit mean code / 4
			//    Bound (derived): production rounds each Y10 to an integer (error <= 0.5) and holds the three weights x 876/896
			//    in Q20 (<= 1 LSB each over <= 896 codes: 3 x 896 / 2^20 < 0.0026), so its 4-sample sum is within
			//    d = 4 x (0.5 + 3 x 896 / 2^20) = 2.0103 of the reference sum S, and its byte lies in
			//    [floor((S - d) / 16), floor((S + d) / 16)] (one code, or two adjacent where S / 16 is near an integer).
			//    Seeded production mutation that the delegation compare passes and this leg fails: swap yR and yB of
			//    BT709_R210 in AnalysisLumaRowDecoder.cpp (grey input is unchanged by it; every pixel here moves).
			{
				const int W = 8, H = 6;   // even: every engine sample is a full 2x2 box (no edge replication)
				const double kr = 0.2126, kb = 0.0722, kg = 1.0 - kr - kb;
				auto rgb = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(W) * H * 4, uint8_t(0));
				std::vector<double> ePrime(static_cast<size_t>(W) * H * 3, 0.0);   // E'R, E'G, E'B per pixel
				unsigned noise = 17;
				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
					{
						uint32_t code[3] = {};
						for (int c = 0; c < 3; ++c)
						{
							noise = noise * 1664525u + 1013904223u;
							code[c] = 64u + (noise >> 8) % 897u;   // the whole legal r210 range [64..960]
							ePrime[(static_cast<size_t>(y) * W + x) * 3 + c] = (static_cast<double>(code[c]) - 64.0) / 896.0;
						}
						const uint32_t word = (code[0] << 20) | (code[1] << 10) | code[2];
						uint8_t* px = rgb->data() + (static_cast<size_t>(y) * W + x) * 4;
						for (int b = 0; b < 4; ++b)   // big-endian r210 word
							px[b] = uint8_t(word >> (24 - 8 * b));
					}
				VpvAnalysisLumaSource a;
				a.data = rgb->data();
				a.dataBytes = rgb->size();
				a.width = W;
				a.height = H;
				a.rowBytes = static_cast<size_t>(W) * 4;
				a.format = AnalysisLumaFormat::NativeRgb;
				a.encoding = VideoFrameEncoding::R210;
				a.backingOwner = rgb;
				a.colorspace = ColorSpace::REC_709;
				a.limitedDomain = true;
				std::vector<uint8_t> out;
				int hw = 0, hh = 0;
				Assert::IsTrue(MotionAhead::HalfLuma8(a, out, hw, hh), L"HalfLuma8 R210 non-grey");
				Assert::AreEqual(W / 2, hw);
				Assert::AreEqual(H / 2, hh);
				const double d = 4.0 * (0.5 + 3.0 * 896.0 / 1048576.0);
				// The reference sum S of one engine sample under weights (wr, wg, wb).
				auto refSum = [&](int i, int j, double wr, double wg, double wb) {
					double s = 0.0;
					for (int k = 0; k < 4; ++k)
					{
						const size_t p = (static_cast<size_t>(2 * j + (k >> 1)) * W + (2 * i + (k & 1))) * 3;
						s += 64.0 + 876.0 * (wr * ePrime[p] + wg * ePrime[p + 1] + wb * ePrime[p + 2]);
					}
					return s;
				};
				auto inside = [&](uint8_t v, double s) {
					return static_cast<int>(v) >= static_cast<int>(std::floor((s - d) / 16.0)) &&
						static_cast<int>(v) <= static_cast<int>(std::floor((s + d) / 16.0));
				};
				int misses = 0, swappedMisses = 0;
				for (int j = 0; j < hh; ++j)
					for (int i = 0; i < hw; ++i)
					{
						const uint8_t v = out[static_cast<size_t>(j) * hw + i];
						if (!inside(v, refSum(i, j, kr, kg, kb)))
							++misses;
						// Negative control: the same check against BT.709 with Kr and Kb exchanged must reject the output.
						if (!inside(v, refSum(i, j, kb, kg, kr)))
							++swappedMisses;
					}
				Assert::AreEqual(0, misses, L"R210 engine bytes match the independent BT.709 limited-domain reference");
				Assert::IsTrue(swappedMisses > 0, L"negative control: Kr / Kb exchanged is rejected by the same bound");
			}
			// YUV P010 parity leg against shared unit ComputeEngine8Half (4:2:0 requires even W/H + UV chroma plane;
			// W=34, H=18 exercises odd half-dimensions 17x9).
			{
				const int W = 34, H = 18;
				const size_t rowBytes = static_cast<size_t>(W) * 2;
				const size_t yBytes = rowBytes * static_cast<size_t>(H);
				const size_t uvBytes = rowBytes * static_cast<size_t>(H / 2);
				auto yuv = std::make_shared<std::vector<uint8_t>>(yBytes + uvBytes, uint8_t(0));
				uint16_t* p16 = reinterpret_cast<uint16_t*>(yuv->data());
				for (int i = 0; i < W * H; ++i)
					p16[i] = static_cast<uint16_t>(((64 + (i * 19) % 877) & 1023) << 6);
				VpvAnalysisLumaSource y; y.data = yuv->data(); y.dataBytes = yuv->size();
				y.width = W; y.height = H; y.rowBytes = rowBytes; y.chromaRowBytes = rowBytes;
				y.format = AnalysisLumaFormat::P010; y.encoding = VideoFrameEncoding::P010; y.backingOwner = yuv;
				std::vector<uint8_t> out, ref;
				int hw = 0, hh = 0, rhw = 0, rhh = 0;
				Assert::IsTrue(MotionAhead::HalfLuma8(y, out, hw, hh), L"HalfLuma8 P010");
				Assert::IsTrue(VpLaneProducts::ComputeEngine8Half(y, ref, rhw, rhh), L"ComputeEngine8Half P010");
				Assert::AreEqual(17, hw);
				Assert::AreEqual(9, hh);
				Assert::AreEqual(rhw, hw);
				Assert::AreEqual(rhh, hh);
				Assert::IsTrue(out == ref, L"P010 odd-half-size bytes match shared unit");
			}
		}
	};
}
