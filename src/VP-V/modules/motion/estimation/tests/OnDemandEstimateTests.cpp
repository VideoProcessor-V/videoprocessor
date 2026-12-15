// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// W2-C5b (refs\93-prep-C5b.md section 6): the on-demand estimate entry. The CPU tests pin the request queue, the
// once-only answer, the chain-mode choice and the producer's worker rules through its test engine seam (no D3D11 device,
// no optical-flow session): a request is taken after the waiting look-ahead (core) jobs (register 115 #57: core >
// on-demand > long pair; S2PH1-S3B C4), a lost pair-start frame is counted and shown, an abandoned or late request does no
// engine work, Stop answers every waiting request, adjacent pairs are published once into the P2 slot and gap pairs are
// returned only.
#include "pch.h"
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/OnDemandEstimate.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/modules/motion/estimation/VectorProducts.h>
#include <VP-V/modules/motion/estimation/NvOpticalFlow.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include "NvofProducerFailureSupport.h"

#include <dxgi1_2.h>
#include <cstdio>
#include <string>

#include <atomic>
#include <limits>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		using namespace VpMotion::OnDemand;

		PairRequest Pair(uint64_t from, uint64_t to, uint64_t generation = 1, double budgetMs = 1000.0)
		{
			PairRequest r;
			r.from = from;
			r.to = to;
			r.generation = generation;
			r.budgetMs = budgetMs;
			return r;
		}

		// A gate the seam's job callback waits on, so the test controls what the worker is doing.
		struct Gate
		{
			std::mutex m;
			std::condition_variable cv;
			bool open = false;
			bool entered = false;
			void Enter()
			{
				std::unique_lock<std::mutex> lock(m);
				entered = true;
				cv.notify_all();
				cv.wait(lock, [this] { return open; });
			}
			bool WaitEntered()
			{
				std::unique_lock<std::mutex> lock(m);
				return cv.wait_for(lock, std::chrono::seconds(5), [this] { return entered; });
			}
			void Open()
			{
				std::lock_guard<std::mutex> lock(m);
				open = true;
				cv.notify_all();
			}
		};

		struct ProducerTeardownGuard
		{
			MotionAhead::Producer& producer;
			Gate* g1 = nullptr;
			Gate* g2 = nullptr;
			~ProducerTeardownGuard()
			{
				if (g1) g1->Open();
				if (g2) g2->Open();
				producer.Stop();
			}
			ProducerTeardownGuard(const ProducerTeardownGuard&) = delete;
			ProducerTeardownGuard& operator=(const ProducerTeardownGuard&) = delete;
		};

		// What the seam saw, in order: job sequences as positive numbers, requests as the negative of their `to`.
		struct Trace
		{
			std::mutex m;
			std::vector<long long> order;
			std::vector<Mode> modes;
			void Job(uint64_t s) { std::lock_guard<std::mutex> lock(m); order.push_back(static_cast<long long>(s)); }
			void Req(uint64_t to, Mode mode)
			{
				std::lock_guard<std::mutex> lock(m);
				order.push_back(-static_cast<long long>(to));
				modes.push_back(mode);
			}
			std::vector<long long> Order() { std::lock_guard<std::mutex> lock(m); return order; }
			std::vector<Mode> Modes() { std::lock_guard<std::mutex> lock(m); return modes; }
		};

		std::shared_ptr<MotionAhead::Producer::TestEngine> Seam(Trace& trace, Gate* gate = nullptr, uint64_t gateAt = 0,
			std::atomic<bool>* failRequests = nullptr)
		{
			auto seam = std::make_shared<MotionAhead::Producer::TestEngine>();
			seam->job = [&trace, gate, gateAt](uint64_t sequence, uint64_t) {
				if (gate && sequence == gateAt) gate->Enter();
				trace.Job(sequence);
				return true;
			};
			seam->request = [&trace, failRequests](const PairRequest& rq, Mode mode, MotionAhead::Flow& flow) {
				trace.Req(rq.to, mode);
				flow.halfW = static_cast<int>(rq.to);   // marks which request made it
				return !(failRequests && failRequests->load());
			};
			return seam;
		}

		// Commit 4: a fake host for the dequeue hook (MotionAhead::IssueOnDemandAtDequeue). The hook only peeks the frames'
		// analysis caches (never decodes under the queue mutex): FakeCache stands for QueuedFrame::AnalysisPayload.
		struct FakeSource
		{
			bool valid = false;   // default-constructed = no analysis (as the real Prepared)
			uint64_t generation = 0;
			bool IsValid() const { return valid; }
			operator VpvAnalysisLumaSource() const { return VpvAnalysisLumaSource(); }
		};
		struct FakePrepared
		{
			FakeSource source;
			bool IsValid() const { return source.IsValid(); }
		};
		struct FakeCache
		{
			std::mutex mutex;
			FakePrepared queued;
		};
		struct FakeIdentity { uint64_t sourceFormatGeneration = 0; };
		struct FakeQueued
		{
			std::shared_ptr<FakeCache> analysis = std::make_shared<FakeCache>();
			FakeIdentity activePictureIdentity;
			uint64_t sourceSequence = 0;
		};
		struct FakeHost
		{
			VpMotion::VectorEngine vectorEngine;
			std::shared_ptr<MotionAhead::Producer>& motionProducer = vectorEngine.motionProducer;
			MotionValidity::State& motionValidity = vectorEngine.motionValidity;
			std::atomic<int>& queueAheadCapacity = vectorEngine.queueAheadCapacity;
			std::atomic<bool> lowLatencyQueueActive{ false };
			bool cached = true;   // both frames' luma is in their caches
			// Setup (C5b opus gate MUST 2): the engine runs (state On), as in a renderer where the walk issues requests.
			FakeHost() { vectorEngine.motionEngineStatus.state = VectorDemand::MotionEngineState::On; }
		};
		// Rule 32: the walk's stage (MotionAhead::StageOnDemandAtWalk, from CollectQueueAhead) reads the queue entries' selection
		// fields and the host's interpolation flag and measured content rate.
		struct FakeWalkQueued : FakeQueued
		{
			std::shared_ptr<int> state = std::make_shared<int>(0);
			bool cadenceRepeat = false, fileMotionOff = false, filmUpdate = false, gapBefore = false;
			uint64_t generation = 1;
			double filmHz = 0.0;
		};
		struct FakeWalkHost : FakeHost
		{
			bool interpolating = false;
			double dejudderSourceHz = 1.0;   // 1 Hz: a deadline of ~0.9 s (no timing flake)
		};
		void Dequeue(FakeHost& host, uint64_t from, uint64_t to)
		{
			FakeQueued next;
			next.sourceSequence = to;
			next.analysis->queued.source.valid = host.cached;
			const std::shared_ptr<FakeCache> cache = std::make_shared<FakeCache>();
			cache->queued.source.valid = host.cached;
			MotionAhead::IssueOnDemandAtDequeue(&host, cache, uint64_t(0), from, next, 1.0, 1.0);   // 1 Hz: a deadline of ~0.9 s (no timing flake)
			MotionAhead::PostStagedOnDemand(&host);   // the renderer's second hook line, after the queue block
		}

		// Waits until the worker has run `n` seam calls (bounded).
		bool WaitCalls(Trace& trace, size_t n)
		{
			for (int i = 0; i < 500; ++i)
			{
				if (trace.Order().size() >= n) return true;
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			}
			return false;
		}
	}

	TEST_CLASS(OnDemandEstimateTests)
	{
	public:
		TEST_METHOD(QueueRefusesTheOldestBeyondItsBoundAndFailAllAnswersEveryWaitingRequest)
		{
			Queue q;
			unsigned long long refused = 0;
			const Clock::time_point now = Clock::now();
			PairFuture a = q.Push(Pair(1, 2), now, &refused);
			PairFuture b = q.Push(Pair(2, 3), now, &refused);
			Assert::AreEqual(size_t(2), q.Size());
			Assert::IsFalse(a.Ready(), L"queued: not answered yet");
			PairFuture c = q.Push(Pair(3, 4), now, &refused);
			Assert::AreEqual(size_t(Queue::kMaxPending), q.Size(), L"bounded");
			Assert::AreEqual(1ull, refused);
			Assert::IsTrue(a.Ready(), L"the oldest was pushed out");
			Assert::IsTrue(a.Get().status == Status::Refused);
			Pending p;
			Assert::IsTrue(q.Pop(p));
			Assert::AreEqual<uint64_t>(3, p.request.to, L"oldest first: b is next");
			Assert::AreEqual(size_t(1), q.FailAll(Status::Unavailable));
			Assert::IsTrue(q.Empty());
			Assert::IsTrue(c.Ready() && c.Get().status == Status::Unavailable, L"never a broken promise");
			Assert::IsFalse(b.Ready(), L"popped: the worker answers it");
			PairResult r;
			r.status = Status::Ready;
			Assert::IsTrue(Fulfil(*p.state, r));
			Assert::IsFalse(Fulfil(*p.state, r), L"answered once only");
			Assert::IsTrue(b.Get().status == Status::Ready);
		}

		TEST_METHOD(AFutureHasADeadlineAndAnInvalidHandleAnswersUnavailable)
		{
			PairFuture none;
			Assert::IsFalse(none.Valid());
			Assert::IsFalse(none.WaitFor(1.0));
			Assert::IsTrue(none.Get().status == Status::Unavailable);
			none.Abandon();   // harmless
			PairFuture answered = PairFuture::Answered(Status::NoBudget);
			Assert::IsTrue(answered.Valid() && answered.Ready() && answered.WaitFor(0.0));
			Assert::IsTrue(answered.Get().status == Status::NoBudget);
			Queue q;
			const Clock::time_point now = Clock::now();
			PairFuture waiting = q.Push(Pair(1, 2, 1, 5.0), now);
			Assert::IsFalse(waiting.WaitFor(2.0), L"not answered in time: false, the result untouched");
			waiting.Abandon();
			Pending p;
			Assert::IsTrue(q.Pop(p));
			Assert::IsTrue(p.state->abandoned.load(), L"the worker sees the asker gave up");
			Assert::IsTrue(p.state->deadline == now + std::chrono::microseconds(5000), L"deadline = issue + budget");
		}

		TEST_METHOD(ChooseModeKeepsTheWalkChainUntouchedWhenItRunsAhead)
		{
			ChainState c;
			Assert::IsTrue(ChooseMode(c, Pair(4, 5)) == Mode::Adopt, L"empty chain");
			c.havePrevious = true;
			c.previousSequence = 4;
			c.previousGeneration = 1;
			c.slotGeneration = 1;
			Assert::IsTrue(ChooseMode(c, Pair(4, 5)) == Mode::Chain, L"the chain holds `from`: upload `to` only");
			Assert::IsTrue(ChooseMode(c, Pair(4, 6)) == Mode::Chain, L"a gap pair from the held frame too");
			PairRequest broken = Pair(4, 5);
			broken.chainOk = false;
			Assert::IsTrue(ChooseMode(c, broken) == Mode::Adopt, L"an unseen break: never pair against the held frame");
			Assert::IsTrue(ChooseMode(c, Pair(2, 3)) == Mode::OffChain, L"the walk is ahead: separate textures");
			Assert::IsTrue(ChooseMode(c, Pair(7, 8)) == Mode::Adopt, L"the chain is behind: take it over");
			Assert::IsTrue(ChooseMode(c, Pair(4, 5, 2)) == Mode::Adopt, L"another generation");
			c.slotGeneration = 2;
			Assert::IsTrue(ChooseMode(c, Pair(4, 5)) == Mode::Adopt, L"the slot moved on");
			Assert::IsTrue(Pair(4, 5).Adjacent() && !Pair(4, 6).Adjacent());
		}

		TEST_METHOD(ARequestWithoutAProducerBudgetOrPairIsAnsweredAtOnceWithNoSideEffects)
		{
			Trace trace;
			MotionAhead::Producer producer;
			ProducerTeardownGuard stopGuard{ producer };
			PairFuture f = producer.Request(Pair(1, 2));
			Assert::IsTrue(f.Ready() && f.Get().status == Status::Unavailable, L"not running");
			Assert::IsTrue(producer.StartForTest(Seam(trace)));
			Assert::IsTrue(producer.Request(Pair(1, 2, 1, 0.0)).Get().status == Status::NoBudget);
			Assert::IsTrue(producer.Request(Pair(2, 2)).Get().status == Status::Refused);
			Assert::IsTrue(producer.Request(Pair(3, 2)).Get().status == Status::Refused);
			producer.Stop();
			Assert::IsTrue(trace.Order().empty(), L"no engine work for any of them");
			const MotionAhead::Producer::RequestStats s = producer.GetRequestStats();
			Assert::AreEqual(3ull, s.requests, L"StartForTest cleared the earlier one");
			Assert::AreEqual(1ull, s.noBudget);
			Assert::AreEqual(2ull, s.refused);
			Assert::AreEqual(0ull, s.ready);
		}

		// Register 115 #57 (core > on-demand > long pair): the waiting look-ahead jobs run first, then the request.
		TEST_METHOD(ARequestIsTakenAfterTheQueuedLookAheadJobs)
		{
			Trace trace;
			Gate gate;
			MotionAhead::Producer producer;
			ProducerTeardownGuard stopGuard{ producer, &gate };
			Assert::IsTrue(producer.StartForTest(Seam(trace, &gate, 1)));
			AnalysisLumaSource luma;
			producer.Submit(1, 1, luma);
			Assert::IsTrue(gate.WaitEntered(), L"the worker is busy on job 1");
			producer.Submit(2, 1, luma);
			producer.Submit(3, 1, luma);
			PairFuture f = producer.Request(Pair(10, 11));
			gate.Open();
			Assert::IsTrue(f.WaitFor(5000.0));
			const PairResult r = f.Get();
			Assert::IsTrue(r.status == Status::Ready);
			Assert::IsTrue(r.flow && r.flow->halfW == 11);
			Assert::IsTrue(WaitCalls(trace, 4));
			const std::vector<long long> order = trace.Order();
			Assert::AreEqual(size_t(4), order.size());
			Assert::AreEqual(1ll, order[0]);
			Assert::AreEqual(2ll, order[1], L"core first: job 2 ran before the waiting request");
			Assert::AreEqual(3ll, order[2], L"core first: job 3 ran before the waiting request");
			Assert::AreEqual(-11ll, order[3], L"the request ran once no core job waited");
			producer.Stop();
			Assert::AreEqual(2ull, producer.GetRequestStats().coreAheadOfRequests, L"both jobs counted: a request waited");
		}

		TEST_METHOD(AnAbandonedOrLateRequestDoesNoEngineWork)
		{
			Trace trace;
			Gate gate;
			MotionAhead::Producer producer;
			ProducerTeardownGuard stopGuard{ producer, &gate };
			Assert::IsTrue(producer.StartForTest(Seam(trace, &gate, 1)));
			AnalysisLumaSource luma;
			producer.Submit(1, 1, luma);
			Assert::IsTrue(gate.WaitEntered());
			PairFuture abandoned = producer.Request(Pair(4, 5));
			PairFuture late = producer.Request(Pair(6, 7, 1, 0.001));
			abandoned.Abandon();
			std::this_thread::sleep_for(std::chrono::milliseconds(5));   // the 1 us budget has passed
			gate.Open();
			Assert::IsTrue(abandoned.WaitFor(5000.0) && late.WaitFor(5000.0));
			Assert::IsTrue(abandoned.Get().status == Status::Late);
			Assert::IsTrue(late.Get().status == Status::Late);
			producer.Stop();
			for (long long v : trace.Order())
				Assert::IsTrue(v > 0, L"no request reached the engine");
			Assert::AreEqual(2ull, producer.GetRequestStats().late);
		}

		TEST_METHOD(StopAnswersEveryWaitingRequestUnavailable)
		{
			Trace trace;
			Gate gate;
			MotionAhead::Producer producer;
			ProducerTeardownGuard stopGuard{ producer, &gate };
			Assert::IsTrue(producer.StartForTest(Seam(trace, &gate, 1)));
			AnalysisLumaSource luma;
			producer.Submit(1, 1, luma);
			Assert::IsTrue(gate.WaitEntered());
			PairFuture f = producer.Request(Pair(4, 5));
			std::thread stopper([&producer] { producer.Stop(); });
			struct StopperGuard
			{
				Gate& gate;
				std::thread& t;
				~StopperGuard()
				{
					gate.Open();
					if (t.joinable()) t.join();
				}
				StopperGuard(const StopperGuard&) = delete;
				StopperGuard& operator=(const StopperGuard&) = delete;
			} stopperGuard{ gate, stopper };
			Assert::IsTrue(f.WaitFor(5000.0), L"answered before the worker is joined");
			gate.Open();
			stopper.join();
			Assert::IsTrue(f.Get().status == Status::Unavailable);
			Assert::IsTrue(producer.Request(Pair(5, 6)).Get().status == Status::Unavailable, L"stopped");
		}

		TEST_METHOD(TheQueueBoundRefusesTheOldestVisibly)
		{
			Trace trace;
			Gate gate;
			MotionAhead::Producer producer;
			ProducerTeardownGuard stopGuard{ producer, &gate };
			Assert::IsTrue(producer.StartForTest(Seam(trace, &gate, 1)));
			AnalysisLumaSource luma;
			producer.Submit(1, 1, luma);
			Assert::IsTrue(gate.WaitEntered());
			PairFuture a = producer.Request(Pair(4, 5));
			PairFuture b = producer.Request(Pair(5, 6));
			PairFuture c = producer.Request(Pair(6, 7));
			Assert::IsTrue(a.Ready() && a.Get().status == Status::Refused);
			gate.Open();
			Assert::IsTrue(b.WaitFor(5000.0) && c.WaitFor(5000.0));
			Assert::IsTrue(b.Get().status == Status::Ready && c.Get().status == Status::Ready);
			producer.Stop();
			Assert::AreEqual(1ull, producer.GetRequestStats().refused);
		}

		TEST_METHOD(AdjacentPairsArePublishedOnceAndGapPairsAreReturnedOnly)
		{
			Trace trace;
			MotionAhead::Producer producer;
			ProducerTeardownGuard stopGuard{ producer };
			Assert::IsTrue(producer.StartForTest(Seam(trace)));
			PairFuture f = producer.Request(Pair(4, 5));
			Assert::IsTrue(f.WaitFor(5000.0) && f.Get().status == Status::Ready);
			Assert::IsTrue(producer.Take(4, 5) != nullptr, L"published into P2");
			PairFuture again = producer.Request(Pair(4, 5));
			Assert::IsTrue(again.Ready(), L"compute once: answered at issue");
			const PairResult hit = again.Get();
			Assert::IsTrue(hit.status == Status::FromSlot && hit.flow && hit.flow->halfW == 5);
			PairFuture gap = producer.Request(Pair(5, 7));
			Assert::IsTrue(gap.WaitFor(5000.0));
			const PairResult g = gap.Get();
			Assert::IsTrue(g.status == Status::Ready && g.flow && g.flow->halfW == 7);
			Assert::IsTrue(producer.Take(5, 7) == nullptr, L"P2 stays adjacency-only");
			producer.Stop();
			Assert::AreEqual(size_t(2), trace.Order().size(), L"two engine runs, not three");
			const MotionAhead::Producer::RequestStats s = producer.GetRequestStats();
			Assert::AreEqual(2ull, s.ready);
			Assert::AreEqual(1ull, s.fromSlot);
		}

		TEST_METHOD(RequestsFollowTheChainAndLeaveAWalkAheadUntouched)
		{
			Trace trace;
			MotionAhead::Producer producer;
			ProducerTeardownGuard stopGuard{ producer };
			Assert::IsTrue(producer.StartForTest(Seam(trace)));
			AnalysisLumaSource luma;
			for (uint64_t s = 1; s <= 3; ++s) producer.Submit(s, 1, luma);
			Assert::IsTrue(WaitCalls(trace, 3));
			auto run = [&producer](PairRequest rq) {
				PairFuture f = producer.Request(rq);
				return f.WaitFor(5000.0) ? f.Get().status : Status::Pending;
			};
			Assert::IsTrue(run(Pair(3, 4)) == Status::Ready);   // Chain: the walk's last frame is `from`
			Assert::IsTrue(run(Pair(1, 3)) == Status::Ready);   // OffChain: the chain holds 4
			Assert::IsTrue(run(Pair(4, 5)) == Status::Ready);   // still Chain: the off-chain run left it
			Assert::IsTrue(run(Pair(9, 10)) == Status::Ready);  // Adopt: the chain is behind
			Assert::IsTrue(run(Pair(10, 11)) == Status::Ready); // Chain again after the adoption
			producer.Submit(12, 1, luma);                        // the walk pairs on from the request's frame
			Assert::IsTrue(WaitCalls(trace, 9));
			producer.Stop();
			const std::vector<Mode> modes = trace.Modes();
			Assert::AreEqual(size_t(5), modes.size());
			Assert::IsTrue(modes[0] == Mode::Chain);
			Assert::IsTrue(modes[1] == Mode::OffChain);
			Assert::IsTrue(modes[2] == Mode::Chain);
			Assert::IsTrue(modes[3] == Mode::Adopt);
			Assert::IsTrue(modes[4] == Mode::Chain);
			Assert::IsTrue(producer.Take(11, 12) != nullptr, L"the walk's next job pairs against the request's `to`");
			const MotionAhead::Producer::RequestStats s = producer.GetRequestStats();
			Assert::AreEqual(3ull, s.chainRuns);
			Assert::AreEqual(1ull, s.adoptRuns);
			Assert::AreEqual(1ull, s.offChainRuns);
		}

		TEST_METHOD(AFailedEngineRunAnswersFailedAndCountsAsAFailedJob)
		{
			Trace trace;
			std::atomic<bool> fail{ true };
			MotionAhead::Producer producer;
			ProducerTeardownGuard stopGuard{ producer };
			Assert::IsTrue(producer.StartForTest(Seam(trace, nullptr, 0, &fail)));
			PairFuture f = producer.Request(Pair(4, 5));
			Assert::IsTrue(f.WaitFor(5000.0));
			Assert::IsTrue(f.Get().status == Status::Failed);
			Assert::IsTrue(producer.Take(4, 5) == nullptr);
			fail = false;
			PairFuture next = producer.Request(Pair(5, 6));
			Assert::IsTrue(next.WaitFor(5000.0) && next.Get().status == Status::Ready, L"one failure does not stop the producer");
			producer.Stop();
			Assert::AreEqual(1ull, producer.GetStats().failures);
			Assert::AreEqual(1ull, producer.GetRequestStats().failed);
		}

		// Audit MUST 1: the stream's generation only moves forward and the walk owns its changes.
		TEST_METHOD(AStaleGenerationRequestIsLateAndLeavesTheWalkIntact)
		{
			Trace trace;
			MotionAhead::Producer producer;
			ProducerTeardownGuard stopGuard{ producer };
			Assert::IsTrue(producer.StartForTest(Seam(trace)));
			AnalysisLumaSource luma;
			for (uint64_t s = 1; s <= 3; ++s) producer.Submit(s, 2, luma);
			Assert::IsTrue(WaitCalls(trace, 3));
			PairFuture f = producer.Request(Pair(2, 3, 1));   // issued before the stream moved to generation 2
			Assert::IsTrue(f.WaitFor(5000.0) && f.Get().status == Status::Late);
			producer.Submit(4, 2, luma);
			Assert::IsTrue(WaitCalls(trace, 4));
			producer.Stop();
			for (long long v : trace.Order())
				Assert::IsTrue(v > 0, L"no engine work for the stale request");
			Assert::IsTrue(producer.Take(2, 3) != nullptr, L"the walk's pairs stay stored");
			Assert::IsTrue(producer.Take(3, 4) != nullptr, L"the walk's chain was not reset");
			const MotionAhead::Producer::RequestStats s = producer.GetRequestStats();
			Assert::AreEqual(1ull, s.staleGeneration);
			Assert::AreEqual(1ull, s.late);
		}

		TEST_METHOD(ANewerGenerationRequestRunsOffTheChainWhileTheWalkIsPresent)
		{
			Trace trace;
			MotionAhead::Producer producer;
			ProducerTeardownGuard stopGuard{ producer };
			Assert::IsTrue(producer.StartForTest(Seam(trace)));
			AnalysisLumaSource luma;
			for (uint64_t s = 1; s <= 3; ++s) producer.Submit(s, 1, luma);
			Assert::IsTrue(WaitCalls(trace, 3));
			PairFuture f = producer.Request(Pair(5, 6, 2));
			Assert::IsTrue(f.WaitFor(5000.0));
			const PairResult r = f.Get();
			Assert::IsTrue(r.status == Status::Ready && r.flow && r.flow->halfW == 6);
			producer.Submit(4, 1, luma);
			Assert::IsTrue(WaitCalls(trace, 5));
			producer.Stop();
			const std::vector<Mode> modes = trace.Modes();
			Assert::AreEqual(size_t(1), modes.size());
			Assert::IsTrue(modes[0] == Mode::OffChain);
			Assert::IsTrue(producer.Take(5, 6) == nullptr, L"not published: the slot has not reached generation 2");
			Assert::IsTrue(producer.Take(2, 3) != nullptr, L"the slot kept generation 1");
			Assert::IsTrue(producer.Take(3, 4) != nullptr, L"the walk's chain continues");
			Assert::AreEqual(1ull, producer.GetRequestStats().forcedOffChain);
		}

		TEST_METHOD(ANewerGenerationRequestWithoutAWalkStartsTheGeneration)
		{
			Trace trace;
			MotionAhead::Producer producer;
			ProducerTeardownGuard stopGuard{ producer };
			Assert::IsTrue(producer.StartForTest(Seam(trace)));
			auto run = [&producer](PairRequest rq) {
				PairFuture f = producer.Request(rq);
				return f.WaitFor(5000.0) ? f.Get().status : Status::Pending;
			};
			Assert::IsTrue(run(Pair(1, 2, 1)) == Status::Ready);
			Assert::IsTrue(run(Pair(5, 6, 3)) == Status::Ready);
			Assert::IsTrue(run(Pair(2, 3, 1)) == Status::Late, L"the generation never moves backwards");
			producer.Stop();
			Assert::IsTrue(producer.Take(5, 6) != nullptr, L"published under the new generation");
			const MotionAhead::Producer::RequestStats s = producer.GetRequestStats();
			Assert::AreEqual(0ull, s.forcedOffChain);
			Assert::AreEqual(1ull, s.staleGeneration);
			Assert::AreEqual(size_t(2), trace.Order().size());
		}

		// Audit MUST 2 (the walk is never starved), under register 115 #57 (core > on-demand): a look-ahead job that arrives
		// during a burst of requests runs before every request still waiting, and is counted.
		TEST_METHOD(ALookAheadJobArrivingDuringRequestsRunsBeforeTheWaitingOnes)
		{
			Trace trace;
			Gate gate;
			Gate requestGate;
			MotionAhead::Producer producer;
			ProducerTeardownGuard stopGuard{ producer, &gate, &requestGate };
			auto seam = Seam(trace, &gate, 1);
			auto inner = seam->request;
			seam->request = [inner, &requestGate](const PairRequest& rq, Mode mode, MotionAhead::Flow& flow) {
				if (rq.to == 11) requestGate.Enter();
				return inner(rq, mode, flow);
			};
			Assert::IsTrue(producer.StartForTest(seam));
			AnalysisLumaSource luma;
			producer.Submit(1, 1, luma);
			Assert::IsTrue(gate.WaitEntered());
			PairFuture a = producer.Request(Pair(10, 11));
			PairFuture b = producer.Request(Pair(11, 12));
			gate.Open();
			Assert::IsTrue(requestGate.WaitEntered(), L"the first request is running (no core job waited)");
			producer.Submit(2, 1, luma);                     // a core job arrives while b waits
			PairFuture c = producer.Request(Pair(12, 13));   // and a third request
			requestGate.Open();
			Assert::IsTrue(a.WaitFor(5000.0) && b.WaitFor(5000.0) && c.WaitFor(5000.0));
			Assert::IsTrue(WaitCalls(trace, 5));
			producer.Stop();
			const std::vector<long long> order = trace.Order();
			Assert::AreEqual(size_t(5), order.size());
			Assert::AreEqual(1ll, order[0]);
			Assert::AreEqual(-11ll, order[1]);
			Assert::AreEqual(2ll, order[2], L"core first: the job runs before the two requests still waiting");
			Assert::AreEqual(-12ll, order[3]);
			Assert::AreEqual(-13ll, order[4]);
			Assert::AreEqual(1ull, producer.GetRequestStats().coreAheadOfRequests, L"the one core job that ran while a request waited");
		}

		// S2PH1-S3B C4 (register 115 #13 / #35): the engine-luma ring losing the walk pair's first frame is counted, named
		// (Error(), lastRingMiss) and shown on the Ctrl+I segment - never a silent skip; no pair, and the chain continues.
		TEST_METHOD(ALostPairStartFrameIsCountedNamedAndShown)
		{
			Trace trace;
			VpMotion::VectorEngine engine;
			Assert::AreEqual(std::string(), engine.ProducerStatusSegment(), L"no producer: nothing shown");
			engine.motionProducer = std::make_shared<MotionAhead::Producer>();
			MotionAhead::Producer& producer = *engine.motionProducer;
			ProducerTeardownGuard stopGuard{ producer };
			auto seam = Seam(trace);
			seam->lostPairStart = [](uint64_t sequence, uint64_t) { return sequence == 3; };   // the ring lost frame 2
			Assert::IsTrue(producer.StartForTest(seam));
			Assert::AreEqual(std::string(), engine.ProducerStatusSegment(), L"no miss: nothing shown");
			AnalysisLumaSource luma;
			for (uint64_t s = 1; s <= 4; ++s) producer.Submit(s, 1, luma);
			Assert::IsTrue(WaitCalls(trace, 4));
			producer.Stop();
			const MotionAhead::Producer::RequestStats s = producer.GetRequestStats();
			Assert::AreEqual(1ull, s.ringMisses, L"counted once");
			Assert::AreEqual(std::string("the engine-luma ring lost the pair's first frame"), s.lastRingMiss);
			Assert::AreEqual(std::string("the engine-luma ring lost the pair's first frame"), producer.Error(), L"named in Error()");
			Assert::IsTrue(producer.Take(1, 2) != nullptr, L"the pair before the miss");
			Assert::IsTrue(producer.Take(2, 3) == nullptr, L"no pair across the lost frame");
			Assert::IsTrue(producer.Take(3, 4) != nullptr, L"the chain continues from the frame after the miss");
			Assert::AreEqual(2ull, producer.GetStats().pairs);
			Assert::AreEqual(std::string("engine-luma ring misses 1 (last: the engine-luma ring lost the pair's first frame)"),
				engine.ProducerStatusSegment(), L"the Ctrl+I segment");
		}

		TEST_METHOD(LookAheadJobsDroppedWhileRequestsAreServedAreCounted)
		{
			Trace trace;
			Gate gate;
			MotionAhead::Producer producer;
			ProducerTeardownGuard stopGuard{ producer, &gate };
			Assert::IsTrue(producer.StartForTest(Seam(trace, &gate, 1)));
			AnalysisLumaSource luma;
			producer.Submit(1, 1, luma);
			Assert::IsTrue(gate.WaitEntered());
			PairFuture f = producer.Request(Pair(10, 11));
			const uint64_t bound = 6;   // the default look-ahead bound (maxPendingJobs)
			for (uint64_t s = 2; s <= bound + 2; ++s) producer.Submit(s, 1, luma);   // one more than the bound
			gate.Open();
			Assert::IsTrue(f.WaitFor(5000.0));
			producer.Stop();
			Assert::AreEqual(1ull, producer.GetStats().dropped);
			Assert::AreEqual(1ull, producer.GetRequestStats().droppedBehindRequests);
		}

		// Re-check S1: a late job of an older generation never wipes a pair a no-walk request published under a newer one.
		TEST_METHOD(AnOlderGenerationJobAfterARequestStartedANewOneIsSkipped)
		{
			Trace trace;
			MotionAhead::Producer producer;
			ProducerTeardownGuard stopGuard{ producer };
			Assert::IsTrue(producer.StartForTest(Seam(trace)));
			PairFuture f = producer.Request(Pair(5, 6, 3));
			Assert::IsTrue(f.WaitFor(5000.0) && f.Get().status == Status::Ready);
			AnalysisLumaSource luma;
			producer.Submit(2, 2, luma);   // a job of generation 2 arriving late
			producer.Submit(7, 3, luma);   // the stream's generation 3 continues
			Assert::IsTrue(WaitCalls(trace, 2));
			producer.Stop();
			const std::vector<long long> order = trace.Order();
			Assert::AreEqual(size_t(2), order.size(), L"the older job did no work");
			Assert::AreEqual(7ll, order[1]);
			Assert::IsTrue(producer.Take(5, 6) != nullptr, L"the request's pair survives");
			Assert::AreEqual(1ull, producer.GetRequestStats().staleJobs);
		}

		// Re-check S3: drops after a request finished (the worker idle in between) are not counted as behind requests.
		TEST_METHOD(DropsAfterAServedRequestAreNotCountedAsBehindRequests)
		{
			Trace trace;
			Gate gate;
			MotionAhead::Producer producer;
			ProducerTeardownGuard stopGuard{ producer, &gate };
			Assert::IsTrue(producer.StartForTest(Seam(trace, &gate, 1)));
			PairFuture f = producer.Request(Pair(10, 11));
			Assert::IsTrue(f.WaitFor(5000.0) && f.Get().status == Status::Ready);
			AnalysisLumaSource luma;
			producer.Submit(1, 1, luma);
			Assert::IsTrue(gate.WaitEntered());
			for (uint64_t s = 2; s <= 8; ++s) producer.Submit(s, 1, luma);   // one more than the default bound of 6
			gate.Open();
			producer.Stop();
			Assert::AreEqual(1ull, producer.GetStats().dropped);
			Assert::AreEqual(0ull, producer.GetRequestStats().droppedBehindRequests);
		}

		// Audit SHOULD 4: a walk pair lost because an Adopt moved the chain past the walk is counted.
		TEST_METHOD(AnAdoptAheadOfTheWalkCountsTheWalkPairItCosts)
		{
			Trace trace;
			MotionAhead::Producer producer;
			ProducerTeardownGuard stopGuard{ producer };
			Assert::IsTrue(producer.StartForTest(Seam(trace)));
			AnalysisLumaSource luma;
			for (uint64_t s = 1; s <= 3; ++s) producer.Submit(s, 1, luma);
			Assert::IsTrue(WaitCalls(trace, 3));
			PairFuture f = producer.Request(Pair(8, 9));
			Assert::IsTrue(f.WaitFor(5000.0) && f.Get().status == Status::Ready);
			producer.Submit(4, 1, luma);
			producer.Submit(5, 1, luma);
			Assert::IsTrue(WaitCalls(trace, 6));
			producer.Stop();
			Assert::IsTrue(trace.Modes()[0] == Mode::Adopt);
			Assert::IsTrue(producer.Take(3, 4) == nullptr, L"the chain held 9: no pair into 4");
			Assert::IsTrue(producer.Take(4, 5) != nullptr, L"the walk re-seeds");
			Assert::AreEqual(1ull, producer.GetRequestStats().adoptLostPairs);
		}

		// Pack 1 Item 3: Adopt ahead of the walk must NOT advance OrderedPublishGate::lastTo_ and drop
		// subsequent re-seeded walk pairs; tested in both sync and R6-async extras modes, plus an isolated
		// fresh-Producer negative control proving OrderedPublishGate still blocks out-of-order core walk pairs.
		TEST_METHOD(AdoptAheadLeavesWalkPublishWatermarkIntactForReSeededPairs)
		{
			for (const bool asyncExtras : { false, true })
			{
				Trace trace;
				MotionAhead::Producer producer;
				ProducerTeardownGuard stopGuard{ producer };
				producer.SetR6AsyncExtras(asyncExtras);
				producer.SetDepth(8);
				Assert::IsTrue(producer.StartForTest(Seam(trace)));
				AnalysisLumaSource luma;
				for (uint64_t s = 1; s <= 3; ++s)
					producer.Submit(s, 1, luma);
				Assert::IsTrue(WaitCalls(trace, 3));
				{
					const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
					while (producer.GetStats().pairs < 2 && std::chrono::steady_clock::now() < deadline)
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				Assert::IsTrue(producer.GetStats().pairs >= 2, L"pre-adopt walk pairs published");
				Assert::IsTrue(producer.Take(1, 2) != nullptr, L"pre-adopt walk pair (1,2)");
				Assert::IsTrue(producer.Take(2, 3) != nullptr, L"pre-adopt walk pair (2,3)");

				PairFuture f = producer.Request(Pair(8, 9));
				Assert::IsTrue(f.WaitFor(5000.0) && f.Get().status == Status::Ready, L"Adopt(8,9) ready");
				Assert::IsTrue(producer.Take(8, 9) != nullptr, L"Adopt(8,9) published in P2");

				for (uint64_t s = 4; s <= 7; ++s)
					producer.Submit(s, 1, luma);
				Assert::IsTrue(WaitCalls(trace, 8));
				producer.Stop();

				Assert::IsTrue(trace.Modes().size() == 1 && trace.Modes()[0] == Mode::Adopt);
				Assert::IsTrue(producer.Take(3, 4) == nullptr, L"pair (3,4) lost to Adopt chain move");
				Assert::IsTrue(producer.Take(4, 5) != nullptr, L"re-seeded walk pair (4,5) published");
				Assert::IsTrue(producer.Take(5, 6) != nullptr, L"re-seeded walk pair (5,6) published");
				Assert::IsTrue(producer.Take(6, 7) != nullptr, L"re-seeded walk pair (6,7) published");
				Assert::IsTrue(producer.Take(8, 9) != nullptr, L"adopted pair (8,9) retained in P2");
				Assert::AreEqual(1ull, producer.GetRequestStats().adoptLostPairs);
			}

			// Same-input negative control (Rule 3): isolated fresh Producer establishes walk watermark lastTo_ == 7
			// via core walk (6,7), then submits an out-of-order core walk (4,5) with breakBefore=true on frame 4.
			// OrderedPublishGate MUST still reject the regressing core walk pair (4,5).
			{
				Trace ctrlTrace;
				MotionAhead::Producer ctrl;
				ProducerTeardownGuard stopGuard{ ctrl };
				ctrl.SetR6AsyncExtras(false);
				ctrl.SetDepth(8);
				Assert::IsTrue(ctrl.StartForTest(Seam(ctrlTrace)));
				AnalysisLumaSource luma;
				ctrl.Submit(6, 1, luma);
				ctrl.Submit(7, 1, luma);
				Assert::IsTrue(WaitCalls(ctrlTrace, 2));
				ctrl.Submit(4, 1, luma, true);
				ctrl.Submit(5, 1, luma, false);
				Assert::IsTrue(WaitCalls(ctrlTrace, 4));
				ctrl.Stop();

				Assert::IsTrue(ctrl.Take(6, 7) != nullptr, L"negative control: walk pair (6,7) establishes lastTo_=7");
				Assert::IsTrue(ctrl.Take(4, 5) == nullptr, L"negative control: out-of-order core walk (4,5) rejected by OrderedPublishGate");
				Assert::AreEqual(1ull, ctrl.GetStats().pairs, L"negative control: only walk pair (6,7) published");
			}
		}

		// Audit MUST 3: the VectorEngine entry - every outcome is counted once and maps to one NoPairCause.
		TEST_METHOD(VectorEngineRequestPairAnswersWithoutAProducerOrBudget)
		{
			using FallbackCatalog::NoPairCause;
			VpMotion::VectorEngine engine;
			engine.motionEngineStatus.state = VectorDemand::MotionEngineState::On;   // setup (C5b gate MUST 2): the engine runs
			NoPairCause cause = NoPairCause::None;
			Assert::IsTrue(engine.AwaitPair(engine.RequestPair(Pair(1, 2)), 100.0, cause) == nullptr);
			Assert::IsTrue(cause == NoPairCause::OnDemandUnavailable, L"no producer");
			auto idle = std::make_shared<MotionAhead::Producer>();   // published, never started
			engine.PublishProducer(idle);
			Assert::IsTrue(engine.AwaitPair(engine.RequestPair(Pair(1, 2)), 100.0, cause) == nullptr);
			Assert::IsTrue(cause == NoPairCause::OnDemandUnavailable, L"not running");
			Assert::IsTrue(engine.AwaitPair(engine.RequestPair(Pair(1, 2, 1, 0.0)), 100.0, cause) == nullptr);
			Assert::IsTrue(cause == NoPairCause::OnDemandNoBudget);
			Assert::IsTrue(engine.AwaitPair(engine.RequestPair(Pair(1, 2, 1, -1.0)), 100.0, cause) == nullptr);
			Assert::IsTrue(cause == NoPairCause::OnDemandNoBudget);
			const VpMotion::VectorEngine::OnDemandCounters c = engine.OnDemandReads();
			Assert::AreEqual(4ull, c.requests);
			Assert::AreEqual(2ull, c.unavailable);
			Assert::AreEqual(2ull, c.noBudget);
			Assert::AreEqual(0ull, c.gated + c.late + c.served + c.fromSlot);
			// Rule 28 / WAIVER-C5B-STUB-01 (requested by lead 5): this line asserted the C1 STUB ("the C1 gate is stubbed On"); the
			// stub is replaced by the engine's real state (C5b opus gate MUST 2), so it now asserts the gate reads that state.
			Assert::IsTrue(engine.OnDemandStateOn(), L"the C1 gate reads the engine's state (On, set above)");
		}

		// C5b opus gate MUST 2 (doc 91 D: the global engine state is honoured by every consumer): while the engine's one state is Off
		// a request answers Unavailable at once, is counted `gated`, and the producer does NO work for it; On again, it is served.
		TEST_METHOD(VectorEngineOffMeansNoOnDemandWork)
		{
			using FallbackCatalog::NoPairCause;
			Trace trace;
			VpMotion::VectorEngine engine;
			Assert::IsTrue(engine.motionEngineStatus.state == VectorDemand::MotionEngineState::Off, L"a new engine is Off");
			auto producer = std::make_shared<MotionAhead::Producer>();
			ProducerTeardownGuard stopGuard{ *producer };
			Assert::IsTrue(producer->StartForTest(Seam(trace)));
			engine.PublishProducer(producer);
			NoPairCause cause = NoPairCause::None;
			for (const auto reason : { VectorDemand::MotionEngineReason::VectorDemandOff, VectorDemand::MotionEngineReason::Interlaced,
				VectorDemand::MotionEngineReason::VramRelease })
			{
				engine.motionEngineStatus.state = VectorDemand::MotionEngineState::Off;
				engine.motionEngineStatus.reason = reason;
				Assert::IsFalse(engine.OnDemandStateOn());
				Assert::IsTrue(engine.AwaitPair(engine.RequestPair(Pair(3, 4)), 1000.0, cause) == nullptr);
				Assert::IsTrue(cause == NoPairCause::OnDemandUnavailable, L"Off: unavailable");
			}
			const VpMotion::VectorEngine::OnDemandCounters off = engine.OnDemandReads();
			Assert::AreEqual(3ull, off.gated, L"each counted as gated");
			Assert::AreEqual(3ull, off.unavailable);
			Assert::AreEqual(0ull, producer->GetRequestStats().requests, L"the producer was never asked");
			engine.motionEngineStatus.state = VectorDemand::MotionEngineState::Degraded;
			Assert::IsTrue(engine.OnDemandStateOn(), L"Degraded is not Off");
			engine.motionEngineStatus.state = VectorDemand::MotionEngineState::On;
			MotionAhead::FlowPtr served = engine.AwaitPair(engine.RequestPair(Pair(3, 4)), 5000.0, cause);
			Assert::IsTrue(served != nullptr && cause == NoPairCause::None, L"On: served by the producer");
			producer->Stop();
			Assert::AreEqual(3ull, engine.OnDemandReads().gated, L"no gate while On");
		}

		TEST_METHOD(VectorEngineAwaitPairMapsEveryAnswer)
		{
			using FallbackCatalog::NoPairCause;
			VpMotion::VectorEngine engine;
			MotionAhead::FlowPtr flow = std::make_shared<MotionAhead::Flow>();
			NoPairCause cause = NoPairCause::OnDemandLate;
			Assert::IsTrue(engine.AwaitPair(PairFuture::Answered(Status::Ready, flow), 0.0, cause) == flow);
			Assert::IsTrue(cause == NoPairCause::None);
			cause = NoPairCause::OnDemandLate;
			Assert::IsTrue(engine.AwaitPair(PairFuture::Answered(Status::FromSlot, flow), 0.0, cause) == flow);
			Assert::IsTrue(cause == NoPairCause::None);
			Assert::IsTrue(engine.AwaitPair(PairFuture::Answered(Status::Ready), 0.0, cause) == nullptr);
			Assert::IsTrue(cause == NoPairCause::OnDemandUnavailable, L"Ready without a flow");
			Assert::IsTrue(engine.AwaitPair(PairFuture::Answered(Status::Late), 0.0, cause) == nullptr);
			Assert::IsTrue(cause == NoPairCause::OnDemandLate);
			Assert::IsTrue(engine.AwaitPair(PairFuture::Answered(Status::NoBudget), 0.0, cause) == nullptr);
			Assert::IsTrue(cause == NoPairCause::OnDemandNoBudget);
			const Status misses[] = { Status::Failed, Status::Refused, Status::Unavailable };
			for (Status s : misses)
			{
				cause = NoPairCause::None;
				Assert::IsTrue(engine.AwaitPair(PairFuture::Answered(s), 0.0, cause) == nullptr);
				Assert::IsTrue(cause == NoPairCause::OnDemandUnavailable);
			}
			cause = NoPairCause::None;
			Assert::IsTrue(engine.AwaitPair(PairFuture(), 0.0, cause) == nullptr);
			Assert::IsTrue(cause == NoPairCause::OnDemandUnavailable, L"an invalid handle");
			const VpMotion::VectorEngine::OnDemandCounters c = engine.OnDemandReads();
			Assert::AreEqual(0ull, c.requests, L"none issued through RequestPair");
			Assert::AreEqual(1ull, c.served);
			Assert::AreEqual(1ull, c.fromSlot);
			Assert::AreEqual(1ull, c.late);
			Assert::AreEqual(1ull, c.noBudget);
			Assert::AreEqual(5ull, c.unavailable);
		}

		TEST_METHOD(VectorEngineAwaitPairAbandonsALateRequestAndServesThroughTheProducer)
		{
			using FallbackCatalog::NoPairCause;
			Trace trace;
			Gate gate;
			std::atomic<bool> fail{ false };
			VpMotion::VectorEngine engine;
			engine.motionEngineStatus.state = VectorDemand::MotionEngineState::On;   // setup (C5b gate MUST 2): the engine runs
			auto producer = std::make_shared<MotionAhead::Producer>();
			ProducerTeardownGuard stopGuard{ *producer, &gate };
			Assert::IsTrue(producer->StartForTest(Seam(trace, &gate, 1, &fail)));
			engine.PublishProducer(producer);
			AnalysisLumaSource luma;
			producer->Submit(1, 1, luma);
			Assert::IsTrue(gate.WaitEntered(), L"the worker is busy");
			NoPairCause cause = NoPairCause::None;
			PairFuture late = engine.RequestPair(Pair(4, 5));
			Assert::IsTrue(engine.AwaitPair(late, 20.0, cause) == nullptr);
			Assert::IsTrue(cause == NoPairCause::OnDemandLate);
			gate.Open();
			Assert::IsTrue(late.WaitFor(5000.0) && late.Get().status == Status::Late, L"the worker skipped it");
			MotionAhead::FlowPtr served = engine.AwaitPair(engine.RequestPair(Pair(5, 6)), 5000.0, cause);
			Assert::IsTrue(served != nullptr && served->halfW == 6 && cause == NoPairCause::None);
			Assert::IsTrue(engine.AwaitPair(engine.RequestPair(Pair(5, 6)), 5000.0, cause) != nullptr, L"from the slot");
			fail = true;
			Assert::IsTrue(engine.AwaitPair(engine.RequestPair(Pair(6, 7)), 5000.0, cause) == nullptr);
			Assert::IsTrue(cause == NoPairCause::OnDemandUnavailable, L"a failed run");
			producer->Stop();
			for (long long v : trace.Order())
				Assert::IsTrue(v != -5, L"the abandoned request did no engine work");
			const VpMotion::VectorEngine::OnDemandCounters c = engine.OnDemandReads();
			Assert::AreEqual(4ull, c.requests);
			Assert::AreEqual(1ull, c.late);
			Assert::AreEqual(1ull, c.served);
			Assert::AreEqual(1ull, c.fromSlot);
			Assert::AreEqual(1ull, c.unavailable);
			Assert::AreEqual(c.requests, c.served + c.fromSlot + c.late + c.unavailable + c.noBudget, L"each counted once");
		}

		// Commit 4: the deadline is the source period minus the MEASURED render time (never a fixed number of ms).
		TEST_METHOD(TheBudgetIsTheSourcePeriodMinusTheMeasuredRenderTime)
		{
			RenderBudget b;
			Assert::AreEqual(0.0, b.BudgetMs(0.0), L"an unknown rate gives no budget");
			Assert::AreEqual(500.0 / 60.0, b.BudgetMs(60.0), 1e-9, L"half the period until measured");
			b.Note(-1.0);
			b.Note(std::numeric_limits<double>::quiet_NaN());
			Assert::IsFalse(b.Measured(), L"negative and NaN samples are ignored");
			b.Note(10.0);
			Assert::AreEqual(1000.0 / 60.0 - 10.0 - 100.0 / 60.0, b.BudgetMs(60.0), 1e-9);
			b.Note(20.0);
			Assert::AreEqual(11.25, b.RenderMs(), 1e-9, L"an EWMA of one eighth per sample");
			Assert::AreEqual(1000.0 / 30.0 - 11.25 - 100.0 / 30.0, b.BudgetMs(30.0), 1e-9, L"the period of the pair's rate");
			for (int i = 0; i < 100; ++i) b.Note(40.0);
			Assert::AreEqual(0.0, b.BudgetMs(60.0), L"never below zero: no budget, not issued");
			b.Reset();
			Assert::IsFalse(b.Measured());
			double r = -1.0;
			Assert::IsTrue(RenderSample(16.0, 2.0, 3.0, 60.0, r));
			Assert::AreEqual(11.0, r, 1e-9, L"the interval minus the dequeue wait and the on-demand wait");
			Assert::IsTrue(RenderSample(5.0, 4.0, 3.0, 60.0, r));
			Assert::AreEqual(0.0, r, L"clamped at zero");
			Assert::IsFalse(RenderSample(34.0, 0.0, 0.0, 60.0, r), L"more than two periods: a stall, no sample");
			Assert::IsFalse(RenderSample(16.0, 0.0, 0.0, 0.0, r), L"an unknown rate");
			Assert::IsFalse(RenderSample(0.0, 0.0, 0.0, 60.0, r));
		}

		// Commit 4: the DEFAULT keeps today's behaviour on EVERY profile (owner decision pending, answer 4: auto = on in standard
		// mode is the candidate the measurement table decides); `on` never reaches competitive (low latency, no queue ahead).
		TEST_METHOD(TheSettingDefaultsToAutoWhichIsOffOnEveryProfileAndOnStaysOutOfCompetitive)
		{
			Assert::IsTrue(SettingOf("auto") == Setting::Auto);
			Assert::IsTrue(SettingOf("bogus") == Setting::Auto);
			Assert::IsTrue(SettingOf("on") == Setting::On);
			Assert::IsTrue(SettingOf("off") == Setting::Off);
			for (int capacity = 0; capacity <= 2; ++capacity)
			{
				Assert::IsFalse(Wanted(Setting::Auto, false, capacity), L"auto: off in standard mode (today's behaviour)");
				Assert::IsFalse(Wanted(Setting::Auto, true, capacity), L"auto: off in low latency");
				Assert::IsFalse(Wanted(Setting::Off, false, capacity));
				Assert::IsFalse(Wanted(Setting::Off, true, capacity));
				Assert::IsTrue(Wanted(Setting::On, false, capacity), L"on: standard mode");
			}
			Assert::IsFalse(Wanted(Setting::On, true, 0), L"on: competitive stays motion-free");
			Assert::IsTrue(Wanted(Setting::On, true, 1), L"on: low latency with a queue ahead");
			Assert::AreEqual(std::string("auto"), std::string(SettingName(Setting::Auto)));
		}

		// Commit 4: the estimate's fill claims only its own pair; others are abandoned (counted) or kept (a later pair).
		TEST_METHOD(TheFillClaimsOnlyItsOwnPairAndCountsTheRest)
		{
			using FallbackCatalog::NoPairCause;
			VpMotion::VectorEngine engine;   // no producer: every request answers Unavailable at once
			engine.motionEngineStatus.state = VectorDemand::MotionEngineState::On;   // setup (C5b gate MUST 2): the engine runs
			NoPairCause cause = NoPairCause::None;
			engine.IssueOnDemand(Pair(5, 6));
			Assert::IsTrue(engine.OnDemandFill(nullptr, 5, 6, true, cause) == nullptr);
			Assert::IsTrue(cause == NoPairCause::OnDemandUnavailable);
			Assert::IsTrue(engine.OnDemandLastCause() == NoPairCause::OnDemandUnavailable, L"reaches the no-pair cause");
			Assert::IsFalse(engine.OnDemandServed(5, 6));
			engine.IssueOnDemand(Pair(7, 8));
			Assert::IsTrue(engine.OnDemandFill(nullptr, 6, 7, true, cause) == nullptr);
			Assert::IsTrue(cause == NoPairCause::None, L"nothing asked for 6 -> 7");
			MotionAhead::FlowPtr ahead = std::make_shared<MotionAhead::Flow>();
			Assert::IsTrue(engine.OnDemandFill(ahead, 7, 8, true, cause) == ahead, L"the later request was kept; computed ahead wins");
			engine.IssueOnDemand(Pair(9, 10));
			engine.IssueOnDemand(Pair(10, 11));   // replaces 9 -> 10 unclaimed
			Assert::IsTrue(engine.OnDemandFill(nullptr, 10, 11, false, cause) == nullptr, L"refused by the vectors-valid state");
			Assert::IsTrue(cause == NoPairCause::None);
			const VpMotion::VectorEngine::OnDemandCounters c = engine.OnDemandReads();
			Assert::AreEqual(4ull, c.issued);
			Assert::AreEqual(1ull, c.aheadCovered);
			Assert::AreEqual(2ull, c.unclaimed);
			Assert::AreEqual(1ull, c.unavailable, L"only the claimed one was awaited");
		}

		// Re-check SHOULD 5: a pair not asked for because its frames were not analysed at the dequeue (depth 0) reaches the fill
		// as its own visible cause, OnDemandUncached, not plain Missing; only for that pair, and only once.
		TEST_METHOD(AnUncachedPairReachesTheFillAsItsOwnCause)
		{
			using FallbackCatalog::NoPairCause;
			VpMotion::VectorEngine engine;
			NoPairCause cause = NoPairCause::None;
			engine.NoteOnDemandUncached(5, 6);
			Assert::IsTrue(engine.OnDemandFill(nullptr, 4, 5, true, cause) == nullptr);
			Assert::IsTrue(cause == NoPairCause::None, L"an older pair is not the uncached one");
			Assert::IsTrue(engine.OnDemandFill(nullptr, 5, 6, true, cause) == nullptr);
			Assert::IsTrue(cause == NoPairCause::OnDemandUncached, L"the uncached pair names its cause");
			Assert::IsTrue(engine.OnDemandLastCause() == NoPairCause::OnDemandUncached, L"reaches the no-pair cause");
			Assert::IsTrue(engine.OnDemandFill(nullptr, 5, 6, true, cause) == nullptr);
			Assert::IsTrue(cause == NoPairCause::None, L"reported once");
			engine.NoteOnDemandUncached(7, 8);
			MotionAhead::FlowPtr ahead = std::make_shared<MotionAhead::Flow>();
			Assert::IsTrue(engine.OnDemandFill(ahead, 7, 8, true, cause) == ahead);
			Assert::IsTrue(cause == NoPairCause::None, L"computed ahead wins");
			engine.NoteOnDemandUncached(9, 10);
			Assert::IsTrue(engine.OnDemandFill(nullptr, 9, 10, false, cause) == nullptr);
			Assert::IsTrue(cause == NoPairCause::None, L"refused by the vectors-valid state: not an on-demand cause");
			const std::string note = FallbackCatalog::NoPairNote(NoPairCause::OnDemandUncached);
			Assert::IsTrue(note.find("not analysed yet") != std::string::npos, L"its own plain note");
			Assert::AreEqual(3ull, engine.OnDemandReads().uncached);
		}

		// Commit 4: the dequeue hook issues the selected pair through the producer, and the fill serves it.
		TEST_METHOD(TheDequeueHookIssuesTheSelectedPairAndTheFillServesIt)
		{
			using FallbackCatalog::NoPairCause;
			Trace trace;
			FakeHost host;
			host.vectorEngine.SetOnDemandSetting(Setting::On);
			Dequeue(host, 5, 6);   // no producer: zero work (checked first)
			Assert::AreEqual(0ull, host.vectorEngine.OnDemandReads().issued);
			auto producer = std::make_shared<MotionAhead::Producer>();
			ProducerTeardownGuard stopGuard{ *producer };
			Assert::IsTrue(producer->StartForTest(Seam(trace)));
			host.vectorEngine.PublishProducer(producer);
			host.vectorEngine.SetOnDemandSetting(Setting::Auto);
			Dequeue(host, 5, 7);
			Assert::AreEqual(0ull, host.vectorEngine.OnDemandReads().issued, L"auto: off in standard mode (the default)");
			host.lowLatencyQueueActive = true;
			Dequeue(host, 5, 7);
			Assert::AreEqual(0ull, host.vectorEngine.OnDemandReads().issued, L"auto: off in low latency");
			host.vectorEngine.SetOnDemandSetting(Setting::On);
			host.queueAheadCapacity = 0;
			Dequeue(host, 5, 7);
			Assert::AreEqual(0ull, host.vectorEngine.OnDemandReads().issued, L"on: competitive (no queue ahead) stays motion-free");
			host.vectorEngine.SetOnDemandSetting(Setting::Off);
			host.lowLatencyQueueActive = false;
			Dequeue(host, 5, 7);
			Assert::AreEqual(0ull, host.vectorEngine.OnDemandReads().issued, L"off: never asked");
			Assert::AreEqual(std::string(), host.vectorEngine.OnDemandStatusSegment(), L"nothing shown while nothing ran");
			host.vectorEngine.SetOnDemandSetting(Setting::On);
			host.cached = false;
			Dequeue(host, 5, 7);
			Assert::AreEqual(0ull, host.vectorEngine.OnDemandReads().issued, L"a frame's luma not cached: never decoded here");
			Assert::AreEqual(1ull, host.vectorEngine.OnDemandReads().uncached, L"counted, visible");
			Assert::AreEqual(std::string("on demand: issued 0, served 0, late 0, no budget 0, uncached 1"),
				host.vectorEngine.OnDemandStatusSegment());
			host.cached = true;
			Dequeue(host, 6, 6);
			Assert::AreEqual(0ull, host.vectorEngine.OnDemandReads().issued, L"not a pair");
			Dequeue(host, 5, 7);   // a gap pair the walk never computes
			Assert::AreEqual(1ull, host.vectorEngine.OnDemandReads().issued);
			NoPairCause cause = NoPairCause::OnDemandLate;
			MotionAhead::FlowPtr flow = host.vectorEngine.OnDemandFill(nullptr, 5, 7, true, cause);
			Assert::IsTrue(flow != nullptr && flow->halfW == 7, L"served on the producer's session");
			Assert::IsTrue(cause == NoPairCause::None);
			Assert::IsTrue(host.vectorEngine.OnDemandServed(5, 7));
			host.lowLatencyQueueActive = true;
			host.queueAheadCapacity = 1;
			Dequeue(host, 7, 9);
			Assert::AreEqual(2ull, host.vectorEngine.OnDemandReads().issued, L"on: low latency with a queue ahead");
			for (int i = 0; i < 6; ++i) host.vectorEngine.NoteOnDemandCycle(60.0, 0.0);   // no estimate reads a pair
			Dequeue(host, 8, 10);
			const VpMotion::VectorEngine::OnDemandCounters c = host.vectorEngine.OnDemandReads();
			Assert::AreEqual(2ull, c.issued, L"no consumer: no request");
			Assert::AreEqual(1ull, c.idleSkips);
			Assert::AreEqual(1ull, c.served);
			producer->Stop();
		}

		// Stall fix (re-check MUST 3): the hook under the queue mutex only stages the pair - it takes no cache lock and issues
		// nothing; the post after the queue block issues it. A stage not yet posted is replaced by the next (only the newest
		// pair is asked for); a post with nothing staged does nothing.
		TEST_METHOD(TheDequeueHookOnlyStagesAndThePostOutsideTheQueueMutexIssues)
		{
			using FallbackCatalog::NoPairCause;
			Trace trace;
			FakeHost host;
			host.vectorEngine.SetOnDemandSetting(Setting::On);
			auto producer = std::make_shared<MotionAhead::Producer>();
			ProducerTeardownGuard stopGuard{ *producer };
			Assert::IsTrue(producer->StartForTest(Seam(trace)));
			host.vectorEngine.PublishProducer(producer);
			FakeQueued next;
			next.sourceSequence = 7;
			next.analysis->queued.source.valid = true;
			const std::shared_ptr<FakeCache> cache = std::make_shared<FakeCache>();
			cache->queued.source.valid = true;
			{
				// Both caches' mutexes held by "another thread" (here: this one, the hook runs on a second): the hook must not wait.
				std::lock_guard<std::mutex> holdA(cache->mutex);
				std::lock_guard<std::mutex> holdB(next.analysis->mutex);
				std::thread hook([&] { MotionAhead::IssueOnDemandAtDequeue(&host, cache, uint64_t(0), 5, next, 1.0, 1.0); });
				hook.join();   // returns while both locks are held: no cache lock taken under the queue mutex
			}
			Assert::AreEqual(0ull, host.vectorEngine.OnDemandReads().issued, L"staged only: nothing issued under the queue mutex");
			Assert::AreEqual(0ull, producer->GetRequestStats().requests, L"the producer's mutex not taken by the hook");
			next.sourceSequence = 8;
			MotionAhead::IssueOnDemandAtDequeue(&host, cache, uint64_t(0), 6, next, 1.0, 1.0);   // replaces the unposted 5 -> 7
			MotionAhead::PostStagedOnDemand(&host);
			Assert::AreEqual(1ull, host.vectorEngine.OnDemandReads().issued, L"the post issues the newest staged pair");
			MotionAhead::PostStagedOnDemand(&host);
			Assert::AreEqual(1ull, host.vectorEngine.OnDemandReads().issued, L"nothing staged: nothing issued");
			NoPairCause cause = NoPairCause::OnDemandLate;
			MotionAhead::FlowPtr flow = host.vectorEngine.OnDemandFill(nullptr, 6, 8, true, cause);
			Assert::IsTrue(flow != nullptr && flow->halfW == 8, L"the posted pair is served");
			Assert::IsTrue(cause == NoPairCause::None);
			producer->Stop();
		}

		// Rule 32 (no hook line of its own): the walk stages the predicted dequeue pair (A = the head, B = the next entry, or the
		// one after a pulldown film update while interpolating), once per new A; a pair the dequeue would refuse is not staged;
		// the post (from ResolveMotionEngine) issues it and the fill serves it. A host without the walk's fields stages nothing.
		TEST_METHOD(TheWalkStagesThePredictedPairOncePerFrameAndThePostIssuesIt)
		{
			using FallbackCatalog::NoPairCause;
			static_assert(MotionAhead::detail::HostsOnDemand<FakeWalkHost>::value, "the walk host runs the engine");
			static_assert(!MotionAhead::detail::HostsOnDemand<FakeHost>::value, "a host without the walk's fields: no stage");
			Trace trace;
			FakeWalkHost host;
			host.vectorEngine.SetOnDemandSetting(Setting::On);
			auto producer = std::make_shared<MotionAhead::Producer>();
			ProducerTeardownGuard stopGuard{ *producer };
			Assert::IsTrue(producer->StartForTest(Seam(trace)));
			host.vectorEngine.PublishProducer(producer);
			std::vector<FakeWalkQueued> queue(2);
			for (size_t i = 0; i < queue.size(); ++i)
			{
				queue[i].sourceSequence = 5 + i;
				queue[i].analysis->queued.source.valid = true;
			}
			queue[1].cadenceRepeat = true;
			MotionAhead::StageOnDemandIfHosted(&host, queue);
			MotionAhead::PostOnDemandIfHosted(&host);
			Assert::AreEqual(0ull, host.vectorEngine.OnDemandReads().issued, L"B a cadence repeat: the dequeue refuses it");
			queue[1].cadenceRepeat = false;
			queue[1].generation = 2;
			MotionAhead::StageOnDemandIfHosted(&host, queue);
			MotionAhead::PostOnDemandIfHosted(&host);
			Assert::AreEqual(0ull, host.vectorEngine.OnDemandReads().issued, L"a new generation: no pair across it");
			queue[1].generation = 1;
			MotionAhead::StageOnDemandIfHosted(&host, queue);
			MotionAhead::PostOnDemandIfHosted(&host);
			Assert::AreEqual(1ull, host.vectorEngine.OnDemandReads().issued, L"the predicted pair 5 -> 6");
			MotionAhead::StageOnDemandIfHosted(&host, queue);
			MotionAhead::PostOnDemandIfHosted(&host);
			Assert::AreEqual(1ull, host.vectorEngine.OnDemandReads().issued, L"the same A again (held): asked once");
			NoPairCause cause = NoPairCause::OnDemandLate;
			MotionAhead::FlowPtr flow = host.vectorEngine.OnDemandFill(nullptr, 5, 6, true, cause);
			Assert::IsTrue(flow != nullptr && flow->halfW == 6, L"served on the producer's session");
			Assert::IsTrue(cause == NoPairCause::None);
			queue.erase(queue.begin());   // the dequeue took 5: A = 6
			queue.resize(3);   // [6, 7 (the film update), 8]: back() is the third entry
			queue.back().sourceSequence = 8;
			queue.back().analysis->queued.source.valid = true;
			queue[1].sourceSequence = 7;
			queue[1].filmUpdate = true;
			host.interpolating = true;
			MotionAhead::StageOnDemandIfHosted(&host, queue);
			MotionAhead::PostOnDemandIfHosted(&host);
			Assert::AreEqual(2ull, host.vectorEngine.OnDemandReads().issued, L"interpolating: B skips the film update");
			cause = NoPairCause::OnDemandLate;
			flow = host.vectorEngine.OnDemandFill(nullptr, 6, 8, true, cause);
			Assert::IsTrue(flow != nullptr && flow->halfW == 8, L"the pair 6 -> 8 is served");
			Assert::IsTrue(cause == NoPairCause::None);
			FakeHost plain;
			std::vector<FakeWalkQueued> plainQueue(2);
			MotionAhead::StageOnDemandIfHosted(&plain, plainQueue);   // compiles to nothing
			MotionAhead::PostOnDemandIfHosted(&plain);
			Assert::AreEqual(0ull, plain.vectorEngine.OnDemandReads().issued);
			producer->Stop();
		}

		// W2-C5b commit 5: PlanProducer takes the setting from ProducerInputs (a host that notes none; the renderer notes it, rule 32) every frame: cold start and
		// Apply alike) and publishes it for the dequeue hook.
		TEST_METHOD(PlanProducerPublishesTheSettingFromItsInputs)
		{
			VpMotion::VectorEngine engine;
			std::atomic<bool> lowLatency{ false };
			std::atomic<size_t> queued{ 0 };
			VpMotion::VectorEngine::ProducerInputs in;
			in.lowLatency = &lowLatency;
			in.queuedFutureFrames = &queued;
			Assert::IsTrue(engine.OnDemandSettingNow() == Setting::Auto, L"the default before any frame");
			in.onDemand = Setting::On;
			engine.PlanProducer(in);
			Assert::IsTrue(engine.OnDemandSettingNow() == Setting::On);
			in.onDemand = Setting::Off;
			engine.PlanProducer(in);
			Assert::IsTrue(engine.OnDemandSettingNow() == Setting::Off);
		}

		// W2-C5b commit 2 (hardware, NVIDIA): a request's Flow is byte-equal to the look-ahead job's for the same pair - Adopt, Chain
		// and OffChain alike - and all of it runs on the ONE engine session (NvOpticalFlow::Sessions: one Engine, no violation). The
		// off-chain textures are declared (VramUsers) only once an off-chain request was served.
		BEGIN_TEST_METHOD_ATTRIBUTE(RequestFlowsMatchTheLookAheadFlowsOnTheOneSession)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RequestFlowsMatchTheLookAheadFlowsOnTheOneSession)
		{
			// Real engine work only when asked for (VP_TEST_GPU=hardware: the GPU-QUIET protocol), never in a CPU run.
			char gpuMode[32] = {};
			size_t gpuModeLength = 0;
			const bool hardware = getenv_s(&gpuModeLength, gpuMode, sizeof(gpuMode), "VP_TEST_GPU") == 0 && std::string(gpuMode) == "hardware";
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, "RequestFlowsMatchTheLookAheadFlowsOnTheOneSession",
					hardware, "VP_TEST_GPU=hardware is not set"))
				return;
			CComPtr<IDXGIFactory1> factory;
			CComPtr<IDXGIAdapter1> nvidia;
			if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
				for (UINT i = 0;; ++i)
				{
					CComPtr<IDXGIAdapter1> adapter;
					if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;
					DXGI_ADAPTER_DESC1 desc{};
					adapter->GetDesc1(&desc);
					if (desc.VendorId == 0x10DE) nvidia = adapter;
				}
			if (!NvofProducerFailure::RequireNvidiaOrSkip("RequestFlowsMatchTheLookAheadFlowsOnTheOneSession", nvidia != nullptr))
				return;
			CComPtr<ID3D11Device> device;
			Assert::IsTrue(SUCCEEDED(D3D11CreateDevice(nvidia, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr)));

			const int W = 1280, H = 720, dx = 6, dy = 2, BW = W + 96, BH = H + 96;
			std::vector<uint8_t> base(static_cast<size_t>(BW) * BH);
			uint32_t seed = 7u;
			for (uint8_t& v : base) { seed = seed * 1664525u + 1013904223u; v = static_cast<uint8_t>(seed >> 24); }
			auto source = [&](uint64_t index) {
				auto buffer = std::make_shared<std::vector<uint16_t>>(static_cast<size_t>(W) * H * 3 / 2, static_cast<uint16_t>(512 << 6));
				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
					{
						int sx = x - static_cast<int>(index) * dx + 48, sy = y - static_cast<int>(index) * dy + 48;
						sx = sx < 0 ? 0 : sx >= BW ? BW - 1 : sx;
						sy = sy < 0 ? 0 : sy >= BH ? BH - 1 : sy;
						(*buffer)[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>((64 + base[static_cast<size_t>(sy) * BW + sx] * 3) << 6);
					}
				AnalysisLumaSource s;
				s.data = reinterpret_cast<const uint8_t*>(buffer->data());
				s.dataBytes = buffer->size() * 2;
				s.width = W;
				s.height = H;
				s.rowBytes = static_cast<size_t>(W) * 2;
				s.chromaRowBytes = static_cast<size_t>(W) * 2;
				s.format = AnalysisLumaFormat::P010;
				s.backingOwner = buffer;
				return s;
			};
			auto same = [](const MotionAhead::Flow& a, const MotionAhead::Flow& b) {
				return a.halfW == b.halfW && a.halfH == b.halfH && a.gridW == b.gridW && a.gridH == b.gridH && a.forward == b.forward &&
					a.backward == b.backward && a.forwardCost == b.forwardCost && a.backwardCost == b.backwardCost;
			};
			auto waitPairs = [](MotionAhead::Producer& p, unsigned long long n) {
				for (int i = 0; i < 1000 && p.GetStats().pairs < n; ++i)
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				return p.GetStats().pairs >= n;
			};
			struct HardwareStateResetGuard
			{
				HardwareStateResetGuard()
				{
					NvOpticalFlow::Sessions::ResetForTest();
					VpSkeleton::VramUsers::Instance().ResetForTesting();
				}
				~HardwareStateResetGuard()
				{
					NvOpticalFlow::Sessions::ResetForTest();
					VpSkeleton::VramUsers::Instance().ResetForTesting();
				}
				HardwareStateResetGuard(const HardwareStateResetGuard&) = delete;
				HardwareStateResetGuard& operator=(const HardwareStateResetGuard&) = delete;
			} stateResetGuard;
			struct ProducerStopGuard
			{
				MotionAhead::Producer* p = nullptr;
				~ProducerStopGuard() { if (p) p->Stop(); }
				ProducerStopGuard(const ProducerStopGuard&) = delete;
				ProducerStopGuard& operator=(const ProducerStopGuard&) = delete;
			};
			const uint64_t generation = 3;

			// The reference: the look-ahead jobs (the Submit path) for (1,2) (2,3) (3,4).
			std::vector<MotionAhead::FlowPtr> reference(5);
			{
				MotionAhead::Producer walk;
				ProducerStopGuard walkGuard{ &walk };
				Assert::IsTrue(walk.Start(device, NvOpticalFlow::Preset::Medium), L"the producer starts");
				for (uint64_t s = 1; s <= 4; ++s) walk.Submit(s, generation, source(s));
				if (!waitPairs(walk, 3))
				{
					const std::string err = walk.Error();
					walk.Stop();
					NvofProducerFailure::SkipOrFail("RequestFlowsMatchTheLookAheadFlowsOnTheOneSession", device,
						"the look-ahead producer made no pairs: " + err);
					return;
				}
				for (uint64_t s = 1; s <= 3; ++s)
				{
					reference[s] = walk.Take(s, s + 1);
					Assert::IsTrue(reference[s] != nullptr);
				}
				walk.Stop();
			}

			MotionAhead::Producer producer;
			ProducerStopGuard producerGuard{ &producer };
			Assert::IsTrue(producer.Start(device, NvOpticalFlow::Preset::Medium));
			auto ask = [&](uint64_t from, uint64_t to) {
				PairRequest rq = Pair(from, to, generation, 2000.0);
				rq.lumaFrom = source(from);
				rq.lumaTo = source(to);
				PairFuture f = producer.Request(rq);
				Assert::IsTrue(f.WaitFor(5000.0), L"answered");
				return f.Get();
			};
			// Requests only (low latency: no look-ahead jobs): (1,2) adopts the empty chain, (2,3) and (3,4) run on it.
			for (uint64_t s = 1; s <= 3; ++s)
			{
				const PairResult r = ask(s, s + 1);
				Assert::IsTrue(r.status == Status::Ready, L"the request was served");
				Assert::IsTrue(r.flow && same(*r.flow, *reference[s]), L"byte-equal to the look-ahead job's pair");
				Assert::IsTrue(producer.Take(s, s + 1) != nullptr, L"published into P2");
			}
			Assert::IsTrue(ask(2, 3).status == Status::FromSlot, L"compute once");
			// The first pair again, off the chain (the chain holds 4): the same bytes, from the request textures.
			const VpSkeleton::VramUsers::Snapshot before = VpSkeleton::VramUsers::Instance().Take();
			producer.Prune(3);   // (1,2) leaves the slot
			Assert::IsTrue(producer.Take(1, 2) == nullptr);
			const PairResult off = ask(1, 2);
			Assert::IsTrue(off.status == Status::Ready && off.flow && same(*off.flow, *reference[1]), L"off-chain: byte-equal too");
			const VpSkeleton::VramUsers::Snapshot after = VpSkeleton::VramUsers::Instance().Take();
			Assert::IsTrue(after.heldBytes > before.heldBytes, L"the request textures are declared once used");
			// And the chain was not disturbed: the next adjacent pair is still a chain run.
			const PairResult next = ask(4, 5);
			Assert::IsTrue(next.status == Status::Ready);
			const MotionAhead::Producer::RequestStats s = producer.GetRequestStats();
			Assert::AreEqual(1ull, s.adoptRuns);
			Assert::AreEqual(3ull, s.chainRuns);
			Assert::AreEqual(1ull, s.offChainRuns);
			// A cold (no temporal hints) (3,4) for the walk check below: off the chain, the chain holds 5.
			producer.Prune(5);   // pairs ending before 5 leave the slot
			Assert::IsTrue(producer.Take(3, 4) == nullptr);
			const PairResult cold = ask(3, 4);
			Assert::IsTrue(cold.status == Status::Ready && cold.flow);
			producer.Stop();

			// Audit SHOULD 10: the walk keeps submitting while a request runs off its chain; the walk's next pair is still right
			// (byte-equal to the cold pair: the off-chain run reset the hints, counted as hintsLost) and nothing else moved.
			{
				MotionAhead::Producer walk;
				ProducerStopGuard walkGuard2{ &walk };
				Assert::IsTrue(walk.Start(device, NvOpticalFlow::Preset::Medium));
				for (uint64_t f = 1; f <= 3; ++f) walk.Submit(f, generation, source(f));
				Assert::IsTrue(waitPairs(walk, 2), L"the walk paired (1,2) (2,3)");
				PairRequest rq = Pair(1, 3, generation, 2000.0);
				rq.lumaFrom = source(1);
				rq.lumaTo = source(3);
				PairFuture gap = walk.Request(rq);
				// Core first (register 115 #57): a job queued before the worker took the request would now run FIRST, so job 4 is
				// submitted once the request ran (the order the old request-first rule always gave; S2PH1-S3B C4).
				Assert::IsTrue(gap.WaitFor(5000.0) && gap.Get().status == Status::Ready, L"the gap pair was served");
				walk.Submit(4, generation, source(4));   // after the off-chain run
				Assert::IsTrue(waitPairs(walk, 3), L"the walk paired (3,4)");
				const MotionAhead::FlowPtr walked = walk.Take(3, 4);
				Assert::IsTrue(walked && same(*walked, *cold.flow), L"the walk's next pair is byte-equal to the cold pair");
				Assert::IsTrue(walk.Take(2, 3) != nullptr && walk.Take(1, 3) == nullptr, L"the walk's pairs stay; the gap pair is returned only");
				const MotionAhead::Producer::RequestStats w = walk.GetRequestStats();
				Assert::AreEqual(1ull, w.offChainRuns);
				Assert::AreEqual(0ull, w.chainRuns + w.adoptRuns + w.forcedOffChain);
				Assert::AreEqual(1ull, w.hintsLost);
				walk.Stop();
			}
			Assert::AreEqual(1, NvOpticalFlow::Sessions::Peak(NvOpticalFlow::SessionKind::Engine, 0), L"one engine session at a time (the peak: the walk stopped before the request producer started)");
			Assert::AreEqual<unsigned long long>(0, NvOpticalFlow::Sessions::Violations(), L"never a second session");
			char line[200];
			sprintf_s(line, "on-demand: %llu requests, run %.2f ms mean, queued %.2f ms last\n", s.requests,
				s.ready ? s.runMsSum / static_cast<double>(s.ready) : 0.0, s.lastQueuedMs);
			Logger::WriteMessage(line);
			VpSkeleton::VramUsers::Instance().ResetForTesting();
		}

		// GEM-123 (I#5): PostStagedOnDemand must use VectorEngine::FindCurrent(from, to), not bare P2().Find(from, to), so a
		// stale-generation pair left in P2 before the producer's async SetGeneration re-keys the slot never suppresses a fresh
		// on-demand request. Same-input negative control (Rule 3): once (from, to) is in P2 under the current stream generation,
		// PostStagedOnDemand suppresses duplicate issuance before reaching the producer.
		TEST_METHOD(StaleGenerationPairInP2DoesNotSuppressOnDemandRequest)
		{
			using FallbackCatalog::NoPairCause;
			Trace trace;
			std::atomic<uint64_t> seenRequestGen{ 0 };
			FakeHost host;
			host.vectorEngine.SetOnDemandSetting(Setting::On);
			auto producer = std::make_shared<MotionAhead::Producer>();
			struct ProducerStopGuard
			{
				std::shared_ptr<MotionAhead::Producer> p;
				~ProducerStopGuard() { if (p) p->Stop(); }
			} stopGuard{ producer };
			auto seam = Seam(trace);
			auto inner = seam->request;
			seam->request = [inner, &seenRequestGen](const PairRequest& rq, Mode mode, MotionAhead::Flow& flow) {
				seenRequestGen.store(rq.generation, std::memory_order_release);
				return inner(rq, mode, flow);
			};
			producer->SetSlot(host.vectorEngine.p2Slot);
			Assert::IsTrue(producer->StartForTest(seam));
			host.vectorEngine.PublishProducer(producer);

			const uint64_t from = 5, to = 6;
			const int staleMarker = static_cast<int>(to) + 1;
			const uint64_t oldGen = host.motionValidity.StreamGeneration();
			host.vectorEngine.p2Slot->SetGeneration(oldGen);
			auto staleFlow = std::make_shared<MotionAhead::Flow>();
			staleFlow->halfW = staleMarker;   // distinct from the fresh seam flow (halfW == to)
			Assert::IsTrue(host.vectorEngine.p2Slot->Publish(from, to, oldGen, staleFlow), L"setup: publish pair under old generation");

			// Advance stream generation without re-keying P2 (the real async gap after Seek / Resync / QueueReset / FormatChange).
			host.motionValidity.Invalidate(MotionValidity::Cause::Seek);
			const uint64_t newGen = host.motionValidity.StreamGeneration();
			Assert::IsTrue(newGen > oldGen, L"stream generation moved forward");
			Assert::AreEqual<uint64_t>(0, producer->LastSubmitted(), L"walk did not submit `to`: early-out depends solely on FindCurrent");
			Assert::IsTrue(host.vectorEngine.P2().Find(from, to) != nullptr, L"hazard precondition: bare P2().Find still sees the stale pair");
			bool wasStale = false;
			Assert::IsTrue(host.vectorEngine.FindCurrent(from, to, &wasStale) == nullptr, L"FindCurrent rejects the stale-generation pair");
			Assert::IsTrue(wasStale, L"FindCurrent reports the stored pair as stale");

			// Stale pair in P2 must NOT suppress issuing a fresh on-demand request (fails on pre-fix P2().Find early-out).
			Dequeue(host, from, to);
			const VpMotion::VectorEngine::OnDemandCounters issued = host.vectorEngine.OnDemandReads();
			Assert::AreEqual(1ull, issued.issued, L"stale P2 pair must not suppress on-demand issuance");
			Assert::AreEqual(1ull, issued.requests, L"request forwarded to VectorEngine::RequestPair");
			Assert::AreEqual(1ull, producer->GetRequestStats().requests, L"request reached the producer");

			NoPairCause cause = NoPairCause::OnDemandLate;
			MotionAhead::FlowPtr flow = host.vectorEngine.OnDemandFill(nullptr, from, to, true, cause);
			Assert::IsTrue(flow != nullptr, L"fresh on-demand request resolved");
			Assert::IsTrue(cause == NoPairCause::None, L"no miss cause");
			Assert::AreEqual(static_cast<int>(to), flow->halfW, L"served the freshly computed flow, not the stale sentinel");
			Assert::IsTrue(flow.get() != staleFlow.get(), L"served flow is distinct from the stale P2 pair");
			Assert::IsTrue(host.vectorEngine.OnDemandServed(from, to), L"OnDemandServed recorded the fresh pair");
			Assert::AreEqual<uint64_t>(newGen, seenRequestGen.load(std::memory_order_acquire), L"issued request carried the current stream generation");

			// Same-input negative control (Rule 3): with the exact same (from, to) now published in P2 under the current
			// stream generation, PostStagedOnDemand MUST suppress duplicate issuance at FindCurrent before reaching the producer.
			bool staleNow = true;
			MotionAhead::FlowPtr currentFlow = host.vectorEngine.FindCurrent(from, to, &staleNow);
			Assert::IsTrue(currentFlow != nullptr && currentFlow->halfW == static_cast<int>(to),
				L"negative-control precondition: current-generation pair is present in P2");
			Assert::IsFalse(staleNow, L"current-generation pair is not stale");
			Assert::AreEqual<uint64_t>(newGen, host.vectorEngine.P2().Generation(), L"P2 slot is keyed at current stream generation");

			Dequeue(host, from, to);
			const VpMotion::VectorEngine::OnDemandCounters after = host.vectorEngine.OnDemandReads();
			Assert::AreEqual(1ull, after.issued, L"negative control: current-generation P2 pair must suppress duplicate issuance");
			Assert::AreEqual(1ull, after.requests, L"negative control: no duplicate VectorEngine::RequestPair call");
			Assert::AreEqual(0ull, after.idleSkips, L"suppression came from FindCurrent, not consumer-idle skip");
			Assert::AreEqual(0ull, after.uncached, L"suppression came from FindCurrent, not uncached skip");

			producer->Stop();
			const MotionAhead::Producer::RequestStats ps = producer->GetRequestStats();
			Assert::AreEqual(1ull, ps.requests, L"negative control: no duplicate request reached the producer");
			Assert::AreEqual(1ull, ps.ready, L"producer ran once and answered Ready");
			Assert::AreEqual(0ull, ps.fromSlot, L"negative control: suppressed at PostStagedOnDemand FindCurrent before Producer::Request");
			Assert::AreEqual(size_t(1), trace.Order().size(), L"negative control: no duplicate engine run");
		}
	};
}
