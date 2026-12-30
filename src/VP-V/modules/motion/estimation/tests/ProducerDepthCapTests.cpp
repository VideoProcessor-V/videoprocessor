// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Slice 16 D2 (refs/105 s3.4 / s5): ph3 deadline cap, skip-keep-luma, non-continuous next pair,
// lead clamped to kMaxLead (never kRingMaxLead), unknown period = no skip, history-behind-render
// guard, and sustained-behind visibility.
#include "pch.h"
#include <VP-V/core/PublishedSignalBroker.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SkeletonAccess.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/input/source_analysis/lane/LaneCpuProducts.h>
#include <VP-V/modules/motion/estimation/MotionAhead.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/MotionFeed.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "CppUnitTest.h"

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	TEST_CLASS(ProducerDepthCapTests)
	{
	public:
		TEST_METHOD(DeadlineBudgetUsesAheadCapNeverRingMaxLeadAndUnknownPeriodHasNoDeadline)
		{
			const auto t0 = std::chrono::steady_clock::now();
			// Unknown period (0 or negative or NaN) -> zero deadline (never skips).
			Assert::AreEqual(0.0, MotionAhead::DeadlineBudgetMs(4, 0.0), 1e-9);
			Assert::AreEqual(0.0, MotionAhead::DeadlineBudgetMs(4, -16.67), 1e-9);
			const auto dUnknown = MotionAhead::DeadlineFor(t0, 4, 0.0);
			Assert::AreEqual<long long>(0, dUnknown.time_since_epoch().count());
			Assert::IsFalse(MotionAhead::PastDeadline(t0 + std::chrono::hours(1), dUnknown), L"unknown period never expires");

			// Lead above kMaxLead (e.g. kRingMaxLead = 13) is clamped to kMaxLead (6).
			Assert::IsTrue(MotionAhead::kRingMaxLead > MotionAhead::kMaxLead);
			const double capBudget = MotionAhead::DeadlineBudgetMs(MotionAhead::kMaxLead, 16.67);
			const double ringBudget = MotionAhead::DeadlineBudgetMs(MotionAhead::kRingMaxLead, 16.67);
			Assert::AreEqual(capBudget, ringBudget, 1e-9, L"lead clamped to kMaxLead, never kRingMaxLead");
			Assert::AreEqual(static_cast<double>(MotionAhead::kMaxLead) * 16.67, ringBudget, 1e-9);
			Assert::AreEqual(16.67, MotionAhead::DeadlineBudgetMs(0, 16.67), 1e-9, L"minimum lead of 1");
		}

		TEST_METHOD(NoSkipWhenSlackIsPositiveOrPeriodUnknown)
		{
			struct ProducerStopGuard
			{
				MotionAhead::Producer& p;
				explicit ProducerStopGuard(MotionAhead::Producer& prod) : p(prod) {}
				~ProducerStopGuard() { p.Stop(); }
				ProducerStopGuard(const ProducerStopGuard&) = delete;
				ProducerStopGuard& operator=(const ProducerStopGuard&) = delete;
			};

			std::atomic<int> calls{ 0 };
			auto seam = std::make_shared<MotionAhead::Producer::TestEngine>();
			seam->job = [&](uint64_t, uint64_t) {
				++calls;
				return true;
			};
			MotionAhead::Producer producer;
			ProducerStopGuard stopGuard(producer);
			Assert::IsTrue(producer.StartForTest(seam));
			producer.SetDepth(4);
			producer.SetLead(4);
			producer.SetSourcePeriodMs(1000.0);   // 4 s deadline: plenty of slack

			AnalysisLumaSource empty;
			for (uint64_t s = 1; s <= 5; ++s)
				producer.Submit(s, 1, empty);
			const auto waitUntil = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (producer.GetStats().pairs < 4 && std::chrono::steady_clock::now() < waitUntil)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			const auto st = producer.GetStats();
			Assert::AreEqual(4ull, st.pairs);
			Assert::AreEqual(0ull, st.late, L"positive slack skips nothing");
			Assert::IsFalse(st.behind);
			Assert::AreEqual(5, calls.load());

			// Unknown period (0): even behind a slow job, nothing is skipped.
			producer.SetSourcePeriodMs(0.0);
			producer.Submit(6, 1, empty);
			producer.Submit(7, 1, empty);
			const auto waitUntil2 = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (producer.GetStats().pairs < 6 && std::chrono::steady_clock::now() < waitUntil2)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			Assert::AreEqual(6ull, producer.GetStats().pairs);
			Assert::AreEqual(0ull, producer.GetStats().late, L"unknown period skips nothing");
			producer.Stop();
		}

		TEST_METHOD(LateCoreJobSkipsRunKeepsLumaMarksNextPairNonContinuousAndSignalsBehind)
		{
			struct ProducerAndGateGuard
			{
				MotionAhead::Producer& p;
				std::mutex& m;
				std::condition_variable& cv;
				bool& release;
				ProducerAndGateGuard(MotionAhead::Producer& prod, std::mutex& mtx, std::condition_variable& cond, bool& rel)
					: p(prod), m(mtx), cv(cond), release(rel) {}
				~ProducerAndGateGuard()
				{
					{
						std::lock_guard<std::mutex> lock(m);
						release = true;
					}
					cv.notify_all();
					p.Stop();
				}
				ProducerAndGateGuard(const ProducerAndGateGuard&) = delete;
				ProducerAndGateGuard& operator=(const ProducerAndGateGuard&) = delete;
			};

			// Declared strictly before Producer so worker joins before captured stack state unwinds on throw.
			std::mutex m;
			std::condition_variable cv;
			bool inJob2 = false;
			bool releaseJob2 = false;
			std::vector<uint64_t> ranSeqs;
			std::map<uint64_t, bool> continuousBySeq;

			auto seam = std::make_shared<MotionAhead::Producer::TestEngine>();
			seam->onPairContinuous = [&](uint64_t seq, bool cont) {
				std::lock_guard<std::mutex> lock(m);
				continuousBySeq[seq] = cont;
			};
			seam->job = [&](uint64_t seq, uint64_t) {
				{
					std::lock_guard<std::mutex> lock(m);
					ranSeqs.push_back(seq);
				}
				if (seq == 2)
				{
					std::unique_lock<std::mutex> lock(m);
					inJob2 = true;
					cv.notify_all();
					cv.wait_for(lock, std::chrono::seconds(5), [&] { return releaseJob2; });
				}
				return true;
			};
			MotionAhead::Producer producer;
			ProducerAndGateGuard guard(producer, m, cv, releaseJob2);
			Assert::IsTrue(producer.StartForTest(seam));
			producer.SetDepth(1);
			producer.SetLead(1);
			producer.SetSourcePeriodMs(15.0);   // 1 * 15 ms deadline

			AnalysisLumaSource empty;
			producer.Submit(1, 1, empty);
			producer.Submit(2, 1, empty);
			{
				std::unique_lock<std::mutex> lock(m);
				Assert::IsTrue(cv.wait_for(lock, std::chrono::seconds(5), [&] { return inJob2; }));
			}
			// Submit frame 3 while job 2 blocks; sleep 45 ms so job 2's service time (> 45 ms > 15 ms period)
			// and job 3's deadline (15 ms) both expire.
			producer.Submit(3, 1, empty);
			std::this_thread::sleep_for(std::chrono::milliseconds(45));
			{
				std::lock_guard<std::mutex> lock(m);
				releaseJob2 = true;
			}
			cv.notify_all();

			// Wait until frame 3 has been processed (late skipped, frames == 3, late == 1).
			const auto w1 = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (producer.GetStats().frames < 3 && std::chrono::steady_clock::now() < w1)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));

			const auto afterLate = producer.GetStats();
			Assert::AreEqual(3ull, afterLate.frames);
			Assert::AreEqual(1ull, afterLate.pairs, L"pair (1,2) published; late (2,3) skipped");
			Assert::AreEqual(1ull, afterLate.late, L"frame 3 counted late");
			Assert::IsTrue(afterLate.behind, L"service EMA > measured period with late > 0 signals behind");
			Assert::IsTrue(producer.Take(2, 3) == nullptr, L"skipped pair (2,3) was not published");

			// Now submit frame 4 with plenty of slack (fresh deadline): because frame 3 KEPT its luma/chain state,
			// pair (3,4) MUST form and publish, AND must run non-continuous (hints reset by the late skip).
			producer.SetSourcePeriodMs(500.0);
			producer.Submit(4, 1, empty);
			producer.Submit(5, 1, empty);
			const auto w2 = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (producer.GetStats().pairs < 3 && std::chrono::steady_clock::now() < w2)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));

			Assert::IsTrue(producer.Take(3, 4) != nullptr, L"(3,4) survives because late frame 3 kept its luma");
			Assert::IsTrue(producer.Take(4, 5) != nullptr, L"(4,5) follows normally");
			{
				std::lock_guard<std::mutex> lock(m);
				// Frame 3 was skipped so job() was never called for seq 3.
				Assert::IsTrue(std::find(ranSeqs.begin(), ranSeqs.end(), 3ull) == ranSeqs.end(), L"late frame 3 skipped Run");
				Assert::IsFalse(continuousBySeq[4], L"pair (3,4) after late skip runs non-continuous");
				Assert::IsTrue(continuousBySeq[5], L"subsequent pair (4,5) resumes continuous hints");
			}
			producer.Stop();
		}

		TEST_METHOD(HistoryBehindRenderGuardPreventsLateSkipping)
		{
			struct ProducerAndGateGuard
			{
				MotionAhead::Producer& p;
				std::mutex& m;
				std::condition_variable& cv;
				bool& release;
				ProducerAndGateGuard(MotionAhead::Producer& prod, std::mutex& mtx, std::condition_variable& cond, bool& rel)
					: p(prod), m(mtx), cv(cond), release(rel) {}
				~ProducerAndGateGuard()
				{
					{
						std::lock_guard<std::mutex> lock(m);
						release = true;
					}
					cv.notify_all();
					p.Stop();
				}
				ProducerAndGateGuard(const ProducerAndGateGuard&) = delete;
				ProducerAndGateGuard& operator=(const ProducerAndGateGuard&) = delete;
			};

			std::mutex m;
			std::condition_variable cv;
			bool inJob2 = false;
			bool releaseJob2 = false;
			auto seam = std::make_shared<MotionAhead::Producer::TestEngine>();
			seam->job = [&](uint64_t seq, uint64_t) {
				if (seq == 2)
				{
					std::unique_lock<std::mutex> lock(m);
					inJob2 = true;
					cv.notify_all();
					cv.wait_for(lock, std::chrono::seconds(5), [&] { return releaseJob2; });
				}
				return true;
			};
			MotionAhead::Producer producer;
			ProducerAndGateGuard guard(producer, m, cv, releaseJob2);
			Assert::IsTrue(producer.StartForTest(seam));
			producer.SetDepth(1);
			producer.SetLead(1);
			producer.SetSourcePeriodMs(10.0);
			producer.SetHistoryBehindRender(true);   // Owner item 1 guard

			AnalysisLumaSource empty;
			producer.Submit(1, 1, empty);
			producer.Submit(2, 1, empty);
			{
				std::unique_lock<std::mutex> lock(m);
				Assert::IsTrue(cv.wait_for(lock, std::chrono::seconds(5), [&] { return inJob2; }));
			}
			producer.Submit(3, 1, empty);
			std::this_thread::sleep_for(std::chrono::milliseconds(35));
			{
				std::lock_guard<std::mutex> lock(m);
				releaseJob2 = true;
			}
			cv.notify_all();
			const auto w = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (producer.GetStats().pairs < 2 && std::chrono::steady_clock::now() < w)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			Assert::AreEqual(2ull, producer.GetStats().pairs, L"pair (2,3) computed because historyBehindRender guard is active");
			Assert::AreEqual(0ull, producer.GetStats().late);
			Assert::IsTrue(producer.Take(2, 3) != nullptr);
			producer.Stop();
		}
	};

	// Part D1 (DESIGN-4K-FEED.md section A, order step 2): CPU unit tests for PublishedSignalBroker
	// (Step 2.1) and MotionFeed (T1-T6 contracts, slot-is-truth, single submit, queue events + buffer
	// release, 200-round unsubscribe/close stress under concurrent P1 signals, and no-lane P1 offer).
	TEST_CLASS(PartD1MotionFeedAndSignalTests)
	{
	private:
		static VpvAnalysisLumaSource MakeValidP010Source(const std::shared_ptr<const std::vector<uint8_t>>& buf)
		{
			VpvAnalysisLumaSource src;
			src.width = 64;
			src.height = 48;
			src.rowBytes = 64u * 2u;
			src.chromaRowBytes = 64u * 2u;
			src.data = buf->data();
			src.dataBytes = buf->size();
			src.format = AnalysisLumaFormat::P010;
			src.encoding = VideoFrameEncoding::P010;
			src.range = AnalysisLumaRange::Limited;
			src.backingOwner = buf;
			return src;
		}

		static MotionAhead::MotionFeed::Entry MakeFeedEntry(
			uint64_t seq,
			uint64_t gen,
			const std::shared_ptr<const std::vector<uint8_t>>& buf,
			std::shared_ptr<const void> keepAlive = {})
		{
			MotionAhead::MotionFeed::Entry e;
			e.seq = seq;
			e.generation = gen;
			e.source = MakeValidP010Source(buf);
			e.frameKeepAlive = keepAlive ? std::move(keepAlive) : std::static_pointer_cast<const void>(buf);
			e.rateHz = 24.0;
			e.aheadFrame.time = static_cast<double>(seq) / 24.0;
			e.aheadFrame.filmClock = false;
			return e;
		}

		static MotionAhead::MotionFeed::Config DefaultFeedConfig(uint64_t gen = 1)
		{
			MotionAhead::MotionFeed::Config cfg;
			cfg.generation = gen;
			cfg.queuedAhead = 4;
			cfg.queueCapacity = 16;
			cfg.configuredDepth = 2;
			cfg.activeDepth = 2;
			cfg.queueAheadCapacity = 6;
			cfg.vectorDemandEnabled = true;
			return cfg;
		}

	public:
		// Step 2.1: PublishedSignalBroker subscribe, host/product filtering, UnsubscribeAndWait barrier,
		// and re-entrant self-unsubscribe without deadlock.
		TEST_METHOD(PartD1_PublishedSignalBroker_SubscribeFilterUnsubscribeWaitAndSelfUnsubscribe)
		{
			VpSkeleton::PublishedSignalBroker broker;
			int hostA = 0, hostB = 0;

			std::vector<uint64_t> gotA;
			std::mutex gotMutex;
			const uint64_t tokA = broker.Subscribe(&hostA, VpSkeleton::kP1HalfLuma,
				[&](VpSkeleton::ProductId id, uint64_t seq) {
					Assert::IsTrue(id == VpSkeleton::kP1HalfLuma);
					std::lock_guard<std::mutex> lk(gotMutex);
					gotA.push_back(seq);
				});
			Assert::IsTrue(tokA != 0u);

			// Wrong host and wrong product must be filtered out; matching (hostA, kP1HalfLuma) delivers.
			broker.Notify(&hostB, VpSkeleton::kP1HalfLuma, 10u);
			broker.Notify(&hostA, VpSkeleton::kP4SourceStats, 11u);
			broker.Notify(&hostA, VpSkeleton::kP1HalfLuma, 12u);
			Assert::AreEqual<size_t>(1u, gotA.size(), L"exact host+product filter");
			Assert::AreEqual(12ull, gotA[0]);

			// UnsubscribeAndWait must block until an in-flight callback finishes, then deliver 0 more calls.
			std::atomic<bool> inCb{ false };
			std::atomic<bool> releaseCb{ false };
			std::atomic<int> cbCalls{ 0 };
			const uint64_t tokSlow = broker.Subscribe(&hostA, VpSkeleton::kP1HalfLuma,
				[&](VpSkeleton::ProductId, uint64_t) {
					++cbCalls;
					inCb.store(true, std::memory_order_release);
					while (!releaseCb.load(std::memory_order_acquire))
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
				});
			std::thread notifier([&]() { broker.Notify(&hostA, VpSkeleton::kP1HalfLuma, 13u); });
			while (!inCb.load(std::memory_order_acquire))
				std::this_thread::sleep_for(std::chrono::milliseconds(1));

			std::atomic<bool> unsubDone{ false };
			std::thread unsubber([&]() {
				broker.UnsubscribeAndWait(tokSlow);
				unsubDone.store(true, std::memory_order_release);
			});
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			Assert::IsFalse(unsubDone.load(std::memory_order_acquire),
				L"UnsubscribeAndWait must wait for the in-flight callback to finish");
			releaseCb.store(true, std::memory_order_release);
			notifier.join();
			unsubber.join();
			Assert::IsTrue(unsubDone.load(std::memory_order_acquire));
			broker.Notify(&hostA, VpSkeleton::kP1HalfLuma, 14u);
			Assert::AreEqual(1, cbCalls.load(), L"0 callbacks after UnsubscribeAndWait returns");

			// Self-unsubscribe inside callback WITH a concurrent Notify on another thread (MF-4 regression):
			// must wait for the other thread's callback to finish and never self-deadlock.
			std::atomic<uint64_t> selfTok{ 0 };
			std::atomic<int> selfCalls{ 0 };
			std::atomic<bool> t1In{ false }, t2In{ false }, t2Done{ false }, t2DoneWhenUnsubReturned{ false };
			selfTok.store(broker.Subscribe(&hostB, VpSkeleton::kP1HalfLuma,
				[&](VpSkeleton::ProductId, uint64_t seq) {
					++selfCalls;
					if (seq == 20u)
					{
						t1In.store(true, std::memory_order_release);
						while (!t2In.load(std::memory_order_acquire))
							std::this_thread::sleep_for(std::chrono::milliseconds(1));
						broker.UnsubscribeAndWait(selfTok.load(std::memory_order_acquire));
						t2DoneWhenUnsubReturned.store(t2Done.load(std::memory_order_acquire), std::memory_order_release);
					}
					else if (seq == 21u)
					{
						t2In.store(true, std::memory_order_release);
						std::this_thread::sleep_for(std::chrono::milliseconds(15));
						t2Done.store(true, std::memory_order_release);
					}
				}), std::memory_order_release);
			std::thread nt1([&]() { broker.Notify(&hostB, VpSkeleton::kP1HalfLuma, 20u); });
			while (!t1In.load(std::memory_order_acquire))
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			std::thread nt2([&]() { broker.Notify(&hostB, VpSkeleton::kP1HalfLuma, 21u); });
			nt1.join();
			// Check BEFORE nt2.join() so premature UnsubscribeAndWait return cannot be masked by nt2.join() (Pass 2 MF-5).
			Assert::IsTrue(t2DoneWhenUnsubReturned.load(std::memory_order_acquire),
				L"MF-4: concurrent re-entrant self-unsubscribe must wait for other thread BEFORE returning");
			nt2.join();
			broker.Notify(&hostB, VpSkeleton::kP1HalfLuma, 22u);
			Assert::AreEqual(2, selfCalls.load(), L"self-unsubscribe stops further callbacks without deadlock");

			broker.UnsubscribeAndWait(tokA);
		}

		// Part D1 T1, T2, T3: P1-done signal triggers immediate Submit (< 3 ms, no render Pump),
		// slot-is-truth rejects false wake-ups and enforces strictly rising sequence order,
		// and concurrent signals/pumps submit each frame exactly once.
		TEST_METHOD(PartD1_MotionFeed_T1_T2_T3_SignalHandoverSlotTruthAndSingleSubmit)
		{
			auto buf = std::make_shared<std::vector<uint8_t>>(64u * 48u * 3u, 128u);
			auto seam = std::make_shared<MotionAhead::Producer::TestEngine>();
			seam->job = [](uint64_t, uint64_t) { return true; };

			auto producer = std::make_shared<MotionAhead::Producer>();
			Assert::IsTrue(producer->StartForTest(seam));
			producer->SetDepth(4);
			producer->SetLead(4);

			auto feed = std::make_shared<MotionAhead::MotionFeed>();
			std::mutex readyMutex;
			std::map<uint64_t, bool> p1Ready;
			feed->SetTestP1Hooks(
				[&](uint64_t seq) -> int {
					std::lock_guard<std::mutex> lk(readyMutex);
					auto it = p1Ready.find(seq);
					return (it != p1Ready.end() && it->second) ? 1 : 0;
				},
				nullptr);
			feed->Attach(nullptr, producer);
			feed->SyncConfig(DefaultFeedConfig(1));

			// T1 negative control + T2 slot-is-truth: arrival + false P1 signal (slot not ready) must submit 0.
			feed->OnArrival(MakeFeedEntry(1u, 1u, buf));
			feed->OnArrival(MakeFeedEntry(2u, 1u, buf));
			feed->OnArrival(MakeFeedEntry(3u, 1u, buf));
			feed->OnP1Published(1u);   // slot is still false -> wake-up ignored
			Assert::AreEqual(0ull, feed->SnapshotStats().submits,
				L"T2 slot-is-truth: false wake-up while slot not ready must not submit");

			// T2 out-of-order P1: seq 2 becomes ready before seq 1 -> seq 2 must wait for seq 1 (strictly rising order).
			{
				std::lock_guard<std::mutex> lk(readyMutex);
				p1Ready[2u] = true;
			}
			feed->OnP1Published(2u);
			Assert::AreEqual(0ull, feed->SnapshotStats().submits,
				L"T2 order: seq 2 must wait until seq 1 is published so submit order stays strictly rising");

			// T1 positive: seq 1 becomes ready and P1-done signal fires -> submits seq 1 and seq 2 immediately (< 3 ms),
			// with ZERO render-loop Pump() call.
			{
				std::lock_guard<std::mutex> lk(readyMutex);
				p1Ready[1u] = true;
			}
			feed->OnP1Published(1u);
			const auto s12 = feed->SnapshotStats();
			Assert::AreEqual(2ull, s12.submits, L"T1: P1 signal immediately hands over seq 1 and unblocked seq 2");
			Assert::AreEqual(0ull, s12.duplicateSubmits);
			Assert::AreEqual(0ull, s12.nonMonotonicSubmits);
			Assert::IsTrue(s12.p1ToSubmitCount >= 1u && s12.p1ToSubmitP95Ms < 3.0,
				L"T1: P1-to-Submit p95 must be under 3 ms");

			// T3: 100 frames driven concurrently by OnArrival, OnP1Published, Pump, and SyncConfig -> exactly 1 submit each.
			{
				std::lock_guard<std::mutex> lk(readyMutex);
				p1Ready[3u] = true;
			}
			feed->OnP1Published(3u);
			constexpr uint64_t kTotal = 100u;
			std::atomic<bool> stopPump{ false };
			std::thread pumper([&]() {
				while (!stopPump.load(std::memory_order_acquire))
					feed->Pump();
			});
			for (uint64_t seq = 4u; seq <= kTotal; ++seq)
			{
				feed->OnArrival(MakeFeedEntry(seq, 1u, buf));
				{
					std::lock_guard<std::mutex> lk(readyMutex);
					p1Ready[seq] = true;
				}
				feed->OnP1Published(seq);
				feed->OnP1Published(seq);   // redundant wake-up must never duplicate
				if (seq > 4u)
					feed->OnTaken(seq - 4u, 1u);
			}
			stopPump.store(true, std::memory_order_release);
			pumper.join();
			feed->Pump();

			const auto sEnd = feed->SnapshotStats();
			Assert::AreEqual(kTotal, sEnd.submits, L"T3: exactly 1 Submit per frame");
			Assert::AreEqual(0ull, sEnd.duplicateSubmits, L"T3: zero MotionFeed duplicate submits");
			Assert::AreEqual(0ull, sEnd.nonMonotonicSubmits, L"T2: strictly rising submit order");
			Assert::AreEqual(kTotal, sEnd.lastSubmittedSeq);
			Assert::AreEqual(kTotal, producer->GetStats().submits, L"T3: real Producer::Submit count == 1 per frame");
			Assert::AreEqual(0ull, producer->GetStats().duplicateSubmits, L"T3: real Producer::Submit duplicate count == 0");

			// Stale cfg_.queuedAhead regression (200 ms & 30 ms render-stall): even when cfg_.queuedAhead is stale (3),
			// newly arrived frames up to lastTaken + kMaxLead (6) MUST submit immediately on P1-done without waiting
			// for OnTaken; frames above kMaxLead (7) wait until OnTaken; Games 1-ahead holds above +1; activeDepth=0 holds.
			{
				MotionAhead::MotionFeed::Config staleCfg = DefaultFeedConfig(1);
				staleCfg.queuedAhead = 3;
				staleCfg.queueAheadCapacity = 6;
				staleCfg.activeDepth = 2;
				feed->SyncConfig(staleCfg);
				feed->OnTaken(100u, 1u);
				for (uint64_t seq = 104u; seq <= 110u; ++seq)
				{
					std::lock_guard<std::mutex> lk(readyMutex);
					p1Ready[seq] = true;
				}
				const uint64_t subsBase = feed->SnapshotStats().submits;
				feed->OnArrival(MakeFeedEntry(104u, 1u, buf));   // +4 > stale queuedAhead(3), <= kMaxLead(6)
				Assert::AreEqual(subsBase + 1u, feed->SnapshotStats().submits,
					L"Stale queuedAhead(3) must NOT block frame +4 from submitting immediately at P1 done");
				feed->OnArrival(MakeFeedEntry(105u, 1u, buf));
				feed->OnArrival(MakeFeedEntry(106u, 1u, buf));   // +6 == kMaxLead
				Assert::AreEqual(subsBase + 3u, feed->SnapshotStats().submits,
					L"Frames up to lastTaken + kMaxLead (6) submit immediately");
				feed->OnArrival(MakeFeedEntry(107u, 1u, buf));   // +7 > kMaxLead -> waits
				Assert::AreEqual(subsBase + 3u, feed->SnapshotStats().submits,
					L"Frame +7 above kMaxLead (6) must wait in feed until OnTaken");
				feed->OnTaken(101u, 1u);
				Assert::AreEqual(subsBase + 4u, feed->SnapshotStats().submits,
					L"OnTaken(101) advances window and immediately submits waiting frame 107");

				// Games 1-ahead shallow queue (queueAheadCapacity == 1): allows +1, holds +2.
				staleCfg.queueAheadCapacity = 1;
				feed->SyncConfig(staleCfg);
				feed->OnTaken(107u, 1u);
				const uint64_t subsGames = feed->SnapshotStats().submits;
				feed->OnArrival(MakeFeedEntry(108u, 1u, buf));
				Assert::AreEqual(subsGames + 1u, feed->SnapshotStats().submits, L"Games 1-ahead submits +1");
				feed->OnArrival(MakeFeedEntry(109u, 1u, buf));
				Assert::AreEqual(subsGames + 1u, feed->SnapshotStats().submits, L"Games 1-ahead holds +2 until OnTaken");
				feed->OnTaken(108u, 1u);
				Assert::AreEqual(subsGames + 2u, feed->SnapshotStats().submits, L"Games 1-ahead submits +2 after OnTaken");

				// activeDepth == 0: submits nothing even when engaged.
				staleCfg.queueAheadCapacity = 6;
				staleCfg.activeDepth = 0;
				feed->SyncConfig(staleCfg);
				const uint64_t subsOff = feed->SnapshotStats().submits;
				feed->OnArrival(MakeFeedEntry(110u, 1u, buf));
				Assert::AreEqual(subsOff, feed->SnapshotStats().submits, L"activeDepth == 0 must not submit");

				// Pass 8 MF-1: SyncConfig gen-bump purge check (non-vacuous on pre-fix ec735b395~1 because
				// activeDepth=0 and configuredDepth=3 prevent pre-fix PumpLocked from masking the missing purge).
				auto ka500 = std::make_shared<int>(500);
				std::weak_ptr<int> w500 = ka500;
				feed->OnArrival(MakeFeedEntry(500u, 1u, buf, ka500));
				ka500.reset();
				Assert::IsFalse(w500.expired(), L"Precondition: stale gen-1 entry 500 is queued while activeDepth==0");
				const uint64_t staleBeforeGen2 = feed->SnapshotStats().staleDropped;
				MotionAhead::MotionFeed::Config gen2OffCfg = DefaultFeedConfig(2);
				gen2OffCfg.queuedAhead = 0;
				gen2OffCfg.configuredDepth = 3;
				gen2OffCfg.activeDepth = 0;
				feed->SyncConfig(gen2OffCfg);
				Assert::IsFalse(feed->Engaged(), L"Pass 8: SyncConfig gen bump must not spuriously engage on stale gen-1 entries");
				Assert::IsTrue(w500.expired(), L"Pass 8: SyncConfig gen bump must purge and release stale gen-1 entries even when activeDepth==0");
				Assert::AreEqual(staleBeforeGen2 + 2u, feed->SnapshotStats().staleDropped,
					L"Pass 8: both stale gen-1 entries (110 and 500) must be purged and counted in staleDropped");
				MotionAhead::MotionFeed::Config gen2Cfg = DefaultFeedConfig(2);
				gen2Cfg.queuedAhead = 0;
				gen2Cfg.configuredDepth = 2;
				gen2Cfg.activeDepth = 2;
				feed->SyncConfig(gen2Cfg);
				feed->OnTaken(99u, 2u);
				feed->OnArrival(MakeFeedEntry(100u, 2u, buf));
				Assert::IsFalse(feed->Engaged(),
					L"Pass 8: 1 frame of gen=2 must NOT spuriously engage from stale gen-1 seq=500");

				// Pass 8 MF-1 (part 2): isolate top-of-PumpLocked stale-gen drain while !engaged_ && activeDepth==0.
				// Fresh feed has prevGen==0 so SyncConfig's prevGen!=0 guard does not run, and gen=0 arrival bypasses
				// OnArrival's staleGen drop; only PumpLocked's top-of-function drain can purge & release w500b.
				{
					auto feed2 = std::make_shared<MotionAhead::MotionFeed>();
					feed2->SetTestP1Hooks([](uint64_t) { return 1; }, nullptr);
					feed2->Attach(nullptr, producer);
					auto ka500b = std::make_shared<int>(500);
					std::weak_ptr<int> w500b = ka500b;
					feed2->OnArrival(MakeFeedEntry(500u, 0u, buf, ka500b));
					ka500b.reset();
					Assert::IsFalse(w500b.expired(), L"Precondition: gen=0 entry queued before first SyncConfig");
					feed2->SyncConfig(gen2OffCfg);   // prevGen==0 -> only top-of-PumpLocked drain runs (with !engaged_ && activeDepth==0)
					Assert::IsTrue(w500b.expired(),
						L"Pass 8: top-of-PumpLocked drain must purge stale gen=0 entry even when !engaged_ && activeDepth==0");
					Assert::AreEqual(1ull, feed2->SnapshotStats().staleDropped,
						L"Pass 8: top-of-PumpLocked drain must count purged stale entry");
					Assert::IsFalse(feed2->Engaged(), L"Pass 8: drained stale entry must not engage feed2");
					feed2->DetachSignal();
					feed2->Close();
				}
			}

			feed->DetachSignal();
			feed->Close();
			producer->Stop();
		}

		// Part D1 T4 (queue events + buffer release), T5 (200-round shutdown/unsubscribe stress under concurrent P1 signals),
		// and T6 (no-lane P1 offer exactly once per frame).
		TEST_METHOD(PartD1_MotionFeed_T4_T5_T6_QueueEventsShutdownStressAndNoLaneOffer)
		{
			auto buf = std::make_shared<std::vector<uint8_t>>(64u * 48u * 3u, 96u);

			// ---- T4: Drop, Flush, Gap (with seq and seq=-1), Reset, Discontinuity, FormatChange, seek/gen reset ----
			{
				auto seam = std::make_shared<MotionAhead::Producer::TestEngine>();
				seam->job = [](uint64_t, uint64_t) { return true; };
				auto producer = std::make_shared<MotionAhead::Producer>();
				struct T4StopGuard
				{
					std::shared_ptr<MotionAhead::Producer> p;
					~T4StopGuard() { if (p) p->Stop(); }
				} t4StopGuard{ producer };
				Assert::IsTrue(producer->StartForTest(seam));
				// Real published-pair check via Producer::Take(from, to) (reads P2Slot populated by slot->Publish).
				auto hasPair = [&](uint64_t a, uint64_t b) -> bool {
					return producer->Take(a, b) != nullptr;
				};
				auto feed = std::make_shared<MotionAhead::MotionFeed>();
				std::atomic<int> readyState{ 1 };
				feed->SetTestP1Hooks([&](uint64_t) { return readyState.load(std::memory_order_acquire); }, nullptr);
				feed->Attach(nullptr, producer);

				// SF-3 negative control: before first SyncConfig(), feed must NOT engage or submit with default Config.
				feed->OnArrival(MakeFeedEntry(9u, 1u, buf));
				Assert::AreEqual(0ull, feed->SnapshotStats().submits,
					L"SF-3: MotionFeed must not engage or submit before first SyncConfig()");

				feed->SyncConfig(DefaultFeedConfig(1));
				// seq 9 now submits as first frame.
				Assert::AreEqual(1ull, feed->SnapshotStats().submits);

				// Drop: entries before survivor (10, 11) are dropped and released; survivor (12) submits immediately
				// with breakBefore=true so NO pair (9, 12) crosses the hole, while (12, 13) runs cleanly!
				readyState.store(0, std::memory_order_release);
				auto ka10 = std::make_shared<int>(10);
				auto ka11 = std::make_shared<int>(11);
				auto ka12 = std::make_shared<int>(12);
				std::weak_ptr<int> w10 = ka10, w11 = ka11, w12 = ka12;
				feed->OnArrival(MakeFeedEntry(10u, 1u, buf, ka10));
				feed->OnArrival(MakeFeedEntry(11u, 1u, buf, ka11));
				feed->OnArrival(MakeFeedEntry(12u, 1u, buf, ka12));
				feed->OnArrival(MakeFeedEntry(13u, 1u, buf));
				ka10.reset(); ka11.reset(); ka12.reset();

				RendererExtension::QueueFacts dropF;
				dropF.kind = RendererExtension::QueueEvent::Drop;
				dropF.seq = 12;
				feed->OnQueueEvent(dropF);
				Assert::IsTrue(w10.expired() && w11.expired(), L"T4 Drop: dropped entries release frameKeepAlive");
				Assert::IsFalse(w12.expired(), L"T4 Drop: survivor remains queued");

				readyState.store(1, std::memory_order_release);
				feed->OnP1Published(12u);
				Assert::AreEqual(3ull, feed->SnapshotStats().submits,
					L"T4 Drop: survivor 12 and successor 13 submit immediately");
				Assert::IsTrue(w12.expired(), L"T4 Drop: submitted survivor releases frameKeepAlive");
				const auto waitDrop = std::chrono::steady_clock::now() + std::chrono::seconds(3);
				while (!hasPair(12u, 13u) && std::chrono::steady_clock::now() < waitDrop)
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				Assert::IsFalse(hasPair(9u, 12u), L"T4 Drop: no pair may cross the dropped hole (9->12)");
				Assert::IsTrue(hasPair(12u, 13u), L"T4 Drop: first good pair (12->13) resumes immediately after survivor");

				// Gap with explicit seq (20): holds 20 until taken, then 21 submits cleanly without counting 20 as p1LateDrops.
				readyState.store(0, std::memory_order_release);
				auto ka20 = std::make_shared<int>(20);
				std::weak_ptr<int> w20 = ka20;
				feed->OnArrival(MakeFeedEntry(20u, 1u, buf, ka20));
				feed->OnArrival(MakeFeedEntry(21u, 1u, buf));
				ka20.reset();
				RendererExtension::QueueFacts gapF;
				gapF.kind = RendererExtension::QueueEvent::Gap;
				gapF.seq = 20;
				feed->OnQueueEvent(gapF);
				readyState.store(1, std::memory_order_release);
				feed->OnP1Published(20u);
				Assert::AreEqual(3ull, feed->SnapshotStats().submits,
					L"T4 Gap: frame at gap boundary waits until taken");
				// SF-1 regression: duplicate OnArrival with steadySubRateGap=true must NOT clear OnQueueEvent(Gap) barrier!
				MotionAhead::MotionFeed::Entry dup20 = MakeFeedEntry(20u, 1u, buf);
				dup20.steadySubRateGap = true;
				dup20.pendingEpochBoundary = false;
				feed->OnArrival(std::move(dup20));
				Assert::AreEqual(3ull, feed->SnapshotStats().submits,
					L"Pass 2 SF-1: OnArrival dedup must not erase OnQueueEvent(Gap) barrier");
				const uint64_t p1LateBeforeGap20 = feed->SnapshotStats().p1LateDrops;
				feed->OnTaken(20u, 1u);
				Assert::IsTrue(w20.expired(), L"T4 Gap: taken frame releases frameKeepAlive");
				const auto afterTaken20 = feed->SnapshotStats();
				Assert::AreEqual(p1LateBeforeGap20, afterTaken20.p1LateDrops,
					L"T4 Gap: entry held by queueGapBarrier must NOT increment p1LateDrops on OnTaken");
				Assert::AreEqual(4ull, afterTaken20.submits,
					L"T4 Gap: frame 21 must submit cleanly right after OnTaken(20)");
				Assert::AreEqual(21ull, afterTaken20.lastSubmittedSeq,
					L"T4 Gap: lastSubmittedSeq must advance to 21 after OnTaken(20)");
				feed->OnTaken(21u, 1u);
				Assert::AreEqual<size_t>(0u, feed->SnapshotStats().waiting,
					L"T4: entries_ must be completely empty before empty-queue Gap(seq=-1) check");

				// Pass 3 MF-1 / MF-3: real non-vacuous Gap(seq=-1) when entries_ is EMPTY!
				// First submit 24 & 25 and wait until producer actually publishes (24->25) into P2Slot so entries_
				// is empty AND producer's previousSequence == 25. Without pendingForceBreak_, frame 26 forms (25->26) (RED)!
				feed->OnArrival(MakeFeedEntry(24u, 1u, buf));
				feed->OnArrival(MakeFeedEntry(25u, 1u, buf));
				const auto wait24_25 = std::chrono::steady_clock::now() + std::chrono::seconds(3);
				while (!hasPair(24u, 25u) && std::chrono::steady_clock::now() < wait24_25)
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				Assert::IsTrue(hasPair(24u, 25u), L"T4 precondition: producer must complete (24->25) before Gap(seq=-1)");
				Assert::AreEqual<size_t>(0u, feed->SnapshotStats().waiting, L"T4 precondition: entries_ must be empty");
				// Advance shown frame to 24 so 26 & 27 sit inside DefaultFeedConfig's 4-frame lead window.
				feed->OnTaken(24u, 1u);

				RendererExtension::QueueFacts gapUnknownF;
				gapUnknownF.kind = RendererExtension::QueueEvent::Gap;
				gapUnknownF.seq = -1;
				feed->OnQueueEvent(gapUnknownF);
				const uint64_t subsBefore26 = feed->SnapshotStats().submits;
				feed->OnArrival(MakeFeedEntry(26u, 1u, buf));
				Assert::AreEqual(subsBefore26 + 1u, feed->SnapshotStats().submits,
					L"T4 Gap(seq=-1): frame 26 must submit (+1 exact, non-vacuous)");
				feed->OnArrival(MakeFeedEntry(27u, 1u, buf));
				const auto wait26_27 = std::chrono::steady_clock::now() + std::chrono::seconds(3);
				while (!hasPair(26u, 27u) && std::chrono::steady_clock::now() < wait26_27)
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				Assert::IsFalse(hasPair(25u, 26u),
					L"Pass 3 MF-1/MF-3: Gap(seq=-1) on empty entries_ must latch pendingForceBreak_ so (25->26) is ABSENT");
				Assert::IsTrue(hasPair(26u, 27u),
					L"Pass 3 MF-1/MF-3: fresh pair (26->27) must resume cleanly after Gap(seq=-1)");

				// Pass 3 MF-2: BacklogFlush(seq=survivor) preserves survivor & dedup state; BacklogFlush(seq=-1)
				// wipes queued entries, latches pendingForceBreak_, and STILL preserves lastSubmittedSeq_ (no dup submits).
				{
					feed->OnTaken(39u, 1u);   // keep 40..43 within the 4-frame lead window
					readyState.store(0, std::memory_order_release);
					auto ka42 = std::make_shared<int>(42);
					std::weak_ptr<int> w42 = ka42;
					feed->OnArrival(MakeFeedEntry(40u, 1u, buf));
					feed->OnArrival(MakeFeedEntry(41u, 1u, buf));
					feed->OnArrival(MakeFeedEntry(42u, 1u, buf, ka42));
					ka42.reset();
					RendererExtension::QueueFacts bfDrop;
					bfDrop.kind = RendererExtension::QueueEvent::Drop;
					bfDrop.seq = 42;
					feed->OnQueueEvent(bfDrop);
					RendererExtension::QueueFacts bfSurv;
					bfSurv.kind = RendererExtension::QueueEvent::BacklogFlush;
					bfSurv.seq = 42;
					feed->OnQueueEvent(bfSurv);
					Assert::IsFalse(w42.expired(), L"Pass 3 MF-2: BacklogFlush(seq=42) must NOT wipe survivor 42");
					readyState.store(1, std::memory_order_release);
					const uint64_t subsBefore42 = feed->SnapshotStats().submits;
					feed->OnP1Published(42u);
					Assert::AreEqual(subsBefore42 + 1u, feed->SnapshotStats().submits,
						L"Pass 3 MF-2: survivor 42 must submit once P1 is ready");
					Assert::IsTrue(w42.expired(), L"Pass 3 MF-2: submitted survivor 42 releases frameKeepAlive");
					// Re-arriving already-submitted 42 must NOT duplicate-submit.
					feed->OnArrival(MakeFeedEntry(42u, 1u, buf));
					Assert::AreEqual(subsBefore42 + 1u, feed->SnapshotStats().submits,
						L"Pass 3 MF-2: BacklogFlush(seq=42) must preserve lastSubmittedSeq_ dedup");
					// Submit 43 and wait for (42->43), then test empty-queue BacklogFlush(seq=-1).
					feed->OnArrival(MakeFeedEntry(43u, 1u, buf));
					const auto wait42_43 = std::chrono::steady_clock::now() + std::chrono::seconds(3);
					while (!hasPair(42u, 43u) && std::chrono::steady_clock::now() < wait42_43)
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
					Assert::IsTrue(hasPair(42u, 43u), L"Pass 3 MF-2 precondition: (42->43) ran");
					feed->OnTaken(42u, 1u);   // keep 44..45 within the 4-frame lead window
					readyState.store(0, std::memory_order_release);
					auto ka44 = std::make_shared<int>(44);
					std::weak_ptr<int> w44 = ka44;
					feed->OnArrival(MakeFeedEntry(44u, 1u, buf, ka44));
					ka44.reset();
					RendererExtension::QueueFacts bfEmpty;
					bfEmpty.kind = RendererExtension::QueueEvent::BacklogFlush;
					bfEmpty.seq = -1;
					feed->OnQueueEvent(bfEmpty);
					Assert::IsTrue(w44.expired(), L"Pass 3 MF-2: empty-queue BacklogFlush(seq=-1) wipes queued entries");
					readyState.store(1, std::memory_order_release);
					const uint64_t subsAfterBfEmpty = feed->SnapshotStats().submits;
					feed->OnArrival(MakeFeedEntry(43u, 1u, buf));
					Assert::AreEqual(subsAfterBfEmpty, feed->SnapshotStats().submits,
						L"Pass 3 MF-2: empty-queue BacklogFlush(seq=-1) must preserve dedup for already-submitted 43");
					Assert::AreEqual(0ull, producer->GetStats().duplicateSubmits,
						L"Pass 3 MF-2: zero Producer::Submit duplicates across BacklogFlush");
					feed->OnArrival(MakeFeedEntry(44u, 1u, buf));
					feed->OnArrival(MakeFeedEntry(45u, 1u, buf));
					const auto wait44_45 = std::chrono::steady_clock::now() + std::chrono::seconds(3);
					while (!hasPair(44u, 45u) && std::chrono::steady_clock::now() < wait44_45)
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
					Assert::IsFalse(hasPair(43u, 44u),
						L"Pass 4 MF-2: empty-queue BacklogFlush(seq=-1) must latch pendingForceBreak_ so adjacent (43->44) is ABSENT");
					Assert::IsTrue(hasPair(44u, 45u),
						L"Pass 4 MF-2: pair (44->45) resumes cleanly after empty-queue BacklogFlush");
				}

				// Flush, Reset, LiveQueueReset, Discontinuity, FormatChange each wipe buffers AND reset stream state:
				// - Pass 2 MF-1: Bill's mismatched f.generation (e.g. 999) in QueueFacts must NOT poison cfg_.generation!
				// - Pass 1 MF-1: new stream restarting at seq=1 after Flush/Reset/FormatChange must submit cleanly (not wedged).
				const RendererExtension::QueueEvent wipeEvents[] = {
					RendererExtension::QueueEvent::Flush,
					RendererExtension::QueueEvent::Reset,
					RendererExtension::QueueEvent::LiveQueueReset,
					RendererExtension::QueueEvent::Discontinuity,
					RendererExtension::QueueEvent::FormatChange,
				};
				uint64_t gen = 2u;
				for (RendererExtension::QueueEvent ev : wipeEvents)
				{
					readyState.store(0, std::memory_order_release);
					auto ka = std::make_shared<int>(static_cast<int>(gen));
					std::weak_ptr<int> wk = ka;
					feed->SyncConfig(DefaultFeedConfig(gen));
					feed->OnArrival(MakeFeedEntry(30u, gen, buf, ka));
					ka.reset();
					Assert::IsFalse(wk.expired());
					RendererExtension::QueueFacts f;
					f.kind = ev;
					f.seq = -1;
					f.generation = 999;   // Bill's queue generation (distinct namespace from StreamGeneration!)
					feed->OnQueueEvent(f);
					Assert::IsTrue(wk.expired(), L"T4 wipe event must release all held frame buffers");
					// Pass 2 MF-1: mismatched Bill queue generation=999 must NOT poison cfg_.generation; same-gen arrival still works.
					readyState.store(1, std::memory_order_release);
					const uint64_t subsSameGen = feed->SnapshotStats().submits;
					feed->OnArrival(MakeFeedEntry(1u, gen, buf));
					Assert::AreEqual(subsSameGen + 1u, feed->SnapshotStats().submits,
						L"Pass 2 MF-1: QueueEvent with Bill generation must not poison StreamGeneration or wedge seq=1");
					// SyncConfig advances StreamGeneration to gen+1 -> old-gen frame rejected as stale, new-gen seq=1 submits.
					feed->SyncConfig(DefaultFeedConfig(gen + 1u));
					const uint64_t staleBefore = feed->SnapshotStats().staleDropped;
					feed->OnArrival(MakeFeedEntry(31u, gen, buf));
					Assert::AreEqual(staleBefore + 1u, feed->SnapshotStats().staleDropped,
						L"T4: old-generation frame after SyncConfig gen bump must be rejected as stale");
					++gen;
					const uint64_t subsBefore = feed->SnapshotStats().submits;
					feed->OnArrival(MakeFeedEntry(1u, gen, buf));
					Assert::AreEqual(subsBefore + 1u, feed->SnapshotStats().submits,
						L"MF-1: new stream starting at seq=1 after gen bump must submit cleanly");
				}

				// ---- T4 Upgrade: Drop survivor arriving AFTER Drop, Gap Order B (Gap before arrival) + p1LateDrops
				//      negative control, stale older generation in OnTaken/OnP1Published, and duplicate/non-monotonic guards ----
				{
					auto seamUp = std::make_shared<MotionAhead::Producer::TestEngine>();
					seamUp->job = [](uint64_t, uint64_t) { return true; };
					auto prodUp = std::make_shared<MotionAhead::Producer>();
					struct UpStopGuard
					{
						std::shared_ptr<MotionAhead::Producer> p;
						~UpStopGuard() { if (p) p->Stop(); }
					} upStopGuard{ prodUp };
					Assert::IsTrue(prodUp->StartForTest(seamUp));
					auto hasUpPair = [&](uint64_t a, uint64_t b) -> bool {
						return prodUp->Take(a, b) != nullptr;
					};

					auto feedUp = std::make_shared<MotionAhead::MotionFeed>();
					std::atomic<int> upReady{ 1 };
					feedUp->SetTestP1Hooks([&](uint64_t) { return upReady.load(std::memory_order_acquire); }, nullptr);
					feedUp->Attach(nullptr, prodUp);
					struct UpFeedGuard
					{
						std::shared_ptr<MotionAhead::MotionFeed> f;
						~UpFeedGuard() { if (f) { f->DetachSignal(); f->Close(); } }
					} upFeedGuard{ feedUp };
					feedUp->SyncConfig(DefaultFeedConfig(5u));

					// (a) Drop survivor arriving AFTER Drop: establish (12->13), fire Drop(14) while entries_ is empty
					//     (latches pendingForceBreak_), then deliver consecutive 14 & 15 (continuous timestamps).
					//     Pair (13->14) MUST be absent while (14->15) forms cleanly.
					feedUp->OnArrival(MakeFeedEntry(12u, 5u, buf));
					feedUp->OnArrival(MakeFeedEntry(13u, 5u, buf));
					const auto wait12_13 = std::chrono::steady_clock::now() + std::chrono::seconds(3);
					while (!hasUpPair(12u, 13u) && std::chrono::steady_clock::now() < wait12_13)
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
					Assert::IsTrue(hasUpPair(12u, 13u), L"T4 Drop-after precondition: (12->13) published");
					Assert::AreEqual<size_t>(0u, feedUp->SnapshotStats().waiting);
					feedUp->OnTaken(12u, 5u);

					RendererExtension::QueueFacts dropLater;
					dropLater.kind = RendererExtension::QueueEvent::Drop;
					dropLater.seq = 14;
					feedUp->OnQueueEvent(dropLater);
					const uint64_t subsBefore14 = feedUp->SnapshotStats().submits;
					feedUp->OnArrival(MakeFeedEntry(14u, 5u, buf));
					feedUp->OnArrival(MakeFeedEntry(15u, 5u, buf));
					Assert::AreEqual(subsBefore14 + 2u, feedUp->SnapshotStats().submits,
						L"T4 Drop-after: survivor 14 and successor 15 submit after arriving post-Drop");
					const auto wait14_15 = std::chrono::steady_clock::now() + std::chrono::seconds(3);
					while (!hasUpPair(14u, 15u) && std::chrono::steady_clock::now() < wait14_15)
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
					Assert::IsFalse(hasUpPair(13u, 14u),
						L"T4 Drop-after: latched pendingForceBreak_ must pass breakBefore=true so (13->14) is ABSENT");
					Assert::IsTrue(hasUpPair(14u, 15u),
						L"T4 Drop-after: fresh pair (14->15) resumes cleanly");
					feedUp->OnTaken(15u, 5u);

					// (b) Gap Order B: Gap(20) arrives BEFORE frames 20 & 21 arrive.
					//     Both must be held by queueGapBarrier; OnTaken(20) must NOT increment p1LateDrops; 21 submits cleanly.
					RendererExtension::QueueFacts gapFirst;
					gapFirst.kind = RendererExtension::QueueEvent::Gap;
					gapFirst.seq = 20;
					feedUp->OnQueueEvent(gapFirst);
					const uint64_t subsBeforeGapB = feedUp->SnapshotStats().submits;
					const uint64_t p1LateBeforeGapB = feedUp->SnapshotStats().p1LateDrops;
					auto ka20b = std::make_shared<int>(20);
					std::weak_ptr<int> w20b = ka20b;
					feedUp->OnArrival(MakeFeedEntry(20u, 5u, buf, ka20b));
					feedUp->OnArrival(MakeFeedEntry(21u, 5u, buf));
					ka20b.reset();
					Assert::AreEqual(subsBeforeGapB, feedUp->SnapshotStats().submits,
						L"T4 Gap Order B: frames 20 and 21 arriving after Gap(20) must be held by queueGapBarrier");
					Assert::IsFalse(w20b.expired(), L"T4 Gap Order B: held frame 20 remains queued");
					// Stale older generation OnTaken (4 < 5) must NOT clear pendingGapSeqs_, drop gen-5 entries,
					// advance lastTakenSeq_, or roll cfg_.generation backwards.
					feedUp->OnTaken(999u, 4u);
					Assert::AreEqual(subsBeforeGapB, feedUp->SnapshotStats().submits,
						L"T4 stale OnTaken(gen=4 < 5): must not release gap barrier or submit gen-5 frames");
					Assert::IsFalse(w20b.expired(), L"T4 stale OnTaken(gen=4 < 5): must not drop gen-5 frame 20");
					Assert::AreEqual(5ull, feedUp->EngagedGeneration(),
						L"T4 stale OnTaken(gen=4 < 5): must not roll generation backwards");
					// Current-gen OnTaken(20, 5) releases barrier cleanly without incrementing p1LateDrops.
					feedUp->OnTaken(20u, 5u);
					Assert::IsTrue(w20b.expired(), L"T4 Gap Order B: frame 20 released on OnTaken(20)");
					Assert::AreEqual(p1LateBeforeGapB, feedUp->SnapshotStats().p1LateDrops,
						L"T4 Gap Order B: frame 20 held by queueGapBarrier must NOT increment p1LateDrops");
					Assert::AreEqual(subsBeforeGapB + 1u, feedUp->SnapshotStats().submits,
						L"T4 Gap Order B: frame 21 must submit cleanly right after OnTaken(20)");
					Assert::AreEqual(21ull, feedUp->SnapshotStats().lastSubmittedSeq);
					feedUp->OnTaken(21u, 5u);

					// Negative control for p1LateDrops: a frame waiting for P1 with NO queueGapBarrier MUST increment p1LateDrops.
					upReady.store(0, std::memory_order_release);
					feedUp->OnArrival(MakeFeedEntry(22u, 5u, buf));
					const uint64_t p1LateBeforeNeg = feedUp->SnapshotStats().p1LateDrops;
					feedUp->OnTaken(22u, 5u);
					Assert::AreEqual(p1LateBeforeNeg + 1u, feedUp->SnapshotStats().p1LateDrops,
						L"T4 p1LateDrops negative control: non-gap P1-waiting frame dropped at OnTaken must increment p1LateDrops");

					// Stale OnP1Published / stale-gen entry isolation: while gen==5 and P1 not ready, gen-4 entry is dropped as stale
					// and OnP1Published(23) never submits or releases the waiting gen-5 entry.
					auto ka23 = std::make_shared<int>(23);
					std::weak_ptr<int> w23 = ka23;
					feedUp->OnArrival(MakeFeedEntry(23u, 5u, buf, ka23));
					ka23.reset();
					const uint64_t staleBeforeOldGen = feedUp->SnapshotStats().staleDropped;
					feedUp->OnArrival(MakeFeedEntry(23u, 4u, buf));
					Assert::AreEqual(staleBeforeOldGen + 1u, feedUp->SnapshotStats().staleDropped,
						L"T4 stale gen: older gen-4 frame rejected as staleDropped");
					feedUp->OnP1Published(23u);
					Assert::IsFalse(w23.expired(), L"T4: waiting gen-5 frame 23 stays queued while P1 slot is unready");
					upReady.store(1, std::memory_order_release);
					feedUp->OnP1Published(23u);
					Assert::IsTrue(w23.expired(), L"T4: gen-5 frame 23 submits once P1 slot is ready");

					// Re-arrival of already-submitted equal (23) and lower (21) seqs on gen 5:
					// MotionFeed::OnArrival filters them cleanly (zero extra submits, zero duplicates, zero non-monotonic submits);
					// direct Producer::Submit non-monotonic re-submit of older seq (21 < 23) increments Producer::duplicateSubmits.
					const auto beforeDup = feedUp->SnapshotStats();
					feedUp->OnArrival(MakeFeedEntry(23u, 5u, buf));
					feedUp->OnArrival(MakeFeedEntry(21u, 5u, buf));
					const auto afterDup = feedUp->SnapshotStats();
					Assert::AreEqual(beforeDup.submits, afterDup.submits,
						L"T4 dup/non-monotonic: re-arriving submitted seqs 23 and 21 must not re-submit");
					Assert::AreEqual(0ull, afterDup.duplicateSubmits,
						L"T4 dup: MotionFeed duplicateSubmits stays 0");
					Assert::AreEqual(0ull, afterDup.nonMonotonicSubmits,
						L"T4 non-monotonic: MotionFeed nonMonotonicSubmits stays 0");
					Assert::AreEqual(0ull, prodUp->GetStats().duplicateSubmits,
						L"T4 dup: Producer duplicateSubmits stays 0 through MotionFeed");
					// Verify Producer's duplicate ring directly catches a non-monotonic re-submit of 21 (< lastSubmitted 23).
					const auto wait23 = std::chrono::steady_clock::now() + std::chrono::seconds(3);
					while (prodUp->GetStats().frames < 6u && std::chrono::steady_clock::now() < wait23)
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
					const AnalysisLumaSource validSrc = MakeValidP010Source(buf);
					prodUp->Submit(21u, 5u, validSrc);
					Assert::AreEqual(1ull, prodUp->GetStats().duplicateSubmits,
						L"T4 dup negative control: direct Producer::Submit of older seq 21 must increment duplicateSubmits");
				}
				// ---- BH1-1: QueueEvent::Gap(f.seq = -1) while N is queued in entries_ MUST latch pendingForceBreak_
				//      so OnTaken(N) popping N cannot discard forceBreakBefore before N+1 arrives. ----
				{
					auto seamBh = std::make_shared<MotionAhead::Producer::TestEngine>();
					seamBh->job = [](uint64_t, uint64_t) { return true; };
					auto prodBh = std::make_shared<MotionAhead::Producer>();
					struct BhStopGuard
					{
						std::shared_ptr<MotionAhead::Producer> p;
						~BhStopGuard() { if (p) p->Stop(); }
					} bhStopGuard{ prodBh };
					Assert::IsTrue(prodBh->StartForTest(seamBh));
					auto hasBhPair = [&](uint64_t a, uint64_t b) -> bool {
						return prodBh->Take(a, b) != nullptr;
					};

					auto feedBh = std::make_shared<MotionAhead::MotionFeed>();
					std::atomic<int> bhReady{ 1 };
					feedBh->SetTestP1Hooks([&](uint64_t) { return bhReady.load(std::memory_order_acquire); }, nullptr);
					feedBh->Attach(nullptr, prodBh);
					struct BhFeedGuard
					{
						std::shared_ptr<MotionAhead::MotionFeed> f;
						~BhFeedGuard() { if (f) { f->DetachSignal(); f->Close(); } }
					} bhFeedGuard{ feedBh };
					feedBh->SyncConfig(DefaultFeedConfig(9u));

					// Establish run (30 -> 31).
					feedBh->OnArrival(MakeFeedEntry(30u, 9u, buf));
					feedBh->OnArrival(MakeFeedEntry(31u, 9u, buf));
					const auto wait30_31 = std::chrono::steady_clock::now() + std::chrono::seconds(3);
					while (!hasBhPair(30u, 31u) && std::chrono::steady_clock::now() < wait30_31)
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
					Assert::IsTrue(hasBhPair(30u, 31u), L"BH1-1 precondition: (30->31) published");
					feedBh->OnTaken(30u, 9u);

					// Hold frame 32 in entries_ (non-empty!), fire Gap(-1) before OnTaken(32), then pop 32.
					bhReady.store(0, std::memory_order_release);
					feedBh->OnArrival(MakeFeedEntry(32u, 9u, buf));
					Assert::AreEqual<size_t>(1u, feedBh->SnapshotStats().waiting,
						L"BH1-1 precondition: frame 32 must be queued in entries_ when Gap(-1) fires");
					RendererExtension::QueueFacts gapNeg;
					gapNeg.kind = RendererExtension::QueueEvent::Gap;
					gapNeg.seq = -1;
					feedBh->OnQueueEvent(gapNeg);
					feedBh->OnTaken(32u, 9u);

					// Release P1 and deliver 33 & 34: pair across the gap (31->33 / 32->33) MUST be absent, (33->34) MUST publish.
					bhReady.store(1, std::memory_order_release);
					feedBh->OnArrival(MakeFeedEntry(33u, 9u, buf));
					feedBh->OnArrival(MakeFeedEntry(34u, 9u, buf));
					const auto wait33_34 = std::chrono::steady_clock::now() + std::chrono::seconds(3);
					while (!hasBhPair(33u, 34u) && std::chrono::steady_clock::now() < wait33_34)
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
					Assert::IsFalse(hasBhPair(31u, 33u),
						L"BH1-1: Gap(-1) while frame 32 is queued must not bridge (31->33) across the gap");
					Assert::IsFalse(hasBhPair(32u, 33u),
						L"BH1-1: Gap(-1) must not bridge (32->33) across the gap");
					Assert::IsTrue(hasBhPair(33u, 34u),
						L"BH1-1: fresh pair (33->34) must resume cleanly after the gap");
					Assert::AreEqual(uint64_t{ 4u }, feedBh->SnapshotStats().submits,
						L"BH1-1: frames 30, 31, 33, 34 submit cleanly (32 taken before P1)");
				}
				feed->DetachSignal();
				feed->Close();
				producer->Stop();
			}

			// ---- T5: 200 rounds of Attach/Detach/Close under concurrent P1 signals -> zero hangs, zero leaked buffers ----
			{
				VpSkeleton::PublishedSignalBroker broker;
				int hostTag = 0;
				std::atomic<bool> stopHammer{ false };
				std::atomic<uint64_t> seqCounter{ 1u };
				std::thread hammer([&]() {
					while (!stopHammer.load(std::memory_order_acquire))
						broker.Notify(&hostTag, VpSkeleton::kP1HalfLuma, seqCounter.fetch_add(1u, std::memory_order_relaxed));
				});

				auto seam = std::make_shared<MotionAhead::Producer::TestEngine>();
				seam->job = [](uint64_t, uint64_t) { return true; };
				auto producer = std::make_shared<MotionAhead::Producer>();
				Assert::IsTrue(producer->StartForTest(seam));

				for (int round = 0; round < 200; ++round)
				{
					const auto t0 = std::chrono::steady_clock::now();
					auto feed = std::make_shared<MotionAhead::MotionFeed>();
					feed->SetTestP1Hooks([](uint64_t) { return 0; }, nullptr);
					feed->Attach(nullptr, producer);
					feed->SyncConfig(DefaultFeedConfig(static_cast<uint64_t>(round + 1)));

					std::atomic<bool> closedFlag{ false };
					std::atomic<int> postCloseCalls{ 0 };
					const std::weak_ptr<MotionAhead::MotionFeed> weakFeed = feed;
					const uint64_t tok = broker.Subscribe(&hostTag, VpSkeleton::kP1HalfLuma,
						[weakFeed, &closedFlag, &postCloseCalls](VpSkeleton::ProductId, uint64_t seq) {
							if (closedFlag.load(std::memory_order_acquire))
								++postCloseCalls;
							if (auto s = weakFeed.lock())
								s->OnP1Published(seq);
						});

					auto ka = std::make_shared<int>(round);
					std::weak_ptr<int> wk = ka;
					feed->OnArrival(MakeFeedEntry(static_cast<uint64_t>(round + 1), static_cast<uint64_t>(round + 1), buf, ka));
					ka.reset();

					// Exact 4-step shutdown order: 1. unsubscribe-and-wait (both broker and feed->DetachSignal), 2. close feed.
					feed->DetachSignal();
					broker.UnsubscribeAndWait(tok);
					closedFlag.store(true, std::memory_order_release);
					feed->Close();

					const auto dtMs = std::chrono::duration_cast<std::chrono::milliseconds>(
						std::chrono::steady_clock::now() - t0).count();
					Assert::IsTrue(dtMs < 2000, L"T5: round must never hang over 2 s");
					Assert::AreEqual(0, postCloseCalls.load(), L"T5: zero callbacks after unsubscribe-and-wait");
					Assert::IsTrue(wk.expired(), L"T5: zero frame buffers held after Close");
				}
				stopHammer.store(true, std::memory_order_release);
				hammer.join();
				producer->Stop();
			}

			// ---- T6: P1 without a lane (-1) offers to worker once per frame and submits cleanly ----
			{
				std::atomic<uint64_t> lastJobRan{ 0u };
				auto seam = std::make_shared<MotionAhead::Producer::TestEngine>();
				seam->job = [&](uint64_t seq, uint64_t) {
					lastJobRan.store(seq, std::memory_order_release);
					return true;
				};
				auto producer = std::make_shared<MotionAhead::Producer>();
				struct T6StopGuard
				{
					std::shared_ptr<MotionAhead::Producer> p;
					~T6StopGuard() { if (p) p->Stop(); }
				} t6StopGuard{ producer };
				Assert::IsTrue(producer->StartForTest(seam));
				auto feed = std::make_shared<MotionAhead::MotionFeed>();
				std::vector<uint64_t> offeredSeqs;
				feed->SetTestP1Hooks(
					[](uint64_t) { return -1; },   // no lane granted
					[&](uint64_t seq, const VpvAnalysisLumaSource&) { offeredSeqs.push_back(seq); });
				feed->Attach(nullptr, producer);
				feed->SyncConfig(DefaultFeedConfig(1));

				for (uint64_t seq = 1u; seq <= 6u; ++seq)
					feed->OnArrival(MakeFeedEntry(seq, 1u, buf));
				feed->Pump();

				const auto st = feed->SnapshotStats();
				Assert::AreEqual(6ull, st.noLaneOffers, L"T6: each frame offered once to worker P1CpuFill");
				Assert::AreEqual<size_t>(6u, offeredSeqs.size());
				Assert::AreEqual(6ull, st.submits, L"T6: pairs still submitted when no lane is granted");
				Assert::AreEqual(0ull, st.duplicateSubmits);

				// Pass 3 SF-2: while Thread A is inside OfferP1CpuSource (OfferState::Offering), Thread B's
				// concurrent Pump() MUST NOT submit seq=7 ahead of OfferP1CpuSource returning!
				{
					std::mutex om;
					std::condition_variable ocv;
					bool offerEntered = false;
					bool allowOfferFinish = false;
					std::atomic<uint64_t> submitsWhileOffering{ 999ull };
					feed->SetTestP1Hooks(
						[](uint64_t) { return -1; },
						[&](uint64_t seq, const VpvAnalysisLumaSource&) {
							if (seq == 7u)
							{
								std::unique_lock<std::mutex> lk(om);
								offerEntered = true;
								ocv.notify_all();
								ocv.wait(lk, [&]() { return allowOfferFinish; });
							}
						});
					const uint64_t subsBefore7 = feed->SnapshotStats().submits;
					std::thread tOffer([&]() {
						feed->OnArrival(MakeFeedEntry(7u, 1u, buf));
					});
					{
						std::unique_lock<std::mutex> lk(om);
						ocv.wait(lk, [&]() { return offerEntered; });
					}
					feed->Pump();
					submitsWhileOffering.store(feed->SnapshotStats().submits, std::memory_order_release);
					{
						std::lock_guard<std::mutex> lk(om);
						allowOfferFinish = true;
					}
					ocv.notify_all();
					tOffer.join();
					Assert::AreEqual(subsBefore7, submitsWhileOffering.load(std::memory_order_acquire),
						L"Pass 3 SF-2: concurrent Pump() must NOT submit while OfferP1CpuSource is still in flight");
					Assert::AreEqual(subsBefore7 + 1u, feed->SnapshotStats().submits,
						L"Pass 3 SF-2: seq=7 submits immediately once OfferP1CpuSource finishes");
				}

				// Pass 4 MF-1: Producer::Submit recent-submit ring (2 * kRingMaxLead) catches non-adjacent duplicates
				// strictly AFTER the worker has actually dequeued & processed all prior jobs (non-vacuous).
				{
					AnalysisLumaSource empty;
					producer->Submit(100u, 9u, empty);
					producer->Submit(101u, 9u, empty);
					producer->Submit(102u, 9u, empty);
					const auto wait102 = std::chrono::steady_clock::now() + std::chrono::seconds(3);
					while (lastJobRan.load(std::memory_order_acquire) < 102u && std::chrono::steady_clock::now() < wait102)
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
					Assert::AreEqual(102ull, lastJobRan.load(std::memory_order_acquire),
						L"Pass 4 MF-1 precondition: worker must have dequeued and completed 100..102 before dup check");
					const uint64_t dupsBefore = producer->GetStats().duplicateSubmits;
					producer->Submit(100u, 9u, empty);   // non-adjacent duplicate after dequeue
					Assert::AreEqual(dupsBefore + 1u, producer->GetStats().duplicateSubmits,
						L"Pass 4 MF-1: Producer::Submit must detect non-adjacent duplicate after dequeue");

					// Ring wrap check across exact capacity (2 * kRingMaxLead): 200..225 fill the ring, 226 evicts 200
					// (verified not flagged as dup, overwriting 201), while 202 remains in the ring and is caught.
					const uint64_t ringCap = static_cast<uint64_t>(MotionAhead::kRingMaxLead) * 2u;
					for (uint64_t s = 200u; s < 200u + ringCap; ++s)
						producer->Submit(s, 10u, empty);
					const uint64_t lastSeq = 200u + ringCap - 1u;
					const auto waitWrap = std::chrono::steady_clock::now() + std::chrono::seconds(3);
					while (lastJobRan.load(std::memory_order_acquire) < lastSeq && std::chrono::steady_clock::now() < waitWrap)
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
					Assert::AreEqual(lastSeq, lastJobRan.load(std::memory_order_acquire),
						L"Pass 4 wrap precondition: worker must complete full ring of jobs");
					const uint64_t dupsBeforeWrap = producer->GetStats().duplicateSubmits;
					producer->Submit(200u + ringCap, 10u, empty);   // wraps and evicts 200 (slot H)
					Assert::AreEqual(dupsBeforeWrap, producer->GetStats().duplicateSubmits,
						L"Pass 5 wrap: fresh seq 200+ringCap is not a duplicate");
					producer->Submit(200u, 10u, empty);             // 200 was just evicted -> NOT a dup (proves exact capacity 2*kRingMaxLead); overwrites slot H+1 (201)
					Assert::AreEqual(dupsBeforeWrap, producer->GetStats().duplicateSubmits,
						L"Pass 5 wrap: evicted oldest seq 200 must NOT be flagged as duplicate (exact ring capacity)");
					producer->Submit(202u, 10u, empty);             // 202 still inside ring (slot H+2) -> caught as dup!
					Assert::AreEqual(dupsBeforeWrap + 1u, producer->GetStats().duplicateSubmits,
						L"Pass 5 wrap: seq 202 still inside ring must be caught as duplicate");
				}

				feed->DetachSignal();
				feed->Close();
				producer->Stop();
			}
		}

		// S3: MotionFeed::StatusSegment() must report no-lane offers and p1-late drops (alongside overflow
		// and p1-cb exceptions) whenever non-zero, and stay empty when idle.
		BEGIN_TEST_METHOD_ATTRIBUTE(S3_MotionFeedStatusSegmentReportsNoLaneOffersP1LateDropsOverflowAndP1CbExceptions)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(S3_MotionFeedStatusSegmentReportsNoLaneOffersP1LateDropsOverflowAndP1CbExceptions)
		{
			auto buf = std::make_shared<std::vector<uint8_t>>(64u * 48u * 3u, 64u);
			auto seam = std::make_shared<MotionAhead::Producer::TestEngine>();
			seam->job = [](uint64_t, uint64_t) { return true; };
			auto producer = std::make_shared<MotionAhead::Producer>();
			struct StopGuard { std::shared_ptr<MotionAhead::Producer> p; ~StopGuard() { if (p) p->Stop(); } } stopGuard{ producer };
			Assert::IsTrue(producer->StartForTest(seam));

			auto feed = std::make_shared<MotionAhead::MotionFeed>();
			std::atomic<int> hookMode{ 0 };   // 0=wait P1, -1=no lane, 1=ready, 2=throw
			feed->SetTestP1Hooks(
				[&](uint64_t) -> int {
					const int m = hookMode.load(std::memory_order_acquire);
					if (m == 2)
						throw std::runtime_error("s3/s5 injected p1 check throw");
					return m;
				},
				[](uint64_t, const VpvAnalysisLumaSource&) {});
			feed->Attach(nullptr, producer);
			MotionAhead::MotionFeed::Config cfg = DefaultFeedConfig(1);
			cfg.queueCapacity = 4;
			feed->SyncConfig(cfg);

			// Idle negative control: empty status segment when all counters are zero.
			Assert::IsTrue(feed->StatusSegment().empty(),
				L"S3 negative control: idle MotionFeed must return empty StatusSegment()");

			// 1. Trigger no-lane offer -> StatusSegment reports "no-lane offers 1" and P1FallbackState.noLaneActive == true.
			hookMode.store(-1, std::memory_order_release);
			feed->OnArrival(MakeFeedEntry(1u, 1u, buf));
			{
				const auto fb = feed->GetP1FallbackState();
				Assert::IsTrue(fb.noLaneActive, L"S3: no-lane offer must set noLaneActive");
				Assert::AreEqual<uint64_t>(1ull, fb.noLaneOffers);
				const std::string seg = feed->StatusSegment();
				Assert::IsTrue(seg.find("no-lane offers 1") != std::string::npos,
					L"S3: StatusSegment() must show no-lane offers when non-zero");
				Assert::IsTrue(seg.find("p1-late drops") == std::string::npos,
					L"S3 negative control: p1-late drops omitted while 0");
				Assert::IsTrue(seg.find("overflow ") == std::string::npos,
					L"S3 negative control: overflow omitted while 0");
				Assert::IsTrue(seg.find("p1-cb exceptions") == std::string::npos,
					L"S3 negative control: p1-cb exceptions omitted while 0");
			}

			// 2. Trigger p1-late drop: seq 2 waits for P1 (hookMode=0), then OnTaken(2) drops it late.
			hookMode.store(0, std::memory_order_release);
			feed->OnArrival(MakeFeedEntry(2u, 1u, buf));
			feed->OnTaken(2u, 1u);
			{
				const auto fb = feed->GetP1FallbackState();
				Assert::IsTrue(fb.p1LateActive, L"S3: dropping a P1-waiting entry at OnTaken must set p1LateActive");
				Assert::AreEqual<uint64_t>(1ull, fb.p1LateDrops);
				Assert::AreEqual<uint64_t>(2ull, fb.lastP1LateSeq);
				const std::string seg = feed->StatusSegment();
				Assert::IsTrue(seg.find("no-lane offers 1") != std::string::npos,
					L"S3: StatusSegment() keeps cumulative no-lane offers");
				Assert::IsTrue(seg.find(", p1-late drops 1") != std::string::npos,
					L"S3: StatusSegment() must show p1-late drops when non-zero");
			}

			// 3. Trigger overflow (queueCapacity == 4: enqueue 5 waiting frames 3..7 -> oldest overflows).
			for (uint64_t s = 3u; s <= 7u; ++s)
				feed->OnArrival(MakeFeedEntry(s, 1u, buf));
			{
				const std::string seg = feed->StatusSegment();
				Assert::IsTrue(seg.find(", overflow 1") != std::string::npos,
					L"S3: StatusSegment() must show overflow when non-zero");
			}

			// 4. Trigger OnP1Published exception -> StatusSegment reports ", p1-cb exceptions 1".
			hookMode.store(2, std::memory_order_release);
			feed->OnP1Published(4u);
			{
				const std::string seg = feed->StatusSegment();
				Assert::IsTrue(seg.find(", p1-cb exceptions 1") != std::string::npos,
					L"S3/S5: StatusSegment() must show p1-cb exceptions when non-zero");
			}

			feed->DetachSignal();
			feed->Close();
		}

		// S5: MotionFeed::OnP1Published is noexcept; exceptions inside P1 check / pump (both std::exception
		// and unknown non-std throws) must be caught, counted atomically in onP1PublishedExceptions, surfaced
		// in StatusSegment(), and must allow subsequent frames to submit normally.
		BEGIN_TEST_METHOD_ATTRIBUTE(S5_MotionFeedOnP1PublishedNoexceptIsolatesExceptionsAndContinues)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(S5_MotionFeedOnP1PublishedNoexceptIsolatesExceptionsAndContinues)
		{
			auto buf = std::make_shared<std::vector<uint8_t>>(64u * 48u * 3u, 80u);
			auto seam = std::make_shared<MotionAhead::Producer::TestEngine>();
			seam->job = [](uint64_t, uint64_t) { return true; };
			auto producer = std::make_shared<MotionAhead::Producer>();
			struct StopGuard { std::shared_ptr<MotionAhead::Producer> p; ~StopGuard() { if (p) p->Stop(); } } stopGuard{ producer };
			Assert::IsTrue(producer->StartForTest(seam));

			auto feed = std::make_shared<MotionAhead::MotionFeed>();
			std::atomic<int> mode{ 0 };   // 0=not ready, 1=ready, 2=throw std::bad_alloc, 3=throw int
			auto hook = [&](uint64_t) -> int {
				const int m = mode.load(std::memory_order_acquire);
				if (m == 2) throw std::bad_alloc();
				if (m == 3) throw 42;
				return m;
			};

			// Mandatory negative control: prove the hook actually throws when called directly.
			mode.store(2, std::memory_order_release);
			Assert::ExpectException<std::bad_alloc>([&]() { (void)hook(1u); },
				L"S5 negative control: P1 hook must genuinely throw std::bad_alloc");

			mode.store(0, std::memory_order_release);
			feed->SetTestP1Hooks(hook, nullptr);
			feed->Attach(nullptr, producer);
			feed->SyncConfig(DefaultFeedConfig(1));

			feed->OnArrival(MakeFeedEntry(1u, 1u, buf));
			feed->OnArrival(MakeFeedEntry(2u, 1u, buf));
			feed->OnArrival(MakeFeedEntry(3u, 1u, buf));
			Assert::AreEqual(0ull, feed->SnapshotStats().submits);

			// Fire throwing OnP1Published (noexcept — uncaught throw would std::terminate the process!).
			mode.store(2, std::memory_order_release);
			feed->OnP1Published(1u);
			mode.store(3, std::memory_order_release);
			feed->OnP1Published(2u);

			const auto sAfterThrow = feed->SnapshotStats();
			Assert::AreEqual(2ull, sAfterThrow.onP1PublishedExceptions,
				L"S5: OnP1Published must catch and count both std::exception and unknown exceptions");
			Assert::IsTrue(feed->StatusSegment().find(", p1-cb exceptions 2") != std::string::npos,
				L"S5: StatusSegment must expose p1-cb exceptions count");

			// Subsequent clean P1 publish submits all queued frames normally.
			mode.store(1, std::memory_order_release);
			feed->OnP1Published(1u);
			const auto sRecovered = feed->SnapshotStats();
			Assert::AreEqual(3ull, sRecovered.submits,
				L"S5: MotionFeed must recover and submit frames 1..3 normally after OnP1Published exceptions");
			Assert::AreEqual(2ull, sRecovered.onP1PublishedExceptions);

			feed->DetachSignal();
			feed->Close();
		}

		// Part D1 real end-to-end integration test (no SetTestP1Hooks):
		// SkeletonModule -> PublishedSignalBroker -> PublishedSlotValid -> MotionFeed -> MotionAhead::Producer.
		BEGIN_TEST_METHOD_ATTRIBUTE(PartD1_SkeletonModule_Broker_PublishedSlotValid_MotionFeed_EndToEnd)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PartD1_SkeletonModule_Broker_PublishedSlotValid_MotionFeed_EndToEnd)
		{
			namespace RE = RendererExtension;
			namespace Tap = VpFrameAnalysis::SourceFrameTap;

			constexpr uint32_t kW = 64u;
			constexpr uint32_t kH = 48u;
			static std::atomic<int> cfgCounter{ 0 };
			char tempDir[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, tempDir);
			const std::string cfgPath = std::string(tempDir) + "vp-motionfeed-e2e-" +
				std::to_string(GetCurrentProcessId()) + "-" + std::to_string(cfgCounter.fetch_add(1)) + ".cfg";
			struct TempCfgGuard
			{
				std::string path;
				~TempCfgGuard() { std::remove(path.c_str()); }
			} cfgGuard{ cfgPath };
			{
				std::ofstream out(cfgPath, std::ios::binary | std::ios::trunc);
				out << "[vpv.skeleton]\nanalysis_lane=on\n";
			}

			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			struct HubGuard
			{
				~HubGuard() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); }
			} hubGuard;

			std::atomic<uint64_t> clkBase{ 1000u };
			std::atomic<uint64_t> clkCalls{ 0u };
			auto loader = [cfgPath](ConfigFile& c) { return c.Load(cfgPath, ConfigFile::ReadPolicy::Fresh); };
			auto skOwned = std::make_unique<Vpv::Skeleton::SkeletonModule>(
				loader, [&clkBase, &clkCalls]() { return clkBase.load() + clkCalls.fetch_add(1u); });
			auto resyncOwned = std::make_unique<Vpv::Resync::ResyncExtension>();
			Vpv::Skeleton::SkeletonModule* const sk = skOwned.get();
			Vpv::Resync::ResyncExtension* const resync = resyncOwned.get();
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::move(resyncOwned));
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::move(skOwned));

			struct FakeRenderer
			{
				VpResync::Shadow resync;
				VpResync::Drive resyncDrive;
				Vpv::Resync::HostBinding binding{ this, resync, resyncDrive };
			} fakeRenderer;
			struct LifeGuard
			{
				Vpv::Skeleton::SkeletonModule* m;
				FakeRenderer* r;
				~LifeGuard()
				{
					if (m && r)
					{
						RE::LifecycleFacts f;
						f.host = r;
						f.kind = RE::Lifecycle::GpuReleased;
						m->OnLifecycle(f);
					}
				}
			} lifeGuard{ sk, &fakeRenderer };

			// Deterministic 10-bit luma backing store for Tap::Deliver across frames 0..8.
			std::vector<uint16_t> lumaStore(9u * size_t(kW) * size_t(kH), 512u);
			for (size_t i = 0; i < lumaStore.size(); ++i)
				lumaStore[i] = static_cast<uint16_t>(128u + ((i * 73u) % 768u));
			auto makeView = [&](uint64_t seq) {
				VpSkeleton::SourceFrameView v;
				v.seq = seq;
				v.luma = lumaStore.data() + size_t(seq % 9u) * size_t(kW) * size_t(kH);
				v.width = kW;
				v.height = kH;
				v.strideSamples = kW;
				v.msbShift = 6;
				return v;
			};
			auto driveLifecycle = [&]() {
				RE::LifecycleFacts rs;
				rs.host = &fakeRenderer;
				rs.kind = RE::Lifecycle::SettingsApplied;
				rs.subject = "on";
				resync->OnLifecycle(rs);
				RE::LifecycleFacts gpu;
				gpu.host = &fakeRenderer;
				gpu.kind = RE::Lifecycle::GpuCreated;
				sk->OnLifecycle(gpu);
			};
			auto ingress = [&](int64_t seq) {
				RE::IngressContext c;
				c.host = &fakeRenderer;
				c.seq = seq;
				c.queueGeneration = 1;
				c.stateKey = 0x1000;
				c.formatKey = 7;
				c.frameCounter = seq;
				c.timestamp = seq * 1000;
				c.ticksPerSecond = 24000;
				c.measuredRateHz = 24.0;
				resync->OnIngress(c);
			};
			auto beginFrame = [&](int64_t seq) {
				clkBase += 40000u;
				RE::FrameContext c;
				c.host = &fakeRenderer;
				c.phase = RE::FramePhase::Begin;
				c.seq = seq;
				resync->OnFrame(c);
				(void)sk->OnFrame(c);
			};
			auto afterFrame = [&](int64_t seq) {
				RE::FrameContext c;
				c.host = &fakeRenderer;
				c.phase = RE::FramePhase::AfterRender;
				c.seq = seq;
				(void)sk->OnFrame(c);
			};

			// Initialize SkeletonModule + ResyncExtension and seal frame 1 so the real lane bundle and
			// PublishedSink -> PublishedSignalBroker wiring are live.
			driveLifecycle();
			ingress(1);
			Assert::IsTrue(Tap::Deliver(&fakeRenderer, makeView(1u)),
				L"E2E precondition: frame 1 delivered to SourceFrameTap");
			beginFrame(1);
			afterFrame(1);
			Assert::IsTrue(sk->Active(&fakeRenderer),
				L"E2E precondition: SkeletonModule lane must be active");

			auto buf = std::make_shared<std::vector<uint8_t>>(size_t(kW) * size_t(kH) * 3u, 112u);
			auto seam = std::make_shared<MotionAhead::Producer::TestEngine>();
			seam->job = [](uint64_t, uint64_t) { return true; };
			auto producer = std::make_shared<MotionAhead::Producer>();
			struct ProdGuard
			{
				std::shared_ptr<MotionAhead::Producer> p;
				~ProdGuard() { if (p) p->Stop(); }
			} prodGuard{ producer };
			Assert::IsTrue(producer->StartForTest(seam));
			producer->SetDepth(2);
			producer->SetLead(2);

			// Real production path: NO SetTestP1Hooks! MotionFeed subscribes via IExternalDemand::Demand()
			// to the real SkeletonModule::publishedBroker_ and validates slots via real PublishedSlotValid().
			auto feed = std::make_shared<MotionAhead::MotionFeed>();
			feed->Attach(&fakeRenderer, producer);
			struct FeedGuard
			{
				std::shared_ptr<MotionAhead::MotionFeed> f;
				~FeedGuard() { if (f) { f->DetachSignal(); f->Close(); } }
			} feedGuard{ feed };
			feed->SyncConfig(DefaultFeedConfig(1u));

			// Negative control (slot-is-truth over real broker): queue seq 2 BEFORE delivering seq 2 to Tap,
			// then emit real spurious broker signals for seq 2 and seq 99. Zero submits allowed!
			feed->OnArrival(MakeFeedEntry(2u, 1u, buf));
			sk->NotifyPublished(&fakeRenderer, VpSkeleton::kP1HalfLuma, 99u);
			sk->NotifyPublished(&fakeRenderer, VpSkeleton::kP1HalfLuma, 2u);
			const auto sFalseWake = feed->SnapshotStats();
			Assert::IsTrue(sFalseWake.p1Signals >= 2ull,
				L"E2E negative control: MotionFeed must receive signals from real SkeletonModule broker");
			Assert::AreEqual(0ull, sFalseWake.submits,
				L"E2E negative control: real PublishedSlotValid must reject spurious broker wake-ups before P1 is published");
			Assert::AreEqual(0ull, sFalseWake.noLaneOffers,
				L"E2E: real lane slot path must be used (zero no-lane offers)");

			// Positive path 1: deliver real source frame 2 -> SkeletonModule worker computes & publishes kP1HalfLuma(2)
			// -> PublishedSignalBroker notifies MotionFeed::OnP1Published(2) -> PublishedSlotValid(2) == true -> Producer::Submit(2).
			const uint64_t signalsBeforeDeliver2 = sFalseWake.p1Signals;
			Assert::IsTrue(Tap::Deliver(&fakeRenderer, makeView(2u)));
			const auto waitSeq2 = std::chrono::steady_clock::now() + std::chrono::seconds(3);
			while (feed->SnapshotStats().submits < 1ull && std::chrono::steady_clock::now() < waitSeq2)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			const auto sAfter2 = feed->SnapshotStats();
			Assert::AreEqual(1ull, sAfter2.submits,
				L"E2E: real SkeletonModule P1 publish must trigger MotionFeed submit for seq 2 via broker");
			Assert::IsTrue(sAfter2.p1Signals > signalsBeforeDeliver2,
				L"E2E: real worker publish must fire SkeletonModule PublishedSignalBroker");
			Assert::AreEqual(0ull, sAfter2.noLaneOffers);

			// Positive path 2: advance seal to frame 2, queue & deliver frame 3 -> submits seq 3 cleanly.
			feed->OnTaken(2u, 1u);
			ingress(2);
			beginFrame(2);
			afterFrame(2);
			feed->OnArrival(MakeFeedEntry(3u, 1u, buf));
			Assert::IsTrue(Tap::Deliver(&fakeRenderer, makeView(3u)));
			const auto waitSeq3 = std::chrono::steady_clock::now() + std::chrono::seconds(3);
			while (feed->SnapshotStats().submits < 2ull && std::chrono::steady_clock::now() < waitSeq3)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));

			// Positive path 3 (early P1 publish before MotionFeed::OnArrival): deliver frame 4 first,
			// wait until slot 4 is published by SkeletonModule, then call OnArrival(4).
			feed->OnTaken(3u, 1u);
			ingress(3);
			beginFrame(3);
			afterFrame(3);
			const uint64_t signalsBeforeDeliver4 = feed->SnapshotStats().p1Signals;
			Assert::IsTrue(Tap::Deliver(&fakeRenderer, makeView(4u)));
			const auto waitP1_4 = std::chrono::steady_clock::now() + std::chrono::seconds(3);
			while (feed->SnapshotStats().p1Signals <= signalsBeforeDeliver4 &&
				std::chrono::steady_clock::now() < waitP1_4)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			feed->OnArrival(MakeFeedEntry(4u, 1u, buf));
			const auto waitSeq4 = std::chrono::steady_clock::now() + std::chrono::seconds(3);
			while (feed->SnapshotStats().submits < 3ull && std::chrono::steady_clock::now() < waitSeq4)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));

			const auto sFinal = feed->SnapshotStats();
			Assert::AreEqual(3ull, sFinal.submits,
				L"E2E: frames 2, 3, and 4 must each submit once through real SkeletonModule -> broker -> PublishedSlotValid -> MotionFeed");
			Assert::AreEqual(4ull, sFinal.lastSubmittedSeq);
			Assert::AreEqual(0ull, sFinal.noLaneOffers,
				L"E2E: zero no-lane fallback offers when real SkeletonModule lane serves P1");
			Assert::AreEqual(0ull, sFinal.duplicateSubmits);
			Assert::AreEqual(0ull, sFinal.nonMonotonicSubmits);
			Assert::AreEqual(3ull, producer->GetStats().submits,
				L"E2E: real Producer::Submit count must match MotionFeed submits");
			Assert::AreEqual(0ull, producer->GetStats().duplicateSubmits);
			Assert::IsTrue(sFinal.p1ToSubmitCount >= 1ull,
				L"E2E: P1-to-Submit latency must be recorded from real broker publish timestamps");
		}

		// H7, M5, L8, M13 regressions:
		//  - H7: stale gen-4 OnP1Published stamp never pollutes gen-5 OnArrival p1PublishedQpc latency;
		//        queued gen-5 entry ignores stale gen-4 arrival and stays isolated across generation bumps.
		//  - M5: BacklogFlush(seq <= 0) clears pendingGapSeqs_; pushing > queueCapacity distinct Gap seqs
		//        bounds pendingGapSeqs_ and latches pendingForceBreak_ = true (suppressing cross-gap pair).
		//  - L8 & M13: MotionFeed::OnArrival filters duplicate/non-monotonic arrivals cleanly before PumpLocked
		//        (duplicateSubmits == 0 through MotionFeed, defense-in-depth in PumpLocked + Producer::Submit
		//        ring tested directly); MotionFeed::StatusSegment() guard includes duplicateSubmits.
		BEGIN_TEST_METHOD_ATTRIBUTE(H7_M5_L8_M13_StaleGenP1Stamp_GapBound_AndDupStatusCoverage)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(H7_M5_L8_M13_StaleGenP1Stamp_GapBound_AndDupStatusCoverage)
		{
			auto buf = std::make_shared<std::vector<uint8_t>>(64u * 48u * 3u, 72u);
			auto seam = std::make_shared<MotionAhead::Producer::TestEngine>();
			seam->job = [](uint64_t, uint64_t) { return true; };
			auto producer = std::make_shared<MotionAhead::Producer>();
			struct StopGuard { std::shared_ptr<MotionAhead::Producer> p; ~StopGuard() { if (p) p->Stop(); } } stopGuard{ producer };
			Assert::IsTrue(producer->StartForTest(seam));
			auto hasPair = [&](uint64_t a, uint64_t b) -> bool { return producer->Take(a, b) != nullptr; };

			// ---- H7: stale gen-4 OnP1Published stamp must NOT pollute gen-5 OnArrival ----
			{
				auto feed = std::make_shared<MotionAhead::MotionFeed>();
				std::atomic<int> ready{ 1 };
				feed->SetTestP1Hooks([&](uint64_t) { return ready.load(std::memory_order_acquire); }, nullptr);
				feed->Attach(nullptr, producer);
				struct FeedGuard { std::shared_ptr<MotionAhead::MotionFeed> f; ~FeedGuard() { if (f) { f->DetachSignal(); f->Close(); } } } fg{ feed };

				feed->SyncConfig(DefaultFeedConfig(4u));
				feed->OnP1Published(10u); // stamps earlyP1_ at gen 4
				std::this_thread::sleep_for(std::chrono::milliseconds(15));
				feed->SyncConfig(DefaultFeedConfig(5u)); // bumps to gen 5 (must not inherit gen-4 stamp)
				feed->OnArrival(MakeFeedEntry(10u, 5u, buf));
				const auto st = feed->SnapshotStats();
				Assert::AreEqual(1ull, st.submits, L"H7: gen-5 frame 10 submits immediately when P1 is ready");
				Assert::AreEqual(0ull, st.p1ToSubmitCount,
					L"H7: gen-5 arrival must NOT inherit stale gen-4 OnP1Published QPC stamp");
				Assert::AreEqual(0.0, st.p1ToSubmitMaxMs, 1e-9,
					L"H7: p1ToSubmitMaxMs must stay 0.0 (unpolluted by 15 ms gen-4 gap)");

				// Queued gen-5 entry waiting for P1 must ignore a stale gen-4 entry & OnP1Published wake-up.
				ready.store(0, std::memory_order_release);
				auto ka11 = std::make_shared<int>(11);
				std::weak_ptr<int> w11 = ka11;
				feed->OnArrival(MakeFeedEntry(11u, 5u, buf, ka11));
				ka11.reset();
				const uint64_t staleBefore = feed->SnapshotStats().staleDropped;
				feed->OnArrival(MakeFeedEntry(11u, 4u, buf));
				Assert::AreEqual(staleBefore + 1u, feed->SnapshotStats().staleDropped,
					L"H7: stale gen-4 entry arriving while gen==5 must be counted in staleDropped");
				feed->OnP1Published(11u);
				Assert::IsFalse(w11.expired(),
					L"H7: gen-5 waiting entry 11 must remain queued until P1 slot is genuinely ready");
				ready.store(1, std::memory_order_release);
				feed->OnP1Published(11u);
				Assert::IsTrue(w11.expired(),
					L"H7: gen-5 waiting entry 11 submits once P1 slot becomes ready");
			}

			// ---- M5: BacklogFlush(seq <= 0) clears pendingGapSeqs_; > queueCapacity Gap seqs bounded + force break ----
			{
				auto feed = std::make_shared<MotionAhead::MotionFeed>();
				std::atomic<int> ready{ 1 };
				feed->SetTestP1Hooks([&](uint64_t) { return ready.load(std::memory_order_acquire); }, nullptr);
				feed->Attach(nullptr, producer);
				struct FeedGuard { std::shared_ptr<MotionAhead::MotionFeed> f; ~FeedGuard() { if (f) { f->DetachSignal(); f->Close(); } } } fg{ feed };

				MotionAhead::MotionFeed::Config cfg = DefaultFeedConfig(7u);
				cfg.queueCapacity = 4u;
				feed->SyncConfig(cfg);

				// (a) Queue a Gap(50) barrier, then BacklogFlush(seq = -1) -> barrier MUST be cleared so seq 50 submits cleanly!
				RendererExtension::QueueFacts g50;
				g50.kind = RendererExtension::QueueEvent::Gap;
				g50.seq = 50;
				feed->OnQueueEvent(g50);
				RendererExtension::QueueFacts flushAll;
				flushAll.kind = RendererExtension::QueueEvent::BacklogFlush;
				flushAll.seq = -1;
				feed->OnQueueEvent(flushAll);
				const uint64_t subsBefore50 = feed->SnapshotStats().submits;
				feed->OnArrival(MakeFeedEntry(50u, 7u, buf));
				Assert::AreEqual(subsBefore50 + 1u, feed->SnapshotStats().submits,
					L"M5: BacklogFlush(seq <= 0) must clear pendingGapSeqs_ so post-flush frame 50 is not stuck behind stale gap barrier");

				// (b) Establish pair (50 -> 51), then push > queueCapacity (6 > 4) distinct Gap seqs far ahead (200..205).
				//     Evicting older barrier(s) MUST latch pendingForceBreak_ so next consecutive frame 52 breaks (51 -> 52 absent)!
				feed->OnArrival(MakeFeedEntry(51u, 7u, buf));
				const auto wait50_51 = std::chrono::steady_clock::now() + std::chrono::seconds(3);
				while (!hasPair(50u, 51u) && std::chrono::steady_clock::now() < wait50_51)
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				Assert::IsTrue(hasPair(50u, 51u), L"M5 precondition: (50->51) published");
				feed->OnTaken(50u, 7u);

				for (int64_t gs = 200; gs < 206; ++gs)
				{
					RendererExtension::QueueFacts gf;
					gf.kind = RendererExtension::QueueEvent::Gap;
					gf.seq = gs;
					feed->OnQueueEvent(gf);
				}
				feed->OnArrival(MakeFeedEntry(52u, 7u, buf));
				feed->OnArrival(MakeFeedEntry(53u, 7u, buf));
				const auto wait52_53 = std::chrono::steady_clock::now() + std::chrono::seconds(3);
				while (!hasPair(52u, 53u) && std::chrono::steady_clock::now() < wait52_53)
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				Assert::IsFalse(hasPair(51u, 52u),
					L"M5: overflowing pendingGapSeqs_ past queueCapacity must latch pendingForceBreak_ so (51->52) is ABSENT");
				Assert::IsTrue(hasPair(52u, 53u),
					L"M5: fresh pair (52->53) must resume cleanly after bounded gap overflow");
			}

			// ---- M13 / L8: OnArrival dedup guard vs Producer::Submit duplicate ring ----
			// Note: MotionFeed::OnArrival drops already-submitted seqs before enqueue, keeping MotionFeed::duplicateSubmits == 0
			// on normal callers; PumpLocked's submittedRing_ check is defense-in-depth (reached only if an entry bypasses OnArrival),
			// and MotionFeed::StatusSegment() includes s.duplicateSubmits == 0 in its empty-return guard (L8).
			{
				auto feed = std::make_shared<MotionAhead::MotionFeed>();
				feed->SetTestP1Hooks([](uint64_t) { return 1; }, nullptr);
				feed->Attach(nullptr, producer);
				struct FeedGuard { std::shared_ptr<MotionAhead::MotionFeed> f; ~FeedGuard() { if (f) { f->DetachSignal(); f->Close(); } } } fg{ feed };
				feed->SyncConfig(DefaultFeedConfig(8u));
				feed->OnArrival(MakeFeedEntry(80u, 8u, buf));
				const uint64_t subs80 = feed->SnapshotStats().submits;
				feed->OnArrival(MakeFeedEntry(80u, 8u, buf));
				feed->OnArrival(MakeFeedEntry(79u, 8u, buf));
				Assert::AreEqual(subs80, feed->SnapshotStats().submits,
					L"M13: OnArrival filters duplicate/non-monotonic seqs before PumpLocked");
				Assert::AreEqual(0ull, feed->SnapshotStats().duplicateSubmits);
				Assert::AreEqual(0ull, feed->SnapshotStats().nonMonotonicSubmits);
				// Direct Producer::Submit duplicate check catches non-monotonic seq 79 (< 80).
				const auto wait80 = std::chrono::steady_clock::now() + std::chrono::seconds(3);
				while (producer->GetStats().submits == 0 && std::chrono::steady_clock::now() < wait80)
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				const uint64_t prodDupBefore = producer->GetStats().duplicateSubmits;
				const AnalysisLumaSource validSrc = MakeValidP010Source(buf);
				producer->Submit(79u, 8u, validSrc);
				Assert::AreEqual(prodDupBefore + 1u, producer->GetStats().duplicateSubmits,
					L"M13: Producer::Submit ring catches duplicate/non-monotonic submit directly");
			}
		}
	};
}
